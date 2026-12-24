#ifndef LOOKASSISTLIFECYCLEPOLICY_H
#define LOOKASSISTLIFECYCLEPOLICY_H

#include <QString>

namespace look_assist_lifecycle
{

// setReceipt publishes derived processing levels while the worker is away.
// Clear them only on the landing comparison's copy. The RAW controls and
// calibration remain part of the grade and the saved receipt stays intact.
template<class Receipt>
inline void clearDerivedDualIsoLevels( Receipt &snapshot )
{
    snapshot.setDualIsoWhite( 0 );
    snapshot.setDualIsoBlack( 0 );
}

// Match drawFrameReady()'s integer conversion for horizontalSliderDualIsoEvCorrection.
inline int dualIsoEvSliderValueFromCore( double evCorrection, int minValue, int maxValue )
{
    const int raw = static_cast<int>( ( evCorrection * 200.0 ) - 0.5 );
    if( raw < minValue ) return minValue;
    if( raw > maxValue ) return maxValue;
    return raw;
}

// Negative matching method with sentinel EV (1.0) or black delta (-1) means
// llrawproc has not yet resolved and published automatic HQ Dual ISO matching.
inline bool dualIsoAutoCalibrationPending( bool rawFixesEnabled,
                                           int dualIsoMode,
                                           int autoCorrection,
                                           double evCorrection,
                                           int blackDelta )
{
    return rawFixesEnabled
        && dualIsoMode == 1
        && autoCorrection < 0
        && ( evCorrection == 1.0 || blackDelta == -1 );
}

// True when Dynamic Look Assist can lock launchGrade without racing either an
// unresolved automatic match or a resolved decoder write that drawFrameReady()
// has not yet mirrored onto the receipt and Dual ISO controls.
inline bool dualIsoAutoCalibrationSettledForSampling( bool rawFixesEnabled,
                                                      int dualIsoMode,
                                                      int corePattern,
                                                      int autoCorrection,
                                                      double evCorrection,
                                                      int blackDelta,
                                                      bool receiptAutoCorrected,
                                                      int receiptPatternUi,
                                                      int expectedPatternUi,
                                                      int patternComboIndex,
                                                      int evSliderValue,
                                                      int expectedEvSliderValue,
                                                      int blackDeltaSliderValue,
                                                      int expectedBlackDeltaSliderValue )
{
    if( !rawFixesEnabled || dualIsoMode != 1 || autoCorrection >= 0 ) return true;
    if( evCorrection == 1.0 || blackDelta == -1 ) return false;
    if( !receiptAutoCorrected ) return false;
    if( corePattern < 0 && ( receiptPatternUi != expectedPatternUi || patternComboIndex != expectedPatternUi ) )
        return false;
    if( evSliderValue != expectedEvSliderValue ) return false;
    if( blackDeltaSliderValue != expectedBlackDeltaSliderValue ) return false;
    return true;
}

// m_lookAssistWorkersInFlight tracks thread lifetime for safe teardown, so an
// invalidated worker remains counted until its thread exits without owning progress.
inline int activeAsyncLookAssistWorkersForProgress( int workersInFlight,
                                                    bool hasActiveAsyncTarget )
{
    return hasActiveAsyncTarget ? workersInFlight : 0;
}

inline bool shouldClearDynamicWaitProgressOnCancel( bool hadWait,
                                                    bool samplerInFlight,
                                                    bool lookAssistPumpOpen,
                                                    int lookAssistWorkersInFlight )
{
    return hadWait
        && !samplerInFlight
        && !lookAssistPumpOpen
        && lookAssistWorkersInFlight == 0;
}

inline bool shouldClearLookAssistProgressWhenIdle( bool waitActive,
                                                   bool samplerInFlight,
                                                   bool lookAssistPumpOpen,
                                                   int activeAsyncWorkers )
{
    return !waitActive
        && !samplerInFlight
        && !lookAssistPumpOpen
        && activeAsyncWorkers == 0;
}

inline bool shouldClearLookAssistStatusMessage( const QString &currentMessage,
                                                const QString &ownedMessage )
{
    return !ownedMessage.isEmpty() && currentMessage == ownedMessage;
}

inline const char *dualIsoAutoCalibrationTimeoutReason( int previewsSeen,
                                                        bool calibrationPending )
{
    if( previewsSeen <= 0 ) return "no_preview";
    return calibrationPending ? "still_pending" : "ui_unsynced";
}

// Manual sampling stays useful after a trim. Keep the source bounds and
// ordering strict, including a singleton produced by a constant scene.
template<class Curve>
inline bool curveFitsSource( const Curve &curve, int frames )
{
    if( curve.keyframes.empty() ) return false;
    int previous = -1;
    for( const auto &key : curve.keyframes )
    {
        if( key.frameIndex <= previous || key.frameIndex >= frames ) return false;
        previous = key.frameIndex;
    }
    return true;
}

/*! True when Look Assist analysis / async landing must skip rather than mutating
 *  live processing or reading m_pMlvObject concurrently with active playback. */
inline bool shouldSkipDueToPlayback( bool isPlaying )
{
    return isPlaying;
}

/*! True when a Look Assist analysis skipped during Play should resume on the
 *  stopped frame right after Play stops and drains prep/render. */
inline bool shouldResumeAfterPlayStop( bool fileLoaded,
                                       bool isStopped,
                                       bool activeMatchesPending,
                                       bool lookAssistEnabled,
                                       bool alreadyApplied,
                                       bool manualEditSerialUnchanged )
{
    return fileLoaded
        && isStopped
        && activeMatchesPending
        && lookAssistEnabled
        && !alreadyApplied
        && manualEditSerialUnchanged;
}

/*! True when applyLookAssistFromFrameReady must abort without invoking
 *  applyLookAssistToReceipt because the render/prep drain timed out. */
inline bool shouldAbortOnRenderDrainTimeout( bool renderIdle )
{
    return !renderIdle;
}

/*! True when a deferred frameReady callback or retry timer is stale (unloaded,
 *  superseded by a newer deferred generation, switched away, or disabled) and
 *  its QMetaObject::Connection must disconnect immediately BEFORE checking
 *  frame settlement (preventing connection leaks on early clip switches). */
inline bool shouldDisconnectDeferredFrameReadyEarly( bool fileLoaded,
                                                     bool generationMatches,
                                                     bool activeReceiptMatchesTarget,
                                                     bool lookAssistEnabled )
{
    return !fileLoaded
        || !generationMatches
        || !activeReceiptMatchesTarget
        || !lookAssistEnabled;
}

/*! True when toggling Look Assist OFF should restore the stored baseline
 *  sliders. Only restore when a Look Assist grade actually landed on the
 *  receipt; if a pending grade was canceled by a manual edit before landing,
 *  toggling OFF must NOT overwrite the user's fresh manual edit. */
inline bool shouldRestoreBaselineOnToggleOff( bool baselineValid,
                                              bool gradeLanded )
{
    return baselineValid && gradeLanded;
}

/*! True when a slider value change represents a live user edit that must
 *  invalidate an in-flight async Look Assist analysis for the active receipt. */
inline bool shouldInvalidateAsyncOnManualEdit( bool inSetSliders,
                                               int programmaticSliderDepth,
                                               bool receiptMatchesAsyncTarget )
{
    return !inSetSliders
        && programmaticSliderDepth == 0
        && receiptMatchesAsyncTarget;
}

/*! Persisted QSettings key for the user's Default Look Profile (applied to all
 *  newly opened / ungraded clips that carry no explicit saved flavor). */
inline constexpr const char *kDefaultLookAssistFlavorSettingsKey = "LookAssist/DefaultFlavor";

/*! Normalize a persisted Default Look Profile flavor ID to one of the five known
 *  machine IDs ("classic", "cinematic", "film", "vision50d", "alexa"), falling
 *  back safely to "classic" for empty or unknown values. */
inline QString normalizeDefaultLookAssistFlavor( const QString &rawFlavor )
{
    const QString key = rawFlavor.trimmed().toLower();
    if( key == QLatin1String( "classic" )
     || key == QLatin1String( "cinematic" )
     || key == QLatin1String( "film" )
     || key == QLatin1String( "vision50d" )
     || key == QLatin1String( "alexa" ) )
    {
        return key;
    }
    return QStringLiteral( "classic" );
}

/*! Effective UI flavor selector value when setSliders() loads a receipt:
 *  - If MLVAPP_LOOK_ASSIST_FLAVOR env override is active, return empty so the
 *    environment override always wins (preserves automated smoke tests).
 *  - Explicit normalized flavor from the receipt wins next (preserves clip's
 *    saved flavor).
 *  - A previously graded receipt (lookAssistBaselineValid == true) whose
 *    lookAssistFlavor is empty (e.g. a Classic receipt that omitted the XML
 *    element) selects "classic" so it never inherits another clip's flavor or
 *    the user's new default.
 *  - A fresh / ungraded receipt (baselineValid == false, empty flavor) selects
 *    the normalized user-configured defaultFlavor (falling back safely to
 *    "classic" for empty or unknown persisted values). */
inline QString effectiveSelectorFlavorForLoadedReceipt( const QString &normalizedReceiptFlavor,
                                                        bool baselineValid,
                                                        bool hasEnvOverride,
                                                        const QString &defaultFlavor )
{
    if( hasEnvOverride )
    {
        return QString();
    }
    if( !normalizedReceiptFlavor.isEmpty() )
    {
        return normalizedReceiptFlavor;
    }
    if( baselineValid )
    {
        return QStringLiteral( "classic" );
    }
    return normalizeDefaultLookAssistFlavor( defaultFlavor );
}

/*! Legacy 3-argument overload kept for existing callers/tests without an
 *  explicit default flavor preference: leaves ungraded clips with the current
 *  UI selector (empty return). */
inline QString effectiveSelectorFlavorForLoadedReceipt( const QString &normalizedReceiptFlavor,
                                                        bool baselineValid,
                                                        bool hasEnvOverride )
{
    if( hasEnvOverride )
    {
        return QString();
    }
    if( !normalizedReceiptFlavor.isEmpty() )
    {
        return normalizedReceiptFlavor;
    }
    if( baselineValid )
    {
        return QStringLiteral( "classic" );
    }
    return QString();
}

/*! Fallback flavor to pass to LookAssistFlavorOutcome::receiptValue() when
 *  setReceipt() saves live UI state into an outgoing receipt:
 *  - When Look Assist is OFF: preserve an already-explicit non-empty receipt
 *    flavor as-is (so an env override never overwrites a clip's explicit
 *    choice), keep an untouched ungraded clip empty ("") so it continues
 *    tracking the global Default Look Profile, and only fall back to
 *    selectedFlavorName when baselineValid/gradeLanded is true.
 *  - When Look Assist is ON: persist selectedFlavorName (subject to
 *    LookAssistFlavorOutcome::receiptValue for landed grade / safety fallback). */
inline QString flavorToPersistInReceipt( const QString &existingReceiptFlavor,
                                         bool lookAssistEnabled,
                                         bool baselineValid,
                                         bool gradeLanded,
                                         const QString &selectedFlavorName )
{
    if( !lookAssistEnabled )
    {
        const QString trimmedExisting = existingReceiptFlavor.trimmed();
        if( !trimmedExisting.isEmpty() )
        {
            return trimmedExisting.toLower();
        }
        if( baselineValid || gradeLanded )
        {
            return selectedFlavorName;
        }
        return QString();
    }
    return selectedFlavorName;
}

/*! True when writeXmlElementsToFile() should emit <lookAssistFlavor>:
 *  - Empty flavor (ungraded clip tracking the global default) is omitted.
 *  - Graded Classic (flavor == "classic" && baselineValid == true) is omitted
 *    so graded Classic receipts remain byte-identical to master (and reload as
 *    Classic via baselineValid == true).
 *  - Non-Classic flavors AND explicit Classic on an ungraded clip
 *    (flavor == "classic" && baselineValid == false) are written so an explicit
 *    Classic choice is preserved across save/reopen when the global default is
 *    non-Classic. */
inline bool shouldWriteLookAssistFlavorElement( const QString &receiptFlavor,
                                                bool baselineValid )
{
    return !receiptFlavor.isEmpty()
        && ( receiptFlavor != QLatin1String( "classic" )
          || !baselineValid );
}

/*! Resolve a source receipt's effective flavor when copying/pasting onto
 *  another receipt or the clipboard. A legacy graded Classic receipt carries an
 *  empty lookAssistFlavor with baselineValid/gradeLanded == true; cross-clip
 *  paste intentionally drops clip-local baselineValid, so resolve that implicit
 *  Classic to "classic" so pasting onto an ungraded target never switches to
 *  the user's global default look profile. An ungraded source with no explicit
 *  flavor remains empty. */
inline QString flavorForReceiptCopy( const QString &sourceFlavor,
                                     bool sourceBaselineValid,
                                     bool sourceGradeLanded )
{
    if( !sourceFlavor.trimmed().isEmpty() )
    {
        return sourceFlavor;
    }
    if( sourceBaselineValid || sourceGradeLanded )
    {
        return QStringLiteral( "classic" );
    }
    return QString();
}

/*! True when changing the global Default Look Profile should immediately sync
 *  comboBoxLookAssistFlavor (under QSignalBlocker) for an already-open clip:
 *  only when no env override is active and the clip is untouched and ungraded
 *  with Look Assist OFF (empty receipt flavor, baselineValid == false,
 *  gradeLanded == false). */
inline bool shouldSyncComboToNewDefaultFlavor( const QString &existingReceiptFlavor,
                                               bool lookAssistEnabled,
                                               bool baselineValid,
                                               bool gradeLanded,
                                               bool hasEnvOverride )
{
    return !hasEnvOverride
        && existingReceiptFlavor.trimmed().isEmpty()
        && !lookAssistEnabled
        && !baselineValid
        && !gradeLanded;
}

/*! Resolve the clip receipt's flavor after the user explicitly activates an
 *  item in comboBoxLookAssistFlavor (QComboBox::activated, which fires even
 *  when re-picking the already-displayed inherited default flavor). Pins an
 *  inherited empty flavor to selectedFlavorName while leaving an already-set
 *  flavor untouched (changed indexes are handled by currentIndexChanged). */
inline QString flavorAfterUserActivation( const QString &existingReceiptFlavor,
                                          const QString &selectedFlavorName )
{
    if( existingReceiptFlavor.trimmed().isEmpty() )
    {
        return selectedFlavorName;
    }
    return existingReceiptFlavor;
}

/*! True when replaceReceipt() should copy clip-local Look Assist baseline
 *  fields (baselineValid and all baseline* camera/slider fields). Cross-clip
 *  paste onto another clip copies only lookAssistEnabled and lookAssistFlavor,
 *  preserving the destination clip's own baseline. */
inline bool shouldCopyClipLocalBaselineOnPaste( const void *targetReceipt,
                                                const void *sourceReceipt,
                                                const void *clipboardReceipt )
{
    return targetReceipt == sourceReceipt
        || ( clipboardReceipt != nullptr && targetReceipt == clipboardReceipt );
}

/*! RAII depth counter marking programmatic Look Assist / initialization slider
 *  updates so valueChanged slots do not mistake internal writes for user edits. */
struct ProgrammaticSliderScope
{
    int &depth;
    explicit ProgrammaticSliderScope( int &d ) : depth( d ) { ++depth; }
    ~ProgrammaticSliderScope() { --depth; }
};

} // namespace look_assist_lifecycle

#endif // LOOKASSISTLIFECYCLEPOLICY_H
