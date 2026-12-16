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

} // namespace preview_evidence

#endif // PREVIEW_EVIDENCE_DEADLINE_H
