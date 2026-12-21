// GPU-PREVIEW-PRESENTATION-RUNTIME-1 r6 (adversary 8b07f68d A17): a fake-clock sweep of the session-end
// backend-info verdict (platform/qt/PreviewEvidenceDeadline.h). Standard C++ only; no sleeps.
// tools/repo_hygiene/test_preview_presentation_runtime.py builds and runs it with any g++/c++ on PATH.
//
// Model of one session end (all in ms, t=0 is the instant the deadline is taken, before the thread is created):
//   the reader thread starts after `gap`, works for `work`, and stamps its answer at gap + work;
//   the GUI thread's wait returns at the answer when that is within the bound, else it is next scheduled at
//   `observe` (>= the bound) and sees the promise ready when the answer came at or before that instant.
// The invariant: InTime exactly when the thread started and gap + work <= bound; never when the answer came late,
// whenever the GUI thread happens to look.

#include "../../platform/qt/PreviewEvidenceDeadline.h"

#include <cstdint>
#include <cstdio>

using preview_evidence::BackendInfoVerdict;
using preview_evidence::backendInfoVerdict;

int main()
{
    const std::int64_t ms = 1000000;
    const std::int64_t bounds[] = { 1, 500, 1000 };
    const std::int64_t gaps[] = { 0, 25, 100, 450, 500, 600 };
    const std::int64_t observeAfterBound[] = { 0, 1, 200, 2000 };
    const std::int64_t startedAt = 123456789;   // an arbitrary steady-clock origin
    long points = 0;
    long failures = 0;
    for( const std::int64_t bound : bounds )
    for( const std::int64_t gap : gaps )
    for( std::int64_t work = 0; work <= 1000; work += 25 )
    for( const std::int64_t late : observeAfterBound )
    for( int started = 0; started <= 1; ++started )
    {
        const std::int64_t answerAt = gap + work;
        const std::int64_t observe = bound + late;
        const bool ready = started && answerAt <= ( answerAt <= bound ? bound : observe );
        const BackendInfoVerdict got = backendInfoVerdict( started != 0, ready, startedAt,
                                                           startedAt + answerAt * ms, bound * ms );
        const BackendInfoVerdict want = !started ? BackendInfoVerdict::ThreadFailed
                                      : ( answerAt <= bound ? BackendInfoVerdict::InTime
                                                            : BackendInfoVerdict::Overrun );
        ++points;
        if( got != want )
        {
            if( failures < 10 )
                std::printf( "SWEEP_FAIL bound_ms=%lld gap_ms=%lld work_ms=%lld observe_ms=%lld started=%d got=%d want=%d\n",
                             (long long)bound, (long long)gap, (long long)work, (long long)observe, started,
                             (int)got, (int)want );
            ++failures;
        }
    }
    // An answer stamped before the deadline was taken is unreadable, never in time.
    ++points;
    if( backendInfoVerdict( true, true, startedAt, startedAt - 1, 500 * ms ) != BackendInfoVerdict::Overrun )
    {
        std::printf( "SWEEP_FAIL answer_before_start\n" );
        ++failures;
    }
    std::printf( "%s points=%ld failures=%ld\n", failures ? "SWEEP_RED" : "SWEEP_OK", points, failures );
    return failures ? 1 : 0;
}
