// PLAYBACK-BACHELOR-PRESENT-JITTER-1: the per-present slip histogram behind playback_smoke.slip_summary.
// Driven with an injected clock and no GUI: the timeline moves (noteTimelineMove, as playbackHandling does)
// and frames are presented (notePresent, as notePlaybackSmokePresentedFrame does), and the summary must
// count every lost frame once, at the present that skipped it, with one cause.
#include "../common/minitest.h"
#include "../common/repo_paths.h"

#include <QFile>
#include <QJsonObject>
#include <QRegularExpression>
#include <QString>
#include <QTextStream>

#include "../../platform/qt/GpuPresentTailWindow.h"
#include "../../platform/qt/GpuStorageConfirm.h"
#include "../../platform/qt/PlaybackNativePaceGuard.h"
#include "../../platform/qt/PlaybackSlipHistogram.h"
#include "../../platform/qt/PlaybackFrameRange.h"
#include "../../platform/qt/PresentSetupSampleReader.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

using playback_slip::AdvancePath;
using playback_slip::PresentSample;
using playback_slip::SlipClass;
using playback_slip::SlipHistogram;
using playback_slip::Summary;
using playback_slip::UpstreamStage;

namespace
{

constexpr double kNativeFps = 24000.0 / 1001.0; // 23.976
const double kPeriodMs = 1000.0 / kNativeFps;   // 41.708

long long cls( const Summary &s, SlipClass c ) { return s.classFrames[static_cast<int>( c )]; }

// Plays the clip like the drop-frame engine at native pace: each present shows frame k at t0 + k x period,
// and its early advance has already moved the timeline to k + 1.
struct Driver
{
    SlipHistogram h;
    int timeline = 0;
    double t0 = 1000.0;

    explicit Driver( int start = 0 )
    {
        h.reset( start, kNativeFps );
        timeline = start;
    }

    double at( int k ) const { return t0 + k * kPeriodMs; }

    void move( int pos, double ms, AdvancePath path = AdvancePath::DropTick )
    {
        h.noteTimelineMove( path, pos, ms, path == AdvancePath::Other ? 0.0 : pos - timeline, 0.0 );
        timeline = pos;
    }

    void present( int frame, double ms, double readyMs, double drawMs = 5.0, double decodeMs = 2.0 )
    {
        PresentSample s;
        s.displayFrame = frame;
        s.presentMs = ms;
        s.readyKnown = true;
        s.readyMs = readyMs;
        s.decodeMs = decodeMs;
        s.reconMs = 4.0;
        s.renderMs = 9.0;
        s.queueMs = 3.0;
        s.drawMs = drawMs;
        s.uiLatencyMs = 1.0;
        s.timelinePosition = timeline;
        s.lookaheadCovered = true;
        h.notePresent( s );
    }

    // Frames [from, to) presented on time: ready 10 ms before the present, timeline one ahead.
    void clean( int from, int to )
    {
        for( int k = from; k < to; ++k )
        {
            move( k + 1, at( k ) );
            present( k, at( k ), at( k ) - 10.0 );
        }
    }
};

} // namespace

TEST(PlaybackSlipHistogram, ACleanNativeSequenceHasNoSlips)
{
    Driver d;
    d.clean( 0, 600 );
    const Summary s = d.h.finish( d.at( 600 ), d.timeline );
    ASSERT_EQ( 600, s.presents );
    ASSERT_EQ( 0, s.slipEvents );
    ASSERT_EQ( 0LL, s.slipsTotal );
    ASSERT_EQ( 0, s.maxSlip );
    ASSERT_EQ( 599LL, s.histSlip[0] );
    ASSERT_EQ( 599LL, s.histInterval[0] ); // 41.7 ms <= 45
    ASSERT_EQ( 0, s.startupCatchupFrames );
    ASSERT_NEAR( kNativeFps, s.nativeEquivPresentedFps, 1e-9 );
    ASSERT_EQ( 600LL, s.advanceByPath[static_cast<int>( AdvancePath::DropTick )] );
    ASSERT_EQ( 0LL, s.advanceByPath[static_cast<int>( AdvancePath::Other )] );
}

TEST(PlaybackSlipHistogram, OneTwoFrameStepIsOneSlipInBucketOne)
{
    Driver d;
    d.clean( 0, 10 );
    // The timeline moves past 10 one period after frame 9 and past 11 a period later; frame 10's render
    // only lands after its deadline, so frame 11 is shown next: a 2-frame step, one lost frame.
    d.move( 11, d.at( 10 ) );
    d.move( 12, d.at( 11 ) );
    d.present( 11, d.at( 11 ) + 1.0, d.at( 11 ), 5.0, 30.0 );
    d.clean( 12, 20 );
    const Summary s = d.h.finish( d.at( 20 ), d.timeline );
    ASSERT_EQ( 1, s.slipEvents );
    ASSERT_EQ( 1LL, s.slipsTotal );
    ASSERT_EQ( 1, s.maxSlip );
    ASSERT_EQ( 1LL, s.histSlip[1] );
    ASSERT_EQ( 1LL, s.histInterval[3] ); // 84.4 ms: (83.4, 125]
    ASSERT_EQ( 1LL, cls( s, SlipClass::UpstreamLate ) );
    ASSERT_EQ( 0LL, cls( s, SlipClass::Gap ) );
    ASSERT_EQ( 1LL, s.upstreamStageFrames[static_cast<int>( UpstreamStage::Decode )] );
    ASSERT_TRUE( s.slipLines.size() == 1 );
    ASSERT_EQ( 11, s.slipLines[0].frame );
    ASSERT_TRUE( s.slipLines[0].sub == UpstreamStage::Decode );
    ASSERT_TRUE( s.maxIntervalClass == SlipClass::UpstreamLate );
    ASSERT_EQ( 11, s.maxIntervalFrame );
}

TEST(PlaybackSlipHistogram, A300MsIntervalIsAGap)
{
    Driver d;
    d.clean( 0, 10 );
    const double t = d.at( 9 ) + 300.0;
    d.move( 17, t );
    d.present( 16, t, t - 1.0 );
    const Summary s = d.h.finish( t + 100.0, d.timeline );
    ASSERT_EQ( 6LL, s.slipsTotal );
    ASSERT_EQ( 6LL, cls( s, SlipClass::Gap ) );
    ASSERT_EQ( 1LL, s.histInterval[5] );
    ASSERT_EQ( 1LL, s.histSlip[4] );
    ASSERT_NEAR( 300.0, s.maxIntervalMs, 1e-9 );
    ASSERT_TRUE( s.maxIntervalClass == SlipClass::Gap );
    ASSERT_NEAR( 0.0, s.nonCaptureNonGapPer1000, 1e-12 );
}

TEST(PlaybackSlipHistogram, AnIntervalWithAGrabIsCapture)
{
    Driver d;
    d.clean( 0, 10 );
    d.h.noteGrab( 48.0 ); // the grab after frame 9's present, inside the 9 -> 11 interval
    d.move( 12, d.at( 11 ) );
    d.present( 11, d.at( 11 ), d.at( 11 ) - 2.0 );
    d.clean( 12, 14 );
    const Summary s = d.h.finish( d.at( 14 ), d.timeline );
    ASSERT_EQ( 1LL, cls( s, SlipClass::Capture ) );
    ASSERT_EQ( 1, s.grabs );
    ASSERT_NEAR( 48.0, s.grabMsTotal, 1e-12 );
    ASSERT_NEAR( 48.0, s.slipLines[0].grabMs, 1e-12 );
    ASSERT_NEAR( 0.0, s.nonCapturePer1000, 1e-12 );
    // the grab is charged once: the next interval has none
    ASSERT_EQ( 1, s.slipEvents );
}

TEST(PlaybackSlipHistogram, FirstPresentAndStartupCatchupAreNeverSlips)
{
    Driver d;
    // 1.4 s wait for the first frame: the first present shows frame 5, and its early advance repays the wait
    // by jumping the timeline to 40. The next present shows frame 40: 34 frames passed, all catch-up.
    const double first = d.t0 + 1400.0;
    d.move( 40, first );
    d.present( 5, first, first - 1.0 );
    d.move( 41, first + kPeriodMs );
    d.present( 40, first + kPeriodMs, first + kPeriodMs - 5.0 );
    for( int k = 41; k < 60; ++k )
    {
        const double ms = first + ( k - 39 ) * kPeriodMs;
        d.move( k + 1, ms );
        d.present( k, ms, ms - 5.0 );
    }
    const Summary s = d.h.finish( first + 21 * kPeriodMs, d.timeline );
    ASSERT_EQ( 0LL, s.slipsTotal );
    ASSERT_EQ( 0, s.slipEvents );
    ASSERT_EQ( 5 + 34, s.startupCatchupFrames );
    ASSERT_EQ( 40, s.timelineDeltaAtFirstPresent );
    ASSERT_EQ( 20, s.timelineFramesAfterFirst );
}

TEST(PlaybackSlipHistogram, ALoopWrapIsNotASlip)
{
    Driver d( 925 );
    for( int k = 925; k < 935; ++k )
    {
        d.move( k + 1, d.at( k - 925 ) );
        d.present( k, d.at( k - 925 ), d.at( k - 925 ) - 5.0 );
    }
    d.move( 0, d.at( 10 ), AdvancePath::LoopWrap );
    d.move( 1, d.at( 10 ) );
    d.present( 0, d.at( 10 ), d.at( 10 ) - 5.0 );
    d.move( 2, d.at( 11 ) );
    d.present( 1, d.at( 11 ), d.at( 11 ) - 5.0 );
    const Summary s = d.h.finish( d.at( 12 ), d.timeline );
    ASSERT_EQ( 1, s.wraps );
    ASSERT_EQ( 0LL, s.slipsTotal );
    ASSERT_EQ( 0, s.maxSlip );
    ASSERT_EQ( -935LL, s.advanceByPath[static_cast<int>( AdvancePath::LoopWrap )] );
}

TEST(PlaybackSlipHistogram, IntervalBucketEdgesAreExact)
{
    using playback_slip::presentIntervalBucket;
    ASSERT_EQ( 0, presentIntervalBucket( 0.0 ) );
    ASSERT_EQ( 0, presentIntervalBucket( 45.0 ) );
    ASSERT_EQ( 1, presentIntervalBucket( 45.001 ) );
    ASSERT_EQ( 1, presentIntervalBucket( 62.5 ) );
    ASSERT_EQ( 2, presentIntervalBucket( 62.501 ) );
    ASSERT_EQ( 2, presentIntervalBucket( 83.4 ) );
    ASSERT_EQ( 3, presentIntervalBucket( 83.401 ) );
    ASSERT_EQ( 3, presentIntervalBucket( 125.0 ) );
    ASSERT_EQ( 4, presentIntervalBucket( 125.001 ) );
    ASSERT_EQ( 4, presentIntervalBucket( 250.0 ) );
    ASSERT_EQ( 5, presentIntervalBucket( 250.001 ) );
    using playback_slip::slipSizeBucket;
    ASSERT_EQ( 0, slipSizeBucket( 0 ) );
    ASSERT_EQ( 1, slipSizeBucket( 1 ) );
    ASSERT_EQ( 3, slipSizeBucket( 3 ) );
    ASSERT_EQ( 4, slipSizeBucket( 4 ) );
    ASSERT_EQ( 4, slipSizeBucket( 7 ) );
    ASSERT_EQ( 5, slipSizeBucket( 8 ) );
    // 250 ms exactly is a GAP (>= 250) although it is the last edge of bucket 4.
    Driver d;
    d.clean( 0, 3 );
    const double t = d.at( 2 ) + 250.0;
    d.move( 6, t );
    d.present( 5, t, t - 1.0 );
    const Summary s = d.h.finish( t, d.timeline );
    ASSERT_EQ( 2LL, cls( s, SlipClass::Gap ) );
    ASSERT_EQ( 1LL, s.histInterval[4] );
}

TEST(PlaybackSlipHistogram, PerSlipLinesStopAt64)
{
    Driver d;
    int frame = 0;
    double ms = d.t0;
    for( int i = 0; i < 100; ++i )
    {
        d.move( frame + 1, ms );
        d.present( frame, ms, ms - 5.0 );
        frame += 2; // every present skips one
        ms += 2.0 * kPeriodMs;
    }
    const Summary s = d.h.finish( ms, d.timeline );
    ASSERT_EQ( 99, s.slipEvents );
    ASSERT_EQ( 99LL, s.slipsTotal );
    ASSERT_TRUE( s.slipLines.size() == static_cast<size_t>( playback_slip::kMaxSlipLines ) );
    ASSERT_EQ( 64, playback_slip::kMaxSlipLines );
}

TEST(PlaybackSlipHistogram, ReadyBeforeTheDeadlineButPresentedLateIsGuiLate)
{
    Driver d;
    d.clean( 0, 10 );
    // Frame 11 was ready 5 ms after frame 9's present -- long before frame 10's deadline -- but the GUI thread
    // only got to it two periods later.
    d.move( 11, d.at( 10 ) );
    d.move( 12, d.at( 11 ) );
    d.present( 11, d.at( 11 ) + 1.0, d.at( 9 ) + 5.0 );
    const Summary s = d.h.finish( d.at( 12 ), d.timeline );
    ASSERT_EQ( 1LL, cls( s, SlipClass::GuiLate ) );
    ASSERT_EQ( 0LL, cls( s, SlipClass::UpstreamLate ) );
}

TEST(PlaybackSlipHistogram, TwoTimelineFramesInOnePeriodIsClock)
{
    Driver d;
    d.clean( 0, 10 );
    // The timeline steps past 10 and 11 at once, one period after frame 9; frame 11 was ready in time and
    // drawn at once.
    d.move( 12, d.at( 10 ) );
    d.present( 11, d.at( 10 ), d.at( 10 ) - 2.0 );
    const Summary s = d.h.finish( d.at( 11 ), d.timeline );
    ASSERT_EQ( 1LL, cls( s, SlipClass::Clock ) );
    ASSERT_EQ( 1LL, s.slipsTotal );
}

TEST(PlaybackSlipHistogram, TimelinePathsAddUpAndUnexplainedTravelIsOther)
{
    Driver d;
    d.clean( 0, 100 );
    d.move( 130, d.at( 100 ), AdvancePath::Other ); // a slider move no engine path made
    const Summary s = d.h.finish( d.at( 101 ), d.timeline + 5 ); // and 5 frames nobody reported
    ASSERT_EQ( 100LL, s.advanceByPath[static_cast<int>( AdvancePath::DropTick )] );
    ASSERT_EQ( 35LL, s.advanceByPath[static_cast<int>( AdvancePath::Other )] );
    ASSERT_NEAR( 100.0, s.paceGuardGrantedFrames, 1e-9 );
    ASSERT_NEAR( 99.0, s.paceGuardGrantedAfterFirstFrames, 1e-9 );
}

TEST(PlaybackSlipHistogram, RatesAfterTheFirstPresent)
{
    // 598 timeline frames in 23.66 s after the first present (the r1b b-cin-head5-cuda1 shape) with 547
    // further presents: the histogram reports the same rates as pace_summary, plus the native-equivalent rate.
    SlipHistogram h;
    h.reset( 0, kNativeFps );
    h.noteTimelineMove( AdvancePath::DropTick, 1, 1427.0, 1.0, 0.0 );
    PresentSample first;
    first.displayFrame = 0;
    first.presentMs = 1427.0;
    first.timelinePosition = 1;
    h.notePresent( first );
    double ms = 1427.0;
    int frame = 0;
    for( int i = 1; i <= 547; ++i )
    {
        ms = 1427.0 + i * ( 23660.0 / 548.0 );
        frame = ( i * 598 ) / 548;
        h.noteTimelineMove( AdvancePath::DropTick, frame + 1, ms, 1.0, 0.0 );
        PresentSample p;
        p.displayFrame = frame;
        p.presentMs = ms;
        p.timelinePosition = frame + 1;
        h.notePresent( p );
    }
    const Summary s = h.finish( 1427.0 + 23660.0, 599 );
    ASSERT_EQ( 598, s.timelineFramesAfterFirst );
    ASSERT_NEAR( 598.0 * 1000.0 / 23660.0, s.timelineAfterFirstFps, 1e-9 );
    ASSERT_NEAR( 547.0 * 1000.0 / 23660.0, s.presentedAfterFirstFps, 1e-9 );
    ASSERT_NEAR( kNativeFps * 547.0 / 598.0, s.nativeEquivPresentedFps, 1e-9 );
}

namespace
{

// The drop-frame engine as playbackHandling runs it: an 8 ms poll asking for elapsed x pace, plus a predictive
// whole-frame request on every present of a renderer that takes renderMs. resetEveryTick models a guard that is
// re-armed mid-session (the leak the lead check exists to expose).
Summary guardedRun( double renderMs, bool resetEveryTick )
{
    SlipHistogram h;
    h.reset( 0, kNativeFps );
    playback_native_pace::NativePaceGuard guard;
    double position = 0.0;
    double lastTickMs = 0.0;
    double nextPresentMs = renderMs;
    for( double t = 0.0; t < 25000.0; t += 8.0 )
    {
        double request = kNativeFps * ( t - lastTickMs ) / 1000.0;
        if( t >= nextPresentMs )
        {
            request = std::max( request, 1.0 ); // the predictive advance asks for a whole frame
            nextPresentMs = t + renderMs;
        }
        lastTickMs = t;
        if( resetEveryTick ) guard.reset();
        const bool armedBefore = guard.armed();
        const double granted = guard.grant( request, t, kNativeFps );
        position += granted;
        h.noteTimelineMove( AdvancePath::DropTick, static_cast<int>( position ), t, granted, guard.creditFrames(),
                            kNativeFps, !armedBefore );
    }
    return h.finish( 25000.0, static_cast<int>( position ) );
}

} // namespace

TEST(PlaybackSlipHistogram, AGuardedRunNeverLeadsTheGuardCeiling)
{
    const Summary fast = guardedRun( 9.0, false );
    ASSERT_TRUE( fast.paceGuardMaxLeadFrames <= 1e-9 );
    ASSERT_EQ( 1, fast.paceGuardRearms );   // the arm at the first grant only
    ASSERT_NEAR( kNativeFps, fast.paceGuardFpsMin, 1e-12 );
    ASSERT_NEAR( kNativeFps, fast.paceGuardFpsMax, 1e-12 );
    const Summary slow = guardedRun( 70.0, false );
    ASSERT_TRUE( slow.paceGuardMaxLeadFrames <= 1e-9 );
}

TEST(PlaybackSlipHistogram, AGuardReArmedMidSessionShowsALeadAndTheReArms)
{
    const Summary leak = guardedRun( 9.0, true );
    ASSERT_TRUE( leak.paceGuardRearms > 1000 );
    ASSERT_TRUE( leak.paceGuardMaxLeadFrames > 100.0 ); // a 9 ms renderer outruns native once nothing carries over
}
TEST(PlaybackSlipHistogram, TheDelayedStartupCatchUpIsNeitherASlipNorPacedThroughput)
{
    // The r1b b-cin-head5-cuda1 shape: Play at 0, first present at 1427 ms with the timeline at 1 (the first present's
    // advance repaid nothing), two slow presents, then ONE burst moves the timeline to the wall time since Play, and
    // the rest is paced. Raw, 598 timeline frames in ~23.6 s read above 25 fps; the burst's first 33 frames are the
    // wait for the first frame (34 owed at 1427 ms, 1 already advanced), the rest of it a real post-first stall.
    SlipHistogram h;
    h.reset( 0, kNativeFps );
    h.setPlayStart( 0.0 );
    h.noteTimelineMove( AdvancePath::DropTick, 1, 10.0, 1.0, 0.0 );
    auto present = [&h]( int frame, double ms, int timeline )
    {
        PresentSample s;
        s.displayFrame = frame;
        s.presentMs = ms;
        s.readyKnown = true;
        s.readyMs = ms - 1.0;
        s.timelinePosition = timeline;
        h.notePresent( s );
    };
    present( 0, 1427.0, 1 );
    h.noteTimelineMove( AdvancePath::DropTick, 2, 1927.0, 1.0, 0.0 );
    present( 1, 1927.0, 2 );
    h.noteTimelineMove( AdvancePath::DropTick, 3, 2427.0, 1.0, 0.0 );
    present( 2, 2427.0, 3 );
    const double burstMs = 2470.0;
    const int owed = static_cast<int>( burstMs * kNativeFps / 1000.0 );   // 59
    h.noteTimelineMove( AdvancePath::DropTick, owed, burstMs, owed - 3, 0.0 );
    present( owed - 1, burstMs, owed );
    int timeline = owed;
    double ms = burstMs;
    while( timeline < 599 )
    {
        ms += kPeriodMs;
        ++timeline;
        h.noteTimelineMove( AdvancePath::DropTick, timeline, ms, 1.0, 0.0 );
        present( timeline - 1, ms, timeline );
    }
    const Summary s = h.finish( ms, timeline );
    const double pacedMs = ms - 1427.0;
    ASSERT_EQ( 33, s.startupWaitCreditFrames );
    ASSERT_EQ( 33, s.startupCatchupAfterFirstFrames );
    ASSERT_EQ( 33, s.startupCatchupFrames );
    ASSERT_EQ( static_cast<long long>( owed - 1 - 2 - 1 - 33 ), s.slipsTotal );    // the post-first stall only
    ASSERT_TRUE( s.timelineAfterFirstRawFps > 25.0 );                               // the anomaly, reproduced
    ASSERT_NEAR( 598.0 * 1000.0 / pacedMs, s.timelineAfterFirstRawFps, 1e-9 );
    // paced: never more than the pace plus one frame over the paced interval
    ASSERT_TRUE( s.timelineAfterFirstFps <= kNativeFps + 1000.0 / pacedMs + 1e-9 );
    ASSERT_EQ( 598 - 33, s.timelineFramesAfterFirst );
}

TEST(PlaybackSlipHistogram, TheCatchUpNeverExceedsTheWaitAndStopsOnceCaughtUp)
{
    // Caught up at the second present: a later skip is a real slip, whatever credit is left.
    SlipHistogram h;
    h.reset( 0, kNativeFps );
    h.setPlayStart( 0.0 );
    PresentSample s;
    s.displayFrame = 0; s.presentMs = 400.0; s.readyMs = 399.0; s.timelinePosition = 1;
    h.noteTimelineMove( AdvancePath::DropTick, 1, 400.0, 1.0, 0.0 );
    h.notePresent( s );                                                   // owes floor(400 x 23.976 / 1000) = 9: credit 8
    h.noteTimelineMove( AdvancePath::DropTick, 12, 450.0, 11.0, 0.0 );
    s.displayFrame = 11; s.presentMs = 450.0; s.readyMs = 449.0; s.timelinePosition = 12;
    h.notePresent( s );                                                   // a 10-frame skip: 8 catch-up, 2 slips; caught up
    h.noteTimelineMove( AdvancePath::DropTick, 16, 600.0, 4.0, 0.0 );
    s.displayFrame = 15; s.presentMs = 600.0; s.readyMs = 599.0; s.timelinePosition = 16;
    h.notePresent( s );                                                   // 3 more skipped: real slips
    const Summary sum = h.finish( 600.0, 16 );
    ASSERT_EQ( 8, sum.startupWaitCreditFrames );
    ASSERT_EQ( 8, sum.startupCatchupAfterFirstFrames );
    ASSERT_EQ( 2LL + 3LL, sum.slipsTotal );
}

TEST(PlaybackSlipHistogram, AGrantFreeStallIsRepaidInOneBurst)
{
    // NativePaceGuard banks credit while no grant runs; the first unshaped request after a 1 s stall takes it all.
    SlipHistogram h;
    h.reset( 0, kNativeFps );
    h.setPlayStart( 0.0 );
    playback_native_pace::NativePaceGuard guard;
    double position = 0.0;
    for( double t = 0.0; t <= 1000.0; t += kPeriodMs )
    {
        const double g = guard.grant( 1.0, t, kNativeFps );
        position += g;
        h.noteTimelineMove( AdvancePath::DropTick, static_cast<int>( position ), t, g, guard.creditFrames(), kNativeFps, false );
    }
    const double afterStall = 2000.0;
    const double burst = guard.grant( 1000.0 * kNativeFps / 1000.0 + 1.0, afterStall, kNativeFps );
    position += burst;
    h.noteTimelineMove( AdvancePath::DropTick, static_cast<int>( position ), afterStall, burst, guard.creditFrames(), kNativeFps, false );
    const Summary s = h.finish( afterStall, static_cast<int>( position ) );
    ASSERT_TRUE( burst > 20.0 );
    ASSERT_EQ( 1, s.paceGuardBursts );
    ASSERT_NEAR( burst, s.paceGuardMaxGrantFrames, 1e-12 );
    ASSERT_NEAR( burst - 1.0, s.paceGuardBurstFrames, 1e-12 );
    ASSERT_TRUE( s.paceGuardMaxLeadFrames <= 1e-9 );   // within the guard's own contract: carry + elapsed since its last grant
}
TEST(PlaybackSlipHistogram, TheSkipAfterAStallIsMarkedAfterGapButKeepsItsClass)
{
    // A 300 ms stall whose own present shows the next frame in order (a lookahead frame rendered before it), then a
    // short-interval present that skips what the stall cost: the slip keeps its pre-registered class (its own
    // interval is short) and is counted in slips_after_gap.
    Driver d;
    d.clean( 0, 10 );
    const double stalled = d.at( 9 ) + 300.0;
    d.move( 17, stalled );
    d.present( 10, stalled, d.at( 9 ) + 5.0 );          // in order: no slip, a 300 ms interval
    const double next = stalled + 40.0;
    d.move( 18, next );
    d.present( 17, next, next - 2.0 );                    // 6 frames skipped one present later
    d.clean( 18, 20 );
    const Summary s = d.h.finish( d.at( 20 ) + 300.0, d.timeline );
    ASSERT_EQ( 6LL, s.slipsTotal );
    ASSERT_EQ( 0LL, cls( s, SlipClass::Gap ) );
    ASSERT_EQ( 1, s.slipEventsAfterGap );
    ASSERT_EQ( 6LL, s.slipsAfterGap );
    ASSERT_TRUE( s.slipLines[0].afterGap );
    ASSERT_EQ( 10, s.maxIntervalFrame );
    ASSERT_TRUE( s.maxIntervalClass == SlipClass::None );
}
// PLAYBACK-GL-PRESENT-SETUP-STALL-1: the texture-present setup counters behind slip_summary's present_setup_* and
// lut_* fields. The first setup block is the session's one-time allocation: reported apart, counted nowhere else.
namespace
{
playback_slip::PresentSetupSample setupSample( double totalMs, double lutMs = 0.0, double drainMs = 0.0,
                                              bool rebuilt = false, const char *miss = "none" )
{
    using playback_slip::SetupPart;
    playback_slip::PresentSetupSample s;
    s.totalMs = totalMs;
    s.partsMs[static_cast<size_t>( SetupPart::Program )] = 0.01;
    s.partsMs[static_cast<size_t>( SetupPart::Lut )] = lutMs;
    s.partsMs[static_cast<size_t>( SetupPart::BlurDrain )] = drainMs;
    s.lutRebuilt = rebuilt;
    s.lutMiss = miss;
    return s;
}
}

TEST(PlaybackSlipHistogram, PresentSetupFirstIsExcludedAndTheStallThresholdIsStrict)
{
    using playback_slip::SetupPart;
    SlipHistogram h;
    h.reset( 0, kNativeFps );
    h.notePresentSetup( setupSample( 400.0, 390.0, 0.0, true, "unbuilt" ) );   // first: allocation, apart
    h.notePresentSetup( setupSample( 50.0, 0.0, 49.0 ) );                     // exactly 50: not over
    h.notePresentSetup( setupSample( 50.001, 0.0, 49.0 ) );                   // over
    h.notePresentSetup( setupSample( 1.5, 0.2, 0.3 ) );
    const Summary s = h.finish( 1000.0, 0 );
    ASSERT_TRUE( s.presentSetupFirstKnown );
    ASSERT_NEAR( 400.0, s.presentSetupFirstMs, 1e-12 );
    ASSERT_EQ( 3, s.presentSetupSamplesAfterFirst );
    ASSERT_EQ( 1, s.presentSetupOver50 );
    ASSERT_NEAR( 50.001, s.presentSetupMaxMs, 1e-12 );
    ASSERT_TRUE( s.presentSetupMaxPart == SetupPart::BlurDrain );
    ASSERT_EQ( 0, s.lutRebuildsAfterFirst );                                   // the first present's rebuild is not counted
    ASSERT_TRUE( s.lutMissFields.empty() );
}

TEST(PlaybackSlipHistogram, PresentSetupMaxPartIsAttributedIncludingUntimed)
{
    using playback_slip::SetupPart;
    ASSERT_TRUE( playback_slip::presentSetupMaxPart( setupSample( 210.0, 5.0, 200.0 ) ) == SetupPart::BlurDrain );
    ASSERT_TRUE( playback_slip::presentSetupMaxPart( setupSample( 210.0, 200.0, 5.0 ) ) == SetupPart::Lut );
    // 210 - (0.01 + 5 + 5) of the block no part timed: UNTIMED.
    ASSERT_TRUE( playback_slip::presentSetupMaxPart( setupSample( 210.0, 5.0, 5.0 ) ) == SetupPart::Untimed );
    ASSERT_EQ( std::string( "untimed" ), std::string( playback_slip::setupPartName( SetupPart::Untimed ) ) );
    ASSERT_EQ( std::string( "none" ), std::string( playback_slip::setupPartName( SetupPart::Count ) ) );

    // The session's max part is the max-setup present's own, not the session's largest part anywhere.
    SlipHistogram h;
    h.reset( 0, kNativeFps );
    h.notePresentSetup( setupSample( 2.0 ) );
    h.notePresentSetup( setupSample( 120.0, 110.0, 1.0 ) );
    h.notePresentSetup( setupSample( 230.0, 1.0, 220.0 ) );
    h.notePresentSetup( setupSample( 90.0, 85.0, 1.0 ) );
    const Summary s = h.finish( 1000.0, 0 );
    ASSERT_EQ( 3, s.presentSetupOver50 );
    ASSERT_NEAR( 230.0, s.presentSetupMaxMs, 1e-12 );
    ASSERT_TRUE( s.presentSetupMaxPart == SetupPart::BlurDrain );
}

TEST(PlaybackSlipHistogram, PresentSetupLutMissFieldsTallyRebuildsByGroupInFirstSeenOrder)
{
    SlipHistogram h;
    h.reset( 0, kNativeFps );
    h.notePresentSetup( setupSample( 30.0, 29.0, 0.0, true, "unbuilt" ) );   // first: excluded
    h.notePresentSetup( setupSample( 60.0, 59.0, 0.0, true, "highest_green_diso" ) );
    h.notePresentSetup( setupSample( 1.0 ) );
    h.notePresentSetup( setupSample( 61.0, 60.0, 0.0, true, "levels" ) );
    h.notePresentSetup( setupSample( 62.0, 61.0, 0.0, true, "highest_green_diso" ) );
    const Summary s = h.finish( 1000.0, 0 );
    ASSERT_EQ( 3, s.lutRebuildsAfterFirst );
    ASSERT_EQ( static_cast<size_t>( 2 ), s.lutMissFields.size() );
    ASSERT_EQ( std::string( "highest_green_diso" ), s.lutMissFields[0].first );
    ASSERT_EQ( 2LL, s.lutMissFields[0].second );
    ASSERT_EQ( std::string( "levels" ), s.lutMissFields[1].first );
    ASSERT_EQ( 1LL, s.lutMissFields[1].second );

    // A session with no setup block reports none.
    SlipHistogram empty;
    empty.reset( 0, kNativeFps );
    const Summary e = empty.finish( 1000.0, 0 );
    ASSERT_FALSE( e.presentSetupFirstKnown );
    ASSERT_EQ( 0, e.presentSetupOver50 );
    ASSERT_TRUE( e.presentSetupMaxPart == playback_slip::SetupPart::Count );
}

// PLAYBACK-WINDOWED-S2-BLUR-UPLOAD-STALL-1: setups 1..kPresentSetupStartupSamples after the excluded first one, on a
// MEASURED frame, are startup; the rest (and every unknown frame) are steady. The two over-50 counters sum to the total.
namespace
{
playback_slip::PresentSetupSample framedSetup( double totalMs, int displayFrame,
                                              playback_slip::SetupPart part = playback_slip::SetupPart::BlurUpload )
{
    playback_slip::PresentSetupSample s = setupSample( totalMs );
    // The chosen timed part alone carries the whole block (r1 adversary pass 2 A7: no 0.01 Program floor to outweigh a
    // short block). Untimed, Count or any value outside the timed parts leaves the block untimed: the fixture never
    // indexes outside partsMs (pass 1 A5, pass 2 A6).
    s.partsMs.fill( 0.0 );
    const int index = static_cast<int>( part );
    if( index >= 0 && index < static_cast<int>( playback_slip::SetupPart::Untimed ) )
        s.partsMs[static_cast<size_t>( index )] = totalMs;
    s.displayFrame = displayFrame;
    return s;
}
}

TEST(PlaybackSlipHistogram, PresentSetupStartupAndSteadySplitSumsToTheTotal)
{
    using playback_slip::SetupPart;
    ASSERT_EQ( 4, playback_slip::kPresentSetupStartupSamples );
    SlipHistogram h;
    h.reset( 0, kNativeFps );
    h.notePresentSetup( framedSetup( 400.0, 0 ) );     // first: allocation, apart
    h.notePresentSetup( framedSetup( 9.0, 1 ) );       // sample 1: startup
    h.notePresentSetup( framedSetup( 50.403, 2 ) );    // sample 2: startup (the 7291db15 shape)
    h.notePresentSetup( framedSetup( 8.0, 3 ) );       // sample 3: startup
    h.notePresentSetup( framedSetup( 30.0, 4 ) );      // sample 4: startup (the last one)
    h.notePresentSetup( framedSetup( 6.0, 5 ) );       // sample 5: steady
    h.notePresentSetup( framedSetup( 10.914, 6, SetupPart::BlurDrain ) );   // steady max
    h.notePresentSetup( framedSetup( 7.0, 7 ) );
    const Summary s = h.finish( 1000.0, 0 );
    ASSERT_EQ( 7, s.presentSetupSamplesAfterFirst );
    ASSERT_EQ( 1, s.presentSetupOver50 );
    ASSERT_EQ( 1, s.presentSetupOver50Startup );
    ASSERT_EQ( 0, s.presentSetupOver50Steady );
    ASSERT_EQ( s.presentSetupOver50, s.presentSetupOver50Startup + s.presentSetupOver50Steady );
    ASSERT_NEAR( 50.403, s.presentSetupMaxMs, 1e-12 );
    ASSERT_TRUE( s.presentSetupMaxPart == SetupPart::BlurUpload );
    ASSERT_EQ( 2, s.presentSetupMaxFrame );
    // the largest of samples 5 and later, never the startup 30 ms on sample 4
    ASSERT_NEAR( 10.914, s.presentSetupMaxSteadyMs, 1e-12 );
    ASSERT_TRUE( s.presentSetupMaxSteadyPart == SetupPart::BlurDrain );
    ASSERT_EQ( 6, s.presentSetupMaxSteadyFrame );
}

TEST(PlaybackSlipHistogram, ASteadyStallIsCountedSteadyWithItsFrame)
{
    using playback_slip::SetupPart;
    SlipHistogram h;
    h.reset( 0, kNativeFps );
    h.notePresentSetup( framedSetup( 400.0, 0 ) );   // first: excluded
    for( int f = 1; f <= 4; ++f ) h.notePresentSetup( framedSetup( 5.0, f ) );   // startup, all quiet
    for( int f = 5; f < 300; ++f ) h.notePresentSetup( framedSetup( 4.0, f ) );
    h.notePresentSetup( framedSetup( 60.0, 300, SetupPart::BlurUpload ) );
    h.notePresentSetup( framedSetup( 4.0, 301 ) );
    const Summary s = h.finish( 1000.0, 0 );
    ASSERT_EQ( 1, s.presentSetupOver50 );
    ASSERT_EQ( 0, s.presentSetupOver50Startup );
    ASSERT_EQ( 1, s.presentSetupOver50Steady );
    ASSERT_EQ( s.presentSetupOver50, s.presentSetupOver50Startup + s.presentSetupOver50Steady );
    ASSERT_NEAR( 60.0, s.presentSetupMaxSteadyMs, 1e-12 );
    ASSERT_EQ( 300, s.presentSetupMaxSteadyFrame );
    ASSERT_TRUE( s.presentSetupMaxSteadyPart == SetupPart::BlurUpload );
    ASSERT_EQ( 300, s.presentSetupMaxFrame );
}

TEST(PlaybackSlipHistogram, AnUnknownFrameIsNeverStartup)
{
    using playback_slip::SetupPart;
    SlipHistogram h;
    h.reset( 0, kNativeFps );
    h.notePresentSetup( framedSetup( 400.0, -1 ) );   // first: excluded (frame unknown)
    h.notePresentSetup( framedSetup( 70.0, -1 ) );    // sample 1, inside the window, but its frame was not measured
    h.notePresentSetup( framedSetup( 3.0, 2 ) );      // sample 2: startup
    const Summary s = h.finish( 1000.0, 0 );
    ASSERT_EQ( 1, s.presentSetupOver50 );
    ASSERT_EQ( 0, s.presentSetupOver50Startup );
    ASSERT_EQ( 1, s.presentSetupOver50Steady );
    ASSERT_NEAR( 70.0, s.presentSetupMaxSteadyMs, 1e-12 );
    ASSERT_EQ( -1, s.presentSetupMaxSteadyFrame );
    ASSERT_TRUE( s.presentSetupMaxSteadyPart == SetupPart::BlurUpload );
    ASSERT_EQ( -1, s.presentSetupMaxFrame );
}

TEST(PlaybackSlipHistogram, TheStrictEdgeHoldsForBothCounters)
{
    SlipHistogram h;
    h.reset( 0, kNativeFps );
    h.notePresentSetup( framedSetup( 400.0, 0 ) );   // first: excluded
    h.notePresentSetup( framedSetup( 50.0, 1 ) );    // startup sample at exactly 50: not over
    for( int f = 2; f <= 4; ++f ) h.notePresentSetup( framedSetup( 1.0, f ) );
    h.notePresentSetup( framedSetup( 50.0, 5 ) );    // steady sample at exactly 50: not over
    h.notePresentSetup( framedSetup( 50.0, -1 ) );   // unknown-frame (steady) at exactly 50: not over
    const Summary s = h.finish( 1000.0, 0 );
    ASSERT_EQ( 0, s.presentSetupOver50 );
    ASSERT_EQ( 0, s.presentSetupOver50Startup );
    ASSERT_EQ( 0, s.presentSetupOver50Steady );
    ASSERT_NEAR( 50.0, s.presentSetupMaxSteadyMs, 1e-12 );
    ASSERT_EQ( 5, s.presentSetupMaxSteadyFrame );   // ties keep the earlier steady present
}

TEST(PlaybackSlipHistogram, NoSteadySamplesReportsNone)
{
    using playback_slip::SetupPart;
    SlipHistogram h;
    h.reset( 0, kNativeFps );
    h.notePresentSetup( framedSetup( 400.0, 0 ) );   // first: excluded
    for( int f = 1; f <= 4; ++f ) h.notePresentSetup( framedSetup( 55.0 + f, f ) );   // all startup, all over 50
    const Summary s = h.finish( 1000.0, 0 );
    ASSERT_EQ( 4, s.presentSetupOver50 );
    ASSERT_EQ( 4, s.presentSetupOver50Startup );
    ASSERT_EQ( 0, s.presentSetupOver50Steady );
    ASSERT_NEAR( 0.0, s.presentSetupMaxSteadyMs, 1e-12 );
    ASSERT_TRUE( s.presentSetupMaxSteadyPart == SetupPart::Count );
    ASSERT_EQ( std::string( "none" ), std::string( playback_slip::setupPartName( s.presentSetupMaxSteadyPart ) ) );
    ASSERT_EQ( -1, s.presentSetupMaxSteadyFrame );
    ASSERT_EQ( 4, s.presentSetupMaxFrame );

    // An empty session reports none everywhere.
    SlipHistogram empty;
    empty.reset( 0, kNativeFps );
    const Summary e = empty.finish( 1000.0, 0 );
    ASSERT_EQ( -1, e.presentSetupMaxFrame );
    ASSERT_EQ( 0, e.presentSetupOver50Startup );
    ASSERT_EQ( 0, e.presentSetupOver50Steady );
    ASSERT_TRUE( e.presentSetupMaxSteadyPart == SetupPart::Count );
    ASSERT_EQ( -1, e.presentSetupMaxSteadyFrame );
}

// r1 adversary pass 1 A1: a present the viewport refused before its setup (then shown by the RGB16 readback fallback) still
// emits all-zero setup keys. That phantom (no setup ran) must not take a startup slot: the window counts MEASURED setups.
TEST(PlaybackSlipHistogram, APhantomZeroSetupNeverTakesAStartupSlot)
{
    using playback_slip::SetupPart;
    SlipHistogram h;
    h.reset( 0, kNativeFps );
    h.notePresentSetup( framedSetup( 8.0, 0 ) );                  // first: excluded
    playback_slip::PresentSetupSample phantom;                     // frame 1: refused before setup, every part 0
    phantom.displayFrame = 1;
    h.notePresentSetup( phantom );
    for( int f = 2; f <= 4; ++f ) h.notePresentSetup( framedSetup( 8.0, f ) );
    h.notePresentSetup( framedSetup( 70.0, 5 ) );                  // the 4th MEASURED setup after the first: startup
    const Summary s = h.finish( 1000.0, 0 );
    ASSERT_EQ( 5, s.presentSetupSamplesAfterFirst );               // the existing count is unchanged (the phantom is in it)
    ASSERT_EQ( 1, s.presentSetupOver50 );
    ASSERT_EQ( 1, s.presentSetupOver50Startup );
    ASSERT_EQ( 0, s.presentSetupOver50Steady );
    ASSERT_EQ( 5, s.presentSetupMaxFrame );

    // A measured setup after the window is still steady, phantoms or not.
    SlipHistogram late;
    late.reset( 0, kNativeFps );
    late.notePresentSetup( framedSetup( 8.0, 0 ) );
    for( int f = 1; f <= 4; ++f ) late.notePresentSetup( framedSetup( 8.0, f ) );
    late.notePresentSetup( phantom );
    late.notePresentSetup( framedSetup( 70.0, 6 ) );
    const Summary t = late.finish( 1000.0, 0 );
    ASSERT_EQ( 0, t.presentSetupOver50Startup );
    ASSERT_EQ( 1, t.presentSetupOver50Steady );
    ASSERT_NEAR( 70.0, t.presentSetupMaxSteadyMs, 1e-12 );
    ASSERT_EQ( 6, t.presentSetupMaxSteadyFrame );
}

// r1 adversary pass 1 A3: a non-finite setup total never becomes the steady maximum (a NaN would block every later compare).
TEST(PlaybackSlipHistogram, ANanSetupNeverHoldsTheSteadyMax)
{
    using playback_slip::SetupPart;
    SlipHistogram h;
    h.reset( 0, kNativeFps );
    for( int f = 0; f <= 4; ++f ) h.notePresentSetup( framedSetup( 8.0, f ) );
    playback_slip::PresentSetupSample nan = framedSetup( 8.0, 5, SetupPart::BlurDrain );
    nan.totalMs = std::numeric_limits<double>::quiet_NaN();
    h.notePresentSetup( nan );
    h.notePresentSetup( framedSetup( 70.0, 6, SetupPart::BlurUpload ) );
    const Summary s = h.finish( 1000.0, 0 );
    ASSERT_EQ( 1, s.presentSetupOver50Steady );
    ASSERT_EQ( s.presentSetupOver50, s.presentSetupOver50Startup + s.presentSetupOver50Steady );
    ASSERT_NEAR( 70.0, s.presentSetupMaxSteadyMs, 1e-12 );
    ASSERT_EQ( 6, s.presentSetupMaxSteadyFrame );
    ASSERT_TRUE( s.presentSetupMaxSteadyPart == SetupPart::BlurUpload );

    // +inf is over 50 ms and not measurable: steady, never startup, and the counters still add up.
    SlipHistogram inf;
    inf.reset( 0, kNativeFps );
    inf.notePresentSetup( framedSetup( 8.0, 0 ) );
    playback_slip::PresentSetupSample big = framedSetup( 8.0, 1 );
    big.totalMs = std::numeric_limits<double>::infinity();
    inf.notePresentSetup( big );
    const Summary i = inf.finish( 1000.0, 0 );
    ASSERT_EQ( 1, i.presentSetupOver50 );
    ASSERT_EQ( 0, i.presentSetupOver50Startup );
    ASSERT_EQ( 1, i.presentSetupOver50Steady );
}

// r1 adversary pass 1 A4: any negative frame is unknown and reported as the -1 sentinel.
TEST(PlaybackSlipHistogram, ANegativeFrameIsReportedAsTheUnknownSentinel)
{
    SlipHistogram h;
    h.reset( 0, kNativeFps );
    h.notePresentSetup( framedSetup( 8.0, 0 ) );
    h.notePresentSetup( framedSetup( 70.0, -2 ) );
    const Summary s = h.finish( 1000.0, 0 );
    ASSERT_EQ( 0, s.presentSetupOver50Startup );
    ASSERT_EQ( 1, s.presentSetupOver50Steady );
    ASSERT_EQ( -1, s.presentSetupMaxFrame );
    ASSERT_EQ( -1, s.presentSetupMaxSteadyFrame );
}

// r1 adversary pass 1 A5: the fixture never writes past the timed parts; Untimed / Count leave the whole block untimed.
TEST(PlaybackSlipHistogram, TheFramedFixtureLeavesAnUntimedBlockUntimed)
{
    using playback_slip::SetupPart;
    const playback_slip::PresentSetupSample u = framedSetup( 60.0, 7, SetupPart::Untimed );
    const playback_slip::PresentSetupSample c = framedSetup( 60.0, 7, SetupPart::Count );
    ASSERT_TRUE( playback_slip::presentSetupMaxPart( u ) == SetupPart::Untimed );
    ASSERT_TRUE( playback_slip::presentSetupMaxPart( c ) == SetupPart::Untimed );
    // the members after partsMs are untouched (a write past the array would land on them; lutMiss is not dereferenced here)
    ASSERT_FALSE( u.lutRebuilt );
    ASSERT_FALSE( c.lutRebuilt );
    ASSERT_EQ( 7, u.displayFrame );
    ASSERT_EQ( 7, c.displayFrame );
    // pass 2 A6: a value below the enum's range writes nothing; A7: a short block is still its chosen part's
    const playback_slip::PresentSetupSample n = framedSetup( 60.0, 7, static_cast<SetupPart>( -1 ) );
    ASSERT_TRUE( playback_slip::presentSetupMaxPart( n ) == SetupPart::Untimed );
    ASSERT_FALSE( n.lutRebuilt );
    const playback_slip::PresentSetupSample shortBlock = framedSetup( 0.015, 7, SetupPart::BlurUpload );
    ASSERT_TRUE( playback_slip::presentSetupMaxPart( shortBlock ) == SetupPart::BlurUpload );
}

// r1 adversary pass 2 A2: a phantom as the session's FIRST setup is the legacy excluded one, but it is not the
// allocation: the first real setup is, and the next four measured setups are startup.
TEST(PlaybackSlipHistogram, AFirstPhantomLeavesTheFirstRealSetupInTheWindow)
{
    SlipHistogram h;
    h.reset( 0, kNativeFps );
    playback_slip::PresentSetupSample phantom;   // frame 0: refused before setup, every part 0
    phantom.displayFrame = 0;
    h.notePresentSetup( phantom );
    for( int f = 1; f <= 4; ++f ) h.notePresentSetup( framedSetup( 8.0, f ) );   // f1 the allocation, f2..f4 startup
    h.notePresentSetup( framedSetup( 70.0, 5 ) );                                // the 4th measured after f1: startup
    h.notePresentSetup( framedSetup( 9.0, 6 ) );                                 // the 5th: steady
    const Summary s = h.finish( 1000.0, 0 );
    ASSERT_TRUE( s.presentSetupFirstKnown );                    // the legacy first is unchanged: the phantom's 0
    ASSERT_EQ( 6, s.presentSetupSamplesAfterFirst );
    ASSERT_EQ( 1, s.presentSetupOver50 );
    ASSERT_EQ( 1, s.presentSetupOver50Startup );
    ASSERT_EQ( 0, s.presentSetupOver50Steady );
    ASSERT_NEAR( 9.0, s.presentSetupMaxSteadyMs, 1e-12 );
    ASSERT_EQ( 6, s.presentSetupMaxSteadyFrame );
}

// r1 adversary pass 2 A3: a setup that ran but whose total a failed combine zeroed still has its timed parts: it is
// measured and takes its slot, so the setup after the window stays steady.
TEST(PlaybackSlipHistogram, AZeroTotalWithTimedPartsIsAMeasuredSetup)
{
    using playback_slip::SetupPart;
    SlipHistogram h;
    h.reset( 0, kNativeFps );
    for( int f = 0; f <= 3; ++f ) h.notePresentSetup( framedSetup( 8.0, f ) );   // f0 allocation, f1..f3 startup
    playback_slip::PresentSetupSample zeroed = framedSetup( 60.0, 4, SetupPart::BlurUpload );
    zeroed.totalMs = 0.0;                                                        // the total was zeroed, the part was not
    h.notePresentSetup( zeroed );                                                // f4: the 4th startup slot
    h.notePresentSetup( framedSetup( 70.0, 5 ) );                                // f5: steady
    const Summary s = h.finish( 1000.0, 0 );
    // r2 iteration 1 (pass 4 A2): the zeroed block was at least its 60 ms part, so it is a startup stall too
    ASSERT_EQ( 2, s.presentSetupOver50 );
    ASSERT_EQ( 1, s.presentSetupOver50Startup );
    ASSERT_EQ( 1, s.presentSetupOver50Steady );
    ASSERT_NEAR( 70.0, s.presentSetupMaxSteadyMs, 1e-12 );
    ASSERT_EQ( 5, s.presentSetupMaxSteadyFrame );
}

// r1 adversary pass 2 A4: a phantom is never a steady setup and never the max-setup present.
TEST(PlaybackSlipHistogram, APhantomNeverSuppliesAMax)
{
    using playback_slip::SetupPart;
    playback_slip::PresentSetupSample phantom;
    phantom.displayFrame = 5;
    SlipHistogram h;
    h.reset( 0, kNativeFps );
    for( int f = 0; f <= 4; ++f ) h.notePresentSetup( framedSetup( 8.0, f ) );
    h.notePresentSetup( phantom );                                               // the only record after the window
    const Summary s = h.finish( 1000.0, 0 );
    ASSERT_EQ( 5, s.presentSetupSamplesAfterFirst );
    ASSERT_TRUE( s.presentSetupMaxSteadyPart == SetupPart::Count );
    ASSERT_EQ( -1, s.presentSetupMaxSteadyFrame );
    ASSERT_EQ( 1, s.presentSetupMaxFrame );                                      // the first measured 8 ms one

    // a session whose only record after the first is a phantom has no max-setup present at all
    SlipHistogram only;
    only.reset( 0, kNativeFps );
    only.notePresentSetup( framedSetup( 8.0, 0 ) );
    only.notePresentSetup( phantom );
    const Summary o = only.finish( 1000.0, 0 );
    ASSERT_EQ( 1, o.presentSetupSamplesAfterFirst );
    ASSERT_TRUE( o.presentSetupMaxPart == SetupPart::Count );
    ASSERT_EQ( -1, o.presentSetupMaxFrame );
    ASSERT_TRUE( o.presentSetupMaxSteadyPart == SetupPart::Count );
}

// r1 adversary pass 2 A5: a non-finite total never becomes the steady max (+inf is still counted over 50 ms, steady).
TEST(PlaybackSlipHistogram, ANonFiniteTotalNeverHoldsTheSteadyMax)
{
    using playback_slip::SetupPart;
    SlipHistogram h;
    h.reset( 0, kNativeFps );
    h.notePresentSetup( framedSetup( 8.0, 0 ) );
    playback_slip::PresentSetupSample inf = framedSetup( 8.0, 1 );
    inf.totalMs = std::numeric_limits<double>::infinity();
    h.notePresentSetup( inf );                                                   // measured, not finite: steady
    for( int f = 2; f <= 5; ++f ) h.notePresentSetup( framedSetup( 8.0, f ) );
    h.notePresentSetup( framedSetup( 70.0, 6 ) );
    const Summary s = h.finish( 1000.0, 0 );
    ASSERT_EQ( 2, s.presentSetupOver50 );
    ASSERT_EQ( 0, s.presentSetupOver50Startup );
    ASSERT_EQ( 2, s.presentSetupOver50Steady );
    ASSERT_NEAR( 70.0, s.presentSetupMaxSteadyMs, 1e-12 );
    ASSERT_EQ( 6, s.presentSetupMaxSteadyFrame );

    for( const double bad : { std::numeric_limits<double>::quiet_NaN(), -std::numeric_limits<double>::infinity() } )
    {
        SlipHistogram sole;
        sole.reset( 0, kNativeFps );
        sole.notePresentSetup( framedSetup( 8.0, 0 ) );
        playback_slip::PresentSetupSample odd = framedSetup( 8.0, 1 );
        odd.totalMs = bad;
        sole.notePresentSetup( odd );
        const Summary t = sole.finish( 1000.0, 0 );
        ASSERT_TRUE( t.presentSetupMaxSteadyPart == SetupPart::Count );
        ASSERT_EQ( -1, t.presentSetupMaxSteadyFrame );
        ASSERT_EQ( 0, t.presentSetupOver50 );
    }
}

// r2 (r1 adversary pass 3 A1): after a phantom FIRST setup, the first measured one is the allocation (ordinal 1): it is
// never startup, so the startup count never exceeds kPresentSetupStartupSamples. The allocation is then steady.
TEST(PlaybackSlipHistogram, AnAllocationAfterAPhantomFirstIsNeverStartup)
{
    SlipHistogram h;
    h.reset( 0, kNativeFps );
    playback_slip::PresentSetupSample phantom;   // frame 0: refused before setup, every part 0
    phantom.displayFrame = 0;
    h.notePresentSetup( phantom );
    for( int f = 1; f <= 5; ++f ) h.notePresentSetup( framedSetup( 70.0, f ) );
    const Summary s = h.finish( 1000.0, 0 );
    ASSERT_EQ( 5, s.presentSetupOver50 );
    ASSERT_EQ( 4, s.presentSetupOver50Startup );
    ASSERT_EQ( 1, s.presentSetupOver50Steady );
    ASSERT_EQ( s.presentSetupOver50, s.presentSetupOver50Startup + s.presentSetupOver50Steady );
    ASSERT_TRUE( s.presentSetupOver50Startup <= playback_slip::kPresentSetupStartupSamples );
    ASSERT_EQ( 1, s.presentSetupMaxSteadyFrame );   // the allocation (f1) is the steady one

    // Any run of phantoms before the allocation changes nothing: still at most four startup.
    SlipHistogram many;
    many.reset( 0, kNativeFps );
    for( int f = 0; f < 3; ++f )
    {
        playback_slip::PresentSetupSample p;
        p.displayFrame = f;
        many.notePresentSetup( p );
    }
    for( int f = 3; f <= 12; ++f ) many.notePresentSetup( framedSetup( 70.0, f ) );
    const Summary m = many.finish( 1000.0, 0 );
    ASSERT_EQ( 10, m.presentSetupOver50 );
    ASSERT_EQ( 4, m.presentSetupOver50Startup );
    ASSERT_EQ( 6, m.presentSetupOver50Steady );
}

// r2 (r1 adversary pass 3 A2): present_setup_max_display is "none" when only phantoms followed the first setup.
TEST(PlaybackSlipHistogram, TheMaxDisplayIsNoneWithoutAMeasuredMax)
{
    playback_slip::PresentSetupSample first = framedSetup( 8.0, 0, playback_slip::SetupPart::Program );
    first.fullscreen = true;
    playback_slip::PresentSetupSample phantom;   // frame 1: a fullscreen fallback present, every part 0
    phantom.displayFrame = 1;
    phantom.fullscreen = true;
    SlipHistogram h;
    h.reset( 0, kNativeFps );
    h.notePresentSetup( first );
    h.notePresentSetup( phantom );
    const Summary s = h.finish( 1000.0, 0 );
    ASSERT_EQ( 1, s.presentSetupSamplesAfterFirst );
    ASSERT_EQ( std::string( "none" ), std::string( playback_slip::presentSetupMaxDisplayName( s ) ) );

    // A measured max keeps its display: fullscreen and windowed as before.
    playback_slip::PresentSetupSample full = framedSetup( 9.0, 2 );
    full.fullscreen = true;
    SlipHistogram f;
    f.reset( 0, kNativeFps );
    f.notePresentSetup( first );
    f.notePresentSetup( phantom );
    f.notePresentSetup( full );
    ASSERT_EQ( std::string( "fullscreen" ),
               std::string( playback_slip::presentSetupMaxDisplayName( f.finish( 1000.0, 0 ) ) ) );
    SlipHistogram w;
    w.reset( 0, kNativeFps );
    w.notePresentSetup( first );
    w.notePresentSetup( framedSetup( 9.0, 1 ) );
    ASSERT_EQ( std::string( "windowed" ),
               std::string( playback_slip::presentSetupMaxDisplayName( w.finish( 1000.0, 0 ) ) ) );
    // No setup after the first at all: none.
    SlipHistogram e;
    e.reset( 0, kNativeFps );
    e.notePresentSetup( first );
    ASSERT_EQ( std::string( "none" ), std::string( playback_slip::presentSetupMaxDisplayName( e.finish( 1000.0, 0 ) ) ) );
}

// r2 (r1 adversary pass 3 A5, and pass 2 A8 for the overall max): a NaN part times nothing, so it never names the
// max part; the largest finite part does.
TEST(PlaybackSlipHistogram, ANanPartNeverNamesTheMaxPart)
{
    using playback_slip::SetupPart;
    playback_slip::PresentSetupSample odd;
    odd.displayFrame = -1;   // unknown frame: steady
    odd.totalMs = 70.0;
    odd.partsMs[static_cast<size_t>( SetupPart::Program )] = std::numeric_limits<double>::quiet_NaN();
    odd.partsMs[static_cast<size_t>( SetupPart::BlurUpload )] = 60.0;
    ASSERT_TRUE( playback_slip::presentSetupMaxPart( odd ) == SetupPart::BlurUpload );
    SlipHistogram h;
    h.reset( 0, kNativeFps );
    h.notePresentSetup( framedSetup( 8.0, 0 ) );
    h.notePresentSetup( odd );
    const Summary s = h.finish( 1000.0, 0 );
    ASSERT_EQ( 1, s.presentSetupOver50Steady );
    ASSERT_TRUE( s.presentSetupMaxSteadyPart == SetupPart::BlurUpload );
    ASSERT_TRUE( s.presentSetupMaxPart == SetupPart::BlurUpload );

    // every part NaN with a finite total: the whole block is untimed (as an all-zero block is)
    playback_slip::PresentSetupSample allNan;
    allNan.totalMs = 70.0;
    for( double &p : allNan.partsMs ) p = std::numeric_limits<double>::quiet_NaN();
    ASSERT_TRUE( playback_slip::presentSetupMaxPart( allNan ) == SetupPart::Untimed );
    // finite parts keep the earlier rule: ties go to the earlier part, a larger remainder is untimed
    playback_slip::PresentSetupSample tie;
    tie.totalMs = 20.0;
    tie.partsMs[static_cast<size_t>( SetupPart::Program )] = 10.0;
    tie.partsMs[static_cast<size_t>( SetupPart::BlurUpload )] = 10.0;
    ASSERT_TRUE( playback_slip::presentSetupMaxPart( tie ) == SetupPart::Program );
    tie.totalMs = 41.0;
    ASSERT_TRUE( playback_slip::presentSetupMaxPart( tie ) == SetupPart::Untimed );

    // r2 pass 4 A4: no finite part at all (every part -inf, total 0) is untimed, as the base answered
    playback_slip::PresentSetupSample allNegInf;
    for( double &p : allNegInf.partsMs ) p = -std::numeric_limits<double>::infinity();
    ASSERT_TRUE( playback_slip::presentSetupMaxPart( allNegInf ) == SetupPart::Untimed );
}

// r2 iteration 1 (r1 adversary pass 4 A1): a setup block that ran but that no notePresentSetup reports (an AMaZE attempt
// whose snapshot the raw Bayer presenter replaced in the same present, or a present that showed nothing) takes its
// startup-window ordinal. f0 8 ms; f1 an 8 ms AMaZE attempt then an 8 ms raw setup; f2, f3 8 ms; f4 70 ms -> ordinal 6: steady.
TEST(PlaybackSlipHistogram, AReplacedSetupBlockTakesItsWindowOrdinal)
{
    SlipHistogram h;
    h.reset( 0, kNativeFps );
    h.notePresentSetup( framedSetup( 8.0, 0 ) );    // ordinal 1, the allocation
    h.noteUnreportedSetupBlocks( 1 );               // f1's AMaZE attempt: ordinal 2
    h.notePresentSetup( framedSetup( 8.0, 1 ) );    // f1's raw setup: ordinal 3
    h.notePresentSetup( framedSetup( 8.0, 2 ) );    // 4
    h.notePresentSetup( framedSetup( 8.0, 3 ) );    // 5, the last startup ordinal
    h.notePresentSetup( framedSetup( 70.0, 4 ) );   // 6: steady
    const Summary s = h.finish( 1000.0, 0 );
    ASSERT_EQ( 4, s.presentSetupSamplesAfterFirst );   // the existing count is unchanged: reported samples only
    ASSERT_EQ( 1, s.presentSetupOver50 );
    ASSERT_EQ( 0, s.presentSetupOver50Startup );
    ASSERT_EQ( 1, s.presentSetupOver50Steady );
    ASSERT_EQ( 4, s.presentSetupMaxSteadyFrame );

    // a count <= 0 is a no-op, and the ordinal saturates (a huge count never overflows)
    SlipHistogram z;
    z.reset( 0, kNativeFps );
    z.notePresentSetup( framedSetup( 8.0, 0 ) );
    z.noteUnreportedSetupBlocks( 0 );
    z.noteUnreportedSetupBlocks( -5 );
    z.notePresentSetup( framedSetup( 70.0, 1 ) );
    const Summary zs = z.finish( 1000.0, 0 );
    ASSERT_EQ( 1, zs.presentSetupOver50Startup );
    SlipHistogram big;
    big.reset( 0, kNativeFps );
    big.notePresentSetup( framedSetup( 8.0, 0 ) );
    big.noteUnreportedSetupBlocks( std::numeric_limits<int>::max() );
    big.notePresentSetup( framedSetup( 70.0, 1 ) );
    const Summary bs = big.finish( 1000.0, 0 );
    ASSERT_EQ( 0, bs.presentSetupOver50Startup );
    ASSERT_EQ( 1, bs.presentSetupOver50Steady );
}

// r2 iteration 1 (r1 adversary pass 4 A2, and A3 for the legacy counters): a failed texture handoff publishes setup_ms 0
// but keeps the 60 ms blur_upload it timed. The block was at least 60 ms: it counts over 50 and holds the max.
TEST(PlaybackSlipHistogram, AZeroedTotalIsNeverShorterThanItsTimedParts)
{
    using playback_slip::SetupPart;
    SlipHistogram h;
    h.reset( 0, kNativeFps );
    for( int f = 0; f <= 4; ++f ) h.notePresentSetup( framedSetup( 8.0, f ) );   // allocation + four startup
    playback_slip::PresentSetupSample zeroed = framedSetup( 60.0, 5, SetupPart::BlurUpload );
    zeroed.totalMs = 0.0;
    h.notePresentSetup( zeroed );                                                // f5: steady, >= 60 ms
    h.notePresentSetup( framedSetup( 12.0, 6 ) );
    const Summary s = h.finish( 1000.0, 0 );
    ASSERT_EQ( 1, s.presentSetupOver50 );
    ASSERT_EQ( 0, s.presentSetupOver50Startup );
    ASSERT_EQ( 1, s.presentSetupOver50Steady );
    ASSERT_NEAR( 60.0, s.presentSetupMaxSteadyMs, 1e-12 );
    ASSERT_TRUE( s.presentSetupMaxSteadyPart == SetupPart::BlurUpload );
    ASSERT_EQ( 5, s.presentSetupMaxSteadyFrame );
    ASSERT_NEAR( 60.0, s.presentSetupMaxMs, 1e-12 );
    ASSERT_EQ( 5, s.presentSetupMaxFrame );

    // a healthy total (at or above its parts) is read as it is
    playback_slip::PresentSetupSample healthy = framedSetup( 30.0, 1, SetupPart::BlurUpload );
    healthy.totalMs = 45.0;
    ASSERT_NEAR( 45.0, playback_slip::presentSetupEffectiveMs( healthy ), 1e-12 );
    healthy.partsMs[static_cast<size_t>( SetupPart::Program )] = std::numeric_limits<double>::quiet_NaN();
    ASSERT_NEAR( 45.0, playback_slip::presentSetupEffectiveMs( healthy ), 1e-12 );
    healthy.totalMs = std::numeric_limits<double>::infinity();
    ASSERT_TRUE( std::isinf( playback_slip::presentSetupEffectiveMs( healthy ) ) );
}

// r2 iteration 1 (pass 4 A1 wiring): MainWindow counts the replaced AMaZE-attempt block and the setup of a present that
// showed nothing, each through presentSetupMeasured, in smoke sessions only.
TEST(PlaybackSlipHistogram, MainWindowCountsReplacedAndUnpresentedSetupBlocks)
{
    QFile file( repo_file_path( QStringLiteral( "platform/qt/MainWindow.cpp" ) ) );
    ASSERT_TRUE( file.open( QIODevice::ReadOnly | QIODevice::Text ) );
    const QString source = QTextStream( &file ).readAll();
    // r4 (pass 7 A2): both sites hand the whole sample to noteUnreportedSetupBlock, which applies presentSetupMeasured and
    // the allocation gate; none calls the unconditional count any more
    ASSERT_EQ( 0, static_cast<int>( source.count( QStringLiteral( "noteUnreportedSetupBlocks(" ) ) ) );
    ASSERT_EQ( 2, static_cast<int>( source.count( QStringLiteral( "m_playbackSlipHistogram.noteUnreportedSetupBlock(" ) ) ) );
    const int replaced = source.indexOf( QStringLiteral(
        "present_setup_reader::fromTiming( texturePresentSetupTiming, texturePresentTiming.setup_ms )" ) );
    const int rawCall = source.indexOf( QStringLiteral( "GpuDisplayViewport::presentGpuPlaybackReconTexture(" ) );
    ASSERT_TRUE( replaced > 0 );
    ASSERT_TRUE( rawCall > replaced );   // counted BEFORE the raw presenter replaces the snapshot
    const int nothing = source.indexOf( QStringLiteral( "m_presentNothingDropCount.fetch_add( 1, std::memory_order_acq_rel );" ) );
    const int nothingNote = source.indexOf(
        QStringLiteral( "noteUnreportedSetupBlock(\n"
                        "                present_setup_reader::fromTelemetry( readyFrame.stageTimingTelemetry ) )" ) );
    ASSERT_TRUE( nothing > 0 );
    ASSERT_TRUE( nothingNote > nothing );
    // r7 (CoS G10): the readers moved to PresentSetupSampleReader.h. MainWindow calls the present-nothing reader once and
    // the presented-frame reader once (straight into notePresentSetup), and defines neither.
    ASSERT_EQ( 1, static_cast<int>( source.count( QStringLiteral( "present_setup_reader::fromTelemetry( " ) ) ) );
    ASSERT_EQ( 1, static_cast<int>( source.count( QStringLiteral( "present_setup_reader::forPresentedFrame(" ) ) ) );
    ASSERT_EQ( 0, static_cast<int>( source.count( QStringLiteral( "presentSetupSampleFromTelemetry" ) ) ) );
    ASSERT_EQ( 0, static_cast<int>( source.count( QStringLiteral( "presentSetupSampleFromTiming" ) ) ) );
    // r2 iteration 2 (pass 5 A6): each call's whole guard is pinned, so a "false &&" (or any other guard) fails here
    ASSERT_EQ( 1, static_cast<int>( source.count( QStringLiteral(
        "            if( m_playbackSmokeActive && texturePresentSetupTimingKnown )\n"
        "                m_playbackSlipHistogram.noteUnreportedSetupBlock(\n"
        "                    present_setup_reader::fromTiming( texturePresentSetupTiming, texturePresentTiming.setup_ms ) );\n"
        "            framePresentedByViewport =\n"
        "                GpuDisplayViewport::presentGpuPlaybackReconTexture(" ) ) ) );
    ASSERT_EQ( 1, static_cast<int>( source.count( QStringLiteral(
        "        m_presentNothingDropCount.fetch_add( 1, std::memory_order_acq_rel );\n"
        "        // PLAYBACK-WINDOWED-S2-BLUR-UPLOAD-STALL-1 r2 iteration 1 (pass 4 A1): a setup block that ran for a present that\n"
        "        // shows nothing never reaches notePresentSetup; the startup window still counts it (smoke sessions only).\n"
        "        if( m_playbackSmokeActive\n"
        "         && readyFrame.stageTimingTelemetry.contains( QStringLiteral(\"gpu_playback_recon_texture_present_setup_program_ms\") ) )\n"
        "            m_playbackSlipHistogram.noteUnreportedSetupBlock(\n"
        "                present_setup_reader::fromTelemetry( readyFrame.stageTimingTelemetry ) );\n" ) ) ) );
    // and the raw presenter call sits in the block whose guard admits the AMaZE attempt's fallback
    const int rawGuard = source.lastIndexOf( QStringLiteral( "&& !cpuAmazeSkippedForGpuTextureNoReadback )" ), rawCall );
    ASSERT_TRUE( rawGuard > 0 && rawGuard < replaced );
}

// r2 iteration 2 (r1 adversary pass 5 A1) counted the first report after an unreported block; r4 iteration 2 (r4
// adversary pass 9 A1) superseded that rule: an unreported block never takes ordinal 1 (see
// AnUnreportedBlockNeverTakesTheAllocationOrdinal below), so the first report is the allocation, excluded as before.
TEST(PlaybackSlipHistogram, AFirstReportIsTheExcludedAllocation)
{
    SlipHistogram plain;
    plain.reset( 0, kNativeFps );
    plain.notePresentSetup( framedSetup( 70.0, 0 ) );
    const Summary p = plain.finish( 1000.0, 0 );
    ASSERT_EQ( 0, p.presentSetupSamplesAfterFirst );
    ASSERT_EQ( 0, p.presentSetupOver50 );
    ASSERT_EQ( std::string( "none" ), std::string( playback_slip::presentSetupMaxDisplayName( p ) ) );
}

// r2 iteration 2 (pass 5 A2): the first setup's zeroed total never hides its timed parts in present_setup_first_ms.
TEST(PlaybackSlipHistogram, TheFirstSetupIsNeverShorterThanItsTimedParts)
{
    using playback_slip::SetupPart;
    playback_slip::PresentSetupSample first = framedSetup( 60.0, 0, SetupPart::Program );
    first.totalMs = 0.0;
    SlipHistogram h;
    h.reset( 0, kNativeFps );
    h.notePresentSetup( first );
    const Summary s = h.finish( 1000.0, 0 );
    ASSERT_NEAR( 60.0, s.presentSetupFirstMs, 1e-12 );
    ASSERT_EQ( 0, s.presentSetupOver50 );   // still the excluded allocation
}

// r2 iteration 2 (pass 5 A3): a published total is read exactly; a floating sum of its parts never pushes 50.0 over 50.
TEST(PlaybackSlipHistogram, APublishedTotalIsReadExactlyAtTheStrictEdge)
{
    using playback_slip::SetupPart;
    playback_slip::PresentSetupSample edge;
    edge.displayFrame = 300;
    edge.totalMs = 50.0;
    edge.partsMs[static_cast<size_t>( SetupPart::Program )] = 0.0205;
    edge.partsMs[static_cast<size_t>( SetupPart::Lut )] = 0.4475;
    edge.partsMs[static_cast<size_t>( SetupPart::Realloc )] = 49.432;
    edge.partsMs[static_cast<size_t>( SetupPart::Sampling )] = 0.1;
    double sum = 0.0;
    for( const double p : edge.partsMs ) sum += p;
    ASSERT_TRUE( sum > 50.0 );   // the fixture really has the floating excess
    ASSERT_TRUE( playback_slip::presentSetupEffectiveMs( edge ) == 50.0 );
    SlipHistogram h;
    h.reset( 0, kNativeFps );
    h.notePresentSetup( framedSetup( 8.0, 0 ) );
    h.notePresentSetup( edge );
    const Summary s = h.finish( 1000.0, 0 );
    ASSERT_EQ( 0, s.presentSetupOver50 );
    ASSERT_EQ( 0, s.presentSetupOver50Steady );
}

// r2 iteration 2 (pass 5 A5): an infinite part alone timed nothing: the record is a phantom (no slot, no max).
TEST(PlaybackSlipHistogram, AnInfinitePartAloneIsAPhantom)
{
    using playback_slip::SetupPart;
    playback_slip::PresentSetupSample odd;
    odd.displayFrame = -1;
    odd.totalMs = 0.0;
    odd.partsMs[static_cast<size_t>( SetupPart::BlurUpload )] = std::numeric_limits<double>::infinity();
    ASSERT_FALSE( playback_slip::presentSetupMeasured( odd ) );
    SlipHistogram h;
    h.reset( 0, kNativeFps );
    h.notePresentSetup( framedSetup( 8.0, 0 ) );
    h.notePresentSetup( odd );
    const Summary s = h.finish( 1000.0, 0 );
    ASSERT_EQ( std::string( "none" ), std::string( playback_slip::presentSetupMaxDisplayName( s ) ) );
    ASSERT_TRUE( s.presentSetupMaxSteadyPart == SetupPart::Count );
    ASSERT_EQ( -1, s.presentSetupMaxSteadyFrame );
}

// r3 (r2 adversary pass 6 A1): parts timed the way the GL presenters time them (differences of nsecsElapsed() / 1e6
// stamps). An unpublished total (0, a failed handoff) whose parts cover exactly 50000000 ns is 50.0 ms, not a stall.
namespace
{
playback_slip::PresentSetupSample unpublishedFromStampsNs( const long long *stampsNs, int partCount, int displayFrame )
{
    playback_slip::PresentSetupSample s;
    s.displayFrame = displayFrame;
    s.totalMs = 0.0;   // setup_ms never published
    s.partsMs.fill( 0.0 );
    // r4 (r3 pass 7 advisory A3): never write past the timed parts, whatever partCount a caller passes
    partCount = std::max( 0, std::min( partCount, static_cast<int>( s.partsMs.size() ) ) );
    for( int i = 0; i < partCount; ++i )
    {
        const double startMs = static_cast<double>( stampsNs[i] ) / 1000000.0;
        const double endMs = static_cast<double>( stampsNs[i + 1] ) / 1000000.0;
        s.partsMs[static_cast<size_t>( i )] = endMs - startMs;
    }
    return s;
}
}

TEST(PlaybackSlipHistogram, AnUnpublishedTotalWhosePartsCoverExactlyFiftyMsIsNotAStall)
{
    using playback_slip::SetupPart;
    // the adversary's input: setup start, program end and LUT refusal at 1100, 2700 and 50001100 ns
    const long long stamps[] = { 1100LL, 2700LL, 50001100LL };
    const playback_slip::PresentSetupSample edge = unpublishedFromStampsNs( stamps, 2, 5 );
    ASSERT_TRUE( static_cast<int>( SetupPart::Program ) == 0 && static_cast<int>( SetupPart::Lut ) == 1 );
    ASSERT_TRUE( edge.partsMs[0] + edge.partsMs[1] > 50.0 );   // the fixture really has the floating excess
    ASSERT_TRUE( playback_slip::presentSetupEffectiveMs( edge ) == 50.0 );
    SlipHistogram h;
    h.reset( 0, kNativeFps );
    h.notePresentSetup( framedSetup( 8.0, 0 ) );                                // the allocation
    for( int f = 1; f <= 4; ++f ) h.notePresentSetup( framedSetup( 8.0, f ) );  // four startup blocks
    h.notePresentSetup( edge );                                                  // frame 5: steady
    const Summary s = h.finish( 1000.0, 0 );
    ASSERT_EQ( 0, s.presentSetupOver50 );
    ASSERT_EQ( 0, s.presentSetupOver50Steady );
    ASSERT_TRUE( s.presentSetupMaxSteadyMs == 50.0 );

    // one nanosecond more is a stall, counted steady
    const long long over[] = { 1100LL, 2700LL, 50001101LL };
    SlipHistogram h2;
    h2.reset( 0, kNativeFps );
    h2.notePresentSetup( framedSetup( 8.0, 0 ) );
    for( int f = 1; f <= 4; ++f ) h2.notePresentSetup( framedSetup( 8.0, f ) );
    h2.notePresentSetup( unpublishedFromStampsNs( over, 2, 5 ) );
    const Summary s2 = h2.finish( 1000.0, 0 );
    ASSERT_EQ( 1, s2.presentSetupOver50 );
    ASSERT_EQ( 1, s2.presentSetupOver50Steady );
}

// r3 (FIX-ROUND-CLASS-SWEEP-1 item 4): a differential test against an exact integer-nanosecond oracle. Generated
// unpublished setups (2..6 parts timed from nanosecond stamps up to 100 s into the timer, many within 1 ns of the 50 ms
// bar) must read exactly the oracle's span and count a stall exactly when the span is over 50000000 ns.
TEST(PlaybackSlipHistogram, TheUnpublishedPartsSumMatchesAnExactNanosecondOracle)
{
    unsigned long long state = 0x9E3779B97F4A7C15ULL;
    const auto next = [&state]( unsigned long long bound ) -> long long
    {
        state = state * 6364136223846793005ULL + 1442695040888963407ULL;
        return static_cast<long long>( ( state >> 17 ) % bound );
    };
    const int maxParts = static_cast<int>( playback_slip::SetupPart::Untimed );
    SlipHistogram h;
    h.reset( 0, kNativeFps );
    h.notePresentSetup( framedSetup( 8.0, 0 ) );
    for( int f = 1; f <= 4; ++f ) h.notePresentSetup( framedSetup( 8.0, f ) );
    int oracleOver = 0;
    int mismatches = 0;
    int nearEdge = 0;
    for( int c = 0; c < 20000; ++c )
    {
        const int partCount = 2 + static_cast<int>( next( static_cast<unsigned long long>( std::min( 5, maxParts - 1 ) ) ) );
        long long spanNs = 0;
        switch( next( 4 ) )
        {
        case 0: spanNs = 50000000LL; break;
        case 1: spanNs = 50000000LL + 1 - 2 * next( 2 ); break;   // 49999999 or 50000001
        case 2: spanNs = 49990000LL + next( 20001 ); break;
        default: spanNs = 1 + next( 100000000ULL ); break;
        }
        if( spanNs >= 49999999LL && spanNs <= 50000001LL ) ++nearEdge;
        long long stamps[8] = {};
        stamps[0] = next( 100000000000ULL );   // up to 100 s into the presenter's timer
        // cut the span at partCount - 1 sorted points (each part >= 0 ns)
        long long cuts[8] = {};
        for( int i = 0; i < partCount - 1; ++i ) cuts[i] = next( static_cast<unsigned long long>( spanNs + 1 ) );
        std::sort( cuts, cuts + ( partCount - 1 ) );
        for( int i = 1; i < partCount; ++i ) stamps[i] = stamps[0] + cuts[i - 1];
        stamps[partCount] = stamps[0] + spanNs;
        const playback_slip::PresentSetupSample s = unpublishedFromStampsNs( stamps, partCount, 1000 + c );
        const double oracleMs = static_cast<double>( spanNs ) / 1000000.0;   // the exact span, correctly rounded
        if( !( playback_slip::presentSetupEffectiveMs( s ) == oracleMs ) ) ++mismatches;
        if( spanNs > 50000000LL ) ++oracleOver;
        h.notePresentSetup( s );
    }
    ASSERT_EQ( 0, mismatches );
    ASSERT_TRUE( nearEdge > 1000 );   // the generator really probes the bar
    const Summary s = h.finish( 1000.0, 0 );
    ASSERT_EQ( oracleOver, s.presentSetupOver50 );
    ASSERT_EQ( oracleOver, s.presentSetupOver50Steady );
    ASSERT_EQ( 0, s.presentSetupOver50Startup );
}

// r4 (r3 adversary pass 7 A1): the adversary's input. Five 8 ms setups (frames 0-4), then frame 5's unpublished setup
// with Program and LUT stamps at 100, 30000100 and 60000100 ns: two exact 30 ms parts. The tie goes to Program.
TEST(PlaybackSlipHistogram, TwoExactlyEqualNanosecondPartsTieToTheEarlierPart)
{
    using playback_slip::SetupPart;
    const long long stamps[] = { 100LL, 30000100LL, 60000100LL };
    const playback_slip::PresentSetupSample s = unpublishedFromStampsNs( stamps, 2, 5 );
    ASSERT_TRUE( s.partsMs[1] > s.partsMs[0] );   // the fixture really has the floating excess (30.000000000000004)
    ASSERT_TRUE( playback_slip::presentSetupMaxPart( s ) == SetupPart::Program );
    SlipHistogram h;
    h.reset( 0, kNativeFps );
    for( int f = 0; f <= 4; ++f ) h.notePresentSetup( framedSetup( 8.0, f ) );
    h.notePresentSetup( s );
    const Summary sum = h.finish( 1000.0, 0 );
    ASSERT_EQ( 1, sum.presentSetupOver50Steady );   // 60 ms: a steady stall, counted as before
    ASSERT_TRUE( sum.presentSetupMaxPart == SetupPart::Program );
    ASSERT_TRUE( sum.presentSetupMaxSteadyPart == SetupPart::Program );

    // the remainder is compared in ns too: a published 60 ms total over the same parts leaves no untimed remainder
    playback_slip::PresentSetupSample published = s;
    published.totalMs = 60.0;
    ASSERT_TRUE( playback_slip::presentSetupMaxPart( published ) == SetupPart::Program );
    // non-finite totals keep the earlier reading: +inf leaves a larger remainder, NaN and -inf none
    published.totalMs = std::numeric_limits<double>::infinity();
    ASSERT_TRUE( playback_slip::presentSetupMaxPart( published ) == SetupPart::Untimed );
    published.totalMs = -std::numeric_limits<double>::infinity();
    ASSERT_TRUE( playback_slip::presentSetupMaxPart( published ) == SetupPart::Program );
    published.totalMs = std::numeric_limits<double>::quiet_NaN();
    ASSERT_TRUE( playback_slip::presentSetupMaxPart( published ) == SetupPart::Program );
}

// r4 (FIX-ROUND-CLASS-SWEEP-1 item 4): the max part against an exact integer-nanosecond oracle. Generated setups with
// 2..7 parts timed from ns stamps (many exact ties) and a total that is unpublished, exact, or off by a few ns: the max
// part is the first part with the largest ns span, or UNTIMED exactly when total ns minus the parts' ns is larger.
TEST(PlaybackSlipHistogram, TheMaxPartMatchesAnExactNanosecondOracle)
{
    unsigned long long state = 0xD1B54A32D192ED03ULL;
    const auto next = [&state]( unsigned long long bound ) -> long long
    {
        state = state * 6364136223846793005ULL + 1442695040888963407ULL;
        return static_cast<long long>( ( state >> 17 ) % bound );
    };
    const int maxParts = static_cast<int>( playback_slip::SetupPart::Untimed );
    int mismatches = 0;
    int ties = 0;
    for( int c = 0; c < 20000; ++c )
    {
        const int partCount = 2 + static_cast<int>( next( static_cast<unsigned long long>( maxParts - 1 ) ) );
        long long spansNs[8] = {};
        const long long shared = 1 + next( 80000000ULL );
        for( int i = 0; i < partCount; ++i )
            spansNs[i] = next( 3 ) == 0 ? shared : next( 80000001ULL );   // a third of the parts share one span: ties
        long long stamps[9] = {};
        stamps[0] = next( 100000000000ULL );   // up to 100 s into the presenter's timer
        long long timedNs = 0;
        for( int i = 0; i < partCount; ++i )
        {
            stamps[i + 1] = stamps[i] + spansNs[i];
            timedNs += spansNs[i];
        }
        playback_slip::PresentSetupSample s = unpublishedFromStampsNs( stamps, partCount, 1000 + c );
        long long totalNs = 0;
        switch( next( 3 ) )
        {
        case 0: totalNs = 0; break;                                     // unpublished
        case 1: totalNs = timedNs; break;                               // exact: no remainder
        default: totalNs = timedNs + next( 160000001ULL ) - 80000000; break;
        }
        s.totalMs = static_cast<double>( totalNs ) / 1000000.0;
        int best = 0;
        int bestCount = 1;
        for( int i = 1; i < partCount; ++i )
        {
            if( spansNs[i] > spansNs[best] ) { best = i; bestCount = 1; }
            else if( spansNs[i] == spansNs[best] ) ++bestCount;
        }
        // the parts past partCount are 0 ns: they win only when every timed part is 0 ns too, and then index 0 wins
        if( bestCount > 1 ) ++ties;
        const playback_slip::SetupPart oracle = totalNs - timedNs > spansNs[best]
            ? playback_slip::SetupPart::Untimed : static_cast<playback_slip::SetupPart>( best );
        if( !( playback_slip::presentSetupMaxPart( s ) == oracle ) ) ++mismatches;
    }
    ASSERT_EQ( 0, mismatches );
    ASSERT_TRUE( ties > 500 );   // the generator really probes the tie rule
}

// r4 (r3 adversary pass 7 A2): a replaced AMaZE attempt that failed before the texture allocation (1 ms, realloc never
// timed) is not the session's allocation; the raw retry that allocates (70 ms, 65 of them realloc) is, so it is excluded
// exactly as the base excluded it. Written through a detector so the file still builds on a header without the method
// (the RED header): there it runs the r3 MainWindow wiring instead, and the counts fail.
namespace
{
template <typename H, typename = void>
struct HasUnreportedSampleNote : std::false_type {};
template <typename H>
struct HasUnreportedSampleNote<H, std::void_t<decltype( std::declval<H &>().noteUnreportedSetupBlock(
                                      std::declval<const playback_slip::PresentSetupSample &>() ) )>> : std::true_type {};

template <typename H>
bool noteUnreportedSample( H &h, const playback_slip::PresentSetupSample &s )
{
    if constexpr( HasUnreportedSampleNote<H>::value )
    {
        h.noteUnreportedSetupBlock( s );
        return true;
    }
    else
    {
        // a header without the method: the r3 MainWindow wiring, the measured gate alone (the RED reading)
        if( playback_slip::presentSetupMeasured( s ) ) h.noteUnreportedSetupBlocks( 1 );
        return true;
    }
}
}

TEST(PlaybackSlipHistogram, AReplacedBlockThatNeverAllocatedNeverTakesTheAllocationOrdinal)
{
    using playback_slip::SetupPart;
    playback_slip::PresentSetupSample amazeFail = framedSetup( 1.0, 0, SetupPart::Program );   // shader failed: no realloc
    amazeFail.totalMs = 0.0;   // a refused present never computes or publishes setup_ms
    playback_slip::PresentSetupSample rawRetry = framedSetup( 70.0, 0, SetupPart::Realloc );
    rawRetry.partsMs[static_cast<size_t>( SetupPart::Realloc )] = 65.0;
    rawRetry.partsMs[static_cast<size_t>( SetupPart::Program )] = 5.0;
    SlipHistogram h;
    h.reset( 0, kNativeFps );
    ASSERT_TRUE( noteUnreportedSample( h, amazeFail ) );
    h.notePresentSetup( rawRetry );                                         // ordinal 1: the allocation, excluded
    for( int f = 1; f <= 4; ++f ) h.notePresentSetup( framedSetup( 8.0, f ) );
    h.notePresentSetup( framedSetup( 70.0, 5 ) );                           // ordinal 6: steady
    const Summary s = h.finish( 1000.0, 0 );
    ASSERT_NEAR( 70.0, s.presentSetupFirstMs, 1e-12 );
    ASSERT_EQ( 5, s.presentSetupSamplesAfterFirst );
    ASSERT_EQ( 1, s.presentSetupOver50 );
    ASSERT_EQ( 0, s.presentSetupOver50Startup );
    ASSERT_EQ( 1, s.presentSetupOver50Steady );
    ASSERT_EQ( 5, s.presentSetupMaxSteadyFrame );

    // r4 iteration 2 (pass 9 A1): even a replaced block that looks allocated never takes ordinal 1: the first report
    // after it is the allocation, excluded as in the base
    SlipHistogram a;
    a.reset( 0, kNativeFps );
    ASSERT_TRUE( noteUnreportedSample( a, rawRetry ) );
    a.notePresentSetup( framedSetup( 70.0, 1 ) );
    const Summary as = a.finish( 1000.0, 0 );
    ASSERT_EQ( 0, as.presentSetupSamplesAfterFirst );
    ASSERT_EQ( 0, as.presentSetupOver50 );

    // after ordinal 1 every measured replaced block takes its ordinal, allocation or not (r2 pass 4 A1 unchanged)
    SlipHistogram later;
    later.reset( 0, kNativeFps );
    later.notePresentSetup( framedSetup( 8.0, 0 ) );                        // ordinal 1
    for( int k = 0; k < 4; ++k ) ASSERT_TRUE( noteUnreportedSample( later, amazeFail ) );   // ordinals 2..5
    later.notePresentSetup( framedSetup( 70.0, 1 ) );                       // ordinal 6: steady
    const Summary ls = later.finish( 1000.0, 0 );
    ASSERT_EQ( 0, ls.presentSetupOver50Startup );
    ASSERT_EQ( 1, ls.presentSetupOver50Steady );

    // a phantom (nothing timed) takes nothing, first or later
    SlipHistogram ph;
    ph.reset( 0, kNativeFps );
    ASSERT_TRUE( noteUnreportedSample( ph, playback_slip::PresentSetupSample() ) );
    ph.notePresentSetup( framedSetup( 70.0, 0 ) );                          // still the allocation
    const Summary phs = ph.finish( 1000.0, 0 );
    ASSERT_EQ( 0, phs.presentSetupOver50 );
}

// r4 iteration 1 (r4 adversary pass 8 A1): the realloc part is no proof of the allocation: the blur allocation adds to it
// before the LUT-readiness refusal. An unreported block {total 0, Program 1, Lut 1, Realloc 1} never takes ordinal 1;
// the allocating retry {total 70, Program 5, Realloc 65} does and is excluded.
TEST(PlaybackSlipHistogram, ABlurReallocBeforeALutRefusalIsNotTheAllocation)
{
    using playback_slip::SetupPart;
    playback_slip::PresentSetupSample refused;
    refused.displayFrame = 0;
    refused.totalMs = 0.0;
    refused.partsMs[static_cast<size_t>( SetupPart::Program )] = 1.0;
    refused.partsMs[static_cast<size_t>( SetupPart::Lut )] = 1.0;
    refused.partsMs[static_cast<size_t>( SetupPart::Realloc )] = 1.0;
    playback_slip::PresentSetupSample retry;
    retry.displayFrame = 0;
    retry.totalMs = 70.0;
    retry.partsMs[static_cast<size_t>( SetupPart::Program )] = 5.0;
    retry.partsMs[static_cast<size_t>( SetupPart::Realloc )] = 65.0;
    SlipHistogram h;
    h.reset( 0, kNativeFps );
    ASSERT_TRUE( noteUnreportedSample( h, refused ) );
    h.notePresentSetup( retry );
    const Summary s = h.finish( 1000.0, 0 );
    ASSERT_EQ( 0, s.presentSetupSamplesAfterFirst );
    ASSERT_EQ( 0, s.presentSetupOver50 );
}

// r4 iteration 2 (r4 adversary pass 9 A1): the adversary's input. Frame 0 adopts a staged pair allocated before Play,
// fails its handoff and shows nothing (total 0, Program 0.5, Lut 1, Realloc 0.25, Sampling 0.25); frame 1 allocates
// (total 70, Program 2, Lut 3, Realloc 64, Sampling 1). The unreported block takes no ordinal; frame 1 is the allocation.
// Pass 9 A2: a phantom first report after an unreported block is the legacy first too (the base's count).
TEST(PlaybackSlipHistogram, AnUnreportedBlockNeverTakesTheAllocationOrdinal)
{
    using playback_slip::SetupPart;
    playback_slip::PresentSetupSample adopted;
    adopted.displayFrame = 0;
    adopted.totalMs = 0.0;
    adopted.partsMs[static_cast<size_t>( SetupPart::Program )] = 0.5;
    adopted.partsMs[static_cast<size_t>( SetupPart::Lut )] = 1.0;
    adopted.partsMs[static_cast<size_t>( SetupPart::Realloc )] = 0.25;
    adopted.partsMs[static_cast<size_t>( SetupPart::Sampling )] = 0.25;
    playback_slip::PresentSetupSample alloc;
    alloc.displayFrame = 1;
    alloc.totalMs = 70.0;
    alloc.partsMs[static_cast<size_t>( SetupPart::Program )] = 2.0;
    alloc.partsMs[static_cast<size_t>( SetupPart::Lut )] = 3.0;
    alloc.partsMs[static_cast<size_t>( SetupPart::Realloc )] = 64.0;
    alloc.partsMs[static_cast<size_t>( SetupPart::Sampling )] = 1.0;
    SlipHistogram h;
    h.reset( 0, kNativeFps );
    ASSERT_TRUE( noteUnreportedSample( h, adopted ) );
    h.notePresentSetup( alloc );
    for( int f = 2; f <= 5; ++f ) h.notePresentSetup( framedSetup( 8.0, f ) );   // ordinals 2..5: startup
    h.notePresentSetup( framedSetup( 70.0, 6 ) );                                 // ordinal 6: steady
    const Summary s = h.finish( 1000.0, 0 );
    ASSERT_NEAR( 70.0, s.presentSetupFirstMs, 1e-12 );
    ASSERT_EQ( 5, s.presentSetupSamplesAfterFirst );
    ASSERT_EQ( 1, s.presentSetupOver50 );
    ASSERT_EQ( 0, s.presentSetupOver50Startup );
    ASSERT_EQ( 1, s.presentSetupOver50Steady );
    ASSERT_EQ( 6, s.presentSetupMaxSteadyFrame );

    playback_slip::PresentSetupSample ran;
    ran.totalMs = 8.0;
    ran.partsMs[static_cast<size_t>( SetupPart::Sampling )] = 0.25;
    playback_slip::PresentSetupSample phantom;
    phantom.displayFrame = 1;
    SlipHistogram p;
    p.reset( 0, kNativeFps );
    ASSERT_TRUE( noteUnreportedSample( p, ran ) );
    p.notePresentSetup( phantom );
    p.notePresentSetup( framedSetup( 70.0, 2 ) );   // the first measured report: ordinal 1, never startup
    const Summary ps = p.finish( 1000.0, 0 );
    ASSERT_EQ( 1, ps.presentSetupSamplesAfterFirst );
    ASSERT_EQ( 0, ps.presentSetupOver50Startup );
    ASSERT_EQ( 1, ps.presentSetupOver50Steady );
}

// r4 iteration 1 (r4 adversary pass 8 A2): a REPORTED setup refused before the allocation (frame 0, shown by the RGB16
// fallback) takes no ordinal; it is still the legacy first. The allocating setup on frame 1 then holds ordinal 1, which
// is never startup: it is counted steady (fail-closed), and over_50 stays startup + steady.
TEST(PlaybackSlipHistogram, AReportedSetupRefusedBeforeTheAllocationNeverMakesTheAllocationStartup)
{
    using playback_slip::SetupPart;
    playback_slip::PresentSetupSample refused;
    refused.displayFrame = 0;
    refused.totalMs = 0.0;
    refused.partsMs[static_cast<size_t>( SetupPart::Program )] = 1.0;
    playback_slip::PresentSetupSample alloc;
    alloc.displayFrame = 1;
    alloc.totalMs = 70.0;
    alloc.partsMs[static_cast<size_t>( SetupPart::Program )] = 5.0;
    alloc.partsMs[static_cast<size_t>( SetupPart::Realloc )] = 65.0;
    SlipHistogram h;
    h.reset( 0, kNativeFps );
    h.notePresentSetup( refused );
    h.notePresentSetup( alloc );
    for( int f = 2; f <= 5; ++f ) h.notePresentSetup( framedSetup( 8.0, f ) );   // ordinals 2..5: startup
    h.notePresentSetup( framedSetup( 60.0, 6 ) );                                 // ordinal 6: steady
    const Summary s = h.finish( 1000.0, 0 );
    ASSERT_NEAR( 1.0, s.presentSetupFirstMs, 1e-12 );   // the legacy first is unchanged
    ASSERT_EQ( 2, s.presentSetupOver50 );
    ASSERT_EQ( 0, s.presentSetupOver50Startup );
    ASSERT_EQ( 2, s.presentSetupOver50Steady );
}

// r4 iteration 1 (r4 adversary pass 8 A3, pre-existing): a PUBLISHED total that is a difference of ms stamps
// (start 1000000001 ns, end 1050000001 ns) reads 50.000000000000114; it is read at ns resolution: exactly 50.0, no stall.
TEST(PlaybackSlipHistogram, APublishedStampDifferenceIsReadAtNanosecondResolution)
{
    playback_slip::PresentSetupSample edge = framedSetup( 50.0, 5 );
    edge.totalMs = 1050000001.0 / 1000000.0 - 1000000001.0 / 1000000.0;
    edge.partsMs.fill( 0.0 );
    ASSERT_TRUE( edge.totalMs > 50.0 );   // the fixture really has the floating excess
    ASSERT_TRUE( playback_slip::presentSetupEffectiveMs( edge ) == 50.0 );
    SlipHistogram h;
    h.reset( 0, kNativeFps );
    for( int f = 0; f <= 4; ++f ) h.notePresentSetup( framedSetup( 8.0, f ) );
    h.notePresentSetup( edge );
    const Summary s = h.finish( 1000.0, 0 );
    ASSERT_EQ( 0, s.presentSetupOver50 );
    ASSERT_TRUE( s.presentSetupMaxSteadyMs == 50.0 );
    // one ns more is a stall; exact decimal totals read back unchanged
    playback_slip::PresentSetupSample over = edge;
    over.totalMs = 1050000002.0 / 1000000.0 - 1000000001.0 / 1000000.0;
    ASSERT_TRUE( playback_slip::presentSetupEffectiveMs( over ) > 50.0 );
    ASSERT_TRUE( playback_slip::presentSetupEffectiveMs( framedSetup( 50.403, 1 ) ) == 50.403 );
    // differential: generated published stamp differences against the exact ns oracle
    unsigned long long state = 0x2545F4914F6CDD1DULL;
    int mismatches = 0;
    for( int c = 0; c < 20000; ++c )
    {
        state = state * 6364136223846793005ULL + 1442695040888963407ULL;
        const long long startNs = static_cast<long long>( ( state >> 17 ) % 100000000000ULL );
        state = state * 6364136223846793005ULL + 1442695040888963407ULL;
        const long long spanNs = c % 2 == 0 ? 50000000LL - 1 + static_cast<long long>( ( state >> 17 ) % 3 )
                                            : 1 + static_cast<long long>( ( state >> 17 ) % 100000000ULL );
        playback_slip::PresentSetupSample g = framedSetup( 1.0, 7 );
        g.partsMs.fill( 0.0 );
        g.totalMs = static_cast<double>( startNs + spanNs ) / 1000000.0 - static_cast<double>( startNs ) / 1000000.0;
        if( !( playback_slip::presentSetupEffectiveMs( g ) == static_cast<double>( spanNs ) / 1000000.0 ) ) ++mismatches;
    }
    ASSERT_EQ( 0, mismatches );
}

// PLAYBACK-PRESENT-TAIL-TIMING-1: each setup block carries the window from the previous present's swap return to its
// own start; the max-setup present's window is bucketed by a pre-registered first-match rule.
namespace
{
playback_slip::PresentSetupSample tailSample( double totalMs, double windowMs, double idleMs, int qtPaintSwaps = 0,
                                             int grabSwaps = 0, bool prevKnown = true, bool idleKnown = true,
                                             bool tailKnown = true )
{
    playback_slip::PresentSetupSample s = setupSample( totalMs );
    s.tailKnown = tailKnown;
    s.tail.prevKnown = prevKnown;
    s.tail.swapReturnToSetupMs = windowMs;
    s.tail.guiIdleKnown = idleKnown;
    s.tail.guiIdleMs = idleMs;
    s.tail.qtPaintSwaps = qtPaintSwaps;
    s.tail.grabSwaps = grabSwaps;
    s.tail.guiIdleWaits = 1;   // r3: a window whose probe saw a yield (the no-yield cases build their own)
    return s;
}
}

TEST(PlaybackSlipHistogram, PresentSetupBucketRuleIsFirstMatchWithStrictGuiBusyEdge)
{
    using playback_slip::SetupBucket;
    using playback_slip::presentSetupBucket;
    // UNKNOWN first: no tail, no previous window, or no idle probe -- even with swaps in the window.
    ASSERT_TRUE( presentSetupBucket( tailSample( 60.0, 80.0, 0.0, 1, 1, true, true, false ) ) == SetupBucket::Unknown );
    ASSERT_TRUE( presentSetupBucket( tailSample( 60.0, 80.0, 0.0, 1, 1, false ) ) == SetupBucket::Unknown );
    ASSERT_TRUE( presentSetupBucket( tailSample( 60.0, 80.0, 0.0, 1, 1, true, false ) ) == SetupBucket::Unknown );
    // PATH2 > PATH1 > GUI_BUSY.
    ASSERT_TRUE( presentSetupBucket( tailSample( 60.0, 80.0, 0.0, 1, 1 ) ) == SetupBucket::SwapPath2 );
    ASSERT_TRUE( presentSetupBucket( tailSample( 60.0, 80.0, 0.0, 1, 0 ) ) == SetupBucket::SwapPath1 );
    ASSERT_TRUE( presentSetupBucket( tailSample( 60.0, 80.0, 0.0 ) ) == SetupBucket::GuiBusy );
    // GUI_BUSY needs busy > 20 (strict) and busy at least half the window.
    ASSERT_TRUE( presentSetupBucket( tailSample( 60.0, 40.0, 20.0 ) ) == SetupBucket::SetupAfterSwap );   // busy 20.0
    ASSERT_TRUE( presentSetupBucket( tailSample( 60.0, 40.0, 19.999 ) ) == SetupBucket::GuiBusy );        // busy 20.001
    ASSERT_TRUE( presentSetupBucket( tailSample( 60.0, 50.0, 25.0 ) ) == SetupBucket::GuiBusy );          // 2*busy == R
    ASSERT_TRUE( presentSetupBucket( tailSample( 60.0, 50.5, 25.5 ) ) == SetupBucket::SetupAfterSwap );   // 2*busy < R
    ASSERT_TRUE( presentSetupBucket( tailSample( 60.0, 30.0, 25.0 ) ) == SetupBucket::SetupAfterSwap );
    ASSERT_NEAR( -1.0, playback_slip::presentSetupGuiBusyMs( tailSample( 60.0, 30.0, 25.0, 0, 0, true, false ) ), 1e-12 );
    ASSERT_EQ( std::string( "setup_after_swap" ), std::string( playback_slip::setupBucketName( SetupBucket::SetupAfterSwap ) ) );
    ASSERT_EQ( std::string( "gui_busy" ), std::string( playback_slip::setupBucketName( SetupBucket::GuiBusy ) ) );
    ASSERT_EQ( std::string( "swap_path1" ), std::string( playback_slip::setupBucketName( SetupBucket::SwapPath1 ) ) );
    ASSERT_EQ( std::string( "swap_path2" ), std::string( playback_slip::setupBucketName( SetupBucket::SwapPath2 ) ) );
    ASSERT_EQ( std::string( "unknown" ), std::string( playback_slip::setupBucketName( SetupBucket::Unknown ) ) );
    ASSERT_EQ( std::string( "none" ), std::string( playback_slip::setupBucketName( SetupBucket::None ) ) );
}

TEST(PlaybackSlipHistogram, PresentSetupMaxTailIsTheMaxSetupPresentsOwn)
{
    using playback_slip::SetupBucket;
    SlipHistogram h;
    h.reset( 0, kNativeFps );
    h.notePresentSetup( tailSample( 400.0, 900.0, 0.0, 4, 5 ) );    // first: allocation, apart
    h.notePresentSetup( tailSample( 120.0, 90.0, 80.0, 3, 0 ) );
    playback_slip::PresentSetupSample max = tailSample( 230.0, 60.0, 10.0 );
    max.tail.prevPostPaintMs = 7.0;
    max.tail.prevPostSwapMs = 16.0;
    max.fullscreen = true;
    h.notePresentSetup( max );
    h.notePresentSetup( tailSample( 90.0, 500.0, 0.0, 6, 2 ) );
    const Summary s = h.finish( 1000.0, 0 );
    ASSERT_NEAR( 230.0, s.presentSetupMaxMs, 1e-12 );
    ASSERT_TRUE( s.presentSetupMaxBucket == SetupBucket::GuiBusy );
    ASSERT_NEAR( 7.0, s.presentSetupMaxTail.prevPostPaintMs, 1e-12 );
    ASSERT_NEAR( 16.0, s.presentSetupMaxTail.prevPostSwapMs, 1e-12 );
    ASSERT_NEAR( 60.0, s.presentSetupMaxTail.swapReturnToSetupMs, 1e-12 );
    ASSERT_NEAR( 50.0, s.presentSetupMaxGuiBusyMs, 1e-12 );
    ASSERT_EQ( 0, s.presentSetupMaxTail.qtPaintSwaps );   // not the session maximum (6)
    ASSERT_EQ( 0, s.presentSetupMaxTail.grabSwaps );      // not the session maximum (2, or the first's 5)
    ASSERT_TRUE( s.presentSetupMaxFullscreen );
}

TEST(PlaybackSlipHistogram, PresentSetupFirstTailIsExcludedAndAnEmptySessionBucketsNone)
{
    using playback_slip::SetupBucket;
    SlipHistogram onlyFirst;
    onlyFirst.reset( 0, kNativeFps );
    playback_slip::PresentSetupSample first = tailSample( 400.0, 900.0, 0.0, 4, 5 );
    first.fullscreen = true;
    onlyFirst.notePresentSetup( first );
    const Summary f = onlyFirst.finish( 1000.0, 0 );
    ASSERT_EQ( 0, f.presentSetupSamplesAfterFirst );
    ASSERT_TRUE( f.presentSetupMaxBucket == SetupBucket::None );
    ASSERT_EQ( 0, f.presentSetupMaxTail.grabSwaps );
    ASSERT_EQ( 0, f.presentSetupMaxTail.qtPaintSwaps );
    ASSERT_FALSE( f.presentSetupMaxTail.prevKnown );
    ASSERT_NEAR( -1.0, f.presentSetupMaxGuiBusyMs, 1e-12 );
    ASSERT_FALSE( f.presentSetupMaxFullscreen );

    // After the first, a present without a tail (the GpuDisplayViewport route) buckets UNKNOWN.
    onlyFirst.notePresentSetup( tailSample( 5.0, 0.0, 0.0, 0, 0, false, false, false ) );
    ASSERT_TRUE( onlyFirst.finish( 1000.0, 0 ).presentSetupMaxBucket == SetupBucket::Unknown );

    SlipHistogram empty;
    empty.reset( 0, kNativeFps );
    ASSERT_TRUE( empty.finish( 1000.0, 0 ).presentSetupMaxBucket == SetupBucket::None );
}

// PLAYBACK-PRESENT-TAIL-TIMING-1 r3 (key3 B1): a window in which the GUI thread showed no yield at all -- the smoke
// runner's non-blocking processEvents never reaches aboutToBlock, and no runner sleep was counted -- has a structural
// zero idle. It must never name GUI_BUSY's fix row, and its busy is not known. Built from the fields 7fce5df1 already
// had, so this test compiles there and fails there (busy 30, gui_busy).
TEST(PlaybackSlipHistogram, PresentSetupWindowWithNoYieldNeverBucketsGuiBusy)
{
    playback_slip::PresentSetupSample s = setupSample( 60.0 );
    s.tailKnown = true;
    s.tail.prevKnown = true;
    s.tail.guiIdleKnown = true;
    s.tail.swapReturnToSetupMs = 30.0;
    s.tail.guiIdleMs = 0.0;
    ASSERT_FALSE( playback_slip::presentSetupBucket( s ) == playback_slip::SetupBucket::GuiBusy );
    ASSERT_NEAR( -1.0, playback_slip::presentSetupGuiBusyMs( s ), 1e-12 );
}

// PLAYBACK-PRESENT-TAIL-TIMING-1 r3: the window lifecycle GpuDisplayWindow drives (GpuPresentTailWindow.h), executed
// event by event, then bucketed the way notePlaybackSmokePresentedFrame feeds the histogram.
namespace
{
constexpr qint64 kMs = 1000000;

playback_slip::PresentSetupSample sampleFromTail( double totalMs, const GpuPresentTailTiming &t )
{
    playback_slip::PresentSetupSample s = setupSample( totalMs );
    s.tailKnown = true;
    s.tail.prevKnown = t.prev_known;
    s.tail.prevPostPaintMs = t.prev_post_paint_ms;
    s.tail.prevPostSwapMs = t.prev_post_swap_ms;
    s.tail.swapReturnToSetupMs = t.swap_return_to_setup_ms;
    s.tail.qtPaintSwaps = t.qt_paint_swaps;
    s.tail.qtPaintSwapMaxMs = t.qt_paint_swap_max_ms;
    s.tail.grabSwaps = t.grab_swaps;
    s.tail.guiIdleKnown = t.gui_idle_known;
    s.tail.guiIdleMs = t.gui_idle_ms;
    s.tail.guiIdleWaits = t.gui_idle_waits;
    s.tail.runnerSleepMs = t.runner_sleep_ms;
    s.tail.runnerSleeps = t.runner_sleeps;
    return s;
}
}

TEST(GpuPresentTailWindow, LifecycleAccumulatesInsideOneWindowAndResetsAtEveryPath3Swap)
{
    GpuPresentTailWindow w;
    // Nothing open yet: every event is ignored and a setup reports no previous window.
    w.blocked( 1 * kMs );
    w.awake( 5 * kMs );
    w.runnerSlept( 10 * kMs );
    w.qtPaintSwap( 3 * kMs );
    w.grabSwap();
    GpuPresentTailTiming t0;
    w.close( 20 * kMs, true, t0 );
    ASSERT_FALSE( t0.prev_known );
    ASSERT_EQ( 0, w.idleWaits );
    ASSERT_EQ( 0, w.runnerSleeps );
    ASSERT_EQ( 0, w.grabSwaps );

    // Present 1's path-3 swap returns at 100 ms; its window holds two block/wake pairs, one runner sleep, two path-1
    // pairs, one path-2 grab and a stray awake with no block before it.
    w.open( 100 * kMs, 7.0, 16.0 );
    ASSERT_TRUE( w.isOpen() );
    w.blocked( 102 * kMs );
    w.awake( 110 * kMs );
    w.runnerSlept( 10 * kMs );
    w.blocked( 125 * kMs );
    w.awake( 129 * kMs );
    w.awake( 131 * kMs );
    w.qtPaintSwap( 2 * kMs );
    w.qtPaintSwap( 5 * kMs );
    w.grabSwap();
    GpuPresentTailTiming t1;
    w.close( 140 * kMs, true, t1 );
    ASSERT_FALSE( w.isOpen() );
    ASSERT_TRUE( t1.prev_known );
    ASSERT_TRUE( t1.gui_idle_known );
    ASSERT_NEAR( 40.0, t1.swap_return_to_setup_ms, 1e-9 );
    ASSERT_NEAR( 12.0, t1.gui_idle_ms, 1e-9 );
    ASSERT_EQ( 2, t1.gui_idle_waits );
    ASSERT_NEAR( 10.0, t1.runner_sleep_ms, 1e-9 );
    ASSERT_EQ( 1, t1.runner_sleeps );
    ASSERT_EQ( 2, t1.qt_paint_swaps );
    ASSERT_NEAR( 5.0, t1.qt_paint_swap_max_ms, 1e-9 );
    ASSERT_EQ( 1, t1.grab_swaps );
    ASSERT_NEAR( 7.0, t1.prev_post_paint_ms, 1e-9 );
    ASSERT_NEAR( 16.0, t1.prev_post_swap_ms, 1e-9 );
    ASSERT_TRUE( playback_slip::presentSetupBucket( sampleFromTail( 60.0, t1 ) ) == playback_slip::SetupBucket::SwapPath2 );

    // Between that setup and the next swap no window is open: nothing counts.
    w.runnerSlept( 10 * kMs );
    w.blocked( 150 * kMs );
    w.awake( 160 * kMs );
    w.grabSwap();
    w.qtPaintSwap( 9 * kMs );

    // Present 2's swap opens a fresh window: nothing from window 1 or from the gap carries over.
    w.open( 200 * kMs, 3.0, 9.0 );
    GpuPresentTailTiming t2;
    w.close( 205 * kMs, true, t2 );
    ASSERT_TRUE( t2.prev_known );
    ASSERT_NEAR( 5.0, t2.swap_return_to_setup_ms, 1e-9 );
    ASSERT_NEAR( 0.0, t2.gui_idle_ms, 1e-12 );
    ASSERT_EQ( 0, t2.gui_idle_waits );
    ASSERT_NEAR( 0.0, t2.runner_sleep_ms, 1e-12 );
    ASSERT_EQ( 0, t2.runner_sleeps );
    ASSERT_EQ( 0, t2.qt_paint_swaps );
    ASSERT_NEAR( 0.0, t2.qt_paint_swap_max_ms, 1e-12 );
    ASSERT_EQ( 0, t2.grab_swaps );
    ASSERT_NEAR( 3.0, t2.prev_post_paint_ms, 1e-9 );
    ASSERT_NEAR( 9.0, t2.prev_post_swap_ms, 1e-9 );
    // A short window with no yield is still setup_after_swap: its busy cannot reach GUI_BUSY's edge.
    ASSERT_TRUE( playback_slip::presentSetupBucket( sampleFromTail( 60.0, t2 ) )
                 == playback_slip::SetupBucket::SetupAfterSwap );

    // A second setup with no swap between reports no previous window.
    GpuPresentTailTiming t3;
    w.close( 300 * kMs, true, t3 );
    ASSERT_FALSE( t3.prev_known );
    ASSERT_TRUE( playback_slip::presentSetupBucket( sampleFromTail( 60.0, t3 ) ) == playback_slip::SetupBucket::Unknown );
}

TEST(GpuPresentTailWindow, SetupDuringAnOpenBlockLeavesIdleNotKnownAndDropsTheBlock)
{
    GpuPresentTailWindow w;
    w.open( 0, 4.0, 8.0 );
    w.blocked( 2 * kMs );   // no awake before the setup: this thread is running, so the block's span is not idle
    GpuPresentTailTiming t;
    w.close( 30 * kMs, true, t );
    ASSERT_TRUE( t.prev_known );
    ASSERT_FALSE( t.gui_idle_known );
    ASSERT_NEAR( 0.0, t.gui_idle_ms, 1e-12 );
    ASSERT_EQ( 0, t.gui_idle_waits );
    ASSERT_TRUE( playback_slip::presentSetupBucket( sampleFromTail( 60.0, t ) ) == playback_slip::SetupBucket::Unknown );
    ASSERT_NEAR( -1.0, playback_slip::presentSetupGuiBusyMs( sampleFromTail( 60.0, t ) ), 1e-12 );

    // The close dropped the open block: its late awake is never charged to the next window.
    w.awake( 31 * kMs );
    w.open( 40 * kMs, 4.0, 8.0 );
    w.awake( 42 * kMs );
    GpuPresentTailTiming next;
    w.close( 45 * kMs, true, next );
    ASSERT_TRUE( next.gui_idle_known );
    ASSERT_NEAR( 0.0, next.gui_idle_ms, 1e-12 );
    ASSERT_EQ( 0, next.gui_idle_waits );

    // Without the idle probe (not QEventDispatcherWin32, or swap telemetry off) idle is never known.
    w.open( 50 * kMs, 4.0, 8.0 );
    w.blocked( 51 * kMs );
    w.awake( 60 * kMs );
    GpuPresentTailTiming noProbe;
    w.close( 90 * kMs, false, noProbe );
    ASSERT_FALSE( noProbe.gui_idle_known );
    ASSERT_TRUE( playback_slip::presentSetupBucket( sampleFromTail( 60.0, noProbe ) )
                 == playback_slip::SetupBucket::Unknown );
}

TEST(GpuPresentTailWindow, SmokeRunnerSleepIsNeverCountedAsGuiBusy)
{
    // Key3 catalogue row: the measured smoke loop is processEvents(AllEvents), which never blocks (no aboutToBlock),
    // then msleep(10). A 30.6 ms window of three runner sleeps and no real GUI work.
    GpuPresentTailWindow w;
    w.open( 0, 6.0, 16.0 );
    for( int i = 0; i < 3; ++i ) w.runnerSlept( 10 * kMs + 100000 );
    GpuPresentTailTiming t;
    w.close( 30 * kMs + 600000, true, t );
    ASSERT_TRUE( t.gui_idle_known );
    ASSERT_EQ( 0, t.gui_idle_waits );
    ASSERT_EQ( 3, t.runner_sleeps );
    ASSERT_NEAR( 30.3, t.runner_sleep_ms, 1e-9 );
    const playback_slip::PresentSetupSample s = sampleFromTail( 60.0, t );
    ASSERT_NEAR( 0.3, playback_slip::presentSetupGuiBusyMs( s ), 1e-9 );
    ASSERT_TRUE( playback_slip::presentSetupBucket( s ) == playback_slip::SetupBucket::SetupAfterSwap );

    // The same 30 ms window with no yield observed at all: idle is a structural zero, so it is unmeasured, not busy.
    GpuPresentTailTiming none;
    w.open( 100 * kMs, 6.0, 16.0 );
    w.close( 130 * kMs, true, none );
    const playback_slip::PresentSetupSample n = sampleFromTail( 60.0, none );
    ASSERT_NEAR( -1.0, playback_slip::presentSetupGuiBusyMs( n ), 1e-12 );
    ASSERT_TRUE( playback_slip::presentSetupBucket( n ) == playback_slip::SetupBucket::IdleUnmeasured );
    ASSERT_EQ( std::string( "idle_unmeasured" ),
               std::string( playback_slip::setupBucketName( playback_slip::SetupBucket::IdleUnmeasured ) ) );

    // Real GUI work still buckets GUI_BUSY: 60 ms window, one 10 ms runner sleep and a 5 ms wait leave 45 ms busy.
    GpuPresentTailTiming work;
    w.open( 200 * kMs, 6.0, 16.0 );
    w.runnerSlept( 10 * kMs );
    w.blocked( 230 * kMs );
    w.awake( 235 * kMs );
    w.close( 260 * kMs, true, work );
    const playback_slip::PresentSetupSample b = sampleFromTail( 60.0, work );
    ASSERT_NEAR( 45.0, playback_slip::presentSetupGuiBusyMs( b ), 1e-9 );
    ASSERT_TRUE( playback_slip::presentSetupBucket( b ) == playback_slip::SetupBucket::GuiBusy );

    // A runner sleep timed a hair longer than the window on its own clock never reads as negative busy.
    GpuPresentTailTiming over;
    w.open( 300 * kMs, 6.0, 16.0 );
    w.runnerSlept( 10 * kMs + 1000 );
    w.close( 310 * kMs, true, over );
    ASSERT_NEAR( 0.0, playback_slip::presentSetupGuiBusyMs( sampleFromTail( 60.0, over ) ), 1e-12 );
}

TEST(GpuPresentTailWindow, RefusedPresentAbandonsTheOpenWindow)
{
    // Key3 G1: present N swaps (window opens), present N+1 is refused before its setup start (fail()), present N+2
    // sets up. N+2's window must not span the refused call: it reports no previous window.
    GpuPresentTailWindow w;
    w.open( 0, 5.0, 12.0 );
    w.runnerSlept( 10 * kMs );
    w.blocked( 12 * kMs );
    w.abandon();
    ASSERT_FALSE( w.isOpen() );
    w.awake( 20 * kMs );         // the open block went with the window
    w.runnerSlept( 10 * kMs );
    w.grabSwap();
    GpuPresentTailTiming t;
    w.close( 80 * kMs, true, t );
    ASSERT_FALSE( t.prev_known );
    ASSERT_TRUE( playback_slip::presentSetupBucket( sampleFromTail( 60.0, t ) ) == playback_slip::SetupBucket::Unknown );

    // A refusal with no window open changes nothing, and the next path-3 swap opens a clean window.
    w.abandon();
    w.open( 100 * kMs, 5.0, 12.0 );
    w.runnerSlept( 10 * kMs );
    GpuPresentTailTiming next;
    w.close( 112 * kMs, true, next );
    ASSERT_TRUE( next.prev_known );
    ASSERT_NEAR( 12.0, next.swap_return_to_setup_ms, 1e-9 );
    ASSERT_EQ( 1, next.runner_sleeps );
    ASSERT_EQ( 0, next.grab_swaps );
}

TEST(GpuPresentTailWindow, ProfilePlayHoldSleepsAreRunnerSleepsNotGuiBusy)
{
    // r4 (ADV-A1, the r3 adversary's input): a 250 ms window holding a 100 ms modal dispatcher wait and fifteen 10 ms
    // sleeps of runHeadlessPlaybackProfile's pinned Play-hold loop. Those sleeps now reach the window through
    // sleepGuiThreadForSmokeRunner (wiring: test_playback_smoke_gui_present_attribution_wiring.cpp), so nothing is busy.
    GpuPresentTailWindow w;
    w.open( 0, 6.0, 16.0 );
    w.blocked( 0 );
    w.awake( 100 * kMs );
    for( int i = 0; i < 15; ++i ) w.runnerSlept( 10 * kMs );
    GpuPresentTailTiming hold;
    w.close( 250 * kMs, true, hold );
    ASSERT_EQ( 1, hold.gui_idle_waits );
    ASSERT_EQ( 15, hold.runner_sleeps );
    const playback_slip::PresentSetupSample holdSample = sampleFromTail( 60.0, hold );
    ASSERT_NEAR( 0.0, playback_slip::presentSetupGuiBusyMs( holdSample ), 1e-9 );
    ASSERT_FALSE( playback_slip::presentSetupBucket( holdSample ) == playback_slip::SetupBucket::GuiBusy );
}

TEST(GpuPresentTailWindow, AnUnswappedPaintNeverPairsWithALaterWindowsSwap)
{
    // r4 (G2, CoS 6534991791): a path-1 paint in window 1 whose frameSwapped never came, then a path-3 swap opens
    // window 2 and a frameSwapped arrives there. The stale stamp is gone: window 2 reports no paint+swap pair.
    GpuPresentTailWindow w;
    w.open( 0, 5.0, 12.0 );
    w.qtPaintStarted( 4 * kMs );
    GpuPresentTailTiming unswapped;
    w.close( 10 * kMs, true, unswapped );
    ASSERT_EQ( 0, unswapped.qt_paint_swaps );
    w.open( 100 * kMs, 5.0, 12.0 );
    w.qtPaintSwapped( 103 * kMs );
    GpuPresentTailTiming later;
    w.close( 110 * kMs, true, later );
    ASSERT_TRUE( later.prev_known );
    ASSERT_EQ( 0, later.qt_paint_swaps );
    ASSERT_NEAR( 0.0, later.qt_paint_swap_max_ms, 1e-12 );

    // Inside one window a paint and its swap still pair, once.
    w.open( 200 * kMs, 5.0, 12.0 );
    w.qtPaintStarted( 202 * kMs );
    w.qtPaintSwapped( 205 * kMs );
    w.qtPaintSwapped( 207 * kMs );
    GpuPresentTailTiming paired;
    w.close( 210 * kMs, true, paired );
    ASSERT_EQ( 1, paired.qt_paint_swaps );
    ASSERT_NEAR( 3.0, paired.qt_paint_swap_max_ms, 1e-9 );

    // A session start or stop drops an unswapped stamp inside an open window.
    w.open( 300 * kMs, 5.0, 12.0 );
    w.qtPaintStarted( 301 * kMs );
    w.dropQtPaintStamp();
    w.qtPaintSwapped( 340 * kMs );
    GpuPresentTailTiming dropped;
    w.close( 350 * kMs, true, dropped );
    ASSERT_EQ( 0, dropped.qt_paint_swaps );
    ASSERT_NEAR( 0.0, dropped.qt_paint_swap_max_ms, 1e-12 );
}

// PLAYBACK-STALE-POSITION-FOLD-CONTRACT-1 r1 (fable r9 H6 for corrections): a stale drop-frame start folded from 0 onto the cut's
// first position 40 is a correction, not an advance. MainWindow notes it before the tick's own move, so the DropTick path books
// only the tick's travel (0 here), frames 0..39 get no deadline, and advance-since-present stays 0. The summary's residual books
// the 40-frame move under Other, as it books a seek.
TEST(PlaybackSlipHistogram, R1ATimelineCorrectionIsNotAnAdvance)
{
    SlipHistogram h;
    h.reset( 0, 24.0 );
    h.setPlayStart( 0.0 );
    h.noteTimelineCorrection( 40 );
    ASSERT_EQ( 40, h.timelinePosition() );
    h.noteTimelineMove( AdvancePath::DropTick, 40, 100.0, 0.0, 0.0 );
    ASSERT_EQ( 0, h.timelineAdvanceSincePresent() );                   // 4279b9ee: 40
    for( int f = 0; f < 40; ++f ) ASSERT_FALSE( h.frameHasDeadline( f ) );
    const Summary s = h.finish( 200.0, 40 );
    ASSERT_EQ( 0LL, (long long)s.advanceByPath[static_cast<int>( AdvancePath::DropTick )] );   // 4279b9ee: 40
    ASSERT_EQ( 40LL, (long long)s.advanceByPath[static_cast<int>( AdvancePath::Other )] );
    // real travel after the correction is still an advance: 40 -> 41 books 1 and sets frame 40's deadline
    h.noteTimelineMove( AdvancePath::DropTick, 41, 140.0, 1.0, 0.0 );
    ASSERT_EQ( 1, h.timelineAdvanceSincePresent() );
    ASSERT_TRUE( h.frameHasDeadline( 40 ) );
}

// r1 iteration 1 (adversary pass 1 A1 on fc9e3e93): cut 1..50, slider 10, stale drop position 120, a 1.2-frame tick. The fold to 22 is a
// correction with no lap, so MainWindow's path is DropTick (it picks LoopWrap only when the tick lapped): the real step 22 -> 23 books
// 1 frame of DropTick advance, sets frame 22's deadline and leaves advance-since-present 1 (fc9e3e93 took LoopWrap: 0, no deadline).
TEST(PlaybackSlipHistogram, R1Iter1TheRealStepAfterAZeroLapFoldIsADropTickAdvance)
{
    const playback_frame_range::DropFrameTickResult tick = playback_frame_range::advanceDropFrameTick( 120.0, 1.2, 1, 50, true );
    SlipHistogram h;
    h.reset( 10, 24.0 );
    h.setPlayStart( 0.0 );
    h.noteTimelineCorrection( playback_frame_range::dropFrameCorrectionFrame( tick.correctedStart ) );
    h.noteTimelineMove( playback_frame_range::dropFrameTickLapped( tick ) ? AdvancePath::LoopWrap : AdvancePath::DropTick,
                        static_cast<int>( tick.position ), 50.0, tick.appliedFrames, 0.0 );
    ASSERT_EQ( 1, h.timelineAdvanceSincePresent() );                   // fc9e3e93: 0
    ASSERT_TRUE( h.frameHasDeadline( 22 ) );                           // fc9e3e93: false
    const Summary s = h.finish( 100.0, 23 );
    ASSERT_EQ( 1LL, (long long)s.advanceByPath[static_cast<int>( AdvancePath::DropTick )] );   // fc9e3e93: 0
    ASSERT_EQ( 0LL, (long long)s.advanceByPath[static_cast<int>( AdvancePath::LoopWrap )] );   // fc9e3e93: 1
}

// ---- PLAYBACK-STALE-POSITION-FOLD-CONTRACT-1 r2 (r1 adversary pass 2 A1 on 7de55386): the PRESENT side of a correction ----
// A position correction contributes zero playback travel, zero slips and zero startup catch-up. r1 kept it out of the timeline's
// DropTick path; the display endpoint, the start-relative measures and the rates after the first present still counted it.
namespace
{
PresentSample r2Present( int frame, double ms, int timeline, int correctionsLanded = 0, bool rebase = false, int rebaseFrame = 0,
                         bool rebaseLapped = false )
{
    PresentSample p;
    p.displayFrame = frame;
    p.presentMs = ms;
    p.timelinePosition = timeline;
    p.correctionsLanded = correctionsLanded;
    p.rebase = rebase;
    p.rebaseFrame = rebaseFrame;
    p.rebaseLapped = rebaseLapped;
    return p;
}
} // namespace

// A1's input exactly: 24 fps, Drop Frame and Loop on, cut 1..50, frame 10 presented, Cut In raised to 41, an 8 ms tick granting 0.192
// frames, frame 40 presented (the hand-off's landing: it crossed the correction and rebases to 40).
TEST(PlaybackSlipHistogram, R2ACorrectionLandingIsNeitherSlipsNorTimelineTravel)
{
    const playback_frame_range::DropFrameTickResult tick = playback_frame_range::advanceDropFrameTick( 10.0, 0.192, 41, 50, true );
    ASSERT_TRUE( tick.corrected );
    ASSERT_EQ( 40, static_cast<int>( tick.position ) );
    SlipHistogram h;
    h.reset( 10, 24.0 );
    h.notePresent( r2Present( 10, 100.0, 10 ) );
    h.noteTimelineCorrection( playback_frame_range::dropFrameCorrectionFrame( tick.correctedStart ) );
    h.noteTimelineMove( AdvancePath::DropTick, static_cast<int>( tick.position ), 108.0, tick.appliedFrames, 0.0 );
    ASSERT_EQ( 30, h.correctedFrames() );                                // 3c0290cd: 0
    h.notePresent( r2Present( 40, 141.7, 40, 1, true, 40 ) );
    const Summary s = h.finish( 150.0, 40 );
    ASSERT_EQ( 0LL, s.slipsTotal );                                      // 3c0290cd: 29
    ASSERT_EQ( 0, s.slipEvents );
    ASSERT_EQ( 0, s.wraps );
    ASSERT_EQ( 0, s.repeats );
    ASSERT_EQ( 0, s.startupCatchupFrames );
    ASSERT_EQ( 0, s.timelineFramesAfterFirst );                          // 3c0290cd: 30
    ASSERT_NEAR( 0.0, s.timelineAfterFirstRawFps, 1e-12 );               // 3c0290cd: 30 frames over 50 ms
    // the residual still books the move under Other, as a seek (r1's contract)
    ASSERT_EQ( 30LL, (long long)s.advanceByPath[static_cast<int>( AdvancePath::Other )] );
}

// A correction BEFORE the first present (legacy startup on): the first present lands it (consumed-count step, no rebase on a first
// present). Neither the startup catch-up nor the first present's timeline delta counts the 30 correction frames, and the wait credit is
// the wall time since Play alone.
TEST(PlaybackSlipHistogram, R2ACorrectionBeforeTheFirstPresentIsNotStartupCatchUp)
{
    SlipHistogram h;
    h.reset( 10, 24.0 );
    h.setPlayStart( 0.0 );
    h.noteTimelineCorrection( 40 );
    h.noteTimelineMove( AdvancePath::DropTick, 40, 8.0, 0.192, 0.0 );
    h.notePresent( r2Present( 40, 50.0, 40, 1 ) );
    h.noteTimelineMove( AdvancePath::DropTick, 41, 92.0, 1.0, 0.0 );
    h.notePresent( r2Present( 41, 92.0, 41 ) );
    const Summary s = h.finish( 100.0, 41 );
    ASSERT_EQ( 0, s.startupCatchupFrames );                              // 3c0290cd: 30
    ASSERT_EQ( 0, s.timelineDeltaAtFirstPresent );                       // 3c0290cd: 30
    ASSERT_EQ( 1, s.startupWaitCreditFrames );                           // 50 ms at 24 fps; 3c0290cd: 0
    ASSERT_EQ( 0LL, s.slipsTotal );
    ASSERT_EQ( 1, s.timelineFramesAfterFirst );
}

// The first present shows the frame requested BEFORE the correction (it does not land it); the second present lands it. The first
// present's timeline-ahead-of-display jump is not a 29-frame catch-up, and the landing is no slip.
TEST(PlaybackSlipHistogram, R2AnUnlandedCorrectionIsNotTheFirstPresentsJump)
{
    SlipHistogram h;
    h.reset( 10, 24.0 );
    h.noteTimelineCorrection( 40 );
    h.noteTimelineMove( AdvancePath::DropTick, 40, 8.0, 0.192, 0.0 );
    h.notePresent( r2Present( 10, 50.0, 40 ) );
    h.notePresent( r2Present( 40, 92.0, 40, 1, true, 40 ) );
    const Summary s = h.finish( 100.0, 40 );
    ASSERT_EQ( 0, s.startupCatchupFrames );                              // 3c0290cd: 29
    ASSERT_EQ( 0LL, s.slipsTotal );
    ASSERT_EQ( 0, s.timelineDeltaAtFirstPresent );                       // 3c0290cd: 30
    ASSERT_EQ( 0, s.timelineFramesAfterFirst );
}

// A BACKWARD correction (Loop-off clamp 100 -> 49 on cut 1..50) is not a wrap, a repeat or travel.
TEST(PlaybackSlipHistogram, R2ABackwardCorrectionLandingIsNotAWrap)
{
    const playback_frame_range::DropFrameTickResult tick = playback_frame_range::advanceDropFrameTick( 100.0, 0.192, 1, 50, false );
    ASSERT_TRUE( tick.corrected );
    SlipHistogram h;
    h.reset( 100, 24.0 );
    h.notePresent( r2Present( 100, 50.0, 100 ) );
    h.noteTimelineCorrection( playback_frame_range::dropFrameCorrectionFrame( tick.correctedStart ) );
    h.noteTimelineMove( AdvancePath::DropTick, static_cast<int>( tick.position ), 58.0, tick.appliedFrames, 0.0 );
    ASSERT_EQ( -51, h.correctedFrames() );                               // 3c0290cd: 0
    h.notePresent( r2Present( 49, 92.0, 49, 1, true, 49 ) );
    const Summary s = h.finish( 100.0, 49 );
    ASSERT_EQ( 0, s.wraps );                                             // 3c0290cd: 1
    ASSERT_EQ( 0, s.repeats );
    ASSERT_EQ( 0LL, s.slipsTotal );
    ASSERT_EQ( 0, s.timelineFramesAfterFirst );                          // 3c0290cd: 51
}

// A landing whose engine LAPPED after the correction (stale 100 + 60 on cut 1..50 with Loop: rebase 2, one 49-wide lap, frame 13) is a
// wrap, as a lap's landing is in the base, never 11 (rebased) or 2 (unrebased) slips.
TEST(PlaybackSlipHistogram, R2ALandingThatLappedAfterTheCorrectionIsAWrap)
{
    const playback_frame_range::DropFrameTickResult tick = playback_frame_range::advanceDropFrameTick( 100.0, 60.0, 1, 50, true );
    ASSERT_TRUE( tick.corrected );
    ASSERT_EQ( 1, tick.wrapLaps );
    ASSERT_EQ( 13, static_cast<int>( tick.position ) );
    SlipHistogram h;
    h.reset( 10, 24.0 );
    h.notePresent( r2Present( 10, 50.0, 10 ) );
    h.noteTimelineCorrection( playback_frame_range::dropFrameCorrectionFrame( tick.correctedStart ) );
    h.noteTimelineMove( AdvancePath::LoopWrap, 13, 58.0, tick.appliedFrames, 0.0 );
    h.notePresent( r2Present( 13, 92.0, 13, 1, true, 2, true ) );
    const Summary s = h.finish( 100.0, 13 );
    ASSERT_EQ( 1, s.wraps );                                             // 3c0290cd: 0
    ASSERT_EQ( 0LL, s.slipsTotal );                                      // 3c0290cd: 2
}

// Controls: without a correction a forward step is still slips and timeline travel; a landing that also skipped real frames after the
// correction books those (40 -> 45: 4 slips, 5 frames of travel), never the correction.
TEST(PlaybackSlipHistogram, R2WithoutACorrectionAForwardStepIsStillSlipsAndARealSkipAfterALandingIsToo)
{
    SlipHistogram plain;
    plain.reset( 10, 24.0 );
    plain.notePresent( r2Present( 10, 50.0, 10 ) );
    plain.noteTimelineMove( AdvancePath::DropTick, 40, 58.0, 30.0, 0.0 );
    plain.notePresent( r2Present( 40, 92.0, 40 ) );
    const Summary p = plain.finish( 100.0, 40 );
    ASSERT_EQ( 29LL, p.slipsTotal );
    ASSERT_EQ( 30, p.timelineFramesAfterFirst );
    ASSERT_EQ( 0, plain.correctedFrames() );

    SlipHistogram h;
    h.reset( 10, 24.0 );
    h.notePresent( r2Present( 10, 50.0, 10 ) );
    h.noteTimelineCorrection( 40 );
    h.noteTimelineMove( AdvancePath::DropTick, 45, 58.0, 5.0, 0.0 );
    h.notePresent( r2Present( 45, 92.0, 45, 1, true, 40 ) );
    const Summary s = h.finish( 100.0, 45 );
    ASSERT_EQ( 4LL, s.slipsTotal );                                      // 3c0290cd: 34; c4fa34c3: 5 (adversary pass 3 A1)
    ASSERT_EQ( 5, s.timelineFramesAfterFirst );                          // 3c0290cd: 35
    // r2 iteration 1 (adversary pass 3 A1 on c4fa34c3): the landing rebases to the correction's frame itself, as the paint tracker
    // does, and a landing ON it is neither a slip nor a repeat
    ASSERT_EQ( 0, s.repeats );
}

// r2 iteration 1 (adversary pass 3 A3 on c4fa34c3): the correction sum is 64-bit. One Play on a 1,000,100-frame clip, Cut In alternated
// between 1,000,001 and 1,000,002, a seek to 0 before each of 2,148 correction ticks: the sum is 2,148,001,074 (c4fa34c3's int
// overflowed), and the travel at the first present (1,000,001 - 2,148,001,074) is exact.
TEST(PlaybackSlipHistogram, R2Iter1TheCorrectionSumIsSixtyFourBit)
{
    SlipHistogram h;
    h.reset( 0, 24.0 );
    int position = 0;
    for( int i = 0; i < 2148; ++i )
    {
        h.noteTimelineMove( AdvancePath::Other, 0, i * 8.0 );
        position = 1000000 + ( i % 2 );
        h.noteTimelineCorrection( position );
    }
    ASSERT_EQ( 2148001074LL, (long long)h.correctedFrames() );          // c4fa34c3: -2146966222 (int wrap)
    h.notePresent( r2Present( position, 20000.0, position, 2148 ) );      // its request crossed every correction
    const Summary s = h.finish( 20100.0, position );
    ASSERT_EQ( 2147001073, s.timelineDeltaAtFirstPresent );
    ASSERT_EQ( 0, s.timelineFramesAfterFirst );
    ASSERT_EQ( 0, s.startupCatchupFrames );
}

// r2 iteration 2 (adversary pass 4 A3 on b30cd3a1): real skips after a correction belong to the rebased interval; the first present's
// earlier jump (timeline 15 over display 10: frames 11..14) cannot cover them. Play at 0 ms, start 10, 24 fps; the first present at
// 210 ms shows 10 with the timeline at 15; 15 is corrected to 40, five frames are granted, and 45 lands the correction. The four
// frames 41..44 are slips; the jump's four frames are startup catch-up passed before the correction.
TEST(PlaybackSlipHistogram, R2Iter2TheFirstPresentsJumpNeverCoversARebasedInterval)
{
    SlipHistogram h;
    h.reset( 10, 24.0 );
    h.setPlayStart( 0.0 );
    h.noteTimelineMove( AdvancePath::DropTick, 15, 200.0, 5.0, 0.0 );
    h.notePresent( r2Present( 10, 210.0, 15 ) );
    h.noteTimelineCorrection( 40 );
    h.noteTimelineMove( AdvancePath::DropTick, 45, 240.0, 5.0, 0.0 );
    h.notePresent( r2Present( 45, 250.0, 45, 1, true, 40 ) );
    const Summary s = h.finish( 260.0, 45 );
    ASSERT_EQ( 4LL, s.slipsTotal );                                      // b30cd3a1: 0
    ASSERT_EQ( 1, s.slipEvents );
    ASSERT_EQ( 4, s.startupCatchupFrames );                              // the jump's own frames, passed before the correction
}

// r2 iteration 2 (adversary pass 4 A2 on b30cd3a1): a pinned measured Play stops by writing the PRESENTED frame back to the slider. A
// correction its request never crossed leaves the timeline with that write: request 480 at correction stamp 0, Cut In raised so the
// early advance corrects 480 to 1000, then the pinned stop writes 480 back. The travel is 480 (the base's), never 480 - 520 = -40.
TEST(PlaybackSlipHistogram, R2Iter2APinnedStopUndoesTheCorrectionsItsFrameNeverCrossed)
{
    SlipHistogram h;
    h.reset( 0, 24.0 );
    h.noteTimelineMove( AdvancePath::DropTick, 1, 40.0, 1.0, 0.0 );
    h.notePresent( r2Present( 0, 40.0, 1 ) );
    h.noteTimelineMove( AdvancePath::DropTick, 480, 20000.0, 479.0, 0.0 );
    h.notePresent( r2Present( 480, 20000.0, 480 ) );                      // requested before the correction
    h.noteTimelineCorrection( 1000 );
    h.noteTimelineMove( AdvancePath::DropTick, 1000, 20008.0, 0.192, 0.0 );
    h.noteTimelinePinnedToDisplay( 480 );
    ASSERT_EQ( 0LL, (long long)h.correctedFrames() );                    // b30cd3a1: 520
    ASSERT_EQ( 480, h.timelineTravel( 480 ) );                           // b30cd3a1: -40
    const Summary s = h.finish( 20010.0, 480 );
    ASSERT_EQ( 479, s.timelineFramesAfterFirst );                        // b30cd3a1: 39
    // a correction the presented frame DID cross stays out: the same run where 1000 was presented before the pin
    SlipHistogram landed;
    landed.reset( 0, 24.0 );
    landed.noteTimelineMove( AdvancePath::DropTick, 1, 40.0, 1.0, 0.0 );
    landed.notePresent( r2Present( 0, 40.0, 1 ) );
    landed.noteTimelineMove( AdvancePath::DropTick, 480, 20000.0, 479.0, 0.0 );
    landed.notePresent( r2Present( 480, 20000.0, 480 ) );
    landed.noteTimelineCorrection( 1000 );
    landed.noteTimelineMove( AdvancePath::DropTick, 1000, 20008.0, 0.192, 0.0 );
    landed.notePresent( r2Present( 1000, 20040.0, 1000, 1, true, 1000 ) );
    landed.noteTimelinePinnedToDisplay( 1000 );
    ASSERT_EQ( 520LL, (long long)landed.correctedFrames() );
    ASSERT_EQ( 480, landed.timelineTravel( 1000 ) );
}

// r3 (escalated adversary pass 5 A1 on 2a3371ff): the first present's jump is spent apart from a rebased interval only when the
// landed correction was made AFTER the first present. Here the correction 10 -> 40 came BEFORE it: the first present's jump (the
// timeline 45 over the display 10, with the 30-frame correction taken out: frames 41..44) IS the rebased interval's own travel, so
// it covers the landing's four skips once, as startup catch-up, and nothing is a slip.
TEST(PlaybackSlipHistogram, R3AJumpMeasuredAfterTheCorrectionCoversTheRebasedInterval)
{
    SlipHistogram h;
    h.reset( 10, 24.0 );
    h.setPlayStart( 0.0 );
    h.noteTimelineCorrection( 40 );
    h.noteTimelineMove( AdvancePath::DropTick, 45, 200.0, 5.0, 0.0 );
    h.notePresent( r2Present( 10, 210.0, 45 ) );                          // requested before the correction: unlanded
    h.notePresent( r2Present( 45, 250.0, 45, 1, true, 40 ) );
    const Summary s = h.finish( 260.0, 45 );
    ASSERT_EQ( 0LL, s.slipsTotal );                                      // 2a3371ff: 4
    ASSERT_EQ( 0, s.slipEvents );                                        // 2a3371ff: 1
    ASSERT_EQ( 4, s.startupCatchupFrames );                              // booked once, never twice
    ASSERT_EQ( 0, s.timelineFramesAfterFirst );
}

// r3 sibling: two corrections, one before the first present and one after it, both landed by the second present. The rebase is to
// the LAST one's frame, made after the first present, so the jump (measured before it) never covers the rebased interval: pass 4
// A3's rule. Start 10; corrected to 40 and granted to 45; the first present shows 10; corrected to 60 and granted to 65; 65 lands
// both (rebase 60): 61..64 are four slips, and the jump's four frames are startup catch-up.
TEST(PlaybackSlipHistogram, R3TheLastLandedCorrectionDecidesWhetherTheJumpIsSpentApart)
{
    SlipHistogram h;
    h.reset( 10, 24.0 );
    h.setPlayStart( 0.0 );
    h.noteTimelineCorrection( 40 );
    h.noteTimelineMove( AdvancePath::DropTick, 45, 200.0, 5.0, 0.0 );
    h.notePresent( r2Present( 10, 210.0, 45 ) );
    h.noteTimelineCorrection( 60 );
    h.noteTimelineMove( AdvancePath::DropTick, 65, 240.0, 5.0, 0.0 );
    h.notePresent( r2Present( 65, 250.0, 65, 2, true, 60 ) );
    const Summary s = h.finish( 260.0, 65 );
    ASSERT_EQ( 4LL, s.slipsTotal );
    ASSERT_EQ( 1, s.slipEvents );
    ASSERT_EQ( 4, s.startupCatchupFrames );
    // and the landing of only the EARLIER correction (stamp 1) keeps the base rule: the jump covers 41..44
    SlipHistogram early;
    early.reset( 10, 24.0 );
    early.setPlayStart( 0.0 );
    early.noteTimelineCorrection( 40 );
    early.noteTimelineMove( AdvancePath::DropTick, 45, 200.0, 5.0, 0.0 );
    early.notePresent( r2Present( 10, 210.0, 45 ) );
    early.noteTimelineCorrection( 60 );
    early.notePresent( r2Present( 45, 250.0, 60, 1, true, 40 ) );
    const Summary e = early.finish( 260.0, 60 );
    ASSERT_EQ( 0LL, e.slipsTotal );                                      // 2a3371ff: 4
    ASSERT_EQ( 4, e.startupCatchupFrames );
}

// r3 sibling: a pinned stop that drops the unlanded corrections also drops them from the first present's count, so a correction
// made after the pin (index 0 again) is still known to follow the first present. The jump is spent apart: 41..44 are slips.
TEST(PlaybackSlipHistogram, R3APinnedStopKeepsTheFirstPresentsCorrectionCountInRange)
{
    SlipHistogram h;
    h.reset( 10, 24.0 );
    h.setPlayStart( 0.0 );
    h.noteTimelineCorrection( 30 );
    h.noteTimelineMove( AdvancePath::DropTick, 35, 200.0, 5.0, 0.0 );
    h.notePresent( r2Present( 10, 210.0, 35 ) );                          // the correction to 30 is unlanded here
    h.noteTimelinePinnedToDisplay( 10 );                                  // and dropped by the pin: the timeline is back on 10
    h.noteTimelineCorrection( 40 );
    h.noteTimelineMove( AdvancePath::DropTick, 45, 240.0, 5.0, 0.0 );
    h.notePresent( r2Present( 45, 250.0, 45, 1, true, 40 ) );
    const Summary s = h.finish( 260.0, 45 );
    ASSERT_EQ( 4LL, s.slipsTotal );                                      // green on 2a3371ff; the r3 rule without the pin clamp: 0
    ASSERT_EQ( 4, s.startupCatchupFrames );
}

// r3 iteration 1 (adversary pass 6 A2 on f8d80862, its input verbatim): the jump covers only the frames it passed AFTER the landed
// correction. 10 -> 15 is travelled, 15 is corrected to 40 and 0.2 is granted, the first present shows 10 with the timeline at 40:
// its jump 11..14 was passed BEFORE the correction, so it never covers 41..44, which the second present (45, landing rebase 40)
// skips: four slips, one event, and the jump's four frames are startup catch-up.
TEST(PlaybackSlipHistogram, R3Iter1TheJumpCoversOnlyTheTravelAfterTheLandedCorrection)
{
    SlipHistogram h;
    h.reset( 10, 25.0 );
    h.setPlayStart( 0.0 );
    h.noteTimelineMove( AdvancePath::DropTick, 15, 200.0, 5.0, 0.0 );
    h.noteTimelineCorrection( 40 );
    h.noteTimelineMove( AdvancePath::DropTick, 40, 208.0, 0.2, 0.0 );
    h.notePresent( r2Present( 10, 210.0, 40 ) );
    h.noteTimelineMove( AdvancePath::DropTick, 45, 408.0, 5.0, 0.0 );
    h.notePresent( r2Present( 45, 440.0, 45, 1, true, 40 ) );
    const Summary s = h.finish( 450.0, 45 );
    ASSERT_EQ( 4LL, s.slipsTotal );                                      // f8d80862: 0
    ASSERT_EQ( 1, s.slipEvents );                                        // f8d80862: 0
    ASSERT_EQ( 4, s.startupCatchupFrames );
    // split travel: 10 -> 12 before the correction to 40, 40 -> 43 after it; first present 10 at timeline 43. The jump (11, 12 and
    // 41, 42: four frames) covers only the two passed after the correction: 45 landing rebase 40 skips 41..44, two of them slips.
    SlipHistogram split;
    split.reset( 10, 25.0 );
    split.setPlayStart( 0.0 );
    split.noteTimelineMove( AdvancePath::DropTick, 12, 100.0, 2.0, 0.0 );
    split.noteTimelineCorrection( 40 );
    split.noteTimelineMove( AdvancePath::DropTick, 43, 200.0, 3.0, 0.0 );
    split.notePresent( r2Present( 10, 210.0, 43 ) );
    split.noteTimelineMove( AdvancePath::DropTick, 45, 408.0, 2.0, 0.0 );
    split.notePresent( r2Present( 45, 440.0, 45, 1, true, 40 ) );
    const Summary t = split.finish( 450.0, 45 );
    ASSERT_EQ( 2LL, t.slipsTotal );
    ASSERT_EQ( 4, t.startupCatchupFrames );
}

// PLAYBACK-FPS-METER-MONOTONIC-CLOCK-1-R10-OUTER-BRANCH-RESIDUE-1 r1 (adversary pass 10 A2 on 87a6d64b), its input: a pure repeat of
// the first frame before the present that lands the correction does not spend the first present's jump. 10 corrected to 40 and
// granted to 45 before the first present, which shows 10; a duplicate of 10; then 45 lands the correction. 87a6d64b booked the
// jump's four frames (41..44) as four slips (m_presents == 3 passed neither first-present guard); they are startup catch-up.
TEST(PlaybackSlipHistogram, R10ARepeatedFirstFrameKeepsTheFirstPresentsJumpForTheLanding)
{
    SlipHistogram h;
    h.reset( 10, 24.0 );
    h.setPlayStart( 0.0 );
    h.noteTimelineCorrection( 40 );
    h.noteTimelineMove( AdvancePath::DropTick, 45, 200.0, 5.0, 0.0 );
    h.notePresent( r2Present( 10, 210.0, 45 ) );
    h.notePresent( r2Present( 10, 220.0, 45 ) );
    h.notePresent( r2Present( 45, 250.0, 45, 1, true, 40 ) );
    const Summary s = h.finish( 260.0, 45 );
    ASSERT_EQ( 0LL, s.slipsTotal );                                      // 87a6d64b: 4
    ASSERT_EQ( 0, s.slipEvents );                                        // 87a6d64b: 1
    ASSERT_EQ( 4, s.startupCatchupFrames );                              // 87a6d64b: 0
    // the same shape without the repeat is unchanged (the second present lands it)
    SlipHistogram once;
    once.reset( 10, 24.0 );
    once.setPlayStart( 0.0 );
    once.noteTimelineCorrection( 40 );
    once.noteTimelineMove( AdvancePath::DropTick, 45, 200.0, 5.0, 0.0 );
    once.notePresent( r2Present( 10, 210.0, 45 ) );
    once.notePresent( r2Present( 45, 250.0, 45, 1, true, 40 ) );
    const Summary u = once.finish( 260.0, 45 );
    ASSERT_EQ( 0LL, u.slipsTotal );
    ASSERT_EQ( 4, u.startupCatchupFrames );
    // a repeat AFTER the display moved closes the window as before: a later skip is a slip
    SlipHistogram moved;
    moved.reset( 10, 24.0 );
    moved.noteTimelineMove( AdvancePath::DropTick, 13, 100.0, 3.0, 0.0 );
    moved.notePresent( r2Present( 10, 110.0, 13 ) );                     // jump 11..12
    moved.notePresent( r2Present( 13, 150.0, 13 ) );                     // spends the jump
    moved.noteTimelineMove( AdvancePath::DropTick, 16, 190.0, 3.0, 0.0 );
    moved.notePresent( r2Present( 13, 192.0, 16 ) );                     // a repeat of 13
    moved.notePresent( r2Present( 16, 230.0, 16 ) );                     // 14..15 skipped
    const Summary v = moved.finish( 240.0, 16 );
    ASSERT_EQ( 2LL, v.slipsTotal );
    ASSERT_EQ( 2, v.startupCatchupFrames );
}

// R10-OUTER-BRANCH-RESIDUE-1 r2 (adversary pass 11 A3 on 6ff14cd4, its input): 200 frames at 25 fps, Drop Frame and Loop on, start
// frame 10. Cut In is raised to 41 before frame 10 is ready: the 8 ms tick requests 40 at 40.2 (the correction 10 -> 40), the 192 ms
// tick requests 45, and the first present shows 10 with the timeline at 45 (its jump is 41..44, passed after the correction). Frame
// 40 then lands the rebase ON 40, and frame 45 skips 41..44. 6ff14cd4 closed the first-present window on the landing, so the jump's
// four frames were four slips; the landing shows none of the jump, so they are startup catch-up.
TEST(PlaybackSlipHistogram, R2ARebaseLandingOnItsFrameKeepsTheFirstPresentsJumpForTheNextMove)
{
    SlipHistogram h;
    h.reset( 10, 25.0 );
    h.setPlayStart( 0.0 );
    h.noteTimelineCorrection( 40 );
    h.noteTimelineMove( AdvancePath::DropTick, 40, 8.0, 0.2, 0.0 );
    h.noteTimelineMove( AdvancePath::DropTick, 45, 192.0, 4.8, 0.0 );
    h.notePresent( r2Present( 10, 200.0, 45 ) );                          // requested before the correction: unlanded
    h.notePresent( r2Present( 40, 205.0, 45, 1, true, 40 ) );             // lands the rebase ON 40
    h.notePresent( r2Present( 45, 210.0, 45 ) );                          // skips 41..44
    const Summary s = h.finish( 220.0, 45 );
    ASSERT_EQ( 0LL, s.slipsTotal );                                      // 6ff14cd4: 4
    ASSERT_EQ( 0, s.slipEvents );                                        // 6ff14cd4: 1
    ASSERT_EQ( 4, s.startupCatchupFrames );                              // 6ff14cd4: 0
    ASSERT_EQ( 0, s.repeats );
    ASSERT_EQ( 0, s.wraps );
    // a rebase landing that MOVES from its frame (45 landing rebase 40) still spends the window: a later skip is a slip
    SlipHistogram moved;
    moved.reset( 10, 25.0 );
    moved.setPlayStart( 0.0 );
    moved.noteTimelineCorrection( 40 );
    moved.noteTimelineMove( AdvancePath::DropTick, 45, 192.0, 5.0, 0.0 );
    moved.notePresent( r2Present( 10, 200.0, 45 ) );
    moved.notePresent( r2Present( 45, 240.0, 45, 1, true, 40 ) );         // spends the jump 41..44
    moved.noteTimelineMove( AdvancePath::DropTick, 48, 360.0, 3.0, 0.0 );
    moved.notePresent( r2Present( 48, 400.0, 48 ) );                      // 46..47 skipped
    const Summary t = moved.finish( 410.0, 48 );
    ASSERT_EQ( 2LL, t.slipsTotal );
    ASSERT_EQ( 4, t.startupCatchupFrames );
}

// PLAYBACK-WINDOWED-S2-BLUR-UPLOAD-STALL-1 r5 (r4 adversary pass 10 A1, the pass's own input): frame 0 adopts a staged
// window pair and succeeds (total 8, parts [1,2,0,4,0,0.5,0.5]); frame 1 keeps the pair, fails after sampling and shows
// nothing (total 0, parts [0.5,1,0,1,0,0.25,0.25]); frame 2 allocates a fresh pair (total 70, parts [2,3,0,0,0,64,1]).
// An allocation is never startup: frame 2 is steady (startup 0, steady 1, steady max 70 on frame 2).
static playback_slip::PresentSetupSample r5Setup( int frame, double totalMs, std::array<double, 7> parts, bool allocated )
{
    playback_slip::PresentSetupSample s;
    s.displayFrame = frame;
    s.totalMs = totalMs;
    for( size_t i = 0; i < parts.size(); ++i ) s.partsMs[i] = parts[i];
    s.textureAllocated = allocated;
    return s;
}

TEST(PlaybackSlipHistogram, AFreshAllocationAfterAnAdoptedPairIsNeverStartup)
{
    SlipHistogram h;
    h.reset( 0, kNativeFps );
    h.notePresentSetup( r5Setup( 0, 8.0, { 1, 2, 0, 4, 0, 0.5, 0.5 }, false ) );        // adopted: the legacy first
    h.noteUnreportedSetupBlock( r5Setup( 1, 0.0, { 0.5, 1, 0, 1, 0, 0.25, 0.25 }, false ) );
    h.notePresentSetup( r5Setup( 2, 70.0, { 2, 3, 0, 0, 0, 64, 1 }, true ) );           // a fresh allocation
    const Summary s = h.finish( 1000.0, 0 );
    ASSERT_EQ( 1, s.presentSetupOver50 );
    ASSERT_EQ( 0, s.presentSetupOver50Startup );
    ASSERT_EQ( 1, s.presentSetupOver50Steady );
    ASSERT_TRUE( s.presentSetupMaxSteadyMs == 70.0 );
    ASSERT_EQ( 2, s.presentSetupMaxSteadyFrame );

    // control: the same 70 ms block WITHOUT an allocation (the card's own blur_upload ramp on an early frame) is still
    // startup, so the flag moves only allocations
    SlipHistogram c;
    c.reset( 0, kNativeFps );
    c.notePresentSetup( r5Setup( 0, 8.0, { 1, 2, 0, 4, 0, 0.5, 0.5 }, false ) );
    c.noteUnreportedSetupBlock( r5Setup( 1, 0.0, { 0.5, 1, 0, 1, 0, 0.25, 0.25 }, false ) );
    c.notePresentSetup( r5Setup( 2, 70.0, { 2, 3, 0, 64, 0, 0, 1 }, false ) );
    const Summary cs = c.finish( 1000.0, 0 );
    ASSERT_EQ( 1, cs.presentSetupOver50 );
    ASSERT_EQ( 1, cs.presentSetupOver50Startup );
    ASSERT_EQ( 0, cs.presentSetupOver50Steady );
}

// r5: an allocation anywhere in the startup window (ordinals 2..5) is steady, and the ordinals after it are unchanged; an
// allocating LEGACY FIRST stays the excluded first (the base's allocation).
TEST(PlaybackSlipHistogram, AnAllocationInsideTheStartupWindowIsSteadyAndKeepsTheOrdinals)
{
    for( int at = 1; at <= 4; ++at )
    {
        SlipHistogram h;
        h.reset( 0, kNativeFps );
        h.notePresentSetup( r5Setup( 0, 70.0, { 0, 0, 0, 0, 0, 69, 1 }, true ) );   // the legacy first, excluded
        for( int f = 1; f <= 5; ++f )
            h.notePresentSetup( r5Setup( f, 60.0, { 0, 0, 0, 59, 0, 0, 1 }, f == at ) );
        const Summary s = h.finish( 1000.0, 0 );
        ASSERT_TRUE( s.presentSetupFirstMs == 70.0 );
        ASSERT_EQ( 5, s.presentSetupOver50 );
        ASSERT_EQ( 3, s.presentSetupOver50Startup );   // the three non-allocating window setups
        ASSERT_EQ( 2, s.presentSetupOver50Steady );    // the allocation and ordinal 6
        ASSERT_EQ( at, s.presentSetupMaxSteadyFrame ); // the first steady 60 ms block is the allocation
    }
}

// r5: every presenter allocation branch inside the timed realloc span sets texture_allocated, and MainWindow carries it
// into both setup readers and the stage telemetry (so the presented frame and a replaced snapshot see the same flag).
TEST(PlaybackSlipHistogram, EveryPresenterAllocationSetsTheTextureAllocatedFlag)
{
    const auto read = []( const char *path ) -> QString
    {
        QFile file( repo_file_path( QString::fromLatin1( path ) ) );
        if( !file.open( QIODevice::ReadOnly | QIODevice::Text ) ) return QString();
        return QTextStream( &file ).readAll();
    };
    const QString window = read( "platform/qt/GpuDisplayWindow.cpp" );
    const QString viewport = read( "platform/qt/GpuDisplayViewport.cpp" );
    const QString mainWindow = read( "platform/qt/MainWindow.cpp" );
    ASSERT_FALSE( window.isEmpty() );
    ASSERT_FALSE( viewport.isEmpty() );
    ASSERT_FALSE( mainWindow.isEmpty() );
    const QString set = QStringLiteral( "setupTiming.texture_allocated = true;" );
    // the window: the RGBA16 output realloc (plain or after a discarded pair) and the R16 source realloc
    ASSERT_EQ( 2, static_cast<int>( window.count( set ) ) );
    ASSERT_TRUE( window.indexOf( set, window.indexOf( QStringLiteral( "\"window_rgba16_texture_realloc\"" ) ) - 200 )
                 < window.indexOf( QStringLiteral( "\"window_r16_texture_realloc\"" ) ) );
    // the viewport: the raw route's R16 texture, the AMaZE route's RGBA16 output and R16 source
    ASSERT_EQ( 3, static_cast<int>( viewport.count( set ) ) );
    // each set sits before its route's sampling stamp (inside the timed realloc span)
    int from = 0;
    for( int k = 0; k < 3; ++k )
    {
        const int at = viewport.indexOf( set, from );
        ASSERT_TRUE( at > 0 );
        const int sampling = viewport.indexOf( QStringLiteral( "const double samplingStartMs = elapsedMs();" ), at );
        ASSERT_TRUE( sampling > at );
        from = at + 1;
    }
    // r7 (CoS G10): the two readers moved from MainWindow.cpp to PresentSetupSampleReader.h
    const QString reader = read( "platform/qt/PresentSetupSampleReader.h" );
    ASSERT_FALSE( reader.isEmpty() );
    ASSERT_EQ( 1, static_cast<int>( reader.count( QStringLiteral( "s.textureAllocated = st.texture_allocated;" ) ) ) );
    ASSERT_EQ( 1, static_cast<int>( reader.count( QStringLiteral(
        "s.textureAllocated = timing.value(\n"
        "        QStringLiteral( \"gpu_playback_recon_texture_present_setup_texture_allocated\" ) ).toBool();" ) ) ) );
    ASSERT_EQ( 1, static_cast<int>( mainWindow.count( QStringLiteral(
        "QStringLiteral(\"gpu_playback_recon_texture_present_setup_texture_allocated\"), st.texture_allocated );" ) ) ) );
    // r5 iteration 1 (r5 adversary pass 11 A1): each set is guarded by a texture that was really created with storage
    // (an allocateStorage that made no GL texture is not an allocation). Pass 11 A6: each guarded set is pinned with the
    // line before it and the brace after it, so an inserted "if (false)" line, a same-line prefix or a moved set fails.
    const auto pinned = []( const QString &source, const char *snippet ) -> int
    {
        return static_cast<int>( source.count( QString::fromLatin1( snippet ) ) );
    };
    // r9 (r9 adversary pass 16 A1): Qt's isStorageAllocated() is a cached bit, so each set now needs GL's confirmation
    // (GpuStorageConfirm.h): a clean drain right before the storage request and GL_NO_ERROR read right after it. The
    // drain, the request and the read are pinned as three consecutive lines, and each guarded set as its whole if.
    ASSERT_EQ( 1, pinned( window,
        "            const bool outputDrained = gpu_storage_confirm::drainStaleErrors([glf]() { return glf->glGetError(); });\n"
        "            m_texture->allocateStorage(QOpenGLTexture::RGBA, QOpenGLTexture::UInt16);\n"
        "            const unsigned outputStorageError = glf->glGetError();\n" ) );
    ASSERT_EQ( 1, pinned( window,
        "            gpuPresentEventNoteTextureRealloc(\"window_rgba16_texture_realloc\", texWidth, texHeight);\n"
        "            // PLAYBACK-WINDOWED-S2-BLUR-UPLOAD-STALL-1 r5: a fresh allocation (never startup; an adopted pair is not one).\n"
        "            // r5 iteration 1 (r5 adversary pass 11 A1): only one that really created a texture with storage.\n"
        "            if ( gpu_storage_confirm::storageConfirmed(m_texture->isCreated(), m_texture->isStorageAllocated(),\n"
        "                                                      outputDrained, outputStorageError) )\n"
        "                setupTiming.texture_allocated = true;\n"
        "        }\n" ) );
    ASSERT_EQ( 1, pinned( window,
        "        const bool sourceDrained = gpu_storage_confirm::drainStaleErrors([glf]() { return glf->glGetError(); });\n"
        "        m_gpuReconSourceTexture->allocateStorage(QOpenGLTexture::Red, QOpenGLTexture::UInt16);\n"
        "        const unsigned sourceStorageError = glf->glGetError();\n" ) );
    ASSERT_EQ( 1, pinned( window,
        "        gpuPresentEventNoteTextureRealloc(\"window_r16_texture_realloc\", texWidth, texHeight);\n"
        "        // r5: a fresh R16 source allocation (iteration 1, pass 11 A1: one that really created a texture with storage)\n"
        "        if ( gpu_storage_confirm::storageConfirmed(m_gpuReconSourceTexture->isCreated(),\n"
        "                                                  m_gpuReconSourceTexture->isStorageAllocated(),\n"
        "                                                  sourceDrained, sourceStorageError) )\n"
        "            setupTiming.texture_allocated = true;\n"
        "    }\n" ) );
    ASSERT_EQ( 1, pinned( viewport,
        "        const bool rawDrained = gpu_storage_confirm::drainStaleErrors([glf]() { return glf->glGetError(); });\n"
        "        m_texture->allocateStorage(QOpenGLTexture::Red, QOpenGLTexture::UInt16);\n"
        "        const unsigned rawStorageError = glf->glGetError();\n" ) );
    ASSERT_EQ( 1, pinned( viewport,
        "        m_textureIsBayer16 = true;\n"
        "        // PLAYBACK-WINDOWED-S2-BLUR-UPLOAD-STALL-1 r5: a fresh allocation is never startup (PlaybackSlipHistogram.h).\n"
        "        // r5 iteration 1 (r5 adversary pass 11 A1): only one that really created a texture with storage.\n"
        "        if ( gpu_storage_confirm::storageConfirmed(m_texture->isCreated(), m_texture->isStorageAllocated(),\n"
        "                                                  rawDrained, rawStorageError) )\n"
        "            setupTiming.texture_allocated = true;\n"
        "    }\n"
        "    const double samplingStartMs = elapsedMs();\n" ) );
    ASSERT_EQ( 1, pinned( viewport,
        "        const bool outputDrained = gpu_storage_confirm::drainStaleErrors([glf]() { return glf->glGetError(); });\n"
        "        m_texture->allocateStorage(QOpenGLTexture::RGBA, QOpenGLTexture::UInt16);\n"
        "        const unsigned outputStorageError = glf->glGetError();\n" ) );
    ASSERT_EQ( 1, pinned( viewport,
        "        gpuPresentEventNoteTextureRealloc(\"viewport_rgba16_texture_realloc\", width, height);\n"
        "        // r5: a fresh RGBA16 output allocation (iteration 1, pass 11 A1: one that really created a texture with storage)\n"
        "        if ( gpu_storage_confirm::storageConfirmed(m_texture->isCreated(), m_texture->isStorageAllocated(),\n"
        "                                                  outputDrained, outputStorageError) )\n"
        "            setupTiming.texture_allocated = true;\n"
        "    }\n" ) );
    ASSERT_EQ( 1, pinned( viewport,
        "        const bool sourceDrained = gpu_storage_confirm::drainStaleErrors([glf]() { return glf->glGetError(); });\n"
        "        m_gpuReconSourceTexture->allocateStorage(QOpenGLTexture::Red, QOpenGLTexture::UInt16);\n"
        "        const unsigned sourceStorageError = glf->glGetError();\n" ) );
    ASSERT_EQ( 1, pinned( viewport,
        "        gpuPresentEventNoteTextureRealloc(\"viewport_r16_texture_realloc\", width, height);\n"
        "        // r5: a fresh R16 source allocation (iteration 1, pass 11 A1: one that really created a texture with storage)\n"
        "        if ( gpu_storage_confirm::storageConfirmed(m_gpuReconSourceTexture->isCreated(),\n"
        "                                                  m_gpuReconSourceTexture->isStorageAllocated(),\n"
        "                                                  sourceDrained, sourceStorageError) )\n"
        "            setupTiming.texture_allocated = true;\n"
        "    }\n"
        "    const double samplingStartMs = elapsedMs();\n" ) );
    // the cached bit is read only inside a storageConfirmed( call: 2 window sites, 3 viewport sites
    ASSERT_EQ( 2, pinned( window, "isStorageAllocated()" ) );
    ASSERT_EQ( 3, pinned( viewport, "isStorageAllocated()" ) );
    ASSERT_EQ( 2, pinned( window, "gpu_storage_confirm::storageConfirmed(" ) );
    ASSERT_EQ( 3, pinned( viewport, "gpu_storage_confirm::storageConfirmed(" ) );
}

// r9 (r9 adversary pass 16 A1, the pass's own input): window frame 0 adopts at 8 ms, frame 1 keeps at 8 ms, and frame 2
// requests fresh 1920x1080 storage that the driver rejects. The texture has a GL name and Qt's cached bit is set, but
// glGetError() reads GL_OUT_OF_MEMORY. Frame 2 publishes total 0 with parts [1,2,0,0,0,66,1] and a failed handoff. The
// request is not an allocation, so frame 2 is ordinal 2 and counts as startup: total 1, startup 1, steady 0.
TEST(PlaybackSlipHistogram, AStorageRequestTheDriverRejectedIsNotAnAllocation)
{
    using namespace gpu_storage_confirm;
    constexpr unsigned kOutOfMemory = 0x0505;
    const bool frame2Allocated = storageConfirmed( true, true, true, kOutOfMemory );
    ASSERT_FALSE( frame2Allocated );
    SlipHistogram h;
    h.reset( 0, kNativeFps );
    h.notePresentSetup( r5Setup( 0, 8.0, { 1, 2, 0, 4, 0, 0.5, 0.5 }, false ) );     // adopted: the legacy first
    h.notePresentSetup( r5Setup( 1, 8.0, { 1, 1, 0, 5, 0, 0, 1 }, false ) );         // kept: ordinal 1
    h.notePresentSetup( r5Setup( 2, 0.0, { 1, 2, 0, 0, 0, 66, 1 }, frame2Allocated ) );
    const Summary s = h.finish( 1000.0, 0 );
    ASSERT_EQ( 1, s.presentSetupOver50 );
    ASSERT_EQ( 1, s.presentSetupOver50Startup );
    ASSERT_EQ( 0, s.presentSetupOver50Steady );

    // every combination of the four inputs, with each GL error code, against the rule written out: all four must hold
    const unsigned errors[] = { kGlNoError, 0x0500u, 0x0501u, 0x0502u, 0x0505u, 0x0506u, kGlContextLost };
    int mismatches = 0;
    for( int bits = 0; bits < 8; ++bits )
        for( const unsigned error : errors )
        {
            const bool created = ( bits & 1 ) != 0, requested = ( bits & 2 ) != 0, drained = ( bits & 4 ) != 0;
            const bool oracle = created && requested && drained && error == 0u;
            if( storageConfirmed( created, requested, drained, error ) != oracle ) ++mismatches;
        }
    ASSERT_EQ( 0, mismatches );
}

// r9 (TIMING-BOUND-SWEEP: the drain has a read cap): a fake error queue holding s stale errors, with an optional lost
// context at position p, swept over s = 0..40 and p = none or 0..40, against the oracle. The drain is clean exactly when
// s < kDrainCap and no lost context comes first. It makes min(s + 1, kDrainCap) reads, or p + 1 when the lost context
// comes first within the cap. The read count never exceeds kDrainCap at any s, and it is s + 1 below the cap, so the
// cost stays linear and bounded at s = 4, 8, 16 and 32.
TEST(PlaybackSlipHistogram, TheStaleErrorDrainIsBoundedAndCleanOnlyWhenTheQueueEmpties)
{
    using namespace gpu_storage_confirm;
    int points = 0, mismatches = 0;
    for( int stale = 0; stale <= 40; ++stale )
        for( int lostAt = -1; lostAt <= 40; ++lostAt )
        {
            int reads = 0;
            const bool clean = drainStaleErrors( [&]() -> unsigned
            {
                const int at = reads++;
                if( at == lostAt ) return kGlContextLost;
                return at < stale ? 0x0502u : kGlNoError;
            } );
            const bool lostFirst = lostAt >= 0 && lostAt <= stale && lostAt < kDrainCap;
            const bool oracleClean = !lostFirst && stale < kDrainCap;
            const int oracleReads = lostFirst ? lostAt + 1 : std::min( stale + 1, kDrainCap );
            if( clean != oracleClean || reads != oracleReads || reads > kDrainCap ) ++mismatches;
            ++points;
        }
    ASSERT_EQ( 41 * 42, points );
    ASSERT_EQ( 0, mismatches );
}

// r6 (r5 adversary pass 12 A1 and its siblings): the pins above count the assignment text, so a later overwrite of the
// same field (an appended "s.textureAllocated = false;" in a reader, "setupSample.textureAllocated = false;" before
// notePresentSetup, a second telemetry insert of the key, "setupTiming.texture_allocated = false;" after a presenter set)
// left every one of them passing. Here every mention of the field is counted (so any added write fails), and each
// reader's assignment is pinned with the "return s;" that follows it (so nothing runs between them).
TEST(PlaybackSlipHistogram, NoLaterWriteOverwritesTheTextureAllocatedFlag)
{
    const auto read = []( const char *path ) -> QString
    {
        QFile file( repo_file_path( QString::fromLatin1( path ) ) );
        if( !file.open( QIODevice::ReadOnly | QIODevice::Text ) ) return QString();
        return QTextStream( &file ).readAll();
    };
    const QString window = read( "platform/qt/GpuDisplayWindow.cpp" );
    const QString viewport = read( "platform/qt/GpuDisplayViewport.cpp" );
    const QString mainWindow = read( "platform/qt/MainWindow.cpp" );
    ASSERT_FALSE( window.isEmpty() );
    ASSERT_FALSE( viewport.isEmpty() );
    ASSERT_FALSE( mainWindow.isEmpty() );
    const auto count = []( const QString &source, const char *needle ) -> int
    {
        return static_cast<int>( source.count( QString::fromLatin1( needle ) ) );
    };
    // the presenters: only the guarded sets mention the field (2 in the window, 3 in the viewport)
    ASSERT_EQ( 2, count( window, "texture_allocated" ) );
    ASSERT_EQ( 3, count( viewport, "texture_allocated" ) );
    // r7 (CoS G10): the readers live in PresentSetupSampleReader.h. MainWindow never mentions the sample field (it has
    // no local sample to overwrite: the presented frame's reader feeds notePresentSetup directly), and the snapshot field
    // and telemetry key appear only in the one insert (key + field).
    const QString reader = read( "platform/qt/PresentSetupSampleReader.h" );
    ASSERT_FALSE( reader.isEmpty() );
    ASSERT_EQ( 0, count( mainWindow, "textureAllocated" ) );
    ASSERT_EQ( 2, count( mainWindow, "texture_allocated" ) );
    ASSERT_EQ( 1, count( mainWindow, "\"gpu_playback_recon_texture_present_setup_texture_allocated\"" ) );
    // the reader header: the two reader assignments are the only mentions of the sample field, and the key and the
    // snapshot field appear once each
    ASSERT_EQ( 2, count( reader, "textureAllocated" ) );
    ASSERT_EQ( 2, count( reader, "texture_allocated" ) );
    ASSERT_EQ( 1, count( reader, "\"gpu_playback_recon_texture_present_setup_texture_allocated\"" ) );
    // each reader assigns the flag as its last statement
    ASSERT_EQ( 1, count( reader,
        "    s.textureAllocated = timing.value(\n"
        "        QStringLiteral( \"gpu_playback_recon_texture_present_setup_texture_allocated\" ) ).toBool();\n"
        "    return s;\n"
        "}\n" ) );
    ASSERT_EQ( 1, count( reader,
        "    s.textureAllocated = st.texture_allocated;   // r5 (r4 adversary pass 10 A1)\n"
        "    return s;\n"
        "}\n" ) );
    // the telemetry insert writes the snapshot's own field under the key
    ASSERT_EQ( 1, count( mainWindow,
        "            readyFrame.stageTimingTelemetry.insert(\n"
        "                QStringLiteral(\"gpu_playback_recon_texture_present_setup_texture_allocated\"), st.texture_allocated );\n" ) );
}

// r9 (CoS G12, ACK 7443833092; r8 adversary pass 14 A1): the pins above count field mentions, so a whole-object write of
// the setup timing ("setupTiming = GpuPresentSetupTiming();", "m_lastPresentSetupTiming = {};", "*setupTiming = ...")
// placed after a guarded set left every one of them passing, and a fresh allocation would then read back as startup.
// The scan below pins the presenter resets by POSITION instead.
namespace
{
// The source with every comment and the inside of every string or character literal replaced by spaces (newlines and
// quotes kept): offsets and line numbers still match the file, and a comment or a log text that names a write is never
// read as one.
QString blankCommentsAndLiterals( const QString &source )
{
    QString out = source;
    enum class St { Code, Line, Block, Str, Chr } st = St::Code;
    const QChar slash( QLatin1Char( '/' ) ), star( QLatin1Char( '*' ) ), space( QLatin1Char( ' ' ) );
    const QChar newline( QLatin1Char( '\n' ) ), dquote( QLatin1Char( '"' ) ), squote( QLatin1Char( '\'' ) );
    for( int i = 0; i < out.size(); ++i )
    {
        const QChar c = out.at( i );
        const QChar n = i + 1 < out.size() ? out.at( i + 1 ) : QChar();
        switch( st )
        {
        case St::Code:
            if( c == slash && n == slash ) { st = St::Line; out[i] = space; }
            else if( c == slash && n == star ) { st = St::Block; out[i] = space; out[i + 1] = space; ++i; }
            else if( c == dquote ) st = St::Str;
            else if( c == squote ) st = St::Chr;
            break;
        case St::Line:
            if( c == newline ) st = St::Code;
            else out[i] = space;
            break;
        case St::Block:
            if( c == star && n == slash ) { out[i] = space; out[i + 1] = space; ++i; st = St::Code; }
            else if( c != newline ) out[i] = space;
            break;
        case St::Str:
        case St::Chr:
            if( c == ( st == St::Str ? dquote : squote ) ) st = St::Code;
            else if( c != newline ) out[i] = space;
            if( c == QLatin1Char( '\\' ) && i + 1 < out.size() && n != newline ) { out[i + 1] = space; ++i; }
            break;
        }
    }
    return out;
}

int lineAt( const QString &source, int offset )
{
    return static_cast<int>( source.left( offset ).count( QLatin1Char( '\n' ) ) ) + 1;
}

struct SetupTimingScan
{
    std::vector<int> bindings;   // offset of each "GpuPresentSetupTiming &setupTiming = m_lastPresentSetupTiming;"
    std::vector<int> writes;     // offset of each whole-object write of the setup timing (any form, anywhere in the file)
    std::string afterBinding;    // "binding <line> write <line>;" for a write after a binding, inside its function
    std::string bulkWrites;      // "line <n>;" for a memset/memcpy/memmove/swap/exchange that names the setup timing
};

// A whole-object write is "<name> =" (not "==") where <name> is setupTiming or m_lastPresentSetupTiming, reached directly,
// through "*", or through a member chain ("viewport->m_lastPresentSetupTiming", "a.b->setupTiming"). A field write
// ("setupTiming.texture_allocated = true;", "setupTiming->lut_ms = ...") is not one. The binding itself is excluded.
// A function ends at its first column-0 "}" (the presenter files' function style).
SetupTimingScan scanSetupTimingWrites( const QString &file )
{
    const QString source = blankCommentsAndLiterals( file );
    SetupTimingScan scan;
    static const QRegularExpression binding( QStringLiteral(
        "GpuPresentSetupTiming\\s*&\\s*setupTiming\\s*=\\s*m_lastPresentSetupTiming\\s*;" ) );
    static const QRegularExpression write( QStringLiteral(
        "(?<![\\w&])(?:\\*\\s*)?(?:\\w+\\s*(?:->|\\.)\\s*)*(?:m_lastPresentSetupTiming|setupTiming)\\s*=(?!=)" ) );
    static const QRegularExpression bulk( QStringLiteral(
        "\\b(?:memset|memcpy|memmove|swap|exchange)\\s*\\([^;]*\\b(?:m_lastPresentSetupTiming|setupTiming)\\b" ) );
    std::vector<int> bindingEnds;
    for( auto it = binding.globalMatch( source ); it.hasNext(); )
    {
        const QRegularExpressionMatch m = it.next();
        scan.bindings.push_back( static_cast<int>( m.capturedStart() ) );
        bindingEnds.push_back( static_cast<int>( m.capturedEnd() ) );
    }
    for( auto it = write.globalMatch( source ); it.hasNext(); )
    {
        const int at = static_cast<int>( it.next().capturedStart() );
        bool inBinding = false;
        for( size_t k = 0; k < scan.bindings.size(); ++k )
            inBinding = inBinding || ( at >= scan.bindings[k] && at < bindingEnds[k] );
        if( !inBinding ) scan.writes.push_back( at );
    }
    for( size_t k = 0; k < scan.bindings.size(); ++k )
    {
        const int end = static_cast<int>( source.indexOf( QStringLiteral( "\n}" ), bindingEnds[k] ) );
        for( const int at : scan.writes )
            if( at >= bindingEnds[k] && ( end < 0 || at < end ) )
                scan.afterBinding += "binding " + std::to_string( lineAt( source, scan.bindings[k] ) ) + " write "
                                   + std::to_string( lineAt( source, at ) ) + ";";
    }
    for( auto it = bulk.globalMatch( source ); it.hasNext(); )
        scan.bulkWrites += "line " + std::to_string( lineAt( source, static_cast<int>( it.next().capturedStart() ) ) ) + ";";
    return scan;
}
} // namespace

// The scan must see each write form and must not see a field write, a comparison, the binding or a comment.
TEST(PlaybackSlipHistogram, TheSetupTimingWriteScanSeesEveryWholeObjectWriteForm)
{
    const QString head = QStringLiteral(
        "bool P::present()\n"
        "{\n"
        "    m_lastPresentSetupTiming = GpuPresentSetupTiming();\n"
        "    GpuPresentSetupTiming &setupTiming = m_lastPresentSetupTiming;\n"
        "    setupTiming.texture_allocated = true;\n"
        "    if ( setupTiming == other ) return false;\n"
        "    // setupTiming = GpuPresentSetupTiming(); (a comment)\n"
        "    /* m_lastPresentSetupTiming = {}; */ log(\"setupTiming = x\");\n" );
    const QString tail = QStringLiteral( "    return true;\n}\n\nvoid P::other()\n{\n    setupTiming = {};\n}\n" );
    const SetupTimingScan clean = scanSetupTimingWrites( head + tail );
    ASSERT_EQ( 1, static_cast<int>( clean.bindings.size() ) );
    ASSERT_EQ( 2, static_cast<int>( clean.writes.size() ) );   // the reset before the binding and other()'s write
    ASSERT_EQ( std::string(), clean.afterBinding );            // other() is a different function
    const char *forms[] = {
        "    setupTiming = GpuPresentSetupTiming();\n",
        "    setupTiming = {};\n",
        "    setupTiming=GpuPresentSetupTiming{};\n",
        "    m_lastPresentSetupTiming = GpuPresentSetupTiming();\n",
        "    this->m_lastPresentSetupTiming = {};\n",
        "    if ( x ) { y(); setupTiming = fresh; }\n",
    };
    for( const char *form : forms )
    {
        const SetupTimingScan s = scanSetupTimingWrites( head + QString::fromLatin1( form ) + tail );
        ASSERT_EQ( std::string( "binding 4 write 9;" ), s.afterBinding );
    }
    const SetupTimingScan bulk = scanSetupTimingWrites(
        head + QStringLiteral( "    std::memset( &setupTiming, 0, sizeof setupTiming );\n" ) + tail );
    ASSERT_EQ( std::string( "line 9;" ), bulk.bulkWrites );
}

// The presenters: the viewport has exactly 2 whole-object writes (the reset in each static entry point, before it
// forwards to the member that binds) and the window has exactly 1 (before its binding, in the same function). Any other
// whole-object write anywhere in the file fails the counts (a lambda defined before the binding but run after it, or a
// "*setupTiming = ..." in a helper given &setupTiming), and the scan names a write after a binding by its line.
TEST(PlaybackSlipHistogram, NoWholeSetupTimingWriteFollowsItsPresenterBinding)
{
    const auto read = []( const char *path ) -> QString
    {
        QFile file( repo_file_path( QString::fromLatin1( path ) ) );
        if( !file.open( QIODevice::ReadOnly | QIODevice::Text ) ) return QString();
        return QTextStream( &file ).readAll();
    };
    const QString window = read( "platform/qt/GpuDisplayWindow.cpp" );
    const QString viewport = read( "platform/qt/GpuDisplayViewport.cpp" );
    ASSERT_FALSE( window.isEmpty() );
    ASSERT_FALSE( viewport.isEmpty() );
    const SetupTimingScan v = scanSetupTimingWrites( viewport );
    const SetupTimingScan w = scanSetupTimingWrites( window );
    // one assertion for both presenters, so a failure names every offending line in both files
    ASSERT_EQ( std::string( "viewport[] window[]" ), "viewport[" + v.afterBinding + "] window[" + w.afterBinding + "]" );
    ASSERT_EQ( std::string( "viewport[] window[]" ), "viewport[" + v.bulkWrites + "] window[" + w.bulkWrites + "]" );
    ASSERT_EQ( 2, static_cast<int>( v.bindings.size() ) );
    ASSERT_EQ( 1, static_cast<int>( w.bindings.size() ) );
    ASSERT_EQ( 2, static_cast<int>( v.writes.size() ) );
    ASSERT_EQ( 1, static_cast<int>( w.writes.size() ) );

    // the viewport: entry point k resets, then forwards to the member that holds binding k
    const auto endOf = []( const QString &source, int from ) { return static_cast<int>( source.indexOf( QStringLiteral( "\n}" ), from ) ); };
    const QString viewportReset = QStringLiteral( "viewport->m_lastPresentSetupTiming = GpuPresentSetupTiming();" );
    const char *entries[] = { "bool GpuDisplayViewport::presentGpuPlaybackReconTexture(\n",
                              "bool GpuDisplayViewport::presentGpuPlaybackReconAmazePostWbTexture(\n" };
    const char *forwards[] = { "return viewport->setPresentedGpuPlaybackReconTexture(",
                               "return viewport->setPresentedGpuPlaybackReconAmazePostWbTexture(" };
    const char *members[] = { "bool GpuDisplayViewport::setPresentedGpuPlaybackReconTexture(\n",
                              "bool GpuDisplayViewport::setPresentedGpuPlaybackReconAmazePostWbTexture(\n" };
    const char *calls[] = { "->setPresentedGpuPlaybackReconTexture(", "->setPresentedGpuPlaybackReconAmazePostWbTexture(" };
    for( int k = 0; k < 2; ++k )
    {
        const int entry = static_cast<int>( viewport.indexOf( QString::fromLatin1( entries[k] ) ) );
        ASSERT_TRUE( entry > 0 );
        const int reset = v.writes[static_cast<size_t>( k )];
        ASSERT_TRUE( viewport.mid( reset, viewportReset.size() ) == viewportReset );
        const int forward = static_cast<int>( viewport.indexOf( QString::fromLatin1( forwards[k] ), entry ) );
        ASSERT_TRUE( entry < reset && reset < forward && forward < endOf( viewport, entry ) );
        // the member is called from this entry point only, and binding k sits inside it
        ASSERT_EQ( 1, static_cast<int>( viewport.count( QString::fromLatin1( calls[k] ) ) ) );
        const int member = static_cast<int>( viewport.indexOf( QString::fromLatin1( members[k] ) ) );
        const int bound = v.bindings[static_cast<size_t>( k )];
        ASSERT_TRUE( member > 0 && member < bound && bound < endOf( viewport, member ) );
    }

    // the window: the one reset, in the binding's own function, before the binding
    const QString windowReset = QStringLiteral( "m_lastPresentSetupTiming = GpuPresentSetupTiming();" );
    const int wReset = w.writes[0];
    const int wBound = w.bindings[0];
    ASSERT_TRUE( window.mid( wReset, windowReset.size() ) == windowReset );
    const int wMember = static_cast<int>( window.indexOf(
        QStringLiteral( "bool GpuDisplayWindow::setPresentedGpuPlaybackReconAmazePostWbTexture(\n" ) ) );
    ASSERT_TRUE( wMember > 0 && wMember < wReset && wReset < wBound && wBound < endOf( window, wMember ) );
}

// r5 iteration 1 (r5 adversary pass 11 A2, the pass's own input): frame 0 is a reported pre-allocation refusal (total 0,
// Program 1, Lut 1). Frame 1 allocates (confirmed), fails its handoff and shows the prepared image: total 0, parts
// [1,2,0,0,0,67,0] (a sampling span of 0). Frame 2 allocates and succeeds at 8 ms; frames 3-5 keep at 8 ms; frame 6 keeps
// at 75 ms. The confirmed allocation keeps ordinal 1 (steady), so frame 6 is ordinal 6: startup 0, steady 2, max 75 on 6.
TEST(PlaybackSlipHistogram, AConfirmedAllocationKeepsItsOrdinalWithoutSamplingOrAPublishedTotal)
{
    SlipHistogram h;
    h.reset( 0, kNativeFps );
    h.notePresentSetup( r5Setup( 0, 0.0, { 1, 1, 0, 0, 0, 0, 0 }, false ) );   // legacy first, no ordinal
    h.notePresentSetup( r5Setup( 1, 0.0, { 1, 2, 0, 0, 0, 67, 0 }, true ) );   // ordinal 1 (steady, 70 ms)
    h.notePresentSetup( r5Setup( 2, 8.0, { 1, 1, 0, 0, 0, 5, 1 }, true ) );    // ordinal 2 (an allocation: steady)
    for( int f = 3; f <= 5; ++f ) h.notePresentSetup( r5Setup( f, 8.0, { 1, 1, 0, 5, 0, 0, 1 }, false ) );   // 3..5
    h.notePresentSetup( r5Setup( 6, 75.0, { 1, 1, 0, 72, 0, 0, 1 }, false ) );  // ordinal 6: steady
    const Summary s = h.finish( 1000.0, 0 );
    ASSERT_EQ( 2, s.presentSetupOver50 );
    ASSERT_EQ( 0, s.presentSetupOver50Startup );
    ASSERT_EQ( 2, s.presentSetupOver50Steady );
    ASSERT_TRUE( s.presentSetupMaxSteadyMs == 75.0 );
    ASSERT_EQ( 6, s.presentSetupMaxSteadyFrame );
}

// r5 iteration 1 (r5 adversary pass 11 A3): the bulk count never takes ordinal 1 either. Reset, noteUnreportedSetupBlocks(1),
// then frames 0-4 at [8,8,8,8,70]: frame 0 is the allocation (ordinal 1), frame 4 is ordinal 5, the last startup one.
TEST(PlaybackSlipHistogram, TheBulkUnreportedCountNeverTakesTheAllocationOrdinal)
{
    SlipHistogram h;
    h.reset( 0, kNativeFps );
    h.noteUnreportedSetupBlocks( 1 );
    for( int f = 0; f <= 3; ++f ) h.notePresentSetup( framedSetup( 8.0, f ) );
    h.notePresentSetup( framedSetup( 70.0, 4 ) );
    const Summary s = h.finish( 1000.0, 0 );
    ASSERT_EQ( 1, s.presentSetupOver50 );
    ASSERT_EQ( 1, s.presentSetupOver50Startup );
    ASSERT_EQ( 0, s.presentSetupOver50Steady );
}

// r5 iteration 1 (r5 adversary pass 11 A5): a total or part under half a ns rounds to 0 ns: it timed nothing, proves no
// block ran and reads as 0 ms. Frame 0 (total 0.00000049, all parts zero) is then a phantom legacy first, and the
// allocating frame 1 (70 ms, Realloc 69, Sampling 1) holds ordinal 1: never startup.
TEST(PlaybackSlipHistogram, AValueUnderHalfANanosecondTimedNothing)
{
    using playback_slip::SetupPart;
    const playback_slip::PresentSetupSample tiny = r5Setup( 0, 0.00000049, { 0, 0, 0, 0, 0, 0, 0 }, false );
    ASSERT_FALSE( playback_slip::presentSetupMeasured( tiny ) );
    ASSERT_TRUE( playback_slip::presentSetupEffectiveMs( tiny ) == 0.0 );
    SlipHistogram h;
    h.reset( 0, kNativeFps );
    h.notePresentSetup( tiny );
    h.notePresentSetup( r5Setup( 1, 70.0, { 0, 0, 0, 0, 0, 69, 1 }, false ) );
    const Summary s = h.finish( 1000.0, 0 );
    ASSERT_EQ( 1, s.presentSetupOver50 );
    ASSERT_EQ( 0, s.presentSetupOver50Startup );
    ASSERT_EQ( 1, s.presentSetupOver50Steady );

    // differential: generated sub-10-ns values against an exact integer oracle. The value is t tenths of a ns, so
    // it rounds to 1 ns or more exactly when t >= 5 (every exact half, t % 10 == 5, is skipped: its double may sit on
    // either side). It is fed as the total alone and as one part alone.
    unsigned long long state = 0x9E3779B97F4A7C15ULL;
    int mismatches = 0;
    for( int c = 0; c < 20000; ++c )
    {
        state = state * 6364136223846793005ULL + 1442695040888963407ULL;
        const long long t = static_cast<long long>( ( state >> 17 ) % 100ULL );   // 0.0 .. 9.9 ns
        if( t % 10 == 5 ) continue;
        const double ms = static_cast<double>( t ) / 10000000.0;
        const bool oracleTimed = t >= 5;
        const long long oracleNs = ( t + 5 ) / 10;                                  // nearest ns (no half reaches here)
        playback_slip::PresentSetupSample total = r5Setup( 3, ms, { 0, 0, 0, 0, 0, 0, 0 }, false );
        playback_slip::PresentSetupSample part = r5Setup( 3, 0.0, { 0, 0, 0, 0, 0, 0, 0 }, false );
        part.partsMs[static_cast<size_t>( c % 7 )] = ms;
        const double oracleMs = static_cast<double>( oracleNs ) / 1000000.0;
        if( playback_slip::presentSetupMeasured( total ) != oracleTimed ) ++mismatches;
        if( playback_slip::presentSetupMeasured( part ) != oracleTimed ) ++mismatches;
        if( playback_slip::presentSetupEffectiveMs( total ) != oracleMs ) ++mismatches;
        if( playback_slip::presentSetupEffectiveMs( part ) != oracleMs ) ++mismatches;
    }
    ASSERT_EQ( 0, mismatches );
}

// r7 (CoS G5, ACK 7436752621): every sequence of length 1..6 over the six setup kinds (6^1 + ... + 6^6 = 55986 sessions;
// the CoS ask is up to length 5, length 6 adds the window's far edge, ordinal 6) against a closed-form oracle written
// from the rules, not from notePresentSetup's incremental counter:
//   R1 the first REPORTED event of any kind (a phantom included) is the excluded legacy first, counted nowhere;
//   R2 ordinal 1 is taken by the first reported, measured setup that reached its allocation (adopted, allocating,
//      steady); nothing before it takes an ordinal (an unreported block or a pre-allocation report never does);
//   R3 after ordinal 1 every measured block, reported or unreported, takes the next ordinal; a phantom never does;
//   R4 a counted measured reported setup is startup iff its ordinal is 2..1+kPresentSetupStartupSamples and it did not
//      allocate; every other one is steady.
// Every measured block is 60 ms (over 50), so each counted one lands in exactly one of the two counters.
enum class SeqKind { Phantom = 0, PreAllocation, Unreported, Adopted, Allocating, Steady, Count };

static void noteSeqKind( SlipHistogram &h, SeqKind k, int frame )
{
    switch( k )
    {
    case SeqKind::Phantom: h.notePresentSetup( r5Setup( frame, 0.0, { 0, 0, 0, 0, 0, 0, 0 }, false ) ); break;
    // a blur realloc before a LUT refusal: measured (60 ms of parts), total never published, no sampling span
    case SeqKind::PreAllocation: h.notePresentSetup( r5Setup( frame, 0.0, { 1, 1, 0, 0, 0, 58, 0 }, false ) ); break;
    case SeqKind::Unreported: h.noteUnreportedSetupBlock( r5Setup( frame, 60.0, { 1, 1, 0, 57, 0, 0, 1 }, false ) ); break;
    // a staged pair adopted: a realloc span but no fresh texture
    case SeqKind::Adopted: h.notePresentSetup( r5Setup( frame, 60.0, { 1, 2, 0, 4, 0, 52, 1 }, false ) ); break;
    case SeqKind::Allocating: h.notePresentSetup( r5Setup( frame, 60.0, { 1, 1, 0, 0, 0, 57, 1 }, true ) ); break;
    case SeqKind::Steady: h.notePresentSetup( r5Setup( frame, 60.0, { 1, 1, 0, 57, 0, 0, 1 }, false ) ); break;
    default: break;
    }
}

TEST(PlaybackSlipHistogram, EverySetupSequenceUpToLengthSixMatchesTheOrdinalOracle)
{
    const int kinds = static_cast<int>( SeqKind::Count );
    const int window = 1 + playback_slip::kPresentSetupStartupSamples;
    int sessions = 0;
    int mismatches = 0;
    int startupSeen = 0;
    int steadySeen = 0;
    std::string firstMismatch;
    for( int len = 1; len <= 6; ++len )
    {
        int total = 1;
        for( int i = 0; i < len; ++i ) total *= kinds;
        for( int code = 0; code < total; ++code )
        {
            std::vector<SeqKind> seq;
            for( int i = 0, c = code; i < len; ++i, c /= kinds ) seq.push_back( static_cast<SeqKind>( c % kinds ) );
            // the oracle, closed form
            const auto reported = []( SeqKind k ) { return k != SeqKind::Unreported; };
            const auto measured = []( SeqKind k ) { return k != SeqKind::Phantom; };
            const auto reached = []( SeqKind k )
            { return k == SeqKind::Adopted || k == SeqKind::Allocating || k == SeqKind::Steady; };
            int legacyFirst = -1;   // R1
            for( int i = 0; i < len && legacyFirst < 0; ++i ) if( reported( seq[i] ) ) legacyFirst = i;
            int allocationAt = -1;  // R2
            for( int i = 0; i < len && allocationAt < 0; ++i ) if( reported( seq[i] ) && reached( seq[i] ) ) allocationAt = i;
            int wantStartup = 0, wantSteady = 0, wantSamples = 0, wantSteadyFrame = -1;
            for( int i = 0; i < len; ++i )
            {
                if( !reported( seq[i] ) ) continue;
                if( i == legacyFirst ) continue;
                ++wantSamples;
                if( !measured( seq[i] ) ) continue;
                int ordinal = 0;    // R2 / R3
                if( allocationAt >= 0 && i >= allocationAt )
                {
                    ordinal = 1;
                    for( int j = allocationAt + 1; j <= i; ++j ) if( measured( seq[j] ) ) ++ordinal;
                }
                const bool startup = ordinal >= 2 && ordinal <= window && seq[i] != SeqKind::Allocating;   // R4
                if( startup ) ++wantStartup;
                else
                {
                    ++wantSteady;
                    if( wantSteadyFrame < 0 ) wantSteadyFrame = i;   // equal 60 ms blocks: the first one holds the max
                }
            }
            SlipHistogram h;
            h.reset( 0, kNativeFps );
            for( int i = 0; i < len; ++i ) noteSeqKind( h, seq[i], i );
            const Summary s = h.finish( 1000.0, 0 );
            ++sessions;
            const bool ok = s.presentSetupOver50Startup == wantStartup && s.presentSetupOver50Steady == wantSteady
                         && s.presentSetupOver50 == wantStartup + wantSteady
                         && s.presentSetupSamplesAfterFirst == wantSamples
                         && s.presentSetupFirstKnown == ( legacyFirst >= 0 )
                         && s.presentSetupMaxSteadyFrame == wantSteadyFrame
                         && s.presentSetupOver50Startup <= playback_slip::kPresentSetupStartupSamples;
            if( !ok )
            {
                if( firstMismatch.empty() )
                {
                    for( const SeqKind k : seq ) firstMismatch += std::to_string( static_cast<int>( k ) );
                    firstMismatch += " startup " + std::to_string( s.presentSetupOver50Startup ) + "/"
                                   + std::to_string( wantStartup ) + " steady " + std::to_string( s.presentSetupOver50Steady )
                                   + "/" + std::to_string( wantSteady );
                }
                ++mismatches;
            }
            startupSeen += wantStartup;
            steadySeen += wantSteady;
        }
    }
    ASSERT_EQ( 6 + 36 + 216 + 1296 + 7776 + 46656, sessions );
    ASSERT_TRUE( startupSeen > 0 && steadySeen > 0 );   // the oracle exercises both sides
    ASSERT_EQ( std::string(), firstMismatch );   // names the first failing sequence (kind digits) and its counts
    ASSERT_EQ( 0, mismatches );
}

// r7 (CoS G8, r5 pass 12 A1): presentSetupReachedAllocation reads "the total was published" through
// presentSetupTotalPublished, the reader presentSetupMeasured uses. Reachability row: a published +inf total with no
// sampling span and no allocation flag reached the allocation exactly as it is measured, so it takes ordinal 1 (steady)
// and the next four setups are the startup window. With the propagation broken (h:246 reading only a finite total) the
// +inf block takes no ordinal and only three later setups are startup.
TEST(PlaybackSlipHistogram, TheAllocationGateReadsThePublishedTotalLikeMeasured)
{
    const double inf = std::numeric_limits<double>::infinity();
    const double nan = std::numeric_limits<double>::quiet_NaN();
    std::vector<double> totals = { inf, -inf, nan, 0.0, -0.0, -1.0, 0.00000049, 0.0000005, 0.000001, 50.0, 1e300 };
    unsigned long long state = 0xD1B54A32D192ED03ULL;
    for( int c = 0; c < 2000; ++c )
    {
        state = state * 6364136223846793005ULL + 1442695040888963407ULL;
        const double mag = static_cast<double>( ( state >> 11 ) % 2000000ULL ) / 1000000000.0;   // 0 .. 0.002 ms
        totals.push_back( ( state >> 63 ) ? -mag : mag );
    }
    int mismatches = 0;
    for( const double total : totals )
    {
        const playback_slip::PresentSetupSample s = r5Setup( 1, total, { 0, 0, 0, 0, 0, 0, 0 }, false );
        const bool published = playback_slip::presentSetupTotalPublished( total );
        if( playback_slip::presentSetupReachedAllocation( s ) != published ) ++mismatches;
        if( playback_slip::presentSetupMeasured( s ) != published ) ++mismatches;
    }
    ASSERT_EQ( 0, mismatches );
    ASSERT_TRUE( playback_slip::presentSetupReachedAllocation( r5Setup( 1, inf, { 0, 0, 0, 0, 0, 0, 0 }, false ) ) );

    SlipHistogram h;
    h.reset( 0, kNativeFps );
    h.notePresentSetup( r5Setup( 0, 0.0, { 0, 0, 0, 0, 0, 0, 0 }, false ) );     // phantom legacy first
    h.notePresentSetup( r5Setup( 1, inf, { 0, 0, 0, 0, 0, 0, 0 }, false ) );     // ordinal 1 (steady, over 50)
    for( int f = 2; f <= 5; ++f ) h.notePresentSetup( r5Setup( f, 60.0, { 1, 1, 0, 57, 0, 0, 1 }, false ) );   // 2..5
    const Summary s = h.finish( 1000.0, 0 );
    ASSERT_EQ( 5, s.presentSetupOver50 );
    ASSERT_EQ( 4, s.presentSetupOver50Startup );
    ASSERT_EQ( 1, s.presentSetupOver50Steady );
}

// r7 (CoS G10, r6 pass 13 A1): a behavioural row through the readers MainWindow uses (PresentSetupSampleReader.h). A fresh
// allocation arrives with the flag set on every route: the presenter snapshot (fromTiming), the telemetry read-back
// (fromTelemetry, fed the keys MainWindow inserts) and the presented frame's full sample (forPresentedFrame), and that
// sample is steady in the histogram. A reader that rebuilds or reassigns the whole sample and drops the flag fails here
// (proved by mutation in the r7 RED/GREEN job), which no source-text pin can see.
namespace
{
struct FakeSetupTiming   // the fields of GpuPresentSetupTiming the reader reads (that header needs OpenGL)
{
    double program_ms = 0.0, lut_ms = 0.0, blur_drain_ms = 0.0, blur_upload_ms = 0.0, blur_check_ms = 0.0;
    double realloc_ms = 0.0, sampling_ms = 0.0;
    bool texture_allocated = false;
};

QJsonObject setupTelemetry( double totalMs, const FakeSetupTiming &st )
{
    QJsonObject t;   // the keys MainWindow inserts into stageTimingTelemetry for a present a presenter ran
    t.insert( QStringLiteral( "gpu_playback_recon_texture_present_setup_ms" ), totalMs );
    t.insert( QStringLiteral( "gpu_playback_recon_texture_present_setup_program_ms" ), st.program_ms );
    t.insert( QStringLiteral( "gpu_playback_recon_texture_present_setup_lut_ms" ), st.lut_ms );
    t.insert( QStringLiteral( "gpu_playback_recon_texture_present_setup_blur_drain_ms" ), st.blur_drain_ms );
    t.insert( QStringLiteral( "gpu_playback_recon_texture_present_setup_blur_upload_ms" ), st.blur_upload_ms );
    t.insert( QStringLiteral( "gpu_playback_recon_texture_present_setup_blur_check_ms" ), st.blur_check_ms );
    t.insert( QStringLiteral( "gpu_playback_recon_texture_present_setup_realloc_ms" ), st.realloc_ms );
    t.insert( QStringLiteral( "gpu_playback_recon_texture_present_setup_sampling_ms" ), st.sampling_ms );
    t.insert( QStringLiteral( "gpu_playback_recon_texture_present_setup_texture_allocated" ), st.texture_allocated );
    t.insert( QStringLiteral( "gpu_playback_recon_texture_present_setup_lut_rebuilt" ), true );
    return t;
}
} // namespace

TEST(PlaybackSlipHistogram, AFreshAllocationArrivesFlaggedThroughEveryReader)
{
    using playback_slip::SetupPart;
    FakeSetupTiming alloc;
    alloc.program_ms = 2.0;
    alloc.lut_ms = 3.0;
    alloc.realloc_ms = 64.0;
    alloc.sampling_ms = 1.0;
    alloc.texture_allocated = true;
    FakeSetupTiming kept = alloc;   // control: the same block keeping its texture
    kept.texture_allocated = false;
    GpuPresentTailTiming tail;
    tail.prev_known = true;
    tail.swap_return_to_setup_ms = 4.0;

    for( const bool allocated : { true, false } )
    {
        const FakeSetupTiming &st = allocated ? alloc : kept;
        const playback_slip::PresentSetupSample a = present_setup_reader::fromTiming( st, 70.0 );
        const QJsonObject timing = setupTelemetry( 70.0, st );
        const playback_slip::PresentSetupSample b = present_setup_reader::fromTelemetry( timing );
        const playback_slip::PresentSetupSample c =
            present_setup_reader::forPresentedFrame( timing, "none", true, tail, false, 2 );
        ASSERT_EQ( allocated, a.textureAllocated );
        ASSERT_EQ( allocated, b.textureAllocated );
        ASSERT_EQ( allocated, c.textureAllocated );
        // the rest of the sample survives too (a rebuilt sample that copied only the flag back fails here)
        for( const playback_slip::PresentSetupSample *p : { &a, &b, &c } )
        {
            ASSERT_TRUE( p->totalMs == 70.0 );
            ASSERT_TRUE( p->partsMs[static_cast<size_t>( SetupPart::Realloc )] == 64.0 );
            ASSERT_TRUE( p->partsMs[static_cast<size_t>( SetupPart::Sampling )] == 1.0 );
        }
        ASSERT_EQ( 2, c.displayFrame );
        ASSERT_TRUE( c.lutRebuilt && c.tailKnown && c.tail.prevKnown && c.tail.swapReturnToSetupMs == 4.0 );

        // end to end: an adopted legacy first (frame 0), then the 70 ms block on frame 1 through the presented-frame
        // reader. An allocation is steady; the same block keeping its texture is ordinal 2, startup.
        FakeSetupTiming adopted;
        adopted.program_ms = 1.0;
        adopted.sampling_ms = 0.5;
        SlipHistogram h;
        h.reset( 0, kNativeFps );
        h.notePresentSetup( present_setup_reader::forPresentedFrame( setupTelemetry( 8.0, adopted ), "none", false, tail,
                                                                     false, 0 ) );
        h.notePresentSetup( present_setup_reader::forPresentedFrame( timing, "none", true, tail, false, 1 ) );
        const Summary s = h.finish( 1000.0, 0 );
        ASSERT_EQ( 1, s.presentSetupOver50 );
        ASSERT_EQ( allocated ? 0 : 1, s.presentSetupOver50Startup );
        ASSERT_EQ( allocated ? 1 : 0, s.presentSetupOver50Steady );
    }
}
