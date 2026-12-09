#ifndef LOOKASSISTLIFECYCLEPOLICY_H
#define LOOKASSISTLIFECYCLEPOLICY_H

#include <QString>

namespace look_assist_lifecycle
{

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

/*! Effective UI flavor selector value when setSliders() loads a receipt:
 *  - Explicit normalized flavor from the receipt always wins.
 *  - A previously graded receipt (lookAssistBaselineValid == true) whose
 *    lookAssistFlavor is empty (e.g. a Classic receipt that omitted the XML
 *    element) selects "classic" when no environment override is active so it
 *    never inherits another clip's Film/Alexa combo state.
 *  - A fresh ungraded receipt (including legacy ungraded Default Receipts with
 *    baselineValid == false) keeps the user's current UI selector / env override. */
inline QString effectiveSelectorFlavorForLoadedReceipt( const QString &normalizedReceiptFlavor,
                                                        bool baselineValid,
                                                        bool hasEnvOverride )
{
    if( !normalizedReceiptFlavor.isEmpty() )
    {
        return normalizedReceiptFlavor;
    }
    if( baselineValid && !hasEnvOverride )
    {
        return QStringLiteral( "classic" );
    }
    return QString();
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
