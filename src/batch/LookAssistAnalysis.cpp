// Look Assist scene analysis, classification and preset math.
//
// ONE implementation shared by every Look Assist consumer (the GUI's MainWindow, which feeds
// both the CPU and the CUDA/GL display paths, and the headless ReceiptApplier). It was
// previously duplicated byte-for-byte in both files; a fix to one copy silently missed the
// other. Nothing in here may depend on the render backend.

#include "LookAssistAnalysis.h"

#include <QCryptographicHash>
#include <QtGlobal>
#include <algorithm>
#include <cmath>
#include <math.h>

namespace lookassist
{

QString lookAssistSceneName( LookAssistScene scene )
{
    switch( scene )
    {
    case LookAssistScene::Night:
        return QStringLiteral("night");
    case LookAssistScene::ArtificialLights:
        return QStringLiteral("artificial-lights");
    case LookAssistScene::Shade:
        return QStringLiteral("shade");
    case LookAssistScene::BrightSun:
        return QStringLiteral("bright-sun");
    }
    return QStringLiteral("unknown");
}

static double lookAssistPercentile( const int *histogram, int totalSamples, double fraction )
{
    if( !histogram || totalSamples <= 0 ) return 0.0;

    const int target = qBound( 1, (int)ceil( fraction * totalSamples ), totalSamples );
    int cumulative = 0;
    for( int i = 0; i < 256; ++i )
    {
        cumulative += histogram[i];
        if( cumulative >= target ) return (double)i;
    }
    return 255.0;
}

static bool neutralBalanceCandidate( int luma, int spread )
{
    return luma >= 20 && luma <= 230 && spread <= qMax( 14, luma / 5 );
}

static bool neutralMidtone( int luma, int spread )
{
    return luma >= 40 && luma <= 215 && spread <= qMax( 14, luma / 5 );
}

static bool broadNeutralMidtones( int count, int pixels )
{
    return count >= 128 && count <= pixels && int64_t( count ) * 4 >= pixels;
}

static LookAssistStats analyzeThumbnail( const unsigned char *rgb, int width, int height, bool dynamic )
{
    LookAssistStats stats;
    if( !rgb || width <= 0 || height <= 0 ) return stats;

    int histogram[256] = { 0 };
    int histogramR[256] = { 0 };
    int histogramG[256] = { 0 };
    int histogramB[256] = { 0 };
    int midtones[3][256] = {};
    int balanceHistogramR[256] = { 0 };
    int balanceHistogramG[256] = { 0 };
    int balanceHistogramB[256] = { 0 };
    const int totalSamples = width * height;
    int midtoneSamples = 0;
    int aboveVideoWhiteSamples = 0;
    int channelClipHighSamples = 0;
    double visibleRTotal = 0.0;
    double visibleGTotal = 0.0;
    double visibleBTotal = 0.0;
    double greenArtifactAxisTotal = 0.0;
    double magentaArtifactAxisTotal = 0.0;

    for( int i = 0; i < totalSamples; ++i )
    {
        const int base = i * 3;
        const int r = rgb[base + 0];
        const int g = rgb[base + 1];
        const int b = rgb[base + 2];
        const int luma = qBound( 0, ( 54 * r + 183 * g + 19 * b ) >> 8, 255 );
        histogram[luma]++;
        if( luma >= 40 && luma <= 215 ) ++midtoneSamples;
        histogramR[r]++;
        histogramG[g]++;
        histogramB[b]++;

        const int maxChannel = qMax( r, qMax( g, b ) );
        const int minChannel = qMin( r, qMin( g, b ) );
        // Any channel, not luma: a saturated red (255, 0, 0) is luma 53 but is a clipped pixel.
        if( maxChannel > 235 ) ++aboveVideoWhiteSamples;
        if( maxChannel >= 254 ) ++channelClipHighSamples;
        const int saturationProxy = maxChannel - minChannel;
        const double greenAxis = (double)g - ( ( (double)r + (double)b ) * 0.5 );
        if( luma >= 12 )
        {
            visibleRTotal += (double)r;
            visibleGTotal += (double)g;
            visibleBTotal += (double)b;
            stats.visibleSamples++;
        }
        if( luma >= 12
         && g >= 30
         && greenAxis >= 25.0 )
        {
            greenArtifactAxisTotal += greenAxis;
            stats.greenArtifactSamples++;
        }
        // True magenta requires BOTH red and blue well above green (excludes pure blue pool water (0,0,255)
        // and pure red clothing (255,0,0) while catching purple/magenta neon and highlight solarization halos).
        if( luma >= 12
         && r >= 40
         && b >= 40
         && r > g + 20
         && b > g + 20
         && greenAxis <= -25.0 )
        {
            magentaArtifactAxisTotal += -greenAxis;
            stats.magentaArtifactSamples++;
        }
        if( neutralBalanceCandidate( luma, saturationProxy ) )
        {
            balanceHistogramR[r]++;
            balanceHistogramG[g]++;
            balanceHistogramB[b]++;
            stats.balanceSamples++;
            if( neutralMidtone( luma, saturationProxy ) )
            {
                ++stats.neutralMidtoneSamples;
                if( dynamic )
                {
                    ++midtones[0][r];
                    ++midtones[1][g];
                    ++midtones[2][b];
                }
            }
        }
    }

    stats.independentNeutralSubset = stats.balanceSamples != totalSamples;
    stats.midtoneFraction = (double)midtoneSamples / (double)totalSamples;
    stats.median = lookAssistPercentile( histogram, totalSamples, 0.50 );
    stats.p05 = lookAssistPercentile( histogram, totalSamples, 0.05 );
    stats.p95 = lookAssistPercentile( histogram, totalSamples, 0.95 );
    stats.p99 = lookAssistPercentile( histogram, totalSamples, 0.99 );
    stats.dynamicRange = stats.p95 - stats.p05;
    stats.medianR = lookAssistPercentile( histogramR, totalSamples, 0.50 );
    stats.medianG = lookAssistPercentile( histogramG, totalSamples, 0.50 );
    stats.medianB = lookAssistPercentile( histogramB, totalSamples, 0.50 );

    if( dynamic && broadNeutralMidtones( stats.neutralMidtoneSamples, totalSamples ) )
    {
        stats.balanceSamples = stats.neutralMidtoneSamples;
        stats.independentNeutralSubset = stats.balanceSamples != totalSamples;
        stats.balanceR = lookAssistPercentile( midtones[0], stats.balanceSamples, 0.50 );
        stats.balanceG = lookAssistPercentile( midtones[1], stats.balanceSamples, 0.50 );
        stats.balanceB = lookAssistPercentile( midtones[2], stats.balanceSamples, 0.50 );
    }
    else if( stats.balanceSamples >= qMax( 32, totalSamples / 100 ) )
    {
        stats.balanceR = lookAssistPercentile( balanceHistogramR, stats.balanceSamples, 0.50 );
        stats.balanceG = lookAssistPercentile( balanceHistogramG, stats.balanceSamples, 0.50 );
        stats.balanceB = lookAssistPercentile( balanceHistogramB, stats.balanceSamples, 0.50 );
    }
    else
    {
        stats.balanceFromWholeImage = true;
        stats.balanceR = stats.medianR;
        stats.balanceG = stats.medianG;
        stats.balanceB = stats.medianB;
    }
    if( stats.visibleSamples > 0 )
    {
        stats.visibleMeanR = visibleRTotal / (double)stats.visibleSamples;
        stats.visibleMeanG = visibleGTotal / (double)stats.visibleSamples;
        stats.visibleMeanB = visibleBTotal / (double)stats.visibleSamples;
        stats.greenArtifactRatio =
            (double)stats.greenArtifactSamples / (double)stats.visibleSamples;
        stats.magentaArtifactRatio =
            (double)stats.magentaArtifactSamples / (double)stats.visibleSamples;
    }
    if( stats.greenArtifactSamples > 0 )
    {
        stats.greenArtifactMeanAxis =
            greenArtifactAxisTotal / (double)stats.greenArtifactSamples;
    }
    if( stats.magentaArtifactSamples > 0 )
    {
        stats.magentaArtifactMeanAxis =
            magentaArtifactAxisTotal / (double)stats.magentaArtifactSamples;
    }

    int clipLow = histogram[0] + histogram[1] + histogram[2] + histogram[3];
    int clipHigh = histogram[252] + histogram[253] + histogram[254] + histogram[255];
    stats.clipLow = (double)clipLow / (double)totalSamples;
    stats.clipHigh = (double)clipHigh / (double)totalSamples;
    stats.channelClipHigh = (double)channelClipHighSamples / (double)totalSamples;
    stats.aboveVideoWhite = (double)aboveVideoWhiteSamples / (double)totalSamples;
    return stats;
}

LookAssistStats analyzeLookAssistThumbnail( const unsigned char *rgb, int width, int height )
{
    return analyzeThumbnail( rgb, width, height, false );
}

LookAssistStats analyzeDynamicLookAssistThumbnail( const unsigned char *rgb, int width, int height )
{
    return analyzeThumbnail( rgb, width, height, true );
}

bool lookAssistSceneEv100( double isoValue, double shutterMicroseconds, double apertureTimes100, double *ev100 )
{
    if( !ev100 || isoValue <= 0.0 || shutterMicroseconds <= 0.0 || apertureTimes100 <= 0.0 )
        return false;
    const double fNumber = apertureTimes100 / 100.0;
    const double shutterSeconds = shutterMicroseconds / 1000000.0;
    *ev100 = log( fNumber * fNumber / shutterSeconds ) / log( 2.0 )
           - log( isoValue / 100.0 ) / log( 2.0 );
    return true;
}

void lookAssistSetSceneEv100( LookAssistStats *stats,
                              double isoValue,
                              double shutterMicroseconds,
                              double apertureTimes100,
                              double recoveryIsoValue )
{
    if( !stats ) return;
    double ev100 = 0.0;
    stats->hasSceneEv100 = lookAssistSceneEv100( isoValue, shutterMicroseconds, apertureTimes100, &ev100 );
    stats->sceneEv100 = stats->hasSceneEv100 ? ev100 : 0.0;
    // Only the aperture missing: the same formula at f/1.0 (aperture x100 = 100) is a lower bound of the scene's EV100.
    double bound = 0.0;
    stats->hasSceneEv100Bound = !stats->hasSceneEv100 && apertureTimes100 <= 0.0
                             && lookAssistSceneEv100( isoValue, shutterMicroseconds, 100.0, &bound );
    stats->sceneEv100Bound = stats->hasSceneEv100Bound ? bound : 0.0;
    stats->sceneRecoveryStops = ( isoValue > 0.0 && recoveryIsoValue > isoValue )
                              ? log( recoveryIsoValue / isoValue ) / log( 2.0 )
                              : 0.0;
}

bool lookAssistExposureBoundExcludesNight( const LookAssistStats &stats )
{
    return !stats.hasSceneEv100
        && stats.hasSceneEv100Bound
        && stats.sceneEv100Bound >= kLookAssistNotNightEv100
        && stats.sceneEv100Bound - stats.sceneRecoveryStops >= kLookAssistDarkNightEv100;
}

// Open shade is ~EV100 12; a window-lit interior tops out near 10. 11 splits them with margin.
static const double kLookAssistDaylightEv100 = 11.0;

bool lookAssistExposureIsDaylightBright( const LookAssistStats &stats )
{
    return stats.hasSceneEv100 && stats.sceneEv100 >= kLookAssistDaylightEv100;
}

bool lookAssistSceneIsDaylight( const LookAssistStats &stats )
{
    return ( lookAssistExposureIsDaylightBright( stats ) && stats.daylightPictureEvidence )
        || stats.windowLitInteriorEvidence
        || stats.manualLensDaylightEvidence;
}

void lookAssistSetAsShotWhiteBalance( LookAssistStats *stats, bool valid, int temperature, int tint )
{
    if( !stats ) return;
    stats->hasAsShotWb = valid;
    stats->asShotTemperature = valid ? temperature : 6000;
    stats->asShotTint = valid ? tint : 0;
}

bool lookAssistIsDaylightScene( const LookAssistStats &stats, LookAssistScene scene )
{
    return scene != LookAssistScene::Night
        && scene != LookAssistScene::ArtificialLights
        && lookAssistSceneIsDaylight( stats );
}

LookAssistWhiteBalanceBounds lookAssistWhiteBalanceBounds( const LookAssistStats &stats, LookAssistScene scene )
{
    LookAssistWhiteBalanceBounds bounds;
    if( lookAssistIsDaylightScene( stats, scene ) )
    {
        bounds.minTemperature = 4800;
        bounds.maxTemperature = 10000;
        bounds.minTint = -35;
        bounds.maxTint = 10;
    }
    return bounds;
}

bool lookAssistDaylightSolveIsUndamped( const LookAssistStats &stats, LookAssistScene scene, bool solvedOnProcessedPicture )
{
    return solvedOnProcessedPicture && lookAssistIsDaylightScene( stats, scene );
}

bool lookAssistAsShotPrior( const LookAssistStats &stats, LookAssistScene scene, int *temperature, int *tint )
{
    if( !temperature || !tint || !stats.hasAsShotWb || !lookAssistIsDaylightScene( stats, scene ) )
        return false;
    int priorTemperature = stats.asShotTemperature;
    int priorTint = stats.asShotTint;
    lookAssistClampWhiteBalance( lookAssistWhiteBalanceBounds( stats, scene ), &priorTemperature, &priorTint );
    *temperature = priorTemperature;
    *tint = priorTint;
    return true;
}

void lookAssistClampWhiteBalance( const LookAssistWhiteBalanceBounds &bounds, int *temperature, int *tint )
{
    if( temperature ) *temperature = qBound( bounds.minTemperature, *temperature, bounds.maxTemperature );
    if( tint ) *tint = qBound( bounds.minTint, *tint, bounds.maxTint );
}

bool lookAssistIsHighKeyScene( const LookAssistStats &stats,
                               const LookAssistStats *colorStats,
                               const LookAssistStats *displayStats )
{
    const LookAssistStats &luma = ( displayStats && displayStats->median > 0.0 ) ? *displayStats : stats;
    // Legitimate high-key (snow, white studio, bright neutral scenes): bright midtones (165..235) with
    // clean non-pegged highlights (p95 in 210..246, p99 <= 248, clipHigh <= 2%, not blown above video white).
    if( !std::isfinite( luma.median ) || luma.median < 165.0 || luma.median > 235.0 ) return false;
    if( !std::isfinite( luma.p95 ) || luma.p95 < 210.0 || luma.p95 > 246.0 ) return false;
    if( !std::isfinite( luma.p99 ) || luma.p99 > 248.0 ) return false;
    if( stats.clipHigh > 0.02 || luma.clipHigh > 0.02 ) return false;
    if( stats.channelClipHigh > 0.02 || luma.channelClipHigh > 0.02 ) return false;
    if( stats.aboveVideoWhite > 0.35 || luma.aboveVideoWhite > 0.35 ) return false;
    if( stats.p99 > 251.0 ) return false;

    const LookAssistStats &chroma = colorStats ? *colorStats : stats;
    if( chroma.greenArtifactRatio >= 0.08 || chroma.magentaArtifactRatio >= 0.08 ) return false;
    if( lookAssistHasNeutralBalanceSamples( chroma ) )
    {
        const double ba = chroma.balanceB - chroma.balanceR;
        const double ga = chroma.balanceG - ( ( chroma.balanceR + chroma.balanceB ) * 0.5 );
        return std::isfinite( ba ) && std::isfinite( ga )
            && fabs( ba ) <= 32.0 && fabs( ga ) <= 18.0;
    }
    // Very bright white high-key frames (all pixels > 230) can have balanceSamples == 0 while still carrying
    // real visibleSamples and neutral median RGB from analyzeLookAssistThumbnail.
    if( chroma.visibleSamples >= 32
     && chroma.medianR > 0.0 && chroma.medianG > 0.0 && chroma.medianB > 0.0 )
    {
        const double ba = chroma.medianB - chroma.medianR;
        const double ga = chroma.medianG - ( ( chroma.medianR + chroma.medianB ) * 0.5 );
        return std::isfinite( ba ) && std::isfinite( ga )
            && fabs( ba ) <= 28.0 && fabs( ga ) <= 18.0;
    }
    return false;
}

/* ---- ETTR sky recovery (LOOK-ASSIST-ETTR-SKY-1); the contract is in the header. ---- */
static const double kEttrMinEv100 = 11.0;           // recorded EV100 or its f/1.0 bound
static const double kEttrMaxClip = 0.002;           // share of clipped luma, and of pixels above video white
static const double kEttrMaxChannelClip = 0.005;    // share of pixels with one clipped channel
static const double kEttrMinMedian = 16.0;          // exclusive: at or below video black there is no mid-tone to lift
static const double kEttrMaxMedian = 72.0;
static const double kEttrMaxProvenMedian = 40.0;    // with proven daylight and a small sky
static const double kEttrMinP95 = 140.0;            // a broad sky; not asked when daylight is proven
static const double kEttrMinP99 = 190.0;
static const double kEttrMaxP99 = 245.0;
static const double kEttrMinSpread = 80.0;          // p95 over the median

// The luma statistics the recovery reads: the display meter when it read a picture, otherwise the RAW thumbnail.
static const LookAssistStats &lookAssistEttrLuma( const LookAssistStats &stats, const LookAssistStats *displayStats )
{
    return ( displayStats && displayStats->median != 0.0 ) ? *displayStats : stats;
}

static bool lookAssistEttrHighlightsUnclipped( const LookAssistStats &s )
{
    // Written so that a value that is not a number fails: a share is within 0 and its limit, or the frame is refused.
    return s.clipHigh >= 0.0 && s.clipHigh <= kEttrMaxClip
        && s.aboveVideoWhite >= 0.0 && s.aboveVideoWhite <= kEttrMaxClip
        && s.channelClipHigh >= 0.0 && s.channelClipHigh <= kEttrMaxChannelClip;
}

bool lookAssistIsEttrSkyProtectedScene( LookAssistScene scene,
                                        const LookAssistStats &stats,
                                        const LookAssistStats *displayStats,
                                        bool floorLiftedNight,
                                        bool flatNoiseFloor,
                                        bool highKeyScene )
{
    if( highKeyScene || floorLiftedNight || flatNoiseFloor ) return false;
    // Night, lamp light and a window-lit room are not an underexposed sky, whatever exposure was recorded.
    if( scene == LookAssistScene::Night || scene == LookAssistScene::ArtificialLights || stats.windowLitInteriorEvidence )
        return false;
    // A recorded exposure below daylight says the frame is dim, not underexposed on purpose.
    const bool recordedDaylight = std::isfinite( stats.sceneEv100 ) && stats.sceneEv100 >= kEttrMinEv100;
    if( stats.hasSceneEv100 && !recordedDaylight ) return false;

    const LookAssistStats &luma = lookAssistEttrLuma( stats, displayStats );
    if( !std::isfinite( luma.median ) || !std::isfinite( luma.p95 ) || !std::isfinite( luma.p99 ) ) return false;
    if( !lookAssistEttrHighlightsUnclipped( stats ) || !lookAssistEttrHighlightsUnclipped( luma ) ) return false;
    if( luma.median <= kEttrMinMedian || luma.median > kEttrMaxMedian ) return false;
    if( luma.p99 < kEttrMinP99 || luma.p99 > kEttrMaxP99 ) return false;
    if( luma.p95 - luma.median < kEttrMinSpread ) return false;

    // Case B: a broad bright sky.
    if( luma.p95 >= kEttrMinP95 ) return true;
    // Case A: a small sky over a darker body, only when the exposure and the rendered picture both prove daylight.
    const bool boundDaylight = stats.hasSceneEv100Bound && std::isfinite( stats.sceneEv100Bound )
                            && stats.sceneEv100Bound >= kEttrMinEv100;
    return ( stats.hasSceneEv100 || boundDaylight )
        && stats.daylightPictureEvidence
        && luma.median <= kEttrMaxProvenMedian;
}

LookAssistEttrSkyRecovery lookAssistComputeEttrSkyRecovery( LookAssistScene scene,
                                                            const LookAssistStats &stats,
                                                            const LookAssistStats *displayStats,
                                                            bool floorLiftedNight,
                                                            bool flatNoiseFloor,
                                                            bool highKeyScene )
{
    LookAssistEttrSkyRecovery out;
    if( !lookAssistIsEttrSkyProtectedScene( scene, stats, displayStats, floorLiftedNight, flatNoiseFloor, highKeyScene ) )
        return out;

    // The darker the mid-tones, the stronger the pull: full strength at a median of 20, none at 76.
    const double midDeficit = qBound( 0.0, ( 76.0 - lookAssistEttrLuma( stats, displayStats ).median ) / 56.0, 1.0 );
    out.applied = true;
    out.targetHighlights = -35 - qRound( 15.0 * midDeficit );
    out.targetShadows = 16 + qRound( 14.0 * midDeficit );
    return out;
}

LookAssistScene classifyLookAssistScene( const LookAssistStats &stats )
{
    if( ( stats.p95 >= 220.0 || stats.clipHigh > 0.015 ) && !lookAssistIsHighKeyScene( stats ) )
        return LookAssistScene::BrightSun;

    // The recorded exposure says daylight AND the rendered picture agrees (resolveLookAssistScene):
    // a dark RAW thumbnail is then under-exposure / a raw floor, not night. The exposure alone
    // never gets here -- a night moon records a daylight EV over a black sky.
    if( lookAssistSceneIsDaylight( stats ) )
        return LookAssistScene::Shade;

    if( stats.median < 60.0 )
    {
        if( stats.clipHigh > 0.006 || stats.p99 >= 236.0 || stats.p95 >= 185.0 )
            return LookAssistScene::ArtificialLights;
        return LookAssistScene::Night;
    }

    return LookAssistScene::Shade;
}

LookAssistDaylightGate lookAssistDaylightGate( const LookAssistStats &stats, LookAssistScene legacyScene )
{
    if( !lookAssistExposureIsDaylightBright( stats ) ) return LookAssistDaylightGate::Exposure;
    if( !lookAssistIsFlatFloorRawThumbnail( stats ) ) return LookAssistDaylightGate::FlatFloor;
    if( legacyScene != LookAssistScene::Night && legacyScene != LookAssistScene::ArtificialLights )
        return LookAssistDaylightGate::Legacy;
    return LookAssistDaylightGate::Open;
}

bool lookAssistDaylightNeedsPictureEvidence( const LookAssistStats &stats, LookAssistScene legacyScene )
{
    return !stats.daylightPictureEvidence
        && lookAssistDaylightGate( stats, legacyScene ) == LookAssistDaylightGate::Open;
}

QString lookAssistDaylightGateName( const LookAssistStats &resolved, bool pictureEvidenceAsked )
{
    if( resolved.windowLitInteriorEvidence ) return QStringLiteral("window");
    if( resolved.manualLensDaylightEvidence ) return QStringLiteral("manual_daylight");
    if( resolved.daylightPictureEvidence ) return QStringLiteral("pass");
    // No evidence was granted, so the stats classify exactly as the legacy verdict did.
    switch( lookAssistDaylightGate( resolved, classifyLookAssistScene( resolved ) ) )
    {
    case LookAssistDaylightGate::Exposure:
        return QStringLiteral("exposure");
    case LookAssistDaylightGate::FlatFloor:
        return QStringLiteral("flatfloor");
    case LookAssistDaylightGate::Legacy:
        return QStringLiteral("legacy");
    case LookAssistDaylightGate::Open:
        break;
    }
    return pictureEvidenceAsked ? QStringLiteral("picture") : QStringLiteral("n/a");
}

void lookAssistTraceWalkSteps( LookAssistDecisionTrace *trace, bool stepsAdjustedBalance )
{
    if( trace && stepsAdjustedBalance ) trace->postWalkBranch = LookAssistPostWalkBranch::Steps;
}

void lookAssistTraceWalkCleanup( LookAssistDecisionTrace *trace )
{
    if( trace ) trace->postWalkBranch = LookAssistPostWalkBranch::Cleanup;
}

void lookAssistTraceWalkRecovery( LookAssistDecisionTrace *trace, bool candidateAdopted,
                                  int temperatureDelta, int tintDelta )
{
    if( !trace || !candidateAdopted ) return;   // table entered, nothing adopted: the earlier branch and its pair stand
    trace->postWalkBranch = LookAssistPostWalkBranch::Recovery;
    trace->recoveryTemperatureDelta = temperatureDelta;
    trace->recoveryTintDelta = tintDelta;
}

QString lookAssistDecisionLogFields( const LookAssistStats &resolved, const LookAssistDecisionTrace &trace )
{
    QString branch = QStringLiteral("none");
    switch( trace.postWalkBranch )
    {
    case LookAssistPostWalkBranch::None:
        break;
    case LookAssistPostWalkBranch::Steps:
        branch = QStringLiteral("steps");
        break;
    case LookAssistPostWalkBranch::Cleanup:
        branch = QStringLiteral("cleanup");
        break;
    case LookAssistPostWalkBranch::Recovery:
        branch = QStringLiteral("recovery");
        break;
    }
    const bool recovery = trace.postWalkBranch == LookAssistPostWalkBranch::Recovery;
    const QString source = resolved.hasSceneEv100 ? QStringLiteral("recorded")
                         : resolved.hasSceneEv100Bound ? QStringLiteral("aperture_bound")
                                                       : QStringLiteral("none");
    const bool searched = trace.surfaceSearch == QStringLiteral("converged");
    return QStringLiteral("has_ev100=%1 ev100=%2 daylight_gate=%3 post_walk_ran=%4 post_walk_branch=%5 "
                          "post_walk_recovery=%6 display_meter_ran=%7 playback_scale=%8 ev100_bound=%9 ev100_source=%10 "
                          "surface_search=%11 surface_search_balance=%12")
        .arg( resolved.hasSceneEv100 ? 1 : 0 )
        .arg( resolved.hasSceneEv100 ? QString::number( floor( resolved.sceneEv100 * 1000.0 ) / 1000.0, 'f', 3 ) : QStringLiteral("NA") )
        .arg( lookAssistDaylightGateName( resolved, trace.pictureEvidenceAsked ) )
        .arg( trace.postWalkRan ? 1 : 0 )
        .arg( branch )
        .arg( recovery ? QStringLiteral("%1/%2").arg( trace.recoveryTemperatureDelta ).arg( trace.recoveryTintDelta )
                       : QStringLiteral("NA") )
        .arg( trace.displayMeterRan ? 1 : 0 )
        .arg( trace.playbackScaleFactor > 0 ? QString::number( trace.playbackScaleFactor ) : QStringLiteral("NA") )
        .arg( resolved.hasSceneEv100Bound ? QString::number( floor( resolved.sceneEv100Bound * 1000.0 ) / 1000.0, 'f', 3 )
                                          : QStringLiteral("NA") )
        .arg( source )
        .arg( trace.surfaceSearch )
        .arg( searched ? QStringLiteral("%1/%2").arg( trace.surfaceSearchTemperature ).arg( trace.surfaceSearchTint )
                       : QStringLiteral("NA") );
}

LookAssistStats lookAssistDisplayMeterAggregate( const LookAssistStats *rendered, int count )
{
    LookAssistStats result;
    if( !rendered || count <= 0 ) return result;
    count = qMin( count, 3 );
    double median[3], p95[3], p99[3], readClip[3], renderedClip[3], renderedP95[3], renderedP99[3];
    double maxChannelClipHigh = 0.0;
    int readCount = 0;
    for( int i = 0; i < count; ++i )
    {
        renderedClip[i] = rendered[i].aboveVideoWhite;
        renderedP95[i] = rendered[i].p95;
        renderedP99[i] = rendered[i].p99;
        if( std::isfinite( rendered[i].channelClipHigh ) )
            maxChannelClipHigh = qMax( maxChannelClipHigh, rendered[i].channelClipHigh );
        if( !( rendered[i].median > 0.0 ) ) continue;   // black: rendered, not read
        median[readCount] = rendered[i].median;
        p95[readCount] = rendered[i].p95;
        p99[readCount] = rendered[i].p99;
        readClip[readCount] = rendered[i].aboveVideoWhite;
        ++readCount;
    }
    std::sort( renderedClip, renderedClip + count );
    result.channelClipHigh = maxChannelClipHigh;
    if( readCount <= 0 )
    {
        // All rendered samples had median == 0 (all-black / dark frames): keep median=0.0 so exposure-lift paths
        // never lift from it, while preserving rendered p95/p99/clip so dark-display vetoes see the real reading.
        std::sort( renderedP95, renderedP95 + count );
        std::sort( renderedP99, renderedP99 + count );
        result.median = 0.0;
        result.p05 = 0.0;
        result.p95 = renderedP95[count / 2];
        result.p99 = renderedP99[count / 2];
        result.aboveVideoWhite = renderedClip[count / 2];
        return result;
    }
    std::sort( median, median + readCount );
    std::sort( p95, p95 + readCount );
    std::sort( p99, p99 + readCount );
    std::sort( readClip, readClip + readCount );
    result.median = median[readCount / 2];
    result.p95 = p95[readCount / 2];
    result.p99 = p99[readCount / 2];
    result.aboveVideoWhite = qMax( readClip[readCount / 2], renderedClip[count / 2] );
    result.p05 = result.median;
    return result;
}

QString lookAssistDisplayMeterLogFields( int samples, const LookAssistStats &meter, int frame )
{
    return QStringLiteral("samples=%1 robust_median=%2 robust_p95=%3 robust_p99=%4 above_video_white=%5 frame=%6")
        .arg( samples )
        .arg( meter.median, 0, 'f', 1 )
        .arg( meter.p95, 0, 'f', 1 )
        .arg( meter.p99, 0, 'f', 1 )
        .arg( meter.aboveVideoWhite, 0, 'f', 10 )
        .arg( frame );
}

bool lookAssistPictureCorroboratesDaylight(const LookAssistStats &processedAtPlannedExposure )
{
    // The Shade preset lifts a flat RAW thumbnail towards a mid-grey picture (target median 112). If the
    // exposure is right that the scene is daylight, the RENDERED picture at that lift is a lit picture:
    // most pixels in the mid-tones, median around the target. Camera settings that say "bright" over a
    // picture that stays dark after the lift is a bright SUBJECT in a dark scene (moon, lit stage, car
    // lights): its sky does not scale with the lift. The camera's own exposure is not a usable judge (the
    // app's default render of the tracked daylight fixture is median 31 there). Measured at the lift on
    // the tracked fixture: median 77 / 98.7 % mid-tones in the app's profile render, ~116 in the playback
    // render, 140-147 headless -- so the floor sits well under all three and well over a dark field.
    return processedAtPlannedExposure.midtoneFraction >= 0.60
        && processedAtPlannedExposure.median >= 55.0
        && processedAtPlannedExposure.median <= 190.0;
}

LookAssistScene resolveLookAssistScene( LookAssistStats *stats, const LookAssistRenderFn &renderProcessed )
{
    if( !stats ) return LookAssistScene::Night;
    stats->daylightPictureEvidence = false;
    stats->windowLitInteriorEvidence = false;
    stats->manualLensDaylightEvidence = false;
    LookAssistScene scene = classifyLookAssistScene( *stats );
    if( renderProcessed && lookAssistDaylightNeedsPictureEvidence( *stats, scene ) )
    {
        // Judge the daylight hypothesis at the exposure it would apply (the Shade preset's lift).
        LookAssistStats hypothesis = *stats;
        hypothesis.daylightPictureEvidence = true;
        const double plannedStops = presetForLookAssistScene( classifyLookAssistScene( hypothesis ), hypothesis ).exposure / 100.0;
        LookAssistStats processed;
        if( renderProcessed( plannedStops, &processed ) && lookAssistPictureCorroboratesDaylight( processed ) )
        {
            stats->daylightPictureEvidence = true;
            scene = classifyLookAssistScene( *stats );
        }
    }
    return scene;
}

bool lookAssistIsFlatFloorRawThumbnail( const LookAssistStats &stats )
{
    // Settled Dual ISO/raw preview paths can lift near-black thumbnails to a
    // flat floor around 32. That thumbnail carries no usable colour or tonal
    // information whatever the scene is; this test is about the PICTURE, not the scene.
    return stats.median >= 24.0 &&
           stats.p05 >= 18.0 &&
           stats.p95 <= 70.0 &&
           stats.dynamicRange <= 24.0;
}

bool lookAssistIsFloorLiftedNightThumbnail( LookAssistScene scene, const LookAssistStats &stats )
{
    // The night-only rescue: a flat floor in a scene that really is night.
    return scene == LookAssistScene::Night && lookAssistIsFlatFloorRawThumbnail( stats );
}

bool lookAssistShouldAnalyzeProcessedColor( LookAssistScene scene, const LookAssistStats &stats )
{
    // Colour has to be read from the RENDERED picture when the RAW thumbnail is a flat floor AND the
    // scene is one whose floor-lifted balance is understood: night (the rescue, unchanged) or a
    // daylight picture (corroborated by the render). This used to ride on the night-only test above,
    // so the day the classifier correctly stopped calling the daylight fixture "night" no white
    // balance was solved on rendered pixels at all and the base 6000 K stood (deck cast chroma
    // 11.5 -> 22.4). Flat-floor artificial-lights / bright-sun clips WITHOUT daylight evidence stay
    // exactly as on master (raw-thumbnail balance, no processed analysis, no auto chroma smoothing):
    // none of the night-only fail-closed guards cover them, so the gate is not widened to them.
    return lookAssistIsFlatFloorRawThumbnail( stats )
        && ( scene == LookAssistScene::Night || lookAssistIsDaylightScene( stats, scene ) );
}

double lookAssistFlatFloorColorAnalysisLiftStops( const LookAssistStats &rawStats,
                                                  const LookAssistStats &unliftedProcessed,
                                                  int minBalanceSamples,
                                                  double maxLiftStops )
{
    if( maxLiftStops < 0.5 ) return 0.0;
    // Only lift flat-floor Dual-ISO clips whose unlifted processed preview sits below the balance/patch band.
    if( !lookAssistIsFlatFloorRawThumbnail( rawStats ) || rawStats.sceneRecoveryStops < 2.0 )
        return 0.0;
    const bool hasEnoughBalanceSamples = unliftedProcessed.balanceSamples >= qMax( 1, minBalanceSamples );
    // Already readable for both statistical colour balance (>= minBalanceSamples above luma 20) and
    // neutral-patch search (luma 70..220): keep the unlifted processed thumbnail untouched (zero extra renders).
    if( unliftedProcessed.median > 0.0 && hasEnoughBalanceSamples && unliftedProcessed.p95 >= 70.0 )
        return 0.0;
    // Refuse to lift near-black lens-cap / dark-sensor noise frames that carry no real scene signal.
    // Require genuine visible detail: either p95 > 12 (broad non-noise signal) or p99 > 20 with visible
    // pixels (luma >= 12) so a dark noise frame (median=2, p95=9, p99=17, balanceSamples=0) is never lifted.
    if( unliftedProcessed.p95 <= 12.0
     && ( unliftedProcessed.p99 <= 20.0 || unliftedProcessed.visibleSamples < 32 ) )
        return 0.0;

    const double stopsFromMedian = ( unliftedProcessed.median >= 1.0 )
        ? ( log( 80.0 / unliftedProcessed.median ) / log( 2.0 ) )
        : maxLiftStops;
    const double stopsFromP95 = ( unliftedProcessed.p95 >= 2.0 )
        ? ( log( 180.0 / unliftedProcessed.p95 ) / log( 2.0 ) )
        : maxLiftStops;
    double lift = qMin( stopsFromMedian, stopsFromP95 );
    if( hasEnoughBalanceSamples )
    {
        // When neutral balance samples already exist and we are only lifting for patch luma, also respect p99.
        const double stopsFromP99 = ( unliftedProcessed.p99 >= 2.0 )
            ? ( log( 215.0 / unliftedProcessed.p99 ) / log( 2.0 ) )
            : maxLiftStops;
        lift = qMin( lift, stopsFromP99 );
    }
    lift = qBound( 0.0, lift, maxLiftStops );
    return ( lift >= 0.5 ) ? lift : 0.0;
}

bool lookAssistShouldAdoptLiftedColorAnalysis( const LookAssistStats &unliftedProcessed,
                                               const LookAssistStats &liftedProcessed,
                                               int minBalanceSamples )
{
    const int required = qMax( 1, minBalanceSamples );
    if( !( liftedProcessed.median > 0.0 ) || liftedProcessed.balanceSamples < required )
        return false;
    if( unliftedProcessed.balanceSamples < required )
        return true;
    return liftedProcessed.p95 >= 70.0 && liftedProcessed.p95 > unliftedProcessed.p95;
}

void lookAssistSetProcessedChromaStats( LookAssistStats *rawStats,
                                        bool processedRendered,
                                        const LookAssistStats &processedStats,
                                        int minVisibleSamples )
{
    if( !rawStats ) return;
    if( processedRendered && processedStats.visibleSamples >= qMax( 32, minVisibleSamples ) )
    {
        rawStats->processedGreenArtifactRatio = processedStats.greenArtifactRatio;
        rawStats->processedMagentaArtifactRatio = processedStats.magentaArtifactRatio;
    }
    else
    {
        rawStats->processedGreenArtifactRatio = 0.0;
        rawStats->processedMagentaArtifactRatio = 0.0;
    }
}

bool lookAssistIsFlatNoiseFloorThumbnail( LookAssistScene scene, const LookAssistStats &stats )
{
    return scene == LookAssistScene::Night
        && stats.median <= 34.0
        && stats.p05 <= 34.0
        && stats.p95 <= 34.0
        && stats.p99 <= 34.0
        && ( stats.p99 - stats.p05 ) <= 2.0;
}

int lookAssistExposureForTarget( double sourceValue, double targetValue, int fallback )
{
    if( sourceValue <= 1.0 || targetValue <= 1.0 ) return fallback;
    return (int)qRound( log( targetValue / sourceValue ) / log( 2.0 ) * 100.0 );
}

bool lookAssistHasNeutralBalanceSamples( const LookAssistStats &stats )
{
    return stats.balanceSamples >= 32
        && stats.balanceR > 0.0
        && stats.balanceG > 0.0
        && stats.balanceB > 0.0;
}

int lookAssistAutoTintCap( LookAssistScene scene, bool processedFloorLiftedBalance )
{
    (void)processedFloorLiftedBalance;
    if( scene == LookAssistScene::BrightSun ) return 8;
    return 22;
}

double lookAssistRawThumbnailWhiteCeiling8Bit( int rawBlack, int rawWhite, int bitDepth )
{
    if( rawBlack < 0 || rawWhite <= rawBlack || bitDepth < 8 || bitDepth > 16 )
        return 255.0;
    const double scale = static_cast<double>( 1 << ( 16 - bitDepth ) ) / 256.0;
    const double white8 = static_cast<double>( rawWhite ) * scale;
    const double black8 = static_cast<double>( rawBlack ) * scale;
    if( !std::isfinite( white8 ) || !std::isfinite( black8 ) || white8 <= black8 )
        return 255.0;
    // Require 15% linear headroom below the raw white level so clipped or near-clipped Bayer
    // highlights (where R==G==B fakes chroma==0 and slams the WB solver to 2300 K) are skipped.
    const double ceiling = black8 + ( white8 - black8 ) * 0.85;
    return qBound( 0.0, ceiling, 255.0 );
}

LookAssistAutoWhiteBalancePatch findLookAssistAutoWhiteBalancePatch(
        const unsigned char *rgb,
        int width,
        int height,
        int downscaleFactor,
        int rawWidth,
        int rawHeight,
        double maxChannelCeiling )
{
    LookAssistAutoWhiteBalancePatch best;
    if( !rgb
     || width <= 0
     || height <= 0
     || downscaleFactor <= 0
     || rawWidth <= 0
     || rawHeight <= 0 )
    {
        return best;
    }

    const int edgeMarginX = qMax( 1, width / 80 );
    const int edgeMarginY = qMax( 1, height / 80 );
    for( int y = edgeMarginY; y < height - edgeMarginY; ++y )
    {
        for( int x = edgeMarginX; x < width - edgeMarginX; ++x )
        {
            const size_t base = ( static_cast<size_t>( y ) * static_cast<size_t>( width ) + static_cast<size_t>( x ) ) * 3u;
            const int r = rgb[base + 0u];
            const int g = rgb[base + 1u];
            const int b = rgb[base + 2u];
            const int maxChannel = qMax( r, qMax( g, b ) );
            const int minChannel = qMin( r, qMin( g, b ) );
            if( maxChannelCeiling < 255.0 && static_cast<double>( maxChannel ) >= maxChannelCeiling ) continue;
            const double chroma = (double)( maxChannel - minChannel );
            const double luma = ( 54.0 * r + 183.0 * g + 19.0 * b ) / 256.0;
            if( luma < 70.0 || luma > 220.0 ) continue;
            if( chroma > qMax( 10.0, luma * 0.16 ) ) continue;

            const double greenAxis = (double)g - ( ( (double)r + (double)b ) * 0.5 );
            const double blueAmberAxis = (double)b - (double)r;
            if( greenAxis > 14.0 ) continue;
            if( fabs( blueAmberAxis ) > 30.0 ) continue;

            const double score =
                luma * 0.75
                - chroma * 1.6
                - qMax( 0.0, greenAxis ) * 2.8
                - fabs( blueAmberAxis ) * 0.4;
            if( !best.valid || score > best.score )
            {
                best.valid = true;
                best.thumbnailX = x;
                best.thumbnailY = y;
                best.rawX = qBound( 0, x * downscaleFactor + downscaleFactor / 2, rawWidth - 1 );
                best.rawY = qBound( 0, y * downscaleFactor + downscaleFactor / 2, rawHeight - 1 );
                best.downscaleFactor = downscaleFactor;
                best.luma = luma;
                best.chroma = chroma;
                best.greenAxis = greenAxis;
                best.blueAmberAxis = blueAmberAxis;
                best.score = score;
            }
        }
    }
    return best;
}

LookAssistAutoWhiteBalancePatch findLookAssistFluorescentWhiteBalancePatch(
        const unsigned char *rgb,
        int width,
        int height,
        int downscaleFactor,
        int rawWidth,
        int rawHeight )
{
    LookAssistAutoWhiteBalancePatch best;
    if( !rgb
     || width <= 0
     || height <= 0
     || downscaleFactor <= 0
     || rawWidth <= 0
     || rawHeight <= 0 )
    {
        return best;
    }

    const int edgeMarginX = qMax( 1, width / 80 );
    const int edgeMarginY = qMax( 1, height / 80 );
    for( int y = edgeMarginY; y < height - edgeMarginY; ++y )
    {
        for( int x = edgeMarginX; x < width - edgeMarginX; ++x )
        {
            const size_t base = ( static_cast<size_t>( y ) * static_cast<size_t>( width ) + static_cast<size_t>( x ) ) * 3u;
            const int r = rgb[base + 0u];
            const int g = rgb[base + 1u];
            const int b = rgb[base + 2u];
            const int maxChannel = qMax( r, qMax( g, b ) );
            const int minChannel = qMin( r, qMin( g, b ) );
            const double chroma = static_cast<double>( maxChannel - minChannel );
            const double luma = ( 54.0 * r + 183.0 * g + 19.0 * b ) / 256.0;
            if( luma < 65.0 || luma > 225.0 ) continue;
            if( chroma > qMax( 16.0, luma * 0.28 ) ) continue;

            const double greenAxis = static_cast<double>( g ) - ( ( static_cast<double>( r ) + static_cast<double>( b ) ) * 0.5 );
            const double blueAmberAxis = static_cast<double>( b ) - static_cast<double>( r );
            if( greenAxis < -6.0 || greenAxis > 42.0 ) continue;
            if( fabs( blueAmberAxis ) > 34.0 ) continue;

            const double score =
                luma * 0.75
                - fabs( blueAmberAxis ) * 1.2
                - fabs( greenAxis ) * 0.4
                - chroma * 0.6;
            if( !best.valid || score > best.score )
            {
                best.valid = true;
                best.thumbnailX = x;
                best.thumbnailY = y;
                best.rawX = qBound( 0, x * downscaleFactor + downscaleFactor / 2, rawWidth - 1 );
                best.rawY = qBound( 0, y * downscaleFactor + downscaleFactor / 2, rawHeight - 1 );
                best.downscaleFactor = downscaleFactor;
                best.luma = luma;
                best.chroma = chroma;
                best.greenAxis = greenAxis;
                best.blueAmberAxis = blueAmberAxis;
                best.score = score;
            }
        }
    }
    return best;
}

void lookAssistMapPatchToRawSolveCoords( int rawX,
                                         int rawY,
                                         int rawWidth,
                                         int rawHeight,
                                         bool rotated180,
                                         int *outRawX,
                                         int *outRawY,
                                         int downscaleFactor )
{
    int mappedX = rawX;
    int mappedY = rawY;
    if( rawWidth > 0 && rawHeight > 0 )
    {
        const int extentW = ( downscaleFactor > 1 && ( rawWidth / downscaleFactor ) > 0 )
            ? ( rawWidth / downscaleFactor ) * downscaleFactor
            : rawWidth;
        const int extentH = ( downscaleFactor > 1 && ( rawHeight / downscaleFactor ) > 0 )
            ? ( rawHeight / downscaleFactor ) * downscaleFactor
            : rawHeight;
        mappedX = qBound( 0, rawX, extentW - 1 );
        mappedY = qBound( 0, rawY, extentH - 1 );
        if( rotated180 )
        {
            mappedX = extentW - 1 - mappedX;
            mappedY = extentH - 1 - mappedY;
        }
        mappedX = qBound( 0, mappedX, rawWidth - 1 );
        mappedY = qBound( 0, mappedY, rawHeight - 1 );
    }
    if( outRawX ) *outRawX = mappedX;
    if( outRawY ) *outRawY = mappedY;
}

bool lookAssistDaylightPatchIsNeutralEnough( const LookAssistAutoWhiteBalancePatch &patch )
{
    return patch.valid
        && patch.chroma <= qMax( 10.0, patch.luma * 0.09 )
        && fabs( patch.blueAmberAxis ) <= 20.0;
}

bool lookAssistAutoWhiteBalanceSolutionIsStable(
        const LookAssistAutoWhiteBalancePatch &patch,
        int baseTemperature,
        int baseTint,
        int candidateTemperature,
        int candidateTint,
        bool daylightSolve )
{
    if( !patch.valid ) return false;
    // A daylight solve skips the swing rejection below, so it must come from a patch that can be
    // neutral under daylight, not a pale-blue sky / water surface.
    if( daylightSolve && !lookAssistDaylightPatchIsNeutralEnough( patch ) ) return false;

    const int temperatureDelta = candidateTemperature - baseTemperature;
    const int tintDelta = candidateTint - baseTint;
    const bool extremeGreenCorrection =
        candidateTint <= -34
        && temperatureDelta <= -1200
        && patch.luma >= 205.0
        && patch.chroma >= 12.0
        && fabs( patch.blueAmberAxis ) >= 14.0;
    if( extremeGreenCorrection )
    {
        return false;
    }

    const bool hardGreenClampFromBrightNeutralPatch =
        candidateTint <= -34
        && patch.luma >= 210.0
        && patch.chroma <= 6.0
        && qAbs( temperatureDelta ) <= 1000;
    if( hardGreenClampFromBrightNeutralPatch )
    {
        return false;
    }

    const bool hardGreenClampFromLowChromaMidtonePatch =
        candidateTint <= -34
        && patch.luma >= 70.0
        && patch.luma <= 160.0
        && patch.chroma <= 8.0
        && qAbs( temperatureDelta ) <= 1200;
    if( hardGreenClampFromLowChromaMidtonePatch )
    {
        return false;
    }

    // A large two-axis move off a bright, slightly coloured patch is distrusted -- except for a
    // daylight solve from the rendered picture, which is clamped into the daylight bounds instead.
    // Here the rule was a coin flip on the thumbnail's brightness: the daylight fixture's patch
    // (chroma 12-13, luma 199.97 -> 208.9 with the exposure normalisation) sat on its edge and the
    // same correct solution (9990 K / tint -35, deck chroma 4.8) was accepted or rejected.
    const bool implausibleDualAxisSwing =
        !daylightSolve
        && fabs( static_cast<double>( tintDelta ) ) >= 34.0
        && qAbs( temperatureDelta ) >= 1800
        && patch.chroma >= 12.0
        && patch.luma >= 200.0;
    return !implausibleDualAxisSwing;
}

double lookAssistAutoWhiteBalanceDampingFactor(
        const LookAssistAutoWhiteBalancePatch &patch,
        int baseTemperature,
        int baseTint,
        int candidateTemperature,
        int candidateTint,
        LookAssistScene scene )
{
    if( !patch.valid ) return 1.0;

    const int temperatureDelta = candidateTemperature - baseTemperature;
    const int tintDelta = candidateTint - baseTint;
    double factor = 1.0;

    if( patch.chroma >= 14.0 && qAbs( temperatureDelta ) >= 900 )
    {
        factor = qMin( factor, 0.70 );
    }
    if( patch.chroma >= 10.0 && qAbs( temperatureDelta ) >= 1200 )
    {
        factor = qMin( factor, 0.65 );
    }
    if( patch.chroma >= 10.0 && qAbs( tintDelta ) >= 24 )
    {
        factor = qMin( factor, 0.75 );
    }
    if( scene == LookAssistScene::Night
     && patch.luma < 150.0
     && qAbs( temperatureDelta ) >= 1000 )
    {
        factor = qMin( factor, 0.70 );
    }
    return factor;
}

double lookAssistBalanceScore( const LookAssistStats &rendered )
{
    const double greenAxis =
        rendered.balanceG - ( ( rendered.balanceR + rendered.balanceB ) * 0.5 );
    const double blueAmberAxis = rendered.balanceB - rendered.balanceR;
    const double visibleGreenAxis =
        rendered.visibleMeanG - ( ( rendered.visibleMeanR + rendered.visibleMeanB ) * 0.5 );
    return fabs( greenAxis )
        + ( fabs( blueAmberAxis ) * 0.5 )
        + ( fabs( visibleGreenAxis ) * 0.7 )
        + ( rendered.greenArtifactRatio * 700.0 )
        + ( qMax( 0.0, rendered.greenArtifactMeanAxis - 22.0 ) * 0.7 );
}

// The tail of the decision: the final temperature / tint, clamped into the control range and the scene's
// window, and the preset rewritten to describe exactly what is applied.
static void lookAssistFinalizeWhiteBalance( const LookAssistWhiteBalanceRequest &request,
                                            LookAssistPreset *preset,
                                            LookAssistWhiteBalanceResolution *out )
{
    int temperature = qBound( request.minTemperature, request.baseTemperature + preset->temperatureDelta, request.maxTemperature );
    int tint = qBound( request.minTint, request.baseTint + preset->tintDelta, request.maxTint );
    lookAssistClampWhiteBalance( lookAssistWhiteBalanceBounds( *request.stats, request.scene ), &temperature, &tint );
    preset->temperatureDelta = temperature - request.baseTemperature;
    preset->tintDelta = tint - request.baseTint;
    out->temperature = temperature;
    out->tint = tint;
}

// ---- Render-based daylight refinement ------------------------------------------------------------------
//
// Corroborated daylight, no trusted neutral patch. Why not simply neutralise the rendered picture's
// median? It includes blue water and sky: on the tracked fixtures the picture median reaches B-R ~ 0 near
// 10000 K while the concrete deck (the surface that is actually neutral) is then yellow (CIELAB chroma 10.8,
// against 3.8 at the deck-neutral 6500 K / tint -35). The shared neutral-patch solver IS self-consistent with
// the render of the state it runs in, so the refinement reuses it: the patch search needs neutral samples
// (>= 1 % of the picture), which a picture rendered at a white balance far from the scene's has none of
// (that is the whole reason no patch was found). So step the RENDERED picture until it has neutral samples,
// run the same patch search + solver + stability guard on it, and VERIFY by rendering at the solution.
//
// What the guards judge is what the SURFACE IS, never how it looks after we have re-balanced: a surface
// that is neutral only because the walk stepped the white balance until it was (a pale-blue sky / water
// surface walked to grey is the textbook case) must not be believed. So a candidate surface is identified by
// its pixel region (the thumbnail geometry is the same in every render) and must pass the near-neutral /
// not-blue-locus guard on the BASE picture, rendered at the unstepped as-shot prior, too: a surface that is
// blue-locus at base is never acquired, however neutral it looks after stepping. The verification measures
// that SAME surface at the solution, not the best patch anywhere. When nothing is acquired the caller falls
// back to MASTER's balance (resolveLookAssistWhiteBalance); the probes only ever steer the search.
static const int    kRefineMaxProbes           = 7;      // probe renders after the start picture
static const double kRefineDeadBand            = 2.0;    // |axis| below this is neutral enough
static const double kRefineMinImprovement      = 0.25;   // score points a probe must gain to count
static const double kRefineInitialMiredSlope   = 0.8;    // blue-amber axis units per mired
static const double kRefineInitialTintSlope    = -0.3;   // green axis units per receipt tint unit
static const double kRefineMaxMiredStep        = 40.0;
static const double kRefineMaxTintStep         = 12.0;
static const double kRefineVerifyChromaSlack   = 0.75;   // the deck at the result may be this much more cast than where found

static double lookAssistMired( int kelvin ) { return 1.0e6 / (double)qMax( 1, kelvin ); }
static int lookAssistKelvinFromMired( double mired ) { return qRound( 1.0e6 / qMax( 1.0, mired ) ); }

static bool lookAssistPictureHasNeutralSamples( const LookAssistRenderedPicture &picture )
{
    if( !std::isfinite( picture.stats.median ) || picture.stats.median <= 0.0
     || picture.width <= 0 || picture.height <= 0 )
        return false;
    const int64_t totalPixels = static_cast<int64_t>( picture.width ) * static_cast<int64_t>( picture.height );
    return picture.rgb.size() >= static_cast<size_t>( totalPixels ) * 3u
        && static_cast<int64_t>( picture.stats.balanceSamples ) >= qMax<int64_t>( 32, totalPixels / 100 );
}

// The surface at pixel (x, y) of a rendered picture, measured exactly as the patch search measures a pixel
// (luma, chroma = max - min, blue-amber, green axis; the thumbnail is already an area average of the frame).
// This is how a surface found in a STEPPED picture is looked at again in the base picture and in the
// verification picture: the thumbnail geometry is identical in every render, so the pixel is the same surface.
static LookAssistAutoWhiteBalancePatch lookAssistSurfaceAt( const LookAssistRenderedPicture &picture, int x, int y )
{
    LookAssistAutoWhiteBalancePatch surface;
    if( picture.width <= 0 || picture.height <= 0
     || picture.rgb.size() < (size_t)picture.width * (size_t)picture.height * 3u
     || x < 0 || y < 0 || x >= picture.width || y >= picture.height )
        return surface;
    const unsigned char *p = &picture.rgb[( (size_t)y * (size_t)picture.width + (size_t)x ) * 3u];
    const double r = p[0];
    const double g = p[1];
    const double b = p[2];
    surface.valid = true;
    surface.thumbnailX = x;
    surface.thumbnailY = y;
    surface.luma = ( 54.0 * r + 183.0 * g + 19.0 * b ) / 256.0;
    surface.chroma = qMax( r, qMax( g, b ) ) - qMin( r, qMin( g, b ) );
    surface.greenAxis = g - ( r + b ) * 0.5;
    surface.blueAmberAxis = b - r;
    return surface;
}

// Same thumbnail geometry: pixel (x, y) is the same surface in both pictures.
static bool lookAssistSamePictureGeometry( const LookAssistRenderedPicture &a, const LookAssistRenderedPicture &b )
{
    return a.width > 0 && a.width == b.width && a.height == b.height && a.downscaleFactor == b.downscaleFactor
        && a.rgb.size() >= (size_t)a.width * (size_t)a.height * 3u
        && b.rgb.size() >= (size_t)b.width * (size_t)b.height * 3u;
}

static void refineDaylightFromRenderedPicture( const LookAssistWhiteBalanceRequest &request,
                                               const LookAssistWhiteBalanceSolveFn &solve,
                                               LookAssistPreset *preset,
                                               LookAssistWhiteBalanceResolution *out )
{
    const LookAssistStats &stats = *request.stats;
    LookAssistWhiteBalanceBounds window = lookAssistWhiteBalanceBounds( stats, request.scene );
    window.minTemperature = qMax( window.minTemperature, request.minTemperature );
    window.maxTemperature = qMin( window.maxTemperature, request.maxTemperature );
    window.minTint = qMax( window.minTint, request.minTint );
    window.maxTint = qMin( window.maxTint, request.maxTint );
    if( window.minTemperature > window.maxTemperature || window.minTint > window.maxTint ) return;

    // the planned exposure every picture is rendered at
    const double exposureStops = ( request.analysisExposure != LookAssistWhiteBalanceRequest::kLookAssistNoAnalysisExposure
                                   ? request.analysisExposure : preset->exposure ) / 100.0;
    const int startTemperature = qBound( window.minTemperature, request.baseTemperature + preset->temperatureDelta, window.maxTemperature );
    const int startTint = qBound( window.minTint, request.baseTint + preset->tintDelta, window.maxTint );

    struct Point
    {
        int temperature = 0;
        int tint = 0;
        double score = 0.0;
        double blueAmber = 0.0;
        double green = 0.0;
    };
    auto pointOf = []( int temperature, int tint, const LookAssistStats &s ) -> Point
    {
        Point p;
        p.temperature = temperature;
        p.tint = tint;
        p.score = lookAssistBalanceScore( s );
        p.blueAmber = s.balanceB - s.balanceR;
        p.green = s.balanceG - ( ( s.balanceR + s.balanceB ) * 0.5 );
        return p;
    };

    LookAssistRenderedPicture picture;   // the picture currently held, rendered at (pictureTemperature, pictureTint)
    if( !request.renderBalance( exposureStops, startTemperature, startTint, &picture ) || picture.stats.median <= 0.0 ) return;
    out->refineAttempted = true;
    out->refineRenders = 1;
    out->refineStartTemperature = startTemperature;
    out->refineStartTint = startTint;

    // The BASE picture: the unstepped render at the as-shot prior. Every candidate surface is judged here too.
    const LookAssistRenderedPicture basePicture = picture;
    bool refusedAtBase = false;   // the best surface of a stepped picture is not neutral-enough AT BASE: stop walking

    const Point start = pointOf( startTemperature, startTint, picture.stats );
    Point best = start;       // best score seen (steers the probe steps; never an answer by itself)
    out->refineStartScore = start.score;
    out->refineScore = start.score;
    out->refineBlueAmber = start.blueAmber;
    out->refineGreen = start.green;

    // The held picture has neutral samples: search it for the patch, solve, guard, and verify by rendering
    // at the solution.
    auto acquirePatch = [&]() -> bool
    {
        if( !solve || request.rawWidth <= 0 || request.rawHeight <= 0 || !lookAssistPictureHasNeutralSamples( picture ) )
            return false;
        const LookAssistAutoWhiteBalancePatch patch = findLookAssistAutoWhiteBalancePatch(
            picture.rgb.data(), picture.width, picture.height, picture.downscaleFactor,
            request.rawWidth, request.rawHeight );
        if( !patch.valid || !lookAssistDaylightPatchIsNeutralEnough( patch ) ) return false;

        // What the surface IS: the same pixels in the unstepped base picture must be near-neutral and off the
        // blue sky / water locus as well. A surface that only looks neutral after the walk is never acquired.
        if( !lookAssistSamePictureGeometry( basePicture, picture ) ) { refusedAtBase = true; return false; }
        const LookAssistAutoWhiteBalancePatch baseSurface = lookAssistSurfaceAt( basePicture, patch.thumbnailX, patch.thumbnailY );
        out->refineBaseSurfaceChroma = baseSurface.chroma;
        out->refineBaseSurfaceBlueAmber = baseSurface.blueAmberAxis;
        if( !lookAssistDaylightPatchIsNeutralEnough( baseSurface ) ) { refusedAtBase = true; out->refineRefusedAtBase = true; return false; }
        const LookAssistAutoWhiteBalancePatch foundSurface = lookAssistSurfaceAt( picture, patch.thumbnailX, patch.thumbnailY );

        int solvedTemperature = request.baseTemperature;
        int solvedTint = request.baseTint;
        int solveRawX = patch.rawX;
        int solveRawY = patch.rawY;
        lookAssistMapPatchToRawSolveCoords( patch.rawX, patch.rawY, request.rawWidth, request.rawHeight,
                                            request.rotated180, &solveRawX, &solveRawY, patch.downscaleFactor );
        solve( solveRawX, solveRawY, &solvedTemperature, &solvedTint );
        if( solvedTemperature == kLookAssistWhiteBalanceRejectedTemp ) return false;
        solvedTemperature = qBound( request.minTemperature, solvedTemperature, request.maxTemperature );
        solvedTint = qBound( request.minTint, solvedTint, request.maxTint );
        solvedTint = qBound( -35, solvedTint, 18 );   // the solver's own rails, unchanged
        out->candidateTemperature = solvedTemperature;
        out->candidateTint = solvedTint;
        if( !lookAssistAutoWhiteBalanceSolutionIsStable( patch, request.baseTemperature, request.baseTint,
                                                         solvedTemperature, solvedTint, true ) )
            return false;
        solvedTemperature = qBound( window.minTemperature, solvedTemperature, window.maxTemperature );
        solvedTint = qBound( window.minTint, solvedTint, window.maxTint );

        LookAssistRenderedPicture verify;
        if( !request.renderBalance( exposureStops, solvedTemperature, solvedTint, &verify ) ) return false;
        ++out->refineRenders;
        // Verify the SAME acquired surface at the solution (not the best patch anywhere): it must be
        // near-neutral there and no more cast than where it was found.
        if( !lookAssistSamePictureGeometry( picture, verify ) ) return false;
        const LookAssistAutoWhiteBalancePatch solutionSurface = lookAssistSurfaceAt( verify, patch.thumbnailX, patch.thumbnailY );
        out->refineStartPatchChroma = foundSurface.chroma;
        out->refineFinalPatchChroma = solutionSurface.valid ? solutionSurface.chroma : 0.0;
        if( !solutionSurface.valid
         || !lookAssistDaylightPatchIsNeutralEnough( solutionSurface )
         || solutionSurface.chroma > foundSurface.chroma + kRefineVerifyChromaSlack )
            return false;

        out->autoValid = true;
        out->refined = true;
        out->refinePatchAcquired = true;
        out->source = QStringLiteral("rendered-neutral-patch");
        out->decision = QStringLiteral("accepted");
        out->damping = 1.0;
        out->solvedTemperature = solvedTemperature;
        out->solvedTint = solvedTint;
        out->refineScore = lookAssistBalanceScore( verify.stats );
        out->refineBlueAmber = verify.stats.balanceB - verify.stats.balanceR;
        out->refineGreen = verify.stats.balanceG - ( ( verify.stats.balanceR + verify.stats.balanceB ) * 0.5 );
        preset->temperatureDelta = solvedTemperature - request.baseTemperature;
        preset->tintDelta = solvedTint - request.baseTint;
        return true;
    };

    double miredSlope = kRefineInitialMiredSlope;
    double tintSlope = kRefineInitialTintSlope;
    double damp = 1.0;
    int failures = 0;
    for( int probes = 0;; ++probes )
    {
        if( acquirePatch() ) return;
        if( refusedAtBase || probes >= kRefineMaxProbes ) break;   // a surface refused at base stays refused: stop rendering

        const bool moveTemperature = fabs( best.blueAmber ) >= kRefineDeadBand;
        const bool moveTint = fabs( best.green ) >= kRefineDeadBand;
        if( !moveTemperature && !moveTint ) break;
        const double dMired = moveTemperature
            ? qBound( -kRefineMaxMiredStep, ( -best.blueAmber / miredSlope ) * damp, kRefineMaxMiredStep )
            : 0.0;
        const double dTint = moveTint
            ? qBound( -kRefineMaxTintStep, ( -best.green / tintSlope ) * damp, kRefineMaxTintStep )
            : 0.0;
        const int nextTemperature = qBound( window.minTemperature,
                                            lookAssistKelvinFromMired( lookAssistMired( best.temperature ) + dMired ),
                                            window.maxTemperature );
        const int nextTint = qBound( window.minTint, best.tint + qRound( dTint ), window.maxTint );
        if( nextTemperature == best.temperature && nextTint == best.tint ) break;

        LookAssistRenderedPicture next;
        if( !request.renderBalance( exposureStops, nextTemperature, nextTint, &next ) || next.stats.median <= 0.0 ) break;
        ++out->refineRenders;
        const Point candidate = pointOf( nextTemperature, nextTint, next.stats );
        picture = std::move( next );

        // The measurement is information whether or not the probe is kept: refit the slopes from it.
        const double dMiredSeen = lookAssistMired( nextTemperature ) - lookAssistMired( best.temperature );
        if( fabs( dMiredSeen ) >= 3.0 )
        {
            const double seen = ( candidate.blueAmber - best.blueAmber ) / dMiredSeen;
            if( seen > 0.1 && seen < 6.0 ) miredSlope = seen;
        }
        const int dTintSeen = nextTint - best.tint;
        if( qAbs( dTintSeen ) >= 2 )
        {
            const double seen = ( candidate.green - best.green ) / (double)dTintSeen;
            if( seen < -0.03 && seen > -3.0 ) tintSlope = seen;
        }

        if( candidate.score < best.score - kRefineMinImprovement )
        {
            best = candidate;
            failures = 0;
        }
        else
        {
            damp *= 0.5;
            ++failures;
        }
        if( failures >= 3 ) break;
    }
    // No verified surface along the walk: nothing is acquired and the caller applies MASTER's balance. The
    // probes steered the search only; none of them is an answer.
}

// ---- Render-based indoor-tungsten refinement ----------------------------------------------------------
//
// Indoor warm-tungsten / warm-LED rooms shot with a daylight/cool camera WB (typically 6000 K) render true
// white surfaces deeply amber (R > G > B, B-R ~ -95..-150, chroma 50-75 % of luma). Both the 20 % chroma
// balance-sample gate and the 16 % / |B-R| <= 30 neutral-patch search find zero neutral samples at 6000 K.
// Mirroring refineDaylightFromRenderedPicture, this refinement renders the display-level picture at the
// planned Look Assist exposure (preset->exposure / 100.0 + 1.2):
//   1. Render 1 (base WB): must be neutral-starved (< 1 % neutral samples) and broadly dominated by illuminated
//      Planckian warm-locus pixels (R > G > B, B-R <= -25, low green-axis offset) with negligible cool-blue,
//      purple/magenta neon (B > G + 12), or green-dominant foliage/neon (G > R + 6).
//   2. Render 2 (adaptive tungsten probe estimated from base warm-locus B-R, with at most 1 fallback probe):
//      must unlock broad room neutrality (>= 4 % of pixels and >= 4x base) and yield a neutral patch whose
//      EXACT pixel in Render 1 lay on the Planckian warm locus.
//   3. Solve via the camera-calibrated raw WB solver (with 180-degree coordinate unflip when rotated180 is set)
//      and verify at (solvedTemperature, solvedTint). If raw solve() returns an out-of-range/degenerate answer
//      on dark Dual-ISO RAW or fails verification, fall back to at most 2 direct rendered-picture mired/tint
//      convergence steps on the acquired display-level surface, then validate with the exact same strict
//      whole-room + surface verification aligned with lookAssistPostAppliedBalanceIsVerifiedNeutral.
static const int    kTungstenMinBaseTemperature       = 4600;
static const int    kTungstenMinTemperature           = 2200;
static const int    kTungstenMaxTemperature           = 4800;
static const int    kTungstenRawSolveMinTemperature   = 2100;
static const int    kTungstenRawSolveMaxTemperature   = 5200;
static const int    kTungstenMinTint                  = -28;
static const int    kTungstenMaxTint                  = 60;
static const int    kTungstenRawSolveMinTint          = -35;
static const int    kTungstenRawSolveMaxTint          = 60;
static const int    kTungstenMinCoolingDelta          = 400;
static const int    kTungstenProbeMinTemperature      = 2300;
static const int    kTungstenProbeMaxTemperature      = 4200;
static const int    kTungstenFallbackLowTemperature   = 2900;
static const int    kTungstenFallbackHighTemperature  = 3600;
static const int    kTungstenFallbackMaxSteps         = 3;
static const double kTungstenFallbackMaxMiredStep     = 35.0;
static const double kTungstenFallbackMaxTintStep      = 22.0;
static const double kTungstenDisplayExposureOffset    = 1.2;
static const double kTungstenMinWarmLocusFraction     = 0.08;
static const double kTungstenDarkLiftedMinWarmLocusFraction = 0.05;
static const double kTungstenMaxCoolFraction          = 0.03;
static const double kTungstenMaxCornerLampCoolFraction = 0.06;
static const double kTungstenMinWarmToCoolRatio       = 1.8;
static const double kTungstenMaxPurpleNeonFraction    = 0.015;
static const double kTungstenMaxGreenDominantFraction = 0.08;
static const double kTungstenMaxVerifyWarmFraction    = 0.50;
static const double kTungstenMaxVerifyWarmRatio       = 0.85;
static const double kTungstenStrongGainWarmFraction   = 0.45;

bool lookAssistIsTungstenRefineCandidate( const LookAssistStats &stats,
                                          LookAssistScene scene,
                                          int baseTemperature )
{
    return ( scene == LookAssistScene::Night || scene == LookAssistScene::ArtificialLights )
        && !lookAssistIsDaylightScene( stats, scene )
        && baseTemperature >= kTungstenMinBaseTemperature;
}

static bool lookAssistPixelIsWarmLocus( double r, double g, double b, double *outBlueAmber = nullptr )
{
    const double luma = ( 54.0 * r + 183.0 * g + 19.0 * b ) / 256.0;
    const double ba = b - r;
    const double ga = g - ( r + b ) * 0.5;
    if( outBlueAmber ) *outBlueAmber = ba;
    return luma >= 70.0 && luma <= 220.0
        && r > g && g > b
        && ba <= -25.0
        && fabs( ga ) <= qMax( 18.0, ( r - b ) * 0.35 );
}

static double lookAssistWarmLocusFraction( const LookAssistRenderedPicture &picture )
{
    if( picture.width <= 0 || picture.height <= 0 ) return 1.0;
    const size_t totalPixels = static_cast<size_t>( picture.width ) * static_cast<size_t>( picture.height );
    if( totalPixels == 0 || picture.rgb.size() / 3u < totalPixels ) return 1.0;
    const unsigned char *rgb = picture.rgb.data();
    size_t warmCount = 0;
    for( size_t i = 0; i < totalPixels; ++i )
    {
        if( lookAssistPixelIsWarmLocus( rgb[i * 3u + 0u], rgb[i * 3u + 1u], rgb[i * 3u + 2u] ) )
            ++warmCount;
    }
    return static_cast<double>( warmCount ) / static_cast<double>( totalPixels );
}

static double lookAssistCoolFraction( const LookAssistRenderedPicture &picture )
{
    if( picture.width <= 0 || picture.height <= 0 ) return 1.0;
    const size_t totalPixels = static_cast<size_t>( picture.width ) * static_cast<size_t>( picture.height );
    if( totalPixels == 0 || picture.rgb.size() / 3u < totalPixels ) return 1.0;
    const unsigned char *rgb = picture.rgb.data();
    size_t coolCount = 0;
    for( size_t i = 0; i < totalPixels; ++i )
    {
        const double r = rgb[i * 3u + 0u];
        const double g = rgb[i * 3u + 1u];
        const double b = rgb[i * 3u + 2u];
        const double luma = ( 54.0 * r + 183.0 * g + 19.0 * b ) / 256.0;
        if( luma >= 20.0 && luma <= 230.0 && ( b - r ) >= 20.0 && b >= g )
            ++coolCount;
    }
    return static_cast<double>( coolCount ) / static_cast<double>( totalPixels );
}

bool lookAssistManualDaytimeCandidate( const LookAssistStats &raw, int captureHour )
{
    // At f/1 the metered exposure is already at least EV 8. The second ISO
    // is for recovery, not a measurement of the ambient light.
    return captureHour >= 8 && captureHour < 17
        && !raw.hasSceneEv100 && raw.hasSceneEv100Bound && raw.sceneEv100Bound >= 8.0
        && raw.sceneRecoveryStops >= 2.0 && lookAssistIsFlatFloorRawThumbnail( raw )
        && ( !raw.hasAsShotWb || raw.asShotTemperature >= 4800 )
        && raw.processedGreenArtifactRatio < 0.12 && raw.processedMagentaArtifactRatio < 0.03;
}

bool hasRecoverableFloorSignal( const LookAssistStats &raw, const LookAssistStats &meter )
{
    return lookAssistIsFlatNoiseFloorThumbnail( LookAssistScene::Night, raw )
        && lookAssistIsFlatFloorRawThumbnail( raw ) && raw.sceneRecoveryStops >= 2.0
        && raw.clipHigh <= 0.002 && meter.median == 0.0
        && meter.p95 > 0.0 && meter.p99 >= meter.p95 && meter.p99 <= 12.0
        && meter.aboveVideoWhite <= 0.002;
}

bool lookAssistDaytimeMixedLight( const LookAssistStats &raw, const LookAssistStats &meter,
                                  const LookAssistRenderedPicture &picture )
{
    const auto &shown = picture.stats;
    return hasRecoverableFloorSignal( raw, meter ) && raw.processedGreenArtifactRatio < 0.04
        && shown.visibleSamples >= 32 && shown.median >= 8.0 && shown.p95 >= 40.0
        && shown.p95 > shown.p05
        && shown.greenArtifactRatio < 0.04 && shown.magentaArtifactRatio < 0.03
        && lookAssistWarmLocusFraction( picture ) < kTungstenMinWarmLocusFraction;
}

LookAssistScene lookAssistResolveNightWithDaylightPatch(
    LookAssistStats &raw, const LookAssistStats &meter,
    const LookAssistWhiteBalanceResolution &wb, const LookAssistStats &post )
{
    // Grass and reflected foliage can dominate an outdoor frame. Distinguish
    // that from a green illuminant using agreement across the neutral pixels.
    const double neutralGreen = post.balanceG - ( post.balanceR + post.balanceB ) * 0.5;
    const bool neutralDaylight = post.visibleSamples >= 32
                              && post.balanceSamples >= post.visibleSamples / 4
                              && std::abs( neutralGreen ) <= 4.0
                              && std::abs( post.balanceB - post.balanceR ) <= 8.0
                              && ( raw.processedGreenArtifactRatio < 0.04
                                   || std::abs( post.visibleMeanG - ( post.visibleMeanR + post.visibleMeanB ) * 0.5 ) < 8.0 );
    const bool confirmed = lookAssistExposureBoundExcludesNight( raw ) && meter.median > 1.0
        && wb.autoValid && wb.source == QStringLiteral("processed-neutral-patch")
        && wb.decision == QStringLiteral("accepted") && wb.candidateTemperature >= 4900
        && wb.temperature >= 4900 && !wb.tungstenRefined
        && post.balanceSamples >= 32 && post.median >= 40.0 && post.p95 >= 70.0
        && ( ( post.greenArtifactRatio < 0.04 && raw.processedGreenArtifactRatio < 0.04 )
             || ( neutralDaylight && raw.processedGreenArtifactRatio < 0.12 ) )
        && post.magentaArtifactRatio < 0.03;
    if( !confirmed ) return LookAssistScene::Night;
    raw.manualLensDaylightEvidence = true;
    return classifyLookAssistScene( raw );
}

static double lookAssistSurfaceCast( const LookAssistAutoWhiteBalancePatch &surface );

static void refineTungstenFromRenderedPicture( const LookAssistWhiteBalanceRequest &request,
                                               const LookAssistWhiteBalanceSolveFn &solve,
                                               LookAssistPreset *preset,
                                               LookAssistWhiteBalanceResolution *out,
                                               bool allowResidualAmberStart = false )
{
    if( !request.stats || !preset || !out || !request.renderTungstenBalance || !solve
     || request.rawWidth <= 0 || request.rawHeight <= 0 )
        return;

    const LookAssistStats &stats = *request.stats;
    LookAssistWhiteBalanceBounds window = lookAssistWhiteBalanceBounds( stats, request.scene );
    window.minTemperature = qMax( window.minTemperature, request.minTemperature );
    window.maxTemperature = qMin( window.maxTemperature, request.maxTemperature );
    window.minTint = qMax( window.minTint, request.minTint );
    window.maxTint = qMin( window.maxTint, request.maxTint );
    const int tungstenMinTemp = qMax( window.minTemperature, kTungstenMinTemperature );
    const int tungstenMaxTemp = qMin( window.maxTemperature, kTungstenMaxTemperature );
    const int tungstenMinTint = qMax( window.minTint, kTungstenMinTint );
    const int tungstenMaxTint = qMin( window.maxTint, kTungstenMaxTint );
    if( tungstenMinTemp > tungstenMaxTemp || tungstenMinTint > tungstenMaxTint ) return;

    const int startTemperature = qBound( window.minTemperature, request.baseTemperature + preset->temperatureDelta, window.maxTemperature );
    const int startTint = qBound( window.minTint, request.baseTint + preset->tintDelta, window.maxTint );
    const int effectiveBaseTemperature = qBound( window.minTemperature, request.baseTemperature, window.maxTemperature );
    if( effectiveBaseTemperature < kTungstenMinBaseTemperature
     || startTemperature < kTungstenMinBaseTemperature
     || tungstenMinTemp > effectiveBaseTemperature - kTungstenMinCoolingDelta )
        return;

    // Match the live display exposure mapping (receipt_grade::exposureStops: slider / 100.0 + 1.2) on DISPLAY_LEVELS.
    const double displayExposureStops = preset->exposure / 100.0 + kTungstenDisplayExposureOffset;
    double refineExposureStops = displayExposureStops;

    out->tungstenRefineAttempted = true;
    out->tungstenRefineReason = QStringLiteral("render-failed");

    LookAssistRenderedPicture basePicture;
    if( !request.renderTungstenBalance( refineExposureStops, startTemperature, startTint, &basePicture )
     || basePicture.width <= 0 || basePicture.height <= 0
     || basePicture.rgb.size() < static_cast<size_t>( basePicture.width ) * static_cast<size_t>( basePicture.height ) * 3u
     || !std::isfinite( basePicture.stats.median ) || basePicture.stats.median <= 0.0 )
    {
        return;
    }
    ++out->tungstenRefineRenders;
    out->tungstenRefineBaseSamples = basePicture.stats.balanceSamples;

    const bool baseHadNeutralSamples = lookAssistPictureHasNeutralSamples( basePicture );
    const double baseResidualBlueAmber =
        ( baseHadNeutralSamples && std::isfinite( basePicture.stats.balanceR ) && std::isfinite( basePicture.stats.balanceB ) )
        ? ( basePicture.stats.balanceB - basePicture.stats.balanceR )
        : 0.0;
    const bool mildWarmIndoorBaseCandidate = !request.solvedOnProcessedPicture
                                          && baseHadNeutralSamples
                                          && baseResidualBlueAmber <= -8.0
                                          && lookAssistWarmLocusFraction( basePicture ) >= 0.06;
    const bool residualAmberBaseQualified =
        ( allowResidualAmberStart && baseHadNeutralSamples && baseResidualBlueAmber <= -15.0 )
        || mildWarmIndoorBaseCandidate;

    // Only neutral-starved scenes at base WB qualify (or scenes that still carry an amber cast
    // bal_ba <= -15 after a patch solve, or non-processed indoor scenes with bal_ba <= -8 and >= 6 % warm locus).
    if( baseHadNeutralSamples && !residualAmberBaseQualified )
    {
        out->tungstenRefineReason = QStringLiteral("already-neutral-at-base");
        return;
    }

    size_t totalPixels = static_cast<size_t>( basePicture.width ) * static_cast<size_t>( basePicture.height );
    size_t warmLocusCount = 0;
    size_t darkWarmLocusCount = 0;
    size_t coolCount = 0;
    size_t purpleNeonCount = 0;
    size_t greenDominantCount = 0;
    size_t quadPixels[4] = { 0, 0, 0, 0 };
    size_t quadWarmCount[4] = { 0, 0, 0, 0 };
    double warmBlueAmberSum = 0.0;
    std::vector<double> warmRGRatios;
    std::vector<double> warmBrightRBRatios;
    std::vector<double> brightWarmRGRatios;
    std::vector<double> brightWarmRBRatios;
    auto scanBasePicture = [&]()
    {
        totalPixels = static_cast<size_t>( basePicture.width ) * static_cast<size_t>( basePicture.height );
        warmLocusCount = 0;
        darkWarmLocusCount = 0;
        coolCount = 0;
        purpleNeonCount = 0;
        greenDominantCount = 0;
        for( int q = 0; q < 4; ++q ) { quadPixels[q] = 0; quadWarmCount[q] = 0; }
        warmBlueAmberSum = 0.0;
        warmRGRatios.clear();
        warmBrightRBRatios.clear();
        brightWarmRGRatios.clear();
        brightWarmRBRatios.clear();
        warmRGRatios.reserve( totalPixels / 4u + 64u );
        warmBrightRBRatios.reserve( totalPixels / 4u + 64u );
        brightWarmRGRatios.reserve( totalPixels / 4u + 64u );
        brightWarmRBRatios.reserve( totalPixels / 4u + 64u );
        const int halfW = qMax( 1, basePicture.width / 2 );
        const int halfH = qMax( 1, basePicture.height / 2 );
        const unsigned char *baseRgb = basePicture.rgb.data();
        for( int y = 0; y < basePicture.height; ++y )
        {
            const int qy = ( y >= halfH ) ? 2 : 0;
            for( int x = 0; x < basePicture.width; ++x )
            {
                const int quad = qy + ( ( x >= halfW ) ? 1 : 0 );
                ++quadPixels[quad];
                const size_t i = static_cast<size_t>( y ) * static_cast<size_t>( basePicture.width ) + static_cast<size_t>( x );
                const double r = baseRgb[i * 3u + 0u];
                const double g = baseRgb[i * 3u + 1u];
                const double b = baseRgb[i * 3u + 2u];
                const double luma = ( 54.0 * r + 183.0 * g + 19.0 * b ) / 256.0;
                const double ba = b - r;
                const double ga = g - ( r + b ) * 0.5;
                const double sat = qMax( r, qMax( g, b ) ) - qMin( r, qMin( g, b ) );
                if( luma >= 20.0 && luma <= 230.0 )
                {
                    if( ba >= 20.0 ) ++coolCount;
                    // Purple, violet, and red-heavy magenta / hot-pink neon all have B > G + 12; warm tungsten wood/skin has R > G > B.
                    if( b > g + 12.0 && sat >= 24.0 ) ++purpleNeonCount;
                    // True green-dominant neon/foliage has G > R; warm yellow-amber tungsten has R > G > B.
                    if( g > r + 6.0 && ga >= 16.0 ) ++greenDominantCount;
                }
                double warmBa = 0.0;
                if( lookAssistPixelIsWarmLocus( r, g, b, &warmBa ) )
                {
                    ++warmLocusCount;
                    ++quadWarmCount[quad];
                    warmBlueAmberSum += warmBa;
                    if( g >= 4.0 )
                    {
                        const double rg = r / g;
                        warmRGRatios.push_back( rg );
                        brightWarmRGRatios.push_back( rg );
                    }
                    const double rb = r / qMax( b, 1.0 );
                    warmBrightRBRatios.push_back( rb );
                    brightWarmRBRatios.push_back( rb );
                }
                else if( luma >= 10.0 && luma < 70.0
                      && r > g && g > b
                      && ba <= -6.0
                      && ba <= -0.28 * luma
                      && fabs( ga ) <= qMax( 12.0, ( r - b ) * 0.35 ) )
                {
                    ++darkWarmLocusCount;
                    ++quadWarmCount[quad];
                    if( g >= 4.0 ) warmRGRatios.push_back( r / g );
                    if( b >= 16.0 ) warmBrightRBRatios.push_back( r / b );
                }
            }
        }
    };
    scanBasePicture();

    auto medianRatio = []( std::vector<double> &values ) -> double
    {
        if( values.empty() ) return 0.0;
        const size_t mid = values.size() / 2u;
        std::nth_element( values.begin(), values.begin() + static_cast<ptrdiff_t>( mid ), values.end() );
        return values[mid];
    };
    auto warmBandIsDeepFirelight = [&]( bool postLiftBrightWarmOnly ) -> bool
    {
        // Indoor tungsten bulbs (2600-3600 K at 6000 K WB) sit in R/G ~ 1.15..1.85 and lifted R/B ~ 1.6..3.3;
        // deep < 2200 K firelight / ember glow / intense red-orange sunset wash exceeds R/G > 2.05 or R/B > 3.8.
        // Pre-lift (postLiftBrightWarmOnly=false), dark shadow-toe tungsten (B ~ 2..8 near the Rec.709/sRGB
        // toe) naturally exhibits R/B ~ 4..7 before lifting, so pre-lift checks R/G across all warm pixels
        // and R/B only on pixels above the toe (B >= 16 or luma >= 70).
        // Post-lift (postLiftBrightWarmOnly=true), measure ONLY the lifted luma >= 70 warm-locus pixels so
        // unlifted dark cabinetry/shadow areas (luma 10..69 with B = 2..8) cannot drown out lifted indoor walls,
        // while true < 2200 K firelight whose lifted luma >= 70 pixels exceed R/G > 2.05 or R/B > 3.8 is rejected.
        static const double kDeepFirelightMaxRG = 2.05;
        static const double kDeepFirelightMaxRB = 3.80;
        std::vector<double> &rgSource = postLiftBrightWarmOnly ? brightWarmRGRatios : warmRGRatios;
        std::vector<double> &rbSource = postLiftBrightWarmOnly ? brightWarmRBRatios : warmBrightRBRatios;
        if( !rgSource.empty() && medianRatio( rgSource ) > kDeepFirelightMaxRG )
            return true;
        return !rbSource.empty() && medianRatio( rbSource ) > kDeepFirelightMaxRB;
    };

    auto countWarmQuadrants = [&]( double minQuadFraction ) -> int
    {
        int activeQuads = 0;
        for( int q = 0; q < 4; ++q )
        {
            if( quadPixels[q] > 0
             && ( static_cast<double>( quadWarmCount[q] ) / static_cast<double>( quadPixels[q] ) ) >= minQuadFraction )
            {
                ++activeQuads;
            }
        }
        return activeQuads;
    };

    double warmLocusFraction = static_cast<double>( warmLocusCount ) / static_cast<double>( totalPixels );
    double darkWarmLocusFraction = static_cast<double>( darkWarmLocusCount ) / static_cast<double>( totalPixels );
    bool darkFrameLifted = false;

    // Dark-at-0EV indoor tungsten clips: renderTungstenBalance omits shadows (+32..+44), so the lifted
    // room can sit in luma 10..69 just below the luma >= 70 warm-locus band. Require >= 2 of 4 warm
    // quadrants (allowing dark cabinetry/foreground in part of the frame) and non-firelight R/G & R/B
    // before applying a bounded analysis-only lift (capped at +5.0 EV total probe exposure).
    static const double kTungstenMaxTotalRefineExposureStops = 5.0;
    const double maxExtraForTotalCap = qMax( 0.0, kTungstenMaxTotalRefineExposureStops - displayExposureStops );
    const double maxAllowedExtraLift = qMin( 3.0, maxExtraForTotalCap );
    if( !allowResidualAmberStart
     && maxAllowedExtraLift >= 0.5
     && warmLocusFraction < kTungstenMinWarmLocusFraction
     && ( warmLocusFraction + darkWarmLocusFraction ) >= 0.04
     && countWarmQuadrants( 0.03 ) >= 2
     && !warmBandIsDeepFirelight( /*postLiftBrightWarmOnly=*/false )
     && basePicture.stats.median < 55.0
     && basePicture.stats.p95 < 140.0
     && ( basePicture.stats.p95 >= 8.0 || basePicture.stats.p99 >= 18.0 ) )
    {
        const double stopsFromMedian = ( basePicture.stats.median >= 1.5 )
            ? ( log( 85.0 / basePicture.stats.median ) / log( 2.0 ) )
            : maxAllowedExtraLift;
        const double stopsFromP95 = ( basePicture.stats.p95 >= 4.0 )
            ? ( log( 175.0 / basePicture.stats.p95 ) / log( 2.0 ) )
            : maxAllowedExtraLift;
        const double extraLiftStops = qBound( 0.5, qMin( stopsFromMedian, stopsFromP95 ), maxAllowedExtraLift );
        LookAssistRenderedPicture liftedBase;
        if( request.renderTungstenBalance( displayExposureStops + extraLiftStops, startTemperature, startTint, &liftedBase )
         && liftedBase.width > 0 && liftedBase.height > 0
         && liftedBase.rgb.size() >= static_cast<size_t>( liftedBase.width ) * static_cast<size_t>( liftedBase.height ) * 3u
         && std::isfinite( liftedBase.stats.median ) && liftedBase.stats.median > 0.0 )
        {
            ++out->tungstenRefineRenders;
            refineExposureStops = displayExposureStops + extraLiftStops;
            basePicture = std::move( liftedBase );
            out->tungstenRefineBaseSamples = basePicture.stats.balanceSamples;
            darkFrameLifted = true;
            if( lookAssistPictureHasNeutralSamples( basePicture ) )
            {
                out->tungstenRefineReason = QStringLiteral("already-neutral-at-base");
                return;
            }
            scanBasePicture();
            warmLocusFraction = static_cast<double>( warmLocusCount ) / static_cast<double>( totalPixels );
        }
    }

    const double coolFraction = static_cast<double>( coolCount ) / static_cast<double>( totalPixels );
    const double purpleNeonFraction = static_cast<double>( purpleNeonCount ) / static_cast<double>( totalPixels );
    const double greenDominantFraction = static_cast<double>( greenDominantCount ) / static_cast<double>( totalPixels );
    out->tungstenRefineWarmFraction = warmLocusFraction;

    const double minWarmLocusFraction = darkFrameLifted
        ? kTungstenDarkLiftedMinWarmLocusFraction
        : kTungstenMinWarmLocusFraction;
    if( warmLocusFraction < minWarmLocusFraction )
    {
        out->tungstenRefineReason = QStringLiteral("low-warm-locus-coverage");
        return;
    }
    if( darkFrameLifted && countWarmQuadrants( 0.03 ) < 2 )
    {
        out->tungstenRefineReason = QStringLiteral("dark-warm-localized-band");
        return;
    }
    if( darkFrameLifted && warmBandIsDeepFirelight( /*postLiftBrightWarmOnly=*/true ) )
    {
        out->tungstenRefineReason = QStringLiteral("dark-warm-deep-firelight");
        return;
    }
    if( purpleNeonFraction > kTungstenMaxPurpleNeonFraction
     || greenDominantFraction > kTungstenMaxGreenDominantFraction )
    {
        out->tungstenRefineReason = QStringLiteral("colored-lighting-present");
        return;
    }
    const double maxCoolAllowed = ( warmLocusFraction >= kTungstenMinWarmLocusFraction )
        ? qMin( kTungstenMaxCornerLampCoolFraction, warmLocusFraction / kTungstenMinWarmToCoolRatio )
        : kTungstenMaxCoolFraction;
    if( coolFraction > qMax( kTungstenMaxCoolFraction, maxCoolAllowed ) )
    {
        out->tungstenRefineReason = QStringLiteral("cool-content-present");
        return;
    }

    const double warmAvgBlueAmber = warmBlueAmberSum / static_cast<double>( warmLocusCount );
    const double estimatedMired = lookAssistMired( startTemperature ) + ( -warmAvgBlueAmber / kRefineInitialMiredSlope );
    const int coolingCeilingTemp = effectiveBaseTemperature - kTungstenMinCoolingDelta;
    const int probeMinTemp = qMax( tungstenMinTemp, kTungstenProbeMinTemperature );
    const int probeMaxTemp = qMin( tungstenMaxTemp, qMin( kTungstenProbeMaxTemperature, coolingCeilingTemp ) );
    if( probeMinTemp > probeMaxTemp )
    {
        out->tungstenRefineReason = QStringLiteral("empty-probe-window");
        return;
    }
    const int primaryProbeTemp = qBound( probeMinTemp, lookAssistKelvinFromMired( estimatedMired ), probeMaxTemp );
    const int probeTint = qBound( tungstenMinTint, startTint, tungstenMaxTint );
    const int64_t minTungstenNeutralSamples = darkFrameLifted
        ? qMax<int64_t>( 32, static_cast<int64_t>( totalPixels / 25u ) )
        : qMax<int64_t>( 32, static_cast<int64_t>( totalPixels / 40u ) );
    const int64_t requiredNeutralGain = residualAmberBaseQualified
        ? minTungstenNeutralSamples
        : qMax<int64_t>( minTungstenNeutralSamples,
                         static_cast<int64_t>( qMax( 0, basePicture.stats.balanceSamples ) ) * 4 );

    auto basePixelOnWarmLocus = [&]( int x, int y, LookAssistAutoWhiteBalancePatch *outBaseSurface ) -> bool
    {
        const LookAssistAutoWhiteBalancePatch baseSurface = lookAssistSurfaceAt( basePicture, x, y );
        if( outBaseSurface ) *outBaseSurface = baseSurface;
        if( !baseSurface.valid ) return false;
        const unsigned char *p = &basePicture.rgb[( static_cast<size_t>( y ) * static_cast<size_t>( basePicture.width ) + static_cast<size_t>( x ) ) * 3u];
        const int r = p[0];
        const int g = p[1];
        const int b = p[2];
        return r > g && g > b
            && baseSurface.luma >= 65.0 && baseSurface.luma <= 235.0
            && baseSurface.blueAmberAxis <= -25.0
            && fabs( baseSurface.greenAxis ) <= qMax( 18.0, -baseSurface.blueAmberAxis * 0.35 );
    };

    LookAssistAutoWhiteBalancePatch acquiredPatch;
    LookAssistAutoWhiteBalancePatch acquiredBaseSurface;
    LookAssistAutoWhiteBalancePatch acquiredProbeSurface;
    LookAssistRenderedPicture acquiredProbePicture;
    int acquiredProbeTemp = primaryProbeTemp;
    int acquiredProbeTint = probeTint;
    double lastProbeBlueAmber = 0.0;
    double lastProbeGreenAxis = 0.0;
    bool probeHadNeutralSamples = false;

    auto tryProbeTemperature = [&]( int probeTemp, int candidateProbeTint ) -> bool
    {
        LookAssistRenderedPicture probe;
        if( !request.renderTungstenBalance( refineExposureStops, probeTemp, candidateProbeTint, &probe )
         || !lookAssistSamePictureGeometry( basePicture, probe ) )
        {
            out->tungstenRefineReason = QStringLiteral("probe-render-failed");
            return false;
        }
        ++out->tungstenRefineRenders;
        if( probe.stats.balanceSamples > 0
         && std::isfinite( probe.stats.balanceR )
         && std::isfinite( probe.stats.balanceG )
         && std::isfinite( probe.stats.balanceB ) )
        {
            probeHadNeutralSamples = true;
            lastProbeBlueAmber = probe.stats.balanceB - probe.stats.balanceR;
            lastProbeGreenAxis = probe.stats.balanceG - ( ( probe.stats.balanceR + probe.stats.balanceB ) * 0.5 );
        }
        if( !lookAssistPictureHasNeutralSamples( probe )
         || static_cast<int64_t>( probe.stats.balanceSamples ) < requiredNeutralGain )
        {
            out->tungstenRefineReason = QStringLiteral("probe-insufficient-neutral-gain");
            return false;
        }
        const LookAssistAutoWhiteBalancePatch candidate = findLookAssistAutoWhiteBalancePatch(
            probe.rgb.data(), probe.width, probe.height, probe.downscaleFactor,
            request.rawWidth, request.rawHeight );
        if( !candidate.valid )
        {
            out->tungstenRefineReason = QStringLiteral("probe-no-patch");
            return false;
        }
        LookAssistAutoWhiteBalancePatch baseSurface;
        if( !basePixelOnWarmLocus( candidate.thumbnailX, candidate.thumbnailY, &baseSurface ) )
        {
            out->tungstenRefineReason = QStringLiteral("base-surface-not-warm-locus");
            return false;
        }
        acquiredPatch = candidate;
        acquiredBaseSurface = baseSurface;
        acquiredProbeSurface = lookAssistSurfaceAt( probe, candidate.thumbnailX, candidate.thumbnailY );
        acquiredProbePicture = std::move( probe );
        acquiredProbeTemp = probeTemp;
        acquiredProbeTint = candidateProbeTint;
        return true;
    };

    bool patchReady = tryProbeTemperature( primaryProbeTemp, probeTint );
    if( !patchReady )
    {
        int fallbackProbeTemp = primaryProbeTemp;
        int fallbackProbeTint = probeTint;
        if( probeHadNeutralSamples && std::isfinite( lastProbeGreenAxis ) && fabs( lastProbeGreenAxis ) > 10.0 )
        {
            const double rawTintDelta = qBound( -25.0, -lastProbeGreenAxis / kRefineInitialTintSlope, 45.0 );
            fallbackProbeTint = qBound( tungstenMinTint,
                                        probeTint + qRound( rawTintDelta ),
                                        tungstenMaxTint );
        }
        if( probeHadNeutralSamples && lastProbeBlueAmber < -20.0 )
            fallbackProbeTemp = primaryProbeTemp - 450;
        else if( probeHadNeutralSamples && lastProbeBlueAmber > 20.0 )
            fallbackProbeTemp = primaryProbeTemp + 450;
        else if( fallbackProbeTint == probeTint )
            fallbackProbeTemp = ( primaryProbeTemp > 3200 ) ? kTungstenFallbackLowTemperature : kTungstenFallbackHighTemperature;
        fallbackProbeTemp = qBound( probeMinTemp, fallbackProbeTemp, probeMaxTemp );
        if( fallbackProbeTemp != primaryProbeTemp || fallbackProbeTint != probeTint )
        {
            patchReady = tryProbeTemperature( fallbackProbeTemp, fallbackProbeTint );
        }
    }
    if( !patchReady ) return;

    // Unified strict verification of a candidate tungsten balance on both the acquired pixel and the whole room,
    // aligned with lookAssistPostAppliedBalanceIsVerifiedNeutral so accepted solves never trigger false safety retreats.
    auto verifyCandidatePicture = [&]( const LookAssistRenderedPicture &verify,
                                       bool allowRoomSteeredSurfaceSlack,
                                       LookAssistAutoWhiteBalancePatch *outSolutionSurface,
                                       double *outBalBA,
                                       double *outBalG,
                                       QString *outFailReason,
                                       bool allowWarmResidualFallback = false ) -> bool
    {
        out->tungstenRefineFinalSamples = verify.stats.balanceSamples;
        const LookAssistAutoWhiteBalancePatch solutionSurface =
            lookAssistSurfaceAt( verify, acquiredPatch.thumbnailX, acquiredPatch.thumbnailY );
        if( outSolutionSurface ) *outSolutionSurface = solutionSurface;
        const double maxSurfaceChroma = allowRoomSteeredSurfaceSlack ? 45.0 : 14.0;
        const double maxSurfaceBA = allowRoomSteeredSurfaceSlack ? 45.0 : 12.0;
        const double maxSurfaceG = allowRoomSteeredSurfaceSlack ? 16.0 : 8.0;
        if( !solutionSurface.valid
         || !std::isfinite( solutionSurface.chroma )
         || !std::isfinite( solutionSurface.blueAmberAxis )
         || !std::isfinite( solutionSurface.greenAxis )
         || solutionSurface.chroma > maxSurfaceChroma
         || fabs( solutionSurface.blueAmberAxis ) > maxSurfaceBA
         || fabs( solutionSurface.greenAxis ) > maxSurfaceG )
        {
            if( outFailReason ) *outFailReason = QStringLiteral("verify-surface-not-neutral");
            return false;
        }
        if( !lookAssistPictureHasNeutralSamples( verify )
         || static_cast<int64_t>( verify.stats.balanceSamples ) < requiredNeutralGain )
        {
            if( outFailReason ) *outFailReason = QStringLiteral("verify-room-insufficient-neutral");
            return false;
        }
        const double verifyWarmFraction = lookAssistWarmLocusFraction( verify );
        out->tungstenVerifyWarmFraction = verifyWarmFraction;
        const bool strongNeutralGain =
            verifyWarmFraction <= kTungstenStrongGainWarmFraction
            && static_cast<int64_t>( verify.stats.balanceSamples )
               >= static_cast<int64_t>( qMax( 1, basePicture.stats.balanceSamples ) ) * 10;
        if( !std::isfinite( verifyWarmFraction )
         || verifyWarmFraction > kTungstenMaxVerifyWarmFraction
         || verifyWarmFraction > warmLocusFraction
         || ( verifyWarmFraction > warmLocusFraction * kTungstenMaxVerifyWarmRatio && !strongNeutralGain ) )
        {
            if( outFailReason ) *outFailReason = QStringLiteral("verify-room-still-amber");
            return false;
        }
        const bool finiteStats = std::isfinite( verify.stats.median )
                              && std::isfinite( verify.stats.aboveVideoWhite )
                              && std::isfinite( verify.stats.balanceR )
                              && std::isfinite( verify.stats.balanceG )
                              && std::isfinite( verify.stats.balanceB )
                              && std::isfinite( verify.stats.visibleMeanR )
                              && std::isfinite( verify.stats.visibleMeanG )
                              && std::isfinite( verify.stats.visibleMeanB )
                              && std::isfinite( verify.stats.greenArtifactRatio )
                              && std::isfinite( verify.stats.magentaArtifactRatio );
        if( !finiteStats )
        {
            if( outFailReason ) *outFailReason = QStringLiteral("verify-room-cast-rejected");
            return false;
        }
        const double verifyBalG = verify.stats.balanceG - ( ( verify.stats.balanceR + verify.stats.balanceB ) * 0.5 );
        const double verifyBalBA = verify.stats.balanceB - verify.stats.balanceR;
        const double verifyVisG = verify.stats.visibleMeanG - ( ( verify.stats.visibleMeanR + verify.stats.visibleMeanB ) * 0.5 );
        const double verifyVisBA = verify.stats.visibleMeanB - verify.stats.visibleMeanR;
        out->tungstenVerifyBalG = verifyBalG;
        out->tungstenVerifyBalBA = verifyBalBA;
        out->tungstenVerifyVisG = verifyVisG;
        out->tungstenVerifyGreenArt = verify.stats.greenArtifactRatio;
        out->tungstenVerifyMagentaArt = verify.stats.magentaArtifactRatio;
        if( outBalBA ) *outBalBA = verifyBalBA;
        if( outBalG ) *outBalG = verifyBalG;
        if( !std::isfinite( verifyBalG ) || !std::isfinite( verifyBalBA )
         || !std::isfinite( verifyVisG ) || !std::isfinite( verifyVisBA ) )
        {
            if( outFailReason ) *outFailReason = QStringLiteral("verify-room-cast-rejected");
            return false;
        }
        // Symmetric cool-blue population guard (Codex r7 P1): even when a warm lower wall holds the neutral
        // subset near balanced, never accept a tungsten solve that drives the overall frame cool/blue.
        // Non-Dual-ISO mild-warm indoor shots (which already had neutral samples at base with bal_ba <= -8,
        // passed the base cool-fraction gate, and keep neutral surfaces dead-neutral) can expose > 25 %
        // cool-shaded/window pixels or mild positive visBA when warm cast is removed; allow a slightly wider
        // cool-population / visBA envelope for them while keeping strict 0.25 / +6.0 for all other scenes.
        const double maxVerifyCoolFraction = mildWarmIndoorBaseCandidate ? 0.38 : 0.25;
        const double maxVerifyVisBA = mildWarmIndoorBaseCandidate ? 10.0 : 6.0;
        const double verifyCoolFraction = lookAssistCoolFraction( verify );
        if( !std::isfinite( verifyCoolFraction )
         || verifyCoolFraction > maxVerifyCoolFraction
         || verifyVisBA > maxVerifyVisBA )
        {
            if( outFailReason ) *outFailReason = QStringLiteral("verify-room-cool-cast-rejected");
            return false;
        }
        // At tungsten temperatures (<= 4800 K <= 5200 K), lookAssistColorCastWarning flags cool-blue-cast
        // whenever balBA >= 4.0. For room-steered solves, also keep balBA <= 1.5 and |balG| <= 5.2 (strictly
        // inside lookAssistPostAppliedBalanceIsVerifiedNeutral's <= 6.0 band) so post-grade contrast/shadows/vibrance
        // cannot push a razor-edge balance across +4.0 / +6.0.
        if( verifyBalBA >= 4.0
         || ( allowRoomSteeredSurfaceSlack && ( verifyBalBA > 1.5 || fabs( verifyBalG ) > 5.2 ) ) )
        {
            if( outFailReason ) *outFailReason = QStringLiteral("verify-room-cast-rejected");
            return false;
        }
        if( residualAmberBaseQualified
         && ( verifyBalBA <= baseResidualBlueAmber + ( mildWarmIndoorBaseCandidate ? 6.0 : 10.0 )
           || fabs( verifyBalBA ) > ( mildWarmIndoorBaseCandidate ? 4.0 : 6.0 )
           || verifyWarmFraction > warmLocusFraction * 0.75 ) )
        {
            if( outFailReason ) *outFailReason = QStringLiteral("verify-room-still-amber");
            return false;
        }
        const bool verifiedNeutral = lookAssistPostAppliedBalanceIsVerifiedNeutral( true, verify.stats, verifyVisG );
        // Warm wooden furniture / skin-tone backgrounds (verifyVisBA <= -15) can pull frame-mean visibleGreenAxis
        // to -7..-9.5 while neutral surfaces stay dead-neutral (|balG| <= 4, -6 <= balBA < 4, mArt < 1 %, gArt < 2 %).
        // Matches lookAssistColorCastWarning's warm-wood exception and applies only when !solvedOnProcessedPicture.
        const bool warmBackgroundDeadNeutral = !request.solvedOnProcessedPicture
                                            && lookAssistHasNeutralBalanceSamples( verify.stats )
                                            && verify.stats.median >= 32.0
                                            && verify.stats.aboveVideoWhite <= 0.08
                                            && verifyVisBA <= -15.0
                                            && fabs( verifyBalG ) <= 4.0
                                            && verifyBalBA >= -6.0 && verifyBalBA < 4.0
                                            && verifyVisG > -10.0 && verifyVisG < 6.0
                                            && verify.stats.greenArtifactRatio < 0.02
                                            && verify.stats.magentaArtifactRatio < 0.01;
        // A small green prop in an otherwise dead-neutral room can read warm/olive (R > G) at 6000 K and only
        // emerge as localized green pixels (4-7.9 %) once the heavy amber cast is removed. When the neutralized
        // room has strong neutral coverage (>= 20 % of frame), dead-neutral axes (|balG| <= 3, -6 <= balBA < 4,
        // |visG| < 4), and negligible magenta (< 1 %), allow greenArtifactRatio < 8 % (strictly < 10 % cast guard).
        const int64_t strongRoomNeutralSamples = qMax<int64_t>( 32, static_cast<int64_t>( totalPixels / 5u ) );
        const bool preexistingGreenPropDeadNeutral = !request.solvedOnProcessedPicture
                                                  && lookAssistHasNeutralBalanceSamples( verify.stats )
                                                  && static_cast<int64_t>( verify.stats.balanceSamples ) >= strongRoomNeutralSamples
                                                  && verify.stats.median >= 32.0
                                                  && verify.stats.aboveVideoWhite <= 0.08
                                                  && fabs( verifyBalG ) <= 3.0
                                                  && verifyBalBA >= -6.0 && verifyBalBA < 4.0
                                                  && fabs( verifyVisG ) < 4.0
                                                  && verify.stats.greenArtifactRatio < kTungstenMaxGreenDominantFraction
                                                  && verify.stats.magentaArtifactRatio < 0.01;
        // Dark-foreground lifted indoor tungsten rooms (e.g. >50 % dark clothing/cabinetry keeping median < 32
        // while lifted walls/skin sit at p95 >= 64 with >= 10 % dead-neutral pixels and negligible artifacts):
        // allow acceptance when darkFrameLifted is active and !request.solvedOnProcessedPicture.
        const int64_t darkLiftedMinNeutralSamples = qMax<int64_t>( 32, static_cast<int64_t>( totalPixels / 10u ) );
        const bool darkLiftedDeadNeutral = darkFrameLifted
                                        && !request.solvedOnProcessedPicture
                                        && lookAssistHasNeutralBalanceSamples( verify.stats )
                                        && static_cast<int64_t>( verify.stats.balanceSamples ) >= darkLiftedMinNeutralSamples
                                        && verify.stats.p95 >= 64.0
                                        && verify.stats.aboveVideoWhite <= 0.08
                                        && fabs( verifyBalG ) <= 4.0
                                        && verifyBalBA >= -6.0 && verifyBalBA < 4.0
                                        && verifyVisG > -10.0 && verifyVisG < 6.0
                                        && verify.stats.greenArtifactRatio < 0.02
                                        && verify.stats.magentaArtifactRatio < 0.01;
        // Broadly neutralized tungsten/artificial-light rooms (>= 20 % of frame dead-neutral, |balG| <= 3.5,
        // -6 <= balBA < 3.5, |visG| < 4.5, negligible green/magenta artifacts) whose dark surround keeps median < 32
        // without darkFrameLifted, or whose +1.2 EV tungsten analysis offset pushes practical lamps slightly past 0.08
        // aboveVideoWhite already present at base WB.
        const double maxAllowedAboveWhite = qMin( 0.18, qMax( 0.08, basePicture.stats.aboveVideoWhite + 0.03 ) );
        const bool strongRoomNeutralDeadNeutral = !request.solvedOnProcessedPicture
                                               && lookAssistHasNeutralBalanceSamples( verify.stats )
                                               && static_cast<int64_t>( verify.stats.balanceSamples ) >= strongRoomNeutralSamples
                                               && verify.stats.p95 >= 64.0
                                               && verify.stats.aboveVideoWhite <= maxAllowedAboveWhite
                                               && fabs( verifyBalG ) <= 3.5
                                               && verifyBalBA >= -6.0 && verifyBalBA < 3.5
                                               && fabs( verifyVisG ) < 4.5
                                               && verify.stats.greenArtifactRatio < 0.02
                                               && verify.stats.magentaArtifactRatio < 0.01;
        // Warm street/indoor tungsten rooms where warm masonry/amber practicals keep neutral-subset blue-amber slightly
        // warm (-16.5 <= balBA < 2.5, zero cool-blue risk) while removing >= 20 % of the warm locus and expanding
        // neutral samples >= 20x to >= 1/7 of the frame with clean green/magenta axes (|balG| <= 5.2, |visG| < 5.5,
        // gArt < 1.5 %, mArt < 0.5 %).
        const int64_t warmResidualMinNeutralSamples = qMax<int64_t>( 32, static_cast<int64_t>( totalPixels / 7u ) );
        const int64_t minNeutralGainSamples = qMax<int64_t>( 1, static_cast<int64_t>( basePicture.stats.balanceSamples ) ) * 20;
        const bool warmResidualNeutralizedRoom = allowWarmResidualFallback
                                              && !request.solvedOnProcessedPicture
                                              && lookAssistHasNeutralBalanceSamples( verify.stats )
                                              && static_cast<int64_t>( verify.stats.balanceSamples ) >= warmResidualMinNeutralSamples
                                              && static_cast<int64_t>( verify.stats.balanceSamples ) >= minNeutralGainSamples
                                              && verifyWarmFraction <= warmLocusFraction * 0.80
                                              && verify.stats.p95 >= 64.0
                                              && verify.stats.aboveVideoWhite <= maxAllowedAboveWhite
                                              && fabs( verifyBalG ) <= 5.2
                                              && verifyBalBA >= -16.5 && verifyBalBA < 2.5
                                              && fabs( verifyVisG ) < 5.5
                                              && verify.stats.greenArtifactRatio < 0.015
                                              && verify.stats.magentaArtifactRatio < 0.005;
        if( !verifiedNeutral && !warmBackgroundDeadNeutral && !preexistingGreenPropDeadNeutral
         && !darkLiftedDeadNeutral && !strongRoomNeutralDeadNeutral && !warmResidualNeutralizedRoom )
        {
            if( outFailReason ) *outFailReason = QStringLiteral("verify-room-cast-rejected");
            return false;
        }
        return true;
    };

    auto commitAccepted = [&]( int finalTemp,
                               int finalTint,
                               const LookAssistRenderedPicture &verifiedPic,
                               const LookAssistAutoWhiteBalancePatch &solutionSurface,
                               double verifyBalBA,
                               double verifyBalG,
                               const QString &reason )
    {
        out->autoValid = true;
        out->tungstenRefined = true;
        out->tungstenRefineReason = reason;
        out->tungstenPatch = acquiredPatch;
        out->source = QStringLiteral("rendered-tungsten-patch");
        out->decision = QStringLiteral("accepted");
        out->damping = 1.0;
        out->solvedTemperature = finalTemp;
        out->solvedTint = finalTint;
        out->refineScore = lookAssistBalanceScore( verifiedPic.stats );
        out->refineBlueAmber = verifyBalBA;
        out->refineGreen = verifyBalG;
        out->refineStartPatchChroma = acquiredBaseSurface.chroma;
        out->refineFinalPatchChroma = solutionSurface.chroma;
        preset->temperatureDelta = finalTemp - request.baseTemperature;
        preset->tintDelta = finalTint - request.baseTint;
    };

    int rawSolvedTemp = request.baseTemperature;
    int rawSolvedTint = request.baseTint;
    int solveRawX = acquiredPatch.rawX;
    int solveRawY = acquiredPatch.rawY;
    lookAssistMapPatchToRawSolveCoords( acquiredPatch.rawX, acquiredPatch.rawY, request.rawWidth, request.rawHeight,
                                        request.rotated180, &solveRawX, &solveRawY, acquiredPatch.downscaleFactor );
    solve( solveRawX, solveRawY, &rawSolvedTemp, &rawSolvedTint );
    // Always record raw solver output in telemetry before range/verification checks.
    out->candidateTemperature = rawSolvedTemp;
    out->candidateTint = rawSolvedTint;

    QString primaryFailReason = QStringLiteral("solver-out-of-tungsten-range");
    bool allowRenderedFallback = true;
    bool seedFallbackFromVerify = false;
    bool steerFromRoomBalance = false;
    int verifySeedTemp = acquiredProbeTemp;
    int verifySeedTint = probeTint;
    LookAssistAutoWhiteBalancePatch verifySeedSurface;
    LookAssistRenderedPicture verifySeedPicture;

    const bool rawSolveInRange = rawSolvedTemp >= kTungstenRawSolveMinTemperature
                              && rawSolvedTemp <= kTungstenRawSolveMaxTemperature
                              && rawSolvedTint >= kTungstenRawSolveMinTint
                              && rawSolvedTint <= kTungstenRawSolveMaxTint;
    if( rawSolveInRange )
    {
        const int solvedTemperature = qBound( tungstenMinTemp, rawSolvedTemp, tungstenMaxTemp );
        const int solvedTint = qBound( tungstenMinTint, rawSolvedTint, tungstenMaxTint );
        if( solvedTemperature > coolingCeilingTemp )
        {
            primaryFailReason = QStringLiteral("solver-not-cooler-than-base");
        }
        else
        {
            LookAssistRenderedPicture verify;
            if( !request.renderTungstenBalance( refineExposureStops, solvedTemperature, solvedTint, &verify )
             || !lookAssistSamePictureGeometry( basePicture, verify ) )
            {
                primaryFailReason = QStringLiteral("verify-render-failed");
                allowRenderedFallback = false;
            }
            else
            {
                ++out->tungstenRefineRenders;
                LookAssistAutoWhiteBalancePatch solutionSurface;
                double verifyBalBA = 0.0;
                double verifyBalG = 0.0;
                if( verifyCandidatePicture( verify, false, &solutionSurface, &verifyBalBA, &verifyBalG, &primaryFailReason ) )
                {
                    commitAccepted( solvedTemperature, solvedTint, verify, solutionSurface,
                                    verifyBalBA, verifyBalG, QStringLiteral("accepted") );
                    return;
                }
                const bool residualRoomBalanceBias =
                    primaryFailReason == QStringLiteral("verify-room-cast-rejected")
                    && static_cast<int64_t>( verify.stats.balanceSamples ) >= requiredNeutralGain
                    && std::isfinite( out->tungstenVerifyWarmFraction )
                    && out->tungstenVerifyWarmFraction <= warmLocusFraction
                    && std::isfinite( verify.stats.magentaArtifactRatio )
                    && verify.stats.magentaArtifactRatio < 0.02
                    && std::isfinite( verifyBalG )
                    && std::isfinite( verifyBalBA )
                    && ( fabs( verifyBalG ) > 5.0 || fabs( verifyBalBA ) > 6.0 || verifyBalBA >= 4.0 );
                // A neutral patch in a dark room can put the visible mean just
                // over the blue limit. With Dynamic on, let the existing bounded walk
                // try a warmer picture. Verification still uses the original limits.
                const bool retryOvercooled =
                    primaryFailReason == QStringLiteral("verify-room-cool-cast-rejected")
                    && static_cast<int64_t>( verify.stats.balanceSamples ) >= requiredNeutralGain
                    && std::isfinite( out->tungstenVerifyWarmFraction )
                    && out->tungstenVerifyWarmFraction <= warmLocusFraction
                    && std::isfinite( verify.stats.magentaArtifactRatio )
                    && verify.stats.magentaArtifactRatio < 0.02
                    && std::isfinite( verifyBalG )
                    && std::isfinite( verifyBalBA )
                    && ( mildWarmIndoorBaseCandidate
                      || ( verify.stats.visibleMeanB - verify.stats.visibleMeanR <= 10.0
                        && lookAssistCoolFraction( verify ) <= 0.25
                        && preset->dynamicStep() ) );
                if( primaryFailReason == QStringLiteral("verify-surface-not-neutral")
                 || residualRoomBalanceBias
                 || retryOvercooled )
                {
                    // Seed rendered fallback directly from (solvedTemperature, solvedTint) instead of resetting
                    // back to probeTint = 0, and steer on room neutral balance when the room has residual bias.
                    seedFallbackFromVerify = true;
                    steerFromRoomBalance = residualRoomBalanceBias || retryOvercooled;
                    verifySeedTemp = solvedTemperature;
                    verifySeedTint = solvedTint;
                    verifySeedSurface = solutionSurface;
                    verifySeedPicture = std::move( verify );
                }
                else
                {
                    // Definitive whole-room rejection (still amber, neon/magenta cast, or insufficient neutrality).
                    allowRenderedFallback = false;
                }
            }
        }
    }

    if( !allowRenderedFallback )
    {
        out->tungstenRefineReason = primaryFailReason;
        return;
    }

    // Rendered-picture convergence fallback: either seeded from an in-range raw solve that had residual tint/kelvin
    // bias on DISPLAY_LEVELS, or from the probe render when dark Dual-ISO RAW solve() returned out-of-range WB.
    double miredSlope = kRefineInitialMiredSlope;
    const double dMiredFit = lookAssistMired( acquiredProbeTemp ) - lookAssistMired( startTemperature );
    if( acquiredProbeTint == startTint && fabs( dMiredFit ) >= 3.0 )
    {
        const double seen = ( acquiredProbeSurface.blueAmberAxis - acquiredBaseSurface.blueAmberAxis ) / dMiredFit;
        if( std::isfinite( seen ) && seen > 0.1 && seen < 6.0 ) miredSlope = seen;
    }
    double tintSlope = kRefineInitialTintSlope;

    int bestTemp = seedFallbackFromVerify ? verifySeedTemp : acquiredProbeTemp;
    int bestTint = seedFallbackFromVerify ? verifySeedTint : acquiredProbeTint;
    LookAssistAutoWhiteBalancePatch bestSurface = seedFallbackFromVerify ? verifySeedSurface : acquiredProbeSurface;
    LookAssistRenderedPicture bestPicture = seedFallbackFromVerify ? std::move( verifySeedPicture ) : acquiredProbePicture;
    double damp = 1.0;

    auto balanceErrorOf = [&]( const LookAssistRenderedPicture &pic, const LookAssistAutoWhiteBalancePatch &surf ) -> double
    {
        const double surfCast = surf.valid ? lookAssistSurfaceCast( surf ) : 1000.0;
        if( !steerFromRoomBalance || !lookAssistHasNeutralBalanceSamples( pic.stats ) )
            return surfCast;
        const double bG = pic.stats.balanceG - ( ( pic.stats.balanceR + pic.stats.balanceB ) * 0.5 );
        const double bBA = pic.stats.balanceB - pic.stats.balanceR;
        const double warmFrac = lookAssistWarmLocusFraction( pic );
        const double coolFrac = lookAssistCoolFraction( pic );
        if( !std::isfinite( bG ) || !std::isfinite( bBA )
         || !std::isfinite( warmFrac ) || !std::isfinite( coolFrac ) )
            return 1000.0;
        // Score room neutrality symmetrically with whole-room warm-locus and cool-blue residuals:
        // when cooling an under-cooled tungsten room, newly entering wall pixels can hold truncated balanceSamples
        // bBA near -13 while warmFrac drops sharply; including coolFrac symmetrically prevents over-cooling blue.
        return fabs( bBA ) + fabs( bG ) + ( bBA > 1.5 ? 8.0 : 0.0 ) + warmFrac * 45.0 + coolFrac * 45.0;
    };

    for( int step = 0; step < kTungstenFallbackMaxSteps; ++step )
    {
        // If surface-steered convergence has already neutralized the local patch while the room's neutral samples
        // still carry residual bias (e.g. balG=+7 or balBA=-13 / +5), switch directly to room-balance steering.
        if( !steerFromRoomBalance
         && fabs( bestSurface.blueAmberAxis ) < kRefineDeadBand
         && fabs( bestSurface.greenAxis ) < kRefineDeadBand
         && lookAssistHasNeutralBalanceSamples( bestPicture.stats )
         && static_cast<int64_t>( bestPicture.stats.balanceSamples ) >= requiredNeutralGain )
        {
            const double roomBA = bestPicture.stats.balanceB - bestPicture.stats.balanceR;
            const double roomG = bestPicture.stats.balanceG - ( ( bestPicture.stats.balanceR + bestPicture.stats.balanceB ) * 0.5 );
            if( std::isfinite( roomBA ) && std::isfinite( roomG )
             && ( fabs( roomG ) > 5.0 || fabs( roomBA ) > 6.0 || roomBA >= 4.0 ) )
            {
                steerFromRoomBalance = true;
            }
        }
        double steerBA = bestSurface.blueAmberAxis;
        double steerG = bestSurface.greenAxis;
        double baDeadBand = kRefineDeadBand;
        double gDeadBand = kRefineDeadBand;
        double bestWarmFrac = 0.0;
        if( steerFromRoomBalance && lookAssistHasNeutralBalanceSamples( bestPicture.stats ) )
        {
            const double roomBA = bestPicture.stats.balanceB - bestPicture.stats.balanceR;
            const double roomG = bestPicture.stats.balanceG - ( ( bestPicture.stats.balanceR + bestPicture.stats.balanceB ) * 0.5 );
            bestWarmFrac = lookAssistWarmLocusFraction( bestPicture );
            // If an over-cooled raw solve (e.g. 2400 K) pushed the white walls out of the <20 % chroma gate while
            // pulling warm wood/skin into balanceSamples (roomBA < -5 while the acquired reference surface itself is
            // cool blue > +2.5), warm back toward the reference surface instead of driving Kelvin into the 2200 K rail.
            if( bestSurface.valid && std::isfinite( bestSurface.blueAmberAxis ) && bestSurface.blueAmberAxis > 2.5
             && std::isfinite( roomBA ) && roomBA < -5.0 )
            {
                steerBA = bestSurface.blueAmberAxis;
            }
            else
            {
                const double verifyVisBA = ( std::isfinite( bestPicture.stats.visibleMeanB )
                                          && std::isfinite( bestPicture.stats.visibleMeanR ) )
                    ? ( bestPicture.stats.visibleMeanB - bestPicture.stats.visibleMeanR )
                    : 0.0;
                const double bestCoolFrac = lookAssistCoolFraction( bestPicture );
                const double maxAllowedCoolFrac = mildWarmIndoorBaseCandidate ? 0.38 : 0.25;
                const double maxAllowedVisBA = mildWarmIndoorBaseCandidate ? 10.0 : 6.0;
                const bool overCooledCoolCast =
                    ( ( std::isfinite( bestCoolFrac ) && bestCoolFrac > maxAllowedCoolFrac )
                      || verifyVisBA > maxAllowedVisBA )
                    && ( mildWarmIndoorBaseCandidate || preset->dynamicStep() );
                if( overCooledCoolCast )
                {
                    const double visExcess = qMax( 0.0, verifyVisBA - ( maxAllowedVisBA - 2.0 ) );
                    const double coolExcess = std::isfinite( bestCoolFrac )
                        ? qMax( 0.0, ( bestCoolFrac - ( maxAllowedCoolFrac - 0.05 ) ) * 40.0 )
                        : 0.0;
                    steerBA = qMax( std::isfinite( roomBA ) ? roomBA : 0.0, qMax( 4.0, qMax( visExcess, coolExcess ) ) );
                }
                else
                {
                    steerBA = ( std::isfinite( roomBA ) && ( roomBA < -5.0 || roomBA > 1.5 ) ) ? roomBA : 0.0;
                }
            }
            // Actively correct moderate room green bias (e.g. +4.0..+4.5) alongside mired cooling so tint does not
            // stall on the +4.0 cliff before post-grade contrast/shadows amplify it.
            steerG = ( std::isfinite( roomG ) && fabs( roomG ) > 2.5 ) ? roomG : 0.0;
            baDeadBand = 1.5;
            gDeadBand = 2.5;
        }
        if( fabs( steerBA ) < baDeadBand && fabs( steerG ) < gDeadBand )
            break;

        double rawMiredStep = ( fabs( steerBA ) >= baDeadBand ) ? ( ( -steerBA / miredSlope ) * damp ) : 0.0;
        // When a large warm-amber wall population (>= 25 % of frame) still sits outside the truncated neutral sample,
        // roomBA understates the remaining cooling distance; take a substantive step without overshooting cool blue.
        if( steerFromRoomBalance && steerBA <= -8.0 && std::isfinite( bestWarmFrac )
         && bestWarmFrac >= 0.25 && damp >= 0.99 )
        {
            rawMiredStep = qMax( rawMiredStep, 26.0 );
        }
        const double dMired = fabs( steerBA ) >= baDeadBand
            ? qBound( -kTungstenFallbackMaxMiredStep, rawMiredStep, kTungstenFallbackMaxMiredStep )
            : 0.0;
        const double dTint = fabs( steerG ) >= gDeadBand
            ? qBound( -kTungstenFallbackMaxTintStep, ( -steerG / tintSlope ) * damp, kTungstenFallbackMaxTintStep )
            : 0.0;
        const int nextTemp = qBound( tungstenMinTemp,
                                     lookAssistKelvinFromMired( lookAssistMired( bestTemp ) + dMired ),
                                     qMin( tungstenMaxTemp, coolingCeilingTemp ) );
        const int nextTint = qBound( tungstenMinTint, bestTint + qRound( dTint ), tungstenMaxTint );
        if( nextTemp == bestTemp && nextTint == bestTint ) break;

        LookAssistRenderedPicture stepPic;
        if( !request.renderTungstenBalance( refineExposureStops, nextTemp, nextTint, &stepPic )
         || !lookAssistSamePictureGeometry( basePicture, stepPic ) )
            break;
        ++out->tungstenRefineRenders;

        const LookAssistAutoWhiteBalancePatch stepSurface =
            lookAssistSurfaceAt( stepPic, acquiredPatch.thumbnailX, acquiredPatch.thumbnailY );
        if( !stepSurface.valid ) break;

        const double dMiredSeen = lookAssistMired( nextTemp ) - lookAssistMired( bestTemp );
        if( fabs( dMiredSeen ) >= 3.0 )
        {
            const double prevBA = steerFromRoomBalance && lookAssistHasNeutralBalanceSamples( bestPicture.stats )
                ? ( bestPicture.stats.balanceB - bestPicture.stats.balanceR )
                : bestSurface.blueAmberAxis;
            const double currBA = steerFromRoomBalance && lookAssistHasNeutralBalanceSamples( stepPic.stats )
                ? ( stepPic.stats.balanceB - stepPic.stats.balanceR )
                : stepSurface.blueAmberAxis;
            const double seen = ( currBA - prevBA ) / dMiredSeen;
            if( std::isfinite( seen ) && seen > 0.05 && seen < 6.0 ) miredSlope = seen;
        }
        const int dTintSeen = nextTint - bestTint;
        if( qAbs( dTintSeen ) >= 2 )
        {
            const double prevG = steerFromRoomBalance && lookAssistHasNeutralBalanceSamples( bestPicture.stats )
                ? ( bestPicture.stats.balanceG - ( ( bestPicture.stats.balanceR + bestPicture.stats.balanceB ) * 0.5 ) )
                : bestSurface.greenAxis;
            const double currG = steerFromRoomBalance && lookAssistHasNeutralBalanceSamples( stepPic.stats )
                ? ( stepPic.stats.balanceG - ( ( stepPic.stats.balanceR + stepPic.stats.balanceB ) * 0.5 ) )
                : stepSurface.greenAxis;
            const double seen = ( currG - prevG ) / static_cast<double>( dTintSeen );
            if( std::isfinite( seen ) && seen < -0.03 && seen > -3.0 ) tintSlope = seen;
        }

        // Accept immediately if this refinement step already verifies cleanly!
        LookAssistAutoWhiteBalancePatch stepSolutionSurface;
        double stepBalBA = 0.0;
        double stepBalG = 0.0;
        QString stepFailReason;
        if( nextTemp <= coolingCeilingTemp
         && verifyCandidatePicture( stepPic, steerFromRoomBalance, &stepSolutionSurface, &stepBalBA, &stepBalG, &stepFailReason ) )
        {
            commitAccepted( nextTemp, nextTint, stepPic, stepSolutionSurface,
                            stepBalBA, stepBalG, QStringLiteral("accepted-rendered-fallback") );
            return;
        }

        if( balanceErrorOf( stepPic, stepSurface ) < balanceErrorOf( bestPicture, bestSurface ) )
        {
            bestTemp = nextTemp;
            bestTint = nextTint;
            bestSurface = stepSurface;
            bestPicture = std::move( stepPic );
            // If this improved step still failed on room balance while the local surface is now clean,
            // switch subsequent steps directly onto room-balance steering.
            if( !steerFromRoomBalance
             && stepFailReason == QStringLiteral("verify-room-cast-rejected")
             && static_cast<int64_t>( bestPicture.stats.balanceSamples ) >= requiredNeutralGain
             && std::isfinite( stepBalBA ) && std::isfinite( stepBalG )
             && ( fabs( stepBalG ) > 5.0 || fabs( stepBalBA ) > 6.0 || stepBalBA >= 4.0 ) )
            {
                steerFromRoomBalance = true;
            }
        }
        else
        {
            damp *= 0.5;
        }
    }

    QString fallbackFailReason = primaryFailReason;
    LookAssistAutoWhiteBalancePatch fallbackSolutionSurface;
    double fallbackBalBA = 0.0;
    double fallbackBalG = 0.0;
    if( bestTemp <= coolingCeilingTemp
     && verifyCandidatePicture( bestPicture, steerFromRoomBalance, &fallbackSolutionSurface, &fallbackBalBA, &fallbackBalG, &fallbackFailReason, true ) )
    {
        commitAccepted( bestTemp, bestTint, bestPicture, fallbackSolutionSurface,
                        fallbackBalBA, fallbackBalG, QStringLiteral("accepted-rendered-fallback") );
        return;
    }

    // Rescue when a verify-seeded walk (e.g. an over-cooled 2400 K raw patch on warm indoor Dual-ISO) failed to
    // converge: test the already-rendered moderate probe picture (around ~2900-3400 K) and up to 2 damped room-steered
    // steps from it before abandoning a genuinely warm tungsten room at 6000 K.
    if( seedFallbackFromVerify && acquiredProbePicture.width > 0 )
    {
        LookAssistAutoWhiteBalancePatch probeSolutionSurface;
        double probeBalBA = 0.0;
        double probeBalG = 0.0;
        QString probeFailReason;
        if( acquiredProbeTemp <= coolingCeilingTemp
         && verifyCandidatePicture( acquiredProbePicture, true, &probeSolutionSurface, &probeBalBA, &probeBalG, &probeFailReason ) )
        {
            commitAccepted( acquiredProbeTemp, acquiredProbeTint, acquiredProbePicture, probeSolutionSurface,
                            probeBalBA, probeBalG, QStringLiteral("accepted-rendered-fallback") );
            return;
        }
        if( qAbs( acquiredProbeTemp - verifySeedTemp ) >= 180 || qAbs( acquiredProbeTint - verifySeedTint ) >= 10 )
        {
            int rescueTemp = acquiredProbeTemp;
            int rescueTint = acquiredProbeTint;
            LookAssistRenderedPicture rescuePic = std::move( acquiredProbePicture );
            double rescueMiredSlope = kRefineInitialMiredSlope;
            double rescueTintSlope = kRefineInitialTintSlope;
            for( int rStep = 0; rStep < 2; ++rStep )
            {
                if( !lookAssistHasNeutralBalanceSamples( rescuePic.stats ) ) break;
                const double rBA = rescuePic.stats.balanceB - rescuePic.stats.balanceR;
                const double rG = rescuePic.stats.balanceG - ( ( rescuePic.stats.balanceR + rescuePic.stats.balanceB ) * 0.5 );
                if( !std::isfinite( rBA ) || !std::isfinite( rG ) ) break;
                const double sBA = ( rBA < -5.0 || rBA > 1.5 ) ? rBA : 0.0;
                const double sG = ( fabs( rG ) > 2.5 ) ? rG : 0.0;
                if( fabs( sBA ) < 1.5 && fabs( sG ) < 2.5 ) break;
                const double dM = ( fabs( sBA ) >= 1.5 )
                    ? qBound( -kTungstenFallbackMaxMiredStep, -sBA / rescueMiredSlope, kTungstenFallbackMaxMiredStep )
                    : 0.0;
                const double dT = ( fabs( sG ) >= 2.5 )
                    ? qBound( -kTungstenFallbackMaxTintStep, -sG / rescueTintSlope, kTungstenFallbackMaxTintStep )
                    : 0.0;
                const int nTemp = qBound( tungstenMinTemp,
                                          lookAssistKelvinFromMired( lookAssistMired( rescueTemp ) + dM ),
                                          qMin( tungstenMaxTemp, coolingCeilingTemp ) );
                const int nTint = qBound( tungstenMinTint, rescueTint + qRound( dT ), tungstenMaxTint );
                if( nTemp == rescueTemp && nTint == rescueTint ) break;
                LookAssistRenderedPicture nextRescuePic;
                if( !request.renderTungstenBalance( refineExposureStops, nTemp, nTint, &nextRescuePic )
                 || !lookAssistSamePictureGeometry( basePicture, nextRescuePic ) )
                    break;
                ++out->tungstenRefineRenders;
                const double dMSeen = lookAssistMired( nTemp ) - lookAssistMired( rescueTemp );
                if( fabs( dMSeen ) >= 3.0 && lookAssistHasNeutralBalanceSamples( nextRescuePic.stats ) )
                {
                    const double nBA = nextRescuePic.stats.balanceB - nextRescuePic.stats.balanceR;
                    const double seen = ( nBA - rBA ) / dMSeen;
                    if( std::isfinite( seen ) && seen > 0.05 && seen < 6.0 ) rescueMiredSlope = seen;
                }
                const int dTSeen = nTint - rescueTint;
                if( qAbs( dTSeen ) >= 2 && lookAssistHasNeutralBalanceSamples( nextRescuePic.stats ) )
                {
                    const double nG = nextRescuePic.stats.balanceG - ( ( nextRescuePic.stats.balanceR + nextRescuePic.stats.balanceB ) * 0.5 );
                    const double seen = ( nG - rG ) / static_cast<double>( dTSeen );
                    if( std::isfinite( seen ) && seen < -0.03 && seen > -3.0 ) rescueTintSlope = seen;
                }
                LookAssistAutoWhiteBalancePatch rescueSolSurf;
                double rescueBalBA = 0.0;
                double rescueBalG = 0.0;
                QString rescueStepReason;
                if( nTemp <= coolingCeilingTemp
                 && verifyCandidatePicture( nextRescuePic, true, &rescueSolSurf, &rescueBalBA, &rescueBalG, &rescueStepReason ) )
                {
                    commitAccepted( nTemp, nTint, nextRescuePic, rescueSolSurf,
                                    rescueBalBA, rescueBalG, QStringLiteral("accepted-rendered-fallback") );
                    return;
                }
                fallbackFailReason = rescueStepReason;
                rescueTemp = nTemp;
                rescueTint = nTint;
                rescuePic = std::move( nextRescuePic );
            }
        }
    }

    out->tungstenRefineReason = fallbackFailReason;
}

// ---- Render-based cool-to-daylight WB rescue (P1-2) --------------------------------------------------
//
// Daylight clips shot with camera WB accidentally left on Tungsten (<= 4000 K) render neutral surfaces
// deeply blue (B - R > 30, chroma > 20 %). Both the neutral-patch search (|B - R| <= 30) and the
// +-250/+500 K statistical fallback leave them trapped blue. Mirroring refineTungstenFromRenderedPicture,
// this bounded rendered-picture rescue unlocks neutral surfaces at daylight Kelvin, solves via the raw WB
// solver (with 180-degree unflip when rotated180 is set), and accepts ONLY when the rendered solution
// passes lookAssistPostAppliedBalanceIsVerifiedNeutral with a large cool-locus reduction and no amber flip.
static const int    kCoolRescueMaxBaseTemperature       = 4000;
static const int    kCoolRescueMinTemperature           = 4600;
static const int    kCoolRescueMaxTemperature           = 7600;
static const int    kCoolRescueMinTint                  = -30;
static const int    kCoolRescueMaxTint                  = 25;
static const int    kCoolRescueMinWarmingDelta          = 800;
static const int    kCoolRescueProbeMinTemperature      = 5000;
static const int    kCoolRescueProbeMaxTemperature      = 6800;
static const int    kCoolRescueFallbackMaxSteps         = 2;
static const double kCoolRescueMinDaylightEv100         = 8.0;
static const double kCoolRescueMinCoolFraction          = 0.12;
static const double kCoolRescueMinBlueAmber             = 30.0;
static const double kCoolRescueMaxWarmFraction          = 0.04;
static const double kCoolRescueMaxPurpleNeonFraction    = 0.015;
static const double kCoolRescueMaxGreenDominantFraction = 0.08;
static const double kCoolRescueMaxVerifyCoolFraction    = 0.35;
static const double kCoolRescueMaxVerifyCoolRatio       = 0.55;
static const double kCoolRescueMaxVerifyWarmFraction    = 0.10;
static const double kCoolRescueMaxVerifyWarmGain        = 0.08;

bool lookAssistIsCoolDaylightRescueCandidate( const LookAssistStats &stats,
                                              LookAssistScene scene,
                                              int baseTemperature )
{
    if( baseTemperature > kCoolRescueMaxBaseTemperature ) return false;
    // Exclude both Night and ArtificialLights (protects blue club/stage lights even at EV100 8-10).
    if( scene != LookAssistScene::Shade && scene != LookAssistScene::BrightSun ) return false;
    if( stats.hasSceneEv100 && stats.sceneEv100 < kCoolRescueMinDaylightEv100 ) return false;
    if( !stats.hasSceneEv100 && !stats.daylightPictureEvidence && !stats.windowLitInteriorEvidence
     && !stats.manualLensDaylightEvidence )
    {
        if( !std::isfinite( stats.median ) || stats.median < 55.0 || stats.clipLow > 0.25 ) return false;
    }
    if( stats.processedGreenArtifactRatio >= 0.04 || stats.processedMagentaArtifactRatio >= 0.04 )
        return false;
    return true;
}

static bool lookAssistPixelIsCoolLocus( double r, double g, double b, double *outBlueAmber = nullptr )
{
    const double luma = ( 54.0 * r + 183.0 * g + 19.0 * b ) / 256.0;
    const double ba = b - r;
    const double ga = g - ( r + b ) * 0.5;
    if( outBlueAmber ) *outBlueAmber = ba;
    return luma >= 45.0 && luma <= 225.0
        && ba > kCoolRescueMinBlueAmber
        && b >= g - 4.0
        && fabs( ga ) <= qMax( 20.0, ba * 0.40 );
}

static double lookAssistCoolLocusFraction( const LookAssistRenderedPicture &picture, double *outAvgBlueAmber = nullptr )
{
    if( picture.width <= 0 || picture.height <= 0 ) return 1.0;
    const size_t totalPixels = static_cast<size_t>( picture.width ) * static_cast<size_t>( picture.height );
    if( totalPixels == 0 || picture.rgb.size() / 3u < totalPixels ) return 1.0;
    const unsigned char *rgb = picture.rgb.data();
    size_t coolCount = 0;
    double baSum = 0.0;
    for( size_t i = 0; i < totalPixels; ++i )
    {
        double ba = 0.0;
        if( lookAssistPixelIsCoolLocus( rgb[i * 3u + 0u], rgb[i * 3u + 1u], rgb[i * 3u + 2u], &ba ) )
        {
            ++coolCount;
            baSum += ba;
        }
    }
    if( outAvgBlueAmber )
        *outAvgBlueAmber = ( coolCount > 0 ) ? ( baSum / static_cast<double>( coolCount ) ) : 0.0;
    return static_cast<double>( coolCount ) / static_cast<double>( totalPixels );
}

static void refineCoolDaylightFromRenderedPicture( const LookAssistWhiteBalanceRequest &request,
                                                   const LookAssistWhiteBalanceSolveFn &solve,
                                                   LookAssistPreset *preset,
                                                   LookAssistWhiteBalanceResolution *out )
{
    if( !request.stats || !preset || !out || !solve || request.masterScenePass
     || request.rawWidth <= 0 || request.rawHeight <= 0 )
        return;
    // Prefer the isolated display-level renderer (matches live display levels without cache pollution);
    // fall back to renderBalance only when renderTungstenBalance is unset (e.g. unit tests).
    const bool useDisplayRenderer = static_cast<bool>( request.renderTungstenBalance );
    const LookAssistRenderBalanceFn &renderer = useDisplayRenderer ? request.renderTungstenBalance : request.renderBalance;
    if( !renderer ) return;

    const LookAssistStats &stats = *request.stats;
    LookAssistWhiteBalanceBounds window = lookAssistWhiteBalanceBounds( stats, request.scene );
    window.minTemperature = qMax( window.minTemperature, request.minTemperature );
    window.maxTemperature = qMin( window.maxTemperature, request.maxTemperature );
    window.minTint = qMax( window.minTint, request.minTint );
    window.maxTint = qMin( window.maxTint, request.maxTint );
    const int rescueMinTemp = qMax( window.minTemperature,
                                    qMax( kCoolRescueMinTemperature, request.baseTemperature + kCoolRescueMinWarmingDelta ) );
    const int rescueMaxTemp = qMin( window.maxTemperature, kCoolRescueMaxTemperature );
    const int rescueMinTint = qMax( window.minTint, kCoolRescueMinTint );
    const int rescueMaxTint = qMin( window.maxTint, kCoolRescueMaxTint );
    if( rescueMinTemp > rescueMaxTemp || rescueMinTint > rescueMaxTint ) return;

    const double renderExposureStops = useDisplayRenderer
        ? ( preset->exposure / 100.0 + kTungstenDisplayExposureOffset )
        : ( ( request.analysisExposure != LookAssistWhiteBalanceRequest::kLookAssistNoAnalysisExposure
              ? request.analysisExposure : preset->exposure ) / 100.0 );
    const int startTemp = qBound( request.minTemperature, request.baseTemperature, request.maxTemperature );
    const int startTint = qBound( request.minTint, request.baseTint, request.maxTint );

    out->coolDaylightRescueAttempted = true;
    out->coolDaylightRescueReason = QStringLiteral("render-failed");

    LookAssistRenderedPicture basePicture;
    if( !renderer( renderExposureStops, startTemp, startTint, &basePicture )
     || basePicture.width <= 0 || basePicture.height <= 0
     || basePicture.rgb.size() < static_cast<size_t>( basePicture.width ) * static_cast<size_t>( basePicture.height ) * 3u
     || !std::isfinite( basePicture.stats.median ) || basePicture.stats.median < 32.0 )
    {
        return;
    }
    ++out->coolDaylightRescueRenders;

    if( lookAssistPictureHasNeutralSamples( basePicture )
     && std::isfinite( basePicture.stats.balanceR ) && std::isfinite( basePicture.stats.balanceB )
     && fabs( basePicture.stats.balanceB - basePicture.stats.balanceR ) <= 20.0 )
    {
        out->coolDaylightRescueReason = QStringLiteral("already-neutral-at-base");
        return;
    }

    const size_t totalPixels = static_cast<size_t>( basePicture.width ) * static_cast<size_t>( basePicture.height );
    size_t coolLocusCount = 0;
    size_t warmCount = 0;
    size_t purpleNeonCount = 0;
    size_t greenDominantCount = 0;
    double coolBaSum = 0.0;
    const unsigned char *baseRgb = basePicture.rgb.data();
    for( size_t i = 0; i < totalPixels; ++i )
    {
        const double r = baseRgb[i * 3u + 0u];
        const double g = baseRgb[i * 3u + 1u];
        const double b = baseRgb[i * 3u + 2u];
        const double luma = ( 54.0 * r + 183.0 * g + 19.0 * b ) / 256.0;
        const double ga = g - ( r + b ) * 0.5;
        const double sat = qMax( r, qMax( g, b ) ) - qMin( r, qMin( g, b ) );
        if( luma >= 20.0 && luma <= 230.0 )
        {
            if( r > g + 12.0 && b > g + 12.0 && sat >= 24.0 ) ++purpleNeonCount;
            if( g > r + 10.0 && g > b + 10.0 && ga >= 18.0 ) ++greenDominantCount;
        }
        if( lookAssistPixelIsWarmLocus( r, g, b ) ) ++warmCount;
        double coolBa = 0.0;
        if( lookAssistPixelIsCoolLocus( r, g, b, &coolBa ) )
        {
            ++coolLocusCount;
            coolBaSum += coolBa;
        }
    }

    const double baseCoolFraction = static_cast<double>( coolLocusCount ) / static_cast<double>( totalPixels );
    const double baseWarmFraction = static_cast<double>( warmCount ) / static_cast<double>( totalPixels );
    const double purpleNeonFraction = static_cast<double>( purpleNeonCount ) / static_cast<double>( totalPixels );
    const double greenDominantFraction = static_cast<double>( greenDominantCount ) / static_cast<double>( totalPixels );
    out->coolDaylightBaseCoolFraction = baseCoolFraction;

    if( baseCoolFraction < kCoolRescueMinCoolFraction )
    {
        out->coolDaylightRescueReason = QStringLiteral("low-cool-locus-coverage");
        return;
    }
    if( purpleNeonFraction > kCoolRescueMaxPurpleNeonFraction
     || greenDominantFraction > kCoolRescueMaxGreenDominantFraction )
    {
        out->coolDaylightRescueReason = QStringLiteral("colored-lighting-present");
        return;
    }
    if( baseWarmFraction > kCoolRescueMaxWarmFraction )
    {
        out->coolDaylightRescueReason = QStringLiteral("warm-content-present");
        return;
    }

    const double coolAvgBa = coolBaSum / static_cast<double>( coolLocusCount );
    if( !std::isfinite( coolAvgBa ) || coolAvgBa <= kCoolRescueMinBlueAmber )
    {
        out->coolDaylightRescueReason = QStringLiteral("cool-cast-too-mild");
        return;
    }

    const double estimatedMired = lookAssistMired( startTemp ) - ( coolAvgBa / kRefineInitialMiredSlope );
    const int probeMinTemp = qMax( rescueMinTemp, kCoolRescueProbeMinTemperature );
    const int probeMaxTemp = qMin( rescueMaxTemp, kCoolRescueProbeMaxTemperature );
    if( probeMinTemp > probeMaxTemp )
    {
        out->coolDaylightRescueReason = QStringLiteral("empty-probe-window");
        return;
    }
    const int primaryProbeTemp = qBound( probeMinTemp, lookAssistKelvinFromMired( estimatedMired ), probeMaxTemp );
    const int probeTint = qBound( rescueMinTint, startTint, rescueMaxTint );
    const int64_t requiredNeutralGain = qMax<int64_t>(
        qMax<int64_t>( 32, static_cast<int64_t>( totalPixels / 40u ) ),
        static_cast<int64_t>( qMax( 0, basePicture.stats.balanceSamples ) ) * 3 );

    LookAssistAutoWhiteBalancePatch acquiredPatch;
    LookAssistAutoWhiteBalancePatch acquiredProbeSurface;
    LookAssistRenderedPicture acquiredProbePicture;
    int acquiredProbeTemp = primaryProbeTemp;
    int acquiredProbeTint = probeTint;

    auto tryProbe = [&]( int probeTemp, int candidateTint ) -> bool
    {
        LookAssistRenderedPicture probe;
        if( !renderer( renderExposureStops, probeTemp, candidateTint, &probe )
         || !lookAssistSamePictureGeometry( basePicture, probe ) )
        {
            out->coolDaylightRescueReason = QStringLiteral("probe-render-failed");
            return false;
        }
        ++out->coolDaylightRescueRenders;
        if( !lookAssistPictureHasNeutralSamples( probe )
         || static_cast<int64_t>( probe.stats.balanceSamples ) < requiredNeutralGain )
        {
            out->coolDaylightRescueReason = QStringLiteral("probe-insufficient-neutral-gain");
            return false;
        }
        const LookAssistAutoWhiteBalancePatch candidate = findLookAssistAutoWhiteBalancePatch(
            probe.rgb.data(), probe.width, probe.height, probe.downscaleFactor,
            request.rawWidth, request.rawHeight );
        if( !candidate.valid )
        {
            out->coolDaylightRescueReason = QStringLiteral("probe-no-patch");
            return false;
        }
        const LookAssistAutoWhiteBalancePatch baseSurface =
            lookAssistSurfaceAt( basePicture, candidate.thumbnailX, candidate.thumbnailY );
        if( !baseSurface.valid
         || baseSurface.luma < 45.0 || baseSurface.luma > 230.0
         || baseSurface.blueAmberAxis <= kCoolRescueMinBlueAmber )
        {
            out->coolDaylightRescueReason = QStringLiteral("base-surface-not-cool-locus");
            return false;
        }
        acquiredPatch = candidate;
        acquiredProbeSurface = lookAssistSurfaceAt( probe, candidate.thumbnailX, candidate.thumbnailY );
        acquiredProbePicture = std::move( probe );
        acquiredProbeTemp = probeTemp;
        acquiredProbeTint = candidateTint;
        return true;
    };

    bool patchReady = tryProbe( primaryProbeTemp, probeTint );
    if( !patchReady )
    {
        const int fallbackProbeTemp = qBound( probeMinTemp,
                                              ( primaryProbeTemp < 6000 ) ? 6200 : 5400,
                                              probeMaxTemp );
        if( fallbackProbeTemp != primaryProbeTemp )
            patchReady = tryProbe( fallbackProbeTemp, probeTint );
    }
    if( !patchReady ) return;

    auto verifyCandidate = [&]( const LookAssistRenderedPicture &verify, QString *outReason ) -> bool
    {
        const LookAssistAutoWhiteBalancePatch surface =
            lookAssistSurfaceAt( verify, acquiredPatch.thumbnailX, acquiredPatch.thumbnailY );
        if( !surface.valid
         || !std::isfinite( surface.chroma ) || !std::isfinite( surface.blueAmberAxis ) || !std::isfinite( surface.greenAxis )
         || surface.chroma > 14.0 || fabs( surface.blueAmberAxis ) > 12.0 || fabs( surface.greenAxis ) > 8.0 )
        {
            if( outReason ) *outReason = QStringLiteral("verify-surface-not-neutral");
            return false;
        }
        if( !lookAssistPictureHasNeutralSamples( verify )
         || static_cast<int64_t>( verify.stats.balanceSamples ) < requiredNeutralGain )
        {
            if( outReason ) *outReason = QStringLiteral("verify-insufficient-neutral");
            return false;
        }
        const double visG = verify.stats.visibleMeanG - ( ( verify.stats.visibleMeanR + verify.stats.visibleMeanB ) * 0.5 );
        if( !std::isfinite( visG )
         || !std::isfinite( verify.stats.median )
         || !std::isfinite( verify.stats.aboveVideoWhite )
         || verify.stats.aboveVideoWhite > 0.08
         || !std::isfinite( verify.stats.greenArtifactRatio )
         || !std::isfinite( verify.stats.magentaArtifactRatio )
         || !lookAssistPostAppliedBalanceIsVerifiedNeutral( true, verify.stats, visG ) )
        {
            if( outReason ) *outReason = QStringLiteral("verify-not-verified-neutral");
            return false;
        }
        const double verifyCoolFraction = lookAssistCoolLocusFraction( verify );
        out->coolDaylightVerifyCoolFraction = verifyCoolFraction;
        if( !std::isfinite( verifyCoolFraction )
         || verifyCoolFraction > kCoolRescueMaxVerifyCoolFraction
         || verifyCoolFraction > baseCoolFraction * kCoolRescueMaxVerifyCoolRatio )
        {
            if( outReason ) *outReason = QStringLiteral("verify-still-cool");
            return false;
        }
        const double verifyWarmFraction = lookAssistWarmLocusFraction( verify );
        if( !std::isfinite( verifyWarmFraction )
         || verifyWarmFraction > kCoolRescueMaxVerifyWarmFraction
         || verifyWarmFraction > baseWarmFraction + kCoolRescueMaxVerifyWarmGain )
        {
            if( outReason ) *outReason = QStringLiteral("verify-overshot-warm");
            return false;
        }
        return true;
    };

    auto commitRescued = [&]( int finalTemp, int finalTint, const LookAssistRenderedPicture &verifiedPic, const QString &reason )
    {
        out->autoValid = true;
        out->legacyBalance = false;
        out->coolDaylightRescued = true;
        out->coolDaylightRescueReason = reason;
        out->coolDaylightPatch = acquiredPatch;
        out->source = QStringLiteral("rendered-cool-daylight-rescue");
        out->decision = QStringLiteral("accepted");
        out->damping = 1.0;
        out->solvedTemperature = finalTemp;
        out->solvedTint = finalTint;
        out->refineScore = lookAssistBalanceScore( verifiedPic.stats );
        out->refineBlueAmber = verifiedPic.stats.balanceB - verifiedPic.stats.balanceR;
        out->refineGreen = verifiedPic.stats.balanceG - ( ( verifiedPic.stats.balanceR + verifiedPic.stats.balanceB ) * 0.5 );
        preset->temperatureDelta = finalTemp - request.baseTemperature;
        preset->tintDelta = finalTint - request.baseTint;
    };

    int rawSolvedTemp = startTemp;
    int rawSolvedTint = startTint;
    int solveRawX = acquiredPatch.rawX;
    int solveRawY = acquiredPatch.rawY;
    lookAssistMapPatchToRawSolveCoords( acquiredPatch.rawX, acquiredPatch.rawY, request.rawWidth, request.rawHeight,
                                        request.rotated180, &solveRawX, &solveRawY, acquiredPatch.downscaleFactor );
    solve( solveRawX, solveRawY, &rawSolvedTemp, &rawSolvedTint );
    out->candidateTemperature = rawSolvedTemp;
    out->candidateTint = rawSolvedTint;

    QString failReason = QStringLiteral("solver-out-of-daylight-range");
    if( rawSolvedTemp >= rescueMinTemp && rawSolvedTemp <= rescueMaxTemp
     && rawSolvedTint >= rescueMinTint && rawSolvedTint <= rescueMaxTint )
    {
        LookAssistRenderedPicture verify;
        if( renderer( renderExposureStops, rawSolvedTemp, rawSolvedTint, &verify )
         && lookAssistSamePictureGeometry( basePicture, verify ) )
        {
            ++out->coolDaylightRescueRenders;
            if( verifyCandidate( verify, &failReason ) )
            {
                commitRescued( rawSolvedTemp, rawSolvedTint, verify, QStringLiteral("accepted") );
                return;
            }
        }
        else
        {
            out->coolDaylightRescueReason = QStringLiteral("verify-render-failed");
            return;
        }
    }

    // Bounded rendered-picture fallback (at most 2 steps from the verified probe).
    int bestTemp = acquiredProbeTemp;
    int bestTint = acquiredProbeTint;
    LookAssistAutoWhiteBalancePatch bestSurface = acquiredProbeSurface;
    LookAssistRenderedPicture bestPic = std::move( acquiredProbePicture );
    if( verifyCandidate( bestPic, &failReason ) )
    {
        commitRescued( bestTemp, bestTint, bestPic, QStringLiteral("accepted-rendered-fallback") );
        return;
    }
    double miredSlope = kRefineInitialMiredSlope;
    double tintSlope = kRefineInitialTintSlope;
    for( int step = 0; step < kCoolRescueFallbackMaxSteps; ++step )
    {
        const double dMired = qBound( -40.0, -bestSurface.blueAmberAxis / miredSlope, 40.0 );
        const double dTint = qBound( -18.0, -bestSurface.greenAxis / tintSlope, 18.0 );
        const int nextTemp = qBound( rescueMinTemp,
                                     lookAssistKelvinFromMired( lookAssistMired( bestTemp ) + dMired ),
                                     rescueMaxTemp );
        const int nextTint = qBound( rescueMinTint, bestTint + qRound( dTint ), rescueMaxTint );
        if( nextTemp == bestTemp && nextTint == bestTint ) break;
        LookAssistRenderedPicture stepPic;
        if( !renderer( renderExposureStops, nextTemp, nextTint, &stepPic )
         || !lookAssistSamePictureGeometry( basePicture, stepPic ) )
            break;
        ++out->coolDaylightRescueRenders;
        if( verifyCandidate( stepPic, &failReason ) )
        {
            commitRescued( nextTemp, nextTint, stepPic, QStringLiteral("accepted-rendered-fallback") );
            return;
        }
        const LookAssistAutoWhiteBalancePatch stepSurface =
            lookAssistSurfaceAt( stepPic, acquiredPatch.thumbnailX, acquiredPatch.thumbnailY );
        if( !stepSurface.valid ) break;
        const double dMiredSeen = lookAssistMired( nextTemp ) - lookAssistMired( bestTemp );
        if( fabs( dMiredSeen ) >= 3.0 )
        {
            const double seen = ( stepSurface.blueAmberAxis - bestSurface.blueAmberAxis ) / dMiredSeen;
            if( std::isfinite( seen ) && seen > 0.05 && seen < 6.0 ) miredSlope = seen;
        }
        const int dTintSeen = nextTint - bestTint;
        if( qAbs( dTintSeen ) >= 2 )
        {
            const double seen = ( stepSurface.greenAxis - bestSurface.greenAxis ) / static_cast<double>( dTintSeen );
            if( std::isfinite( seen ) && seen < -0.03 && seen > -3.0 ) tintSlope = seen;
        }
        if( lookAssistSurfaceCast( stepSurface ) < lookAssistSurfaceCast( bestSurface ) )
        {
            bestTemp = nextTemp;
            bestTint = nextTint;
            bestSurface = stepSurface;
            bestPic = std::move( stepPic );
        }
    }
    out->coolDaylightRescueReason = failReason;
}

// ---- Render-based indoor fluorescent WB refinement (P1-3) --------------------------------------------
//
// Indoor fluorescent / greenish LED lighting shifts white walls to G > (R+B)/2 by +15..+38, requiring
// magenta tint +25..+58 to neutralize. Previously findLookAssistAutoWhiteBalancePatch rejected greenAxis > 14
// and resolveLookAssistWhiteBalance hard-clamped tint at +18, leaving the room green so post-safety reverted
// to full green. This refiner grants verified magenta headroom up to +60 ONLY for non-daylight indoor scenes
// when the rendered result passes lookAssistPostAppliedBalanceIsVerifiedNeutral with zero green or magenta cast.
static const int    kFluorescentMinTemperature     = 2600;
static const int    kFluorescentMaxTemperature     = 7500;
static const int    kFluorescentMinTint            = -35;
static const int    kFluorescentMaxTint            = 60;
static const int    kFluorescentFallbackMaxSteps   = 2;
static const double kFluorescentMinGreenBias       = 6.0;
static const double kFluorescentMinVisibleGreen    = 8.0;
static const double kFluorescentMinGreenFraction   = 0.12;

bool lookAssistIsFluorescentRefineCandidate( const LookAssistStats &stats,
                                             const LookAssistStats *colorStats,
                                             LookAssistScene scene )
{
    if( lookAssistIsDaylightScene( stats, scene ) || scene == LookAssistScene::BrightSun )
        return false;
    if( stats.hasSceneEv100 && stats.sceneEv100 >= kLookAssistDaylightEv100 )
        return false;
    const LookAssistStats &c = colorStats ? *colorStats : stats;
    if( !std::isfinite( c.median ) || c.median < 24.0 ) return false;
    if( c.magentaArtifactRatio >= 0.03 ) return false;
    const bool neutralGreen =
        lookAssistHasNeutralBalanceSamples( c )
        && std::isfinite( c.balanceR ) && std::isfinite( c.balanceG ) && std::isfinite( c.balanceB )
        && ( c.balanceG - ( ( c.balanceR + c.balanceB ) * 0.5 ) ) >= kFluorescentMinGreenBias;
    const bool visibleGreen =
        c.visibleSamples >= 32
        && std::isfinite( c.visibleMeanR ) && std::isfinite( c.visibleMeanG ) && std::isfinite( c.visibleMeanB )
        && ( c.visibleMeanG - ( ( c.visibleMeanR + c.visibleMeanB ) * 0.5 ) ) >= kFluorescentMinVisibleGreen;
    return neutralGreen || visibleGreen;
}

static void refineFluorescentFromRenderedPicture( const LookAssistWhiteBalanceRequest &request,
                                                  const LookAssistWhiteBalanceSolveFn &solve,
                                                  LookAssistPreset *preset,
                                                  LookAssistWhiteBalanceResolution *out )
{
    if( !request.stats || !preset || !out || !solve || request.masterScenePass
     || request.rawWidth <= 0 || request.rawHeight <= 0 )
        return;
    const LookAssistStats &stats = *request.stats;
    if( lookAssistIsDaylightScene( stats, request.scene ) || request.scene == LookAssistScene::BrightSun )
        return;
    if( stats.hasSceneEv100 && stats.sceneEv100 >= kLookAssistDaylightEv100 )
        return;

    // Prefer the isolated display-level renderer (matches live display levels without cache pollution);
    // fall back to renderBalance only when renderTungstenBalance is unset (e.g. unit tests).
    const bool useDisplayRenderer = static_cast<bool>( request.renderTungstenBalance );
    const LookAssistRenderBalanceFn &renderer = useDisplayRenderer ? request.renderTungstenBalance : request.renderBalance;
    if( !renderer ) return;

    LookAssistWhiteBalanceBounds window = lookAssistWhiteBalanceBounds( stats, request.scene );
    window.minTemperature = qMax( window.minTemperature, request.minTemperature );
    window.maxTemperature = qMin( window.maxTemperature, request.maxTemperature );
    window.minTint = qMax( window.minTint, request.minTint );
    window.maxTint = qMin( window.maxTint, request.maxTint );
    const int flMinTemp = qMax( window.minTemperature, kFluorescentMinTemperature );
    const int flMaxTemp = qMin( window.maxTemperature, kFluorescentMaxTemperature );
    const int flMinTint = qMax( window.minTint, kFluorescentMinTint );
    const int flMaxTint = qMin( window.maxTint, kFluorescentMaxTint );
    if( flMinTemp > flMaxTemp || flMinTint > flMaxTint ) return;

    const double renderExposureStops = useDisplayRenderer
        ? ( preset->exposure / 100.0 + kTungstenDisplayExposureOffset )
        : ( ( request.analysisExposure != LookAssistWhiteBalanceRequest::kLookAssistNoAnalysisExposure
              ? request.analysisExposure : preset->exposure ) / 100.0 );
    const int startTemp = qBound( flMinTemp, request.baseTemperature, flMaxTemp );
    const int startTint = qBound( flMinTint, request.baseTint, flMaxTint );

    out->fluorescentRefineAttempted = true;
    out->fluorescentRefineReason = QStringLiteral("render-failed");

    LookAssistRenderedPicture basePicture;
    if( !renderer( renderExposureStops, startTemp, startTint, &basePicture )
     || basePicture.width <= 0 || basePicture.height <= 0
     || basePicture.rgb.size() < static_cast<size_t>( basePicture.width ) * static_cast<size_t>( basePicture.height ) * 3u
     || !std::isfinite( basePicture.stats.median ) || basePicture.stats.median < 24.0 )
    {
        return;
    }
    ++out->fluorescentRefineRenders;

    const double baseVisG = basePicture.stats.visibleMeanG
                          - ( ( basePicture.stats.visibleMeanR + basePicture.stats.visibleMeanB ) * 0.5 );
    if( std::isfinite( baseVisG )
     && lookAssistPostAppliedBalanceIsVerifiedNeutral( true, basePicture.stats, baseVisG ) )
    {
        out->fluorescentRefineReason = QStringLiteral("already-neutral-at-base");
        return;
    }
    if( basePicture.stats.magentaArtifactRatio >= 0.02 )
    {
        out->fluorescentRefineReason = QStringLiteral("magenta-present-at-base");
        return;
    }

    const bool hasBaseNeutralG = lookAssistHasNeutralBalanceSamples( basePicture.stats )
                              && std::isfinite( basePicture.stats.balanceR )
                              && std::isfinite( basePicture.stats.balanceG )
                              && std::isfinite( basePicture.stats.balanceB );
    const double baseNeutralG = hasBaseNeutralG
        ? ( basePicture.stats.balanceG - ( ( basePicture.stats.balanceR + basePicture.stats.balanceB ) * 0.5 ) )
        : 0.0;
    const double baseGreenBias = hasBaseNeutralG ? qMax( baseNeutralG, baseVisG ) : baseVisG;
    if( !std::isfinite( baseGreenBias ) || baseGreenBias < kFluorescentMinGreenBias )
    {
        out->fluorescentRefineReason = QStringLiteral("not-greenish-at-base");
        return;
    }

    const size_t totalPixels = static_cast<size_t>( basePicture.width ) * static_cast<size_t>( basePicture.height );
    size_t greenNeutralCount = 0;
    const unsigned char *baseRgb = basePicture.rgb.data();
    for( size_t i = 0; i < totalPixels; ++i )
    {
        const double r = baseRgb[i * 3u + 0u];
        const double g = baseRgb[i * 3u + 1u];
        const double b = baseRgb[i * 3u + 2u];
        const double luma = ( 54.0 * r + 183.0 * g + 19.0 * b ) / 256.0;
        const double ga = g - ( r + b ) * 0.5;
        const double ba = b - r;
        if( luma >= 45.0 && luma <= 225.0 && ga >= 8.0 && fabs( ba ) <= qMax( 28.0, ga * 1.4 ) )
            ++greenNeutralCount;
    }
    const double greenNeutralFraction = static_cast<double>( greenNeutralCount ) / static_cast<double>( totalPixels );
    if( greenNeutralFraction < kFluorescentMinGreenFraction )
    {
        out->fluorescentRefineReason = QStringLiteral("low-green-locus-coverage");
        return;
    }

    const int probeTint = qBound( qMin( flMaxTint, startTint + 10 ),
                                  startTint + qRound( -baseGreenBias / kRefineInitialTintSlope ),
                                  flMaxTint );
    if( probeTint <= startTint )
    {
        out->fluorescentRefineReason = QStringLiteral("empty-tint-headroom");
        return;
    }

    LookAssistRenderedPicture probePicture;
    if( !renderer( renderExposureStops, startTemp, probeTint, &probePicture )
     || !lookAssistSamePictureGeometry( basePicture, probePicture ) )
    {
        out->fluorescentRefineReason = QStringLiteral("probe-render-failed");
        return;
    }
    ++out->fluorescentRefineRenders;

    if( !lookAssistPictureHasNeutralSamples( probePicture ) )
    {
        out->fluorescentRefineReason = QStringLiteral("probe-no-neutral-samples");
        return;
    }
    const double probeNeutralG = probePicture.stats.balanceG
                               - ( ( probePicture.stats.balanceR + probePicture.stats.balanceB ) * 0.5 );
    if( !std::isfinite( probeNeutralG ) || fabs( probeNeutralG ) >= fabs( baseGreenBias ) - 3.0 )
    {
        out->fluorescentRefineReason = QStringLiteral("probe-did-not-reduce-green");
        return;
    }

    LookAssistAutoWhiteBalancePatch acquiredPatch = findLookAssistAutoWhiteBalancePatch(
        probePicture.rgb.data(), probePicture.width, probePicture.height, probePicture.downscaleFactor,
        request.rawWidth, request.rawHeight );
    if( !acquiredPatch.valid )
    {
        acquiredPatch = findLookAssistFluorescentWhiteBalancePatch(
            probePicture.rgb.data(), probePicture.width, probePicture.height, probePicture.downscaleFactor,
            request.rawWidth, request.rawHeight );
    }
    if( !acquiredPatch.valid )
    {
        out->fluorescentRefineReason = QStringLiteral("probe-no-patch");
        return;
    }
    const LookAssistAutoWhiteBalancePatch baseSurface =
        lookAssistSurfaceAt( basePicture, acquiredPatch.thumbnailX, acquiredPatch.thumbnailY );
    if( !baseSurface.valid
     || baseSurface.luma < 55.0 || baseSurface.luma > 230.0
     || baseSurface.greenAxis < kFluorescentMinGreenBias
     || fabs( baseSurface.blueAmberAxis ) > 34.0 )
    {
        out->fluorescentRefineReason = QStringLiteral("base-surface-not-green-locus");
        return;
    }

    auto verifyCandidate = [&]( const LookAssistRenderedPicture &verify, QString *outReason ) -> bool
    {
        const LookAssistAutoWhiteBalancePatch surface =
            lookAssistSurfaceAt( verify, acquiredPatch.thumbnailX, acquiredPatch.thumbnailY );
        if( !surface.valid
         || !std::isfinite( surface.chroma ) || !std::isfinite( surface.blueAmberAxis ) || !std::isfinite( surface.greenAxis )
         || surface.chroma > 14.0 || fabs( surface.blueAmberAxis ) > 12.0 || fabs( surface.greenAxis ) > 8.0 )
        {
            if( outReason ) *outReason = QStringLiteral("verify-surface-not-neutral");
            return false;
        }
        const double visG = verify.stats.visibleMeanG - ( ( verify.stats.visibleMeanR + verify.stats.visibleMeanB ) * 0.5 );
        if( !std::isfinite( visG )
         || fabs( visG ) >= 6.0
         || verify.stats.greenArtifactRatio >= 0.04
         || verify.stats.magentaArtifactRatio >= 0.02
         || !lookAssistPostAppliedBalanceIsVerifiedNeutral( true, verify.stats, visG ) )
        {
            if( outReason ) *outReason = QStringLiteral("verify-cast-rejected");
            return false;
        }
        return true;
    };

    auto commitFluorescent = [&]( int finalTemp, int finalTint, const LookAssistRenderedPicture &verifiedPic, const QString &reason )
    {
        out->autoValid = true;
        out->fluorescentRefined = true;
        out->fluorescentRefineReason = reason;
        out->fluorescentPatch = acquiredPatch;
        out->source = QStringLiteral("rendered-fluorescent-patch");
        out->decision = QStringLiteral("accepted");
        out->damping = 1.0;
        out->solvedTemperature = finalTemp;
        out->solvedTint = finalTint;
        out->refineScore = lookAssistBalanceScore( verifiedPic.stats );
        out->refineBlueAmber = verifiedPic.stats.balanceB - verifiedPic.stats.balanceR;
        out->refineGreen = verifiedPic.stats.balanceG - ( ( verifiedPic.stats.balanceR + verifiedPic.stats.balanceB ) * 0.5 );
        preset->temperatureDelta = finalTemp - request.baseTemperature;
        preset->tintDelta = finalTint - request.baseTint;
    };

    int rawSolvedTemp = startTemp;
    int rawSolvedTint = startTint;
    int solveRawX = acquiredPatch.rawX;
    int solveRawY = acquiredPatch.rawY;
    lookAssistMapPatchToRawSolveCoords( acquiredPatch.rawX, acquiredPatch.rawY, request.rawWidth, request.rawHeight,
                                        request.rotated180, &solveRawX, &solveRawY, acquiredPatch.downscaleFactor );
    solve( solveRawX, solveRawY, &rawSolvedTemp, &rawSolvedTint );
    out->candidateTemperature = rawSolvedTemp;
    out->candidateTint = rawSolvedTint;

    QString failReason = QStringLiteral("solver-out-of-fluorescent-range");
    const int solvedTemp = qBound( flMinTemp, rawSolvedTemp, flMaxTemp );
    const int solvedTint = qBound( flMinTint, rawSolvedTint, flMaxTint );
    if( rawSolvedTemp != kLookAssistWhiteBalanceRejectedTemp && solvedTint > startTint )
    {
        LookAssistRenderedPicture verify;
        if( renderer( renderExposureStops, solvedTemp, solvedTint, &verify )
         && lookAssistSamePictureGeometry( basePicture, verify ) )
        {
            ++out->fluorescentRefineRenders;
            if( verifyCandidate( verify, &failReason ) )
            {
                commitFluorescent( solvedTemp, solvedTint, verify, QStringLiteral("accepted") );
                return;
            }
        }
        else
        {
            out->fluorescentRefineReason = QStringLiteral("verify-render-failed");
            return;
        }
    }

    int bestTemp = startTemp;
    int bestTint = probeTint;
    LookAssistAutoWhiteBalancePatch bestSurface = lookAssistSurfaceAt( probePicture, acquiredPatch.thumbnailX, acquiredPatch.thumbnailY );
    LookAssistRenderedPicture bestPic = std::move( probePicture );
    if( verifyCandidate( bestPic, &failReason ) )
    {
        commitFluorescent( bestTemp, bestTint, bestPic, QStringLiteral("accepted-rendered-fallback") );
        return;
    }
    double miredSlope = kRefineInitialMiredSlope;
    double tintSlope = kRefineInitialTintSlope;
    for( int step = 0; step < kFluorescentFallbackMaxSteps; ++step )
    {
        const double dMired = qBound( -35.0, -bestSurface.blueAmberAxis / miredSlope, 35.0 );
        const double dTint = qBound( -18.0, -bestSurface.greenAxis / tintSlope, 22.0 );
        const int nextTemp = qBound( flMinTemp,
                                     lookAssistKelvinFromMired( lookAssistMired( bestTemp ) + dMired ),
                                     flMaxTemp );
        const int nextTint = qBound( flMinTint, bestTint + qRound( dTint ), flMaxTint );
        if( nextTemp == bestTemp && nextTint == bestTint ) break;
        LookAssistRenderedPicture stepPic;
        if( !renderer( renderExposureStops, nextTemp, nextTint, &stepPic )
         || !lookAssistSamePictureGeometry( basePicture, stepPic ) )
            break;
        ++out->fluorescentRefineRenders;
        if( verifyCandidate( stepPic, &failReason ) )
        {
            commitFluorescent( nextTemp, nextTint, stepPic, QStringLiteral("accepted-rendered-fallback") );
            return;
        }
        const LookAssistAutoWhiteBalancePatch stepSurface =
            lookAssistSurfaceAt( stepPic, acquiredPatch.thumbnailX, acquiredPatch.thumbnailY );
        if( !stepSurface.valid ) break;
        const int dTintSeen = nextTint - bestTint;
        if( qAbs( dTintSeen ) >= 2 )
        {
            const double seen = ( stepSurface.greenAxis - bestSurface.greenAxis ) / static_cast<double>( dTintSeen );
            if( std::isfinite( seen ) && seen < -0.03 && seen > -3.0 ) tintSlope = seen;
        }
        if( lookAssistSurfaceCast( stepSurface ) < lookAssistSurfaceCast( bestSurface ) )
        {
            bestTemp = nextTemp;
            bestTint = nextTint;
            bestSurface = stepSurface;
            bestPic = std::move( stepPic );
        }
    }
    out->fluorescentRefineReason = failReason;
}

// The INITIAL patch of a corroborated daylight clip: the consumer found it on the picture rendered at the EXISTING
// processing white balance, so on its own that picture says nothing about what the surface IS -- a surface that is
// blue at the camera's as-shot balance can be made near-neutral by an existing / custom balance, and would then be
// solved undamped to the daylight rail (sol, PR #222 r2: 9800 K / -20 where master's damped solve gives 8470 K / -13).
// So it is judged exactly as the refinement judges a surface it found: near-neutral and off the blue locus in the
// picture rendered at the AS-SHOT prior (clamped into the daylight window), and -- the SAME pixel -- still
// near-neutral at the solution and no more cast than where it was found. Anything else, including "cannot be
// asked" (no renderer, the narrowing switch off, no as-shot balance, a patch that is not a pixel of that picture),
// is NOT believed: the clip takes MASTER's path. Returns true only for a verified surface.
static bool lookAssistSurfaceIsNeutral( const LookAssistAutoWhiteBalancePatch &surface );
static bool initialDaylightPatchIsVerified( const LookAssistWhiteBalanceRequest &request,
                                            const LookAssistPreset &preset,
                                            int solvedTemperature,
                                            int solvedTint,
                                            LookAssistWhiteBalanceResolution *out )
{
    out->initialPatchChecked = true;
    const LookAssistAutoWhiteBalancePatch &patch = request.patch;
    if( !request.refineWithoutPatch || !request.renderBalance || !request.stats
     || request.rawWidth <= 0 || request.rawHeight <= 0 )
        return false;

    LookAssistWhiteBalanceBounds window = lookAssistWhiteBalanceBounds( *request.stats, request.scene );
    window.minTemperature = qMax( window.minTemperature, request.minTemperature );
    window.maxTemperature = qMin( window.maxTemperature, request.maxTemperature );
    window.minTint = qMax( window.minTint, request.minTint );
    window.maxTint = qMin( window.maxTint, request.maxTint );
    if( window.minTemperature > window.maxTemperature || window.minTint > window.maxTint ) return false;

    int priorTemperature = request.baseTemperature;
    int priorTint = request.baseTint;
    if( !lookAssistAsShotPrior( *request.stats, request.scene, &priorTemperature, &priorTint ) ) return false;
    priorTemperature = qBound( window.minTemperature, priorTemperature, window.maxTemperature );
    priorTint = qBound( window.minTint, priorTint, window.maxTint );

    // the planned exposure the consumer's picture was rendered at
    const double exposureStops = ( request.analysisExposure != LookAssistWhiteBalanceRequest::kLookAssistNoAnalysisExposure
                                   ? request.analysisExposure : preset.exposure ) / 100.0;
    LookAssistRenderedPicture base;
    if( !request.renderBalance( exposureStops, priorTemperature, priorTint, &base ) || base.stats.median <= 0.0 ) return false;
    // The patch must be a pixel of this very picture: the thumbnail geometry is the one the patch was found in.
    if( base.width <= 0 || base.height <= 0 || base.downscaleFactor <= 0
     || base.rgb.size() < (size_t)base.width * (size_t)base.height * 3u
     || patch.thumbnailX < 0 || patch.thumbnailX >= base.width
     || patch.thumbnailY < 0 || patch.thumbnailY >= base.height
     || patch.rawX != qBound( 0, patch.thumbnailX * base.downscaleFactor + base.downscaleFactor / 2, request.rawWidth - 1 )
     || patch.rawY != qBound( 0, patch.thumbnailY * base.downscaleFactor + base.downscaleFactor / 2, request.rawHeight - 1 ) )
        return false;

    const LookAssistAutoWhiteBalancePatch baseSurface = lookAssistSurfaceAt( base, patch.thumbnailX, patch.thumbnailY );
    out->initialPatchBaseChroma = baseSurface.chroma;
    out->initialPatchBaseBlueAmber = baseSurface.blueAmberAxis;
    if( !lookAssistDaylightPatchIsNeutralEnough( baseSurface ) ) { out->initialPatchRefusedAtBase = true; return false; }

    // The balance that would be applied: the solution inside the daylight window.
    const int appliedTemperature = qBound( window.minTemperature, solvedTemperature, window.maxTemperature );
    const int appliedTint = qBound( window.minTint, solvedTint, window.maxTint );
    LookAssistRenderedPicture verify;
    if( !request.renderBalance( exposureStops, appliedTemperature, appliedTint, &verify ) || !lookAssistSamePictureGeometry( base, verify ) )
        return false;
    const LookAssistAutoWhiteBalancePatch solutionSurface = lookAssistSurfaceAt( verify, patch.thumbnailX, patch.thumbnailY );
    out->initialPatchFinalChroma = solutionSurface.valid ? solutionSurface.chroma : 0.0;
    // Chroma is whole 8-bit steps, so a sub-unit slack forbids any rise; a surface strictly inside the dead band at the
    // solution carries no added cast and is forgiven ONE step of rise, no more. The band alone admits chroma 2 (140/142/141:
    // B-R +1, G +1.5), which from a chroma-0 find is two steps and refused (LOOK-ASSIST-STRICT-NEUTRAL-CHROMA2-PIN-1).
    return solutionSurface.valid
        && lookAssistDaylightPatchIsNeutralEnough( solutionSurface )
        && ( solutionSurface.chroma <= patch.chroma + kRefineVerifyChromaSlack
          || ( lookAssistSurfaceIsNeutral( solutionSurface ) && solutionSurface.chroma <= patch.chroma + 1.0 ) );
}

LookAssistWhiteBalanceResolution resolveLookAssistWhiteBalance( const LookAssistWhiteBalanceRequest &request,
                                                                const LookAssistWhiteBalanceSolveFn &solve,
                                                                LookAssistPreset *preset )
{
    LookAssistWhiteBalanceResolution out;
    if( !request.stats || !preset ) return out;
    const LookAssistStats &stats = *request.stats;
    const LookAssistAutoWhiteBalancePatch &patch = request.patch;
    // The colour-balance default the preset arrives with is MASTER's balance for a clip with no trusted patch
    // (presetForLookAssistScene's statistics-based deltas); the fallback below restores exactly it.
    const int masterTemperatureDelta = preset->temperatureDelta;
    const int masterTintDelta = preset->tintDelta;
    const int baseTemperature = request.baseTemperature;
    const int baseTint = request.baseTint;
    const bool undamped = lookAssistDaylightSolveIsUndamped( stats, request.scene, request.solvedOnProcessedPicture );

    int solvedTemperature = baseTemperature;
    int solvedTint = baseTint;
    bool initialTintClampedAtPositiveRail = false;
    bool verifiedExtendedFluorescentTint = false;
    bool rawCoolRejected = false;
    bool patchSolveRejected = false;
    if( patch.valid )
    {
        out.source = request.solvedOnProcessedPicture ? QStringLiteral("processed-neutral-patch")
                                                      : QStringLiteral("raw-neutral-patch");
        out.decision = QStringLiteral("candidate");
        if( solve )
        {
            int solveRawX = patch.rawX;
            int solveRawY = patch.rawY;
            lookAssistMapPatchToRawSolveCoords( patch.rawX, patch.rawY, request.rawWidth, request.rawHeight,
                                                request.rotated180 && request.solvedOnProcessedPicture,
                                                &solveRawX, &solveRawY, patch.downscaleFactor );
            solve( solveRawX, solveRawY, &solvedTemperature, &solvedTint );
            if( solvedTemperature == kLookAssistWhiteBalanceRejectedTemp )
            {
                patchSolveRejected = true;
                solvedTemperature = baseTemperature;
                solvedTint = baseTint;
            }
        }
        if( patchSolveRejected )
        {
            out.source = QStringLiteral("rejected-solver-patch");
            out.decision = QStringLiteral("rejected-patch");
            out.candidateTemperature = baseTemperature;
            out.candidateTint = baseTint;
            out.solvedTemperature = baseTemperature;
            out.solvedTint = baseTint;
        }
        else
        {
        solvedTemperature = qBound( request.minTemperature, solvedTemperature, request.maxTemperature );
        solvedTint = qBound( request.minTint, solvedTint, request.maxTint );
        const int rawSolvedTintBeforeRail = solvedTint;
        int positiveTintRail = 18;
        // Indoor fluorescent/artificial lighting can require magenta tint +20..+60; unlock extended headroom ONLY
        // when not in masterScenePass and not daylight-EV, for fluorescent candidates OR ArtificialLights clips
        // whose initial patch hits the +18 tint rail, and ONLY when verified neutral on both frame and solved surface.
        if( !request.masterScenePass
         && rawSolvedTintBeforeRail > 18
         && !lookAssistIsDaylightScene( stats, request.scene )
         && request.scene != LookAssistScene::BrightSun
         && !( stats.hasSceneEv100 && stats.sceneEv100 >= kLookAssistDaylightEv100 )
         && ( request.scene == LookAssistScene::ArtificialLights
           || lookAssistIsFluorescentRefineCandidate( stats, request.colorStats, request.scene ) ) )
        {
            const bool useDisplayRenderer = static_cast<bool>( request.renderTungstenBalance );
            const LookAssistRenderBalanceFn &renderer = useDisplayRenderer ? request.renderTungstenBalance : request.renderBalance;
            if( renderer )
            {
                const int candidateExtendedTint = qBound( request.minTint,
                                                          qMin( rawSolvedTintBeforeRail, kFluorescentMaxTint ),
                                                          request.maxTint );
                const double verifyExposureStops = useDisplayRenderer
                    ? ( preset->exposure / 100.0 + kTungstenDisplayExposureOffset )
                    : ( ( request.analysisExposure != LookAssistWhiteBalanceRequest::kLookAssistNoAnalysisExposure
                          ? request.analysisExposure : preset->exposure ) / 100.0 );
                LookAssistRenderedPicture verifyPic;
                if( renderer( verifyExposureStops, solvedTemperature, candidateExtendedTint, &verifyPic )
                 && std::isfinite( verifyPic.stats.median ) && verifyPic.stats.median > 0.0
                 && std::isfinite( verifyPic.stats.aboveVideoWhite ) && verifyPic.stats.aboveVideoWhite <= 0.08 )
                {
                    const double visG = verifyPic.stats.visibleMeanG
                                      - ( ( verifyPic.stats.visibleMeanR + verifyPic.stats.visibleMeanB ) * 0.5 );
                    int verifyThumbX = -1;
                    int verifyThumbY = -1;
                    if( request.solvedOnProcessedPicture
                     && verifyPic.downscaleFactor > 0
                     && patch.downscaleFactor == verifyPic.downscaleFactor )
                    {
                        verifyThumbX = patch.thumbnailX;
                        verifyThumbY = patch.thumbnailY;
                    }
                    else if( verifyPic.downscaleFactor > 0
                          && request.rawWidth > 0 && request.rawHeight > 0
                          && patch.rawX >= 0 && patch.rawX < request.rawWidth
                          && patch.rawY >= 0 && patch.rawY < request.rawHeight )
                    {
                        // Map patch into unrotated sensor coordinates first, then into verifyPic's grid/orientation.
                        int sensorX = patch.rawX;
                        int sensorY = patch.rawY;
                        lookAssistMapPatchToRawSolveCoords(
                            patch.rawX, patch.rawY, request.rawWidth, request.rawHeight,
                            request.rotated180 && request.solvedOnProcessedPicture,
                            &sensorX, &sensorY, patch.downscaleFactor );
                        const int verifyExtentW = ( request.rawWidth / verifyPic.downscaleFactor ) * verifyPic.downscaleFactor;
                        const int verifyExtentH = ( request.rawHeight / verifyPic.downscaleFactor ) * verifyPic.downscaleFactor;
                        if( sensorX >= 0 && sensorX < verifyExtentW && sensorY >= 0 && sensorY < verifyExtentH )
                        {
                            int verifyRawX = sensorX;
                            int verifyRawY = sensorY;
                            if( request.rotated180 )
                            {
                                lookAssistMapPatchToRawSolveCoords(
                                    sensorX, sensorY, request.rawWidth, request.rawHeight,
                                    true, &verifyRawX, &verifyRawY, verifyPic.downscaleFactor );
                            }
                            verifyThumbX = verifyRawX / verifyPic.downscaleFactor;
                            verifyThumbY = verifyRawY / verifyPic.downscaleFactor;
                        }
                    }
                    const LookAssistAutoWhiteBalancePatch patchSurface =
                        ( verifyThumbX >= 0 && verifyThumbX < verifyPic.width
                       && verifyThumbY >= 0 && verifyThumbY < verifyPic.height )
                        ? lookAssistSurfaceAt( verifyPic, verifyThumbX, verifyThumbY )
                        : LookAssistAutoWhiteBalancePatch();
                    const bool surfaceNeutral = patchSurface.valid
                                             && std::isfinite( patchSurface.chroma )
                                             && std::isfinite( patchSurface.blueAmberAxis )
                                             && std::isfinite( patchSurface.greenAxis )
                                             && patchSurface.chroma <= 14.0
                                             && fabs( patchSurface.blueAmberAxis ) <= 12.0
                                             && fabs( patchSurface.greenAxis ) <= 8.0;
                    if( std::isfinite( visG )
                     && surfaceNeutral
                     && lookAssistPostAppliedBalanceIsVerifiedNeutral( true, verifyPic.stats, visG ) )
                    {
                        positiveTintRail = kFluorescentMaxTint;
                        verifiedExtendedFluorescentTint = true;
                    }
                }
            }
            if( positiveTintRail == 18 ) initialTintClampedAtPositiveRail = true;
        }
        solvedTint = qBound( -35, solvedTint, positiveTintRail );   // the solver's own rails, extended only when verified
        out.candidateTemperature = solvedTemperature;
        out.candidateTint = solvedTint;
        const bool stable = verifiedExtendedFluorescentTint
                         || lookAssistAutoWhiteBalanceSolutionIsStable( patch, baseTemperature, baseTint,
                                                                        solvedTemperature, solvedTint, undamped );
        // An undamped daylight solve is believed only for a surface verified at the as-shot balance and at the
        // solution; otherwise nothing is accepted here and the clip takes master's path (damped solve, legacy walk).
        const bool refused = stable && undamped
                          && !initialDaylightPatchIsVerified( request, *preset, solvedTemperature, solvedTint, &out );
        if( refused )
        {
            out.initialPatchRefused = true;
            out.source = QStringLiteral("rejected-unverified-surface");
            out.decision = QStringLiteral("rejected-unverified");
        }
        else if( stable )
        {
            out.damping = ( undamped || verifiedExtendedFluorescentTint )
                ? 1.0
                : lookAssistAutoWhiteBalanceDampingFactor( patch, baseTemperature, baseTint,
                                                           solvedTemperature, solvedTint, request.scene );
            QString acceptedDecision = QStringLiteral("accepted");
            if( out.damping < 0.999 )
            {
                solvedTemperature = qBound( request.minTemperature,
                                            baseTemperature + qRound( ( solvedTemperature - baseTemperature ) * out.damping ),
                                            request.maxTemperature );
                solvedTint = qBound( request.minTint,
                                     baseTint + qRound( ( solvedTint - baseTint ) * out.damping ),
                                     request.maxTint );
                acceptedDecision = QStringLiteral("accepted-damped");
            }

            // Guard 1: Never allow an unverified raw-neutral-patch alone to slam temperature > 1000 K
            // below daylight (< 4800 K). Clipped/near-clipped Bayer highlights have R==G==B (chroma==0)
            // in the raw thumbnail and slam the raw solver to 2300 K (-3700 K). Verify on a rendered
            // picture when available; reject if unverified or if the render exhibits a blue cast.
            const bool useDisplayRenderer = static_cast<bool>( request.renderTungstenBalance );
            const LookAssistRenderBalanceFn &verifyRenderer =
                useDisplayRenderer ? request.renderTungstenBalance : request.renderBalance;
            const double verifyExposureStops = useDisplayRenderer
                ? ( preset->exposure / 100.0 + kTungstenDisplayExposureOffset )
                : ( ( request.analysisExposure != LookAssistWhiteBalanceRequest::kLookAssistNoAnalysisExposure
                      ? request.analysisExposure : preset->exposure ) / 100.0 );
            bool verifyPicValid = false;
            LookAssistRenderedPicture verifyPic;
            const bool rawPatchLargeCoolingBelowDaylight =
                !request.solvedOnProcessedPicture
                && solvedTemperature < 4800
                && ( solvedTemperature - baseTemperature ) < -1000;
            if( rawPatchLargeCoolingBelowDaylight )
            {
                if( !verifyRenderer || request.masterScenePass )
                {
                    rawCoolRejected = true;
                    out.source = QStringLiteral("rejected-unverified-raw-cool");
                    out.decision = QStringLiteral("rejected-unverified");
                }
                else
                {
                    verifyPicValid = verifyRenderer( verifyExposureStops, solvedTemperature, solvedTint, &verifyPic )
                                  && verifyPic.stats.visibleSamples >= 32;
                    const int proposedDelta = solvedTemperature - baseTemperature;
                    const bool verifyHasNeutral = lookAssistPictureHasNeutralSamples( verifyPic );
                    const bool blueCastAtCandidate =
                        !verifyPicValid
                        || lookAssistHasGlobalBlueCast( true, verifyPic.stats, proposedDelta, solvedTemperature, verifyHasNeutral )
                        || ( verifyHasNeutral
                             && std::isfinite( verifyPic.stats.balanceR )
                             && std::isfinite( verifyPic.stats.balanceB )
                             && ( verifyPic.stats.balanceB - verifyPic.stats.balanceR ) >= 6.0 )
                        || ( !verifyHasNeutral
                             && std::isfinite( verifyPic.stats.visibleMeanR )
                             && std::isfinite( verifyPic.stats.visibleMeanB )
                             && ( verifyPic.stats.visibleMeanB - verifyPic.stats.visibleMeanR ) >= 10.0 );
                    if( blueCastAtCandidate )
                    {
                        rawCoolRejected = true;
                        out.source = QStringLiteral("rejected-raw-patch-blue-cast");
                        out.decision = QStringLiteral("rejected-blue-cast");
                    }
                }
            }

            // Guard 2 (night-headlight extreme negative tint): on non-daylight Night / ArtificialLights
            // clips, if the solver slams negative green tint (<= -24) and the rendered picture trips a
            // green warning, retry with neutral base tint (typically 0) and adopt it when verified clean.
            if( !rawCoolRejected
             && !request.masterScenePass
             && !undamped
             && ( request.scene == LookAssistScene::Night || request.scene == LookAssistScene::ArtificialLights )
             && solvedTemperature < baseTemperature
             && solvedTint <= -24
             && verifyRenderer )
            {
                if( !verifyPicValid )
                {
                    verifyPicValid = verifyRenderer( verifyExposureStops, solvedTemperature, solvedTint, &verifyPic )
                                  && verifyPic.stats.visibleSamples >= 32;
                }
                if( verifyPicValid )
                {
                    const double checkVisG = verifyPic.stats.visibleMeanG
                                           - ( ( verifyPic.stats.visibleMeanR + verifyPic.stats.visibleMeanB ) * 0.5 );
                    const double checkBalBA = verifyPic.stats.balanceB - verifyPic.stats.balanceR;
                    const QString checkWarning = lookAssistColorCastWarning(
                        true, verifyPic.stats, checkVisG, solvedTemperature, checkBalBA,
                        true, LookAssistFlavor::Classic, solvedTemperature - baseTemperature );
                    if( checkWarning == QStringLiteral("localized-green-artifact")
                     || checkWarning == QStringLiteral("global-green-cast") )
                    {
                        const int retryTint = qBound( request.minTint, baseTint, request.maxTint );
                        if( retryTint != solvedTint )
                        {
                            LookAssistRenderedPicture retryPic;
                            if( verifyRenderer( verifyExposureStops, solvedTemperature, retryTint, &retryPic )
                             && retryPic.stats.median > 0.0
                             && retryPic.stats.visibleSamples >= 32 )
                            {
                                const double retryVisG = retryPic.stats.visibleMeanG
                                                       - ( ( retryPic.stats.visibleMeanR + retryPic.stats.visibleMeanB ) * 0.5 );
                                const double retryBalBA = retryPic.stats.balanceB - retryPic.stats.balanceR;
                                const QString retryWarning = lookAssistColorCastWarning(
                                    true, retryPic.stats, retryVisG, solvedTemperature, retryBalBA,
                                    true, LookAssistFlavor::Classic, solvedTemperature - baseTemperature );
                                const bool retryClean =
                                    retryWarning != QStringLiteral("localized-green-artifact")
                                    && retryWarning != QStringLiteral("global-green-cast")
                                    && retryWarning != QStringLiteral("global-magenta-cast")
                                    && retryWarning != QStringLiteral("global-blue-cast")
                                    && !lookAssistHasGlobalBlueCast( true, retryPic.stats,
                                                                     solvedTemperature - baseTemperature,
                                                                     solvedTemperature,
                                                                     lookAssistPictureHasNeutralSamples( retryPic ) )
                                    && !lookAssistColorCastShouldFailClosed(
                                           retryWarning,
                                           retryPic.stats.greenArtifactRatio,
                                           retryPic.stats.greenArtifactMeanAxis,
                                           retryVisG,
                                           true );
                                if( retryClean )
                                {
                                    solvedTint = retryTint;
                                    acceptedDecision = QStringLiteral("accepted-tint-neutralized");
                                }
                            }
                        }
                    }
                }
            }

            if( !rawCoolRejected )
            {
                out.decision = acceptedDecision;
                preset->temperatureDelta = solvedTemperature - baseTemperature;
                preset->tintDelta = solvedTint - baseTint;
                out.autoValid = true;
            }
        }
        else
        {
            out.source = QStringLiteral("rejected-extreme-color-cast");
            out.decision = QStringLiteral("rejected-unstable");
        }
        out.solvedTemperature = solvedTemperature;
        out.solvedTint = solvedTint;
        }
    }
    // Corroborated daylight and no trusted patch. Only a surface VERIFIED on the rendered picture (see the
    // refinement) may move the white balance; with none -- or with the narrowing switch off, or no renderer
    // to ask -- the balance is MASTER's: its colour-balance default, followed (GUI) by its legacy post-balance
    // walk. Never the as-shot prior alone: that was measured worse than master's look in the real app.
    const bool daylightWithoutPatch = !out.autoValid && lookAssistIsDaylightScene( stats, request.scene );
    // An initial patch that was refused is master's path outright: the refinement is not a second chance for it.
    const bool canRefine = daylightWithoutPatch
                        && !out.initialPatchRefused
                        && lookAssistDaylightNeedsRenderedRefinement( stats, request.scene, out, request.refineWithoutPatch )
                        && static_cast<bool>( request.renderBalance );
    if( canRefine )
    {
        // The as-shot prior is the START of the refinement: the unstepped base picture is rendered there.
        int priorTemperature = baseTemperature;
        int priorTint = baseTint;
        if( lookAssistAsShotPrior( stats, request.scene, &priorTemperature, &priorTint ) )
        {
            preset->temperatureDelta = priorTemperature - baseTemperature;
            preset->tintDelta = priorTint - baseTint;
        }
        lookAssistFinalizeWhiteBalance( request, preset, &out );
        refineLookAssistDaylightWhiteBalance( request, solve, preset, &out );
    }
    if( daylightWithoutPatch && !out.autoValid )
    {
        preset->temperatureDelta = masterTemperatureDelta;
        preset->tintDelta = masterTintDelta;
        out.legacyBalance = true;
        out.source = QStringLiteral("master-balance");
        out.decision = QStringLiteral("legacy");
    }

    const bool canRefineTungsten = !out.autoValid
                                && ( !patch.valid || rawCoolRejected || patchSolveRejected )
                                && !daylightWithoutPatch
                                && lookAssistIsTungstenRefineCandidate( stats, request.scene, baseTemperature )
                                && static_cast<bool>( request.renderTungstenBalance )
                                && static_cast<bool>( solve )
                                && request.rawWidth > 0
                                && request.rawHeight > 0;
    if( canRefineTungsten )
    {
        refineTungstenFromRenderedPicture( request, solve, preset, &out );
    }

    const bool residualAmberHint =
        ( request.colorStats
          && lookAssistHasNeutralBalanceSamples( *request.colorStats )
          && ( request.colorStats->balanceB - request.colorStats->balanceR ) <= -6.0 )
        || ( patch.valid && patch.blueAmberAxis <= -6.0 );
    const bool canRefineResidualAmberTungsten =
        !request.masterScenePass
        && out.autoValid
        && !out.tungstenRefined
        && !daylightWithoutPatch
        && solvedTemperature >= kTungstenMinBaseTemperature
        && residualAmberHint
        && lookAssistIsTungstenRefineCandidate( stats, request.scene, baseTemperature )
        && static_cast<bool>( request.renderTungstenBalance )
        && static_cast<bool>( solve )
        && request.rawWidth > 0
        && request.rawHeight > 0;
    if( canRefineResidualAmberTungsten )
    {
        LookAssistWhiteBalanceResolution probeOut = out;
        LookAssistPreset probePreset = *preset;
        refineTungstenFromRenderedPicture( request, solve, &probePreset, &probeOut, true );
        preset->dependsOnDynamic = probePreset.dependsOnDynamic;
        out.tungstenRefineAttempted = probeOut.tungstenRefineAttempted;
        out.tungstenRefineRenders = probeOut.tungstenRefineRenders;
        out.tungstenRefineReason = probeOut.tungstenRefineReason;
        out.tungstenRefineWarmFraction = probeOut.tungstenRefineWarmFraction;
        out.tungstenRefineBaseSamples = probeOut.tungstenRefineBaseSamples;
        out.tungstenRefineFinalSamples = probeOut.tungstenRefineFinalSamples;
        if( probeOut.tungstenRefined )
        {
            out = probeOut;
            *preset = probePreset;
        }
    }

    const bool hasAnyRenderer = static_cast<bool>( request.renderTungstenBalance )
                             || static_cast<bool>( request.renderBalance );
    const bool canRescueCoolDaylight = !request.masterScenePass
                                    && !out.autoValid
                                    && lookAssistIsCoolDaylightRescueCandidate( stats, request.scene, baseTemperature )
                                    && hasAnyRenderer
                                    && static_cast<bool>( solve )
                                    && request.rawWidth > 0
                                    && request.rawHeight > 0;
    if( canRescueCoolDaylight )
    {
        refineCoolDaylightFromRenderedPicture( request, solve, preset, &out );
    }

    const bool fluorescentCandidatePostSolve = !request.masterScenePass
                                            && ( !out.autoValid || initialTintClampedAtPositiveRail )
                                            && !daylightWithoutPatch
                                            && !out.coolDaylightRescued
                                            && !out.tungstenRefined
                                            && !lookAssistIsDaylightScene( stats, request.scene )
                                            && request.scene != LookAssistScene::BrightSun
                                            && !( stats.hasSceneEv100 && stats.sceneEv100 >= kLookAssistDaylightEv100 )
                                            && static_cast<bool>( solve )
                                            && request.rawWidth > 0
                                            && request.rawHeight > 0
                                            && ( initialTintClampedAtPositiveRail
                                              || lookAssistIsFluorescentRefineCandidate( stats, request.colorStats, request.scene ) );
    if( fluorescentCandidatePostSolve && !hasAnyRenderer )
    {
        out.fluorescentNeedsRenderRefinement = true;
    }
    const bool canRefineFluorescent = fluorescentCandidatePostSolve && hasAnyRenderer;
    if( canRefineFluorescent )
    {
        refineFluorescentFromRenderedPicture( request, solve, preset, &out );
    }

    lookAssistFinalizeWhiteBalance( request, preset, &out );
    return out;
}

bool lookAssistRefineDaylightWithoutPatchEnabled()
{
    return kLookAssistRefineDaylightWithoutPatch
        && qEnvironmentVariable( "MLVAPP_LOOK_ASSIST_REFINE_DAYLIGHT" ) != QLatin1String( "0" );
}

bool lookAssistDaylightNeedsRenderedRefinement( const LookAssistStats &stats,
                                                LookAssistScene scene,
                                                const LookAssistWhiteBalanceResolution &resolution,
                                                bool refineEnabled )
{
    return refineEnabled
        && !resolution.autoValid
        && lookAssistIsDaylightScene( stats, scene );
}

void refineLookAssistDaylightWhiteBalance( const LookAssistWhiteBalanceRequest &request,
                                           const LookAssistWhiteBalanceSolveFn &solve,
                                           LookAssistPreset *preset,
                                           LookAssistWhiteBalanceResolution *resolution )
{
    if( !request.stats || !preset || !resolution || !request.renderBalance ) return;
    if( resolution->initialPatchRefused ) return;
    if( !lookAssistDaylightNeedsRenderedRefinement( *request.stats, request.scene, *resolution, request.refineWithoutPatch ) ) return;
    refineDaylightFromRenderedPicture( request, solve, preset, resolution );
    lookAssistFinalizeWhiteBalance( request, preset, resolution );
}

// How far a surface is from neutral on the two axes the white balance moves.
static double lookAssistSurfaceCast( const LookAssistAutoWhiteBalancePatch &surface )
{
    return fabs( surface.blueAmberAxis ) + fabs( surface.greenAxis );
}

static bool lookAssistSurfaceIsNeutral( const LookAssistAutoWhiteBalancePatch &surface )
{
    return surface.valid
        && fabs( surface.blueAmberAxis ) < kRefineDeadBand
        && fabs( surface.greenAxis ) < kRefineDeadBand;
}

LookAssistSurfaceSearch searchLookAssistNeutralSurfaceBalance( const LookAssistRenderBalanceFn &renderBalance,
                                                               double exposureStops,
                                                               const LookAssistRenderedPicture &geometry,
                                                               int x,
                                                               int y,
                                                               const LookAssistWhiteBalanceBounds &window,
                                                               const LookAssistSurfaceProbe &first,
                                                               const LookAssistSurfaceProbe &second )
{
    LookAssistSurfaceSearch search;
    if( !renderBalance || !first.surface.valid || !second.surface.valid
     || window.minTemperature > window.maxTemperature || window.minTint > window.maxTint )
    {
        search.result = QStringLiteral("unverifiable");
        return search;
    }
    // Both measured balances steer the start: the surface's own response, B-R per mired and G per tint unit, where the
    // two differ enough to say; the refinement's measured defaults otherwise (and wherever a fit is implausible).
    double miredSlope = kRefineInitialMiredSlope;
    double tintSlope = kRefineInitialTintSlope;
    auto refit = [&]( const LookAssistSurfaceProbe &a, const LookAssistSurfaceProbe &b )
    {
        const double dMired = lookAssistMired( b.temperature ) - lookAssistMired( a.temperature );
        if( fabs( dMired ) >= 3.0 )
        {
            const double seen = ( b.surface.blueAmberAxis - a.surface.blueAmberAxis ) / dMired;
            if( seen > 0.05 && seen < 6.0 ) miredSlope = seen;
        }
        const int dTint = b.tint - a.tint;
        if( qAbs( dTint ) >= 2 )
        {
            const double seen = ( b.surface.greenAxis - a.surface.greenAxis ) / (double)dTint;
            if( seen < -0.03 && seen > -3.0 ) tintSlope = seen;
        }
    };
    refit( first, second );
    LookAssistSurfaceProbe best = lookAssistSurfaceCast( second.surface ) < lookAssistSurfaceCast( first.surface ) ? second : first;
    double damp = 1.0;
    search.result = QStringLiteral("not-converged");
    while( !lookAssistSurfaceIsNeutral( best.surface ) && search.renders < kLookAssistSurfaceSearchMaxRenders )
    {
        const double dMired = fabs( best.surface.blueAmberAxis ) >= kRefineDeadBand
            ? qBound( -kRefineMaxMiredStep, ( -best.surface.blueAmberAxis / miredSlope ) * damp, kRefineMaxMiredStep )
            : 0.0;
        const double dTint = fabs( best.surface.greenAxis ) >= kRefineDeadBand
            ? qBound( -kRefineMaxTintStep, ( -best.surface.greenAxis / tintSlope ) * damp, kRefineMaxTintStep )
            : 0.0;
        LookAssistSurfaceProbe next;
        next.temperature = qBound( window.minTemperature,
                                   lookAssistKelvinFromMired( lookAssistMired( best.temperature ) + dMired ),
                                   window.maxTemperature );
        next.tint = qBound( window.minTint, best.tint + qRound( dTint ), window.maxTint );
        if( next.temperature == best.temperature && next.tint == best.tint ) break;   // pinned on the window's edge

        LookAssistRenderedPicture picture;
        ++search.renders;
        if( !renderBalance( exposureStops, next.temperature, next.tint, &picture )
         || !lookAssistSamePictureGeometry( geometry, picture ) )
        {
            search.result = QStringLiteral("unverifiable");
            return search;
        }
        next.surface = lookAssistSurfaceAt( picture, x, y );
        refit( best, next );
        if( lookAssistSurfaceCast( next.surface ) < lookAssistSurfaceCast( best.surface ) )
            best = next;
        else
            damp *= 0.5;
    }
    search.temperature = best.temperature;
    search.tint = best.tint;
    search.surface = best.surface;
    search.converged = lookAssistSurfaceIsNeutral( best.surface );
    if( search.converged ) search.result = QStringLiteral("converged");
    return search;
}

void lookAssistTraceSurfaceSearch( LookAssistDecisionTrace *trace, const LookAssistWindowLitCheck &check )
{
    if( !trace ) return;
    trace->surfaceSearch = check.search.result;
    trace->surfaceSearchTemperature = check.search.converged ? check.search.temperature : 0;
    trace->surfaceSearchTint = check.search.converged ? check.search.tint : 0;
}

// The display search neutralises ONE surface; a coloured one (a pale lavender curtain) converges just as a window does,
// and then casts the room (sol, PR #262 r1: 6603 / 0 -> 8214 / -21 turns a neutral wall 80/80/80 into 90/85/66). Two
// questions the surface alone cannot answer are asked of the picture before its balance is applied.
//
// What the surface IS at the display's levels: rendered at the receipt's base, its cast must be the cast a daylight light
// leaves on a neutral -- bluer than the base by more than the dead band, and no more green / magenta than blue (daylight
// moves a neutral along blue-amber; a cast that is mostly magenta or green, or amber, is the surface's own colour or a
// light warmer than the base, and neither is the window this check is about).
static bool lookAssistDisplaySurfaceIsDaylightLit( const LookAssistAutoWhiteBalancePatch &atBase )
{
    return atBase.valid
        && atBase.blueAmberAxis >= kRefineDeadBand
        && fabs( atBase.greenAxis ) <= atBase.blueAmberAxis;
}

// The room: the near-neutral candidates darker than the surface (the room it lights, not the highlight itself), the same
// pixels in both pictures -- near-neutral at either balance (the patch search's own sample rule: luma 20..230, chroma at
// most max(14, luma / 5)), so a balance cannot shed the pixels it casts. Its cast is the median B-R plus the median G axis.
static const double kLookAssistRoomMaxLumaOfSurface = 0.75;   // a room pixel is darker than this share of the surface
static const double kLookAssistRoomCastSlack        = 1.0;    // half the dead band: the room may not get more cast than this

static bool lookAssistRoomCandidate( const unsigned char *p, double maxLuma )
{
    const int r = p[0];
    const int g = p[1];
    const int b = p[2];
    const int luma = qBound( 0, ( 54 * r + 183 * g + 19 * b ) >> 8, 255 );
    const int chroma = qMax( r, qMax( g, b ) ) - qMin( r, qMin( g, b ) );
    return luma >= 20 && luma <= 230 && luma < maxLuma && chroma <= qMax( 14, luma / 5 );
}

static double lookAssistMedian( std::vector<double> &values )
{
    const size_t mid = values.size() / 2;
    std::nth_element( values.begin(), values.begin() + mid, values.end() );
    return values[mid];
}

// Returns false (no evidence) when the room has fewer samples than the balance statistics ask for (1 % of the picture).
static bool lookAssistRoomCasts( const LookAssistRenderedPicture &before, const LookAssistRenderedPicture &after,
                                 double surfaceLuma, int *samples, double *castBefore, double *castAfter )
{
    *samples = 0;
    if( !lookAssistSamePictureGeometry( before, after ) ) return false;
    const double maxLuma = surfaceLuma * kLookAssistRoomMaxLumaOfSurface;
    const size_t pixels = (size_t)before.width * (size_t)before.height;
    std::vector<double> blueAmberBefore, greenBefore, blueAmberAfter, greenAfter;
    for( size_t i = 0; i < pixels; ++i )
    {
        const unsigned char *a = &before.rgb[i * 3u];
        const unsigned char *b = &after.rgb[i * 3u];
        if( !lookAssistRoomCandidate( a, maxLuma ) && !lookAssistRoomCandidate( b, maxLuma ) ) continue;
        blueAmberBefore.push_back( (double)a[2] - (double)a[0] );
        greenBefore.push_back( (double)a[1] - ( (double)a[0] + (double)a[2] ) * 0.5 );
        blueAmberAfter.push_back( (double)b[2] - (double)b[0] );
        greenAfter.push_back( (double)b[1] - ( (double)b[0] + (double)b[2] ) * 0.5 );
    }
    *samples = (int)blueAmberBefore.size();
    if( *samples < qMax( 32, (int)( pixels / 100u ) ) ) return false;
    *castBefore = fabs( lookAssistMedian( blueAmberBefore ) ) + fabs( lookAssistMedian( greenBefore ) );
    *castAfter = fabs( lookAssistMedian( blueAmberAfter ) ) + fabs( lookAssistMedian( greenAfter ) );
    return true;
}

bool lookAssistNotNightByExposureBoundCandidate( const LookAssistStats &stats, LookAssistScene scene )
{
    return lookAssistWindowLitInteriorCandidate( stats, scene ) && lookAssistExposureBoundExcludesNight( stats );
}

bool lookAssistWindowLitInteriorCandidate( const LookAssistStats &stats, LookAssistScene scene )
{
    // The night verdict came from a RAW floor that carries no scene information, and nothing recorded can overrule
    // it: a clip with a recorded exposure keeps the exposure gate exactly as it is.
    return scene == LookAssistScene::Night
        && lookAssistIsFlatFloorRawThumbnail( stats )
        && !stats.hasSceneEv100;
}

LookAssistWindowLitCheck resolveLookAssistWindowLitInterior( const LookAssistWhiteBalanceRequest &request,
                                                             const LookAssistWhiteBalanceResolution &wb,
                                                             double patchPictureExposureStops,
                                                             LookAssistStats *stats,
                                                             LookAssistScene *scene,
                                                             LookAssistPreset *preset,
                                                             const LookAssistStats *colorStats,
                                                             const LookAssistStats *displayStats )
{
    LookAssistWindowLitCheck check;
    if( !stats || !scene || !preset || request.stats != stats ) return check;
    patchPictureExposureStops += request.colorAnalysisExposureLiftStops;
    check.candidate = lookAssistWindowLitInteriorCandidate( *stats, *scene ) && request.scene == *scene;
    if( !check.candidate ) return check;
    // The aperture bound rules night out: the exposure, not the colour, is the night guard (see the header).
    check.exposureBound = lookAssistExposureBoundExcludesNight( *stats );

    const LookAssistAutoWhiteBalancePatch &patch = request.patch;
    if( !request.solvedOnProcessedPicture || !patch.valid )
    {
        check.reason = QStringLiteral("not-processed-solve");
        return check;
    }
    if( !wb.autoValid )
    {
        check.reason = QStringLiteral("not-accepted-undamped");
        return check;
    }
    // Daylight, by the clip's own solve: bluer than the base by a margin no night light source reaches, and inside the
    // window the daylight class itself enforces (so the clamp below is a no-op).
    LookAssistStats daylightHypothesis = *stats;
    daylightHypothesis.windowLitInteriorEvidence = true;
    const LookAssistScene daylightScene = classifyLookAssistScene( daylightHypothesis );
    const LookAssistWhiteBalanceBounds window = lookAssistWhiteBalanceBounds( daylightHypothesis, daylightScene );
    if( !check.exposureBound
     && ( wb.candidateTemperature < kLookAssistWindowLitMinTemperature
       || wb.candidateTemperature < window.minTemperature || wb.candidateTemperature > window.maxTemperature
       || wb.candidateTint < window.minTint || wb.candidateTint > window.maxTint ) )
    {
        check.reason = QStringLiteral("not-daylight-locus");
        return check;
    }
    if( wb.damping < 0.999 )
    {
        check.reason = QStringLiteral("not-accepted-undamped");
        return check;
    }
    if( patch.luma < kLookAssistWindowLitMinPatchLuma )
    {
        check.reason = QStringLiteral("dim-patch");
        return check;
    }
    if( !lookAssistDaylightPatchIsNeutralEnough( patch ) )
    {
        check.reason = QStringLiteral("patch-not-neutral");
        return check;
    }
    if( check.exposureBound && ( !colorStats || colorStats->p95 < kLookAssistLitPictureMinP95 ) )
    {
        check.reason = QStringLiteral("not-lit-picture");
        return check;
    }
    if( !request.renderBalance )
    {
        check.reason = QStringLiteral("no-renderer");
        return check;
    }

    // Verified on the picture the patch was found in: the same surface near-neutral at the base balance and at the
    // solution, and no more cast there (the daylight initial-patch guard, started from the base balance).
    LookAssistRenderedPicture base;
    LookAssistRenderedPicture verify;
    const bool rendered =
        request.renderBalance( patchPictureExposureStops, request.baseTemperature, request.baseTint, &base )
        && request.renderBalance( patchPictureExposureStops, wb.candidateTemperature, wb.candidateTint, &verify );
    if( !rendered || !lookAssistSamePictureGeometry( base, verify )
     || patch.thumbnailX < 0 || patch.thumbnailX >= base.width || patch.thumbnailY < 0 || patch.thumbnailY >= base.height
     || patch.rawX != qBound( 0, patch.thumbnailX * base.downscaleFactor + base.downscaleFactor / 2, request.rawWidth - 1 )
     || patch.rawY != qBound( 0, patch.thumbnailY * base.downscaleFactor + base.downscaleFactor / 2, request.rawHeight - 1 ) )
    {
        check.reason = QStringLiteral("unverifiable");
        return check;
    }
    const LookAssistAutoWhiteBalancePatch baseSurface = lookAssistSurfaceAt( base, patch.thumbnailX, patch.thumbnailY );
    check.baseSurfaceChroma = baseSurface.chroma;
    check.baseSurfaceBlueAmber = baseSurface.blueAmberAxis;
    if( !lookAssistDaylightPatchIsNeutralEnough( baseSurface ) )
    {
        check.reason = QStringLiteral("unverified-at-base");
        return check;
    }
    const LookAssistAutoWhiteBalancePatch solutionSurface = lookAssistSurfaceAt( verify, patch.thumbnailX, patch.thumbnailY );
    check.solutionSurfaceChroma = solutionSurface.chroma;
    check.solutionSurfaceBlueAmber = solutionSurface.blueAmberAxis;
    // A surface verifies at a balance when it is near-neutral there and no more cast than at the base balance.
    auto verifiedAt = [&]( const LookAssistAutoWhiteBalancePatch &surface ) {
        return lookAssistDaylightPatchIsNeutralEnough( surface )
            && surface.chroma <= baseSurface.chroma + kRefineVerifyChromaSlack; };
    // The accepted balance as it stands (the solve, undamped). On the live rule it is adopted only when its surface is
    // strictly neutral there (the search's own convergence bar): the loose guard above accepts a residual cast that a
    // solve a little bluer than a 5600 K night source still leaves (B-R -4 at 6000 K), and that balance is not the
    // source's neutral. A solve that is not strictly neutral goes to the search, which finds where the surface is.
    int temperature = request.baseTemperature + preset->temperatureDelta;
    int tint = request.baseTint + preset->tintDelta;
    if( !verifiedAt( solutionSurface ) || ( check.exposureBound && !lookAssistSurfaceIsNeutral( solutionSurface ) ) )
    {
        if( !check.exposureBound )
        {
            check.reason = QStringLiteral("unverified-at-solution");
            return check;
        }
        // The solve overshot its own surface: find the balance at which that surface IS neutral, starting from the two
        // balances it was just measured at, inside the daylight window and the controls' range.
        LookAssistWhiteBalanceBounds searchWindow = window;
        searchWindow.minTemperature = qMax( searchWindow.minTemperature, request.minTemperature );
        searchWindow.maxTemperature = qMin( searchWindow.maxTemperature, request.maxTemperature );
        searchWindow.minTint = qMax( searchWindow.minTint, request.minTint );
        searchWindow.maxTint = qMin( searchWindow.maxTint, request.maxTint );
        LookAssistSurfaceProbe atBase;
        atBase.temperature = request.baseTemperature;
        atBase.tint = request.baseTint;
        atBase.surface = baseSurface;
        LookAssistSurfaceProbe atSolution;
        atSolution.temperature = wb.candidateTemperature;
        atSolution.tint = wb.candidateTint;
        atSolution.surface = solutionSurface;
        check.search = searchLookAssistNeutralSurfaceBalance( request.renderBalance, patchPictureExposureStops, base,
                                                              patch.thumbnailX, patch.thumbnailY, searchWindow,
                                                              atBase, atSolution );
        if( !check.search.converged || !verifiedAt( check.search.surface ) )
        {
            check.reason = QStringLiteral("unverified-at-solution");
            return check;
        }
        temperature = check.search.temperature;
        tint = check.search.tint;
    }
    // Live rule: the balance applied must itself be daylight (no night light source neutralises at 6000 K or bluer).
    if( check.exposureBound
     && ( temperature < kLookAssistNotNightMinTemperature
       || temperature < window.minTemperature || temperature > window.maxTemperature
       || tint < window.minTint || tint > window.maxTint ) )
    {
        check.reason = QStringLiteral("not-daylight-locus");
        return check;
    }
    // ... and robustly so at the 6000 K boundary. A strictly neutral surface still pins its own neutral only to within the
    // dead band (|B-R| < 2, about 5 mired on the M16 surface), so a 5900-5999 K source verifies at 6000-6100 K. The surface
    // itself decides: rendered at the 6000 K gate (the applied tint), it must be measurably blue there (B-R >= the dead
    // band), i.e. its neutral is bluer than 6000 K by more than that band. A night source at or under 6000 K renders
    // neutral or amber at the gate.
    if( check.exposureBound )
    {
        LookAssistRenderedPicture atGate;
        if( !request.renderBalance( patchPictureExposureStops, kLookAssistNotNightMinTemperature, tint, &atGate )
         || !lookAssistSamePictureGeometry( base, atGate ) )
        {
            check.reason = QStringLiteral("unverifiable");
            return check;
        }
        const LookAssistAutoWhiteBalancePatch gateSurface = lookAssistSurfaceAt( atGate, patch.thumbnailX, patch.thumbnailY );
        check.gateSurfaceBlueAmber = gateSurface.blueAmberAxis;
        if( !gateSurface.valid || gateSurface.blueAmberAxis < kRefineDeadBand )
        {
            check.reason = QStringLiteral("not-blue-at-gate");
            return check;
        }
    }

    // The verdict is decided (every gate above, on the clip-level renders, exactly as before). What the balance is still
    // asked at the DISPLAY's levels (LOOK-ASSIST-M16-CAST-1). The patch is the brightest near-neutral surface of a dark
    // picture -- a window -- and on an HQ dual-ISO clip that is the top of the recon's range, which the clip-level
    // judgement render clamps at the clip white: there the surface answers the balance at half its slope and reads
    // neutral where its light is not (M16-1243: 6686 / 0 by the clamped window, the display-level solve 9930 / -33, the
    // displayed room blue-magenta). So the same surface is rendered at the display's levels at that balance; strictly
    // neutral there, nothing changes. Otherwise the same search neutralises it there, from that balance and the solve,
    // inside the daylight window and never under the not-night gate. MEASURE-ONLY (round 2s): nothing here changes the
    // balance; the clip-level one is always what is applied. Converged, the search is logged, and displayDecision says
    // "would-apply" only when the
    // surface is daylight-lit at the display's levels and the room is not made more cast (see
    // lookAssistDisplaySurfaceIsDaylightLit / lookAssistRoomCasts); anything else, displayDecision says why. The room
    // guard's relative-luma cutoff (kLookAssistRoomMaxLumaOfSurface) can miss a bright neutral wall: LOOK-ASSIST-M16-CAST-2
    // owns that before anything is applied. Outside HQ dual-ISO both levels are the same (a no-op).
    if( check.exposureBound && request.renderDisplayBalance )
    {
        LookAssistRenderedPicture shown;
        if( request.renderDisplayBalance( patchPictureExposureStops, temperature, tint, &shown )
         && lookAssistSamePictureGeometry( base, shown ) )
        {
            const LookAssistAutoWhiteBalancePatch shownSurface = lookAssistSurfaceAt( shown, patch.thumbnailX, patch.thumbnailY );
            check.displayRendered = shownSurface.valid;
            check.displaySurfaceBlueAmber = shownSurface.blueAmberAxis;
            check.displaySurfaceGreen = shownSurface.greenAxis;
            if( lookAssistSurfaceIsNeutral( shownSurface ) ) check.displayDecision = QStringLiteral("neutral");
            LookAssistWhiteBalanceBounds displayWindow = window;
            displayWindow.minTemperature = qMax( qMax( displayWindow.minTemperature, request.minTemperature ),
                                                 kLookAssistNotNightMinTemperature );
            displayWindow.maxTemperature = qMin( displayWindow.maxTemperature, request.maxTemperature );
            displayWindow.minTint = qMax( displayWindow.minTint, request.minTint );
            displayWindow.maxTint = qMin( displayWindow.maxTint, request.maxTint );
            LookAssistSurfaceProbe atApplied;
            atApplied.temperature = temperature;
            atApplied.tint = tint;
            atApplied.surface = shownSurface;
            LookAssistSurfaceProbe atSolve;
            // qMin / qMax, not qBound: the window is checked non-empty only below (fable r1 note).
            atSolve.temperature = qMin( qMax( wb.candidateTemperature, displayWindow.minTemperature ), displayWindow.maxTemperature );
            atSolve.tint = qMin( qMax( wb.candidateTint, displayWindow.minTint ), displayWindow.maxTint );
            // What the surface IS at the display's levels: the same pixel at the receipt's base balance (the balance the
            // clip-level qualification above judged it at), lit as daylight lights a neutral.
            LookAssistRenderedPicture shownAtBase;
            bool qualified = false;
            if( shownSurface.valid && !lookAssistSurfaceIsNeutral( shownSurface )
             && request.renderDisplayBalance( patchPictureExposureStops, request.baseTemperature, request.baseTint, &shownAtBase )
             && lookAssistSamePictureGeometry( shown, shownAtBase ) )
            {
                const LookAssistAutoWhiteBalancePatch baseShown = lookAssistSurfaceAt( shownAtBase, patch.thumbnailX, patch.thumbnailY );
                check.displayBaseBlueAmber = baseShown.blueAmberAxis;
                check.displayBaseGreen = baseShown.greenAxis;
                qualified = lookAssistDisplaySurfaceIsDaylightLit( baseShown );
                if( !qualified ) check.displayDecision = QStringLiteral("unqualified-at-base");
            }
            LookAssistRenderedPicture solvePicture;
            if( qualified
             && displayWindow.minTemperature <= displayWindow.maxTemperature && displayWindow.minTint <= displayWindow.maxTint
             && request.renderDisplayBalance( patchPictureExposureStops, atSolve.temperature, atSolve.tint, &solvePicture )
             && lookAssistSamePictureGeometry( shown, solvePicture ) )
            {
                atSolve.surface = lookAssistSurfaceAt( solvePicture, patch.thumbnailX, patch.thumbnailY );
                check.displaySearch = searchLookAssistNeutralSurfaceBalance( request.renderDisplayBalance, patchPictureExposureStops,
                                                                             shown, patch.thumbnailX, patch.thumbnailY,
                                                                             displayWindow, atApplied, atSolve );
                check.displayDecision = QStringLiteral("not-converged");
                // The room, at the display's levels, at the clip-level balance and at the found one: no more cast.
                LookAssistRenderedPicture found;
                if( check.displaySearch.converged
                 && request.renderDisplayBalance( patchPictureExposureStops, check.displaySearch.temperature,
                                                  check.displaySearch.tint, &found ) )
                {
                    if( !lookAssistRoomCasts( shown, found, shownSurface.luma, &check.displayRoomSamples,
                                              &check.displayRoomCastBefore, &check.displayRoomCastAfter ) )
                        check.displayDecision = QStringLiteral("no-room-evidence");
                    else if( check.displayRoomCastAfter > check.displayRoomCastBefore + kLookAssistRoomCastSlack )
                        check.displayDecision = QStringLiteral("room-worsened");
                    else
                    {
                        // MEASURE-ONLY: the guard's verdict is logged and the clip-level balance stands (CAST-2 applies it).
                        check.displayDecision = QStringLiteral("would-apply");
                    }
                }
            }
        }
    }

    // A window-lit interior: the daylight class, its preset on the same inputs, and the verified balance.
    *stats = daylightHypothesis;
    *scene = daylightScene;
    LookAssistPreset daylightPreset = presetForLookAssistScene( daylightScene, *stats, colorStats, displayStats );
    int finalTemperature = temperature;
    int finalTint = tint;
    lookAssistClampWhiteBalance( window, &finalTemperature, &finalTint );
    daylightPreset.temperatureDelta = finalTemperature - request.baseTemperature;
    daylightPreset.tintDelta = finalTint - request.baseTint;
    *preset = daylightPreset;
    check.evidence = true;
    check.applies = check.exposureBound;
    check.appliedTemperature = finalTemperature;
    check.appliedTint = finalTint;
    check.reason = QStringLiteral("pass");
    return check;
}

LookAssistManualLensDaylightCheck resolveLookAssistManualLensDaylight(
    const LookAssistWhiteBalanceRequest &request,
    const LookAssistWhiteBalanceResolution &wb,
    LookAssistStats *stats,
    LookAssistScene *scene,
    LookAssistPreset *preset,
    const LookAssistStats *colorStats,
    const LookAssistStats *displayStats )
{
    LookAssistManualLensDaylightCheck check;
    if( !stats || !scene || !preset ) return check;
    check.candidate = *scene == LookAssistScene::Night
                   && lookAssistIsFlatFloorRawThumbnail( *stats )
                   && !stats->hasSceneEv100
                   && stats->hasSceneEv100Bound
                   && stats->sceneEv100Bound >= kLookAssistManualLensDaylightMinBound;
    if( !check.candidate ) return check;

    if( !colorStats || !lookAssistHasNeutralBalanceSamples( *colorStats ) )
    {
        check.reason = QStringLiteral("no-processed-color");
        return check;
    }
    if( !lookAssistPictureCorroboratesDaylight( *colorStats ) || colorStats->clipLow > 0.15 )
    {
        check.reason = QStringLiteral("not-lit-daylight-picture");
        return check;
    }
    // Reject night neon / artificial chroma spikes (e.g. green + true magenta bridge lighting).
    const double greenSpike = qMax( stats->processedGreenArtifactRatio, colorStats->greenArtifactRatio );
    const double magentaSpike = qMax( stats->processedMagentaArtifactRatio, colorStats->magentaArtifactRatio );
    if( greenSpike >= 0.04 || magentaSpike >= 0.03 )
    {
        check.reason = QStringLiteral("artificial-chroma-spike");
        return check;
    }
    // Reject very dark indoor / night display readings (including median == 0) even if an aggressive
    // color-analysis lift raised the processed median.
    if( displayStats != nullptr
     && displayStats->median <= 1.0
     && displayStats->p95 <= 12.0 )
    {
        check.reason = QStringLiteral("too-dark-for-daylight");
        return check;
    }
    // Warm night street lamps / tungsten / sodium interiors lean strongly amber at 6000 K base; keep them Night
    // so they retain moody night tone and full tungsten WB range (< 4800 K).
    const double colorBlueAmber = colorStats->balanceB - colorStats->balanceR;
    if( colorBlueAmber < -6.0 )
    {
        check.reason = QStringLiteral("warm-light-source");
        return check;
    }

    int temperature = qBound( request.minTemperature,
                              request.baseTemperature + preset->temperatureDelta,
                              request.maxTemperature );
    int tint = qBound( request.minTint,
                       request.baseTint + preset->tintDelta,
                       request.maxTint );
    // Never promote when camera as-shot WB explicitly recorded tungsten/indoor light (< 4800 K).
    if( stats->hasAsShotWb && stats->asShotTemperature < 4800 )
    {
        check.reason = QStringLiteral("not-daylight-wb");
        return check;
    }
    if( wb.autoValid )
    {
        // Check BOTH pre-damped solver candidate and applied balance so damping cannot mask a warm tungsten solve.
        // 4900 K sits above indoor tungsten (2700-4500 K) while admitting direct sun (e.g. 5018 K, matching the
        // 4800 K daylight window floor with margin).
        const int rawCandidateTemp = ( wb.candidateTemperature > 0 ) ? wb.candidateTemperature : temperature;
        const int rawCandidateTint = ( wb.candidateTemperature > 0 ) ? wb.candidateTint : tint;
        if( rawCandidateTemp < 4900 || temperature < 4900
         || rawCandidateTint < -35 || rawCandidateTint > 12
         || tint < -35 || tint > 12 )
        {
            check.reason = QStringLiteral("not-daylight-wb");
            return check;
        }
    }
    else
    {
        // Without an accepted daylight neutral patch, require positive daylight as-shot WB (>= 5000 K) and
        // non-warm neutral samples (never promote on a bare 6000 K fallback with no as-shot WB).
        if( !stats->hasAsShotWb || stats->asShotTemperature < 5000 || temperature < 4900 || colorBlueAmber < -2.0 )
        {
            check.reason = QStringLiteral("not-daylight-wb");
            return check;
        }
    }

    LookAssistStats daylightHypothesis = *stats;
    daylightHypothesis.manualLensDaylightEvidence = true;
    const LookAssistScene daylightScene = classifyLookAssistScene( daylightHypothesis );
    const LookAssistWhiteBalanceBounds window = lookAssistWhiteBalanceBounds( daylightHypothesis, daylightScene );
    lookAssistClampWhiteBalance( window, &temperature, &tint );

    *stats = daylightHypothesis;
    *scene = daylightScene;
    LookAssistPreset daylightPreset = presetForLookAssistScene( daylightScene, *stats, colorStats, displayStats );
    daylightPreset.temperatureDelta = temperature - request.baseTemperature;
    daylightPreset.tintDelta = tint - request.baseTint;
    *preset = daylightPreset;
    check.applies = true;
    check.appliedTemperature = temperature;
    check.appliedTint = tint;
    check.reason = QStringLiteral("pass");
    return check;
}

int lookAssistDisplayTargetMedianForScene( LookAssistScene scene )
{
    switch( scene )
    {
    case LookAssistScene::Night:            return 64;
    case LookAssistScene::ArtificialLights: return 82;
    case LookAssistScene::Shade:            return 96;
    case LookAssistScene::BrightSun:        return 110;
    }
    return 88;
}

// The Cinematic grade: the ONE table. Additive deltas over the Classic preset the scene and the statistics
// produced, one row per scene, in LookAssistScene order. Intent (docs/look-assist-flavors.md):
//   contrast  + : the S-curve: denser mid-tones and a rolled-off top, a lower-key, richer picture than Classic
//   pivot     - : gives back a little of the mid-tone brightness the contrast takes (measured on the fixtures)
//   shadows   - : blacks not lifted as far as Classic lifts them: lifted-but-not-milky (Night keeps most of its
//                 rescue lift, which is what makes the picture visible at all)
//   highlights- : highlights rolled off harder than Classic (controlled)
//   vibrance  + : richer colour, modest
//   exposure  0 : held at Classic's. The white-balance refinement renders the picture at the preset's exposure, so
//                 an exposure delta would move the balance; with none, the balance is provably Classic's.
// White balance is never in this table: it is Look Assist's decision, identical in both flavors.
static const LookAssistFlavorDeltas kCinematicFlavorDeltas[] =
{
    //  exposure contrast pivot shadows highlights vibrance
    {      0,      60,     -3,   -50,     -15,        8 },   // Night
    {      0,      70,     -5,   -55,     -15,        8 },   // ArtificialLights
    {      0,      70,     -5,   -55,     -15,        8 },   // Shade
    {      0,      70,     -5,   -55,     -15,        8 },   // BrightSun
};

LookAssistFlavorDeltas lookAssistCinematicDeltasForScene( LookAssistScene scene )
{
    const int index = static_cast<int>( scene );
    if( index < 0 || index >= static_cast<int>( sizeof( kCinematicFlavorDeltas ) / sizeof( kCinematicFlavorDeltas[0] ) ) )
        return LookAssistFlavorDeltas();
    return kCinematicFlavorDeltas[index];
}

// Kodak Vision3 50D's "richer colour": vibrance on top of Cinematic's, every scene. The shipped rung of the pre-registered
// ladder +18 -> +12 -> +8 (LOOK-ASSIST-KODAK-VISION-50D-1; docs/look-assist-vision50d.md, the vision50d-table). +18 failed
// the fixture gate F3's upper bound (saturation +0.37..+0.41 over Cinematic against <= +0.35).
static const int kVision50dVibranceDelta = 12;

int lookAssistVision50dVibranceDelta()
{
    return kVision50dVibranceDelta;
}

// LOOK-ASSIST-FLAVOR-DISTINCT-1: the graded flavors' own tone tables, one row per scene in LookAssistScene order, additive
// over the Classic preset exactly as Cinematic's (exposure is always 0: see kCinematicFlavorDeltas). Each flavor owns one
// corner of the look space, so no two of them can be mistaken for each other (tests/pipeline/
// test_look_assist_flavor_distinctness.cpp pins mean CIEDE2000 >= 3.5, the 'clear difference' band, between every pair
// in every test scene; tuned with that test's sweep):
//   Cinematic   the punchy S-curve: most contrast, shadows pressed well down                    (kCinematicFlavorDeltas)
//   Film grade  matte: lifted shadows (+62) with film-v3's lifted black toe, print midtone contrast (+22), open highlights
//               (-10) and muted colour (-38), so the cool-teal shadow / warm-midtone split reads unmistakably as the grade
//   Vision50d   clean vivid daylight stock: punchy BrightSun (+43 vibrance), moderated in Shade / ArtificialLights (+34) and
//               Night (+48) so shaded neutrals/skin and low-light footage stay free of clipped saturation or cast, with open
//               shadows and crisp bright highlights (each row's vibrance includes kVision50dVibranceDelta = +12)
//   Alexa       the ARRI Alexa (LogC to Rec.709) character: clean neutral blacks (no matte lift), anchored shadows, gentle
//               low contrast (-22), long soft highlight roll-off (-60 + alexa-v1 shoulder), and organic skin-friendly colour
static const LookAssistFlavorDeltas kFilmFlavorDeltas[] =
{
    //  exposure contrast pivot shadows highlights vibrance
    {      0,      22,     -6,    62,     -10,       -38 },   // Night
    {      0,      22,     -6,    62,     -10,       -38 },   // ArtificialLights
    {      0,      22,     -6,    62,     -10,       -38 },   // Shade
    {      0,      22,     -6,    62,     -10,       -38 },   // BrightSun
};

static const LookAssistFlavorDeltas kVision50dFlavorDeltas[] =
{
    //  exposure contrast pivot shadows highlights vibrance (+ kVision50dVibranceDelta = +12)
    {      0,      56,     -7,    30,      18,       36 },   // Night            (total vib +48: open shadows + moderated vibrance)
    {      0,      32,     -5,    24,      20,       22 },   // ArtificialLights (total vib +34: open indoor shadows, crisp highlights)
    {      0,      56,     -5,     8,      24,       22 },   // Shade            (total vib +34: crisp contrast & highlights, moderate shadow lift)
    {      0,      30,     -5,    16,      18,       31 },   // BrightSun        (total vib +43: vivid sunny daylight preserved)
};

static const LookAssistFlavorDeltas kAlexaFlavorDeltas[] =
{
    //  exposure contrast pivot shadows highlights vibrance
    {      0,     -22,      6,     2,     -60,       -34 },   // Night (clean neutral shadows, gentle contrast, soft lamps)
    {      0,     -38,     14,   -24,     -80,       -12 },   // ArtificialLights (organic LogC colour, anchored shadows, soft highlights)
    {      0,     -38,     14,   -24,     -80,       -12 },   // Shade
    {      0,     -38,     14,   -24,     -80,       -12 },   // BrightSun
};

LookAssistFlavorDeltas lookAssistFlavorDeltasForScene( LookAssistScene scene, LookAssistFlavor flavor )
{
    const int index = static_cast<int>( scene );
    if( index < 0 || index >= 4 ) return LookAssistFlavorDeltas();
    switch( flavor )
    {
    case LookAssistFlavor::Classic:
        return LookAssistFlavorDeltas();
    case LookAssistFlavor::Cinematic:
        return lookAssistCinematicDeltasForScene( scene );
    case LookAssistFlavor::Film:
        return kFilmFlavorDeltas[index];
    case LookAssistFlavor::Vision50d:
    {
        LookAssistFlavorDeltas d = kVision50dFlavorDeltas[index];
        d.vibrance += lookAssistVision50dVibranceDelta();
        return d;
    }
    case LookAssistFlavor::Alexa:
        return kAlexaFlavorDeltas[index];
    }
    return LookAssistFlavorDeltas();
}

QString lookAssistFlavorName( LookAssistFlavor flavor )
{
    if( flavor == LookAssistFlavor::Film ) return QStringLiteral("film");
    if( flavor == LookAssistFlavor::Vision50d ) return QStringLiteral("vision50d");
    if( flavor == LookAssistFlavor::Alexa ) return QStringLiteral("alexa");
    return flavor == LookAssistFlavor::Cinematic ? QStringLiteral("cinematic") : QStringLiteral("classic");
}

QList<LookAssistFlavor> lookAssistFlavors()
{
    return { LookAssistFlavor::Classic, LookAssistFlavor::Cinematic, LookAssistFlavor::Film, LookAssistFlavor::Vision50d,
             LookAssistFlavor::Alexa };
}

QString lookAssistFlavorEnvironmentValue()
{
    return qEnvironmentVariable( "MLVAPP_LOOK_ASSIST_FLAVOR" );
}

LookAssistFlavorSelection lookAssistSelectFlavor( const QString &environmentValue,
                                                  const QString &receiptValue,
                                                  const QString &appSettingValue )
{
    struct Layer { const QString *value; const char *source; };
    const Layer layers[] = {
        { &environmentValue, "env" },
        { &receiptValue, "receipt" },
        { &appSettingValue, "app" },
    };
    LookAssistFlavorSelection selection;
    for( const Layer &layer : layers )
    {
        const QString value = layer.value->trimmed().toLower();
        if( value.isEmpty() ) continue;
        selection.source = QLatin1String( layer.source );
        if( value == QLatin1String( "classic" ) )
            selection.flavor = LookAssistFlavor::Classic;
        else if( value == QLatin1String( "cinematic" ) )
            selection.flavor = LookAssistFlavor::Cinematic;
        else if( value == QLatin1String( "film" ) )
            selection.flavor = LookAssistFlavor::Film;
        else if( value == QLatin1String( "vision50d" ) )
            selection.flavor = LookAssistFlavor::Vision50d;
        else if( value == QLatin1String( "alexa" ) )
            selection.flavor = LookAssistFlavor::Alexa;
        else
        {
            selection.flavor = LookAssistFlavor::Classic;
            selection.unknownValue = true;
            selection.rejectedValue = layer.value->trimmed();
        }
        break;
    }
    return selection;
}

QString lookAssistSelectorValueForReceipt( const QString &receiptValue, LookAssistFlavorSelection *selection )
{
    // The receipt is one layer of the shared selector: same trimming, same case rule, same unknown-value rule.
    const LookAssistFlavorSelection resolved = lookAssistSelectFlavor( QString(), receiptValue, QString() );
    if( selection ) *selection = resolved;
    if( receiptValue.trimmed().isEmpty() ) return QString();
    return lookAssistFlavorName( resolved.flavor );
}

// The one place that lays the ETTR sky recovery over the two sliders. It only lifts shadows and only lowers highlights; what
// the sliders held before is kept for a flavor that is laid over later.
static void lookAssistLayEttrSkyRecovery( LookAssistPreset *preset )
{
    if( !preset->ettrSkyRecovery ) return;
    preset->shadowsWithoutEttrSky = preset->shadows;
    preset->highlightsWithoutEttrSky = preset->highlights;
    preset->shadows = qMax( preset->shadows, preset->ettrSkyTargetShadows );
    preset->highlights = qMin( preset->highlights, preset->ettrSkyTargetHighlights );
}

void lookAssistApplyFlavorDeltas( LookAssistPreset *preset, LookAssistScene scene, LookAssistFlavor flavor )
{
    if( !preset || flavor == LookAssistFlavor::Classic ) return;
    // A finished Classic preset (the window's sync path, the manual-lens daylight preset) already holds the recovery. The row
    // goes onto the sliders without it, and the recovery is laid again at the end.
    if( preset->ettrSkyRecovery )
    {
        preset->shadows = preset->shadowsWithoutEttrSky;
        preset->highlights = preset->highlightsWithoutEttrSky;
    }
    // Exposure is deliberately absent: the white-balance refinement renders the picture at the preset's exposure,
    // and the scene limits (Night >= 0, BrightSun <= 0) are Classic's own, already applied. Re-clamping here once
    // turned a BrightSun exposure of 114 into 0.
    // Every flavor has its own row (LOOK-ASSIST-FLAVOR-DISTINCT-1): Film's and Vision50d's tone used to be Cinematic's, and
    // the three graded flavors read as one look.
    LookAssistFlavorDeltas d = lookAssistFlavorDeltasForScene( scene, flavor );
    if( flavor == LookAssistFlavor::Cinematic && scene == LookAssistScene::Night
     && preset->protectNightShadows && preset->dynamicStep() )
    {
        // The normal -50 would turn the night rescue into shadow suppression.
        // Retain half the recovered lift and keep the S-curve at half strength.
        d.shadows = qMax( d.shadows, -preset->shadows / 2 );
        d.contrast /= 2;
    }
    preset->contrast += d.contrast;
    preset->pivot += d.pivot;
    preset->shadows += d.shadows;
    preset->highlights += d.highlights;
    preset->vibrance += d.vibrance;
    preset->contrast = qBound( -100, preset->contrast, 100 );
    preset->pivot = qBound( 0, preset->pivot, 100 );
    preset->shadows = qBound( -100, preset->shadows, 100 );
    preset->highlights = qBound( -100, preset->highlights, 100 );
    preset->vibrance = qBound( -100, preset->vibrance, 100 );
    lookAssistLayEttrSkyRecovery( preset );
}

// The Film grade: the ONE strength table, one row per scene in LookAssistScene order (docs/look-assist-flavors.md,
// between the film-table markers). Night is the lightest (the picture is rescued from the dark and a strong split there
// reads as a tint); Shade, which has the most neutral daylight to grade against, is the full grade.
static const double kFilmGradeStrength[] =
{
    0.5,    // Night
    0.75,   // ArtificialLights
    1.0,    // Shade
    0.9,    // BrightSun
};
static const int kFilmGradeScenes = static_cast<int>( sizeof( kFilmGradeStrength ) / sizeof( kFilmGradeStrength[0] ) );

// film-v3, per unit strength (LOOK-ASSIST-FILM-FLAVOR-3). v2's split with its blue-amber lean taken out: the warm peak
// moves down to 0.48, onto M16-1243's highlight band, and v2's upper warm tail (0.85, 0.3 w) is gone, so the split ends at
// 0.75. On a neutral ramp the teal half and the warm half now cancel to within 1.5 / 255 at every scene; v2 leaned
// +5.9 / 255 amber at Shade. t and w are the first of the four pre-registered (t, w) candidates to pass every table gate
// (C3; C1, C2 and C4 leaned the M16-1243 re-grade more than 1.5 / 255 blue).
static const double kFilmTealOffsetAtFullStrength = 0.038;       // t / s: R down, B up at 0.10
static const double kFilmWarmOffsetAtFullStrength = 0.024;       // w / s: R up, B down at 0.48
static const double kFilmGreenShare = 0.15;                      // k: G's share of each offset (not scaled by s)
static const double kFilmBlackLiftAtFullStrength = 0.020;        // L / s: Y at 0
static const double kFilmShoulderOffsetAtFullStrength = 0.010;   // h / s: Y down at 0.80
static const double kFilmWhiteRollAtFullStrength = 0.030;        // c / s: Y at 1 is 1 - c
static const double kFilmTealZero = 0.20;                        // the teal lift ends here; 0.20..0.28 is neutral
static const double kFilmNeutralEnd = 0.28;
static const double kFilmWarmKnot = 0.48;                        // the warm peak
static const double kFilmWarmEnd = 0.75;                         // identity again from here to 1

// film-v2 (LOOK-ASSIST-FILM-FLAVOR-2, #328): legacy, not selectable. Kept so a receipt saved under it is still recognised
// and for the frame-locked comparison. Its knots: teal peaks at 0.10 and ends at 0.20, 0.20..0.26 is neutral, warm peaks
// at 0.52 with a 0.3 w tail at 0.85. k and the Y line are v3's (unchanged).
static const double kFilmV2TealOffsetAtFullStrength = 0.035;     // t / s: R down, B up at 0.10
static const double kFilmV2WarmOffsetAtFullStrength = 0.045;     // w / s: R up, B down at 0.52 (0.3 w at 0.85)
static const double kFilmV2TealZero = 0.20;
static const double kFilmV2NeutralEnd = 0.26;

// film-v1 (LOOK-ASSIST-FILM-FLAVOR-1, #319): legacy, kept so a receipt saved under it is still recognised and for the
// frame-locked comparison. Not selectable anywhere.
static const double kFilmV1ShadowOffsetAtFullStrength = 0.022;      // a / s, at x = 0.18
static const double kFilmV1HighlightOffsetAtFullStrength = 0.030;   // b / s, at x = 0.72

LookAssistFilmGrade lookAssistFilmGradeForScene( LookAssistScene scene )
{
    LookAssistFilmGrade grade;
    const int index = static_cast<int>( scene );
    if( index < 0 || index >= kFilmGradeScenes ) return grade;
    grade.strength = kFilmGradeStrength[index];
    grade.tealOffset = kFilmTealOffsetAtFullStrength * grade.strength;
    grade.warmOffset = kFilmWarmOffsetAtFullStrength * grade.strength;
    grade.greenShare = kFilmGreenShare;
    grade.blackLift = kFilmBlackLiftAtFullStrength * grade.strength;
    grade.shoulderOffset = kFilmShoulderOffsetAtFullStrength * grade.strength;
    grade.whiteRoll = kFilmWhiteRollAtFullStrength * grade.strength;
    return grade;
}

LookAssistFilmGrade lookAssistFilmGradeV2ForScene( LookAssistScene scene )
{
    LookAssistFilmGrade grade = lookAssistFilmGradeForScene( scene );
    grade.tealOffset = kFilmV2TealOffsetAtFullStrength * grade.strength;
    grade.warmOffset = kFilmV2WarmOffsetAtFullStrength * grade.strength;
    return grade;
}

LookAssistFilmGradeV1 lookAssistFilmGradeV1ForScene( LookAssistScene scene )
{
    LookAssistFilmGradeV1 grade;
    const int index = static_cast<int>( scene );
    if( index < 0 || index >= kFilmGradeScenes ) return grade;
    grade.strength = kFilmGradeStrength[index];
    grade.shadowOffset = kFilmV1ShadowOffsetAtFullStrength * grade.strength;
    grade.highlightOffset = kFilmV1HighlightOffsetAtFullStrength * grade.strength;
    return grade;
}

QString lookAssistFilmGradeId()
{
    return QStringLiteral("film-v3");
}

namespace
{
// One curve line as Curves::configuration writes it: "x;y;" per point, each number via QString("%1").arg(double).
QString filmCurveLine( const double *xs, const double *ys, int count )
{
    QString line;
    for( int i = 0; i < count; ++i )
        line.append( QString( "%1;%2;" ).arg( xs[i] ).arg( ys[i] ) );
    return line;
}
} // namespace

QString lookAssistFilmGradationCurve( LookAssistScene scene )
{
    return lookAssistFilmGradationCurve( lookAssistFilmGradeForScene( scene ) );
}

QString lookAssistFilmGradationCurve( const LookAssistFilmGrade &g )
{
    const double t = g.tealOffset, w = g.warmOffset, k = g.greenShare;
    const double toneX[] = { 1e-5, 0.50, 0.80, 1.0 };
    const double toneY[] = { g.blackLift, 0.50, 0.80 - g.shoulderOffset, 1.0 - g.whiteRoll };
    const double knotX[] = { 1e-5, 0.10, kFilmTealZero, kFilmNeutralEnd, kFilmWarmKnot, kFilmWarmEnd, 1.0 };
    const double redY[] = { 1e-5, 0.10 - t, kFilmTealZero, kFilmNeutralEnd, kFilmWarmKnot + w, kFilmWarmEnd, 1.0 };
    const double greenY[] = { 1e-5, 0.10 + k * t, kFilmTealZero, kFilmNeutralEnd, kFilmWarmKnot + k * w, kFilmWarmEnd, 1.0 };
    const double blueY[] = { 1e-5, 0.10 + t, kFilmTealZero, kFilmNeutralEnd, kFilmWarmKnot - w, kFilmWarmEnd, 1.0 };
    return filmCurveLine( toneX, toneY, 4 ) + QStringLiteral("?") + filmCurveLine( knotX, redY, 7 ) + QStringLiteral("?")
         + filmCurveLine( knotX, greenY, 7 ) + QStringLiteral("?") + filmCurveLine( knotX, blueY, 7 );
}

QString lookAssistFilmGradationCurveV2( LookAssistScene scene )
{
    const LookAssistFilmGrade g = lookAssistFilmGradeV2ForScene( scene );
    const double t = g.tealOffset, w = g.warmOffset, k = g.greenShare;
    const double toneX[] = { 1e-5, 0.50, 0.80, 1.0 };
    const double toneY[] = { g.blackLift, 0.50, 0.80 - g.shoulderOffset, 1.0 - g.whiteRoll };
    const double knotX[] = { 1e-5, 0.10, kFilmV2TealZero, kFilmV2NeutralEnd, 0.52, 0.85, 1.0 };
    const double redY[] = { 1e-5, 0.10 - t, kFilmV2TealZero, kFilmV2NeutralEnd, 0.52 + w, 0.85 + 0.3 * w, 1.0 };
    const double greenY[] = { 1e-5, 0.10 + k * t, kFilmV2TealZero, kFilmV2NeutralEnd, 0.52 + k * w, 0.85 + 0.3 * k * w, 1.0 };
    const double blueY[] = { 1e-5, 0.10 + t, kFilmV2TealZero, kFilmV2NeutralEnd, 0.52 - w, 0.85 - 0.3 * w, 1.0 };
    return filmCurveLine( toneX, toneY, 4 ) + QStringLiteral("?") + filmCurveLine( knotX, redY, 7 ) + QStringLiteral("?")
         + filmCurveLine( knotX, greenY, 7 ) + QStringLiteral("?") + filmCurveLine( knotX, blueY, 7 );
}

QString lookAssistFilmGradationCurveV1( LookAssistScene scene )
{
    const LookAssistFilmGradeV1 g = lookAssistFilmGradeV1ForScene( scene );
    const double identityX[] = { 1e-5, 1.0 };
    const double knotX[] = { 1e-5, 0.18, 0.45, 0.72, 1.0 };
    const double redY[] = { 1e-5, 0.18 - g.shadowOffset, 0.45, 0.72 + g.highlightOffset, 1.0 };
    const double blueY[] = { 1e-5, 0.18 + g.shadowOffset, 0.45, 0.72 - g.highlightOffset, 1.0 };
    const QString identity = filmCurveLine( identityX, identityX, 2 );
    return identity + QStringLiteral("?") + filmCurveLine( knotX, redY, 5 ) + QStringLiteral("?")
         + identity + QStringLiteral("?") + filmCurveLine( knotX, blueY, 5 );
}

// A token toFloat reads as a finite number (the value the parse stores is the same toFloat's). nan and inf are no knot:
// every tolerance comparison with nan is false, so a nan knot passed as identity (r4, sol r3 B2 on 875d5e40).
static bool gradationTokenIsNumber( const QString &token )
{
    bool number = false;
    const float value = token.toFloat( &number );
    return number && std::isfinite( value );
}

int lookAssistParseGradationCurve( const QString &curve, std::vector<LookAssistGradationPoint> lines[4],
                                   bool *wellFormed )
{
    // As in Curves and ReceiptGradeApplier, the last ';' is optional.
    QString config = curve;
    int read = 0;
    bool formed = true;
    for( int i = 0; i < 4; ++i )
    {
        lines[i].clear();
        if( config.size() <= 0 ) break;
        while( config.size() > 0 && !config.startsWith( QLatin1Char('?') ) )
        {
            auto takeValue = [&config]() {
                const int sep = config.indexOf( QLatin1Char(';') );
                const int mark = config.indexOf( QLatin1Char('?') );
                const bool terminated = sep >= 0 && ( mark < 0 || sep < mark );
                const int end = terminated ? sep : ( mark < 0 ? config.size() : mark );
                const QString value = config.left( end );
                config.remove( 0, end + ( terminated ? 1 : 0 ) );
                return value;
            };
            LookAssistGradationPoint point;
            const QString xText = takeValue();
            const QString yText = takeValue();
            point.x = xText.toFloat();
            point.y = yText.toFloat();
            if( !gradationTokenIsNumber( xText ) || !gradationTokenIsNumber( yText ) ) formed = false;
            lines[i].push_back( point );
        }
        config.remove( 0, 1 );   // the '?'
        ++read;
    }
    // Text after the fourth line is no part of any curve the widget writes (r4, sol r3 B2): not well formed.
    if( read == 4 && !config.isEmpty() ) formed = false;
    if( wellFormed ) *wellFormed = formed;
    return read;
}

// One curve value is another's within 1e-6, as parsed. Both must be finite: toFloat reads "nan" and "inf", and a NaN
// difference compares false both ways, so a "> 1e-6 means different" test would call a nan point equal to anything
// (LOOK-ASSIST-FLAVOR-DISTINCT-1 r2, sol r1c A1). Every curve comparison below goes through this one test. It also
// stands in for this card's former gradationValueNear (EXPORT-PRORES-LOOK-ASSIST-1 r4), whose nan refusal it keeps.
static bool lookAssistGradationValueWithin( double a, double b )
{
    return std::isfinite( a ) && std::isfinite( b ) && std::fabs( a - b ) <= 1e-6;
}

bool lookAssistIsDefaultGradationCurve( const QString &curve )
{
    if( curve.trimmed().isEmpty() ) return true;
    std::vector<LookAssistGradationPoint> lines[4];
    bool wellFormed = false;
    // A malformed or non-finite curve is never the default, so no grade is laid over it and the push refuses it with
    // its warning (r4, sol r3 B2 on 875d5e40).
    if( lookAssistParseGradationCurve( curve, lines, &wellFormed ) != 4 || !wellFormed ) return false;
    for( const std::vector<LookAssistGradationPoint> &line : lines )
    {
        if( line.size() != 2 ) return false;
        if( !lookAssistGradationValueWithin( line[0].x, 1e-5 ) || !lookAssistGradationValueWithin( line[0].y, 1e-5 ) ) return false;
        if( !lookAssistGradationValueWithin( line[1].x, 1.0 ) || !lookAssistGradationValueWithin( line[1].y, 1.0 ) ) return false;
    }
    return true;
}

QString lookAssistFilmGradeDecision( LookAssistFlavor flavor, const QString &currentCurve )
{
    if( flavor != LookAssistFlavor::Film ) return QStringLiteral("none");
    return lookAssistIsDefaultGradationCurve( currentCurve ) ? lookAssistFilmGradeId() : QStringLiteral("skipped_user_curve");
}

bool lookAssistFilmOwnsGradationCurve( const QString &curve )
{
    std::vector<LookAssistGradationPoint> current[4];
    bool wellFormed = false;
    // A malformed curve is the user's, never a grade's: its restore keeps it (r4, sol r3 B2 sibling).
    if( lookAssistParseGradationCurve( curve, current, &wellFormed ) != 4 || !wellFormed ) return false;
    // Every curve a Film grade ever laid: v3's and the legacy v2's (#328) and v1's (#319), for every scene.
    for( int version = 1; version <= 3; ++version )
        for( int s = 0; s < kFilmGradeScenes; ++s )
        {
            const LookAssistScene scene = static_cast<LookAssistScene>( s );
            std::vector<LookAssistGradationPoint> film[4];
            lookAssistParseGradationCurve( version == 3 ? lookAssistFilmGradationCurve( scene )
                                           : version == 2 ? lookAssistFilmGradationCurveV2( scene )
                                                          : lookAssistFilmGradationCurveV1( scene ), film );
            bool same = true;
            for( int i = 0; i < 4 && same; ++i )
            {
                same = current[i].size() == film[i].size();
                for( size_t p = 0; p < film[i].size() && same; ++p )
                    same = lookAssistGradationValueWithin( current[i][p].x, film[i][p].x )
                        && lookAssistGradationValueWithin( current[i][p].y, film[i][p].y );
            }
            if( same ) return true;
        }
    return false;
}

// The Kodak Vision3 50D grade: the ONE strength table, one row per scene in LookAssistScene order (docs/look-assist-
// vision50d.md, between the vision50d-table markers). Constant: the owner judged one curve; the table exists so a later
// card can lower a scene without touching the builder. 0.70 (hub ruling 2026-10-15): at 1.0 the re-grade lean R2 failed.
static const double kVision50dGradeStrength[] =
{
    0.70,   // Night
    0.70,   // ArtificialLights
    0.70,   // Shade
    0.70,   // BrightSun
};
static const int kVision50dGradeScenes =
    static_cast<int>( sizeof( kVision50dGradeStrength ) / sizeof( kVision50dGradeStrength[0] ) );

LookAssistVision50dGrade lookAssistVision50dGradeForScene( LookAssistScene scene )
{
    LookAssistVision50dGrade grade;
    const int index = static_cast<int>( scene );
    if( index < 0 || index >= kVision50dGradeScenes ) return grade;
    grade.strength = kVision50dGradeStrength[index];
    return grade;
}

QString lookAssistVision50dGradeId()
{
    return QStringLiteral("vision50d-v1");
}

QString lookAssistVision50dGradationCurve( LookAssistScene scene )
{
    return lookAssistVision50dGradationCurve( lookAssistVision50dGradeForScene( scene ) );
}

QString lookAssistVision50dGradationCurve( const LookAssistVision50dGrade &g )
{
    // The owner's knots (look C, "Vision3 50D clean"); each point moves from identity toward them by the strength.
    const double s = g.strength;
    const auto at = [s]( double x, double yOwner ) { return x + s * ( yOwner - x ); };
    const double toneX[] = { 1e-5, 0.18, 0.50, 0.82, 1.0 };
    const double toneY[] = { at( 1e-5, 0.005 ), at( 0.18, 0.15 ), at( 0.50, 0.51 ), at( 0.82, 0.86 ), at( 1.0, 0.985 ) };
    const double knotX[] = { 1e-5, 0.50, 1.0 };
    const double redY[] = { at( 1e-5, 1e-5 ), at( 0.50, 0.505 ), at( 1.0, 1.0 ) };
    const double greenY[] = { at( 1e-5, 1e-5 ), at( 0.50, 0.50 ), at( 1.0, 1.0 ) };
    const double blueY[] = { at( 1e-5, 1e-5 ), at( 0.50, 0.495 ), at( 1.0, 1.0 ) };
    return filmCurveLine( toneX, toneY, 5 ) + QStringLiteral("?") + filmCurveLine( knotX, redY, 3 ) + QStringLiteral("?")
         + filmCurveLine( knotX, greenY, 3 ) + QStringLiteral("?") + filmCurveLine( knotX, blueY, 3 );
}

namespace
{
// Point for point, within 1e-6 as parsed, every value finite: the same comparison Film's ownership makes.
bool sameGradationCurve( const std::vector<LookAssistGradationPoint> a[4], const std::vector<LookAssistGradationPoint> b[4] )
{
    for( int i = 0; i < 4; ++i )
    {
        if( a[i].size() != b[i].size() ) return false;
        for( size_t p = 0; p < b[i].size(); ++p )
            if( !lookAssistGradationValueWithin( a[i][p].x, b[i][p].x ) || !lookAssistGradationValueWithin( a[i][p].y, b[i][p].y ) )
                return false;
    }
    return true;
}
} // namespace

bool lookAssistVision50dOwnsGradationCurve( const QString &curve )
{
    std::vector<LookAssistGradationPoint> current[4];
    bool wellFormed = false;
    // As Film's: a malformed curve is never the grade's (r4, sol r3 B2 sibling).
    if( lookAssistParseGradationCurve( curve, current, &wellFormed ) != 4 || !wellFormed ) return false;
    for( int s = 0; s < kVision50dGradeScenes; ++s )
    {
        std::vector<LookAssistGradationPoint> laid[4];
        lookAssistParseGradationCurve( lookAssistVision50dGradationCurve( static_cast<LookAssistScene>( s ) ), laid );
        if( sameGradationCurve( current, laid ) ) return true;
    }
    return false;
}

// The ARRI Alexa grade, alexa-v1 (LOOK-ASSIST-FLAVOR-DISTINCT-1): the ONE strength table, one row per scene in
// LookAssistScene order. Night is lighter: the picture is rescued from the dark, and a long shoulder there only dims lamps.
static const double kAlexaGradeStrength[] =
{
    0.70,   // Night
    1.00,   // ArtificialLights
    1.00,   // Shade
    1.00,   // BrightSun
};
static const int kAlexaGradeScenes = static_cast<int>( sizeof( kAlexaGradeStrength ) / sizeof( kAlexaGradeStrength[0] ) );

LookAssistAlexaGrade lookAssistAlexaGradeForScene( LookAssistScene scene )
{
    LookAssistAlexaGrade grade;
    const int index = static_cast<int>( scene );
    if( index < 0 || index >= kAlexaGradeScenes ) return grade;
    grade.strength = kAlexaGradeStrength[index];
    return grade;
}

QString lookAssistAlexaGradeId()
{
    return QStringLiteral("alexa-v1");
}

QString lookAssistAlexaGradationCurve( LookAssistScene scene )
{
    return lookAssistAlexaGradationCurve( lookAssistAlexaGradeForScene( scene ) );
}

QString lookAssistAlexaGradationCurve( const LookAssistAlexaGrade &g )
{
    // Knots at full strength (the header's table): clean neutral black toe (zero matte lift) and a strictly concave
    // progressive LogC-style highlight shoulder (consecutive chord slopes 0.948 -> 0.848 -> 0.756 -> 0.650); each point
    // moves from identity toward them by the scene strength.
    const double s = g.strength;
    const auto at = [s]( double x, double yFull ) { return x + s * ( yFull - x ); };
    const double toneX[] = { 1e-5, 0.18, 0.45, 0.70, 0.88, 1.0 };
    const double toneY[] = { at( 1e-5, 1e-5 ), at( 0.18, 0.162 ), at( 0.45, 0.418 ), at( 0.70, 0.630 ), at( 0.88, 0.766 ),
                             at( 1.0, 0.844 ) };
    const double knotX[] = { 1e-5, 0.35, 0.65, 1.0 };
    const double redY[] = { at( 1e-5, 1e-5 ), at( 0.35, 0.354 ), at( 0.65, 0.657 ), at( 1.0, 1.0 ) };
    const double greenY[] = { at( 1e-5, 1e-5 ), at( 0.35, 0.351 ), at( 0.65, 0.651 ), at( 1.0, 1.0 ) };
    const double blueY[] = { at( 1e-5, 1e-5 ), at( 0.35, 0.347 ), at( 0.65, 0.646 ), at( 1.0, 1.0 ) };
    return filmCurveLine( toneX, toneY, 6 ) + QStringLiteral("?") + filmCurveLine( knotX, redY, 4 ) + QStringLiteral("?")
         + filmCurveLine( knotX, greenY, 4 ) + QStringLiteral("?") + filmCurveLine( knotX, blueY, 4 );
}

QString lookAssistAlexaGradationCurveLegacyV1( LookAssistScene scene )
{
    const double s = lookAssistAlexaGradeForScene( scene ).strength;
    const auto at = [s]( double x, double yFull ) { return x + s * ( yFull - x ); };
    const double toneX[] = { 1e-5, 0.18, 0.45, 0.70, 0.88, 1.0 };
    const double toneY[] = { at( 1e-5, 0.010 ), at( 0.18, 0.176 ), at( 0.45, 0.455 ), at( 0.70, 0.688 ), at( 0.88, 0.835 ),
                             at( 1.0, 0.945 ) };
    const double knotX[] = { 1e-5, 0.35, 0.65, 1.0 };
    const double redY[] = { at( 1e-5, 1e-5 ), at( 0.35, 0.354 ), at( 0.65, 0.657 ), at( 1.0, 1.0 ) };
    const double greenY[] = { at( 1e-5, 1e-5 ), at( 0.35, 0.351 ), at( 0.65, 0.651 ), at( 1.0, 1.0 ) };
    const double blueY[] = { at( 1e-5, 1e-5 ), at( 0.35, 0.347 ), at( 0.65, 0.646 ), at( 1.0, 1.0 ) };
    return filmCurveLine( toneX, toneY, 6 ) + QStringLiteral("?") + filmCurveLine( knotX, redY, 4 ) + QStringLiteral("?")
         + filmCurveLine( knotX, greenY, 4 ) + QStringLiteral("?") + filmCurveLine( knotX, blueY, 4 );
}

bool lookAssistAlexaOwnsGradationCurve( const QString &curve )
{
    std::vector<LookAssistGradationPoint> current[4];
    bool wellFormed = false;
    if( lookAssistParseGradationCurve( curve, current, &wellFormed ) != 4 || !wellFormed ) return false;
    for( int s = 0; s < kAlexaGradeScenes; ++s )
    {
        const LookAssistScene scene = static_cast<LookAssistScene>( s );
        std::vector<LookAssistGradationPoint> laid[4];
        lookAssistParseGradationCurve( lookAssistAlexaGradationCurve( scene ), laid );
        if( sameGradationCurve( current, laid ) ) return true;
        lookAssistParseGradationCurve( lookAssistAlexaGradationCurveLegacyV1( scene ), laid );
        if( sameGradationCurve( current, laid ) ) return true;
    }
    return false;
}

bool lookAssistGradeOwnsGradationCurve( const QString &curve )
{
    return lookAssistFilmOwnsGradationCurve( curve ) || lookAssistVision50dOwnsGradationCurve( curve )
        || lookAssistAlexaOwnsGradationCurve( curve );
}

QString lookAssistGradationCurveAfterFilmRestore( const QString &currentCurve, const QString &baselineCurve )
{
    // Any Look Assist grade's curve (Film's, Kodak Vision3 50D's or ARRI Alexa's) goes back to the baseline; a user's edit
    // is kept. Ownership is by shape on purpose, across flavors: a curve any of the three grades lays is owned whichever
    // flavor the receipt names (docs/look-assist-flavors.md). Binding it to the laying grade is
    // LOOK-ASSIST-CURVE-OWNERSHIP-BY-LAYING-GRADE-1.
    return lookAssistGradeOwnsGradationCurve( currentCurve ) ? baselineCurve : currentCurve;
}

bool lookAssistFlavorLaysGradationCurve( LookAssistFlavor flavor )
{
    return flavor == LookAssistFlavor::Film || flavor == LookAssistFlavor::Vision50d || flavor == LookAssistFlavor::Alexa;
}

QString lookAssistGradeIdForFlavor( LookAssistFlavor flavor )
{
    if( flavor == LookAssistFlavor::Film ) return lookAssistFilmGradeId();
    if( flavor == LookAssistFlavor::Vision50d ) return lookAssistVision50dGradeId();
    if( flavor == LookAssistFlavor::Alexa ) return lookAssistAlexaGradeId();
    return QString();
}

QString lookAssistGradeDecision( LookAssistFlavor flavor, const QString &currentCurve )
{
    if( flavor == LookAssistFlavor::Film ) return lookAssistFilmGradeDecision( flavor, currentCurve );
    if( flavor != LookAssistFlavor::Vision50d && flavor != LookAssistFlavor::Alexa ) return QStringLiteral("none");
    return lookAssistIsDefaultGradationCurve( currentCurve ) ? lookAssistGradeIdForFlavor( flavor )
                                                             : QStringLiteral("skipped_user_curve");
}

QString lookAssistGradationCurveForFlavor( LookAssistFlavor flavor, LookAssistScene scene )
{
    if( flavor == LookAssistFlavor::Film ) return lookAssistFilmGradationCurve( scene );
    if( flavor == LookAssistFlavor::Vision50d ) return lookAssistVision50dGradationCurve( scene );
    if( flavor == LookAssistFlavor::Alexa ) return lookAssistAlexaGradationCurve( scene );
    return QString();
}

LookAssistPreset presetForLookAssistScene( LookAssistScene scene,
                                           const LookAssistStats &stats,
                                           const LookAssistStats *colorStats,
                                           const LookAssistStats *displayStats,
                                           LookAssistFlavor flavor,
                                           bool dynamic )
{
    LookAssistPreset preset;
    preset.dynamicLook = dynamic;
    int targetMedian = 110;

    switch( scene )
    {
    case LookAssistScene::Night:
        targetMedian = 94;
        preset.contrast = 8;
        preset.pivot = 46;
        preset.shadows = 28;
        preset.highlights = -18;
        preset.vibrance = 3;
        break;
    case LookAssistScene::ArtificialLights:
        targetMedian = 96;
        preset.contrast = 10;
        preset.pivot = 50;
        preset.shadows = 10;
        preset.highlights = -24;
        preset.vibrance = 2;
        break;
    case LookAssistScene::Shade:
        targetMedian = 112;
        preset.contrast = 9;
        preset.pivot = 55;
        preset.shadows = 12;
        preset.highlights = -12;
        preset.vibrance = 5;
        break;
    case LookAssistScene::BrightSun:
        targetMedian = 118;
        preset.contrast = 6;
        preset.pivot = 60;
        preset.shadows = 4;
        preset.highlights = -30;
        preset.vibrance = 0;
        break;
    }

    const bool highKeyScene = lookAssistIsHighKeyScene( stats, colorStats, displayStats );
    const bool floorLiftedNightThumbnail =
        lookAssistIsFloorLiftedNightThumbnail( scene, stats );
    const bool flatNoiseFloorThumbnail =
        lookAssistIsFlatNoiseFloorThumbnail( scene, stats );
    if( highKeyScene )
    {
        targetMedian = 188;
        preset.contrast = qMin( preset.contrast, 8 );
        preset.shadows = qMax( preset.shadows, 4 );
        preset.highlights = -12;
    }
    const double sourceMedian = floorLiftedNightThumbnail
        ? qMax( 2.0, ( stats.median - stats.p05 ) + 2.0 )
        : qMax( 1.0, stats.median );
    int exposure = lookAssistExposureForTarget( sourceMedian, targetMedian, 0 );
    int maxExposure = 180;
    int minExposure = -140;
    double p95Ceiling = 172.0;
    double p99Ceiling = 218.0;
    if( highKeyScene )
    {
        maxExposure = 0;
        minExposure = -35;
        p95Ceiling = 236.0;
        p99Ceiling = 248.0;
    }
    else if( scene == LookAssistScene::Night )
    {
        maxExposure = ( stats.p99 < 55.0 ) ? 380 : 260;
        if( flatNoiseFloorThumbnail )
            maxExposure = qMin( maxExposure, 170 );
        minExposure = -40;
        p95Ceiling = floorLiftedNightThumbnail ? 124.0 : 142.0;
        p99Ceiling = floorLiftedNightThumbnail ? 160.0 : 188.0;
    }
    else if( scene == LookAssistScene::ArtificialLights )
    {
        maxExposure = 220;
        minExposure = -120;
        p95Ceiling = 150.0;
        p99Ceiling = 194.0;
    }
    else if( scene == LookAssistScene::BrightSun )
    {
        maxExposure = 0;
        minExposure = -180;
        p95Ceiling = 146.0;
        p99Ceiling = 184.0;
    }

    int highlightCap = maxExposure;
    highlightCap = qMin( highlightCap, lookAssistExposureForTarget( stats.p95, p95Ceiling, highlightCap ) );
    highlightCap = qMin( highlightCap, lookAssistExposureForTarget( stats.p99, p99Ceiling, highlightCap ) );
    if( stats.clipHigh > 0.002 )
        highlightCap = qMin( highlightCap, 0 );
    exposure = qMin( exposure, highlightCap );

    exposure = qBound( minExposure, exposure, maxExposure );
    if( scene == LookAssistScene::BrightSun )
        exposure = qMin( exposure, 0 );
    if( scene == LookAssistScene::Night )
        exposure = qMax( exposure, 0 );

    bool dualIsoBacklitLiftApplied = false;
    const bool dualIsoRecoveryClip = stats.sceneRecoveryStops >= 2.0;
    // Measured chroma artifact ratios work even when neutral balanceSamples are sparse (via processed* fields).
    const double effectiveGreenArtifactRatio = qMax(
        stats.processedGreenArtifactRatio,
        colorStats ? colorStats->greenArtifactRatio : 0.0 );
    const double effectiveMagentaArtifactRatio = qMax(
        stats.processedMagentaArtifactRatio,
        colorStats ? colorStats->magentaArtifactRatio : 0.0 );
    // Night-only neon spike check: never suppresses daytime backlit Shade recovery (blue pools / red clothing).
    const bool nightNeonSpike =
        scene == LookAssistScene::Night
        && ( effectiveGreenArtifactRatio >= 0.02 || effectiveMagentaArtifactRatio >= 0.02 );
    if( displayStats != nullptr && displayStats->median > 0.0 )
    {
        const int displayTarget = highKeyScene ? 188 : lookAssistDisplayTargetMedianForScene( scene );
        const int strictDisplayCap = lookAssistExposureForTarget(
            qMax( 1.0, displayStats->p99 ), 440.0, 400 );
        int displayCap = strictDisplayCap;
        // Never lift a display-metered frame upward past already-clipping highlights (> 0.2% over video white),
        // matching the raw path's clipHigh > 0.002 ceiling and the median-one aboveVideoWhite gate.
        if( displayStats->aboveVideoWhite > 0.002 )
            displayCap = qMin( displayCap, 0 );
        // High-DR backlit Dual-ISO clips (e.g., shaded foreground subject against bright sky or indoor subject
        // backlit by a bright window): require zero pre-existing over-white channel clipping (aboveVideoWhite <= 0.002),
        // p99 well below video white (<= 210), dark body (p95 <= 35), high contrast ratio (p99 >= 4 * p95), and no
        // night neon spikes. Night stays tightly bounded (+60 over strict cap, <= +240) so moody night scenes
        // never blow into highlight solarization.
        if( dualIsoRecoveryClip
         && !nightNeonSpike
         && displayStats->aboveVideoWhite <= 0.002
         && displayStats->p95 > 1.0
         && displayStats->p95 <= 35.0
         && displayStats->p99 >= 75.0
         && displayStats->p99 <= 210.0
         && displayStats->p99 >= displayStats->p95 * 4.0 )
        {
            const int maxExtra = ( scene == LookAssistScene::Night ) ? 60 : 115;
            const int maxCeiling = ( scene == LookAssistScene::Night ) ? 240 : 300;
            const int p95HeadroomCap = lookAssistExposureForTarget( displayStats->p95, 110.0, maxCeiling );
            const int relaxedCap = qMin( maxCeiling, qMin( p95HeadroomCap, strictDisplayCap + maxExtra ) );
            if( relaxedCap > displayCap )
            {
                displayCap = relaxedCap;
                dualIsoBacklitLiftApplied = true;
            }
        }
        int displayExposure = 0;
        if( displayStats->median > 1.0 )
            displayExposure = lookAssistExposureForTarget( displayStats->median, (double)displayTarget, 0 );
        else if( displayStats->p99 > 16.0
              && displayStats->p99 <= 235.0
              && displayStats->aboveVideoWhite <= 0.002 )
            // A median of one code value carries no mid-tone reading, so the highlights govern. Not when p99 is at
            // or below video black (16): that frame is noise and the lift would only raise it. Not when p99 or more
            // than 0.2% of the display has a channel above video white (235): the lift would push those pixels into clip.
            displayExposure = displayCap;
        else if( dualIsoRecoveryClip
              && !nightNeonSpike
              && displayStats->aboveVideoWhite <= 0.002
              && displayStats->p95 > 1.0
              && displayStats->p95 <= 16.0
              && displayStats->p99 > 8.0
              && displayStats->p99 <= 16.0 )
        {
            // Unclipped Dual-ISO dark indoor clip at display median=1 with real shadow detail in 8 < p99 <= 16
            // and zero over-white clipping: gentle bounded lift (+2.20 EV max) without solarizing dark shadow noise.
            displayExposure = qMin( 220, displayCap );
            dualIsoBacklitLiftApplied = true;
        }
        displayExposure = qMin( displayExposure, displayCap );
        // Night neon protection (M12-1845): when a Dual-ISO Night clip exhibits strong neon green/magenta
        // spikes (even with sparse neutral samples), cap exposure gently (<= +1.60 EV) so bright neon never
        // clips into purple/magenta solarization halos.
        if( scene == LookAssistScene::Night
         && dualIsoRecoveryClip
         && ( effectiveGreenArtifactRatio >= 0.04 || effectiveMagentaArtifactRatio >= 0.04 ) )
        {
            displayExposure = qMin( displayExposure, 160 );
        }
        exposure = qBound( -120, displayExposure, 380 );
        if( highKeyScene )
            exposure = qBound( -35, exposure, 0 );
        if( scene == LookAssistScene::BrightSun )
            exposure = qMin( exposure, 0 );
        if( scene == LookAssistScene::Night )
            exposure = qMax( exposure, 0 );
    }

    preset.exposure = exposure;
    preset.protectNightShadows = floorLiftedNightThumbnail && displayStats
        && displayStats->median > 0.0 && displayStats->median <= 4.0
        && displayStats->p99 > 16.0 && displayStats->p99 <= 210.0
        && displayStats->aboveVideoWhite <= 0.002 && !nightNeonSpike;

    if( stats.dynamicRange < 100.0 ) preset.contrast += 6;
    else if( stats.dynamicRange < 130.0 ) preset.contrast += 3;
    else if( stats.dynamicRange > 180.0 ) preset.contrast -= 4;

    if( stats.p05 < 18.0 ) preset.shadows += 8;
    if( stats.p05 < 12.0 ) preset.shadows += 6;
    if( floorLiftedNightThumbnail ) preset.shadows = qMax( preset.shadows, 32 );
    if( dualIsoRecoveryClip
     && lookAssistIsFlatFloorRawThumbnail( stats )
     && displayStats != nullptr
     && displayStats->median > 0.0
     && displayStats->median <= 4.0 )
    {
        preset.shadows = qMax( preset.shadows, 28 );
    }
    if( dualIsoBacklitLiftApplied )
    {
        preset.shadows = qMax( preset.shadows, 44 );
        preset.highlights = qMin( preset.highlights, -40 );
    }
    if( stats.clipHigh > 0.010 ) preset.highlights -= 8;
    if( stats.clipHigh > 0.020 ) preset.highlights -= 8;
    const double exposureScale = pow( 2.0, exposure / 100.0 );
    const double projectedP95 = stats.p95 * exposureScale;
    const double projectedP99 = stats.p99 * exposureScale;
    if( projectedP95 > p95Ceiling - 2.0 ) preset.highlights -= 8;
    if( projectedP99 > p99Ceiling - 2.0 ) preset.highlights -= 8;
    if( highKeyScene )
    {
        preset.highlights = qMax( preset.highlights, -18 );
        preset.shadows = qMax( preset.shadows, 4 );
        preset.contrast = qMin( preset.contrast, 8 );
    }

    if( scene == LookAssistScene::BrightSun )
    {
        preset.shadows = qMin( preset.shadows, 6 );
        preset.vibrance = qMin( preset.vibrance, 2 );
    }

    const LookAssistStats &balanceStats = colorStats ? *colorStats : stats;
    const bool processedFloorLiftedBalance = colorStats && floorLiftedNightThumbnail;
    const bool processedFlatFloorBalance =
        colorStats && ( floorLiftedNightThumbnail || ( lookAssistIsFlatFloorRawThumbnail( stats ) && dualIsoRecoveryClip ) );
    const bool lowSignalFloorLiftedBalance =
        processedFloorLiftedBalance &&
        balanceStats.median > 0.0 &&
        balanceStats.median < 32.0;
    const double magentaGreenAxis = balanceStats.balanceG - ( ( balanceStats.balanceR + balanceStats.balanceB ) * 0.5 );
    const double blueAmberAxis = balanceStats.balanceB - balanceStats.balanceR;
    const bool hasNeutralBalance = lookAssistHasNeutralBalanceSamples( balanceStats );
    const int tintCap = lookAssistAutoTintCap( scene, processedFloorLiftedBalance );
    const int tempCap = ( scene == LookAssistScene::BrightSun )
                      ? 250
                      : ( processedFloorLiftedBalance ? 420 : 500 );
    const double tintThreshold = processedFlatFloorBalance ? 6.0 : 10.0;
    const double tintGain = processedFlatFloorBalance ? 0.55 : 0.65;
    const double tempThreshold = processedFlatFloorBalance ? 6.0 : 14.0;
    const double tempGain = processedFlatFloorBalance ? 16.0 : 18.0;

    if( hasNeutralBalance && fabs( magentaGreenAxis ) >= tintThreshold )
    {
        // Positive tint counteracts green casts; negative tint counteracts magenta casts.
        preset.tintDelta = qBound( -tintCap, (int)qRound( magentaGreenAxis * tintGain ), tintCap );
    }

    if( hasNeutralBalance && fabs( blueAmberAxis ) >= tempThreshold )
    {
        // Positive temperature warms blue-heavy clips; negative temperature cools amber-heavy clips.
        preset.temperatureDelta = qBound( -tempCap, (int)qRound( blueAmberAxis * tempGain ), tempCap );
    }

    if( hasNeutralBalance && lowSignalFloorLiftedBalance )
    {
        if( magentaGreenAxis > -4.0 )
            preset.tintDelta = qMax( preset.tintDelta, 4 );
        if( blueAmberAxis <= -6.0 )
        {
            const int warmCastTemperatureDelta =
                qBound( -360,
                        (int)qRound( blueAmberAxis * 22.0 ),
                        -96 );
            preset.temperatureDelta =
                qMin( preset.temperatureDelta, warmCastTemperatureDelta );
        }
    }
    if( hasNeutralBalance
     && processedFloorLiftedBalance
     && magentaGreenAxis > 2.0
     && balanceStats.greenArtifactRatio >= 0.004
     && balanceStats.greenArtifactMeanAxis >= 25.0 )
    {
        const int artifactTintNudge =
            qBound( 0,
                    (int)qRound( balanceStats.greenArtifactMeanAxis * 0.18
                               + balanceStats.greenArtifactRatio * 120.0 ),
                    qMin( 6, tintCap ) );
        preset.tintDelta = qBound( -tintCap,
                                   preset.tintDelta + artifactTintNudge,
                                   tintCap );
    }

    // The only flavor code in this function: Classic never enters it. Tone sliders only; exposure and the white
    // balance deltas above are left exactly as the analysis made them.
    lookAssistApplyFlavorDeltas( &preset, scene, flavor );

    // After every adjustment above, the flavor included: the recovery moves a slider only where the preset does not already
    // pull harder, so it never lowers shadows and never raises highlights. BrightSun caps the shadow TARGET at 6, its own
    // limit above, not the slider: shadows that a flavor lifted past 6 stay where the flavor put them.
    const LookAssistEttrSkyRecovery ettrSkyRecovery = lookAssistComputeEttrSkyRecovery(
        scene, stats, displayStats, floorLiftedNightThumbnail, flatNoiseFloorThumbnail, highKeyScene );
    preset.ettrSkyRecovery = ettrSkyRecovery.applied;
    preset.ettrSkyTargetHighlights = ettrSkyRecovery.targetHighlights;
    preset.ettrSkyTargetShadows = scene == LookAssistScene::BrightSun ? qMin( ettrSkyRecovery.targetShadows, 6 )
                                                                      : ettrSkyRecovery.targetShadows;
    lookAssistLayEttrSkyRecovery( &preset );

    preset.contrast = qBound( -100, preset.contrast, 100 );
    preset.pivot = qBound( 0, preset.pivot, 100 );
    preset.shadows = qBound( -100, preset.shadows, 100 );
    preset.highlights = qBound( -100, preset.highlights, 100 );
    preset.vibrance = qBound( -100, preset.vibrance, 100 );
    return preset;
}

bool lookAssistAllowGreenCastEscalation( bool canAnalyzeProcessedColor,
                                         bool analysisLiftedOrUnstable,
                                         int baseTint,
                                         int finalTint )
{
    if( finalTint <= -20 || ( finalTint - baseTint ) <= -20 )
        return true;
    return canAnalyzeProcessedColor && analysisLiftedOrUnstable;
}

bool lookAssistNeedsPostBalanceVerification( int baseTemperature,
                                             int finalTemperature,
                                             const QString &autoWhiteBalanceSource,
                                             bool autoWhiteBalanceValid )
{
    if( qAbs( finalTemperature - baseTemperature ) >= 800 )
        return true;
    if( autoWhiteBalanceValid
     && autoWhiteBalanceSource == QStringLiteral("raw-neutral-patch")
     && finalTemperature < 4500 )
        return true;
    return false;
}

bool lookAssistHasGlobalBlueCast( bool postStatsAvailable,
                                  const LookAssistStats &postStats,
                                  int temperatureDelta,
                                  int finalTemperature,
                                  bool neutralBalanceValid )
{
    if( !postStatsAvailable ) return false;
    if( temperatureDelta > -800 || finalTemperature > 4800 ) return false;
    if( postStats.visibleSamples < 32 ) return false;
    if( !std::isfinite( postStats.visibleMeanR )
     || !std::isfinite( postStats.visibleMeanG )
     || !std::isfinite( postStats.visibleMeanB ) )
        return false;

    const double visibleBlueAmber = postStats.visibleMeanB - postStats.visibleMeanR;
    if( !std::isfinite( visibleBlueAmber ) ) return false;

    const int minReliableNeutralSamples = qMax( 32, postStats.visibleSamples / 100 );
    const bool hasNeutralBalance = neutralBalanceValid
                                && lookAssistHasNeutralBalanceSamples( postStats )
                                && postStats.balanceSamples >= minReliableNeutralSamples
                                && std::isfinite( postStats.balanceR )
                                && std::isfinite( postStats.balanceB );
    if( hasNeutralBalance )
    {
        const double neutralBlueAmber = postStats.balanceB - postStats.balanceR;
        if( !std::isfinite( neutralBlueAmber ) ) return false;
        if( neutralBlueAmber >= 10.0 && visibleBlueAmber >= 12.0 )
            return true;
        if( neutralBlueAmber >= 18.0 && visibleBlueAmber >= 8.0 )
            return true;
        return false;
    }

    // Catastrophic over-cooling can wipe out neutral balance samples completely (every white wall
    // turns saturated blue with saturationProxy > luma/5). Catch it via whole-frame visible mean.
    return visibleBlueAmber >= 18.0
        && postStats.visibleMeanB > postStats.visibleMeanG + 4.0;
}

QString lookAssistPromoteGlobalBlueCastWarning( const QString &currentWarning,
                                                bool postStatsAvailable,
                                                const LookAssistStats &postStats,
                                                double postVisibleGreenAxis,
                                                int temperatureDelta,
                                                int finalTemperature,
                                                bool neutralBalanceValid )
{
    const bool alreadyFailsClosed = lookAssistColorCastShouldFailClosed(
        currentWarning,
        postStats.greenArtifactRatio,
        postStats.greenArtifactMeanAxis,
        postVisibleGreenAxis,
        postStatsAvailable );
    if( !alreadyFailsClosed
     && lookAssistHasGlobalBlueCast( postStatsAvailable,
                                     postStats,
                                     temperatureDelta,
                                     finalTemperature,
                                     neutralBalanceValid ) )
    {
        return QStringLiteral("global-blue-cast");
    }
    return currentWarning;
}

// Moved verbatim from platform/qt/MainWindow.cpp (LOOK-ASSIST-GREEN-ARTIFACT-FALLBACK-AT-LIFTED-EXPOSURE-1).
QString lookAssistColorCastWarning(
        bool postColorStatsValid,
        const LookAssistStats &postColorStats,
        double postVisibleGreenAxis,
        int finalTemperature,
        double postBlueAmberAxis,
        bool includeGreenWarnings,
        LookAssistFlavor flavor,
        int temperatureDelta )
{
    if( postColorStatsValid )
    {
        if( includeGreenWarnings
         && postColorStats.greenArtifactRatio >= 0.10
         && postColorStats.greenArtifactMeanAxis >= 25.0 )
        {
            return lookAssistPromoteGlobalBlueCastWarning(
                QStringLiteral("localized-green-artifact"),
                true,
                postColorStats,
                postVisibleGreenAxis,
                temperatureDelta,
                finalTemperature );
        }
        // High-vibrance flavors (Kodak Vision3 50D: +34..+48 vibrance) amplify existing warm/skin/wood or foliage
        // subject content across visibleMeanG - (R+B)/2 while leaving true neutrals unchanged
        // (docs/look-assist-vision50d.md). Artifact ratios also count vivid non-clipped subject pixels (e.g. a
        // green plant or magenta garment beside dead-neutral walls), so corroborating via artifact ratio >= 6%
        // requires same-sign neutral drift (|neutralGreenAxis| >= 4.0) alongside |postVisibleGreenAxis| >= 8.0;
        // stronger neutral drift (|neutralGreenAxis| >= 6.5), missing neutral samples, or catastrophic visible
        // cast (|postVisibleGreenAxis| >= 16.0) still fail closed immediately.
        const bool highVibranceFlavor = ( flavor == LookAssistFlavor::Vision50d );
        const bool hasNeutralBalance = lookAssistHasNeutralBalanceSamples( postColorStats );
        const double neutralGreenAxis = hasNeutralBalance
            ? postColorStats.balanceG - ( ( postColorStats.balanceR + postColorStats.balanceB ) * 0.5 )
            : 0.0;
        const bool driftedGreenArtifacts = std::isfinite( postColorStats.greenArtifactRatio )
            && postColorStats.greenArtifactRatio >= 0.06
            && neutralGreenAxis >= 4.0;
        const bool driftedMagentaArtifacts = std::isfinite( postColorStats.magentaArtifactRatio )
            && postColorStats.magentaArtifactRatio >= 0.06
            && neutralGreenAxis <= -4.0;
        const bool globalGreenCast = includeGreenWarnings
            && ( highVibranceFlavor
                ? ( postVisibleGreenAxis >= 16.0
                    || ( postVisibleGreenAxis >= 8.0
                         && ( !hasNeutralBalance || neutralGreenAxis >= 6.5 || driftedGreenArtifacts ) ) )
                : ( postVisibleGreenAxis >= 8.0 ) );
        if( globalGreenCast )
        {
            return QStringLiteral("global-green-cast");
        }
        const bool globalMagentaCast = highVibranceFlavor
            ? ( postVisibleGreenAxis <= -16.0
                || ( postVisibleGreenAxis <= -8.0
                     && ( !hasNeutralBalance || neutralGreenAxis <= -6.5 || driftedMagentaArtifacts ) ) )
            : ( postVisibleGreenAxis <= -8.0 );
        if( globalMagentaCast )
        {
            // Dead-neutral scenes with warm wood / skin-tone backgrounds (visibleMeanB - visibleMeanR <= -15) can
            // pull frame-mean visibleGreenAxis to -8..-10 while neutral surfaces stay centered (|neutralG| <= 4)
            // with negligible magenta pixels (< 1.5 %): require <= -12.0 before flagging global-magenta-cast so
            // genuine magenta (including neutral + magenta where visibleMeanB ~ visibleMeanR) still fails closed.
            const double visBA = postColorStats.visibleMeanB - postColorStats.visibleMeanR;
            const bool hasWarmVisibleBalance =
                std::isfinite( postColorStats.visibleMeanR )
                && std::isfinite( postColorStats.visibleMeanB )
                && std::isfinite( visBA )
                && visBA <= -15.0;
            const bool deadNeutralWithoutMagentaArtifacts =
                hasWarmVisibleBalance
                && lookAssistHasNeutralBalanceSamples( postColorStats )
                && std::isfinite( postColorStats.balanceR )
                && std::isfinite( postColorStats.balanceG )
                && std::isfinite( postColorStats.balanceB )
                && std::isfinite( postColorStats.magentaArtifactRatio )
                && fabs( postColorStats.balanceG - ( ( postColorStats.balanceR + postColorStats.balanceB ) * 0.5 ) ) <= 4.0
                && postColorStats.magentaArtifactRatio < 0.015;
            if( !deadNeutralWithoutMagentaArtifacts || postVisibleGreenAxis <= -12.0 )
            {
                return QStringLiteral("global-magenta-cast");
            }
        }
        if( lookAssistHasGlobalBlueCast( true, postColorStats, temperatureDelta, finalTemperature ) )
        {
            return QStringLiteral("global-blue-cast");
        }
        if( finalTemperature <= 5200 && postBlueAmberAxis >= 4.0 )
        {
            return QStringLiteral("cool-blue-cast");
        }
        if( finalTemperature >= 6800 && postBlueAmberAxis <= -4.0 )
        {
            return QStringLiteral("warm-amber-cast");
        }
    }
    return QStringLiteral("none");
}

// Moved verbatim from platform/qt/MainWindow.cpp (LOOK-ASSIST-GREEN-ARTIFACT-FALLBACK-AT-LIFTED-EXPOSURE-1).
bool lookAssistColorCastShouldFailClosed( const QString &warning,
                                          double greenArtifactRatio,
                                          double greenArtifactMeanAxis,
                                          double visibleGreenAxis,
                                          bool postAppliedStats )
{
    if( warning == QStringLiteral("rejected-unstable-floor-lifted") )
    {
        return true;
    }
    if( warning == QStringLiteral("processed-floor-lifted-awb-risk") )
    {
        return true;
    }
    if( warning == QStringLiteral("processed-floor-lifted-post-invalid")
     || warning == QStringLiteral("unverified-wb-shift-post-invalid") )
    {
        return true;
    }
    if( warning == QStringLiteral("global-green-cast")
     || warning == QStringLiteral("global-magenta-cast")
     || warning == QStringLiteral("global-blue-cast") )
    {
        return postAppliedStats;
    }
    if( warning == QStringLiteral("localized-green-artifact") )
    {
        if( !postAppliedStats )
        {
            return false;
        }
        return visibleGreenAxis >= 14.0
            || ( greenArtifactRatio >= 0.28 && greenArtifactMeanAxis >= 42.0 );
    }
    return false;
}

bool lookAssistPostAppliedBalanceIsVerifiedNeutral( bool postStatsValid,
                                                    const LookAssistStats &postStats,
                                                    double postVisibleGreenAxis )
{
    if( !postStatsValid || !lookAssistHasNeutralBalanceSamples( postStats ) )
        return false;
    if( postStats.median < 32.0 )
        return false;
    if( postStats.aboveVideoWhite > 0.08 )
        return false;
    const double neutralGreenAxis =
        postStats.balanceG - ( ( postStats.balanceR + postStats.balanceB ) * 0.5 );
    const double neutralBlueAmberAxis = postStats.balanceB - postStats.balanceR;
    return fabs( neutralGreenAxis ) <= 6.0
        && fabs( neutralBlueAmberAxis ) <= 8.0
        && fabs( postVisibleGreenAxis ) < 6.0
        && postStats.greenArtifactRatio < 0.04
        && postStats.magentaArtifactRatio < 0.02;
}

bool lookAssistProcessedFloorLiftedAwbRisk( bool floorLiftedNight,
                                            bool useProcessedColorStats,
                                            bool autoWhiteBalanceValid,
                                            int baseTemperature,
                                            int baseTint,
                                            int finalTemperature,
                                            int finalTint,
                                            bool postStatsValid,
                                            const LookAssistStats &postStats,
                                            double postVisibleGreenAxis,
                                            const QString &autoWhiteBalanceSource )
{
    if( !floorLiftedNight || !useProcessedColorStats || !autoWhiteBalanceValid )
        return false;
    const int temperatureDelta = finalTemperature - baseTemperature;
    const int tintDelta = finalTint - baseTint;
    const bool riskySwing =
        temperatureDelta <= -900
        || tintDelta <= -24
        || finalTint <= -24;
    if( !riskySwing )
        return false;
    if( lookAssistPostAppliedBalanceIsVerifiedNeutral( postStatsValid, postStats, postVisibleGreenAxis ) )
        return false;
    if( postStatsValid
     && lookAssistHasNeutralBalanceSamples( postStats )
     && postStats.median >= 32.0
     && postStats.aboveVideoWhite <= 0.08 )
    {
        const double neutralGreenAxis =
            postStats.balanceG - ( ( postStats.balanceR + postStats.balanceB ) * 0.5 );
        const double neutralBlueAmberAxis = postStats.balanceB - postStats.balanceR;
        const double visBA = postStats.visibleMeanB - postStats.visibleMeanR;
        // Verified rendered-tungsten-patch solve with dead-neutral room balance and near-zero artifacts
        // (< 1% green and < 1% magenta) should not be discarded even when warm surfaces keep visBA in -10..-14.
        if( autoWhiteBalanceSource == QStringLiteral("rendered-tungsten-patch")
         && fabs( neutralGreenAxis ) <= 4.0
         && fabs( neutralBlueAmberAxis ) <= 6.0
         && postVisibleGreenAxis > -10.0 && postVisibleGreenAxis < 6.0
         && postStats.greenArtifactRatio < 0.01
         && postStats.magentaArtifactRatio < 0.01 )
        {
            return false;
        }
        // Warm wooden furniture / skin-tone backgrounds (visBA <= -15) can pull frame-mean visibleGreenAxis
        // into (-10, 0] even when neutral surfaces are dead-neutral and green/magenta artifacts stay near zero
        // (matching lookAssistColorCastWarning's warm-wood exception). Keep rejecting whenever green artifacts
        // are elevated (e.g. greenArtifactRatio >= 0.02).
        if( std::isfinite( visBA )
         && visBA <= -15.0
         && fabs( neutralGreenAxis ) <= 4.0
         && fabs( neutralBlueAmberAxis ) <= 6.0
         && postVisibleGreenAxis > -10.0 && postVisibleGreenAxis < 6.0
         && postStats.greenArtifactRatio < 0.02
         && postStats.magentaArtifactRatio < 0.01 )
        {
            return false;
        }
    }
    return true;
}

bool lookAssistRetreatMeasurementHasVisibleCoverage( bool rendered,
                                                     const LookAssistStats &stats,
                                                     int minVisibleSamples )
{
    return rendered
        && stats.median > 0.0
        && stats.visibleSamples >= qMax( 32, minVisibleSamples );
}

static bool floorProbeSafe( const LookAssistStats &shown, int minSamples, int temperature )
{
    if( !lookAssistRetreatMeasurementHasVisibleCoverage( true, shown, minSamples )
     || !( shown.median >= 8.0 && shown.p95 >= 40.0 && shown.p95 - shown.p05 >= 20.0
           && shown.p99 <= 230.0 && shown.aboveVideoWhite <= 0.002 && shown.channelClipHigh <= 0.002 ) )
        return false;
    const double green = shown.visibleMeanG - ( shown.visibleMeanR + shown.visibleMeanB ) * 0.5;
    return std::isfinite( green ) && lookAssistColorCastWarning(
        true, shown, green, temperature, shown.balanceB - shown.balanceR ) == QStringLiteral("none");
}

bool lookAssistFloorBalanceImproves( const LookAssistStats &before, const LookAssistStats &after,
                                     int minSamples, int temperature )
{
    if( !( before.visibleMeanB > 0 && after.visibleMeanB > 0
        && after.visibleMeanR >= after.visibleMeanB
        && after.visibleMeanR * before.visibleMeanB < 0.9 * before.visibleMeanR * after.visibleMeanB
        && after.median >= 0.75 * before.median && after.median <= 1.25 * before.median
        && after.p95 >= 0.75 * before.p95 && after.greenArtifactRatio < 0.04
        && after.magentaArtifactRatio < 0.03 ) ) return false;
    return floorProbeSafe( after, minSamples, temperature );
}

bool lookAssistFloorToneImproves( const LookAssistStats &before, const LookAssistStats &after,
                                   int minSamples, int temperature )
{
    // Open blocked shadows only if another measured render moves them toward
    // the midtone band without washing out blacks or discarding bright detail.
    return before.median < 40.0 && after.median > before.median && after.median <= 64.0
        && after.p05 <= before.p05 + 12.0 && after.p95 >= before.p95
        && floorProbeSafe( after, minSamples, temperature );
}

int lookAssistRecoverFloorExposure( const LookAssistStats &raw, const LookAssistStats &meter,
                                    const LookAssistPostSafetyInput &input, const QString &warning,
                                    int baseline, int minSamples,
                                    const std::function<bool( int, LookAssistStats * )> &render )
{
    if( warning != QStringLiteral("processed-floor-lifted-post-invalid")
     || baseline != 0 || !input.floorLiftedNight || !input.chromaSmoothAutoApplied
     || input.autoWhiteBalanceValid || input.autoWhiteBalanceDecision != QStringLiteral("none")
     || input.rawWhite <= 0 || input.rawWhite > input.originalRawWhite
     || input.postBalanceVerificationRequired || !hasRecoverableFloorSignal( raw, meter ) || !render )
        return baseline;

    // A zero median cannot drive the usual logarithmic exposure estimate. Verify
    // actual display pixels at the restored white level, including individual
    // channels. Step down if a highlight or colour warning vetoes the top rung.
    for( int exposure : { 400, 350, 300, 250, 200 } )
    {
        LookAssistStats shown;
        if( !render( exposure, &shown ) ) return baseline;
        if( floorProbeSafe( shown, minSamples, input.baseTemperature ) ) return exposure;
        if( shown.median < 8.0 || shown.p95 < 40.0 ) break;
    }
    return baseline;
}

LookAssistPostSafetyDecision evaluateLookAssistPostSafety( const LookAssistPostSafetyInput &input,
                                                           int appliedExposure,
                                                           int baselineExposure )
{
    LookAssistPostSafetyDecision decision;
    const double shownBlueAmberAxis = input.postStatsValid
                                    ? input.postStats.balanceB - input.postStats.balanceR
                                    : 0.0;
    decision.visibleGreenAxis = input.postStatsValid
                              ? input.postStats.visibleMeanG
                                - ( ( input.postStats.visibleMeanR + input.postStats.visibleMeanB ) * 0.5 )
                              : 0.0;
    decision.neutralGreenAxis = input.postStatsValid
                              ? input.postStats.balanceG
                                - ( ( input.postStats.balanceR + input.postStats.balanceB ) * 0.5 )
                              : 0.0;
    if( input.floorLiftedNight
     && !input.autoWhiteBalanceValid
     && input.autoWhiteBalanceDecision == QStringLiteral("rejected-unstable") )
    {
        decision.warning = QStringLiteral("rejected-unstable-floor-lifted");
    }
    else
    {
        const int temperatureDelta = input.finalTemperature - input.baseTemperature;
        decision.warning = lookAssistColorCastWarning( input.postStatsValid,
                                                       input.postStats,
                                                       decision.visibleGreenAxis,
                                                       input.finalTemperature,
                                                       shownBlueAmberAxis,
                                                       input.allowGreenCastEscalation,
                                                       input.flavor,
                                                       temperatureDelta );
        if( !input.postStatsValid && input.postStatsRendered )
        {
            decision.warning = lookAssistPromoteGlobalBlueCastWarning(
                decision.warning, true, input.postStats, decision.visibleGreenAxis,
                temperatureDelta, input.finalTemperature, false );
        }
        const bool postMeasuredForCast =
            input.postStatsValid
            || ( input.postStatsRendered && decision.warning == QStringLiteral("global-blue-cast") );
        const bool warningFailsClosed = lookAssistColorCastShouldFailClosed(
            decision.warning,
            input.postStatsValid ? input.postStats.greenArtifactRatio : 0.0,
            input.postStatsValid ? input.postStats.greenArtifactMeanAxis : 0.0,
            decision.visibleGreenAxis,
            postMeasuredForCast );
        if( !warningFailsClosed
         && lookAssistProcessedFloorLiftedAwbRisk( input.floorLiftedNight,
                                                   input.useProcessedColorStats,
                                                   input.autoWhiteBalanceValid,
                                                   input.baseTemperature,
                                                   input.baseTint,
                                                   input.finalTemperature,
                                                   input.finalTint,
                                                   input.postStatsValid,
                                                   input.postStats,
                                                   decision.visibleGreenAxis,
                                                   input.autoWhiteBalanceSource ) )
        {
            decision.warning = QStringLiteral("processed-floor-lifted-awb-risk");
        }
        else if( decision.warning == QStringLiteral("none")
              && input.floorLiftedNight
              && input.canAnalyzeProcessedColor
              && !input.postStatsValid
              && input.chromaSmoothAutoApplied
              && input.originalRawWhite > 0
              && input.rawWhite > 0
              && input.rawWhite <= input.originalRawWhite )
        {
            decision.warning = QStringLiteral("processed-floor-lifted-post-invalid");
        }
        else if( decision.warning == QStringLiteral("none")
              && input.postBalanceVerificationRequired
              && ( !input.postStatsRendered || input.postStats.visibleSamples < 32 ) )
        {
            decision.warning = QStringLiteral("unverified-wb-shift-post-invalid");
        }
    }
    const bool postAppliedForSafety =
        input.postStatsValid
        || ( input.postStatsRendered && decision.warning == QStringLiteral("global-blue-cast") );
    decision.action = lookAssistSafetyAction( decision.warning,
                                              input.postStatsValid ? input.postStats.greenArtifactRatio : 0.0,
                                              input.postStatsValid ? input.postStats.greenArtifactMeanAxis : 0.0,
                                              decision.visibleGreenAxis,
                                              postAppliedForSafety,
                                              appliedExposure,
                                              baselineExposure,
                                              decision.neutralGreenAxis );
    if( decision.action == LookAssistSafetyAction::RetreatExposure
     && !input.canAnalyzeProcessedColor
     && !( input.postBalanceVerificationRequired && input.postStatsRendered ) )
        decision.action = LookAssistSafetyAction::RevertBaseline;
    return decision;
}

bool lookAssistTryBaselineWhiteBalance(
    LookAssistPreset &preset, LookAssistPostSafetyInput &input, int appliedExposure, int baselineExposure, int minSamples,
    const std::function<bool( int temperature, int tint, LookAssistStats *stats )> &render )
{
    if( !render || !input.canAnalyzeProcessedColor || !input.postStatsRendered
     || !input.autoWhiteBalanceValid || input.baseTemperature <= 0
     || ( input.finalTemperature == input.baseTemperature && input.finalTint == input.baseTint ) )
        return false;

    const auto first = evaluateLookAssistPostSafety( input, appliedExposure, baselineExposure );
    if( first.action == LookAssistSafetyAction::Keep
     || ( first.warning != QStringLiteral("processed-floor-lifted-awb-risk")
       && first.warning != QStringLiteral("global-green-cast")
       && first.warning != QStringLiteral("localized-green-artifact") ) )
        return false;
    if( !preset.dynamicStep() ) return false;   // before the render: without Dynamic there is none

    // Try a 60%-damped WB candidate toward baseline before falling all the way back to baseline WB.
    {
        const int dampedTemp = input.baseTemperature
            + qRound( 0.6 * ( input.finalTemperature - input.baseTemperature ) );
        const int dampedTint = input.baseTint
            + qRound( 0.6 * ( input.finalTint - input.baseTint ) );
        if( ( dampedTemp != input.finalTemperature || dampedTint != input.finalTint )
         && ( dampedTemp != input.baseTemperature || dampedTint != input.baseTint ) )
        {
            LookAssistPostSafetyInput damped = input;
            damped.finalTemperature = dampedTemp;
            damped.finalTint = dampedTint;
            damped.postStats = LookAssistStats();
            if( render( damped.finalTemperature, damped.finalTint, &damped.postStats )
             && lookAssistRetreatMeasurementHasVisibleCoverage( true, damped.postStats, minSamples )
             && damped.postStats.balanceSamples >= qMax( 32, minSamples )
             && lookAssistHasNeutralBalanceSamples( damped.postStats ) )
            {
                damped.postStatsValid = true;
                damped.allowGreenCastEscalation = true;
                damped.autoWhiteBalanceDecision = QStringLiteral("accepted-damped-wb");
                const auto checkedDamped = evaluateLookAssistPostSafety( damped, appliedExposure, baselineExposure );
                if( checkedDamped.action == LookAssistSafetyAction::Keep
                 && checkedDamped.warning == QStringLiteral("none")
                 && lookAssistPostAppliedBalanceIsVerifiedNeutral( true, damped.postStats, checkedDamped.visibleGreenAxis ) )
                {
                    input = damped;
                    return true;
                }
            }
        }
    }

    LookAssistPostSafetyInput retry = input;
    retry.finalTemperature = input.baseTemperature;
    retry.finalTint = input.baseTint;
    retry.postStats = LookAssistStats();
    if( !render( retry.finalTemperature, retry.finalTint, &retry.postStats )
     || !lookAssistRetreatMeasurementHasVisibleCoverage( true, retry.postStats, minSamples )
     || retry.postStats.balanceSamples < qMax( 32, minSamples )
     || !lookAssistHasNeutralBalanceSamples( retry.postStats ) )
        return false;

    retry.postStatsValid = true;
    retry.allowGreenCastEscalation = true;
    retry.autoWhiteBalanceValid = false;
    retry.autoWhiteBalanceDecision = QStringLiteral("retreated-to-baseline-wb");
    const auto checked = evaluateLookAssistPostSafety( retry, appliedExposure, baselineExposure );
    if( checked.action != LookAssistSafetyAction::Keep || checked.warning != QStringLiteral("none")
     || !lookAssistPostAppliedBalanceIsVerifiedNeutral( true, retry.postStats, checked.visibleGreenAxis ) )
        return false;

    input = retry;
    return true;
}

LookAssistPostSafetyOutcome lookAssistResolvePostSafety(
    const LookAssistPostSafetyInput &input,
    int appliedExposure,
    int baselineExposure,
    const std::function<int( int exposure )> &applyExposure,
    const std::function<LookAssistRetreatMeasurement()> &measure )
{
    LookAssistPostSafetyOutcome outcome;
    outcome.initial = evaluateLookAssistPostSafety( input, appliedExposure, baselineExposure );
    outcome.finalAction = outcome.initial.action;
    outcome.finalExposure = appliedExposure;
    outcome.finalWarning = outcome.initial.warning;
    if( outcome.initial.action == LookAssistSafetyAction::RetreatExposure )
    {
        if( !applyExposure || !measure )
        {
            outcome.finalAction = LookAssistSafetyAction::RevertBaseline;
            return outcome;
        }
        const int minKeptExposure = ( input.scene == LookAssistScene::Night ) ? 0 : INT_MIN;
        outcome.retreat = lookAssistRunSafetyRetreat( appliedExposure, baselineExposure, applyExposure, measure, minKeptExposure );
        outcome.finalAction = outcome.retreat.action;
        if( outcome.retreat.action == LookAssistSafetyAction::Keep )
        {
            outcome.retreated = true;
            outcome.finalExposure = outcome.retreat.shownExposure;
            outcome.finalWarning = outcome.retreat.shown.warning;
        }
    }
    return outcome;
}

bool lookAssistShouldScanRepresentativeFrame( const LookAssistStats &currentStats )
{
    return lookAssistIsFlatFloorRawThumbnail( currentStats )
        || currentStats.median < 18.0
        || currentStats.p95 < 24.0;
}

int lookAssistSelectRepresentativeFrame( int currentFrame,
                                         const LookAssistStats &currentStats,
                                         const QVector<LookAssistFrameCandidate> &candidates )
{
    if( !lookAssistShouldScanRepresentativeFrame( currentStats ) )
    {
        return currentFrame;
    }
    auto brightnessScore = []( double median, double p95, double dynamicRange, bool flatFloor ) -> double
    {
        // Flat-floor Dual-ISO thumbnails sit around median=32 with tiny dynamicRange (<=24);
        // rank real tonal signal (dynamicRange + p95) above a flat floor.
        return ( flatFloor ? 0.0 : median ) + 0.45 * p95 + 1.25 * dynamicRange;
    };
    QVector<LookAssistFrameCandidate> eligible;
    eligible.reserve( candidates.size() );
    for( const LookAssistFrameCandidate &c : candidates )
    {
        if( c.frame < 0 ) continue;
        // Exclude flat-floor Dual-ISO dark frames, linear dark frames, and blown-out frames.
        if( c.flatFloor ) continue;
        if( c.median < 18.0 || c.p95 < 24.0 ) continue;
        if( c.clipHigh > 0.08 || c.p95 > 235.0 ) continue;
        eligible.append( c );
    }
    if( eligible.isEmpty() )
    {
        // All candidates were either flat-floor or dim: pick the non-blown-out frame with the
        // strongest real tonal detail / brightness above the current frame. When the opening frame is
        // already a Dual-ISO flat-floor thumbnail (not a pitch-black linear fade-in), require a
        // meaningful highlight / dynamic-range gain (+12 score) so 1-code-value sensor jitter across
        // uniformly lit indoor clips (e.g. M15-2314 median 34 -> 35) keeps frame 0 stable.
        const bool currentFlatFloor = lookAssistIsFlatFloorRawThumbnail( currentStats );
        const double minScoreMargin = ( currentFlatFloor && currentStats.median >= 18.0 && currentStats.p95 >= 24.0 )
                                    ? 12.0
                                    : 2.0;
        int bestFrame = currentFrame;
        double bestScore = brightnessScore( currentStats.median,
                                            currentStats.p95,
                                            currentStats.dynamicRange,
                                            currentFlatFloor );
        for( const LookAssistFrameCandidate &c : candidates )
        {
            if( c.frame < 0 ) continue;
            if( c.clipHigh > 0.08 || c.p95 > 235.0 ) continue;
            const double score = brightnessScore( c.median, c.p95, c.dynamicRange, c.flatFloor );
            if( score > bestScore + minScoreMargin )
            {
                bestScore = score;
                bestFrame = c.frame;
            }
        }
        return bestFrame;
    }
    std::sort( eligible.begin(), eligible.end(),
               [&]( const LookAssistFrameCandidate &a, const LookAssistFrameCandidate &b )
               {
                   const double sa = brightnessScore( a.median, a.p95, a.dynamicRange, false );
                   const double sb = brightnessScore( b.median, b.p95, b.dynamicRange, false );
                   if( sa != sb ) return sa < sb;
                   return a.frame < b.frame;
               } );
    // Choose an upper-median representative frame (~60th percentile) of eligible lit sections
    // so we avoid both dark fade-ins and brief bright specular spikes.
    const int pickIndex = qBound( 0, ( eligible.size() * 3 ) / 5, eligible.size() - 1 );
    return eligible[pickIndex].frame;
}

QVector<int> lookAssistRankFallbackRetryFrames( int failedFrame,
                                                const QVector<LookAssistProcessedFrameCandidate> &candidates,
                                                int maxResults )
{
    QVector<int> result;
    if( maxResults <= 0 || candidates.isEmpty() ) return result;

    struct ScoredCandidate
    {
        int frame = -1;
        bool clean = false;
        double score = -1e9;
    };
    QVector<ScoredCandidate> pool;
    pool.reserve( candidates.size() );
    int minFrame = INT_MAX;
    int maxFrame = 0;

    for( const LookAssistProcessedFrameCandidate &c : candidates )
    {
        if( c.frame < 0 || c.frame == failedFrame ) continue;
        if( c.clipHigh > 0.08 || c.p95 > 240.0 ) continue;
        if( c.p95 < 4.0 ) continue;
        minFrame = qMin( minFrame, c.frame );
        maxFrame = qMax( maxFrame, c.frame );
        const double totalArtifacts = c.greenArtifactRatio + c.magentaArtifactRatio;
        const bool clean = c.greenArtifactRatio < 0.035
                        && c.magentaArtifactRatio < 0.035
                        && totalArtifacts < 0.045;
        const double artifactPenalty = 900.0 * totalArtifacts;
        const double score = c.median + 0.55 * c.p95 - artifactPenalty;
        pool.append( { c.frame, clean, score } );
    }
    if( pool.isEmpty() ) return result;

    std::sort( pool.begin(), pool.end(),
               []( const ScoredCandidate &a, const ScoredCandidate &b )
               {
                   if( a.clean != b.clean ) return a.clean > b.clean;
                   if( a.score != b.score ) return a.score > b.score;
                   return a.frame < b.frame;
               } );

    const int span = qMax( 0, maxFrame - minFrame );
    const int minSpacing = qMax( 1, span / 15 );
    for( const ScoredCandidate &sc : pool )
    {
        bool tooClose = false;
        for( int chosen : result )
        {
            if( qAbs( sc.frame - chosen ) < minSpacing )
            {
                tooClose = true;
                break;
            }
        }
        if( !tooClose )
        {
            result.append( sc.frame );
            if( result.size() >= maxResults ) break;
        }
    }
    if( result.size() < maxResults )
    {
        for( const ScoredCandidate &sc : pool )
        {
            if( !result.contains( sc.frame ) )
            {
                result.append( sc.frame );
                if( result.size() >= maxResults ) break;
            }
        }
    }
    return result;
}

int lookAssistSelectFallbackRetryFrame( int failedFrame,
                                        const QVector<LookAssistProcessedFrameCandidate> &candidates )
{
    const QVector<int> ranked = lookAssistRankFallbackRetryFrames( failedFrame, candidates, 1 );
    return ranked.isEmpty() ? -1 : ranked.first();
}

LookAssistSafetyAction lookAssistSafetyAction( const QString &warning,
                                               double greenArtifactRatio,
                                               double greenArtifactMeanAxis,
                                               double visibleGreenAxis,
                                               bool postAppliedStats,
                                               int appliedExposure,
                                               int baselineExposure,
                                               double postNeutralGreenAxis )
{
    if( !lookAssistColorCastShouldFailClosed( warning, greenArtifactRatio, greenArtifactMeanAxis,
                                              visibleGreenAxis, postAppliedStats ) )
    {
        return LookAssistSafetyAction::Keep;
    }
    // Every green threshold is an absolute code-value distance, so an exposure the analysis raised can carry green
    // CONTENT (foliage) over them while the neutral samples stay neutral (M16-1456: +3.8 stops, neutral green axis
    // 5.0, visible green axis 5.6 -> 15.9). Only then is the exposure retreated rather than the whole look: a green
    // warning, post-applied stats, a raised exposure and a neutral that does not itself lean green. A magenta,
    // floor-lifted or unstable warning, or a green neutral (a real cast, or dual-ISO green corruption), reverts as before.
    const bool greenWarning = warning == QStringLiteral("localized-green-artifact")
                           || warning == QStringLiteral("global-green-cast");
    if( greenWarning
     && postAppliedStats
     && appliedExposure > baselineExposure
     && postNeutralGreenAxis <= 8.0 )
    {
        return LookAssistSafetyAction::RetreatExposure;
    }
    return LookAssistSafetyAction::RevertBaseline;
}

QVector<int> lookAssistSafetyRetreatRungs( int appliedExposure, int baselineExposure )
{
    QVector<int> rungs;
    if( appliedExposure <= baselineExposure ) return rungs;
    const qint64 excess = static_cast<qint64>( appliedExposure ) - baselineExposure;   // no int overflow
    const int candidates[] = { static_cast<int>( baselineExposure + excess / 2 ),
                               static_cast<int>( baselineExposure + excess / 4 ) };
    for( const int rung : candidates )
    {
        if( rung == appliedExposure || rung == baselineExposure || rungs.contains( rung ) ) continue;
        rungs.append( rung );
    }
    return rungs;
}

LookAssistRetreatOutcome lookAssistRunSafetyRetreat( int appliedExposure,
                                                     int baselineExposure,
                                                     const std::function<int( int exposure )> &applyExposure,
                                                     const std::function<LookAssistRetreatMeasurement()> &measure,
                                                     int minKeptExposure )
{
    LookAssistRetreatOutcome out;
    // P1-4: a kept Look Assist retreat must preserve scene invariants (e.g. Night >= 0); when even the
    // invariant floor cannot hold cleanly, return RevertBaseline so the caller restores the user's baseline.
    const bool floorRaised = ( minKeptExposure > baselineExposure && appliedExposure >= minKeptExposure );
    const int retreatFloor = floorRaised ? minKeptExposure : baselineExposure;
    if( floorRaised && appliedExposure <= retreatFloor )
    {
        out.action = LookAssistSafetyAction::RevertBaseline;
        return out;
    }
    out.shownExposure = applyExposure( retreatFloor );
    out.bottom = measure();
    ++out.measurements;
    out.shown = out.bottom;
    if( !out.bottom.valid || out.bottom.warning != QStringLiteral("none") || out.shownExposure < minKeptExposure )
    {
        out.action = LookAssistSafetyAction::RevertBaseline;
        return out;
    }
    for( const int rung : lookAssistSafetyRetreatRungs( appliedExposure, retreatFloor ) )
    {
        out.shownExposure = applyExposure( rung );
        const LookAssistRetreatMeasurement m = measure();
        ++out.measurements;
        out.triedRungs.append( QStringLiteral("%1:%2:%3")
                                   .arg( out.shownExposure )
                                   .arg( m.visibleGreenAxis, 0, 'f', 3 )
                                   .arg( m.valid ? m.stats.greenArtifactRatio : 0.0, 0, 'f', 6 ) );
        if( m.valid
         && out.shownExposure >= minKeptExposure
         && !lookAssistColorCastShouldFailClosed( m.warning,
                                                  m.stats.greenArtifactRatio,
                                                  m.stats.greenArtifactMeanAxis,
                                                  m.visibleGreenAxis,
                                                  true ) )
        {
            out.rungKept = true;
            out.shown = m;
            break;
        }
    }
    if( !out.rungKept )
    {
        // No rung passed: the retreat floor exposure is shown, described by its own (identical-settings) measurement.
        out.shownExposure = applyExposure( retreatFloor );   // the same (deterministic) exposure the bottom measured
        out.shown = out.bottom;
    }
    out.action = LookAssistSafetyAction::Keep;
    return out;
}

QString lookAssistSafetyRetreatLogFields( const QString &firstWarning,
                                          int appliedExposure,
                                          int baselineExposure,
                                          const LookAssistRetreatOutcome &outcome,
                                          int frame )
{
    const bool kept = outcome.action == LookAssistSafetyAction::Keep;
    return QStringLiteral("first_warning=%1 applied_exposure=%2 baseline_exposure=%3 bottom_warning=%4 bottom_visible_green_axis=%5 bottom_green_ratio=%6 kept_exposure=%7 rungs_tried=%8 rungs=%9 kept_warning=%10 frame=%11")
        .arg( firstWarning )
        .arg( appliedExposure )
        .arg( baselineExposure )
        .arg( outcome.bottom.warning )
        .arg( outcome.bottom.visibleGreenAxis, 0, 'f', 3 )
        .arg( outcome.bottom.valid ? outcome.bottom.stats.greenArtifactRatio : 0.0, 0, 'f', 6 )
        .arg( kept ? QString::number( outcome.shownExposure ) : QStringLiteral("none") )
        .arg( outcome.triedRungs.size() )
        .arg( outcome.triedRungs.isEmpty() ? QStringLiteral("none") : outcome.triedRungs.join( QLatin1Char(',') ) )
        .arg( kept ? outcome.shown.warning : QStringLiteral("reverted") )
        .arg( frame );
}

QString lookAssistPictureDumpFileName( bool finalLook, int frame )
{
    return ( finalLook ? QStringLiteral("look-assist-final-frame%1.png")
                       : QStringLiteral("look-assist-pre-safety-frame%1.png") ).arg( frame );
}

QString lookAssistPictureDumpFields( int frame,
                                     int preSafetyExposure,
                                     const QString &preSafetySha256,
                                     int finalExposure,
                                     const QString &finalSha256,
                                     const QString &safety )
{
    const bool preWritten = !preSafetySha256.isEmpty();
    const bool finalWritten = !finalSha256.isEmpty();
    return QStringLiteral("pre_safety=%1 pre_safety_sha256=%2 pre_safety_exposure=%3 final=%4 final_sha256=%5 final_exposure=%6 safety=%7 frame=%8")
        .arg( preWritten ? lookAssistPictureDumpFileName( false, frame ) : QStringLiteral("none") )
        .arg( preWritten ? preSafetySha256 : QStringLiteral("none") )
        .arg( preSafetyExposure )
        .arg( finalWritten ? lookAssistPictureDumpFileName( true, frame ) : QStringLiteral("none") )
        .arg( finalWritten ? finalSha256 : QStringLiteral("none") )
        .arg( finalExposure )
        .arg( safety )
        .arg( frame );
}

bool lookAssistPictureDumpStateLabelValid( const QString &label )
{
    if( label.isEmpty() || label.size() > 64 ) return false;
    for( const QChar c : label )
    {
        const ushort u = c.unicode();
        const bool ok = ( u >= 'A' && u <= 'Z' ) || ( u >= 'a' && u <= 'z' ) || ( u >= '0' && u <= '9' )
                     || u == '_' || u == '-';
        if( !ok ) return false;
    }
    return true;
}

namespace
{

double kelvinToMired( double kelvin )
{
    const double clampedK = qBound( static_cast<double>( kLookAssistTemperatureMin ),
                                    kelvin,
                                    static_cast<double>( kLookAssistTemperatureMax ) );
    return 1000000.0 / clampedK;
}

int miredToQuantizedKelvin( double mired )
{
    const double minMired = 1000000.0 / static_cast<double>( kLookAssistTemperatureMax );
    const double maxMired = 1000000.0 / static_cast<double>( kLookAssistTemperatureMin );
    const double clampedM = qBound( minMired, mired, maxMired );
    const double kelvin = 1000000.0 / clampedM;
    const int quantized = static_cast<int>( std::llround( kelvin / 10.0 ) * 10 );
    return qBound( kLookAssistTemperatureMin, quantized, kLookAssistTemperatureMax );
}

double medianOf3( double a, double b, double c )
{
    if( a > b ) std::swap( a, b );
    if( b > c ) std::swap( b, c );
    if( a > b ) std::swap( a, b );
    return b;
}

double evalFritschCarlson( const std::vector<double> &xs,
                           const std::vector<double> &ys,
                           size_t seg,
                           double x )
{
    const size_t n = xs.size();
    if( n == 0 ) return 0.0;
    if( n == 1 ) return ys[0];
    if( seg >= n - 1 ) return ys[n - 1];

    const size_t segCount = n - 1;
    std::vector<double> h( segCount, 1.0 );
    std::vector<double> d( segCount, 0.0 );
    for( size_t k = 0; k < segCount; ++k )
    {
        h[k] = xs[k + 1] - xs[k];
        if( h[k] <= 0.0 ) h[k] = 1.0;
        d[k] = ( ys[k + 1] - ys[k] ) / h[k];
    }

    std::vector<double> m( n, 0.0 );
    m[0] = d[0];
    m[n - 1] = d[segCount - 1];
    for( size_t k = 1; k + 1 < n; ++k )
    {
        if( d[k - 1] * d[k] <= 0.0 )
        {
            m[k] = 0.0;
        }
        else
        {
            const double w1 = 2.0 * h[k] + h[k - 1];
            const double w2 = h[k] + 2.0 * h[k - 1];
            m[k] = ( w1 + w2 ) / ( w1 / d[k - 1] + w2 / d[k] );
        }
    }

    // Fritsch-Carlson monotonicity circle condition: alpha^2 + beta^2 <= 9
    for( size_t k = 0; k < segCount; ++k )
    {
        if( std::fabs( d[k] ) < 1e-12 )
        {
            m[k] = 0.0;
            m[k + 1] = 0.0;
        }
        else
        {
            const double alpha = m[k] / d[k];
            const double beta = m[k + 1] / d[k];
            const double normSq = alpha * alpha + beta * beta;
            if( normSq > 9.0 )
            {
                const double tau = 3.0 / std::sqrt( normSq );
                m[k] = tau * alpha * d[k];
                m[k + 1] = tau * beta * d[k];
            }
        }
    }

    const double hi = h[seg];
    const double t = qBound( 0.0, ( x - xs[seg] ) / hi, 1.0 );
    const double t2 = t * t;
    const double t3 = t2 * t;
    const double h00 = 2.0 * t3 - 3.0 * t2 + 1.0;
    const double h10 = t3 - 2.0 * t2 + t;
    const double h01 = -2.0 * t3 + 3.0 * t2;
    const double h11 = t3 - t2;
    return h00 * ys[seg] + h10 * hi * m[seg] + h01 * ys[seg + 1] + h11 * hi * m[seg + 1];
}

LookAssistKeyframe clampAndQuantizeKeyframe( const LookAssistKeyframe &kf,
                                             const LookAssistWhiteBalanceBounds *wbBounds = nullptr )
{
    LookAssistKeyframe out;
    out.frameIndex = qMax( 0, kf.frameIndex );
    out.exposure = qBound( kLookAssistExposureMin, kf.exposure, kLookAssistExposureMax );
    int temp = qBound( kLookAssistTemperatureMin,
                       static_cast<int>( std::llround( kf.temperature / 10.0 ) * 10 ),
                       kLookAssistTemperatureMax );
    int tint = qBound( kLookAssistTintMin, kf.tint, kLookAssistTintMax );
    if( wbBounds )
    {
        lookAssistClampWhiteBalance( *wbBounds, &temp, &tint );
        temp = qBound( qMax( kLookAssistTemperatureMin, wbBounds->minTemperature ),
                       static_cast<int>( std::llround( temp / 10.0 ) * 10 ),
                       qMin( kLookAssistTemperatureMax, wbBounds->maxTemperature ) );
        tint = qBound( qMax( kLookAssistTintMin, wbBounds->minTint ),
                       tint,
                       qMin( kLookAssistTintMax, wbBounds->maxTint ) );
    }
    out.temperature = temp;
    out.tint = tint;
    return out;
}

} // namespace

LookAssistKeyframe LookAssistKeyframeCurve::evaluate( int frameIndex ) const
{
    LookAssistKeyframe result;
    result.frameIndex = frameIndex;
    if( keyframes.empty() )
    {
        return result;
    }
    if( keyframes.size() == 1 || frameIndex <= keyframes.front().frameIndex )
    {
        result = clampAndQuantizeKeyframe( keyframes.front() );
        result.frameIndex = frameIndex;
        return result;
    }
    if( frameIndex >= keyframes.back().frameIndex )
    {
        result = clampAndQuantizeKeyframe( keyframes.back() );
        result.frameIndex = frameIndex;
        return result;
    }

    auto upper = std::upper_bound(
        keyframes.begin(),
        keyframes.end(),
        frameIndex,
        []( int f, const LookAssistKeyframe &kf ) { return f < kf.frameIndex; } );
    size_t seg = ( upper == keyframes.begin() )
        ? 0
        : static_cast<size_t>( std::distance( keyframes.begin(), upper ) - 1 );
    if( seg + 1 >= keyframes.size() ) seg = keyframes.size() - 2;

    if( keyframes[seg].frameIndex == frameIndex )
    {
        result = clampAndQuantizeKeyframe( keyframes[seg] );
        result.frameIndex = frameIndex;
        return result;
    }

    const size_t n = keyframes.size();
    std::vector<double> xs( n );
    std::vector<double> exps( n );
    std::vector<double> mireds( n );
    std::vector<double> tints( n );
    for( size_t i = 0; i < n; ++i )
    {
        xs[i] = static_cast<double>( keyframes[i].frameIndex );
        exps[i] = static_cast<double>( qBound( kLookAssistExposureMin, keyframes[i].exposure, kLookAssistExposureMax ) );
        mireds[i] = kelvinToMired( static_cast<double>( keyframes[i].temperature ) );
        tints[i] = static_cast<double>( qBound( kLookAssistTintMin, keyframes[i].tint, kLookAssistTintMax ) );
    }

    const double x = static_cast<double>( frameIndex );
    const double expVal = evalFritschCarlson( xs, exps, seg, x );
    const double miredVal = evalFritschCarlson( xs, mireds, seg, x );
    const double tintVal = evalFritschCarlson( xs, tints, seg, x );

    result.frameIndex = frameIndex;
    result.exposure = qBound( kLookAssistExposureMin,
                              static_cast<int>( std::llround( expVal ) ),
                              kLookAssistExposureMax );
    result.temperature = miredToQuantizedKelvin( miredVal );
    result.tint = qBound( kLookAssistTintMin,
                          static_cast<int>( std::llround( tintVal ) ),
                          kLookAssistTintMax );
    return result;
}

void LookAssistKeyframeCurve::applyManualOffset( int dExp, int dTemp, int dTint )
{
    for( LookAssistKeyframe &kf : keyframes )
    {
        kf.exposure = qBound( kLookAssistExposureMin, kf.exposure + dExp, kLookAssistExposureMax );
        kf.temperature = qBound( kLookAssistTemperatureMin, kf.temperature + dTemp, kLookAssistTemperatureMax );
        kf.tint = qBound( kLookAssistTintMin, kf.tint + dTint, kLookAssistTintMax );
    }
}

QString LookAssistKeyframeCurve::serialize() const
{
    if( keyframes.empty() ) return QString();
    const size_t count = std::min( keyframes.size(), static_cast<size_t>( kLookAssistDynamicMaxSerializedKeyframes ) );
    QStringList parts;
    parts.reserve( static_cast<int>( count ) );
    for( size_t i = 0; i < count; ++i )
    {
        const LookAssistKeyframe &kf = keyframes[i];
        const int f = qMax( 0, kf.frameIndex );
        const int e = qBound( kLookAssistExposureMin, kf.exposure, kLookAssistExposureMax );
        const int t = qBound( kLookAssistTemperatureMin, kf.temperature, kLookAssistTemperatureMax );
        const int ti = qBound( kLookAssistTintMin, kf.tint, kLookAssistTintMax );
        parts.append( QStringLiteral("%1:%2:%3:%4").arg( f ).arg( e ).arg( t ).arg( ti ) );
    }
    return parts.join( QLatin1Char(';') );
}

bool LookAssistKeyframeCurve::parse( const QString &text, LookAssistKeyframeCurve *out )
{
    if( !out ) return false;
    out->keyframes.clear();

    const QString trimmed = text.trimmed();
    if( trimmed.isEmpty() ) return false;

    const QStringList entries = trimmed.split( QLatin1Char(';') );
    if( entries.isEmpty() || entries.size() > kLookAssistDynamicMaxSerializedKeyframes )
        return false;

    std::vector<LookAssistKeyframe> parsed;
    parsed.reserve( static_cast<size_t>( entries.size() ) );
    int lastFrame = -1;

    for( const QString &entry : entries )
    {
        if( entry.isEmpty() ) return false;
        const QStringList fields = entry.split( QLatin1Char(':') );
        if( fields.size() != 4 ) return false;

        bool okF = false, okE = false, okT = false, okTi = false;
        const int f = fields[0].toInt( &okF );
        const int e = fields[1].toInt( &okE );
        const int t = fields[2].toInt( &okT );
        const int ti = fields[3].toInt( &okTi );
        if( !okF || !okE || !okT || !okTi ) return false;

        // Reject whitespace padding or non-canonical tokens inside fields.
        if( fields[0] != QString::number( f )
         || fields[1] != QString::number( e )
         || fields[2] != QString::number( t )
         || fields[3] != QString::number( ti ) )
        {
            return false;
        }

        if( f < 0 || f <= lastFrame ) return false;
        if( e < kLookAssistExposureMin || e > kLookAssistExposureMax ) return false;
        if( t < kLookAssistTemperatureMin || t > kLookAssistTemperatureMax ) return false;
        if( ti < kLookAssistTintMin || ti > kLookAssistTintMax ) return false;

        LookAssistKeyframe kf;
        kf.frameIndex = f;
        kf.exposure = e;
        kf.temperature = t;
        kf.tint = ti;
        parsed.push_back( kf );
        lastFrame = f;
    }

    out->keyframes.swap( parsed );
    return !out->keyframes.empty();
}

std::vector<int> lookAssistDynamicSampleFrames(
    int cutIn0,
    int cutOut0,
    double fps,
    const LookAssistDynamicConfig &cfg )
{
    std::vector<int> frames;
    const int start = qMax( 0, cutIn0 );
    if( cutOut0 < start ) return frames;
    if( cutOut0 == start )
    {
        frames.push_back( start );
        return frames;
    }

    const double safeFps = ( std::isfinite( fps ) && fps > 0.0 ) ? fps : 24.0;
    const double intervalSec = ( std::isfinite( cfg.sampleIntervalSeconds ) && cfg.sampleIntervalSeconds > 0.05 )
                             ? cfg.sampleIntervalSeconds
                             : 1.25;
    const int maxCount = qBound( 2, cfg.maxKeyframes, kLookAssistDynamicMaxSerializedKeyframes );
    const int64_t span64 = static_cast<int64_t>( cutOut0 ) - static_cast<int64_t>( start );
    // A step longer than the clip needs just the endpoints. Bound the product
    // before rounding, including when two finite inputs overflow to infinity.
    const double spacing = safeFps * intervalSec;
    if( spacing >= static_cast<double>( span64 ) ) return { start, cutOut0 };
    const int64_t step64 = qMax<int64_t>( 1, std::llround( spacing ) );

    // Determine whether natural stepping stays within maxCount (including the cutOut0 endpoint).
    const int64_t naturalCount = ( span64 / step64 ) + 1 + ( ( span64 % step64 ) != 0 ? 1 : 0 );
    if( naturalCount <= static_cast<int64_t>( maxCount ) )
    {
        frames.reserve( static_cast<size_t>( naturalCount ) );
        for( int64_t f = static_cast<int64_t>( start ); f < static_cast<int64_t>( cutOut0 ); f += step64 )
        {
            frames.push_back( static_cast<int>( f ) );
        }
        if( frames.empty() || frames.back() != cutOut0 )
        {
            frames.push_back( cutOut0 );
        }
        return frames;
    }

    frames.reserve( static_cast<size_t>( maxCount ) );
    for( int i = 0; i < maxCount; ++i )
    {
        const double frac = static_cast<double>( i ) / static_cast<double>( maxCount - 1 );
        const int64_t offset64 = std::llround( frac * static_cast<double>( span64 ) );
        const int f = static_cast<int>( qBound<int64_t>(
            static_cast<int64_t>( start ),
            static_cast<int64_t>( start ) + offset64,
            static_cast<int64_t>( cutOut0 ) ) );
        if( frames.empty() || f > frames.back() )
        {
            frames.push_back( f );
        }
    }
    if( frames.back() != cutOut0 )
    {
        if( static_cast<int>( frames.size() ) >= maxCount )
            frames.back() = cutOut0;
        else
            frames.push_back( cutOut0 );
    }
    return frames;
}

LookAssistKeyframeCurve buildLookAssistKeyframeCurve(
    const std::vector<LookAssistDynamicSample> &rawSamples,
    const LookAssistKeyframe &anchorKeyframe,
    const LookAssistWhiteBalanceBounds &wbBounds,
    const LookAssistDynamicConfig &cfg )
{
    LookAssistKeyframeCurve curve;
    const LookAssistKeyframe clampedAnchor = clampAndQuantizeKeyframe( anchorKeyframe, &wbBounds );

    std::vector<LookAssistDynamicSample> validSamples;
    validSamples.reserve( rawSamples.size() );
    for( const LookAssistDynamicSample &s : rawSamples )
    {
        if( s.valid && s.frameIndex >= 0 )
            validSamples.push_back( s );
    }
    if( validSamples.empty() )
    {
        curve.keyframes.push_back( clampedAnchor );
        return curve;
    }

    // 1. Sort & deduplicate by frameIndex (stable: first sample wins per frame).
    std::stable_sort( validSamples.begin(), validSamples.end(),
                      []( const LookAssistDynamicSample &a, const LookAssistDynamicSample &b ) {
                          return a.frameIndex < b.frameIndex;
                      } );
    std::vector<LookAssistDynamicSample> dedup;
    dedup.reserve( validSamples.size() );
    for( const LookAssistDynamicSample &s : validSamples )
    {
        if( dedup.empty() || s.frameIndex > dedup.back().frameIndex )
            dedup.push_back( s );
    }

    if( dedup.size() <= 1 )
    {
        curve.keyframes.push_back( clampedAnchor );
        return curve;
    }

    // 2. Clamp to slider bounds + wbBounds + excursion caps around anchor in (exposure, mired, tint).
    struct WorkPoint
    {
        int frameIndex = 0;
        double exp = 0.0;
        double mired = 0.0;
        double tint = 0.0;
    };

    const double anchorExp = static_cast<double>( clampedAnchor.exposure );
    const double anchorMired = kelvinToMired( static_cast<double>( clampedAnchor.temperature ) );
    const double anchorTint = static_cast<double>( clampedAnchor.tint );

    const int minTempBound = qMax( kLookAssistTemperatureMin, wbBounds.minTemperature );
    const int maxTempBound = qMin( kLookAssistTemperatureMax, wbBounds.maxTemperature );
    const double minMiredBound = kelvinToMired( static_cast<double>( maxTempBound ) );
    const double maxMiredBound = kelvinToMired( static_cast<double>( minTempBound ) );
    const int minTintBound = qMax( kLookAssistTintMin, wbBounds.minTint );
    const int maxTintBound = qMin( kLookAssistTintMax, wbBounds.maxTint );

    const double maxExpExc = static_cast<double>( qMax( 0, cfg.maxExposureExcursion ) );
    const double maxMiredExc = std::isfinite( cfg.maxMiredExcursion ) ? qMax( 0.0, cfg.maxMiredExcursion ) : 120.0;
    const double maxTintExc = static_cast<double>( qMax( 0, cfg.maxTintExcursion ) );

    auto clampWorkPoint = [&]( WorkPoint p ) -> WorkPoint
    {
        p.exp = qBound( anchorExp - maxExpExc, p.exp, anchorExp + maxExpExc );
        p.exp = qBound( static_cast<double>( kLookAssistExposureMin ), p.exp, static_cast<double>( kLookAssistExposureMax ) );

        p.mired = qBound( anchorMired - maxMiredExc, p.mired, anchorMired + maxMiredExc );
        p.mired = qBound( minMiredBound, p.mired, maxMiredBound );

        p.tint = qBound( anchorTint - maxTintExc, p.tint, anchorTint + maxTintExc );
        p.tint = qBound( static_cast<double>( minTintBound ), p.tint, static_cast<double>( maxTintBound ) );
        return p;
    };

    const size_t n = dedup.size();
    std::vector<WorkPoint> clamped( n );
    for( size_t i = 0; i < n; ++i )
    {
        WorkPoint p;
        p.frameIndex = dedup[i].frameIndex;
        p.exp = static_cast<double>( dedup[i].exposure );
        p.mired = kelvinToMired( static_cast<double>( dedup[i].temperature ) );
        p.tint = static_cast<double>( dedup[i].tint );
        clamped[i] = clampWorkPoint( p );
    }

    // 3. 3-tap median spike filter on interior points in (exposure, mired, tint) space.
    std::vector<WorkPoint> med = clamped;
    for( size_t i = 1; i + 1 < n; ++i )
    {
        med[i].exp = medianOf3( clamped[i - 1].exp, clamped[i].exp, clamped[i + 1].exp );
        med[i].mired = medianOf3( clamped[i - 1].mired, clamped[i].mired, clamped[i + 1].mired );
        med[i].tint = medianOf3( clamped[i - 1].tint, clamped[i].tint, clamped[i + 1].tint );
    }

    // 4. Bidirectional zero-phase EMA (s[0] = anchor).
    const double alpha = ( std::isfinite( cfg.emaAlpha ) ) ? qBound( 0.01, cfg.emaAlpha, 1.0 ) : 0.35;
    std::vector<WorkPoint> fwd( n );
    fwd[0].frameIndex = med[0].frameIndex;
    fwd[0].exp = anchorExp;
    fwd[0].mired = anchorMired;
    fwd[0].tint = anchorTint;
    for( size_t i = 1; i < n; ++i )
    {
        fwd[i].frameIndex = med[i].frameIndex;
        fwd[i].exp = alpha * med[i].exp + ( 1.0 - alpha ) * fwd[i - 1].exp;
        fwd[i].mired = alpha * med[i].mired + ( 1.0 - alpha ) * fwd[i - 1].mired;
        fwd[i].tint = alpha * med[i].tint + ( 1.0 - alpha ) * fwd[i - 1].tint;
    }

    std::vector<WorkPoint> smooth( n );
    smooth[n - 1] = clampWorkPoint( fwd[n - 1] );
    for( size_t i = n - 1; i-- > 0; )
    {
        WorkPoint p;
        p.frameIndex = fwd[i].frameIndex;
        p.exp = alpha * fwd[i].exp + ( 1.0 - alpha ) * smooth[i + 1].exp;
        p.mired = alpha * fwd[i].mired + ( 1.0 - alpha ) * smooth[i + 1].mired;
        p.tint = alpha * fwd[i].tint + ( 1.0 - alpha ) * smooth[i + 1].tint;
        smooth[i] = clampWorkPoint( p );
    }

    // 5. Per-channel hysteresis deadband + plateau-end knot emission + constant-lighting collapse.
    const double expDeadband = static_cast<double>( qMax( 0, cfg.exposureDeadbandUnits ) );
    const double miredDeadband = std::isfinite( cfg.miredDeadband ) ? qMax( 0.0, cfg.miredDeadband ) : 8.0;
    const double tintDeadband = static_cast<double>( qMax( 0, cfg.tintDeadbandUnits ) );

    std::vector<WorkPoint> emitted;
    emitted.reserve( n );
    emitted.push_back( smooth[0] );
    WorkPoint lastEmit = smooth[0];
    size_t lastEmitIdx = 0;
    size_t plateauLastIdx = 0;

    for( size_t i = 1; i < n; ++i )
    {
        const bool moved = ( std::fabs( smooth[i].exp - lastEmit.exp ) >= expDeadband )
                        || ( std::fabs( smooth[i].mired - lastEmit.mired ) >= miredDeadband )
                        || ( std::fabs( smooth[i].tint - lastEmit.tint ) >= tintDeadband );
        if( !moved )
        {
            plateauLastIdx = i;
            continue;
        }
        if( plateauLastIdx > lastEmitIdx )
        {
            WorkPoint plateauKnot = lastEmit;
            plateauKnot.frameIndex = smooth[plateauLastIdx].frameIndex;
            emitted.push_back( plateauKnot );
        }
        emitted.push_back( smooth[i] );
        lastEmit = smooth[i];
        lastEmitIdx = i;
        plateauLastIdx = i;
    }

    // Constant-lighting collapse: no sample crossed deadband -> collapse to 1 anchor keyframe.
    if( emitted.size() <= 1 )
    {
        curve.keyframes.push_back( clampedAnchor );
        return curve;
    }

    // Hold final plateau through the last sampled frame.
    if( emitted.back().frameIndex < smooth.back().frameIndex )
    {
        WorkPoint tailKnot = lastEmit;
        tailKnot.frameIndex = smooth.back().frameIndex;
        emitted.push_back( tailKnot );
    }

    // Respect maxKeyframes cap (preserve first and last knots).
    const size_t maxCap = static_cast<size_t>( qBound( 2, cfg.maxKeyframes, kLookAssistDynamicMaxSerializedKeyframes ) );
    if( emitted.size() > maxCap )
    {
        std::vector<WorkPoint> thinned;
        thinned.reserve( maxCap );
        for( size_t i = 0; i < maxCap; ++i )
        {
            const size_t idx = ( i == maxCap - 1 )
                ? ( emitted.size() - 1 )
                : static_cast<size_t>( std::llround(
                    static_cast<double>( i ) * static_cast<double>( emitted.size() - 1 )
                    / static_cast<double>( maxCap - 1 ) ) );
            if( thinned.empty() || emitted[idx].frameIndex > thinned.back().frameIndex )
                thinned.push_back( emitted[idx] );
        }
        emitted.swap( thinned );
    }

    curve.keyframes.reserve( emitted.size() );
    for( const WorkPoint &p : emitted )
    {
        LookAssistKeyframe kf;
        kf.frameIndex = p.frameIndex;
        kf.exposure = static_cast<int>( std::llround( p.exp ) );
        kf.temperature = miredToQuantizedKelvin( p.mired );
        kf.tint = static_cast<int>( std::llround( p.tint ) );
        kf = clampAndQuantizeKeyframe( kf, &wbBounds );
        if( curve.keyframes.empty() || kf.frameIndex > curve.keyframes.back().frameIndex )
        {
            curve.keyframes.push_back( kf );
        }
    }

    // If quantization collapsed all knots to identical values, collapse to 1 keyframe.
    if( curve.keyframes.size() >= 2 )
    {
        const LookAssistKeyframe &first = curve.keyframes.front();
        bool allSame = true;
        for( size_t i = 1; i < curve.keyframes.size(); ++i )
        {
            if( curve.keyframes[i].exposure != first.exposure
             || curve.keyframes[i].temperature != first.temperature
             || curve.keyframes[i].tint != first.tint )
            {
                allSame = false;
                break;
            }
        }
        if( allSame )
        {
            curve.keyframes.clear();
            curve.keyframes.push_back( clampedAnchor );
        }
    }

    return curve;
}

LookAssistDynamicNeutralPair lookAssistDynamicNeutralPair(
    const unsigned char *anchorRgb, const unsigned char *sampleRgb, int pixels,
    double anchorMedian, double sampleMedian )
{
    LookAssistDynamicNeutralPair pair;
    if( !anchorRgb || !sampleRgb || pixels <= 0 || pixels > INT_MAX / 3 ) return pair;
    auto usable = []( const unsigned char *p, bool &midtone ) {
        const int luma = ( 54 * p[0] + 183 * p[1] + 19 * p[2] ) >> 8;
        const int high = qMax( p[0], qMax( p[1], p[2] ) );
        const int low = qMin( p[0], qMin( p[1], p[2] ) );
        midtone = neutralMidtone( luma, high - low );
        return neutralBalanceCandidate( luma, high - low );
    };
    // A brightness change can move one surface out of the neutral band.
    // Count both sides together, even if the two original counts were equal.
    int anchor[3][256] = {}, sample[3][256] = {};
    int anchorMid[3][256] = {}, sampleMid[3][256] = {};
    int count = 0;
    int sharedMidtones = 0;
    for( int i = 0; i < pixels; ++i, anchorRgb += 3, sampleRgb += 3 )
    {
        bool aMid, sMid;
        if( !usable( anchorRgb, aMid ) || !usable( sampleRgb, sMid ) ) continue;
        if( aMid && sMid ) ++sharedMidtones;
        ++count;
        // Match the intensity at each coordinate before ranking the channels.
        // Two surfaces can exchange brightness without changing either color.
        const int a = anchorRgb[0] + anchorRgb[1] + anchorRgb[2];
        const int s = sampleRgb[0] + sampleRgb[1] + sampleRgb[2];
        const int common = qMin( a, s );
        for( int channel = 0; channel < 3; ++channel )
        {
            const int ar = ( anchorRgb[channel] * common + a / 2 ) / a;
            const int sr = ( sampleRgb[channel] * common + s / 2 ) / s;
            ++anchor[channel][ar];
            ++sample[channel][sr];
            if( aMid && sMid )
            {
                ++anchorMid[channel][ar];
                ++sampleMid[channel][sr];
            }
        }
    }
    if( count < qMax( 32, pixels / 100 ) ) return pair;
    // Preserve the low-light fallback when there is no broad midtone region.
    const bool useMidtones = broadNeutralMidtones( sharedMidtones, pixels );
    if( useMidtones ) count = sharedMidtones;
    auto measure = [count, sharedMidtones]( LookAssistStats &stats, const int hist[3][256], double median ) {
        stats.median = median;
        stats.neutralMidtoneSamples = sharedMidtones;
        stats.balanceSamples = count;
        stats.balanceR = lookAssistPercentile( hist[0], count, 0.50 );
        stats.balanceG = lookAssistPercentile( hist[1], count, 0.50 );
        stats.balanceB = lookAssistPercentile( hist[2], count, 0.50 );
    };
    measure( pair.anchor, useMidtones ? anchorMid : anchor, anchorMedian );
    measure( pair.sample, useMidtones ? sampleMid : sample, sampleMedian );
    return pair;
}

bool lookAssistPreferDynamicNeutralBalance( const LookAssistStats &stats, int pixelCount )
{
    // A moving foreground can change the chosen patch every sample. Prefer the
    // existing median residual if at least a quarter of the image supports it.
    // Keep the full RAW solve for dim scenes, sparse neutrals or strong casts.
    return pixelCount > 0 && stats.median >= 64.0 && !stats.balanceFromWholeImage
        && broadNeutralMidtones( stats.neutralMidtoneSamples, pixelCount )
        && stats.neutralMidtoneSamples <= stats.balanceSamples && stats.balanceSamples <= pixelCount
        && lookAssistHasNeutralBalanceSamples( stats )
        && std::abs( stats.balanceB - stats.balanceR ) <= 16.0
        && std::abs( stats.balanceG - ( stats.balanceR + stats.balanceB ) * 0.5 ) <= 16.0;
}

void lookAssistResolveDynamicSampleWhiteBalance(
    const LookAssistStats &sampleStats,
    const LookAssistAutoWhiteBalancePatch &patch,
    bool hasPatchSolve,
    int solvedTemperature,
    int solvedTint,
    const LookAssistKeyframe &anchorKeyframe,
    const LookAssistWhiteBalanceBounds &wbBounds,
    int *outTemperature,
    int *outTint,
    const LookAssistStats &neutralReference )
{
    int temp = anchorKeyframe.temperature;
    int tint = anchorKeyframe.tint;
    bool wbSolved = false;
    if( hasPatchSolve && patch.valid )
    {
        const int clampedSolvedTemp = qBound( kLookAssistTemperatureMin, solvedTemperature, kLookAssistTemperatureMax );
        const int clampedSolvedTint = qBound( kLookAssistTintMin, solvedTint, kLookAssistTintMax );
        if( lookAssistAutoWhiteBalanceSolutionIsStable( patch,
                                                        anchorKeyframe.temperature,
                                                        anchorKeyframe.tint,
                                                        clampedSolvedTemp,
                                                        clampedSolvedTint,
                                                        false ) )
        {
            temp = clampedSolvedTemp;
            tint = clampedSolvedTint;
            wbSolved = true;
        }
    }
    if( !wbSolved && !sampleStats.balanceFromWholeImage && !neutralReference.balanceFromWholeImage
        && !sampleStats.independentNeutralSubset && !neutralReference.independentNeutralSubset
        && sampleStats.balanceSamples == neutralReference.balanceSamples
        && lookAssistHasNeutralBalanceSamples( sampleStats )
        && lookAssistHasNeutralBalanceSamples( neutralReference ) )
    {
        // Compare chromaticity at the dimmer neutral's intensity. Equal RGB
        // ratios then cancel without amplifying noise in the darker sample.
        const double sampleSum = sampleStats.balanceR + sampleStats.balanceG + sampleStats.balanceB;
        const double anchorSum = neutralReference.balanceR + neutralReference.balanceG + neutralReference.balanceB;
        const double common = qMin( sampleSum, anchorSum );
        const double s = common / sampleSum;
        const double a = common / anchorSum;
        const double r = s * sampleStats.balanceR - a * neutralReference.balanceR;
        const double g = s * sampleStats.balanceG - a * neutralReference.balanceG;
        const double b = s * sampleStats.balanceB - a * neutralReference.balanceB;
        const double ba = b - r;
        const double ga = g - ( r + b ) * 0.5;
        const double anchorMired = kelvinToMired( static_cast<double>( anchorKeyframe.temperature ) );
        const double dMired = qBound( -80.0, -ba * 1.6, 80.0 );
        const double targetMired = qBound( 100.0, anchorMired + dMired, 500.0 );
        temp = qBound( kLookAssistTemperatureMin,
                       static_cast<int>( std::llround( 1000000.0 / targetMired ) ),
                       kLookAssistTemperatureMax );
        const int dTint = qBound( -20, static_cast<int>( std::llround( ga * 0.6 ) ), 20 );
        tint = qBound( kLookAssistTintMin, anchorKeyframe.tint + dTint, kLookAssistTintMax );
    }
    lookAssistClampWhiteBalance( wbBounds, &temp, &tint );
    if( outTemperature ) *outTemperature = temp;
    if( outTint ) *outTint = tint;
}

bool parseLookAssistDynamicXmlFlag( const QString &text, bool *validOut )
{
    const QString trimmed = text.trimmed().toLower();
    if( trimmed == QLatin1String("1") || trimmed == QLatin1String("true") )
    {
        if( validOut ) *validOut = true;
        return true;
    }
    if( trimmed == QLatin1String("0") || trimmed == QLatin1String("false") )
    {
        if( validOut ) *validOut = true;
        return false;
    }
    if( validOut ) *validOut = false;
    return false;
}

QString canonicalizeLookAssistKeyframes( const QString &raw )
{
    LookAssistKeyframeCurve parsed;
    if( !LookAssistKeyframeCurve::parse( raw, &parsed ) || parsed.isEmpty() )
    {
        return QString();
    }
    return parsed.serialize();
}

QString lookAssistDynamicCurveDigest( const LookAssistKeyframeCurve &curve )
{
    if( !curve.isDynamic() )
    {
        return QString();
    }
    const QByteArray canonical = curve.serialize().toUtf8();
    const QByteArray hex = QCryptographicHash::hash( canonical, QCryptographicHash::Sha256 ).toHex();
    return QString::fromLatin1( hex.left( 16 ) );
}

} // namespace lookassist
