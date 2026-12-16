#ifndef MLV_APP_DYNAMIC_GPU_CONFIG_PREWARM_SLICER_H
#define MLV_APP_DYNAMIC_GPU_CONFIG_PREWARM_SLICER_H

// CPU-S1-FS-PLAY-FREEZE-940MS-1: resumable, time-budgeted walk for the Dynamic Look Assist GPU-config prewarm.
//
// The prewarm walks every clip frame and builds one cache entry per distinct quantized (exposure, temperature, tint) tuple, up
// to a cap. Run in one go on the GUI thread it costs ~900 ms (M16-1243: one present interval of ~940 ms mid-play, ending at
// look_assist.dynamic.sample_complete). This cursor lets MainWindow do the same walk in slices while playing: each call evaluates
// frames and builds entries until the budget has elapsed since the CALLER's entry (its setup counts), always finishes the unit in
// progress and never starts a frame evaluation or entry build past that deadline, the first unit of a call included (a tuple
// evaluated past it is built first by the next call). A call whose setup alone spent the budget does no unit and leaves the pass
// keyed at its cursor; the next call with cheaper setup, or the not-playing call, continues it. When not playing one call does the
// whole pass, as before. The walk order, and so the set and order of tuples the walk visits, is the same in both modes. A change
// of pass identity (curve+base digest, or cache epoch) abandons the pass and restarts from frame 0.
//
// Qt-free (std only) with an injectable clock and build callback, so tests/console can drive it with a fake clock.

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <unordered_set>
#include <vector>

namespace dynamic_prewarm
{

// Budget per call while playing, from the caller's entry. A call can overrun it by at most the one unit of work in progress (one
// frame evaluation or one entry build), or by its own setup when that alone spent it: no unit starts past it, cache-hit frames and
// the first unit of the call included.
static constexpr double kSliceBudgetMs = 6.0;

struct Tuple
{
    int exposure = 0;
    int temperature = 0;
    int tint = 0;
};

inline bool operator==( const Tuple &a, const Tuple &b )
{
    return a.exposure == b.exposure && a.temperature == b.temperature && a.tint == b.tint;
}

// Same key MainWindow used for its seen-tuple set before this card.
inline uint64_t tupleKey( const Tuple &t )
{
    return ( static_cast<uint64_t>( static_cast<uint32_t>( t.exposure + 32768 ) & 0xFFFFu ) << 32 )
         | ( static_cast<uint64_t>( static_cast<uint32_t>( t.temperature ) & 0xFFFFu ) << 16 )
         | static_cast<uint64_t>( static_cast<uint32_t>( t.tint + 32768 ) & 0xFFFFu );
}

enum class Site
{
    SampleComplete,
    Draw
};

inline const char *siteName( Site site )
{
    return site == Site::SampleComplete ? "sample_complete" : "draw";
}

// One record per completed or abandoned pass (the look_assist.dynamic.prewarm telemetry line).
struct PassStats
{
    Site site = Site::Draw;    // the call that started the pass
    bool playing = false;      // any slice of the pass ran under the budget
    int tuples = 0;            // distinct tuples visited
    int built = 0;             // entries actually built (cache misses)
    int slices = 0;            // calls that did work for this pass
    double totalMs = 0.0;
    double maxSliceMs = 0.0;
    bool done = false;         // true: completed; false: abandoned
};

struct StepResult
{
    bool passComplete = false;          // the pass finished in this call: the caller records its prewarmed digest
    std::vector<PassStats> endedPasses; // passes that ended in this call (an abandoned one, then possibly a completed one)
};

class Slicer
{
public:
    using Clock = std::function<double()>;           // monotonic milliseconds
    using TupleAt = std::function<Tuple( int frame )>;
    using Build = std::function<bool( const Tuple & )>; // returns true when an entry was actually built

    // Advance the pass identified by (digest, epoch). playing=true: one slice under budgetMs; playing=false: run to completion.
    StepResult step( uint64_t digest,
                     uint64_t epoch,
                     Site site,
                     bool playing,
                     int totalFrames,
                     size_t maxTuples,
                     double budgetMs,
                     const TupleAt &tupleAt,
                     const Build &build,
                     const Clock &clock )
    {
        return stepFrom( clock(), digest, epoch, site, playing, totalFrames, maxTuples, budgetMs, tupleAt, build, clock );
    }

    // Same, for a caller whose call began at clock value callStartMs (its setup: base-config lookup, stale-cache drop). The
    // deadline runs from there: that time counts against the budget and is part of the slice's telemetry, and no unit starts
    // once the budget is spent, so a call whose setup spent it does no unit (the pass is still keyed; the next call continues).
    StepResult stepFrom( double callStartMs,
                         uint64_t digest,
                         uint64_t epoch,
                         Site site,
                         bool playing,
                         int totalFrames,
                         size_t maxTuples,
                         double budgetMs,
                         const TupleAt &tupleAt,
                         const Build &build,
                         const Clock &clock )
    {
        StepResult result;
        if( m_active && ( m_digest != digest || m_epoch != epoch ) )
        {
            abandonInto( result.endedPasses );
        }
        if( !m_active )
        {
            m_active = true;
            m_digest = digest;
            m_epoch = epoch;
            m_nextFrame = 0;
            m_seen.clear();
            m_hasPending = false;
            m_stats = PassStats();
            m_stats.site = site;
        }

        // A unit of work is one frame evaluation (tupleAt) or one entry build. While playing no unit starts once budgetMs have
        // elapsed since callStartMs, the first unit of the call included: a call can overrun the budget by at most one unit, and a
        // call whose setup spent it does none. Any call that reaches its first unit before the deadline makes progress. A tuple
        // whose evaluation ended past the budget is kept and built first by the next call (same walk order).
        const double sliceStart = callStartMs;
        int unitsThisSlice = 0;
        bool stoppedByBudget = false;
        const auto pastBudget = [&]() {
            return playing && ( clock() - sliceStart ) >= budgetMs;
        };
        if( m_hasPending && ( m_pendingFrame >= totalFrames || m_seen.size() > maxTuples ) )
        {
            // The bounds of this call exclude the pending tuple (its frame, or the tuple cap; adversary r2 pass 3, A5 and pass 4,
            // A6): drop it unbuilt and unvisited.
            m_seen.erase( tupleKey( m_pending ) );
            m_hasPending = false;
        }
        if( m_hasPending )
        {
            if( pastBudget() )
            {
                stoppedByBudget = true; // setup spent the budget: the pending tuple waits for the next call
            }
            else
            {
                m_hasPending = false;
                ++unitsThisSlice;
                if( build( m_pending ) ) ++m_stats.built;
            }
        }
        while( !stoppedByBudget && m_nextFrame < totalFrames && m_seen.size() < maxTuples )
        {
            if( pastBudget() )
            {
                stoppedByBudget = true;
                break;
            }
            const Tuple t = tupleAt( m_nextFrame );
            ++unitsThisSlice;
            ++m_nextFrame;
            const uint64_t key = tupleKey( t );
            if( m_seen.count( key ) )
            {
                continue;
            }
            m_seen.insert( key );
            if( pastBudget() )
            {
                m_pending = t;
                m_pendingFrame = m_nextFrame - 1;
                m_hasPending = true;
                stoppedByBudget = true;
                break;
            }
            ++unitsThisSlice;
            if( build( t ) ) ++m_stats.built;
        }
        const double sliceMs = clock() - sliceStart;
        // A call whose setup spent the budget did no unit but still held the GUI thread for that setup: it is a slice of the pass
        // (its time is in total_ms and max_slice_ms). A call with nothing to walk is not.
        if( unitsThisSlice > 0 || stoppedByBudget )
        {
            ++m_stats.slices;
            m_stats.totalMs += sliceMs;
            m_stats.maxSliceMs = std::max( m_stats.maxSliceMs, sliceMs );
            if( playing ) m_stats.playing = true;
        }
        m_stats.tuples = static_cast<int>( m_seen.size() );

        if( !stoppedByBudget )
        {
            m_stats.done = true;
            result.passComplete = true;
            result.endedPasses.push_back( m_stats );
            m_active = false;
            m_seen.clear();
        }
        return result;
    }

    // Drop any pass in progress; returns it (done=false) when one was running.
    std::vector<PassStats> reset( void )
    {
        std::vector<PassStats> ended;
        if( m_active ) abandonInto( ended );
        return ended;
    }

    bool active( void ) const { return m_active; }
    // True when a pass is in progress under exactly this identity: the test a continue-only caller applies before it does
    // anything that could drop the cache or re-key the cursor (adversary r2 pass 3, A3).
    bool continues( uint64_t digest, uint64_t epoch ) const { return m_active && m_digest == digest && m_epoch == epoch; }
    int nextFrame( void ) const { return m_nextFrame; }
    uint64_t digest( void ) const { return m_digest; }

private:
    void abandonInto( std::vector<PassStats> &ended )
    {
        m_stats.done = false;
        if( m_stats.slices > 0 ) ended.push_back( m_stats );
        m_active = false;
        m_seen.clear();
        m_nextFrame = 0;
        m_hasPending = false;
    }

    bool m_active = false;
    bool m_hasPending = false; // evaluated past the budget, not built yet: the next call builds it first
    Tuple m_pending;
    int m_pendingFrame = 0;    // the frame the pending tuple was evaluated for
    uint64_t m_digest = 0;
    uint64_t m_epoch = 0;
    int m_nextFrame = 0;
    std::unordered_set<uint64_t> m_seen;
    PassStats m_stats;
};

} // namespace dynamic_prewarm

#endif
