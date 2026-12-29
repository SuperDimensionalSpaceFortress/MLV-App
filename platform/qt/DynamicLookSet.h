/*!
 * \file DynamicLookSet.h
 * \brief The grades of a dynamic Look Assist curve, built off the GUI thread as one immutable set.
 *
 * One worker builds an entry per distinct grade of the curve from one snapshot of the processing object, coarse to fine over the
 * curve, and publishes the set at a few sizes. A playing frame is served the exact entry, else the nearest one in the set, else
 * the look the last paused frame applied (fixed), else the base grade. The GUI thread never builds an entry while playing.
 * Qt-free: MainWindow gives it the snapshot type, the entry type and the call that brings a publication to the GUI thread.
 */
#ifndef DYNAMICLOOKSET_H
#define DYNAMICLOOKSET_H

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <exception>
#include <functional>
#include <list>
#include <memory>
#include <mutex>
#include <new>
#include <set>
#include <thread>
#include <utility>
#include <vector>

namespace dynamic_look
{

struct Tuple
{
    int exposure = 0;
    int temperature = 6000;
    int tint = 0;
};

inline bool operator==( const Tuple &a, const Tuple &b )
{
    return a.exposure == b.exposure && a.temperature == b.temperature && a.tint == b.tint;
}

static constexpr size_t kMaxSetEntries = 248;
// The set and the paused cache together. The fixed look, the grade the worker is freeing and the one being made come on top: at most 256
// are alive while the worker has no cancelled job and no dropped set in hand.
static constexpr size_t kMaxKeptEntries = 252;
// The real upper bound. A cancelled job holds what it built until its current build ends, a dropped set until the worker has freed it, and
// the GUI thread neither waits for that nor refuses to keep a grade: the kept ones, the fixed look, the grades of one such job or set (the
// worker has one at a time), and one more it is freeing. A request that is queued or on screen may hold the clone of a grade that is gone;
// those come on top.
static constexpr size_t kMaxAliveEntries = kMaxKeptEntries + 1 + kMaxSetEntries + 1;

// A member of every grade. alive(): how many there are, whoever holds them: the cache, a set, the worker or the retired list.
struct LivingGrade
{
    LivingGrade() { ++count(); }
    ~LivingGrade() { --count(); }
    LivingGrade( const LivingGrade & ) = delete;
    LivingGrade &operator=( const LivingGrade & ) = delete;
    static size_t alive( void ) { return count(); }

private:
    static std::atomic<size_t> &count( void )
    {
        static std::atomic<size_t> n{ 0 };
        return n;
    }
};

inline int quantizeSignedStep( int val, int step )
{
    if( step <= 1 ) return val;
    const int half = step / 2;
    return ( val >= 0 ? ( val + half ) / step : ( val - half ) / step ) * step;
}

inline void quantizePlaybackDynamicOverride( int &exp, int &temp, int &tint )
{
    exp = quantizeSignedStep( exp, 5 );
    temp = quantizeSignedStep( temp, 25 );
    tint = quantizeSignedStep( tint, 2 );
}

inline Tuple quantize( Tuple t )
{
    quantizePlaybackDynamicOverride( t.exposure, t.temperature, t.tint );
    return t;
}

inline double distanceSteps( const Tuple &a, const Tuple &b )
{
    return std::abs( a.exposure - b.exposure ) / 5.0 + std::abs( a.temperature - b.temperature ) / 25.0 + std::abs( a.tint - b.tint ) / 2.0;
}

// The distinct grades of frames 0..totalFrames-1, in the order the curve reaches them. evalQuantized( frame ) gives a Tuple.
// cancelled() is asked at every frame and ends the walk.
template <typename EvalQuantized, typename Cancelled>
std::vector<Tuple> distinctTuples( int totalFrames, const EvalQuantized &evalQuantized, const Cancelled &cancelled )
{
    std::vector<Tuple> tuples;
    std::set<std::array<int, 3>> seen;
    for( int frame = 0; frame < totalFrames && !cancelled(); ++frame )
    {
        const Tuple t = evalQuantized( frame );
        if( seen.insert( { t.exposure, t.temperature, t.tint } ).second ) tuples.push_back( t );
    }
    return tuples;
}

struct BuildOrder
{
    std::vector<size_t> indices;   // which grade to build next
    std::vector<size_t> publishAt; // publish once this many builds were tried
};

// Coarse to fine: a level of k grades spreads them evenly over the way the curve goes (the distances added up), first and last
// included, and adds what is still missing. From then on no grade is more than way / ( k - 1 ) from one of the level's, however the
// curve jumps. Past the cap the last level stops early, and the 128 level's bound stays.
// A build can fail, so from a BUILT grade it is at most way / ( k - 1 ) + the distance from the failed grade to its nearest built one.
// Without a failure that second part is 0. Holding a level back for a failed grade would cost every other frame its look.
inline BuildOrder buildOrder( const std::vector<Tuple> &tuples, size_t cap )
{
    BuildOrder order;
    const size_t n = tuples.size();
    const size_t limit = std::min( n, cap );
    if( limit == 0 ) return order;
    std::vector<double> way( n, 0.0 );
    for( size_t i = 1; i < n; ++i ) way[i] = way[i - 1] + distanceSteps( tuples[i - 1], tuples[i] );
    std::vector<bool> added( n, false );
    const auto add = [&]( size_t index ) {
        if( added[index] || order.indices.size() == limit ) return;
        added[index] = true;
        order.indices.push_back( index );
    };
    for( const size_t level : { size_t( 16 ), size_t( 32 ), size_t( 64 ), size_t( 128 ), limit } )
    {
        const size_t k = std::min( level, limit );
        for( size_t i = 0; i < k; ++i )
        {
            const double target = k == 1 ? 0.0 : way.back() * i / ( k - 1 );
            size_t index = std::lower_bound( way.begin(), way.end() - 1, target ) - way.begin();
            if( index > 0 && target - way[index - 1] < way[index] - target ) --index;
            add( index );
        }
        for( size_t i = 0; k == limit && i < n; ++i ) add( i ); // places near a jump share a grade: the last level fills up
        if( order.publishAt.empty() || order.publishAt.back() < order.indices.size() ) order.publishAt.push_back( order.indices.size() );
        if( k == limit ) break;
    }
    return order;
}

// What the grades leave free of the memory the process can still get. 1 GiB: a large frame (5796x3870) in every playback slot of
// mlv_object.h (8 of 8 bit RGB, 2 of 16 bit RGB, 4 raw: 44 bytes a pixel) takes 0.92 GiB, so Play can fill them all once more.
static constexpr uint64_t kFreeMemoryFloor = uint64_t( 1 ) << 30;
static constexpr uint64_t kFreeMemoryUnknown = UINT64_MAX;

// One more grade may be built while the floor stays free after it. An unknown amount stops nothing.
inline bool roomForAnotherGrade( uint64_t freeBytes, uint64_t bytesPerGrade, uint64_t floor )
{
    return freeBytes == kFreeMemoryUnknown || ( freeBytes >= floor && freeBytes - floor >= bytesPerGrade );
}

// What the clone of a grade takes: the object, 29 tables, the masks, the LUT (copied when it is off too), and 1 MiB for the film nets (half
// of that), the transfer function and the small blocks. The config of a grade comes on top: gpuPreviewProcessingConfigBytes().
template <typename Processing>
uint64_t bytesOfAClone( const Processing &clone )
{
    const uint64_t side = clone.lut && clone.lut->cube ? clone.lut->dimension : 0;
    return sizeof( Processing ) + 29 * 65536 * sizeof( int32_t ) + clone.vignette_mask_pixels * sizeof( float )
         + clone.gradient_mask_pixels * sizeof( uint16_t )
         + ( side && clone.lut->is3d ? side * side * side : side ) * 3 * sizeof( float ) + ( uint64_t( 1 ) << 20 );
}

// What a set is built from: the digest of the base settings and the curve itself, kept whole and compared field by field.
struct Identity
{
    uint64_t baseGen = 0;
    int totalFrames = 0;
    std::vector<std::array<int, 4>> keyframes; // frame, exposure, temperature, tint

    bool operator==( const Identity &o ) const
    {
        return baseGen == o.baseGen && totalFrames == o.totalFrames && keyframes == o.keyframes;
    }
};

// Immutable once published. The items are in curve order; rank is the item's place in the build order.
template <typename Entry>
struct LookSet
{
    struct Item
    {
        size_t index = 0;
        size_t rank = 0;
        Tuple tuple;
        std::shared_ptr<Entry> entry;
    };
    Identity identity;
    std::vector<Item> items;
    size_t tupleTotal = 0;
    size_t built = 0;
    size_t failed = 0;
    double workerMs = 0.0;
};

// Where the look of a frame came from.
enum class Source { None, Exact, Nearest, Fixed, Base };

template <typename Entry>
struct Served
{
    Source source = Source::Base;
    Tuple tuple;
    std::shared_ptr<Entry> entry;
};

// fixed: the look the last paused lookup applied (no entry: none).
template <typename Entry>
Served<Entry> serve( const LookSet<Entry> *set, const Served<Entry> &fixed, const Tuple &wanted )
{
    const typename LookSet<Entry>::Item *best = nullptr;
    for( size_t i = 0; set && i < set->items.size(); ++i )
    {
        // A tie stays with the earlier grade of the curve.
        const auto &item = set->items[i];
        if( !best || distanceSteps( item.tuple, wanted ) < distanceSteps( best->tuple, wanted ) ) best = &item;
    }
    if( best ) return { best->tuple == wanted ? Source::Exact : Source::Nearest, best->tuple, best->entry };
    if( fixed.entry ) return { Source::Fixed, fixed.tuple, fixed.entry };
    return {};
}

// What a shown frame's look is against the grade the curve wants at that frame now. A frame queued without an override (None)
// shows the base grade.
inline Source classifyShown( Source source, const Tuple &servedTuple, const Tuple &wantedTuple )
{
    if( source == Source::None || source == Source::Base ) return Source::Base;
    if( servedTuple == wantedTuple ) return Source::Exact;
    return source == Source::Exact ? Source::Nearest : source;
}

// The shown frames of one Play by look. The two ordinals count shown frames from 1; 0: none.
struct PlayGradeCounts
{
    int shown = 0, exact = 0, nearest = 0, fixed = 0, base = 0, firstExactAt = 0, lastInexactAt = 0;

    void add( Source look )
    {
        ++shown;
        ++( look == Source::Exact ? exact : look == Source::Nearest ? nearest : look == Source::Fixed ? fixed : base );
        if( look != Source::Exact ) lastInexactAt = shown;
        else if( firstExactAt == 0 ) firstExactAt = shown;
    }
};

// The dual-ISO peaks move from frame to frame, so they are not part of a set's identity; the served copy of an entry's config
// takes the live ones here. Nothing changes when they are equal or when the config does not read them. The moved peaks are folded
// into the signature and their digest group, both cache keys. gradientPeak counts only with a gradient.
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

// The inputs of an entry build that the base config carries without their content: the gradient mask (a pointer there; its
// revision here, read only while a gradient is applied) and the camera matrix choice (a bool there; 0, 1 or 2 here). Distinct
// inputs give distinct keys (exact packing, no hash).
inline uint64_t unhashedInputsKey( bool applyGradient, uint64_t gradientMaskRevision, uint8_t camMatrix )
{
    return ( ( applyGradient ? gradientMaskRevision + 1 : 0 ) << 8 ) | camMatrix;
}

// Builds one set at a time on its own thread. Snapshot has tuples( cancelled ) -> std::vector<Tuple> and build( Tuple ) ->
// std::shared_ptr<Payload>; null or no memory is a failed build. start, cancel, take and retire never wait for a build: the mutex
// guards pointer moves only, and what they drop is freed on the worker (by the caller when the system gives no thread or no memory, and
// by makeRoom()).
template <typename Snapshot, typename Payload, typename Thread = std::thread>
class SetBuilder
{
public:
    using Set = LookSet<Payload>;
    struct Job
    {
        Identity identity;
        std::shared_ptr<const Snapshot> snapshot;
        std::function<void()> post; // worker: a set is in the outbox
        std::function<bool()> room = {}; // worker, before every build: false ends the job with what is built. Empty: always room
    };
    // The items with rank >= firstNew were in no publication take() gave out before.
    struct Publication
    {
        std::shared_ptr<const Set> set;
        size_t firstNew = 0;
    };
    // The newest job, up to its last finished build; a cancel keeps it. The last build counts only together with its publication.
    struct Progress
    {
        size_t tuples = 0, built = 0, failed = 0;
        double workerMs = 0.0;
    };

    // ownThread false: the owner calls runPending() (the tests drive a fake clock from inside build()).
    explicit SetBuilder( bool ownThread = true ) : m_ownThread( ownThread ) {}
    ~SetBuilder() { stopAndJoin(); }

    // False: no snapshot, stopped, or the system gave no thread. The job was never queued then and is freed on return.
    bool start( Job job )
    {
        Garbage queued;
        if( job.snapshot ) queued.push_back( std::make_shared<const Job>( std::move( job ) ) );
        cancel();
        if( queued.empty() || !startThread() ) return false;
        std::lock_guard<std::mutex> lock( m_mutex );
        m_progress = Progress();
        m_pending.swap( queued );
        m_wake.notify_one();
        return true;
    }
    // Only list nodes move, so it needs no memory: the destructor comes through here.
    void cancel( void ) noexcept
    {
        std::lock_guard<std::mutex> lock( m_mutex );
        ++m_serial;
        m_taken = 0;
        m_ranOut = false;
        m_refusedInPlay = 0;
        m_retired.splice( m_retired.end(), m_pending );
        m_retired.splice( m_retired.end(), m_outbox );
        m_wake.notify_one();
    }
    // On return no build runs, and nothing the builder held or was given to free is alive.
    void cancelAndWaitIdle( void )
    {
        cancel();
        if( !m_thread.joinable() ) return freeRetired();
        std::unique_lock<std::mutex> lock( m_mutex );
        m_idle.wait( lock, [this]() { return !m_busy && m_pending.empty() && m_retired.empty(); } );
    }
    // Every playing tick comes here, so it never waits: while the worker holds the mutex nothing is given out, and the next tick asks again.
    Publication take( void )
    {
        Garbage taken; // declared before the lock: its node is freed after the unlock
        const std::unique_lock<std::mutex> lock( m_mutex, std::try_to_lock );
        if( !lock ) return {};
        taken.swap( m_outbox );
        if( taken.empty() ) return {};
        const auto set = std::static_pointer_cast<const Set>( taken.front() );
        return { set, std::exchange( m_taken, set->built ) };
    }
    void retire( std::shared_ptr<const void> what )
    {
        if( !what ) return;
        Garbage node;
        try { node.push_back( std::move( what ) ); } catch( const std::bad_alloc & ) { return; } // moved: no reference stays here
        {
            std::lock_guard<std::mutex> lock( m_mutex );
            m_retired.splice( m_retired.end(), node );
        }
        if( !startThread() ) freeRetired();
        m_wake.notify_one();
    }
    // The owner calls it before it makes a grade: with kMaxKeptEntries alive it frees retired ones itself. It never waits for the worker.
    void makeRoom( void )
    {
        while( LivingGrade::alive() >= kMaxKeptEntries && freeOneRetired() ) {}
    }
    void stopAndJoin( void )
    {
        m_stopped = true; // the cancel locks after it, so a worker about to wait sees it
        cancel();
        if( m_thread.joinable() ) m_thread.join();
        freeRetired();
    }
    Progress progress( void ) const
    {
        std::lock_guard<std::mutex> lock( m_mutex );
        return m_progress;
    }
    // The job got no memory to begin with: it built nothing and may be started again. No lock: every playing tick and lookup asks.
    bool ranOut( void ) const { return m_ranOut; }
    void beginPlay( void ) { ++m_play; }
    // The job ended before its last grade because there was no room for another one, and the worker asked for it before this Play began,
    // however late the answer came. Of a question asked in this Play the set is served as it is. No lock, like ranOut().
    bool refusedBeforeThisPlay( void ) const
    {
        const uint64_t play = m_refusedInPlay;
        return play != 0 && play != m_play;
    }
    // The newest job is still to run or running: it may build another grade. False once it ended, whatever ended it, so a wait for it
    // always ends. A set in the outbox does not count: the first playing tick takes it before it draws.
    bool building( void ) const
    {
        std::lock_guard<std::mutex> lock( m_mutex );
        return !m_pending.empty() || ( m_running != 0 && m_running == m_serial );
    }
    void runPending( void ) { while( runOnce( false ) ) {} }

private:
    using Garbage = std::list<std::shared_ptr<const void>>;

    bool startThread( void )
    {
        if( m_stopped ) return false;
        if( !m_ownThread || m_thread.joinable() ) return true;
        try { m_thread = Thread( [this]() { while( runOnce( true ) ) {} } ); } catch( const std::exception & ) {} // no thread or no memory
        return m_thread.joinable();
    }
    // One at a time: a slow thread has one item in hand, and makeRoom() reaches the others.
    void freeRetired( void ) { while( freeOneRetired() ) {} }
    bool freeOneRetired( void )
    {
        Garbage one; // declared before the lock: freed after the unlock
        std::lock_guard<std::mutex> lock( m_mutex );
        if( m_retired.empty() ) return false;
        one.splice( one.end(), m_retired, m_retired.begin() );
        return true;
    }
    // One round of the worker: frees what was retired, then runs the pending job. False: stopped, or nothing to do and !wait.
    bool runOnce( bool wait )
    {
        Garbage job;
        uint64_t serial = 0;
        {
            std::unique_lock<std::mutex> lock( m_mutex );
            const auto ready = [this]() { return m_stopped || !m_pending.empty() || !m_retired.empty(); };
            if( wait ) m_wake.wait( lock, ready );
            if( m_stopped || !ready() ) return false;
            job.swap( m_pending );
            serial = m_serial;
            m_running = job.empty() ? 0 : serial;
            m_busy = true;
        }
        freeRetired();
        bool ranOut = false;
        try { if( !job.empty() ) runJob( *static_cast<const Job *>( job.front().get() ), serial ); } catch( const std::bad_alloc & ) { ranOut = true; }
        job.clear();
        std::unique_lock<std::mutex> lock( m_mutex );
        if( ranOut && m_serial == serial ) m_ranOut = true;
        m_running = 0;
        m_busy = false;
        lock.unlock();
        m_idle.notify_all();
        return true;
    }
    // The memory for the list and for every publication is taken before the first build: what is built is always handed over.
    void runJob( const Job &job, uint64_t serial )
    {
        const std::vector<Tuple> tuples = job.snapshot->tuples( [this, serial]() { return m_serial != serial; } );
        const BuildOrder order = buildOrder( tuples, kMaxSetEntries );
        Set set;
        set.identity = job.identity;
        set.tupleTotal = tuples.size();
        set.items.reserve( order.indices.size() );
        Garbage nodes; // the publications to come, in order; unpublished they are written through `copies`
        std::vector<Set *> copies;
        copies.reserve( order.publishAt.size() );
        for( const size_t entries : order.publishAt )
        {
            const auto copy = std::make_shared<Set>( set );
            copy->items.reserve( entries );
            nodes.push_back( copy );
            copies.push_back( copy.get() );
        }
        size_t level = 0;
        for( size_t tried = 0; tried < order.indices.size() && m_serial == serial; )
        {
            const uint64_t play = m_play; // read before the question: a Play that begins after this line may ask again
            const bool room = !job.room || job.room();
            const size_t index = order.indices[tried];
            const auto begun = std::chrono::steady_clock::now();
            std::shared_ptr<Payload> payload;
            try { if( room ) payload = job.snapshot->build( tuples[index] ); } catch( const std::bad_alloc & ) {}
            set.workerMs += std::chrono::duration<double, std::milli>( std::chrono::steady_clock::now() - begun ).count();
            if( payload ) set.items.push_back( { index, set.built++, tuples[index], std::move( payload ) } );
            else if( room ) ++set.failed;
            if( room ) ++tried;
            freeRetired();
            Garbage published; // freed after the unlock: an untaken set this one replaces, or this one after a cancel
            // Without room the next level goes out as far as it is built, if anything was tried since the last one.
            if( room ? tried == order.publishAt[level] : tried > ( level ? order.publishAt[level - 1] : 0 ) )
            {
                Set &copy = *copies[level++];
                copy.items.assign( set.items.begin(), set.items.end() ); // reserved
                std::sort( copy.items.begin(), copy.items.end(),
                           []( const typename Set::Item &a, const typename Set::Item &b ) { return a.index < b.index; } );
                copy.built = set.built;
                copy.failed = set.failed;
                copy.workerMs = set.workerMs;
                published.splice( published.end(), nodes, nodes.begin() );
            }
            const bool due = !published.empty() && set.built > 0;
            {
                std::lock_guard<std::mutex> lock( m_mutex );
                if( m_serial != serial ) return;
                m_progress = { set.tupleTotal, set.built, set.failed, set.workerMs };
                if( due ) m_outbox.swap( published ); // m_taken still says what the GUI thread has seen
                if( !room ) m_refusedInPlay = play;
            }
            // Without memory for the call the set stays in the outbox, and the owner's next poll takes it.
            try { if( due && job.post ) job.post(); } catch( const std::bad_alloc & ) {}
            if( !room ) return;
        }
    }

    const bool m_ownThread;
    mutable std::mutex m_mutex;
    std::condition_variable m_wake;
    std::condition_variable m_idle;
    std::atomic<uint64_t> m_serial{ 0 };
    Garbage m_pending; // none or one Job
    Garbage m_outbox;  // none or one Set
    Garbage m_retired;
    Progress m_progress;
    size_t m_taken = 0;
    std::atomic<bool> m_ranOut{ false }; // written under the mutex
    std::atomic<uint64_t> m_play{ 1 };          // the last Play begun, written by the owner
    std::atomic<uint64_t> m_refusedInPlay{ 0 }; // the Play of the question that got no room, 0: none; written under the mutex
    uint64_t m_running = 0; // the serial of the job the worker has in hand, 0: none; a cancel or a new job moves m_serial past it
    bool m_busy = false;
    std::atomic<bool> m_stopped{ false };
    Thread m_thread;
};

// The GUI thread's side: the one job, its set and the fixed look. Every member is called on the GUI thread only.
template <typename Snapshot, typename Entry, typename Thread = std::thread>
struct LookState
{
    explicit LookState( bool ownThread = true ) : builder( ownThread ) {}

    // A job is there, did not run out of memory before its first build, and was not refused room in an earlier Play. The job that replaces
    // a refused one asks in this Play, so a refused set is tried again once a Play and not at every tick.
    bool jobStands( void ) const { return hasJob && !builder.ranOut() && !builder.refusedBeforeThisPlay(); }
    // Lets go of a job and set of other settings or another curve, or of a job that does not stand, and of a fixed look of other settings.
    void keepOnly( const Identity &wanted )
    {
        if( hasJob && !( jobStands() && identity == wanted ) ) dropSet();
        if( fixedBaseGen != wanted.baseGen ) dropFixed();
    }
    void start( const Identity &wanted, std::shared_ptr<const Snapshot> snapshot, std::function<void()> post, std::function<bool()> room = {} )
    {
        dropSet();
        identity = wanted;
        hasJob = builder.start( { wanted, std::move( snapshot ), std::move( post ), std::move( room ) } );
        if( hasJob ) ++sets;
    }
    void beginPlay( void )
    {
        sets = 0;
        builder.beginPlay();
    }
    Served<Entry> lookup( const Tuple &wanted ) const { return serve( set.get(), fixed, wanted ); }
    void applyFixed( uint64_t baseGen, const Tuple &tuple, const std::shared_ptr<Entry> &entry )
    {
        dropFixed();
        fixedBaseGen = baseGen;
        fixed = { Source::Fixed, tuple, entry };
    }
    // The queued call of a publication. prepareNew( entry ) runs for the entries no earlier publication gave out: a render may
    // already use the others. False: the publication was cancelled, an earlier call took it, or the worker held the mutex.
    template <typename PrepareNew>
    bool install( const PrepareNew &prepareNew )
    {
        const auto p = builder.take();
        if( !p.set ) return false;
        for( const auto &item : p.set->items )
        {
            if( item.rank >= p.firstNew ) prepareNew( *item.entry );
        }
        // The replaced set is an earlier one of the same job (start() dropped any other), and the new one holds every grade of it: only
        // its list is freed here, no grade. To retire it would take the worker's mutex.
        set = p.set;
        return true;
    }
    void dropSet( void )
    {
        builder.cancel();
        builder.retire( std::move( set ) );
        hasJob = false;
    }
    void dropFixed( void )
    {
        builder.retire( std::move( fixed.entry ) );
        fixed = Served<Entry>();
    }

    SetBuilder<Snapshot, Entry, Thread> builder;
    Identity identity;
    bool hasJob = false; // stays true when every build failed: the same job is not started again by itself
    std::shared_ptr<const LookSet<Entry>> set;
    Served<Entry> fixed; // written by paused lookups only
    uint64_t fixedBaseGen = 0;
    int sets = 0; // started since the last beginPlay()
};

} // namespace dynamic_look

#endif // DYNAMICLOOKSET_H
