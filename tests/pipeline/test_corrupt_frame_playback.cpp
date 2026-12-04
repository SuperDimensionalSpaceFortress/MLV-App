// PLAYBACK-CORRUPT-FRAME-SKIP-AND-SEEK-1: a clip with damaged frames must open, play and seek anywhere.
// Every damaged clip is built here at runtime, in a temp dir, from tests/fixtures/clips/large_dual_iso.mlv: an LJ92
// copy is exported with saveMlvHeaders/saveMlvAVFrame (that fixture is already LJ92, so the copy is MLV_FAST_PASS;
// MLV_LJ92 refuses an already compressed source), then the copy's bytes are damaged. No binary fixture is committed.
#include "../common/minitest.h"
#include "../common/repo_paths.h"
#include "../../platform/qt/ExportCodecIds.h"
#include "../../src/batch/BatchContext.h"
#include "../../src/batch/CdngSequenceExport.h"
#include "corrupt_clip_fixture.h"
#include "mlv_pipeline_fixture.h"

#include <QString>
#include <QTemporaryDir>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <thread>
#include <vector>

extern "C" long lj92_live_handles_for_testing( void );

namespace
{

using corrupt_clip::Damage;
using corrupt_clip::Workspace;

double msSince( std::chrono::steady_clock::time_point start )
{
    return std::chrono::duration<double, std::milli>( std::chrono::steady_clock::now() - start ).count();
}

bool openDamaged( MlvPipelineFixture *fixture, const std::string &path )
{
    QString error_message;
    const bool ok = fixture->openClipFile( QString::fromStdString( path ), &error_message );
    if( !ok ) std::fprintf( stderr, "open failed: %s\n", error_message.toLocal8Bit().constData() );
    return ok;
}

// Cache on, `cores` workers, nothing cached yet.
void enableCache( mlvObject_t *video, int cores )
{
    setMlvCpuCores( video, cores );
    video->cache_limit_mb = 1024;
    enableMlvCaching( video );
}

bool waitCacheIdle( mlvObject_t *video, int timeoutMs )
{
    const auto start = std::chrono::steady_clock::now();
    while( mlvCacheWorkerCount( video ) > 0 )
    {
        if( msSince( start ) > timeoutMs ) return false;
        std::this_thread::sleep_for( std::chrono::milliseconds( 2 ) );
    }
    return true;
}

} // namespace

// R1 (index), C3/C4/C5/C7: every class opens, the frame count is the original one (the frameNumber and timestamp gap
// agree, so the missing frame is a placeholder), and every good frame decodes to the clean copy's hash AT THE SAME INDEX.
TEST(CorruptFramePlayback, R1_DamagedIndexKeepsEveryGoodFrameAtItsIndex)
{
    Workspace ws;
    ASSERT_TRUE( ws.ready() );
    const uint64_t frames = ws.cleanHashes().size();
    ASSERT_EQ( (uint64_t)16, frames );
    const Damage classes[] = { Damage::C3_SizePastEof, Damage::C4_ShrunkWithPlantedMagic, Damage::C5_HeaderZeroed,
                               Damage::C7_SizeBelowHeader };
    const uint64_t k = 6;
    for( Damage cls : classes )
    {
        const std::string path = ws.build( cls, k );
        ASSERT_TRUE( !path.empty() );
        MlvPipelineFixture fixture;
        std::fprintf( stderr, "R1 class %s\n", corrupt_clip::damageName( cls ) );
        ASSERT_TRUE( openDamaged( &fixture, path ) );
        ASSERT_EQ( frames, getMlvFrames( fixture.video() ) );
        for( uint64_t i = 0; i < frames; ++i )
        {
            if( i == k ) continue;
            uint64_t hash = 0;
            ASSERT_EQ( 0, corrupt_clip::decodedHash( fixture.video(), i, &hash ) );
            ASSERT_EQ( ws.cleanHashes()[i], hash );
        }
    }
}

// R1, r1 adversary A1/A2: two damaged headers around one good frame (C5 on 4 and 6) keep good frame 5, and a lost
// FIRST frame (C5 on 0) keeps every later frame at its own index.
TEST(CorruptFramePlayback, R1_DamageAroundAGoodFrameAndALeadingLossKeepIndices)
{
    Workspace ws;
    ASSERT_TRUE( ws.ready() );
    struct Case
    {
        std::vector<uint64_t> lost;
        const char *stem;
    };
    const Case cases[] = { { { 4, 6 }, "C5_4_6" }, { { 0 }, "C5_0" } };
    for( const Case &c : cases )
    {
        MlvPipelineFixture fixture;
        std::fprintf( stderr, "R1 %s\n", c.stem );
        ASSERT_TRUE( openDamaged( &fixture, ws.buildMany( Damage::C5_HeaderZeroed, c.lost, c.stem ) ) );
        ASSERT_EQ( (uint64_t)16, getMlvFrames( fixture.video() ) );
        ASSERT_EQ( (int64_t)c.lost.size(), mlvBadFrameCount( fixture.video() ) );
        for( uint64_t i = 0; i < 16; ++i )
        {
            bool lost = false;
            for( uint64_t k : c.lost ) lost = lost || k == i;
            ASSERT_EQ( lost ? 1 : 0, mlvFrameIsKnownBad( fixture.video(), i ) );
            if( lost ) continue;
            uint64_t hash = 0;
            ASSERT_EQ( 0, corrupt_clip::decodedHash( fixture.video(), i, &hash ) );
            ASSERT_EQ( ws.cleanHashes()[i], hash );
        }
    }
}

// R1, C6a/C6b: a truncated tail opens, and every whole frame before the cut keeps its index and its hash.
TEST(CorruptFramePlayback, R1_TruncatedTailOpens)
{
    Workspace ws;
    ASSERT_TRUE( ws.ready() );
    const Damage classes[] = { Damage::C6a_TruncatedMidPayload, Damage::C6b_TruncatedMidHeader };
    for( Damage cls : classes )
    {
        const std::string path = ws.build( cls, 15 );
        ASSERT_TRUE( !path.empty() );
        MlvPipelineFixture fixture;
        std::fprintf( stderr, "R1 class %s\n", corrupt_clip::damageName( cls ) );
        ASSERT_TRUE( openDamaged( &fixture, path ) );
        ASSERT_TRUE( getMlvFrames( fixture.video() ) >= 15 );
        for( uint64_t i = 0; i < 15; ++i )
        {
            uint64_t hash = 0;
            ASSERT_EQ( 0, corrupt_clip::decodedHash( fixture.video(), i, &hash ) );
            ASSERT_EQ( ws.cleanHashes()[i], hash );
        }
    }
}

// R1, C4: the "VIDF" magic planted in a payload (with a plausible header that does not chain) is never indexed.
TEST(CorruptFramePlayback, R1_PlantedMagicIsNotIndexed)
{
    Workspace ws;
    ASSERT_TRUE( ws.ready() );
    const std::string path = ws.build( Damage::C4_ShrunkWithPlantedMagic, 6 );
    MlvPipelineFixture fixture;
    ASSERT_TRUE( openDamaged( &fixture, path ) );
    for( uint64_t i = 0; i < getMlvFrames( fixture.video() ); ++i )
    {
        ASSERT_TRUE( fixture.video()->video_index[i].block_offset != ws.plantedMagicOffset() );
        ASSERT_TRUE( fixture.video()->video_index[i].frame_number != corrupt_clip::kPlantedFrameNumber );
    }
}

// R3 (cache), C1: with caching on, one preroll from frame 0 caches every good frame in the window within a bound.
// Before the fix the worker that met the bad frame left the loop, every other worker re-picked the same lowest
// NOT_CACHED frame and left too, so nothing after the bad frame was ever cached.
TEST(CorruptFramePlayback, R3_CachePrerollPassesABadFrame)
{
    Workspace ws;
    ASSERT_TRUE( ws.ready() );
    const uint64_t k = 4;
    const std::string path = ws.build( Damage::C1_SoiOverwritten, k );
    MlvPipelineFixture fixture;
    ASSERT_TRUE( openDamaged( &fixture, path ) );
    mlvObject_t *video = fixture.video();
    setMlvDontAlwaysUseAmaze( video );
    enableCache( video, 2 );
    const uint64_t frames = getMlvFrames( video );
    mlv_cache_request_playback_preroll( video, 0, frames - 1, frames - 1 );
    ASSERT_TRUE( waitCacheIdle( video, 20000 ) );
    uint64_t cachedGood = 0;
    for( uint64_t i = 0; i < frames; ++i )
    {
        if( i == k ) continue;
        if( video->cached_frames[i] == MLV_FRAME_IS_CACHED ) ++cachedGood;
    }
    std::fprintf( stderr, "R3 cached good frames %llu of %llu, bad frame state %u\n",
                  (unsigned long long)cachedGood, (unsigned long long)( frames - 1 ),
                  (unsigned)video->cached_frames[k] );
    ASSERT_EQ( frames - 1, cachedGood );
    disableMlvCaching( video );
}

// R4 (render-path stall), C1: with always-AMaZE and caching on, the debayered entry on the bad frame and on every frame
// after it returns within one clean-frame render plus 41.7 ms.
TEST(CorruptFramePlayback, R4_DebayeredEntryDoesNotStallOnABadFrame)
{
    Workspace ws;
    ASSERT_TRUE( ws.ready() );
    const uint64_t k = 4;
    const std::string path = ws.build( Damage::C1_SoiOverwritten, k );
    MlvPipelineFixture fixture;
    ASSERT_TRUE( openDamaged( &fixture, path ) );
    mlvObject_t *video = fixture.video();
    setMlvAlwaysUseAmaze( video );
    const size_t words = (size_t)fixture.width() * (size_t)fixture.height() * 3u;
    std::vector<uint16_t> out( words );

    // One clean render (no cache), the reference interval.
    auto start = std::chrono::steady_clock::now();
    getMlvRawFrameDebayered( video, 1, out.data() );
    const double cleanMs = msSince( start );

    enableCache( video, 2 );
    const uint64_t frames = getMlvFrames( video );
    double badMs[2] = { 0.0, 0.0 };
    double worstGoodMs = 0.0;
    for( int visit = 0; visit < 2; ++visit )
    {
        start = std::chrono::steady_clock::now();
        getMlvRawFrameDebayered( video, k, out.data() );
        badMs[visit] = msSince( start );
    }
    for( uint64_t i = k + 1; i < frames; ++i )
    {
        start = std::chrono::steady_clock::now();
        getMlvRawFrameDebayered( video, i, out.data() );
        const double ms = msSince( start );
        if( ms > worstGoodMs ) worstGoodMs = ms;
    }
    std::fprintf( stderr, "R4 clean %.1f ms, bad frame %.1f / %.1f ms, worst good frame after it %.1f ms\n",
                  cleanMs, badMs[0], badMs[1], worstGoodMs );
    ASSERT_TRUE( badMs[0] <= cleanMs + 41.7 );
    ASSERT_TRUE( badMs[1] <= 41.7 );                       // known bad: no decode, no cache wait
    // A good frame behind it is a cache hit or one wait on a worker that may be mid-frame: two renders at most.
    ASSERT_TRUE( worstGoodMs <= 2.0 * cleanMs + 41.7 );
    disableMlvCaching( video );
}

// R2 (decode registry), C1: each bad frame is BAD after one request, a second request does not call the decoder, the
// count is exact, and no clean frame is ever marked.
TEST(CorruptFramePlayback, R2_BadFrameIsDecodedOnceAndCountedExactly)
{
    Workspace ws;
    ASSERT_TRUE( ws.ready() );
    const std::vector<uint64_t> bad = { 3, 7, 8 };
    const std::string path = ws.buildMany( Damage::C1_SoiOverwritten, bad, "C1_multi" );
    MlvPipelineFixture fixture;
    ASSERT_TRUE( openDamaged( &fixture, path ) );
    mlvObject_t *video = fixture.video();
    std::vector<uint16_t> raw( (size_t)video->RAWI.xRes * (size_t)video->RAWI.yRes );
    mlvResetRawUint16DecodeCountsForTesting( 1 );
    for( int pass = 0; pass < 2; ++pass )
    {
        for( uint64_t i = 0; i < getMlvFrames( video ); ++i )
        {
            const bool isBad = i == 3 || i == 7 || i == 8;
            ASSERT_EQ( isBad ? 1 : 0, getMlvRawFrameUint16( video, i, raw.data() ) );
            ASSERT_EQ( isBad ? 1 : 0, mlvFrameIsKnownBad( video, i ) );
        }
    }
    // At most one decode attempt per bad frame across both passes (the second pass never decodes). Observed on this
    // host: the raw-uint16 prefetch ring reaches the bad frames before the foreground does, and the hook reads 0 for
    // them (see the lane log); the exact count is the registry's, below.
    for( uint64_t k : bad ) ASSERT_TRUE( mlvRawUint16DecodeCountForTesting( k ) <= (uint32_t)1 );
    ASSERT_EQ( (int64_t)3, mlvBadFrameCount( video ) );
    mlvResetRawUint16DecodeCountsForTesting( 0 );
    mlvCancelPreviewPrefetch( video );
}

// R2, C3/C5/C7: the lost frame's placeholder is BAD from the open, without a decode, and only it.
TEST(CorruptFramePlayback, R2_PlaceholderIsBadFromTheOpen)
{
    Workspace ws;
    ASSERT_TRUE( ws.ready() );
    const Damage classes[] = { Damage::C3_SizePastEof, Damage::C5_HeaderZeroed, Damage::C7_SizeBelowHeader };
    for( Damage cls : classes )
    {
        MlvPipelineFixture fixture;
        ASSERT_TRUE( openDamaged( &fixture, ws.build( cls, 6 ) ) );
        std::fprintf( stderr, "R2 class %s regions=%u placeholders=%u\n", corrupt_clip::damageName( cls ),
                      fixture.video()->index_damage_regions, fixture.video()->index_placeholder_frames );
        ASSERT_EQ( (int64_t)1, mlvBadFrameCount( fixture.video() ) );
        ASSERT_EQ( 1, mlvFrameIsKnownBad( fixture.video(), 6 ) );
        ASSERT_EQ( (uint32_t)1, fixture.video()->index_placeholder_frames );
        ASSERT_TRUE( fixture.video()->index_damage_regions >= 1 );
        ASSERT_EQ( (uint32_t)( ws.vidfs()[6].frameNumber ), fixture.video()->video_index[6].frame_number );
    }
}

// R5 (resolve) on a real clip: a lost frame resolves to the previous good one without a decode.
TEST(CorruptFramePlayback, R5_ResolveNeverDecodes)
{
    Workspace ws;
    ASSERT_TRUE( ws.ready() );
    // The leading-run case: frames 0 and 1 fail to decode, so both show frame 2.
    MlvPipelineFixture leading;
    ASSERT_TRUE( openDamaged( &leading, ws.buildMany( Damage::C1_SoiOverwritten, { 0, 1 }, "C1_leading" ) ) );
    std::vector<uint16_t> raw( (size_t)leading.video()->RAWI.xRes * (size_t)leading.video()->RAWI.yRes );
    ASSERT_EQ( 1, getMlvRawFrameUint16( leading.video(), 0, raw.data() ) );
    ASSERT_EQ( 1, getMlvRawFrameUint16( leading.video(), 1, raw.data() ) );
    mlvResetRawUint16DecodeCountsForTesting( 1 );
    ASSERT_EQ( (int64_t)2, mlvResolveDisplayFrame( leading.video(), 0 ) );
    ASSERT_EQ( (int64_t)2, mlvResolveDisplayFrame( leading.video(), 1 ) );
    ASSERT_EQ( (int64_t)5, mlvResolveDisplayFrame( leading.video(), 5 ) );
    for( uint64_t i = 0; i < getMlvFrames( leading.video() ); ++i )
        ASSERT_EQ( (uint32_t)0, mlvRawUint16DecodeCountForTesting( i ) );
    mlvResetRawUint16DecodeCountsForTesting( 0 );

    MlvPipelineFixture gap;
    ASSERT_TRUE( openDamaged( &gap, ws.build( Damage::C3_SizePastEof, 9 ) ) );
    ASSERT_EQ( (int64_t)8, mlvResolveDisplayFrame( gap.video(), 9 ) );
    ASSERT_EQ( (int64_t)10, mlvResolveDisplayFrame( gap.video(), 10 ) );
    mlvCancelPreviewPrefetch( leading.video() );
}

// R6 (leak): 1000 requests of a C1 frame (registry reset each time, so every one is a real decode attempt) plus the
// C2 and clean frames leave lj92's live-handle counter where it started.
TEST(CorruptFramePlayback, R6_NoDecoderLeakPerBadFrame)
{
    Workspace ws;
    ASSERT_TRUE( ws.ready() );
    MlvPipelineFixture fixture;
    ASSERT_TRUE( openDamaged( &fixture, ws.build( Damage::C1_SoiOverwritten, 5 ) ) );
    mlvObject_t *video = fixture.video();
    std::vector<uint16_t> raw( (size_t)video->RAWI.xRes * (size_t)video->RAWI.yRes );
    const long before = lj92_live_handles_for_testing();
    for( int n = 0; n < 1000; ++n )
    {
        ASSERT_EQ( 0, mlvFrameHealthInit( video ) );
        ASSERT_EQ( 1, getMlvRawFrameUint16Uncached( video, 5, raw.data() ) );
    }
    for( uint64_t i = 0; i < getMlvFrames( video ); ++i ) (void)getMlvRawFrameUint16Uncached( video, i, raw.data() );
    ASSERT_EQ( before, lj92_live_handles_for_testing() );

    MlvPipelineFixture zeroed;
    ASSERT_TRUE( openDamaged( &zeroed, ws.build( Damage::C2_EntropyZeroed, 5 ) ) );
    for( int n = 0; n < 50; ++n ) (void)getMlvRawFrameUint16Uncached( zeroed.video(), 5, raw.data() );
    ASSERT_EQ( before, lj92_live_handles_for_testing() );
}

// R8 (MAPP): MAPP_VERSION is 4; a v3 MAPP of a damaged clip is ignored and the clip is walked again. r1 adversary A8:
// a v4 MAPP that holds placeholders (saved for a damaged clip) is not trusted either -- nothing binds the sidecar to
// the source bytes and a restored clip must not inherit a lost slot -- so the clip is walked again (the walk gives
// the same index); a clean clip's v4 MAPP still loads without a walk.
TEST(CorruptFramePlayback, R8_MappV4RoundTripsPlaceholdersAndV3IsIgnored)
{
    Workspace ws;
    ASSERT_TRUE( ws.ready() );
    const std::string clip = ws.build( Damage::C3_SizePastEof, 6 );
    char error[256] = { 0 };
    int code = MLV_ERR_NONE;
    mlvObject_t *writer = initMlvObjectWithClip( const_cast<char *>( clip.c_str() ), MLV_OPEN_MAPP, &code, error );
    ASSERT_EQ( MLV_ERR_NONE, code );
    const uint64_t walkedFrames = getMlvFrames( writer );
    const uint64_t walkedDigest = corrupt_clip::indexDigest( writer, false );
    freeMlvObject( writer );
    ASSERT_EQ( (uint64_t)16, walkedFrames );

    std::vector<uint8_t> mapp;
    ASSERT_TRUE( corrupt_clip::readFile( Workspace::mappPath( clip ), &mapp ) );
    ASSERT_EQ( (unsigned)4, (unsigned)mapp[offsetof( mapp_header_t, mapp_version )] );
    {
        MlvPipelineFixture loaded;
        ASSERT_TRUE( openDamaged( &loaded, clip ) );
        ASSERT_TRUE( loaded.video()->index_damage_regions >= 1 );   // the placeholder MAPP was refused: walked again
        ASSERT_EQ( walkedFrames, getMlvFrames( loaded.video() ) );
        ASSERT_EQ( walkedDigest, corrupt_clip::indexDigest( loaded.video(), false ) );
        ASSERT_EQ( 1, mlvFrameIsKnownBad( loaded.video(), 6 ) );
        ASSERT_EQ( (int64_t)1, mlvBadFrameCount( loaded.video() ) );
    }
    {
        // A clean clip's v4 MAPP loads (no walk: no damage counted) and indexes exactly as the walk does.
        const std::string cleanClip = ws.buildMany( Damage::C1_SoiOverwritten, {}, "clean_for_mapp" );
        int cleanCode = MLV_ERR_NONE;
        mlvObject_t *cleanWriter =
            initMlvObjectWithClip( const_cast<char *>( cleanClip.c_str() ), MLV_OPEN_MAPP, &cleanCode, error );
        ASSERT_EQ( MLV_ERR_NONE, cleanCode );
        const uint64_t cleanDigest = corrupt_clip::indexDigest( cleanWriter, false );
        freeMlvObject( cleanWriter );
        MlvPipelineFixture cleanLoaded;
        ASSERT_TRUE( openDamaged( &cleanLoaded, cleanClip ) );
        ASSERT_EQ( cleanDigest, corrupt_clip::indexDigest( cleanLoaded.video(), false ) );
        ASSERT_EQ( (int64_t)0, mlvBadFrameCount( cleanLoaded.video() ) );
    }

    // A v3 MAPP (what the old walk saved for this clip) is ignored: the clip is walked again.
    mapp[offsetof( mapp_header_t, mapp_version )] = 3;
    ASSERT_TRUE( corrupt_clip::writeFile( Workspace::mappPath( clip ), mapp, mapp.size() ) );
    MlvPipelineFixture rewalked;
    ASSERT_TRUE( openDamaged( &rewalked, clip ) );
    ASSERT_TRUE( rewalked.video()->index_damage_regions >= 1 );
    ASSERT_EQ( walkedFrames, getMlvFrames( rewalked.video() ) );
}

// R4, a 4-frame damaged span (C1 on 4..7): playing into it and a seek to the frame after it stay bounded, with
// always-AMaZE and caching on (each call within one clean render plus 41.7 ms; the seek within 2x a clean render).
TEST(CorruptFramePlayback, R4_SeekPastADamagedSpanIsBounded)
{
    Workspace ws;
    ASSERT_TRUE( ws.ready() );
    MlvPipelineFixture fixture;
    ASSERT_TRUE( openDamaged( &fixture, ws.buildMany( Damage::C1_SoiOverwritten, { 4, 5, 6, 7 }, "C1_span" ) ) );
    mlvObject_t *video = fixture.video();
    setMlvAlwaysUseAmaze( video );
    std::vector<uint16_t> out( (size_t)fixture.width() * (size_t)fixture.height() * 3u );
    auto start = std::chrono::steady_clock::now();
    getMlvRawFrameDebayered( video, 1, out.data() );
    const double cleanMs = msSince( start );

    enableCache( video, 2 );
    double worstSpanMs = 0.0;
    for( uint64_t i = 3; i <= 7; ++i )
    {
        start = std::chrono::steady_clock::now();
        getMlvRawFrameDebayered( video, i, out.data() );
        const double ms = msSince( start );
        if( ms > worstSpanMs ) worstSpanMs = ms;
    }
    start = std::chrono::steady_clock::now();
    getMlvRawFrameDebayered( video, 12, out.data() );   // seek past the span
    const double seekMs = msSince( start );
    std::fprintf( stderr, "R4 span: clean %.1f ms, worst in span %.1f ms, seek past span %.1f ms (500 ms cap %s)\n",
                  cleanMs, worstSpanMs, seekMs, seekMs <= 500.0 ? "met" : "MISSED" );
    ASSERT_TRUE( worstSpanMs <= 2.0 * cleanMs + 41.7 );   // frame 3 is good: one cache wait at most
    ASSERT_TRUE( seekMs <= 2.0 * cleanMs + 41.7 );
    for( uint64_t i = 4; i <= 7; ++i ) ASSERT_EQ( 1, mlvFrameIsKnownBad( video, i ) );
    disableMlvCaching( video );
}

// R9 (batch, the named behaviour change): the CDNG per-frame contract is unchanged -- a frame that cannot be written
// goes through BatchPrompts::shouldSkipFrame -> result.framesSkipped++ (src/batch/CdngSequenceExport.cpp:325-331), no
// batch code changed -- and a C5 clip, which used to fail to OPEN (blockSize 0: "Invalid blockSize", MLV_ERR_INVALID),
// now opens and exports every frame slot through that same per-frame path.
TEST(CorruptFramePlayback, R9_DamagedClipExportsThroughTheExistingPerFramePath)
{
    struct RestoreFlags
    {
        const bool batchMode = BatchContext::isBatchMode();
        const bool skipErrors = BatchContext::skipErrors();
        ~RestoreFlags()
        {
            BatchContext::setBatchMode( batchMode );
            BatchContext::setSkipErrors( skipErrors );
        }
    } restore;
    BatchContext::setBatchMode( true );
    BatchContext::setSkipErrors( true );
    Workspace ws;
    ASSERT_TRUE( ws.ready() );
    const Damage classes[] = { Damage::C5_HeaderZeroed, Damage::C1_SoiOverwritten };
    for( Damage cls : classes )
    {
        MlvPipelineFixture fixture;
        ASSERT_TRUE( openDamaged( &fixture, ws.build( cls, 6 ) ) );
        QTemporaryDir out;
        ASSERT_TRUE( out.isValid() );
        const ProcessResult result = CdngSequenceExport::exportCdngSequence(
            fixture.video(), out.path(), QStringLiteral( "r9" ), CODEC_CDNG, CODEC_CNDG_DEFAULT, 1, 16, 1.0, 1.0,
            false, false );
        std::fprintf( stderr, "R9 %s success=%d exported=%d skipped=%d error=%s\n", corrupt_clip::damageName( cls ),
                      result.success ? 1 : 0, result.framesExported, result.framesSkipped,
                      result.errorMessage.toLocal8Bit().constData() );
        ASSERT_TRUE( result.success );
        ASSERT_EQ( 16, result.framesExported + result.framesSkipped );
        ASSERT_TRUE( result.framesExported >= 15 );
        if( cls == Damage::C5_HeaderZeroed )
        {
            // r1 adversary A6: the placeholder is refused and SKIPPED, never exported as a copy of frame 5.
            ASSERT_EQ( 1, result.framesSkipped );
            ASSERT_EQ( 15, result.framesExported );
        }
    }
}

// R7 (no regression): the clean copies index and hash exactly as at 37aa1916 (values below were printed by this test
// at 37aa1916; see the lane log). The clean source fixture's whole video_index is pinned field by field.
TEST(CorruptFramePlayback, R7_CleanClipsIndexAndHashAsBefore)
{
    Workspace ws;
    ASSERT_TRUE( ws.ready() );
    corrupt_clip::CleanPins pins;
    ASSERT_TRUE( corrupt_clip::computeCleanPins( &ws, &pins ) );
    std::fprintf( stderr, "R7 PIN source_index=0x%016llx lj92_index=0x%016llx lj92_source_hashes=0x%016llx "
                          "decompressed_index=0x%016llx decompressed_source_hashes=0x%016llx frames=%llu/%llu/%llu\n",
                  (unsigned long long)pins.sourceIndex, (unsigned long long)pins.lj92Index,
                  (unsigned long long)pins.lj92SourceHashes, (unsigned long long)pins.decompressedIndex,
                  (unsigned long long)pins.decompressedSourceHashes, (unsigned long long)pins.sourceFrames,
                  (unsigned long long)pins.lj92Frames, (unsigned long long)pins.decompressedFrames );
    ASSERT_EQ( (uint64_t)16, pins.sourceFrames );
    ASSERT_EQ( (uint64_t)16, pins.lj92Frames );
    ASSERT_EQ( (uint64_t)16, pins.decompressedFrames );
    ASSERT_EQ( corrupt_clip::kPinSourceIndex, pins.sourceIndex );
    ASSERT_EQ( corrupt_clip::kPinLj92Index, pins.lj92Index );
    ASSERT_EQ( corrupt_clip::kPinLj92SourceHashes, pins.lj92SourceHashes );
    ASSERT_EQ( corrupt_clip::kPinDecompressedIndex, pins.decompressedIndex );
    ASSERT_EQ( corrupt_clip::kPinDecompressedSourceHashes, pins.decompressedSourceHashes );
}
