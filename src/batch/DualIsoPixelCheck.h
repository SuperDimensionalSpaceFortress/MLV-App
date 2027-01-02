#ifndef DUALISOPIXELCHECK_H
#define DUALISOPIXELCHECK_H

/* AUTO-DISO-PIXEL-RESCUE-1: some clips hold Dual ISO rows although the header has no Dual ISO block, or says mode 0. This
 * is the ONE decision per clip, made when the receipt is applied: a found clip gets the forced Dual ISO mode in its
 * RECEIPT (the state "Force On" gives), so the renderer, the caches, the exports and Look Assist all read the same mode.
 *
 * Shared by the GUI (MainWindow::setSliders), batch (ReceiptApplier::applyToMlv) and the session thumbnails. The user's
 * own choice wins: the receipt field dualIsoPixelCheck says whether the clip was asked, and a clip whose receipt holds an
 * answer is not asked again. A thumbnail asks on its own copy of the receipt, so the full open still asks for itself. */

#include <vector>

#include <QString>

#include "RawLevelsValidator.h"
#include "../mlv/llrawproc/dualiso_detect.h"

class ReceiptSettings;

namespace dualisopixels
{

/* The receipt field dualIsoPixelCheck. */
enum Check
{
    NotAsked = 0,
    Decided = 1,   /* asked and not found, or the user or a receipt decided */
    Found = 2      /* asked and found; the mode in the receipt may since be the user's */
};

/* A clip is found on this many YES frames and no NO frame. Three of the five sampled frames, so a passage that covers one or
 * two of them does not decide. Only the sampled frames are looked at. */
constexpr int kFramesForFound = 3;
/* Clips of 2 to 4 frames: every frame says YES, and there are at least this many. */
constexpr int kFramesForFoundShort = 2;

enum class Decision
{
    Incomplete = 0,   /* a read failed or the budget ran out: ask again on the next open */
    NotFound = 1,
    Found = 2
};

struct Result
{
    Decision decision = Decision::Incomplete;
    int framesRequested = 0;
    std::vector<llrpDualIsoPixelAnswer_t> answers;   /* one per frame read, in the order read */
    QString reason;                                  /* why it is incomplete: "read", "budget" or "error" */
    double ms = 0.0;
};

/* The pure core: no clip, no receipt. Reads rawlevels::sampleFrames of the clip and stops at the first NO, so an ordinary
 * clip normally costs one frame read. No read starts once rawlevels::kBudgetMs is spent; a read that blocks is not cut
 * short, but a frame that comes after the budget is not looked at, and an answer that comes after it decides nothing. The budget counts from the first reading of `clock`.
 * input.headerBlack / headerWhite are the levels to judge by. */
Result checkFrames( const rawlevels::Input &input, const rawlevels::FrameReader &reader,
                    const rawlevels::Clock &clock = rawlevels::Clock() );

struct Resolution
{
    bool asked = false;   /* false: nothing was read and nothing changed */
    bool validationOff = false;   /* not asked, only because the RAW levels validation is off: worth a log line */
    bool framesNotRead = false;   /* not asked, only because this would be the first read of the frames: worth one too */
    int checkBefore = 0;
    int checkAfter = 0;
    Result result;        /* valid when asked */
};

/* MLVAPP_NO_DUAL_ISO_PIXEL_CHECK=1: no clip is asked and the field stays as it is ("0" and unset mean off, as for
 * MLVAPP_NO_RAW_LEVELS_VALIDATE). */
bool disabledByEnvironment();

/* Asks the clip only when the field is NotAsked, the receipt's Dual ISO is off, raw fixes are on and the header does not
 * already make the clip Dual ISO. Call it after receiptSanitizeClipLocalDualIsoState and then the RAW levels step, and before
 * dualIsoForced is resolved: an old receipt of a marked clip holds a mode that only the sanitizer takes back.
 *   found      -> dualIso 1, dualIsoForced DISO_FORCED, not auto corrected, pattern 0, EV 1, black delta -1, field Found
 *   not found  -> field Decided, nothing else
 *   incomplete -> nothing (also for a Fast Open preview, which has one frame)
 * rawLevels is the policy that the RAW levels step got. Off, or a receipt that the step marked SourceValidationOff, means that the
 * user wants no frame read on open: this check then reads none either, and the field stays NotAsked.
 * mayReadFirst: the editor asks on its GUI thread and gives rawlevels::Resolution::payloadsRead here, so it only reads frames whose
 * bytes the RAW levels step just read. A receipt with the levels pinned to the header has no such read; its clip stays NotAsked in the
 * editor (DISO-PIXEL-CHECK-READ-OFF-GUI-THREAD-1 is the card for a read on a worker). The thumbnail worker gives the same, although it
 * may read, so an icon never shows a mode that the editor does not open. Batch reads in any case.
 * No row pattern is stored here: some clips move it by one row per frame, and llrawproc finds it for every frame. A pattern in the receipt
 * of a found clip is one that the user picked; setSliders and applyToMlv both start with savedPatternToStartWith.
 *
 * The answer belongs to the receipt, like every other setting in it: a file replaced at the same path, or a found receipt
 * applied to another clip, is not asked again.
 * A rendered batch export decides BEFORE this whether a frame that cannot be merged stops it (requireForcedHq in
 * BatchRunner). A clip that this export itself finds therefore exports such a frame unmerged, as a clip with a Dual ISO
 * header does. A receipt that already holds the forced mode stops there, also when an earlier find put it in. */
Resolution resolveReceiptDualIso( ReceiptSettings *receipt, mlvObject_t *mlvObject, const rawlevels::Policy &rawLevels,
                                  const rawlevels::FrameReader &reader = rawlevels::FrameReader(),
                                  const rawlevels::Clock &clock = rawlevels::Clock(), bool mayReadFirst = true );

/* The pattern (llrawproc's diso_pattern, the same number as in the receipt) that a clip opens with, from its receipt. A found clip opens
 * with the pattern of its receipt, 1 to 5: no frame writes one there (keepHeldMatch), so the user picked it. A clip without a Dual ISO
 * header whose receipt is "auto corrected" (Force On by the user) keeps only a 5, "Auto Detect Every Frame": a 1 to 4 can be the pattern of
 * the frame that was shown, and batch keeps the 5 there too. Everything else is 0, automatic. The editor opens a clip with a Dual ISO
 * header at automatic, as on master. The Preview mode replaces a 5 with the pattern of the first frame it merges, also as on master. */
int savedPatternToStartWith( int check, int forced, int autoCorrected, int receiptPattern );

/* The match that a forced clip is merged with. evSlider is in slider units (1 = automatic, else EV * 200), blackDelta -1 is automatic, and
 * pattern is llrawproc's diso_pattern (0 = found for every frame). */
struct ForcedMatch
{
    int pattern = 0;
    int evSlider = 1;
    int blackDelta = -1;
    double ev() const { return evSlider == 1 ? 1.0 : evSlider / 200.0; }
    bool operator==( const ForcedMatch &o ) const
    { return pattern == o.pattern && evSlider == o.evSlider && blackDelta == o.blackDelta; }
};

/* The ONE answer to "which match does this receipt give". applyToMlv, the seed of the isolated reads, the --resume record, the comparison of
 * a thumbnail and setSliders (for a found clip) all take it from here.
 *   not auto corrected: EV 1 or -1200..-100 together with black delta -1..100 count as they are; anything else (the 0 and 0 that the
 *                       controls leave behind) is automatic, as on master.
 *   auto corrected:     both values as they are. EV 0 is a value there, and no merge works with it.
 *   pattern:            of a receipt that is not auto corrected, savedPatternToStartWith; else as it is. So a found clip has the pattern of
 *                       its receipt in both cases. */
ForcedMatch forcedMatchOf( ReceiptSettings &receipt );

/* A found clip keeps the user's own EV, black delta and pattern in its receipt: they get there when the user makes the choice, and only
 * then. The controls show the match of the frame on screen, so they are never read back into it. For every other clip, also one that the
 * user forced, the controls are saved, as on master. */
bool holdsOwnMatch( ReceiptSettings &receipt );

/* `receipt` was `before` until it was filled from the controls: a found clip gets its own match back. */
void keepHeldMatch( ReceiptSettings *receipt, ReceiptSettings &before );

enum class MatchEdit { Ev, BlackDelta, Pattern, MatchAgain };

/* The user edited the match of a found clip. An EV or a black delta is held together with the other value of `shown`, the match that the
 * decoder has at this moment: once a frame was matched the decoder keeps that other value, so an export has to use it too. Another pattern
 * and the match buttons start the match again, as they do in the decoder. False: not a found clip, nothing was held. */
bool holdMatchEdit( ReceiptSettings *receipt, MatchEdit edit, int value, const ForcedMatch &shown );

/* The match that the decoder has: llrawproc's diso_ev_correction and diso_black_delta. */
ForcedMatch matchOfDecoder( double evCorrection, int blackDelta );

/* The field after the user clicked a Dual ISO button. A find stays a find whatever mode is chosen, the mode
 * itself says Off: after Off and On again the receipt still opens in mode 1 before a frame was merged, and the match that the user chose
 * is still held. Everything else is Decided. The clip is not asked again either way. */
int checkAfterUserChoice( int check );

/* The field of a clip after the Dual ISO box was pasted onto it. A find on the clip itself stays one, as after a click: an Off pasted over
 * it is a mode like any other. A find pasted with its mode stays one too. A copy to the clipboard has no clip as its target: give
 * NotAsked for it, or the find of the clip that was copied before would go along. */
int checkAfterPaste( int targetCheck, int sourceCheck );

/* After the whole Dual ISO box was pasted. The box of a clip with a Dual ISO header brings DISO_VALID along. On a found clip the sanitizer
 * takes that back to DISO_INVALID and Off, the clip is not asked again, and On would merge nothing. So a found clip stays forced and
 * matches itself; the pasted mode, and a pasted "Auto Detect Every Frame", stay. A pattern of 1 to 4 stays only when the source is a found
 * clip too (sourceCheck): in the box of any other clip it can be the pattern of the frame that was shown there. */
void keepFindAfterPaste( ReceiptSettings *target, int sourceCheck );

/* True when the picture of a finished thumbnail job may still be shown. `started` is the receipt that the job got, `made` the one its
 * picture was made with, `now` the receipt that the clip has at this moment. The picture stays when the Dual ISO settings did not
 * change since the start, or when they are the very ones it was made with: opening the clip meanwhile writes the same answer into its
 * receipt. Anything else is a choice that was made meanwhile (a click, a paste), and the picture is thrown away. The raw fix switch counts
 * too, because it decides whether the clip is asked. So is the merged picture of a job that found the clip, when the editor shows the clip
 * unmerged: it has opened it since and left it unasked, or it will not ask on the first open, because the RAW levels validation is off now
 * (validationOn), or the RAW levels of the receipt changed since the start. */
bool thumbnailStillFits( ReceiptSettings &started, ReceiptSettings &made, ReceiptSettings &now, bool validationOn );

/* A DEFAULT receipt is a template: the check goes back to NotAsked, and a mode that was FOUND on the clip the template was
 * saved from goes back to a new receipt's, so the next clip is asked for itself. That holds for a template with Dual ISO off
 * too: an Off the user clicked and an Off the check left are the same values in the file. Off on the clip itself stays off;
 * MLVAPP_NO_DUAL_ISO_PIXEL_CHECK=1 is the way to ask no clip at all. */
void clearForDefaultReceipt( ReceiptSettings *receipt );

/* The GUI's wait before a frame read: the renderer shares the file handles of the clip. True when the renderer is idle (or there
 * is none) with budget left. isIdleNoWait() reads a held renderer mutex as busy; isIdle() would wait for that mutex, past the
 * budget. pause() sleeps 1 ms. elapsedMs is the clock that checkFrames gets, and its first reading is 0: with a second clock that
 * started earlier the wait gives up while checkFrames still sees budget, and the log blames the read. */
template<class RenderThread, class ElapsedMs, class Pause>
bool waitForIdleRenderer( RenderThread *thread, ElapsedMs elapsedMs, Pause pause )
{
    while( thread && !thread->isIdleNoWait() && elapsedMs() < rawlevels::kBudgetMs ) pause();
    return elapsedMs() < rawlevels::kBudgetMs;
}

/* The one log line's fields, for the GUI log and the batch log. */
QString formatFields( const Resolution &resolution );

}

#endif // DUALISOPIXELCHECK_H
