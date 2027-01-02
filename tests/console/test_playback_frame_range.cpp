#include "../common/minitest.h"
#include "../../platform/qt/LookAssistLifecyclePolicy.h"
#include "../../platform/qt/PlaybackFrameRange.h"
#include "../../platform/qt/PlaybackNativePaceGuard.h"
#include "../../platform/qt/PlaybackSourceAdvanceTracker.h"
#include "../../platform/qt/ReceiptCut.h"
#include "../../platform/qt/ReceiptSettings.h"

#include "../common/repo_paths.h"

#include <QFile>
#include <QString>
#include <QStringList>
#include <QTextStream>
#include <QXmlStreamReader>
#include <QXmlStreamWriter>
#include <QtCore/qnumeric.h>
// Qt's keyword macro `forever` (qforeach.h, pulled in by QString) would rewrite this file's own `forever` identifiers.
#undef forever

#include <cmath>
#include <cstdio>
#include <cstring>
#include <functional>
#include <limits>
#include <string>
#include <vector>

TEST( PlaybackFrameRange, ZeroCutRangeRepairsToWholeClip )
{
    const playback_frame_range::CutRange range =
        playback_frame_range::normalizeCutRange( 0, 0, 60 );

    ASSERT_TRUE( range.valid );
    ASSERT_TRUE( range.changed );
    ASSERT_EQ( 1, range.cutIn );
    ASSERT_EQ( 60, range.cutOut );
    ASSERT_EQ( 0, playback_frame_range::firstFrameIndex( range ) );
    ASSERT_EQ( 59, playback_frame_range::lastFrameIndex( range ) );
}

TEST( PlaybackFrameRange, CutInAboveClipClampsToLastFrame )
{
    const playback_frame_range::CutRange range =
        playback_frame_range::normalizeCutRange( 75, 10, 60 );

    ASSERT_TRUE( range.valid );
    ASSERT_TRUE( range.changed );
    ASSERT_EQ( 60, range.cutIn );
    ASSERT_EQ( 60, range.cutOut );
    ASSERT_EQ( 59, playback_frame_range::firstFrameIndex( range ) );
    ASSERT_EQ( 59, playback_frame_range::lastFrameIndex( range ) );
}

TEST( PlaybackFrameRange, CollapsedSingleFrameRangeStaysCollapsedByDefault )
{
    const playback_frame_range::CutRange range =
        playback_frame_range::normalizeCutRange( 1, 1, 60 );

    ASSERT_TRUE( range.valid );
    ASSERT_FALSE( range.changed );
    ASSERT_EQ( 1, range.cutIn );
    ASSERT_EQ( 1, range.cutOut );
}

TEST( PlaybackFrameRange, PlayPathRepairsCollapsedSingleFrameRange )
{
    const playback_frame_range::CutRange range =
        playback_frame_range::normalizeCutRange( 1, 1, 60, true );

    ASSERT_TRUE( range.valid );
    ASSERT_TRUE( range.changed );
    ASSERT_EQ( 1, range.cutIn );
    ASSERT_EQ( 60, range.cutOut );
    ASSERT_EQ( 0, playback_frame_range::firstFrameIndex( range ) );
    ASSERT_EQ( 59, playback_frame_range::lastFrameIndex( range ) );
}

TEST( PlaybackFrameRange, PlayPathLeavesLastFrameCollapseAtClipEndAlone )
{
    const playback_frame_range::CutRange range =
        playback_frame_range::normalizeCutRange( 60, 60, 60, true );

    ASSERT_TRUE( range.valid );
    ASSERT_FALSE( range.changed );
    ASSERT_EQ( 60, range.cutIn );
    ASSERT_EQ( 60, range.cutOut );
}

TEST( PlaybackFrameRange, NegativeRequestedFrameClampsBeforeUnsignedRenderRequest )
{
    bool changed = false;
    const int frame =
        playback_frame_range::clampFrameIndex( -1, 60, &changed );

    ASSERT_TRUE( changed );
    ASSERT_EQ( 0, frame );
}

TEST( PlaybackFrameRange, PastEndRequestedFrameClampsBeforeRenderRequest )
{
    bool changed = false;
    const int frame =
        playback_frame_range::clampFrameIndex( 429496, 60, &changed );

    ASSERT_TRUE( changed );
    ASSERT_EQ( 59, frame );
}

TEST( PlaybackFrameRange, UnsignedSentinelIsRejectedAtRenderBoundary )
{
    ASSERT_FALSE( playback_frame_range::isValidFrameNumber( 0xFFFFFFFFu, 60 ) );
    ASSERT_FALSE( playback_frame_range::isValidFrameNumber( 60u, 60 ) );
    ASSERT_TRUE( playback_frame_range::isValidFrameNumber( 59u, 60 ) );
}

// --- CUDA-PLAYBACK-CONTACT-SHEET-2 round 2 -----------------------------------------------

TEST( PlaybackFrameRange, DropFrameModeWithLoopNeverPresentsTheLastFrameOfARange )
{
    // BLOCKER repro: a ~1.7-frame-per-tick drop step, Loop on, over cut range [cutIn=1,
    // cutOut=61] (0-based last frame 60). advanceDropFrameTick's wrap check fires on the
    // position a tick is ABOUT to reach and subtracts before that position is ever returned,
    // so the range's last frame can never come out of this function with loop enabled -- which
    // is exactly why the contact-sheet capture pass's final target (sheetEndFrame == cutOut-1
    // on a wrapped run) was never satisfied before this round's fix.
    const int cutInValue = 1;
    const int cutOutValue = 61;
    const int lastFrame = cutOutValue - 1;
    double position = 0.0;
    bool sawLastFrame = false;
    for( int tick = 0; tick < 2000; ++tick )
    {
        const playback_frame_range::DropFrameTickResult result =
            playback_frame_range::advanceDropFrameTick(
                position, 1.7, cutInValue, cutOutValue, true );
        position = result.position;
        if( static_cast<int>( position ) == lastFrame ) sawLastFrame = true;
    }
    ASSERT_FALSE( sawLastFrame );
}

TEST( PlaybackFrameRange, DropFrameModeWithoutLoopClampsExactlyToTheLastFrame )
{
    // Sanity check for advanceDropFrameTick's non-loop branch, which the pre-round-2 code
    // already relied on (Loop off + drop-frame on does present cutOut-1 via the clamp) -- the
    // extraction must not change this existing, already-correct behaviour.
    const int cutInValue = 1;
    const int cutOutValue = 61;
    double position = 58.4;
    const playback_frame_range::DropFrameTickResult result =
        playback_frame_range::advanceDropFrameTick( position, 1.7, cutInValue, cutOutValue, false );
    ASSERT_FALSE( result.wrapped );
    ASSERT_EQ( 60, static_cast<int>( result.position ) );
}

namespace
{
// Mirrors MainWindow::noteContactSheetPresentedFrame's target-satisfaction rule: targets are
// ascending, and within one mode's monotonic run the timeline only moves forward, so the first
// presented frame at or past the next target satisfies it, in order.
int countTargetsSatisfiedInOrder(
    const std::vector<int> & targets, const std::vector<int> & presentedFrames )
{
    size_t nextTarget = 0;
    for( int frame : presentedFrames )
    {
        while( nextTarget < targets.size() && frame >= targets[nextTarget] )
        {
            ++nextTarget;
        }
        if( nextTarget >= targets.size() ) break;
    }
    return static_cast<int>( nextTarget );
}
} // namespace

// CONTACT-SHEET-PLAYBACK-PARITY-1: the in-pass sheet grabs on the MEASURED Play, at the first
// presented frame past each target time. Targets are the centres of N equal slices of the play
// window, so every one lies strictly inside it whatever fps the leg reaches (a frame-number target
// past the last frame a slow leg reaches would never fire, and there is no replay to catch it).
TEST( PlaybackFrameRange, ContactSheetInPassTargetsAreSliceCentresStrictlyInsideTheWindow )
{
    const long long windowMs = 25000;
    long long previous = 0;
    for( int i = 0; i < 6; ++i )
    {
        const long long target = playback_frame_range::contactSheetInPassTargetMs( i, 6, windowMs );
        ASSERT_TRUE( target > previous );
        ASSERT_TRUE( target < windowMs );
        previous = target;
    }
    ASSERT_EQ( static_cast<long long>( 2083 ), playback_frame_range::contactSheetInPassTargetMs( 0, 6, windowMs ) );
    ASSERT_EQ( static_cast<long long>( 22917 ), playback_frame_range::contactSheetInPassTargetMs( 5, 6, windowMs ) );
    ASSERT_EQ( static_cast<long long>( 12500 ), playback_frame_range::contactSheetInPassTargetMs( 0, 1, windowMs ) );
    ASSERT_EQ( static_cast<long long>( 0 ), playback_frame_range::contactSheetInPassTargetMs( 0, 0, windowMs ) );
}

namespace
{
// One measured Play as runGuiPlaybackSmoke runs it: frame k is presented at k*1000/fps ms with k+1 source frames
// consumed; the present hook (noteContactSheetPresentedFrame) takes each due target, then the wait loop asks
// evaluatePlayStop and stops on Reached. Returns the in-pass targets captured before the stop.
int simulateInPassCaptures( bool unpaced, double fps, int frameCount, double playSeconds, double nativeFps )
{
    const int64_t required = playback_frame_range::requiredSourceFrames( nativeFps, playSeconds );
    const long long windowMs = std::llround( playSeconds * 1000.0 );
    const int64_t safetyMs = playback_frame_range::playSafetyMs( playSeconds );
    int next = 0;
    for( int64_t k = 0; ; ++k )
    {
        const int64_t elapsedMs = static_cast<int64_t>( std::llround( static_cast<double>( k ) * 1000.0 / fps ) );
        const int64_t consumed = k + 1;
        // The hook takes at most one target per present.
        if( next < frameCount
         && playback_frame_range::contactSheetInPassTargetDue(
                unpaced, elapsedMs, playback_frame_range::contactSheetInPassTargetMs( next, frameCount, windowMs ),
                consumed, playback_frame_range::contactSheetInPassTargetSourceFrames( next, frameCount, required ) ) )
        {
            ++next;
        }
        const playback_frame_range::PlayStopState state = playback_frame_range::evaluatePlayStop(
            consumed, required, true, elapsedMs, safetyMs, playback_frame_range::PlayPaceMode::MeasuredInformational );
        if( state != playback_frame_range::PlayStopState::Continue ) return next;
    }
}
} // namespace

// VENUE-LEG-AGXOFF-UNPACED-HEADROOM-1 r2 (sol B1 counterexample): the shipped unpaced look leg
// (m16-1243-look-scale2-cinematic-agxoff-unpaced.json: playSeconds 20, contactSheetFrames 1) on a 24 fps clip
// needs 480 source frames. Unpaced at 60 fps it stops at 8000 ms; its one wall-clock target is 10000 ms, so zero of
// one were captured and the healthy faster run exited 14. Declared ceiling: every fps up to 120 must capture all of
// its targets (and below the paced rate too); frameCount 1 and 6 both.
TEST( PlaybackFrameRange, UnpacedInPassTargetsAreReachedBeforeTheSourceFrameStopAtAnyFpsUpTo120 )
{
    ASSERT_EQ( static_cast<int64_t>( 480 ), playback_frame_range::requiredSourceFrames( 24.0, 20.0 ) );
    ASSERT_EQ( static_cast<int64_t>( 240 ), playback_frame_range::contactSheetInPassTargetSourceFrames( 0, 1, 480 ) );
    ASSERT_EQ( 1, simulateInPassCaptures( true, 60.0, 1, 20.0, 24.0 ) );
    for( int fps = 12; fps <= 120; ++fps )
    {
        ASSERT_EQ( 1, simulateInPassCaptures( true, static_cast<double>( fps ), 1, 20.0, 24.0 ) );
        ASSERT_EQ( 6, simulateInPassCaptures( true, static_cast<double>( fps ), 6, 20.0, 24.0 ) );
    }
    // Every unpaced target is strictly inside the required frames, ascending.
    int64_t previous = 0;
    for( int i = 0; i < 6; ++i )
    {
        const int64_t target = playback_frame_range::contactSheetInPassTargetSourceFrames( i, 6, 480 );
        ASSERT_TRUE( target > previous );
        ASSERT_TRUE( target < 480 );
        previous = target;
    }
    ASSERT_EQ( static_cast<int64_t>( 0 ), playback_frame_range::contactSheetInPassTargetSourceFrames( 0, 0, 480 ) );
    ASSERT_EQ( static_cast<int64_t>( 0 ), playback_frame_range::contactSheetInPassTargetSourceFrames( 0, 1, 0 ) );
    // Never due on an unknown requirement, whatever the wall clock says.
    ASSERT_FALSE( playback_frame_range::contactSheetInPassTargetDue( true, 999999, 10000, 999, 0 ) );
}

// The paced rule is unchanged: a PACED Play that stops before a wall-clock target leaves that target uncaptured, so
// the sheet stays short and runGuiPlaybackSmoke still exits 14 ("only %1 of %2 in-pass targets" in MainWindow.cpp,
// pinned by test_contact_sheet_capture_wiring.cpp). Source frames never make a paced target due.
TEST( PlaybackFrameRange, PacedInPassTargetsStayOnTheWallClockAndAMissedOneStaysMissed )
{
    ASSERT_EQ( 0, simulateInPassCaptures( false, 60.0, 1, 20.0, 24.0 ) );
    ASSERT_EQ( 1, simulateInPassCaptures( false, 24.0, 1, 20.0, 24.0 ) );
    ASSERT_FALSE( playback_frame_range::contactSheetInPassTargetDue( false, 8000, 10000, 480, 240 ) );
    ASSERT_TRUE( playback_frame_range::contactSheetInPassTargetDue( false, 10000, 10000, 1, 240 ) );
}

// MERGE-MASTER r3 (adversary A3 input): M16-1457, 1499 required source frames at 59.94 fps conformed to 24 fps
// (62.4 s of wall clock), six in-pass frames. The targets are the source-window centres 125 .. 1374, not the
// wall-clock centres of a 25 s window (~source frames 50 .. 550). Paced native keeps the wall clock; unpaced is unchanged.
TEST( PlaybackFrameRange, ConformedInPassTargetsAreSourceFrameCentresOfTheWholeSourceWindow )
{
    ASSERT_TRUE( playback_frame_range::contactSheetInPassTargetsAreSourceFrames( false, true, 1499 ) );
    ASSERT_FALSE( playback_frame_range::contactSheetInPassTargetsAreSourceFrames( false, false, 1499 ) );
    ASSERT_TRUE( playback_frame_range::contactSheetInPassTargetsAreSourceFrames( true, false, 1499 ) );
    ASSERT_TRUE( playback_frame_range::contactSheetInPassTargetsAreSourceFrames( true, false, 0 ) );
    ASSERT_FALSE( playback_frame_range::contactSheetInPassTargetsAreSourceFrames( false, true, 0 ) );
    const int64_t expected[] = { 125, 375, 625, 874, 1124, 1374 };
    for( int i = 0; i < 6; ++i )
        ASSERT_EQ( expected[i], playback_frame_range::contactSheetInPassTargetSourceFrames( i, 6, 1499 ) );
    // Due on source frames consumed, whatever the wall clock: the last target is reached after 57 s of a 62 s Play.
    ASSERT_FALSE( playback_frame_range::contactSheetInPassTargetDue( true, 22917, 22917, 551, 1374 ) );
    ASSERT_TRUE( playback_frame_range::contactSheetInPassTargetDue( true, 57250, 22917, 1374, 1374 ) );
}

// The grabs run on the GUI thread inside the measured interval, so the honest figure next to the
// leg's fps is the fps with their recorded cost taken out of the elapsed time. It can only be the
// same or higher, and it equals the measured fps when nothing was grabbed.
TEST( PlaybackFrameRange, FpsExcludingGrabCostRemovesOnlyTheRecordedGrabTime )
{
    ASSERT_NEAR( 24.0, playback_frame_range::fpsExcludingGrabCost( 600, 25000.0, 0.0 ), 1e-9 );
    ASSERT_NEAR( 600.0 / 24.88, playback_frame_range::fpsExcludingGrabCost( 600, 25000.0, 120.0 ), 1e-9 );
    ASSERT_TRUE( playback_frame_range::fpsExcludingGrabCost( 600, 25000.0, 120.0 )
                 > playback_frame_range::fpsExcludingGrabCost( 600, 25000.0, 0.0 ) );
    // A grab total that swallows the whole interval is a broken record, not an infinite fps.
    ASSERT_NEAR( 0.0, playback_frame_range::fpsExcludingGrabCost( 600, 25000.0, 25000.0 ), 1e-9 );
    ASSERT_NEAR( 0.0, playback_frame_range::fpsExcludingGrabCost( 600, 0.0, 0.0 ), 1e-9 );
}

TEST( PlaybackFrameRange, ContactSheetTargetFrameLastTargetEqualsTheSpanEnd )
{
    const int sheetStartFrame = 0;
    const int sheetEndFrame = 60;
    ASSERT_EQ( sheetStartFrame, playback_frame_range::contactSheetTargetFrame(
        0, 8, sheetStartFrame, sheetEndFrame ) );
    ASSERT_EQ( sheetEndFrame, playback_frame_range::contactSheetTargetFrame(
        7, 8, sheetStartFrame, sheetEndFrame ) );
}

TEST( PlaybackFrameRange,
      ContactSheetTargetsOnAWrappedSpanAreFullyReachedOnlyWithDropFrameModeForcedOff )
{
    // Full span/target reproduction (CUDA-PLAYBACK-CONTACT-SHEET-2 round 2 BLOCKER): a wrapped
    // run's capture span is cutIn-1..cutOut-1 (MainWindow.cpp's wrapped-span override), and its
    // targets are distributed across that span via contactSheetTargetFrame, so the last target
    // always equals the span end.
    const int cutInValue = 1;
    const int cutOutValue = 61;
    const int sheetStartFrame = cutInValue - 1; // 0
    const int sheetEndFrame = cutOutValue - 1;  // 60
    const int contactSheetFrames = 8;

    std::vector<int> targets;
    for( int i = 0; i < contactSheetFrames; ++i )
    {
        targets.push_back( playback_frame_range::contactSheetTargetFrame(
            i, contactSheetFrames, sheetStartFrame, sheetEndFrame ) );
    }
    ASSERT_EQ( sheetEndFrame, targets.back() );

    // Pre-round-2 behaviour: drop-frame mode stays on through the capture replay. Run well past
    // a single loop cycle so a lucky single-cycle overshoot can't hide the defect.
    std::vector<int> dropModePresented;
    double dropPosition = static_cast<double>( sheetStartFrame );
    for( int tick = 0; tick < 200; ++tick )
    {
        const playback_frame_range::DropFrameTickResult result =
            playback_frame_range::advanceDropFrameTick(
                dropPosition, 1.7, cutInValue, cutOutValue, true );
        dropPosition = result.position;
        dropModePresented.push_back( static_cast<int>( dropPosition ) );
    }
    ASSERT_TRUE( countTargetsSatisfiedInOrder( targets, dropModePresented )
                 < static_cast<int>( targets.size() ) );

    // Round-2 fix: drop-frame mode forced off for the capture replay, so playbackHandling's
    // normal-mode branch advances by exactly one frame per tick and loops cutOut -> cutIn on
    // the following tick (MainWindow.cpp's unchanged outer "when on last frame" check) --
    // every target, including the last, is satisfied before any wrap can occur.
    std::vector<int> normalModePresented;
    int normalPosition = sheetStartFrame;
    for( int tick = 0; tick < ( sheetEndFrame - sheetStartFrame ) + 5; ++tick )
    {
        normalModePresented.push_back( normalPosition );
        if( normalPosition >= sheetEndFrame ) break;
        ++normalPosition;
    }
    ASSERT_EQ( static_cast<int>( targets.size() ),
               countTargetsSatisfiedInOrder( targets, normalModePresented ) );
}

TEST( PlaybackFrameRange, LoopWrapTransitionRequiresLoopActive )
{
    // HARDENING repro (LOOP-WRAP-QUALIFICATION): an external backward scrub during a
    // NON-looping session must not be classified as a loop wrap, even though the jump size
    // alone (a full cut-range width) would otherwise look exactly like one.
    ASSERT_FALSE( playback_frame_range::isContactSheetLoopWrapTransition(
        /*loopActive=*/false, /*cutInFrame=*/0, /*cutOutFrame=*/60,
        /*lastPresentedFrame=*/59, /*displayFrame=*/1 ) );
}

TEST( PlaybackFrameRange, LoopWrapTransitionRequiresAJumpConsistentWithTheLoopWidth )
{
    // An arbitrary backward scrub or stress seek to an earlier frame, even with Loop active,
    // is not a wrap unless the jump is (close to) the whole loop-range width.
    ASSERT_FALSE( playback_frame_range::isContactSheetLoopWrapTransition(
        /*loopActive=*/true, /*cutInFrame=*/0, /*cutOutFrame=*/60,
        /*lastPresentedFrame=*/40, /*displayFrame=*/35 ) );
}

TEST( PlaybackFrameRange, LoopWrapTransitionAcceptsTheDropFrameOvershootCase )
{
    // The genuine repro this round fixes: Loop active, drop-frame mode presents a frame short
    // of cutOut-1 (never reaching it, see DropFrameModeWithLoopNeverPresentsTheLastFrameOfARange
    // above) before wrapping close to cutIn.
    ASSERT_TRUE( playback_frame_range::isContactSheetLoopWrapTransition(
        /*loopActive=*/true, /*cutInFrame=*/0, /*cutOutFrame=*/60,
        /*lastPresentedFrame=*/58, /*displayFrame=*/1 ) );
}

// ---- PLAYBACK-CLIP-LENGTH-ENFORCE-1 round 2 (sol BLOCKER 4): the wrap is RECORDED where it happens ----
//
// The presented-frame heuristic misses a genuine wrap when dropped frames leave the last presented
// frame short of the range end: over 0..719 a presented 700 followed by a presented 0 jumps back by
// 700, under the 711 (width 719 - tolerance 8) threshold. The engine's own wrap branch cannot miss it.

TEST( PlaybackWrapRecorder, DroppedFramesBeforeTheWrapStillRecordAnEngineWrap )
{
    const int cutIn = 1, cutOut = 720;               // spin-box values (1-based): frames 0..719
    playback_frame_range::PlaybackWrapRecorder recorder;

    // The last presented frame is 700; the next drop-frame tick advances 19 frames at once (the 19
    // in between are dropped), carrying the position to the range end, so the engine wraps to 0.
    const playback_frame_range::DropFrameTickResult tick =
        playback_frame_range::advanceDropFrameTick( 700.0, 19.0, cutIn, cutOut, /*loopEnabled=*/true );
    ASSERT_TRUE( tick.wrapped );
    ASSERT_EQ( 0, static_cast<int>( tick.position ) );
    if( tick.wrapped ) recorder.noteEngineWrap();   // exactly what MainWindow::playbackHandling does

    // The heuristic alone (the r1 backstop) calls this "not a wrap": that is the escape.
    ASSERT_FALSE( playback_frame_range::isContactSheetLoopWrapTransition(
        /*loopActive=*/true, cutIn - 1, cutOut - 1,
        /*lastPresentedFrame=*/700, /*displayFrame=*/static_cast<int>( tick.position ) ) );
    ASSERT_FALSE( recorder.inferredWrap );

    // The recorder reports wrapped=1 regardless.
    ASSERT_TRUE( recorder.wrapped() );
    ASSERT_EQ( 1, recorder.engineWraps );
}

TEST( PlaybackWrapRecorder, ALongLoopingRunCountsEveryWrapItMakes )
{
    const int cutIn = 1, cutOut = 720;
    playback_frame_range::PlaybackWrapRecorder recorder;
    double position = 0.0;
    int wrapsSeen = 0;
    // 1.7 frames per tick (a fast host dropping frames): 1300 ticks cover ~2210 frames = ~3 laps of 719.
    for( int tick = 0; tick < 1300; ++tick )
    {
        const playback_frame_range::DropFrameTickResult step =
            playback_frame_range::advanceDropFrameTick( position, 1.7, cutIn, cutOut, true );
        position = step.position;
        if( step.wrapped ) { recorder.noteEngineWrap(); ++wrapsSeen; }
    }
    ASSERT_EQ( 3, wrapsSeen );
    ASSERT_EQ( 3, recorder.engineWraps );
    ASSERT_TRUE( recorder.wrapped() );
}

TEST( PlaybackWrapRecorder, ARunThatNeverReachesTheEndOrCannotLoopRecordsNothing )
{
    const int cutIn = 1, cutOut = 720;
    playback_frame_range::PlaybackWrapRecorder shortRun;   // 24 s of a 30 s clip: never reaches the end
    double position = 0.0;
    for( int tick = 0; tick < 340; ++tick )
    {
        const playback_frame_range::DropFrameTickResult step =
            playback_frame_range::advanceDropFrameTick( position, 1.7, cutIn, cutOut, true );
        position = step.position;
        if( step.wrapped ) shortRun.noteEngineWrap();
    }
    ASSERT_FALSE( shortRun.wrapped() );

    playback_frame_range::PlaybackWrapRecorder noLoop;      // Loop off: clamps at the last frame, no wrap
    position = 700.0;
    for( int tick = 0; tick < 50; ++tick )
    {
        const playback_frame_range::DropFrameTickResult step =
            playback_frame_range::advanceDropFrameTick( position, 19.0, cutIn, cutOut, false );
        position = step.position;
        if( step.wrapped ) noLoop.noteEngineWrap();
    }
    ASSERT_FALSE( noLoop.wrapped() );
    ASSERT_EQ( 719, static_cast<int>( position ) );
}

TEST( PlaybackWrapRecorder, TheHeuristicCanStillAddASignalButNeverRemoveOne )
{
    playback_frame_range::PlaybackWrapRecorder recorder;
    recorder.noteInferredWrap();
    ASSERT_TRUE( recorder.wrapped() );
    ASSERT_EQ( 0, recorder.engineWraps );

    playback_frame_range::PlaybackWrapRecorder engineOnly;
    engineOnly.noteEngineWrap();
    ASSERT_TRUE( engineOnly.wrapped() );
    ASSERT_FALSE( engineOnly.inferredWrap );
}

// ---------------------------------------------------------------------------------------------------------
// PLAYBACK-CLIP-LENGTH-ENFORCE-2: the app-side play gate (evaluatePlayableWindow / ProgrammaticPlayLedger)
// and the widened wrap recorder. All pure -- the GUI's programmaticPlay() is a thin wrapper that feeds these
// the live slider / cut spin boxes / clip header and triggers Play only when admit() says so.
// ---------------------------------------------------------------------------------------------------------
namespace
{
const double kFps = 24.0;
const int kFrames30s = 720;   // 30 s at 24 fps
using playback_frame_range::evaluatePlayableWindow;
using playback_frame_range::PlayableWindowVerdict;
using playback_frame_range::ProgrammaticPlayLedger;
}

TEST( PlayableWindow, TheRound2BlockerATwoFrameCutRangeOnAThirtySecondClipIsRefused )
{
    // fable r2 / sol r2 repro: a 720-frame clip, a receipt with cutIn=1 cutOut=2, -Seconds 24, Look Assist on:
    // the whole clip is 30 s but only 2 frames would play. The gate must refuse before Play.
    const PlayableWindowVerdict v = evaluatePlayableWindow( 0, 1, 2, kFrames30s, kFps, 24.0 );
    ASSERT_FALSE( v.ok );
    ASSERT_EQ( std::string( "CLIP_TOO_SHORT" ), std::string( v.reason ) );
    ASSERT_EQ( std::string( "cut_range" ), std::string( v.scope ) );
    ASSERT_EQ( 2, v.playableFrames );
    ASSERT_TRUE( v.playableSeconds < 0.1 );
    ASSERT_TRUE( v.requiredSeconds >= 24.0 );
}

TEST( PlayableWindow, EveryTrackedReceiptCutRangeIsRefusedOnAThirtySecondClip )
{
    // The cut outs the tracked receipts carry (fable r2): 2, 4, 6, 16, 143, 283, 461 -- all under 20 s at 24 fps.
    const int cutOuts[] = { 2, 4, 6, 16, 143, 283, 461 };
    for( const int cutOut : cutOuts )
    {
        const PlayableWindowVerdict v = evaluatePlayableWindow( 0, 1, cutOut, kFrames30s, kFps, 20.0 );
        ASSERT_FALSE( v.ok );
        ASSERT_EQ( std::string( "cut_range" ), std::string( v.scope ) );
    }
}

TEST( PlayableWindow, ATwentySecondWindowFromTheCurrentPositionIsAdmittedAndOneFrameLessIsNot )
{
    // 480 frames = exactly 20 s at 24 fps.
    PlayableWindowVerdict v = evaluatePlayableWindow( 0, 1, 480, 720, kFps, 20.0 );
    ASSERT_TRUE( v.ok );
    ASSERT_EQ( 480, v.playableFrames );
    ASSERT_EQ( std::string( "" ), std::string( v.reason ) );

    v = evaluatePlayableWindow( 0, 1, 479, 720, kFps, 20.0 );
    ASSERT_FALSE( v.ok );

    // Position-aware: the same full range is refused when the position is 1 frame in (479 frames left).
    v = evaluatePlayableWindow( 1, 1, 480, 720, kFps, 20.0 );
    ASSERT_FALSE( v.ok );
    ASSERT_EQ( 479, v.playableFrames );
    v = evaluatePlayableWindow( 1, 1, 481, 720, kFps, 20.0 );
    ASSERT_TRUE( v.ok );
}

TEST( PlayableWindow, TheRequestedWindowRaisesTheBarAboveTwentySeconds )
{
    // 30 s clip, a 25 s requested window from frame 0: ok; from frame 130 (only 24.6 s left): refused.
    ASSERT_TRUE( evaluatePlayableWindow( 0, 1, 720, 720, kFps, 25.0 ).ok );
    const PlayableWindowVerdict v = evaluatePlayableWindow( 130, 1, 720, 720, kFps, 25.0 );
    ASSERT_FALSE( v.ok );
    ASSERT_EQ( std::string( "cut_range" ), std::string( v.scope ) );
    // A request under the floor never lowers it.
    ASSERT_FALSE( evaluatePlayableWindow( 0, 1, 100, 720, kFps, 1.0 ).ok );
}

TEST( PlayableWindow, ThePlayheadAtTheLastFrameIsRefusedBecauseTheJumpToFirstFrameIsAReplay )
{
    // on_actionPlay_triggered jumps to the first frame when Play is pressed on the last frame; from the last
    // frame the window is ONE frame, so a programmatic Play there is refused rather than replayed.
    const PlayableWindowVerdict v = evaluatePlayableWindow( 719, 1, 720, 720, kFps, 20.0 );
    ASSERT_FALSE( v.ok );
    ASSERT_EQ( 1, v.playableFrames );
    // And past the cut out (position beyond Out) nothing is left at all.
    ASSERT_EQ( 0, evaluatePlayableWindow( 400, 1, 300, 720, kFps, 20.0 ).playableFrames );
}

TEST( PlayableWindow, ACollapsedRangeIsMeasuredAsThePlayPathRepairsIt )
{
    // cutIn == cutOut == 1 is widened to the whole clip by the play path (normalizeCutRange repair=true), so
    // the window the gate measures is the clip, not one frame: a 30 s clip is admitted, the 2-frame fixture not.
    ASSERT_TRUE( evaluatePlayableWindow( 0, 1, 1, 720, kFps, 20.0 ).ok );
    ASSERT_FALSE( evaluatePlayableWindow( 0, 1, 1, 2, kFps, 20.0 ).ok );
}

TEST( PlayableWindow, TheTrackedFixturesAreRefusedWhateverTheCutRange )
{
    // 2 and 16 frames (tiny_dual_iso / large_dual_iso): clip-scope refusal.
    PlayableWindowVerdict v = evaluatePlayableWindow( 0, 1, 2, 2, 24.0, 20.0 );
    ASSERT_FALSE( v.ok );
    ASSERT_EQ( std::string( "clip" ), std::string( v.scope ) );
    v = evaluatePlayableWindow( 0, 1, 16, 16, 23.976, 20.0 );
    ASSERT_FALSE( v.ok );
    ASSERT_EQ( std::string( "clip" ), std::string( v.scope ) );
}

TEST( PlayableWindow, AnUnknownClipFailsClosedWithATypedReason )
{
    PlayableWindowVerdict v = evaluatePlayableWindow( 0, 1, 720, 0, kFps, 20.0 );
    ASSERT_FALSE( v.ok );
    ASSERT_EQ( std::string( "CLIP_LENGTH_UNKNOWN" ), std::string( v.reason ) );
    v = evaluatePlayableWindow( 0, 1, 720, 720, 0.0, 20.0 );
    ASSERT_FALSE( v.ok );
    ASSERT_EQ( std::string( "CLIP_LENGTH_UNKNOWN" ), std::string( v.reason ) );
}

TEST( ProgrammaticPlayLedger, TheFirstAdmittedPlayIsTheOnlyOneARestartReplayOrStressSwitchIsRefused )
{
    ProgrammaticPlayLedger ledger;
    const PlayableWindowVerdict good = evaluatePlayableWindow( 0, 1, 720, 720, kFps, 24.0 );
    ASSERT_TRUE( good.ok );
    ASSERT_TRUE( ledger.admit( good ) );
    ASSERT_EQ( 1, ledger.admitted );

    // The same perfectly good window a SECOND time (restart, re-Play, stress-switch re-Play, contact-sheet
    // replay) is REFUSED, not re-gated.
    ASSERT_FALSE( ledger.admit( good ) );
    ASSERT_EQ( std::string( "REPLAY_REFUSED" ), std::string( ledger.lastRefusalReason ) );
    ASSERT_FALSE( ledger.admit( good ) );
    ASSERT_EQ( 1, ledger.admitted );
    ASSERT_EQ( 2, ledger.refused );
}

TEST( ProgrammaticPlayLedger, ARefusedWindowDoesNotUseUpTheProcessesOnePlay )
{
    ProgrammaticPlayLedger ledger;
    ASSERT_FALSE( ledger.admit( evaluatePlayableWindow( 0, 1, 2, 720, kFps, 24.0 ) ) );
    ASSERT_EQ( std::string( "CLIP_TOO_SHORT" ), std::string( ledger.lastRefusalReason ) );
    ASSERT_EQ( 0, ledger.admitted );
    ASSERT_TRUE( ledger.admit( evaluatePlayableWindow( 0, 1, 720, 720, kFps, 24.0 ) ) );
    ASSERT_EQ( 1, ledger.admitted );
}

TEST( PlaybackWrapRecorder, JumpToFirstAndRestartsCountAsReplaysAndMakeTheRunInvalid )
{
    playback_frame_range::PlaybackWrapRecorder jump;
    jump.noteJumpToFirst();
    ASSERT_TRUE( jump.wrapped() );
    ASSERT_EQ( 1, jump.replayCount() );
    ASSERT_EQ( 0, jump.engineWraps );

    playback_frame_range::PlaybackWrapRecorder restart;
    restart.noteRestart();
    ASSERT_TRUE( restart.wrapped() );
    ASSERT_EQ( 1, restart.replayCount() );

    playback_frame_range::PlaybackWrapRecorder all;
    all.noteEngineWrap();
    all.noteJumpToFirst();
    all.noteRestart();
    ASSERT_EQ( 3, all.replayCount() );

    playback_frame_range::PlaybackWrapRecorder clean;   // one Play from frame 0 to the end: nothing recorded
    ASSERT_FALSE( clean.wrapped() );
    ASSERT_EQ( 0, clean.replayCount() );
}

TEST( PlaybackWrapRecorder, MainWindowCountsTheSecondPlayStartAsARestartAndTheLastFramePlayAsAJump )
{
    // Mirrors MainWindow::on_actionPlay_toggled (++m_playStartsInProcess > 1 -> noteRestart) and
    // on_actionPlay_triggered (position+1 >= cutOut -> noteJumpToFirst).
    playback_frame_range::PlaybackWrapRecorder recorder;
    int playStarts = 0;
    const auto pressPlay = [&]( int position, int cutOut )
    {
        if( position + 1 >= cutOut ) recorder.noteJumpToFirst();
        if( ++playStarts > 1 ) recorder.noteRestart();
    };
    pressPlay( 0, 720 );
    ASSERT_FALSE( recorder.wrapped() );   // the one measured Play
    pressPlay( 0, 720 );                  // a second Play of any origin
    ASSERT_EQ( 1, recorder.restartCount );
    pressPlay( 719, 720 );                // pressed on the last frame
    ASSERT_EQ( 1, recorder.jumpToFirstCount );
    ASSERT_EQ( 3, recorder.replayCount() );
}

TEST( PlayableWindow, APresentedFramesTargetIsAPlayWindowAndMustReachTheFloorToo )
{
    using playback_frame_range::presentedFramesTargetReachesFloor;
    // 0 = no early stop: nothing to check.
    ASSERT_TRUE( presentedFramesTargetReachesFloor( 0, 24.0 ) );
    // The pinned-frame capture default (24 frames, ~1 s) is a short play and is refused.
    ASSERT_FALSE( presentedFramesTargetReachesFloor( 24, 24.0 ) );
    ASSERT_FALSE( presentedFramesTargetReachesFloor( 479, 24.0 ) );
    // 480 frames at 24 fps is exactly 20 s; 480 at 23.976 is 20.02 s; 500 at 25 fps is 20 s.
    ASSERT_TRUE( presentedFramesTargetReachesFloor( 480, 24.0 ) );
    ASSERT_TRUE( presentedFramesTargetReachesFloor( 480, 23.976 ) );
    ASSERT_TRUE( presentedFramesTargetReachesFloor( 500, 25.0 ) );
    ASSERT_FALSE( presentedFramesTargetReachesFloor( 480, 29.97 ) );   // 16 s
    // An unknown frame rate fails closed.
    ASSERT_FALSE( presentedFramesTargetReachesFloor( 1000, 0.0 ) );
}

// ---------------------------------------------------------------------------------------------------------
// PLAYBACK-CLIP-LENGTH-ENFORCE-2 round 2 (hub ruling): the REQUESTED / played duration of every programmatic
// Play must itself be >= 20 s -- not only the available window. A refusal is typed and happens before Play.
// ---------------------------------------------------------------------------------------------------------
TEST( PlayableWindow, SolB1ARequestedWindowUnderTheFloorIsRefusedEvenWhenTheAvailableFootageIsLong )
{
    // sol r1 B1 repro: evaluatePlayableWindow(0, 1, 720, 720, 24, 1) was ok (30 s available vs a raised
    // 20 s bar) while the caller's own 1 s stop timer ended Play after one second.
    const PlayableWindowVerdict v = evaluatePlayableWindow( 0, 1, 720, 720, 24.0, 1.0 );
    ASSERT_FALSE( v.ok );
    ASSERT_EQ( std::string( "PLAY_DURATION_TOO_SHORT" ), std::string( v.reason ) );
    ASSERT_EQ( std::string( "requested" ), std::string( v.scope ) );
}

TEST( PlayableWindow, TheRequestedWindowFloorIsExactAndZeroMeansNoWindowAtAll )
{
    ASSERT_FALSE( evaluatePlayableWindow( 0, 1, 720, 720, kFps, 0.0 ).ok );     // "no timer" is not 20 s
    ASSERT_FALSE( evaluatePlayableWindow( 0, 1, 720, 720, kFps, 5.0 ).ok );
    ASSERT_FALSE( evaluatePlayableWindow( 0, 1, 720, 720, kFps, 19.999 ).ok );
    ASSERT_TRUE( evaluatePlayableWindow( 0, 1, 720, 720, kFps, 20.0 ).ok );
    ASSERT_TRUE( evaluatePlayableWindow( 0, 1, 720, 720, kFps, 24.0 ).ok );
    ASSERT_FALSE( evaluatePlayableWindow( 0, 1, 720, 720, kFps, -3.0 ).ok );
    // The ledger never admits a short request either, and a short request does not use up the one Play.
    ProgrammaticPlayLedger ledger;
    ASSERT_FALSE( ledger.admit( evaluatePlayableWindow( 0, 1, 720, 720, kFps, 1.0 ) ) );
    ASSERT_EQ( std::string( "PLAY_DURATION_TOO_SHORT" ), std::string( ledger.lastRefusalReason ) );
    ASSERT_EQ( 0, ledger.admitted );
}

TEST( PlayableWindow, TheSmokePlayRequestIsTheSoonerOfTheTimeoutAndThePresentedFramesTarget )
{
    using playback_frame_range::smokePlayRequestSeconds;
    // No target: the --seconds timeout is the window.
    ASSERT_NEAR( 24.0, smokePlayRequestSeconds( 24000, 0, kFps ), 1e-9 );
    // A target ends Play as soon as it is met, or at the timeout if that comes first: the window is the
    // SMALLER of the two (the pre-fix code took the larger and let a 5 s timeout hide behind a 25 s target).
    ASSERT_NEAR( 5.0, smokePlayRequestSeconds( 5000, 600, kFps ), 1e-9 );
    ASSERT_NEAR( 20.0, smokePlayRequestSeconds( 40000, 480, kFps ), 1e-9 );
    // A target with an unknown fps fails closed to a window the floor refuses.
    const double unknownFps = 0.0;
    ASSERT_FALSE( evaluatePlayableWindow( 0, 1, 720, 720, kFps, smokePlayRequestSeconds( 40000, 480, unknownFps ) ).ok );
    // The pre-existing 100 ms floor on the timeout is kept.
    ASSERT_NEAR( 0.1, smokePlayRequestSeconds( 1, 0, kFps ), 1e-9 );
}

// sol B3 / fable PLAY-GATE-F3-REPAIR-DIVERGENCE-1: the gate must measure the range the ENGINE plays.
TEST( PlayableWindow, SolB3WithTheCollapsedRangeRepairDisabledAOneFrameRangeIsRefused )
{
    // 720 frames, receipt cutIn=cutOut=1, MLVAPP_F3_DISABLE_CUT_RANGE_REPAIR=1: the engine leaves the range at
    // one frame (it refuses to widen it) and Play reaches the stop path at once.
    const PlayableWindowVerdict off = evaluatePlayableWindow( 0, 1, 1, 720, kFps, 20.0, 20.0, false );
    ASSERT_FALSE( off.ok );
    ASSERT_EQ( std::string( "cut_range" ), std::string( off.scope ) );
    ASSERT_EQ( 1, off.playableFrames );
    // Repair enabled (the default and the normal engine state): the same receipt plays the whole clip.
    ASSERT_TRUE( evaluatePlayableWindow( 0, 1, 1, 720, kFps, 20.0, 20.0, true ).ok );
    ASSERT_TRUE( evaluatePlayableWindow( 0, 1, 1, 720, kFps, 20.0 ).ok );
}

TEST( PlayableWindow, FableCutInEqualsCutOutFiveOnAThirtySecondClipPlaysFiveFramesWhenRepairIsDisabled )
{
    const PlayableWindowVerdict off = evaluatePlayableWindow( 0, 5, 5, 720, kFps, 24.0, 20.0, false );
    ASSERT_FALSE( off.ok );
    ASSERT_EQ( 5, off.playableFrames );   // frames 0..4: playbackHandling stops at slider >= cutOut - 1
    const PlayableWindowVerdict on = evaluatePlayableWindow( 0, 5, 5, 720, kFps, 24.0, 20.0, true );
    ASSERT_TRUE( on.ok );
}

TEST( PlayableWindow, WithTheRepairDisabledAnInvertedRangeIsMeasuredAsTheEngineStopsIt )
{
    // cutOut < cutIn: with repair the Play path widens it to the clip end; without it the engine stops at
    // slider >= cutOut - 1, so the window is what lies before the raw cut-out only.
    ASSERT_TRUE( evaluatePlayableWindow( 0, 400, 100, 720, kFps, 20.0, 20.0, true ).ok );
    const PlayableWindowVerdict off = evaluatePlayableWindow( 0, 400, 100, 720, kFps, 20.0, 20.0, false );
    ASSERT_FALSE( off.ok );
    ASSERT_EQ( 100, off.playableFrames );
    // A range that is already fine is the same either way.
    ASSERT_TRUE( evaluatePlayableWindow( 0, 1, 720, 720, kFps, 20.0, 20.0, false ).ok );
}

// sol B2: the lifecycle stress switch stops Play, so it may only happen after the floor.
TEST( PlayableWindow, TheLifecycleStressSwitchMayOnlyHappenAfterTheTwentySecondFloor )
{
    using playback_frame_range::minPlayWindowMs;
    using playback_frame_range::minPlayWindowSeconds;
    using playback_frame_range::stressSwitchReachesFloor;
    ASSERT_EQ( 20000, minPlayWindowMs( 23.976 ) );
    const double floor = minPlayWindowSeconds( 23.976 );
    ASSERT_FALSE( stressSwitchReachesFloor( 0, floor ) );
    ASSERT_FALSE( stressSwitchReachesFloor( 1000, floor ) );      // the pre-fix default: Play stopped after ~1 s
    ASSERT_FALSE( stressSwitchReachesFloor( 19999, floor ) );
    ASSERT_TRUE( stressSwitchReachesFloor( 20000, floor ) );
    ASSERT_TRUE( stressSwitchReachesFloor( 24000, floor ) );
    ASSERT_FALSE( stressSwitchReachesFloor( -1, floor ) );
    // HFR-10S-1: an HFR clip's switch may come at its own 10 s floor, never sooner; an unknown fps keeps 20 s.
    ASSERT_EQ( 10000, minPlayWindowMs( 59.94 ) );
    ASSERT_FALSE( stressSwitchReachesFloor( 9999, minPlayWindowSeconds( 59.94 ) ) );
    ASSERT_TRUE( stressSwitchReachesFloor( 10000, minPlayWindowSeconds( 59.94 ) ) );
    ASSERT_FALSE( stressSwitchReachesFloor( 10000, minPlayWindowSeconds( 0.0 ) ) );
}

// ---------------------------------------------------------------------------------------------------------
// PLAYBACK-CLIP-LENGTH-HFR-10S-1 (owner amendment 2026-10-15): "Amend rule so that hfr 60fps clips are allowed to
// be 10 seconds". The floor is minPlayWindowSeconds( NATIVE fps ): 10 s at >= 50 fps, 20 s below, 20 s unknown.
// ---------------------------------------------------------------------------------------------------------
TEST( HfrPlayFloor, TheFloorIsTenSecondsAtFiftyFpsAndAboveAndTwentyEverywhereElse )
{
    using playback_frame_range::minPlayWindowSeconds;
    using playback_frame_range::isHighFrameRate;
    ASSERT_NEAR( 10.0, minPlayWindowSeconds( 59.94 ), 1e-12 );
    ASSERT_NEAR( 10.0, minPlayWindowSeconds( 60.0 ), 1e-12 );
    ASSERT_NEAR( 10.0, minPlayWindowSeconds( 50.0 ), 1e-12 );
    ASSERT_NEAR( 10.0, minPlayWindowSeconds( 120.0 ), 1e-12 );
    ASSERT_NEAR( 20.0, minPlayWindowSeconds( 49.999 ), 1e-12 );
    ASSERT_NEAR( 20.0, minPlayWindowSeconds( 29.97 ), 1e-12 );
    ASSERT_NEAR( 20.0, minPlayWindowSeconds( 23.976 ), 1e-12 );
    // fail closed: an unknown / unusable fps is the 20 s floor, never 10
    ASSERT_NEAR( 20.0, minPlayWindowSeconds( 0.0 ), 1e-12 );
    ASSERT_NEAR( 20.0, minPlayWindowSeconds( -60.0 ), 1e-12 );
    ASSERT_NEAR( 20.0, minPlayWindowSeconds( std::numeric_limits<double>::quiet_NaN() ), 1e-12 );
    ASSERT_NEAR( 20.0, minPlayWindowSeconds( std::numeric_limits<double>::infinity() ), 1e-12 );
    ASSERT_FALSE( isHighFrameRate( std::numeric_limits<double>::quiet_NaN() ) );
    ASSERT_NEAR( 10.0, playback_frame_range::kLowestMinPlayWindowSeconds, 1e-12 );
}

TEST( HfrPlayFloor, PinnedWindowsAcceptedAndRefusedBeforePlay )
{
    // 59.94 fps 10 s ACCEPTED (12 s clip; ceil(10 x 59.94) = 600 source frames).
    const PlayableWindowVerdict a = evaluatePlayableWindow( 0, 1, 720, 720, 59.94, 10.0 );
    ASSERT_TRUE( a.ok );
    ASSERT_EQ( 600, a.requiredFrames );
    ASSERT_NEAR( 10.0, a.floorSeconds, 1e-12 );
    // 59.94 fps 9.9 s REFUSED.
    const PlayableWindowVerdict b = evaluatePlayableWindow( 0, 1, 720, 720, 59.94, 9.9 );
    ASSERT_FALSE( b.ok );
    ASSERT_EQ( std::string( "PLAY_DURATION_TOO_SHORT" ), std::string( b.reason ) );
    // ...and an HFR clip under 10 s of footage is CLIP_TOO_SHORT however long the request.
    ASSERT_EQ( std::string( "CLIP_TOO_SHORT" ), std::string( evaluatePlayableWindow( 0, 1, 599, 599, 59.94, 10.0 ).reason ) );
    // 23.976 fps 10 s REFUSED; 23.976 fps 20 s ACCEPTED.
    const PlayableWindowVerdict c = evaluatePlayableWindow( 0, 1, 720, 720, 23.976, 10.0 );
    ASSERT_FALSE( c.ok );
    ASSERT_EQ( std::string( "PLAY_DURATION_TOO_SHORT" ), std::string( c.reason ) );
    ASSERT_NEAR( 20.0, c.floorSeconds, 1e-12 );
    ASSERT_TRUE( evaluatePlayableWindow( 0, 1, 720, 720, 23.976, 20.0 ).ok );
    // unknown fps 10 s REFUSED (the 20 s floor applies before the length is even looked at).
    const PlayableWindowVerdict e = evaluatePlayableWindow( 0, 1, 720, 720, 0.0, 10.0 );
    ASSERT_FALSE( e.ok );
    ASSERT_EQ( std::string( "PLAY_DURATION_TOO_SHORT" ), std::string( e.reason ) );
    // 50 fps 10 s ACCEPTED (500 source frames).
    const PlayableWindowVerdict f = evaluatePlayableWindow( 0, 1, 600, 600, 50.0, 10.0 );
    ASSERT_TRUE( f.ok );
    ASSERT_EQ( 500, f.requiredFrames );
    // A presented-frames target is judged by the clip's own floor too.
    ASSERT_TRUE( playback_frame_range::presentedFramesTargetReachesFloor( 600, 59.94 ) );
    ASSERT_FALSE( playback_frame_range::presentedFramesTargetReachesFloor( 599, 59.94 ) );
    ASSERT_FALSE( playback_frame_range::presentedFramesTargetReachesFloor( 300, 29.97 ) );
}

TEST( HfrPlayFloor, AConformedPlayOfAnHfrClipStillAdvancesTenSecondsOfSourceFrames )
{
    // The engine paced at a 24 fps conform: the requirement is still ceil(10 x NATIVE 59.94) = 600 source frames, and
    // the pace must reach them inside the safety budget (599 / 24 = 25 s <= 10 / 0.5 + 15 = 35 s).
    const PlayableWindowVerdict v = evaluatePlayableWindow( 0, 1, 720, 720, 59.94, 10.0, playback_frame_range::kFloorFromNativeFps,
                                                            true, 24.0 );
    ASSERT_TRUE( v.ok );
    ASSERT_EQ( 600, v.requiredFrames );
    ASSERT_TRUE( playback_frame_range::evaluatePlayStop( 599, v.requiredFrames, true, 20000, 35000 ) == playback_frame_range::PlayStopState::Continue );
    ASSERT_TRUE( playback_frame_range::evaluatePlayStop( 600, v.requiredFrames, true, 25000, 35000 ) == playback_frame_range::PlayStopState::Reached );
}

TEST( HfrPlayFloor, AConformedPlayCannotStretchAShortHfrClipIntoALongerWindow )
{
    // HFR-NATIVE-60FPS-FULLRES-1 (HUB RULING 2026-10-30T22:17:51Z): 971 frames at 59.94 are 16.2 s of SOURCE. A 24 fps
    // conform plays them for 40.5 s, but a 25 s window still needs ceil(25 x 59.94) = 1499 source frames: refused.
    const PlayableWindowVerdict shortClip = evaluatePlayableWindow( 0, 1, 971, 971, 59.94, 25.0,
                                                                    playback_frame_range::kFloorFromNativeFps, true, 24.0 );
    ASSERT_FALSE( shortClip.ok );
    ASSERT_EQ( std::string( "CLIP_TOO_SHORT" ), std::string( shortClip.reason ) );
    ASSERT_EQ( 1499, shortClip.requiredFrames );
    // The 27.8 s clip (1667 frames) is admitted at the 24 fps pace: 1498 / 24 = 62.4 s <= 25 / 0.5 + 15 = 65 s.
    const PlayableWindowVerdict longClip = evaluatePlayableWindow( 0, 1, 1667, 1667, 59.94, 25.0,
                                                                   playback_frame_range::kFloorFromNativeFps, true, 24.0 );
    ASSERT_TRUE( longClip.ok );
    ASSERT_EQ( 1499, longClip.requiredFrames );
}

TEST( HfrPlayFloor, AConformTooSlowForTheSourceWindowIsRefusedBeforePlay )
{
    // The ruling's recorded side effect, fail closed: a 120 fps clip conformed to 24 needs 1200 source frames for its
    // 10 s floor, 1199 / 24 = 50 s of Play, over the 10 / 0.5 + 15 = 35 s budget: PLAY_PACE_TOO_SLOW before Play.
    const PlayableWindowVerdict v = evaluatePlayableWindow( 0, 1, 3000, 3000, 120.0, 10.0,
                                                            playback_frame_range::kFloorFromNativeFps, true, 24.0 );
    ASSERT_FALSE( v.ok );
    ASSERT_EQ( std::string( "PLAY_PACE_TOO_SLOW" ), std::string( v.reason ) );
    ASSERT_EQ( 1200, v.requiredFrames );
}

TEST( HfrPlayFloor, AnHfrClipLoopedToReachTenSecondsIsRefusedAndNeverCountsAsPlayed )
{
    // A 5 s HFR clip cannot be looped to 10 s: refused before Play ...
    const PlayableWindowVerdict g = evaluatePlayableWindow( 0, 1, 300, 300, 59.94, 10.0 );
    ASSERT_FALSE( g.ok );
    ASSERT_EQ( std::string( "CLIP_TOO_SHORT" ), std::string( g.reason ) );
    // ... and an engine that wrapped it anyway never counts a wrapped frame: the 600-frame requirement is never
    // Reached and the wrap recorder marks the run looped (the receipt oracle turns that into INVALID_LOOPED).
    playback_frame_range::SourceFrameAdvanceCounter counter;
    playback_frame_range::PlaybackWrapRecorder recorder;
    counter.begin( 0 );
    for( int lap = 0; lap < 3; ++lap )
    {
        for( int frame = 0; frame < 299; ++frame ) counter.noteEngineTick( frame, frame + 1, false );
        counter.noteEngineTick( 299, 0, true );
        recorder.noteEngineWrap();
    }
    ASSERT_EQ( 300, counter.consumed() );
    ASSERT_TRUE( playback_frame_range::evaluatePlayStop( counter.consumed(), 600, true, 1000, 60000 ) != playback_frame_range::PlayStopState::Reached );
    ASSERT_TRUE( recorder.wrapped() );
}

// ENFORCE-3: the ENFORCE-2 wall-clock hold (playHoldReachedFloor: "20000 ms elapsed") is GONE -- it is exactly
// the predicate that called ~10 s of footage a pass under an fps override. An exercise mode that ends its own
// Play now waits on evaluatePlayStop (see the SourceFrame* tests below); nothing on a wall clock alone is a pass.
TEST( PlayableWindow, NoWallClockPredicateRemainsThatCanCallAPlayLongEnough )
{
    using playback_frame_range::PlayStopState;
    using playback_frame_range::evaluatePlayStop;
    for( const int64_t elapsed : { 0, 5000, 12000, 19999, 20000, 24000, 600000 } )
    {
        ASSERT_FALSE( evaluatePlayStop( 0, 480, true, elapsed, 600001 ) == PlayStopState::Reached );
        ASSERT_FALSE( evaluatePlayStop( 239, 480, true, elapsed, 600001 ) == PlayStopState::Reached );
    }
}

// ---------------------------------------------------------------------------------------------------------
// PLAYBACK-CLIP-LENGTH-ENFORCE-3 (owner rule 2026-10-01): "20 s of real footage" is a SOURCE-FRAME quantity.
// Required = ceil(20 x NATIVE fps) distinct source frames consumed from the effective start, within the
// effective range. The engine counts them (SourceFrameAdvanceCounter), the gate admits only a window that
// holds them at the engine's REAL pace, and every automation stop waits for them -- a wall clock is only the
// safety net that ends in a typed failure.
//
// The simulation below drives the engine's OWN per-tick step (advanceDropFrameTick, the exact function
// MainWindow::playbackHandling calls) with an engine pace that differs from the clip's native fps, which is
// sol r2's repro: fpsOverride=12 on a 24 fps, 720-frame clip.
// ---------------------------------------------------------------------------------------------------------
namespace
{
using playback_frame_range::PlayStopState;
using playback_frame_range::SourceFrameAdvanceCounter;
using playback_frame_range::advanceDropFrameTick;
using playback_frame_range::evaluatePlayStop;
using playback_frame_range::playSafetyMs;
using playback_frame_range::requiredSourceFrames;

struct EngineRun
{
    PlayStopState state = PlayStopState::Continue;
    int64_t elapsedMs = 0;
    int64_t consumed = 0;
    double position = 0.0;
    bool wrapped = false;
};

// One engine, ticking every tickMs of wall time at paceFps (the engine's getFramerate()), from startFrame over
// cut range [cutIn, cutOut], stopping per evaluatePlayStop -- or, when legacyHoldLimit > 0, the pre-ENFORCE-3
// rule (stop when that many ms have elapsed, whatever was consumed).
EngineRun runEngine( int startFrame, int cutIn, int cutOut, double paceFps, int64_t required,
                     int64_t safetyMs, int64_t legacyHoldLimit = 0, bool loopEnabled = false,
                     playback_frame_range::PlayPaceMode mode = playback_frame_range::PlayPaceMode::Gated )
{
    EngineRun run;
    SourceFrameAdvanceCounter counter;
    counter.begin( startFrame );
    double position = startFrame;
    const int tickMs = 10;
    for( int64_t elapsed = 0; elapsed <= 900000; elapsed += tickMs )   // past the 765 s CPU ceiling
    {
        const bool playing = position < cutOut - 1 || loopEnabled;
        if( legacyHoldLimit > 0 )
        {
            if( elapsed >= legacyHoldLimit ) { run.state = PlayStopState::Reached; run.elapsedMs = elapsed; break; }
        }
        else
        {
            run.state = evaluatePlayStop( counter.consumed(), required, playing, elapsed, safetyMs, mode );
            if( run.state != PlayStopState::Continue ) { run.elapsedMs = elapsed; break; }
        }
        const playback_frame_range::DropFrameTickResult tick =
            advanceDropFrameTick( position, paceFps * tickMs / 1000.0, cutIn, cutOut, loopEnabled );
        counter.noteEngineTick( position, tick.position, tick.wrapped );
        if( tick.wrapped ) run.wrapped = true;
        position = tick.position;
    }
    run.consumed = counter.consumed();
    run.position = position;
    return run;
}
}

TEST( SourceFrameRequirement, TwentySecondsOfFootageIsCeilTwentyTimesTheNativeFps )
{
    ASSERT_EQ( 480, requiredSourceFrames( 24.0, 20.0 ) );
    ASSERT_EQ( 480, requiredSourceFrames( 24000.0 / 1001.0, 20.0 ) );   // 479.52 -> 480
    ASSERT_EQ( 500, requiredSourceFrames( 25.0, 20.0 ) );
    ASSERT_EQ( 600, requiredSourceFrames( 30.0, 20.0 ) );
    ASSERT_EQ( 576, requiredSourceFrames( 24.0, 24.0 ) );
    ASSERT_EQ( 0, requiredSourceFrames( 0.0, 20.0 ) );     // unknown fps -> 0, which can never be "reached"
    ASSERT_EQ( 0, requiredSourceFrames( 24.0, 0.0 ) );
}

TEST( SourceFrameCounter, CountsDistinctForwardFramesIncludingTheStartFrame )
{
    SourceFrameAdvanceCounter counter;
    ASSERT_EQ( 0, counter.consumed() );                       // not armed: nothing consumed
    counter.noteEngineTick( 0.0, 1.0, false );
    ASSERT_EQ( 0, counter.consumed() );                       // a tick before Play started counts for nothing
    counter.begin( 10 );
    ASSERT_EQ( 1, counter.consumed() );                       // the start frame is on screen
    counter.noteEngineTick( 10.0, 11.0, false );
    counter.noteEngineTick( 11.0, 12.0, false );
    ASSERT_EQ( 3, counter.consumed() );
    counter.noteEngineTick( 12.0, 12.4, false );              // same frame again (sub-frame advance)
    ASSERT_EQ( 3, counter.consumed() );
    counter.noteEngineTick( 12.4, 15.2, false );              // dropped frames: the timeline covered 13, 14, 15
    ASSERT_EQ( 6, counter.consumed() );
}

TEST( SourceFrameCounter, AWrapOrABackwardStepNeverAddsAndNeverCountsFramesTwice )
{
    SourceFrameAdvanceCounter counter;
    counter.begin( 0 );
    for( int f = 0; f < 700; ++f ) counter.noteEngineTick( f, f + 1.0, false );
    ASSERT_EQ( 701, counter.consumed() );
    counter.noteEngineTick( 700.0, 3.0, true );               // the engine wrapped back to the start of the range
    ASSERT_EQ( 701, counter.consumed() );
    for( int f = 3; f < 650; ++f ) counter.noteEngineTick( f, f + 1.0, false );   // the same footage again
    ASSERT_EQ( 701, counter.consumed() );                      // replayed frames are not "20 s of footage"
    ASSERT_TRUE( counter.wrapOrBackwardTicks > 0 );
}

TEST( SourceFrameCounter, ASeekThatIsNotAnEngineTickIsNeverCountedAsFootage )
{
    SourceFrameAdvanceCounter counter;
    counter.begin( 0 );
    counter.noteEngineTick( 0.0, 1.0, false );
    ASSERT_EQ( 2, counter.consumed() );
    // Something (a seek, a snap at Play start) moved the playhead to 400; the next engine tick starts from there.
    counter.noteEngineTick( 400.0, 401.0, false );
    ASSERT_EQ( 1, counter.externalJumpRebases );
    // r2 (sol H1): the frames the engine really advanced BEFORE the seek stay counted (0, 1 and now 401); the jump
    // itself (frames 2..399, never played) is not. consumed() never goes down.
    ASSERT_EQ( 3, counter.consumed() );
    ASSERT_EQ( 0, counter.startFrame );                        // the Play still started at frame 0
    // A jump BACK is not a rebase: those frames were already counted or never will be.
    counter.noteEngineTick( 100.0, 101.0, false );
    ASSERT_EQ( 1, counter.externalJumpRebases );
    ASSERT_EQ( 3, counter.consumed() );
}

TEST( SourceFrameCounter, SolH1ConsumedNeverDecreasesAcrossForwardSeeksAndNeverCountsTheJump )
{
    SourceFrameAdvanceCounter counter;
    counter.begin( 0 );
    int64_t last = counter.consumed();
    for( int f = 0; f < 100; ++f )
    {
        counter.noteEngineTick( f, f + 1.0, false );
        ASSERT_TRUE( counter.consumed() >= last );
        last = counter.consumed();
    }
    ASSERT_EQ( 101, counter.consumed() );
    // Three forward seeks, each followed by engine ticks: the count only ever grows, by the ticks alone.
    const int seeks[] = { 300, 500, 700 };
    for( const int base : seeks )
    {
        for( int f = base; f < base + 10; ++f )
        {
            counter.noteEngineTick( f, f + 1.0, false );
            ASSERT_TRUE( counter.consumed() >= last );
            last = counter.consumed();
        }
    }
    ASSERT_EQ( 3, counter.externalJumpRebases );
    ASSERT_EQ( 131, counter.consumed() );                      // 101 + 3 x 10 ticks; 600 frames of jumps are not footage
    ASSERT_TRUE( counter.consumed() < 701 );
}

TEST( SourceFrameCounter, ASecondBeginDoesNotRestartTheCount )
{
    SourceFrameAdvanceCounter counter;
    counter.begin( 0 );
    counter.noteEngineTick( 0.0, 1.0, false );
    counter.begin( 500 );                                      // a second Play start in the same process
    ASSERT_EQ( 2, counter.consumed() );
    ASSERT_EQ( 1, counter.beginsIgnored );
}

TEST( PlayStopDecision, ReachedEndedEarlySafetyTimeoutAndContinueAreTyped )
{
    ASSERT_TRUE( evaluatePlayStop( 480, 480, true, 100, 35000 ) == PlayStopState::Reached );
    ASSERT_TRUE( evaluatePlayStop( 479, 480, true, 100, 35000 ) == PlayStopState::Continue );
    ASSERT_TRUE( evaluatePlayStop( 200, 480, false, 100, 35000 ) == PlayStopState::EndedEarly );
    ASSERT_TRUE( evaluatePlayStop( 200, 480, true, 35000, 35000 ) == PlayStopState::SafetyTimeout );
    // Reaching the requirement on the very frame the engine stops (range end) is still Reached.
    ASSERT_TRUE( evaluatePlayStop( 480, 480, false, 100, 35000 ) == PlayStopState::Reached );
    // An unknown requirement can never be reached: fail closed.
    ASSERT_FALSE( evaluatePlayStop( 99999, 0, true, 100, 35000 ) == PlayStopState::Reached );
    // A wall clock alone never stops a Play as a success.
    ASSERT_FALSE( evaluatePlayStop( 0, 480, true, 20000, 35000 ) == PlayStopState::Reached );
    ASSERT_FALSE( evaluatePlayStop( 0, 480, true, 600000, 35000 ) == PlayStopState::Reached );
    ASSERT_EQ( std::string( "" ), std::string( playback_frame_range::playStopFailureReason( PlayStopState::Reached ) ) );
    ASSERT_EQ( std::string( "SOURCE_FRAMES_SHORT" ),
               std::string( playback_frame_range::playStopFailureReason( PlayStopState::EndedEarly ) ) );
    ASSERT_EQ( std::string( "PLAY_SAFETY_TIMEOUT" ),
               std::string( playback_frame_range::playStopFailureReason( PlayStopState::SafetyTimeout ) ) );
}

TEST( PlayStopDecision, TheSafetyNetScalesWithTheMinimumSustainedPaceNotAFixedMargin )
{
    // r2 (fable H1): requested / 0.5 + 15 s -- a venue holding half the native pace can still finish.
    ASSERT_EQ( 55000, playSafetyMs( 20.0 ) );
    ASSERT_EQ( 63000, playSafetyMs( 24.0 ) );
    ASSERT_EQ( 95000, playSafetyMs( 40.0 ) );
    ASSERT_TRUE( playSafetyMs( 20.0 ) > playback_frame_range::minPlayWindowMs( 23.976 ) );
    ASSERT_TRUE( playSafetyMs( 20.0 ) >= static_cast<int64_t>( 20000 / playback_frame_range::kMinSustainedPaceFraction ) );
}

TEST( PlayStopDecision, ARunTooSlowToFinishInsideTheBudgetEndsEarlyWithTheTypedPaceToken )
{
    const int64_t budget = playSafetyMs( 20.0 );
    // 50 frames in 9 s -> 480 frames would need ~88 s: doomed, so it ends NOW as PLAY_PACE_TOO_SLOW (not at 55 s).
    ASSERT_TRUE( evaluatePlayStop( 50, 480, true, 9000, budget ) == PlayStopState::PaceTooSlow );
    ASSERT_EQ( std::string( "PLAY_PACE_TOO_SLOW" ),
               std::string( playback_frame_range::playStopFailureReason( PlayStopState::PaceTooSlow ) ) );
    // 150 frames in 9 s projects to ~29 s: fine, keep going.
    ASSERT_TRUE( evaluatePlayStop( 150, 480, true, 9000, budget ) == PlayStopState::Continue );
    // Not trusted before the probe window, nor on a single frame (a slow first frame is not a pace).
    ASSERT_TRUE( evaluatePlayStop( 2, 480, true, playback_frame_range::kPaceProbeMs - 1, budget ) == PlayStopState::Continue );
    ASSERT_TRUE( evaluatePlayStop( 1, 480, true, 20000, budget ) == PlayStopState::Continue );
    // The hard timeout still wins when both would apply, and Reached still beats everything.
    ASSERT_TRUE( evaluatePlayStop( 50, 480, true, budget, budget ) == PlayStopState::SafetyTimeout );
    ASSERT_TRUE( evaluatePlayStop( 480, 480, true, 9000, budget ) == PlayStopState::Reached );
    // A run exactly at half pace finishes inside the budget and is never called too slow on the way.
    const EngineRun half = runEngine( 0, 1, 720, 12.0, 480, budget );
    ASSERT_TRUE( half.state == PlayStopState::Reached );
    ASSERT_TRUE( half.consumed >= 480 );
    // A run at a quarter of the pace is stopped early with the pace token, well before the safety timeout.
    const EngineRun slow = runEngine( 0, 1, 720, 6.0, 480, budget );
    ASSERT_TRUE( slow.state == PlayStopState::PaceTooSlow );
    ASSERT_TRUE( slow.elapsedMs < budget );
    ASSERT_TRUE( slow.consumed < 480 );
}

// ---------------------------------------------------------------------------------------------------------
// HFR-NATIVE-60FPS-FULLRES-1-MERGE-MASTER r11 (ADV-A1b; catalogue C-PACE-RECOVERY-01, M-04): a recovered startup wait
// or stall must not be projected onto every remaining frame. The repro (sol 6551929282, fable 6552056715, r10
// adversary A1): a 1667-frame 59.94 fps clip, default 24 fps conform, requestedSeconds 25, gated, Loop off. Admission
// accepts 1499 source frames (1498 steps / 24 = 62.4 s) inside 65 s. With the first present ~1 s after the trigger and
// 24 fps after, 8 s in it has consumed ~170, and master projected 8000 x 1498 / 169 = 70.9 s -> PLAY_PACE_TOO_SLOW
// (GUI smoke exit 14), although the run finishes at ~63.4 s.
// ---------------------------------------------------------------------------------------------------------
namespace
{
using playback_frame_range::PlayPaceHistory;

struct Stall
{
    int64_t atMs;
    int64_t forMs;
};

// The engine is held (no advance) until firstPresentMs and inside every stall, and otherwise advances at paceFps. The
// stop decision is polled every pollEvery ms with the Play's pace history, exactly as MainWindow::programmaticPlayState
// does. From stopAdvancingAt on (default: never) the engine is held while Play stays on.
EngineRun runStalledEngine( int64_t firstPresentMs, double paceFps, int64_t required, int64_t safetyMs,
                            int64_t pollEvery = 10, std::vector<Stall> stalls = std::vector<Stall>(),
                            int cutOut = 1667,
                            int64_t stopAdvancingAt = std::numeric_limits<int64_t>::max() )
{
    EngineRun run;
    SourceFrameAdvanceCounter counter;
    counter.begin( 0 );
    PlayPaceHistory history;
    double position = 0.0;
    const int64_t tickMs = 1;
    for( int64_t now = 0; now <= 900000; now += tickMs )
    {
        if( now % pollEvery == 0 )
        {
            const bool playing = position < cutOut - 1;
            history.note( counter.consumed(), now );
            run.state = evaluatePlayStop( counter.consumed(), required, playing, now, safetyMs,
                                          playback_frame_range::PlayPaceMode::Gated, history );
            if( run.state != PlayStopState::Continue ) { run.elapsedMs = now; break; }
        }
        bool held = now < firstPresentMs || now >= stopAdvancingAt;
        for( const Stall &s : stalls ) held = held || ( now >= s.atMs && now < s.atMs + s.forMs );
        if( held ) continue;
        const playback_frame_range::DropFrameTickResult tick =
            advanceDropFrameTick( position, paceFps * tickMs / 1000.0, 1, cutOut, false );
        counter.noteEngineTick( position, tick.position, tick.wrapped );
        if( tick.wrapped ) run.wrapped = true;
        position = tick.position;
    }
    run.consumed = counter.consumed();
    run.position = position;
    return run;
}

PlayPaceHistory historyOf( int64_t firstPresentMs, double paceFps, int64_t untilMs, int64_t pollMs = 10 )
{
    PlayPaceHistory history;
    for( int64_t t = 0; t <= untilMs; t += pollMs )
    {
        const int64_t steps = t < firstPresentMs ? 0 : static_cast<int64_t>( ( t - firstPresentMs ) * paceFps / 1000.0 );
        history.note( 1 + steps, t );
    }
    return history;
}
}

TEST( PlayPaceRecovery, AdvA1bTheExactReproProjectsPastTheBudgetOnlyUnderTheOldAverage )
{
    const int64_t budget = playSafetyMs( 25.0 );
    ASSERT_EQ( 65000, budget );
    const PlayableWindowVerdict v = evaluatePlayableWindow( 0, 1, 1667, 1667, 59.94, 25.0, playback_frame_range::kFloorFromNativeFps, true, 24.0 );
    ASSERT_TRUE( v.ok );
    ASSERT_EQ( 1499, v.requiredFrames );
    // master's average since the trigger: 8000 x 1498 / 169 = 70911 ms > 65000 (this is what refused the run)
    ASSERT_TRUE( playback_frame_range::playPaceProjectsPastBudget( 170, 1499, 8000, budget ) );
    ASSERT_TRUE( evaluatePlayStop( 170, 1499, true, 8000, budget ) == PlayStopState::PaceTooSlow );
    // with the Play's history (first present at ~1 s, 24 fps since): 8000 + 1329 steps / 24 fps = 63.4 s -> keep going
    const PlayPaceHistory h = historyOf( 1000, 24.0, 8000 );
    ASSERT_TRUE( h.haveFirstStep );
    ASSERT_FALSE( playback_frame_range::playPaceProjectsPastBudget( 170, 1499, 8000, budget, h ) );
    ASSERT_TRUE( evaluatePlayStop( 170, 1499, true, 8000, budget, playback_frame_range::PlayPaceMode::Gated, h )
                 == PlayStopState::Continue );
}

TEST( PlayPaceRecovery, AdvA1bAFirstPresentAtSixHundredOrOneThousandMsThen24FpsContinuesAndReachesTheEnd )
{
    const int64_t budget = playSafetyMs( 25.0 );
    for( const int64_t firstPresent : { int64_t( 600 ), int64_t( 1000 ) } )
    {
        for( const int64_t poll : { int64_t( 10 ), int64_t( 50 ) } )   // the smoke/settle loops poll at 10 ms, autoplay at 50
        {
            const EngineRun run = runStalledEngine( firstPresent, 24.0, 1499, budget, poll );
            ASSERT_TRUE( run.state == PlayStopState::Reached );
            ASSERT_TRUE( run.consumed >= 1499 );
            ASSERT_TRUE( run.elapsedMs < budget );
            // 1498 steps at 24 fps after the first present: 62.4 s + the wait, paid once
            ASSERT_TRUE( run.elapsedMs >= firstPresent + 62400 && run.elapsedMs <= firstPresent + 62500 + poll );
            ASSERT_FALSE( run.wrapped );
        }
    }
}

TEST( PlayPaceRecovery, AdvA1bTheVenueFirstPresentRangeOfCudaReceiptsIsNotRefused )
{
    // fable 6552056715: CUDA first presents of 384-1691 ms. 1691 + 62417 = 64.1 s, still inside 65 s.
    const int64_t budget = playSafetyMs( 25.0 );
    for( const int64_t firstPresent : { int64_t( 361 ), int64_t( 384 ), int64_t( 1691 ) } )
    {
        const EngineRun run = runStalledEngine( firstPresent, 24.0, 1499, budget );
        ASSERT_TRUE( run.state == PlayStopState::Reached );
    }
}

TEST( PlayPaceRecovery, AdvA1bAMidRunTransientStallThatRecoversIsNotRefused )
{
    // One second held at 4 s (straddling the 8 s probe's view) and another at 20 s: 62.4 s + 2 s = 64.4 s < 65 s.
    const int64_t budget = playSafetyMs( 25.0 );
    std::vector<Stall> stalls;
    stalls.push_back( Stall{ 4000, 1000 } );
    stalls.push_back( Stall{ 20000, 1000 } );
    const EngineRun run = runStalledEngine( 0, 24.0, 1499, budget, 10, stalls );
    ASSERT_TRUE( run.state == PlayStopState::Reached );
    ASSERT_TRUE( run.elapsedMs < budget );
    // A stall right at the probe (7-8 s) too, after 7 s of 24 fps.
    std::vector<Stall> atProbe;
    atProbe.push_back( Stall{ 7000, 1500 } );
    ASSERT_TRUE( runStalledEngine( 0, 24.0, 1499, budget, 10, atProbe ).state == PlayStopState::Reached );
}

TEST( PlayPaceRecovery, R11AdversaryA1AStallTheCountSatThroughIsNotChargedToTheStretchAfterIt )
{
    // r11 adversary A1 (aac1645f), its exact input: polled every 10 ms, consumed(t) = 1 + floor(24 x
    // max(0, t - 1000 - min(1000, max(0, t - 3000))) / 1000) -- first present at 1 s, held 3..4 s, 24 fps otherwise.
    // At (8000, 145) the 4..8 s stretch is 24 fps and the run finishes at 64.4 s; aac1645f anchored the window at the
    // count's FIRST sighting (3000, 49), measured 19.2 fps and refused PaceTooSlow (73.8 s).
    const int64_t budget = playSafetyMs( 25.0 );
    PlayPaceHistory h;
    int64_t consumed = 0;
    for( int64_t t = 0; t <= 8000; t += 10 )
    {
        const int64_t held = std::min<int64_t>( 1000, std::max<int64_t>( 0, t - 3000 ) );
        consumed = 1 + ( 24 * std::max<int64_t>( 0, t - 1000 - held ) ) / 1000;
        h.note( consumed, t );
        ASSERT_TRUE( evaluatePlayStop( consumed, 1499, true, t, budget, playback_frame_range::PlayPaceMode::Gated, h )
                     == PlayStopState::Continue );
    }
    ASSERT_EQ( int64_t( 145 ), consumed );
    ASSERT_TRUE( h.bestPace( consumed, 8000 ) * 1000.0 >= 24.0 );
    std::vector<Stall> stall;
    stall.push_back( Stall{ 3000, 1000 } );
    const EngineRun run = runStalledEngine( 1000, 24.0, 1499, budget, 10, stall );
    ASSERT_TRUE( run.state == PlayStopState::Reached );
    ASSERT_TRUE( run.elapsedMs < budget );
    // the same at the autoplay's 50 ms poll, and with the stall ending as late as 5 s
    ASSERT_TRUE( runStalledEngine( 1000, 24.0, 1499, budget, 50, stall ).state == PlayStopState::Reached );
    std::vector<Stall> late;
    late.push_back( Stall{ 4000, 1000 } );
    ASSERT_TRUE( runStalledEngine( 500, 24.0, 1499, budget, 10, late ).state == PlayStopState::Reached );
}

TEST( PlayPaceRecovery, AdvA1bAPaceThatTrulyCannotFinishIsStillRefusedWithTheTypedToken )
{
    // 20 fps sustained on the same window: 1498 / 20 = 74.9 s > 65 s. Refused at the probe, with or without a wait.
    const int64_t budget = playSafetyMs( 25.0 );
    for( const int64_t firstPresent : { int64_t( 0 ), int64_t( 1000 ) } )
    {
        for( const int64_t poll : { int64_t( 10 ), int64_t( 50 ) } )
        {
            const EngineRun run = runStalledEngine( firstPresent, 20.0, 1499, budget, poll );
            ASSERT_TRUE( run.state == PlayStopState::PaceTooSlow );
            ASSERT_TRUE( run.elapsedMs >= playback_frame_range::kPaceProbeMs && run.elapsedMs < 9000 );
            ASSERT_TRUE( run.consumed < 1499 );
            ASSERT_EQ( std::string( "PLAY_PACE_TOO_SLOW" ),
                       std::string( playback_frame_range::playStopFailureReason( run.state ) ) );
        }
    }
    // 22 fps (68.1 s) is refused too; 23.5 fps (63.7 s) is not.
    ASSERT_TRUE( runStalledEngine( 0, 22.0, 1499, budget ).state == PlayStopState::PaceTooSlow );
    ASSERT_TRUE( runStalledEngine( 0, 23.5, 1499, budget ).state == PlayStopState::Reached );
    // A wait too long to repay: first present at 4 s then 24 fps needs 66.4 s -> refused, never a timeout first.
    const EngineRun late = runStalledEngine( 4000, 24.0, 1499, budget );
    ASSERT_TRUE( late.state == PlayStopState::PaceTooSlow );
    ASSERT_TRUE( late.elapsedMs < budget );
}

TEST( PlayPaceRecovery, AdvA1bAnEngineThatStopsAdvancingNeverPassesAndEndsTyped )
{
    // 24 fps for 5 s, then held while Play stays on: refused (or, at worst, the typed timeout), never Reached, never a hang.
    const int64_t budget = playSafetyMs( 25.0 );
    const EngineRun run = runStalledEngine( 0, 24.0, 1499, budget, 10, std::vector<Stall>(), 1667, 5000 );
    ASSERT_TRUE( run.state == PlayStopState::PaceTooSlow || run.state == PlayStopState::SafetyTimeout );
    ASSERT_TRUE( run.elapsedMs <= budget );
    ASSERT_TRUE( run.consumed < 1499 );
}

TEST( PlayPaceRecovery, NativeRunsAreUnchangedFromMaster )
{
    // Native 59.94 fps (no conform), same window: 1498 / 59.94 = 25 s, tolerated a ~4.9 s startup wait on master.
    const int64_t budget = playSafetyMs( 25.0 );
    const PlayableWindowVerdict v = evaluatePlayableWindow( 0, 1, 1667, 1667, 59.94, 25.0 );
    ASSERT_TRUE( v.ok );
    ASSERT_EQ( 1499, v.requiredFrames );
    ASSERT_TRUE( runStalledEngine( 0, 59.94, 1499, budget ).state == PlayStopState::Reached );
    ASSERT_TRUE( runStalledEngine( 4900, 59.94, 1499, budget ).state == PlayStopState::Reached );
    // the existing native tables, through the history-taking path with a real history
    ASSERT_TRUE( runEngine( 0, 1, 720, 12.0, 480, playSafetyMs( 20.0 ) ).state == PlayStopState::Reached );
    ASSERT_TRUE( runEngine( 0, 1, 720, 6.0, 480, playSafetyMs( 20.0 ) ).state == PlayStopState::PaceTooSlow );
    ASSERT_TRUE( runStalledEngine( 0, 6.0, 480, playSafetyMs( 20.0 ), 10, std::vector<Stall>(), 720 ).state
                 == PlayStopState::PaceTooSlow );
    ASSERT_TRUE( runStalledEngine( 0, 4.0, 600, budget, 10, std::vector<Stall>(), 720 ).state == PlayStopState::PaceTooSlow );
    // a steady run from frame 0: the history agrees with master's average, so the verdict is master's
    for( const double fps : { 4.0, 6.0, 12.0, 24.0, 59.94 } )
    {
        const PlayPaceHistory h = historyOf( 0, fps, 9000 );
        const int64_t consumed = 1 + static_cast<int64_t>( 9000 * fps / 1000.0 );
        ASSERT_EQ( playback_frame_range::playPaceProjectsPastBudget( consumed, 1499, 9000, budget ),
                   playback_frame_range::playPaceProjectsPastBudget( consumed, 1499, 9000, budget, h ) );
    }
}

TEST( PlayPaceRecovery, TheProjectionIsNeverStricterThanMastersAndWithoutHistoryIsMasters )
{
    const int64_t budget = playSafetyMs( 25.0 );
    for( const int64_t firstPresent : { int64_t( 0 ), int64_t( 500 ), int64_t( 3000 ) } )
    {
        for( const double fps : { 10.0, 20.0, 24.0, 30.0 } )
        {
            const PlayPaceHistory h = historyOf( firstPresent, fps, 30000 );
            for( int64_t consumed = 2; consumed < 1499; consumed += 37 )
            {
                for( int64_t elapsed = 8000; elapsed < budget; elapsed += 1700 )
                {
                    const bool master = playback_frame_range::playPaceProjectsPastBudget( consumed, 1499, elapsed, budget );
                    if( !master ) ASSERT_FALSE( playback_frame_range::playPaceProjectsPastBudget( consumed, 1499, elapsed, budget, h ) );
                    // the empty history is master's formula: elapsed x stepsNeeded / stepsDone
                    const double projected = static_cast<double>( elapsed ) * 1498.0 / static_cast<double>( consumed - 1 );
                    if( std::abs( projected - static_cast<double>( budget ) ) > 1e-3 )
                        ASSERT_EQ( projected > static_cast<double>( budget ), master );
                }
            }
        }
    }
}

TEST( PlayPaceRecovery, TheHistoryStartsOverForANewPlayOrAnotherClock )
{
    PlayPaceHistory h = historyOf( 0, 24.0, 9000 );
    ASSERT_TRUE( h.haveFirstStep );
    ASSERT_TRUE( h.bestPace( 217, 9000 ) > 0.02 );
    h.note( 1, 9010 );   // the counter was re-armed (consumed went back)
    ASSERT_FALSE( h.haveFirstStep );
    ASSERT_EQ( 0.0, h.bestWindowPace );
    h = historyOf( 0, 24.0, 9000 );
    h.note( 300, 50 );   // a clock that went back
    ASSERT_TRUE( h.haveFirstStep );
    ASSERT_EQ( int64_t( 50 ), h.firstStep.elapsedMs );
    ASSERT_EQ( 0.0, h.bestWindowPace );
    // nothing measured: no pace, so the probe falls back to master's average
    const PlayPaceHistory empty;
    ASSERT_EQ( 0.0, empty.bestPace( 170, 8000 ) );
    // the window is kept bounded: a 60 s steady run holds about one window of change points, not the whole run
    const PlayPaceHistory longRun = historyOf( 0, 59.94, 60000 );
    ASSERT_TRUE( longRun.window.size() <= static_cast<size_t>( playback_frame_range::kPaceRecentWindowMs * 59.94 / 1000.0 ) + 8 );
}

// ---------------------------------------------------------------------------------------------------------
// r12 (ADV-A1b residual; Dot 6553009018, follow-up 6553147568, on e565602e): SEVERAL recoverable stalls before the 8 s
// probe, so every >= 3 s stretch contains stall time and every r11 estimate stays below the pace the engine plays at.
// Dot's exact input: required 1499, safety 65000, 24 fps, polled every 10 ms, first present at 1 s, held 3.0-3.5 s and
// 5.5-6.0 s: c(t) = 1 + floor(24 x max(0, t - 1000 - min(500, max(0, t - 3000)) - min(500, max(0, t - 5500))) / 1000).
// At 8 s it has consumed 145; continuing at 24 fps it reaches 1499 at 64416.7 ms, inside 65 s.
// ---------------------------------------------------------------------------------------------------------
namespace
{
// The count Dot's formula gives for a first present, a play rate and any number of stalls (each held [atMs, atMs+forMs)).
int64_t stalledCount( int64_t t, int64_t firstPresentMs, int64_t fpsInt, const std::vector<Stall> &stalls )
{
    int64_t played = t - firstPresentMs;
    for( const Stall &s : stalls ) played -= std::min<int64_t>( s.forMs, std::max<int64_t>( 0, t - s.atMs ) );
    return 1 + ( fpsInt * std::max<int64_t>( 0, played ) ) / 1000;
}

struct PolledRun
{
    PlayStopState state = PlayStopState::Continue;
    int64_t elapsedMs = 0;
    int64_t consumed = 0;
    int64_t consumedAt8s = 0;
};

// Polls the stop decision every pollMs exactly as MainWindow::programmaticPlayState does (note, then decide).
PolledRun pollStalledCount( int64_t firstPresentMs, int64_t fpsInt, const std::vector<Stall> &stalls,
                            int64_t required, int64_t safetyMs, int64_t pollMs = 10 )
{
    PolledRun run;
    PlayPaceHistory h;
    for( int64_t t = 0; t <= 900000; t += pollMs )
    {
        run.consumed = stalledCount( t, firstPresentMs, fpsInt, stalls );
        if( t == 8000 ) run.consumedAt8s = run.consumed;
        h.note( run.consumed, t );
        run.state = evaluatePlayStop( run.consumed, required, true, t, safetyMs, playback_frame_range::PlayPaceMode::Gated, h );
        if( run.state != PlayStopState::Continue ) { run.elapsedMs = t; break; }
    }
    return run;
}

std::vector<Stall> stallsOf( std::initializer_list<Stall> list ) { return std::vector<Stall>( list ); }
}

TEST( PlayPaceRecovery, R12DotTwoRecoverableStallsBeforeTheProbeAreNotRefused )
{
    const int64_t budget = playSafetyMs( 25.0 );
    const std::vector<Stall> dot = stallsOf( { Stall{ 3000, 500 }, Stall{ 5500, 500 } } );
    // Dot's arithmetic, re-verified: 145 at 8 s; the uninterrupted stretches are 1-3, 3.5-5.5 and 6-8 s (2 s each).
    ASSERT_EQ( int64_t( 145 ), stalledCount( 8000, 1000, 24, dot ) );
    ASSERT_EQ( int64_t( 1499 ), stalledCount( 64417, 1000, 24, dot ) );
    ASSERT_EQ( int64_t( 1498 ), stalledCount( 64416, 1000, 24, dot ) );
    // every poll up to completion: never refused, never timed out, and Reached at 64.42 s
    const PolledRun run = pollStalledCount( 1000, 24, dot, 1499, budget );
    ASSERT_EQ( int64_t( 145 ), run.consumedAt8s );
    ASSERT_TRUE( run.state == PlayStopState::Reached );
    ASSERT_TRUE( run.elapsedMs >= 64416 && run.elapsedMs <= 64430 );
    // the same through the engine model, at the smoke's 10 ms and the autoplay's 50 ms polls
    for( const int64_t poll : { int64_t( 10 ), int64_t( 50 ) } )
    {
        const EngineRun engine = runStalledEngine( 1000, 24.0, 1499, budget, poll, dot );
        ASSERT_TRUE( engine.state == PlayStopState::Reached );
        ASSERT_TRUE( engine.elapsedMs < budget );
    }
}

TEST( PlayPaceRecovery, R12ThreeStallsStallsOfDifferentLengthsAndAStallStraddlingTheWindowAreNotRefused )
{
    const int64_t budget = playSafetyMs( 25.0 );
    // three stalls (1.3 s in all; stretches of 1.5, 1.5, 1.5 and 1.2 s): finishes at 64.72 s
    // two stalls of 0.3 and 0.9 s (stretches 1.8, 1.7, 2.3 s): finishes at 64.62 s
    // a stall ending 2.9 s before the probe, so the last stretch is just short of the 3 s window, plus an earlier one
    // (stretches 1.0, 2.1, 2.9 s): finishes at 64.42 s
    const std::vector<std::vector<Stall>> cases = {
        stallsOf( { Stall{ 2500, 500 }, Stall{ 4500, 500 }, Stall{ 6500, 300 } } ),
        stallsOf( { Stall{ 2800, 300 }, Stall{ 4800, 900 } } ),
        stallsOf( { Stall{ 2000, 400 }, Stall{ 4500, 600 } } ),
    };
    for( const std::vector<Stall> &stalls : cases )
    {
        int64_t stallMs = 0;
        for( const Stall &s : stalls ) stallMs += s.forMs;
        for( const int64_t poll : { int64_t( 10 ), int64_t( 50 ) } )
        {
            const PolledRun run = pollStalledCount( 1000, 24, stalls, 1499, budget, poll );
            ASSERT_TRUE( run.state == PlayStopState::Reached );
            ASSERT_TRUE( run.elapsedMs < budget );
            ASSERT_TRUE( run.elapsedMs >= 1000 + stallMs + 62416 );
            ASSERT_TRUE( runStalledEngine( 1000, 24.0, 1499, budget, poll, stalls ).state == PlayStopState::Reached );
        }
    }
}

TEST( PlayPaceRecovery, R12AdversaryA1StallsShorterThanAFixedThresholdAreStillSeen )
{
    // r12 adversary A1 (cc9a1944), its exact input: 1 s first present, held [2500,2700), [4500,4700), [6500,6700), 24 fps
    // otherwise, polled every 10 or 50 ms. At 8 s consumed = 154; cc9a1944's fixed 250 ms threshold counted the three
    // ~240 ms holds as playing, measured 22.67 fps and refused PaceTooSlow (67.3 s), although the run finishes at 64.02 s.
    const int64_t budget = playSafetyMs( 25.0 );
    const std::vector<Stall> a1 = stallsOf( { Stall{ 2500, 200 }, Stall{ 4500, 200 }, Stall{ 6500, 200 } } );
    ASSERT_EQ( int64_t( 154 ), stalledCount( 8000, 1000, 24, a1 ) );
    for( const int64_t poll : { int64_t( 10 ), int64_t( 50 ) } )
    {
        const PolledRun run = pollStalledCount( 1000, 24, a1, 1499, budget, poll );
        ASSERT_EQ( int64_t( 154 ), run.consumedAt8s );
        ASSERT_TRUE( run.state == PlayStopState::Reached );
        ASSERT_TRUE( run.elapsedMs >= 64016 && run.elapsedMs < budget );
        ASSERT_TRUE( runStalledEngine( 1000, 24.0, 1499, budget, poll, a1 ).state == PlayStopState::Reached );
    }
    // shorter still: six 100 ms stalls at the 10 ms poll (finishes at 64.02 s)
    const std::vector<Stall> six = stallsOf( { Stall{ 2000, 100 }, Stall{ 3000, 100 }, Stall{ 4000, 100 },
                                               Stall{ 5000, 100 }, Stall{ 6000, 100 }, Stall{ 7000, 100 } } );
    ASSERT_TRUE( pollStalledCount( 1000, 24, six, 1499, budget ).state == PlayStopState::Reached );
}

TEST( PlayPaceRecovery, R12ControlsStillEndTypedPaceTooSlow )
{
    const int64_t budget = playSafetyMs( 25.0 );
    const std::vector<Stall> dot = stallsOf( { Stall{ 3000, 500 }, Stall{ 5500, 500 } } );
    // a genuinely slow engine is refused at the probe, with Dot's stalls or without
    for( const int64_t fps : { int64_t( 20 ), int64_t( 22 ) } )
    {
        for( const std::vector<Stall> &stalls : { std::vector<Stall>(), dot } )
        {
            const PolledRun run = pollStalledCount( 0, fps, stalls, 1499, budget );
            ASSERT_TRUE( run.state == PlayStopState::PaceTooSlow );
            ASSERT_TRUE( run.elapsedMs >= playback_frame_range::kPaceProbeMs && run.elapsedMs < 9000 );
            ASSERT_TRUE( runStalledEngine( 0, static_cast<double>( fps ), 1499, budget, 10, stalls ).state
                         == PlayStopState::PaceTooSlow );
        }
    }
    // a 4 s first present then 24 fps (66.4 s), with an extra stall too: refused at the probe
    ASSERT_TRUE( pollStalledCount( 4000, 24, std::vector<Stall>(), 1499, budget ).elapsedMs < 9000 );
    ASSERT_TRUE( pollStalledCount( 4000, 24, stallsOf( { Stall{ 6000, 300 } } ), 1499, budget ).state == PlayStopState::PaceTooSlow );
    // stall time that keeps growing (0.5, 1, 2, 4, 8, 16 s): the run really cannot finish inside 65 s. It is refused,
    // typed, before the budget -- never Reached, never the timeout.
    const std::vector<Stall> growing = stallsOf( { Stall{ 3000, 500 }, Stall{ 6000, 1000 }, Stall{ 10000, 2000 },
                                                   Stall{ 16000, 4000 }, Stall{ 26000, 8000 }, Stall{ 40000, 16000 } } );
    for( const int64_t poll : { int64_t( 10 ), int64_t( 50 ) } )
    {
        const PolledRun run = pollStalledCount( 500, 24, growing, 1499, budget, poll );
        ASSERT_TRUE( run.state == PlayStopState::PaceTooSlow );
        ASSERT_TRUE( run.elapsedMs < budget );
        ASSERT_TRUE( run.consumed < 1499 );
        // and at the moment it is refused, even 24 fps from here with no further stall could not make 65 s
        ASSERT_TRUE( run.elapsedMs + ( 1499 - run.consumed ) * 1000 / 24 > budget );
    }
    // a time that is all stalls: one step every 400 ms, or ten steps at once every second -- too few playing frames to
    // estimate a pace, so the probe is master's and refuses at 8 s
    {
        PlayPaceHistory h;
        PlayStopState state = PlayStopState::Continue;
        int64_t t = 0;
        for( ; t <= budget && state == PlayStopState::Continue; t += 10 )
        {
            const int64_t c = 1 + t / 400;
            h.note( c, t );
            state = evaluatePlayStop( c, 1499, true, t, budget, playback_frame_range::PlayPaceMode::Gated, h );
        }
        ASSERT_TRUE( state == PlayStopState::PaceTooSlow );
        ASSERT_TRUE( t - 10 < 9000 );
    }
    {
        PlayPaceHistory h;
        PlayStopState state = PlayStopState::Continue;
        int64_t t = 0;
        for( ; t <= budget && state == PlayStopState::Continue; t += 10 )
        {
            const int64_t c = 1 + 10 * ( t / 1000 );
            h.note( c, t );
            state = evaluatePlayStop( c, 1499, true, t, budget, playback_frame_range::PlayPaceMode::Gated, h );
        }
        ASSERT_TRUE( state == PlayStopState::PaceTooSlow );
        ASSERT_TRUE( t - 10 < 9000 );
    }
    // a single short burst (1 s at 24 fps) and then one step every 600 ms: refused at the probe
    {
        PlayPaceHistory h;
        PlayStopState state = PlayStopState::Continue;
        int64_t t = 0;
        for( ; t <= budget && state == PlayStopState::Continue; t += 10 )
        {
            const int64_t c = t < 2000 ? stalledCount( t, 1000, 24, std::vector<Stall>() ) : 25 + ( t - 2000 ) / 600;
            h.note( c, t );
            state = evaluatePlayStop( c, 1499, true, t, budget, playback_frame_range::PlayPaceMode::Gated, h );
        }
        ASSERT_TRUE( state == PlayStopState::PaceTooSlow );
        ASSERT_TRUE( t - 10 < 9000 );
    }
    // stalls that recur all the time (0.6 s of 24 fps, then 0.4 s held, over and over: ~14 fps): refused at the probe
    {
        PlayPaceHistory h;
        PlayStopState state = PlayStopState::Continue;
        int64_t t = 0;
        for( ; t <= budget && state == PlayStopState::Continue; t += 10 )
        {
            const int64_t played = ( t / 1000 ) * 600 + std::min<int64_t>( 600, t % 1000 );
            const int64_t c = 1 + 24 * played / 1000;
            h.note( c, t );
            state = evaluatePlayStop( c, 1499, true, t, budget, playback_frame_range::PlayPaceMode::Gated, h );
        }
        ASSERT_TRUE( state == PlayStopState::PaceTooSlow );
        ASSERT_TRUE( t - 10 < 9000 );
    }
}

TEST( PlayPaceRecovery, R12ThePlayingPaceStartsOverWithTheHistoryAndNeedsEnoughPlaying )
{
    const std::vector<Stall> dot = stallsOf( { Stall{ 3000, 500 }, Stall{ 5500, 500 } } );
    PlayPaceHistory h;
    for( int64_t t = 0; t <= 8000; t += 10 ) h.note( stalledCount( t, 1000, 24, dot ), t );
    ASSERT_TRUE( h.playingPace( 8000 ) * 1000.0 >= 23.9 );
    const PlayPaceHistory::PlayingSplit split = h.playingSplit( 8000 );
    // the two holds of ~550 ms each; r13 (sol r12 B2) charges only the 2 x 500 ms really held, less at most one poll gap
    // and one step period per stall (it was the whole 1100 ms of holds before r13)
    ASSERT_TRUE( split.stallMs >= 1000 - 2 * ( 10 + 42 ) && split.stallMs <= 1000 );
    ASSERT_TRUE( split.thresholdMs >= 50 && split.thresholdMs <= 80 );  // median hold 40 ms + 2 x 10 ms polls
    h.note( 1, 8010 );                                                  // a new Play re-armed the counter
    ASSERT_EQ( int64_t( 0 ), h.holds );
    ASSERT_EQ( int64_t( 0 ), h.overflowHolds );                         // (r14: the poll-gap histogram is gone)
    ASSERT_EQ( int64_t( 0 ), h.playingSplit( 8010 ).thresholdMs );      // no closed hold: no threshold yet
    ASSERT_EQ( int64_t( 0 ), h.playingSplit( 8010 ).stallMs );
    ASSERT_EQ( 0.0, h.playingPace( 8010 ) );
    // a steady engine at any pace has every hold counted as playing (the threshold follows its own cadence)
    for( const int64_t fps : { int64_t( 3 ), int64_t( 12 ), int64_t( 24 ), int64_t( 60 ) } )
    {
        for( const int64_t poll : { int64_t( 10 ), int64_t( 16 ), int64_t( 50 ) } )
        {
            PlayPaceHistory steady;
            for( int64_t t = 0; t <= 20000; t += poll ) steady.note( stalledCount( t, 0, fps, std::vector<Stall>() ), t );
            const PlayPaceHistory::PlayingSplit st = steady.playingSplit( 20000 / poll * poll );
            ASSERT_EQ( int64_t( 0 ), st.stallMs );
        }
    }
    // holds longer than the histogram are always stalls
    PlayPaceHistory longHolds;
    for( int64_t t = 0; t <= 20000; t += 10 ) longHolds.note( 1 + t / 1500, t );
    ASSERT_TRUE( longHolds.overflowHolds > 0 );
    ASSERT_EQ( 0.0, longHolds.playingPace( 20000 ) );
    // 2.9 s of playing is not enough; 3 s is
    PlayPaceHistory s;
    for( int64_t t = 0; t <= 2900; t += 10 ) s.note( stalledCount( t, 0, 24, std::vector<Stall>() ), t );
    ASSERT_EQ( 0.0, s.playingPace( 2900 ) );
    for( int64_t t = 2910; t <= 3100; t += 10 ) s.note( stalledCount( t, 0, 24, std::vector<Stall>() ), t );
    ASSERT_TRUE( s.playingPace( 3100 ) > 0.0 );
    // an open hold longer than the stall threshold is stall time, not playing time
    ASSERT_EQ( int64_t( 0 ), s.playingSplit( 3100 ).stallMs );
    s.note( s.lastConsumed, 3400 );
    ASSERT_TRUE( s.playingSplit( 3400 ).stallMs >= 250 );
    ASSERT_TRUE( s.playingPace( 3400 ) * 1000.0 >= 23.9 );
}

TEST( PlayPaceRecovery, R12TheProjectionWithStallsIsNeverStricterThanMasters )
{
    // the r11 grid, extended to histories with recoverable stalls (polled through Dot's formula)
    const int64_t budget = playSafetyMs( 25.0 );
    const std::vector<std::vector<Stall>> stallSets = {
        std::vector<Stall>(),
        stallsOf( { Stall{ 3000, 500 }, Stall{ 5500, 500 } } ),
        stallsOf( { Stall{ 2500, 500 }, Stall{ 4500, 500 }, Stall{ 6500, 300 } } ),
        stallsOf( { Stall{ 2000, 3000 } } ),
    };
    for( const std::vector<Stall> &stalls : stallSets )
    {
        for( const int64_t fps : { int64_t( 10 ), int64_t( 20 ), int64_t( 24 ), int64_t( 30 ) } )
        {
            PlayPaceHistory h;
            for( int64_t t = 0; t <= 30000; t += 10 ) h.note( stalledCount( t, 500, fps, stalls ), t );
            for( int64_t consumed = 2; consumed < 1499; consumed += 37 )
            {
                for( int64_t elapsed = 8000; elapsed < budget; elapsed += 1700 )
                {
                    const bool master = playback_frame_range::playPaceProjectsPastBudget( consumed, 1499, elapsed, budget );
                    if( !master ) ASSERT_FALSE( playback_frame_range::playPaceProjectsPastBudget( consumed, 1499, elapsed, budget, h ) );
                }
            }
        }
    }
}

// ---------------------------------------------------------------------------------------------------------
// r13 (sol r12 CHANGES_REQUESTED on d5f0a5e1, PR comment 6554246648; catalogue C-PACE-RECOVERY-01, M-04): two more
// feasible recovered conformed runs were refused PLAY_PACE_TOO_SLOW. required 1499, safety 65000, 24 fps, Gated.
// B1 (pace-estimate quantization): first present 1 s, held [1800,2575) and [4800,5575). d5f0a5e1 projected 65305.2 ms
//   at 8 s from 127 steps over 5320 ms (the open hold's 30 ms counted with no step); the run reaches 1499 at 64970 ms
//   (10 ms poll) and at 65000 ms (50 ms poll, where Reached wins over the timeout).
// B2 (stall-share overcharge): first present 10 ms, six 400 ms stalls at 1, 2, ... 6 s. d5f0a5e1 charged the six whole
//   holds (2650 ms, each a frame period plus the poll quantum more than the 2400 ms really held), crossed the one-third
//   share cap and fell back to an 84030 ms projection; the run reaches 1499 at 64830 ms.
// ---------------------------------------------------------------------------------------------------------
TEST( PlayPaceRecovery, R13SolB1QuantizationOfThePaceEstimateDoesNotRefuseAFeasibleRun )
{
    const int64_t budget = playSafetyMs( 25.0 );
    const std::vector<Stall> b1 = stallsOf( { Stall{ 1800, 775 }, Stall{ 4800, 775 } } );
    // sol's c(t) = 1 + floor(24 x max(0, t - 1000 - min(775, max(0, t - 1800)) - min(775, max(0, t - 4800))) / 1000)
    ASSERT_EQ( int64_t( 131 ), stalledCount( 8000, 1000, 24, b1 ) );
    ASSERT_EQ( int64_t( 1498 ), stalledCount( 64966, 1000, 24, b1 ) );
    ASSERT_EQ( int64_t( 1499 ), stalledCount( 64967, 1000, 24, b1 ) );
    // every poll to completion, at the smoke's 10 ms and the autoplay's 50 ms: never refused, never timed out
    const PolledRun at10 = pollStalledCount( 1000, 24, b1, 1499, budget, 10 );
    ASSERT_EQ( int64_t( 131 ), at10.consumedAt8s );
    ASSERT_TRUE( at10.state == PlayStopState::Reached );
    ASSERT_EQ( int64_t( 64970 ), at10.elapsedMs );
    const PolledRun at50 = pollStalledCount( 1000, 24, b1, 1499, budget, 50 );
    ASSERT_TRUE( at50.state == PlayStopState::Reached );
    ASSERT_EQ( int64_t( 65000 ), at50.elapsedMs );   // the poll that sees 1499 is the budget's own: Reached wins
    // and through the drop-frame engine model
    for( const int64_t poll : { int64_t( 10 ), int64_t( 50 ) } )
    {
        const EngineRun engine = runStalledEngine( 1000, 24.0, 1499, budget, poll, b1 );
        ASSERT_TRUE( engine.state == PlayStopState::Reached );
        ASSERT_TRUE( engine.elapsedMs <= budget );
    }
}

TEST( PlayPaceRecovery, R13SolB2WholeHoldsAreNotChargedAsStallTime )
{
    const int64_t budget = playSafetyMs( 25.0 );
    const std::vector<Stall> b2 = stallsOf( { Stall{ 1000, 400 }, Stall{ 2000, 400 }, Stall{ 3000, 400 },
                                              Stall{ 4000, 400 }, Stall{ 5000, 400 }, Stall{ 6000, 400 } } );
    ASSERT_EQ( int64_t( 135 ), stalledCount( 8000, 10, 24, b2 ) );
    for( const int64_t poll : { int64_t( 10 ), int64_t( 50 ) } )
    {
        const PolledRun run = pollStalledCount( 10, 24, b2, 1499, budget, poll );
        ASSERT_EQ( int64_t( 135 ), run.consumedAt8s );
        ASSERT_TRUE( run.state == PlayStopState::Reached );
        ASSERT_TRUE( run.elapsedMs >= 64826 && run.elapsedMs <= budget );
        const EngineRun engine = runStalledEngine( 10, 24.0, 1499, budget, poll, b2 );
        ASSERT_TRUE( engine.state == PlayStopState::Reached );
        ASSERT_TRUE( engine.elapsedMs <= budget );
    }
    // the share charged at 8 s is the time really held (2400 ms), never the whole holds: inside one third
    PlayPaceHistory h;
    for( int64_t t = 0; t <= 8000; t += 10 ) h.note( stalledCount( t, 10, 24, b2 ), t );
    const PlayPaceHistory::PlayingSplit split = h.playingSplit( 8000 );
    ASSERT_TRUE( split.stallMs <= 2400 );
    ASSERT_TRUE( split.stallMs >= 2400 - 6 * 10 - 6 * 42 );   // at most one poll gap and one step period per stall less
    ASSERT_TRUE( 2 * split.stallMs <= split.playingMs );
    ASSERT_TRUE( h.playingPace( 8000 ) * 1000.0 >= 23.9 );
}

TEST( PlayPaceRecovery, R13SlowEnginesAreStillRefusedWithTheB1AndB2StallsToo )
{
    // negative controls for the r13 band: 20 and 22 fps (74.9 s / 68.1 s) are refused at the probe, steady or with
    // either of sol's stall sets, at both polls -- the band only absorbs the poll quantum, never a slower engine
    const int64_t budget = playSafetyMs( 25.0 );
    const std::vector<std::vector<Stall>> sets = {
        std::vector<Stall>(),
        stallsOf( { Stall{ 1800, 775 }, Stall{ 4800, 775 } } ),
        stallsOf( { Stall{ 1000, 400 }, Stall{ 2000, 400 }, Stall{ 3000, 400 },
                    Stall{ 4000, 400 }, Stall{ 5000, 400 }, Stall{ 6000, 400 } } ),
    };
    for( const int64_t fps : { int64_t( 20 ), int64_t( 22 ) } )
    {
        for( const std::vector<Stall> &stalls : sets )
        {
            for( const int64_t poll : { int64_t( 10 ), int64_t( 50 ) } )
            {
                const PolledRun run = pollStalledCount( 0, fps, stalls, 1499, budget, poll );
                ASSERT_TRUE( run.state == PlayStopState::PaceTooSlow );
                ASSERT_TRUE( run.elapsedMs >= playback_frame_range::kPaceProbeMs && run.elapsedMs < 9000 );
                ASSERT_TRUE( runStalledEngine( 0, static_cast<double>( fps ), 1499, budget, poll, stalls ).state
                             == PlayStopState::PaceTooSlow );
            }
        }
    }
    // THE BOUND holds along both of sol's traces and Dot's: at every poll from the probe on, the optimistic finish is
    // never later than the step that really reaches the requirement (64967 / 64826 / 64417 ms in the count's formula)
    const std::vector<std::pair<int64_t, std::vector<Stall>>> traces = {
        { int64_t( 1000 ), stallsOf( { Stall{ 1800, 775 }, Stall{ 4800, 775 } } ) },
        { int64_t( 10 ), sets[2] },
        { int64_t( 1000 ), stallsOf( { Stall{ 3000, 500 }, Stall{ 5500, 500 } } ) },
    };
    for( const auto &trace : traces )
    {
        int64_t reachMs = 0;
        while( stalledCount( reachMs, trace.first, 24, trace.second ) < 1499 ) ++reachMs;
        for( const int64_t poll : { int64_t( 10 ), int64_t( 16 ), int64_t( 50 ) } )
        {
            PlayPaceHistory h;
            for( int64_t t = 0; t < reachMs; t += poll )
            {
                const int64_t c = stalledCount( t, trace.first, 24, trace.second );
                h.note( c, t );
                if( t >= playback_frame_range::kPaceProbeMs )
                    ASSERT_TRUE( h.optimisticFinishMs( c, 1499, t ) <= static_cast<double>( reachMs ) );
            }
        }
    }
    // the trust bounds the band leaves alone (sol r12 INV-6 rows): too little playing time, too few steps, a genuine
    // share-cap crossing -- each refuses the playing pace, so no optimistic finish is offered either
    using Split = PlayPaceHistory::PlayingSplit;
    const auto split = []( int64_t playingMs, int64_t steps, int64_t stallMs )
    {
        Split s;
        s.thresholdMs = 60;
        s.playingMs = playingMs;
        s.playingSteps = steps;
        s.stallMs = stallMs;
        return s;
    };
    ASSERT_FALSE( PlayPaceHistory::playingSplitTrusted( split( 2900, 69, 0 ) ) );
    ASSERT_FALSE( PlayPaceHistory::playingSplitTrusted( split( 4000, 23, 0 ) ) );
    ASSERT_FALSE( PlayPaceHistory::playingSplitTrusted( split( 4000, 96, 2100 ) ) );
    ASSERT_TRUE( PlayPaceHistory::playingSplitTrusted( split( 4000, 96, 2000 ) ) );
    ASSERT_TRUE( std::isinf( PlayPaceHistory().optimisticFinishMs( 170, 1499, 8000 ) ) );   // no history: no band
    // 23 fps steady (1498 / 23 = 65.1 s) cannot finish either; it is refused before the budget, typed
    for( const int64_t poll : { int64_t( 10 ), int64_t( 50 ) } )
    {
        const PolledRun run = pollStalledCount( 0, 23, std::vector<Stall>(), 1499, budget, poll );
        ASSERT_TRUE( run.state == PlayStopState::PaceTooSlow );
        ASSERT_TRUE( run.elapsedMs < budget );
    }
}

// r13 adversary pass on ff00e32a (A1, A2): polls are not evenly spaced (a GUI timer can be late), and the band and
// the stall charge used the MEDIAN poll gap. Each input verbatim: the count, then the poll schedule.
namespace
{
template <typename NextPoll>
PolledRun pollIrregular( int64_t firstPresentMs, const std::vector<Stall> &stalls, NextPoll next,
                         int64_t required, int64_t safetyMs, PlayPaceHistory *atProbe = nullptr )
{
    PolledRun run;
    PlayPaceHistory h;
    for( int64_t t = 0; t <= 900000; t = next( t ) )
    {
        run.consumed = stalledCount( t, firstPresentMs, 24, stalls );
        h.note( run.consumed, t );
        if( atProbe && t >= playback_frame_range::kPaceProbeMs && run.consumedAt8s == 0 )
        {
            run.consumedAt8s = run.consumed;
            *atProbe = h;
        }
        run.state = evaluatePlayStop( run.consumed, required, true, t, safetyMs, playback_frame_range::PlayPaceMode::Gated, h );
        if( run.state != PlayStopState::Continue ) { run.elapsedMs = t; break; }
    }
    return run;
}
}

TEST( PlayPaceRecovery, R13AdversaryA1TheBandUsesTheActualPollGapsNotTheirMedian )
{
    // A1: c(t) = 1 + floor(24 x max(0, t - 1400 - clamp(t - 1800, 0, 550) - clamp(t - 4800, 0, 550)) / 1000); observe
    // at t += 40 when t % 70 == 10, otherwise t += 10. ff00e32a's band (3 x the 10 ms median gap) projected 65307 ms at
    // 8030 and refused; the run is observed Reached at 64940 ms.
    const int64_t budget = playSafetyMs( 25.0 );
    const std::vector<Stall> a1 = stallsOf( { Stall{ 1800, 550 }, Stall{ 4800, 550 } } );
    const auto next = []( int64_t t ) { return t + ( t % 70 == 10 ? 40 : 10 ); };
    const PolledRun run = pollIrregular( 1400, a1, next, 1499, budget );
    ASSERT_TRUE( run.state == PlayStopState::Reached );
    ASSERT_EQ( int64_t( 64940 ), run.elapsedMs );
}

TEST( PlayPaceRecovery, R13AdversaryA2AHoldThatOnlyWaitedOutALongPollGapIsNotChargedAsAStall )
{
    // A2: c(t) = 1 + floor(24 x max(0, t - 1480 - clamp(t - 1800, 0, 500) - clamp(t - 4800, 0, 500)) / 1000); observe
    // at t += 50 when t % 100 == 0, otherwise t += 10. ff00e32a charged the 70/80 ms holds that straddle each 50 ms gap
    // (1910 ms for 1000 ms really held), crossed the share cap and refused at 8000 (74437 ms); Reached at 64900 ms.
    const int64_t budget = playSafetyMs( 25.0 );
    const std::vector<Stall> a2 = stallsOf( { Stall{ 1800, 500 }, Stall{ 4800, 500 } } );
    const auto next = []( int64_t t ) { return t + ( t % 100 == 0 ? 50 : 10 ); };
    PlayPaceHistory probe;
    const PolledRun run = pollIrregular( 1480, a2, next, 1499, budget, &probe );
    ASSERT_TRUE( run.state == PlayStopState::Reached );
    ASSERT_EQ( int64_t( 64900 ), run.elapsedMs );
    const PlayPaceHistory::PlayingSplit split = probe.playingSplit( 8000 );
    ASSERT_TRUE( split.stallMs <= 1000 );   // never more than really held
    // THE BOUND under both irregular schedules: from the probe on, the optimistic finish is never later than the step
    // that really reaches the requirement
    struct Trace { int64_t firstPresentMs; std::vector<Stall> stalls; int schedule; };
    const std::vector<Trace> traces = { { 1400, stallsOf( { Stall{ 1800, 550 }, Stall{ 4800, 550 } } ), 1 },
                                        { 1480, a2, 2 } };
    for( const Trace &tr : traces )
    {
        int64_t reachMs = 0;
        while( stalledCount( reachMs, tr.firstPresentMs, 24, tr.stalls ) < 1499 ) ++reachMs;
        PlayPaceHistory h;
        for( int64_t t = 0; t < reachMs; t += ( tr.schedule == 1 ? ( t % 70 == 10 ? 40 : 10 ) : ( t % 100 == 0 ? 50 : 10 ) ) )
        {
            const int64_t c = stalledCount( t, tr.firstPresentMs, 24, tr.stalls );
            h.note( c, t );
            if( t >= playback_frame_range::kPaceProbeMs )
                ASSERT_TRUE( h.optimisticFinishMs( c, 1499, t ) <= static_cast<double>( reachMs ) );
        }
    }
    // the slow-engine controls under the same two schedules: still refused at the probe
    for( const int64_t fps : { int64_t( 20 ), int64_t( 22 ) } )
    {
        for( const int scheduleId : { 1, 2 } )
        {
            PlayPaceHistory h;
            PlayStopState state = PlayStopState::Continue;
            int64_t t = 0;
            for( ; t <= budget && state == PlayStopState::Continue; t += ( scheduleId == 1 ? ( t % 70 == 10 ? 40 : 10 )
                                                                                  : ( t % 100 == 0 ? 50 : 10 ) ) )
            {
                const int64_t c = stalledCount( t, 0, fps, std::vector<Stall>() );
                h.note( c, t );
                state = evaluatePlayStop( c, 1499, true, t, budget, playback_frame_range::PlayPaceMode::Gated, h );
                if( state != PlayStopState::Continue ) break;
            }
            ASSERT_TRUE( state == PlayStopState::PaceTooSlow );
            ASSERT_TRUE( t >= playback_frame_range::kPaceProbeMs && t < 9000 );
        }
    }
}

// ---------------------------------------------------------------------------------------------------------
// r14 (r13 adversary A1 on 19a83d2d; Dot cos-feedback/mlv-app/pr-420.md 2026-11-01T15:29:45Z; CoS ask 6559996576, hub
// ACK 6560188752): uneven polls collapsed the stall threshold. The input verbatim: required 1499, safety 65000, Gated,
// c(t) = 1 + floor(24 x max(0, t - 800 - clamp(t - 1800, 0, 330) - clamp(t - 4800, 0, 330)) / 1000), observed from t = 0
// with next(t) = t + (t % 125 < 10 ? 80 : 10), note then decide. 19a83d2d binned 57 of the 113 holds closed by 8 s at 0
// (each ended by an 80 ms gap), so its median bin was 0 and its threshold 0 + 2 x the 10 ms median gap = 20 ms: the 51
// ordinary 30/40 ms holds became stalls, 2100 ms of playing time missed the 3 s trust floor and the probe refused at
// 8000 ms (69540 ms at 21.8 fps), although the count reaches 1499 at 63877 ms. The threshold is now the median hold
// UPPER bound (hold + the poll gap before its first sighting): 90 ms here, and r12's median bin + 2 poll gaps exactly
// whenever polls are even. Full trace: the r14 run dir, evidence/uneven-poll-trace.md.
// ---------------------------------------------------------------------------------------------------------
namespace
{
int64_t r14UnevenNext( int64_t t ) { return t + ( t % 125 < 10 ? 80 : 10 ); }

// the 39cdfc57 adversary A1 schedule: every 10 ms except 1410..1450, 2410..2450, ..., 6410..6450 ms
int64_t omittedPollNext( int64_t t )
{
    int64_t n = t + 10;
    while( n >= 1410 && n <= 6450 && n % 1000 >= 410 && n % 1000 <= 450 ) n += 10;
    return n;
}

// pollIrregular at any whole fps (note, then decide, until a verdict)
template <typename NextPoll>
PolledRun pollIrregularAt( int64_t fpsInt, int64_t firstPresentMs, const std::vector<Stall> &stalls, NextPoll next,
                           int64_t required, int64_t safetyMs )
{
    PolledRun run;
    PlayPaceHistory h;
    for( int64_t t = 0; t <= 900000; t = next( t ) )
    {
        run.consumed = stalledCount( t, firstPresentMs, fpsInt, stalls );
        h.note( run.consumed, t );
        run.state = evaluatePlayStop( run.consumed, required, true, t, safetyMs, playback_frame_range::PlayPaceMode::Gated, h );
        if( run.state != PlayStopState::Continue ) { run.elapsedMs = t; break; }
    }
    return run;
}
}

TEST( PlayPaceRecovery, R14AdversaryA1UnevenPollsDoNotTurnOrdinaryHoldsIntoStalls )
{
    const int64_t budget = playSafetyMs( 25.0 );
    const std::vector<Stall> a1 = stallsOf( { Stall{ 1800, 330 }, Stall{ 4800, 330 } } );
    ASSERT_EQ( int64_t( 157 ), stalledCount( 8000, 800, 24, a1 ) );
    ASSERT_EQ( int64_t( 1498 ), stalledCount( 63876, 800, 24, a1 ) );
    ASSERT_EQ( int64_t( 1499 ), stalledCount( 63877, 800, 24, a1 ) );
    // every poll to completion: never refused, never timed out, Reached at the first poll that sees 1499
    PlayPaceHistory probe;
    const PolledRun run = pollIrregular( 800, a1, r14UnevenNext, 1499, budget, &probe );
    ASSERT_EQ( int64_t( 157 ), run.consumedAt8s );
    ASSERT_TRUE( run.state == PlayStopState::Reached );
    ASSERT_EQ( int64_t( 63880 ), run.elapsedMs );
    // at the probe (t = 8000 is a poll): only the two 330 ms holds are stalls, charged no more than really held, and the
    // rest is trusted playing time at 24 fps
    ASSERT_EQ( int64_t( 8000 ), probe.lastElapsedMs );
    ASSERT_EQ( int64_t( 0 ), PlayPaceHistory::histogramMedian( probe.holdCount, probe.holds + probe.overflowHolds ) );
    const PlayPaceHistory::PlayingSplit split = probe.playingSplit( 8000 );
    ASSERT_TRUE( split.thresholdMs > 2 * 10 );            // not 19a83d2d's median bin 0 + 2 x 10 ms
    ASSERT_EQ( int64_t( 2 ), split.stallHolds );
    ASSERT_TRUE( split.stallMs <= 2 * 330 );
    ASSERT_TRUE( PlayPaceHistory::playingSplitTrusted( split ) );
    ASSERT_TRUE( probe.playingPace( 8000 ) * 1000.0 >= 23.9 && probe.playingPace( 8000 ) * 1000.0 <= 24.1 );
    ASSERT_FALSE( playback_frame_range::playPaceProjectsPastBudget( 157, 1499, 8000, budget, probe ) );
    // THE BOUND along this trace: from the probe on, the optimistic finish is never later than the real completion
    {
        PlayPaceHistory h;
        for( int64_t t = 0; t < 63877; t = r14UnevenNext( t ) )
        {
            const int64_t c = stalledCount( t, 800, 24, a1 );
            h.note( c, t );
            if( t >= playback_frame_range::kPaceProbeMs ) ASSERT_TRUE( h.optimisticFinishMs( c, 1499, t ) <= 63877.0 );
        }
    }
    // the "three stalls" set under the same schedule (19a83d2d refused it at 8000 too; it reaches at 64717 ms)
    const PolledRun three = pollIrregular( 1000, stallsOf( { Stall{ 2500, 500 }, Stall{ 4500, 500 }, Stall{ 6500, 300 } } ),
                                           r14UnevenNext, 1499, budget );
    ASSERT_TRUE( three.state == PlayStopState::Reached );
    ASSERT_EQ( int64_t( 64720 ), three.elapsedMs );
    // a steady engine at any pace, polled on this schedule, has no stall hold and no stall time
    for( const int64_t fps : { int64_t( 3 ), int64_t( 12 ), int64_t( 20 ), int64_t( 24 ), int64_t( 30 ), int64_t( 60 ) } )
    {
        PlayPaceHistory steady;
        int64_t last = 0;
        for( int64_t t = 0; t <= 20000; t = r14UnevenNext( t ) ) { steady.note( stalledCount( t, 0, fps, std::vector<Stall>() ), t ); last = t; }
        const PlayPaceHistory::PlayingSplit st = steady.playingSplit( last );
        ASSERT_EQ( int64_t( 0 ), st.stallHolds );
        ASSERT_EQ( int64_t( 0 ), st.stallMs );
    }
    // negative controls under the same schedule: 20 / 22 fps (74.9 s / 68.1 s), steady or with this input's stalls, are
    // refused at the probe; 23 fps (65.1 s) is refused, typed, before the budget
    for( const int64_t fps : { int64_t( 20 ), int64_t( 22 ) } )
    {
        for( const std::vector<Stall> &stalls : { std::vector<Stall>(), a1 } )
        {
            const PolledRun slow = pollIrregularAt( fps, 0, stalls, r14UnevenNext, 1499, budget );
            ASSERT_TRUE( slow.state == PlayStopState::PaceTooSlow );
            ASSERT_TRUE( slow.elapsedMs >= playback_frame_range::kPaceProbeMs && slow.elapsedMs < 9000 );
        }
    }
    const PolledRun at23 = pollIrregularAt( 23, 0, std::vector<Stall>(), r14UnevenNext, 1499, budget );
    ASSERT_TRUE( at23.state == PlayStopState::PaceTooSlow );
    ASSERT_TRUE( at23.elapsedMs < budget );
}

TEST( PlayPaceRecovery, R14WithEvenPollsTheThresholdIsR12sMedianBinPlusTwoPollGapsExactly )
{
    // the pace is never stricter than r13 on an even-poll fixture: there the hold upper bound is the bin + 2 poll gaps,
    // so the median upper bound IS r12/r13's median bin + 2 x the (one) poll gap, at every poll of every fixture
    const std::vector<std::pair<int64_t, std::vector<Stall>>> fixtures = {
        { int64_t( 0 ), std::vector<Stall>() },
        { int64_t( 1000 ), stallsOf( { Stall{ 3000, 500 }, Stall{ 5500, 500 } } ) },
        { int64_t( 1000 ), stallsOf( { Stall{ 2500, 200 }, Stall{ 4500, 200 }, Stall{ 6500, 200 } } ) },
        { int64_t( 1000 ), stallsOf( { Stall{ 1800, 775 }, Stall{ 4800, 775 } } ) },
        { int64_t( 10 ), stallsOf( { Stall{ 1000, 400 }, Stall{ 2000, 400 }, Stall{ 3000, 400 },
                                     Stall{ 4000, 400 }, Stall{ 5000, 400 }, Stall{ 6000, 400 } } ) },
    };
    for( const auto &fx : fixtures )
    {
        for( const int64_t fps : { int64_t( 12 ), int64_t( 22 ), int64_t( 24 ), int64_t( 60 ) } )
        {
            for( const int64_t poll : { int64_t( 10 ), int64_t( 16 ), int64_t( 50 ) } )
            {
                PlayPaceHistory h;
                for( int64_t t = 0; t <= 12000; t += poll )
                {
                    h.note( stalledCount( t, fx.first, fps, fx.second ), t );
                    const int64_t medianBin = PlayPaceHistory::histogramMedian( h.holdCount, h.holds + h.overflowHolds );
                    if( medianBin >= 0 ) ASSERT_EQ( medianBin + 2 * poll, h.playingSplit( t ).thresholdMs );
                }
            }
        }
    }
}

TEST( PlayPaceRecovery, R14TheOmittedPollCaseR13FixedHasAConsoleRegression )
{
    // 39cdfc57 adversary A1 (fixed in 19a83d2d by binning a hold less its own end gap; no console test until r14):
    // c(t) = 1 + floor(24 x max(0, t - 10 - sum(i = 1..6, min(400, max(0, t - 1000 i)))) / 1000), observed every 10 ms
    // except 1410..1450, 2410..2450, ..., 6410..6450 ms. 39cdfc57 charged 2584 ms of stall for the 2400 ms really held,
    // crossed the one-third share cap and refused at 8000 ms (83888 ms); the count reaches 1499 at 64827 ms.
    const int64_t budget = playSafetyMs( 25.0 );
    const std::vector<Stall> b2 = stallsOf( { Stall{ 1000, 400 }, Stall{ 2000, 400 }, Stall{ 3000, 400 },
                                              Stall{ 4000, 400 }, Stall{ 5000, 400 }, Stall{ 6000, 400 } } );
    ASSERT_EQ( int64_t( 1010 ), omittedPollNext( 1000 ) );   // the schedule: 1400 is followed by 1460, 6400 by 6460
    ASSERT_EQ( int64_t( 1460 ), omittedPollNext( 1400 ) );
    ASSERT_EQ( int64_t( 6460 ), omittedPollNext( 6400 ) );
    ASSERT_EQ( int64_t( 7410 ), omittedPollNext( 7400 ) );
    ASSERT_EQ( int64_t( 1498 ), stalledCount( 64826, 10, 24, b2 ) );
    ASSERT_EQ( int64_t( 1499 ), stalledCount( 64827, 10, 24, b2 ) );
    PlayPaceHistory probe;
    const PolledRun run = pollIrregular( 10, b2, omittedPollNext, 1499, budget, &probe );
    ASSERT_EQ( int64_t( 135 ), run.consumedAt8s );
    ASSERT_TRUE( run.state == PlayStopState::Reached );
    ASSERT_EQ( int64_t( 64830 ), run.elapsedMs );
    const PlayPaceHistory::PlayingSplit split = probe.playingSplit( 8000 );
    ASSERT_EQ( int64_t( 6 ), split.stallHolds );
    ASSERT_TRUE( split.stallMs <= 2400 );                 // never more than really held
    ASSERT_TRUE( 2 * split.stallMs <= split.playingMs );  // inside the share cap
    ASSERT_TRUE( probe.playingPace( 8000 ) * 1000.0 >= 23.9 );
    // slow controls on the same schedule: 20 / 22 fps, steady or with the six stalls, refused at the probe
    for( const int64_t fps : { int64_t( 20 ), int64_t( 22 ) } )
    {
        for( const std::vector<Stall> &stalls : { std::vector<Stall>(), b2 } )
        {
            const PolledRun slow = pollIrregularAt( fps, 0, stalls, omittedPollNext, 1499, budget );
            ASSERT_TRUE( slow.state == PlayStopState::PaceTooSlow );
            ASSERT_TRUE( slow.elapsedMs >= playback_frame_range::kPaceProbeMs && slow.elapsedMs < 9000 );
        }
    }
}

TEST( PlayPaceRecovery, R14SixShortStallsTheRecoveredClassAndThePinnedResolutionLimit )
{
    // the r12 DISTINGUISH (pr-comment-r12: six 100 ms stalls at the autoplay's 50 ms poll are refused), now an explicit
    // regression on both sides. Six equal stalls at 2, 3, ... 7 s after a 1 s first present, 24 fps: every length here is
    // feasible (1 s + 6 x len + 62.4 s < 65 s). r15: THE CADENCE THRESHOLD moved the limit at 50 ms from 140 to 80 ms.
    const int64_t budget = playSafetyMs( 25.0 );
    for( const int64_t len : { int64_t( 50 ), int64_t( 80 ), int64_t( 100 ), int64_t( 120 ), int64_t( 140 ),
                               int64_t( 150 ), int64_t( 200 ), int64_t( 250 ) } )
    {
        std::vector<Stall> six;
        for( int64_t at = 2000; at <= 7000; at += 1000 ) six.push_back( Stall{ at, len } );
        ASSERT_TRUE( stalledCount( 64999, 1000, 24, six ) >= 1499 );
        // the smoke's 10 ms poll sees every one of them: Reached, inside the budget
        const PolledRun at10 = pollStalledCount( 1000, 24, six, 1499, budget, 10 );
        ASSERT_TRUE( at10.state == PlayStopState::Reached );
        ASSERT_TRUE( at10.elapsedMs < budget );
        const PolledRun at50 = pollStalledCount( 1000, 24, six, 1499, budget, 50 );
        if( len >= 80 )
        {
            ASSERT_TRUE( at50.state == PlayStopState::Reached );   // the class r12 left open, recovered at 50 ms too
            ASSERT_TRUE( at50.elapsedMs <= budget );
        }
        else
        {
            // THE RESOLUTION LIMIT, pinned (r15): a 50 ms stall on a 41.7 ms step leaves a value that stayed about
            // 92 ms, which a 50 ms poll shows as a 50 ms bin at most, under THE CADENCE THRESHOLD (twice the run's mean
            // step, about 86 ms here). A lower threshold would also cast out an uneven slow engine's ordinary jitter and
            // let it play on (R15AdversaryA1 jitter controls), so the run reads as a ~23 fps cadence and is refused,
            // typed, at the probe -- never a timeout, never a hang.
            ASSERT_TRUE( at50.state == PlayStopState::PaceTooSlow );
            ASSERT_EQ( int64_t( 8000 ), at50.elapsedMs );
        }
    }
}

// ---------------------------------------------------------------------------------------------------------
// r15 (r14 adversary A1 on 11c27fc1; CoS ask 6559996576): recoverable ~150 ms stalls at the autoplay's 50 ms poll still
// refused a feasible conformed run, depending on the phase. The input verbatim: a 1667-frame 59.94 fps clip conformed to
// 24 fps, requestedSeconds 25, required 1499, safety 65000, Gated, Play running, no loop, polled every 50 ms from t = 0
// (note, then decide), c(t) = 1 + floor(24 x max(0, t - 1000 - sum(clamp(t - s, 0, 150) for s in [1750, 2620, 3500,
// 4410, 5380, 6230])) / 1000). At 8000 ms c = 147 and r14's threshold (the median hold upper bound) is 100 ms: three of
// the six 150 ms stall holds bin at exactly 100 ms and stayed playing (6350 ms, 141 steps, 22.2 fps), so the optimistic
// finish was 66926.6 ms and the probe refused (PaceTooSlow, exit 14). The count reaches 1499 at 64317 ms.
// THE CADENCE THRESHOLD (twice an upper bound on the mean step since the first step, about 96 ms here) calls all six
// stalls, at every phase of the poll; the r14 split is unchanged and the cadence split is only used to go on.
// ---------------------------------------------------------------------------------------------------------
namespace
{
std::vector<Stall> r15AdversaryStalls( int64_t offsetMs, int64_t lenMs )
{
    std::vector<Stall> s;
    for( const int64_t at : { int64_t( 1750 ), int64_t( 2620 ), int64_t( 3500 ), int64_t( 4410 ), int64_t( 5380 ), int64_t( 6230 ) } )
        s.push_back( Stall{ at + offsetMs, lenMs } );
    return s;
}

// a count driven by a repeating pattern of step periods (ms) after a first present at firstPresentMs
int64_t dwellPatternCount( int64_t t, int64_t firstPresentMs, const std::vector<int64_t> &dwellMs )
{
    int64_t steps = 0;
    int64_t at = firstPresentMs;
    for( size_t i = 0;; ++i )
    {
        at += dwellMs[i % dwellMs.size()];
        if( at > t ) break;
        ++steps;
    }
    return 1 + steps;
}
}

TEST( PlayPaceRecovery, R15AdversaryA1RecoveredShortStallsAreNotRefusedAtAnyPollPhase )
{
    const int64_t budget = playSafetyMs( 25.0 );
    ASSERT_EQ( int64_t( 65000 ), budget );
    const std::vector<Stall> a1 = r15AdversaryStalls( 0, 150 );
    ASSERT_EQ( int64_t( 147 ), stalledCount( 8000, 1000, 24, a1 ) );
    ASSERT_EQ( int64_t( 1498 ), stalledCount( 64316, 1000, 24, a1 ) );
    ASSERT_EQ( int64_t( 1499 ), stalledCount( 64317, 1000, 24, a1 ) );
    // the exact input: Reached at the first 50 ms poll that sees 1499, never refused, never timed out
    const PolledRun run = pollStalledCount( 1000, 24, a1, 1499, budget, 50 );
    ASSERT_EQ( int64_t( 147 ), run.consumedAt8s );
    ASSERT_TRUE( run.state == PlayStopState::Reached );
    ASSERT_EQ( int64_t( 64350 ), run.elapsedMs );
    // at the probe: the adversary's r14 split is still what playingSplit reports, and the cadence split sees six stalls
    PlayPaceHistory probe;
    for( int64_t t = 0; t <= 8000; t += 50 ) probe.note( stalledCount( t, 1000, 24, a1 ), t );
    const PlayPaceHistory::PlayingSplit r14 = probe.playingSplit( 8000 );
    ASSERT_EQ( int64_t( 100 ), r14.thresholdMs );
    ASSERT_EQ( int64_t( 6350 ), r14.playingMs );
    ASSERT_EQ( int64_t( 141 ), r14.playingSteps );
    ASSERT_EQ( int64_t( 315 ), r14.stallMs );
    ASSERT_EQ( int64_t( 200 ), r14.stretchEndLateMs );
    const PlayPaceHistory::PlayingSplit cadence = probe.cadenceSplit( 8000 );
    ASSERT_TRUE( cadence.thresholdMs >= 2 * 42 && cadence.thresholdMs < 100 );
    ASSERT_EQ( int64_t( 6 ), cadence.stallHolds );
    ASSERT_TRUE( cadence.stallMs <= 6 * 150 );              // never more than really held
    ASSERT_TRUE( PlayPaceHistory::playingSplitTrusted( cadence ) );
    // 138 steps over 5900 ms (23.4 fps, r14 22.2): the 50 ms stretch ends are late by up to 350 ms in all, which the
    // r13 band takes back -- the optimistic finish (62334 ms) is not later than the real 64317 ms
    ASSERT_TRUE( probe.playingPace( 8000 ) * 1000.0 >= 23.3 );
    ASSERT_TRUE( probe.optimisticFinishMs( 147, 1499, 8000 ) <= 64317.0 );
    ASSERT_FALSE( playback_frame_range::playPaceProjectsPastBudget( 147, 1499, 8000, budget, probe ) );
    // THE PHASE SWEEP: the stall list offset by 0..49 ms, at the autoplay's 50 ms, a 33 ms and the smoke's 10 ms poll,
    // and stalls of 80 to 250 ms on the same irregular starts: every run is Reached inside the budget, never before the
    // count really reaches 1499; and from the probe on the optimistic finish is never later than that (THE BOUND)
    for( const int64_t len : { int64_t( 80 ), int64_t( 100 ), int64_t( 120 ), int64_t( 150 ), int64_t( 200 ), int64_t( 250 ) } )
    {
        for( int64_t off = 0; off < 50; ++off )
        {
            const std::vector<Stall> stalls = r15AdversaryStalls( off, len );
            int64_t reachMs = 0;
            while( stalledCount( reachMs, 1000, 24, stalls ) < 1499 ) ++reachMs;
            ASSERT_TRUE( reachMs < budget );
            for( const int64_t poll : { int64_t( 50 ), int64_t( 33 ), int64_t( 10 ) } )
            {
                const PolledRun r = pollStalledCount( 1000, 24, stalls, 1499, budget, poll );
                ASSERT_TRUE( r.state == PlayStopState::Reached );
                ASSERT_TRUE( r.elapsedMs >= reachMs && r.elapsedMs <= budget );
            }
            if( len == 150 )
            {
                PlayPaceHistory h;
                for( int64_t t = 0; t < reachMs; t += 50 )
                {
                    const int64_t c = stalledCount( t, 1000, 24, stalls );
                    h.note( c, t );
                    if( t >= playback_frame_range::kPaceProbeMs )
                        ASSERT_TRUE( h.optimisticFinishMs( c, 1499, t ) <= static_cast<double>( reachMs ) );
                }
            }
        }
    }
    // a steady engine at any pace, on even and uneven schedules, has no cadence stall: every bin is under its step
    for( const int64_t fps : { int64_t( 3 ), int64_t( 12 ), int64_t( 20 ), int64_t( 24 ), int64_t( 30 ), int64_t( 60 ) } )
    {
        for( const int schedule : { 10, 16, 50, 125 } )
        {
            PlayPaceHistory steady;
            int64_t last = 0;
            for( int64_t t = 0; t <= 20000; t = ( schedule == 125 ? r14UnevenNext( t ) : t + schedule ) )
            {
                steady.note( stalledCount( t, 0, fps, std::vector<Stall>() ), t );
                last = t;
            }
            const PlayPaceHistory::PlayingSplit st = steady.cadenceSplit( last );
            ASSERT_EQ( int64_t( 0 ), st.stallHolds );
            ASSERT_EQ( int64_t( 0 ), st.stallMs );
        }
    }
    // negative controls: 20 / 22 fps with the adversary's stalls are refused at the probe at every poll; 23 fps (which
    // cannot finish either) is refused, typed, before the budget
    for( const int64_t poll : { int64_t( 10 ), int64_t( 50 ) } )
    {
        for( const int64_t fps : { int64_t( 20 ), int64_t( 22 ) } )
        {
            const PolledRun slow = pollStalledCount( 1000, fps, a1, 1499, budget, poll );
            ASSERT_TRUE( slow.state == PlayStopState::PaceTooSlow );
            ASSERT_TRUE( slow.elapsedMs >= playback_frame_range::kPaceProbeMs && slow.elapsedMs < 9000 );
        }
        const PolledRun at23 = pollStalledCount( 1000, 23, a1, 1499, budget, poll );
        ASSERT_TRUE( at23.state == PlayStopState::PaceTooSlow );
        ASSERT_TRUE( at23.elapsedMs < budget );
    }
    // jitter controls (why the factor is 2, not 1): uneven slow engines whose mean step is 45 ms (22.2 fps, 67.4 s) --
    // 40/50, 30/60 and 20/70 ms alternation -- are refused at the probe as on r14, at the 10, 16 and 50 ms polls: no
    // ordinary step of theirs stays twice the mean. (Factor 1 let the 30/60 one play to 62 s before the typed refusal.)
    const std::vector<std::vector<int64_t>> uneven = { { 40, 50 }, { 30, 60 }, { 20, 70 } };
    for( const std::vector<int64_t> &pattern : uneven )
    {
        for( const int64_t poll : { int64_t( 10 ), int64_t( 16 ), int64_t( 50 ) } )
        {
            PlayPaceHistory h;
            PlayStopState state = PlayStopState::Continue;
            int64_t t = 0;
            for( ; t <= budget; t += poll )
            {
                const int64_t c = dwellPatternCount( t, 0, pattern );
                h.note( c, t );
                state = evaluatePlayStop( c, 1499, true, t, budget, playback_frame_range::PlayPaceMode::Gated, h );
                if( state != PlayStopState::Continue ) break;
            }
            ASSERT_TRUE( state == PlayStopState::PaceTooSlow );
            ASSERT_TRUE( t >= playback_frame_range::kPaceProbeMs && t < 9000 );
        }
    }
    // the first forward step's lead gap must be known: a history whose first observation already had a step has no
    // cadence bound, and the cadence split is then the r14 split exactly
    PlayPaceHistory noLead;
    for( int64_t t = 1500; t <= 8000; t += 50 ) noLead.note( stalledCount( t, 1000, 24, a1 ), t );
    ASSERT_EQ( int64_t( -1 ), noLead.cadenceThresholdMs() );
    ASSERT_EQ( noLead.playingSplit( 8000 ).thresholdMs, noLead.cadenceSplit( 8000 ).thresholdMs );
}

// ---------------------------------------------------------------------------------------------------------
// r16 (Dot ask 6562596628 on 74a142ef, hub ACK 6562626759): THE DENSITY CASE. required 1499, safety 65000, Gated, a
// 24 fps conformed run, first present 500 ms, ten 150 ms stalls every 640 ms from 1000 ms, polled every 50 ms from t = 0
// (note, then decide): c(t) = 1 + floor(24 x max(0, t - 500 - sum(k = 0..9, clamp(t - 1000 - 640 k, 0, 150))) / 1000).
// At 8 s every stall has ended and c = 145; the count reaches 1499 at 64417 ms (64416.7). 74a142ef: r15's U (about 52
// ms) includes the stalls, so its cadence threshold (104 ms) is not below r14's 100 ms and the r14 split is used: the
// four stall holds binned at 100 ms stay playing (6250 ms, 133 steps), the optimistic finish is 68020.3 ms and the probe
// refuses at 8000 ms. THE STALL-FREE SPLIT judges the stalls against the playing stretches' own bound and casts out all
// ten.
// ---------------------------------------------------------------------------------------------------------
namespace
{
std::vector<Stall> periodicStalls( int64_t fromMs, int64_t everyMs, int64_t lenMs, int64_t untilMs )
{
    std::vector<Stall> s;
    for( int64_t at = fromMs; at + lenMs <= untilMs; at += everyMs ) s.push_back( Stall{ at, lenMs } );
    return s;
}

// polls every pollMs from phaseMs (note, then decide) until a verdict
PolledRun pollPhased( int64_t firstPresentMs, int64_t fpsInt, const std::vector<Stall> &stalls, int64_t required,
                      int64_t safetyMs, int64_t pollMs, int64_t phaseMs )
{
    PolledRun run;
    PlayPaceHistory h;
    for( int64_t t = phaseMs; t <= 900000; t += pollMs )
    {
        run.consumed = stalledCount( t, firstPresentMs, fpsInt, stalls );
        h.note( run.consumed, t );
        run.state = evaluatePlayStop( run.consumed, required, true, t, safetyMs, playback_frame_range::PlayPaceMode::Gated, h );
        if( run.state != PlayStopState::Continue ) { run.elapsedMs = t; break; }
    }
    return run;
}
}

TEST( PlayPaceRecovery, R16DotDensityCaseRecoveredStallsAreNeverPlayingPace )
{
    const int64_t budget = playSafetyMs( 25.0 );
    const std::vector<Stall> dense = periodicStalls( 1000, 640, 150, 7399 );
    ASSERT_EQ( size_t( 10 ), dense.size() );
    ASSERT_EQ( int64_t( 145 ), stalledCount( 8000, 500, 24, dense ) );
    ASSERT_EQ( int64_t( 1498 ), stalledCount( 64416, 500, 24, dense ) );
    ASSERT_EQ( int64_t( 1499 ), stalledCount( 64417, 500, 24, dense ) );
    // the exact input: Reached at the first 50 ms poll that sees 1499 (74a142ef: PaceTooSlow at 8000)
    const PolledRun run = pollStalledCount( 500, 24, dense, 1499, budget, 50 );
    ASSERT_EQ( int64_t( 145 ), run.consumedAt8s );
    ASSERT_TRUE( run.state == PlayStopState::Reached );
    ASSERT_EQ( int64_t( 64450 ), run.elapsedMs );
    // at the probe: r14's split and r15's cadence threshold are Dot's numbers; the stall-free split casts out all ten
    PlayPaceHistory probe;
    for( int64_t t = 0; t <= 8000; t += 50 ) probe.note( stalledCount( t, 500, 24, dense ), t );
    const PlayPaceHistory::PlayingSplit r14 = probe.playingSplit( 8000 );
    ASSERT_EQ( int64_t( 100 ), r14.thresholdMs );
    ASSERT_EQ( int64_t( 6250 ), r14.playingMs );
    ASSERT_EQ( int64_t( 133 ), r14.playingSteps );
    ASSERT_EQ( int64_t( 104 ), probe.cadenceThresholdMs() );
    ASSERT_EQ( int64_t( 100 ), probe.cadenceSplit( 8000 ).thresholdMs );   // r15 kept r14's split here
    const PlayPaceHistory::PlayingSplit stallFree = probe.stallFreeSplit( 8000 );
    ASSERT_EQ( int64_t( 99 ), stallFree.thresholdMs );    // one below the smallest cast-out bin (100 ms)
    ASSERT_EQ( int64_t( 10 ), stallFree.stallHolds );
    ASSERT_EQ( int64_t( 5650 ), stallFree.playingMs );
    ASSERT_EQ( int64_t( 129 ), stallFree.playingSteps );
    ASSERT_TRUE( stallFree.stallMs <= 10 * 150 );         // never more than really held
    ASSERT_TRUE( PlayPaceHistory::playingSplitTrusted( stallFree ) );
    // consistent: 100 ms > 2 x (5650 + the first step's 50 ms lead + the ten cast-out holds' 500 ms of end gaps) / 129
    ASSERT_TRUE( 100 * 129 > 2 * ( 5650 + 50 + 500 ) );
    ASSERT_TRUE( probe.optimisticFinishMs( 145, 1499, 8000 ) <= 64417.0 );
    ASSERT_FALSE( playback_frame_range::playPaceProjectsPastBudget( 145, 1499, 8000, budget, probe ) );
    // THE BOUND along the trace at every phase: from the probe on, the optimistic finish is never later than the step
    // that really reaches 1499, and every phase is Reached
    for( int64_t phase = 0; phase < 50; ++phase )
    {
        PlayPaceHistory h;
        for( int64_t t = phase; t < 64417; t += 50 )
        {
            const int64_t c = stalledCount( t, 500, 24, dense );
            h.note( c, t );
            if( t >= playback_frame_range::kPaceProbeMs ) ASSERT_TRUE( h.optimisticFinishMs( c, 1499, t ) <= 64417.0 );
        }
        const PolledRun r = pollPhased( 500, 24, dense, 1499, budget, 50, phase );
        ASSERT_TRUE( r.state == PlayStopState::Reached );
        ASSERT_TRUE( r.elapsedMs >= 64417 && r.elapsedMs < 64417 + 50 );
    }
    // r16 re-pass A1 on 215bd10e: the same input observed only from t = 600 (600, 650, ... ms). The first observation
    // already shows a step (c = 3), so the first step's lead gap is unknown; 215bd10e fell back to r14 (6200 ms, 132
    // steps, optimistic 67962.5 ms) and refused at 8000. The bound now starts after the first closed hold.
    {
        PlayPaceHistory late;
        for( int64_t t = 600; t <= 8000; t += 50 ) late.note( stalledCount( t, 500, 24, dense ), t );
        ASSERT_FALSE( late.firstStepLeadKnown );
        ASSERT_EQ( int64_t( 3 ), late.firstStep.consumed );
        const PlayPaceHistory::PlayingSplit lateFree = late.stallFreeSplit( 8000 );
        ASSERT_EQ( int64_t( 10 ), lateFree.stallHolds );
        ASSERT_TRUE( late.optimisticFinishMs( 145, 1499, 8000 ) <= 64417.0 );
        for( int64_t start = 550; start <= 1000; start += 50 )
        {
            const PolledRun r = pollPhased( 500, 24, dense, 1499, budget, 50, start );
            ASSERT_TRUE( r.state == PlayStopState::Reached );
            ASSERT_TRUE( r.elapsedMs >= 64417 && r.elapsedMs < 64417 + 50 );
        }
    }
    // the same stalls never stopping (one every 640 ms to the end: 14 s of stall) cannot finish: refused, typed, before
    // the budget; and the slow controls (20 / 22 fps) with the dense burst are refused at the probe
    const PolledRun forever = pollStalledCount( 500, 24, periodicStalls( 1000, 640, 150, 900000 ), 1499, budget, 50 );
    ASSERT_TRUE( forever.state == PlayStopState::PaceTooSlow );
    ASSERT_TRUE( forever.elapsedMs < budget );
    for( const int64_t fps : { int64_t( 20 ), int64_t( 22 ) } )
    {
        const PolledRun slow = pollStalledCount( 500, fps, dense, 1499, budget, 50 );
        ASSERT_TRUE( slow.state == PlayStopState::PaceTooSlow );
        ASSERT_TRUE( slow.elapsedMs >= playback_frame_range::kPaceProbeMs && slow.elapsedMs < 9000 );
    }
    // a steady engine at any pace and poll (even and uneven) is never split: no stall hold, no stall time
    for( const int64_t fps : { int64_t( 3 ), int64_t( 12 ), int64_t( 20 ), int64_t( 24 ), int64_t( 30 ), int64_t( 60 ) } )
    {
        for( const int schedule : { 10, 16, 33, 50, 125 } )
        {
            PlayPaceHistory steady;
            int64_t last = 0;
            for( int64_t t = 0; t <= 20000; t = ( schedule == 125 ? r14UnevenNext( t ) : t + schedule ) )
            {
                steady.note( stalledCount( t, 0, fps, std::vector<Stall>() ), t );
                last = t;
            }
            const PlayPaceHistory::PlayingSplit st = steady.stallFreeSplit( last );
            ASSERT_EQ( int64_t( 0 ), st.stallHolds );
            ASSERT_EQ( int64_t( 0 ), st.stallMs );
        }
    }
}

// ---------------------------------------------------------------------------------------------------------
// r16: THE GENERATED SWEEP. It checks exactly this sampled grid, not a continuous range: a 24 / 25 / 30 fps conformed run
// (required 1499, safety 65000), first present 250 / 750 / 1500 ms, stalls of 100 / 150 / 200 / 250 / 300 ms every
// 3000 / 1200 / 640 / 400 ms, either a burst that has ended by the probe (from 500 ms after the first present, the last
// ending by 8000 ms) or stalls that never stop, polled every 50 ms at phases 0 / 12 / 25 / 37 / 49 ms: 360 combinations,
// 1800 runs (r17 added the 45 never-stopping 3000 ms combinations the r16 test skipped; about 1.5 s more over the three
// fps, measured standalone). Ground truth: the first ms the count reaches 1499 (feasible = by the budget).
// THE BOUND IT PROVES (docs/playback-clip-length-rule.md): every feasible run is Reached, never before the count really
// reaches 1499, and every infeasible one is refused PLAY_PACE_TOO_SLOW before the budget -- except two pinned classes,
// each refused typed within 200 ms of the probe: (1) the STALL SHARE CAP: a burst whose stalls are more than a third of the time to the
// probe is, at 8 s, the same count as stalls that keep coming (R12ControlsStillEndTypedPaceTooSlow); (2) THE TWO-POLL
// LIMIT: a stall whose frame stays less than three poll gaps (step + stall < 150 ms, i.e. the 100 ms stalls here) can be
// seen by only two polls -- a 50 ms bin, the same sighting as the 60 / 70 ms steps of the uneven engines that must be
// refused at the probe (R15AdversaryA1 jitter controls) -- so it can stay playing pace. A wider grid (every phase 0..49,
// 7 spacings, 5 first presents) is a SEPARATE receipt, not this test: see docs/playback-clip-length-rule.md for its
// command, grid, counts and head.
// ---------------------------------------------------------------------------------------------------------
TEST( PlayPaceRecovery, R16GeneratedSweepEveryFeasibleRunCompletesAndEveryInfeasibleOneIsRefused )
{
    const int64_t budget = playSafetyMs( 25.0 );
    int64_t feasibleReached = 0, infeasibleAtProbe = 0, infeasibleLater = 0, shareCapRefused = 0, twoPollRefused = 0;
    int64_t pinnedReached = 0, pinnedLatestMs = 0, seenPastTheBudget = 0;
    std::vector<int64_t> infeasiblePerFps( 3, 0 );
    for( const bool burst : { true, false } )
    for( size_t fi = 0; fi < 3; ++fi )
    for( const int64_t firstPresent : { int64_t( 250 ), int64_t( 750 ), int64_t( 1500 ) } )
    for( const int64_t len : { int64_t( 100 ), int64_t( 150 ), int64_t( 200 ), int64_t( 250 ), int64_t( 300 ) } )
    for( const int64_t every : { int64_t( 3000 ), int64_t( 1200 ), int64_t( 640 ), int64_t( 400 ) } )
    {
        const int64_t fps = fi == 0 ? 24 : ( fi == 1 ? 25 : 30 );
        const std::vector<Stall> stalls = periodicStalls( firstPresent + 500, every, len, burst ? 8000 : 900000 );
        int64_t reach = 0;
        while( stalledCount( reach, firstPresent, fps, stalls ) < 1499 ) ++reach;
        const bool feasible = reach <= budget;
        int64_t stalledBy8s = 0;
        for( const Stall &s : stalls ) stalledBy8s += std::min<int64_t>( s.forMs, std::max<int64_t>( 0, 8000 - s.atMs ) );
        const bool overShareCap = 2 * stalledBy8s > 8000 - firstPresent - stalledBy8s;
        const bool twoPoll = len * fps + 1000 < 150 * fps;   // step + stall < 3 poll gaps
        if( !feasible ) ++infeasiblePerFps[fi];
        for( const int64_t phase : { int64_t( 0 ), int64_t( 12 ), int64_t( 25 ), int64_t( 37 ), int64_t( 49 ) } )
        {
            const PolledRun r = pollPhased( firstPresent, fps, stalls, 1499, budget, 50, phase );
            if( !feasible )
            {
                ASSERT_TRUE( r.state == PlayStopState::PaceTooSlow );
                ASSERT_TRUE( r.elapsedMs < budget );
                ++( r.elapsedMs < playback_frame_range::kPaceProbeMs + 50 ? infeasibleAtProbe : infeasibleLater );
            }
            else if( r.state == PlayStopState::Reached )
            {
                ASSERT_TRUE( r.elapsedMs >= reach && r.elapsedMs < reach + 50 );
                ++( overShareCap || twoPoll ? pinnedReached : feasibleReached );
            }
            else if( r.state == PlayStopState::SafetyTimeout )
            {
                // r20 (adversary A2 on 657fcd3d): a finish in the last poll gap before the budget, first seen after it. The
                // poll cannot tell it from one just past the budget, so it ends typed, never a pass, and only at that poll.
                ASSERT_TRUE( reach <= budget );
                ASSERT_TRUE( r.elapsedMs > budget );
                ASSERT_TRUE( r.elapsedMs >= reach && r.elapsedMs < reach + 50 );
                ++seenPastTheBudget;
            }
            else
            {
                // only the two pinned classes, and only typed, within 200 ms of the probe
                if( !( overShareCap || twoPoll ) || r.state != PlayStopState::PaceTooSlow
                    || r.elapsedMs >= playback_frame_range::kPaceProbeMs + 200 )
                    std::printf( "  r16 sweep FAIL: burst=%d fps=%lld first=%lld len=%lld every=%lld phase=%lld reach=%lld -> %d at %lld\n",
                                 (int)burst, (long long)fps, (long long)firstPresent, (long long)len, (long long)every,
                                 (long long)phase, (long long)reach, (int)r.state, (long long)r.elapsedMs );
                ASSERT_TRUE( overShareCap || twoPoll );
                ASSERT_TRUE( r.state == PlayStopState::PaceTooSlow );
                ASSERT_TRUE( r.elapsedMs < playback_frame_range::kPaceProbeMs + 200 );   // within 200 ms of the probe
                pinnedLatestMs = std::max( pinnedLatestMs, r.elapsedMs );
                ++( overShareCap ? shareCapRefused : twoPollRefused );
            }
        }
    }
    std::printf( "  r16 sweep: feasible Reached=%lld (+%lld in a pinned class), infeasible refused at the probe=%lld, later=%lld; "
                 "pinned refusals: share cap=%lld, two-poll=%lld, the latest at %lld ms; first seen past the budget=%lld\n",
                 (long long)feasibleReached,
                 (long long)pinnedReached, (long long)infeasibleAtProbe, (long long)infeasibleLater, (long long)shareCapRefused,
                 (long long)twoPollRefused, (long long)pinnedLatestMs, (long long)seenPastTheBudget );
    ASSERT_TRUE( feasibleReached > 0 && infeasibleAtProbe > 0 && infeasibleLater > 0 );
    for( const int64_t n : infeasiblePerFps ) ASSERT_TRUE( n > 0 );   // the spacing reaches truly infeasible at every fps
}

TEST( LookAssistSettle, ASecondSettleNeverAsksForAnotherPlayBecauseTheProcessAdmitsExactlyOne )
{
    using playback_frame_range::lookAssistSettleNeedsOwnPlay;
    ASSERT_TRUE( lookAssistSettleNeedsOwnPlay( 0 ) );          // the load settle: it owns the one Play
    ASSERT_FALSE( lookAssistSettleNeedsOwnPlay( 1 ) );         // the recheck settle after the off/on toggle
    ASSERT_FALSE( lookAssistSettleNeedsOwnPlay( 2 ) );
    // The ledger agrees: a second admitted Play is REPLAY_REFUSED, so asking for one would be exit 14 every time.
    playback_frame_range::ProgrammaticPlayLedger ledger;
    const PlayableWindowVerdict ok = evaluatePlayableWindow( 0, 1, 720, 720, 24.0, 20.0 );
    ASSERT_TRUE( ledger.admit( ok ) );
    ASSERT_FALSE( ledger.admit( ok ) );
    ASSERT_EQ( std::string( "REPLAY_REFUSED" ), std::string( ledger.lastRefusalReason ) );
    ASSERT_FALSE( lookAssistSettleNeedsOwnPlay( ledger.admitted ) );
}

// sol r2 BLOCKER, reproduced: a persisted fpsOverride=12 on a 24 fps, 720-frame clip.
TEST( SourceFrameEngine, SolR2ReproTheOldWallClockRuleStopsAtTwentySecondsAfterTenSecondsOfFootage )
{
    const int64_t required = requiredSourceFrames( 24.0, 20.0 );
    const EngineRun old = runEngine( 0, 1, 720, 12.0, required, playSafetyMs( 20.0 ), 20000 );
    ASSERT_EQ( 20000, old.elapsedMs );
    ASSERT_TRUE( old.consumed < required );                    // ~10 s of source footage ...
    ASSERT_TRUE( old.consumed >= 240 && old.consumed <= 242 ); // ... 240 frames at 12 fps, not 480
    // ... and the pre-ENFORCE-3 verdict (a wall-clock hold) called that a pass; the oracle must not.
    ASSERT_FALSE( old.consumed >= required );
}

TEST( SourceFrameEngine, TheSameRunUnderTheNewRuleIsRefusedBeforePlayAtTheEnginesRealPace )
{
    // Admission at the engine's actual pace: 479 further frames at 8 fps need 59.9 s of wall clock, and the
    // caller's budget for a 20 s request is 55 s (r2: requested / 0.5 + 15 s) -> refused BEFORE Play, typed.
    const PlayableWindowVerdict v = evaluatePlayableWindow( 0, 1, 720, 720, 24.0, 20.0, 20.0, true, 8.0 );
    ASSERT_FALSE( v.ok );
    ASSERT_EQ( std::string( "PLAY_PACE_TOO_SLOW" ), std::string( v.reason ) );
    ASSERT_EQ( std::string( "pace" ), std::string( v.scope ) );
    ASSERT_EQ( 480, v.requiredFrames );
    ASSERT_TRUE( v.wallNeededSeconds > v.wallBudgetSeconds );
    // The 24 s request of the repro (--seconds 24) is refused for the same reason.
    ASSERT_FALSE( evaluatePlayableWindow( 0, 1, 720, 720, 24.0, 24.0, 20.0, true, 8.0 ).ok );
    // Exactly the minimum sustained pace (half of native) is admitted -- and must then consume all 480 frames.
    ASSERT_TRUE( evaluatePlayableWindow( 0, 1, 720, 720, 24.0, 20.0, 20.0, true, 12.0 ).ok );
}

TEST( SourceFrameEngine, ASlowPaceThatStillFitsTheBudgetIsAdmittedAndMustConsumeEverySourceFrame )
{
    // 20 fps pace on a 24 fps clip: 479 steps take 23.95 s <= 35 s: admitted, and the run only ends once the
    // 480 source frames were consumed -- 24 s of wall clock, not 20.
    ASSERT_TRUE( evaluatePlayableWindow( 0, 1, 720, 720, 24.0, 20.0, 20.0, true, 20.0 ).ok );
    const EngineRun run = runEngine( 0, 1, 720, 20.0, 480, playSafetyMs( 20.0 ) );
    ASSERT_TRUE( run.state == PlayStopState::Reached );
    ASSERT_TRUE( run.consumed >= 480 );
    ASSERT_TRUE( run.elapsedMs > 20000 );                      // a wall-clock-only stop at 20 s would have been early
    ASSERT_FALSE( run.wrapped );
}

TEST( SourceFrameEngine, AFasterPaceConsumesTheSourceFramesSoonerAndStillStopsOnConsumption )
{
    ASSERT_TRUE( evaluatePlayableWindow( 0, 1, 720, 720, 24.0, 20.0, 20.0, true, 60.0 ).ok );
    const EngineRun run = runEngine( 0, 1, 720, 60.0, 480, playSafetyMs( 20.0 ) );
    ASSERT_TRUE( run.state == PlayStopState::Reached );
    ASSERT_TRUE( run.consumed >= 480 );
    ASSERT_TRUE( run.elapsedMs < 20000 );
}

TEST( SourceFrameEngine, ARunAtNativePaceConsumesExactlyTheRequirementInAboutTwentySeconds )
{
    const EngineRun run = runEngine( 0, 1, 720, 24.0, 480, playSafetyMs( 20.0 ) );
    ASSERT_TRUE( run.state == PlayStopState::Reached );
    ASSERT_TRUE( run.consumed >= 480 && run.consumed <= 483 );
    ASSERT_TRUE( run.elapsedMs >= 19900 && run.elapsedMs <= 20200 );
}

TEST( SourceFrameEngine, AWindowOfExactlyTheRequirementIsReachedOnTheFrameTheEngineStops )
{
    // 480 frames from frame 0 -> the engine clamps on frame 479 (cutOut-1) having consumed all 480.
    ASSERT_TRUE( evaluatePlayableWindow( 0, 1, 480, 720, 24.0, 20.0, 20.0, true, 24.0 ).ok );
    const EngineRun run = runEngine( 0, 1, 480, 24.0, 480, playSafetyMs( 20.0 ) );
    ASSERT_TRUE( run.state == PlayStopState::Reached );
    ASSERT_EQ( 480, run.consumed );
}

TEST( SourceFrameEngine, ARangeEndingBeforeTheRequirementEndsEarlyNeverAsAPass )
{
    // Whatever the admission said, an engine that runs out of range first is EndedEarly (typed), not Reached.
    const EngineRun run = runEngine( 0, 1, 300, 24.0, 480, playSafetyMs( 20.0 ) );
    ASSERT_TRUE( run.state == PlayStopState::EndedEarly );
    ASSERT_TRUE( run.consumed < 480 );
}

TEST( SourceFrameEngine, ALoopingEngineNeverReachesTheRequirementByReplayingFootage )
{
    // Loop on a 100-frame range: the position wraps, the counter ignores the replayed footage, so 480 is never
    // consumed -- the run ends typed (PLAY_PACE_TOO_SLOW once the projection is doomed, else the safety timeout),
    // never Reached, and the wrap is visible.
    const EngineRun run = runEngine( 0, 1, 100, 24.0, 480, playSafetyMs( 20.0 ), 0, true );
    ASSERT_TRUE( run.state == PlayStopState::SafetyTimeout || run.state == PlayStopState::PaceTooSlow );
    ASSERT_FALSE( run.state == PlayStopState::Reached );
    ASSERT_TRUE( run.consumed <= 100 );
    ASSERT_TRUE( run.wrapped );
}

TEST( SourceFrameAdmission, TheWindowIsMeasuredInSourceFramesAtTheNativeFps )
{
    // 479 playable frames is one short of ceil(20 x 24); 480 is admitted. (Same answer as the seconds test,
    // but now stated in the unit the engine counts.)
    PlayableWindowVerdict v = evaluatePlayableWindow( 0, 1, 479, 720, 24.0, 20.0 );
    ASSERT_FALSE( v.ok );
    ASSERT_EQ( 480, v.requiredFrames );
    ASSERT_EQ( 479, v.playableFrames );
    v = evaluatePlayableWindow( 0, 1, 480, 720, 24.0, 20.0 );
    ASSERT_TRUE( v.ok );
    ASSERT_EQ( 480, v.requiredFrames );
    // A 24 s request needs 576 frames, whatever the floor.
    ASSERT_EQ( 576, evaluatePlayableWindow( 0, 1, 720, 720, 24.0, 24.0 ).requiredFrames );
    ASSERT_FALSE( evaluatePlayableWindow( 0, 1, 575, 720, 24.0, 24.0 ).ok );
    ASSERT_TRUE( evaluatePlayableWindow( 0, 1, 576, 720, 24.0, 24.0 ).ok );
}

TEST( SourceFrameAdmission, ADefaultPaceMeansTheNativeFpsAndAZeroPaceFailsClosed )
{
    ASSERT_TRUE( evaluatePlayableWindow( 0, 1, 720, 720, 24.0, 20.0 ).ok );                       // pace defaults to native
    const PlayableWindowVerdict v = evaluatePlayableWindow( 0, 1, 720, 720, 24.0, 20.0, 20.0, true, -1.0 );
    ASSERT_FALSE( v.ok );                                                                          // an unusable pace
    ASSERT_EQ( std::string( "PLAY_PACE_TOO_SLOW" ), std::string( v.reason ) );
}

using playback_frame_range::AutomationVerdictLatch;

// ENFORCE-4 (fable/sol r2 blocker: an autoplay closed mid-Play exited 0): the hook's exit verdict is a LATCH that is
// armed FAILING the moment an automation Play is requested and cleared only by consumption (Reached).
TEST( AutomationVerdictLatch, AnUnarmedLatchIsExitZeroBecauseNoAutomationPlayWasRequested )
{
    const AutomationVerdictLatch latch;
    ASSERT_EQ( 0, latch.exitCode() );
    ASSERT_FALSE( latch.pending() );
}

TEST( AutomationVerdictLatch, ARequestedPlayThatIsNeverResolvedExitsFailingNotZero )
{
    // The app is closed (closeEvent -> quit) before the poll timer resolves anything: still 14.
    AutomationVerdictLatch latch;
    latch.armPending();
    ASSERT_EQ( 14, latch.exitCode() );
    ASSERT_TRUE( latch.pending() );
}

TEST( AutomationVerdictLatch, OnlyReachedClearsTheLatch )
{
    for( PlayStopState state : { PlayStopState::Continue, PlayStopState::EndedEarly, PlayStopState::SafetyTimeout,
                                 PlayStopState::PaceTooSlow } )
    {
        AutomationVerdictLatch latch;
        latch.armPending();
        latch.resolve( state );
        ASSERT_EQ( 14, latch.exitCode() );
    }
    AutomationVerdictLatch reached;
    reached.armPending();
    reached.resolve( PlayStopState::Reached );
    ASSERT_EQ( 0, reached.exitCode() );
    ASSERT_FALSE( reached.pending() );
}

TEST( AutomationVerdictLatch, ARefusalAndALateRearmBothFailClosed )
{
    AutomationVerdictLatch refused;
    refused.armPending();
    refused.fail();
    ASSERT_EQ( 14, refused.exitCode() );
    // A resolved-Reached latch that is armed again (a second automation Play) is failing again until it resolves.
    AutomationVerdictLatch again;
    again.armPending();
    again.resolve( PlayStopState::Reached );
    again.armPending();
    ASSERT_EQ( 14, again.exitCode() );
}

TEST( AutomationVerdictLatch, ARefusalAloneFailsAnUnarmedLatch )
{
    // The refusal path must stand on its own: fail() is what the hook calls when programmaticPlay refuses, and it must
    // leave the process failing whether or not armPending() ran first.
    AutomationVerdictLatch latch;
    latch.fail();
    ASSERT_EQ( 14, latch.exitCode() );
    ASSERT_TRUE( latch.pending() );
}

TEST( AutomationVerdictLatch, ArmedIsStickyAndSurvivesAReachedVerdict )
{
    // r2 (fable H3): closeEvent skips the save-session prompt for an automation run, so "armed" must outlive the
    // verdict: a Reached latch is no longer pending, but the process was still an automation run.
    AutomationVerdictLatch latch;
    ASSERT_FALSE( latch.armed() );
    latch.armPending();
    ASSERT_TRUE( latch.armed() );
    latch.resolve( PlayStopState::Reached );
    ASSERT_FALSE( latch.pending() );
    ASSERT_TRUE( latch.armed() );
}

TEST( AutomationVerdictLatch, ARefusalAloneArmsTheLatch )
{
    AutomationVerdictLatch latch;
    latch.fail();
    ASSERT_TRUE( latch.armed() );
    ASSERT_TRUE( latch.pending() );
}

TEST( RunNonce, AValidNonceIsEchoedVerbatim )
{
    ASSERT_EQ( std::string( "n0123456789abcdef0123456789abcdef" ),
               playback_frame_range::sanitizeRunNonce( "n0123456789abcdef0123456789abcdef" ) );
    ASSERT_EQ( std::string( "ABCdef12" ), playback_frame_range::sanitizeRunNonce( "ABCdef12" ) );                 // the 8-char floor
}

TEST( RunNonce, UnsetOrMalformedIsTheNoNonceToken )
{
    // A launcher never generates "none", so a receipt from an app that was not handed (or mangled) the nonce can never
    // match one.
    const std::string none = playback_frame_range::noRunNonce();
    ASSERT_EQ( std::string( "none" ), none );
    ASSERT_EQ( none, playback_frame_range::sanitizeRunNonce( nullptr ) );
    ASSERT_EQ( none, playback_frame_range::sanitizeRunNonce( "" ) );
    ASSERT_EQ( none, playback_frame_range::sanitizeRunNonce( "short" ) );                                         // < 8
    ASSERT_EQ( none, playback_frame_range::sanitizeRunNonce( std::string( 65, 'a' ).c_str() ) );                  // > 64
    ASSERT_EQ( none, playback_frame_range::sanitizeRunNonce( "has space in it" ) );                               // would split the log line
    ASSERT_EQ( none, playback_frame_range::sanitizeRunNonce( "quote\"injection12" ) );                            // would break the JSON
    ASSERT_EQ( none, playback_frame_range::sanitizeRunNonce( "key=value12345678" ) );                             // would forge a log field
    ASSERT_EQ( std::string( 64, 'a' ), playback_frame_range::sanitizeRunNonce( std::string( 64, 'a' ).c_str() ) ); // the 64-char ceiling
}

// ---------------------------------------------------------------------------------------------------------
// CPU-LOOK-LEG-PACE-ABORT-1: a CPU-backend leg's pace is MEASURED and INFORMATIONAL. The in-Play pace probe never aborts
// it; the wall budget is the CPU ceiling (requested / kCpuInformationalMinPaceFraction + margin) and running into it is
// the typed PLAY_SAFETY_TIMEOUT. A gated (CUDA / interactive-automation) run is byte-for-byte what it was.
// ---------------------------------------------------------------------------------------------------------
namespace
{
using playback_frame_range::PlayPaceMode;
}

TEST( CpuPaceInformational, TheDefaultModeIsGatedAndTheGatedBudgetIsUnchanged )
{
    ASSERT_TRUE( playback_frame_range::playPaceModeFromEnvironmentValue( nullptr ) == PlayPaceMode::Gated );
    ASSERT_TRUE( playback_frame_range::playPaceModeFromEnvironmentValue( "" ) == PlayPaceMode::Gated );
    ASSERT_TRUE( playback_frame_range::playPaceModeFromEnvironmentValue( "gated" ) == PlayPaceMode::Gated );
    // Anything but the exact word fails closed to the gate (a typo never switches the gate off).
    ASSERT_TRUE( playback_frame_range::playPaceModeFromEnvironmentValue( "Informational" ) == PlayPaceMode::Gated );
    ASSERT_TRUE( playback_frame_range::playPaceModeFromEnvironmentValue( "informational " ) == PlayPaceMode::Gated );
    ASSERT_TRUE( playback_frame_range::playPaceModeFromEnvironmentValue( "informational" ) == PlayPaceMode::MeasuredInformational );
    ASSERT_EQ( 65000, playSafetyMs( 25.0 ) );
    ASSERT_EQ( 65000, playSafetyMs( 25.0, PlayPaceMode::Gated ) );
}

TEST( CpuPaceInformational, TheCpuCeilingIsStatedAndBoundedAndAboveTheGatedBudget )
{
    // 25 s of footage / (1/30) + 15 s = 765 s (12.75 min): the one hard ceiling of a CPU leg.
    ASSERT_EQ( 765000, playSafetyMs( 25.0, PlayPaceMode::MeasuredInformational ) );
    ASSERT_TRUE( playSafetyMs( 25.0, PlayPaceMode::MeasuredInformational ) > playSafetyMs( 25.0 ) );
    ASSERT_EQ( 615000, playSafetyMs( 20.0, PlayPaceMode::MeasuredInformational ) );
}

TEST( CpuPaceInformational, ACpuRunAtFourFpsIsNotAbortedByThePaceProbeAndGetsToTheRequirement )
{
    // 600 source frames at 4 fps = 150 s: the gated budget (65 s) would have ended it at 8 s as PLAY_PACE_TOO_SLOW.
    const int64_t gated = playSafetyMs( 25.0 );
    ASSERT_TRUE( evaluatePlayStop( 34, 600, true, 8050, gated ) == PlayStopState::PaceTooSlow );   // the 10/3 UM evidence
    const int64_t cpu = playSafetyMs( 25.0, PlayPaceMode::MeasuredInformational );
    ASSERT_TRUE( evaluatePlayStop( 34, 600, true, 8050, cpu, PlayPaceMode::MeasuredInformational ) == PlayStopState::Continue );
    const EngineRun run = runEngine( 0, 1, 720, 4.0, 600, cpu, 0, false, PlayPaceMode::MeasuredInformational );
    ASSERT_TRUE( run.state == PlayStopState::Reached );
    ASSERT_TRUE( run.consumed >= 600 );
    ASSERT_TRUE( run.elapsedMs > 140000 && run.elapsedMs < 160000 );
    ASSERT_FALSE( run.wrapped );
}

TEST( CpuPaceInformational, TheSameRunUnderTheGatedModeStillAbortsExactlyAsBefore )
{
    const int64_t gated = playSafetyMs( 25.0 );
    const EngineRun run = runEngine( 0, 1, 720, 4.0, 600, gated );
    ASSERT_TRUE( run.state == PlayStopState::PaceTooSlow );
    ASSERT_TRUE( run.elapsedMs >= playback_frame_range::kPaceProbeMs && run.elapsedMs < 9000 );
    ASSERT_TRUE( run.consumed < 600 );
}

TEST( CpuPaceInformational, ACpuRunBelowTheCeilingPaceEndsWithTheTypedSafetyTimeoutNeverAHang )
{
    // 0.5 fps: 600 frames would need 1200 s, past the 765 s ceiling -> PLAY_SAFETY_TIMEOUT at the ceiling, never Reached.
    const int64_t cpu = playSafetyMs( 25.0, PlayPaceMode::MeasuredInformational );
    const EngineRun run = runEngine( 0, 1, 720, 0.5, 600, cpu, 0, false, PlayPaceMode::MeasuredInformational );
    ASSERT_TRUE( run.state == PlayStopState::SafetyTimeout );
    ASSERT_EQ( cpu, run.elapsedMs );
    ASSERT_TRUE( run.consumed < 600 );
    ASSERT_EQ( std::string( "PLAY_SAFETY_TIMEOUT" ),
               std::string( playback_frame_range::playStopFailureReason( run.state ) ) );
    // A pace just under the ceiling (0.9 fps -> 667 s) still finishes.
    const EngineRun slow = runEngine( 0, 1, 720, 0.9, 600, cpu, 0, false, PlayPaceMode::MeasuredInformational );
    ASSERT_TRUE( slow.state == PlayStopState::Reached );
}

TEST( CpuPaceInformational, TheInformationalModeNeverRelaxesTheOtherEndsOfTheRun )
{
    const int64_t cpu = playSafetyMs( 25.0, PlayPaceMode::MeasuredInformational );
    // A Play that ended first is still EndedEarly, Reached still wins, the wall ceiling still times out.
    ASSERT_TRUE( evaluatePlayStop( 100, 600, false, 5000, cpu, PlayPaceMode::MeasuredInformational ) == PlayStopState::EndedEarly );
    ASSERT_TRUE( evaluatePlayStop( 600, 600, true, 5000, cpu, PlayPaceMode::MeasuredInformational ) == PlayStopState::Reached );
    ASSERT_TRUE( evaluatePlayStop( 100, 600, true, cpu, cpu, PlayPaceMode::MeasuredInformational ) == PlayStopState::SafetyTimeout );
    // A loop never reaches the requirement by replaying footage, in either mode.
    const EngineRun loop = runEngine( 0, 1, 100, 24.0, 600, cpu, 0, true, PlayPaceMode::MeasuredInformational );
    ASSERT_FALSE( loop.state == PlayStopState::Reached );
    ASSERT_TRUE( loop.consumed <= 100 );
    ASSERT_TRUE( loop.wrapped );
    // required <= 0 can never be reached.
    ASSERT_FALSE( evaluatePlayStop( 5, 0, true, 100, cpu, PlayPaceMode::MeasuredInformational ) == PlayStopState::Reached );
}

TEST( CpuPaceInformational, TheMeasuredPaceIsFramesAdvancedOverPlayWallClockAndFailsClosedToZero )
{
    // 34 frames consumed = 33 steps in 8.05 s.
    ASSERT_TRUE( std::abs( playback_frame_range::measuredPaceFps( 34, 8050 ) - 33.0 / 8.05 ) < 1e-9 );
    ASSERT_EQ( 0.0, playback_frame_range::measuredPaceFps( 1, 8050 ) );
    ASSERT_EQ( 0.0, playback_frame_range::measuredPaceFps( 0, 8050 ) );
    ASSERT_EQ( 0.0, playback_frame_range::measuredPaceFps( 34, 0 ) );
}

TEST( CpuPaceInformational, AdmissionUsesTheModeBudgetAndStillRefusesAnUnusablePace )
{
    // Nominal pace 24 fps is admitted in both modes; the verdict reports the budget of ITS mode.
    PlayableWindowVerdict g = evaluatePlayableWindow( 0, 1, 720, 720, 24.0, 25.0 );
    ASSERT_TRUE( g.ok );
    ASSERT_EQ( 65.0, g.wallBudgetSeconds );
    PlayableWindowVerdict c = evaluatePlayableWindow( 0, 1, 720, 720, 24.0, 25.0, 20.0, true,
                                                      playback_frame_range::kPaceIsNative, PlayPaceMode::MeasuredInformational );
    ASSERT_TRUE( c.ok );
    ASSERT_EQ( 765.0, c.wallBudgetSeconds );
    // A nominal pace of 5 fps needs 120 s: refused under the gate, admitted under the CPU ceiling.
    ASSERT_FALSE( evaluatePlayableWindow( 0, 1, 720, 720, 24.0, 25.0, 20.0, true, 5.0 ).ok );
    ASSERT_TRUE( evaluatePlayableWindow( 0, 1, 720, 720, 24.0, 25.0, 20.0, true, 5.0, PlayPaceMode::MeasuredInformational ).ok );
    // An unusable pace (<= 0) and a nominal pace past the CPU ceiling still fail closed with the typed reason.
    const PlayableWindowVerdict z = evaluatePlayableWindow( 0, 1, 720, 720, 24.0, 25.0, 20.0, true, -1.0, PlayPaceMode::MeasuredInformational );
    ASSERT_FALSE( z.ok );
    ASSERT_EQ( std::string( "PLAY_PACE_TOO_SLOW" ), std::string( z.reason ) );
    ASSERT_FALSE( evaluatePlayableWindow( 0, 1, 720, 720, 24.0, 25.0, 20.0, true, 0.5, PlayPaceMode::MeasuredInformational ).ok );
}

// CONTACT-SHEET-SEEK-FRAME-LIST-APP-1: --contact-sheet-seek-frames <list>. The parser accepts only
// ^[0-9]{1,9}(,[0-9]{1,9})*$, strictly ascending, 1..60 items, exactly --contact-sheet-frames of them.
namespace {
std::string seekListToken( const std::string &text, int expectedCount, std::vector<int> *frames = nullptr )
{
    std::vector<int> parsed{ 999 };
    std::string token = "UNSET";
    const bool ok = playback_frame_range::parseContactSheetSeekFrameList( text, expectedCount, &parsed, &token );
    if( frames ) *frames = parsed;
    if( ok ) return token.empty() ? std::string( "OK" ) : std::string( "OK_WITH_TOKEN:" ) + token;
    return token;
}
}

TEST( ContactSheetSeekFrameList, AStrictlyAscendingListOfTheDeclaredCountParsesInOrder )
{
    std::vector<int> frames;
    ASSERT_EQ( std::string( "OK" ), seekListToken( "50,150,250,350,450,550", 6, &frames ) );
    ASSERT_TRUE( frames == std::vector<int>( { 50, 150, 250, 350, 450, 550 } ) );
    ASSERT_EQ( std::string( "OK" ), seekListToken( "0", 1, &frames ) );
    ASSERT_TRUE( frames == std::vector<int>( { 0 } ) );
    // Nine digits is the widest accepted item; leading zeros are digits and parse as the number.
    ASSERT_EQ( std::string( "OK" ), seekListToken( "007,999999999", 2, &frames ) );
    ASSERT_TRUE( frames == std::vector<int>( { 7, 999999999 } ) );
}

TEST( ContactSheetSeekFrameList, EveryMalformedSpellingIsRefusedAsSyntax )
{
    for( const char *text : { "", "50,,150", " 50", "-1", "+5", "1e3", "50,150,", "1234567890",
                              ",50", "50 ,150", "50;150", "0x10", "5.0", "50,150\n" } )
    {
        ASSERT_EQ( std::string( "SEEK_FRAMES_SYNTAX" ), seekListToken( text, 1 ) );
    }
}

TEST( ContactSheetSeekFrameList, ADescendingOrRepeatedFrameIsRefused )
{
    ASSERT_EQ( std::string( "SEEK_FRAMES_NOT_ASCENDING" ), seekListToken( "150,50", 2 ) );
    ASSERT_EQ( std::string( "SEEK_FRAMES_NOT_ASCENDING" ), seekListToken( "50,50", 2 ) );
    ASSERT_EQ( std::string( "SEEK_FRAMES_NOT_ASCENDING" ), seekListToken( "1,2,3,3,4,5", 6 ) );
}

TEST( ContactSheetSeekFrameList, MoreThanSixtyItemsOrAWrongCountIsRefused )
{
    std::string sixtyOne;
    std::string sixty;
    for( int i = 0; i < 61; ++i )
    {
        if( i > 0 ) sixtyOne += ",";
        sixtyOne += std::to_string( i * 10 );
        if( i < 60 )
        {
            if( i > 0 ) sixty += ",";
            sixty += std::to_string( i * 10 );
        }
    }
    ASSERT_EQ( std::string( "SEEK_FRAMES_TOO_MANY" ), seekListToken( sixtyOne, 61 ) );
    ASSERT_EQ( std::string( "SEEK_FRAMES_TOO_MANY" ), seekListToken( sixtyOne, 60 ) );
    ASSERT_EQ( std::string( "OK" ), seekListToken( sixty, 60 ) );
    ASSERT_EQ( std::string( "SEEK_FRAMES_COUNT_MISMATCH" ), seekListToken( "50,150,250,350,450", 6 ) );
    ASSERT_EQ( std::string( "SEEK_FRAMES_COUNT_MISMATCH" ), seekListToken( "50,150,250,350,450,550,650", 6 ) );
}

TEST( ContactSheetSeekFrameList, ARefusalLeavesNoPartialList )
{
    std::vector<int> frames;
    ASSERT_EQ( std::string( "SEEK_FRAMES_NOT_ASCENDING" ), seekListToken( "50,150,100", 3, &frames ) );
    ASSERT_TRUE( frames.empty() );
}

TEST( ContactSheetSeekFrameList, AStillIsHonouredOnlyWhenItSettledOnAValidPresentOfTheRequestedFrame )
{
    using playback_frame_range::contactSheetSeekFrameHonoured;
    ASSERT_TRUE( contactSheetSeekFrameHonoured( 150, true, true, 150 ) );
    ASSERT_FALSE( contactSheetSeekFrameHonoured( 150, false, true, 150 ) );   // never settled
    ASSERT_FALSE( contactSheetSeekFrameHonoured( 150, true, false, 150 ) );   // no presented frame on record
    ASSERT_FALSE( contactSheetSeekFrameHonoured( 150, true, true, 149 ) );    // a different frame is on screen
    ASSERT_FALSE( contactSheetSeekFrameHonoured( 550, true, true, 549 ) );    // the clamp to the last frame
}

TEST( ContactSheetSeekFrameList, AListStillsImageMustComeFromTheSurfaceThatPresentedTheFrame )
{
    // Adversary A1 (r1 pass on 7e252640): a minimized GL window refuses its framebuffer readback and the
    // capture fell through to an unrelated pixmap / hidden viewport that was then saved as frame_honoured=true.
    // r2: every source is certified by ITS OWN surface's presentation serial for the request on record (the
    // GL window readback serial, the widget's paintedSerialFor after the grab, the pixmap's own serial), never
    // by texture/recon flags.
    using playback_frame_range::contactSheetSeekStillImageTied;
    // GL window: only its own framebuffer readback of THIS request's present counts.
    ASSERT_TRUE( contactSheetSeekStillImageTied( true, "gl_window_framebuffer_readback", true, 41, 41 ) );
    ASSERT_FALSE( contactSheetSeekStillImageTied( true, "app_internal_presented_pixmap", true, 41, 41 ) );    // r1 A1 input
    ASSERT_FALSE( contactSheetSeekStillImageTied( true, "app_internal_viewport_grab", true, 41, 41 ) );
    ASSERT_FALSE( contactSheetSeekStillImageTied( true, "app_internal_gl_viewport_grab", true, 41, 41 ) );
    ASSERT_FALSE( contactSheetSeekStillImageTied( true, "gl_window_framebuffer_readback", true, 40, 41 ) );  // an older present
    ASSERT_FALSE( contactSheetSeekStillImageTied( true, "gl_window_framebuffer_readback", false, 41, 41 ) ); // no serial to prove it
    // In-widget viewport: its grab counts only when the paint that grab ran drew THIS request's serial.
    ASSERT_TRUE( contactSheetSeekStillImageTied( false, "app_internal_gl_viewport_grab", true, 41, 41 ) );
    ASSERT_FALSE( contactSheetSeekStillImageTied( false, "app_internal_gl_viewport_grab", true, 40, 41 ) );
    ASSERT_FALSE( contactSheetSeekStillImageTied( false, "app_internal_gl_viewport_grab", false, 0, 41 ) );
    // CPU-presented pixmap: only when the pixmap was set FOR this request.
    ASSERT_TRUE( contactSheetSeekStillImageTied( false, "app_internal_presented_pixmap", true, 41, 41 ) );
    // The plain viewport fallback carries no frame identity: never certified.
    ASSERT_FALSE( contactSheetSeekStillImageTied( false, "app_internal_viewport_grab", true, 41, 41 ) );
    // No request on record: nothing can be proved.
    ASSERT_FALSE( contactSheetSeekStillImageTied( false, "app_internal_presented_pixmap", true, 0, 0 ) );
}

TEST( ContactSheetSeekFrameList, AWidgetSubmittedFrameWithItsPaintWithheldNeverCertifiesTheOlderFallbackPixmap )
{
    // r2 (adversary A1 on ea772731, Dot 6553359245/6553493773): request 41 was accepted by the widget viewport
    // (presentImage succeeded, so the pixmap was neither updated nor re-serialled), the widget never painted
    // (minimized), so both texture flags read false and the chain grabbed the OLDER fallback pixmap (set for
    // request 40). That still must be refused with a typed reason, never image_tied=true.
    using playback_frame_range::contactSheetSeekStillImageTied;
    using playback_frame_range::contactSheetSeekStillUntiedReason;
    const uint64_t pixmapSerial = 40;   // m_graphicsItemPresentedSerial: the last frame the pixmap itself received
    const uint64_t requestSerial = 41;  // m_lastPresentedRequestSerial: the requested frame, submitted to the widget
    ASSERT_FALSE( contactSheetSeekStillImageTied( false, "app_internal_presented_pixmap", true, pixmapSerial, requestSerial ) );
    ASSERT_EQ( std::string( "SURFACE_SERIAL_STALE" ),
               contactSheetSeekStillUntiedReason( false, "app_internal_presented_pixmap", true, pixmapSerial, requestSerial ) );
    // The other refusals are typed too; a certified still has no reason.
    ASSERT_EQ( std::string( "SURFACE_SERIAL_UNKNOWN" ),
               contactSheetSeekStillUntiedReason( false, "app_internal_gl_viewport_grab", false, 0, requestSerial ) );
    ASSERT_EQ( std::string( "SURFACE_NOT_PRESENTER" ),
               contactSheetSeekStillUntiedReason( false, "app_internal_viewport_grab", true, requestSerial, requestSerial ) );
    ASSERT_EQ( std::string( "SURFACE_NOT_PRESENTER" ),
               contactSheetSeekStillUntiedReason( true, "app_internal_presented_pixmap", true, requestSerial, requestSerial ) );
    ASSERT_EQ( std::string(), contactSheetSeekStillUntiedReason( false, "app_internal_presented_pixmap", true, 41, 41 ) );
}

TEST( ContactSheetSeekFrameList, TheFirstFramePastTheClipIsNamedBeforeAnyPlay )
{
    using playback_frame_range::firstContactSheetSeekFrameOutOfRange;
    ASSERT_EQ( -1, firstContactSheetSeekFrameOutOfRange( { 50, 150, 549 }, 550 ) );
    ASSERT_EQ( -1, firstContactSheetSeekFrameOutOfRange( { 50, 150, 550 }, 551 ) );
    ASSERT_EQ( 550, firstContactSheetSeekFrameOutOfRange( { 50, 150, 550 }, 550 ) );
    ASSERT_EQ( 550, firstContactSheetSeekFrameOutOfRange( { 50, 550, 650 }, 550 ) );
    // A clip of fewer than two frames cannot be seeked at all (seekAndSettleLoadedClip refuses it).
    ASSERT_EQ( 0, firstContactSheetSeekFrameOutOfRange( { 0 }, 1 ) );
    ASSERT_EQ( 3, firstContactSheetSeekFrameOutOfRange( { 3, 4 }, 0 ) );
    ASSERT_EQ( -1, firstContactSheetSeekFrameOutOfRange( {}, 0 ) );
}

// r20 (adversary A1 on 657fcd3d): native 60 fps, conform off, 2000 frames, requested 25 s, required 1500, budget 65000, Gated,
// polled every 50 ms from 0 (note, then decide). The count sits at 2 until 4000 ms, runs at 60 fps to 5000 ms, holds at 62 until
// 7000 ms, and runs at 60 fps from there. The stretch 4000..8000 ms proves 120 steps in 4000 ms, 30 fps, projecting 53933.333 ms.
// The window kept only the newest anchor at least 3 s back (the count 61 last seen at 4950 ms, 20.66 fps), so the probe projected
// past the budget and refused a run that reaches 1500 at 30966.667 ms. The pace is over ANY stretch of at least 3 s.
namespace
{
int64_t r20A1Count( int64_t t )
{
    if( t < 17 ) return 1;
    if( t < 4000 ) return 2;
    if( t < 5000 ) return 2 + ( t - 4000 ) * 60 / 1000;
    if( t < 7000 ) return 62;
    return 62 + ( t - 7000 ) * 60 / 1000;
}
}

TEST( PlayPaceRecovery, R20AdversaryA1ThePaceProbeReadsAnyStretchOfAtLeastThreeSeconds )
{
    PlayPaceHistory h;
    PlayStopState state = PlayStopState::Continue;
    int64_t t = 0;
    for( ; t <= 900000; t += 50 )
    {
        h.note( r20A1Count( t ), t );
        state = evaluatePlayStop( r20A1Count( t ), 1500, true, t, 65000, playback_frame_range::PlayPaceMode::Gated, h );
        if( t == 8000 )
        {
            ASSERT_EQ( int64_t( 122 ), r20A1Count( t ) );
            ASSERT_NEAR( 0.03, h.bestWindowPace, 1e-9 );
            ASSERT_TRUE( state == PlayStopState::Continue );
        }
        if( state != PlayStopState::Continue ) break;
    }
    ASSERT_TRUE( state == PlayStopState::Reached );
    ASSERT_EQ( int64_t( 31000 ), t );
    // the stretch is anchored at a LAST sighting, so the stall inside it still counts against it: a steady 20 fps run is not lifted
    PlayPaceHistory slow;
    PlayStopState slowState = PlayStopState::Continue;
    for( t = 0; t <= 900000; t += 50 )
    {
        const int64_t c = 1 + t * 20 / 1000;
        slow.note( c, t );
        slowState = evaluatePlayStop( c, 1500, true, t, 65000, playback_frame_range::PlayPaceMode::Gated, slow );
        if( slowState != PlayStopState::Continue ) break;
    }
    ASSERT_TRUE( slowState == PlayStopState::PaceTooSlow );
    ASSERT_EQ( int64_t( 8000 ), t );
}

// r20 (adversary A2 on 657fcd3d): native 59.94 fps, conform 24 fps, 1667 frames, requested 25 s, required 1499, budget 65000, Gated,
// polled at 49 + 50k ms. A 2626 ms first-frame wait, then 24 fps: the count is 1498 at 64999 ms and first reaches 1499 at 65001 ms,
// after the deadline. Reached was checked before the clock, so the next poll (65049 ms, count 1500) passed, and autoplay maps Reached
// to exit 0. A requirement first SEEN past the deadline cannot be proved inside it, so it ends in the typed timeout, never a pass.
TEST( PlayStopDecision, R20AdversaryA2ARequirementFirstSeenPastTheDeadlineIsNeverAPass )
{
    const auto count = []( int64_t t ) -> int64_t
    {
        if( t < 17 ) return 1;
        if( t < 2626 ) return 2;
        return 2 + ( t - 2626 ) * 24 / 1000;
    };
    PlayPaceHistory h;
    PlayStopState state = PlayStopState::Continue;
    int64_t t = 49;
    for( ; t <= 900000; t += 50 )
    {
        h.note( count( t ), t );
        state = evaluatePlayStop( count( t ), 1499, true, t, 65000, playback_frame_range::PlayPaceMode::Gated, h );
        if( state != PlayStopState::Continue ) break;
    }
    ASSERT_EQ( int64_t( 1498 ), count( 64999 ) );
    ASSERT_EQ( int64_t( 1500 ), count( 65049 ) );
    ASSERT_EQ( int64_t( 65049 ), t );
    ASSERT_TRUE( state == PlayStopState::SafetyTimeout );
    ASSERT_EQ( std::string( "PLAY_SAFETY_TIMEOUT" ), std::string( playback_frame_range::playStopFailureReason( state ) ) );
    // the same for a run that ended on that frame (it is late, not short) and for an informational run, whose ceiling this is
    ASSERT_TRUE( evaluatePlayStop( 1500, 1499, false, 65049, 65000 ) == PlayStopState::SafetyTimeout );
    ASSERT_TRUE( evaluatePlayStop( 1500, 1499, true, 65049, 65000, playback_frame_range::PlayPaceMode::MeasuredInformational ) == PlayStopState::SafetyTimeout );
    // seen at or before the deadline it is inside it, whichever poll sees it, and a Play ending on that frame is still Reached
    ASSERT_TRUE( evaluatePlayStop( 1499, 1499, true, 65000, 65000 ) == PlayStopState::Reached );
    ASSERT_TRUE( evaluatePlayStop( 1499, 1499, false, 65000, 65000 ) == PlayStopState::Reached );
    ASSERT_TRUE( evaluatePlayStop( 1499, 1499, true, 64999, 65000 ) == PlayStopState::Reached );
    // required <= 0 still never reaches, past the deadline or not
    ASSERT_TRUE( evaluatePlayStop( 99999, 0, true, 65049, 65000 ) == PlayStopState::SafetyTimeout );
}

// ---- HFR-NATIVE-60FPS-FULLRES-1 r24 (key3 B1 M-HFR-CONFORM-SKIP, hub ruling 2026-11-07) ----
//
// The promise: on a quiet host, conform playback presents source frames in order, an integer jump of exactly 1. Drop
// Frame Mode keeps m_newPosDropMode fractional, so a tick granted 1.2 frames or more from a position x.8 crossed two
// integers and presented frame N -> N + 2 (sol r23: 1152.8 + 1.584 = 1154.384, so 1152 -> 1154, max_jump=2) although
// the tick owed less than one whole period beyond the frame it presents. The documented drop-frame skip after a REAL
// stall (a tick that owes at least one whole period beyond that frame) stays.
namespace
{
// Exactly what MainWindow::playbackHandling's drop-frame branch does with one tick (Loop off, a cut far from the end):
// the delta conformDropFrameDelta returns goes to advanceDropFrameTick, and the slider (setValue of an int) presents the
// integer part. Returns the presented integer transition.
int conformDropTickTransition( double position, double granted, bool conformActive, double * landing = nullptr )
{
    const playback_frame_range::DropFrameTickResult tick = playback_frame_range::advanceDropFrameTick(
        position, playback_frame_range::conformDropFrameDelta( position, granted, conformActive ), 1, 2860, false );
    if( landing ) *landing = tick.position;
    return static_cast<int>( tick.position ) - static_cast<int>( position );
}

bool sameBits( double a, double b ) { return std::memcmp( &a, &b, sizeof a ) == 0; }
} // namespace

TEST( PlaybackConformDropFrame, R24SolTraceFromAFractionalPositionPresentsTheNextFrame )
{
    // sol r23's trace: position 1152.8, granted 1.584 and 1.2 -- each a debt below one whole period beyond frame 1153.
    ASSERT_EQ( 1, conformDropTickTransition( 1152.8, 1.584, true ) );
    ASSERT_EQ( 1, conformDropTickTransition( 1152.8, 1.2, true ) );
    // the other two positions sol traced
    ASSERT_EQ( 1, conformDropTickTransition( 100.8, 1.584, true ) );
    ASSERT_EQ( 1, conformDropTickTransition( 500.7, 1.584, true ) );
}

TEST( PlaybackConformDropFrame, R24NoGrantBelowTwoWholeFramesEverPresentsAJumpOfTwoUnderConform )
{
    // The class, not the instance: every fractional position x.00..x.99 and every grant 0..1.999 (a debt below one whole
    // period beyond the next frame) presents a transition of 0 or 1 under conform.
    for( int f = 0; f < 100; ++f )
    {
        const double position = 1152.0 + f / 100.0;
        for( int g = 0; g < 2000; ++g )
        {
            const double granted = g / 1000.0;
            const int transition = conformDropTickTransition( position, granted, true );
            ASSERT_TRUE( transition == 0 || transition == 1 );
            // a tick that crosses at most one integer is untouched: the same delta, bit for bit
            if( static_cast<int>( position + granted ) - static_cast<int>( position ) <= 1 )
                ASSERT_TRUE( sameBits( granted, playback_frame_range::conformDropFrameDelta( position, granted, true ) ) );
        }
    }
}

TEST( PlaybackConformDropFrame, R26ARealStallBeyondTheDebtCapStillSkipsUnderDropFrame )
{
    // Pinned so the fix never removes it: the documented drop-frame skip after a REAL stall stays under conform, and it is
    // stall evidence (GUI-SMOKE-FOREGROUND-HANG-NOLA-1), never a conform PASS. r26 (receipt ecca9f02): a real stall is a
    // backlog above kConformMaxDebtFrames, not one tick granted 2 or more -- such a tick presents the next frame (r24 pinned
    // jumps of 2 and 3 here, which is the QUIET-leg conformMaxJump 2 the r24 judge failed on).
    ASSERT_EQ( 1, conformDropTickTransition( 1152.0, 2.0, true ) );
    ASSERT_EQ( 1, conformDropTickTransition( 1152.8, 2.13, true ) );   // 88.9 ms at 24 fps (receipt 3ac586e9's interval)
    ASSERT_EQ( 1, conformDropTickTransition( 1152.0, 3.0, true ) );
    ASSERT_EQ( 1, conformDropTickTransition( 1152.5, 3.4, true ) );
    ASSERT_EQ( 1, conformDropTickTransition( 1152.8, 7.25, true ) );
    ASSERT_EQ( 1, conformDropTickTransition( 1152.0, 9.0, true ) );    // a backlog of exactly the cap is still carried
    // above the cap the frames beyond it are skipped on that tick (a 1 s stall at 24 fps skips 15 and carries 8)
    ASSERT_EQ( 2, conformDropTickTransition( 1152.0, 10.0, true ) );
    ASSERT_EQ( 4, conformDropTickTransition( 1152.5, 12.0, true ) );
    ASSERT_EQ( 16, conformDropTickTransition( 1152.0, 24.0, true ) );
    // and nothing granted is lost: position plus the carried debt is the position plus the grant
    for( const double granted : { 2.0, 2.13, 3.0, 3.4, 7.25, 9.0, 10.0, 24.0 } )
    {
        double debt = 0.0;
        const double delta = playback_frame_range::conformDropFrameDelta( 1152.8, granted, true, debt );
        ASSERT_NEAR( 1152.8 + granted, 1152.8 + delta + debt, 1e-9 );
        ASSERT_TRUE( debt <= playback_frame_range::kConformMaxDebtFrames + 1e-9 );
    }
    // without conform the same stall tick skips exactly as it always did
    ASSERT_EQ( 2, conformDropTickTransition( 1152.8, 2.13, false ) );
    ASSERT_EQ( 3, conformDropTickTransition( 1152.0, 3.0, false ) );
}

TEST( PlaybackConformDropFrame, R24WithoutConformTheDropFrameTickIsByteIdentical )
{
    // Non-conform drop-frame behaviour is unchanged: the grant is the delta, bit for bit, so 1152.8 + 1.584 still skips.
    ASSERT_EQ( 2, conformDropTickTransition( 1152.8, 1.584, false ) );
    ASSERT_EQ( 2, conformDropTickTransition( 1152.8, 1.2, false ) );
    for( const double position : { 0.0, 0.5, 99.99, 1152.8, 2858.9 } )
        for( const double granted : { 0.0, 0.192, 1.0, 1.2, 1.584, 1.999, 2.0, 19.0, -1.0 } )
            ASSERT_TRUE( sameBits( granted, playback_frame_range::conformDropFrameDelta( position, granted, false ) ) );
    // a grant that is not a positive number is passed through under conform too (nothing to quantise)
    for( const double granted : { 0.0, -1.0 } )
        ASSERT_TRUE( sameBits( granted, playback_frame_range::conformDropFrameDelta( 1152.8, granted, true ) ) );
}

TEST( PlaybackConformDropFrame, R24AHeldCatchupPresentsTheNextFrameKeepsThePhaseAndTheRecordersAgree )
{
    // 1152.8 + 1.584 lands on 1153.384: one whole frame of the grant is held back (the stateful form carries it as debt,
    // R24A1* below), the phase stays.
    double landing = 0.0;
    ASSERT_EQ( 1, conformDropTickTransition( 1152.8, 1.584, true, &landing ) );
    ASSERT_NEAR( 1153.384, landing, 1e-9 );
    // what MainWindow records from the same tick: the granted share read back from the position (slip histogram), the
    // source-frame counter, and the startup skip count all see the one-frame step the slider presents
    const double before = 1152.8;
    const playback_frame_range::DropFrameTickResult tick = playback_frame_range::advanceDropFrameTick(
        before, playback_frame_range::conformDropFrameDelta( before, 1.584, true ), 1, 2860, false );
    const double grantedDropFrames = tick.position - before + static_cast<double>( tick.wrapWidth );
    ASSERT_NEAR( 0.584, grantedDropFrames, 1e-9 );
    ASSERT_EQ( 0, playback_native_pace::skippedFrames( before, tick.position ) );
    playback_frame_range::SourceFrameAdvanceCounter counter;
    counter.begin( 1152 );
    counter.noteEngineTick( before, tick.position, tick.wrapped );
    ASSERT_EQ( int64_t( 2 ), counter.consumed() );   // frame 1152 plus the one advanced frame 1153
    // a held landing whose phase is within a hair of 1 never lets the counter (floor + 1e-9) and the slider (truncation)
    // differ: the phase is dropped and the next frame is presented exactly
    double edge = 0.0;
    ASSERT_EQ( 1, conformDropTickTransition( 1152.99999999995, 1.99999999999, true, &edge ) );
    ASSERT_EQ( static_cast<int64_t>( std::floor( edge + 1e-9 ) ), static_cast<int64_t>( edge ) );
    ASSERT_EQ( 1153.0, edge );
    // and rounding never lands a held tick a hair short of the next frame, from small positions too
    for( int f = 1; f < 1000; ++f )
    {
        const double position = f / 1000.0;
        for( const double granted : { 1.2, 1.5, 1.584, 1.999 } )
        {
            const int transition = conformDropTickTransition( position, granted, true, &edge );
            if( static_cast<int>( position + granted ) - static_cast<int>( position ) <= 1 ) continue;   // untouched tick
            ASSERT_EQ( 1, transition );
            ASSERT_EQ( static_cast<int64_t>( std::floor( edge + 1e-9 ) ), static_cast<int64_t>( edge ) );
        }
    }
}

TEST( PlaybackConformDropFrame, R24ConformHoldAtTheLoopEndStillWrapsOnTheRecordedWidth )
{
    // cut 1..1160 (frames 0..1159), Loop on: 1157.8 + 1.584 would cross two integers; under conform it presents 1158 and
    // does not wrap. r32 (adversary A1 on 2e0a3985): MainWindow passes presentLastFrame = conform, so the next tick presents
    // the last frame 1159 instead of wrapping, and the wrap after it is credited the cut's frame count (the distance travelled).
    const int cutIn = 1, cutOut = 1160;
    const playback_frame_range::DropFrameTickResult held = playback_frame_range::advanceDropFrameTick(
        1157.8, playback_frame_range::conformDropFrameDelta( 1157.8, 1.584, true ), cutIn, cutOut, true, true );
    ASSERT_FALSE( held.wrapped );
    ASSERT_EQ( 1158, static_cast<int>( held.position ) );
    const playback_frame_range::DropFrameTickResult last = playback_frame_range::advanceDropFrameTick(
        held.position, playback_frame_range::conformDropFrameDelta( held.position, 0.8, true ), cutIn, cutOut, true, true );
    ASSERT_FALSE( last.wrapped );
    ASSERT_EQ( 1159, static_cast<int>( last.position ) );
    // 1159.184 + 1.0 = 1160.184: past the last frame, so it wraps (1159.184 + 0.8 = 1159.984 would still be on 1159)
    const playback_frame_range::DropFrameTickResult wrap = playback_frame_range::advanceDropFrameTick(
        last.position, playback_frame_range::conformDropFrameDelta( last.position, 1.0, true ), cutIn, cutOut, true, true );
    ASSERT_TRUE( wrap.wrapped );
    ASSERT_EQ( cutOut - cutIn + 1, wrap.wrapWidth );
    ASSERT_EQ( 0, static_cast<int>( wrap.position ) );
    // r33 C1 (hub ruling 2026-11-08T21:54:27Z): the post-wrap phase, exactly. The wrap subtracts the cut's frame count and
    // nothing else, so the position is bit for bit (1159.184 + 1.0) - 1160 (about 0.184): the sub-frame phase survives the wrap.
    ASSERT_EQ( ( last.position + 1.0 ) - static_cast<double>( cutOut - cutIn + 1 ), wrap.position );
    ASSERT_NEAR( 0.184, wrap.position, 1e-9 );
    // r33 C1 below-boundary control: a grant that ends just below the wrap bound (1160) must NOT wrap; it stays on the last
    // frame 1159 with its phase. Then a landing exactly on the bound wraps onto the first frame with phase 0, exactly.
    ASSERT_EQ( 1160.0, playback_frame_range::dropFrameLoopWrapAt( cutOut, true ) );
    const double belowGrant = 1159.999 - last.position;
    const playback_frame_range::DropFrameTickResult below = playback_frame_range::advanceDropFrameTick(
        last.position, playback_frame_range::conformDropFrameDelta( last.position, belowGrant, true ), cutIn, cutOut, true, true );
    ASSERT_FALSE( below.wrapped );
    ASSERT_EQ( 0, below.wrapWidth );
    ASSERT_EQ( 1159, static_cast<int>( below.position ) );
    ASSERT_TRUE( below.position < 1160.0 );
    ASSERT_NEAR( 1159.999, below.position, 1e-9 );
    const playback_frame_range::DropFrameTickResult onBound = playback_frame_range::advanceDropFrameTick(
        1159.5, playback_frame_range::conformDropFrameDelta( 1159.5, 0.5, true ), cutIn, cutOut, true, true );
    ASSERT_TRUE( onBound.wrapped );
    ASSERT_EQ( 0.0, onBound.position );
    const playback_frame_range::DropFrameTickResult justBelow = playback_frame_range::advanceDropFrameTick(
        1159.5, playback_frame_range::conformDropFrameDelta( 1159.5, 0.4999, true ), cutIn, cutOut, true, true );
    ASSERT_FALSE( justBelow.wrapped );
    ASSERT_EQ( 1159, static_cast<int>( justBelow.position ) );
    // without conform (presentLastFrame false) the pre-existing drop-frame wrap is unchanged: it fires on reaching the last frame
    const playback_frame_range::DropFrameTickResult plain = playback_frame_range::advanceDropFrameTick( held.position, 0.8, cutIn, cutOut, true );
    ASSERT_TRUE( plain.wrapped );
    ASSERT_EQ( cutOut - cutIn, plain.wrapWidth );
}

TEST( PlaybackConformDropFrame, R32ConformedLoopPresentsTheCutsLastFrameBeforeTheWrap )
{
    // adversary A1 on 2e0a3985, its input verbatim: 60 fps conformed to 24, Drop Frame on, Loop on, Cut In 1, Cut Out 720,
    // position 718.8 with frame 718 painted, granted 0.24, no debt, target presented. Before r32 the tick reached 719.04,
    // wrapped at once (>= 719) to about 0.04, and frame 719 was never requested.
    const int cutIn = 1, cutOut = 720;
    double debt = 0.0;
    const double delta = playback_frame_range::conformDropFrameDelta( 718.8, 0.24, true, debt, true );
    ASSERT_NEAR( 0.24, delta, 1e-12 );
    ASSERT_EQ( 0.0, debt );
    const playback_frame_range::DropFrameTickResult tick =
        playback_frame_range::advanceDropFrameTick( 718.8, delta, cutIn, cutOut, true, /*presentLastFrame=*/true );
    ASSERT_FALSE( tick.wrapped );
    ASSERT_EQ( 719, static_cast<int>( tick.position ) );
    ASSERT_EQ( 0, tick.wrapWidth );
    // a wrap lands on the first frame with the phase kept, and every recorder reads the distance the timeline travelled
    const double before = 719.44;
    const playback_frame_range::DropFrameTickResult wrap =
        playback_frame_range::advanceDropFrameTick( before, 0.6, cutIn, cutOut, true, true );
    ASSERT_TRUE( wrap.wrapped );
    ASSERT_EQ( cutOut - cutIn + 1, wrap.wrapWidth );
    ASSERT_NEAR( 0.04, wrap.position, 1e-9 );
    ASSERT_NEAR( 0.6, wrap.position - before + static_cast<double>( wrap.wrapWidth ), 1e-9 );   // MainWindow's grantedDropFrames
    // the contact-sheet loop qualification still recognises 719 -> 0 as a wrap (0-based cut 0..719)
    ASSERT_TRUE( playback_frame_range::isContactSheetLoopWrapTransition( true, cutIn - 1, cutOut - 1, 719, 0 ) );
    // end to end: two conformed laps at 24 fps from an 8 ms poll; every presented transition is +1 or the 719 -> 0 wrap, and
    // every frame of the cut is presented on every lap (the class: no frame of the cut is skipped at the loop end)
    playback_native_pace::NativePaceGuard guard;
    guard.reset();
    double position = 0.0, nowMs = 0.0, carried = 0.0;
    int lastPresented = 0, wraps = 0;
    std::vector<int> shownThisLap( 720, 0 );
    shownThisLap[ 0 ] = 1;
    for( int t = 1; wraps < 2 && t < 200000; ++t )
    {
        nowMs += 8.0;
        const double granted = guard.grant( 24.0 * 8.0 / 1000.0, nowMs, 24.0 );
        if( t == 1 ) guard.notePresent( nowMs, 24.0 );
        const playback_frame_range::DropFrameTickResult step = playback_frame_range::advanceDropFrameTick(
            position, playback_frame_range::conformDropFrameDelta( position, granted, true, carried, true ), cutIn, cutOut, true, true );
        position = step.position;
        const int presented = static_cast<int>( position );
        if( presented == lastPresented ) continue;
        if( step.wrapped )
        {
            ASSERT_EQ( 719, lastPresented );
            ASSERT_EQ( 0, presented );
            for( int f = 0; f < 720; ++f ) ASSERT_EQ( 1, shownThisLap[ f ] );
            std::fill( shownThisLap.begin(), shownThisLap.end(), 0 );
            ++wraps;
        }
        else
        {
            ASSERT_EQ( lastPresented + 1, presented );
        }
        shownThisLap[ presented ] = 1;
        lastPresented = presented;
    }
    ASSERT_EQ( 2, wraps );
}

TEST( PlaybackConformDropFrame, R32FixIteration2TheEngineOwnsTheConformedWrapFromTheLastFrame )
{
    // adversary A1 + A2 on 03850f7b: playbackHandling's outer "on the last frame" branch must not take the conformed Drop Frame
    // Loop wrap; the drop-frame engine does (phase kept, conform gate). Every other shape keeps the outer branch.
    using playback_frame_range::outerLastFrameBranchHandlesTick;
    ASSERT_FALSE( outerLastFrameBranchHandlesTick( 718, 720, true, true, true ) );    // not on the last frame: never
    ASSERT_FALSE( outerLastFrameBranchHandlesTick( 719, 720, true, true, true ) );    // conform + drop + loop: the engine's
    // PLAYBACK-FPS-METER-MONOTONIC-CLOCK-1-R10-OUTER-BRANCH-RESIDUE-1 r1 (sol r10, pass8-A1 / pass9-A1): every Drop Frame Loop tick
    // is the engine's, with or without conform and past the last frame too (its correction contract folds the start, no lap)
    ASSERT_FALSE( outerLastFrameBranchHandlesTick( 719, 720, true, true, false ) );   // no conform: the engine's (r1)
    ASSERT_TRUE( outerLastFrameBranchHandlesTick( 719, 720, false, true, true ) );    // normal (whole-frame) mode: unchanged
    ASSERT_TRUE( outerLastFrameBranchHandlesTick( 719, 720, true, false, true ) );    // no Loop: stop on the last frame
    ASSERT_FALSE( outerLastFrameBranchHandlesTick( 900, 720, true, true, true ) );    // Cut Out moved below the playhead: the engine corrects it (r1)
    // A1's input: 718 painted, 718.8 + 0.24 -> 719.04 (719 now requested). 719 is accepted but its paint is withheld: while it is
    // not on screen no conformed tick crosses into the wrap (the debt is carried), and the outer branch does not wrap either.
    const int cutIn = 1, cutOut = 720;
    double debt = 0.0;
    playback_frame_range::DropFrameTickResult step = playback_frame_range::advanceDropFrameTick(
        718.8, playback_frame_range::conformDropFrameDelta( 718.8, 0.24, true, debt, true ), cutIn, cutOut, true, true );
    ASSERT_EQ( 719, static_cast<int>( step.position ) );
    ASSERT_FALSE( outerLastFrameBranchHandlesTick( static_cast<int>( step.position ), cutOut, true, true, true ) );
    for( int t = 0; t < 4; ++t )   // four 48 ms grants while 719 is unpainted (the debt stays under kConformMaxDebtFrames)
    {
        step = playback_frame_range::advanceDropFrameTick(
            step.position, playback_frame_range::conformDropFrameDelta( step.position, 1.152, true, debt, /*targetPresented=*/false ),
            cutIn, cutOut, true, true );
        ASSERT_FALSE( step.wrapped );
        ASSERT_EQ( 719, static_cast<int>( step.position ) );
    }
    ASSERT_TRUE( debt > 0.0 );
    // 719 painted: the next tick wraps, by the cut's frame count, onto the first frame
    step = playback_frame_range::advanceDropFrameTick(
        step.position, playback_frame_range::conformDropFrameDelta( step.position, 0.192, true, debt, true ), cutIn, cutOut, true, true );
    ASSERT_TRUE( step.wrapped );
    ASSERT_EQ( cutOut - cutIn + 1, step.wrapWidth );
    ASSERT_EQ( 0, static_cast<int>( step.position ) );
}

TEST( PlaybackConformDropFrame, R32FixIteration2AConformedTwoFrameLoopKeepsTheSourcePace )
{
    // adversary A2 on 03850f7b, its input: 60 fps conformed to 24, Cut In 1, Cut Out 2, Loop and Drop Frame on, 8 ms polls,
    // immediate renders and paints, no debt. playbackHandling modelled: the outer branch (whole-frame grantLoopWrap, then the
    // slider reset to the integer cut-in) when outerLastFrameBranchHandlesTick says so, else the conformed drop-frame engine.
    // The old outer rule (slider >= cutOut - 1) is run beside it as the contrast: it lost the phase and a credit every lap.
    for( const bool oldOuterRule : { false, true } )
    {
        const int cutIn = 1, cutOut = 2;
        playback_native_pace::NativePaceGuard guard;
        guard.reset();
        double position = 0.0, nowMs = 0.0, debt = 0.0;
        int lastPresented = 0;
        long transitions = 0;
        for( int t = 1; nowMs < 60000.0; ++t )
        {
            nowMs += 8.0;
            const int slider = static_cast<int>( position );
            const bool outer = oldOuterRule ? slider >= cutOut - 1
                                            : playback_frame_range::outerLastFrameBranchHandlesTick( slider, cutOut, true, true, true );
            if( outer )
            {
                if( !guard.grantLoopWrap( nowMs, 24.0 ) ) continue;
                position = cutIn - 1;   // setValue( cutIn ): the slider signal resets m_newPosDropMode to the integer
            }
            else
            {
                const double granted = guard.grant( 24.0 * 8.0 / 1000.0, nowMs, 24.0 );
                if( t == 1 ) guard.notePresent( nowMs, 24.0 );
                position = playback_frame_range::advanceDropFrameTick(
                    position, playback_frame_range::conformDropFrameDelta( position, granted, true, debt, true ),
                    cutIn, cutOut, true, true ).position;
            }
            const int presented = static_cast<int>( position );
            if( presented != lastPresented ) { ++transitions; lastPresented = presented; }
        }
        const double fps = transitions * 1000.0 / nowMs;
        if( oldOuterRule ) ASSERT_TRUE( fps < 23.5 );                  // the A2 shape: about 22.3 fps
        else ASSERT_TRUE( fps > 23.9 && fps < 24.1 );                  // every presented frame at the conform pace
    }
}

TEST( PlaybackConformDropFrame, R33B1TheNormalizerSharesTheWrapBoundAndKeepsTheLastFramesPhase )
{
    // hub ruling B1 2026-11-08T21:16:04Z (Dot 6727190400): normalizePlaybackCutRangeForLoadedClip called anything above the last
    // frame out of range and truncated it, while advanceDropFrameTick wraps one frame later under conform. One bound now.
    using playback_frame_range::CutRange;
    using playback_frame_range::advanceDropFrameTick;
    using playback_frame_range::dropFrameLoopWrapAt;
    using playback_frame_range::dropFramePositionInCutRange;
    using playback_frame_range::normalizeCutRange;
    using playback_frame_range::normalizeDropFramePosition;
    ASSERT_EQ( 720.0, dropFrameLoopWrapAt( 720, true ) );
    ASSERT_EQ( 719.0, dropFrameLoopWrapAt( 720, false ) );
    // (a) the bound is shared: over full and trimmed cuts, with and without conform, a position the engine would wrap from with a
    // zero delta is exactly a position the normalizer calls out of range on the upper side, and the reverse
    struct Cut { int cutIn, cutOut, total; };
    for( const Cut c : { Cut{ 1, 720, 720 }, Cut{ 101, 460, 720 }, Cut{ 1, 360, 720 }, Cut{ 1, 2, 720 } } )
    {
        const CutRange range = normalizeCutRange( c.cutIn, c.cutOut, c.total, true );
        ASSERT_TRUE( range.valid );
        ASSERT_FALSE( range.changed );
        for( const bool conform : { true, false } )
        {
            const double bound = dropFrameLoopWrapAt( c.cutOut, conform );
            for( const double p : { bound - 1.0, bound - 0.5, bound - 0.001, std::nextafter( bound, 0.0 ), bound, bound + 0.25 } )
            {
                if( p < static_cast<double>( c.cutIn - 1 ) ) continue;
                const bool wraps = advanceDropFrameTick( p, 0.0, c.cutIn, c.cutOut, true, conform ).wrapped;
                if( conform ) ASSERT_EQ( wraps, !dropFramePositionInCutRange( p, range, conform ) );
                else ASSERT_EQ( p > bound, !dropFramePositionInCutRange( p, range, conform ) );   // non-conform: the last frame itself is in
            }
        }
        // (b) under conform a position in [last, last + 1) keeps its fraction, bit for bit; it is not repaired
        const double last = static_cast<double>( c.cutOut - 1 );
        for( const double p : { last, last + 0.04, last + 0.5, last + 0.999, std::nextafter( last + 1.0, 0.0 ) } )
        {
            bool out = true;
            const double kept = normalizeDropFramePosition( p, range, c.total, true, &out );
            ASSERT_FALSE( out );
            ASSERT_EQ( p, kept );
        }
        // every in-range interior position too, conform or not
        for( const double p : { static_cast<double>( c.cutIn - 1 ), c.cutIn - 1 + 0.3, last - 0.7 } )
            for( const bool conform : { true, false } )
            {
                if( p < static_cast<double>( c.cutIn - 1 ) ) continue;
                bool out = true;
                ASSERT_EQ( p, normalizeDropFramePosition( p, range, c.total, conform, &out ) );
                ASSERT_FALSE( out );
            }
    }
}

TEST( PlaybackConformDropFrame, R33B1TheGenuineOutOfRangeRepairIsKept )
{
    // (e) a truly out-of-range position is still repaired exactly as before r33: the integer part clamped to the clip
    using playback_frame_range::CutRange;
    using playback_frame_range::normalizeCutRange;
    using playback_frame_range::normalizeDropFramePosition;
    const CutRange full = normalizeCutRange( 1, 720, 720, true );
    const CutRange trimmed = normalizeCutRange( 101, 460, 720, true );
    bool out = false;
    // without conform past the last frame is still OUT. PLAYBACK-FPS-METER-MONOTONIC-CLOCK-1-R10-OUTER-BRANCH-RESIDUE-1 r2 (adversary
    // pass 11 A1 on 6ff14cd4): a position on the clip's final source frame [719, 720) is inside the clip, so it keeps its fraction
    // like any position above the cut (r1), and the engine's Loop fold reads its whole phase (was truncated to 719, folding onto 0)
    ASSERT_EQ( 719.04, normalizeDropFramePosition( 719.04, full, 720, false, &out ) );
    ASSERT_TRUE( out );
    ASSERT_NEAR( 0.04, playback_frame_range::advanceDropFrameTick( 719.04, 0.0, 1, 720, true, false ).correctedStart, 1e-9 );
    // at or past the conformed wrap bound: out, repaired (a position the engine never holds)
    ASSERT_EQ( 719.0, normalizeDropFramePosition( 720.0, full, 720, true, &out ) );
    ASSERT_TRUE( out );
    ASSERT_EQ( 719.0, normalizeDropFramePosition( 900.6, full, 720, true, &out ) );
    ASSERT_TRUE( out );
    // a trimmed cut: Cut Out moved below the playhead (500.3 > 459 + 1) is out; the repair clamps to the CLIP, as before, and the
    // drop-frame engine then corrects it into the cut (PLAYBACK-FPS-METER-MONOTONIC-CLOCK-1-R10-OUTER-BRANCH-RESIDUE-1 r1: the
    // outer last-frame branch no longer takes a Drop Frame Loop tick back to cut-in). r1 (adversary pass 10 A1 on 87a6d64b): above
    // the cut and inside the clip the fraction is kept, so the engine's fold reads the start's whole phase (was 500.0)
    ASSERT_EQ( 500.3, normalizeDropFramePosition( 500.3, trimmed, 720, true, &out ) );
    ASSERT_TRUE( out );
    ASSERT_FALSE( playback_frame_range::outerLastFrameBranchHandlesTick( 500, 460, true, true, true ) );
    // below the cut's first frame: out, truncated (the pre-r33 repair)
    ASSERT_EQ( 50.0, normalizeDropFramePosition( 50.7, trimmed, 720, true, &out ) );
    ASSERT_TRUE( out );
    ASSERT_EQ( 0.0, normalizeDropFramePosition( -3.5, full, 720, true, &out ) );
    ASSERT_TRUE( out );
    // never undefined: a value too large for an int and not a number are repaired, never cast raw
    ASSERT_EQ( 719.0, normalizeDropFramePosition( 1e300, full, 720, true, &out ) );
    ASSERT_TRUE( out );
    ASSERT_EQ( 100.0, normalizeDropFramePosition( std::numeric_limits<double>::quiet_NaN(), trimmed, 720, true, &out ) );
    ASSERT_TRUE( out );
    // the collapsed-range repair on the play path changes the cut; a conformed last-frame phase inside the repaired cut is kept
    const CutRange widened = normalizeCutRange( 900, 900, 720, true );   // Cut In clamps to 720, the collapsed range widens
    ASSERT_TRUE( widened.changed );
    ASSERT_EQ( 719.5, normalizeDropFramePosition( 719.5, widened, 720, true, &out ) );
    ASSERT_FALSE( out );
}

namespace {

// r33 B1 (c): MainWindow::playbackHandling's per-tick chain with the REAL helpers it calls, in its order: the play-path cut-range
// normalizer (normalizeCutRange + normalizeDropFramePosition, normalizePlaybackCutRangeForLoadedClip), the outer last-frame branch
// (outerLastFrameBranchHandlesTick; a whole-frame grantLoopWrap, then the slider reset to the integer cut-in), else the conformed
// drop-frame engine (conformDropFrameDelta + advanceDropFrameTick, presentLastFrame = conform). 60 fps conformed to 24, Drop Frame
// and Loop on, an 8 ms poll. \a oldNormalizer runs the pre-r33 normalizer rule (truncate anything above the last frame) instead,
// the contrast. \a holdLastFramePaintTicks withholds the paint of the cut's last frame for that many ticks on every arrival (d).
struct ConformLoopChainResult
{
    int wraps = 0;
    long transitions = 0;
    double seconds = 0.0;
    bool everyStepPlusOneOrWrap = true;
    bool everyFrameEveryLap = true;
    bool presentedNeverRegressedDuringHold = true;
    bool debtNeverShrankDuringHold = true;
    bool normalizerNeverMovedThePresentedFrame = true;
    bool normalizerNeverRepaired = true;
    double maxDebt = 0.0;
};

ConformLoopChainResult runConformLoopChain( int cutIn, int cutOut, int totalFrames, bool oldNormalizer, int holdLastFramePaintTicks,
                                            int wantWraps, double maxSeconds )
{
    ConformLoopChainResult r;
    const int firstFrame = cutIn - 1, lastFrame = cutOut - 1;
    playback_native_pace::NativePaceGuard guard;
    guard.reset();
    double position = firstFrame, nowMs = 0.0, debt = 0.0;
    int lastPresented = firstFrame, holdLeft = 0;
    std::vector<int> shownThisLap( static_cast<size_t>( cutOut - cutIn + 1 ), 0 );
    shownThisLap[ 0 ] = 1;
    for( int t = 1; r.wraps < wantWraps && nowMs < maxSeconds * 1000.0; ++t )
    {
        nowMs += 8.0;
        // 1. the play-path normalizer
        const playback_frame_range::CutRange range = playback_frame_range::normalizeCutRange( cutIn, cutOut, totalFrames, true );
        const double beforeNormalize = position;
        const double debtBeforeNormalize = debt;
        if( oldNormalizer )
        {
            if( position < playback_frame_range::firstFrameIndex( range ) || position > playback_frame_range::lastFrameIndex( range ) )
                position = playback_frame_range::clampFrameIndex( static_cast<int>( position ), totalFrames );
        }
        else
        {
            bool out = false;
            position = playback_frame_range::normalizeDropFramePosition( position, range, totalFrames, true, &out );
            if( out ) r.normalizerNeverRepaired = false;
        }
        if( static_cast<int>( position ) != static_cast<int>( beforeNormalize ) ) r.normalizerNeverMovedThePresentedFrame = false;
        if( debt != debtBeforeNormalize ) r.debtNeverShrankDuringHold = false;
        // 2. the outer last-frame branch, else 3. the conformed drop-frame engine
        const int slider = static_cast<int>( position );
        bool wrapped = false;
        if( playback_frame_range::outerLastFrameBranchHandlesTick( slider, cutOut, true, true, true ) )
        {
            if( !guard.grantLoopWrap( nowMs, 24.0 ) ) continue;
            position = firstFrame;
            wrapped = true;
        }
        else
        {
            const double granted = guard.grant( 24.0 * 8.0 / 1000.0, nowMs, 24.0 );
            if( t == 1 ) guard.notePresent( nowMs, 24.0 );
            const bool painted = !( slider == lastFrame && holdLeft > 0 );
            const double debtBefore = debt;
            const playback_frame_range::DropFrameTickResult step = playback_frame_range::advanceDropFrameTick(
                position, playback_frame_range::conformDropFrameDelta( position, granted, true, debt, painted ),
                cutIn, cutOut, true, true );
            if( !painted )
            {
                --holdLeft;
                if( step.wrapped || static_cast<int>( step.position ) != lastFrame ) r.presentedNeverRegressedDuringHold = false;
                if( debt < debtBefore ) r.debtNeverShrankDuringHold = false;
            }
            position = step.position;
            wrapped = step.wrapped;
        }
        r.maxDebt = std::max( r.maxDebt, debt );
        const int presented = static_cast<int>( position );
        if( presented == lastPresented ) continue;
        ++r.transitions;
        if( wrapped )
        {
            if( lastPresented != lastFrame || presented != firstFrame ) r.everyStepPlusOneOrWrap = false;
            for( const int shown : shownThisLap ) if( shown != 1 ) r.everyFrameEveryLap = false;
            std::fill( shownThisLap.begin(), shownThisLap.end(), 0 );
            ++r.wraps;
        }
        else if( presented != lastPresented + 1 )
        {
            r.everyStepPlusOneOrWrap = false;
        }
        if( presented >= firstFrame && presented <= lastFrame ) shownThisLap[ static_cast<size_t>( presented - firstFrame ) ] = 1;
        if( presented == lastFrame ) holdLeft = holdLastFramePaintTicks;
        lastPresented = presented;
    }
    r.seconds = nowMs / 1000.0;
    return r;
}

}  // namespace

TEST( PlaybackConformDropFrame, R33B1TheRealNormalizeOuterEngineChainWrapsAConformedLoopWithSubFrameTicks )
{
    // (c) + (f): sub-frame ticks (0.192 frames per 8 ms poll) over full and trimmed cuts. With the r33 normalizer the conformed Loop
    // presents every frame of the cut in order on every lap and wraps from the last frame onto the first, at the conform pace.
    // The pre-r33 normalizer rule is the contrast: it truncated every position past the last frame, so the conformed Loop stuck
    // on the last frame and never wrapped.
    struct Cut { int cutIn, cutOut, total; };
    for( const Cut c : { Cut{ 1, 720, 720 }, Cut{ 101, 460, 720 }, Cut{ 1, 360, 720 }, Cut{ 700, 720, 720 } } )
    {
        const int frames = c.cutOut - c.cutIn + 1;
        const double lapSeconds = frames / 24.0;
        const ConformLoopChainResult fixedChain = runConformLoopChain( c.cutIn, c.cutOut, c.total, false, 0, 2, 3.0 * lapSeconds + 2.0 );
        ASSERT_EQ( 2, fixedChain.wraps );
        ASSERT_TRUE( fixedChain.everyStepPlusOneOrWrap );
        ASSERT_TRUE( fixedChain.everyFrameEveryLap );
        ASSERT_TRUE( fixedChain.normalizerNeverRepaired );               // the engine's own positions are always in range
        ASSERT_TRUE( fixedChain.normalizerNeverMovedThePresentedFrame );
        const double fps = fixedChain.transitions / fixedChain.seconds;
        ASSERT_TRUE( fps > 23.5 && fps < 24.5 );
        const ConformLoopChainResult oldChain = runConformLoopChain( c.cutIn, c.cutOut, c.total, true, 0, 2, 3.0 * lapSeconds + 2.0 );
        ASSERT_EQ( 0, oldChain.wraps );                                  // B1: stuck on the last frame
        ASSERT_EQ( static_cast<long>( frames - 1 ), oldChain.transitions );
    }
}

TEST( PlaybackConformDropFrame, R33B1PaintAndDebtControlsHoldOnTheBoundary )
{
    // (d): the cut's last frame is accepted but its paint is withheld for 6 polls (48 ms) on every arrival. Across the hold the
    // presented frame stays the last frame (it never regresses, never wraps unpainted), the carried debt never shrinks, and the
    // normalizer, run every tick, never moves the presented frame or touches the debt. Once painted the Loop wraps and every frame
    // of the cut is still presented on every lap.
    struct Cut { int cutIn, cutOut, total; };
    for( const Cut c : { Cut{ 1, 720, 720 }, Cut{ 101, 460, 720 } } )
    {
        const double lapSeconds = ( c.cutOut - c.cutIn + 1 ) / 24.0;
        const ConformLoopChainResult held = runConformLoopChain( c.cutIn, c.cutOut, c.total, false, 6, 2, 3.0 * lapSeconds + 2.0 );
        ASSERT_EQ( 2, held.wraps );
        ASSERT_TRUE( held.presentedNeverRegressedDuringHold );
        ASSERT_TRUE( held.debtNeverShrankDuringHold );
        ASSERT_TRUE( held.normalizerNeverMovedThePresentedFrame );
        ASSERT_TRUE( held.normalizerNeverRepaired );
        ASSERT_TRUE( held.everyStepPlusOneOrWrap );
        ASSERT_TRUE( held.everyFrameEveryLap );
        ASSERT_TRUE( held.maxDebt <= playback_frame_range::kConformMaxDebtFrames );
    }
}

TEST( PlaybackConformDropFrame, R33A1ATickWiderThanTheCutWrapsEveryLapAndStaysInTheCut )
{
    // adversary A1 on e0947e37, its input: a 720-frame 60 fps clip conformed to 24, Cut In 101, Cut Out 102, Play + Loop + Drop
    // Frame, position 100.25, no debt, target presented, granted 12.0 (a 500 ms GUI delay). The conformed delta is the next frame
    // plus the backlog above kConformMaxDebtFrames: 4 applied, 8 carried. One subtraction of the width (2) left 102.25, so
    // MainWindow requested frame 102, past the cut's last frame 101.
    using playback_frame_range::DropFrameTickResult;
    using playback_frame_range::advanceDropFrameTick;
    const int cutIn = 101, cutOut = 102;
    double debt = 0.0;
    const double delta = playback_frame_range::conformDropFrameDelta( 100.25, 12.0, true, debt, true );
    ASSERT_NEAR( 4.0, delta, 1e-9 );
    ASSERT_NEAR( 8.0, debt, 1e-12 );
    const DropFrameTickResult tick = advanceDropFrameTick( 100.25, delta, cutIn, cutOut, true, true );
    ASSERT_TRUE( tick.wrapped );
    ASSERT_EQ( 2, tick.wrapWidth );
    ASSERT_EQ( 2, tick.wrapLaps );
    ASSERT_NEAR( 100.25, tick.position, 1e-9 );
    ASSERT_TRUE( static_cast<int>( tick.position ) >= cutIn - 1 );
    ASSERT_TRUE( static_cast<int>( tick.position ) <= cutOut - 1 );
    bool out = true;
    playback_frame_range::normalizeDropFramePosition(
        tick.position, playback_frame_range::normalizeCutRange( cutIn, cutOut, 720, true ), 720, true, &out );
    ASSERT_FALSE( out );
    // MainWindow's grantedDropFrames reads the applied delta back, and the wrap recorder gets every lap at its width
    ASSERT_NEAR( delta, tick.position - 100.25 + static_cast<double>( tick.wrapWidth ) * tick.wrapLaps, 1e-9 );
    playback_frame_range::PlaybackWrapRecorder recorder;
    recorder.noteEngineWrap( tick.wrapWidth, tick.wrapLaps );
    ASSERT_EQ( 2, recorder.engineWraps );
    ASSERT_EQ( int64_t( 4 ), recorder.engineWrapsWidth( 0, 2 ) );
    ASSERT_EQ( 2, recorder.replayCount() );
    // the class (siblings MainWindow.cpp playbackHandling's setValue( m_newPosDropMode ) and drawFrame's requestedFrame): every
    // applied delta, conform or not, on short and full cuts, lands inside [cut-in, wrap bound) and reads back exactly
    struct Cut { int cutIn, cutOut; };
    for( const Cut c : { Cut{ 101, 102 }, Cut{ 1, 2 }, Cut{ 5, 7 }, Cut{ 1, 720 } } )
        for( const bool conform : { true, false } )
        {
            const double lower = static_cast<double>( c.cutIn - 1 );
            const double upper = playback_frame_range::dropFrameLoopWrapAt( c.cutOut, conform );
            for( const double start : { lower, lower + 0.5 * ( upper - lower ), std::nextafter( upper, 0.0 ) } )
                for( const double applied : { 0.3, 1.0, 2.5, 4.0, 7.9, 13.0, 40.2, 1000.75 } )
                {
                    const DropFrameTickResult step = advanceDropFrameTick( start, applied, c.cutIn, c.cutOut, true, conform );
                    ASSERT_TRUE( step.position >= lower - 1e-9 );
                    ASSERT_TRUE( step.position < upper );
                    ASSERT_NEAR( applied, step.position - start + static_cast<double>( step.wrapWidth ) * step.wrapLaps, 1e-6 );
                    ASSERT_EQ( step.wrapped, step.wrapLaps > 0 );
                }
        }
    // a single lap is the pre-r33 subtraction, bit for bit
    const DropFrameTickResult one = advanceDropFrameTick( 719.44, 0.6, 1, 720, true, true );
    ASSERT_EQ( 1, one.wrapLaps );
    ASSERT_EQ( ( 719.44 + 0.6 ) - 720.0, one.position );
    const DropFrameTickResult plainOne = advanceDropFrameTick( 718.5, 0.7, 1, 720, true, false );
    ASSERT_EQ( 1, plainOne.wrapLaps );
    ASSERT_EQ( ( 718.5 + 0.7 ) - 719.0, plainOne.position );
    // no Loop: the clamp is unchanged and never a lap
    const DropFrameTickResult clamp = advanceDropFrameTick( 100.25, 4.0, cutIn, cutOut, false, true );
    ASSERT_FALSE( clamp.wrapped );
    ASSERT_EQ( 0, clamp.wrapLaps );
    ASSERT_EQ( 101.0, clamp.position );
}

TEST( PlaybackConformDropFrame, R24AConformedPlayWithSubPeriodGuiLateTicksPresentsEveryFrame )
{
    // The engine end to end: the pace guard at 24 fps, an 8 ms poll, and every 97th tick a GUI-late tick of 50..82 ms
    // (1.2..1.97 periods: late, not a whole-period stall), presented frames fed to the conform tracker. Under conform the
    // largest jump is 1 and every frame is shown; the same ticks without conform jump 2 (receipt 3ac586e9's FAIL shape).
    for( const bool conform : { true, false } )
    {
        playback_native_pace::NativePaceGuard guard;
        guard.reset();
        PlaybackSourceAdvanceTracker tracker;
        double position = 0.0, nowMs = 0.0;
        tracker.notePresented( 0.0, 0, 0, 0, 2859 );
        int lastPresented = 0, lateTicks = 0;
        for( int t = 1; position < 1499.0 && t < 40000; ++t )
        {
            const double tickMs = ( t % 97 == 0 ) ? 50.0 + ( ( t / 97 ) % 33 ) : 8.0;
            if( tickMs > 8.0 ) ++lateTicks;
            nowMs += tickMs;
            const double granted = guard.grant( 24.0 * tickMs / 1000.0, nowMs, 24.0 );
            if( t == 1 ) guard.notePresent( nowMs, 24.0 );
            const playback_frame_range::DropFrameTickResult tick = playback_frame_range::advanceDropFrameTick(
                position, playback_frame_range::conformDropFrameDelta( position, granted, conform ), 1, 2860, false );
            position = tick.position;
            const int presented = static_cast<int>( position );
            if( presented != lastPresented )
            {
                tracker.notePresented( nowMs / 1000.0, presented, 0, 0, 2859 );
                lastPresented = presented;
            }
        }
        ASSERT_TRUE( lateTicks > 10 );
        if( conform )
        {
            ASSERT_EQ( 1, tracker.maxJump() );
            ASSERT_EQ( static_cast<uint64_t>( tracker.advancedFrames() + 1 ), tracker.presented() );
        }
        else
        {
            ASSERT_EQ( 2, tracker.maxJump() );
        }
    }
}

namespace
{
struct ConformPlayResult { int maxJump = 0; double reachedMs = -1.0; int64_t consumedAt64998 = 0; double sourceFps = 0.0; };

// r24 adversary A1 on 9b900412: the engine as MainWindow runs it -- the pace guard at 24 fps with the first-tick notePresent, the
// drop-frame tick through the STATEFUL conform delta (the debt it carries), the source-frame counter and the conform tracker --
// over cut 1..2860 of a 59.94 clip, Loop off, until frame 1498 (1499 required source frames) is reached.
ConformPlayResult playConformedTicks( const std::function<double( int )> & tickAt, bool conformActive, int cutOut );

ConformPlayResult playConformed( int lateEvery, double lateMs, bool conformActive )
{
    return playConformedTicks( [=]( int t ) { return ( t % lateEvery == 0 ) ? lateMs : 8.0; }, conformActive, 2860 );
}

// r25 adversary A1 on 205b54cc: the same engine with an arbitrary tick-length pattern \a tickAt( t ) and cut 1..\a cutOut.
ConformPlayResult playConformedTicks( const std::function<double( int )> & tickAt, bool conformActive, int cutOut )
{
    playback_native_pace::NativePaceGuard guard;
    guard.reset();
    PlaybackSourceAdvanceTracker tracker;
    playback_frame_range::SourceFrameAdvanceCounter counter;
    counter.begin( 0 );
    tracker.notePresented( 0.0, 0, 0, 0, 2859 );
    double position = 0.0, nowMs = 0.0, debt = 0.0;
    int lastPresented = 0;
    ConformPlayResult r;
    for( int t = 1; t < 100000 && r.reachedMs < 0.0; ++t )
    {
        const double tickMs = tickAt( t );
        nowMs += tickMs;
        const double granted = guard.grant( 24.0 * tickMs / 1000.0, nowMs, 24.0 );
        if( t == 1 ) guard.notePresent( nowMs, 24.0 );
        const double before = position;
        const playback_frame_range::DropFrameTickResult tick = playback_frame_range::advanceDropFrameTick(
            position, playback_frame_range::conformDropFrameDelta( position, granted, conformActive, debt ), 1, cutOut, false );
        position = tick.position;
        counter.noteEngineTick( before, position, tick.wrapped );
        if( nowMs <= 64998.0 ) r.consumedAt64998 = counter.consumed();
        const int presented = static_cast<int>( position );
        if( presented != lastPresented )
        {
            tracker.notePresented( nowMs / 1000.0, presented, 0, 0, 2859 );
            lastPresented = presented;
        }
        if( presented >= 1498 ) r.reachedMs = nowMs;
    }
    r.maxJump = tracker.maxJump();
    r.sourceFps = tracker.sourceFps();
    return r;
}
} // namespace

TEST( PlaybackConformDropFrame, R24A1HeldCatchupIsRepaidSoTheConformedSourcePaceStaysInTheBand )
{
    // adversary A1's literal input: tickMs = (t % 48 == 0) ? 66 : 8 at a 24 fps guard. 9b900412 dropped the whole frame each held
    // tick never repaid it: frame 1498 at 66002 ms, 22.696 source fps, 1474 of 1499 consumed at 64998 ms. The held frame is now a
    // debt repaid by later ticks, one presented frame at a time, so the pace stays native and no presented jump exceeds 1.
    const ConformPlayResult held = playConformed( 48, 66.0, true );
    ASSERT_EQ( 1, held.maxJump );
    ASSERT_TRUE( held.reachedMs > 0.0 );
    ASSERT_TRUE( held.reachedMs <= 62500.0 );                 // 1498 frames at 24 fps is 62417 ms; the grants alone reach it at 62418 ms
    ASSERT_TRUE( held.consumedAt64998 >= int64_t( 1499 ) );   // the required source frames inside the 65000 ms safety
    ASSERT_TRUE( held.sourceFps >= 23.28 && held.sourceFps <= 24.72 );   // the committed conform band
    // the same ticks without conform keep the old skip (jump 2) and the same pace: the repayment only re-times the frames
    const ConformPlayResult plain = playConformed( 48, 66.0, false );
    ASSERT_EQ( 2, plain.maxJump );
    ASSERT_NEAR( plain.reachedMs, held.reachedMs, 100.0 );
    // other late-tick cadences and lengths below a whole-period stall: still every frame, still in the band
    for( const int every : { 5, 13, 48, 97 } )
        for( const double lateMs : { 50.0, 66.0, 82.0 } )
        {
            const ConformPlayResult r = playConformed( every, lateMs, true );
            ASSERT_EQ( 1, r.maxJump );
            ASSERT_TRUE( r.sourceFps >= 23.28 && r.sourceFps <= 24.72 );
        }
}

TEST( PlaybackConformDropFrame, R25A1ABurstOfSubStallLateTicksNeverLosesAPaidFrame )
{
    // adversary A1 on 205b54cc, its literal input: cut 1..1667 of a 59.94 clip conformed to 24 fps, Drop Frame, Loop off,
    // tickMs = (t % 48 >= 42) ? 66 : 8 -- six consecutive late ticks, each granted 1.584 < 2 (never a real stall). On
    // 205b54cc the debt reached 3 at tick 45 and the cap of 2 discarded a granted frame: frame 1498 at 68252 ms,
    // 21.948 source fps, 1425 of 1499 consumed at 64998 ms. The backlog is now carried (and repaid one frame per tick).
    const auto burst = []( int t ) { return ( t % 48 >= 42 ) ? 66.0 : 8.0; };
    const ConformPlayResult r = playConformedTicks( burst, true, 1667 );
    ASSERT_TRUE( r.consumedAt64998 >= int64_t( 1499 ) );    // the required source frames inside the 65000 ms safety
    ASSERT_TRUE( r.reachedMs <= 62500.0 );                    // 1498 frames at 24 fps is 62417 ms
    ASSERT_TRUE( r.sourceFps >= 23.28 && r.sourceFps <= 24.72 );
    ASSERT_EQ( 1, r.maxJump );
    // the class, not the instance: longer runs of sub-stall late ticks keep the pace, and every frame while the backlog
    // fits kConformMaxDebtFrames
    for( const int run : { 2, 4, 6, 8 } )
        for( const double lateMs : { 50.0, 66.0, 82.0 } )
        {
            const ConformPlayResult b = playConformedTicks(
                [=]( int t ) { return ( t % 48 >= 48 - run ) ? lateMs : 8.0; }, true, 1667 );
            ASSERT_TRUE( b.consumedAt64998 >= int64_t( 1499 ) );
            ASSERT_TRUE( b.sourceFps >= 23.28 && b.sourceFps <= 24.72 );
        }
}

TEST( PlaybackConformDropFrame, R26ALoneGuiLateTickOnAQuietHostPresentsTheNextFrame )
{
    // HFR-NATIVE-60FPS-FULLRES-1 r26: the r24 conform judge FAILED on a QUIET leg (01-m16-1457-conform-windowed-s1-cuda,
    // receipt ecca9f02-31e1-4ba4-ae37-82165559bd40): conformMaxJump 2. ONE GUI-late tick (max_interval_ms 125.899 at
    // frame 673, cls_gui_late=1) was granted about 3 frames, reached 1 + kConformStallDebtFrames, and took the real-stall
    // skip. Its tick shape on the engine: 8 ms polls at a 24 fps guard (frame 673 at about tick 3505), one 125.899 ms tick.
    const auto lone = []( int t ) { return t == 3505 ? 125.899 : 8.0; };
    const ConformPlayResult r = playConformedTicks( lone, true, 2860 );
    ASSERT_EQ( 1, r.maxJump );
    ASSERT_TRUE( r.consumedAt64998 >= int64_t( 1499 ) );
    ASSERT_TRUE( r.sourceFps >= 23.28 && r.sourceFps <= 24.72 );
    // the class, not the instance: one late tick of 2 up to 9 periods (its backlog fits kConformMaxDebtFrames), anywhere in
    // the clip, presents the next frame and repays the rest on the following ticks
    for( const int at : { 2, 700, 3505, 5001 } )
        for( const double lateMs : { 84.0, 88.9, 125.899, 200.0, 333.0, 370.0 } )
        {
            const ConformPlayResult one = playConformedTicks( [=]( int t ) { return t == at ? lateMs : 8.0; }, true, 2860 );
            ASSERT_EQ( 1, one.maxJump );
            ASSERT_TRUE( one.consumedAt64998 >= int64_t( 1499 ) );
        }
    // the tick itself, from frame 672.8: the grant of 3.0216 presents 673 and every granted frame is carried, none lost
    double debt = 0.0;
    const double delta = playback_frame_range::conformDropFrameDelta( 672.8, 3.0216, true, debt );
    ASSERT_EQ( 673, static_cast<int>( 672.8 + delta ) );
    ASSERT_NEAR( 672.8 + 3.0216, 672.8 + delta + debt, 1e-9 );
    // and the stateless form (no debt carried) presents the next frame too
    ASSERT_EQ( 1, conformDropTickTransition( 672.8, 3.0216, true ) );
}

namespace
{
// r27 (adversary A1 on be20bc59): the same engine with a RENDERER. playConformedTicks presents every new target on the tick
// that set it; here a target is presented only \a presentLatencyMs after it became the engine's target (floor of the
// position), checked before each tick (sol's interleaving: a present due after the next timer tick lands after it). A
// target the engine moves past before then is pruned and never presented (prunePlaybackLookaheadOutsideForwardWindow,
// drawFrameReady's drop_lookahead). The conformed tick is told whether its current target has been presented
// (MainWindow: m_lastPresentedPlaybackFrame, set when drawFrameReady accepts a frame). Frame 0 is presented at Play.
// r27 fix iteration 1 (adversary A1 on d98be193): \a invalidateAt is the tick on which the app invalidates the presentation
// (invalidatePlaybackPrepForDisplayChange: Drop Frame toggle, display change). It clears the last presented frame to -1 and the
// renderer is left idle: timerFrameEvent's duplicate-draw suppression never re-requests the current target, so its present
// never comes. Only a NEW target is rendered and presented. \a maxPresentGapMs is the longest wall time between two presents.
// r28: \a cancelledPresents counts the presents the invalidation cancelled (the target's render was still in flight, so that
// frame is never presented), and \a conformGate false runs the same play with the r26 engine (targetPresented always true),
// the baseline that tells a frame the invalidation itself loses from one the gate loses.
ConformPlayResult playConformedTicksWithRenderer( const std::function<double( int )> & tickAt, double presentLatencyMs,
                                                  int cutOut, double * maxDebt = nullptr, int invalidateAt = -1,
                                                  double * maxPresentGapMs = nullptr, int * cancelledPresents = nullptr,
                                                  bool conformGate = true )
{
    playback_native_pace::NativePaceGuard guard;
    guard.reset();
    PlaybackSourceAdvanceTracker tracker;
    playback_frame_range::SourceFrameAdvanceCounter counter;
    counter.begin( 0 );
    tracker.notePresented( 0.0, 0, 0, 0, 2859 );
    double position = 0.0, nowMs = 0.0, debt = 0.0, targetSinceMs = 0.0, lastPresentMs = 0.0;
    int target = 0, lastPresented = 0;
    bool presentCancelled = false;
    if( maxDebt ) *maxDebt = 0.0;
    if( maxPresentGapMs ) *maxPresentGapMs = 0.0;
    const auto present = [&]( int frame )
    {
        tracker.notePresented( nowMs / 1000.0, frame, 0, 0, 2859 );
        lastPresented = frame;
        // past the start (frame 1 lands one period plus the latency after Play's frame 0)
        if( maxPresentGapMs && nowMs > 200.0 && nowMs - lastPresentMs > *maxPresentGapMs ) *maxPresentGapMs = nowMs - lastPresentMs;
        lastPresentMs = nowMs;
    };
    ConformPlayResult r;
    for( int t = 1; t < 100000 && r.reachedMs < 0.0; ++t )
    {
        const double tickMs = tickAt( t );
        nowMs += tickMs;
        if( t == invalidateAt )
        {
            if( cancelledPresents && target != lastPresented ) ++*cancelledPresents;
            lastPresented = -1;
            presentCancelled = true;
        }
        if( !presentCancelled && target != lastPresented && nowMs - targetSinceMs >= presentLatencyMs ) present( target );
        const double granted = guard.grant( 24.0 * tickMs / 1000.0, nowMs, 24.0 );
        if( t == 1 ) guard.notePresent( nowMs, 24.0 );
        const double before = position;
        const bool presentOutstanding = !presentCancelled && target != lastPresented;
        const playback_frame_range::DropFrameTickResult tick = playback_frame_range::advanceDropFrameTick(
            position,
            playback_frame_range::conformDropFrameDelta(
                position, granted, true, debt,
                !conformGate || playback_frame_range::conformTargetPresented( lastPresented, position, presentOutstanding ) ),
            1, cutOut, false );
        position = tick.position;
        if( maxDebt && debt > *maxDebt ) *maxDebt = debt;
        counter.noteEngineTick( before, position, tick.wrapped );
        if( nowMs <= 64998.0 ) r.consumedAt64998 = counter.consumed();
        if( static_cast<int>( position ) != target )
        {
            target = static_cast<int>( position );
            targetSinceMs = nowMs;
            presentCancelled = false;
            if( presentLatencyMs <= 0.0 ) present( target );
        }
        if( position >= 1498.0 ) r.reachedMs = nowMs;
    }
    r.maxJump = tracker.maxJump();
    r.sourceFps = tracker.sourceFps();
    return r;
}
} // namespace

TEST( PlaybackConformDropFrame, R27A1ACarriedDebtIsRepaidOnlyAsTheRendererPresents )
{
    // adversary A1 on be20bc59, its literal input: a 59.94 clip conformed to 24, Drop Frame, Loop off, cut 1..1667. One
    // 125 ms tick from about 99.8 grants 3: 100 is the target with a debt of 2. Each later 8 ms tick asked for its grant plus
    // the debt, so the engine advanced one integer per tick while the renderer was still presenting: 101.992 (debt 1), then
    // 102.184 before 101's queued present landed. 101 was pruned and the presented frames went 100 -> 102. A conformed tick now
    // never moves past a target the renderer has not presented; the share that would cross is carried as debt.
    double debt = 1.0;
    // sol's second tick: 101 is the target and not yet presented -- the engine holds it and carries the whole grant
    const double held = playback_frame_range::conformDropFrameDelta( 101.992, 0.192, true, debt, false );
    ASSERT_EQ( 101, static_cast<int>( 101.992 + held ) );
    ASSERT_NEAR( 101.992 + 0.192 + 1.0, 101.992 + held + debt, 1e-9 );
    // once 101 is presented the debt is repaid one frame at a time: 102, with the landing's phase
    const double repaid = playback_frame_range::conformDropFrameDelta( 101.992 + held, 0.192, true, debt, true );
    ASSERT_EQ( 102, static_cast<int>( 101.992 + held + repaid ) );
    ASSERT_NEAR( 101.992 + 0.384 + 1.0, 101.992 + held + repaid + debt, 1e-9 );
    // a tick that crosses no integer is the grant bit for bit, presented or not, and keeps the debt
    debt = 2.0;
    ASSERT_TRUE( sameBits( 0.192, playback_frame_range::conformDropFrameDelta( 100.8, 0.192, true, debt, false ) ) );
    ASSERT_NEAR( 2.0, debt, 1e-12 );
    // without conform the presented state changes nothing
    for( const bool presented : { false, true } )
    {
        double none = 0.0;
        ASSERT_TRUE( sameBits( 1.584, playback_frame_range::conformDropFrameDelta( 1152.8, 1.584, false, none, presented ) ) );
    }

    // the whole play: the lone late tick comes near 99.8, at tick 521 (0.192 a tick), and the renderer presents 10 ms after
    // its target -- after the next 8 ms timer tick, as in sol's interleaving
    const ConformPlayResult sol = playConformedTicksWithRenderer( []( int t ) { return t == 521 ? 125.0 : 8.0; }, 10.0, 1667 );
    ASSERT_EQ( 1, sol.maxJump );
    ASSERT_TRUE( sol.consumedAt64998 >= int64_t( 1499 ) );
    ASSERT_TRUE( sol.sourceFps >= 23.28 && sol.sourceFps <= 24.72 );
    // the class: a renderer that keeps up (present latency + one tick under the 41.7 ms period) shows every frame after any
    // lone late tick whose backlog fits kConformMaxDebtFrames, and after a burst of late ticks, at the guard's pace
    for( const double latency : { 0.0, 9.0, 10.0, 16.0, 20.0, 25.0 } )
    {
        for( const int at : { 2, 521, 700, 3505 } )
            for( const double lateMs : { 84.0, 125.899, 200.0, 333.0 } )
            {
                double maxDebt = 0.0;
                const ConformPlayResult one = playConformedTicksWithRenderer(
                    [=]( int t ) { return t == at ? lateMs : 8.0; }, latency, 1667, &maxDebt );
                ASSERT_EQ( 1, one.maxJump );
                ASSERT_TRUE( one.consumedAt64998 >= int64_t( 1499 ) );
                ASSERT_TRUE( one.sourceFps >= 23.28 && one.sourceFps <= 24.72 );
                ASSERT_TRUE( maxDebt <= playback_frame_range::kConformMaxDebtFrames + 1e-9 );
            }
        // the r25 burst (six 66 ms ticks every 48): presents land on tick boundaries, so a latency of L shows one frame per
        // ceil(L / 8) * 8 ms between bursts and one per 66 ms tick inside them. Up to 20 ms that is at least 20 frames per
        // 732 ms cycle against the 17.57 it asks for; at 25 ms it is 16.5, a renderer that cannot keep up (below)
        double burstDebt = 0.0;
        const ConformPlayResult burst = playConformedTicksWithRenderer(
            []( int t ) { return ( t % 48 >= 42 ) ? 66.0 : 8.0; }, latency, 1667, &burstDebt );
        if( latency <= 20.0 ) ASSERT_EQ( 1, burst.maxJump );
        ASSERT_TRUE( burst.consumedAt64998 >= int64_t( 1499 ) );
        ASSERT_TRUE( burst.sourceFps >= 23.28 && burst.sourceFps <= 24.72 );
        ASSERT_TRUE( burstDebt <= playback_frame_range::kConformMaxDebtFrames + 1e-9 );
    }
    // a renderer SLOWER than the period cannot show every frame: the backlog reaches the cap and the frames beyond it are
    // skipped (stall evidence, never a conform PASS), but the timeline keeps the guard's pace and the debt stays bounded.
    // r28 (hosted Tests 42428105872, :3508): the stall evidence is the presented pace, not a jump. This renderer restarts on
    // every new target (a target moved past is pruned), so once the backlog sits at the cap each skip moves the target on
    // every period, before its 60 ms present can land: presentation stops at about frame 930 (14.83 presented source fps
    // over the play) while the engine reaches 1498 at the guard's pace. The tracker never sees a jump (maxJump 1), and the
    // conform judge reads the pace below the band, a FAIL.
    double slowDebt = 0.0;
    const ConformPlayResult slow = playConformedTicksWithRenderer( []( int ) { return 8.0; }, 60.0, 1667, &slowDebt );
    ASSERT_TRUE( slow.sourceFps < 23.28 );   // never a conform PASS
    ASSERT_TRUE( slow.consumedAt64998 >= int64_t( 1499 ) );
    ASSERT_NEAR( playback_frame_range::kConformMaxDebtFrames, slowDebt, 1e-9 );   // the backlog reached the cap, and no further
}

TEST( PlaybackConformDropFrame, R27A1bAnInvalidatedPresentWithAnIdleRendererNeverHoldsTheEngine )
{
    // adversary A1 on d98be193, its literal input: a 59.94 clip conformed to 24, Loop off, cut 1..1667, at frame 100 with frame
    // 100 presented and the renderer idle. Drop Frame Mode is switched on: invalidatePlaybackPrepForDisplayChange clears
    // m_lastPresentedPlaybackFrame to -1, and timerFrameEvent never re-draws 100 (lastDrawnPlaybackPosition is still 100).
    // d98be193's gate (presented == target) then held target 100 with no present coming: the first new draw came 376 ms later
    // at 101.024 with a debt of 8. The engine holds only while a present of its target is outstanding.
    ASSERT_TRUE( playback_frame_range::conformTargetPresented( -1, 100.4, false ) );   // nothing coming: never held
    ASSERT_FALSE( playback_frame_range::conformTargetPresented( -1, 100.4, true ) );   // its present is coming: held
    ASSERT_TRUE( playback_frame_range::conformTargetPresented( 100, 100.4, true ) );    // presented
    ASSERT_FALSE( playback_frame_range::conformTargetPresented( 100, 101.2, true ) );   // r27 A1 on be20bc59: 101 is queued
    // the whole play: the invalidation lands near frame 100 (tick 521, 0.192 a tick), renderer latency 10 ms
    // r28 (hosted Tests 42428105872, :3531): at 524/20, 700/10 and 700/20 the invalidation lands while the target's render is
    // still in flight. It cancels that render (cancelPlaybackPresentationRequests), and duplicate-draw suppression never
    // re-requests the target, so that one frame is never presented: maxJump 2, gap 88 ms. The engine without the gate (r26)
    // loses the same frame. The gate adds no skip and no hold: every frame is shown when nothing was cancelled, and exactly
    // the cancelled frame is lost otherwise.
    int cancelledCases = 0;
    for( const int at : { 2, 521, 524, 700, 3505 } )
        for( const double latency : { 0.0, 10.0, 20.0 } )
        {
            double maxDebt = 0.0, maxGap = 0.0, baseDebt = 0.0, baseGap = 0.0;
            int cancelled = 0, baseCancelled = 0;
            const ConformPlayResult r = playConformedTicksWithRenderer(
                []( int ) { return 8.0; }, latency, 1667, &maxDebt, at, &maxGap, &cancelled );
            const ConformPlayResult base = playConformedTicksWithRenderer(
                []( int ) { return 8.0; }, latency, 1667, &baseDebt, at, &baseGap, &baseCancelled, false );
            ASSERT_TRUE( cancelled == 0 || cancelled == 1 );
            ASSERT_EQ( baseCancelled, cancelled );
            cancelledCases += cancelled;
            ASSERT_EQ( 1 + cancelled, r.maxJump );       // every frame, or exactly the one the invalidation cancelled
            ASSERT_EQ( base.maxJump, r.maxJump );        // and the r26 engine loses the same
            ASSERT_TRUE( maxDebt < 1.0 );                // d98be193: the cap, 8
            ASSERT_TRUE( maxGap <= 70.0 + cancelled * 41.7 );   // one period, a tick and the latency (+ the cancelled frame's
                                                                // period); d98be193: about 376 ms
            ASSERT_TRUE( maxGap <= baseGap + 1e-9 );
            ASSERT_TRUE( r.consumedAt64998 >= int64_t( 1499 ) );
            ASSERT_TRUE( r.sourceFps >= 23.28 && r.sourceFps <= 24.72 );
        }
    ASSERT_EQ( 3, cancelledCases );   // 524/20, 700/10, 700/20; the literal input (521: 100 presented, renderer idle) is not one
}

TEST( PlaybackConformDropFrame, R24A1TheCarriedDebtIsBoundedAndClearedWithoutConform )
{
    // a held tick carries the whole frame it did not present; the next ordinary tick repays it as a one-frame step
    double debt = 0.0;
    const double held = playback_frame_range::conformDropFrameDelta( 1152.8, 1.584, true, debt );
    ASSERT_NEAR( 1153.384, 1152.8 + held, 1e-9 );
    ASSERT_NEAR( 1.0, debt, 1e-9 );
    const double repaid = playback_frame_range::conformDropFrameDelta( 1153.384, 0.192, true, debt );
    ASSERT_EQ( 1154, static_cast<int>( 1153.384 + repaid ) );
    ASSERT_NEAR( 1154.576, 1153.384 + repaid, 1e-9 );
    ASSERT_NEAR( 0.0, debt, 1e-12 );
    // r25 adversary A1 on 205b54cc: the debt never exceeds kConformMaxDebtFrames, and the cap never DISCARDS a granted frame.
    // A renderer that is always late (1.9 frames granted every tick) keeps the guard's pace: the position travels exactly
    // what was granted (less the debt still carried), presenting the next frame while the backlog fits the cap and skipping
    // only the frames beyond it -- the documented drop-frame catch-up, which is stall evidence, never a conform PASS.
    debt = 0.0;
    double position = 100.8;
    double grantedTotal = 0.0;
    int skips = 0;
    for( int t = 0; t < 200; ++t )
    {
        const double delta = playback_frame_range::conformDropFrameDelta( position, 1.9, true, debt );
        if( static_cast<int>( position + delta ) - static_cast<int>( position ) > 1 ) ++skips;
        position += delta;
        grantedTotal += 1.9;
        ASSERT_TRUE( debt <= playback_frame_range::kConformMaxDebtFrames + 1e-9 );
        ASSERT_NEAR( 100.8 + grantedTotal, position + debt, 1e-6 );
    }
    ASSERT_TRUE( skips > 0 );
    // without conform the debt is cleared and the grant is returned bit for bit
    const double g = 1.584;
    ASSERT_TRUE( sameBits( g, playback_frame_range::conformDropFrameDelta( 1152.8, g, false, debt ) ) );
    ASSERT_EQ( 0.0, debt );
    // with no debt the stateful form is the stateless one, bit for bit
    for( const double granted : { 0.192, 1.0, 1.2, 1.584, 1.999, 2.0, 2.13 } )
    {
        double none = 0.0;
        ASSERT_TRUE( sameBits( playback_frame_range::conformDropFrameDelta( 1152.8, granted, true ),
                               playback_frame_range::conformDropFrameDelta( 1152.8, granted, true, none ) ) );
    }
}
// REFERENCE-FRAME-PRESENTED-COUNT-LOOP-EXIT-1: the gui-smoke measured-play loop's stop decision for a frame-pinned capture.
// A timeline Reached is seen before the in-flight frames have presented; the loop must wait for the presented count.
TEST( PlaybackMeasuredLoopExit, ReachedWaitsForThePresentedCountOfAFramePinnedCapture )
{
    using playback_frame_range::PlayStopState;
    using playback_frame_range::measuredPlayLoopShouldStop;
    // Arguments: ( state, stressPending, target, presented, requiredSourceFrames, playStillRunning, consumedSourceFrames ). A
    // pinned capture's admitted window is 600 source frames here (required == target), the shape the capture script requests.
    // (Reached, target 600, presented 598) -> continue: the defect (master broke here, exit 11 with 0 frames written)
    ASSERT_TRUE( !measuredPlayLoopShouldStop( PlayStopState::Reached, false, 600, 598, 600, true, 600 ) );
    ASSERT_TRUE( !measuredPlayLoopShouldStop( PlayStopState::Reached, false, 600, 597, 600, true, 600 ) );
    ASSERT_TRUE( !measuredPlayLoopShouldStop( PlayStopState::Reached, false, 600, 0, 600, true, 600 ) );
    // (Reached, 600, 600) -> stop: exactly N
    ASSERT_TRUE( measuredPlayLoopShouldStop( PlayStopState::Reached, false, 600, 600, 600, true, 600 ) );
    ASSERT_TRUE( measuredPlayLoopShouldStop( PlayStopState::Reached, false, 600, 600, 600, false, 603 ) );
    // (not Reached, 600, 600) -> stop. This is NOT the present-path stop: that one fires only once programmaticPlayConsumed()
    // is true (MainWindow.cpp, the present path's `&& programmaticPlayConsumed()` clause), so after it stops Play the
    // evaluatePlayStop state is Reached with Play no longer running (asserted just above), never EndedEarly. EndedEarly is a
    // Play that ended BEFORE the source frames were consumed (the engine's own end, a user stop): the loop stops on it at once,
    // whatever the count. And a Continue (Play still running) is never a stop on its own.
    ASSERT_TRUE( measuredPlayLoopShouldStop( PlayStopState::EndedEarly, false, 600, 600, 600, false, 590 ) );
    ASSERT_TRUE( !measuredPlayLoopShouldStop( PlayStopState::Continue, false, 600, 600, 600, true, 590 ) );
    // target 0 (an unpinned play) with Reached -> stop, whatever the presented count, window, run state or timeline: unchanged
    for( const int64_t presented : { int64_t( 0 ), int64_t( 1 ), int64_t( 598 ), int64_t( 600 ), int64_t( 1000 ) } )
        for( const int64_t required : { int64_t( 0 ), int64_t( 480 ), int64_t( 600 ) } )
            for( const bool running : { false, true } )
                for( const int64_t pastWindow : { int64_t( 0 ), int64_t( 3 ), int64_t( 1000 ) } )
                    ASSERT_TRUE( measuredPlayLoopShouldStop( PlayStopState::Reached, false, 0, presented, required, running,
                                                             required + pastWindow ) );
    // the timeout -> stop, pinned or not, short of the target or not: the safety net still bounds the loop
    for( const int64_t target : { int64_t( 0 ), int64_t( 600 ) } )
        for( const int64_t presented : { int64_t( 0 ), int64_t( 598 ), int64_t( 600 ) } )
            for( const bool running : { false, true } )
            {
                ASSERT_TRUE( measuredPlayLoopShouldStop( PlayStopState::SafetyTimeout, false, target, presented, 600, running, 600 ) );
                ASSERT_TRUE( measuredPlayLoopShouldStop( PlayStopState::EndedEarly, false, target, presented, 600, running, 590 ) );
                ASSERT_TRUE( measuredPlayLoopShouldStop( PlayStopState::PaceTooSlow, false, target, presented, 600, running, 590 ) );
            }
    // the clip-lifecycle stress still holds a Reached back, pinned or not; the other stops are not held back
    ASSERT_TRUE( !measuredPlayLoopShouldStop( PlayStopState::Reached, true, 0, 0, 600, true, 600 ) );
    ASSERT_TRUE( !measuredPlayLoopShouldStop( PlayStopState::Reached, true, 600, 600, 600, true, 600 ) );
    ASSERT_TRUE( measuredPlayLoopShouldStop( PlayStopState::SafetyTimeout, true, 600, 598, 600, true, 600 ) );
}

// adversary A2 (7f0f6d58): a pinned target beyond the admitted window (--seconds shorter than N / fps: 20 s at 24 fps admits 480
// source frames, the target is 600) was never reachable inside the window; the loop keeps today's decision (stop at the Reached,
// the exit-11 mismatch) and never plays on past the admitted window. The wait is only for a target the window covers.
TEST( PlaybackMeasuredLoopExit, ATargetBeyondTheAdmittedWindowStopsAtTheReachedAsBefore )
{
    using playback_frame_range::PlayStopState;
    using playback_frame_range::measuredPlayLoopShouldStop;
    ASSERT_TRUE( measuredPlayLoopShouldStop( PlayStopState::Reached, false, 600, 480, 480, true, 480 ) );
    ASSERT_TRUE( measuredPlayLoopShouldStop( PlayStopState::Reached, false, 600, 478, 480, true, 480 ) );
    ASSERT_TRUE( measuredPlayLoopShouldStop( PlayStopState::Reached, false, 601, 598, 600, true, 600 ) );
    // the window covers the target (required >= target): the wait applies
    ASSERT_TRUE( !measuredPlayLoopShouldStop( PlayStopState::Reached, false, 600, 598, 601, true, 601 ) );
    ASSERT_TRUE( !measuredPlayLoopShouldStop( PlayStopState::Reached, false, 480, 478, 480, true, 480 ) );
}

// adversary A3 (7f0f6d58): presents can only still arrive while Play runs. A Play that already ended (the cut-out stop) with the
// count short is the terminal exit-11 mismatch at once, not a wait for a frozen count that ends as PLAY_SAFETY_TIMEOUT (exit 14).
TEST( PlaybackMeasuredLoopExit, APlayThatAlreadyEndedWithAShortCountStopsAtOnce )
{
    using playback_frame_range::PlayStopState;
    using playback_frame_range::measuredPlayLoopShouldStop;
    ASSERT_TRUE( measuredPlayLoopShouldStop( PlayStopState::Reached, false, 480, 479, 480, false, 480 ) );
    ASSERT_TRUE( measuredPlayLoopShouldStop( PlayStopState::Reached, false, 600, 0, 600, false, 600 ) );
    // while Play still runs the same observation waits
    ASSERT_TRUE( !measuredPlayLoopShouldStop( PlayStopState::Reached, false, 480, 479, 480, true, 480 ) );
}

TEST( PlaybackMeasuredLoopExit, TheLoopOutlastsATimelineReachedAndEndsAtExactlyNOrTheSafetyTimeout )
{
    using playback_frame_range::PlayStopState;
    // The real decision (evaluatePlayStop) feeding the predicate, with 3 frames still in flight when the timeline
    // consumes its 600th source frame. The old loop (break on Reached) ends at 598; the new one ends at 600.
    // static constexpr: std::min binds these by reference, which would ODR-use an automatic local inside the captureless
    // lambda below (ill-formed; adversary A1 on 7f0f6d58). A static has no capture to need.
    static constexpr int64_t kTarget = 600, kRequired = 600, kSafetyMs = 35000;
    auto run = []( int64_t target, int64_t firstPresentMs, bool oldRule, int64_t *endedAtMs ) -> int64_t
    {
        int64_t presented = 0;
        for( int64_t ms = 0;; ms += 10 )
        {
            const int64_t consumed = std::min<int64_t>( kRequired, ms / 10 );                      // the timeline: 1 frame / 10 ms
            presented = ms < firstPresentMs ? 0 : std::min<int64_t>( kRequired, ( ms - firstPresentMs ) / 10 + 1 );   // lags
            const PlayStopState s = playback_frame_range::evaluatePlayStop( consumed, kRequired, true, ms, kSafetyMs );
            const bool stop = oldRule ? ( s != PlayStopState::Continue )
                                      : playback_frame_range::measuredPlayLoopShouldStop( s, false, target, presented, kRequired, true,
                                                                                          consumed );
            if( stop ) { *endedAtMs = ms; return presented; }
        }
    };
    int64_t endedAt = 0;
    ASSERT_EQ( 598, run( kTarget, 30, true, &endedAt ) );     // master: stops 2 short at the Reached, the exit-11 shape
    ASSERT_TRUE( run( kTarget, 30, true, &endedAt ) < kTarget );
    ASSERT_EQ( kTarget, run( kTarget, 30, false, &endedAt ) );
    ASSERT_TRUE( endedAt <= kSafetyMs );
    // unpinned: both rules end at the same observation with the same count, byte for byte
    int64_t endedOld = 0, endedNew = 0;
    ASSERT_EQ( run( 0, 30, true, &endedOld ), run( 0, 30, false, &endedNew ) );
    ASSERT_EQ( endedOld, endedNew );
    // a pinned target that is never presented (the present path never fires) ends at the SAFETY TIMEOUT, never a hang:
    // evaluatePlayStop turns a Reached seen past the deadline into SafetyTimeout, which the predicate always stops on.
    ASSERT_TRUE( playback_frame_range::evaluatePlayStop( 600, kRequired, true, kSafetyMs + 1, kSafetyMs ) == PlayStopState::SafetyTimeout );
    ASSERT_TRUE( playback_frame_range::measuredPlayLoopShouldStop( PlayStopState::SafetyTimeout, false, kTarget, 598, kRequired, true,
                                                                   kRequired ) );
}

// r3 (Grok CoS G1 on ee8f00bc): a simulated measured-play loop shared by the lag and stall tests below. One poll per 10 ms;
// the timeline consumes one source frame per poll (consumed = ms / 10). Two timeline models:
//  - Paced: the timeline runs on past the admitted window while Play runs (the paced playbackHandling tick);
//  - Hold: the timeline holds at the window (playbackHandling's unpaced isolated hold once programmaticPlayConsumed()).
// `lag` frames are in flight: source frame k is due to present at ( k + lag ) * 10 ms, so the highest source frame whose present
// is due is due = max( 0, ms / 10 - lag ), capped at the window in the Hold model (no source frame past the window is decoded).
// presentedOf( due ) is the present path's COUNT for that (identity for a pure lag; a stall freezes it, drops skip some); no
// present arrives once Play stopped. The present-path stop is modelled as MainWindow.cpp
// does it: once presented >= target, the source frames are consumed and Play is still checked, Play stops (the count is
// then frozen). playEndsAtConsumed > 0: the engine ends Play itself (cut-out) once the timeline reaches that frame.
// Rules: Old = master's inline break (any non-Continue state, the existing test's model); R2 = this card's r2 predicate,
// i.e. the r3 predicate NOT told how far the timeline ran (consumed pinned to the window); New = the r3 predicate as wired.
namespace measured_loop_r3
{
using playback_frame_range::PlayStopState;
enum class Rule { Old, R2, New };
enum class Timeline { Paced, Hold };
struct LoopEnd { int64_t presented = 0; int64_t consumed = 0; int64_t ms = 0;
                 PlayStopState state = PlayStopState::Continue; bool playRunning = true; };
constexpr int64_t kSafetyMs = 35000;
template<typename PresentedOf>
LoopEnd run( Rule rule, Timeline timeline, int64_t target, int64_t required, int64_t lag, int64_t playEndsAtConsumed,
             PresentedOf presentedOf )
{
    LoopEnd e;
    bool playRunning = true;
    int64_t presented = 0, consumed = 0;
    for( int64_t ms = 0;; ms += 10 )
    {
        if( playRunning )
        {
            consumed = ms / 10;
            if( timeline == Timeline::Hold ) consumed = std::min( consumed, required );
            if( playEndsAtConsumed > 0 && consumed >= playEndsAtConsumed ) { consumed = playEndsAtConsumed; playRunning = false; }
            int64_t due = std::max<int64_t>( 0, ms / 10 - lag );
            if( timeline == Timeline::Hold ) due = std::min( due, required );
            presented = presentedOf( due );
            if( playRunning && target > 0 && presented >= target && consumed >= required ) playRunning = false;  // present stop
        }
        const PlayStopState s = playback_frame_range::evaluatePlayStop( consumed, required, playRunning, ms, kSafetyMs );
        bool stop = false;
        switch( rule )
        {
        case Rule::Old: stop = s != PlayStopState::Continue; break;
        case Rule::R2:
            stop = playback_frame_range::measuredPlayLoopShouldStop( s, false, target, presented, required, playRunning, required );
            break;
        case Rule::New:
            stop = playback_frame_range::measuredPlayLoopShouldStop( s, false, target, presented, required, playRunning, consumed );
            break;
        }
        if( stop )
        {
            e.presented = presented; e.consumed = consumed; e.ms = ms; e.state = s; e.playRunning = playRunning;
            return e;
        }
    }
}
// a pure lag: every due source frame presents, one present per frame (presented == due)
inline int64_t everyDueFramePresents( int64_t due ) { return due; }
}

// G1(a): the frames in flight at the Reached, parameterized. For 1 to 6 frames in flight, and for a lag larger than the whole
// remaining window (6 in flight on a 4-frame window, so nothing has presented at the Reached), the r3 rule ends at exactly the
// target and the old inline rule ends short by the lag -- on both timeline models.
TEST( PlaybackMeasuredLoopExit, TheLagParameterizedLoopEndsAtExactlyTheTargetWhereTheOldRuleEndsShort )
{
    using namespace measured_loop_r3;
    struct Case { int64_t target; int64_t lag; };
    const Case cases[] = { { 600, 1 }, { 600, 2 }, { 600, 3 }, { 600, 4 }, { 600, 5 }, { 600, 6 }, { 4, 6 } };
    int checked = 0;
    for( const Case &c : cases )
        for( const Timeline timeline : { Timeline::Paced, Timeline::Hold } )
        {
            const int64_t lag = c.lag;
            const LoopEnd fresh = run( Rule::New, timeline, c.target, c.target, lag, 0, everyDueFramePresents );
            ASSERT_EQ( c.target, fresh.presented );
            ASSERT_TRUE( fresh.state == PlayStopState::Reached );
            ASSERT_TRUE( fresh.ms <= kSafetyMs );
            ASSERT_TRUE( fresh.consumed - c.target <= lag );                  // ran past the window by the in-flight frames only
            ASSERT_TRUE( fresh.consumed - c.target < playback_frame_range::kMeasuredPlayMaxFramesInFlight );
            const LoopEnd old = run( Rule::Old, timeline, c.target, c.target, lag, 0, everyDueFramePresents );
            ASSERT_TRUE( old.presented < c.target );                          // the exit-11 shape
            // by value: ASSERT_EQ binds `const auto &`, and std::max returns a reference to its (temporary) argument
            const int64_t oldPresentedAtTheReached = std::max<int64_t>( 0, c.target - lag );
            ASSERT_EQ( oldPresentedAtTheReached, old.presented );
            ASSERT_EQ( c.target, old.consumed );                              // it broke at the first Reached
            ++checked;
        }
    ASSERT_EQ( 14, checked );
}

// G1(b): presents stall or skip after the Reached while Play still runs. The loop must end by the Play-ended / exit-11 shape
// (state Reached, presented short of the target) or by the SafetyTimeout, and never run the timeline on past the admitted window
// beyond the frames that can be in flight (kMeasuredPlayMaxFramesInFlight). RED on r2's predicate, which was not told how far
// the timeline ran: on a paced timeline it played on to the SafetyTimeout, 2900 source frames past the window.
TEST( PlaybackMeasuredLoopExit, StalledOrSkippedPresentsAfterTheReachedNeverPlayPastTheAdmittedWindow )
{
    using namespace measured_loop_r3;
    using playback_frame_range::kMeasuredPlayMaxFramesInFlight;
    static constexpr int64_t kTarget = 600, kRequired = 600, kLag = 3;
    // the count freezes 2 short (598) while Play still runs
    auto frozen = []( int64_t due ) { return std::min<int64_t>( kRequired - 2, due ); };
    // the present path never reaches N: it never presents at all
    auto never = []( int64_t ) { return int64_t( 0 ); };
    // presents skip after the Reached: past source frame 597 only every 8th due frame presents (drops)
    auto skipping = []( int64_t due )
    {
        return due <= kRequired - kLag ? due : ( kRequired - kLag ) + ( due - ( kRequired - kLag ) ) / 8;
    };
    struct Stall { const char *name; int64_t ( *presentedOf )( int64_t ); };
    const Stall stalls[] = { { "frozen", frozen }, { "never", never }, { "skipping", skipping } };
    int checked = 0;
    for( const Stall &st : stalls )
    {
        // Paced: the r3 rule stops at the observation that sees the timeline kMeasuredPlayMaxFramesInFlight past the window,
        // Play still running, the count short -> the exit-11 mismatch.
        const LoopEnd paced = run( Rule::New, Timeline::Paced, kTarget, kRequired, kLag, 0, st.presentedOf );
        ASSERT_TRUE( paced.state == PlayStopState::Reached );
        ASSERT_TRUE( paced.playRunning );
        ASSERT_TRUE( paced.presented < kTarget );
        ASSERT_EQ( kRequired + kMeasuredPlayMaxFramesInFlight, paced.consumed );
        ASSERT_TRUE( paced.ms <= kSafetyMs );
        // r2's rule (not told how far the timeline ran) played on past the window: to the SafetyTimeout for a frozen or absent
        // count, or until it made up the dropped presents with source frames from past the pinned window (skipping: 24 past).
        const LoopEnd r2 = run( Rule::R2, Timeline::Paced, kTarget, kRequired, kLag, 0, st.presentedOf );
        ASSERT_TRUE( r2.state == PlayStopState::SafetyTimeout || r2.presented == kTarget );
        ASSERT_TRUE( r2.consumed - kRequired > kMeasuredPlayMaxFramesInFlight );   // the defect r3 fixes
        // Hold: the timeline never leaves the window, so the wait is bounded by the SafetyTimeout alone, at the window
        const LoopEnd held = run( Rule::New, Timeline::Hold, kTarget, kRequired, kLag, 0, st.presentedOf );
        ASSERT_TRUE( held.state == PlayStopState::SafetyTimeout );
        ASSERT_TRUE( held.presented < kTarget );
        ASSERT_EQ( kRequired, held.consumed );
        ASSERT_TRUE( held.ms <= kSafetyMs + 10 );
        // the engine ends Play itself (cut-out) 2 frames past the window while the count is short: the Play-ended path ends the
        // loop at that very observation (Reached, Play no longer running, the count short -> exit 11), never a wait
        const LoopEnd cut = run( Rule::New, Timeline::Paced, kTarget, kRequired, kLag, kRequired + 2, st.presentedOf );
        ASSERT_TRUE( cut.state == PlayStopState::Reached );
        ASSERT_TRUE( !cut.playRunning );
        ASSERT_TRUE( cut.presented < kTarget );
        ASSERT_EQ( kRequired + 2, cut.consumed );
        ASSERT_EQ( ( kRequired + 2 ) * 10, cut.ms );
        ++checked;
    }
    ASSERT_EQ( 3, checked );
}

// r4 (Grok G4 on c5a5d488 = adversary pass 3 A1 on 38c05d4b, reopened by the revert of 6e9145fb): a simulated measured-play
// loop that tracks WHICH source frame each present shows. Paced timeline from source frame `start`: at poll ms the playhead is
// on start + ms / 10 and consumed = ms / 10 + 1 (the start frame included). `lag` frames are in flight: source frame k presents
// at ( k - start + lag ) * 10 ms, in order, except the one `dropped` frame, which never presents (a drop-frame tick that skips
// it). The present-path stop is modelled as MainWindow.cpp does it: once presented >= target, the source frames are consumed
// and Play is still checked, Play stops on THAT present (the slider is pinned to its frame). The loop's stop is the wired
// predicate; the run's success is the strict exit-11 check, judged on pinnedCaptureObservedFrames with the in-window count the
// present path keeps (sourceFrameInsideAdmittedWindow).
namespace measured_loop_r4
{
using playback_frame_range::PlayStopState;
struct PinnedEnd { int64_t presented = 0; int64_t windowPresented = 0; int64_t lastFrame = -1; int64_t consumed = 0; int64_t ms = 0;
                   PlayStopState state = PlayStopState::Continue; bool playRunning = true; int64_t observed = 0; bool success = false; };
constexpr int64_t kSafetyMs = 35000;
inline PinnedEnd run( int64_t start, int64_t target, int64_t required, int64_t lag, int64_t dropped )
{
    PinnedEnd e;
    bool playRunning = true;
    int64_t presented = 0, windowPresented = 0, lastFrame = -1, consumed = 0, next = start;
    for( int64_t ms = 0;; ms += 10 )
    {
        if( playRunning )
        {
            consumed = ms / 10 + 1;
            const int64_t dueLast = start + ms / 10 - lag;
            for( ; playRunning && next <= dueLast; ++next )
            {
                if( next == dropped ) continue;
                ++presented;
                if( playback_frame_range::sourceFrameInsideAdmittedWindow( next, true, start, required ) ) ++windowPresented;
                lastFrame = next;
                if( target > 0 && presented >= target && consumed >= required ) playRunning = false;   // the present stop
            }
        }
        const PlayStopState s = playback_frame_range::evaluatePlayStop( consumed, required, playRunning, ms, kSafetyMs );
        if( playback_frame_range::measuredPlayLoopShouldStop( s, false, target, presented, required, playRunning, consumed ) )
        {
            e.presented = presented; e.windowPresented = windowPresented; e.lastFrame = lastFrame; e.consumed = consumed; e.ms = ms;
            e.state = s; e.playRunning = playRunning;
            e.observed = playback_frame_range::pinnedCaptureObservedFrames( target, presented, windowPresented );
            e.success = target > 0 && e.observed == target;
            return e;
        }
    }
}
}

// G4: ONE dropped present after the first Reached, on the Paced timeline. The frames still in flight at the Reached are the
// last `lag` frames of the admitted window; dropping any one of them leaves the count one short, the wait (correctly) keeps
// Play running, and the first source frame PAST the window (start + required) completes the count and stops Play. The loop
// must never report success on that: the run ends by the not-met path (exit 11, observed = target - 1). The count-only rule
// (c5a5d488's strict check) passed it -- the silent wrong frame where master failed loudly with exit 11. Also adversary pass
// 3 A1's own input (frame 100 dropped long before the Reached), two window starts (0 and 240), and the no-drop controls.
TEST( PlaybackMeasuredLoopExit, ADroppedPresentAfterTheReachedIsNeverMadeUpByAFramePastTheAdmittedWindow )
{
    using namespace measured_loop_r4;
    using playback_frame_range::kMeasuredPlayMaxFramesInFlight;
    static constexpr int64_t kTarget = 600, kRequired = 600;
    int dropAfterReached = 0, dropBeforeReached = 0, controls = 0;
    for( const int64_t start : { int64_t( 0 ), int64_t( 240 ) } )
    {
        const int64_t windowLast = start + kRequired - 1;
        for( int64_t lag = 0; lag <= 6; ++lag )
        {
            // the control: nothing dropped, the count completes on the window's last frame, and that is a success
            const PinnedEnd ok = run( start, kTarget, kRequired, lag, -1 );
            ASSERT_TRUE( ok.success );
            ASSERT_EQ( kTarget, ok.observed );
            ASSERT_EQ( windowLast, ok.lastFrame );
            ASSERT_TRUE( ok.state == PlayStopState::Reached );
            ++controls;
            // the drops: each frame still in flight at the first Reached (lag of them), then pass 3 A1's frame 100
            std::vector<int64_t> drops;
            for( int64_t k = windowLast - lag + 1; k <= windowLast; ++k ) drops.push_back( k );
            drops.push_back( start + 100 );
            for( const int64_t dropped : drops )
            {
                const PinnedEnd e = run( start, kTarget, kRequired, lag, dropped );
                ASSERT_EQ( kTarget, e.presented );                    // the raw count did reach N ...
                ASSERT_EQ( windowLast + 1, e.lastFrame );              // ... on the first source frame past the window
                ASSERT_TRUE( e.lastFrame >= start + kRequired );
                ASSERT_TRUE( e.presented == kTarget );                 // so the count-only rule (c5a5d488) called it a success
                ASSERT_TRUE( !e.success );                             // never a success: the not-met path, exit 11
                ASSERT_EQ( kTarget - 1, e.observed );                  // `not met; target=600 observed=599`
                ASSERT_TRUE( e.state == PlayStopState::Reached );
                ASSERT_TRUE( !e.playRunning );
                ASSERT_TRUE( e.consumed - kRequired < kMeasuredPlayMaxFramesInFlight );   // the wait did see it (the defect's path)
                ASSERT_TRUE( e.ms <= kSafetyMs );
                if( dropped == start + 100 ) ++dropBeforeReached; else ++dropAfterReached;
            }
        }
    }
    ASSERT_EQ( 2 * ( 1 + 2 + 3 + 4 + 5 + 6 ), dropAfterReached );
    ASSERT_EQ( 14, dropBeforeReached );
    ASSERT_EQ( 14, controls );

    // Grok's witness: the wait itself still runs on (the predicate is not the guard) ...
    for( int64_t c = 600; c <= 615; ++c )
        ASSERT_TRUE( !playback_frame_range::measuredPlayLoopShouldStop( PlayStopState::Reached, false, 600, 599, 600, true, c ) );
    // ... and a present of ANY source frame from 600 to 615 is outside the 0..599 window, so it never counts toward the capture
    for( int64_t frame = 600; frame <= 615; ++frame )
        ASSERT_TRUE( !playback_frame_range::sourceFrameInsideAdmittedWindow( frame, true, 0, 600 ) );
    ASSERT_TRUE( playback_frame_range::sourceFrameInsideAdmittedWindow( 599, true, 0, 600 ) );
    ASSERT_TRUE( playback_frame_range::sourceFrameInsideAdmittedWindow( 0, true, 0, 600 ) );
    // the window has a LOWER bound too, and a seek during the wait moves neither end (adversary pass 4 A4 / A5 on 6e9145fb):
    // A4: window 0..599, a forward seek to 700 during the wait: 700 is past the window, whatever highWater became
    ASSERT_TRUE( !playback_frame_range::sourceFrameInsideAdmittedWindow( 700, true, 0, 600 ) );
    // A5: window 240..839 (start 240, 600 required): a backward seek's 120 is below it, 839 is its last frame, 840 is past it
    ASSERT_TRUE( !playback_frame_range::sourceFrameInsideAdmittedWindow( 120, true, 240, 600 ) );
    ASSERT_TRUE( !playback_frame_range::sourceFrameInsideAdmittedWindow( 239, true, 240, 600 ) );
    ASSERT_TRUE( playback_frame_range::sourceFrameInsideAdmittedWindow( 240, true, 240, 600 ) );
    ASSERT_TRUE( playback_frame_range::sourceFrameInsideAdmittedWindow( 839, true, 240, 600 ) );
    ASSERT_TRUE( !playback_frame_range::sourceFrameInsideAdmittedWindow( 840, true, 240, 600 ) );
    // no admitted window, or an unarmed counter: nothing is inside (fail closed)
    ASSERT_TRUE( !playback_frame_range::sourceFrameInsideAdmittedWindow( 10, true, 0, 0 ) );
    ASSERT_TRUE( !playback_frame_range::sourceFrameInsideAdmittedWindow( 10, false, 0, 600 ) );
    // pass 6 A8 (minor): no inclusive end is formed, so a window near INT64_MAX does not overflow
    const int64_t nearMax = std::numeric_limits<int64_t>::max() - 10;
    ASSERT_TRUE( playback_frame_range::sourceFrameInsideAdmittedWindow( std::numeric_limits<int64_t>::max(), true, nearMax, 600 ) );
    ASSERT_TRUE( !playback_frame_range::sourceFrameInsideAdmittedWindow( std::numeric_limits<int64_t>::max(), true, 0, 600 ) );
}

// Adversary pass 6 on bcac2010 (A1, A2; both major, introduced by bcac2010's rule, which judged only the LAST present: a
// completing present outside the window made the count read one short, nothing else). A present sequence is folded the way the
// present path counts it (raw count, in-window count, last frame) and judged by pinnedCaptureObservedFrames. Each A-item input
// is RED on bcac2010's rule (modelled in-test as lastOnlyRule) and GREEN on the in-window count.
namespace measured_loop_r4
{
struct Fold { int64_t presented = 0; int64_t windowPresented = 0; int64_t last = -1; };
inline Fold fold( const std::vector<int64_t> &frames, int64_t start, int64_t required )
{
    Fold f;
    for( const int64_t frame : frames )
    {
        ++f.presented;
        if( playback_frame_range::sourceFrameInsideAdmittedWindow( frame, true, start, required ) ) ++f.windowPresented;
        f.last = frame;
    }
    return f;
}
inline std::vector<int64_t> framesFromTo( int64_t first, int64_t last )
{
    std::vector<int64_t> v;
    for( int64_t k = first; k <= last; ++k ) v.push_back( k );
    return v;
}
// bcac2010's rule: the raw count, less one when the LAST present lay outside [start, start + required - 1]
inline int64_t lastOnlyRule( const Fold &f, int64_t start, int64_t required )
{
    return ( f.last < start || f.last > start + required - 1 ) ? f.presented - 1 : f.presented;
}
}
TEST( PlaybackMeasuredLoopExit, ASeekOutOfTheWindowOrARawCountAboveNIsNeverThePinnedCapture )
{
    using namespace measured_loop_r4;
    using playback_frame_range::pinnedCaptureObservedFrames;
    static constexpr int64_t kTarget = 600, kRequired = 600;
    // A1: frames 0..598 (599 presents), a backward seek presents 100, then frame 700 completes the stop: raw 601
    std::vector<int64_t> a1 = framesFromTo( 0, 598 );
    a1.push_back( 100 );
    a1.push_back( 700 );
    const Fold f1 = fold( a1, 0, kRequired );
    ASSERT_EQ( 601, f1.presented );
    ASSERT_EQ( 600, f1.windowPresented );
    ASSERT_EQ( kTarget, lastOnlyRule( f1, 0, kRequired ) );                              // RED on bcac2010: a success
    ASSERT_TRUE( pinnedCaptureObservedFrames( kTarget, f1.presented, f1.windowPresented ) != kTarget );
    ASSERT_EQ( 601, pinnedCaptureObservedFrames( kTarget, f1.presented, f1.windowPresented ) );   // `observed=601`, as master
    // A2: frames 0..596 (597), a seek presents 700, then back: 598 and 599 complete the count. raw 600, last 599 (inside)
    std::vector<int64_t> a2 = framesFromTo( 0, 596 );
    a2.push_back( 700 );
    a2.push_back( 598 );
    a2.push_back( 599 );
    const Fold f2 = fold( a2, 0, kRequired );
    ASSERT_EQ( 600, f2.presented );
    ASSERT_EQ( 599, f2.windowPresented );
    ASSERT_EQ( 599, f2.last );
    ASSERT_EQ( kTarget, lastOnlyRule( f2, 0, kRequired ) );                              // RED on bcac2010: a success
    ASSERT_EQ( 599, pinnedCaptureObservedFrames( kTarget, f2.presented, f2.windowPresented ) );   // `observed=599`
    // the same two shapes on an offset window 240..839
    std::vector<int64_t> a2Offset = framesFromTo( 240, 836 );
    a2Offset.push_back( 120 );
    a2Offset.push_back( 838 );
    a2Offset.push_back( 839 );
    const Fold f3 = fold( a2Offset, 240, kRequired );
    ASSERT_EQ( 600, f3.presented );
    ASSERT_TRUE( pinnedCaptureObservedFrames( kTarget, f3.presented, f3.windowPresented ) != kTarget );
    // controls: every present inside the window is judged exactly as before this card (the raw count)
    const Fold ok = fold( framesFromTo( 0, 599 ), 0, kRequired );
    ASSERT_EQ( kTarget, pinnedCaptureObservedFrames( kTarget, ok.presented, ok.windowPresented ) );
    std::vector<int64_t> repaint = framesFromTo( 0, 599 );
    repaint.push_back( 599 );                                                            // a repaint inside: raw 601, all inside
    const Fold rp = fold( repaint, 0, kRequired );
    ASSERT_EQ( 601, pinnedCaptureObservedFrames( kTarget, rp.presented, rp.windowPresented ) );
    const Fold shortRun = fold( framesFromTo( 0, 597 ), 0, kRequired );
    ASSERT_EQ( 598, pinnedCaptureObservedFrames( kTarget, shortRun.presented, shortRun.windowPresented ) );
    // the pure rule: equal to the target only when presented == windowPresented == target
    for( int64_t presented = 595; presented <= 605; ++presented )
        for( int64_t windowPresented = 590; windowPresented <= presented; ++windowPresented )
        {
            const bool met = pinnedCaptureObservedFrames( kTarget, presented, windowPresented ) == kTarget;
            ASSERT_EQ( presented == kTarget && windowPresented == kTarget, met );
        }
}

// r8 (the r7 venue run on 970ef3f9: Bachelor, clip id M16-1243, startFrame 120, gate wb_locked, target 480, exit 11 with
// `target=480 observed=470`, `10 of 480 presents ... outside the admitted window starting at frame 120 (last presented frame 609)`).
// The app log of that job shows Play presenting 121..609 with 9 frames skipped by drawFrameReady's
// forward-only guard (`draw_frame_ready.skip_backward`): 325 334 339 347 350 420 428 450 599. For each, request_state of the NEXT
// frame's request reads render_thread_rendering_at_request=0 and ready_slot_count_at_request=1: the skipped frame was already
// rendered and READY when the next one finished, and the acquire took the newer one first. Frame 120 was on screen when Play began
// (paused present), and Play's first tick advances off it, so no Play present ever shows it, while r4's window [120, 599] counted it:
// a run with no fault at all could reach only 479 in-window presents. The present path stopped Play on the RAW count (480 at frame
// 609) while the gate judged the in-window count (470).
// The replay: Play presents from start + 1 (`firstPlayFrame` overrides it); the playhead leads the present by kTimelineLead frames;
// at each frame in `bothReadyAt` that frame and the next are both ready at one acquire, readySlotPreferred picks one (frames double
// as request serials: f was requested before f + 1), the other is acquired next, and the forward-only guard skips it when it is
// older than the frame on screen. The present-path stop is modelled as MainWindow.cpp wires it: the raw count reached the target,
// the source frames are consumed, AND pinnedPresentStopCount reached the target.
// r8 fix 1 (adversary pass 8 on 77fa2218; the measured venue Play ran drop_frame=0 -- `playback_smoke.start drop_frame=0` -- and the
// `automation.pacing_isolated ... drop_frame=1` line is logged at gui-smoke-entry, before the capture's drop-frame-off setting
// applies, so oldest-first for a pinned capture in drop-frame mode is a harmless extension, not the venue's cause). The replay also
// models the measured-play loop's poll after each present (measuredPlayLoopShouldStop on the Reached state once the counter has
// consumed the required frames, fed pinnedPresentStopCount as runGuiPlaybackSmoke feeds it), and `holdFrame` the unpaced
// isolated hold (the playhead never passes it).
namespace measured_loop_r8
{
using playback_frame_range::PinnedWindowPresents;
struct Replay { PinnedWindowPresents w; int64_t raw = 0; int64_t last = -1; int64_t skipped = 0; bool stopped = false;
                bool loopStopped = false; int64_t stopFrame = -1; int64_t observed = 0; bool met = false; };
constexpr int64_t kTimelineLead = 2;
inline bool contains( const std::vector<int64_t> &v, int64_t x )
{
    for( const int64_t y : v ) if( y == x ) return true;
    return false;
}
inline Replay replay( int64_t start, int64_t target, int64_t required, int64_t lastFrame, const std::vector<int64_t> &bothReadyAt,
                      bool oldestFirst, int64_t firstPlayFrame = -1, int64_t holdFrame = -1 )
{
    Replay r;
    auto present = [&]( int64_t frame )
    {
        if( r.stopped ) return;
        if( r.last >= 0 && frame < r.last ) { ++r.skipped; return; }   // drawFrameReady's forward-only guard (skip_backward)
        r.last = frame;
        ++r.raw;
        r.w.arm( playback_frame_range::pinnedWindowFirstFrame( start ), required, target );
        r.w.notePresent( frame );
        const int64_t playhead = holdFrame >= 0 && frame + kTimelineLead > holdFrame ? holdFrame : frame + kTimelineLead;
        const int64_t consumed = playhead - start + 1;
        if( target > 0 && r.raw >= target && consumed >= required
         && playback_frame_range::pinnedPresentStopCount( r.w ) >= target )
        {
            r.stopped = true;
            r.stopFrame = frame;
            return;
        }
        if( consumed >= required
         && playback_frame_range::measuredPlayLoopShouldStop( playback_frame_range::PlayStopState::Reached, false, target,
                                                              playback_frame_range::pinnedPresentStopCount( r.w ), required, true,
                                                              consumed ) )
        {
            r.stopped = r.loopStopped = true;
            r.stopFrame = frame;
        }
    };
    for( int64_t f = firstPlayFrame >= 0 ? firstPlayFrame : start + 1; f <= lastFrame && !r.stopped; ++f )
    {
        if( contains( bothReadyAt, f ) )
        {
            const bool newerFirst = playback_frame_range::readySlotPreferred( oldestFirst, true, static_cast<uint64_t>( f + 1 ),
                                                                              static_cast<uint64_t>( f ) );
            present( newerFirst ? f + 1 : f );
            present( newerFirst ? f : f + 1 );
            ++f;
        }
        else
            present( f );
    }
    r.observed = playback_frame_range::pinnedWindowObservedFrames( target, r.w );
    r.met = target > 0 && r.observed == target;
    return r;
}
}

TEST( PlaybackMeasuredLoopExit, TheVenueSequenceNeverStopsOnARawCountAndEveryFramePlayPresentsEveryWindowFrame )
{
    using namespace measured_loop_r8;
    static constexpr int64_t kStart = 120, kTarget = 480, kRequired = 480;
    const std::vector<int64_t> venuePairs = { 325, 334, 339, 347, 350, 420, 428, 450, 599 };

    // 0. On r4's window [120, 599] the venue sequence is the hub's reading: 480 presents, the last at frame 609, 10 window frames
    //    missing (120 and the nine skipped) and 10 presents past the window.
    {
        std::vector<int64_t> presents;
        for( int64_t f = kStart + 1; f <= 609; ++f )
            if( !contains( venuePairs, f ) ) presents.push_back( f );
        int64_t inWindow = 0;
        for( const int64_t f : presents )
            if( playback_frame_range::sourceFrameInsideAdmittedWindow( f, true, kStart, kRequired ) ) ++inWindow;
        ASSERT_EQ( 480, static_cast<int64_t>( presents.size() ) );
        ASSERT_EQ( 470, inWindow );
        ASSERT_EQ( 10, kRequired - inWindow );
    }

    // 1. The venue run as it ran (newest ready frame first). The stop must NOT fire on the raw count (970ef3f9 stopped Play on the
    //    480th raw present, frame 609): at 600 only 471 distinct pinned-window frames ([121, 600]: 121..600 less the nine skipped)
    //    were shown. r8 fix 1 (adversary A7): the first present outside the window (601) loses the capture for good, so the
    //    measured-play loop ends the wait there -- on the not-met path -- instead of letting Play run on toward 16 frames past it.
    const Replay venue = replay( kStart, kTarget, kRequired, 609, venuePairs, false );
    ASSERT_EQ( 9, venue.skipped );
    ASSERT_TRUE( venue.stopped );                                      // RED on 77fa2218: no stop through 609
    ASSERT_TRUE( venue.loopStopped );                                  // the loop's stop, never the present path's count
    ASSERT_EQ( 601, venue.stopFrame );
    ASSERT_EQ( 472, venue.raw );
    ASSERT_EQ( 121, venue.w.windowStart );
    ASSERT_EQ( 471, venue.w.distinct );
    ASSERT_EQ( 1, venue.w.outside );
    ASSERT_EQ( 471, venue.observed );
    ASSERT_TRUE( !venue.met );

    // 2. The same ready pairs, acquired the way a pinned capture now acquires (oldest ready first; in drop-frame mode too, a harmless
    //    extension: the venue's measured Play ran drop_frame=0): no frame is skipped, the 480th distinct pinned-window frame is 600 (= start + N, the frame the capture
    //    script names), Play stops on it, nothing outside the window was presented, and the capture is met.
    const bool pinnedDropFramePlayOldestFirst = playback_frame_range::playbackAcquiresOldestReadyFirst( true, true, true );
    ASSERT_TRUE( pinnedDropFramePlayOldestFirst );                     // RED on 77fa2218: drop-frame Play took the newest first
    const Replay ordered = replay( kStart, kTarget, kRequired, 609, venuePairs, pinnedDropFramePlayOldestFirst );
    ASSERT_EQ( 0, ordered.skipped );
    ASSERT_TRUE( ordered.stopped );
    ASSERT_EQ( kStart + kTarget, ordered.stopFrame );
    ASSERT_EQ( kTarget, ordered.raw );
    ASSERT_EQ( 0, ordered.w.outside );
    ASSERT_EQ( 0, ordered.w.repeats );
    ASSERT_EQ( kTarget, ordered.w.distinct );
    ASSERT_EQ( kTarget, ordered.observed );
    ASSERT_TRUE( ordered.met );

    // 3. A perfect every-frame run (nothing ready out of order): Play presents 121..600 and that is met. On 970ef3f9 (window
    //    [120, 599]) the 480th raw present was 600, outside its window, and only 479 counted: a run with no fault failed exit 11.
    const Replay perfect = replay( kStart, kTarget, kRequired, 640, {}, true );
    ASSERT_TRUE( perfect.stopped );
    ASSERT_EQ( 600, perfect.stopFrame );
    ASSERT_EQ( 480, perfect.raw );
    ASSERT_EQ( 0, perfect.w.outside );
    ASSERT_TRUE( perfect.met );
    // and on any window start (0, 240) and lead
    for( const int64_t start : { int64_t( 0 ), int64_t( 240 ) } )
    {
        const Replay p = replay( start, kTarget, kRequired, start + 700, {}, true );
        ASSERT_TRUE( p.met );
        ASSERT_EQ( start + kTarget, p.stopFrame );
    }

    // 4. A Play that ALSO presents the start frame (adversary A3: drop-frame Play's first tick can grant less than a frame, and the
    //    start refresh submits it). It is the frame already on screen when Play began: a REPEAT, never a pinned-window frame and
    //    never an out-of-window present, so the run is judged on 121..600 like any other and is met; it is never counted.
    const Replay withStart = replay( kStart, kTarget, kRequired, 640, {}, true, kStart );
    ASSERT_TRUE( withStart.stopped );
    ASSERT_EQ( 600, withStart.stopFrame );
    ASSERT_EQ( 0, withStart.w.outside );                               // RED on 77fa2218: outside 1, observed 481
    ASSERT_EQ( 1, withStart.w.repeats );
    ASSERT_EQ( kTarget, withStart.w.distinct );
    ASSERT_EQ( kTarget, withStart.observed );
    ASSERT_TRUE( withStart.met );

    // 5. A repeated present of a window frame is never counted again, and a present outside the window never counts.
    PinnedWindowPresents w;
    w.arm( playback_frame_range::pinnedWindowFirstFrame( kStart ), kRequired, kTarget );
    ASSERT_EQ( 121, w.windowStart );
    ASSERT_EQ( 600, w.identityFrame );
    ASSERT_EQ( 0, w.distinct );
    w.notePresent( 300 );
    w.notePresent( 300 );
    w.notePresent( 121 );
    w.notePresent( 121 );
    ASSERT_EQ( 2, w.distinct );
    ASSERT_EQ( 2, w.repeats );
    ASSERT_EQ( 2, playback_frame_range::pinnedPresentStopCount( w ) );
    w.notePresent( 120 );                                              // the start frame after a window present: outside (r9 A3)
    ASSERT_EQ( 2, w.repeats );                                         // RED on eaa5c9e0: 3 (a repeat at any time)
    ASSERT_EQ( 1, w.outside );
    w.notePresent( 601 );
    w.notePresent( 600 );
    ASSERT_EQ( 3, w.distinct );
    ASSERT_EQ( 2, w.outside );
    // the arm is once: a later arm never moves the window or resets the count
    w.arm( 0, 10, 10 );
    ASSERT_EQ( 121, w.windowStart );
    ASSERT_EQ( 3, w.distinct );
    // an unarmed ledger counts nothing inside (fail closed)
    PinnedWindowPresents unarmed;
    unarmed.notePresent( 121 );
    ASSERT_EQ( 0, unarmed.distinct );
    ASSERT_EQ( 1, unarmed.outside );
    // N in-window frames plus an out-of-window present is never met (observed above the target, as before this round)
    PinnedWindowPresents over;
    over.arm( 1, 3, 3 );
    over.notePresent( 1 );
    over.notePresent( 7 );
    over.notePresent( 2 );
    over.notePresent( 3 );
    ASSERT_EQ( 3, over.distinct );
    ASSERT_EQ( 4, playback_frame_range::pinnedWindowObservedFrames( 3, over ) );

    // 6. The acquire order: oldest first in every-frame Play and in a pinned capture's Play (drop-frame or not); unpinned drop-frame
    //    Play and a paused redraw keep the newest first.
    ASSERT_TRUE( playback_frame_range::playbackAcquiresOldestReadyFirst( true, false, false ) );
    ASSERT_TRUE( playback_frame_range::playbackAcquiresOldestReadyFirst( true, false, true ) );
    ASSERT_TRUE( !playback_frame_range::playbackAcquiresOldestReadyFirst( true, true, false ) );
    ASSERT_TRUE( !playback_frame_range::playbackAcquiresOldestReadyFirst( false, false, true ) );
    ASSERT_TRUE( !playback_frame_range::playbackAcquiresOldestReadyFirst( false, true, true ) );
    ASSERT_TRUE( playback_frame_range::readySlotPreferred( true, false, 9, 0 ) );     // the first ready slot is always taken
    ASSERT_TRUE( playback_frame_range::readySlotPreferred( false, false, 9, 0 ) );
    ASSERT_TRUE( playback_frame_range::readySlotPreferred( true, true, 210, 211 ) );   // oldest first: 325 (serial 210) wins
    ASSERT_TRUE( !playback_frame_range::readySlotPreferred( true, true, 211, 210 ) );
    ASSERT_TRUE( playback_frame_range::readySlotPreferred( false, true, 211, 210 ) );  // newest first: unchanged
    ASSERT_TRUE( !playback_frame_range::readySlotPreferred( false, true, 210, 211 ) );
}

// r8 fix 1 (adversary pass 8 on 77fa2218): the pinned window [start + 1, start + N] and everything that bounds the Play agree on
// it. Each block is RED on 77fa2218's rules (the RED stubs) and green on the fix.
TEST( PlaybackMeasuredLoopExit, R8Fix1TheCaptureEndsOnItsIdentityFrameAndNeverWaitsOnALostCapture )
{
    using namespace measured_loop_r8;
    using playback_frame_range::PinnedWindowPresents;
    static constexpr int64_t kStart = 120, kTarget = 480, kRequired = 480;

    // A1: the unpaced isolated hold. The counter counts the start frame, so it has consumed the required 480 frames at 599; a
    //     pinned capture holds only once the playhead is on the identity frame 600 (consumed 481), so 600 is presented and met.
    //     77fa2218 held at 599: 600 was never presented, 479 distinct, no stop until the safety timeout.
    int64_t holdFrame = -1;
    for( int64_t p = kStart; p < kStart + 2 * kRequired && holdFrame < 0; ++p )
    {
        const int64_t consumed = p - kStart + 1;
        if( consumed >= kRequired && playback_frame_range::pinnedUnpacedHoldReached( kTarget, consumed, kRequired ) )
            holdFrame = p;
    }
    ASSERT_EQ( kStart + kTarget, holdFrame );                          // RED on 77fa2218: 599
    const Replay unpaced = replay( kStart, kTarget, kRequired, holdFrame, {}, true, -1, holdFrame );
    ASSERT_TRUE( unpaced.stopped );
    ASSERT_EQ( kStart + kTarget, unpaced.stopFrame );
    ASSERT_TRUE( unpaced.met );
    // an unpinned run holds exactly as before, at the required source frames
    ASSERT_TRUE( playback_frame_range::pinnedUnpacedHoldReached( 0, kRequired, kRequired ) );
    ASSERT_TRUE( !playback_frame_range::pinnedUnpacedHoldReached( kTarget, kRequired, kRequired ) );
    ASSERT_TRUE( playback_frame_range::pinnedUnpacedHoldReached( kTarget, kRequired + 1, kRequired ) );

    // A2: the identity frame start + N must exist and lie before the clip's last frame (the engine's end-of-clip stop can end Play
    //     before the last frame's present is credited). A 480-frame clip (last index 479) or a 481-frame one from frame 0 is
    //     refused up front; the venue (from 120, cut-out 937) is admitted; an unpinned run is never refused here.
    ASSERT_TRUE( !playback_frame_range::pinnedIdentityFrameAdmitted( 0, 480, 479 ) );   // RED on 77fa2218: admitted
    ASSERT_TRUE( !playback_frame_range::pinnedIdentityFrameAdmitted( 0, 480, 480 ) );
    ASSERT_TRUE( playback_frame_range::pinnedIdentityFrameAdmitted( 0, 480, 481 ) );
    ASSERT_TRUE( playback_frame_range::pinnedIdentityFrameAdmitted( kStart, kTarget, 936 ) );
    ASSERT_TRUE( !playback_frame_range::pinnedIdentityFrameAdmitted( 500, 480, 936 ) );
    ASSERT_TRUE( playback_frame_range::pinnedIdentityFrameAdmitted( 0, 0, 10 ) );
    ASSERT_TRUE( !playback_frame_range::pinnedIdentityFrameAdmitted( 900, 480, 10 ) );  // start past the last frame

    // A4: N distinct window frames whose LAST present is not the identity frame (a backfill of 4 after 5) never stops Play and is
    //     never met: the capture would save frame 4, not start + N. A later present of the identity frame credits it.
    PinnedWindowPresents backfill;
    backfill.arm( 1, 5, 5 );
    for( const int64_t f : { int64_t( 1 ), int64_t( 2 ), int64_t( 3 ), int64_t( 5 ), int64_t( 4 ) } ) backfill.notePresent( f );
    ASSERT_EQ( 5, backfill.distinct );
    ASSERT_EQ( 4, playback_frame_range::pinnedPresentStopCount( backfill ) );          // RED on 77fa2218: 5, Play stopped on 4
    ASSERT_EQ( 4, playback_frame_range::pinnedWindowObservedFrames( 5, backfill ) );   // RED on 77fa2218: 5, met
    backfill.notePresent( 5 );                                                         // a repeat of the identity frame
    ASSERT_EQ( 5, playback_frame_range::pinnedPresentStopCount( backfill ) );
    ASSERT_EQ( 5, playback_frame_range::pinnedWindowObservedFrames( 5, backfill ) );

    // A7: once a present fell outside the window the capture can never be met, so the stop count reaches the target and the
    //     measured-play loop ends at its next Reached poll (consumed only 1 past the window: the timeline was seeked to 900) on the
    //     not-met path, instead of waiting while consumed() -- which never counts a seek -- stays under 16 past the window.
    PinnedWindowPresents seeked;
    seeked.arm( 121, 480, 480 );
    for( int64_t f = 121; f <= 598; ++f ) seeked.notePresent( f );
    seeked.notePresent( 900 );
    seeked.notePresent( 901 );
    ASSERT_EQ( 480, playback_frame_range::pinnedPresentStopCount( seeked ) );          // RED on 77fa2218: 478
    ASSERT_TRUE( playback_frame_range::measuredPlayLoopShouldStop( playback_frame_range::PlayStopState::Reached, false, 480,
                                                                   playback_frame_range::pinnedPresentStopCount( seeked ), 480,
                                                                   true, 481 ) );
    ASSERT_EQ( 478, playback_frame_range::pinnedWindowObservedFrames( 480, seeked ) );
}

// GUI-SMOKE-PACED-STOP-STARVATION-1: the paced measured-loop hold. A paced automation Play holds its timeline at the required
// source frames only while the measured loop is armed for the open session, and never for a pinned capture or an unpaced run.
TEST( PlaybackPacedMeasuredHold, TheTruthTableHoldsOnlyAnArmedUnpinnedPacedIsolatedPlayAtOrPastItsRequiredFrames )
{
    using playback_frame_range::pacedMeasuredHoldReached;
    static constexpr int64_t kRequired = 1499;
    // held: consumed == required and consumed > required, unpinned (target 0 or negative)
    ASSERT_TRUE( pacedMeasuredHoldReached( true, false, true, 0, kRequired, kRequired ) );
    ASSERT_TRUE( pacedMeasuredHoldReached( true, false, true, 0, kRequired + 1, kRequired ) );
    ASSERT_TRUE( pacedMeasuredHoldReached( true, false, true, 0, 2859, kRequired ) );
    ASSERT_TRUE( pacedMeasuredHoldReached( true, false, true, -1, kRequired, kRequired ) );
    // never held: not isolated (the interactive app), unpaced (CUDA-HEADROOM-1 owns it), not armed, pinned, no requirement, short
    ASSERT_TRUE( !pacedMeasuredHoldReached( false, false, true, 0, kRequired, kRequired ) );
    ASSERT_TRUE( !pacedMeasuredHoldReached( true, true, true, 0, kRequired, kRequired ) );
    ASSERT_TRUE( !pacedMeasuredHoldReached( true, false, false, 0, kRequired, kRequired ) );
    ASSERT_TRUE( !pacedMeasuredHoldReached( true, false, true, 1, kRequired + 1, kRequired ) );
    ASSERT_TRUE( !pacedMeasuredHoldReached( true, false, true, 480, 2859, kRequired ) );
    ASSERT_TRUE( !pacedMeasuredHoldReached( true, false, true, 0, kRequired, 0 ) );
    ASSERT_TRUE( !pacedMeasuredHoldReached( true, false, true, 0, kRequired, -1 ) );
    ASSERT_TRUE( !pacedMeasuredHoldReached( true, false, true, 0, kRequired - 1, kRequired ) );
    ASSERT_TRUE( !pacedMeasuredHoldReached( true, false, true, 0, 0, kRequired ) );
}

namespace paced_starvation_model
{
// Receipt 8bcdb433 (Bachelor M16-1457 native fullscreen, paced): required 1499 of a 2859-frame clip, and the measured loop's
// stop check starved -- its last check before the clip end came at frame ~1400, the next only at the clip end (2858). The model
// runs the drop-frame engine's tick as playbackHandling does (engineTick: the paced hold, else the request at the pace fps, its
// landing clamped by the paced hold (r2), fed to the real SourceFrameAdvanceCounter, never past the clip's last frame) and the
// measured loop's stop check only at the scheduled ticks; the check that sees Reached stops the loop, which disarms the hold,
// and the tail ticks after it run disarmed. r1 fix iteration 2 (adversary pass 2 A1 on 8bfb3448): the model's ticks are real
// requests (1.02 and 3 frames per tick at 60 fps), so a crossing tick is capped the way the engine's is.
struct Run
{
    int64_t consumedAtStop = -1;   // consumed at the check that stopped the loop (-1: never stopped)
    bool loopStopped = false;
    int64_t heldTicks = 0;
    int64_t consumedAfterTail = -1;
};
static constexpr int64_t kRequired = 1499;
static constexpr int64_t kClipFrames = 2859;
static constexpr double kFps = 60.0;
// false = held (no advance). r2 (hub ruling): the tick is the engine's own drop-frame tick (advanceDropFrameTick, no Loop, the
// request fps x timeDiff / 1000 from the fractional position, clamped at the clip's last frame), then, while the paced hold applies,
// the landing clamp playbackHandling applies to it (pacedMeasuredHoldLanding), then the real counter fed from that position.
inline bool engineTick( playback_frame_range::SourceFrameAdvanceCounter &counter, double &position, int timeDiffMs, double fps,
                        bool unpaced, bool armed, int64_t target, int64_t required, int cutOutValue = static_cast<int>( kClipFrames ) )
{
    if( playback_frame_range::pacedMeasuredHoldReached( true, unpaced, armed, target, counter.consumed(), required ) ) return false;
    playback_frame_range::DropFrameTickResult tick = playback_frame_range::advanceDropFrameTick(
        position, fps * static_cast<double>( timeDiffMs ) / 1000.0, 1, cutOutValue, false );
    // r6 (the #905 merge): as playbackHandling, the landing and the counter read the tick's correctedStart and whether it lapped
    if( playback_frame_range::pacedMeasuredHoldApplies( true, unpaced, armed, target, required ) )
        playback_frame_range::pacedMeasuredHoldLandTick( tick, playback_frame_range::pacedMeasuredHoldLanding(
            tick.correctedStart, tick, counter.highWater, counter.consumed(), required ) );
    position = tick.position;
    counter.noteEngineTick( tick.correctedStart, position, playback_frame_range::dropFrameTickLapped( tick ) );
    return true;
}
// the frame the slider (and so the render) is on: setValue( int ) truncates the drop-frame position
inline int64_t renderedFrame( double position ) { return static_cast<int64_t>( static_cast<int>( position ) ); }
// the frame the counter credits for the same position (SourceFrameAdvanceCounter's rounding)
inline int64_t countedFrame( double position ) { return static_cast<int64_t>( std::floor( position + 1e-9 ) ); }
inline Run run( int timeDiffMs, bool unpaced, int64_t targetPresentedFrames, int64_t tailTicks )
{
    static constexpr int64_t kChecks[] = { 50, 400, 900, 1400, 2858 };
    Run r;
    playback_frame_range::SourceFrameAdvanceCounter counter;
    counter.begin( 0 );   // the counter counts the start frame
    double position = 0.0;
    bool armed = true;
    size_t nextCheck = 0;
    for( int64_t tick = 0; tick <= 2858 && !r.loopStopped; ++tick )
    {
        if( !engineTick( counter, position, timeDiffMs, kFps, unpaced, armed, targetPresentedFrames, kRequired ) ) ++r.heldTicks;
        if( nextCheck < sizeof( kChecks ) / sizeof( kChecks[0] ) && tick == kChecks[nextCheck] )
        {
            ++nextCheck;
            const int64_t consumed = counter.consumed();
            const playback_frame_range::PlayStopState state = consumed >= kRequired
                ? playback_frame_range::PlayStopState::Reached : playback_frame_range::PlayStopState::Continue;
            if( playback_frame_range::measuredPlayLoopShouldStop( state, false, targetPresentedFrames, 0, kRequired, true, consumed ) )
            {
                r.loopStopped = true;
                r.consumedAtStop = consumed;
            }
        }
    }
    armed = false;   // the loop's exit disarms the hold
    for( int64_t tick = 0; tick < tailTicks; ++tick )
        engineTick( counter, position, timeDiffMs, kFps, unpaced, armed, targetPresentedFrames, kRequired );
    r.consumedAfterTail = counter.consumed();
    return r;
}
}

TEST( PlaybackPacedMeasuredHold, AStarvedStopCheckSeesTheRequiredFrameAndTheTailPlaysOnOnceDisarmed )
{
    using namespace paced_starvation_model;
    for( const int timeDiffMs : { 17, 50 } )   // 1.02 frames per tick, and a drop-frame step of 3, at 60 fps
    {
        const Run r = run( timeDiffMs, false, 0, 180 );
        ASSERT_TRUE( r.loopStopped );
        // RED on fbd46832 (no paced hold): the check at 2858 (or 900) saw the timeline far past the window, up to the clip end
        ASSERT_EQ( kRequired, r.consumedAtStop );   // r1 iteration 2: exactly the required frames, the crossing tick capped
        ASSERT_TRUE( r.heldTicks > 0 );
        ASSERT_TRUE( playback_frame_range::measuredPlayLoopShouldStop( playback_frame_range::PlayStopState::Reached, false, 0, 0,
                                                                       kRequired, true, r.consumedAtStop ) );
        // disarmed, the timeline advances again at the paced request: the visual-capture tail plays
        // r3: qualified -- the file's anonymous namespace has its own kFps (24), and the unqualified name was ambiguous (r2's build)
        const int64_t tailFrames = static_cast<int64_t>( 180.0 * paced_starvation_model::kFps * timeDiffMs / 1000.0 );
        ASSERT_TRUE( r.consumedAfterTail >= r.consumedAtStop + tailFrames - 1 );
        ASSERT_TRUE( r.consumedAfterTail <= r.consumedAtStop + tailFrames + 1 );
    }
}

// r1 fix iteration 1 (adversary A1 on 57d1ab08): the hold runs before a tick, so a drop-frame tick after a long GUI gap asked for
// fps x timeDiff / 1000 frames and carried the timeline past the requirement in one step (required 1500, consumed 1499, 1000 ms at
// 60 fps: 1559). The tick's span is capped while the paced hold applies; engineTick applies a tick the way the engine does (the
// request at the same fps from the fractional position, the real counter fed from that position, the start frame counted).
// r1 fix iteration 2 (adversary pass 2 A1 on 8bfb3448): from a fractional position (1498.99) a whole-frame shortfall still landed
// on 1500.01, consumed required + 1; the travel owed is measured from the position, so every crossing lands on required exactly.
TEST( PlaybackPacedMeasuredHold, R1A1ALongGapDropFrameTickNeverCarriesTheTimelinePastTheRequiredFrames )
{
    using paced_starvation_model::engineTick;
    using playback_frame_range::SourceFrameAdvanceCounter;
    const auto counterAt = []( double position )   // consumed counted from start frame 0 up to the playhead's position
    {
        SourceFrameAdvanceCounter counter;
        counter.begin( 0 );
        counter.noteEngineTick( 0.0, position, false );
        return counter;
    };
    // the adversaries' inputs: 60 fps, required 1500, one 1000 ms tick, from position 1498 (pass 1) and 1498.99 (pass 2), both
    // consumed 1499
    for( const double start : { 1498.0, 1498.99 } )
    {
        SourceFrameAdvanceCounter counter = counterAt( start );
        ASSERT_EQ( 1499, counter.consumed() );
        double position = start;
        ASSERT_TRUE( engineTick( counter, position, 1000, 60.0, false, true, 0, 1500 ) );
        ASSERT_EQ( 1500, counter.consumed() );   // RED on 57d1ab08 (no cap): 1559 / 1560; on 8bfb3448 from 1498.99: 1501
        const double heldAt = position;
        ASSERT_TRUE( !engineTick( counter, position, 1000, 60.0, false, true, 0, 1500 ) );   // the next tick holds there
        ASSERT_EQ( 1500, counter.consumed() );
        ASSERT_TRUE( position == heldAt );
    }
    // the class: any gap, any start short of the requirement (whole and fractional, just under a frame boundary), the paced fps of
    // the venue clips: the requirement is reached, exactly
    for( const double fps : { 23.976, 25.0, 29.97, 59.94, 60.0, 120.0 } )
        for( const int gapMs : { 1, 8, 17, 33, 100, 250, 1000, 5000, 22000 } )
            for( const double start : { 1450.0, 1490.5, 1497.0, 1497.99, 1498.0, 1498.5, 1498.99, 1498.999999 } )
            {
                SourceFrameAdvanceCounter counter = counterAt( start );
                double position = start;
                for( int t = 0; t < 4000 && counter.consumed() < 1500; ++t )
                    engineTick( counter, position, gapMs, fps, false, true, 0, 1500 );
                ASSERT_EQ( 1500, counter.consumed() );
                ASSERT_EQ( 1499, paced_starvation_model::renderedFrame( position ) );   // r2: the hold freezes ON the frame it counted
                ASSERT_TRUE( !engineTick( counter, position, gapMs, fps, false, true, 0, 1500 ) );
            }
}

// r2 (hub ruling HUB-TICK 20261127T0957Z; r1 adversary pass 3 on 21b6d81e). r1 capped the crossing tick's MILLISECOND span, which
// cannot land exactly: A1, 25 fps from 498.79999999998023 (consumed 499, required 500) an 8 ms tick lands on 498.9999999999802,
// which the counter credits as frame 499 (floor( p + 1e-9 )) while the slider truncates it to 498, so the hold froze one frame short
// of what it counted; A2, at 3000 fps one ms is three frames (22 owed -> 8 ms -> 24 frames: consumed 75002 of 75000). The advanced
// POSITION is clamped in frames instead, inside the completing frame, where both roundings agree.
TEST( PlaybackPacedMeasuredHold, R2TheCrossingTickLandsInsideTheCompletingFrameAtAnyFps )
{
    using paced_starvation_model::engineTick;
    using paced_starvation_model::renderedFrame;
    using paced_starvation_model::countedFrame;
    using playback_frame_range::SourceFrameAdvanceCounter;
    const auto counterAt = []( double position )   // consumed counted from start frame 0 up to the playhead's position
    {
        SourceFrameAdvanceCounter counter;
        counter.begin( 0 );
        counter.noteEngineTick( 0.0, position, false );
        return counter;
    };
    // A1: 25 fps, 1000-frame clip, consumed 499, required 500, position 498.79999999998023, one 8 ms tick
    {
        SourceFrameAdvanceCounter counter = counterAt( 498.79999999998023 );
        ASSERT_EQ( 499, counter.consumed() );
        double position = 498.79999999998023;
        ASSERT_TRUE( engineTick( counter, position, 8, 25.0, false, true, 0, 500, 1000 ) );
        ASSERT_EQ( 500, counter.consumed() );
        ASSERT_EQ( 499, countedFrame( position ) );
        ASSERT_EQ( 499, renderedFrame( position ) );   // RED on 21b6d81e: 498 (the slider never requests frame 499)
        const double heldAt = position;
        ASSERT_TRUE( !engineTick( counter, position, 8, 25.0, false, true, 0, 500, 1000 ) );   // held, ON the rendered frame
        ASSERT_TRUE( position == heldAt );
        ASSERT_EQ( 499, renderedFrame( position ) );
    }
    // A2: 3000 fps, 90000-frame clip, consumed 74978, required 75000, position 74977 (22 owed), one 8 ms tick (24 frames)
    {
        SourceFrameAdvanceCounter counter = counterAt( 74977.0 );
        ASSERT_EQ( 74978, counter.consumed() );
        double position = 74977.0;
        ASSERT_TRUE( engineTick( counter, position, 8, 3000.0, false, true, 0, 75000, 90000 ) );
        ASSERT_EQ( 75000, counter.consumed() );   // RED on 21b6d81e: 75002
        ASSERT_EQ( 74999, renderedFrame( position ) );
        ASSERT_EQ( 74999, countedFrame( position ) );
        ASSERT_TRUE( !engineTick( counter, position, 8, 3000.0, false, true, 0, 75000, 90000 ) );
        ASSERT_EQ( 75000, counter.consumed() );
    }
    // the sweep: every venue fps and above 1000 fps, every gap, start offsets around each boundary (on it, inside, just under it,
    // inside the counter's epsilon band, just past it), one and several frames owed: consumed lands on the requirement exactly,
    // the counted and the rendered frame are the completing frame, and the next tick holds there
    static constexpr int64_t kRequired = 75000;
    static constexpr int kCutOut = 90000;
    int64_t rows = 0;
    int64_t alreadyMet = 0;   // one frame owed from inside the epsilon band: the counter already credits the completing frame
    for( const double fps : { 23.976, 25.0, 29.97, 60.0, 120.0, 1000.0, 3000.0 } )
        for( const int gapMs : { 1, 8, 17, 33, 100, 250, 1000 } )
            for( const int64_t owedWhole : { int64_t( 1 ), int64_t( 2 ), int64_t( 22 ), int64_t( 500 ) } )
                for( const double offset : { 0.0, 1.0e-12, 0.2, 0.5, 0.79999999998023, 0.99, 0.999999, 0.9999999995, 0.99999999999 } )
                {
                    const double start = static_cast<double>( kRequired - owedWhole - 1 ) + offset;
                    SourceFrameAdvanceCounter counter = counterAt( start );
                    if( counter.consumed() >= kRequired )
                    {
                        ASSERT_EQ( 1, owedWhole );
                        ++alreadyMet;
                        continue;
                    }
                    double position = start;
                    for( int t = 0; t < 600000 && counter.consumed() < kRequired; ++t )
                        ASSERT_TRUE( engineTick( counter, position, gapMs, fps, false, true, 0, kRequired, kCutOut ) );
                    ASSERT_EQ( kRequired, counter.consumed() );
                    ASSERT_EQ( kRequired - 1, countedFrame( position ) );
                    ASSERT_EQ( kRequired - 1, renderedFrame( position ) );
                    ASSERT_TRUE( !engineTick( counter, position, gapMs, fps, false, true, 0, kRequired, kCutOut ) );
                    ++rows;
                }
    ASSERT_EQ( 7 * 7 * 2, alreadyMet );   // the two epsilon-band offsets with one frame owed
    ASSERT_EQ( 7 * 7 * 4 * 9 - alreadyMet, rows );

    // disarmed (and every other case the hold does not apply to): the tick is bit for bit the engine's own, with no clamp
    for( const double fps : { 25.0, 60.0, 3000.0 } )
        for( const int gapMs : { 8, 1000 } )
            for( const double start : { 498.79999999998023, 74977.0, 74998.5 } )
            {
                const double request = fps * static_cast<double>( gapMs ) / 1000.0;
                const playback_frame_range::DropFrameTickResult bare =
                    playback_frame_range::advanceDropFrameTick( start, request, 1, kCutOut, false );
                // disarmed (the tail after the loop), unpaced (CUDA-HEADROOM-1's hold), pinned, not isolated: none applies
                ASSERT_TRUE( !playback_frame_range::pacedMeasuredHoldApplies( true, false, false, 0, kRequired ) );
                ASSERT_TRUE( !playback_frame_range::pacedMeasuredHoldApplies( true, true, true, 0, kRequired ) );
                ASSERT_TRUE( !playback_frame_range::pacedMeasuredHoldApplies( true, false, true, 480, kRequired ) );
                ASSERT_TRUE( !playback_frame_range::pacedMeasuredHoldApplies( false, false, true, 0, kRequired ) );
                ASSERT_TRUE( !playback_frame_range::pacedMeasuredHoldApplies( true, false, true, 0, 0 ) );
                for( const bool unpaced : { false, true } )
                    for( const bool armed : { false, true } )
                        for( const int64_t target : { int64_t( 0 ), int64_t( 480 ) } )
                        {
                            if( !unpaced && armed && target == 0 ) continue;   // the one case the hold applies to
                            SourceFrameAdvanceCounter counter = counterAt( start );
                            double position = start;
                            ASSERT_TRUE( engineTick( counter, position, gapMs, fps, unpaced, armed, target, kRequired, kCutOut ) );
                            ASSERT_TRUE( std::memcmp( &position, &bare.position, sizeof( double ) ) == 0 );
                        }
            }

    // pacedMeasuredHoldLanding's own truth table
    using playback_frame_range::pacedMeasuredHoldLanding;
    using playback_frame_range::DropFrameTickResult;
    const auto tickTo = []( double position, bool wrapped = false )
    {
        DropFrameTickResult t;
        t.position = position;
        t.wrapped = wrapped;
        t.wrapLaps = wrapped ? 1 : 0;   // r6: a wrap here is a real lap (#905's zero-lap fold is its own row, below)
        return t;
    };
    // (r3: the third argument is the counter's high-water mark; started at 0, consumed 1499 is high water 1498)
    ASSERT_TRUE( pacedMeasuredHoldLanding( 1498.0, tickTo( 1558.0 ), 1498, 1499, 1500 ) == 1499.5 );        // past: clamped inside
    ASSERT_TRUE( pacedMeasuredHoldLanding( 1498.0, tickTo( 1499.25 ), 1498, 1499, 1500 ) == 1499.25 );      // inside: unchanged
    ASSERT_TRUE( pacedMeasuredHoldLanding( 1498.0, tickTo( 1499.5 ), 1498, 1499, 1500 ) == 1499.5 );
    ASSERT_TRUE( pacedMeasuredHoldLanding( 1498.0, tickTo( 1499.0 - 5.0e-10 ), 1498, 1499, 1500 ) == 1499.0 );   // epsilon band: raised
    ASSERT_TRUE( pacedMeasuredHoldLanding( 1498.0, tickTo( 1498.9 ), 1498, 1499, 1500 ) == 1498.9 );        // short: unchanged
    ASSERT_TRUE( pacedMeasuredHoldLanding( 1498.0, tickTo( 1558.0, true ), 1498, 1499, 1500 ) == 1558.0 );  // a wrap is never counted
    ASSERT_TRUE( pacedMeasuredHoldLanding( 1498.0, tickTo( 1400.0 ), 1498, 1499, 1500 ) == 1400.0 );        // backward
    ASSERT_TRUE( pacedMeasuredHoldLanding( 1498.0, tickTo( 1558.0 ), 1499, 1500, 1500 ) == 1558.0 );        // already met
    ASSERT_TRUE( pacedMeasuredHoldLanding( 1498.0, tickTo( 1558.0 ), 1498, 1499, 0 ) == 1558.0 );           // no requirement
    ASSERT_TRUE( pacedMeasuredHoldLanding( 1498.0, tickTo( 1558.0 ), 0, 0, 1500 ) == 1558.0 );              // an unarmed counter
    ASSERT_TRUE( std::isnan( pacedMeasuredHoldLanding( 1498.0, tickTo( std::numeric_limits<double>::quiet_NaN() ), 1498, 1499, 1500 ) ) );
    ASSERT_TRUE( pacedMeasuredHoldLanding( std::numeric_limits<double>::quiet_NaN(), tickTo( 1558.0 ), 1498, 1499, 1500 ) == 1558.0 );
    // a counter started at 120 (the venue's identity start): consumed 1380 is high water 1499
    ASSERT_TRUE( pacedMeasuredHoldLanding( 1499.0, tickTo( 1530.0 ), 1499, 1380, 1381 ) == 1500.5 );
    // r3: a mark above the tick's start frame (a backward seek) is the completing frame's base, not the start frame
    ASSERT_TRUE( pacedMeasuredHoldLanding( 2000.0, tickTo( 2003.0 ), 3001, 1499, 1500 ) == 2003.0 );        // short of 3002: unchanged
    ASSERT_TRUE( pacedMeasuredHoldLanding( 3001.0, tickTo( 3004.0 ), 3001, 1499, 1500 ) == 3002.5 );
    // a playhead above the counter's high-water mark (an external jump) is rebased to it by the counter: the start frame is the mark
    {
        SourceFrameAdvanceCounter counter = counterAt( 100.0 );   // consumed 101, high water 100
        const DropFrameTickResult jumped = tickTo( 5000.0 );
        const double landed = pacedMeasuredHoldLanding( 3000.0, jumped, counter.highWater, counter.consumed(), 105 );
        ASSERT_TRUE( landed == 3004.5 );
        counter.noteEngineTick( 3000.0, landed, false );
        ASSERT_EQ( 105, counter.consumed() );
    }
    // r2 fix iteration 1 (adversary A1 on dad594f3): a backward seek. 60 fps, required 1500, cut 1..3000, high water 1498 (consumed
    // 1499) at 25000 ms of Play, the slider seeked to 0, then 50 ms ticks (3 frames each). From the tick's start frame alone the
    // completing frame read floor( 0 ) + 1 = 1: every tick was cut to 1.5, 2.5, 3.5 ... and the run timed out at 65000 ms
    // (PLAY_SAFETY_TIMEOUT) still on 1499. The mark is startFrame + consumed - 1 = 1498: the ticks pass through untouched and the
    // crossing lands inside 1499 on the same tick the unclamped engine crosses (it overshot to 1501).
    {
        static constexpr int kSafetyMs = 25000 * 2 + 15000;   // requested / kMinSustainedPaceFraction + kPlaySafetyMarginMs
        ASSERT_EQ( kSafetyMs, static_cast<int>( 25000 / playback_frame_range::kMinSustainedPaceFraction )
                                  + playback_frame_range::kPlaySafetyMarginMs );
        SourceFrameAdvanceCounter counter = counterAt( 1498.0 );
        ASSERT_EQ( 1499, counter.consumed() );
        SourceFrameAdvanceCounter bareCounter = counter;
        double position = 0.0;
        double barePosition = 0.0;
        int ticks = 0;
        int bareTicks = 0;
        while( ticks < 2000 && counter.consumed() < 1500 )
        {
            const double before = position;
            ASSERT_TRUE( engineTick( counter, position, 50, 60.0, false, true, 0, 1500, 3000 ) );
            ++ticks;
            if( counter.consumed() < 1500 )
                ASSERT_TRUE( position - before == 3.0 );   // short of the crossing, never cut
        }
        while( bareTicks < 2000 && bareCounter.consumed() < 1500 )
        {
            const double before = barePosition;
            barePosition = playback_frame_range::advanceDropFrameTick( barePosition, 3.0, 1, 3000, false ).position;
            bareCounter.noteEngineTick( before, barePosition, false );
            ++bareTicks;
        }
        ASSERT_EQ( 1500, counter.consumed() );
        ASSERT_EQ( 1499, renderedFrame( position ) );
        ASSERT_EQ( bareTicks, ticks );                      // RED on dad594f3: 1499 still at 2000 ticks
        ASSERT_EQ( 1501, bareCounter.consumed() );          // the unclamped engine overshoots on that tick
        ASSERT_TRUE( 25000 + ticks * 50 < kSafetyMs );
    }
}

// r3 (hub ruling HUB-TICK 20261127T1152Z): the landing's mark is the counter's real high-water mark (playbackHandling's one reviewed
// .highWater read), so a backward seek after an external forward jump is never throttled and never overshoots.
TEST( PlaybackPacedMeasuredHold, R3AJumpThenASeekBackLandsOnTheRealCompletingFrame )
{
    using paced_starvation_model::engineTick;
    using paced_starvation_model::renderedFrame;
    using paced_starvation_model::countedFrame;
    using playback_frame_range::SourceFrameAdvanceCounter;
    using playback_frame_range::pacedMeasuredHoldLanding;
    using playback_frame_range::DropFrameTickResult;
    const auto counterAt = []( double position )   // consumed counted from start frame 0 up to the playhead's position
    {
        SourceFrameAdvanceCounter counter;
        counter.begin( 0 );
        counter.noteEngineTick( 0.0, position, false );
        return counter;
    };
    const auto tickTo = []( double position, bool wrapped = false )
    {
        DropFrameTickResult t;
        t.position = position;
        t.wrapped = wrapped;
        return t;
    };
    // r3 (hub ruling HUB-TICK 20261127T1152Z; adversary A1 on 8b386cb9): a backward seek after an external forward jump. r2 read the
    // mark as startFrame + consumed - 1, below the real one; the landing now reads the counter's high-water mark, so it is exact.
    // The adversary's input: 60 fps, required 1500, cut 1..5000; begin( 0 ), a tick 0 -> 1497, an external jump 3000 -> 3001
    // (rebased: high water 3001, consumed 1499); at 25000 ms of Play a seek to 2000, then 3 frames per 50 ms. The completing frame
    // is 3002: the ticks pass through untouched and the crossing lands on 3002 on the same tick the unclamped engine crosses.
    // RED on 67dba94d: the completing frame read 2001, every tick was cut to about one frame, and 1499 still at 1000 ticks.
    {
        static constexpr int kSafetyMs = 25000 * 2 + 15000;
        SourceFrameAdvanceCounter counter;
        counter.begin( 0 );
        counter.noteEngineTick( 0.0, 1497.0, false );
        counter.noteEngineTick( 3000.0, 3001.0, false );
        ASSERT_EQ( 1499, counter.consumed() );
        ASSERT_EQ( 3001, counter.highWater );
        ASSERT_EQ( 0, counter.startFrame );
        SourceFrameAdvanceCounter bareCounter = counter;
        double position = 2000.0;
        double barePosition = 2000.0;
        int ticks = 0;
        int bareTicks = 0;
        int cutTicks = 0;
        while( ticks < 1000 && counter.consumed() < 1500 )
        {
            const double before = position;
            ASSERT_TRUE( engineTick( counter, position, 50, 60.0, false, true, 0, 1500, 5000 ) );
            ++ticks;
            if( counter.consumed() < 1500 && position - before != 3.0 ) ++cutTicks;
        }
        while( bareTicks < 1000 && bareCounter.consumed() < 1500 )
        {
            const double before = barePosition;
            barePosition = playback_frame_range::advanceDropFrameTick( barePosition, 3.0, 1, 5000, false ).position;
            bareCounter.noteEngineTick( before, barePosition, false );
            ++bareTicks;
        }
        ASSERT_EQ( 0, cutTicks );                           // RED on 67dba94d: every tick short of the crossing was cut
        ASSERT_EQ( 1500, counter.consumed() );              // RED on 67dba94d: 1499
        ASSERT_EQ( 334, bareTicks );                        // ceil( ( 3002 - 2000 ) / 3 )
        ASSERT_EQ( bareTicks, ticks );                      // RED on 67dba94d: 1000 (the loop's bound)
        ASSERT_EQ( 1500, bareCounter.consumed() );
        ASSERT_EQ( 3002, renderedFrame( position ) );
        ASSERT_EQ( 3002, countedFrame( position ) );
        ASSERT_TRUE( 25000 + ticks * 50 < kSafetyMs );      // 41700 ms: Reached, not PLAY_SAFETY_TIMEOUT
        ASSERT_TRUE( !engineTick( counter, position, 50, 60.0, false, true, 0, 1500, 5000 ) );   // held there
        ASSERT_EQ( 1500, counter.consumed() );
    }
    // the same jump-then-seek shape with one frame owed and with eight owed: exact either way (r2 under-read the one-owed case)
    for( const int64_t required : { int64_t( 103 ), int64_t( 110 ) } )
    {
        SourceFrameAdvanceCounter counter = counterAt( 100.0 );     // consumed 101, high water 100
        counter.noteEngineTick( 1000.0, 1001.0, false );            // an external jump to 1000 (rebased), then one frame: 102
        ASSERT_EQ( 102, counter.consumed() );
        ASSERT_EQ( 1001, counter.highWater );
        double position = 500.0;                                     // a seek back below the mark (1001)
        int ticks = 0;
        while( ticks < 2000 && counter.consumed() < required )
        {
            const double before = position;
            ASSERT_TRUE( engineTick( counter, position, 50, 60.0, false, true, 0, required, 3000 ) );
            ++ticks;
            ASSERT_TRUE( counter.consumed() <= required );
            if( counter.consumed() < required ) ASSERT_TRUE( position - before == 3.0 );   // never cut short of the crossing
        }
        ASSERT_EQ( required, counter.consumed() );
        const int64_t completing = 1001 + ( required - 102 );
        ASSERT_EQ( completing, renderedFrame( position ) );
        ASSERT_EQ( completing, countedFrame( position ) );
        ASSERT_EQ( static_cast<int>( ( completing - 500 + 2 ) / 3 ), ticks );   // the unclamped engine's ticks: ceil( travel / 3 )
    }
    // the eight-owed row as r2 had it
    {
        SourceFrameAdvanceCounter counter = counterAt( 100.0 );     // consumed 101, high water 100
        counter.noteEngineTick( 1000.0, 1001.0, false );            // an external jump to 1000 (rebased), then one frame: 102
        ASSERT_EQ( 102, counter.consumed() );
        double position = 500.0;                                     // a seek back below the mark (1001)
        int ticks = 0;
        while( ticks < 2000 && counter.consumed() < 110 )
        {
            const double before = position;
            ASSERT_TRUE( engineTick( counter, position, 50, 60.0, false, true, 0, 110, 3000 ) );
            ++ticks;
            ASSERT_TRUE( counter.consumed() <= 110 );
            if( counter.consumed() < 110 ) ASSERT_TRUE( position - before == 3.0 );   // 8 owed > 3 per tick: never cut
        }
        ASSERT_EQ( 110, counter.consumed() );
        ASSERT_EQ( 1009, renderedFrame( position ) );
        ASSERT_EQ( 170, ticks );                                     // the unclamped engine's ticks to the crossing: ceil( 510 / 3 )
    }
    // no overflow at the int64 extremes: the shortfall and the mark are formed exactly, and a landing short of them passes through
    ASSERT_TRUE( pacedMeasuredHoldLanding( 0.0, tickTo( 1000.0 ), 0, 1, std::numeric_limits<int64_t>::max() ) == 1000.0 );
    ASSERT_TRUE( pacedMeasuredHoldLanding( 0.0, tickTo( 1000.0 ), std::numeric_limits<int64_t>::max(), 1,
                                           std::numeric_limits<int64_t>::max() ) == 1000.0 );
    ASSERT_TRUE( pacedMeasuredHoldLanding( 0.0, tickTo( 1000.0 ), std::numeric_limits<int64_t>::min(),
                                           std::numeric_limits<int64_t>::min(), std::numeric_limits<int64_t>::max() ) == 1000.0 );
    // r2 advisory A2 (on 8b386cb9): at 2^53 the half-frame span is not representable; the tick passes through, never back to its start
    ASSERT_TRUE( pacedMeasuredHoldLanding( 9007199254740992.0, tickTo( 9007199254740994.0 ), 9007199254740992LL, 1, 2 )
                 == 9007199254740994.0 );
}

// r6 (the fork/master merge of PLAYBACK-FPS-METER-MONOTONIC-CLOCK-1, #905): the landing clamp reads #905's tick contract. The counter
// reads the tick's correctedStart and whether it LAPPED, and the present trace and slip histogram read its appliedFrames, so the clamp
// takes the same start, applies to a zero-lap fold of a stale Loop start (which #905 marks wrapped), and moves appliedFrames with it.
TEST( PlaybackPacedMeasuredHold, R6TheLandingReadsTheMergedTickContract )
{
    using playback_frame_range::DropFrameTickResult;
    using playback_frame_range::SourceFrameAdvanceCounter;
    using playback_frame_range::advanceDropFrameTick;
    using playback_frame_range::dropFrameTickLapped;
    using playback_frame_range::pacedMeasuredHoldLandTick;
    using playback_frame_range::pacedMeasuredHoldLanding;
    // a zero-lap fold: Loop, cut 1..50 (wrap at 49, width 49), a stale start 120 folds onto 22 (its own phase), then 5 frames
    {
        SourceFrameAdvanceCounter counter;
        counter.begin( 0 );
        counter.noteEngineTick( 0.0, 20.0, false );
        ASSERT_EQ( 21, counter.consumed() );
        ASSERT_EQ( 20, counter.highWater );
        const int64_t required = 23;
        DropFrameTickResult tick = advanceDropFrameTick( 120.0, 5.0, 1, 50, true );
        ASSERT_TRUE( tick.wrapped && tick.corrected && tick.wrapLaps == 0 && !dropFrameTickLapped( tick ) );
        ASSERT_TRUE( tick.correctedStart == 22.0 && tick.position == 27.0 && tick.appliedFrames == 5.0 );
        pacedMeasuredHoldLandTick( tick, pacedMeasuredHoldLanding( tick.correctedStart, tick, counter.highWater, counter.consumed(),
                                                                   required ) );
        ASSERT_TRUE( tick.position == 24.5 );          // RED before r6: a wrapped tick passed through, 27 (consumed 26 of 23)
        ASSERT_TRUE( tick.appliedFrames == 2.5 );
        counter.noteEngineTick( tick.correctedStart, tick.position, dropFrameTickLapped( tick ) );
        ASSERT_EQ( required, counter.consumed() );
        ASSERT_EQ( 24, paced_starvation_model::renderedFrame( tick.position ) );
    }
    // a plain crossing tick: the grant read by the trace and the histogram is the move the clamped tick kept
    {
        DropFrameTickResult tick = advanceDropFrameTick( 1498.0, 60.0, 1, 3000, false );
        ASSERT_TRUE( tick.correctedStart == 1498.0 && tick.position == 1558.0 && tick.appliedFrames == 60.0 );
        pacedMeasuredHoldLandTick( tick, pacedMeasuredHoldLanding( tick.correctedStart, tick, 1498, 1499, 1500 ) );
        ASSERT_TRUE( tick.position == 1499.5 );
        ASSERT_TRUE( tick.appliedFrames == 1.5 );      // RED with the position-only clamp: 60
    }
    // the epsilon band raises the landing; appliedFrames follows it
    {
        DropFrameTickResult tick = advanceDropFrameTick( 1498.0, 1.0 - 5.0e-10, 1, 3000, false );
        pacedMeasuredHoldLandTick( tick, pacedMeasuredHoldLanding( tick.correctedStart, tick, 1498, 1499, 1500 ) );
        ASSERT_TRUE( tick.position == 1499.0 );
        ASSERT_TRUE( tick.appliedFrames == 1.0 );
    }
    // a real lap is never clamped, and a landing the clamp did not move (or a NaN one) leaves the tick bit for bit
    {
        const DropFrameTickResult lapped = advanceDropFrameTick( 48.0, 3.0, 1, 50, true );
        ASSERT_TRUE( dropFrameTickLapped( lapped ) );
        ASSERT_TRUE( pacedMeasuredHoldLanding( lapped.correctedStart, lapped, 48, 49, 50 ) == lapped.position );
        DropFrameTickResult tick = lapped;
        pacedMeasuredHoldLandTick( tick, tick.position );
        ASSERT_TRUE( std::memcmp( &tick.position, &lapped.position, sizeof( double ) ) == 0 );
        ASSERT_TRUE( std::memcmp( &tick.appliedFrames, &lapped.appliedFrames, sizeof( double ) ) == 0 );
        pacedMeasuredHoldLandTick( tick, std::numeric_limits<double>::quiet_NaN() );
        ASSERT_TRUE( std::memcmp( &tick.position, &lapped.position, sizeof( double ) ) == 0 );
        ASSERT_TRUE( std::memcmp( &tick.appliedFrames, &lapped.appliedFrames, sizeof( double ) ) == 0 );
    }
}

TEST( PlaybackPacedMeasuredHold, APinnedOrUnpacedRunIsNeverHeldByThePacedHold )
{
    using namespace paced_starvation_model;
    for( const int timeDiffMs : { 17, 50 } )
    {
        const Run unpaced = run( timeDiffMs, true, 0, 0 );
        ASSERT_EQ( 0, unpaced.heldTicks );
        // the model has no unpaced hold (CUDA-HEADROOM-1's, unchanged), so the starved check sees the timeline far past the window
        ASSERT_TRUE( unpaced.loopStopped );
        ASSERT_TRUE( unpaced.consumedAtStop > kRequired + 1000 );
        const Run pinned = run( timeDiffMs, false, 480, 0 );
        ASSERT_EQ( 0, pinned.heldTicks );
        ASSERT_TRUE( pinned.consumedAtStop < 0 || pinned.consumedAtStop > kRequired + 3 );
    }
}

// r9 (adversary pass 9 on 35a85cdd, route b of the REFERENCE-FRAME-PIN-BY-SOURCE-INDEX-1 design review). Each block is RED on
// eaa5c9e0's rules (the RED stub) and green on the fix.
TEST( PlaybackMeasuredLoopExit, R9TheAdmissionJudgesThePlayedCutRangeAndTheStartFrameIsARepeatOnlyBeforeTheWindow )
{
    using playback_frame_range::PinnedWindowPresents;
    static constexpr int64_t kStart = 120, kTarget = 480, kRequired = 480;

    // A1: the pinned identity admission reads the cut range the engine plays and the play gate judges (engineCutRangeForPlay with
    //     the collapsed-range repair), never the raw cut-out. A collapsed range (cutIn == cutOut == 121) of a 1000-frame clip plays
    //     to frame 999 with the repair on, so start 120 + 480 = 600 is admitted (master admits and plays it); with the repair off
    //     the engine stops at the raw cut-out (last frame 120), so the pin is refused.
    const int repairedLast = playback_frame_range::pinnedAdmissionLastFrame( 121, 121, 1000, true );
    ASSERT_EQ( 999, repairedLast );                                    // RED on eaa5c9e0: 120 (the raw cut-out)
    ASSERT_TRUE( playback_frame_range::pinnedIdentityFrameAdmitted( kStart, kTarget, repairedLast ) );
    const int rawLast = playback_frame_range::pinnedAdmissionLastFrame( 121, 121, 1000, false );
    ASSERT_EQ( 120, rawLast );
    ASSERT_TRUE( !playback_frame_range::pinnedIdentityFrameAdmitted( kStart, kTarget, rawLast ) );
    // the venue's range (cut-out 937) is the same either way, and admitted
    ASSERT_EQ( 936, playback_frame_range::pinnedAdmissionLastFrame( 1, 937, 1000, true ) );
    ASSERT_EQ( 936, playback_frame_range::pinnedAdmissionLastFrame( 1, 937, 1000, false ) );
    ASSERT_TRUE( playback_frame_range::pinnedIdentityFrameAdmitted( kStart, kTarget, 936 ) );
    // an inverted range the engine leaves alone (repair off: cut-out 200 before the cut-in 500) ends at the raw cut-out: refused
    ASSERT_EQ( 199, playback_frame_range::pinnedAdmissionLastFrame( 500, 200, 1000, false ) );
    ASSERT_TRUE( !playback_frame_range::pinnedIdentityFrameAdmitted( kStart, kTarget,
                                                                     playback_frame_range::pinnedAdmissionLastFrame( 500, 200, 1000, false ) ) );
    // with the repair on the gate and the engine play an inverted range to the clip end, so the admission agrees with them
    ASSERT_EQ( 999, playback_frame_range::pinnedAdmissionLastFrame( 500, 200, 1000, true ) );
    // no clip (an invalid range): -1, refused (fail closed)
    ASSERT_EQ( -1, playback_frame_range::pinnedAdmissionLastFrame( 121, 121, 0, true ) );
    ASSERT_EQ( -1, playback_frame_range::pinnedAdmissionLastFrame( 121, 121, 0, false ) );
    ASSERT_TRUE( !playback_frame_range::pinnedIdentityFrameAdmitted( kStart, kTarget,
                                                                     playback_frame_range::pinnedAdmissionLastFrame( 121, 121, 0, true ) ) );
    ASSERT_TRUE( !playback_frame_range::pinnedIdentityFrameAdmitted( 0, kTarget, -1 ) );
    // an unpinned run is still never refused
    ASSERT_TRUE( playback_frame_range::pinnedIdentityFrameAdmitted( kStart, 0, -1 ) );

    // A3: the start frame (windowStart - 1) is exempt as a repeat ONLY before the first counted present: it is the frame on screen
    //     when Play began. After a window present, a present of it is a seek back out of the window: outside (fail closed).
    PinnedWindowPresents scrub;
    scrub.arm( playback_frame_range::pinnedWindowFirstFrame( kStart ), kRequired, kTarget );
    for( int64_t f = 121; f <= 130; ++f ) scrub.notePresent( f );
    ASSERT_EQ( 10, scrub.distinct );
    scrub.notePresent( 120 );
    ASSERT_EQ( 1, scrub.outside );                                     // RED on eaa5c9e0: 0 (counted as a repeat)
    ASSERT_EQ( 0, scrub.repeats );
    ASSERT_EQ( kTarget, playback_frame_range::pinnedPresentStopCount( scrub ) );        // a lost capture ends the wait at once
    // kept: before any window present the start frame is a repeat, never outside
    PinnedWindowPresents opening;
    opening.arm( playback_frame_range::pinnedWindowFirstFrame( kStart ), kRequired, kTarget );
    opening.notePresent( 120 );
    ASSERT_EQ( 1, opening.repeats );
    ASSERT_EQ( 0, opening.outside );
    opening.notePresent( 120 );
    ASSERT_EQ( 2, opening.repeats );
    ASSERT_EQ( 0, opening.outside );
    opening.notePresent( 121 );
    ASSERT_EQ( 1, opening.distinct );
    ASSERT_EQ( 0, opening.outside );
    // an outside present first also ends the exemption
    PinnedWindowPresents outsideFirst;
    outsideFirst.arm( 121, 480, 480 );
    outsideFirst.notePresent( 900 );
    outsideFirst.notePresent( 120 );
    ASSERT_EQ( 2, outsideFirst.outside );                              // RED on eaa5c9e0: 1
    ASSERT_EQ( 0, outsideFirst.repeats );
}

// PLAYBACK-STALE-POSITION-FOLD-CONTRACT-1 r1: the engine records a position correction beside its wraps, but a correction is not a
// replay: replayCount() and wrapped() never read it.
TEST( PlaybackFrameRange, R1AnEngineCorrectionIsRecordedButIsNotAReplay )
{
    playback_frame_range::PlaybackWrapRecorder recorder;
    recorder.noteEngineCorrection( 22 );
    ASSERT_EQ( 1, recorder.engineCorrections );                         // 4279b9ee stub: 0
    ASSERT_EQ( 1, static_cast<int>( recorder.engineCorrectionRecords.size() ) );
    ASSERT_EQ( 22, recorder.engineCorrectionRecords[0].rebaseFrame );
    ASSERT_EQ( 0, recorder.engineCorrectionRecords[0].wrapsBefore );
    ASSERT_EQ( 0, recorder.replayCount() );
    ASSERT_FALSE( recorder.wrapped() );
    recorder.noteEngineWrap( 49, 2 );
    recorder.noteEngineCorrection( 2 );
    ASSERT_EQ( 2, recorder.engineCorrections );
    ASSERT_EQ( 2, recorder.engineCorrectionRecords[1].wrapsBefore );   // wraps 0 and 1 came before it
    ASSERT_EQ( 2, recorder.replayCount() );                             // the two laps only
}

// r1: the correction count is stamped and consumed like the wrap count (presentationLoopWraps is a generic counter). A frame requested
// before the correction and presented after it does not take it; the landing requested after it does, once.
TEST( PlaybackFrameRange, R1ACorrectionBelongsToTheLandingRequestedAfterIt )
{
    playback_frame_range::PlaybackWrapRecorder recorder;
    int consumed = 0;
    const int stampBefore = recorder.engineCorrections;                 // 0: in flight before the correction
    recorder.noteEngineCorrection( 40 );
    const int stampAfter = recorder.engineCorrections;
    ASSERT_EQ( 1, stampAfter );
    ASSERT_EQ( 0, presentationLoopWraps( recorder.engineCorrections, stampBefore, consumed, true ) );
    ASSERT_EQ( 1, presentationLoopWraps( recorder.engineCorrections, stampAfter, consumed, true ) );
    ASSERT_EQ( 0, presentationLoopWraps( recorder.engineCorrections, stampAfter, consumed, true ) );
    // the hand-off of that landing rebases to 40 and keeps only the wraps made after the correction
    recorder.noteEngineWrap( 9, 1 );                                    // a lap before a second correction
    recorder.noteEngineCorrection( 2 );
    recorder.noteEngineWrap( 49, 1 );                                   // a lap after it
    const playback_frame_range::PaintCreditHandOff handOff = playback_frame_range::paintCreditHandOff( recorder, 0, 2, 1, 1 );
    ASSERT_TRUE( handOff.rebase );                                      // stub: false
    ASSERT_EQ( 2, handOff.rebaseFrame );
    ASSERT_EQ( 49LL, (long long)handOff.wrapsWidth );                   // stub: 58
    // two corrections crossed: the last one wins
    const playback_frame_range::PaintCreditHandOff both = playback_frame_range::paintCreditHandOff( recorder, 0, 2, 0, 2 );
    ASSERT_EQ( 2, both.rebaseFrame );
    ASSERT_EQ( 49LL, (long long)both.wrapsWidth );
    // none crossed: no rebase, every crossed wrap's width
    const playback_frame_range::PaintCreditHandOff none = playback_frame_range::paintCreditHandOff( recorder, 0, 2, 2, 0 );
    ASSERT_FALSE( none.rebase );
    ASSERT_EQ( 58LL, (long long)none.wrapsWidth );
}

// PLAYBACK-STALE-POSITION-FOLD-CONTRACT-1 r2 (r1 adversary pass 2 A1): the hand-off counts the crossed wraps the engine made AFTER the
// rebase, which the slip histogram reads as the landing's lap (a wrap, never slips from the rebase frame).
TEST( PlaybackFrameRange, R2TheHandOffCountsTheWrapsMadeAfterTheRebase )
{
    playback_frame_range::PlaybackWrapRecorder recorder;
    recorder.noteEngineWrap( 9, 1 );                                    // a lap before the correction
    recorder.noteEngineCorrection( 2 );
    recorder.noteEngineWrap( 49, 1 );                                   // a lap after it
    const playback_frame_range::PaintCreditHandOff lapped = playback_frame_range::paintCreditHandOff( recorder, 0, 2, 0, 1 );
    ASSERT_TRUE( lapped.rebase );
    ASSERT_EQ( 1, lapped.wrapsAfterRebase );                            // stub: 0
    ASSERT_EQ( 49LL, (long long)lapped.wrapsWidth );
    // a correction made after every crossed wrap: no lap after the rebase
    playback_frame_range::PlaybackWrapRecorder after;
    after.noteEngineWrap( 49, 1 );
    after.noteEngineCorrection( 22 );
    const playback_frame_range::PaintCreditHandOff flat = playback_frame_range::paintCreditHandOff( after, 0, 1, 0, 1 );
    ASSERT_TRUE( flat.rebase );
    ASSERT_EQ( 0, flat.wrapsAfterRebase );
    ASSERT_EQ( 0LL, (long long)flat.wrapsWidth );
    // no correction crossed: no rebase, nothing after it
    const playback_frame_range::PaintCreditHandOff none = playback_frame_range::paintCreditHandOff( recorder, 0, 2, 1, 0 );
    ASSERT_FALSE( none.rebase );
    ASSERT_EQ( 0, none.wrapsAfterRebase );
}

// r1 (pass 17 A2 control): the source-frame counter is fed the CORRECTED start. Cut 41..1000, Loop, armed at 10, a 1.2-frame tick:
// the start folds to 40, the counter rebases its high-water mark there and counts the real step 40 -> 41.2 (one frame), never 30.
TEST( PlaybackFrameRange, R1TheSourceFrameCounterRebasesAtTheCorrectedStart )
{
    const playback_frame_range::DropFrameTickResult tick = playback_frame_range::advanceDropFrameTick( 10.0, 1.2, 41, 1000, true );
    ASSERT_TRUE( tick.corrected );                                      // 4279b9ee: false
    ASSERT_TRUE( tick.correctedStart == 40.0 );
    playback_frame_range::SourceFrameAdvanceCounter counter;
    counter.begin( 10 );
    counter.noteEngineTick( tick.correctedStart, tick.position, tick.wrapped );
    ASSERT_EQ( 41LL, (long long)counter.highWater );
    ASSERT_EQ( 1LL, (long long)counter.forwardSteps );
    ASSERT_EQ( 1, counter.externalJumpRebases );
    ASSERT_EQ( 2LL, (long long)counter.consumed() );
}

// r1 iteration 1 (adversary pass 1 A1 on fc9e3e93, introduced major): a 200-frame clip, Drop Frame and Loop on, conform off, cut 1..50,
// slider 10, stale drop position 120, the counter begun at 10; an ordinary 50 ms tick at 24 fps grants 1.2 frames. The fold to 22 is a
// correction with no lap, so the tick is not a lap for its readers: the counter counts the real step 22 -> 23.2 (consumed 2, fc9e3e93: 1),
// and the startup skip count of a 134 ms tick granting 3.216 frames (22 -> 25.216) books its 2 skipped frames (fc9e3e93: 0).
TEST( PlaybackFrameRange, R1Iter1AZeroLapFoldIsNotALapForTheTicksReaders )
{
    const playback_frame_range::DropFrameTickResult tick = playback_frame_range::advanceDropFrameTick( 120.0, 1.2, 1, 50, true );
    ASSERT_TRUE( tick.corrected );
    ASSERT_TRUE( tick.correctedStart == 22.0 );
    ASSERT_EQ( 0, tick.wrapLaps );
    ASSERT_FALSE( playback_frame_range::dropFrameTickLapped( tick ) );   // fc9e3e93: true (tick.wrapped)
    playback_frame_range::SourceFrameAdvanceCounter counter;
    counter.begin( 10 );
    counter.noteEngineTick( tick.correctedStart, tick.position, playback_frame_range::dropFrameTickLapped( tick ) );
    ASSERT_EQ( 0, counter.wrapOrBackwardTicks );                       // fc9e3e93: 1
    ASSERT_EQ( 2LL, (long long)counter.consumed() );                   // fc9e3e93: 1
    // the startup sibling: MainWindow counts a tick's skipped frames unless it lapped
    const playback_frame_range::DropFrameTickResult burst = playback_frame_range::advanceDropFrameTick( 120.0, 3.216, 1, 50, true );
    const int skipped = playback_frame_range::dropFrameTickLapped( burst )
        ? 0 : playback_native_pace::skippedFrames( burst.correctedStart, burst.position );
    ASSERT_EQ( 2, skipped );                                            // fc9e3e93: 0
    // controls: a lap the delta crosses from the folded start IS a lap (100 + 60 on cut 1..50: one 49-frame lap), and an in-cut
    // wrap is one, as before
    ASSERT_TRUE( playback_frame_range::dropFrameTickLapped( playback_frame_range::advanceDropFrameTick( 100.0, 60.0, 1, 50, true ) ) );
    ASSERT_TRUE( playback_frame_range::dropFrameTickLapped( playback_frame_range::advanceDropFrameTick( 48.9, 0.192, 1, 50, true ) ) );
    ASSERT_FALSE( playback_frame_range::dropFrameTickLapped( playback_frame_range::advanceDropFrameTick( 10.0, 0.192, 1, 50, true ) ) );
}

// r1 iteration 2 (adversary pass 2 A2 on 7de55386, introduced major): 60 fps conformed to 25, Drop Frame and Loop on, stale position
// 10.75, slider and displayed frame 10, no pending present or debt; Cut In raised to 41 (Cut Out 50); a 60 ms tick with 1.5 frames.
// MainWindow's route: the conform shaping and its target gate read the start the delta moves from. From the corrected 40 the grant
// crosses one integer, so it is applied whole: 41.5, no debt. 7de55386 shaped it from 10.75 (two integers: 0.5 now, 1.0 debt) and
// the fold then landed on 40.5.
TEST( PlaybackFrameRange, R1Iter2ConformShapesTheGrantFromTheCorrectedStart )
{
    const double stale = 10.75;
    const double start = playback_frame_range::dropFrameCorrectedStart( stale, 41, 50, true, true );
    ASSERT_TRUE( start == 40.0 );                                       // 7de55386 (MainWindow read m_newPosDropMode): 10.75
    double debt = 0.0;
    const bool shown = playback_frame_range::conformTargetShown( 10, 10, start, false, false );
    ASSERT_TRUE( shown );
    const double delta = playback_frame_range::conformDropFrameDelta( start, 1.5, true, debt, shown );
    const playback_frame_range::DropFrameTickResult tick = playback_frame_range::advanceDropFrameTick( stale, delta, 41, 50, true, true );
    ASSERT_TRUE( tick.corrected );
    ASSERT_TRUE( tick.correctedStart == start );
    ASSERT_NEAR( 41.5, tick.position, 1e-12 );                          // 7de55386: 40.5
    ASSERT_NEAR( 0.0, debt, 1e-12 );                                    // 7de55386: 1.0
    // the helper is the tick's own corrected start for every kind: above-cut fold, clamp, in-cut and NaN
    ASSERT_TRUE( playback_frame_range::dropFrameCorrectedStart( 120.0, 1, 50, true, false ) == 22.0 );
    ASSERT_TRUE( playback_frame_range::dropFrameCorrectedStart( 100.0, 1, 50, false, false ) == 49.0 );
    ASSERT_TRUE( playback_frame_range::dropFrameCorrectedStart( 10.5, 1, 50, true, false ) == 10.5 );
    ASSERT_TRUE( std::isnan( playback_frame_range::dropFrameCorrectedStart( std::nan( "" ), 1, 50, true, false ) ) );
}

// GUI-SMOKE-ARG-RANGE-OVERFLOW-1 (#881, Grok G7): inputs the GUI cannot produce must still give the mathematically correct
// answer with no signed overflow. The inputs go through a volatile so the compiler cannot fold the old UB away at compile time.
namespace
{
int64_t argOverflowOpaque( int64_t v )
{
    volatile int64_t held = v;
    return held;
}
}

// pass 7 A7: sourceFrameInsideAdmittedWindow( 0, true, INT64_MIN, 1 ) formed 0 - INT64_MIN.
TEST( PlaybackFrameRangeArgOverflow, AdmittedWindowExtremeInputsNoOverflow )
{
    using playback_frame_range::sourceFrameInsideAdmittedWindow;
    const int64_t kMin = std::numeric_limits<int64_t>::min();
    const int64_t kMax = std::numeric_limits<int64_t>::max();
    // frame - start is 2^63: far past a 1-frame window
    ASSERT_FALSE( sourceFrameInsideAdmittedWindow( argOverflowOpaque( 0 ), true, argOverflowOpaque( kMin ), 1 ) );   // RED: true
    // frame - start is 2^64 - 1: past even the widest window
    ASSERT_FALSE( sourceFrameInsideAdmittedWindow( argOverflowOpaque( kMax ), true, argOverflowOpaque( kMin ),
                                                   argOverflowOpaque( kMax ) ) );                                        // RED: true
    ASSERT_FALSE( sourceFrameInsideAdmittedWindow( argOverflowOpaque( 1 ), true, argOverflowOpaque( -kMax ),
                                                   argOverflowOpaque( kMax ) ) );                                        // RED: true
    // the exact edges of the widest window [INT64_MIN, INT64_MIN + INT64_MAX - 1] = [INT64_MIN, -2]
    ASSERT_TRUE( sourceFrameInsideAdmittedWindow( argOverflowOpaque( kMin ), true, argOverflowOpaque( kMin ), kMax ) );
    ASSERT_TRUE( sourceFrameInsideAdmittedWindow( argOverflowOpaque( -2 ), true, argOverflowOpaque( kMin ), kMax ) );
    ASSERT_FALSE( sourceFrameInsideAdmittedWindow( argOverflowOpaque( -1 ), true, argOverflowOpaque( kMin ), kMax ) );
    // one-frame windows at both ends of the range
    ASSERT_TRUE( sourceFrameInsideAdmittedWindow( argOverflowOpaque( kMax ), true, argOverflowOpaque( kMax ), 1 ) );
    ASSERT_TRUE( sourceFrameInsideAdmittedWindow( argOverflowOpaque( kMin ), true, argOverflowOpaque( kMin ), 1 ) );
    ASSERT_FALSE( sourceFrameInsideAdmittedWindow( argOverflowOpaque( kMin ), true, argOverflowOpaque( kMax ), kMax ) );
    ASSERT_FALSE( sourceFrameInsideAdmittedWindow( argOverflowOpaque( kMax ), true, argOverflowOpaque( kMax ), 0 ) );
    ASSERT_FALSE( sourceFrameInsideAdmittedWindow( argOverflowOpaque( kMax ), false, argOverflowOpaque( kMax ), 1 ) );
    ASSERT_FALSE( sourceFrameInsideAdmittedWindow( argOverflowOpaque( 0 ), true, argOverflowOpaque( 0 ), kMin ) );

    // in-range controls: the pinned window [121, 600] of a 480-frame requirement, unchanged
    ASSERT_TRUE( sourceFrameInsideAdmittedWindow( 121, true, 121, 480 ) );
    ASSERT_TRUE( sourceFrameInsideAdmittedWindow( 600, true, 121, 480 ) );
    ASSERT_FALSE( sourceFrameInsideAdmittedWindow( 601, true, 121, 480 ) );
    ASSERT_FALSE( sourceFrameInsideAdmittedWindow( 120, true, 121, 480 ) );
    ASSERT_FALSE( sourceFrameInsideAdmittedWindow( 300, false, 121, 480 ) );
    ASSERT_FALSE( sourceFrameInsideAdmittedWindow( 300, true, 121, 0 ) );
    // every small input where the old expression cannot overflow: the same answer as the old expression
    for( int64_t frame = -8; frame <= 8; ++frame )
        for( int64_t start = -6; start <= 6; ++start )
            for( int64_t required = -2; required <= 6; ++required )
                for( int armed = 0; armed <= 1; ++armed )
                {
                    const bool before = armed != 0 && required > 0 && frame >= start && frame - start < required;
                    ASSERT_EQ( before, sourceFrameInsideAdmittedWindow( frame, armed != 0, start, required ) );
                }
}

// SIBLING_SWEEP (same function family, same shape): measuredPlayLoopShouldStop formed consumed - required, which overflows for
// consumed near INT64_MIN. A timeline that has not reached the window is not past it: the Reached wait still waits.
TEST( PlaybackFrameRangeArgOverflow, MeasuredPlayLoopConsumedExtremeNoOverflow )
{
    using playback_frame_range::PlayStopState;
    using playback_frame_range::measuredPlayLoopShouldStop;
    const int64_t kMin = std::numeric_limits<int64_t>::min();
    const int64_t kMax = std::numeric_limits<int64_t>::max();
    ASSERT_FALSE( measuredPlayLoopShouldStop( PlayStopState::Reached, false, 480, 479, argOverflowOpaque( 480 ), true,
                                              argOverflowOpaque( kMin ) ) );                                          // RED: true
    ASSERT_FALSE( measuredPlayLoopShouldStop( PlayStopState::Reached, false, kMax - 1, 0, argOverflowOpaque( kMax ), true,
                                              argOverflowOpaque( -2 ) ) );                                            // RED: true
    // far past the window at the top of the range: stop (consumed - required >= 16, no overflow before or after)
    ASSERT_TRUE( measuredPlayLoopShouldStop( PlayStopState::Reached, false, 480, 479, 480, true, kMax ) );
    // in-range controls, unchanged: 15 past waits, 16 past stops
    ASSERT_FALSE( measuredPlayLoopShouldStop( PlayStopState::Reached, false, 480, 479, 480, true, 495 ) );
    ASSERT_TRUE( measuredPlayLoopShouldStop( PlayStopState::Reached, false, 480, 479, 480, true, 496 ) );
    ASSERT_FALSE( measuredPlayLoopShouldStop( PlayStopState::Reached, false, 480, 479, 480, true, 0 ) );
    for( int64_t consumed = -40; consumed <= 40; ++consumed )
        for( int64_t required = 1; required <= 24; ++required )
        {
            const int64_t target = required;
            const bool before = !( target > 0 && 0 < target && target <= required && consumed - required < 16 );
            ASSERT_EQ( before, measuredPlayLoopShouldStop( PlayStopState::Reached, false, target, 0, required, true, consumed ) );
        }
}

// pass 6 A7: --gui-smoke-playback --seconds 2147483.648 reached qRound( 2147483648.0 ), outside int. main.cpp refuses (exit 2)
// every --seconds whose milliseconds do not fit GuiPlaybackSmokeOptions::durationMs (an int), and NaN / inf; a value it admits
// keeps today's qRound( seconds * 1000.0 ).
TEST( PlaybackFrameRangeArgOverflow, SmokeSecondsFitDurationMs )
{
    using playback_frame_range::smokeSecondsFitDurationMs;
    ASSERT_FALSE( smokeSecondsFitDurationMs( 2147483.648 ) );
    ASSERT_FALSE( smokeSecondsFitDurationMs( 1e300 ) );
    ASSERT_FALSE( smokeSecondsFitDurationMs( std::numeric_limits<double>::infinity() ) );
    ASSERT_FALSE( smokeSecondsFitDurationMs( -std::numeric_limits<double>::infinity() ) );
    ASSERT_FALSE( smokeSecondsFitDurationMs( std::numeric_limits<double>::quiet_NaN() ) );
    ASSERT_FALSE( smokeSecondsFitDurationMs( -2147483.649 ) );
    // controls: --seconds 2 -> durationMs 2000; the largest admitted value rounds to INT_MAX exactly
    ASSERT_TRUE( smokeSecondsFitDurationMs( 2.0 ) );
    ASSERT_EQ( 2000, qRound( 2.0 * 1000.0 ) );
    ASSERT_TRUE( smokeSecondsFitDurationMs( 20.0 ) );
    ASSERT_EQ( 20000, qRound( 20.0 * 1000.0 ) );
    ASSERT_TRUE( smokeSecondsFitDurationMs( 2147483.647 ) );
    ASSERT_EQ( std::numeric_limits<int>::max(), qRound( 2147483.647 * 1000.0 ) );
    // r1 adversary A2: past 2147483.647 but still rounding to INT_MAX is admitted (and safe)
    ASSERT_TRUE( smokeSecondsFitDurationMs( 2147483.6474 ) );
    ASSERT_EQ( std::numeric_limits<int>::max(), qRound( 2147483.6474 * 1000.0 ) );
}

// r1 adversary A1: the --seconds tokens main.cpp reads, through the same QString::toDouble. Qt reports a decimal overflow
// (1e309) as ok=false with an infinity, and -inf / -2147483.649 are also <= 0, so the "--seconds must be greater than 0" check
// would claim them first. Every one of them must be refused as out of range, which needs the range check to run first.
TEST( PlaybackFrameRangeArgOverflow, SmokeSecondsQtTokensOutOfRange )
{
    using playback_frame_range::smokeSecondsFitDurationMs;
    const char *const outOfRange[] = { "1e309", "-1e309", "-inf", "inf", "nan", "-2147483.649", "2147483.648", " 2147483.648\n" };
    for( const char *token : outOfRange )
    {
        bool ok = true;
        const double seconds = QString::fromLatin1( token ).toDouble( &ok );
        ASSERT_FALSE( smokeSecondsFitDurationMs( seconds ) );
    }
    const char *const inRange[] = { "2", "20", "0", "abc", "-5" };   // in range: left to the existing checks
    for( const char *token : inRange )
    {
        bool ok = false;
        const double seconds = QString::fromLatin1( token ).toDouble( &ok );
        ASSERT_TRUE( smokeSecondsFitDurationMs( seconds ) );
    }
}

namespace
{
// GUI-SMOKE-ARG-RANGE-WIRING-TEST-BOUND-1 r5: helpers that read main.cpp's code structure, not its raw characters.
// A copy of `source` with the same length (so offsets agree) in which every comment is blanked (newlines kept). With
// blankLiterals the contents of string and character literals are blanked too, leaving only real code: a brace, a
// `return` or a `#if` inside a comment or a literal then cannot move a block boundary or count as an exit.
QString maskCppSource( const QString &source, bool blankLiterals )
{
    QString out = source;
    const int n = source.size();
    int i = 0;
    while( i < n )
    {
        const QChar c = source.at( i );
        const QChar next = ( i + 1 < n ) ? source.at( i + 1 ) : QChar();
        const bool digitSeparator = c == QLatin1Char( '\'' ) && i > 0 && source.at( i - 1 ).isDigit() && next.isLetterOrNumber();
        if( c == QLatin1Char( '/' ) && next == QLatin1Char( '/' ) )
        {
            while( i < n )
            {
                const QChar d = source.at( i );
                if( d == QLatin1Char( '\n' ) )
                {
                    const bool spliced = ( i > 0 && source.at( i - 1 ) == QLatin1Char( '\\' ) )
                        || ( i > 1 && source.at( i - 1 ) == QLatin1Char( '\r' ) && source.at( i - 2 ) == QLatin1Char( '\\' ) );
                    if( !spliced )
                        break;
                }
                else if( d != QLatin1Char( '\r' ) )
                    out[i] = QLatin1Char( ' ' );
                ++i;
            }
        }
        else if( c == QLatin1Char( '/' ) && next == QLatin1Char( '*' ) )
        {
            out[i] = QLatin1Char( ' ' );
            out[i + 1] = QLatin1Char( ' ' );
            int j = i + 2;
            while( j < n && !( source.at( j ) == QLatin1Char( '*' ) && j + 1 < n && source.at( j + 1 ) == QLatin1Char( '/' ) ) )
            {
                if( source.at( j ) != QLatin1Char( '\n' ) && source.at( j ) != QLatin1Char( '\r' ) )
                    out[j] = QLatin1Char( ' ' );
                ++j;
            }
            if( j < n )
            {
                out[j] = QLatin1Char( ' ' );
                out[j + 1] = QLatin1Char( ' ' );
                j += 2;
            }
            i = j;
        }
        else if( c == QLatin1Char( '"' ) || ( c == QLatin1Char( '\'' ) && !digitSeparator ) )
        {
            int j = i + 1;
            while( j < n && source.at( j ) != c && source.at( j ) != QLatin1Char( '\n' ) )
            {
                const int step = ( source.at( j ) == QLatin1Char( '\\' ) && j + 1 < n ) ? 2 : 1;
                if( blankLiterals )
                {
                    for( int k = j; k < j + step; ++k )
                    {
                        if( source.at( k ) != QLatin1Char( '\n' ) && source.at( k ) != QLatin1Char( '\r' ) )
                            out[k] = QLatin1Char( ' ' );
                    }
                }
                j += step;
            }
            i = ( j < n && source.at( j ) == c ) ? j + 1 : j;
        }
        else
            ++i;
    }
    return out;
}

bool isIdentifierChar( const QChar c )
{
    return c.isLetterOrNumber() || c == QLatin1Char( '_' );
}

// Offsets of `word` as a whole token (any whitespace, including a tab, may follow it) inside text[from, to).
std::vector<int> wholeWordOffsets( const QString &text, const QString &word, int from, int to )
{
    std::vector<int> hits;
    for( int at = text.indexOf( word, from ); at >= 0 && at + word.size() <= to; at = text.indexOf( word, at + 1 ) )
    {
        const int end = at + word.size();
        const bool leftOk = at == 0 || !isIdentifierChar( text.at( at - 1 ) );
        const bool rightOk = end >= text.size() || !isIdentifierChar( text.at( end ) );
        if( leftOk && rightOk )
            hits.push_back( at );
    }
    return hits;
}

// True when a line inside text[from, to) starts (after blanks) with `#`: a preprocessor directive.
bool hasPreprocessorLine( const QString &text, int from, int to )
{
    bool lineStart = true;
    for( int i = from; i < to; ++i )
    {
        const QChar c = text.at( i );
        if( c == QLatin1Char( '\n' ) )
            lineStart = true;
        else if( c != QLatin1Char( ' ' ) && c != QLatin1Char( '\t' ) && c != QLatin1Char( '\r' ) )
        {
            if( lineStart && c == QLatin1Char( '#' ) )
                return true;
            lineStart = false;
        }
    }
    return false;
}

// Open #if / #ifdef / #ifndef groups at offset `pos`; 0 means the code there is not inside a conditional group.
int conditionalDepthBefore( const QString &text, int pos )
{
    int depth = 0;
    int lineBegin = 0;
    while( lineBegin < pos )
    {
        int j = lineBegin;
        while( j < pos && ( text.at( j ) == QLatin1Char( ' ' ) || text.at( j ) == QLatin1Char( '\t' ) ) )
            ++j;
        if( j < pos && text.at( j ) == QLatin1Char( '#' ) )
        {
            ++j;
            while( j < pos && ( text.at( j ) == QLatin1Char( ' ' ) || text.at( j ) == QLatin1Char( '\t' ) ) )
                ++j;
            int k = j;
            while( k < pos && text.at( k ).isLetter() )
                ++k;
            const QString word = text.mid( j, k - j );
            if( word == QStringLiteral( "if" ) || word == QStringLiteral( "ifdef" ) || word == QStringLiteral( "ifndef" ) )
                ++depth;
            else if( word == QStringLiteral( "endif" ) )
                --depth;
        }
        const int eol = text.indexOf( QLatin1Char( '\n' ), lineBegin );
        lineBegin = ( eol < 0 ) ? pos : eol + 1;
    }
    return depth;
}
} // namespace

namespace
{
#define WIRING_REQUIRE( cond, tag ) \
    do { if( !( cond ) ) return QStringLiteral( tag ); } while( 0 )
// GUI-SMOKE-ARG-RANGE-WIRING-TEST-BOUND-1 r6 (sol r4 B1/B2/B3/A4): the checks on main.cpp's --seconds refusal, as a function of
// the source text so the RED mutants below can feed it edited text. Returns an empty string when the wiring holds, else the tag
// of the first failed check. Braces and tokens are read on a comment-and-literal-masked copy (B1), `return` is a token whatever
// blank follows it (B2), and the diagnostic is read only up to the exit (B3).
// Threat model: accidental edits, not deliberate obfuscation.
QString secondsRefusalWiringDefect( const QString &source )
{
    const QString code = maskCppSource( source, false );        // comments blanked, literals kept
    const QString structure = maskCppSource( source, true );    // comments AND literal contents blanked
    WIRING_REQUIRE( source.size() == code.size() && source.size() == structure.size(), "mask-size" );
    const int parse = code.indexOf( QStringLiteral( "const double seconds = parser.value(secondsOpt).toDouble(&ok);" ) );
    const int range = code.indexOf( QStringLiteral( "if (!playback_frame_range::smokeSecondsFitDurationMs(seconds))" ) );
    const int positive = code.indexOf( QStringLiteral( "ERROR: --seconds must be greater than 0." ) );
    const int convert = code.indexOf( QStringLiteral( "options.durationMs = qRound(seconds * 1000.0);" ) );
    WIRING_REQUIRE( parse >= 0 && range >= 0 && positive >= 0 && convert >= 0, "anchors" );
    WIRING_REQUIRE( parse < range && range < positive && positive < convert, "order" );   // RED on d9c1e61b: the range check came after
    WIRING_REQUIRE( code.count( QStringLiteral( "smokeSecondsFitDurationMs(" ) ) == 1, "single-call" );
    // A4 (hardening): the anchors are live code, not a disabled region.
    WIRING_REQUIRE( conditionalDepthBefore( structure, parse ) == 0, "conditional-depth" );
    WIRING_REQUIRE( !hasPreprocessorLine( structure, parse, convert ), "preprocessor-line" );
    // The refusal is the brace-matched `if` block itself, matched on `structure` so a brace in a comment or literal is ignored.
    const int condEnd = structure.indexOf( QStringLiteral( "))" ), range ) + 2;
    WIRING_REQUIRE( condEnd > range, "condition" );
    int open = condEnd;
    while( open < structure.size() && structure.at( open ).isSpace() )
        ++open;
    WIRING_REQUIRE( open < structure.size() && structure.at( open ) == QLatin1Char( '{' ), "open-brace" );
    int depth = 0;
    int close = -1;
    for( int i = open; i < structure.size(); ++i )
    {
        if( structure.at( i ) == QLatin1Char( '{' ) )
            ++depth;
        else if( structure.at( i ) == QLatin1Char( '}' ) && --depth == 0 )
        {
            close = i;
            break;
        }
    }
    WIRING_REQUIRE( close > open && close < positive, "close-brace" );   // closed, and before the "> 0" refusal
    const QString refusalCode = code.mid( range, close + 1 - range );
    const QString refusalStructure = structure.mid( range, close + 1 - range );
    WIRING_REQUIRE( refusalStructure.count( QStringLiteral( "{" ) ) == 1 && refusalStructure.count( QStringLiteral( "}" ) ) == 1, "nested-block" );
    // B2: exactly one `return` TOKEN (a tab after it counts), and no other way out of the block.
    const std::vector<int> returns = wholeWordOffsets( refusalStructure, QStringLiteral( "return" ), 0, refusalStructure.size() );
    WIRING_REQUIRE( returns.size() == 1, "returns" );
    const char *const otherExits[] = { "exit", "_exit", "_Exit", "quick_exit", "abort", "terminate", "throw", "goto", "break", "continue" };
    for( const char *word : otherExits )
    {
        WIRING_REQUIRE( wholeWordOffsets( refusalStructure, QString::fromLatin1( word ), 0, refusalStructure.size() ).empty(), "other-exit" );
    }
    const int ret = returns[0];
    // It is `return 2;` (blanks allowed), is the last statement of the block, and follows the diagnostic statement.
    int tail = ret + 6;
    while( tail < refusalStructure.size() && refusalStructure.at( tail ).isSpace() )
        ++tail;
    WIRING_REQUIRE( tail < refusalStructure.size() && refusalStructure.at( tail ) == QLatin1Char( '2' ), "exit-code" );
    ++tail;
    while( tail < refusalStructure.size() && refusalStructure.at( tail ).isSpace() )
        ++tail;
    WIRING_REQUIRE( tail < refusalStructure.size() && refusalStructure.at( tail ) == QLatin1Char( ';' ), "exit-code" );
    ++tail;
    for( ; tail < refusalStructure.size() - 1; ++tail )
    {
        WIRING_REQUIRE( refusalStructure.at( tail ).isSpace(), "tail" );   // nothing but blanks up to the closing brace
    }
    int before = ret - 1;
    while( before >= 0 && refusalStructure.at( before ).isSpace() )
        --before;
    WIRING_REQUIRE( before >= 0 && refusalStructure.at( before ) == QLatin1Char( ';' ), "preceding-statement" );   // not `if (...) return 2;`
    // B3: the diagnostic assertions read only what runs BEFORE the exit, never text emitted after `return 2;`.
    const QString diagnostic = refusalCode.left( ret );
    WIRING_REQUIRE( diagnostic.contains( QStringLiteral( "err <<" ) ), "diagnostic-stream" );
    WIRING_REQUIRE( diagnostic.contains( QStringLiteral( "SECONDS_OUT_OF_RANGE" ) ), "diagnostic-tag" );
    WIRING_REQUIRE( diagnostic.contains( QStringLiteral( "parser.value(secondsOpt).trimmed()" ) ), "diagnostic-token" );   // RED: raw token
    WIRING_REQUIRE( diagnostic.contains( QStringLiteral( "at most 2147483647" ) ), "diagnostic-cap" );                       // RED: 2147483.647
    WIRING_REQUIRE( !source.contains( QStringLiteral( "at most 2147483.647" ) ), "old-cap" );
    return QString();
}
#undef WIRING_REQUIRE
} // namespace

// r1 adversary A1/A2/A3/A7: main.cpp needs a full GUI build, so its wiring is read as text (as
// test_gui_smoke_display_select_wiring.cpp does). The range refusal runs after the parse and BEFORE the "> 0" check, so an
// out-of-range token is refused by its own typed reason (A1); it prints the trimmed token (A7) and the cap it really
// enforces (A2); and removing the call fails here (A3).
TEST( PlaybackFrameRangeArgOverflow, MainRefusesSecondsOutOfRangeFirst )
{
    const QString path = repo_file_path( QStringLiteral( "platform/qt/main.cpp" ) );
    ASSERT_FALSE( path.isEmpty() );
    QFile file( path );
    ASSERT_TRUE( file.open( QIODevice::ReadOnly | QIODevice::Text ) );
    const QString source = QTextStream( &file ).readAll();
    const QString defect = secondsRefusalWiringDefect( source );
    if( !defect.isEmpty() )
        std::fprintf( stderr, "main.cpp --seconds refusal wiring defect: %s\n", defect.toLocal8Bit().constData() );
    ASSERT_TRUE( defect.isEmpty() );
}

// GUI-SMOKE-ARG-RANGE-WIRING-TEST-BOUND-1 r6: RED/GREEN for each hole sol r4 found. Each mutant is the real main.cpp text with
// ONE additive edit made in memory (the edit must change the text, so a stale anchor cannot pass as a no-op); the checker must
// name the exact check that catches it. The unmodified text is the GREEN case (the TEST above).
namespace
{
QString mutateOnce( const QString &source, const QString &from, const QString &to )
{
    if( source.count( from ) != 1 )
        return QString();                                              // a stale anchor: the caller's ASSERT_FALSE( isEmpty ) fails
    QString out = source;
    out.replace( from, to );
    return out;
}

QString mainSource()
{
    const QString path = repo_file_path( QStringLiteral( "platform/qt/main.cpp" ) );
    QFile file( path );
    if( path.isEmpty() || !file.open( QIODevice::ReadOnly | QIODevice::Text ) )
        return QString();
    return QTextStream( &file ).readAll();
}

const QString kRefusalEnd = QStringLiteral( "        return 2;\n    }\n    if (!ok || seconds <= 0.0)" );
const QString kRefusalBegin = QStringLiteral( "    {\n        err << \"[GUI-SMOKE] ERROR: SECONDS_OUT_OF_RANGE" );
} // namespace

// B1: a `}` inside a comment ends the naive slice early, hiding a second exit after it.
TEST( PlaybackFrameRangeArgOverflow, SecondsRefusalWiringRedB1CommentBrace )
{
    const QString source = mainSource();
    ASSERT_FALSE( source.isEmpty() );
    const QString mutant = mutateOnce( source, kRefusalEnd,
        QStringLiteral( "        return 2; // }\n        if (seconds < 0) return 0;\n    }\n    if (!ok || seconds <= 0.0)" ) );
    ASSERT_FALSE( mutant.isEmpty() );
    ASSERT_EQ( std::string( "returns" ), secondsRefusalWiringDefect( mutant ).toStdString() );
}

// B1 (literal form): a `}` inside a string literal must not move the boundary either.
TEST( PlaybackFrameRangeArgOverflow, SecondsRefusalWiringRedB1LiteralBrace )
{
    const QString source = mainSource();
    ASSERT_FALSE( source.isEmpty() );
    const QString mutant = mutateOnce( source, kRefusalEnd,
        QStringLiteral( "        err << \"}\";\n        return 2;\n        if (seconds < 0) return 0;\n    }\n    if (!ok || seconds <= 0.0)" ) );
    ASSERT_FALSE( mutant.isEmpty() );
    ASSERT_EQ( std::string( "returns" ), secondsRefusalWiringDefect( mutant ).toStdString() );
}

// B2: `return<TAB>0;` is a return token even though it is not "return " with one space.
TEST( PlaybackFrameRangeArgOverflow, SecondsRefusalWiringRedB2TabReturn )
{
    const QString source = mainSource();
    ASSERT_FALSE( source.isEmpty() );
    const QString mutant = mutateOnce( source, kRefusalBegin,
        QStringLiteral( "    {\n        if (seconds < 0) return\t0;\n        err << \"[GUI-SMOKE] ERROR: SECONDS_OUT_OF_RANGE" ) );
    ASSERT_FALSE( mutant.isEmpty() );
    ASSERT_EQ( std::string( "returns" ), secondsRefusalWiringDefect( mutant ).toStdString() );
}

// B3: the token and the cap are only emitted AFTER `return 2;`: the diagnostic the user sees would not carry them.
TEST( PlaybackFrameRangeArgOverflow, SecondsRefusalWiringRedB3TextAfterReturn )
{
    const QString source = mainSource();
    ASSERT_FALSE( source.isEmpty() );
    const QString stripped = mutateOnce( source,
        QStringLiteral( "<< parser.value(secondsOpt).trimmed()\n            << \": its milliseconds must be finite and round to an int, at most 2147483647).\\n\";" ),
        QStringLiteral( "<< \"x\";" ) );
    ASSERT_FALSE( stripped.isEmpty() );
    const QString mutant = mutateOnce( stripped, kRefusalEnd,
        QStringLiteral( "        return 2;\n        err << parser.value(secondsOpt).trimmed() << \"at most 2147483647\";\n    }\n    if (!ok || seconds <= 0.0)" ) );
    ASSERT_FALSE( mutant.isEmpty() );
    ASSERT_EQ( std::string( "tail" ), secondsRefusalWiringDefect( mutant ).toStdString() );
}

// B3 (ordering form): the exit runs before the diagnostic, so nothing is printed; the diagnostic text sits after it.
TEST( PlaybackFrameRangeArgOverflow, SecondsRefusalWiringRedB3ReturnBeforeDiagnostic )
{
    const QString source = mainSource();
    ASSERT_FALSE( source.isEmpty() );
    const QString mutant = mutateOnce( source, kRefusalBegin,
        QStringLiteral( "    {\n        return 2;\n        err << \"[GUI-SMOKE] ERROR: SECONDS_OUT_OF_RANGE" ) );
    ASSERT_FALSE( mutant.isEmpty() );
    // CoS G2: the exact tag, like its siblings. The block now holds two `return` tokens, and the "returns" check runs before "tail".
    ASSERT_EQ( std::string( "returns" ), secondsRefusalWiringDefect( mutant ).toStdString() );
}

// A4: the parse is inside a disabled region.
TEST( PlaybackFrameRangeArgOverflow, SecondsRefusalWiringRedA4ParseInsideIfZero )
{
    const QString source = mainSource();
    ASSERT_FALSE( source.isEmpty() );
    const QString mutant = mutateOnce( source,
        QStringLiteral( "    const double seconds = parser.value(secondsOpt).toDouble(&ok);" ),
        QStringLiteral( "#if 0\n    const double seconds = parser.value(secondsOpt).toDouble(&ok);" ) );
    ASSERT_FALSE( mutant.isEmpty() );
    ASSERT_EQ( std::string( "conditional-depth" ), secondsRefusalWiringDefect( mutant ).toStdString() );
}

// A4: a preprocessor line between the parse and the conversion can disable the refusal branch.
TEST( PlaybackFrameRangeArgOverflow, SecondsRefusalWiringRedA4IfZeroAroundBranch )
{
    const QString source = mainSource();
    ASSERT_FALSE( source.isEmpty() );
    const QString mutant = mutateOnce( source,
        QStringLiteral( "    if (!playback_frame_range::smokeSecondsFitDurationMs(seconds))\n" ),
        QStringLiteral( "#if 0\n    if (!playback_frame_range::smokeSecondsFitDurationMs(seconds))\n" ) );
    ASSERT_FALSE( mutant.isEmpty() );
    ASSERT_EQ( std::string( "preprocessor-line" ), secondsRefusalWiringDefect( mutant ).toStdString() );
}

// PLAYBACK-STALE-POSITION-FOLD-CONTRACT-1 r3 (adversary pass 4 A1 on b30cd3a1, carried OPEN by r2): a ONE-FRAME Loop cut (Cut In =
// Cut Out = 41, conform off: loop width 0) still corrects a start outside its frame [40, 41) onto that frame, before the delta. The
// `loopWidth > 0` guard skipped both folds, so a playhead at 10 advanced to 10.192 and a stale 100 to 100.192 with a lap. After the
// correction the tick is exactly the one a start ON the frame makes (its zero-width lap is the in-cut start's own, the base's,
// DROP-FRAME-ZERO-WIDTH-LOOP-STALE-LAP-1): the stale distance adds nothing.
TEST( PlaybackFrameRange, R3AOneFrameLoopCutCorrectsAStartOutsideItsFrame )
{
    using playback_frame_range::advanceDropFrameTick;
    const playback_frame_range::DropFrameTickResult onFrame = advanceDropFrameTick( 40.0, 0.192, 41, 41, true, false );
    ASSERT_FALSE( onFrame.corrected );                                   // control: a start on the cut's frame is not corrected
    const playback_frame_range::DropFrameTickResult below = advanceDropFrameTick( 10.0, 0.192, 41, 41, true, false );
    ASSERT_TRUE( below.corrected );                                      // 2a3371ff: false
    ASSERT_TRUE( below.correctedStart == 40.0 );                         // 2a3371ff: 10
    ASSERT_TRUE( below.foldedFrames == -30.0 );
    ASSERT_TRUE( below.position == 40.0 );                               // 2a3371ff: 10.192; iteration 2 holds (pass 7 A2)
    ASSERT_TRUE( below.appliedFrames == 0.0 );
    ASSERT_EQ( onFrame.wrapLaps, below.wrapLaps );
    const playback_frame_range::DropFrameTickResult stale = advanceDropFrameTick( 100.0, 0.192, 41, 41, true, false );
    ASSERT_TRUE( stale.corrected );                                      // 2a3371ff: false
    ASSERT_TRUE( stale.correctedStart == 40.0 );
    ASSERT_TRUE( stale.foldedFrames == 60.0 );
    ASSERT_TRUE( stale.position == 40.0 );                               // 2a3371ff: 100.192
    ASSERT_EQ( onFrame.wrapLaps, stale.wrapLaps );
    ASSERT_EQ( onFrame.wrapWidth, stale.wrapWidth );
    // inside the frame (40.5) is not corrected; neither is NaN; +-inf are corrected onto the frame
    ASSERT_FALSE( advanceDropFrameTick( 40.5, 0.192, 41, 41, true, false ).corrected );
    ASSERT_FALSE( advanceDropFrameTick( std::nan( "" ), 0.192, 41, 41, true, false ).corrected );
    ASSERT_TRUE( advanceDropFrameTick( -HUGE_VAL, 0.0, 41, 41, true, false ).correctedStart == 40.0 );
    ASSERT_TRUE( advanceDropFrameTick( HUGE_VAL, 0.0, 41, 41, true, false ).correctedStart == 40.0 );
    // the conform-side helper reads the same start
    ASSERT_TRUE( playback_frame_range::dropFrameCorrectedStart( 10.0, 41, 41, true, false ) == 40.0 );
    // a width-1 cut is unchanged: the r1 below-cut fold already owned it (conformed 41..41 with presentLastFrame)
    ASSERT_TRUE( advanceDropFrameTick( 10.0, 0.0, 41, 41, true, true ).correctedStart == 40.0 );
}

// r3 iteration 1 (adversary pass 6 A1 on f8d80862): a zero-width Loop cut has no lap. A correction with nothing applied records no
// lap (10 + 0 on cut 41..41 corrected onto 40 recorded one zero-width lap, and MainWindow an engine wrap), and neither does any
// tick on that cut: a zero-width lap moves nothing back, so the base's one per tick from 40 was never a wrap
// (DROP-FRAME-ZERO-WIDTH-LOOP-STALE-LAP-1).
TEST( PlaybackFrameRange, R3Iter1AZeroWidthLoopCutNeverLaps )
{
    using playback_frame_range::advanceDropFrameTick;
    const playback_frame_range::DropFrameTickResult corrected = advanceDropFrameTick( 10.0, 0.0, 41, 41, true, false );
    ASSERT_TRUE( corrected.corrected );
    ASSERT_TRUE( corrected.position == 40.0 );
    ASSERT_TRUE( corrected.appliedFrames == 0.0 );
    ASSERT_EQ( 0, corrected.wrapLaps );                                  // f8d80862: 1
    ASSERT_FALSE( corrected.wrapped );                                   // f8d80862: true
    ASSERT_FALSE( playback_frame_range::dropFrameTickLapped( corrected ) );
    const playback_frame_range::DropFrameTickResult stale = advanceDropFrameTick( 100.0, 0.192, 41, 41, true, false );
    ASSERT_EQ( 0, stale.wrapLaps );                                      // f8d80862: 1
    ASSERT_FALSE( stale.wrapped );
    ASSERT_TRUE( stale.position == 40.0 );                               // iteration 2 holds (pass 7 A2)
    ASSERT_TRUE( stale.appliedFrames == 0.0 );
    const playback_frame_range::DropFrameTickResult onFrame = advanceDropFrameTick( 40.0, 0.192, 41, 41, true, false );
    ASSERT_EQ( 0, onFrame.wrapLaps );                                    // 2a3371ff and f8d80862: 1
    ASSERT_FALSE( onFrame.wrapped );
    ASSERT_TRUE( onFrame.position == 40.0 );
}

// r3 iteration 2 (adversary pass 7 A2 on 506b35d4, its input verbatim): a zero-width Loop cut HOLDS its one source frame. A cut edited
// to 41..41 under a playhead at 10 with three frames granted corrected to 40 and then advanced to 43, past the clip's last frame (41
// frames: 0..40), with appliedFrames 3 crediting source consumption, the present trace and the histogram. The tick applies nothing.
TEST( PlaybackFrameRange, R3Iter2AZeroWidthLoopCutHoldsItsFrame )
{
    using playback_frame_range::advanceDropFrameTick;
    const playback_frame_range::DropFrameTickResult t = advanceDropFrameTick( 10.0, 3.0, 41, 41, true, false );
    ASSERT_TRUE( t.corrected );
    ASSERT_TRUE( t.correctedStart == 40.0 );
    ASSERT_TRUE( t.position == 40.0 );                                   // 506b35d4: 43
    ASSERT_TRUE( t.appliedFrames == 0.0 );                               // 506b35d4: 3
    ASSERT_EQ( 0, t.wrapLaps );
    ASSERT_FALSE( t.wrapped );
    // an in-frame start holds where it is (no correction), whatever the grant, an infinite one included
    const playback_frame_range::DropFrameTickResult in = advanceDropFrameTick( 40.5, 7.0, 41, 41, true, false );
    ASSERT_FALSE( in.corrected );
    ASSERT_TRUE( in.position == 40.5 );                                  // 506b35d4: 47.5
    ASSERT_TRUE( in.appliedFrames == 0.0 );
    ASSERT_TRUE( advanceDropFrameTick( 40.0, HUGE_VAL, 41, 41, true, false ).position == 40.0 );
    // NaN stays NaN (the base's NaN handling), and a width-1 cut still advances (control)
    ASSERT_TRUE( std::isnan( advanceDropFrameTick( std::nan( "" ), 1.0, 41, 41, true, false ).position ) );
    ASSERT_NEAR( 40.5, advanceDropFrameTick( 40.0, 0.5, 41, 41, true, true ).appliedFrames + 40.0, 1e-12 );
    // a width-1 cut still laps (control: conformed 41..41 from its one position 40 plus one frame)
    const playback_frame_range::DropFrameTickResult one = advanceDropFrameTick( 40.0, 1.0, 41, 41, true, true );
    ASSERT_EQ( 1, one.wrapLaps );
    ASSERT_TRUE( one.position == 40.0 );
}

// ---------------------------------------------------------------------------------------------------------
// SESSION-CLIP-CUTOUT-RESET-1: initCutInOut(frames) must initialize from the newly loaded clip's own receipt
// (when !wasNeverLoaded) or full-length default (1, totalFrames) -- never from the previous clip's stale
// spinBoxCutIn / spinBoxCutOut widget values.
// ---------------------------------------------------------------------------------------------------------
TEST( SessionClipCutOutReset, FreshClipUsesFullClipLengthInsteadOfPreviousShortClip )
{
    // Repro: Clip #1 was 32 frames (spinBoxCutOut == 32), then user clicks fresh Clip #2 (300 frames,
    // wasNeverLoaded == true, default receipt cutIn=1, cutOut=INT32_MAX). Must yield (1, 300), not (1, 32).
    const playback_frame_range::InitialCutRangePlan plan =
        playback_frame_range::initialCutRangeForLoadedClip(
            /*totalFrames=*/300,
            /*hasReceipt=*/true,
            /*receiptNeverLoaded=*/true,
            /*receiptCutIn=*/1,
            /*receiptCutOut=*/std::numeric_limits<int>::max(),
            /*repairDisabled=*/false );
    ASSERT_EQ( 1, plan.sourceCutIn );
    ASSERT_EQ( 300, plan.sourceCutOut );
    ASSERT_TRUE( plan.normalized.valid );
    ASSERT_FALSE( plan.normalized.changed );
    ASSERT_EQ( 1, plan.normalized.cutIn );
    ASSERT_EQ( 300, plan.normalized.cutOut );
    ASSERT_TRUE( plan.applyRange );
    ASSERT_FALSE( plan.logRepairDisabled );

    // Also when no session receipt is active (hasReceipt=false).
    const playback_frame_range::InitialCutRangePlan noReceipt =
        playback_frame_range::initialCutRangeForLoadedClip( 300, false, true, 1, 32, false );
    ASSERT_EQ( 1, noReceipt.normalized.cutIn );
    ASSERT_EQ( 300, noReceipt.normalized.cutOut );
    ASSERT_TRUE( noReceipt.applyRange );
}

TEST( SessionClipCutOutReset, PreviouslyTrimmedClipPreservesSavedCutRange )
{
    const playback_frame_range::InitialCutRangePlan plan =
        playback_frame_range::initialCutRangeForLoadedClip(
            /*totalFrames=*/300,
            /*hasReceipt=*/true,
            /*receiptNeverLoaded=*/false,
            /*receiptCutIn=*/50,
            /*receiptCutOut=*/120,
            /*repairDisabled=*/false );
    ASSERT_EQ( 50, plan.sourceCutIn );
    ASSERT_EQ( 120, plan.sourceCutOut );
    ASSERT_TRUE( plan.normalized.valid );
    ASSERT_FALSE( plan.normalized.changed );
    ASSERT_EQ( 50, plan.normalized.cutIn );
    ASSERT_EQ( 120, plan.normalized.cutOut );
    ASSERT_TRUE( plan.applyRange );
    ASSERT_FALSE( plan.logRepairDisabled );

    // Single-frame deliberate trim (5, 5) stays (5, 5) on clip load.
    const playback_frame_range::InitialCutRangePlan singleFrame =
        playback_frame_range::initialCutRangeForLoadedClip( 300, true, false, 5, 5, false );
    ASSERT_EQ( 5, singleFrame.normalized.cutIn );
    ASSERT_EQ( 5, singleFrame.normalized.cutOut );
    ASSERT_FALSE( singleFrame.normalized.changed );
    ASSERT_TRUE( singleFrame.applyRange );
}

TEST( SessionClipCutOutReset, LongToShortAndInvalidReceiptsStillClampAndRepairUnderNormalizeCutRange )
{
    // 300-frame cut range (1, 300) on a 32-frame clip clamps to (1, 32).
    const playback_frame_range::InitialCutRangePlan clampOut =
        playback_frame_range::initialCutRangeForLoadedClip( 32, true, false, 1, 300, false );
    ASSERT_TRUE( clampOut.normalized.valid );
    ASSERT_TRUE( clampOut.normalized.changed );
    ASSERT_EQ( 1, clampOut.normalized.cutIn );
    ASSERT_EQ( 32, clampOut.normalized.cutOut );
    ASSERT_TRUE( clampOut.applyRange );

    // Cut-in above clip length (50, 120) on 32 frames clamps to (32, 32).
    const playback_frame_range::InitialCutRangePlan clampIn =
        playback_frame_range::initialCutRangeForLoadedClip( 32, true, false, 50, 120, false );
    ASSERT_TRUE( clampIn.normalized.valid );
    ASSERT_TRUE( clampIn.normalized.changed );
    ASSERT_EQ( 32, clampIn.normalized.cutIn );
    ASSERT_EQ( 32, clampIn.normalized.cutOut );
    ASSERT_TRUE( clampIn.applyRange );

    // Zero / inverted receipt values repair to (1, 32).
    const playback_frame_range::InitialCutRangePlan zeroRepair =
        playback_frame_range::initialCutRangeForLoadedClip( 32, true, false, 0, 0, false );
    ASSERT_EQ( 1, zeroRepair.normalized.cutIn );
    ASSERT_EQ( 32, zeroRepair.normalized.cutOut );
    ASSERT_TRUE( zeroRepair.normalized.changed );
    ASSERT_TRUE( zeroRepair.applyRange );

    // Non-positive totalFrames returns invalid/no-op.
    const playback_frame_range::InitialCutRangePlan empty =
        playback_frame_range::initialCutRangeForLoadedClip( 0, true, false, 1, 10, false );
    ASSERT_FALSE( empty.normalized.valid );
    ASSERT_FALSE( empty.applyRange );
    ASSERT_FALSE( empty.logRepairDisabled );
}

TEST( SessionClipCutOutReset, F3RepairDisabledStillInitializesFreshClipsAndSkipsInvalidReceiptRepair )
{
    // Fresh clip with F3 repair disabled still initializes to (1, 300) cleanly.
    const playback_frame_range::InitialCutRangePlan fresh =
        playback_frame_range::initialCutRangeForLoadedClip( 300, true, true, 1, 32, true );
    ASSERT_EQ( 1, fresh.normalized.cutIn );
    ASSERT_EQ( 300, fresh.normalized.cutOut );
    ASSERT_FALSE( fresh.normalized.changed );
    ASSERT_TRUE( fresh.applyRange );
    ASSERT_FALSE( fresh.logRepairDisabled );

    // Valid trimmed receipt with F3 repair disabled applies as-is.
    const playback_frame_range::InitialCutRangePlan validTrim =
        playback_frame_range::initialCutRangeForLoadedClip( 300, true, false, 50, 120, true );
    ASSERT_EQ( 50, validTrim.normalized.cutIn );
    ASSERT_EQ( 120, validTrim.normalized.cutOut );
    ASSERT_TRUE( validTrim.applyRange );
    ASSERT_FALSE( validTrim.logRepairDisabled );

    // Invalid loaded receipt (0, 0) with F3 repair disabled logs repair-disabled and skips repair.
    const playback_frame_range::InitialCutRangePlan invalidLoaded =
        playback_frame_range::initialCutRangeForLoadedClip( 300, true, false, 0, 0, true );
    ASSERT_TRUE( invalidLoaded.normalized.changed );
    ASSERT_TRUE( invalidLoaded.logRepairDisabled );
    ASSERT_FALSE( invalidLoaded.applyRange );
}

TEST( SessionClipCutOutReset, UnownedOrMismatchedReceiptTreatedAsFreshClip )
{
    // If ACTIVE_RECEIPT belongs to a different clip (e.g. exportHandler opening another queue item
    // without switching SESSION_ACTIVE_CLIP_ROW), hasReceipt is false so the other clip's trimmed
    // range (50, 120) must be ignored and initialized to (1, 300).
    for( const bool repairDisabled : { false, true } )
    {
        const playback_frame_range::InitialCutRangePlan unowned =
            playback_frame_range::initialCutRangeForLoadedClip( 300, false, false, 50, 120, repairDisabled );
        ASSERT_EQ( 1, unowned.sourceCutIn );
        ASSERT_EQ( 300, unowned.sourceCutOut );
        ASSERT_TRUE( unowned.normalized.valid );
        ASSERT_EQ( 1, unowned.normalized.cutIn );
        ASSERT_EQ( 300, unowned.normalized.cutOut );
        ASSERT_TRUE( unowned.applyRange );
        ASSERT_FALSE( unowned.logRepairDisabled );
    }
}

TEST( SessionClipCutOutReset, MainWindowInitCutInOutAndSetSlidersWiring )
{
    const QString path = repo_file_path( QStringLiteral( "platform/qt/MainWindow.cpp" ) );
    ASSERT_FALSE( path.isEmpty() );
    QFile file( path );
    ASSERT_TRUE( file.open( QIODevice::ReadOnly | QIODevice::Text ) );
    const QString source = QTextStream( &file ).readAll();

    // openMlv must pass loaded fileName into initCutInOut for receipt ownership verification
    // and seek based on the normalized spinBoxCutIn value rather than an unowned ACTIVE_RECEIPT.
    const int openEditorAt = source.indexOf( QStringLiteral( "int MainWindow::openMlv( QString fileName, quint64 nextTicket )" ) );
    ASSERT_TRUE( openEditorAt >= 0 );
    const int openEditorEnd = source.indexOf( QStringLiteral( "recordLoadedClipReceipt( fileName );" ), openEditorAt );
    ASSERT_TRUE( openEditorEnd > openEditorAt );
    const QString openEditorBody = source.mid( openEditorAt, openEditorEnd - openEditorAt );
    ASSERT_TRUE( openEditorBody.contains( QStringLiteral( "const bool cutRangeApplied = initCutInOut( getMlvFrames( m_pMlvObject ), fileName );" ) ) );
    ASSERT_TRUE( openEditorBody.contains( QStringLiteral( "if( cutRangeApplied && ui->spinBoxCutIn->value() > 1 )" ) ) );
    ASSERT_FALSE( openEditorBody.contains( QStringLiteral( "if( ACTIVE_RECEIPT->cutIn() > 1 )" ) ) );

    const int fnAt = source.indexOf( QStringLiteral( "bool MainWindow::initCutInOut(int frames, const QString &loadedFileName)" ) );
    ASSERT_TRUE( fnAt >= 0 );
    const int fnEnd = source.indexOf( QStringLiteral( "void MainWindow::initRawBlackAndWhite()" ), fnAt );
    ASSERT_TRUE( fnEnd > fnAt );
    const QString body = source.mid( fnAt, fnEnd - fnAt );

    // Must take the range from receipt_cut::initialRange, never read stale UI spinBox values, and apply coupled bounds cleanly
    // under QSignalBlocker. Which receipt owns the file, and wasNeverLoaded(), are run by ShortOpenSavedCut row 7a.
    ASSERT_TRUE( body.contains( QStringLiteral( "receipt_cut::initialRange(" ) ) );
    ASSERT_FALSE( body.contains( QStringLiteral( "ui->spinBoxCutIn->value()" ) ) );
    ASSERT_FALSE( body.contains( QStringLiteral( "ui->spinBoxCutOut->value()" ) ) );
    ASSERT_TRUE( body.contains( QStringLiteral( "plan.logRepairDisabled" ) ) );
    ASSERT_TRUE( body.contains( QStringLiteral( "plan.applyRange" ) ) );
    ASSERT_TRUE( body.contains( QStringLiteral( "QSignalBlocker blockIn( ui->spinBoxCutIn );" ) ) );
    ASSERT_TRUE( body.contains( QStringLiteral( "QSignalBlocker blockOut( ui->spinBoxCutOut );" ) ) );
    ASSERT_TRUE( body.contains( QStringLiteral( "ui->spinBoxCutOut->setMinimum( plan.normalized.cutIn );" ) ) );
    ASSERT_TRUE( body.contains( QStringLiteral( "ui->spinBoxCutIn->setMaximum( plan.normalized.cutOut );" ) ) );
    ASSERT_TRUE( body.contains( QStringLiteral( "on_spinBoxCutIn_valueChanged( plan.normalized.cutIn );" ) ) );
    ASSERT_TRUE( body.contains( QStringLiteral( "on_spinBoxCutOut_valueChanged( plan.normalized.cutOut );" ) ) );

    // setSliders must guard against totalFrames <= 0 or unrepaired invalid receipts when F3 repair is disabled,
    // widen bounds + set coupled bounds cleanly under QSignalBlocker before applying receipt->cutIn()/cutOut().
    const int slidersAt = source.indexOf( QStringLiteral( "void MainWindow::setSliders(ReceiptSettings *receipt, bool paste)" ) );
    ASSERT_TRUE( slidersAt >= 0 );
    const int cutBlockAt = source.indexOf( QStringLiteral( "if( !paste && !receipt->wasNeverLoaded() )" ), slidersAt );
    ASSERT_TRUE( cutBlockAt > slidersAt );
    const int cutApplyAt = source.indexOf( QStringLiteral( "ui->spinBoxCutIn->setValue( receipt->cutIn() );" ), cutBlockAt );
    ASSERT_TRUE( cutApplyAt > cutBlockAt );
    const int cutEndAt = source.indexOf( QStringLiteral( "if( receipt->rawBlack() != -1 )" ), cutApplyAt );
    ASSERT_TRUE( cutEndAt > cutApplyAt );
    const QString cutBlock = source.mid( cutBlockAt, cutApplyAt - cutBlockAt );
    const QString cutSection = source.mid( cutBlockAt, cutEndAt - cutBlockAt );
    ASSERT_TRUE( cutBlock.contains( QStringLiteral( "if( opened.setsBoxes )" ) ) );   // decided by receipt_cut::openFor, run by row 7b
    ASSERT_TRUE( cutBlock.contains( QStringLiteral( "QSignalBlocker blockIn( ui->spinBoxCutIn );" ) ) );
    ASSERT_TRUE( cutBlock.contains( QStringLiteral( "QSignalBlocker blockOut( ui->spinBoxCutOut );" ) ) );
    ASSERT_TRUE( cutBlock.contains( QStringLiteral( "ui->spinBoxCutIn->setMaximum( totalFrames );" ) ) );
    ASSERT_TRUE( cutBlock.contains( QStringLiteral( "ui->spinBoxCutOut->setMaximum( totalFrames );" ) ) );
    ASSERT_TRUE( cutBlock.contains( QStringLiteral( "ui->spinBoxCutOut->setMinimum( targetCutIn );" ) ) );
    ASSERT_TRUE( cutBlock.contains( QStringLiteral( "ui->spinBoxCutIn->setMaximum( targetCutOut );" ) ) );
    ASSERT_TRUE( cutSection.contains( QStringLiteral( "on_spinBoxCutIn_valueChanged( receipt->cutIn() );" ) ) );
    ASSERT_TRUE( cutSection.contains( QStringLiteral( "on_spinBoxCutOut_valueChanged( receipt->cutOut() );" ) ) );
}

// ---------------------------------------------------------------------------------------------------------
// SHORT-OPEN-SHORTENS-SAVED-CUT-1: a clip can open with fewer frames than it has (a companion file is missing). The cut that the
// app shortens for such an open is shown, played and exported, and the saved cut stays until the user moves it.
// ---------------------------------------------------------------------------------------------------------
namespace
{
struct CutPair
{
    uint32_t in;
    uint32_t out;
    bool operator==( const CutPair &o ) const { return in == o.in && out == o.out; }
};

std::ostream &operator<<( std::ostream &os, const CutPair &c ) { return os << c.in << ".." << c.out; }

ReceiptSettings receiptWithCut( uint32_t in, uint32_t out )
{
    ReceiptSettings r;
    r.setCutIn( in );
    r.setCutOut( out );
    return r;
}

// The window cannot be run here. Each step below calls the function that the window calls for it, and the rows 7a to 7g say that the
// window does. What is a MODEL is the order of the steps, and that the boxes hold what the window sets in them.
// open: initCutInOut fills the boxes, showFileInEditor marks the receipt as loaded, setSliders repairs the cut and sets the boxes.
CutPair openShown( ReceiptSettings &r, int frames, bool repairDisabled = false )
{
    const bool firstOpen = r.wasNeverLoaded();
    const playback_frame_range::InitialCutRangePlan plan = receipt_cut::initialRange( &r, QString(), QString(), frames, repairDisabled );
    // Without frames initCutInOut sets both boxes to 0, and setSliders leaves them.
    const CutPair first = { static_cast<uint32_t>( plan.normalized.cutIn ), static_cast<uint32_t>( plan.normalized.cutOut ) };
    ASSERT_EQ( frames > 0 && !plan.logRepairDisabled, plan.applyRange );

    r.setLoaded();
    const receipt_cut::OpenedCut opened = receipt_cut::openFor( r, frames, repairDisabled );
    if( !opened.setsBoxes ) return first;
    const CutPair boxes = { r.cutIn(), r.cutOut() };
    // The two places that set the boxes agree. On the first open initCutInOut shows the whole clip and does not read the receipt.
    ASSERT_EQ( first, ( firstOpen ? CutPair{ 1, static_cast<uint32_t>( frames ) } : boxes ) );
    return boxes;
}

void captureBoxes( ReceiptSettings &r, const CutPair &boxes )
{
    receipt_cut::capture( r, static_cast<int>( boxes.in ), static_cast<int>( boxes.out ) );
}

// The cut elements of a receipt file, in order, as "name=text".
QStringList fileCutElements( ReceiptSettings &r )
{
    QByteArray bytes;
    {
        QXmlStreamWriter xml( &bytes );
        xml.writeStartElement( QStringLiteral( "receipt" ) );
        receipt_cut::writeXml( xml, r );
        xml.writeEndElement();
    }
    QStringList found;
    QXmlStreamReader reader( bytes );
    ASSERT_TRUE( reader.readNextStartElement() );
    while( reader.readNextStartElement() )
    {
        const QString name = reader.name().toString();
        found << name + QLatin1Char( '=' ) + reader.readElementText();
    }
    ASSERT_FALSE( reader.hasError() );
    return found;
}

// The text of a cut end in a file, by 64-bit arithmetic: the signed number that the readers take.
QString fileNumber( uint32_t value )
{
    return QString::number( value > 2147483647u ? static_cast<qint64>( value ) - Q_INT64_C( 4294967296 ) : static_cast<qint64>( value ) );
}

// What the two readers of a receipt (the window and the batch) make of such a text.
uint32_t readNumber( const QString &text ) { return static_cast<uint32_t>( text.toInt() ); }

// The cut that a save writes: saveSession and Export Receipt write the same one, and the file holds both of its ends.
CutPair savedCut( const ReceiptSettings &r )
{
    struct { bool black = false; bool white = false; } owned;
    ReceiptSettings session = look_assist_lifecycle::sessionReceipt( r, owned );
    ReceiptSettings exported = receipt_cut::savedCopy( r );
    const CutPair saved = { session.cutIn(), session.cutOut() };
    const QStringList elements = { QStringLiteral( "cutIn=" ) + fileNumber( saved.in ), QStringLiteral( "cutOut=" ) + fileNumber( saved.out ) };
    ASSERT_TRUE( elements == fileCutElements( session ) );
    ASSERT_TRUE( elements == fileCutElements( exported ) );
    return saved;
}

// Opens the clip short and lets the window write the boxes back, as it does before a save.
CutPair openAndCapture( ReceiptSettings &r, int frames )
{
    const CutPair boxes = openShown( r, frames );
    captureBoxes( r, boxes );
    return boxes;
}

CutPair reopened( const CutPair &saved, int frames )
{
    ReceiptSettings next = receiptWithCut( saved.in, saved.out );
    return openShown( next, frames );
}

// The body of one function of a source file, without its line comments and with single blanks.
QString functionText( const QString &file, const QString &signature )
{
    QFile f( repo_file_path( file ) );
    ASSERT_TRUE( f.open( QIODevice::ReadOnly | QIODevice::Text ) );
    const QString source = QTextStream( &f ).readAll();
    const int from = source.indexOf( signature );
    ASSERT_TRUE( from >= 0 );
    const int to = source.indexOf( QStringLiteral( "\n}\n" ), from );
    ASSERT_TRUE( to > from );
    QString text;
    for( const QString &line : source.mid( from, to - from ).split( QLatin1Char( '\n' ) ) )
        text += line.section( QStringLiteral( "//" ), 0, 0 ) + QLatin1Char( '\n' );
    return text.simplified();
}
} // namespace

// Row 1.
TEST( ShortOpenSavedCut, WholeClipCutSurvivesAShortOpen )
{
    ReceiptSettings r = receiptWithCut( 1, 1000 );
    ASSERT_EQ( ( CutPair{ 1, 700 } ), openAndCapture( r, 700 ) );
    ASSERT_EQ( ( CutPair{ 1, 1000 } ), savedCut( r ) );
    ASSERT_EQ( ( CutPair{ 1, 1000 } ), reopened( savedCut( r ), 1000 ) );
}

// Row 2.
TEST( ShortOpenSavedCut, CutThatStartsPastTheShortClipSurvives )
{
    ReceiptSettings r = receiptWithCut( 800, 900 );
    ASSERT_EQ( ( CutPair{ 700, 700 } ), openAndCapture( r, 700 ) );
    ASSERT_EQ( ( CutPair{ 800, 900 } ), savedCut( r ) );
    ASSERT_EQ( ( CutPair{ 800, 900 } ), reopened( savedCut( r ), 1000 ) );
}

// Row 3a (guard).
TEST( ShortOpenSavedCut, CutOutThatTheUserMovesIsSaved )
{
    ReceiptSettings r = receiptWithCut( 1, 1000 );
    openAndCapture( r, 700 );
    captureBoxes( r, { 1, 500 } );
    ASSERT_EQ( ( CutPair{ 1, 500 } ), savedCut( r ) );
    ASSERT_EQ( ( CutPair{ 1, 500 } ), openAndCapture( r, 700 ) );   // and it stays, whatever the next length is
    ASSERT_EQ( ( CutPair{ 1, 500 } ), openAndCapture( r, 1000 ) );
    ASSERT_EQ( ( CutPair{ 1, 500 } ), savedCut( r ) );
}

// Row 3b. The last frame of the short clip is also where the app put the cut-out, so the saved cut is meant.
TEST( ShortOpenSavedCut, CutOutMovedAwayAndBackIsTheSavedCut )
{
    ReceiptSettings r = receiptWithCut( 1, 1000 );
    openAndCapture( r, 700 );
    captureBoxes( r, { 1, 500 } );
    captureBoxes( r, { 1, 700 } );
    ASSERT_EQ( ( CutPair{ 1, 1000 } ), savedCut( r ) );
}

// Row 3c.
TEST( ShortOpenSavedCut, CutInThatTheUserMovesKeepsTheSavedCutOut )
{
    ReceiptSettings r = receiptWithCut( 1, 1000 );
    openAndCapture( r, 700 );
    captureBoxes( r, { 100, 700 } );
    ASSERT_EQ( ( CutPair{ 100, 1000 } ), savedCut( r ) );
}

// Row 3d. Once the clip has opened in full, a cut at the length of the earlier short open is the user's own.
TEST( ShortOpenSavedCut, CutAtTheOldShortLengthAfterAFullOpenIsSaved )
{
    ReceiptSettings r = receiptWithCut( 1, 1000 );
    openAndCapture( r, 700 );
    ASSERT_EQ( ( CutPair{ 1, 1000 } ), openAndCapture( r, 1000 ) );
    captureBoxes( r, { 1, 700 } );
    ASSERT_EQ( ( CutPair{ 1, 700 } ), savedCut( r ) );
}

// Row 3e. Play widens a cut of one frame to the end of the open clip. The end that the app sets there is the one of row 3b, so the
// saved cut-out is meant again; the cut-in is the user's.
TEST( ShortOpenSavedCut, PlayWideningAOneFrameCutEndsAtTheSavedCutOut )
{
    ReceiptSettings r = receiptWithCut( 1, 900 );
    openAndCapture( r, 700 );
    const playback_frame_range::CutRange widened = receipt_cut::forPlay( 500, 500, 700 );
    captureBoxes( r, { static_cast<uint32_t>( widened.cutIn ), static_cast<uint32_t>( widened.cutOut ) } );
    ASSERT_EQ( ( CutPair{ 500, 700 } ), ( CutPair{ r.cutIn(), r.cutOut() } ) );
    ASSERT_EQ( ( CutPair{ 500, 900 } ), savedCut( r ) );
}

// Row 4.
TEST( ShortOpenSavedCut, SecondShorterOpenKeepsTheFirstCut )
{
    ReceiptSettings r = receiptWithCut( 1, 1000 );
    ASSERT_EQ( ( CutPair{ 1, 700 } ), openAndCapture( r, 700 ) );
    ASSERT_EQ( ( CutPair{ 1, 400 } ), openAndCapture( r, 400 ) );
    ASSERT_EQ( ( CutPair{ 1, 1000 } ), savedCut( r ) );
    ASSERT_EQ( ( CutPair{ 1, 1000 } ), openAndCapture( r, 1000 ) );
    ASSERT_EQ( ( CutPair{ 1, 1000 } ), savedCut( r ) );
}

// Row 5a (guard): what an export job copies.
TEST( ShortOpenSavedCut, ShownCutIsTheShortClip )
{
    ReceiptSettings r = receiptWithCut( 1, 1000 );
    openAndCapture( r, 700 );
    ASSERT_EQ( 1u, r.cutIn() );
    ASSERT_EQ( 700u, r.cutOut() );
}

// Row 5b (guard).
TEST( ShortOpenSavedCut, CutInsideTheShortClipIsUntouched )
{
    ReceiptSettings r = receiptWithCut( 1, 650 );
    ASSERT_EQ( ( CutPair{ 1, 650 } ), openAndCapture( r, 700 ) );
    ASSERT_EQ( ( CutPair{ 1, 650 } ), savedCut( r ) );
}

// Row 5c (guard).
TEST( ShortOpenSavedCut, FullOpenChangesNothing )
{
    ReceiptSettings r = receiptWithCut( 1, 1000 );
    ASSERT_EQ( ( CutPair{ 1, 1000 } ), openAndCapture( r, 1000 ) );
    ASSERT_EQ( ( CutPair{ 1, 1000 } ), savedCut( r ) );
    ASSERT_EQ( r.cutIn(), r.savedCutIn() );
    ASSERT_EQ( r.cutOut(), r.savedCutOut() );
}

// Row 5d (guard): a cut that is no cut is repaired, and the repaired one is saved.
TEST( ShortOpenSavedCut, EmptyAndInvertedCutsAreRepairedAndSaved )
{
    ReceiptSettings empty = receiptWithCut( 0, 0 );
    ASSERT_EQ( ( CutPair{ 1, 700 } ), openAndCapture( empty, 700 ) );
    ASSERT_EQ( ( CutPair{ 1, 700 } ), savedCut( empty ) );

    ReceiptSettings inverted = receiptWithCut( 600, 200 );
    ASSERT_EQ( ( CutPair{ 600, 700 } ), openAndCapture( inverted, 700 ) );
    ASSERT_EQ( ( CutPair{ 600, 700 } ), savedCut( inverted ) );
}

// Row 5d, second part (guard): a stored -1 is read as 4294967295. Written back, the reader could not read it, so it is repaired too.
TEST( ShortOpenSavedCut, CutOutAboveTheIntRangeIsRepairedAndSaved )
{
    for( const uint32_t out : { 4294967295u, 2147483648u } )
    {
        ReceiptSettings r = receiptWithCut( 1, out );
        ASSERT_EQ( ( CutPair{ 1, 700 } ), openAndCapture( r, 700 ) );
        ASSERT_EQ( ( CutPair{ 1, 700 } ), savedCut( r ) );
    }
}

// Row 6: "to the end" stays "to the end".
TEST( ShortOpenSavedCut, CutToTheEndStaysToTheEnd )
{
    ReceiptSettings r = receiptWithCut( 1, INT32_MAX );
    ASSERT_EQ( ( CutPair{ 1, 700 } ), openAndCapture( r, 700 ) );
    ASSERT_EQ( ( CutPair{ 1, static_cast<uint32_t>( INT32_MAX ) } ), savedCut( r ) );
}

// Row 9. A clip can open with no frames at all (a damaged index is accepted). The boxes are then 0..0.
TEST( ShortOpenSavedCut, OpenWithNoFramesKeepsTheSavedCut )
{
    ReceiptSettings r = receiptWithCut( 100, 900 );
    ASSERT_EQ( ( CutPair{ 0, 0 } ), openAndCapture( r, 0 ) );
    ASSERT_EQ( ( CutPair{ 0, 0 } ), ( CutPair{ r.cutIn(), r.cutOut() } ) );   // what an export job copies: no frame
    ASSERT_EQ( ( CutPair{ 100, 900 } ), savedCut( r ) );
    ASSERT_EQ( ( CutPair{ 100, 900 } ), reopened( savedCut( r ), 1000 ) );
    ASSERT_EQ( ( CutPair{ 100, 900 } ), openAndCapture( r, 1000 ) );
    ASSERT_EQ( ( CutPair{ 100, 900 } ), savedCut( r ) );
}

// Row 9b.
TEST( ShortOpenSavedCut, TwoOpensWithNoFramesKeepTheSavedCut )
{
    ReceiptSettings r = receiptWithCut( 100, 900 );
    openAndCapture( r, 0 );
    ASSERT_EQ( ( CutPair{ 0, 0 } ), openAndCapture( r, 0 ) );
    ASSERT_EQ( ( CutPair{ 100, 900 } ), savedCut( r ) );
    ASSERT_EQ( ( CutPair{ 100, 900 } ), openAndCapture( r, 1000 ) );
}

// Row 9c: no frames and then a short open, and the other way round.
TEST( ShortOpenSavedCut, NoFramesAndAShortOpenKeepTheSavedCut )
{
    ReceiptSettings r = receiptWithCut( 100, 900 );
    openAndCapture( r, 0 );
    ASSERT_EQ( ( CutPair{ 100, 700 } ), openAndCapture( r, 700 ) );
    ASSERT_EQ( ( CutPair{ 100, 900 } ), savedCut( r ) );
    ASSERT_EQ( ( CutPair{ 0, 0 } ), openAndCapture( r, 0 ) );
    ASSERT_EQ( ( CutPair{ 100, 900 } ), savedCut( r ) );
    ASSERT_EQ( ( CutPair{ 100, 900 } ), openAndCapture( r, 1000 ) );
}

// Row 9d: with no frames a box can still be pushed off 0 (the button that clears the cut-in sets the minimum of the cut-out to 1).
// There is no frame that the user could have meant.
TEST( ShortOpenSavedCut, BoxesOfAClipWithNoFramesAreNotACut )
{
    for( const CutPair &boxes : { CutPair{ 0, 1 }, CutPair{ 1, 1 } } )
    {
        ReceiptSettings r = receiptWithCut( 100, 900 );
        openAndCapture( r, 0 );
        captureBoxes( r, boxes );
        ASSERT_EQ( ( CutPair{ 100, 900 } ), savedCut( r ) );
        ASSERT_EQ( ( CutPair{ 100, 900 } ), openAndCapture( r, 1000 ) );
    }
}

// Row 9e: MLVAPP_F3_DISABLE_CUT_RANGE_REPAIR turns off a repair, and with no frames nothing is repaired.
TEST( ShortOpenSavedCut, OpenWithNoFramesKeepsTheSavedCutWithTheRepairOff )
{
    ReceiptSettings r = receiptWithCut( 100, 900 );
    captureBoxes( r, openShown( r, 0, true ) );
    ASSERT_EQ( ( CutPair{ 100, 900 } ), savedCut( r ) );
    ASSERT_EQ( ( CutPair{ 100, 900 } ), openShown( r, 1000, true ) );
}

// Row 9f: what an open with no frames keeps, a file gives back, also when it is no valid cut. The batch refuses -1..900 and takes 0..900.
TEST( ShortOpenSavedCut, AnInvalidCutKeptWithNoFramesIsReadBackAsItWas )
{
    for( const QString &in : { QStringLiteral( "-1" ), QStringLiteral( "0" ), QStringLiteral( "-2147483648" ), QStringLiteral( "950" ) } )
        for( const QString &out : { QStringLiteral( "900" ), QStringLiteral( "-1" ), QStringLiteral( "0" ) } )
        {
            ReceiptSettings r = receiptWithCut( readNumber( in ), readNumber( out ) );
            openAndCapture( r, 0 );
            ReceiptSettings saved = receipt_cut::savedCopy( r );
            ASSERT_TRUE( ( QStringList{ QStringLiteral( "cutIn=" ) + in, QStringLiteral( "cutOut=" ) + out } ) == fileCutElements( saved ) );
        }
}

// Row 7e, property: for any pair that a receipt can hold, the text is the signed number, and reading it gives the pair again.
TEST( ShortOpenSavedCut, EveryCutIsReadBackFromItsText )
{
    std::vector<uint32_t> values = { 0u, 1u, 900u, 2147483646u, 2147483647u, 2147483648u, 2147483649u, 4294967294u, 4294967295u };
    uint32_t state = 20270102u;
    while( values.size() < 2000 ) values.push_back( state = state * 1664525u + 1013904223u );
    for( size_t i = 0; i < values.size(); ++i )
    {
        const CutPair cut = { values[i], values[values.size() - 1 - i] };
        ReceiptSettings r = receiptWithCut( cut.in, cut.out );
        const QStringList elements = fileCutElements( r );
        ASSERT_TRUE( ( QStringList{ QStringLiteral( "cutIn=" ) + fileNumber( cut.in ),
                                    QStringLiteral( "cutOut=" ) + fileNumber( cut.out ) } ) == elements );
        ASSERT_EQ( cut, ( CutPair{ readNumber( elements.at( 0 ).section( QLatin1Char( '=' ), 1 ) ),
                                   readNumber( elements.at( 1 ).section( QLatin1Char( '=' ), 1 ) ) } ) );
    }
}

// Row 8: every pair of a grid over the edges, through several lengths. The rule: a valid cut is saved as it is, any other one as
// normalizeCutRange makes it for the clip that is open, and the boxes always show the saved cut clamped to the open clip. An open
// with no frames shows 0..0 and changes no saved cut, valid or not.
TEST( ShortOpenSavedCut, EveryCutOfAGridFollowsTheRule )
{
    const uint32_t edges[] = { 0u, 1u, 2u, 399u, 400u, 401u, 699u, 700u, 701u, 999u, 1000u, 1001u, 2147483646u, 2147483647u,
                               2147483648u, 4294967295u };
    const std::vector<std::vector<int>> openings = { { 700 }, { 1000 }, { 700, 1000 }, { 700, 400 }, { 400, 700, 1000 }, { 1 },
                                                     { 0 }, { 0, 0 }, { 0, 700 }, { 700, 0, 1000 } };
    int checked = 0;
    for( const uint32_t in : edges )
        for( const uint32_t out : edges )
            for( const std::vector<int> &lengths : openings )
            {
                CutPair expected = { in, out };
                ReceiptSettings r = receiptWithCut( in, out );
                for( const int frames : lengths )
                {
                    const bool valid = expected.in >= 1u && expected.in <= expected.out && expected.out <= 2147483647u;
                    const playback_frame_range::CutRange shown = playback_frame_range::normalizeCutRange(
                        static_cast<int>( expected.in ), static_cast<int>( expected.out ), frames );
                    const CutPair shownPair = { static_cast<uint32_t>( shown.cutIn ), static_cast<uint32_t>( shown.cutOut ) };
                    if( !valid && frames > 0 ) expected = shownPair;
                    ASSERT_EQ( shownPair, openAndCapture( r, frames ) );
                    ASSERT_EQ( shownPair, ( CutPair{ r.cutIn(), r.cutOut() } ) );
                    ASSERT_EQ( expected, savedCut( r ) );
                    ++checked;
                }
            }
    ASSERT_EQ( 16 * 16 * 18, checked );
}

// Row 7a: the boxes start from the saved cut of the receipt that owns the opened file, and from the whole clip without one. The two
// names are fixtures of this repository, and no clip is opened. They have to exist: QFileInfo calls two missing files equal.
TEST( ShortOpenSavedCut, InitialRangeIsTheSavedCutOfTheReceiptThatOwnsTheFile )
{
    const QString opened = repo_file_path( QStringLiteral( "tests/fixtures/clips/large_dual_iso.mlv" ) );
    const QString other = repo_file_path( QStringLiteral( "tests/fixtures/clips/tiny_dual_iso.mlv" ) );
    ASSERT_TRUE( QFile::exists( opened ) && QFile::exists( other ) );
    const CutPair saved = { 100, 900 };
    const CutPair whole = { 1, 1000 };
    const struct { QString receiptName; QString clipPath; QString openedName; CutPair expected; } rows[] = {
        { opened, other, opened, saved },           // by the file name of the receipt
        { other, opened, opened, saved },           // by the path of the clip
        { opened, opened, opened, saved },
        { other, other, opened, whole },            // an export job opens another file under the active row
        { QString(), QString(), opened, whole },
        { QString(), other, opened, whole },
        { other, other, QString(), saved },         // no name to compare
    };
    for( const auto &row : rows )
    {
        ReceiptSettings r = receiptWithCut( saved.in, saved.out );
        r.setFileName( row.receiptName );
        ASSERT_TRUE( r.wasNeverLoaded() );          // a receipt that was not loaded yet has no say, owner or not
        const auto first = receipt_cut::initialRange( &r, row.clipPath, row.openedName, 1000, false );
        ASSERT_EQ( whole, ( CutPair{ static_cast<uint32_t>( first.normalized.cutIn ), static_cast<uint32_t>( first.normalized.cutOut ) } ) );
        r.setLoaded();
        receipt_cut::openFor( r, 700, false );      // and an earlier short open does not count: 100..700 is shown
        ASSERT_EQ( 700u, r.cutOut() );
        for( const bool repairDisabled : { false, true } )
        {
            const auto plan = receipt_cut::initialRange( &r, row.clipPath, row.openedName, 1000, repairDisabled );
            ASSERT_TRUE( plan.applyRange );
            ASSERT_EQ( row.expected, ( CutPair{ static_cast<uint32_t>( plan.normalized.cutIn ), static_cast<uint32_t>( plan.normalized.cutOut ) } ) );
        }
    }
    const auto none = receipt_cut::initialRange( nullptr, opened, opened, 1000, false );
    ASSERT_TRUE( none.applyRange );
    ASSERT_EQ( whole, ( CutPair{ static_cast<uint32_t>( none.normalized.cutIn ), static_cast<uint32_t>( none.normalized.cutOut ) } ) );
}

// Row 7a, the call: nothing stands between the range and its use.
TEST( ShortOpenSavedCut, PinInitCutInOutTakesTheInitialRange )
{
    const QString body = functionText( QStringLiteral( "platform/qt/MainWindow.cpp" ),
        QStringLiteral( "bool MainWindow::initCutInOut(int frames, const QString &loadedFileName)\n{" ) );
    ASSERT_TRUE( body.contains( QStringLiteral(     // no frames: both boxes stand at 0
        "{ if( frames <= 0 ) { const QSignalBlocker blockIn( ui->spinBoxCutIn ); const QSignalBlocker blockOut( ui->spinBoxCutOut ); "
        "ui->spinBoxCutIn->setMinimum( 0 ); ui->spinBoxCutIn->setMaximum( 0 ); ui->spinBoxCutIn->setValue( 0 ); "
        "ui->spinBoxCutOut->setMinimum( 0 ); ui->spinBoxCutOut->setMaximum( 0 ); ui->spinBoxCutOut->setValue( 0 ); "
        "m_newPosDropMode = 0.0; return false; }" ) ) );
    ASSERT_TRUE( body.contains( QStringLiteral(
        "const bool repairDisabled = f3CutRangeRepairDisabledByEnvironment(); "
        "const bool hasActiveRow = ( SESSION_CLIP_COUNT > 0 && SESSION_ACTIVE_CLIP_ROW >= 0 "
        "&& SESSION_ACTIVE_CLIP_ROW < SESSION_CLIP_COUNT && ACTIVE_RECEIPT != nullptr ); "
        "const playback_frame_range::InitialCutRangePlan plan = receipt_cut::initialRange( "
        "hasActiveRow ? ACTIVE_RECEIPT : nullptr, "
        "hasActiveRow && ACTIVE_CLIP != nullptr ? ACTIVE_CLIP->getPath() : QString(), "
        "loadedFileName, frames, repairDisabled ); if( plan.logRepairDisabled )" ) ) );
    ASSERT_TRUE( body.contains( QStringLiteral(
        "ui->spinBoxCutIn->setValue( plan.normalized.cutIn ); ui->spinBoxCutOut->setValue( plan.normalized.cutOut );" ) ) );
    ASSERT_FALSE( body.contains( QStringLiteral( "ACTIVE_RECEIPT->" ) ) );
}

// Row 7b: what one open does to the receipt, with and without the repair. {in, out, frames, repair off} and what comes out.
TEST( ShortOpenSavedCut, OpenForClampsTheSavedCutToTheOpenedClip )
{
    const struct { CutPair cut; int frames; bool repairDisabled; CutPair shown; CutPair saved; bool repaired, repairSkipped, setsBoxes; } rows[] = {
        { { 100, 650 }, 700, false, { 100, 650 }, { 100, 650 }, false, false, true },   // fits
        { { 100, 650 }, 700, true, { 100, 650 }, { 100, 650 }, false, false, true },
        { { 100, 900 }, 700, false, { 100, 700 }, { 100, 900 }, true, false, true },    // ends past the clip
        { { 100, 900 }, 700, true, { 100, 900 }, { 100, 900 }, false, true, false },
        { { 800, 900 }, 700, false, { 700, 700 }, { 800, 900 }, true, false, true },    // starts past it
        { { 0, 0 }, 700, false, { 1, 700 }, { 1, 700 }, true, false, true },            // no cut
        { { 0, 0 }, 700, true, { 0, 0 }, { 0, 0 }, false, true, false },
        { { 100, 900 }, 0, false, { 0, 0 }, { 100, 900 }, false, false, false },        // no frames
        { { 100, 900 }, 0, true, { 0, 0 }, { 100, 900 }, false, false, false },
    };
    for( const auto &row : rows )
        for( const bool openedShortBefore : { false, true } )
        {
            // Without the repair a cut that an earlier open shortened cannot exist, and a cut of 0..0 is repaired by that open.
            if( openedShortBefore && ( row.repairDisabled || row.cut.in == 0 ) ) continue;
            ReceiptSettings r = receiptWithCut( row.cut.in, row.cut.out );
            if( openedShortBefore ) receipt_cut::openFor( r, 400, false );
            const receipt_cut::OpenedCut opened = receipt_cut::openFor( r, row.frames, row.repairDisabled );
            ASSERT_EQ( row.cut, ( CutPair{ static_cast<uint32_t>( opened.beforeIn ), static_cast<uint32_t>( opened.beforeOut ) } ) );
            ASSERT_EQ( row.shown, ( CutPair{ r.cutIn(), r.cutOut() } ) );
            ASSERT_EQ( row.saved, savedCut( r ) );
            ASSERT_EQ( row.repaired, opened.repaired );
            ASSERT_EQ( row.repairSkipped, opened.repairSkipped );
            ASSERT_EQ( row.setsBoxes, opened.setsBoxes );
            ASSERT_EQ( row.frames > 0, opened.normalized.valid );
        }
}

// Row 7b, the call.
TEST( ShortOpenSavedCut, PinSetSlidersTakesTheCutFromOpenFor )
{
    const QString body = functionText( QStringLiteral( "platform/qt/MainWindow.cpp" ),
        QStringLiteral( "void MainWindow::setSliders(ReceiptSettings *receipt, bool paste)\n{" ) );
    const int from = body.indexOf( QStringLiteral( "if( !paste && !receipt->wasNeverLoaded() )" ) );
    ASSERT_TRUE( from > 0 );
    const int to = body.indexOf( QStringLiteral( "setRawLevelSliders(" ), from );
    ASSERT_TRUE( to > from );
    const QString block = body.mid( from, to - from );
    ASSERT_TRUE( block.contains( QStringLiteral(
        "const int totalFrames = m_pMlvObject ? getMlvFrames( m_pMlvObject ) : 0; "
        "const bool repairDisabled = f3CutRangeRepairDisabledByEnvironment(); "
        "const receipt_cut::OpenedCut opened = receipt_cut::openFor( *receipt, totalFrames, repairDisabled ); "
        "if( opened.repairSkipped || opened.repaired ) { logInteractionEvent( "
        "opened.repaired ? QStringLiteral(\"play.cut_range_repaired\") : QStringLiteral(\"play.cut_range_repair_disabled\"), "
        "QStringLiteral(\"where=setSliders cut_in_before=%1 cut_out_before=%2 cut_in_after=%3 cut_out_after=%4 total_frames=%5 position=%6\") "
        ".arg( opened.beforeIn ) .arg( opened.beforeOut ) .arg( opened.normalized.cutIn ) .arg( opened.normalized.cutOut ) "
        ".arg( totalFrames ) .arg( ui->horizontalSliderPosition->value() ) ); } if( opened.setsBoxes ) {" ) ) );
    ASSERT_TRUE( block.contains( QStringLiteral(
        "ui->spinBoxCutIn->setValue( receipt->cutIn() ); ui->spinBoxCutOut->setValue( receipt->cutOut() );" ) ) );
    ASSERT_FALSE( block.contains( QStringLiteral( "receipt->setCut" ) ) );
}

// Row 7c. Every save row runs sessionReceipt; LookAssistScene pins that saveSession writes its result.
TEST(ShortOpenSavedCut, PinSessionReceiptRestoresTheSavedCut )
{
    const QString body = functionText( QStringLiteral( "platform/qt/LookAssistLifecyclePolicy.h" ),
        QStringLiteral( "inline Receipt sessionReceipt( Receipt r, const Owned &owned )\n{" ) );
    ASSERT_TRUE( body.endsWith( QStringLiteral( "r.restoreSavedCut(); return r;" ) ) );
}

// Row 7d. Every save row runs savedCopy. Nothing stands between the copy and the write.
TEST( ShortOpenSavedCut, PinExportReceiptWritesTheSavedCopy )
{
    const QString body = functionText( QStringLiteral( "platform/qt/MainWindow.cpp" ),
        QStringLiteral( "void MainWindow::on_actionExportReceipt_triggered()\n{" ) );
    const int capture = body.indexOf( QStringLiteral( "setReceipt( ACTIVE_RECEIPT );" ) );
    const int write = body.indexOf( QStringLiteral(
        "ReceiptSettings saved = receipt_cut::savedCopy( *GET_RECEIPT( clipToExport ) ); writeXmlElementsToFile( &xmlWriter, &saved );" ) );
    ASSERT_TRUE( capture > 0 );
    ASSERT_TRUE( write > capture );
    ASSERT_EQ( 1, body.count( QStringLiteral( "writeXmlElementsToFile(" ) ) );
}

// Row 7e: the text of a receipt holds the cut that the receipt shows, both ends, each under its own name.
TEST( ShortOpenSavedCut, ReceiptTextHoldsBothEndsOfTheShownCut )
{
    ReceiptSettings r = receiptWithCut( 100, 900 );
    openAndCapture( r, 700 );
    ASSERT_TRUE( ( QStringList{ QStringLiteral( "cutIn=100" ), QStringLiteral( "cutOut=700" ) } ) == fileCutElements( r ) );
}

// An export job keeps the shown cut as well.
TEST( ShortOpenSavedCut, PinExportJobsAndReceiptTextKeepTheShownCut )
{
    const QString job = functionText( QStringLiteral( "platform/qt/MainWindow.cpp" ),
        QStringLiteral( "bool MainWindow::addClipToExportQueue(int row, QString fileName)\n{" ) );
    ASSERT_TRUE( job.contains( QStringLiteral( "receipt->setCutIn( GET_RECEIPT( row )->cutIn() );" ) ) );
    ASSERT_TRUE( job.contains( QStringLiteral( "receipt->setCutOut( GET_RECEIPT( row )->cutOut() );" ) ) );
    const QString text = functionText( QStringLiteral( "platform/qt/MainWindow.cpp" ),
        QStringLiteral( "void MainWindow::writeXmlElementsToFile(QXmlStreamWriter *xmlWriter, ReceiptSettings *receipt)\n{" ) );
    ASSERT_EQ( 1, text.count( QStringLiteral( "receipt_cut::writeXml( *xmlWriter, *receipt );" ) ) );
    ASSERT_FALSE( text.contains( QStringLiteral( "\"cutIn\"" ) ) );
    ASSERT_FALSE( text.contains( QStringLiteral( "\"cutOut\"" ) ) );
}

// Row 7f. Every save row runs capture. setReceipt calls captureReceiptControls before every save.
TEST( ShortOpenSavedCut, PinTheBoxesGoIntoTheReceiptThroughCapture )
{
    const QString controls = functionText( QStringLiteral( "platform/qt/MainWindow.cpp" ),
        QStringLiteral( "void MainWindow::captureReceiptControls( ReceiptSettings *receipt )\n{" ) );
    ASSERT_TRUE( controls.contains( QStringLiteral(
        "receipt_cut::capture( *receipt, ui->spinBoxCutIn->value(), ui->spinBoxCutOut->value() );" ) ) );
    ASSERT_FALSE( controls.contains( QStringLiteral( "receipt->setCut" ) ) );
    const QString set = functionText( QStringLiteral( "platform/qt/MainWindow.cpp" ),
        QStringLiteral( "void MainWindow::setReceipt( ReceiptSettings *receipt )\n{" ) );
    ASSERT_TRUE( set.contains( QStringLiteral( "captureReceiptControls( receipt );" ) ) );
}

// Row 7g. Row 3e runs forPlay. Play writes the cut with two direct setters, because ClipOpenAbortR5Wiring finds and counts the
// direct writes to the active receipt; so this row reads them, and does not run them.
TEST( ShortOpenSavedCut, PinPlayTakesItsRangeFromForPlayAndWritesIt )
{
    const QString play = functionText( QStringLiteral( "platform/qt/MainWindow.cpp" ),
        QStringLiteral( "bool MainWindow::normalizePlaybackCutRangeForLoadedClip( const char *where )\n{" ) );
    ASSERT_TRUE( play.contains( QStringLiteral(
        "const playback_frame_range::CutRange normalized = "
        "receipt_cut::forPlay( ui->spinBoxCutIn->value(), ui->spinBoxCutOut->value(), totalFrames );" ) ) );
    ASSERT_TRUE( play.contains( QStringLiteral(
        "ui->spinBoxCutIn->setValue( normalized.cutIn ); ui->spinBoxCutOut->setValue( normalized.cutOut ); "
        "if( playbackCutRangeRepairWritesReceipt( normalized.changed, receiptOwnedByLoadedClip( \"play-cut-range-repair\" ) ) ) { "
        "ACTIVE_RECEIPT->setCutIn( static_cast<uint32_t>( normalized.cutIn ) ); "
        "ACTIVE_RECEIPT->setCutOut( static_cast<uint32_t>( normalized.cutOut ) ); }" ) ) );
}
