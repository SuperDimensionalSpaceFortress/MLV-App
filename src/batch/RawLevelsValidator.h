#ifndef RAWLEVELSVALIDATOR_H
#define RAWLEVELSVALIDATOR_H

/* RAW-LEVELS-AUTO-DETECT-1: the ONE validate-and-fix step for an MLV clip's RAW black / white levels, shared by the GUI
 * (MainWindow::setSliders) and batch (ReceiptApplier::applyToMlv). Some cameras write wrong levels into the RAWI header
 * (field: 5D3 LJ92 Dual ISO, header 2174/16200 on data whose black is 2048 and whose highlights clip near 6000). The
 * validator measures the levels from the pre-llrawproc raw data (getMlvRawFrameUint16Uncached and nothing else), and the
 * resolver writes the result into the RECEIPT with its provenance; the MLV file is never rewritten.
 *
 * Black: the histogram low tail (MLV frames carry no optical-black area for MLV App) checked against the camera's
 * canonical black. White: a clipping edge (a dense spike with nothing above it) on at least two Bayer sites and in at
 * least two sampled frames. Anything unproven ABSTAINS and keeps the header value. The white is written as it is in the
 * file (pre-expansion), never as a dng_white_level value. */

#include <cstdint>
#include <functional>
#include <vector>

#include <QString>

#include "../../src/mlv_include.h"

class ReceiptSettings;

namespace rawlevels
{

/* Bumped whenever the measurement changes: an auto result stamped with another version is re-measured. */
constexpr int kValidatorVersion = 1;
/* rawLevelsValidatorVersion == -1: an explicit Auto-fix was requested for a clip that was not loaded; its next open
 * re-measures with forceRemeasure semantics (adversary A11). */
constexpr int kForcePendingVersion = -1;
constexpr double kBudgetMs = 2000.0;

enum Source
{
    SourceLegacy = 0,        /* unknown (an old receipt, or never resolved) */
    SourceAuto = 1,          /* the validator's result */
    SourceUser = 2,          /* hand-set by a real slider action or the numeric entry */
    SourceHeaderPinned = 3,  /* reverted to the header (double-click or "Revert RAW levels to header") */
    SourcePasted = 4,        /* pasted from another clip with the RAW black/white checkboxes */
    SourceValidationOff = 5  /* validation was off when the clip was resolved; batch obeys it too */
};

enum class Decision
{
    Abstain = 0,
    Agrees = 1,
    Corrected = 2
};

struct Input
{
    int headerBlack = 0;
    int headerWhite = 0;
    int bpp = 14;
    uint32_t cameraModel = 0;
    bool isLj92 = false;
    uint32_t frameCount = 0;
    int width = 0;
    int height = 0;
};

struct Verdict
{
    Decision black = Decision::Abstain;
    Decision white = Decision::Abstain;
    int measuredBlack = -1;   /* the measured canonical black when it was checked, else -1 */
    int measuredWhite = -1;   /* the clipping edge when one was found, else -1 */
    QString blackReason;      /* empty unless ABSTAIN */
    QString whiteReason;
    int framesRequested = 0;
    int framesUsed = 0;
    double ms = 0.0;
    /* The levels this verdict asks for: the measured value when CORRECTED, the header otherwise. */
    int blackToApply = 0;
    int whiteToApply = 0;
};

/* Reads one frame's pre-llrawproc raw pixels (width * height uint16, bpp-bit values) into buf; false = unreadable. */
using FrameReader = std::function<bool( uint32_t frame, uint16_t *buf )>;
/* Milliseconds from any fixed origin. */
using Clock = std::function<double()>;
/* GUI-CLIP-LOAD-IO-OFF-THREAD-1: the clip key the resolver records and compares (clipKey( mlvObject ) when empty). Called
 * where the resolver needs the key before a measurement (or a stamp check) and once more after the measurement. */
using KeyProvider = std::function<QString()>;

/* 16 / 4 / 1 for 10 / 12 / 14-bit, 1 otherwise. */
int levelScale( int bpp );
/* 2048 / s, or 1792 / s for 0x80000218 and 0x80000261 (moved out of autoCorrectRawBlackLevel and its headless twin). */
int canonicalBlack( uint32_t cameraModel, int bpp );
/* Unique round( f * ( n - 1 ) ) for f in { 0.10, 0.30, 0.50, 0.70, 0.90 }; all frames when n < 5. */
std::vector<uint32_t> sampleFrames( uint32_t frameCount );

/* The pure core: no clip, no receipt. */
Verdict validate( const Input &input, const FrameReader &reader, const Clock &clock = Clock() );

const char *decisionName( Decision decision );
/* The short verdict text kept in the receipt: "b=<decision>[:reason] w=<decision>[:reason]". */
QString verdictText( const Verdict &verdict );

struct Policy
{
    bool enabled = true;          /* "Validate RAW levels on import" / batch without --no-raw-levels-validate */
    bool forceRemeasure = false;  /* the explicit "Auto-fix RAW levels" action: overrides user / pinned / off */
    /* The GUI that queued an Auto-fix (version kForcePendingVersion) honours it even with "Validate on import" off; a batch
     * run with --no-raw-levels-validate does not (r1 pass 2 A12). */
    bool honourQueuedWhenDisabled = false;
    /* GUI-CLIP-LOAD-IO-OFF-THREAD-1 r5: the GUI's bounded check of the clip's files got no answer, so a key or frame read
     * would block the GUI thread on the same share. Every branch that would read (a measurement or a stamp check) is
     * deferred, writing nothing: the saved levels, source, stamp and a queued Auto-fix stay for the next open. Batch never
     * sets it. */
    bool deferClipIo = false;
};

/* The ONE policy builder: the GUI (QSettings rawLevelsValidateOnImport) and batch (BatchContext::rawLevelsValidate, i.e.
 * no --no-raw-levels-validate) both build their policy here. */
inline Policy importPolicy( bool enabled, bool forceRemeasure = false )
{
    Policy policy;
    policy.enabled = enabled;
    policy.forceRemeasure = forceRemeasure;
    return policy;
}

struct Resolution
{
    QString action;               /* what the precedence table did (see resolveReceiptRawLevels) */
    bool measured = false;        /* the reader was used */
    bool levelsChanged = false;
    int sourceBefore = 0;
    int sourceAfter = 0;
    int headerBlack = -1;
    int headerWhite = -1;
    int beforeBlackX10 = -1;      /* the receipt's rawBlack on entry (x10, -1 = header) */
    int beforeWhite = -1;
    int appliedBlackX10 = -1;     /* the receipt's rawBlack on exit */
    int appliedWhite = -1;
    Verdict verdict;              /* valid when measured */
    QString verdictText;          /* the receipt's stored verdict on exit */
    int measuredBlack = -1;       /* the receipt's stored measurement on exit */
    int measuredWhite = -1;
    uint32_t rawiBlocks = 0;
    int rawiFirstBlack = -1;
    int rawiFirstWhite = -1;
    int rawiLastBlack = -1;
    int rawiLastWhite = -1;
};

/* The default reader: getMlvRawFrameUint16Uncached (pre-llrawproc unpack) on mlvObject. */
FrameReader defaultReader( mlvObject_t *mlvObject );
/* The validator's input for an opened clip (header = the levels frozen at open, getMlvOriginal*Level). */
Input inputForClip( mlvObject_t *mlvObject );
/* False for sources the validator does not apply to (no RAW MLV: DNG folders, MCRAW, unsupported bit depth). */
bool clipIsValidatable( mlvObject_t *mlvObject );
/* The clip identity a reusable stamp must match: "<file name>|<frames>|<w>x<h>" (adversary A7: a receipt carried to
 * another clip with the same header is re-measured; a Fast Open view with fewer frames is too). */
QString clipKey( mlvObject_t *mlvObject );
/* GUI-CLIP-LOAD-IO-OFF-THREAD-1 r6 (adversary 22a419ce A11): the same key, asking cancelled (empty = never) before every
 * chunk query and every sampled payload read. A cancelled key is incomplete (its payload part reads "|h!"): the caller
 * that cancelled it discards it. */
QString clipKey( mlvObject_t *mlvObject, const std::function<bool()> &cancelled );
/* r17 (adversary 25011b28 A11): how many clip keys were computed since the last reset (each one reads the sampled payload
 * extents of a clip on disk); tests prove the validation opt-out reads none. */
int clipKeyCountForTesting();
void resetClipKeyCountForTesting();
/* True when the verdict covers the clip's sampled frames (no read failure, no budget abstain, >= 2 frames): only then is
 * the stamp reusable (adversary A4 / A8). */
bool verdictIsComplete( const Verdict &verdict, uint32_t frameCount );

/* Applies the precedence table and writes rawBlack (x10) / rawWhite plus provenance into the receipt:
 *   forceRemeasure          -> measure; CORRECTED -> measured, else header; source 1 (0 when nothing was decided)
 *   2 user                  -> keep the levels; measure (once per stamp) and record the disagreement only
 *   3 header pinned         -> header
 *   1 auto, same stamp      -> reuse without measuring
 *   1 auto, changed stamp   -> re-measure (enabled) / keep (disabled)
 *   4 pasted                -> measure once per pasted CLAIM, judged against the PASTED pair (r12): parts the data
 *                              contradicts are corrected (source 1 when the pair is then the verdict's), else the pasted
 *                              values stay. r15 (sol r14 B4): a stamp judged for another claim is not reused.
 *   0 legacy == header / -1 -> validate (source 1); disabled -> source 5, no measurement
 *   (r13: wherever a measurement is applied as auto, a full abstention or an incomplete measurement leaves source 0,
 *    the header pair, so Look Assist keeps fork/master's correction; see levelsOwnership)
 *   0 legacy != header      -> the pair is kept and measured once per stamp for the record, but it stays source 0
 *                              (r15, fable r14 B2): a pair with no provenance (every GUI receipt carries both levels,
 *                              from whatever clip it was saved on) owns nothing, so Look Assist re-derives both levels
 *                              from this clip as fork/master does; with Look Assist off the pair applies, as on master
 *   5 off                   -> keep, no measurement
 * The stamp is (validator version, header black, header white), and it is reused only when THIS process measured it
 * (r12: a receipt-borne measurement claim is never trusted). Updates the Look Assist baseline raw fields when the
 * baseline is valid and the levels changed. reader / clock default to defaultReader / a monotonic clock. */
Resolution resolveReceiptRawLevels( ReceiptSettings *receipt,
                                    mlvObject_t *mlvObject,
                                    const Policy &policy,
                                    const FrameReader &reader = FrameReader(),
                                    const Clock &clock = Clock(),
                                    const KeyProvider &keyProvider = KeyProvider() );

/* r2 (adversary a054d98f A9): a DEFAULT receipt is a template, and RAW levels are clip-local: the levels (-1 = header) and
 * every provenance field go back to a fresh receipt's (source 0 legacy, no stamp), so another clip's hand-set / auto
 * ownership never reaches a new clip or a reset. Used by the GUI's resetReceiptWithDefault and both batch default-receipt
 * routes (--default-receipt and the auto-detected default). */
void clearClipLocalRawLevels( ReceiptSettings *receipt );

/* r13 (fable / opus key3 r12 B1): which of the receipt's levels were DECIDED, per level. Look Assist's raw-level auto fix
 * and its baseline restore leave an owned level alone and treat every other one as fork/master did. A user, header-pinned
 * or pasted pair owns both levels. An auto pair owns only a level its stored verdict decided (agrees / corrected) from a
 * complete measurement: an abstention, or an incomplete measurement (frames / budget / error), decided nothing. Any other
 * source (0 legacy, 5 validation off) owns neither. */
struct LevelsOwnership
{
    bool black = false;
    bool white = false;
};
LevelsOwnership levelsOwnership( ReceiptSettings *receipt );

/* The ONE field string for the GUI log (raw_levels.validate) and the batch log ([BATCH] RAW_LEVELS). */
QString formatRawLevelsFields( const Resolution &resolution );
/* The session-list badge tooltip; empty when there is nothing to say. A correction or a "data suggests" value is shown
 * only for a stamp this process measured (r12). */
QString tooltipText( ReceiptSettings *receipt );
/* (The receipt XML of these fields lives in RawLevelsReceiptXml.h, header-only.) */

}

#endif // RAWLEVELSVALIDATOR_H
