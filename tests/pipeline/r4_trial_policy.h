// CI-FLAKE-CORRUPT-FRAME-R4-WORSTGOOD-TIMING-1: the R4 rows' bounds and trial protocol (test_corrupt_frame_playback.cpp),
// header-only and free of MLV types, so the live rows run it on the real reader and the pure rows run it on recorded
// hosted samples and on the adversary's inputs.
#ifndef MLVAPP_TESTS_PIPELINE_R4_TRIAL_POLICY_H
#define MLVAPP_TESTS_PIPELINE_R4_TRIAL_POLICY_H

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <exception>
#include <functional>
#include <limits>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace r4policy
{

const double kSlackMs = 41.7;

// The most of a reading's excess over its call that still counts toward an immediate stall refusal: the probe's own work
// (64 canary words, and one scan of a zero-filled frame, about 1 ms per 6.2M words) can stand in front of a worker's hold
// and shorten the call it precedes, so it is not excused (adversary r6 pass 2 A1: call 240.99 ms, reading 242 ms against
// 241.7). Anything past it is a pause, not the probe: not a pass, measured again (sol r5 A3).
const double kProbeAllowanceMs = 5.0;

inline double stallReadingMs( double readingMs, double callMs )
{
    const double excess = readingMs - callMs;
    return callMs + ( excess < kProbeAllowanceMs ? excess : kProbeAllowanceMs );
}

// CI-FLAKE-CORRUPT-FRAME-R4-THREE-TRIALS-1: the reference of a GOOD frame's wait. A correct wait is the rest of the render
// a cache worker is in plus the render of the frame asked for: two renders. The clean reference is timed with no cache
// worker running; the wait is timed with two workers of two threads each and the polling reader running. So on a host
// with few CPUs the wait read 2.3 to 2.5 clean renders in every trial (jobs 159552824022 and 159352067250) and 1.1 on a
// host with many, with the same code. The limit stays two renders plus 41.7 ms. What changes is WHEN the reference is
// timed: while the entry waits. A companion thread repeats small units of AMaZE work for as long as the good frames are
// visited. It timed the same units before any cache worker ran, so the units it got done during a wait tell how much slower
// a render was during THAT wait.

// The companion's record. marks[0] is the start of its first unit and marks[i] the end of its i-th, back to back;
// cleanMs[i] is what the unit between marks[i] and marks[i + 1] takes with no cache worker running.
struct LoadTrace
{
    std::vector<double> marks, cleanMs;
};
const double kMinUnitMs = 0.001;   // a clean unit under a microsecond was not timed

// The most work the companion can have done in [startMs, endMs], in clean ms: every unit that ran in any part of it counts
// in full. How much of a unit that crosses an end of the interval was done inside is not known, so none of the time outside
// is used to guess it: a pause of the companion out there would make the work look smaller and loosen the bound (adversary
// A2 on 8374f490, a companion descheduled between the wait's end and its next mark; A1 on 084cabcf, the same with a unit
// that ran faster than its clean time).
// NaN: the trace does not cover the interval, or is not a finite, increasing one; there is no reference then, never a
// loose one.
inline double cleanWorkDuring( const LoadTrace &trace, double startMs, double endMs )
{
    const double nan = std::numeric_limits<double>::quiet_NaN();
    const std::vector<double> &marks = trace.marks;
    if( marks.size() < 2 || trace.cleanMs.size() + 1 != marks.size() ) return nan;
    if( !std::isfinite( startMs ) || !std::isfinite( endMs ) || !( startMs <= endMs ) ) return nan;
    for( size_t i = 0; i < marks.size(); ++i )
        if( !std::isfinite( marks[i] ) || ( i > 0 && !( marks[i - 1] < marks[i] ) ) ) return nan;
    for( double unit : trace.cleanMs )
        if( !std::isfinite( unit ) || !( kMinUnitMs <= unit ) ) return nan;
    if( startMs < marks.front() || endMs > marks.back() ) return nan;
    double work = 0.0;
    for( size_t i = 1; i < marks.size(); ++i )
    {
        if( std::max( startMs, marks[i - 1] ) < std::min( endMs, marks[i] ) ) work += trace.cleanMs[i - 1];
    }
    return work;
}

// How many times slower than with no cache worker running the companion was during the interval. 1 for an empty interval;
// NaN when the companion has no reading for it.
inline double loadDuring( const LoadTrace &trace, double startMs, double endMs )
{
    const double work = cleanWorkDuring( trace, startMs, endMs );
    if( std::isnan( work ) ) return work;
    return startMs < endMs ? ( endMs - startMs ) / work : 1.0;
}

// The most the load may stretch the reference, in clean renders. A stalled worker cannot slow the companion through the
// CPU (a held thread frees it), but a stall that also blocks the companion, on a lock the whole process shares, would
// stretch both and hide itself; the cap bounds that. Six threads run during a wait (two workers of two threads, the
// reader, the companion), so on two CPUs a fair share is a third of one.
const double kMaxLoad = 3.0;

// The reference for one wait: the clean reference times the load during the wait, at least 1 (the companion can show that
// a render is slower than it was, never tighten the rule) and at most kMaxLoad. NaN when the companion has no reading.
inline double loadedReferenceMs( double refMs, double load )
{
    return std::isnan( load ) ? load : refMs * std::min( std::max( load, 1.0 ), kMaxLoad );
}

inline bool goodVisitHolds( double loadedRefMs, double ms )
{
    return ms <= 2.0 * loadedRefMs + kSlackMs;
}

// R4 on one bad frame: the first visit costs at most one clean render (the failed decode), the second visit is no
// decode and no cache wait, and a good frame behind it is a cache hit or one wait on a worker that may be mid-frame: two
// renders of loadedRefMs, the reference timed during that wait.
inline bool entryBoundsHold( double refMs, double badFirstMs, double badSecondMs, double worstGoodMs, double loadedRefMs )
{
    return badFirstMs <= refMs + kSlackMs && badSecondMs <= kSlackMs && goodVisitHolds( loadedRefMs, worstGoodMs );
}
inline bool entryBoundsHold( double refMs, double badFirstMs, double badSecondMs, double worstGoodMs )   // an unloaded host
{
    return entryBoundsHold( refMs, badFirstMs, badSecondMs, worstGoodMs, refMs );
}

// R4 on a damaged span: every call into the span costs at most two clean renders, and a good frame beside it (the one
// before it, the seek past it) at most two renders of loadedRefMs.
inline bool spanBoundsHold( double refMs, double worstDamagedMs, double worstGoodMs, double loadedRefMs )
{
    return worstDamagedMs <= 2.0 * refMs + kSlackMs && goodVisitHolds( loadedRefMs, worstGoodMs );
}
inline bool spanBoundsHold( double refMs, double worstSpanMs, double seekMs )   // an unloaded host
{
    return spanBoundsHold( refMs, worstSpanMs, seekMs, refMs );
}

// One timed good-frame visit: its reading, and when it ran on the clock of the companion's marks.
struct GoodVisit
{
    uint64_t frame = 0;
    double ms = 0.0, startMs = 0.0, endMs = 0.0;
};

// The good visit nearest its own limit. A visit past its limit always outranks one inside it, so every visit holds exactly
// when this one does (the rounded margins alone can order them the other way: adversary A8 on 8374f490). False: a visit has
// no reference.
struct GoodWorst
{
    bool judged = false;             // false: nothing below is a reading
    GoodVisit visit;
    double load = 1.0;               // the companion's load during that visit, as read (loadedReferenceMs bounds it)
    double loadedRefMs = 0.0;
    double mostReferences = 0.0;     // printed only: the longest good wait in references timed during it (limit: 2 + 41.7 ms)
    double mostCleanRenders = 0.0;   // printed only: the longest in clean renders, what the rule before this card read
};
inline bool worstGoodVisit( double refMs, const std::vector<GoodVisit> &visits, const LoadTrace &trace, GoodWorst *out )
{
    GoodWorst w;
    for( const GoodVisit &v : visits )
    {
        const double load = loadDuring( trace, v.startMs, v.endMs );
        const double loaded = loadedReferenceMs( refMs, load );
        if( std::isnan( loaded ) ) return false;
        w.mostReferences = std::max( w.mostReferences, v.ms / loaded );
        w.mostCleanRenders = std::max( w.mostCleanRenders, v.ms / refMs );
        const bool past = !goodVisitHolds( loaded, v.ms ), pastBefore = w.judged && !goodVisitHolds( w.loadedRefMs, w.visit.ms );
        const bool nearer = past != pastBefore ? past : v.ms - 2.0 * loaded > w.visit.ms - 2.0 * w.loadedRefMs;
        if( w.judged && !nearer ) continue;
        w.visit = v;
        w.load = load;
        w.loadedRefMs = loaded;
        w.judged = true;
    }
    *out = w;
    return w.judged;
}

// The companion thread, without what it renders, so the pure rows can drive it. One thread lives as long as the object: it
// runs unit(0..units - 1) kWarmPasses times untimed (its thread-local scratch and first page touches: adversary A3 on
// 8374f490, each trial used to time a new thread's first render), then kCleanPasses times timed, keeps the fastest pass as
// the units' clean times, and parks. start() and stop() bracket a run of timed units. It allocates only before it parks,
// and whatever goes wrong (no thread, a unit that fails or throws, a full trace) is a start() or stop() that returns false,
// which a trial reports as LoadReferenceFailed, never an exception out of it or std::terminate (adversary A6).
class LoadLoop
{
public:
    typedef std::function<std::thread( std::function<void()> )> Launch;
    static constexpr int kWarmPasses = 1, kCleanPasses = 3;
    static std::thread launchThread( std::function<void()> body ) { return std::thread( body ); }

    // unit(i) does unit i and returns false when it failed; nowMs() is the visits' clock. Returns when the thread is parked.
    LoadLoop( size_t units, std::function<bool( size_t )> unit, std::function<double()> nowMs, Launch launch = launchThread,
              size_t capacity = 1u << 17 )
        : m_units( units ), m_unit( unit ), m_nowMs( nowMs )
    {
        try
        {
            m_clean.reserve( units );
            m_pass.reserve( units );
            m_trace.marks.reserve( capacity + 1 );
            m_trace.cleanMs.reserve( capacity );
            m_capacity = capacity;
            if( units == 0 || capacity == 0 ) return;
            m_thread = launch( [this] { run(); } );
        }
        catch( const std::exception & )
        {
            return;   // m_ready stays false
        }
        std::unique_lock<std::mutex> lock( m_mutex );
        m_changed.wait( lock, [this] { return m_state != State::Warming; } );
        m_ready = m_state == State::Parked;
    }
    ~LoadLoop()
    {
        {
            std::lock_guard<std::mutex> lock( m_mutex );
            m_quit = true;
            m_stopping = true;
        }
        m_changed.notify_all();
        if( m_thread.joinable() ) m_thread.join();
    }
    LoadLoop( const LoadLoop & ) = delete;
    LoadLoop &operator=( const LoadLoop & ) = delete;

    // True once the first unit has begun (its mark is before every visit made from now on).
    bool start()
    {
        std::unique_lock<std::mutex> lock( m_mutex );
        if( !m_ready || m_state != State::Parked ) return false;
        m_stopping = false;
        m_state = State::Asked;
        m_changed.notify_all();
        m_changed.wait( lock, [this] { return m_state != State::Asked; } );
        return m_state == State::Running;
    }
    // Ends the run; its last mark is later than this call. False when it was not running or the run failed.
    bool stop( LoadTrace *trace )
    {
        std::unique_lock<std::mutex> lock( m_mutex );
        if( m_state != State::Running && m_state != State::Failed ) return false;
        m_stopping = true;
        m_changed.wait( lock, [this] { return m_state != State::Running; } );
        if( m_state != State::Parked ) return false;
        try
        {
            if( trace != nullptr ) *trace = m_trace;
        }
        catch( const std::exception & )
        {
            return false;
        }
        return true;
    }

private:
    enum class State { Warming, Parked, Asked, Running, Failed };
    void become( State s )
    {
        std::lock_guard<std::mutex> lock( m_mutex );
        m_state = s;
        m_changed.notify_all();
    }
    void run()
    {
        bool ok = false;
        try
        {
            ok = warm();
            while( ok )
            {
                become( State::Parked );
                {
                    std::unique_lock<std::mutex> lock( m_mutex );
                    m_changed.wait( lock, [this] { return m_quit || m_state == State::Asked; } );
                    if( m_quit ) return;
                }
                ok = timedRun();
            }
        }
        catch( ... )
        {
        }
        become( State::Failed );
    }
    bool warm()
    {
        double best = std::numeric_limits<double>::infinity();
        for( int pass = 0; pass < kWarmPasses + kCleanPasses; ++pass )
        {
            m_pass.clear();
            const double start = m_nowMs();
            double from = start;
            for( size_t i = 0; i < m_units; ++i )
            {
                if( !m_unit( i ) ) return false;
                const double to = m_nowMs();
                m_pass.push_back( to - from );
                from = to;
            }
            if( pass < kWarmPasses || !( from - start < best ) ) continue;
            best = from - start;
            m_clean = m_pass;
        }
        return m_clean.size() == m_units;
    }
    bool timedRun()
    {
        m_trace.marks.clear();
        m_trace.cleanMs.clear();
        m_trace.marks.push_back( m_nowMs() );
        become( State::Running );
        for( size_t n = 0;; ++n )
        {
            if( n == m_capacity || !m_unit( n % m_units ) ) return false;
            // Read before the mark: the last mark is then later than stop(), so later than every visit made before it.
            const bool last = m_stopping;
            m_trace.marks.push_back( m_nowMs() );
            m_trace.cleanMs.push_back( m_clean[n % m_units] );
            if( last ) return true;
        }
    }

    size_t m_units;
    std::function<bool( size_t )> m_unit;
    std::function<double()> m_nowMs;
    size_t m_capacity = 0;
    LoadTrace m_trace;                    // the thread's own except while it is parked
    std::vector<double> m_clean, m_pass;
    std::mutex m_mutex;
    std::condition_variable m_changed;
    State m_state = State::Warming;       // under m_mutex
    bool m_quit = false;                  // under m_mutex
    std::atomic<bool> m_stopping{ false };
    bool m_ready = false;
    std::thread m_thread;
};

// A visit made while something is held: hold() arms it, letGo() releases it, holdMs after the visit starts or when the
// visit has returned, whichever is first. The releasing thread exists before hold() runs, and letGo() runs on every way out,
// so a thread the host refuses or a visit that throws never leaves a cache worker held (adversary A5 on 8374f490: the
// clip's teardown then waits for that worker for ever).
template <typename Hold, typename LetGo, typename Visit>
double visitDuringHold( Hold hold, LetGo letGo, Visit visit, double holdMs, LoadLoop::Launch launch = LoadLoop::launchThread )
{
    std::atomic<bool> visiting( false ), done( false );
    std::chrono::steady_clock::time_point from;   // the visit's start, written before `visiting` (adversary A4 on 084cabcf)
    std::thread releaser = launch( [&]
    {
        while( !visiting && !done ) std::this_thread::sleep_for( std::chrono::milliseconds( 1 ) );
        while( !done && std::chrono::duration<double, std::milli>( std::chrono::steady_clock::now() - from ).count() < holdMs )
            std::this_thread::sleep_for( std::chrono::milliseconds( 1 ) );
        letGo();
    } );
    struct ReleaseOnExit
    {
        std::atomic<bool> &done;
        std::thread &t;
        ~ReleaseOnExit()
        {
            done = true;
            t.join();
        }
    } releaseOnExit{ done, releaser };
    hold();
    from = std::chrono::steady_clock::now();
    visiting = true;
    return visit();
}

// The clean reference a trial is held to: the lowest clean render of this trial and every earlier one. A retry can only
// tighten the bound; a slow (contended) clean render on a retry never loosens it (adversary A1 on 5c647142).
struct Reference
{
    double ms = 0.0;
    bool seen = false;
    double admit( double cleanMs )
    {
        if( !seen || cleanMs < ms ) ms = cleanMs;
        seen = true;
        return ms;
    }
    // WHICH of the trial's timed bad-frame visits took the known-bad shortcut (no decode, no cache wait), read from each
    // visit itself: bit i is set when damaged position i did (the entry row's key is its first visit, 0 or 1; the span
    // row's is one bit per damaged frame, spanFirst at bit 0). A later trial is comparable only with the first measured
    // trial's key (adversary pass-2 A4 on b21ab6aa, pass-3 A3 on 93fb8829). Pass-5 A2 on 6f72c6e5: the key is the set of
    // positions, never their count, so a retry in which frames 4 and 5 swapped paths is not counted. No probe before the
    // visit is used: BAD can be published between a probe and the timer (pass-3 A2 on 93fb8829, pass-4 A2 on ed43b75e),
    // but which path the timed visit took is what it timed.
    bool keySeen = false;
    uint64_t badShortcutKey = 0;
    bool comparable( uint64_t shortcutPositions )
    {
        if( !keySeen ) badShortcutKey = shortcutPositions;
        keySeen = true;
        return badShortcutKey == shortcutPositions;
    }
};

inline bool finite( double ms )
{
    return std::isfinite( ms );
}

// A clean render the reference may admit: the render reported success and its time is finite (pass-3 A5, A7). Success
// is the reader's own flag (LiveR4Ops::cleanRender), never inferred from the elapsed time (pass-4 A1 on ed43b75e).
inline bool admissibleClean( bool ok, double ms )
{
    return ok && finite( ms );
}

// What the previous visit's read-back (the state loads and the picture probe's classification) cost, carried to the next
// visit. Sol pass-8 A4 on f39771c6 (r5): a read-back that ran after the clock stopped ran untimed between two calls, while
// a worker's hold kept running, so a visit that waited out the hold read shorter than the call itself took, by the
// probe's cost (a base of 241.7000100 ms read 241.6999894 against 241.7; pass-7 A1: a scan of the output between visits
// let a damaged visit the base timed at 755.10 ms read 754.10). The carry puts the probe's own time on the clock of the
// visit that follows it. It is the time of the read-back alone, measured by now(): a pause of the caller's between two
// calls is not the probe's and is not charged (pass-8 A2 on 6677efd9: charging the wall time between calls made a 240 ms
// pause between two healthy visits refuse a damaged span).
struct VisitChain
{
    double carryMs = 0.0;
};

// One timed visit, the order LiveR4Ops::visit uses: plant() plants the sentinel, call() is the reader, read() reads the
// reader's state back and classifies the output; now() is a clock in ms (steady_clock live, a fake one in the sweep).
// A visit has TWO readings (r6, sol r5 A2/A3 on ec4b721d), and each is used only on the side it bounds:
//   the returned time  plant + call + the previous read-back: never below the reader's call. A trial is Held only on this.
//   *callMs            the reader's call alone, two stamps around it, none of the probe's work inside (a scheduler pause
//                      between the call's return and the second stamp is still in it, as in any wall-clock timing of a
//                      call). It is the clean reference
//                      (probe time in the reference widened the bound: a 754.921 ms call passed a 754.900 ms cap).
// A row is refused at once as a stall on the call plus at most kProbeAllowanceMs of the excess (stallReadingMs): a
// scheduler pause inside plant or read-back used to fail a healthy 3 ms visit at once. A visit whose returned time is
// past its bound while that stall reading is inside it is OutOfBounds: not a pass, measured again in a fresh open.
// Adversary pass-5 A1 on 6f72c6e5: the clock starts BEFORE plant(), so whatever plant() costs is on the clock; with the
// clock after plant() a wait there was absorbed untimed and a worker could mark the frame BAD during it, leaving only
// the 3 ms known-bad shortcut on the clock. Pass-6 A1/A2 on 601fdca9: LiveR4Ops' plant() and read() take no lock (plain
// stores and loads on the foreground thread), so they neither add a wait the reader would not make nor absorb one
// between visits. With a chain the reading is (plant + call) plus the previous visit's read-back, so it is never below
// the reader's own call and no work of the probe runs untimed between two calls. read() runs after the clock stops; its
// time is carried to the next chained visit.
// *at, when asked for, is when the visit ran on now()'s clock (plant and call, without the carry).
struct VisitSpan
{
    double startMs = 0.0, endMs = 0.0;
};
template <typename Now, typename Plant, typename Call, typename Read>
double timedVisit( Now now, VisitChain *chain, Plant plant, Call call, Read read, double *callMs = nullptr,
                   VisitSpan *at = nullptr )
{
    const double start = now();
    plant();
    const double callStart = callMs != nullptr ? now() : 0.0;
    call();
    const double end = now();
    if( callMs != nullptr ) *callMs = end - callStart;
    if( at != nullptr )
    {
        at->startMs = start;
        at->endMs = end;
    }
    double carried = 0.0;
    if( chain != nullptr )
    {
        carried = chain->carryMs;
        chain->carryMs = 0.0;
    }
    // Only the read-back's own time is carried: a pause of the caller's between the end of the call and the start of the
    // read-back is the scheduler's, not the probe's (pass-10 A2 on 80d82fd1).
    const double readStart = chain != nullptr ? now() : 0.0;
    read();
    if( chain != nullptr ) chain->carryMs = now() - readStart;
    return ( end - start ) + carried;
}

template <typename Now, typename Plant, typename Call, typename Read>
double timedVisit( Now now, Plant plant, Call call, Read read )
{
    return timedVisit( now, static_cast<VisitChain *>( nullptr ), plant, call, read );
}

// Whether a visit returned a picture, the probe LiveR4Ops::visit uses: plant() runs inside the timer before the reader's
// call, classify() right after the call, and what it costs is carried to the next chained visit (r4policy::VisitChain).
// Adversary pass-7 A1 on ff5d5d47: a scan of the whole output on every visit is work the bound never sees when it runs
// untimed between two visits, so plant() writes kWords canary words spread evenly over the output, whatever its size:
// canary(i) at position(i), never 0. Every path of the reader for a frame inside the clip overwrites the whole output
// (getMlvRawFrameDebayeredChecked in src/mlv/video_mlv.c: the known-bad shortcut and each failed decode or allocation
// memset it to 0, each picture is a memcpy of a full frame). After the call:
//   some sampled word reads neither 0 nor its canary   -> a picture;
//   some read 0 and every other reads its canary       -> a picture: the call wrote the output (every path writes all of
//                                                         it), and the word that matches its canary is non-zero picture
//                                                         data (sol r5: 65 words, word 0 = 0xA500, the other samples 0);
//   every sampled word reads 0                         -> a zero-fill, or a picture whose sampled words happen to be 0:
//                                                         the whole output is then scanned, once, and a single non-zero
//                                                         word makes it a picture (Sol pass-8 A3 on f39771c6: a decoded
//                                                         frame with word 1 = 7 and every sampled word 0 read as zeroed,
//                                                         and the surviving sentinel then mislabelled the cache copy as
//                                                         a known-bad shortcut); no non-zero word at all is zeroed;
//   anything else (the canaries survived: no write)    -> neither.
// The one residual is an all-zero picture, which no read of the output can tell from the shortcut's zero-fill (pass-7
// advisory A4): it reads as zeroed, which refuses a row that expected a good frame and never passes one.
// The full scan runs only on a zero-fill (every sampled word 0), costs about 1 ms per 6.2M-word frame, and sits between
// two calls, where r4policy::VisitChain carries its time to the next visit: no work of the probe runs untimed.
struct PictureProbe
{
    static constexpr size_t kWords = 64;
    size_t wordsPlanted = 0;   // words plant() wrote (inside the timer)
    size_t wordsRead = 0;      // words classify() read (charged to the next chained visit)
    bool picture = false;      // the call wrote a picture
    bool zeroed = false;       // the call zeroed the output (every no-picture path of the reader)
    static size_t words( size_t n ) { return n < kWords ? n : kWords; }
    // Canary i's position: evenly spread over [0, n), first and last word included; distinct and increasing for n > kWords.
    static size_t position( size_t i, size_t n )
    {
        return n <= kWords ? i : (size_t)( (unsigned long long)i * (unsigned long long)( n - 1 ) / ( kWords - 1 ) );
    }
    static uint16_t canary( size_t i ) { return (uint16_t)( 0xA500u + i ); }   // never 0, one value per position
    void plant( uint16_t *buf, size_t n )
    {
        wordsPlanted = words( n );
        for( size_t i = 0; i < wordsPlanted; ++i ) buf[position( i, n )] = canary( i );
    }
    void classify( const uint16_t *buf, size_t n )
    {
        wordsRead = words( n );
        picture = false;
        zeroed = false;
        size_t zeros = 0;
        for( size_t i = 0; i < wordsRead; ++i )
        {
            const uint16_t v = buf[position( i, n )];
            if( v == 0 )
                ++zeros;
            else if( v != canary( i ) )
                picture = true;
        }
        if( zeros > 0 && zeros < wordsRead ) picture = true;   // some samples changed to 0: the output was written
        if( picture || wordsRead == 0 || zeros != wordsRead ) return;
        // Every sampled word is 0: a zero-fill, or a picture that is 0 at its samples. One pass over the output settles it.
        for( size_t i = 0; i < n; ++i )
        {
            ++wordsRead;
            if( buf[i] != 0 )
            {
                picture = true;
                return;
            }
        }
        zeroed = true;
    }
};

// Whether a visit went through while another thread held a lock for the whole visit (the reader's known-bad shortcut takes
// no cache lock, so a visit to a known-bad frame must return while a worker's hold is still in force). lock() and unlock()
// are the holder thread's; visit() runs on the caller. The hold ends when the visit has returned, or capMs after the visit
// started, whichever is first, so it never depends on how long the visit took: a visit descheduled for 40 ms past any fixed
// hold time still returns inside the hold (Sol pass-8 A1 on f39771c6: a fixed 400 ms hold let a healthy visit started
// 380 ms in and preempted for 40 ms read as a release), while a visit that waits for the lock, charged or hidden, returns
// only at the cap and reads as released. The cap runs from the visit's start, so a caller descheduled before the visit
// cannot spend it (pass-9 A3 on 6677efd9); what is left is a visit that returns within microseconds of the cap, which
// no caller-side sample can order. The holder is joined on every exit, a throwing visit included (pass-9 A10). True: the
// visit returned while the hold was in force.
template <typename Lock, typename Unlock, typename Visit>
bool visitWhileHeld( Lock lock, Unlock unlock, Visit visit, int capMs )
{
    std::atomic<bool> held( false ), visitStarted( false ), visitDone( false ), released( false );
    std::chrono::steady_clock::time_point begin;   // the visit's start, written before visitStarted (A4 on 084cabcf)
    std::exception_ptr holderError;   // a lock() or unlock() that throws on the holder thread (pass-10 A9 on 80d82fd1)
    std::thread holder( [&]
    {
        try
        {
            lock();
            held = true;
            while( !visitStarted ) std::this_thread::sleep_for( std::chrono::milliseconds( 1 ) );
            while( !visitDone &&
                   std::chrono::duration<double, std::milli>( std::chrono::steady_clock::now() - begin ).count() < capMs )
                std::this_thread::sleep_for( std::chrono::milliseconds( 1 ) );
            released = true;
            unlock();
        }
        catch( ... )
        {
            holderError = std::current_exception();
            released = true;
            held = true;
        }
    } );
    struct JoinOnExit
    {
        std::atomic<bool> &started;
        std::atomic<bool> &done;
        std::thread &t;
        ~JoinOnExit()
        {
            started = true;
            done = true;
            if( t.joinable() ) t.join();
        }
    } joinOnExit{ visitStarted, visitDone, holder };
    while( !held ) std::this_thread::yield();
    // Sol r5: a lock() that threw left nothing held, so the visit never runs (its own exception would hide the holder's).
    // holderError is written before held is set, and the holder writes it again only after visitStarted.
    if( holderError )
    {
        holder.join();
        std::rethrow_exception( holderError );
    }
    begin = std::chrono::steady_clock::now();
    visitStarted = true;
    visit();
    const bool insideHold = !released;   // sampled at the earliest point after the visit
    visitDone = true;
    holder.join();
    if( holderError ) std::rethrow_exception( holderError );
    return insideHold;
}

// Polls idle() every sleep() until it holds; false once nowMs() has passed timeoutMs. The clock is read BEFORE each poll
// and a poll starts only inside the deadline: an idle first observed after the deadline is a timeout, never a completion
// (Sol pass-8 hardening on f39771c6: the old loop returned true on the next condition read before it looked at the clock),
// no blocking read starts after the deadline (pass-9 A5 on 6677efd9: a poll that takes a lock a worker holds can run a
// second past it), and an idle observed by a poll that started inside the deadline completes the wait however long the
// caller was descheduled between reading the clock and the poll returning (pass-9 A4).
template <typename Idle, typename Now, typename Sleep>
bool waitUntilIdle( Idle idle, Now nowMs, Sleep sleep, double timeoutMs )
{
    const double start = nowMs();
    for( ;; )
    {
        if( nowMs() - start > timeoutMs ) return false;
        if( idle() ) return true;
        if( nowMs() - start >= timeoutMs ) return false;   // sol r5: a busy poll that reached the deadline starts no sleep
        sleep();
    }
}

// Held / OutOfBounds are counted trial verdicts; NotComparable / CleanRenderFailed are not counted (a later trial may
// hold, and a failed clean render never enters the reference). OutOfBounds is a GOOD frame past its bound or the SECOND
// visit to a known-bad frame past its 41.7 ms (contention can do either once, pass-8 A1), or a bad-frame visit whose
// reading is past its bound while the reader's own call is inside it (r6: the excess is the probe's or the scheduler's).
// A FIRST visit to a bad frame or a damaged-span visit whose CALL is past its bound is BadFrameStalled. The rest are
// refusals that fail the row at once.
enum class Outcome
{
    Held,
    OutOfBounds,
    NotComparable,         // the set of timed bad-frame visits that took the shortcut differs from the first measured trial's
    NoCache,               // the cache never held a frame, or no TIMED good frame was served by a cache worker
    BadFrameNotKnownBad,   // the second visit to the bad frame would not measure the known-bad path
    SpanNotKnownBad,       // a frame of the damaged span is not known bad after the trial
    BadFrameStalled,       // a visit to a bad frame went past its bound: a stall, never retried
    CleanRenderFailed,     // the clean render failed (not counted; never enters the reference)
    LoadReferenceFailed,   // the companion did not start, failed a render or did not cover a good visit (not counted)
    TimingNotFinite,       // a recorded visit time is NaN or infinite
    GoodFrameNoPicture,    // a visit the row expects good returned no picture: a damaged frame, never retried (pass-7 A2)
    InvalidFrames,         // the frames asked for are outside the clip, or the row has no good frame to time
    SecondVisitNotShortcut // the second visit to the known-bad frame did not take the known-bad shortcut
};

// The live rows' predicate: whether the row may run another trial after this verdict. A verdict that is not counted
// does not stop the row (adversary pass-3 A1 on 93fb8829: the old in-lambda assert failed the row on NotComparable).
inline bool trialMayContinue( Outcome o )
{
    return o == Outcome::Held || o == Outcome::OutOfBounds || o == Outcome::NotComparable ||
           o == Outcome::CleanRenderFailed || o == Outcome::LoadReferenceFailed;
}

// Runs trial(0), trial(1), ... (each returns an Outcome) until one is Held (its index), one is a refusal (-2), or
// maxTrials have run (-1).
template <typename Trial>
int runRow( int maxTrials, Trial trial )
{
    for( int t = 0; t < maxTrials; ++t )
    {
        const Outcome o = trial( t );
        if( o == Outcome::Held ) return t;
        if( !trialMayContinue( o ) ) return -2;
    }
    return -1;
}

inline const char *outcomeName( Outcome o )
{
    switch( o )
    {
    case Outcome::Held: return "within bounds";
    case Outcome::OutOfBounds: return "OUT OF BOUNDS";
    case Outcome::NotComparable:
        return "NOT COUNTED: the bad-frame visits that took the known-bad shortcut differ from the first measured trial";
    case Outcome::NoCache: return "REFUSED: cache path not exercised";
    case Outcome::BadFrameNotKnownBad: return "REFUSED: bad frame not known bad after the first visit";
    case Outcome::SpanNotKnownBad: return "REFUSED: a span frame is not known bad";
    case Outcome::BadFrameStalled: return "REFUSED: a bad-frame visit went past its bound (stall)";
    case Outcome::CleanRenderFailed: return "NOT COUNTED: the clean render failed";
    case Outcome::LoadReferenceFailed: return "NOT COUNTED: no reference under load for a good frame";
    case Outcome::TimingNotFinite: return "REFUSED: a visit time is not finite";
    case Outcome::GoodFrameNoPicture: return "REFUSED: a frame expected good returned no picture (damaged)";
    case Outcome::InvalidFrames: return "REFUSED: frames outside the clip";
    case Outcome::SecondVisitNotShortcut:
        return "REFUSED: the second visit to the bad frame did not take the known-bad shortcut";
    }
    return "?";
}

struct EntrySample
{
    double cleanMs = 0.0, refMs = 0.0, badFirstMs = 0.0, badSecondMs = 0.0;
    double worstGoodMs = 0.0;   // before the verdict: the longest good visit; the judged one is in good
    GoodWorst good;
    uint64_t cachedGood = 0;   // timed good visits (k + 1 ..) that a cache worker served
    bool badFirstShortcut = false;   // the timed first visit to the bad frame took the known-bad shortcut
    bool badFirstRan = false, badSecondRan = false, goodRan = false;   // false: the time above is not a measurement
};

struct SpanSample
{
    double cleanMs = 0.0, refMs = 0.0, worstSpanMs = 0.0, worstDamagedMs = 0.0, seekMs = 0.0;
    GoodWorst good;            // of the frame before the span and the seek target
    uint64_t cachedGood = 0;   // timed good visits (spanFirst - 1 and the seek target) that a cache worker served
    int shortcutVisits = 0;    // timed damaged visits that took the known-bad shortcut
    uint64_t shortcutMask = 0; // which ones: bit (frame - spanFirst), the trial's comparability key (pass-5 A2)
    bool seekRan = false;      // the seek was timed (seekMs is a measurement, not the default)
    bool spanRan = false, damagedRan = false;   // false: worstSpanMs / worstDamagedMs is not a measurement
};

// A visit time as the live rows print it: a visit that never ran is "not run", never a 0.0 ms that met its bound.
inline std::string visitText( bool ran, double ms )
{
    if( !ran ) return "not run";
    char text[48];
    std::snprintf( text, sizeof text, "%.1f ms", ms );
    return text;
}

// Ops (the live reader or a fake): bool cleanRender(double *ms) (false: the render failed; *ms is the reader's call
// alone, r4policy::timedVisit's callMs); bool startCache() (true when the cache holds frames); double visit(uint64_t
// frame); double lastVisitCallMs() (that visit's call alone); bool lastVisitServedByCache() (the visit just made was
// served by a cache worker, read from that visit itself, never from residency afterwards: pass-3 A4); bool
// lastVisitTookShortcut() (the visit just made returned on the known-bad check, before any decode or cache wait); bool
// lastVisitHadPicture() (the visit just made returned a picture; a frame the row expects good that returns none is
// damaged and refuses the row at once: pass-7 A2 on ff5d5d47); bool knownBad(uint64_t frame); uint64_t frames();
// VisitSpan lastVisitSpan() (when the visit just made ran); bool startLoad() (the companion's first unit has begun);
// bool stopLoad(LoadTrace *trace) (its record, on lastVisitSpan()'s clock, the last mark after every visit already made;
// false: one of its units failed). In the entry row the companion runs only beside the good visits, so the two
// bad-frame visits are timed as before. A refusal returns with the companion running: Ops stops it when destroyed. The
// caller prints the sample and then disables the cache.
template <typename Ops>
Outcome runEntryTrial( Ops &ops, uint64_t k, Reference *ref, EntrySample *out )
{
    EntrySample s;
    *out = s;
    // A8: k is in the clip and at least one good frame follows it.
    const uint64_t frames = ops.frames();
    if( k >= frames || frames - k < 2 ) return Outcome::InvalidFrames;
    const bool cleanOk = ops.cleanRender( &s.cleanMs );
    *out = s;
    if( !admissibleClean( cleanOk, s.cleanMs ) ) return Outcome::CleanRenderFailed;   // A5: never admitted
    s.refMs = ref->admit( s.cleanMs );
    *out = s;
    if( !ops.startCache() ) return Outcome::NoCache;   // A2: the cache holds no frame
    s.badFirstMs = ops.visit( k );
    s.badFirstRan = true;
    const double badFirstCallMs = ops.lastVisitCallMs();
    s.badFirstShortcut = ops.lastVisitTookShortcut();
    // Pass-4 A2: the key is the path the timed visit took, recorded by the first trial that gets here.
    const bool comparable = ref->comparable( s.badFirstShortcut ? 1 : 0 );
    *out = s;
    if( !finite( s.badFirstMs ) || !finite( badFirstCallMs ) ) return Outcome::TimingNotFinite;
    // Pass-3 A2: a first visit past one clean render is the stall R4 exists to catch. It is refused, never retried: a
    // retry could find the frame marked before its timer started and take the known-bad shortcut.
    // r6 (sol r5 A3): refused at once on the stall reading; a returned time past the bound with its stall reading inside it
    // falls through to entryBoundsHold below, as OutOfBounds.
    if( !( stallReadingMs( s.badFirstMs, badFirstCallMs ) <= s.refMs + kSlackMs ) ) return Outcome::BadFrameStalled;
    // A3: the second visit measures the known-bad path (no decode, no cache wait) only if the first visit marked it.
    if( !ops.knownBad( k ) ) return Outcome::BadFrameNotKnownBad;
    s.badSecondMs = ops.visit( k );
    s.badSecondRan = true;
    *out = s;
    if( !finite( s.badSecondMs ) || !finite( ops.lastVisitCallMs() ) ) return Outcome::TimingNotFinite;
    // Adversary r6 pass 2 A2: the retry below excuses a slow visit of the known-bad path, so the visit must have taken it.
    if( !ops.lastVisitTookShortcut() ) return Outcome::SecondVisitNotShortcut;
    // Pass-8 A1 on f39771c6: the known-bad visit costs about 3 ms against a 41.7 ms budget, so one 40 ms scheduler pause
    // reads as a stall. It is a counted verdict (OutOfBounds, from the bounds check below), retried in a fresh open: a wait
    // in the known-bad path is a code path and recurs in every trial, so a stall still fails the row (after kR4Trials
    // trials); a pause does not. The trial still runs its good-frame visits, so every refusal (no picture, not finite, no
    // cache-served good visit) applies before this verdict can be retried (pass-9 A1 on 6677efd9).
    const bool loadStarted = ops.startLoad();
    std::vector<GoodVisit> good;
    for( uint64_t i = k + 1; i < frames; ++i )
    {
        const double ms = ops.visit( i );
        const VisitSpan at = ops.lastVisitSpan();
        good.push_back( { i, ms, at.startMs, at.endMs } );
        const bool picture = ops.lastVisitHadPicture();
        if( ops.lastVisitServedByCache() ) ++s.cachedGood;
        if( !finite( ms ) || !finite( ops.lastVisitCallMs() ) )   // A7: a NaN never drops out of the maximum
        {
            *out = s;
            return Outcome::TimingNotFinite;
        }
        if( ms > s.worstGoodMs ) s.worstGoodMs = ms;
        s.goodRan = true;   // the visit ran, whatever it returned
        // Pass-7 A2: classified by what the visit returned, not by its position: a damaged frame here is never a
        // retryable good-frame overrun.
        if( !picture )
        {
            *out = s;
            return Outcome::GoodFrameNoPicture;
        }
    }
    *out = s;
    // A2 (pass 1) / A1 (pass 2) / A4 (pass 3): at least one TIMED good visit was served by a cache worker; a frame the
    // trial never timed, or one a worker published after the foreground rendered it itself, does not count.
    if( s.cachedGood == 0 ) return Outcome::NoCache;
    // Pass-4 A4: a trial on another path than the first is not counted, in or out of bounds.
    if( !comparable ) return Outcome::NotComparable;
    LoadTrace trace;
    GoodWorst worst;
    if( !loadStarted || !ops.stopLoad( &trace ) || !worstGoodVisit( s.refMs, good, trace, &worst ) )
        return Outcome::LoadReferenceFailed;
    s.good = worst;
    *out = s;
    return entryBoundsHold( s.refMs, s.badFirstMs, s.badSecondMs, worst.visit.ms, worst.loadedRefMs )
               ? Outcome::Held
               : Outcome::OutOfBounds;
}

// The span row: C1 on spanFirst..spanLast, a visit to every frame from spanFirst - 1 to spanLast, then a seek past it.
template <typename Ops>
Outcome runSpanTrial( Ops &ops, uint64_t spanFirst, uint64_t spanLast, uint64_t seekTo, Reference *ref,
                      SpanSample *out )
{
    SpanSample s;
    *out = s;
    // A8: a good frame before the span, the span inside the clip, and the seek target after the span.
    const uint64_t frames = ops.frames();
    // Pass-5 A2: at most 64 damaged positions, one bit of the key each.
    if( spanFirst == 0 || spanFirst > spanLast || spanLast >= frames || seekTo <= spanLast || seekTo >= frames ||
        spanLast - spanFirst >= 64 )
        return Outcome::InvalidFrames;
    const bool cleanOk = ops.cleanRender( &s.cleanMs );
    *out = s;
    if( !admissibleClean( cleanOk, s.cleanMs ) ) return Outcome::CleanRenderFailed;   // A5 sibling
    s.refMs = ref->admit( s.cleanMs );
    *out = s;
    if( !ops.startCache() ) return Outcome::NoCache;   // A2 sibling
    const bool loadStarted = ops.startLoad();   // the first visit is already a good one
    std::vector<GoodVisit> good;
    for( uint64_t i = spanFirst - 1; i <= spanLast; ++i )
    {
        const double ms = ops.visit( i );
        const VisitSpan at = ops.lastVisitSpan();
        const double callMs = ops.lastVisitCallMs();
        const bool served = ops.lastVisitServedByCache();
        const bool shortcut = ops.lastVisitTookShortcut();
        const bool picture = ops.lastVisitHadPicture();
        if( !finite( ms ) || !finite( callMs ) )
        {
            *out = s;
            return Outcome::TimingNotFinite;
        }
        if( ms > s.worstSpanMs ) s.worstSpanMs = ms;
        s.spanRan = true;
        if( i == spanFirst - 1 )
        {
            if( !picture )   // pass-7 A2 sibling: a damaged predecessor
            {
                *out = s;
                return Outcome::GoodFrameNoPicture;
            }
            if( served ) ++s.cachedGood;
            good.push_back( { i, ms, at.startMs, at.endMs } );
            continue;
        }
        if( shortcut )
        {
            ++s.shortcutVisits;
            s.shortcutMask |= 1ull << ( i - spanFirst );
        }
        if( ms > s.worstDamagedMs ) s.worstDamagedMs = ms;
        s.damagedRan = true;
        // Pass-3 A3 / pass-4 A3: a damaged-frame visit past two clean renders is a stall, refused at once (no later
        // visit, no seek), never retried. r6: on the stall reading (sol r5 A3); a returned time past the bound with its
        // stall reading inside it stays in worstSpanMs and ends the trial as OutOfBounds.
        if( !( stallReadingMs( ms, callMs ) <= 2.0 * s.refMs + kSlackMs ) )
        {
            *out = s;
            return Outcome::BadFrameStalled;
        }
    }
    // Pass-3 A3 / pass-4 A2 / pass-5 A2: the entry row's rule, keyed by which damaged visits took the shortcut.
    const bool comparable = ref->comparable( s.shortcutMask );
    s.seekMs = ops.visit( seekTo );
    s.seekRan = true;
    const VisitSpan seekAt = ops.lastVisitSpan();
    good.push_back( { seekTo, s.seekMs, seekAt.startMs, seekAt.endMs } );
    const bool seekPicture = ops.lastVisitHadPicture();
    if( ops.lastVisitServedByCache() ) ++s.cachedGood;
    *out = s;
    if( !finite( s.seekMs ) || !finite( ops.lastVisitCallMs() ) ) return Outcome::TimingNotFinite;
    if( !seekPicture ) return Outcome::GoodFrameNoPicture;   // pass-7 A2 sibling: a damaged seek target
    for( uint64_t i = spanFirst; i <= spanLast; ++i )
        if( !ops.knownBad( i ) ) return Outcome::SpanNotKnownBad;
    if( s.cachedGood == 0 ) return Outcome::NoCache;   // A2 sibling: no good visit was served by a cache worker
    if( !comparable ) return Outcome::NotComparable;   // pass-4 A4
    LoadTrace trace;
    GoodWorst worst;
    if( !loadStarted || !ops.stopLoad( &trace ) || !worstGoodVisit( s.refMs, good, trace, &worst ) )
        return Outcome::LoadReferenceFailed;
    s.good = worst;
    *out = s;
    return spanBoundsHold( s.refMs, s.worstDamagedMs, worst.visit.ms, worst.loadedRefMs ) ? Outcome::Held
                                                                                          : Outcome::OutOfBounds;
}

// R4 on the draw path (R4_G7): every draw of the redraw walk, the damaged frames included, costs at most two clean draws
// plus 41.7 ms. r6 (sol r5): the row used to print these times and judge only the counts, so a 2000 ms stall in a
// damaged draw passed. A draw past the bound is OutOfBounds: each trial is a fresh open and a fresh first visit, so a
// stall in the code recurs in all of them and fails the row, and one scheduler pause does not.
struct DrawSample
{
    double cleanMs = 0.0, refMs = 0.0, worstDrawMs = 0.0, totalMs = 0.0;
    int draws = 0;
};

// Ops: bool cleanDraw(double *ms) (one intact frame's full render; false: it failed); void startWalk(double *ms) (forget
// every bad mark, then resolve the requested frame, timing the resolve); bool draw(double *ms) (one step, timed whole:
// render the current frame and apply the redraw rule; true when it asks for another, which is then current); void
// checkWalk(int draws) (the walk's counts and its final picture; called only after a walk that ran); double now() (a clock
// in ms: totalMs, the time to the first intact frame, is one continuous interval over the walk, gaps between steps
// included).
template <typename Ops>
Outcome runDrawTrial( Ops &ops, Reference *ref, DrawSample *out )
{
    DrawSample s;
    *out = s;
    const bool cleanOk = ops.cleanDraw( &s.cleanMs );
    *out = s;
    if( !admissibleClean( cleanOk, s.cleanMs ) ) return Outcome::CleanRenderFailed;
    s.refMs = ref->admit( s.cleanMs );
    double resolveMs = 0.0;
    const double walkStart = ops.now();
    ops.startWalk( &resolveMs );   // part of the first step
    bool more = true;
    while( more )
    {
        double ms = 0.0;
        more = ops.draw( &ms );
        ms += resolveMs;
        resolveMs = 0.0;
        ++s.draws;
        if( !finite( ms ) )
        {
            *out = s;
            return Outcome::TimingNotFinite;
        }
        if( ms > s.worstDrawMs ) s.worstDrawMs = ms;
        *out = s;
    }
    s.totalMs = ops.now() - walkStart;
    *out = s;
    ops.checkWalk( s.draws );
    return s.worstDrawMs <= 2.0 * s.refMs + kSlackMs ? Outcome::Held : Outcome::OutOfBounds;
}

// A recorded or adversarial trial for the pure rows: fixed timings, and a known-bad registry the test controls.
struct FakeOps
{
    double clean = 0.0;
    std::vector<double> visits;   // returned in call order; the last value repeats
    std::vector<double> calls;    // the reader's call alone, per visit, parallel to visits; empty: the same as visits
    double lastCall = 0.0;
    size_t next = 0;
    bool cacheHolds = true;
    bool cacheEverything = true;        // false: only the frames in cachedOnly were published by a cache worker
    std::vector<uint64_t> cachedOnly;
    uint64_t frameCount = 16;
    std::vector<int> visitsToBad;   // per frame: visits seen so far
    int badAfterVisits = 1;         // a damaged frame is known bad after this many visits (A3: 2 = visit 1 left UNKNOWN)
    bool badBeforeVisits = false;   // the open's prefetch already marked every damaged frame (pass-2 A4)
    std::vector<uint64_t> damaged;
    bool cleanOk = true;            // false: the clean render failed (a scratch allocation, say) and took `clean` ms
    // Which timed visits a cache worker served: by default the frames isCached() names; with servedFollowsCache false,
    // only the frames in servedOnly (a worker may publish a frame AFTER the foreground rendered it itself).
    bool servedFollowsCache = true;
    std::vector<uint64_t> servedOnly;
    bool lastServed = false;
    uint64_t outOfRangeVisits = 0;  // visits to a frame past frameCount (never written into visitsToBad)
    // Damaged frames a worker marks BAD after any probe but before the foreground's timed visit checks the registry
    // (pass-4 A2 on ed43b75e): knownBad() reads false until that visit, and the visit takes the known-bad shortcut.
    std::vector<uint64_t> markedBeforeTimer;
    bool lastShortcut = false;
    bool isDamaged( uint64_t frame ) const
    {
        for( uint64_t d : damaged )
            if( d == frame ) return true;
        return false;
    }
    bool markedLate( uint64_t frame ) const
    {
        for( uint64_t m : markedBeforeTimer )
            if( m == frame ) return true;
        return false;
    }
    bool shortcutBroken = false;   // a reader that takes another path on a known-bad frame
    bool lastVisitTookShortcut() { return lastShortcut && !shortcutBroken; }
    bool lastPicture = true;   // a damaged frame never returns a picture (pass-7 A2)
    // The companion: units of one clean render each, every one taking load times as long, back to back from startLoad(), on
    // the fake clock the visits advance.
    double load = 0.5;           // under 1: an unloaded host, where the clean reference is the one that counts
    bool loadStarts = true, loadOk = true;
    LoadTrace traceOverride;     // the companion's record as given
    double clock = 0.0, loadStart = 0.0;
    VisitSpan lastSpan;
    VisitSpan lastVisitSpan() { return lastSpan; }
    bool startLoad()
    {
        loadStart = clock;
        return loadStarts;
    }
    bool stopLoad( LoadTrace *trace )
    {
        *trace = traceOverride;
        if( !trace->marks.empty() ) return loadOk;
        const double unit = std::max( clean, 1.0 );
        trace->marks.push_back( loadStart );
        while( trace->marks.back() <= clock )
        {
            const double next = trace->marks.back() + load * unit;
            if( !( trace->marks.back() < next ) || trace->cleanMs.size() == kFakeUnits ) return false;   // A9 on 8374f490
            trace->marks.push_back( next );
            trace->cleanMs.push_back( unit );
        }
        return loadOk;
    }
    static constexpr size_t kFakeUnits = 1u << 20;
    bool lastVisitHadPicture() { return lastPicture; }
    bool cleanRender( double *ms )
    {
        *ms = clean;
        return cleanOk;
    }
    bool startCache() { return cacheHolds; }
    double visit( uint64_t frame )
    {
        if( visitsToBad.size() < frameCount ) visitsToBad.assign( frameCount, 0 );
        lastShortcut = isDamaged( frame ) && ( knownBad( frame ) || markedLate( frame ) );
        lastPicture = !isDamaged( frame );
        if( frame < frameCount )
            ++visitsToBad[frame];
        else
            ++outOfRangeVisits;
        lastServed = false;
        if( servedFollowsCache ) lastServed = isCached( frame );
        else
            for( uint64_t f : servedOnly ) lastServed = lastServed || f == frame;
        const double ms = visits.empty() ? 0.0 : visits[next < visits.size() ? next : visits.size() - 1];
        lastCall = calls.empty() ? ms : calls[next < calls.size() ? next : calls.size() - 1];
        ++next;
        lastSpan.startMs = clock;
        if( std::isfinite( ms ) ) clock = std::max( clock, clock + ms );
        lastSpan.endMs = clock;
        return ms;
    }
    double lastVisitCallMs() { return lastCall; }
    bool lastVisitServedByCache() { return lastServed; }
    bool knownBad( uint64_t frame )
    {
        bool isDamaged = false;
        for( uint64_t d : damaged ) isDamaged = isDamaged || d == frame;
        if( !isDamaged ) return false;
        const int seen = visitsToBad.size() > frame ? visitsToBad[frame] : 0;
        // Pass-5 A4: a worker's late mark persists once the visit that saw it has run.
        return badBeforeVisits || seen >= badAfterVisits || ( markedLate( frame ) && seen >= 1 );
    }
    uint64_t frames() { return frameCount; }
    bool isCached( uint64_t frame )
    {
        if( cacheEverything ) return true;
        for( uint64_t c : cachedOnly )
            if( c == frame ) return true;
        return false;
    }
};

} // namespace r4policy

#endif
