/*!
 * \file PlaybackSlipHistogram.h
 * \brief Pure per-present slip accounting for the playback smoke, extracted so it can be unit-tested
 *        with an injected clock and no GUI (pattern: PlaybackNativePaceGuard.h).
 *
 * PLAYBACK-BACHELOR-PRESENT-JITTER-1: presented_fps_after_first_present says HOW MANY frames a leg
 * lost, never WHICH or WHY. This header counts each lost frame at the present that skipped it and
 * gives it one cause, so the lever is chosen from evidence:
 *
 *   slip(present k) = displayFrame(k) - displayFrame(k-1) - 1, forward steps only. A backward step
 *   (a loop wrap) is counted on its own, never as a slip; a repeat of the same frame is not a slip.
 *   The first present is never a slip: the frames the timeline passed before it, and the jump its own
 *   early advance made (repaying the wait for the first frame), are startup_catchup_frames.
 *
 *   Each slip gets one class, first match wins:
 *     CAPTURE        a contact-sheet grab (GUI-thread framebuffer readback) ran in the interval;
 *     GAP            the interval is >= 250 ms;
 *     GUI_LATE       the presented frame was ready before the skipped frame's deadline, but presenting
 *                    it took more than one period (ready-to-present latency or draw total);
 *     UPSTREAM_LATE  the presented frame was ready after the skipped frame's deadline; sub-tagged with
 *                    the stage that ran over 2x its session median (DECODE, RECON, RENDER, QUEUE), or
 *                    NONE;
 *     CLOCK          the timeline advanced two or more frames within an interval <= 1.25 periods;
 *     OTHER          none of the above (reported so the class counts always add up).
 *   The deadline of frame N is the wall time at which the timeline first moved past N (recorded by
 *   noteTimelineMove, one store per engine advance). The "skipped frame" of a slip is the first frame
 *   it skipped, displayFrame(k-1) + 1.
 *
 * Slips are counted in FRAMES (a 3-frame jump is 3 slips), so slips_per_1000 compares directly with
 * the owner bar: 23.9 fps at 23.976 native allows 3.2 lost frames per 1000 timeline frames.
 *
 * The same object reconciles the timeline: every engine advance reports its path (drop-frame tick,
 * whole-frame tick, loop wrap) and the pace-guard grant; any slider move while playing that no engine
 * path made is OTHER, and whatever the paths do not explain at the end is folded into OTHER too, so the
 * per-path sum always equals the session's timeline delta.
 */

#ifndef PLAYBACKSLIPHISTOGRAM_H
#define PLAYBACKSLIPHISTOGRAM_H

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdlib>
#include <limits>
#include <string>
#include <utility>
#include <vector>

#include "PlaybackNativePaceGuard.h"
#include "PlaybackStrideSampler.h"
#include "PlaybackTexturePresentSplit.h"

namespace playback_slip
{

inline constexpr int kSlipBucketCount = 6;        // {0, 1, 2, 3, 4-7, 8+}
inline constexpr int kIntervalBucketCount = 6;    // {<=45, 45-62.5, 62.5-83.4, 83.4-125, 125-250, >250} ms
inline constexpr int kMaxSlipLines = 64;          // per-slip detail lines kept per session

// PLAYBACK-STALE-POSITION-FOLD-CONTRACT-1 r2 (adversary pass 3 A3 on c4fa34c3): a frame count summed in 64 bits, brought back into
// int symmetrically ([-INT_MAX, INT_MAX], so std::abs of it never overflows).
inline int clampFrames( long long frames )
{
    const long long limit = std::numeric_limits<int>::max();
    return static_cast<int>( std::max( -limit, std::min( limit, frames ) ) );
}
inline constexpr double kGapIntervalMs = 250.0;
inline constexpr double kClockMaxIntervalPeriods = 1.25;
inline constexpr double kStageOverMedianFactor = 2.0;
inline constexpr int kDeadlineRingSize = 1024;    // frames whose deadline is remembered
inline constexpr int kMaxStageSamples = 100000;   // per-present stage values kept for the medians

/*! Slip size histogram bucket: 0, 1, 2, 3, 4-7, 8+. */
inline int slipSizeBucket( int slip )
{
    if( slip <= 0 ) return 0;
    if( slip <= 3 ) return slip;
    if( slip <= 7 ) return 4;
    return 5;
}

/*! Present interval histogram bucket; each bucket includes its upper edge (45 ms is bucket 0). */
inline int presentIntervalBucket( double intervalMs )
{
    if( intervalMs <= 45.0 ) return 0;
    if( intervalMs <= 62.5 ) return 1;
    if( intervalMs <= 83.4 ) return 2;
    if( intervalMs <= 125.0 ) return 3;
    if( intervalMs <= 250.0 ) return 4;
    return 5;
}

enum class AdvancePath { DropTick = 0, WholeFrame, LoopWrap, Other, Count };
enum class SlipClass { Capture = 0, Gap, GuiLate, UpstreamLate, Clock, Other, None, Count };
enum class UpstreamStage { Decode = 0, Recon, Render, Queue, None, Count };

inline const char *slipClassName( SlipClass c )
{
    switch( c )
    {
    case SlipClass::Capture: return "capture";
    case SlipClass::Gap: return "gap";
    case SlipClass::GuiLate: return "gui_late";
    case SlipClass::UpstreamLate: return "upstream_late";
    case SlipClass::Clock: return "clock";
    case SlipClass::Other: return "other";
    default: return "none";
    }
}

inline const char *upstreamStageName( UpstreamStage s )
{
    switch( s )
    {
    case UpstreamStage::Decode: return "decode";
    case UpstreamStage::Recon: return "recon";
    case UpstreamStage::Render: return "render";
    case UpstreamStage::Queue: return "queue";
    default: return "none";
    }
}

/*! PLAYBACK-GL-PRESENT-SETUP-STALL-1: the parts of one GUI-thread texture-present setup block
 *  (GpuPresentSetupTiming), plus UNTIMED = setup total minus the timed parts. */
inline constexpr double kPresentSetupStallMs = 50.0;   // present_setup_over_50ms counts setup > this (strict)
enum class SetupPart { Program = 0, Lut, BlurDrain, BlurUpload, BlurCheck, Realloc, Sampling, Untimed, Count };

inline const char *setupPartName( SetupPart p )
{
    switch( p )
    {
    case SetupPart::Program: return "program";
    case SetupPart::Lut: return "lut";
    case SetupPart::BlurDrain: return "blur_drain";
    case SetupPart::BlurUpload: return "blur_upload";
    case SetupPart::BlurCheck: return "blur_check";
    case SetupPart::Realloc: return "realloc";
    case SetupPart::Sampling: return "sampling";
    case SetupPart::Untimed: return "untimed";
    default: return "none";
    }
}

/*! PLAYBACK-PRESENT-TAIL-TIMING-1: the prev-window fields of GpuPresentTailTiming -- the window from the previous
 *  present's path-3 swap return to this present's setup start. */
struct PresentTailSample
{
    bool prevKnown = false;
    double prevPostPaintMs = 0.0;
    double prevPostSwapMs = 0.0;
    double swapReturnToSetupMs = 0.0;
    int qtPaintSwaps = 0;
    double qtPaintSwapMaxMs = 0.0;
    int grabSwaps = 0;
    bool guiIdleKnown = false;
    double guiIdleMs = 0.0;
    int guiIdleWaits = 0;        // r3 (B1): dispatcher block/wake pairs closed inside the window
    double runnerSleepMs = 0.0;  // r3 (B1): the smoke runner's own sleep inside the window
    int runnerSleeps = 0;
};

/*! One texture-present setup block. partsMs is indexed by SetupPart up to (not including) Untimed. */
struct PresentSetupSample
{
    double totalMs = 0.0;
    std::array<double, static_cast<int>( SetupPart::Untimed )> partsMs {};
    bool lutRebuilt = false;
    const char *lutMiss = "none";   // the group the rebuild names (static string)
    PresentTailSample tail;         // PLAYBACK-PRESENT-TAIL-TIMING-1
    bool tailKnown = false;         // a GpuDisplayWindow recon present reported its tail
    bool fullscreen = false;
    int displayFrame = -1;          // PLAYBACK-WINDOWED-S2-BLUR-UPLOAD-STALL-1: this present's frame; -1 = unknown
    bool textureAllocated = false;  // r5 (r4 pass 10 A1): GpuPresentSetupTiming::texture_allocated (never startup)
};

/*! PLAYBACK-WINDOWED-S2-BLUR-UPLOAD-STALL-1: setup samples 1..kPresentSetupStartupSamples after the excluded first one
 *  are STARTUP (play-start cost); later ones are STEADY. Evidence: in receipts 7291db15 and 08c74a5e (Bachelor CUDA
 *  windowed s2) the AMaZE clock was still ramping through f1/f2 (f0 90.8 ms, f1 73.5 ms at about 209 MHz). In
 *  08c74a5e the only interval over 100 ms (104.126 ms) sat on its max_interval_frame=1. In 7291db15 the only setup
 *  over 50 ms (50.403 ms blur_upload) has no recorded frame, so its setup frame unknown is the honest reading: build
 *  858a33ee predates present_setup_max_frame, and that receipt's max_interval_frame=1 belongs to its longest
 *  presentation interval (89.558 ms), not to the setup (r11, sol r10 B2). A sample is startup only when its display frame was MEASURED (displayFrame >= 0): an unknown frame is always
 *  steady, so a missing frame can never hide a stall. The window counts MEASURED setups (presentSetupMeasured) over
 *  the whole session: the first measured one is the allocation (the one the legacy counters exclude when it comes
 *  first), the next kPresentSetupStartupSamples are startup. A present refused before its setup reports all-zero
 *  setup keys and ran no setup: it takes no slot and is neither startup nor steady (r1 adversary passes 1-2).
 *  r5 (r4 adversary pass 10 A1): a setup whose presenter allocated a fresh display or recon-source texture
 *  (textureAllocated, GpuPresentSetupTiming::texture_allocated) is never startup: it keeps its ordinal and is steady. */
inline constexpr int kPresentSetupStartupSamples = 4;

/*! The resolution and range of a timed part in nanoseconds (see presentSetupEffectiveMs below). */
inline constexpr long long kPresentSetupPartNsCap = 1000000000000000LL;   // 1e15 ns (11.6 days): no part or sum overflows

/*! A finite ms value in whole nanoseconds, signed: rounded to the nearest ns and clamped to +-kPresentSetupPartNsCap. */
inline long long presentSetupSignedNs( double ms )
{
    const double ns = ms * 1000000.0;
    const double cap = static_cast<double>( kPresentSetupPartNsCap );
    if( ns >= cap ) return kPresentSetupPartNsCap;
    if( ns <= -cap ) return -kPresentSetupPartNsCap;
    return std::llround( ns );
}

/*! One timed part in whole nanoseconds: a finite part above zero rounded to the nearest ns and capped at
 *  kPresentSetupPartNsCap; a zero, negative or non-finite part timed nothing (0). */
inline long long presentSetupPartNs( double partMs )
{
    if( !std::isfinite( partMs ) || !( partMs > 0.0 ) ) return 0;
    const double partNs = partMs * 1000000.0;
    return partNs >= static_cast<double>( kPresentSetupPartNsCap ) ? kPresentSetupPartNsCap : std::llround( partNs );
}

/*! r5 iteration 1 (r5 adversary pass 11 A5): the total was published: a finite total that is at least 1 ns at the
 *  clock's resolution (one under half a ns rounds to 0 and was never published), or +inf. */
inline bool presentSetupTotalPublished( double totalMs )
{
    return std::isfinite( totalMs ) ? presentSetupSignedNs( totalMs ) > 0 : totalMs > 0.0;
}

/*! A setup block ran when its total or any timed part is above zero. A present the viewport or window refused before
 *  its setup leaves GpuPresentSetupTiming default (every part 0) and its texture timing's setup_ms 0; a setup that
 *  ran but whose total a failed combine zeroed (r1 adversary pass 2 A3) still has its timed parts. The setup clock is
 *  QElapsedTimer::nsecsElapsed (QPC-backed, ns resolution), so a setup that ran never reads exactly 0 everywhere.
 *  r5 iteration 1 (pass 11 A5): "above zero" is at the clock's resolution: a value under half a ns timed nothing. */
inline bool presentSetupMeasured( const PresentSetupSample &s )
{
    if( presentSetupTotalPublished( s.totalMs ) ) return true;
    // r2 iteration 2 (r1 adversary pass 5 A5): a non-finite part timed nothing, so it never proves a block ran
    for( const double partMs : s.partsMs )
        if( presentSetupPartNs( partMs ) > 0 ) return true;
    return false;
}

/*! r4 (r3 adversary pass 7 A2): the block got past its texture (re)allocation span (notePresentSetup's ordinal-1 gate
 *  only; r4 iteration 2: an unreported block never takes ordinal 1, see noteUnreportedSetupBlock). Every presenter route (the viewport's
 *  raw and AMaZE routes, the window's route) computes setupMs (published as setup_ms) and times the sampling part only
 *  AFTER that span, so a block refused before it (a shader, LUT or LUT-readiness failure) has neither. r4 iteration 1
 *  (pass 8 A1): the realloc part is NOT that proof: updateProcessingTexturesIfNeeded adds the blur allocation to it
 *  before the LUT-readiness refusal. A failed handoff after the allocation keeps its sampling part. r5 iteration 1
 *  (r5 adversary pass 11 A2): a confirmed fresh allocation (textureAllocated: the presenter created a texture with
 *  storage) is itself that proof, even when its sampling part reads 0 and its total was never published. Every value
 *  is read at the clock's ns resolution (pass 11 A5). r7 (CoS G8, r5 pass 12 A1): "the total was published" is the one
 *  reader presentSetupMeasured uses too (presentSetupTotalPublished), so a published +inf total reaches the allocation
 *  exactly as it is measured. */
inline bool presentSetupReachedAllocation( const PresentSetupSample &s )
{
    if( s.textureAllocated ) return true;
    if( presentSetupTotalPublished( s.totalMs ) ) return true;
    return presentSetupPartNs( s.partsMs[static_cast<size_t>( SetupPart::Sampling )] ) > 0;
}

/*! PLAYBACK-PRESENT-TAIL-TIMING-1: what the window before a setup block held. Pre-registered, first match wins
 *  (presentSetupBucket); None only when a session has no setup block after the first. r3 (B1): IdleUnmeasured is a
 *  window over kGuiBusyBucketMs in which the GUI thread showed no yield at all (no dispatcher wait, no smoke-runner
 *  sleep): its idle is a structural zero, not a measurement, so it names no fix row. */
inline constexpr double kGuiBusyBucketMs = 20.0;   // GUI_BUSY needs busy > this (strict)
enum class SetupBucket { SetupAfterSwap = 0, GuiBusy, SwapPath1, SwapPath2, Unknown, None, IdleUnmeasured };

inline const char *setupBucketName( SetupBucket b )
{
    switch( b )
    {
    case SetupBucket::SetupAfterSwap: return "setup_after_swap";
    case SetupBucket::GuiBusy: return "gui_busy";
    case SetupBucket::SwapPath1: return "swap_path1";
    case SetupBucket::SwapPath2: return "swap_path2";
    case SetupBucket::Unknown: return "unknown";
    case SetupBucket::IdleUnmeasured: return "idle_unmeasured";
    default: return "none";
    }
}

/*! The window's busy ms (window minus event-loop idle minus smoke-runner sleep), or -1 when the window or its idle
 *  probe is not known, or when the window showed no yield (no dispatcher wait and no runner sleep): a smoke runner's
 *  non-blocking processEvents never blocks, so a zero idle there is structural, not measured (r3 B1). */
inline double presentSetupGuiBusyMs( const PresentSetupSample &s )
{
    if( !s.tailKnown || !s.tail.prevKnown || !s.tail.guiIdleKnown ) return -1.0;
    if( s.tail.guiIdleWaits <= 0 && s.tail.runnerSleeps <= 0 ) return -1.0;
    const double busy = s.tail.swapReturnToSetupMs - s.tail.guiIdleMs - s.tail.runnerSleepMs;
    return busy > 0.0 ? busy : 0.0;   // the runner sleep is timed on its own clock: never below zero
}

inline SetupBucket presentSetupBucket( const PresentSetupSample &s )
{
    if( !s.tailKnown || !s.tail.prevKnown || !s.tail.guiIdleKnown ) return SetupBucket::Unknown;
    if( s.tail.grabSwaps >= 1 ) return SetupBucket::SwapPath2;
    if( s.tail.qtPaintSwaps >= 1 ) return SetupBucket::SwapPath1;
    const double busy = presentSetupGuiBusyMs( s );
    // No yield seen: a window too short to hold GUI_BUSY's busy is still setup_after_swap; a longer one names nothing.
    if( busy < 0.0 )
        return s.tail.swapReturnToSetupMs > kGuiBusyBucketMs ? SetupBucket::IdleUnmeasured : SetupBucket::SetupAfterSwap;
    if( busy > kGuiBusyBucketMs && 2.0 * busy >= s.tail.swapReturnToSetupMs ) return SetupBucket::GuiBusy;
    return SetupBucket::SetupAfterSwap;
}

/*! The part that took the most of \a s: the largest timed part, or UNTIMED when what no part timed is larger.
 *  Ties go to the earlier part. A non-finite part timed nothing: it is skipped, so a NaN part never wins by blocking
 *  every compare (r2, r1 adversary pass 3 A5). r4 (r3 adversary pass 7 A1): the parts and the remainder are compared
 *  in whole nanoseconds, the presenters' clock resolution, so two parts that each cover exactly 30000000 ns tie (and
 *  the earlier one wins) even when their ms differences read 30 and 30.000000000000004 in doubles. */
inline SetupPart presentSetupMaxPart( const PresentSetupSample &s )
{
    long long timedNs = 0;   // at most 7 parts of at most the cap each: never overflows
    long long bestNs = 0;
    int best = -1;
    for( int i = 0; i < static_cast<int>( SetupPart::Untimed ); ++i )
    {
        const double partMs = s.partsMs[static_cast<size_t>( i )];
        if( !std::isfinite( partMs ) ) continue;
        const long long partNs = presentSetupSignedNs( partMs );
        timedNs += partNs;
        if( best < 0 || partNs > bestNs )
        {
            best = i;
            bestNs = partNs;
        }
    }
    if( best < 0 ) return SetupPart::Untimed;   // no part timed anything (r2 pass 4 A4: the base's answer for all -inf)
    // a NaN or -inf total leaves no larger remainder; a +inf total does (both as the earlier floating rule read them)
    if( std::isnan( s.totalMs ) ) return static_cast<SetupPart>( best );
    if( std::isinf( s.totalMs ) ) return std::signbit( s.totalMs ) ? static_cast<SetupPart>( best ) : SetupPart::Untimed;
    if( presentSetupSignedNs( s.totalMs ) - timedNs > bestNs ) return SetupPart::Untimed;
    return static_cast<SetupPart>( best );
}

/*! The setup's measured duration. A non-finite total is read exactly as it is; a published one (above zero) is read at
 *  whole-ns resolution (r4 iteration 1, pass 8 A3: see the body). A total
 *  of zero or below was never published: a failed texture handoff returns before it exports setup_ms while keeping the
 *  parts it timed, so the block is then the sum of its finite timed parts, a lower bound (r2, r1 adversary pass 4
 *  A2/A3). Only the unpublished total is replaced, so a published 50.0 never becomes 50.000000000000007 through a
 *  floating sum of its parts (pass 5 A3). r3 (r2 adversary pass 6 A1): the parts are summed as integer nanoseconds,
 *  the resolution of the presenters' clock (each part is a difference of nsecsElapsed() / 1e6 stamps), so parts that
 *  cover exactly 50000000 ns read exactly 50.0 and never cross the strict 50 ms bar through a floating sum (Program
 *  0.0016 + Lut 49.998400000000004 is 50.00000000000001 in doubles). */
inline double presentSetupEffectiveMs( const PresentSetupSample &s )
{
    if( !std::isfinite( s.totalMs ) ) return s.totalMs;
    // r4 iteration 1 (r4 adversary pass 8 A3): a published total is itself a difference of nsecsElapsed() / 1e6 stamps,
    // so an exact 50000000 ns span can read 50.000000000000114. It is read at the clock's resolution: rounded to whole
    // ns (exact totals such as 50.0 or 50.403 read back unchanged); a total at or past the cap is read as it is. A total
    // that rounds to 0 ns (zero or below: never published) is replaced as before.
    const long long publishedNs = presentSetupSignedNs( s.totalMs );
    if( publishedNs > 0 )
        return publishedNs >= kPresentSetupPartNsCap ? s.totalMs : static_cast<double>( publishedNs ) / 1000000.0;
    long long timedNs = 0;   // saturating: every addend is at most the cap, so the sum never exceeds twice it
    for( const double partMs : s.partsMs )
        timedNs = std::min( kPresentSetupPartNsCap, timedNs + presentSetupPartNs( partMs ) );
    const double timed = static_cast<double>( timedNs ) / 1000000.0;   // exact ns -> the correctly rounded ms
    // r5 iteration 1 (r5 adversary pass 11 A5): a positive total under half a ns reads 0 ns, never its fractional value
    if( s.totalMs > 0.0 ) return timed;
    return timed > s.totalMs ? timed : s.totalMs;
}

/*! One presented frame, as notePlaybackSmokePresentedFrame sees it. Times are wall ms on the same
 *  clock as noteTimelineMove (mlv_stage_timing_now() x 1000 in the app; injected in the tests). */
struct PresentSample
{
    int displayFrame = 0;
    double presentMs = 0.0;
    bool readyKnown = false;        // the render thread's ready signal was stamped
    double readyMs = 0.0;           // when the render thread signalled the frame ready (readyKnown)
    double decodeMs = 0.0;          // raw_uint16_ms
    double reconMs = 0.0;           // llrawproc_total_ms
    double renderMs = 0.0;          // render_thread_work_ms
    double queueMs = 0.0;           // render_thread_queue_wait_ms
    double drawMs = 0.0;            // draw total
    double uiLatencyMs = 0.0;       // present UI-signal latency
    int timelinePosition = 0;       // the slider after this present's own early advance
    bool lookaheadCovered = false;  // the presented frame was already requested by the lookahead
    // HFR-NATIVE-M16-1457-GUI-TEXTURE-PRESENT-OFFLOAD-1 K1: this present's texture-present parts (textureKnown: a
    // texture presenter ran for it)
    bool textureKnown = false;
    playback_texture_split::Sample texture;
    // PLAYBACK-STALE-POSITION-FOLD-CONTRACT-1 r2 (r1 adversary pass 2 A1): the engine POSITION CORRECTIONS this frame's request
    // crossed (the first present included: MainWindow's consumed-count step), and, from the second present on, the paint hand-off's
    // rebase (paintCreditHandOff): the presentation that lands a correction rebases the display endpoint to rebaseFrame, as
    // PlaybackSourceAdvanceTracker::noteRebase does. rebaseLapped: the engine lapped after that correction (a wrap, as in the base).
    int correctionsLanded = 0;
    bool rebase = false;
    int rebaseFrame = 0;
    bool rebaseLapped = false;
};

struct SlipRecord
{
    int frame = 0;                  // the display frame of the present that skipped
    int size = 0;
    double intervalMs = 0.0;
    SlipClass cls = SlipClass::Other;
    UpstreamStage sub = UpstreamStage::None;
    double decodeMs = 0.0;
    double reconMs = 0.0;
    double renderMs = 0.0;
    double queueMs = 0.0;
    double drawMs = 0.0;
    double uiLatencyMs = 0.0;
    double grabMs = 0.0;
    bool lookaheadCovered = false;
    double paceCreditFrames = 0.0;
    // classification inputs
    bool grabRan = false;
    bool readyKnown = false;
    double readyMs = 0.0;
    bool deadlineKnown = false;     // the timeline was seen moving past the skipped frame
    double deadlineMs = 0.0;
    bool afterGap = false;          // the PREVIOUS present interval was >= kGapIntervalMs (a stall's aftermath)
    double presentMs = 0.0;
    int timelineAdvancedInInterval = 0;
    bool textureKnown = false;      // K1: the slip's present carries its texture-present parts
    playback_texture_split::Sample texture;
};

struct Summary
{
    int presents = 0;
    int slipEvents = 0;
    long long slipsTotal = 0;
    double slipsPer1000 = 0.0;
    double nonCapturePer1000 = 0.0;
    double nonCaptureNonGapPer1000 = 0.0;
    int maxSlip = 0;
    double maxIntervalMs = 0.0;
    int maxIntervalFrame = -1;
    SlipClass maxIntervalClass = SlipClass::None;
    int startupCatchupFrames = 0;
    int startupCatchupAfterFirstFrames = 0;  // the part repaid by skips after the first present (delayed catch-up)
    int startupWaitCreditFrames = 0;         // the wall time since Play the first present had not yet repaid, in frames
    int timelineDeltaAtFirstPresent = 0;
    int timelineFramesAfterFirst = 0;
    double timelineAfterFirstFps = 0.0;      // paced: the delayed startup catch-up is not counted
    double timelineAfterFirstRawFps = 0.0;   // every timeline frame after the first present (pace_summary before this card)
    double presentedAfterFirstFps = 0.0;
    double nativeEquivPresentedFps = 0.0;
    std::array<long long, kSlipBucketCount> histSlip {};
    std::array<long long, kIntervalBucketCount> histInterval {};
    std::array<long long, static_cast<int>( SlipClass::Count )> classFrames {};
    std::array<long long, static_cast<int>( UpstreamStage::Count )> upstreamStageFrames {};
    std::array<long long, static_cast<int>( AdvancePath::Count )> advanceByPath {};
    double paceGuardGrantedFrames = 0.0;
    double paceGuardGrantedAfterFirstFrames = 0.0;
    double paceGuardMaxLeadFrames = 0.0;   // > 0: the guard granted more than kMaxCarry + elapsed x pace over some span
    double paceGuardMaxLeadMs = 0.0;       // when (ms after the session's first grant) that lead peaked
    int paceGuardRearms = 0;               // grants that found the guard unarmed (the first one included)
    double paceGuardMaxGrantFrames = 0.0;  // the largest single grant
    int paceGuardBursts = 0;               // grants of more than 2 frames (credit banked while no grant ran)
    double paceGuardBurstFrames = 0.0;     // what those grants gave beyond one frame each
    double paceGuardFpsMin = 0.0;
    double paceGuardFpsMax = 0.0;
    int wraps = 0;
    int repeats = 0;
    int grabs = 0;
    double grabMsTotal = 0.0;
    int lookaheadUncoveredSlipEvents = 0;
    // A stall's own present usually shows the next frame in order (a lookahead frame rendered before it), so the
    // frames the stall cost are skipped one present LATER, in a short interval. Not a class (the classes are
    // pre-registered); the slips whose previous interval was a GAP, counted beside them.
    long long slipsAfterGap = 0;
    int slipEventsAfterGap = 0;
    std::vector<SlipRecord> slipLines;   // the first kMaxSlipLines slips, classified
    // PLAYBACK-GL-PRESENT-SETUP-STALL-1: the texture-present setup blocks. The session's first one (its one-time
    // allocation) is reported apart and excluded from every other count.
    bool presentSetupFirstKnown = false;
    double presentSetupFirstMs = 0.0;
    int presentSetupSamplesAfterFirst = 0;
    int presentSetupOver50 = 0;                        // setup total > kPresentSetupStallMs
    double presentSetupMaxMs = 0.0;
    SetupPart presentSetupMaxPart = SetupPart::Count;  // of the max-setup present; Count = none
    // PLAYBACK-PRESENT-TAIL-TIMING-1: the max-setup present's own tail window, display and bucket.
    PresentTailSample presentSetupMaxTail;
    double presentSetupMaxGuiBusyMs = -1.0;            // -1 when not known
    bool presentSetupMaxFullscreen = false;
    SetupBucket presentSetupMaxBucket = SetupBucket::None;
    // PLAYBACK-WINDOWED-S2-BLUR-UPLOAD-STALL-1: where the setups over 50 ms fell. Invariant:
    // presentSetupOver50 == presentSetupOver50Startup + presentSetupOver50Steady.
    int presentSetupMaxFrame = -1;                           // the max-setup present's display frame; -1 = unknown/none
    int presentSetupOver50Startup = 0;                       // over 50 ms on a startup sample (measured frame)
    int presentSetupOver50Steady = 0;                        // over 50 ms on a steady sample (incl. unknown frame)
    double presentSetupMaxSteadyMs = 0.0;                    // the largest steady setup; 0 when none
    SetupPart presentSetupMaxSteadyPart = SetupPart::Count;  // of that present; Count = none
    int presentSetupMaxSteadyFrame = -1;                     // of that present; -1 = none/unknown
    int lutRebuildsAfterFirst = 0;
    std::vector<std::pair<std::string, long long>> lutMissFields;   // group -> rebuilds, in first-seen order
    // HFR-NATIVE-M16-1457-GUI-TEXTURE-PRESENT-OFFLOAD-1 K1: the texture-present parts of the slip presents, per path
    // (gui_late ones, and every class), over ALL slips (not only the kept slipLines).
    std::array<playback_texture_split::PartSums, static_cast<int>( playback_texture_split::Path::Count )>
        textureGuiLateSlips {};
    std::array<playback_texture_split::PartSums, static_cast<int>( playback_texture_split::Path::Count )>
        textureAllSlips {};
    // r2 (r1 adversary pass 3 A2): a MEASURED setup after the first supplied the max (a phantom never does)
    bool presentSetupMaxKnown = false;
};

/*! present_setup_max_display: the max-setup present's display, or "none" when no measured setup after the first
 *  supplied the max (no setup after the first, or only phantoms after it; r2, r1 adversary pass 3 A2). */
inline const char *presentSetupMaxDisplayName( const Summary &s )
{
    if( s.presentSetupSamplesAfterFirst == 0 || !s.presentSetupMaxKnown ) return "none";
    return s.presentSetupMaxFullscreen ? "fullscreen" : "windowed";
}

class SlipHistogram
{
public:
    /*! New session: \a startPosition is the slider at Play, \a paceFps the pace (period = 1000 / pace). */
    void reset( int startPosition, double paceFps )
    {
        *this = SlipHistogram();
        m_startPosition = startPosition;
        m_timelinePosition = startPosition;
        m_paceKnown = paceFps > 0.0;
        m_paceFps = m_paceKnown ? paceFps : 0.0;
        m_periodMs = m_paceKnown ? 1000.0 / m_paceFps : 0.0;
        for( auto &d : m_deadlines ) d = Deadline();
    }

    /*! The Play's wall time. Without it no skip after the first present is taken for startup catch-up. */
    void setPlayStart( double playStartMs )
    {
        m_playStartKnown = true;
        m_playStartMs = playStartMs;
    }

    /*! The timeline (slider) moved to \a toPosition by \a path at \a nowMs; \a grantedFrames is what the pace
     *  guard granted for it (0 for OTHER) and \a creditAfter the credit it left. \a guardPaceFps is the pace the
     *  guard was handed for this grant (0: the session pace) and \a guardRearmed says the guard was not armed
     *  before it. One call per engine advance. */
    void noteTimelineMove( AdvancePath path, int toPosition, double nowMs, double grantedFrames = 0.0,
                           double creditAfter = 0.0, double guardPaceFps = 0.0, bool guardRearmed = false )
    {
        const int from = m_timelinePosition;
        const int delta = toPosition - from;
        m_advanceByPath[static_cast<int>( path )] += delta;
        if( path != AdvancePath::Other )
        {
            m_paceGuardGrantedFrames += grantedFrames;
            if( m_presents > 0 ) m_paceGuardGrantedAfterFirstFrames += grantedFrames;
            m_lastCreditFrames = creditAfter;
            noteGuardGrant( nowMs, grantedFrames, guardPaceFps > 0.0 ? guardPaceFps : m_paceFps, guardRearmed );
        }
        if( delta > 0 && path != AdvancePath::LoopWrap )
        {
            m_timelineAdvanceSincePresent += delta;
            const int first = std::max( from, toPosition - kDeadlineRingSize );
            for( int f = first; f < toPosition; ++f )
            {
                Deadline &d = m_deadlines[static_cast<size_t>( ( f % kDeadlineRingSize + kDeadlineRingSize ) % kDeadlineRingSize )];
                if( d.frame != f )
                {
                    d.frame = f;
                    d.ms = nowMs;
                }
            }
        }
        m_timelinePosition = toPosition;
    }

    /*! PLAYBACK-STALE-POSITION-FOLD-CONTRACT-1 r1: the engine CORRECTED the timeline to \a toPosition (a stale drop-frame start
     *  folded into the Loop cut or clamped onto its last frame, DropFrameTickResult::corrected). Not an advance: no path, grant,
     *  deadline or advance-since-present; the summary's residual books the move under Other, as it does a seek.
     *  r2 (r1 adversary pass 2 A1; hub ruling widening r1's contract item 5): it also keeps the signed correction sum, which every
     *  start-relative measure subtracts, and queues the move for the present that lands it (PresentSample::correctionsLanded).
     *  The sums are 64-bit (adversary pass 3 A3 on c4fa34c3: 2,148 corrections of a million frames overflowed an int). */
    void noteTimelineCorrection( int toPosition )
    {
        const long long moved = static_cast<long long>( toPosition ) - m_timelinePosition;
        m_correctedFrames += moved;
        m_correctionMoves.push_back( moved );
        // r3 iteration 1 (adversary pass 6 A2): the timeline's travel (corrections out) where this correction lands it
        m_correctionTravel.push_back( static_cast<long long>( toPosition ) - m_startPosition - m_correctedFrames );
        m_timelinePosition = toPosition;
    }

    /*! r2 iteration 2 (adversary pass 4 A2 on b30cd3a1): the measured Play's stop pinned the slider back to the presented frame
     *  \a frame. The corrections that frame's request never crossed leave the timeline with it: the timeline-side sum becomes the
     *  display side's and the unlanded moves are dropped, so the end position is paired with its own corrections (a pinned 480
     *  after an unlanded 480 -> 1000 correction is 480 frames of travel, never 480 - 520). */
    void noteTimelinePinnedToDisplay( int frame )
    {
        m_correctedFrames = m_displayCorrectedFrames;
        m_correctionMoves.resize( m_correctionMovesLanded );
        m_correctionTravel.resize( m_correctionMovesLanded );
        // r3: the first present's count of corrections loses the dropped ones too, so a later correction (it reuses their FIFO
        // index) is still known to have been made after the first present
        m_correctionMovesAtFirstPresent = std::min( m_correctionMovesAtFirstPresent, m_correctionMovesLanded );
        m_timelinePosition = frame;
    }

    /*! A contact-sheet grab of \a grabMs ran on the GUI thread; it is charged to the next present's interval. */
    void noteGrab( double grabMs )
    {
        m_pendingGrab = true;
        m_pendingGrabMs += std::max( 0.0, grabMs );
        ++m_grabs;
        m_grabMsTotal += std::max( 0.0, grabMs );
    }

    void notePresent( const PresentSample &s )
    {
        // A4 (texture-present split card): a session-uniform sample past the cap, never the session's prefix
        m_decode.add( s.decodeMs );
        m_recon.add( s.reconMs );
        m_render.add( s.renderMs );
        m_queue.add( s.queueMs );
        // PLAYBACK-STALE-POSITION-FOLD-CONTRACT-1 r2 (r1 adversary pass 2 A1): the corrections this frame's request crossed are on
        // the display now. The display-side sum moves the display endpoint into the same uncorrected frame as the timeline's.
        for( int i = 0; i < s.correctionsLanded && m_correctionMovesLanded < m_correctionMoves.size(); ++i )
            m_displayCorrectedFrames += m_correctionMoves[m_correctionMovesLanded++];
        if( m_presents == 0 )
        {
            m_presents = 1;
            m_firstPresentMs = s.presentMs;
            m_lastPresentMs = s.presentMs;
            m_lastDisplayFrame = s.displayFrame;
            m_timelineAtFirstPresent = s.timelinePosition;
            m_correctedAtFirstPresent = m_correctedFrames;
            m_correctionMovesAtFirstPresent = m_correctionMoves.size();
            m_timelineAdvanceSincePresent = 0;
            m_firstPresentJumpOpen = true;   // r1 (adversary pass 10 A2): spent by the first later present that shows a move
            // The frames passed before the first present, plus whatever its own early advance jumped past the
            // next frame (the repaid wait for the first frame): never slips. r2: a correction is neither (both endpoints are
            // measured with the corrections they carry taken out).
            const long long displayTravel =
                static_cast<long long>( s.displayFrame ) - m_displayCorrectedFrames - m_startPosition;
            m_startupCatchupFrames = std::max( 0, clampFrames( displayTravel ) );
            m_firstPresentJumpFrames = std::max( 0, clampFrames( static_cast<long long>( s.timelinePosition ) - m_startPosition
                                                                 - m_correctedFrames - displayTravel - 1 ) );
            // The drop-frame engine owes the wall time since Play: what the first present's own advance did not repay
            // (the guard banks credit while no grant runs) is repaid by a burst a few presents later.
            m_waitCreditFrames = 0;
            if( m_playStartKnown && m_paceKnown )
            {
                const int owed = static_cast<int>( owedFramesAt( s.presentMs ) );
                m_waitCreditFrames = std::max( 0, owed - std::abs( timelineTravel( s.timelinePosition ) ) );
            }
            m_pendingGrab = false;
            m_pendingGrabMs = 0.0;
            return;
        }

        ++m_presents;
        const double intervalMs = s.presentMs > m_lastPresentMs ? s.presentMs - m_lastPresentMs : 0.0;
        ++m_histInterval[static_cast<size_t>( presentIntervalBucket( intervalMs ) )];
        const bool grabRan = m_pendingGrab;
        const double grabMs = m_pendingGrabMs;
        m_pendingGrab = false;
        m_pendingGrabMs = 0.0;
        const int advanced = m_timelineAdvanceSincePresent;
        m_timelineAdvanceSincePresent = 0;
        // PLAYBACK-FPS-METER-MONOTONIC-CLOCK-1-R10-OUTER-BRANCH-RESIDUE-1 r1 (adversary pass 10 A2 on 87a6d64b): the first present's
        // jump is spent on the first LATER present that moves the display (r2: from the rebased endpoint, or laps), not on the second present. A pure
        // repeat of the first frame (a duplicate request, no rebase) shows nothing of the jump, so it keeps the window open:
        // first present 10 at timeline 45 (10 corrected to 40 before it), a repeat of 10, then 45 landing the correction booked the
        // jump's four frames as four slips (m_presents == 3 passed neither guard) where they are startup catch-up.
        const bool firstJumpWindow = m_firstPresentJumpOpen;

        // r2 (r1 adversary pass 2 A1): the presentation that lands a correction rebases the display endpoint to the correction's frame
        // (PlaybackSourceAdvanceTracker::noteRebase's rule, adversary pass 3 A1 on c4fa34c3: the frame itself, so travel 40 -> 45 is
        // 4 slips, as 10 -> 15 is): only what the engine travelled from it is slips, a landing ON it is neither a slip nor a repeat,
        // and a lap after it is a wrap.
        if( s.rebase ) m_lastDisplayFrame = s.rebaseFrame;
        // R10-OUTER-BRANCH-RESIDUE-1 r2 (adversary pass 11 A3 on 6ff14cd4): a rebase that lands ON its frame with no lap shows nothing
        // of the jump either (it is neither a slip nor a repeat), so it keeps the window open like a pure repeat. Start 10, Cut In
        // raised to 41 (corrected to 40) and granted to 45 before the first present shows 10; 40 lands the rebase ON 40; 45 then
        // skips 41..44. 6ff14cd4 closed the window on the landing (s.rebase), so the jump's four frames became four slips where
        // they are startup catch-up. The window closes on the first present that shows a move from the (rebased) endpoint or laps.
        if( ( s.rebase && s.rebaseLapped ) || s.displayFrame != m_lastDisplayFrame ) m_firstPresentJumpOpen = false;
        // r2 iteration 2 (adversary pass 4 A3 on b30cd3a1): the first present's jump was passed BEFORE the correction; a rebased
        // interval's skips are after it, so the jump is startup catch-up of its own and never covers them.
        // r3 (escalated adversary pass 5 A1 on 2a3371ff): only when the rebase's correction (the LAST one this present landed, in
        // FIFO order) was made AFTER the first present. One made before it was already taken out of the jump, which is then the
        // rebased interval's own travel (10 corrected to 40, granted to 45, first present 10, 45 lands it: the jump 41..44 IS the
        // interval), so the base rule below spends it once against the interval's skips, never as catch-up AND slips.
        // r3 iteration 1 (adversary pass 6 A2 on f8d80862): and only the part of the jump passed AFTER that correction. The jump
        // is the net positions ( displayTravel, T1 ) exclusive, T1 the first present's travel with the corrections out; the
        // correction left the timeline at net travel C, so the interval's frames in the jump are the last min( jump, T1 - C - 1 ).
        // The rest was passed before the correction (10 -> 15, corrected to 40, first present 10 at 40: all four of 11..14) and
        // is startup catch-up of its own, never cover for the interval's skips 41..44.
        if( s.rebase && firstJumpWindow && m_firstPresentJumpFrames > 0 )
        {
            long long cover = 0;
            if( m_correctionMovesLanded > 0 && m_correctionMovesLanded <= m_correctionMovesAtFirstPresent
             && m_correctionMovesLanded <= m_correctionTravel.size() )
            {
                const long long firstTravel =
                    static_cast<long long>( m_timelineAtFirstPresent ) - m_startPosition - m_correctedAtFirstPresent;
                const long long after = firstTravel - m_correctionTravel[m_correctionMovesLanded - 1] - 1;
                cover = std::max( 0LL, std::min( static_cast<long long>( m_firstPresentJumpFrames ), after ) );
            }
            m_startupCatchupFrames += m_firstPresentJumpFrames - static_cast<int>( cover );
            m_firstPresentJumpFrames = static_cast<int>( cover );
        }
        int slip = 0;
        if( ( s.rebase && s.rebaseLapped ) || s.displayFrame < m_lastDisplayFrame )
        {
            ++m_wraps;
        }
        else if( s.displayFrame == m_lastDisplayFrame )
        {
            if( !s.rebase ) ++m_repeats;
        }
        else
        {
            slip = s.displayFrame - m_lastDisplayFrame - 1;
            if( firstJumpWindow && m_firstPresentJumpFrames > 0 )
            {
                const int catchup = std::min( slip, m_firstPresentJumpFrames );
                slip -= catchup;
                m_startupCatchupFrames += catchup;
            }
            // Delayed startup catch-up: while the timeline is still behind the wall time since Play, a skip repays the
            // wait for the first frame (never more than that wait's credit in all).
            if( slip > 0 && !m_caughtUp && m_waitCreditFrames > m_catchupAfterFirstFrames )
            {
                const int catchup = std::min( slip, m_waitCreditFrames - m_catchupAfterFirstFrames );
                slip -= catchup;
                m_catchupAfterFirstFrames += catchup;
                m_startupCatchupFrames += catchup;
            }
        }
        if( !m_caughtUp && m_playStartKnown && m_paceKnown
         && std::abs( timelineTravel( s.timelinePosition ) ) + 1.0 >= owedFramesAt( s.presentMs ) )
        {
            m_caughtUp = true;
        }
        ++m_histSlip[static_cast<size_t>( slipSizeBucket( slip ) )];

        int slipIndex = -1;
        if( slip > 0 )
        {
            SlipRecord r;
            r.frame = s.displayFrame;
            r.size = slip;
            r.intervalMs = intervalMs;
            r.decodeMs = s.decodeMs;
            r.reconMs = s.reconMs;
            r.renderMs = s.renderMs;
            r.queueMs = s.queueMs;
            r.drawMs = s.drawMs;
            r.uiLatencyMs = s.uiLatencyMs;
            r.grabMs = grabMs;
            r.grabRan = grabRan;
            r.lookaheadCovered = s.lookaheadCovered;
            r.paceCreditFrames = m_lastCreditFrames;
            r.readyKnown = s.readyKnown;
            r.readyMs = s.readyMs;
            r.deadlineKnown = deadlineOf( m_lastDisplayFrame + 1, &r.deadlineMs );
            r.presentMs = s.presentMs;
            r.timelineAdvancedInInterval = advanced;
            r.afterGap = m_previousIntervalWasGap;
            r.textureKnown = s.textureKnown;
            r.texture = s.texture;
            m_slips.push_back( r );
            slipIndex = static_cast<int>( m_slips.size() ) - 1;
        }
        if( intervalMs > m_maxIntervalMs )
        {
            m_maxIntervalMs = intervalMs;
            m_maxIntervalFrame = s.displayFrame;
            m_maxIntervalSlipIndex = slipIndex;
        }
        m_lastPresentMs = s.presentMs;
        m_lastDisplayFrame = s.displayFrame;
        m_previousIntervalWasGap = intervalMs >= kGapIntervalMs;
    }

    /*! PLAYBACK-WINDOWED-S2-BLUR-UPLOAD-STALL-1 r2 iteration 1 (r1 adversary pass 4 A1): \a blocks setup blocks that RAN
     *  but that no notePresentSetup reports: a presenter attempt whose snapshot a later presenter of the same present
     *  replaced, or the setup of a present that showed nothing. They take startup-window ordinals (the window counts
     *  measured setup blocks) and touch nothing else. Saturates like notePresentSetup; a count <= 0 is a no-op.
     *  r5 iteration 1 (r5 adversary pass 11 A3): like the single-block wrapper, they never take ordinal 1 (the
     *  allocation): before the first ordinal is taken the call is a no-op. */
    void noteUnreportedSetupBlocks( int blocks )
    {
        if( m_setupMeasured == 0 ) return;
        for( int i = 0; i < blocks && m_setupMeasured <= 1 + kPresentSetupStartupSamples; ++i ) ++m_setupMeasured;
    }

    /*! r4 (r3 adversary pass 7 A2): one unreported setup block \a s, as MainWindow sees it. A phantom (presentSetupMeasured
     *  false) takes nothing. r4 iteration 2 (r4 adversary pass 9 A1): an unreported block NEVER takes ordinal 1. Ordinal 1
     *  is the session's allocation, and no part timing proves an unreported block allocated (a pre-allocation AMaZE
     *  failure, a blur realloc before a LUT refusal, or a pre-Play staged pair adopted and lost to a failed handoff all
     *  look alike), so the first REPORTED setup keeps ordinal 1 and the legacy exclusion, exactly as the base excluded it.
     *  Every block after ordinal 1 takes its ordinal as before (r2 pass 4 A1). */
    void noteUnreportedSetupBlock( const PresentSetupSample &s )
    {
        m_lastSetupSteady = false;
        if( !presentSetupMeasured( s ) || m_setupMeasured == 0 ) return;
        noteUnreportedSetupBlocks( 1 );
        m_lastSetupSteady = s.textureAllocated || m_setupMeasured > 1 + kPresentSetupStartupSamples;
    }

    /*! PLAYBACK-CUDA-BLUR-UPLOAD-STALL-CODE-1: whether the setup last given to notePresentSetup or noteUnreportedSetupBlock
     *  is a steady one, for the blur-upload split line (PlaybackBlurUploadSplit.h). */
    bool lastPresentSetupSteady() const { return m_lastSetupSteady; }

    /*! PLAYBACK-GL-PRESENT-SETUP-STALL-1: one texture-present setup block (a present that ran a presenter). The
     *  session's first is its one-time allocation: kept apart as present_setup_first_ms, counted nowhere else. */
    void notePresentSetup( const PresentSetupSample &s )
    {
        m_lastSetupSteady = false;   // the excluded first setup returns below
        // PLAYBACK-WINDOWED-S2-BLUR-UPLOAD-STALL-1: the startup window's ordinal counts MEASURED setups over the whole
        // session, the excluded first included, so a phantom (a present refused before its setup) never takes a slot,
        // even as the first (r1 adversary pass 2 A2). Ordinal 1 is the allocation; 2..1+kPresentSetupStartupSamples
        // are startup. r2 (r1 adversary pass 3 A1): ordinal 1 is never startup, even when a phantom took the legacy
        // exclusion (it is then counted steady: fail-closed). The ordinal saturates past the window (pass 3 A4), so it
        // never overflows however long the session.
        const bool measured = presentSetupMeasured( s );
        // r4 iteration 1 (r4 adversary pass 8 A2): ordinal 1 is the allocation, so while it is free a measured setup that
        // never got past the allocation (a refused present whose frame the RGB16 fallback showed) takes no ordinal. It is
        // still the legacy first when it comes first; the allocating setup then takes ordinal 1, which is never startup
        // (counted steady: fail-closed, as for a phantom first, r2 pass 3 A1).
        if( measured && ( m_setupMeasured > 0 || presentSetupReachedAllocation( s ) )
         && m_setupMeasured <= 1 + kPresentSetupStartupSamples )
            ++m_setupMeasured;
        if( !m_setupFirstKnown )
        {
            m_setupFirstKnown = true;
            m_setupFirstMs = presentSetupEffectiveMs( s );   // r2 iteration 2 (pass 5 A2): never below its timed parts
            // r4 iteration 2 (r4 adversary pass 9 A1/A2): an unreported block never takes ordinal 1, so the first REPORTED
            // setup is always the legacy exclusion, as in the base (this supersedes the r2 pass 5 A1 rule that counted it
            // after an unreported block: no part timing proves that block was the allocation).
            return;
        }
        ++m_setupSamples;   // every existing count keeps every sample, phantoms included, exactly as before
        const int frame = s.displayFrame >= 0 ? s.displayFrame : -1;   // every negative frame is the unknown sentinel
        // r2 iteration 1 (pass 4 A2): every count and max reads the setup's measured duration, never a total a failed
        // handoff zeroed below its own timed parts. For a total at or above its parts (every healthy setup) it is the total.
        const double setupMs = presentSetupEffectiveMs( s );
        // Startup only for a measured setup with a finite total on a measured frame inside the window; an unknown frame
        // or a non-finite total is never startup. A phantom is neither startup nor steady (it is never over 50 ms).
        // r5 (r4 adversary pass 10 A1): a setup whose presenter allocated a fresh texture is never startup either. An
        // allocation is not play-start cost: after an adopted staged pair (no allocation, ordinal 1) a later fresh
        // allocation inside the window is steady. It still takes its ordinal, so the ordinals after it are unchanged.
        const bool startup = measured && !s.textureAllocated && std::isfinite( setupMs ) && frame >= 0
                          && m_setupMeasured >= 2 && m_setupMeasured <= 1 + kPresentSetupStartupSamples;
        const bool steady = measured && !startup;
        m_lastSetupSteady = steady;
        if( setupMs > kPresentSetupStallMs )   // > 50 implies measured, so the two counters sum to the total
        {
            ++m_setupOver50;
            if( startup ) ++m_setupOver50Startup;
            else ++m_setupOver50Steady;
        }
        // The max-setup present is a measured one (a phantom never supplies it); a NaN max never blocks a later compare.
        // For finite measured inputs this is the exact pre-card rule (the first one taken, then strictly greater).
        if( measured
            && ( !m_setupMaxKnown || setupMs > m_setupMaxMs || ( std::isnan( m_setupMaxMs ) && !std::isnan( setupMs ) ) ) )
        {
            m_setupMaxKnown = true;
            m_setupMaxMs = setupMs;
            m_setupMaxPart = presentSetupMaxPart( s );
            m_setupMaxTail = s.tail;
            m_setupMaxGuiBusyMs = presentSetupGuiBusyMs( s );
            m_setupMaxFullscreen = s.fullscreen;
            m_setupMaxBucket = presentSetupBucket( s );
            m_setupMaxFrame = frame;
        }
        // The steady max describes a steady setup with a finite total (a non-finite one is still counted over 50 above).
        if( steady && std::isfinite( setupMs ) && ( !m_setupSteadyMaxKnown || setupMs > m_setupMaxSteadyMs ) )
        {
            m_setupSteadyMaxKnown = true;
            m_setupMaxSteadyMs = setupMs;
            m_setupMaxSteadyPart = presentSetupMaxPart( s );
            m_setupMaxSteadyFrame = frame;
        }
        if( s.lutRebuilt )
        {
            ++m_lutRebuilds;
            const std::string miss = s.lutMiss ? s.lutMiss : "none";
            bool found = false;
            for( auto &entry : m_lutMissFields )
            {
                if( entry.first == miss )
                {
                    ++entry.second;
                    found = true;
                    break;
                }
            }
            if( !found ) m_lutMissFields.emplace_back( miss, 1 );
        }
    }

    /*! Classify every slip against the session medians and total the session. \a nowMs is the session end and
     *  \a endPosition the slider then; whatever the advance paths did not explain is folded into OTHER. */
    Summary finish( double nowMs, int endPosition ) const
    {
        Summary out;
        out.presents = m_presents;
        out.startupCatchupFrames = m_startupCatchupFrames;
        // r2 (r1 adversary pass 2 A1): the start-relative measures leave out the corrections made by then (a correction is not travel)
        const int travelAtFirstPresent =
            clampFrames( static_cast<long long>( m_timelineAtFirstPresent ) - m_startPosition - m_correctedAtFirstPresent );
        out.timelineDeltaAtFirstPresent = m_presents > 0 ? std::abs( travelAtFirstPresent ) : 0;
        out.histSlip = m_histSlip;
        out.histInterval = m_histInterval;
        out.wraps = m_wraps;
        out.repeats = m_repeats;
        out.grabs = m_grabs;
        out.grabMsTotal = m_grabMsTotal;
        out.paceGuardGrantedFrames = m_paceGuardGrantedFrames;
        out.paceGuardGrantedAfterFirstFrames = m_paceGuardGrantedAfterFirstFrames;
        out.paceGuardMaxLeadFrames = m_guardMaxLead;
        out.paceGuardMaxLeadMs = m_guardMaxLeadMs;
        out.paceGuardRearms = m_guardRearms;
        out.paceGuardMaxGrantFrames = m_guardMaxGrant;
        out.paceGuardBursts = m_guardBursts;
        out.paceGuardBurstFrames = m_guardBurstFrames;
        out.startupCatchupAfterFirstFrames = m_catchupAfterFirstFrames;
        out.startupWaitCreditFrames = m_waitCreditFrames;
        out.paceGuardFpsMin = m_guardPaceMin;
        out.paceGuardFpsMax = m_guardPaceMax;
        out.maxIntervalMs = m_maxIntervalMs;
        out.maxIntervalFrame = m_maxIntervalFrame;
        out.presentSetupFirstKnown = m_setupFirstKnown;
        out.presentSetupFirstMs = m_setupFirstMs;
        out.presentSetupSamplesAfterFirst = m_setupSamples;
        out.presentSetupOver50 = m_setupOver50;
        out.presentSetupMaxMs = m_setupMaxMs;
        out.presentSetupMaxPart = m_setupSamples > 0 ? m_setupMaxPart : SetupPart::Count;
        out.presentSetupMaxTail = m_setupMaxTail;
        out.presentSetupMaxGuiBusyMs = m_setupMaxGuiBusyMs;
        out.presentSetupMaxFullscreen = m_setupMaxFullscreen;
        out.presentSetupMaxBucket = m_setupSamples > 0 ? m_setupMaxBucket : SetupBucket::None;
        out.presentSetupMaxFrame = m_setupMaxKnown ? m_setupMaxFrame : -1;
        out.presentSetupOver50Startup = m_setupOver50Startup;
        out.presentSetupOver50Steady = m_setupOver50Steady;
        out.presentSetupMaxSteadyMs = m_setupSteadyMaxKnown ? m_setupMaxSteadyMs : 0.0;
        out.presentSetupMaxSteadyPart = m_setupSteadyMaxKnown ? m_setupMaxSteadyPart : SetupPart::Count;
        out.presentSetupMaxSteadyFrame = m_setupSteadyMaxKnown ? m_setupMaxSteadyFrame : -1;
        out.presentSetupMaxKnown = m_setupMaxKnown;
        out.lutRebuildsAfterFirst = m_lutRebuilds;
        out.lutMissFields = m_lutMissFields;
        out.advanceByPath = m_advanceByPath;
        long long explained = 0;
        for( long long v : m_advanceByPath ) explained += v;
        out.advanceByPath[static_cast<int>( AdvancePath::Other )] +=
            static_cast<long long>( endPosition - m_startPosition ) - explained;

        const double medDecode = median( m_decode.values() );
        const double medRecon = median( m_recon.values() );
        const double medRender = median( m_render.values() );
        const double medQueue = median( m_queue.values() );

        for( size_t i = 0; i < m_slips.size(); ++i )
        {
            SlipRecord r = m_slips[i];
            r.cls = classify( r );
            r.sub = r.cls == SlipClass::UpstreamLate
                ? overMedianStage( r, medDecode, medRecon, medRender, medQueue )
                : UpstreamStage::None;
            ++out.slipEvents;
            out.slipsTotal += r.size;
            out.maxSlip = std::max( out.maxSlip, r.size );
            out.classFrames[static_cast<int>( r.cls )] += r.size;
            if( r.cls == SlipClass::UpstreamLate ) out.upstreamStageFrames[static_cast<int>( r.sub )] += r.size;
            if( !r.lookaheadCovered ) ++out.lookaheadUncoveredSlipEvents;
            if( r.afterGap )
            {
                ++out.slipEventsAfterGap;
                out.slipsAfterGap += r.size;
            }
            if( r.textureKnown && r.texture.path != playback_texture_split::Path::Count )
            {
                const size_t path = static_cast<size_t>( r.texture.path );
                out.textureAllSlips[path].add( r.texture );
                if( r.cls == SlipClass::GuiLate ) out.textureGuiLateSlips[path].add( r.texture );
            }
            if( static_cast<int>( i ) == m_maxIntervalSlipIndex ) out.maxIntervalClass = r.cls;
            if( static_cast<int>( out.slipLines.size() ) < kMaxSlipLines ) out.slipLines.push_back( r );
        }

        if( m_presents > 0 )
        {
            const int rawAfterFirst = std::max( 0, std::abs( timelineTravel( endPosition ) )
                                                   - std::abs( travelAtFirstPresent ) );
            out.timelineFramesAfterFirst = std::max( 0, rawAfterFirst - m_catchupAfterFirstFrames );
            out.timelineAfterFirstFps = playback_native_pace::fpsAfterFirstPresent(
                out.timelineFramesAfterFirst, nowMs, m_firstPresentMs, m_presents );
            out.timelineAfterFirstRawFps = playback_native_pace::fpsAfterFirstPresent(
                rawAfterFirst, nowMs, m_firstPresentMs, m_presents );
            out.presentedAfterFirstFps = playback_native_pace::fpsAfterFirstPresent(
                m_presents - 1, nowMs, m_firstPresentMs, m_presents );
            if( out.timelineFramesAfterFirst > 0 )
            {
                out.nativeEquivPresentedFps =
                    m_paceFps * static_cast<double>( m_presents - 1 ) / out.timelineFramesAfterFirst;
                const double per = 1000.0 / out.timelineFramesAfterFirst;
                const long long capture = out.classFrames[static_cast<int>( SlipClass::Capture )];
                const long long gap = out.classFrames[static_cast<int>( SlipClass::Gap )];
                out.slipsPer1000 = out.slipsTotal * per;
                out.nonCapturePer1000 = ( out.slipsTotal - capture ) * per;
                out.nonCaptureNonGapPer1000 = ( out.slipsTotal - capture - gap ) * per;
            }
        }
        return out;
    }

    double periodMs() const { return m_periodMs; }
    int timelinePosition() const { return m_timelinePosition; }
    // PLAYBACK-STALE-POSITION-FOLD-CONTRACT-1 r1: read-only views for the correction rows (a correction sets neither)
    int timelineAdvanceSincePresent() const { return m_timelineAdvanceSincePresent; }
    bool frameHasDeadline( int frame ) const { double ms = 0.0; return deadlineOf( frame, &ms ); }
    // r2 (r1 adversary pass 2 A1): the signed sum of the session's timeline corrections (64-bit: adversary pass 3 A3 on c4fa34c3)
    long long correctedFrames() const { return m_correctedFrames; }
    /*! r2: the timeline's travel from the Play's start to \a position with the corrections taken out, in int ([-INT_MAX, INT_MAX]).
     *  Every start-relative measure here reads it, and so do MainWindow's timeline numerators (timeline_delta and its rates). */
    int timelineTravel( int position ) const
    {
        return clampFrames( static_cast<long long>( position ) - m_startPosition - m_correctedFrames );
    }

private:
    struct Deadline
    {
        int frame = -1;
        double ms = -1.0;
    };

    /*! NativePaceGuard's contract, checked from outside: over any span of grants, granted <= kMaxCarry (1) +
     *  elapsed x pace. With S the running granted sum and Q = S - pace x t, a span (i, j] leads its ceiling by
     *  Q_j - min Q_i - 1 (the arm itself is the span's start at t of the first grant). A lead above 0 means the
     *  guard granted more than its own ceiling -- a re-arm, a bypass, or a clock the smoke does not share. */
    void noteGuardGrant( double nowMs, double grantedFrames, double paceFps, bool rearmed )
    {
        if( rearmed ) ++m_guardRearms;
        if( grantedFrames > m_guardMaxGrant ) m_guardMaxGrant = grantedFrames;
        if( grantedFrames > 2.0 )
        {
            ++m_guardBursts;
            m_guardBurstFrames += grantedFrames - 1.0;
        }
        if( paceFps > 0.0 )
        {
            if( m_guardGrants == 0 || paceFps < m_guardPaceMin ) m_guardPaceMin = paceFps;
            if( m_guardGrants == 0 || paceFps > m_guardPaceMax ) m_guardPaceMax = paceFps;
        }
        const double pace = m_paceFps > 0.0 ? m_paceFps : paceFps;
        if( m_guardGrants == 0 )
        {
            m_guardFirstGrantMs = nowMs;
            m_guardQMin = -pace * nowMs / 1000.0;
        }
        ++m_guardGrants;
        m_guardGrantSum += grantedFrames;
        const double q = m_guardGrantSum - pace * nowMs / 1000.0;
        const double lead = q - m_guardQMin - 1.0;
        if( m_guardGrants == 1 || lead > m_guardMaxLead )
        {
            m_guardMaxLead = lead;
            m_guardMaxLeadMs = nowMs - m_guardFirstGrantMs;
        }
        if( q < m_guardQMin ) m_guardQMin = q;
    }

    /*! The wall time since Play at \a nowMs, in pace frames (never negative). */
    double owedFramesAt( double nowMs ) const
    {
        return std::max( 0.0, nowMs - m_playStartMs ) * m_paceFps / 1000.0;
    }

    bool deadlineOf( int frame, double *deadlineMs ) const
    {
        const Deadline &d = m_deadlines[static_cast<size_t>( ( frame % kDeadlineRingSize + kDeadlineRingSize ) % kDeadlineRingSize )];
        if( d.frame != frame ) return false;
        *deadlineMs = d.ms;
        return true;
    }

    SlipClass classify( const SlipRecord &r ) const
    {
        if( r.grabRan ) return SlipClass::Capture;
        if( r.intervalMs >= kGapIntervalMs ) return SlipClass::Gap;
        const bool known = r.readyKnown && r.deadlineKnown;
        if( known && r.readyMs <= r.deadlineMs && m_paceKnown
         && ( r.presentMs - r.readyMs > m_periodMs || r.drawMs > m_periodMs ) )
            return SlipClass::GuiLate;
        if( known && r.readyMs > r.deadlineMs ) return SlipClass::UpstreamLate;
        if( r.timelineAdvancedInInterval >= 2 && m_paceKnown
         && r.intervalMs <= kClockMaxIntervalPeriods * m_periodMs )
            return SlipClass::Clock;
        return SlipClass::Other;
    }

    static UpstreamStage overMedianStage( const SlipRecord &r, double medDecode, double medRecon,
                                          double medRender, double medQueue )
    {
        const double values[4] = { r.decodeMs, r.reconMs, r.renderMs, r.queueMs };
        const double medians[4] = { medDecode, medRecon, medRender, medQueue };
        int best = -1;
        double bestRatio = 0.0;
        for( int i = 0; i < 4; ++i )
        {
            if( !( values[i] > kStageOverMedianFactor * medians[i] ) || !( values[i] > 0.0 ) ) continue;
            const double ratio = medians[i] > 0.0 ? values[i] / medians[i] : 1e300;
            if( best < 0 || ratio > bestRatio )
            {
                best = i;
                bestRatio = ratio;
            }
        }
        return best < 0 ? UpstreamStage::None : static_cast<UpstreamStage>( best );
    }

    static double median( std::vector<double> v )
    {
        if( v.empty() ) return 0.0;
        const size_t mid = v.size() / 2;
        std::nth_element( v.begin(), v.begin() + static_cast<std::ptrdiff_t>( mid ), v.end() );
        double m = v[mid];
        if( v.size() % 2 == 0 )
        {
            const double lower = *std::max_element( v.begin(), v.begin() + static_cast<std::ptrdiff_t>( mid ) );
            m = 0.5 * ( m + lower );
        }
        return m;
    }

    int m_startPosition = 0;
    int m_timelinePosition = 0;
    long long m_correctedFrames = 0;            // r2: the signed sum of the timeline corrections (noteTimelineCorrection)
    std::vector<long long> m_correctionMoves;   // r2: each correction's signed move, in order, for the present that lands it
    size_t m_correctionMovesLanded = 0;         // r2: how many of them a present has landed
    long long m_displayCorrectedFrames = 0;     // r2: the signed sum of the landed ones (the display side of m_correctedFrames)
    long long m_correctedAtFirstPresent = 0;    // r2: m_correctedFrames when the first present was recorded
    size_t m_correctionMovesAtFirstPresent = 0; // r3: how many corrections were made before the first present (pass 5 A1)
    std::vector<long long> m_correctionTravel;  // r3 iteration 1: the net timeline travel each correction left (pass 6 A2)
    double m_paceFps = 0.0;
    double m_periodMs = 0.0;

    int m_presents = 0;
    double m_firstPresentMs = 0.0;
    double m_lastPresentMs = 0.0;
    int m_lastDisplayFrame = 0;
    int m_timelineAtFirstPresent = 0;
    int m_startupCatchupFrames = 0;
    int m_firstPresentJumpFrames = 0;
    bool m_firstPresentJumpOpen = false;   // r1 (adversary pass 10 A2): the first present's jump is not yet spent
    int m_timelineAdvanceSincePresent = 0;
    bool m_previousIntervalWasGap = false;
    int m_wraps = 0;
    int m_repeats = 0;

    bool m_pendingGrab = false;
    double m_pendingGrabMs = 0.0;
    int m_grabs = 0;
    double m_grabMsTotal = 0.0;

    double m_maxIntervalMs = 0.0;
    int m_maxIntervalFrame = -1;
    int m_maxIntervalSlipIndex = -1;

    double m_paceGuardGrantedFrames = 0.0;
    double m_paceGuardGrantedAfterFirstFrames = 0.0;
    double m_lastCreditFrames = 0.0;

    long long m_guardGrants = 0;
    int m_guardRearms = 0;
    double m_guardGrantSum = 0.0;
    double m_guardFirstGrantMs = 0.0;
    double m_guardQMin = 0.0;
    double m_guardMaxLead = 0.0;
    double m_guardMaxLeadMs = 0.0;
    double m_guardPaceMin = 0.0;
    double m_guardPaceMax = 0.0;
    double m_guardMaxGrant = 0.0;
    int m_guardBursts = 0;
    double m_guardBurstFrames = 0.0;

    bool m_playStartKnown = false;
    bool m_paceKnown = false;
    double m_playStartMs = 0.0;
    int m_waitCreditFrames = 0;
    int m_catchupAfterFirstFrames = 0;
    bool m_caughtUp = false;

    bool m_lastSetupSteady = false;
    bool m_setupFirstKnown = false;
    double m_setupFirstMs = 0.0;
    int m_setupSamples = 0;
    int m_setupOver50 = 0;
    double m_setupMaxMs = 0.0;
    SetupPart m_setupMaxPart = SetupPart::Count;
    PresentTailSample m_setupMaxTail;
    double m_setupMaxGuiBusyMs = -1.0;
    bool m_setupMaxFullscreen = false;
    SetupBucket m_setupMaxBucket = SetupBucket::None;
    int m_setupMaxFrame = -1;
    int m_setupOver50Startup = 0;
    int m_setupOver50Steady = 0;
    bool m_setupMaxKnown = false;         // a measured setup after the first supplied the max
    bool m_setupSteadyMaxKnown = false;   // a steady setup with a finite total supplied the steady max
    int m_setupMeasured = 0;              // measured setups in the session, the first note included: the window's ordinal
    double m_setupMaxSteadyMs = 0.0;
    SetupPart m_setupMaxSteadyPart = SetupPart::Count;
    int m_setupMaxSteadyFrame = -1;
    int m_lutRebuilds = 0;
    std::vector<std::pair<std::string, long long>> m_lutMissFields;

    std::array<long long, kSlipBucketCount> m_histSlip {};
    std::array<long long, kIntervalBucketCount> m_histInterval {};
    std::array<long long, static_cast<int>( AdvancePath::Count )> m_advanceByPath {};
    std::array<Deadline, kDeadlineRingSize> m_deadlines {};
    std::vector<SlipRecord> m_slips;
    playback_sampling::SessionSampler m_decode { static_cast<size_t>( kMaxStageSamples ) };
    playback_sampling::SessionSampler m_recon { static_cast<size_t>( kMaxStageSamples ) };
    playback_sampling::SessionSampler m_render { static_cast<size_t>( kMaxStageSamples ) };
    playback_sampling::SessionSampler m_queue { static_cast<size_t>( kMaxStageSamples ) };
};

} // namespace playback_slip

#endif // PLAYBACKSLIPHISTOGRAM_H
