// PLAYBACK-CORRUPT-FRAME-SKIP-AND-SEEK-1: the frame-health registry (R2/R5, src/mlv/frame_caching.c) and the GUI
// bad-frame policy (R10, platform/qt/BadFramePlaybackPolicy.h). The real-clip rows (R1/R3/R4/R6/R7/R8/R9) are in
// tests/pipeline/test_corrupt_frame_playback.cpp, which can open a clip.
#include "../common/minitest.h"
#include "../common/repo_paths.h"

#include <QFile>
#include <QString>
#include <QStringList>
#include <QTextStream>

extern "C" {
#include "../../src/mlv/video_mlv.h"
}

#include "../../platform/qt/BadFramePlaybackPolicy.h"

#include <algorithm>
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

// r6 (CoS G11 on #1007; luna advisory A1 on 0295479e, BadFramePlaybackPolicy.h tickX): frame * (widthPx - 1) wrapped
// uint64 once the clip length passed UINT64_MAX / (widthPx - 1) frames, so a far frame landed near the left edge.
// Differential row against an exact oracle (the same rounding, round(frame * (w - 1) / last) half up, in unsigned
// 128-bit arithmetic): generated clip lengths (2^k - 1, 2^k, 2^k + 1 for k = 1..63, UINT64_MAX, and 256 LCG lengths
// of every bit length) x widths {1, 2, 3, 101, 1920, 3840, 65536, INT_MAX} x frames {0, 1, last/3, last/2,
// last/2 + 1, last - 1, last, past the end, UINT64_MAX, 8 LCG frames}. Every tick is also checked to stay in
// 0..widthPx-1 and to be monotonic in the frame. RED on the r6 RED commit: the wrap gives thousands of mismatches.
TEST(CorruptFrameResilience, R6_G11_TickXMatchesAnExactOracleAtEveryLength)
{
#if defined(__SIZEOF_INT128__)
    using namespace BadFramePlaybackPolicy;
    auto oracle = []( uint64_t frame, uint64_t total, int width ) -> int
    {
        if( width <= 1 || total <= 1 ) return 0;
        const uint64_t last = total - 1;
        const unsigned __int128 c = frame > last ? last : frame;
        return (int)( ( c * (unsigned __int128)( width - 1 ) + last / 2 ) / last );
    };
    uint64_t lcg = 0x9E3779B97F4A7C15ull;
    auto next = [&lcg]() -> uint64_t
    {
        lcg = lcg * 6364136223846793005ull + 1442695040888963407ull;
        return lcg;
    };
    std::vector<uint64_t> totals = { 0, 1, 2, 3, 10, UINT64_MAX, UINT64_MAX - 1 };
    for( int k = 1; k < 64; ++k )
    {
        const uint64_t p = (uint64_t)1 << k;
        totals.push_back( p - 1 );
        totals.push_back( p );
        totals.push_back( p + 1 );
    }
    for( int n = 0; n < 256; ++n )
    {
        const int bits = 1 + n % 64;
        uint64_t v = next();
        if( bits < 64 ) v &= ( ( (uint64_t)1 << bits ) - 1 );
        totals.push_back( v | ( (uint64_t)1 << ( bits - 1 ) ) );
    }
    const int widths[] = { 1, 2, 3, 101, 1920, 3840, 65536, 2147483647 };
    uint64_t points = 0;
    uint64_t mismatches = 0;
    uint64_t outOfRange = 0;
    uint64_t nonMonotonic = 0;
    for( uint64_t total : totals )
    {
        const uint64_t last = total ? total - 1 : 0;
        std::vector<uint64_t> frames = { 0, 1, last / 3, last / 2, last / 2 + 1, last ? last - 1 : 0, last, UINT64_MAX };
        if( last < UINT64_MAX - 7 ) frames.push_back( last + 7 );
        for( int n = 0; n < 8; ++n ) frames.push_back( last ? next() % ( last + ( last < UINT64_MAX ? 1 : 0 ) ) : 0 );
        std::sort( frames.begin(), frames.end() );
        for( int width : widths )
        {
            int prevX = -1;
            for( uint64_t f : frames )
            {
                ++points;
                const int got = tickX( f, total, width );
                const int want = oracle( f, total, width );
                if( got != want )
                {
                    if( mismatches < 5 )
                        std::fprintf( stderr, "R6 G11 mismatch total=%llu frame=%llu width=%d got=%d want=%d\n",
                                      (unsigned long long)total, (unsigned long long)f, width, got, want );
                    ++mismatches;
                }
                if( got < 0 || ( width > 0 && got > ( width > 1 ? width - 1 : 0 ) ) ) ++outOfRange;
                if( got < prevX ) ++nonMonotonic;
                prevX = got;
            }
        }
    }
    std::fprintf( stderr, "R6 G11 tickX points=%llu mismatches=%llu out_of_range=%llu non_monotonic=%llu\n",
                  (unsigned long long)points, (unsigned long long)mismatches, (unsigned long long)outOfRange,
                  (unsigned long long)nonMonotonic );
    ASSERT_TRUE( points > 20000 );
    ASSERT_EQ( (uint64_t)0, mismatches );
    ASSERT_EQ( (uint64_t)0, outOfRange );
    ASSERT_EQ( (uint64_t)0, nonMonotonic );
    // The far end of the longest clip is on the last pixel, its middle in the middle.
    ASSERT_EQ( 1919, tickX( UINT64_MAX - 1, UINT64_MAX, 1920 ) );
    ASSERT_EQ( 960, tickX( ( UINT64_MAX - 1 ) / 2, UINT64_MAX, 1920 ) );
#else
    std::fprintf( stderr, "R6 G11 tickX oracle needs unsigned __int128; skipped on this compiler\n" );
#endif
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
}

namespace
{

// RenderFrameThread::drawFrame's redraw loop, over the real registry: render the resolved source (render(f) marks f
// bad when it is in the damage, as the core's decode does), then BadFramePlaybackPolicy::nextBadFrameRedraw decides
// whether to redraw. Returns the frame finally shown; *renders counts every render, *redraws the redraws taken.
template <typename Render>
int64_t runDrawPathRedraw( mlvObject_t *v, uint64_t frames, int64_t requested, Render render, uint64_t *renders,
                           int64_t *redraws )
{
    using namespace BadFramePlaybackPolicy;
    const auto resolve = [v, requested]() -> int64_t
    { return sourceFrameFor( requested, mlvResolveDisplayFrame( v, (uint64_t)requested ) ); };
    const auto isKnownBad = [v]( int64_t f ) -> bool { return mlvFrameIsKnownBad( v, (uint64_t)f ) != 0; };
    int64_t rendered = resolve();
    *renders = 0;
    *redraws = 0;
    for( ;; )
    {
        ++*renders;
        render( rendered );
        int64_t next = -1;
        if( !nextBadFrameRedraw( redraws, frames, rendered, isKnownBad, resolve, &next ) ) break;
        rendered = next;
    }
    return rendered;
}

} // namespace

// r4 (CoS G7 a): the DRAW path's redraw crosses a damaged span of any length, with the same generated spans and exact
// oracle as R3_A1 (which drives the decode worker's acquireHeldFrame): the frame shown is the intact frame next to the
// span, after exactly spanLen + 1 renders and spanLen redraws. A fixed cap of 64 (the r2 bound, and what drawFrame
// would have if RenderFrameThread.cpp:5901-5904 went back to `badFrameRedraws < 64`) stops spans of 65 and longer.
TEST(CorruptFrameResilience, R4_G7_DrawPathRedrawCrossesASpanLongerThan64)
{
    const uint64_t spanLens[] = { 1, 4, 63, 64, 65, 66, 127, 128, 129, 300 };
    int failures = 0;
    for( uint64_t spanLen : spanLens )
    {
        for( int leading = 0; leading <= 1; ++leading )
        {
            const uint64_t frames = spanLen + 2;
            const uint64_t first = leading ? 0 : 1;
            const uint64_t last = first + spanLen - 1;
            const int64_t oracle = leading ? (int64_t)( last + 1 ) : (int64_t)( first - 1 );
            auto video = makeRegistryVideo( frames );
            ASSERT_EQ( 0, mlvFrameHealthInit( video.get() ) );
            mlvObject_t *v = video.get();
            const auto render = [v, first, last]( int64_t f )
            {
                if( (uint64_t)f >= first && (uint64_t)f <= last ) mlvMarkFrameBad( v, (uint64_t)f );
            };
            uint64_t renders = 0;
            int64_t redraws = 0;
            const int64_t shown = runDrawPathRedraw( v, frames, (int64_t)last, render, &renders, &redraws );
            const bool rowOk = shown == oracle && renders == spanLen + 1 && redraws == (int64_t)spanLen
                               && mlvBadFrameCount( v ) == (int64_t)spanLen && !mlvFrameIsKnownBad( v, (uint64_t)shown );
            if( !rowOk )
            {
                ++failures;
                std::fprintf( stderr, "R4 G7 draw span=%llu %s: shown=%lld oracle=%lld renders=%llu redraws=%lld "
                                      "bad=%lld\n",
                              (unsigned long long)spanLen, leading ? "leading" : "trailing", (long long)shown,
                              (long long)oracle, (unsigned long long)renders, (long long)redraws,
                              (long long)mlvBadFrameCount( v ) );
            }
            mlvFrameHealthFree( v );
        }
    }
    ASSERT_EQ( 0, failures );
}

// r4 (CoS G7, bound sweep): the redraw bound IS heldFrameStepBound(frames) at every point, on both sides. A redraw
// decision that always moves (a resolver that never settles, every frame known bad) is swept over clips of 0..300
// frames: it takes exactly `frames` redraws and frames + 1 renders, never more (the bound holds) and never fewer
// (the bound is not a smaller fixed cap). A fixed cap of 64 fails every clip of 65 frames and longer.
TEST(CorruptFrameResilience, R4_G7_RedrawBoundIsTheFrameCountAcrossASweep)
{
    using namespace BadFramePlaybackPolicy;
    int failures = 0;
    int points = 0;
    for( uint64_t frames = 0; frames <= 300; ++frames )
    {
        ++points;
        int64_t redraws = 0;
        int64_t rendered = 1000000;
        uint64_t renders = 1;   // the first render
        int64_t next = -1;
        while( nextBadFrameRedraw( &redraws, frames, rendered, []( int64_t ) { return true; },
                                   [&rendered]() -> int64_t { return rendered - 1; }, &next ) )
        {
            rendered = next;
            ++renders;
            if( renders > frames + 10 ) break;   // a runaway is reported below, never looped forever
        }
        if( redraws != (int64_t)frames || renders != frames + 1 )
        {
            ++failures;
            if( failures <= 8 )
                std::fprintf( stderr, "R4 G7 sweep frames=%llu: redraws=%lld renders=%llu (want %llu / %llu)\n",
                              (unsigned long long)frames, (long long)redraws, (unsigned long long)renders,
                              (unsigned long long)frames, (unsigned long long)( frames + 1 ) );
        }
    }
    std::fprintf( stderr, "R4 G7 sweep: %d of %d clip lengths (0..300) off the bound\n", failures, points );
    ASSERT_EQ( 0, failures );
    // A rendered frame that is not known bad, or a resolution that does not move, never redraws (and counts nothing).
    int64_t redraws = 0;
    int64_t next = -7;
    ASSERT_FALSE( nextBadFrameRedraw( &redraws, 10, 3, []( int64_t ) { return false; }, []() -> int64_t { return 2; },
                                      &next ) );
    ASSERT_FALSE( nextBadFrameRedraw( &redraws, 10, 3, []( int64_t ) { return true; }, []() -> int64_t { return 3; },
                                      &next ) );
    ASSERT_EQ( (int64_t)0, redraws );
    ASSERT_EQ( (int64_t)-7, next );
}

// r4 (CoS G8, replaces r3's `heldFrameStepBound(N) >= N` asserts): on a FULLY bad clip of N frames, from every request
// position, the decode worker's acquireHeldFrame decodes at most N + 1 times and the draw path renders at most N + 1
// times (each continuing step needs a frame newly marked BAD; the one extra is the fall-back to the request once every
// frame is bad), and nothing is shown as decoded. Swept over N = 1..64 and N = 65, 128, 300, every request; the
// scaling pin takes the worst count at n, 2n and 4n (75, 150, 300) for each input class: it is exactly n + 1 there.
TEST(CorruptFrameResilience, R4_G8_FullyBadClipDecodesAtMostNPlusOne)
{
    using namespace BadFramePlaybackPolicy;
    std::vector<uint64_t> sizes;
    for( uint64_t n = 1; n <= 64; ++n ) sizes.push_back( n );
    sizes.push_back( 65 );
    sizes.push_back( 75 );
    sizes.push_back( 128 );
    sizes.push_back( 150 );
    sizes.push_back( 300 );
    int failures = 0;
    uint64_t worstDecodeAt[3] = { 0, 0, 0 };   // worker, n = 75 / 150 / 300
    uint64_t worstRenderAt[3] = { 0, 0, 0 };   // draw path
    for( uint64_t n : sizes )
    {
        uint64_t worstDecodes = 0;
        uint64_t worstRenders = 0;
        for( uint64_t requested = 0; requested < n; ++requested )
        {
            auto video = makeRegistryVideo( n );
            ASSERT_EQ( 0, mlvFrameHealthInit( video.get() ) );
            mlvObject_t *v = video.get();
            const auto resolve = [v]( int64_t r ) -> int64_t
            { return sourceFrameFor( r, mlvResolveDisplayFrame( v, (uint64_t)r ) ); };
            uint64_t decodes = 0;
            const auto decodeNone = [&]( int64_t f ) -> bool
            {
                ++decodes;
                mlvMarkFrameBad( v, (uint64_t)f );
                return false;
            };
            int64_t source = -1;
            const bool ok = acquireHeldFrame( (int64_t)requested, resolve, decodeNone, &source, heldFrameStepBound( n ) );
            const bool workerOk = !ok && decodes <= n + 1 && mlvBadFrameCount( v ) == (int64_t)n;

            ASSERT_EQ( 0, mlvFrameHealthInit( v ) );   // a fresh registry for the draw path's first visit
            uint64_t renders = 0;
            int64_t redraws = 0;
            runDrawPathRedraw( v, n, (int64_t)requested, [v]( int64_t f ) { mlvMarkFrameBad( v, (uint64_t)f ); },
                               &renders, &redraws );
            const bool drawOk = renders <= n + 1 && mlvBadFrameCount( v ) == (int64_t)n;
            if( !workerOk || !drawOk )
            {
                ++failures;
                if( failures <= 8 )
                    std::fprintf( stderr, "R4 G8 n=%llu request=%llu: ok=%d decodes=%llu renders=%llu bad=%lld\n",
                                  (unsigned long long)n, (unsigned long long)requested, ok ? 1 : 0,
                                  (unsigned long long)decodes, (unsigned long long)renders,
                                  (long long)mlvBadFrameCount( v ) );
            }
            if( decodes > worstDecodes ) worstDecodes = decodes;
            if( renders > worstRenders ) worstRenders = renders;
            mlvFrameHealthFree( v );
        }
        const int at = n == 75 ? 0 : n == 150 ? 1 : n == 300 ? 2 : -1;
        if( at >= 0 )
        {
            worstDecodeAt[at] = worstDecodes;
            worstRenderAt[at] = worstRenders;
        }
    }
    std::fprintf( stderr, "R4 G8 fully bad: %d failing rows; worst decodes n=75/150/300: %llu/%llu/%llu; worst renders: "
                          "%llu/%llu/%llu\n",
                  failures, (unsigned long long)worstDecodeAt[0], (unsigned long long)worstDecodeAt[1],
                  (unsigned long long)worstDecodeAt[2], (unsigned long long)worstRenderAt[0],
                  (unsigned long long)worstRenderAt[1], (unsigned long long)worstRenderAt[2] );
    ASSERT_EQ( 0, failures );
    // Scaling pin: linear, exactly n + 1 at n, 2n and 4n, for both sites.
    ASSERT_EQ( (uint64_t)76, worstDecodeAt[0] );
    ASSERT_EQ( (uint64_t)151, worstDecodeAt[1] );
    ASSERT_EQ( (uint64_t)301, worstDecodeAt[2] );
    ASSERT_EQ( (uint64_t)76, worstRenderAt[0] );
    ASSERT_EQ( (uint64_t)151, worstRenderAt[1] );
    ASSERT_EQ( (uint64_t)301, worstRenderAt[2] );
}

namespace
{

QString readRepoSource( const QString &relativePath )
{
    const QString path = repo_file_path( relativePath );
    if( path.isEmpty() ) return QString();
    QFile file( path );
    if( !file.open( QIODevice::ReadOnly | QIODevice::Text ) ) return QString();
    QTextStream stream( &file );
    return stream.readAll();
}

// r10 (sol r7 advisory A4): the C++ source with every comment removed, so a pinned binding must be in the code itself.
// r11 (luna r10c A1): C++ phase-2 backslash-newline splices (`\` + `\n` or `\r\n`) are folded before comment stripping,
// so a line comment continued with `\` cannot leave a commented-out binding visible on the next physical line.
// A block comment becomes one space plus the newlines it spanned (line structure such as "\nvoid MainWindow::" stays);
// a line comment is dropped up to its newline. String and character literals are copied as they are, escapes included,
// so a "//" or "/*" inside one is not a comment. A quote with no closing quote on its line is copied as one character.
QString stripCppComments( const QString &rawSrc )
{
    QString src;
    src.reserve( rawSrc.size() );
    for( int k = 0; k < rawSrc.size(); )
    {
        if( rawSrc.at( k ) == QLatin1Char( '\\' ) )
        {
            if( k + 1 < rawSrc.size() && rawSrc.at( k + 1 ) == QLatin1Char( '\n' ) )
            {
                k += 2;
                continue;
            }
            if( k + 2 < rawSrc.size() && rawSrc.at( k + 1 ) == QLatin1Char( '\r' ) && rawSrc.at( k + 2 ) == QLatin1Char( '\n' ) )
            {
                k += 3;
                continue;
            }
        }
        src += rawSrc.at( k );
        ++k;
    }
    QString out;
    out.reserve( src.size() );
    const int n = src.size();
    int i = 0;
    while( i < n )
    {
        const QChar c = src.at( i );
        const QChar next = i + 1 < n ? src.at( i + 1 ) : QChar();
        if( c == QLatin1Char( '/' ) && next == QLatin1Char( '/' ) )
        {
            while( i < n && src.at( i ) != QLatin1Char( '\n' ) ) ++i;
            continue;
        }
        if( c == QLatin1Char( '/' ) && next == QLatin1Char( '*' ) )
        {
            out += QLatin1Char( ' ' );
            i += 2;
            while( i < n && !( src.at( i ) == QLatin1Char( '*' ) && i + 1 < n && src.at( i + 1 ) == QLatin1Char( '/' ) ) )
            {
                if( src.at( i ) == QLatin1Char( '\n' ) ) out += QLatin1Char( '\n' );
                ++i;
            }
            i = i < n ? i + 2 : n;
            continue;
        }
        if( c == QLatin1Char( '"' ) || c == QLatin1Char( '\'' ) )
        {
            int j = i + 1;
            while( j < n && src.at( j ) != c && src.at( j ) != QLatin1Char( '\n' ) )
                j += src.at( j ) == QLatin1Char( '\\' ) && j + 1 < n ? 2 : 1;
            if( j < n && src.at( j ) == c )
            {
                out += src.mid( i, j + 1 - i );
                i = j + 1;
                continue;
            }
        }
        out += c;
        ++i;
    }
    return out;
}

// The pins that tie both bad-frame step sites of RenderFrameThread.cpp to BadFramePlaybackPolicy's one bound. Each
// failure is one typed line; an empty list means both sites take heldFrameStepBound (the decode worker directly, the
// draw path through nextBadFrameRedraw) and neither has a bound of its own.
QStringList redrawSitePinFailures( const QString &rawSrc )
{
    QStringList failures;
    if( rawSrc.isEmpty() ) return QStringList{ QStringLiteral( "source unreadable" ) };
    const QString src = stripCppComments( rawSrc );   // r10 A4: only code counts
    // Site 1, the decode worker (RenderFrameThread.cpp:2299-2309).
    if( src.count( QStringLiteral( "BadFramePlaybackPolicy::acquireHeldFrame(" ) ) != 1 )
        failures << QStringLiteral( "decode worker: not exactly one acquireHeldFrame call" );
    const int acq = src.indexOf( QStringLiteral( "BadFramePlaybackPolicy::acquireHeldFrame(" ) );
    const int acqEnd = acq < 0 ? -1 : src.indexOf( QStringLiteral( "slot.rawImage16SourceFrame" ), acq );
    if( acq < 0 || acqEnd < 0
        || !src.mid( acq, acqEnd - acq ).contains( QStringLiteral(
               "BadFramePlaybackPolicy::heldFrameStepBound( static_cast<uint64_t>( getMlvFrames( m_pMlvObject ) ) )" ) ) )
        failures << QStringLiteral( "decode worker: the bound is not heldFrameStepBound(getMlvFrames)" );
    // Site 2, the draw path (RenderFrameThread.cpp, the r1 A3 redraw before `goto bad_frame_redraw;`). r10 A4: the
    // window starts at the redraw's own code (`int64_t redrawSource`), not at its comment, which the strip removes.
    if( src.count( QStringLiteral( "goto bad_frame_redraw;" ) ) != 1 )
        failures << QStringLiteral( "draw path: not exactly one goto bad_frame_redraw" );
    if( src.count( QStringLiteral( "int64_t redrawSource" ) ) != 1 )
        failures << QStringLiteral( "draw path: not exactly one redrawSource declaration (the window anchor)" );
    const int jump = src.indexOf( QStringLiteral( "goto bad_frame_redraw;" ) );
    const int windowStart = jump < 0 ? -1 : src.lastIndexOf( QStringLiteral( "int64_t redrawSource" ), jump );
    const QString window = windowStart < 0 ? QString() : src.mid( windowStart, jump - windowStart );
    if( !window.contains( QStringLiteral( "BadFramePlaybackPolicy::nextBadFrameRedraw(" ) )
        || !window.contains( QStringLiteral( "&badFrameRedraws" ) )
        || !window.contains( QStringLiteral( "getMlvFrames( m_pMlvObject )" ) ) )
        failures << QStringLiteral( "draw path: the redraw does not go through nextBadFrameRedraw(&badFrameRedraws, "
                                    "getMlvFrames)" );
    // Neither site may carry a bound or a count of its own.
    const QStringList forbidden = { QStringLiteral( "badFrameRedraws <" ), QStringLiteral( "badFrameRedraws<" ),
                                    QStringLiteral( "badFrameRedraws >" ), QStringLiteral( "++badFrameRedraws" ),
                                    QStringLiteral( "badFrameRedraws++" ), QStringLiteral( "badFrameRedraws +=" ) };
    for( const QString &f : forbidden )
        if( src.contains( f ) ) failures << QStringLiteral( "own bound or count: `%1`" ).arg( f );
    return failures;
}

} // namespace

// r4 (CoS G7 a + the per-site mutation check): RenderFrameThread.cpp needs the GUI build (not in console_tests), so the
// two sites are pinned in its source text. The pin passes on the real file and FAILS on each single-site mutation,
// built in memory from the real file: the decode worker's bound replaced by 64; the draw path given its own
// `badFrameRedraws < 64`; the draw path calling a helper other than nextBadFrameRedraw. The header side is behavioural:
// R4_G7_DrawPathRedrawCrossesASpanLongerThan64 and R4_G7_RedrawBoundIsTheFrameCountAcrossASweep fail when
// nextBadFrameRedraw's bound is a fixed 64 (the r4 RED commit), and R3_A1 fails when heldFrameStepBound returns 64.
TEST(CorruptFrameResilience, R4_G7_BothRenderFrameThreadSitesTakeTheOneBound)
{
    const QString src = readRepoSource( QStringLiteral( "platform/qt/RenderFrameThread.cpp" ) );
    ASSERT_FALSE( src.isEmpty() );
    const QStringList real = redrawSitePinFailures( src );
    for( const QString &f : real ) std::fprintf( stderr, "R4 G7 pin (real source): %s\n", f.toLocal8Bit().constData() );
    ASSERT_EQ( 0, (int)real.size() );

    struct Mutation
    {
        const char *name;
        QString source;
    };
    std::vector<Mutation> mutations;
    {
        QString m = src;
        m.replace( QStringLiteral(
                       "BadFramePlaybackPolicy::heldFrameStepBound( static_cast<uint64_t>( getMlvFrames( m_pMlvObject ) ) ) );" ),
                   QStringLiteral( "64 );" ) );
        mutations.push_back( { "decode-worker-bound-64", m } );
    }
    {
        QString m = src;
        const int jump = m.indexOf( QStringLiteral( "goto bad_frame_redraw;" ) );
        if( jump >= 0 ) m.insert( jump, QStringLiteral( "if( badFrameRedraws < 64 ) " ) );
        mutations.push_back( { "draw-path-own-cap-64", m } );
    }
    {
        QString m = src;
        m.replace( QStringLiteral( "BadFramePlaybackPolicy::nextBadFrameRedraw(" ),
                   QStringLiteral( "BadFramePlaybackPolicy::nextBadFrameRedrawFixed64(" ) );
        mutations.push_back( { "draw-path-other-helper", m } );
    }
    // r10 (sol r7 advisory A4): a binding that survives only inside a comment is no binding. Each mutation keeps the
    // pinned text in a comment while the code loses it, so a pin that counts raw tokens still passes on it.
    {
        QString m = src;
        m.replace( QStringLiteral(
                       "BadFramePlaybackPolicy::heldFrameStepBound( static_cast<uint64_t>( getMlvFrames( m_pMlvObject ) ) ) );" ),
                   QStringLiteral( "64 /* BadFramePlaybackPolicy::heldFrameStepBound( static_cast<uint64_t>( getMlvFrames( "
                                   "m_pMlvObject ) ) ) */ );" ) );
        mutations.push_back( { "decode-worker-bound-only-in-block-comment", m } );
    }
    {
        QString m = src;
        m.replace( QStringLiteral( "BadFramePlaybackPolicy::nextBadFrameRedraw(" ),
                   QStringLiteral( "/* BadFramePlaybackPolicy::nextBadFrameRedraw( */ BadFramePlaybackPolicy::nextBadFrameRedrawFixed64(" ) );
        mutations.push_back( { "draw-path-helper-only-in-block-comment", m } );
    }
    {
        QString m = src;
        m.replace( QStringLiteral( "BadFramePlaybackPolicy::nextBadFrameRedraw(" ),
                   QStringLiteral( "BadFramePlaybackPolicy::nextBadFrameRedrawFixed64(" ) );
        const int jump = m.indexOf( QStringLiteral( "goto bad_frame_redraw;" ) );
        if( jump >= 0 )
            m.insert( jump, QStringLiteral( "// BadFramePlaybackPolicy::nextBadFrameRedraw( &badFrameRedraws, getMlvFrames( "
                                            "m_pMlvObject ) )\n            " ) );
        mutations.push_back( { "draw-path-helper-only-in-line-comment", m } );
    }
    int caught = 0;
    for( const Mutation &mutation : mutations )
    {
        const bool changed = mutation.source != src;
        const int n = (int)redrawSitePinFailures( mutation.source ).size();
        std::fprintf( stderr, "R4 G7 mutation %s: changed=%d pin_failures=%d\n", mutation.name, changed ? 1 : 0, n );
        if( changed && n > 0 ) ++caught;
    }
    ASSERT_EQ( (int)mutations.size(), caught );
}

// r10 (A4): stripCppComments against a token oracle. Each generated source is a sequence of tokens whose stripped form
// is known by construction (code and literals unchanged, a line comment to its newline, a block comment to one space
// plus its newlines), including literals that hold "//", "/*" and escaped quotes, and comments that hold quotes.
TEST(CorruptFrameResilience, R10_A4_StripCppCommentsMatchesATokenOracle)
{
    struct Token
    {
        const char *text;
        const char *stripped;
    };
    const Token pool[] = {
        { "x = f( a );", "x = f( a );" },
        { "\n", "\n" },
        { "a / b * c", "a / b * c" },
        { "\"a // b /* c */ \\\" d\"", "\"a // b /* c */ \\\" d\"" },
        { "'\"'", "'\"'" },
        { "'\\''", "'\\''" },
        { "'/'", "'/'" },
        { "// note 'x' \"y\" /* z\n", "\n" },
        { "/* a\n b // c ' \" */", " \n" },
        { "/**/", " " },
        { "/* one */", " " },
        { "/* x\n\n*/", " \n\n" },
    };
    const int poolSize = (int)( sizeof( pool ) / sizeof( pool[0] ) );
    uint32_t seed = 0x5eed1234u;
    const auto rnd = [&seed]( int bound ) {
        seed = seed * 1664525u + 1013904223u;
        return (int)( ( seed >> 8 ) % (uint32_t)bound );
    };
    int cases = 0, failed = 0;
    for( int t = 0; t < 3000; ++t )
    {
        QString in, expect;
        const int len = 1 + rnd( 14 );
        for( int k = 0; k < len; ++k )
        {
            const Token &tok = pool[rnd( poolSize )];
            in += QString::fromLatin1( tok.text );
            expect += QString::fromLatin1( tok.stripped );
        }
        ++cases;
        const QString got = stripCppComments( in );
        if( got != expect )
        {
            if( failed < 4 )
                std::fprintf( stderr, "R10 A4 strip mismatch:\n in=[%s]\n got=[%s]\n exp=[%s]\n", in.toLocal8Bit().constData(),
                              got.toLocal8Bit().constData(), expect.toLocal8Bit().constData() );
            ++failed;
        }
    }
    std::fprintf( stderr, "R10 A4 strip oracle cases=%d failed=%d\n", cases, failed );
    ASSERT_EQ( 3000, cases );
    ASSERT_EQ( 0, failed );
    // The real files strip without losing the pinned code.
    for( const char *rel : { "platform/qt/RenderFrameThread.cpp", "platform/qt/MainWindow.cpp" } )
    {
        const QString raw = readRepoSource( QString::fromLatin1( rel ) );
        ASSERT_FALSE( raw.isEmpty() );
        const QString code = stripCppComments( raw );
        ASSERT_EQ( (int)raw.count( QLatin1Char( '\n' ) ), (int)code.count( QLatin1Char( '\n' ) ) );
    }
}

// ---- r5 (luna adversary r5b-ad18d99b A1): the bad-frame indicator never replaces another status-bar notice. ----------

namespace
{

using BadFramePlaybackPolicy::StatusBarAction;

// The bar belongs to the indicator when it is empty or shows the indicator's own last text.
bool barIsFreeForIndicator( const QString &current, const QString &own )
{
    return current.isEmpty() || ( !own.isEmpty() && current == own );
}

// Property violations of one statusBarAction decision; empty = the decision keeps the indicator's promise.
QStringList statusActionViolations( const QString &current, const QString &own, const QString &next )
{
    QStringList v;
    const StatusBarAction a = BadFramePlaybackPolicy::statusBarAction( current, own, next );
    const bool free = barIsFreeForIndicator( current, own );
    // P1: never write over another notice (show or clear) while it is on screen.
    if( a != StatusBarAction::Leave && !free ) v << QStringLiteral( "P1 wrote over another notice" );
    // P2: the indicator's text is on screen whenever the bar is free and it has something to say.
    if( !next.isEmpty() && free && current != next && a != StatusBarAction::Show ) v << QStringLiteral( "P2 not shown on a free bar" );
    // P3: a clear removes only the indicator's own text.
    if( a == StatusBarAction::Clear && ( own.isEmpty() || current != own ) ) v << QStringLiteral( "P3 cleared a text it does not own" );
    // P4: nothing to say never shows; something to say never clears.
    if( next.isEmpty() && a == StatusBarAction::Show ) v << QStringLiteral( "P4 showed an empty text" );
    if( !next.isEmpty() && a == StatusBarAction::Clear ) v << QStringLiteral( "P4 cleared while it has text" );
    // P5: when its own text goes away while it is on screen, it is cleared.
    if( next.isEmpty() && !own.isEmpty() && current == own && a != StatusBarAction::Clear ) v << QStringLiteral( "P5 own text left behind" );
    return v;
}

// A status bar on a fake millisecond clock: QStatusBar::showMessage( text, timeoutMs ) semantics (0 = until replaced).
struct FakeStatusBar
{
    QString message;
    int64_t expiresAtMs = -1;   // -1: never
    void show( const QString &text, int64_t nowMs, int64_t timeoutMs )
    {
        message = text;
        expiresAtMs = timeoutMs > 0 ? nowMs + timeoutMs : -1;
    }
    void clear() { message.clear(); expiresAtMs = -1; }
    void tick( int64_t nowMs )
    {
        if( expiresAtMs >= 0 && nowMs >= expiresAtMs ) clear();
    }
};

// refreshBadFrameIndicators' status-bar handling (MainWindow.cpp), every site through statusBarAction: the unchanged
// state re-offers the indicator's own text, a changed text is offered once and then becomes the indicator's own.
void applyIndicator( FakeStatusBar &bar, QString &own, const QString &next, int64_t nowMs )
{
    switch( BadFramePlaybackPolicy::statusBarAction( bar.message, own, next ) )
    {
    case StatusBarAction::Show: bar.show( next, nowMs, 0 ); break;
    case StatusBarAction::Clear: bar.clear(); break;
    case StatusBarAction::Leave: break;
    }
    own = next;
}

} // namespace

// Every (bar text, own text, wanted text) triple over the indicator's texts and two foreign notices, against the
// properties above (the oracle states the promise, not the implementation). RED on the r5 RED commit: a changed text
// is shown over a foreign notice (P1) for every such triple.
TEST(CorruptFrameResilience, R5_A1_StatusBarActionKeepsTheIndicatorsPromiseOverEveryTriple)
{
    const QStringList texts = {
        QString(),
        QStringLiteral( "Skipped 1 bad frame" ),
        QStringLiteral( "Skipped 2 bad frames" ),
        QStringLiteral( "Skipped 1 bad frame | Cut 2-5 of 10" ),
        QStringLiteral( "Cut 2-5 of 10" ),
        QStringLiteral( "Audio muted while playback runs slower than real time" ),
        QStringLiteral( "GPU device lost: preview fell back to the CPU" ),
    };
    int triples = 0;
    int violations = 0;
    for( const QString &current : texts )
        for( const QString &own : texts )
            for( const QString &next : texts )
            {
                ++triples;
                const QStringList v = statusActionViolations( current, own, next );
                if( !v.isEmpty() && violations < 12 )
                    std::fprintf( stderr, "R5 A1 triple current='%s' own='%s' next='%s': %s\n", current.toLocal8Bit().constData(),
                                  own.toLocal8Bit().constData(), next.toLocal8Bit().constData(),
                                  v.join( QStringLiteral( "; " ) ).toLocal8Bit().constData() );
                violations += v.isEmpty() ? 0 : 1;
            }
    std::fprintf( stderr, "R5 A1 triples=%d violations=%d\n", triples, violations );
    ASSERT_EQ( 343, triples );
    ASSERT_EQ( 0, violations );
}

// The luna A1 input on a fake clock: a foreign notice (the conform audio-muted notice is 4000 ms; 0 = a notice that
// stays, as the GPU device-loss notice does) is on the bar at t=0, frames arrive every 40 ms, and the first bad frame
// is detected at time B. Swept: B over 0..6000 ms in 25 ms steps against notice lengths 0, 40, 1000, 3990, 4000,
// 4010 and 6000 ms (241 x 7 = 1687 points). Invariants: the notice stays on screen for its whole length (never
// replaced by the indicator), and the indicator is on screen at the first frame at or after both the notice's expiry
// and B. RED on the r5 RED commit at every point with B before the notice's expiry.
TEST(CorruptFrameResilience, R5_A1_ForeignNoticeOutlivesTheIndicatorAcrossASweep)
{
    const QString notice = QStringLiteral( "Audio muted while playback runs slower than real time" );
    const QString bad = BadFramePlaybackPolicy::combinedStatusText( 1, 1, 100, 100 );
    ASSERT_TRUE( bad == QStringLiteral( "Skipped 1 bad frame" ) );   // minitest prints no QString (r6: r5 never compiled it)
    const int64_t noticeLengths[] = { 0, 40, 1000, 3990, 4000, 4010, 6000 };
    const int64_t frameMs = 40;
    const int64_t endMs = 12000;
    int points = 0;
    int failed = 0;
    for( int64_t noticeMs : noticeLengths )
    {
        for( int64_t detectAt = 0; detectAt <= 6000; detectAt += 25 )
        {
            ++points;
            FakeStatusBar bar;
            bar.show( notice, 0, noticeMs );
            QString own;
            bool replacedEarly = false;
            int64_t shownAt = -1;
            for( int64_t t = 0; t <= endMs; t += frameMs )
            {
                bar.tick( t );
                applyIndicator( bar, own, t >= detectAt ? bad : QString(), t );
                const bool noticeDue = noticeMs == 0 || t < noticeMs;
                if( noticeDue && bar.message != notice ) replacedEarly = true;
                if( shownAt < 0 && bar.message == bad ) shownAt = t;
            }
            // The first frame at or after max(notice expiry, B); a notice that stays means the indicator waits.
            int64_t expectAt = -1;
            if( noticeMs > 0 )
            {
                const int64_t from = std::max( noticeMs, detectAt );
                expectAt = ( ( from + frameMs - 1 ) / frameMs ) * frameMs;
            }
            const bool ok = !replacedEarly && shownAt == expectAt;
            if( !ok && failed < 8 )
                std::fprintf( stderr, "R5 A1 sweep notice=%lldms detect=%lldms replaced_early=%d shown_at=%lld expected=%lld\n",
                              (long long)noticeMs, (long long)detectAt, replacedEarly ? 1 : 0, (long long)shownAt,
                              (long long)expectAt );
            failed += ok ? 0 : 1;
        }
    }
    std::fprintf( stderr, "R5 A1 sweep points=%d failed=%d\n", points, failed );
    ASSERT_EQ( 1687, points );
    ASSERT_EQ( 0, failed );
}

// CLIP-RECOVERY-ZERO-BYTE-AND-DUALISO-1 R12: the player's log says when the open skipped empty companion files, also when
// the walk found no other damage. MainWindow.cpp needs the GUI build, so the event is pinned in its source text; the older
// fields keep their order.
TEST(CorruptFrameResilience, PlayerLogNamesEmptyCompanionFiles)
{
    const QString src = stripCppComments( readRepoSource( QStringLiteral( "platform/qt/MainWindow.cpp" ) ) ).simplified();
    const int event = src.indexOf( QStringLiteral( "\"clip.index_damage\"" ) );
    ASSERT_TRUE( event >= 0 );
    const int condition = src.lastIndexOf( QStringLiteral( "if( " ), event );
    ASSERT_TRUE( condition >= 0 );
    ASSERT_TRUE( src.mid( condition, event - condition ).contains( QStringLiteral( "|| m_pMlvObject->index_empty_chunks > 0 )" ) ) );
    const QString call = src.mid( event, src.indexOf( QLatin1Char( ';' ), event ) - event );
    ASSERT_TRUE( call.contains( QStringLiteral( "\"regions=%1 placeholders=%2 frames=%3 empty_chunks=%4\"" ) ) );
    ASSERT_TRUE( call.contains( QStringLiteral(
        ".arg( m_pMlvObject->index_damage_regions ) .arg( m_pMlvObject->index_placeholder_frames ) "
        ".arg( static_cast<qulonglong>( getMlvFrames( m_pMlvObject ) ) ) .arg( m_pMlvObject->index_empty_chunks )" ) ) );
}

namespace
{

// refreshBadFrameIndicators' body in MainWindow.cpp (to the next MainWindow member definition).
QString refreshBadFrameIndicatorsBody( const QString &src )
{
    const int start = src.indexOf( QStringLiteral( "void MainWindow::refreshBadFrameIndicators(" ) );
    if( start < 0 ) return QString();
    const int end = src.indexOf( QStringLiteral( "\nvoid MainWindow::" ), start + 1 );
    return end < 0 ? QString() : src.mid( start, end - start );
}

// Every status-bar write of the indicator goes through ONE statusBarAction decision: one show and one clear, both
// inside the switch over statusBarAction, and no ad-hoc currentMessage() comparison of its own anywhere else.
QStringList indicatorStatusPinFailures( const QString &src )
{
    QStringList failures;
    const QString body = refreshBadFrameIndicatorsBody( stripCppComments( src ) );   // r10 A4: only code counts
    if( body.isEmpty() ) return QStringList{ QStringLiteral( "refreshBadFrameIndicators not found" ) };
    const QString decide = QStringLiteral( "BadFramePlaybackPolicy::statusBarAction( statusBar()->currentMessage(), m_badFrameStatusText," );
    if( body.count( QStringLiteral( "statusBarAction(" ) ) != 1 || body.count( decide ) != 1 )
        failures << QStringLiteral( "not exactly one statusBarAction( currentMessage, m_badFrameStatusText, ... ) decision" );
    const int at = body.indexOf( decide );
    const int switchEnd = at < 0 ? -1 : body.indexOf( QStringLiteral( "};" ), at );
    if( body.count( QStringLiteral( "showMessage(" ) ) != 1 || body.count( QStringLiteral( "clearMessage(" ) ) != 1 )
        failures << QStringLiteral( "not exactly one showMessage and one clearMessage" );
    for( const QString &write : { QStringLiteral( "showMessage(" ), QStringLiteral( "clearMessage(" ) } )
    {
        const int w = body.indexOf( write );
        if( w < 0 || at < 0 || switchEnd < 0 || w < at || w > switchEnd )
            failures << QStringLiteral( "`%1` is outside the statusBarAction switch" ).arg( write );
    }
    if( body.count( QStringLiteral( "currentMessage()" ) ) != 1 )
        failures << QStringLiteral( "a currentMessage() read outside the one decision" );
    if( body.count( QStringLiteral( "applyIndicatorStatus(" ) ) != 3 )
        failures << QStringLiteral( "not exactly three applyIndicatorStatus calls (clip closed, reshow, changed text)" );
    return failures;
}

} // namespace

// MainWindow.cpp needs the GUI build (not in console_tests), so the decision's use is pinned in its source text: the
// pin passes on the real file and FAILS on each single mutation built in memory from it (a direct show of the new
// text after the decision, the luna A1 shape; the decision bypassed by a helper of another name; the reshow gated on
// its own currentMessage() test again). RED on the r5 RED commit: refreshBadFrameIndicators had two shows and two
// clears of its own and no statusBarAction call.
TEST(CorruptFrameResilience, R5_A1_EveryIndicatorStatusWriteGoesThroughStatusBarAction)
{
    const QString src = readRepoSource( QStringLiteral( "platform/qt/MainWindow.cpp" ) );
    ASSERT_FALSE( src.isEmpty() );
    const QStringList real = indicatorStatusPinFailures( src );
    for( const QString &f : real ) std::fprintf( stderr, "R5 A1 pin (real source): %s\n", f.toLocal8Bit().constData() );
    ASSERT_EQ( 0, (int)real.size() );

    struct Mutation
    {
        const char *name;
        QString source;
    };
    std::vector<Mutation> mutations;
    {
        QString m = src;
        const int body = m.indexOf( QStringLiteral( "void MainWindow::refreshBadFrameIndicators(" ) );
        const int own = body < 0 ? -1 : m.indexOf( QStringLiteral( "m_badFrameStatusText = text;" ), body );
        if( own >= 0 ) m.insert( own, QStringLiteral( "statusBar()->showMessage( text, 0 ); " ) );
        mutations.push_back( { "direct-show-of-new-text", m } );
    }
    {
        QString m = src;
        m.replace( QStringLiteral( "BadFramePlaybackPolicy::statusBarAction(" ), QStringLiteral( "BadFramePlaybackPolicy::statusBarActionAlwaysShow(" ) );
        mutations.push_back( { "decision-bypassed", m } );
    }
    {
        QString m = src;
        const int body = m.indexOf( QStringLiteral( "void MainWindow::refreshBadFrameIndicators(" ) );
        const int reshow = body < 0 ? -1 : m.indexOf( QStringLiteral( "applyIndicatorStatus( m_badFrameStatusText );" ), body );
        if( reshow >= 0 ) m.insert( reshow, QStringLiteral( "if( statusBar()->currentMessage().isEmpty() ) " ) );
        mutations.push_back( { "reshow-own-test", m } );
    }
    // r10 (sol r7 advisory A4, sibling site): the reshow call left only inside a block comment, and the decision's
    // show left only inside a line comment, keep every raw count while the code loses the call.
    {
        QString m = src;
        const int body = m.indexOf( QStringLiteral( "void MainWindow::refreshBadFrameIndicators(" ) );
        const int reshow = body < 0 ? -1 : m.indexOf( QStringLiteral( "applyIndicatorStatus( m_badFrameStatusText );" ), body );
        if( reshow >= 0 )
            m.replace( reshow, QStringLiteral( "applyIndicatorStatus( m_badFrameStatusText );" ).size(),
                       QStringLiteral( "/* applyIndicatorStatus( m_badFrameStatusText ); */" ) );
        mutations.push_back( { "reshow-only-in-block-comment", m } );
    }
    {
        QString m = src;
        const int body = m.indexOf( QStringLiteral( "void MainWindow::refreshBadFrameIndicators(" ) );
        const int show = body < 0 ? -1 : m.indexOf( QStringLiteral( "showMessage(" ), body );
        if( show >= 0 ) m.insert( show, QStringLiteral( "showMessageAlways(\n// " ) );
        mutations.push_back( { "show-only-in-line-comment", m } );
    }
    // r11 (luna r10c A1): a line comment continued with backslash-newline hides the binding on the next physical line.
    {
        QString m = src;
        const int body = m.indexOf( QStringLiteral( "void MainWindow::refreshBadFrameIndicators(" ) );
        const int show = body < 0 ? -1 : m.indexOf( QStringLiteral( "showMessage(" ), body );
        if( show >= 0 ) m.insert( show, QStringLiteral( "// spliced \\\n" ) );
        mutations.push_back( { "show-hidden-by-spliced-line-comment", m } );
    }
    int caught = 0;
    for( const Mutation &mutation : mutations )
    {
        const bool changed = mutation.source != src;
        const int n = (int)indicatorStatusPinFailures( mutation.source ).size();
        std::fprintf( stderr, "R5 A1 mutation %s: changed=%d pin_failures=%d\n", mutation.name, changed ? 1 : 0, n );
        if( changed && n > 0 ) ++caught;
    }
    ASSERT_EQ( (int)mutations.size(), caught );
}
