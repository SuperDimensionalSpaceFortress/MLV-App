// GPU-PREVIEW-PRESENTATION-RUNTIME-1 r13 (r12 OPEN, the class of PLAYBACK-BACKEND-PROBE-WAIT-WALL-CLOCK-1): a fake-clock
// sweep of the GUI thread's wait for the session-end backend-info answer. It drives preview_evidence::waitBackendInfoAnswer
// (platform/qt/PreviewEvidenceDeadline.h), the one function finishPreviewEvidenceSession calls, with a fake steady clock
// and a fake sleep that oversleeps every request. Standard C++ only; no real sleeps, no threads.
// tools/repo_hygiene/test_preview_presentation_runtime.py builds and runs it with any g++/c++ on PATH.
//
// Model (steady-clock ns; t=0 is the instant the GUI thread takes its deadline, before the worker exists):
//   the worker publishes its answer (the release store of `finished`) at `answerAt` (or never), and stamps its
//   PublishStamp `stampDelay` after that; every sleep the waiter asks for lasts `oversleep` longer than asked; the wall
//   clock is the steady clock until `stepAt`, then `wallStep` behind it (a clock set back during the wait).
//   --old (and any build whose header has no steady wait): the wait as 6c80fedd shipped it, std::future::wait_until on
//   the steady deadline as MinGW libstdc++ runs it with no futex and no pthread_cond_clockwait: the steady deadline is
//   converted ONCE, at entry, into a system_clock deadline (__s_entry + (atime - __c_entry)), the condition wait ends at
//   that wall instant (plus the oversleep) or at the publication, and a ready future is accepted when the stamp taken
//   before the publication is within the bound.
// Invariants, per point:
//   BOUND: the waiter returns no later than deadline + oversleep (one late wake), whatever the wall clock does.
//   SOUND: an answer is accepted only when it was published at or before the deadline.
//   LIVE: an answer published (and stamped) at or before the deadline is accepted.
//   KIND: an unaccepted answer reads AnsweredLate exactly when it was published by the time the waiter returned.

#include "../../platform/qt/PreviewEvidenceDeadline.h"

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

namespace
{

const std::int64_t kNever = -1;
const std::int64_t kMs = 1000000;
const std::int64_t kBoundNs = 500 * kMs;   // finishPreviewEvidenceSession's backendInfoBoundMs
const std::int64_t kOrigin = 987654321;    // an arbitrary steady-clock origin (ns)

struct Case
{
    std::int64_t answerAt, stampDelay, oversleep, stepAt, wallStep;
};

struct Outcome
{
    std::int64_t returnedAt = 0;   // relative to t=0
    bool accepted = false;
    bool answeredLate = false;
};

// the fake world the function-pointer seams read (NowFn / SleepFn are plain function pointers)
std::int64_t g_now = 0;
Case g_case;
#ifdef PREVIEW_EVIDENCE_BACKEND_INFO_STEADY_WAIT
steady_poll::PublishStamp *g_stamp = nullptr;
#endif

std::chrono::steady_clock::time_point at( std::int64_t relNs )
{
    return std::chrono::steady_clock::time_point(
        std::chrono::duration_cast<std::chrono::steady_clock::duration>( std::chrono::nanoseconds( kOrigin + relNs ) ) );
}

bool published() { return g_case.answerAt != kNever && g_now >= g_case.answerAt; }

void advanceTo( std::int64_t target )
{
    if( target > g_now ) g_now = target;
#ifdef PREVIEW_EVIDENCE_BACKEND_INFO_STEADY_WAIT
    // the worker stamps right after its release store; the stamp is visible from its own instant on
    if( g_stamp && g_case.answerAt != kNever && !g_stamp->stamped.load()
     && g_now >= g_case.answerAt + g_case.stampDelay )
    {
        g_stamp->at = at( g_case.answerAt + g_case.stampDelay );
        g_stamp->stamped.store( true );
    }
#endif
}

std::int64_t wallAt( std::int64_t t ) { return ( g_case.stepAt != kNever && t >= g_case.stepAt ) ? t - g_case.wallStep : t; }

// the r6..r11 wait: future::wait_until( steady deadline ) under MinGW libstdc++ (bits/atomic_futex.h, no futex): the
// steady deadline becomes a system_clock one at entry, the condition wait sleeps on the wall clock until it, and a
// spurious or late wake that finds steady now < deadline waits again (that re-check cannot shorten a stretched wait)
Outcome oldWait( std::int64_t deadline )
{
    Outcome o;
    const std::int64_t wallDeadline = wallAt( g_now ) + ( deadline - g_now );
    // the condition wait ends at the publication or at the first instant the wall clock reaches wallDeadline
    std::int64_t wake = kNever;
    for( std::int64_t t = g_now;; )
    {
        if( published() ) { wake = g_now; break; }
        // the next instant something changes: the publication, the wall step, or the wall deadline under the current offset
        std::int64_t next = wallDeadline - ( wallAt( t ) - t );
        if( g_case.answerAt != kNever && g_case.answerAt > t && g_case.answerAt < next ) next = g_case.answerAt;
        if( g_case.stepAt != kNever && g_case.stepAt > t && g_case.stepAt < next ) next = g_case.stepAt;
        if( wallAt( t ) >= wallDeadline ) { advanceTo( t + g_case.oversleep ); wake = g_now; break; }
        t = next > t ? next : t + 1;
        advanceTo( t );
    }
    (void)wake;
    const bool ready = published();
    o.returnedAt = g_now;
    // the old verdict: a ready future, and the worker's stamp taken BEFORE its publication within the bound
    o.accepted = ready && g_case.answerAt <= kBoundNs;
    o.answeredLate = ready && !o.accepted;
    return o;
}

#ifdef PREVIEW_EVIDENCE_BACKEND_INFO_STEADY_WAIT
std::chrono::steady_clock::time_point fakeNow() { return at( g_now ); }
void fakeSleep( steady_poll::Duration span )
{
    advanceTo( g_now + std::chrono::duration_cast<std::chrono::nanoseconds>( span ).count() + g_case.oversleep );
}
#endif

Outcome newWait( std::int64_t deadline )
{
#ifdef PREVIEW_EVIDENCE_BACKEND_INFO_STEADY_WAIT
    steady_poll::PublishStamp stamp;
    g_stamp = &stamp;
    advanceTo( g_now );
    const preview_evidence::BackendInfoWait w = preview_evidence::waitBackendInfoAnswer(
        []() { return published(); }, stamp, at( deadline ), fakeNow, fakeSleep );
    g_stamp = nullptr;
    Outcome o;
    o.returnedAt = g_now;
    o.accepted = w == preview_evidence::BackendInfoWait::PublishedInTime;
    o.answeredLate = w == preview_evidence::BackendInfoWait::AnsweredLate;
    return o;
#else
    return oldWait( deadline );   // a header with no steady wait: the future's wait is all there is
#endif
}

Outcome simulate( bool oldRule, const Case &c )
{
    g_now = 0;
    g_case = c;
    return oldRule ? oldWait( kBoundNs ) : newWait( kBoundNs );
}

} // namespace

int main( int argc, char **argv )
{
    const bool oldRule = argc > 1 && std::strcmp( argv[1], "--old" ) == 0;
#ifdef PREVIEW_EVIDENCE_BACKEND_INFO_STEADY_WAIT
    std::printf( "HEADER_STEADY_WAIT=1 rule=%s\n", oldRule ? "future" : "steady" );
#else
    std::printf( "HEADER_STEADY_WAIT=0 rule=future\n" );
#endif
    std::vector<std::int64_t> answers;
    for( std::int64_t a = 0; a <= 1000; a += 25 ) answers.push_back( a * kMs );
    for( const std::int64_t a : { kBoundNs - 1, kBoundNs, kBoundNs + 1 } ) answers.push_back( a );
    answers.push_back( kNever );
    const std::int64_t stampDelays[] = { 0, 1, kMs };
    const std::int64_t oversleeps[] = { 0, 1, kMs / 2, kMs, 5 * kMs, 12 * kMs };
    struct Step { std::int64_t at, by; };
    const Step steps[] = { { kNever, 0 }, { 1 * kMs, 60000 * kMs } };
    long points = 0, bound = 0, sound = 0, live = 0, kind = 0;
    std::int64_t worstOverNs = 0;
    for( const std::int64_t answerAt : answers )
    for( const std::int64_t stampDelay : stampDelays )
    for( const std::int64_t oversleep : oversleeps )
    for( const Step &s : steps )
    {
        ++points;
        const Case c{ answerAt, stampDelay, oversleep, s.at, s.by };
        const Outcome o = simulate( oldRule, c );
        const bool inTime = answerAt != kNever && answerAt <= kBoundNs;
        const bool boundRed = o.returnedAt > kBoundNs + oversleep;
        const bool soundRed = o.accepted && !inTime;
        const bool liveRed = inTime && answerAt + stampDelay <= kBoundNs && !o.accepted;
        const bool publishedAtReturn = answerAt != kNever && answerAt <= o.returnedAt;
        const bool kindRed = !o.accepted && o.answeredLate != publishedAtReturn;
        if( o.returnedAt - kBoundNs > worstOverNs ) worstOverNs = o.returnedAt - kBoundNs;
        if( ( boundRed || soundRed || liveRed || kindRed ) && bound + sound + live + kind < 10 )
            std::printf( "WAIT_FAIL answer_ns=%lld stamp_delay_ns=%lld oversleep_ns=%lld wall_step_at_ns=%lld "
                         "wall_step_ns=%lld returned_ns=%lld accepted=%d late=%d bound=%d sound=%d live=%d kind=%d\n",
                         (long long)answerAt, (long long)stampDelay, (long long)oversleep, (long long)s.at,
                         (long long)s.by, (long long)o.returnedAt, o.accepted ? 1 : 0, o.answeredLate ? 1 : 0,
                         boundRed ? 1 : 0, soundRed ? 1 : 0, liveRed ? 1 : 0, kindRed ? 1 : 0 );
        bound += boundRed;
        sound += soundRed;
        live += liveRed;
        kind += kindRed;
    }
    // the finding's input: no answer, the wall clock set back 60 s at 1 ms into the 500 ms bound
    const Outcome stepped = simulate( oldRule, Case{ kNever, 0, 0, 1 * kMs, 60000 * kMs } );
    std::printf( "WALL_STEP_60S returned_ms=%lld\n", (long long)( stepped.returnedAt / kMs ) );
    const bool red = bound || sound || live || kind;
    std::printf( "%s points=%ld bound_failures=%ld sound_failures=%ld live_failures=%ld kind_failures=%ld "
                 "worst_over_ns=%lld\n",
                 red ? "WAIT_SWEEP_RED" : "WAIT_SWEEP_OK", points, bound, sound, live, kind, (long long)worstOverNs );
    return red ? 1 : 0;
}
