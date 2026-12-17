#ifndef PREVIEW_EVIDENCE_DEADLINE_H
#define PREVIEW_EVIDENCE_DEADLINE_H

// GPU-PREVIEW-PRESENTATION-RUNTIME-1 r6 (adversary 8b07f68d A17): the verdict on the session-end backend-info read.
// Standard C++ only, so tests/console/preview_evidence_deadline_sweep.cpp drives it with a fake clock.

#include <cstdint>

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
// before it fulfils its promise; it is read only when ready is true.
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

} // namespace preview_evidence

#endif // PREVIEW_EVIDENCE_DEADLINE_H
