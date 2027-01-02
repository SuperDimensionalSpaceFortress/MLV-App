/*!
 * \file PlaybackSourceAdvanceTracker.h
 * \brief Measures how fast the playback TIMELINE moves, as opposed to how many
 *        new pictures reach the screen -- extracted so it can be unit-tested
 *        without the GUI (PLAYBACK-HFR-CONFORM-DEFAULT-1 item 8).
 *
 * The new-frame swap counter counts presents. A timeline running at 1.4x can
 * still present ~24 new frames a second by skipping source frames, so the
 * conform acceptance also needs (a) source frames advanced per wall-clock
 * second and (b) the largest jump between consecutively presented source
 * frames (1 == every source frame shown), loop wrap excluded.
 */

#ifndef PLAYBACKSOURCEADVANCETRACKER_H
#define PLAYBACKSOURCEADVANCETRACKER_H

#include <cstdint>

class PlaybackSourceAdvanceTracker
{
public:
    void reset() { *this = PlaybackSourceAdvanceTracker(); }

    /*! \param nowSeconds monotonic time of this presentation
     *  \param frame the presented source frame (0-based)
     *  \param wrapsCrossed how many loop wraps lie between the previous presented
     *         frame and this one (cut range [cutInIndex, cutOutIndex]); 0 = not a
     *         wrap (presentationLoopWraps; true / false read as 1 / 0). Each wrap
     *         is credited one cut width (r19, adversary A1 on 924d3d6f), the
     *         non-drop Loop wrap's step from the cut's last frame to cut-in.
     *         That is a test convenience only: MainWindow credits each wrap the
     *         width the engine recorded when it made it, through the overload
     *         below (r21: a drop-frame wrap moves back one frame less,
     *         DropFrameTickResult::wrapWidth, and a non-drop wrap from past a
     *         Cut Out moved under the playhead moves back further,
     *         playback_frame_range::loopWrapWidth).
     *  \param cutInIndex first frame index of the loop range
     *  \param cutOutIndex last frame index of the loop range */
    void notePresented( double nowSeconds, int frame, int wrapsCrossed,
                        int cutInIndex, int cutOutIndex )
    {
        const int64_t width = static_cast<int64_t>( cutOutIndex ) - cutInIndex + 1;
        notePresented( nowSeconds, frame, wrapsCrossed, width * wrapsCrossed );
    }

    /*! r20 (adversary A1 on ce603f37): the same, with the total cut width of the wraps crossed as each had it when the
     *  engine made it (PlaybackWrapRecorder::engineWrapsWidth), not the cut range as it stands at this presentation. */
    void notePresented( double nowSeconds, int frame, int wrapsCrossed, int64_t wrapsCrossedWidth )
    {
        if( m_presented == 0 )
        {
            m_firstTime = nowSeconds;
            m_firstFrame = frame;
        }
        else if( m_rebasePending )
        {
            // PLAYBACK-STALE-POSITION-FOLD-CONTRACT-1 r1: the first presentation after a correction (noteRebase). Only its travel
            // from the corrected frame is credited; a backward step or a repeat from there is neither counted nor booked.
            if( wrapsCrossed > 0 ) m_wraps += static_cast<uint64_t>( wrapsCrossed );
            const int64_t distance = static_cast<int64_t>( frame ) + wrapsCrossedWidth - m_lastFrame;
            if( distance > 0 )
            {
                m_advanced += distance;
                if( wrapsCrossedWidth == 0 && distance > m_maxJump ) m_maxJump = static_cast<int>( distance );
            }
        }
        else if( wrapsCrossed > 0 )
        {
            m_wraps += static_cast<uint64_t>( wrapsCrossed );
            const int64_t distance = frame + wrapsCrossedWidth - m_lastFrame;
            if( distance > 0 ) m_advanced += distance;
        }
        else if( frame > m_lastFrame )
        {
            const int jump = frame - m_lastFrame;
            m_advanced += jump;
            if( jump > m_maxJump ) m_maxJump = jump;
        }
        else if( frame < m_lastFrame )
        {
            ++m_backward;
        }
        else
        {
            ++m_repeats;
        }
        m_lastTime = nowSeconds;
        m_lastFrame = frame;
        m_rebasePending = false;
        ++m_presented;
    }

    /*! PLAYBACK-STALE-POSITION-FOLD-CONTRACT-1 r1 (sol r9 B1 + B2): the engine CORRECTED the timeline's position to \a frame (a
     *  stale drop-frame start folded into the Loop cut, or clamped onto the cut's last frame) before the presentation that comes
     *  next. That move is not playback: the baseline resets to \a frame, and the next presentation credits only its travel from
     *  there. Before the first presentation there is no baseline to move, and nothing happens. */
    void noteRebase( int frame )
    {
        if( m_presented == 0 ) return;
        m_lastFrame = frame;
        ++m_rebases;
        m_rebasePending = true;
    }
    uint64_t rebases() const { return m_rebases; }

    uint64_t presented() const { return m_presented; }
    int64_t advancedFrames() const { return m_advanced; }
    /*! HFR-NATIVE-60FPS-FULLRES-1 r29 (adversary A2 on cf403dba): the first and the last frame credited, -1 before any. The
     *  conform line prints them so the venue judge sees the presented coverage's ends, not only its length. */
    int firstFrame() const { return m_presented > 0 ? m_firstFrame : -1; }
    int lastFrame() const { return m_presented > 0 ? m_lastFrame : -1; }
    /*! Largest forward jump between consecutive presented frames, wrap excluded. */
    int maxJump() const { return m_maxJump; }
    uint64_t wraps() const { return m_wraps; }
    uint64_t backwardJumps() const { return m_backward; }
    uint64_t repeatedFrames() const { return m_repeats; }
    double spanSeconds() const
    {
        return m_presented > 1 ? m_lastTime - m_firstTime : 0.0;
    }
    /*! Source frames advanced per wall-clock second between the first and last
     *  presentation; 0 when fewer than two frames or no elapsed time. */
    double sourceFps() const
    {
        const double span = spanSeconds();
        return span > 0.0 ? static_cast<double>( m_advanced ) / span : 0.0;
    }

private:
    uint64_t m_presented = 0;
    int64_t m_advanced = 0;
    int m_maxJump = 0;
    uint64_t m_wraps = 0;
    uint64_t m_backward = 0;
    uint64_t m_repeats = 0;
    uint64_t m_rebases = 0;
    bool m_rebasePending = false;
    int m_lastFrame = 0;
    int m_firstFrame = 0;
    double m_firstTime = 0.0;
    double m_lastTime = 0.0;
};

/*! HFR-NATIVE-60FPS-FULLRES-1 r29 (adversary A1 on cf403dba, A2 on 4201a437): the conform tracker is credited when a surface
 *  PAINTS a frame, never when the frame is handed to it. The GL window (requestUpdate), the GL viewport (update()) and the CPU
 *  pixmap item (the scene's queued update) all paint later than MainWindow::finishPresentedFrame, and a submission before that
 *  paint replaces the frame, so a hand-off credit read 100, 101, 102 and max_jump=1 while the screen showed 100 then 102.
 *
 *  One submission waits at a time: each surface holds one pending frame, and the next submission replaces it. A paint of the
 *  waiting serial credits its frame at the paint's time. A newer submission, or a paint of a newer serial, before that paint
 *  means the waiting frame never reached the screen: it is SUPERSEDED, never credited, and the loop wraps it carried pass to
 *  the next submission (they were crossed all the same). A paint can land before its hand-off is recorded (a synchronous
 *  paint inside the present), so the newest painted serial is kept and a later hand-off OF THAT SERIAL is credited at once
 *  (one below it was replaced by that paint: superseded).
 *  A submission without a serial (0) can never be matched to a paint: it is never credited (unverified), so a route that does
 *  not report its paints fails conform instead of passing it on hand-offs. */
class PlaybackPaintCreditLedger
{
public:
    void reset() { *this = PlaybackPaintCreditLedger(); }

    /*! \a serial the request serial the surface was handed, \a frame the source frame, \a wrapsCrossed and \a wrapsCrossedWidth
     *  as for PlaybackSourceAdvanceTracker::notePresented, computed at the hand-off. */
    void noteSubmitted( uint64_t serial, int frame, int wrapsCrossed, int64_t wrapsCrossedWidth,
                        PlaybackSourceAdvanceTracker &tracker )
    {
        noteSubmitted( serial, frame, wrapsCrossed, wrapsCrossedWidth, false, 0, tracker );
    }

    /*! PLAYBACK-STALE-POSITION-FOLD-CONTRACT-1 r1: the same, where \a rebase says the engine corrected the position to
     *  \a rebaseFrame before this frame (playback_frame_range::paintCreditHandOff); the credit rebases the tracker there first. */
    void noteSubmitted( uint64_t serial, int frame, int wrapsCrossed, int64_t wrapsCrossedWidth, bool rebase, int rebaseFrame,
                        PlaybackSourceAdvanceTracker &tracker )
    {
        if( m_waiting ) supersede();
        m_frame = frame;
        m_wraps = wrapsCrossed + m_carriedWraps;
        // r1: a NEW rebase drops the carried wrap width (that travel came before the correction) and keeps the carried count; a
        // pending rebase carried from a superseded or unverified submission stays, the newest rebase frame winning
        m_wrapsWidth = wrapsCrossedWidth + ( rebase ? 0 : m_carriedWrapsWidth );
        m_rebase = rebase || m_carriedRebase;
        m_rebaseFrame = rebase ? rebaseFrame : m_carriedRebaseFrame;
        m_carriedWraps = 0;
        m_carriedWrapsWidth = 0;
        m_carriedRebase = false;
        m_carriedRebaseFrame = 0;
        ++m_submitted;
        if( serial == 0 )
        {
            ++m_unverified;
            m_carriedWraps = m_wraps;   // never credited: its wraps go to the next frame that is
            m_carriedWrapsWidth = m_wrapsWidth;
            m_carriedRebase = m_rebase;   // r1: and so does its rebase
            m_carriedRebaseFrame = m_rebaseFrame;
            m_rebase = false;
            return;
        }
        m_serial = serial;
        m_waiting = true;
        // fix iteration 1 (adversary A3 on 88eea505): only the exact serial the surface last painted is credited at once; one below it was
        // replaced on the surface by that newer paint and never reached the screen
        if( m_paintedValid && serial == m_paintedSerial ) credit( m_paintedTime, tracker );
        else if( m_paintedValid && serial < m_paintedSerial ) supersede();
    }

    /*! A surface painted the frame it was handed under \a serial (its newest), at \a nowSeconds. */
    void notePainted( uint64_t serial, double nowSeconds, PlaybackSourceAdvanceTracker &tracker )
    {
        if( serial == 0 ) return;
        if( !m_paintedValid || serial > m_paintedSerial )
        {
            m_paintedSerial = serial;
            m_paintedTime = nowSeconds;
            m_paintedValid = true;
        }
        if( !m_waiting ) return;
        if( serial == m_serial ) credit( nowSeconds, tracker );
        else if( serial > m_serial ) supersede();   // a later frame reached the screen first
    }

    uint64_t submitted() const { return m_submitted; }
    uint64_t credited() const { return m_credited; }
    uint64_t superseded() const { return m_superseded; }
    uint64_t unverified() const { return m_unverified; }
    /*! A submission is still waiting for its paint. */
    bool waiting() const { return m_waiting; }

private:
    void credit( double nowSeconds, PlaybackSourceAdvanceTracker &tracker )
    {
        if( m_rebase ) tracker.noteRebase( m_rebaseFrame );   // r1: the correction is a new baseline, never travel
        tracker.notePresented( nowSeconds, m_frame, m_wraps, m_wrapsWidth );
        m_waiting = false;
        m_rebase = false;
        ++m_credited;
    }
    void supersede()
    {
        m_waiting = false;
        ++m_superseded;
        m_carriedWraps = m_wraps;
        m_carriedWrapsWidth = m_wrapsWidth;
        m_carriedRebase = m_rebase;   // r1: a correction crossed all the same; the next frame credited rebases there
        m_carriedRebaseFrame = m_rebaseFrame;
        m_rebase = false;
    }

    bool m_waiting = false;
    uint64_t m_serial = 0;
    int m_frame = 0;
    int m_wraps = 0;
    int64_t m_wrapsWidth = 0;
    int m_carriedWraps = 0;
    int64_t m_carriedWrapsWidth = 0;
    bool m_rebase = false;
    int m_rebaseFrame = 0;
    bool m_carriedRebase = false;
    int m_carriedRebaseFrame = 0;
    bool m_paintedValid = false;
    uint64_t m_paintedSerial = 0;
    double m_paintedTime = 0.0;
    uint64_t m_submitted = 0;
    uint64_t m_credited = 0;
    uint64_t m_superseded = 0;
    uint64_t m_unverified = 0;
};

/*! r29: the one place a display surface reports a paint. GpuDisplayWindow::paintGL (its serial promotion),
 *  GpuDisplayViewport::paintGL (m_paintedSerial) and GraphicsZoomView::paintEvent (m_pixmapPaintedSerial) call notePainted with
 *  the serial they just drew; MainWindow installs the sink that feeds its PlaybackPaintCreditLedger. No sink, no effect. */
namespace playback_paint_credit
{
using Sink = void (*)( void *context, uint64_t serial );
struct SinkSlot { Sink sink = nullptr; void *context = nullptr; };
inline SinkSlot &sinkSlot() { static SinkSlot slot; return slot; }
inline void setSink( Sink sink, void *context ) { SinkSlot &slot = sinkSlot(); slot.sink = sink; slot.context = context; }
/*! r29 fix iteration 2 (adversary A1 on 07226bc0): a paint inside an offscreen grab (QWidget::grab of the viewport, which renders the
 *  GL viewport's FBO or the scene into a pixmap without composing it; the GL window's capture paintGL before its swap) is not a display.
 *  While a scope is open, reports are dropped; the frame stays waiting and the normal paint that follows credits it. GUI thread only. */
inline int &offscreenDepth() { static int depth = 0; return depth; }
class OffscreenPaintScope
{
public:
    OffscreenPaintScope() { ++offscreenDepth(); }
    ~OffscreenPaintScope() { --offscreenDepth(); }
    OffscreenPaintScope( const OffscreenPaintScope & ) = delete;
    OffscreenPaintScope &operator=( const OffscreenPaintScope & ) = delete;
};
/*! r30 (adversary A1 on 71104385, Dot B1): whether a paint now reaches the screen (no OffscreenPaintScope is open). */
inline bool paintIsComposed() { return offscreenDepth() == 0; }
inline void notePainted( uint64_t serial )
{
    if( !paintIsComposed() ) return;
    const SinkSlot slot = sinkSlot();
    if( slot.sink && serial != 0 ) slot.sink( slot.context, serial );
}

/*! r30 (adversary A1 on 71104385, Dot B1): the serial a surface last painted ON SCREEN. The conform gate's paint check (each surface's
 *  paint-pending query, MainWindow::conformDisplayedFramePaintPending) reads this, never the surface's raw painted serial: an offscreen
 *  grab promotes that one (it must, so a capture names the content it read back), and the gate then opened on a frame never composed
 *  (100 painted, 101 grabbed offscreen, 102 replacing 101). A paint inside an OffscreenPaintScope changes nothing here. GUI thread only. */
class ComposedPaintSerial
{
public:
    void reset() { m_serial = 0; m_valid = false; }
    /*! A paint drew the frame handed over under \a serial (0 = content without a serial). Ignored inside an OffscreenPaintScope. */
    void notePaint( uint64_t serial )
    {
        if( !paintIsComposed() ) return;
        m_serial = serial;
        m_valid = serial != 0;
    }
    /*! A paint drew no frame (nothing to present). Ignored inside an OffscreenPaintScope. */
    void noteCleared()
    {
        if( paintIsComposed() ) m_valid = false;
    }
    /*! Whether the frame handed over under \a serial is still to be composed, the surface's newest hand-off being \a handedOverSerial:
     *  false for no serial or one never handed over (\a handedOverSerial below it); otherwise until a composed paint drew it or later. */
    bool pendingFor( uint64_t handedOverSerial, uint64_t serial ) const
    {
        if( serial == 0 || handedOverSerial < serial ) return false;
        // EVERY-FRAME-PREP-PENDING-OVERWRITE-1 r3 fix iteration 2 (adversary A3 on 6cf8a9b4): the surface's NEWEST hand-off is painted
        // only when a composed paint drew THAT serial. Serials are not hand-off order (a Cut In moved below a retained lookahead frame
        // hands 102 over after 105), so a composed 105 never stands for a later-handed 102.
        if( serial == handedOverSerial ) return !( m_valid && m_serial == serial );
        return !( m_valid && m_serial >= serial );
    }
    uint64_t serial() const { return m_serial; }
    bool valid() const { return m_valid; }

private:
    uint64_t m_serial = 0;
    bool m_valid = false;
};
}

/*! HFR-NATIVE-60FPS-FULLRES-1-MERGE-MASTER r16 (adversary A1 on ff41b4fa), rule rewritten in r20: how many loop wraps a
 *  presentation lands, for notePresented's `wrapsCrossed`. The presented-frame inference
 *  (playback_frame_range::isContactSheetLoopWrapTransition) misses a genuine wrap whenever dropped frames leave the last
 *  presented frame more than 8 frames short of the cut-out (Loop + drop-frame, cut 1..720, 700 -> 0 jumps back by 700,
 *  under its 711), and over a cut range narrower than its tolerance it calls any backward seek a wrap (r16 re-pass A2 on
 *  215bd10e: cut 1..8, the seek 5 -> 4 credited 7 frames). So the ENGINE's wrap count (PlaybackWrapRecorder::engineWraps,
 *  noted by the wrap branches in MainWindow::playbackHandling) is the authority, as it already is for the summary's
 *  wrap_count, and an engine wrap belongs to ONE presented transition only.
 *
 *  The rule: a presentation lands the pending wraps that came before the request that made it the timeline's position,
 *  min(requestEngineWraps, liveEngineWraps) - consumedEngineWraps, one cut width per wrap. Direction decides nothing,
 *  because the engine notes a wrap BEFORE it requests the frame the wrap lands on, so a stamp below a wrap proves the
 *  frame is not that wrap's landing:
 *  - in flight: 718, 719 (stamp 0, its draw's own early/tail advance wraps the engine first, live 1), 0 (stamp 1). The
 *    wrap stays pending across 719 and 0 lands it (r17, adversary A1 on 6451a8d9). The measured Play's FIRST presentation
 *    behaves the same but has no transition: it consumes the wraps before its request and is credited none (r18,
 *    adversary A1 on 26f235a4; r16 re-pass A1 on c9b4ca5e).
 *  - a backward seek: cut 0..7, 5, then 4 (stamp 0) whose draw wraps the engine (live 1), then the landing 2 (stamp 1). 4
 *    is an ordinary backward jump and leaves the wrap pending: 2 is credited 2 + 8 - 4 = 6 (r20, adversary A2 on dbeb9424:
 *    a "backward means landing" branch took the wrap and credited 4 + 8 - 5 = 7).
 *  - a forward landing: Loop + Drop Frame, cut 0..7, 3 -> wrap -> 5 (stamp 1) travelled 5 + 7 - 3 = 9 frames, never a
 *    forward jump of 2 (r19, sol r18 B1, catalogue M-HFR-FORWARD-WRAP). The drop-frame tick moves back by cutOut - cutIn =
 *    7, and that is the width the wrap is credited (r21, key3 M-HFR-DROP-WRAP-WIDTH: 818dd037 credited 8, so 10).
 *  - several wraps: 5 -> wrap -> 1 (stamp 1) -> wrap -> 3 (stamp 2) is 4 + 10 = 14 frames and 2 wraps; 2 -> two wraps -> 4
 *    (stamp 2) is 4 + 2 x 8 - 2 = 18 (r19, adversary A1 on 924d3d6f). A wrap after a landing's request stays pending for
 *    the next frame that crosses it.
 *  A request after a pending wrap whose landing was never presented, a seek included, lands that wrap: the timeline did
 *  cross it, and the frame is the first presented from beyond it.
 *  consumedEngineWraps is the caller's running count: set to the live count when the measured Play starts, it only ever
 *  rises, never above the live count.
 *  \param requestEngineWraps a non-lookahead frame's PresentationContext::engineWrapsAtRequest, or a presented lookahead's
 *         presentationAcceptedLookaheadStamp, which MainWindow::drawFrameReady writes there
 *  \param havePrevious a frame was presented before this one in the measured Play */
inline int presentationLoopWraps( int liveEngineWraps, int requestEngineWraps, int &consumedEngineWraps,
                                  bool havePrevious )
{
    const int beforeRequest = requestEngineWraps < liveEngineWraps ? requestEngineWraps : liveEngineWraps;
    const int crossed = beforeRequest > consumedEngineWraps ? beforeRequest - consumedEngineWraps : 0;
    consumedEngineWraps += crossed;
    return havePrevious ? crossed : 0;
}

/*! r20 (adversary A1 on dbeb9424, closing A1 on eb5af034 and on 1df419eb): the request stamp of a presented playback
 *  LOOKAHEAD frame. It is rendered ahead of the timeline and stamped with the wrap count of the request that spawned it,
 *  which can predate a wrap the timeline crossed before reaching it (cut 0..3, 0 presented, cached 1 stamped 0, the engine
 *  wraps and lands on 1). MainWindow::drawFrameReady drops a lookahead frame unless it IS the engine's active target, so a
 *  presented lookahead is the timeline's position at that check, and the live count there, read before that draw's own
 *  early/tail advance can move the target or the count, is the wraps before its landing. A record of the engine's last
 *  request (dbeb9424) lost this when that advance requested the next frame first, and read advanced 1, wraps 0 where
 *  1 + 4 - 0 = 5 and 1 are right.
 *  \param contextStamp the frame's own PresentationContext::engineWrapsAtRequest
 *  \param engineWrapsAtAcceptance the live count at drawFrameReady's target check */
inline int presentationAcceptedLookaheadStamp( int contextStamp, int engineWrapsAtAcceptance )
{
    return engineWrapsAtAcceptance > contextStamp ? engineWrapsAtAcceptance : contextStamp;
}

struct AutoSessionSmokeClipSourceCheck
{
    bool played = false;
    int64_t sourceFramesConsumed = 0;
};

inline int64_t autoSessionSmokeClipDeltaFrames( int64_t clipStartConsumed, int64_t currentConsumed )
{
    if( currentConsumed <= 0 ) return 0;
    const int64_t baseline = clipStartConsumed > 0 ? clipStartConsumed : 1;
    const int64_t delta = currentConsumed - baseline;
    return delta > 0 ? delta : 0;
}

inline bool autoSessionSmokeClipConsumedSourceFrames( const AutoSessionSmokeClipSourceCheck &clip )
{
    return !clip.played || clip.sourceFramesConsumed > 0;
}

inline int countAutoSessionSmokeZeroSourceFrameClips( const AutoSessionSmokeClipSourceCheck *clips, int count )
{
    if( !clips || count <= 0 ) return 0;
    int zeros = 0;
    for( int i = 0; i < count; ++i )
    {
        if( !autoSessionSmokeClipConsumedSourceFrames( clips[i] ) ) ++zeros;
    }
    return zeros;
}

inline int autoSessionSmokeSummaryExitCode( int zeroSourceFrameCount )
{
    return zeroSourceFrameCount > 0 ? 2 : 0;
}

#endif // PLAYBACKSOURCEADVANCETRACKER_H
