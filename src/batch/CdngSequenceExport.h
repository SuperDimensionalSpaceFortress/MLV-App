#ifndef CDNGSEQUENCEEXPORT_H
#define CDNGSEQUENCEEXPORT_H

#include "BatchTypes.h"
#include "BatchRenderedVideoPlan.h"
#include "../../src/mlv_include.h"

#include <QString>
#include <cstdint>
#include <functional>
#include <cmath>

namespace lookassist { struct LookAssistKeyframeCurve; }

class CdngSequenceExport
{
public:
    // Static DNG overrides use the receipt exposure and the actual pipeline
    // multipliers. A model, a fallback or a manual choice can change either
    // without changing the raw levels. Preserve round-trip double precision.
    static QString lookAssistResumeGrade( int exposure, const double *wb )
    {
        QString key = QStringLiteral(" laGrade=") + QString::number( exposure );
        for( int i = 0; i < 3; ++i )
            key += QLatin1Char(',') + QString::number( wb[i], 'g', 17 );
        return key;
    }

    // framesDone counts exported plus skipped frames. Return false to abort.
    // Error decisions remain in BatchPrompts; this callback reports progress.
    using ProgressCallback = std::function<bool(int framesDone, int totalFrames)>;

    static ProcessResult exportCdngSequence(
        mlvObject_t *mlvObject,
        const QString &outDir,
        const QString &clipBaseName,
        int codecProfile,
        int codecOption,
        uint32_t cutIn,
        uint32_t cutOut,
        double stretchX,
        double stretchY,
        bool audioExport,
        bool rawFixEnabled,
        ProgressCallback progressCallback = nullptr,
        bool applyLookAssistDngDefaults = false,
        int lookAssistExposure = 0,
        int *frozenBlackLevel = nullptr,
        int *frozenWhiteLevel = nullptr,
        const lookassist::LookAssistKeyframeCurve *dynamicCurve = nullptr);

    /* Pick the 0-based frame that headless Look Assist analyzes to generate the
     * clip-wide DNG look defaults (BaselineExposure / AsShotNeutral / raw black
     * and white levels).
     *
     * It MUST be the ORIGINAL receipt cut-in (cutIn - 1), never effectiveCutIn.
     * The --resume flag advances effectiveCutIn past frames a previous run
     * already exported, so anchoring analysis on effectiveCutIn would make a
     * resumed run bake DIFFERENT look defaults into the remaining DNGs than the
     * first run baked into the earlier frames of the same sequence. Look defaults
     * are clip-wide, so the anchor must be stable across separate (and resumed)
     * process invocations. effectiveCutIn is accepted only to document the value
     * that must be ignored here; defined inline so it is unit-testable without
     * linking the GUI-dependent BatchRunner.cpp. */
    static uint32_t lookAssistAnalysisFrameIndex( uint32_t cutIn,
                                                  uint32_t /*effectiveCutIn*/ )
    {
        return cutIn > 0 ? cutIn - 1 : 0;
    }

    static uint32_t cutOutClampedForMaxFrames( uint32_t cutIn,
                                               uint32_t cutOut,
                                               uint32_t maxFrames )
    {
        if( maxFrames == 0 || cutIn == 0 || cutOut < cutIn )
        {
            return cutOut;
        }

        const uint64_t limitedCutOut =
            static_cast<uint64_t>( cutIn ) + static_cast<uint64_t>( maxFrames ) - 1;
        if( limitedCutOut < static_cast<uint64_t>( cutOut ) )
        {
            return static_cast<uint32_t>( limitedCutOut );
        }
        return cutOut;
    }

    /* RAWC-ASPECT-ANOMALY-WARNING-1: width / height of the picture that a clip's header describes, where one raw pixel
     * stands for samplingX x samplingY sensor pixels. For numbers over 0. */
    static double rawcHeaderShape( int rawWidth, int rawHeight, int samplingX, int samplingY )
    {
        return ( static_cast<double>( rawWidth ) * samplingX ) / ( static_cast<double>( rawHeight ) * samplingY );
    }

    /* True when the header makes a raw frame that is already portrait narrower than 1:2 (e.g. 1808x2268 that says 3x5
     * where a 3x1 readout was meant). It is about the header only: no receipt value and no output size goes in, and
     * nothing in the export depends on it. A 9:16 frame is 0.5625 and stays quiet. A sound crop is flagged only when it
     * meets all three conditions: 480x600 with 3x5 does, 400x1000 with square pixels does not. */
    static bool isSuspiciousRawcAspect( int rawWidth, int rawHeight, int samplingX, int samplingY )
    {
        if( rawWidth <= 0 || rawHeight <= 0 || samplingX <= 0 || samplingY <= 0 )
            return false;
        return static_cast<double>( samplingY ) / samplingX > 1.25
            && rawWidth < rawHeight
            && rawcHeaderShape( rawWidth, rawHeight, samplingX, samplingY ) < 0.5;
    }

    /* The whole log line for such a clip, with its line feed; empty for any other clip. A control character or a line
     * separator in the name (a POSIX file name can hold a line feed) is written as \uXXXX, so the line stays one line;
     * a backslash is written that way too, so a name that spells the escape reads differently, and so is half a
     * surrogate pair, which the log's UTF-8 cannot hold. */
    static QString rawcAspectAnomalyLine( const QString &clipName, int rawWidth, int rawHeight,
                                          int samplingX, int samplingY )
    {
        if( !isSuspiciousRawcAspect( rawWidth, rawHeight, samplingX, samplingY ) )
            return QString();
        QString shownName;
        for( int i = 0; i < clipName.size(); ++i )
        {
            const QChar ch = clipName.at( i );
            const QChar::Category category = ch.category();
            const bool halfPair = ch.isHighSurrogate()
                ? i + 1 == clipName.size() || !clipName.at( i + 1 ).isLowSurrogate()
                : ch.isLowSurrogate() && ( i == 0 || !clipName.at( i - 1 ).isHighSurrogate() );
            if( category == QChar::Other_Control || category == QChar::Separator_Line
             || category == QChar::Separator_Paragraph || ch == QLatin1Char( '\\' ) || halfPair )
                shownName += QString::asprintf( "\\u%04x", static_cast<unsigned>( ch.unicode() ) );
            else
                shownName += ch;
        }
        return QStringLiteral( "[BATCH] RAWC_ASPECT_ANOMALY %1 %2\n" ).arg( shownName,
            QString::asprintf( "raw=%dx%d sampling=%dx%d ratio=%.3f header_shape=%.3f"
                               " (from the clip header; the export size can differ)",
                               rawWidth, rawHeight, samplingX, samplingY,
                               static_cast<double>( samplingY ) / samplingX,
                               rawcHeaderShape( rawWidth, rawHeight, samplingX, samplingY ) ) );
    }

    /* Horizontal/vertical stretch actually used for an export, given what the receipt
     * carries and what the clip's RAWC block reports.
     *
     * A receipt that was never loaded leaves stretch at -1. The GUI fills that gap on
     * first load (MainWindow::setSliders) by deriving the vertical stretch from the
     * clip's binning/skipping aspect, and a headless export that skips the same step
     * emits squeezed output for binned modes (5D3 1080p is binning_x=3/binning_y=1 ->
     * needs a 3:1 stretch). Both the CDNG runner and the rendered-video runner need the
     * identical answer, so the exact horizontal/vertical pair lives in the shared
     * RawAspectStretchPolicy rather than being written twice. Header-inline so tests can pin it
     * without linking the GUI-dependent BatchRunner.cpp.
     *
     * clipAspectRatio is getMlvAspectRatio() (sampling_y/sampling_x); 0 means the clip
     * carries no RAWC info and is treated as square. */
    static double effectiveStretchFactorX( double receiptStretchX )
    {
        return receiptStretchX > 0.0 ? receiptStretchX : STRETCH_H_100;
    }

    static double effectiveStretchFactorY( double receiptStretchY,
                                           float clipAspectRatio )
    {
        if( receiptStretchY > 0.0 )
            return receiptStretchY;

        float aspectV = clipAspectRatio;
        if( aspectV == 0.0f ) aspectV = 1.0f; /* no RAWC info -> treat as square */
        if( aspectV > 0.9f && aspectV < 1.1f )      return STRETCH_V_100;
        if( aspectV > 1.6f && aspectV < 1.7f )      return STRETCH_V_167;
        if( aspectV > 2.9f && aspectV < 3.1f )      return STRETCH_V_300;
        return STRETCH_V_033;
    }

    static void effectiveStretchFactors( double receiptStretchX,
                                         double receiptStretchY,
                                         float clipAspectRatio,
                                         double * stretchX,
                                         double * stretchY )
    {
        if( !stretchX || !stretchY ) return;
        const double aspect = clipAspectRatio == 0.0f ? 1.0
                                                       : clipAspectRatio;
        const RawAspectStretchSelection selection =
            rawAspectStretchSelectionForRatio( aspect );
        constexpr double neutralTolerance = 0.0001;
        const bool neutralReceipt = receiptStretchX > 0.0
            && receiptStretchY > 0.0
            && std::fabs( receiptStretchX - 1.0 ) <= neutralTolerance
            && std::fabs( receiptStretchY - 1.0 ) <= neutralTolerance;
        if( selection.valid && ( receiptStretchY <= 0.0 || neutralReceipt ) )
        {
            *stretchX = selection.horizontalFactor;
            *stretchY = selection.verticalFactor;
            return;
        }
        *stretchX = effectiveStretchFactorX( receiptStretchX );
        *stretchY = effectiveStretchFactorY( receiptStretchY,
                                              clipAspectRatio );
    }

    static BatchRenderedVideoSourceMetadata renderedVideoSourceMetadataFromClipState(
        int width,
        int height,
        double frameRate,
        double receiptStretchX,
        double receiptStretchY,
        int frameCount = 0 )
    {
        if( receiptStretchX <= 0.0 )
            receiptStretchX = STRETCH_H_100;
        if( receiptStretchY <= 0.0 )
            receiptStretchY = STRETCH_V_100;

        return batchRenderedVideoSourceMetadata(
            width,
            height,
            frameRate,
            receiptStretchX,
            receiptStretchY,
            frameCount );
    }

private:
    CdngSequenceExport() = delete;
};

#endif
