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
// keyed at its cursor; the next call with cheaper setup, or the not-playing call, continues it. Completing the pass (freeing the
// visited set, handing over the record) is a unit as well: a walk that ended past the deadline is completed by the next call
// (adversary r7 pass on 675a9352, A2). When not playing one call does the
// whole pass, as before. The walk order, and so the set and order of tuples the walk visits, is the same in both modes. A change
// of pass identity (curve+base digest, or cache epoch) abandons the pass and restarts from frame 0.
//
// Qt-free (std only) with an injectable clock and build callback, so tests/console can drive it with a fake clock.

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <iterator>
#include <list>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace dynamic_prewarm
{

// Budget per call while playing, from the caller's entry. A call can overrun it by at most the one unit of work in progress (one
// frame evaluation, one entry build or the completion of the pass), or by its own setup when that alone spent it: no unit starts
// past it, cache-hit frames and the first unit of the call included.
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

// CPU-S1-FS-PLAY-FREEZE-940MS-2 r11 (adversary pass on 4208d8ba, A1): the inputs of an entry build that the base config carries
// without their content: the gradient mask (a pointer there; its revision here, read only while a gradient is applied) and the
// camera matrix choice (a bool there; 0, 1 or 2 here). Distinct inputs give distinct keys (exact packing, no hash). O(1).
inline uint64_t unhashedInputsKey( bool applyGradient, uint64_t gradientMaskRevision, uint8_t camMatrix )
{
    return ( ( applyGradient ? gradientMaskRevision + 1 : 0 ) << 8 ) | camMatrix;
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
    int built = 0;             // misses handed to the worker (playing) or built by the call (not playing)
    int guiBuilt = 0;          // r11: those of built made while not playing, on the GUI thread
    int slices = 0;            // calls that did work for this pass
    double totalMs = 0.0;
    double maxSliceMs = 0.0;
    bool done = false;         // true: completed; false: abandoned
    // CPU-S1-FS-PLAY-FREEZE-940MS-2 r9 (sol r8 on 25abdc4e): a record is delivered at least once (an append that stored the line
    // and then reported a failure is retried). passId is the same on every retry of a record and different for the next pass of
    // this process, so a reader drops the duplicate. An overflow aggregate has the id of the first pass folded into it. The lines
    // print it as passToken, unique across the processes that append to one log.
    uint64_t passId = 0;
    // CPU-S1-FS-PLAY-FREEZE-940MS-2 r8 (adversary pass on 2e2afb24, A3): the worker_ms and held figures of this record's line,
    // captured at its first append and kept for every retry, so a retried append logs the same figures.
    bool figuresCaptured = false;
    double workerMs = 0.0;
    int held = 0;

    void captureFigures( double workerMsNow, int heldNow )
    {
        if( figuresCaptured ) return;
        figuresCaptured = true;
        workerMs = workerMsNow;
        held = heldNow;
    }
};

// CPU-S1-FS-PLAY-FREEZE-940MS-2 r11 (adversary pass on 4208d8ba, A5): passId restarts at 1 in every process and the daily log is
// shared, so a line names its pass by one token: the process id, a stamp taken once per process (a process id is reused) and
// passId. The same on every retry.
inline std::string passToken( uint64_t processId, uint64_t processStamp, uint64_t passId )
{
    return std::to_string( processId ) + '-' + std::to_string( processStamp ) + '-' + std::to_string( passId );
}

// The passes one call ends (Slicer::stepFrom, reset, deferStart), in order. A call ends at most an abandoned pass or an ended
// deferred start (a pass in progress and a deferred start never coexist: deferStart abandons the one, keying ends the other),
// then the completed pass; kCapacity keeps one slot of slack. The records live in the object itself (adversary r7 pass on
// fb2ba9ed, A1): making, filling, returning and destroying the list allocates and frees nothing, so no allocator work follows a
// slice's last clock sample, and the caller destroying the result after it is no work either (trivially destructible).
struct EndedPasses
{
    static constexpr size_t kCapacity = 3;

    void push_back( const PassStats &pass )
    {
        if( m_count < kCapacity ) m_items[m_count++] = pass;
    }
    size_t size( void ) const { return m_count; }
    bool empty( void ) const { return m_count == 0; }
    const PassStats &operator[]( size_t i ) const { return m_items[i]; }
    const PassStats &back( void ) const { return m_items[m_count - 1]; }
    const PassStats *begin( void ) const { return m_items; }
    const PassStats *end( void ) const { return m_items + m_count; }

private:
    PassStats m_items[kCapacity];
    size_t m_count = 0;
};

struct StepResult
{
    bool passComplete = false; // the pass finished in this call: the caller records its prewarmed digest
    EndedPasses endedPasses;   // passes that ended in this call (an abandoned one or an ended deferred start, then the completed one)
};

// Bounded wait list for the prewarm records while Play is checked (adversary r5 pass on 5494a06f, A2 and A3). Every record
// waits while playing, whoever ends the pass (a prewarm call, a draw or a lifecycle end of the cache), and the first call that
// is not playing writes them. The list holds kMaxRecords individual records; a pass past that bound is not lost: it is folded
// into one overflow aggregate (its count, how many completed, the sums of tuples, built, slices and total_ms, the largest
// max_slice_ms and whether any played), written after the individual records. Memory stays bounded however many passes end
// while playing (each draw can end one).
struct DeferredRecords
{
    static constexpr size_t kMaxRecords = 64;
    std::vector<PassStats> records;
    int overflowCount = 0;
    int overflowDone = 0;
    PassStats overflow; // sums and maxima of the folded passes; meaningful only when overflowCount > 0

    // The whole bound is reserved when the list is made, so add() never allocates: an add after a completing slice's last
    // clock sample is a copy (adversary r7 pass on 675a9352, A2, and pass on 4e735d78, A2). The flush swaps the member with a
    // spare list made once (DeferredRecordWriter), so no list is made or freed after construction (r8 pass on d9bc76b5, A1).
    DeferredRecords( void ) { records.reserve( kMaxRecords ); }

    void add( const PassStats &pass )
    {
        // Once passes are folded, every later pass folds too (adversary pass on a86c7e0b, A9): a failed flush can leave the
        // aggregate behind a shortened list, and a record added there would be written before passes that ended earlier.
        if( records.size() < kMaxRecords && overflowCount == 0 )
        {
            records.push_back( pass );
            return;
        }
        if( overflowCount == 0 )
        {
            overflow = PassStats();
            overflow.passId = pass.passId;
        }
        ++overflowCount;
        if( pass.done ) ++overflowDone;
        overflow.playing = overflow.playing || pass.playing;
        overflow.tuples += pass.tuples;
        overflow.built += pass.built;
        overflow.guiBuilt += pass.guiBuilt;
        overflow.slices += pass.slices;
        overflow.totalMs += pass.totalMs;
        overflow.maxSliceMs = std::max( overflow.maxSliceMs, pass.maxSliceMs );
    }
    bool empty( void ) const { return records.empty() && overflowCount == 0; }
    // Passes held: each record, plus every pass folded into the overflow aggregate.
    size_t passes( void ) const { return records.size() + static_cast<size_t>( overflowCount ); }
    // Take other's records (through add(), so nothing allocates and past the bound they fold) and its overflow aggregate.
    void absorb( const DeferredRecords &other )
    {
        for( const PassStats &pass : other.records ) add( pass );
        if( other.overflowCount <= 0 ) return;
        if( overflowCount == 0 )
        {
            overflow = PassStats();
            overflow.passId = other.overflow.passId;
        }
        overflowCount += other.overflowCount;
        overflowDone += other.overflowDone;
        overflow.playing = overflow.playing || other.overflow.playing;
        overflow.tuples += other.overflow.tuples;
        overflow.built += other.overflow.built;
        overflow.guiBuilt += other.overflow.guiBuilt;
        overflow.slices += other.overflow.slices;
        overflow.totalMs += other.overflow.totalMs;
        overflow.maxSliceMs = std::max( overflow.maxSliceMs, other.overflow.maxSliceMs );
    }
    // Empty the list and keep its storage (nothing is freed).
    void clear( void )
    {
        records.clear();
        overflowCount = 0;
        overflowDone = 0;
        overflow = PassStats();
    }
};

// Writes the waiting records without making or freeing a list (adversary r8 pass on d9bc76b5, A1: the flush made a fresh
// DeferredRecords, which reserves its bound, and freed the outgoing one, twice for each paused completion). The waiting records
// are swapped into spare (a list kept for this and reserved when it was made, as every DeferredRecords is; a swap moves the two
// buffers and allocates nothing), written from there in order (each record, then the overflow aggregate when passes were
// folded) and spare is cleared, keeping its storage. A record that ends while they are written joins pending and waits for the
// next flush; a flush started while one is writing does nothing, so spare is never swapped under the writer.
// CPU-S1-FS-PLAY-FREEZE-940MS-2 r1 (sol r9 A1 on 9401fa92): the callbacks return whether the sink took the line. On the first
// false the written prefix is erased from spare, the records that joined pending during the flush follow the kept ones (absorb,
// through add(): nothing allocates), and the batch goes back to pending for the next flush. After kMaxFlushAttempts failed
// flushes in a row the batch is dropped and counted in droppedRecords, so memory stays bounded while the sink stays down; a flush
// that writes everything resets the attempt count. Passes are counted one each, folded ones included.
// r8 (adversary pass on 2e2afb24, A3): writeRecord may take its record by non-const reference; what it captures there
// (PassStats::captureFigures) stays with the record across a failed append.
struct FlushResult
{
    size_t written = 0; // passes the sink took in this flush
    size_t kept = 0;    // passes back in pending after a failed write, for the next flush
    size_t dropped = 0; // passes dropped in this flush at the attempt bound
};

struct DeferredRecordWriter
{
    static constexpr int kMaxFlushAttempts = 3;
    DeferredRecords spare;
    bool writing = false;
    int failedAttempts = 0;    // consecutive failed flushes of the batch now waiting
    size_t droppedRecords = 0; // passes dropped at the bound and not yet reported (reportDropped)
    uint64_t droppedPassId = 0; // r9: the first of them, the same on every retry of that report

    template <typename WriteRecord, typename WriteOverflow>
    FlushResult flush( DeferredRecords &pending, const WriteRecord &writeRecord, const WriteOverflow &writeOverflow )
    {
        FlushResult result;
        if( writing ) return result;
        writing = true;
        std::swap( pending, spare );
        size_t writtenRecords = 0;
        bool failed = false;
        for( ; writtenRecords < spare.records.size(); ++writtenRecords )
        {
            if( !writeRecord( spare.records[writtenRecords] ) )
            {
                failed = true;
                break;
            }
        }
        if( !failed && spare.overflowCount > 0 && !writeOverflow( spare ) ) failed = true;
        if( !failed )
        {
            result.written = spare.passes();
            spare.clear();
            failedAttempts = 0;
            writing = false;
            return result;
        }
        result.written = writtenRecords;
        spare.records.erase( spare.records.begin(), spare.records.begin() + static_cast<std::ptrdiff_t>( writtenRecords ) );
        spare.absorb( pending );
        pending.clear();
        ++failedAttempts;
        if( failedAttempts >= kMaxFlushAttempts )
        {
            result.dropped = spare.passes();
            if( droppedRecords == 0 )
            {
                droppedPassId = spare.records.empty() ? spare.overflow.passId : spare.records.front().passId;
            }
            droppedRecords += result.dropped;
            spare.clear();
            failedAttempts = 0;
        }
        else
        {
            result.kept = spare.passes();
            std::swap( pending, spare );
        }
        writing = false;
        return result;
    }

    // One line for the passes dropped so far, tried after a flush that failed on nothing (it wrote everything it held, or held
    // nothing: adversary pass on a86c7e0b, A11, a last flush with an empty list must still report); the count is zeroed only
    // when writeDropped reports that line delivered.
    template <typename WriteDropped>
    bool reportDropped( const FlushResult &last, const WriteDropped &writeDropped )
    {
        if( droppedRecords == 0 || last.kept != 0 || last.dropped != 0 ) return false;
        if( !writeDropped( droppedRecords ) ) return false;
        droppedRecords = 0;
        return true;
    }
};

// LRU residency of the GPU-config cache under a sliced prewarm (adversary r5 pass on 5494a06f, A1). The cache stamps lastUse
// from one counter and replaces the smallest stamp. The base prewarm ran the whole walk in one call, so every render lookup
// after it outranked every prewarmed entry. Sliced, later walk builds would be stamped after render lookups made between the
// slices and evict them (or an entry such a lookup refreshed) where the base evicted an older walk entry. So each pass reserves
// the stamps of its whole walk when it starts, and the tuple at walk index i (1-based) is stamped reserved + i, whenever it is
// actually built or hit: the ranks are those of the one-shot pass at the pass start.
//   - A render lookup stamps ++counter as before (always above every reserved stamp of a pass already started).
//   - A prewarm hit keeps the larger of the entry's stamp and its walk stamp (a render refresh is never lowered).
//   - A prewarm miss on a full cache whose smallest stamp is above the walk stamp is not built: the one-shot pass would have
//     evicted that entry by now, so building it would evict an entry the base keeps.
// With these rules the cache always holds the 256 keys with the largest stamps, as the base does, so once a pass completes it
// holds what the base holds after the same lookups.
inline uint64_t reserveWalkStamps( uint64_t &useCounter, size_t maxTuples )
{
    const uint64_t reserved = useCounter;
    useCounter += static_cast<uint64_t>( maxTuples );
    return reserved;
}

inline uint64_t walkStamp( uint64_t reserved, size_t walkIndex1 )
{
    return reserved + static_cast<uint64_t>( walkIndex1 );
}

// New lastUse for a hit: a render lookup (walkStampOrZero == 0) takes the next counter value; a prewarm hit keeps the larger.
inline uint64_t stampOnHit( uint64_t lastUse, uint64_t walkStampOrZero, uint64_t &useCounter )
{
    return walkStampOrZero == 0 ? ++useCounter : std::max( lastUse, walkStampOrZero );
}

// Whether a miss may build and insert. Render lookups always may; a prewarm miss may unless the cache is full and every resident
// stamp is above its walk stamp.
inline bool admitsBuild( size_t size, size_t capacity, uint64_t smallestLastUse, uint64_t walkStampOrZero )
{
    return walkStampOrZero == 0 || size < capacity || walkStampOrZero > smallestLastUse;
}

// When a pass starts (adversary r5 pass on afae30e5, A2). The one-shot base walked inside the FIRST call that wanted to start
// the pass, so its entries rank below every render lookup made after that call. A start-capable call can return before it keys
// the pass (StaleBaseAction::Defer below); the stamps are reserved there, at the first such call for the identity, and the call
// that keys the pass later uses them. Render lookups between the two then rank above the walk, as in the base.
//   - reserveAhead: a start-capable call for digest returns before keying its pass. The first one reserves; later deferrals of
//     the same digest keep that reservation (the logical start is the first call); another digest replaces it.
//   - begin: a call keys a new pass for digest. It takes the stamps reserved ahead for that digest, else reserves now.
//   - drop: the pass went away before it was keyed (an abandon: the curve, the cache or the clip went away). The next start
//     reserves afresh.
// The epoch is not part of the reservation: the deferral that reserves precedes the stale-cache drop that bumps the epoch.
class WalkStampReservation
{
public:
    void reserveAhead( uint64_t digest, uint64_t &useCounter, size_t maxTuples )
    {
        if( m_pending && m_pendingDigest == digest ) return;
        m_stamps = reserveWalkStamps( useCounter, maxTuples );
        m_pending = true;
        m_pendingDigest = digest;
    }
    void begin( uint64_t digest, uint64_t &useCounter, size_t maxTuples )
    {
        if( !( m_pending && m_pendingDigest == digest ) ) m_stamps = reserveWalkStamps( useCounter, maxTuples );
        m_pending = false;
        m_passBase = m_stamps;
    }
    void drop( void ) { m_pending = false; }
    bool pending( void ) const { return m_pending; }
    // Base of the stamps of the pass in progress (walkStamp( stamps(), walkIndex1 )).
    uint64_t stamps( void ) const { return m_stamps; }
    // r11 (adversary pass on 4208d8ba, A2): the same for the pass keyed last; reserveAhead does not move it. The stamps come from one
    // growing counter, so every stamp of an earlier walk is at or below it and every stamp of this pass is above it.
    uint64_t passBase( void ) const { return m_passBase; }

private:
    bool m_pending = false;
    uint64_t m_pendingDigest = 0;
    uint64_t m_stamps = 0;
    uint64_t m_passBase = 0;
};

// What a start-capable call does with a cache that holds entries of another base (staleBase) before it keys a pass.
//   None:  the cache is current.
//   Drop:  drop it now (a unit of the call), then key and walk.
//   Defer: return before keying, after WalkStampReservation::reserveAhead and the end of any cursor (the drop would bump the
//          epoch, so no cursor of the old epoch can continue). Only while playing; not playing, a stale cache is dropped and the
//          whole pass runs in the call, as in the base (adversary r6 pass on 56c638c9, A1). Two cases:
//     - A base that is not enabled keys every entry on the preview-invalidation generation (computeDynamicBaseConfigDigest's
//       fallback), and a stale cache there means that generation moved since the cache was keyed: a frame-changed draw moves
//       it (adversary r2 pass 4, A1), so a walk keyed now would be dropped by the next such draw. The first call at a new
//       generation defers; a render lookup drops the stale entries, and the next call whose generation held walks, sliced as
//       for an enabled base (adversary r5 pass on afae30e5, A1: the generation holds over internal playback advances, and the
//       base's walk then served every draw). generationHeld says a start was already deferred for this very identity (the
//       generation is part of it), so the generation held since that call: the cache is then dropped here, as an enabled base's
//       is, and the pass walks. No render lookup is needed for that (adversary r7 pass on 675a9352, A4: with
//       MLVAPP_NO_LOOK_ASSIST the render path never looks the curve up, so the stale entries stayed and every call deferred).
//     - The call's setup already spent the budget (adversary r2 pass 3, A1): the drop is a unit and may not start past the
//       deadline.
enum class StaleBaseAction
{
    None,
    Drop,
    Defer
};

inline StaleBaseAction staleBaseAction( bool staleBase, bool baseEnabled, bool playing, double elapsedMs, double budgetMs,
                                        bool generationHeld )
{
    if( !staleBase ) return StaleBaseAction::None;
    if( !playing ) return StaleBaseAction::Drop;
    if( elapsedMs >= budgetMs ) return StaleBaseAction::Defer;
    if( !baseEnabled && !generationHeld ) return StaleBaseAction::Defer;
    return StaleBaseAction::Drop;
}

class Slicer
{
public:
    // The visited set is a vector whose storage is kept across passes (adversary r7 pass on 4e735d78, A3): resetting it when a
    // pass is abandoned or completed is constant time and frees nothing, so that bookkeeping never runs a per-key cleanup past
    // the deadline. A pass visits at most maxTuples keys (248 in MainWindow), so a linear lookup is short.
    Slicer( void ) { m_seen.reserve( 256 ); }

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
        // The ended-pass list holds its records in place (EndedPasses): nothing is allocated or freed for it, before or after the
        // call's last clock sample (adversary r7 pass on 675a9352, A2 and on fb2ba9ed, A1).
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
            if( m_seen.capacity() < maxTuples ) m_seen.reserve( maxTuples );
            m_hasPending = false;
            m_completionPending = false;
            m_stats = PassStats();
            m_stats.passId = ++m_lastPassId;
            m_stats.site = site;
            if( m_deferred && m_deferredDigest == digest )
            {
                // The start deferred for this identity is the start of this pass: its site, calls and time (deferStart).
                m_stats = m_deferredStats;
                m_deferred = false;
            }
            else if( m_deferred )
            {
                endDeferredInto( result.endedPasses );
            }
        }

        // A unit of work is one frame evaluation (tupleAt) or one entry build. While playing no unit starts once budgetMs have
        // elapsed since callStartMs, the first unit of the call included: a call can overrun the budget by at most one unit, and a
        // call whose setup spent it does none. Any call that reaches its first unit before the deadline makes progress. A tuple
        // whose evaluation ended past the budget is kept and built first by the next call (same walk order).
        // What "starts" means (adversary r5 pass on 5494a06f, A4): each unit is admitted by a clock sample taken immediately
        // before it, with no other work in between; a unit admitted by a sample that read before the deadline is the unit in
        // progress. The bound is on the work this code does: time the OS takes the thread away between that sample and the
        // unit's first instruction (or anywhere else) is not work of the slice and no user-space check can exclude it.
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
            const auto pendingKey = std::find( m_seen.begin(), m_seen.end(), tupleKey( m_pending ) );
            if( pendingKey != m_seen.end() ) m_seen.erase( pendingKey );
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
                countBuild( build( m_pending ), playing );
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
            if( std::find( m_seen.begin(), m_seen.end(), key ) != m_seen.end() )
            {
                continue;
            }
            m_seen.push_back( key );
            if( pastBudget() )
            {
                m_pending = t;
                m_pendingFrame = m_nextFrame - 1;
                m_hasPending = true;
                stoppedByBudget = true;
                break;
            }
            ++unitsThisSlice;
            countBuild( build( t ), playing );
        }
        m_stats.tuples = static_cast<int>( m_seen.size() );
        // Completing the pass is a unit too (adversary r7 pass on 675a9352, A2): it resets the visited set and hands the record
        // to the caller, which then stores the prewarmed digest and queues the record (a copy into storage DeferredRecords
        // reserved when it was made). While playing it starts only before the deadline, like a build: a walk that
        // ended past it leaves the completion to the next call, which does it before anything else (its setup counted, as for
        // any unit). That call did a unit, so it is a slice of the pass. The slice time is sampled after the completion, so the
        // record holds it.
        bool completes = !stoppedByBudget;
        if( completes && pastBudget() )
        {
            completes = false;
            stoppedByBudget = true;
            m_completionPending = true;
        }
        if( completes )
        {
            if( m_completionPending ) ++unitsThisSlice;
            m_completionPending = false;
            m_seen.clear();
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

        if( completes )
        {
            m_stats.done = true;
            result.passComplete = true;
            result.endedPasses.push_back( m_stats );
            m_active = false;
        }
        return result;
    }

    // Drop any pass in progress, and any deferred start; returns them (done=false) when there were any. Allocation-free, as
    // the step result is (EndedPasses).
    EndedPasses reset( void )
    {
        EndedPasses ended;
        if( m_active ) abandonInto( ended );
        if( m_deferred ) endDeferredInto( ended );
        return ended;
    }

    // A start-capable call for digest that returns before keying its pass (StaleBaseAction::Defer; adversary r6 pass on
    // ddc974af, A2): it ends any pass in progress (the stale drop bumps the epoch, so none can continue) and any deferred start
    // of another identity, and becomes the start of the pass for digest: the record of that pass carries the FIRST deferring
    // call's site and counts every deferring call as a slice, whoever keys the pass later. A deferred start that never keys
    // ends with a done=0 record like an abandoned pass. The call's GUI time is charged by chargeDeferredCall once the call has
    // done everything it does (adversary r6 pass on 56c638c9, A3: ending the cursor, logging and reserving count too).
    EndedPasses deferStart( uint64_t digest, Site site, bool playing )
    {
        EndedPasses ended;
        if( m_active ) abandonInto( ended );
        if( m_deferred && m_deferredDigest != digest ) endDeferredInto( ended );
        if( !m_deferred )
        {
            m_deferred = true;
            m_deferredDigest = digest;
            m_deferredStats = PassStats();
            m_deferredStats.passId = ++m_lastPassId; // the pass it becomes keeps it
            m_deferredStats.site = site;
        }
        if( playing ) m_deferredStats.playing = true;
        return ended;
    }
    // The deferring call's GUI time, from its entry to its return: one slice of the deferred start. No-op without one.
    void chargeDeferredCall( double callMs )
    {
        if( !m_deferred ) return;
        ++m_deferredStats.slices;
        m_deferredStats.totalMs += callMs;
        m_deferredStats.maxSliceMs = std::max( m_deferredStats.maxSliceMs, callMs );
    }
    // A start deferred for exactly this identity is waiting (the next call for it keys the pass; adversary r6 pass on ddc974af,
    // A1: a continue-only call may key it too, since it is the pass that call would continue).
    bool deferredFor( uint64_t digest ) const { return m_deferred && m_deferredDigest == digest; }
    bool deferred( void ) const { return m_deferred; }
    uint64_t deferredDigest( void ) const { return m_deferredDigest; } // meaningful while deferred()

    bool active( void ) const { return m_active; }
    // Distinct tuples the pass in progress has visited. Inside the build callback this is the 1-based walk index of the tuple
    // being built (it was the last one recorded, whether built at once or as the pending tuple of the next call).
    size_t visitedTuples( void ) const { return m_seen.size(); }
    // True when a pass is in progress under exactly this identity: the test a continue-only caller applies before it does
    // anything that could drop the cache or re-key the cursor (adversary r2 pass 3, A3).
    bool continues( uint64_t digest, uint64_t epoch ) const { return m_active && m_digest == digest && m_epoch == epoch; }
    int nextFrame( void ) const { return m_nextFrame; }
    uint64_t digest( void ) const { return m_digest; }

private:
    void countBuild( bool built, bool playing )
    {
        if( !built ) return;
        ++m_stats.built;
        if( !playing ) ++m_stats.guiBuilt;
    }
    void abandonInto( EndedPasses &ended )
    {
        m_stats.done = false;
        if( m_stats.slices > 0 ) ended.push_back( m_stats );
        m_active = false;
        m_seen.clear();
        m_nextFrame = 0;
        m_hasPending = false;
        m_completionPending = false;
    }
    void endDeferredInto( EndedPasses &ended )
    {
        m_deferredStats.done = false;
        ended.push_back( m_deferredStats );
        m_deferred = false;
    }

    bool m_deferred = false;   // a start-capable call deferred the start of the pass for m_deferredDigest (deferStart)
    uint64_t m_deferredDigest = 0;
    PassStats m_deferredStats; // its site, deferring calls and their time
    bool m_active = false;
    bool m_hasPending = false; // evaluated past the budget, not built yet: the next call builds it first
    bool m_completionPending = false; // the walk ended past the budget: the next call completes the pass (a unit)
    Tuple m_pending;
    int m_pendingFrame = 0;    // the frame the pending tuple was evaluated for
    uint64_t m_digest = 0;
    uint64_t m_epoch = 0;
    int m_nextFrame = 0;
    std::vector<uint64_t> m_seen; // the keys the pass in progress visited, in walk order (storage kept across passes)
    PassStats m_stats;
    uint64_t m_lastPassId = 0; // r9: PassStats::passId
};

// CPU-S1-FS-PLAY-FREEZE-940MS-2 r2: the entry build runs off the GUI thread while Play is checked.
// One entry build (clone the processing object, set exposure and white balance, build the GPU config) cost ~68 ms on the venue
// (r1 head legs: prewarm built=12 total_ms=819.840), more than the whole GUI budget, so no slicing of the walk could keep a
// playing GUI call under it. While Play is checked the GUI thread does not build: a miss submits a BuildJob to ONE worker
// (MainWindow owns it), which builds from an immutable snapshot of the processing object (taken once per base generation and
// cache epoch, carried by the job), and the GUI thread installs the finished entries on its next prewarm call or render lookup
// (drain), under the install rules of a synchronous build (installEntry). A result whose base generation or cache epoch moved
// since its submit is dropped, never installed; so is every queued job of another identity. Not playing (paused, Stop,
// export), every lookup still builds synchronously and exactly, as before.
struct BuildJob
{
    Tuple tuple;
    uint64_t baseGen = 0;
    uint64_t epoch = 0;
    uint64_t walkStamp = 0; // != 0: a prewarm walk build, ranked by its walk stamp; 0: a render miss (next counter value)
    // r9: the walk that asked for it: r11, its largest walk stamp (0: only a render asked). Set by the queue; it stays when a render
    // miss claims the rank. A pass counts, waits for and is failed by the builds above its own WalkStampReservation::passBase().
    uint64_t walk = 0;
};

inline bool sameBuild( const BuildJob &a, const BuildJob &b )
{
    return a.tuple == b.tuple && a.baseGen == b.baseGen && a.epoch == b.epoch;
}

// The same build asked for again while the worker (or the staged list) has it. A render miss makes it a render build (stamp 0,
// which stays 0). CPU-S1-FS-PLAY-FREEZE-940MS-2 r9 (sol r8 on 25abdc4e): a walk that asks again gives it the larger walk stamp,
// the rank its own build would have (it kept the stamp of the earlier walk, and a full cache of newer entries refused it), and a
// tuple both a walk and a render asked for counts for the walk.
inline void mergeDemand( BuildJob &held, const BuildJob &job )
{
    held.walk = std::max( held.walk, std::max( job.walk, job.walkStamp ) );
    if( job.walkStamp == 0 ) held.walkStamp = 0;
    else if( held.walkStamp != 0 ) held.walkStamp = std::max( held.walkStamp, job.walkStamp );
}

template <typename Source, typename Payload>
class AsyncBuildQueue
{
public:
    using SourcePtr = std::shared_ptr<const Source>;
    struct Done
    {
        BuildJob job;
        Payload payload;
        double workerMs = 0.0;
    };

    // GUI thread. Queues job (built from source) unless the same build (tuple, base generation, epoch) is already queued, in
    // flight, or finished and not installed yet. front=true (a render miss: the frame on screen wants it) puts it, or its queued
    // copy, first. Returns true when the job was newly queued.
    // A render miss (walkStamp 0) of a build already queued, in flight or finished as a walk build makes that build a render
    // build: it is installed with the next counter value, as a render lookup ranks it, not with its walk stamp (adversary pass
    // on a86c7e0b, A5).
    // How a GUI-thread call takes the queue mutex: Wait blocks (not playing: nothing is budgeted); Try never waits (while Play is
    // checked, adversary pass 4 on dc4fae50, A2: a busy mutex means "not now", the next call retries).
    enum class LockMode
    {
        Wait,
        Try
    };
    struct AdmitAll
    {
        bool operator()( void ) const { return true; }
    };

    // CPU-S1-FS-PLAY-FREEZE-940MS-2 r4 (adversary pass 5 on 0fe1c0da, A1): LockMode::Try never waits for the worker. When the
    // worker holds the mutex the job is STAGED in a list only GUI-thread calls touch (under m_stagedMutex, which the worker never
    // takes); the next GUI call that gets the mutex (a submit or a drain) publishes the staged jobs in order, under the same
    // dedupe rules, before its own work. A staged job counts as outstanding. Returns true when the job was newly queued or
    // staged. r8 (adversary pass on 2e2afb24, A4): a staged duplicate of a build the worker already has (m_accepted) is staged,
    // so its publish applies the render rank, but the answer is false: it is not a new build.
    // r7 (adversary pass on 96220c89, A1): the job's list node is made here, BEFORE either lock, and from then on it only moves
    // by splice (staged, queued, pruned or dropped), so no later publish or prune of it allocates (a playing drain allocates
    // nothing). A node refused here stays in the local list, freed after the unlock (declared before the locks); its snapshot
    // reference is a copy of the caller's, never the last one.
    bool submit( const BuildJob &job, const SourcePtr &source, bool front, LockMode mode = LockMode::Wait )
    {
        QueuedList node;
        node.emplace_back();
        node.back().job = job;
        node.back().job.walk = std::max( job.walk, job.walkStamp );
        node.back().source = source;
        node.back().front = front;
        std::lock_guard<std::mutex> staged( m_stagedMutex );
        // r8 (A4): room in m_accepted for this job, every staged one and a build in flight a lifecycle cancel forgot, made here,
        // before m_mutex, so a drain (its publish, its relist) never allocates.
        const size_t needed = m_accepted.size() + m_staged.size() + 2;
        if( m_accepted.capacity() < needed ) m_accepted.reserve( needed * 2 );
        std::unique_lock<std::mutex> lock( m_mutex, std::defer_lock );
        if( mode == LockMode::Try )
        {
            if( !lock.try_lock() ) return stageLocked( node );
        }
        else
        {
            lock.lock();
        }
        applyPendingCancelLocked();
        publishStagedLocked();
        return queueNodeLocked( node, node.begin() );
    }

    // Worker side, non-blocking (the tests drive the worker with it): the next job, now in flight.
    bool take( BuildJob &job, SourcePtr &source )
    {
        std::lock_guard<std::mutex> lock( m_mutex );
        applyPendingCancelLocked();
        return takeLocked( job, source );
    }
    // Worker side, blocking (the production worker loop): waits for a job; false once stop() was called. A pending cancel that
    // empties the queue it woke for sends it back to waiting (r5: a deferred cancel is not a stop).
    bool waitTake( BuildJob &job, SourcePtr &source )
    {
        std::unique_lock<std::mutex> lock( m_mutex );
        for( ;; )
        {
            m_cv.wait( lock, [this]() { return m_stopped || !m_queue.empty(); } );
            applyPendingCancelLocked();
            if( m_stopped || !m_queue.empty() ) return takeLocked( job, source );
        }
    }
    // Worker side: the result of the job in flight. After stop() it is dropped.
    // CPU-S1-FS-PLAY-FREEZE-940MS-2 r4 (adversary pass 4 on dc4fae50, A2): the result's node is made and the payload moved into it
    // BEFORE the lock; under the mutex finish does O(1) work only (two flags, a sum, one copy of the job identity and one
    // splice), so no GUI-thread call waits behind an allocation or a payload move. A dropped node is freed after the unlock
    // (it is declared before the lock, so it is destroyed after it).
    void finish( Payload payload, double workerMs )
    {
        std::list<Done> node;
        node.emplace_back();
        node.back().payload = std::move( payload );
        node.back().workerMs = workerMs;
        std::lock_guard<std::mutex> lock( m_mutex );
        if( !m_inFlight ) return;
        m_inFlight = false;
        m_workerMs += workerMs;
        m_idle.notify_all();
        if( m_stopped ) return;
        node.back().job = m_current;
        m_done.splice( m_done.end(), node );
    }

    // CPU-S1-FS-PLAY-FREEZE-940MS-2 r9 (sol r8 on 25abdc4e): the worker thread's loop. Each job is built with neither queue mutex
    // held, its snapshot reference is dropped, the result is finished, and then, only while a GUI call that was not playing has
    // armed it, postInstall() is asked for ONE queued call to the drain on the GUI thread: nothing else would install a result that
    // finished after the last paused draw. Returns once stop() was called.
    template <typename Build, typename PostInstall>
    void runWorker( const Build &build, const PostInstall &postInstall )
    {
        BuildJob job;
        SourcePtr source;
        while( waitTake( job, source ) )
        {
            const auto begun = std::chrono::steady_clock::now();
            Payload payload = build( job, *source );
            source.reset();
            finish( std::move( payload ),
                    std::chrono::duration<double, std::milli>( std::chrono::steady_clock::now() - begun ).count() );
            if( claimInstallPost() ) postInstall();
        }
    }
    // GUI thread, before the drain of the same call: whether a finish posts (not playing) or not (playing: every draw drains). A
    // result finished before that drain takes the mutex is drained by it; one finished later sees the arming. The three lifecycle
    // drops disarm, so a post that outlives the clip does nothing.
    void armInstallPost( bool on ) { m_installPostArmed.store( on ); }
    // Worker, after a finish: true when it must post. Never while a post is outstanding.
    bool claimInstallPost( void ) { return m_installPostArmed.load() && !m_installPosted.exchange( true ); }
    // GUI thread, first thing in the posted call: the post is no longer outstanding (a finish from here on posts again, and one
    // before it is seen by this call's drain). Returns whether the call may still drain.
    bool takeInstallPost( void )
    {
        m_installPosted.store( false );
        return m_installPostArmed.load();
    }

    // GUI thread. Drops the queued jobs of another identity than (baseGen, epoch) unbuilt, then hands each finished result of
    // this identity to install( job, payload ), in finish order; the others are dropped (their payload is freed outside the
    // mutex). Returns how many went to install.
    // CPU-S1-FS-PLAY-FREEZE-940MS-2 r4 (adversary pass 3 on 1eba6bf5, A1; pass 5 on 0fe1c0da, A2): admit() is asked for each
    // unit (one finished result: an install, or the free of a result of another identity) AFTER the call's publish of the staged
    // jobs and its prune of the queue, under the mutex, with the unit at the front and not yet taken; a false answer ends the call
    // and leaves it at the FRONT of the finished list, in finish order, for the next call. A playing call passes "now is before
    // my entry deadline", so every unit starts before the deadline (only a splice and an unlock lie between the check and the
    // install) and the call overruns it by at most that one unit (the count bound it replaces admitted a second 5 ms install at
    // 6 ms; an admit asked before the prune admitted an install that started after it).
    // LockMode::Try: a mutex the worker holds ends the call (nothing waits); results stay for the next call.
    // CPU-S1-FS-PLAY-FREEZE-940MS-2 r6 (Grok CoS G1 on 312a41f8; adversary 312a41f8-A8): a dropped queued or staged job's
    // snapshot (its shared_ptr may be the LAST reference: a processing clone, processingFreeClone) is never destroyed under a
    // queue mutex or before admit(): the prunes and a pending cancel MOVE it to m_droppedStaged / m_droppedQueued, and each
    // free is an admitted unit, freed after the unlock (as r5 did for a cancelled result).
    // r6 (adversary pass on c818b417, A1 and A2): BOTH queue mutexes are held per iteration only, so the unit (a snapshot, a
    // dropped payload, an install) runs with neither held; and an admitted snapshot free has no allocator work before it.
    // r6 (adversary pass on fc855405, A1): no iteration allocates either (a default-constructed std::deque allocates on MinGW,
    // and the next iteration after an admitted install made four allocations): the queue and the dropped lists are std::list,
    // the unit's node is SPLICED into an iteration-local std::list (O(1), no allocation; an empty list allocates nothing), and
    // that list is destroyed after the unlock: the snapshot free first, then its node.
    // r7 (adversary pass on 96220c89, A1): nor does anything before the first admit(): the staged prune and the publish of the
    // staged jobs (made by submit before its locks) splice nodes, so a playing drain entered at or past its deadline does no
    // allocator work at all.
    template <typename Install, typename Admit = AdmitAll>
    size_t drain( uint64_t baseGen, uint64_t epoch, const Install &install, const Admit &admit = Admit(),
                  LockMode mode = LockMode::Wait )
    {
        {
            // r7 (adversary pass on 96220c89, A1): the prune of the staged jobs of another identity SPLICES each node to
            // m_droppedStaged (O(1), no allocation, no free; the old vector compaction allocated a list node per dropped one).
            std::lock_guard<std::mutex> staged( m_stagedMutex );
            for( auto it = m_staged.begin(); it != m_staged.end(); )
            {
                const auto next = std::next( it );
                if( it->job.baseGen != baseGen || it->job.epoch != epoch )
                {
                    m_droppedStaged.splice( m_droppedStaged.end(), m_staged, it );
                }
                it = next;
            }
        }
        size_t handed = 0;
        bool prepared = false;
        for( ;; )
        {
            std::list<Done> taken; // this iteration's unit; a result of another identity is freed here, after the unlock
            QueuedList freedStaged; // this iteration's unit when it is a dropped snapshot: freed here, after the unlock
            QueuedList freedQueued;
            bool freeUnit = false;
            {
                std::lock_guard<std::mutex> staged( m_stagedMutex );
                std::unique_lock<std::mutex> lock( m_mutex, std::defer_lock );
                if( mode == LockMode::Try )
                {
                    if( !lock.try_lock() ) break;
                }
                else
                {
                    lock.lock();
                }
                applyPendingCancelLocked();
                if( !prepared )
                {
                    publishStagedLocked();
                    bool pruned = false;
                    for( auto it = m_queue.begin(); it != m_queue.end(); )
                    {
                        const auto next = std::next( it );
                        if( it->job.baseGen != baseGen || it->job.epoch != epoch )
                        {
                            m_droppedQueued.splice( m_droppedQueued.end(), m_queue, it ); // O(1), no allocation, no free
                            pruned = true;
                        }
                        it = next;
                    }
                    if( pruned ) relistAcceptedLocked();
                    prepared = true;
                }
                if( !m_cancelledDone.empty() ) // r5 (pass on 1cd33c83, A2): the free of a cancelled result is an admitted unit
                {
                    if( !admit() ) break;
                    taken.splice( taken.end(), m_cancelledDone, m_cancelledDone.begin() );
                    freeUnit = true;
                }
                else if( !m_droppedStaged.empty() || !m_droppedQueued.empty() ) // r6: so is the free of a dropped snapshot
                {
                    if( !admit() ) break;
                    if( !m_droppedStaged.empty() )
                    {
                        freedStaged.splice( freedStaged.end(), m_droppedStaged, m_droppedStaged.begin() );
                    }
                    else
                    {
                        freedQueued.splice( freedQueued.end(), m_droppedQueued, m_droppedQueued.begin() );
                    }
                    freeUnit = true;
                }
                else
                {
                    if( m_done.empty() ) break;
                    // r8 (adversary pass on 08210036, A1): the scan of m_accepted runs before the admission, so only the splice
                    // and the unlock lie between it and the install; a refused unit is listed again (submit keeps the room).
                    forgetAcceptedLocked( m_done.front().job );
                    if( !admit() )
                    {
                        m_accepted.push_back( m_done.front().job );
                        break;
                    }
                    taken.splice( taken.end(), m_done, m_done.begin() );
                }
            }
            if( freeUnit ) continue; // freed now, after the unlock
            Done &d = taken.back();
            if( d.job.baseGen != baseGen || d.job.epoch != epoch ) continue; // dropped: its payload is freed now
            install( d.job, std::move( d.payload ) );
            ++handed;
        }
        return handed;
    }

    // Builds of (baseGen, epoch) not installed yet: staged, queued, in flight, or finished and waiting for drain.
    // r9 (sol r8 on 25abdc4e), r11 (adversary pass on 4208d8ba, A2): with passBase, only the builds a walk asked for with a stamp
    // above it. That is what a pass waits for: a build only a render, or only an earlier walk, asked for is not one of its tuples.
    static constexpr uint64_t kEveryBuild = UINT64_MAX;
    size_t outstanding( uint64_t baseGen, uint64_t epoch, uint64_t passBase = kEveryBuild ) const
    {
        std::lock_guard<std::mutex> staged( m_stagedMutex );
        std::lock_guard<std::mutex> lock( m_mutex );
        return stagedLocked( baseGen, epoch, passBase ) + outstandingLocked( baseGen, epoch, passBase );
    }
    // The same count without waiting (adversary pass 4 on dc4fae50, A2): false when the worker holds the mutex right now, and the
    // caller then treats the builds as still outstanding (a playing call never waits on the worker).
    bool tryOutstanding( uint64_t baseGen, uint64_t epoch, size_t &n, uint64_t passBase = kEveryBuild ) const
    {
        std::lock_guard<std::mutex> staged( m_stagedMutex );
        std::unique_lock<std::mutex> lock( m_mutex, std::try_to_lock );
        if( !lock.owns_lock() ) return false;
        n = stagedLocked( baseGen, epoch, passBase ) + outstandingLocked( baseGen, epoch, passBase );
        return true;
    }

    // Drops every staged and queued job and every finished result (a lifecycle end of the cache: New Session, receipt reset).
    // The job in flight finishes and is dropped by the next drain (its epoch moved). Later submits are accepted.
    // CPU-S1-FS-PLAY-FREEZE-940MS-2 r5 (adversary pass on 08afd594, A1): New Session and the receipt reset run with Play still
    // checked, so cancel NEVER waits on the worker: it marks the cancel pending (m_cancelPending) and then only tries the
    // mutex. The flag is set BEFORE the try, so whoever holds the mutex next, the worker or the GUI, applies it before it reads
    // or uses the queue (submit, take, waitTake, drain; the counts skip what it drops): every job queued and every result
    // finished before the cancel goes before anyone sees it, and a job submitted after it survives (a later submit applies the
    // cancel before it queues). When the try succeeds the cancel is applied here, and the dropped jobs and results are freed
    // after the unlock.
    void cancel( void )
    {
        armInstallPost( false );
        dropStaged();
        std::list<Queued> droppedQueue;
        std::list<Queued> droppedSources;
        std::list<Done> droppedDone;
        m_cancelPending.store( true, std::memory_order_release );
        std::unique_lock<std::mutex> lock( m_mutex, std::try_to_lock );
        if( !lock.owns_lock() ) return;
        if( m_cancelPending.exchange( false, std::memory_order_acq_rel ) )
        {
            droppedQueue.swap( m_queue );
            droppedDone.swap( m_done );
        }
        droppedDone.splice( droppedDone.end(), m_cancelledDone );
        droppedSources.swap( m_droppedQueued ); // r6: the dropped snapshots go too, freed after the unlock
        lock.unlock();
    }

    // CPU-S1-FS-PLAY-FREEZE-940MS-2 r8 (adversary pass on 2e2afb24, A2): Stop and pause. Drops every job the worker has not
    // started; the build in flight and the finished results stay, so the next drain installs them and nobody builds them again
    // (cancel dropped a result that finished after the paused drain, and the re-walk built it a second time). Never waits for a
    // build. Returns how many of the dropped jobs were builds of (baseGen, epoch) the pass above passBase asked for: those tuples of
    // it now have no builder (r9, r11: a dropped build only a render or an earlier walk asked for is no loss to it).
    size_t cancelQueued( uint64_t baseGen, uint64_t epoch, uint64_t passBase )
    {
        QueuedList dropped; // declared before the locks: the snapshots are freed after the unlock
        std::lock_guard<std::mutex> staged( m_stagedMutex );
        std::lock_guard<std::mutex> lock( m_mutex );
        applyPendingCancelLocked();
        dropped.splice( dropped.end(), m_staged );
        dropped.splice( dropped.end(), m_queue );
        relistAcceptedLocked();
        size_t n = 0;
        for( const Queued &q : dropped )
        {
            if( counts( q.job, baseGen, epoch, passBase ) ) ++n;
        }
        return n;
    }

    // r8 (A2): whether the worker already has this very build in flight or finished. A not-playing walk then leaves the tuple to it
    // (the pass waits for its install, InstallWait) instead of building it a second time; never waits for the build. The result
    // takes the walk stamp of this walk, as a build made here would, unless a render lookup claimed it.
    bool leaveToWorker( const BuildJob &job )
    {
        std::lock_guard<std::mutex> lock( m_mutex );
        if( m_cancelPending.load( std::memory_order_acquire ) || m_stopped ) return false;
        BuildJob *held = nullptr;
        if( m_inFlight && sameBuild( m_current, job ) ) held = &m_current;
        for( Done &d : m_done )
        {
            if( sameBuild( d.job, job ) ) held = &d.job;
        }
        if( !held ) return false;
        mergeDemand( *held, job );
        return true;
    }

    // cancel, then wait until no job is in flight (adversary pass on a86c7e0b, A1): a snapshot, and every clone the worker makes
    // of it, borrows clip memory (setMlvProcessing points the processing object at the clip's dual-ISO state), so the clip may be
    // freed only once no build is running. Waits for at most the one build in flight.
    // r6 (Grok CoS G1 on 312a41f8): what it drops is moved to locals declared before the lock and freed after the unlock, so
    // the worker's finish never waits behind a snapshot or payload free.
    void cancelAndWaitIdle( void )
    {
        armInstallPost( false );
        dropStaged();
        std::list<Queued> droppedQueue;
        std::list<Queued> droppedSources;
        std::list<Done> droppedDone;
        std::list<Done> lateDone;
        std::unique_lock<std::mutex> lock( m_mutex );
        m_cancelPending.store( false, std::memory_order_relaxed );
        droppedQueue.swap( m_queue );
        droppedSources.swap( m_droppedQueued );
        droppedDone.swap( m_done );
        droppedDone.splice( droppedDone.end(), m_cancelledDone );
        m_idle.wait( lock, [this]() { return !m_inFlight; } );
        lateDone.swap( m_done ); // the result of that build, if it finished in between
        lock.unlock();
    }
    bool idle( void ) const
    {
        std::lock_guard<std::mutex> lock( m_mutex );
        return !m_inFlight;
    }

    // Drops every queued job and every finished result and refuses later submits; the job in flight is dropped when it finishes.
    // The owner calls it, then joins the worker (waitTake returns false), before freeing what the worker could still use.
    // r6 (Grok CoS G1 on 312a41f8): what it drops is freed after the unlock (locals declared before the lock).
    void stop( void )
    {
        armInstallPost( false );
        dropStaged();
        std::list<Queued> droppedQueue;
        std::list<Queued> droppedSources;
        std::list<Done> droppedDone;
        std::lock_guard<std::mutex> lock( m_mutex );
        m_stopped = true;
        m_cancelPending.store( false, std::memory_order_relaxed );
        droppedDone.swap( m_cancelledDone );
        droppedDone.splice( droppedDone.end(), m_done );
        droppedQueue.swap( m_queue );
        droppedSources.swap( m_droppedQueued );
        m_cv.notify_all();
    }

    // Worker time of the jobs finished since the last call (telemetry), then zero.
    double takeWorkerMs( void )
    {
        std::lock_guard<std::mutex> lock( m_mutex );
        const double ms = m_workerMs;
        m_workerMs = 0.0;
        return ms;
    }
    // Read without consuming, and consume what a delivered record reported (adversary pass on a86c7e0b, A8: a record whose
    // append failed must report the same figure on its retry).
    double peekWorkerMs( void ) const
    {
        std::lock_guard<std::mutex> lock( m_mutex );
        return m_workerMs;
    }
    void consumeWorkerMs( double ms )
    {
        std::lock_guard<std::mutex> lock( m_mutex );
        m_workerMs = std::max( 0.0, m_workerMs - ms );
    }

private:
    struct Queued
    {
        BuildJob job;
        SourcePtr source;
        bool front = false; // r7: while staged, a render miss (published to the queue's front); unused once queued
    };
    using QueuedList = std::list<Queued>;

    // Under m_mutex: submit's rules for the one node at `node` in `from`. Refused (after stop, or the same build is in flight,
    // finished or queued: a render miss makes that build a render build, and a front node moves its queued copy first) leaves
    // the node in `from`; accepted SPLICES it into the queue (r7, adversary pass on 96220c89, A1: O(1), no allocation, so a
    // drain's publish of the staged jobs allocates nothing). Returns true when queued.
    bool queueNodeLocked( QueuedList &from, typename QueuedList::iterator node )
    {
        const BuildJob &job = node->job;
        const bool front = node->front;
        if( m_stopped ) return false;
        if( m_inFlight && sameBuild( m_current, job ) )
        {
            mergeDemand( m_current, job );
            return false;
        }
        for( Done &d : m_done )
        {
            if( !sameBuild( d.job, job ) ) continue;
            mergeDemand( d.job, job );
            return false;
        }
        for( auto it = m_queue.begin(); it != m_queue.end(); ++it )
        {
            if( !sameBuild( it->job, job ) ) continue;
            mergeDemand( it->job, job );
            if( front && it != m_queue.begin() ) m_queue.splice( m_queue.begin(), m_queue, it ); // r6: a list, O(1)
            return false;
        }
        m_accepted.push_back( job ); // r8 (A4): submit made the room, so a drain's publish allocates nothing here
        m_queue.splice( front ? m_queue.begin() : m_queue.end(), from, node );
        m_cv.notify_one();
        return true;
    }

    // r8 (adversary pass on 2e2afb24, A4). m_accepted lists the builds the worker has (queued, in flight or finished) as the last
    // GUI-thread call under both mutexes left them. Only GUI-thread calls add one (queueNodeLocked) or take one away (drain, the
    // cancels), the worker only moves them along, so a submit that finds m_mutex busy still answers exactly.
    // Exception: a lifecycle cancel (dropStaged) forgets the build in flight too; its epoch moved, so no later job matches it.
    bool acceptedLocked( const BuildJob &job ) const
    {
        for( const BuildJob &a : m_accepted )
        {
            if( sameBuild( a, job ) ) return true;
        }
        return false;
    }
    void forgetAcceptedLocked( const BuildJob &job )
    {
        for( BuildJob &a : m_accepted )
        {
            if( !sameBuild( a, job ) ) continue;
            a = m_accepted.back();
            m_accepted.pop_back();
            return;
        }
    }
    // Under both mutexes: m_accepted again from the lists themselves, after a bulk drop (one pass; submit keeps room for all of
    // them, so it neither allocates nor frees).
    void relistAcceptedLocked( void )
    {
        m_accepted.clear();
        if( m_inFlight ) m_accepted.push_back( m_current );
        for( const Queued &q : m_queue ) m_accepted.push_back( q.job );
        for( const Done &d : m_done ) m_accepted.push_back( d.job );
    }

    // Under m_stagedMutex. Stages the one node of `node` unless the same build is staged already (a render miss makes it a
    // render build and moves it first). A refused node stays in `node`. Returns true when it is a new build: newly staged and not
    // one the worker already has (r8, adversary pass on 2e2afb24, A4: the staged list alone counted a duplicate as built).
    // r7 (adversary pass on 96220c89, A1): the node was made by submit before its locks and is SPLICED in, so staging, the
    // drain's prune and the publish move nodes and never allocate. A2: a renewed render miss moves its staged job first even
    // when it is a front job already (the front flag alone left A, B, A published as B, A).
    bool stageLocked( QueuedList &node )
    {
        const Queued &q = node.front();
        for( auto it = m_staged.begin(); it != m_staged.end(); ++it )
        {
            if( !sameBuild( it->job, q.job ) ) continue;
            mergeDemand( it->job, q.job );
            if( q.front )
            {
                it->front = true;
                if( it != m_staged.begin() ) m_staged.splice( m_staged.begin(), m_staged, it );
            }
            return false;
        }
        const bool isNew = !acceptedLocked( q.job );
        m_staged.splice( q.front ? m_staged.begin() : m_staged.end(), node, node.begin() );
        return isNew;
    }
    // Under m_stagedMutex and m_mutex: the staged jobs join the queue under submit's rules, the back ones in staging order, then
    // the front ones (a prefix of m_staged: a front node always goes first) from the last to the first, so that the queue's
    // front keeps their staged order.
    // r6 (Grok CoS G1 sibling): a refused staged job may hold its snapshot's last reference; its node goes to m_droppedQueued,
    // never destroyed here under both mutexes. r7 (A1): every node moves by splice, no allocation and no free.
    void publishStagedLocked( void )
    {
        for( auto it = m_staged.begin(); it != m_staged.end(); )
        {
            const auto next = std::next( it );
            if( !it->front && !queueNodeLocked( m_staged, it ) ) m_droppedQueued.splice( m_droppedQueued.end(), m_staged, it );
            it = next;
        }
        while( !m_staged.empty() )
        {
            const auto last = std::prev( m_staged.end() );
            if( !queueNodeLocked( m_staged, last ) ) m_droppedQueued.splice( m_droppedQueued.end(), m_staged, last );
        }
    }
    static bool counts( const BuildJob &job, uint64_t baseGen, uint64_t epoch, uint64_t passBase )
    {
        return job.baseGen == baseGen && job.epoch == epoch && ( passBase == kEveryBuild || job.walk > passBase );
    }
    size_t stagedLocked( uint64_t baseGen, uint64_t epoch, uint64_t passBase ) const
    {
        size_t n = 0;
        for( const Queued &s : m_staged )
        {
            if( counts( s.job, baseGen, epoch, passBase ) ) ++n;
        }
        return n;
    }
    // A lifecycle drop (cancel, cancelAndWaitIdle, stop): the staged jobs and the dropped staged snapshots are freed after the
    // unlock (r6: locals declared before the lock).
    void dropStaged( void )
    {
        QueuedList dropped;
        QueuedList droppedSources;
        std::lock_guard<std::mutex> staged( m_stagedMutex );
        dropped.swap( m_staged );
        droppedSources.swap( m_droppedStaged );
        m_accepted.clear(); // r8 (A4): the caller drops the queued and finished builds next
    }

    size_t outstandingLocked( uint64_t baseGen, uint64_t epoch, uint64_t passBase ) const
    {
        size_t n = 0;
        if( m_inFlight && counts( m_current, baseGen, epoch, passBase ) ) ++n;
        if( m_cancelPending.load( std::memory_order_acquire ) ) return n; // r5: the queued and finished work goes with it
        for( const Queued &q : m_queue )
        {
            if( counts( q.job, baseGen, epoch, passBase ) ) ++n;
        }
        for( const Done &d : m_done )
        {
            if( counts( d.job, baseGen, epoch, passBase ) ) ++n;
        }
        return n;
    }

    // Under m_mutex (r5, adversary pass on 08afd594, A1): applies a cancel that found the mutex busy. Every holder that reads or
    // uses the queue calls it first.
    // The finished results are MOVED (one O(1) splice) to m_cancelledDone, never freed here (r5, adversary pass on 1cd33c83, A2:
    // a pending cancel applied inside a playing drain freed every result before admit() was asked): drain frees them one
    // admitted unit at a time; cancel, cancelAndWaitIdle and stop free the rest. They never count and are never installed.
    // r6 (Grok CoS G1 on 312a41f8; adversary 312a41f8-A8): the queued jobs' snapshots are MOVED to m_droppedQueued the same way
    // (m_queue.clear() destroyed them here, under the mutex and, in a playing drain, before admit()): the whole queue goes by
    // one O(1) list splice, with no allocation and no free.
    void applyPendingCancelLocked( void )
    {
        if( !m_cancelPending.exchange( false, std::memory_order_acq_rel ) ) return;
        m_droppedQueued.splice( m_droppedQueued.end(), m_queue );
        m_cancelledDone.splice( m_cancelledDone.end(), m_done );
    }

    bool takeLocked( BuildJob &job, SourcePtr &source )
    {
        if( m_stopped || m_queue.empty() ) return false;
        job = m_queue.front().job;
        source = std::move( m_queue.front().source );
        m_queue.pop_front();
        m_current = job;
        m_inFlight = true;
        return true;
    }

    // GUI-side only (r4, adversary pass 5 on 0fe1c0da, A1): the worker never takes m_stagedMutex, so a GUI call that holds or
    // waits for it never waits on the worker. Lock order: m_stagedMutex, then m_mutex.
    mutable std::mutex m_stagedMutex;
    QueuedList m_staged; // r7: a list (nodes made by submit before its locks), so staging, prune and publish only splice
    QueuedList m_droppedStaged; // r6: staged jobs drain pruned; drain frees one per admitted unit
    std::vector<BuildJob> m_accepted; // r8 (A4): the builds the worker has, for a submit that finds m_mutex busy (acceptedLocked)
    mutable std::mutex m_mutex;
    std::condition_variable m_cv;
    std::condition_variable m_idle; // notified when the job in flight finishes (cancelAndWaitIdle)
    // r6 (pass on fc855405, A1): a list, so a prune or a pending cancel moves dropped jobs to m_droppedQueued by splice
    std::list<Queued> m_queue;
    std::list<Done> m_done; // a list, so finish() and drain() move a node in or out by splice (O(1), no allocation)
    std::list<Done> m_cancelledDone; // r5: results a pending cancel dropped; drain frees one per admitted unit
    // r6: snapshots of queued jobs a prune or a pending cancel dropped, and of published staged jobs; drain frees one per
    // admitted unit, after the unlock
    std::list<Queued> m_droppedQueued;
    BuildJob m_current;
    bool m_inFlight = false;
    bool m_stopped = false;
    // r5: set by a cancel before it tries the mutex; cleared (and applied) only under m_mutex.
    std::atomic<bool> m_cancelPending{ false };
    std::atomic<bool> m_installPostArmed{ false }; // r9: a finish posts an install call (armInstallPost)
    std::atomic<bool> m_installPosted{ false };    // r9: one is outstanding
    double m_workerMs = 0.0;
};

// The install rules of a worker result, the same as the tail of a synchronous build in MainWindow::dynamicOverrideCacheEntry:
// a key already resident keeps its entry (the duplicate is dropped); a prewarm result (walkStamp != 0) on a full cache is
// installed only when admitsBuild; it takes its walk stamp, a render result the next counter value; a full cache replaces its
// smallest stamp. Entry has baseConfigGen, exposure, temperature, tint and lastUse. Returns the installed (or resident) entry,
// or nullptr when the rules refused it.
template <typename Entry>
Entry *installEntry( std::vector<Entry> &cache, size_t capacity, Entry &&entry, uint64_t walkStamp, uint64_t &useCounter )
{
    for( Entry &resident : cache )
    {
        if( resident.baseConfigGen == entry.baseConfigGen && resident.exposure == entry.exposure
         && resident.temperature == entry.temperature && resident.tint == entry.tint )
        {
            return &resident;
        }
    }
    const auto smallest = std::min_element( cache.begin(), cache.end(),
                                            []( const Entry &a, const Entry &b ) { return a.lastUse < b.lastUse; } );
    if( cache.size() >= capacity && smallest != cache.end()
     && !admitsBuild( cache.size(), capacity, smallest->lastUse, walkStamp ) )
    {
        return nullptr;
    }
    entry.lastUse = walkStamp != 0 ? walkStamp : ++useCounter;
    if( cache.size() < capacity || smallest == cache.end() )
    {
        cache.push_back( std::move( entry ) );
        return &cache.back();
    }
    *smallest = std::move( entry );
    return &( *smallest );
}

// The entry the last render lookup applied: what a playing render miss of the same base generation and cache epoch is served.
// CPU-S1-FS-PLAY-FREEZE-940MS-2 r9 (sol r8 on 25abdc4e): it holds the entry itself, its clone by shared ownership, not only its
// tuple, so an eviction of the cache's copy cannot drop the applied look back to the base grade. release() hands the entry out, so
// the owner decides where a last reference is freed (never under a queue mutex, never before a playing drain's first admit()).
template <typename Entry>
class HeldEntry
{
public:
    void hold( const Entry &entry, uint64_t epoch )
    {
        m_entry = entry;
        m_epoch = epoch;
        m_valid = true;
    }
    const Entry *serve( uint64_t baseGen, uint64_t epoch ) const
    {
        return m_valid && m_entry.baseConfigGen == baseGen && m_epoch == epoch ? &m_entry : nullptr;
    }
    // Held for another base generation or epoch: it is never served again.
    bool stale( uint64_t baseGen, uint64_t epoch ) const { return m_valid && !serve( baseGen, epoch ); }
    Entry release( void )
    {
        m_valid = false;
        return std::exchange( m_entry, Entry() );
    }

private:
    Entry m_entry;
    uint64_t m_epoch = 0;
    bool m_valid = false;
};

// CPU-S1-FS-PLAY-FREEZE-940MS-2 r9 (sol r8 on 25abdc4e): a dual-ISO peak moves from frame to frame (analyse_frame_highest_green
// runs on every processed frame, raw_processing.c), so it is not part of the cache identity (every frame would miss); the served
// COPY of an entry's config takes the live peaks here. Nothing changes when they are equal, or when the config does not read them
// (no reconstruction, or not dual ISO). The moved peaks are folded into the signature and their digest group, both cache keys, in
// O(1): no table is hashed again. gradientPeak counts only with a gradient, as in gpuPreviewProcessingBuildConfig.
template <typename Config>
void refreshDualIsoPeaks( Config &config, int peak, int gradientPeak, int digestGroup )
{
    if( !config.applyHighlightReconstruction || !config.highlightReconDualIso ) return;
    const int gradient = config.applyGradient ? gradientPeak : config.gradientHighestGreenDiso;
    if( config.highestGreenDiso == peak && config.gradientHighestGreenDiso == gradient ) return;
    config.highestGreenDiso = peak;
    config.gradientHighestGreenDiso = gradient;
    const uint64_t peaks = ( static_cast<uint64_t>( static_cast<uint32_t>( peak ) ) << 32 ) | static_cast<uint32_t>( gradient );
    const auto fold = [peaks]( uint64_t hash ) {
        hash = ( hash ^ ( peaks + 1 ) ) * 0x9E3779B97F4A7C15ULL;
        return hash ^ ( hash >> 32 );
    };
    config.signature = fold( config.signature );
    config.lutGroupDigests[digestGroup] = fold( config.lutGroupDigests[digestGroup] );
}

// A pass that completed while some of its builds were still on the worker records its prewarmed digest only once every one of
// them is installed (or refused by the install rules): begin() at the completion, settle() after each drain. A move of the base
// generation or the cache epoch ends the wait without a digest (those builds are dropped; the next pass walks again).
// CPU-S1-FS-PLAY-FREEZE-940MS-2 r8 (adversary pass on 2e2afb24, A1): a build that ended with no entry (its clone failed) is
// remembered by lose() until the next pass is keyed (drop()), whether the walk is still running or already waiting. A pass with
// a lost build never records its digest: waiting() is false, so the next start-capable call walks again, and active() stays
// true with its digest, so Stop still knows which pass to re-walk.
class InstallWait
{
public:
    void begin( uint64_t digest, uint64_t baseGen, uint64_t epoch )
    {
        m_active = true;
        m_digest = digest;
        m_baseGen = baseGen;
        m_epoch = epoch;
    }
    void lose( uint64_t baseGen, uint64_t epoch )
    {
        m_lost = true;
        m_lostBaseGen = baseGen;
        m_lostEpoch = epoch;
    }
    bool lost( uint64_t baseGen, uint64_t epoch ) const { return m_lost && m_lostBaseGen == baseGen && m_lostEpoch == epoch; }
    bool waiting( uint64_t digest ) const { return m_active && m_digest == digest && !lost( m_baseGen, m_epoch ); }
    // True once: the builds of the pass are all installed; the caller records digest() now.
    bool settle( size_t outstanding, uint64_t baseGen, uint64_t epoch )
    {
        if( !m_active ) return false;
        if( baseGen != m_baseGen || epoch != m_epoch )
        {
            m_active = false;
            return false;
        }
        if( outstanding != 0 || lost( baseGen, epoch ) ) return false;
        m_active = false;
        return true;
    }
    void drop( void )
    {
        m_active = false;
        m_lost = false;
    }
    bool active( void ) const { return m_active; }
    uint64_t digest( void ) const { return m_digest; }

private:
    bool m_active = false;
    uint64_t m_digest = 0;
    uint64_t m_baseGen = 0;
    uint64_t m_epoch = 0;
    bool m_lost = false;
    uint64_t m_lostBaseGen = 0;
    uint64_t m_lostEpoch = 0;
};

} // namespace dynamic_prewarm

#endif
