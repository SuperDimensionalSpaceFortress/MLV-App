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
using playback_overlap::UpstreamStage;
using playback_overlap::WorkItem;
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

template <typename Meter>
void stageBegin( Meter &meter, Stage stage, double ms, bool flag = false )
{
    if( stage == Stage::Render ) meter.renderBegin( ms, flag );
    else meter.upstreamBegin( ms, flag, stage == Stage::Decode ? UpstreamStage::Decode : UpstreamStage::Recon );
}

template <typename Meter>
void stageEnd( Meter &meter, Stage stage, double ms )
{
    if( stage == Stage::Render ) meter.renderEnd( ms );
    else meter.upstreamEnd( ms, stage == Stage::Decode ? UpstreamStage::Decode : UpstreamStage::Recon );
}

double stageBusyMs( const OverlapSnapshot &s, Stage stage )
{
    return stage == Stage::Decode ? s.decodeBusyMs : stage == Stage::Recon ? s.reconBusyMs : s.renderBusyMs;
}

// Input 1: a prep end read at 20 arrives after a whole 30-40 stage span.
void checkALatePrepEnd( Stage stage )
{
    OverlapMeter meter;
    meter.reset( 0.0 );
    meter.prepBegin( 10.0 );
    stageBegin( meter, stage, 30.0 );
    stageEnd( meter, stage, 40.0 );
    meter.prepEnd( 20.0 );
    const OverlapSnapshot s = meter.snapshot( 50.0 );
    ASSERT_TRUE( s.prepMeasured );
    ASSERT_NEAR( 10.0, s.prepBusyMs, 1e-9 );
    ASSERT_NEAR( s.prepUpstreamOverlapMs, 0.0, 1e-9 );
    ASSERT_NEAR( s.prepRenderOverlapMs, 0.0, 1e-9 );
    ASSERT_NEAR( 10.0, stageBusyMs( s, stage ), 1e-9 );
}

// Input 2: a stage end read at 10 arrives after a prep begin at 20.
void checkALateStageEnd( Stage stage )
{
    OverlapMeter meter;
    MasterMeter master;
    meter.reset( 0.0 );
    master.reset( 0.0 );
    stageBegin( meter, stage, 0.0 );
    stageBegin( master, stage, 0.0 );
    meter.prepBegin( 20.0 );
    stageEnd( meter, stage, 10.0 );
    stageEnd( master, stage, 10.0 );
    meter.prepEnd( 30.0 );
    const OverlapSnapshot s = meter.snapshot( 40.0 );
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
    ASSERT_FALSE( meter.snapshot( 5.0 ).prepMeasured );   // no reset yet: nothing was measured
    meter.reset( 10.0 );
    meter.prepBegin( 12.0 );
    meter.prepEnd( 28.0 );
    const OverlapSnapshot s = meter.snapshot( 40.0 );
    ASSERT_TRUE( s.prepMeasured );
    ASSERT_NEAR( 16.0, s.prepBusyMs, 1e-9 );
    ASSERT_NEAR( s.prepUpstreamOverlapMs, 0.0, 1e-9 );
    ASSERT_NEAR( s.prepRenderOverlapMs, 0.0, 1e-9 );
    ASSERT_NEAR( 30.0, s.windowMs, 1e-9 );
}

TEST(PlaybackPrepOverlapMeter, PrepSharesTimeWithUpstreamOnceAndWithRender)
{
    OverlapMeter meter;
    meter.reset( 0.0 );
    stageBegin( meter, Stage::Render, 0.0 );
    meter.prepBegin( 2.0 );
    stageEnd( meter, Stage::Render, 5.0 );
    stageBegin( meter, Stage::Recon, 6.0 );
    stageBegin( meter, Stage::Decode, 8.0 );    // both upstream workers: still one stretch of upstream time
    stageEnd( meter, Stage::Recon, 10.0 );
    meter.prepEnd( 18.0 );
    stageEnd( meter, Stage::Decode, 35.0 );
    const OverlapSnapshot s = meter.snapshot( 35.0 );
    ASSERT_TRUE( s.prepMeasured );
    ASSERT_NEAR( 16.0, s.prepBusyMs, 1e-9 );
    ASSERT_NEAR( 3.0, s.prepRenderOverlapMs, 1e-9 );
    ASSERT_NEAR( 12.0, s.prepUpstreamOverlapMs, 1e-9 );
}

TEST(PlaybackPrepOverlapMeter, AResetDuringABuildKeepsOnlyThePartAfterIt)
{
    // The window is [reset, snapshot]. A build or a render running across the reset counts from the reset on.
    OverlapMeter meter;
    meter.reset( 0.0 );
    stageBegin( meter, Stage::Render, 2.0 );
    meter.prepBegin( 4.0 );
    meter.reset( 10.0 );
    ASSERT_NEAR( 5.0, meter.snapshot( 15.0 ).prepBusyMs, 1e-9 );
    stageEnd( meter, Stage::Render, 16.0 );
    meter.prepEnd( 20.0 );
    meter.prepBegin( 30.0 );
    meter.prepEnd( 35.0 );
    const OverlapSnapshot s = meter.snapshot( 40.0 );
    ASSERT_TRUE( s.prepMeasured );
    ASSERT_NEAR( 15.0, s.prepBusyMs, 1e-9 );
    ASSERT_NEAR( 6.0, s.prepRenderOverlapMs, 1e-9 );
    // A build that ended before the reset but arrives after it is not in the window.
    meter.prepBegin( 41.0 );
    meter.reset( 50.0 );
    meter.prepEnd( 45.0 );
    meter.prepBegin( 52.0 );
    meter.prepEnd( 53.0 );
    ASSERT_NEAR( 1.0, meter.snapshot( 60.0 ).prepBusyMs, 1e-9 );
}

TEST(PlaybackPrepOverlapMeter, AStopDuringABuildCountsItUpToTheStop)
{
    OverlapMeter meter;
    meter.reset( 0.0 );
    stageBegin( meter, Stage::Recon, 8.0 );
    meter.prepBegin( 10.0 );
    const OverlapSnapshot s = meter.snapshot( 25.0 );   // both still running
    ASSERT_TRUE( s.prepMeasured );
    ASSERT_NEAR( 15.0, s.prepBusyMs, 1e-9 );
    ASSERT_NEAR( 15.0, s.prepUpstreamOverlapMs, 1e-9 );
    // The build ends after the stop (its result is dropped or drained), then the next Play.
    meter.prepEnd( 31.0 );
    stageEnd( meter, Stage::Recon, 32.0 );
    meter.reset( 40.0 );
    meter.prepBegin( 44.0 );
    meter.prepEnd( 46.0 );
    ASSERT_NEAR( 2.0, meter.snapshot( 50.0 ).prepBusyMs, 1e-9 );
}

TEST(PlaybackPrepOverlapMeter, AnUnpairedCallChangesNothing)
{
    OverlapMeter meter;
    meter.reset( 0.0 );
    meter.prepEnd( 5.0 );
    meter.prepBegin( 10.0 );
    meter.prepBegin( 11.0 );
    meter.prepEnd( 14.0 );
    meter.prepEnd( 16.0 );
    ASSERT_NEAR( 4.0, meter.snapshot( 20.0 ).prepBusyMs, 1e-9 );
}

TEST(PlaybackPrepOverlapMeter, AStampStillOnItsWayAtTheSnapshotMakesThePrepFieldsUnavailable)
{
    // Prep end read, not yet recorded: counting to the snapshot would be too long, leaving it out too short.
    OverlapMeter meter;
    meter.reset( 0.0 );
    meter.prepBegin( 10.0 );
    meter.announcePrepStamp();
    ASSERT_FALSE( meter.snapshot( 50.0 ).prepMeasured );
    meter.prepEnd( 20.0 );
    ASSERT_TRUE( meter.snapshot( 50.0 ).prepMeasured );
    ASSERT_NEAR( 10.0, meter.snapshot( 50.0 ).prepBusyMs, 1e-9 );
    // The same for each stage call.
    for( Stage stage : { Stage::Decode, Stage::Recon, Stage::Render } )
    {
        meter.announceStageStamp();
        ASSERT_FALSE( meter.snapshot( 60.0 ).prepMeasured );
        stageBegin( meter, stage, 60.0 );
        ASSERT_TRUE( meter.snapshot( 60.0 ).prepMeasured );
        meter.announceStageStamp();
        ASSERT_FALSE( meter.snapshot( 60.0 ).prepMeasured );
        stageEnd( meter, stage, 60.0 );
        ASSERT_TRUE( meter.snapshot( 60.0 ).prepMeasured );
    }
}

TEST(PlaybackPrepOverlapMeter, AFullLogSaysUnavailableNeverAShortCount)
{
    // Eight slots answer for seven spans. Fill one log at a time: prep, upstream, render.
    for( int filled = 0; filled < 3; ++filled )
    {
        OverlapMeter meter( 8 );
        MasterMeter master;
        meter.reset( 0.0 );
        master.reset( 0.0 );
        const auto addSpan = [&]( double at )
        {
            if( filled == 0 )
            {
                meter.prepBegin( at );
                meter.prepEnd( at + 1.0 );
                return;
            }
            const Stage stage = filled == 1 ? Stage::Decode : Stage::Render;
            stageBegin( meter, stage, at );
            stageBegin( master, stage, at );
            stageEnd( meter, stage, at + 1.0 );
            stageEnd( master, stage, at + 1.0 );
        };
        for( int i = 0; i < 7; ++i ) addSpan( 10.0 * i );
        ASSERT_TRUE( meter.snapshot( 65.0 ).prepMeasured );
        master.snapshot( 65.0 );
        for( int i = 7; i < 40; ++i )
        {
            addSpan( 10.0 * i );
            const OverlapSnapshot s = meter.snapshot( 10.0 * i + 5.0 );
            ASSERT_FALSE( s.prepMeasured );
            ASSERT_TRUE( existingFieldsEqual( s, master.snapshot( 10.0 * i + 5.0 ) ) );   // these never run out
        }
        // The next Play starts with the whole log again.
        meter.reset( 1000.0 );
        meter.prepBegin( 1001.0 );
        meter.prepEnd( 1004.0 );
        const OverlapSnapshot next = meter.snapshot( 1010.0 );
        ASSERT_TRUE( next.prepMeasured );
        ASSERT_NEAR( 3.0, next.prepBusyMs, 1e-9 );
    }
    // The size the app uses.
    OverlapMeter meter;
    meter.reset( 0.0 );
    const int spans = static_cast<int>( playback_overlap::kOverlapSpanCapacity ) - 1;
    for( int i = 0; i < spans; ++i )
    {
        meter.prepBegin( 2.0 * i );
        meter.prepEnd( 2.0 * i + 1.0 );
    }
    const OverlapSnapshot last = meter.snapshot( 2.0 * spans );
    ASSERT_TRUE( last.prepMeasured );
    ASSERT_NEAR( static_cast<double>( spans ), last.prepBusyMs, 1e-6 );
    meter.prepBegin( 2.0 * spans );
    ASSERT_FALSE( meter.snapshot( 2.0 * spans + 1.0 ).prepMeasured );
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
// thread's next stamp. Announce happens at stampTick, before the read.
struct Call
{
    enum Kind
    {
        Begin,
        End,
        Reset,
        Snapshot
    };
    Kind kind = Begin;
    Stage stage = Stage::Render;
    bool prep = false;
    int stampTick = 0;
    int landsAt = 0;
};

class GeneratedCase
{
public:
    explicit GeneratedCase( unsigned seed ) : m_rng( seed ), m_smallLog( seed % 4 == 0 ) {}

    // Empty when everything matched.
    std::string run( int *measured, int *pendingSeen, int *fullSeen )
    {
        const int length = 200 + below( 200 );
        m_decode = spans( length );
        m_recon = spans( length );
        m_render = spans( length );
        m_prep = spans( length );
        // Lines: 0 = the stage calls (they take turns under RenderFrameThread::m_mutex), 1 = prep, 2 = the GUI.
        std::vector<Call> lines[3];
        addCalls( &lines[0], m_decode, Stage::Decode, false );
        addCalls( &lines[0], m_recon, Stage::Recon, false );
        addCalls( &lines[0], m_render, Stage::Render, false );
        std::stable_sort( lines[0].begin(), lines[0].end(),
                          []( const Call &a, const Call &b ) { return a.stampTick < b.stampTick; } );
        addCalls( &lines[1], m_prep, Stage::Render, true );
        std::vector<int> gui = { below( length ), below( length ), below( length ), below( length ) };
        std::sort( gui.begin(), gui.end() );
        for( int i = 0; i < 4; ++i )
        {
            Call c;
            c.kind = i % 2 ? Call::Snapshot : Call::Reset;
            c.stampTick = gui[i];
            lines[2].push_back( c );
        }
        for( std::vector<Call> &line : lines )
        {
            for( size_t i = 0; i < line.size(); ++i )
            {
                const int room = i + 1 < line.size() ? line[i + 1].stampTick - line[i].stampTick : 40;
                line[i].landsAt = line[i].stampTick + ( below( 100 ) < 60 ? 0 : below( room + 1 ) );
            }
        }

        OverlapMeter meter( m_smallLog ? 6 : 512 );
        MasterMeter master;
        size_t next[3] = { 0, 0, 0 };
        bool announced[3] = { false, false, false };
        int resetTick = 0;
        for( ;; )
        {
            // The earliest thing any thread does next; ties go either way.
            int line = -1;
            int at = 0;
            for( int l = 0; l < 3; ++l )
            {
                if( next[l] >= lines[l].size() ) continue;
                const Call &c = lines[l][next[l]];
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
                if( line == 0 ) meter.announceStageStamp();
                if( line == 1 ) meter.announcePrepStamp();
                continue;
            }
            announced[line] = false;
            ++next[line];
            const double ms = c.stampTick * kTickMs;
            if( c.kind == Call::Reset )
            {
                resetTick = c.stampTick;
                meter.reset( ms );
                master.reset( ms );
            }
            else if( c.kind == Call::Snapshot )
            {
                const OverlapSnapshot s = meter.snapshot( ms );
                const std::string where = " window=[" + std::to_string( resetTick ) + "," + std::to_string( c.stampTick ) + ") ticks";
                if( !existingFieldsEqual( s, master.snapshot( ms ) ) ) return "an existing field differs from master" + where;
                if( announced[0] || announced[1] )
                {
                    ++*pendingSeen;
                    if( s.prepMeasured ) return "measured with a stamp on its way" + where;
                    continue;
                }
                if( !s.prepMeasured )
                {
                    if( !m_smallLog ) return "not measured with room to spare" + where;
                    ++*fullSeen;
                    continue;
                }
                ++*measured;
                const std::string wrong = compare( s, resetTick, c.stampTick );
                if( !wrong.empty() ) return wrong + where;
            }
            else if( c.prep )
            {
                if( c.kind == Call::Begin ) meter.prepBegin( ms ); else meter.prepEnd( ms );
            }
            else if( c.kind == Call::Begin )
            {
                const bool flag = below( 2 ) != 0;
                stageBegin( meter, c.stage, ms, flag );
                stageBegin( master, c.stage, ms, flag );
            }
            else
            {
                stageEnd( meter, c.stage, ms );
                stageEnd( master, c.stage, ms );
            }
        }
        return std::string();
    }

private:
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

    static void addCalls( std::vector<Call> *line, const std::vector<TickSpan> &spans, Stage stage, bool prep )
    {
        for( const TickSpan &s : spans )
        {
            Call c;
            c.stage = stage;
            c.prep = prep;
            c.kind = Call::Begin;
            c.stampTick = s.begin;
            line->push_back( c );
            c.kind = Call::End;
            c.stampTick = s.end;
            line->push_back( c );
        }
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
            if( !busyAt( m_prep, tick ) ) continue;
            ++busy;
            if( busyAt( m_decode, tick ) || busyAt( m_recon, tick ) ) ++upstream;
            if( busyAt( m_render, tick ) ) ++render;
        }
        if( s.prepBusyMs == busy * kTickMs && s.prepUpstreamOverlapMs == upstream * kTickMs
         && s.prepRenderOverlapMs == render * kTickMs )
        {
            return std::string();
        }
        return "prep " + std::to_string( s.prepBusyMs ) + "/" + std::to_string( s.prepUpstreamOverlapMs ) + "/"
             + std::to_string( s.prepRenderOverlapMs ) + " expected " + std::to_string( busy * kTickMs ) + "/"
             + std::to_string( upstream * kTickMs ) + "/" + std::to_string( render * kTickMs );
    }

    std::mt19937 m_rng;
    bool m_smallLog;
    std::vector<TickSpan> m_decode;
    std::vector<TickSpan> m_recon;
    std::vector<TickSpan> m_render;
    std::vector<TickSpan> m_prep;
};

} // namespace

TEST(PlaybackPrepOverlapMeter, RandomSpansInRandomDeliveryOrdersMatchAPlainIntervalCount)
{
    constexpr unsigned kFirstSeed = 1;
    constexpr unsigned kLastSeed = 4000;
    int measured = 0;
    int pendingSeen = 0;
    int fullSeen = 0;
    int failedSeeds = 0;
    std::string firstFailure;
    for( unsigned seed = kFirstSeed; seed <= kLastSeed; ++seed )
    {
        const std::string wrong = GeneratedCase( seed ).run( &measured, &pendingSeen, &fullSeen );
        if( wrong.empty() ) continue;
        ++failedSeeds;
        if( firstFailure.empty() ) firstFailure = "seed " + std::to_string( seed ) + ": " + wrong;
    }
    std::cout << "[INFO] prep overlap seeds=" << kFirstSeed << ".." << kLastSeed << " failed_seeds=" << failedSeeds
              << " measured=" << measured << " stamp_on_its_way=" << pendingSeen << " log_full=" << fullSeen << "\n";
    ASSERT_EQ( std::string(), firstFailure );
    ASSERT_TRUE( measured > 1000 );
    ASSERT_TRUE( pendingSeen > 100 );
    ASSERT_TRUE( fullSeen > 100 );
}

TEST(PlaybackPrepOverlapMeter, LiveThreadsNeverGiveAWrongPrepNumber)
{
    // Real threads on one shared counter as the clock. Every window the meter calls measured must be exact, and the
    // ring is small enough for the writers to lap the reader.
    OverlapMeter meter( 64 );
    std::atomic<int> clock{ 0 };
    std::atomic<bool> stop{ false };
    const auto stamp = [&clock]() { return clock.fetch_add( 1 ) + 1; };
    const auto pause = []( int n ) { for( volatile int i = 0; i < n; i = i + 1 ) {} };
    std::vector<TickSpan> prep;
    std::vector<TickSpan> render;
    std::vector<TickSpan> upstream;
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
    std::thread stageThread( [&]()
    {
        for( unsigned n = 0; !stop.load(); ++n )
        {
            const Stage stage = n % 3 == 0 ? Stage::Decode : n % 3 == 1 ? Stage::Recon : Stage::Render;
            TickSpan s;
            meter.announceStageStamp();
            s.begin = stamp();
            stageBegin( meter, stage, s.begin );
            pause( 250 );
            meter.announceStageStamp();
            s.end = stamp();
            stageEnd( meter, stage, s.end );
            ( stage == Stage::Render ? render : upstream ).push_back( s );
            pause( 100 );
        }
    } );
    struct Sample
    {
        int from = 0;
        int to = 0;
        OverlapSnapshot s;
    };
    std::vector<Sample> samples;
    int unavailable = 0;
    for( int i = 0; i < 200000 && samples.size() < 3000; ++i )
    {
        Sample sample;
        sample.from = stamp();
        meter.reset( sample.from );
        pause( ( i % 40 ) * 500 );
        sample.to = stamp();
        sample.s = meter.snapshot( sample.to );
        if( sample.s.prepMeasured ) samples.push_back( sample ); else ++unavailable;
    }
    stop.store( true );
    prepThread.join();
    stageThread.join();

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
        if( sample.s.prepBusyMs != shared( prep, nullptr, sample.from, sample.to )
         || sample.s.prepUpstreamOverlapMs != shared( prep, &upstream, sample.from, sample.to )
         || sample.s.prepRenderOverlapMs != shared( prep, &render, sample.from, sample.to ) )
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
    // render end and a snapshot still come back. The 20 s is only how long a hang is waited for; a pass never waits it.
    OverlapMeter meter;
    meter.reset( 0.0 );
    std::atomic<bool> stop{ false };
    std::atomic<int> builds{ 0 };
    std::atomic<unsigned long> threadId{ 0 };
    std::thread prepThread( [&]()
    {
        threadId.store( GetCurrentThreadId() );
        for( double t = 1.0; !stop.load(); t += 2.0 )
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
    stop.store( true );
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

TEST(PlaybackPrepOverlapWiring, OnlyTheWorkerBuildIsTimedAndTheThreeFieldsEndTheSummary)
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
    // All three read "unavailable" together when the spans could not be read, never a number.
    ASSERT_TRUE( mw.contains( QStringLiteral(
        "            return overlap.prepMeasured ? QString::number( ms, 'f', 3 ) : QStringLiteral( \"unavailable\" );\n") ) );
    ASSERT_TRUE( mw.contains( QStringLiteral(
        "\" prep_busy_ms=%1 prep_upstream_overlap_ms=%2 prep_render_overlap_ms=%3\" )\n"
        "                .arg( prepMs( overlap.prepBusyMs ), prepMs( overlap.prepUpstreamOverlapMs ),\n"
        "                      prepMs( overlap.prepRenderOverlapMs ) );") ) );
    ASSERT_TRUE( mw.contains( QStringLiteral("            + rawPrefetchFields + prepOverlapFields;\n") ) );
}

TEST(PlaybackPrepOverlapWiring, EveryLiveStampIsAnnouncedAndPrepTakesNoLock)
{
    const QString rfh = readRepoText( "platform/qt/RenderFrameThread.h" );
    ASSERT_TRUE( rfh.contains( QStringLiteral(
        "        m_overlapMeter.announcePrepStamp();\n"
        "        m_overlapMeter.prepBegin( mlv_stage_timing_now() * 1000.0 );\n") ) );
    ASSERT_TRUE( rfh.contains( QStringLiteral(
        "        m_overlapMeter.announcePrepStamp();\n"
        "        m_overlapMeter.prepEnd( mlv_stage_timing_now() * 1000.0 );\n") ) );
    ASSERT_TRUE( rfh.contains( QStringLiteral(
        "        m_overlapMeter.announceStageStamp();\n"
        "        return mlv_stage_timing_now() * 1000.0;\n") ) );
    // The six stage calls, each with an announced stamp.
    const QString rft = readRepoText( "platform/qt/RenderFrameThread.cpp" );
    ASSERT_EQ( rft.count( QStringLiteral("m_overlapMeter.upstreamBegin( overlapStageStampMsLocked()") ), 2 );
    ASSERT_EQ( rft.count( QStringLiteral("m_overlapMeter.upstreamEnd( overlapStageStampMsLocked()") ), 2 );
    ASSERT_EQ( rft.count( QStringLiteral("m_overlapMeter.renderBegin( overlapStageStampMsLocked()") ), 1 );
    ASSERT_EQ( rft.count( QStringLiteral("m_overlapMeter.renderEnd( overlapStageStampMsLocked()") ), 1 );
    // Nothing the prep thread runs in the meter mentions a mutex or an allocation.
    const QString meter = readRepoText( "platform/qt/PlaybackDecodeRenderOverlap.h" );
    const int prepFrom = meter.indexOf( QStringLiteral("    void announcePrepStamp()") );
    const int prepTo = meter.indexOf( QStringLiteral("    OverlapSnapshot snapshot( double nowMs )") );
    const int logFrom = meter.indexOf( QStringLiteral("    void begin( double ms )") );
    const int logTo = meter.indexOf( QStringLiteral("    /*! The recorded spans that reach into a window") );
    ASSERT_TRUE( prepFrom > 0 && prepTo > prepFrom && logFrom > 0 && logTo > logFrom );
    const QString prepCode = meter.mid( prepFrom, prepTo - prepFrom ) + meter.mid( logFrom, logTo - logFrom );
    ASSERT_FALSE( prepCode.contains( QStringLiteral("mutex") ) );
    ASSERT_FALSE( prepCode.contains( QStringLiteral("lock_guard") ) );
    ASSERT_FALSE( prepCode.contains( QStringLiteral("new ") ) );
}
