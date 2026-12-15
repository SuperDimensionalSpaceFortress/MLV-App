/*!
 * \file ReceiptSettings.cpp
 * \author masc4ii
 * \copyright 2017
 * \brief Holds slider settings
 */

#include "ReceiptSettings.h"
#include "../src/processing/interpolation/spline.h"
#include <cstdint>
#include <vector>

ReceiptSettings::ReceiptSettings()
{
    m_neverLoaded = true;

    //default settings
    m_exposure = 0;
    m_contrast = 0;
    m_pivot = 75;
    m_temperature = -1;
    m_tint = 0;
    m_clarity = 0;
    m_vibrance = 0;
    m_saturation = 0;
    m_ds = 20;
    m_dr = 70;
    m_ls = 0;
    m_lr = 50;
    m_lightening = 0;
    m_shadows = 0;
    m_highlights = 0;
    m_gradationCurve = QString( "1e-5;1e-5;1;1;?1e-5;1e-5;1;1;?1e-5;1e-5;1;1;?1e-5;1e-5;1;1;" );
    m_hueVsHue = QString( "0;0;1;0;" );
    m_hueVsSat = QString( "0;0;1;0;" );
    m_hueVsLuma = QString( "0;0;1;0;" );
    m_lumaVsSat = QString( "0;0;1;0;" );

    m_isGradientEnabled = false;
    m_gradientExposure = 0;
    m_gradientContrast = 0;
    m_gradientX1 = 0;
    m_gradientY1 = 0;
    m_gradientLength = 1;
    m_gradientAngle = 0;

    m_sharpen = 0;
    m_shMasking = 0;
    m_chromaBlur = 0;
    m_denoiserWindow = 3;
    m_denoiserStrength = 0;
    m_rbfDenoiserLuma = 0;
    m_rbfDenoiserChroma = 0;
    m_rbfDenoiserRange = 40;
    m_grainStrength = 0;
    m_grainLumaWeight = 0;
    m_highlightReconstruction = false;
    m_useCamMatrix = -1;
    m_chromaSeparation = false;
    m_rawFixesEnabled = true;
    m_vertical_stripes = 0;
    m_focus_pixels = 0;
    m_fpi_method = 0;
    m_bad_pixels = 0;
    m_bps_method = 0;
    m_bpi_method = 0;
    m_chroma_smooth = 0;
    m_pattern_noise = 0;
    m_deflicker_target = 0;
    m_dualIsoForced = -1;
    m_dualIsoOn = 0;
    m_dualIsoAutoCorrected = 0;
    m_dualIsoPattern = 0;
    m_dualIsoEvCorrection = 0;
    m_dualIsoBlackDelta = 0;
    m_dualIsoInt = 0;
    m_dualIsoAliasMap = 0;
    m_dualIsoFrBlending = 1;
    m_dualIsoWhite = 0;
    m_dualIsoBlack = 0;
    m_darkFrameSubtractionMode = -1;
    m_darkFrameSubtractionName = QString( "No file selected" );
    m_stretchFactorX = 1.0;
    m_stretchFactorY = -1;
    m_upsideDown = false;
    m_vidstabEnable = false;
    m_vidstabZoom = 0;
    m_vidstabSmoothing = 10;
    m_vidstabStepsize = 32;
    m_vidstabShakiness = 10;
    m_vidstabAccuracy = 10;
    m_vidstabTripod = false;
    m_lutEnabled = false;
    m_lutName = QString( "" );
    m_lutStrength = 100;
    m_filterEnabled = false;
    m_filterIndex = 0;
    m_filterStrength = 100;
    m_vignetteStrength = 0;
    m_vignetteRadius = 20;
    m_vignetteShape = 0;
    m_caRed = 0;
    m_caBlue = 0;
    m_caDesaturate = 0;
    m_caRadius = 1;
    m_profile = 2;
    m_tonemap = -1;
    m_transferFunction = QString( "" );
    m_gamut = -1;
    m_gamma = 315;
    m_creativeAdjustments = 1;
    m_exrMode = false;
    m_agx = true;
    m_rawWhite = -1;
    m_rawBlack = -1;
    m_rawLevelsSource = 0;
    m_rawLevelsHeaderBlack = -1;
    m_rawLevelsHeaderWhite = -1;
    m_rawLevelsMeasuredBlack = -1;
    m_rawLevelsMeasuredWhite = -1;
    m_rawLevelsVerdict = QString( "" );
    m_rawLevelsValidatorVersion = 0;
    m_rawLevelsClipKey = QString( "" );
    m_lookAssistEnabled = true;
    m_lookAssistFlavor = QString( "" );
    m_lookAssistDynamic = true;
    m_lookAssistKeyframes = QString( "" );
    m_lookAssistBaselineValid = false;
    m_lookAssistBaselineExposure = 0;
    m_lookAssistBaselineContrast = 0;
    m_lookAssistBaselinePivot = 75;
    m_lookAssistBaselineTemperature = 6000;
    m_lookAssistBaselineTint = 0;
    m_lookAssistBaselineVibrance = 0;
    m_lookAssistBaselineShadows = 0;
    m_lookAssistBaselineHighlights = 0;
    m_lookAssistBaselineRawBlack = -1;
    m_lookAssistBaselineRawWhite = -1;
    m_lookAssistBaselineChromaSmooth = 0;
    m_lookAssistBaselineStretchX = 1.0;
    m_lookAssistBaselineStretchY = 1.0;
    m_lookAssistBaselineGradationCurve = QString( "" );
    m_tone = 0;
    m_toningStrength = 0;
    m_cutIn = 1;
    m_cutOut = INT32_MAX;
    m_lastPlaybackPosition = 0;
    m_debayer = AMaZE;
    m_mark = 0;
    m_isExportSnapshot = false;
    m_lookAssistGradeLanded = false;
}

// Curves and HueVsDiagram read float pairs. An interior empty field is
// zero, whereas the final separator just terminates the last value.
static QStringList curveValues( const QString &line )
{
    auto values = line.split( ';' );
    if( line.endsWith( ';' ) ) values.removeLast();
    if( values.size() % 2 ) values.append( QString() );
    return values;
}

static bool buildGradationLut( const QStringList &values, std::vector<uint16_t> *out )
{
    const int num = values.size() / 2;
    if( num < 2 || !out ) return false;
    try
    {
        std::vector<double> x( num ), y( num );
        float last = values[0].toFloat();
        x[0] = last;
        y[0] = values[1].toFloat();
        for( int i = 1; i < num; ++i )
        {
            float xi = values[2 * i].toFloat();
            if( last >= xi ) xi = last + 0.000001f;
            last = xi;
            x[i] = xi;
            y[i] = values[2 * i + 1].toFloat();
        }
        tk::spline s;
        s.set_points( x, y );
        out->resize( 65536 );
        for( int i = 0; i < 65536; ++i )
        {
            float yo = static_cast<float>( s( i / 65536.0f ) );
            if( yo > 1.0f ) yo = 1.0f;
            else if( yo < 0.0001f ) yo = 0.0001f;
            (*out)[i] = static_cast<uint16_t>( yo * 65535.0f );
        }
        return true;
    }
    catch( ... )
    {
        return false;
    }
}

static bool sameGradation( const QString &a, const QString &b )
{
    // Curves::setConfiguration returns without applying an empty string.
    // Only white, red, green and blue are consumed, including in old receipts.
    if( a.isEmpty() || a == b ) return true;
    const auto left = a.split( '?' );
    const auto right = b.split( '?' );
    // An incomplete channel list returns before Curves applies any points.
    if( left.size() < right.size() ||
        (left.size() == right.size() && left.last().isEmpty()) ) return true;
    for( int i = 0; i < right.size(); ++i )
    {
        const auto x = curveValues( left[i] );
        const auto y = curveValues( right[i] );
        bool knotsMatch = (x.size() == y.size());
        if( knotsMatch )
        {
            for( int j = 0; j < x.size(); ++j )
            {
                if( x[j].toFloat() != y[j].toFloat() )
                {
                    knotsMatch = false;
                    break;
                }
            }
        }
        if( knotsMatch ) continue;
        std::vector<uint16_t> lutA, lutB;
        if( !buildGradationLut( x, &lutA ) || !buildGradationLut( y, &lutB ) || lutA != lutB )
            return false;
    }
    return true;
}

// processingSetHueVsCurves disables lines with fewer than two points.
// Any number of zero-height points also leaves its lookup table at zero.
static bool hasHueAdjustment( const QString &curve )
{
    const auto values = curveValues( curve.section( '?', 0, 0 ) );
    if( values.size() < 4 ) return false;
    for( int j = 1; j < values.size(); j += 2 )
        if( values[j].toFloat() != 0.0f ) return true;
    return false;
}

// Compare the supplied color controls before setSliders resolves camera defaults.
// RAW corrections, cut points and geometry alone do not constitute a grade.
bool ReceiptSettings::hasFixedColorGrade( bool mcraw, bool lutLoaded,
                                         bool appliedProfileColorIsDefault,
                                         int asShotTemperature, int asShotTint,
                                         bool appliedHueIsNeutral ) const
{
    const ReceiptSettings defaults;
    // The light, filter, dark and lightening sliders clamp negative XML values to zero.
    const int lightStrength = qMax( 0, m_ls );
    const int darkStrength = qMax( 0, m_ds );
    const int lightening = qMax( 0, m_lightening );
    // The render gate is 0.01 after contrast scaling (0.65) and negative
    // clarity scaling (0.5). Gradient exposure uses a strict > 0.01 gate.
    const auto outsideOneStep = []( int value ) { return value < -1 || value > 1; };
    return m_exposure != defaults.m_exposure || outsideOneStep( m_contrast ) ||
           // With no temperature setSliders replaces both controls with as-shot WB.
           (m_temperature != defaults.m_temperature &&
            (m_temperature != asShotTemperature || m_tint != asShotTint)) ||
           m_clarity < -1 || m_clarity > 0 || m_vibrance != defaults.m_vibrance ||
           m_saturation != defaults.m_saturation || m_shadows != defaults.m_shadows ||
           m_highlights != defaults.m_highlights || lightening != defaults.m_lightening ||
           darkStrength != defaults.m_ds || lightStrength != defaults.m_ls ||
           (darkStrength && m_dr != defaults.m_dr) || (lightStrength && m_lr != defaults.m_lr) ||
           (m_useCamMatrix != -1 && m_useCamMatrix != (mcraw ? 0 : 1)) ||
           m_creativeAdjustments != defaults.m_creativeAdjustments || m_exrMode != defaults.m_exrMode ||
           !sameGradation( m_gradationCurve, defaults.m_gradationCurve ) ||
           (!appliedHueIsNeutral &&
            (hasHueAdjustment( m_hueVsHue ) || hasHueAdjustment( m_hueVsSat ) ||
             hasHueAdjustment( m_hueVsLuma ) || hasHueAdjustment( m_lumaVsSat ))) ||
           m_profile != defaults.m_profile ||
           // Legacy gamma and tonemap rebuild the active transfer LUT. Neither
           // grades by itself. The gradient matrix depends on tonemap only
           // with nonzero exposure, which is checked separately.
           (!appliedProfileColorIsDefault &&
            (m_transferFunction != defaults.m_transferFunction || m_gamut != defaults.m_gamut)) ||
           m_agx != defaults.m_agx ||
           m_toningStrength ||
           (m_vignetteStrength && (m_vignetteShape < 0 || m_vignetteRadius * (500 + m_vignetteShape) < 50000)) ||
           (m_lutEnabled && m_lutStrength && lutLoaded) ||
           (m_filterEnabled && m_filterStrength > 0) ||
           (m_isGradientEnabled && (outsideOneStep( m_gradientExposure ) ||
                                    outsideOneStep( m_gradientContrast )));
}
