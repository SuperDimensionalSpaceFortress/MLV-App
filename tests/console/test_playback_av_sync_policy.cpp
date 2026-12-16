// PLAYBACK-AV-SYNC-CONTINUOUS-1: continuous A/V drift correction while playing (owner P1: "audio is out of sync. Perhaps
// due to warmup for different resolution qualities. any way to make audio match where it should be when each frame or
// second of video plays?"). The rows drive platform/qt/PlaybackAvSyncPolicy.h through a simulated Drop Frame presenter
// built from the EXISTING pure pieces MainWindow's tick uses (shapedTickTimeDiffMs, frameBoundedTickTimeDiffMs,
// dropFrameRequestFrames, NativePaceGuard), wired the way MainWindow wires the Controller: onPresent at every present
// before the tail tick, takeCatchUpFrames inside the guard's grant, noteCatchUpApplied after the tick. No MLVApp launch,
// no clip: synthetic timing only.
#include "../common/minitest.h"
#include "../common/repo_paths.h"

#include "../../platform/qt/PlaybackAvSyncPolicy.h"
#include "../../platform/qt/PlaybackAudioGate.h"
#include "../../platform/qt/PlaybackAudioStartPolicy.h"
#include "../../platform/qt/PlaybackFpsMeterPolicy.h"
#include "../../platform/qt/PlaybackNativePaceGuard.h"

#include <QFile>
#include <QString>
#include <QTextStream>

#include <cmath>
#include <cstdint>
#include <functional>
#include <limits>
#include <sstream>
#include <string>
#include <vector>

using playback_av_sync::Action;
using playback_av_sync::Cause;
using playback_av_sync::Controller;
using playback_av_sync::Decision;
using playback_av_sync::Eligibility;

// R6: two resyncs at one frame closer than the consumer's duplicate-sync memo window would be folded into one.
static_assert( playback_av_sync::kMinAudioResyncIntervalMs > playback_audio_start::kDuplicateSyncWindowMs,
               "the resync interval must stay above the consumer's duplicate-sync window" );

namespace
{

constexpr double kFps23976 = 24000.0 / 1001.0;

#define AV_CHECK( COND, DETAIL ) \
    do { \
        ::minitest::note_assertion(); \
        if( !( COND ) ) ::minitest::fail( __FILE__, __LINE__, #COND, ( DETAIL ) ); \
    } while( 0 )

std::string fmt( double v )
{
    std::ostringstream s;
    s << v;
    return s.str();
}

Eligibility allEligible()
{
    Eligibility e;
    e.enabled = true;
    e.playing = true;
    e.audioOutput = true;
    e.dropFrame = true;
    e.conformAllowsAudio = true;
    e.clipHasAudio = true;
    e.syncPending = false;
    e.fpsMatches = true;
    e.paced = true;
    e.audioStarted = true;
    return e;
}

/* ---- the simulated Drop Frame presenter ------------------------------------------------------------------------ */

struct SimConfig
{
    double fps = kFps23976;
    double durationMs = 10000.0;
    bool wired = true;                 // the Controller is wired (false: today's base behaviour)
    bool applyCatchUp = true;          // false: a presenter whose catch-ups never take effect
    int startFrame = 100;
    // the render time of the n-th dispatched frame (ms, >= 1)
    std::function<double( int n )> renderMs;
    // the stamp offset of the n-th present as the GUI thread reads it (present jitter, ms)
    std::function<double( int n )> presentStampJitterMs;
    // called after the n-th present's onPresent (MainWindow's Auto-quality block sits after the consumer)
    std::function<void( int n, double nowMs, Controller &c )> afterPresent;
    // drawFrameReady's order (adversary A1 on 5a8f73b3): when a frame is ready and the renderer idle, the early advance
    // (timerFrameEvent) ticks BEFORE that frame is presented (finishPresentedFrame). false: the pending route's tail
    // advance after the present.
    bool earlyAdvance = false;
};

struct PresentRecord
{
    int index = 0;
    double nowMs = 0.0;
    int frame = 0;
    double driftMs = 0.0;
    Decision decision;
    bool correctionInFlight = false;   // a catch-up was pending or settling when onPresent ran
    bool settlesCatchUp = false;       // the first present showing a catch-up's landing
};

struct SimResult
{
    std::vector<PresentRecord> presents;
    int catchUps = 0;
    int resyncs = 0;
    int suppressed = 0;
    double maxAbsDriftMs = 0.0;
    double minDriftMs = 0.0;
    std::vector<double> resyncTimesMs;
    std::vector<double> catchUpTimesMs;   // the ticks that took a catch-up
    std::vector<Cause> catchUpCauses;
};

SimResult simulate( const SimConfig &cfg )
{
    SimResult out;
    Controller c;
    playback_native_pace::NativePaceGuard guard;
    guard.reset();
    const Eligibility elig = allEligible();
    const double fps = cfg.fps;
    const double periodMs = 1000.0 / fps;

    double pos = cfg.startFrame;
    bool rendering = false;
    double doneAt = 0.0;
    int renderFrame = 0;
    int lastDispatched = std::numeric_limits<int>::min();
    int dispatchCount = 0;
    int presentCount = 0;
    bool pendingAdvance = false;
    double lastTickMs = 0.0;
    bool audioAnchored = false;
    int audioFrame = 0;
    double audioMs = 0.0;
    int settleFrame = std::numeric_limits<int>::min();
    bool settleArmed = false;
    double settleAppliedMs = 0.0;

    auto dispatch = [&]( double t )
    {
        const int f = static_cast<int>( std::floor( pos ) );
        if( f == lastDispatched ) return;
        double r = cfg.renderMs ? cfg.renderMs( dispatchCount ) : 20.0;
        if( r < 1.0 ) r = 1.0;
        ++dispatchCount;
        rendering = true;
        renderFrame = f;
        doneAt = t + r;
        lastDispatched = f;
    };

    auto tick = [&]( double t, bool hadPending )
    {
        int elapsed = static_cast<int>( t - lastTickMs );
        lastTickMs = t;
        int td = playback_native_pace::shapedTickTimeDiffMs( elapsed, fps, false, true, hadPending );
        td = playback_fps_meter::frameBoundedTickTimeDiffMs( td, fps );
        const double request = playback_fps_meter::dropFrameRequestFrames( fps, td );
        // MainWindow: m_avSync.onTick right before the grant, takeCatchUpFrames inside it, noteCatchUpApplied after. r5 (pass 11
        // A2): onTick gets the tick's own request, as MainWindow passes it
        const Decision tickDecision = cfg.wired ? c.onTick( elig, pos, t, fps, std::numeric_limits<double>::infinity(), request ) : Decision();
        const double catchUp = cfg.wired ? c.takeCatchUpFrames() : 0.0;
        const double granted = guard.grant(
            playback_av_sync::withCatchUp( request, cfg.applyCatchUp ? catchUp : 0.0, playback_fps_meter::kMaxTickFrames ), t, fps );
        pos += granted;
        if( cfg.wired )
        {
            if( catchUp > 0.0 )
            {
                ++out.catchUps;
                out.catchUpTimesMs.push_back( t );
                out.catchUpCauses.push_back( tickDecision.cause );
                settleFrame = static_cast<int>( std::floor( pos + 1e-9 ) );
                settleArmed = true;
                settleAppliedMs = t;
            }
            c.noteCatchUpApplied( pos, t );
        }
        dispatch( t );
    };

    auto present = [&]( double t, int renderFrame )
    {
        guard.notePresent( t, fps );
        const double stamp = t + ( cfg.presentStampJitterMs ? cfg.presentStampJitterMs( presentCount ) : 0.0 );
        PresentRecord rec;
        rec.index = presentCount;
        rec.nowMs = stamp;
        rec.frame = renderFrame;
        if( !audioAnchored )
        {
            // Play: the first present's consumer applies the requested sync (onPresent saw it pending: ineligible)
            Eligibility pendingElig = elig;
            pendingElig.syncPending = true;
            if( cfg.wired ) c.onPresent( pendingElig, renderFrame, pos, stamp, fps );
            audioAnchored = true;
            audioFrame = renderFrame;
            audioMs = stamp;
            if( cfg.wired ) c.anchor( renderFrame, stamp );
        }
        else if( cfg.wired )
        {
            // in flight: pending, or settling on a landing this present does not show yet (and not timed out)
            rec.correctionInFlight = c.catchUpPending()
                || ( c.settling() && renderFrame < settleFrame
                     && stamp - settleAppliedMs < playback_av_sync::kSettleTimeoutFrames * periodMs );
            rec.decision = c.onPresent( elig, renderFrame, pos, stamp, fps );
            if( rec.decision.action == Action::ResyncAudio )
            {
                // the consumer below applies it at this present (syncAndPlay) and its applied branch re-anchors
                audioFrame = renderFrame;
                audioMs = stamp;
                c.anchor( renderFrame, stamp );
                c.landResync( c.bookAppliedResync( rec.decision.cause, stamp ), stamp );   // r6: applied, and its ticket lands
                ++out.resyncs;
                out.resyncTimesMs.push_back( stamp );
            }
            else if( rec.decision.action == Action::Suppressed ) ++out.suppressed;
        }
        rec.driftMs = audioFrame * periodMs + ( stamp - audioMs ) - renderFrame * periodMs;
        if( settleArmed && renderFrame >= settleFrame )
        {
            rec.settlesCatchUp = true;
            settleArmed = false;
        }
        if( std::fabs( rec.driftMs ) > out.maxAbsDriftMs ) out.maxAbsDriftMs = std::fabs( rec.driftMs );
        if( rec.driftMs < out.minDriftMs ) out.minDriftMs = rec.driftMs;
        out.presents.push_back( rec );
        if( cfg.afterPresent ) cfg.afterPresent( presentCount, stamp, c );
        ++presentCount;
        if( pendingAdvance )
        {
            pendingAdvance = false;
            tick( t, true );   // drawFrameReady's tail advance
        }
    };

    // Play at t = 0: the first tick arms the guard and dispatches the frame on the playhead
    tick( 0.0, false );
    for( double t = 1.0; t <= cfg.durationMs; t += 1.0 )
    {
        if( rendering && t >= doneAt )
        {
            const int ready = renderFrame;
            rendering = false;
            if( cfg.earlyAdvance )
            {
                // the early advance ticks (and dispatches the next render) before the ready frame is presented
                const bool hadPending = pendingAdvance;
                pendingAdvance = false;
                tick( t, hadPending );
            }
            present( t, ready );
            continue;
        }
        if( static_cast<long long>( t ) % 8 == 0 )
        {
            if( rendering ) pendingAdvance = true;   // timerFrameEvent: still drawing, advance when presented
            else tick( t, false );
        }
    }
    return out;
}

double renderHalfFps( int ) { return 2000.0 / kFps23976; }   // 83.4 ms: half of 23.976

/* a deterministic +/- jitter source */
struct Lcg
{
    std::uint32_t s;
    explicit Lcg( std::uint32_t seed ) : s( seed ) {}
    double unit() { s = s * 1664525u + 1013904223u; return ( s >> 8 ) / double( 1u << 24 ); }
    double plusMinus( double r ) { return ( unit() * 2.0 - 1.0 ) * r; }
};

QString sourceFile( const char *relative )
{
    const QString path = repo_file_path( QString::fromLatin1( relative ) );
    ASSERT_FALSE( path.isEmpty() );
    QFile file( path );
    ASSERT_TRUE( file.open( QIODevice::ReadOnly | QIODevice::Text ) );
    QTextStream stream( &file );
    return stream.readAll();
}

QString bodyBetween( const QString &source, const QString &signature, const QString &nextSignature )
{
    const int at = source.indexOf( signature );
    const int next = source.indexOf( nextSignature, at );
    if( at < 0 || next <= at ) return QString();
    return source.mid( at, next - at );
}

} // namespace

/* R1: characterization of the base -- no catch-up. Passes on 37aa1916 and documents the bug: on the pending route a
 * half-fps renderer forfeits every stall (the shaped tick and the one-frame carry), so the picture falls behind the
 * wall-clock audio without bound. */
TEST( PlaybackAvSyncPolicy, R1_BaseHalfFpsPendingRouteDriftsPastOneSecondInTenSeconds )
{
    SimConfig cfg;
    cfg.wired = false;
    cfg.renderMs = renderHalfFps;
    const SimResult r = simulate( cfg );
    AV_CHECK( r.presents.size() > 50, "presents=" + fmt( r.presents.size() ) );
    AV_CHECK( r.maxAbsDriftMs > 1000.0, "max_abs_drift_ms=" + fmt( r.maxAbsDriftMs ) );
}

/* R2: the same presenter with the Controller wired as MainWindow wires it. The drift stays bounded (max < 3 T) with
 * ZERO audio resyncs. A sustained half-fps renderer shows each frame 2 periods after its tick, and the pace guard (one
 * frame of carry; the wait for the first present is not owed) never lets the timeline lead the wall clock by more than
 * that one frame, so no catch-up can land the picture closer than about 1 frame behind, plus up to 1 frame of truncation:
 * a settled present is held under T + 1 period there (the strict "settled < T" holds where it is reachable: the transient
 * stalls of R3 and R8). */
TEST( PlaybackAvSyncPolicy, R2_WiredHalfFpsPresenterStaysWithinThreeThresholdsWithNoAudioResync )
{
    SimConfig cfg;
    cfg.renderMs = renderHalfFps;
    const SimResult r = simulate( cfg );
    const double t = playback_av_sync::thresholdMs( cfg.fps );
    const double periodMs = 1000.0 / cfg.fps;
    AV_CHECK( r.catchUps > 0, "catch_ups=" + fmt( r.catchUps ) );
    std::string resyncDetail;
    for( const PresentRecord &p : r.presents )
        if( p.decision.action == Action::ResyncAudio )
            resyncDetail += std::string( " " ) + playback_av_sync::causeName( p.decision.cause ) + "@" + fmt( p.nowMs ) + "/" + fmt( p.decision.driftMs );
    AV_CHECK( r.resyncs == 0, "resyncs=" + fmt( r.resyncs ) + resyncDetail );
    AV_CHECK( r.suppressed == 0, "suppressed=" + fmt( r.suppressed ) );
    AV_CHECK( r.maxAbsDriftMs < 3.0 * t, "max_abs_drift_ms=" + fmt( r.maxAbsDriftMs ) + " T=" + fmt( t ) );
    int settled = 0;
    double earlyMax = 0.0;
    double lateMax = 0.0;
    for( const PresentRecord &p : r.presents )
    {
        double &bucket = p.nowMs >= 5000.0 ? lateMax : earlyMax;
        if( std::fabs( p.driftMs ) > bucket ) bucket = std::fabs( p.driftMs );
        if( !p.settlesCatchUp ) continue;
        ++settled;
        AV_CHECK( std::fabs( p.driftMs ) < t + periodMs, "settled present " + fmt( p.index ) + " drift_ms=" + fmt( p.driftMs ) );
    }
    AV_CHECK( settled > 50, "settled=" + fmt( settled ) );
    // it does not grow: the second half of the run stays at the guard floor plus truncation (two periods, and the
    // simulator's 1 ms present clock: a present lands on the next whole ms, so the cadence is 84 ms, not 83.4)
    AV_CHECK( lateMax <= earlyMax, "late " + fmt( lateMax ) + " > early " + fmt( earlyMax ) );
    AV_CHECK( lateMax < 2.0 * periodMs + 5.0, "late max_abs_drift_ms=" + fmt( lateMax ) );
}

/* R3: a quality change mid-play: steady full fps, then one 400 ms present gap flagged as a QualityChange. */
TEST( PlaybackAvSyncPolicy, R3_QualityChangeGapIsCaughtUpOnTheStallTick )
{
    SimConfig cfg;
    cfg.durationMs = 8000.0;
    int flaggedAt = -1;
    bool slowNext = false;
    cfg.renderMs = [&]( int ) -> double
    {
        if( slowNext ) { slowNext = false; return 400.0; }
        return 20.0;
    };
    cfg.afterPresent = [&]( int n, double nowMs, Controller &c )
    {
        if( flaggedAt < 0 && nowMs >= 4000.0 )
        {
            flaggedAt = n;
            c.noteDiscontinuity( Cause::QualityChange );
            slowNext = true;   // the next dispatched frame renders at the new quality: 400 ms
        }
    };
    const SimResult r = simulate( cfg );
    const double t = playback_av_sync::thresholdMs( cfg.fps );
    AV_CHECK( flaggedAt > 0, "flagged_at=" + fmt( flaggedAt ) );
    double flaggedMs = 0.0;
    for( const PresentRecord &p : r.presents )
    {
        if( p.index == flaggedAt ) flaggedMs = p.nowMs;
        if( p.index <= flaggedAt )
            AV_CHECK( p.decision.action == Action::None, "present " + fmt( p.index ) + " acted before the change" );
    }
    AV_CHECK( r.catchUpTimesMs.empty() || r.catchUpTimesMs.front() > flaggedMs, "a catch-up before the change" );
    // the first catch-up is the stall tick's (on the pending route: the tail advance right after the slow frame's
    // present), labelled QualityChange
    AV_CHECK( !r.catchUpTimesMs.empty(), "no catch-up after the change" );
    if( !r.catchUpTimesMs.empty() )
    {
        AV_CHECK( r.catchUpTimesMs.front() - flaggedMs < 400.0 + 30.0, "first catch-up at +" + fmt( r.catchUpTimesMs.front() - flaggedMs ) );
        AV_CHECK( r.catchUpCauses.front() == Cause::QualityChange,
                  std::string( "cause=" ) + playback_av_sync::causeName( r.catchUpCauses.front() ) );
    }
    const PresentRecord *settled = nullptr;
    for( const PresentRecord &p : r.presents )
        if( !settled && p.index > flaggedAt && p.settlesCatchUp ) settled = &p;
    AV_CHECK( settled != nullptr, "the catch-up never settled" );
    AV_CHECK( std::fabs( settled->driftMs ) < t, "settled drift_ms=" + fmt( settled->driftMs ) );
    AV_CHECK( r.resyncs == 0, "resyncs=" + fmt( r.resyncs ) );
}

/* R4: steady full fps with +/-8 ms present jitter and frame truncation never acts. */
TEST( PlaybackAvSyncPolicy, R4_SteadyFullFpsWithJitterNeverActs )
{
    const double rates[] = { kFps23976, 25.0, 50.0, 60000.0 / 1001.0 };
    for( double fps : rates )
    {
        SimConfig cfg;
        cfg.fps = fps;
        Lcg jitter( 1234u );
        cfg.renderMs = []( int ) { return 3.0; };
        cfg.presentStampJitterMs = [&]( int ) { return jitter.plusMinus( 8.0 ); };
        const SimResult r = simulate( cfg );
        AV_CHECK( r.presents.size() > static_cast<size_t>( fps * 9.0 ), "fps=" + fmt( fps ) + " presents=" + fmt( r.presents.size() ) );
        int acted = 0;
        for( const PresentRecord &p : r.presents )
            if( p.decision.action != Action::None ) ++acted;
        AV_CHECK( acted == 0, "fps=" + fmt( fps ) + " acted=" + fmt( acted ) + " max_abs_drift_ms=" + fmt( r.maxAbsDriftMs ) );
    }
}

/* R5: every ineligible state yields None and moves nothing (the next eligible present still sees a clean controller). */
TEST( PlaybackAvSyncPolicy, R5_IneligibleStatesNeverAct )
{
    const double fps = kFps23976;
    const double lateMs = 500.0;   // far past the threshold
    // the tick asks for catch-ups, the present for resyncs: neither acts when ineligible (video 500 ms late, then ahead)
    auto lateDecision = [&]( const Eligibility &e, bool anchored, Controller &c ) -> Decision
    {
        if( anchored ) c.anchor( 100, 0.0 );
        const Decision ahead = c.onPresent( e, 100 + 50, 100.0 + 50, lateMs, fps );   // video far ahead
        if( ahead.action != Action::None ) return ahead;
        return c.onTick( e, 100.0, lateMs + 1.0, fps );
    };
    std::vector<std::pair<std::string, Eligibility>> cases;
    Eligibility e;
    e = allEligible(); e.playing = false; cases.push_back( { "not playing", e } );
    e = allEligible(); e.audioOutput = false; cases.push_back( { "audio off", e } );
    e = allEligible(); e.dropFrame = false; cases.push_back( { "dfm off", e } );
    e = allEligible(); e.conformAllowsAudio = false; cases.push_back( { "conform active", e } );
    e = allEligible(); e.clipHasAudio = false; cases.push_back( { "no audio", e } );
    e = allEligible(); e.syncPending = true; cases.push_back( { "sync pending", e } );
    e = allEligible(); e.fpsMatches = playback_av_sync::fpsMatchesFor( 30.0, fps ); cases.push_back( { "fps override", e } );
    e = allEligible(); e.enabled = playback_av_sync::enabledFor( "0", false, false ); cases.push_back( { "env 0", e } );
    e = allEligible(); e.enabled = playback_av_sync::enabledFor( "1", false, true ); cases.push_back( { "legacy", e } );
    e = allEligible(); e.enabled = playback_av_sync::enabledFor( nullptr, true, false ); cases.push_back( { "automation isolated", e } );
    e = allEligible(); e.paced = false; cases.push_back( { "unpaced (A4)", e } );
    e = allEligible(); e.audioStarted = false; cases.push_back( { "audio start failed or pending (A3)", e } );
    for( const auto &kase : cases )
    {
        Controller c;
        const Decision d = lateDecision( kase.second, true, c );
        AV_CHECK( d.action == Action::None, kase.first );
        AV_CHECK( c.takeCatchUpFrames() == 0.0, kase.first + ": a catch-up was queued" );
        AV_CHECK( !c.catchUpPending() && !c.settling() && c.ineffectiveCount() == 0, kase.first + ": state moved" );
    }
    {
        Controller c;   // no anchor
        const Decision d = lateDecision( allEligible(), false, c );
        AV_CHECK( d.action == Action::None, "no anchor" );
        AV_CHECK( c.takeCatchUpFrames() == 0.0, "no anchor: a catch-up was queued" );
    }
    {
        Controller c;   // cleared anchor (stop, forget, Play)
        c.anchor( 100, 0.0 );
        c.clearAnchor();
        AV_CHECK( !c.anchorValid(), "clearAnchor left the anchor" );
        AV_CHECK( c.onPresent( allEligible(), 150, 150.0, lateMs, fps ).action == Action::None, "cleared anchor (present)" );
        AV_CHECK( c.onTick( allEligible(), 100.0, lateMs, fps ).action == Action::None, "cleared anchor (tick)" );
    }
    {
        Eligibility on = allEligible();
        on.enabled = playback_av_sync::enabledFor( "1", true, false );   // automation-isolated with env "1"
        AV_CHECK( playback_av_sync::eligible( on ), "automation isolated + env 1 must be eligible" );
        Controller c;
        c.anchor( 100, 0.0 );
        AV_CHECK( c.onTick( on, 100.0, lateMs, fps ).action == Action::CatchUpVideo, "automation isolated + env 1 must catch up" );
        Controller a;
        a.anchor( 100, 0.0 );
        AV_CHECK( a.onPresent( on, 150, 150.0, lateMs, fps ).action == Action::ResyncAudio, "automation isolated + env 1 must resync" );
    }
}

/* R6: the ResyncAudio path asks through requestPlaybackAudioSync() and never writes m_tryToSyncAudio itself; the
 * consumer's duplicate-sync memo stays as it was. (static_assert at the top of this file.) */
TEST( PlaybackAvSyncPolicy, R6_ResyncGoesThroughTheConformGatedHelperAndTheMemoStands )
{
    const QString source = sourceFile( "platform/qt/MainWindow.cpp" );
    const QString finish = bodyBetween( source, QStringLiteral( "void MainWindow::finishPresentedFrame(" ),
                                         QStringLiteral( "const double overlay_start = mlv_stage_timing_now();" ) );
    ASSERT_FALSE( finish.isEmpty() );
    // r2 (A5 on 2a06342c): the check moved into runAvSyncPresentCheck, which the present (or the deferred paint) calls
    ASSERT_TRUE( finish.contains( QStringLiteral( "runAvSyncPresentCheck(" ) ) );
    const QString block = bodyBetween( source, QStringLiteral( "void MainWindow::runAvSyncPresentCheck(" ), QStringLiteral( "\n}\n" ) );
    ASSERT_TRUE( block.contains( QStringLiteral( "m_avSync.onPresent(" ) ) );
    ASSERT_TRUE( block.contains( QStringLiteral( "playback_av_sync::Action::ResyncAudio" ) ) );
    ASSERT_TRUE( block.contains( QStringLiteral( "requestPlaybackAudioSync();" ) ) );
    ASSERT_FALSE( block.contains( QStringLiteral( "m_tryToSyncAudio =" ) ) );
    ASSERT_FALSE( block.contains( QStringLiteral( "m_tryToSyncAudio=" ) ) );
    // the memo itself is unchanged
    ASSERT_TRUE( playback_audio_start::isDuplicateSync( 100, 1.0, 100, 1.05 ) );
    ASSERT_FALSE( playback_audio_start::isDuplicateSync( 100, 1.0, 100, 1.0 + playback_av_sync::kMinAudioResyncIntervalMs / 1000.0 ) );
}

/* R7: storm limits, and the ineffective catch-up escalation. */
TEST( PlaybackAvSyncPolicy, R7_ResyncStormIsRateLimitedAndIneffectiveCatchUpsEscalateOnce )
{
    const double fps = kFps23976;
    const double periodMs = 1000.0 / fps;
    {
        // the picture is two frames AHEAD of the audio on every present for 5 s. Re-pinned in r5 (Grok CoS G7: the limits are
        // booked where a resync is APPLIED): each resync is applied and re-anchored where the audio was, so the drift persists
        Controller c;
        c.anchor( 100, 0.0 );
        std::vector<double> resyncs;
        int suppressed = 0;
        int presents = 0;
        for( double now = periodMs; now <= 5000.0; now += periodMs )
        {
            const int audioFrame = 100 + static_cast<int>( std::floor( now / periodMs + 1e-9 ) );
            const Decision d = c.onPresent( allEligible(), audioFrame + 2, audioFrame + 2.0, now, fps );
            ++presents;
            if( d.action == Action::ResyncAudio )
            {
                resyncs.push_back( now );
                AV_CHECK( d.cause == Cause::AudioBehind, "cause" );
                c.anchor( audioFrame, now );   // applied; the audio lands two frames behind the picture again
                c.landResync( c.bookAppliedResync( d.cause, now ), now );
            }
            else if( d.action == Action::Suppressed ) ++suppressed;
            else AV_CHECK( false, "present at " + fmt( now ) + " neither resynced nor was suppressed" );
        }
        AV_CHECK( !resyncs.empty(), "no resync" );
        AV_CHECK( suppressed == presents - static_cast<int>( resyncs.size() ), "suppressed=" + fmt( suppressed ) );
        for( size_t i = 0; i < resyncs.size(); ++i )
        {
            if( i ) AV_CHECK( resyncs[i] - resyncs[i - 1] >= playback_av_sync::kMinAudioResyncIntervalMs, "interval at " + fmt( resyncs[i] ) );
            int inWindow = 0;
            for( double t : resyncs )
                if( t <= resyncs[i] && resyncs[i] - t < playback_av_sync::kStormWindowMs ) ++inWindow;
            AV_CHECK( inWindow <= playback_av_sync::kStormMaxAudioResyncs, "storm window at " + fmt( resyncs[i] ) + " held " + fmt( inWindow ) );
        }
    }
    {
        // a presenter whose catch-ups never take effect
        SimConfig cfg;
        cfg.applyCatchUp = false;
        cfg.renderMs = renderHalfFps;
        const SimResult r = simulate( cfg );
        // the catch-ups are the ticks' (taken, never applied); the first action of a present is the resync they escalate to
        std::vector<const PresentRecord *> acts;
        for( const PresentRecord &p : r.presents )
            if( p.decision.action != Action::None ) acts.push_back( &p );
        AV_CHECK( !acts.empty(), "no present acted" );
        if( !acts.empty() )
        {
            AV_CHECK( acts[0]->decision.action == Action::ResyncAudio,
                      std::string( "first act=" ) + playback_av_sync::actionName( acts[0]->decision.action ) );
            AV_CHECK( acts[0]->decision.cause == Cause::Ineffective,
                      std::string( "cause=" ) + playback_av_sync::causeName( acts[0]->decision.cause ) );
            AV_CHECK( acts[0]->decision.driftMs >= playback_av_sync::kMinIneffectiveAudioResyncDriftMs,
                      "ineffective resync fired below emergency floor: drift=" + fmt( acts[0]->decision.driftMs ) );
            int before = 0;
            for( double at : r.catchUpTimesMs )
                if( at < acts[0]->nowMs ) ++before;
            AV_CHECK( before >= playback_av_sync::kMaxIneffectiveCatchUps, "catch-ups before the first resync=" + fmt( before ) );
        }
        if( acts.size() >= 2 )
            AV_CHECK( acts[1]->decision.action != Action::ResyncAudio || acts[1]->nowMs - acts[0]->nowMs >= playback_av_sync::kMinAudioResyncIntervalMs,
                      "a second resync followed at once" );
        for( size_t i = 0; i < r.resyncTimesMs.size(); ++i )
        {
            if( i ) AV_CHECK( r.resyncTimesMs[i] - r.resyncTimesMs[i - 1] >= playback_av_sync::kMinAudioResyncIntervalMs, "interval" );
            int inWindow = 0;
            for( double t : r.resyncTimesMs )
                if( t <= r.resyncTimesMs[i] && r.resyncTimesMs[i] - t < playback_av_sync::kStormWindowMs ) ++inWindow;
            AV_CHECK( inWindow <= playback_av_sync::kStormMaxAudioResyncs, "storm window held " + fmt( inWindow ) );
        }
    }
}

/* R8: never a second correction while one is pending or settling; a catch-up never drives the drift below -T. */
TEST( PlaybackAvSyncPolicy, R8_NoDoubleCorrectionAndNoPingPong )
{
    std::vector<SimConfig> configs;
    {
        SimConfig cfg;
        cfg.renderMs = renderHalfFps;
        configs.push_back( cfg );
    }
    {
        SimConfig cfg;   // a renderer that stalls 300 ms every 2 s (warm-ups)
        cfg.renderMs = []( int n ) { return ( n % 48 ) == 47 ? 300.0 : 20.0; };
        configs.push_back( cfg );
    }
    {
        SimConfig cfg;   // a third-fps renderer at 59.94
        cfg.fps = 60000.0 / 1001.0;
        cfg.renderMs = []( int ) { return 50.0; };
        configs.push_back( cfg );
    }
    for( const SimConfig &cfg : configs )
    {
        const SimResult r = simulate( cfg );
        const double t = playback_av_sync::thresholdMs( cfg.fps );
        AV_CHECK( r.catchUps > 0, "fps=" + fmt( cfg.fps ) + " catch_ups=" + fmt( r.catchUps ) );
        for( const PresentRecord &p : r.presents )
            if( p.correctionInFlight )
                AV_CHECK( p.decision.action != Action::CatchUpVideo, "a second catch-up at present " + fmt( p.index ) );
        AV_CHECK( r.minDriftMs > -t, "fps=" + fmt( cfg.fps ) + " min_drift_ms=" + fmt( r.minDriftMs ) );
        // a renderer at a third of native (3-frame latency) may take ONE audio resync to absorb the guard floor once
        // (adversary A1 on 2e678116: landings past T + 1 period escalate); the others take none, and none repeats
        const int maxResyncs = &cfg == &configs[2] ? 1 : 0;
        AV_CHECK( r.resyncs <= maxResyncs, "fps=" + fmt( cfg.fps ) + " resyncs=" + fmt( r.resyncs ) );
        if( &cfg == &configs[1] )
        {
            // the owner's case (warm-up stalls of a full-fps renderer): every catch-up lands inside the threshold
            int settled = 0;
            for( const PresentRecord &p : r.presents )
            {
                if( !p.settlesCatchUp ) continue;
                ++settled;
                AV_CHECK( std::fabs( p.driftMs ) < t, "warm-up settled present " + fmt( p.index ) + " drift_ms=" + fmt( p.driftMs ) );
            }
            AV_CHECK( settled >= 4, "warm-up settled=" + fmt( settled ) );
        }
    }
    {
        // directly: a catch-up is taken once; a present never asks for another; the next tick measures from the
        // timeline the catch-up moved, so it does not repeat it
        const double fps = kFps23976;
        Controller c;
        c.anchor( 100, 0.0 );
        const Decision first = c.onTick( allEligible(), 100.2, 500.0, fps );
        ASSERT_TRUE( first.action == Action::CatchUpVideo );
        const double frames = c.takeCatchUpFrames();
        ASSERT_TRUE( frames > 0.0 );
        ASSERT_EQ( 0.0, c.takeCatchUpFrames() );
        c.noteCatchUpApplied( 100.2 + frames, 500.0 );
        ASSERT_TRUE( c.onPresent( allEligible(), 101, 100.2 + frames, 530.0, fps ).action == Action::None );   // still settling
        // 20 ms later the timeline has also moved by its own request (20 ms of frames)
        ASSERT_TRUE( c.onTick( allEligible(), 100.2 + frames + 20.0 * fps / 1000.0, 520.0, fps ).action == Action::None );
        ASSERT_EQ( 0.0, c.takeCatchUpFrames() );
    }
}

/* R9: the env matrix, the thresholds, and non-finite inputs. */
TEST( PlaybackAvSyncPolicy, R9_EnvMatrixThresholdsAndNonFiniteInputs )
{
    using playback_av_sync::enabledFor;
    ASSERT_FALSE( enabledFor( nullptr, false, true ) );
    ASSERT_FALSE( enabledFor( "1", false, true ) );
    ASSERT_FALSE( enabledFor( "1", true, true ) );
    ASSERT_FALSE( enabledFor( "0", false, false ) );
    ASSERT_FALSE( enabledFor( "0", true, false ) );
    ASSERT_TRUE( enabledFor( "1", false, false ) );
    ASSERT_TRUE( enabledFor( "1", true, false ) );
    ASSERT_TRUE( enabledFor( nullptr, false, false ) );
    ASSERT_FALSE( enabledFor( nullptr, true, false ) );
    ASSERT_TRUE( enabledFor( "", false, false ) );
    ASSERT_FALSE( enabledFor( "yes", true, false ) );

    ASSERT_NEAR( 62.5625, playback_av_sync::thresholdMs( kFps23976 ), 1e-3 );
    ASSERT_NEAR( 45.0, playback_av_sync::thresholdMs( 60.0 ), 1e-9 );
    ASSERT_NEAR( 60.0, playback_av_sync::thresholdMs( 25.0 ), 1e-9 );
    ASSERT_EQ( 0.0, playback_av_sync::thresholdMs( 0.0 ) );
    ASSERT_EQ( 0.0, playback_av_sync::thresholdMs( -24.0 ) );
    ASSERT_EQ( 0.0, playback_av_sync::thresholdMs( std::numeric_limits<double>::infinity() ) );
    ASSERT_EQ( 0.0, playback_av_sync::thresholdMs( std::numeric_limits<double>::quiet_NaN() ) );
    ASSERT_FALSE( playback_av_sync::fpsMatchesFor( 24.0, std::numeric_limits<double>::quiet_NaN() ) );
    ASSERT_FALSE( playback_av_sync::fpsMatchesFor( std::numeric_limits<double>::quiet_NaN(), 24.0 ) );
    ASSERT_TRUE( playback_av_sync::fpsMatchesFor( 23.976, kFps23976 ) );
    ASSERT_FALSE( playback_av_sync::fpsMatchesFor( 25.0, kFps23976 ) );
    ASSERT_FALSE( playback_av_sync::fpsMatchesFor( 24.1, kFps23976 ) );

    const double nan = std::numeric_limits<double>::quiet_NaN();
    const double inf = std::numeric_limits<double>::infinity();
    const double badFps[] = { 0.0, -1.0, nan, inf };
    for( double fps : badFps )
    {
        Controller c;
        c.anchor( 100, 0.0 );
        AV_CHECK( c.onPresent( allEligible(), 150, 150.0, 500.0, fps ).action == Action::None, "fps=" + fmt( fps ) );
        AV_CHECK( c.onTick( allEligible(), 100.0, 500.0, fps ).action == Action::None, "tick fps=" + fmt( fps ) );
        AV_CHECK( c.takeCatchUpFrames() == 0.0, "fps=" + fmt( fps ) );
    }
    {
        Controller c;
        c.anchor( 100, 0.0 );
        AV_CHECK( c.onPresent( allEligible(), 150, 150.0, nan, kFps23976 ).action == Action::None, "now nan" );
        AV_CHECK( c.onPresent( allEligible(), 150, nan, 500.0, kFps23976 ).action == Action::None, "timeline nan" );
        AV_CHECK( c.onPresent( allEligible(), 150, inf, 500.0, kFps23976 ).action == Action::None, "timeline inf" );
        AV_CHECK( c.onTick( allEligible(), 100.0, nan, kFps23976 ).action == Action::None, "tick now nan" );
        AV_CHECK( c.onTick( allEligible(), nan, 500.0, kFps23976 ).action == Action::None, "tick timeline nan" );
        AV_CHECK( c.onTick( allEligible(), -inf, 500.0, kFps23976 ).action == Action::None, "tick timeline -inf" );
        AV_CHECK( c.takeCatchUpFrames() == 0.0, "a non-finite input queued frames" );
        c.anchor( 100, nan );
        AV_CHECK( !c.anchorValid(), "a non-finite anchor is not an anchor" );
    }
    {
        // the catch-up is bounded by kMaxCatchUpMs
        Controller c;
        c.anchor( 100, 0.0 );
        const Decision d = c.onTick( allEligible(), 100.0, 60000.0, kFps23976 );
        ASSERT_TRUE( d.action == Action::CatchUpVideo );
        ASSERT_TRUE( d.catchUpFrames <= playback_av_sync::kMaxCatchUpMs * kFps23976 / 1000.0 + 1e-9 );
    }
    {
        // A7: the request with its catch-up never passes the tick's request bound; a bad catch-up adds nothing
        using playback_av_sync::withCatchUp;
        const double bound = playback_fps_meter::kMaxTickFrames;
        ASSERT_EQ( bound, withCatchUp( bound, 9.0, bound ) );
        ASSERT_EQ( bound, withCatchUp( bound - 2.0, 9.0, bound ) );
        ASSERT_EQ( 10.0, withCatchUp( 1.0, 9.0, bound ) );
        ASSERT_EQ( 1.0, withCatchUp( 1.0, nan, bound ) );
        ASSERT_EQ( 1.0, withCatchUp( 1.0, inf, bound ) );
        ASSERT_EQ( 1.0, withCatchUp( 1.0, -3.0, bound ) );
        ASSERT_EQ( 0.0, withCatchUp( 0.0, 0.0, bound ) );
    }
    {
        // the catch-up log coalescer: one line per interval, carrying the catch-ups it stands for
        playback_av_sync::CatchUpLogCoalescer log;
        int n = 0;
        ASSERT_TRUE( log.note( 0.0, &n ) );
        ASSERT_EQ( 1, n );
        ASSERT_FALSE( log.note( 100.0, &n ) );
        ASSERT_FALSE( log.note( 900.0, &n ) );
        ASSERT_TRUE( log.note( 1000.0, &n ) );
        ASSERT_EQ( 3, n );
        // A11: a non-finite stamp never logs nor poisons the interval
        ASSERT_FALSE( log.note( nan, &n ) );
        ASSERT_FALSE( log.note( 1001.0, nullptr ) );
        ASSERT_TRUE( log.note( 2000.0, &n ) );
        ASSERT_EQ( 3, n );
    }
    {
        // A10: a landing of 110.9999999995 shows frame 110 (the slider truncates): the present of 110 settles it
        Controller c;
        c.anchor( 100, 0.0 );
        ASSERT_TRUE( c.onTick( allEligible(), 100.0, 400.0, 25.0 ).action == Action::CatchUpVideo );
        c.takeCatchUpFrames();
        c.noteCatchUpApplied( 110.9999999995, 420.0 );
        ASSERT_TRUE( c.settling() );
        c.onPresent( allEligible(), 110, 110.9999999995, 440.0, 25.0 );
        ASSERT_FALSE( c.settling() );
        Controller m;   // and a huge landing never converts out of range
        m.anchor( 100, 0.0 );
        m.onTick( allEligible(), 100.0, 400.0, 25.0 );
        m.takeCatchUpFrames();
        m.noteCatchUpApplied( std::numeric_limits<double>::max(), 420.0 );
        m.onPresent( allEligible(), 110, 110.0, 440.0, 25.0 );
        ASSERT_TRUE( m.settling() );
    }
    ASSERT_TRUE( std::string( playback_av_sync::actionName( Action::CatchUpVideo ) ) == "catch_up_video" );
    ASSERT_TRUE( std::string( playback_av_sync::actionName( Action::ResyncAudio ) ) == "resync_audio" );
    ASSERT_TRUE( std::string( playback_av_sync::actionName( Action::Suppressed ) ) == "suppressed" );
    ASSERT_TRUE( std::string( playback_av_sync::causeName( Cause::QualityChange ) ) == "quality_change" );
    ASSERT_TRUE( std::string( playback_av_sync::causeName( Cause::Ineffective ) ) == "ineffective" );
}

/* R10: the MainWindow wiring. */
TEST( PlaybackAvSyncPolicy, R10_MainWindowWiring )
{
    const QString source = sourceFile( "platform/qt/MainWindow.cpp" );
    // the check sits before the audio consumer in finishPresentedFrame
    const int finishAt = source.indexOf( QStringLiteral( "void MainWindow::finishPresentedFrame(" ) );
    ASSERT_TRUE( finishAt >= 0 );
    const int overlayAt = source.indexOf( QStringLiteral( "const double overlay_start = mlv_stage_timing_now();" ), finishAt );
    const int checkAt = source.indexOf( QStringLiteral( "runAvSyncPresentCheck(" ), finishAt );   // r2: the helper (A5)
    ASSERT_TRUE( overlayAt > finishAt );
    ASSERT_TRUE( checkAt > finishAt && checkAt < overlayAt );
    ASSERT_EQ( 1, source.count( QStringLiteral( "m_avSync.onPresent(" ) ) );
    // the consumer's applied branches (legacy and worker) anchor the controller
    const int consumerEnd = source.indexOf( QStringLiteral( "drawFrameNumberLabel( static_cast<int>(displayFrame) );" ), overlayAt );
    ASSERT_TRUE( consumerEnd > overlayAt );
    ASSERT_TRUE( source.mid( overlayAt, consumerEnd - overlayAt ).contains(
        QStringLiteral( "syncAudioAtPresentation(static_cast<int>(displayFrame), splitFirst);" ) ) );
    const QString consumer = bodyBetween( source, QStringLiteral( "void MainWindow::syncAudioAtPresentation(" ),
                                         QStringLiteral( "void MainWindow::finishPresentedFrame(" ) );
    ASSERT_EQ( 2, consumer.count( QStringLiteral( "m_avSync.anchor(" ) ) );
    // the grant line carries the catch-up inside the guard's grant
    const QString handling = bodyBetween( source, QStringLiteral( "void MainWindow::playbackHandling(int timeDiff)" ),
                                          QStringLiteral( "void MainWindow::showPerformanceProfilingDialog( void )" ) );
    ASSERT_FALSE( handling.isEmpty() );
    ASSERT_EQ( 1, handling.count( QStringLiteral(
        "m_playbackPaceGuard.grant( playback_av_sync::withCatchUp( playback_fps_meter::dropFrameRequestFrames( getPlaybackFramerate(), timeDiff ), "
        "playbackConformActive() ? 0.0 : m_avSync.takeCatchUpFrames(), playback_fps_meter::kMaxTickFrames ), paceNowMs, playbackPaceGuardFps() )," ) ) );
    ASSERT_EQ( 1, handling.count( QStringLiteral( "m_avSync.takeCatchUpFrames()" ) ) );
    ASSERT_EQ( 1, handling.count( QStringLiteral( "m_avSync.noteCatchUpApplied( m_newPosDropMode, paceNowMs );" ) ) );
    ASSERT_TRUE( handling.indexOf( QStringLiteral( "m_avSync.noteCatchUpApplied(" ) )
                 > handling.indexOf( QStringLiteral( "m_avSync.takeCatchUpFrames()" ) ) );
    ASSERT_TRUE( handling.contains( QStringLiteral( "m_avSync.clearAnchor();" ) ) );
    // the DFM toggle stops the audio when toggled off while playing, and re-arms it when toggled on
    const QString toggle = bodyBetween( source, QStringLiteral( "connect( ui->actionDropFrameMode," ),
                                        QStringLiteral( "const QString phase3Tooltip" ) );
    ASSERT_FALSE( toggle.isEmpty() );
    ASSERT_TRUE( toggle.contains( QStringLiteral( "m_pAudioPlayback->stop();" ) ) );
    ASSERT_TRUE( toggle.contains( QStringLiteral( "forgetAppliedPlaybackAudioSync();" ) ) );
    ASSERT_TRUE( toggle.contains( QStringLiteral( "requestPlaybackAudioSync();" ) ) );
    ASSERT_TRUE( toggle.contains( QStringLiteral( "ui->actionPlay->isChecked()" ) ) );
    ASSERT_TRUE( toggle.contains( QStringLiteral( "!mlvappPlaybackAudioSyncLegacyRequested()" ) ) );
    // clearAnchor in forget, and in Play
    const QString forget = bodyBetween( source, QStringLiteral( "void MainWindow::forgetAppliedPlaybackAudioSync( void )" ),
                                        QStringLiteral( "void MainWindow::setupPlaybackConformMenu( void )" ) );
    ASSERT_TRUE( forget.contains( QStringLiteral( "m_avSync.clearAnchor();" ) ) );
    const QString play = bodyBetween( source, QStringLiteral( "void MainWindow::on_actionPlay_triggered(bool checked)" ),
                                      QStringLiteral( "void MainWindow::applyEffectiveDualIsoPlaybackSettings( void )" ) );
    ASSERT_TRUE( play.contains( QStringLiteral( "m_avSync.clearAnchor();" ) ) );
    ASSERT_TRUE( play.indexOf( QStringLiteral( "m_avSync.clearAnchor();" ) ) < play.indexOf( QStringLiteral( "if( !doesMlvHaveAudio( m_pMlvObject ) )" ) ) );
    // the discontinuities are flagged (3 original + 1 CPU auto-resolution step)
    ASSERT_EQ( 4, source.count( QStringLiteral( "m_avSync.noteDiscontinuity( playback_av_sync::Cause::QualityChange );" ) ) );
    // the enable switch is resolved once
    ASSERT_EQ( 1, source.count( QStringLiteral( "playback_av_sync::enabledFor(" ) ) );
    // the smoke line is its own qInfo
    // (two adjacent literals in the source)
    const int smokeAt = source.indexOf( QStringLiteral( "\"playback_smoke.av_sync enabled=%1 checks=%2 catch_ups=%3 catch_up_frames=%4 \"" ) );
    ASSERT_TRUE( smokeAt >= 0 );
    const int smokeTail = source.indexOf( QStringLiteral( "\"audio_resyncs=%5 suppressed=%6 max_abs_drift_ms=%7 final_drift_ms=%8\"" ), smokeAt );
    ASSERT_TRUE( smokeTail > smokeAt && smokeTail - smokeAt < 200 );
    // and it is not folded into the summary's .arg chain
    ASSERT_FALSE( source.contains( QStringLiteral( "playback_smoke.summary session=%1 reason=%2 elapsed_ms=%3 av_sync" ) ) );
}

/* R11 (adversary A1 on 5a8f73b3): drawFrameReady ticks its early advance BEFORE it presents the ready frame, so the
 * tick that holds a stall's credit runs before that frame's present. The catch-up must be decided on that very tick
 * (not at the next present), or the guard forfeits the stall and the next tick only has two frames of credit. */
TEST( PlaybackAvSyncPolicy, R11_EarlyAdvanceOrderRepaysAQualityStallOnTheStallTick )
{
    SimConfig cfg;
    cfg.earlyAdvance = true;
    cfg.durationMs = 8000.0;
    int flaggedAt = -1;
    double flaggedMs = 0.0;
    bool slowNext = false;
    cfg.renderMs = [&]( int ) -> double
    {
        if( slowNext ) { slowNext = false; return 400.0; }
        return 20.0;
    };
    cfg.afterPresent = [&]( int n, double nowMs, Controller &c )
    {
        if( flaggedAt < 0 && nowMs >= 4000.0 )
        {
            flaggedAt = n;
            flaggedMs = nowMs;
            c.noteDiscontinuity( Cause::QualityChange );
            slowNext = true;
        }
    };
    const SimResult r = simulate( cfg );
    const double t = playback_av_sync::thresholdMs( cfg.fps );
    AV_CHECK( flaggedAt > 0, "flagged_at=" + fmt( flaggedAt ) );
    // the stall tick itself (the first catch-up after the flag) takes it, not a tick a frame later
    double firstCatchUpMs = -1.0;
    for( double at : r.catchUpTimesMs )
        if( firstCatchUpMs < 0.0 && at > flaggedMs ) firstCatchUpMs = at;
    AV_CHECK( firstCatchUpMs > 0.0, "no catch-up after the stall" );
    AV_CHECK( firstCatchUpMs - flaggedMs < 400.0 + 60.0, "first catch-up at +" + fmt( firstCatchUpMs - flaggedMs ) + " ms" );
    const PresentRecord *settled = nullptr;
    double lateMax = 0.0;
    for( const PresentRecord &p : r.presents )
    {
        if( !settled && p.index > flaggedAt && p.settlesCatchUp ) settled = &p;
        if( p.nowMs >= flaggedMs + 1000.0 && std::fabs( p.driftMs ) > lateMax ) lateMax = std::fabs( p.driftMs );
    }
    AV_CHECK( settled != nullptr, "the catch-up never settled" );
    if( settled ) AV_CHECK( std::fabs( settled->driftMs ) < t, "settled drift_ms=" + fmt( settled->driftMs ) );
    AV_CHECK( lateMax < t, "drift a second after the stall: max_abs_drift_ms=" + fmt( lateMax ) );
    AV_CHECK( r.resyncs == 0, "resyncs=" + fmt( r.resyncs ) );
}

/* R12 (adversary A2 on 5a8f73b3): a catch-up is only ever applied by a tick that is itself eligible: a request computed
 * before Audio Output went off (or a seek raised a pending sync) is never taken afterwards. */
TEST( PlaybackAvSyncPolicy, R12_NoCatchUpOutlivesItsEligibility )
{
    const double fps = 25.0;
    Controller c;
    c.anchor( 100, 0.0 );
    c.onPresent( allEligible(), 100, 100.0, 400.0, fps );   // 400 ms late
    Eligibility audioOff = allEligible();
    audioOff.audioOutput = false;
    c.onPresent( audioOff, 101, 101.0, 440.0, fps );
    AV_CHECK( c.takeCatchUpFrames() == 0.0, "a stale catch-up survived Audio Output going off" );
    Controller s;
    s.anchor( 100, 0.0 );
    s.onPresent( allEligible(), 100, 100.0, 400.0, fps );
    Eligibility seekPending = allEligible();
    seekPending.syncPending = true;
    s.onPresent( seekPending, 500, 500.0, 440.0, fps );
    AV_CHECK( s.takeCatchUpFrames() == 0.0, "a stale catch-up survived a seek's pending sync" );
    // the tick path: a catch-up queued by one tick and not taken is gone at the next tick, eligible or not
    Controller k;
    k.anchor( 100, 0.0 );
    AV_CHECK( k.onTick( allEligible(), 100.0, 400.0, fps ).action == Action::CatchUpVideo, "tick did not catch up" );
    AV_CHECK( k.onTick( audioOff, 101.0, 440.0, fps ).action == Action::None, "ineligible tick acted" );
    AV_CHECK( k.takeCatchUpFrames() == 0.0, "a stale tick catch-up survived Audio Output going off" );
    Controller j;
    j.anchor( 100, 0.0 );
    j.onTick( allEligible(), 100.0, 400.0, fps );
    j.onTick( seekPending, 500.0, 440.0, fps );
    AV_CHECK( j.takeCatchUpFrames() == 0.0, "a stale tick catch-up survived a seek" );
}

/* R13 (adversary A3, A4, A5, A6, A7 on 5a8f73b3): the MainWindow / AudioPlayback wiring that closes them. */
TEST( PlaybackAvSyncPolicy, R13_AdversaryWiringClosures )
{
    const QString source = sourceFile( "platform/qt/MainWindow.cpp" );
    const QString eligibility = bodyBetween( source, QStringLiteral( "playback_av_sync::Eligibility MainWindow::playbackAvSyncEligibility( void )" ),
                                             QStringLiteral( "\n}\n" ) );
    // A4: the guard must be a real ceiling: an unpaced run (pace 0: grant returns any request) is ineligible
    AV_CHECK( eligibility.contains( QStringLiteral( "e.paced = playbackPaceGuardFps() > 0.0;" ) ), "A4 paced" );
    // A3 (5a8f73b3) / A2 (2e678116): no clock from a sync that failed, went stale or has not landed: the LAST posted
    // sync ticket must be the last one the audio thread handed over
    AV_CHECK( eligibility.contains( QStringLiteral( "m_pAudioPlayback->lastLandedSyncTicket() == postedSync" ) ), "A2/A3 landed ticket" );
    const QString audioSrc = sourceFile( "platform/qt/AudioPlayback.cpp" );
    // (re-pinned in r2: A1 on 2a06342c keys it on the report's own handover)
    // (r7, deliberate re-pin for pass 16 A2: the note carries the worker-side watch)
    // (r15/r17: noteSyncOutcome atomically adjudicates sessionCurrent -> deliveredPcm -> fencedNoAudio + report.stale + landed under m_reportMutex)
    AV_CHECK( audioSrc.contains( QStringLiteral( "noteSyncOutcome( ticket, watch, session, report );" ) ),
              "A2 the ticket is published only for a handed-over, current sync" );
    // A7: the request plus the catch-up stays inside the tick's request bound
    const QString handling = bodyBetween( source, QStringLiteral( "void MainWindow::playbackHandling(int timeDiff)" ),
                                          QStringLiteral( "void MainWindow::showPerformanceProfilingDialog( void )" ) );
    AV_CHECK( handling.contains( QStringLiteral( "playback_av_sync::withCatchUp(" ) ), "A7 bounded request" );
    AV_CHECK( handling.contains( QStringLiteral( "playback_fps_meter::kMaxTickFrames" ) ), "A7 bound" );
    // A1/A2: the catch-up is decided by the tick that takes it
    const int onTickAt = handling.indexOf( QStringLiteral( "m_avSync.onTick(" ) );
    AV_CHECK( onTickAt >= 0 && onTickAt < handling.indexOf( QStringLiteral( "m_avSync.takeCatchUpFrames()" ) ), "A1 onTick before take" );
    // A5: the catch-up frames booked are the share the guard granted (after the tick), and an audio resync is booked
    // where the consumer applies it
    AV_CHECK( handling.contains( QStringLiteral( "noteAvSyncAction( avSyncTick," ) )
              && handling.contains( QStringLiteral( "appliedCatchUpFrames( grantedDropFrames, avSyncRequestFrames )" ) )
              && handling.indexOf( QStringLiteral( "noteAvSyncAction( avSyncTick," ) ) > handling.indexOf( QStringLiteral( "const double grantedDropFrames" ) ),
              "A5 applied frames after the grant" );
    const QString note = bodyBetween( source, QStringLiteral( "void MainWindow::noteAvSyncAction(" ), QStringLiteral( "\n}\n" ) );
    AV_CHECK( note.contains( QStringLiteral( "m_avSyncCatchUpFramesSum += appliedCatchUpFrames;" ) ), "A5 booked share" );
    AV_CHECK( note.contains( QStringLiteral( "if( !( appliedCatchUpFrames > 0.0 ) ) return;" ) ), "A5 refused catch-up not booked" );
    const QString finish = bodyBetween( source, QStringLiteral( "void MainWindow::finishPresentedFrame(" ),
                                        QStringLiteral( "const double overlay_start = mlv_stage_timing_now();" ) );
    // A5 (5a8f73b3) / A3 (2e678116): an A/V resync is booked only once its sync ticket landed, never at the request
    // (re-pinned in r2: A2 on 2a06342c books by the ticket's own outcome, in settleAvSyncResyncAwait)
    const QString settle = bodyBetween( source, QStringLiteral( "void MainWindow::settleAvSyncResyncAwait( const std::vector<playback_audio_start::SyncOutcomeLog::Outcome> *finals )" ), QStringLiteral( "\n}\n" ) );
    const int bookAt = settle.indexOf( QStringLiteral( "++m_avSyncAudioResyncs" ) );
    const int landedAt = settle.indexOf( QStringLiteral( "playback_audio_start::SyncOutcomeLog::Outcome::Landed" ) );
    AV_CHECK( bookAt > 0 && landedAt > 0 && landedAt < bookAt && source.count( QStringLiteral( "++m_avSyncAudioResyncs" ) ) == 1,
              "A3 resync booked when it lands" );
    AV_CHECK( finish.contains( QStringLiteral( "settleAvSyncResyncAwait();" ) ), "A3 settled at the present" );
    const int overlayAt = source.indexOf( QStringLiteral( "const double overlay_start = mlv_stage_timing_now();" ) );
    const QString delivery = source.mid( overlayAt, source.indexOf( QStringLiteral( "drawFrameNumberLabel( static_cast<int>(displayFrame) );" ), overlayAt ) - overlayAt );
    AV_CHECK( delivery.contains( QStringLiteral( "syncAudioAtPresentation(static_cast<int>(displayFrame), splitFirst);" ) ), "audio consumer at handoff" );
    const QString consumer = bodyBetween( source, QStringLiteral( "void MainWindow::syncAudioAtPresentation(" ),
                                         QStringLiteral( "void MainWindow::finishPresentedFrame(" ) );
    AV_CHECK( consumer.contains( QStringLiteral( "m_avSyncResyncAwaitTickets.push_back( m_pAudioPlayback->lastPostedSyncTicket() );" ) ),
              "A3 the resync's ticket is awaited" );
    // A7 (2e678116), superseded by A5 (2a06342c): the present's drift is read when the frame is shown
    AV_CHECK( finish.contains( QStringLiteral( "m_avSyncShown.atHandOff(" ) ), "A7 displayed stamp" );
    // A6 (2e678116): the booked share drops the rounding residue
    AV_CHECK( handling.contains( QStringLiteral( "playback_av_sync::appliedCatchUpFrames( grantedDropFrames, avSyncRequestFrames )" ) ), "A6 applied share" );
    // A5 (2e678116): the Drop Frame re-arm forces the present that applies it
    const QString toggle = bodyBetween( source, QStringLiteral( "connect( ui->actionDropFrameMode," ), QStringLiteral( "const QString phase3Tooltip" ) );
    AV_CHECK( toggle.contains( QStringLiteral( "m_playbackRedrawAfterResize = true;" ) ) && toggle.contains( QStringLiteral( "m_frameChanged = true;" ) ),
              "A5 forced present" );
    // A6: the worker re-checks its session right before the handover, so a stop posted during a slow reopen wins
    const QString audio = sourceFile( "platform/qt/AudioPlayback.cpp" );
    // (re-pinned in r2: A3 on 2a06342c makes the check and the gate open one step)
    AV_CHECK( audio.contains( QStringLiteral( "m_pEngine->syncCommit( frame, presentWallMs, [this, session, ticket, watch]( auto &&handOver )" ) ), "A6 session at handover" );
}

/* R14 (adversary A1 on 2e678116): a stall longer than kMaxCatchUpMs. The catch-up is capped at 2 s and the guard
 * forfeits the rest, so no later catch-up can repay it; the landings stay far out (920 ms at 25 fps after 3 s), and
 * three of those escalate to ONE audio resync, after which the picture and the audio agree again. */
TEST( PlaybackAvSyncPolicy, R14_AStallBeyondTheCatchUpCapEscalatesToAnAudioResync )
{
    SimConfig cfg;
    cfg.fps = 25.0;
    cfg.earlyAdvance = true;
    cfg.durationMs = 9000.0;
    bool stalled = false;
    double stallStart = 0.0;
    cfg.afterPresent = [&]( int, double nowMs, Controller & ) { if( !stalled && nowMs >= 2000.0 ) { stalled = true; stallStart = nowMs; } };
    cfg.renderMs = [&]( int ) -> double
    {
        if( stalled && stallStart > 0.0 ) { stallStart = -stallStart; return 3000.0; }   // the first render after 2 s
        return 20.0;
    };
    const SimResult r = simulate( cfg );
    const double t = playback_av_sync::thresholdMs( cfg.fps );
    AV_CHECK( stallStart < 0.0, "no stall" );
    const double stallEnd = -stallStart + 3000.0;
    AV_CHECK( r.resyncs >= 1 && r.resyncs <= 2, "resyncs=" + fmt( r.resyncs ) );
    double lateMax = 0.0;
    for( const PresentRecord &p : r.presents )
        if( p.nowMs >= stallEnd + 1500.0 && std::fabs( p.driftMs ) > lateMax ) lateMax = std::fabs( p.driftMs );
    AV_CHECK( lateMax < t, "drift 1.5 s after the stall: max_abs_drift_ms=" + fmt( lateMax ) );
}

/* R15 (adversary A6 on 2e678116): the booked catch-up is the guard's grant past the tick's own request, never the
 * rounding residue of the position arithmetic. */
TEST( PlaybackAvSyncPolicy, R15_TheBookedCatchUpIsTheGrantedShareWithoutRoundingResidue )
{
    using playback_av_sync::appliedCatchUpFrames;
    const double applied = ( 154.0 + 0.025 ) - 154.0;   // 0.025000000000005684
    ASSERT_EQ( 0.0, appliedCatchUpFrames( applied, 0.025 ) );
    ASSERT_NEAR( 0.5, appliedCatchUpFrames( 1.5, 1.0 ), 1e-12 );
    ASSERT_EQ( 0.0, appliedCatchUpFrames( 1.0, 1.5 ) );
    ASSERT_EQ( 0.0, appliedCatchUpFrames( std::numeric_limits<double>::quiet_NaN(), 1.0 ) );
    ASSERT_EQ( 0.0, appliedCatchUpFrames( std::numeric_limits<double>::infinity(), 1.0 ) );
}

/* R16 (r2, adversary A2 on 2a06342c): an A/V resync is booked by its OWN ticket. Ticket 8 (the resync) fails and seek
 * ticket 9 lands: 8 is not landed. A ticket the log no longer holds is never read as landed. */
TEST( PlaybackAvSyncPolicy, R16_AResyncIsBookedByItsOwnTicketOnly )
{
    using Log = playback_audio_start::SyncOutcomeLog;
    Log log;
    AV_CHECK( log.outcome( 8 ) == Log::Outcome::Pending, "an unprocessed ticket is pending" );
    log.note( 7, true );
    log.note( 8, false );
    AV_CHECK( log.outcome( 8 ) == Log::Outcome::NotLanded, "the failed ticket is not landed" );
    log.note( 9, true );
    AV_CHECK( log.outcome( 8 ) == Log::Outcome::NotLanded, "the failed ticket read as landed once a later ticket landed" );
    AV_CHECK( log.outcome( 9 ) == Log::Outcome::Landed, "ticket 9 landed" );
    AV_CHECK( log.outcome( 10 ) == Log::Outcome::Pending, "ticket 10 is still queued" );
    AV_CHECK( log.outcome( 0 ) == Log::Outcome::NotLanded, "ticket 0 is no ticket" );
    for( std::uint64_t t = 10; t < 10 + 4 * Log::kCapacity; ++t ) log.note( t, t != 12 );
    AV_CHECK( log.outcome( 9 ) == Log::Outcome::NotLanded, "a ticket the log dropped read as landed" );
    AV_CHECK( log.outcome( 12 ) == Log::Outcome::NotLanded, "a dropped failed ticket read as landed" );
    AV_CHECK( log.outcome( 9 + 4 * Log::kCapacity ) == Log::Outcome::Landed, "the newest ticket is held" );
}

/* R17 (r2, adversary A4 on 2a06342c): 25 fps, early advance, a sustained 200 ms render (5 frames of latency). The pace
 * guard floors the picture about 4 frames behind; the catch-ups hold that floor, and no audio resync rebuilds it. When the
 * catch-ups truly never take effect, the Ineffective escalations are rate limited. */
TEST( PlaybackAvSyncPolicy, R17_ASustainedFiveFrameLatencyHoldsItsFloorWithoutResyncs )
{
    SimConfig cfg;
    cfg.fps = 25.0;
    cfg.earlyAdvance = true;
    cfg.durationMs = 8000.0;
    cfg.renderMs = []( int ) { return 200.0; };
    const SimResult r = simulate( cfg );
    AV_CHECK( r.catchUps > 0, "catch_ups=" + fmt( r.catchUps ) );
    AV_CHECK( r.resyncs == 0, "resyncs=" + fmt( r.resyncs ) );
    AV_CHECK( r.suppressed == 0, "suppressed=" + fmt( r.suppressed ) );
    double earlyMax = 0.0;
    double lateMax = 0.0;
    for( const PresentRecord &p : r.presents )
    {
        double &bucket = p.nowMs >= 4000.0 ? lateMax : earlyMax;
        if( std::fabs( p.driftMs ) > bucket ) bucket = std::fabs( p.driftMs );
    }
    AV_CHECK( lateMax <= earlyMax + 1.0, "late " + fmt( lateMax ) + " > early " + fmt( earlyMax ) );
    AV_CHECK( lateMax < 6.0 * 40.0, "late max_abs_drift_ms=" + fmt( lateMax ) );

    SimConfig never = cfg;
    never.applyCatchUp = false;
    never.durationMs = 12000.0;
    const SimResult n = simulate( never );
    AV_CHECK( n.resyncs >= 1, "never-applied catch-ups did not escalate" );
    for( size_t i = 1; i < n.resyncTimesMs.size(); ++i )
        AV_CHECK( n.resyncTimesMs[i] - n.resyncTimesMs[i - 1] >= playback_av_sync::kIneffectiveResyncIntervalMs,
                  "ineffective escalations " + fmt( n.resyncTimesMs[i - 1] ) + " and " + fmt( n.resyncTimesMs[i] ) );
}

/* R18 (r2, adversary A5 on 2a06342c): a present's drift is read when the frame is SHOWN: a deferred CPU (or GL) paint at its
 * paint, a frame painted before the GUI reached the finish at that paint, never at the later finish entry. */
TEST( PlaybackAvSyncPolicy, R18_ThePresentDriftIsReadAtThePaint )
{
    playback_av_sync::ShownStamp s;
    double at = -1.0;
    AV_CHECK( !s.atHandOff( 104, true, 1160.0, &at ), "a deferred paint was measured at its hand-off" );
    at = -1.0;
    AV_CHECK( s.atPaint( 104, 1240.0, &at ) && at == 1240.0, "the deferred frame's paint stamp=" + fmt( at ) );
    AV_CHECK( !s.atPaint( 104, 1250.0, &at ), "a second paint of the same frame measured it again" );
    // superseded before its paint: never measured
    AV_CHECK( !s.atHandOff( 105, true, 1300.0, &at ), "deferred 105" );
    AV_CHECK( !s.atPaint( 106, 1350.0, &at ), "a later serial's paint measured the superseded frame" );
    // painted inside the present (a synchronous route: paintGL at 1400, its swap returning at 1480 = the hand-off end; the
    // finish entry later still): the hand-off end, never the pre-swap paint report (adversary pass 4 A5 on 50f4cb3f)
    // r3 fix iteration 1 (deliberate re-pin, adversary pass 7 A6 on 86546806): an end 80 ms after the paint report cannot be
    // told from a GUI paused after the swap, so it is not measured; a vsync'd swap (within kHandOffAfterPaintSlackMs) is.
    s.atPaint( 107, 1400.0, &at );
    at = -1.0;
    AV_CHECK( s.atHandOff( 107, false, 1412.0, &at ) && at == 1412.0, "synchronous route stamp=" + fmt( at ) );
    at = -1.0;
    AV_CHECK( !s.atHandOff( 107, false, 1480.0, &at ) && !s.deferred(), "an 80 ms end after the paint report" );
    // no surface reports it (no serial): the end of the hand-off
    at = -1.0;
    AV_CHECK( s.atHandOff( 0, false, 1500.0, &at ) && at == 1500.0, "unreported stamp=" + fmt( at ) );
}

/* R19 (r2, adversary A6 on 2a06342c): the anchor's clock is not audible before its handover plus the queued old output,
 * nor past the end of the clip's audio; checks there neither act nor count as measured. */
TEST( PlaybackAvSyncPolicy, R19_NoCheckReadsAClockThatIsNotAudible )
{
    const double fps = 25.0;
    {
        Controller c;
        c.anchor( 250, 1000.0 );
        Eligibility e = allEligible();
        e.audibleFromMs = 1080.0;   // 80 ms of the old output from frame 100 still plays
        // (r2 pass 5: the picture sits ON the anchor frame; a picture before the anchor is the stale-lap case of R24)
        const Decision early = c.onPresent( e, 250, 250.0, 1040.0, fps );
        // not measured: no threshold reported (every measured check reports at least kMinThresholdMs)
        AV_CHECK( early.action == Action::None && early.thresholdMs < playback_av_sync::kMinThresholdMs, "a check before the content is audible measured" );
        AV_CHECK( c.onTick( e, 250.0, 1040.0, fps ).action == Action::None, "a tick before the content is audible caught up" );
        AV_CHECK( c.takeCatchUpFrames() == 0.0, "queued before audible" );
        AV_CHECK( c.onTick( e, 250.0, 1100.0, fps ).action == Action::CatchUpVideo, "an audible late picture did not catch up" );
    }
    {
        Controller c;
        c.anchor( 50, 0.0 );   // 2000 ms on a clip with 1 s of PCM: the gate clamped to the end
        Eligibility e = allEligible();
        e.audioEndMs = 1000.0;
        AV_CHECK( c.onTick( e, 50.0, 400.0, fps ).action == Action::None, "a tick chased a clock past the end of the audio" );
        const Decision ahead = c.onPresent( e, 70, 70.0, 400.0, fps );
        AV_CHECK( ahead.action == Action::None && ahead.thresholdMs < playback_av_sync::kMinThresholdMs, "a present past the end of the audio measured" );
        e.audioEndMs = 1e9;
        AV_CHECK( c.onTick( e, 50.0, 400.0, fps ).action == Action::CatchUpVideo, "inside the audio it catches up" );
    }
}

/* R20 (r2, advisories A7/A8 on 2a06342c): the combined request never passes the bound, and an ineligible present drops a
 * catch-up a tick queued and no grant took. */
TEST( PlaybackAvSyncPolicy, R20_BoundedRequestAndNoQueuedCatchUpPastAnIneligiblePresent )
{
    AV_CHECK( playback_av_sync::withCatchUp( 999991.0, 1.0, 999990.0 ) <= 999990.0, "A7 the request passed its bound" );
    Eligibility audioOff = allEligible();
    audioOff.audioOutput = false;
    Eligibility pending = allEligible();
    pending.syncPending = true;
    for( const Eligibility &e : { audioOff, pending } )
    {
        Controller c;
        c.anchor( 100, 0.0 );
        AV_CHECK( c.onTick( allEligible(), 100.0, 400.0, 25.0 ).action == Action::CatchUpVideo, "tick" );
        c.onPresent( e, 101, 101.0, 440.0, 25.0 );
        AV_CHECK( c.takeCatchUpFrames() == 0.0, "A8 a queued catch-up survived an ineligible present" );
    }
}

/* R22 (r2, adversary pass 4 A4 on 50f4cb3f): a catch-up never carries the timeline across the Loop seam (or past the cut's
 * end). 25 fps, cut 1..25 (the seam at 24), anchor frame 20 at 1000 ms, the tick at 1180 ms from 22 with a one-frame
 * request: the audio is at 24.5, but only the room to the seam (24 - 22 - 1 = 1 frame) may be added; with no room, none. */
TEST( PlaybackAvSyncPolicy, R22_ACatchUpNeverCrossesTheLoopSeam )
{
    const double fps = 25.0;
    {
        Controller c;
        c.anchor( 20, 1000.0 );
        const Decision d = c.onTick( allEligible(), 22.0, 1180.0, fps, 24.0 - 22.0 - 1.0 );
        const double frames = c.takeCatchUpFrames();
        AV_CHECK( frames < 1.0, "the catch-up crossed the seam: frames=" + fmt( frames ) + " action=" + playback_av_sync::actionName( d.action ) );
        AV_CHECK( 22.0 + 1.0 + frames < 24.0, "landing " + fmt( 22.0 + 1.0 + frames ) + " reaches the seam" );
    }
    {
        Controller c;
        c.anchor( 20, 1000.0 );
        AV_CHECK( c.onTick( allEligible(), 23.0, 1180.0, fps, 0.0 ).action == Action::None, "no room to the seam: no catch-up" );
        AV_CHECK( c.takeCatchUpFrames() == 0.0, "queued with no room" );
        AV_CHECK( c.ineffectiveCount() == 0, "a catch-up the seam refused was counted" );
    }
    {
        Controller c;   // far from the seam: unchanged
        c.anchor( 20, 1000.0 );
        AV_CHECK( c.onTick( allEligible(), 22.0, 1180.0, fps, 100.0 ).action == Action::CatchUpVideo, "far from the seam" );
        AV_CHECK( std::fabs( c.takeCatchUpFrames() - 2.5 ) < 1e-9, "the full catch-up far from the seam" );
    }
}

/* R23 (r2, adversary pass 4 A1, A3, A5, A6 on 50f4cb3f): the wiring. */
TEST( PlaybackAvSyncPolicy, R23_Pass4WiringClosures )
{
    const QString source = sourceFile( "platform/qt/MainWindow.cpp" );
    const QString audio = sourceFile( "platform/qt/AudioPlayback.cpp" );
    // A1: a handover's outcome is recorded inside the same commit as the gate open, so a stop (whose invalidate waits for
    // the commit) or the smoke end never reads it pending; the forget keeps a still-pending ticket awaited
    // (r7, deliberate re-pin for pass 16 A2: the note carries the worker-side watch)
    AV_CHECK( audio.contains( QStringLiteral( "handOver();\n            noteSyncHandedOver( ticket, watch );" ) ), "A1 outcome inside the commit" );
    const QString forget = bodyBetween( source, QStringLiteral( "void MainWindow::forgetAppliedPlaybackAudioSync( void )" ), QStringLiteral( "\n}\n" ) );
    AV_CHECK( !forget.contains( QStringLiteral( "m_avSyncResyncAwaitTickets.clear();" ) ), "A1 the forget drops pending tickets" );
    // A3: a tick whose start the frame-range fold corrected is sync-pending (its anchor is gone; the correction re-syncs)
    const QString handling = bodyBetween( source, QStringLiteral( "void MainWindow::playbackHandling(int timeDiff)" ),
                                          QStringLiteral( "void MainWindow::showPerformanceProfilingDialog( void )" ) );
    AV_CHECK( handling.contains( QStringLiteral( "if( avSyncStartCorrected ) avSyncTickEligibility.syncPending = true;" ) ), "A3 corrected start" );
    // A4: the tick passes the room to the Loop seam
    AV_CHECK( handling.contains( QStringLiteral( "playback_frame_range::dropFrameLoopWrapAt( ui->spinBoxCutOut->value(), playbackConformActive() ) - dropFrameStart - avSyncRequestFrames" ) ),
              "A4 seam room" );
    // A5: a deferred paint is measured once its paint event returned (after the GL swap / the backing-store flush), and
    // only while that frame is still the newest one handed over
    const QString painted = bodyBetween( source, QStringLiteral( "void MainWindow::noteAvSyncPainted( uint64_t serial, double swapStageTime )" ), QStringLiteral( "\n}\n" ) );
    // (pass 5 A1 on 09877b30: a high-priority event, not a zero timer queued behind other events; a shown frame is measured
    // even when a newer one was handed over since, and dropped only when the anchor moved)
    AV_CHECK( painted.contains( QStringLiteral( "QTimer::singleShot( 0, this," ) ), "A5 after the paint event" );
    AV_CHECK( !painted.contains( QStringLiteral( "postEvent" ) ), "the app-play gate pins MainWindow's postEvent sites" );
    AV_CHECK( painted.contains( QStringLiteral( "if( m_avSync.anchorMs() != anchorMsAtPaint || m_avSync.anchorFrame() != anchorFrameAtPaint ) return;" ) ),
              "A5 the anchor it belongs to" );
    AV_CHECK( !painted.contains( QStringLiteral( "if( m_lastDisplayedPlaybackSerial != serial ) return;" ) ), "pass 5 A1 a shown frame is never dropped" );
    // A6: a sink that failed while playing is no clock
    const QString eligibility = bodyBetween( source, QStringLiteral( "playback_av_sync::Eligibility MainWindow::playbackAvSyncEligibility( void )" ),
                                             QStringLiteral( "\n}\n" ) );
    AV_CHECK( eligibility.contains( QStringLiteral( "if( m_pAudioPlayback->sinkFailed() ) e.audioStarted = false;" ) ), "A6 sink failure" );
    AV_CHECK( audio.contains( QStringLiteral( "m_sinkFailed.store( true );" ) ), "A6 the sink's error is published" );
}

/* R24 (r2, adversary pass 5 A2 on 09877b30): Loop cut 1..101 at 25 fps; the early tick wraps 99.5 to 0.5 before frame 99 is
 * presented, and the consumer anchors the wrap's sync on that old-lap frame 99. The next tick (timeline 0.5, ten frames of
 * credit) must not catch up against the old lap; the next present (frame 0) re-syncs the audio, cause lap. */
TEST( PlaybackAvSyncPolicy, R24_AnAnchorFromThePreviousLapIsNeverChasedAndIsResynced )
{
    const double fps = 25.0;
    Controller c;
    c.anchor( 99, 1000.0 );
    const Decision tick = c.onTick( allEligible(), 0.5, 1400.0, fps, 100.0 );
    AV_CHECK( tick.action == Action::None, std::string( "tick action=" ) + playback_av_sync::actionName( tick.action ) );
    AV_CHECK( c.takeCatchUpFrames() == 0.0, "a catch-up against the previous lap's anchor" );
    const Decision present = c.onPresent( allEligible(), 0, 0.5, 1400.0, fps );
    AV_CHECK( present.action == Action::ResyncAudio && present.cause == Cause::Lap,
              std::string( "present action=" ) + playback_av_sync::actionName( present.action ) + " cause=" + playback_av_sync::causeName( present.cause ) );
    AV_CHECK( std::string( playback_av_sync::causeName( Cause::Lap ) ) == "lap", "cause name" );
    // re-anchored on the new lap, a forward picture is measured as usual
    c.anchor( 0, 1400.0 );
    AV_CHECK( c.onPresent( allEligible(), 1, 1.0, 1440.0, fps ).action == Action::None, "the new lap" );
}

/* R25 (r2, adversary pass 5 A3 on 09877b30): resync ticket 8 blocks in a re-open while sixteen seeks queue tickets 9..24 behind
 * it; all seventeen are processed before the GUI looks. A watched ticket keeps its outcome until released. */
TEST( PlaybackAvSyncPolicy, R25_AWatchedTicketKeepsItsOutcomeThroughTheRing )
{
    using Log = playback_audio_start::SyncOutcomeLog;
    Log log;
    log.watch( 8 );
    AV_CHECK( log.outcome( 8 ) == Log::Outcome::Pending, "watched before it ran" );
    log.note( 8, true );
    for( std::uint64_t t = 9; t <= 24; ++t ) log.note( t, true );
    AV_CHECK( log.outcome( 8 ) == Log::Outcome::Landed, "ticket 8 lost to the ring while watched" );
    log.release( 8 );
    AV_CHECK( log.outcome( 8 ) == Log::Outcome::NotLanded, "released: the ring no longer holds it" );
    // a ticket watched after it ran takes its outcome from the ring
    log.note( 25, false );
    log.watch( 25 );
    for( std::uint64_t t = 26; t <= 60; ++t ) log.note( t, true );
    AV_CHECK( log.outcome( 25 ) == Log::Outcome::NotLanded, "a failed watched ticket" );
    log.watch( 61 );
    log.note( 61, true );
    AV_CHECK( log.outcome( 61 ) == Log::Outcome::Landed, "watched, then landed" );
}

/* R26 (r2, adversary pass 5 A5, A6 on 09877b30): an A/V resync still waiting for the consumer is superseded by any later sync
 * request (a scrub), so the scrub's sync is never booked as an A/V resync; and the PCM end is read before the alignment pad. */
TEST( PlaybackAvSyncPolicy, R26_ALaterSyncRequestSupersedesAWaitingAvResync )
{
    const QString source = sourceFile( "platform/qt/MainWindow.cpp" );
    const QString request = bodyBetween( source, QStringLiteral( "void MainWindow::requestPlaybackAudioSync( void )" ), QStringLiteral( "\n}\n" ) );
    const int clearAt = request.indexOf( QStringLiteral( "m_avSyncResyncRequested = false;" ) );
    const int gateAt = request.indexOf( QStringLiteral( "if( !playback_conform::audioSyncAllowed( playbackConformActive() ) ) return;" ) );
    AV_CHECK( clearAt >= 0 && gateAt > clearAt, "A5 every sync request clears a waiting A/V resync" );
    const QString check = bodyBetween( source, QStringLiteral( "void MainWindow::runAvSyncPresentCheck(" ), QStringLiteral( "\n}\n" ) );
    const int requestAt = check.indexOf( QStringLiteral( "requestPlaybackAudioSync();" ) );
    const int flagAt = check.indexOf( QStringLiteral( "m_avSyncResyncRequested = m_tryToSyncAudio;" ) );
    AV_CHECK( requestAt >= 0 && flagAt > requestAt, "A5 the A/V flag is set after its own request" );
    AV_CHECK( !check.contains( QStringLiteral( "m_avSyncResyncRequested = true;" ) ), "A5 no unconditional flag" );
    const QString audio = sourceFile( "platform/qt/AudioPlayback.cpp" );
    // (r3 fix iteration 2, deliberate re-pin for pass 8 A2: the pad is found, not assumed: the last nonzero frame; R38)
    AV_CHECK( audio.contains( QStringLiteral( "PlaybackAudioGate::audibleFrames( m_content, bytesPerFrame )" ) ), "A6 the alignment pad is not audio" );
    const QString settle = bodyBetween( source, QStringLiteral( "void MainWindow::settleAvSyncResyncAwait( const std::vector<playback_audio_start::SyncOutcomeLog::Outcome> *finals )" ), QStringLiteral( "\n}\n" ) );
    AV_CHECK( settle.contains( QStringLiteral( "m_pAudioPlayback->releaseSyncOutcome( ticket );" ) ), "A3 released once booked" );
    // (r7, deliberate re-pin for pass 16 A2: the audio worker watches the awaited ticket with its note; R7P16A2a/d)
    AV_CHECK( source.contains( QStringLiteral( "m_pAudioPlayback->syncAndPlay( static_cast<int>( displayFrame ), syncAnchorMs, avSyncResync );" ) ), "A3 watched when awaited" );
    AV_CHECK( audio.contains( QStringLiteral( "if( watch ) m_syncOutcomes.watch( ticket );" ) ), "A3 the worker watches it" );
}

/* R21 (r2): the MainWindow / AudioPlayback wiring that closes A1, A2, A3, A5 and A6 on 2a06342c. */
TEST( PlaybackAvSyncPolicy, R21_R2WiringClosures )
{
    const QString source = sourceFile( "platform/qt/MainWindow.cpp" );
    const QString audio = sourceFile( "platform/qt/AudioPlayback.cpp" );
    // A1: a ticket lands only for the sync that handed its content over (the report), never on isPlaying()
    // (r15/r17: noteSyncOutcome atomically adjudicates sessionCurrent -> deliveredPcm -> fencedNoAudio + report.stale + landed under m_reportMutex)
    AV_CHECK( audio.contains( QStringLiteral( "noteSyncOutcome( ticket, watch, session, report );" ) ),
              "A1 landed by the report" );
    AV_CHECK( !audio.contains( QStringLiteral( "m_pEngine->isPlaying() && m_session.isCurrent( session ) ) m_syncLandedTicket.store" ) ),
              "A1 the isPlaying() predicate is gone" );
    // A3: the session check and the gate open are one step
    AV_CHECK( audio.contains( QStringLiteral( "return m_session.runIfCurrent( session, [&]()" ) ), "A3 atomic session check" );
    // A2: booked by its own ticket, at the present, at the forget and at the smoke end
    AV_CHECK( !source.contains( QStringLiteral( "lastLandedSyncTicket() >= m_avSyncResyncAwaitTicket" ) ), "A2 the >= check is gone" );
    const QString settle = bodyBetween( source, QStringLiteral( "void MainWindow::settleAvSyncResyncAwait( const std::vector<playback_audio_start::SyncOutcomeLog::Outcome> *finals )" ), QStringLiteral( "\n}\n" ) );
    AV_CHECK( settle.contains( QStringLiteral( "m_pAudioPlayback->syncOutcome( ticket )" ) ), "A2 exact ticket" );
    // a resync whose ticket is still pending stays awaited when a newer one is posted (a re-open slower than the interval)
    AV_CHECK( settle.contains( QStringLiteral( "stillPending.push_back( ticket );" ) ), "A2 a pending ticket stays awaited" );
    // (r11, pass 25 A2: the smoke end settles from its final snapshot)
    AV_CHECK( source.count( QStringLiteral( "settleAvSyncResyncAwait();" ) )
                  + source.count( QStringLiteral( "settleAvSyncResyncAwait( &avSyncFinalOutcomes );" ) ) >= 4,
              "A2 settled at the present, the consumer, the forget and the smoke end" );
    const QString forget = bodyBetween( source, QStringLiteral( "void MainWindow::forgetAppliedPlaybackAudioSync( void )" ), QStringLiteral( "\n}\n" ) );
    // (pass 4 A1 on 50f4cb3f: the forget settles and keeps a still-pending ticket awaited; R23)
    AV_CHECK( forget.indexOf( QStringLiteral( "settleAvSyncResyncAwait();" ) ) >= 0, "A2 settled at the forget" );
    const int smokeAt = source.indexOf( QStringLiteral( "\"playback_smoke.av_sync enabled=%1" ) );
    const int smokeSettle = source.lastIndexOf( QStringLiteral( "settleAvSyncResyncAwait( &avSyncFinalOutcomes );" ), smokeAt );
    AV_CHECK( smokeAt > 0 && smokeSettle > 0 && smokeAt - smokeSettle < 400, "A2 settled right before the smoke line" );
    // A5: the drift is read at the shown stamp, and a deferred paint runs the check at that paint
    const QString finish = bodyBetween( source, QStringLiteral( "void MainWindow::finishPresentedFrame(" ),
                                        QStringLiteral( "const double overlay_start = mlv_stage_timing_now();" ) );
    AV_CHECK( finish.contains( QStringLiteral( "m_avSyncShown.atHandOff(" ) ), "A5 hand-off stamp" );
    AV_CHECK( !finish.contains( QStringLiteral( "const double avSyncNowMs = m_lastDisplayedPlaybackStageTime * 1000.0;" ) ), "A5 not the submission stamp" );
    const QString sink = bodyBetween( source, QStringLiteral( "void MainWindow::playbackPaintCreditSink(" ), QStringLiteral( "\n}\n" ) );
    AV_CHECK( sink.contains( QStringLiteral( "noteAvSyncPainted( serial, swapStageTime );" ) ), "A5 the paint runs the deferred check" );
    // A6: the eligibility carries the landed sync's audible window
    const QString eligibility = bodyBetween( source, QStringLiteral( "playback_av_sync::Eligibility MainWindow::playbackAvSyncEligibility( void )" ),
                                             QStringLiteral( "\n}\n" ) );
    AV_CHECK( eligibility.contains( QStringLiteral( "e.audibleFromMs = landed.audibleFromMs;" ) )
              && eligibility.contains( QStringLiteral( "e.audioEndMs = landed.contentEndMs;" ) ), "A6 audible window" );
}

/* R27 (r3, adversary pass 6 A1 on b881e24b): every gate open of a sync was late and the attempt cap kept the third, 80 ms late.
 * The landed sync carries that lag (StartReport::contentLagMs) and the drift check reads the anchor's clock minus it: aligned
 * pictures then show the audio 80 ms behind (past a 25 fps threshold) and the present re-syncs it; a non-finite lag is no
 * clock at all. */
TEST( PlaybackAvSyncPolicy, R27_ALateLandingIsMeasuredLate )
{
    const double fps = 25.0;
    Eligibility e = allEligible();
    e.audioLagMs = 80.0;
    Controller c;
    c.anchor( 100, 1000.0 );
    const Decision present = c.onPresent( e, 105, 105.0, 1200.0, fps );
    AV_CHECK( std::fabs( present.driftMs + 80.0 ) < 1e-6, std::string( "drift=" ) + fmt( present.driftMs ) );
    AV_CHECK( present.action == Action::ResyncAudio && present.cause == Cause::AudioBehind,
              std::string( "action=" ) + playback_av_sync::actionName( present.action ) );
    // the tick never chases a picture that is ahead of the lagging audio
    Controller t;
    t.anchor( 100, 1000.0 );
    const Decision tick = t.onTick( e, 105.0, 1200.0, fps );
    AV_CHECK( tick.action == Action::None && t.takeCatchUpFrames() == 0.0, "a catch-up against a late landing" );
    // with no lag the same pictures are on time
    Controller z;
    z.anchor( 100, 1000.0 );
    AV_CHECK( z.onPresent( allEligible(), 105, 105.0, 1200.0, fps ).action == Action::None, "on time" );
    // a non-finite lag is not measured
    Eligibility bad = allEligible();
    bad.audioLagMs = std::numeric_limits<double>::quiet_NaN();
    Controller n;
    n.anchor( 100, 1000.0 );
    const Decision nan = n.onPresent( bad, 105, 105.0, 1200.0, fps );
    AV_CHECK( nan.action == Action::None && nan.thresholdMs == 0.0, "a NaN lag measured" );
    const QString source = sourceFile( "platform/qt/MainWindow.cpp" );
    const QString eligibility = bodyBetween( source, QStringLiteral( "playback_av_sync::Eligibility MainWindow::playbackAvSyncEligibility( void )" ),
                                             QStringLiteral( "\n}\n" ) );
    AV_CHECK( eligibility.contains( QStringLiteral( "e.audioLagMs = landed.contentLagMs;" ) ), "A1 the landed lag reaches the check" );
    const QString audio = sourceFile( "platform/qt/AudioPlayback.cpp" );
    AV_CHECK( audio.contains( QStringLiteral( "m_landedSync.contentLagMs = report.contentLagMs;" ) ), "A1 the lag is published" );
}

/* R28 (r3, adversary pass 6 A2 on b881e24b): 25 fps, 101 frames, Loop. An early wrap's sync anchored the previous lap's frame 99
 * at 1000 ms; the landing is audible from 1080 ms and the PCM ends at 3989.333 ms. New-lap frame 0 is shown at 1120 ms: the old
 * anchor's clock (4080 ms) is past the PCM end, and the Lap repair still runs (it used to sit behind the audible-window gate,
 * and the old anchor stayed silent for the whole next lap). */
TEST( PlaybackAvSyncPolicy, R28_TheLapRepairRunsPastThePcmEnd )
{
    const double fps = 25.0;
    Eligibility e = allEligible();
    e.audibleFromMs = 1080.0;
    e.audioEndMs = 3989.333;
    Controller c;
    c.anchor( 99, 1000.0 );
    const Decision present = c.onPresent( e, 0, 0.5, 1120.0, fps );
    AV_CHECK( present.action == Action::ResyncAudio && present.cause == Cause::Lap,
              std::string( "action=" ) + playback_av_sync::actionName( present.action ) + " cause=" + playback_av_sync::causeName( present.cause ) );
    AV_CHECK( present.thresholdMs == 0.0, "an inaudible clock is never booked as a measured check" );
    // and before the anchor is audible (its queued old output still plays) the repair runs too
    Eligibility early = allEligible();
    early.audibleFromMs = 1200.0;
    Controller d;
    d.anchor( 99, 1000.0 );
    AV_CHECK( d.onPresent( early, 0, 0.5, 1120.0, fps ).cause == Cause::Lap, "before the audible window" );
    // a forward picture past the PCM end stays unmeasured and is never resynced
    Controller f;
    f.anchor( 99, 1000.0 );
    AV_CHECK( f.onPresent( e, 101, 101.0, 1120.0, fps ).action == Action::None, "past the end, forward" );
}

/* R29 (r3, adversary pass 6 A3 on b881e24b, and pass 5 A1's priority part): a deferred check samples the clock in a zero timer
 * after the paint report. The picture was shown between the two, so the sample is used only when the timer ran within
 * kDeferredSampleSlackMs of the report AND the report itself is inside the anchor's audible window: a GUI descheduled for 80 ms
 * (report 1120, timer 1200, audible from 1160) is never measured. */
TEST( PlaybackAvSyncPolicy, R29_ADeferredSampleIsUsedOnlyCloseToItsPaint )
{
    // (r3 fix iteration 1, deliberate re-pin for pass 7 A1: the audible window moved into onPresent's shownFromMs, R33)
    using playback_av_sync::deferredSampleUsable;
    AV_CHECK( !deferredSampleUsable( 1120.0, 1200.0 ), "the adversary's 80 ms pause" );
    AV_CHECK( deferredSampleUsable( 1120.0, 1122.0 ), "a prompt timer" );
    AV_CHECK( deferredSampleUsable( 1120.0, 1120.0 + playback_av_sync::kDeferredSampleSlackMs ), "at the slack" );
    AV_CHECK( !deferredSampleUsable( 1120.0, 1119.0 ), "a sample before its paint" );
    const double nan = std::numeric_limits<double>::quiet_NaN();
    AV_CHECK( !deferredSampleUsable( nan, 1122.0 ) && !deferredSampleUsable( 1120.0, nan ), "non-finite inputs" );
    AV_CHECK( playback_av_sync::kDeferredSampleSlackMs < playback_av_sync::kMinThresholdMs * playback_av_sync::kHysteresisFraction,
              "the slack is well inside the threshold" );
    // the adversary's input end to end: report 1120, timer 1200, audible from 1160: the timer is too late, nothing is measured;
    // a prompt timer (1122) for a report before the window (1120 < 1160) is not measured either (onPresent's shownFromMs)
    Eligibility e = allEligible();
    e.audibleFromMs = 1160.0;
    Controller c;
    c.anchor( 100, 1000.0 );
    AV_CHECK( c.onPresent( e, 103, 103.0, 1122.0, 25.0, 1120.0 ).thresholdMs == 0.0, "shown before the audible window" );
    const QString source = sourceFile( "platform/qt/MainWindow.cpp" );
    const QString painted = bodyBetween( source, QStringLiteral( "void MainWindow::noteAvSyncPainted( uint64_t serial, double swapStageTime )" ), QStringLiteral( "\n}\n" ) );
    AV_CHECK( painted.contains( QStringLiteral( "[this, frame, anchorMsAtPaint, anchorFrameAtPaint, paintReportMs]()" ) ), "the report stamp is kept" );
}

/* R30 (r3, adversary pass 6 A5 on b881e24b; r11: the stop mute moved out with machine (a), R11S1): the commit's open holds only
 * the gate open, no volume call. */
TEST( PlaybackAvSyncPolicy, R30_TheCommitsOpenHoldsNoVolumeCall )
{
    const QString audio = sourceFile( "platform/qt/AudioPlayback.cpp" );
    const QString handOver = bodyBetween( audio, QStringLiteral( "void handOver( double contentMs ) override" ), QStringLiteral( "\n    }\n" ) );
    AV_CHECK( handOver.contains( QStringLiteral( "m_gate->openAt(" ) ) && !handOver.contains( QStringLiteral( "setVolume" ) ),
              "the commit's open holds no volume call" );
}

/* R31 (r3, adversary pass 6 A6 on b881e24b): Play A's resync ticket is still pending when A's summary closes; Play B must never
 * book it. A's line reports it (audio_resyncs_unsettled), and B's start releases every ticket an earlier Play left awaited
 * before its smoke session begins. */
TEST( PlaybackAvSyncPolicy, R31_AnAwaitedResyncNeverCrossesIntoTheNextPlay )
{
    const QString source = sourceFile( "platform/qt/MainWindow.cpp" );
    const int smokeAt = source.indexOf( QStringLiteral( "\"playback_smoke.av_sync enabled=%1" ) );
    const int unsettledAt = source.indexOf( QStringLiteral( "\" audio_resyncs_unsettled=%9\"" ), smokeAt );
    AV_CHECK( smokeAt > 0 && unsettledAt > smokeAt && unsettledAt - smokeAt < 400, "A's line reports its unsettled resyncs" );
    AV_CHECK( source.contains( QStringLiteral( ".arg( static_cast<qulonglong>( m_avSyncResyncAwaitTickets.size() ) );" ) ), "counted after the settle" );
    // (r3 GREEN: in the smoke begin itself, after a still-open earlier session's play-restart line and before the snapshots)
    const QString begin = bodyBetween( source, QStringLiteral( "void MainWindow::beginPlaybackSmokeTelemetry( void )" ),
                                       QStringLiteral( "m_playbackSmokeStartAvSyncAudioResyncs = m_avSyncAudioResyncs;" ) );
    const int restartAt = begin.indexOf( QStringLiteral( "finishPlaybackSmokeTelemetry( \"play-restart\" );" ) );
    const int releaseAt = begin.indexOf( QStringLiteral( "abandonAvSyncResyncAwait();" ) );
    AV_CHECK( restartAt > 0 && releaseAt > restartAt, "released after the earlier session's line, before B's snapshot" );
    const QString abandon = bodyBetween( source, QStringLiteral( "void MainWindow::abandonAvSyncResyncAwait( void )" ), QStringLiteral( "\n}\n" ) );
    AV_CHECK( abandon.contains( QStringLiteral( "m_pAudioPlayback->releaseSyncOutcome( ticket );" ) )
              && abandon.contains( QStringLiteral( "m_avSyncResyncAwaitTickets.clear();" ) ), "released, never booked" );
    AV_CHECK( !abandon.contains( QStringLiteral( "++m_avSyncAudioResyncs" ) ), "never booked" );
}

/* R32 (r3): the enable switch's full argument list (fast-suites POLICY_MUTANT_SURVIVED at the enabledFor call site: a negated
 * automationPacingIsolated survived every pin), and the advisory pass 6 A8: a NaN audible-from bound is not audible. */
TEST( PlaybackAvSyncPolicy, R32_TheEnableSwitchArgumentsAndANaNAudibleBound )
{
    const QString source = sourceFile( "platform/qt/MainWindow.cpp" );
    AV_CHECK( source.contains( QStringLiteral( "return playback_av_sync::enabledFor( mlvappPlaybackAvSyncEnv(), automationPacingIsolated,\n"
                                               "                                         mlvappPlaybackAudioSyncLegacyRequested() );" ) ),
              "the switch's arguments" );
    AV_CHECK( source.contains( QStringLiteral( "e.enabled = mlvappPlaybackAvSyncEnabled( m_automationPacingIsolated );" ) ), "the eligibility's switch" );
    Eligibility e = allEligible();
    e.audibleFromMs = std::numeric_limits<double>::quiet_NaN();
    e.audioEndMs = 10000.0;
    Controller c;
    c.anchor( 100, 1000.0 );
    const Decision tick = c.onTick( e, 100.0, 1100.0, 25.0 );
    AV_CHECK( tick.action == Action::None && c.takeCatchUpFrames() == 0.0, "A8 a NaN bound opened the tick" );
    Controller p;
    p.anchor( 100, 1000.0 );
    AV_CHECK( p.onPresent( e, 105, 105.0, 1100.0, 25.0 ).action == Action::None, "A8 a NaN bound opened the present" );
}

/* R33 (r3, adversary pass 7 A1 on 86546806): a deferred check whose paint was reported (1040 ms) before the anchor's audible
 * window (1080 ms) still reaches onPresent, so the Lap repair of an old-lap anchor runs; the window is applied INSIDE onPresent
 * to the earliest time the frame could have been shown (shownFromMs), after the Lap repair, and only to a measured check. */
TEST( PlaybackAvSyncPolicy, R33_ADeferredCheckBeforeTheAudibleWindowStillRepairsALap )
{
    const double fps = 25.0;
    Eligibility e = allEligible();
    e.audibleFromMs = 1080.0;
    Controller c;
    c.anchor( 99, 1000.0 );
    const Decision lap = c.onPresent( e, 0, 0.5, 1042.0, fps, 1040.0 );
    AV_CHECK( lap.action == Action::ResyncAudio && lap.cause == Cause::Lap,
              std::string( "action=" ) + playback_av_sync::actionName( lap.action ) );
    // a forward picture whose paint report precedes the audible window is not measured, even when the timer ran inside it
    Controller f;
    f.anchor( 100, 1000.0 );
    const Decision early = f.onPresent( e, 102, 102.0, 1085.0, fps, 1078.0 );
    AV_CHECK( early.action == Action::None && early.thresholdMs == 0.0, "shown before the audible window" );
    Controller g;
    g.anchor( 100, 1000.0 );
    AV_CHECK( g.onPresent( e, 102, 102.0, 1085.0, fps, 1082.0 ).thresholdMs > 0.0, "shown inside it" );
    AV_CHECK( playback_av_sync::deferredSampleUsable( 1040.0, 1042.0 ), "the prompt timer is usable" );
    AV_CHECK( !playback_av_sync::deferredSampleUsable( 1040.0, 1120.0 ), "a late timer is not" );
    const QString source = sourceFile( "platform/qt/MainWindow.cpp" );
    const QString painted = bodyBetween( source, QStringLiteral( "void MainWindow::noteAvSyncPainted( uint64_t serial, double swapStageTime )" ), QStringLiteral( "\n}\n" ) );
    AV_CHECK( painted.contains( QStringLiteral( "if( !playback_av_sync::deferredSampleUsable( paintReportMs, sampleMs ) ) return;" ) ), "only the delay filters" );
    AV_CHECK( painted.contains( QStringLiteral( "runAvSyncPresentCheck( frame, m_newPosDropMode, sampleMs, paintReportMs );" ) ), "the report is the earliest show" );
    AV_CHECK( !painted.contains( QStringLiteral( "audibleFromMs" ) ), "no audible filter ahead of onPresent" );
}

/* R34 (r3, adversary pass 7 A2 on 86546806): an early Loop wrap presents ready frame 99 with the timeline already at 0.8; the
 * consumer syncs the audio to the PRESENTED frame (99) but used to record the timeline (0) in its duplicate memo, so the Lap
 * repair at new-lap frame 0, 4 ms later, was refused as a duplicate. The memo records the frame the audio was synced to. */
TEST( PlaybackAvSyncPolicy, R34_TheDuplicateMemoRecordsTheFrameTheAudioWasSyncedTo )
{
    AV_CHECK( !playback_audio_start::isDuplicateSync( 99, 1.000, 0, 1.004 ), "the repair at frame 0 after a sync to 99" );
    const QString source = sourceFile( "platform/qt/MainWindow.cpp" );
    AV_CHECK( source.contains( QStringLiteral( "const int syncFrame = mlvappPlaybackAudioSyncLegacyRequested() ? static_cast<int>( m_newPosDropMode )\n"
                                               "                                                                       : static_cast<int>( displayFrame );" ) ),
              "the non-legacy memo is the presented frame" );
    AV_CHECK( !source.contains( QStringLiteral( "const int syncFrame = m_newPosDropMode;" ) ), "the timeline is no longer the memo" );
}

/* R36 (r3, adversary pass 7 A5 on 86546806): the smoke end passes the audio session barrier before it settles the awaited resyncs. */
TEST( PlaybackAvSyncPolicy, R36_TheSmokeEndSettlesAfterTheSessionBarrier )
{
    const QString source = sourceFile( "platform/qt/MainWindow.cpp" );
    const int smokeAt = source.indexOf( QStringLiteral( "\"playback_smoke.av_sync enabled=%1" ) );
    // r11 fix iteration 1 (sol pass 25 A1/A2): the barrier is the final snapshot, and the settle books from it
    const int settleAt = source.lastIndexOf( QStringLiteral( "settleAvSyncResyncAwait( &avSyncFinalOutcomes );" ), smokeAt );
    const int barrierAt = source.lastIndexOf( QStringLiteral( "m_pAudioPlayback->finalSyncOutcomes( m_avSyncResyncAwaitTickets, &avSyncFinalOutcomes );" ), smokeAt );
    AV_CHECK( barrierAt > 0 && settleAt > barrierAt && settleAt - barrierAt < 200, "barrier, then settle" );
    const QString audio = sourceFile( "platform/qt/AudioPlayback.cpp" );
    // re-pinned in r5 (pass 12 A1): the barrier returns whether it passed; r11 (R11B5, R11P25A1A2): the one-deadline snapshot
    AV_CHECK( audio.contains( QStringLiteral( "bool AudioPlayback::finalSyncOutcomes(" ) ) && audio.contains( QStringLiteral( "playback_audio_start::finalOutcomeSnapshot( m_syncFinish, deadline," ) ), "the barrier" );
}

/* R37 (r3, adversary pass 7 A6 on 86546806): a synchronous present whose surface reported the paint at 1200 ms (the swap follows)
 * and whose hand-off stamp the GUI took at 1280 ms is not measured: the stamp is bounded by the paint report (one 60 Hz refresh
 * covers a vsync'd swap). Inside the bound the check measures at the stamp, with the paint report as the earliest show. */
TEST( PlaybackAvSyncPolicy, R37_ASynchronousStampIsBoundedByItsPaintReport )
{
    playback_av_sync::ShownStamp s;
    double stamp = 0.0;
    double shownFrom = 0.0;
    s.atPaint( 5, 1200.0, nullptr );
    AV_CHECK( !s.atHandOff( 5, false, 1280.0, &stamp, &shownFrom ), "an 80 ms GUI delay after the swap" );
    AV_CHECK( !s.deferred(), "and no paint is waited for" );
    s.atPaint( 6, 1300.0, nullptr );
    AV_CHECK( s.atHandOff( 6, false, 1310.0, &stamp, &shownFrom ) && stamp == 1310.0 && shownFrom == 1300.0, "a vsync'd swap" );
    AV_CHECK( s.atHandOff( 0, false, 1400.0, &stamp, &shownFrom ) && stamp == 1400.0 && shownFrom == 1400.0, "no report: the stamp" );
    AV_CHECK( playback_av_sync::kHandOffAfterPaintSlackMs < playback_av_sync::kMinThresholdMs * playback_av_sync::kHysteresisFraction, "inside T/2" );
    const QString source = sourceFile( "platform/qt/MainWindow.cpp" );
    const QString finish = bodyBetween( source, QStringLiteral( "void MainWindow::finishPresentedFrame(" ),
                                        QStringLiteral( "const double overlay_start = mlv_stage_timing_now();" ) );
    AV_CHECK( finish.contains( QStringLiteral( "&avSyncShownMs, &avSyncShownFromMs ) )" ) ), "the bounded stamp" );
    AV_CHECK( finish.contains( QStringLiteral( "runAvSyncPresentCheck( static_cast<int>( displayFrame ), m_newPosDropMode, avSyncShownMs, avSyncShownFromMs );" ) ),
              "measured from the paint report" );
    AV_CHECK( finish.contains( QStringLiteral( "else if( m_avSyncShown.deferred() )" ) ), "only a real deferral waits" );
}

/* R38 (r3 fix iteration 2, adversary pass 8 A2 on 2235d773): the clip's audio ends after its last nonzero sample frame (the
 * reader pads with zeros: one frame here, up to two 1024-sample blocks elsewhere), not a fixed 1024 frames early. Differential
 * against a brute-force oracle over generated buffers: any channel count, any trailing run of zero frames, a nonzero byte
 * anywhere in the last real frame. Trailing true digital silence reads as ended too: nothing audible is lost. */
TEST( PlaybackAvSyncPolicy, R38_TheAudioEndsAfterItsLastNonzeroFrame )
{
    // the adversary's input: 50176 frames of 48 kHz stereo 16-bit, the last one padding
    QByteArray pcm( 50176 * 4, '\0' );
    for( int i = 0; i < 50175 * 4; i += 2 ) pcm[i] = 1;
    AV_CHECK( PlaybackAudioGate::audibleFrames( pcm, 4 ) == 50175, "frames=" + fmt( double( PlaybackAudioGate::audibleFrames( pcm, 4 ) ) ) );
    AV_CHECK( PlaybackAudioGate::audibleFrames( QByteArray( 400, '\0' ), 4 ) == 0, "all zero" );
    AV_CHECK( PlaybackAudioGate::audibleFrames( QByteArray(), 4 ) == 0, "empty" );
    AV_CHECK( PlaybackAudioGate::audibleFrames( QByteArray( 7, '\x01' ), 4 ) == 1, "a partial last frame is not a frame" );
    Lcg rng( 20261205u );
    for( int trial = 0; trial < 400; ++trial )
    {
        const int bytesPerFrame = 2 * ( 1 + static_cast<int>( rng.unit() * 8.0 ) );
        const int frames = static_cast<int>( rng.unit() * 300.0 );
        const int zeroTail = static_cast<int>( rng.unit() * 3000.0 ) % ( frames + 1 );
        QByteArray buf( frames * bytesPerFrame, '\0' );
        for( int f = 0; f < frames - zeroTail; ++f )
        {
            const int at = f * bytesPerFrame + static_cast<int>( rng.unit() * bytesPerFrame ) % bytesPerFrame;
            if( rng.unit() < 0.7 || f == frames - zeroTail - 1 ) buf[at] = static_cast<char>( 1 + static_cast<int>( rng.unit() * 254.0 ) );
        }
        qint64 oracle = 0;   // brute force: the frame after the last one holding any nonzero byte
        for( int f = 0; f < frames; ++f )
            for( int b = 0; b < bytesPerFrame; ++b )
                if( buf[f * bytesPerFrame + b] != '\0' ) oracle = f + 1;
        AV_CHECK( PlaybackAudioGate::audibleFrames( buf, bytesPerFrame ) == oracle,
                  "trial " + fmt( trial ) + " frames=" + fmt( frames ) + " bpf=" + fmt( bytesPerFrame ) );
    }
    const QString audio = sourceFile( "platform/qt/AudioPlayback.cpp" );
    AV_CHECK( audio.contains( QStringLiteral( "PlaybackAudioGate::audibleFrames( m_content, bytesPerFrame )" ) ), "the sink's end is the last nonzero frame" );
    AV_CHECK( !audio.contains( QStringLiteral( "kMlvAudioPadFrames" ) ), "no fixed pad" );
}

/* R40 (r3 fix iteration 2, adversary pass 8 A4 on 2235d773): an underrun while the gate is open with content left (no PCM
 * reaches the device) stops the landed sync being a clock until the next handover. */
TEST( PlaybackAvSyncPolicy, R40_AnUnderrunWithContentLeftIsNoClock )
{
    const QString audio = sourceFile( "platform/qt/AudioPlayback.cpp" );
    AV_CHECK( audio.contains( QStringLiteral( "state == QAudio::IdleState && error == QAudio::UnderrunError" ) ), "the underrun is watched" );
    AV_CHECK( audio.contains( QStringLiteral( "owner->m_sinkStalled.store( true );" ) ), "published" );
    AV_CHECK( audio.contains( QStringLiteral( "m_owner.m_sinkStalled.store( false );" ) ), "cleared at the handover" );
    const QString source = sourceFile( "platform/qt/MainWindow.cpp" );
    const QString eligibility = bodyBetween( source, QStringLiteral( "playback_av_sync::Eligibility MainWindow::playbackAvSyncEligibility( void )" ),
                                             QStringLiteral( "\n}\n" ) );
    AV_CHECK( eligibility.contains( QStringLiteral( "if( m_pAudioPlayback->sinkStalled() ) e.audioStarted = false;" ) ), "no clock while stalled" );
}

/* R41 (r3 fix iteration 2, adversary pass 8 A5 on 2235d773): the smoke end waits at the session barrier only for an awaited
 * resync (none awaited, as with MLVAPP_PLAYBACK_AV_SYNC=0: Pause never waits on the audio thread); and (advisory pass 8 A6)
 * a watched ticket is never evicted however many are watched. */
TEST( PlaybackAvSyncPolicy, R41_TheBarrierOnlyForAnAwaitedResyncAndNoWatchEviction )
{
    const QString source = sourceFile( "platform/qt/MainWindow.cpp" );
    // re-pinned in r5 (pass 12 A1): the barrier's result is kept, and the settle runs only past it (r11: the final snapshot)
    AV_CHECK( source.contains( QStringLiteral( "const bool avSyncBarrierPassed = m_avSyncResyncAwaitTickets.empty() || !m_pAudioPlayback\n"
                                               "                                  || m_pAudioPlayback->finalSyncOutcomes( m_avSyncResyncAwaitTickets, &avSyncFinalOutcomes );" ) ),
              "a conditional barrier" );
    using Log = playback_audio_start::SyncOutcomeLog;
    Log log;
    log.watch( 1 );
    log.note( 1, true );
    for( std::uint64_t t = 2; t <= 65; ++t ) log.watch( t );
    log.note( 17, true );
    AV_CHECK( log.outcome( 1 ) == Log::Outcome::Landed, "the 65th watch evicted ticket 1" );
}

/* R4P9A2 (r4, adversary pass 9 A2 on 75194f5d; withdraws the pass 4 A2 DISTINGUISH): the deferred CPU pixmap route at 25 fps,
 * anchor frame 0 at 1000 ms with a 160 ms landed lag. Frame 10 is painted at 1400 and its zero timer at 1401 sees -159 ms and
 * asks for an AudioBehind resync. Frame 11 is held in rendering until 1800: by its present the drift has reversed to +200 ms
 * (video late: a catch-up's job), so the consumer re-measures the drift of the frame the audio would be reset to and withdraws
 * the request instead of seeking already-ahead audio 200 ms back. A drift that still calls for the resync keeps it. */
TEST( PlaybackAvSyncPolicy, R4P9A2_ADeferredResyncWhoseDriftReversedIsWithdrawnAtTheConsumer )
{
    const double fps = 25.0;
    Eligibility e = allEligible();
    e.audioLagMs = 160.0;
    Controller c;
    c.anchor( 0, 1000.0 );
    const Decision asked = c.onPresent( e, 10, 10.0, 1401.0, fps, 1400.0 );
    AV_CHECK( asked.action == Action::ResyncAudio && asked.cause == Cause::AudioBehind, "the deferred sample asks: drift=" + fmt( asked.driftMs ) );
    e.syncPending = true;   // the request waits for the consumer
    AV_CHECK( !c.resyncStillWanted( Cause::AudioBehind, e, 11, 1800.0, fps ), "the reversed drift withdraws it" );
    AV_CHECK( c.resyncStillWanted( Cause::AudioBehind, e, 10, 1440.0, fps ), "a drift still behind keeps it" );
    Controller lap;
    lap.anchor( 50, 1000.0 );
    AV_CHECK( lap.resyncStillWanted( Cause::Lap, e, 3, 1040.0, fps ), "a lap repair stays wanted while the picture is before the anchor" );
    AV_CHECK( !lap.resyncStillWanted( Cause::Lap, e, 60, 1400.0, fps ), "and is withdrawn once it is not" );
    Eligibility unknown = e;
    unknown.audioLagMs = std::numeric_limits<double>::quiet_NaN();
    AV_CHECK( !c.resyncStillWanted( Cause::AudioBehind, unknown, 11, 1800.0, fps ), "an unmeasurable drift seeks nothing" );
    // the consumer asks before it applies a drift-driven resync (the memo and a superseding seek keep their own paths)
    const QString source = sourceFile( "platform/qt/MainWindow.cpp" );
    AV_CHECK( source.contains( QStringLiteral( "else if( avSyncResync && avSyncResyncWithdrawn( static_cast<int>( displayFrame ), syncNow * 1000.0 ) )" ) ),
              "the consumer re-measures" );
    AV_CHECK( source.contains( QStringLiteral( "m_avSyncResyncCause = avSync.cause;" ) ), "the cause is kept with the request" );
}

/* R4P10A1 (r4 fix iteration 1, adversary pass 10 A1 on 652ebb4e): 25 fps, Loop on; the early wrap anchored old-lap frame 99 at
 * 1000 ms, and its gate opened past the PCM end, so the landed lag is NaN (a drained track is no clock). New-lap frame 0 shows at
 * 1120 ms with nothing pending: the Lap repair needs no lag (it re-syncs, it measures nothing), so the unknown lag never keeps
 * the ended old-lap anchor for the whole new lap. Every other check still stands down on it. */
TEST( PlaybackAvSyncPolicy, R4P10A1_ALapRepairNeedsNoKnownLag )
{
    Eligibility e = allEligible();
    e.audioLagMs = std::numeric_limits<double>::quiet_NaN();
    Controller c;
    c.anchor( 99, 1000.0 );
    const Decision lap = c.onPresent( e, 0, 0.5, 1120.0, 25.0 );
    AV_CHECK( lap.action == Action::ResyncAudio && lap.cause == Cause::Lap, "the lap is repaired" );
    Controller same;
    same.anchor( 99, 1000.0 );
    const Decision measured = same.onPresent( e, 100, 100.0, 1040.0, 25.0 );
    AV_CHECK( measured.action == Action::None && measured.thresholdMs == 0.0, "an unknown lag measures nothing on the same lap" );
    AV_CHECK( same.onTick( e, 100.0, 1040.0, 25.0 ).action == Action::None, "nor at the tick" );
}

/* R4P10A2 (r4 fix iteration 1, adversary pass 10 A2 on 652ebb4e): the consumer's re-measure also requires a usable, audible clock.
 * 25 fps, anchor frame 0 at 1000 ms, landed lag 120 ms, PCM ends at 350 ms. The frame-10 timer at 1401 sees -119 ms (audio at
 * 281 ms) and asks for AudioBehind; at the frame-12 consumer (1480 ms) the clock reads 360 ms, past the end: withdrawn. A failed
 * or stalled sink (audioStarted false) is no clock either. */
TEST( PlaybackAvSyncPolicy, R4P10A2_TheConsumerReMeasuresOnlyAnAudibleUsableClock )
{
    const double fps = 25.0;
    Eligibility e = allEligible();
    e.audioLagMs = 120.0;
    e.audioEndMs = 350.0;
    Controller c;
    c.anchor( 0, 1000.0 );
    const Decision asked = c.onPresent( e, 10, 10.0, 1401.0, fps, 1400.0 );
    AV_CHECK( asked.action == Action::ResyncAudio && asked.cause == Cause::AudioBehind, "asked: drift=" + fmt( asked.driftMs ) );
    e.syncPending = true;
    AV_CHECK( !c.resyncStillWanted( Cause::AudioBehind, e, 12, 1480.0, fps ), "the clock ended before the consumer" );
    Eligibility longPcm = e;
    longPcm.audioEndMs = std::numeric_limits<double>::infinity();
    AV_CHECK( c.resyncStillWanted( Cause::AudioBehind, longPcm, 12, 1480.0, fps ), "the control: an audible clock still behind keeps it" );
    Eligibility failed = longPcm;
    failed.audioStarted = false;
    AV_CHECK( !c.resyncStillWanted( Cause::AudioBehind, failed, 12, 1480.0, fps ), "a failed or stalled sink is no clock" );
    AV_CHECK( !c.resyncStillWanted( Cause::Ineffective, failed, 12, 1480.0, fps ), "for every drift cause" );
}

namespace
{
/* Three catch-ups that never land (the picture stays on frame 0 at 25 fps, anchor frame 0 at 1000 ms): each tick at \a *t asks
 * for one, each present 200 ms later times its settle out. Returns the third present's decision (an Ineffective resync). */
Decision escalateToIneffective( Controller &c, const Eligibility &e, double *t )
{
    Decision asked;
    for( int i = 0; i < playback_av_sync::kMaxIneffectiveCatchUps; ++i )
    {
        const Decision tick = c.onTick( e, 0.0, *t, 25.0 );
        AV_CHECK( tick.action == Action::CatchUpVideo, "catch-up " + fmt( i ) + " at " + fmt( *t ) );
        c.takeCatchUpFrames();
        c.noteCatchUpApplied( 2.5, *t );
        *t += 200.0;
        asked = c.onPresent( e, 0, 0.0, *t, 25.0 );
    }
    return asked;
}
}

/* R5G7a (r5, Grok CoS G7 on 0608c720, comment 7439817648): a withdrawn resync books no rate limit. Three catch-ups that never land
 * escalate to an Ineffective resync at 1700 ms; the consumer withdraws it (its re-measured drift no longer called for it: no
 * anchor). At 2300 ms the drift is still >= T with the count still at 3, inside 4 s of the withdrawn request: the resync must
 * still come (it used to be refused by m_lastIneffectiveMs and m_lastResyncMs booked for a resync that never happened). The
 * control: an APPLIED Ineffective resync (re-anchored at the consumer) still holds the 4 s limit. */
TEST( PlaybackAvSyncPolicy, R5G7a_AWithdrawnIneffectiveResyncBooksNoRateLimit )
{
    const Eligibility e = allEligible();
    Controller c;
    c.anchor( 0, 1000.0 );
    double t = 1100.0;
    const Decision asked = escalateToIneffective( c, e, &t );
    AV_CHECK( asked.action == Action::ResyncAudio && asked.cause == Cause::Ineffective, "asked at " + fmt( t ) );
    AV_CHECK( c.ineffectiveCount() >= playback_av_sync::kMaxIneffectiveCatchUps, "the count stands" );
    // withdrawn at the consumer: no anchor; the next present (the request cleared, nothing pending) measures afresh
    const Decision again = c.onPresent( e, 0, 0.0, t + 600.0, 25.0 );
    AV_CHECK( again.driftMs >= again.thresholdMs && again.thresholdMs > 0.0, "drift=" + fmt( again.driftMs ) );
    AV_CHECK( again.action == Action::ResyncAudio && again.cause == Cause::Ineffective,
              "the withdrawn request booked the limits: action=" + std::string( playback_av_sync::actionName( again.action ) ) );
    // the control: applied (anchored at its present), then escalated again inside 4 s: refused, the count restarts
    Controller applied;
    applied.anchor( 0, 1000.0 );
    double ta = 1100.0;
    AV_CHECK( escalateToIneffective( applied, e, &ta ).action == Action::ResyncAudio, "the control asks" );
    applied.anchor( 0, ta );
    applied.landResync( applied.bookAppliedResync( Cause::Ineffective, ta ), ta );
    ta += 100.0;
    const Decision refused = escalateToIneffective( applied, e, &ta );
    AV_CHECK( refused.action == Action::None && applied.ineffectiveCount() == 0, "an applied Ineffective resync holds the 4 s limit" );
}

/* R5G7b (r5, Grok CoS G7 adversarial row): three AudioBehind resyncs asked in 2 s (1100, 1700, 2300 ms; anchor frame 50 at
 * 1000 ms, 25 fps, each drift -300 ms) are all withdrawn at the consumer. A Loop wrap shows frame 3 at 2400 ms: the Lap repair
 * must not be Suppressed by a storm ring and a 500 ms interval booked for resyncs that never happened. The control: three
 * APPLIED resyncs still suppress it. */
TEST( PlaybackAvSyncPolicy, R5G7b_WithdrawnResyncsLeaveTheLapRepairUnsuppressed )
{
    const double fps = 25.0;
    const Eligibility e = allEligible();
    const double at[3] = { 1100.0, 1700.0, 2300.0 };
    const int shown[3] = { 60, 75, 90 };
    Controller c;
    c.anchor( 50, 1000.0 );
    for( int i = 0; i < 3; ++i )
    {
        const Decision d = c.onPresent( e, shown[i], shown[i], at[i], fps );
        AV_CHECK( d.action == Action::ResyncAudio && d.cause == Cause::AudioBehind, "asked " + fmt( i ) + " drift=" + fmt( d.driftMs ) );
    }
    const Decision lap = c.onPresent( e, 3, 3.0, 2400.0, fps );
    AV_CHECK( lap.cause == Cause::Lap && lap.action == Action::ResyncAudio,
              "the lap repair: action=" + std::string( playback_av_sync::actionName( lap.action ) ) );
    // the control: the same three applied (each re-anchored at its present) still suppress a lap 100 ms after the third
    Controller applied;
    applied.anchor( 50, 1000.0 );
    const int appliedShown[3] = { 60, 90, 120 };
    for( int i = 0; i < 3; ++i )
    {
        const Decision d = applied.onPresent( e, appliedShown[i], appliedShown[i], at[i], fps );
        AV_CHECK( d.action == Action::ResyncAudio, "applied " + fmt( i ) + " drift=" + fmt( d.driftMs ) );
        applied.anchor( appliedShown[i], at[i] );
        applied.landResync( applied.bookAppliedResync( d.cause, at[i] ), at[i] );
    }
    AV_CHECK( applied.onPresent( e, 3, 3.0, 2400.0, fps ).action == Action::Suppressed, "applied resyncs still rate limit" );
    // MainWindow logs action=resync_audio where it is applied (the consumer), and a withdrawn or memo-refused one as suppressed
    const QString source = sourceFile( "platform/qt/MainWindow.cpp" );
    const QString check = bodyBetween( source, QStringLiteral( "void MainWindow::runAvSyncPresentCheck(" ), QStringLiteral( "\n}\n" ) );
    AV_CHECK( check.contains( QStringLiteral( "if( avSync.action != playback_av_sync::Action::ResyncAudio ) noteAvSyncAction( avSync, displayFrame, nowMs, 0.0 );" ) ),
              "no resync line at the request" );
    AV_CHECK( source.contains( QStringLiteral( "if( avSyncResync ) noteAvSyncAction( m_avSyncResyncDecision, static_cast<int>( displayFrame ), syncAnchorMs, 0.0 );" ) ),
              "the resync line where it is applied" );
    AV_CHECK( source.count( QStringLiteral( "noteAvSyncResyncRefused( static_cast<int>( displayFrame ), syncNow * 1000.0 );" ) ) == 2,
              "a memo-refused and a withdrawn resync log as suppressed" );
}

/* R5P12A1 (r5, adversary pass 12 A1 on 0608c720): the smoke end settles the awaited resyncs only when the bounded session barrier
 * passed (a timed-out barrier leaves them unsettled: reported, never booked late), and the GUI's outcome and landed-sync reads
 * wait at most kReportWaitMs on a report mutex a descheduled audio worker may hold (unread: Pending / no landed sync). */
TEST( PlaybackAvSyncPolicy, R5P12A1_ATimedOutBarrierLeavesTheAwaitedResyncsUnsettled )
{
    const QString audio = sourceFile( "platform/qt/AudioPlayback.cpp" );
    const QString barrier = bodyBetween( audio, QStringLiteral( "bool AudioPlayback::finalSyncOutcomes(" ), QStringLiteral( "\n}\n" ) );
    // r11 (R11B5, R11P25A1A2): the one-deadline snapshot's result is returned
    AV_CHECK( barrier.contains( QStringLiteral( "return playback_audio_start::finalOutcomeSnapshot( m_syncFinish, deadline," ) ),
              "the barrier's result is returned" );
    const QString outcome = bodyBetween( audio, QStringLiteral( "AudioPlayback::syncOutcome( quint64 ticket ) const" ), QStringLiteral( "\n}\n" ) );
    // r13 (sol r12 key B1): a steady readBy poll on one kReportWaitMs deadline; a read past it is unread
    AV_CHECK( outcome.contains( QStringLiteral( "if( !readReportBy( reportDeadline(), [&]() { outcome = m_syncOutcomes.outcome( ticket ); } ) )" ) )
              && outcome.contains( QStringLiteral( "return playback_audio_start::SyncOutcomeLog::Outcome::Pending;" ) ),
              "a bounded outcome read" );
    const QString landed = bodyBetween( audio, QStringLiteral( "AudioPlayback::LandedSync AudioPlayback::landedSync() const" ), QStringLiteral( "\n}\n" ) );
    AV_CHECK( landed.contains( QStringLiteral( "if( !readReportBy( reportDeadline(), [&]() { landed = m_landedSync; } ) ) return LandedSync();" ) ),
              "a bounded landed-sync read" );
    const QString source = sourceFile( "platform/qt/MainWindow.cpp" );
    AV_CHECK( source.contains( QStringLiteral( "|| m_pAudioPlayback->finalSyncOutcomes( m_avSyncResyncAwaitTickets, &avSyncFinalOutcomes );" ) ),
              "the barrier's result is kept" );
    const int smokeAt = source.indexOf( QStringLiteral( "\"playback_smoke.av_sync enabled=%1" ) );
    const int settleAt = source.lastIndexOf( QStringLiteral( "if( avSyncBarrierPassed ) settleAvSyncResyncAwait( &avSyncFinalOutcomes );" ), smokeAt );
    AV_CHECK( settleAt > 0 && smokeAt - settleAt < 300, "settled only past the barrier" );
}

/* R5P13A1 (r5 fix iteration 1, adversary pass 13 A1 on 2c3eb453): 25 fps, anchor frame 50 at 1000 ms; frame 60 at 1100 ms asks for
 * an AudioBehind resync, and a seek supersedes it before the consumer runs: the consumer applies the seek's ordinary sync (anchor 70
 * at 1150 ms), which is not the A/V resync and books nothing. At 1400 ms frame 85 is 350 ms ahead of the audio: that genuine
 * AudioBehind resync must not be Suppressed by limits charged to the superseded request. The consumer says whether its anchor
 * applies the A/V resync (avSyncResync). */
TEST( PlaybackAvSyncPolicy, R5P13A1_ASupersededResyncBooksNothingAtTheSeeksAnchor )
{
    const double fps = 25.0;
    const Eligibility e = allEligible();
    Controller c;
    c.anchor( 50, 1000.0 );
    const Decision asked = c.onPresent( e, 60, 60.0, 1100.0, fps );
    AV_CHECK( asked.action == Action::ResyncAudio && asked.cause == Cause::AudioBehind, "asked: drift=" + fmt( asked.driftMs ) );
    c.anchor( 70, 1150.0 );   // the seek's ordinary sync, applied by the consumer
    const Decision genuine = c.onPresent( e, 85, 85.0, 1400.0, fps );
    AV_CHECK( genuine.action == Action::ResyncAudio && genuine.cause == Cause::AudioBehind,
              "the superseded request was booked: action=" + std::string( playback_av_sync::actionName( genuine.action ) ) );
    const QString source = sourceFile( "platform/qt/MainWindow.cpp" );
    // re-pinned in fix iteration 2 (pass 14 A1) and r6 (G8: booked at the apply): the consumer books only the A/V resync it applies
    AV_CHECK( source.contains( QStringLiteral( "m_avSyncResyncAwaitBookings.push_back( { m_avSyncResyncAwaitTickets.back(), m_avSync.bookAppliedResync( m_avSyncResyncCause, syncAnchorMs ) } );" ) ),
              "the consumer books only the A/V resync it applies" );
}

/* R5P14A1 (r5 fix iteration 2, adversary pass 14 A1 on bc01160e): the consumer applies an AudioBehind resync at 1100 ms (anchor 60)
 * and posts its ticket, but the held sink's re-open fails: the ticket settles NotLanded. That resync never happened, so it books no
 * rate limit: a genuine AudioBehind at 1300 ms (frame 75, 400 ms ahead) must resync. A resync is booked when its OWN ticket lands
 * (MainWindow's settle, Controller::bookLandedResync). */
TEST( PlaybackAvSyncPolicy, R5P14A1_AResyncWhoseTicketFailedBooksNothing )
{
    const double fps = 25.0;
    const Eligibility e = allEligible();
    Controller c;
    c.anchor( 50, 1000.0 );
    const Decision asked = c.onPresent( e, 60, 60.0, 1100.0, fps );
    AV_CHECK( asked.action == Action::ResyncAudio && asked.cause == Cause::AudioBehind, "asked: drift=" + fmt( asked.driftMs ) );
    c.anchor( 60, 1100.0 );   // applied by the consumer (r6: booked there); its ticket then settles NotLanded: refunded
    c.refundResync( c.bookAppliedResync( Cause::AudioBehind, 1100.0 ) );
    const Decision genuine = c.onPresent( e, 75, 75.0, 1300.0, fps );
    AV_CHECK( genuine.action == Action::ResyncAudio && genuine.cause == Cause::AudioBehind,
              "the failed resync was booked: action=" + std::string( playback_av_sync::actionName( genuine.action ) ) );
    Controller landed;   // the control: the same resync's ticket landed (settle books it at 1100 ms): 200 ms later is Suppressed
    landed.anchor( 50, 1000.0 );
    AV_CHECK( landed.onPresent( e, 60, 60.0, 1100.0, fps ).action == Action::ResyncAudio, "the control asks" );
    landed.anchor( 60, 1100.0 );
    landed.landResync( landed.bookAppliedResync( Cause::AudioBehind, 1100.0 ), 1100.0 );
    AV_CHECK( landed.onPresent( e, 75, 75.0, 1300.0, fps ).action == Action::Suppressed, "a landed resync holds the interval" );
    Controller stopped;   // and a booking after the audio stopped (clearAnchor) is dropped: a fresh Play restarts the limits
    stopped.anchor( 50, 1000.0 );
    const std::uint64_t token = stopped.bookAppliedResync( Cause::AudioBehind, 1000.0 );
    stopped.clearAnchor();
    AV_CHECK( stopped.bookAppliedResync( Cause::AudioBehind, 1100.0 ) == 0, "no anchor: nothing booked" );
    stopped.landResync( token, 1100.0 );
    stopped.anchor( 50, 1200.0 );
    AV_CHECK( stopped.onPresent( e, 70, 70.0, 1300.0, fps ).action == Action::ResyncAudio, "booked after the stop" );
    const QString source = sourceFile( "platform/qt/MainWindow.cpp" );
    const QString settle = bodyBetween( source, QStringLiteral( "void MainWindow::settleAvSyncResyncAwait( const std::vector<playback_audio_start::SyncOutcomeLog::Outcome> *finals )" ), QStringLiteral( "\n}\n" ) );
    AV_CHECK( settle.contains( QStringLiteral( "else m_avSync.refundResync( booking->token );" ) ), "refunded where its ticket fails (r6)" );
}

namespace
{
/* R6G8 probes. Each runs on a COPY of the controller (no side effect on the row's state) over a time grid and returns the first
 * time the controller asks for the resync, or +infinity when it never does inside [fromMs, toMs]. */
double firstAudioBehindResyncMs( const Controller &c, double fromMs, double toMs )
{
    const Eligibility e = allEligible();
    for( double t = fromMs; t <= toMs; t += 10.0 )
    {
        Controller probe = c;
        if( !probe.anchorValid() ) return -1.0;
        // ten frames (400 ms at 25 fps) ahead of where the audio is: an AudioBehind drift
        const int frame = probe.anchorFrame() + static_cast<int>( std::floor( ( t - probe.anchorMs() ) / 40.0 ) ) + 10;
        const Decision d = probe.onPresent( e, frame, frame, t, 25.0 );
        if( d.action == Action::ResyncAudio ) return t;
    }
    return std::numeric_limits<double>::infinity();
}

/* The picture stays on frame 0 (anchor frame 0): from \a s, a tick every 200 ms asks a catch-up that never lands and the present
 * 200 ms later counts it; the first present that asks an Ineffective resync. */
double firstIneffectiveResyncMs( const Controller &c, double fromMs, double toMs )
{
    const Eligibility e = allEligible();
    for( double s = fromMs; s <= toMs; s += 50.0 )
    {
        Controller probe = c;
        double t = s;
        for( int i = 0; i < playback_av_sync::kMaxIneffectiveCatchUps; ++i )
        {
            probe.onTick( e, 0.0, t, 25.0 );
            probe.takeCatchUpFrames();
            probe.noteCatchUpApplied( 2.5, t );
            t += 200.0;
            const Decision d = probe.onPresent( e, 0, 0.0, t, 25.0 );
            if( d.action == Action::ResyncAudio && d.cause == Cause::Ineffective ) return t;
        }
    }
    return std::numeric_limits<double>::infinity();
}

enum class ResyncOrder { Applied, Landed, Failed, SupersededBySeek, SupersededButLanded, Withdrawn, BarrierTimedOut,
                         BarrierTimedOutThenLanded, Stopped };

const char *resyncOrderName( ResyncOrder o )
{
    switch( o )
    {
    case ResyncOrder::Applied: return "applied (still in flight)";
    case ResyncOrder::Landed: return "landed";
    case ResyncOrder::Failed: return "failed (NotLanded)";
    case ResyncOrder::SupersededBySeek: return "superseded by a seek";
    case ResyncOrder::SupersededButLanded: return "superseded by a seek, its own ticket still landed";
    case ResyncOrder::Withdrawn: return "withdrawn";
    case ResyncOrder::BarrierTimedOut: return "barrier timed out (its ticket still pending)";
    case ResyncOrder::BarrierTimedOutThenLanded: return "barrier timed out, then its own ticket landed";
    case ResyncOrder::Stopped: return "stopped (clearAnchor)";
    }
    return "?";
}

/* What MainWindow does at \a s for each order, on the resync booked at its apply as \a token (0: never applied). Every refund is
 * driven twice and every refunded one is then landed late: a refund happens exactly once and never re-books. */
void driveResyncOrder( Controller &c, ResyncOrder o, std::uint64_t token, double s, int reanchorFrame )
{
    switch( o )
    {
    case ResyncOrder::Applied: break;                                                   // its ticket is still pending
    case ResyncOrder::Landed: c.landResync( token, s ); break;                          // the settle saw it land at s
    case ResyncOrder::Failed: c.refundResync( token ); c.refundResync( token ); c.landResync( token, s ); break;
    case ResyncOrder::SupersededBySeek:   // the seek's ordinary sync, applied at s, refunds nothing; the resync's ticket was dropped
        c.anchor( reanchorFrame, s );     // (NotLanded): the settle refunds it
        c.refundResync( token );
        c.refundResync( token );
        c.landResync( token, s );
        break;
    case ResyncOrder::SupersededButLanded:   // pass 16 A1: the seek's sync is applied while the resync's ticket is pending, and
        c.anchor( reanchorFrame, s );        // the worker still runs it and opens the gate: it happened, so it stays booked
        c.landResync( token, s );
        break;
    case ResyncOrder::Withdrawn: break;                                                 // never applied: no anchor, no booking
    // fix iteration 2 (pass 17 A1 on aea4c4b9): a timed-out barrier refunds nothing, since the worker may still open the gate for
    // that ticket; the booking stays held until its own outcome settles (or the Play stops: clearAnchor)
    case ResyncOrder::BarrierTimedOut: break;
    case ResyncOrder::BarrierTimedOutThenLanded: c.landResync( token, s ); break;
    case ResyncOrder::Stopped:                                                          // the audio stopped; a fresh Play anchors
        c.clearAnchor();
        c.landResync( token, s );
        c.refundResync( token );
        c.anchor( reanchorFrame, s );
        break;
    }
}
}

/* R6G8 (r6, Grok CoS G8 comment 7440605720; adversary pass 15 A1 on d87805ff; HUB RULING 2026-12-05T15:4xZ): ONE table-driven row
 * over every order of {applied, landed, failed, superseded by a seek, withdrawn, barrier timed out, stopped/clearAnchor} against all
 * three rate limits (the 500 ms interval, the storm ring of 3 in 2 s, the 4 s Ineffective limit), asserting for each order when the
 * next ResyncAudio is first allowed. The time base: a resync is booked at its APPLY; while its ticket is in flight it holds every
 * limit at the present time (no resync can be asked until it settles); once its own ticket LANDS it is re-stamped to the landing
 * (pass 15 A1: posted at 1100, landed at 3000, the next one waits until 3500, not 1600); a failed, barrier-timed-out or stopped one,
 * or one whose ticket a seek's sync dropped, is refunded exactly once; a withdrawn one was never applied and never booked. Fix
 * iteration 1 (pass 16 A1): a superseded one whose own ticket still lands stays booked, from its landing.
 *  - interval: AudioBehind applied at 1100, the order at 3000.   landed: 3500; in flight: never; otherwise: 3000.
 *  - storm:    landed resyncs at 1100 and 1600, the third applied at 2100, the order at 2400.
 *              landed: 3100 (1100 leaves the 2 s window); in flight: never; otherwise: 2400.
 *  - Ineffective: escalated and applied at 1700, the order at 2000.   landed: 6000 (4 s from the landing); in flight: never;
 *              withdrawn: 2200 (its count of 3 stands: the next present asks); otherwise: 2600 (three fresh catch-ups), 2700 after
 *              the fresh anchor at 2000 (a seek's, or a new Play's after the stop: its first tick sees no drift). Every refunded order also equals a twin controller that was never booked. */
TEST( PlaybackAvSyncPolicy, R6G8_EveryResyncOrderAgainstEveryRateLimit )
{
    const double fps = 25.0;
    const double inf = std::numeric_limits<double>::infinity();
    const Eligibility e = allEligible();
    const ResyncOrder orders[] = { ResyncOrder::Applied, ResyncOrder::Landed, ResyncOrder::Failed, ResyncOrder::SupersededBySeek,
                                   ResyncOrder::SupersededButLanded, ResyncOrder::Withdrawn, ResyncOrder::BarrierTimedOut,
                                   ResyncOrder::BarrierTimedOutThenLanded, ResyncOrder::Stopped };
    struct Expect { ResyncOrder order; double interval; double storm; double ineffective; };
    const Expect table[] = {
        { ResyncOrder::Applied,          inf,    inf,    inf },
        { ResyncOrder::Landed,           3500.0, 3100.0, 6000.0 },
        { ResyncOrder::Failed,           3000.0, 2400.0, 2600.0 },
        { ResyncOrder::SupersededBySeek, 3000.0, 2400.0, 2700.0 },   // the seek's fresh anchor at 2000: its first tick has no drift
        { ResyncOrder::SupersededButLanded, 3500.0, 3100.0, 6000.0 },   // pass 16 A1: booked from its landing, like Landed
        { ResyncOrder::Withdrawn,        3000.0, 2400.0, 2200.0 },
        { ResyncOrder::BarrierTimedOut,  inf,    inf,    inf },      // pass 17 A1: still in flight, held until it settles
        { ResyncOrder::BarrierTimedOutThenLanded, 3500.0, 3100.0, 6000.0 },
        { ResyncOrder::Stopped,          3000.0, 2400.0, 2700.0 },   // the fresh Play's anchor at 2000: likewise
    };
    AV_CHECK( sizeof( table ) / sizeof( table[0] ) == sizeof( orders ) / sizeof( orders[0] ), "every order has its row" );
    for( const Expect &row : table )
    {
        const std::string name = resyncOrderName( row.order );
        const bool applied = row.order != ResyncOrder::Withdrawn;
        {   // the 500 ms interval
            Controller c;
            c.anchor( 50, 1000.0 );
            const Decision d = c.onPresent( e, 60, 60.0, 1100.0, fps );
            AV_CHECK( d.action == Action::ResyncAudio && d.cause == Cause::AudioBehind, name + " interval: asked" );
            std::uint64_t token = 0;
            if( applied )
            {
                c.anchor( 60, 1100.0 );
                token = c.bookAppliedResync( d.cause, 1100.0 );
                AV_CHECK( token != 0, name + " interval: booked at its apply" );
                AV_CHECK( firstAudioBehindResyncMs( c, 1100.0, 1590.0 ) == inf, name + " interval: held from the apply" );
            }
            driveResyncOrder( c, row.order, token, 3000.0, 100 );
            const double got = firstAudioBehindResyncMs( c, 3000.0, 9000.0 );
            AV_CHECK( got == row.interval, name + " interval: first allowed at " + fmt( got ) + ", expected " + fmt( row.interval ) );
        }
        {   // the storm ring: three in 2 s
            Controller c;
            c.anchor( 50, 1000.0 );
            const double at[3] = { 1100.0, 1600.0, 2100.0 };
            std::uint64_t token = 0;
            for( int i = 0; i < 3; ++i )
            {
                const int frame = c.anchorFrame() + static_cast<int>( std::floor( ( at[i] - c.anchorMs() ) / 40.0 ) ) + 10;
                const Decision d = c.onPresent( e, frame, frame, at[i], fps );
                AV_CHECK( d.action == Action::ResyncAudio, name + " storm: asked " + fmt( at[i] ) );
                if( i == 2 && !applied ) break;
                c.anchor( frame, at[i] );
                token = c.bookAppliedResync( d.cause, at[i] );
                if( i < 2 ) c.landResync( token, at[i] );
            }
            driveResyncOrder( c, row.order, token, 2400.0, 200 );
            const double got = firstAudioBehindResyncMs( c, 2400.0, 9000.0 );
            AV_CHECK( got == row.storm, name + " storm: first allowed at " + fmt( got ) + ", expected " + fmt( row.storm ) );
        }
        {   // the 4 s Ineffective limit
            Controller c;
            c.anchor( 0, 1000.0 );
            double t = 1100.0;
            const Decision d = escalateToIneffective( c, e, &t );
            AV_CHECK( d.action == Action::ResyncAudio && d.cause == Cause::Ineffective && t == 1700.0, name + " ineffective: asked" );
            std::uint64_t token = 0;
            Controller twin = c;   // the oracle for a refund: the same controller and calls, never booked
            if( applied )
            {
                c.anchor( 0, 1700.0 );
                twin.anchor( 0, 1700.0 );
                token = c.bookAppliedResync( d.cause, 1700.0 );
            }
            driveResyncOrder( c, row.order, token, 2000.0, 0 );
            driveResyncOrder( twin, row.order, 0, 2000.0, 0 );
            const double got = firstIneffectiveResyncMs( c, 2000.0, 9000.0 );
            AV_CHECK( got == row.ineffective, name + " ineffective: first allowed at " + fmt( got ) + ", expected " + fmt( row.ineffective ) );
            if( row.order != ResyncOrder::Applied && row.order != ResyncOrder::Landed && row.order != ResyncOrder::SupersededButLanded
             && row.order != ResyncOrder::BarrierTimedOut && row.order != ResyncOrder::BarrierTimedOutThenLanded )
            {
                const double never = firstIneffectiveResyncMs( twin, 2000.0, 9000.0 );
                AV_CHECK( got == never, name + " ineffective: refunded leaves no trace: " + fmt( got ) + " vs never booked " + fmt( never ) );
            }
        }
    }
    // the pass 15 A1 input itself: posted at 1000, landed at 3000: a genuine AudioBehind at 3100 is Suppressed (3500 is the first)
    Controller p15;
    p15.anchor( 50, 900.0 );
    AV_CHECK( p15.onPresent( e, 60, 60.0, 1000.0, fps ).action == Action::ResyncAudio, "p15: asked" );
    p15.anchor( 60, 1000.0 );
    p15.landResync( p15.bookAppliedResync( Cause::AudioBehind, 1000.0 ), 3000.0 );
    AV_CHECK( p15.onPresent( e, 115, 115.0, 3100.0, fps ).action == Action::Suppressed, "p15: 100 ms after the landing" );
    AV_CHECK( firstAudioBehindResyncMs( p15, 3000.0, 9000.0 ) == 3500.0, "p15: from the landing" );
    // MainWindow drives every order at exactly one site each (the per-site mutation check deletes each line and runs this row)
    const QString source = sourceFile( "platform/qt/MainWindow.cpp" );
    const QString settle = bodyBetween( source, QStringLiteral( "void MainWindow::settleAvSyncResyncAwait( const std::vector<playback_audio_start::SyncOutcomeLog::Outcome> *finals )" ), QStringLiteral( "\n}\n" ) );
    AV_CHECK( settle.contains( QStringLiteral( "m_avSync.landResync( booking->token, mlv_stage_timing_now() * 1000.0 );" ) ), "landed: re-stamped at the settle" );
    AV_CHECK( settle.contains( QStringLiteral( "else m_avSync.refundResync( booking->token );" ) ), "failed: refunded at the settle" );
    AV_CHECK( source.contains( QStringLiteral( "m_avSyncResyncAwaitBookings.push_back( { m_avSyncResyncAwaitTickets.back(), m_avSync.bookAppliedResync( m_avSyncResyncCause, syncAnchorMs ) } );" ) ),
              "applied: booked at the apply" );
    // fix iteration 1 (pass 16 A1 on 80f4a523): a seek's sync refunds nothing; the superseded resync's own outcome decides (the
    // settle: Landed re-stamps it, NotLanded refunds it), since a ticket read Pending at the seek can still open the gate
    AV_CHECK( !source.contains( QStringLiteral( "refundPendingResyncs" ) ), "superseded: never refunded at the seek's apply" );
    // fix iteration 2 (pass 17 A1): the timed-out barrier refunds nothing; its tickets stay awaited and their own outcome decides
    AV_CHECK( !source.contains( QStringLiteral( "else refundAvSyncResyncBookings();" ) ), "barrier timed out: never refunded there" );
    const QString abandon = bodyBetween( source, QStringLiteral( "void MainWindow::abandonAvSyncResyncAwait( void )" ), QStringLiteral( "\n}\n" ) );
    AV_CHECK( abandon.contains( QStringLiteral( "refundAvSyncResyncBookings();" ) ), "abandoned at a Play start: refunded" );
    const QString refund = bodyBetween( source, QStringLiteral( "void MainWindow::refundAvSyncResyncBookings( void )" ), QStringLiteral( "\n}\n" ) );
    AV_CHECK( refund.contains( QStringLiteral( "m_avSync.refundResync( booking.token );" ) ) && refund.contains( QStringLiteral( "m_avSyncResyncAwaitBookings.clear();" ) ),
              "each booking refunded once, then dropped" );
    const QString forget = bodyBetween( source, QStringLiteral( "void MainWindow::forgetAppliedPlaybackAudioSync( void )" ), QStringLiteral( "\n}\n" ) );
    AV_CHECK( forget.contains( QStringLiteral( "m_avSync.clearAnchor();" ) ), "stopped: clearAnchor drops every booking" );
}

/* R6G8b (r6, TIMING-BOUND-SWEEP-TEST-BEFORE-LEGS-1): the landing delay swept across every limit's bound, on both sides of it. An
 * AudioBehind resync is applied at 1100 ms and its ticket lands \a delay later (0 to 3000 ms in 50 ms steps, across the 500 ms
 * interval and the 2 s storm window); for each delay nothing is allowed while it is in flight, and the next one is first allowed
 * exactly 500 ms after the landing (never from the apply: pass 15 A1). With two earlier landed resyncs (100 and 600 ms) the storm
 * ring holds until 2 s after the oldest or 500 ms after the landing, whichever is later. An Ineffective resync applied at 1700 ms
 * whose ticket lands 0 to 6000 ms later (250 ms steps, across the 4 s bound): the next Ineffective one is first asked exactly 4 s
 * after the landing. Fake clock only: no sleep. */
TEST( PlaybackAvSyncPolicy, R6G8b_TheLandingDelaySweptAcrossEveryLimit )
{
    const double fps = 25.0;
    const double inf = std::numeric_limits<double>::infinity();
    const Eligibility e = allEligible();
    int points = 0;
    for( double delay = 0.0; delay <= 3000.0; delay += 50.0 )
    {
        const double landing = 1100.0 + delay;
        Controller c;
        c.anchor( 50, 1000.0 );
        AV_CHECK( c.onPresent( e, 60, 60.0, 1100.0, fps ).action == Action::ResyncAudio, "asked at delay " + fmt( delay ) );
        c.anchor( 60, 1100.0 );
        const std::uint64_t token = c.bookAppliedResync( Cause::AudioBehind, 1100.0 );
        if( delay > 0.0 ) AV_CHECK( firstAudioBehindResyncMs( c, 1100.0, landing - 10.0 ) == inf, "in flight at delay " + fmt( delay ) );
        c.landResync( token, landing );
        const double got = firstAudioBehindResyncMs( c, landing, landing + 5000.0 );
        AV_CHECK( got == landing + 500.0, "interval: delay " + fmt( delay ) + " first " + fmt( got ) );

        Controller s;   // the storm ring: landed at 100 and 600, the third applied at 1100 and landed at 1100 + delay
        s.anchor( 0, 0.0 );
        const double at[3] = { 100.0, 600.0, 1100.0 };
        std::uint64_t third = 0;
        for( int i = 0; i < 3; ++i )
        {
            const int frame = s.anchorFrame() + static_cast<int>( std::floor( ( at[i] - s.anchorMs() ) / 40.0 ) ) + 10;
            AV_CHECK( s.onPresent( e, frame, frame, at[i], fps ).action == Action::ResyncAudio, "storm asked " + fmt( at[i] ) );
            s.anchor( frame, at[i] );
            third = s.bookAppliedResync( Cause::AudioBehind, at[i] );
            if( i < 2 ) s.landResync( third, at[i] );
        }
        s.landResync( third, landing );
        const double stormEnd = 100.0 + playback_av_sync::kStormWindowMs;
        const double want = stormEnd > landing + 500.0 ? stormEnd : landing + 500.0;
        const double stormGot = firstAudioBehindResyncMs( s, landing, landing + 5000.0 );
        AV_CHECK( stormGot == want, "storm: delay " + fmt( delay ) + " first " + fmt( stormGot ) + " want " + fmt( want ) );
        points += 2;
    }
    for( double delay = 0.0; delay <= 6000.0; delay += 250.0 )
    {
        const double landing = 1700.0 + delay;
        Controller c;
        c.anchor( 0, 1000.0 );
        double t = 1100.0;
        AV_CHECK( escalateToIneffective( c, e, &t ).cause == Cause::Ineffective, "escalated at delay " + fmt( delay ) );
        c.anchor( 0, 1700.0 );
        c.landResync( c.bookAppliedResync( Cause::Ineffective, 1700.0 ), landing );
        const double got = firstIneffectiveResyncMs( c, landing, landing + 6000.0 );
        AV_CHECK( got == landing + playback_av_sync::kIneffectiveResyncIntervalMs,
                  "ineffective: delay " + fmt( delay ) + " first " + fmt( got ) );
        ++points;
    }
    AV_CHECK( points == 61 * 2 + 25, "points=" + fmt( points ) );
}

/* R6P16A3 (r6 fix iteration 2, adversary pass 16 A3 on 80f4a523): the startup receipt of one Play keeps its FIRST audio start.
 * Play on frame 0, Drop Frame toggled off and back on mid-Play (the audio restarts on frame 75), then Pause: the session's
 * audio_start line must still report sync_frame=0. The Drop Frame handler restarts the audio exactly as Play does, but it never
 * clears the Play's start report (AudioPlayback::storeReport keeps the first one); only a Play start clears it. */
TEST( PlaybackAvSyncPolicy, R6P16A3_ADropFrameRestartKeepsThePlaysFirstAudioStart )
{
    const QString source = sourceFile( "platform/qt/MainWindow.cpp" );
    const QString handler = bodyBetween( source, QStringLiteral( "[this]( bool dropFrameOn )" ), QStringLiteral( "} );" ) );
    AV_CHECK( handler.contains( QStringLiteral( "requestPlaybackAudioSync();" ) ), "the handler restarts the audio" );
    AV_CHECK( !handler.contains( QStringLiteral( "clearStartReport" ) ), "a mid-Play restart discards the Play's first audio start" );
    AV_CHECK( source.count( QStringLiteral( "m_pAudioPlayback->clearStartReport();" ) ) == 1, "only the Play start clears it" );
    const QString audio = sourceFile( "platform/qt/AudioPlayback.cpp" );
    const QString store = bodyBetween( audio, QStringLiteral( "void AudioPlayback::storeReport( const StartReport &report )" ), QStringLiteral( "\n}\n" ) );
    // (r7, deliberate re-pin for pass 16 A2: the first-start rule lives in FirstReportSlot::store; R7P16A2c)
    AV_CHECK( store.contains( QStringLiteral( "m_report.store( report );" ) ), "the first start is kept" );
    const QString policy = sourceFile( "platform/qt/PlaybackAudioStartPolicy.h" );
    // (r15: a stale or non-handed-over failure yields to the first real landed start; once landed, existingReal keeps it)
    AV_CHECK( policy.contains( QStringLiteral( "const bool existingReal = m_report.valid && !reportIsStale( m_report, 0 ) && reportHandedOver( m_report, 0 );" ) ),
              "the slot keeps the first start" );
}

/* R5P11A2 (r5, adversary pass 11 A2 on 489c5da4): the tick's catch-up is measured from where the tick's OWN request lands, since
 * MainWindow adds it on top of that request (withCatchUp). The adversary's input: 25 fps, anchor frame 100 at 1000 ms, landed lag
 * 60 ms, picture at 100, tick at 1500 ms with a 12.5-frame request: the audio is at 4440 ms (frame 111), behind where the request
 * alone lands (112.5): no catch-up (it used to queue 11 frames, request 23.5, land at 113.5 and swing the drift to -80 ms, past -T).
 * Then a property check against the exact oracle over generated inputs: the request plus the catch-up lands at
 * max( request's landing, the audio's frame + min( request, kCatchUpLeadFrames ) ): never more than one frame (under T) past the
 * audio. GREEN re-derived the oracle with that bounded lead: a shaped one-period tick keeps its one frame (the half-fps sims R2/R8). */
TEST( PlaybackAvSyncPolicy, R5P11A2_ACatchUpIsMeasuredFromTheTicksOwnRequest )
{
    const double fps = 25.0;
    const double bound = 1000.0;
    Eligibility e = allEligible();
    e.audioLagMs = 60.0;
    e.audibleFromMs = 1200.0;
    e.audioEndMs = 100000.0;
    const double inf = std::numeric_limits<double>::infinity();
    {
        Controller c;
        c.anchor( 100, 1000.0 );
        const Decision d = c.onTick( e, 100.0, 1500.0, fps, inf, 12.5 );
        const double take = c.takeCatchUpFrames();
        AV_CHECK( d.action != Action::CatchUpVideo && take == 0.0, "queued " + fmt( take ) + " frames past the request" );
        AV_CHECK( 100.0 + playback_av_sync::withCatchUp( 12.5, take, bound ) == 112.5, "the request alone" );
    }
    {
        Controller c;   // the control: audio well ahead (frame 136 at 2500 ms): the catch-up lands one frame past it
        c.anchor( 100, 1000.0 );
        const Decision d = c.onTick( e, 100.0, 2500.0, fps, inf, 12.5 );
        const double take = c.takeCatchUpFrames();
        AV_CHECK( d.action == Action::CatchUpVideo, "the control catches up" );
        AV_CHECK( std::fabs( 100.0 + playback_av_sync::withCatchUp( 12.5, take, bound ) - 137.0 ) < 1e-9, "landed off the audio: take=" + fmt( take ) );
    }
    Lcg rng( 20261205u );
    for( int trial = 0; trial < 500; ++trial )
    {
        const double pos = 100.0 + std::floor( rng.unit() * 50.0 );
        const double request = rng.unit() * 20.0;
        const double aheadFrames = 2.0 + rng.unit() * 40.0;   // the audio this many frames past the picture (always >= T)
        Eligibility g = allEligible();
        Controller c;
        c.anchor( static_cast<int>( pos ), 1000.0 );
        const double nowMs = 1000.0 + aheadFrames * 1000.0 / fps;
        c.onTick( g, pos, nowMs, fps, inf, request );
        const double landing = pos + playback_av_sync::withCatchUp( request, c.takeCatchUpFrames(), bound );
        const double lead = request < playback_av_sync::kCatchUpLeadFrames ? request : playback_av_sync::kCatchUpLeadFrames;
        const double audioFrames = pos + aheadFrames + lead;
        const double oracle = pos + request > audioFrames ? pos + request : audioFrames;
        AV_CHECK( oracle - ( pos + aheadFrames ) <= playback_av_sync::kCatchUpLeadFrames || oracle == pos + request, "lead bound" );
        AV_CHECK( std::fabs( landing - oracle ) < 1e-9,
                  "trial " + fmt( trial ) + " request=" + fmt( request ) + " ahead=" + fmt( aheadFrames ) + " landing=" + fmt( landing ) );
    }
    const QString source = sourceFile( "platform/qt/MainWindow.cpp" );
    AV_CHECK( source.contains( QStringLiteral( "playbackConformActive() ) - dropFrameStart - avSyncRequestFrames, avSyncRequestFrames );" ) ),
              "MainWindow passes the tick's own request" );
}

/* R10B3 (r10 design machine (b), invariant b-I3; sol pass 22 A4 on 5ae42410): the resync anchor (and the presentation time the
 * worker positions the content against) is the present's hand-off stamp, not the consumer's later clock; the consumer clock only
 * stands in for a stamp that is not finite, not positive, or in the future. Swept against an exact oracle. */
TEST( PlaybackAvSyncPolicy, R10B3_TheAnchorIsThePresentHandOffStamp )
{
    for( double now = 0.0; now <= 2000.0; now += 37.0 )
        for( double handOff = -100.0; handOff <= 2100.0; handOff += 41.0 )
        {
            const double oracle = ( handOff > 0.0 && handOff <= now ) ? handOff : now;
            AV_CHECK( playback_av_sync::presentAnchorMs( handOff, now ) == oracle, "handOff=" + fmt( handOff ) + " now=" + fmt( now ) );
        }
    AV_CHECK( playback_av_sync::presentAnchorMs( std::numeric_limits<double>::quiet_NaN(), 5.0 ) == 5.0, "NaN stamp" );
    AV_CHECK( playback_av_sync::presentAnchorMs( std::numeric_limits<double>::infinity(), 5.0 ) == 5.0, "inf stamp" );
    const QString source = sourceFile( "platform/qt/MainWindow.cpp" );
    AV_CHECK( source.count( QStringLiteral( "playback_av_sync::presentAnchorMs( m_lastPlaybackPresentEndStageTime * 1000.0, syncNow * 1000.0 )" ) ) == 1,
              "one anchor stamp for both routes" );
    AV_CHECK( source.contains( QStringLiteral( "m_avSync.anchor( syncFrame, syncAnchorMs );" ) ), "the legacy route anchors at the stamp" );
    AV_CHECK( source.contains( QStringLiteral( "m_pAudioPlayback->syncAndPlay( static_cast<int>( displayFrame ), syncAnchorMs, avSyncResync );" ) ),
              "the worker is posted the stamp" );
    AV_CHECK( !source.contains( QStringLiteral( "const double syncAnchorMs = mlv_stage_timing_now() * 1000.0;" ) ), "no consumer-time anchor" );
}

/* R11S1 (r11 split of r10's DESIGN_NOT_CONVERGED): machine (a), the held sink's stop mute and its timed unmute (sol passes 21
 * A2/A3, 23 A1/A2, 24 A1/A2/A3), leaves this card for PLAYBACK-HELD-SINK-STOP-MUTE-1. The held sink's stop is the base's again
 * (it closes the gate and touches no volume; the base's two full-volume calls at the open stay), no handover unmutes anything,
 * and the drift check reads no mute. */
TEST( PlaybackAvSyncPolicy, R11S1_TheHeldSinkStopIsTheBasesAgain )
{
    const QString audio = sourceFile( "platform/qt/AudioPlayback.cpp" );
    AV_CHECK( audio.contains( QStringLiteral( "void silence() override { if( m_gate ) m_gate->closeGate( 0 ); }" ) ), "the base's stop" );
    AV_CHECK( !audio.contains( QStringLiteral( "setVolume( 0.0 )" ) ), "no stop mute" );
    AV_CHECK( audio.count( QStringLiteral( "setVolume( 1.0 )" ) ) == 2, "only the base's full-volume opens" );
    const QString audioHeader = sourceFile( "platform/qt/AudioPlayback.h" );
    const QString startPolicy = sourceFile( "platform/qt/PlaybackAudioStartPolicy.h" );
    const QString syncPolicy = sourceFile( "platform/qt/PlaybackAvSyncPolicy.h" );
    const QString mainWindow = sourceFile( "platform/qt/MainWindow.cpp" );
    for( const char *name : { "beforeHandOver", "Unmute", "unmute", "sinkMuted", "m_handoverSession", "setMuted" } )
    {
        const QString n = QString::fromLatin1( name );
        AV_CHECK( !audio.contains( n ) && !audioHeader.contains( n ) && !startPolicy.contains( n ) && !syncPolicy.contains( n )
                      && !mainWindow.contains( n ),
                  std::string( "machine (a) remains: " ) + name );
    }
}

/* R11B4 (r11, sol adversary pass 24 A4 on 246b9232): frame 40, a synchronous GL window that swaps at 1000 ms, then a 100 ms stall
 * in the frame-slot release (or the preview cache copy) before the old end-of-present stamp: the anchor read 1100 ms and the worker
 * placed its PCM 100 ms early. The hand-off stamp is taken when a presenter returns true (each of drawFrameReady's presenter
 * calls, the image presenter, and the pixmap swap), before any release or cache work; the anchor reads that stamp. */
TEST( PlaybackAvSyncPolicy, R11B4_TheHandOffStampIsTakenAtThePresenter )
{
    const QString source = sourceFile( "platform/qt/MainWindow.cpp" );
    const int fnAt = source.indexOf( QStringLiteral( "bool framePresentedByViewport = false;" ) );
    const int endAt = source.indexOf( QStringLiteral( "m_lastDrawFrameReadyPresentMs = (presentEndStageTime - present_start) * 1000.0;" ), fnAt );
    AV_CHECK( fnAt > 0 && endAt > fnAt, "the present body" );
    const QString body = source.mid( fnAt, endAt - fnAt );
    const int assignments = body.count( QStringLiteral( "framePresentedByViewport =" ) ) + body.count( QStringLiteral( "imagePresentedByViewport =" ) );
    const int stamped = body.count( QStringLiteral( "framePresentedByViewport = notePresentHandOff(" ) )
                      + body.count( QStringLiteral( "imagePresentedByViewport = notePresentHandOff(" ) );
    // 11 = the two `bool ... = false;` declarations plus nine presenter calls (eight frame presenters and the image presenter)
    AV_CHECK( assignments == 11 && stamped == assignments - 2, "presenters=" + fmt( assignments ) + " stamped=" + fmt( stamped ) );
    const int swapAt = body.indexOf( QStringLiteral( "m_pGraphicsItem->setPixmap( pic );" ) );
    const int swapStampAt = body.indexOf( QStringLiteral( "notePresentHandOff( true );" ), swapAt );
    const int releaseAt = body.indexOf( QStringLiteral( "releasePresentedFrameForRequestSerial" ), swapAt );
    AV_CHECK( swapAt > 0 && swapStampAt > swapAt && swapStampAt < releaseAt, "the pixmap swap is stamped before the slot release" );
    AV_CHECK( source.contains( QStringLiteral( "m_lastPlaybackPresentEndStageTime = presentHandOffStageTime > 0.0 ? presentHandOffStageTime : presentEndStageTime;" ) ),
              "the anchor reads the hand-off stamp" );
    // r11 fix iteration 1 (sol pass 25 A3 on c85eced8): the paint-per-submit window can return 100 ms after its swap (warm-output
    // verification on a reuse hit): its own swap-return stamp is the hand-off, recorded right after swapBuffers
    const QString window = sourceFile( "platform/qt/GpuDisplayWindow.cpp" );
    const int swapAt3 = window.indexOf( QStringLiteral( "        glContext->swapBuffers(this);\n" ) );
    const int swapStamp3 = window.indexOf( QStringLiteral( "m_lastPresentTailTiming.swap_return_stage_time = mlv_stage_timing_now();" ), swapAt3 );
    AV_CHECK( swapAt3 > 0 && swapStamp3 > swapAt3 && swapStamp3 - swapAt3 < 400, "the window stamps its own swap return" );
    // r11 fix iteration 2 (sol pass 26 A2 on 3bda267b): the stamp is the swap's very next statement (no telemetry clock read first)
    AV_CHECK( window.mid( swapAt3, swapStamp3 - swapAt3 ).trimmed() == QStringLiteral( "glContext->swapBuffers(this);" ),
              "the swap-return stamp directly follows the swap" );
    // and the pixmap hand-off is stamped by the statement right after setPixmap (sibling MainWindow.cpp:7734)
    AV_CHECK( source.contains( QStringLiteral( "        m_pGraphicsItem->setPixmap( pic );\n        notePresentHandOff( true );" ) ),
              "the pixmap swap is stamped at once" );
    AV_CHECK( source.contains( QStringLiteral( "presentHandOffStageTime = playback_av_sync::presentHandOffStageTime( presentHandOffStageTime, m_lastPresentTailTiming.swap_return_stage_time );" ) ),
              "the window presenter's hand-off is its swap return" );
    for( double presenterS = 0.5; presenterS <= 2.0; presenterS += 0.125 )
        for( double swapS = -0.25; swapS <= 2.25; swapS += 0.0625 )
        {
            const double oracle = ( swapS > 0.0 && swapS <= presenterS ) ? swapS : presenterS;
            AV_CHECK( playback_av_sync::presentHandOffStageTime( presenterS, swapS ) == oracle,
                      "presenter=" + fmt( presenterS ) + " swap=" + fmt( swapS ) );
        }
    AV_CHECK( playback_av_sync::presentHandOffStageTime( 1.0, std::numeric_limits<double>::quiet_NaN() ) == 1.0, "NaN swap stamp" );
    // the oracle: a stall after the stamp moves the old end stamp, never the hand-off one
    for( double stallMs = 0.0; stallMs <= 200.0; stallMs += 5.0 )
    {
        const double swapMs = 1000.0;
        const double handOffMs = swapMs;                // stamped when the presenter returned
        const double endMs = swapMs + stallMs;          // the old stamp, after the release
        AV_CHECK( playback_av_sync::presentAnchorMs( handOffMs, endMs + 10.0 ) == swapMs, "stall=" + fmt( stallMs ) );
    }
}

/* AUDIO-SYNC-ANTI-DOUBLING-1: modest under-pace drift (< kMinIneffectiveAudioResyncDriftMs = 500 ms) must NEVER trigger
 * a jarring backward Cause::Ineffective audio resync (audio stays continuous and m_ineffective resets so Drop Frame
 * video catch-ups keep working), while emergency drift (>= 500 ms) still escalates and respects the 4 s rate limit. */
TEST( PlaybackAvSyncPolicy, AntiDoubling_ModestIneffectiveDriftKeepsAudioContinuousAndEmergencyDriftRepairs )
{
    const double fps = 25.0; // 40 ms/frame, T = 60 ms
    const Eligibility e = allEligible();

    // 1. Sustained modest ineffective drift (~200 ms < 500 ms): catch-ups keep running, zero backward audio resyncs!
    {
        Controller c;
        c.anchor( 0, 0.0 );
        int catchUps = 0;
        int resyncs = 0;
        double t = 200.0;
        for( int step = 0; step < 12; ++step )
        {
            // Keep video 200 ms behind audio (5 frames behind): drift is always 200 ms (< 500 ms)
            const int displayFrame = static_cast<int>( std::floor( ( t - 200.0 ) / 40.0 ) );
            const Decision tick = c.onTick( e, static_cast<double>( displayFrame ), t, fps );
            if( tick.action == Action::CatchUpVideo )
            {
                ++catchUps;
                c.takeCatchUpFrames();
                c.noteCatchUpApplied( static_cast<double>( displayFrame ) + 5.0, t );
            }
            t += 200.0; // settle times out (200 ms >= 4 * 40 ms)
            const int presentFrame = static_cast<int>( std::floor( ( t - 200.0 ) / 40.0 ) );
            const Decision pres = c.onPresent( e, presentFrame, static_cast<double>( presentFrame ), t, fps );
            if( pres.action == Action::ResyncAudio ) ++resyncs;
        }
        AV_CHECK( resyncs == 0, "modest 200 ms drift triggered " + fmt( resyncs ) + " backward audio resyncs" );
        AV_CHECK( catchUps >= 9, "video catch-ups stopped after 3 ineffective attempts: catchUps=" + fmt( catchUps ) );
        // resyncStillWanted also rejects sub-500 ms Ineffective drift
        AV_CHECK( !c.resyncStillWanted( Cause::Ineffective, e, static_cast<int>( ( t - 450.0 ) / 40.0 ), t, fps ),
                  "450 ms drift is below emergency floor" );
        AV_CHECK( c.resyncStillWanted( Cause::Ineffective, e, static_cast<int>( ( t - 520.0 ) / 40.0 ), t, fps ),
                  "520 ms drift is at/above emergency floor" );
    }

    // 2. Emergency drift (>= 500 ms) after 3 ineffective catch-ups still escalates to Cause::Ineffective & respects 4 s limit
    {
        Controller c;
        c.anchor( 0, 1000.0 );
        double t = 1100.0;
        const Decision asked = escalateToIneffective( c, e, &t ); // at t = 1700, drift = 700 ms >= 500 ms
        AV_CHECK( asked.action == Action::ResyncAudio && asked.cause == Cause::Ineffective, "emergency drift repairs" );
        AV_CHECK( asked.driftMs >= playback_av_sync::kMinIneffectiveAudioResyncDriftMs, "drift=" + fmt( asked.driftMs ) );
    }

    // 3. Cause::AudioBehind (video ahead) and Cause::Lap (loop wrap) still fire cleanly
    {
        Controller c;
        c.anchor( 50, 1000.0 );
        const Decision ahead = c.onPresent( e, 53, 53.0, 1040.0, fps ); // audio at 2040, video at 2120 -> drift = -80 <= -60
        AV_CHECK( ahead.action == Action::ResyncAudio && ahead.cause == Cause::AudioBehind, "AudioBehind still works" );
        const Decision lap = c.onPresent( e, 2, 2.0, 1600.0, fps );
        AV_CHECK( lap.action == Action::ResyncAudio && lap.cause == Cause::Lap, "Lap still works" );
    }
}

/* AUDIO-SYNC-ANTI-DOUBLING-1 (owner addition): missing audio, zero-length/all-silent audio, audio shorter than video
 * once past EOF, and errored/stalled audio clocks MUST cleanly disengage AV-sync without stalling, dragging, or
 * issuing invalid resyncs during video playback. */
TEST( PlaybackAvSyncPolicy, CorruptedAndMissingAudio_DisengagesAvSyncWithoutDisruptingVideoPacing )
{
    const double fps = 25.0; // 40 ms/frame

    // 1. Missing / rejected clip audio (clipHasAudio = false): neither drift nor loop wrap acts
    {
        Controller c;
        c.anchor( 100, 1000.0 );
        Eligibility noAudio = allEligible();
        noAudio.clipHasAudio = false;
        AV_CHECK( c.onTick( noAudio, 100.0, 3000.0, fps ).action == Action::None, "no audio tick" );
        AV_CHECK( c.onPresent( noAudio, 100, 100.0, 3000.0, fps ).action == Action::None, "no audio present" );
        AV_CHECK( c.onPresent( noAudio, 0, 0.0, 3040.0, fps ).action == Action::None, "no audio lap" );
        AV_CHECK( !c.resyncStillWanted( Cause::Lap, noAudio, 0, 3040.0, fps ), "no audio resyncStillWanted" );
    }

    // 2. Empty / zero-audible-frame audio (audioEndMs = 0.0): completely disengaged, even on loop wrap
    {
        Controller c;
        c.anchor( 50, 1000.0 );
        Eligibility emptyAudio = allEligible();
        emptyAudio.audioEndMs = 0.0;
        AV_CHECK( c.onTick( emptyAudio, 50.0, 2000.0, fps ).action == Action::None, "empty audio tick" );
        AV_CHECK( c.onPresent( emptyAudio, 50, 50.0, 2000.0, fps ).action == Action::None, "empty audio present" );
        AV_CHECK( c.onPresent( emptyAudio, 0, 0.0, 2040.0, fps ).action == Action::None, "empty audio lap" );
    }

    // 3. Audio shorter than video (ends at 1000 ms while video plays to 5000 ms): active before EOF, disengaged past EOF
    {
        Controller c;
        c.anchor( 0, 0.0 );
        Eligibility shortAudio = allEligible();
        shortAudio.audioEndMs = 1000.0;
        // Before EOF (t = 500 ms, video lagging at frame 5 = 200 ms -> drift 300 ms): normal video catch-up
        AV_CHECK( c.onTick( shortAudio, 5.0, 500.0, fps ).action == Action::CatchUpVideo, "active before audio EOF" );
        c.takeCatchUpFrames();
        c.noteCatchUpApplied( 12.5, 500.0 );
        // Past audio EOF (t = 1200..4000 ms): AV-sync cleanly disengages (no catch-ups, no resyncs)
        for( double now = 1200.0; now <= 4000.0; now += 200.0 )
        {
            const Decision tk = c.onTick( shortAudio, 15.0, now, fps );
            const Decision pr = c.onPresent( shortAudio, 15, 15.0, now, fps );
            AV_CHECK( tk.action == Action::None, "past EOF tick at " + fmt( now ) );
            AV_CHECK( pr.action == Action::None, "past EOF present at " + fmt( now ) );
        }
    }

    // 4. Stalled / failed audio device (audioStarted = false): never drags video or asks for resyncs
    {
        Controller c;
        c.anchor( 10, 0.0 );
        Eligibility errored = allEligible();
        errored.audioStarted = false;
        AV_CHECK( c.onTick( errored, 10.0, 2500.0, fps ).action == Action::None, "errored tick" );
        AV_CHECK( c.onPresent( errored, 10, 10.0, 2500.0, fps ).action == Action::None, "errored present" );
        AV_CHECK( c.onPresent( errored, 0, 0.0, 2540.0, fps ).action == Action::None, "errored lap" );
        AV_CHECK( !c.resyncStillWanted( Cause::Ineffective, errored, 10, 2500.0, fps ), "errored withdraw" );
        AV_CHECK( !c.resyncStillWanted( Cause::AudioBehind, errored, 100, 2500.0, fps ), "errored withdraw behind" );
    }
}
