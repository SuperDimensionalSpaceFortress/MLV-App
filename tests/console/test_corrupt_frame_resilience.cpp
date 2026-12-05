// PLAYBACK-CORRUPT-FRAME-SKIP-AND-SEEK-1: the frame-health registry (R2/R5, src/mlv/frame_caching.c) and the GUI
// bad-frame policy (R10, platform/qt/BadFramePlaybackPolicy.h). The real-clip rows (R1/R3/R4/R6/R7/R8/R9) are in
// tests/pipeline/test_corrupt_frame_playback.cpp, which can open a clip.
#include "../common/minitest.h"

extern "C" {
#include "../../src/mlv/video_mlv.h"
}

#include "../../platform/qt/BadFramePlaybackPolicy.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <vector>

namespace
{

std::unique_ptr<mlvObject_t> makeRegistryVideo( uint64_t frames )
{
    auto video = std::make_unique<mlvObject_t>();
    *video = {};
    video->frames = frames;
    return video;
}

} // namespace

// R5 (resolve): previous good frame; a leading bad run falls forward; -1 when every frame is bad.
TEST(CorruptFrameResilience, R5_ResolveHoldsThePreviousGoodFrame)
{
    auto video = makeRegistryVideo( 10 );
    ASSERT_EQ( 0, mlvFrameHealthInit( video.get() ) );
    // Nothing known bad: every frame resolves to itself.
    for( int64_t i = 0; i < 10; ++i ) ASSERT_EQ( i, mlvResolveDisplayFrame( video.get(), (uint64_t)i ) );

    ASSERT_EQ( 1, mlvMarkFrameBad( video.get(), 0 ) );
    ASSERT_EQ( 1, mlvMarkFrameBad( video.get(), 1 ) );
    ASSERT_EQ( 1, mlvMarkFrameBad( video.get(), 4 ) );
    ASSERT_EQ( 1, mlvMarkFrameBad( video.get(), 5 ) );
    ASSERT_EQ( 0, mlvMarkFrameBad( video.get(), 5 ) );   // already marked: not new
    ASSERT_EQ( (int64_t)4, mlvBadFrameCount( video.get() ) );

    ASSERT_EQ( (int64_t)2, mlvResolveDisplayFrame( video.get(), 0 ) );   // leading run falls forward
    ASSERT_EQ( (int64_t)2, mlvResolveDisplayFrame( video.get(), 1 ) );
    ASSERT_EQ( (int64_t)3, mlvResolveDisplayFrame( video.get(), 4 ) );   // hold previous good
    ASSERT_EQ( (int64_t)3, mlvResolveDisplayFrame( video.get(), 5 ) );
    ASSERT_EQ( (int64_t)6, mlvResolveDisplayFrame( video.get(), 6 ) );
    ASSERT_EQ( (int64_t)9, mlvResolveDisplayFrame( video.get(), 99 ) );  // out of range clamps to the last frame

    std::vector<uint64_t> bad( 8 );
    ASSERT_EQ( 4, mlvCopyBadFrames( video.get(), bad.data(), 8 ) );
    ASSERT_EQ( (uint64_t)0, bad[0] );
    ASSERT_EQ( (uint64_t)1, bad[1] );
    ASSERT_EQ( (uint64_t)4, bad[2] );
    ASSERT_EQ( (uint64_t)5, bad[3] );
    ASSERT_EQ( 2, mlvCopyBadFrames( video.get(), bad.data(), 2 ) );     // capped

    for( uint64_t i = 0; i < 10; ++i ) mlvMarkFrameBad( video.get(), i );
    ASSERT_EQ( (int64_t)-1, mlvResolveDisplayFrame( video.get(), 3 ) );
    ASSERT_EQ( (int64_t)10, mlvBadFrameCount( video.get() ) );
    mlvFrameHealthFree( video.get() );
}

// R5: a clip with no registry (preview open, freed object) never resolves away from the request and never crashes.
TEST(CorruptFrameResilience, R5_NoRegistryIsAllUnknown)
{
    auto video = makeRegistryVideo( 4 );
    ASSERT_EQ( 0, mlvFrameIsKnownBad( video.get(), 2 ) );
    ASSERT_EQ( 0, mlvMarkFrameBad( video.get(), 2 ) );
    ASSERT_EQ( (int64_t)2, mlvResolveDisplayFrame( video.get(), 2 ) );
    ASSERT_EQ( (int64_t)0, mlvBadFrameCount( video.get() ) );
    ASSERT_EQ( (int64_t)-1, mlvResolveDisplayFrame( nullptr, 2 ) );
}

// R3 (cache, registry side): a reset never turns a BAD cache state back into NOT_CACHED, and the cache finder never
// picks a known-bad frame.
TEST(CorruptFrameResilience, R3_CacheResetKeepsBadFramesTerminal)
{
    std::vector<uint8_t> states = { MLV_FRAME_IS_CACHED, MLV_FRAME_BAD, MLV_FRAME_NOT_CACHED, MLV_FRAME_NOT_CACHED };
    auto video = std::make_unique<mlvObject_t>();
    *video = {};
    video->is_active = 1;
    video->frames = states.size();
    video->cache_limit_frames = states.size();
    video->RAWI.xRes = 2;
    video->RAWI.yRes = 1;
    video->cached_frames = states.data();
    pthread_mutex_init( &video->g_mutexFind, nullptr );
    pthread_mutex_init( &video->g_mutexCount, nullptr );
    pthread_mutex_init( &video->g_mutexCacheLifecycle, nullptr );
    ASSERT_EQ( 0, mlvFrameHealthInit( video.get() ) );
    ASSERT_EQ( 1, mlvMarkFrameBad( video.get(), 1 ) );
    ASSERT_EQ( 1, mlvMarkFrameBad( video.get(), 2 ) );   // known bad but never seen by the cache yet

    resetMlvCache( video.get() );
    ASSERT_EQ( (unsigned)MLV_FRAME_NOT_CACHED, (unsigned)states[0] );
    ASSERT_EQ( (unsigned)MLV_FRAME_BAD, (unsigned)states[1] );
    ASSERT_EQ( (unsigned)MLV_FRAME_BAD, (unsigned)states[2] );
    ASSERT_EQ( (unsigned)MLV_FRAME_NOT_CACHED, (unsigned)states[3] );

    uint64_t pick = 99;
    states[0] = MLV_FRAME_IS_CACHED;
    ASSERT_EQ( 1, find_mlv_frame_to_cache( video.get(), &pick ) );
    ASSERT_EQ( (uint64_t)3, pick );
    states[3] = MLV_FRAME_IS_CACHED;
    ASSERT_EQ( 0, find_mlv_frame_to_cache( video.get(), &pick ) );

    mlvFrameHealthFree( video.get() );
    pthread_mutex_destroy( &video->g_mutexFind );
    pthread_mutex_destroy( &video->g_mutexCount );
    pthread_mutex_destroy( &video->g_mutexCacheLifecycle );
}

// R10 (GUI policy): requested vs source resolution.
TEST(CorruptFrameResilience, R10_RequestedVersusSourceFrame)
{
    using namespace BadFramePlaybackPolicy;
    ASSERT_EQ( (int64_t)7, sourceFrameFor( 7, 7 ) );
    ASSERT_EQ( (int64_t)5, sourceFrameFor( 7, 5 ) );
    ASSERT_EQ( (int64_t)7, sourceFrameFor( 7, -1 ) );   // nothing good: render the request (fails like any bad frame)
    ASSERT_TRUE( isSubstituted( 7, 5 ) );
    ASSERT_FALSE( isSubstituted( 7, 7 ) );
}

// R10: tick positions for a bad set (distinct, ascending, end frames on the end pixels).
TEST(CorruptFrameResilience, R10_TickPositions)
{
    using namespace BadFramePlaybackPolicy;
    const std::vector<int> ticks = tickPositions( { 9, 0, 5, 5, 100 }, 10, 101 );
    ASSERT_EQ( (size_t)3, ticks.size() );
    ASSERT_EQ( 0, ticks[0] );
    ASSERT_EQ( 56, ticks[1] );   // 5 * 100 / 9 = 55.6 -> 56
    ASSERT_EQ( 100, ticks[2] );
    // Two frames on one pixel give one tick.
    ASSERT_EQ( (size_t)1, tickPositions( { 400, 401 }, 815, 10 ).size() );
    ASSERT_TRUE( tickPositions( {}, 10, 100 ).empty() );
    ASSERT_TRUE( tickPositions( { 1 }, 10, 0 ).empty() );
}

// R10: status text, including the HUB ADDENDUM's stored-cut text.
TEST(CorruptFrameResilience, R10_StatusText)
{
    using namespace BadFramePlaybackPolicy;
    ASSERT_TRUE( skippedStatusText( 0 ).isEmpty() );
    ASSERT_TRUE( skippedStatusText( 1 ) == QStringLiteral( "Skipped 1 bad frame" ) );
    ASSERT_TRUE( skippedStatusText( 4 ) == QStringLiteral( "Skipped 4 bad frames" ) );
    ASSERT_TRUE( cutStatusText( 1, 815, 815 ).isEmpty() );
    ASSERT_TRUE( cutStatusText( 1, 401, 815 ) == QStringLiteral( "Cut 1-401 of 815" ) );
    ASSERT_TRUE( combinedStatusText( 2, 1, 401, 815 ) == QStringLiteral( "Skipped 2 bad frames | Cut 1-401 of 815" ) );
    ASSERT_TRUE( combinedStatusText( 0, 1, 815, 815 ).isEmpty() );
}

// R10 (HUB ADDENDUM): the frames outside an active cut are shaded; a full-range cut shades nothing.
TEST(CorruptFrameResilience, R10_CutShade)
{
    using namespace BadFramePlaybackPolicy;
    ASSERT_TRUE( cutShadeSpans( 1, 815, 815, 815 ).empty() );
    const std::vector<ShadeSpan> tail = cutShadeSpans( 1, 401, 815, 815 );
    ASSERT_EQ( (size_t)1, tail.size() );
    ASSERT_EQ( 401, tail[0].x0 );
    ASSERT_EQ( 815, tail[0].x1 );
    const std::vector<ShadeSpan> both = cutShadeSpans( 101, 401, 815, 815 );
    ASSERT_EQ( (size_t)2, both.size() );
    ASSERT_EQ( 0, both[0].x0 );
    ASSERT_EQ( 100, both[0].x1 );
}

// R10: once-per-frame log de-duplication and the log fields.
TEST(CorruptFrameResilience, R10_LogDedup)
{
    using namespace BadFramePlaybackPolicy;
    LogDedup dedup;
    ASSERT_TRUE( dedup.shouldLog( 4 ) );
    ASSERT_FALSE( dedup.shouldLog( 4 ) );
    ASSERT_TRUE( dedup.shouldLog( 5 ) );
    ASSERT_EQ( (size_t)2, dedup.loggedCount() );
    dedup.reset();
    ASSERT_TRUE( dedup.shouldLog( 4 ) );
    ASSERT_TRUE( badFrameLogFields( 4, "decode_failed", 3 ) == QStringLiteral( "frame=4 reason=decode_failed substitute=3" ) );
}

// r2 (pass-2 A1): the decode worker's step-back over the real registry. A span 4..7 that fails to decode steps back to
// frame 3; an all-bad clip stops when the resolution stops moving (nothing decoded, so the caller zeroes, never shows
// stale data); the step bound holds.
TEST(CorruptFrameResilience, R2_A1_AcquireHeldFrameStepsBackThroughASpan)
{
    using namespace BadFramePlaybackPolicy;
    auto video = makeRegistryVideo( 10 );
    ASSERT_EQ( 0, mlvFrameHealthInit( video.get() ) );
    mlvObject_t *v = video.get();
    const auto resolve = [v]( int64_t r ) -> int64_t { return sourceFrameFor( r, mlvResolveDisplayFrame( v, (uint64_t)r ) ); };
    std::vector<int64_t> tried;
    // Frames 4..7 fail (each failure marks the frame, as the core does); everything else decodes.
    const auto decodeSpan = [&]( int64_t f ) -> bool
    {
        tried.push_back( f );
        if( f >= 4 && f <= 7 )
        {
            mlvMarkFrameBad( v, (uint64_t)f );
            return false;
        }
        return true;
    };
    int64_t source = -1;
    ASSERT_TRUE( acquireHeldFrame( 7, resolve, decodeSpan, &source, heldFrameStepBound( 10 ) ) );
    ASSERT_EQ( (int64_t)3, source );
    ASSERT_EQ( (size_t)5, tried.size() );
    ASSERT_EQ( (int64_t)4, mlvBadFrameCount( v ) );

    // Every frame fails: the resolution ends at -1 -> the requested frame itself, the loop stops, nothing decoded.
    auto allBad = makeRegistryVideo( 3 );
    ASSERT_EQ( 0, mlvFrameHealthInit( allBad.get() ) );
    mlvObject_t *a = allBad.get();
    const auto resolveAll = [a]( int64_t r ) -> int64_t { return sourceFrameFor( r, mlvResolveDisplayFrame( a, (uint64_t)r ) ); };
    int calls = 0;
    const auto decodeNone = [&]( int64_t f ) -> bool
    {
        ++calls;
        mlvMarkFrameBad( a, (uint64_t)f );
        return false;
    };
    // 2, 1, 0, then -1 falls back to 2 once more (a known-bad frame returns at once in the core), then it stops.
    ASSERT_FALSE( acquireHeldFrame( 2, resolveAll, decodeNone, &source, heldFrameStepBound( 3 ) ) );
    ASSERT_TRUE( calls <= 4 );

    // The bound: a resolution that always moves is cut at maxSteps + 1 decodes.
    int64_t next = 100;
    int boundedCalls = 0;
    ASSERT_FALSE( acquireHeldFrame( 100, [&]( int64_t ) -> int64_t { return next--; },
                                    [&]( int64_t ) -> bool { ++boundedCalls; return false; }, &source, 8 ) );
    ASSERT_EQ( 9, boundedCalls );
    mlvFrameHealthFree( v );
    mlvFrameHealthFree( a );
}

// r3 (r2b adversary A1): a damaged span of ANY length is crossed with the bound the production caller uses
// (heldFrameStepBound of the clip's frame count). The finding's input is span 1..65 with intact frame 0 and request 65;
// the r2 bound of 64 stopped at frame 1 and the worker zeroed the slot. Generated rows, both directions, against an
// exact oracle: a trailing request steps back to the last intact frame before the span (span start - 1) after
// exactly spanLen + 1 decodes; a request inside a leading span (frames 0..spanLen-1 bad) falls forward to spanLen.
TEST(CorruptFrameResilience, R3_A1_AcquireHeldFrameCrossesASpanLongerThanAnyFixedCap)
{
    using namespace BadFramePlaybackPolicy;
    const uint64_t spanLens[] = { 1, 4, 63, 64, 65, 66, 127, 128, 129, 300 };
    int failures = 0;
    for( uint64_t spanLen : spanLens )
    {
        for( int leading = 0; leading <= 1; ++leading )
        {
            // trailing: frames 1..spanLen bad, 0 intact, one intact frame after; request spanLen, oracle 0.
            // leading:  frames 0..spanLen-1 bad, spanLen intact; request spanLen-1, oracle spanLen.
            const uint64_t frames = spanLen + 2;
            const uint64_t first = leading ? 0 : 1;
            const uint64_t last = first + spanLen - 1;
            const int64_t requested = (int64_t)last;
            const int64_t oracle = leading ? (int64_t)( last + 1 ) : (int64_t)( first - 1 );
            auto video = makeRegistryVideo( frames );
            ASSERT_EQ( 0, mlvFrameHealthInit( video.get() ) );
            mlvObject_t *v = video.get();
            const auto resolve = [v]( int64_t r ) -> int64_t
            { return sourceFrameFor( r, mlvResolveDisplayFrame( v, (uint64_t)r ) ); };
            uint64_t decodes = 0;
            const auto decode = [&]( int64_t f ) -> bool
            {
                ++decodes;
                if( (uint64_t)f >= first && (uint64_t)f <= last )
                {
                    mlvMarkFrameBad( v, (uint64_t)f );
                    return false;
                }
                return true;
            };
            int64_t source = -1;
            const bool ok = acquireHeldFrame( requested, resolve, decode, &source, heldFrameStepBound( frames ) );
            const bool rowOk = ok && source == oracle && decodes == spanLen + 1
                               && mlvBadFrameCount( v ) == (int64_t)spanLen;
            if( !rowOk )
            {
                ++failures;
                std::fprintf( stderr, "R3 A1 span=%llu %s: ok=%d source=%lld oracle=%lld decodes=%llu bad=%lld\n",
                              (unsigned long long)spanLen, leading ? "leading" : "trailing", ok ? 1 : 0,
                              (long long)source, (long long)oracle, (unsigned long long)decodes,
                              (long long)mlvBadFrameCount( v ) );
            }
            mlvFrameHealthFree( v );
        }
    }
    ASSERT_EQ( 0, failures );
    // A clip of N frames never needs more than N steps (each step that continues marks one more frame bad), so the
    // bound never cuts a real span short.
    ASSERT_TRUE( heldFrameStepBound( 67 ) >= (int64_t)67 );
    ASSERT_TRUE( heldFrameStepBound( 100000 ) >= (int64_t)100000 );
}
