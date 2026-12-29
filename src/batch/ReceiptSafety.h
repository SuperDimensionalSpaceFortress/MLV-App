#ifndef RECEIPTSAFETY_H
#define RECEIPTSAFETY_H

#include "../../platform/qt/ReceiptSettings.h"
#include "../../src/mlv_include.h"

/* Receipts can be copied, imported, or used as defaults across unrelated
 * clips. Dual ISO correction fields are clip-local; carrying them across
 * clips can make the recon lock onto the wrong row pattern and corrupt both
 * GUI playback and exports. Keep creative receipt settings, but force the
 * technical Dual ISO detection state back to clip-local auto correction. */
static inline bool receiptSanitizeClipLocalDualIsoState( ReceiptSettings *receipt,
                                                         mlvObject_t *mlvObject )
{
    if( !receipt || !mlvObject || !mlvObject->llrawproc ) return false;

    bool changed = false;
    const int detectedValidity = llrpGetDualIsoValidity( mlvObject );

    if( detectedValidity == DISO_VALID )
    {
        if( receipt->dualIsoForced() != DISO_VALID )
        {
            receipt->setDualIsoForced( DISO_VALID );
            changed = true;
        }

        if( receipt->dualIso() != DISO_20BIT && receipt->dualIso() != DISO_FAST )
        {
            receipt->setDualIso( DISO_20BIT );
            changed = true;
        }

        if( receipt->dualIsoAutoCorrected() != 0 )
        {
            receipt->setDualIsoAutoCorrected( 0 );
            changed = true;
        }
        if( receipt->dualIsoPattern() != 0 )
        {
            receipt->setDualIsoPattern( 0 );
            changed = true;
        }
        if( receipt->dualIsoEvCorrection() != 1 )
        {
            receipt->setDualIsoEvCorrection( 1 );
            changed = true;
        }
        if( receipt->dualIsoBlackDelta() != -1 )
        {
            receipt->setDualIsoBlackDelta( -1 );
            changed = true;
        }
        if( receipt->dualIsoWhite() != 0 )
        {
            receipt->setDualIsoWhite( 0 );
            changed = true;
        }
        if( receipt->dualIsoBlack() != 0 )
        {
            receipt->setDualIsoBlack( 0 );
            changed = true;
        }

        const int originalBlack = getMlvOriginalBlackLevel( mlvObject );
        const int originalWhite = getMlvOriginalWhiteLevel( mlvObject );
        const int originalRawBlackSlider = originalBlack * 10;
        /* RAW-LEVELS-AUTO-DETECT-1: levels with a provenance (1 auto, 2 user, 3 header pinned, 4 pasted; see
         * rawlevels::Source) were decided for THIS clip and are kept; legacy (0) and validation-off (5) receipts are
         * reset to the header as before. */
        const int levelsSource = receipt->rawLevelsSource();
        const bool levelsOwned = levelsSource >= 1 && levelsSource <= 4;
        if( !levelsOwned
         && originalBlack > 0
         && receipt->rawBlack() != -1
         && receipt->rawBlack() != originalRawBlackSlider )
        {
            receipt->setRawBlack( originalRawBlackSlider );
            changed = true;
        }
        if( !levelsOwned
         && originalWhite > 0
         && receipt->rawWhite() != -1
         && receipt->rawWhite() != originalWhite )
        {
            receipt->setRawWhite( originalWhite );
            changed = true;
        }
    }
    else if( detectedValidity == DISO_INVALID
          && receipt->dualIsoForced() == DISO_VALID )
    {
        receipt->setDualIsoForced( DISO_INVALID );
        receipt->setDualIso( DISO_OFF );
        receipt->setDualIsoAutoCorrected( 0 );
        receipt->setDualIsoPattern( 0 );
        receipt->setDualIsoEvCorrection( 0 );
        receipt->setDualIsoBlackDelta( 0 );
        receipt->setDualIsoWhite( 0 );
        receipt->setDualIsoBlack( 0 );
        changed = true;
    }

    return changed;
}

/* True when the clip reports DISO_VALID with a usable (distinct) ISO pair.
 * An equal ISO pair (e.g. EXPO 800 / DISO 800) reports DISO_VALID in
 * llrawproc.c:9538 but cannot drive metadata-based reconstruction. */
static inline bool receiptHasUsableDetectedDualIsoPair( mlvObject_t *mlvObject )
{
    if( !mlvObject || !mlvObject->llrawproc ) return false;
    return llrpGetDualIsoValidity( mlvObject ) == DISO_VALID
        && mlvObject->llrawproc->diso1 >= 100
        && mlvObject->llrawproc->diso2 >= 100
        && mlvObject->llrawproc->diso1 != mlvObject->llrawproc->diso2;
}

/* Batch rendered video only, after applyToMlv. A receipt with no calibration
 * tags inherits the two UI auto sentinels. Toggling the correction sign twice
 * leaves EV at zero. Forced clips have no usable ISO pair, so resolve auto
 * fields from the frame histogram and preserve explicit, usable slider values. */
static inline bool receiptPrepareForcedHqRender( ReceiptSettings *receipt, mlvObject_t *video )
{
    if( !receipt || !video || !video->llrawproc ) return false;
    llrawprocObject_t *raw = video->llrawproc;
    if( !raw->fix_raw || raw->diso_validity != DISO_FORCED || raw->dual_iso != DISO_20BIT )
        return false;

    const int ev = receipt->dualIsoEvCorrection();
    const int black = receipt->dualIsoBlackDelta();
    /* The full reconstruction accepts 0.5 through 6 stops. Zero black is valid. */
    if( ev != 1 && ( ev > -100 || ev < -1200 ) ) return false;
    if( black < -1 || black > 100 ) return false;
    raw->diso_auto_correction = -2;
    raw->diso_ev_correction = ev == 1 ? 1.0 : ev / 200.0;
    raw->diso_black_delta = black;
    return true;
}

enum ForcedHqFrameAction
{
    FORCED_HQ_FRAME_OK = 0,
    FORCED_HQ_FRAME_WARN_UNREADABLE = 1,
    FORCED_HQ_FRAME_STOP = 2
};

/* After getMlvProcessedFrame16 on a forced-HQ frame: a known-bad (placeholder,
 * truncated, or corrupt) frame never reaches llrawproc, so its outcome stays
 * UNKNOWN. Retain master behavior (write the frame with a warning) instead of
 * deleting the whole render. Any real merge failure or healthy-frame UNKNOWN
 * still stops before encoding. */
static inline ForcedHqFrameAction receiptClassifyForcedHqFrameOutcome( int outcome,
                                                                       int frameIsKnownBad )
{
    if( outcome == LLRP_DUAL_ISO_OUTCOME_APPLIED )
        return FORCED_HQ_FRAME_OK;
    if( outcome == LLRP_DUAL_ISO_OUTCOME_UNKNOWN && frameIsKnownBad )
        return FORCED_HQ_FRAME_WARN_UNREADABLE;
    return FORCED_HQ_FRAME_STOP;
}

// Keep normal frame submission policy, including known-bad placeholders.
// Forced HQ reconstruction failures are handled independently above.
static inline bool receiptRejectDecodeEvidence( bool evidenceMode, bool decodeFailed, bool placeholder )
{
    return evidenceMode && ( decodeFailed || placeholder );
}

#endif // RECEIPTSAFETY_H
