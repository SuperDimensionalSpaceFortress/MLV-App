/*!
 * \file LookLabelPolicy.h
 * \brief LOOK-FULLSCREEN-PARITY-1: the "current look" label. Fullscreen draws it in the bottom-right
 *        corner of the playback surface; windowed shows it in the status bar. Pure (QtCore only), so
 *        console_tests pins it; the pixels are drawn by LookLabelOverlay.h.
 *
 * Owner, 2026-10-15: "Full screen dont bypass the look. I just want text in the bottom right showing
 * current look when in full screen and somewhere on GUI when windowed". The label only names the look;
 * it never changes the grade.
 */

#ifndef LOOKLABELPOLICY_H
#define LOOKLABELPOLICY_H

#include "AutomationSettings.h"
#include "FullscreenControlBarPolicy.h"
#include "../../src/batch/LookAssistAnalysis.h"

#include <QRect>
#include <QSize>
#include <QString>
#include <QVariant>
#include <QtGlobal>
#include <QtMath>

#include <cmath>

namespace look_label
{

/*! \brief LOOK-LABEL-FONT-SETTINGS-1: the "Fullscreen Label Size" preset, a scale of the 1/54 surface height (fontPixels). */
enum class SizePreset { Small = 0, Medium, Large };

/*! \brief The persisted "Show Look Label in Fullscreen" setting. Shown by default.
 *  LOOK-LABEL-FONT-SETTINGS-1: and the label size preset, Medium (today's size) by default. */
namespace Settings
{
    inline constexpr const char * kKeyShowInFullscreen() { return "Playback/ShowLookLabelInFullscreen"; }
    inline constexpr bool kDefaultShowInFullscreen() { return true; }
    inline constexpr const char * kKeyLabelSize() { return "Playback/LookLabelSize"; }
    inline constexpr SizePreset kDefaultLabelSize() { return SizePreset::Medium; }
}

/*! \brief The flavor's name as the user reads it, from its machine spelling (lookAssistFlavorName:
 *  "classic" / "cinematic" / "film"). The Film item's GUI label is "Film grade"; "vision50d" is the
 *  Kodak Vision3 50D flavor (owner-ruled label, 2026-10-15), listed here so its label is right the
 *  day that flavor lands; "alexa" is the ARRI Alexa flavor (owner-ruled label, 2026-11-29,
 *  LOOK-ASSIST-FLAVOR-DISTINCT-1). A spelling this table does not know is shown as it is. */
inline QString flavorDisplayName( const QString &flavorName )
{
    const QString name = flavorName.trimmed().toLower();
    if( name == QLatin1String( "classic" ) ) return QStringLiteral( "Classic" );
    if( name == QLatin1String( "cinematic" ) ) return QStringLiteral( "Cinematic" );
    if( name == QLatin1String( "film" ) ) return QStringLiteral( "Film grade" );
    if( name == QLatin1String( "vision50d" ) ) return QStringLiteral( "Kodak Vision3 50D" );
    if( name == QLatin1String( "alexa" ) ) return QStringLiteral( "ARRI Alexa" );
    return flavorName.trimmed();
}

/*! \brief The label text: "Look: Off" when Look Assist is off, else "Look: <flavor>". */
inline QString text( bool lookAssistEnabled, const QString &flavorName )
{
    if( !lookAssistEnabled ) return QStringLiteral( "Look: Off" );
    const QString display = flavorDisplayName( flavorName );
    return display.isEmpty() ? QStringLiteral( "Look: Off" ) : QStringLiteral( "Look: " ) + display;
}

/*! \brief The label for the look APPLIED, not the one selected (catalogue L-04): after a safety fallback restored
 *  the baseline sliders it reads "Look: Baseline (fallback)", whatever flavor is selected. `appliedFlavorName` is
 *  LookAssistFlavorOutcome::receiptValue (the flavor applied, or the selector's while the analysis is pending). */
inline QString appliedText( bool lookAssistEnabled, const QString &appliedFlavorName, bool safetyFallback )
{
    if( lookAssistEnabled && safetyFallback ) return QStringLiteral( "Look: Baseline (fallback)" );
    return text( lookAssistEnabled, appliedFlavorName );
}

/*! \brief The ONE label derivation (MainWindow::updateLookLabel; every caller -- fullscreen toggle, setSliders, the
 *  switch, the flavor, a landed analysis -- goes through it). It reads the outcome on screen: while an analysis is
 *  pending, the one that last landed, so a re-derivation mid-analysis never names the selected flavor early.
 *  r9 (adversary A1/A2 on e3704ee7): a flavor is named only once an analysis has LANDED on this receipt. With nothing
 *  landed on it -- analysis disabled (MLVAPP_NO_LOOK_ASSIST) or skipped, a clip whose analysis has not landed yet, or a
 *  flavor change, which clears the outcome and restores the baseline -- the baseline sliders are what is on screen, so
 *  the label says "Look: Baseline", never the selected flavor. `selectedFlavorName` is not read here: the selector's
 *  value is the receipt's and the telemetry's fallback (LookAssistFlavorOutcome::receiptValue), not what the screen shows.
 *  r10 (sol + fable + key3 r9 on 2b748fa3): a receipt whose baseline setSliders put back (outcome.showsBaseline) reads
 *  "Look: Baseline" until an analysis lands on it -- the landing itself forgets the mark, so a later landing (async after a
 *  paste, or a safety fallback) is named, and the mark never depends on the de-dupe marker. */
inline QString shownText( bool lookAssistEnabled, const lookassist::LookAssistFlavorOutcome &outcome,
                          const void *receipt, const QString &selectedFlavorName )
{
    Q_UNUSED( selectedFlavorName );
    if( !lookAssistEnabled ) return text( false, QString() );
    if( outcome.showsBaseline( receipt ) ) return QStringLiteral( "Look: Baseline" );
    const lookassist::LookAssistFlavorOutcome onScreen = outcome.shown();
    if( onScreen.fellBack( receipt ) ) return appliedText( true, QString(), true );
    // Empty unless an analysis landed on this receipt and applied a flavor.
    const QString landedFlavor = onScreen.receiptValue( receipt, QString() );
    return landedFlavor.isEmpty() ? QStringLiteral( "Look: Baseline" ) : text( true, landedFlavor );
}

/*! \brief r12 (adversary r11 A1): the session row whose receipt owns the loaded clip, or -1. The active row is not it
 *  while another row's open is pumping events (addFileToSession activates B before B's loader runs, and A is still what
 *  is on screen). `isLoadedRow(row)` answers for one row in [0, rowCount); MainWindow::loadedClipIsRow already separates two
 *  rows of one path by the receipt the open recorded, so the active row winning only breaks a tie nothing recorded.
 *  recordLoadedClipReceipt also uses this to pick the row an open loaded for. */
template <typename IsLoadedRow>
inline int loadedClipOwnerRow( int activeRow, int rowCount, IsLoadedRow isLoadedRow )
{
    if( activeRow >= 0 && activeRow < rowCount && isLoadedRow( activeRow ) ) return activeRow;
    for( int row = 0; row < rowCount; ++row )
        if( isLoadedRow( row ) ) return row;
    return -1;
}

/*! \brief r13 (adversary r13 63319bdb A1): the row an open's record prefers. An opener that applies a known row's receipt next
 *  (showFileInEditor, the export's final reopen) names it; openMlv itself names none (-1) and the active row is the guess. The
 *  active row is not the opener's when a FileOpen delivered in openMlv's event pump opened another row of the same path. */
inline int openRecordRow( int openerRow, int activeRow )
{
    return openerRow >= 0 ? openerRow : activeRow;
}

/*! \brief r14 (sol r13 B1 on cc76ab62): whether setSliders' restore or capture of `restoredReceipt`'s baseline marks it
 *  "Look: Baseline". It keys on the receipt whose state was restored being the one applied to the loaded clip (the opener
 *  records that row first: showFileInEditor, the export's clone and its final reopen), which is the receipt the label reads.
 *  The active row is not read: a FileOpen delivered in showFileInEditor(A)'s event pump can leave a duplicate-path row B active
 *  while A's baseline is restored, and an applied marker already naming A then skips the analysis, so an unmarked restore kept
 *  naming A's old landed flavor over its baseline pixels. A scratch receipt (Reset Sliders' defaults) is never the applied one. */
inline bool restoreMarksBaseline( const void *restoredReceipt, const void *appliedReceipt, const void *activeReceipt )
{
    Q_UNUSED( activeReceipt );
    return restoredReceipt != nullptr && restoredReceipt == appliedReceipt;
}

/*! \brief r16 (adversary r16 39d1a995 A1): whether setSliders' receipt becomes the key the label reads. Attached sliders grade
 *  the loaded clip, so the ACTIVE row's receipt applied to them is what is on screen even while another row owns the clip: in
 *  addFileToSession's event pump B is active and A is still loaded, and a paste onto B runs setSliders(B). The key stayed A and
 *  the label named A's Cinematic over B's disabled baseline. A scratch receipt (Reset Sliders' defaults, the no-session receipt)
 *  and an export clone are never the active row's receipt, and an opener records its row before applying it, so the key is
 *  already that receipt. The caller records the receipt's switch with it, as the export site records its clone's.
 *  r16 (adversary r16 2200ebe1 A1): on EVERY such apply, also when it is the key already. A second paste onto B (Look Assist on
 *  after an off one) left the switch recorded by the first, so B's enabled, marked baseline read "Look: Off". `appliedReceipt` is
 *  not read: the first r16 rule (only when it was not the key) is the defect; it is named so a side tree can reinstate it. */
inline bool slidersSetAppliedKey( const void *slidersReceipt, const void *activeReceipt, const void *appliedReceipt )
{
    Q_UNUSED( appliedReceipt );
    return slidersReceipt != nullptr && slidersReceipt == activeReceipt;
}

/*! \brief r17 (adversary r16 efd170f4 A1): whether setSliders makes its receipt the key again, with its switch, once its modal
 *  work has returned. The key is written before any slider (slidersSetAppliedKey, or the opener recorded it), but the dark-frame
 *  and LUT error dialogs (on_lineEditDarkFrameFile_textChanged, on_lineEditLutName_textChanged, reached through the setText signal
 *  and the direct call) pump events. A same-path FileOpen delivered there opens another row B, which records B as the key and
 *  labels it "Look: Off"; the outer setSliders then applies its own receipt's sliders over that clip and restores its baseline, and
 *  the mark compared it against key B and failed, so "Look: Off" stayed over an enabled baseline. `keyAfterEarlyWrite` is the key
 *  once setSliders' early write ran: only a receipt that was the key then is the key again (Reset Sliders' scratch defaults never
 *  are; an export clone the export site keyed is). `activeReceiptNow` is not read: the active row after the pump is the nested
 *  open's, so keying on it is the defect; it is named so a side tree can reinstate it. */
inline bool slidersReassertsKeyAfterModal( const void *slidersReceipt, const void *keyAfterEarlyWrite, const void *activeReceiptNow )
{
    Q_UNUSED( activeReceiptNow );
    return slidersReceipt != nullptr && slidersReceipt == keyAfterEarlyWrite;
}

/*! \brief r17 (adversary r17 4fcae002 A1): whether a grade applied to the attached sliders for `gradedReceipt` makes it the key,
 *  with its switch. A synchronous Look Assist landing (MainWindow::applyLookAssistToReceipt, both branches: the flavor and the
 *  safety fallback) and the switch (on_checkBoxLookAssistEnable_clicked, which the flavor change goes through) grade the active
 *  row's receipt on the sliders, as the async landing does (it moves the key itself, labelFollowsLanding). After the r17 re-assert
 *  the key can be A while the nested open's row B is active and owns the clip; B's own regrade (Film grade selected, its analysis
 *  landing) left the key on A, so the label read "Look: Baseline" over B's Film grade and a fallback lost its suffix. The rule is
 *  slidersSetAppliedKey's: only the ACTIVE row's receipt (an export clone's landing, or setSliders(A) while B is active, never
 *  moves it), and only while the sliders are attached (detached, they grade no clip of that receipt's). */
inline bool activeGradeMovesKey( const void *gradedReceipt, const void *activeReceipt, bool slidersAttached )
{
    return slidersAttached && gradedReceipt != nullptr && gradedReceipt == activeReceipt;
}

/*! \brief r15 (sol r14 B1, catalogue L-08): whether a delivered async Look Assist result may grade. Only the receipt it
 *  analysed (r14: an export clone's result never grades the active row), and only while that receipt's Look Assist is on AT
 *  DELIVERY. Turning it off between dispatch and delivery (the switch, a disabled paste, a reset to a disabled default, an
 *  automation receipt) restores the baseline and the label reads "Look: Off"; a result applied after that put a grade under
 *  the Off label. Checked before any preset write, on all three async landing branches (they share this prefix). */
inline bool asyncResultLands( const void *analysedReceipt, const void *activeReceipt, bool activeLookAssistEnabledAtDelivery )
{
    return analysedReceipt != nullptr && analysedReceipt == activeReceipt && activeLookAssistEnabledAtDelivery;
}

/*! \brief r15 (sol r14 B1): whether turning Look Assist off on `receipt` invalidates the async analysis in flight. Only for
 *  the receipt that analysis was dispatched for (identity only, never read), so a disabled paste onto another row does not
 *  drop the active row's own result. asyncResultLands still decides at delivery; this also stops the worker early. */
inline bool disableInvalidatesAsync( const void *receipt, bool lookAssistEnabledNow, const void *asyncTargetReceipt )
{
    return receipt != nullptr && !lookAssistEnabledNow && receipt == asyncTargetReceipt;
}

/*! \brief Whether the look of the loaded clip is on, read from the receipt that owns it. The selector checkbox describes
 *  the active row, and a click there writes nothing into another row's clip (receiptOwnedByLoadedClip refuses it), so it
 *  counts only when the owner is the active row. */
inline bool lookOnForOwner( bool hasOwner, bool ownerLookAssistEnabled, bool ownerIsActiveRow, bool selectorChecked )
{
    return hasOwner && ownerLookAssistEnabled && ( !ownerIsActiveRow || selectorChecked );
}

/*! \brief r13 (adversary r12 31016339 A1): the Look Assist switch of the receipt APPLIED to the loaded clip. An export job
 *  applies a clone of the row's receipt, and the clone does not copy the row's switch (addClipToExportQueue; the export grades
 *  under the clone's own switch, MainWindow.cpp startExport*), so the row's switch can say Off over the clone's grade. The
 *  export site records the clone's switch when it makes the clone the key; a finished job's clone may be freed, so it is never
 *  read later. Any other applied receipt is the owner's, whose live switch decides. */
inline bool appliedLookSwitch( const void *appliedReceipt, const void *ownerReceipt, bool ownerLookAssistEnabled,
                               bool recordedCloneLookAssistEnabled )
{
    return ( appliedReceipt && appliedReceipt != ownerReceipt ) ? recordedCloneLookAssistEnabled : ownerLookAssistEnabled;
}

/*! \brief r13 (adversary r12 31016339 A2): whether the selector checkbox describes the owner's look. Only while the sliders
 *  are attached: detached (a failed reopen left another receipt's clip and grade loaded), a click returns at the ownership
 *  guard (receiptOwnedByLoadedClip) and changes no grade, so the box must not relabel it. */
inline bool selectorDescribesOwner( bool ownerIsActiveRow, bool slidersAttached )
{
    return ownerIsActiveRow && slidersAttached;
}

/*! \brief r12b (adversary r12 A1): which receipt the outcome is read under. The switch comes from the row's receipt, but an
 *  analysis lands on the receipt applied to the clip, and an export job applies a clone of the row's receipt. Identity only:
 *  a finished job's clone is gone, so it is never read. Without one (an open that found no row of its file), the owner. */
inline const void *outcomeKey( const void *appliedReceipt, const void *ownerReceipt )
{
    return appliedReceipt ? appliedReceipt : ownerReceipt;
}

/*! \brief A clip stays loaded but no session row holds it(its row was removed and the next open has not replaced it):
 *  no receipt can say what is on screen, so the label keeps the text it had. Nothing loaded is not this case: it reads Off. */
inline bool keepsTextWithoutOwner( bool clipLoaded, int ownerRow )
{
    return clipLoaded && ownerRow < 0;
}

/*! \brief r16 (adversary r15 1834b72e A1): the grade a label text was derived for. It is the outcome key (the receipt applied to the
 *  loaded clip, else the owner), the count of setSliders applications to the sliders (every one regrades the loaded clip: a new
 *  open's apply, a baseline restore, a disabled receipt's restore) and the text the outcome names for that key when the look is
 *  on (it changes when an analysis lands or a baseline is marked). The switch is deliberately not part of it: it is the one input
 *  a paste can change on an inactive owner without regrading. r18: the count also takes the active row's switch and selector writes
 *  that regrade (the switch handler, setSliders' selector write, the smoke run's forced Off), so those are read. */
struct LabelGrade
{
    const void *key = nullptr;
    quint64 slidersApplied = 0;
    QString onText;
    bool valid = false;
};

inline LabelGrade labelGrade( const void *key, quint64 slidersApplied, const lookassist::LookAssistFlavorOutcome &outcome )
{
    LabelGrade grade;
    grade.key = key;
    grade.slidersApplied = slidersApplied;
    grade.onText = shownText( true, outcome, key, QString() );
    grade.valid = true;
    return grade;
}

/*! \brief r16: the grade on screen is still the one the kept text was derived for. A label never derived (invalid) never is. */
inline bool sameGrade( const LabelGrade &now, const LabelGrade &derived )
{
    return now.valid && derived.valid && now.key == derived.key && now.slidersApplied == derived.slidersApplied
        && now.onText == derived.onText;
}

/*! \brief r15 (adversary r15 f2588355 A1): the label also keeps its text while the receipt applied to the loaded clip is the
 *  owner's own and the owner is not the active row with attached sliders. The switch, the flavor, Reset Receipt and the async
 *  landing all refuse at receiptOwnedByLoadedClip then, and a paste reaches setSliders only for the active row. A paste onto the
 *  owner's row still writes its switch, though, so reading it relabelled an unchanged Cinematic grade "Look: Off". An export
 *  clone's key (applied is not the owner) still re-derives, and a label never derived yet (empty) is derived.
 *  r16 (adversary r15 1834b72e A1): only while the grade is the one the text was derived for (`sameGradeAsDerived`, sameGrade).
 *  An inactive owner IS regraded by an open: showFileInEditor(A) whose event pump opened a same-path row B (B derives "Look: Off")
 *  then records A and setSliders(A) restores and marks A's baseline while B is active. Keeping "Look: Off" over that broke
 *  sol r13 B1; a new key, a setSliders application or a landing (or a baseline mark) on the key re-derives.
 *  r18 (adversary r17 dc21c1c9 A1): also while the owner is the active row with attached sliders. A row becomes active again
 *  without setSliders (a refused import restores the previous row, MainWindow.cpp clipOpenAbortedForPrep / refusedImportActiveRow;
 *  Open Session's restoreLastOpened), so a paste that wrote the owner's switch while it was inactive was read the moment it was
 *  active again: "Look: Off" over the unchanged Cinematic grade. What the active row's switch and selector do to the screen goes
 *  through a regrade instead, which ends sameGrade: the switch handler and setSliders' selector write each count one
 *  (m_lookLabelSlidersApplied), so a click is still read. `ownerIsActiveRow` and `slidersAttached` are not read: the r15 exception
 *  for them is the defect; they are named so a side tree can reinstate it. */
inline bool keepsTextForInactiveOwner( bool clipLoaded, const void *appliedReceipt, const void *ownerReceipt, bool ownerIsActiveRow,
                                       bool slidersAttached, bool hasText, bool sameGradeAsDerived )
{
    Q_UNUSED( ownerIsActiveRow );
    Q_UNUSED( slidersAttached );
    return clipLoaded && hasText && sameGradeAsDerived && ownerReceipt != nullptr
        && ( appliedReceipt == nullptr || appliedReceipt == ownerReceipt );
}

/*! \brief The corner label is drawn only in fullscreen, and only while the setting shows it. */
inline bool fullscreenOverlayShown( bool fullscreen, bool showInFullscreenSetting )
{
    return fullscreen && showInFullscreenSetting;
}

/*! \brief LOOK-LABEL-FONT-SETTINGS-1: Small 0.75x, Medium 1x, Large 1.5x. */
inline double sizePresetScale( SizePreset preset )
{
    switch( preset )
    {
    case SizePreset::Small: return 0.75;
    case SizePreset::Medium: return 1.0;
    case SizePreset::Large: return 1.5;
    }
    return 1.0;
}

/*! \brief Text height in device pixels for a surface of this device-pixel height at a size preset: about 1/54 of it
 *  times the preset's scale, scaled first and then clamped to 14..64, so no preset draws a label larger than the 64 px
 *  that was always the most. Medium is exactly the one-argument size (h * 1.0 is exact in double). */
inline int fontPixels( int surfaceHeightPx, SizePreset preset )
{
    return qBound( 14, qRound( surfaceHeightPx * sizePresetScale( preset ) / 54.0 ), 64 );
}

/*! \brief Text height in device pixels for a surface of this device-pixel height: about 1/54 of it
 *  (40 px on a 2160-line panel, 20 px on 1080), never under 14 or over 64. Small and readable from a sofa.
 *  LOOK-LABEL-FONT-SETTINGS-1: the Medium preset. */
inline int fontPixels( int surfaceHeightPx )
{
    return fontPixels( surfaceHeightPx, SizePreset::Medium );
}

/*! \brief "small" | "medium" | "large", the persisted spelling of a preset. */
inline const char *sizePresetToken( SizePreset preset )
{
    switch( preset )
    {
    case SizePreset::Small: return "small";
    case SizePreset::Medium: return "medium";
    case SizePreset::Large: return "large";
    }
    return "medium";
}

/*! \brief A token (case and surrounding space ignored) is its preset's index; anything else is -1, no preset. */
inline int sizePresetFromToken( const QString &value )
{
    const QString token = value.trimmed().toLower();
    if( token == QLatin1String( "small" ) ) return static_cast<int>( SizePreset::Small );
    if( token == QLatin1String( "medium" ) ) return static_cast<int>( SizePreset::Medium );
    if( token == QLatin1String( "large" ) ) return static_cast<int>( SizePreset::Large );
    return -1;
}

/*! \brief A preset index from sizePresetFromToken; -1 (or anything out of range) is the default, Medium. */
inline SizePreset sizePresetResolve( int value )
{
    if( value >= static_cast<int>( SizePreset::Small ) && value <= static_cast<int>( SizePreset::Large ) )
        return static_cast<SizePreset>( value );
    return Settings::kDefaultLabelSize();
}

/*! \brief The one process-wide preset both fullscreen surfaces read (GraphicsZoomView, GpuDisplayWindow). GUI thread only:
 *  both surfaces draw on it, and MainWindow sets it at the settings read and from the menu. */
inline SizePreset &activeSizePresetStorage()
{
    static SizePreset preset = SizePreset::Medium;
    return preset;
}

inline SizePreset activeSizePreset()
{
    return activeSizePresetStorage();
}

inline void setActiveSizePreset( SizePreset preset )
{
    activeSizePresetStorage() = preset;
}

/*! \brief Gap between the label and the surface's right and bottom edges, in device pixels. */
inline int marginPixels( int fontPx )
{
    return qMax( 8, fontPx );
}

/*! PLAYER-FULLSCREEN-CONTROL-BAR-LABEL-LIFT-1: the device rows the shown fullscreen control bar covers at the bottom of a
 *  surface this many device pixels high (fullscreen_bar::layoutFor's bar height); 0 while the bar is hidden. For any int it is
 *  within [0, max(0, surfaceHeightPx)] and at most 120, with no addition or subtraction to overflow (r2 class sweep). */
inline int barInsetPixels( bool barShown, int surfaceHeightPx )
{
    if( !barShown || surfaceHeightPx <= 0 ) return 0;
    return qMin( fullscreen_bar::barHeightPixels( surfaceHeightPx ), surfaceHeightPx );
}

/*! r2 (adversary r2 A1 on 1d21359a): the device rows at the bottom of the CPU viewport that the shown bar WIDGET covers.
 *  FullscreenControlBarWidget::followView sizes that widget in whole logical pixels at the bottom of the VIEW (its parent):
 *  qMin( view height, qCeil( device bar height / dpr ) ), the device bar being layoutFor's for the view's device size. At a
 *  dpr above 1 it covers up to one dpr more device rows than the device bar (QT_SCALE_FACTOR=100 on an 11-row view: 100
 *  rows for a 61-row bar), so the lift reserves the rows it really covers: from the floor of its device top in viewport
 *  coordinates to the viewport's bottom. viewportInView is the viewport's geometry in the view (the frame), logical pixels.
 *  Never less than barInsetPixels for the viewport (the GPU window's lift), never more than the viewport; 0 while hidden or
 *  for an empty view, viewport or dpr. */
inline int barWidgetInsetPixels( bool barShown, int viewHeightLogical, const QRect &viewportInView, qreal dpr,
                                 int viewportDeviceHeight )
{
    if( !barShown || viewportDeviceHeight <= 0 ) return 0;
    const int floorRows = barInsetPixels( true, viewportDeviceHeight );
    if( viewHeightLogical <= 0 || viewportInView.isEmpty() || !( dpr > 0.0 ) ) return floorRows;
    const int viewDeviceHeight = qRound( viewHeightLogical * dpr );
    const int barDevice = barInsetPixels( true, viewDeviceHeight );
    const int widgetLogical = qMin( viewHeightLogical, qCeil( barDevice / dpr ) );
    const qint64 widgetTopInViewport = qint64( viewHeightLogical ) - widgetLogical - viewportInView.y();
    const qint64 widgetTopDevice = qint64( std::floor( widgetTopInViewport * dpr ) );
    const qint64 rows = qint64( viewportDeviceHeight ) - widgetTopDevice;
    return static_cast<int>( qMin<qint64>( qMax<qint64>( rows, floorRows ), viewportDeviceHeight ) );
}

/*! The label lifted by bottomInsetPx: bottom-right, margin in from the right edge and margin above the inset. Empty when the
 *  surface or the label is empty. Inset 0 is overlayRect exactly.
 *  Guaranteed for EVERY QSize and every int margin and inset (r2, sol r1 B1): a negative margin or inset counts as 0, an inset
 *  past the surface's height as that height, a label larger than the surface as the surface; the rect then lies wholly on the
 *  surface (0 <= x, x + w <= width, 0 <= y, y + h <= height). No step overflows: x and y are computed in 64 bits, where each
 *  operand is within [0, 2^31) and so every intermediate within (-2^33, 2^31); the clamped result lies in [0, side - label side],
 *  which fits an int, and is only then narrowed. */
inline QRect overlayRectAbove( const QSize &surface, const QSize &label, int margin, int bottomInsetPx )
{
    if( surface.isEmpty() || label.isEmpty() ) return QRect();
    const qint64 sw = surface.width();
    const qint64 sh = surface.height();
    const qint64 inset = qMin( qMax<qint64>( 0, bottomInsetPx ), sh );
    const qint64 gap = qMax<qint64>( 0, margin );
    const int w = qMin( label.width(), surface.width() );
    const int h = qMin( label.height(), surface.height() );
    const int x = static_cast<int>( qMax<qint64>( 0, sw - gap - w ) );
    const int y = static_cast<int>( qMax<qint64>( 0, sh - inset - gap - h ) );
    return QRect( x, y, w, h );
}

/*! PLAYBACK-INFO-LABEL-CPU-WORDING-1 r1b (adversary A1 on 93e5e38c): a label raster wider than its surface was clipped by the
 *  CPU blit (which still reported the whole text as drawn) and squeezed by the GPU window. The widest raster a surface this many
 *  device pixels wide shows whole with its right margin: the width less the margin, never below 0 (a negative margin is 0). */
inline int fitWidthPixels( int surfaceWidthPx, int margin )
{
    return static_cast<int>( qMax<qint64>( 0, qint64( surfaceWidthPx ) - qMax( 0, margin ) ) );
}

/*! The smallest text height fitting shrinks to; a narrower surface keeps overlayRectAbove's clamp. */
inline constexpr int minFitFontPixels() { return 8; }

/*! The next text height to try for a raster labelWidthPx wide at fontPx when maxWidthPx fit: fontPx scaled by
 *  maxWidthPx / labelWidthPx (rounded down, 64-bit), at least one smaller, never under minFitFontPixels. fontPx itself when the
 *  raster fits, when it is empty (labelWidthPx <= 0, no text), or when fontPx is already at or under the floor.
 *  r2 (adversary A1 on d651eccb): with no width left (maxWidthPx <= 0) a raster goes to the floor, the narrowest one, instead of
 *  keeping fontPx; whether it is then drawn is labelFitsWidth's call. */
inline int fitFontPixels( int fontPx, int labelWidthPx, int maxWidthPx )
{
    if( fontPx <= minFitFontPixels() || labelWidthPx <= 0 || labelWidthPx <= maxWidthPx ) return fontPx;
    const qint64 scaled = qint64( fontPx ) * maxWidthPx / labelWidthPx;   // labelWidthPx > 0 and labelWidthPx > maxWidthPx
    return static_cast<int>( qMax<qint64>( minFitFontPixels(), qMin<qint64>( scaled, qint64( fontPx ) - 1 ) ) );
}

/*! r2 (adversary A1 and A2 on d651eccb): whether a label raster rasterWidthPx wide is drawn on a surface whose fit width
 *  (fitWidthPixels) is fitWidthPx: only when it is non-empty and at most that wide. A null raster (an allocation failure) is never
 *  a fit, and one still wider at the floor height is not drawn at all, so it is never clipped by the CPU blit or squeezed by the
 *  GPU quad, and the surface reports no text drawn. */
inline bool labelFitsWidth( int rasterWidthPx, int fitWidthPx ) { return rasterWidthPx > 0 && rasterWidthPx <= fitWidthPx; }

/*! r2 (adversary A2 on d651eccb): whether a fresh raster replaces a surface's cached label. A null raster (an allocation failure)
 *  never replaces a cache that differs only in its fit width: the valid label stays and the new key stays uncommitted, so the next
 *  paint retries. For a new text, font size or DPR it does, as before, so a stale text is never shown. */
inline bool commitLabelRaster( bool rasterNull, bool onlyFitWidthChanged ) { return !rasterNull || !onlyFitWidthChanged; }

/*! The text height a label is drawn at: fontPx, or smaller until widthAt( height ) fits maxWidthPx or the floor is reached.
 *  Ends: each step is strictly smaller and stops at the floor. The last widthAt call is made at the height returned. */
template< typename WidthAt >
inline int fittedFontPixels( int fontPx, int maxWidthPx, WidthAt widthAt )
{
    int px = fontPx;
    for( ;; )
    {
        const int next = fitFontPixels( px, widthAt( px ), maxWidthPx );
        if( next == px ) return px;
        px = next;
    }
}

/*! \brief Where a label of size `label` sits on a surface of size `surface` (both device pixels,
 *  top-left origin): the bottom-right corner, `margin` in from both edges. Clamped so it never
 *  leaves the surface; empty when the surface or the label is empty. */
inline QRect overlayRect( const QSize &surface, const QSize &label, int margin )
{
    return overlayRectAbove( surface, label, margin, 0 );
}

inline bool showInFullscreenFromSettings()
{
    auto setStore = automation_settings::openAppSettings(); QSettings &set = *setStore;
    return set.value( Settings::kKeyShowInFullscreen(), Settings::kDefaultShowInFullscreen() ).toBool();
}

inline void showInFullscreenWriteToSettings( bool show )
{
    auto setStore = automation_settings::openAppSettings(); QSettings &set = *setStore;
    set.setValue( Settings::kKeyShowInFullscreen(), show );
}

/*! \brief LOOK-LABEL-FONT-SETTINGS-1: the persisted size preset. Only a string token is read: absent, an unknown word,
 *  a number or a list is Medium. */
inline SizePreset labelSizeFromSettings()
{
    auto setStore = automation_settings::openAppSettings(); QSettings &set = *setStore;
    const QVariant value = set.value( Settings::kKeyLabelSize() );
    // userType(), not the Qt 6 only typeId(): the Intel macOS release still builds with Qt 5 (adversary r1 A1).
    if( value.userType() != QMetaType::QString ) return Settings::kDefaultLabelSize();
    return sizePresetResolve( sizePresetFromToken( value.toString() ) );
}

inline void labelSizeWriteToSettings( SizePreset preset )
{
    auto setStore = automation_settings::openAppSettings(); QSettings &set = *setStore;
    set.setValue( Settings::kKeyLabelSize(), QString::fromLatin1( sizePresetToken( preset ) ) );
}

} // namespace look_label

#endif // LOOKLABELPOLICY_H
