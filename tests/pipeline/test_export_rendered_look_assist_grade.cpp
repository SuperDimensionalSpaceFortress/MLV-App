// EXPORT-PRORES-LOOK-ASSIST-1: what a rendered batch export does with Look Assist, on the tracked tiny dual-ISO clip,
// frame 0, in the order BatchRunner::exportRenderedVideoFile runs it: applyToMlv, then applyHeadlessLookAssist on the
// clip-wide anchor frame, then (only when it returned true) ReceiptApplier::applyLookAssistGradeToProcessing.
//  (i)   Look Assist on: the call returns true, the processing object then holds the receipt's grade mapped the way the
//        app's slider handlers map it, and the rendered frame differs both from the Look Assist off render and from the
//        render with only the white balance Look Assist pushes itself (what the rendered route showed before).
//  (ii)  Look Assist off (the receipt flag; MLVAPP_NO_LOOK_ASSIST is a once-per-process static): the call returns false,
//        nothing is pushed, and the frame is byte-identical to a render after applyToMlv alone.
//  (iii) The helper leaves the curve tables alone for a default curve, and pushes a user curve exactly as the Curves
//        widget does (look_assist_gradation_curve.h: Y = 0, R = 1, G = 2, B = 3).
// No timing.
#include "../common/minitest.h"
#include "../common/repo_paths.h"
#include "look_assist_gradation_curve.h"
#include "mlv_pipeline_fixture.h"

#include "../../platform/qt/ReceiptSettings.h"
#include "../../src/batch/BatchContext.h"
#include "../../src/batch/BatchLogger.h"
#include "../../src/batch/BatchRunner.h"
#include "../../src/batch/CdngSequenceExport.h"
#include "../../src/batch/ReceiptApplier.h"

#include <QDirIterator>
#include <QFile>
#include <QScopeGuard>
#include <QString>
#include <QTemporaryDir>

#include <atomic>
#include <chrono>
#include <cmath>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <system_error>
#include <thread>
#include <vector>

namespace
{

const char *const kTinyClip = "tests/fixtures/clips/tiny_dual_iso.mlv";

// previewDualIso: the receipt asks for the Dual ISO preview. Any other value becomes the high-quality blend on these clips,
// which is nearly all of a solve's time. For rows that do not ask what the blend itself looks like.
bool openTiny( MlvPipelineFixture &fixture, bool previewDualIso = false )
{
    QString error_message;
    if( !fixture.openClipFile( repo_file_path( QString::fromLatin1( kTinyClip ) ), &error_message ) ) return false;
    if( previewDualIso ) fixture.receipt().setDualIso( 2 );
    return fixture.applyReceipt( &error_message );   // ReceiptApplier::applyToMlv, as the rendered export runs it
}

// r13: ends the raw prefetch of an open clip and waits until no worker is at work, as the app does before it changes a clip.
// A worker reads the clip's geometry, its frame index and its health registry without a lock, and its decodes are counted
// with those of the thread under test. So every row that changes one of these, or counts decodes, calls this first.
bool endPrefetch( mlvObject_t *video )
{
    mlvCancelPreviewPrefetch( video );
    return mlvWaitForRawUint16PrefetchIdleForTesting( video, 10000 ) != 0;
}

std::vector<uint8_t> renderFresh( MlvPipelineFixture &fixture )
{
    resetMlvCache( fixture.video() );
    resetMlvCachedFrame( fixture.video() );
    return fixture.renderFrame8( 0 );
}

// The rendered export's anchor for a receipt cut-in of 1 (frame 0).
uint32_t anchorFrame()
{
    return CdngSequenceExport::lookAssistAnalysisFrameIndex( 1, 1 );
}

struct CurveTables
{
    std::vector<uint16_t> y, r, g, b;
    bool operator==( const CurveTables &o ) const { return y == o.y && r == o.r && g == o.g && b == o.b; }
};

CurveTables curveTables( const processingObject_t *processing )
{
    CurveTables t;
    t.y.assign( processing->gcurve_y, processing->gcurve_y + 65536 );
    t.r.assign( processing->gcurve_r, processing->gcurve_r + 65536 );
    t.g.assign( processing->gcurve_g, processing->gcurve_g + 65536 );
    t.b.assign( processing->gcurve_b, processing->gcurve_b + 65536 );
    return t;
}

// Four different lines, so a channel swap shows.
const char *const kUserCurve =
    "1e-5;1e-5;0.5;0.62;1;1;?1e-5;1e-5;0.5;0.40;1;1;?1e-5;1e-5;0.5;0.55;1;1;?1e-5;1e-5;0.5;0.47;1;1;";

} // namespace

namespace
{

// (i), for one Dual ISO mode on both sides of the comparison.
void gradeReachesTheRenderedFrame( bool previewDualIso )
{
    MlvPipelineFixture off;
    ASSERT_TRUE( openTiny( off, previewDualIso ) );
    off.receipt().setLookAssistEnabled( false );
    const std::vector<uint8_t> offFrame = renderFresh( off );
    ASSERT_FALSE( offFrame.empty() );

    MlvPipelineFixture on;
    ASSERT_TRUE( openTiny( on, previewDualIso ) );
    ReceiptSettings &receipt = on.receipt();
    receipt.setLookAssistEnabled( true );
    ASSERT_TRUE( ReceiptApplier::applyHeadlessLookAssist( &receipt, on.video(), on.processing(), anchorFrame() ) );
    const std::vector<uint8_t> whiteBalanceOnly = renderFresh( on );

    ReceiptApplier::applyLookAssistGradeToProcessing( &receipt, on.processing() );
    const processingObject_t *p = on.processing();
    ASSERT_NEAR( receipt.exposure() / 100.0 + 1.2, processingGetExposureStops( p ), 1e-12 );
    ASSERT_NEAR( receipt.contrast() / 100.0 * 0.65, processingGetSimpleContrast( p ), 1e-12 );
    ASSERT_NEAR( receipt.pivot() / 100.0, processingGetPivot( p ), 1e-12 );
    ASSERT_NEAR( std::pow( ( receipt.vibrance() + 100 ) / 200.0 * 2.0, std::log( 3.6 ) / std::log( 2.0 ) ),
                 processingGetVibrance( p ), 1e-12 );
    ASSERT_NEAR( receipt.shadows() * 1.5 / 100.0, p->shadows_highlights.shadows, 1e-12 );
    ASSERT_NEAR( receipt.highlights() * 1.5 / 100.0, p->shadows_highlights.highlights, 1e-12 );

    const std::vector<uint8_t> graded = renderFresh( on );
    // The mode that this row is for made the frame: preview, or the high-quality blend.
    ASSERT_EQ( static_cast<int>( previewDualIso ? DISO_FAST : DISO_20BIT ), llrpGetDualIsoMode( on.video() ) );
    ASSERT_EQ( static_cast<int>( LLRP_DUAL_ISO_OUTCOME_APPLIED ), llrpGetLastDualIsoOutcome() );
    ASSERT_EQ( offFrame.size(), graded.size() );
    ASSERT_TRUE( graded != offFrame );
    ASSERT_TRUE( graded != whiteBalanceOnly );
}

} // namespace

// (i)
TEST(ExportRenderedLookAssistGrade, LookAssistOnPushesTheGradeAndChangesTheRenderedFrame)
{
    gradeReachesTheRenderedFrame( true );
}

// r13, sol r12 blocker: r5 moved the row above to the preview, and the high-quality blend was then compared only with Look
// Assist off. A grade that reaches the preview and not the high-quality output fails here.
TEST(ExportRenderedLookAssistGrade, LookAssistOnChangesTheHighQualityDualIsoFrame)
{
    gradeReachesTheRenderedFrame( false );
}

// (ii)
TEST(ExportRenderedLookAssistGrade, LookAssistOffLeavesTheRenderedFrameByteIdentical)
{
    MlvPipelineFixture plain;
    ASSERT_TRUE( openTiny( plain ) );
    plain.receipt().setLookAssistEnabled( false );
    const std::vector<uint8_t> applyToMlvOnly = renderFresh( plain );
    ASSERT_FALSE( applyToMlvOnly.empty() );

    MlvPipelineFixture routed;
    ASSERT_TRUE( openTiny( routed ) );
    ReceiptSettings &receipt = routed.receipt();
    receipt.setLookAssistEnabled( false );
    const bool applied = ReceiptApplier::applyHeadlessLookAssist(
        &receipt, routed.video(), routed.processing(), anchorFrame() );
    ASSERT_FALSE( applied );
    if( applied ) ReceiptApplier::applyLookAssistGradeToProcessing( &receipt, routed.processing() );   // the export's guard
    ASSERT_TRUE( renderFresh( routed ) == applyToMlvOnly );
}

// (iii)
TEST(ExportRenderedLookAssistGrade, TheHelperLeavesTheCurveAloneForADefaultCurveAndPushesAUserCurveLikeTheWidget)
{
    ReceiptSettings receipt;   // default gradation curve
    ASSERT_TRUE( lookassist::lookAssistIsDefaultGradationCurve( receipt.gradationCurve() ) );

    processingObject_t *viaHelper = initProcessingObject();
    processingObject_t *viaWidget = initProcessingObject();
    ASSERT_TRUE( viaHelper != nullptr );
    ASSERT_TRUE( viaWidget != nullptr );

    // A curve already in the tables stays exactly as it is when the receipt's curve is the default.
    lookAssistTestApplyGradationCurve( viaHelper, QString::fromLatin1( kUserCurve ) );
    const CurveTables before = curveTables( viaHelper );
    ReceiptApplier::applyLookAssistGradeToProcessing( &receipt, viaHelper );
    ASSERT_TRUE( curveTables( viaHelper ) == before );

    // A user curve: the helper's tables are the widget's, channel for channel.
    freeProcessingObject( viaHelper );
    viaHelper = initProcessingObject();
    const CurveTables identity = curveTables( viaHelper );
    receipt.setGradationCurve( QString::fromLatin1( kUserCurve ) );
    ReceiptApplier::applyLookAssistGradeToProcessing( &receipt, viaHelper );
    lookAssistTestApplyGradationCurve( viaWidget, QString::fromLatin1( kUserCurve ) );
    const CurveTables helperTables = curveTables( viaHelper );
    ASSERT_TRUE( helperTables == curveTables( viaWidget ) );
    ASSERT_TRUE( helperTables.y != identity.y );
    ASSERT_TRUE( helperTables.r != helperTables.b );

    // Null-safe.
    ReceiptApplier::applyLookAssistGradeToProcessing( nullptr, viaHelper );
    ReceiptApplier::applyLookAssistGradeToProcessing( &receipt, nullptr );

    freeProcessingObject( viaHelper );
    freeProcessingObject( viaWidget );
}

// r14 (master merge, INAPP-BATCH-SPLIT-A-ENGINE-1 sol r3 A7): a value past a slider's MainWindow.ui range grades as the
// slider's end, as in the GUI and in applyGrade. Look Assist rewrites grade fields after applyToMlv clamped them, so
// the helper clamps again before it pushes; every in-range value is pushed exactly as before.
TEST(ExportRenderedLookAssistGrade, TheHelperGradesAValuePastASliderRangeAsTheSlidersEnd)
{
    struct Row { int exposure, contrast, pivot, vibrance, shadows, highlights; };
    const Row past  { 900, -250, 180, 400, -300, 250 };
    const Row ends  { 400, -100, 100, 100, -100, 100 };
    const Row inside{ -37, 42, 61, -18, 25, -73 };
    auto push = []( const Row &row, processingObject_t *processing, ReceiptSettings *receipt ) {
        receipt->setExposure( row.exposure );
        receipt->setContrast( row.contrast );
        receipt->setPivot( row.pivot );
        receipt->setVibrance( row.vibrance );
        receipt->setShadows( row.shadows );
        receipt->setHighlights( row.highlights );
        ReceiptApplier::applyLookAssistGradeToProcessing( receipt, processing );
    };
    auto same = []( processingObject_t *a, processingObject_t *b ) {
        return processingGetExposureStops( a ) == processingGetExposureStops( b )
            && processingGetSimpleContrast( a ) == processingGetSimpleContrast( b )
            && processingGetPivot( a ) == processingGetPivot( b )
            && processingGetVibrance( a ) == processingGetVibrance( b )
            && a->shadows_highlights.shadows == b->shadows_highlights.shadows
            && a->shadows_highlights.highlights == b->shadows_highlights.highlights;
    };

    processingObject_t *viaPast = initProcessingObject();
    processingObject_t *viaEnds = initProcessingObject();
    ASSERT_TRUE( viaPast != nullptr );
    ASSERT_TRUE( viaEnds != nullptr );
    ReceiptSettings pastReceipt, endsReceipt;
    push( past, viaPast, &pastReceipt );
    push( ends, viaEnds, &endsReceipt );
    ASSERT_TRUE( same( viaPast, viaEnds ) );
    // The receipt itself now holds the slider's end, so the RENDER_LOOK line names what was pushed.
    ASSERT_EQ( 400, pastReceipt.exposure() );
    ASSERT_EQ( -100, pastReceipt.contrast() );
    ASSERT_EQ( 100, pastReceipt.pivot() );
    ASSERT_EQ( -100, pastReceipt.shadows() );
    ASSERT_EQ( 100, pastReceipt.highlights() );

    // In range: the handlers' own mapping, unclamped (MainWindow.cpp on_horizontalSlider*_valueChanged).
    processingObject_t *viaInside = initProcessingObject();
    ASSERT_TRUE( viaInside != nullptr );
    ReceiptSettings insideReceipt;
    push( inside, viaInside, &insideReceipt );
    ASSERT_TRUE( std::fabs( processingGetExposureStops( viaInside ) - ( -37 / 100.0 + 1.2 ) ) < 1e-6 );
    ASSERT_TRUE( std::fabs( processingGetSimpleContrast( viaInside ) - 0.42 * 0.65 ) < 1e-6 );   // the setter's 0.65
    ASSERT_TRUE( std::fabs( processingGetPivot( viaInside ) - 0.61 ) < 1e-6 );
    ASSERT_EQ( -18, insideReceipt.vibrance() );
    ASSERT_EQ( 25, insideReceipt.shadows() );

    freeProcessingObject( viaPast );
    freeProcessingObject( viaEnds );
    freeProcessingObject( viaInside );
}

// ---- adversary findings on 76653777 ---------------------------------------------------------------------------------

// A2: an analysis that skips after the raw-levels auto-fix leaves the levels the receipt applied, so the rendered frame
// is the one a render after applyToMlv alone shows. The skip is forced with an invalid raw width for the call only.
TEST(ExportRenderedLookAssistGrade, ASkippedAnalysisLeavesTheReceiptRawLevels)
{
    MlvPipelineFixture fixture;
    QString error_message;
    ASSERT_TRUE( fixture.openClipFile( repo_file_path( QString::fromLatin1( kTinyClip ) ), &error_message ) );
    ReceiptSettings &receipt = fixture.receipt();
    receipt.setLookAssistEnabled( true );
    ASSERT_TRUE( fixture.applyReceipt( &error_message ) );

    // Receipt-applied levels away from the clip's own (rawBlack 20000 = 2000, rawWhite 4500), set the way
    // ReceiptApplier::applyToMlv sets them.
    mlvObject_t *video = fixture.video();
    processingObject_t *processing = fixture.processing();
    receipt.setRawBlack( 20000 );
    receipt.setRawWhite( 4500 );
    setMlvWhiteLevel( video, 4500 );
    processingSetWhiteLevel( processing, 4500, getMlvBitdepth( video ) );
    setMlvBlackLevel( video, 2000.0 );
    processingSetBlackLevel( processing, 2000.0, getMlvBitdepth( video ) );
    llrpResetFpmStatus( video );
    llrpResetBpmStatus( video );
    // Rendered first: on this dual-ISO clip a render itself settles the processing levels, so the state to compare
    // against is the one after it.
    const std::vector<uint8_t> before = renderFresh( fixture );
    ASSERT_FALSE( before.empty() );
    const int32_t mlvBlack = getMlvBlackLevel( video );
    const int32_t mlvWhite = getMlvWhiteLevel( video );
    const float processingBlack = processing->black_level;
    const int processingWhite = processing->white_level;
    const int dngBlack = video->llrawproc->dng_black_level;
    const int dngWhite = video->llrawproc->dng_white_level;
    ASSERT_EQ( 2000, mlvBlack );
    ASSERT_EQ( 4500, mlvWhite );

    ASSERT_TRUE( endPrefetch( video ) );   // the render above asked for the next frames
    const int rawWidth = video->RAWI.xRes;
    video->RAWI.xRes = 0;
    const bool applied = ReceiptApplier::applyHeadlessLookAssist( &receipt, video, processing, anchorFrame() );
    video->RAWI.xRes = rawWidth;
    ASSERT_FALSE( applied );

    ASSERT_EQ( mlvBlack, getMlvBlackLevel( video ) );
    ASSERT_EQ( mlvWhite, getMlvWhiteLevel( video ) );
    ASSERT_TRUE( processingBlack == processing->black_level );
    ASSERT_EQ( processingWhite, processing->white_level );
    ASSERT_EQ( dngBlack, video->llrawproc->dng_black_level );
    ASSERT_EQ( dngWhite, video->llrawproc->dng_white_level );
    ASSERT_EQ( 20000, receipt.rawBlack() );
    ASSERT_EQ( 4500, receipt.rawWhite() );
    ASSERT_TRUE( renderFresh( fixture ) == before );
}

// A3: a receipt curve with fewer than four lines pushes nothing, as Curves::setConfiguration pushes nothing.
TEST(ExportRenderedLookAssistGrade, APartialCurvePushesNothing)
{
    ReceiptSettings receipt;
    receipt.setGradationCurve( QStringLiteral( "1e-5;1e-5;0.5;0.62;1;1;" ) );
    processingObject_t *processing = initProcessingObject();
    ASSERT_TRUE( processing != nullptr );
    const CurveTables identity = curveTables( processing );
    ReceiptApplier::applyLookAssistGradeToProcessing( &receipt, processing );
    ASSERT_EQ( 32768, static_cast<int>( processing->gcurve_y[32768] ) );
    ASSERT_TRUE( curveTables( processing ) == identity );
    freeProcessingObject( processing );
}

// A2 on 16d54744: four groups, but the last has an x and no y: nothing is pushed, not a graded Y and a reset B.
TEST(ExportRenderedLookAssistGrade, ACurveWithAnIncompleteLinePushesNothing)
{
    ReceiptSettings receipt;
    receipt.setGradationCurve( QStringLiteral( "1e-5;1e-5;0.5;0.62;1;1;?1e-5;1e-5;1;1;?1e-5;1e-5;1;1;?0.5;" ) );
    processingObject_t *processing = initProcessingObject();
    ASSERT_TRUE( processing != nullptr );
    const CurveTables identity = curveTables( processing );
    ReceiptApplier::applyLookAssistGradeToProcessing( &receipt, processing );
    ASSERT_TRUE( curveTables( processing ) == identity );
    freeProcessingObject( processing );
}

// A4 on 16d54744: after a skip the receipt holds the raw levels it had on entry, even when a valid Look Assist baseline
// was restored into it first.
TEST(ExportRenderedLookAssistGrade, ASkipGivesTheReceiptItsEntryRawLevels)
{
    MlvPipelineFixture fixture;
    ASSERT_TRUE( openTiny( fixture ) );
    ReceiptSettings &receipt = fixture.receipt();
    receipt.setLookAssistEnabled( true );
    receipt.setRawBlack( 20000 );
    receipt.setRawWhite( 4500 );
    receipt.setLookAssistBaselineValid( true );
    receipt.setLookAssistBaselineRawBlack( 18000 );
    receipt.setLookAssistBaselineRawWhite( 6000 );
    mlvObject_t *video = fixture.video();
    ASSERT_TRUE( endPrefetch( video ) );
    const int rawWidth = video->RAWI.xRes;
    video->RAWI.xRes = 0;
    const bool applied = ReceiptApplier::applyHeadlessLookAssist( &receipt, video, fixture.processing(), anchorFrame() );
    video->RAWI.xRes = rawWidth;
    ASSERT_FALSE( applied );
    ASSERT_EQ( 20000, receipt.rawBlack() );
    ASSERT_EQ( 4500, receipt.rawWhite() );
}

// A4: knots the spline cannot use (an x the equal-x nudge cannot move past the previous one, a non-finite value) leave
// the curve tables as they were, and nothing aborts.
TEST(ExportRenderedLookAssistGrade, UnusableCurveKnotsLeaveTheTablesAlone)
{
    const char *const unusable[] = {
        "32;0;32;1;?1e-5;1e-5;1;1;?1e-5;1e-5;1;1;?1e-5;1e-5;1;1;",
        "1e-5;1e-5;nan;0.5;1;1;?1e-5;1e-5;1;1;?1e-5;1e-5;1;1;?1e-5;1e-5;1;1;",
        "1e-5;1e-5;0.5;inf;1;1;?1e-5;1e-5;1;1;?1e-5;1e-5;1;1;?1e-5;1e-5;1;1;",
    };
    for( const char *curve : unusable )
    {
        ReceiptSettings receipt;
        receipt.setGradationCurve( QString::fromLatin1( curve ) );
        processingObject_t *processing = initProcessingObject();
        ASSERT_TRUE( processing != nullptr );
        const CurveTables identity = curveTables( processing );
        ReceiptApplier::applyLookAssistGradeToProcessing( &receipt, processing );
        ASSERT_TRUE( curveTables( processing ).y == identity.y );
        freeProcessingObject( processing );
    }
    // Equal x values inside 0..1 are still nudged apart and pushed, as before.
    float xs[] = { 0.0f, 0.5f, 0.5f, 1.0f };
    float ys[] = { 0.0f, 0.4f, 0.6f, 1.0f };
    processingObject_t *processing = initProcessingObject();
    ASSERT_TRUE( processing != nullptr );
    processingSetGCurve( processing, 4, xs, ys, 0 );
    ASSERT_TRUE( processing->gcurve_y[32768] != 32768 );
    freeProcessingObject( processing );
}

// r3 (r2 adversary A4 on 40efaff7): a line whose ';' tokens are an odd count (an x with no y) is an incomplete curve; no
// channel changes, not even the well-formed Y line before it. The reference widget push refuses it too.
TEST(ExportRenderedLookAssistGrade, AnOddTokenCountChangesNoChannel)
{
    const char *const malformed[] = {
        "0;0;1;0;?0;0;1;1;?0;0;1;1;?0;0;1;1;0.5;",           // the adversary's input: B ends on an x
        "0;0;1;0;?0;0;1;1;0.5;?0;0;1;1;?0;0;1;1;",           // R ends on an x before the '?'
        "0;0;1;0;?0;0;1;1;?0;0;x;1;?0;0;1;1;",               // a token that is no number
    };
    for( const char *curve : malformed )
    {
        ReceiptSettings receipt;
        receipt.setGradationCurve( QString::fromLatin1( curve ) );
        processingObject_t *processing = initProcessingObject();
        ASSERT_TRUE( processing != nullptr );
        const CurveTables before = curveTables( processing );
        ReceiptApplier::applyLookAssistGradeToProcessing( &receipt, processing );
        ASSERT_TRUE( curveTables( processing ) == before );
        lookAssistTestApplyGradationCurve( processing, QString::fromLatin1( curve ) );
        ASSERT_TRUE( curveTables( processing ) == before );
        freeProcessingObject( processing );
    }
}

// r3 (r2 adversary A5 on 40efaff7): when the setter refuses a later channel (B's 32;0;32;1, a knot the spline cannot
// use), Y, R and G already pushed are put back: the render never mixes newly graded and prior channels.
TEST(ExportRenderedLookAssistGrade, ARefusedChannelRestoresAllFourTables)
{
    const QString refusedB = QStringLiteral( "0;0;1;0;?0;0;1;1;?0;0;1;1;?32;0;32;1;" );
    {
        ReceiptSettings receipt;
        receipt.setGradationCurve( refusedB );
        processingObject_t *processing = initProcessingObject();
        ASSERT_TRUE( processing != nullptr );
        const CurveTables identity = curveTables( processing );
        ReceiptApplier::applyLookAssistGradeToProcessing( &receipt, processing );
        ASSERT_TRUE( curveTables( processing ) == identity );
        freeProcessingObject( processing );
    }
    {
        // From a graded state too: the prior user curve stays whole.
        processingObject_t *processing = initProcessingObject();
        ASSERT_TRUE( processing != nullptr );
        lookAssistTestApplyGradationCurve( processing, QString::fromLatin1( kUserCurve ) );
        const CurveTables graded = curveTables( processing );
        ReceiptSettings receipt;
        receipt.setGradationCurve( refusedB );
        ReceiptApplier::applyLookAssistGradeToProcessing( &receipt, processing );
        ASSERT_TRUE( curveTables( processing ) == graded );
        lookAssistTestApplyGradationCurve( processing, refusedB );
        ASSERT_TRUE( curveTables( processing ) == graded );
        freeProcessingObject( processing );
    }
}

// r4 (sol r3 B2 on 875d5e40): an identity-shaped curve that is malformed (an x with no y on line four) or holds a
// non-finite knot is refused: the helper returns false, writes the curve warning, and no table moves, from identity or
// from a graded state.
TEST(ExportRenderedLookAssistGrade, AMalformedIdentityShapedCurveIsRefusedWithAWarning)
{
    const QString three = QStringLiteral( "1e-5;1e-5;1;1;?1e-5;1e-5;1;1;?1e-5;1e-5;1;1;?" );
    const QString refused[] = {
        three + QStringLiteral( "1e-5;1e-5;1;1;0.5;" ),
        three + QStringLiteral( "nan;1e-5;1;1;" ),
        three + QStringLiteral( "1e-5;1e-5;1;inf;" ),
        three + QStringLiteral( "1e-5;1e-5;1;1;?0.5;" ),
    };
    for( const QString &curve : refused )
    {
        for( int graded = 0; graded < 2; ++graded )
        {
            processingObject_t *processing = initProcessingObject();
            ASSERT_TRUE( processing != nullptr );
            if( graded ) lookAssistTestApplyGradationCurve( processing, QString::fromLatin1( kUserCurve ) );
            const CurveTables before = curveTables( processing );
            ReceiptSettings receipt;
            receipt.setGradationCurve( curve );
            QTemporaryDir temporary_dir;
            ASSERT_TRUE( temporary_dir.isValid() );
            const QString log_path = temporary_dir.filePath( QStringLiteral( "grade.log" ) );
            const auto closeLog = qScopeGuard( []() { BatchLogger::shutdown(); } );   // also after a throw
            BatchLogger::init( log_path );
            const bool pushed = ReceiptApplier::applyLookAssistGradeToProcessing( &receipt, processing );
            BatchLogger::shutdown();
            QFile log_file( log_path );
            ASSERT_TRUE( log_file.open( QIODevice::ReadOnly | QIODevice::Text ) );
            const QString log = QString::fromUtf8( log_file.readAll() );
            log_file.close();
            ASSERT_FALSE( pushed );
            ASSERT_TRUE( log.contains( QLatin1String( "WARNING LOOK_ASSIST curve not applied: malformed gradation curve" ) ) );
            ASSERT_TRUE( curveTables( processing ) == before );
            freeProcessingObject( processing );
        }
    }
    // The default curve is still left alone without a warning, and returns true.
    processingObject_t *processing = initProcessingObject();
    ASSERT_TRUE( processing != nullptr );
    const CurveTables before = curveTables( processing );
    ReceiptSettings receipt;
    QTemporaryDir temporary_dir;
    ASSERT_TRUE( temporary_dir.isValid() );
    const QString log_path = temporary_dir.filePath( QStringLiteral( "default.log" ) );
    const auto closeLog = qScopeGuard( []() { BatchLogger::shutdown(); } );   // also after a throw
    BatchLogger::init( log_path );
    const bool pushed = ReceiptApplier::applyLookAssistGradeToProcessing( &receipt, processing );
    BatchLogger::shutdown();
    QFile log_file( log_path );
    ASSERT_TRUE( log_file.open( QIODevice::ReadOnly | QIODevice::Text ) );
    ASSERT_FALSE( QString::fromUtf8( log_file.readAll() ).contains( QLatin1String( "curve not applied" ) ) );
    log_file.close();
    ASSERT_TRUE( pushed );
    ASSERT_TRUE( curveTables( processing ) == before );
    freeProcessingObject( processing );
}

// A11: an out-of-range receipt vibrance is the slider's end, never a non-finite factor.
TEST(ExportRenderedLookAssistGrade, VibranceIsBoundedToTheSliderRange)
{
    processingObject_t *processing = initProcessingObject();
    ASSERT_TRUE( processing != nullptr );
    ReceiptSettings receipt;
    const double top = std::pow( 2.0, std::log( 3.6 ) / std::log( 2.0 ) );
    receipt.setVibrance( 2147483647 );
    ReceiptApplier::applyLookAssistGradeToProcessing( &receipt, processing );
    ASSERT_NEAR( top, processingGetVibrance( processing ), 1e-12 );
    receipt.setVibrance( -101 );
    ReceiptApplier::applyLookAssistGradeToProcessing( &receipt, processing );
    ASSERT_TRUE( std::isfinite( processingGetVibrance( processing ) ) );
    ASSERT_NEAR( 0.0, processingGetVibrance( processing ), 1e-12 );
    freeProcessingObject( processing );
}

// ---- LOOK-ASSIST-GUI-BATCH-ANCHOR-FRAME-1 ---------------------------------------------------------------------------
// A Cut In frame that cannot be decoded reads as black. The batch solve grades from the frame the player shows for it.
// Tracked fixture only, and no clip file is written: a frame is lost in the open clip's index in memory (an encoded size
// no frame can have), so the solve's own first read refuses the frame as bad data, before any disk read, and marks it.
namespace
{

const char *const kAnchorClip = "tests/fixtures/clips/large_dual_iso.mlv";

// previewDualIso as in openTiny: for rows that ask which frame is used, not what its grade is.
bool openAnchorClip( MlvPipelineFixture &fixture, const std::vector<uint64_t> &lostFrames, bool previewDualIso = false )
{
    QString error_message;
    if( !fixture.openClipFile( repo_file_path( QString::fromLatin1( kAnchorClip ) ), &error_message ) ) return false;
    if( previewDualIso ) fixture.receipt().setDualIso( 2 );
    if( !fixture.applyReceipt( &error_message ) ) return false;
    ReceiptSettings &receipt = fixture.receipt();
    receipt.setLookAssistEnabled( true );
    receipt.setLookAssistBaselineValid( false );
    receipt.setExposure( 0 );
    receipt.setTemperature( -1 );
    receipt.setTint( 0 );
    mlvObject_t *video = fixture.video();
    if( !endPrefetch( video ) ) return false;
    if( !( video->MLVI.videoClass & MLV_VIDEO_CLASS_FLAG_LJ92 ) ) return false;   // only an encoded frame has a size to refuse
    for( uint64_t frame : lostFrames )
    {
        if( frame >= getMlvFrames( video ) ) return false;
        video->video_index[frame].frame_size = UINT32_MAX;
    }
    // A fresh registry: nothing is known bad before the solve reads it.
    if( mlvFrameHealthInit( video ) != 0 ) return false;
    resetMlvCache( video );
    resetMlvCachedFrame( video );
    return mlvBadFrameCount( video ) == 0 && !ReceiptApplier::useManualDualIsoAnchor( video );
}

std::vector<uint64_t> allFrames( mlvObject_t *video )
{
    std::vector<uint64_t> frames;
    for( uint64_t frame = 0; frame < getMlvFrames( video ); ++frame ) frames.push_back( frame );
    return frames;
}

uint32_t frameReads( mlvObject_t *video )
{
    uint32_t reads = 0;
    for( uint64_t frame : allFrames( video ) ) reads += mlvRawUint16DecodeCountForTesting( frame );
    return reads;
}

// Counts the raw decodes of the process from here to the end of the scope.
struct CountDecodes
{
    CountDecodes() { mlvResetRawUint16DecodeCountsForTesting( 1 ); }
    ~CountDecodes() { mlvResetRawUint16DecodeCountsForTesting( 0 ); }
};

struct AnchorSolve
{
    bool applied = false;
    std::vector<int> sliders;   // exposure, contrast, pivot, temperature, tint, vibrance, shadows, highlights, chroma smooth
    QString curve, keyframes, log, appliedLine;
    int receiptBlack = 0, receiptWhite = 0, clipBlack = 0, clipWhite = 0;
};

AnchorSolve solveAt( MlvPipelineFixture &fixture, uint32_t anchor, const std::function<bool()> &expired = {},
                     const QString &evidenceId = QString() )
{
    AnchorSolve out;
    ReceiptSettings &receipt = fixture.receipt();
    QTemporaryDir temporary_dir;
    const QString log_path = temporary_dir.filePath( QStringLiteral( "anchor.log" ) );
    {
        const auto closeLog = qScopeGuard( []() { BatchLogger::shutdown(); } );
        BatchLogger::init( log_path );
        out.applied = ReceiptApplier::applyHeadlessLookAssist(
            &receipt, fixture.video(), fixture.processing(), anchor, false, nullptr, evidenceId, expired );
    }
    QFile log_file( log_path );
    if( log_file.open( QIODevice::ReadOnly | QIODevice::Text ) ) out.log = QString::fromUtf8( log_file.readAll() );
    log_file.close();
    for( const QString &line : out.log.split( QLatin1Char( '\n' ) ) )
        if( line.contains( QLatin1String( "LOOK_ASSIST applied " ) ) ) out.appliedLine = line.trimmed();
    out.sliders = { receipt.exposure(), receipt.contrast(), receipt.pivot(), receipt.temperature(), receipt.tint(),
                    receipt.vibrance(), receipt.shadows(), receipt.highlights(), receipt.chromaSmooth() };
    out.curve = receipt.gradationCurve();
    out.keyframes = receipt.lookAssistKeyframes();
    out.receiptBlack = receipt.rawBlack();
    out.receiptWhite = receipt.rawWhite();
    out.clipBlack = static_cast<int>( getMlvBlackLevel( fixture.video() ) );
    out.clipWhite = static_cast<int>( getMlvWhiteLevel( fixture.video() ) );
    return out;
}

} // namespace

// T1, with the Dynamic look off and on. r12: the Dynamic look saves no curve when one of its samples cannot be read
// (LOOK-ASSIST-DYNAMIC-1, MissingSampleCannotPublishAnAnchorOnlyCurve). So with the damaged frame inside the cut the clip
// keeps the grade of the good frame and gets no curve, and with a cut that begins after it the curve is compared too.
TEST(ExportRenderedLookAssistGrade, ADamagedCutInFrameGradesFromTheFrameThePlayerShows)
{
    struct Look { bool dynamic; uint32_t cutIn; bool curve; };
    const Look looks[] = { { false, 1, false }, { true, 1, false }, { true, 2, true } };
    for( const Look &look : looks )
    {
        MlvPipelineFixture damaged;
        ASSERT_TRUE( openAnchorClip( damaged, { 0 }, true ) );
        damaged.receipt().setLookAssistDynamic( look.dynamic );
        damaged.receipt().setCutIn( look.cutIn );
        const AnchorSolve stepped = solveAt( damaged, 0 );
        ASSERT_TRUE( stepped.applied );
        ASSERT_EQ( 1, mlvFrameIsKnownBad( damaged.video(), 0 ) );   // the solve itself found it
        ASSERT_TRUE( stepped.log.contains( QLatin1String( "anchor_frame requested=0 used=1 reason=unreadable_frame" ) ) );
        ASSERT_TRUE( stepped.appliedLine.contains( QLatin1String( "LOOK_ASSIST applied frame=1 " ) ) );

        MlvPipelineFixture reference;
        ASSERT_TRUE( openAnchorClip( reference, { 0 }, true ) );
        reference.receipt().setLookAssistDynamic( look.dynamic );
        reference.receipt().setCutIn( look.cutIn );
        const AnchorSolve direct = solveAt( reference, 1 );
        ASSERT_TRUE( direct.applied );
        ASSERT_FALSE( direct.log.contains( QLatin1String( "anchor_frame" ) ) );

        ASSERT_TRUE( stepped.sliders == direct.sliders );
        ASSERT_TRUE( stepped.curve == direct.curve );
        ASSERT_TRUE( stepped.keyframes == direct.keyframes );
        ASSERT_EQ( look.curve, !stepped.keyframes.isEmpty() );
        ASSERT_EQ( direct.receiptBlack, stepped.receiptBlack );
        ASSERT_EQ( direct.receiptWhite, stepped.receiptWhite );
        ASSERT_EQ( direct.clipBlack, stepped.clipBlack );
        ASSERT_EQ( direct.clipWhite, stepped.clipWhite );
        ASSERT_TRUE( stepped.appliedLine == direct.appliedLine );
    }
}

// T2: frame 7 is not known bad when frame 8 steps back to it, so one step is not enough.
TEST(ExportRenderedLookAssistGrade, ARunOfDamagedFramesStepsToTheFirstGoodOne)
{
    MlvPipelineFixture damaged;
    ASSERT_TRUE( openAnchorClip( damaged, { 7, 8 }, true ) );
    const AnchorSolve stepped = solveAt( damaged, 8 );
    ASSERT_TRUE( stepped.applied );
    ASSERT_TRUE( stepped.log.contains( QLatin1String( "anchor_frame requested=8 used=6 reason=unreadable_frame" ) ) );

    MlvPipelineFixture reference;
    ASSERT_TRUE( openAnchorClip( reference, { 7, 8 }, true ) );
    const AnchorSolve direct = solveAt( reference, 6 );
    ASSERT_TRUE( direct.applied );
    ASSERT_TRUE( stepped.sliders == direct.sliders );
    ASSERT_TRUE( stepped.curve == direct.curve );
    ASSERT_EQ( direct.clipBlack, stepped.clipBlack );
    ASSERT_EQ( direct.clipWhite, stepped.clipWhite );
    ASSERT_TRUE( stepped.appliedLine == direct.appliedLine );
}

// T3: every frame is already marked bad. Skipped as before, with the raw levels of the entry.
TEST(ExportRenderedLookAssistGrade, AClipWithNoGoodFrameIsSkippedAsBefore)
{
    MlvPipelineFixture fixture;
    ASSERT_TRUE( openAnchorClip( fixture, {} ) );
    mlvObject_t *video = fixture.video();
    for( uint64_t frame : allFrames( video ) ) ASSERT_EQ( 1, mlvMarkFrameBad( video, frame ) );
    const int receiptBlack = fixture.receipt().rawBlack();
    const int receiptWhite = fixture.receipt().rawWhite();
    const int clipBlack = static_cast<int>( getMlvBlackLevel( video ) );
    const int clipWhite = static_cast<int>( getMlvWhiteLevel( video ) );
    const AnchorSolve solve = solveAt( fixture, 0 );
    ASSERT_FALSE( solve.applied );
    ASSERT_TRUE( solve.log.contains( QLatin1String( "empty analysis stats frame=0 " ) ) );
    ASSERT_FALSE( solve.log.contains( QLatin1String( "anchor_frame" ) ) );
    ASSERT_EQ( receiptBlack, solve.receiptBlack );
    ASSERT_EQ( receiptWhite, solve.receiptWhite );
    ASSERT_EQ( clipBlack, solve.clipBlack );
    ASSERT_EQ( clipWhite, solve.clipWhite );
}

// T5. The one solve of this group that keeps the high-quality Dual ISO blend.
TEST(ExportRenderedLookAssistGrade, AGoodCutInFrameIsNeverMoved)
{
    MlvPipelineFixture fixture;
    ASSERT_TRUE( openAnchorClip( fixture, {} ) );
    const AnchorSolve solve = solveAt( fixture, 0 );
    ASSERT_TRUE( solve.applied );
    ASSERT_TRUE( solve.appliedLine.contains( QLatin1String( "LOOK_ASSIST applied frame=0 " ) ) );
    ASSERT_FALSE( solve.log.contains( QLatin1String( "anchor_frame" ) ) );
}

// A frame that reads as black but is not marked bad is not stepped over. The read is refused for the clip's geometry (a
// bit depth no raw frame has, for the call only), which is no property of the frame's bytes and marks nothing.
TEST(ExportRenderedLookAssistGrade, ABlackFrameThatIsNotMarkedBadIsSkippedAsBefore)
{
    MlvPipelineFixture fixture;
    ASSERT_TRUE( openAnchorClip( fixture, {} ) );
    mlvObject_t *video = fixture.video();
    const int bits = video->RAWI.raw_info.bits_per_pixel;
    int polls = 0;
    video->RAWI.raw_info.bits_per_pixel = 17;
    const AnchorSolve solve = solveAt( fixture, 0, [&]() { return ++polls > 50; } );   // a search that never ends fails here
    video->RAWI.raw_info.bits_per_pixel = bits;
    ASSERT_FALSE( solve.applied );
    ASSERT_EQ( static_cast<int64_t>( 0 ), mlvBadFrameCount( video ) );
    ASSERT_TRUE( solve.log.contains( QLatin1String( "empty analysis stats frame=0 " ) ) );
    ASSERT_FALSE( solve.log.contains( QLatin1String( "anchor_frame" ) ) );
}

// The search ends. No frame can be read and none is known bad yet, so every turn finds one more bad frame: the longest
// search there is. Each frame is read once, then the clip is skipped.
TEST(ExportRenderedLookAssistGrade, TheSearchForAGoodFrameEndsWhenEveryFrameUpToCutOutIsBad)
{
    MlvPipelineFixture probe;
    ASSERT_TRUE( openAnchorClip( probe, {} ) );
    const std::vector<uint64_t> frames = allFrames( probe.video() );
    ASSERT_TRUE( frames.size() > 9 );

    MlvPipelineFixture fixture;
    ASSERT_TRUE( openAnchorClip( fixture, frames ) );
    fixture.receipt().setCutIn( 5 );
    fixture.receipt().setCutOut( static_cast<uint32_t>( frames.size() ) );
    const CountDecodes counting;
    // r13: with a stop check, as the export has one, the analysis asks for no prefetch, so every decode counted is its own.
    const AnchorSolve solve = solveAt( fixture, 4, []() { return false; } );
    std::vector<uint32_t> reads;
    for( uint64_t frame : frames ) reads.push_back( mlvRawUint16DecodeCountForTesting( frame ) );
    ASSERT_FALSE( solve.applied );
    ASSERT_TRUE( solve.log.contains( QLatin1String( "empty analysis stats" ) ) );
    ASSERT_FALSE( solve.log.contains( QLatin1String( "anchor_frame" ) ) );   // r4: no frame was used
    ASSERT_TRUE( reads == std::vector<uint32_t>( frames.size(), 1u ) );
    ASSERT_EQ( static_cast<int64_t>( frames.size() ), mlvBadFrameCount( fixture.video() ) );

    // Cut Out before the end of the clip: every frame up to it is marked bad and a good one follows. The search ends on
    // that one, as mlvResolveDisplayFrame gives it to the player.
    MlvPipelineFixture shortCut;
    ASSERT_TRUE( openAnchorClip( shortCut, {}, true ) );
    shortCut.receipt().setCutIn( 1 );
    shortCut.receipt().setCutOut( 8 );
    for( uint64_t frame = 0; frame < 8; ++frame ) ASSERT_EQ( 1, mlvMarkFrameBad( shortCut.video(), frame ) );
    ASSERT_EQ( static_cast<int64_t>( 8 ), mlvResolveDisplayFrame( shortCut.video(), 0 ) );
    const AnchorSolve after = solveAt( shortCut, 0 );
    ASSERT_TRUE( after.applied );
    ASSERT_TRUE( after.log.contains( QLatin1String( "anchor_frame requested=0 used=8 reason=unreadable_frame" ) ) );
}

// The search keeps the caller's deadline. The clock is the number of frame reads times the cost of one, so no time
// passes: a budget swept from zero to past the whole search allows exactly the reads that start inside it.
TEST(ExportRenderedLookAssistGrade, TheSearchForAGoodFrameStopsAtTheDeadline)
{
    MlvPipelineFixture probe;
    ASSERT_TRUE( openAnchorClip( probe, {} ) );
    MlvPipelineFixture fixture;
    ASSERT_TRUE( openAnchorClip( fixture, allFrames( probe.video() ) ) );
    mlvObject_t *video = fixture.video();
    // Every read is refused before the disk, so the frame size only sets how much black the sweep's 600-odd reads average.
    video->RAWI.xRes = 320;
    video->RAWI.yRes = 240;
    const uint32_t frames = static_cast<uint32_t>( getMlvFrames( video ) );
    const uint32_t costs[] = { 1, 3 };
    for( uint32_t cost : costs )
    {
        for( uint32_t budget = 0; budget <= cost * frames + 2; ++budget )
        {
            ASSERT_EQ( 0, mlvFrameHealthInit( video ) );
            const CountDecodes counting;
            const AnchorSolve solve = solveAt( fixture, 0, [&]() { return frameReads( video ) * cost >= budget; } );
            const uint32_t reads = frameReads( video );
            const uint32_t startedInside = ( budget + cost - 1 ) / cost;
            ASSERT_FALSE( solve.applied );
            ASSERT_EQ( startedInside < frames ? startedInside : frames, reads );
            // Only a search that finished inside the budget says that the clip has no usable frame. r4: a budget that
            // ends during the last read says nothing, because that read may have failed on the budget and not on the frame.
            ASSERT_EQ( budget > cost * frames, solve.log.contains( QLatin1String( "empty analysis stats" ) ) );
        }
    }
}

// ---- r4: Ctrl+C in the rendered export ------------------------------------------------------------------------------
// The whole rendered export runs in-process through BatchRunner::run, so its own cancel flag, handler and call of the
// solve are the ones under test. The flag is set by a real SIGINT that is raised from inside a frame read, at a fixed read
// or poll, never at a time. The clip is the tracked fixture; its frames are lost in the open clip's index in memory.
namespace
{

const long kDigestBlock = 1024 * 1024;   // ReceiptApplier::sourceDigest reads the clip in blocks of this size

struct ExportCancel
{
    bool loseEveryFrame = false;
    uint32_t atRead = 0;    // raise while the n-th frame read since the clip was opened runs; 0 = never
    long atPoll = 0;        // raise at the n-th stop check of the analysis; 0 = never
    bool inDigest = false;  // r11: raise when the evidence digest has read its first block and asks before the second
    long previousAt = -1;   // where the clip's file stood at the check before
    bool inControls = false;   // r11: raise while the controls line of the evidence is written
    uint64_t frames = 0;    // set when the export has opened the clip
    long polls = 0;
    bool analysisEnded = false;
    bool raised = false;
    // r6, all three from the raise to the end of the analysis:
    const void *outerBudget = nullptr;   // the test's own budget; any other one on the thread is the analysis's
    FILE *file = nullptr;                // the clip's file; the raise parks it at byte 0
    long clipBytes = -1;                 // where the file stands: the bytes that were read from it
    uint32_t frame0Reads = 0;            // reads of frame 0 that the analysis began, before and after the raise
    // r13: the prefetch workers of the clip, which are not the thread under test.
    bool openingWorker = false;       // have one at work when the hook begins, as opening the clip can leave one
    bool releaseThreadFails = false;  // r15: the thread that releases that worker does not start
    mlvObject_t *video = nullptr;     // the export's clip, set with frames
    bool workerParked = false;        // openingWorker found its worker
    bool prefetchEnded = false;
    int workersAtChange = -1;         // workers that were decoding when the hook changed the clip
    uint64_t workerDecodesBefore = 0;
    uint64_t workerDecodes = 0;       // decodes that workers finished since the count began, seen at the last check
};
ExportCancel g_exportCancel;

int busyWorkers( mlvObject_t *video )
{
    pthread_mutex_lock( &video->raw_uint16_prefetch_mutex );
    const int busy = video->raw_uint16_prefetch_worker_busy;
    pthread_mutex_unlock( &video->raw_uint16_prefetch_mutex );
    return busy;
}

uint32_t prefetchGeneration( mlvObject_t *video )
{
    pthread_mutex_lock( &video->raw_uint16_prefetch_mutex );
    const uint32_t generation = video->raw_uint16_prefetch_generation;
    pthread_mutex_unlock( &video->raw_uint16_prefetch_mutex );
    return generation;
}

uint64_t finishedWorkerDecodes( mlvObject_t *video )
{
    mlvRawUint16PrefetchStats_t stats;
    getMlvRawUint16PrefetchStats( video, &stats );
    return stats.worker_decodes + getMlvRawUint16PrefetchDecodeFailures( video );
}

// r15, sol r14 blocker: the hold is process-wide, so it belongs to a member of ParkedWorker. The member frees it on every way
// out, also when that constructor throws and ~ParkedWorker does not run. Then it waits, so no worker decodes in the next row.
struct PrefetchHold
{
    mlvObject_t *video;
    ~PrefetchHold()
    {
        if( !video ) return;
        mlvSetRawUint16PrefetchHoldBeforeDecodeForTesting( 0 );
        mlvWaitForRawUint16PrefetchIdleForTesting( video, 10000 );
    }
};

// A worker that has claimed a frame and is parked before it decodes it. It goes on when somebody cancels the prefetch, who
// then waits for it, or else at the end of the hook. A null clip has none.
class ParkedWorker
{
public:
    explicit ParkedWorker( mlvObject_t *clip ) : video( clip ), hold{ clip }
    {
        if( !video ) return;
        endPrefetch( video );   // an empty ring, so that the read below leaves a frame to claim
        std::vector<uint16_t> pixels( static_cast<size_t>( getMlvWidth( video ) ) * getMlvHeight( video ) );
        const mlvAnalysisBudget_t own = mlvSwapAnalysisBudget( {} );   // a thread with a stop check asks for no prefetch
        mlvSetRawUint16PrefetchHoldBeforeDecodeForTesting( 1 );
        getMlvRawFrameUint16( video, 0, pixels.data() );
        mlvSwapAnalysisBudget( own );
        g_exportCancel.workerParked = mlvWaitForRawUint16PrefetchHeldBeforeDecodeForTesting( 10000 ) != 0;
        const uint32_t generation = prefetchGeneration( video );
        // What std::thread throws when the system has no thread to give.
        if( g_exportCancel.releaseThreadFails )
            throw std::system_error( std::make_error_code( std::errc::resource_unavailable_try_again ) );
        release = std::thread( [this, generation]() {
            while( !hookEnds && prefetchGeneration( video ) == generation )
                std::this_thread::sleep_for( std::chrono::milliseconds( 1 ) );
            mlvSetRawUint16PrefetchHoldBeforeDecodeForTesting( 0 );
        } );
    }
    ~ParkedWorker()
    {
        if( !video ) return;
        hookEnds = true;
        release.join();
    }
    ParkedWorker( const ParkedWorker & ) = delete;
    ParkedWorker &operator=( const ParkedWorker & ) = delete;

private:
    mlvObject_t *video;
    PrefetchHold hold;
    std::atomic<bool> hookEnds{ false };
    std::thread release;
};

// r9: an export that nobody stops. The test installs no budget of its own, because any budget turns raw prefetch off. The
// clip's prefetch counters are read where the analysis logs its result, and again after a control read that the export's
// own thread makes when the analysis has returned.
struct HealthyExport
{
    mlvObject_t *video = nullptr;   // the export's clip, while it is open
    bool idleAtStart = false, idleAfterAnalysis = false, idleAfterControl = false;
    int controlResult = -1;
    uint64_t analysisReads = 0;                  // decodes that the clip object's readers made in the analysis
    mlvRawUint16PrefetchStats_t analysis = {};   // from the open clip, with an idle and empty ring, to the applied line
    mlvRawUint16PrefetchStats_t control = {};    // the control read alone
};
HealthyExport *g_healthyExport = nullptr;

void ignoreSignal( int ) {}

void onRenderedClipOpen( mlvObject_t *video, int framesDone )
{
    if( framesDone != -2 ) return;
    ExportCancel &c = g_exportCancel;
    c.video = video;
    c.frames = getMlvFrames( video );
    if( video->filenum == 1 ) c.file = video->file[0];
    ParkedWorker opening( c.openingWorker ? video : nullptr );
    // Opening the clip reads frames through prefetch (its cache threads). The test ends that before it changes the clip and
    // before the count begins; the export itself does not.
    c.prefetchEnded = endPrefetch( video );
    c.workersAtChange = busyWorkers( video );
    if( g_healthyExport )
    {
        g_healthyExport->video = video;
        g_healthyExport->idleAtStart = c.prefetchEnded;
        mlvResetRawUint16PrefetchStats( video );
    }
    if( c.loseEveryFrame )
    {
        // Past the end of the file: the read of the frame's header comes back short, so the frame is refused as bad data.
        for( uint64_t frame = 0; frame < c.frames; ++frame )
            video->video_index[frame].block_offset = uint64_t( 1 ) << 40;
        mlvFrameHealthInit( video );
    }
    resetMlvCache( video );
    resetMlvCachedFrame( video );
    c.workerDecodesBefore = finishedWorkerDecodes( video );
    mlvResetRawUint16DecodeCountsForTesting( 1 );
}

void onExportLine( const QString &line )
{
    const bool applied = line.contains( QLatin1String( "LOOK_ASSIST applied " ) );
    if( applied ) g_exportCancel.analysisEnded = true;
    if( g_exportCancel.inControls && !g_exportCancel.raised && line.contains( QLatin1String( "LOOK_ASSIST controls " ) ) )
    {
        g_exportCancel.raised = true;
        std::raise( SIGINT );
    }
    if( !g_healthyExport || !g_healthyExport->video ) return;
    HealthyExport &h = *g_healthyExport;
    if( applied )
    {
        h.idleAfterAnalysis = mlvWaitForRawUint16PrefetchIdleForTesting( h.video, 10000 ) != 0;
        getMlvRawUint16PrefetchStats( h.video, &h.analysis );
        for( uint64_t frame = 0; frame < g_exportCancel.frames; ++frame )
            h.analysisReads += mlvRawUint16DecodeCountForTesting( frame );
    }
    else if( line.contains( QLatin1String( "RENDER_LOOK applied=true" ) ) )
    {
        // The runner logs this line after the analysis has returned, on the same thread and for the same clip. The control
        // starts with an empty ring: a ring that still holds the next frames would leave its worker nothing to decode.
        std::vector<uint16_t> pixels( static_cast<size_t>( getMlvWidth( h.video ) ) * getMlvHeight( h.video ) );
        mlvCancelPreviewPrefetch( h.video );
        mlvResetRawUint16PrefetchStats( h.video );
        h.controlResult = getMlvRawFrameUint16( h.video, 0, pixels.data() );
        h.idleAfterControl = mlvWaitForRawUint16PrefetchIdleForTesting( h.video, 10000 ) != 0;
        getMlvRawUint16PrefetchStats( h.video, &h.control );
    }
}

// Every frame read asks its thread's analysis budget between its steps. This one never stops a read itself.
bool pollExport()
{
    ExportCancel &c = g_exportCancel;
    if( c.video ) c.workerDecodes = finishedWorkerDecodes( c.video ) - c.workerDecodesBefore;
    if( c.analysisEnded ) return false;
    if( c.raised )
    {
        const mlvAnalysisBudget_t asked = mlvSwapAnalysisBudget( {} );
        mlvSwapAnalysisBudget( asked );
        if( c.clipBytes < 0 || asked.context == c.outerBudget ) return false;   // the analysis has ended
        c.clipBytes = std::ftell( c.file );
        c.frame0Reads = mlvRawUint16DecodeCountForTesting( 0 );
        return false;
    }
    uint32_t reads = 0;
    for( uint64_t frame = 0; frame < c.frames; ++frame ) reads += mlvRawUint16DecodeCountForTesting( frame );
    if( reads == 0 ) return false;   // the first thumbnail has not started
    ++c.polls;
    // Only the digest asks at byte 0 and then at the end of the first block: it reads the whole file in blocks of 1 MiB.
    const long at = c.inDigest && c.file ? std::ftell( c.file ) : -1;
    const bool secondBlock = c.previousAt == 0 && at == kDigestBlock;
    c.previousAt = at;
    if( ( c.atRead && reads >= c.atRead ) || ( c.atPoll && c.polls >= c.atPoll ) || secondBlock )
    {
        c.raised = true;   // once: Windows resets the handler when it runs
        // A read asks first in its seek, before it touches the file, and nothing asks between the search's own check and
        // that seek. So for atRead the flag comes up where it would between the check and the call.
        if( c.atRead && c.file && std::fseek( c.file, 0, SEEK_SET ) == 0 ) c.clipBytes = 0;
        std::raise( SIGINT );
    }
    return false;
}

struct ExportRun
{
    int exitCode = -1;
    QString log;
    std::vector<uint32_t> reads;
    int outputFiles = 0;
    int count( const char *text ) const { return static_cast<int>( log.count( QLatin1String( text ) ) ); }
};

ExportRun runRenderedExport( const ExportCancel &cancel, bool dynamic, int cutOut, HealthyExport *healthy = nullptr )
{
    ExportRun run;
    QTemporaryDir dir;
    const QString receiptPath = dir.filePath( QStringLiteral( "look.marxml" ) );
    QFile receiptFile( receiptPath );
    if( !receiptFile.open( QIODevice::WriteOnly ) ) return run;
    // dualIso 2 = the Dual ISO preview, see openTiny: the same analysis, without the high-quality blend of every frame.
    receiptFile.write( QStringLiteral( "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<receipt version=\"4\" mlvapp=\"1.14\">\n"
                                       "<dualIso>2</dualIso>\n<lookAssistEnabled>1</lookAssistEnabled>\n<lookAssistDynamic>%1</lookAssistDynamic>\n"
                                       "<cutIn>1</cutIn>\n<cutOut>%2</cutOut>\n</receipt>\n" )
                           .arg( QString::number( dynamic ? 1 : 0 ), QString::number( cutOut ) ).toUtf8() );
    receiptFile.close();

    const bool batchMode = BatchContext::isBatchMode();
    const bool validate = BatchContext::rawLevelsValidate();
    const QString receiptBefore = BatchContext::receiptPath();
    const QString ffmpegBefore = BatchContext::renderedVideoFfmpegExecutable();
    const BatchExportFormatRequest requestBefore = BatchContext::exportFormatRequest();
    BatchExportFormatRequest request;
    request.format = BatchExportFormat::RenderedVideo;
    request.renderedCodec = BatchRenderedVideoCodec::H264;
    request.renderedContainer = BatchRenderedVideoContainer::Mp4;
    const QString clip = repo_file_path( QString::fromLatin1( kAnchorClip ) );
    const QString logPath = dir.filePath( QStringLiteral( "export.log" ) );
    void ( *const handlerBefore )( int ) = std::signal( SIGINT, ignoreSignal );
    {
        // r15: everything here is process-wide, so it is put back on every way out, also when the export throws.
        const auto restore = qScopeGuard( [&]() {
            g_healthyExport = nullptr;
            if( healthy ) healthy->video = nullptr;   // the export has freed it
            if( handlerBefore != SIG_ERR ) std::signal( SIGINT, handlerBefore );
            BatchRunner::setExportLoopMlvMutatorForTests( nullptr );
            BatchLogger::setProgressSink( nullptr, nullptr );
            BatchLogger::shutdown();
            mlvResetRawUint16DecodeCountsForTesting( 0 );
            BatchContext::setRenderedVideoFfmpegExecutable( ffmpegBefore );
            BatchContext::setExportFormatRequest( requestBefore );
            BatchContext::setReceiptPath( receiptBefore );
            BatchContext::setRawLevelsValidate( validate );
            BatchContext::setBatchMode( batchMode );
        } );
        BatchContext::setBatchMode( true );
        BatchContext::setRawLevelsValidate( false );   // it reads frames before the analysis does
        BatchContext::setReceiptPath( receiptPath );
        BatchContext::setExportFormatRequest( request );
        BatchContext::setRenderedVideoFfmpegExecutable( clip );   // exists, but is no program: no encoder ever starts
        BatchLogger::init( logPath );
        BatchLogger::setProgressSink( &onExportLine, nullptr );
        g_exportCancel = cancel;
        g_healthyExport = healthy;
        BatchRunner::setExportLoopMlvMutatorForTests( &onRenderedClipOpen );
        {
            // An empty check installs nothing: a healthy export has only the budget that the runner gives the analysis.
            const ReceiptApplier::AnalysisIoScope io( healthy ? std::function<bool()>() : std::function<bool()>( pollExport ) );
            g_exportCancel.outerBudget = &io;
            run.exitCode = BatchRunner::run( clip, dir.filePath( QStringLiteral( "out" ) ) );
        }
        for( uint64_t frame = 0; frame < g_exportCancel.frames; ++frame )
            run.reads.push_back( mlvRawUint16DecodeCountForTesting( frame ) );
    }
    QFile logFile( logPath );
    if( logFile.open( QIODevice::ReadOnly | QIODevice::Text ) ) run.log = QString::fromUtf8( logFile.readAll() );
    QDirIterator outputs( dir.filePath( QStringLiteral( "out" ) ), QDir::Files | QDir::Hidden, QDirIterator::Subdirectories );
    for( ; outputs.hasNext(); outputs.next() ) ++run.outputFiles;
    // r13, for every rendered row: no worker was at work when the hook changed the clip, and none decoded a frame while the
    // export's own decodes were counted. (A healthy export has no check to look at this; its row reads the ring's counters.)
    g_exportCancel.video = nullptr;   // the export has freed it
    ASSERT_EQ( static_cast<uint64_t>( 0 ), g_exportCancel.workerDecodes );
    ASSERT_EQ( 0, g_exportCancel.workersAtChange );
    ASSERT_TRUE( g_exportCancel.prefetchEnded );
    return run;
}

} // namespace

// sol r3 blocker: the cancel arrives during the read of the n-th damaged frame. No thumbnail starts after it, and the
// export reports the cancellation, not a clip without a readable frame.
// r5: n = first, second, middle, last but one, last: the ends of the search and one inside. r4 swept all 16 once, all passed.
TEST(ExportRenderedLookAssistGrade, CtrlCDuringTheSearchForAGoodFrameStartsNoFurtherThumbnail)
{
    ExportCancel cancel;
    cancel.loseEveryFrame = true;
    const ExportRun whole = runRenderedExport( cancel, false, 1 );
    const uint32_t frames = static_cast<uint32_t>( whole.reads.size() );
    ASSERT_TRUE( frames > 9 );
    ASSERT_EQ( 4, whole.exitCode );
    ASSERT_TRUE( whole.reads == std::vector<uint32_t>( frames, 1u ) );
    ASSERT_EQ( 1, whole.count( "LOOK_ASSIST skipped: empty analysis stats" ) );
    ASSERT_EQ( 0, whole.count( "RENDER_CANCELLED" ) );

    const uint32_t cancelledReads[] = { 1, 2, frames / 2, frames - 1, frames };
    for( uint32_t read : cancelledReads )
    {
        cancel.atRead = read;
        const ExportRun run = runRenderedExport( cancel, false, 1 );
        ASSERT_TRUE( g_exportCancel.raised );
        // r6: frame 0 is counted too. The analysis begins it once, before the flag or as the flag comes up, and never again.
        // After the analysis the debayer advisor may ask for it once more, if it was not found bad, before the export looks
        // at its flag.
        ASSERT_EQ( 1u, g_exportCancel.frame0Reads );
        ASSERT_TRUE( run.reads[0] - g_exportCancel.frame0Reads <= ( read == 1 ? 1u : 0u ) );
        ASSERT_EQ( 0L, g_exportCancel.clipBytes );   // r6: the read that the flag met took nothing from the clip
        ASSERT_EQ( 0, run.outputFiles );
        uint32_t startedAfter = 0;
        for( uint32_t frame = 1; frame < frames; ++frame )
        {
            if( frame < read ) ASSERT_EQ( 1u, run.reads[frame] );
            else startedAfter += run.reads[frame];
        }
        ASSERT_EQ( 0u, startedAfter );
        ASSERT_EQ( 4, run.exitCode );
        ASSERT_EQ( 1, run.count( "[BATCH] RENDER_CANCELLED " ) );
        ASSERT_EQ( 0, run.count( "LOOK_ASSIST skipped" ) );
        ASSERT_EQ( 0, run.count( "anchor_frame" ) );
        ASSERT_EQ( 0, run.count( "LOOK_ASSIST applied " ) );
        ASSERT_EQ( 0, run.count( "RENDER_LOOK" ) );
    }
}

// r13, sol r12 blocker: opening the clip can leave a prefetch worker with a frame that it has claimed. Here one is there for
// certain. The hook must end it before it loses the frames: else the worker decodes in the changed clip, and the cancel at
// the second read counts its read too. runRenderedExport looks at the workers of every rendered row.
TEST(ExportRenderedLookAssistGrade, AWorkerOfTheOpeningEndsBeforeTheFramesAreLost)
{
    ExportCancel cancel;
    cancel.loseEveryFrame = true;
    cancel.openingWorker = true;
    cancel.atRead = 2;
    const ExportRun run = runRenderedExport( cancel, false, 1 );
    ASSERT_TRUE( g_exportCancel.workerParked );
    ASSERT_TRUE( g_exportCancel.raised );
    ASSERT_EQ( 1u, g_exportCancel.frame0Reads );
    ASSERT_EQ( 0L, g_exportCancel.clipBytes );
    ASSERT_TRUE( run.reads.size() > 9 );
    for( size_t frame = 0; frame < run.reads.size(); ++frame ) ASSERT_EQ( frame < 2 ? 1u : 0u, run.reads[frame] );
    ASSERT_EQ( 4, run.exitCode );
    ASSERT_EQ( 1, run.count( "[BATCH] RENDER_CANCELLED " ) );
}

// r15, sol r14 blocker: the thread that releases the parked worker does not start, so the hook throws through the export. The
// hold and the export's settings are free again, the clip can be closed, and a following clip opens, prefetches and closes.
TEST(ExportRenderedLookAssistGrade, AReleaseThreadThatDoesNotStartLeavesNoPrefetchHold)
{
    // Without the repair the row fails at the held count below, and this lets it and the rows after it end.
    const auto endHold = qScopeGuard( []() { mlvSetRawUint16PrefetchHoldBeforeDecodeForTesting( 0 ); } );
    const bool batchMode = BatchContext::isBatchMode();
    ExportCancel cancel;
    cancel.openingWorker = true;
    cancel.releaseThreadFails = true;
    bool threw = false;
    try { runRenderedExport( cancel, false, 1 ); }
    catch( const std::system_error &error ) { threw = error.code() == std::errc::resource_unavailable_try_again; }
    ASSERT_TRUE( threw );
    ASSERT_TRUE( g_exportCancel.workerParked );
    ASSERT_EQ( 0, mlvRawUint16PrefetchHeldCountForTesting() );   // a parked worker goes on only when the hold is free
    ASSERT_EQ( batchMode, BatchContext::isBatchMode() );
    mlvObject_t *const clip = g_exportCancel.video;   // the exception went past the export's own cleanup
    processingObject_t *const processing = clip->processing;
    g_exportCancel.video = nullptr;
    freeMlvObject( clip );
    freeProcessingObject( processing );

    MlvPipelineFixture next;
    ASSERT_TRUE( openAnchorClip( next, {}, true ) );
    std::vector<uint16_t> pixels( static_cast<size_t>( next.width() ) * next.height() );
    mlvResetRawUint16PrefetchStats( next.video() );
    ASSERT_EQ( 0, getMlvRawFrameUint16( next.video(), 0, pixels.data() ) );
    ASSERT_TRUE( mlvWaitForRawUint16PrefetchIdleForTesting( next.video(), 10000 ) != 0 );
    mlvRawUint16PrefetchStats_t stats;
    getMlvRawUint16PrefetchStats( next.video(), &stats );
    ASSERT_TRUE( stats.worker_decodes >= 1 );
}

// r6, luna r5 blocker: the flag comes up directly after a check answered "go on", so the thumbnail call after that check
// begins with the flag set. That one call begins, takes no byte from the clip, and ends the search. Frame 0 is the first
// read; frame 1 is the search's read after frame 0 was lost. Both frames are good, so a read that did not ask would succeed.
// The bytes are counted at the clip's file: it is parked at byte 0 with the flag, so where it stands is what was read.
TEST(ExportRenderedLookAssistGrade, AStopBetweenTheCheckAndTheThumbnailReadsNothingFromTheClip)
{
    for( uint64_t frame = 0; frame < 2; ++frame )
    {
        const std::vector<uint64_t> lost( static_cast<size_t>( frame ), 0 );   // none, or frame 0
        // The check directly before the call is the last one asked while the read of the frame has not begun.
        long lastCheck = 0;
        {
            MlvPipelineFixture probe;
            ASSERT_TRUE( openAnchorClip( probe, lost, true ) );
            const CountDecodes counting;
            solveAt( probe, 0, [&]() {
                if( mlvRawUint16DecodeCountForTesting( frame ) != 0 ) return true;
                ++lastCheck;
                return false;
            } );
        }

        MlvPipelineFixture fixture;
        ASSERT_TRUE( openAnchorClip( fixture, lost, true ) );
        mlvObject_t *video = fixture.video();
        ASSERT_EQ( 1, static_cast<int>( video->filenum ) );
        FILE *file = video->file[0];
        long checks = 0;
        bool flag = false;
        uint32_t readsBefore = 0;
        const CountDecodes counting;
        const AnchorSolve solve = solveAt( fixture, 0, [&]() {
            const bool answer = flag;
            if( ++checks == lastCheck )
            {
                readsBefore = frameReads( video );
                flag = std::fseek( file, 0, SEEK_SET ) == 0;
            }
            return answer;
        } );
        const long clipBytes = std::ftell( file );
        const uint32_t readsAfter = frameReads( video ) - readsBefore;
        const uint32_t readsOfFrame = mlvRawUint16DecodeCountForTesting( frame );
        ASSERT_TRUE( flag );
        ASSERT_EQ( static_cast<uint32_t>( frame ), readsBefore );
        ASSERT_EQ( 1u, readsAfter );     // the call in the gap, and none after it
        ASSERT_EQ( 1u, readsOfFrame );
        ASSERT_EQ( 0L, clipBytes );
        ASSERT_EQ( 0, mlvFrameIsKnownBad( video, frame ) );
        ASSERT_FALSE( solve.applied );
        ASSERT_FALSE( solve.log.contains( QLatin1String( "LOOK_ASSIST applied " ) ) );
        ASSERT_FALSE( solve.log.contains( QLatin1String( "LOOK_ASSIST skipped" ) ) );
        ASSERT_FALSE( solve.log.contains( QLatin1String( "anchor_frame" ) ) );
    }
}

// r9, sol r6 blocker: the stop check of the analysis turns raw prefetch off, also when nobody stops the export. So the
// analysis itself asks for no prefetch. This row proves that and no more; it counts requests and worker decodes.
// Not proven: opening the clip starts a prefetch of its own, and nothing in the export cancels it. The row cancels it and
// waits for an idle ring before it counts. In a real export such a worker could still put the header of another frame into
// the clip when the analysis begins (read from the code, not measured). That each frame is corrected with its own header,
// in the export and in the player, belongs to card LJ92-PREFETCH-SHARED-VIDF-HEADER-RACE-1.
TEST(ExportRenderedLookAssistGrade, TheAnalysisOfAHealthyExportAsksForNoRawPrefetch)
{
    HealthyExport healthy;
    const ExportRun run = runRenderedExport( ExportCancel(), false, 1, &healthy );
    ASSERT_EQ( 1, run.count( "LOOK_ASSIST applied frame=0 " ) );
    ASSERT_EQ( 1, run.count( "RENDER_LOOK applied=true" ) );
    ASSERT_EQ( 0, run.count( "RENDER_CANCELLED" ) );
    ASSERT_TRUE( healthy.idleAtStart );
    ASSERT_TRUE( healthy.analysisReads >= 1 );
    ASSERT_TRUE( healthy.idleAfterAnalysis );
    ASSERT_EQ( static_cast<uint64_t>( 0 ), healthy.analysis.admitted_requests );
    ASSERT_EQ( static_cast<uint64_t>( 0 ), healthy.analysis.worker_decodes );

    // The control: the same clip, thread and counters, outside the analysis. Without it the zeros above would say nothing.
    ASSERT_EQ( 0, healthy.controlResult );
    ASSERT_TRUE( healthy.idleAfterControl );
    ASSERT_EQ( static_cast<uint64_t>( 1 ), healthy.control.admitted_requests );
    ASSERT_TRUE( healthy.control.worker_decodes >= 1 );
}

// The same flag now reaches the rest of the analysis. A cancel at any stage of it grades nothing and logs no verdict that
// comes from the reads it stopped.
// r5: the first check, the middle one, the last: before, inside and after the analysis. r4 swept nine once, all passed.
TEST(ExportRenderedLookAssistGrade, CtrlCLaterInTheAnalysisWritesNoGrade)
{
    for( int dynamic = 0; dynamic < 2; ++dynamic )
    {
        const int cutOut = dynamic ? 16 : 1;
        const ExportRun whole = runRenderedExport( ExportCancel(), dynamic != 0, cutOut );
        const long polls = g_exportCancel.polls;
        ASSERT_EQ( 1, whole.count( "LOOK_ASSIST applied " ) );
        ASSERT_EQ( 1, whole.count( "RENDER_LOOK applied=true" ) );
        ASSERT_EQ( 0, whole.count( "RENDER_CANCELLED" ) );
        const int fallbacks = whole.count( "safety_fallback" );
        ASSERT_TRUE( polls > 8 );
        for( int step = 0; step <= 2; ++step )
        {
            ExportCancel cancel;
            cancel.atPoll = 1 + ( polls - 1 ) * step / 2;
            const ExportRun run = runRenderedExport( cancel, dynamic != 0, cutOut );
            ASSERT_TRUE( g_exportCancel.raised );
            ASSERT_EQ( 4, run.exitCode );
            ASSERT_EQ( 1, run.count( "[BATCH] RENDER_CANCELLED " ) );
            ASSERT_EQ( 0, run.count( "LOOK_ASSIST applied " ) );
            ASSERT_EQ( 0, run.count( "RENDER_LOOK" ) );
            ASSERT_EQ( 0, run.count( "LOOK_ASSIST skipped" ) );
            ASSERT_TRUE( run.count( "safety_fallback" ) <= fallbacks );
        }
    }
}

// ---- r11: the two last checks of the analysis (sol r10, blockers 3 and 4) -------------------------------------------
// The digest of the evidence mode asks the stop before it takes the lock of a chunk and before each block. Swept over every
// check of a clip with two chunks: the stop comes after n checks. The check that meets it stands at the end of the last
// block that was read, and the digest ends there, so no read and no wait for a lock follow.
TEST(ExportRenderedLookAssistGrade, AStoppedEvidenceDigestReadsNoFurtherBlock)
{
    MlvPipelineFixture fixture;
    ASSERT_TRUE( openTiny( fixture, true ) );
    mlvObject_t *video = fixture.video();
    ASSERT_TRUE( endPrefetch( video ) );
    ASSERT_EQ( 1, static_cast<int>( video->filenum ) );
    const QString clip = repo_file_path( QString::fromLatin1( kTinyClip ) );
    const long clipSize = static_cast<long>( QFile( clip ).size() );
    const long blocks = ( clipSize + kDigestBlock - 1 ) / kDigestBlock;
    ASSERT_TRUE( blocks > 2 );
    ASSERT_TRUE( clipSize % kDigestBlock != 0 );
    // The second chunk is the same file again, in place of a split clip. The digest looks only at these three fields.
    FILE *files[2] = { video->file[0], std::fopen( QFile::encodeName( clip ).constData(), "rb" ) };
    ASSERT_TRUE( files[1] != nullptr );
    pthread_mutex_t locks[2];
    pthread_mutex_init( &locks[0], nullptr );
    pthread_mutex_init( &locks[1], nullptr );
    FILE **const filesBefore = video->file;
    pthread_mutex_t *const locksBefore = video->main_file_mutex;
    const long perChunk = blocks + 2;   // the lock, each block, and the read that meets the end of the file
    const long all = 2 * perChunk;
    struct Turn { QString digest; long checks = 0; long stoodAt[2] = { -1, -1 }; long endsAt[2] = { -1, -1 }; bool lockFree = true; };
    std::vector<Turn> turns( static_cast<size_t>( all + 1 ) );
    const auto restore = qScopeGuard( [&]() {   // before the fixture closes the clip, also after a throw
        video->file = filesBefore;
        video->main_file_mutex = locksBefore;
        video->filenum = 1;
        std::fclose( files[1] );
        pthread_mutex_destroy( &locks[0] );
        pthread_mutex_destroy( &locks[1] );
    } );
    video->file = files;
    video->main_file_mutex = locks;
    video->filenum = 2;
    const QString whole = ReceiptApplier::sourceDigest( video );
    for( long n = 0; n <= all; ++n )
    {
        Turn &turn = turns[static_cast<size_t>( n )];
        for( FILE *file : files ) std::fseek( file, 7, SEEK_SET );
        {
            const ReceiptApplier::AnalysisIoScope io( [&]() {
                const long check = turn.checks++;
                const int chunk = check < perChunk ? 0 : 1;
                if( check % perChunk == 0 )   // the check before the lock: nobody may hold it yet
                {
                    if( pthread_mutex_trylock( &locks[chunk] ) == 0 ) pthread_mutex_unlock( &locks[chunk] );
                    else turn.lockFree = false;
                }
                if( check < n ) return false;
                if( turn.stoodAt[chunk] < 0 ) turn.stoodAt[chunk] = std::ftell( files[chunk] );
                return true;
            } );
            turn.digest = ReceiptApplier::sourceDigest( video );
        }
        for( int chunk = 0; chunk < 2; ++chunk ) turn.endsAt[chunk] = std::ftell( files[chunk] );
    }

    ASSERT_EQ( 64, static_cast<int>( whole.size() ) );
    for( long n = 0; n <= all; ++n )
    {
        const Turn &turn = turns[static_cast<size_t>( n )];
        ASSERT_TRUE( turn.lockFree );
        // Only at the last check has every byte of both chunks been read before the stop: then the digest is the clip's.
        ASSERT_TRUE( turn.digest == ( n < all - 1 ? QString() : whole ) );
        // A stop at the end of the first chunk is met again before the lock of the second.
        ASSERT_EQ( n == all ? all : n == perChunk - 1 ? n + 2 : n + 1, turn.checks );
        for( int chunk = 0; chunk < 2; ++chunk )
        {
            const long slot = n - chunk * perChunk;   // 0 = before the lock, 1 = before the first block
            const long expected = slot >= 0 && slot < perChunk
                ? ( slot == 0 ? 7L : slot == perChunk - 1 ? clipSize : ( slot - 1 ) * kDigestBlock )
                : chunk == 1 && n == perChunk - 1 ? 7L : -1L;
            ASSERT_EQ( expected, turn.stoodAt[chunk] );
            ASSERT_EQ( 7L, turn.endsAt[chunk] );   // the decoder's position is put back
        }
    }
}

// The same stop in the whole analysis: no digest and no grade are logged. The stop comes at the digest's check before the
// lock, then before its first block, then before its second. The control, which nobody stops, shows where these three are:
// only the digest asks at byte 0 and then at the end of the first block, and its check before the lock is the one before.
// One check can ask more than once: this clip falls back to the master pass, a second analysis inside the first, and each
// of the two asks the caller's stop. The control shows that number too.
TEST(ExportRenderedLookAssistGrade, AStopAtTheEvidenceDigestEndsTheAnalysisWithoutAGrade)
{
    const QString evidence = QStringLiteral( "r11-evidence" );
    std::vector<long> stood;   // where the clip's file stands each time the control's stop is asked
    {
        MlvPipelineFixture healthy;
        ASSERT_TRUE( openAnchorClip( healthy, {}, true ) );
        ASSERT_TRUE( mlvWaitForRawUint16PrefetchIdleForTesting( healthy.video(), 10000 ) != 0 );
        FILE *file = healthy.video()->file[0];
        const AnchorSolve solve = solveAt( healthy, 0, [&]() { stood.push_back( std::ftell( file ) ); return false; }, evidence );
        ASSERT_TRUE( solve.applied );
        ASSERT_TRUE( solve.log.contains( QStringLiteral( "\"source_sha256\":\"%1\"" )
                                             .arg( ReceiptApplier::sourceDigest( healthy.video() ) ) ) );
    }
    const long all = static_cast<long>( stood.size() );
    long firstBlock = 0;
    while( firstBlock < all && stood[static_cast<size_t>( firstBlock )] != 0 ) ++firstBlock;
    long asks = 0;   // how often one check asks
    while( firstBlock + asks < all && stood[static_cast<size_t>( firstBlock + asks )] == 0 ) ++asks;
    ASSERT_TRUE( asks > 0 && firstBlock >= asks && firstBlock + asks < all );
    ASSERT_EQ( kDigestBlock, stood[static_cast<size_t>( firstBlock + asks )] );
    for( long passed = 0; passed < 3; ++passed )   // checks of the digest that the stop lets pass
    {
        const long before = firstBlock + ( passed - 1 ) * asks;   // times the stop is asked and lets the analysis go on
        MlvPipelineFixture fixture;
        ASSERT_TRUE( openAnchorClip( fixture, {}, true ) );
        ASSERT_TRUE( mlvWaitForRawUint16PrefetchIdleForTesting( fixture.video(), 10000 ) != 0 );
        ASSERT_EQ( 1, static_cast<int>( fixture.video()->filenum ) );
        FILE *file = fixture.video()->file[0];
        long checks = 0;
        long stoodAt = -1;
        const AnchorSolve solve = solveAt( fixture, 0, [&]() {
            if( ++checks <= before ) return false;
            if( stoodAt < 0 ) stoodAt = std::ftell( file );
            return true;
        }, evidence );
        ASSERT_FALSE( solve.applied );
        ASSERT_TRUE( solve.log.contains( QLatin1String( "LOOK_ASSIST dynamic_curve " ) ) );   // only the evidence was left
        ASSERT_FALSE( solve.log.contains( QLatin1String( "LOOK_ASSIST applied " ) ) );
        ASSERT_FALSE( solve.log.contains( QLatin1String( "LOOK_ASSIST controls " ) ) );
        ASSERT_EQ( stood[static_cast<size_t>( before )], stoodAt );
        ASSERT_EQ( before + 2, checks );   // the digest's check, which ends at its first "stop", and the one after the digest
    }

    // The rendered export in evidence mode, with a real SIGINT: while the digest is between its first and second block, and
    // while the controls line that follows a whole digest is written (adversary A1 on 63e70561).
    for( int late = 0; late < 2; ++late )
    {
        ExportCancel cancel;
        cancel.inDigest = late == 0;
        cancel.inControls = late == 1;
        const QByteArray modeBefore = qgetenv( "MLVAPP_PROFILE_LOOK_ASSIST_RECEIPT" );
        const auto restoreMode = qScopeGuard( [&]() {   // runRenderedExport ends with checks that can throw
            if( modeBefore.isEmpty() ) qunsetenv( "MLVAPP_PROFILE_LOOK_ASSIST_RECEIPT" );
            else qputenv( "MLVAPP_PROFILE_LOOK_ASSIST_RECEIPT", modeBefore );
        } );
        qputenv( "MLVAPP_PROFILE_LOOK_ASSIST_RECEIPT", "1" );
        const ExportRun run = runRenderedExport( cancel, false, 1 );
        ASSERT_TRUE( g_exportCancel.raised );
        ASSERT_EQ( 4, run.exitCode );
        ASSERT_EQ( 1, run.count( "[BATCH] RENDER_CANCELLED " ) );
        ASSERT_EQ( late, run.count( "LOOK_ASSIST controls " ) );
        ASSERT_EQ( 0, run.count( "LOOK_ASSIST applied " ) );
        ASSERT_EQ( 0, run.count( "RENDER_LOOK" ) );
        ASSERT_EQ( 0, run.outputFiles );
    }
}

// Two damaged frames and no usable one. The stop comes directly after the check that follows the last read, and before the
// warning. The first turn is the control: the same search without a stop ends with the warning.
TEST(ExportRenderedLookAssistGrade, AStopAfterTheLastReadOfTheSearchReportsNoEmptyClip)
{
    for( int stop = 0; stop < 2; ++stop )
    {
        MlvPipelineFixture fixture;
        ASSERT_TRUE( openAnchorClip( fixture, { 0, 1 }, true ) );
        mlvObject_t *video = fixture.video();
        const int64_t frames = static_cast<int64_t>( getMlvFrames( video ) );
        for( int64_t frame = 2; frame < frames; ++frame ) ASSERT_EQ( 1, mlvMarkFrameBad( video, static_cast<uint64_t>( frame ) ) );
        const int receiptBlack = fixture.receipt().rawBlack();
        const int receiptWhite = fixture.receipt().rawWhite();
        const int clipBlack = static_cast<int>( getMlvBlackLevel( video ) );
        const int clipWhite = static_cast<int>( getMlvWhiteLevel( video ) );
        bool flag = false;
        const CountDecodes counting;
        const AnchorSolve solve = solveAt( fixture, 0, [&]() {
            const bool answer = flag;
            if( stop && mlvBadFrameCount( video ) == frames ) flag = true;
            return answer;
        } );
        const uint32_t reads = frameReads( video );
        ASSERT_EQ( 2u, reads );
        ASSERT_EQ( stop != 0, flag );
        ASSERT_FALSE( solve.applied );
        ASSERT_EQ( stop == 0, solve.log.contains( QLatin1String( "LOOK_ASSIST skipped: empty analysis stats" ) ) );
        ASSERT_FALSE( solve.log.contains( QLatin1String( "anchor_frame" ) ) );
        ASSERT_EQ( receiptBlack, solve.receiptBlack );
        ASSERT_EQ( receiptWhite, solve.receiptWhite );
        ASSERT_EQ( clipBlack, solve.clipBlack );
        ASSERT_EQ( clipWhite, solve.clipWhite );
    }
}
