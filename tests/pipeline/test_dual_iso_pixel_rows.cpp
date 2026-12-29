// AUTO-DISO-PIXEL-RESCUE-1: a clip that holds Dual ISO rows but whose header does not say so opens as Dual ISO, through the
// real decoder. The clip is the suite's own committed Dual ISO fixture; its Dual ISO header is taken away in memory and the
// file is never written. These rows name nothing of the pixel check, so they also compile, and fail, without it. The rows on
// in-memory frames are in test_dual_iso_pixel_check_pipeline.cpp.
#include "../common/minitest.h"
#include "mlv_pipeline_fixture.h"

#include "../../src/batch/RawLevelsValidator.h"
#include "../../src/batch/ReceiptApplier.h"
#include "../../src/mlv/llrawproc/llrawproc.h"

#include <QString>

#include <cstdio>
#include <cstring>
#include <vector>

namespace
{

enum class Header
{
    Kept,        /* control: the header names the clip Dual ISO */
    NoBlock,     /* no Dual ISO block at all */
    ModeZero     /* the block is there and says mode 0 */
};

struct Run
{
    int mode = -1;
    int validity = -1;
    int outcome = -1;
    int bits = -1;
    int black = -1;
    int white = -1;
};

/* Opens the fixture with the header changed, applies a fresh receipt as batch does, and runs one decoded frame. */
Run openAndRun( Header header, uint32_t frame )
{
    Run run;
    MlvPipelineFixture fixture;
    QString error;
    ASSERT_TRUE( fixture.openTinyDualIso( &error ) );
    mlvObject_t *video = fixture.video();
    ASSERT_TRUE( frame < getMlvFrames( video ) );
    if( header == Header::NoBlock ) std::memset( &video->DISO, 0, sizeof( video->DISO ) );
    if( header == Header::ModeZero ) video->DISO.dualMode = 0;
    llrpSetDualIsoValidity( video, 0 );   // as at open: from the header
    ASSERT_EQ( header == Header::Kept ? DISO_VALID : DISO_INVALID, llrpGetDualIsoValidity( video ) );

    ReceiptSettings receipt;
    const rawlevels::Policy policy = rawlevels::importPolicy( true );
    ReceiptApplier::applyToMlv( &receipt, video, fixture.processing(), &policy );
    run.mode = llrpGetDualIsoMode( video );
    run.validity = llrpGetDualIsoValidity( video );

    std::vector<uint16_t> pixels( static_cast<size_t>( fixture.width() ) * static_cast<size_t>( fixture.height() ) );
    ASSERT_EQ( 0, getMlvRawFrameUint16( video, frame, pixels.data() ) );
    llrpResetLastRunTimingForCurrentThread();
    llrpResetLastOutputLevelsForCurrentThread();
    applyLLRawProcObject( video, pixels.data(), pixels.size() * sizeof( pixels[0] ) );
    run.outcome = llrpGetLastDualIsoOutcome();
    llrpLastOutputLevelsForCurrentThread( video, &run.bits, &run.black, &run.white );
    std::printf( "    header=%d frame=%u mode=%d validity=%d outcome=%d levels=%d/%d/%d\n", static_cast<int>( header ), frame,
                 run.mode, run.validity, run.outcome, run.bits, run.black, run.white );
    return run;
}

}

TEST(DualIsoPixelRows, AClipWithoutADualIsoBlockOpensInTheForcedMode)
{
    const Run run = openAndRun( Header::NoBlock, 0 );
    ASSERT_EQ( 1, run.mode );
    ASSERT_EQ( DISO_FORCED, run.validity );
}

TEST(DualIsoPixelRows, AClipWhoseDualIsoBlockSaysModeZeroOpensInTheForcedMode)
{
    const Run run = openAndRun( Header::ModeZero, 0 );
    ASSERT_EQ( 1, run.mode );
    ASSERT_EQ( DISO_FORCED, run.validity );
}

TEST(DualIsoPixelRows, EveryFrameOfTheFoundClipIsMergedToTheLevelsOfAMarkedClip)
{
    for( const uint32_t frame : { 0u, 1u } )
    {
        const Run marked = openAndRun( Header::Kept, frame );
        ASSERT_EQ( static_cast<int>( LLRP_DUAL_ISO_OUTCOME_APPLIED ), marked.outcome );
        const Run found = openAndRun( Header::NoBlock, frame );
        ASSERT_EQ( static_cast<int>( LLRP_DUAL_ISO_OUTCOME_APPLIED ), found.outcome );
        ASSERT_EQ( marked.bits, found.bits );
        ASSERT_EQ( marked.black, found.black );
        ASSERT_EQ( marked.white, found.white );
    }
}
