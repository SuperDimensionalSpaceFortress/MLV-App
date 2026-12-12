#ifndef LOOK_ASSIST_DYNAMIC_PREWARM_H
#define LOOK_ASSIST_DYNAMIC_PREWARM_H

/* CPU-MASTER-BASELINE-FREEZE-1: pure helpers for the Dynamic Look Assist GPU config prewarm.
 *
 * BACHELOR-MASTER-BASELINE-1 r22 showed one ~1.0-1.27 s present gap on every leg, at the frame where the dynamic
 * sampler landed during play: MainWindow built up to 248 quantized (exposure, temperature, tint) configs
 * synchronously on the GUI thread (~4 ms each). While playing, MainWindow now walks the order this header builds in
 * short time-boxed slices (runSlice), one per event-loop turn, so a frame is never held behind the whole prewarm.
 *
 * Header-only, no Qt and no processing types, so console_tests links it without the app. */

#include <cstddef>
#include <cstdint>
#include <unordered_set>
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

struct SliceCursor
{
    uint64_t digest = 0;   // the curve + base-config digest the order was built for
    size_t next = 0;       // the next index of the order to build
};

/* Points the cursor at digest. A changed digest (curve, base config or clip changed) restarts at next = 0 and
 * returns true; the same digest keeps the position and returns false. */
inline bool syncCursorDigest( SliceCursor &cursor, uint64_t digest )
{
    if( cursor.digest == digest ) return false;
    cursor.digest = digest;
    cursor.next = 0;
    return true;
}

struct SliceResult
{
    size_t built = 0;      // tuples built in this slice
    bool done = false;     // the cursor reached the end of the order
    double sliceMs = 0.0;  // now() at the end minus now() at the start
};

/* Builds order[cursor.next ...] until now() - start >= budgetMs, always at least one tuple when any is left, and
 * advances the cursor. build(const Tuple &) does the work; now() returns milliseconds on any monotonic clock. */
template <typename BuildFn, typename NowMsFn>
SliceResult runSlice( const std::vector<Tuple> &order, SliceCursor &cursor, BuildFn build, NowMsFn now, double budgetMs )
{
    SliceResult r;
    const double start = now();
    while( cursor.next < order.size() )
    {
        build( order[cursor.next] );
        ++cursor.next;
        ++r.built;
        if( now() - start >= budgetMs ) break;
    }
    r.done = cursor.next >= order.size();
    r.sliceMs = now() - start;
    return r;
}

} // namespace lookassist_prewarm

#endif // LOOK_ASSIST_DYNAMIC_PREWARM_H
