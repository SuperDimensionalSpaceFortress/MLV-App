// RAW-LEVELS-AUTO-DETECT-1: the RAW levels validate-and-fix step on the committed fixture ONLY
// (tests/fixtures/clips/tiny_dual_iso.mlv). Header rewrites and range compression happen in memory / through the reader
// seam; the file is never rewritten.
#include "../common/minitest.h"
#include "mlv_pipeline_fixture.h"
#include "../../src/batch/BatchContext.h"
#include "../../src/batch/RawLevelsValidator.h"
#include "../../src/batch/ReceiptApplier.h"
#include "../../src/batch/ReceiptSafety.h"
#include "../../platform/qt/ClipLoadOpen.h"
#include "../../platform/qt/ClipLoadWorker.h"
#include "../common/repo_paths.h"

#include <memory>
#include <thread>

#include <QString>
#include <QtGlobal>

#include <algorithm>
#include <cstdio>
#include <vector>

namespace
{

void printClip( const char *tag, mlvObject_t *video )
{
    std::printf( "[raw-levels] %s videoClass=0x%x bpp=%d header=%d/%d frames=%u res=%dx%d diso_validity=%d rawi_blocks=%u\n",
                 tag, video->MLVI.videoClass, getMlvBitdepth( video ), getMlvOriginalBlackLevel( video ),
                 getMlvOriginalWhiteLevel( video ), getMlvFrames( video ), video->RAWI.xRes, video->RAWI.yRes,
                 llrpGetDualIsoValidity( video ), video->rawi_block_count );
}

/* The fixture's own frames range-compressed from [header black, header white] onto [2048, 6000] with a clipping patch at
 * 6000 (the top-left 8 % of rows), as a restricted LJ92 clip with a wrong 2174/16200 header would read. */
rawlevels::FrameReader compressedReader( mlvObject_t *video, int fromBlack, int fromWhite )
{
    return [video, fromBlack, fromWhite]( uint32_t frame, uint16_t *buf ) -> bool
    {
        if( getMlvRawFrameUint16Uncached( video, frame, buf ) != 0 ) return false;
        const int w = video->RAWI.xRes;
        const int h = video->RAWI.yRes;
        const double scale = ( 6000.0 - 2048.0 ) / std::max( 1, fromWhite - fromBlack );
        for( int y = 0; y < h; ++y )
        {
            for( int x = 0; x < w; ++x )
            {
                uint16_t &v = buf[static_cast<size_t>( y ) * w + x];
                if( y < h * 8 / 100 ) { v = 6000; continue; }
                const double mapped = 2048.0 + ( static_cast<int>( v ) - fromBlack ) * scale;
                v = static_cast<uint16_t>( qBound( 1.0, mapped, 5990.0 ) );
            }
        }
        return true;
    };
}

void rewriteHeader( mlvObject_t *video, int black, int white, bool lj92 )
{
    video->RAWI.raw_info.black_level = black;
    video->RAWI.raw_info.white_level = white;
    video->original_black_level = black;
    video->original_white_level = white;
    if( lj92 ) video->MLVI.videoClass |= MLV_VIDEO_CLASS_FLAG_LJ92;
}

/* r5 (Grok G6): the ONE contract R3A9 pins. The receipt's pair after headless Look Assist is either the pair it had
 * before (both fields) or the header pair written out (black in tenths, both fields); never one of each. */
bool receiptNamesTheHeaderPair( int black, int white, int beforeBlack, int beforeWhite, int headerBlack, int headerWhite )
{
    return ( black == beforeBlack && white == beforeWhite ) || ( black == headerBlack * 10 && white == headerWhite );
}

}

TEST(RawLevelsPipeline, P1_FixtureAsIsIsUntouched)
{
    MlvPipelineFixture fixture;
    QString error;
    ASSERT_TRUE( fixture.openTinyDualIso( &error ) );
    mlvObject_t *video = fixture.video();
    printClip( "P1", video );
    const int headerBlack = getMlvOriginalBlackLevel( video );
    const int headerWhite = getMlvOriginalWhiteLevel( video );

    ReceiptSettings receipt;
    const rawlevels::Policy policy = rawlevels::importPolicy( true );
    ReceiptApplier::applyToMlv( &receipt, video, fixture.processing(), &policy );
    std::printf( "[raw-levels] P1 receipt=%d/%d source=%d verdict=%s\n", receipt.rawBlack(), receipt.rawWhite(),
                 receipt.rawLevelsSource(), receipt.rawLevelsVerdict().toLatin1().constData() );
    ASSERT_EQ( 1, receipt.rawLevelsSource() );
    ASSERT_FALSE( receipt.rawLevelsVerdict().contains( QStringLiteral( "corrected" ) ) );
    ASSERT_EQ( headerBlack * 10, receipt.rawBlack() );
    ASSERT_EQ( headerWhite, receipt.rawWhite() );
    ASSERT_EQ( headerBlack, static_cast<int>( getMlvBlackLevel( video ) ) );
    ASSERT_EQ( headerWhite, static_cast<int>( getMlvWhiteLevel( video ) ) );
}

TEST(RawLevelsPipeline, P2_WrongHeaderIsCorrectedAndTheRestrictedPathEngages)
{
    MlvPipelineFixture fixture;
    QString error;
    ASSERT_TRUE( fixture.openTinyDualIso( &error ) );
    mlvObject_t *video = fixture.video();
    const int realBlack = getMlvOriginalBlackLevel( video );
    const int realWhite = getMlvOriginalWhiteLevel( video );
    const bool fixtureIsLj92 = ( video->MLVI.videoClass & MLV_VIDEO_CLASS_FLAG_LJ92 ) != 0;
    const rawlevels::FrameReader reader = compressedReader( video, realBlack, realWhite );

    rewriteHeader( video, 2174, 16200, true );
    ReceiptSettings receipt;
    const rawlevels::Resolution r =
        rawlevels::resolveReceiptRawLevels( &receipt, video, rawlevels::importPolicy( true ), reader );
    std::printf( "[raw-levels] P2 %s\n", rawlevels::formatRawLevelsFields( r ).toLatin1().constData() );
    ASSERT_EQ( 1, receipt.rawLevelsSource() );
    ASSERT_EQ( 20480, receipt.rawBlack() );
    ASSERT_TRUE( receipt.rawWhite() >= 5990 && receipt.rawWhite() <= 6000 );

    // The restricted-lossless path keys on the LJ92 class and the white IN EFFECT (llrawproc reads raw_info.white_level):
    // with the validated white applied it is < 15000, with the wrong header it was not.
    ASSERT_TRUE( getMlvWhiteLevel( video ) >= 15000 );
    if( !fixtureIsLj92 ) video->MLVI.videoClass &= ~MLV_VIDEO_CLASS_FLAG_LJ92; // never decode a non-LJ92 payload as LJ92
    receipt.setDualIso( 1 );
    ReceiptApplier::applyToMlv( &receipt, video, fixture.processing(), nullptr );
    ASSERT_EQ( 2048, static_cast<int>( getMlvBlackLevel( video ) ) );
    ASSERT_TRUE( getMlvWhiteLevel( video ) >= 5990 && getMlvWhiteLevel( video ) <= 6000 );
    ASSERT_TRUE( getMlvWhiteLevel( video ) < 15000 );
    if( fixtureIsLj92 && llrpGetDualIsoValidity( video ) == DISO_VALID )
    {
        const int inputWhite = getMlvWhiteLevel( video );
        (void)fixture.renderFrame16( 0 );
        std::printf( "[raw-levels] P2 published dng_white_level=%d input white=%d\n",
                     video->llrawproc->dng_white_level, inputWhite );
        ASSERT_TRUE( video->llrawproc->dng_white_level > inputWhite );
    }
    else
    {
        std::printf( "[raw-levels] P2 render leg skipped: fixture lj92=%d diso_validity=%d\n",
                     fixtureIsLj92 ? 1 : 0, llrpGetDualIsoValidity( video ) );
    }
}

TEST(RawLevelsPipeline, P3_DefaultReaderIsTheUncachedUnpackNotLlrawproc)
{
    MlvPipelineFixture fixture;
    QString error;
    ASSERT_TRUE( fixture.openTinyDualIso( &error ) );
    ASSERT_TRUE( fixture.applyReceipt( &error ) );
    mlvObject_t *video = fixture.video();
    const size_t pixels = static_cast<size_t>( video->RAWI.xRes ) * video->RAWI.yRes;
    std::vector<uint16_t> viaReader( pixels, 0 );
    std::vector<uint16_t> uncached( pixels, 0 );
    std::vector<uint16_t> processed( pixels, 0 );
    ASSERT_TRUE( rawlevels::defaultReader( video )( 0, viaReader.data() ) );
    ASSERT_EQ( 0, getMlvRawFrameUint16Uncached( video, 0, uncached.data() ) );
    ASSERT_TRUE( viaReader == uncached );
    // with dual ISO processing on, llrawproc's output differs from the unpack the validator reads
    llrpSetDualIsoMode( video, 1 );
    llrpSetFixRawMode( video, 1 );
    int bitShift = 0;
    getMlvRawFrameProcessedUint16( video, 0, processed.data(), &bitShift );
    if( llrpGetDualIsoValidity( video ) == DISO_VALID ) ASSERT_TRUE( processed != viaReader );
    // and the decode counter sees the validator's reads as direct (uncached) decodes
    mlvResetRawUint16DecodeCountsForTesting( 1 );
    ReceiptSettings receipt;
    rawlevels::resolveReceiptRawLevels( &receipt, video, rawlevels::importPolicy( true ) );
    ASSERT_TRUE( mlvRawUint16DecodeCountForTesting( 0 ) >= 1 );
    mlvResetRawUint16DecodeCountsForTesting( 0 );
}

/* RAW-LEVELS-AUTO-DETECT-1 r10 (sol r9 blocker 7): an uncompressed frame whose indexed payload is shorter than its
 * geometry is not a measured sample. The decoder reads the geometry's packed size from the frame offset, so a short
 * extent would unpack the next block's bytes as pixels. The fixture is LJ92, so the row views it as a 16x16 uncompressed
 * 14-bit clip (448 packed bytes) whose frame 0 is indexed at 100 bytes: plenty of file bytes follow, so the decoder
 * itself succeeds. On 2c0434e8 the default reader returned true for that frame. */
TEST(RawLevelsPipeline, R10S7_AShortUncompressedExtentIsNotAMeasuredSample)
{
    MlvPipelineFixture fixture;
    QString error;
    ASSERT_TRUE( fixture.openTinyDualIso( &error ) );
    mlvObject_t *video = fixture.video();
    video->MLVI.videoClass &= ~MLV_VIDEO_CLASS_FLAG_LJ92;
    video->RAWI.xRes = 16;
    video->RAWI.yRes = 16;
    ASSERT_TRUE( video->video_index[0].frame_size >= 448u ); // control: the whole extent is readable as indexed
    std::vector<uint16_t> buf( 16 * 16 + 64, 0 );
    const bool whole = rawlevels::defaultReader( video )( 0, buf.data() );
    const uint32_t realSize = video->video_index[0].frame_size;
    video->video_index[0].frame_size = 100;
    const bool shortExtent = rawlevels::defaultReader( video )( 0, buf.data() );
    video->video_index[0].frame_size = realSize;
    std::printf( "[raw-levels] R10S7 whole=%d short=%d\n", whole ? 1 : 0, shortExtent ? 1 : 0 );
    ASSERT_TRUE( whole );
    ASSERT_FALSE( shortExtent );
}

TEST(RawLevelsPipeline, P4_GuiAndBatchResolveIdentically)
{
    ReceiptSettings viaBatch;
    ReceiptSettings viaGui;
    {
        MlvPipelineFixture fixture;
        QString error;
        ASSERT_TRUE( fixture.openTinyDualIso( &error ) );
        const rawlevels::Policy policy = rawlevels::importPolicy( BatchContext::rawLevelsValidate() );
        ReceiptApplier::applyToMlv( &viaBatch, fixture.video(), fixture.processing(), &policy );
    }
    {
        MlvPipelineFixture fixture;
        QString error;
        ASSERT_TRUE( fixture.openTinyDualIso( &error ) );
        // setSliders: the sanitizer, then the resolver with the GUI's policy (rawLevelsValidateOnImport default true)
        receiptSanitizeClipLocalDualIsoState( &viaGui, fixture.video() );
        rawlevels::resolveReceiptRawLevels( &viaGui, fixture.video(), rawlevels::importPolicy( true ) );
    }
    ASSERT_EQ( viaBatch.rawBlack(), viaGui.rawBlack() );
    ASSERT_EQ( viaBatch.rawWhite(), viaGui.rawWhite() );
    ASSERT_EQ( viaBatch.rawLevelsSource(), viaGui.rawLevelsSource() );
    ASSERT_EQ( viaBatch.rawLevelsHeaderBlack(), viaGui.rawLevelsHeaderBlack() );
    ASSERT_EQ( viaBatch.rawLevelsHeaderWhite(), viaGui.rawLevelsHeaderWhite() );
    ASSERT_EQ( viaBatch.rawLevelsMeasuredBlack(), viaGui.rawLevelsMeasuredBlack() );
    ASSERT_EQ( viaBatch.rawLevelsMeasuredWhite(), viaGui.rawLevelsMeasuredWhite() );
    ASSERT_TRUE( viaBatch.rawLevelsVerdict() == viaGui.rawLevelsVerdict() );
}

TEST(RawLevelsPipeline, P5_HandSetLevelsSurviveReopenAndLookAssist)
{
    qunsetenv( "MLVAPP_NO_LOOK_ASSIST" );
    MlvPipelineFixture fixture;
    QString error;
    ASSERT_TRUE( fixture.openTinyDualIso( &error ) );
    mlvObject_t *video = fixture.video();
    printClip( "P5", video );
    ReceiptSettings &receipt = fixture.receipt();
    receipt.setRawLevelsSource( rawlevels::SourceUser );
    receipt.setRawBlack( 20480 );
    receipt.setRawWhite( 6000 );
    const rawlevels::Policy policy = rawlevels::importPolicy( true );
    ReceiptApplier::applyToMlv( &receipt, video, fixture.processing(), &policy ); // sanitizer + resolver + levels
    ASSERT_EQ( 20480, receipt.rawBlack() );
    ASSERT_EQ( 6000, receipt.rawWhite() );
    ASSERT_EQ( 2, receipt.rawLevelsSource() );
    ASSERT_EQ( 6000, static_cast<int>( getMlvWhiteLevel( video ) ) );

    receipt.setLookAssistEnabled( true );
    receipt.setLookAssistBaselineValid( false );
    ReceiptApplier::applyHeadlessLookAssist( &receipt, video, fixture.processing(), 0 );
    ASSERT_EQ( 20480, receipt.rawBlack() );
    ASSERT_EQ( 6000, receipt.rawWhite() );
    ASSERT_EQ( 6000, static_cast<int>( getMlvWhiteLevel( video ) ) );
    // a second pass restores the baseline it captured: still the hand-set levels
    ReceiptApplier::applyHeadlessLookAssist( &receipt, video, fixture.processing(), 0 );
    ASSERT_EQ( 20480, receipt.rawBlack() );
    ASSERT_EQ( 6000, receipt.rawWhite() );
}

TEST(RawLevelsPipeline, P6_AutoCorrectedLevelsSurviveLookAssistAndBecomeTheBaseline)
{
    qunsetenv( "MLVAPP_NO_LOOK_ASSIST" );
    MlvPipelineFixture fixture;
    QString error;
    ASSERT_TRUE( fixture.openTinyDualIso( &error ) );
    mlvObject_t *video = fixture.video();
    ReceiptSettings &receipt = fixture.receipt();
    // an auto result stamped for this clip (the validator's version and header): reused, never re-measured.
    // r12 (sol r9 B5): only a stamp THIS process measured is reused, so the auto result comes from an in-process resolve
    // (P2's wrong 2174/16200 header over the fixture's frames range-compressed onto 2048..6000), not a hand-built receipt.
    const rawlevels::FrameReader reader =
        compressedReader( video, getMlvOriginalBlackLevel( video ), getMlvOriginalWhiteLevel( video ) );
    rewriteHeader( video, 2174, 16200, true );
    const int headerBlack = getMlvOriginalBlackLevel( video );
    const int headerWhite = getMlvOriginalWhiteLevel( video );
    const rawlevels::Resolution setup =
        rawlevels::resolveReceiptRawLevels( &receipt, video, rawlevels::importPolicy( true ), reader );
    std::printf( "[raw-levels] P6 setup %s\n", rawlevels::formatRawLevelsFields( setup ).toLatin1().constData() );
    ASSERT_EQ( rawlevels::SourceAuto, receipt.rawLevelsSource() );
    ASSERT_TRUE( receipt.rawLevelsVerdict() == QStringLiteral( "b=corrected w=corrected" ) );
    const int correctedBlackX10 = receipt.rawBlack();
    const int correctedWhite = receipt.rawWhite();
    ASSERT_TRUE( correctedBlackX10 != headerBlack * 10 && correctedWhite != headerWhite );
    const rawlevels::Policy policy = rawlevels::importPolicy( true );
    mlvResetRawUint16DecodeCountsForTesting( 1 );
    ReceiptApplier::applyToMlv( &receipt, video, fixture.processing(), &policy );
    ASSERT_EQ( 0u, mlvRawUint16DecodeCountForTesting( 0 ) );
    mlvResetRawUint16DecodeCountsForTesting( 0 );

    receipt.setLookAssistEnabled( true );
    receipt.setLookAssistBaselineValid( false );
    ReceiptApplier::applyHeadlessLookAssist( &receipt, video, fixture.processing(), 0 );
    ASSERT_EQ( correctedBlackX10, receipt.rawBlack() );
    ASSERT_EQ( correctedWhite, receipt.rawWhite() );
    ASSERT_EQ( correctedWhite, static_cast<int>( getMlvWhiteLevel( video ) ) );
    if( receipt.lookAssistBaselineValid() )
    {
        ASSERT_EQ( correctedBlackX10, receipt.lookAssistBaselineRawBlack() );
        ASSERT_EQ( correctedWhite, receipt.lookAssistBaselineRawWhite() );
    }
}

// r2 (adversary a054d98f A11): an auto-corrected receipt saved with Raw Fix OFF renders the HEADER levels in batch, as the
// GUI's level handlers do (getMlvOriginal*Level whenever Raw Fix is off).
TEST(RawLevelsPipeline, R2A11_RawFixOffAppliesTheHeaderLikeTheGui)
{
    MlvPipelineFixture fixture;
    QString error;
    ASSERT_TRUE( fixture.openTinyDualIso( &error ) );
    mlvObject_t *video = fixture.video();
    const int headerBlack = getMlvOriginalBlackLevel( video );
    const int headerWhite = getMlvOriginalWhiteLevel( video );
    ReceiptSettings receipt;
    receipt.setRawFixesEnabled( false );
    receipt.setRawLevelsSource( rawlevels::SourceAuto );
    receipt.setRawLevelsHeaderBlack( headerBlack );
    receipt.setRawLevelsHeaderWhite( headerWhite );
    receipt.setRawLevelsValidatorVersion( rawlevels::kValidatorVersion );
    receipt.setRawLevelsVerdict( QStringLiteral( "b=corrected w=corrected" ) );
    receipt.setRawLevelsClipKey( rawlevels::clipKey( video ) );
    receipt.setRawLevelsMeasuredBlack( headerBlack + 1 );
    receipt.setRawLevelsMeasuredWhite( headerWhite - 200 );
    receipt.setRawBlack( ( headerBlack + 1 ) * 10 );
    receipt.setRawWhite( headerWhite - 200 );
    const rawlevels::Policy policy = rawlevels::importPolicy( true );
    ReceiptApplier::applyToMlv( &receipt, video, fixture.processing(), &policy );
    std::printf( "[raw-levels] R2A11 header=%d/%d in effect=%d/%d receipt=%d/%d\n", headerBlack, headerWhite,
                 static_cast<int>( getMlvBlackLevel( video ) ), static_cast<int>( getMlvWhiteLevel( video ) ),
                 receipt.rawBlack(), receipt.rawWhite() );
    ASSERT_EQ( headerBlack, static_cast<int>( getMlvBlackLevel( video ) ) );
    ASSERT_EQ( headerWhite, static_cast<int>( getMlvWhiteLevel( video ) ) );
    // the receipt keeps its corrected pair (turning Raw Fix back on applies it)
    ASSERT_EQ( ( headerBlack + 1 ) * 10, receipt.rawBlack() );
    ASSERT_EQ( headerWhite - 200, receipt.rawWhite() );
}

TEST(RawLevelsPipeline, P7_NoRawLevelsValidateMeansNoMeasurement)
{
    const bool saved = BatchContext::rawLevelsValidate();
    BatchContext::setRawLevelsValidate( false ); // what --no-raw-levels-validate sets
    MlvPipelineFixture fixture;
    QString error;
    ASSERT_TRUE( fixture.openTinyDualIso( &error ) );
    ReceiptSettings receipt;
    const rawlevels::Policy policy = rawlevels::importPolicy( BatchContext::rawLevelsValidate() );
    mlvResetRawUint16DecodeCountsForTesting( 1 );
    ReceiptApplier::applyToMlv( &receipt, fixture.video(), fixture.processing(), &policy );
    uint32_t decodes = 0;
    for( uint32_t f = 0; f < getMlvFrames( fixture.video() ); ++f ) decodes += mlvRawUint16DecodeCountForTesting( f );
    mlvResetRawUint16DecodeCountsForTesting( 0 );
    BatchContext::setRawLevelsValidate( saved );
    ASSERT_EQ( 0u, decodes );
    ASSERT_EQ( rawlevels::SourceValidationOff, receipt.rawLevelsSource() );
    ASSERT_EQ( 0, receipt.rawLevelsValidatorVersion() );
    ASSERT_EQ( -1, receipt.rawBlack() );
    ASSERT_EQ( -1, receipt.rawWhite() );
}

// r3 (adversary f89f0590 A9, Raw Fix off half): with Raw Fix OFF the GUI renders the header pair whatever Look Assist puts
// on the sliders, so headless Look Assist leaves the runtime levels (and the receipt's) at the header too, even when the
// header black is out of the range its auto-correction accepts.
TEST(RawLevelsPipeline, R3A9_RawFixOffLookAssistLeavesTheHeaderLevels)
{
    qunsetenv( "MLVAPP_NO_LOOK_ASSIST" );
    MlvPipelineFixture fixture;
    QString error;
    ASSERT_TRUE( fixture.openTinyDualIso( &error ) );
    mlvObject_t *video = fixture.video();
    const int headerWhite = getMlvOriginalWhiteLevel( video );
    const int factor = rawlevels::levelScale( getMlvBitdepth( video ) );
    const int outOfRangeBlack = 2300 / factor;   // above the 2200 the auto-correction accepts
    rewriteHeader( video, outOfRangeBlack, headerWhite, false );
    ReceiptSettings &receipt = fixture.receipt();
    receipt.setRawFixesEnabled( false );
    const rawlevels::Policy policy = rawlevels::importPolicy( true );
    ReceiptApplier::applyToMlv( &receipt, video, fixture.processing(), &policy );
    ASSERT_EQ( outOfRangeBlack, static_cast<int>( getMlvBlackLevel( video ) ) );
    const int receiptBlackBefore = receipt.rawBlack();
    const int receiptWhiteBefore = receipt.rawWhite();

    receipt.setLookAssistEnabled( true );
    receipt.setLookAssistBaselineValid( false );
    ReceiptApplier::applyHeadlessLookAssist( &receipt, video, fixture.processing(), 0 );
    std::printf( "[raw-levels] R3A9 header=%d/%d in effect=%d/%d receipt=%d/%d\n", outOfRangeBlack, headerWhite,
                 static_cast<int>( getMlvBlackLevel( video ) ), static_cast<int>( getMlvWhiteLevel( video ) ),
                 receipt.rawBlack(), receipt.rawWhite() );
    ASSERT_EQ( outOfRangeBlack, static_cast<int>( getMlvBlackLevel( video ) ) );
    ASSERT_EQ( headerWhite, static_cast<int>( getMlvWhiteLevel( video ) ) );
    // r5 (Grok G6): the receipt names the header pair AS ONE PAIR. applyHeadlessLookAssist sets rawBlack and rawWhite
    // together (the baseline restore, the auto-fix and the skip restore each write both), so the pair is either unchanged
    // or the header written out (23000/6000 on the r3 run); a mixed pair is neither.
    std::printf( "[raw-levels] R3A9 receipt before=%d/%d after=%d/%d\n", receiptBlackBefore, receiptWhiteBefore,
                 receipt.rawBlack(), receipt.rawWhite() );
    ASSERT_TRUE( receiptNamesTheHeaderPair( receipt.rawBlack(), receipt.rawWhite(), receiptBlackBefore, receiptWhiteBefore,
                                            outOfRangeBlack, headerWhite ) );
}

// r5 (Grok G6) negative control: the pair predicate R3A9 asserts refuses every mixed receipt (one field unchanged and the
// other written out, or either one off by a code), so R3A9 cannot pass on a half-written pair.
TEST(RawLevelsPipeline, R5G6_AMixedReceiptPairFailsTheR3A9Contract)
{
    const int beforeBlack = -1;
    const int beforeWhite = -1;
    const int headerBlack = 2300;
    const int headerWhite = 6000;
    ASSERT_TRUE( receiptNamesTheHeaderPair( beforeBlack, beforeWhite, beforeBlack, beforeWhite, headerBlack, headerWhite ) );
    ASSERT_TRUE( receiptNamesTheHeaderPair( 23000, 6000, beforeBlack, beforeWhite, headerBlack, headerWhite ) );
    ASSERT_FALSE( receiptNamesTheHeaderPair( beforeBlack, 6000, beforeBlack, beforeWhite, headerBlack, headerWhite ) );
    ASSERT_FALSE( receiptNamesTheHeaderPair( 23000, beforeWhite, beforeBlack, beforeWhite, headerBlack, headerWhite ) );
    ASSERT_FALSE( receiptNamesTheHeaderPair( 23000, 5999, beforeBlack, beforeWhite, headerBlack, headerWhite ) );
    ASSERT_FALSE( receiptNamesTheHeaderPair( 23001, 6000, beforeBlack, beforeWhite, headerBlack, headerWhite ) );
    ASSERT_FALSE( receiptNamesTheHeaderPair( 2300, 6000, beforeBlack, beforeWhite, headerBlack, headerWhite ) );
}

// ---- r6: pass 6 (877fb79e) A5 and A6, on the adversary's inputs through the batch consumer ---------------------------

// pass 6 A5: a 14-bit clip whose header is 2048/2049 (a one-code gap). With Raw Fix off the GUI renders the header pair
// (on_horizontalSliderRaw*_valueChanged); with a header pin and Raw Fix on, the GUI's clamps (white >= black + 1, black <=
// white - 1) keep it too. Batch used to raise the white to 2050 in both.
TEST(RawLevelsPipeline, R6A5_TheLiteralHeaderPairReachesTheRuntimeUnchanged)
{
    for( int pass = 0; pass < 2; ++pass )
    {
        MlvPipelineFixture fixture;
        QString error;
        ASSERT_TRUE( fixture.openTinyDualIso( &error ) );
        mlvObject_t *video = fixture.video();
        rewriteHeader( video, 2048, 2049, false );
        ReceiptSettings receipt;
        receipt.setLookAssistEnabled( false );
        receipt.setRawBlack( 20480 );
        receipt.setRawWhite( 6000 );
        if( pass == 0 )
        {
            receipt.setRawFixesEnabled( false );                          // Raw Fix off over a saved Auto receipt
            receipt.setRawLevelsSource( rawlevels::SourceAuto );
        }
        else
        {
            receipt.setRawFixesEnabled( true );                           // the header pin control
            receipt.setRawLevelsSource( rawlevels::SourceHeaderPinned );
        }
        const rawlevels::Policy policy = rawlevels::importPolicy( true );
        ReceiptApplier::applyToMlv( &receipt, video, fixture.processing(), &policy );
        std::printf( "[raw-levels] R6A5 pass=%d in effect=%d/%d receipt=%d/%d\n", pass,
                     static_cast<int>( getMlvBlackLevel( video ) ), static_cast<int>( getMlvWhiteLevel( video ) ),
                     receipt.rawBlack(), receipt.rawWhite() );
        ASSERT_EQ( 2048, static_cast<int>( getMlvBlackLevel( video ) ) );
        ASSERT_EQ( 2049, static_cast<int>( getMlvWhiteLevel( video ) ) );
    }
    // property over gaps 1..4 and a wide one: a pinned header pair is applied exactly as the GUI's clamps leave it (both
    // unchanged whenever white >= black + 1)
    for( const int white : { 2049, 2050, 2051, 2052, 6000 } )
    {
        MlvPipelineFixture fixture;
        QString error;
        ASSERT_TRUE( fixture.openTinyDualIso( &error ) );
        mlvObject_t *video = fixture.video();
        rewriteHeader( video, 2048, white, false );
        ReceiptSettings receipt;
        receipt.setLookAssistEnabled( false );
        receipt.setRawLevelsSource( rawlevels::SourceHeaderPinned );
        const rawlevels::Policy policy = rawlevels::importPolicy( true );
        ReceiptApplier::applyToMlv( &receipt, video, fixture.processing(), &policy );
        std::printf( "[raw-levels] R6A5 pinned header 2048/%d in effect=%d/%d\n", white,
                     static_cast<int>( getMlvBlackLevel( video ) ), static_cast<int>( getMlvWhiteLevel( video ) ) );
        ASSERT_EQ( 2048, static_cast<int>( getMlvBlackLevel( video ) ) );
        ASSERT_EQ( white, static_cast<int>( getMlvWhiteLevel( video ) ) );
    }
}

// pass 6 A6: a 14-bit clip's pasted pair (500.0 / 12000, source Pasted) on a 12-bit target (header 512/3800), Raw Fix on,
// validation off. The GUI's white slider spans 0 .. 4095 on a 12-bit clip (initRawBlackAndWhite), so the GUI applies
// 500.0 / 4095; batch used to apply 12000.
TEST(RawLevelsPipeline, R6A6_APastedPairIsAppliedWithinTheTargetsNativeRange)
{
    MlvPipelineFixture fixture;
    QString error;
    ASSERT_TRUE( fixture.openTinyDualIso( &error ) );
    mlvObject_t *video = fixture.video();
    rewriteHeader( video, 512, 3800, false );
    video->RAWI.raw_info.bits_per_pixel = 12;
    ASSERT_EQ( 12, getMlvBitdepth( video ) );
    ReceiptSettings receipt;
    receipt.setLookAssistEnabled( false );
    receipt.setRawFixesEnabled( true );
    receipt.setRawLevelsSource( rawlevels::SourcePasted );
    receipt.setRawBlack( 5000 );
    receipt.setRawWhite( 12000 );
    const rawlevels::Policy policy = rawlevels::importPolicy( false );   // --no-raw-levels-validate
    ReceiptApplier::applyToMlv( &receipt, video, fixture.processing(), &policy );
    std::printf( "[raw-levels] R6A6 in effect=%d/%d receipt=%d/%d source=%d\n",
                 static_cast<int>( getMlvBlackLevel( video ) ), static_cast<int>( getMlvWhiteLevel( video ) ),
                 receipt.rawBlack(), receipt.rawWhite(), receipt.rawLevelsSource() );
    ASSERT_EQ( 4095, static_cast<int>( getMlvWhiteLevel( video ) ) );
    ASSERT_EQ( 500, static_cast<int>( getMlvBlackLevel( video ) ) );
}

// r6 pass 7 (b6d19a48) A2: on a 10-bit clip (header 128/1000) a pasted 2048.0 / 6000 is capped to 1023.0 / 1023; the GUI's
// white slider cannot rise above 1023 and its black handler lowers black below the white, so the GUI applies 1022 / 1023.
// Batch used to raise the white to 1024, past the native range.
TEST(RawLevelsPipeline, R6P7A2_ACappedPairStaysInsideTheNativeRange)
{
    MlvPipelineFixture fixture;
    QString error;
    ASSERT_TRUE( fixture.openTinyDualIso( &error ) );
    mlvObject_t *video = fixture.video();
    rewriteHeader( video, 128, 1000, false );
    video->RAWI.raw_info.bits_per_pixel = 10;
    ASSERT_EQ( 10, getMlvBitdepth( video ) );
    ReceiptSettings receipt;
    receipt.setLookAssistEnabled( false );
    receipt.setRawFixesEnabled( true );
    receipt.setRawLevelsSource( rawlevels::SourcePasted );
    receipt.setRawBlack( 20480 );
    receipt.setRawWhite( 6000 );
    const rawlevels::Policy policy = rawlevels::importPolicy( false );
    ReceiptApplier::applyToMlv( &receipt, video, fixture.processing(), &policy );
    std::printf( "[raw-levels] R6P7A2 in effect=%d/%d\n", static_cast<int>( getMlvBlackLevel( video ) ),
                 static_cast<int>( getMlvWhiteLevel( video ) ) );
    ASSERT_EQ( 1023, static_cast<int>( getMlvWhiteLevel( video ) ) );
    ASSERT_EQ( 1022, static_cast<int>( getMlvBlackLevel( video ) ) );
}

// r17 (adversary 25011b28 A12): with Raw Fix OFF the GUI's level handlers send the clip's ORIGINAL pair straight to
// setMlvWhiteLevel / setMlvBlackLevel (MainWindow's Raw Fix off branch), with no slider range in between. On a 12-bit clip
// with header 512 / 5000 (white above the native 4095) and a receipt 5120 / 4000 with rawFixesEnabled 0, batch selected the
// original 5000 and then clamped it to 4095. Sibling: an original black above the native range was clamped the same way.
TEST(RawLevelsPipeline, R17A12_RawFixOffAppliesTheOriginalPairUnclamped)
{
    MlvPipelineFixture fixture;
    QString error;
    ASSERT_TRUE( fixture.openTinyDualIso( &error ) );
    mlvObject_t *video = fixture.video();
    rewriteHeader( video, 512, 5000, false );
    video->RAWI.raw_info.bits_per_pixel = 12;
    ASSERT_EQ( 12, getMlvBitdepth( video ) );
    ReceiptSettings receipt;
    receipt.setLookAssistEnabled( false );
    receipt.setRawFixesEnabled( false );
    receipt.setRawBlack( 5120 );
    receipt.setRawWhite( 4000 );
    const rawlevels::Policy policy = rawlevels::importPolicy( true );
    ReceiptApplier::applyToMlv( &receipt, video, fixture.processing(), &policy );
    std::printf( "[raw-levels] R17A12 in effect=%d/%d receipt=%d/%d\n", static_cast<int>( getMlvBlackLevel( video ) ),
                 static_cast<int>( getMlvWhiteLevel( video ) ), receipt.rawBlack(), receipt.rawWhite() );
    ASSERT_EQ( 5000, static_cast<int>( getMlvWhiteLevel( video ) ) );
    ASSERT_EQ( 512, static_cast<int>( getMlvBlackLevel( video ) ) );

    // sibling: an original black above the native range (12-bit header 4500 / 5000)
    MlvPipelineFixture second;
    ASSERT_TRUE( second.openTinyDualIso( &error ) );
    mlvObject_t *v2 = second.video();
    rewriteHeader( v2, 4500, 5000, false );
    v2->RAWI.raw_info.bits_per_pixel = 12;
    ReceiptSettings r2;
    r2.setLookAssistEnabled( false );
    r2.setRawFixesEnabled( false );
    r2.setRawBlack( 5120 );
    r2.setRawWhite( 4000 );
    ReceiptApplier::applyToMlv( &r2, v2, second.processing(), &policy );
    std::printf( "[raw-levels] R17A12 sibling in effect=%d/%d\n", static_cast<int>( getMlvBlackLevel( v2 ) ),
                 static_cast<int>( getMlvWhiteLevel( v2 ) ) );
    ASSERT_EQ( 4500, static_cast<int>( getMlvBlackLevel( v2 ) ) );
    ASSERT_EQ( 5000, static_cast<int>( getMlvWhiteLevel( v2 ) ) );
}

namespace
{

/* r13 (fable r12 B1 / opus key3 r12 B1): the levels the default batch route leaves in effect after headless Look Assist,
 * for the fixture opened as a 5D2 (canonical black 1792 at 14 bits) with an out-of-range header black (2300 at 14 bits).
 * The fixture's own low tail sits near 2047, so nothing confirms 1792 and the validator ABSTAINS on the black; its white
 * has no clipped highlights. `validated` = the batch route with validation on (applyToMlv with the import policy, as
 * BatchRunner calls it); otherwise the route as fork/master ran it (no resolver), which is also what the unwired GUI
 * (master code, Look Assist on) renders. */
struct AbstainRoute
{
    int black = -1;
    int white = -1;
    int receiptBlack = -1;
    int source = -1;
    QString verdict;
    bool lookAssistApplied = false;
    int headerBlack = -1;
    int headerWhite = -1;
    int canonical = -1;
};

AbstainRoute runOutOfRangeBlackRoute( bool validated )
{
    AbstainRoute out;
    qunsetenv( "MLVAPP_NO_LOOK_ASSIST" );
    MlvPipelineFixture fixture;
    QString error;
    if( !fixture.openTinyDualIso( &error ) ) return out;
    mlvObject_t *video = fixture.video();
    const int factor = rawlevels::levelScale( getMlvBitdepth( video ) );
    video->IDNT.cameraModel = 0x80000218;   // 5D2: canonical black 1792 / factor
    out.headerBlack = 2300 / factor;         // above the 2200 Look Assist's correction accepts
    out.headerWhite = getMlvOriginalWhiteLevel( video );
    out.canonical = rawlevels::canonicalBlack( getMlvCameraModel( video ), getMlvBitdepth( video ) );
    rewriteHeader( video, out.headerBlack, out.headerWhite, false );
    ReceiptSettings &receipt = fixture.receipt();
    receipt.setRawFixesEnabled( true );      // the shipped defaults: Raw Fix on, Look Assist on
    receipt.setLookAssistEnabled( true );
    receipt.setLookAssistBaselineValid( false );
    const rawlevels::Policy policy = rawlevels::importPolicy( true );
    ReceiptApplier::applyToMlv( &receipt, video, fixture.processing(), validated ? &policy : nullptr );
    out.verdict = receipt.rawLevelsVerdict();
    out.source = receipt.rawLevelsSource();
    out.lookAssistApplied = ReceiptApplier::applyHeadlessLookAssist( &receipt, video, fixture.processing(), 0 );
    out.black = static_cast<int>( getMlvBlackLevel( video ) );
    out.white = static_cast<int>( getMlvWhiteLevel( video ) );
    out.receiptBlack = receipt.rawBlack();
    return out;
}

}

// r13 (fable r12 B1 / opus key3 r12 B1, catalogue rows validator-abstain-suppresses-legacy-fix and look-assist-ownership):
// an ABSTAINING validator decided nothing, so it must not take the levels from Look Assist. With validation on (the
// default), the out-of-range header black gets fork/master's canonical-black correction exactly as without the resolver.
// aea852b2 stamped the abstention SourceAuto, Look Assist's auto fix returned early, and the header black 2300 stayed.
TEST(RawLevelsPipeline, R13B1_AnAbstainingValidatorLeavesLookAssistsCanonicalBlack)
{
    const AbstainRoute master = runOutOfRangeBlackRoute( false );
    const AbstainRoute batch = runOutOfRangeBlackRoute( true );
    std::printf( "[raw-levels] R13B1 header=%d/%d canonical=%d master in effect=%d/%d la=%d | validated in effect=%d/%d "
                 "receipt black=%d source=%d la=%d verdict=%s\n",
                 batch.headerBlack, batch.headerWhite, batch.canonical, master.black, master.white,
                 master.lookAssistApplied ? 1 : 0, batch.black, batch.white, batch.receiptBlack, batch.source,
                 batch.lookAssistApplied ? 1 : 0, batch.verdict.toLatin1().constData() );
    ASSERT_TRUE( batch.headerBlack > 0 );
    // the input really is an abstention on the black (the fixture's low tail is not at the 5D2's 1792)
    ASSERT_TRUE( batch.verdict.startsWith( QStringLiteral( "b=abstain:" ) ) );
    // the route fork/master ran corrects the out-of-range header black to the canonical one (non-vacuous control)
    ASSERT_EQ( batch.canonical, master.black );
    // ... and so does the validated route: the abstention owns nothing
    ASSERT_EQ( batch.canonical, batch.black );
    ASSERT_EQ( batch.canonical * 10, batch.receiptBlack );
    ASSERT_EQ( master.white, batch.white );
    ASSERT_TRUE( batch.source != rawlevels::SourceAuto || !batch.verdict.contains( QStringLiteral( "w=abstain" ) ) );
}

// r13 (B1 class, partial verdict): the validator decided the WHITE (a clipping edge at 6000 under a 14000 header) and
// abstained on the black. Only the decided white is the validator's; Look Assist still corrects the abstained out-of-range
// black to the canonical one, as fork/master did. aea852b2 left the header black 2300. (The header white is 14000, not
// 16200: over the 5D2's canonical 1792 a 6000 edge on an LJ92 header >= 15000 is the ambiguous restricted / fractional ISO
// case, and the white abstains too.)
TEST(RawLevelsPipeline, R13B1_APartialVerdictOwnsOnlyTheDecidedLevel)
{
    qunsetenv( "MLVAPP_NO_LOOK_ASSIST" );
    MlvPipelineFixture fixture;
    QString error;
    ASSERT_TRUE( fixture.openTinyDualIso( &error ) );
    mlvObject_t *video = fixture.video();
    const bool fixtureIsLj92 = ( video->MLVI.videoClass & MLV_VIDEO_CLASS_FLAG_LJ92 ) != 0;
    const rawlevels::FrameReader reader =
        compressedReader( video, getMlvOriginalBlackLevel( video ), getMlvOriginalWhiteLevel( video ) );
    const int factor = rawlevels::levelScale( getMlvBitdepth( video ) );
    video->IDNT.cameraModel = 0x80000218;   // canonical 1792: the compressed tail at 2048 does not confirm it
    const int headerBlack = 2300 / factor;
    rewriteHeader( video, headerBlack, 14000, true );
    const int canonical = rawlevels::canonicalBlack( getMlvCameraModel( video ), getMlvBitdepth( video ) );
    ReceiptSettings &receipt = fixture.receipt();
    receipt.setRawFixesEnabled( true );
    const rawlevels::Resolution r =
        rawlevels::resolveReceiptRawLevels( &receipt, video, rawlevels::importPolicy( true ), reader );
    std::printf( "[raw-levels] R13B1 partial %s\n", rawlevels::formatRawLevelsFields( r ).toLatin1().constData() );
    ASSERT_TRUE( receipt.rawLevelsVerdict().startsWith( QStringLiteral( "b=abstain:" ) ) );
    ASSERT_TRUE( receipt.rawLevelsVerdict().endsWith( QStringLiteral( "w=corrected" ) ) );
    const int correctedWhite = receipt.rawWhite();
    ASSERT_TRUE( correctedWhite >= 5990 && correctedWhite <= 6000 );
    if( !fixtureIsLj92 ) video->MLVI.videoClass &= ~MLV_VIDEO_CLASS_FLAG_LJ92; // never decode a non-LJ92 payload as LJ92
    ReceiptApplier::applyToMlv( &receipt, video, fixture.processing(), nullptr );

    receipt.setLookAssistEnabled( true );
    receipt.setLookAssistBaselineValid( false );
    const bool applied = ReceiptApplier::applyHeadlessLookAssist( &receipt, video, fixture.processing(), 0 );
    std::printf( "[raw-levels] R13B1 partial in effect=%d/%d receipt=%d/%d la=%d\n",
                 static_cast<int>( getMlvBlackLevel( video ) ), static_cast<int>( getMlvWhiteLevel( video ) ),
                 receipt.rawBlack(), receipt.rawWhite(), applied ? 1 : 0 );
    ASSERT_EQ( canonical, static_cast<int>( getMlvBlackLevel( video ) ) );
    ASSERT_EQ( canonical * 10, receipt.rawBlack() );
    ASSERT_EQ( correctedWhite, static_cast<int>( getMlvWhiteLevel( video ) ) );
    ASSERT_EQ( correctedWhite, receipt.rawWhite() );
    // a second pass restores the baseline it captured and decides the same: the white stays the validator's
    ReceiptApplier::applyHeadlessLookAssist( &receipt, video, fixture.processing(), 0 );
    ASSERT_EQ( canonical, static_cast<int>( getMlvBlackLevel( video ) ) );
    ASSERT_EQ( correctedWhite, static_cast<int>( getMlvWhiteLevel( video ) ) );
    ASSERT_EQ( correctedWhite, receipt.rawWhite() );
}

// r13 (B1, the other side): a validator that DID decide keeps ownership. Header 1800/16200 is INSIDE the range Look
// Assist's correction keeps (fork/master's Look Assist leaves 1800), but the data's tail sits at 2048 and its edge at 6000:
// the validator corrects both, and Look Assist leaves both corrections in effect.
TEST(RawLevelsPipeline, R13B1_ADecidedVerdictKeepsOwnershipUnderLookAssist)
{
    qunsetenv( "MLVAPP_NO_LOOK_ASSIST" );
    MlvPipelineFixture fixture;
    QString error;
    ASSERT_TRUE( fixture.openTinyDualIso( &error ) );
    mlvObject_t *video = fixture.video();
    const bool fixtureIsLj92 = ( video->MLVI.videoClass & MLV_VIDEO_CLASS_FLAG_LJ92 ) != 0;
    const rawlevels::FrameReader reader =
        compressedReader( video, getMlvOriginalBlackLevel( video ), getMlvOriginalWhiteLevel( video ) );
    rewriteHeader( video, 1800, 16200, true );
    ReceiptSettings &receipt = fixture.receipt();
    receipt.setRawFixesEnabled( true );
    const rawlevels::Resolution r =
        rawlevels::resolveReceiptRawLevels( &receipt, video, rawlevels::importPolicy( true ), reader );
    std::printf( "[raw-levels] R13B1 decided %s\n", rawlevels::formatRawLevelsFields( r ).toLatin1().constData() );
    ASSERT_TRUE( receipt.rawLevelsVerdict() == QStringLiteral( "b=corrected w=corrected" ) );
    ASSERT_EQ( rawlevels::SourceAuto, receipt.rawLevelsSource() );
    ASSERT_EQ( 20480, receipt.rawBlack() );
    const int correctedWhite = receipt.rawWhite();
    if( !fixtureIsLj92 ) video->MLVI.videoClass &= ~MLV_VIDEO_CLASS_FLAG_LJ92;
    ReceiptApplier::applyToMlv( &receipt, video, fixture.processing(), nullptr );

    receipt.setLookAssistEnabled( true );
    receipt.setLookAssistBaselineValid( false );
    ReceiptApplier::applyHeadlessLookAssist( &receipt, video, fixture.processing(), 0 );
    std::printf( "[raw-levels] R13B1 decided in effect=%d/%d receipt=%d/%d\n",
                 static_cast<int>( getMlvBlackLevel( video ) ), static_cast<int>( getMlvWhiteLevel( video ) ),
                 receipt.rawBlack(), receipt.rawWhite() );
    ASSERT_EQ( 2048, static_cast<int>( getMlvBlackLevel( video ) ) );
    ASSERT_EQ( 20480, receipt.rawBlack() );
    ASSERT_EQ( correctedWhite, static_cast<int>( getMlvWhiteLevel( video ) ) );
    ASSERT_EQ( correctedWhite, receipt.rawWhite() );
}

// GUI-CLIP-LOAD-IO-OFF-THREAD-1: the real fixture opened on a std::thread through the production opener (the one dispatch
// openMlv and openMlvForPreview use), keyed and read there on its private object, then resolved on this thread from the
// replayed frames and keys, gives what the GUI path gives today, and reads nothing live.
TEST(RawLevelsPipeline, P10_OffThreadPrivateOpenResolvesIdenticallyToGuiPath)
{
    const rawlevels::Policy policy = rawlevels::importPolicy( true );
    ReceiptSettings queued;
    queued.setRawLevelsValidatorVersion( rawlevels::kForcePendingVersion );   // an Auto-fix queued: the open measures

    ReceiptSettings viaGui = queued;
    QString guiKey;
    {
        MlvPipelineFixture fixture;
        QString error;
        ASSERT_TRUE( fixture.openTinyDualIso( &error ) );
        receiptSanitizeClipLocalDualIsoState( &viaGui, fixture.video() );
        const rawlevels::Resolution r = rawlevels::resolveReceiptRawLevels( &viaGui, fixture.video(), policy );
        ASSERT_TRUE( r.measured );
        guiKey = rawlevels::clipKey( fixture.video() );
    }

    const QString path = repo_file_path( QStringLiteral( "tests/fixtures/clips/tiny_dual_iso.mlv" ) );
    ASSERT_FALSE( path.isEmpty() );
    mlvObject_t *opened = nullptr;
    int openErr = -1;
    std::shared_ptr<const clipload::Prefetch> prefetch;
    std::thread::id workerId;
    std::thread worker( [&]()
    {
        workerId = std::this_thread::get_id();
        char msg[256] = { 0 };
        opened = openClipForGui( path, MLV_OPEN_FULL, &openErr, msg );
        if( !openErr && opened ) prefetch = clipload::prefetchRawLevels( queued, policy, opened, rawlevels::defaultReader( opened ) );
    } );
    worker.join();
    ASSERT_TRUE( workerId != std::this_thread::get_id() );
    ASSERT_EQ( 0, openErr );
    ASSERT_TRUE( opened != nullptr );
    ASSERT_TRUE( prefetch != nullptr );

    int liveReads = 0;
    const rawlevels::FrameReader uncached = rawlevels::defaultReader( opened );
    const rawlevels::FrameReader live = [&liveReads, uncached]( uint32_t frame, uint16_t *buf ) -> bool
    {
        ++liveReads;
        return uncached( frame, buf );
    };
    ReceiptSettings viaOffThread = queued;
    receiptSanitizeClipLocalDualIsoState( &viaOffThread, opened );
    clipload::Replay replay( prefetch, live, [opened]() { return rawlevels::clipKey( opened ); } );
    rawlevels::resetClipKeyCountForTesting();
    const rawlevels::Resolution r = rawlevels::resolveReceiptRawLevels( &viaOffThread, opened, policy, replay.reader(),
                                                                        rawlevels::Clock(), replay.keyProvider() );
    std::printf( "[raw-levels] P10 off-thread %s\n", rawlevels::formatRawLevelsFields( r ).toLatin1().constData() );
    ASSERT_TRUE( r.measured );
    ASSERT_EQ( 0, liveReads );
    ASSERT_EQ( 0, rawlevels::clipKeyCountForTesting() );
    ASSERT_FALSE( replay.missed() );
    ASSERT_EQ( viaGui.rawBlack(), viaOffThread.rawBlack() );
    ASSERT_EQ( viaGui.rawWhite(), viaOffThread.rawWhite() );
    ASSERT_EQ( viaGui.rawLevelsSource(), viaOffThread.rawLevelsSource() );
    ASSERT_EQ( viaGui.rawLevelsHeaderBlack(), viaOffThread.rawLevelsHeaderBlack() );
    ASSERT_EQ( viaGui.rawLevelsHeaderWhite(), viaOffThread.rawLevelsHeaderWhite() );
    ASSERT_EQ( viaGui.rawLevelsMeasuredBlack(), viaOffThread.rawLevelsMeasuredBlack() );
    ASSERT_EQ( viaGui.rawLevelsMeasuredWhite(), viaOffThread.rawLevelsMeasuredWhite() );
    ASSERT_TRUE( viaGui.rawLevelsVerdict() == viaOffThread.rawLevelsVerdict() );
    ASSERT_EQ( viaGui.rawLevelsValidatorVersion(), viaOffThread.rawLevelsValidatorVersion() );
    ASSERT_TRUE( viaGui.rawLevelsClipKey() == viaOffThread.rawLevelsClipKey() );
    ASSERT_TRUE( guiKey == rawlevels::clipKey( opened ) );
    freeMlvObject( opened );
}
