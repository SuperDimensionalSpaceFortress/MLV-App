/*!
 * \file ReceiptCut.h
 * \brief The cut of a receipt: what an open of its clip shows, what the boxes give back, and what a file gets.
 *
 * SHORT-OPEN-SHORTENS-SAVED-CUT-1. MainWindow and the console tests call the same functions, so a test runs the decision
 * that the window makes. What the window keeps for itself is the boxes and the log.
 */

#ifndef RECEIPTCUT_H
#define RECEIPTCUT_H

#include <QFileInfo>
#include <QString>
#include <QXmlStreamWriter>

#include "PlaybackFrameRange.h"
#include "ReceiptSettings.h"

namespace receipt_cut {

// The receipt of the active row belongs to the opened file, by its own file name or by the path of its clip. An export job
// opens other files under the active row. Without a name there is nothing to compare, and the receipt is taken.
inline bool ownsOpenedFile( ReceiptSettings &receipt, const QString &clipPath, const QString &openedFile )
{
    const auto isOpened = [&openedFile]( const QString &path )
    {
        return path == openedFile || ( !path.isEmpty() && QFileInfo( path ) == QFileInfo( openedFile ) );
    };
    return openedFile.isEmpty() || isOpened( receipt.fileName() ) || isOpened( clipPath );
}

// initCutInOut: the range that the boxes get while the clip opens. receipt is the one of the active row, or null.
inline playback_frame_range::InitialCutRangePlan initialRange( ReceiptSettings *receipt, const QString &clipPath,
                                                               const QString &openedFile, int frames, bool repairDisabled )
{
    const bool owned = receipt && ownsOpenedFile( *receipt, clipPath, openedFile );
    return playback_frame_range::initialCutRangeForLoadedClip(
        frames,
        owned,
        owned ? receipt->wasNeverLoaded() : true,
        owned ? static_cast<int>( receipt->savedCutIn() ) : 1,
        owned ? static_cast<int>( receipt->savedCutOut() ) : frames,
        repairDisabled );
}

struct OpenedCut
{
    int beforeIn = 0;                            // the saved cut
    int beforeOut = 0;
    playback_frame_range::CutRange normalized;   // the same cut, clamped to the opened clip
    bool repairSkipped = false;                  // it does not fit, and MLVAPP_F3_DISABLE_CUT_RANGE_REPAIR leaves it
    bool repaired = false;                       // it did not fit, and the receipt now shows the clamped one
    bool setsBoxes = false;
};

// setSliders: the receipt takes the cut for this open of its clip. It starts from the saved cut, not from the one that an
// earlier, shorter open left. A clip that opened with no frames shows 0..0.
inline OpenedCut openFor( ReceiptSettings &receipt, int frames, bool repairDisabled )
{
    receipt.restoreSavedCut();
    OpenedCut cut;
    cut.beforeIn = static_cast<int>( receipt.cutIn() );
    cut.beforeOut = static_cast<int>( receipt.cutOut() );
    cut.normalized = playback_frame_range::normalizeCutRange( cut.beforeIn, cut.beforeOut, frames );
    const bool noFrames = !cut.normalized.valid;
    cut.repairSkipped = !noFrames && cut.normalized.changed && repairDisabled;
    cut.repaired = !noFrames && cut.normalized.changed && !repairDisabled;
    cut.setsBoxes = !noFrames && !cut.repairSkipped;
    if( noFrames || cut.repaired )
        receipt.takeCutForClip( static_cast<uint32_t>( cut.normalized.cutIn ), static_cast<uint32_t>( cut.normalized.cutOut ),
                                noFrames ? 0u : static_cast<uint32_t>( frames ) );
    return cut;
}

// captureReceiptControls: the boxes go into the receipt before every save and before another clip is shown.
inline void capture( ReceiptSettings &receipt, int boxIn, int boxOut )
{
    receipt.setCutIn( static_cast<uint32_t>( boxIn ) );
    receipt.setCutOut( static_cast<uint32_t>( boxOut ) );
}

// Play: the range that it plays. It widens a cut of one frame to the end of the clip; an open of the clip does not.
inline playback_frame_range::CutRange forPlay( int boxIn, int boxOut, int frames )
{
    return playback_frame_range::normalizeCutRange( boxIn, boxOut, frames, true );
}

// Export Receipt: the receipt as it goes into the file.
inline ReceiptSettings savedCopy( const ReceiptSettings &receipt )
{
    ReceiptSettings saved = receipt;
    saved.restoreSavedCut();
    return saved;
}

// The two elements of the cut in a receipt file. Every writer of a receipt uses them, and the caller says which cut it is.
// Every reader takes a signed number, so a -1 that was read has to go back as -1: 4294967295 would be read as 0.
inline void writeXml( QXmlStreamWriter &xml, ReceiptSettings &receipt )
{
    xml.writeTextElement( QStringLiteral( "cutIn" ), QString::number( static_cast<int32_t>( receipt.cutIn() ) ) );
    xml.writeTextElement( QStringLiteral( "cutOut" ), QString::number( static_cast<int32_t>( receipt.cutOut() ) ) );
}

} // namespace receipt_cut

#endif // RECEIPTCUT_H
