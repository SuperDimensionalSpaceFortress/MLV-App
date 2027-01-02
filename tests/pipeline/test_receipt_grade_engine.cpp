/* BATCH-RECEIPT-ENGINE-UNIFY-1: the headless grade half of the receipt engine, against the real engine and
 * the tiny dual-ISO fixture clip.
 *
 *  - HandlerTranscriptionPixelParity: a richly graded receipt applied by ReceiptGradeApplier renders the
 *    SAME pixels as the GUI's setSliders handler sequence written out literally here (the handler formulas
 *    as they read before they moved to ReceiptGradeMapping.h). A drift in either is a red test.
 *  - EveryGradeStageChangesPixels: each grade stage the headless path used to skip (contrast, saturation,
 *    curves, LUT, filters, sharpening, vignette, CA, toning, gradient, ...) changes the rendered frame, so
 *    none of them is silently a no-op in a batch export.
 *  - UnsupportedStagesAreReported: vidstab and a missing LUT file come back as unsupported, never silent.
 *  - MissingExternalDarkFrameIsUnsupported: dark-frame mode 1 with a missing file is refused, not switched off.
 *  - RejectedExternalDarkFrameIsUnsupported: a dark frame the engine refuses is reported too (sol r3 A6).
 *  - OutOfRangeSlidersGradeAsTheSliderEnd: receipt values past a slider's ends grade as in the GUI (r3 A7).
 *
 * The GUI-window parity (the real MainWindow::setSliders against the headless engine) is
 * `MLVApp --receipt-parity`, which needs a desktop session and is refused on the hub VM. */

#include "../common/minitest.h"
#include "../common/curve_text_cases.h"
#include "../common/repo_paths.h"

#include "curve_engine_faults.h"
#include "mlv_pipeline_fixture.h"

#include "../../platform/qt/ReceiptSettings.h"
#include "../../src/batch/ReceiptGradeApplier.h"
#include "../../src/batch/ReceiptGradeMapping.h"
#include "../../src/batch/ReceiptApplier.h"
#include "../../src/batch/CdngSequenceExport.h"
#include "../../src/batch/ReceiptLoader.h"

#include <QColor>
#include <QDir>
#include <QFile>
#include <QTemporaryDir>

#include <algorithm>
#include <climits>
#include <cmath>
#include <cstdlib>
#include <functional>
#include <new>
#include <optional>
#include <string>
#include <vector>

namespace {

constexpr const char *kReceipt = "tests/fixtures/receipts/tiny_dual_iso_preview.marxml";

bool openGraded(MlvPipelineFixture *fixture)
{
    QString error;
    if( !fixture->openTinyDualIso(&error) ) return false;
    if( !fixture->loadReceipt(QString::fromLatin1(kReceipt), &error) ) return false;
    fixture->receipt().setLookAssistEnabled(false);
    return fixture->applyReceipt(&error);
}

void richGrade(ReceiptSettings &r)
{
    r.setExposure(35);
    r.setContrast(30);
    r.setPivot(60);
    r.setTemperature(4700);
    r.setTint(15);
    r.setCamMatrixUsed(1);
    r.setClarity(20);
    r.setVibrance(-15);
    r.setSaturation(25);
    r.setDs(30);
    r.setDr(50);
    r.setLs(20);
    r.setLr(60);
    r.setLightening(10);
    r.setShadows(40);
    r.setHighlights(-35);
    r.setGradationCurve(QStringLiteral("0;0;0.4;0.5;1;1;?0;0;1;0.9;?0;0;1;1;?0;0.05;1;1;?"));
    r.setHueVsHue(QStringLiteral("0;0;0.3;0.2;0.6;-0.1;1;0;"));
    r.setHueVsSaturation(QStringLiteral("0;0;0.5;0.3;1;0;"));
    r.setGradientEnabled(true);
    r.setGradientExposure(-80);
    r.setGradientContrast(20);
    r.setGradientStartX(40);
    r.setGradientStartY(30);
    r.setGradientAngle(450);
    r.setGradientLength(60);
    r.setSharpen(60);
    r.setShMasking(20);
    r.setChromaSeparation(true);
    r.setChromaBlur(2);
    r.setTone(90);
    r.setToningStrength(30);
    r.setFilterEnabled(true);
    r.setFilterIndex(1);
    r.setFilterStrength(70);
    r.setVignetteStrength(-40);
    r.setVignetteRadius(60);
    r.setVignetteShape(30);
    r.setCaRed(8);
    r.setCaBlue(-6);
    r.setCaDesaturate(40);
    r.setCaRadius(2);
    r.setGrainStrength(10);
}

/* The GUI handler sequence setSliders fires, written out with the handler bodies as they were in
 * MainWindow.cpp before BATCH-RECEIPT-ENGINE-UNIFY-1 (independent of ReceiptGradeMapping.h on purpose). */
int onSlider(int value, int minimum, int maximum)
{
    return value < minimum ? minimum : ( value > maximum ? maximum : value );
}

/* sol r3 A7: setSliders puts each value on its slider, and the slider clamps it to the range MainWindow.ui
 * gives it; the handler then reads the slider. Written out with the .ui ranges as literals, independent of
 * receipt_grade::kSliderRanges on purpose (GradeSliderRangesMatchMainWindowUi pins those to the .ui). */
void putOnGuiSliders(ReceiptSettings &r)
{
    r.setExposure( onSlider( r.exposure(), -400, 400 ) );
    r.setContrast( onSlider( r.contrast(), -100, 100 ) );
    r.setPivot( onSlider( r.pivot(), 0, 100 ) );
    /* temperature, tint, vignette radius and CA: setSliders calls their handlers with the receipt value */
    r.setClarity( onSlider( r.clarity(), -100, 100 ) );
    r.setVibrance( onSlider( r.vibrance(), -100, 100 ) );
    r.setSaturation( onSlider( r.saturation(), -100, 100 ) );
    r.setDs( onSlider( r.ds(), 0, 100 ) );
    r.setDr( onSlider( r.dr(), 0, 100 ) );
    r.setLs( onSlider( r.ls(), 0, 100 ) );
    r.setLr( onSlider( r.lr(), 0, 100 ) );
    r.setLightening( onSlider( r.lightening(), 0, 100 ) );
    r.setShadows( onSlider( r.shadows(), -100, 100 ) );
    r.setHighlights( onSlider( r.highlights(), -100, 100 ) );
    r.setGradientExposure( onSlider( r.gradientExposure(), -400, 400 ) );
    r.setGradientContrast( onSlider( r.gradientContrast(), -100, 100 ) );
    r.setGradientAngle( onSlider( r.gradientAngle(), -1799, 1800 ) );
    r.setGradientLength( onSlider( r.gradientLength(), 1, 9999 ) );
    r.setSharpen( onSlider( r.sharpen(), 0, 100 ) );
    r.setShMasking( onSlider( r.shMasking(), 0, 100 ) );
    r.setChromaBlur( onSlider( r.chromaBlur(), 0, 10 ) );
    r.setGamma( onSlider( r.gamma(), 1, 400 ) );
    r.setDenoiserStrength( onSlider( r.denoiserStrength(), 0, 100 ) );
    r.setRbfDenoiserLuma( onSlider( r.rbfDenoiserLuma(), 0, 100 ) );
    r.setRbfDenoiserChroma( onSlider( r.rbfDenoiserChroma(), 0, 100 ) );
    r.setRbfDenoiserRange( onSlider( r.rbfDenoiserRange(), 0, 100 ) );
    r.setGrainStrength( onSlider( r.grainStrength(), 0, 100 ) );
    r.setGrainLumaWeight( onSlider( r.grainLumaWeight(), 0, 100 ) );
    r.setToningStrength( (uint8_t)onSlider( r.toningStrength(), 0, 100 ) );
    r.setLutStrength( (uint8_t)onSlider( r.lutStrength(), 0, 100 ) );
    r.setFilterStrength( onSlider( r.filterStrength(), 0, 100 ) );
    r.setVignetteStrength( onSlider( r.vignetteStrength(), -100, 100 ) );
    r.setVignetteShape( onSlider( r.vignetteShape(), 0, 100 ) );
}

void guiHandlerTranscription(ReceiptSettings &r, mlvObject_t *video, processingObject_t *p)
{
    putOnGuiSliders( r );
    processingSetExposureStops( p, r.exposure() / 100.0 + 1.2 );
    processingSetSimpleContrast( p, r.contrast() / 100.0 );
    processingSetPivot( p, r.pivot() / 100.0 );
    if( r.camMatrixUsed() == 0 ) processingDontUseCamMatrix( p );
    else if( r.camMatrixUsed() == 2 ) processingUseCamMatrixDanne( p );
    else processingUseCamMatrix( p );
    processingSetWhiteBalanceKelvin( p, r.temperature() );
    processingSetWhiteBalanceTint( p, r.tint() / 10.0 );
    processingSetClarity( p, r.clarity() / 100.0 );
    processingSetVibrance( p, pow( ( r.vibrance() + 100 ) / 200.0 * 2.0, log( 3.6 ) / log( 2.0 ) ) );
    processingSetSaturation( p, pow( ( r.saturation() + 100 ) / 200.0 * 2.0, log( 3.6 ) / log( 2.0 ) ) );
    processingSetDCFactor( p, r.ds() * 22.5 / 100.0 );
    processingSetDCRange( p, r.dr() / 100.0 );
    processingSetLCFactor( p, r.ls() * 11.2 / 100.0 );
    processingSetLCRange( p, r.lr() / 100.0 );
    processingSetLightening( p, r.lightening() * 0.6 / 100.0 );
    processingSetShadows( p, r.shadows() * 1.5 / 100.0 );
    processingSetHighlights( p, r.highlights() * 1.5 / 100.0 );
    {
        /* Curves widget: white, red, green, blue, each line set with all its points. */
        const float w_x[] = { 0.f, 0.4f, 1.f }, w_y[] = { 0.f, 0.5f, 1.f };
        const float r_x[] = { 0.f, 1.f }, r_y[] = { 0.f, 0.9f };
        const float g_x[] = { 0.f, 1.f }, g_y[] = { 0.f, 1.f };
        const float b_x[] = { 0.f, 1.f }, b_y[] = { 0.05f, 1.f };
        processingSetGCurve( p, 3, const_cast<float*>( w_x ), const_cast<float*>( w_y ), 0 );
        processingSetGCurve( p, 2, const_cast<float*>( r_x ), const_cast<float*>( r_y ), 1 );
        processingSetGCurve( p, 2, const_cast<float*>( g_x ), const_cast<float*>( g_y ), 2 );
        processingSetGCurve( p, 2, const_cast<float*>( b_x ), const_cast<float*>( b_y ), 3 );
        const float hh_x[] = { 0.f, 0.3f, 0.6f, 1.f }, hh_y[] = { 0.f, 0.2f, -0.1f, 0.f };
        const float hs_x[] = { 0.f, 0.5f, 1.f }, hs_y[] = { 0.f, 0.3f, 0.f };
        processingSetHueVsCurves( p, 4, const_cast<float*>( hh_x ), const_cast<float*>( hh_y ), 0 );
        processingSetHueVsCurves( p, 3, const_cast<float*>( hs_x ), const_cast<float*>( hs_y ), 1 );
    }
    processingSetGradientEnable( p, r.isGradientEnabled() );
    processingSetGradientExposure( p, r.gradientExposure() / 100.0 );
    processingSetSimpleContrastGradient( p, r.gradientContrast() / 100.0 );
    {
        /* spinBoxGradientX/Y: -1000 .. clip size + 1000 */
        r.setGradientStartX( onSlider( r.gradientStartX(), -1000, (int)getMlvWidth( video ) + 1000 ) );
        r.setGradientStartY( onSlider( r.gradientStartY(), -1000, (int)getMlvHeight( video ) + 1000 ) );
        const double a = r.gradientAngle() / 10.0 * M_PI / 180.0;
        const double endX = r.gradientStartX() + r.gradientLength() * sin( a );
        const double endY = r.gradientStartY() - r.gradientLength() * cos( a );
        processingSetGradientMask( p, getMlvWidth( video ), getMlvHeight( video ), (float)endX, (float)endY,
                                   (float)r.gradientStartX(), (float)r.gradientStartY() );
    }
    processingSetSharpening( p, r.sharpen() / 100.0 );
    processingSetSharpenMasking( p, r.shMasking() );
    processingSetChromaBlurRadius( p, r.chromaBlur() );
    if( r.isHighlightReconstruction() ) processingEnableHighlightReconstruction( p );
    else processingDisableHighlightReconstruction( p );
    if( r.isChromaSeparation() ) processingEnableChromaSeparation( p );
    else processingDisableChromaSeparation( p );
    if( r.profile() != 0 ) processingSetImageProfile( p, r.profile() - 1 );
    if( r.tonemap() != -1 ) processingSetTonemappingFunction( p, r.tonemap() );
    if( r.gamut() != -1 ) processingSetGamut( p, r.gamut() );
    if( !r.transferFunction().isEmpty() )
    {
        QByteArray tf = r.transferFunction().toLatin1();
        processingSetTransferFunction( p, tf.data() );
    }
    processingSetGamma( p, r.gamma() / 100.0 );
    {
        /* on_horizontalSliderGamma_valueChanged: lineEditTransferFunction->setText(<engine's function>). QLineEdit emits
         * textChanged only when its text CHANGES, and only then does on_lineEditTransferFunction_textChanged set the
         * function again (which resets gamma to 1). The line edit holds the receipt's text when it has one (setSliders
         * sets it just before the gamma slider), else the engine's function. r6 (adversary r6 05079e0a A1): this
         * transcription used to make the call unconditionally. */
        QByteArray tf = QByteArray( processingGetTransferFunction( p ) );
        const QString lineEdit = r.transferFunction().isEmpty() ? QString::fromUtf8( tf ) : r.transferFunction();
        if( QString::fromUtf8( tf ) != lineEdit ) processingSetTransferFunction( p, tf.data() );
    }
    if( r.allowCreativeAdjustments() ) processingAllowCreativeAdjustments( p );
    else processingDontAllowCreativeAdjustments( p );
    if( !r.exrMode() ) processingEnableExr( p );
    else processingDisableExr( p );
    if( r.agx() ) processingEnableAgX( p );
    else processingDisableAgX( p );
    processingSetDenoiserStrength( p, r.denoiserStrength() );
    processingSetDenoiserWindow( p, r.denoiserWindow() );
    processingSetRbfDenoiserLuma( p, r.rbfDenoiserLuma() );
    processingSetRbfDenoiserChroma( p, r.rbfDenoiserChroma() );
    processingSetRbfDenoiserRange( p, r.rbfDenoiserRange() );
    processingSetGrainStrength( p, r.grainStrength() );
    processingSetGrainLumaWeight( p, r.grainLumaWeight() );
    {
        QColor color;
        color.setHslF( r.tone() / 255.0, 1.0, 0.5 );
        processingSetToning( p, color.red(), color.green(), color.blue(), r.toningStrength() );
    }
    if( r.lutEnabled() ) processingEnableLut( p );
    else processingDisableLut( p );
    unload_lut( p->lut );
    processingSetLutStrength( p, r.lutStrength() );
    if( r.filterEnabled() ) processingEnableFilters( p );
    else processingDisableFilters( p );
    filterObjectSetFilter( p->filter, r.filterIndex() );
    filterObjectSetFilterStrength( p->filter, r.filterStrength() / 100.0 );
    {
        double sx = 1.0, sy = 1.0;
        CdngSequenceExport::effectiveStretchFactors( r.stretchFactorX(), r.stretchFactorY(),
                                                     getMlvAspectRatio( video ), &sx, &sy );
        const bool v033 = std::fabs( sy - 0.3333 ) < 0.0001;
        processingSetVignetteStrength( p, r.vignetteStrength() * 1.27 );
        processingSetVignetteMask( p, getMlvWidth( video ), getMlvHeight( video ),
                                   r.vignetteRadius() / 100.0, r.vignetteShape() / 100.0,
                                   v033 ? sx * 3.0 : sx, v033 ? 1.0 : sy );
    }
    setMlvCaCorrectionRed( video, r.caRed() / 10.0 );
    setMlvCaCorrectionBlue( video, r.caBlue() / 10.0 );
    processingSetCaDesaturate( p, r.caDesaturate() );
    processingSetCaRadius( p, r.caRadius() );
    resetMlvCache( video );
    resetMlvCachedFrame( video );
}

int countDifferentSamples(const std::vector<uint16_t> &a, const std::vector<uint16_t> &b)
{
    if( a.size() != b.size() ) return -1;
    int n = 0;
    for( size_t i = 0; i < a.size(); ++i ) if( a[i] != b[i] ) ++n;
    return n;
}

} // namespace

TEST(ReceiptGradeEngine, ParsesCurveConfigurationLikeTheWidgets)
{
    const QList<QVector<float>> lines =
        ReceiptGradeApplier::parseCurveConfiguration(QStringLiteral("0;0;0.5;0.7;1;1;?0;0;1;1;?"), 4);
    ASSERT_EQ(2, lines.size());
    ASSERT_EQ(6, lines.at(0).size());
    ASSERT_NEAR(0.7f, lines.at(0).at(3), 1e-6f);
    ASSERT_EQ(4, lines.at(1).size());
    ASSERT_EQ(0, ReceiptGradeApplier::parseCurveConfiguration(QString(), 4).size());
}

/* fable key3 B4: a curve string without a trailing ';' used to loop forever (indexOf -1, remove(0,0)). */
TEST(ReceiptGradeEngine, CurveWithoutTrailingSeparatorParsesInsteadOfHanging)
{
    const QList<QVector<float>> lines =
        ReceiptGradeApplier::parseCurveConfiguration(QStringLiteral("0;0;1;1"), 4);
    ASSERT_EQ(1, lines.size());
    ASSERT_EQ(4, lines.at(0).size());
    ASSERT_NEAR(1.0f, lines.at(0).at(3), 1e-6f);

    const QList<QVector<float>> twoLines =
        ReceiptGradeApplier::parseCurveConfiguration(QStringLiteral("0;0;1;0.9?0;0;1;1"), 4);
    ASSERT_EQ(2, twoLines.size());
    ASSERT_NEAR(0.9f, twoLines.at(0).at(3), 1e-6f);
    ASSERT_EQ(4, twoLines.at(1).size());

    ASSERT_EQ(1, ReceiptGradeApplier::parseCurveConfiguration(QStringLiteral(" "), 4).size());
}

TEST(ReceiptGradeEngine, MappingMatchesTheHandlerFormulas)
{
    ASSERT_NEAR(1.2, receipt_grade::exposureStops(0), 1e-12);
    ASSERT_NEAR(1.55, receipt_grade::exposureStops(35), 1e-12);
    ASSERT_NEAR(1.0, receipt_grade::saturation(0), 1e-12);
    ASSERT_NEAR(3.6, receipt_grade::saturation(100), 1e-9);
    ASSERT_NEAR(0.45, receipt_grade::shadows(30), 1e-12);
    ASSERT_NEAR(6.75, receipt_grade::dcFactor(30), 1e-12);
    ASSERT_NEAR(-50.8, receipt_grade::vignetteStrength(-40), 1e-9);
    ASSERT_NEAR(3.0, receipt_grade::vignetteStretchX(1.0, 0.3333), 1e-12);
    ASSERT_NEAR(1.0, receipt_grade::vignetteStretchY(0.3333), 1e-12);
    double ex = 0.0, ey = 0.0;
    receipt_grade::gradientEndPoint(10, 20, 900, 5, &ex, &ey);
    ASSERT_NEAR(15.0, ex, 1e-9);
    ASSERT_NEAR(20.0, ey, 1e-9);
}

TEST(ReceiptGradeEngine, HandlerTranscriptionPixelParity)
{
    MlvPipelineFixture headless;
    MlvPipelineFixture gui;
    ASSERT_TRUE(openGraded(&headless));
    ASSERT_TRUE(openGraded(&gui));

    richGrade(headless.receipt());
    richGrade(gui.receipt());

    const ReceiptGradeResult result =
        ReceiptGradeApplier::applyGrade(&headless.receipt(), headless.video(), headless.processing());
    ASSERT_TRUE(result.unsupported.isEmpty());
    guiHandlerTranscription(gui.receipt(), gui.video(), gui.processing());

    ASSERT_EQ(ReceiptGradeApplier::gradeFingerprint(gui.processing()).toStdString(),
              ReceiptGradeApplier::gradeFingerprint(headless.processing()).toStdString());
    const std::vector<uint16_t> a = headless.renderFrame16(0);
    const std::vector<uint16_t> b = gui.renderFrame16(0);
    ASSERT_EQ(0, countDifferentSamples(a, b));
}

/* sol r3 A7: a receipt the loader accepts with values past the GUI sliders' ends (saturation 200 grades as
 * 3.6 in the GUI, not 7.6) renders the same through the headless engine as through the GUI handlers. */
TEST(ReceiptGradeEngine, OutOfRangeSlidersGradeAsTheSliderEnd)
{
    MlvPipelineFixture headless;
    MlvPipelineFixture gui;
    ASSERT_TRUE(openGraded(&headless));
    ASSERT_TRUE(openGraded(&gui));
    auto overdrive = [](ReceiptSettings &r) {
        richGrade(r);
        r.setAllowCreativeAdjustments(true);
        r.setSaturation(200);
        r.setVibrance(200);
        r.setExposure(900);
        r.setShadows(-300);
        r.setCaRed(99);
        r.setGamma(0);
        r.setVignetteStrength(250);
        /* sol r4b A1, A2: white balance reaches processing unclamped; the gradient start is clamped */
        r.setTemperature(15000);
        r.setTint(150);
        r.setGradientEnabled(true);
        r.setGradientStartX(-2000);
        r.setGradientStartY(0);
        r.setGradientAngle(900);
        r.setGradientLength(3000);
        r.setGradientExposure(100);
    };
    overdrive(headless.receipt());
    overdrive(gui.receipt());

    const ReceiptGradeResult result =
        ReceiptGradeApplier::applyGrade(&headless.receipt(), headless.video(), headless.processing());
    ASSERT_TRUE(result.unsupported.isEmpty());
    guiHandlerTranscription(gui.receipt(), gui.video(), gui.processing());

    ASSERT_NEAR(3.6, processingGetSaturation(headless.processing()), 1e-9);
    ASSERT_EQ(15000, headless.receipt().temperature());
    ASSERT_EQ(-1000, headless.receipt().gradientStartX());
    ASSERT_EQ(ReceiptGradeApplier::gradeFingerprint(gui.processing()).toStdString(),
              ReceiptGradeApplier::gradeFingerprint(headless.processing()).toStdString());
    ASSERT_EQ(0, countDifferentSamples(headless.renderFrame16(0), gui.renderFrame16(0)));
}

/* sol r4b A3: a gradation curve with fewer than four lines is broken: Curves::setConfiguration shows the default
 * curve for it, which is not the user's grade. Headless reports it and leaves the curve alone instead of applying the
 * partial text. An empty text is the default curve in both (CURVE-WIDGETS-KEEP-PREVIOUS-CLIP-CURVE-1). */
TEST(ReceiptGradeEngine, IncompleteGradationCurveIsUnsupported)
{
    MlvPipelineFixture partial;
    MlvPipelineFixture none;
    ASSERT_TRUE(openGraded(&partial));
    ASSERT_TRUE(openGraded(&none));
    partial.receipt().setGradationCurve(QStringLiteral("0;0;1;0.5;?"));
    none.receipt().setGradationCurve(QString());
    const ReceiptGradeResult r1 =
        ReceiptGradeApplier::applyGrade(&partial.receipt(), partial.video(), partial.processing());
    const ReceiptGradeResult r2 =
        ReceiptGradeApplier::applyGrade(&none.receipt(), none.video(), none.processing());
    ASSERT_TRUE(r1.unsupported.contains(QStringLiteral("gradation-curve-incomplete")));
    ASSERT_TRUE(none.receipt().gradationCurve() == ReceiptSettings().gradationCurve());
    ASSERT_TRUE(r2.unsupported.isEmpty());
    ASSERT_EQ(ReceiptGradeApplier::gradeFingerprint(none.processing()).toStdString(),
              ReceiptGradeApplier::gradeFingerprint(partial.processing()).toStdString());

    MlvPipelineFixture full;
    ASSERT_TRUE(openGraded(&full));
    full.receipt().setGradationCurve(QStringLiteral("0;0;1;0.5;?0;0;1;1;?0;0;1;1;?0;0;1;1;"));
    const ReceiptGradeResult r3 =
        ReceiptGradeApplier::applyGrade(&full.receipt(), full.video(), full.processing());
    ASSERT_FALSE(r3.unsupported.contains(QStringLiteral("gradation-curve-incomplete")));
}

TEST(ReceiptGradeEngine, EveryGradeStageChangesPixels)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    /* A 2-point cube LUT that swaps red and blue. */
    const QString lutPath = QDir(dir.path()).filePath(QStringLiteral("swap.cube"));
    {
        QFile lut(lutPath);
        ASSERT_TRUE(lut.open(QIODevice::WriteOnly | QIODevice::Text));
        lut.write("LUT_3D_SIZE 2\n"
                  "0 0 0\n0 0 1\n0 1 0\n0 1 1\n"
                  "1 0 0\n1 0 1\n1 1 0\n1 1 1\n");
    }

    /* The fixture receipt has allowCreativeAdjustments off, which (as in the GUI) makes the engine ignore
     * saturation and vibrance; the sweep turns it on so every stage is measured. */
    MlvPipelineFixture base;
    ASSERT_TRUE(openGraded(&base));
    base.receipt().setAllowCreativeAdjustments(true);
    ReceiptGradeApplier::applyGrade(&base.receipt(), base.video(), base.processing());
    const std::vector<uint16_t> reference = base.renderFrame16(0);

    struct Stage { const char *name; std::function<void(ReceiptSettings &)> change; };
    const std::vector<Stage> stages = {
        { "contrast",   [](ReceiptSettings &r) { r.setContrast(60); } },
        { "saturation", [](ReceiptSettings &r) { r.setSaturation(-80); } },
        { "vibrance",   [](ReceiptSettings &r) { r.setVibrance(70); } },
        { "shadows",    [](ReceiptSettings &r) { r.setShadows(80); } },
        { "highlights", [](ReceiptSettings &r) { r.setHighlights(-80); } },
        { "clarity",    [](ReceiptSettings &r) { r.setClarity(80); } },
        { "curve",      [](ReceiptSettings &r) { r.setGradationCurve(QStringLiteral("0;0;0.5;0.8;1;1;?0;0;1;1;?0;0;1;1;?0;0;1;1;?")); } },
        { "hue-vs-sat", [](ReceiptSettings &r) { r.setHueVsSaturation(QStringLiteral("0;-0.9;0.5;-0.9;1;-0.9;")); } },
        { "lut",        [lutPath](ReceiptSettings &r) { r.setLutEnabled(true); r.setLutName(lutPath); r.setLutStrength(100); } },
        { "filter",     [](ReceiptSettings &r) { r.setFilterEnabled(true); r.setFilterIndex(1); r.setFilterStrength(100); } },
        { "sharpening", [](ReceiptSettings &r) { r.setSharpen(100); } },
        { "vignette",   [](ReceiptSettings &r) { r.setVignetteStrength(-100); r.setVignetteRadius(30); } },
        { "toning",     [](ReceiptSettings &r) { r.setTone(40); r.setToningStrength(80); } },
        { "gradient",   [](ReceiptSettings &r) { r.setGradientEnabled(true); r.setGradientExposure(-200);
                                                 r.setGradientStartX(0); r.setGradientStartY(0);
                                                 r.setGradientAngle(1800); r.setGradientLength(40); } },
        { "exposure",   [](ReceiptSettings &r) { r.setExposure(150); } },
        { "white-balance", [](ReceiptSettings &r) { r.setTemperature(3000); r.setTint(40); } },
    };

    /* Every stage is measured before anything fails, so one dead stage cannot hide another. */
    std::string dead;
    for( const Stage &stage : stages )
    {
        MlvPipelineFixture graded;
        ASSERT_TRUE(openGraded(&graded));
        graded.receipt().setAllowCreativeAdjustments(true);
        stage.change(graded.receipt());
        const ReceiptGradeResult result =
            ReceiptGradeApplier::applyGrade(&graded.receipt(), graded.video(), graded.processing());
        ASSERT_TRUE(result.unsupported.isEmpty());
        const int changed = countDifferentSamples(reference, graded.renderFrame16(0));
        if( changed <= 0 ) dead += std::string(dead.empty() ? "" : ",") + stage.name;
    }
    ASSERT_EQ(std::string(), dead);
}

TEST(ReceiptGradeEngine, CaCorrectionChangesPixelsUnderAnIdealDebayer)
{
    /* The engine runs CA correction only before an ideal debayer (never bilinear, simple or none:
     * frame_caching.c), so the stage is measured under AMaZE, with the reference under AMaZE too. */
    MlvPipelineFixture plain;
    MlvPipelineFixture corrected;
    ASSERT_TRUE(openGraded(&plain));
    ASSERT_TRUE(openGraded(&corrected));
    corrected.receipt().setCaRed(30);
    corrected.receipt().setCaBlue(-30);
    ReceiptGradeApplier::applyGrade(&plain.receipt(), plain.video(), plain.processing());
    ReceiptGradeApplier::applyGrade(&corrected.receipt(), corrected.video(), corrected.processing());
    setMlvAlwaysUseAmaze( plain.video() );
    setMlvAlwaysUseAmaze( corrected.video() );
    resetMlvCachedFrame( plain.video() );
    resetMlvCachedFrame( corrected.video() );
    ASSERT_TRUE(countDifferentSamples(plain.renderFrame16(0), corrected.renderFrame16(0)) > 0);
}

TEST(ReceiptGradeEngine, CreativeAdjustmentsOffIgnoresSaturationLikeTheGui)
{
    /* The other side of the switch: with it off, saturation is a no-op in the headless engine too. */
    MlvPipelineFixture plain;
    MlvPipelineFixture saturated;
    ASSERT_TRUE(openGraded(&plain));
    ASSERT_TRUE(openGraded(&saturated));
    ASSERT_TRUE(!plain.receipt().allowCreativeAdjustments());
    saturated.receipt().setSaturation(-80);
    ReceiptGradeApplier::applyGrade(&plain.receipt(), plain.video(), plain.processing());
    ReceiptGradeApplier::applyGrade(&saturated.receipt(), saturated.video(), saturated.processing());
    ASSERT_EQ(0, countDifferentSamples(plain.renderFrame16(0), saturated.renderFrame16(0)));
}

TEST(ReceiptGradeEngine, UnsupportedStagesAreReported)
{
    MlvPipelineFixture graded;
    ASSERT_TRUE(openGraded(&graded));
    graded.receipt().setVidstabEnabled(true);
    graded.receipt().setLutEnabled(true);
    graded.receipt().setLutName(QStringLiteral("does-not-exist.cube"));
    const ReceiptGradeResult result =
        ReceiptGradeApplier::applyGrade(&graded.receipt(), graded.video(), graded.processing());
    ASSERT_TRUE(result.unsupported.contains(QStringLiteral("vidstab")));
    bool lutReported = false;
    for( const QString &u : result.unsupported ) if( u.startsWith(QStringLiteral("lut-missing:")) ) lutReported = true;
    ASSERT_TRUE(lutReported);
}

/* sol r7b A1, the json's input: stretch X 1.3 is no entry of the GUI's stretch combo, so setSliders shows it as
 * 2.0 and draws the vignette with 2.0. The headless grade would draw it with 1.3: a different picture. It is
 * refused (exit 5), never approximated. */
TEST(ReceiptGradeEngine, AStretchTheGuiCannotShowIsUnsupported)
{
    MlvPipelineFixture graded;
    ASSERT_TRUE(openGraded(&graded));
    graded.receipt().setStretchFactorX(1.3);
    graded.receipt().setStretchFactorY(1.0);
    graded.receipt().setVignetteStrength(-100);
    graded.receipt().setVignetteRadius(50);
    graded.receipt().setVignetteShape(0);
    const ReceiptGradeResult result =
        ReceiptGradeApplier::applyGrade(&graded.receipt(), graded.video(), graded.processing());
    bool refused = false;
    for( const QString &u : result.unsupported ) if( u.startsWith(QStringLiteral("stretch-unmappable:")) ) refused = true;
    ASSERT_TRUE(refused);

    MlvPipelineFixture exact;
    ASSERT_TRUE(openGraded(&exact));
    exact.receipt().setStretchFactorX(STRETCH_H_133);
    exact.receipt().setStretchFactorY(STRETCH_V_167);
    const ReceiptGradeResult ok =
        ReceiptGradeApplier::applyGrade(&exact.receipt(), exact.video(), exact.processing());
    for( const QString &u : ok.unsupported ) ASSERT_TRUE(!u.startsWith(QStringLiteral("stretch-")));
}

namespace {
/* MainWindow::setSliders' stretch branch and getHorizontal/VerticalStretchFactor(false), written out with the
 * combo indices as literals (independent of ReceiptGradeApplier::guiStretchPair on purpose). */
void setSlidersStretchIndices(double rx, double ry, float clipAspect, int *h, int *v)
{
    const double aspect = clipAspect == 0.0f ? 1.0 : clipAspect;
    const RawAspectStretchSelection sel = rawAspectStretchSelectionForRatio(aspect);
    bool neutralApplies = true;
    if( sel.valid && sel.horizontalIndex == 0 && sel.verticalIndex == 0 ) neutralApplies = false;
    if( !sel.valid && ( !std::isfinite(aspect) || aspect <= 0.0 ) ) neutralApplies = false;
    const bool neutral = neutralApplies && std::isfinite(rx) && std::isfinite(ry)
        && std::fabs(rx - 1.0) <= 0.0001 && std::fabs(ry - 1.0) <= 0.0001;
    if( ry == -1 || neutral )
    {
        *h = sel.valid ? sel.horizontalIndex : 0;
        *v = sel.valid ? sel.verticalIndex : 3;
        return;
    }
    if( rx == 1.0 ) *h = 0; else if( rx == 1.25 ) *h = 1; else if( rx == 1.3333 ) *h = 2; else if( rx == 1.5 ) *h = 3;
    else if( rx == 1.6667 ) *h = 4; else if( rx == 1.75 ) *h = 5; else if( rx == 1.8 ) *h = 6; else *h = 7;
    if( ry == 1.0 ) *v = 0; else if( ry == 1.6667 ) *v = 1; else if( ry == 3.0 ) *v = 2; else *v = 3;
}
double guiHorizontalFactor(int h, int v)
{
    const double f[] = { 1.0, 1.25, 1.3333, 1.5, 1.6667, 1.75, 1.8, 2.0 };
    return f[h] * ( v == 3 ? 3.0 : 1.0 );
}
double guiVerticalFactor(int v)
{
    const double f[] = { 1.0, 1.6667, 3.0, 1.0 };
    return f[v];
}
} // namespace

/* sol r7b A1 property: over generated receipt stretch pairs (every combo value, 1.00..2.20 in 0.01 steps, and
 * off-combo, -1 and 0 Y values) and clip aspects (square, the combo ratios, an unmatched one), a pair is applied
 * only when the GUI shows the same pair, and then the vignette is drawn with exactly the GUI's factors; every
 * other pair is refused. guiStretchPair agrees with the literal setSliders transcription on every input. */
TEST(ReceiptGradeEngine, StretchIsAppliedOnlyWhenTheGuiShowsTheSamePair)
{
    std::vector<double> xs = { 1.0, 1.25, 1.3333, 1.5, 1.6667, 1.75, 1.8, 2.0, -1.0, 0.0, 1.00005 };
    for( int k = 0; k <= 120; ++k ) xs.push_back(1.0 + k * 0.01);
    const std::vector<double> ys = { 1.0, 1.6667, 3.0, 0.3333, -1.0, 0.0, 0.5, 2.0, 1.00005, 0.33335 };
    const float aspects[] = { 0.0f, 1.0f, 0.3333f, 3.0f, 1.6667f, 0.6f, 0.75f, 2.4f };
    const double comboX[] = { 1.0, 1.25, 1.3333, 1.5, 1.6667, 1.75, 1.8, 2.0 };
    int accepted = 0, refused = 0;
    for( float aspect : aspects )
        for( double rx : xs )
            for( double ry : ys )
            {
                int h = 0, v = 0;
                setSlidersStretchIndices(rx, ry, aspect, &h, &v);
                double gx = 0.0, gy = 0.0;
                ReceiptGradeApplier::guiStretchPair(rx, ry, aspect, &gx, &gy);
                ASSERT_EQ(comboX[h], gx); /* getHorizontalStretchFactor(true): the entry itself */
                ASSERT_EQ(v == 3 ? 0.3333 : guiVerticalFactor(v), gy); /* getVerticalStretchFactor(true) */

                double ex = 0.0, ey = 0.0;
                CdngSequenceExport::effectiveStretchFactors(rx, ry, aspect, &ex, &ey);
                const bool applies = ReceiptGradeApplier::stretchMapsExactly(ex, ey) && ex == gx && ey == gy;
                if( !applies ) { ++refused; continue; }
                ++accepted;
                ASSERT_EQ(guiHorizontalFactor(h, v), receipt_grade::vignetteStretchX(ex, ey));
                ASSERT_EQ(guiVerticalFactor(v), receipt_grade::vignetteStretchY(ey));
            }
    ASSERT_TRUE(accepted > 0 && refused > 0);
    for( int k = 0; k <= 120; ++k )
    {
        const double x = 1.0 + k * 0.01;
        bool combo = false;
        for( double c : comboX ) if( x == c ) combo = true;
        ASSERT_EQ(combo, ReceiptGradeApplier::stretchMapsExactly(x, 1.0));
    }
}

/* fable key3 B5: an external dark frame (mode 1) naming a missing file must refuse the rendered export
 * (exit 5), not be switched off silently. Mode 0 (off) is not refused. */
TEST(ReceiptGradeEngine, MissingExternalDarkFrameIsUnsupported)
{
    auto darkFrameReported = []( const ReceiptGradeResult &r ) {
        for( const QString &u : r.unsupported ) if( u.startsWith(QStringLiteral("dark-frame-missing:")) ) return true;
        return false; };

    MlvPipelineFixture missing;
    ASSERT_TRUE(openGraded(&missing));
    missing.receipt().setDarkFrameEnabled(1);
    missing.receipt().setDarkFrameFileName(QStringLiteral("does-not-exist-darkframe.raw"));
    ASSERT_TRUE(darkFrameReported(
        ReceiptGradeApplier::applyGrade(&missing.receipt(), missing.video(), missing.processing())));

    MlvPipelineFixture off;
    ASSERT_TRUE(openGraded(&off));
    off.receipt().setDarkFrameEnabled(0);
    off.receipt().setDarkFrameFileName(QStringLiteral("does-not-exist-darkframe.raw"));
    ASSERT_FALSE(darkFrameReported(
        ReceiptGradeApplier::applyGrade(&off.receipt(), off.video(), off.processing())));
}

/* sol r3 A6: an external dark frame that exists but the engine refuses (here: not a readable clip; a
 * resolution mismatch takes the same llrpValidateExtDarkFrame refusal) is reported unsupported, never
 * switched off silently. A real clip the engine refuses (the fixture is lossless) is reported the same way;
 * the repo has no uncompressed fixture clip that could stand as an accepted dark frame. Mode 2 on a clip
 * without an internal dark frame is reported too. */
TEST(ReceiptGradeEngine, RejectedExternalDarkFrameIsUnsupported)
{
    auto reported = []( const ReceiptGradeResult &r, const char *prefix ) {
        for( const QString &u : r.unsupported ) if( u.startsWith( QLatin1String( prefix ) ) ) return true;
        return false; };
    const QString clipSuffix = QStringLiteral("ml") + QLatin1Char('v');
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString bogus = QDir(dir.path()).filePath(QStringLiteral("dark.") + clipSuffix);
    {
        QFile f(bogus);
        ASSERT_TRUE(f.open(QIODevice::WriteOnly));
        f.write("not a clip");
    }

    MlvPipelineFixture rejected;
    ASSERT_TRUE(openGraded(&rejected));
    rejected.receipt().setRawFixesEnabled(true);
    rejected.receipt().setDarkFrameEnabled(1);
    rejected.receipt().setDarkFrameFileName(bogus);
    ReceiptApplier::applyToMlv(&rejected.receipt(), rejected.video(), rejected.processing());
    const ReceiptGradeResult r1 =
        ReceiptGradeApplier::applyGrade(&rejected.receipt(), rejected.video(), rejected.processing());
    ASSERT_TRUE(reported(r1, "dark-frame-rejected:"));
    ASSERT_FALSE(reported(r1, "dark-frame-missing:"));

    MlvPipelineFixture lossless;
    ASSERT_TRUE(openGraded(&lossless));
    lossless.receipt().setRawFixesEnabled(true);
    lossless.receipt().setDarkFrameEnabled(1);
    lossless.receipt().setDarkFrameFileName(repo_file_path(QStringLiteral("tests/fixtures/clips/tiny_dual_iso.") + clipSuffix));
    ReceiptApplier::applyToMlv(&lossless.receipt(), lossless.video(), lossless.processing());
    const ReceiptGradeResult r2 =
        ReceiptGradeApplier::applyGrade(&lossless.receipt(), lossless.video(), lossless.processing());
    ASSERT_TRUE(reported(r2, "dark-frame-rejected:"));
    ASSERT_FALSE(reported(r2, "dark-frame-missing:"));

    MlvPipelineFixture internal;
    ASSERT_TRUE(openGraded(&internal));
    internal.receipt().setDarkFrameEnabled(2);
    ReceiptApplier::applyToMlv(&internal.receipt(), internal.video(), internal.processing());
    const bool hasInternal = llrpGetDarkFrameIntStatus(internal.video()) != 0;
    const ReceiptGradeResult r3 =
        ReceiptGradeApplier::applyGrade(&internal.receipt(), internal.video(), internal.processing());
    ASSERT_EQ(!hasInternal, reported(r3, "dark-frame-internal-missing"));
}

/* CURVE-WIDGETS-KEEP-PREVIOUS-CLIP-CURVE-1: an empty hue text is the default curve, in the widget and here. It was
 * refused (sol r5 A4) while HueVsDiagram::setConfiguration still kept its earlier curve for it. */
TEST(ReceiptGradeEngine, EmptyHueCurveIsTheDefaultCurve)
{
    MlvPipelineFixture f;
    ASSERT_TRUE(openGraded(&f));
    f.receipt().setHueVsHue(QString());
    ASSERT_TRUE(f.receipt().hueVsHue() == ReceiptSettings().hueVsHue());
    const ReceiptGradeResult r = ReceiptGradeApplier::applyGrade(&f.receipt(), f.video(), f.processing());
    ASSERT_TRUE(r.unsupported.isEmpty());
    ASSERT_EQ(0, (int)f.processing()->hue_vs_hue_used);
}

/* INAPP-BATCH-SPLIT-A-ENGINE-1 r1, sol r8b adversary A4 (ReceiptGradeApplier.cpp:224): a receipt value that
 * indexes a native table, or picks a native enum, is checked against that table's real size before the engine
 * sees it. Out of range is a typed refusal in result.unsupported (the rendered export's exit 5
 * RECEIPT_UNSUPPORTED), never a clamp and never an out-of-bounds read: the engine keeps the value it had.
 *
 * The sizes below are literals read off the native sources, independent of the applier on purpose:
 * default_image_profiles (image_profiles.c) 13 rows, colour_gamuts (processing.c) 12 rows, TONEMAP_None..
 * TONEMAP_PanasonicVLog 13 ids, FILTER_FILM_FJ..FILTER_CINE3 9 ids (filter.c leaves its network unset for any
 * other id), comboBoxDenoiseWindow 6 entries for windows 2..7 (index + 2), DebayerAlgorithm None..DCB 9 ids,
 * comboBoxUseCameraMatrix 3 entries. (The RED commit had 7 entries / 2..8 here: a .ui count that took the
 * layout's next <item> as an entry. GuiComboSizesMatchMainWindowUi now pins every count to the .ui.) */
namespace {

bool loadLiteralReceipt(const QByteArray &xml, ReceiptSettings *receipt)
{
    QTemporaryDir dir;
    if( !dir.isValid() ) return false;
    const QString path = QDir(dir.path()).filePath(QStringLiteral("literal.marxml"));
    {
        QFile f(path);
        if( !f.open(QIODevice::WriteOnly) ) return false;
        f.write(xml);
    }
    QString error;
    return ReceiptLoader::loadFromFile(path, receipt, &error);
}

bool hasToken(const ReceiptGradeResult &r, const QString &token)
{
    return r.unsupported.contains(token);
}

bool hasTokenPrefix(const ReceiptGradeResult &r, const QString &prefix)
{
    for( const QString &u : r.unsupported ) if( u.startsWith(prefix) ) return true;
    return false;
}

} // namespace

/* The json's input: a version-4 receipt with gamut 12 (valid 0..11).
 * INAPP-BATCH-SPLIT-A-ENGINE-1 r2: the elements are on lines of their own, as in every saved receipt. The loader
 * (like MainWindow's import) reads the token after an element's end before it looks for the next element, so an
 * element written right after another one with nothing between them is skipped; r1's one-line literal never
 * carried gamut 12 at all. The gamut the engine ends with is the one the rest of the chain gives (the receipt's
 * default profile 2 sets its row's gamut), i.e. the same receipt with the gamut kept (-1): never 12, never a clamp. */
TEST(ReceiptIndexRange, LiteralGamut12IsRefused)
{
    ReceiptSettings literal;
    ASSERT_TRUE(loadLiteralReceipt(
        "<receipt version=\"4\">\n<lookAssistEnabled>0</lookAssistEnabled>\n<gamut>12</gamut>\n</receipt>\n", &literal));
    ASSERT_EQ(12, (int)literal.gamut());

    ReceiptSettings kept = literal;
    kept.setGamut(-1);
    MlvPipelineFixture reference;
    ASSERT_TRUE(openGraded(&reference));
    ASSERT_TRUE(!hasTokenPrefix(ReceiptGradeApplier::applyGrade(&kept, reference.video(), reference.processing()),
                                QStringLiteral("gamut-out-of-range:")));

    MlvPipelineFixture f;
    ASSERT_TRUE(openGraded(&f));
    const ReceiptGradeResult r = ReceiptGradeApplier::applyGrade(&literal, f.video(), f.processing());
    ASSERT_TRUE(hasToken(r, QStringLiteral("gamut-out-of-range:12")));
    ASSERT_EQ(processingGetGamut(reference.processing()), processingGetGamut(f.processing()));
    ASSERT_TRUE(processingGetGamut(f.processing()) != 12);
}

/* The json's sibling input, verbatim: a version-2 receipt with profile 13, which the loader turns into receipt
 * profile 14, i.e. engine profile 13 (valid 0..12). */
TEST(ReceiptIndexRange, LiteralLegacyProfile13IsRefused)
{
    ReceiptSettings literal;
    ASSERT_TRUE(loadLiteralReceipt("<receipt version=\"2\"><profile>13</profile></receipt>", &literal));
    ASSERT_EQ(14, (int)literal.profile());

    MlvPipelineFixture f;
    ASSERT_TRUE(openGraded(&f));
    const ReceiptGradeResult r = ReceiptGradeApplier::applyGrade(&literal, f.video(), f.processing());
    ASSERT_TRUE(hasToken(r, QStringLiteral("profile-out-of-range:14")));
    /* the gamut comes from the receipt (Rec709, set by the version-2 conversion), never from row 13 */
    ASSERT_EQ(0, processingGetGamut(f.processing()));
    /* the transfer function is the receipt's own round trip, never row 13's pointer */
    ASSERT_TRUE(QByteArray(processingGetTransferFunction(f.processing())).size() > 0);
}

/* Property: over generated values (INT_MIN, -129, -128, -2, -1, 0, 1, size-1, size, size+1, 127, 128, 255, 256,
 * INT_MAX and 64 pseudo-random ints) for every receipt index applyGrade hands to the engine, each value is
 * narrowed by the receipt's own setter (as ReceiptLoader does), and then: a keep sentinel is no refusal; a value
 * inside the table is no refusal and reaches the engine as is; any other value is the typed refusal
 * "<field>-out-of-range:<value>" and the engine keeps what it had. */
TEST(ReceiptIndexRange, EveryReceiptTableIndexIsCheckedOverGeneratedValues)
{
    struct Field
    {
        const char *token;
        int firstValid;
        int lastValid;
        bool hasKeep;
        int keep;
        std::function<void(ReceiptSettings &, int)> set;
        std::function<int(ReceiptSettings &)> get;
        std::function<int(processingObject_t *, mlvObject_t *)> engine; /* nullptr: not observable as an int */
    };
    const std::vector<Field> fields = {
        { "profile", 1, 13, true, 0,
          [](ReceiptSettings &r, int v) { r.setProfile(static_cast<uint8_t>(v)); },
          [](ReceiptSettings &r) { return (int)r.profile(); }, nullptr },
        { "gamut", 0, 11, true, -1,
          [](ReceiptSettings &r, int v) { r.setGamut(static_cast<int8_t>(v)); },
          [](ReceiptSettings &r) { return (int)r.gamut(); },
          [](processingObject_t *p, mlvObject_t *) { return processingGetGamut(p); } },
        { "tonemap", 0, 12, true, -1,
          [](ReceiptSettings &r, int v) { r.setTonemap(static_cast<int8_t>(v)); },
          [](ReceiptSettings &r) { return (int)r.tonemap(); },
          [](processingObject_t *p, mlvObject_t *) { return processingGetTonemappingFunction(p); } },
        { "filter", 0, 8, false, 0,
          [](ReceiptSettings &r, int v) { r.setFilterIndex(static_cast<uint8_t>(v)); },
          [](ReceiptSettings &r) { return (int)r.filterIndex(); },
          [](processingObject_t *p, mlvObject_t *) { return p->filter->filter_option; } },
        { "denoiser-window", 2, 7, false, 0,
          [](ReceiptSettings &r, int v) { r.setDenoiserWindow(v); },
          [](ReceiptSettings &r) { return r.denoiserWindow(); },
          [](processingObject_t *p, mlvObject_t *) { return (int)processingGetDenoiserWindow(p); } },
        { "debayer", 0, 8, false, 0,
          [](ReceiptSettings &r, int v) { r.setDebayer(static_cast<uint8_t>(v)); },
          [](ReceiptSettings &r) { return (int)r.debayer(); }, nullptr },
        { "cam-matrix", 0, 2, true, -1,
          [](ReceiptSettings &r, int v) { r.setCamMatrixUsed(static_cast<int8_t>(v)); },
          [](ReceiptSettings &r) { return (int)r.camMatrixUsed(); }, nullptr },
    };

    MlvPipelineFixture f;
    ASSERT_TRUE(openGraded(&f));
    /* r2: the base keeps the engine's profile (0). A profile row sets its own gamut (processingSetImageProfile), so
     * with the fixture's profile every grade would move the gamut and "the engine keeps what it had" could not be
     * observed for gamut; the profile field itself is still swept below. */
    ReceiptSettings base = f.receipt();
    base.setProfile(0);
    /* r4 (hosted shard exact-65 took 167 s of its 240 s bound): every grade setter re-runs the 65536-entry gamma
     * table through the transfer function, and this sweep grades about 550 times. The identity function keeps each
     * grade cheap; no index field reads the transfer function, and every generated value is still graded. */
    base.setTransferFunction(QStringLiteral("x"));

    uint32_t lcg = 0x9e3779b9u;
    std::string wrong;
    int refusedCount = 0, acceptedCount = 0;
    for( const Field &field : fields )
    {
        const int size = field.lastValid + 1;
        std::vector<int> values = { INT_MIN, -129, -128, -2, -1, 0, 1, size - 1, size, size + 1,
                                    127, 128, 255, 256, INT_MAX };
        for( int k = 0; k < 64; ++k )
        {
            lcg = lcg * 1664525u + 1013904223u;
            values.push_back(static_cast<int>(lcg));
        }
        for( int generated : values )
        {
            ReceiptSettings r = base;
            field.set(r, generated);
            const int stored = field.get(r);
            const bool keep = field.hasKeep && stored == field.keep;
            const bool valid = stored >= field.firstValid && stored <= field.lastValid;
            const int engineBefore = field.engine ? field.engine(f.processing(), f.video()) : 0;
            const ReceiptGradeResult result = ReceiptGradeApplier::applyGrade(&r, f.video(), f.processing());
            const QString prefix = QStringLiteral("%1-out-of-range:").arg(QLatin1String(field.token));
            const QString token = prefix + QString::number(stored);
            const std::string at = std::string(field.token) + "=" + std::to_string(generated)
                                 + "(stored " + std::to_string(stored) + ") ";
            if( keep || valid )
            {
                ++acceptedCount;
                if( hasTokenPrefix(result, prefix) ) wrong += at + "refused-in-range ";
                if( valid && field.engine && field.engine(f.processing(), f.video()) != stored )
                    wrong += at + "not-applied ";
            }
            else
            {
                ++refusedCount;
                if( !hasToken(result, token) ) wrong += at + "not-refused ";
                if( field.engine && field.engine(f.processing(), f.video()) != engineBefore )
                    wrong += at + "engine-changed ";
            }
        }
    }
    ASSERT_EQ(std::string(), wrong);
    ASSERT_TRUE(refusedCount > 0 && acceptedCount > 0);
}

/* The property's literals are the native tables' real sizes (sizeof in the translation unit that defines them). */
TEST(ReceiptIndexRange, NativeTableSizesMatchTheTestLiterals)
{
    ASSERT_EQ(13, processingGetImageProfileCount());
    ASSERT_EQ(12, processingGetGamutCount());
}

/* The GUI combos whose index a receipt stores hold exactly the entries the engine knows: the profile combo is
 * "Select Preset..." plus one entry per image profile, the gamut combo one per colour_gamuts row, the filter combo
 * one per FILTER_ id, and the denoise-window / camera-matrix combos the counts ReceiptGradeMapping.h refuses past.
 * Entries are counted up to the combo's own </widget>, never into the layout that follows it. */
TEST(ReceiptIndexRange, GuiComboSizesMatchMainWindowUi)
{
    QFile file(repo_file_path(QStringLiteral("platform/qt/MainWindow.ui")));
    ASSERT_TRUE(file.open(QIODevice::ReadOnly | QIODevice::Text));
    const QString ui = QString::fromUtf8(file.readAll());
    auto entries = [&ui](const char *widget) {
        const int at = ui.indexOf(QStringLiteral("name=\"%1\"").arg(QLatin1String(widget)));
        if( at < 0 ) return -1;
        const int end = ui.indexOf(QStringLiteral("</widget>"), at);
        if( end < 0 ) return -1;
        int n = 0;
        for( int i = ui.indexOf(QStringLiteral("<item>"), at); i >= 0 && i < end;
             i = ui.indexOf(QStringLiteral("<item>"), i + 1) )
            ++n;
        return n;
    };
    ASSERT_EQ(processingGetImageProfileCount() + 1, entries("comboBoxProfile"));
    ASSERT_EQ(processingGetGamutCount(), entries("comboBoxProcessingGamut"));
    ASSERT_EQ(FILTER_CINE3 + 1, entries("comboBoxFilterName"));
    ASSERT_EQ(receipt_grade::kDenoiserWindowComboEntries, entries("comboBoxDenoiseWindow"));
    ASSERT_EQ(receipt_grade::kCamMatrixComboEntries, entries("comboBoxUseCameraMatrix"));
}

/* adversary pass 11c87cea A1 (ReceiptGradeApplier.cpp:324): a LUT path that exists but cannot be read as a file
 * (the json's sibling input: a directory with that name; a file another process holds without read sharing takes
 * the same fopen failure) is the typed refusal lut-unloadable, never a crash in the LUT reader. */
TEST(ReceiptGradeEngine, AnUnreadableLutIsRefusedNotACrash)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString lutDir = QDir(dir.path()).filePath(QStringLiteral("look.cube"));
    ASSERT_TRUE(QDir().mkpath(lutDir));

    MlvPipelineFixture f;
    ASSERT_TRUE(openGraded(&f));
    f.receipt().setLutEnabled(true);
    f.receipt().setLutName(lutDir);
    const ReceiptGradeResult r = ReceiptGradeApplier::applyGrade(&f.receipt(), f.video(), f.processing());
    bool refused = false;
    for( const QString &u : r.unsupported ) if( u.startsWith(QStringLiteral("lut-unloadable:")) ) refused = true;
    ASSERT_TRUE(refused);
}

/* adversary pass 11c87cea A2 (ReceiptGradeApplier.cpp:76): spline1dccc nudges an x that does not grow by 0.000001
 * in float and tk::spline then asserts strictly growing x. At x = 100 the nudge is lost, so the json's input
 * aborted the grade. A gradation line whose x values, after that same nudge, do not strictly grow (or are not
 * finite) is the typed refusal gradation-curve-invalid:<channel>; every other line is applied. Property over
 * generated point pairs; the expectation is computed here, independently of the applier. */
TEST(ReceiptGradeEngine, AGradationCurveTheSplineCannotTakeIsRefused)
{
    MlvPipelineFixture f;
    ASSERT_TRUE(openGraded(&f));
    /* r4: the identity transfer function keeps each of the 65 grades below cheap (every grade setter re-runs the
     * 65536-entry gamma table through it); the refusal checked here reads only the gradation curve. */
    f.receipt().setTransferFunction(QStringLiteral("x"));
    f.receipt().setGradationCurve(QStringLiteral("100;0;100;1;?0;0;1;1;?0;0;1;1;?0;0;1;1;"));
    const ReceiptGradeResult literal = ReceiptGradeApplier::applyGrade(&f.receipt(), f.video(), f.processing());
    ASSERT_TRUE(literal.unsupported.contains(QStringLiteral("gradation-curve-invalid:0")));

    auto splineTakes = []( float a, float b ) {
        if( !std::isfinite(a) || !std::isfinite(b) ) return false;
        float x0 = a, x1 = b;
        if( x0 >= x1 ) x1 = x0 + 0.000001;
        return (double)x0 < (double)x1;
    };
    const float xs[] = { 0.0f, 0.5f, 1.0f, 1.0f + 1e-7f, 2.0f, 100.0f, 1e6f, -1.0f };
    std::string wrong;
    int refusedCount = 0, appliedCount = 0;
    for( float a : xs )
        for( float b : xs )
        {
            const QString curve = QStringLiteral("%1;0;%2;1;?0;0;1;1;?0;0;1;1;?0;0;1;1;")
                                      .arg( (double)a, 0, 'g', 9 ).arg( (double)b, 0, 'g', 9 );
            const float pa = curve.section(QLatin1Char(';'), 0, 0).toFloat();
            const float pb = curve.section(QLatin1Char(';'), 2, 2).toFloat();
            f.receipt().setGradationCurve(curve);
            const ReceiptGradeResult r = ReceiptGradeApplier::applyGrade(&f.receipt(), f.video(), f.processing());
            const bool refused = r.unsupported.contains(QStringLiteral("gradation-curve-invalid:0"));
            const bool expectRefused = !splineTakes(pa, pb);
            if( refused != expectRefused ) wrong += curve.left(24).toStdString() + (refused ? " refused " : " applied ");
            if( refused ) ++refusedCount; else ++appliedCount;
        }
    ASSERT_EQ(std::string(), wrong);
    ASSERT_TRUE(refusedCount > 0 && appliedCount > 0);
}

/* The refusal list itself, on the literal inputs and on a receipt with every index at its first invalid value. */
TEST(ReceiptIndexRange, RefusalsNameEveryOutOfRangeField)
{
    ReceiptSettings ok;
    ASSERT_TRUE(ReceiptGradeApplier::receiptIndexRefusals(&ok).isEmpty());

    ReceiptSettings bad;
    bad.setProfile(static_cast<uint8_t>(processingGetImageProfileCount() + 1));
    bad.setGamut(static_cast<int8_t>(processingGetGamutCount()));
    bad.setTonemap(static_cast<int8_t>(TONEMAP_PanasonicVLog + 1));
    bad.setFilterIndex(static_cast<uint8_t>(FILTER_CINE3 + 1));
    bad.setDenoiserWindow(1);
    bad.setDebayer(static_cast<uint8_t>(ReceiptSettings::DCB + 1));
    bad.setCamMatrixUsed(3);
    const QStringList refusals = ReceiptGradeApplier::receiptIndexRefusals(&bad);
    ASSERT_EQ(7, (int)refusals.size());
    ASSERT_TRUE(refusals.contains(QStringLiteral("profile-out-of-range:14")));
    ASSERT_TRUE(refusals.contains(QStringLiteral("gamut-out-of-range:12")));
    ASSERT_TRUE(refusals.contains(QStringLiteral("tonemap-out-of-range:13")));
    ASSERT_TRUE(refusals.contains(QStringLiteral("filter-out-of-range:9")));
    ASSERT_TRUE(refusals.contains(QStringLiteral("denoiser-window-out-of-range:1")));
    ASSERT_TRUE(refusals.contains(QStringLiteral("debayer-out-of-range:9")));
    ASSERT_TRUE(refusals.contains(QStringLiteral("cam-matrix-out-of-range:3")));
}

/* INAPP-BATCH-SPLIT-A-ENGINE-1 r2, adversary pass a423ff7f A3 (ReceiptGradeApplier.cpp:357; sibling cube_lut.c:191):
 * a LUT file the reader comes back from without a table apply_lut can use (the json's input: an existing zero-byte
 * file; also a header-less file, a size-0 and a size-1 table, which apply_lut skips) is the typed refusal
 * lut-unloadable, never an enabled stage that is silently skipped. A processing object that had a LUT loaded before
 * does not keep it (the reader used to leave the earlier table in place when the new file has no size line). */
TEST(ReceiptGradeEngine, ALutWithoutAUsableTableIsRefused)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    auto writeLut = [&dir](const QString &name, const QByteArray &body) {
        const QString path = QDir(dir.path()).filePath(name);
        QFile lut(path);
        if( !lut.open(QIODevice::WriteOnly) ) return QString();
        lut.write(body);
        return path;
    };
    const QString swap = writeLut(QStringLiteral("swap.cube"),
                                  "LUT_3D_SIZE 2\n0 0 0\n0 0 1\n0 1 0\n0 1 1\n1 0 0\n1 0 1\n1 1 0\n1 1 1\n");
    ASSERT_TRUE(!swap.isEmpty());
    const QByteArray bodies[] = {
        QByteArray(),
        QByteArray("TITLE \"x\"\n"),
        QByteArray("# only a comment\n"),
        QByteArray("LUT_3D_SIZE 0\n"),
        QByteArray("LUT_3D_SIZE 1\n0 0 0\n"),
        QByteArray("LUT_1D_SIZE 1\n0 0 0\n"),
        // Oversized 3D dimension must not wrap uint16_t (65538 % 65536 == 2).
        QByteArray("LUT_3D_SIZE 65538\n0 0 0\n0 0 1\n0 1 0\n0 1 1\n1 0 0\n1 0 1\n1 1 0\n1 1 1\n"),
        // Padded size line exceeding fgets() buffer with trailing data on the same physical line must fail.
        QByteArray("LUT_3D_SIZE 2") + QByteArray(260, ' ') + QByteArray("0 0 0\n0 0 1\n0 1 0\n0 1 1\n1 0 0\n1 0 1\n1 1 0\n1 1 1\n"),
        // Bare CR followed by trailing junk on a size directive must fail (buffered, boundary-split, and embedded NUL).
        QByteArray("LUT_3D_SIZE 2\rjunk\n0 0 0\n0 0 1\n0 1 0\n0 1 1\n1 0 0\n1 0 1\n1 1 0\n1 1 1\n"),
        QByteArray("LUT_3D_SIZE 2\rjunk") + QByteArray(260, ' ') + QByteArray("\n0 0 0\n0 0 1\n0 1 0\n0 1 1\n1 0 0\n1 0 1\n1 1 0\n1 1 1\n"),
        QByteArray("LUT_3D_SIZE 2") + QByteArray(235, ' ') + QByteArray("\rjunk\n0 0 0\n0 0 1\n0 1 0\n0 1 1\n1 0 0\n1 0 1\n1 1 0\n1 1 1\n"),
        QByteArray("LUT_3D_SIZE 2\r", 14) + QByteArray(1, '\0') + QByteArray("junk\n\n0 0 0\n0 0 1\n0 1 0\n0 1 1\n1 0 0\n1 0 1\n1 1 0\n1 1 1\n"),
        // Overflow trailing junk on a table row and Ctrl-Z (0x1A) before an extra row must fail.
        QByteArray("LUT_3D_SIZE 2\n0 0 0") + QByteArray(244, ' ') + QByteArray("junk\n0 0 1\n0 1 0\n0 1 1\n1 0 0\n1 0 1\n1 1 0\n1 1 1\n"),
        QByteArray("LUT_3D_SIZE 2\n0 0 0\n0 0 1\n0 1 0\n0 1 1\n1 0 0\n1 0 1\n1 1 0\n1 1 1\n# \x1a\n1 1 1\n"),
        // Equal, inverted, or non-finite DOMAIN_MIN / DOMAIN_MAX endpoints and non-finite table rows must fail safely.
        QByteArray("LUT_3D_SIZE 2\nDOMAIN_MIN 0.5 0.0 0.0\nDOMAIN_MAX 0.5 1.0 1.0\n0 0 0\n0 0 1\n0 1 0\n0 1 1\n1 0 0\n1 0 1\n1 1 0\n1 1 1\n"),
        QByteArray("LUT_3D_SIZE 2\nDOMAIN_MIN 0.8 0.0 0.0\nDOMAIN_MAX 0.2 1.0 1.0\n0 0 0\n0 0 1\n0 1 0\n0 1 1\n1 0 0\n1 0 1\n1 1 0\n1 1 1\n"),
        QByteArray("LUT_3D_SIZE 2\nDOMAIN_MIN nan 0.0 0.0\nDOMAIN_MAX 1.0 1.0 1.0\n0 0 0\n0 0 1\n0 1 0\n0 1 1\n1 0 0\n1 0 1\n1 1 0\n1 1 1\n"),
        QByteArray("LUT_3D_SIZE 2\nnan 0 0\n0 0 1\n0 1 0\n0 1 1\n1 0 0\n1 0 1\n1 1 0\n1 1 1\n"),
        QByteArray("LUT_3D_SIZE 2\n1e100 0 0\n0 0 1\n0 1 0\n0 1 1\n1 0 0\n1 0 1\n1 1 0\n1 1 1\n")
    };
    std::string wrong;
    int index = 0;
    for( const QByteArray &body : bodies )
    {
        const QString path = writeLut(QStringLiteral("t%1.cube").arg(index++), body);
        ASSERT_TRUE(!path.isEmpty());
        MlvPipelineFixture f;
        ASSERT_TRUE(openGraded(&f));
        /* first a real LUT, so the processing object holds a table */
        f.receipt().setLutEnabled(true);
        f.receipt().setLutStrength(100);
        f.receipt().setLutName(swap);
        const ReceiptGradeResult loaded = ReceiptGradeApplier::applyGrade(&f.receipt(), f.video(), f.processing());
        ASSERT_TRUE(!hasTokenPrefix(loaded, QStringLiteral("lut-")));
        ASSERT_EQ(2, (int)f.processing()->lut->dimension);

        f.receipt().setLutName(path);
        const ReceiptGradeResult r = ReceiptGradeApplier::applyGrade(&f.receipt(), f.video(), f.processing());
        const std::string at = "body " + std::to_string(index - 1) + ": ";
        if( !hasToken(r, QStringLiteral("lut-unloadable:") + path) ) wrong += at + "not refused ";
        if( f.processing()->lut->dimension >= 2 ) wrong += at + "earlier table kept ";
        /* r3 (sol H1, cube_lut.c:147-149, 215-223, 242-247): "LUT_3D_SIZE 0" allocates malloc(0); the refusal frees it
         * too, so no table block outlives an unusable load (unload_lut used to return early at dimension 0) */
        if( f.processing()->lut->cube ) wrong += at + "table block kept ";
    }
    ASSERT_EQ(std::string(), wrong);

    /* the same files with the LUT stage off are no refusal (nothing would be applied) */
    MlvPipelineFixture off;
    ASSERT_TRUE(openGraded(&off));
    off.receipt().setLutEnabled(false);
    off.receipt().setLutName(QDir(dir.path()).filePath(QStringLiteral("t0.cube")));
    ASSERT_TRUE(!hasTokenPrefix(ReceiptGradeApplier::applyGrade(&off.receipt(), off.video(), off.processing()),
                                QStringLiteral("lut-")));
}

/* INAPP-BATCH-SPLIT-A-ENGINE-1 r2, adversary pass f832fae2 A1 (ReceiptGradeApplier.cpp:387; siblings MainWindow.cpp:38427,
 * this file's HandlerTranscription): the json's input is the fixture receipt with only lutEnabled turned on, its
 * lutName empty. An enabled LUT stage with no file names a table nobody can load (the GUI unloads and draws without
 * one), so it is the typed refusal lut-missing, never an enabled stage apply_lut skips; a name of spaces is the
 * same. With the stage off, an empty name is no refusal. */
TEST(ReceiptGradeEngine, AnEnabledLutWithoutAFileNameIsRefused)
{
    for( const QString &name : { QString(), QStringLiteral("   ") } )
    {
        MlvPipelineFixture f;
        ASSERT_TRUE(openGraded(&f));
        ASSERT_TRUE(!f.receipt().lutEnabled());
        f.receipt().setLutEnabled(true);
        f.receipt().setLutName(name);
        const ReceiptGradeResult r = ReceiptGradeApplier::applyGrade(&f.receipt(), f.video(), f.processing());
        ASSERT_TRUE(hasTokenPrefix(r, QStringLiteral("lut-missing:")));
        ASSERT_TRUE(f.processing()->lut->dimension < 2);
    }
    MlvPipelineFixture off;
    ASSERT_TRUE(openGraded(&off));
    off.receipt().setLutName(QString());
    ASSERT_TRUE(!hasTokenPrefix(ReceiptGradeApplier::applyGrade(&off.receipt(), off.video(), off.processing()),
                                QStringLiteral("lut-")));
}

/* INAPP-BATCH-SPLIT-A-ENGINE-1 r2, adversary pass a41b56cb advisory A2 (cube_lut.c:118, pre-existing; siblings :128
 * :205, ReceiptGradeApplier.cpp:374 :377): a size line AFTER table data used to allocate a new, uninitialized table
 * and keep counting, so the json's input loaded with garbage and no refusal (and leaked the first table). It is the
 * typed refusal lut-unloadable. A size line repeated BEFORE any data still loads (the last one counts), as before. */
TEST(ReceiptGradeEngine, ALutSizeLineAfterTableDataIsRefused)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    auto writeLut = [&dir](const QString &name, const QByteArray &body) {
        const QString path = QDir(dir.path()).filePath(name);
        QFile lut(path);
        if( !lut.open(QIODevice::WriteOnly) ) return QString();
        lut.write(body);
        return path;
    };
    const QString late = writeLut(QStringLiteral("late.cube"), "LUT_1D_SIZE 2\n0 0 0\n1 1 1\nLUT_1D_SIZE 2\n");
    const QString late3d = writeLut(QStringLiteral("late3d.cube"),
                                    "LUT_3D_SIZE 2\n0 0 0\n0 0 1\n0 1 0\n0 1 1\nLUT_3D_SIZE 2\n1 0 0\n1 0 1\n1 1 0\n1 1 1\n");
    const QString early = writeLut(QStringLiteral("early.cube"),
                                   "LUT_3D_SIZE 2\nLUT_3D_SIZE 2\n0 0 0\n0 0 1\n0 1 0\n0 1 1\n1 0 0\n1 0 1\n1 1 0\n1 1 1\n");
    ASSERT_TRUE(!late.isEmpty() && !late3d.isEmpty() && !early.isEmpty());
    for( const QString &path : { late, late3d } )
    {
        MlvPipelineFixture f;
        ASSERT_TRUE(openGraded(&f));
        f.receipt().setLutEnabled(true);
        f.receipt().setLutStrength(100);
        f.receipt().setLutName(path);
        const ReceiptGradeResult r = ReceiptGradeApplier::applyGrade(&f.receipt(), f.video(), f.processing());
        ASSERT_TRUE(hasToken(r, QStringLiteral("lut-unloadable:") + path));
        ASSERT_TRUE(f.processing()->lut->dimension < 2);
    }
    MlvPipelineFixture f;
    ASSERT_TRUE(openGraded(&f));
    f.receipt().setLutEnabled(true);
    f.receipt().setLutStrength(100);
    f.receipt().setLutName(early);
    const ReceiptGradeResult r = ReceiptGradeApplier::applyGrade(&f.receipt(), f.video(), f.processing());
    ASSERT_TRUE(!hasTokenPrefix(r, QStringLiteral("lut-")));
    ASSERT_EQ(2, (int)f.processing()->lut->dimension);

    // A 199-byte CRLF TITLE after a valid table must stay bounded inside lut->title[200],
    // strip '\r', and never overrun into lut->dimension.
    const QByteArray title199(199, 'T');
    const QString crlfTitle = writeLut(
        QStringLiteral("crlf_title.cube"),
        QByteArray("LUT_3D_SIZE 2\r\n0 0 0\r\n0 0 1\r\n0 1 0\r\n0 1 1\r\n1 0 0\r\n1 0 1\r\n1 1 0\r\n1 1 1\r\nTITLE ")
            + title199 + QByteArray("\r\n"));
    ASSERT_TRUE(!crlfTitle.isEmpty());
    {
        MlvPipelineFixture ft;
        ASSERT_TRUE(openGraded(&ft));
        ft.receipt().setLutEnabled(true);
        ft.receipt().setLutStrength(100);
        ft.receipt().setLutName(crlfTitle);
        const ReceiptGradeResult rt = ReceiptGradeApplier::applyGrade(&ft.receipt(), ft.video(), ft.processing());
        ASSERT_TRUE(!hasTokenPrefix(rt, QStringLiteral("lut-")));
        ASSERT_EQ(2, (int)ft.processing()->lut->dimension);
        ASSERT_EQ(199, (int)std::strlen(ft.processing()->lut->title));
        ASSERT_TRUE(std::strchr(ft.processing()->lut->title, '\r') == nullptr);
    }

    // Valid shifted-domain LUT (DOMAIN_MIN 2 0 0, DOMAIN_MAX 3 1 1): R varies fastest in .cube layout,
    // so even rows (r=0) output R=0.25 and odd rows (r=1) output R=0.75. Zero red input clamps to 0.0
    // before uint16_t conversion (no negative-to-unsigned UB) and renders cleanly through apply_lut.
    const QString shiftedDomain = writeLut(
        QStringLiteral("shifted_domain.cube"),
        "LUT_3D_SIZE 2\nDOMAIN_MIN 2.0 0.0 0.0\nDOMAIN_MAX 3.0 1.0 1.0\n"
        "0.25 0.0 0.0\n0.75 0.0 0.0\n0.25 1.0 0.0\n0.75 1.0 0.0\n"
        "0.25 0.0 1.0\n0.75 0.0 1.0\n0.25 1.0 1.0\n0.75 1.0 1.0\n");
    ASSERT_TRUE(!shiftedDomain.isEmpty());
    {
        MlvPipelineFixture fs;
        ASSERT_TRUE(openGraded(&fs));
        fs.receipt().setLutEnabled(true);
        fs.receipt().setLutStrength(100);
        fs.receipt().setLutName(shiftedDomain);
        const ReceiptGradeResult rs = ReceiptGradeApplier::applyGrade(&fs.receipt(), fs.video(), fs.processing());
        ASSERT_TRUE(!hasTokenPrefix(rs, QStringLiteral("lut-")));
        ASSERT_EQ(2, (int)fs.processing()->lut->dimension);
        uint16_t px[3] = { 0, 32768, 65535 };
        apply_lut(fs.processing()->lut, 1, 1, px);
        // Red input 0.0 is below DOMAIN_MIN 2.0 -> clamped to grid 0 -> output red == 0.25 * 65535 (~16383).
        ASSERT_TRUE(px[0] >= 16380 && px[0] <= 16388);
    }

    // Wide-domain 1D LUT (DOMAIN_MIN -2e38 0 0, DOMAIN_MAX 2e38 1 1, dim=8): span 4e38 > FLT_MAX overflows
    // float32 unless normalized in double; input 0 lands at midpoint coordinate 3.5 -> average of entries 3 and 4.
    const QString wideDomain = writeLut(
        QStringLiteral("wide_domain.cube"),
        "LUT_1D_SIZE 8\nDOMAIN_MIN -2e38 0.0 0.0\nDOMAIN_MAX 2e38 1.0 1.0\n"
        "0.0 0.0 0.0\n0.1 0.1 0.1\n0.2 0.2 0.2\n0.4 0.4 0.4\n"
        "0.6 0.6 0.6\n0.7 0.7 0.7\n0.8 0.8 0.8\n1.0 1.0 1.0\n");
    ASSERT_TRUE(!wideDomain.isEmpty());
    {
        MlvPipelineFixture fw;
        ASSERT_TRUE(openGraded(&fw));
        fw.receipt().setLutEnabled(true);
        fw.receipt().setLutStrength(100);
        fw.receipt().setLutName(wideDomain);
        const ReceiptGradeResult rw = ReceiptGradeApplier::applyGrade(&fw.receipt(), fw.video(), fw.processing());
        ASSERT_TRUE(!hasTokenPrefix(rw, QStringLiteral("lut-")));
        ASSERT_EQ(8, (int)fw.processing()->lut->dimension);
        uint16_t px[3] = { 0, 0, 0 };
        apply_lut(fw.processing()->lut, 1, 1, px);
        // Coord 3.5 interpolates halfway between 0.4 and 0.6 -> 0.5 * 65535 (~32767).
        ASSERT_TRUE(px[0] >= 32760 && px[0] <= 32775);
    }

    // Thread-safe genann_read parser accuracy on leading fractional zeros, negatives, exponents, zero, and subnormals.
    {
        char netBuf[] = "4 0 0 1 0.01 -0.0025 1.25e-3 0.0 1.2345678901234567e-310";
        genann *ann = genann_read(netBuf);
        ASSERT_TRUE(ann != nullptr);
        ASSERT_EQ(5, ann->total_weights);
        ASSERT_NEAR(0.01, ann->weight[0], 1e-12);
        ASSERT_NEAR(-0.0025, ann->weight[1], 1e-12);
        ASSERT_NEAR(0.00125, ann->weight[2], 1e-12);
        ASSERT_NEAR(0.0, ann->weight[3], 1e-12);
        ASSERT_TRUE(ann->weight[4] > 1.234e-310 && ann->weight[4] < 1.235e-310);
        genann_free(ann);

        // Overflowing weight (1e309), malformed token boundaries, incomplete exponent, LP64 int overflow,
        // trailing junk, and extreme/NaN sigmoid inputs must never produce UB or non-finite output.
        char overflowBuf[] = "1 0 0 1 1e309 0.0";
        char badDoubleBuf[] = "1 0 0 1 0.1.2";
        char badExpBuf[] = "1 0 0 1 0.0 1e";
        char badIntBuf[] = "4294967297 0 0 1 0.0";
        char trailingJunkBuf[] = "1 0 0 1 0.0 0.0 extra";
        ASSERT_TRUE(genann_read(overflowBuf) == nullptr);
        ASSERT_TRUE(genann_read(badDoubleBuf) == nullptr);
        ASSERT_TRUE(genann_read(badExpBuf) == nullptr);
        ASSERT_TRUE(genann_read(badIntBuf) == nullptr);
        ASSERT_TRUE(genann_read(trailingJunkBuf) == nullptr);
        // Very long leading fractional zero run compensated by large exponent must parse cleanly as 1.0.
        std::string longExpStr = "1 0 0 1 0." + std::string(10000, '0') + "1e10001 0.0";
        genann *longExpAnn = genann_read(&longExpStr[0]);
        ASSERT_TRUE(longExpAnn != nullptr);
        ASSERT_NEAR(1.0, longExpAnn->weight[0], 1e-12);
        ASSERT_NEAR(0.0, longExpAnn->weight[1], 1e-12);
        genann_free(longExpAnn);
        ASSERT_NEAR(0.5, genann_act_sigmoid_cached(std::numeric_limits<double>::quiet_NaN()), 1e-12);
        ASSERT_TRUE(genann_act_sigmoid_cached(1e20) > 0.99999);
        ASSERT_TRUE(genann_act_sigmoid_cached(-1e20) < 0.00001);
    }
}

/* INAPP-BATCH-SPLIT-A-ENGINE-1 r2, adversary pass a423ff7f A4 (ReceiptGradeApplier.cpp:96, minor; siblings :109 :253
 * :260): a curve channel with no points resets through the native setter, as the widgets do (Curves and HueVsDiagram
 * clear the line and paint it, and the engine resets a line of fewer than two points), so a processing object that
 * is graded again never keeps an earlier curve. The json's input: a white curve 0;0;1;0.5; then "????"; the hue
 * sibling: a hue-vs-saturation curve, then "?". */
TEST(ReceiptGradeEngine, AnEmptyCurveChannelResetsTheEarlierCurve)
{
    MlvPipelineFixture f;
    ASSERT_TRUE(openGraded(&f));
    f.receipt().setGradationCurve(QStringLiteral("0;0;1;0.5;?0;0;1;0.5;?0;0;1;0.5;?0;0;1;0.5;?"));
    f.receipt().setHueVsSaturation(QStringLiteral("0;0;0.5;0.3;1;0;"));
    ReceiptGradeResult r = ReceiptGradeApplier::applyGrade(&f.receipt(), f.video(), f.processing());
    ASSERT_TRUE(!hasTokenPrefix(r, QStringLiteral("gradation-curve")));
    ASSERT_TRUE(f.processing()->gcurve_y[60000] < 40000);
    ASSERT_TRUE(f.processing()->gcurve_b[60000] < 40000);
    ASSERT_TRUE(f.processing()->hue_vs_saturation_used != 0);

    f.receipt().setGradationCurve(QStringLiteral("????"));
    f.receipt().setHueVsSaturation(QStringLiteral("?"));
    r = ReceiptGradeApplier::applyGrade(&f.receipt(), f.video(), f.processing());
    ASSERT_TRUE(!hasTokenPrefix(r, QStringLiteral("gradation-curve")));
    ASSERT_TRUE(!hasToken(r, QStringLiteral("hue-curve-empty:1")));
    ASSERT_EQ(60000, (int)f.processing()->gcurve_y[60000]);
    ASSERT_EQ(60000, (int)f.processing()->gcurve_r[60000]);
    ASSERT_EQ(60000, (int)f.processing()->gcurve_g[60000]);
    ASSERT_EQ(60000, (int)f.processing()->gcurve_b[60000]);
    ASSERT_EQ(0, (int)f.processing()->hue_vs_saturation_used);

    /* one point is fewer than two too: the engine resets that channel */
    f.receipt().setGradationCurve(QStringLiteral("0;0;1;0.5;?0;0;1;0.5;?0;0;1;0.5;?0;0;1;0.5;?"));
    ReceiptGradeApplier::applyGrade(&f.receipt(), f.video(), f.processing());
    f.receipt().setGradationCurve(QStringLiteral("0.5;0.5;?0.5;0.5;?0.5;0.5;?0.5;0.5;?"));
    ReceiptGradeApplier::applyGrade(&f.receipt(), f.video(), f.processing());
    ASSERT_EQ(60000, (int)f.processing()->gcurve_y[60000]);
}

namespace {
/* The engine's curve tables, one entry per channel: gradation Y R G B, then the four hue curves and their used flags. */
struct CurveTables
{
    std::vector<uint16_t> gradation[4];
    std::vector<float> hue[4];
    int hueUsed[4];
};

CurveTables curveTables(const processingObject_t *p)
{
    CurveTables t;
    const uint16_t *gradation[4] = { p->gcurve_y, p->gcurve_r, p->gcurve_g, p->gcurve_b };
    const float *hue[4] = { p->hue_vs_hue, p->hue_vs_saturation, p->hue_vs_luma, p->luma_vs_saturation };
    const int used[4] = { p->hue_vs_hue_used, p->hue_vs_saturation_used, p->hue_vs_luma_used,
                          p->luma_vs_saturation_used };
    for( int channel = 0; channel < 4; channel++ )
    {
        t.gradation[channel].assign(gradation[channel], gradation[channel] + 65536);
        t.hue[channel].assign(hue[channel], hue[channel] + 36000);
        t.hueUsed[channel] = used[channel];
    }
    return t;
}

bool sameGradation(const CurveTables &a, const CurveTables &b)
{
    for( int channel = 0; channel < 4; channel++ ) if( a.gradation[channel] != b.gradation[channel] ) return false;
    return true;
}

bool sameHue(const CurveTables &a, const CurveTables &b, int channel)
{
    return a.hue[channel] == b.hue[channel] && a.hueUsed[channel] == b.hueUsed[channel];
}

void setHueCurve(ReceiptSettings &r, int channel, const QString &text)
{
    if( channel == 0 ) r.setHueVsHue(text);
    else if( channel == 1 ) r.setHueVsSaturation(text);
    else if( channel == 2 ) r.setHueVsLuminance(text);
    else r.setLumaVsSaturation(text);
}

ReceiptGradeResult gradeCurves(MlvPipelineFixture &f, const QString &gradation, const QString (&hue)[4])
{
    f.receipt().setGradationCurve(gradation);
    for( int channel = 0; channel < 4; channel++ ) setHueCurve(f.receipt(), channel, hue[channel]);
    return ReceiptGradeApplier::applyGrade(&f.receipt(), f.video(), f.processing());
}
} // namespace

/* CURVE-WIDGETS-KEEP-PREVIOUS-CLIP-CURVE-1: the batch reads each text of the shared table as the widgets of the player
 * do. One processing object is graded with the curves of another clip and then with the text; a new one is graded with
 * the text the widget holds. A text that is applied gives equal tables; a refused gradation leaves the tables alone.
 * The broken hue texts have their own row below. */
TEST(ReceiptGradeEngine, TheBatchReadsEveryCurveTextAsTheWidgetsDo)
{
    using namespace curve_text_cases;
    const QString otherGradation = QString::fromLatin1(kOtherClipGradation);
    const QString flat = QString::fromLatin1(kDefaultHue);
    const QString otherHue = QString::fromLatin1(kOtherClipHue);
    const QString otherHues[4] = { otherHue, otherHue, otherHue, otherHue };
    const QString flats[4] = { flat, flat, flat, flat };

    MlvPipelineFixture f, fresh;
    ASSERT_TRUE(openGraded(&f));
    ASSERT_TRUE(openGraded(&fresh));
    f.receipt().setTransferFunction(QStringLiteral("x"));   // keeps each grade cheap
    fresh.receipt().setTransferFunction(QStringLiteral("x"));
    std::string wrong;
    QString error;

    for( const Case &c : gradation() )
    {
        gradeCurves(f, otherGradation, flats);
        const CurveTables before = curveTables(f.processing());
        const ReceiptGradeResult r = gradeCurves(f, text(c), flats);
        const CurveTables after = curveTables(f.processing());
        const bool refused = hasTokenPrefix(r, QStringLiteral("gradation-curve"));
        if( refused != c.refused ) wrong += std::string("gradation ") + c.name + (refused ? " refused; " : " applied; ");
        CurveTables expectedTables = before;
        if( !c.refused )
        {
            ASSERT_TRUE(fresh.resetProcessing(&error));
            ASSERT_TRUE(!hasTokenPrefix(gradeCurves(fresh, expected(c, kDefaultGradation), flats),
                                        QStringLiteral("gradation-curve")));
            expectedTables = curveTables(fresh.processing());
            ASSERT_FALSE(sameGradation(before, expectedTables));
        }
        if( !sameGradation(after, expectedTables) ) wrong += std::string("gradation ") + c.name + " tables; ";
    }

    const QString identity = QString::fromLatin1(kDefaultGradation);
    for( const Case &c : hue() )
    {
        if( c.refused ) continue;
        gradeCurves(f, identity, otherHues);
        const CurveTables before = curveTables(f.processing());
        const QString texts[4] = { text(c), text(c), text(c), text(c) };
        const ReceiptGradeResult r = gradeCurves(f, identity, texts);
        const CurveTables after = curveTables(f.processing());
        if( hasTokenPrefix(r, QStringLiteral("hue-curve")) ) wrong += std::string("hue ") + c.name + " refused; ";
        const QString held = expected(c, kDefaultHue);
        const QString helds[4] = { held, held, held, held };
        ASSERT_TRUE(fresh.resetProcessing(&error));
        ASSERT_TRUE(!hasTokenPrefix(gradeCurves(fresh, identity, helds), QStringLiteral("hue-curve")));
        const CurveTables expectedTables = curveTables(fresh.processing());
        for( int channel = 0; channel < 4; channel++ )
        {
            ASSERT_FALSE(sameHue(before, expectedTables, channel));
            if( !sameHue(after, expectedTables, channel) ) wrong += std::string("hue ") + c.name + " tables; ";
        }
    }
    ASSERT_EQ(std::string(), wrong);
}

/* CURVE-WIDGETS-KEEP-PREVIOUS-CLIP-CURVE-1: a broken hue text is the typed refusal hue-curve-invalid:<channel> and
 * sends nothing to the engine. Each broken text in one channel at a time: only that channel is refused and only that
 * channel keeps its curve; the others take the flat curve of the same receipt. */
TEST(ReceiptGradeEngine, ABrokenHueCurveIsRefusedAndSendsNothing)
{
    using namespace curve_text_cases;
    const QString identity = QString::fromLatin1(kDefaultGradation);
    const QString flat = QString::fromLatin1(kDefaultHue);
    const QString other = QString::fromLatin1(kOtherClipHue);
    const QString others[4] = { other, other, other, other };

    MlvPipelineFixture f;
    ASSERT_TRUE(openGraded(&f));
    f.receipt().setTransferFunction(QStringLiteral("x"));
    std::string wrong;
    int broken = 0;
    for( const Case &c : hue() )
    {
        if( !c.refused ) continue;
        ++broken;
        for( int channel = 0; channel < 4; channel++ )
        {
            const std::string where = std::string(c.name) + ":" + std::to_string(channel);
            ASSERT_TRUE(!hasTokenPrefix(gradeCurves(f, identity, others), QStringLiteral("hue-curve")));
            const CurveTables before = curveTables(f.processing());
            QString texts[4] = { flat, flat, flat, flat };
            texts[channel] = text(c);
            const ReceiptGradeResult r = gradeCurves(f, identity, texts);
            const CurveTables after = curveTables(f.processing());
            for( int i = 0; i < 4; i++ )
            {
                if( hasToken(r, QStringLiteral("hue-curve-invalid:%1").arg(i)) != ( i == channel ) )
                    wrong += where + " token " + std::to_string(i) + "; ";
                if( sameHue(before, after, i) != ( i == channel ) ) wrong += where + " table " + std::to_string(i) + "; ";
            }
        }
    }
    ASSERT_EQ(3, broken);
    ASSERT_EQ(std::string(), wrong);
}

#ifdef _WIN32   // the seam of curve_engine_faults.cpp
/* Adversary r1 A2, sol r2: processingSetHueVsCurves leaves the curve as it is when an allocation fails, and allocates
 * nothing for fewer than two points. The flat default must take that second path, so an earlier curve goes even then.
 * This reads the calls the batch makes into the engine: one per channel, without points for the default curve and with
 * all of its points for any other. */
TEST(ReceiptGradeEngine, TheFlatHueCurveIsSentWithoutPoints)
{
    using namespace curve_text_cases;
    MlvPipelineFixture f;
    ASSERT_TRUE(openGraded(&f));
    f.receipt().setTransferFunction(QStringLiteral("x"));
    std::string wrong;
    int flat = 0, curved = 0;
    for( const Case &c : hue() )
    {
        if( c.refused ) continue;
        const QString held = expected(c, kDefaultHue);
        const bool isFlat = held == QString::fromLatin1(kDefaultHue);
        const int points = isFlat ? 0 : static_cast<int>(curve_text_cases::points(held).size());
        ++( isFlat ? flat : curved );
        const QString texts[4] = { text(c), text(c), text(c), text(c) };
        curve_engine_faults::HueCallRecorder recorder;
        gradeCurves(f, QString::fromLatin1(kDefaultGradation), texts);
        ASSERT_EQ(4, (int)recorder.calls.size());
        for( int channel = 0; channel < 4; channel++ )
        {
            ASSERT_EQ(channel, recorder.calls[channel].channel);
            if( recorder.calls[channel].points != points )
                wrong += std::string(c.name) + ":" + std::to_string(channel) + " sent "
                         + std::to_string(recorder.calls[channel].points) + " points; ";
        }
    }
    ASSERT_EQ(5, flat);
    ASSERT_EQ(7, curved);
    ASSERT_EQ(std::string(), wrong);
}

namespace {
constexpr size_t kGradationScratch = 65536 * sizeof(float);   // each of the two buffers of processingSetGCurve
constexpr size_t kHueScratch = 36000 * sizeof(float);         // the same for processingSetHueVsCurves

struct NativeProcessing
{
    processingObject_t *p = initProcessingObject();
    ~NativeProcessing() { freeProcessingObject(p); }
};

struct NativePoints
{
    std::vector<float> xs, ys;
    explicit NativePoints(const QVector<QPointF> &points)
    {
        for( const QPointF &point : points )
        {
            xs.push_back(static_cast<float>(point.x()));
            ys.push_back(static_cast<float>(point.y()));
        }
    }
};

int installGradation(processingObject_t *p, int channel, const QVector<QPointF> &points)
{
    NativePoints n(points);
    return processingSetGCurve(p, static_cast<int>(n.xs.size()), n.xs.data(), n.ys.data(), static_cast<uint8_t>(channel));
}

void openTheOtherClip(processingObject_t *p)
{
    const QString other = QString::fromLatin1(curve_text_cases::kOtherClipGradation);
    for( int channel = 0; channel < 4; channel++ )
        ASSERT_EQ(0, installGradation(p, channel,
                                      curve_text_cases::points(other.section(QLatin1Char('?'), channel, channel))));
}

struct Failure
{
    std::string name;
    curve_engine_faults::MemoryRefusal::Kind kind;
    int ordinal;
};

/* The calls of the gradation widget, where each install into a failing channel (bit n = channel n) runs into the failure.
 * The straight line is made under the same failure: it asks for no memory at all. */
void makeTheCalls(processingObject_t *p, const std::vector<curve_text_cases::GradationCall> &calls, const Failure &failure,
                  unsigned failing)
{
    for( const curve_text_cases::GradationCall &call : calls )
    {
        NativePoints n(call.points());
        const int count = static_cast<int>(n.xs.size());
        const uint8_t channel = static_cast<uint8_t>(call.channel);
        const bool channelFails = ( failing & ( 1u << call.channel ) ) != 0;
        int answer = 0;
        bool refused = false;
        {
            std::optional<curve_engine_faults::MemoryRefusal> refusal;
            if( channelFails ) refusal.emplace(failure.kind, failure.ordinal, kGradationScratch);
            answer = processingSetGCurve(p, count, n.xs.data(), n.ys.data(), channel);
            refused = refusal && refusal->refused();
        }
        ASSERT_EQ(channelFails && !call.straightLine, refused);
        ASSERT_EQ(channelFails && !call.straightLine ? 1 : 0, answer);
    }
}

/* The two scratch buffers, and every allocation inside the spline: how many there are is found by refusing one after
 * the other until an install succeeds. */
std::vector<Failure> everyFailureOfAnInstall()
{
    using curve_engine_faults::MemoryRefusal;
    std::vector<Failure> failures = { { "first scratch buffer", MemoryRefusal::ScratchBuffer, 1 },
                                      { "second scratch buffer", MemoryRefusal::ScratchBuffer, 2 } };
    NativeProcessing native;
    for( int ordinal = 1; ordinal < 1000; ordinal++ )
    {
        NativePoints n(curve_text_cases::defaultGradationPoints(0));
        int answer = 0;
        {
            MemoryRefusal refusal(MemoryRefusal::OperatorNew, ordinal);
            answer = processingSetGCurve(native.p, 2, n.xs.data(), n.ys.data(), 0);
        }
        if( answer == 0 ) return failures;
        failures.push_back({ "spline allocation " + std::to_string(ordinal), MemoryRefusal::OperatorNew, ordinal });
    }
    ASSERT_TRUE(!"the spline never ran out of allocations to refuse");
    return failures;
}
} // namespace

/* sol r2 blocker: clip B has a gradation text without a usable curve, and the install of the default curve fails. The
 * engine then keeps the table it has (another caller relies on that), so the widget sends that channel to the straight
 * line after it. This makes the widget's own list of calls (curve_text_cases.h; gui_tests pins it) on the real engine,
 * with each failure an install can have, in one channel at a time and in all four. A channel that does not fail holds the
 * default curve. The last check is what the picture kept before that repair. */
TEST(ReceiptGradeEngine, AFailedDefaultGradationLeavesTheStraightLine)
{
    using namespace curve_text_cases;
    const std::vector<Failure> failures = everyFailureOfAnInstall();
    ASSERT_TRUE(failures.size() > 2);

    std::vector<GradationCall> onlyTheInstalls;
    for( const GradationCall &call : defaultGradationCalls(15) )
        if( !call.straightLine ) onlyTheInstalls.push_back(call);
    ASSERT_EQ(4, (int)onlyTheInstalls.size());
    NativeProcessing fresh;
    for( int channel = 0; channel < 4; channel++ )
        ASSERT_EQ(0, installGradation(fresh.p, channel, defaultGradationPoints(channel)));
    const CurveTables theDefault = curveTables(fresh.p);

    NativeProcessing native;
    openTheOtherClip(native.p);
    const CurveTables otherClip = curveTables(native.p);
    std::vector<uint16_t> straight(65536);
    for( size_t i = 0; i < straight.size(); i++ ) straight[i] = static_cast<uint16_t>(i);
    for( int channel = 0; channel < 4; channel++ ) ASSERT_TRUE(otherClip.gradation[channel] != straight);

    std::string wrong;
    for( const Failure &failure : failures )
    {
        for( const unsigned failing : { 1u, 2u, 4u, 8u, 15u } )
        {
            openTheOtherClip(native.p);
            makeTheCalls(native.p, defaultGradationCalls(failing), failure, failing);
            const CurveTables after = curveTables(native.p);
            for( int channel = 0; channel < 4; channel++ )
                if( after.gradation[channel] != ( failing & ( 1u << channel ) ? straight : theDefault.gradation[channel] ) )
                    wrong += failure.name + ":" + std::to_string(failing) + ":" + std::to_string(channel) + "; ";
        }

        openTheOtherClip(native.p);
        makeTheCalls(native.p, onlyTheInstalls, failure, 15);
        ASSERT_TRUE(sameGradation(curveTables(native.p), otherClip));
    }
    ASSERT_EQ(std::string(), wrong);
}

/* sol r3: with no failure the widget's calls never put the straight line into a table, where a render that runs at the
 * same time would read it. Over the default itself no table changes at any call: entry 0 stays 6, never 0. Over the
 * curve of the other clip the tables are byte for byte those of the default installed alone. The straight line that a
 * failure leaves is close to them: at most 6 of 65535 codes away, at the dark end, and 1 code elsewhere. */
TEST(ReceiptGradeEngine, ALoadedDefaultGradationNeverPassesTheStraightLine)
{
    using namespace curve_text_cases;
    NativeProcessing alone, widget;
    for( int channel = 0; channel < 4; channel++ )
        ASSERT_EQ(0, installGradation(alone.p, channel, defaultGradationPoints(channel)));
    const CurveTables expectedTables = curveTables(alone.p);

    openTheOtherClip(widget.p);
    for( const GradationCall &call : defaultGradationCalls(0) )
        ASSERT_EQ(0, installGradation(widget.p, call.channel, call.points()));
    ASSERT_TRUE(sameGradation(curveTables(widget.p), expectedTables));
    for( const GradationCall &call : defaultGradationCalls(0) )
    {
        ASSERT_EQ(0, installGradation(widget.p, call.channel, call.points()));
        ASSERT_TRUE(sameGradation(curveTables(widget.p), expectedTables));
    }
    for( int channel = 0; channel < 4; channel++ ) ASSERT_EQ(6, (int)expectedTables.gradation[channel][0]);

    openTheOtherClip(alone.p);
    for( int channel = 0; channel < 4; channel++ )
        ASSERT_EQ(0, installGradation(alone.p, channel, defaultGradationPoints(channel)));
    ASSERT_TRUE(sameGradation(curveTables(alone.p), expectedTables));

    int largest = 0, largestAboveTheDarkEnd = 0;
    for( int i = 0; i < 65536; i++ )
    {
        const int distance = std::abs(static_cast<int>(expectedTables.gradation[0][i]) - i);
        largest = std::max(largest, distance);
        if( i >= 8 ) largestAboveTheDarkEnd = std::max(largestAboveTheDarkEnd, distance);
    }
    ASSERT_EQ(6, largest);
    ASSERT_EQ(1, largestAboveTheDarkEnd);
}

/* The hue widget clears its table before it loads the flat default (r1 A2; gui_tests pins that call). The same on the
 * real engine: after the reset, a load that finds no memory leaves an unused table of zeros in every channel. */
TEST(ReceiptGradeEngine, AFailedFlatHueCurveLeavesNoCurve)
{
    using namespace curve_text_cases;
    using curve_engine_faults::MemoryRefusal;
    const std::vector<float> zeros(36000, 0.0f);
    for( int channel = 0; channel < 4; channel++ )
        for( int ordinal = 1; ordinal <= 2; ordinal++ )
        {
            NativeProcessing native;
            NativePoints other(points(QString::fromLatin1(kOtherClipHue)));
            NativePoints flat(points(QString::fromLatin1(kDefaultHue)));
            const uint8_t c = static_cast<uint8_t>(channel);
            processingSetHueVsCurves(native.p, static_cast<int>(other.xs.size()), other.xs.data(), other.ys.data(), c);
            ASSERT_EQ(1, curveTables(native.p).hueUsed[channel]);
            processingSetHueVsCurves(native.p, 0, nullptr, nullptr, c);
            bool refused = false;
            {
                MemoryRefusal refusal(MemoryRefusal::ScratchBuffer, ordinal, kHueScratch);
                processingSetHueVsCurves(native.p, static_cast<int>(flat.xs.size()), flat.xs.data(), flat.ys.data(), c);
                refused = refusal.refused();
            }
            ASSERT_TRUE(refused);
            const CurveTables after = curveTables(native.p);
            ASSERT_TRUE(after.hue[channel] == zeros);
            ASSERT_EQ(0, after.hueUsed[channel]);
        }
}

/* CURVE-DEFAULT-POST-MERGE-FAULTS-1, report 3: the grade dropped the answer of the gradation setter, so a channel whose
 * install found no memory was exported with the table it had before, without a word. Each such channel is the typed refusal
 * gradation-curve-install-failed:<channel>, and the other three hold the curve of the receipt. */
TEST(ReceiptGradeEngine, EmptyGradationRefusesFailedDefaultInstall)
{
    using namespace curve_text_cases;
    using curve_engine_faults::GradationInstallRefusal;
    using curve_engine_faults::MemoryRefusal;
    const QString curve = QStringLiteral("0;0;0.5;0.62;1;1;?0;0;1;0.9;?0;0.1;1;1;?0;0.05;1;0.8;");
    const QString flat = QString::fromLatin1(kDefaultHue);
    const QString flats[4] = { flat, flat, flat, flat };
    const std::vector<Failure> failures = { { "first scratch buffer", MemoryRefusal::ScratchBuffer, 1 },
                                            { "second scratch buffer", MemoryRefusal::ScratchBuffer, 2 },
                                            { "spline allocation", MemoryRefusal::OperatorNew, 1 } };
    struct Text { const char *name; QString text; bool isDefault; };
    const std::vector<Text> texts = { { "empty", QString(), true }, { "white space", QStringLiteral(" \t\n "), true },
                                      { "default", QString::fromLatin1(kDefaultGradation), true }, { "curve", curve, false } };

    MlvPipelineFixture f;
    ASSERT_TRUE(openGraded(&f));
    f.receipt().setTransferFunction(QStringLiteral("x"));
    QString error;
    std::string wrong;
    for( const Text &t : texts )
    {
        NativeProcessing alone;   // the tables that must come out, made without the grade
        for( int channel = 0; channel < 4; channel++ )
            ASSERT_EQ(0, installGradation(alone.p, channel,
                                          t.isDefault ? defaultGradationPoints(channel)
                                                      : points(curve.section(QLatin1Char('?'), channel, channel))));
        const CurveTables expectedTables = curveTables(alone.p);

        ASSERT_TRUE(f.resetProcessing(&error));
        const CurveTables fresh = curveTables(f.processing());   // the straight line of a new object
        const ReceiptGradeResult healthy = gradeCurves(f, t.text, flats);
        ASSERT_TRUE(!hasTokenPrefix(healthy, QStringLiteral("gradation-curve")));
        ASSERT_TRUE(sameGradation(curveTables(f.processing()), expectedTables));
        for( int channel = 0; channel < 4; channel++ )
        {
            ASSERT_EQ(0, (int)fresh.gradation[channel][0]);
            ASSERT_TRUE(!t.isDefault || expectedTables.gradation[channel][0] == 6);   // the dark end of the default
            ASSERT_TRUE(fresh.gradation[channel] != expectedTables.gradation[channel]);
        }

        for( int channel = 0; channel < 4; channel++ )
            for( const Failure &failure : failures )
            {
                ASSERT_TRUE(f.resetProcessing(&error));
                GradationInstallRefusal refusal(channel, failure.kind, failure.ordinal, kGradationScratch);
                const ReceiptGradeResult r = gradeCurves(f, t.text, flats);
                ASSERT_EQ(1, refusal.installs);
                ASSERT_EQ(1, refusal.refused);
                const CurveTables after = curveTables(f.processing());
                const std::string at = std::string(t.name) + ":" + std::to_string(channel) + ":" + failure.name;
                for( int i = 0; i < 4; i++ )
                {
                    if( after.gradation[i] != ( i == channel ? fresh : expectedTables ).gradation[i] )
                        wrong += at + " table " + std::to_string(i) + "; ";
                    if( hasToken(r, QStringLiteral("gradation-curve-install-failed:%1").arg(i)) != ( i == channel ) )
                        wrong += at + " token " + std::to_string(i) + "; ";
                }
                if( r.unsupported.size() != healthy.unsupported.size() + 1 ) wrong += at + " other tokens; ";
            }
    }
    ASSERT_EQ(std::string(), wrong);
}

/* Report 1, the batch: another spelling of the flat default was sent with its points, so it asked for memory, and without
 * memory the earlier curve stayed. The points decide, not the text. The last three texts are other curves: they need the
 * memory, which proves that the refusal meets the channel under test, and a failure there leaves the table alone. */
TEST(ReceiptGradeEngine, AnEquivalentFlatHueCurveClearsTheEarlierCurveWithoutMemory)
{
    using namespace curve_text_cases;
    const QString identity = QString::fromLatin1(kDefaultGradation), flat = QString::fromLatin1(kDefaultHue);
    const std::vector<float> zeros(36000, 0.0f);
    struct Text { const char *text; bool isDefault; };
    const Text texts[] = { { "0.0;0.0;1.0;0.0;", true }, { "0e0;0E+0;1e0;0e-3;", true }, { "0;0;1;0", true },
                           { "0;0;1;0;", true }, { "0;1e-30;1;0;", false }, { "0;0;1;0; ", false },
                           { "0;0;0.5;0.3;1;0;", false } };
    MlvPipelineFixture f;
    ASSERT_TRUE(openGraded(&f));
    f.receipt().setTransferFunction(QStringLiteral("x"));
    std::string wrong;
    for( const Text &t : texts )
        for( int channel = 0; channel < 4; channel++ )
            for( int ordinal = 1; ordinal <= 2; ordinal++ )
            {
                NativePoints other(points(QString::fromLatin1(kOtherClipHue)));
                for( int i = 0; i < 4; i++ )
                    processingSetHueVsCurves(f.processing(), static_cast<int>(other.xs.size()), other.xs.data(),
                                             other.ys.data(), static_cast<uint8_t>(i));
                const CurveTables before = curveTables(f.processing());
                ASSERT_EQ(1, before.hueUsed[channel]);
                QString hues[4] = { flat, flat, flat, flat };   // these allocate nothing, so the refusal meets this channel
                hues[channel] = QString::fromLatin1(t.text);
                bool refused = false;
                int sent = -1;
                {
                    curve_engine_faults::HueCallRecorder recorder;
                    curve_engine_faults::MemoryRefusal refusal(curve_engine_faults::MemoryRefusal::ScratchBuffer, ordinal,
                                                               kHueScratch);
                    gradeCurves(f, identity, hues);
                    refused = refusal.refused();
                    ASSERT_EQ(4, (int)recorder.calls.size());
                    ASSERT_EQ(channel, recorder.calls[channel].channel);
                    sent = recorder.calls[channel].points;
                }
                const CurveTables after = curveTables(f.processing());
                const std::string at = std::string("[") + t.text + "]:" + std::to_string(channel) + ":" + std::to_string(ordinal);
                if( t.isDefault )
                {
                    if( sent != 0 ) wrong += at + " sent " + std::to_string(sent) + " points; ";
                    if( after.hue[channel] != zeros || after.hueUsed[channel] != 0 ) wrong += at + " kept; ";
                }
                else if( sent < 2 || !refused || !sameHue(before, after, channel) ) wrong += at + " not tried; ";
            }
    ASSERT_EQ(std::string(), wrong);
}

/* Adversary d1dfc16d A1: reading the points of a hue text asks for memory too, so the default text itself is sent without
 * being read. The gradation here has no points, so the first operator new of the grade would be that reading. */
TEST(ReceiptGradeEngine, TheDefaultHueTextIsSentBeforeAnyMemoryIsAskedFor)
{
    using namespace curve_text_cases;
    const std::vector<float> zeros(36000, 0.0f);
    MlvPipelineFixture f;
    ASSERT_TRUE(openGraded(&f));
    f.receipt().setTransferFunction(QStringLiteral("x"));
    f.receipt().setGradationCurve(QStringLiteral("????"));
    NativePoints other(points(QString::fromLatin1(kOtherClipHue)));
    for( int i = 0; i < 4; i++ )
    {
        setHueCurve(f.receipt(), i, QString::fromLatin1(kDefaultHue));
        processingSetHueVsCurves(f.processing(), static_cast<int>(other.xs.size()), other.xs.data(), other.ys.data(),
                                 static_cast<uint8_t>(i));
    }
    curve_engine_faults::HueCallRecorder recorder;
    recorder.calls.reserve(16);   // the recorder itself must not take the refusal
    {
        curve_engine_faults::MemoryRefusal refusal(curve_engine_faults::MemoryRefusal::OperatorNew, 1);
        try { ReceiptGradeApplier::applyGrade(&f.receipt(), f.video(), f.processing()); }
        catch( const std::bad_alloc & ) {}   // from a later part of the grade it says nothing about the hue
    }
    ASSERT_EQ(4, (int)recorder.calls.size());
    const CurveTables after = curveTables(f.processing());
    for( int channel = 0; channel < 4; channel++ )
    {
        ASSERT_EQ(0, recorder.calls[channel].points);
        ASSERT_TRUE(after.hue[channel] == zeros);
        ASSERT_EQ(0, after.hueUsed[channel]);
    }
}
#endif // _WIN32

/* The hue widget sends its reset before the flat default. That is no state of its own: over an earlier curve the reset
 * and the flat default give the same table and the same used flag in each channel, so a render that runs in between
 * reads what it reads after the load. */
TEST(ReceiptGradeEngine, TheHueResetIsTheFlatDefault)
{
    using namespace curve_text_cases;
    const auto send = []( processingObject_t *p, const QVector<QPointF> &points, int channel ) {
        std::vector<float> xs, ys;
        for( const QPointF &point : points )
        {
            xs.push_back(static_cast<float>(point.x()));
            ys.push_back(static_cast<float>(point.y()));
        }
        processingSetHueVsCurves(p, static_cast<int>(xs.size()), xs.data(), ys.data(), static_cast<uint8_t>(channel));
    };
    processingObject_t *p = initProcessingObject();
    for( int channel = 0; channel < 4; channel++ )
    {
        send(p, points(QString::fromLatin1(kOtherClipHue)), channel);
        const CurveTables other = curveTables(p);
        send(p, points(QString::fromLatin1(kDefaultHue)), channel);
        const CurveTables flat = curveTables(p);
        send(p, points(QString::fromLatin1(kOtherClipHue)), channel);
        send(p, QVector<QPointF>(), channel);
        const CurveTables reset = curveTables(p);
        ASSERT_FALSE(sameHue(other, flat, channel));
        ASSERT_TRUE(sameHue(reset, flat, channel));
    }
    freeProcessingObject(p);
}

/* sol r3: the check of a hue text took the blank off the end of a usable one, and with it the point (0,0) that the
 * readers always took from it. At entry 27000 of the table (x = 0.75, half way from the second point back to that one)
 * the curve is 0.125; without the point it is 0.175. */
TEST(ReceiptGradeEngine, ABlankAtTheEndOfAHueCurveIsStillItsLastPoint)
{
    for( const char *text : { "0;0.1;0.5;0.25; ", "0;0.1;0.5;0.25;\t" } )
    {
        MlvPipelineFixture f;
        ASSERT_TRUE(openGraded(&f));
        f.receipt().setTransferFunction(QStringLiteral("x"));
        const QString hue = QString::fromLatin1(text);
        const QString hues[4] = { hue, hue, hue, hue };
        const ReceiptGradeResult r = gradeCurves(f, QString::fromLatin1(curve_text_cases::kDefaultGradation), hues);
        ASSERT_TRUE(!hasTokenPrefix(r, QStringLiteral("hue-curve")));
        const CurveTables tables = curveTables(f.processing());
        for( int channel = 0; channel < 4; channel++ )
        {
            ASSERT_NEAR(0.125, tables.hue[channel][27000], 1e-5);
            ASSERT_EQ(1, tables.hueUsed[channel]);
        }
    }
}

namespace {
/* An independent statement of when raw_processing.c's compile_ternary returns its error sentinel (char*)1, which
 * processingSetTransferFunction hands to te_compile as a string: the '?', ':' and comparison counts differ, or the
 * one ternary has no digit between its LAST comparison operator and the next '?' (or the end). */
bool nativeTernarySentinel(const std::string &e)
{
    size_t q = 0, c = 0, cmp = 0;
    for( char ch : e ) { if( ch == '?' ) ++q; else if( ch == ':' ) ++c; else if( ch == '<' || ch == '>' ) ++cmp; }
    if( q != c || cmp != c ) return true;
    if( q != 1 ) return false;
    const size_t last = e.find_last_of("<>");
    size_t stop = e.find('?', last);
    if( stop == std::string::npos ) stop = e.size();
    for( size_t i = last; i < stop; ++i ) if( e[i] >= '0' && e[i] <= '9' ) return false;
    return true;
}
} // namespace

/* INAPP-BATCH-SPLIT-A-ENGINE-1 r3, sol r1 B2 (ReceiptGradeApplier.cpp:322-325, sibling :332; native raw_processing.c
 * :6493 :6517 :6587-6590): a receipt transfer function the native ternary rewrite cannot take ("x > 0.5", "x ? 1 : 0")
 * used to reach te_compile as the pointer (char*)1 and crash the grade. It is the typed refusal
 * transfer-function-invalid:<text> before any native string parsing, and the engine never takes it. */
TEST(ReceiptGradeEngine, AMalformedTransferFunctionIsRefusedBeforeTheNativeParser)
{
    for( const QString &expression : { QStringLiteral("x > 0.5"), QStringLiteral("x ? 1 : 0") } )
    {
        MlvPipelineFixture f;
        ASSERT_TRUE(openGraded(&f));
        f.receipt().setTransferFunction(expression);
        const ReceiptGradeResult r = ReceiptGradeApplier::applyGrade(&f.receipt(), f.video(), f.processing());
        ASSERT_TRUE(hasToken(r, QStringLiteral("transfer-function-invalid:") + expression));
        ASSERT_TRUE(QString::fromLatin1(processingGetTransferFunction(f.processing())) != expression);
    }
}

/* r3 sol B2, the class: a differential over every expression of 1..3 pieces built from the characters the native
 * rewrite counts, plus literal ternaries. The oracle (nativeTernarySentinel, written independently of the product
 * check) says which ones would reach te_compile as the sentinel: each of those is refused. Every expression that is
 * not refused really goes through the native parser here (a sentinel that slipped through would crash this test),
 * and an expression is applied exactly when it is not refused.
 *
 * r4 (hosted shard exact-64 hit its 240 s bound: one whole applyGrade per expression, about 590 of them, took 194 s
 * on the hub host, because every grade setter re-runs the 65536-entry gamma table): every expression now takes
 * applyGrade's own transfer-function step, ReceiptGradeApplier::applyTransferFunction, on the graded engine. The
 * literal ternaries go through the whole applyGrade as well and must come out the same, so the step's wiring in the
 * grade stays covered. No expression is dropped. */
TEST(ReceiptGradeEngine, EveryTransferFunctionTheNativeParserCannotTakeIsRefused)
{
    const QStringList pieces = { QStringLiteral("x"), QStringLiteral("?"), QStringLiteral(":"), QStringLiteral("<"),
                                 QStringLiteral(">"), QStringLiteral("1"), QStringLiteral(" "), QStringLiteral("0.5") };
    QStringList expressions;
    QStringList level = { QString() };
    for( int n = 1; n <= 3; ++n )
    {
        QStringList next;
        for( const QString &prefix : level ) for( const QString &p : pieces ) next << prefix + p;
        expressions << next;
        level = next;
    }
    const QStringList literals = {
        QStringLiteral("x < 0.5 ? 1 : 0"), QStringLiteral("x > 0.5 ? x : 1"), QStringLiteral("x < y ? 1 : 0"),
        QStringLiteral("x > 0.5 ? 1 : 0 : 1"), QStringLiteral("x<1?(x?1:0):0"), QStringLiteral("x<1?1:0 + x>2?1:0"),
        QStringLiteral("pow(x, 1/2.2)"),
        /* sibling: a split value printed with %lf past compile_ternary's 100 + strlen buffer is refused too */
        QStringLiteral("x < 1e300 ? 1 : 0") };
    expressions << literals;
    MlvPipelineFixture f;
    ASSERT_TRUE(openGraded(&f));
    const QString defaultFunction = QString::fromLatin1(processingGetTransferFunction(f.processing()));
    std::string wrong;
    int sentinels = 0, applied = 0;
    auto check = [&wrong]( const char *via, const QString &expression, bool sentinel, bool refused, bool taken ) {
        if( ( sentinel && !refused ) || refused == taken )
            if( wrong.size() < 400 ) wrong += std::string(via) + " [" + expression.toStdString() + "] sentinel="
                                             + std::to_string(sentinel) + " refused=" + std::to_string(refused)
                                             + " taken=" + std::to_string(taken) + "; ";
    };
    for( const QString &expression : expressions )
    {
        if( expression.trimmed().isEmpty() ) continue;
        ReceiptGradeResult r;
        ReceiptGradeApplier::applyTransferFunction(f.processing(), expression, &r);
        const bool refused = hasToken(r, QStringLiteral("transfer-function-invalid:") + expression);
        const bool taken = QString::fromLatin1(processingGetTransferFunction(f.processing())) == expression;
        const bool sentinel = nativeTernarySentinel(expression.toStdString());
        if( sentinel ) ++sentinels;
        if( taken ) ++applied;
        check("step", expression, sentinel, refused, taken);
    }
    /* the whole grade on the literals: the same outcome as the step, from an engine that holds another function */
    for( const QString &expression : literals )
    {
        ASSERT_TRUE(defaultFunction != expression);
        ASSERT_EQ(0, processingSetTransferFunction(f.processing(), defaultFunction.toLatin1().data()));
        f.receipt().setTransferFunction(expression);
        const ReceiptGradeResult r = ReceiptGradeApplier::applyGrade(&f.receipt(), f.video(), f.processing());
        const bool refused = hasToken(r, QStringLiteral("transfer-function-invalid:") + expression);
        const bool taken = QString::fromLatin1(processingGetTransferFunction(f.processing())) == expression;
        check("grade", expression, nativeTernarySentinel(expression.toStdString()), refused, taken);
    }
    ASSERT_EQ(std::string(), wrong);
    ASSERT_TRUE(sentinels > 100);
    ASSERT_TRUE(applied > 10);
}

/* INAPP-BATCH-SPLIT-A-ENGINE-1 r5, fable r4 hardening (RECEIPT-GRADE-APPLY-TRANSFER-FUNCTION-NULL-GUARD-1,
 * ReceiptGradeApplier.cpp:168-173): the step r4 made public guards its own inputs, as applyGrade guards before it.
 * No engine: the typed refusal, never a dereference. No result: nothing is applied (a refusal would have nowhere to
 * go), never a dereference. An empty text: no function, so the engine keeps the one it had and nothing is refused. */
TEST(ReceiptGradeEngine, TheTransferFunctionStepGuardsItsInputs)
{
    ReceiptGradeResult r;
    ReceiptGradeApplier::applyTransferFunction(nullptr, QStringLiteral("x"), &r);
    ASSERT_TRUE(hasToken(r, QStringLiteral("transfer-function-invalid:x")));
    ReceiptGradeApplier::applyTransferFunction(nullptr, QStringLiteral("x"), nullptr);

    MlvPipelineFixture f;
    ASSERT_TRUE(openGraded(&f));
    const QString before = QString::fromLatin1(processingGetTransferFunction(f.processing()));
    ASSERT_TRUE(before != QStringLiteral("x*0.5"));
    ReceiptGradeApplier::applyTransferFunction(f.processing(), QStringLiteral("x > 0.5"), nullptr);
    ReceiptGradeApplier::applyTransferFunction(f.processing(), QStringLiteral("x*0.5"), nullptr);
    ASSERT_EQ(before.toStdString(), std::string(processingGetTransferFunction(f.processing())));
    ReceiptGradeResult empty;
    ReceiptGradeApplier::applyTransferFunction(f.processing(), QString(), &empty);
    ASSERT_TRUE(empty.unsupported.isEmpty());
    ASSERT_EQ(before.toStdString(), std::string(processingGetTransferFunction(f.processing())));
    /* r5 (adversary r5 b77ee82b A1): a line break in the text is refused (the GUI field is one line; the GRADE record
     * that would carry it is one line), though the native parser would take it as white space */
    for( const QString &broken : { QStringLiteral("x\n*0.5"), QStringLiteral("x\r*0.5") } )
    {
        ReceiptGradeResult lf;
        ReceiptGradeApplier::applyTransferFunction(f.processing(), broken, &lf);
        ASSERT_TRUE(hasToken(lf, QStringLiteral("transfer-function-invalid:") + broken));
        ASSERT_EQ(before.toStdString(), std::string(processingGetTransferFunction(f.processing())));
    }
}

/* INAPP-BATCH-SPLIT-A-ENGINE-1 r6, adversary pass r6 05079e0a A1 (ReceiptGradeApplier.cpp:388; sibling: this file's GUI
 * transcription): the GUI's gamma handler writes the engine's transfer function into the line edit, and QLineEdit emits
 * textChanged only when the text CHANGES; only then does the line edit's handler set the function again, which resets
 * gamma to 1 (raw_processing.c processingSetTransferFunction). applyGrade made that call unconditionally, so a receipt
 * with transfer "x" and gamma 200 graded with gamma 1 and no refusal. The json's input first, then a grid against an
 * explicit oracle (not the transcription): with no transfer text or an accepted one, gamma is the slider's value/100
 * exactly; with a refused one (the line edit then differs from the engine) the GUI's round trip resets it to 1 and the
 * receipt is refused. The transcription must agree on every cell. */
TEST(ReceiptGradeEngine, TheGammaSurvivesAnUnchangedTransferText)
{
    MlvPipelineFixture f;
    ASSERT_TRUE(openGraded(&f));
    f.receipt().setProfile(0);
    f.receipt().setTonemap(-1);
    f.receipt().setGamut(-1);
    f.receipt().setTransferFunction(QStringLiteral("x"));
    f.receipt().setGamma(200);
    ReceiptGradeResult r = ReceiptGradeApplier::applyGrade(&f.receipt(), f.video(), f.processing());
    ASSERT_TRUE(r.unsupported.isEmpty());
    ASSERT_TRUE(processingGetGamma(f.processing()) == 2.0);
    ASSERT_TRUE(ReceiptGradeApplier::gradeFingerprint(f.processing()).contains(QStringLiteral(" gamma=2.0000 ")));

    MlvPipelineFixture gui;
    ASSERT_TRUE(openGraded(&gui));
    std::string wrong;
    int cells = 0;
    /* the refused text is one te_compile refuses (not a ternary-sentinel text, which the GUI transcription would hand
     * to the native parser as the GUI does) */
    const QString refused = QStringLiteral("nosuchfn(x)");
    for( const QString &text : { QString(), QStringLiteral("x"), QStringLiteral("pow(x, 1/2.2)"), refused } )
        for( int g : { 60, 200, 315 } )
        {
            for( MlvPipelineFixture *fx : { &f, &gui } )
            {
                fx->receipt().setProfile(0);
                fx->receipt().setTonemap(-1);
                fx->receipt().setGamut(-1);
                fx->receipt().setTransferFunction(text);
                fx->receipt().setGamma(g);
            }
            r = ReceiptGradeApplier::applyGrade(&f.receipt(), f.video(), f.processing());
            guiHandlerTranscription(gui.receipt(), gui.video(), gui.processing());
            const bool refusedText = text == refused;
            const double expected = refusedText ? 1.0 : g / 100.0;
            const std::string at = "[" + text.toStdString() + "|" + std::to_string(g) + "] ";
            if( processingGetGamma(f.processing()) != expected ) wrong += at + "engine=" + std::to_string(processingGetGamma(f.processing())) + " ";
            if( processingGetGamma(gui.processing()) != expected ) wrong += at + "gui=" + std::to_string(processingGetGamma(gui.processing())) + " ";
            if( refusedText != hasToken(r, QStringLiteral("transfer-function-invalid:") + text) ) wrong += at + "refusal ";
            ++cells;
        }
    ASSERT_EQ(std::string(), wrong);
    ASSERT_EQ(12, cells);
}