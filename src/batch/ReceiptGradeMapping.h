#ifndef RECEIPTGRADEMAPPING_H
#define RECEIPTGRADEMAPPING_H

/* BATCH-RECEIPT-ENGINE-UNIFY-1: the ONE table that turns a receipt's slider integers into the values the
 * processing engine takes. The GUI slider handlers (MainWindow::on_horizontalSlider*_valueChanged) and the
 * headless ReceiptGradeApplier both call these, so a grade means the same thing in the viewer, in a GUI
 * export and in a batch job. Header-only and widget-free (no Qt include at all), so console tests pin it. */

#include <cmath>

namespace receipt_grade {

/* The GUI's FACTOR_DS / FACTOR_LS / FACTOR_LIGHTEN (MainWindow.cpp, ReceiptLoader.cpp). */
constexpr double kFactorDs      = 22.5;
constexpr double kFactorLs      = 11.2;
constexpr double kFactorLighten = 0.6;

/* The exposure slider is centred so that slider 0 is +1.2 stops of engine exposure. */
inline double exposureStops( int slider )        { return slider / 100.0 + 1.2; }
inline double exposureGradientStops( int slider ){ return slider / 100.0; }
inline double contrast( int slider )             { return slider / 100.0; }
inline double contrastGradient( int slider )     { return slider / 100.0; }
inline double pivot( int slider )                { return slider / 100.0; }
inline double tint( int slider )                 { return slider / 10.0; }
inline double clarity( int slider )              { return slider / 100.0; }
/* Vibrance and saturation share one perceptual curve: slider -100..100 -> 0..3.6. */
inline double saturationCurve( int slider )
{
    return std::pow( ( slider + 100 ) / 200.0 * 2.0, std::log( 3.6 ) / std::log( 2.0 ) );
}
inline double vibrance( int slider )             { return saturationCurve( slider ); }
inline double saturation( int slider )           { return saturationCurve( slider ); }
inline double dcFactor( int slider )             { return slider * kFactorDs / 100.0; }
inline double dcRange( int slider )              { return slider / 100.0; }
inline double lcFactor( int slider )             { return slider * kFactorLs / 100.0; }
inline double lcRange( int slider )              { return slider / 100.0; }
inline double lightening( int slider )           { return slider * kFactorLighten / 100.0; }
inline double shadows( int slider )              { return slider * 1.5 / 100.0; }
inline double highlights( int slider )           { return slider * 1.5 / 100.0; }
inline double sharpening( int slider )           { return slider / 100.0; }
inline double gamma( int slider )                { return slider / 100.0; }
inline double filterStrength( int slider )       { return slider / 100.0; }
inline double vignetteStrength( int slider )     { return slider * 1.27; }
inline double vignetteRadius( int slider )       { return slider / 100.0; }
inline double vignetteShape( int slider )        { return slider / 100.0; }
inline double caCorrection( int slider )         { return slider / 10.0; }
/* sol r3 A7: the GUI reaches the engine through its sliders, and a slider clamps the receipt value to its
 * range before the handler maps it (saturation 200 grades as 100). The headless engine clamps the same way,
 * to these ranges, which a console test pins against MainWindow.ui. Ranges the GUI sets at runtime (raw
 * black/white, gradient position, cut in/out) are not here. */
struct SliderRange { const char *widget; int minimum; int maximum; };
constexpr SliderRange kExposureRange         { "horizontalSliderExposure",         -400,   400 };
constexpr SliderRange kContrastRange         { "horizontalSliderContrast",         -100,   100 };
constexpr SliderRange kPivotRange            { "horizontalSliderPivot",               0,   100 };
constexpr SliderRange kTemperatureRange      { "horizontalSliderTemperature",      2000, 10000 };
constexpr SliderRange kTintRange             { "horizontalSliderTint",             -100,   100 };
constexpr SliderRange kClarityRange          { "horizontalSliderClarity",          -100,   100 };
constexpr SliderRange kVibranceRange         { "horizontalSliderVibrance",         -100,   100 };
constexpr SliderRange kSaturationRange       { "horizontalSliderSaturation",       -100,   100 };
constexpr SliderRange kDsRange               { "horizontalSliderDS",                  0,   100 };
constexpr SliderRange kDrRange               { "horizontalSliderDR",                  0,   100 };
constexpr SliderRange kLsRange               { "horizontalSliderLS",                  0,   100 };
constexpr SliderRange kLrRange               { "horizontalSliderLR",                  0,   100 };
constexpr SliderRange kLighteningRange       { "horizontalSliderLighten",             0,   100 };
constexpr SliderRange kShadowsRange          { "horizontalSliderShadows",          -100,   100 };
constexpr SliderRange kHighlightsRange       { "horizontalSliderHighlights",       -100,   100 };
constexpr SliderRange kGradientExposureRange { "horizontalSliderExposureGradient", -400,   400 };
constexpr SliderRange kGradientContrastRange { "horizontalSliderContrastGradient", -100,   100 };
constexpr SliderRange kGradientAngleRange    { "dialGradientAngle",               -1799,  1800 };
constexpr SliderRange kGradientLengthRange   { "spinBoxGradientLength",               1,  9999 };
constexpr SliderRange kSharpenRange          { "horizontalSliderSharpen",             0,   100 };
constexpr SliderRange kShMaskingRange        { "horizontalSliderShMasking",           0,   100 };
constexpr SliderRange kChromaBlurRange       { "horizontalSliderChromaBlur",          0,    10 };
constexpr SliderRange kGammaRange            { "horizontalSliderGamma",               1,   400 };
constexpr SliderRange kDenoiserStrengthRange { "horizontalSliderDenoiseStrength",     0,   100 };
constexpr SliderRange kRbfLumaRange          { "horizontalSliderRbfDenoiseLuma",      0,   100 };
constexpr SliderRange kRbfChromaRange        { "horizontalSliderRbfDenoiseChroma",    0,   100 };
constexpr SliderRange kRbfRangeRange         { "horizontalSliderRbfDenoiseRange",     0,   100 };
constexpr SliderRange kGrainStrengthRange    { "horizontalSliderGrainStrength",       0,   100 };
constexpr SliderRange kGrainLumaWeightRange  { "horizontalSliderGrainLumaWeight",     0,   100 };
constexpr SliderRange kDeflickerTargetRange  { "spinBoxDeflickerTarget",              0,  9999 };
constexpr SliderRange kToningStrengthRange   { "horizontalSliderToningStrength",      0,   100 };
constexpr SliderRange kLutStrengthRange      { "horizontalSliderLutStrength",         0,   100 };
constexpr SliderRange kFilterStrengthRange   { "horizontalSliderFilterStrength",      0,   100 };
constexpr SliderRange kVignetteStrengthRange { "horizontalSliderVignetteStrength", -100,   100 };
constexpr SliderRange kVignetteShapeRange    { "horizontalSliderVignetteShape",       0,   100 };
constexpr SliderRange kVignetteRadiusRange   { "horizontalSliderVignetteRadius",      0,   100 };
constexpr SliderRange kCaRedRange            { "horizontalSliderCaRed",             -50,    50 };
constexpr SliderRange kCaBlueRange           { "horizontalSliderCaBlue",            -50,    50 };
constexpr SliderRange kCaDesaturateRange     { "horizontalSliderCaDesaturate",        0,   100 };
constexpr SliderRange kCaRadiusRange         { "horizontalSliderCaRadius",            1,    20 };
constexpr SliderRange kSliderRanges[] = {
    kExposureRange, kContrastRange, kPivotRange, kTemperatureRange, kTintRange, kClarityRange, kVibranceRange,
    kSaturationRange, kDsRange, kDrRange, kLsRange, kLrRange, kLighteningRange, kShadowsRange, kHighlightsRange,
    kGradientExposureRange, kGradientContrastRange, kGradientAngleRange, kGradientLengthRange, kSharpenRange,
    kShMaskingRange, kChromaBlurRange, kGammaRange, kDenoiserStrengthRange, kRbfLumaRange, kRbfChromaRange,
    kRbfRangeRange, kGrainStrengthRange, kGrainLumaWeightRange, kDeflickerTargetRange, kToningStrengthRange,
    kLutStrengthRange, kFilterStrengthRange, kVignetteStrengthRange, kVignetteShapeRange, kVignetteRadiusRange,
    kCaRedRange, kCaBlueRange, kCaDesaturateRange, kCaRadiusRange };
inline int clampToSlider( int value, const SliderRange &range )
{
    return value < range.minimum ? range.minimum : ( value > range.maximum ? range.maximum : value );
}

/* The denoise-window combo shows windows 2.. as indices 0..; the receipt stores the window itself. */
inline int denoiserWindowFromComboIndex( int index ) { return index + 2; }

/* INAPP-BATCH-SPLIT-A-ENGINE-1 (sol r8b A4): entry counts of the GUI combos whose index the receipt stores, pinned
 * against MainWindow.ui by ReceiptIndexRange.GuiComboSizesMatchMainWindowUi. A receipt value outside them is
 * refused by ReceiptGradeApplier::receiptIndexRefusals. */
constexpr int kDenoiserWindowComboEntries = 6; /* comboBoxDenoiseWindow: windows 2..7 (2x2 .. 7x7) */
constexpr int kCamMatrixComboEntries      = 3; /* comboBoxUseCameraMatrix: 0 off, 1 on, 2 Danne */

/* The stretch pair the vignette mask is drawn with: MainWindow::getHorizontalStretchFactor(false) /
 * getVerticalStretchFactor(false). A 1/3 vertical squeeze (STRETCH_V_033) is shown as 3x horizontal. */
inline double vignetteStretchX( double stretchX, double stretchY )
{
    return ( std::fabs( stretchY - 0.3333 ) < 0.0001 ) ? stretchX * 3.0 : stretchX;
}
inline double vignetteStretchY( double stretchY )
{
    return ( std::fabs( stretchY - 0.3333 ) < 0.0001 ) ? 1.0 : stretchY;
}

/* The linear gradient's end point, as GradientElement computes it from the receipt's start, UI angle
 * (receipt stores tenths of a degree, the dial value) and UI length (pixels). */
inline void gradientEndPoint( int startX, int startY, int angleTenths, int length, double * endX, double * endY )
{
    if( length < 1 ) length = 1;
    const double angle = angleTenths / 10.0 * 3.14159265358979323846 / 180.0;
    if( endX ) *endX = startX + ( length * std::sin( angle ) );
    if( endY ) *endY = startY - ( length * std::cos( angle ) );
}

} // namespace receipt_grade

#endif // RECEIPTGRADEMAPPING_H
