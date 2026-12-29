// PLAYBACK-CUDA-NATIVE-PACE-1: the playback timeline never advances faster than the pace fps (native, or the
// explicit fpsOverride) on any backend or scale. On Ultra-Magnus (RTX 4090, CUDA texture route, scale 1) a
// 23.976 fps clip ran at 31.6 timeline fps, because every present asked timerFrameEvent( true ) for an early
// advance and shapedTickTimeDiffMs() rounded that short tick UP to a whole frame period.
//
// The pipeline test below drives the engine-tick arithmetic MainWindow uses (shapedTickTimeDiffMs + the
// NativePaceGuard in playbackHandling) with a fake renderer and an injected clock: the 8 ms poll timer, a
// render that takes renderMs, and -- on the CUDA texture route -- the predictive early advance on every
// present. Unguarded (master) the fast renderer outruns native; guarded it never does, and a renderer slower
// than native drops or holds exactly as before.
#include "../common/minitest.h"
#include "../common/repo_paths.h"

#include "../../platform/qt/PlaybackFrameRange.h"
#include "../../platform/qt/PlaybackNativePaceGuard.h"
#include "../../platform/qt/PlaybackDueWake.h"

#include <QFile>
#include <QRegularExpression>
#include <QString>
#include <QTextStream>

#include <algorithm>
#include <cmath>
#include <vector>

using playback_native_pace::NativePaceGuard;
using playback_native_pace::kMaxCarryFrames;
using playback_native_pace::shapedTickTimeDiffMs;

namespace
{

constexpr double kNativeFps = 24000.0 / 1001.0; // 23.976
constexpr double kPollMs = 8.0;                 // mlvappPlaybackTimerIntervalMs fast default

struct PaceRun
{
    double sourceAdvanced = 0.0; // source frames the timeline advanced
    double transitions = 0.0;    // engine frame transitions: advances plus loop wraps (drop frame: the granted share)
    double maxLeadFrames = 0.0;  // the most transitions ever ran ahead of elapsed x fps
    int wraps = 0;
    int presented = 0;
    double wallMs = 0.0;
    double timelineFps() const { return sourceAdvanced * 1000.0 / wallMs; } // simulatePlay always sets wallMs
    double transitionFps() const { return transitions * 1000.0 / wallMs; }
};

// Loop on over the 1-based cut range [cutIn, cutOut] (spinBoxCutIn/spinBoxCutOut); cutOut 0 is no loop.
// payWrap=false is 8bf07ea5: advances guarded, the wrap to cut-in free.
struct LoopRange
{
    int cutIn = 0;
    int cutOut = 0;
    bool payWrap = true;
};

// One Play of wallMs on a renderer that takes renderMs per frame. predictiveOnPresent models the CUDA texture
// route (drawFrameReady -> timerFrameEvent( true )); dropFrame=false is the every-frame mode. guarded=false is
// master (no ceiling).
PaceRun simulatePlay( double fps, double renderMs, bool predictiveOnPresent, bool dropFrame, bool guarded,
                      double wallMs = 25000.0, LoopRange loop = LoopRange() )
{
    NativePaceGuard guard;
    PaceRun run;
    const bool looping = loop.cutOut > 0;
    double position = looping ? loop.cutIn - 1 : 0.0; // m_newPosDropMode (drop frame) / slider value (normal)
    long lastDrawn = -1;       // lastDrawnPlaybackPosition
    double lastTime = 0.0;     // timerFrameEvent's static lastTime
    double busyUntil = -1.0;   // the render in flight finishes here (-1: idle)
    bool pending = true;       // on_actionPlay_toggled arms m_playbackFrameAdvancePending
    double nextPoll = 0.0;

    // One timerFrameEvent( predictive ) at t (the drop-frame and normal branches of playbackHandling).
    const auto tick = [&]( double t, bool predictive )
    {
        if( busyUntil >= 0.0 && t < busyUntil && !predictive )
        {
            pending = true; // m_frameStillDrawing: record the wanted advance, lastTime untouched
            return;
        }
        const bool hadPending = pending;
        pending = false;
        const int timeDiff = shapedTickTimeDiffMs( static_cast<int>( t - lastTime ), fps, predictive, true,
                                                   hadPending );
        if( looping && std::floor( position + 1e-9 ) >= loop.cutOut - 1 ) // playbackHandling: "when on last frame"
        {
            if( !guarded || !loop.payWrap || guard.grantLoopWrap( t, fps ) )
            {
                position = loop.cutIn - 1;
                run.transitions += 1.0;
                ++run.wraps;
            }
        }
        else if( dropFrame )
        {
            const double requested = fps * timeDiff / 1000.0;
            const double granted = guarded ? guard.grant( requested, t, fps ) : requested;
            if( looping )
            {
                const playback_frame_range::DropFrameTickResult step = playback_frame_range::advanceDropFrameTick(
                    position, granted, loop.cutIn, loop.cutOut, true );
                position = step.position;
                if( step.wrapped ) ++run.wraps;
            }
            else
            {
                position += granted;
            }
            run.sourceAdvanced += granted;
            run.transitions += granted;
        }
        else if( !guarded || guard.grantWholeFrame( t, fps ) )
        {
            position += 1.0;
            run.sourceAdvanced += 1.0;
            run.transitions += 1.0;
        }
        run.maxLeadFrames = std::max( run.maxLeadFrames, run.transitions - t * fps / 1000.0 );
        const long frame = static_cast<long>( std::floor( position + 1e-9 ) );
        if( frame != lastDrawn ) // a new frame: draw it (dispatch the render)
        {
            lastDrawn = frame;
            busyUntil = t + renderMs;
        }
        lastTime = t; // drawn or idle, timerFrameEvent re-arms lastTime
    };

    while( true )
    {
        const bool renderNext = busyUntil >= 0.0 && busyUntil <= nextPoll;
        const double t = renderNext ? busyUntil : nextPoll;
        if( t > wallMs ) break;
        if( renderNext )
        {
            busyUntil = -1.0; // presented
            ++run.presented;
            if( predictiveOnPresent ) tick( t, true );
        }
        else
        {
            tick( t, false );
            nextPoll += kPollMs;
        }
    }
    run.wallMs = wallMs;
    return run;
}

// The ceiling the guard promises: kMaxCarryFrames + elapsed x pace fps.
bool atOrUnderPace( const PaceRun & run, double fps )
{
    return run.sourceAdvanced <= kMaxCarryFrames + run.wallMs * fps / 1000.0 + 1e-6;
}

} // namespace

// ---- the guard itself, on an injected clock -------------------------------------------------------------

TEST(PlaybackNativePaceGuard, FirstGrantArmsWithOneFrameAndCreditAccruesAtPace)
{
    NativePaceGuard guard;
    ASSERT_FALSE(guard.armed());
    ASSERT_TRUE(guard.grant(3.0, 1000.0, 24.0) == 1.0); // armed: one frame, not the 3 asked
    ASSERT_TRUE(guard.armed());
    ASSERT_TRUE(guard.grant(1.0, 1000.0, 24.0) == 0.0); // same instant: nothing owed
    const double half = guard.grant(1.0, 1000.0 + 500.0 / 24.0, 24.0); // half a frame period later
    ASSERT_TRUE(std::fabs(half - 0.5) < 1e-9);
}

TEST(PlaybackNativePaceGuard, ARequestWithinCreditIsGrantedUnchanged)
{
    NativePaceGuard guard;
    guard.grant(0.0, 0.0, 24.0); // arm, credit 1
    // a slow tick (100 ms = 2.4 frames owed) is a drop-frame jump: granted in full
    const double jump = guard.grant(2.4, 100.0, 24.0);
    ASSERT_TRUE(std::fabs(jump - 2.4) < 1e-9);
}

TEST(PlaybackNativePaceGuard, AStallIsNeverRepaidFasterThanPace)
{
    NativePaceGuard guard;
    guard.grant(0.0, 0.0, 24.0);
    // a 1 s stall that only took one frame (the pending-advance clamp holds) leaves at most one frame of credit
    ASSERT_TRUE(std::fabs(guard.grant(1.0, 1000.0, 24.0) - 1.0) < 1e-9);
    ASSERT_TRUE(guard.creditFrames() <= kMaxCarryFrames + 1e-12);
    // so the very next instant can take at most that one carried frame, not the 23 the stall "owed"
    ASSERT_TRUE(guard.grant(30.0, 1000.0, 24.0) <= kMaxCarryFrames + 1e-12);
}

TEST(PlaybackNativePaceGuard, WholeFrameModeHoldsUntilAFrameIsOwed)
{
    NativePaceGuard guard;
    ASSERT_TRUE(guard.grantWholeFrame(0.0, 24.0));   // first tick advances at once, as before
    ASSERT_FALSE(guard.grantWholeFrame(8.0, 24.0));  // 8 ms poll: 0.19 frame owed, hold
    ASSERT_FALSE(guard.grantWholeFrame(40.0, 24.0)); // 0.96 frame owed, hold
    ASSERT_TRUE(guard.grantWholeFrame(42.0, 24.0));  // 1.008 frame owed
}

TEST(PlaybackNativePaceGuard, ResetRearmsAndAnUnknownPaceIsLeftAlone)
{
    NativePaceGuard guard;
    guard.grant(0.0, 0.0, 24.0);
    guard.grant(1.0, 0.0, 24.0);
    guard.reset();
    ASSERT_FALSE(guard.armed());
    ASSERT_TRUE(guard.grant(5.0, 9999.0, 24.0) == 1.0); // re-armed with one frame
    NativePaceGuard unknown;
    ASSERT_TRUE(unknown.grant(5.0, 0.0, 0.0) == 5.0);
    ASSERT_TRUE(unknown.grantWholeFrame(0.0, -1.0));
}

TEST(PlaybackNativePaceGuard, TickShapingIsTimerFrameEventsArithmetic)
{
    // 23.976 fps: frame period 41.708 ms, floor 41, ceil 42
    ASSERT_EQ(42, shapedTickTimeDiffMs(30, kNativeFps, true, true, false));  // early predictive tick rounded UP
    ASSERT_EQ(30, shapedTickTimeDiffMs(30, kNativeFps, false, true, false)); // the poll keeps real time
    ASSERT_EQ(30, shapedTickTimeDiffMs(30, kNativeFps, true, false, false)); // not playing: real time
    ASSERT_EQ(41, shapedTickTimeDiffMs(90, kNativeFps, false, true, true));  // stall after a pending advance
    ASSERT_EQ(42, shapedTickTimeDiffMs(90, kNativeFps, true, true, true));
    ASSERT_EQ(90, shapedTickTimeDiffMs(90, kNativeFps, false, true, false)); // drop-frame catch-up jump
}

// ---- the pipeline: fake renderer, injected clock ----------------------------------------------------------

TEST(PlaybackNativePace, MasterOutrunsNativeWithAFastCudaRenderer)
{
    // The bug, reproduced: unguarded, a 30 ms CUDA render advances one frame per present (~33 fps).
    const PaceRun master = simulatePlay(kNativeFps, 30.0, true, true, false);
    ASSERT_TRUE(master.timelineFps() > kNativeFps * 1.2);
    ASSERT_FALSE(atOrUnderPace(master, kNativeFps));
}

TEST(PlaybackNativePace, AFastCudaRendererNeverOutrunsNative)
{
    for (double renderMs : {2.0, 10.0, 20.0, 30.0, 35.0, 40.0})
    {
        const PaceRun run = simulatePlay(kNativeFps, renderMs, true, true, true);
        ASSERT_TRUE(atOrUnderPace(run, kNativeFps));
        ASSERT_TRUE(run.timelineFps() <= kNativeFps * 1.02);
        // and it is not slowed: a renderer faster than native still holds native pace
        ASSERT_TRUE(run.timelineFps() >= kNativeFps * 0.97);
    }
}

TEST(PlaybackNativePace, TheCpuRouteAndEveryFrameModeNeverOutrunNative)
{
    for (double renderMs : {2.0, 10.0, 30.0})
    {
        ASSERT_TRUE(atOrUnderPace(simulatePlay(kNativeFps, renderMs, false, true, true), kNativeFps));
        const PaceRun everyFrame = simulatePlay(kNativeFps, renderMs, true, false, true);
        ASSERT_TRUE(atOrUnderPace(everyFrame, kNativeFps));
        ASSERT_TRUE(everyFrame.timelineFps() >= kNativeFps * 0.97);
    }
    // master's every-frame mode with the 8 ms poll ran at the poll rate on a fast renderer
    ASSERT_TRUE(simulatePlay(kNativeFps, 2.0, false, false, false).timelineFps() > kNativeFps * 2.0);
}

TEST(PlaybackNativePace, AnExplicitOverridePaceIsTheCeiling)
{
    const PaceRun run = simulatePlay(50.0, 5.0, true, true, true);
    ASSERT_TRUE(atOrUnderPace(run, 50.0));
    ASSERT_TRUE(run.timelineFps() >= 50.0 * 0.97);
}

TEST(PlaybackNativePace, ASlowRendererDropsOrHoldsExactlyAsBefore)
{
    // slower than native: the guard never binds, so the timeline is master's to the frame
    for (double renderMs : {45.0, 60.0, 90.0, 250.0})
    {
        for (bool predictive : {true, false})
        {
            const PaceRun master = simulatePlay(kNativeFps, renderMs, predictive, true, false);
            const PaceRun guarded = simulatePlay(kNativeFps, renderMs, predictive, true, true);
            ASSERT_TRUE(std::fabs(master.sourceAdvanced - guarded.sourceAdvanced) < 1e-6);
            ASSERT_EQ(master.presented, guarded.presented);
            ASSERT_TRUE(guarded.timelineFps() <= kNativeFps);
        }
    }
}

// ---- the loop boundary: the wrap from cut-out back to cut-in is a frame transition too ---------------------

namespace
{
constexpr double kHourMs = 3600.0 * 1000.0;
}

TEST(PlaybackNativePaceLoop, AnUnpaidWrapOutrunsNativeOnAShortLoop)
{
    // sol r1, reproduced: normal mode, Loop on, cut 1..24, 32 ms render. 8bf07ea5 paced the 23 advances of a lap
    // but not the wrap, so 24 transitions took 23 frame periods: 3003 in 120 s, 25.025 fps.
    const PaceRun unpaid = simulatePlay(kNativeFps, 32.0, false, false, true, 120000.0, LoopRange{1, 24, false});
    ASSERT_TRUE(unpaid.wraps > 100);
    ASSERT_TRUE(unpaid.transitionFps() > kNativeFps * 1.03);
    ASSERT_TRUE(unpaid.transitions > 1.0 + 120000.0 * kNativeFps / 1000.0);
}

TEST(PlaybackNativePaceLoop, AShortLoopNeverOutrunsNativeForAnHourInEveryMode)
{
    // a fast renderer, an hour of simulated wall time, normal and drop-frame, predictive and not: the
    // transitions (wraps included) never run more than the carried frame ahead of elapsed x pace at ANY tick,
    // and the loop is not slowed below native either -- so there is no drift in either direction.
    for (bool dropFrame : {false, true})
    {
        for (bool predictive : {true, false})
        {
            for (int cutOut : {2, 24})
            {
                const PaceRun run = simulatePlay(kNativeFps, 2.0, predictive, dropFrame, true, kHourMs,
                                                 LoopRange{1, cutOut, true});
                ASSERT_TRUE(run.wraps > 1000);
                ASSERT_TRUE(run.maxLeadFrames <= kMaxCarryFrames + 1e-6);
                ASSERT_TRUE(run.transitions <= kMaxCarryFrames + kHourMs * kNativeFps / 1000.0 + 1e-6);
                ASSERT_TRUE(run.transitionFps() >= kNativeFps * 0.97);
            }
        }
    }
    // and the sol r1 case itself, now paid
    const PaceRun paid = simulatePlay(kNativeFps, 32.0, false, false, true, kHourMs, LoopRange{1, 24, true});
    ASSERT_TRUE(paid.maxLeadFrames <= kMaxCarryFrames + 1e-6);
    ASSERT_TRUE(paid.transitionFps() >= kNativeFps * 0.97);
}

TEST(PlaybackNativePaceLoop, ASlowRendererLoopsExactlyAsBefore)
{
    // slower than native, the wrap's frame of credit is always there: master's loop to the frame
    for (double renderMs : {45.0, 60.0, 90.0, 250.0})
    {
        for (bool dropFrame : {false, true})
        {
            for (bool predictive : {true, false})
            {
                const LoopRange range{1, 24, true};
                const PaceRun master = simulatePlay(kNativeFps, renderMs, predictive, dropFrame, false, 120000.0, range);
                const PaceRun guarded = simulatePlay(kNativeFps, renderMs, predictive, dropFrame, true, 120000.0, range);
                ASSERT_TRUE(std::fabs(master.transitions - guarded.transitions) < 1e-6);
                ASSERT_EQ(master.wraps, guarded.wraps);
                ASSERT_EQ(master.presented, guarded.presented);
                ASSERT_TRUE(guarded.wraps > 0);
            }
        }
    }
}

// ---- throughput, measured the way the GUI smoke measures it (PLAYBACK-PACE-GUARD-THROUGHPUT-1) ---------------
//
// UM r5 (dd15567b, CUDA, 23.976 clip) read timeline 20.985 / presented 17.516 fps; r2 (97e05ff3, before the
// guard) read 31.562 on the same venue. The guard was not what slowed it, but r5's timeline was NOT native after
// the first present either. r5's log: Play 14:50:00.905, first texture 14:50:04.562 (r2: 0.457 s), stop 14:50:29.450
// at slider 599. The whole-run figure counts the 3.75 s wait for the first frame; the first present's early advance
// then repaid that wait in one jump (>= 64 frames), so 599 / (elapsed - first present) = 24.16 is NOT a paced rate.
// The contact-sheet sidecars give it: from display frame 125 on, 21.3 fps, 11 % under native. Every frame cost more
// than in r2: render_work 16.38 ms (r2 8.35), llrawproc 21.41 (13.75), UI signal latency 13.54 (7.54), avg present
// interval 49.68 ms > the 41.71 ms period, with host non-subject CPU at 100 % (r2 84 %). A cycle that slow never
// meets the guard: it holds a renderer only while it is faster than native. Drop-frame mode did not hold native
// there either: it tied the timeline to ~1 frame per present (PLAYBACK-DROPFRAME-SLOW-RENDER-TIMELINE-1).

namespace
{

struct SmokeRun
{
    double elapsedMs = 0.0;      // Play to stop (playback_smoke.summary elapsed_ms)
    double firstPresentMs = -1.0; // first_present_ms
    int presented = 0;
    long timelineDelta = 0;      // the slider's advance (timeline_delta)
    long timelineAtFirstPresent = 0; // the slider's advance when the first present is recorded (catch-up included)
    double timelineFps() const { return timelineDelta * 1000.0 / elapsedMs; }
    double timelineFpsAfterFirstPresent() const
    {
        return playback_native_pace::fpsAfterFirstPresent(
            playback_native_pace::timelineFramesAfterFirstPresent( static_cast<int>( timelineDelta ),
                                                                   static_cast<int>( timelineAtFirstPresent ) ),
            elapsedMs, firstPresentMs, presented );
    }
    double presentedFpsAfterFirstPresent() const
    {
        return playback_native_pace::fpsAfterFirstPresent( presented - 1, elapsedMs, firstPresentMs, presented );
    }
};

// One measured Play on the CUDA texture route (predictive early advance on every present). Play dispatches frame
// 0's render, which takes firstRenderMs (r5: the CUDA backend's first use); every later render takes renderMs x
// renderScale[i % n] from dispatch to frame-ready, and drawFrameReady runs uiMs after that (a queued signal:
// m_frameStillDrawing stays set until it runs, so a poll in between only records a pending advance). Play stops
// when the slider reaches requiredFrames - 1, as the smoke's source-frame oracle stops it.
SmokeRun simulateSmokePlay( double renderMs, double uiMs, double firstRenderMs, bool dropFrame, bool guarded,
                            const std::vector<double> & renderScale = { 1.0 }, int requiredFrames = 600 )
{
    NativePaceGuard guard;
    SmokeRun run;
    double position = 0.0;
    long lastDrawn = 0;
    double lastTime = 0.0;
    bool drawing = true;               // frame 0's render, dispatched by Play
    double presentAt = firstRenderMs + uiMs;
    bool pending = true;
    double nextPoll = 0.0;
    size_t renders = 0;

    const auto tick = [&]( double t, bool predictive )
    {
        if( drawing && !predictive )
        {
            pending = true;
            return;
        }
        const bool hadPending = pending;
        pending = false;
        const int timeDiff = shapedTickTimeDiffMs( static_cast<int>( t - lastTime ), kNativeFps, predictive, true,
                                                   hadPending );
        if( dropFrame )
        {
            const double requested = kNativeFps * timeDiff / 1000.0;
            position += guarded ? guard.grant( requested, t, kNativeFps ) : requested;
        }
        else if( !guarded || guard.grantWholeFrame( t, kNativeFps ) )
        {
            position += 1.0;
        }
        const long frame = static_cast<long>( std::floor( position + 1e-9 ) );
        if( frame != lastDrawn )
        {
            lastDrawn = frame;
            drawing = true;
            presentAt = t + renderMs * renderScale[renders++ % renderScale.size()] + uiMs;
        }
        lastTime = t;
    };

    while( lastDrawn < requiredFrames - 1 )
    {
        const bool presentNext = drawing && presentAt <= nextPoll;
        const double t = presentNext ? presentAt : nextPoll;
        if( presentNext )
        {
            drawing = false;
            const bool first = ++run.presented == 1;
            if( first ) run.firstPresentMs = t;
            tick( t, true );
            // the app runs the first present's early advance BEFORE it records the present, so the slider is
            // sampled after the tick, as MainWindow does
            if( first ) run.timelineAtFirstPresent = lastDrawn;
        }
        else
        {
            tick( t, false );
            nextPoll += kPollMs;
        }
        run.elapsedMs = t;
    }
    run.timelineDelta = lastDrawn;
    return run;
}

constexpr double kGateCeilingFps = kNativeFps * 1.02; // the venue gate: timeline <= native x 1.02 (24.455)

} // namespace

TEST(PlaybackNativePaceThroughput, AFastRendererReachesNativeAndPresentsEveryFrame)
{
    // render + UI latency under the 41.7 ms period: the guard paces the timeline to native, and every frame the
    // timeline reaches is presented (no drop-frame skipping), in both modes
    const double cases[][2] = { { 10.0, 0.0 }, { 10.0, 7.5 }, { 25.0, 0.0 }, { 25.06, 7.54 }, // r2's render + UI
                                { 32.0, 0.0 }, { 32.0, 7.5 }, { 36.0, 0.0 } };
    for( bool dropFrame : { true, false } )
    {
        for( const auto & c : cases )
        {
            const SmokeRun run = simulateSmokePlay( c[0], c[1], 500.0, dropFrame, true );
            ASSERT_TRUE( run.timelineFpsAfterFirstPresent() >= 23.5 );
            ASSERT_TRUE( run.timelineFpsAfterFirstPresent() <= kGateCeilingFps );
            ASSERT_TRUE( run.presentedFpsAfterFirstPresent() >= 23.5 );
            ASSERT_TRUE( run.timelineDelta - run.presented <= 1 );
            // master, for contrast, ran the same renderer at its own rate
            ASSERT_TRUE( simulateSmokePlay( c[0], c[1], 500.0, dropFrame, false ).timelineFpsAfterFirstPresent()
                         > kGateCeilingFps );
        }
    }
}

TEST(PlaybackNativePaceThroughput, AJitteryFastRendererStillReachesNative)
{
    // a mean cycle under the period with a stall every fifth frame (25 x {0.6, 0.6, 0.6, 0.6, 2.6} + 7.5 ms: 22.5
    // to 72.5 ms per frame): the carried frame repays a one-frame stall, so the timeline still reaches native
    for( bool dropFrame : { true, false } )
    {
        const SmokeRun run = simulateSmokePlay( 25.0, 7.5, 500.0, dropFrame, true, { 0.6, 0.6, 0.6, 0.6, 2.6 } );
        ASSERT_TRUE( run.timelineFpsAfterFirstPresent() >= 23.5 );
        ASSERT_TRUE( run.timelineFpsAfterFirstPresent() <= kGateCeilingFps );
    }
}

TEST(PlaybackNativePaceThroughput, AFirstFrameWaitLowersTheWholeRunRateNotThePacedRate)
{
    // the hub's model (a 32 ms renderer, the 8 ms poll) on dd15567b's guard reaches native once frames flow; given
    // r5's 3.75 s first frame, the smoke's whole-run timeline_fps reads ~21 all the same. (This model cuts the first
    // present's tick to one frame, so it has no catch-up: it says nothing about r5's own timeline.)
    const SmokeRun run = simulateSmokePlay( 32.0, 7.5, 3745.0, true, true );
    ASSERT_TRUE( run.timelineFps() > 20.5 && run.timelineFps() < 21.3 );
    ASSERT_TRUE( run.timelineFpsAfterFirstPresent() >= 23.5 );
    ASSERT_TRUE( run.timelineAtFirstPresent <= 2 );
    ASSERT_TRUE( std::fabs( 599.0 * 1000.0 / 28544.867 - 20.985 ) < 0.001 ); // r5's whole-run timeline_fps
}

TEST(PlaybackNativePaceThroughput, TheR5TimelineWasBelowNativeAfterTheFirstPresent)
{
    // UM r5 (de9842cc), contact-sheet sidecars (elapsed_ms, display_frame): (3670, 0) (6256, 125) (10423, 223)
    // (14637, 310) (18760, 393) (22936, 481); the Play stopped at slider 599, summary elapsed_ms 28544.867,
    // first_present_ms 3752.904. 125 frames in the 50 presents after the first one is the catch-up for the wait;
    // from there the timeline ran at 1.06 frames per present.
    const double sidecarFps = 1000.0 * ( 481 - 125 ) / ( 22936 - 6256 ); // one clock, no offsets: 21.343
    ASSERT_TRUE( sidecarFps > 21.3 && sidecarFps < 21.4 );
    const double toStopFps = 1000.0 * ( 599 - 125 ) / ( 28544.867 - 6256 ); // the stop is on the summary clock: 21.27
    ASSERT_TRUE( toStopFps > 21.2 && toStopFps < 21.4 );
    ASSERT_TRUE( sidecarFps < kNativeFps * 0.9 && toStopFps < kNativeFps * 0.9 ); // 11 % under native, not at it

    // round 1 divided the WHOLE run's 599 frames by the post-first-present time: 24.16 reads native, but it counts
    // the catch-up. That is the number this test refuses to bless again.
    const double r5Elapsed = 28544.867, r5FirstPresent = 3752.904;
    const double wholeRunFramesOverPacedTime = playback_native_pace::fpsAfterFirstPresent( 599.0, r5Elapsed, r5FirstPresent, 500 );
    ASSERT_TRUE( wholeRunFramesOverPacedTime > 24.15 && wholeRunFramesOverPacedTime < 24.17 );
    // the receipt did not log the slider at the first present; any catch-up of at least the 64 frames the sidecars
    // bound it from below puts the paced rate where the sidecars put it, far under the 23.5 a native run clears
    for( int catchUp : { 64, 70, 76 } )
    {
        const double paced = playback_native_pace::fpsAfterFirstPresent(
            playback_native_pace::timelineFramesAfterFirstPresent( 599, catchUp ), r5Elapsed, r5FirstPresent, 500 );
        ASSERT_TRUE( paced > 21.0 && paced < 21.8 );
    }
    // the presented rate after the first present: 499 presents in 24.79 s = 20.1 fps, 1000 / 49.68
    ASSERT_TRUE( playback_native_pace::fpsAfterFirstPresent( 499.0, r5Elapsed, r5FirstPresent, 500 ) < 20.2 );
}

TEST(PlaybackNativePaceThroughput, TimelineFramesAfterFirstPresentExcludeTheCatchUp)
{
    ASSERT_EQ( 526, playback_native_pace::timelineFramesAfterFirstPresent( 599, 73 ) );
    ASSERT_EQ( 598, playback_native_pace::timelineFramesAfterFirstPresent( 599, 1 ) ); // a normal first step
    ASSERT_EQ( 599, playback_native_pace::timelineFramesAfterFirstPresent( 599, 0 ) );
    ASSERT_EQ( 0, playback_native_pace::timelineFramesAfterFirstPresent( 599, 599 ) );
    ASSERT_EQ( 0, playback_native_pace::timelineFramesAfterFirstPresent( 10, 599 ) ); // never negative
    // a 3 s wait repaid in one jump: the paced rate is the rate after it, not the run's frames over the paced time
    const double withJump = playback_native_pace::fpsAfterFirstPresent(
        playback_native_pace::timelineFramesAfterFirstPresent( 600, 72 ), 25000.0, 3000.0, 400 );
    ASSERT_TRUE( std::fabs( withJump - 24.0 ) < 1e-9 ); // 528 frames in 22 s
    ASSERT_TRUE( playback_native_pace::fpsAfterFirstPresent( 600.0, 25000.0, 3000.0, 400 ) > 27.0 ); // the old, inflated read
}

TEST(PlaybackNativePaceThroughput, ASlowRendererIsTheSameWithOrWithoutTheGuard)
{
    // r5's cycle (render_total 41.37 + UI 13.54 ms) and slower: the guard never binds, master to the frame
    const double cases[][2] = { { 41.37, 13.54 }, { 36.2, 13.54 }, { 45.0, 7.5 }, { 60.0, 0.0 } };
    for( bool dropFrame : { true, false } )
    {
        for( const auto & c : cases )
        {
            const SmokeRun guarded = simulateSmokePlay( c[0], c[1], 3745.0, dropFrame, true );
            const SmokeRun master = simulateSmokePlay( c[0], c[1], 3745.0, dropFrame, false );
            ASSERT_EQ( master.presented, guarded.presented );
            ASSERT_EQ( master.timelineDelta, guarded.timelineDelta );
            ASSERT_TRUE( std::fabs( master.elapsedMs - guarded.elapsedMs ) < 1e-6 );
            ASSERT_TRUE( guarded.presentedFpsAfterFirstPresent() < kNativeFps );
        }
    }
}

TEST(PlaybackNativePaceThroughput, FpsAfterFirstPresentNeedsAPacedInterval)
{
    ASSERT_TRUE( playback_native_pace::fpsAfterFirstPresent( 240.0, 11000.0, 1000.0, 241 ) == 24.0 );
    ASSERT_TRUE( playback_native_pace::fpsAfterFirstPresent( 240.0, 11000.0, 1000.0, 0 ) == 0.0 );  // nothing presented
    ASSERT_TRUE( playback_native_pace::fpsAfterFirstPresent( 240.0, 10000.0, 0.0, 1 ) == 24.0 ); // presented at 0 ms still counts
    ASSERT_TRUE( playback_native_pace::fpsAfterFirstPresent( 240.0, 1000.0, 1000.0, 1 ) == 0.0 );  // no interval after it
    ASSERT_TRUE( playback_native_pace::fpsAfterFirstPresent( 240.0, 900.0, 1000.0, 1 ) == 0.0 );
}

// ---- the play-start catch-up (PLAYBACK-STARTUP-CATCHUP-BURST-1) ---------------------------------------------
//
// Bachelor CUDA master c79b80c8 (fullscreen s4): Play armed the clock at its first tick and advanced to frame 1; no
// grant ran while frame 1 rendered (first_present_ms 1069.102); the next grant asked for the whole wait and the
// guard had banked it, so the timeline jumped 1 -> 25 (slip frame=25 size=23) and 23 of 599 frames were never shown.

namespace
{

struct StartupStep
{
    double nowMs;
    double requested;  // drop frame: fps x timeDiff / 1000
    bool present;      // a present of this Play is noted at nowMs, before the grant (drawFrameReady)
};

// The grants the drop-frame engine gets for \a steps on a guard that was reset at Play.
std::vector<double> grantsFor( const std::vector<StartupStep> & steps, bool legacy, double fps = kNativeFps )
{
    NativePaceGuard guard;
    guard.setStartupCatchupLegacy( legacy );
    guard.reset();
    std::vector<double> grants;
    for( const StartupStep & s : steps )
    {
        if( s.present ) guard.notePresent( s.nowMs, fps );
        grants.push_back( guard.grant( s.requested, s.nowMs, fps ) );
    }
    return grants;
}

// c79b80c8's shape: the Play tick at 0, frame 1 presented at firstPresentMs, the early advance on it asking for the
// whole wait (unshaped), then one present per frame period asking for one period, with a 150 ms mid-play stall.
std::vector<StartupStep> c79b80c8Steps( double firstPresentMs = 1069.102 )
{
    const double periodMs = 1000.0 / kNativeFps;
    std::vector<StartupStep> steps;
    steps.push_back( { 0.0, 3.0, false } );
    steps.push_back( { firstPresentMs, kNativeFps * firstPresentMs / 1000.0, true } );
    double t = firstPresentMs;
    for( int i = 0; i < 200; ++i )
    {
        const double gapMs = i == 120 ? 150.0 : periodMs;
        t += gapMs;
        steps.push_back( { t, kNativeFps * gapMs / 1000.0, true } );
    }
    return steps;
}

} // namespace

TEST(PlaybackStartupCatchup, ALongFirstWaitBanksNoMoreThanOneFrame)
{
    NativePaceGuard guard;
    guard.reset();
    ASSERT_TRUE(guard.awaitingFirstPresent());
    ASSERT_TRUE(guard.grant(3.0, 0.0, kNativeFps) == 1.0); // the Play tick arms with one frame, as before
    // no grant runs while the first frame renders: polling the credit there is what the burst would have spent
    for (double t : {100.0, 500.0, 1069.102, 3753.0})
    {
        ASSERT_TRUE(guard.grant(0.0, t, kNativeFps) == 0.0);
        ASSERT_TRUE(guard.creditFrames() <= kMaxCarryFrames + 1e-12);
    }
    guard.notePresent(3753.0, kNativeFps);
    ASSERT_FALSE(guard.awaitingFirstPresent());
    ASSERT_TRUE(guard.creditFrames() <= kMaxCarryFrames + 1e-12);
    // the early advance on the first present asks for the whole 3.75 s wait (90 frames): it gets the carried frame
    ASSERT_TRUE(guard.grant(90.0, 3753.0, kNativeFps) <= kMaxCarryFrames + 1e-12);
}

TEST(PlaybackStartupCatchup, AStallInsideTheFirstPresentIsNotOwedEither)
{
    // r3 venue legs (Bachelor CUDA fullscreen-s4): Play at 0, the early advance on frame 0's ready at 300 ms, then
    // the first draw (render-thread present setup + audio start) blocks the GUI thread until 1073 ms; the next
    // tick follows at 1081 ms and asks for the whole 1.08 s (25.9 frames).
    const double earlyAdvanceMs = 300.0, presentEndMs = 1073.0, nextTickMs = 1081.0, askedFrames = 25.9;
    NativePaceGuard atPresentEnd;
    atPresentEnd.reset();
    atPresentEnd.grant(1.0, 0.0, kNativeFps);
    ASSERT_TRUE(atPresentEnd.grant(7.0, earlyAdvanceMs, kNativeFps) <= kMaxCarryFrames + 1e-12);
    atPresentEnd.notePresent(presentEndMs, kNativeFps);
    ASSERT_FALSE(atPresentEnd.awaitingFirstPresent());
    // the clock starts at the end of the present: the next tick advances the carried frame plus 8 ms, no jump
    ASSERT_TRUE(atPresentEnd.grant(askedFrames, nextTickMs, kNativeFps) < kMaxCarryFrames + 0.2);
    // started before the draw instead (the first r1 wiring), the stall is banked and repaid as one jump
    NativePaceGuard beforeDraw;
    beforeDraw.reset();
    beforeDraw.grant(1.0, 0.0, kNativeFps);
    beforeDraw.notePresent(earlyAdvanceMs, kNativeFps);
    ASSERT_TRUE(beforeDraw.grant(askedFrames, nextTickMs, kNativeFps) > 18.0);
}

TEST(PlaybackStartupCatchup, TheFirstPresentNoLongerRepaysTheWaitWithAJump)
{
    const std::vector<StartupStep> steps = c79b80c8Steps();
    const std::vector<double> legacy = grantsFor(steps, true);
    const std::vector<double> head = grantsFor(steps, false);
    // legacy: the early advance on the first present jumps the whole wait (25.6 frames: 1 -> 26)
    ASSERT_TRUE(legacy[1] > 25.0 && legacy[1] < 26.0);
    // head: it advances at most the carried frame, so nothing is skipped
    ASSERT_TRUE(head[1] <= kMaxCarryFrames + 1e-12);
    ASSERT_EQ(0, playback_native_pace::skippedFrames(1.0, 1.0 + head[1]));
    ASSERT_EQ(24, playback_native_pace::skippedFrames(1.0, 1.0 + legacy[1]));
}

TEST(PlaybackStartupCatchup, MidPlayLatenessStillGrantsDropsAsBefore)
{
    // after the first present the two clocks hold the same credit, so every later grant -- the 150 ms stall's
    // 3.6-frame drop included -- is legacy's to the bit
    const std::vector<StartupStep> steps = c79b80c8Steps(30.0); // a first wait under one frame banks nothing extra
    const std::vector<double> legacy = grantsFor(steps, true);
    const std::vector<double> head = grantsFor(steps, false);
    ASSERT_EQ(legacy.size(), head.size());
    for (size_t i = 0; i < head.size(); ++i) ASSERT_TRUE(head[i] == legacy[i]);
    // and with c79b80c8's real wait, everything after the first present's own advance matches as well
    const std::vector<StartupStep> slow = c79b80c8Steps();
    const std::vector<double> legacySlow = grantsFor(slow, true);
    const std::vector<double> headSlow = grantsFor(slow, false);
    for (size_t i = 3; i < headSlow.size(); ++i) ASSERT_TRUE(std::fabs(headSlow[i] - legacySlow[i]) < 1e-9);
    const double stall = headSlow[2 + 120];
    ASSERT_TRUE(std::fabs(stall - kNativeFps * 150.0 / 1000.0) < 1e-9); // the mid-play stall drops 3.6 frames
}

TEST(PlaybackStartupCatchup, TheLegacyKillSwitchReproducesTheOldGuardExactly)
{
    // the old guard never waited for a present: a guard never reset holds nothing back, so it IS the old guard
    const std::vector<StartupStep> steps = c79b80c8Steps();
    NativePaceGuard old;
    std::vector<double> oldGrants;
    for (const StartupStep & s : steps) oldGrants.push_back(old.grant(s.requested, s.nowMs, kNativeFps));
    const std::vector<double> legacy = grantsFor(steps, true);
    ASSERT_EQ(oldGrants.size(), legacy.size());
    for (size_t i = 0; i < legacy.size(); ++i) ASSERT_TRUE(legacy[i] == oldGrants[i]);
    // every-frame mode never had the burst (spend() keeps one frame after its first grant): head differs from legacy
    // by at most that one carried frame
    NativePaceGuard legacyWhole;
    legacyWhole.setStartupCatchupLegacy(true);
    legacyWhole.reset();
    NativePaceGuard headWhole;
    headWhole.reset();
    ASSERT_TRUE(legacyWhole.grantWholeFrame(0.0, kNativeFps) && headWhole.grantWholeFrame(0.0, kNativeFps));
    headWhole.notePresent(1069.102, kNativeFps);
    legacyWhole.notePresent(1069.102, kNativeFps);
    int legacyRun = 0, headRun = 0;
    for (int i = 0; i < 30; ++i) // ticks 8 ms apart right after the present
    {
        legacyRun += legacyWhole.grantWholeFrame(1069.102 + 8.0 * i, kNativeFps) ? 1 : 0;
        headRun += headWhole.grantWholeFrame(1069.102 + 8.0 * i, kNativeFps) ? 1 : 0;
    }
    ASSERT_TRUE(legacyRun - headRun >= 0 && legacyRun - headRun <= 1);
    ASSERT_TRUE(legacyRun <= 8); // ~232 ms at native: 5.6 owed plus the carried frames
}

TEST(PlaybackStartupCatchup, APresentBeforeTheClockArmsIsNotTheFirstFrame)
{
    NativePaceGuard guard;
    guard.reset();
    guard.notePresent(0.0, kNativeFps); // a frame from before this Play's first tick
    ASSERT_TRUE(guard.awaitingFirstPresent());
    ASSERT_TRUE(guard.grant(1.0, 10.0, kNativeFps) == 1.0);
    ASSERT_TRUE(guard.grant(30.0, 1010.0, kNativeFps) <= kMaxCarryFrames + 1e-12); // still held back
    guard.notePresent(1010.0, kNativeFps);
    ASSERT_FALSE(guard.awaitingFirstPresent());
    // an unknown pace leaves the request alone and still ends the wait
    NativePaceGuard unknown;
    unknown.reset();
    unknown.grant(1.0, 0.0, 24.0);
    unknown.notePresent(500.0, 0.0);
    ASSERT_FALSE(unknown.awaitingFirstPresent());
}

TEST(PlaybackStartupCatchup, PlayStopAndRestartWaitForTheirOwnFirstPresent)
{
    // every Play (and the Play-stop reset) re-arms the same way; a Loop wrap is not a reset, so it never waits
    NativePaceGuard guard;
    guard.reset();
    guard.grant(1.0, 0.0, kNativeFps);
    guard.notePresent(500.0, kNativeFps);
    ASSERT_TRUE(guard.grantLoopWrap(600.0, kNativeFps));
    ASSERT_FALSE(guard.awaitingFirstPresent());
    guard.reset(); // Play again
    ASSERT_TRUE(guard.awaitingFirstPresent());
    ASSERT_TRUE(guard.grant(1.0, 10000.0, kNativeFps) == 1.0);
    ASSERT_TRUE(guard.grant(40.0, 11000.0, kNativeFps) <= kMaxCarryFrames + 1e-12);
}

TEST(PlaybackStartupCatchup, SkippedFramesCountsOnlyTheFramesJumpedPast)
{
    ASSERT_EQ(0, playback_native_pace::skippedFrames(1.0, 2.0));
    ASSERT_EQ(0, playback_native_pace::skippedFrames(1.4, 2.3));
    ASSERT_EQ(0, playback_native_pace::skippedFrames(1.0, 1.9)); // a hold
    ASSERT_EQ(0, playback_native_pace::skippedFrames(25.0, 3.0)); // back (never a skip)
    ASSERT_EQ(23, playback_native_pace::skippedFrames(1.0, 25.0)); // c79b80c8's slip
    ASSERT_EQ(1, playback_native_pace::skippedFrames(2.97, 4.6));
}

// ---- CUDA-HEADROOM-1: MLVAPP_PLAYBACK_UNPACED hands the guard a pace of 0 (automation only) ----------------

TEST(PlaybackUnpaced, GuardPaceFpsIsThePaceUnlessUnpaced)
{
    ASSERT_NEAR(23.976, playback_native_pace::guardPaceFps(23.976, false), 1e-12);
    ASSERT_NEAR(0.0, playback_native_pace::guardPaceFps(23.976, true), 1e-12);
}

TEST(PlaybackUnpaced, AnUnpacedGuardGrantsEveryWholeFrameAtOneInstant)
{
    NativePaceGuard unpaced;
    unpaced.reset();
    for (int i = 0; i < 50; ++i)
        ASSERT_TRUE(unpaced.grantWholeFrame(1000.0, playback_native_pace::guardPaceFps(kNativeFps, true)));
    NativePaceGuard paced;
    paced.reset();
    ASSERT_TRUE(paced.grantWholeFrame(1000.0, playback_native_pace::guardPaceFps(kNativeFps, false)));
    ASSERT_FALSE(paced.grantWholeFrame(1000.0, playback_native_pace::guardPaceFps(kNativeFps, false)));
}

// ---- wiring: MainWindow.cpp needs a full GUI build, so its source is read as text --------------------------

namespace
{

QString mainWindowSource()
{
    const QString path = repo_file_path(QStringLiteral("platform/qt/MainWindow.cpp"));
    ASSERT_FALSE(path.isEmpty());
    QFile file(path);
    ASSERT_TRUE(file.open(QIODevice::ReadOnly | QIODevice::Text));
    QTextStream stream(&file);
    return stream.readAll();
}

QString bodyBetween(const QString & source, const QString & signature, const QString & nextSignature)
{
    const int at = source.indexOf(signature);
    const int next = source.indexOf(nextSignature, at);
    if (at < 0 || next <= at) return QString();
    return source.mid(at, next - at);
}

} // namespace

TEST(PlaybackNativePaceWiring, EveryEngineAdvanceGoesThroughThePaceGuard)
{
    const QString source = mainWindowSource();
    const QString handling = bodyBetween(source, QStringLiteral("void MainWindow::playbackHandling(int timeDiff)"),
                                         QStringLiteral("void MainWindow::showPerformanceProfilingDialog"));
    ASSERT_FALSE(handling.isEmpty());
    // every-frame mode holds unless a whole frame is owed, BEFORE it moves the slider
    const int whole = handling.indexOf(QStringLiteral(
        "if( !m_playbackPaceGuard.grantWholeFrame( paceNowMs, playbackPaceGuardFps() ) ) return;"));
    const int normalAdvance = handling.indexOf(QStringLiteral(
        "ui->horizontalSliderPosition->setValue( ui->horizontalSliderPosition->value() + 1 );"));
    ASSERT_TRUE(whole >= 0);
    ASSERT_TRUE(normalAdvance > whole);
    // the loop wrap to cut-in (either mode) spends a whole frame BEFORE it is counted or moves the slider
    const int wrapGate = handling.indexOf(QStringLiteral(
        "if( !m_playbackPaceGuard.grantLoopWrap( paceNowMs, playbackPaceGuardFps() ) ) return;"));
    const int wrapCounted = handling.indexOf(QStringLiteral("m_playbackWrapRecorder.noteEngineWrap("));
    const int wrapMove = handling.indexOf(QStringLiteral("ui->horizontalSliderPosition->setValue( cutInFrame );"));
    const int loopBranch = handling.indexOf(QStringLiteral("if( ui->actionLoop->isChecked() )"));
    ASSERT_TRUE(loopBranch >= 0);
    ASSERT_TRUE(wrapGate > loopBranch);
    ASSERT_TRUE(wrapCounted > wrapGate);
    ASSERT_TRUE(wrapMove > wrapGate);
    ASSERT_TRUE(handling.indexOf(QStringLiteral("const double paceNowMs = mlv_stage_timing_now() * 1000.0;")) < wrapGate);
    // drop-frame mode advances by the GRANTED share, never the raw fps x timeDiff
    // (PLAYBACK-FPS-METER-MONOTONIC-CLOCK-1 r6, sol r5 S1: that request is taken through the finite-request helper)
    // PLAYBACK-AV-SYNC-CONTINUOUS-1 (deliberate re-pin): the A/V drift catch-up joins that request INSIDE the grant
    ASSERT_TRUE(handling.contains(QStringLiteral(
        "m_playbackPaceGuard.grant( playback_av_sync::withCatchUp( playback_fps_meter::dropFrameRequestFrames( getPlaybackFramerate(), timeDiff ), playbackConformActive() ? 0.0 : m_avSync.takeCatchUpFrames(), playback_fps_meter::kMaxTickFrames ), paceNowMs, playbackPaceGuardFps() ),")));
    ASSERT_FALSE(handling.contains(QStringLiteral("m_newPosDropMode, getPlaybackFramerate() * (double)timeDiff / 1000.0,")));
    ASSERT_FALSE(handling.contains(QStringLiteral("m_newPosDropMode, getFramerate() * (double)timeDiff / 1000.0,")));
    ASSERT_TRUE(handling.contains(QStringLiteral("const double paceNowMs = mlv_stage_timing_now() * 1000.0;")));
    ASSERT_TRUE(handling.contains(QStringLiteral("m_playbackPaceGuard.reset();"))); // paused: re-arm at next Play

    const QString timer = bodyBetween(source, QStringLiteral("void MainWindow::timerFrameEvent( bool predictivePlaybackAdvance )"),
                                      QStringLiteral("void MainWindow::timerEvent(QTimerEvent *t)"));
    ASSERT_FALSE(timer.isEmpty());
    ASSERT_TRUE(timer.contains(QStringLiteral("playback_native_pace::shapedTickTimeDiffMs( timeDiff, getPlaybackFramerate(), predictivePlaybackAdvance,")));
    ASSERT_FALSE(timer.contains(QStringLiteral("timeDiff = targetFrameMsCeil;"))); // the shaping lives in one place

    const QString toggled = bodyBetween(source, QStringLiteral("void MainWindow::on_actionPlay_toggled(bool checked)"),
                                        QStringLiteral("MainWindow::checkPlayableWindow("));
    ASSERT_FALSE(toggled.isEmpty());
    ASSERT_TRUE(toggled.contains(QStringLiteral("m_playbackPaceGuard.reset();")));
}

TEST(PlaybackNativePaceWiring, TheSmokeReportsThePacedRatesBesideTheWholeRun)
{
    const QString source = mainWindowSource();
    const int summary = source.indexOf(QStringLiteral("\"playback_smoke.summary session=%1 reason=%2 elapsed_ms=%3 \""));
    const int pace = source.indexOf(QStringLiteral(
        "\"playback_smoke.pace_summary session=%1 first_present_ms=%2 paced_elapsed_ms=%3 \""));
    const int gpu = source.indexOf(QStringLiteral("\"playback_smoke.gpu_summary session=%1 cpu_frames=%2 \""));
    ASSERT_TRUE(summary >= 0);
    ASSERT_TRUE(pace > summary);
    ASSERT_TRUE(gpu > pace);
    const QString line = source.mid(pace, gpu - pace);
    ASSERT_TRUE(line.contains(QStringLiteral(
        "\"timeline_fps_after_first_present=%4 presented_fps_after_first_present=%5 pace_fps=%6 \"\n"
        "               \"first_present_catchup_frames=%7\" )")));
    ASSERT_TRUE(line.contains(QStringLiteral(".arg( m_playbackSmokePresentedFrames > 0 ? elapsedMs - m_playbackSmokeFirstPresentMs : 0.0, 0, 'f', 3 )")));
    // BOTH rates take the elapsed time, the first-present time and the presented count, in that order, each from
    // its own call: a call that swaps or drops the first-present time reads the whole run
    ASSERT_TRUE(line.contains(QStringLiteral(
        ".arg( playback_native_pace::fpsAfterFirstPresent(\n"
        "                         playback_native_pace::timelineFramesAfterFirstPresent( timelineDeltaAbs, m_playbackSmokeFirstPresentTimelineDeltaAbs ),\n"
        "                         elapsedMs, m_playbackSmokeFirstPresentMs, m_playbackSmokePresentedFrames ), 0, 'f', 3 )")));
    ASSERT_TRUE(line.contains(QStringLiteral(
        ".arg( playback_native_pace::fpsAfterFirstPresent(\n"
        "                         qMax( 0, m_playbackSmokePresentedFrames - 1 ),\n"
        "                         elapsedMs, m_playbackSmokeFirstPresentMs, m_playbackSmokePresentedFrames ), 0, 'f', 3 )")));
    ASSERT_EQ(2, line.count(QStringLiteral("elapsedMs, m_playbackSmokeFirstPresentMs, m_playbackSmokePresentedFrames ), 0, 'f', 3 )")));
    ASSERT_EQ(2, line.count(QStringLiteral("playback_native_pace::fpsAfterFirstPresent(")));
    ASSERT_TRUE(line.contains(QStringLiteral(
        ".arg( m_playPaceFps, 0, 'f', 3 )\n"
        "               .arg( m_playbackSmokeFirstPresentTimelineDeltaAbs );")));
}

TEST(PlaybackNativePaceWiring, TheFirstPresentStartsThePaceClockWhenItsPresentEnds)
{
    const QString source = mainWindowSource();
    const QString note = QStringLiteral(
        "m_playbackPaceGuard.notePresent( mlv_stage_timing_now() * 1000.0, playbackPaceGuardFps() );");
    // r3 venue legs (Bachelor CUDA): the first draw blocks the GUI thread ~1 s, so a clock started at the top of
    // drawFrameReady banked the stall and repaid it as one 23-frame jump. It starts where the present is done.
    ASSERT_EQ(1, source.count(note));
    const QString present = bodyBetween(source, QStringLiteral("void MainWindow::presentPlaybackPreparedFrame("),
                                        QStringLiteral("void MainWindow::computeDisplaySceneGeometry("));
    ASSERT_FALSE(present.isEmpty());
    // after finishPresentedFrame returns: the first frame's finish (first-present stamp, audio start) blocks the
    // GUI thread ~0.6 s more on Bachelor CUDA, and a clock started before it repaid that as a 15-frame jump
    const int finish = present.indexOf(QStringLiteral("    finishPresentedFrame( display_frame,"));
    const int noteAt = present.indexOf(note);
    const int busy = present.lastIndexOf(QStringLiteral(
        "    m_frameStillDrawing = renderThreadBusyForPlaybackAdvance( currentPlaybackAdvanceTarget() );"));
    ASSERT_TRUE(finish >= 0);
    ASSERT_TRUE(noteAt > finish);
    ASSERT_TRUE(busy > noteAt);
    // the kill switch is read once and handed to the guard; the slip histogram owes the time since Play only then
    ASSERT_TRUE(source.contains(QStringLiteral(
        "static const bool requested = environmentFlagEnabled( \"MLVAPP_PLAYBACK_STARTUP_CATCHUP_LEGACY\" );")));
    ASSERT_TRUE(source.contains(QStringLiteral(
        "m_playbackPaceGuard.setStartupCatchupLegacy( mlvappPlaybackStartupCatchupLegacyRequested() );")));
    ASSERT_TRUE(source.contains(QStringLiteral(
        "    if( mlvappPlaybackStartupCatchupLegacyRequested() )\n"
        "        m_playbackSlipHistogram.setPlayStart( m_playbackSmokeStartTime * 1000.0 );")));
    // one line per play session, after pace_summary
    const int pace = source.indexOf(QStringLiteral("\"playback_smoke.pace_summary session=%1"));
    const int startup = source.indexOf(QStringLiteral(
        "\"playback_smoke.startup_catchup session=%1 startup_wait_ms=%2 startup_catchup_frames=%3 \""));
    ASSERT_TRUE(pace >= 0);
    ASSERT_TRUE(startup > pace);
    ASSERT_TRUE(source.contains(QStringLiteral("    m_playbackSmokeStartupSkippedFrames = 0;\n")));
}

TEST(PlaybackUnpacedWiring, ReadOnceAndHonouredOnlyInAutomation)
{
    const QString source = mainWindowSource();
    // read once, from a static, and nowhere else
    ASSERT_EQ(1, source.count(QStringLiteral("MLVAPP_PLAYBACK_UNPACED")));
    ASSERT_EQ(1, source.count(QStringLiteral(
        "static const bool requested = environmentFlagEnabled( \"MLVAPP_PLAYBACK_UNPACED\" );")));
    // the interactive app never honours it: the gate needs the automation pacing isolation
    ASSERT_EQ(1, source.count(QStringLiteral(
        "return playback_native_pace::guardPaceFps( getPlaybackFramerate(), m_automationPacingIsolated && mlvappPlaybackUnpacedRequested() );")));
    // the helper is only the guard's pace argument: the loop wrap, every-frame, drop-frame grant and present note
    ASSERT_EQ(1, source.count(QStringLiteral("if( !m_playbackPaceGuard.grantLoopWrap( paceNowMs, playbackPaceGuardFps() ) ) return;")));
    ASSERT_EQ(1, source.count(QStringLiteral("if( !m_playbackPaceGuard.grantWholeFrame( paceNowMs, playbackPaceGuardFps() ) ) return;")));
    // PLAYBACK-AV-SYNC-CONTINUOUS-1 (deliberate re-pin): the grant's request carries the A/V drift catch-up
    ASSERT_EQ(1, source.count(QStringLiteral(
        "m_playbackPaceGuard.grant( playback_av_sync::withCatchUp( playback_fps_meter::dropFrameRequestFrames( getPlaybackFramerate(), timeDiff ), playbackConformActive() ? 0.0 : m_avSync.takeCatchUpFrames(), playback_fps_meter::kMaxTickFrames ), paceNowMs, playbackPaceGuardFps() ),")));
    ASSERT_EQ(1, source.count(QStringLiteral("m_playbackPaceGuard.notePresent( mlv_stage_timing_now() * 1000.0, playbackPaceGuardFps() );")));
    // HFR-NATIVE-M16-1457-GUI-PRESENT-CADENCE-1: the due wake (arm and re-arm) reads the same pace, and only hands it to the guard's
    // msUntilCredit -- never unpaced (the arm refuses a pace that is not positive)
    ASSERT_EQ(2, source.count(QStringLiteral("const double paceFps = playbackPaceGuardFps();")));
    ASSERT_EQ(2, source.count(QStringLiteral("if( !( paceFps > 0.0 ) || !m_playbackPaceGuard.armed()")));
    ASSERT_EQ(2, source.count(QStringLiteral("m_playbackPaceGuard.msUntilCredit( framesNeeded, ")));
    // the four calls, the due wake's two, and (PLAYBACK-AV-SYNC-CONTINUOUS-1, deliberate re-pin 6 -> 7) the A/V drift
    // check's eligibility, which only reads whether the pace is positive (an unpaced guard is no catch-up ceiling)
    ASSERT_EQ(7, source.count(QStringLiteral("playbackPaceGuardFps()")));
    ASSERT_EQ(1, source.count(QStringLiteral("e.paced = playbackPaceGuardFps() > 0.0;")));
    ASSERT_EQ(1, source.count(QStringLiteral("double MainWindow::playbackPaceGuardFps( void )")));
}

TEST(PlaybackUnpacedWiring, TheMeasuredLoopChecksItsStopInBoundedSlicesOnlyWhenUnpaced)
{
    const QString source = mainWindowSource();
    const QString sliced = QStringLiteral(
        "        if( m_automationPacingIsolated && mlvappPlaybackUnpacedRequested() )\n"
        "            qApp->processEvents( QEventLoop::AllEvents, 5 );\n"
        "        else\n"
        "            qApp->processEvents( QEventLoop::AllEvents );\n");
    ASSERT_EQ(1, source.count(sliced));
    // it is the measured Play's loop: right before the stress switch and the measured stop check
    const int at = source.indexOf(sliced);
    const int stress = source.indexOf(QStringLiteral("        if( options.exerciseClipLifecycleStress\n         && !stressAttempted"), at);
    const int measured = source.indexOf(QStringLiteral("measuredState = programmaticPlayState( playbackClock.elapsed(), measuredSafetyMs );"), at);
    ASSERT_TRUE(stress > at);
    ASSERT_TRUE(measured > stress);
    ASSERT_TRUE(stress - at < 600);
    // and the engine holds once the required frames are consumed, before any advance path (the loop wrap included)
    const QString handling = bodyBetween(source, QStringLiteral("void MainWindow::playbackHandling(int timeDiff)"),
                                         QStringLiteral("void MainWindow::showPerformanceProfilingDialog"));
    // REFERENCE-FRAME-PRESENTED-COUNT-LOOP-EXIT-1 r8 fix 1 (adversary A1 on 77fa2218): a pinned capture holds one frame later, on
    // its identity frame start + N (pinnedUnpacedHoldReached); an unpinned run holds exactly as before
    // CPU-S1-FS-PLAY-FREEZE-940MS-2 r18 (deliberate re-pin): both holds come from measuredPlayHold(), which the draw decision asks too.
    // Its rows are in PlaybackMeasuredHold.TheOneAnswerIsTheTwoHoldsPlaybackHandlingAsked.
    const QString hold = QStringLiteral("if( measuredHold == playback_frame_range::MeasuredHold::Unpaced ) return;");
    ASSERT_EQ(1, source.count(hold));
    const int holdAt = handling.indexOf(hold);
    ASSERT_TRUE(holdAt > handling.indexOf(QStringLiteral("const bool paceGuardArmedBeforeTick = m_playbackPaceGuard.armed();")));
    ASSERT_TRUE(holdAt < handling.indexOf(QStringLiteral("m_playbackPaceGuard.grantLoopWrap(")));
}

// GUI-SMOKE-PACED-STOP-STARVATION-1: on a paced run the measured loop's dispatch can starve its stop check across the required
// frame (Bachelor receipts 8bcdb433 / c7948b18 played 2859 frames of a 1499-frame window), so the engine holds a paced unpinned
// Play there -- only while the measured loop is armed for the open session, before every advance path, and through no pace-guard
// call. The loop arms it once, before its for( ;; ), never on a stress run; it disarms after the loop and at the session's finish.
TEST(PlaybackUnpacedWiring, APacedPlayHoldsAtItsRequiredFramesOnlyWhileTheMeasuredLoopIsArmed)
{
    const QString source = mainWindowSource();
    const QString handling = bodyBetween(source, QStringLiteral("void MainWindow::playbackHandling(int timeDiff)"),
                                         QStringLiteral("void MainWindow::showPerformanceProfilingDialog"));
    ASSERT_FALSE(handling.isEmpty());
    // CPU-S1-FS-PLAY-FREEZE-940MS-2 r18 (deliberate re-pin): the armed test and the two holds are functions the draw decision asks too
    const QString pacedHold = QStringLiteral(
        "        const bool pacedHoldArmed = pacedMeasuredHoldArmed();\n"
        "        const playback_frame_range::MeasuredHold measuredHold = measuredPlayHold();\n"
        "        if( measuredHold == playback_frame_range::MeasuredHold::Paced )\n"
        "        {\n"
        "            notePacedMeasuredHold();\n"
        "            return;\n"
        "        }\n");
    ASSERT_EQ(1, source.count(pacedHold));
    ASSERT_EQ(1, source.count(QStringLiteral(
        "    return m_pacedMeasuredHoldSession != 0 && m_playbackSmokeActive && m_pacedMeasuredHoldSession == m_playbackSmokeSessionId;\n")));
    ASSERT_EQ(1, source.count(QStringLiteral(
        "    return playback_frame_range::measuredHoldReached( m_automationPacingIsolated, mlvappPlaybackUnpacedRequested(), pacedMeasuredHoldArmed(),\n"
        "        m_playbackSmokeTargetPresentedFrames, m_sourceAdvance.consumed(), m_playRequiredSourceFrames );\n")));
    ASSERT_EQ(1, source.count(QStringLiteral("playback_frame_range::measuredHoldReached(")));
    ASSERT_EQ(0, source.count(QStringLiteral("playback_frame_range::pacedMeasuredHoldReached(")));
    const int pacedAt = handling.indexOf(pacedHold);
    const int armedBefore = handling.indexOf(QStringLiteral("const bool paceGuardArmedBeforeTick = m_playbackPaceGuard.armed();"));
    const int unpacedComment = handling.indexOf(QStringLiteral("// CUDA-HEADROOM-1: unpaced, present -> early advance"));
    ASSERT_TRUE(armedBefore >= 0);
    ASSERT_TRUE(pacedAt > armedBefore);
    ASSERT_TRUE(unpacedComment > pacedAt);
    // r2 (hub ruling; r1 adversary A1 / A2 on 21b6d81e): no millisecond cap -- timeDiff is not rewritten. Right after the hold the
    // same armed scope is read once, outside the CUDA-HEADROOM-1 region...
    ASSERT_FALSE(source.contains(QStringLiteral("pacedMeasuredHoldTickMs")));
    ASSERT_EQ(0, handling.count(QRegularExpression(QStringLiteral("\\btimeDiff\\s*=(?!=)"))));
    const QString clampScope = QStringLiteral(
        "        const bool pacedHoldClampArmed = playback_frame_range::pacedMeasuredHoldApplies( m_automationPacingIsolated,\n"
        "                mlvappPlaybackUnpacedRequested(), pacedHoldArmed, m_playbackSmokeTargetPresentedFrames, m_playRequiredSourceFrames );\n");
    ASSERT_EQ(1, source.count(clampScope));
    ASSERT_EQ(1, source.count(QStringLiteral("playback_frame_range::pacedMeasuredHoldApplies(")));
    const int capAt = handling.indexOf(clampScope);
    ASSERT_TRUE(capAt > pacedAt);
    ASSERT_TRUE(unpacedComment > capAt);
    // ...and inside it the drop-frame tick's advanced position is clamped in frames, guarded by that scope (a strict no-op when it
    // does not apply), right after advanceDropFrameTick and before the position is stored or fed to the counter. The only other
    // line touched in the region is the tick result losing its const.
    // r6 (the fork/master merge of #905): the clamp reads the tick start the counter reads (correctedStart), and a landing it moves is
    // applied through pacedMeasuredHoldLandTick, which moves the tick's appliedFrames with it (#905's grant)
    const QString clamp = QStringLiteral(
        "                if( pacedHoldClampArmed )\n"
        "                {\n"
        "                    const double pacedLanding = playback_frame_range::pacedMeasuredHoldLanding( dropFrameTick.correctedStart, dropFrameTick,\n"
        "                        m_sourceAdvance.highWater, m_sourceAdvance.consumed(), m_playRequiredSourceFrames );\n"
        "                    playback_frame_range::pacedMeasuredHoldLandTick( dropFrameTick, pacedLanding );\n"
        "                }\n");
    ASSERT_EQ(1, source.count(clamp));
    // r3 (hub ruling HUB-TICK 20261127T1152Z, adversary A1 on 8b386cb9): the landing reads the counter's real high-water mark, the
    // ONE reviewed .highWater read in playbackHandling (app_play_scan.py pins it as that call's third argument); the only other
    // .highWater read in MainWindow is the conform line's engine_target in finishPlaybackSmokeTelemetry
    ASSERT_EQ(1, handling.count(QRegularExpression(QStringLiteral("\\bm_sourceAdvance\\s*\\.\\s*highWater\\b"))));
    ASSERT_EQ(2, source.count(QRegularExpression(QStringLiteral("\\bm_sourceAdvance\\s*\\.\\s*highWater\\b"))));
    ASSERT_EQ(0, handling.count(QStringLiteral("m_sourceAdvance.startFrame")));
    ASSERT_EQ(1, source.count(QStringLiteral("playback_frame_range::pacedMeasuredHoldLanding(")));
    ASSERT_EQ(2, handling.count(QStringLiteral("pacedHoldClampArmed")));
    ASSERT_EQ(0, handling.count(QStringLiteral("dropFrameTick.position =")));
    ASSERT_EQ(0, handling.count(QStringLiteral("dropFrameTick.appliedFrames =")));
    ASSERT_EQ(1, source.count(QStringLiteral("playback_frame_range::pacedMeasuredHoldLandTick(")));
    ASSERT_EQ(0, source.count(QStringLiteral("sourcePositionBeforeDropTick")));
    const int clampAt = handling.indexOf(clamp);
    const int advanceAt = handling.indexOf(QStringLiteral("playback_frame_range::advanceDropFrameTick("));
    ASSERT_TRUE(advanceAt > unpacedComment);
    ASSERT_TRUE(clampAt > advanceAt);
    const int grantedAt = handling.indexOf(QStringLiteral("const double grantedDropFrames = dropFrameTick.appliedFrames;"));
    const int storedAt = handling.indexOf(QStringLiteral("m_newPosDropMode = dropFrameTick.position;"));
    const int counterAt = handling.indexOf(QStringLiteral("m_sourceAdvance.noteEngineTick( dropFrameTick.correctedStart, dropFrameTick.position, dropFrameLapped );"));
    ASSERT_TRUE(grantedAt > clampAt);
    ASSERT_TRUE(storedAt > clampAt);
    ASSERT_TRUE(counterAt > clampAt);
    ASSERT_EQ(0, handling.mid(clampAt, clamp.size()).count(QStringLiteral("m_playbackPaceGuard")));
    // the hold and its record touch no pace guard: no pace read, no grant
    const QString holdSpan = handling.mid(armedBefore, unpacedComment - armedBefore);
    ASSERT_EQ(0, holdSpan.count(QStringLiteral("playbackPaceGuardFps()")));
    ASSERT_EQ(0, holdSpan.count(QStringLiteral("m_playbackPaceGuard.grant")));
    const QString note = bodyBetween(source, QStringLiteral("void MainWindow::notePacedMeasuredHold( void )"),
                                     QStringLiteral("static double guiHopWaitClockNow( void )"));
    ASSERT_FALSE(note.isEmpty());
    ASSERT_EQ(0, note.count(QStringLiteral("m_playbackPaceGuard")));
    ASSERT_EQ(0, note.count(QStringLiteral("playbackPaceGuardFps")));
    ASSERT_TRUE(note.contains(QStringLiteral("const double now = mlv_stage_timing_now();")));

    // the arm: assigned non-zero once in the whole source, in runGuiPlaybackSmoke, right before the measured loop
    const QString smoke = bodyBetween(source, QStringLiteral("int MainWindow::runGuiPlaybackSmoke(const GuiPlaybackSmokeOptions & options)"),
                                      QStringLiteral("bool MainWindow::importNewMlv(QString fileName)"));
    ASSERT_FALSE(smoke.isEmpty());
    const QString arm = QStringLiteral(
        "    m_pacedMeasuredHoldSession = ( options.exerciseClipLifecycleStress || !m_playbackSmokeActive ) ? 0 : m_playbackSmokeSessionId;\n"
        "    playback_frame_range::PlayStopState measuredState = playback_frame_range::PlayStopState::Continue;\n"
        "    for( ;; )\n");
    ASSERT_EQ(1, source.count(arm));
    ASSERT_EQ(1, smoke.count(arm));
    ASSERT_EQ(1, source.count(QStringLiteral("m_pacedMeasuredHoldSession = ( options.exerciseClipLifecycleStress")));
    // every other assignment clears it: right after the loop, and at the finish
    ASSERT_EQ(3, source.count(QRegularExpression(QStringLiteral("m_pacedMeasuredHoldSession\\s*=(?!=)"))));
    ASSERT_EQ(2, source.count(QStringLiteral("m_pacedMeasuredHoldSession = 0;")));
    ASSERT_EQ(1, smoke.count(QStringLiteral("for( ;; )")));
    const QString loopExit = QStringLiteral(
        "        waitGuiThreadForSmokeEvents( 10 );\n"
        "    }\n"
        "    m_pacedMeasuredHoldSession = 0;\n"
        "    endMeasuredDispatchLoop();\n"
        "    const qint64 playedMs = playbackClock.elapsed();\n");
    ASSERT_EQ(1, smoke.count(loopExit));
    ASSERT_TRUE(smoke.indexOf(loopExit) > smoke.indexOf(arm));
    const QString finish = bodyBetween(source, QStringLiteral("void MainWindow::finishPlaybackSmokeTelemetry( const char *reason )"),
                                       QStringLiteral("bool MainWindow::primePlaybackCacheOnPlayStart( void )"));
    ASSERT_FALSE(finish.isEmpty());
    const int finishClear = finish.indexOf(QStringLiteral("    m_pacedMeasuredHoldSession = 0;"));
    const int inactive = finish.indexOf(QStringLiteral("    m_playbackSmokeActive = false;\n"));
    ASSERT_TRUE(finishClear > 0);
    ASSERT_TRUE(inactive > finishClear);
    ASSERT_TRUE(inactive - finishClear < 500);

    // the loop-top dispatch and the event wait are timed by site, one short call on each side, and the stop-check slice is unchanged
    const QString sliced = QStringLiteral(
        "        const MeasuredDispatchInFlight outer = measuredDispatchBegin( MeasuredDispatchLoopTop );   // STOP-STARVATION-1\n"
        "        if( m_automationPacingIsolated && mlvappPlaybackUnpacedRequested() )\n"
        "            qApp->processEvents( QEventLoop::AllEvents, 5 );\n"
        "        else\n"
        "            qApp->processEvents( QEventLoop::AllEvents );\n"
        "        measuredDispatchEnd( outer );\n");
    ASSERT_EQ(1, smoke.count(sliced));
    ASSERT_TRUE(source.contains(QStringLiteral(
        "    const MeasuredDispatchInFlight outerDispatch = measuredDispatchBegin( MeasuredDispatchEventWait );   // STOP-STARVATION-1\n"
        "    qApp->processEvents( QEventLoop::AllEvents | QEventLoop::WaitForMoreEvents );\n"
        "    measuredDispatchEnd( outerDispatch );\n")));
    ASSERT_EQ(2, source.count(QStringLiteral("measuredDispatchBegin( MeasuredDispatch")));

    // one new line per session, after pace_unpaced and before pace_summary, printed whatever the pacing; the summary is untouched
    const int unpacedLine = source.indexOf(QStringLiteral("\"playback_smoke.pace_unpaced session=%1"));
    const int dispatchLine = source.indexOf(QStringLiteral(
        "\"playback_smoke.measured_dispatch session=%1 loop_top_calls=%2 loop_top_max_ms=%3 event_wait_calls=%4 \"\n"
        "                   \"event_wait_max_ms=%5 in_flight_site_at_finish=%6 in_flight_ms_at_finish=%7 paced_hold_armed=%8 \"\n"
        "                   \"paced_hold_engaged=%9 hold_site_at_engage=%10 hold_in_flight_ms_at_engage=%11 hold_engaged_at_ms=%12 \"\n"
        "                   \"held_ms=%13 held_ticks=%14 consumed_at_loop_exit=%15 required=%16\""));
    const int paceLine = source.indexOf(QStringLiteral("\"playback_smoke.pace_summary session=%1"));
    ASSERT_TRUE(unpacedLine > 0);
    ASSERT_TRUE(dispatchLine > unpacedLine);
    ASSERT_TRUE(paceLine > dispatchLine);
    ASSERT_EQ(1, source.count(QStringLiteral("playback_smoke.measured_dispatch")));
    // not inside the unpaced-only block: the brace that closes it comes before the line
    const int unpacedGate = source.lastIndexOf(QStringLiteral("    if( mlvappPlaybackUnpacedRequested() )\n"), unpacedLine);
    ASSERT_TRUE(unpacedGate > 0);
    ASSERT_TRUE(source.indexOf(QStringLiteral("\n    }\n"), unpacedLine) < dispatchLine);
    ASSERT_EQ(1, source.count(QStringLiteral(".arg( automationRunNonce() );")));
}

TEST(PlaybackUnpacedWiring, NoGuardCallIsStillPacedByGetFramerate)
{
    const QString source = mainWindowSource();
    const QRegularExpression pacedByFramerate(QStringLiteral(
        "m_playbackPaceGuard\\.(grant|grantWholeFrame|grantLoopWrap|notePresent)\\([^;\\n]*,\\s*getFramerate\\(\\)\\s*\\)"));
    ASSERT_FALSE(pacedByFramerate.match(source).hasMatch());
}

TEST(PlaybackUnpacedWiring, OneDisclosureLineAfterTheSummaryAndOnlyWhenRequested)
{
    const QString source = mainWindowSource();
    const int summary = source.indexOf(QStringLiteral("\"playback_smoke.summary session=%1 reason=%2 elapsed_ms=%3 \""));
    const QString gate = QStringLiteral("    if( mlvappPlaybackUnpacedRequested() )\n");
    const int line = source.indexOf(QStringLiteral(
        "\"playback_smoke.pace_unpaced session=%1 active=%2 drop_frame=%3 run_nonce=%4\""));
    const int pace = source.indexOf(QStringLiteral("\"playback_smoke.pace_summary session=%1"));
    ASSERT_TRUE(summary >= 0);
    ASSERT_TRUE(line > summary);
    ASSERT_TRUE(pace > line);
    ASSERT_EQ(1, source.count(QStringLiteral("playback_smoke.pace_unpaced")));
    const int gateAt = source.lastIndexOf(gate, line);
    ASSERT_TRUE(gateAt > summary);
    ASSERT_TRUE(line - gateAt < 200);
    ASSERT_TRUE(source.mid(gateAt, line - gateAt).contains(QStringLiteral(
        "const QString unpacedRunNonce = automationRunNonce();")));
    ASSERT_TRUE(source.mid(line, 600).contains(QStringLiteral(
        ".arg( bool01( m_automationPacingIsolated ) )\n"
        "                   .arg( bool01( ui->actionDropFrameMode->isChecked() ) )\n"
        "                   .arg( unpacedRunNonce );")));
    // the summary's run-nonce .arg is a pinned stop statement (tools/repo_hygiene/app_play_scan.py): it must stay the
    // only one in finishPlaybackSmokeTelemetry, so this line never repeats it (the count includes comments)
    ASSERT_EQ(1, source.count(QStringLiteral(".arg( automationRunNonce() );")));
}

TEST(PlaybackNativePaceWiring, TheFirstPresentsCatchUpIsSampledAfterItsAdvanceAndNotPaced)
{
    const QString source = mainWindowSource();
    // sampled where the first present is recorded: drawFrameReady runs the first present's early advance before
    // notePlaybackSmokePresentedFrame, so the catch-up is already in the slider
    const int firstPresent = source.indexOf(QStringLiteral("        m_playbackSmokeFirstPresentMs = elapsedMs;\n"));
    ASSERT_TRUE(firstPresent >= 0);
    const int sample = source.indexOf(QStringLiteral(
        "        m_playbackSmokeFirstPresentTimelineDeltaAbs =\n"
        "            qAbs( m_playbackSlipHistogram.timelineTravel( ui->horizontalSliderPosition->value() ) );"), firstPresent);
    ASSERT_TRUE(sample > firstPresent);
    ASSERT_TRUE(sample - firstPresent < 1200);
    ASSERT_TRUE(source.mid(firstPresent - 200, 200).contains(QStringLiteral("else")));
    // forgotten at every Play start
    ASSERT_TRUE(source.contains(QStringLiteral(
        "    m_playbackSmokeFirstPresentMs = 0.0;\n"
        "    m_playbackSmokeFirstPresentTimelineDeltaAbs = 0;\n")));
}

// ---- HFR-NATIVE-M16-1457-GUI-PRESENT-CADENCE-1: wake the paced advance at its due time, not the next poll tick ----
//
// Measured on Bachelor CUDA (paced M16-1457 native 59.94, s2/s4; PRESENT-TRACE-LEGS-1 r1): the first poll tick after a
// present lands 10.77 ms (fullscreen) / 14.92 ms (windowed) p50 after presentPlaybackPreparedFrame returns, never 8 ms
// or less. The shown frame was ready 2.4-2.5 ms after the present, the tick -> draw-start hand-off is 1.3 ms, and the
// GUI draw is 9.2 ms (s2) / 7.4 ms (s4). Cycle = tick wait + 1.3 + draw > 16.68 ms, so drop-frame steps over a frame.
// The sim below models exactly that schedule: the CUDA early advance at draw start, a poll whose first tick after a
// present lands tickLagMs later (then every tickLagMs), and -- when dueWake is on -- a one-shot wake at the guard's
// msUntilCredit( framesToNextWholeFrame ) + 0.25 ms slack + 0..1.5 ms jitter, with the poll kept as the fallback.

using playback_native_pace::framesToNextWholeFrame;

namespace
{

struct CadenceRun
{
    int presented = 0;
    double sourceAdvanced = 0.0;
    double wallMs = 0.0;
    int wakesFired = 0;
    double presentedFps() const { return presented * 1000.0 / wallMs; }
    double timelineFps() const { return sourceAdvanced * 1000.0 / wallMs; }
    double ratio() const { return presented / ( sourceAdvanced > 0.0 ? sourceAdvanced : 1.0 ); }
};

CadenceRun simulateCudaPresentCadence( double fps, double drawMs, double tickLagMs, bool dueWake,
                                       double wallMs = 25000.0 )
{
    constexpr double kHandoffMs = 1.3;  // tick -> frameReady -> drawFrameReady -> draw start
    constexpr double kReadyLagMs = 2.5; // the next frame is rendered (lookahead) this long after a present ends
    constexpr double kSlackMs = 0.25;
    NativePaceGuard guard;
    guard.setStartupCatchupLegacy( false );
    guard.reset();
    CadenceRun run;
    double position = 0.0;
    long lastDrawn = 0;
    double lastTime = 0.0;
    unsigned jitterState = 12345u;
    const auto jitterMs = [&]()
    {
        jitterState = jitterState * 1103515245u + 12345u;
        return 1.5 * static_cast<double>( ( jitterState >> 8 ) & 0xFFFFu ) / 65535.0;
    };
    // the measured draw is a p50: each present's draw varies +-1 ms around it (a fixed draw lets the early advance's
    // own frame changes hide most skips, which the venue legs do not show)
    unsigned drawState = 777u;
    const auto drawThisPresentMs = [&]()
    {
        drawState = drawState * 1664525u + 1013904223u;
        return drawMs + 2.0 * ( static_cast<double>( ( drawState >> 8 ) & 0xFFFFu ) / 65535.0 - 0.5 );
    };
    // one timerFrameEvent( predictive ) at t; true when it moved to a new frame (a draw is dispatched)
    const auto advance = [&]( double t, bool predictive )
    {
        const int timeDiff = shapedTickTimeDiffMs( static_cast<int>( t - lastTime ), fps, predictive, true, false );
        const double granted = guard.grant( fps * timeDiff / 1000.0, t, fps );
        position += granted;
        run.sourceAdvanced += granted;
        lastTime = t;
        const long frame = static_cast<long>( position ); // the slider's frame: setValue truncates (adversary r1 A2)
        if( frame == lastDrawn ) return false; // the duplicate-present guard
        lastDrawn = frame;
        return true;
    };
    // the first frame: drawn at 0, so the clock is armed and the first present ends after one draw
    guard.grant( 0.0, 0.0, fps );
    double drawStart = 0.0;
    while( true )
    {
        // draw start: the CUDA texture route's early advance (drawFrameReady -> timerFrameEvent( true ))
        const bool earlyMoved = advance( drawStart, true );
        const double presentEnd = drawStart + drawThisPresentMs();
        if( presentEnd > wallMs ) break;
        ++run.presented;
        guard.notePresent( presentEnd, fps );
        if( earlyMoved )
        {
            // the early advance already asked for the next frame: it presents as soon as it is ready
            drawStart = presentEnd + kReadyLagMs + kHandoffMs;
            continue;
        }
        // the next advance opportunity: the poll tick, or the due wake (armed at present end), whichever is first
        double nextTick = presentEnd + tickLagMs;
        double wakeAt = -1.0;
        int rearms = 0;
        if( dueWake )
        {
            const double due = guard.msUntilCredit( framesToNextWholeFrame( position ), presentEnd, fps );
            if( due < 1.0e6 ) wakeAt = presentEnd + due + kSlackMs + jitterMs();
        }
        double advancedAt = -1.0;
        while( advancedAt < 0.0 )
        {
            const bool wakeFirst = wakeAt >= 0.0 && wakeAt <= nextTick;
            const double t = wakeFirst ? wakeAt : nextTick;
            if( t > wallMs ) break;
            if( wakeFirst ) ++run.wakesFired;
            if( advance( t, wakeFirst ) )
            {
                advancedAt = t;
                break;
            }
            if( wakeFirst )
            {
                wakeAt = -1.0;
                if( rearms < 2 )
                {
                    ++rearms;
                    const double due = guard.msUntilCredit( framesToNextWholeFrame( position ), t, fps );
                    if( due < 1.0e6 ) wakeAt = t + due + kSlackMs + jitterMs();
                }
            }
            else
            {
                nextTick += tickLagMs;
            }
        }
        if( advancedAt < 0.0 ) break;
        const double readyAt = presentEnd + kReadyLagMs;
        drawStart = ( advancedAt > readyAt ? advancedAt : readyAt ) + kHandoffMs;
    }
    run.wallMs = wallMs;
    return run;
}

constexpr double kHfrFps = 60000.0 / 1001.0; // 59.94

bool timelineAtOrUnderNative( const CadenceRun & run, double fps )
{
    return run.timelineFps() <= fps * 1.001 + kMaxCarryFrames * 1000.0 / run.wallMs;
}

} // namespace

TEST(PlaybackDueWake, MsUntilCreditIsZeroWhenUnpacedUnarmedOrAlreadyCovered)
{
    NativePaceGuard guard;
    ASSERT_TRUE(guard.msUntilCredit(1.0, 100.0, kHfrFps) == 0.0);   // never armed
    guard.grant(0.0, 0.0, kHfrFps);                                // armed, credit 1 (carry)
    ASSERT_TRUE(guard.msUntilCredit(1.0, 0.0, 0.0) == 0.0);        // unpaced
    ASSERT_TRUE(guard.msUntilCredit(1.0, 0.0, -1.0) == 0.0);
    ASSERT_TRUE(guard.msUntilCredit(1.0, 0.0, kHfrFps) == 0.0);    // the carry already covers a whole frame
    guard.grant(1.0, 0.0, kHfrFps);                                // spend it: credit 0
    ASSERT_TRUE(guard.msUntilCredit(0.5, 1000.0 * 0.6 / kHfrFps, kHfrFps) == 0.0); // 0.6 accrued covers 0.5
}

TEST(PlaybackDueWake, MsUntilCreditIsExactForAMidPeriodCredit)
{
    for( const double fps : { kHfrFps, kNativeFps } )
    {
        NativePaceGuard guard;
        guard.grant(0.0, 0.0, fps);
        guard.grant(1.0, 0.0, fps);                       // credit 0 at t=0
        const double period = 1000.0 / fps;
        const double now = 0.3 * period;                  // 0.3 frame accrued, not yet granted
        const double due = guard.msUntilCredit(1.0, now, fps);
        ASSERT_TRUE(std::fabs(due - 0.7 * period) < 1e-9);
        const double dueHalf = guard.msUntilCredit(0.45, now, fps);
        ASSERT_TRUE(std::fabs(dueHalf - 0.15 * period) < 1e-9);
        // read-only: asking twice gives the same answer and grants nothing
        ASSERT_TRUE(std::fabs(guard.msUntilCredit(1.0, now, fps) - due) < 1e-12);
        ASSERT_TRUE(guard.creditFrames() == 0.0);
        // and the guard grants the whole frame exactly at now + due
        ASSERT_TRUE(guard.grantWholeFrame(now + due + 1e-9, fps));
    }
}

TEST(PlaybackDueWake, MsUntilCreditRespectsTheFirstPresentCarryCap)
{
    NativePaceGuard guard;
    guard.reset();                                    // awaiting this Play's first present
    guard.grant(0.0, 0.0, kHfrFps);                   // armed with the carry (1)
    guard.grant(0.75, 0.0, kHfrFps);                  // credit 0.25
    ASSERT_TRUE(guard.awaitingFirstPresent());
    const double period = 1000.0 / kHfrFps;
    ASSERT_TRUE(std::fabs(guard.msUntilCredit(1.0, 0.0, kHfrFps) - 0.75 * period) < 1e-9);
    // the credit never banks past the carry before the first present: more than the carry is due as soon as the
    // carry is (it can never be reached), and a long wait reads as covered, not as a negative or huge due
    ASSERT_TRUE(std::fabs(guard.msUntilCredit(3.0, 0.0, kHfrFps) - 0.75 * period) < 1e-9);
    ASSERT_TRUE(guard.msUntilCredit(3.0, 10000.0, kHfrFps) == 0.0);
}

TEST(PlaybackDueWake, AQueryBeforeTheClocksLastAccrualWaitsForThatInstantFirst)
{
    // adversary r1 A5: grant(1,100,60); notePresent(100,60); msUntilCredit(1,90,60). The guard accrues nothing until 100 ms,
    // so a whole frame is due at 100 + 16.667 ms, i.e. 26.667 ms after 90 -- not 16.667.
    NativePaceGuard guard;
    guard.grant(1.0, 100.0, 60.0);
    guard.notePresent(100.0, 60.0);
    ASSERT_TRUE(std::fabs(guard.msUntilCredit(1.0, 90.0, 60.0) - (10.0 + 1000.0 / 60.0)) < 1e-9);
    ASSERT_FALSE(guard.grantWholeFrame(90.0 + 1000.0 / 60.0, 60.0));
}

TEST(PlaybackDueWakeWiring, ATailTickThatDidNotReachANewFrameStillArmsTheWake)
{
    // adversary r1 A1 input: CPU route, drop frame, credit 0.9 at 1000 ms, position 10.2, slider 10, a non-predictive tail tick at
    // 1001 ms with timeDiff 1 advances only to 10.26 and dispatches no frame. The next frame then needs 0.74 <= 0.9 credit: due 0.
    NativePaceGuard guard;
    guard.grant(0.0, 0.0, 60.0);
    guard.grant(60.1, 1000.0, 60.0);                          // 61 frames accrued by 1000 ms: leaves the credit at 0.9
    ASSERT_TRUE(std::fabs(guard.creditFrames() - 0.9) < 1e-9);
    const double granted = guard.grant(60.0 * 1.0 / 1000.0, 1001.0, 60.0);   // the tail tick: 0.06 frame
    const double position = 10.2 + granted;
    ASSERT_EQ(10, static_cast<int>(position));                 // no new frame dispatched
    ASSERT_TRUE(guard.msUntilCredit(framesToNextWholeFrame(position), 1001.0, 60.0) == 0.0);
    // so the arm must not skip on "the tail tick ran": only a tail advance that reached a new frame has nothing left to wake for
    const QString source = mainWindowSource();
    ASSERT_EQ(0, source.count(QStringLiteral("m_playbackTailAdvanceRan")));
    ASSERT_EQ(1, source.count(QStringLiteral("if( !( dueMs > 0.0 ) && m_playbackTailAdvanceMovedFrame ) return;")));
    ASSERT_EQ(1, source.count(QStringLiteral(
        "m_playbackTailAdvanceMovedFrame = ui->horizontalSliderPosition->value() != tailAdvancePositionBefore;")));
    const int tail = source.indexOf(QStringLiteral(
        "m_playbackTailAdvanceMovedFrame = ui->horizontalSliderPosition->value() != tailAdvancePositionBefore;"));
    const int call = source.lastIndexOf(QStringLiteral("            timerFrameEvent();\n"), tail);
    ASSERT_TRUE(call > 0 && tail - call < 200);                // set right after the tail's own timerFrameEvent()
}

TEST(PlaybackDueWakeWiring, TheWakeHonoursTheStillDrawingFlagLikeThePollAndNeverRecomputesIt)
{
    // adversary r1 pass 2 A1 input: every-frame CPU playback, frame 10 requested (slider 10, stillDrawing true), the wake delivered
    // at 1017 ms before frame 10's queued ready notification. Recomputing the flag from the idle renderer read "not busy", granted
    // a frame and requested 11 over the unpresented 10. The poll tick keeps the flag, so the wake must too.
    const QString source = mainWindowSource();
    const int begin = source.indexOf(QStringLiteral("void MainWindow::onPlaybackDueWake( void )"));
    const int end = source.indexOf(QStringLiteral("void MainWindow::cancelPlaybackDueWake( void )"));
    ASSERT_TRUE(begin > 0 && end > begin);
    const QString body = source.mid(begin, end - begin);
    ASSERT_FALSE(body.contains(QStringLiteral("m_frameStillDrawing =")));
    ASSERT_FALSE(body.contains(QStringLiteral("renderThreadBusyForPlaybackAdvance")));
    // r3: the busy gate is the first branch of playbackDueWakeOutcome, fed the poll tick's own flag; busy leaves the advance pending
    const int gate = body.indexOf(QStringLiteral("playbackDueWakeOutcome( m_frameStillDrawing,"));
    const int advance = body.indexOf(QStringLiteral("timerFrameEvent( true );"));
    ASSERT_TRUE(gate > 0 && advance > gate);            // the busy gate comes before the advance
    ASSERT_TRUE(body.mid(gate, advance - gate).contains(
        QStringLiteral("if( playbackDueWakeOutcomeLeavesPendingAdvance( outcome ) ) m_playbackFrameAdvancePending = true;")));
    ASSERT_TRUE(playbackDueWakeOutcome(true, false, 10, 10) == PlaybackDueWakeOutcome::DeferBusy);
    ASSERT_TRUE(playbackDueWakeOutcome(true, true, 10, 11) == PlaybackDueWakeOutcome::DeferBusy);
    ASSERT_TRUE(playbackDueWakeOutcomeLeavesPendingAdvance(PlaybackDueWakeOutcome::DeferBusy));
}

TEST(PlaybackDueWakeWiring, TheSummaryReportsTheResolutionThePlayRanAt)
{
    // adversary r1 A4: endPlay() drops the raised resolution before finishPlaybackSmokeTelemetry() prints the line, so the line
    // reports what the wake ran on when it was armed, not what is left after Play stopped
    const QString source = mainWindowSource();
    ASSERT_EQ(1, source.count(QStringLiteral("m_playbackDueWakeHiRes = m_playbackDueWake->hiResActive();")));
    ASSERT_EQ(1, source.count(QStringLiteral(".arg( m_playbackDueWakeHiRes ? 1 : 0 )")));
}

TEST(PlaybackDueWake, FramesToNextWholeFrameCoversIntegerFractionalAndNearInteger)
{
    ASSERT_TRUE(framesToNextWholeFrame(0.0) == 1.0);
    ASSERT_TRUE(framesToNextWholeFrame(7.0) == 1.0);
    ASSERT_TRUE(std::fabs(framesToNextWholeFrame(7.25) - 0.75) < 1e-12);
    ASSERT_TRUE(std::fabs(framesToNextWholeFrame(7.999) - 0.001) < 1e-9);
    // adversary r1 A2: the boundary is the slider's, which TRUNCATES m_newPosDropMode (setValue / currentPlaybackAdvanceTarget's
    // static_cast<int>): 7.9999999999 shows frame 7 and is 1e-10 from frame 8, not a whole frame away
    ASSERT_TRUE(std::fabs(framesToNextWholeFrame(7.9999999999) - 1e-10) < 1e-9);
    for( double p = 0.0; p < 5.0; p += 0.037 )
    {
        const double need = framesToNextWholeFrame(p);
        ASSERT_TRUE(need > 0.0 && need <= 1.0 + 1e-9);
    }
    for( const double p : { 0.0, 0.5, 6.9999999999, 7.0, 7.0000000001, 7.9999999999, 41.25 } )
    {
        // advancing by exactly the helper's frames lands on the slider's next frame, never short of it and never past it
        const double need = framesToNextWholeFrame(p);
        ASSERT_EQ(static_cast<int>(p) + 1, static_cast<int>(p + need + 1e-12));
        ASSERT_EQ(static_cast<int>(p), static_cast<int>(p + need * 0.5));
    }
}

TEST(PlaybackDueWake, ThePollTickWaitReproducesTheMeasuredSkipShape)
{
    // RED observable: without the due wake the Bachelor schedule presents well under its timeline
    // (measured: timeline 59.4-59.7, presented 44-55)
    struct Cell { double drawMs; double tickLagMs; };
    for( const Cell c : { Cell{9.2, 10.7}, Cell{7.4, 10.7}, Cell{9.2, 15.6}, Cell{7.4, 15.6} } )
    {
        const CadenceRun poll = simulateCudaPresentCadence(kHfrFps, c.drawMs, c.tickLagMs, false);
        ASSERT_TRUE(poll.ratio() < 0.95);
        ASSERT_TRUE(poll.presentedFps() > 35.0 && poll.presentedFps() < 56.0);
        ASSERT_TRUE(poll.timelineFps() > 59.0);
        ASSERT_TRUE(timelineAtOrUnderNative(poll, kHfrFps));
    }
}

TEST(PlaybackDueWake, TheDueWakePresentsEveryTimelineFrameAndNeverOutrunsNative)
{
    struct Cell { double drawMs; double tickLagMs; };
    for( const Cell c : { Cell{9.2, 10.7}, Cell{7.4, 10.7}, Cell{9.2, 15.6}, Cell{7.4, 15.6} } )
    {
        const CadenceRun wake = simulateCudaPresentCadence(kHfrFps, c.drawMs, c.tickLagMs, true);
        ASSERT_TRUE(wake.ratio() >= 0.99);
        ASSERT_TRUE(wake.presentedFps() >= 59.0);
        ASSERT_TRUE(timelineAtOrUnderNative(wake, kHfrFps));
        ASSERT_TRUE(wake.wakesFired <= 3 * wake.presented);
        // windowed vs fullscreen: the poll grid no longer matters
        const CadenceRun fs = simulateCudaPresentCadence(kHfrFps, c.drawMs, 10.7, true);
        const CadenceRun win = simulateCudaPresentCadence(kHfrFps, c.drawMs, 15.6, true);
        ASSERT_TRUE(std::fabs(fs.presentedFps() - win.presentedFps()) <= 2.0);
    }
}

TEST(PlaybackDueWake, A23976ClipDoesNotRegress)
{
    for( const double tickLagMs : { 10.7, 15.6 } )
    {
        const CadenceRun poll = simulateCudaPresentCadence(kNativeFps, 7.4, tickLagMs, false);
        const CadenceRun wake = simulateCudaPresentCadence(kNativeFps, 7.4, tickLagMs, true);
        ASSERT_TRUE(wake.presentedFps() >= poll.presentedFps() - 0.3);
        ASSERT_TRUE(timelineAtOrUnderNative(wake, kNativeFps));
        ASSERT_TRUE(std::fabs(wake.timelineFps() - kNativeFps) < 0.1);
        ASSERT_TRUE(wake.wakesFired <= 3 * wake.presented);
    }
}