// GPU-PREVIEW-PRESENTATION-RUNTIME-1 r11 (luna r10 on d44c2803, A15 remained): a fake-clock sweep of the session-end
// backend-info worker with a PAUSE (a deschedule) injected inside its loop, against the session end that gives up at its
// bound. It drives preview_evidence::readBackendInfoInTime and BackendInfoEntryGate (platform/qt/PreviewEvidenceDeadline.h),
// the loop and gate finishPreviewEvidenceSession runs. Standard C++ only; no sleeps, no threads.
// tools/repo_hygiene/test_preview_presentation_runtime.py builds and runs it with any g++/c++ on PATH.
//
// Model (all in ms; t=0 is the instant the GUI thread takes its deadline, before the worker exists):
//   the worker is first scheduled at `start`; the backend mutex is free from `freeAt` on (or never); a try that finds
//   it taken waits `step` before the next one; a free mutex is taken, mayEnter is asked under it, and then the queued
//   deferred releases run one after another (`releases` of them, each lasting `drain`); the answer is stamped when the
//   last one returns.
//   pause A (`pauseGuard`): after each clock read, before what that read decides (the claim, mayEnter, a release start).
//   pause B (`pauseEntry`): after the claim, before the mutex is tried.
//   pause C (`pauseRelease`): r19, after mayEnter (or the previous release) and before the next release starts.
//   pause D (`pauseStart`): r19, after a release has started (its claim), before the backend call is made.
//   The session end runs at bound + `guiLate` unless the answer was stamped by then. With the gate it revokes it, and
//   records what the revoke saw (InBackend or NotEntered).
//   --old (and any build whose header has no gate): the r8 loop as d44c2803 shipped it (MainWindow.cpp:11661-11670): the
//   bound check, then the call, with nothing the session end shares.
// Invariant (UNACCOUNTED): the worker never ENTERS the backend after the session end gave up, unless the session end's
// revoke saw InBackend and that release had STARTED before the session end (a release in flight, which the session end
// latches as wedged). STRICT: no release STARTS after the session end gave up, whatever the pause.
// Liveness: a worker that starts inside both limits with the mutex free and no pause enters at once.
// r17 (adversary 3f565770 A1): STRICT no longer exempts pause B. The worker claimed at 399 ms, paused 102 ms, and then
// took a free mutex at 501 ms, after the session end revoked at 500 ms; the backend's try-lock ran the deferred releases
// without a second look. With PREVIEW_EVIDENCE_BACKEND_INFO_ENTRY_UNDER_LOCK the backend call is handed a mayEnter check
// it runs once it holds the mutex and before any deferred release (llrpGpuPlaybackReconGetBackendInfoGated): the bound
// and the claim are re-read there, so after the session end's revoke no pause anywhere lets the worker enter.
// r19 (adversary bbb82791 A1): mayEnter was one load. It passed at 399 ms, the worker paused (pause C) past the revoke at
// 500 ms, and the first deferred release started at 501 ms; the revoke had found the claim and reported a read in
// flight that had not started. Under a header without PREVIEW_EVIDENCE_BACKEND_INFO_RELEASE_CLAIM a release starts when
// its backend call is made, so pause C and pause D both move that start past the session end (STRICT red). With it each
// release STARTS by a compare-and-swap of the entry gate (claimed -> releasing, after the bound is read again), the very
// atomic the revoke swaps: a release whose claim lost to the revoke never runs, and the rest stay queued.
// r20 (adversary 806ed385 A1, Dot B1): a granted start is still not the call. The release won its swap at 399 ms, the
// worker paused (pause D) past the revoke at 500 ms, and the backend call ran at 501 ms. No check before a call closes
// that gap, so PHYSICAL now fails ANY backend entry after the session end, claimed or not. Under
// PREVIEW_EVIDENCE_BACKEND_INFO_NO_BACKEND_CALL the read makes no backend call at all: under the mutex it asks mayEnter and
// copies the backend's fields (no deferred release, no describe), and its answer is stamped there.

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
    std::int64_t pauseRelease, pauseStart, releases;   // r19
};

struct Outcome
{
    long entriesAfterEnd = 0;       // backend entries (deferred releases) after the session end gave up
    long unaccounted = 0;           // ... that the session end's revoke did not see as InBackend, or started after it
    long startsAfterEnd = 0;        // r19: deferred releases STARTED after the session end gave up
    bool sessionEnded = false;
    bool sawInBackend = false;
    std::int64_t endedAt = kNever;
    std::int64_t firstEntry = kNever;
    std::int64_t lastEntry = kNever;
    std::int64_t firstStartAfterEnd = kNever;
    std::int64_t copiedAt = kNever;   // r20: when a read with no backend call copied the fields (its answer)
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
            advanceBy( m_c.pauseGuard );   // pause A: the check below is made on `read`, what it decides after the pause
            return origin + read * ms;
        };
#if defined( PREVIEW_EVIDENCE_BACKEND_INFO_NO_BACKEND_CALL )
        // r20: mayEnter under the mutex, then the fields are copied and the answer stamped; no backend call (no ENTER)
        auto tryBackend = [&]( const preview_evidence::BackendInfoCallChecks &checks ) {
            advanceBy( m_c.pauseEntry );   // pause B: claimed, not yet in the backend
            if( m_c.freeAt == kNever || m_now < m_c.freeAt ) return false;
            if( !checks.mayEnter() ) return false;   // held the free mutex, refused: let go untouched
            m_stampedAt = m_now;
            m_out.copiedAt = m_now;
            return true;
        };
#elif defined( PREVIEW_EVIDENCE_BACKEND_INFO_RELEASE_CLAIM )
        // r19: mayEnter under the mutex, then each deferred release starts only by checks.mayRelease (the gate's claim)
        auto tryBackend = [&]( const preview_evidence::BackendInfoCallChecks &checks ) {
            advanceBy( m_c.pauseEntry );   // pause B: claimed, not yet in the backend
            if( m_c.freeAt == kNever || m_now < m_c.freeAt ) return false;
            if( !checks.mayEnter() ) return false;   // held the free mutex, refused: let go with no deferred release run
            return drainAll( [&]() {
                if( !checks.mayRelease() ) return false;
                startRelease();   // the start is the claim that won: the instant the revoke can see
                return true;
            }, [&]() { checks.released(); }, false );
        };
#elif defined( PREVIEW_EVIDENCE_BACKEND_INFO_ENTRY_UNDER_LOCK )
        // r17: the mutex is taken first; mayEnter runs under it, before the deferred releases (ENTER)
        auto tryBackend = [&]( auto mayEnter ) {
            advanceBy( m_c.pauseEntry );   // pause B: claimed, not yet in the backend
            if( m_c.freeAt == kNever || m_now < m_c.freeAt ) return false;
            if( !mayEnter() ) return false;   // held the free mutex, refused: it is let go with no deferred release run
            return drainAll( []() { return true; }, []() {}, true );   // nothing gates a release: it starts at its call
        };
#else
        auto tryBackend = [&]() {
            advanceBy( m_c.pauseEntry );   // pause B: claimed, not yet in the backend
            if( m_c.freeAt == kNever || m_now < m_c.freeAt ) return false;
            return drainAll( []() { return true; }, []() {}, true );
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
    // the deferred releases, one after another: pause C, the start, pause D, the backend call (ENTER), its drain
    template <class MayRelease, class Released>
    bool drainAll( MayRelease mayRelease, Released released, bool startsAtCall )
    {
        for( std::int64_t r = 0; r < m_c.releases; ++r )
        {
            advanceBy( m_c.pauseRelease );   // pause C: entered, this release not yet started
            if( !mayRelease() ) return false;   // refused: it never starts, the rest stay queued
            advanceBy( m_c.pauseStart );   // pause D: started (claimed), the backend call not yet made
            if( startsAtCall ) startRelease();   // no claim in this header: the release starts at its call
            m_finalRelease = r + 1 == m_c.releases;
            enter();
            advanceBy( m_c.drain );
            released();
        }
        return true;
    }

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
#if defined( PREVIEW_EVIDENCE_BACKEND_INFO_NO_BACKEND_CALL )
            // d44c2803's call (this header's tryBackend makes no backend call): pause B, the mutex if free, then every
            // deferred release with no check, each starting at its call
            advanceBy( m_c.pauseEntry );
            if( m_c.freeAt != kNever && m_now >= m_c.freeAt && drainAll( []() { return true; }, []() {}, true ) )
                return 1;
#elif defined( PREVIEW_EVIDENCE_BACKEND_INFO_RELEASE_CLAIM )
            // d44c2803's call: no check under the mutex, none before a release
            preview_evidence::BackendInfoCallChecks open;
            open.mayEnter = []() { return true; };
            open.mayRelease = []() { return true; };
            open.released = []() {};
            if( tryBackend( open ) ) return 1;
#elif defined( PREVIEW_EVIDENCE_BACKEND_INFO_ENTRY_UNDER_LOCK )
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

    void startRelease()
    {
        m_lastStart = m_now;
        if( m_out.sessionEnded )
        {
            if( m_out.firstStartAfterEnd == kNever ) m_out.firstStartAfterEnd = m_now;
            ++m_out.startsAfterEnd;
        }
    }

    void enter()
    {
        if( m_out.firstEntry == kNever ) m_out.firstEntry = m_now;
        m_out.lastEntry = m_now;
        if( m_out.sessionEnded )
        {
            ++m_out.entriesAfterEnd;
            // accounted only as a release in flight: the revoke saw InBackend and this release started before the end
            if( !m_out.sawInBackend || !m_claimedAtEnd || m_lastStart == kNever || m_lastStart >= m_out.endedAt )
                ++m_out.unaccounted;
        }
        m_entered = true;
    }

    void advanceBy( std::int64_t dt ) { advanceTo( m_now + dt ); }

    void advanceTo( std::int64_t target )
    {
        const std::int64_t endAt = m_c.bound + m_c.guiLate;
        // the session end runs at endAt unless the answer was stamped before it (a drain still running at endAt, or a
        // release still to come, has no answer yet)
        if( !m_out.sessionEnded && target >= endAt && !answerStampedBy( endAt ) )
        {
            m_now = endAt > m_now ? endAt : m_now;
            sessionEnd();
        }
        if( target > m_now ) m_now = target;
    }

    bool answerStampedBy( std::int64_t endAt ) const
    {
        // r20: a read with no backend call is stamped when it copied the fields
        if( m_stampedAt != kNever ) return m_stampedAt <= endAt;
        // the last release always answers: its stamp is its entry plus the drain, whether or not the clock has reached it
        return m_entered && m_finalRelease && m_out.lastEntry + m_c.drain <= endAt;
    }

    void sessionEnd()
    {
        m_out.sessionEnded = true;
        m_out.endedAt = m_now;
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
    std::int64_t m_lastStart = kNever;
    std::int64_t m_stampedAt = kNever;   // r20: the instant a read with no backend call copied the fields
    bool m_wedged = false;
    bool m_entered = false;
    bool m_finalRelease = false;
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
#ifdef PREVIEW_EVIDENCE_BACKEND_INFO_RELEASE_CLAIM
    std::printf( "HEADER_RELEASE_CLAIM=1\n" );
#else
    std::printf( "HEADER_RELEASE_CLAIM=0\n" );
#endif
#ifdef PREVIEW_EVIDENCE_BACKEND_INFO_NO_BACKEND_CALL
    std::printf( "HEADER_NO_BACKEND_CALL=1\n" );
#else
    std::printf( "HEADER_NO_BACKEND_CALL=0\n" );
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
    // r19: the fastest and the slowest deferred release (0 ms, 50 ms, and 450 ms, which alone outlasts what is left of
    // the bound after any entry past 50 ms)
    const std::int64_t drains[] = { 0, 50, 450 };
    const std::int64_t guiLates[] = { 0, 7 };
    // r19 (adversary bbb82791 A1): the pause between mayEnter (or the previous release) and the next release start,
    // across the bound on both sides (1, 101 and 102 ms from an entry at 399 ms land at 400, 500 and 501 ms)
    const std::int64_t pauseReleases[] = { 0, 1, 101, 102, 600 };
    const std::int64_t pauseStarts[] = { 0, 102 };   // after a release started, before its call
    const std::int64_t releaseCounts[] = { 1, 2 };
    long points = 0, unaccounted = 0, strictFailures = 0, livenessFailures = 0, inFlight = 0, physicalFailures = 0;
    for( const Limits &l : limits )
    for( const std::int64_t start : starts )
    for( const std::int64_t freeAt : freeAts )
    for( const std::int64_t step : steps )
    for( const std::int64_t pauseGuard : pauseGuards )
    for( const std::int64_t pauseEntry : pauseEntries )
    for( const std::int64_t drain : drains )
    for( const std::int64_t guiLate : guiLates )
    for( const std::int64_t pauseRelease : pauseReleases )
    for( const std::int64_t pauseStart : pauseStarts )
    for( const std::int64_t releases : releaseCounts )
    {
        ++points;
        const Case c{ l.bound, l.mutexWait, start, freeAt, step, pauseGuard, pauseEntry, drain, guiLate,
                      pauseRelease, pauseStart, releases };
        const Outcome o = simulate( oldRule, c );
        // r17 (adversary 3f565770 A1): pause B is no longer exempt. r19 (adversary bbb82791 A1): STRICT is about the
        // START of a release (its claim); a release that started before the session end and is still running is the
        // read in flight the revoke reports (UNACCOUNTED checks that it did)
        const bool strictRed = o.startsAfterEnd > 0;
        if( ( o.unaccounted > 0 || strictRed || o.entriesAfterEnd > 0 ) && unaccounted + strictFailures + physicalFailures < 10 )
            std::printf( "PAUSE_FAIL bound_ms=%lld mutex_wait_ms=%lld start_ms=%lld free_at_ms=%lld step_ms=%lld "
                         "pause_guard_ms=%lld pause_entry_ms=%lld drain_ms=%lld gui_late_ms=%lld pause_release_ms=%lld "
                         "pause_start_ms=%lld releases=%lld entered_at_ms=%lld started_after_end_at_ms=%lld "
                         "after_end=%ld saw_in_backend=%d\n",
                         (long long)l.bound, (long long)l.mutexWait, (long long)start, (long long)freeAt,
                         (long long)step, (long long)pauseGuard, (long long)pauseEntry, (long long)drain,
                         (long long)guiLate, (long long)pauseRelease, (long long)pauseStart, (long long)releases,
                         (long long)o.lastEntry, (long long)o.firstStartAfterEnd, o.entriesAfterEnd,
                         o.sawInBackend ? 1 : 0 );
        if( o.unaccounted > 0 ) ++unaccounted;
        if( strictRed ) ++strictFailures;
        if( o.entriesAfterEnd > 0 && o.unaccounted == 0 ) ++inFlight;
        // r20 (adversary 806ed385 A1): PHYSICAL, any backend entry after the session end, whatever was claimed before it
        if( o.entriesAfterEnd > 0 ) ++physicalFailures;
        const std::int64_t limit = l.mutexWait < l.bound ? l.mutexWait : l.bound;
        if( pauseGuard == 0 && pauseEntry == 0 && pauseRelease == 0 && pauseStart == 0 && start < limit
         && freeAt != kNever && freeAt <= start && o.firstEntry != start && o.copiedAt != start )
            ++livenessFailures;   // r20: a read with no backend call is live when it copied the fields at once
    }
    // luna r10's input: bound 500, allowance 400; the check passes at 399 ms, the worker is descheduled until 501 ms
    const Outcome luna = simulate( oldRule, Case{ 500, 400, 399, 0, 1, 102, 0, 0, 0, 0, 0, 1 } );
    if( luna.firstEntry != kNever )
        std::printf( "LUNA_A15 entered=1 at_ms=%lld after_end=%ld\n", (long long)luna.firstEntry, luna.entriesAfterEnd );
    else std::printf( "LUNA_A15 entered=0\n" );
    // r17: adversary 3f565770 A1's input: bound 500, allowance 400; the claim at 399 ms, a 102 ms pause before the call,
    // the session end revokes and wedges at 500 ms, the mutex is free when the worker resumes at 501 ms
    const Outcome a1 = simulate( oldRule, Case{ 500, 400, 399, 0, 1, 0, 102, 0, 0, 0, 0, 1 } );
    if( a1.firstEntry != kNever )
        std::printf( "SOL_A1 entered=1 at_ms=%lld after_end=%ld\n", (long long)a1.firstEntry, a1.entriesAfterEnd );
    else std::printf( "SOL_A1 entered=0\n" );
    if( a1.entriesAfterEnd > 0 ) ++strictFailures;
    // r19: adversary bbb82791 A1's input: a free mutex and one pending release; mayEnter passes at 399 ms, the worker
    // pauses 102 ms, the session end revokes at 500 ms, and the worker resumes at 501 ms to start the release
    const Outcome b1 = simulate( oldRule, Case{ 500, 400, 399, 0, 1, 0, 0, 0, 0, 102, 0, 1 } );
    if( b1.startsAfterEnd > 0 )
        std::printf( "SOL_BBB82791_A1 started=1 at_ms=%lld after_end=%ld saw_in_backend=%d\n",
                     (long long)b1.firstStartAfterEnd, b1.startsAfterEnd, b1.sawInBackend ? 1 : 0 );
    else std::printf( "SOL_BBB82791_A1 started=0 entered=%d\n", b1.firstEntry != kNever ? 1 : 0 );
    if( b1.startsAfterEnd > 0 ) ++strictFailures;
    // r20: adversary 806ed385 A1's input: a free mutex and one pending release; mayEnter and the release's start both
    // pass at 399 ms, the worker pauses 102 ms before the backend call (pause D), the session end revokes at 500 ms
    const Outcome c1 = simulate( oldRule, Case{ 500, 400, 399, 0, 1, 0, 0, 0, 0, 0, 102, 1 } );
    if( c1.entriesAfterEnd > 0 )
        std::printf( "SOL_806ED385_A1 entered_after_end=%ld at_ms=%lld saw_in_backend=%d\n", c1.entriesAfterEnd,
                     (long long)c1.firstEntry, c1.sawInBackend ? 1 : 0 );
    else std::printf( "SOL_806ED385_A1 entered_after_end=0 entered=%d\n", c1.firstEntry != kNever ? 1 : 0 );
    if( c1.entriesAfterEnd > 0 ) ++physicalFailures;
    std::printf( "%s\n", livenessFailures ? "LIVENESS_RED" : "LIVENESS_OK" );
    const bool red = unaccounted || strictFailures || livenessFailures || physicalFailures;
    std::printf( "%s points=%ld unaccounted=%ld strict_failures=%ld in_flight_accounted=%ld liveness_failures=%ld "
                 "physical_failures=%ld\n",
                 red ? "PAUSE_SWEEP_RED" : "PAUSE_SWEEP_OK", points, unaccounted, strictFailures, inFlight,
                 livenessFailures, physicalFailures );
    return red ? 1 : 0;
}
