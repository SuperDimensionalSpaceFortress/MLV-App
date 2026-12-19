#ifndef PREVIEW_EVIDENCE_DEADLINE_H
#define PREVIEW_EVIDENCE_DEADLINE_H

// GPU-PREVIEW-PRESENTATION-RUNTIME-1 r6 (adversary 8b07f68d A17): the verdict on the session-end backend-info read.
// Standard C++ only, so tests/console/preview_evidence_deadline_sweep.cpp drives it with a fake clock.

#include "DetachedThread.h"   // r13: steady_poll::waitSteadyPolled (standard C++ only)

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>

namespace preview_evidence
{

enum class BackendInfoVerdict
{
    InTime,         // the answer was stamped no later than startedAtNs + boundNs
    Overrun,        // no answer by the deadline, or an answer stamped after it
    ThreadFailed    // the reader thread was never started
};

// All times are steady-clock nanoseconds. startedAtNs is taken BEFORE the reader thread is created, so the gap
// between thread creation and the wait counts against the bound. answeredAtNs is stamped by the reader thread right
// before it publishes its answer (r13: a release store of its finished flag); it is read only when ready is true.
inline BackendInfoVerdict backendInfoVerdict( bool threadStarted, bool ready,
                                              std::int64_t startedAtNs, std::int64_t answeredAtNs,
                                              std::int64_t boundNs )
{
    if( !threadStarted ) return BackendInfoVerdict::ThreadFailed;
    // A ready future alone proves nothing: the waiting thread can be scheduled after the deadline and still find the
    // promise fulfilled. Only the reader's own stamp, against the deadline taken before it started, decides.
    if( !ready || answeredAtNs < startedAtNs ) return BackendInfoVerdict::Overrun;
    return answeredAtNs - startedAtNs <= boundNs ? BackendInfoVerdict::InTime : BackendInfoVerdict::Overrun;
}

// r8 (adversary fc79fa4d pass-2 A15): whether the backend-info worker may try the backend mutex at nowNs. Its mutex
// allowance and the session's bound both run from startedAtNs, the instant the GUI thread took its deadline before the
// worker existed, never from when the worker is first scheduled: a worker that first runs after either one has ended
// never enters the backend (taking the mutex runs the queued deferred releases). An instant before startedAtNs is a
// clock that went backwards and is refused. tests/console/preview_evidence_worker_start_sweep.cpp drives the loop that
// calls this with a fake clock.
inline bool backendInfoWorkerMayTry( std::int64_t nowNs, std::int64_t startedAtNs,
                                     std::int64_t mutexWaitNs, std::int64_t boundNs )
{
    if( nowNs < startedAtNs ) return false;
    const std::int64_t elapsedNs = nowNs - startedAtNs;
    return elapsedNs < mutexWaitNs && elapsedNs < boundNs;
}

// r11 (luna r10 on d44c2803, A15 remained): backendInfoWorkerMayTry alone is a check-then-act. A worker could pass it at
// 499 ms, be descheduled, and call the backend at 501 ms, after the session end had already given up at 500 ms; the
// backend's first trylock skips every check and runs the queued deferred releases. The entry gate makes the worker's
// entry and the session end's give-up one serialized decision: the worker CLAIMS the gate right before each backend call
// (after the bound check), and the session end REVOKES it when its bound passes with no answer. Whichever comes first
// wins, on one atomic. After a revoke the worker never calls the backend again; a revoke that finds a claim reports
// InBackend, a read that entered within the bound and is still running (the session end latches the wedge for it, as it
// has since r2). tests/console/preview_evidence_worker_pause_sweep.cpp drives readBackendInfoInTime with a fake clock and
// a pause injected at every point of the loop.
#define PREVIEW_EVIDENCE_BACKEND_INFO_ENTRY_GATE 1

enum class BackendInfoEntry
{
    NotEntered,   // no claim was held: the worker has not entered the backend and never will
    InBackend     // the worker claimed its entry before this revoke: its read is in flight
};

class BackendInfoEntryGate
{
public:
    // The worker, right before a backend call: true when it may make the call, false once the session end revoked.
    bool claim() noexcept
    {
        int expected = kOpen;
        return m_state.compare_exchange_strong( expected, kClaimed, std::memory_order_acq_rel );
    }
    // The worker, after the backend call returned. A revoke that came while it held the claim keeps the gate shut.
    void release() noexcept
    {
        int expected = kClaimed;
        if( !m_state.compare_exchange_strong( expected, kOpen, std::memory_order_acq_rel ) )
            m_state.store( kRevoked, std::memory_order_release );
    }
    // r17 (adversary 3f565770 A1): the worker, under the backend mutex and before any deferred release: true only while
    // its own claim still stands (no revoke has come since it claimed).
    bool holdsClaim() const noexcept { return m_state.load( std::memory_order_acquire ) == kClaimed; }
    // r19 (adversary bbb82791 A1): holdsClaim is a load, and it decided every deferred release at once: it passed at
    // 399 ms, the worker paused past the revoke at 500 ms, and the first release started at 501 ms. Each deferred release
    // now STARTS here, by the compare-and-swap claimed -> releasing on the same atomic the revoke swaps: true, and the
    // release has started (a revoke from now on reports InBackend, a release in flight); false, the revoke came first
    // and the release never starts. endRelease puts the claim back after the release returned, unless a revoke came.
    bool beginRelease() noexcept
    {
        int expected = kClaimed;
        return m_state.compare_exchange_strong( expected, kReleasing, std::memory_order_acq_rel );
    }
    void endRelease() noexcept
    {
        int expected = kReleasing;
        (void)m_state.compare_exchange_strong( expected, kClaimed, std::memory_order_acq_rel );
    }
    // The session end, when its bound passed with no answer. From here on the worker makes no backend call, and starts
    // no deferred release.
    BackendInfoEntry revoke() noexcept
    {
        int seen = m_state.load( std::memory_order_acquire );
        for( ;; )
        {
            if( seen == kRevoked ) return BackendInfoEntry::NotEntered;   // shut already, no claim inside
            if( seen == kRevokedWhileClaimed ) return BackendInfoEntry::InBackend;
            const bool inside = seen == kClaimed || seen == kReleasing;
            const int next = inside ? kRevokedWhileClaimed : kRevoked;
            if( m_state.compare_exchange_weak( seen, next, std::memory_order_acq_rel ) )
                return inside ? BackendInfoEntry::InBackend : BackendInfoEntry::NotEntered;
        }
    }

private:
    enum { kOpen = 0, kClaimed = 1, kRevoked = 2, kRevokedWhileClaimed = 3, kReleasing = 4 };
    std::atomic<int> m_state{ kOpen };
};

// r19 (adversary bbb82791 A1): whether the worker may START one more deferred release at nowNs: the session's bound, from
// the same startedAtNs, never the mutex allowance (that bounds the wait for the mutex, which it already holds).
inline bool backendInfoWorkerMayRelease( std::int64_t nowNs, std::int64_t startedAtNs, std::int64_t boundNs )
{
    return nowNs >= startedAtNs && nowNs - startedAtNs < boundNs;
}

// r19: what the backend call runs under the mutex. mayEnter, once, before any deferred release (r17); mayRelease right
// before EACH deferred release (the bound read again, then the gate's claimed -> releasing swap; false: that release
// never starts and it and the rest stay queued); released after each one returned. A plain struct, so the caller names
// its type (MainWindow passes it through llrpGpuPlaybackReconGetBackendInfoGated's void * ctx).
#define PREVIEW_EVIDENCE_BACKEND_INFO_RELEASE_CLAIM 1

struct BackendInfoCallChecks
{
    std::function<bool()> mayEnter;
    std::function<bool()> mayRelease;
    std::function<void()> released;
};

// The session-end backend-info worker's loop (finishPreviewEvidenceSession's detached thread). Each iteration: the bound
// check, then the claim, then one backend call that takes the mutex only if it is free (tryBackend), then the release.
// 1 when tryBackend answered, 0 otherwise. now() is steady-clock ns; tick() is the wait before the next try.
// r17 (adversary 3f565770 A1): a pause between the claim and the call let a worker take a free mutex after the session
// end revoked (claimed at 399 ms, resumed at 501 ms), and the backend's try-lock ran the deferred releases with no second
// look. tryBackend now receives mayEnter, which the backend runs once it HOLDS the mutex and before any deferred release
// (llrpGpuPlaybackReconGetBackendInfoGated): the bound is read again and the claim must still stand. A revoke after that
// check finds the claim and reports InBackend, a read that entered within the bound; before it, the worker lets the
// mutex go untouched. tests/console/preview_evidence_worker_pause_sweep.cpp no longer exempts that pause.
#define PREVIEW_EVIDENCE_BACKEND_INFO_ENTRY_UNDER_LOCK 1

template <class Now, class TryBackend, class Wedged, class Tick>
int readBackendInfoInTime( BackendInfoEntryGate &gate, std::int64_t startedAtNs, std::int64_t mutexWaitNs,
                           std::int64_t boundNs, Now now, TryBackend tryBackend, Wedged wedged, Tick tick )
{
    for( ;; )
    {
        if( !backendInfoWorkerMayTry( now(), startedAtNs, mutexWaitNs, boundNs ) )
            return 0;   // no backend work after the allowance or the bound
        if( !gate.claim() )
            return 0;   // the session end gave up first: never enters the backend
        // under the backend mutex: the clock first (it may be late), the claim last (a revoke during the read is seen)
        BackendInfoCallChecks checks;
        checks.mayEnter = [&]() {
            return backendInfoWorkerMayTry( now(), startedAtNs, mutexWaitNs, boundNs ) && gate.holdsClaim();
        };
        // r19 (adversary bbb82791 A1): before each deferred release, the clock first, then the start itself (the swap)
        checks.mayRelease = [&]() {
            return backendInfoWorkerMayRelease( now(), startedAtNs, boundNs ) && gate.beginRelease();
        };
        checks.released = [&]() { gate.endRelease(); };
        const bool answered = tryBackend( static_cast<const BackendInfoCallChecks &>( checks ) );
        gate.release();
        if( answered ) return 1;
        if( wedged() ) return 0;
        tick();
    }
}

// r13 (r12 OPEN, the class of PLAYBACK-BACKEND-PROBE-WAIT-WALL-CLOCK-1): the GUI thread's wait for the backend-info
// answer. It was std::future::wait_until on the steady deadline, which MinGW libstdc++ (no futex, no
// pthread_cond_clockwait) converts once, at entry, into a system_clock deadline: a wall clock set back during the wait
// held the GUI thread for the step (60 s) past the 500 ms bound. The wait is now DetachedThread.h's steady poll: it reads
// the worker's finished flag and the steady clock only, and sleeps relative durations no longer than what is left.
// The verdict is the r6 one (backendInfoVerdict): the read's OWN stamp decides, the steady time the worker took when its
// read returned, written before its release store of finished. AnsweredInTime: the poll saw the answer by the deadline
// (so the stamp is at or before it), or the answer is visible now and its stamp is at or before the deadline. r13 pass 1
// (adversary 9d02f706 A2): an after-publication stamp refused a read that returned at 498 ms and was published at 499 ms
// when its worker was descheduled before stamping and the waiter woke at 501 ms; the read's own stamp has no such gap.
// AnsweredLate: visible, stamped after the deadline (its read has returned and holds no backend mutex). NoAnswer: not
// visible when the wait ended (a read may be in flight). now and sleep are test seams; the app uses the defaults.
// tests/console/preview_evidence_answer_wait_sweep.cpp drives this function with a fake clock.
#define PREVIEW_EVIDENCE_BACKEND_INFO_STEADY_WAIT 2

enum class BackendInfoWait
{
    AnsweredInTime,
    AnsweredLate,
    NoAnswer
};

// answeredAt() is read only after finished() returned true (an acquire load that sees the worker's release store).
template <class Finished, class AnsweredAt>
BackendInfoWait waitBackendInfoAnswer( Finished finished, AnsweredAt answeredAt,
                                       std::chrono::steady_clock::time_point deadline,
                                       steady_poll::NowFn now = steady_poll::steadyNow,
                                       steady_poll::SleepFn sleep = steady_poll::relativeSleep )
{
    if( steady_poll::waitSteadyPolled( finished, deadline, steady_poll::kSliceMs, now, sleep ) )
        return BackendInfoWait::AnsweredInTime;
    if( !finished() ) return BackendInfoWait::NoAnswer;
    return answeredAt() <= deadline ? BackendInfoWait::AnsweredInTime : BackendInfoWait::AnsweredLate;
}

} // namespace preview_evidence

#endif // PREVIEW_EVIDENCE_DEADLINE_H
