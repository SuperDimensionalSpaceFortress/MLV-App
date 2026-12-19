// GPU-PREVIEW-PRESENTATION-RUNTIME-1 r11 (luna r10 on d44c2803, A15 remained): a fake-clock sweep of the session-end
// backend-info worker with a PAUSE (a deschedule) injected inside its loop, against the session end that gives up at its
// bound. It drives preview_evidence::readBackendInfoInTime and BackendInfoEntryGate (platform/qt/PreviewEvidenceDeadline.h),
// the loop and gate finishPreviewEvidenceSession runs. Standard C++ only; no sleeps, no threads.
// tools/repo_hygiene/test_preview_presentation_runtime.py builds and runs it with any g++/c++ on PATH.
//
// Model (all in ms; t=0 is the instant the GUI thread takes its deadline, before the worker exists):
//   the worker is first scheduled at `start`; the backend mutex is free from `freeAt` on (or never); a try that finds
//   it taken waits `step` before the next one; a free mutex is taken and the queued deferred releases run (ENTER), then
//   the drain lasts `drain` before the answer is stamped.
//   pause A (`pauseGuard`): after each clock read, before the call is claimed: the bound check passed on a stale instant.
//   pause B (`pauseEntry`): after the claim, before the mutex is tried.
//   The session end runs at bound + `guiLate` unless the answer was stamped by then. With the gate it revokes it, and
//   records what the revoke saw (InBackend or NotEntered).
//   --old (and any build whose header has no gate): the r8 loop as d44c2803 shipped it (MainWindow.cpp:11661-11670): the
//   bound check, then the call, with nothing the session end shares.
// Invariant (UNACCOUNTED): the worker never ENTERS the backend after the session end gave up, unless the session end's
// revoke saw that very entry claimed (InBackend: a read that entered within the bound and is in flight, which the session
// end latches as wedged). STRICT: with no pause B, the worker never enters after the session end at all (luna's repro:
// the bound check passes, the worker is descheduled across the bound, then it would call the backend).
// Liveness: a worker that starts inside both limits with the mutex free and no pause enters at once.
// r17 (adversary 3f565770 A1): STRICT no longer exempts pause B. The worker claimed at 399 ms, paused 102 ms, and then
// took a free mutex at 501 ms, after the session end revoked at 500 ms; the backend's try-lock ran the deferred releases
// without a second look. With PREVIEW_EVIDENCE_BACKEND_INFO_ENTRY_UNDER_LOCK the backend call is handed a mayEnter check
// it runs once it holds the mutex and before any deferred release (llrpGpuPlaybackReconGetBackendInfoGated): the bound
// and the claim are re-read there, so after the session end's revoke no pause anywhere lets the worker enter.

#include "../../platform/qt/PreviewEvidenceDeadline.h"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

namespace
{

const std::int64_t kNever = -1;

struct Case
{
    std::int64_t bound, mutexWait, start, freeAt, step, pauseGuard, pauseEntry, drain, guiLate;
};

struct Outcome
{
    long entriesAfterEnd = 0;       // backend entries (deferred releases) after the session end gave up
    long unaccounted = 0;           // ... that the session end's revoke did not see as InBackend
    bool sessionEnded = false;
    bool sawInBackend = false;
    std::int64_t firstEntry = kNever;
    std::int64_t lastEntry = kNever;
    int read = 0;
};

class World
{
public:
    World( const Case &c, bool oldRule ) : m_c( c ), m_old( oldRule ) {}

    Outcome run()
    {
        advanceTo( m_c.start );   // the worker is first scheduled here; the session end may already have run
        const std::int64_t ms = 1000000;
        const std::int64_t origin = 987654321;   // an arbitrary steady-clock origin
        auto now = [&]() {
            const std::int64_t read = m_now;
            advanceBy( m_c.pauseGuard );   // pause A: the check below is made on `read`, the claim after the pause
            return origin + read * ms;
        };
#ifdef PREVIEW_EVIDENCE_BACKEND_INFO_ENTRY_UNDER_LOCK
        // r17: the mutex is taken first; mayEnter runs under it, before the deferred releases (ENTER)
        auto tryBackend = [&]( auto mayEnter ) {
            advanceBy( m_c.pauseEntry );   // pause B: claimed, not yet in the backend
            if( m_c.freeAt == kNever || m_now < m_c.freeAt ) return false;
            if( !mayEnter() ) return false;   // held the free mutex, refused: it is let go with no deferred release run
            enter();
            advanceBy( m_c.drain );
            return true;
        };
#else
        auto tryBackend = [&]() {
            advanceBy( m_c.pauseEntry );   // pause B: claimed, not yet in the backend
            if( m_c.freeAt == kNever || m_now < m_c.freeAt ) return false;
            enter();
            advanceBy( m_c.drain );
            return true;
        };
#endif
        auto wedged = [&]() { return m_wedged; };
        auto tick = [&]() { advanceBy( m_c.step ); };
        if( m_old ) m_out.read = r8Loop( origin, now, tryBackend, wedged, tick );
        else m_out.read = gatedLoop( origin, now, tryBackend, wedged, tick );
        if( m_out.read ) m_answered = true;
        return m_out;
    }

private:
    template <class Now, class Try, class Wedged, class Tick>
    int r8Loop( std::int64_t origin, Now now, Try tryBackend, Wedged wedged, Tick tick )
    {
        // d44c2803 platform/qt/MainWindow.cpp:11661-11670, the clock and the backend replaced by the model's
        const std::int64_t ms = 1000000;
        for( ;; )
        {
            const std::int64_t nowNs = now();
            if( !preview_evidence::backendInfoWorkerMayTry( nowNs, origin, m_c.mutexWait * ms, m_c.bound * ms ) )
                return 0;
#ifdef PREVIEW_EVIDENCE_BACKEND_INFO_ENTRY_UNDER_LOCK
            if( tryBackend( []() { return true; } ) ) return 1;   // d44c2803's call: no check under the mutex
#else
            if( tryBackend() ) return 1;
#endif
            if( wedged() ) return 0;
            tick();
        }
    }

    template <class Now, class Try, class Wedged, class Tick>
    int gatedLoop( std::int64_t origin, Now now, Try tryBackend, Wedged wedged, Tick tick )
    {
#ifdef PREVIEW_EVIDENCE_BACKEND_INFO_ENTRY_GATE
        const std::int64_t ms = 1000000;
        return preview_evidence::readBackendInfoInTime( m_gate, origin, m_c.mutexWait * ms, m_c.bound * ms, now,
                                                        tryBackend, wedged, tick );
#else
        return r8Loop( origin, now, tryBackend, wedged, tick );   // a header with no gate: the r8 loop is all there is
#endif
    }

    void enter()
    {
        if( m_out.firstEntry == kNever ) m_out.firstEntry = m_now;
        m_out.lastEntry = m_now;
        if( m_out.sessionEnded )
        {
            ++m_out.entriesAfterEnd;
            if( !m_out.sawInBackend || !m_claimedAtEnd ) ++m_out.unaccounted;
        }
        m_entered = true;
    }

    void advanceBy( std::int64_t dt ) { advanceTo( m_now + dt ); }

    void advanceTo( std::int64_t target )
    {
        const std::int64_t endAt = m_c.bound + m_c.guiLate;
        // the session end runs at endAt unless the answer was stamped before it (an entry whose drain is still running
        // at endAt has no answer yet)
        if( !m_out.sessionEnded && target >= endAt && !answerStampedBy( endAt ) )
        {
            m_now = endAt > m_now ? endAt : m_now;
            sessionEnd();
        }
        if( target > m_now ) m_now = target;
    }

    bool answerStampedBy( std::int64_t endAt ) const
    {
        // an entry always answers: its stamp is the entry plus the drain, whether or not the clock has reached it yet
        return m_entered && m_out.lastEntry + m_c.drain <= endAt;
    }

    void sessionEnd()
    {
        m_out.sessionEnded = true;
        m_wedged = true;   // the wedge latch (finishPreviewEvidenceSession, an unanswered read)
#ifdef PREVIEW_EVIDENCE_BACKEND_INFO_ENTRY_GATE
        if( !m_old )
        {
            m_out.sawInBackend = m_gate.revoke() == preview_evidence::BackendInfoEntry::InBackend;
            m_claimedAtEnd = m_out.sawInBackend;
        }
#endif
    }

    const Case m_c;
    const bool m_old;
    std::int64_t m_now = 0;
    bool m_wedged = false;
    bool m_entered = false;
    bool m_answered = false;
    bool m_claimedAtEnd = false;
    Outcome m_out;
#ifdef PREVIEW_EVIDENCE_BACKEND_INFO_ENTRY_GATE
    preview_evidence::BackendInfoEntryGate m_gate;
#endif
};

Outcome simulate( bool oldRule, const Case &c ) { return World( c, oldRule ).run(); }

} // namespace

int main( int argc, char **argv )
{
    const bool oldRule = argc > 1 && std::strcmp( argv[1], "--old" ) == 0;
#ifdef PREVIEW_EVIDENCE_BACKEND_INFO_ENTRY_GATE
    std::printf( "HEADER_GATE=1 rule=%s\n", oldRule ? "r8" : "gate" );
#else
    std::printf( "HEADER_GATE=0 rule=r8\n" );
#endif
    struct Limits { std::int64_t bound, mutexWait; };
    const Limits limits[] = { { 500, 400 }, { 500, 500 }, { 500, 600 }, { 1, 1 }, { 1000, 400 } };
    std::vector<std::int64_t> starts;
    for( std::int64_t s = 0; s <= 1000; s += 25 ) starts.push_back( s );
    for( const std::int64_t s : { 1, 399, 401, 499, 501 } ) starts.push_back( s );
    const std::int64_t freeAts[] = { 0, 250, 399, 499, 500, 700, kNever };
    const std::int64_t steps[] = { 1, 16 };
    const std::int64_t pauseGuards[] = { 0, 1, 2, 50, 101, 102, 600 };
    const std::int64_t pauseEntries[] = { 0, 1, 102 };
    const std::int64_t drains[] = { 0, 50 };
    const std::int64_t guiLates[] = { 0, 7 };
    long points = 0, unaccounted = 0, strictFailures = 0, livenessFailures = 0, inFlight = 0;
    for( const Limits &l : limits )
    for( const std::int64_t start : starts )
    for( const std::int64_t freeAt : freeAts )
    for( const std::int64_t step : steps )
    for( const std::int64_t pauseGuard : pauseGuards )
    for( const std::int64_t pauseEntry : pauseEntries )
    for( const std::int64_t drain : drains )
    for( const std::int64_t guiLate : guiLates )
    {
        ++points;
        const Case c{ l.bound, l.mutexWait, start, freeAt, step, pauseGuard, pauseEntry, drain, guiLate };
        const Outcome o = simulate( oldRule, c );
        // r17 (adversary 3f565770 A1): pause B is no longer exempt (it was `pauseEntry == 0 &&` here)
        const bool strictRed = o.entriesAfterEnd > 0;
        if( ( o.unaccounted > 0 || strictRed ) && unaccounted + strictFailures < 10 )
            std::printf( "PAUSE_FAIL bound_ms=%lld mutex_wait_ms=%lld start_ms=%lld free_at_ms=%lld step_ms=%lld "
                         "pause_guard_ms=%lld pause_entry_ms=%lld drain_ms=%lld gui_late_ms=%lld entered_at_ms=%lld "
                         "after_end=%ld saw_in_backend=%d\n",
                         (long long)l.bound, (long long)l.mutexWait, (long long)start, (long long)freeAt,
                         (long long)step, (long long)pauseGuard, (long long)pauseEntry, (long long)drain,
                         (long long)guiLate, (long long)o.lastEntry, o.entriesAfterEnd, o.sawInBackend ? 1 : 0 );
        if( o.unaccounted > 0 ) ++unaccounted;
        if( strictRed ) ++strictFailures;
        if( o.entriesAfterEnd > 0 && o.unaccounted == 0 ) ++inFlight;
        const std::int64_t limit = l.mutexWait < l.bound ? l.mutexWait : l.bound;
        if( pauseGuard == 0 && pauseEntry == 0 && start < limit && freeAt != kNever && freeAt <= start
         && o.firstEntry != start )
            ++livenessFailures;
    }
    // luna r10's input: bound 500, allowance 400; the check passes at 399 ms, the worker is descheduled until 501 ms
    const Outcome luna = simulate( oldRule, Case{ 500, 400, 399, 0, 1, 102, 0, 0, 0 } );
    if( luna.firstEntry != kNever )
        std::printf( "LUNA_A15 entered=1 at_ms=%lld after_end=%ld\n", (long long)luna.firstEntry, luna.entriesAfterEnd );
    else std::printf( "LUNA_A15 entered=0\n" );
    // r17: adversary 3f565770 A1's input: bound 500, allowance 400; the claim at 399 ms, a 102 ms pause before the call,
    // the session end revokes and wedges at 500 ms, the mutex is free when the worker resumes at 501 ms
    const Outcome a1 = simulate( oldRule, Case{ 500, 400, 399, 0, 1, 0, 102, 0, 0 } );
    if( a1.firstEntry != kNever )
        std::printf( "SOL_A1 entered=1 at_ms=%lld after_end=%ld\n", (long long)a1.firstEntry, a1.entriesAfterEnd );
    else std::printf( "SOL_A1 entered=0\n" );
    if( a1.entriesAfterEnd > 0 ) ++strictFailures;
    std::printf( "%s\n", livenessFailures ? "LIVENESS_RED" : "LIVENESS_OK" );
    const bool red = unaccounted || strictFailures || livenessFailures;
    std::printf( "%s points=%ld unaccounted=%ld strict_failures=%ld in_flight_accounted=%ld liveness_failures=%ld\n",
                 red ? "PAUSE_SWEEP_RED" : "PAUSE_SWEEP_OK", points, unaccounted, strictFailures, inFlight,
                 livenessFailures );
    return red ? 1 : 0;
}
