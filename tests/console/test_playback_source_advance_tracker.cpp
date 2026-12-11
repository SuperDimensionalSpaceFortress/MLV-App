// PLAYBACK-HFR-CONFORM-DEFAULT-1 item 8: the timeline-speed and largest-jump measures the live
// acceptance reads (source frames advanced per wall second; max jump between presented source
// frames with the loop wrap excluded).
#include "../common/minitest.h"

#include "../../platform/qt/PlaybackSourceAdvanceTracker.h"
#include "../../platform/qt/PlaybackFrameRange.h"

TEST(PlaybackSourceAdvanceTracker, EveryFrameShownAt24FpsIsUnitJumpsAt24SourceFps)
{
    PlaybackSourceAdvanceTracker t;
    for (int i = 0; i <= 720; ++i) { // 30 s at 24 new frames/s
        t.notePresented(i / 24.0, i, false, 0, 9999);
    }
    ASSERT_EQ(721u, t.presented());
    ASSERT_EQ(720, t.advancedFrames());
    ASSERT_EQ(1, t.maxJump());
    ASSERT_NEAR(24.0, t.sourceFps(), 1e-9);
    ASSERT_EQ(0u, t.wraps());
    ASSERT_EQ(0u, t.backwardJumps());
    ASSERT_EQ(0u, t.repeatedFrames());
}

// A timeline running at 60 fps that only presents every ~2.5th frame shows 24 new frames/s but
// is exactly the defect the presents counter cannot see.
TEST(PlaybackSourceAdvanceTracker, SkippingTimelineHasBigJumpsAndFastSourceFps)
{
    PlaybackSourceAdvanceTracker t;
    int frame = 0;
    for (int i = 0; i <= 240; ++i) { // 10 s, 24 presents/s
        t.notePresented(i / 24.0, frame, false, 0, 9999);
        frame += (i % 2 == 0) ? 2 : 3; // 2.5 source frames per present == 60 source fps
    }
    ASSERT_TRUE(t.maxJump() >= 3);
    ASSERT_NEAR(60.0, t.sourceFps(), 0.5);
}

TEST(PlaybackSourceAdvanceTracker, LoopWrapIsExcludedFromMaxJumpButCountsAsAdvance)
{
    PlaybackSourceAdvanceTracker t;
    // Range [0, 9]; 8, 9, then wrap to 0, 1.
    t.notePresented(0.0, 8, false, 0, 9);
    t.notePresented(1.0, 9, false, 0, 9);
    t.notePresented(2.0, 0, true, 0, 9);  // 9 -> 0 is one step
    t.notePresented(3.0, 1, false, 0, 9);
    ASSERT_EQ(1u, t.wraps());
    ASSERT_EQ(1, t.maxJump());
    ASSERT_EQ(3, t.advancedFrames());
    ASSERT_EQ(0u, t.backwardJumps());
    ASSERT_NEAR(1.0, t.sourceFps(), 1e-9);
}

TEST(PlaybackSourceAdvanceTracker, WrapWithSkippedFramesCreditsTheRealDistance)
{
    PlaybackSourceAdvanceTracker t;
    t.notePresented(0.0, 7, false, 0, 9);
    t.notePresented(1.0, 1, true, 0, 9); // 7 -> 8 -> 9 -> 0 -> 1 == 4 steps
    ASSERT_EQ(4, t.advancedFrames());
    ASSERT_EQ(0, t.maxJump()); // wrap only: no ordinary forward jump recorded
}

TEST(PlaybackSourceAdvanceTracker, BackwardAndRepeatedFramesAreCountedNotCredited)
{
    PlaybackSourceAdvanceTracker t;
    t.notePresented(0.0, 10, false, 0, 99);
    t.notePresented(0.1, 10, false, 0, 99); // repeat
    t.notePresented(0.2, 4, false, 0, 99);  // scrub back, no loop wrap
    t.notePresented(0.3, 5, false, 0, 99);
    ASSERT_EQ(1u, t.repeatedFrames());
    ASSERT_EQ(1u, t.backwardJumps());
    ASSERT_EQ(1, t.advancedFrames());
    ASSERT_EQ(1, t.maxJump());
}

TEST(PlaybackSourceAdvanceTracker, FewerThanTwoPresentsReportsNoRate)
{
    PlaybackSourceAdvanceTracker t;
    ASSERT_EQ(0.0, t.sourceFps());
    t.notePresented(5.0, 3, false, 0, 9);
    ASSERT_EQ(0.0, t.spanSeconds());
    ASSERT_EQ(0.0, t.sourceFps());
    t.reset();
    ASSERT_EQ(0u, t.presented());
    ASSERT_EQ(0, t.maxJump());
}

// HFR-NATIVE-60FPS-FULLRES-1-MERGE-MASTER r16 (adversary A1 on ff41b4fa): Loop + drop-frame, cut 1..720
// (0-based 0..719), previous presented frame 700. advanceDropFrameTick(700, 19, 1, 720, true) returns frame 0
// with wrapped = true, and frame 0 is presented next. The inference (isContactSheetLoopWrapTransition) needs a
// jump back of at least 711, so it misses this; MainWindow fed only the inference to the tracker, which then
// counted a backward jump, no wrap and no source advance across it. The engine's wrap count now decides
// (presentationLoopWraps), driven exactly as MainWindow::notePlaybackSmokePresentedFrame drives it.
namespace
{
struct PresentDriver
{
    PlaybackSourceAdvanceTracker tracker;
    int engineWraps = 0;
    int consumed = 0;
    int presented = 0;
    // r21 (key3 M-HFR-DROP-WRAP-WIDTH): the width each wrap is credited. -1 = the non-drop Loop wrap from the cut's last frame
    // (cutOut0 - cutIn0 + 1, which is loopWrapWidth(cutOut0, cutIn0)); a Loop + Drop Frame case sets the width its tick
    // subtracted (recordedDropWrapWidth).
    int wrapWidth = -1;
    void startMeasuredPlay() { tracker.reset(); consumed = engineWraps; presented = 0; }
    // r17 (adversary A1 on 6451a8d9 / eb5af034): MainWindow passes the live count and the count stamped when the
    // frame was REQUESTED (PresentationContext::engineWrapsAtRequest; r20: a presented lookahead's accepted stamp).
    // stampAtRequest < 0 = requested after every wrap so far.
    void present(double t, int frame, bool loop, int cutIn0, int cutOut0, int stampAtRequest = -1)
    {
        (void)loop;   // the inference (Loop, the jump size) no longer decides the tracker's wrap (re-pass A2)
        const int stamp = stampAtRequest < 0 ? engineWraps : stampAtRequest;
        const int wraps = presentationLoopWraps(engineWraps, stamp, consumed, presented > 0);
        if (wrapWidth < 0) tracker.notePresented(t, frame, wraps, cutIn0, cutOut0);
        else tracker.notePresented(t, frame, wraps, static_cast<int64_t>(wrapWidth) * wraps);
        ++presented;
    }
};

// r21 (key3 on 818dd037, M-HFR-DROP-WRAP-WIDTH): the width MainWindow::playbackHandling records for a Loop + Drop Frame wrap,
// `noteEngineWrap( dropFrameTick.wrapWidth )` (pinned by test_playback_source_advance_wiring.cpp): what the tick subtracted,
// cutOut - cutIn. 818dd037 recorded cutOut - cutIn + 1, one frame more than the timeline travelled.
int recordedDropWrapWidth(const playback_frame_range::DropFrameTickResult &tick, int cutInValue, int cutOutValue)
{
    (void)cutInValue;
    (void)cutOutValue;
    return tick.wrapWidth;
}

// r21 fix iteration 1 (adversary A1 on 43db3021): the width MainWindow::playbackHandling records for a non-drop Loop wrap,
// `noteEngineWrap( playback_frame_range::loopWrapWidth( ui->horizontalSliderPosition->value(), cutInFrame ) )` (pinned by
// test_playback_source_advance_wiring.cpp): the distance from the playhead back to cut-in plus the one frame the wrap was
// granted. 43db3021 recorded the current cut width, cutOut - cutIn + 1.
int recordedLoopWrapWidth(int fromFrame, int cutInFrame, int cutInValue, int cutOutValue)
{
    (void)cutInValue;
    (void)cutOutValue;
    return playback_frame_range::loopWrapWidth(fromFrame, cutInFrame);
}
}

TEST(PlaybackSourceAdvanceTracker, R16AdversaryA1AnEngineWrapTheInferenceMissesIsStillTheWrap)
{
    const playback_frame_range::DropFrameTickResult tick =
        playback_frame_range::advanceDropFrameTick(700.0, 19.0, 1, 720, true);
    ASSERT_TRUE(tick.wrapped);
    ASSERT_EQ(0, static_cast<int>(tick.position));
    ASSERT_FALSE(playback_frame_range::isContactSheetLoopWrapTransition(true, 0, 719, 700, 0));
    PresentDriver d;
    d.wrapWidth = recordedDropWrapWidth(tick, 1, 720);
    d.engineWraps = 3;                  // wraps of an earlier Play in the process are not this Play's
    d.startMeasuredPlay();
    for (int f = 690; f <= 700; ++f) d.present((f - 690) / 24.0, f, true, 0, 719);
    ++d.engineWraps;                    // the drop-frame tick wraps (MainWindow notes it in playbackHandling)
    d.present(11 / 24.0, static_cast<int>(tick.position), true, 0, 719);
    d.present(12 / 24.0, 1, true, 0, 719);
    d.present(13 / 24.0, 2, true, 0, 719);
    ASSERT_EQ(1u, d.tracker.wraps());
    ASSERT_EQ(0u, d.tracker.backwardJumps());
    // r21 (key3 M-HFR-DROP-WRAP-WIDTH): the tick moved 19 frames (700 + 19 - 719 = 0), so the wrap is credited 19, not 20
    ASSERT_EQ(10 + (0 + 719 - 700) + 2, static_cast<int>(d.tracker.advancedFrames()));
    // a later backward seek with no new engine wrap is still a backward jump, never a second wrap
    d.present(14 / 24.0, 1, true, 0, 719);
    ASSERT_EQ(1u, d.tracker.wraps());
    ASSERT_EQ(1u, d.tracker.backwardJumps());
    // a wrap the inference does see takes the engine's wrap once: the next backward seek is not a wrap
    PresentDriver e;
    e.startMeasuredPlay();
    for (int f = 710; f <= 718; ++f) e.present((f - 710) / 24.0, f, true, 0, 719);
    ++e.engineWraps;
    e.present(9 / 24.0, 0, true, 0, 719);
    e.present(10 / 24.0, 5, true, 0, 719);
    e.present(11 / 24.0, 2, true, 0, 719);
    ASSERT_EQ(1u, e.tracker.wraps());
    ASSERT_EQ(1u, e.tracker.backwardJumps());
    // r16 re-pass A1 on c9b4ca5e: the measured Play starts at 718, its first tick wraps (718 + 1 -> 0) BEFORE the
    // first presentation, then 0, 1 and a user seek back to 0. The wrap belongs to the first presentation (which has
    // no transition), never to the seek: advanced 1, no wrap, one backward jump (c9b4ca5e: 720, 1, 0).
    const playback_frame_range::DropFrameTickResult first =
        playback_frame_range::advanceDropFrameTick(718.0, 1.0, 1, 720, true);
    ASSERT_TRUE(first.wrapped);
    ASSERT_EQ(0, static_cast<int>(first.position));
    PresentDriver p;
    p.startMeasuredPlay();
    ++p.engineWraps;
    p.present(0.0, static_cast<int>(first.position), true, 0, 719);
    p.present(1 / 24.0, 1, true, 0, 719);
    p.present(2 / 24.0, 0, true, 0, 719);
    ASSERT_EQ(1, static_cast<int>(p.tracker.advancedFrames()));
    ASSERT_EQ(0u, p.tracker.wraps());
    ASSERT_EQ(1u, p.tracker.backwardJumps());
    // and a wrap followed by a FORWARD presentation requested after it is taken there (r19, sol r18 B1: that frame is
    // the wrap's forward landing): a later backward seek is not the wrap. r21 (key3 M-HFR-DROP-WRAP-WIDTH): the drop-frame
    // tick advanceDropFrameTick(100, 720, 1, 720, true) lands on 101 having moved 720 frames, 101 + 719 - 100 = 720
    // (818dd037: 101 + 720 - 100 = 721, one frame more)
    const playback_frame_range::DropFrameTickResult loopPlusOne =
        playback_frame_range::advanceDropFrameTick(100.0, 720.0, 1, 720, true);
    ASSERT_TRUE(loopPlusOne.wrapped);
    ASSERT_EQ(101, static_cast<int>(loopPlusOne.position));
    PresentDriver q;
    q.wrapWidth = recordedDropWrapWidth(loopPlusOne, 1, 720);
    q.startMeasuredPlay();
    q.present(0.0, 100, true, 0, 719);
    ++q.engineWraps;
    q.present(1 / 24.0, 101, true, 0, 719);
    q.present(2 / 24.0, 50, true, 0, 719);
    ASSERT_EQ(1u, q.tracker.wraps());
    ASSERT_EQ(1u, q.tracker.backwardJumps());
    ASSERT_EQ(720, static_cast<int>(q.tracker.advancedFrames()));
    ASSERT_EQ(0, q.tracker.maxJump());
    // r16 re-pass A2 on 215bd10e: Loop + drop-frame, cut 1..8 (0..7), frame 5 then a backward seek to 4 with no
    // engine wrap. The inference accepts it (a jump of 1 >= 7 - 8), but the tracker takes no wrap and no credit.
    ASSERT_TRUE(playback_frame_range::isContactSheetLoopWrapTransition(true, 0, 7, 5, 4));
    PresentDriver tiny;
    tiny.startMeasuredPlay();
    tiny.present(1.000, 5, true, 0, 7);
    tiny.present(1.010, 4, true, 0, 7);
    ASSERT_EQ(0u, tiny.tracker.wraps());
    ASSERT_EQ(1u, tiny.tracker.backwardJumps());
    ASSERT_EQ(0, static_cast<int>(tiny.tracker.advancedFrames()));
    // no Loop, no engine wrap: a backward seek is never a wrap (the inference's own refusal is unchanged)
    PresentDriver s;
    s.startMeasuredPlay();
    s.present(0.0, 400, false, 0, 719);
    s.present(0.1, 300, false, 0, 719);
    ASSERT_EQ(0u, s.tracker.wraps());
    ASSERT_EQ(1u, s.tracker.backwardJumps());
}

// r17 (adversary A1 on 6451a8d9): Loop on, drop-frame off, cut 1..720 (0..719), presentations 718, 719, 0 at 1.000,
// 1.045 and 1.090 s. Frame 719 was requested before the wrap, but the draw that presents it runs its early/tail
// advance first (MainWindow::finishPresentedFrame / drawFrameReady -> timerFrameEvent -> playbackHandling), and that
// advance wraps the engine to 0 before notePlaybackSmokePresentedFrame reads the count. With the live count, 719 took
// the wrap and 719 -> 0 was a backward jump: advanced 1, wraps 0, backward 1, 11.111 fps. With the request's stamp,
// the wrap belongs to frame 0, the first frame requested after it: advanced 2, wraps 1, backward 0, 22.222 fps.
TEST(PlaybackSourceAdvanceTracker, R17AdversaryA1AFrameRequestedBeforeTheWrapNeverTakesIt)
{
    PresentDriver d;
    d.engineWraps = 2;                       // earlier Plays' wraps
    d.startMeasuredPlay();
    d.present(1.000, 718, true, 0, 719);
    const int stamp719 = d.engineWraps;      // 719 is requested before the wrap ...
    ++d.engineWraps;                         // ... and the draw that presents it wraps the engine first
    d.present(1.045, 719, true, 0, 719, stamp719);
    d.present(1.090, 0, true, 0, 719);       // requested after the wrap
    ASSERT_EQ(2, static_cast<int>(d.tracker.advancedFrames()));
    ASSERT_EQ(1u, d.tracker.wraps());
    ASSERT_EQ(0u, d.tracker.backwardJumps());
    ASSERT_NEAR(2.0 / 0.090, d.tracker.sourceFps(), 1e-9);
    // two in-flight frames (a lookahead request) ahead of the wrap: still only the post-wrap frame takes it
    PresentDriver e;
    e.startMeasuredPlay();
    e.present(1.000, 717, true, 0, 719);
    const int before = e.engineWraps;
    ++e.engineWraps;
    e.present(1.040, 718, true, 0, 719, before);
    e.present(1.080, 719, true, 0, 719, before);
    e.present(1.120, 0, true, 0, 719);
    e.present(1.160, 1, true, 0, 719);
    ASSERT_EQ(4, static_cast<int>(e.tracker.advancedFrames()));
    ASSERT_EQ(1u, e.tracker.wraps());
    ASSERT_EQ(0u, e.tracker.backwardJumps());
    // the stamped wrap is still taken once: a later backward seek (requested after it) is a backward jump
    e.present(1.200, 0, true, 0, 719);
    ASSERT_EQ(1u, e.tracker.wraps());
    ASSERT_EQ(1u, e.tracker.backwardJumps());
    // the consumed count only rises: a frame requested before the measured Play (a stamp below the count at its
    // start) never re-opens the earlier Plays' wraps for the next presentation, so the seek after it is not a wrap
    // (6451a8d9's helper lowered the count to 2 and credited the seek 400 -> 300 as a wrap of 620 frames)
    PresentDriver late;
    late.engineWraps = 3;
    late.startMeasuredPlay();
    late.present(0.000, 400, true, 0, 719, 2);
    late.present(0.040, 300, true, 0, 719);
    ASSERT_EQ(0u, late.tracker.wraps());
    ASSERT_EQ(1u, late.tracker.backwardJumps());
    ASSERT_EQ(0, static_cast<int>(late.tracker.advancedFrames()));
}

// r17 (adversary A1 on eb5af034): lookahead 3, Loop on, drop-frame off, cut 1..720. 718 and the speculative 719, 0
// and 1 are all requested while the count is 0 (a lookahead copies its base request's stamp). The engine wraps, and
// the reused speculative 0 is presented with stamp 0. eb5af034 judged by the stamp alone (0 > 0 is false): 719 -> 0
// was backward, advanced 1, wraps 0, 11.111 fps. r20: drawFrameReady accepts the reused 0 only because it is the engine's
// active target, and the live count at that check stamps it (presentationAcceptedLookaheadStamp): it IS the wrap's landing.
TEST(PlaybackSourceAdvanceTracker, R17AdversaryA1ALookaheadFrameRequestedAcrossTheWrapStillTakesIt)
{
    PresentDriver d;
    d.startMeasuredPlay();
    const int stamp = d.engineWraps;          // 718, 719, 0, 1 requested together
    d.present(1.000, 718, true, 0, 719, stamp);
    ++d.engineWraps;                          // the engine wraps to the cut-in
    d.present(1.045, 719, true, 0, 719, stamp);
    d.present(1.090, 0, true, 0, 719, presentationAcceptedLookaheadStamp(stamp, d.engineWraps)); // the reused speculative frame
    ASSERT_EQ(2, static_cast<int>(d.tracker.advancedFrames()));
    ASSERT_EQ(1u, d.tracker.wraps());
    ASSERT_EQ(0u, d.tracker.backwardJumps());
    ASSERT_NEAR(2.0 / 0.090, d.tracker.sourceFps(), 1e-9);
    d.present(1.135, 1, true, 0, 719, presentationAcceptedLookaheadStamp(stamp, d.engineWraps));
    d.present(1.180, 2, true, 0, 719);        // the first frame requested after the wrap
    ASSERT_EQ(4, static_cast<int>(d.tracker.advancedFrames()));
    ASSERT_EQ(1u, d.tracker.wraps());
    // the wrap was taken once: a later user seek back is a backward jump, not a second wrap
    d.present(1.225, 0, true, 0, 719);
    ASSERT_EQ(1u, d.tracker.wraps());
    ASSERT_EQ(1u, d.tracker.backwardJumps());
    // the wrap's FORWARD landing (a frame requested after it, still ahead of the last presented frame) takes it
    // (r19, sol r18 B1, no forward jump), so a later seek is not credited as the wrap. r21 (key3 M-HFR-DROP-WRAP-WIDTH): the
    // tick advanceDropFrameTick(3, 9, 1, 8, true) moved 9 frames, so 5 + 7 - 3 = 9 (818dd037: 5 + 8 - 3 = 10)
    const playback_frame_range::DropFrameTickResult toFive =
        playback_frame_range::advanceDropFrameTick(3.0, 9.0, 1, 8, true);
    ASSERT_TRUE(toFive.wrapped);
    ASSERT_EQ(5, static_cast<int>(toFive.position));
    PresentDriver f;
    f.wrapWidth = recordedDropWrapWidth(toFive, 1, 8);
    f.startMeasuredPlay();
    f.present(0.0, 3, true, 0, 7);
    ++f.engineWraps;                          // narrow cut 1..8, drop-frame: 3 -> 7 -> wraps -> 5
    f.present(0.1, 5, true, 0, 7, f.engineWraps);
    f.present(0.2, 2, true, 0, 7, f.engineWraps);
    ASSERT_EQ(1u, f.tracker.wraps());
    ASSERT_EQ(1u, f.tracker.backwardJumps());
    ASSERT_EQ(9, static_cast<int>(f.tracker.advancedFrames()));
    ASSERT_EQ(0, f.tracker.maxJump());
}

// r18 (adversary A1 on 26f235a4): Loop on, drop-frame off, cut 1..720 (0..719). The measured Play's FIRST presented
// frame, 719, was requested with stamp 0, and the draw that presents it runs its early advance first, which wraps the
// engine (live 1) before notePlaybackSmokePresentedFrame reads the count. Then 0 and 1 at 1.000, 1.045, 1.090 s.
// e9b8b047 let the first presentation consume every pending wrap whatever its stamp, so 719 took the wrap and
// 719 -> 0 was a backward jump: advanced 1, wraps 0, backward 1, 11.111 fps. The first presentation consumes only
// the wraps before its own request; this wrap stays pending for 0: advanced 2, wraps 1, backward 0, 22.222 fps.
TEST(PlaybackSourceAdvanceTracker, R18AdversaryA1TheFirstFrameRequestedBeforeTheWrapLeavesItPending)
{
    PresentDriver d;
    d.startMeasuredPlay();
    const int stamp719 = d.engineWraps;      // 719 is requested before the wrap ...
    ++d.engineWraps;                         // ... and the draw that presents it wraps the engine first
    d.present(1.000, 719, true, 0, 719, stamp719);
    d.present(1.045, 0, true, 0, 719);       // requested after the wrap
    d.present(1.090, 1, true, 0, 719);
    ASSERT_EQ(2, static_cast<int>(d.tracker.advancedFrames()));
    ASSERT_EQ(1u, d.tracker.wraps());
    ASSERT_EQ(0u, d.tracker.backwardJumps());
    ASSERT_NEAR(2.0 / 0.090, d.tracker.sourceFps(), 1e-9);
    // the wrap was taken once: a later user seek back is a backward jump, not a second wrap
    d.present(1.135, 0, true, 0, 719);
    ASSERT_EQ(1u, d.tracker.wraps());
    ASSERT_EQ(1u, d.tracker.backwardJumps());
    // earlier Plays' wraps stay out: a first frame stamped below the count at the Play's start lowers nothing
    PresentDriver e;
    e.engineWraps = 4;
    e.startMeasuredPlay();
    const int stale = 2;                     // requested before the measured Play started
    ++e.engineWraps;                         // and this Play's own wrap lands before it is presented
    e.present(1.000, 719, true, 0, 719, stale);
    e.present(1.045, 0, true, 0, 719);
    ASSERT_EQ(1u, e.tracker.wraps());
    ASSERT_EQ(0u, e.tracker.backwardJumps());
    ASSERT_EQ(1, static_cast<int>(e.tracker.advancedFrames()));
    // a wrap BEFORE the first frame's request (r16 c9b4ca5e) is still consumed by that first presentation
    PresentDriver p;
    p.startMeasuredPlay();
    ++p.engineWraps;
    p.present(0.0, 0, true, 0, 719, p.engineWraps);
    p.present(1 / 24.0, 1, true, 0, 719);
    p.present(2 / 24.0, 0, true, 0, 719);
    ASSERT_EQ(0u, p.tracker.wraps());
    ASSERT_EQ(1u, p.tracker.backwardJumps());
    // the same wrap pending across a forward in-flight sibling of the first frame: still taken by the backward one
    PresentDriver g;
    g.startMeasuredPlay();
    const int both = g.engineWraps;          // 718 and 719 requested together (lookahead), then the wrap
    ++g.engineWraps;
    g.present(1.000, 718, true, 0, 719, both);
    g.present(1.045, 719, true, 0, 719, both);
    g.present(1.090, 0, true, 0, 719);
    ASSERT_EQ(2, static_cast<int>(g.tracker.advancedFrames()));
    ASSERT_EQ(1u, g.tracker.wraps());
    ASSERT_EQ(0u, g.tracker.backwardJumps());
}

// r19 (sol r18 B1 / fable r18 OPEN 5196d4a6-A1, catalogue row M-HFR-FORWARD-WRAP): Loop + drop-frame, cut 1..8 (0..7).
// 3 is presented at 1.000 s; the next tick advanceDropFrameTick(3, 9, 1, 8, true) wraps the engine and lands on 5,
// requested after the wrap and presented at 1.160 s. 5196d4a6 consumed the wrap because 5 > 3 and returned no wrap:
// advanced 2, wraps 0, maxJump 2, 12.5 source fps. A live engine wrap is the wrap whatever the landing's direction.
// r21 (key3 M-HFR-DROP-WRAP-WIDTH): the tick moved 9 frames (3 + 9 - 7 = 5), so the wrap is credited the 7 frames the tick
// subtracted, 5 + 7 - 3 = 9: advanced 9, wraps 1, maxJump 0, 56.25 fps (818dd037: 5 + 8 - 3 = 10, one frame more).
TEST(PlaybackSourceAdvanceTracker, R19SolB1AForwardWrapLandingCreditsTheLoopDistance)
{
    const playback_frame_range::DropFrameTickResult tick =
        playback_frame_range::advanceDropFrameTick(3.0, 9.0, 1, 8, true);
    ASSERT_TRUE(tick.wrapped);
    ASSERT_EQ(5, static_cast<int>(tick.position));
    PresentDriver d;
    d.wrapWidth = recordedDropWrapWidth(tick, 1, 8);
    d.startMeasuredPlay();
    d.present(1.000, 3, true, 0, 7);
    ++d.engineWraps;                          // the drop-frame tick wraps (MainWindow notes it in playbackHandling)
    d.present(1.160, static_cast<int>(tick.position), true, 0, 7, d.engineWraps);
    ASSERT_EQ(1u, d.tracker.wraps());
    ASSERT_EQ(9, static_cast<int>(d.tracker.advancedFrames()));
    ASSERT_EQ(0, d.tracker.maxJump());
    ASSERT_EQ(0u, d.tracker.backwardJumps());
    ASSERT_EQ(0u, d.tracker.repeatedFrames());
    ASSERT_NEAR(9.0 / 0.160, d.tracker.sourceFps(), 1e-9);
    // the wrap was taken once: the next forward frame is an ordinary step and a later seek back is not a wrap
    d.present(1.200, 6, true, 0, 7);
    d.present(1.240, 2, true, 0, 7);
    ASSERT_EQ(1u, d.tracker.wraps());
    ASSERT_EQ(10, static_cast<int>(d.tracker.advancedFrames()));
    ASSERT_EQ(1, d.tracker.maxJump());
    ASSERT_EQ(1u, d.tracker.backwardJumps());
    // a landing on the frame it left (a full drop-frame loop, requested after the wrap) is the 7 frames the tick moved
    // (advanceDropFrameTick(3, 7, 1, 8, true) lands on 3), never a repeat
    const playback_frame_range::DropFrameTickResult full =
        playback_frame_range::advanceDropFrameTick(3.0, 7.0, 1, 8, true);
    ASSERT_TRUE(full.wrapped);
    ASSERT_EQ(3, static_cast<int>(full.position));
    PresentDriver r;
    r.wrapWidth = recordedDropWrapWidth(full, 1, 8);
    r.startMeasuredPlay();
    r.present(1.000, 3, true, 0, 7);
    ++r.engineWraps;
    r.present(1.160, 3, true, 0, 7, r.engineWraps);
    ASSERT_EQ(1u, r.tracker.wraps());
    ASSERT_EQ(7, static_cast<int>(r.tracker.advancedFrames()));
    ASSERT_EQ(0u, r.tracker.repeatedFrames());
    // an in-flight forward frame requested BEFORE the wrap is still not its landing: the wrap stays pending for the
    // first frame requested after it, here a forward one (6 -> wrap -> 7 over cut 0..7 is 7 + 8 - 6 = 9). 7 is the cut's
    // last frame, which a Loop + Drop Frame tick never returns, so this is the non-drop engine and its width 8.
    PresentDriver g;
    g.startMeasuredPlay();
    g.present(1.000, 4, true, 0, 7);
    const int before = g.engineWraps;
    ++g.engineWraps;
    g.present(1.040, 6, true, 0, 7, before);
    g.present(1.080, 7, true, 0, 7);
    ASSERT_EQ(1u, g.tracker.wraps());
    ASSERT_EQ(2 + 9, static_cast<int>(g.tracker.advancedFrames()));
    ASSERT_EQ(2, g.tracker.maxJump());
    // two wraps, each landed forward by a frame requested between them: each frame takes exactly its own wrap
    PresentDriver two;
    two.startMeasuredPlay();
    two.present(1.000, 2, true, 0, 7);
    ++two.engineWraps;
    const int afterFirst = two.engineWraps;
    ++two.engineWraps;                        // a second wrap before the first one's landing is presented
    two.present(1.100, 4, true, 0, 7, afterFirst);
    ASSERT_EQ(1u, two.tracker.wraps());
    two.present(1.200, 6, true, 0, 7);
    ASSERT_EQ(2u, two.tracker.wraps());
    ASSERT_EQ((4 + 8 - 2) + (6 + 8 - 4), static_cast<int>(two.tracker.advancedFrames()));
    ASSERT_EQ(0, two.tracker.maxJump());
    // no engine wrap: a forward frame is an ordinary jump, never a wrap (the inference still decides nothing)
    PresentDriver n;
    n.startMeasuredPlay();
    n.present(1.000, 3, true, 0, 7);
    n.present(1.160, 5, true, 0, 7);
    ASSERT_EQ(0u, n.tracker.wraps());
    ASSERT_EQ(2, static_cast<int>(n.tracker.advancedFrames()));
    ASSERT_EQ(2, n.tracker.maxJump());
}

// r19 fix iteration 1 (adversary A1 on 924d3d6f): two engine wraps between presentations. Cut 0..7. 5 is presented first;
// the engine wraps, 1 is requested (stamp 1), the engine wraps again before 1 is presented (live 2), then 3 is requested
// after the second wrap (stamp 2). 924d3d6f's backward landing consumed BOTH wraps and credited one cut width, so 3 found
// no pending wrap: advanced 6, wraps 1. Each landing takes only the wraps before its own request, one cut width each:
// 5 -> 1 is 1 + 8 - 5 = 4, 1 -> 3 is 3 + 8 - 1 = 10: advanced 14, wraps 2.
TEST(PlaybackSourceAdvanceTracker, R19AdversaryA1EachLandingTakesOnlyTheWrapsItCrossed)
{
    PresentDriver d;
    d.startMeasuredPlay();
    d.present(1.000, 5, true, 0, 7);
    ++d.engineWraps;
    const int stamp1 = d.engineWraps;         // 1 is requested after the first wrap ...
    ++d.engineWraps;                          // ... and the second wrap lands before 1 is presented
    d.present(1.100, 1, true, 0, 7, stamp1);
    ASSERT_EQ(1u, d.tracker.wraps());
    ASSERT_EQ(4, static_cast<int>(d.tracker.advancedFrames()));
    d.present(1.200, 3, true, 0, 7);          // requested after the second wrap
    ASSERT_EQ(2u, d.tracker.wraps());
    ASSERT_EQ(14, static_cast<int>(d.tracker.advancedFrames()));
    ASSERT_EQ(0, d.tracker.maxJump());
    ASSERT_EQ(0u, d.tracker.backwardJumps());
    ASSERT_NEAR(14.0 / 0.200, d.tracker.sourceFps(), 1e-9);
    // the adversary's same-class case: a FORWARD landing over two wraps, 2 -> (two wraps) -> 4 = 4 + 2 x 8 - 2 = 18
    PresentDriver f;
    f.startMeasuredPlay();
    f.present(1.000, 2, true, 0, 7);
    f.engineWraps += 2;
    f.present(1.100, 4, true, 0, 7);
    ASSERT_EQ(2u, f.tracker.wraps());
    ASSERT_EQ(18, static_cast<int>(f.tracker.advancedFrames()));
    ASSERT_EQ(0, f.tracker.maxJump());
    // a BACKWARD landing over two wraps (fable r18's live=2 row): 6 -> (two wraps) -> 2 = 2 + 2 x 8 - 6 = 12
    PresentDriver b;
    b.startMeasuredPlay();
    b.present(1.000, 6, true, 0, 7);
    b.engineWraps += 2;
    b.present(1.100, 2, true, 0, 7);
    ASSERT_EQ(2u, b.tracker.wraps());
    ASSERT_EQ(12, static_cast<int>(b.tracker.advancedFrames()));
    ASSERT_EQ(0u, b.tracker.backwardJumps());
    // r20: a lookahead spawned before BOTH wraps, accepted as the target after the first, and whose own draw makes the second,
    // lands the first; the other stays pending for the first frame requested after it: 6 -> 2 is 4, 2 -> 3 is 3 + 8 - 2 = 9,
    // total 13 = 3 + 2 x 8 - 6
    PresentDriver l;
    l.startMeasuredPlay();
    const int both = l.engineWraps;
    l.present(1.000, 6, true, 0, 7, both);
    l.engineWraps += 1;
    const int acceptedOnce = presentationAcceptedLookaheadStamp(both, l.engineWraps);
    l.engineWraps += 1;
    l.present(1.050, 2, true, 0, 7, acceptedOnce);
    ASSERT_EQ(1u, l.tracker.wraps());
    l.present(1.100, 3, true, 0, 7);
    ASSERT_EQ(2u, l.tracker.wraps());
    ASSERT_EQ(13, static_cast<int>(l.tracker.advancedFrames()));
    // every wrap is taken once: a later seek back is a backward jump, never a third wrap
    l.present(1.150, 0, true, 0, 7);
    ASSERT_EQ(2u, l.tracker.wraps());
    ASSERT_EQ(1u, l.tracker.backwardJumps());
    // the tracker credits a wrap count directly: true / false still read as 1 / 0
    PlaybackSourceAdvanceTracker t;
    t.notePresented(0.0, 6, 0, 0, 7);
    t.notePresented(1.0, 2, 3, 0, 7);         // three loops of 8 from 6 to 2 = 2 + 24 - 6
    ASSERT_EQ(20, static_cast<int>(t.advancedFrames()));
    ASSERT_EQ(3u, t.wraps());
}

// r19 fix iteration 2 (adversary A1 on 1df419eb): Loop + drop-frame, cut 1..3 (0..2), lookahead depth 2. 0 is presented
// (stamp 0); the cached lookahead 1 was spawned with stamp 0; the engine wraps, advanceDropFrameTick(0, 3, 1, 3, true)
// lands on 1, and drawFrame's request for 1 (at count 1) reuses the cached 1. 1df419eb read the cached frame's own stamp
// 0, so the forward landing looked like an in-flight frame: advanced 1, wraps 0, 20 source fps. The engine's own request
// for the frame stamped a reused lookahead here; r20 replaced that record with the count at drawFrameReady's target check
// (presentationAcceptedLookaheadStamp, as MainWindow::drawFrameReady calls it): wraps 1. r21 (key3 M-HFR-DROP-WRAP-WIDTH): the
// tick moved 3 frames and subtracted 2, so 1 + 2 - 0 = 3, 60 source fps (818dd037: 1 + 3 - 0 = 4, one frame more).
TEST(PlaybackSourceAdvanceTracker, R19AdversaryA1ReusedLookaheadIsStampedByTheEnginesOwnRequest)
{
    const playback_frame_range::DropFrameTickResult tick =
        playback_frame_range::advanceDropFrameTick(0.0, 3.0, 1, 3, true);
    ASSERT_TRUE(tick.wrapped);
    ASSERT_EQ(1, static_cast<int>(tick.position));
    PresentDriver d;
    d.wrapWidth = recordedDropWrapWidth(tick, 1, 3);
    d.startMeasuredPlay();
    d.present(1.000, 0, true, 0, 2);
    const int lookaheadStamp = d.engineWraps;                 // the cached 1 was spawned before the wrap
    ++d.engineWraps;                                          // the engine wraps, and 1 is its active target
    const int stamp = presentationAcceptedLookaheadStamp(lookaheadStamp, d.engineWraps);
    ASSERT_EQ(1, stamp);
    d.present(1.050, 1, true, 0, 2, stamp);
    ASSERT_EQ(1u, d.tracker.wraps());
    ASSERT_EQ(3, static_cast<int>(d.tracker.advancedFrames()));
    ASSERT_EQ(0, d.tracker.maxJump());
    ASSERT_NEAR(3.0 / 0.050, d.tracker.sourceFps(), 1e-9);
    // the reused speculative 0 of eb5af034 (lookahead stamped 0, accepted as the target after the wrap) still lands the
    // wrap backward, once (719 is presented, which a Loop + Drop Frame tick never returns: the non-drop engine, width 720)
    PresentDriver e;
    e.startMeasuredPlay();
    e.present(1.000, 718, true, 0, 719);
    e.present(1.045, 719, true, 0, 719);
    const int spec0 = e.engineWraps;
    ++e.engineWraps;
    e.present(1.090, 0, true, 0, 719, presentationAcceptedLookaheadStamp(spec0, e.engineWraps));
    ASSERT_EQ(1u, e.tracker.wraps());
    ASSERT_EQ(2, static_cast<int>(e.tracker.advancedFrames()));
    ASSERT_EQ(0u, e.tracker.backwardJumps());
}

// r20 (adversary A1 on dbeb9424 and on 5d820339): Loop + drop-frame, a reused lookahead frame. drawFrameReady accepts it because
// it IS the engine's active target, stamps it with the live count there, and only then runs that draw's early/tail advance. That
// advance's request for the next frame overwrote dbeb9424's record of the engine's last request (the pair became (2,1), then (6,1)),
// so the landing read as an in-flight frame: advanced 1, wraps 0, maxJump 1, and advanced 2, wraps 0, maxJump 2.
TEST(PlaybackSourceAdvanceTracker, R20AdversaryA1ALookaheadIsStampedWhenItIsAcceptedAsTheTarget)
{
    // cut 0..3, depth 2: 0 presented, cached 1 stamped 0, advanceDropFrameTick(0, 4, 1, 4, true) wraps and lands on 1.
    // r21 (key3 M-HFR-DROP-WRAP-WIDTH): the tick moved 4 frames and subtracted 3, so 1 + 3 - 0 = 4 (818dd037: 5)
    const playback_frame_range::DropFrameTickResult tick =
        playback_frame_range::advanceDropFrameTick(0.0, 4.0, 1, 4, true);
    ASSERT_TRUE(tick.wrapped);
    ASSERT_EQ(1, static_cast<int>(tick.position));
    PresentDriver d;
    d.wrapWidth = recordedDropWrapWidth(tick, 1, 4);
    d.startMeasuredPlay();
    d.present(1.000, 0, true, 0, 3);
    const int context = d.engineWraps;
    ++d.engineWraps;
    const int accepted = presentationAcceptedLookaheadStamp(context, d.engineWraps);
    ASSERT_EQ(1, accepted);
    d.present(1.050, static_cast<int>(tick.position), true, 0, 3, accepted);
    ASSERT_EQ(4, static_cast<int>(d.tracker.advancedFrames()));
    ASSERT_EQ(1u, d.tracker.wraps());
    ASSERT_EQ(0, d.tracker.maxJump());
    // cut 0..7: 3 presented, cached 5 stamped 0, the engine wraps (advanceDropFrameTick(3, 9, 1, 8, true) lands on 5) and
    // requests 5, and 5's own advance then requests 6: 5 + 7 - 3 = 9, the 9 frames the tick moved (818dd037: 10)
    const playback_frame_range::DropFrameTickResult toFive =
        playback_frame_range::advanceDropFrameTick(3.0, 9.0, 1, 8, true);
    ASSERT_TRUE(toFive.wrapped);
    ASSERT_EQ(5, static_cast<int>(toFive.position));
    PresentDriver f;
    f.wrapWidth = recordedDropWrapWidth(toFive, 1, 8);
    f.startMeasuredPlay();
    f.present(1.000, 3, true, 0, 7);
    const int contextFive = f.engineWraps;
    ++f.engineWraps;
    f.present(1.050, 5, true, 0, 7, presentationAcceptedLookaheadStamp(contextFive, f.engineWraps));
    ASSERT_EQ(9, static_cast<int>(f.tracker.advancedFrames()));
    ASSERT_EQ(1u, f.tracker.wraps());
    ASSERT_EQ(0, f.tracker.maxJump());
    // the count is read BEFORE that draw's own advance: a wrap the advance makes is not this frame's. 6, then cached 7 accepted at
    // count 0 whose early advance wraps (live 1), then cached 0 accepted at count 1 lands it: 7 is one step, 0 is one more
    // (7 is the cut's last frame, which a Loop + Drop Frame tick never returns: the non-drop engine, width 8)
    PresentDriver g;
    g.startMeasuredPlay();
    g.present(1.000, 6, true, 0, 7);
    const int seven = presentationAcceptedLookaheadStamp(g.engineWraps, g.engineWraps);
    ++g.engineWraps;
    g.present(1.050, 7, true, 0, 7, seven);
    ASSERT_EQ(0u, g.tracker.wraps());
    g.present(1.100, 0, true, 0, 7, presentationAcceptedLookaheadStamp(0, g.engineWraps));
    ASSERT_EQ(1u, g.tracker.wraps());
    ASSERT_EQ(2, static_cast<int>(g.tracker.advancedFrames()));
    ASSERT_EQ(1, g.tracker.maxJump());
    ASSERT_EQ(0u, g.tracker.backwardJumps());
    // the rule itself: the later of the two counts, so a frame requested after the check's count keeps its own
    ASSERT_EQ(1, presentationAcceptedLookaheadStamp(0, 1));
    ASSERT_EQ(2, presentationAcceptedLookaheadStamp(2, 1));
    ASSERT_EQ(3, presentationAcceptedLookaheadStamp(3, 3));
}

// r20 (adversary A2 on dbeb9424 and on 5d820339): cut 0..7, 5 presented, an ordinary non-lookahead seek to 4 stamped 0, and its draw's
// early advance wraps the engine (live 1) before it is noted. dbeb9424's backward branch took the wrap: the seek was credited
// 4 + 8 - 5 = 7, wraps 1, backward 0, and the real landing then had no wrap left and counted backward.
TEST(PlaybackSourceAdvanceTracker, R20AdversaryA2ABackwardFrameStampedBeforeAWrapIsNotItsLanding)
{
    // advanceDropFrameTick(4, 5, 1, 8, true) lands on 2, having moved 5 frames: the landing is credited 2 + 7 - 4 = 5, the
    // width the tick subtracted (r21, key3 M-HFR-DROP-WRAP-WIDTH; 818dd037: 2 + 8 - 4 = 6)
    const playback_frame_range::DropFrameTickResult tick =
        playback_frame_range::advanceDropFrameTick(4.0, 5.0, 1, 8, true);
    ASSERT_TRUE(tick.wrapped);
    ASSERT_EQ(2, static_cast<int>(tick.position));
    PresentDriver d;
    d.wrapWidth = recordedDropWrapWidth(tick, 1, 8);
    d.startMeasuredPlay();
    d.present(1.000, 5, true, 0, 7);
    const int seekStamp = d.engineWraps;
    ++d.engineWraps;
    d.present(1.050, 4, true, 0, 7, seekStamp);
    ASSERT_EQ(0, static_cast<int>(d.tracker.advancedFrames()));
    ASSERT_EQ(0u, d.tracker.wraps());
    ASSERT_EQ(1u, d.tracker.backwardJumps());
    d.present(1.100, static_cast<int>(tick.position), true, 0, 7);
    ASSERT_EQ(5, static_cast<int>(d.tracker.advancedFrames()));
    ASSERT_EQ(1u, d.tracker.wraps());
    ASSERT_EQ(1u, d.tracker.backwardJumps());
    ASSERT_EQ(0, d.tracker.maxJump());
    // the same seek when the early advance lands on 0: 0 + 8 - 4 = 4, and the wrap is taken once. The cases below land on
    // cut-in 0, where the non-drop engine lands (cutOut -> cutIn, width 8), and keep that width
    PresentDriver z;
    z.startMeasuredPlay();
    z.present(1.000, 5, true, 0, 7);
    const int seekZero = z.engineWraps;
    ++z.engineWraps;
    z.present(1.050, 4, true, 0, 7, seekZero);
    z.present(1.100, 0, true, 0, 7);
    ASSERT_EQ(4, static_cast<int>(z.tracker.advancedFrames()));
    ASSERT_EQ(1u, z.tracker.wraps());
    ASSERT_EQ(1u, z.tracker.backwardJumps());
    z.present(1.150, 0, true, 0, 7);
    ASSERT_EQ(1u, z.tracker.wraps());
    ASSERT_EQ(1u, z.tracker.repeatedFrames());
    // two backward frames stamped before the wrap: neither is its landing, and the landing is measured from the last of them
    PresentDriver t;
    t.startMeasuredPlay();
    t.present(1.000, 5, true, 0, 7);
    const int twoStamp = t.engineWraps;
    ++t.engineWraps;
    t.present(1.050, 4, true, 0, 7, twoStamp);
    t.present(1.100, 3, true, 0, 7, twoStamp);
    ASSERT_EQ(2u, t.tracker.backwardJumps());
    ASSERT_EQ(0u, t.tracker.wraps());
    t.present(1.150, 0, true, 0, 7);
    ASSERT_EQ(5, static_cast<int>(t.tracker.advancedFrames()));
    ASSERT_EQ(1u, t.tracker.wraps());
    // a forward seek stamped before the wrap is an ordinary forward jump and leaves it pending too
    PresentDriver s;
    s.startMeasuredPlay();
    s.present(1.000, 1, true, 0, 7);
    const int forwardStamp = s.engineWraps;
    ++s.engineWraps;
    s.present(1.050, 4, true, 0, 7, forwardStamp);
    ASSERT_EQ(3, static_cast<int>(s.tracker.advancedFrames()));
    ASSERT_EQ(3, s.tracker.maxJump());
    ASSERT_EQ(0u, s.tracker.wraps());
    s.present(1.100, 0, true, 0, 7);
    ASSERT_EQ(1u, s.tracker.wraps());
    ASSERT_EQ(3 + 4, static_cast<int>(s.tracker.advancedFrames()));
}

// r20 (adversary A1 on ce603f37): Loop on, drop-frame off, cut 1..8 (0..7). 7 is presented, the engine wraps and requests 0, and Cut
// Out moves to 16 before 0 presents. MainWindow passed the current width, so the landing was credited 0 + 16 - 7 = 9, inflating source
// advance and source fps. The recorder keeps each wrap's width from when the engine made it: 0 + 8 - 7 = 1.
TEST(PlaybackSourceAdvanceTracker, R20AdversaryA1AWrapIsCreditedTheCutWidthItHadWhenTheEngineMadeIt)
{
    playback_frame_range::PlaybackWrapRecorder wraps;
    PlaybackSourceAdvanceTracker t;
    int consumed = wraps.engineWraps;
    t.notePresented(1.000, 7, 0, 0, 7);
    wraps.noteEngineWrap(8);
    const int stamp = wraps.engineWraps;      // the request for 0; Cut Out then becomes 16, and no later wrap has happened
    int before = consumed;
    int crossed = presentationLoopWraps(wraps.engineWraps, stamp, consumed, true);
    t.notePresented(1.050, 0, crossed, wraps.engineWrapsWidth(before, crossed));
    ASSERT_EQ(1, crossed);
    ASSERT_EQ(1, static_cast<int>(t.advancedFrames()));
    ASSERT_EQ(1u, t.wraps());
    ASSERT_EQ(0, t.maxJump());
    // two wraps crossed at once, one before and one after the change: 0 -> (8) -> (16) -> 3 = 3 + 8 + 16 - 0 = 27 more
    wraps.noteEngineWrap(8);
    wraps.noteEngineWrap(16);
    before = consumed;
    crossed = presentationLoopWraps(wraps.engineWraps, wraps.engineWraps, consumed, true);
    t.notePresented(1.100, 3, crossed, wraps.engineWrapsWidth(before, crossed));
    ASSERT_EQ(2, crossed);
    ASSERT_EQ(28, static_cast<int>(t.advancedFrames()));
    ASSERT_EQ(3u, t.wraps());
    // the width lookup: nothing crossed, or nothing recorded for a wrap number, is no width
    ASSERT_EQ(int64_t(0), wraps.engineWrapsWidth(1, 0));
    ASSERT_EQ(int64_t(16), wraps.engineWrapsWidth(2, 5));
    ASSERT_EQ(int64_t(0), wraps.engineWrapsWidth(9, 2));
}

// r21 (key3 on 818dd037, catalogue row M-HFR-DROP-WRAP-WIDTH): Loop + Drop Frame, a steady grant of 1.0 per tick at 24 fps.
// advanceDropFrameTick moves back by cutOut - cutIn when it wraps, so cut 1..8 is a loop of 7 ticks (0..6, then 6 + 1 -> 0).
// 818dd037 recorded cutOut - cutIn + 1 = 8 per wrap, crediting 8 frames for every 7 travelled: source_fps 27.43 for a timeline
// moving at 24 (cut 1..24: 25.04, above the 24.72 band; cut 1..1667: 24.014). Driven as MainWindow drives it: the recorder
// notes each wrap with the width playbackHandling records, and every presentation is the frame the tick requested.
TEST(PlaybackSourceAdvanceTracker, R21KeyMHfrDropWrapWidthALoopIsCreditedTheFramesItTravelled)
{
    const int cuts[][2] = { {1, 8}, {1, 24}, {1, 1667}, {5, 12}, {1, 3} };
    for (const auto &cut : cuts)
    {
        const int cutIn = cut[0];
        const int cutOut = cut[1];
        playback_frame_range::PlaybackWrapRecorder rec;
        PlaybackSourceAdvanceTracker t;
        int consumed = rec.engineWraps;
        double position = cutIn - 1;
        t.notePresented(0.0, static_cast<int>(position), 0, int64_t(0));
        const int ticks = 3 * (cutOut - cutIn) + 1;    // three loops and one frame more
        for (int k = 1; k <= ticks; ++k)
        {
            const playback_frame_range::DropFrameTickResult tick =
                playback_frame_range::advanceDropFrameTick(position, 1.0, cutIn, cutOut, true);
            if (tick.wrapped) rec.noteEngineWrap(recordedDropWrapWidth(tick, cutIn, cutOut));
            position = tick.position;
            const int before = consumed;
            const int crossed = presentationLoopWraps(rec.engineWraps, rec.engineWraps, consumed, true);
            t.notePresented(k / 24.0, static_cast<int>(position), crossed, rec.engineWrapsWidth(before, crossed));
        }
        ASSERT_EQ(3, rec.engineWraps);
        ASSERT_EQ(3u, t.wraps());
        ASSERT_EQ(ticks, static_cast<int>(t.advancedFrames()));
        ASSERT_EQ(1, t.maxJump());
        ASSERT_EQ(0u, t.backwardJumps());
        ASSERT_NEAR(24.0, t.sourceFps(), 1e-9);
    }
}
// r21 fix iteration 1 (adversary A1 on 43db3021): Loop on, Drop Frame off, cut 1..8 (0..7). 7 is presented, Cut Out moves to 4
// before the next tick, and the engine's wrap (the playhead 7 is past the new last frame 3) steps 7 -> 0 in one granted frame.
// 43db3021 recorded the current cut width 4: 0 + 4 - 7 = -3, so nothing was credited (source_advanced 0, source_fps 0). The wrap
// is credited the distance it moved the playhead back plus its one frame, 7 - 0 + 1 = 8: 0 + 8 - 7 = 1.
TEST(PlaybackSourceAdvanceTracker, R21AdversaryA1ALoopWrapIsOneFrameWhenTheCutShrankUnderThePlayhead)
{
    struct Case { int from; int cutInValue; int cutOutValue; int lastPresented; int expected; };
    const Case cases[] = {
        {7, 1, 4, 7, 1},          // the adversary's input: Cut Out 8 -> 4 before the wrap
        {12, 1, 8, 12, 1},        // Cut Out 16 -> 8 with the playhead at 12
        {7, 1, 8, 7, 1},          // the steady wrap from the cut's last frame (unchanged: width 8)
        {7, 3, 8, 7, 1},          // cut-in 2: 7 -> 2 is one frame (unchanged: width 6)
        {719, 1, 720, 700, 20},   // 700 presented, 701..719 not, then the wrap: 19 + 1 (unchanged: width 720)
    };
    for (const Case &c : cases)
    {
        playback_frame_range::PlaybackWrapRecorder rec;
        PlaybackSourceAdvanceTracker t;
        int consumed = rec.engineWraps;
        t.notePresented(1.0, c.lastPresented, 0, int64_t(0));
        const int cutInFrame = c.cutInValue - 1;
        rec.noteEngineWrap(recordedLoopWrapWidth(c.from, cutInFrame, c.cutInValue, c.cutOutValue));
        const int before = consumed;
        const int crossed = presentationLoopWraps(rec.engineWraps, rec.engineWraps, consumed, true);
        t.notePresented(1.0 + 1.0 / 24.0, cutInFrame, crossed, rec.engineWrapsWidth(before, crossed));
        ASSERT_EQ(1, crossed);
        ASSERT_EQ(1u, t.wraps());
        ASSERT_EQ(c.expected, static_cast<int>(t.advancedFrames()));
        ASSERT_EQ(0, t.maxJump());
    }
}
// R21-GREEN-ONLY-BEGIN (the RED copy drops these tests: DropFrameTickResult::wrapWidth and loopWrapWidth do not exist before the fix)

// r21 fix iteration 1 (adversary A1 on 43db3021): a non-drop Loop wrap's width is the distance back to cut-in plus its frame.
TEST(PlaybackSourceAdvanceTracker, R21LoopWrapWidthIsTheDistanceBackPlusTheGrantedFrame)
{
    ASSERT_EQ(8, playback_frame_range::loopWrapWidth(7, 0));
    ASSERT_EQ(720, playback_frame_range::loopWrapWidth(719, 0));
    ASSERT_EQ(6, playback_frame_range::loopWrapWidth(7, 2));
    ASSERT_EQ(13, playback_frame_range::loopWrapWidth(12, 0));
    ASSERT_EQ(1, playback_frame_range::loopWrapWidth(4, 4));
}

// r21 (key3 M-HFR-DROP-WRAP-WIDTH): the tick reports the width it subtracted, so the wrap recorder stores the distance the
// timeline moved back, never the cut range's frame count; no wrap is no width.
TEST(PlaybackSourceAdvanceTracker, R21DropFrameTickReportsTheWidthItSubtracted)
{
    const playback_frame_range::DropFrameTickResult wrapped =
        playback_frame_range::advanceDropFrameTick(3.0, 9.0, 1, 8, true);
    ASSERT_TRUE(wrapped.wrapped);
    ASSERT_EQ(7, wrapped.wrapWidth);
    ASSERT_NEAR(3.0 + 9.0 - wrapped.wrapWidth, wrapped.position, 1e-12);
    const playback_frame_range::DropFrameTickResult step =
        playback_frame_range::advanceDropFrameTick(3.0, 1.0, 1, 8, true);
    ASSERT_FALSE(step.wrapped);
    ASSERT_EQ(0, step.wrapWidth);
    const playback_frame_range::DropFrameTickResult clamped =
        playback_frame_range::advanceDropFrameTick(5.0, 9.0, 1, 8, false);
    ASSERT_FALSE(clamped.wrapped);
    ASSERT_EQ(0, clamped.wrapWidth);
    ASSERT_EQ(7, static_cast<int>(clamped.position));
    const playback_frame_range::DropFrameTickResult offset =
        playback_frame_range::advanceDropFrameTick(10.0, 2.0, 5, 12, true);
    ASSERT_TRUE(offset.wrapped);
    ASSERT_EQ(12 - 5, offset.wrapWidth);
    ASSERT_EQ(5, static_cast<int>(offset.position));
}

// HFR-NATIVE-60FPS-FULLRES-1 r29 (adversary A1 on cf403dba, A2 on 4201a437): the conform tracker is credited at a surface's PAINT,
// never at the hand-off. The adversary's sequence: 100 painted, 101 handed over with its paint deferred, the gate's 100 ms paint
// wait expires, 102 is handed over before 101 paints, and the surface paints 102. A hand-off credit read 100, 101, 102 and
// max_jump=1; the screen showed 100 then 102.
TEST(PlaybackSourceAdvanceTracker, R29A1AFrameReplacedBeforeItsPaintIsNeverCredited)
{
    PlaybackSourceAdvanceTracker t;
    PlaybackPaintCreditLedger ledger;
    ledger.noteSubmitted(11, 100, 0, 0, t);
    ledger.notePainted(11, 1.000, t);
    ledger.noteSubmitted(12, 101, 0, 0, t);     // paint deferred past the gate's wait
    ASSERT_TRUE(ledger.waiting());
    ledger.noteSubmitted(13, 102, 0, 0, t);     // replaces 101 on the surface before 101 painted
    ledger.notePainted(13, 1.104, t);
    ASSERT_EQ(2u, t.presented());
    ASSERT_EQ(2, t.maxJump());                  // 100 -> 102: the skipped frame is visible
    ASSERT_EQ(2, t.advancedFrames());
    ASSERT_EQ(1u, ledger.superseded());
    ASSERT_EQ(2u, ledger.credited());
    ASSERT_EQ(3u, ledger.submitted());
    ASSERT_FALSE(ledger.waiting());
    ASSERT_EQ(100, t.firstFrame());
    ASSERT_EQ(102, t.lastFrame());
}

// A frame credited at its paint, at the paint's time (the span ends at the last paint, not the last hand-off); a frame still
// waiting is not credited.
TEST(PlaybackSourceAdvanceTracker, R29A1EveryFramePaintedIsCreditedAtItsPaintTime)
{
    PlaybackSourceAdvanceTracker t;
    PlaybackPaintCreditLedger ledger;
    for (int i = 0; i <= 24; ++i) {
        ledger.noteSubmitted(static_cast<uint64_t>(100 + i), i, 0, 0, t);
        ASSERT_EQ(static_cast<uint64_t>(i), t.presented());   // handed over, not painted: not credited
        ledger.notePainted(static_cast<uint64_t>(100 + i), i / 24.0 + 0.005, t);
    }
    ASSERT_EQ(25u, t.presented());
    ASSERT_EQ(1, t.maxJump());
    ASSERT_NEAR(1.0, t.spanSeconds(), 1e-9);
    ASSERT_EQ(0u, ledger.superseded());
    ledger.noteSubmitted(200, 25, 0, 0, t);
    ASSERT_EQ(25u, t.presented());
    ASSERT_EQ(24, t.lastFrame());
    ASSERT_TRUE(ledger.waiting());
}

// A paint inside the present lands before finishPresentedFrame records the hand-off: the newest painted serial is kept and the
// hand-off is credited at once, at the paint's time. A newer serial painted while an older one waits supersedes the older.
TEST(PlaybackSourceAdvanceTracker, R29A1APaintBeforeItsHandOffIsRecordedStillCredits)
{
    PlaybackSourceAdvanceTracker t;
    PlaybackPaintCreditLedger ledger;
    ledger.noteSubmitted(5, 40, 0, 0, t);
    ledger.notePainted(5, 2.000, t);
    ledger.noteSubmitted(6, 41, 0, 0, t);       // waits
    ledger.notePainted(7, 2.050, t);            // 42 painted synchronously, before its hand-off is recorded
    ASSERT_EQ(1u, ledger.superseded());         // 41 never reached the screen
    ledger.noteSubmitted(7, 42, 0, 0, t);
    ASSERT_EQ(2u, t.presented());
    ASSERT_EQ(2, t.maxJump());
    ASSERT_NEAR(0.050, t.spanSeconds(), 1e-9);
    ASSERT_FALSE(ledger.waiting());
    // a stale, older serial (another surface repainting what it last drew) changes nothing
    ledger.noteSubmitted(8, 43, 0, 0, t);
    ledger.notePainted(5, 2.060, t);
    ASSERT_TRUE(ledger.waiting());
    ASSERT_EQ(2u, t.presented());
    ledger.notePainted(8, 2.070, t);
    ledger.notePainted(8, 2.080, t);            // a repaint of the same serial credits nothing twice
    ASSERT_EQ(3u, t.presented());
}

// The loop wraps a superseded frame carried were crossed all the same: they pass to the next credited frame. A submission with no
// serial can never be matched to a paint and is never credited (fail closed).
TEST(PlaybackSourceAdvanceTracker, R29A1SupersededWrapsCarryAndUnverifiedSubmissionsNeverCredit)
{
    PlaybackSourceAdvanceTracker t;
    PlaybackPaintCreditLedger ledger;
    ledger.noteSubmitted(1, 6, 0, 0, t);
    ledger.notePainted(1, 0.0, t);
    ledger.noteSubmitted(2, 7, 0, 0, t);
    ledger.notePainted(2, 0.1, t);
    ledger.noteSubmitted(3, 0, 1, 8, t);        // the wrap's landing, replaced before its paint
    ledger.noteSubmitted(4, 1, 0, 0, t);
    ledger.notePainted(4, 0.2, t);
    ASSERT_EQ(1u, t.wraps());
    ASSERT_EQ(1 + 2, t.advancedFrames());       // 6 -> 7, then 7 -> (wrap, cut 0..7) -> 1 = 1 + 8 - 7 = 2
    ASSERT_EQ(1, t.maxJump());
    PlaybackSourceAdvanceTracker u;
    PlaybackPaintCreditLedger unverified;
    unverified.noteSubmitted(0, 10, 0, 0, u);
    unverified.notePainted(0, 1.0, u);
    ASSERT_EQ(0u, u.presented());
    ASSERT_EQ(1u, unverified.unverified());
    ASSERT_FALSE(unverified.waiting());
}

// The surfaces report through one sink; without one, a paint report is a no-op.
namespace {
struct R29SinkProbe { uint64_t last = 0; int calls = 0; };
void r29Sink(void *context, uint64_t serial) { auto *p = static_cast<R29SinkProbe *>(context); p->last = serial; ++p->calls; }
}
TEST(PlaybackSourceAdvanceTracker, R29A1PaintCreditSinkRoutesEverySurfaceReport)
{
    R29SinkProbe probe;
    playback_paint_credit::notePainted(9);       // no sink installed: nothing
    playback_paint_credit::setSink(&r29Sink, &probe);
    playback_paint_credit::notePainted(0);       // no serial: nothing
    playback_paint_credit::notePainted(42);
    playback_paint_credit::setSink(nullptr, nullptr);
    playback_paint_credit::notePainted(43);
    ASSERT_EQ(1, probe.calls);
    ASSERT_EQ(42u, probe.last);
}

// r29 fix iteration 1 (adversary A3 on 88eea505, advisory): only a frame whose own serial painted is credited. A hand-off recorded after
// a NEWER serial painted (serial 13 painted, then 12 recorded) was never on screen: 13 replaced it. Only the exact serial the surface
// last painted is credited at once (the synchronous paint inside its own present).
TEST(PlaybackSourceAdvanceTracker, R29IterationOneAHandOffRecordedAfterANewerPaintIsNeverCredited)
{
    PlaybackSourceAdvanceTracker t;
    PlaybackPaintCreditLedger ledger;
    ledger.notePainted(13, 1.050, t);
    ledger.noteSubmitted(12, 101, 0, 0, t);
    ASSERT_EQ(0u, t.presented());
    ASSERT_EQ(1u, ledger.superseded());
    ASSERT_FALSE(ledger.waiting());
    ledger.noteSubmitted(13, 102, 0, 0, t);      // the frame that painted: credited at its paint's time
    ASSERT_EQ(1u, t.presented());
    ASSERT_EQ(102, t.lastFrame());
}

// r29 fix iteration 2 (adversary A1 on 07226bc0): a paint inside an offscreen grab (the contact sheet's viewport()->grab(), the GL
// window's capture paintGL before its swap) is not a display: inside an OffscreenPaintScope a surface's report credits nothing. The
// frame stays waiting, so the normal paint that follows credits it; a submission before that paint supersedes it.
TEST(PlaybackSourceAdvanceTracker, R29IterationTwoAnOffscreenGrabPaintIsNeverADisplay)
{
    R29SinkProbe probe;
    playback_paint_credit::setSink(&r29Sink, &probe);
    {
        const playback_paint_credit::OffscreenPaintScope offscreen;
        playback_paint_credit::notePainted(124);
        {
            const playback_paint_credit::OffscreenPaintScope nested;
            playback_paint_credit::notePainted(124);
        }
        playback_paint_credit::notePainted(124);   // still inside the outer scope
    }
    ASSERT_EQ(0, probe.calls);
    playback_paint_credit::notePainted(124);       // the normal paint after the grab
    playback_paint_credit::setSink(nullptr, nullptr);
    ASSERT_EQ(1, probe.calls);
    ASSERT_EQ(124u, probe.last);
}

// r30 (adversary A1 on 71104385, Dot B1): the conform GATE reads a COMPOSED paint. r29 kept an offscreen grab's paint out of the
// tracker's credit, but each surface still promoted its raw painted serial inside the grab, and the gate's paint check read that
// serial, so the adversary's input opened the gate on a frame never composed. Its literal input: frame 100 / serial 10 genuinely
// painted; frame 101 / serial 11 submitted; a contact-sheet viewport grab paints serial 11 offscreen; before kConformPaintWaitMs an
// 8 ms tick asks the gate, and frame 102 would replace never-displayed 101. ComposedPaintSerial (what each surface's paint-pending
// query now reads) ignores a paint inside an OffscreenPaintScope, so 101 is still pending and the displayed input stays -1.
TEST(PlaybackSourceAdvanceTracker, R30AnOffscreenGrabPaintNeverOpensTheConformGate)
{
    playback_paint_credit::ComposedPaintSerial surface;
    uint64_t submitted = 10;
    surface.notePaint(10);                                  // frame 100 / serial 10 genuinely painted
    ASSERT_FALSE(surface.pendingFor(submitted, 10));
    submitted = 11;                                         // frame 101 / serial 11 handed to the surface
    ASSERT_TRUE(surface.pendingFor(submitted, 11));
    {
        const playback_paint_credit::OffscreenPaintScope grab;   // grabGraphicsViewportOffscreen(): paintGL / paintEvent into a pixmap
        surface.notePaint(11);
        surface.noteCleared();                              // nor does an offscreen paint that drew nothing clear the composed state
    }
    ASSERT_TRUE(surface.pendingFor(submitted, 11));         // never composed: still pending
    ASSERT_EQ(10u, surface.serial());
    ASSERT_TRUE(surface.valid());
    // the gate's input (MainWindow::conformDisplayedFramePaintPending): 8 ms after the hand-off the frame is not displayed yet
    ASSERT_TRUE(playback_frame_range::conformDisplayPaintPending(surface.pendingFor(submitted, 11), 8.0));
    surface.notePaint(11);                                  // the normal paint that composes it
    ASSERT_FALSE(surface.pendingFor(submitted, 11));
    ASSERT_FALSE(playback_frame_range::conformDisplayPaintPending(surface.pendingFor(submitted, 11), 8.0));
    // a composed paint that draws nothing (no texture) leaves the frame unpainted again; a serial never handed over is never pending
    surface.noteCleared();
    ASSERT_TRUE(surface.pendingFor(submitted, 11));
    ASSERT_FALSE(surface.pendingFor(submitted, 12));
    ASSERT_FALSE(surface.pendingFor(submitted, 0));
    surface.reset();
    ASSERT_FALSE(surface.valid());
    ASSERT_EQ(0u, surface.serial());
}

// PLAYBACK-STALE-POSITION-FOLD-CONTRACT-1 r1: the paint credit of a POSITION CORRECTION, driven as MainWindow drives it. The drop
// tick records the correction (PlaybackWrapRecorder::noteEngineCorrection) before its laps, the presentation's hand-off asks
// paintCreditHandOff for the rebase and the post-correction wrap width, and the ledger rebases the tracker before crediting.
namespace
{
struct CorrectionPaint
{
    PlaybackSourceAdvanceTracker tracker;
    PlaybackPaintCreditLedger ledger;
    playback_frame_range::PlaybackWrapRecorder recorder;
    uint64_t serial = 0;
    int wrapsConsumed = 0;
    int correctionsConsumed = 0;
    double now = 1.0;

    // the engine's drop-frame tick from \a start (MainWindow::playbackHandling's order); returns the frame the slider shows
    int tick( double start, double grant, int cutIn, int cutOut, bool loop )
    {
        const playback_frame_range::DropFrameTickResult t =
            playback_frame_range::advanceDropFrameTick( start, grant, cutIn, cutOut, loop, false );
        if( t.corrected ) recorder.noteEngineCorrection( playback_frame_range::dropFrameCorrectionFrame( t.correctedStart ) );
        if( t.wrapped ) recorder.noteEngineWrap( t.wrapWidth, t.wrapLaps );
        return static_cast<int>( t.position );
    }
    // a request stamped now and handed to the surface (notePlaybackSmokePresentedFrame), not yet painted
    uint64_t submit( int frame )
    {
        const bool havePrevious = serial > 0;
        const int wrapsBefore = wrapsConsumed;
        const int wraps = presentationLoopWraps( recorder.engineWraps, recorder.engineWraps, wrapsConsumed, havePrevious );
        const int correctionsBefore = correctionsConsumed;
        const int corrections = presentationLoopWraps( recorder.engineCorrections, recorder.engineCorrections,
                                                       correctionsConsumed, havePrevious );
        const playback_frame_range::PaintCreditHandOff handOff =
            playback_frame_range::paintCreditHandOff( recorder, wrapsBefore, wraps, correctionsBefore, corrections );
        ++serial;
        ledger.noteSubmitted( serial, frame, wraps, handOff.wrapsWidth, handOff.rebase, handOff.rebaseFrame, tracker );
        return serial;
    }
    void paint( uint64_t s ) { now += 0.042; ledger.notePainted( s, now, tracker ); }
    void present( int frame ) { paint( submit( frame ) ); }
};
} // namespace

// Sol r9 B1 on 4279b9ee: Loop, cut 1..50, frame 10 painted, the stale drop position 120 folds to 22 with a grant of 0 or 0.192.
// 4279b9ee credited 12 frames and max_jump 12; the correction is a rebase, so nothing is credited.
TEST(PlaybackSourceAdvanceTracker, R1AStaleCorrectionAboveTheLastPaintIsARebaseNotAJump)
{
    const double grants[] = { 0.0, 0.192 };
    for( double grant : grants )
    {
        CorrectionPaint p;
        p.present( 10 );
        const int frame = p.tick( 120.0, grant, 1, 50, true );
        ASSERT_EQ(22, frame);
        p.present( frame );
        ASSERT_EQ(0LL, (long long)p.tracker.advancedFrames());   // 4279b9ee: 12
        ASSERT_EQ(0, p.tracker.maxJump());                        // 4279b9ee: 12
        ASSERT_EQ(0ull, (unsigned long long)p.tracker.backwardJumps());
        ASSERT_EQ(0ull, (unsigned long long)p.tracker.repeatedFrames());
        ASSERT_EQ(1ull, (unsigned long long)p.tracker.rebases());
        ASSERT_EQ(0ull, (unsigned long long)p.tracker.wraps());
        ASSERT_EQ(0, p.recorder.replayCount());
    }
}

// Sol r9 B2: cut 41..50, frame 10 painted, the start below the cut folds to 40: 0 credited, max_jump 0 (76e554e3 booked 30).
TEST(PlaybackSourceAdvanceTracker, R1ABelowCutCorrectionIsARebaseNotTravel)
{
    CorrectionPaint p;
    p.present( 10 );
    const int frame = p.tick( 10.0, 0.0, 41, 50, true );
    ASSERT_EQ(40, frame);
    p.present( frame );
    ASSERT_EQ(0LL, (long long)p.tracker.advancedFrames());       // 4279b9ee folds nothing; 76e554e3 booked 30
    ASSERT_EQ(0, p.tracker.maxJump());
    ASSERT_EQ(1ull, (unsigned long long)p.tracker.rebases());
}

// Travel after the correction IS credited, and is a real jump: rebase 22, present 25 books 3 frames and max_jump 3.
TEST(PlaybackSourceAdvanceTracker, R1TravelAfterARebaseIsCreditedAndIsAJump)
{
    CorrectionPaint p;
    p.present( 10 );
    p.recorder.noteEngineCorrection( 22 );
    p.present( 25 );
    ASSERT_EQ(3LL, (long long)p.tracker.advancedFrames());
    ASSERT_EQ(3, p.tracker.maxJump());
    ASSERT_EQ(1ull, (unsigned long long)p.tracker.rebases());
    // the rebase is one-shot: the next frame is an ordinary step from 25
    p.present( 26 );
    ASSERT_EQ(4LL, (long long)p.tracker.advancedFrames());
    ASSERT_EQ(3, p.tracker.maxJump());
}

// A rebase landing replaced before its paint passes the rebase on, as carried wraps pass: 22 (rebase 22) superseded by 23, which is
// painted, credits 1, never 13.
TEST(PlaybackSourceAdvanceTracker, R1ASupersededRebaseCarriesToTheNextSubmission)
{
    CorrectionPaint p;
    p.present( 10 );
    p.tick( 120.0, 0.0, 1, 50, true );
    p.submit( 22 );                     // superseded below, never painted
    const uint64_t s = p.submit( 23 );
    p.paint( s );
    ASSERT_EQ(1LL, (long long)p.tracker.advancedFrames());       // 4279b9ee: 13
    ASSERT_EQ(1, p.tracker.maxJump());
    ASSERT_EQ(1ull, (unsigned long long)p.ledger.superseded());
    // an unverified (serial 0) submission carries it too: rebase 40, a serial-0 hand-off, then 41 painted credits 1
    CorrectionPaint q;
    q.present( 10 );
    q.recorder.noteEngineCorrection( 40 );
    q.ledger.noteSubmitted( 0, 40, 0, 0, true, 40, q.tracker );
    q.ledger.noteSubmitted( 99, 41, 0, 0, q.tracker );
    q.ledger.notePainted( 99, 2.0, q.tracker );
    ASSERT_EQ(1LL, (long long)q.tracker.advancedFrames());       // 4279b9ee: 31
    // a newer rebase wins and drops the carried wrap width (that travel was before it), keeping the carried count
    PlaybackSourceAdvanceTracker t;
    PlaybackPaintCreditLedger l;
    l.noteSubmitted( 1, 10, 0, 0, t );
    l.notePainted( 1, 1.0, t );
    l.noteSubmitted( 2, 5, 1, 49, true, 2, t );   // a lap to 5 after a rebase to 2, superseded
    l.noteSubmitted( 3, 30, 0, 0, true, 28, t );  // a newer rebase to 28 before 30
    l.notePainted( 3, 1.1, t );
    ASSERT_EQ(2LL, (long long)t.advancedFrames());
    ASSERT_EQ(1ull, (unsigned long long)t.wraps());
}

// Stale 100 plus a 60-frame grant on cut 1..50 with Loop: folded to 2, one 49-frame lap from there, landing on 13. The paint
// credits 13 + 49 - 2 = 60, the applied frames, not 13 + 49 - 10 = 52 from the last paint.
TEST(PlaybackSourceAdvanceTracker, R1ALapAfterACorrectionIsCreditedFromTheCorrectedStart)
{
    CorrectionPaint p;
    p.present( 10 );
    const playback_frame_range::DropFrameTickResult t = playback_frame_range::advanceDropFrameTick( 100.0, 60.0, 1, 50, true );
    ASSERT_EQ(1, t.wrapLaps);
    ASSERT_TRUE(t.appliedFrames == 60.0);
    const int frame = p.tick( 100.0, 60.0, 1, 50, true );
    ASSERT_EQ(13, frame);
    p.present( frame );
    ASSERT_EQ(60LL, (long long)p.tracker.advancedFrames());      // 4279b9ee: 52
    ASSERT_EQ(1ull, (unsigned long long)p.tracker.wraps());
    ASSERT_EQ(0, p.tracker.maxJump());
}

// Fable r9 H1 / N3: Loop off, cut 1..50, frame 10 painted, the stale 100 clamps to 49: 0 credited (4279b9ee: 39).
TEST(PlaybackSourceAdvanceTracker, R1ALoopOffClampIsARebaseNotTravel)
{
    CorrectionPaint p;
    p.present( 10 );
    const int frame = p.tick( 100.0, 0.0, 1, 50, false );
    ASSERT_EQ(49, frame);
    p.present( frame );
    ASSERT_EQ(0LL, (long long)p.tracker.advancedFrames());       // 4279b9ee: 39
    ASSERT_EQ(0, p.tracker.maxJump());
}

// Control: without a correction, 10 then 22 is still a 12-frame forward jump, and a rebase before any presentation does nothing.
TEST(PlaybackSourceAdvanceTracker, R1WithoutACorrectionAForwardStepIsStillAJump)
{
    CorrectionPaint p;
    p.present( 10 );
    p.present( 22 );
    ASSERT_EQ(12LL, (long long)p.tracker.advancedFrames());
    ASSERT_EQ(12, p.tracker.maxJump());
    ASSERT_EQ(0ull, (unsigned long long)p.tracker.rebases());
    PlaybackSourceAdvanceTracker fresh;
    fresh.noteRebase( 40 );
    fresh.notePresented( 1.0, 40, 0, 0 );
    ASSERT_EQ(0ull, (unsigned long long)fresh.rebases());
    ASSERT_EQ(40, fresh.firstFrame());
}

// Dot G11 / Grok G14: Per-clip AutoSessionSmoke accounting must measure consumed() delta on a real
// SourceFrameAdvanceCounter (not raw cumulative consumed(), which is >=1 on arm and carries prior clips' totals).
TEST(PlaybackSourceAdvanceTracker, AutoSessionSmokeRequiresConsumedSourceFramesPerPlayedClip)
{
    // (a) Adversarial case: first clip on a freshly armed counter gets 0 engine ticks (consumed() == 1, delta == 0).
    {
        playback_frame_range::SourceFrameAdvanceCounter counter;
        counter.begin( 0 );
        const int64_t startConsumed = counter.consumed();
        ASSERT_EQ( 1LL, (long long)startConsumed ); // raw consumed() alone would falsely pass!
        const int64_t delta = autoSessionSmokeClipDeltaFrames( startConsumed, counter.consumed() );
        ASSERT_EQ( 0LL, (long long)delta );
        const AutoSessionSmokeClipSourceCheck stalledFirst[1] = { { true, delta } };
        const int zeros = countAutoSessionSmokeZeroSourceFrameClips( stalledFirst, 1 );
        ASSERT_EQ( 1, zeros );
        ASSERT_NE( 0, autoSessionSmokeSummaryExitCode( zeros ) );

        // Also if Play started before counter armed (startConsumed == 0), arming without ticks still yields delta == 0.
        ASSERT_EQ( 0LL, (long long)autoSessionSmokeClipDeltaFrames( 0, 1 ) );
    }

    // (b) Progressing clip 1 followed by clip 2 that starts Play (re-arm ignored) with 0 engine ticks.
    {
        playback_frame_range::SourceFrameAdvanceCounter counter;
        counter.begin( 0 );
        const int64_t clip1Start = counter.consumed();
        counter.noteEngineTick( 0.0, 1.0, false );
        counter.noteEngineTick( 1.0, 5.0, false );
        const int64_t clip1Delta = autoSessionSmokeClipDeltaFrames( clip1Start, counter.consumed() );
        ASSERT_EQ( 5LL, (long long)clip1Delta );

        // Clip 2 starts Play: begin() is ignored because counter is cumulative, and no engine ticks occur.
        counter.begin( 0 );
        const int64_t clip2Start = counter.consumed();
        ASSERT_EQ( 6LL, (long long)clip2Start ); // cumulative consumed() still >= 6!
        const int64_t clip2Delta = autoSessionSmokeClipDeltaFrames( clip2Start, counter.consumed() );
        ASSERT_EQ( 0LL, (long long)clip2Delta );

        const AutoSessionSmokeClipSourceCheck clips[2] = {
            { true, clip1Delta },
            { true, clip2Delta },
        };
        const int zeros = countAutoSessionSmokeZeroSourceFrameClips( clips, 2 );
        ASSERT_EQ( 1, zeros );
        ASSERT_NE( 0, autoSessionSmokeSummaryExitCode( zeros ) );

        // Now clip 2 advances on the real counter (after external seek/rebase on new clip's position 10 -> 13):
        counter.noteEngineTick( 10.0, 13.0, false );
        const int64_t clip2AdvancedDelta = autoSessionSmokeClipDeltaFrames( clip2Start, counter.consumed() );
        ASSERT_EQ( 3LL, (long long)clip2AdvancedDelta );
        const AutoSessionSmokeClipSourceCheck passingClips[2] = {
            { true, clip1Delta },
            { true, clip2AdvancedDelta },
        };
        ASSERT_EQ( 0, countAutoSessionSmokeZeroSourceFrameClips( passingClips, 2 ) );
        ASSERT_EQ( 0, autoSessionSmokeSummaryExitCode( 0 ) );
    }

    // Unplayed clip rows are ignored.
    ASSERT_TRUE( autoSessionSmokeClipConsumedSourceFrames( { false, 0 } ) );
}
