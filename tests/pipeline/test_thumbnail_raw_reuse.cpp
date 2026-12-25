// THUMBNAIL-RAW-REUSE-1: one session-thumbnail job renders the same frame many times with the same RAW settings. Inside
// an analysis scope (mlvAnalysisFrameReuseBeginForCurrentThread) those renders share one finished RAW-stage frame. Rows
// A1-A8: the work really drops, and every picture, look and level is what the same calls give without the scope. Each
// row first proves that a frame was reused, so a scope that does nothing fails all of them.
#include "../common/minitest.h"
#include "../common/repo_paths.h"
#include "mlv_pipeline_fixture.h"

#include "../../platform/qt/AnalysisFrameReuseScope.h"
#include "../../platform/qt/SessionThumbnailLookAssistWorker.h"
#include "../../src/batch/LookAssistAnalysis.h"
#include "../../src/batch/ReceiptApplier.h"

#include <QFile>
#include <QTemporaryDir>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <memory>
#include <thread>
#include <vector>

namespace
{

using Bytes = std::vector<unsigned char>;
using Worker = SessionThumbnailLookAssistWorker;

const char *const kClips[] = {
    "tests/fixtures/clips/tiny_dual_iso.mlv",
    "tests/fixtures/clips/large_dual_iso.mlv",
};

constexpr uint64_t kCap = AnalysisFrameReuseScope::kDefaultMaxBytes;

mlvAnalysisFrameReuseStats_t reuseStats()
{
    mlvAnalysisFrameReuseStats_t stats;
    std::memset( &stats, 0, sizeof( stats ) );
    mlvAnalysisFrameReuseStatsForTesting( &stats );
    return stats;
}

// Every process-wide or thread-wide switch these rows touch, off before and after each row, failed or not.
struct CleanReuseState
{
    CleanReuseState() { reset(); }
    ~CleanReuseState() { reset(); }
    static void reset()
    {
        mlvAnalysisFrameReuseEndForCurrentThread();
        mlvResetAnalysisFrameReuseStatsForTesting();
        mlvSetAnalysisFrameReuseMaxBytesForTesting( -1 );
        processingSetPlaybackPreviewMode( 0 );
        mlvSetRawUint16PrefetchDecodersForTesting( -1 );
        mlvResetRawUint16DecodeCountsForTesting( 0 );
        llrpResetLastOutputLevelsForCurrentThread();
    }
};

// A clip in the state runJob leaves its private clip in before the first render. Both fixtures are dual ISO by their
// header, and receiptSanitizeClipLocalDualIsoState then never lets a receipt turn dual ISO off, so the arm without it
// sets the mode here.
struct JobClip
{
    MlvPipelineFixture fixture;

    JobClip( const char *clip, bool dualIso )
    {
        QString error;
        ASSERT_TRUE( fixture.openClipFile( repo_file_path( QString::fromLatin1( clip ) ), &error ) );
        ASSERT_TRUE( fixture.applyReceipt( &error ) );
        if( !dualIso ) llrpSetDualIsoMode( video(), 0 );
        llrawprocObject_t *raw = video()->llrawproc;
        raw->focus_pixels = 0;
        raw->bad_pixels = 0;
        raw->chroma_smooth = 0;
        raw->vertical_stripes = 0;
        raw->pattern_noise = 0;
        if( raw->dual_iso == 1 ) raw->diso_averaging = 1;
        ASSERT_EQ( dualIso ? 1 : 0, llrpHQDualIso( video() ) ? 1 : 0 );
        ASSERT_EQ( 1, llrpGetFixRawMode( video() ) );
    }

    mlvObject_t *video() const { return fixture.video(); }
    uint64_t frameBytes() const
    {
        return static_cast<uint64_t>( video()->RAWI.xRes ) * static_cast<uint64_t>( video()->RAWI.yRes ) * 2u;
    }
};

// The RAW stage itself, as a render reads it.
std::vector<float> rawStage( const JobClip &clip, uint64_t frame )
{
    return clip.fixture.renderRawFrameFloat( frame );
}

bool sameFrame( const std::vector<float> &a, const std::vector<float> &b )
{
    return a.size() == b.size() && !a.empty() && std::memcmp( a.data(), b.data(), a.size() * sizeof( float ) ) == 0;
}

int analysisDownscale( mlvObject_t *video )
{
    const int rawW = video->RAWI.xRes;
    const int rawH = video->RAWI.yRes;
    if( rawW > 4000 || rawH > 2500 ) return 12;
    if( rawW > 2800 || rawH > 1900 ) return 10;
    if( rawW > 1800 || rawH > 1200 ) return 8;
    return 6;
}

Bytes atExposure( mlvObject_t *video, int frame, double stops )
{
    const int ds = analysisDownscale( video );
    Bytes out( static_cast<size_t>( video->RAWI.xRes / ds ) * static_cast<size_t>( video->RAWI.yRes / ds ) * 3u, 0 );
    ASSERT_TRUE( ReceiptApplier::processedThumbnailAtExposure( video, frame, ds, 1, stops, out.data() ) );
    return out;
}

// The renders of one job in a job's order: live ones that may share a frame, isolated ones in between that must not.
struct NamedPicture
{
    const char *name;
    Bytes bytes;
};

std::vector<NamedPicture> jobRenders( mlvObject_t *video, int frame )
{
    std::vector<NamedPicture> out;
    const int ds = analysisDownscale( video );
    const int w = video->RAWI.xRes / ds;
    const int h = video->RAWI.yRes / ds;
    const size_t bytes = static_cast<size_t>( w ) * static_cast<size_t>( h ) * 3u;
    const lookassist::LookAssistRenderBalanceFn live =
        ReceiptApplier::lookAssistBalanceRenderer( video, frame, ds, w, h, 1, false );
    const lookassist::LookAssistRenderBalanceFn isolated =
        ReceiptApplier::lookAssistMeasureOnlyDisplayRenderer( video, frame, ds, w, h, 1 );
    lookassist::LookAssistRenderedPicture picture;

    Bytes rawThumb( bytes, 0 );
    get_area_average_downscale_raw_thumnail( video, frame, ds, rawThumb.data() );
    out.push_back( { "raw thumbnail", rawThumb } );
    out.push_back( { "exposure 1.0", atExposure( video, frame, 1.0 ) } );
    ASSERT_TRUE( isolated( 0.5, 6000, 0, &picture ) );
    out.push_back( { "isolated display balance", picture.rgb } );
    out.push_back( { "exposure 2.5", atExposure( video, frame, 2.5 ) } );
    ASSERT_TRUE( live( 0.5, 5200, 0, &picture ) );
    out.push_back( { "balance 5200", picture.rgb } );
    ASSERT_TRUE( live( 0.5, 7000, 0, &picture ) );
    out.push_back( { "balance 7000", picture.rgb } );

    const int rawW = getMlvWidth( video );
    const int rawH = getMlvHeight( video );
    const int patches[3][2] = { { rawW / 2, rawH / 2 }, { rawW / 4, rawH / 4 }, { 3 * rawW / 4, 3 * rawH / 4 } };
    int solved[9] = { 0 };
    for( int i = 0; i < 3; ++i )
    {
        solved[i * 3] = findMlvWhiteBalanceAtAnalysisLevels( video, static_cast<uint64_t>( frame ), patches[i][0],
                                                             patches[i][1], &solved[i * 3 + 1], &solved[i * 3 + 2], 0 );
    }
    const unsigned char *solvedBytes = reinterpret_cast<const unsigned char *>( solved );
    out.push_back( { "balance solve", Bytes( solvedBytes, solvedBytes + sizeof( solved ) ) } );
    ASSERT_TRUE( isolated( 1.5, 6600, 0, &picture ) );
    out.push_back( { "second isolated display balance", picture.rgb } );

    processingObject_t *clone = processingCloneForAnalysis( video->processing );
    ASSERT_TRUE( clone != nullptr );
    mlv_processed_thumbnail_settings_t settings;
    std::memset( &settings, 0, sizeof( settings ) );
    settings.flags = MLV_PROCESSED_THUMBNAIL_DISPLAY_LEVELS;
    Bytes finalPicture( bytes, 0 );
    const int rendered = get_area_average_downscale_thumnail_with_processing( video, frame, ds, 1, clone, &settings,
                                                                              finalPicture.data() );
    processingFreeClone( clone );
    ASSERT_TRUE( rendered != 0 );
    out.push_back( { "final display levels", finalPicture } );
    return out;
}

const NamedPicture &picture( const std::vector<NamedPicture> &all, const char *name )
{
    for( const NamedPicture &p : all )
    {
        if( std::strcmp( p.name, name ) == 0 ) return p;
    }
    ASSERT_TRUE( false );
    return all.front();
}

uint32_t totalDecodes( uint64_t frames )
{
    uint32_t total = 0;
    for( uint64_t i = 0; i < frames; ++i ) total += mlvRawUint16DecodeCountForTesting( i );
    return total;
}

Worker::Job makeJob( const char *clip )
{
    Worker::Job job;
    job.clipPtrKey = 1;
    job.sessionGeneration = 7;
    job.clipPath = repo_file_path( QString::fromLatin1( clip ) );
    return job;
}

struct JobRun
{
    Worker::Result result;
    mlvAnalysisFrameReuseStats_t stats;
    uint64_t rawStageRuns = 0;
    uint32_t decodes = 0;
    uint32_t analysisFrameDecodes = 0;
};

// cap < 0: the job as it ships. cap 0: the same job with reuse off.
JobRun runJob( const Worker::Job &job, int64_t cap )
{
    JobRun run;
    mlvSetAnalysisFrameReuseMaxBytesForTesting( cap );
    mlvSetRawUint16PrefetchDecodersForTesting( 0 );
    mlvResetAnalysisFrameReuseStatsForTesting();
    mlvResetRawUint16DecodeCountsForTesting( 1 );
    llrpResetDebugRunCount();
    run.result = Worker::runJobForTesting( job, {} );   // no cancel callback: the job runs to its end
    run.stats = reuseStats();
    run.rawStageRuns = llrpGetDebugRunCount();
    run.decodes = totalDecodes( 4096 );
    run.analysisFrameDecodes = mlvRawUint16DecodeCountForTesting( static_cast<uint64_t>( run.result.analysisFrame ) );
    mlvResetRawUint16DecodeCountsForTesting( 0 );
    mlvSetAnalysisFrameReuseMaxBytesForTesting( -1 );
    return run;
}

void assertSameResult( Worker::Result a, Worker::Result b )
{
    ASSERT_TRUE( a.success );
    ASSERT_TRUE( b.success );
    ASSERT_FALSE( a.thumbnailImage.isNull() );
    ASSERT_EQ( a.thumbnailImage.width(), b.thumbnailImage.width() );
    ASSERT_EQ( a.thumbnailImage.height(), b.thumbnailImage.height() );
    ASSERT_TRUE( a.thumbnailImage == b.thumbnailImage );
    ASSERT_TRUE( a.hStretch == b.hStretch );
    ASSERT_TRUE( a.vStretch == b.vStretch );
    ASSERT_EQ( a.analysisFrame, b.analysisFrame );
    ASSERT_TRUE( a.clipPtrKey == b.clipPtrKey );
    ASSERT_TRUE( a.sessionGeneration == b.sessionGeneration );
    ReceiptSettings &x = a.gradedReceipt;
    ReceiptSettings &y = b.gradedReceipt;
    ASSERT_EQ( x.exposure(), y.exposure() );
    ASSERT_EQ( x.contrast(), y.contrast() );
    ASSERT_EQ( x.pivot(), y.pivot() );
    ASSERT_EQ( x.temperature(), y.temperature() );
    ASSERT_EQ( x.tint(), y.tint() );
    ASSERT_EQ( x.vibrance(), y.vibrance() );
    ASSERT_EQ( x.shadows(), y.shadows() );
    ASSERT_EQ( x.highlights(), y.highlights() );
    ASSERT_TRUE( x.gradationCurve() == y.gradationCurve() );
    ASSERT_TRUE( x.lookAssistFlavor() == y.lookAssistFlavor() );
    ASSERT_EQ( x.rawBlack(), y.rawBlack() );
    ASSERT_EQ( x.rawWhite(), y.rawWhite() );
    ASSERT_EQ( x.dualIso(), y.dualIso() );
    ASSERT_EQ( x.dualIsoForced(), y.dualIsoForced() );
    ASSERT_TRUE( x.stretchFactorX() == y.stretchFactorX() );
    ASSERT_TRUE( x.stretchFactorY() == y.stretchFactorY() );
}

} // namespace

TEST(ThumbnailRawReuse, A1OneDecodeAndOneRawRunWhereThereWereTwo)
{
    CleanReuseState clean;
    mlvSetRawUint16PrefetchDecodersForTesting( 0 );
    for( const char *path : kClips )
    {
        for( const bool dualIso : { true, false } )
        {
            JobClip clip( path, dualIso );
            for( int i = 0; i < 2; ++i ) (void)rawStage( clip, 0 );   // settle the runtime state, no scope yet
            llrpResetDebugRunCount();
            mlvResetRawUint16DecodeCountsForTesting( 1 );
            {
                const AnalysisFrameReuseScope scope( clip.video() );
                (void)atExposure( clip.video(), 0, 0.0 );
                (void)atExposure( clip.video(), 0, 1.0 );
            }
            const int decodes = static_cast<int>( mlvRawUint16DecodeCountForTesting( 0 ) );
            const int runs = static_cast<int>( llrpGetDebugRunCount() );
            std::printf( "[raw-reuse] A1 %s dual_iso=%d two renders: decodes=%d raw-stage runs=%d\n", path, dualIso ? 1 : 0,
                         decodes, runs );
            ASSERT_EQ( 1, decodes );
            ASSERT_EQ( 1, runs );
        }
        const Worker::Job job = makeJob( path );
        const JobRun off = runJob( job, 0 );
        const JobRun on = runJob( job, -1 );
        std::printf( "[raw-reuse] A1 %s whole job: decodes %u -> %u (analysis frame %u -> %u), raw-stage runs %llu -> %llu, "
                     "peak retained %llu bytes\n",
                     path, off.decodes, on.decodes, off.analysisFrameDecodes, on.analysisFrameDecodes,
                     static_cast<unsigned long long>( off.rawStageRuns ), static_cast<unsigned long long>( on.rawStageRuns ),
                     static_cast<unsigned long long>( on.stats.peak_retained_bytes ) );
        ASSERT_EQ( 0, static_cast<int>( off.stats.hits + off.stats.stores ) );
        ASSERT_TRUE( on.decodes < off.decodes );
        ASSERT_TRUE( on.rawStageRuns < off.rawStageRuns );
    }
}

TEST(ThumbnailRawReuse, A2EveryRenderKeepsItsPixels)
{
    CleanReuseState clean;
    for( const char *path : kClips )
    {
        for( const bool dualIso : { true, false } )
        {
            std::vector<NamedPicture> plain;
            {
                JobClip reference( path, dualIso );
                plain = jobRenders( reference.video(), 0 );
            }
            JobClip clip( path, dualIso );
            mlvResetAnalysisFrameReuseStatsForTesting();
            std::vector<NamedPicture> shared;
            {
                const AnalysisFrameReuseScope scope( clip.video() );
                shared = jobRenders( clip.video(), 0 );
            }
            const mlvAnalysisFrameReuseStats_t stats = reuseStats();
            std::printf( "[raw-reuse] A2 %s dual_iso=%d: %d renders, hits=%d stores=%d\n", path, dualIso ? 1 : 0,
                         static_cast<int>( shared.size() ), static_cast<int>( stats.hits ), static_cast<int>( stats.stores ) );
            ASSERT_TRUE( stats.hits > 0 );
            ASSERT_EQ( plain.size(), shared.size() );
            for( size_t i = 0; i < plain.size(); ++i )
            {
                if( plain[i].bytes != shared[i].bytes ) std::printf( "[raw-reuse] A2 differs: %s\n", plain[i].name );
                ASSERT_TRUE( plain[i].bytes == shared[i].bytes );
            }
            // Negative control: the comparison sees a changed exposure and a changed balance.
            ASSERT_TRUE( picture( shared, "exposure 1.0" ).bytes != picture( shared, "exposure 2.5" ).bytes );
            ASSERT_TRUE( picture( shared, "balance 5200" ).bytes != picture( shared, "balance 7000" ).bytes );
        }

        // A run that publishes a new dual-ISO match was seeded from the old one: the next run may differ, so it is not kept.
        JobClip fresh( path, true );
        mlvResetAnalysisFrameReuseStatsForTesting();
        const AnalysisFrameReuseScope scope( fresh.video() );
        llrawproc_runtime_state_t before;
        llrawproc_runtime_state_t after;
        ASSERT_EQ( 1, llrpGetSharedRuntimeState( fresh.video(), &before ) );
        (void)rawStage( fresh, 0 );
        ASSERT_EQ( 1, llrpGetSharedRuntimeState( fresh.video(), &after ) );
        ASSERT_FALSE( llrpSharedRuntimeStateEqual( &before, &after ) != 0 );
        ASSERT_EQ( 0, static_cast<int>( reuseStats().stores ) );
        ASSERT_EQ( 0, static_cast<int>( reuseStats().retained_bytes ) );

        // The same for a run that publishes nothing but new output levels, which the settings fingerprint does not hold.
        fresh.video()->llrawproc->dng_white_level += 4;
        const uint64_t settings = getMlvLlrawprocSettingsFingerprint( fresh.video() );
        ASSERT_EQ( 1, llrpGetSharedRuntimeState( fresh.video(), &before ) );
        (void)rawStage( fresh, 0 );
        ASSERT_EQ( 1, llrpGetSharedRuntimeState( fresh.video(), &after ) );
        ASSERT_TRUE( settings == getMlvLlrawprocSettingsFingerprint( fresh.video() ) );
        ASSERT_FALSE( llrpSharedRuntimeStateEqual( &before, &after ) != 0 );
        ASSERT_EQ( 0, static_cast<int>( reuseStats().stores ) );
        (void)rawStage( fresh, 0 );
        ASSERT_EQ( 1, static_cast<int>( reuseStats().stores ) );   // settled: this one is kept
    }
}

TEST(ThumbnailRawReuse, A3TheJobGivesTheSameResultAndAspect)
{
    CleanReuseState clean;
    for( const char *path : kClips )
    {
        Worker::Job plain = makeJob( path );
        Worker::Job stretched = makeJob( path );
        stretched.initialReceipt.setStretchFactorX( 1.33 );
        stretched.initialReceipt.setStretchFactorY( 1.67 );
        Worker::Job fastDualIso = makeJob( path );
        fastDualIso.initialReceipt.setDualIso( 2 );
        Worker::Job rawFixOff = makeJob( path );
        rawFixOff.initialReceipt.setRawFixesEnabled( false );
        std::vector<Worker::Job> jobs = { plain, stretched };
        if( path == kClips[0] ) jobs.insert( jobs.end(), { fastDualIso, rawFixOff } );   // one clip is enough for the modes
        for( size_t i = 0; i < jobs.size(); ++i )
        {
            const Worker::Job &job = jobs[i];
            const JobRun off = runJob( job, 0 );
            const JobRun on = runJob( job, -1 );
            std::printf( "[raw-reuse] A3 %s: hits=%d image %dx%d stretch %.3f x %.3f frame %d\n", path,
                         static_cast<int>( on.stats.hits ), on.result.thumbnailImage.width(),
                         on.result.thumbnailImage.height(), on.result.hStretch, on.result.vStretch, on.result.analysisFrame );
            ASSERT_TRUE( on.stats.hits > 0 );
            ASSERT_EQ( 0, static_cast<int>( off.stats.hits ) );
            ASSERT_EQ( 0, on.stats.scope_active );
            ASSERT_EQ( 0, static_cast<int>( on.stats.retained_bytes ) );
            assertSameResult( off.result, on.result );
            if( i != 1 ) continue;
            ASSERT_TRUE( on.result.hStretch == 1.33 );
            ASSERT_TRUE( on.result.vStretch == 1.67 );
        }
    }
}

TEST(ThumbnailRawReuse, A4AnEditInTheMiddleRunsAgain)
{
    CleanReuseState clean;
    mlvSetRawUint16PrefetchDecodersForTesting( 0 );
    for( const char *path : kClips )
    {
        for( const bool dualIso : { true, false } )
        {
            JobClip clip( path, dualIso );
            JobClip reference( path, dualIso );
            ASSERT_TRUE( getMlvFrames( clip.video() ) > 1 );
            mlvResetAnalysisFrameReuseStatsForTesting();
            // The reference has no scope and gets every call and every edit the shared clip gets.
            const AnalysisFrameReuseScope scope( clip.video() );
            uint64_t frame = 0;
            const auto renderBoth = [&]()
            {
                const std::vector<float> expected = rawStage( reference, frame );
                const std::vector<float> shared = rawStage( clip, frame );
                ASSERT_TRUE( sameFrame( expected, shared ) );
                return shared;
            };
            const auto settleToAHit = [&]()
            {
                const uint64_t hits = reuseStats().hits;
                std::vector<float> settled;
                for( int i = 0; i < 4 && reuseStats().hits == hits; ++i ) settled = renderBoth();
                ASSERT_TRUE( reuseStats().hits == hits + 1 );
                return settled;
            };
            std::vector<float> held = settleToAHit();

            const auto runsAgain = [&]( const char *what, bool pixelsMove )
            {
                const uint64_t hits = reuseStats().hits;
                const std::vector<float> expected = rawStage( reference, frame );
                llrpResetDebugRunCount();
                const std::vector<float> shared = rawStage( clip, frame );
                const int runs = static_cast<int>( llrpGetDebugRunCount() );
                const bool moved = !sameFrame( expected, held );
                std::printf( "[raw-reuse] A4 %s dual_iso=%d after %s: raw-stage runs=%d new hits=%d pixels moved=%d\n", path,
                             dualIso ? 1 : 0, what, runs, static_cast<int>( reuseStats().hits - hits ), moved ? 1 : 0 );
                ASSERT_EQ( 1, runs );
                ASSERT_TRUE( reuseStats().hits == hits );
                ASSERT_TRUE( sameFrame( expected, shared ) );
                if( pixelsMove ) ASSERT_TRUE( moved );   // an old frame served here would show
                held = settleToAHit();
            };

            for( JobClip *c : { &clip, &reference } ) c->video()->llrawproc->diso_averaging ^= 1;
            runsAgain( "dual ISO averaging", dualIso );
            for( JobClip *c : { &clip, &reference } )
            {
                const int white = getMlvWhiteLevel( c->video() );
                const int black = getMlvBlackLevel( c->video() );
                setMlvWhiteLevel( c->video(), white - ( white - black ) / 4 );
            }
            runsAgain( "RAW white level", dualIso );
            for( JobClip *c : { &clip, &reference } )
            {
                c->video()->llrawproc->diso_auto_correction = 1;
                c->video()->llrawproc->diso_ev_correction = -1.5;
                c->video()->llrawproc->diso_black_delta = 4;
            }
            runsAgain( "dual ISO EV", dualIso );
            frame = 1;
            runsAgain( "frame", true );

            // Exposure applies after the RAW stage, so it alone still hits.
            const uint64_t hits = reuseStats().hits;
            llrpResetDebugRunCount();
            const Bytes one = atExposure( clip.video(), 1, 1.0 );
            const Bytes two = atExposure( clip.video(), 1, 2.0 );
            ASSERT_EQ( 0, static_cast<int>( llrpGetDebugRunCount() ) );
            ASSERT_TRUE( reuseStats().hits == hits + 2 );
            ASSERT_TRUE( one != two );
            ASSERT_TRUE( one == atExposure( reference.video(), 1, 1.0 ) );
            ASSERT_TRUE( two == atExposure( reference.video(), 1, 2.0 ) );
        }

        // The next job of an edited receipt starts from nothing.
        const JobRun first = runJob( makeJob( path ), -1 );
        ASSERT_TRUE( first.stats.hits > 0 );
        Worker::Job edited = makeJob( path );
        edited.initialReceipt.setRawFixesEnabled( false );
        edited.initialReceipt.setTemperature( 4500 );
        const JobRun shared = runJob( edited, -1 );
        ASSERT_TRUE( shared.stats.hits > 0 );
        assertSameResult( runJob( edited, 0 ).result, shared.result );
        ASSERT_FALSE( first.result.thumbnailImage == shared.result.thumbnailImage );
    }
}

TEST(ThumbnailRawReuse, A5ACancelledJobKeepsNothing)
{
    CleanReuseState clean;
    for( const char *path : kClips )
    {
        Worker::Job job = makeJob( path );
        job.initialReceipt.setRawFixesEnabled( false );   // its first run is kept, so the first hit is the raw thumbnail
        mlvResetAnalysisFrameReuseStatsForTesting();
        mlvAnalysisFrameReuseStats_t atCancel;
        std::memset( &atCancel, 0, sizeof( atCancel ) );
        const Worker::Result cancelled = Worker::runJobForTesting( job, [&atCancel]()
        {
            const mlvAnalysisFrameReuseStats_t now = reuseStats();
            if( now.hits >= 1 && atCancel.hits == 0 ) atCancel = now;
            return now.hits >= 1;
        } );
        const mlvAnalysisFrameReuseStats_t ended = reuseStats();
        std::printf( "[raw-reuse] A5 %s: hits at cancel=%d retained at cancel=%llu, after the job retained=%llu scope=%d\n",
                     path, static_cast<int>( atCancel.hits ), static_cast<unsigned long long>( atCancel.retained_bytes ),
                     static_cast<unsigned long long>( ended.retained_bytes ), ended.scope_active );
        ASSERT_TRUE( atCancel.hits >= 1 );
        ASSERT_EQ( 1, atCancel.scope_active );
        ASSERT_TRUE( atCancel.retained_bytes > 0 );
        ASSERT_FALSE( cancelled.success );
        ASSERT_TRUE( cancelled.thumbnailImage.isNull() );
        ASSERT_EQ( 0, ended.scope_active );
        ASSERT_EQ( 0, static_cast<int>( ended.retained_bytes ) );

        const JobRun next = runJob( job, -1 );
        ASSERT_TRUE( next.stats.hits > 0 );
        assertSameResult( runJob( job, 0 ).result, next.result );
    }
}

TEST(ThumbnailRawReuse, A6TheMemoryCapHolds)
{
    CleanReuseState clean;
    mlvSetRawUint16PrefetchDecodersForTesting( 0 );
    for( const char *path : kClips )
    {
        JobClip clip( path, true );
        const uint64_t frameBytes = clip.frameBytes();
        std::vector<float> plain[2];
        for( const int f : { 0, 0, 1, 0, 1 } ) plain[f] = rawStage( clip, static_cast<uint64_t>( f ) );

        // Cap equal to the frame: one frame is kept, and a second one replaces it.
        mlvResetAnalysisFrameReuseStatsForTesting();
        {
            const AnalysisFrameReuseScope scope( clip.video(), frameBytes );
            ASSERT_TRUE( sameFrame( plain[0], rawStage( clip, 0 ) ) );
            ASSERT_TRUE( sameFrame( plain[0], rawStage( clip, 0 ) ) );
            ASSERT_EQ( 1, static_cast<int>( reuseStats().hits ) );
            ASSERT_EQ( 1, static_cast<int>( reuseStats().stores ) );
            ASSERT_TRUE( reuseStats().retained_bytes == frameBytes );
            ASSERT_TRUE( sameFrame( plain[1], rawStage( clip, 1 ) ) );
            ASSERT_EQ( 2, static_cast<int>( reuseStats().stores ) );
            ASSERT_TRUE( reuseStats().retained_bytes == frameBytes );
            llrpResetDebugRunCount();
            ASSERT_TRUE( sameFrame( plain[0], rawStage( clip, 0 ) ) );
            ASSERT_EQ( 1, static_cast<int>( llrpGetDebugRunCount() ) );
            ASSERT_EQ( 1, static_cast<int>( reuseStats().hits ) );
        }
        const mlvAnalysisFrameReuseStats_t fits = reuseStats();
        ASSERT_TRUE( fits.peak_retained_bytes == frameBytes );
        ASSERT_EQ( 0, static_cast<int>( fits.retained_bytes ) );

        // One byte under: nothing is kept, the pixels are the same.
        mlvResetAnalysisFrameReuseStatsForTesting();
        {
            const AnalysisFrameReuseScope scope( clip.video(), frameBytes - 1u );
            for( const int f : { 0, 0, 1 } ) ASSERT_TRUE( sameFrame( plain[f], rawStage( clip, static_cast<uint64_t>( f ) ) ) );
            const mlvAnalysisFrameReuseStats_t under = reuseStats();
            ASSERT_EQ( 1, under.scope_active );
            ASSERT_EQ( 0, static_cast<int>( under.hits ) );
            ASSERT_EQ( 0, static_cast<int>( under.stores ) );
            ASSERT_EQ( 0, static_cast<int>( under.retained_bytes ) );
            ASSERT_EQ( 0, static_cast<int>( under.peak_retained_bytes ) );
        }

        // A cap that drops below the kept frame while the scope is open: the frame goes, and is not served.
        for( const int64_t lowered : { static_cast<int64_t>( 1 ), static_cast<int64_t>( 0 ) } )
        {
            const AnalysisFrameReuseScope scope( clip.video(), frameBytes );
            (void)rawStage( clip, 1 );
            ASSERT_TRUE( reuseStats().retained_bytes == frameBytes );
            const uint64_t hits = reuseStats().hits;
            mlvSetAnalysisFrameReuseMaxBytesForTesting( lowered );
            ASSERT_TRUE( sameFrame( plain[1], rawStage( clip, 1 ) ) );
            ASSERT_TRUE( reuseStats().hits == hits );
            ASSERT_EQ( 0, static_cast<int>( reuseStats().retained_bytes ) );
            mlvSetAnalysisFrameReuseMaxBytesForTesting( -1 );
        }
        std::printf( "[raw-reuse] A6 %s: frame %llu bytes, peak retained %llu at an equal cap, 0 one byte under\n", path,
                     static_cast<unsigned long long>( frameBytes ), static_cast<unsigned long long>( fits.peak_retained_bytes ) );
    }
}

TEST(ThumbnailRawReuse, A7AScopeStartsNoReadAhead)
{
    CleanReuseState clean;   // the decoder count as shipped
    int lj92Clips = 0;
    for( const char *path : kClips )
    {
        uint64_t admitted[2] = { 0, 0 };
        bool lj92 = false;
        for( const int scoped : { 0, 1 } )
        {
            JobClip clip( path, false );
            lj92 = ( clip.video()->MLVI.videoClass & MLV_VIDEO_CLASS_FLAG_LJ92 ) != 0;
            mlvSetAnalysisFrameReuseMaxBytesForTesting( scoped ? -1 : 0 );
            mlvResetRawUint16PrefetchStats( clip.video() );   // opening the clip reads frames too, before any scope
            mlvResetAnalysisFrameReuseStatsForTesting();
            const AnalysisFrameReuseScope scope( clip.video() );
            for( const int f : { 0, 0, 0, 1 } ) (void)rawStage( clip, static_cast<uint64_t>( f ) );
            const uint64_t hits = reuseStats().hits;
            ASSERT_TRUE( scoped ? hits > 0 : hits == 0 );
            // A render the scope may not reuse (a playback preview, like a stage capture) starts no read-ahead either.
            processingSetPlaybackPreviewMode( 1 );
            (void)rawStage( clip, 1 );
            processingSetPlaybackPreviewMode( 0 );
            ASSERT_TRUE( reuseStats().hits == hits );
            mlvRawUint16PrefetchStats_t stats;
            getMlvRawUint16PrefetchStats( clip.video(), &stats );
            admitted[scoped] = stats.admitted_requests;
        }
        mlvSetAnalysisFrameReuseMaxBytesForTesting( -1 );
        std::printf( "[raw-reuse] A7 %s lj92=%d: admitted requests %llu with reuse off, %llu in a scope\n", path, lj92 ? 1 : 0,
                     static_cast<unsigned long long>( admitted[0] ), static_cast<unsigned long long>( admitted[1] ) );
        if( !lj92 ) continue;
        ++lj92Clips;
        ASSERT_TRUE( admitted[0] > 0 );
        ASSERT_TRUE( admitted[1] == 0 );
    }
    ASSERT_TRUE( lj92Clips > 0 );
}

TEST(ThumbnailRawReuse, A8OnlyTheScopesThreadAndClipShare)
{
    CleanReuseState clean;
    for( const char *path : kClips )
    {
        JobClip clip( path, true );
        std::vector<float> plain;
        for( int i = 0; i < 2; ++i ) plain = rawStage( clip, 0 );
        const size_t pixels = plain.size();
        std::vector<uint16_t> isolatedPlain( pixels, 0 );
        ASSERT_EQ( 0, getMlvRawFrameProcessedUint16Direct( clip.video(), 0, isolatedPlain.data(), nullptr ) );

        mlvResetAnalysisFrameReuseStatsForTesting();
        const AnalysisFrameReuseScope scope( clip.video() );
        (void)rawStage( clip, 0 );
        ASSERT_TRUE( sameFrame( plain, rawStage( clip, 0 ) ) );
        ASSERT_EQ( 1, static_cast<int>( reuseStats().hits ) );
        ASSERT_EQ( 1, static_cast<int>( reuseStats().stores ) );

        // Another thread, the same clip object: joined before this thread goes on.
        std::vector<float> elsewhere;
        mlvAnalysisFrameReuseStats_t elsewhereStats;
        int elsewhereRuns = 0;
        std::thread other( [&]()
        {
            llrpResetDebugRunCount();
            elsewhere = rawStage( clip, 0 );
            elsewhereRuns = static_cast<int>( llrpGetDebugRunCount() );
            elsewhereStats = reuseStats();
        } );
        other.join();
        ASSERT_TRUE( sameFrame( plain, elsewhere ) );
        ASSERT_EQ( 1, elsewhereRuns );
        ASSERT_EQ( 0, elsewhereStats.scope_active );
        ASSERT_EQ( 0, static_cast<int>( elsewhereStats.hits + elsewhereStats.stores ) );

        // This thread, another object of the same file: each render runs, and gives what that object gives without a scope.
        {
            JobClip second( path, true );
            std::vector<float> secondFrame;
            llrpResetDebugRunCount();
            for( int i = 0; i < 2; ++i ) secondFrame = rawStage( second, 0 );
            ASSERT_EQ( 2, static_cast<int>( llrpGetDebugRunCount() ) );
            ASSERT_TRUE( sameFrame( plain, secondFrame ) );
        }

        // The isolated route, the scope's own clip and thread: its own pixels, every time.
        std::vector<uint16_t> isolated( pixels, 0 );
        llrpResetDebugRunCount();
        ASSERT_EQ( 0, getMlvRawFrameProcessedUint16Direct( clip.video(), 0, isolated.data(), nullptr ) );
        ASSERT_EQ( 1, static_cast<int>( llrpGetDebugRunCount() ) );
        ASSERT_TRUE( isolated == isolatedPlain );

        // None of that touched the counters or the kept frame.
        ASSERT_EQ( 1, static_cast<int>( reuseStats().hits ) );
        ASSERT_EQ( 1, static_cast<int>( reuseStats().stores ) );
        ASSERT_TRUE( sameFrame( plain, rawStage( clip, 0 ) ) );
        ASSERT_EQ( 2, static_cast<int>( reuseStats().hits ) );
        std::printf( "[raw-reuse] A8 %s: no hit on another thread, on another object or on the isolated route\n", path );
    }
}

// A stage that could not load its file or get its memory leaves the pixels alone and says nothing, and the next run tries
// again. So no run with such a stage on is kept, whether it worked or not.
TEST(ThumbnailRawReuse, A9AStageThatCanFailSilentlyIsNotKept)
{
    CleanReuseState clean;
    JobClip clip( kClips[0], true );
    llrawprocObject_t *raw = clip.video()->llrawproc;
    QByteArray darkFrame = repo_file_path( QString::fromLatin1( kClips[0] ) ).toLocal8Bit();
    llrpInitDarkFrameExtFileName( clip.video(), darkFrame.data() );
    const AnalysisFrameReuseScope scope( clip.video() );
    const auto newHits = [&]( int renders )
    {
        const uint64_t hits = reuseStats().hits;
        for( int i = 0; i < renders; ++i ) (void)rawStage( clip, 0 );
        return static_cast<int>( reuseStats().hits - hits );
    };
    ASSERT_TRUE( newHits( 3 ) > 0 );
    llrpSetDarkFrameMode( clip.video(), 1 );   // the external file named above
    const int dark = newHits( 4 );
    llrpSetDarkFrameMode( clip.video(), 0 );
    raw->pattern_noise = 1;
    const int pattern = newHits( 4 );
    raw->pattern_noise = 0;
    raw->chroma_smooth = 2;
    const int chroma = newHits( 4 );
    raw->chroma_smooth = 0;
    std::printf( "[raw-reuse] A9 hits with a dark frame=%d, pattern noise=%d, chroma smooth=%d\n", dark, pattern, chroma );
    ASSERT_EQ( 0, dark );
    ASSERT_EQ( 0, pattern );
    ASSERT_EQ( 0, chroma );
    ASSERT_TRUE( newHits( 4 ) > 0 );
}

// A CinemaDNG folder's frame is opened by every decode, so a file replaced or removed between two renders shows. The file
// here is made up, one value everywhere.
TEST(ThumbnailRawReuse, A10ADngFolderFrameIsReadEveryTime)
{
    CleanReuseState clean;
    constexpr int kSide = 16;
    constexpr int kPayload = kSide * kSide * 2;
    QTemporaryDir folder;
    ASSERT_TRUE( folder.isValid() );
    const QString name = folder.filePath( "000000.dng" );
    const auto writeFrame = [&]( uint16_t sample )
    {
        QByteArray bytes( 512 + kPayload, '\0' );
        const auto put = [&bytes]( int offset, uint32_t value, int size )
        {
            for( int i = 0; i < size; ++i ) bytes[offset + i] = static_cast<char>( ( value >> ( 8 * i ) ) & 0xffu );
        };
        const uint32_t entries[][4] = {   // tag, type, count, value
            { 256, 4, 1, kSide }, { 257, 4, 1, kSide }, { 258, 3, 1, 16 }, { 259, 3, 1, 1 }, { 262, 3, 1, 32803 },
            { 273, 4, 1, 512 }, { 277, 3, 1, 1 }, { 278, 3, 1, kSide }, { 279, 4, 1, kPayload }, { 284, 3, 1, 1 },
            { 33421, 3, 2, 0x00020002u }, { 33422, 1, 4, 0x02010100u }, { 50708, 2, 10, 256 },
        };
        const int count = static_cast<int>( sizeof( entries ) / sizeof( entries[0] ) );
        put( 0, 0x002a4949u, 4 );
        put( 4, 8, 4 );
        put( 8, static_cast<uint32_t>( count ), 2 );
        for( int i = 0; i < count; ++i )
        {
            put( 10 + i * 12, entries[i][0], 2 );
            put( 12 + i * 12, entries[i][1], 2 );
            put( 14 + i * 12, entries[i][2], 4 );
            put( 18 + i * 12, entries[i][3], 4 );
        }
        bytes.replace( 256, 9, "Synthetic" );
        for( int i = 0; i < kSide * kSide; ++i ) put( 512 + 2 * i, sample, 2 );
        QFile file( name );
        ASSERT_TRUE( file.open( QIODevice::WriteOnly ) );
        ASSERT_EQ( static_cast<int>( bytes.size() ), static_cast<int>( file.write( bytes ) ) );
    };
    writeFrame( 0x1111 );
    int err = MLV_ERR_NONE;
    char message[256] = {};
    QByteArray folderPath = folder.path().toLocal8Bit();
    mlvObject_t *video = initMlvObjectWithDngFolder( folderPath.data(), MLV_OPEN_FULL, &err, message );
    ASSERT_TRUE( video != nullptr );
    const std::unique_ptr<mlvObject_t, void ( * )( mlvObject_t * )> owner( video, freeMlvObject );
    if( err != MLV_ERR_NONE ) std::printf( "[raw-reuse] A10 open: %s\n", message );
    ASSERT_EQ( MLV_ERR_NONE, err );
    llrpSetFixRawMode( video, 0 );
    video->llrawproc->vertical_stripes = 0;   // so that nothing but the folder keeps this frame from being kept
    video->llrawproc->focus_pixels = 0;
    video->llrawproc->bad_pixels = 0;

    std::vector<uint16_t> out( kSide * kSide, 0 );
    const AnalysisFrameReuseScope scope( video );
    for( int i = 0; i < 2; ++i ) ASSERT_EQ( 0, getMlvRawFrameProcessedUint16( video, 0, out.data(), nullptr ) );
    ASSERT_TRUE( out[0] == 0x1111 );
    writeFrame( 0x2222 );
    ASSERT_EQ( 0, getMlvRawFrameProcessedUint16( video, 0, out.data(), nullptr ) );
    ASSERT_TRUE( out[0] == 0x2222 );
    ASSERT_TRUE( QFile::remove( name ) );
    ASSERT_TRUE( getMlvRawFrameProcessedUint16( video, 0, out.data(), nullptr ) != 0 );
    ASSERT_EQ( 0, static_cast<int>( reuseStats().hits + reuseStats().stores ) );
}

TEST(ThumbnailRawReuse, A11AHitReportsNoDecodeAndNoRawStageRun)
{
    CleanReuseState clean;
    JobClip clip( kClips[0], true );
    const AnalysisFrameReuseScope scope( clip.video() );
    (void)rawStage( clip, 0 );
    ASSERT_EQ( MLV_RAW_UINT16_SOURCE_DIRECT, getMlvLastRawUint16Source() );
    ASSERT_EQ( static_cast<int>( LLRP_DUAL_ISO_OUTCOME_APPLIED ), llrpGetLastDualIsoOutcome() );
    for( int i = 0; i < 4 && reuseStats().hits == 0; ++i ) (void)rawStage( clip, 0 );
    ASSERT_EQ( 1, static_cast<int>( reuseStats().hits ) );
    ASSERT_EQ( MLV_RAW_UINT16_SOURCE_NONE, getMlvLastRawUint16Source() );
    ASSERT_EQ( static_cast<int>( LLRP_DUAL_ISO_OUTCOME_UNKNOWN ), llrpGetLastDualIsoOutcome() );
    ASSERT_TRUE( llrpGetLastTotalMilliseconds() == 0.0 );
    ASSERT_TRUE( llrpGetLastSharedLockMilliseconds() == 0.0 );
}
