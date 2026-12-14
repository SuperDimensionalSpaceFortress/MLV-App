#ifndef PLAYBACKPREPINFLIGHTGATE_H
#define PLAYBACKPREPINFLIGHTGATE_H

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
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
// no next frame while the prep queue still owes a present: a task pending (the next accepted frame would find the slot full), a
// result unconsumed (\a unconsumedResults), or -- inside drawFrameReady's dispatch window (\a dispatchActive), whose accepted frame
// is about to be enqueued -- the worker in flight; nor while the displayed frame's paint is still to come (\a displayedPaintPending,
// already bounded by the caller). Outside the window an in-flight task alone does not hold: the next render overlaps its prep and
// its accepted frame is enqueued into the free pending slot. The caller holds the queue mutex. With this hold the queue holds at most
// one task in flight, one pending and two unconsumed results.
inline bool playbackPrepEveryFrameAdvanceHeldLocked( bool pendingValid, size_t unconsumedResults, bool dispatchActive,
                                                     const PlaybackPrepInFlightGate &gate, bool displayedPaintPending )
{
    return pendingValid || unconsumedResults > 0 || ( dispatchActive && gate.inFlightLocked() ) || displayedPaintPending;
}

// EVERY-FRAME-PREP-PENDING-OVERWRITE-1: an every-frame enqueue that finds the pending slot full (\a pendingValid) waits on \a takenCv
// -- the worker notifies it right after it moves the pending task out -- for at most \a timeoutMs, waking early on \a stopRequested.
// Returns true when the slot is free (store without replacing), false when it is still full (stop, or the bound ran out: the caller
// replaces it and counts the escape). The caller holds \a lock on the queue mutex; the wait releases it.
template <class StopRequested>
inline bool playbackPrepEveryFrameWaitForPendingSlot( std::unique_lock<std::mutex> &lock, std::condition_variable &takenCv,
                                                      const bool &pendingValid, int timeoutMs, StopRequested stopRequested )
{
    if( !pendingValid ) return true;
    takenCv.wait_for( lock, std::chrono::milliseconds( timeoutMs > 0 ? timeoutMs : 0 ),
                      [&]{ return !pendingValid || stopRequested(); } );
    return !pendingValid;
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
