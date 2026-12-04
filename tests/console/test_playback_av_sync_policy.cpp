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
        const double catchUp = cfg.wired ? c.takeCatchUpFrames() : 0.0;
        const double granted = guard.grant( request + ( cfg.applyCatchUp ? catchUp : 0.0 ), t, fps );
        pos += granted;
        if( cfg.wired )
        {
            if( catchUp > 0.0 )
            {
                settleFrame = static_cast<int>( std::floor( pos + 1e-9 ) );
                settleArmed = true;
                settleAppliedMs = t;
            }
            c.noteCatchUpApplied( pos, t );
        }
        dispatch( t );
    };

    auto present = [&]( double t )
    {
        rendering = false;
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
                ++out.resyncs;
                out.resyncTimesMs.push_back( stamp );
            }
            else if( rec.decision.action == Action::CatchUpVideo ) ++out.catchUps;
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
            present( t );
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
    AV_CHECK( r.resyncs == 0, "resyncs=" + fmt( r.resyncs ) );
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
TEST( PlaybackAvSyncPolicy, R3_QualityChangeGapIsCaughtUpOnTheFirstPresentAfterIt )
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
    for( const PresentRecord &p : r.presents )
        if( p.index <= flaggedAt )
            AV_CHECK( p.decision.action == Action::None, "present " + fmt( p.index ) + " acted before the change" );
    const PresentRecord *after = nullptr;
    for( const PresentRecord &p : r.presents )
        if( p.index == flaggedAt + 1 ) after = &p;
    AV_CHECK( after != nullptr, "no present after the change" );
    AV_CHECK( after->decision.action == Action::CatchUpVideo,
              std::string( "action=" ) + playback_av_sync::actionName( after->decision.action )
              + " drift_ms=" + fmt( after->driftMs ) );
    AV_CHECK( after->decision.cause == Cause::QualityChange,
              std::string( "cause=" ) + playback_av_sync::causeName( after->decision.cause ) );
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
    auto lateDecision = [&]( const Eligibility &e, bool anchored, Controller &c ) -> Decision
    {
        if( anchored ) c.anchor( 100, 0.0 );
        return c.onPresent( e, 100, 100.0, lateMs, fps );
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
        AV_CHECK( c.onPresent( allEligible(), 100, 100.0, lateMs, fps ).action == Action::None, "cleared anchor" );
    }
    {
        Eligibility on = allEligible();
        on.enabled = playback_av_sync::enabledFor( "1", true, false );   // automation-isolated with env "1"
        AV_CHECK( playback_av_sync::eligible( on ), "automation isolated + env 1 must be eligible" );
        Controller c;
        AV_CHECK( lateDecision( on, true, c ).action == Action::CatchUpVideo, "automation isolated + env 1 must act" );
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
    const int check = finish.indexOf( QStringLiteral( "m_avSync.onPresent(" ) );
    ASSERT_TRUE( check >= 0 );
    const QString block = finish.mid( check );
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
        // the picture is two frames AHEAD of the audio on every present for 5 s (no re-anchor: the drift persists)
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
            if( d.action == Action::ResyncAudio ) { resyncs.push_back( now ); AV_CHECK( d.cause == Cause::AudioBehind, "cause" ); }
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
        std::vector<const PresentRecord *> acts;
        for( const PresentRecord &p : r.presents )
            if( p.decision.action != Action::None ) acts.push_back( &p );
        AV_CHECK( acts.size() >= 4, "acts=" + fmt( acts.size() ) );
        for( size_t i = 0; i < 3 && i < acts.size(); ++i )
            AV_CHECK( acts[i]->decision.action == Action::CatchUpVideo,
                      "act " + fmt( i ) + "=" + playback_av_sync::actionName( acts[i]->decision.action ) );
        if( acts.size() >= 4 )
        {
            AV_CHECK( acts[3]->decision.action == Action::ResyncAudio,
                      std::string( "act 3=" ) + playback_av_sync::actionName( acts[3]->decision.action ) );
            AV_CHECK( acts[3]->decision.cause == Cause::Ineffective,
                      std::string( "cause=" ) + playback_av_sync::causeName( acts[3]->decision.cause ) );
        }
        if( acts.size() >= 5 )
            AV_CHECK( acts[4]->decision.action != Action::ResyncAudio || acts[4]->nowMs - acts[3]->nowMs >= playback_av_sync::kMinAudioResyncIntervalMs,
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
        AV_CHECK( r.resyncs == 0, "fps=" + fmt( cfg.fps ) + " resyncs=" + fmt( r.resyncs ) );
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
        // directly: a pending catch-up blocks a second one, and a taken one blocks until it settles
        const double fps = kFps23976;
        Controller c;
        c.anchor( 100, 0.0 );
        const Decision first = c.onPresent( allEligible(), 100, 100.2, 500.0, fps );
        ASSERT_TRUE( first.action == Action::CatchUpVideo );
        ASSERT_TRUE( c.onPresent( allEligible(), 100, 100.2, 510.0, fps ).action == Action::None );
        const double frames = c.takeCatchUpFrames();
        ASSERT_TRUE( frames > 0.0 );
        ASSERT_EQ( 0.0, c.takeCatchUpFrames() );
        c.noteCatchUpApplied( 100.2 + frames, 520.0 );
        ASSERT_TRUE( c.onPresent( allEligible(), 101, 100.2 + frames, 530.0, fps ).action == Action::None );   // still settling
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
        AV_CHECK( c.onPresent( allEligible(), 100, 100.0, 500.0, fps ).action == Action::None, "fps=" + fmt( fps ) );
        AV_CHECK( c.takeCatchUpFrames() == 0.0, "fps=" + fmt( fps ) );
    }
    {
        Controller c;
        c.anchor( 100, 0.0 );
        AV_CHECK( c.onPresent( allEligible(), 100, 100.0, nan, kFps23976 ).action == Action::None, "now nan" );
        AV_CHECK( c.onPresent( allEligible(), 100, nan, 500.0, kFps23976 ).action == Action::None, "timeline nan" );
        AV_CHECK( c.onPresent( allEligible(), 100, inf, 500.0, kFps23976 ).action == Action::None, "timeline inf" );
        AV_CHECK( c.takeCatchUpFrames() == 0.0, "a non-finite input queued frames" );
        c.anchor( 100, nan );
        AV_CHECK( !c.anchorValid(), "a non-finite anchor is not an anchor" );
    }
    {
        // the catch-up is bounded by kMaxCatchUpMs
        Controller c;
        c.anchor( 100, 0.0 );
        const Decision d = c.onPresent( allEligible(), 100, 100.0, 60000.0, kFps23976 );
        ASSERT_TRUE( d.action == Action::CatchUpVideo );
        ASSERT_TRUE( d.catchUpFrames <= playback_av_sync::kMaxCatchUpMs * kFps23976 / 1000.0 + 1e-9 );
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
    const int checkAt = source.indexOf( QStringLiteral( "m_avSync.onPresent(" ), finishAt );
    ASSERT_TRUE( overlayAt > finishAt );
    ASSERT_TRUE( checkAt > finishAt && checkAt < overlayAt );
    ASSERT_EQ( 1, source.count( QStringLiteral( "m_avSync.onPresent(" ) ) );
    // the consumer's applied branches (legacy and worker) anchor the controller
    const int consumerEnd = source.indexOf( QStringLiteral( "drawFrameNumberLabel( static_cast<int>(displayFrame) );" ), overlayAt );
    ASSERT_TRUE( consumerEnd > overlayAt );
    const QString consumer = source.mid( overlayAt, consumerEnd - overlayAt );
    ASSERT_EQ( 2, consumer.count( QStringLiteral( "m_avSync.anchor(" ) ) );
    // the grant line carries the catch-up inside the guard's grant
    const QString handling = bodyBetween( source, QStringLiteral( "void MainWindow::playbackHandling(int timeDiff)" ),
                                          QStringLiteral( "void MainWindow::showPerformanceProfilingDialog( void )" ) );
    ASSERT_FALSE( handling.isEmpty() );
    ASSERT_EQ( 1, handling.count( QStringLiteral(
        "m_playbackPaceGuard.grant( playback_fps_meter::dropFrameRequestFrames( getPlaybackFramerate(), timeDiff ) + "
        "( playbackConformActive() ? 0.0 : m_avSync.takeCatchUpFrames() ), paceNowMs, playbackPaceGuardFps() )," ) ) );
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
    // the discontinuities are flagged
    ASSERT_EQ( 3, source.count( QStringLiteral( "m_avSync.noteDiscontinuity( playback_av_sync::Cause::QualityChange );" ) ) );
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
