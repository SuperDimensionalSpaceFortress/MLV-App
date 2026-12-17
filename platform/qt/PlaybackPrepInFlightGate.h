#ifndef PLAYBACKPREPINFLIGHTGATE_H
#define PLAYBACKPREPINFLIGHTGATE_H

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <mutex>

// CPU-SCOPE-LIVE-HEAP-CORRUPTION-1 F2: the prep worker's in-flight record. Once the
// worker takes a task out of the pending slot, invalidatePlaybackPrepForDisplayChange
// can no longer see it, yet the task still borrows the pinned render slot and the core
// processing state (config.gradientMaskData points into processing->gradient_mask). A
// core mutation must wait for the worker to leave that section first.
//
// Every member requires the caller to hold the queue mutex the task is handed over
// under (MainWindow::m_playbackPrepMutex), so a drain that runs after the hand-off
// always sees the task in flight. The gate has its own condition variable so a drain
// never competes with the worker's wait for new tasks.
class PlaybackPrepInFlightGate
{
public:
    // HFR-NATIVE-60FPS-FULLRES-1 r28 (CoS B1 on c4efe7e3): \a frame is the task's display frame, so the conformed engine can
    // tell that a frame drawFrameReady accepted is still being prepared (playbackPrepHoldsFrameLocked); -1 = not recorded.
    void beginLocked( uint64_t serial, int64_t frame = -1 )
    {
        m_inFlight = true;
        m_serial = serial;
        m_frame = frame;
    }

    // Call after the worker's last access to borrowed task memory.
    void endLocked()
    {
        m_inFlight = false;
        m_frame = -1;
        m_cv.notify_all();
    }

    bool inFlightLocked() const { return m_inFlight; }
    uint64_t serialLocked() const { return m_serial; }
    int64_t frameLocked() const { return m_inFlight ? m_frame : -1; }

    // Waits on `lock` (holding the queue mutex) until no task is in flight. Returns
    // false if the worker is still inside its section after timeoutMs.
    bool drainLocked( std::unique_lock<std::mutex> &lock, int timeoutMs )
    {
        return m_cv.wait_for( lock,
                              std::chrono::milliseconds( timeoutMs > 0 ? timeoutMs : 0 ),
                              [this]{ return !m_inFlight; } );
    }

    // r9 (adversary A1): the drain a core mutation uses. A timed-out wait must not let the
    // mutation go on while the worker may still read what it frees (gradientMaskData). Waits
    // timeoutMs; if the task is still in flight, calls onTimeout() with `lock` released (the
    // caller logs), then waits until the worker leaves. Returns only with nothing in flight;
    // true if the bounded wait was enough. The worker's section takes no lock the GUI holds.
    template <class OnTimeout>
    bool drainForCoreMutationLocked( std::unique_lock<std::mutex> &lock, int timeoutMs, OnTimeout &&onTimeout )
    {
        if( drainLocked( lock, timeoutMs ) ) return true;
        lock.unlock();
        onTimeout();
        lock.lock();
        m_cv.wait( lock, [this]{ return !m_inFlight; } );
        return false;
    }

private:
    std::condition_variable m_cv;
    bool m_inFlight = false;
    uint64_t m_serial = 0;
    int64_t m_frame = -1;
};

// HFR-NATIVE-60FPS-FULLRES-1 r28 (CoS B1 on c4efe7e3): drawFrameReady's dispatch window. From the accept of a frame until the call
// returns (its early advance, then the inline present or the enqueue) \a slot (m_playbackPresentDispatchFrame) names that frame;
// the previous value comes back on every return, a nested call included.
class PlaybackPresentDispatchWindow
{
public:
    PlaybackPresentDispatchWindow( long long &slot, long long frame ) : m_slot( slot ), m_previous( slot ) { m_slot = frame; }
    ~PlaybackPresentDispatchWindow() { m_slot = m_previous; }
    PlaybackPresentDispatchWindow( const PlaybackPresentDispatchWindow & ) = delete;
    PlaybackPresentDispatchWindow &operator=( const PlaybackPresentDispatchWindow & ) = delete;

private:
    long long &m_slot;
    long long m_previous;
};

// HFR-NATIVE-60FPS-FULLRES-1 r28 (CoS B1 on c4efe7e3): whether the non-inline prep queue still holds \a frame -- a frame
// drawFrameReady accepted (m_lastPresentedPlaybackFrame) whose present has not happened yet. It is the pending task the
// worker has not picked up, the task in flight, or a completed result onPlaybackPrepResultReady has not consumed. A pending
// task can still be replaced by a newer enqueue (enqueuePlaybackPrepTask), so while it is held the frame is not on screen.
// \a resultFrames is any range and \a frameOf maps an element to its display frame. The caller holds the queue mutex.
template <class Results, class FrameOf>
inline bool playbackPrepHoldsFrameLocked( bool pendingValid, int64_t pendingFrame, const PlaybackPrepInFlightGate &gate,
                                          const Results &resultFrames, FrameOf frameOf, int64_t frame )
{
    if( frame < 0 ) return false;
    if( pendingValid && pendingFrame == frame ) return true;
    if( gate.frameLocked() == frame ) return true;
    for( const auto &result : resultFrames )
        if( static_cast<int64_t>( frameOf( result ) ) == frame ) return true;
    return false;
}

// EVERY-FRAME-PREP-PENDING-OVERWRITE-1: the Drop Frame OFF tick hold (MainWindow::everyFramePrepAdvanceHeld). The engine requests
// no next frame while the prep queue still owes a present: a task pending, a result unconsumed (\a unconsumedResults), or -- inside
// drawFrameReady's dispatch window (\a dispatchActive), whose accepted frame is about to be enqueued -- the worker in flight; nor
// while the displayed frame's paint is still to come (\a displayedPaintPending, already bounded by the caller). Outside the window an
// in-flight task alone does not hold. The caller holds the queue mutex. r2 (adversary A1/A2 on 61ab4b0c): the hold gates engine
// advances only; frames already Ready in render slots are accepted without a tick, so it is NOT what keeps an accepted frame: the
// every-frame pending FIFO is (playbackPrepEnqueueActionLocked). Invariant I3: at most kPlaybackPrepEveryFramePendingCap pending,
// none ever overwritten; every-frame results queue in order and none is dropped.
inline bool playbackPrepEveryFrameAdvanceHeldLocked( bool pendingValid, size_t unconsumedResults, bool dispatchActive,
                                                     const PlaybackPrepInFlightGate &gate, bool displayedPaintPending )
{
    return pendingValid || unconsumedResults > 0 || ( dispatchActive && gate.inFlightLocked() ) || displayedPaintPending;
}

// EVERY-FRAME-PREP-PENDING-OVERWRITE-1 r2 (hub ruling shape (i), adversary A1/A2 on 61ab4b0c): the every-frame pending slot is a FIFO
// (the pending head plus a backlog behind it). Each pending task pins a render slot until it is presented or dropped, so the FIFO is
// naturally bounded by the render slot count; the cap mirrors RenderFrameThread::kMaxFrameSlotCount (private there, as in
// PlaybackFrameRange.h).
static constexpr size_t kPlaybackPrepEveryFramePendingCap = 12;

inline size_t playbackPrepPendingCountLocked( bool pendingValid, size_t backlogSize )
{
    return ( pendingValid ? 1u : 0u ) + backlogSize;
}

// What an enqueue does with the queue it finds. A free slot stores. A Drop Frame ON task (everyFrame false) replaces whatever is
// pending (latest wins, as before). An every-frame task NEVER replaces: it is appended behind the pending head.
enum class PlaybackPrepEnqueueAction { StorePending, AppendBacklog, ReplacePending };

inline PlaybackPrepEnqueueAction playbackPrepEnqueueActionLocked( bool everyFrame, bool pendingValid )
{
    if( !pendingValid ) return PlaybackPrepEnqueueAction::StorePending;
    return everyFrame ? PlaybackPrepEnqueueAction::AppendBacklog : PlaybackPrepEnqueueAction::ReplacePending;
}

// EVERY-FRAME-PREP-PENDING-OVERWRITE-1: an every-frame enqueue that finds the FIFO at kPlaybackPrepEveryFramePendingCap (it cannot
// while each task pins a slot; this is the defensive bound) waits on \a takenCv -- the worker notifies it right after it takes the
// head -- for at most \a timeoutMs, waking early on \a stopRequested. Returns true when there is room. A false return is counted by
// the caller as a cap escape and the task is STILL appended (nothing is overwritten). The caller holds \a lock; the wait releases it.
template <class Backlog, class StopRequested>
inline bool playbackPrepEveryFrameWaitForQueueRoom( std::unique_lock<std::mutex> &lock, std::condition_variable &takenCv,
                                                    const bool &pendingValid, const Backlog &backlog, int timeoutMs,
                                                    StopRequested stopRequested )
{
    const auto hasRoom = [&]{ return playbackPrepPendingCountLocked( pendingValid, backlog.size() ) < kPlaybackPrepEveryFramePendingCap; };
    if( hasRoom() ) return true;
    takenCv.wait_for( lock, std::chrono::milliseconds( timeoutMs > 0 ? timeoutMs : 0 ),
                      [&]{ return hasRoom() || stopRequested(); } );
    return hasRoom();
}

// r2 (adversary A4 on 61ab4b0c): the every-frame enqueue's GUI budget covers the WHOLE enqueue -- the initial queue-mutex acquire,
// the room wait and the reacquire wait_for does before it returns -- not the wait alone. The wait gets what is left of the budget
// after the acquire; an enqueue whose total elapsed exceeds the budget is counted as an escape (a worker holding the mutex past the
// deadline can delay the reacquire; that is reported, never hidden).
inline int playbackPrepEveryFrameRemainingWaitMs( int budgetMs, double elapsedMs )
{
    if( !( elapsedMs >= 0.0 ) ) elapsedMs = 0.0;
    const double remaining = static_cast<double>( budgetMs ) - elapsedMs;
    return remaining > 0.0 ? static_cast<int>( remaining ) : 0;
}

inline bool playbackPrepEveryFrameEnqueueBudgetEscaped( int budgetMs, double elapsedMs )
{
    return elapsedMs > static_cast<double>( budgetMs );
}

// r2 (adversary A3 on 61ab4b0c): a "held for paint" decision is applied only when a paint-state sample taken AFTER the queue-mutex
// section still says pending. The surface read stays outside m_playbackPrepMutex (GpuDisplayWindow takes g_activeMutex: no new
// lock-order edge); the paint state only moves pending -> not pending, on the GUI thread, so a sample taken after the lock is the
// fresher one, and a stale "held" taken before a blocking acquire is never applied.
inline bool playbackPrepEveryFrameHeldAfterResample( bool heldUnderLock, bool paintPendingAfterUnlock )
{
    return heldUnderLock && paintPendingAfterUnlock;
}

// r2 fix iteration 2 (adversary A1 on 417d5b1d): the prep queue owes a present while anything is pending, queued behind the head, in
// flight or unconsumed. A Drop Frame OFF frame accepted then goes through the queue, never inline ahead of it. The caller holds the
// queue mutex. r3 fix iteration 2 (adversary A2 on 6cf8a9b4): that, with the inline route also diverted over an unpainted serial, is
// what keeps acceptance order -- no frame reaches the display ahead of one the queue owes -- so a queued result is never dropped by
// serial order (r2's "overtaken" drop is gone): request serials are NOT acceptance order (a Cut In moved below a retained lookahead
// frame accepts an older serial after a newer one), and dropping by serial lost legitimate frames.
inline bool playbackPrepQueueOwesPresentLocked( bool pendingValid, size_t backlogSize, const PlaybackPrepInFlightGate &gate,
                                                size_t unconsumedResults )
{
    return pendingValid || backlogSize > 0 || gate.inFlightLocked() || unconsumedResults > 0;
}

// r3 (adversary A1 on 94c04722): a Drop Frame OFF frame eligible for the inline route goes through the queue instead while the queue
// owes a present (\a queueOwesPresent) OR the frame last handed to a surface is still unpainted there (\a displayedSerialUnpainted:
// the GL window's or viewport's one pending slot, or the CPU pixmap). An inline present would replace that unpainted serial in the
// surface's slot before its paint and without an escape; through the queue, the present waits for the paint or takes the bounded,
// counted escape (onPlaybackPrepResultReady). The caller samples \a displayedSerialUnpainted outside the queue mutex.
inline bool playbackPrepEveryFrameInlineRoutesThroughQueue( bool queueOwesPresent, bool displayedSerialUnpainted )
{
    return queueOwesPresent || displayedSerialUnpainted;
}

// r3 fix iteration 1 (adversary A1 on df91bcfe): the last-frame transition -- natural Stop (which starts a new presentation
// generation, so a result still computing is dropped as stale) and the Loop wrap (which would show cut-in ahead of it) -- waits,
// in Drop Frame OFF, for EVERY frame the prep queue owes, the one the worker is computing included (\a queueOwesPresent:
// playbackPrepQueueOwesPresentLocked). The ordinary next-frame advance keeps the in-flight overlap: the next accepted frame queues
// behind it (FIFO), nothing is dropped.
// r4 (hub ruling, adversary A1 on 245169a5): it also waits while drawFrameReady's dispatch window is open (\a dispatchActive:
// m_playbackPresentDispatchFrame >= 0). drawFrameReady's early advance runs inside that window, after the accept and BEFORE the
// enqueue, so the queue does not owe the accepted final frame yet: a Stop there retired it (the enqueue then rejects it as stale)
// and a wrap went to cut-in ahead of it. The window is the call's own scope (PlaybackPresentDispatchWindow restores the slot on
// every return), so this part never outlives drawFrameReady: the held early tick spends no credit and the periodic playback timer
// retries it after the enqueue, when the queue part (bounded by the worker) and the paint hold (kConformPaintWaitMs escape) apply.
inline bool playbackPrepEveryFrameLastFrameTransitionHeld( bool dropFrameMode, bool queueOwesPresent, bool dispatchActive )
{
    return !dropFrameMode && ( queueOwesPresent || dispatchActive );
}

// r3 fix iteration 1 (adversary A3 on df91bcfe): only a result that WILL be presented waits for the displayed frame's paint -- one of
// the current presentation generation. A stale result is popped at once, dropped and its render slot released (the base behaviour);
// it never enters the paint wait nor counts a present-paint wait. (Fix iteration 2: no serial-order "overtaken" input any more.)
// r4 (adversary A2 on 245169a5): nor does a current result the presenter would show nothing for (\a presentsNothing:
// playbackPrepEveryFrameCpuPresentShowsNothing). It is classified before any wait, popped and dropped as a present-nothing at once:
// no slot is retained for it and no present-paint wait is counted.
inline bool playbackPrepEveryFrameResultHeldForPaint( bool paintPending, bool generationCurrent, bool presentsNothing )
{
    return paintPending && generationCurrent && !presentsNothing;
}

// r4 (adversary A2 on 245169a5; siblings: the presenter's two present_nothing exits). Whether presentPlaybackPreparedFrame would show
// nothing for a result on the CPU pixmap route (\a cpuPixmapRoute: no GL window active, no GL viewport installed). Decided only when
// the presenter's conversion input is the prepared source unchanged in size and format (\a inputIsPreparedSource: no display preview
// cache, no GPU-presentation rescale); otherwise false (the presenter's own exits stay the backstop). A null prepared source shows
// nothing unless the presenter can still grade the 16-bit source (\a rgb16FallbackPossible); a non-null one shows nothing when its
// QPixmap conversion is null (\a conversionNull: the probe of that same source).
inline bool playbackPrepEveryFrameCpuPresentShowsNothing( bool cpuPixmapRoute, bool inputIsPreparedSource, bool preparedSourceNull,
                                                          bool rgb16FallbackPossible, bool conversionNull )
{
    if( !cpuPixmapRoute || !inputIsPreparedSource ) return false;
    if( preparedSourceNull ) return !rgb16FallbackPossible;
    return conversionNull;
}

// r4 fix iteration 1 (adversary A3 on b09a82c7): the probe's pixmap is the presenter's conversion -- the presenter takes it instead of
// converting again -- whenever its conversion input is still the probed bytes (\a displayBits == \a probedBits, same size), unmodified
// since. Then the classification and the outcome are one conversion and cannot disagree (a probe that succeeds is never followed by a
// conversion that fails; a probe that fails was that conversion). A null probe is never reused (it was classified a present-nothing).
inline bool playbackPrepEveryFramePresenterReusesProbe( const void *displayBits, const void *probedBits, bool sameSize, bool probeNull )
{
    return !probeNull && displayBits != nullptr && displayBits == probedBits && sameSize;
}

// r3 (adversary A3 on 94c04722): what the inline telemetry records -- the route the frame actually took. A frame eligible for the
// inline route but diverted to the queue is a worker-prepared frame: neither inline field is true for it.
inline bool playbackPrepInlinePresentTaken( bool inlineEligible, bool divertedToQueue )
{
    return inlineEligible && !divertedToQueue;
}

// r2 fix iteration 1 (adversary A4 on d5ea984b): a present-paint escape counts only when the bound had run out (\a boundExpired) AND
// the result was actually handed to the display: finishPresentedFrame recorded its serial (\a displayedSerialAfter). A presenter that
// submitted nothing (present_nothing_drops) leaves the previous serial there.
inline bool playbackPrepEveryFramePresentEscapeCounts( bool boundExpired, uint64_t displayedSerialAfter, uint64_t resultSerial )
{
    return boundExpired && resultSerial != 0 && displayedSerialAfter == resultSerial;
}

// r2 (adversary A8 on 61ab4b0c; fix iteration 1, adversary A2 on d5ea984b): the every-frame paint bound's start for the displayed
// serial -- the EARLIEST positive of three stamps the caller has already matched to that serial (0 = none): \a finishEntryTime
// (finishPresentedFrame's entry, the fallback), \a handOffTime (the presenter's hand-off: the pixmap swap, or a presenter's return)
// and \a windowSubmitTime (the GL window's own stamp of the moment it took the serial: the deferred route's real hand-off, which the
// presenter's return can trail by a long way). Every stamp is at or after the actual hand-off, so the earliest is the closest; none
// is taken before it (an entry stamp would start the bound before a CPU hand-off and expire it early).
inline double playbackPrepEveryFramePaintBoundStart( double finishEntryTime, double handOffTime, double windowSubmitTime )
{
    double start = 0.0;
    for( double stamp : { finishEntryTime, handOffTime, windowSubmitTime } )
        if( stamp > 0.0 && ( start <= 0.0 || stamp < start ) ) start = stamp;
    return start;
}

// CPU-SCOPE-PLAYSTOP-LIFETIME-HARDENING-1 r2 (CoS B1): one drain, and what it allows.
struct PlaybackPrepDrainOutcome
{
    bool waited = false;   // a task was in flight when the drain began
    bool drained = true;   // false: still in flight when the budget ran out
    uint64_t serial = 0;
};

// Takes the queue mutex, then waits (up to timeoutMs) for the in-flight task to leave.
inline PlaybackPrepDrainOutcome playbackPrepDrainInFlight( std::mutex &queueMutex,
                                                           PlaybackPrepInFlightGate &gate,
                                                           int timeoutMs )
{
    PlaybackPrepDrainOutcome outcome;
    std::unique_lock<std::mutex> lk( queueMutex );
    outcome.waited = gate.inFlightLocked();
    outcome.serial = gate.serialLocked();
    if( outcome.waited ) outcome.drained = gate.drainLocked( lk, timeoutMs );
    return outcome;
}

// Whether a core mutation that frees or reallocates memory an in-flight task borrows
// may run after `outcome`. Clip replacement is one: setMlvProcessing reallocs
// processing->gradient_mask (the task's config.gradientMaskData) and
// RenderFrameThread::init re-assigns every slot buffer (the task's readyFrame
// pointers). After playbackPrepDrainInFlight times out the task may still be reading
// either. MainWindow's drain never returns that way (it blocks until the worker has
// left), but drained=false still means the caller aborts (or defers) the mutation.
inline bool playbackPrepBorrowFreeingMutationAllowed( const PlaybackPrepDrainOutcome &outcome )
{
    return outcome.drained;
}

#endif
