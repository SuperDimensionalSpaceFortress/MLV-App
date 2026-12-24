// PLAYBACK-DECODE-RENDER-OVERLAP-1: on the CUDA texture route the decode + CPU dual-ISO of frame N+1 must run while
// frame N renders and presents. Before this card the stages ran in series with one frame in flight: the GUI only
// asked for N+1 once N was rendered, and the existing playback lookahead (MLVAPP_PLAYBACK_RENDER_LOOKAHEAD_FRAMES)
// could not help, because after every present the GUI recomputed m_frameStillDrawing from
// RenderFrameThread::isIdle(), which counts the speculative lookahead work as busy and so held the timer.
//
// The pipeline test below drives the real pieces MainWindow uses -- NativePaceGuard (the #261 ceiling),
// playback_overlap::effectiveLookaheadFrames, playback_overlap::blocksPlaybackAdvance and the OverlapMeter -- through
// a fake render pipeline on an injected clock: one upstream worker (decode + dual-ISO), one render thread, the GUI
// hop, and the 8 ms poll timer. Bachelor's measured stage costs (30 / 11 / 6 ms) give ~21 fps in series; with two
// frames in flight the timeline holds native pace, frames still present one by one in order, and the meter reports
// the overlap. With the old gate (isIdle: every in-flight frame is busy) the lookahead buys nothing.
#include "../common/minitest.h"
#include "../common/repo_paths.h"

#include "../../platform/qt/PlaybackDecodeRenderOverlap.h"
#include "../../platform/qt/PlaybackNativePaceGuard.h"

#include <QFile>
#include <QString>
#include <QTextStream>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <deque>
#include <future>
#include <map>
#include <mutex>
#include <random>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

using playback_native_pace::NativePaceGuard;
using playback_overlap::OverlapMeter;
using playback_overlap::OverlapSnapshot;
using playback_overlap::StageWorkSpan;
using playback_overlap::UpstreamStage;
using playback_overlap::WorkItem;
using playback_overlap::WorkStage;
using playback_overlap::blocksPlaybackAdvance;
using playback_overlap::effectiveLookaheadFrames;

namespace
{

constexpr double kNativeFps = 24000.0 / 1001.0; // M16-1243 is 23.976
constexpr double kPollMs = 8.0;
constexpr double kStepMs = 0.25;

enum class Gate
{
    IsIdle,             // before: any in-flight frame holds the timer
    ExceptLookahead     // after: only the target's own work and non-lookahead work hold it
};

struct SimFrame
{
    bool lookahead = false;
    int stage = 0;          // 0 queued upstream, 1 upstream, 2 queued render, 3 render, 4 ready, 5 presented
    double doneMs = 0.0;
};

struct PipelineRun
{
    int presented = 0;
    bool inOrder = true;    // every present is exactly the previous one + 1
    bool presentedAny = false;
    double firstPresentMs = 0.0;
    double lastPresentMs = 0.0;
    int maxInFlight = 0;
    OverlapSnapshot overlap;
    double presentedFpsAfterFirst() const
    {
        return ( presented > 1 && lastPresentMs > firstPresentMs )
            ? ( presented - 1 ) * 1000.0 / ( lastPresentMs - firstPresentMs )
            : 0.0;
    }
};

// Every-frame mode (grantWholeFrame), Loop off, wallMs of playback. While the upstream and the render run at once each
// progresses at 1/contention of its speed (both are OpenMP teams over every core); exclusiveRecon is reconMayStart().
PipelineRun simulatePipeline( int lookaheadDepth, Gate gate, double upstreamMs, double renderMs, double hopMs,
                              double contention = 1.0, bool exclusiveRecon = false, double wallMs = 25000.0 )
{
    PipelineRun run;
    NativePaceGuard guard;
    OverlapMeter meter;
    meter.reset( 0.0 );

    std::map<int, SimFrame> frames;     // frame number -> state (presented frames are erased)
    std::deque<int> upstreamQueue;
    std::deque<int> renderQueue;
    int upstreamBusy = -1;
    int renderBusy = -1;
    double upstreamLeft = 0.0;          // uncontended work left, ms
    double renderLeft = 0.0;

    int target = -1;                    // the frame the GUI asked for
    int lastPresented = -1;
    bool stillDrawing = false;
    bool presentScheduled = false;
    double presentAt = 0.0;
    double nextPollMs = 0.0;

    const auto workItems = [&]()
    {
        std::vector<WorkItem> items;
        for( const auto &entry : frames )
        {
            if( entry.second.stage >= 4 ) continue; // Ready frames are not in flight (as in isIdle())
            WorkItem item;
            item.playbackLookahead = entry.second.lookahead;
            item.generation = 1;
            item.frameNumber = entry.first;
            items.push_back( item );
        }
        return items;
    };
    const auto busyForAdvance = [&]()
    {
        const std::vector<WorkItem> items = workItems();
        if( gate == Gate::IsIdle ) return !items.empty();
        for( const WorkItem &item : items )
        {
            if( blocksPlaybackAdvance( item, target, 1 ) ) return true;
        }
        return false;
    };
    const auto request = [&]( int frame, bool lookahead )
    {
        if( frames.count( frame ) )
        {
            return;
        }
        SimFrame f;
        f.lookahead = lookahead;
        frames[frame] = f;
        upstreamQueue.push_back( frame );
    };
    const auto requestTarget = [&]( int frame )
    {
        target = frame;
        stillDrawing = true;
        auto it = frames.find( frame );
        if( it == frames.end() ) request( frame, false );
        for( int offset = 1; offset <= lookaheadDepth; ++offset ) request( frame + offset, true );
    };

    for( double now = 0.0; now <= wallMs; now += kStepMs )
    {
        const double rate = ( upstreamBusy >= 0 && renderBusy >= 0 ) ? 1.0 / contention : 1.0;
        if( upstreamBusy >= 0 ) upstreamLeft -= kStepMs * rate;
        if( renderBusy >= 0 ) renderLeft -= kStepMs * rate;
        // Upstream worker (decode + dual-ISO), one frame at a time, in request order.
        if( upstreamBusy >= 0 && upstreamLeft <= 1e-9 )
        {
            frames[upstreamBusy].stage = 2;
            renderQueue.push_back( upstreamBusy );
            upstreamBusy = -1;
            meter.upstreamEnd( now );
        }
        if( upstreamBusy < 0 && !upstreamQueue.empty()
         && playback_overlap::reconMayStart( exclusiveRecon, renderBusy >= 0, !renderQueue.empty() ) )
        {
            upstreamBusy = upstreamQueue.front();
            upstreamQueue.pop_front();
            frames[upstreamBusy].stage = 1;
            upstreamLeft = upstreamMs;
            meter.upstreamBegin( now, renderBusy >= 0 || presentScheduled );
        }
        // Render thread.
        if( renderBusy >= 0 && renderLeft <= 1e-9 )
        {
            frames[renderBusy].stage = 4;
            frames[renderBusy].doneMs = now;
            renderBusy = -1;
            meter.renderEnd( now );
            // frameReady -> drawFrameReady: present the target if it is the frame just finished...
            if( !presentScheduled && frames.count( target ) && frames[target].stage == 4 )
            {
                presentScheduled = true;
                presentAt = now + hopMs;
            }
            else if( !presentScheduled )
            {
                // ...otherwise nothing matches: recompute still-drawing (the empty-acquire path).
                stillDrawing = busyForAdvance() || ( frames.count( target ) && frames[target].stage < 5 );
            }
        }
        if( renderBusy < 0 && !renderQueue.empty() )
        {
            renderBusy = renderQueue.front();
            renderQueue.pop_front();
            frames[renderBusy].stage = 3;
            renderLeft = renderMs;
            meter.renderBegin( now, upstreamBusy >= 0 || !upstreamQueue.empty() );
        }
        int inFlight = 0;
        for( const auto &entry : frames ) if( entry.second.stage < 5 ) ++inFlight;
        if( inFlight > run.maxInFlight ) run.maxInFlight = inFlight;

        // The GUI present (drawFrameReady -> finishPresentedFrame).
        if( presentScheduled && now >= presentAt )
        {
            presentScheduled = false;
            if( lastPresented >= 0 && target != lastPresented + 1 ) run.inOrder = false;
            lastPresented = target;
            frames.erase( target );
            ++run.presented;
            if( !run.presentedAny ) run.firstPresentMs = now;
            run.presentedAny = true;
            run.lastPresentMs = now;
            stillDrawing = busyForAdvance();
        }

        // The 8 ms poll timer (timerFrameEvent): advance one whole frame when not still drawing.
        if( now >= nextPollMs )
        {
            nextPollMs += kPollMs;
            if( !stillDrawing )
            {
                if( target < 0 || guard.grantWholeFrame( now, kNativeFps ) )
                {
                    requestTarget( target + 1 );
                    if( frames[target].stage == 4 && !presentScheduled )
                    {
                        presentScheduled = true; // covered and already rendered
                        presentAt = now + hopMs;
                    }
                }
            }
        }
    }
    run.overlap = meter.snapshot( wallMs );
    return run;
}

} // namespace

TEST(PlaybackDecodeRenderOverlapPolicy, LookaheadIsOnByDefaultOnlyOnTheTextureRouteAndZeroIsTheKillSwitch)
{
    ASSERT_EQ( effectiveLookaheadFrames( -1, true ), 2 );
    ASSERT_EQ( effectiveLookaheadFrames( -1, false ), 0 );
    ASSERT_EQ( effectiveLookaheadFrames( 0, true ), 0 );
    ASSERT_EQ( effectiveLookaheadFrames( 1, false ), 1 );
    ASSERT_EQ( effectiveLookaheadFrames( 1, true ), 1 );
    ASSERT_EQ( effectiveLookaheadFrames( 9, true ), 3 );
}

TEST(PlaybackDecodeRenderOverlapPolicy, OnlySpeculativeWorkForAnotherFrameRunsBehindTheTimer)
{
    WorkItem item;
    item.generation = 7;
    item.frameNumber = 12;

    item.playbackLookahead = false;
    ASSERT_TRUE( blocksPlaybackAdvance( item, 11, 7 ) );  // a normal request always holds the timer
    item.playbackLookahead = true;
    ASSERT_TRUE( blocksPlaybackAdvance( item, 12, 7 ) );  // the frame the GUI asked for holds it
    ASSERT_FALSE( blocksPlaybackAdvance( item, 11, 7 ) ); // a frame ahead of the target does not
    ASSERT_TRUE( blocksPlaybackAdvance( item, 11, 8 ) );  // an older generation is not ours to ignore
    ASSERT_TRUE( blocksPlaybackAdvance( item, -1, 7 ) );  // no target: keep the old behaviour
}

TEST(PlaybackDecodeRenderOverlapPolicy, AReconStartsOnlyWhenTheRenderThreadHasNothingToRender)
{
    ASSERT_TRUE( playback_overlap::reconMayStart( true, false, false ) );
    ASSERT_FALSE( playback_overlap::reconMayStart( true, true, false ) );  // a render is running
    ASSERT_FALSE( playback_overlap::reconMayStart( true, false, true ) );  // a reconned frame waits to render
    ASSERT_TRUE( playback_overlap::reconMayStart( false, true, true ) );   // MLVAPP_PLAYBACK_OVERLAP_RECON_EXCLUSIVE=0
}

TEST(PlaybackDecodeRenderOverlapMeter, DecodeAndReconBusyAreSplitOut)
{
    OverlapMeter meter;
    meter.reset( 0.0 );
    meter.upstreamBegin( 0.0, false, playback_overlap::UpstreamStage::Decode );
    meter.upstreamEnd( 4.0, playback_overlap::UpstreamStage::Decode );
    meter.upstreamBegin( 4.0, false, playback_overlap::UpstreamStage::Recon );
    meter.upstreamBegin( 10.0, false, playback_overlap::UpstreamStage::Decode ); // next frame decodes under the recon
    meter.upstreamEnd( 14.0, playback_overlap::UpstreamStage::Decode );
    meter.upstreamEnd( 34.0, playback_overlap::UpstreamStage::Recon );
    meter.noteReconHeldForRender();
    const OverlapSnapshot s = meter.snapshot( 34.0 );
    ASSERT_NEAR( s.decodeBusyMs, 8.0, 1e-9 );
    ASSERT_NEAR( s.reconBusyMs, 30.0, 1e-9 );
    ASSERT_NEAR( s.upstreamBusyMs, 34.0, 1e-9 ); // the union, not the sum
    ASSERT_EQ( s.reconStartsHeldForRender, 1u );
}
TEST(PlaybackDecodeRenderOverlapMeter, SerialStagesReportNoOverlap)
{
    OverlapMeter meter;
    meter.reset( 0.0 );
    for( int frame = 0; frame < 4; ++frame )
    {
        const double t = frame * 47.0;
        meter.upstreamBegin( t, false );
        meter.upstreamEnd( t + 30.0 );
        meter.renderBegin( t + 30.0, false );
        meter.renderEnd( t + 41.0 );
    }
    const OverlapSnapshot s = meter.snapshot( 4 * 47.0 );
    ASSERT_EQ( s.upstreamStarts, 4u );
    ASSERT_EQ( s.upstreamStartsOverlapped, 0u );
    ASSERT_EQ( s.renderStarts, 4u );
    ASSERT_NEAR( s.upstreamBusyMs, 120.0, 1e-9 );
    ASSERT_NEAR( s.renderBusyMs, 44.0, 1e-9 );
   ASSERT_NEAR( s.overlapFractionOfRender(), 0.0, 1e-9 );
}

TEST(PlaybackDecodeRenderOverlapMeter, NextFrameUpstreamUnderTheRenderIsCountedAsOverlap)
{
    OverlapMeter meter;
    meter.reset( 0.0 );
    meter.upstreamBegin( 0.0, false );   // frame 0 decode + dual-ISO
    meter.upstreamEnd( 30.0 );
    meter.renderBegin( 30.0, false );    // frame 0 render...
    meter.upstreamBegin( 30.0, true );   // ...while frame 1 decodes
    meter.renderEnd( 41.0 );
    meter.upstreamEnd( 60.0 );
    meter.renderBegin( 60.0, true );     // frame 1 render, frame 2 already queued upstream
    meter.renderEnd( 71.0 );
    const OverlapSnapshot s = meter.snapshot( 71.0 );
    ASSERT_EQ( s.upstreamStartsOverlapped, 1u );
    ASSERT_EQ( s.renderStartsWithUpstreamInFlight, 1u );
    ASSERT_NEAR( s.overlapMs, 11.0, 1e-9 );
    ASSERT_NEAR( s.renderBusyMs, 22.0, 1e-9 );
    ASSERT_NEAR( s.overlapFractionOfRender(), 0.5, 1e-9 );
    ASSERT_NEAR( s.upstreamEngagement(), 0.5, 1e-9 );
    ASSERT_NEAR( s.windowMs, 71.0, 1e-9 );
}

// CPU-AMAZE-FULL-RES-OVERLAP-1: the playback prep thread's build span.
namespace
{

// The meter as it is on master (764a1ff0), without the recon activity word: the reference for "the existing fields do
// not change". Do not keep it in step with the header; it is a frozen copy on purpose.
class MasterMeter
{
public:
    void reset( double nowMs )
    {
        m_snapshot = OverlapSnapshot();
        m_upstreamActive = m_decodeActive = m_reconActive = m_renderActive = 0;
        m_resetMs = nowMs;
        m_lastMs = nowMs;
        m_armed = true;
    }
    void upstreamBegin( double nowMs, bool downstreamFrameInFlight, UpstreamStage stage )
    {
        if( !m_armed ) return;
        advance( nowMs );
        ++m_upstreamActive;
        ++( stage == UpstreamStage::Decode ? m_decodeActive : m_reconActive );
        ++m_snapshot.upstreamStarts;
        if( downstreamFrameInFlight ) ++m_snapshot.upstreamStartsOverlapped;
    }
    void upstreamEnd( double nowMs, UpstreamStage stage )
    {
        if( !m_armed ) return;
        advance( nowMs );
        if( m_upstreamActive > 0 ) --m_upstreamActive;
        int &active = stage == UpstreamStage::Decode ? m_decodeActive : m_reconActive;
        if( active > 0 ) --active;
    }
    void renderBegin( double nowMs, bool upstreamWorkInFlight )
    {
        if( !m_armed ) return;
        advance( nowMs );
        ++m_renderActive;
        ++m_snapshot.renderStarts;
        if( upstreamWorkInFlight ) ++m_snapshot.renderStartsWithUpstreamInFlight;
    }
    void renderEnd( double nowMs )
    {
        if( !m_armed ) return;
        advance( nowMs );
        if( m_renderActive > 0 ) --m_renderActive;
    }
    OverlapSnapshot snapshot( double nowMs )
    {
        if( m_armed ) advance( nowMs );
        return m_snapshot;
    }

private:
    void advance( double nowMs )
    {
        if( nowMs <= m_lastMs ) return;
        const double dt = nowMs - m_lastMs;
        if( m_upstreamActive > 0 ) m_snapshot.upstreamBusyMs += dt;
        if( m_decodeActive > 0 ) m_snapshot.decodeBusyMs += dt;
        if( m_reconActive > 0 ) m_snapshot.reconBusyMs += dt;
        if( m_renderActive > 0 ) m_snapshot.renderBusyMs += dt;
        if( m_upstreamActive > 0 && m_renderActive > 0 ) m_snapshot.overlapMs += dt;
        m_lastMs = nowMs;
        m_snapshot.windowMs = nowMs - m_resetMs;
    }

    OverlapSnapshot m_snapshot;
    int m_upstreamActive = 0;
    int m_decodeActive = 0;
    int m_reconActive = 0;
    int m_renderActive = 0;
    double m_resetMs = 0.0;
    double m_lastMs = 0.0;
    bool m_armed = false;
};

// Exact, not near: both meters add the same numbers in the same order.
bool existingFieldsEqual( const OverlapSnapshot &a, const OverlapSnapshot &b )
{
    return a.upstreamStarts == b.upstreamStarts && a.upstreamStartsOverlapped == b.upstreamStartsOverlapped
        && a.renderStarts == b.renderStarts
        && a.renderStartsWithUpstreamInFlight == b.renderStartsWithUpstreamInFlight
        && a.upstreamBusyMs == b.upstreamBusyMs && a.decodeBusyMs == b.decodeBusyMs && a.reconBusyMs == b.reconBusyMs
        && a.reconStartsHeldForRender == b.reconStartsHeldForRender && a.renderBusyMs == b.renderBusyMs
        && a.overlapMs == b.overlapMs && a.windowMs == b.windowMs;
}

enum class Stage
{
    Decode,
    Recon,
    Render
};

WorkStage workStage( Stage stage )
{
    return stage == Stage::Decode ? WorkStage::Decode : stage == Stage::Recon ? WorkStage::Recon : WorkStage::Render;
}

// The call that feeds the totals: RenderFrameThread makes it while it holds its own lock.
template <typename Meter>
void totalsBegin( Meter &meter, Stage stage, double ms, bool flag = false )
{
    if( stage == Stage::Render ) meter.renderBegin( ms, flag );
    else meter.upstreamBegin( ms, flag, stage == Stage::Decode ? UpstreamStage::Decode : UpstreamStage::Recon );
}

template <typename Meter>
void totalsEnd( Meter &meter, Stage stage, double ms )
{
    if( stage == Stage::Render ) meter.renderEnd( ms );
    else meter.upstreamEnd( ms, stage == Stage::Decode ? UpstreamStage::Decode : UpstreamStage::Recon );
}

// A stage with no wait around its work: both of its calls carry one stamp.
void stageBegin( OverlapMeter &meter, Stage stage, double ms )
{
    totalsBegin( meter, stage, ms );
    meter.workBegin( workStage( stage ), ms );
}
void stageEnd( OverlapMeter &meter, Stage stage, double ms )
{
    meter.workEnd( workStage( stage ), ms );
    totalsEnd( meter, stage, ms );
}
void stageBegin( MasterMeter &meter, Stage stage, double ms ) { totalsBegin( meter, stage, ms ); }
void stageEnd( MasterMeter &meter, Stage stage, double ms ) { totalsEnd( meter, stage, ms ); }

// Play, and the printed row of a play that stopped at `ms`. The GUI reads each stamp first and calls the meter later.
void play( OverlapMeter &meter, double ms ) { meter.openPlayWindow( ms ); }
OverlapSnapshot stop( OverlapMeter &meter, double ms ) { return meter.playWindow( ms ); }

double stageBusyMs( const OverlapSnapshot &s, Stage stage )
{
    return stage == Stage::Decode ? s.decodeBusyMs : stage == Stage::Recon ? s.reconBusyMs : s.renderBusyMs;
}

// Input 1: a prep end read at 20 arrives after a whole 30-40 stage span.
void checkALatePrepEnd( Stage stage )
{
    OverlapMeter meter;
    play( meter, 0.0 );
    meter.prepBegin( 10.0 );
    stageBegin( meter, stage, 30.0 );
    stageEnd( meter, stage, 40.0 );
    meter.prepEnd( 20.0 );
    const OverlapSnapshot s = stop( meter, 50.0 );
    ASSERT_TRUE( s.prepMeasured );
    ASSERT_NEAR( 10.0, s.prepBusyMs, 1e-9 );
    ASSERT_TRUE( s.prepUpstreamOverlapExact && s.prepRenderOverlapExact );
    ASSERT_NEAR( s.prepUpstreamOverlapMaxMs, 0.0, 1e-9 );
    ASSERT_NEAR( s.prepRenderOverlapMaxMs, 0.0, 1e-9 );
    ASSERT_NEAR( 10.0, stageBusyMs( s, stage ), 1e-9 );
}

// Input 2: a stage end read at 10 arrives after a prep begin at 20.
void checkALateStageEnd( Stage stage )
{
    OverlapMeter meter;
    MasterMeter master;
    play( meter, 0.0 );
    master.reset( 0.0 );
    stageBegin( meter, stage, 0.0 );
    stageBegin( master, stage, 0.0 );
    meter.prepBegin( 20.0 );
    stageEnd( meter, stage, 10.0 );
    stageEnd( master, stage, 10.0 );
    meter.prepEnd( 30.0 );
    const OverlapSnapshot s = stop( meter, 40.0 );
    ASSERT_NEAR( 10.0, stageBusyMs( s, stage ), 1e-9 );
    ASSERT_TRUE( existingFieldsEqual( s, master.snapshot( 40.0 ) ) );
    ASSERT_NEAR( 10.0, s.prepBusyMs, 1e-9 );
}

} // namespace

TEST(PlaybackPrepOverlapMeter, ALatePrepEndDoesNotReachALaterDecode) { checkALatePrepEnd( Stage::Decode ); }
TEST(PlaybackPrepOverlapMeter, ALatePrepEndDoesNotReachALaterRecon) { checkALatePrepEnd( Stage::Recon ); }
TEST(PlaybackPrepOverlapMeter, ALatePrepEndDoesNotReachALaterRender) { checkALatePrepEnd( Stage::Render ); }
TEST(PlaybackPrepOverlapMeter, ALateDecodeEndIsNotStretchedByAPrepBegin) { checkALateStageEnd( Stage::Decode ); }
TEST(PlaybackPrepOverlapMeter, ALateReconEndIsNotStretchedByAPrepBegin) { checkALateStageEnd( Stage::Recon ); }
TEST(PlaybackPrepOverlapMeter, ALateRenderEndIsNotStretchedByAPrepBegin) { checkALateStageEnd( Stage::Render ); }

TEST(PlaybackPrepOverlapMeter, PrepAloneIsBusyWithNoOverlap)
{
    OverlapMeter meter;
    ASSERT_FALSE( stop( meter, 5.0 ).prepMeasured );   // no Play yet: nothing was measured
    play( meter, 10.0 );
    meter.prepBegin( 12.0 );
    meter.prepEnd( 28.0 );
    const OverlapSnapshot s = stop( meter, 40.0 );
    ASSERT_TRUE( s.prepMeasured );
    ASSERT_NEAR( 16.0, s.prepBusyMs, 1e-9 );
    ASSERT_TRUE( s.prepUpstreamOverlapExact && s.prepRenderOverlapExact );
    ASSERT_NEAR( s.prepUpstreamOverlapMaxMs, 0.0, 1e-9 );
    ASSERT_NEAR( s.prepRenderOverlapMaxMs, 0.0, 1e-9 );
    ASSERT_NEAR( 30.0, s.windowMs, 1e-9 );
}

TEST(PlaybackPrepOverlapMeter, PrepSharesTimeWithUpstreamOnceAndWithRender)
{
    OverlapMeter meter;
    play( meter, 0.0 );
    stageBegin( meter, Stage::Render, 0.0 );
    meter.prepBegin( 2.0 );
    stageEnd( meter, Stage::Render, 5.0 );
    stageBegin( meter, Stage::Recon, 6.0 );
    stageBegin( meter, Stage::Decode, 8.0 );    // both upstream workers: still one stretch of upstream time
    stageEnd( meter, Stage::Recon, 10.0 );
    meter.prepEnd( 18.0 );
    stageEnd( meter, Stage::Decode, 35.0 );
    const OverlapSnapshot s = stop( meter, 35.0 );
    ASSERT_TRUE( s.prepMeasured );
    ASSERT_NEAR( 16.0, s.prepBusyMs, 1e-9 );
    ASSERT_NEAR( 3.0, s.prepRenderOverlapMaxMs, 1e-9 );
    ASSERT_NEAR( 12.0, s.prepUpstreamOverlapMaxMs, 1e-9 );
}

TEST(PlaybackPrepOverlapMeter, APlayDuringABuildKeepsOnlyThePartAfterIt)
{
    // A build or a render running across Play counts from Play on.
    OverlapMeter meter;
    play( meter, 0.0 );
    stageBegin( meter, Stage::Render, 2.0 );
    meter.prepBegin( 4.0 );
    play( meter, 10.0 );
    ASSERT_NEAR( 5.0, stop( meter, 15.0 ).prepBusyMs, 1e-9 );
    stageEnd( meter, Stage::Render, 16.0 );
    meter.prepEnd( 20.0 );
    meter.prepBegin( 30.0 );
    meter.prepEnd( 35.0 );
    const OverlapSnapshot s = stop( meter, 40.0 );
    ASSERT_TRUE( s.prepMeasured );
    ASSERT_NEAR( 15.0, s.prepBusyMs, 1e-9 );
    ASSERT_NEAR( 6.0, s.prepRenderOverlapMaxMs, 1e-9 );
    // A build that ended before Play but arrives after it is not in the window.
    meter.prepBegin( 41.0 );
    play( meter, 50.0 );
    meter.prepEnd( 45.0 );
    meter.prepBegin( 52.0 );
    meter.prepEnd( 53.0 );
    ASSERT_NEAR( 1.0, stop( meter, 60.0 ).prepBusyMs, 1e-9 );
}

TEST(PlaybackPrepOverlapMeter, AStopDuringABuildCountsItUpToTheStop)
{
    OverlapMeter meter;
    play( meter, 0.0 );
    stageBegin( meter, Stage::Recon, 8.0 );
    meter.prepBegin( 10.0 );
    const OverlapSnapshot s = stop( meter, 25.0 );   // both still running
    ASSERT_TRUE( s.prepMeasured );
    ASSERT_NEAR( 15.0, s.prepBusyMs, 1e-9 );
    ASSERT_NEAR( 15.0, s.prepUpstreamOverlapMaxMs, 1e-9 );
    // The build ends after the stop (its result is dropped or drained), then the next Play.
    meter.prepEnd( 31.0 );
    stageEnd( meter, Stage::Recon, 32.0 );
    play( meter, 40.0 );
    meter.prepBegin( 44.0 );
    meter.prepEnd( 46.0 );
    ASSERT_NEAR( 2.0, stop( meter, 50.0 ).prepBusyMs, 1e-9 );
}

TEST(PlaybackPrepOverlapMeter, AnUnpairedCallChangesNothing)
{
    OverlapMeter meter;
    play( meter, 0.0 );
    meter.prepEnd( 5.0 );
    meter.prepBegin( 10.0 );
    meter.prepBegin( 11.0 );
    meter.prepEnd( 14.0 );
    meter.prepEnd( 16.0 );
    ASSERT_NEAR( 4.0, stop( meter, 20.0 ).prepBusyMs, 1e-9 );
}

TEST(PlaybackPrepOverlapMeter, AStampStillOnItsWayAtTheSnapshotMakesThePrepFieldsUnavailable)
{
    // Prep end read, not yet recorded: counting to the snapshot would be too long, leaving it out too short.
    OverlapMeter meter;
    play( meter, 0.0 );
    meter.prepBegin( 10.0 );
    meter.announcePrepStamp();
    ASSERT_FALSE( stop( meter, 50.0 ).prepMeasured );
    meter.prepEnd( 20.0 );
    ASSERT_TRUE( stop( meter, 50.0 ).prepMeasured );
    ASSERT_NEAR( 10.0, stop( meter, 50.0 ).prepBusyMs, 1e-9 );
    // The same for each stage call.
    for( Stage stage : { Stage::Decode, Stage::Recon, Stage::Render } )
    {
        meter.announceWorkStamp( workStage( stage ) );
        ASSERT_FALSE( stop( meter, 60.0 ).prepMeasured );
        stageBegin( meter, stage, 60.0 );
        ASSERT_TRUE( stop( meter, 60.0 ).prepMeasured );
        meter.announceWorkStamp( workStage( stage ) );
        ASSERT_FALSE( stop( meter, 60.0 ).prepMeasured );
        stageEnd( meter, stage, 60.0 );
        ASSERT_TRUE( stop( meter, 60.0 ).prepMeasured );
    }
}

TEST(PlaybackPrepOverlapMeter, AFullLogSaysUnavailableNeverAShortCount)
{
    // Eight slots answer for seven spans. Fill one log at a time: prep, decode, recon, render.
    for( int filled = 0; filled < 4; ++filled )
    {
        OverlapMeter meter( 8 );
        MasterMeter master;
        play( meter, 0.0 );
        master.reset( 0.0 );
        const auto addSpan = [&]( double at )
        {
            if( filled == 0 )
            {
                meter.prepBegin( at );
                meter.prepEnd( at + 1.0 );
                return;
            }
            const Stage stage = filled == 1 ? Stage::Decode : filled == 2 ? Stage::Recon : Stage::Render;
            stageBegin( meter, stage, at );
            stageBegin( master, stage, at );
            stageEnd( meter, stage, at + 1.0 );
            stageEnd( master, stage, at + 1.0 );
        };
        for( int i = 0; i < 7; ++i ) addSpan( 10.0 * i );
        ASSERT_TRUE( stop( meter, 65.0 ).prepMeasured );
        master.snapshot( 65.0 );
        for( int i = 7; i < 40; ++i )
        {
            addSpan( 10.0 * i );
            const OverlapSnapshot s = stop( meter, 10.0 * i + 5.0 );
            ASSERT_FALSE( s.prepMeasured );
            ASSERT_TRUE( existingFieldsEqual( s, master.snapshot( 10.0 * i + 5.0 ) ) );   // these never run out
        }
        // The next Play starts with the whole log again.
        play( meter, 1000.0 );
        meter.prepBegin( 1001.0 );
        meter.prepEnd( 1004.0 );
        const OverlapSnapshot next = stop( meter, 1010.0 );
        ASSERT_TRUE( next.prepMeasured );
        ASSERT_NEAR( 3.0, next.prepBusyMs, 1e-9 );
    }
    // The size the app uses.
    OverlapMeter meter;
    play( meter, 0.0 );
    const int spans = static_cast<int>( playback_overlap::kOverlapSpanCapacity ) - 1;
    for( int i = 0; i < spans; ++i )
    {
        meter.prepBegin( 2.0 * i );
        meter.prepEnd( 2.0 * i + 1.0 );
    }
    const OverlapSnapshot last = stop( meter, 2.0 * spans );
    ASSERT_TRUE( last.prepMeasured );
    ASSERT_NEAR( static_cast<double>( spans ), last.prepBusyMs, 1e-6 );
    meter.prepBegin( 2.0 * spans );
    ASSERT_FALSE( stop( meter, 2.0 * spans + 1.0 ).prepMeasured );
}

TEST(PlaybackPrepOverlapMeter, EarlierPlaysTakeNoRoomInTheLog)
{
    // Two slots: one span of an earlier play and one of this play. One log at a time: prep, decode, recon, render.
    for( int filled = 0; filled < 4; ++filled )
    {
        OverlapMeter meter( 2 );
        const auto addSpan = [&]( double from, double to )
        {
            if( filled == 0 )
            {
                meter.prepBegin( from );
                meter.prepEnd( to );
                return;
            }
            const Stage stage = filled == 1 ? Stage::Decode : filled == 2 ? Stage::Recon : Stage::Render;
            stageBegin( meter, stage, from );
            stageEnd( meter, stage, to );
        };
        addSpan( 1.0, 2.0 );
        for( int n = 1; n <= 5; ++n )
        {
            play( meter, 10.0 * n );
            addSpan( 10.0 * n + 1.0, 10.0 * n + 2.0 );
            const OverlapSnapshot s = stop( meter, 10.0 * n + 3.0 );
            ASSERT_TRUE( s.prepMeasured );
            ASSERT_NEAR( filled == 0 ? 1.0 : 0.0, s.prepBusyMs, 1e-9 );
        }
        addSpan( 53.0, 54.0 );   // two spans in this play: more than two slots answer for
        ASSERT_FALSE( stop( meter, 55.0 ).prepMeasured );
    }
    // The size the app uses, filled to its limit after one older build.
    OverlapMeter meter;
    meter.prepBegin( 1.0 );
    meter.prepEnd( 2.0 );
    play( meter, 10.0 );
    const int spans = static_cast<int>( playback_overlap::kOverlapSpanCapacity ) - 1;
    for( int i = 0; i < spans; ++i )
    {
        meter.prepBegin( 11.0 + 42.0 * i );
        meter.prepEnd( 12.0 + 42.0 * i );
    }
    const OverlapSnapshot s = stop( meter, 1376200.0 );
    ASSERT_TRUE( s.prepMeasured );
    ASSERT_NEAR( static_cast<double>( spans ), s.prepBusyMs, 1e-6 );
}

namespace
{

// The work ends at 20, the lock is free at 40, and prep builds from 25 to 35: beside the wait, not beside the work.
void checkALockWaitAfterTheWork( Stage stage )
{
    OverlapMeter meter;
    MasterMeter master;
    double now = 0.0;
    play( meter, now );
    master.reset( now );
    totalsBegin( meter, stage, now );
    totalsBegin( master, stage, now );
    {
        StageWorkSpan span( meter, workStage( stage ), [&now]() { return now; } );
        now = 20.0;
    }
    meter.prepBegin( 25.0 );
    meter.prepEnd( 35.0 );
    now = 40.0;
    totalsEnd( meter, stage, now );
    totalsEnd( master, stage, now );
    const OverlapSnapshot s = stop( meter, 50.0 );
    ASSERT_TRUE( s.prepMeasured );
    ASSERT_NEAR( 10.0, s.prepBusyMs, 1e-9 );
    ASSERT_TRUE( s.prepUpstreamOverlapExact && s.prepRenderOverlapExact );
    ASSERT_NEAR( s.prepUpstreamOverlapMaxMs, 0.0, 1e-9 );
    ASSERT_NEAR( s.prepRenderOverlapMaxMs, 0.0, 1e-9 );
    ASSERT_NEAR( 40.0, stageBusyMs( s, stage ), 1e-9 );   // the totals keep the wait, as on master
    ASSERT_TRUE( existingFieldsEqual( s, master.snapshot( 50.0 ) ) );
}

} // namespace

TEST(PlaybackPrepOverlapMeter, ALockWaitAfterADecodeIsNotDecodeWork) { checkALockWaitAfterTheWork( Stage::Decode ); }
TEST(PlaybackPrepOverlapMeter, ALockWaitAfterAReconIsNotReconWork) { checkALockWaitAfterTheWork( Stage::Recon ); }
TEST(PlaybackPrepOverlapMeter, ALockWaitAfterARenderIsNotRenderWork) { checkALockWaitAfterTheWork( Stage::Render ); }

TEST(PlaybackPrepOverlapMeter, ALockWaitBeforeOrInsideTheWorkIsNotCountedEither)
{
    // Recon waits for the lock before its work (the retained-Bayer drain) and, on one fallback, in the middle of it.
    for( Stage stage : { Stage::Decode, Stage::Recon, Stage::Render } )
    {
        OverlapMeter meter;
        double now = 0.0;
        play( meter, now );
        totalsBegin( meter, stage, now );
        meter.prepBegin( 2.0 );
        now = 10.0;
        StageWorkSpan span( meter, workStage( stage ), [&now]() { return now; } );
        now = 15.0;
        span.end();
        now = 22.0;
        span.begin();
        now = 30.0;
        span.end();
        meter.prepEnd( 28.0 );
        totalsEnd( meter, stage, 33.0 );
        const OverlapSnapshot s = stop( meter, 40.0 );
        ASSERT_TRUE( s.prepMeasured );
        ASSERT_NEAR( 26.0, s.prepBusyMs, 1e-9 );
        ASSERT_NEAR( 11.0, stage == Stage::Render ? s.prepRenderOverlapMaxMs : s.prepUpstreamOverlapMaxMs, 1e-9 );   // 10-15, 22-28
        ASSERT_NEAR( 33.0, stageBusyMs( s, stage ), 1e-9 );
    }
}

TEST(PlaybackPrepOverlapMeter, AStageCallAfterTheStopStampIsNotInTheRow)
{
    // Play 1000, a stage from 1005, prep 1010 to 1025, the stop stamp at 1020. Before the row is read, the stage ends at
    // 1030 and starts again at 1035.
    for( Stage stage : { Stage::Render, Stage::Decode, Stage::Recon } )
    {
        OverlapMeter meter;
        meter.reset( 1000.0 );
        play( meter, 1000.0 );
        stageBegin( meter, stage, 1005.0 );
        meter.prepBegin( 1010.0 );
        meter.prepEnd( 1025.0 );
        stageEnd( meter, stage, 1030.0 );
        stageBegin( meter, stage, 1035.0 );
        const OverlapSnapshot s = stop( meter, 1020.0 );
        ASSERT_NEAR( 20.0, s.windowMs, 1e-9 );
        ASSERT_NEAR( 15.0, stageBusyMs( s, stage ), 1e-9 );
        ASSERT_EQ( 1u, stage == Stage::Render ? s.renderStarts : s.upstreamStarts );
        ASSERT_TRUE( s.prepMeasured );
        ASSERT_NEAR( 10.0, s.prepBusyMs, 1e-9 );
        ASSERT_NEAR( 30.0, stageBusyMs( meter.snapshot( 1040.0 ), stage ), 1e-9 );   // the other totals got all of it
    }
}

TEST(PlaybackPrepOverlapMeter, AStageCallStampedBeforeAnEdgeCountsThereHoweverLateItLands)
{
    for( Stage stage : { Stage::Render, Stage::Decode, Stage::Recon } )
    {
        // One start at 1005. Its end is read at 1015 and lands after the stop stamp of 1020 was read, and so does the
        // next start, read at 1021.
        OverlapMeter atStop;
        play( atStop, 1000.0 );
        totalsBegin( atStop, stage, 1005.0 );
        totalsEnd( atStop, stage, 1015.0 );
        totalsBegin( atStop, stage, 1021.0 );
        const OverlapSnapshot s = stop( atStop, 1020.0 );
        ASSERT_NEAR( 10.0, stageBusyMs( s, stage ), 1e-9 );
        ASSERT_EQ( 1u, stage == Stage::Render ? s.renderStarts : s.upstreamStarts );
        // A start read at 995 lands just after Play's stamp of 1000: running at Play, but no start of this play.
        OverlapMeter atPlay;
        play( atPlay, 1000.0 );
        totalsBegin( atPlay, stage, 995.0, true );
        totalsEnd( atPlay, stage, 1007.0 );
        const OverlapSnapshot p = stop( atPlay, 1040.0 );
        ASSERT_NEAR( 7.0, stageBusyMs( p, stage ), 1e-9 );
        ASSERT_EQ( 0u, p.renderStarts + p.upstreamStarts + p.upstreamStartsOverlapped + p.renderStartsWithUpstreamInFlight );
    }
}

TEST(PlaybackPrepOverlapMeter, AHeldReconStartIsCountedWithTheStartItself)
{
    OverlapMeter meter;
    meter.reset( 1000.0 );
    play( meter, 1000.0 );
    meter.noteReconHeldForRender();
    totalsBegin( meter, Stage::Recon, 1004.0 );
    totalsEnd( meter, Stage::Recon, 1008.0 );
    totalsBegin( meter, Stage::Recon, 1010.0 );   // not held
    totalsEnd( meter, Stage::Recon, 1012.0 );
    meter.noteReconHeldForRender();
    totalsBegin( meter, Stage::Decode, 1013.0 );   // a decode start in between does not take it
    const OverlapSnapshot beforeItsStart = stop( meter, 1020.0 );
    ASSERT_EQ( 1u, beforeItsStart.reconStartsHeldForRender );
    totalsBegin( meter, Stage::Recon, 1021.0 );
    const OverlapSnapshot s = stop( meter, 1020.0 );
    ASSERT_EQ( 1u, s.reconStartsHeldForRender );
    ASSERT_EQ( 3u, s.upstreamStarts );
    ASSERT_EQ( 2u, stop( meter, 1030.0 ).reconStartsHeldForRender );
    ASSERT_EQ( 2u, meter.snapshot( 1030.0 ).reconStartsHeldForRender );   // the other totals count at once, as on master
}

TEST(PlaybackPrepOverlapMeter, AStageRunningAcrossTheResetStillCountsFromPlayOn)
{
    // A paused warm the recon worker took just before the meter's reset: it runs from 990 to 1007.
    for( Stage stage : { Stage::Recon, Stage::Decode, Stage::Render } )
    {
        OverlapMeter meter;
        meter.reset( 900.0 );
        stageBegin( meter, stage, 990.0 );
        meter.reset( 995.0 );
        play( meter, 1000.0 );
        stageEnd( meter, stage, 1007.0 );
        const OverlapSnapshot s = stop( meter, 1040.0 );
        ASSERT_NEAR( 7.0, stageBusyMs( s, stage ), 1e-9 );
        ASSERT_NEAR( stage == Stage::Render ? 0.0 : 7.0, s.upstreamBusyMs, 1e-9 );
        ASSERT_EQ( 0u, s.renderStarts + s.upstreamStarts );
    }
}

TEST(PlaybackPrepOverlapMeter, ALongPlayAndAsManyLateCallsAsAllowedKeepEveryCount)
{
    // 2000 frames of one decode, recon and render each. Master's meter hears only the calls up to the stop stamp; ours
    // hears as many more as it allows, both before the window is opened and before the row is read.
    const auto frame = []( auto &meter, double at )
    {
        totalsBegin( meter, Stage::Decode, at, true );
        totalsEnd( meter, Stage::Decode, at + 3.0 );
        totalsBegin( meter, Stage::Recon, at + 2.5 + 0.75 );
        totalsBegin( meter, Stage::Render, at + 4.0, true );
        totalsEnd( meter, Stage::Recon, at + 6.0 );
        totalsEnd( meter, Stage::Render, at + 7.0 );
    };
    const auto lateRenders = []( OverlapMeter &meter, double at, size_t calls )
    {
        for( size_t i = 0; i < calls; i += 2 )
        {
            totalsBegin( meter, Stage::Render, at );
            totalsEnd( meter, Stage::Render, at );
        }
    };
    OverlapMeter meter;
    MasterMeter master;
    for( int i = 0; i < 100; ++i ) frame( meter, -1000.0 + 10.0 * i );   // an earlier play
    master.reset( 0.0 );
    lateRenders( meter, 0.0, playback_overlap::kLateStageCalls );   // all of them after Play's stamp of 0
    play( meter, 0.0 );
    for( int i = 0; i < 2000; ++i )
    {
        frame( meter, 10.0 * i );
        frame( master, 10.0 * i );
    }
    lateRenders( meter, 20001.0, playback_overlap::kLateStageCalls );
    OverlapSnapshot s = stop( meter, 20000.0 );
    ASSERT_EQ( 2000u + playback_overlap::kLateStageCalls / 2, s.renderStarts );
    s.renderStarts -= playback_overlap::kLateStageCalls / 2;
    ASSERT_TRUE( existingFieldsEqual( s, master.snapshot( 20000.0 ) ) );
}

TEST(PlaybackPrepOverlapMeter, TheStopReadDoesNotChangeTheLaterReader)
{
    // A stage from 1005 reads its end stamp at 1015 and is paused; Stop reads the row at 1020; the end lands; the later
    // reader (critical_hop_summary) comes at 1030.
    for( Stage stage : { Stage::Render, Stage::Decode, Stage::Recon } )
    {
        OverlapMeter meter;
        MasterMeter master;
        meter.reset( 1000.0 );
        master.reset( 1000.0 );
        play( meter, 1000.0 );
        stageBegin( meter, stage, 1005.0 );
        stageBegin( master, stage, 1005.0 );
        stop( meter, 1020.0 );
        stageEnd( meter, stage, 1015.0 );
        stageEnd( master, stage, 1015.0 );
        const OverlapSnapshot late = meter.snapshot( 1030.0 );
        ASSERT_NEAR( 10.0, stageBusyMs( late, stage ), 1e-9 );
        ASSERT_TRUE( existingFieldsEqual( late, master.snapshot( 1030.0 ) ) );
        ASSERT_FALSE( late.prepMeasured );   // the prep fields belong to the play window
    }
}

TEST(PlaybackPrepOverlapMeter, AStageThatStartsAfterThePlayStampIsInTheRow)
{
    // The meter's reset at 980, the play stamp at 1000, and a stage that starts at 1005 before the window is open.
    for( Stage stage : { Stage::Render, Stage::Decode, Stage::Recon } )
    {
        OverlapMeter meter;
        meter.reset( 980.0 );
        stageBegin( meter, stage, 1005.0 );
        play( meter, 1000.0 );
        stageEnd( meter, stage, 1025.0 );
        const OverlapSnapshot s = stop( meter, 1040.0 );
        ASSERT_EQ( 1u, stage == Stage::Render ? s.renderStarts : s.upstreamStarts );
        ASSERT_NEAR( 20.0, stageBusyMs( s, stage ), 1e-9 );
        ASSERT_NEAR( 40.0, s.windowMs, 1e-9 );
    }
}

TEST(PlaybackPrepOverlapMeter, AStageRunningAtPlayCountsFromPlayOnAndIsNoNewStart)
{
    for( Stage stage : { Stage::Render, Stage::Decode, Stage::Recon } )
    {
        OverlapMeter meter;
        meter.reset( 980.0 );
        stageBegin( meter, stage, 990.0 );
        play( meter, 1000.0 );
        stageEnd( meter, stage, 1007.0 );
        const OverlapSnapshot s = stop( meter, 1040.0 );
        ASSERT_EQ( 0u, stage == Stage::Render ? s.renderStarts : s.upstreamStarts );
        ASSERT_NEAR( 7.0, stageBusyMs( s, stage ), 1e-9 );
        ASSERT_NEAR( 17.0, stageBusyMs( meter.snapshot( 1040.0 ), stage ), 1e-9 );
    }
}

TEST(PlaybackPrepOverlapMeter, AWaitInsideAStagesCallsMakesTheOverlapUnknownNotTooLong)
{
    // The stage works from 1015 and from 1040 to 1045. From 1020 to 1040 it waits inside the engine (the decode worker for
    // the raw-prefetch claim, any stage for an engine lock), and prep builds from 1025 to 1035. No overlap; the meter
    // cannot see the wait, so it must not give a number for the overlap, only the most it can be.
    for( Stage stage : { Stage::Decode, Stage::Recon, Stage::Render } )
    {
        OverlapMeter meter;
        double now = 1000.0;
        play( meter, now );
        now = 1015.0;
        {
            StageWorkSpan span( meter, workStage( stage ), [&now]() { return now; } );
            meter.prepBegin( 1025.0 );
            meter.prepEnd( 1035.0 );
            now = 1045.0;
        }
        const OverlapSnapshot s = stop( meter, 1050.0 );
        const bool render = stage == Stage::Render;
        ASSERT_TRUE( s.prepMeasured );
        ASSERT_NEAR( 10.0, s.prepBusyMs, 1e-9 );
        ASSERT_FALSE( render ? s.prepRenderOverlapExact : s.prepUpstreamOverlapExact );
        ASSERT_NEAR( 10.0, render ? s.prepRenderOverlapMaxMs : s.prepUpstreamOverlapMaxMs, 1e-9 );
        // Nothing was beside the other kind of stage, and that is known.
        ASSERT_TRUE( render ? s.prepUpstreamOverlapExact : s.prepRenderOverlapExact );
    }
}

TEST(PlaybackPrepOverlapMeter, AnEndOfOneUpstreamStageLeavesTheOtherRunning)
{
    for( Stage running : { Stage::Decode, Stage::Recon } )
    {
        OverlapMeter meter;
        play( meter, 0.0 );
        stageBegin( meter, running, 1.0 );
        meter.prepBegin( 3.0 );
        stageEnd( meter, running == Stage::Decode ? Stage::Recon : Stage::Decode, 4.0 );   // never began
        stageEnd( meter, running, 9.0 );
        meter.prepEnd( 10.0 );
        ASSERT_NEAR( 6.0, stop( meter, 12.0 ).prepUpstreamOverlapMaxMs, 1e-9 );
    }
}

// ---- generated: random spans of every stage, delivered in random orders the threads allow -------------------
namespace
{

constexpr double kTickMs = 0.25;   // sums of quarters are exact in a double

struct TickSpan
{
    int begin = 0;
    int end = 0;
};

// One thing a thread does. A stamp is read at `stampTick`; the call lands at `landsAt`, any time up to the same
// thread's next stamp. A span call is announced at stampTick, before the read. For Stop, landsAt is when the row is read:
// not while a call that feeds the totals is between its stamp and the meter, because the GUI takes their lock once first.
struct Call
{
    enum Kind
    {
        Begin,
        End,
        Reset,
        Play,
        Stop,
        Snapshot
    };
    Kind kind = Begin;
    Stage stage = Stage::Render;
    int stampTick = 0;
    int landsAt = 0;
};

class GeneratedCase
{
public:
    struct Counts
    {
        int measured = 0;
        int atTheLimit = 0;       // measured with one log as full as it may be, after an earlier play
        int stampOnItsWay = 0;
        int totalsPast = 0;       // the totals since the reset had passed the snapshot's stamp
        int lateCalls = 0;        // rows read after calls that feed the totals and were stamped after Stop
        int acrossReset = 0;      // plays with a stage running from before the meter's reset
        int held = 0;             // recon starts in a window that the exclusive gate had held
        int plays = 0;
        int logFull = 0;
    };

    explicit GeneratedCase( unsigned seed )
        : m_rng( seed ), m_capacity( seed % 2 ? 512u : 2u + static_cast<unsigned>( below( 24 ) ) ), m_long( seed % 16 < 2 )
    {
    }

    // Empty when everything matched.
    std::string run( Counts *counts )
    {
        const int length = ( m_long ? 2400 : 300 ) + below( 300 );   // the long ones make more calls than the meter keeps
        for( std::vector<TickSpan> &log : m_spans ) log = spans( length );
        // Lines: 0..3 = the four span logs, each written by its own thread; 4 = the calls that feed the totals, which
        // take turns under RenderFrameThread::m_mutex; 5 = the GUI (three times reset, Play, Stop, snapshot).
        std::vector<Call> lines[6];
        for( int log = 0; log < kLogs; ++log ) addCalls( &lines[log], m_spans[log], kLogStage[log] );
        for( int log = kDecode; log < kLogs; ++log ) addCalls( &lines[kTotals], withLockWaits( m_spans[log] ), kLogStage[log] );
        std::stable_sort( lines[kTotals].begin(), lines[kTotals].end(),
                          []( const Call &a, const Call &b ) { return a.stampTick < b.stampTick; } );
        std::vector<int> edges;   // Play and Stop, three times
        for( int i = 0; i < 6; ++i ) edges.push_back( below( length ) );
        std::sort( edges.begin(), edges.end() );
        std::vector<int> gui;     // ...each with the meter's reset a little earlier and the late read a little later
        for( size_t i = 0; i < edges.size(); i += 2 )
        {
            gui.push_back( std::max( gui.empty() ? 0 : gui.back(), edges[i] - below( 12 ) ) );
            gui.push_back( edges[i] );
            gui.push_back( edges[i + 1] );
            const int late = edges[i + 1] + below( 12 );
            gui.push_back( i + 2 < edges.size() ? std::min( late, edges[i + 2] ) : late );
        }
        for( int i = 0; i < 12; ++i )
        {
            Call c;
            const Call::Kind kinds[] = { Call::Reset, Call::Play, Call::Stop, Call::Snapshot };
            c.kind = kinds[i % 4];
            c.stampTick = gui[static_cast<size_t>( i )];
            lines[kGui].push_back( c );
        }
        for( int l = 0; l < 6; ++l )
        {
            std::vector<Call> &line = lines[l];
            for( size_t i = 0; i < line.size(); ++i )
            {
                const int room = i + 1 < line.size() ? line[i + 1].stampTick - line[i].stampTick : 40;
                const bool late = below( 100 ) < ( l == kGui ? 50 : 20 );
                line[i].landsAt = line[i].stampTick + ( late ? below( std::min( room, 40 ) + 1 ) : 0 );
            }
        }

        OverlapMeter meter( m_capacity );
        MasterMeter master;
        std::vector<TotalsCall> made;   // every call that fed the totals so far
        int resetTick = 0;
        uint64_t heldSinceReset = 0;
        size_t next[6] = {};
        bool announced[6] = {};
        int playTick = 0;
        int totalsTick = 0;   // how far the totals since the reset have come
        for( ;; )
        {
            // The earliest thing any thread does next; ties go either way.
            int line = -1;
            int at = 0;
            for( int l = 0; l < 6; ++l )
            {
                if( next[l] >= lines[l].size() ) continue;
                const Call &c = lines[l][next[l]];
                if( l == kGui && announced[kGui] && announced[kTotals] && c.kind == Call::Stop ) continue;
                const int when = announced[l] ? c.landsAt : c.stampTick;
                if( line < 0 || when < at || ( when == at && below( 2 ) ) )
                {
                    line = l;
                    at = when;
                }
            }
            if( line < 0 ) break;
            const Call &c = lines[line][next[line]];
            if( !announced[line] )
            {
                announced[line] = true;
                if( line == kPrep ) meter.announcePrepStamp();
                else if( line < kLogs ) meter.announceWorkStamp( workStage( c.stage ) );
                continue;
            }
            announced[line] = false;
            ++next[line];
            const double ms = c.stampTick * kTickMs;
            if( c.kind == Call::Reset )
            {
                totalsTick = c.stampTick;
                meter.reset( ms );
                master.reset( ms );
                resetTick = c.stampTick;
                heldSinceReset = 0;
            }
            else if( c.kind == Call::Play )
            {
                playTick = c.stampTick;
                play( meter, ms );
            }
            else if( c.kind == Call::Stop )
            {
                const std::string wrong = check( stop( meter, ms ), masterOver( made, playTick, c.stampTick ), playTick,
                                                 c.stampTick, next, announced, counts );
                if( !made.empty() && made.back().call.stampTick > c.stampTick ) ++counts->lateCalls;
                if( runsAcross( made, resetTick, playTick ) ) ++counts->acrossReset;
                if( !wrong.empty() )
                {
                    return wrong + " window=[" + std::to_string( playTick ) + "," + std::to_string( c.stampTick )
                         + ") ticks, slots=" + std::to_string( m_capacity );
                }
            }
            else if( c.kind == Call::Snapshot )
            {
                const OverlapSnapshot s = meter.snapshot( ms );
                OverlapSnapshot wanted = master.snapshot( ms );
                wanted.reconStartsHeldForRender = heldSinceReset;   // the frozen copy has no such call
                if( !existingFieldsEqual( s, wanted ) ) return "the later reader differs from master";
                if( s.prepMeasured ) return "the later reader has prep fields";
                if( totalsTick > c.stampTick ) ++counts->totalsPast;
                totalsTick = std::max( totalsTick, c.stampTick );
            }
            else if( line == kTotals )
            {
                totalsTick = std::max( totalsTick, c.stampTick );
                TotalsCall made1;
                made1.call = c;
                made1.flag = below( 2 ) != 0;
                made1.held = c.kind == Call::Begin && c.stage == Stage::Recon && below( 3 ) == 0;
                made.push_back( made1 );
                if( c.kind == Call::Begin )
                {
                    if( made1.held ) meter.noteReconHeldForRender();
                    if( made1.held ) ++heldSinceReset;
                    totalsBegin( meter, c.stage, ms, made1.flag );
                    totalsBegin( master, c.stage, ms, made1.flag );
                }
                else
                {
                    totalsEnd( meter, c.stage, ms );
                    totalsEnd( master, c.stage, ms );
                }
            }
            else if( line == kPrep )
            {
                if( c.kind == Call::Begin ) meter.prepBegin( ms ); else meter.prepEnd( ms );
            }
            else
            {
                if( c.kind == Call::Begin ) meter.workBegin( workStage( c.stage ), ms );
                else meter.workEnd( workStage( c.stage ), ms );
            }
        }
        return std::string();
    }

private:
    enum Line
    {
        kPrep,
        kDecode,
        kRecon,
        kRender,
        kTotals,
        kGui
    };
    static constexpr int kLogs = 4;
    static constexpr Stage kLogStage[kLogs] = { Stage::Render /* unused: prep */, Stage::Decode, Stage::Recon, Stage::Render };

    int below( int n ) { return n > 0 ? static_cast<int>( m_rng() % static_cast<unsigned>( n ) ) : 0; }

    std::vector<TickSpan> spans( int length )
    {
        std::vector<TickSpan> out;
        for( int t = below( 20 ); t < length; )
        {
            TickSpan s;
            s.begin = t;
            s.end = t + below( 26 );
            out.push_back( s );
            t = s.end + below( 16 );
        }
        return out;
    }

    // What the totals see of the same stage: from before the work to after it, by however long the lock took.
    std::vector<TickSpan> withLockWaits( const std::vector<TickSpan> &work )
    {
        std::vector<TickSpan> out;
        for( size_t i = 0; i < work.size(); ++i )
        {
            TickSpan s;
            s.begin = std::max( out.empty() ? 0 : out.back().end, work[i].begin - below( 5 ) );
            s.end = work[i].end + ( below( 2 ) ? below( 14 ) : 0 );
            if( i + 1 < work.size() ) s.end = std::min( s.end, work[i + 1].begin );
            out.push_back( s );
        }
        return out;
    }

    static void addCalls( std::vector<Call> *line, const std::vector<TickSpan> &spans, Stage stage )
    {
        for( const TickSpan &s : spans )
        {
            Call c;
            c.stage = stage;
            c.kind = Call::Begin;
            c.stampTick = s.begin;
            line->push_back( c );
            c.kind = Call::End;
            c.stampTick = s.end;
            line->push_back( c );
        }
    }

    // How many spans of one log reach into the window, of those delivered so far. calls = begins + ends delivered.
    static int spansInWindow( const std::vector<TickSpan> &spans, size_t calls, int from, int to )
    {
        int n = 0;
        for( size_t i = ( calls + 1 ) / 2; i-- > 0; ++n )
        {
            const bool open = 2 * i + 1 == calls;
            if( ( open ? to : spans[i].end ) <= from ) break;
        }
        return n;
    }

    struct TotalsCall
    {
        Call call;
        bool flag = false;
        bool held = false;
    };

    // What master's meter makes of the calls stamped in the window. It is read at Play and at Stop and never reset in
    // between, so a stage running at Play is known to it; the row must be the difference.
    static OverlapSnapshot masterOver( const std::vector<TotalsCall> &made, int from, int to )
    {
        MasterMeter master;
        master.reset( 0.0 );
        uint64_t held = 0;
        size_t i = 0;
        const auto feed = [&]( const TotalsCall &m )
        {
            const double ms = m.call.stampTick * kTickMs;
            if( m.call.kind == Call::Begin ) totalsBegin( master, m.call.stage, ms, m.flag );
            else totalsEnd( master, m.call.stage, ms );
        };
        for( ; i < made.size() && made[i].call.stampTick < from; ++i ) feed( made[i] );
        const OverlapSnapshot atPlay = master.snapshot( from * kTickMs );
        for( ; i < made.size() && made[i].call.stampTick <= to; ++i )
        {
            feed( made[i] );
            if( made[i].held ) ++held;
        }
        OverlapSnapshot row = difference( master.snapshot( to * kTickMs ), atPlay );
        row.reconStartsHeldForRender = held;
        return row;
    }

    static bool runsAcross( const std::vector<TotalsCall> &made, int resetTick, int playTick )
    {
        int running[3] = {};
        for( const TotalsCall &m : made )
        {
            if( m.call.stampTick >= playTick ) break;
            int &begun = running[static_cast<int>( m.call.stage )];
            if( m.call.kind == Call::End ) begun = 0;
            else if( m.call.stampTick < resetTick ) begun = 1;
        }
        return running[0] + running[1] + running[2] > 0;
    }

    // Quarters of a millisecond: the differences are exact.
    static OverlapSnapshot difference( OverlapSnapshot end, const OverlapSnapshot &start )
    {
        end.upstreamStarts -= start.upstreamStarts;
        end.upstreamStartsOverlapped -= start.upstreamStartsOverlapped;
        end.renderStarts -= start.renderStarts;
        end.renderStartsWithUpstreamInFlight -= start.renderStartsWithUpstreamInFlight;
        end.upstreamBusyMs -= start.upstreamBusyMs;
        end.decodeBusyMs -= start.decodeBusyMs;
        end.reconBusyMs -= start.reconBusyMs;
        end.renderBusyMs -= start.renderBusyMs;
        end.overlapMs -= start.overlapMs;
        end.windowMs -= start.windowMs;
        return end;
    }

    std::string check( const OverlapSnapshot &s, const OverlapSnapshot &master, int from, int to,
                       const size_t *next, const bool *announced, Counts *counts ) const
    {
        ++counts->plays;
        if( s.windowMs != ( to - from ) * kTickMs ) return "window_ms is not from Play to Stop";
        if( !existingFieldsEqual( s, master ) ) return "an existing field differs from master's meter over the window";
        counts->held += static_cast<int>( s.reconStartsHeldForRender );
        bool onItsWay = false;
        bool full = false;
        bool atTheLimit = false;
        for( int log = 0; log < kLogs; ++log )
        {
            const int reaching = spansInWindow( m_spans[log], next[log], from, to );
            onItsWay = onItsWay || announced[log];
            full = full || reaching >= static_cast<int>( m_capacity );
            atTheLimit = atTheLimit || ( reaching == static_cast<int>( m_capacity ) - 1
                                         && ( next[log] + 1 ) / 2 > static_cast<size_t>( reaching ) );
        }
        if( onItsWay ) ++counts->stampOnItsWay;
        if( full ) ++counts->logFull;
        if( s.prepMeasured && onItsWay ) return "measured with a stamp on its way";
        if( s.prepMeasured && full ) return "measured with spans missing";
        if( !s.prepMeasured ) return onItsWay || full ? std::string() : "not measured with a complete history";
        ++counts->measured;
        if( atTheLimit ) ++counts->atTheLimit;
        return compare( s, from, to );
    }

    static bool busyAt( const std::vector<TickSpan> &spans, int tick )
    {
        for( const TickSpan &s : spans ) if( s.begin <= tick && tick < s.end ) return true;
        return false;
    }

    // The plain interval calculation: look at every tick of the window.
    std::string compare( const OverlapSnapshot &s, int from, int to ) const
    {
        int busy = 0;
        int upstream = 0;
        int render = 0;
        for( int tick = from; tick < to; ++tick )
        {
            if( !busyAt( m_spans[kPrep], tick ) ) continue;
            ++busy;
            if( busyAt( m_spans[kDecode], tick ) || busyAt( m_spans[kRecon], tick ) ) ++upstream;
            if( busyAt( m_spans[kRender], tick ) ) ++render;
        }
        if( s.prepBusyMs == busy * kTickMs && s.prepUpstreamOverlapMaxMs == upstream * kTickMs
         && s.prepRenderOverlapMaxMs == render * kTickMs && s.prepUpstreamOverlapExact == ( upstream == 0 )
         && s.prepRenderOverlapExact == ( render == 0 ) )
        {
            return std::string();
        }
        return "prep " + std::to_string( s.prepBusyMs ) + "/" + std::to_string( s.prepUpstreamOverlapMaxMs ) + "/"
             + std::to_string( s.prepRenderOverlapMaxMs ) + " expected " + std::to_string( busy * kTickMs ) + "/"
             + std::to_string( upstream * kTickMs ) + "/" + std::to_string( render * kTickMs );
    }

    std::mt19937 m_rng;
    unsigned m_capacity;
    bool m_long;
    std::vector<TickSpan> m_spans[kLogs];
};

} // namespace

TEST(PlaybackPrepOverlapMeter, RandomSpansInRandomDeliveryOrdersMatchAPlainIntervalCount)
{
    constexpr unsigned kFirstSeed = 1;
    constexpr unsigned kLastSeed = 4000;
    GeneratedCase::Counts counts;
    int failedSeeds = 0;
    std::string firstFailure;
    for( unsigned seed = kFirstSeed; seed <= kLastSeed; ++seed )
    {
        const std::string wrong = GeneratedCase( seed ).run( &counts );
        if( wrong.empty() ) continue;
        ++failedSeeds;
        if( firstFailure.empty() ) firstFailure = "seed " + std::to_string( seed ) + ": " + wrong;
    }
    std::cout << "[INFO] prep overlap seeds=" << kFirstSeed << ".." << kLastSeed << " failed_seeds=" << failedSeeds
              << " plays=" << counts.plays << " measured=" << counts.measured << " at_the_limit_after_an_earlier_play=" << counts.atTheLimit
              << " stamp_on_its_way=" << counts.stampOnItsWay << " totals_past_the_stamp=" << counts.totalsPast
              << " log_full=" << counts.logFull << " late_calls=" << counts.lateCalls << " across_reset=" << counts.acrossReset
              << " held=" << counts.held << "\n";
    ASSERT_EQ( std::string(), firstFailure );
    ASSERT_TRUE( counts.measured > 1000 );
    ASSERT_TRUE( counts.atTheLimit > 50 );
    ASSERT_TRUE( counts.stampOnItsWay > 100 );
    ASSERT_TRUE( counts.totalsPast > 100 );
    ASSERT_TRUE( counts.logFull > 100 );
    ASSERT_TRUE( counts.lateCalls > 100 );
    ASSERT_TRUE( counts.acrossReset > 100 );
    ASSERT_TRUE( counts.held > 100 );
}

TEST(PlaybackPrepOverlapMeter, LiveThreadsNeverGiveAWrongPrepNumber)
{
    // Real threads on one shared counter as the clock: prep, decode, recon and render, with the pipeline's lock around
    // the calls that feed the totals. Every window the meter calls measured must be exact, and the ring is small enough
    // for the writers to lap the reader.
    OverlapMeter meter( 64 );
    std::atomic<int> clock{ 0 };
    std::atomic<bool> stop{ false };
    std::mutex pipelineMutex;
    const auto stamp = [&clock]() { return clock.fetch_add( 1 ) + 1; };
    const auto pause = []( int n ) { for( volatile int i = 0; i < n; i = i + 1 ) {} };
    std::vector<TickSpan> prep;
    std::vector<TickSpan> work[3];
    std::thread prepThread( [&]()
    {
        while( !stop.load() )
        {
            TickSpan s;
            meter.announcePrepStamp();
            s.begin = stamp();
            meter.prepBegin( s.begin );
            pause( 300 );
            meter.announcePrepStamp();
            s.end = stamp();
            meter.prepEnd( s.end );
            prep.push_back( s );
            pause( 200 );
        }
    } );
    std::vector<std::thread> stageThreads;
    for( Stage stage : { Stage::Decode, Stage::Recon, Stage::Render } )
    {
        stageThreads.emplace_back( [&, stage]()
        {
            while( !stop.load() )
            {
                {
                    std::lock_guard<std::mutex> lock( pipelineMutex );
                    totalsBegin( meter, stage, stamp() );
                }
                TickSpan s;
                int last = 0;
                {
                    StageWorkSpan span( meter, workStage( stage ), [&]() { last = stamp(); return static_cast<double>( last ); } );
                    s.begin = last;
                    pause( 400 );
                    span.end();
                    s.end = last;
                }
                work[static_cast<int>( stage )].push_back( s );
                {
                    std::lock_guard<std::mutex> lock( pipelineMutex );
                    pause( 50 );
                    totalsEnd( meter, stage, stamp() );
                }
                pause( 600 );
            }
        } );
    }
    struct Sample
    {
        int from = 0;
        int to = 0;
        OverlapSnapshot s;
    };
    std::vector<Sample> samples;
    int unavailable = 0;
    meter.reset( stamp() );
    for( int i = 0; i < 200000 && samples.size() < 3000; ++i )
    {
        Sample sample;
        sample.from = stamp();
        play( meter, sample.from );
        pause( ( i % 40 ) * 500 );
        sample.to = stamp();
        {
            std::lock_guard<std::mutex> lock( pipelineMutex );   // as RenderFrameThread::pipelineOverlapPlayWindow() does
        }
        sample.s = meter.playWindow( sample.to );
        if( sample.s.prepMeasured ) samples.push_back( sample ); else ++unavailable;
    }
    stop.store( true );
    prepThread.join();
    for( std::thread &t : stageThreads ) t.join();

    // Decode or recon, as one list of separate spans.
    std::vector<TickSpan> both = work[0];
    both.insert( both.end(), work[1].begin(), work[1].end() );
    std::sort( both.begin(), both.end(), []( const TickSpan &a, const TickSpan &b ) { return a.begin < b.begin; } );
    std::vector<TickSpan> upstream;
    for( const TickSpan &s : both )
    {
        if( upstream.empty() || s.begin > upstream.back().end ) upstream.push_back( s );
        else upstream.back().end = std::max( upstream.back().end, s.end );
    }
    const std::vector<TickSpan> &render = work[2];

    // The clock counts whole steps, so shared time is a sum of whole numbers.
    const auto shared = []( const std::vector<TickSpan> &a, const std::vector<TickSpan> *b, int from, int to )
    {
        const auto firstEndingAfter = []( const std::vector<TickSpan> &v, int t )
        {
            return std::upper_bound( v.begin(), v.end(), t, []( int value, const TickSpan &s ) { return value < s.end; } );
        };
        long sum = 0;
        for( auto x = firstEndingAfter( a, from ); x != a.end() && x->begin < to; ++x )
        {
            const int lo = std::max( x->begin, from );
            const int hi = std::min( x->end, to );
            if( !b )
            {
                sum += hi - lo;
                continue;
            }
            for( auto y = firstEndingAfter( *b, lo ); y != b->end() && y->begin < hi; ++y )
            {
                sum += std::min( hi, y->end ) - std::max( lo, y->begin );
            }
        }
        return static_cast<double>( sum );
    };
    int wrong = 0;
    for( const Sample &sample : samples )
    {
        if( sample.s.windowMs != sample.to - sample.from
         || sample.s.prepBusyMs != shared( prep, nullptr, sample.from, sample.to )
         || sample.s.prepUpstreamOverlapMaxMs != shared( prep, &upstream, sample.from, sample.to )
         || sample.s.prepRenderOverlapMaxMs != shared( prep, &render, sample.from, sample.to ) )
        {
            ++wrong;
        }
    }
    std::cout << "[INFO] live threads: measured=" << samples.size() << " unavailable=" << unavailable
              << " wrong=" << wrong << " builds=" << prep.size() << "\n";
    ASSERT_EQ( 0, wrong );
    ASSERT_TRUE( !samples.empty() );
}

#ifdef _WIN32
TEST(PlaybackPrepOverlapMeter, APrepThreadStoppedMidRecordingHoldsUpNeitherRenderNorTheSnapshot)
{
    // Stop the prep thread at arbitrary instructions inside its recording calls, as the scheduler can, and check that a
    // render end, a snapshot and a Stop still come back. The 20 s is only how long a hang is waited for; a pass never waits it.
    OverlapMeter meter;
    meter.reset( 0.0 );
    play( meter, 0.0 );
    std::atomic<bool> quit{ false };
    std::atomic<int> builds{ 0 };
    std::atomic<unsigned long> threadId{ 0 };
    std::thread prepThread( [&]()
    {
        threadId.store( GetCurrentThreadId() );
        for( double t = 1.0; !quit.load(); t += 2.0 )
        {
            meter.announcePrepStamp();
            meter.prepBegin( t );
            meter.announcePrepStamp();
            meter.prepEnd( t + 1.0 );
            builds.fetch_add( 1 );
        }
    } );
    while( builds.load() < 1000 ) std::this_thread::yield();   // past every start-up lock of the runtime
    const HANDLE handle = OpenThread( THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT, FALSE, threadId.load() );
    int held = 0;
    int stopped = 0;
    for( int round = 0; handle && round < 300 && held == 0; ++round )
    {
        std::promise<void> go;
        std::future<void> goSeen = go.get_future();
        std::future<void> done = std::async( std::launch::async, [&]()
        {
            goSeen.wait();
            meter.renderBegin( round, false );
            meter.renderEnd( round + 0.5 );
            meter.snapshot( round + 0.75 );
            stop( meter, round + 0.75 );
        } );
        if( SuspendThread( handle ) != static_cast<DWORD>( -1 ) )
        {
            CONTEXT context = {};
            context.ContextFlags = CONTEXT_CONTROL;
            if( GetThreadContext( handle, &context ) ) ++stopped;   // returns only once the thread has really stopped
            go.set_value();
            if( done.wait_for( std::chrono::seconds( 20 ) ) != std::future_status::ready ) ++held;
            ResumeThread( handle );
        }
        else
        {
            go.set_value();
        }
        done.wait();
        std::this_thread::yield();
    }
    quit.store( true );
    prepThread.join();
    if( handle ) CloseHandle( handle );
    std::cout << "[INFO] prep thread stopped " << stopped << " times, held up the caller " << held << " times\n";
    ASSERT_EQ( 0, held );
    ASSERT_EQ( 300, stopped );
}
#endif

TEST(PlaybackDecodeRenderOverlapPipeline, OneFrameInFlightReproducesTheSerialBaseline)
{
    // depth 0 is master before this card (and the env kill switch): ~47 ms a frame, ~21 fps, no overlap.
    const PipelineRun r = simulatePipeline( 0, Gate::ExceptLookahead, 30.0, 11.0, 6.0 );
    ASSERT_TRUE( r.inOrder );
    ASSERT_TRUE( r.maxInFlight <= 1 );
    ASSERT_TRUE( r.presentedFpsAfterFirst() > 19.0 );
    ASSERT_TRUE( r.presentedFpsAfterFirst() < 21.5 );
    ASSERT_NEAR( r.overlap.overlapFractionOfRender(), 0.0, 1e-9 );
}

TEST(PlaybackDecodeRenderOverlapPipeline, TheOldIsIdleGateHoldsTheTimerBehindTheLookahead)
{
    // The lookahead alone (env knob, old gate) never reaches native: the timer waits for the speculative frames.
    const PipelineRun r = simulatePipeline( 2, Gate::IsIdle, 30.0, 11.0, 6.0 );
    ASSERT_TRUE( r.inOrder );
    ASSERT_TRUE( r.presentedFpsAfterFirst() < 23.0 );
}

TEST(PlaybackDecodeRenderOverlapPipeline, TwoFramesInFlightReachNativeInOrderWithOverlap)
{
    const PipelineRun r = simulatePipeline( effectiveLookaheadFrames( -1, true ), Gate::ExceptLookahead,
                                            30.0, 11.0, 6.0 );
    ASSERT_TRUE( r.inOrder );                              // exact frame order: no skip, no repeat
    ASSERT_TRUE( r.maxInFlight >= 2 );
    ASSERT_TRUE( r.presentedFpsAfterFirst() > 23.8 );         // native 23.976...
    ASSERT_TRUE( r.presentedFpsAfterFirst() <= kNativeFps + 0.05 ); // ...and never faster (#261)
    // At native pace the stages have slack, so they idle between frames and the render-time overlap is small; what
    // two frames in flight buy here is that each frame's upstream started a frame early (engagement), not overlap.
    ASSERT_TRUE( r.overlap.overlapFractionOfRender() > 0.01 );
    ASSERT_TRUE( r.overlap.upstreamEngagement() > 0.9 );
}

TEST(PlaybackDecodeRenderOverlapPipeline, ASlowUpstreamIsBoundByItsOwnStageNotTheSum)
{
    // Upstream 45 ms is slower than native (41.7 ms). In series a frame costs 45 + 11 + 6 = 62 ms (~16 fps); with two
    // frames in flight the period approaches the slowest stage (~22 fps).
    const PipelineRun serial = simulatePipeline( 0, Gate::ExceptLookahead, 45.0, 11.0, 6.0 );
    const PipelineRun overlapped = simulatePipeline( 2, Gate::ExceptLookahead, 45.0, 11.0, 6.0 );
    ASSERT_TRUE( overlapped.inOrder );
    ASSERT_TRUE( serial.presentedFpsAfterFirst() < 16.5 );
    ASSERT_TRUE( overlapped.presentedFpsAfterFirst() > 20.5 );
    // Here the upstream is the bottleneck, so every render runs under the next frame's decode + dual-ISO.
    ASSERT_TRUE( overlapped.overlap.overlapFractionOfRender() > 0.9 );
    ASSERT_NEAR( serial.overlap.overlapFractionOfRender(), 0.0, 1e-9 );
}

TEST(PlaybackDecodeRenderOverlapPipeline, TheExclusiveReconStartRemovesContentionAndKeepsNativeInOrder)
{
    // Two OpenMP teams at once each run at 1/1.6 speed. The exclusive start never runs them together, so the stages
    // keep their own costs, frames stay in order and the timeline holds native; without it the render runs contended.
    const PipelineRun freeOverlap = simulatePipeline( 2, Gate::ExceptLookahead, 30.0, 11.0, 6.0, 1.6, false );
    const PipelineRun exclusive = simulatePipeline( 2, Gate::ExceptLookahead, 30.0, 11.0, 6.0, 1.6, true );
    ASSERT_TRUE( exclusive.inOrder );
    ASSERT_TRUE( exclusive.maxInFlight >= 2 );
    ASSERT_NEAR( exclusive.overlap.overlapFractionOfRender(), 0.0, 1e-9 );
    ASSERT_TRUE( freeOverlap.overlap.overlapFractionOfRender() > 0.1 );
    ASSERT_TRUE( exclusive.overlap.renderBusyMs < freeOverlap.overlap.renderBusyMs );
    ASSERT_TRUE( exclusive.presentedFpsAfterFirst() > 23.8 );
    ASSERT_TRUE( exclusive.presentedFpsAfterFirst() <= kNativeFps + 0.05 );
}
// ---- wiring: MainWindow.cpp needs a full GUI build, so its source is read as text --------------------------
namespace
{
QString readRepoText( const char *relative )
{
    QFile file( repo_file_path( QString::fromLatin1( relative ) ) );
    if( !file.open( QIODevice::ReadOnly | QIODevice::Text ) ) return QString();
    return QTextStream( &file ).readAll();
}
} // namespace

TEST(PlaybackDecodeRenderOverlapWiring, ThePresentPathsRecomputeStillDrawingWithTheLookaheadAwareGate)
{
    const QString mw = readRepoText( "platform/qt/MainWindow.cpp" );
    ASSERT_FALSE( mw.isEmpty() );
    // The playback advance asks the lookahead-aware idle check, never plain isIdle(), after a present.
    ASSERT_TRUE( mw.contains( QStringLiteral("isIdleExceptPlaybackLookahead(") ) );
    ASSERT_TRUE( mw.count( QStringLiteral("renderThreadBusyForPlaybackAdvance( currentPlaybackAdvanceTarget() )") ) >= 10 );
    const int drawReady = mw.indexOf( QStringLiteral("void MainWindow::drawFrameReady()") );
    ASSERT_TRUE( drawReady > 0 );
    const int drawReadyEnd = mw.indexOf( QStringLiteral("\nvoid MainWindow::"), drawReady + 10 );
    const QString drawReadyBody = mw.mid( drawReady, drawReadyEnd - drawReady );
    ASSERT_FALSE( drawReadyBody.contains( QStringLiteral("m_frameStillDrawing = !m_pRenderThread->isIdle();") ) );
    ASSERT_FALSE( drawReadyBody.contains( QStringLiteral("m_frameStillDrawing = m_pRenderThread && !m_pRenderThread->isIdle();") ) );
    // The depth comes from the policy (texture-route default, env override), and the counter is printed.
    ASSERT_TRUE( mw.contains( QStringLiteral("playback_overlap::effectiveLookaheadFrames(") ) );
    ASSERT_TRUE( mw.contains( QStringLiteral("playback_smoke.overlap_summary") ) );
    ASSERT_FALSE( mw.contains( QStringLiteral("mlvappPlaybackRenderLookaheadFrames()") ) );
}

TEST(PlaybackDecodeRenderOverlapWiring, TheRenderThreadReportsEveryStageToTheMeter)
{
    const QString rft = readRepoText( "platform/qt/RenderFrameThread.cpp" );
    ASSERT_FALSE( rft.isEmpty() );
    ASSERT_EQ( rft.count( QStringLiteral("m_overlapMeter.upstreamBegin(") ), 2 ); // decode and recon takes
    ASSERT_EQ( rft.count( QStringLiteral("m_overlapMeter.upstreamEnd(") ), 2 );   // decode and recon done
    ASSERT_EQ( rft.count( QStringLiteral("m_overlapMeter.renderBegin(") ), 1 );
    ASSERT_EQ( rft.count( QStringLiteral("m_overlapMeter.renderEnd(") ), 1 );
    ASSERT_EQ( rft.count( QStringLiteral("playback_overlap::UpstreamStage::Decode") ), 2 );
    ASSERT_EQ( rft.count( QStringLiteral("playback_overlap::UpstreamStage::Recon") ), 2 );
    ASSERT_TRUE( rft.contains( QStringLiteral("playback_overlap::reconMayStart(") ) );
    ASSERT_TRUE( rft.contains( QStringLiteral("m_reconWaitCondition.wakeAll();\n        m_mutex.unlock();\n        emit frameReady();") ) );
    ASSERT_TRUE( rft.contains( QStringLiteral("playback_overlap::blocksPlaybackAdvance(") ) );
}

TEST(PlaybackPrepOverlapWiring, OnlyTheWorkerBuildIsTimedAndThePrepFieldsEndTheSummary)
{
    const QString mw = readRepoText( "platform/qt/MainWindow.cpp" );
    ASSERT_FALSE( mw.isEmpty() );
    // Once each in the whole file, tight around the worker's build: the inline GUI-thread build stays untimed.
    ASSERT_EQ( mw.count( QStringLiteral("notePlaybackPrepBegin()") ), 1 );
    ASSERT_EQ( mw.count( QStringLiteral("notePlaybackPrepEnd()") ), 1 );
    ASSERT_TRUE( mw.contains( QStringLiteral(
        "        if( m_pRenderThread ) m_pRenderThread->notePlaybackPrepBegin();   // overlap_summary prep_* fields\n"
        "        PlaybackPrepResult result = buildPlaybackPrepResult( task, &threadState );\n"
        "        if( m_pRenderThread ) m_pRenderThread->notePlaybackPrepEnd();\n") ) );
    // "unavailable", never a number, for a field the meter does not know.
    ASSERT_TRUE( mw.contains( QStringLiteral(
        "            return known ? QString::number( ms, 'f', 3 ) : QStringLiteral( \"unavailable\" );\n") ) );
    ASSERT_TRUE( mw.contains( QStringLiteral(
        "\" prep_busy_ms=%1 prep_upstream_overlap_ms=%2 prep_render_overlap_ms=%3 \"\n"
        "                            \"prep_upstream_overlap_max_ms=%4 prep_render_overlap_max_ms=%5\" )\n"
        "                .arg( knownMs( overlap.prepMeasured, overlap.prepBusyMs ),\n"
        "                      knownMs( overlap.prepUpstreamOverlapExact, overlap.prepUpstreamOverlapMaxMs ),\n"
        "                      knownMs( overlap.prepRenderOverlapExact, overlap.prepRenderOverlapMaxMs ),\n"
        "                      atMostMs( overlap.prepMeasured, overlap.prepUpstreamOverlapMaxMs ),\n"
        "                      atMostMs( overlap.prepMeasured, overlap.prepRenderOverlapMaxMs ) );") ) );
    // A limit is rounded up: 0.0004 ms of shared time must not print as 0.000.
    ASSERT_TRUE( mw.contains( QStringLiteral( "{ return knownMs( known, std::ceil( ms * 1000.0 ) / 1000.0 ); };\n") ) );
    ASSERT_TRUE( mw.contains( QStringLiteral("            + rawPrefetchFields + prepOverlapFields;\n") ) );
}

namespace
{
// From the signature to the first closing brace in column 0.
QString functionBody( const QString &source, const char *signature )
{
    const int from = source.indexOf( QLatin1String( signature ) );
    if( from < 0 ) return QString();
    return source.mid( from, source.indexOf( QStringLiteral("\n}\n"), from ) - from );
}
} // namespace

TEST(PlaybackPrepOverlapWiring, ThePrepWindowIsThePlayWindow)
{
    // Which stamps the app gives the meter is read from its source, and the meter is then run with them. The play is
    // measured from 1000 to 21000. The GUI is at the top of the begin at 980, and at the overlap_summary line at 21030.
    const QString mw = readRepoText( "platform/qt/MainWindow.cpp" );
    const QString rft = readRepoText( "platform/qt/RenderFrameThread.cpp" );
    const QString rfh = readRepoText( "platform/qt/RenderFrameThread.h" );
    const QString begin = functionBody( mw, "void MainWindow::beginPlaybackSmokeTelemetry( void )" );
    const QString finish = functionBody( mw, "void MainWindow::finishPlaybackSmokeTelemetry( const char *reason )" );
    ASSERT_FALSE( begin.isEmpty() || finish.isEmpty() || rft.isEmpty() || rfh.isEmpty() );
    // Each stamp is read where master reads it, and the meter hears of it afterwards.
    const bool startIsShared = begin.contains( QStringLiteral(
        "    m_playbackSmokeStartTime = mlv_stage_timing_now();\n"
        "    // CPU-AMAZE-FULL-RES-OVERLAP-1: overlap_summary's window opens at that stamp, the one elapsed_ms starts at\n"
        "    if( m_pRenderThread ) m_pRenderThread->openPipelineOverlapPlayWindow( m_playbackSmokeStartTime );\n") );
    const bool endIsShared = finish.contains( QStringLiteral(
        "        if( m_pRenderThread ) overlap = m_pRenderThread->pipelineOverlapPlayWindow( m_playbackSmokeStartTime, now );\n") );
    // Nothing at all comes before the stop stamp: a wait there would make the play look longer.
    ASSERT_TRUE( finish.contains( QStringLiteral(
        "\n{\n    if( !m_playbackSmokeActive ) return;\n\n    const double now = mlv_stage_timing_now();\n") ) );
    ASSERT_EQ( begin.count( QStringLiteral("OverlapPlayWindow(") ), 1 );
    const double playMs = startIsShared ? 1000.0 : 980.0;
    const double stopMs = endIsShared ? 21000.0 : 21030.0;

    OverlapMeter atStop;    // a build runs across the measured end
    play( atStop, playMs );
    atStop.prepBegin( 20995.0 );
    atStop.prepEnd( 21020.0 );
    ASSERT_NEAR( 5.0, stop( atStop, stopMs ).prepBusyMs, 1e-9 );
    OverlapMeter atPlay;    // and one across the measured start
    atPlay.prepBegin( 990.0 );
    play( atPlay, playMs );
    atPlay.prepEnd( 1005.0 );
    const OverlapSnapshot s = stop( atPlay, stopMs );
    ASSERT_NEAR( 5.0, s.prepBusyMs, 1e-9 );
    ASSERT_NEAR( 21000.0 - 1000.0, s.windowMs, 1e-9 );   // elapsed_ms

    // The stamps reach the meter as they are, and window_ms is worked out as elapsed_ms is.
    ASSERT_TRUE( rfh.contains( QStringLiteral("{ m_overlapMeter.openPlayWindow( startStageTime * 1000.0 ); }\n") ) );
    ASSERT_TRUE( rft.contains( QStringLiteral("m_overlapMeter.playWindow( endStageTime * 1000.0 );\n") ) );
    ASSERT_TRUE( rft.contains( QStringLiteral("    s.windowMs = ( endStageTime - startStageTime ) * 1000.0;") ) );
    ASSERT_TRUE( finish.contains( QStringLiteral("const double elapsedMs = ( now - m_playbackSmokeStartTime ) * 1000.0;") ) );
    ASSERT_TRUE( finish.contains( QStringLiteral(".arg( overlap.windowMs, 0, 'f', 3 )") ) );
    ASSERT_EQ( mw.count( QStringLiteral("m_playbackSmokeStartTime = ") ), 1 );
    ASSERT_EQ( mw.count( QStringLiteral("openPipelineOverlapPlayWindow(") ), 1 );
    ASSERT_EQ( mw.count( QStringLiteral("pipelineOverlapPlayWindow(") ), 1 );

    // The meter's own reset and late read stay where master has them, each with its own clock read, and the later reader
    // takes its copy before the row turns to the play window.
    ASSERT_EQ( mw.count( QStringLiteral("resetPipelineOverlapMeter()") ), 1 );
    ASSERT_TRUE( begin.contains( QStringLiteral(
        "    if( m_pRenderThread ) m_pRenderThread->resetPipelineOverlapMeter();\n    m_playbackSmokeActive = true;\n") ) );
    ASSERT_TRUE( rft.contains( QStringLiteral("    m_overlapMeter.reset( mlv_stage_timing_now() * 1000.0 );\n") ) );
    ASSERT_TRUE( rft.contains( QStringLiteral("    return m_overlapMeter.snapshot( mlv_stage_timing_now() * 1000.0 );\n") ) );
    ASSERT_TRUE( finish.indexOf( QStringLiteral("        hopOverlap = overlap;\n") ) > 0 );
    ASSERT_TRUE( finish.indexOf( QStringLiteral("        hopOverlap = overlap;\n") )
                 < finish.indexOf( QStringLiteral("pipelineOverlapPlayWindow(") ) );
    // So do the raw prefetch counters: the play window's read may wait for a lock, and they must not wait with it.
    ASSERT_TRUE( finish.indexOf( QStringLiteral("getMlvRawUint16PrefetchStats( m_pMlvObject, &raw );\n") ) > 0 );
    ASSERT_TRUE( finish.indexOf( QStringLiteral("getMlvRawUint16PrefetchStats( m_pMlvObject, &raw );\n") )
                 < finish.indexOf( QStringLiteral("pipelineOverlapPlayWindow(") ) );
}

TEST(PlaybackPrepOverlapWiring, TheRowIsReadAfterEveryEarlierStampLandedAndWithoutAllocating)
{
    // The GUI passes through m_mutex once, and every stage reads its stamp and reports it inside one hold of m_mutex.
    const QString rft = readRepoText( "platform/qt/RenderFrameThread.cpp" );
    const QString read = functionBody( rft, "playback_overlap::OverlapSnapshot RenderFrameThread::pipelineOverlapPlayWindow(" );
    const int pass = read.indexOf( QStringLiteral("        QMutexLocker locker( &m_mutex );\n    }\n") );
    ASSERT_TRUE( pass > 0 );
    ASSERT_TRUE( pass < read.indexOf( QStringLiteral("m_overlapMeter.playWindow(") ) );
    for( const char *taker : { "bool RenderFrameThread::takeDecodeRequestForWorker(", "bool RenderFrameThread::takeReconRequestForWorker(" } )
    {
        const QString body = functionBody( rft, taker );
        const int locked = body.indexOf( QStringLiteral("    QMutexLocker locker( &m_mutex );\n") );
        ASSERT_TRUE( locked > 0 );
        ASSERT_TRUE( locked < body.indexOf( QStringLiteral("m_overlapMeter.upstreamBegin( mlv_stage_timing_now()") ) );
        ASSERT_FALSE( body.contains( QStringLiteral("locker.unlock()") ) );
    }
    ASSERT_EQ( rft.count( QStringLiteral(
        "    QMutexLocker locker( &m_mutex );\n    m_overlapMeter.upstreamEnd( mlv_stage_timing_now()") ), 2 );
    ASSERT_TRUE( rft.contains( QStringLiteral(
        "                                    upstreamWorkInFlightLocked( slotIndex ) );\n\n        m_mutex.unlock();\n") ) );
    ASSERT_TRUE( rft.contains( QStringLiteral(
        "        m_mutex.lock();\n        m_overlapMeter.renderEnd( mlv_stage_timing_now()") ) );
    // An allocation that failed at Stop would end the play without its summary lines. The logs are made once, up front.
    const QString meter = readRepoText( "platform/qt/PlaybackDecodeRenderOverlap.h" );
    ASSERT_FALSE( meter.contains( QStringLiteral("std::vector") ) );
    ASSERT_EQ( meter.count( QStringLiteral("new ") ) - meter.count( QStringLiteral("no new ") ), 1 );
}

TEST(PlaybackPrepOverlapWiring, NoStageSpanHoldsAWaitForTheRenderThreadsLock)
{
    const QString rft = readRepoText( "platform/qt/RenderFrameThread.cpp" );
    const QString lock = QStringLiteral("m_mutex");
    ASSERT_EQ( rft.count( QStringLiteral("playback_overlap::StageWorkSpan overlapWork(") ), 4 );

    const QString decode = functionBody( rft, "void RenderFrameThread::decodeFrameForWorker(" );
    ASSERT_TRUE( decode.contains( QStringLiteral("overlapWork( m_overlapMeter, playback_overlap::WorkStage::Decode, &overlapClockMs );") ) );
    ASSERT_TRUE( decode.contains( QStringLiteral("    overlapWork.end();\n    const double decodeEndStageTime =") ) );
    ASSERT_FALSE( decode.contains( lock ) );

    const QString recon = functionBody( rft, "void RenderFrameThread::reconFrameForWorker(" );
    const int reconFrom = recon.indexOf( QStringLiteral("overlapWork( m_overlapMeter, playback_overlap::WorkStage::Recon, &overlapClockMs );") );
    ASSERT_TRUE( reconFrom > recon.indexOf( QStringLiteral("drainPendingRetainedBayerReleasesLocked( locker );") ) );
    QString reconWork = recon.mid( reconFrom );
    const QString outside = QStringLiteral(
        "                        overlapWork.end();\n"
        "                        {\n"
        "                            QMutexLocker locker( &m_mutex );\n"
        "                            enqueueSlotRetainedBayerReleaseLocked( slot );\n"
        "                        }\n"
        "                        overlapWork.begin();\n" );
    ASSERT_EQ( reconWork.count( outside ), 1 );
    reconWork.remove( outside );
    ASSERT_FALSE( reconWork.contains( lock ) );
    ASSERT_EQ( reconWork.count( QStringLiteral("overlapWork.end();") ), 1 );

    const QString warm = functionBody( rft, "void RenderFrameThread::warmReconForWorker(" );
    ASSERT_TRUE( warm.contains( QStringLiteral("overlapWork( m_overlapMeter, playback_overlap::WorkStage::Recon, &overlapClockMs );") ) );
    ASSERT_TRUE( warm.contains( QStringLiteral("    overlapWork.end();\n    {\n        QMutexLocker locker( &m_mutex );\n") ) );
    ASSERT_EQ( warm.count( QStringLiteral("QMutexLocker") ), 1 );

    const QString render = functionBody( rft, "void RenderFrameThread::renderDecodedSlot(" );
    ASSERT_TRUE( render.contains( QStringLiteral(
        "overlapWork( m_overlapMeter, playback_overlap::WorkStage::Render, &overlapClockMs );\n    drawFrame( slotIndex,") ) );
    ASSERT_TRUE( render.contains( QStringLiteral("               consumeReconnedRaw );\n    overlapWork.end();\n") ) );
    ASSERT_FALSE( render.contains( lock ) );
    ASSERT_FALSE( functionBody( rft, "void RenderFrameThread::drawFrame(" ).contains( lock ) );

    // The totals keep master's stamps: read inside the lock, as an argument of the call.
    ASSERT_EQ( rft.count( QStringLiteral("m_overlapMeter.upstreamBegin( mlv_stage_timing_now() * 1000.0,") ), 2 );
    ASSERT_EQ( rft.count( QStringLiteral("m_overlapMeter.upstreamEnd( mlv_stage_timing_now() * 1000.0,") ), 2 );
    ASSERT_EQ( rft.count( QStringLiteral("m_overlapMeter.renderBegin( mlv_stage_timing_now() * 1000.0,") ), 1 );
    ASSERT_EQ( rft.count( QStringLiteral("m_overlapMeter.renderEnd( mlv_stage_timing_now() * 1000.0 );") ), 1 );
}

TEST(PlaybackPrepOverlapWiring, EveryLiveSpanStampIsAnnouncedAndTakesNoLock)
{
    const QString rfh = readRepoText( "platform/qt/RenderFrameThread.h" );
    ASSERT_TRUE( rfh.contains( QStringLiteral(
        "        m_overlapMeter.announcePrepStamp();\n"
        "        m_overlapMeter.prepBegin( overlapClockMs() );\n") ) );
    ASSERT_TRUE( rfh.contains( QStringLiteral(
        "        m_overlapMeter.announcePrepStamp();\n"
        "        m_overlapMeter.prepEnd( overlapClockMs() );\n") ) );
    ASSERT_TRUE( rfh.contains( QStringLiteral(
        "    static double overlapClockMs( void ) { return mlv_stage_timing_now() * 1000.0; }\n") ) );
    const QString meter = readRepoText( "platform/qt/PlaybackDecodeRenderOverlap.h" );
    ASSERT_TRUE( meter.contains( QStringLiteral(
        "        m_meter.announceWorkStamp( m_stage );\n"
        "        m_meter.workBegin( m_stage, m_clock() );\n") ) );
    ASSERT_TRUE( meter.contains( QStringLiteral(
        "        m_meter.announceWorkStamp( m_stage );\n"
        "        m_meter.workEnd( m_stage, m_clock() );\n") ) );
    // Nothing the prep thread or a stage's own span runs in the meter mentions a mutex or an allocation.
    const auto part = [&meter]( const char *from, const char *to )
    {
        const int a = meter.indexOf( QLatin1String( from ) );
        const int b = meter.indexOf( QLatin1String( to ), a );
        return a > 0 && b > a ? meter.mid( a, b - a ) : QString();
    };
    const QString parts[] = {
        part( "    void announcePrepStamp()", "    /*! Everything since reset()" ),
        part( "    void begin( double ms )", "    /*! The recorded spans that reach into a window" ),
        part( "    struct WorkLog", "    /* Without the lock, so a long window's arithmetic" ),
        part( "class StageWorkSpan", "} // namespace playback_overlap" ),
    };
    for( const QString &code : parts )
    {
        ASSERT_FALSE( code.isEmpty() );
        ASSERT_FALSE( code.contains( QStringLiteral("mutex") ) );
        ASSERT_FALSE( code.contains( QStringLiteral("lock_guard") ) );
        ASSERT_FALSE( code.contains( QStringLiteral("new ") ) );
    }
}
