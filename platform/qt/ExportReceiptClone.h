#ifndef EXPORTRECEIPTCLONE_H
#define EXPORTRECEIPTCLONE_H

#include "LookAssistLifecyclePolicy.h"
#include "ReceiptSettings.h"
#include "../../src/batch/LookAssistAnalysis.h"

namespace export_receipt
{

/*! Decide whether an export-queue snapshot should freeze Look Assist sliders
 *  verbatim (isExportSnapshot = true) or let exportHandler run Look Assist
 *  synchronously ONCE on the export clone (isExportSnapshot = false).
 *
 *  - Look Assist OFF clips (visited or unvisited) are ALWAYS frozen so export
 *    never silently enables Look Assist or overwrites manual/default sliders.
 *  - Never-opened (rowWasNeverLoaded == true) Look Assist ON clips opened
 *    solely to queue export are NEVER frozen so exportHandler always runs
 *    synchronous Look Assist cleanly on the export clone.
 *  - Visited Look Assist ON clips are frozen iff Look Assist actually landed
 *    its final decision on that receipt (normal grade or intentional safety
 *    fallback), so a clip switched away before its 50ms deferred / async Look
 *    Assist landed is NOT frozen and never exports an ungraded baseline. */
inline bool shouldFreezeLookAssistForExport( bool lookAssistEnabled,
                                             bool lookAssistGradeLanded,
                                             bool rowWasNeverLoaded )
{
    if( !lookAssistEnabled )
    {
        return true;
    }
    if( rowWasNeverLoaded )
    {
        return false;
    }
    return lookAssistGradeLanded;
}

/*! LOOK-ASSIST-DYNAMIC-1: dynamic readiness gate layered over shouldFreezeLookAssistForExport.
 *  When Dynamic Look Assist is enabled and no valid curve has landed yet (e.g. background
 *  sampling is still pending or never ran), do not freeze an empty curve so export runs
 *  synchronously and builds the dynamic curve before exporting frames — UNLESS the receipt
 *  already landed in a safety fallback (reverted to baseline), in which case Dynamic is
 *  settled and the reverted baseline receipt should be frozen verbatim. */
inline bool shouldFreezeLookAssistWithDynamicReadiness( bool baseFreezeLookAssist,
                                                        bool lookAssistEnabled,
                                                        bool lookAssistDynamic,
                                                        const QString &lookAssistKeyframes,
                                                        bool safetyFallbackLanded = false )
{
    if( !baseFreezeLookAssist )
    {
        return false;
    }
    if( safetyFallbackLanded )
    {
        return true;
    }
    if( lookAssistEnabled
     && lookAssistDynamic
     && lookassist::canonicalizeLookAssistKeyframes( lookAssistKeyframes ).isEmpty() )
    {
        return false;
    }
    return true;
}

/*! LOOK-ASSIST-DYNAMIC-1 (r8): shared environment diagnostic gate matching
 *  ReceiptApplier::applyHeadlessLookAssist and MainWindow Look Assist apply. */
inline bool isLookAssistDisabledByEnv()
{
    return qEnvironmentVariableIntValue( "MLVAPP_NO_LOOK_ASSIST" ) != 0;
}

/*! LOOK-ASSIST-DYNAMIC-1 (r7/r8): toggling Dynamic on a clip whose Look Assist
 *  reverted to baseline via safety fallback (or when MLVAPP_NO_LOOK_ASSIST=1)
 *  must NOT erase the fallback marker or start sampling from the baseline;
 *  Dynamic only samples once Look Assist itself is enabled and active. */
inline bool shouldStartDynamicLookAssistOnToggle( bool dynamicChecked,
                                                  bool lookAssistEnabled,
                                                  bool safetyFallbackLanded,
                                                  bool lookAssistDisabledByEnv = false )
{
    return dynamicChecked && lookAssistEnabled && !safetyFallbackLanded && !lookAssistDisabledByEnv;
}

/*! LOOK-ASSIST-DYNAMIC-1 (r7): setReceipt() persists an active dynamic curve
 *  only when Look Assist and Dynamic are enabled and the active curve belongs
 *  to the target receipt; otherwise stored keyframes are cleared so reset or
 *  replace cannot resurrect stale pre-reset keyframes. */
inline QString serializedDynamicKeyframesForSetReceipt( bool lookAssistChecked,
                                                        bool dynamicChecked,
                                                        bool activeCurveMatchesReceipt,
                                                        const QString &serializedActiveCurve )
{
    if( lookAssistChecked && dynamicChecked && activeCurveMatchesReceipt && !serializedActiveCurve.isEmpty() )
    {
        return serializedActiveCurve;
    }
    return QString();
}

/*! LOOK-ASSIST-DYNAMIC-1 (r12/r13): resolves a playback lookahead frame's preview
 *  processing config so a future un-overridden base-grade frame never inherits the
 *  current frame's dynamic/DNG override config (both GPU and CPU preview modes). */
template <typename ConfigT, typename BuildDynamicFn, typename BuildBaseFn>
inline void applyDynamicLookaheadPreviewConfig( bool renderThreadUsingGpuPreviewProcessing,
                                                bool renderThreadUsingCpuPreviewProcessing,
                                                bool baseFrameOverrideActive,
                                                bool lookaheadOverrideActive,
                                                ConfigT *lookaheadGpuPreviewConfig,
                                                ConfigT *lookaheadGpuPresentationPreviewConfig,
                                                BuildDynamicFn &&buildDynamicConfig,
                                                BuildBaseFn &&buildBaseConfig )
{
    if( !renderThreadUsingGpuPreviewProcessing && !renderThreadUsingCpuPreviewProcessing )
    {
        return;
    }
    if( lookaheadOverrideActive )
    {
        const ConfigT dynCfg = buildDynamicConfig();
        if( lookaheadGpuPreviewConfig )
        {
            *lookaheadGpuPreviewConfig = dynCfg;
        }
        if( renderThreadUsingGpuPreviewProcessing && lookaheadGpuPresentationPreviewConfig )
        {
            *lookaheadGpuPresentationPreviewConfig = dynCfg;
        }
    }
    else if( baseFrameOverrideActive )
    {
        const ConfigT baseCfg = buildBaseConfig();
        if( lookaheadGpuPreviewConfig )
        {
            *lookaheadGpuPreviewConfig = baseCfg;
        }
        if( renderThreadUsingGpuPreviewProcessing && lookaheadGpuPresentationPreviewConfig )
        {
            *lookaheadGpuPresentationPreviewConfig = baseCfg;
        }
    }
}

/*! Manual exposure/WB trim delta accumulated while Dynamic Look Assist sampling is
 *  still in flight, so queuing export before the curve lands never drops user trims. */
struct DynamicPendingTrimDelta
{
    int dExp = 0;
    int dTemp = 0;
    int dTint = 0;
    bool active = false;
};

inline DynamicPendingTrimDelta computeDynamicPendingTrimDelta( int currentExp,
                                                               int currentTemp,
                                                               int currentTint,
                                                               int launchExp,
                                                               int launchTemp,
                                                               int launchTint )
{
    DynamicPendingTrimDelta delta;
    delta.dExp = currentExp - launchExp;
    delta.dTemp = currentTemp - launchTemp;
    delta.dTint = currentTint - launchTint;
    delta.active = ( delta.dExp != 0 || delta.dTemp != 0 || delta.dTint != 0 );
    return delta;
}

/*! Applies a pending manual exposure/WB trim directly onto a receipt (clamped to slider
 *  bounds) when a sampled Dynamic export curve has <= 1 keyframe (constant lighting or
 *  1-frame cut) so FFmpeg, AVFoundation, and CinemaDNG exports preserve the trim. */
inline void applyDynamicPendingTrimToReceipt( ReceiptSettings *receipt,
                                              const DynamicPendingTrimDelta &trim )
{
    if( !receipt || !trim.active )
    {
        return;
    }
    const int baseTemp = ( receipt->temperature() < 0 ) ? 6000 : receipt->temperature();
    receipt->setExposure( qBound( -400, receipt->exposure() + trim.dExp, 400 ) );
    receipt->setTemperature( qBound( 2000, baseTemp + trim.dTemp, 10000 ) );
    receipt->setTint( qBound( -100, receipt->tint() + trim.dTint, 100 ) );
}

/*! Consume only a completed solve. The regular sampler owns unsolved jobs.
 *  A single key is static, so both the controls and its saved key need the trim. */
inline bool applyPendingTrimToSampledGrade( QString &keys, int &exposure, int &temperature,
                                           int &tint, const DynamicPendingTrimDelta &trim )
{
    lookassist::LookAssistKeyframeCurve curve;
    if( !trim.active || !lookassist::LookAssistKeyframeCurve::parse( keys, &curve ) ) return false;
    curve.applyManualOffset( trim.dExp, trim.dTemp, trim.dTint );
    keys = curve.serialize();
    if( !curve.isDynamic() )
    {
        exposure = qBound( -400, exposure + trim.dExp, 400 );
        temperature = qBound( 2000, (temperature < 0 ? 6000 : temperature) + trim.dTemp, 10000 );
        tint = qBound( -100, tint + trim.dTint, 100 );
    }
    return true;
}

/*! Exposure or white balance pasted onto a kept Dynamic grade is an edit like a move of
 *  the slider: the saved curve moves by what the slider moves, so by the limited values.
 *  No sample would do it later. White balance as shot (-1) counts as 6000 K until the clip
 *  is opened; setSliders then moves the curve on to the value that it reads from the clip. */
inline void moveKeptCurveWithPaste( ReceiptSettings *receipt, ReceiptSettings before )
{
    lookassist::LookAssistKeyframeCurve curve;
    if( !receipt || !look_assist_lifecycle::keepsEditedGrade( *receipt )
     || !lookassist::LookAssistKeyframeCurve::parse( receipt->lookAssistKeyframes(), &curve ) ) return;
    const auto exposure = []( int value ) { return qBound( -400, value, 400 ); };
    const auto kelvin = []( int value ) { return value == -1 ? 6000 : qBound( 2000, value, 10000 ); };
    const auto tint = []( int value ) { return qBound( -100, value, 100 ); };
    const DynamicPendingTrimDelta moved = computeDynamicPendingTrimDelta(
        exposure( receipt->exposure() ), kelvin( receipt->temperature() ), tint( receipt->tint() ),
        exposure( before.exposure() ), kelvin( before.temperature() ), tint( before.tint() ) );
    if( !moved.active ) return;
    curve.applyManualOffset( moved.dExp, moved.dTemp, moved.dTint );
    receipt->setLookAssistKeyframes( curve.serialize() );
}

/*! Copy-mask bits for the slider/setting groups owned by Look Assist during
 *  receipt paste (MainWindow::replaceReceipt). */
struct LookAssistPasteMask
{
    bool exposure = false;
    bool contrast = false;
    bool pivot = false;
    bool wb = false;
    bool vibrance = false;
    bool gradationCurve = false;
    bool shadows = false;
    bool highlights = false;
    bool chromaSmooth = false;
    bool rawBlackLevel = false;
    bool rawWhiteLevel = false;
    bool rawCorrectEnable = false;

    bool isFullLookAssistPaste() const
    {
        return exposure && contrast && pivot && wb && vibrance
            && gradationCurve && shadows && highlights
            && chromaSmooth && rawBlackLevel && rawWhiteLevel
            && rawCorrectEnable;
    }

    bool touchesAnyLookAssistField() const
    {
        return exposure || contrast || pivot || wb || vibrance
            || gradationCurve || shadows || highlights
            || chromaSmooth || rawBlackLevel || rawWhiteLevel
            || rawCorrectEnable;
    }
};

/*! Decide the destination receipt's runtime lookAssistGradeLanded state during
 *  receipt paste (MainWindow::replaceReceipt):
 *  - Non-paste calls or pastes that touch NO Look Assist-owned fields (e.g. only
 *    Vignette/Debayer/Toning) leave \a targetGradeLanded untouched.
 *  - Pastes that touch ALL 12 Look Assist-owned fields (or paste onto the same
 *    receipt) preserve \a sourceGradeLanded.
 *  - Any selective/partial paste touching a subset of Look Assist-owned fields
 *    (with or without rawCorrectEnable checked) clears landed state to false so
 *    export never freezes a mismatched hybrid of source and destination sliders. */
inline bool lookAssistGradeLandedAfterPaste( bool targetGradeLanded,
                                             bool sourceGradeLanded,
                                             bool sameReceipt,
                                             bool paste,
                                             const LookAssistPasteMask &mask )
{
    if( !paste || !mask.touchesAnyLookAssistField() )
    {
        return targetGradeLanded;
    }
    return ( sameReceipt || mask.isFullLookAssistPaste() ) && sourceGradeLanded;
}

/*! Copy Look Assist state, Look Assist baseline, and raw-levels provenance from a
 *  clip's live receipt onto an export-queue snapshot. When \a freezeLookAssist is
 *  true, mark the snapshot so setSliders() exports its exact sliders without
 *  re-enabling or double-applying Look Assist. */
inline void copyLookAssistAndRawLevelsForExport( ReceiptSettings *dst,
                                                 ReceiptSettings *src,
                                                 bool freezeLookAssist = true )
{
    if( !dst || !src )
    {
        return;
    }

    dst->setRawLevelsSource( src->rawLevelsSource() );
    dst->setRawLevelsHeaderBlack( src->rawLevelsHeaderBlack() );
    dst->setRawLevelsHeaderWhite( src->rawLevelsHeaderWhite() );
    dst->setRawLevelsMeasuredBlack( src->rawLevelsMeasuredBlack() );
    dst->setRawLevelsMeasuredWhite( src->rawLevelsMeasuredWhite() );
    dst->setRawLevelsVerdict( src->rawLevelsVerdict() );
    dst->setRawLevelsValidatorVersion( src->rawLevelsValidatorVersion() );
    dst->setRawLevelsClipKey( src->rawLevelsClipKey() );

    dst->setLookAssistEnabled( src->lookAssistEnabled() );
    dst->setLookAssistFlavor( src->lookAssistFlavor() );
    dst->setLookAssistDynamic( src->lookAssistDynamic() );
    dst->setLookAssistKeyframes( src->lookAssistKeyframes() );
    dst->setLookAssistBaselineValid( src->lookAssistBaselineValid() );
    dst->setLookAssistBaselineExposure( src->lookAssistBaselineExposure() );
    dst->setLookAssistBaselineContrast( src->lookAssistBaselineContrast() );
    dst->setLookAssistBaselinePivot( src->lookAssistBaselinePivot() );
    dst->setLookAssistBaselineTemperature( src->lookAssistBaselineTemperature() );
    dst->setLookAssistBaselineTint( src->lookAssistBaselineTint() );
    dst->setLookAssistBaselineVibrance( src->lookAssistBaselineVibrance() );
    dst->setLookAssistBaselineShadows( src->lookAssistBaselineShadows() );
    dst->setLookAssistBaselineHighlights( src->lookAssistBaselineHighlights() );
    dst->setLookAssistBaselineRawBlack( src->lookAssistBaselineRawBlack() );
    dst->setLookAssistBaselineRawWhite( src->lookAssistBaselineRawWhite() );
    dst->setLookAssistBaselineChromaSmooth( src->lookAssistBaselineChromaSmooth() );
    dst->setLookAssistBaselineStretchX( src->lookAssistBaselineStretchX() );
    dst->setLookAssistBaselineStretchY( src->lookAssistBaselineStretchY() );
    dst->setLookAssistBaselineGradationCurve( src->lookAssistBaselineGradationCurve() );
    dst->setLookAssistManualEdit( src->lookAssistManualEdit() );   // an edited grade is kept in a clone that is not frozen, too
    if( look_assist_lifecycle::keepsEditedGrade( *src ) )          // and no grade lands on it that could say what lies under the edit
    {
        dst->setLookAssistGradeLanded( src->lookAssistGradeLanded() );
        dst->setLookAssistFellBack( src->lookAssistFellBack() );
    }

    dst->setExportSnapshot( freezeLookAssist );
}

/*! True when setSliders() should run Look Assist baseline/apply logic for \a receipt.
 *  Frozen export-queue snapshots carry already-graded (or intentionally OFF) sliders
 *  and must never re-run Look Assist or restore baseline over user tweaks. */
inline bool shouldRunLookAssistInSetSliders( bool fileLoaded, ReceiptSettings *receipt )
{
    return fileLoaded
        && receipt != nullptr
        && !receipt->isExportSnapshot()
        && receipt->lookAssistEnabled();
}

/*! True when setSliders() should restore a Look Assist baseline for a disabled receipt.
 *  Frozen export-queue snapshots must export their exact sliders verbatim. */
inline bool shouldRestoreLookAssistBaselineInSetSliders( ReceiptSettings *receipt )
{
    return receipt != nullptr
        && !receipt->isExportSnapshot()
        && receipt->lookAssistBaselineValid();
}

/*! Ordering helper when replaying a (rawBlack, rawWhite) slider pair against coupled
 *  Qt valueChanged slots that clamp rawBlack < rawWhite - 1 and rawWhite > rawBlack + 1.
 *  When moving rawWhite UP, update rawWhite first so a higher target rawBlack (even one
 *  exceeding the old header rawWhite) is not clamped against the old white slider.
 *  When moving rawWhite DOWN (or equal), update rawBlack first so rawWhite is not
 *  clamped against an older, higher rawBlack slider. */
inline bool shouldSetRawWhiteBeforeRawBlack( int targetRawWhite, int currentRawWhite )
{
    return targetRawWhite > currentRawWhite;
}

} // namespace export_receipt

#endif // EXPORTRECEIPTCLONE_H
