#ifndef LOOK_ASSIST_DYNAMIC_PREWARM_H
#define LOOK_ASSIST_DYNAMIC_PREWARM_H

/* CPU-MASTER-BASELINE-FREEZE-1: pure helpers for the Dynamic Look Assist GPU config prewarm.
 *
 * BACHELOR-MASTER-BASELINE-1 r22 showed one ~1.0-1.27 s present gap on every leg, at the frame where the dynamic
 * sampler landed during play: MainWindow built every quantized (exposure, temperature, tint) config synchronously on
 * the GUI thread. r1 time-sliced that walk, but one config build costs 70-135 ms on Bachelor, so even a one-build slice
 * held a frame. r2: while playing, MainWindow takes one processing snapshot on the GUI thread and a SerialPrewarmWorker
 * builds the configs from it on its own thread, in playhead order; the GUI thread only inserts the finished results.
 *
 * Header-only, no Qt and no processing types, so console_tests links it without the app. */

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <unordered_set>
#include <utility>
#include <vector>

namespace lookassist_prewarm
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

inline int quantizeSignedStep( int val, int step )
{
    if( step <= 1 ) return val;
    const int half = step / 2;
    return ( val >= 0 ? ( val + half ) / step : ( val - half ) / step ) * step;
}

/* The playback quantization of a dynamic override (MainWindow uses this copy): exposure to 5, temperature to 25 K,
 * tint to 2, rounding half away from zero. Fewer unique tuples means fewer configs to build and cache. */
inline void quantizePlaybackDynamicOverride( int &exp, int &temp, int &tint )
{
    exp = quantizeSignedStep( exp, 5 );
    temp = quantizeSignedStep( temp, 25 );
    tint = quantizeSignedStep( tint, 2 );
}

inline uint64_t tupleKey( const Tuple &t )
{
    return ( static_cast<uint64_t>( static_cast<uint32_t>( t.exposure + 32768 ) & 0xFFFFu ) << 32 )
         | ( static_cast<uint64_t>( static_cast<uint32_t>( t.temperature ) & 0xFFFFu ) << 16 )
         | static_cast<uint64_t>( static_cast<uint32_t>( t.tint + 32768 ) & 0xFFFFu );
}

/* Unique quantized tuples in the order playback reaches them from startFrame (clamped to the clip), wrapping past the
 * last frame, capped at maxTuples. From startFrame 0 this is exactly the walk the synchronous prewarm always did.
 * eval(int frame) returns the raw Tuple; quant(int &exp, int &temp, int &tint) quantizes it in place. */
template <typename EvalFn, typename QuantFn>
std::vector<Tuple> buildPrewarmOrder( int totalFrames, int startFrame, EvalFn eval, QuantFn quant, size_t maxTuples )
{
    std::vector<Tuple> order;
    if( totalFrames <= 0 || maxTuples == 0 ) return order;
    if( startFrame < 0 ) startFrame = 0;
    if( startFrame >= totalFrames ) startFrame = totalFrames - 1;
    std::unordered_set<uint64_t> seen;
    for( int i = 0; i < totalFrames && order.size() < maxTuples; ++i )
    {
        const int f = ( startFrame + i ) % totalFrames;
        Tuple t = eval( f );
        quant( t.exposure, t.temperature, t.tint );
        if( !seen.insert( tupleKey( t ) ).second ) continue;
        order.push_back( t );
    }
    return order;
}

/* What a worker run was started for: the worker generation start() returned and the curve + base-config digest the
 * order was built from. */
struct RunTicket
{
    uint64_t generation = 0;
    uint64_t digest = 0;
};

/* A finished worker result may enter the cache only while its run is still the current one: the prewarm guards still
 * hold, the worker generation is unchanged (no cancel, no newer run) and the curve + base-config digest is unchanged.
 * Generation 0 is never a started run. */
inline bool acceptResult( const RunTicket &ticket, uint64_t currentGeneration, bool guardsOk, uint64_t currentDigest )
{
    return guardsOk
        && ticket.generation != 0
        && ticket.generation == currentGeneration
        && ticket.digest == currentDigest;
}

/* While playing, a cache miss for a tuple the active worker run will still deliver is not built on the GUI thread: the
 * frame renders with the base look (as every frame did before the curve landed) and the worker's result lands later. */
inline bool deferMissToWorker( bool runActive, bool playing, const std::unordered_set<uint64_t> &pendingKeys, const Tuple &tuple )
{
    return runActive && playing && pendingKeys.count( tupleKey( tuple ) ) != 0;
}

/* CPU-MASTER-BASELINE-FREEZE-1 r3 (Grok G3 b): the liveness cap. A run older than this builds its misses lazily again,
 * so posts that never arrive (a pump hold that never releases, a lost queued call) cannot keep the base look up. Longer
 * than r2's slowest landing run on Bachelor (total_ms 2790). */
constexpr int64_t kDynamicPrewarmLivenessCapMs = 4000;

/* deferMissToWorker with the run's age: deferred only while 0 <= runElapsedMs < livenessCapMs. A non-positive cap or a
 * negative age never defers (fail toward liveness). */
inline bool deferMissToWorker( bool runActive, bool playing, const std::unordered_set<uint64_t> &pendingKeys, const Tuple &tuple,
                               int64_t runElapsedMs, int64_t livenessCapMs )
{
    return livenessCapMs > 0
        && runElapsedMs >= 0
        && runElapsedMs < livenessCapMs
        && deferMissToWorker( runActive, playing, pendingKeys, tuple );
}

/* One background thread (started lazily) that builds an order of tuples serially and posts each result.
 *
 * start() supersedes the previous run (generation + 1) and replaces any job not yet picked up. The worker checks the
 * generation before every build and, under the post mutex, before every post, so once start(), cancel() or
 * stopAndJoin() returns no result of an older run is posted. stopAndJoin() is idempotent and the destructor calls it;
 * nothing is posted after it returns. build and post run on the worker thread: build must not touch GUI or clip state,
 * post must only hand the result off (for example a queued invokeMethod). */
template <typename Result>
class SerialPrewarmWorker
{
public:
    using BuildFn = std::function<Result( const Tuple & )>;
    using PostFn = std::function<void( uint64_t generation, const Tuple &, Result && )>;

    SerialPrewarmWorker()
        : m_generation( std::make_shared<std::atomic<uint64_t>>( 0 ) )
    {
    }
    ~SerialPrewarmWorker() { stopAndJoin(); }
    SerialPrewarmWorker( const SerialPrewarmWorker & ) = delete;
    SerialPrewarmWorker &operator=( const SerialPrewarmWorker & ) = delete;

    /* Runs once on the worker thread before its first job (for example to lower the thread priority). */
    void setOnThreadStart( std::function<void()> fn )
    {
        std::lock_guard<std::mutex> lock( m_mutex );
        m_onThreadStart = std::move( fn );
    }

    uint64_t start( std::vector<Tuple> order, BuildFn build, PostFn post )
    {
        Job superseded;
        uint64_t gen = 0;
        {
            std::lock_guard<std::mutex> lock( m_mutex );
            if( m_stop ) return m_generation->load( std::memory_order_acquire );
            {
                std::lock_guard<std::mutex> postLock( m_postMutex );
                gen = m_generation->fetch_add( 1, std::memory_order_acq_rel ) + 1;
            }
            superseded = std::move( m_pending );
            m_pending = Job{ gen, std::move( order ), std::move( build ), std::move( post ) };
            m_hasPending = true;
            if( !m_thread.joinable() )
            {
                m_thread = std::thread( [this]() { runLoop(); } );
            }
        }
        m_cv.notify_one();
        return gen;
    }

    uint64_t cancel()
    {
        Job dropped;
        uint64_t gen = 0;
        {
            std::lock_guard<std::mutex> lock( m_mutex );
            {
                std::lock_guard<std::mutex> postLock( m_postMutex );
                gen = m_generation->fetch_add( 1, std::memory_order_acq_rel ) + 1;
            }
            dropped = std::move( m_pending );
            m_pending = Job{};
            m_hasPending = false;
        }
        return gen;
    }

    uint64_t generation() const { return m_generation->load( std::memory_order_acquire ); }

    void stopAndJoin()
    {
        Job dropped;
        {
            std::lock_guard<std::mutex> lock( m_mutex );
            m_stop = true;
            {
                std::lock_guard<std::mutex> postLock( m_postMutex );
                m_stopped.store( true, std::memory_order_release );
                m_generation->fetch_add( 1, std::memory_order_acq_rel );
            }
            dropped = std::move( m_pending );
            m_pending = Job{};
            m_hasPending = false;
        }
        m_cv.notify_all();
        if( m_thread.joinable() && m_thread.get_id() != std::this_thread::get_id() )
        {
            m_thread.join();
        }
    }

private:
    struct Job
    {
        uint64_t generation = 0;
        std::vector<Tuple> order;
        BuildFn build;
        PostFn post;
    };

    bool isCurrent( uint64_t gen ) const
    {
        return !m_stopped.load( std::memory_order_acquire )
            && m_generation->load( std::memory_order_acquire ) == gen;
    }

    void runLoop()
    {
        std::function<void()> onStart;
        {
            std::lock_guard<std::mutex> lock( m_mutex );
            onStart = m_onThreadStart;
        }
        if( onStart ) onStart();
        std::unique_lock<std::mutex> lock( m_mutex );
        for( ;; )
        {
            m_cv.wait( lock, [this]() { return m_stop || m_hasPending; } );
            if( m_stop ) return;
            Job job = std::move( m_pending );
            m_pending = Job{};
            m_hasPending = false;
            lock.unlock();
            for( const Tuple &t : job.order )
            {
                if( !isCurrent( job.generation ) || !job.build ) break;
                Result result = job.build( t );
                std::lock_guard<std::mutex> postLock( m_postMutex );
                if( !isCurrent( job.generation ) ) break;
                if( job.post ) job.post( job.generation, t, std::move( result ) );
            }
            job = Job{};   // release the run's captures (its snapshot) on the worker, outside the lock
            lock.lock();
        }
    }

    std::shared_ptr<std::atomic<uint64_t>> m_generation;
    std::atomic<bool> m_stopped{ false };
    std::mutex m_mutex;       // m_pending, m_hasPending, m_stop, m_thread, m_onThreadStart
    std::mutex m_postMutex;   // a generation bump and a post never interleave
    std::condition_variable m_cv;
    Job m_pending;
    bool m_hasPending = false;
    bool m_stop = false;
    std::function<void()> m_onThreadStart;
    std::thread m_thread;
};

} // namespace lookassist_prewarm

#endif // LOOK_ASSIST_DYNAMIC_PREWARM_H
