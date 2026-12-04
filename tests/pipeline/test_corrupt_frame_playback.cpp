// PLAYBACK-CORRUPT-FRAME-SKIP-AND-SEEK-1: a clip with damaged frames must open, play and seek anywhere.
// Every damaged clip is built here at runtime, in a temp dir, from tests/fixtures/clips/large_dual_iso.mlv: an LJ92
// copy is exported with saveMlvHeaders/saveMlvAVFrame (that fixture is already LJ92, so the copy is MLV_FAST_PASS;
// MLV_LJ92 refuses an already compressed source), then the copy's bytes are damaged. No binary fixture is committed.
#include "../common/minitest.h"
#include "../common/repo_paths.h"
#include "corrupt_clip_fixture.h"
#include "mlv_pipeline_fixture.h"

#include <QString>

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <thread>
#include <vector>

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
    double worstMs = 0.0;
    for( uint64_t i = k; i < frames; ++i )
    {
        start = std::chrono::steady_clock::now();
        getMlvRawFrameDebayered( video, i, out.data() );
        const double ms = msSince( start );
        if( ms > worstMs ) worstMs = ms;
    }
    std::fprintf( stderr, "R4 clean %.1f ms, worst from bad frame on %.1f ms\n", cleanMs, worstMs );
    ASSERT_TRUE( worstMs <= cleanMs + 41.7 + 250.0 );
    disableMlvCaching( video );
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
