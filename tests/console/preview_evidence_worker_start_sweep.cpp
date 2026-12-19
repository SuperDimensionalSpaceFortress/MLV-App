// GPU-PREVIEW-PRESENTATION-RUNTIME-1 r8 (adversary fc79fa4d pass-2 A15): a fake-clock sweep of the session-end
// backend-info WORKER (finishPreviewEvidenceSession's detached thread), driving the loop it runs with
// preview_evidence::backendInfoWorkerMayTry (platform/qt/PreviewEvidenceDeadline.h). Standard C++ only; no sleeps.
// tools/repo_hygiene/test_preview_presentation_runtime.py builds and runs it with any g++/c++ on PATH.
//
// Model (all in ms; t=0 is the instant the GUI thread takes its deadline, before the worker exists):
//   the worker is first scheduled at `start`; the backend mutex is free from `freeAt` on (or never);
//   each loop iteration that finds the mutex taken costs `step` (Sleep(1) is 1 to 16 ms on Windows).
//   r8 loop:   at each instant t, stop unless backendInfoWorkerMayTry(t); else take the mutex if free (ENTER at t),
//              else t += step.
//   --old:     the rule before r8, llrpGpuPlaybackReconGetBackendInfoWithin(info, mutexWait) called at `start`:
//              its deadline is start + mutexWait; the first trylock skips the deadline and wedge check, so a free
//              mutex is taken at once, and a taken one is retried until that deadline or the GUI's wedge latch
//              (set at the bound when no answer came).
// The invariant: the worker ENTERS the backend (which runs the queued deferred releases) only before both its mutex
// allowance and the session bound, both counted from t=0, whatever the worker start, mutex-free time and step.
// Liveness: a worker that starts inside both with the mutex free enters at once.

#include "../../platform/qt/PreviewEvidenceDeadline.h"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

namespace
{

const std::int64_t kNever = -1;

// The instant (ms) the worker takes the mutex, or -1 when it never does.
std::int64_t enterAt( bool oldRule, std::int64_t bound, std::int64_t mutexWait, std::int64_t start,
                      std::int64_t freeAt, std::int64_t step )
{
    const std::int64_t ms = 1000000;
    const std::int64_t startedAtNs = 987654321;   // an arbitrary steady-clock origin
    auto mutexFree = [&]( std::int64_t t ) { return freeAt != kNever && t >= freeAt; };
    if( !oldRule )
    {
        for( std::int64_t t = start;; t += step )
        {
            if( !preview_evidence::backendInfoWorkerMayTry( startedAtNs + t * ms, startedAtNs, mutexWait * ms,
                                                            bound * ms ) )
                return -1;
            if( mutexFree( t ) ) return t;
        }
    }
    const std::int64_t deadline = start + mutexWait;
    for( std::int64_t t = start;; t += step )
    {
        if( mutexFree( t ) ) return t;
        const bool wedged = t >= bound;   // the GUI latched the wedge at the bound (no answer by then)
        if( t >= deadline || wedged ) return -1;
    }
}

} // namespace

int main( int argc, char **argv )
{
    const bool oldRule = argc > 1 && std::strcmp( argv[1], "--old" ) == 0;
    struct Limits { std::int64_t bound, mutexWait; };
    const Limits limits[] = { { 500, 400 }, { 500, 500 }, { 500, 600 }, { 1, 1 }, { 1000, 400 } };
    std::vector<std::int64_t> starts;
    for( std::int64_t s = 0; s <= 1000; s += 5 ) starts.push_back( s );
    for( const std::int64_t s : { 1, 399, 401, 499, 501, 999 } ) starts.push_back( s );
    const std::int64_t freeAts[] = { 0, 1, 100, 250, 399, 400, 450, 499, 500, 520, 700, kNever };
    const std::int64_t steps[] = { 1, 16 };
    long points = 0;
    long failures = 0;
    long livenessFailures = 0;
    for( const Limits &l : limits )
    for( const std::int64_t start : starts )
    for( const std::int64_t freeAt : freeAts )
    for( const std::int64_t step : steps )
    {
        ++points;
        const std::int64_t entered = enterAt( oldRule, l.bound, l.mutexWait, start, freeAt, step );
        const std::int64_t limit = l.mutexWait < l.bound ? l.mutexWait : l.bound;
        if( entered >= 0 && entered >= limit )
        {
            if( failures < 10 )
                std::printf( "SWEEP_FAIL bound_ms=%lld mutex_wait_ms=%lld start_ms=%lld free_at_ms=%lld step_ms=%lld "
                             "entered_at_ms=%lld\n", (long long)l.bound, (long long)l.mutexWait, (long long)start,
                             (long long)freeAt, (long long)step, (long long)entered );
            ++failures;
        }
        // liveness: started inside both limits with the mutex free, it enters at its first instant
        if( start < limit && freeAt != kNever && freeAt <= start && entered != start ) ++livenessFailures;
    }
    // the adversary's input: deadline at 500, worker first scheduled at 520, the mutex free
    const std::int64_t a15 = enterAt( oldRule, 500, 400, 520, 0, 1 );
    if( a15 >= 0 ) std::printf( "ADVERSARY_A15 entered=1 at_ms=%lld\n", (long long)a15 );
    else std::printf( "ADVERSARY_A15 entered=0\n" );
    std::printf( "%s\n", livenessFailures ? "LIVENESS_RED" : "LIVENESS_OK" );
    std::printf( "%s points=%ld failures=%ld liveness_failures=%ld\n", failures ? "SWEEP_RED" : "SWEEP_OK", points,
                 failures, livenessFailures );
    return failures || livenessFailures ? 1 : 0;
}
