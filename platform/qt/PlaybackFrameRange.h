/*!
 * \file PlaybackFrameRange.h
 * \brief Small playback frame/cut-range normalization helpers.
 */

#ifndef PLAYBACKFRAMERANGE_H
#define PLAYBACKFRAMERANGE_H

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <limits>
#include <string>
#include <vector>

namespace playback_frame_range {

// A contact sheet can outlive the smoke telemetry session. Count frame
// changes on its own clock, including stalls but excluding startup time.
struct ContactSheetRate
{
    uint64_t lastFrame = 0;
    int64_t firstMs = 0;
    bool started = false;
    int advances = 0;
    uint64_t earlySerial = 0;
    int64_t earlyMs = 0;
    uint64_t pendingSerial = 0;
    uint64_t pendingFrame = 0;
    uint64_t confirmedSerial = 0;
    int64_t confirmedMs = 0;
    double confirmedFps = 0.0;

    // A surface may coalesce unpainted submissions. Only the latest one
    // can earn a credit and each serial can consume that credit once.
    void submit( uint64_t serial, uint64_t frame, int64_t nowMs, bool alreadyPainted )
    {
        pendingSerial = serial;
        pendingFrame = frame;
        confirmedSerial = 0;
        if( alreadyPainted )
        {
            // The handoff may trail the paint by hundreds of milliseconds.
            // A surface match without a callback has no trustworthy time.
            if( earlySerial == serial && earlyMs <= nowMs ) confirm( serial, earlyMs );
            else pendingSerial = 0;
        }
        earlySerial = 0;
    }

    // Deferred grabs wait for a later paint. An already painted frame must
    // meet its target at paint time, even if the handoff was delayed.
    int64_t targetTimeMs( uint64_t serial, int64_t handoffMs ) const
    {
        return serial && confirmedSerial == serial ? confirmedMs : handoffMs;
    }

    bool confirm( uint64_t serial, int64_t nowMs )
    {
        if( !serial || serial == confirmedSerial ) return false;
        if( serial != pendingSerial )
        {
            if( serial != earlySerial )
            {
                earlySerial = serial;
                earlyMs = nowMs;
            }
            return false;
        }
        pendingSerial = 0;
        confirmedFps = note( pendingFrame, nowMs );
        confirmedSerial = serial;
        confirmedMs = nowMs;
        return true;
    }

    double note( uint64_t frame, int64_t nowMs, bool paintMatched = true )
    {
        if( !paintMatched )
        {
            *this = {};
            return 0.0;
        }
        if( started && (frame < lastFrame || nowMs < firstMs) ) *this = {};
        if( !started )
        {
            firstMs = nowMs;
            started = true;
        }
        else if( frame != lastFrame ) ++advances;
        lastFrame = frame;
        // A redraw consumes elapsed time, even when the picture stays still.
        return nowMs > firstMs ? 1000.0 * advances / (nowMs - firstMs) : 0.0;
    }
};

struct CutRange
{
    int cutIn = 0;
    int cutOut = 0;
    bool valid = false;
    bool changed = false;
};

inline int clampFrameIndex( int requestedFrame, int totalFrames, bool *changed = nullptr )
{
    if( totalFrames <= 0 )
    {
        if( changed ) *changed = requestedFrame != 0;
        return 0;
    }

    const int clamped = std::max( 0, std::min( requestedFrame, totalFrames - 1 ) );
    if( changed ) *changed = clamped != requestedFrame;
    return clamped;
}

inline bool isValidFrameNumber( uint32_t frameNumber, int totalFrames )
{
    return totalFrames > 0 && frameNumber < static_cast<uint32_t>( totalFrames );
}

// repairCollapsedRangeForPlay widens a genuinely one-frame-wide range (cutIn == cutOut)
// out to the end of the clip. Left false (the default) a collapsed range is a valid,
// deliberate single-frame trim and must pass through untouched; callers on the actual
// play path opt in so pressing Play on a locked single frame still plays something.
inline CutRange normalizeCutRange( int cutIn, int cutOut, int totalFrames,
                                    bool repairCollapsedRangeForPlay = false )
{
    CutRange result;
    if( totalFrames <= 0 )
    {
        result.changed = cutIn != 0 || cutOut != 0;
        return result;
    }

    result.valid = true;
    result.cutIn = std::max( 1, std::min( cutIn, totalFrames ) );
    if( cutOut < result.cutIn || cutOut > totalFrames )
    {
        result.cutOut = totalFrames;
    }
    else
    {
        result.cutOut = cutOut;
    }
    if( result.cutOut < result.cutIn )
    {
        result.cutOut = result.cutIn;
    }

    if( repairCollapsedRangeForPlay
     && result.cutOut == result.cutIn
     && result.cutIn < totalFrames )
    {
        result.cutOut = totalFrames;
    }

    result.changed = result.cutIn != cutIn || result.cutOut != cutOut;
    return result;
}

inline int firstFrameIndex( const CutRange &range )
{
    return range.valid ? range.cutIn - 1 : 0;
}

inline int lastFrameIndex( const CutRange &range )
{
    return range.valid ? range.cutOut - 1 : 0;
}

// contactSheetTargetFrame computes the i-th of frameCount evenly-spaced target frames across
// [startFrame, endFrame] inclusive (fraction 0.0 at i==0, 1.0 at i==frameCount-1). Mirrors
// MainWindow::runGuiPlaybackSmoke's contactSheetTargetFrames loop exactly, shared so both the
// seek-mode and playback-mode capture paths (and their tests) always agree on the same targets.
inline int contactSheetTargetFrame( int i, int frameCount, int startFrame, int endFrame )
{
    const double fraction = frameCount > 1
        ? static_cast<double>( i ) / static_cast<double>( frameCount - 1 )
        : 0.0;
    return startFrame + static_cast<int>(
        std::lround( fraction * static_cast<double>( endFrame - startFrame ) ) );
}

// CONTACT-SHEET-SEEK-FRAME-LIST-APP-1: --contact-sheet-seek-frames <list>, explicit seek-capture targets.
// Accepts only ^[0-9]{1,9}(,[0-9]{1,9})*$ (no spaces, signs, empty items or trailing comma), strictly
// ascending (so no repeats), 1..60 items and exactly expectedCount of them. On a refusal *out is left
// empty and *errorToken names the first rule broken; on success *errorToken is cleared.
inline bool parseContactSheetSeekFrameList( const std::string &text, int expectedCount,
                                            std::vector<int> *out, std::string *errorToken )
{
    std::vector<int> frames;
    const char *token = nullptr;
    std::size_t at = 0;
    while( token == nullptr )
    {
        std::size_t digits = 0;
        long long value = 0;
        while( at < text.size() && text[at] >= '0' && text[at] <= '9' )
        {
            value = value * 10 + ( text[at] - '0' );
            ++at;
            ++digits;
            if( digits > 9 ) break;
        }
        if( digits < 1 || digits > 9 ) { token = "SEEK_FRAMES_SYNTAX"; break; }
        frames.push_back( static_cast<int>( value ) );
        if( at == text.size() ) break;
        if( text[at] != ',' || at + 1 == text.size() ) { token = "SEEK_FRAMES_SYNTAX"; break; }
        ++at;
    }
    if( token == nullptr )
    {
        for( std::size_t i = 1; i < frames.size(); ++i )
        {
            if( frames[i] <= frames[i - 1] ) { token = "SEEK_FRAMES_NOT_ASCENDING"; break; }
        }
    }
    if( token == nullptr && frames.size() > 60 ) token = "SEEK_FRAMES_TOO_MANY";
    if( token == nullptr && static_cast<long long>( frames.size() ) != static_cast<long long>( expectedCount ) )
        token = "SEEK_FRAMES_COUNT_MISMATCH";
    if( token != nullptr )
    {
        if( out ) out->clear();
        if( errorToken ) *errorToken = token;
        return false;
    }
    if( out ) *out = frames;
    if( errorToken ) errorToken->clear();
    return true;
}

// A seek still shows its requested frame only when the wait settled AND the presented request context on
// record is valid AND names that very frame -- the observation, never the (possibly clamped) request.
inline bool contactSheetSeekFrameHonoured( int requested, bool settled, bool presentedValid, int presented )
{
    return settled && presentedValid && presented == requested;
}

// Adversary A1: a list still's IMAGE must come from the surface that presented the frame, never from a
// fall-through. r2: the tie is bound to the presentation serial OF THE SURFACE THE IMAGE WAS READ FROM, for
// the request on record (requestSerial), never inferred from texture/recon flags (a widget that accepted a
// frame but never painted it leaves both flags false while the hidden fallback pixmap still holds an older
// frame). surfaceSerial is: the GL window readback's presented serial; the widget's paintedSerialFor read
// after the grab (the grab runs paintGL); or the serial the fallback pixmap was last set for. With the GL
// window active only its own readback can be certified. The plain viewport grab has no frame identity.
// Returns "" when certified, otherwise a typed reason.
inline const char *contactSheetSeekStillUntiedReason( bool glWindowActive, const std::string &source,
                                                      bool surfaceSerialValid, uint64_t surfaceSerial,
                                                      uint64_t requestSerial )
{
    const bool presenter = glWindowActive
        ? source == "gl_window_framebuffer_readback"
        : ( source == "app_internal_gl_viewport_grab" || source == "app_internal_presented_pixmap" );
    if( !presenter ) return "SURFACE_NOT_PRESENTER";
    if( requestSerial == 0 || !surfaceSerialValid || surfaceSerial == 0 ) return "SURFACE_SERIAL_UNKNOWN";
    if( surfaceSerial != requestSerial ) return "SURFACE_SERIAL_STALE";
    return "";
}

inline bool contactSheetSeekStillImageTied( bool glWindowActive, const std::string &source,
                                            bool surfaceSerialValid, uint64_t surfaceSerial, uint64_t requestSerial )
{
    return contactSheetSeekStillUntiedReason( glWindowActive, source, surfaceSerialValid, surfaceSerial,
                                              requestSerial )[0] == '\0';
}

// The first list frame a clip of frameCount frames cannot show (>= frameCount), or -1 when all fit. A clip
// of fewer than two frames cannot be seeked at all (seekAndSettleLoadedClip refuses it), so then any frame
// is out of range.
inline int firstContactSheetSeekFrameOutOfRange( const std::vector<int> &frames, int frameCount )
{
    for( int frame : frames )
    {
        if( frameCount < 2 || frame >= frameCount ) return frame;
    }
    return -1;
}

// CONTACT-SHEET-PLAYBACK-PARITY-1: the in-pass contact sheet grabs the first frame PRESENTED by the
// measured Play at or after each target time, measured from the Play's own start. Targets are the
// centres of frameCount equal slices of the play window, so each lies strictly inside it whatever fps
// the leg reaches (a frame-number target past the last frame a slow leg reaches would never fire, and
// there is no replay to catch it). 0 when frameCount <= 0.
inline long long contactSheetInPassTargetMs( int i, int frameCount, long long windowMs )
{
    if( frameCount <= 0 || windowMs <= 0 ) return 0;
    return static_cast<long long>( std::llround(
        ( 2.0 * i + 1.0 ) * static_cast<double>( windowMs ) / ( 2.0 * frameCount ) ) );
}

// VENUE-LEG-AGXOFF-UNPACED-HEADROOM-1 r2 (sol B1): an UNPACED run stops at its required source frames, so one faster
// than the paced rate stops before the wall-clock centres above (480 frames at 60 fps stop at 8 s, before a 10 s
// target) and a healthy faster run exited 14 with its capture never taken. Unpaced, each target is instead the centre
// of N equal slices of the REQUIRED SOURCE FRAMES, which the run passes before it stops at any fps. Clamped to
// [1, required]; 0 when frameCount <= 0 or required <= 0 (never due).
inline int64_t contactSheetInPassTargetSourceFrames( int i, int frameCount, int64_t requiredSourceFrames )
{
    if( frameCount <= 0 || requiredSourceFrames <= 0 ) return 0;
    const int64_t centre = static_cast<int64_t>( std::llround(
        ( 2.0 * i + 1.0 ) * static_cast<double>( requiredSourceFrames ) / ( 2.0 * frameCount ) ) );
    return std::min<int64_t>( requiredSourceFrames, std::max<int64_t>( 1, centre ) );
}

// HFR-NATIVE-60FPS-FULLRES-1-MERGE-MASTER r3 (adversary A3): a CONFORMED Play's window counts SOURCE seconds at the native
// rate (1499 source frames of a 59.94 fps clip play for 62.4 s at 24 fps), so the wall-clock centres of a 25 s window sample
// only its first 23 s (source frames ~50..550 of 1499). Conformed, the targets are the source-frame centres, as unpaced.
// Paced native runs keep the wall clock. A conformed Play with no required source frames keeps the wall clock (never 0 targets).
inline bool contactSheetInPassTargetsAreSourceFrames( bool unpaced, bool conformActive, int64_t requiredSourceFrames )
{
    return unpaced || ( conformActive && requiredSourceFrames > 0 );
}

// The ONE "is this in-pass target due" decision noteContactSheetPresentedFrame() makes. Paced: the wall clock since the
// measured Play started, unchanged (a paced target the Play never reaches still leaves the sheet short: exit 14).
// Unpaced: the distinct source frames consumed.
inline bool contactSheetInPassTargetDue( bool unpaced, int64_t elapsedMs, int64_t targetMs,
                                         int64_t consumedSourceFrames, int64_t targetSourceFrames )
{
    if( unpaced ) return targetSourceFrames > 0 && consumedSourceFrames >= targetSourceFrames;
    return elapsedMs >= targetMs;
}

// The in-pass grabs run on the GUI thread inside the measured interval. The honest companion to the
// leg's fps is the fps with their recorded cost taken out of the elapsed time: equal to the measured
// fps when nothing was grabbed, never lower. A grab total that swallows the interval is a broken
// record and yields 0, never an infinite fps.
inline double fpsExcludingGrabCost( long long presentedFrames, double elapsedMs, double grabTotalMs )
{
    const double usableMs = elapsedMs - std::max( 0.0, grabTotalMs );
    if( presentedFrames <= 0 || elapsedMs <= 0.0 || usableMs <= 0.0 ) return 0.0;
    return static_cast<double>( presentedFrames ) * 1000.0 / usableMs;
}

struct DropFrameTickResult
{
    double position = 0.0;
    bool wrapped = false;
    // HFR-NATIVE-60FPS-FULLRES-1 r21 (key3 M-HFR-DROP-WRAP-WIDTH): how far a wrap moved the position back, cutOut - cutIn (one
    // less than the cut range's frame count, because the range's last frame is never returned); 0 when the tick did not wrap.
    // r32: cutOut - cutIn + 1 under advanceDropFrameTick's presentLastFrame (conform), where the last frame IS returned.
    // The wrap recorder stores this, so a Loop + Drop Frame wrap is credited the distance the timeline travelled.
    int wrapWidth = 0;
    // r33 (adversary A1 on e0947e37): how many laps this tick wrapped, each by wrapWidth; 0 when it did not wrap. One tick can
    // cross more than one lap when its applied delta is wider than the cut (a skipped backlog on a two-frame cut), so the
    // position moved back by wrapWidth * wrapLaps, and MainWindow records every lap.
    int wrapLaps = 0;
    // PLAYBACK-FPS-METER-MONOTONIC-CLOCK-1 r6 (sol r5 S2 on 6aaac7f5): how far a stale start already at or past the tick's
    // lap limit was moved back, in whole laps, into the cut onto its own phase before the delta applied (those laps were the
    // stale position's, never travelled, so they are not counted in wrapLaps or recorded; the tick reads wrapped, with
    // wrapLaps 0 unless the delta itself crosses the wrap point: pass 11 A1). r9 (sol r8 on 4eb1cfd5): under Loop EVERY start
    // at or past wrapAt is folded onto its own phase, at any distance. PLAYBACK-STALE-POSITION-FOLD-CONTRACT-1 r1 (sol r9 B2): a
    // start below the cut's first position is folded onto it, and foldedFrames is then NEGATIVE (a forward correction, reported
    // through corrected / correctedStart below, never as travel). 0 on every other tick. In exact arithmetic the
    // applied advance equals position - before + foldedFrames + clampedFrames + wrapWidth * wrapLaps, but MainWindow's
    // grantedDropFrames reads appliedFrames below, never that endpoint sum.
    double foldedFrames = 0.0;
    // PLAYBACK-FPS-METER-MONOTONIC-CLOCK-1 r8 (sol r7 on 75ed5094): how far the non-Loop clamp moved a stale start PAST the
    // cut's last frame back onto it (start - lastFrame), a correction the tick never travelled; 0 on every other tick (a
    // start at or before the last frame travels to it, and that travel is the advance). Sol's row: Drop Frame position 100,
    // cut 1..50, Loop off, a zero or 8 ms request: the clamp returns 49, clampedFrames is 51 and the applied advance is 0,
    // where 75ed5094 read -51. fl(position - start) and fl(start - position) are exact negatives, so the sum is exactly 0.
    double clampedFrames = 0.0;
    // r8 iteration 1 (adversary pass 14 A1 on a2983bf2): the advance the tick APPLIED, the position's own move from the start
    // the delta was applied to (after a fold; r8 iteration 2, pass 15 A1: a delta the position cannot hold applied nothing),
    // up to the lap limit, or the travel to the last frame under the non-Loop clamp (0 from a start already past it). MainWindow's grantedDropFrames (the present trace's advance and the slip histogram's granted share)
    // is this value. The identity position - before + foldedFrames + clampedFrames + wrapWidth * wrapLaps holds in exact
    // arithmetic but rounds next to a far stale start (1100000 + 0.18445 on cut 1..2 read 0.1844500000588596, and a grant of
    // 5e-10 from 8400000 read 0), so it is never used to recover the grant. Not a number when the position is.
    double appliedFrames = 0.0;
    // PLAYBACK-STALE-POSITION-FOLD-CONTRACT-1 r1 (sol r9 B1 + B2 on 4279b9ee): the tick made a POSITION CORRECTION, a move of the
    // start that its delta did not make: the Loop fold of a start at or past wrapAt (foldedFrames > 0), the Loop fold of a start
    // below the cut's first position (foldedFrames < 0), or the non-Loop clamp of a start past the last frame (clampedFrames > 0).
    // A correction is never travel, never a jump, never a lap and never consumed source frames: MainWindow hands it to the paint
    // tracker as a REBASE (PlaybackWrapRecorder::noteEngineCorrection), the source-frame counter and the slip histogram read the
    // corrected start, and only what the delta applies from there (appliedFrames) is travel.
    bool corrected = false;
    // The position the delta was applied from: the folded start, or the clamp's lastFrame. currentPosition on an uncorrected tick.
    double correctedStart = 0.0;
};

// r1 iteration 1 (adversary pass 1 A1 on fc9e3e93, introduced major): whether the tick's DELTA crossed a lap. The r9 fold of a start
// at or past wrapAt marks the tick wrapped with wrapLaps 0 (the position moved back), but that move is a correction, not a wrap: a
// reader that skips a "wrapped" tick (the source-frame counter, the slip histogram's LoopWrap path, the startup skip count) lost
// the real step the delta made from correctedStart (stale 120 + 1.2 frames on cut 1..50: 22 -> 23.2 counted nothing).
inline bool dropFrameTickLapped( const DropFrameTickResult & tick )
{
    return tick.wrapLaps > 0;   // every lap branch sets wrapped with wrapLaps >= 1; only the fold sets it with none
}

// PLAYBACK-INFO-DF-DROPPED-COUNT-1 (owner 2026-12-03: "show the number of frames dropped ... next to "DF On""): the whole timeline
// frames this drop-frame tick jumped past (never shown), the overlay's "DF on (N dropped)" increment. Counted from correctedStart, so a
// fold or clamp correction is a rebase, never a drop. A lapped tick travelled wrapWidth frames per lap besides the endpoints' own step,
// each lap counted once; in non-conform mode wrapWidth is cutOut - cutIn, so the cut's last frame (never shown there) is not counted
// (48.5 -> 0.5 on cut 1..50 skips nothing). On a tick that does not lap this equals playback_native_pace::skippedFrames( correctedStart,
// position ). A non-finite or absurd (|x| > 1e15) endpoint counts nothing; a non-positive width or lap count adds no lap term. int64
// throughout: INT_MAX * INT_MAX plus a 2e15 step fits.
// r1 (adversary A2 on daa62fee, DISTINGUISHED): the frame of an endpoint is floor( x + 1e-9 ), the card's fixed definition and the
// rounding of SourceFrameAdvanceCounter::noteEngineTick and pacedMeasuredHoldLanding, so the overlay agrees with the counter the
// venue gate reads. The slider truncates, so an endpoint within 1e-9 below a whole frame (an accumulated 1.9999999999999998) can
// read one frame later here than on screen; that moves one step between the two ticks sharing the endpoint, which changes the run's
// total by at most one per such endpoint.
inline int64_t dropFrameTickSkippedFrames( const DropFrameTickResult & tick )
{
    constexpr double kMaxMagnitude = 1e15;
    const double from = tick.correctedStart;
    const double to = tick.position;
    if( !std::isfinite( from ) || !std::isfinite( to ) || std::fabs( from ) > kMaxMagnitude || std::fabs( to ) > kMaxMagnitude ) return 0;
    int64_t steps = static_cast<int64_t>( std::floor( to + 1e-9 ) ) - static_cast<int64_t>( std::floor( from + 1e-9 ) );
    if( dropFrameTickLapped( tick ) && tick.wrapWidth > 0 )
        steps += static_cast<int64_t>( tick.wrapWidth ) * static_cast<int64_t>( tick.wrapLaps );
    return steps > 1 ? steps - 1 : 0;
}

// r1 iteration 2 (adversary pass 2 A2 on 7de55386, introduced major): the start the coming tick's delta will be applied from,
// computed before the delta is shaped. Conform's whole-frame shaping (conformDropFrameDelta) and its target gate
// (conformTargetShown) read the position the delta moves FROM, so they must read the corrected start, never the stale one:
// conformed 60 -> 25, Loop, cut 41..50, stale 10.75, 1.5 frames granted was shaped from 10.75 (two integers crossed: delta 0.5,
// debt 1.0) and landed on 40.5, where from 40 it crosses one integer and lands on 41.5 with no debt.
inline DropFrameTickResult advanceDropFrameTick( double currentPosition, double frameDelta, int cutInValue, int cutOutValue,
                                                 bool loopEnabled, bool presentLastFrame );
inline double dropFrameCorrectedStart( double currentPosition, int cutInValue, int cutOutValue, bool loopEnabled,
                                       bool presentLastFrame )
{
    // the tick's own correctedStart, which depends on the start alone (the fold and the clamp never read the delta)
    return advanceDropFrameTick( currentPosition, 0.0, cutInValue, cutOutValue, loopEnabled, presentLastFrame ).correctedStart;
}

// r1: the frame a corrected start sits on (the slider's frame for it), floor, held inside int; not a number reads 0.
inline int dropFrameCorrectionFrame( double position )
{
    if( std::isnan( position ) ) return 0;
    const double frame = std::floor( position );
    if( frame <= static_cast<double>( std::numeric_limits<int>::min() ) ) return std::numeric_limits<int>::min();
    if( frame >= static_cast<double>( std::numeric_limits<int>::max() ) ) return std::numeric_limits<int>::max();
    return static_cast<int>( frame );
}

// advanceDropFrameTick mirrors MainWindow::playbackHandling's drop-frame-mode per-tick position
// update exactly (MainWindow.cpp ~10432-10447): add this tick's frame delta, then either wrap
// back by the loop-range width (loop enabled, the new position reached/passed the range's last
// frame) or clamp to the last frame (loop disabled). cutInValue/cutOutValue are the raw
// spinBoxCutIn/spinBoxCutOut values (1-based), matching the call site's own convention.
//
// BLOCKER (CUDA-PLAYBACK-CONTACT-SHEET-2 round 2): the wrap check fires on the position this
// tick is ABOUT to reach and subtracts before that position is ever returned/presented, so with
// loopEnabled a position of exactly cutOutValue-1 (the range's last frame) can never be
// returned by this function -- proven by the round-2 executable test, not just asserted.
//
// HFR-NATIVE-60FPS-FULLRES-1 r32 (adversary A1 on 2e0a3985): that early wrap breaks the conform promise (every source frame
// is presented in order): conformed 60 -> 24 with Loop on, cut 1..720, 718.8 + 0.24 = 719.04 wrapped to 0.04 and frame 719
// was never requested. \a presentLastFrame (MainWindow passes playbackConformActive()) wraps only once the position is PAST
// the last frame, by the cut's frame count (cutOut - cutIn + 1, the distance the timeline really travels from the last frame
// back to the first), so the last frame is presented before the wrap. With the default (false) the behaviour is unchanged.
//
// HFR-NATIVE-60FPS-FULLRES-1 r33 (hub ruling B1 2026-11-08T21:16:04Z): THE Loop wrap bound of the drop-frame position, the one
// value advanceDropFrameTick wraps at and dropFramePositionInCutRange (MainWindow::normalizePlaybackCutRangeForLoadedClip) keeps
// in range below. The two used separate literals before r33: the engine wrapped at 720 while the normalizer called anything
// above 719 out of range and truncated it to 719, so a conformed Loop with sub-frame ticks never reached the wrap.
inline double dropFrameLoopWrapAt( int cutOutValue, bool presentLastFrame )
{
    const double lastFrame = static_cast<double>( cutOutValue - 1 );
    return presentLastFrame ? lastFrame + 1.0 : lastFrame;
}

inline DropFrameTickResult advanceDropFrameTick(
    double currentPosition, double frameDelta, int cutInValue, int cutOutValue,
    bool loopEnabled, bool presentLastFrame = false )
{
    DropFrameTickResult result;
    const double lastFrame = static_cast<double>( cutOutValue - 1 );
    const double wrapAt = dropFrameLoopWrapAt( cutOutValue, presentLastFrame );
    // PLAYBACK-FPS-METER-MONOTONIC-CLOCK-1: at most kMaxLoopLapsPerTick laps per tick (see the lap branch below).
    constexpr double kMaxLoopLapsPerTick = 1000000.0;
    // r6 (sol r5 S2 on 6aaac7f5): the bound holds from a start already AT or PAST the tick's lap limit too. Such a start kept
    // the base arithmetic, so its laps were the stale distance's own (1100000 + 1 on cut 1..2: 1,100,001 laps, one recorder
    // append each; a +inf start, INT_MAX - 1). r6 iteration 2 (pass 11 A1 on 4c41c80b): it is folded INTO THE CUT, onto its
    // own phase in [wrapAt - width, wrapAt), where the base's laps would have landed it, so the stale distance records no lap
    // at all (folding it onto [wrapAt, wrapAt + width) made 1100000 + 0.192, or + 0, record one), and only the delta can wrap.
    // The fold is taken before the wrap test (pass 11 A2: a negative delta that ended inside the cut skipped it), and the
    // phase comes from exact fmods of the start and of the wrap point, never from a rounded difference (pass 11 A3: 2^54 lost
    // it). The fold is reported as foldedFrames and marks the tick wrapped (the position moved back) with wrapLaps 0 unless the
    // delta crosses wrapAt, so position - before + foldedFrames + wrapWidth * wrapLaps is the advance the tick applied. A +inf
    // start has no phase and folds to the cut's first position.
    // r9 (sol r8 on 4eb1cfd5, DC-06 "a correction of a stale start counted as travelled laps"): the fold covers EVERY start
    // at or past wrapAt, at any distance, not only one at or past the lap limit. A stale start between the wrap point and the
    // limit kept the base arithmetic, so its stale distance was counted as travelled laps: Drop Frame position 100, cut
    // 1..50, Loop, a zero request moved 100 -> 2 with nothing applied and recorded two 49-frame laps (the paint credit read
    // 2 + 98 - 10 = 90 frames). It folds onto its own phase as above (the position lands where the base's laps put it; only
    // the laps change, to the ones the delta itself crosses from the folded start), so wrapLaps counts only laps the applied
    // delta crossed.
    // PLAYBACK-STALE-POSITION-FOLD-CONTRACT-1 r1 (sol r9 B1 + B2 on 4279b9ee), THE CONTRACT: a POSITION CORRECTION is a move of the
    // start that the tick's delta did not make. There are three: (i) the Loop fold above of a start at or past wrapAt; (ii) the
    // Loop fold of a start BELOW the cut's first position wrapAt - width (cutIn - 1: Cut In moved past a playhead still at 0),
    // onto that first position with no phase kept (foldedFrames negative; wrapped stays false and wrapWidth 0 unless the delta
    // itself crosses wrapAt, and its laps are counted from the folded start); (iii) the non-Loop clamp below of a start past the
    // last frame. Each sets corrected and correctedStart. A correction is never painted travel, never max_jump, never a wrap or
    // lap, never consumed source frames and never slip-histogram path advance or deadlines: MainWindow hands it to the paint
    // tracker as a rebase (PlaybackWrapRecorder::noteEngineCorrection, stamped and consumed like a wrap), and feeds
    // correctedStart to every reader of the tick's start. Only what the delta applies FROM the corrected start is travel, as
    // appliedFrames reports. r9 iteration 1 withdrew 76e554e3's below-cut fold because the paint credit took 10 -> 40 as 30
    // frames played; the rebase closes that at the engine -> paint-tracker seam instead. A NaN start fails both comparisons and
    // is not folded; a -inf start folds to the first position. A start inside [wrapAt - width, wrapAt) is unchanged, bit for
    // bit; without Loop nothing is folded (the non-Loop clamp below owns a start past the last frame).
    double start = currentPosition;
    result.correctedStart = currentPosition;
    const int loopWidth = cutOutValue - cutInValue + ( presentLastFrame ? 1 : 0 );
    if( loopEnabled && loopWidth > 0 )
    {
        const double width = static_cast<double>( loopWidth );
        if( currentPosition >= wrapAt )
        {
            double phase = std::fmod( currentPosition, width ) - std::fmod( wrapAt, width );
            if( phase < 0.0 ) phase += width;
            if( !( phase >= 0.0 && phase < width ) ) phase = 0.0;
            start = ( wrapAt - width ) + phase;
            if( !( start < wrapAt ) ) start = wrapAt - width;
            result.foldedFrames = currentPosition - start;
            result.wrapped = true;
            result.wrapWidth = loopWidth;
            result.corrected = true;
            result.correctedStart = start;
        }
        else if( currentPosition < wrapAt - width )
        {
            start = wrapAt - width;   // the cut's first position, no phase kept
            result.foldedFrames = currentPosition - start;   // negative: a forward correction
            result.corrected = true;
            result.correctedStart = start;
        }
    }
    else if( loopEnabled && loopWidth == 0 )
    {
        // PLAYBACK-STALE-POSITION-FOLD-CONTRACT-1 r3 (adversary pass 4 A1 on b30cd3a1): a ONE-FRAME Loop cut (Cut In = Cut Out,
        // conform off: width 0) has no phase to keep, but a start outside its one frame [wrapAt, wrapAt + 1) is still corrected
        // onto that frame (wrapAt = cutIn - 1) before the delta: corrections (i) and (ii) for width 0. The `loopWidth > 0` guard
        // above skipped them, so a playhead at 10 advanced to 10.192 and a stale 100 to 100.192 with a lap. A start inside the
        // frame is not corrected (and, iteration 1, no tick on a zero-width cut laps: see the lap branch below); a NaN start
        // fails both comparisons and is not corrected; +-inf are corrected onto the frame.
        if( currentPosition < wrapAt || currentPosition >= wrapAt + 1.0 )
        {
            start = wrapAt;
            result.foldedFrames = currentPosition - start;
            result.corrected = true;
            result.correctedStart = start;
        }
    }
    result.position = start + frameDelta;
    // r8 iteration 1 (pass 14 A1): the applied advance, never recovered from the stale endpoints. r8 iteration 2 (pass 15 A1
    // on 437108e0): it is the move the position really made from the (folded) start, not the delta: a conform residue of
    // 1.7763568394002505e-15 leaves 1024 at 1024 and applied nothing. Under Loop the start is below wrapAt here (r9: every
    // start at or past it was folded above), so this subtraction is never 1100000 away from a stale start past the cut.
    double applied = result.position - start;
    // r3 iteration 2 (adversary pass 7 A2 on 506b35d4): a zero-width Loop cut HOLDS its one source frame. It has no room to
    // advance into and no lap to wrap by, so the delta is dropped: a cut edited to 41..41 under a playhead at 10 with three frames
    // granted went 10 -> 40 -> 43, past a 41-frame clip's last frame, and credited three frames of source, trace and histogram
    // travel. The tick applies nothing (a NaN start stays NaN, as the base's).
    if( loopEnabled && loopWidth == 0 )
    {
        result.position = start;
        applied = 0.0;
    }
    // r3 iteration 1 (adversary pass 6 A1 on f8d80862): a zero-width Loop cut has no lap. A zero-width lap moves nothing back,
    // so it was never a wrap: the base recorded one per tick from the cut's one frame (DROP-FRAME-ZERO-WIDTH-LOOP-STALE-LAP-1),
    // and r3's correction onto that frame turned a 10 + 0 tick, which applies nothing, into one. Every other width is unchanged.
    if( loopEnabled && loopWidth != 0 && result.position >= wrapAt )
    {
        result.wrapWidth = cutOutValue - cutInValue + ( presentLastFrame ? 1 : 0 );
        // r33 (adversary A1 on e0947e37): wrap by as many whole laps as the applied delta crossed, so the position lands back
        // in [wrapAt - wrapWidth, wrapAt), inside the cut (Cut 101..102 conformed, 100.25 + 4 applied: two laps, 100.25; one
        // subtraction left 102.25, past the cut's last frame 101). A single lap subtracts exactly as before (1.0 * w == w).
        const double width = static_cast<double>( result.wrapWidth );
        double laps = 1.0;
        if( width > 0.0 )
        {
            // PLAYBACK-FPS-METER-MONOTONIC-CLOCK-1 r4 (adversary pass 5 A1 on b70f718d): at most kMaxLoopLapsPerTick laps from ANY
            // start. MainWindow records every lap (PlaybackWrapRecorder::noteEngineWrap, one append each), and the frame bound on the
            // request (playback_fps_meter::kMaxTickFrames) cannot see a stale start: the normalizer clamps a stale position to the
            // clip, not the cut, so 20 on cut 1..2 plus 999,990 frames made 1,000,010 laps. Only the DELTA is cut (iteration 2,
            // pass 7 A2 on 7a0f5a1c: cutting the position made a negative advance from a far stale start): a tick that would wrap
            // more stops at the last position of the 1e6th lap (the rest of the delta is dropped, as a skipped backlog is), so
            // position - before + wrapWidth * wrapLaps is still the advance it made. A start already at or past the limit no longer
            // keeps the base arithmetic (r6, sol r5 S2: its laps were the stale start's own, unbounded); it was folded into the cut
            // above, so the bound holds from ANY start, that one included. Every tick of up to that many laps from a start inside
            // the cut is unchanged, bit for bit (r9: every start at or past wrapAt is folded first; r1: so is one below the cut's
            // first position). An infinite delta stops there too.
            // r5 (pass 8 A1 on c37d6fd5): it stops at the LAST position below lapLimit (one double step under it), not at the
            // lap's first position lapLimit - width, so the clipped tick keeps all the room the bound allows (r9: only a start
            // below wrapAt reaches here; 1.5 + 2000001 conformed on cut 1..2 advances to just below wrapAt, 1e6 laps).
            const double lapLimit = wrapAt + kMaxLoopLapsPerTick * width;   // laps <= kMaxLoopLapsPerTick iff position < lapLimit
            // the start is below lapLimit here: under Loop it is below wrapAt (r9 fold above), before the delta
            if( result.position >= lapLimit && start < lapLimit )
            {
                result.position = std::max( start, std::nextafter( lapLimit, -HUGE_VAL ) );
                applied = result.position - start;   // the delta the bound kept
            }
            laps = std::floor( ( result.position - wrapAt ) / width ) + 1.0;
            laps = std::min( std::max( laps, 1.0 ), static_cast<double>( std::numeric_limits<int>::max() - 1 ) );
            // the division's rounding: never one lap too many, never one too few
            if( laps > 1.0 && result.position - ( laps - 1.0 ) * width < wrapAt ) laps -= 1.0;
            if( result.position - laps * width >= wrapAt ) laps += 1.0;
        }
        result.position -= laps * width;
        result.wrapLaps = static_cast<int>( laps );
        result.wrapped = true;
    }
    else if( !loopEnabled && result.position >= lastFrame )
    {
        // r8 (sol r7): a start already past the last frame is corrected back onto it, not advanced (clampedFrames above)
        if( start > lastFrame )
        {
            result.clampedFrames = start - lastFrame;
            result.corrected = true;   // PLAYBACK-STALE-POSITION-FOLD-CONTRACT-1 r1: correction (iii)
            result.correctedStart = lastFrame;
        }
        applied = start < lastFrame ? lastFrame - start : 0.0;   // the travel to the last frame, none from past it
        result.position = lastFrame;
    }
    result.appliedFrames = std::isnan( result.position ) ? result.position : applied;
    return result;
}

// r33 B1: whether the drop-frame position (m_newPosDropMode) is inside the normalized cut \a range. Below the cut's first frame
// it is out. With \a presentLastFrame (MainWindow passes playbackConformActive(), as it does to advanceDropFrameTick) a position
// in [last, dropFrameLoopWrapAt) is IN range: the conformed engine holds the last frame there and its fraction is the sub-frame
// phase toward the wrap. Without it the engine never leaves a position past the last frame (the Loop wrap fires on reaching it,
// the non-Loop clamp holds it), so past the last frame is out, as before r33. Not a number is out. An invalid range has no
// in-range position.
inline bool dropFramePositionInCutRange( double position, const CutRange & range, bool presentLastFrame )
{
    if( !range.valid ) return false;
    if( !( position >= static_cast<double>( firstFrameIndex( range ) ) ) ) return false;
    if( presentLastFrame ) return position < dropFrameLoopWrapAt( range.cutOut, true );
    return position <= static_cast<double>( lastFrameIndex( range ) );
}

// r33 B1: the drop-frame position MainWindow::normalizePlaybackCutRangeForLoadedClip keeps. In range (above): returned unchanged,
// bit for bit, fraction kept. Out of range: the genuine repair the normalizer always made, the integer part clamped to the clip
// (clampFrameIndex), kept as it was; a position too large for an int is clamped before the cast, and not a number repairs to the
// cut's first frame. \a outOfRange reports which case applied (the normalizer's repair log and early return key off it).
inline double normalizeDropFramePosition( double position, const CutRange & range, int totalFrames, bool presentLastFrame,
                                          bool *outOfRange = nullptr )
{
    const bool out = !dropFramePositionInCutRange( position, range, presentLastFrame );
    if( outOfRange ) *outOfRange = out;
    if( !out ) return position;
    if( std::isnan( position ) ) return static_cast<double>( clampFrameIndex( firstFrameIndex( range ), totalFrames ) );
    const double top = static_cast<double>( std::max( totalFrames, 1 ) - 1 );
    const double bounded = std::max( 0.0, std::min( position, top ) );
    const int repairedFrame = clampFrameIndex( static_cast<int>( bounded ), totalFrames );
    // PLAYBACK-FPS-METER-MONOTONIC-CLOCK-1-R10-OUTER-BRANCH-RESIDUE-1 r1 (adversary pass 10 A1 on 87a6d64b): a position ABOVE the
    // cut that is still inside the clip keeps its fraction. advanceDropFrameTick corrects it (the Loop fold onto its own phase in
    // the cut, or the non-Loop clamp onto the last frame), and the fold reads the phase, fraction included: a stale 100.9 with Cut
    // Out lowered to 50 (Cut In 1) truncated to 100 folded onto 2 where its phase is 2.9. That is now the dispatch of every Drop
    // Frame Loop tick (the outer last-frame branch no longer takes one). Outside the clip and below the cut the repair is unchanged.
    // r2 (adversary pass 11 A1 on 6ff14cd4): "inside the clip" is the clip's whole last source frame, [top, top + 1), not
    // position <= top. A stale 199.5 on a 200-frame 60 fps clip conformed to 25 fps, Cut Out lowered to 50 (Cut In 1), was
    // clipped to 199, so the Loop fold lost the half frame of phase: a 0.6 grant ended at 49.6 with no lap where the phase-kept
    // start laps once to about 0.1.
    if( position > static_cast<double>( lastFrameIndex( range ) ) && position < top + 1.0
     && static_cast<double>( repairedFrame ) == std::floor( position ) )
        return position;
    return static_cast<double>( repairedFrame );
}

// HFR-NATIVE-60FPS-FULLRES-1 r32 fix iteration 2 (adversary A1 + A2 on 03850f7b): whether MainWindow::playbackHandling's outer
// "on the last frame" branch (a whole-frame grantLoopWrap, then setValue(cut-in), whose slider signal resets m_newPosDropMode to
// the integer cut-in) handles this tick. With presentLastFrame the conformed drop-frame engine now reaches the cut's last frame,
// so that branch would take the Loop wrap from it: without the conform presentation gate (A1: an unpainted 719 is replaced by
// 0) and discarding the sub-frame phase plus one extra whole credit per lap (A2: a two-frame cut played at about 22.3 fps).
// Under conform with Drop Frame and Loop, a playhead exactly on the last frame is the drop-frame engine's: advanceDropFrameTick
// wraps once the position is past it, phase kept, through conformDropFrameDelta's gate. A playhead PAST the last frame (Cut Out
// moved below it) still goes to cut-in through the outer branch, as does every non-conform, non-drop or non-loop tick.
//
// PLAYBACK-FPS-METER-MONOTONIC-CLOCK-1-R10-OUTER-BRANCH-RESIDUE-1 r1 (sol r10 blocker on 9c454dd6, pass8-A1 / pass9-A1): EVERY
// Drop Frame Loop tick is the drop-frame engine's, at any conform state and from any playhead. The outer branch booked a playhead
// at or past the wrap point as one Loop lap of loopWrapWidth(slider, cut-in), plus one trace frame, and landed on cut-in. That
// bypassed advanceDropFrameTick's correction contract (the r1 note above it). With Cut In 1 and Cut Out lowered to 50 under a
// playhead at 100, it booked a width-101 lap where the contract rebases to 2, the start's phase in the cut, and counts only the
// travel from there. On a terminal one-frame cut (1000..1000, slider 999) it booked a width-1 lap and a trace frame while the
// picture held. advanceDropFrameTick corrects such a start (folds it onto its phase, or holds a zero-width cut's one frame) and
// MainWindow hands the correction to the paint tracker as a rebase. Normal (whole-frame) mode has no drop-frame correction
// contract and keeps the outer branch. So does Loop off, which stops playback on the last frame. Both are unchanged.
inline bool outerLastFrameBranchHandlesTick( int sliderValue, int cutOutValue, bool dropFrameMode, bool loopEnabled,
                                             bool conformActive )
{
    (void)conformActive;   // r1: the Drop Frame Loop exclusion below no longer depends on conform
    if( sliderValue < cutOutValue - 1 ) return false;
    if( dropFrameMode && loopEnabled ) return false;
    return true;
}

// HFR-NATIVE-60FPS-FULLRES-1 r24 (key3 B1 M-HFR-CONFORM-SKIP, hub ruling 2026-11-07): the frame delta a drop-frame tick
// applies, given the share \a grantedFrames the pace guard granted it at \a currentPosition (m_newPosDropMode).
//
// The conform promise is that on a quiet host every source frame is presented in order: an integer jump of exactly 1.
// Drop Frame Mode keeps the position fractional, so a tick granted 1.2 frames or more from x.8 crossed two integers and
// presented N -> N + 2 (sol r23: 1152.8 + 1.584 = 1154.384, 1152 -> 1154) although the tick owed less than one whole
// period beyond the frame it presents. Under conform the catch-up therefore advances by WHOLE frames: such a tick
// presents the next frame (keeping the sub-frame phase), and the whole frames it would have skipped become a DEBT the
// stateful form below carries and repays on the following ticks, one presented frame per tick (r24 adversary A1 on
// 9b900412: dropping them instead lost a frame of time per late tick, 22.696 source fps). The documented drop-frame skip
// after a REAL stall stays, but a real stall is a BACKLOG the renderer cannot repay, not one long tick: r26 (receipt
// ecca9f02, a QUIET leg) showed ONE GUI-late tick of 125.899 ms granted about 3 frames, which r24 treated as a stall
// (a grant of 2 or more, the retired kConformStallDebtFrames rule) and skipped (conformMaxJump 2). Under conform every
// grant, however large, now presents the next frame and carries the rest as debt; only a backlog above
// kConformMaxDebtFrames is skipped (stall evidence, never a conform PASS).
//
// Without conform, and for every tick that crosses at most one integer, the grant is returned unchanged, bit for bit:
// non-conform drop-frame behaviour is byte-identical, and so is every ordinary conformed tick that carries no debt.
// The most debt carried. r25 adversary A1 on 205b54cc: a cap of 2 DISCARDED the granted frames above it, so a burst of
// sub-stall late ticks (six 66 ms ticks every 48, each granted 1.584 < 2) lost time and played at 21.948 source fps. A
// burst like that reaches about 4 frames of backlog; up to this cap the backlog is carried and every frame is shown. Above
// it the renderer is not keeping up, and the frames beyond the cap are SKIPPED on that tick (the documented drop-frame
// catch-up, stall evidence), never dropped from the timeline: the position always travels exactly what the guard granted.
inline constexpr double kConformMaxDebtFrames = 8.0;

// The whole-frame landing of a conformed tick that asks for \a wantedFrames from \a currentPosition: unchanged when it crosses
// at most one integer, else the next frame with the landing's phase. No stall rule (the callers apply it to the GRANT).
inline double conformWholeFrameDelta( double currentPosition, double wantedFrames )
{
    const double grantedFrames = wantedFrames;
    // the slider presents the integer part (setValue of an int; the position is never negative)
    const double presentedFrame = std::floor( currentPosition );
    const double landing = currentPosition + grantedFrames;
    if( std::floor( landing ) - presentedFrame <= 1.0 ) return grantedFrames;
    // Present presentedFrame + 1, keeping the landing's phase. A phase within a hair of 1 is dropped too, so the source
    // counter (floor + 1e-9) and the slider (truncation) always agree that exactly one frame advanced.
    double phase = landing - std::floor( landing );
    if( !( phase < 1.0 - 1e-6 ) ) phase = 0.0;
    const double nextFrame = presentedFrame + 1.0;
    double delta = ( nextFrame + phase ) - currentPosition;
    // the caller adds the delta back (advanceDropFrameTick): never let rounding land it a hair short of the next frame
    while( currentPosition + delta < nextFrame ) delta = std::nextafter( delta, grantedFrames );
    return delta;
}

// The stateful form MainWindow uses: \a debtFrames (m_conformDropDebtFrames) carries the whole frames a held tick did not
// present; each later conformed tick asks for its grant plus that debt and still lands at most one integer on, so the debt is
// repaid one presented frame per tick and the source pace stays the guard's. Cleared without conform. At most
// kConformMaxDebtFrames is carried; a backlog above it is skipped on this tick, never discarded (r25 adversary A1), so the
// position plus the carried debt always equals the position plus everything granted. r26: a single long tick (a grant of
// 2 or more on its own) is no longer skipped by itself; it is carried like any other backlog, so a lone
// GUI-late tick on a quiet host presents the next frame, and only the part of a backlog above the cap is skipped.
//
// r27 (adversary A1 on be20bc59): repayment is gated on PRESENTATION, not on ticks. \a targetPresented says whether the
// engine's current target, floor(\a currentPosition), has been presented (MainWindow: m_lastPresentedPlaybackFrame). Repaying
// one integer per 8 ms tick outran the renderer: from 100.8 with a debt of 2 the engine reached 101.992 and then 102.184
// before 101's queued present landed, so 101 was pruned and the presented frames went 100 -> 102. While the target is not
// presented a conformed tick repays nothing and never crosses an integer: a grant that would cross is carried as debt
// (position + debt still equals position + everything granted), and only a backlog above the cap is skipped. A tick that
// crosses no integer is the grant unchanged, presented or not. With the default (true) the r26 behaviour is unchanged.
inline double conformDropFrameDelta( double currentPosition, double grantedFrames, bool conformActive, double & debtFrames,
                                     bool targetPresented = true )
{
    if( !conformActive ) { debtFrames = 0.0; return grantedFrames; }
    if( !( grantedFrames > 0.0 ) || !( currentPosition >= 0.0 ) ) return grantedFrames;
    if( !targetPresented )
    {
        if( std::floor( currentPosition + grantedFrames ) <= std::floor( currentPosition ) ) return grantedFrames;
        // hold the unpresented target: the whole grant is carried, and only a backlog above the cap is skipped now
        const double debt = ( debtFrames > 0.0 ? debtFrames : 0.0 ) + grantedFrames;
        if( debt > kConformMaxDebtFrames )
        {
            debtFrames = kConformMaxDebtFrames;
            return debt - kConformMaxDebtFrames;
        }
        debtFrames = debt;
        return 0.0;
    }
    const double wanted = debtFrames > 0.0 ? grantedFrames + debtFrames : grantedFrames;
    const double delta = conformWholeFrameDelta( currentPosition, wanted );
    double debt = ( currentPosition + wanted ) - ( currentPosition + delta );
    if( !( debt > 1e-9 ) ) debt = 0.0;
    if( debt > kConformMaxDebtFrames )
    {
        // the renderer is not keeping up: skip the frames beyond the cap now instead of losing them
        debtFrames = kConformMaxDebtFrames;
        return delta + ( debt - kConformMaxDebtFrames );
    }
    debtFrames = debt;
    return delta;
}

// r27 fix iteration 1 (adversary A1 on d98be193): the targetPresented input of conformDropFrameDelta. \a lastPresentedFrame
// is m_lastPresentedPlaybackFrame, \a position is m_newPosDropMode, and \a presentOutstanding says whether a present of the
// current target is still coming (a render in flight for it, or a lookahead request or slot for it in the active generation).
// The engine is held only while that present is outstanding. invalidatePlaybackPrepForDisplayChange clears the last presented
// frame to -1 (Drop Frame toggle, display change, Play), and timerFrameEvent never re-draws the frame it last drew, so with an
// idle renderer no present is coming: d98be193 held such a target until the debt cap (376 ms, debt 8). Nothing outstanding
// means nothing to wait for, so the gate is open, as it was before r27.
inline bool conformTargetPresented( long long lastPresentedFrame, double position, bool presentOutstanding )
{
    return lastPresentedFrame == static_cast<long long>( position ) || !presentOutstanding;
}

// HFR-NATIVE-60FPS-FULLRES-1 r28 fix iteration 1 (adversary A1 on e052947c): a frame finishPresentedFrame handed to a GL surface is
// on screen only once that surface's paintGL() has drawn it (the GL window's requestUpdate and the viewport's update() defer the
// paint, and a later submission before it supersedes the frame). \a submittedUnpainted: a surface holds this frame's serial
// unpainted (GpuDisplayWindow::paintPendingForSerialIfActive, GpuDisplayViewport::paintPendingForSerial). The wait is bounded:
// a surface that does not paint within kConformPaintWaitMs (hidden, not exposed) owes nothing the engine can wait for.
constexpr double kConformPaintWaitMs = 100.0;
inline bool conformDisplayPaintPending( bool submittedUnpainted, double sinceSubmitMs )
{
    return submittedUnpainted && sinceSubmitMs < kConformPaintWaitMs;
}

// HFR-NATIVE-60FPS-FULLRES-1 r28 (CoS B1 on c4efe7e3): the targetPresented input MainWindow passes, from the frame drawFrameReady
// accepted (\a acceptedFrame, m_lastPresentedPlaybackFrame), the frame last put on screen (\a displayedFrame,
// m_lastDisplayedPlaybackFrame), whether the accepted frame's present is still to come (\a acceptedPresentPending: drawFrameReady
// has not dispatched it yet, or the non-inline prep queue still holds it) and whether the renderer still owes the target
// (\a rendererOutstanding: MainWindow::conformTargetPresentOutstanding).
inline bool conformTargetShown( long long acceptedFrame, long long displayedFrame, double position, bool acceptedPresentPending,
                                bool rendererOutstanding )
{
    // Keyed off the DISPLAYED frame: an accepted frame is not on screen yet. Its present is outstanding while it is pending;
    // once nothing for it is pending (it was dropped without a display) nothing is coming, and nothing holds (d98be193 A1).
    // A target not yet accepted is owed by the renderer, as in r27.
    const long long target = static_cast<long long>( position );
    const bool outstanding = displayedFrame == target ? false
                           : acceptedFrame == target  ? acceptedPresentPending
                                                      : rendererOutstanding;
    return conformTargetPresented( displayedFrame, position, outstanding );
}

// The single-tick form (no debt carried in or out): the same delta for a tick that carries no debt.
inline double conformDropFrameDelta( double currentPosition, double grantedFrames, bool conformActive )
{
    double debt = 0.0;
    return conformDropFrameDelta( currentPosition, grantedFrames, conformActive, debt );
}

// HFR-NATIVE-60FPS-FULLRES-1 r21 fix iteration 1 (adversary A1 on 43db3021): the width a NON-drop Loop wrap is credited
// (PlaybackWrapRecorder::noteEngineWrap). MainWindow::playbackHandling wraps once the playhead is at or past the cut's last frame
// and moves it from fromFrame back to cutInFrame in ONE granted frame, so the width is the distance moved back plus that frame.
// From the cut's last frame that is the cut width (cut 0..7: 7 -> 0 is 8, credited 0 + 8 - 7 = 1). When Cut Out was moved below
// the playhead first it is still one frame (7, Cut Out 8 -> 4, then 7 -> 0: 8), where the current cut width 4 credited
// 0 + 4 - 7 < 0, nothing. DropFrameTickResult::wrapWidth is the drop-frame engine's equivalent.
inline int loopWrapWidth( int fromFrame, int cutInFrame )
{
    return fromFrame - cutInFrame + 1;
}

// isContactSheetLoopWrapTransition decides whether a presented-frame transition from
// lastPresentedFrame to displayFrame (both 0-based) is a genuine Loop wrap (cutOut back to
// cutIn) rather than an external backward scrub or a stress seek landing on an arbitrary
// earlier frame. A real wrap only ever jumps back by (close to) the whole loop-range width:
// exactly cutOutFrame-cutInFrame frames for the non-drop-mode path (MainWindow.cpp
// ~10365-10394, goto cutIn), or that width minus at most one tick's drop-frame overshoot for
// the drop-frame path (advanceDropFrameTick above). cutInFrame/cutOutFrame are 0-based
// (spinBoxCutIn/spinBoxCutOut value() - 1), matching m_playbackSmokeLastPresentedFrame's own
// convention.
//
// HARDENING (CUDA-PLAYBACK-CONTACT-SHEET-2 round 2, LOOP-WRAP-QUALIFICATION): a bare
// "displayFrame < lastPresentedFrame" test (the pre-round-2 logic) also fires for a backward
// scrub during a NON-looping session, or any stress seek to an arbitrary earlier frame -- this
// requires Loop to be active and the jump to be consistent with an actual wrap.
inline bool isContactSheetLoopWrapTransition(
    bool loopActive, int cutInFrame, int cutOutFrame,
    int lastPresentedFrame, int displayFrame )
{
    if( !loopActive ) return false;
    const int loopWidth = cutOutFrame - cutInFrame;
    if( loopWidth <= 0 ) return false;
    const int backwardJump = lastPresentedFrame - displayFrame;
    if( backwardJump <= 0 ) return false;
    // Generous tolerance for the drop-frame path's per-tick overshoot (the amount by which a
    // tick's pre-wrap position could exceed cutOutFrame-1 before being subtracted back down);
    // far smaller than any realistic loop-range width, so an unrelated backward scrub to an
    // arbitrary earlier position essentially never satisfies this by coincidence.
    const int kOvershootToleranceFrames = 8;
    return backwardJump >= loopWidth - kOvershootToleranceFrames;
}

// PLAYBACK-FPS-METER-MONOTONIC-CLOCK-1-R10-OUTER-BRANCH-RESIDUE-1 r2 (adversary pass 11 A2 on 6ff14cd4): the presented-frame
// heuristic's decision for a presentation that crossed \a correctionsCrossed engine POSITION CORRECTIONS (the stamped count
// notePlaybackSmokePresentedFrame computes for the paint hand-off). Every Drop Frame Loop tick is now the engine's, so a stale
// playhead past an edited Cut Out is folded onto its phase (100 -> 2 on cut 1..50) as a correction, never a wrap. That backward
// jump of 98 passed the heuristic (98 >= 49 - 8), which set inferredWrap and m_playbackSmokeWrapped: wrapped=1 with wrap_count=0
// and a contact-sheet span of the whole cut. A presentation that lands a correction is explained by it. The drop-frame engine
// that made the correction counts its own wraps (noteEngineWrap, authoritative), so suppressing the second signal here never
// hides one. Without a crossed correction the decision is isContactSheetLoopWrapTransition's, unchanged.
inline bool presentedTransitionInfersLoopWrap(
    bool loopActive, int cutInFrame, int cutOutFrame,
    int lastPresentedFrame, int displayFrame, int correctionsCrossed )
{
    if( correctionsCrossed > 0 ) return false;
    return isContactSheetLoopWrapTransition( loopActive, cutInFrame, cutOutFrame, lastPresentedFrame, displayFrame );
}

// PlaybackWrapRecorder -- PLAYBACK-CLIP-LENGTH-ENFORCE-1 round 2 (sol BLOCKER 4), widened in ENFORCE-2: the
// runtime backstop against a looped or replayed clip. The AUTHORITATIVE wrap signal is noteEngineWrap(), called
// from the engine's own wrap branches in MainWindow::playbackHandling (the Loop branch that jumps the slider
// back to cutIn, and advanceDropFrameTick's `wrapped` result). ENFORCE-2 adds the two NON-Loop ways the same
// footage plays again: noteJumpToFirst() (Play pressed on the last frame jumps to the first frame, in
// on_actionPlay_triggered) and noteRestart() (any Play start after the first in the process). The
// presented-frame heuristic (noteInferredWrap(), from isContactSheetLoopWrapTransition) stays only as a SECOND
// signal: it misses a genuine wrap whenever dropped frames near the boundary make the last presented frame lie
// more than 8 frames short of the range end (e.g. 700 -> 0 over a 0..719 range jumps back by 700, under the 711
// threshold). wrapped() is true if ANY of them fired, so a replay can never escape on the strength of one
// signal alone; replayCount() is the figure the summary reports as wrap_count.
struct PlaybackWrapRecorder
{
    int engineWraps = 0;
    // HFR-NATIVE-60FPS-FULLRES-1 r20 (adversary A1 on ce603f37): each engine wrap's cut width when it was made. The cut can
    // change before the wrap's landing is presented (cut 1..8, 7 -> wrap -> 0, Cut Out 16 first), so the landing cannot
    // read the current one: 0 + 16 - 7 = 9 credited where the loop it crossed makes 0 + 8 - 7 = 1.
    std::vector<int> engineWrapWidths;
    int jumpToFirstCount = 0;
    int restartCount = 0;
    bool inferredWrap = false;

    // r33 (adversary A1 on e0947e37): \a laps wraps of \a cutWidth each (a drop-frame tick that crossed more than one lap).
    void noteEngineWrap( int cutWidth = 0, int laps = 1 )
    {
        for( int lap = 0; lap < laps; ++lap ) { ++engineWraps; engineWrapWidths.push_back( cutWidth ); }
    }
    // The total cut width of `count` wraps from wrap number `firstWrap` (0-based, as engineWraps counts them).
    int64_t engineWrapsWidth( int firstWrap, int count ) const
    {
        int64_t width = 0;
        for( int i = firstWrap; i < firstWrap + count && i < static_cast<int>( engineWrapWidths.size() ); ++i )
            width += engineWrapWidths[static_cast<size_t>( i )];
        return width;
    }
    void noteJumpToFirst() { ++jumpToFirstCount; }
    void noteRestart() { ++restartCount; }
    void noteInferredWrap() { inferredWrap = true; }
    int replayCount() const { return engineWraps + jumpToFirstCount + restartCount; }
    bool wrapped() const { return replayCount() > 0 || inferredWrap; }

    // PLAYBACK-STALE-POSITION-FOLD-CONTRACT-1 r1: a POSITION CORRECTION the engine made (DropFrameTickResult::corrected), counted and
    // stamped like a wrap (RenderFrameThread's engineCorrectionsAtRequest, presentationLoopWraps), so the presentation that lands on
    // it rebases the paint tracker to rebaseFrame instead of crediting the move. wrapsBefore is engineWraps when it was made: only
    // wraps from that index on are travel after it. A correction is not a replay: replayCount() and wrapped() never read it.
    struct EngineCorrection { int rebaseFrame; int wrapsBefore; };
    int engineCorrections = 0;
    std::vector<EngineCorrection> engineCorrectionRecords;
    void noteEngineCorrection( int rebaseFrame )
    {
        engineCorrectionRecords.push_back( { rebaseFrame, engineWraps } );
        ++engineCorrections;
    }
};

// r1: what notePlaybackSmokePresentedFrame hands the paint ledger for a presentation that crossed \a wrapsCrossed wraps from
// wrap \a wrapsBefore and \a correctionsCrossed corrections from correction \a correctionsBefore.
struct PaintCreditHandOff
{
    bool rebase = false;
    int rebaseFrame = 0;
    int64_t wrapsWidth = 0;   // the crossed wraps' width; with a rebase, only those made after the last crossed correction
    int wrapsAfterRebase = 0; // r2 (r1 adversary pass 2 A1): with a rebase, how many crossed wraps the engine made after that correction
};
inline PaintCreditHandOff paintCreditHandOff( const PlaybackWrapRecorder & recorder, int wrapsBefore, int wrapsCrossed,
                                              int correctionsBefore, int correctionsCrossed )
{
    PaintCreditHandOff handOff;
    handOff.wrapsWidth = recorder.engineWrapsWidth( wrapsBefore, wrapsCrossed );
    const int last = correctionsBefore + correctionsCrossed - 1;   // the last correction this presentation crossed
    if( correctionsCrossed <= 0 || last < 0 || last >= static_cast<int>( recorder.engineCorrectionRecords.size() ) )
        return handOff;
    const PlaybackWrapRecorder::EngineCorrection &correction = recorder.engineCorrectionRecords[static_cast<size_t>( last )];
    handOff.rebase = true;
    handOff.rebaseFrame = correction.rebaseFrame;
    // only the crossed wraps the engine made after that correction are travel from its rebase frame
    const int from = std::max( wrapsBefore, correction.wrapsBefore );
    const int end = wrapsBefore + wrapsCrossed;
    handOff.wrapsWidth = end > from ? recorder.engineWrapsWidth( from, end - from ) : 0;
    handOff.wrapsAfterRebase = end > from ? end - from : 0;   // r2: the landing's lap after the rebase (the slip histogram's wrap)
    return handOff;
}

// ---------------------------------------------------------------------------------------------------------
// PLAYBACK-CLIP-LENGTH-ENFORCE-2 (owner rule 2026-09-30): THE APP IS THE GATE.
//
// No programmatic Play (autoplay hook, profile exercise modes, GUI-smoke measured Play, ...) may start unless
// the footage that Play would actually cover -- from the CURRENT position to the receipt's cut-out -- is at
// least minPlayWindowSeconds( native fps ) AND at least the window the caller asked for; and the process admits
// only ONE programmatic Play (a restart, re-Play, stress switch or contact-sheet replay is refused, never re-gated).
// Pressing Play on the last frame jumps to the first frame (on_actionPlay_triggered), which the position-aware
// window covers: from the last frame the window is one frame, so it is refused.
//
// PLAYBACK-CLIP-LENGTH-HFR-10S-1 (owner amendment 2026-10-15: "Amend rule so that hfr 60fps clips are allowed to be
// 10 seconds"): the floor is a function of the clip's NATIVE fps -- 10 s for a high-frame-rate clip (native fps >= 50:
// 50, 59.94, 60), 20 s for every other clip, and 20 s whenever the fps is unknown (fail closed, never 10). Seconds are
// SOURCE seconds at the native fps, so a conformed play of an HFR clip still has to advance ceil(10 x native fps)
// source frames. minPlayWindowSeconds() is the ONE derivation every gate below uses; nothing else spells the floor.
// ---------------------------------------------------------------------------------------------------------
constexpr double kStandardMinPlayWindowSeconds = 20.0;
constexpr double kHfrMinPlayWindowSeconds = 10.0;
constexpr double kHfrNativeFpsThreshold = 50.0;
// Where the clip is not open yet (argument parsing), only what NO clip could admit is refused: the lowest floor any
// clip has. The clip's own floor is applied by the gate once the clip is open.
constexpr double kLowestMinPlayWindowSeconds = kHfrMinPlayWindowSeconds;

inline bool isHighFrameRate( double nativeFps )
{
    return std::isfinite( nativeFps ) && nativeFps >= kHfrNativeFpsThreshold;
}
inline double minPlayWindowSeconds( double nativeFps )
{
    return isHighFrameRate( nativeFps ) ? kHfrMinPlayWindowSeconds : kStandardMinPlayWindowSeconds;
}
// The same floor in the milliseconds the wait loops count.
inline int minPlayWindowMs( double nativeFps )
{
    return static_cast<int>( std::lround( minPlayWindowSeconds( nativeFps ) * 1000.0 ) );
}

// ENFORCE-2 round 2 (hub ruling): the window the caller REQUESTS -- the time its own stop timer / exercise loop
// lets Play run -- must itself reach the floor; having 20 s of footage available is not enough. Every
// automation mode that ends Play on its own clock asks for the window it will really hold.
//
// smokePlayRequestSeconds: the GUI smoke's Play ends at the SOONER of its --seconds timeout and its
// --presented-frames target (N / fps), so that is the window it requests. Unknown fps with a target fails
// closed to 0 s, which the floor refuses. The timeout keeps its pre-existing 100 ms minimum.
inline double smokePlayRequestSeconds( int durationMs, int targetPresentedFrames, double fps )
{
    const double timeoutSeconds = std::max( 100, durationMs ) / 1000.0;
    if( targetPresentedFrames <= 0 ) return timeoutSeconds;
    if( !( fps > 0.0 ) ) return 0.0;
    return std::min( timeoutSeconds, static_cast<double>( targetPresentedFrames ) / fps );
}

// The lifecycle stress switch STOPS Play on the first clip, so it may only happen once Play has run the floor
// (floorSeconds: minPlayWindowSeconds( native fps ), or kLowestMinPlayWindowSeconds before the clip is open).
inline bool stressSwitchReachesFloor( int switchAtMs, double floorSeconds )
{
    return switchAtMs >= std::lround( floorSeconds * 1000.0 );
}

// GUI-SMOKE-ARG-RANGE-OVERFLOW-1 (#881 pass 6 A7): main.cpp stores --seconds as GuiPlaybackSmokeOptions::durationMs, an int,
// by qRound( seconds * 1000.0 ), which converts ms + copysign( 0.5, ms ) to int. That conversion is defined only when the value
// lies strictly inside ( INT_MIN - 1, INT_MAX + 1 ): --seconds 2147483.648 gave 2147483648. True exactly when it is (the same
// sum qRound forms); false for NaN and +-inf. main.cpp refuses a false (exit 2) and still calls qRound for a true.
inline bool smokeSecondsFitDurationMs( double seconds )
{
    const double product = seconds * 1000.0;                             // the value main.cpp hands to qRound
    const double rounded = product + std::copysign( 0.5, product );      // qRound's own sum, before its int conversion
    constexpr double kIntMaxPlusOne = static_cast<double>( std::numeric_limits<int>::max() ) + 1.0;
    constexpr double kIntMinMinusOne = static_cast<double>( std::numeric_limits<int>::min() ) - 1.0;
    return rounded < kIntMaxPlusOne && rounded > kIntMinMinusOne;
}

// ---------------------------------------------------------------------------------------------------------
// PLAYBACK-CLIP-LENGTH-ENFORCE-3 (owner rule 2026-10-01): "20 s of real footage" is a SOURCE-FRAME quantity.
//
// ENFORCE-2 measured "20 s" three different ways: admission with the clip's native fps, the engine with
// getFramerate() (a persisted fpsOverride changes it), and every automation STOP with a wall clock. With
// fpsOverride=12 on a 24 fps clip a run stopped after 20 s of wall clock having covered ~10 s of footage.
// Now the engine COUNTS the distinct source frames it has advanced (SourceFrameAdvanceCounter, fed from the
// engine tick), admission demands a window holding ceil(20 x native fps) of them that the engine can consume at
// its REAL pace, and every automation stop waits for the count (evaluatePlayStop). A wall clock survives only
// as a safety net whose expiry is a typed FAILURE, never a pass. Wrap / backward steps are never counted.
// ---------------------------------------------------------------------------------------------------------

// ceil(seconds x fps): the number of source frames that make `seconds` of footage. 0 for an unknown fps or
// window, which can never be "reached" (fail closed).
inline int64_t requiredSourceFrames( double nativeFps, double footageSpan )
{
    if( !( nativeFps > 0.0 ) || !( footageSpan > 0.0 ) ) return 0;
    return static_cast<int64_t>( std::ceil( footageSpan * nativeFps - 1e-9 ) );
}

// SourceFrameAdvanceCounter -- monotonic, process-cumulative (the FIRST Play start arms it; a later start never
// restarts it, so a replay cannot launder the count). consumed() is the number of DISTINCT source frames the
// engine has put the playhead on since the measured Play began, the start frame included: n frames are n/fps
// seconds of footage, and the range [position, cut-out] holds exactly (cut-out - position + 1) of them.
struct SourceFrameAdvanceCounter
{
    bool armed = false;
    int64_t startFrame = 0;
    int64_t highWater = 0;            // highest frame index reached; frames at or below it are never counted again
    int64_t forwardSteps = 0;         // distinct frames advanced beyond the start frame
    int wrapOrBackwardTicks = 0;      // ticks the engine moved backwards / wrapped: never counted as footage
    int beginsIgnored = 0;
    int externalJumpRebases = 0;      // the playhead was moved by something other than an engine tick (a seek)

    void begin( int64_t position )
    {
        if( armed ) { ++beginsIgnored; return; }
        armed = true;
        startFrame = highWater = position;
    }
    // One engine tick: the playhead moved from oldPosition to newPosition (fractional in drop-frame mode).
    void noteEngineTick( double oldPosition, double newPosition, bool wrapped )
    {
        if( !armed ) return;
        if( wrapped || newPosition < oldPosition ) { ++wrapOrBackwardTicks; return; }
        const int64_t oldFrame = static_cast<int64_t>( std::floor( oldPosition + 1e-9 ) );
        const int64_t newFrame = static_cast<int64_t>( std::floor( newPosition + 1e-9 ) );
        // The playhead sat ABOVE every frame this counter has seen when the tick began: something other than the
        // engine moved it (a seek, a snap at Play start). That jump is not footage played, so the high-water mark is
        // REBASED to where the playhead really was and the jump itself is never counted -- but the frames the engine
        // really advanced before it stay counted (r2, sol H1): consumed() is monotonic and never decreases.
        if( oldFrame > highWater )
        {
            ++externalJumpRebases;
            highWater = oldFrame;
        }
        if( newFrame > highWater )
        {
            forwardSteps += newFrame - highWater;
            highWater = newFrame;
        }
    }
    int64_t consumed() const { return armed ? forwardSteps + 1 : 0; }
};

// The wall-clock safety net every automation wait carries. It is NOT the stop: running into it is a typed
// failure (PLAY_SAFETY_TIMEOUT). It SCALES with the pace the venue must sustain (r2, fable H1): the engine is only
// required to hold kMinSustainedPaceFraction of the clip's native fps, so the budget for `requested` seconds of
// footage is requested / kMinSustainedPaceFraction + kPlaySafetyMarginMs. A venue below that floor is refused up front
// when its engine pace is known (evaluatePlayableWindow: PLAY_PACE_TOO_SLOW) and ends early with the SAME typed token
// when the pace only shows once Play runs (playPaceProjectsPastBudget) -- never a run that can only time out.
// The runner's own process budget (gui-smoke-length-gate.ps1 Get-GuiSmokePlaySafetyMs) uses the same formula.
constexpr double kMinSustainedPaceFraction = 0.5;
constexpr int kPlaySafetyMarginMs = 15000;
constexpr int64_t kPaceProbeMs = 8000;   // the measured pace is only trusted after this much Play wall clock

// CPU-LOOK-LEG-PACE-ABORT-1: a CPU-backend leg's frame rate is informational (docs/dual-venue-evidence.md), so its pace
// is MEASURED, never gated. PlayPaceMode::MeasuredInformational is armed only by the launcher's MLVAPP_PLAY_PACE_MODE
// =informational (the dual-venue CPU job); every other run -- CUDA legs, the interactive app, every other automation --
// is Gated and byte-for-byte what it was. Informational: the in-Play pace probe never ends the run, and the wall budget
// is the CPU CEILING requested / kCpuInformationalMinPaceFraction + kPlaySafetyMarginMs (25 s of footage: 765 s =
// 12.75 min). Reaching the ceiling first is the typed PLAY_SAFETY_TIMEOUT, never a hang. The 20 s window, the
// source-frame count, no-loop / no-replay, the run nonce and settings isolation are not touched by the mode.
// tools/profiling/gui-smoke-length-gate.ps1 mirrors the fraction (a parity test compares them).
enum class PlayPaceMode { Gated, MeasuredInformational };
constexpr double kCpuInformationalMinPaceFraction = 1.0 / 30.0;
inline double minSustainedPaceFractionFor( PlayPaceMode mode )
{
    return mode == PlayPaceMode::MeasuredInformational ? kCpuInformationalMinPaceFraction : kMinSustainedPaceFraction;
}
// Fail closed: only the exact word switches the gate off; unset, empty or anything else stays Gated.
inline PlayPaceMode playPaceModeFromEnvironmentValue( const char *value )
{
    return value && std::string( value ) == "informational" ? PlayPaceMode::MeasuredInformational : PlayPaceMode::Gated;
}
inline int64_t playSafetyMs( double requestedSeconds, PlayPaceMode mode = PlayPaceMode::Gated )
{
    return static_cast<int64_t>( std::max( 0.0, requestedSeconds ) / minSustainedPaceFractionFor( mode ) * 1000.0 )
         + kPlaySafetyMarginMs;
}

// The pace actually measured so far: source-frame steps advanced per second of Play wall clock. 0 when not measurable
// (fewer than two frames or no elapsed time). A CPU leg records it; nothing gates on it.
inline double measuredPaceFps( int64_t consumed, int64_t elapsedMs )
{
    if( consumed < 2 || elapsedMs <= 0 ) return 0.0;
    return static_cast<double>( consumed - 1 ) * 1000.0 / static_cast<double>( elapsedMs );
}

// HFR-NATIVE-60FPS-FULLRES-1-MERGE-MASTER r11 (ADV-A1b; catalogue C-PACE-RECOVERY-01, M-04 measurement-gate false
// refusal): the pace the engine has DEMONSTRATED during this Play, so the probe can ask "can the run still finish" rather
// than "does the average since the Play trigger reach the requirement". That average charged a startup wait, or any
// stall the engine has since recovered from, against every remaining frame (x stepsNeeded / stepsDone, about 9x at 8 s
// of a conformed 25 s window): a 59.94 fps clip conformed to 24 fps was refused PLAY_PACE_TOO_SLOW whenever its first
// present came later than about 360 ms after the trigger. kPaceRecentWindowMs is the shortest stretch a pace is
// measured over: short enough that a stall ending up to 5 s into Play leaves one clean stretch by the 8 s probe (r11
// adversary A1: a 1 s first present plus a 1 s stall at 3 s leaves 4 s), long enough that a 50 ms poll moves it < 2%.
constexpr int64_t kPaceRecentWindowMs = 3000;
// r12 (ADV-A1b residual, Dot 6553009018): with SEVERAL recoverable stalls before the probe, every >= 3 s stretch can
// hold stall time (1 s first present, held 3.0-3.5 and 5.5-6.0 s: the clean stretches are 2 s each), so no r11 estimate
// sees the 24 fps the engine plays at and a run that finishes at 64.4 s was refused. The PLAYING pace measures only the
// time the count was advancing: a hold (the time one consumed value stayed the newest, first sighting to first sighting)
// longer than the run's own stall threshold is a stall, and the stall AND the step that ends it are left out; every other
// hold and its steps are the playing pace.
// THE STALL THRESHOLD (r14) is the MEDIAN, over the run's closed holds, of each hold's UPPER bound (r12 adversary A1: a
// fixed 250 ms let three 200 ms stalls count as playing, measured 22.7 fps and refused a run finishing at 64.0 s). A value
// first seen at s0 appeared after s0 - leadGap (the poll gap just before s0), and the step that ended it happened at or
// before its sighting s1 and after s1 - endGap, so the time the value really stayed the newest is inside
// (hold - endGap, hold + leadGap): the bin (r13) is its lower bound and hold + leadGap its upper bound. A steady engine
// stays on every value one step period, below EVERY hold's upper bound, so under ANY poll schedule no steady hold's bin
// exceeds the median upper bound: a steady engine at any pace is measured exactly (all its holds count). A hold whose
// bin exceeds it is a stall. With even polls p the upper bound is the bin + 2p, so the threshold is r12's median bin
// plus two poll gaps exactly, and a stall is seen once it adds about two poll gaps (20 ms at the smoke's 10 ms poll,
// 100-140 ms at the autoplay's 50 ms, depending on the phase); shorter stalls read as a slower cadence. r15: the
// CADENCE THRESHOLD (kPaceCadenceStallFactor) also counts as a stall any hold whose value provably stayed more than
// twice the run's mean step, at any phase: at 24 fps and the 50 ms poll that is every stall of about 80 ms or more.
// r12/r13 added two MEDIAN poll gaps to the median bin, which is no bound once polls are uneven (r13 adversary A1 on
// 19a83d2d: 80 ms gaps at t % 125 < 10 put most bins at 0, the threshold fell to 20 ms, the ordinary 30/40 ms bins were
// cast out as stalls and a run reaching 1499 at 63880 ms was refused at 8 s). If stalls are the majority the median is
// a stall and they count as playing (the slower, safe side).
// The playing pace is only trusted after kPaceRecentWindowMs of playing time and kPaceMinPlayingSteps steps (one short
// burst cannot justify going on), and only while stalls are at most a third of the measured time (2 x stall <=
// playing): stalls that keep coming are a slow engine, not a recovered one, and are left to the r11 estimates (which
// refuse them at the probe). Holds are kept as millisecond histograms (by bin and by upper bound) up to
// kPaceHoldBucketMs; a longer bin is always a stall.
// r13 (sol r12 B2): the share charges only the time a stall hold was really held -- the hold less one ordinary step
// at the observed playing pace and less the poll gap its ending step could have been seen late by -- never the whole
// hold, so six 400 ms stalls charge at most 2400 ms, not the 2650 ms of their holds. The playing time is the closed
// playing holds only: the hold still open has no step yet (r13 sol r12 B1: counting it measured 23.87 fps for 24).
// r13 (sol r12 B1) error band: see PlayPaceHistory::optimisticFinishMs.
constexpr int64_t kPaceMinPlayingSteps = 24;
constexpr int kPaceHoldBucketMs = 1000;
// r15 (r14 adversary A1 on 11c27fc1): THE CADENCE THRESHOLD. A hold is also a stall when its bin is longer than
// kPaceCadenceStallFactor x U, U being an upper bound on the run's mean step period since the first forward step (stalls
// included; PlayPaceHistory::cadenceThresholdMs). A value's bin is never longer than the time it really stayed the
// newest, so no hold whose value stayed at most twice the mean step is ever a stall: a steady engine at any pace and
// poll schedule (every bin <= its step period <= U), and an uneven engine's ordinary jitter, stay playing. Factor 1 would
// still be sound for a steady engine, but it cast out the slow half of uneven slow engines (30/60 ms alternation,
// normal jitter around 22 fps) and let them play on to about 60 s before the typed refusal; at 2 they are refused at
// the probe as before. The cadence split is only ever used to go on (the faster pace and the earlier finish of it and
// the r14 split), so it is never stricter than r14. r16: the same factor judges THE STALL-FREE SPLIT
// (PlayPaceHistory::stallFreeSplit), whose bound is taken over the playing stretches only.
constexpr int64_t kPaceCadenceStallFactor = 2;

struct PlayPaceHistory
{
    // One per distinct consumed value: when it was first and last observed. Every step after `consumed` happened after
    // lastSeenMs, so a stretch is measured from an anchor's LAST sighting (r11 adversary A1: measuring from the first
    // sighting charged a stall the count sat through to the stretch after it).
    struct Sample
    {
        int64_t elapsedMs = 0;      // first seen
        int64_t lastSeenMs = 0;
        int64_t consumed = 0;
    };
    bool haveFirstStep = false;
    Sample firstStep;                   // the first observation with consumed >= 2 (the first forward step)
    std::deque<Sample> window;          // the values last seen less than kPaceRecentWindowMs ago, too recent to anchor a stretch
    // r20 (adversary A1 on 657fcd3d): the older values, thinned to their lower convex hull (x = lastSeenMs, y = consumed).
    // From any later observation the fastest stretch starts on the hull, so the rest can never be the best.
    std::vector<Sample> stretchAnchors;
    double bestWindowPace = 0.0;        // steps per ms: the fastest kPaceRecentWindowMs-or-longer stretch seen so far
    int64_t lastElapsedMs = -1;
    int64_t lastConsumed = 0;
    // r12: the playing pace (THE STALL THRESHOLD). holdStartMs = first sighting of the newest value. Completed holds of
    // d ms: holdCount[d] of them, holdSteps[d] steps ended them; longer than kPaceHoldBucketMs: overflow*.
    int64_t holdStartMs = 0;
    std::vector<int32_t> holdCount = std::vector<int32_t>( kPaceHoldBucketMs + 1, 0 );
    std::vector<int64_t> holdSteps = std::vector<int64_t>( kPaceHoldBucketMs + 1, 0 );
    int64_t holds = 0;
    int64_t overflowHolds = 0;
    int64_t overflowHoldMs = 0;
    int64_t overflowHoldSteps = 0;
    // r13 (adversary A1/A2 on ff00e32a: polls are not evenly spaced): a step is first seen less than the poll gap just
    // before its sighting after it happened. leadGap = that gap for the step that STARTED a hold, endGap = for the step
    // that ENDED it. A closed hold is binned by its length LESS its end gap (the lateness the poll schedule alone can
    // add), so an ordinary hold that only waited out a long poll gap is not a stall (A2); holdMsSum keeps the measured
    // ms per bin, and holdLeadGapSum the lead gaps. holdLeadGapMs is the open hold's.
    bool observed = false;              // r13: an earlier observation exists (lastElapsedMs is a real time)
    int64_t holdLeadGapMs = 0;
    std::vector<int64_t> holdMsSum = std::vector<int64_t>( kPaceHoldBucketMs + 1, 0 );
    std::vector<int64_t> holdLeadGapSum = std::vector<int64_t>( kPaceHoldBucketMs + 1, 0 );
    int64_t overflowLeadGapMs = 0;
    int64_t overflowEndGapMs = 0;
    // r14: closed holds by their upper bound, hold + lead gap (THE STALL THRESHOLD); a longer one is only in the total
    std::vector<int32_t> holdUpperCount = std::vector<int32_t>( kPaceHoldBucketMs + 1, 0 );
    // r15: the poll gap just before the first forward step's sighting, and whether there was an earlier observation to
    // measure it from (THE CADENCE BOUND)
    bool firstStepLeadKnown = false;
    int64_t firstStepLeadMs = 0;
    // r16 (re-pass A1 on 215bd10e): the first closed hold -- its bin (-1 = none yet, or longer than the histogram),
    // its length, its steps and its end gap -- so the stall-free bound can start after it when the first step's lead
    // gap is unknown (the first observation already showed a step: the autoplay's first poll at 600 ms saw c = 3)
    int64_t firstHoldBin = -1;
    int64_t firstHoldMs = 0;
    int64_t firstHoldSteps = 0;
    int64_t firstHoldEndGapMs = 0;

    struct PlayingSplit
    {
        int64_t thresholdMs = 0;    // a hold longer than this is a stall; 0 = no threshold yet
        int64_t playingMs = 0;      // the closed holds no longer than the threshold (r13: not the open hold)
        int64_t playingSteps = 0;   // the steps that ended them
        int64_t stallMs = 0;        // r13: time really held in the stall holds (closed, and the open one once long)
        int64_t stallHolds = 0;     // r13: closed stall holds; the playing time is in at most stallHolds + 1 stretches
        int64_t stretchEndLateMs = 0;   // r13: how late, at most, the ends of those stretches were seen, summed
    };

    // The smallest d whose cumulative count reaches half of total; -1 when the median is past the last bucket or empty.
    static int64_t histogramMedian( const std::vector<int32_t> &count, int64_t total )
    {
        if( total <= 0 ) return -1;
        int64_t cumulative = 0;
        for( size_t d = 0; d < count.size(); ++d )
        {
            cumulative += count[d];
            if( 2 * cumulative >= total ) return static_cast<int64_t>( d );
        }
        return -1;
    }

    // The split of the time since the first forward step into playing and stall time, as of elapsedMs. Playing time is
    // the closed holds no longer than the threshold. Stall time (r13, sol r12 B2) is what the stall holds were really
    // held: a closed one less one ordinary step at the observed playing pace and less its own end gap (its ending step
    // happened up to that gap before it was seen; adversary A2: never the median gap, so a hold that only waited out a
    // long poll gap charges nothing), summed per hold length; the hold still open at elapsedMs (once longer than the
    // threshold) less one ordinary step. A short open hold is in neither.
    PlayingSplit playingSplit( int64_t elapsedMs ) const
    {
        if( !haveFirstStep || elapsedMs < holdStartMs ) return PlayingSplit();
        // r14 (r13 adversary A1 on 19a83d2d, CoS ask 6559996576): the median hold's UPPER bound, never median bin + 2 x
        // median gap (uneven polls: 80 ms gaps at t % 125 < 10 put most bins at 0, the threshold fell to 20 ms and the
        // ordinary 30/40 ms holds were cast out as stalls). See THE STALL THRESHOLD above kPaceMinPlayingSteps.
        const int64_t medianUpper = histogramMedian( holdUpperCount, holds + overflowHolds );
        if( medianUpper < 0 ) return PlayingSplit();
        return splitAtThreshold( elapsedMs, medianUpper );
    }

    // r15 (r14 adversary A1 on 11c27fc1): THE CADENCE THRESHOLD (see kPaceCadenceStallFactor), which does not depend on
    // where the polls fall. A closed hold's bin (hold less its end gap) is the time from the value's first sighting to
    // its last, and the value was the newest at both, so a bin is never longer than the time the value really stayed.
    // The N = consumed(open hold) - consumed(first step) steps from the first forward step to the open hold's step took
    // D ms in all, mean D / N; the first happened after its sighting less its lead gap and the last at or before the open
    // hold's first sighting, so D < holdStartMs - firstStep.elapsedMs + firstStepLeadMs and
    //   U = (holdStartMs - firstStep.elapsedMs + firstStepLeadMs) / N  >  the mean step (a steady engine's step period).
    // Recovered stalls only make U larger. Returns floor(kPaceCadenceStallFactor x U); -1 = none (no step after the first
    // yet, or the first step's lead gap is unknown because it was the first observation).
    int64_t cadenceThresholdMs() const
    {
        if( !haveFirstStep || !firstStepLeadKnown ) return -1;
        const int64_t steps = lastConsumed - firstStep.consumed;
        if( steps <= 0 ) return -1;
        return kPaceCadenceStallFactor * ( holdStartMs - firstStep.elapsedMs + firstStepLeadMs ) / steps;
    }

    // r15: the split with the cadence threshold, capped at the r14 threshold (so it only ever moves a hold from playing
    // to stall). With 50 ms polls a 24 fps engine advances at every poll, so an ordinary hold's upper bound is 100 ms
    // and r14 could not tell a 150 ms stall whose bin is 100 ms from an ordinary step (r14 adversary A1: six 150 ms
    // stalls at irregular phases, three of them binned at 100 ms, measured 22.2 fps and refused a run reaching at
    // 64317 ms). U is about 48 ms there, the cadence threshold 96 ms, so every one of them is a stall at any phase.
    PlayingSplit cadenceSplit( int64_t elapsedMs ) const
    {
        const PlayingSplit r14 = playingSplit( elapsedMs );
        const int64_t cadence = cadenceThresholdMs();
        // (an r14 split with no threshold yet has none below any cadence threshold, so it is returned as it is)
        if( cadence < 1 || cadence >= r14.thresholdMs ) return r14;
        return splitAtThreshold( elapsedMs, cadence );
    }

    // r16 (Dot ask 6562596628 on 74a142ef): THE STALL-FREE SPLIT. U above includes every recovered stall, so dense ones
    // (ten 150 ms stalls every 640 ms at the 50 ms poll: U about 52 ms, 2U = 104 ms, over r14's 100 ms) kept the stalls
    // binned at 100 ms as playing pace, and the probe refused a run that reaches its count at 64417 ms. The bound is now
    // taken over the PLAYING STRETCHES ONLY. Cast out every closed hold whose bin is above theta; the kept holds form
    // stretches, each starting at the first forward step or just after a cast-out hold. A stretch of N_s steps, measured
    // first sighting to first sighting over S_s ms, took more than N_s x T for an engine whose step is T (a stall inside it
    // only adds), and its first step happened less than its start lead before its sighting (the first step's lead gap, or
    // the cast-out hold's END gap), so
    //   T < U(theta) = (sum S_s + sum lead_s) / sum N_s,
    // a bound that holds for EVERY theta, whichever holds are cast out. theta is CONSISTENT when every cast-out hold's bin
    // is above kPaceCadenceStallFactor x U(theta): a cast-out bin then exceeds 2T, and no steady step's bin (at most T)
    // or ordinary jitter up to twice the kept mean is ever cast out. The split uses the SMALLEST consistent theta over the
    // bins seen, so a recovered stall never counts as playing pace whenever its value provably stayed more than twice that
    // bound, however dense the stalls (r15's U, taken over everything, is not used to judge them). Its threshold is the
    // largest with the same closed holds (one below the smallest cast-out bin), so the open hold is held to the same
    // test. When the first step's lead gap is unknown (the first observation already showed a step), the first stretch
    // starts after the first closed hold instead (re-pass A1 on 215bd10e). With no step yet, no closed hold to start
    // from, or no consistent theta below the largest bin seen, it is the r14 split.
    PlayingSplit stallFreeSplit( int64_t elapsedMs ) const
    {
        if( !haveFirstStep || elapsedMs < holdStartMs ) return playingSplit( elapsedMs );
        // r16 re-pass A1: with the first step's lead gap unknown, the bound starts after the first closed hold (whose
        // end gap is known); with none closed yet there is no bound
        if( !firstStepLeadKnown && holds + overflowHolds == 0 ) return playingSplit( elapsedMs );
        const size_t n = static_cast<size_t>( kPaceHoldBucketMs ) + 1;
        // the cast-out holds' end gaps (a closed hold's bin is its length less its end gap exactly): all of them, less
        // the kept ones as theta rises
        int64_t endGapAbove = overflowEndGapMs;
        for( size_t b = 0; b < n; ++b ) endGapAbove += holdMsSum[b] - static_cast<int64_t>( b ) * holdCount[b];
        int64_t keptMs = 0;
        int64_t keptSteps = 0;
        for( size_t b = 0; b < n; ++b )
        {
            if( holdCount[b] == 0 ) continue;
            keptMs += holdMsSum[b];
            keptSteps += holdSteps[b];
            endGapAbove -= holdMsSum[b] - static_cast<int64_t>( b ) * holdCount[b];
            size_t next = b + 1;
            while( next < n && holdCount[next] == 0 ) ++next;
            // the smallest cast-out bin: the next bin seen, or (only overflow holds above) more than the histogram
            if( next == n && overflowHolds == 0 ) break;   // nothing above: no stall to find
            const int64_t nextBin = static_cast<int64_t>( next < n ? next : n );
            int64_t boundMs = keptMs + endGapAbove;
            int64_t boundSteps = keptSteps;
            if( firstStepLeadKnown ) boundMs += firstStepLeadMs;
            else if( firstHoldBin >= 0 && firstHoldBin <= static_cast<int64_t>( b ) )
            {
                // the first hold is kept but its start is unbounded: the first stretch starts at its END instead
                boundMs += firstHoldEndGapMs - firstHoldMs;
                boundSteps -= firstHoldSteps;
            }
            // (a cast-out first hold: its end gap is already in endGapAbove, and no kept stretch comes before it)
            if( boundSteps < 1 ) continue;
            if( nextBin * boundSteps > kPaceCadenceStallFactor * boundMs )
                return splitAtThreshold( elapsedMs, std::min<int64_t>( nextBin - 1, kPaceHoldBucketMs ) );
        }
        return playingSplit( elapsedMs );
    }

    PlayingSplit splitAtThreshold( int64_t elapsedMs, int64_t thresholdMs ) const
    {
        PlayingSplit split;
        split.thresholdMs = thresholdMs;
        for( int64_t d = 0; d <= kPaceHoldBucketMs; ++d )
        {
            const size_t b = static_cast<size_t>( d );
            if( d <= split.thresholdMs )
            {
                split.playingMs += holdMsSum[b];
                split.playingSteps += holdSteps[b];
            }
        }
        // one ordinary step at the observed playing pace (none observed yet: the whole hold is charged)
        const double stepMs = split.playingSteps > 0
                            ? static_cast<double>( split.playingMs ) / static_cast<double>( split.playingSteps ) : 0.0;
        const auto held = [stepMs]( int64_t holdMs, int64_t count, int64_t endGapMs )
        {
            return std::max<int64_t>( 0, holdMs - endGapMs - static_cast<int64_t>( static_cast<double>( count ) * stepMs ) );
        };
        for( int64_t d = split.thresholdMs + 1; d <= kPaceHoldBucketMs; ++d )
        {
            const size_t b = static_cast<size_t>( d );
            if( holdCount[b] == 0 ) continue;
            split.stallMs += held( d * holdCount[b], holdCount[b], 0 );   // d is already less the end gap
            split.stallHolds += holdCount[b];
            split.stretchEndLateMs += holdLeadGapSum[b];
        }
        split.stallMs += held( overflowHoldMs, overflowHolds, overflowEndGapMs );
        split.stallHolds += overflowHolds;
        split.stretchEndLateMs += overflowLeadGapMs + holdLeadGapMs;   // + the last stretch, ended by the open hold's step
        const int64_t open = elapsedMs - holdStartMs;
        if( open > split.thresholdMs ) split.stallMs += held( open, 1, 0 );
        return split;
    }

    // Called with every observation the stop decision makes. A counter that went back (a new Play re-armed it) or a
    // clock that went back (another wait's clock) starts the history over: nothing measured before belongs to this run.
    void note( int64_t consumed, int64_t elapsedMs )
    {
        // (nothing is recorded before the first forward step, so only a history that has one needs the reset)
        if( ( elapsedMs < lastElapsedMs || consumed < lastConsumed || consumed < 2 ) && haveFirstStep ) *this = PlayPaceHistory();
        const int64_t previousConsumed = lastConsumed;
        // the gap just before this observation: a step first seen now happened less than this long ago
        const bool hadEarlierObservation = observed;
        const int64_t gapMs = observed ? std::max<int64_t>( 0, elapsedMs - lastElapsedMs ) : 0;
        observed = true;
        lastElapsedMs = elapsedMs;
        lastConsumed = consumed;
        if( consumed < 2 ) return;
        if( !haveFirstStep )
        {
            haveFirstStep = true;
            firstStep.elapsedMs = elapsedMs;
            firstStep.lastSeenMs = elapsedMs;
            firstStep.consumed = consumed;
            holdStartMs = elapsedMs;
            holdLeadGapMs = gapMs;
            firstStepLeadKnown = hadEarlierObservation;
            firstStepLeadMs = gapMs;
        }
        else if( consumed != previousConsumed )
        {
            const int64_t hold = elapsedMs - holdStartMs;
            const int64_t bin = std::max<int64_t>( 0, hold - gapMs );   // r13: less the end gap (A2)
            const int64_t upper = hold + holdLeadGapMs;                 // r14: plus the lead gap (the threshold)
            if( upper <= kPaceHoldBucketMs ) holdUpperCount[static_cast<size_t>( upper )]++;
            if( holds + overflowHolds == 0 )                            // r16: the first closed hold
            {
                firstHoldBin = bin > kPaceHoldBucketMs ? -1 : bin;
                firstHoldMs = hold;
                firstHoldSteps = consumed - previousConsumed;
                firstHoldEndGapMs = gapMs;
            }
            if( bin > kPaceHoldBucketMs )
            {
                overflowHolds++;
                overflowHoldMs += hold;
                overflowHoldSteps += consumed - previousConsumed;
                overflowLeadGapMs += holdLeadGapMs;
                overflowEndGapMs += gapMs;
            }
            else
            {
                holdCount[static_cast<size_t>( bin )]++;
                holdSteps[static_cast<size_t>( bin )] += consumed - previousConsumed;
                holdMsSum[static_cast<size_t>( bin )] += hold;
                holdLeadGapSum[static_cast<size_t>( bin )] += holdLeadGapMs;
                holds++;
            }
            holdStartMs = elapsedMs;
            holdLeadGapMs = gapMs;
        }
        if( window.empty() || window.back().consumed != consumed )
        {
            Sample s;
            s.elapsedMs = elapsedMs;
            s.lastSeenMs = elapsedMs;
            s.consumed = consumed;
            window.push_back( s );
        }
        else
        {
            window.back().lastSeenMs = elapsedMs;
        }
        // r20 (adversary A1 on 657fcd3d): ANY stretch of at least kPaceRecentWindowMs ending now, not only the shortest. With a
        // hold inside the last 3 s the shortest can start just before it (a count at 61 last seen at 4950 ms, 20.66 fps at
        // 8000 ms) while a longer one proves more (2 last seen at 4000 ms, 120 steps in 4000 ms, 30 fps).
        while( !window.empty() && window.front().lastSeenMs <= elapsedMs - kPaceRecentWindowMs )
        {
            const Sample &next = window.front();   // not the newest value: that one's lastSeenMs is elapsedMs
            while( stretchAnchors.size() >= 2 )
            {
                const Sample &a = stretchAnchors[stretchAnchors.size() - 2];
                const Sample &b = stretchAnchors.back();
                if( ( b.lastSeenMs - a.lastSeenMs ) * ( next.consumed - a.consumed )
                    > ( b.consumed - a.consumed ) * ( next.lastSeenMs - a.lastSeenMs ) ) break;
                stretchAnchors.pop_back();
            }
            stretchAnchors.push_back( next );
            window.pop_front();
        }
        for( const Sample &anchor : stretchAnchors )
        {
            bestWindowPace = std::max( bestWindowPace, static_cast<double>( consumed - anchor.consumed )
                                                       / static_cast<double>( elapsedMs - anchor.lastSeenMs ) );
        }
    }

    // r12: whether a split's playing pace is trusted: kPaceRecentWindowMs of playing time, kPaceMinPlayingSteps steps,
    // and stall time at most a third of the measured time (2 x stall <= playing). (A split with no threshold yet has no
    // playing steps, so the step minimum refuses it.)
    static bool playingSplitTrusted( const PlayingSplit &s )
    {
        return s.playingSteps >= kPaceMinPlayingSteps && s.playingMs >= kPaceRecentWindowMs
            && 2 * s.stallMs <= s.playingMs;
    }

    // r12: steps per ms while playing (see THE STALL THRESHOLD); 0 = not trusted yet. r15: the faster of the r14 split's
    // and the cadence split's (THE CADENCE BOUND), each only when trusted, so it is never below r14's.
    static double splitPace( const PlayingSplit &s )
    {
        if( !playingSplitTrusted( s ) ) return 0.0;
        return static_cast<double>( s.playingSteps ) / static_cast<double>( s.playingMs );
    }
    // r16: and the stall-free split's (THE STALL-FREE SPLIT), so neither r14 nor r15 can bring back a stricter verdict.
    double playingPace( int64_t elapsedMs ) const
    {
        return std::max( { splitPace( playingSplit( elapsedMs ) ), splitPace( cadenceSplit( elapsedMs ) ),
                           splitPace( stallFreeSplit( elapsedMs ) ) } );
    }

    // r13 (sol r12 B1): the EARLIEST time the run can reach `required` at the trusted playing pace, given what the count
    // can show; +infinity = no trusted playing pace (so it never lowers a projection). THE BOUND: each stretch of
    // playing holds is measured first sighting to first sighting. Its start step happened at or before its sighting, and
    // its end step less than the poll gap just before the end's sighting earlier (that stretch-ending step is the one
    // that STARTED the next stall hold, or the open hold: its lead gap -- the actual gap, never a median, adversary A1
    // on ff00e32a). So the playing steps took more than playingMs - stretchEndLateMs, and the step is at least
    //   stepMin = (playingMs - stretchEndLateMs) / playingSteps.
    // The last step happened after holdStartMs - holdLeadGapMs, and none has happened by elapsedMs, so the remaining
    // steps end no earlier than max(holdStartMs - holdLeadGapMs + remaining x stepMin, elapsedMs + (remaining - 1) x
    // stepMin). The run is refused only when even that is past the budget. The band is poll quantization only: a steady
    // 22 fps engine at 8 s (175 steps over 7950 ms) is 22.04 fps at its optimistic end at a 10 ms poll and 22.15 fps at
    // 50 ms, still refused.
    // r15: the earlier of the r14 split's and the cadence split's (THE CADENCE BOUND); the bound holds for any split,
    // because the stretches are delimited by whichever holds that split calls stalls and their lead gaps are summed.
    // r16: and the stall-free split's (THE STALL-FREE SPLIT).
    double optimisticFinishMs( int64_t consumed, int64_t required, int64_t elapsedMs ) const
    {
        return std::min( { splitFinishMs( playingSplit( elapsedMs ), consumed, required, elapsedMs ),
                           splitFinishMs( cadenceSplit( elapsedMs ), consumed, required, elapsedMs ),
                           splitFinishMs( stallFreeSplit( elapsedMs ), consumed, required, elapsedMs ) } );
    }
    double splitFinishMs( const PlayingSplit &s, int64_t consumed, int64_t required, int64_t elapsedMs ) const
    {
        const double none = std::numeric_limits<double>::infinity();
        if( !playingSplitTrusted( s ) ) return none;
        const double shortest = static_cast<double>( s.playingMs - s.stretchEndLateMs );
        if( !( shortest > 0.0 ) ) return none;
        const double stepMin = shortest / static_cast<double>( s.playingSteps );
        const double remaining = static_cast<double>( std::max<int64_t>( 0, required - consumed ) );
        return std::max( static_cast<double>( holdStartMs - holdLeadGapMs ) + remaining * stepMin,
                         static_cast<double>( elapsedMs ) + std::max( 0.0, remaining - 1.0 ) * stepMin );
    }

    // Steps per ms: the best of the pace since the first forward step, the best window and (r12) the playing pace.
    // 0 = nothing measured.
    double bestPace( int64_t consumed, int64_t elapsedMs ) const
    {
        double best = std::max( bestWindowPace, playingPace( elapsedMs ) );
        if( haveFirstStep && elapsedMs > firstStep.elapsedMs && consumed > firstStep.consumed )
        {
            best = std::max( best, static_cast<double>( consumed - firstStep.consumed )
                                 / static_cast<double>( elapsedMs - firstStep.elapsedMs ) );
        }
        return best;
    }
};

// True when the run cannot reach `required` frames inside the safety budget even at the best pace it has shown: the
// run is already doomed, so it ends now with PLAY_PACE_TOO_SLOW instead of waiting for the timeout. Needs at least two
// frames (one step) and kPaceProbeMs of Play, so a slow first frame is not a verdict.
// r11 (ADV-A1b): the projection is the elapsed wall clock -- every stall so far paid ONCE -- plus the REMAINING steps at
// the best of: the pace since the Play trigger (master's measure), since the first forward step, and over any
// kPaceRecentWindowMs-or-longer stretch (PlayPaceHistory), and (r12) the playing pace with recovered stalls left out
// (THE STALL THRESHOLD, the median hold upper bound). r13 (sol r12 B1): and only when the optimistic end of the playing
// pace's poll-quantization band (PlayPaceHistory::optimisticFinishMs) misses the budget too. With no history it is
// master's elapsed x stepsNeeded / stepsDone exactly, and it is never stricter than that. A pace that cannot finish
// even so is still refused; a run it lets go on ends at the requirement or at the typed PLAY_SAFETY_TIMEOUT, never a
// hang.
inline bool playPaceProjectsPastBudget( int64_t consumed, int64_t required, int64_t elapsedMs, int64_t safetyMs,
                                        const PlayPaceHistory &history )
{
    if( required <= 1 || consumed < 2 || elapsedMs < kPaceProbeMs || consumed >= required ) return false;
    const double sinceTriggerStepsPerMs = static_cast<double>( consumed - 1 ) / static_cast<double>( elapsedMs );
    const double stepsPerMs = std::max( sinceTriggerStepsPerMs, history.bestPace( consumed, elapsedMs ) );
    const double projectedMs = std::min( static_cast<double>( elapsedMs )
                                         + static_cast<double>( required - consumed ) / stepsPerMs,
                                         history.optimisticFinishMs( consumed, required, elapsedMs ) );
    return projectedMs > static_cast<double>( safetyMs );
}
inline bool playPaceProjectsPastBudget( int64_t consumed, int64_t required, int64_t elapsedMs, int64_t safetyMs )
{
    return playPaceProjectsPastBudget( consumed, required, elapsedMs, safetyMs, PlayPaceHistory() );
}

enum class PlayStopState { Continue, Reached, EndedEarly, SafetyTimeout, PaceTooSlow };

// The ONE decision every automation Play wait makes. Reached (the source frames were consumed) wins over
// everything, including a Play that ended on that very frame, while it is seen at or before the deadline; a Play that
// ended first is EndedEarly; a wall clock that ran out first is SafetyTimeout; a pace that cannot make it in time is
// PaceTooSlow. required <= 0 can never be reached. r20 (adversary A2 on 657fcd3d): a requirement first SEEN past the
// deadline is SafetyTimeout, never a pass. The poll cannot tell a crossing just before the deadline from one just after
// it (1498 at 64999 ms, first 1499 at 65001 ms, 1500 at 65049 ms), so it fails closed, typed.
// r11 (ADV-A1b): `history` is the Play's PlayPaceHistory, noted with this same observation; the
// app's one caller (MainWindow::programmaticPlayState) always passes it. Without one the pace probe is master's.
inline PlayStopState evaluatePlayStop( int64_t consumed, int64_t required, bool playStillRunning,
                                       int64_t elapsedMs, int64_t safetyMs,
                                       PlayPaceMode mode = PlayPaceMode::Gated,
                                       const PlayPaceHistory &history = PlayPaceHistory() )
{
    if( required > 0 && consumed >= required )
        return elapsedMs <= safetyMs ? PlayStopState::Reached : PlayStopState::SafetyTimeout;
    if( !playStillRunning ) return PlayStopState::EndedEarly;
    if( elapsedMs >= safetyMs ) return PlayStopState::SafetyTimeout;
    // CPU-LOOK-LEG-PACE-ABORT-1: the pace probe is the Gated mode's only; an informational run measures its pace and
    // runs on to the requirement or to the (ceiling) safety timeout above.
    if( mode == PlayPaceMode::Gated
        && playPaceProjectsPastBudget( consumed, required, elapsedMs, safetyMs, history ) ) return PlayStopState::PaceTooSlow;
    return PlayStopState::Continue;
}

// REFERENCE-FRAME-PRESENTED-COUNT-LOOP-EXIT-1: does the gui-smoke measured-play loop END on this observation? Pure.
// A timeline Reached (the source frames were consumed) is seen BEFORE the frames still in flight have presented, so a
// frame-pinned capture (targetPresentedFrames > 0) that broke on it stopped 2 to 3 frames short and failed the strict
// presented == target check (exit 11, 0 frames written). While target > 0 and presented < target a Reached therefore does
// NOT end the loop: the presented-count stop (the present path stops Play at exactly N) ends it. SafetyTimeout, EndedEarly
// and PaceTooSlow still end it at once -- SafetyTimeout above all, so the wall-clock net still bounds the loop (Reached past
// the deadline is already SafetyTimeout in evaluatePlayStop); a Continue is not a stop (the caller polls again).
// target == 0 (an unpinned play) is exactly the previous decision.
// stressPending: the clip-lifecycle stress has not run yet, so a Reached must wait for it (its own, older reason).
// Two limits keep the wait to the case it is for (adversary pass on 7f0f6d58, A2 and A3):
//  - requiredSourceFrames (the admitted window, MainWindow m_playRequiredSourceFrames): the loop waits only while the
//    pinned count fits the admitted window (target <= required). A target beyond it (--seconds shorter than N / fps) was
//    never reachable inside the admitted window; it keeps today's decision, the exit-11 mismatch, and never plays on past it.
//  - playStillRunning (Play is still checked): presents can still arrive only while Play runs. A Play that already ended
//    (the cut-out stop, the engine's own end) with the count short is the terminal exit-11 mismatch, not a 55 s wait for a
//    count that is frozen and then a PLAY_SAFETY_TIMEOUT.
// r3 (Grok G1(b) on ee8f00bc): a third limit. consumedSourceFrames (m_sourceAdvance.consumed()) is how far the timeline has
// run. The wait is for the frames that were already IN FLIGHT at the Reached, and the render pipeline cannot hold more than
// kMeasuredPlayMaxFramesInFlight of them, so the loop waits only while the timeline is fewer than that many source frames
// past the admitted window (it stops at the observation that sees it that far past). Presents that stall or skip (drops) while Play still runs on a paced timeline end the wait there: the
// exit-11 mismatch, as before this card, and never a Play that runs on past the window to the safety timeout, or that
// makes up dropped presents with source frames from outside the pinned window. A timeline that holds at the window (the
// unpaced isolated hold in playbackHandling) never trips it; that wait is bounded by the SafetyTimeout above.
// RenderFrameThread::kMaxFrameSlotCount (12) + RenderFrameThread::kRenderRequestQueueDepth (4); both are private there.
constexpr int64_t kMeasuredPlayMaxFramesInFlight = 16;
inline bool measuredPlayLoopShouldStop( PlayStopState state, bool stressPending,
                                        int64_t targetPresentedFrames, int64_t presentedFrames,
                                        int64_t requiredSourceFrames, bool playStillRunning,
                                        int64_t consumedSourceFrames )
{
    switch( state )
    {
    case PlayStopState::SafetyTimeout:
    case PlayStopState::EndedEarly:
    case PlayStopState::PaceTooSlow:
        return true;
    case PlayStopState::Reached:
        if( stressPending ) return false;
        // GUI-SMOKE-ARG-RANGE-OVERFLOW-1: consumed - required is formed only once consumed >= required (> 0 here), where it
        // cannot overflow; a timeline short of the window is not past it (the same answer the signed difference gave).
        return !( targetPresentedFrames > 0 && presentedFrames < targetPresentedFrames
                  && targetPresentedFrames <= requiredSourceFrames && playStillRunning
                  && ( consumedSourceFrames < requiredSourceFrames
                       || consumedSourceFrames - requiredSourceFrames < kMeasuredPlayMaxFramesInFlight ) );
    case PlayStopState::Continue:
        break;
    }
    return false;
}

// REFERENCE-FRAME-PRESENTED-COUNT-LOOP-EXIT-1 r4 (Grok G4 / adversary pass 3 A1 on 38c05d4b): the presented count a
// frame-pinned capture is judged on (the strict presented == target check, exit 11). Pure.
// A count cannot tell a frame still in flight from a DROPPED one, so the Reached wait above may let the timeline run on and a
// source frame PAST the admitted window complete the count (the present path then stops Play on it). A present from outside the
// admitted window is not part of the pinned capture, so the present path ALSO counts the presents whose source frame lies inside
// the window (sourceFrameInsideAdmittedWindow; r8: PinnedWindowPresents below, deduplicated), and the capture is met only when
// EVERY present was inside the window and there were exactly target of them. Any present from outside the window -- the frame
// that completed the count, or one in the middle (a seek out and back, adversary pass 6 A2 on bcac2010) -- and any raw count
// above the target (pass 6 A1) end by the not-met path (exit 11, the unchanged `not met; target=N observed=M`), never a success.
// The admitted window is [windowStartFrame, windowStartFrame + requiredSourceFrames - 1]: the counter's start frame (fixed when
// the measured Play armed it; a later begin is ignored) and the admitted requirement (fixed at admission). Both are fixed before
// the first present and NOTHING during the wait moves them -- unlike highWater, which a seek rebases (adversary pass 4 A4 on
// 6e9145fb) -- and the window has a lower bound, so a backward seek's frame below it is outside too (pass 4 A5).
// No admitted window (requiredSourceFrames <= 0) or an unarmed counter: nothing is inside (fail closed).
inline bool sourceFrameInsideAdmittedWindow( int64_t sourceFrame, bool counterArmed, int64_t windowStartFrame,
                                             int64_t requiredSourceFrames )
{
    // frame - start is computed only once frame >= start, so no inclusive end is formed (no overflow; pass 6 A8)
    // GUI-SMOKE-ARG-RANGE-OVERFLOW-1 (#881 pass 7 A7): and in uint64_t, where frame - start (at most 2^64 - 1) is exact
    // for every int64 pair; the signed form overflowed for e.g. ( 0, INT64_MIN ). Same answer for every non-overflowing input.
    return counterArmed && requiredSourceFrames > 0 && sourceFrame >= windowStartFrame
        && static_cast<uint64_t>( sourceFrame ) - static_cast<uint64_t>( windowStartFrame )
               < static_cast<uint64_t>( requiredSourceFrames );
}
// The `observed` the strict check compares with the target: equal to it only when presented == windowPresented == target.
// All presents inside the window: the raw count, exactly as before this card. Otherwise the window count, unless that alone
// would equal the target (out-of-window presents on top of N in-window ones): then the raw count, which is above it.
inline int64_t pinnedCaptureObservedFrames( int64_t targetPresentedFrames, int64_t presentedFrames,
                                            int64_t windowPresentedFrames )
{
    if( windowPresentedFrames == presentedFrames ) return presentedFrames;
    return windowPresentedFrames == targetPresentedFrames ? presentedFrames : windowPresentedFrames;
}

// REFERENCE-FRAME-PRESENTED-COUNT-LOOP-EXIT-1 r8 (the r7 venue run on 970ef3f9: M16-1243 from frame 120, target 480, exit 11 with
// `observed=470` and 10 presents past the window, last presented frame 609). Two defects, both fixed here:
//  - The window started at the counter's start frame (120), which Play never presents: it is already on screen when Play starts
//    and Play's first tick advances off it (the venue log: 120 -> 121, first Play present 121). So a run with no fault at all
//    topped out at 479 in-window presents, and the present path, stopping on the RAW count, stopped one frame past the window.
//  - Every-frame Play acquired the NEWEST ready frame first (see playbackAcquiresOldestReadyFirst below).
// PinnedWindowPresents is the ONE count the present-path stop, the measured-play loop and the exit-11 check all use: the distinct
// source frames of the pinned window that were shown. The pinned window is the N frames Play presents,
// [pinnedWindowFirstFrame( start ), start + N] -- so presented frame N is source frame start + N, the identity the capture script
// documents for drop-frame-off runs. A repeated present of a window frame and a present of a frame outside the window never count.
// Armed once, before the first present, from the counter's start frame and the admitted requirement, which nothing moves during the
// Play (a later arm is ignored). Unarmed, nothing is inside (fail closed).
inline int64_t pinnedWindowFirstFrame( int64_t counterStartFrame ) { return counterStartFrame + 1; }
struct PinnedWindowPresents
{
    int64_t windowStart = 0;
    int64_t windowFrames = 0;           // 0 = not armed
    int64_t target = 0;                 // the pinned count N
    int64_t identityFrame = -1;         // start + N: the frame a met capture ends on (the capture script's identity)
    std::vector<unsigned char> seen;    // one flag per window source frame
    int64_t distinct = 0;               // distinct window source frames shown: the pinned count
    int64_t outside = 0;                // presents of a source frame outside the window (never counted)
    int64_t repeats = 0;                // presents of a window frame already counted (never counted again)
    int64_t lastFrame = -1;             // the source frame of the latest present, whatever it was
    bool armed() const { return windowFrames > 0; }
    void arm( int64_t firstFrame, int64_t frames, int64_t targetFrames )
    {
        if( armed() || frames <= 0 || targetFrames <= 0 ) return;
        windowStart = firstFrame;
        windowFrames = frames;
        target = targetFrames;
        identityFrame = firstFrame + ( targetFrames < frames ? targetFrames : frames ) - 1;
        seen.assign( static_cast<size_t>( frames ), 0 );
    }
    void notePresent( int64_t sourceFrame )
    {
        lastFrame = sourceFrame;
        // r8 fix 1 (adversary A3): the start frame is the frame already on screen when Play began; a present of it (drop-frame
        // Play's first tick can grant under one frame, and the start refresh submits it) is a repeat, never an outside present.
        // r9 (adversary pass 9 A3): only before the first counted present; after it, a present of the start frame is a seek back
        // out of the window: outside (fail closed).
        if( armed() && sourceFrame == windowStart - 1 && distinct == 0 && outside == 0 ) { ++repeats; return; }
        if( !sourceFrameInsideAdmittedWindow( sourceFrame, armed(), windowStart, windowFrames ) ) { ++outside; return; }
        unsigned char &shown = seen[static_cast<size_t>( sourceFrame - windowStart )];
        if( shown ) { ++repeats; return; }
        shown = 1;
        ++distinct;
    }
};
// r8 fix 1 (adversary A4): the distinct window frames shown, credited in full only while the latest present is the identity frame
// (start + N). N distinct frames whose latest present is another one (a backfill after the identity frame) count one short, so the
// capture never stops on, or saves, a frame that is not start + N.
inline int64_t pinnedWindowShownCount( const PinnedWindowPresents &w )
{
    if( !w.armed() || w.distinct < w.target || w.lastFrame == w.identityFrame ) return w.distinct;
    return w.target - 1;
}
// What the present-path stop and the measured-play loop count toward the target: the shown count above, never raw presents.
// r8 fix 1 (adversary A7): once any present fell outside the window the capture can never be met (the exit-11 check fails it
// whatever comes next), so the count is the target: the wait ends at once, on the not-met path, instead of running on while
// consumed() (which never counts a seek) stays under kMeasuredPlayMaxFramesInFlight past the window.
inline int64_t pinnedPresentStopCount( const PinnedWindowPresents &w )
{
    if( w.armed() && w.outside > 0 ) return w.target;
    return pinnedWindowShownCount( w );
}
// The `observed` of the strict check (exit 11): pinnedCaptureObservedFrames over the counted presents (distinct window frames plus
// out-of-window presents; repeats are neither) and the shown count: equal to the target only when there were exactly target
// distinct window frames, the latest present was the identity frame, and no present fell outside the window.
inline int64_t pinnedWindowObservedFrames( int64_t targetPresentedFrames, const PinnedWindowPresents &w )
{
    return pinnedCaptureObservedFrames( targetPresentedFrames, w.distinct + w.outside, pinnedWindowShownCount( w ) );
}
// r8 fix 1 (adversary A1): the unpaced isolated hold (playbackHandling) holds once the counter consumed the required source
// frames. The counter counts the start frame, so that is the playhead on start + required - 1: one short of the pinned window's
// identity frame. A pinned capture holds one frame later (consumed > required), so the identity frame is requested and presented;
// an unpinned run holds exactly as before.
inline bool pinnedUnpacedHoldReached( int64_t targetPresentedFrames, int64_t consumedSourceFrames, int64_t requiredSourceFrames )
{
    return targetPresentedFrames <= 0 || consumedSourceFrames > requiredSourceFrames;
}
// GUI-SMOKE-PACED-STOP-STARVATION-1: a PACED automation measured Play holds its timeline once the required source frames are
// consumed, only while the measured loop that checks the stop is running (armed for this open session), and never for a pinned
// capture (its present path stops Play at exactly N) or an unpaced run (CUDA-HEADROOM-1's hold owns that).
// The scope of that hold, without its reached test: an isolated paced unpinned Play with a requirement, while the loop is armed.
inline bool pacedMeasuredHoldApplies( bool automationIsolated, bool unpacedRequested, bool armedForOpenSession,
                                      int64_t targetPresentedFrames, int64_t requiredSourceFrames )
{
    return automationIsolated && !unpacedRequested && armedForOpenSession && targetPresentedFrames <= 0
        && requiredSourceFrames > 0;
}
inline bool pacedMeasuredHoldReached( bool automationIsolated, bool unpacedRequested, bool armedForOpenSession,
                                      int64_t targetPresentedFrames, int64_t consumedSourceFrames, int64_t requiredSourceFrames )
{
    return pacedMeasuredHoldApplies( automationIsolated, unpacedRequested, armedForOpenSession, targetPresentedFrames,
                                     requiredSourceFrames )
        && consumedSourceFrames >= requiredSourceFrames;
}
// r2 (hub ruling HUB-TICK 20261127T0957Z, closes r1 adversary A1 and A2 on 21b6d81e): the hold above runs BEFORE a tick, so one
// drop-frame tick that crosses the requirement decides where the hold freezes. r1 capped that tick's millisecond span, which cannot
// land exactly: the span is quantised to 1 ms (above 1000 fps one ms is more than a frame: 3000 fps, 22 owed, 8 ms -> 24 frames,
// consumed 75002 of 75000), and the landing is read through two roundings, the counter's floor( position + 1e-9 ) and the render's
// truncation (25 fps, 498.79999999998 + 0.2 = 498.9999999999802: the counter credits 499, the slider shows 498, the hold froze one
// frame short of what it counted). This clamps the ADVANCED POSITION instead, in frames, so it holds at any fps and any span.
//
// The frame that completes the requirement is the counter's high-water mark (after this tick's rebase) plus the frames still owed.
// r3 (hub ruling HUB-TICK 20261127T1152Z, closes adversary A1 on 8b386cb9): the caller passes the counter's REAL high-water mark
// (MainWindow's one reviewed .highWater read in playbackHandling, pinned by tools/repo_hygiene/app_play_scan.py), and the mark after
// the tick's rebase is max( highWater, floor( tickStart + 1e-9 ) ) -- the counter's own rebase rule, so the completing frame is exact
// on forward play, after a rebase, after a backward seek, and after a backward seek that follows an external forward jump. r2's
// estimate from startFrame + consumed - 1 read below the mark there (a jump to 3001, a seek back to 2000, one frame owed: the
// completing frame read 2001, not 3002), cut every tick to about one frame, and timed out (PLAY_SAFETY_TIMEOUT at 65000 ms).
// When the tick lands on or past the completing frame on the counter's rounding, the landing is clamped into [frame, frame + 0.5],
// where both roundings agree on the frame: consumed reaches the requirement exactly and the hold freezes ON the rendered frame. A
// landing already inside that span is returned unchanged (bit for bit).
// Anything else -- a lap (never counted as footage), a backward or non-finite tick, an unarmed counter (consumed 0), no
// requirement, the requirement already met, a landing short of the completing frame -- returns tick.position unchanged.
// MainWindow calls it only while pacedMeasuredHoldApplies.
// r6 (the fork/master merge of PLAYBACK-FPS-METER-MONOTONIC-CLOCK-1, #905): MainWindow passes the tick's correctedStart, the start the
// counter's noteEngineTick reads, and the guard reads whether the tick LAPPED (dropFrameTickLapped), as the counter does: #905's fold of a
// stale Loop start marks a tick wrapped with no lap, and the counter counts that tick's step from correctedStart, so the clamp applies.
inline double pacedMeasuredHoldLanding( double tickStartPosition, const DropFrameTickResult & tick, int64_t counterHighWater,
                                        int64_t consumedSourceFrames, int64_t requiredSourceFrames )
{
    if( dropFrameTickLapped( tick ) || requiredSourceFrames <= 0 || consumedSourceFrames < 1 || consumedSourceFrames >= requiredSourceFrames
     || !std::isfinite( tickStartPosition ) || !std::isfinite( tick.position ) || !( tick.position >= tickStartPosition ) )
        return tick.position;
    // 1 <= consumed < required here: the shortfall is formed in uint64_t, exact for every int64 pair (the signed form overflows)
    const double owed = static_cast<double>( static_cast<uint64_t>( requiredSourceFrames )
                                             - static_cast<uint64_t>( consumedSourceFrames ) );
    const double completingFrame = std::max( static_cast<double>( counterHighWater ), std::floor( tickStartPosition + 1e-9 ) ) + owed;
    if( !( std::floor( tick.position + 1e-9 ) >= completingFrame ) ) return tick.position;
    const double insideFrame = completingFrame + 0.5;
    // r2 (adversary advisory A2 on 8b386cb9): past 2^52 a half frame (and past 2^53 a whole one) is not representable, so the span
    // collapses and the clamp could hand back the start position (no progress); there it passes the tick through unchanged
    if( !( insideFrame > completingFrame ) || !( completingFrame > tickStartPosition ) ) return tick.position;
    if( tick.position < completingFrame ) return completingFrame;   // the epsilon band: counted as the frame, rendered as the one before
    return tick.position > insideFrame ? insideFrame : tick.position;
}
// r6 (the #905 merge): the landing above applied to the tick. #905's readers take the tick's grant from appliedFrames, never from its
// endpoints, so a landing the clamp MOVED also moves appliedFrames, to the move the position made from correctedStart -- the subtraction
// advanceDropFrameTick itself makes on a tick that did not lap, which is the only kind the clamp moves. A landing equal to the tick's
// position (the clamp did not apply) leaves the tick bit for bit as it was; a NaN landing (only from a NaN position) is never applied.
inline void pacedMeasuredHoldLandTick( DropFrameTickResult & tick, double landing )
{
    if( std::isnan( landing ) || landing == tick.position ) return;
    tick.position = landing;
    tick.appliedFrames = landing - tick.correctedStart;
}
// r8 fix 1 (adversary A2): a pinned capture is admitted only when its identity frame start + N exists and lies BEFORE the last frame
// (lastFrameIndex, 0-based) -- the engine's end-of-clip stop can end Play before the last frame's present is credited. Refused
// up front (exit 14) rather than played to a short count. An unpinned run (N <= 0) is never refused here.
inline bool pinnedIdentityFrameAdmitted( int64_t startFrame, int64_t targetPresentedFrames, int64_t lastFrameIndex )
{
    if( targetPresentedFrames <= 0 ) return true;
    if( startFrame < 0 || startFrame > lastFrameIndex ) return false;
    return lastFrameIndex - startFrame > targetPresentedFrames;
}
// Every-frame Play (drop-frame mode off) shows every source frame, so a ready frame never overtakes an older ready one. The
// venue log: the frame skipped by drawFrameReady's forward-only guard was already READY when the next one finished
// (request_state rendering 0, ready slots 1), and the acquire took the newer one first. A paused redraw and unpinned drop-frame
// Play keep the newest ready frame first (a stale frame there is rightly skipped).
// r8 fix 1: a pinned capture's Play too, whatever the drop-frame mode. The measured venue Play ran with drop-frame mode off
// (playback_smoke.start drop_frame=0; the `automation.pacing_isolated ... drop_frame=1` line is logged at gui-smoke-entry, before
// the capture's drop-frame-off setting applies), so the every-frame rule above is what engaged there. Oldest-first for a pinned
// capture in drop-frame mode is a harmless extension for that input (adversary pass 8 A3), not the venue's cause.
inline bool playbackAcquiresOldestReadyFirst( bool playing, bool dropFrameMode, bool pinnedCapture )
{
    return playing && ( !dropFrameMode || pinnedCapture );
}
// RenderFrameThread's ready-slot choice: does the ready slot with candidateSerial replace the one chosen so far (chosenSerial)?
// Newest first is the previous rule exactly (a later serial, or an equal one, replaces).
inline bool readySlotPreferred( bool oldestFirst, bool haveChosen, uint64_t candidateSerial, uint64_t chosenSerial )
{
    if( !haveChosen ) return true;
    return oldestFirst ? candidateSerial < chosenSerial : candidateSerial >= chosenSerial;
}

inline const char *playStopFailureReason( PlayStopState state )
{
    switch( state )
    {
    case PlayStopState::Reached: return "";
    case PlayStopState::EndedEarly: return "SOURCE_FRAMES_SHORT";
    case PlayStopState::SafetyTimeout: return "PLAY_SAFETY_TIMEOUT";
    case PlayStopState::PaceTooSlow: return "PLAY_PACE_TOO_SLOW";
    case PlayStopState::Continue: break;
    }
    return "PLAY_STATE_UNRESOLVED";
}

struct PlayableWindowVerdict
{
    bool ok = false;
    // "" when ok; otherwise a typed reason: CLIP_LENGTH_UNKNOWN | CLIP_TOO_SHORT | PLAY_DURATION_TOO_SHORT |
    // REPLAY_REFUSED.
    const char *reason = "CLIP_LENGTH_UNKNOWN";
    // "clip" when the whole clip is shorter than the requirement, "cut_range" when the clip is long enough
    // but the span from the current position to the cut-out is not, "requested" when the caller's own play
    // window is under the floor. Empty when ok / unknown.
    const char *scope = "";
    double clipSeconds = 0.0;
    double playableSeconds = 0.0;
    double floorSeconds = kStandardMinPlayWindowSeconds;   // minPlayWindowSeconds( native fps ) the window was judged by
    double requiredSeconds = kStandardMinPlayWindowSeconds;
    double requestedSeconds = 0.0;   // the window the caller asked to hold Play for
    int positionFrame = 0;     // 0-based, clamped
    int lastPlayableFrame = 0; // 0-based inclusive: the cut-out frame
    int playableFrames = 0;    // frames positionFrame..lastPlayableFrame inclusive
    // ENFORCE-3: the same window in the unit the engine counts.
    int64_t requiredFrames = 0;        // ceil(max(floor, requested) x NATIVE fps)
    double paceFps = 0.0;              // the engine's real pace (getFramerate(): a persisted override included)
    double wallNeededSeconds = 0.0;    // wall clock the engine needs for requiredFrames at paceFps
    double wallBudgetSeconds = 0.0;    // wall clock the caller's safety net allows
};

// paceFps default: "the engine runs at the clip's native fps" (tests, and callers with no override).
constexpr double kPaceIsNative = 0.0;
// floorSeconds default: minPlayWindowSeconds( fps ) of the clip being judged (HFR-10S-1).
constexpr double kFloorFromNativeFps = -1.0;

// engineCutRangeForPlay -- the range the engine ACTUALLY plays. With the collapsed-range repair enabled (the
// normal state) it is normalizeCutRange(..., repair = true). MLVAPP_F3_DISABLE_CUT_RANGE_REPAIR switches the
// engine's play path to leave the spin boxes untouched (normalizePlaybackCutRangeForLoadedClip returns early),
// so playbackHandling then stops at slider >= the RAW cut-out - 1: no widening of a one-frame or inverted
// range, only the clip end clamps it.
inline CutRange engineCutRangeForPlay( int cutIn, int cutOut, int totalFrames, bool repairEnabled )
{
    if( repairEnabled ) return normalizeCutRange( cutIn, cutOut, totalFrames, true );
    CutRange raw;
    if( totalFrames <= 0 ) return raw;
    raw.valid = true;
    raw.cutIn = std::max( 1, std::min( cutIn, totalFrames ) );
    raw.cutOut = std::max( 1, std::min( cutOut, totalFrames ) );
    return raw;
}

// REFERENCE-FRAME-PRESENTED-COUNT-LOOP-EXIT-1 r9 (adversary pass 9 A1): the last frame (0-based) a pinned capture's identity
// admission (pinnedIdentityFrameAdmitted) judges against -- the last frame of the range the engine plays and the play gate
// (checkPlayableWindow) judges, never the raw cut-out: with the collapsed-range repair on, a collapsed or inverted range plays to the
// clip end. -1 when there is no valid range (no clip): every pinned capture is then refused (fail closed).
inline int pinnedAdmissionLastFrame( int cutIn, int cutOut, int totalFrames, bool repairEnabled )
{
    const CutRange range = engineCutRangeForPlay( cutIn, cutOut, totalFrames, repairEnabled );
    return range.valid ? range.cutOut - 1 : -1;
}

// evaluatePlayableWindow -- pure. positionFrame is the 0-based slider position; cutIn/cutOut are the raw
// spinBoxCutIn/spinBoxCutOut values (1-based, Out inclusive: playbackHandling stops at slider >= cutOut-1).
// The range is the one the engine plays (engineCutRangeForPlay; the collapsed-range repair is on unless
// the caller says the engine has it disabled), so the window measured here is the window that would really
// play. requestedSeconds is the window the CALLER will hold Play for; it must itself reach floorSeconds.
//
// ENFORCE-3: the window is measured in SOURCE FRAMES at the clip's NATIVE fps (ceil(20 x fps) of them), and
// the engine must be able to consume them at its ACTUAL pace (paceFps = getFramerate(), a persisted fpsOverride
// included) inside the caller's wall-clock safety budget -- else PLAY_PACE_TOO_SLOW, before Play. Advancing
// from the start frame to the Nth frame takes N-1 steps, so wallNeeded = (required - 1) / pace.
// HFR-10S-1: floorSeconds defaults to minPlayWindowSeconds( fps ) -- 10 s for an HFR clip, 20 s otherwise or unknown.
inline PlayableWindowVerdict evaluatePlayableWindow(
    int positionFrame, int cutIn, int cutOut, int totalFrames, double fps,
    double requestedSeconds, double floorSeconds = kFloorFromNativeFps,
    bool collapsedRangeRepairEnabled = true, double paceFps = kPaceIsNative,
    PlayPaceMode paceMode = PlayPaceMode::Gated )
{
    PlayableWindowVerdict v;
    if( floorSeconds == kFloorFromNativeFps ) floorSeconds = minPlayWindowSeconds( fps );
    v.floorSeconds = floorSeconds;
    v.requiredSeconds = std::max( floorSeconds, requestedSeconds );
    v.requestedSeconds = requestedSeconds;
    if( !( requestedSeconds + 1e-9 >= floorSeconds ) )
    {
        // The caller's own play window (its stop timer / hold) is under the floor: refused before Play,
        // whatever the clip -- 20 s of footage being available does not make a 1 s Play a 20 s Play.
        v.reason = "PLAY_DURATION_TOO_SHORT";
        v.scope = "requested";
        return v;
    }
    if( totalFrames <= 0 || !( fps > 0.0 ) )
    {
        return v; // CLIP_LENGTH_UNKNOWN, fail closed
    }

    v.clipSeconds = static_cast<double>( totalFrames ) / fps;
    const CutRange range = engineCutRangeForPlay( cutIn, cutOut, totalFrames, collapsedRangeRepairEnabled );
    v.positionFrame = clampFrameIndex( positionFrame, totalFrames );
    v.lastPlayableFrame = lastFrameIndex( range );
    v.playableFrames = v.lastPlayableFrame >= v.positionFrame
        ? v.lastPlayableFrame - v.positionFrame + 1
        : 0;
    v.playableSeconds = static_cast<double>( v.playableFrames ) / fps;
    v.requiredFrames = requiredSourceFrames( fps, v.requiredSeconds );
    // Pace: the engine must be able to consume requiredFrames inside the caller's safety budget. Computed before
    // any verdict so even a refusal reports the pace the gate measured with.
    v.paceFps = paceFps == kPaceIsNative ? fps : paceFps;
    v.wallBudgetSeconds = static_cast<double>( playSafetyMs( requestedSeconds, paceMode ) ) / 1000.0;
    v.wallNeededSeconds = v.paceFps > 0.0
        ? static_cast<double>( std::max<int64_t>( 0, v.requiredFrames - 1 ) ) / v.paceFps
        : 0.0;

    if( v.playableFrames < v.requiredFrames )
    {
        v.reason = "CLIP_TOO_SHORT";
        v.scope = v.clipSeconds + 1e-9 < v.requiredSeconds ? "clip" : "cut_range";
        return v;
    }
    if( !( v.paceFps > 0.0 ) || v.wallNeededSeconds > v.wallBudgetSeconds + 1e-9 )
    {
        v.reason = "PLAY_PACE_TOO_SLOW";
        v.scope = "pace";
        return v;
    }
    v.ok = true;
    v.reason = "";
    return v;
}

// A --presented-frames target ends playback EARLY, after N presented frames: it is itself a play window of
// N / fps seconds and must reach the floor (a pinned-frame run of 24 frames would play ~1 s). 0 = no early stop.
// The floor is the clip's own: minPlayWindowSeconds( fps ) (HFR-10S-1).
inline bool presentedFramesTargetReachesFloor( int targetPresentedFrames, double fps )
{
    if( targetPresentedFrames <= 0 ) return true;
    return fps > 0.0 && static_cast<double>( targetPresentedFrames ) / fps + 1e-9 >= minPlayWindowSeconds( fps );
}

// ProgrammaticPlayLedger -- pure. One per process. admit() is the only way a programmatic Play is allowed:
// the window must pass AND no programmatic Play may have been admitted before (replay refused).
struct ProgrammaticPlayLedger
{
    int admitted = 0;
    int refused = 0;
    const char *lastRefusalReason = "";

    bool admit( const PlayableWindowVerdict &window )
    {
        if( !window.ok )
        {
            ++refused;
            lastRefusalReason = window.reason;
            return false;
        }
        if( admitted >= 1 )
        {
            ++refused;
            lastRefusalReason = "REPLAY_REFUSED";
            return false;
        }
        ++admitted;
        return true;
    }
};

// r2 (fable H7): the Look Assist settle's warm-up Play is a programmatic Play, and the process admits exactly one. The
// toggle exercise settles twice (load, then recheck after the off/on click); the second settle must NOT ask for another
// Play -- it would be REPLAY_REFUSED (exit 14) and the Auto mode could never pass. It waits for the diagnostics the
// first Play's warm-up already produced instead; if they are not valid it fails typed on the diagnostics wait.
inline bool lookAssistSettleNeedsOwnPlay( int admittedPlays ) { return admittedPlays < 1; }

// ENFORCE-4: the exit verdict of an automation Play (the MLVAPP_AUTOPLAY_SECONDS hook). It is a LATCH that fails
// CLOSED: armPending() the moment the Play is requested (before it is even admitted) leaves it failing (kFailExitCode),
// and only consumption -- resolve( Reached ) -- clears it. The process exit code is read from it (main.cpp), so an app
// that is closed (closeEvent -> quit) before the poll resolves, or that never gets to the poll, exits non-zero: a
// verdict that starts at 0 and is set by a timer is a verdict a close beats.
class AutomationVerdictLatch
{
public:
    static constexpr int kFailExitCode = 14;
    int exitCode() const { return m_exitCode; }
    bool pending() const { return m_exitCode != 0; }
    // ENFORCE-4 r2 (fable H3): STICKY. True from the moment an automation Play was requested and for the rest of the
    // process, even after the verdict resolved Reached. Automation runs never block on a prompt: closeEvent skips the
    // "save the session?" dialog while this is true (that dialog is what kept the autoplay hook from exiting offscreen).
    bool armed() const { return m_armed; }
    void armPending() { m_armed = true; m_exitCode = kFailExitCode; }
    void fail() { m_armed = true; m_exitCode = kFailExitCode; }
    void resolve( PlayStopState state ) { m_exitCode = state == PlayStopState::Reached ? 0 : kFailExitCode; }
private:
    int m_exitCode = 0;
    bool m_armed = false;
};

// ENFORCE-4 r2 (sol BLOCKER, "a receipt counts only if THIS invocation of the app wrote it, for THIS run"): a launcher
// hands the app a per-run nonce (MLVAPP_RUN_NONCE) and the app echoes it on every receipt it writes (the profile JSON's
// metadata.run_nonce, the playback_smoke.summary run_nonce=). The launcher accepts the receipt only when the echoed
// nonce is the one it generated, so a receipt left by an earlier run, or by an app that exited 0 without playing
// (--help), can never be judged. An unset or malformed nonce is written as noRunNonce(), which no launcher generates.
inline const char *noRunNonce() { return "none"; }

inline std::string sanitizeRunNonce( const char *raw )
{
    if( raw == nullptr ) return noRunNonce();
    const std::string value( raw );
    // the nonce is printed on a whitespace-delimited log line and into JSON: letters and digits only, 8..64 of them
    if( value.size() < 8 || value.size() > 64 ) return noRunNonce();
    for( char c : value )
    {
        const bool alnum = ( c >= '0' && c <= '9' ) || ( c >= 'a' && c <= 'z' ) || ( c >= 'A' && c <= 'Z' );
        if( !alnum ) return noRunNonce();
    }
    return value;
}

struct InitialCutRangePlan
{
    int sourceCutIn = 0;
    int sourceCutOut = 0;
    CutRange normalized;
    bool applyRange = false;
    bool logRepairDisabled = false;
};

// initialCutRangeForLoadedClip -- pure policy for MainWindow::initCutInOut(frames).
// A newly loaded clip's initial cut range comes ONLY from the clip's own receipt (when
// hasReceipt && !receiptNeverLoaded) or the clip's full-length default (1, totalFrames) --
// NEVER from whatever stale spinBoxCutIn/spinBoxCutOut values the previous clip left in the UI.
// With repairDisabled (MLVAPP_F3_DISABLE_CUT_RANGE_REPAIR=1):
//   - a fresh clip (no prior loaded receipt) still initializes to (1, totalFrames);
//   - an existing loaded receipt whose stored cut range needs repair logs repair-disabled
//     and leaves the range unrepaired (applyRange = false, logRepairDisabled = true).
inline InitialCutRangePlan initialCutRangeForLoadedClip(
    int totalFrames,
    bool hasReceipt,
    bool receiptNeverLoaded,
    int receiptCutIn,
    int receiptCutOut,
    bool repairDisabled = false )
{
    InitialCutRangePlan plan;
    if( totalFrames <= 0 ) return plan;

    const bool useReceipt = hasReceipt && !receiptNeverLoaded;
    plan.sourceCutIn = useReceipt ? receiptCutIn : 1;
    plan.sourceCutOut = useReceipt ? receiptCutOut : totalFrames;
    plan.normalized = normalizeCutRange( plan.sourceCutIn, plan.sourceCutOut, totalFrames );
    if( !plan.normalized.valid ) return plan;

    if( repairDisabled && plan.normalized.changed )
    {
        plan.logRepairDisabled = true;
        plan.applyRange = false;
    }
    else
    {
        plan.applyRange = true;
    }
    return plan;
}

} // namespace playback_frame_range

#endif // PLAYBACKFRAMERANGE_H
