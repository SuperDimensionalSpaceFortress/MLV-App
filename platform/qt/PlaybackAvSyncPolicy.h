/*!
 * \file PlaybackAvSyncPolicy.h
 * \brief PLAYBACK-AV-SYNC-CONTINUOUS-1: continuous audio/video drift correction while playing (pure, header-only).
 *
 * Audio only plays with Drop Frame Mode ON. After the audio start (StartEngine::sync) the audible content is
 * frameMs(anchorFrame) + (now - anchorPresentMs), where (anchorFrame, anchorPresentMs) is the present the consumer in
 * finishPresentedFrame handed to syncAndPlay. The video timeline does NOT keep wall time: while a frame is still drawing
 * the next tick is cut down to one frame period (playback_native_pace::shapedTickTimeDiffMs, hadPendingAdvance) and the
 * pace guard carries at most one frame of credit (NativePaceGuard::spend, kMaxCarryFrames). So every render stall (the
 * warm-up of a new quality, an Auto quality change, a scale change, a sustained under-pace) is forfeited by the video
 * while the audio runs on: the owner hears the audio drift ahead of the picture.
 *
 * The drift = audio timeline - frameMs(shown frame) (positive: the video is late) is held against a threshold T of 1.5
 * frames (45 ms floor, so frame truncation and present jitter never trigger it), at two points:
 *  - the drop-frame tick, right before its grant (Controller::onTick): it is the tick that holds the credit a stall
 *    accrued (on drawFrameReady's early advance it runs BEFORE the ready frame's present), so it decides
 *  - video late  -> CatchUpVideo: this tick adds the missing frames to its request INSIDE the pace guard's grant (the
 *                   guard stays the ceiling; it is never bypassed), so the timeline jumps to where the audio is.
 *  - the present, before the audio consumer (Controller::onPresent): the drift the viewer sees; it asks for resyncs.
 *                   Hysteresis: a late-video excursion starts at T and keeps catching up until the drift is under T/2.
 *  - video ahead -> ResyncAudio: the audio is re-sought to the present frame (requestPlaybackAudioSync, the conform-gated
 *                   sole writer of m_tryToSyncAudio; the consumer applies it with its duplicate-sync memo).
 *  - catch-ups that do not take effect (the drift still grew by half a frame; kMaxIneffectiveCatchUps in a row)
 *                -> ResyncAudio, cause Ineffective.
 * The guard bounds what a catch-up can do: under a SUSTAINED render latency of L frames (a renderer at 1/L of native) it
 * carries one frame and does not owe the wait for the first present, so the picture cannot be held closer than about
 * L - 1 frames behind. Catch-ups hold that floor (a re-anchored audio would only rebuild it); transient stalls (warm-up,
 * quality or scale change) are repaid in full on the next tick.
 * Every ResyncAudio is rate limited (kMinAudioResyncIntervalMs, and at most kStormMaxAudioResyncs per kStormWindowMs);
 * a refused one is Suppressed. Nothing here reads the audio thread: the audio clock is the wall-clock anchor only.
 * r2 (adversary A4..A6 on 2a06342c): a landing holds the floor when it is within T plus the measured render-latency floor
 * (renderFloorMs), and Ineffective resyncs come at most once per kIneffectiveResyncIntervalMs; the anchor's clock counts
 * only inside its audible window (Eligibility::audibleFromMs, audioEndMs: the queued old output first, nothing past the
 * PCM's end); and a present's drift is read when the frame is shown (ShownStamp: a deferred paint at that paint).
 * r2 passes 4 and 5: a catch-up never crosses the Loop seam (onTick's seamRoomFrames: only the tick's own request wraps);
 * an anchor ahead of the picture (an early wrap whose sync anchored the previous lap) is never chased and the present
 * re-syncs the audio (Cause::Lap); a tick whose start the frame-range fold corrected is sync-pending (MainWindow).
 * r3 (pass 6 on b881e24b): the anchor's clock is read minus the landed sync's late gate open (Eligibility::audioLagMs); the
 * Lap repair runs before the audible-window gate; a deferred (paint-time) sample is used only within kDeferredSampleSlackMs
 * of its paint report (deferredSampleUsable).
 *
 * MLVAPP_PLAYBACK_AV_SYNC: "0" off, "1" on everywhere, unset (or anything else) on interactively and off under automation
 * pacing isolation. Off in legacy audio mode (MLVAPP_PLAYBACK_AUDIO_SYNC_LEGACY=1: its re-seek blocks the GUI thread).
 */

#ifndef PLAYBACKAVSYNCPOLICY_H
#define PLAYBACKAVSYNCPOLICY_H

#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>

namespace playback_av_sync
{

inline constexpr double kThresholdFrames = 1.5;
inline constexpr double kMinThresholdMs = 45.0;
inline constexpr double kHysteresisFraction = 0.5;
inline constexpr double kMaxCatchUpMs = 2000.0;
inline constexpr int kMaxIneffectiveCatchUps = 3;
/*! Must stay above playback_audio_start::kDuplicateSyncWindowMs (static_assert in test_playback_av_sync_policy.cpp):
 *  two resyncs closer than the memo window at one frame would be folded into one by the consumer. */
inline constexpr double kMinAudioResyncIntervalMs = 500.0;
inline constexpr double kStormWindowMs = 2000.0;
inline constexpr int kStormMaxAudioResyncs = 3;
inline constexpr double kSettleTimeoutFrames = 4.0;
inline constexpr double kWarmupWindowMs = 2000.0;
inline constexpr double kStallGapFrames = 4.0;
inline constexpr double kStallGapFloorMs = 150.0;
inline constexpr double kCatchUpLogIntervalMs = 1000.0;
/*! r2 (adversary A4 on 2a06342c): at most one Ineffective audio resync per this interval. */
inline constexpr double kIneffectiveResyncIntervalMs = 4000.0;
/*! AUDIO-SYNC-ANTI-DOUBLING-1: minimum late-video drift (ms) before ineffective catch-ups escalate to an emergency
 *  backward audio resync. Below this floor, audio stays continuous while Drop Frame video catch-ups keep working. */
inline constexpr double kMinIneffectiveAudioResyncDriftMs = 500.0;
/*! r6: booked resyncs kept by the Controller. Each settles before the next can be asked, so live ones are at least
 *  kMinAudioResyncIntervalMs apart, and evicting the oldest of a full set never drops one still inside a limit's window. */
inline constexpr int kBookedResyncCapacity = 16;
static_assert( ( kBookedResyncCapacity - 1 ) * kMinAudioResyncIntervalMs > kIneffectiveResyncIntervalMs
            && ( kBookedResyncCapacity - 1 ) * kMinAudioResyncIntervalMs > kStormWindowMs
            && kBookedResyncCapacity > kStormMaxAudioResyncs,
               "an evicted booking must be past every rate limit's window" );
/*! r2 (adversary pass 4 A4 on 50f4cb3f): a catch-up stops this far short of the Loop seam (the wrap fires AT it). */
inline constexpr double kSeamMarginFrames = 1e-6;
/*! r5 (adversary pass 11 A2 on 489c5da4): the most a catch-up's landing leads the audio (frames); under kThresholdFrames, so a
 *  landing alone never drives the drift to -T. */
inline constexpr double kCatchUpLeadFrames = 1.0;
static_assert( kCatchUpLeadFrames < kThresholdFrames, "a catch-up's lead must stay under the threshold" );

inline bool fpsUsable( double fps ) { return std::isfinite( fps ) && fps > 0.0; }

/*! 1.5 frame periods, never under 45 ms. 0 for a fps that is not finite and positive (ineligible). */
inline double thresholdMs( double fps )
{
    if( !fpsUsable( fps ) ) return 0.0;
    const double t = kThresholdFrames * 1000.0 / fps;
    return t > kMinThresholdMs ? t : kMinThresholdMs;
}

/*! AUDIO-SYNC-ANTI-DOUBLING-1: emergency late-video drift floor for Cause::Ineffective audio resyncs (never under thresholdMs). */
inline double ineffectiveResyncFloorMs( double fps )
{
    const double t = thresholdMs( fps );
    return t > kMinIneffectiveAudioResyncDriftMs ? t : kMinIneffectiveAudioResyncDriftMs;
}

inline double frameMs( double frame, double fps ) { return frame * 1000.0 / fps; }

/*! The audio content audible at \a nowMs after a sync anchored at (\a anchorFrame, \a anchorPresentMs). */
inline double audioTimelineMs( int anchorFrame, double anchorPresentMs, double nowMs, double fps )
{
    return frameMs( static_cast<double>( anchorFrame ), fps ) + ( nowMs - anchorPresentMs );
}

/*! audio - picture at \a nowMs; positive = the video is late. */
inline double driftMs( int anchorFrame, double anchorPresentMs, double nowMs, int displayFrame, double fps )
{
    return audioTimelineMs( anchorFrame, anchorPresentMs, nowMs, fps ) - frameMs( static_cast<double>( displayFrame ), fps );
}

/*! MLVAPP_PLAYBACK_AV_SYNC (\a envValue, null when unset), resolved once at startup. */
inline bool enabledFor( const char *envValue, bool automationPacingIsolated, bool legacyAudio )
{
    if( legacyAudio ) return false;
    if( envValue && std::strcmp( envValue, "0" ) == 0 ) return false;
    if( envValue && std::strcmp( envValue, "1" ) == 0 ) return true;
    return !automationPacingIsolated;
}

/*! An fps override (playback fps != the clip's) is out of scope: the audio runs at the clip's rate. */
inline bool fpsMatchesFor( double playbackFps, double mlvFps )
{
    return fpsUsable( mlvFps ) && std::isfinite( playbackFps )
        && std::fabs( playbackFps - mlvFps ) <= 1e-3 * mlvFps;
}

struct Eligibility
{
    bool enabled = false;
    bool playing = false;
    bool audioOutput = false;
    bool dropFrame = false;
    bool conformAllowsAudio = false;
    bool clipHasAudio = false;
    bool syncPending = false;
    bool fpsMatches = false;
    // adversary A4 on 5a8f73b3: the pace guard has a positive pace, so it is a real ceiling (an unpaced run's grant
    // returns any request unchanged)
    bool paced = false;
    // adversary A3 on 5a8f73b3: this Play's audio start completed and its sink did not fail (the start report): no
    // catch-up chases the clock of an audio stream that never started
    bool audioStarted = false;
    // r2 (adversary A6 on 2a06342c): the anchor's clock is audible only from its handover plus what was queued ahead of it
    // (old output from before a seek), and only while the audio timeline is inside the clip's audio (a PCM track shorter
    // than the clip: the gate clamps to its end and plays nothing). A check outside that window is not measured.
    double audibleFromMs = -std::numeric_limits<double>::infinity();
    double audioEndMs = std::numeric_limits<double>::infinity();
    // r3 (adversary pass 6 A1 on b881e24b): the landed sync's gate opened this late after the clock read that positioned its
    // content (StartReport::contentLagMs): the anchor's clock runs that much ahead of what plays. Not finite: no clock.
    double audioLagMs = 0.0;
};

/*! r3 (adversary pass 6 A3 on b881e24b, and pass 5 A1's priority part): a deferred check samples the clock in a GUI zero timer
 *  after the surface's paint report; the frame was shown between the two. The sample is used only when the timer ran within
 *  this of the report (a GUI descheduled longer, or a timer queued behind other events, measures nothing). */
inline constexpr double kDeferredSampleSlackMs = 8.0;

/*! The deferred sample at \a sampleMs of a frame whose paint was reported at \a paintReportMs: usable when it is no more than
 *  kDeferredSampleSlackMs after the report. Any non-finite input: never. r3 fix iteration 1 (pass 7 A1 on 86546806): the
 *  audible window is NOT applied here (that dropped a prompt Lap repair): onPresent applies it to the report, its shownFromMs. */
inline bool deferredSampleUsable( double paintReportMs, double sampleMs )
{
    if( !std::isfinite( paintReportMs ) || !std::isfinite( sampleMs ) ) return false;
    const double delayMs = sampleMs - paintReportMs;
    return delayMs >= 0.0 && delayMs <= kDeferredSampleSlackMs;
}

/*! r3 fix iteration 1 (adversary pass 7 A6 on 86546806): a synchronous present (painted inside its own hand-off: paintGL, then
 *  the swap) is stamped at the end of the hand-off; that stamp is used only within this of the surface's paint report, which
 *  precedes the swap. One 60 Hz refresh covers a swap that blocks for vsync; a GUI descheduled longer measures nothing. */
inline constexpr double kHandOffAfterPaintSlackMs = 17.0;

/*! r4 fix iteration 1 (adversary pass 10 A1 on 652ebb4e): everything but a known landed lag. The Lap repair needs no lag (it
 *  re-syncs, it measures nothing): a gate opened past the PCM end (NaN lag) must not keep an old-lap anchor for a whole lap. */
inline bool eligibleForLapRepair( const Eligibility &e )
{
    return e.enabled && e.playing && e.audioOutput && e.dropFrame && e.conformAllowsAudio && e.clipHasAudio
        && !e.syncPending && e.fpsMatches && e.paced && e.audioStarted && !( e.audioEndMs <= 0.0 );
}

inline bool eligible( const Eligibility &e )
{
    return eligibleForLapRepair( e ) && std::isfinite( e.audioLagMs );
}

/*! r2 (adversary A6 on 2a06342c): the anchor's content is what plays at \a nowMs (\a audioMs on the audio timeline):
 *  its own output has started and the clip's audio has not ended. r3 (advisory pass 6 A8): a NaN bound is never audible. */
inline bool audibleAt( const Eligibility &e, double nowMs, double audioMs )
{
    return nowMs >= e.audibleFromMs && audioMs < e.audioEndMs;
}

/*! adversary A7 on 5a8f73b3: the drop-frame tick's request with a catch-up added, never past \a maxFrames (the tick's
 *  request bound, playback_fps_meter::kMaxTickFrames) and never a non-finite or negative catch-up. r2 (advisory A7 on
 *  2a06342c): a request already past the bound returns the bound. */
inline double withCatchUp( double requestFrames, double catchUpFrames, double maxFrames )
{
    const double base = requestFrames > maxFrames ? maxFrames : requestFrames;
    if( !std::isfinite( catchUpFrames ) || !( catchUpFrames > 0.0 ) ) return base;
    const double room = maxFrames - base;
    if( !( room > 0.0 ) ) return base;
    return base + ( catchUpFrames < room ? catchUpFrames : room );
}

/*! The share of a tick's granted advance past its own request: the catch-up the guard actually let through. Below
 *  kAppliedEpsilonFrames it is the rounding residue of position arithmetic (adversary A6 on 2e678116), not a catch-up. */
inline constexpr double kAppliedEpsilonFrames = 1e-6;
inline double appliedCatchUpFrames( double grantedFrames, double requestFrames )
{
    const double applied = grantedFrames - requestFrames;
    return std::isfinite( applied ) && applied > kAppliedEpsilonFrames ? applied : 0.0;
}

/*! r10 design machine (b), invariant b-I3 (sol pass 22 A4 on 5ae42410): the time an applied sync anchors to (and the worker
 *  positions the content against) is when its frame was presented, \a handOffMs (the present's hand-off stamp), never the
 *  consumer's later clock \a nowMs; \a nowMs stands in only for a stamp that is not finite, not positive, or in the future. */
inline double presentAnchorMs( double handOffMs, double nowMs )
{
    return ( handOffMs > 0.0 && handOffMs <= nowMs ) ? handOffMs : nowMs;
}

/*! r11 fix iteration 1 (sol adversary pass 25 A3 on c85eced8): a presenter that swapped synchronously and recorded when its swap
 *  returned (\a swapReturnS, mlv_stage_timing_now() seconds; 0 or not finite: none this call) hands the frame off then, not when
 *  the presenter returned (\a presenterReturnS), which can be later (warm-output verification on a reuse hit). A swap stamp after
 *  the presenter's return is no stamp of this call. */
inline double presentHandOffStageTime( double presenterReturnS, double swapReturnS )
{
    return ( swapReturnS > 0.0 && swapReturnS <= presenterReturnS ) ? swapReturnS : presenterReturnS;
}

enum class Action { None, CatchUpVideo, ResyncAudio, Suppressed };
enum class Cause { None, QualityChange, Stall, Warmup, Underpace, AudioBehind, Ineffective, Lap };

inline const char *actionName( Action a )
{
    switch( a )
    {
    case Action::CatchUpVideo: return "catch_up_video";
    case Action::ResyncAudio: return "resync_audio";
    case Action::Suppressed: return "suppressed";
    case Action::None: break;
    }
    return "none";
}

inline const char *causeName( Cause c )
{
    switch( c )
    {
    case Cause::QualityChange: return "quality_change";
    case Cause::Stall: return "stall";
    case Cause::Warmup: return "warmup";
    case Cause::Underpace: return "underpace";
    case Cause::AudioBehind: return "audio_behind";
    case Cause::Ineffective: return "ineffective";
    case Cause::Lap: return "lap";
    case Cause::None: break;
    }
    return "none";
}

struct Decision
{
    Action action = Action::None;
    Cause cause = Cause::None;
    double driftMs = 0.0;
    double thresholdMs = 0.0;
    double catchUpFrames = 0.0;
};

class Controller
{
public:
    /*! The consumer applied a sync at this present: the audio now plays frameMs( \a frame ) at \a presentMs. Ends any
     *  correction in progress (its drift was measured against the old anchor). */
    void anchor( int frame, double presentMs )
    {
        m_anchorValid = frame >= 0 && std::isfinite( presentMs );
        m_anchorFrame = frame;
        m_anchorMs = presentMs;
        resetCorrection();
    }

    /*! The audio stopped, the clip changed, or Play toggled: there is no audio clock to follow. Clears the pending
     *  catch-up, the settle latch, the excursion and the storm ring. */
    void clearAnchor()
    {
        m_anchorValid = false;
        resetCorrection();
        m_bookedCount = 0;   // r6: every booking is dropped (a later landing or refund of one is a no-op)
        m_lastPresentValid = false;
        m_discontinuity = Cause::None;
        m_gapCount = 0;
        m_gapNext = 0;
        m_lastGapMs = 0.0;   // r2 (advisory pass 5 A7): a fresh Play classifies with its own gaps
    }

    /*! r6 (HUB RULING 2026-12-05T15:4xZ; Grok CoS G8; adversary pass 15 A1 on d87805ff): an A/V resync is booked against its rate
     *  limits (the interval, the storm ring, and for Ineffective the 4 s limit) where the consumer APPLIES it, so no window ever
     *  exists in which a resync happened but is not counted. While its ticket is in flight the booking holds every limit at the
     *  present time (nothing is asked until it settles; the audio is not a clock until it lands anyway). landResync() re-stamps it
     *  to the time its own ticket was seen landed (the limits run from when the audio actually resynced: pass 15 A1); refundResync()
     *  removes it exactly once (its ticket failed, or a later seek's sync dropped it; the barrier timed out; abandoned);
     *  clearAnchor() drops them all. Fix iteration 1 (pass 16 A1): a seek's sync never refunds one in flight by itself, since a
     *  ticket read Pending at the seek can still open the gate; only its own outcome decides. Returns the booking's token (never 0), or 0 when nothing
     *  was booked (no anchor, or a time that is not finite). A withdrawn or memo-refused resync never reaches the apply. */
    std::uint64_t bookAppliedResync( Cause cause, double appliedMs )
    {
        if( !m_anchorValid || !std::isfinite( appliedMs ) ) return 0;
        if( m_bookedCount == kBookedResyncCapacity )   // the oldest is past every limit (static_assert below)
        {
            for( int i = 1; i < kBookedResyncCapacity; ++i ) m_booked[i - 1] = m_booked[i];
            --m_bookedCount;
        }
        Booked &b = m_booked[m_bookedCount++];
        b.token = ++m_lastBookedToken;
        b.cause = cause;
        b.ms = appliedMs;
        b.pending = true;
        return b.token;
    }

    /*! r6: the booking's own ticket landed (seen at \a landedMs): the limits run from the landing from now on. A no-op for a
     *  booking already landed or refunded (exactly once). */
    void landResync( std::uint64_t token, double landedMs )
    {
        for( int i = 0; i < m_bookedCount; ++i )
        {
            Booked &b = m_booked[i];
            if( token == 0 || b.token != token || !b.pending ) continue;
            b.pending = false;
            if( std::isfinite( landedMs ) && landedMs > b.ms ) b.ms = landedMs;
            return;
        }
    }

    /*! r6: the resync never happened (its ticket failed, the barrier timed out, a Play start abandoned it): removed once. */
    void refundResync( std::uint64_t token )
    {
        for( int i = 0; i < m_bookedCount; ++i )
        {
            if( token == 0 || m_booked[i].token != token ) continue;
            for( int j = i + 1; j < m_bookedCount; ++j ) m_booked[j - 1] = m_booked[j];
            --m_bookedCount;
            return;
        }
    }

    bool anchorValid() const { return m_anchorValid; }
    int anchorFrame() const { return m_anchorFrame; }
    double anchorMs() const { return m_anchorMs; }

    /*! A known render discontinuity (Auto quality, scale or quality mode change): labels the next catch-up (within
     *  kWarmupWindowMs of the first check that sees it). */
    void noteDiscontinuity( Cause cause )
    {
        m_discontinuity = cause;
        m_discontinuitySeen = false;
    }

    /*! At a present, before the audio consumer: measures the drift the viewer sees, settles a landed catch-up, and asks
     *  for an audio resync (video ahead by T or more; or catch-ups that did not take effect). It never asks for a
     *  catch-up: adversary A1 on 5a8f73b3, drawFrameReady's early advance ticks BEFORE it presents the ready frame, so a
     *  catch-up asked for here would only reach the tick after the one that holds a stall's credit (onTick decides). */
    /*! r3 fix iteration 1 (adversary pass 7 A1/A6 on 86546806): \a shownFromMs is the earliest time the frame could have been
     *  shown (a paint report before the swap or the timer; NaN: \a nowMs). The audible window applies to it, so a frame that
     *  may have been shown before the anchor was audible is not measured; the Lap repair runs before that gate. */
    Decision onPresent( const Eligibility &e, int displayFrame, double timelinePos, double nowMs, double fps,
                        double shownFromMs = std::numeric_limits<double>::quiet_NaN() )
    {
        Decision d;
        if( !eligibleForLapRepair( e ) || !m_anchorValid || !fpsUsable( fps ) || !std::isfinite( nowMs )
         || !std::isfinite( timelinePos ) )
        {
            m_excursion = false;
            m_pendingFrames = 0.0;   // r2 (advisory A8): a catch-up no grant took never outlives an ineligible present
            return d;
        }
        // r2 (adversary pass 5 A2 on 09877b30): the picture shows a frame BEFORE the anchor with no sync pending: a Loop wrap
        // (or a seek) whose sync the consumer applied to the previous lap's last ready frame (drawFrameReady's early advance
        // wraps before that frame's present). The anchor describes the old lap: the audio is re-synced here. r3 (pass 6 A2
        // on b881e24b): BEFORE the audible-window gate: the old lap's clock is past the PCM end (or its queued output still
        // plays), and that gate used to return first and leave the old anchor silent for the whole next lap. Not a measured
        // check (no drift is booked for a clock that describes another lap).
        if( displayFrame < m_anchorFrame )
        {
            m_settling = false;
            m_excursion = false;
            return resync( d, Cause::Lap, nowMs );
        }
        if( !std::isfinite( e.audioLagMs ) )   // r4 fix iteration 1 (pass 10 A1): only the Lap repair runs on an unknown lag
        {
            m_excursion = false;
            m_pendingFrames = 0.0;
            return d;
        }
        const double earliestShownMs = std::isnan( shownFromMs ) ? nowMs : ( shownFromMs < nowMs ? shownFromMs : nowMs );
        if( !audibleAt( e, earliestShownMs, audioClockMs( e, nowMs, fps ) ) )
        {
            m_excursion = false;
            m_pendingFrames = 0.0;
            return d;
        }
        const double periodMs = 1000.0 / fps;
        const double t = thresholdMs( fps );
        // r3 (pass 6 A1 on b881e24b): what plays is the anchor's clock minus the landed sync's late open
        const double drift = driftMs( m_anchorFrame, m_anchorMs, nowMs, displayFrame, fps ) - e.audioLagMs;
        if( !std::isfinite( drift ) )
        {
            m_excursion = false;
            m_pendingFrames = 0.0;   // r2 (advisory pass 4 A10): nor an unmeasurable one
            return d;
        }
        d.thresholdMs = t;
        d.driftMs = drift;

        m_lastGapMs = m_lastPresentValid ? nowMs - m_lastPresentMs : 0.0;
        if( m_lastPresentValid ) noteGap( m_lastGapMs );
        m_lastPresentValid = true;
        m_lastPresentMs = nowMs;
        noteDiscontinuitySeen( nowMs );

        if( m_settling )
        {
            if( displayFrame >= m_settleFrame )
            {
                // Took effect when the drift did not grow by half a frame since it was asked for AND the landing is
                // within T plus one period (the count was raised when it was asked for). Under a sustained render
                // latency of 2 frames (half fps) the pace guard (one frame of carry, the startup wait not owed) floors
                // the picture at about 1 frame behind plus 1 of truncation: a catch-up holding that line did its job
                // and an audio resync would only rebuild the floor. A landing further out (adversary A1 on 2e678116:
                // a stall longer than kMaxCatchUpMs left 920 ms the guard had already forfeited) is not repaid by more
                // catch-ups: three of those escalate to an audio resync.
                // r2 (adversary A4 on 2a06342c): the line is T plus the render-latency floor the guard holds the picture
                // at (one period less than the sustained present gap, never under one period): at a 5-frame render
                // latency a landing 4 frames behind holds the floor, and a resync there only rebuilt it.
                if( drift < m_settleIssueDriftMs + 0.5 * periodMs && drift < t + renderFloorMs( periodMs ) ) m_ineffective = 0;
                m_settling = false;
            }
            else if( nowMs - m_settleAppliedMs >= kSettleTimeoutFrames * periodMs )
            {
                m_settling = false;   // never landed: stays counted
            }
        }

        if( std::fabs( drift ) < t * kHysteresisFraction )
        {
            m_excursion = false;
            m_ineffective = 0;
            return d;
        }
        if( drift <= -t ) return resync( d, Cause::AudioBehind, nowMs );
        if( drift >= t && !m_settling && m_ineffective >= kMaxIneffectiveCatchUps )
        {
            // AUDIO-SYNC-ANTI-DOUBLING-1: modest under-pace drift (< kMinIneffectiveAudioResyncDriftMs) never seeks
            // audio backward; restart the count so Drop Frame video catch-ups keep working while audio stays continuous.
            // r2 (adversary A4 on 2a06342c): at most one Ineffective resync per kIneffectiveResyncIntervalMs; a sooner
            // escalation also restarts the count (no Suppressed line per present).
            if( drift < ineffectiveResyncFloorMs( fps ) || ineffectiveHeld( nowMs ) )
            {
                m_ineffective = 0;
                return d;
            }
            return resync( d, Cause::Ineffective, nowMs );   // r6: booked where it is applied (bookAppliedResync)
        }
        return d;
    }

    /*! At the drop-frame tick, immediately before its grant (adversary A1/A2 on 5a8f73b3): the tick that holds the
     *  credit a stall accrued is the one that must repay it, and only a tick that is itself eligible may. The picture
     *  this tick moves from is floor( \a timelinePos ) (the ready frame about to be presented on the early advance, the
     *  frame on screen otherwise). Video late by T or more (or an open excursion still at T/2 or more): CatchUpVideo,
     *  the frames to where the audio is now, queued for takeCatchUpFrames() in this same tick. */
    /*! r5 (adversary pass 11 A2 on 489c5da4): \a requestFrames is this tick's own request; the catch-up is the frames past where
     *  that request lands (withCatchUp adds it on top). Measured from \a timelinePos it overshot the audio by the whole request
     *  (a 12.5-frame ordinary tick: drift past -T and an opposite resync); the tick now lands at the audio plus a lead of at most
     *  kCatchUpLeadFrames (a shaped one-period tick keeps its one frame, which the render latency of the landed frame repays). */
    Decision onTick( const Eligibility &e, double timelinePos, double nowMs, double fps,
                     double seamRoomFrames = std::numeric_limits<double>::infinity(), double requestFrames = 0.0 )
    {
        Decision d;
        m_pendingFrames = 0.0;   // a request no tick took is never applied later
        if( !eligible( e ) || !m_anchorValid || !fpsUsable( fps ) || !std::isfinite( nowMs )
         || !std::isfinite( timelinePos ) || m_taken
         || !audibleAt( e, nowMs, audioClockMs( e, nowMs, fps ) ) )
        {
            m_excursion = false;
            return d;
        }
        // r2 (adversary pass 5 A2 on 09877b30): a timeline before the anchor is on a later lap than the audio (an early wrap
        // whose sync anchored the previous lap): no catch-up against it; the next present re-syncs the audio (Cause::Lap)
        if( frameIndex( timelinePos ) < m_anchorFrame )
        {
            m_excursion = false;
            return d;
        }
        const double periodMs = 1000.0 / fps;
        const double t = thresholdMs( fps );
        const double drift = driftMs( m_anchorFrame, m_anchorMs, nowMs, frameIndex( timelinePos ), fps ) - e.audioLagMs;   // r3 (A1)
        if( !std::isfinite( drift ) ) return d;
        d.thresholdMs = t;
        d.driftMs = drift;
        noteDiscontinuitySeen( nowMs );
        if( drift < t * kHysteresisFraction )
        {
            m_excursion = false;
            return d;
        }
        // The hysteresis band [T/2, T): no new excursion starts there, but a late-video excursion already open keeps
        // catching up until the drift is back under T/2. Stopping at T instead leaves every other tick of a sustained
        // under-pace with no catch-up, and the guard forfeits that tick's leftover credit: the drift creeps up again.
        if( drift < t && !m_excursion ) return d;
        if( m_ineffective >= kMaxIneffectiveCatchUps ) return d;   // the next present asks for an audio resync

        // the lead past the audio is the request's, at most kCatchUpLeadFrames (one shaped tick: the landed frame is shown a render
        // later); it is under T, so a landing never puts the picture T ahead of the audio
        const double request = std::isfinite( requestFrames ) && requestFrames > 0.0 ? requestFrames : 0.0;
        const double lead = request < kCatchUpLeadFrames ? request : kCatchUpLeadFrames;
        double frames = audioClockMs( e, nowMs, fps ) * fps / 1000.0 + lead - ( timelinePos + request );
        const double maxFrames = kMaxCatchUpMs * fps / 1000.0;
        if( !std::isfinite( frames ) || frames < 0.0 ) frames = 0.0;
        if( frames > maxFrames ) frames = maxFrames;
        // r2 (adversary pass 4 A4 on 50f4cb3f): \a seamRoomFrames is how far this tick's own request leaves the timeline
        // from the Loop seam (or the cut's end): a catch-up never crosses it. Only the request may wrap, and the wrap's
        // audio resync then describes the new lap (a catch-up wrapping before the ready frame's present anchored the old one).
        if( std::isnan( seamRoomFrames ) ) frames = 0.0;
        else if( frames > seamRoomFrames - kSeamMarginFrames ) frames = seamRoomFrames - kSeamMarginFrames;
        if( !( frames > 0.0 ) ) return d;
        m_excursion = true;
        const bool qualityFlag = m_discontinuity == Cause::QualityChange;
        m_discontinuity = Cause::None;
        const double sincePresentMs = m_lastPresentValid ? nowMs - m_lastPresentMs : 0.0;
        d.cause = classify( qualityFlag, sincePresentMs > m_lastGapMs ? sincePresentMs : m_lastGapMs, nowMs, periodMs );
        m_pendingFrames = frames;
        // Only the first catch-up of a settle is counted and judged at the present that shows its landing; the ones a
        // sustained under-pace asks for before that present keep the guard's credit from being forfeited.
        m_pendingCounted = !m_settling;
        if( m_pendingCounted ) m_pendingIssueDriftMs = drift;
        if( m_pendingCounted ) ++m_ineffective;
        d.action = Action::CatchUpVideo;
        d.catchUpFrames = frames;
        return d;
    }

    /*! The drop-frame tick, inside its grant: the catch-up onTick queued in this tick, once; else 0. */
    double takeCatchUpFrames()
    {
        if( !( m_pendingFrames > 0.0 ) ) return 0.0;
        const double frames = m_pendingFrames;
        m_pendingFrames = 0.0;
        m_taken = true;
        return frames;
    }

    /*! After the tick that took a catch-up (a no-op otherwise): arms the settle latch at the frame the tick reached. The
     *  present that shows that frame (or kSettleTimeoutFrames periods) settles it. */
    void noteCatchUpApplied( double timelinePosAfter, double nowMs )
    {
        if( !m_taken ) return;
        m_taken = false;
        if( !m_pendingCounted || !std::isfinite( timelinePosAfter ) || !std::isfinite( nowMs ) ) return;
        m_settling = true;
        m_settleFrame = frameIndex( timelinePosAfter );   // A10: the frame the slider shows (truncated, no epsilon)
        m_settleAppliedMs = nowMs;
        m_settleIssueDriftMs = m_pendingIssueDriftMs;
    }

    /*! r4 (adversary pass 9 A2 on 75194f5d): at the consumer that applies a resync this controller asked for (\a cause), the
     *  drift of the frame the audio would be reset to, re-measured at \a nowMs: false when it no longer calls for that resync. A
     *  deferred sample asks at a timer, and the consumer applies it only at the next present, which a frame held in rendering
     *  can delay for hundreds of ms: by then the drift may have reversed (video late: a catch-up's job), and seeking the
     *  already-ahead audio back would double the error. The anchor is unchanged in between (a new one clears the request). */
    bool resyncStillWanted( Cause cause, const Eligibility &e, int displayFrame, double nowMs, double fps ) const
    {
        if( !m_anchorValid ) return true;   // no clock to measure against: the sync re-anchors it
        // r4 fix iteration 1 (pass 10 A2 on 652ebb4e): the same gates as onPresent, minus the pending request itself: a failed or
        // stalled sink, and a clock past the PCM end (or not yet audible), is no clock to seek on
        Eligibility now = e;
        now.syncPending = false;
        if( !eligibleForLapRepair( now ) ) return false;
        if( cause == Cause::Lap ) return displayFrame < m_anchorFrame;
        if( !fpsUsable( fps ) || !std::isfinite( nowMs ) || !eligible( now ) ) return false;
        if( !audibleAt( now, nowMs, audioClockMs( now, nowMs, fps ) ) ) return false;
        const double drift = driftMs( m_anchorFrame, m_anchorMs, nowMs, displayFrame, fps ) - e.audioLagMs;
        if( !std::isfinite( drift ) ) return false;   // unmeasurable now (no lag known): nothing is seeked on it
        const double t = thresholdMs( fps );
        if( cause == Cause::AudioBehind ) return drift <= -t;
        if( cause == Cause::Ineffective ) return drift >= ineffectiveResyncFloorMs( fps );
        return true;
    }

    bool catchUpPending() const { return m_pendingFrames > 0.0 || m_taken; }
    bool settling() const { return m_settling; }
    int ineffectiveCount() const { return m_ineffective; }
    bool excursion() const { return m_excursion; }

private:
    /*! r3 (adversary pass 6 A1 on b881e24b): what plays at \a nowMs: the anchor's clock minus the landed sync's late open. */
    double audioClockMs( const Eligibility &e, double nowMs, double fps ) const
    {
        return audioTimelineMs( m_anchorFrame, m_anchorMs, nowMs, fps ) - e.audioLagMs;
    }

    /*! The frame a timeline position shows (MainWindow truncates m_newPosDropMode), clamped into int range (A10). */
    static int frameIndex( double pos )
    {
        if( !( pos > -2147483648.0 ) ) return -2147483647 - 1;
        if( !( pos < 2147483647.0 ) ) return 2147483647;
        return static_cast<int>( std::floor( pos ) );
    }

    /*! r2 (adversary A4 on 2a06342c): the newest kFloorGapSamples present gaps. Their minimum is the sustained render
     *  latency (a one-off stall is one long gap among short ones and does not move it). */
    static constexpr int kFloorGapSamples = 4;
    void noteGap( double gapMs )
    {
        if( !std::isfinite( gapMs ) || !( gapMs > 0.0 ) ) return;
        m_gapRing[m_gapNext] = gapMs;
        m_gapNext = ( m_gapNext + 1 ) % kFloorGapSamples;
        if( m_gapCount < kFloorGapSamples ) ++m_gapCount;
    }
    /*! How far behind the pace guard holds the picture under the sustained render latency (one period less than the
     *  shortest recent present gap), never under one period (the truncation every landing carries). */
    double renderFloorMs( double periodMs ) const
    {
        if( m_gapCount == 0 ) return periodMs;
        double shortest = m_gapRing[0];
        for( int i = 1; i < m_gapCount; ++i )
            if( m_gapRing[i] < shortest ) shortest = m_gapRing[i];
        const double floorMs = shortest - periodMs;
        return floorMs > periodMs ? floorMs : periodMs;
    }

    void noteDiscontinuitySeen( double nowMs )
    {
        if( m_discontinuity == Cause::None ) return;
        if( !m_discontinuitySeen )
        {
            m_discontinuitySeen = true;
            m_discontinuitySeenMs = nowMs;
        }
        else if( nowMs - m_discontinuitySeenMs > kWarmupWindowMs ) m_discontinuity = Cause::None;
    }

    void resetCorrection()
    {
        m_pendingFrames = 0.0;
        m_pendingCounted = false;
        m_taken = false;
        m_settling = false;
        m_excursion = false;
        m_ineffective = 0;
    }

    Cause classify( bool qualityFlag, double gapMs, double nowMs, double periodMs ) const
    {
        if( qualityFlag ) return Cause::QualityChange;
        const double stallMs = kStallGapFrames * periodMs > kStallGapFloorMs ? kStallGapFrames * periodMs : kStallGapFloorMs;
        if( gapMs >= stallMs ) return Cause::Stall;
        if( nowMs - m_anchorMs < kWarmupWindowMs ) return Cause::Warmup;
        return Cause::Underpace;
    }

    Decision resync( Decision d, Cause cause, double nowMs )
    {
        d.cause = cause;
        m_pendingFrames = 0.0;   // A12: no catch-up rides along with an audio resync
        int inWindow = 0;
        bool intervalHeld = false;
        for( int i = 0; i < m_bookedCount; ++i )
        {
            const double at = bookedAt( m_booked[i], nowMs );
            if( nowMs - at < kStormWindowMs ) ++inWindow;
            if( nowMs - at < kMinAudioResyncIntervalMs ) intervalHeld = true;
        }
        if( intervalHeld || inWindow >= kStormMaxAudioResyncs )
        {
            d.action = Action::Suppressed;
            return d;
        }
        // r6: asked, not booked: the consumer books it where it applies it (bookAppliedResync)
        d.action = Action::ResyncAudio;
        return d;
    }

    /*! r6: one booked resync. \a ms is its apply time, re-stamped to its landing once landed. */
    struct Booked
    {
        std::uint64_t token = 0;
        Cause cause = Cause::None;
        double ms = 0.0;
        bool pending = false;   // applied, its ticket not settled yet
    };

    /*! r6: the time a booking counts from at \a nowMs: a resync still in flight counts as happening now (it holds every limit
     *  until it lands or is refunded), a landed one from its landing. */
    static double bookedAt( const Booked &b, double nowMs ) { return b.pending ? nowMs : b.ms; }

    /*! r6: at most one Ineffective resync per kIneffectiveResyncIntervalMs, from its landing (or while it is in flight). */
    bool ineffectiveHeld( double nowMs ) const
    {
        for( int i = 0; i < m_bookedCount; ++i )
            if( m_booked[i].cause == Cause::Ineffective && nowMs - bookedAt( m_booked[i], nowMs ) < kIneffectiveResyncIntervalMs )
                return true;
        return false;
    }

    bool m_anchorValid = false;
    int m_anchorFrame = 0;
    double m_anchorMs = 0.0;

    double m_pendingFrames = 0.0;
    double m_pendingIssueDriftMs = 0.0;
    bool m_pendingCounted = false;
    bool m_taken = false;

    bool m_settling = false;
    int m_settleFrame = 0;
    double m_settleAppliedMs = 0.0;
    double m_settleIssueDriftMs = 0.0;

    bool m_excursion = false;
    int m_ineffective = 0;
    Cause m_discontinuity = Cause::None;
    bool m_discontinuitySeen = false;
    double m_discontinuitySeenMs = 0.0;

    bool m_lastPresentValid = false;
    double m_lastPresentMs = 0.0;
    double m_lastGapMs = 0.0;

    // r6: the booked resyncs, oldest first (one settles before the next can be asked, so they are kMinAudioResyncIntervalMs
    // apart at least: the capacity outlasts every limit's window)
    Booked m_booked[kBookedResyncCapacity] = {};
    int m_bookedCount = 0;
    std::uint64_t m_lastBookedToken = 0;   // never reset: a token from before a clearAnchor never matches a new booking

    double m_gapRing[kFloorGapSamples] = {};
    int m_gapCount = 0;
    int m_gapNext = 0;
};

/*! r2 (adversary A5 on 2a06342c): a present's drift is read when the frame is SHOWN, not when it was handed to the
 *  display surface. The CPU pixmap item, the GL viewport and the GL window all paint later (a queued update): the check
 *  then waits for the paint of that very serial (a later serial painted first means it was replaced unseen: never
 *  measured). A frame already painted when the GUI reaches its finish is read at that paint; one no surface reports (no
 *  serial) at the end of its hand-off. GUI thread only. */
class ShownStamp
{
public:
    void reset() { *this = ShownStamp(); }
    /*! At the present: true with *stampMs to measure now (and *shownFromMs, the earliest time it could have been shown),
     *  false when the check waits for the paint of \a serial (deferred()) or the stamp is unusable (not deferred()). */
    bool atHandOff( std::uint64_t serial, bool paintPending, double handOffEndMs, double *stampMs, double *shownFromMs = nullptr )
    {
        m_deferredSerial = 0;
        const bool alreadyPainted = serial != 0 && m_paintedValid && serial == m_paintedSerial;
        if( serial != 0 && paintPending && !alreadyPainted )
        {
            m_deferredSerial = serial;
            return false;
        }
        // painted inside the hand-off (a paint-per-submit GL window: paintGL, then its swap) or not reported at all: the
        // end of the hand-off, which follows the swap (adversary pass 4 A5 on 50f4cb3f: the paint report precedes it)
        double fromMs = handOffEndMs;
        if( alreadyPainted )
        {
            // r3 fix iteration 1 (pass 7 A6 on 86546806): shown between the paint report and the hand-off's end; a GUI paused
            // after the swap pushes the end out, so the end is used only within kHandOffAfterPaintSlackMs of the report
            const double afterPaintMs = handOffEndMs - m_paintedMs;
            if( !( afterPaintMs >= 0.0 && afterPaintMs <= kHandOffAfterPaintSlackMs ) ) return false;
            fromMs = m_paintedMs;
        }
        if( stampMs ) *stampMs = handOffEndMs;
        if( shownFromMs ) *shownFromMs = fromMs;
        return true;
    }
    /*! A surface painted \a serial at \a nowMs: true (with *stampMs) when it is the paint a deferred check waits for. */
    bool atPaint( std::uint64_t serial, double nowMs, double *stampMs )
    {
        if( serial == 0 ) return false;
        if( !m_paintedValid || serial > m_paintedSerial )
        {
            m_paintedSerial = serial;
            m_paintedMs = nowMs;
            m_paintedValid = true;
        }
        if( m_deferredSerial == 0 ) return false;
        if( serial == m_deferredSerial )
        {
            m_deferredSerial = 0;
            if( stampMs ) *stampMs = nowMs;
            return true;
        }
        if( serial > m_deferredSerial ) m_deferredSerial = 0;   // replaced before it was shown
        return false;
    }
    bool deferred() const { return m_deferredSerial != 0; }

private:
    std::uint64_t m_deferredSerial = 0;
    bool m_paintedValid = false;
    std::uint64_t m_paintedSerial = 0;
    double m_paintedMs = 0.0;
};

/*! catch_up_video log lines: at most one per kCatchUpLogIntervalMs; the line carries how many catch-ups it stands for. */
class CatchUpLogCoalescer
{
public:
    /*! A catch-up happened at \a nowMs. True when it is logged now; \a coalesced is then the catch-ups the line stands
     *  for (this one included). */
    bool note( double nowMs, int *coalesced )
    {
        ++m_folded;
        if( !std::isfinite( nowMs ) ) return false;   // A11: a non-finite stamp is folded into the next line
        if( m_logged && nowMs - m_lastLogMs < kCatchUpLogIntervalMs ) return false;
        if( coalesced ) *coalesced = m_folded;
        m_folded = 0;
        m_logged = true;
        m_lastLogMs = nowMs;
        return true;
    }
    void reset() { m_logged = false; m_folded = 0; m_lastLogMs = 0.0; }

private:
    bool m_logged = false;
    double m_lastLogMs = 0.0;
    int m_folded = 0;
};

} // namespace playback_av_sync

#endif // PLAYBACKAVSYNCPOLICY_H
