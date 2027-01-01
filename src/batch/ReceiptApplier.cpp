#include "ReceiptApplier.h"
#include "BatchContext.h"
#include "BatchLogger.h"
#include "LookAssistAnalysis.h"
#include "RawLevelsValidator.h"
#include "ReceiptGradeMapping.h"
#include "ReceiptSafety.h"
extern "C" {
#include "../mlv/llrawproc/darkframe.h"
}

#include "../../platform/qt/ReceiptSettings.h"
#include "../../platform/qt/DualIsoPatternMapping.h"

#include <QByteArray>
#include <QCryptographicHash>
#include <QDate>
#include <QCoreApplication>
#include <QFile>
#include <QJsonDocument>
#include <QJsonObject>
#include "LookAssistRecoveryModel.h"
#include <QFileInfo>
#include <QtGlobal>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <new>
#include <thread>
#include <vector>

namespace
{

using namespace lookassist;

static uint16_t headlessAutoCorrectRawBlackLevel( mlvObject_t *mlvObject )
{
    const int factor = rawlevels::levelScale( getMlvBitdepth( mlvObject ) );
    if( getMlvOriginalBlackLevel( mlvObject ) >= (1700 / factor)
     && getMlvOriginalBlackLevel( mlvObject ) <= (2200 / factor) )
        return getMlvOriginalBlackLevel( mlvObject );

    return static_cast<uint16_t>( rawlevels::canonicalBlack( getMlvCameraModel( mlvObject ), getMlvBitdepth( mlvObject ) ) );
}

static bool headlessDualIsoEnabled( ReceiptSettings *receipt, mlvObject_t *mlvObject )
{
    return receipt
        && mlvObject
        && llrpGetDualIsoValidity( mlvObject ) != DISO_INVALID
        /* r3 (adversary 9a8772dd A3): only modes 1 and 2 are dual-ISO; llrpSetDualIsoMode stores any other value as 0 */
        && ( receipt->dualIso() == 1 || receipt->dualIso() == 2 );
}

static uint16_t headlessAutoCorrectRawWhiteLevel( ReceiptSettings *receipt, mlvObject_t *mlvObject )
{
    if( !mlvObject ) return 0;

    const int originalWhite = getMlvOriginalWhiteLevel( mlvObject );
    int white = originalWhite;

    if( !receipt || !receipt->rawFixesEnabled() )
        return static_cast<uint16_t>( qBound( 0, white, 65535 ) );

    const bool restrictedLossless =
        ( mlvObject->MLVI.videoClass & MLV_VIDEO_CLASS_FLAG_LJ92 )
        && originalWhite > 0
        && originalWhite * rawlevels::levelScale( getMlvBitdepth( mlvObject ) ) < 15000;   // 14-bit equivalent, as llrawproc (A5)

    if( restrictedLossless && headlessDualIsoEnabled( receipt, mlvObject ) )
    {
        white = originalWhite;
    }

    return static_cast<uint16_t>( qBound( 0, white, 65535 ) );
}

static uint16_t headlessRestrictedLosslessDualIsoOutputWhiteLevel( ReceiptSettings *receipt,
                                                                   mlvObject_t *mlvObject )
{
    if( !mlvObject ) return 0;

    /* RAW-LEVELS-AUTO-DETECT-1: the white in effect (RAWI current), not the header's, so a validated / hand-set white
     * on a clip whose header white is wrong decides restricted lossless the way llrawproc does (raw_info.white_level). */
    const int originalWhite = getMlvWhiteLevel( mlvObject );
    const bool restrictedLossless =
        ( mlvObject->MLVI.videoClass & MLV_VIDEO_CLASS_FLAG_LJ92 )
        && originalWhite > 0
        && originalWhite * rawlevels::levelScale( getMlvBitdepth( mlvObject ) ) < 15000;   // 14-bit equivalent, as llrawproc (A5)

    if( !restrictedLossless || !headlessDualIsoEnabled( receipt, mlvObject ) )
        return static_cast<uint16_t>( qBound( 0, originalWhite, 65535 ) );

    const int publishedWhite =
        mlvObject->llrawproc ? mlvObject->llrawproc->dng_white_level : 0;
    if( publishedWhite > originalWhite && publishedWhite <= 16383 )
    {
        return static_cast<uint16_t>( publishedWhite );
    }

    const int black = headlessAutoCorrectRawBlackLevel( mlvObject );
    const int range = qMax( 1, originalWhite - black );
    const int bitDepth = qBound( 1, (int)std::ceil( std::log2( (double)range ) ), 14 );
    const int shift = qMax( 0, 14 - bitDepth );
    const int scaledWhite = range * ( 1 << shift );
    return static_cast<uint16_t>( qBound( 0, qMax( originalWhite, scaledWhite ), 16383 ) );
}

// The grade's curve baseline (Film, Kodak Vision3 50D or ARRI Alexa): non-empty only while a grade replaced the receipt's
// (default) curve. Restoring puts that curve back and clears the field, so every analysis starts from the user's own curve
// and a receipt that is later graded Classic (or has Look Assist switched off) carries no trace of the grade. The curve
// goes back only while a grade still owns it (by shape, across flavors: lookAssistGradeOwnsGradationCurve); a user's edit
// of the laid curve is kept and the cleared field retires the grade's ownership.
static void restoreHeadlessLookAssistGradationCurve( ReceiptSettings *receipt )
{
    if( !receipt || receipt->lookAssistBaselineGradationCurve().isEmpty() ) return;
    receipt->setGradationCurve( lookAssistGradationCurveAfterFilmRestore( receipt->gradationCurve(),
                                                                          receipt->lookAssistBaselineGradationCurve() ) );
    receipt->setLookAssistBaselineGradationCurve( QString() );
}

// Lays the grade's curve (Film's, Kodak Vision3 50D's or ARRI Alexa's) over a default curve (never over a user's) and returns the
// grade=... decision.
static QString applyHeadlessLookAssistFilmGrade( ReceiptSettings *receipt, LookAssistScene scene, LookAssistFlavor flavor )
{
    const QString decision = lookAssistGradeDecision( flavor, receipt->gradationCurve() );
    if( decision != lookAssistGradeIdForFlavor( flavor ) ) return decision;
    if( receipt->lookAssistBaselineGradationCurve().isEmpty() )
        receipt->setLookAssistBaselineGradationCurve( receipt->gradationCurve().trimmed().isEmpty()
                                                      ? ReceiptSettings().gradationCurve()
                                                      : receipt->gradationCurve() );
    receipt->setGradationCurve( lookAssistGradationCurveForFlavor( flavor, scene ) );
    return decision;
}

static void captureHeadlessLookAssistBaseline( ReceiptSettings *receipt,
                                               mlvObject_t *mlvObject )
{
    if( !receipt ) return;

    // A fresh baseline starts with no Film curve on record (a recorded one is put back first, so it is never mistaken
    // for the user's curve).
    restoreHeadlessLookAssistGradationCurve( receipt );
    receipt->setLookAssistBaselineExposure( receipt->exposure() );
    receipt->setLookAssistBaselineContrast( receipt->contrast() );
    receipt->setLookAssistBaselinePivot( receipt->pivot() );
    receipt->setLookAssistBaselineTemperature( receipt->temperature() == -1
                                             ? 6000
                                             : receipt->temperature() );
    receipt->setLookAssistBaselineTint( receipt->tint() );
    receipt->setLookAssistBaselineVibrance( receipt->vibrance() );
    receipt->setLookAssistBaselineShadows( receipt->shadows() );
    receipt->setLookAssistBaselineHighlights( receipt->highlights() );
    receipt->setLookAssistBaselineStretchX( receipt->stretchFactorX() > 0
                                          ? receipt->stretchFactorX()
                                          : 1.0 );
    receipt->setLookAssistBaselineStretchY( receipt->stretchFactorY() > 0
                                          ? receipt->stretchFactorY()
                                          : 1.0 );

    if( receipt->rawBlack() != -1 )
        receipt->setLookAssistBaselineRawBlack( receipt->rawBlack() );
    else if( mlvObject )
        receipt->setLookAssistBaselineRawBlack( (int)getMlvOriginalBlackLevel( mlvObject ) * 10 );
    else
        receipt->setLookAssistBaselineRawBlack( -1 );

    if( receipt->rawWhite() != -1 )
        receipt->setLookAssistBaselineRawWhite( receipt->rawWhite() );
    else if( mlvObject )
        receipt->setLookAssistBaselineRawWhite( (int)getMlvOriginalWhiteLevel( mlvObject ) );
    else
        receipt->setLookAssistBaselineRawWhite( -1 );

    receipt->setLookAssistBaselineChromaSmooth( receipt->chromaSmooth() );
    receipt->setLookAssistBaselineValid( true );
}

static void restoreHeadlessLookAssistBaseline( ReceiptSettings *receipt )
{
    if( !receipt || !receipt->lookAssistBaselineValid() ) return;

    receipt->setExposure( receipt->lookAssistBaselineExposure() );
    receipt->setContrast( receipt->lookAssistBaselineContrast() );
    receipt->setPivot( receipt->lookAssistBaselinePivot() );
    receipt->setTemperature( receipt->lookAssistBaselineTemperature() );
    receipt->setTint( receipt->lookAssistBaselineTint() );
    receipt->setVibrance( receipt->lookAssistBaselineVibrance() );
    receipt->setShadows( receipt->lookAssistBaselineShadows() );
    receipt->setHighlights( receipt->lookAssistBaselineHighlights() );
    /* RAW-LEVELS-AUTO-DETECT-1: a level that was decided (user / header pinned / pasted, or a level the validator decided)
     * is not Look Assist's; r13 (B1): an abstained level is, as on fork/master */
    const rawlevels::LevelsOwnership owned = rawlevels::levelsOwnership( receipt );
    if( !owned.black ) receipt->setRawBlack( receipt->lookAssistBaselineRawBlack() );
    if( !owned.white ) receipt->setRawWhite( receipt->lookAssistBaselineRawWhite() );
    receipt->setChromaSmooth( qBound( 0, receipt->lookAssistBaselineChromaSmooth(), 3 ) );
    restoreHeadlessLookAssistGradationCurve( receipt );
}

static void applyHeadlessRawLevelsAutoFix( ReceiptSettings *receipt,
                                           mlvObject_t *mlvObject,
                                           processingObject_t *processingObject )
{
    if( !receipt || !mlvObject || !processingObject ) return;
    /* RAW-LEVELS-AUTO-DETECT-1: a level the user or the validator decided is left alone. r13 (fable / opus key3 r12 B1):
     * per level, and an abstained level was decided by nobody, so it gets fork/master's correction (a header black outside
     * 1700..2200 at 14 bits becomes the canonical black), as the GUI's Look Assist applies it. */
    const rawlevels::LevelsOwnership owned = rawlevels::levelsOwnership( receipt );
    if( owned.black && owned.white ) return;
    /* r2 pass 3 A9 (f89f0590): with Raw Fix OFF the GUI renders the header pair whatever Look Assist puts on the sliders
     * (on_horizontalSliderRaw*_valueChanged), so batch leaves the runtime levels at the header too. */
    if( !receipt->rawFixesEnabled() ) return;

    if( !owned.black )
    {
        const uint16_t black = headlessAutoCorrectRawBlackLevel( mlvObject );
        receipt->setRawBlack( black * 10 );
        setMlvBlackLevel( mlvObject, black );
        processingSetBlackLevel( processingObject, black, getMlvBitdepth( mlvObject ) );
    }
    if( !owned.white )
    {
        const uint16_t white = headlessAutoCorrectRawWhiteLevel( receipt, mlvObject );
        receipt->setRawWhite( white );
        setMlvWhiteLevel( mlvObject, white );
        processingSetWhiteLevel( processingObject, white, getMlvBitdepth( mlvObject ) );
    }
    llrpResetFpmStatus( mlvObject );
    llrpResetBpmStatus( mlvObject );
    llrpResetDngBWLevels( mlvObject );
}

/* Everything applyHeadlessRawLevelsAutoFix changes, taken just before it, so a Look Assist pass that skips after it
 * leaves the levels exactly as the receipt applied them: a skipped pass is no grade, and a rendered export renders
 * with these levels (EXPORT-PRORES-LOOK-ASSIST-1, adversary A2 on 76653777). */
struct HeadlessRawLevels
{
    int receiptBlack = 0;
    int receiptWhite = 0;
    int32_t mlvBlack = 0;
    int32_t mlvWhite = 0;
    int dngBlack = 0;
    int dngWhite = 0;
    float processingBlack = 0.0f;
    int processingWhite = 0;
};

static HeadlessRawLevels captureHeadlessRawLevels( ReceiptSettings *receipt,
                                                   mlvObject_t *mlvObject,
                                                   processingObject_t *processingObject )
{
    HeadlessRawLevels levels;
    levels.receiptBlack = receipt->rawBlack();
    levels.receiptWhite = receipt->rawWhite();
    levels.mlvBlack = getMlvBlackLevel( mlvObject );
    levels.mlvWhite = getMlvWhiteLevel( mlvObject );
    if( mlvObject->llrawproc )
    {
        levels.dngBlack = mlvObject->llrawproc->dng_black_level;
        levels.dngWhite = mlvObject->llrawproc->dng_white_level;
    }
    levels.processingBlack = processingObject->black_level;
    levels.processingWhite = processingObject->white_level;
    return levels;
}

static void restoreHeadlessRawLevels( const HeadlessRawLevels &levels,
                                      ReceiptSettings *receipt,
                                      mlvObject_t *mlvObject,
                                      processingObject_t *processingObject )
{
    receipt->setRawBlack( levels.receiptBlack );
    receipt->setRawWhite( levels.receiptWhite );
    setMlvBlackLevel( mlvObject, levels.mlvBlack );
    setMlvWhiteLevel( mlvObject, levels.mlvWhite );
    if( mlvObject->llrawproc )
    {
        mlvObject->llrawproc->dng_black_level = levels.dngBlack;
        mlvObject->llrawproc->dng_white_level = levels.dngWhite;
    }
    processingObject->black_level = levels.processingBlack;
    processingObject->white_level = levels.processingWhite;
    // -1 / -1: keep both levels as set above and rebuild the levels table from them.
    processingSetBlackAndWhiteLevel( processingObject, -1, -1, getMlvBitdepth( mlvObject ) );
    llrpResetFpmStatus( mlvObject );
    llrpResetBpmStatus( mlvObject );
    resetMlvCache( mlvObject );
    resetMlvCachedFrame( mlvObject );
}

static ReceiptApplier::PixelMap takePixelMap( const pixel_map &map, int status )
{
    ReceiptApplier::PixelMap taken;
    taken.status = status;
    if( map.pixels ) taken.pixels.reserve( map.count );
    for( size_t i = 0; map.pixels && i < map.count; ++i ) taken.pixels.emplace_back( map.pixels[i].x, map.pixels[i].y );
    return taken;
}

// map: one that llrpReset*Status() has just emptied. The decoder frees and grows the pixels, so they come from malloc.
static bool putPixelMap( const ReceiptApplier::PixelMap &from, pixel_map &map, int &status, uint32_t &version )
{
    if( !from.pixels.empty() )
    {
        auto *pixels = static_cast<pixel_xy *>( std::malloc( from.pixels.size() * sizeof( pixel_xy ) ) );
        if( !pixels ) return false;
        for( size_t i = 0; i < from.pixels.size(); ++i )
        {
            pixels[i].x = from.pixels[i].first;
            pixels[i].y = from.pixels[i].second;
        }
        map.pixels = pixels;
        map.count = map.capacity = from.pixels.size();
    }
    status = from.status;
    if( !++version ) version = 1;   // a decoder thread copies the map again when it sees another version; 0 is never one
    return true;
}

}

ReceiptApplier::RawState ReceiptApplier::rawState( mlvObject_t *mlvObject, processingObject_t *processingObject )
{
    RawState state;
    state.chromaSmooth = llrpGetChromaSmoothMode( mlvObject );
    state.black = getMlvBlackLevel( mlvObject );
    state.white = getMlvWhiteLevel( mlvObject );
    state.processingBlack = processingObject->black_level;
    state.processingWhite = processingObject->white_level;
    if( const llrawprocObject_t *raw = mlvObject->llrawproc )
    {
        // A render writes the DNG levels under this lock, too.
        pthread_mutex_lock( &mlvObject->llrawproc_mutex );
        const RawUnlock unlock{ &mlvObject->llrawproc_mutex };
        state.dngBlack = raw->dng_black_level;
        state.dngWhite = raw->dng_white_level;
        state.badPixels = takePixelMap( raw->bad_pixel_map, raw->bpm_status );
        state.focusPixels = takePixelMap( raw->focus_pixel_map, raw->fpm_status );
    }
    return state;
}

std::pair<int, int> ReceiptApplier::dynamicCurveCut( uint32_t cutIn, uint32_t cutOut, int totalFrames )
{
    const int last = qMax( totalFrames, 1 ) - 1;
    const int first = cutIn > 0 ? static_cast<int>( qMin( cutIn - 1, static_cast<uint32_t>( last ) ) ) : 0;
    const bool toTheEnd = cutOut == 0 || cutOut > static_cast<uint32_t>( last );
    return { first, toTheEnd ? last : qMax( first, static_cast<int>( cutOut - 1 ) ) };
}

bool ReceiptApplier::applyRawState( const RawState &state, mlvObject_t *mlvObject, processingObject_t *processingObject )
{
    HeadlessRawLevels levels;
    levels.mlvBlack = state.black;
    levels.mlvWhite = state.white;
    levels.dngBlack = state.dngBlack;
    levels.dngWhite = state.dngWhite;
    levels.processingBlack = state.processingBlack;
    levels.processingWhite = state.processingWhite;
    ReceiptSettings unused;
    llrpSetChromaSmoothMode( mlvObject, state.chromaSmooth );
    restoreHeadlessRawLevels( levels, &unused, mlvObject, processingObject );   // and empties both pixel maps
    llrawprocObject_t *raw = mlvObject->llrawproc;
    if( !raw ) return true;
    pthread_mutex_lock( &mlvObject->llrawproc_mutex );
    const bool put = putPixelMap( state.badPixels, raw->bad_pixel_map, raw->bpm_status, raw->bad_pixel_map_version )
        && putPixelMap( state.focusPixels, raw->focus_pixel_map, raw->fpm_status, raw->focus_pixel_map_version );
    pthread_mutex_unlock( &mlvObject->llrawproc_mutex );
    return put;
}

void ReceiptApplier::applyRawLevelsToRuntime(ReceiptSettings *receipt,
                                             mlvObject_t *mlvObject,
                                             processingObject_t *processingObject,
                                             bool resetUnsetToOriginal)
{
    if( !receipt || !mlvObject || !processingObject ) return;

    /* ---- Raw black / white levels ----
     * -1 = use file defaults (do not override in applyToMlv; restore file defaults when resetUnsetToOriginal is true).
     * RAW-LEVELS-AUTO-DETECT-1 r2 (adversary a054d98f A11): with Raw Fix OFF the GUI's level handlers apply the header
     * (getMlvOriginal*Level) whatever the receipt holds; batch applies the same pair, so an auto-corrected receipt
     * saved with Raw Fix off renders the same levels in both. */
    const bool rawFixOff = !receipt->rawFixesEnabled();
    const bool explicitBlack = !rawFixOff && receipt->rawBlack() != -1;
    const bool explicitWhite = !rawFixOff && receipt->rawWhite() != -1;
    const int origBlack = getMlvOriginalBlackLevel( mlvObject );
    const int origWhite = getMlvOriginalWhiteLevel( mlvObject );
    const int bppNative = getMlvBitdepth( mlvObject );
    int receiptRawBlackX10 = receipt->rawBlack();
    int receiptRawWhite = receipt->rawWhite();
    if( rawFixOff )
    {
        if( receiptRawBlackX10 != -1 || resetUnsetToOriginal ) receiptRawBlackX10 = origBlack * 10;
        if( receiptRawWhite != -1 || resetUnsetToOriginal ) receiptRawWhite = origWhite;
    }
    else if( resetUnsetToOriginal )
    {
        // Sentinel -1 restores original file header defaults unclamped (e.g. a 12-bit clip with header white 5000).
        if( receiptRawBlackX10 == -1 ) receiptRawBlackX10 = origBlack * 10;
        if( receiptRawWhite == -1 ) receiptRawWhite = origWhite;
    }
    /* RAW-LEVELS-AUTO-DETECT-1 r6 (pass 6 A6, 877fb79e): the GUI's RAW sliders span the clip's NATIVE range
     * (initRawBlackAndWhite: white 0 .. 2^bpp - 1, black x10 0 .. (2^bpp - 1) * 10), so a pasted 14-bit pair on a 12-bit
     * clip grades as the slider's end there; batch applies the same range to explicit overrides only (never to header
     * defaults restored from Raw Fix OFF or sentinel -1). */
    int whiteMax = -1;
    if( !rawFixOff )
    {
        if( bppNative >= 1 && bppNative <= 16 )
        {
            whiteMax = ( 2 << ( bppNative - 1 ) ) - 1;
            if( explicitWhite ) receiptRawWhite = std::max( 0, std::min( receiptRawWhite, whiteMax ) );
            if( explicitBlack ) receiptRawBlackX10 = std::max( 0, std::min( receiptRawBlackX10, whiteMax * 10 ) );
        }
    }
    const bool applyWhite = ( receiptRawWhite != -1 );
    const bool applyBlack = ( receiptRawBlackX10 != -1 );
    if( !applyWhite && !applyBlack ) return;

    int finalWhite = applyWhite ? receiptRawWhite : getMlvWhiteLevel( mlvObject );
    if( applyWhite && explicitWhite )
    {
        /* Clamp: white must be above black.
         * r6 (pass 6 A5, 877fb79e): the SAME clamp as the GUI's white handler (white >= black + 1, none with Raw Fix
         * off), so the literal header pair 2048/2049 reaches the runtime unchanged in both. */
        const double bl = applyBlack ? ( receiptRawBlackX10 / 10.0 )
                                     : static_cast<double>( getMlvBlackLevel( mlvObject ) );
        if( finalWhite <= bl + 1 ) finalWhite = static_cast<int>( bl + 1 );
        /* r6 pass 7 (b6d19a48 A2): the GUI's white slider then caps the raised white at its maximum (setValue clamps),
         * and the black handler lowers black below it: 1023.0 / 1023 on a 10-bit clip ends as 1022 / 1023 in both. */
        if( whiteMax > 0 && finalWhite > whiteMax ) finalWhite = whiteMax;
    }

    double finalBlack = applyBlack ? ( receiptRawBlackX10 / 10.0 )
                                   : static_cast<double>( getMlvBlackLevel( mlvObject ) );
    if( applyBlack && explicitBlack )
    {
        /* Clamp: black must be below white.
         * r6 (pass 6 A5): the GUI black handler's clamp (black <= white - 1, none with Raw Fix off). */
        if( finalBlack >= finalWhite - 1 )
            finalBlack = std::max( 0.0, static_cast<double>( finalWhite - 1 ) );
    }

    // Apply both levels to mlvObject, then rebuild the processing LUT ONCE atomically (processingSetBlackAndWhiteLevel
    // guards span <= 0 and clamps in double so degenerate/tight native pairs stay safe without mutating native levels).
    if( applyWhite ) setMlvWhiteLevel( mlvObject, finalWhite );
    if( applyBlack ) setMlvBlackLevel( mlvObject, finalBlack );
    processingSetBlackAndWhiteLevel( processingObject,
                                     applyBlack ? static_cast<float>( finalBlack ) : -1.0f,
                                     applyWhite ? finalWhite : -1,
                                     bppNative );
    llrpResetFpmStatus( mlvObject );
    llrpResetBpmStatus( mlvObject );
    /* RAW-LEVELS-AUTO-DETECT-1: the DNG black / white llrawproc publishes are re-derived from the levels just set
     * (the dual-ISO step above reset them from the header's). */
    llrpResetDngBWLevels( mlvObject );
}

// Evidence only. Hash each open MLV chunk, including split files, in decoder
// order. Hash the fixed-size digests together so chunk boundaries count.
// Never reopen by name: the path may have been replaced since the clip opened.
QString ReceiptApplier::sourceDigest(mlvObject_t *video)
{
    if( !video || !video->file || !video->main_file_mutex || video->filenum <= 0 ) return {};
    QCryptographicHash source( QCryptographicHash::Sha256 );
    QByteArray buffer( 1024 * 1024, Qt::Uninitialized );
    for( int i = 0; i < video->filenum; ++i )
    {
        QCryptographicHash chunk( QCryptographicHash::Sha256 );
        FILE *file = video->file[i];
        if( !file || pthread_mutex_lock( &video->main_file_mutex[i] ) != 0 ) return {};
        fpos_t position;
        const bool saved = fgetpos( file, &position ) == 0;
        bool ok = saved && fseek( file, 0, SEEK_SET ) == 0;
        bool any = false;
        while( ok )
        {
            const size_t n = fread( buffer.data(), 1, size_t(buffer.size()), file );
            if( n == 0 ) { ok = feof( file ) && !ferror( file ); break; }
            chunk.addData( QByteArray::fromRawData( buffer.constData(), int(n) ) );
            any = true;
        }
        if( saved && fsetpos( file, &position ) != 0 ) ok = false;
        pthread_mutex_unlock( &video->main_file_mutex[i] );
        if( !ok || !any ) return {};
        source.addData( chunk.result() );
    }
    return QString::fromLatin1( source.result().toHex() );
}

QString ReceiptApplier::rawFingerprint( mlvObject_t *clip )
{
    const auto *raw = clip->llrawproc;
    return QStringLiteral("fix=%1 iso=%2 valid=%3 pattern=%4 correction=%5 ev=%6 delta=%7 interp=%8 chroma=%9 black=%10 white=%11 mean23=%12 debayer=%13 alias=%14 blend=%15 avg=%16 disableAlias=%17")
        .arg( llrpGetFixRawMode( clip ) ).arg( llrpGetDualIsoMode( clip ) ).arg( llrpGetDualIsoValidity( clip ) )
        .arg( raw->diso_pattern ).arg( raw->diso_auto_correction ).arg( raw->diso_ev_correction )
        .arg( raw->diso_black_delta ).arg( llrpGetDualIsoInterpolationMethod( clip ) )
        .arg( llrpGetChromaSmoothMode( clip ) ).arg( getMlvBlackLevel( clip ) ).arg( getMlvWhiteLevel( clip ) )
        .arg( llrpGetDualIsoPlaybackForceMean23( clip ) ).arg( clip->use_amaze )
        .arg( raw->diso_alias_map ).arg( raw->diso_frblending ).arg( raw->diso_averaging )
        .arg( llrpGetDualIsoPlaybackForceDisableAliasMap( clip ) );
}

void ReceiptApplier::applyReceiptExrMode(bool checked, processingObject_t *processing)
{
    // Match MainWindow::on_checkBoxExrMode_toggled. The checkbox is inverted.
    if( checked ) processingDisableExr( processing );
    else processingEnableExr( processing );
}

QString ReceiptApplier::lookAssistMetadataDigest(const mlvObject_t *clip)
{
    // An index sidecar also supplies capture metadata. Match the packed MLV
    // headers used in the decode, camera balance and scene decisions. Use
    // original levels because the displayed clip can already have slider edits.
    QCryptographicHash hash( QCryptographicHash::Sha256 );
    auto append = [&]( const auto &header ) {
        hash.addData( QByteArray::fromRawData( reinterpret_cast<const char *>( &header ), sizeof(header) ) );
    };
    auto raw = clip->RAWI;
    raw.raw_info.black_level = clip->original_black_level;
    raw.raw_info.white_level = clip->original_white_level;
    append( clip->MLVI );
    append( raw );
    append( clip->RAWC );
    append( clip->IDNT );
    append( clip->RTCI );
    append( clip->EXPO );
    append( clip->LENS );
    append( clip->DISO );
    append( clip->WBAL );
    append( clip->DARK );
    append( clip->dark_frame_offset );
    // CURV is loaded by the block reader but can be absent on an index
    // reopen. Compare the entire zero-padded decoder table, never its address.
    const uint8_t hasCurve = clip->linearise_lut != nullptr;
    append( hasCurve );
    if( hasCurve )
        hash.addData( QByteArray::fromRawData(
            reinterpret_cast<const char *>( clip->linearise_lut ),
            MLV_LINEARISE_LUT_ENTRIES * sizeof( *clip->linearise_lut ) ) );
    return QString::fromLatin1( hash.result().toHex() );
}

bool ReceiptApplier::floorRecoveryBlocked(ReceiptSettings &grade)
{
    // The emergency exposure probe starts on the normal tonemapped pipeline.
    // It can only certify a grade whose remaining stages match that pipeline.
    // An empty transfer means the default. The GUI also saves it explicitly.
    const QString transfer = grade.transferFunction();
    const QString flat = QStringLiteral("0;0;1;0;");
    return grade.lutEnabled() || grade.filterEnabled()
        || grade.isGradientEnabled() || grade.vignetteStrength() != 0
        || ( !transfer.isEmpty() && transfer != QStringLiteral("(x < 0.0) ? 0 : pow(x / (1.0 + x), 1/3.15)") )
        || ( grade.profile() != 0 && grade.profile() != 2 )
        || ( grade.tonemap() != -1 && grade.tonemap() != 1 )
        || ( grade.gamut() != -1 && grade.gamut() != 0 ) || grade.gamma() != 315
        || !grade.allowCreativeAdjustments() || !grade.agx()
        || ( grade.camMatrixUsed() != -1 && grade.camMatrixUsed() != 1 )
        || grade.toningStrength() || grade.saturation() || grade.clarity() || grade.lightening()
        || grade.ds() != 20 || grade.dr() != 70 || grade.ls() != 0 || grade.lr() != 50
        || grade.hueVsHue() != flat || grade.hueVsSaturation() != flat
        || grade.hueVsLuminance() != flat || grade.lumaVsSaturation() != flat
        || grade.sharpen() || grade.shMasking() || grade.chromaBlur() || grade.isHighlightReconstruction()
        || grade.isChromaSeparation() || grade.denoiserStrength() || grade.rbfDenoiserLuma()
        || grade.rbfDenoiserChroma() || grade.grainStrength() || grade.caRed() || grade.caBlue()
        || grade.caDesaturate() || grade.vidStabEnabled();
}

QString ReceiptApplier::lookAssistVideoIndexDigest(const frame_index_t *index, size_t count)
{
    if( !index || !count ) return {};
    QCryptographicHash hash( QCryptographicHash::Sha256 );
    for( size_t i = 0; i < count; ++i )
    {
        // Hash fields in decode order. Struct padding can differ across opens.
        const auto &frame = index[i];
        const quint64 fields[] = { frame.frame_type, frame.chunk_num, frame.frame_number,
                                   frame.frame_size, frame.frame_offset, frame.frame_time, frame.block_offset };
        hash.addData( QByteArray::fromRawData( reinterpret_cast<const char *>( fields ), sizeof(fields) ) );
    }
    return QString::fromLatin1( hash.result().toHex() );
}

QString ReceiptApplier::frameDigest(const uint16_t *rgb, size_t samples)
{
    if( !rgb || !samples || samples > size_t( INT_MAX ) / sizeof(*rgb) ) return {};
    const auto bytes = QByteArray::fromRawData( reinterpret_cast<const char *>( rgb ),
                                               int( samples * sizeof(*rgb) ) );
    return QString::fromLatin1( QCryptographicHash::hash( bytes, QCryptographicHash::Sha256 ).toHex() );
}

QString ReceiptApplier::gradationDigest(const processingObject_t *p)
{
    if( !p ) return {};
    QCryptographicHash hash( QCryptographicHash::Sha256 );
    for( const auto *table : { p->gcurve_y, p->gcurve_r, p->gcurve_g, p->gcurve_b } )
        hash.addData( QByteArray::fromRawData( reinterpret_cast<const char *>(table), sizeof(p->gcurve_y) ) );
    // Analysis clones omit spatial masks. Include the active settings and
    // mask samples here so independently applied local edits cannot pass.
    auto addValue = [&]( const auto &value ) {
        hash.addData( QByteArray::fromRawData( reinterpret_cast<const char *>( &value ), sizeof(value) ) );
    };
    auto addMask = [&]( const auto *mask, size_t pixels ) {
        if( !mask || !pixels || pixels > size_t( INT_MAX ) / sizeof(*mask) ) return false;
        addValue( pixels );
        hash.addData( QByteArray::fromRawData( reinterpret_cast<const char *>( mask ),
                                              int( pixels * sizeof(*mask) ) ) );
        return true;
    };
    addValue( p->sh_masking );
    addValue( p->sharpen_bias );
    addValue( p->gradient_enable );
    if( p->gradient_enable )
    {
        addValue( p->gradient_exposure_stops );
        addValue( p->gradient_contrast );
        if( !addMask( p->gradient_mask, p->gradient_mask_pixels ) ) return {};
    }
    addValue( p->vignette_strength );
    if( p->vignette_strength && !addMask( p->vignette_mask, p->vignette_mask_pixels ) ) return {};
    return QString::fromLatin1( hash.result().toHex() );
}

void ReceiptApplier::clampToGuiRanges(ReceiptSettings *r)
{
    using namespace receipt_grade;
    if( !r ) return;
    r->setExposure( clampToSlider( r->exposure(), kExposureRange ) );
    r->setContrast( clampToSlider( r->contrast(), kContrastRange ) );
    r->setPivot( clampToSlider( r->pivot(), kPivotRange ) );
    /* sol r4b A1: temperature, tint, the deflicker target, vignette radius and the four CA values are left as
     * they are. setSliders puts them on their widgets and then calls the handler with the receipt value itself
     * (MainWindow.cpp on_horizontalSliderTemperature_valueChanged( receipt->temperature() ) and its siblings),
     * so the GUI processes the unclamped value. */
    r->setClarity( clampToSlider( r->clarity(), kClarityRange ) );
    r->setVibrance( clampToSlider( r->vibrance(), kVibranceRange ) );
    r->setSaturation( clampToSlider( r->saturation(), kSaturationRange ) );
    r->setDs( clampToSlider( r->ds(), kDsRange ) );
    r->setDr( clampToSlider( r->dr(), kDrRange ) );
    r->setLs( clampToSlider( r->ls(), kLsRange ) );
    r->setLr( clampToSlider( r->lr(), kLrRange ) );
    r->setLightening( clampToSlider( r->lightening(), kLighteningRange ) );
    r->setShadows( clampToSlider( r->shadows(), kShadowsRange ) );
    r->setHighlights( clampToSlider( r->highlights(), kHighlightsRange ) );
    r->setGradientExposure( clampToSlider( r->gradientExposure(), kGradientExposureRange ) );
    r->setGradientContrast( clampToSlider( r->gradientContrast(), kGradientContrastRange ) );
    r->setGradientAngle( clampToSlider( r->gradientAngle(), kGradientAngleRange ) );
    r->setGradientLength( clampToSlider( r->gradientLength(), kGradientLengthRange ) );
    r->setSharpen( clampToSlider( r->sharpen(), kSharpenRange ) );
    r->setShMasking( clampToSlider( r->shMasking(), kShMaskingRange ) );
    r->setChromaBlur( clampToSlider( r->chromaBlur(), kChromaBlurRange ) );
    r->setGamma( clampToSlider( r->gamma(), kGammaRange ) );
    r->setDenoiserStrength( clampToSlider( r->denoiserStrength(), kDenoiserStrengthRange ) );
    r->setRbfDenoiserLuma( clampToSlider( r->rbfDenoiserLuma(), kRbfLumaRange ) );
    r->setRbfDenoiserChroma( clampToSlider( r->rbfDenoiserChroma(), kRbfChromaRange ) );
    r->setRbfDenoiserRange( clampToSlider( r->rbfDenoiserRange(), kRbfRangeRange ) );
    r->setGrainStrength( clampToSlider( r->grainStrength(), kGrainStrengthRange ) );
    r->setGrainLumaWeight( clampToSlider( r->grainLumaWeight(), kGrainLumaWeightRange ) );

    r->setToningStrength( (uint8_t)clampToSlider( r->toningStrength(), kToningStrengthRange ) );
    r->setLutStrength( (uint8_t)clampToSlider( r->lutStrength(), kLutStrengthRange ) );
    r->setFilterStrength( clampToSlider( r->filterStrength(), kFilterStrengthRange ) );
    r->setVignetteStrength( clampToSlider( r->vignetteStrength(), kVignetteStrengthRange ) );
    r->setVignetteShape( clampToSlider( r->vignetteShape(), kVignetteShapeRange ) );
}
/* -----------------------------------------------------------------------
 * applyToMlv()
 *
 * Replicates the NET EFFECT of MainWindow::setSliders() on the
 * mlvObject_t / processingObject_t, bypassing the GUI signal chain.
 *
 * The code below is a faithful extraction of every C API call that
 * setSliders() triggers through its setToolButton*() → toolButton*Changed()
 * signal chain, plus the direct struct assignments for dual ISO.
 *
 * ORDERING matches setSliders() exactly.
 * ----------------------------------------------------------------------- */

bool ReceiptApplier::hasLiveDualIsoCalibration(ReceiptSettings &receipt)
{
    // Fast previews set autoCorrected without populating the HQ sliders.
    // Neither that flag nor a selected pattern proves a usable exposure.
    // The matcher accepts automatic EV (1) or a separation of at least 0.5 EV.
    return receipt.rawFixesEnabled() && ( receipt.dualIso() == 1 || receipt.dualIso() == 2 )
        && ( receipt.dualIsoEvCorrection() == 1 || receipt.dualIsoEvCorrection() <= -100 );
}

void ReceiptApplier::applyToMlv(ReceiptSettings *receipt,
                                 mlvObject_t *mlvObject,
                                 processingObject_t *processingObject,
                                 const rawlevels::Policy *rawLevels,
                                 DualIsoSelection selection,
                                 const std::function<bool()> &expired)
{
    const AnalysisIoScope io( expired );
    if( expired && expired() ) return;
    /* sol r3 A7: values outside a GUI slider's range grade as the slider's end, as in the GUI. */
    clampToGuiRanges( receipt );

    /* ---- Raw fixes enable/disable ---- */
    llrpSetFixRawMode( mlvObject, (int)receipt->rawFixesEnabled() );

    /* ---- Focus pixels ----
     * -1 = auto-detect (first load), else use receipt value */
    if( receipt->focusPixels() == -1 )
    {
        llrpSetFocusPixelMode( mlvObject, llrpDetectFocusDotFixMode( mlvObject ) );
    }
    else
    {
        llrpSetFocusPixelMode( mlvObject, receipt->focusPixels() );
    }
    llrpResetFpmStatus( mlvObject );
    llrpResetBpmStatus( mlvObject );

    /* ---- Focus pixels interpolation method ---- */
    llrpSetFocusPixelInterpolationMethod( mlvObject, receipt->fpiMethod() );

    /* ---- Bad pixels ---- */
    llrpSetBadPixelMode( mlvObject, receipt->badPixels() );
    llrpResetBpmStatus( mlvObject );

    /* ---- Bad pixels search method ---- */
    llrpSetBadPixelSearchMethod( mlvObject, receipt->bpsMethod() );
    llrpResetBpmStatus( mlvObject );

    /* ---- Bad pixels interpolation method ---- */
    llrpSetBadPixelInterpolationMethod( mlvObject, receipt->bpiMethod() );

    /* ---- Chroma smooth ----
     * Receipt stores toolButton index 0-3 which maps 1:1 to
     * CS_OFF=0, CS_2x2=1, CS_3x3=2, CS_5x5=3 enum values. */
    llrpSetChromaSmoothMode( mlvObject, receipt->chromaSmooth() );

    /* ---- Pattern noise ---- */
    llrpSetPatternNoiseMode( mlvObject, receipt->patternNoise() );

    /* ---- Upside down ---- */
    processingSetTransformation( processingObject, receipt->upsideDown() );

    /* ---- Vertical stripes ----
     * -1 = legacy uninitialized: default off (avoid clipped-sky column banding) */
    if( receipt->verticalStripes() == -1 )
    {
        llrpSetVerticalStripeMode( mlvObject, 0 );
    }
    else
    {
        llrpSetVerticalStripeMode( mlvObject, receipt->verticalStripes() );
    }
    llrpComputeStripesOn( mlvObject );
    llrpResetFpmStatus( mlvObject );
    llrpResetBpmStatus( mlvObject );

    /* ==== Dual ISO — complex logic faithfully extracted from setSliders() ==== */

    // Imports cannot inherit another clip's calibration. Only the private
    // decoder for this open clip can reuse an explicit live calibration.
    const int liveDualIsoMode = receipt->dualIso();
    const bool liveCalibration = selection == DualIsoSelection::LiveControls
        && hasLiveDualIsoCalibration( *receipt )
        && ( llrpGetDualIsoValidity( mlvObject ) == DISO_VALID || receipt->dualIsoForced() == DISO_FORCED );
    const int livePattern = receipt->dualIsoPattern();
    const int liveEv = receipt->dualIsoEvCorrection();
    const int liveBlack = receipt->dualIsoBlackDelta();
    mlvObject->llrawproc->analysis_calibration = {};
    receiptSanitizeClipLocalDualIsoState( receipt, mlvObject );
    if( liveCalibration )
    {
        receipt->setDualIsoAutoCorrected( 1 );
        receipt->setDualIsoPattern( livePattern );
        receipt->setDualIsoEvCorrection( liveEv );
        receipt->setDualIsoBlackDelta( liveBlack );
    }

    /* RAW-LEVELS-AUTO-DETECT-1: validate-and-fix the RAW levels into the receipt (the same resolver setSliders calls,
     * right after the same sanitizer). nullptr = no validation (tests, perf and other callers are unchanged). */
    if( rawLevels )
    {
        // An import can sample several frames. Preserve the import policy
        // and its own budget, checking the enclosing budget on every read.
        rawlevels::FrameReader reader;
        if( expired )
        {
            reader = [expired, read = rawlevels::defaultReader( mlvObject )]( uint32_t frame, uint16_t *pixels ) {
                return !expired() && read( frame, pixels );
            };
        }
        const auto resolution = rawlevels::resolveReceiptRawLevels( receipt, mlvObject, *rawLevels, reader );
        if( expired && expired() ) return;
        BatchLogger::out( QStringLiteral( "[BATCH] RAW_LEVELS %1\n" ).arg( rawlevels::formatRawLevelsFields( resolution ) ) );
    }

    /* Step 1: Resolve dualIsoForced (-1 = uninitialized) */
    if( receipt->dualIsoForced() == -1 )
    {
        receipt->setDualIsoForced( llrpGetDualIsoValidity( mlvObject ) );
    }
    else if( receipt->dualIsoForced() == DISO_FORCED
             && llrpGetDualIsoValidity( mlvObject ) == DISO_VALID )
    {
        receipt->setDualIsoForced( DISO_VALID );
    }
    else if( receipt->dualIsoForced() == DISO_VALID
             && llrpGetDualIsoValidity( mlvObject ) != DISO_VALID )
    {
        receipt->setDualIsoForced( DISO_FORCED );
    }

    /* Step 2: If forced, set validity flag */
    if( receipt->dualIsoForced() == DISO_FORCED )
    {
        llrpSetDualIsoValidity( mlvObject, 1 );
    }

    /* Step 3: Reset diso_auto_correction sign (matches GUI logic) */
    if( mlvObject->llrawproc->diso_auto_correction > 0 )
    {
        mlvObject->llrawproc->diso_auto_correction =
            -mlvObject->llrawproc->diso_auto_correction;
    }

    /* Step 4: Handle auto-corrected vs non-auto-corrected dual ISO */
    const int requestedDualIsoMode = receipt->dualIso();
    if( !receipt->dualIsoAutoCorrected() )
    {
        if( requestedDualIsoMode != 2 && receipt->dualIsoForced() == DISO_VALID )
        {
            /* Enable dual ISO if the two ISO levels actually differ */
            if( mlvObject->llrawproc->diso1 != mlvObject->llrawproc->diso2 )
            {
                receipt->setDualIso( 1 );
            }
            else
            {
                receipt->setDualIso( 0 );
            }
        }
        else if( requestedDualIsoMode != 2
              && !( requestedDualIsoMode == DISO_20BIT && receipt->dualIsoForced() == DISO_FORCED ) )
        {
            receipt->setDualIso( 0 );
        }

        if( receipt->dualIsoForced() == DISO_VALID || requestedDualIsoMode == 2 )
        {
            mlvObject->llrawproc->diso_pattern = 0;
            mlvObject->llrawproc->diso_auto_correction = -1;
            mlvObject->llrawproc->diso_ev_correction = 1;
            mlvObject->llrawproc->diso_black_delta = -1;
        }
        else
        {
            /* Not VALID — set pattern/ev/black to zeroed defaults
             * (mirrors the GUI setting combobox=0, sliders=0) */
            mlvObject->llrawproc->diso_pattern = 0;
            mlvObject->llrawproc->diso_ev_correction = 0;
            mlvObject->llrawproc->diso_black_delta = 0;
        }

        /* Forced overrides — after the above branches */
        if( receipt->dualIsoForced() == DISO_FORCED )
        {
            mlvObject->llrawproc->diso_pattern = 0;
            mlvObject->llrawproc->diso_auto_correction = -2;
            const int evSliderVal = receipt->dualIsoEvCorrection();
            const int bdSliderVal = receipt->dualIsoBlackDelta();
            if( requestedDualIsoMode == DISO_20BIT
             && ( evSliderVal == 1 || ( evSliderVal <= -100 && evSliderVal >= -1200 ) )
             && bdSliderVal >= -1 && bdSliderVal <= 100 )
            {
                mlvObject->llrawproc->diso_ev_correction = evSliderVal == 1 ? 1.0 : evSliderVal / 200.0;
                mlvObject->llrawproc->diso_black_delta = bdSliderVal;
            }
            else
            {
                mlvObject->llrawproc->diso_ev_correction = 1;
                mlvObject->llrawproc->diso_black_delta = -1;
            }
        }
    }
    else
    {
        /* Auto-corrected: apply receipt values through the same UI-to-core
         * mapping used by on_DualIsoPatternComboBox_currentIndexChanged,
         *  on_horizontalSliderDualIsoEvCorrection_valueChanged,
         *  on_horizontalSliderDualIsoBlackDelta_valueChanged) */
        mlvObject->llrawproc->diso_pattern =
            dualIsoCorePatternFromUiIndex( receipt->dualIsoPattern() );

        /* EV correction: receipt stores the slider int value.
         * Slider value 1 is special (triggers auto-correct toggle),
         * other values are divided by 200.0 for the actual EV offset. */
        int evSliderVal = receipt->dualIsoEvCorrection();
        if( evSliderVal != 1 )
        {
            mlvObject->llrawproc->diso_ev_correction = evSliderVal / 200.0;
        }
        else
        {
            /* Value 1 = toggle auto correction sign */
            mlvObject->llrawproc->diso_auto_correction =
                -mlvObject->llrawproc->diso_auto_correction;
        }

        /* Black delta: -1 is special (triggers auto-correct toggle),
         * other values are used directly. */
        int bdSliderVal = receipt->dualIsoBlackDelta();
        if( bdSliderVal != -1 )
        {
            mlvObject->llrawproc->diso_black_delta = bdSliderVal;
        }
        else
        {
            mlvObject->llrawproc->diso_auto_correction =
                -mlvObject->llrawproc->diso_auto_correction;
        }
    }

    /* Step 5: Set dual ISO mode and reset levels */
    if( selection == DualIsoSelection::LiveControls && liveDualIsoMode >= 0 && liveDualIsoMode <= 2 )
        receipt->setDualIso( liveDualIsoMode );
    llrpSetDualIsoMode( mlvObject, receipt->dualIso() );
    if( selection == DualIsoSelection::LiveControls && liveDualIsoMode == 2 )
    {
        // The disabled HQ controls do not describe the Fast row pattern.
        receipt->setDualIsoPattern( livePattern );
        mlvObject->llrawproc->diso_pattern = dualIsoCorePatternFromUiIndex( livePattern );
    }
    if( liveCalibration )
    {
        auto *raw = mlvObject->llrawproc;
        // Sentinel values ask the worker to calculate the missing component.
        // Do not reuse calibration it happened to compute on an earlier frame.
        raw->diso_ev_correction = liveEv == 1 ? 1.0 : liveEv / 200.0;
        raw->diso_black_delta = liveBlack;
        raw->diso_auto_correction = receipt->dualIsoForced() == DISO_FORCED ? -2 : -1;
        raw->analysis_calibration = { raw->diso_pattern, raw->diso_auto_correction,
                                      raw->diso_ev_correction, raw->diso_black_delta, 0, 0, 0 };
    }
    processingSetBlackAndWhiteLevel( mlvObject->processing,
                                     getMlvBlackLevel( mlvObject ),
                                     getMlvWhiteLevel( mlvObject ),
                                     getMlvBitdepth( mlvObject ) );
    llrpResetDngBWLevels( mlvObject );

    /* Step 6: Dual ISO interpolation / alias map / fullres blending */
    llrpSetDualIsoInterpolationMethod( mlvObject, receipt->dualIsoInterpolation() );
    llrpSetDualIsoAliasMapMode( mlvObject, receipt->dualIsoAliasMap() );
    llrpSetDualIsoFullResBlendingMode( mlvObject, receipt->dualIsoFrBlending() );

    /* ---- Deflicker target ---- */
    llrpSetDeflickerTarget( mlvObject, receipt->deflickerTarget() );

    /* ---- Dark frame ----
     * Load external dark frame file first (if valid), then set mode. */
    {
        QString dfName = receipt->darkFrameFileName();
        if( expired && expired() ) return;
        if( QFileInfo( dfName ).exists()
            && dfName.endsWith( QStringLiteral(".MLV"), Qt::CaseInsensitive ) )
        {
#ifdef Q_OS_UNIX
            QByteArray dfBytes = dfName.toUtf8();
#else
            QByteArray dfBytes = dfName.toLatin1();
#endif
            char errorMessage[256] = { 0 };
            if( expired && expired() ) return;
            int ret = llrpValidateExtDarkFrame( mlvObject, dfBytes.data(), errorMessage );
            if( !ret )
            {
                llrpInitDarkFrameExtFileName( mlvObject, dfBytes.data() );
                if( errorMessage[0] )
                {
                    BatchLogger::err( QStringLiteral("[BATCH] WARNING dark frame: %1\n")
                                          .arg( QString(errorMessage) ) );
                }
            }
            else
            {
                BatchLogger::err( QStringLiteral("[BATCH] WARNING dark frame rejected: %1\n")
                                      .arg( QString(errorMessage) ) );
                llrpFreeDarkFrameExtFileName( mlvObject );
            }
        }
        else
        {
            /* fable key3 B5: say so instead of turning the stage off silently. A rendered export refuses this
             * receipt before it gets here (ReceiptGradeApplier, "dark-frame-missing"). */
            if( receipt->darkFrameEnabled() == 1 )
                BatchLogger::err( QStringLiteral("[BATCH] WARNING dark frame file not found, subtraction off: %1\n")
                                      .arg( dfName ) );
            llrpFreeDarkFrameExtFileName( mlvObject );
        }

        /* Set dark frame mode (0=off, 1=ext, 2=int).
         * If ext/int requested but no dark frame available, force off. */
        int dfMode = receipt->darkFrameEnabled();
        if( dfMode == -1 )
        {
            /* Auto-detect: use internal dark frame if available */
            if( llrpGetDarkFrameIntStatus( mlvObject ) )
                dfMode = 2;
            else
                dfMode = 0;
        }
        if( dfMode > 0 && !llrpGetDarkFrameExtStatus( mlvObject )
                       && !llrpGetDarkFrameIntStatus( mlvObject ) )
        {
            dfMode = 0;
        }
        llrpSetDarkFrameMode( mlvObject, dfMode );

        /* Dark frame affects dual ISO correction — match GUI behavior */
        if( mlvObject->llrawproc->diso_auto_correction > 0 )
        {
            mlvObject->llrawproc->diso_auto_correction =
                -mlvObject->llrawproc->diso_auto_correction;
            mlvObject->llrawproc->diso_black_delta = -1;
        }
        llrpResetBpmStatus( mlvObject );
        llrpComputeStripesOn( mlvObject );
    }

    /* ---- Raw black / white levels ---- (shared canonical helper with Look Assist RevertBaseline) */
    applyRawLevelsToRuntime( receipt, mlvObject, processingObject, false );

    /* ---- AgX tonemap ----
     * Phase E7: previously the AgX gate in processing_can_use_basic_matrix_fast_path
     * returned false for AgX-on receipts, so the indirect path was taken regardless
     * of what the receipt requested -- which masked the fact that ReceiptApplier
     * never propagated <agx>0/1</agx> to the processing object. Now that AgX
     * receipts can use the direct8 fast path, the AgX flag must reach the
     * processing object verbatim, otherwise the runtime default of AgX=1 (set
     * in initProcessingObject) sticks regardless of what the user requested. */
    if( receipt->agx() )
    {
        processingEnableAgX( processingObject );
    }
    else
    {
        processingDisableAgX( processingObject );
    }

    /* Final cache reset — ensures all settings take effect on next frame read */
    resetMlvCache( mlvObject );
    resetMlvCachedFrame( mlvObject );
}

double ReceiptApplier::lookAssistRawThumbnailWhiteCeiling(mlvObject_t *mlvObject)
{
    if( !mlvObject ) return 255.0;
    if( mlvObject->llrawproc && llrpHQDualIso( mlvObject ) )
    {
        pthread_mutex_lock( &mlvObject->llrawproc_mutex );
        const int dngBlack = mlvObject->llrawproc->dng_black_level;
        const int dngWhite = mlvObject->llrawproc->dng_white_level;
        const int dngBitDepth = mlvObject->llrawproc->dng_bit_depth;
        pthread_mutex_unlock( &mlvObject->llrawproc_mutex );
        return lookAssistRawThumbnailWhiteCeiling8Bit( dngBlack, dngWhite, dngBitDepth );
    }
    const int rawBlack = static_cast<int>( getMlvBlackLevel( mlvObject ) );
    const int currentWhite = static_cast<int>( getMlvWhiteLevel( mlvObject ) );
    const int originalWhite = static_cast<int>( getMlvOriginalWhiteLevel( mlvObject ) );
    const int effectiveWhite = ( currentWhite > rawBlack && originalWhite > rawBlack )
                             ? qMin( currentWhite, originalWhite )
                             : ( currentWhite > rawBlack ? currentWhite : originalWhite );
    return lookAssistRawThumbnailWhiteCeiling8Bit( rawBlack, effectiveWhite, getMlvBitdepth( mlvObject ) );
}

bool ReceiptApplier::useManualDualIsoAnchor(mlvObject_t *video)
{
    // The hour and thumbnail govern recovery, never the choice of input frame.
    return video && video->llrawproc && video->LENS.aperture == 0
        && llrpGetDualIsoValidity( video ) != DISO_INVALID && video->path
        && QByteArray( video->path ).toLower().endsWith( ".mlv" );
}

bool ReceiptApplier::manualDaytime(mlvObject_t *video, const LookAssistStats &raw)
{
    return video && QDate::isValid( getMlvTmYear( video ), getMlvTmMonth( video ), getMlvTmDay( video ) )
        && lookAssistManualDaytimeCandidate( raw, getMlvTmHour( video ) );
}

bool ReceiptApplier::checkMixedLight(LookAssistWhiteBalanceRequest &request, const LookAssistStats &meter)
try
{
    if( !request.stats || request.patch.valid || meter.median != 0.0 || !request.renderTungstenBalance )
        return false;
    LookAssistRenderedPicture probe;
    if( !request.renderTungstenBalance( receipt_grade::exposureStops( 400 ),
                                        request.baseTemperature, request.baseTint, &probe )
     || !lookAssistDaytimeMixedLight( *request.stats, meter, probe ) )
        return false;
    request.renderTungstenBalance = LookAssistRenderBalanceFn();
    return true;
}
catch( ... ) { return false; }

static RecoveryModel readRecoveryModel( const std::function<bool()> &expired )
{
    const auto timedOut = [&]() { return expired && expired(); };
    if( !QCoreApplication::instance() ) return {};
    QFile file( QCoreApplication::applicationDirPath() + QStringLiteral("/look-assist-recovery.json") );
    if( timedOut() || !file.open( QIODevice::ReadOnly ) ) return {};
    if( timedOut() || file.size() > 4096 || timedOut() ) return {};
    const auto data = file.read(4097);
    if( timedOut() || data.size() > 4096 || !file.atEnd() || timedOut() ) return {};
    return RecoveryModel::parse( QJsonDocument::fromJson( data ).object() );
}

// A clone, and the flag of a thread whose analysis may not write what clips share. Both are given back on every way out, also when an
// allocation fails.
using AnalysisClone = std::unique_ptr<processingObject_t, decltype(&processingFreeClone)>;
struct ReadOnlyAnalysis
{
    const int previous = llrpSetIsolatedAnalysisSharedStateReadOnlyForCurrentThread( 1 );
    ReadOnlyAnalysis() = default;
    ~ReadOnlyAnalysis() { llrpSetIsolatedAnalysisSharedStateReadOnlyForCurrentThread( previous ); }
    ReadOnlyAnalysis( const ReadOnlyAnalysis & ) = delete;
    ReadOnlyAnalysis &operator=( const ReadOnlyAnalysis & ) = delete;
};

static RecoveryIlluminant measureRecoveryLight( mlvObject_t *video, processingObject_t *processing,
                                                int frame, int scale, int count,
                                                    const std::function<bool()> &expired )
{
    if( expired && expired() ) return {};
    std::unique_ptr<processingObject_t, decltype(&processingFreeClone)> clone(
        processingCloneForAnalysis( processing ), processingFreeClone );
    if( !clone ) return {};
    std::vector<uint16_t> rgb( size_t(count)*3 );
    mlv_processed_thumbnail_settings_t settings{};
    settings.flags = MLV_PROCESSED_THUMBNAIL_DISPLAY_LEVELS;
    if( expired && expired() ) return {};
    const int previous = llrpSetIsolatedAnalysisSharedStateReadOnlyForCurrentThread( 1 );
    const bool ok = prepare_area_average_downscale_thumnail_source_cachefree(
        video, frame, scale, 1, clone.get(), &settings, rgb.data() );
    llrpSetIsolatedAnalysisSharedStateReadOnlyForCurrentThread( previous );
    if( !ok ) return {};
    return recoveryIlluminant( rgb.data(), count, processingGetBlackLevel( clone.get() ) );
}

// Called on private receipt copies. The GUI can have changed state since
// the receipt was last saved, including turning a missing calibration off.
bool ReceiptApplier::snapshotLiveDarkFrame( ReceiptSettings &copy, mlvObject_t *video, const QString &path )
{
    const bool fixes = video && video->llrawproc && llrpGetFixRawMode( video );
    const int mode = fixes ? llrpGetDarkFrameMode( video ) : 0;
    if( mode != 1 || path != copy.darkFrameFileName() ) copy.setDarkFrameDigest( QString() );
    copy.setRawFixesEnabled( fixes );
    copy.setDarkFrameEnabled( mode );
    copy.setDarkFrameFileName( mode == 1 ? path : QString() );
    return mode == 1;
}

bool ReceiptApplier::matchesDarkFrame( ReceiptSettings &receipt, mlvObject_t *video )
{
    if( !receipt.rawFixesEnabled() || receipt.darkFrameEnabled() != 1
        || receipt.darkFrameDigest().isEmpty() ) return true;
    const auto digest = loadedDarkFrameDigest( video, true );
    return !digest.isEmpty() && receipt.darkFrameDigest() == QString::fromLatin1( digest.toHex() );
}

QByteArray ReceiptApplier::loadedDarkFrameDigest( mlvObject_t *video, bool loadIfNeeded )
{
    // Compare the actual subtraction inputs. A pathname can be renamed or
    // replaced after the active clip has retained a calibration in memory.
    if( !video || !video->llrawproc || pthread_mutex_trylock( &video->llrawproc_mutex ) != 0 )
        return {};
    struct Unlock
    {
        pthread_mutex_t *lock;
        ~Unlock() { pthread_mutex_unlock( lock ); }
    } unlock{ &video->llrawproc_mutex };
    const auto *raw = video->llrawproc;
    if( !raw->fix_raw || raw->dark_frame != 1 || !raw->dark_frame_filename ) return {};
    // As in llrawproc, load once under its mutex. Never open a file in the GUI delivery check.
    if( loadIfNeeded && df_init( video ) ) return {};
    return lockedDarkFrameDigest( video );
}

QByteArray ReceiptApplier::lockedDarkFrameDigest( const mlvObject_t *video )
{
    const auto *raw = video->llrawproc;
    if( !raw->fix_raw || raw->dark_frame != 1 ) return {};
    if( raw->dark_frame_loaded_mode != 1
     || !raw->dark_frame_filename || !raw->dark_frame_loaded_filename
     || std::strcmp( raw->dark_frame_filename, raw->dark_frame_loaded_filename ) != 0
     || !raw->dark_frame_data || !raw->dark_frame_size
     || raw->dark_frame_size != quint64( video->RAWI.xRes ) * video->RAWI.yRes * sizeof(uint16_t) )
        return {};
    QCryptographicHash hash( QCryptographicHash::Sha256 );
    hash.addData( QByteArray::number( raw->dark_frame_hdr.black_level ) + ':' );
    hash.addData( QByteArrayView( reinterpret_cast<const char *>( raw->dark_frame_data ), raw->dark_frame_size ) );
    return hash.result();
}

bool ReceiptApplier::recoverLookAssistFloor(
    ReceiptSettings &grade, mlvObject_t *video, processingObject_t *processing, int frame,
    int scale, int width, int height, const LookAssistStats &raw,
    const LookAssistStats &meter, const LookAssistPostSafetyInput &input,
    const QString &warning, bool mixedLight, const std::function<bool()> &expired)
{
    if( expired && expired() ) return false;
    if( !video || !processing || scale <= 0 || width <= 0 || height <= 0
     || width != getMlvWidth( video ) / scale || height != getMlvHeight( video ) / scale
     || qint64( width ) * height > INT_MAX / 3 ) return false;
    // The export installs these authored stages after the probe. Never
    // promote an exposure on evidence that cannot include their clipping.
    if( floorRecoveryBlocked( grade ) ) return false;
    const int minSamples = qMax( 32, width * height / 100 );
    const int originalK = grade.temperature() == -1 ? input.baseTemperature : grade.temperature();
    auto render = [&]( ReceiptSettings candidate, LookAssistStats *shown ) {
        if( expired && expired() ) return false;
        std::unique_ptr<processingObject_t, decltype(&processingFreeClone)> clone(
            processingCloneForAnalysis( processing ), processingFreeClone );
        if( !clone || !applyLookAssistGradeToProcessing( &candidate, clone.get() ) ) return false;
        applyReceiptExrMode( candidate.exrMode(), clone.get() );
        const int kelvin = candidate.temperature() == -1 ? input.baseTemperature : candidate.temperature();
        processingSetWhiteBalance( clone.get(), kelvin, candidate.tint() / 10.0 );
        QByteArray pixels( width * height * 3, Qt::Uninitialized );
        mlv_processed_thumbnail_settings_t settings{};
        settings.flags = MLV_PROCESSED_THUMBNAIL_DISPLAY_LEVELS;
        if( expired && expired() ) return false;
        if( !get_area_average_downscale_thumnail_with_processing_cachefree(
                video, frame, scale, 1, clone.get(), &settings,
                reinterpret_cast<unsigned char *>( pixels.data() ) ) ) return false;
        *shown = analyzeLookAssistThumbnail(
            reinterpret_cast<const unsigned char *>( pixels.constData() ), width, height );
        return true;
    };

    LookAssistStats shown;
    const int recovered = lookAssistRecoverFloorExposure(
        raw, meter, input, warning, grade.exposure(), minSamples,
        [&]( int exposure, LookAssistStats *result ) {
            ReceiptSettings candidate = grade;
            candidate.setExposure( exposure );
            if( !render( candidate, result ) ) return false;
            shown = *result;
            return true;
        } );
    if( recovered <= grade.exposure() ) return false;
    grade.setExposure( recovered );
    if( mixedLight && recovered == 400 && shown.median < 40.0
     && grade.shadows() == 0 && grade.highlights() == 0 )
    {
        tryRecoveryBalance( [&]()
        {
            ReceiptSettings candidate = grade;
            candidate.setShadows( 32 );
            candidate.setHighlights( -32 );
            LookAssistStats toned;
            if( render( candidate, &toned ) && lookAssistFloorToneImproves( shown, toned, minSamples, originalK ) )
            {
                grade.setShadows( candidate.shadows() );
                grade.setHighlights( candidate.highlights() );
                shown = toned;
            }
        } );
    }
    // A personal estimate is only a proposal after both the normal balance
    // and the original grade have failed. Never tune a successful flavor.
    if( mixedLight && originalK == 6000 && grade.tint() == 0 )
    {
        tryRecoveryBalance( [&]()
        {
            if( expired && expired() ) return;
            const auto model = readRecoveryModel( expired );
            if( model.excessiveWarmth( shown ) )
            {
                const auto light = measureRecoveryLight( video, processing, frame, scale, width*height, expired );
                if( expired && expired() ) return;
                ReceiptSettings candidate = grade;
                const int kelvin = model.candidate( light, originalK );
                candidate.setTemperature( kelvin );
                LookAssistStats check;
                bool accepted = false;
                for( int probeTint : { 0, 20, 40, 60 } )
                {
                    if( kelvin >= originalK ) break;
                    candidate.setTint( probeTint );
                    if( !render( candidate, &check ) ) break;
                    accepted = lookAssistFloorBalanceImproves( shown, check, minSamples, kelvin );
                    BatchLogger::out( QStringLiteral(
                        "[BATCH] LOOK_ASSIST recovery_wb linear=%1 gray=%2 white=%3 candidate=%4 tint=%5 accepted=%6 green=%7 magenta=%8\n" )
                        .arg( light.valid ).arg( light.gray ).arg( light.white ).arg( kelvin ).arg( probeTint )
                        .arg( accepted ).arg( check.greenArtifactRatio ).arg( check.magentaArtifactRatio ) );
                    if( accepted )
                    {
                        grade.setTemperature( kelvin );
                        grade.setTint( probeTint );
                        shown = check;
                        break;
                    }
                    // Positive tint can address measured green, never clipping or a blue shift.
                    if( check.greenArtifactRatio < 0.04 || check.magentaArtifactRatio >= 0.03
                     || check.channelClipHigh > 0.002 || check.aboveVideoWhite > 0.002 ) break;
                }
            }
        } );
    }
    BatchLogger::out( QStringLiteral(
        "[BATCH] LOOK_ASSIST exposure_probe exposure=%1 median=%2 p95=%3 p99=%4 visible=%5 aboveWhite=%6 channelClip=%7\n" )
        .arg( recovered ).arg( shown.median ).arg( shown.p95 ).arg( shown.p99 )
        .arg( shown.visibleSamples ).arg( shown.aboveVideoWhite ).arg( shown.channelClipHigh ) );
    return true;
}

int ReceiptApplier::lookAssistRecoveryIso(mlvObject_t *mlvObject)
{
    if( !mlvObject || !mlvObject->llrawproc || llrpGetDualIsoValidity( mlvObject ) != DISO_VALID ) return 0;
    return mlvObject->llrawproc->diso2;
}

// Resolve the as-shot sentinel before capture as well as restoration. A
// first batch solve on a manual Dual ISO clip has no setSliders() pass.
void ReceiptApplier::resolveLookAssistBaselineWhiteBalance(ReceiptSettings *receipt, mlvObject_t *clip)
{
    if( !receipt || !clip ) return;
    if( !receipt->lookAssistBaselineValid() )
    {
        if( receipt->temperature() == -1 && useManualDualIsoAnchor( clip ) )
        {
            int temperature = 6000, tint = 0;
            asShotWhiteBalanceControls( clip, &temperature, &tint );
            receipt->setTemperature( qBound( 2000, temperature, 10000 ) );
            receipt->setTint( qBound( -100, tint, 100 ) );
        }
        return;
    }
    int kelvin = receipt->lookAssistBaselineTemperature();
    int tint = receipt->lookAssistBaselineTint();
    if( kelvin == -1 ) asShotWhiteBalanceControls( clip, &kelvin, &tint );
    receipt->setLookAssistBaselineTemperature( qBound( 2000, kelvin, 10000 ) );
    receipt->setLookAssistBaselineTint( qBound( -100, tint, 100 ) );
}

bool ReceiptApplier::asShotWhiteBalanceControls(mlvObject_t *mlvObject, int *temperature, int *tint)
{
    if( !mlvObject || !temperature || !tint ) return false;

    // The ONE mode-aware decoder of WBAL (MainWindow::setWhiteBalanceFromMlv calls this; there is no
    // second copy). The header's contract: kelvin is valid only in WB_KELVIN and the wbgain_* neutral
    // only in WB_CUSTOM, so each field is read only in the mode that populates it. A stale custom-WB
    // slot under another mode is never consulted.
    *tint = 0;
    switch( getMlvWbMode( mlvObject ) )
    {
    case 6: // Custom: fit the retained neutral to the receipt controls (DNG sequences only)
    {
        *temperature = 6000;
        if( ( mlvObject->MLVI.videoClass & MLV_VIDEO_CLASS_FLAG_DNGSEQ ) == 0 ) break;
        int fittedTemperature = 6000;
        int fittedTint = 0;
        // Prefer the exact immutable open-time AsShotNeutral fit from the opened DNG sequence
        // so reopen WB matches per-frame delta anchoring without 1/1024 WBAL truncation drift.
        if( mlvObject->dng_sequence != nullptr )
        {
            if( getMlvDngOpenTimeWbAnchor( mlvObject, &fittedTemperature, &fittedTint ) )
            {
                *temperature = fittedTemperature;
                *tint = fittedTint;
            }
            break;
        }
        const double neutral[3] = {
            static_cast<double>( getMlvWbRgain( mlvObject ) ) / 1024.0,
            static_cast<double>( getMlvWbGgain( mlvObject ) ) / 1024.0,
            static_cast<double>( getMlvWbBgain( mlvObject ) ) / 1024.0
        };
        if( processingWhiteBalanceControlsForAsShotNeutral( neutral, &fittedTemperature, &fittedTint ) )
        {
            *temperature = fittedTemperature;
            *tint = fittedTint;
        }
        break;
    }
    case 1:  *temperature = 5200; break; // Sunny
    case 8:  *temperature = 7000; break; // Shade
    case 2:  *temperature = 6000; break; // Cloudy
    case 3:  *temperature = 3200; break; // Tungsten
    case 4:  *temperature = 4000; break; // Fluorescent
    case 5:  *temperature = 6000; break; // Flash
    case 9:  *temperature = static_cast<int>( getMlvWbKelvin( mlvObject ) ); break; // Kelvin
    case 0:  // Auto: the app default
    default: *temperature = 6000; break;
    }
    return true;
}

bool ReceiptApplier::processedThumbnailAtExposure(mlvObject_t *mlvObject,
                                                  int frameIndex,
                                                  int downscaleFactor,
                                                  int cpuCores,
                                                  double exposureStops,
                                                  unsigned char *outBuffer,
                                            const std::function<bool()> &expired)
{
    if( !mlvObject || !mlvObject->processing || !outBuffer || downscaleFactor <= 0 ) return false;

    processingObject_t *clone = processingCloneForAnalysis( mlvObject->processing );
    if( !clone ) return false;
    processingSetExposureStops( clone, exposureStops );
    const int rendered = !( expired && expired() ) && get_area_average_downscale_thumnail_with_processing(
        mlvObject, frameIndex, downscaleFactor, qMax( 1, cpuCores ), clone, nullptr, outBuffer );
    processingFreeClone( clone );
    return rendered != 0;
}

bool ReceiptApplier::lookAssistDisplayMeter(mlvObject_t *mlvObject,
                                            int analysisFrame,
                                            int downscaleFactor,
                                            int cpuCores,
                                            LookAssistStats *out,
                                            int *validSamples,
                                            const std::function<void(int completed, int total)> &progressCallback,
                                            const std::function<bool()> &cancelled)
{
    if( validSamples ) *validSamples = 0;
    if( !mlvObject || !mlvObject->processing || !out || downscaleFactor <= 0 ) return false;
    const int width = mlvObject->RAWI.xRes / downscaleFactor;
    const int height = mlvObject->RAWI.yRes / downscaleFactor;
    if( width <= 0 || height <= 0 ) return false;

    const AnalysisClone displayClone( processingCloneForAnalysis( mlvObject->processing ), processingFreeClone );
    if( !displayClone ) return false;

    mlv_processed_thumbnail_settings_t displaySettings;
    memset( &displaySettings, 0, sizeof( displaySettings ) );
    // DISPLAY_LEVELS (LOOK-ASSIST-ANALYSIS-TRUE-LEVELS-1): the meter's median IS the exposure answer, so it reads the
    // picture the display shows, not the judgement calibration (on HQ dual-ISO restricted-lossless clips 1.8 EV
    // brighter: the tracked fixtures metered median 88 / 86 where the display shows 33 / 31, and got exposure 13 / 16
    // instead of 154 / 163).
    displaySettings.flags = MLV_PROCESSED_THUMBNAIL_APPLY_EXPOSURE
                          | MLV_PROCESSED_THUMBNAIL_APPLY_SIMPLE_CONTRAST
                          | MLV_PROCESSED_THUMBNAIL_APPLY_SHADOWS
                          | MLV_PROCESSED_THUMBNAIL_APPLY_HIGHLIGHTS
                          | MLV_PROCESSED_THUMBNAIL_APPLY_VIBRANCE
                          | MLV_PROCESSED_THUMBNAIL_DISPLAY_LEVELS;

    const int totalFrames = static_cast<int>( getMlvFrames( mlvObject ) );
    const double samplePcts[3] = { 0.15, 0.5, 0.85 };
    QByteArray displayThumb;
    displayThumb.resize( width * height * 3 );
    LookAssistStats rendered[3];
    int renderedCount = 0;
    int valid = 0;

    for( int s = 0; s < 3; ++s )
    {
        if( cancelled && cancelled() ) return false;
        int sampleFrame = analysisFrame;
        if( totalFrames > 1 )
        {
            sampleFrame = static_cast<int>( samplePcts[s] * ( totalFrames - 1 ) );
            sampleFrame = qBound( 0, sampleFrame, totalFrames - 1 );
        }

        if( get_area_average_downscale_thumnail_with_processing_cachefree(
                mlvObject,
                sampleFrame,
                downscaleFactor,
                qMax( 1, cpuCores ),
                displayClone.get(),
                &displaySettings,
                reinterpret_cast<unsigned char *>( displayThumb.data() ) ) )
        {
            // Every rendered frame goes to the aggregate: a black (median 0) frame is not read for the exposure, but its
            // clipped pixels still count against the median-one lift (r4 adversary A1).
            rendered[renderedCount] = analyzeLookAssistThumbnail(
                reinterpret_cast<const unsigned char *>( displayThumb.constData() ),
                width,
                height );
            if( rendered[renderedCount].median > 0.0 ) ++valid;
            ++renderedCount;
        }

        if( progressCallback )
        {
            progressCallback( s + 1, totalFrames <= 1 ? 1 : 3 );
        }
        if( totalFrames <= 1 ) break;
    }

    if( validSamples ) *validSamples = valid > 0 ? valid : renderedCount;
    if( renderedCount <= 0 ) return false;

    *out = lookAssistDisplayMeterAggregate( rendered, renderedCount );
    return true;
}

bool ReceiptApplier::processedThumbnailAtBalance(mlvObject_t *mlvObject,
                                                 int frameIndex,
                                                 int downscaleFactor,
                                                 int cpuCores,
                                                 double exposureStops,
                                                 int temperature,
                                                 int tint,
                                                 bool isolated,
                                                 unsigned char *outBuffer,
                                                 bool displayLevels,
                                            const std::function<bool()> &expired)
{
    if( !mlvObject || !mlvObject->processing || !outBuffer || downscaleFactor <= 0 ) return false;

    processingObject_t *clone = processingCloneForAnalysis( mlvObject->processing );
    if( !clone ) return false;

    // Only the two things the analysis varies: the planned exposure in stops (as processedThumbnailAtExposure()
    // and every other Look Assist analysis render take it -- the patch search, the daylight corroboration,
    // so a picture rendered here is comparable with them) and the white balance under test. Everything else
    // is the live processing state, exactly as for those renders.
    mlv_processed_thumbnail_settings_t settings;
    memset( &settings, 0, sizeof( settings ) );
    settings.flags = MLV_PROCESSED_THUMBNAIL_APPLY_WHITE_BALANCE
                   | MLV_PROCESSED_THUMBNAIL_APPLY_EXPOSURE;
    if( displayLevels ) settings.flags |= MLV_PROCESSED_THUMBNAIL_DISPLAY_LEVELS;
    settings.white_balance_kelvin = temperature;
    settings.white_balance_tint = tint / 10.0;
    settings.exposure_stops = exposureStops;

    if( expired && expired() )
    {
        processingFreeClone( clone );
        return false;
    }
    int rendered = 0;
    if( isolated )
    {
        // Cache-free AND read-only on llrawproc: the raw read cannot prepare, search or version the shared pixel maps,
        // reset the force-search state or claim the stripe one-shot (it works on a per-thread shadow instead).
        const int previousReadOnly = llrpSetIsolatedAnalysisSharedStateReadOnlyForCurrentThread( 1 );
        rendered = get_area_average_downscale_thumnail_with_processing_cachefree(
            mlvObject, frameIndex, downscaleFactor, qMax( 1, cpuCores ), clone, &settings, outBuffer );
        llrpSetIsolatedAnalysisSharedStateReadOnlyForCurrentThread( previousReadOnly );
    }
    else
    {
        rendered = get_area_average_downscale_thumnail_with_processing(
            mlvObject, frameIndex, downscaleFactor, qMax( 1, cpuCores ), clone, &settings, outBuffer );
    }
    processingFreeClone( clone );
    return rendered != 0;
}

LookAssistRenderBalanceFn ReceiptApplier::lookAssistMeasureOnlyRenderer(mlvObject_t *mlvObject,
                                                                       int frameIndex,
                                                                       int downscaleFactor,
                                                                       int thumbWidth,
                                                                       int thumbHeight,
                                                                       int cpuCores,
                                            const std::function<bool()> &expired)
{
    return lookAssistBalanceRenderer( mlvObject, frameIndex, downscaleFactor, thumbWidth, thumbHeight, cpuCores, true, false, expired );
}

LookAssistRenderBalanceFn ReceiptApplier::lookAssistMeasureOnlyDisplayRenderer(mlvObject_t *mlvObject,
                                                                              int frameIndex,
                                                                              int downscaleFactor,
                                                                              int thumbWidth,
                                                                              int thumbHeight,
                                                                              int cpuCores,
                                            const std::function<bool()> &expired)
{
    return lookAssistBalanceRenderer( mlvObject, frameIndex, downscaleFactor, thumbWidth, thumbHeight, cpuCores, true, true, expired );
}

LookAssistRenderBalanceFn ReceiptApplier::lookAssistBalanceRenderer(mlvObject_t *mlvObject,
                                                              int frameIndex,
                                                              int downscaleFactor,
                                                              int thumbWidth,
                                                              int thumbHeight,
                                                              int cpuCores,
                                                              bool isolated,
                                                              bool displayLevels,
                                            const std::function<bool()> &expired)
try
{
    struct PreparedIsolatedSourceCache
    {
        std::mutex mutex;
        bool valid = false;
        int rawW = 0;
        int rawH = 0;
        int blackLevel = -1;
        int whiteLevel = -1;
        int disoMode = -1;
        int disoInterp = -1;
        int chromaSmooth = -1;
        processingObject_t *levelsClone = nullptr;
        std::vector<uint16_t> downscaledRgb16;

        ~PreparedIsolatedSourceCache()
        {
            if( levelsClone ) processingFreeClone( levelsClone );
        }
    };

    const auto preparedCache = isolated ? std::make_shared<PreparedIsolatedSourceCache>()
                                        : std::shared_ptr<PreparedIsolatedSourceCache>();

    const auto render = [=]( double exposureStops, int temperature, int tint, LookAssistRenderedPicture *out ) -> bool
    {
        if( ( expired && expired() ) || !out || thumbWidth <= 0 || thumbHeight <= 0 ) return false;
        out->rgb.assign( static_cast<size_t>( thumbWidth ) * static_cast<size_t>( thumbHeight ) * 3u, 0 );
        if( isolated && preparedCache && mlvObject && mlvObject->processing && downscaleFactor > 0 )
        {
            const int rawW = getMlvWidth( mlvObject );
            const int rawH = getMlvHeight( mlvObject );
            if( rawW / downscaleFactor == thumbWidth && rawH / downscaleFactor == thumbHeight )
            {
                std::lock_guard<std::mutex> lock( preparedCache->mutex );
                const int curBlack = getMlvBlackLevel( mlvObject );
                const int curWhite = getMlvWhiteLevel( mlvObject );
                const int curDiso = llrpGetDualIsoMode( mlvObject );
                const int curInterp = llrpGetDualIsoInterpolationMethod( mlvObject );
                const int curCs = llrpGetChromaSmoothMode( mlvObject );

                mlv_processed_thumbnail_settings_t settings;
                memset( &settings, 0, sizeof( settings ) );
                settings.flags = MLV_PROCESSED_THUMBNAIL_APPLY_WHITE_BALANCE
                               | MLV_PROCESSED_THUMBNAIL_APPLY_EXPOSURE;
                if( displayLevels ) settings.flags |= MLV_PROCESSED_THUMBNAIL_DISPLAY_LEVELS;
                settings.white_balance_kelvin = temperature;
                settings.white_balance_tint = tint / 10.0;
                settings.exposure_stops = exposureStops;

                const bool cacheMatches = preparedCache->valid
                                       && preparedCache->levelsClone != nullptr
                                       && preparedCache->rawW == rawW
                                       && preparedCache->rawH == rawH
                                       && preparedCache->blackLevel == curBlack
                                       && preparedCache->whiteLevel == curWhite
                                       && preparedCache->disoMode == curDiso
                                       && preparedCache->disoInterp == curInterp
                                       && preparedCache->chromaSmooth == curCs;
                if( !cacheMatches )
                {
                    preparedCache->valid = false;
                    if( preparedCache->levelsClone )
                    {
                        processingFreeClone( preparedCache->levelsClone );
                        preparedCache->levelsClone = nullptr;
                    }
                    preparedCache->levelsClone = processingCloneForAnalysis( mlvObject->processing );
                    preparedCache->downscaledRgb16.assign(
                        static_cast<size_t>( thumbWidth ) * static_cast<size_t>( thumbHeight ) * 3u, 0 );
                    int preparedOk = 0;
                    if( preparedCache->levelsClone && !( expired && expired() ) )
                    {
                        const int previousReadOnly = llrpSetIsolatedAnalysisSharedStateReadOnlyForCurrentThread( 1 );
                        preparedOk = prepare_area_average_downscale_thumnail_source_cachefree(
                            mlvObject,
                            frameIndex,
                            downscaleFactor,
                            qMax( 1, cpuCores ),
                            preparedCache->levelsClone,
                            &settings,
                            preparedCache->downscaledRgb16.data() );
                        llrpSetIsolatedAnalysisSharedStateReadOnlyForCurrentThread( previousReadOnly );
                    }
                    if( !preparedOk )
                    {
                        if( preparedCache->levelsClone )
                        {
                            processingFreeClone( preparedCache->levelsClone );
                            preparedCache->levelsClone = nullptr;
                        }
                        preparedCache->downscaledRgb16.clear();
                        return false;
                    }
                    preparedCache->rawW = rawW;
                    preparedCache->rawH = rawH;
                    preparedCache->blackLevel = curBlack;
                    preparedCache->whiteLevel = curWhite;
                    preparedCache->disoMode = curDiso;
                    preparedCache->disoInterp = curInterp;
                    preparedCache->chromaSmooth = curCs;
                    preparedCache->valid = true;
                }

                processingObject_t *clone = processingCloneForAnalysis( preparedCache->levelsClone );
                if( !clone ) return false;
                const int rendered = !( expired && expired() ) && render_area_average_downscale_thumnail_from_prepared_rgb16(
                    frameIndex,
                    rawW,
                    rawH,
                    downscaleFactor,
                    qMax( 1, cpuCores ),
                    clone,
                    preparedCache->levelsClone,
                    &settings,
                    preparedCache->downscaledRgb16.data(),
                    out->rgb.data() );
                processingFreeClone( clone );
                if( !rendered ) return false;
                out->width = thumbWidth;
                out->height = thumbHeight;
                out->downscaleFactor = downscaleFactor;
                out->stats = analyzeLookAssistThumbnail( out->rgb.data(), thumbWidth, thumbHeight );
                return out->stats.median > 0.0;
            }
        }
        if( expired && expired() ) return false;
        if( !processedThumbnailAtBalance( mlvObject, frameIndex, downscaleFactor, cpuCores, exposureStops,
                                          temperature, tint, isolated, out->rgb.data(), displayLevels, expired ) )
            return false;
        out->width = thumbWidth;
        out->height = thumbHeight;
        out->downscaleFactor = downscaleFactor;
        out->stats = analyzeLookAssistThumbnail( out->rgb.data(), thumbWidth, thumbHeight );
        return out->stats.median > 0.0;
    };
    return [render]( double stops, int kelvin, int tint, LookAssistRenderedPicture *out ) noexcept -> bool {
        try { return render( stops, kelvin, tint, out ); }
        catch( ... ) { return false; }
    };
}
catch( ... ) { return {}; }

bool ReceiptApplier::applyHeadlessLookAssist(ReceiptSettings *receipt,
                                             mlvObject_t *mlvObject,
                                             processingObject_t *processingObject,
                                             uint32_t analysisFrame,
                                             bool masterScenePass)
{
    return applyHeadlessLookAssist( receipt, mlvObject, processingObject, analysisFrame, masterScenePass, nullptr );
}

bool ReceiptApplier::applyHeadlessLookAssist(ReceiptSettings *receipt,
                                             mlvObject_t *mlvObject,
                                             processingObject_t *processingObject,
                                             uint32_t analysisFrame,
                                             bool masterScenePass, AnalysisResult *result,
                                             const QString &evidenceId,
                                             const std::function<bool()> &expired,
                                             CurveSampling curveSampling)
{
    const AnalysisIoScope io( expired );
    if( result ) *result = AnalysisResult{};
    const auto timedOut = [&]() { return expired && expired(); };
    if( timedOut() ) return false;
    static const bool s_noLookAssist =
        qEnvironmentVariableIntValue( "MLVAPP_NO_LOOK_ASSIST" ) != 0;
    if( s_noLookAssist || !receipt || !mlvObject || !processingObject || !receipt->lookAssistEnabled() )
    {
        if( receipt )
            receipt->setLookAssistBaselineValid( false );
        // Look Assist is off for this receipt: a Film curve it laid earlier is not a grade anyone asked for now.
        if( receipt && !receipt->lookAssistEnabled() )
            restoreHeadlessLookAssistGradationCurve( receipt );
        BatchLogger::out( QStringLiteral(
            "[BATCH] LOOK_ASSIST skip env_disabled=%1 receipt=%2 mlv=%3 enabled=%4\n" )
            .arg( s_noLookAssist ? QStringLiteral("true") : QStringLiteral("false") )
            .arg( receipt ? QStringLiteral("true") : QStringLiteral("false") )
            .arg( mlvObject ? QStringLiteral("true") : QStringLiteral("false") )
            .arg( receipt && receipt->lookAssistEnabled()
                  ? QStringLiteral("true")
                  : QStringLiteral("false") ) );
        return false;
    }

    const int totalFrames = static_cast<int>( getMlvFrames( mlvObject ) );
    if( totalFrames <= 0 )
    {
        receipt->setLookAssistBaselineValid( false );
        BatchLogger::err( QStringLiteral("[BATCH] WARNING LOOK_ASSIST skipped: clip has no frames\n") );
        return false;
    }
    const int frameIndex = qBound( 0,
                                   static_cast<int>( analysisFrame ),
                                   totalFrames - 1 );

    // The receipt's raw levels as they were on entry, before the baseline restore below rewrites them: a skip gives these
    // back, so the receipt agrees with the live levels it restores (adversary A4 on 16d54744).
    const int entryReceiptRawBlack = receipt->rawBlack();
    const int entryReceiptRawWhite = receipt->rawWhite();

    resolveLookAssistBaselineWhiteBalance( receipt, mlvObject );
    if( receipt->lookAssistBaselineValid() )
        restoreHeadlessLookAssistBaseline( receipt );
    else
        captureHeadlessLookAssistBaseline( receipt, mlvObject );

    HeadlessRawLevels levelsBeforeAutoFix = captureHeadlessRawLevels( receipt, mlvObject, processingObject );
    levelsBeforeAutoFix.receiptBlack = entryReceiptRawBlack;
    levelsBeforeAutoFix.receiptWhite = entryReceiptRawWhite;
    applyHeadlessRawLevelsAutoFix( receipt, mlvObject, processingObject );

    // The flavor: MLVAPP_LOOK_ASSIST_FLAVOR (runs) over the receipt's lookAssistFlavor element; neither = Classic.
    // It shapes the sliders only: the scene verdict and the white-balance decision below are the same for both.
    const LookAssistFlavorSelection flavorSelection = lookAssistSelectFlavor(
        lookAssistFlavorEnvironmentValue(), receipt->lookAssistFlavor(), QString() );
    LookAssistFlavor flavor = flavorSelection.flavor;
    if( flavorSelection.unknownValue && !masterScenePass )
        BatchLogger::err( QStringLiteral(
            "[BATCH] WARNING LOOK_ASSIST unknown flavor '%1' from %2; using classic\n" )
            .arg( flavorSelection.rejectedValue )
            .arg( flavorSelection.source ) );

    const int raw_w = mlvObject->RAWI.xRes;
    const int raw_h = mlvObject->RAWI.yRes;
    if( raw_w <= 0 || raw_h <= 0 )
    {
        receipt->setLookAssistBaselineValid( false );
        BatchLogger::err( QStringLiteral(
            "[BATCH] WARNING LOOK_ASSIST skipped: invalid raw size width=%1 height=%2\n" )
            .arg( raw_w )
            .arg( raw_h ) );
        restoreHeadlessRawLevels( levelsBeforeAutoFix, receipt, mlvObject, processingObject );
        return false;
    }

    int downscaleFactor = 8;
    if( raw_w > 4000 || raw_h > 2500 ) downscaleFactor = 12;
    else if( raw_w > 2800 || raw_h > 1900 ) downscaleFactor = 10;
    else if( raw_w > 1800 || raw_h > 1200 ) downscaleFactor = 8;
    else downscaleFactor = 6;

    const int width = raw_w / downscaleFactor;
    const int height = raw_h / downscaleFactor;
    if( width <= 0 || height <= 0 )
    {
        receipt->setLookAssistBaselineValid( false );
        BatchLogger::err( QStringLiteral(
            "[BATCH] WARNING LOOK_ASSIST skipped: invalid thumbnail size downscale=%1 width=%2 height=%3\n" )
            .arg( downscaleFactor )
            .arg( width )
            .arg( height ) );
        restoreHeadlessRawLevels( levelsBeforeAutoFix, receipt, mlvObject, processingObject );
        return false;
    }

    QByteArray thumbnail;
    thumbnail.resize( width * height * 3 );
    if( timedOut() ) return false;
    get_area_average_downscale_raw_thumnail(
        mlvObject,
        frameIndex,
        downscaleFactor,
        reinterpret_cast<unsigned char *>( thumbnail.data() ) );

    LookAssistStats stats = analyzeLookAssistThumbnail(
        reinterpret_cast<const unsigned char *>( thumbnail.constData() ),
        width,
        height );
    if( stats.median <= 0.0 )
    {
        receipt->setLookAssistBaselineValid( false );
        BatchLogger::err( QStringLiteral(
            "[BATCH] WARNING LOOK_ASSIST skipped: empty analysis stats frame=%1 width=%2 height=%3\n" )
            .arg( frameIndex )
            .arg( width )
            .arg( height ) );
        restoreHeadlessRawLevels( levelsBeforeAutoFix, receipt, mlvObject, processingObject );
        return false;
    }

    lookAssistSetSceneEv100( &stats,
                             mlvObject->EXPO.isoValue,
                             static_cast<double>( mlvObject->EXPO.shutterValue ),
                             mlvObject->LENS.aperture,
                             lookAssistRecoveryIso( mlvObject ) );
    {
        int asShotTemperature = 6000;
        int asShotTint = 0;
        const bool hasAsShot = asShotWhiteBalanceControls( mlvObject, &asShotTemperature, &asShotTint );
        lookAssistSetAsShotWhiteBalance( &stats, hasAsShot, asShotTemperature, asShotTint );
    }
    RecoveryMeterExr meterExr( processingObject, manualDaytime( mlvObject, stats ), receipt->exrMode() );
    // Colour comes from the rendered picture whenever the RAW thumbnail is a flat floor. The same
    // rendered picture also decides whether the recorded exposure may call the scene daylight.
    const int colorDownscaleFactor = lookAssistIsFlatFloorRawThumbnail( stats )
                                   ? qMax( 3, downscaleFactor / 3 )
                                   : downscaleFactor;
    const int colorWidth = raw_w / colorDownscaleFactor;
    const int colorHeight = raw_h / colorDownscaleFactor;
    QByteArray processedThumbnail;
    auto renderProcessed = [&]( double exposureStops, LookAssistStats *out ) -> bool
    {
        if( colorWidth <= 0 || colorHeight <= 0 ) return false;
        processedThumbnail.resize( colorWidth * colorHeight * 3 );
        unsigned char *processedOut = reinterpret_cast<unsigned char *>( processedThumbnail.data() );
        if( timedOut() ) return false;
        if( !processedThumbnailAtExposure( mlvObject, frameIndex, colorDownscaleFactor, 1, exposureStops, processedOut, expired ) )
            return false;
        *out = analyzeLookAssistThumbnail( reinterpret_cast<const unsigned char *>( processedThumbnail.constData() ),
                                           colorWidth, colorHeight );
        return true;
    };
    // The master pass gives the recorded exposure no say: no picture evidence is asked for, so the scene is
    // the one master classified (daylight needs the evidence).
    // Not const: the window-lit check below may make a night verdict the daylight class (the GUI does the same).
    LookAssistScene scene = resolveLookAssistScene(
        &stats, masterScenePass ? LookAssistRenderFn() : LookAssistRenderFn( renderProcessed ) );
    // Observation only: how the verdict was reached, appended to the "applied" line. The headless applier has no
    // night post-balance walk and no display meter, so those stay at their defaults.
    LookAssistDecisionTrace decisionTrace;
    decisionTrace.pictureEvidenceAsked = !masterScenePass;
    const bool processedColorWanted = lookAssistShouldAnalyzeProcessedColor( scene, stats );
    const bool canAnalyzeProcessedColor =
        processedColorWanted && colorWidth > 0 && colorHeight > 0;
    bool chromaSmoothAutoApplied = false;
    if( canAnalyzeProcessedColor
     && receipt->chromaSmooth() == 0
     && headlessRestrictedLosslessDualIsoOutputWhiteLevel( receipt, mlvObject )
        > getMlvWhiteLevel( mlvObject ) )
    {
        receipt->setChromaSmooth( 1 );
        llrpSetChromaSmoothMode( mlvObject, 1 );
        llrpResetFpmStatus( mlvObject );
        llrpResetBpmStatus( mlvObject );
        chromaSmoothAutoApplied = true;
    }

    LookAssistStats processedColorStats;
    bool useProcessedColorStats = false;
    double colorAnalysisExposureLiftStops = 0.0;
    if( canAnalyzeProcessedColor )
    {
        processedThumbnail.resize( colorWidth * colorHeight * 3 );
        unsigned char *processedOut = reinterpret_cast<unsigned char *>( processedThumbnail.data() );
        bool renderedAtPresetExposure = false;
        if( scene != LookAssistScene::Night )
        {
            // Daylight: judge colour at the scene's own lift (the night
            // path keeps the receipt's current exposure, exactly as before).
            const double presetStops =
                presetForLookAssistScene( scene, stats, nullptr, nullptr, flavor ).exposure / 100.0;
            if( timedOut() ) return false;
            renderedAtPresetExposure = processedThumbnailAtExposure(
                mlvObject, frameIndex, colorDownscaleFactor, 1, presetStops, processedOut, expired );
        }
        bool processedRendered = renderedAtPresetExposure;
        if( !renderedAtPresetExposure )
        {
            if( timedOut() ) return false;
            processedRendered = get_area_average_downscale_thumnail(
                mlvObject,
                frameIndex,
                colorDownscaleFactor,
                1,
                processedOut ) != 0;
        }
        processedColorStats = analyzeLookAssistThumbnail(
            reinterpret_cast<const unsigned char *>( processedThumbnail.constData() ),
            colorWidth,
            colorHeight );
        const int minColorBalanceSamples = qMax( 32, ( colorWidth * colorHeight ) / 100 );
        // Dark flat-floor Dual-ISO Night clips can render near-black at unlifted exposure (median ~13, p95 ~33),
        // leaving too few neutral samples (>= luma 20) and no patch pixels (>= luma 70). Lift the analysis-only
        // processed thumbnail into readable midtones so colour balance and AWB patch search read real Dual-ISO pixels.
        if( !renderedAtPresetExposure && processedRendered )
        {
            const double liftStops =
                lookAssistFlatFloorColorAnalysisLiftStops( stats, processedColorStats, minColorBalanceSamples );
            if( liftStops > 0.0 )
            {
                QByteArray liftedThumbnail;
                liftedThumbnail.resize( colorWidth * colorHeight * 3 );
                const double liftedStops = mlvObject->processing->exposure_stops + liftStops;
                if( timedOut() ) return false;
                if( processedThumbnailAtExposure( mlvObject, frameIndex, colorDownscaleFactor, 1, liftedStops,
                                                  reinterpret_cast<unsigned char *>( liftedThumbnail.data() ), expired ) )
                {
                    const LookAssistStats liftedStats = analyzeLookAssistThumbnail(
                        reinterpret_cast<const unsigned char *>( liftedThumbnail.constData() ),
                        colorWidth,
                        colorHeight );
                    if( lookAssistShouldAdoptLiftedColorAnalysis( processedColorStats, liftedStats, minColorBalanceSamples ) )
                    {
                        processedThumbnail.swap( liftedThumbnail );
                        processedColorStats = liftedStats;
                        colorAnalysisExposureLiftStops = liftStops;
                    }
                }
            }
        }
        // r3 adversary pass 5 A1 sibling (same rule as the GUI): an unrendered buffer is never the measurement.
        useProcessedColorStats =
            processedRendered &&
            processedColorStats.median > 0.0 &&
            processedColorStats.balanceSamples >= minColorBalanceSamples;
        lookAssistSetProcessedChromaStats( &stats, processedRendered, processedColorStats, minColorBalanceSamples );
    }

    // The same display-space exposure meter the GUI runs, at every playback scale: batch export lands on the
    // exposure the app would.
    LookAssistStats displayStats;
    int displayMeterSamples = 0;
    if( timedOut() ) return false;
    const bool displayStatsValid = lookAssistDisplayMeter(
        mlvObject, frameIndex, downscaleFactor, 1, &displayStats, &displayMeterSamples, {}, expired );
    if( timedOut() ) return false;
    if( displayStatsValid )
    {
        decisionTrace.displayMeterRan = true;   // batch has no playback, so playback_scale stays NA
        BatchLogger::out( QStringLiteral( "[BATCH] LOOK_ASSIST display_meter %1\n" )
            .arg( lookAssistDisplayMeterLogFields( displayMeterSamples, displayStats, frameIndex ) ) );
    }

    LookAssistPreset preset = presetForLookAssistScene(
        scene,
        stats,
        useProcessedColorStats ? &processedColorStats : nullptr,
        displayStatsValid ? &displayStats : nullptr,
        flavor, receipt->lookAssistDynamic() );
    const int baseTemperature = receipt->temperature() == -1
                              ? 6000
                              : qBound( 2000, receipt->temperature(), 10000 );
    const int baseTint = qBound( -100, receipt->tint(), 100 );
    // The balance the live processing object held on entry. This is the first write to it; a fallback to master's pass
    // puts it back, so that pass renders its picture at the balance master renders it at, not at the receipt's.
    const double entryKelvin = processingGetWhiteBalanceKelvin( processingObject );
    const double entryRenderTint = processingGetWhiteBalanceTint( processingObject );
    processingSetWhiteBalance( processingObject, baseTemperature, baseTint / 10.0 );

    const unsigned char *autoWbThumbnail =
        useProcessedColorStats
        ? reinterpret_cast<const unsigned char *>( processedThumbnail.constData() )
        : reinterpret_cast<const unsigned char *>( thumbnail.constData() );
    const int autoWbWidth = useProcessedColorStats ? colorWidth : width;
    const int autoWbHeight = useProcessedColorStats ? colorHeight : height;
    const int autoWbDownscaleFactor = useProcessedColorStats
                                    ? colorDownscaleFactor
                                    : downscaleFactor;
    const double autoWbMaxChannelCeiling = useProcessedColorStats
        ? 255.0
        : lookAssistRawThumbnailWhiteCeiling( mlvObject );
    const LookAssistAutoWhiteBalancePatch autoWbPatch =
        findLookAssistAutoWhiteBalancePatch(
            autoWbThumbnail,
            autoWbWidth,
            autoWbHeight,
            autoWbDownscaleFactor,
            raw_w,
            raw_h,
            autoWbMaxChannelCeiling );

    // The one white-balance decision, shared with the GUI (sync and async): solve -> stability ->
    // damping -> as-shot prior -> clamp. Nothing here re-implements any step.
    LookAssistWhiteBalanceRequest wbRequest;
    wbRequest.stats = &stats;
    wbRequest.colorStats = useProcessedColorStats ? &processedColorStats : nullptr;
    // The colour pictures were rendered at the scene's own lift; the daylight patch gates judge them there, and the
    // metered exposure is only what gets applied.
    if( displayStatsValid )
        wbRequest.analysisExposure = presetForLookAssistScene( scene, stats, nullptr, nullptr, flavor ).exposure;
    wbRequest.scene = scene;
    wbRequest.patch = autoWbPatch;
    wbRequest.solvedOnProcessedPicture = useProcessedColorStats;
    wbRequest.colorAnalysisExposureLiftStops = colorAnalysisExposureLiftStops;
    wbRequest.baseTemperature = baseTemperature;
    wbRequest.baseTint = baseTint;
    // Corroborated daylight without a trusted patch is balanced from the rendered picture (same shared
    // refinement as the GUI; the render is the same cache-backed one, single-threaded here).
    wbRequest.rawWidth = raw_w;
    wbRequest.rawHeight = raw_h;
    wbRequest.renderBalance = lookAssistBalanceRenderer( mlvObject, frameIndex, colorDownscaleFactor,
                                                   colorWidth, colorHeight, 1, false, false, expired );
    wbRequest.rotated180 = ( processingObject && processingObject->transformation == TR_ROT180 );
    wbRequest.masterScenePass = masterScenePass;
    if( !masterScenePass )
    {
        wbRequest.renderTungstenBalance = lookAssistMeasureOnlyDisplayRenderer( mlvObject, frameIndex, colorDownscaleFactor,
                                                                                colorWidth, colorHeight, 1, expired );
    }
    const bool manualDaytime = !masterScenePass && scene == LookAssistScene::Night
        && displayStatsValid && ReceiptApplier::manualDaytime( mlvObject, stats );
    // One balance search may issue several independent candidate renders.
    const auto guardRenderer = [&]( LookAssistRenderBalanceFn &render ) {
        if( !expired || !render ) return;
        render = [expired, next = render]( double ev, int k, int tint, LookAssistRenderedPicture *out ) {
            return !expired() && next( ev, k, tint, out );
        };
    };
    guardRenderer( wbRequest.renderBalance );
    guardRenderer( wbRequest.renderTungstenBalance );
    const bool mixedLight = manualDaytime && checkMixedLight( wbRequest, displayStats );
    // [Jun-9 WB RESTORE] live solver (was findMlvWhiteBalanceIsolated); same signature.
    // Batch CLI is single-threaded so the live solver is safe here.
    if( timedOut() ) return false;
    const LookAssistWhiteBalanceResolution wb = resolveLookAssistWhiteBalance(
        wbRequest,
        [&]( int rawX, int rawY, int *solvedTemperature, int *solvedTint )
        {
            const int solved = !timedOut() && findMlvWhiteBalanceAtAnalysisLevels( mlvObject, static_cast<uint64_t>( frameIndex ), rawX, rawY,
                                                                    solvedTemperature, solvedTint, 0 );
            if( !solved && solvedTemperature )
            {
                *solvedTemperature = kLookAssistWhiteBalanceRejectedTemp;
            }
        },
        &preset );
    if( wb.tungstenRefineAttempted )
    {
        BatchLogger::out( QStringLiteral(
            "[BATCH] LOOK_ASSIST tungsten_refine frame=%1 refined=%2 reason=%3 renders=%4 warmFraction=%5 "
            "baseSamples=%6 finalSamples=%7 candidateBalance=%8/%9 finalBalance=%10/%11\n" )
            .arg( frameIndex )
            .arg( wb.tungstenRefined ? QStringLiteral("true") : QStringLiteral("false") )
            .arg( wb.tungstenRefineReason )
            .arg( wb.tungstenRefineRenders )
            .arg( wb.tungstenRefineWarmFraction, 0, 'f', 3 )
            .arg( wb.tungstenRefineBaseSamples )
            .arg( wb.tungstenRefineFinalSamples )
            .arg( wb.candidateTemperature )
            .arg( wb.candidateTint )
            .arg( wb.temperature )
            .arg( wb.tint ) );
    }
    if( wb.coolDaylightRescueAttempted )
    {
        BatchLogger::out( QStringLiteral(
            "[BATCH] LOOK_ASSIST cool_daylight_rescue frame=%1 rescued=%2 reason=%3 renders=%4 baseCool=%5 verifyCool=%6 "
            "candidateBalance=%7/%8 finalBalance=%9/%10\n" )
            .arg( frameIndex )
            .arg( wb.coolDaylightRescued ? QStringLiteral("true") : QStringLiteral("false") )
            .arg( wb.coolDaylightRescueReason )
            .arg( wb.coolDaylightRescueRenders )
            .arg( wb.coolDaylightBaseCoolFraction, 0, 'f', 3 )
            .arg( wb.coolDaylightVerifyCoolFraction, 0, 'f', 3 )
            .arg( wb.candidateTemperature )
            .arg( wb.candidateTint )
            .arg( wb.temperature )
            .arg( wb.tint ) );
    }
    if( wb.fluorescentRefineAttempted )
    {
        BatchLogger::out( QStringLiteral(
            "[BATCH] LOOK_ASSIST fluorescent_refine frame=%1 refined=%2 reason=%3 renders=%4 "
            "candidateBalance=%5/%6 finalBalance=%7/%8\n" )
            .arg( frameIndex )
            .arg( wb.fluorescentRefined ? QStringLiteral("true") : QStringLiteral("false") )
            .arg( wb.fluorescentRefineReason )
            .arg( wb.fluorescentRefineRenders )
            .arg( wb.candidateTemperature )
            .arg( wb.candidateTint )
            .arg( wb.temperature )
            .arg( wb.tint ) );
    }
    if( wb.legacyBalance && !masterScenePass )
    {
        BatchLogger::out( QStringLiteral(
            "[BATCH] LOOK_ASSIST daylight_fallback_to_master frame=%1 reason=%2 refusedAtBase=%3 initialPatchBaseChroma=%4 initialPatchFinalChroma=%5\n" )
            .arg( frameIndex )
            .arg( wb.initialPatchRefused ? QStringLiteral("initial_patch_unverified") : QStringLiteral("no_verified_surface") )
            .arg( ( wb.refineRefusedAtBase || wb.initialPatchRefusedAtBase ) ? QStringLiteral("true") : QStringLiteral("false") )
            .arg( wb.initialPatchBaseChroma, 0, 'f', 1 )
            .arg( wb.initialPatchFinalChroma, 0, 'f', 1 ) );
        // Corroborated daylight that neither an accepted patch nor a VERIFIED surface backs: the verdict is not
        // trusted, so the clip gets MASTER's analysis from the top (its scene verdict, exposure, colour source
        // and balance), never the as-shot prior. Undo the auto chroma smoothing the daylight verdict switched
        // on; the baseline restore at the top of the next pass puts the receipt back.
        if( chromaSmoothAutoApplied )
        {
            const int chromaSmoothBefore = qBound( 0, receipt->lookAssistBaselineChromaSmooth(), 3 );
            receipt->setChromaSmooth( chromaSmoothBefore );
            llrpSetChromaSmoothMode( mlvObject, chromaSmoothBefore );
            llrpResetFpmStatus( mlvObject );
            llrpResetBpmStatus( mlvObject );
        }
        // Put back the white balance the base write above changed. The setter keeps the stored (render) tint when it is
        // passed back unchanged, so the stored tint is set first; the multipliers and matrices rebuild from it.
        processingObject->wb_tint = entryRenderTint;
        processingSetWhiteBalance( processingObject, entryKelvin, entryRenderTint );
        // The daylight pass's solver and analysis renders leave the single cached debayered frame behind; master's pass
        // debayers its own.
        const int cachedFrameBefore = mlvObject->current_cached_frame_active;
        resetMlvCachedFrame( mlvObject );
        meterExr.restore();
        // What master's pass starts from, read back from the object (the tests pin it against the entry state).
        BatchLogger::out( QStringLiteral(
            "[BATCH] LOOK_ASSIST daylight_fallback_state kelvin=%1 renderTint=%2 cachedFrameBefore=%3 cachedFrameAfter=%4\n" )
            .arg( processingGetWhiteBalanceKelvin( processingObject ), 0, 'f', 3 )
            .arg( processingGetWhiteBalanceTint( processingObject ), 0, 'f', 9 )
            .arg( cachedFrameBefore )
            .arg( mlvObject->current_cached_frame_active ) );
        // Master's pass starts from the raw levels this pass found on entry, not from this pass's auto-fix, so a skip in
        // it gives back the levels the receipt applied (r3, r2 adversary A6 on 40efaff7). Its own auto-fix reads only the
        // clip's original levels and the baseline it restores, so a pass that does not skip ends on the same levels.
        restoreHeadlessRawLevels( levelsBeforeAutoFix, receipt, mlvObject, processingObject );
        return applyHeadlessLookAssist( receipt, mlvObject, processingObject, analysisFrame, true, result, evidenceId, expired, curveSampling );
    }
    // The window-lit check runs on copies (the GUI does the same; see there): by colour alone it only logs; it APPLIES
    // when the aperture-bounded exposure rules night out and a verified surface backs the balance. Never in master's pass.
    // Its verification and surface-search renders go through the isolated read-only renderer, so no shared state moves.
    LookAssistStats windowLitStats = stats;
    LookAssistScene windowLitScene = scene;
    LookAssistPreset windowLitPreset = preset;
    LookAssistWhiteBalanceRequest windowLitRequest = wbRequest;
    windowLitRequest.stats = &windowLitStats;
    windowLitRequest.renderBalance = lookAssistMeasureOnlyRenderer( mlvObject, frameIndex, colorDownscaleFactor,
                                                                    colorWidth, colorHeight, 1, expired );
    windowLitRequest.renderDisplayBalance = lookAssistMeasureOnlyDisplayRenderer( mlvObject, frameIndex, colorDownscaleFactor,
                                                                                  colorWidth, colorHeight, 1, expired );
    guardRenderer( windowLitRequest.renderBalance );
    guardRenderer( windowLitRequest.renderDisplayBalance );
    if( timedOut() ) return false;
    const LookAssistWindowLitCheck windowLit = resolveLookAssistWindowLitInterior(
        windowLitRequest, wb, mlvObject->processing->exposure_stops, &windowLitStats, &windowLitScene, &windowLitPreset,
        useProcessedColorStats ? &processedColorStats : nullptr,
        displayStatsValid ? &displayStats : nullptr );
    const bool windowLitApplied = windowLit.applies && !masterScenePass;
    if( windowLitApplied )
    {
        stats = windowLitStats;
        scene = windowLitScene;
        preset = windowLitPreset;
        lookAssistApplyFlavorDeltas( &preset, scene, flavor );
    }
    lookAssistTraceSurfaceSearch( &decisionTrace, windowLit );
    if( windowLit.candidate )
    {
        BatchLogger::out( QStringLiteral(
            "[BATCH] LOOK_ASSIST window_lit_interior frame=%1 wouldReclassify=%2 reason=%3 scene=%4 baseSurfaceChroma=%5 "
            "baseSurfaceBlueAmber=%6 solutionSurfaceChroma=%7 solutionSurfaceBlueAmber=%8 expoIso=%9 expoShutterUs=%10 "
            "lensApertureX100=%11 applied=%12 exposureBound=%13 recoveryIso=%14 surfaceSearch=%15 searchRenders=%16 "
            "searchBalance=%17/%18 appliedBalance=%19/%20 gateSurfaceBlueAmber=%21 displaySurface=%22 "
            "displaySurfaceBlueAmber=%23 displaySurfaceGreen=%24 displaySearch=%25 displaySearchRenders=%26 "
            "displaySearchBalance=%27/%28 displayDecision=%29 displayBaseBlueAmber=%30 displayBaseGreen=%31 "
            "displayRoomSamples=%32 displayRoomCast=%33/%34\n" )
            .arg( frameIndex )
            .arg( windowLit.evidence ? QStringLiteral("true") : QStringLiteral("false") )
            .arg( windowLit.reason )
            .arg( lookAssistSceneName( scene ) )
            .arg( windowLit.baseSurfaceChroma, 0, 'f', 1 )
            .arg( windowLit.baseSurfaceBlueAmber, 0, 'f', 1 )
            .arg( windowLit.solutionSurfaceChroma, 0, 'f', 1 )
            .arg( windowLit.solutionSurfaceBlueAmber, 0, 'f', 1 )
            .arg( static_cast<qulonglong>( mlvObject->EXPO.isoValue ) )
            .arg( static_cast<qulonglong>( mlvObject->EXPO.shutterValue ) )
            .arg( static_cast<qulonglong>( mlvObject->LENS.aperture ) )
            .arg( windowLitApplied ? QStringLiteral("true") : QStringLiteral("false") )
            .arg( windowLit.exposureBound ? QStringLiteral("true") : QStringLiteral("false") )
            .arg( lookAssistRecoveryIso( mlvObject ) )
            .arg( windowLit.search.result )
            .arg( windowLit.search.renders )
            .arg( windowLit.search.temperature )
            .arg( windowLit.search.tint )
            .arg( windowLit.appliedTemperature )
            .arg( windowLit.appliedTint )
            .arg( windowLit.gateSurfaceBlueAmber, 0, 'f', 1 )
            .arg( windowLit.displayRendered ? QStringLiteral("true") : QStringLiteral("false") )
            .arg( windowLit.displaySurfaceBlueAmber, 0, 'f', 1 )
            .arg( windowLit.displaySurfaceGreen, 0, 'f', 1 )
            .arg( windowLit.displaySearch.result )
            .arg( windowLit.displaySearch.renders )
            .arg( windowLit.displaySearch.temperature )
            .arg( windowLit.displaySearch.tint )
            .arg( windowLit.displayDecision )
            .arg( windowLit.displayBaseBlueAmber, 0, 'f', 1 )
            .arg( windowLit.displayBaseGreen, 0, 'f', 1 )
            .arg( windowLit.displayRoomSamples )
            .arg( windowLit.displayRoomCastBefore, 0, 'f', 1 )
            .arg( windowLit.displayRoomCastAfter, 0, 'f', 1 ) );
    }
    bool autoWhiteBalanceValid = wb.autoValid;
    QString autoWhiteBalanceSource = wb.source;
    QString autoWhiteBalanceDecision = wb.decision;
    const double autoWhiteBalanceDamping = wb.damping;
    const int autoWhiteBalanceCandidateTemperature = wb.candidateTemperature;
    const int autoWhiteBalanceCandidateTint = wb.candidateTint;
    // The applied window-lit evidence's verified balance, or the one white-balance decision's.
    const int temperature = windowLitApplied ? windowLit.appliedTemperature : wb.temperature;
    const int tint = windowLitApplied ? windowLit.appliedTint : wb.tint;
    int finalTemperature = temperature;
    int finalTint = tint;
    bool manualDaylightApplied = false;
    if( !windowLitApplied && !masterScenePass )
    {
        LookAssistStats manualDaylightStats = stats;
        LookAssistScene manualDaylightScene = scene;
        LookAssistPreset manualDaylightPreset = preset;
        LookAssistWhiteBalanceRequest manualDaylightRequest = wbRequest;
        manualDaylightRequest.stats = &manualDaylightStats;
        const LookAssistStats *const manualDaylightDisplay = displayStatsValid ? (&displayStats) : nullptr;
        if( timedOut() ) return false;
    const LookAssistManualLensDaylightCheck manualDaylight = resolveLookAssistManualLensDaylight(
            manualDaylightRequest, wb, &manualDaylightStats, &manualDaylightScene, &manualDaylightPreset,
            useProcessedColorStats ? (&processedColorStats) : nullptr,
            manualDaylightDisplay );
        if( manualDaylight.applies )
        {
            stats = manualDaylightStats;
            scene = manualDaylightScene;
            preset = manualDaylightPreset;
            lookAssistApplyFlavorDeltas( &preset, scene, flavor );
            manualDaylightApplied = true;
            finalTemperature = manualDaylight.appliedTemperature;
            finalTint = manualDaylight.appliedTint;
        }
    }

    receipt->setExposure( preset.exposure );
    receipt->setContrast( preset.contrast );
    receipt->setPivot( preset.pivot );
    receipt->setTemperature( finalTemperature );
    receipt->setTint( finalTint );
    receipt->setVibrance( preset.vibrance );
    receipt->setShadows( preset.shadows );
    receipt->setHighlights( preset.highlights );
    receipt->setLookAssistFlavor( lookAssistFlavorName( flavor ) );
    receipt->setLookAssistBaselineValid( true );
    // Film's colour grade, after the preset (its tone is already in the sliders above). The baseline restore at the top of
    // this pass put the user's curve back, so the decision is made against the user's own curve.
    QString filmGrade = applyHeadlessLookAssistFilmGrade( receipt, scene, flavor );

    // Unified post-apply safety & exposure retreat (matches GUI sync & async via lookAssistResolvePostSafety).
    // Even during masterScenePass, a required WB-shift verification (|tempDelta| >= 800 K or raw-neutral-patch < 4500 K)
    // still runs so large shifts can never bypass fail-closed verification.
    bool headlessSafetyFallback = false;
    const bool needsPostBalanceVerification =
        lookAssistNeedsPostBalanceVerification( baseTemperature, finalTemperature,
                                                autoWhiteBalanceSource, autoWhiteBalanceValid );
    const bool canRunHeadlessPostSafety =
        ( canAnalyzeProcessedColor && !masterScenePass ) || needsPostBalanceVerification;
    if( canRunHeadlessPostSafety )
    {
        const int minColorBalanceSamples = qMax( 32, ( colorWidth * colorHeight ) / 100 );
        const bool floorLiftedNight = !masterScenePass && lookAssistIsFloorLiftedNightThumbnail( scene, stats );
        const int baselineExposure = receipt->lookAssistBaselineValid()
                                   ? receipt->lookAssistBaselineExposure()
                                   : preset.exposure;
        const int headlessRawWhite = receipt->rawWhite() != -1
                                   ? receipt->rawWhite()
                                   : static_cast<int>( getMlvWhiteLevel( mlvObject ) );
        const int headlessOriginalRawWhite = static_cast<int>( getMlvOriginalWhiteLevel( mlvObject ) );
        auto renderHeadlessPost = [&]( int testExposure, int testTemperature, int testTint, LookAssistStats *outStats ) -> bool
        {
            if( timedOut() ) return false;
            if( colorWidth <= 0 || colorHeight <= 0 )
            {
                *outStats = LookAssistStats();
                return false;
            }
            const AnalysisClone clone( processingCloneForAnalysis( processingObject ), processingFreeClone );
            if( !clone ) return false;
            ReceiptSettings probeReceipt = *receipt;
            probeReceipt.setExposure( qBound( -400, testExposure, 400 ) );
            if( !applyLookAssistGradeToProcessing( &probeReceipt, clone.get() ) ) return false;
            processingSetWhiteBalance( clone.get(), testTemperature, testTint / 10.0 );
            QByteArray postThumb;
            postThumb.resize( colorWidth * colorHeight * 3 );
            mlv_processed_thumbnail_settings_t postSettings;
            memset( &postSettings, 0, sizeof( postSettings ) );
            postSettings.flags = MLV_PROCESSED_THUMBNAIL_DISPLAY_LEVELS;
            const int rendered = !timedOut() && get_area_average_downscale_thumnail_with_processing_cachefree(
                mlvObject, frameIndex, colorDownscaleFactor, 1, clone.get(), &postSettings,
                reinterpret_cast<unsigned char *>( postThumb.data() ) );
            if( !rendered )
            {
                *outStats = LookAssistStats();
                return false;
            }
            *outStats = analyzeLookAssistThumbnail(
                reinterpret_cast<const unsigned char *>( postThumb.constData() ),
                colorWidth, colorHeight );
            return true;
        };

        LookAssistStats postStats;
        const bool postRendered = renderHeadlessPost( preset.exposure, finalTemperature, finalTint, &postStats );
        const bool postStatsValid =
            postRendered && postStats.median > 0.0 && postStats.balanceSamples >= minColorBalanceSamples;
        LookAssistPostSafetyInput safetyInput;
        safetyInput.scene = scene;
        safetyInput.floorLiftedNight = floorLiftedNight;
        safetyInput.canAnalyzeProcessedColor = canRunHeadlessPostSafety && colorWidth > 0 && colorHeight > 0;
        safetyInput.useProcessedColorStats = useProcessedColorStats;
        safetyInput.autoWhiteBalanceValid = autoWhiteBalanceValid;
        safetyInput.autoWhiteBalanceSource = autoWhiteBalanceSource;
        safetyInput.autoWhiteBalanceDecision = autoWhiteBalanceDecision;
        safetyInput.chromaSmoothAutoApplied = chromaSmoothAutoApplied;
        safetyInput.baseTemperature = baseTemperature;
        safetyInput.baseTint = baseTint;
        safetyInput.finalTemperature = finalTemperature;
        safetyInput.finalTint = finalTint;
        safetyInput.rawWhite = headlessRawWhite;
        safetyInput.originalRawWhite = headlessOriginalRawWhite;
        safetyInput.postStatsValid = postStatsValid;
        safetyInput.postStatsRendered = postRendered && postStats.visibleSamples >= 32;
        safetyInput.postBalanceVerificationRequired = needsPostBalanceVerification;
        safetyInput.postStats = postStats;
        safetyInput.allowGreenCastEscalation = masterScenePass
            ? false
            : lookAssistAllowGreenCastEscalation(
                  canAnalyzeProcessedColor,
                  ( colorAnalysisExposureLiftStops > 0.0
                    || autoWhiteBalanceDecision == QStringLiteral("rejected-unstable") ),
                  baseTint,
                  finalTint );
        safetyInput.flavor = flavor;

        if( !windowLitApplied && !manualDaylightApplied && !masterScenePass
         && lookAssistTryBaselineWhiteBalance(
                preset, safetyInput, preset.exposure, baselineExposure, minColorBalanceSamples,
                [&]( int temp, int tintValue, LookAssistStats *out ) {
                    return renderHeadlessPost( preset.exposure, temp, tintValue, out );
                } ) )
        {
            autoWhiteBalanceValid = false;
            autoWhiteBalanceDecision = safetyInput.autoWhiteBalanceDecision;
            finalTemperature = safetyInput.finalTemperature;
            finalTint = safetyInput.finalTint;
            receipt->setTemperature( finalTemperature );
            receipt->setTint( finalTint );
            BatchLogger::out( QStringLiteral(
                "[BATCH] LOOK_ASSIST safety_wb_retreat frame=%1 exposure=%2 decision=%3\n" )
                .arg( frameIndex ).arg( preset.exposure ).arg( safetyInput.autoWhiteBalanceDecision ) );
        }

        int currentProbeExposure = preset.exposure;
        const LookAssistPostSafetyOutcome safetyOutcome = lookAssistResolvePostSafety(
            safetyInput,
            preset.exposure,
            baselineExposure,
            [&]( int exp ) -> int
            {
                currentProbeExposure = qBound( -400, exp, 400 );
                return currentProbeExposure;
            },
            [&]() -> LookAssistRetreatMeasurement
            {
                LookAssistRetreatMeasurement m;
                LookAssistStats rungStats;
                const bool rungRendered = renderHeadlessPost( currentProbeExposure, finalTemperature, finalTint, &rungStats );
                const bool hasBalance =
                    rungRendered && rungStats.median > 0.0 && rungStats.balanceSamples >= minColorBalanceSamples;
                const bool hasVisible =
                    lookAssistRetreatMeasurementHasVisibleCoverage( rungRendered, rungStats, minColorBalanceSamples );
                m.valid = hasBalance || hasVisible;
                m.stats = rungStats;
                LookAssistPostSafetyInput rungInput = safetyInput;
                rungInput.postStatsValid = m.valid;
                rungInput.postStatsRendered = rungRendered && rungStats.visibleSamples >= 32;
                rungInput.postStats = rungStats;
                if( !hasBalance && hasVisible )
                {
                    // Dark visible rung without neutral balance samples: check ordinary cast AND floor-lifted AWB risk.
                    m.visibleGreenAxis =
                        rungStats.visibleMeanG - ( ( rungStats.visibleMeanR + rungStats.visibleMeanB ) * 0.5 );
                    m.warning = lookAssistColorCastWarning(
                        true, rungStats, m.visibleGreenAxis, finalTemperature, 0.0,
                        safetyInput.allowGreenCastEscalation, flavor );
                    m.warning = lookAssistPromoteGlobalBlueCastWarning(
                        m.warning, true, rungStats, m.visibleGreenAxis,
                        finalTemperature - baseTemperature, finalTemperature, false );
                    if( !lookAssistColorCastShouldFailClosed(
                            m.warning, rungStats.greenArtifactRatio, rungStats.greenArtifactMeanAxis,
                            m.visibleGreenAxis, true )
                     && lookAssistProcessedFloorLiftedAwbRisk( floorLiftedNight, useProcessedColorStats,
                                                               autoWhiteBalanceValid, baseTemperature, baseTint,
                                                               finalTemperature, finalTint, false, rungStats,
                                                               m.visibleGreenAxis, autoWhiteBalanceSource ) )
                    {
                        m.warning = QStringLiteral("processed-floor-lifted-awb-risk");
                    }
                }
                else
                {
                    const LookAssistPostSafetyDecision rungDecision =
                        evaluateLookAssistPostSafety( rungInput, currentProbeExposure, baselineExposure );
                    m.visibleGreenAxis = rungDecision.visibleGreenAxis;
                    m.warning = rungDecision.warning;
                }
                return m;
            } );

        // The solved look is already metered and verified. Keep its exposure and
        // successful neutral patch, and use the confirmed scene for dynamic WB bounds.
        // A patch that was given up for the baseline balance confirms nothing.
        if( manualDaytime && autoWhiteBalanceValid && scene == LookAssistScene::Night && postStatsValid
         && safetyOutcome.finalAction == LookAssistSafetyAction::Keep && !safetyOutcome.retreated )
        {
            scene = lookAssistResolveNightWithDaylightPatch( stats, displayStats, wb, postStats );
        }
        if( safetyOutcome.finalAction == LookAssistSafetyAction::Keep && safetyOutcome.retreated )
        {
            preset.exposure = safetyOutcome.finalExposure;
            receipt->setExposure( preset.exposure );
        }
        else if( safetyOutcome.finalAction == LookAssistSafetyAction::RevertBaseline )
        {
            headlessSafetyFallback = true;
            autoWhiteBalanceValid = false;
            autoWhiteBalanceSource = QStringLiteral("rejected-safety-fallback");
            autoWhiteBalanceDecision = autoWhiteBalanceSource;
            if( result ) result->warning = safetyOutcome.finalWarning;
            restoreHeadlessLookAssistBaseline( receipt );
            applyRawLevelsToRuntime( receipt, mlvObject, processingObject, true );
            const int targetChromaSmooth = qBound(
                0,
                chromaSmoothAutoApplied ? 1 : receipt->lookAssistBaselineChromaSmooth(),
                3 );
            receipt->setChromaSmooth( targetChromaSmooth );
            llrpSetChromaSmoothMode( mlvObject, targetChromaSmooth );
            llrpResetFpmStatus( mlvObject );
            llrpResetBpmStatus( mlvObject );
            flavor = LookAssistFlavor::Classic;
            receipt->setLookAssistFlavor( QStringLiteral("classic") );
            preset.exposure = receipt->exposure();
            finalTemperature = receipt->temperature() == -1 ? baseTemperature : receipt->temperature();
            finalTint = receipt->tint();
            filmGrade = QStringLiteral("none");
            if( displayStatsValid && preset.exposure == baselineExposure
             && recoverLookAssistFloor( *receipt, mlvObject, processingObject, frameIndex,
                    colorDownscaleFactor, colorWidth, colorHeight, stats, displayStats,
                    safetyInput, safetyOutcome.finalWarning, mixedLight, expired ) )
            {
                preset.exposure = receipt->exposure();
                if( mixedLight ) scene = LookAssistScene::ArtificialLights;
                finalTemperature = receipt->temperature() == -1 ? baseTemperature : receipt->temperature();
                finalTint = receipt->tint();
            }
            BatchLogger::out( QStringLiteral(
                "[BATCH] LOOK_ASSIST safety_fallback frame=%1 warning=%2 decision=%3\n" )
                .arg( frameIndex )
                .arg( safetyOutcome.finalWarning )
                .arg( autoWhiteBalanceDecision ) );
        }
    }
    // Dynamic sampling clones the processing state. Finish metering before
    // building that clone. Early returns restore through the destructor.
    meterExr.restore();
    // Appended after flavor=, and only for Film, Vision50d and Alexa, so a Classic or Cinematic line stays byte-identical. No '%'
    // in it.
    QString filmGradeLogTail = lookAssistFlavorLaysGradationCurve( flavor ) ? QStringLiteral(" grade=") + filmGrade : QString();
    if( headlessSafetyFallback )
    {
        filmGradeLogTail.clear();
        receipt->setLookAssistKeyframes( QString() );
    }

    processingSetWhiteBalance( processingObject, finalTemperature, finalTint / 10.0 );
    resetMlvCache( mlvObject );
    resetMlvCachedFrame( mlvObject );

    if( !headlessSafetyFallback && receipt->lookAssistDynamic() )
    {
        LookAssistKeyframe anchorKeyframe;
        anchorKeyframe.frameIndex = frameIndex;
        anchorKeyframe.exposure = receipt->exposure();
        anchorKeyframe.temperature = finalTemperature;
        anchorKeyframe.tint = finalTint;
        if( result )
        {
            result->curveDownscale = colorDownscaleFactor;
            result->curveAnchor = anchorKeyframe;
            result->curveRaw = rawState( mlvObject, processingObject );
        }
        LookAssistKeyframeCurve existingCurve;
        if( LookAssistKeyframeCurve::parse( receipt->lookAssistKeyframes(), &existingCurve )
            && !existingCurve.isEmpty() )
        {
            // Preserve user-saved / manually-trimmed dynamic curve verbatim (canonical form).
            receipt->setLookAssistKeyframes( existingCurve.serialize() );
            BatchLogger::out( QStringLiteral(
                "[BATCH] LOOK_ASSIST dynamic_curve source=saved keyframes=%1 dynamic=%2\n" )
                .arg( static_cast<int>( existingCurve.keyframes.size() ) )
                .arg( existingCurve.isDynamic() ? QStringLiteral("true") : QStringLiteral("false") ) );
        }
        else if( curveSampling == CurveSampling::Deferred )
        {
            if( result ) result->curveDeferred = true;
            BatchLogger::out( QStringLiteral( "[BATCH] LOOK_ASSIST dynamic_curve source=deferred\n" ) );
        }
        else
        {
            const std::pair<int, int> cut = dynamicCurveCut( receipt->cutIn(), receipt->cutOut(), totalFrames );
            const int cutIn0 = cut.first;
            const int cutOut0 = cut.second;
            const LookAssistWhiteBalanceBounds wbBounds = lookAssistWhiteBalanceBounds( stats, scene );
            LookAssistKeyframeCurve dynamicCurve;
            bool measuredCut = false;
            // The question for the time is the private solve's of the app. An export passes none: it has no deadline, and it
            // needs the whole analysis.
            if( timedOut() ) return false;
            if( sampleDynamicLookAssistCurve( mlvObject,
                                              processingObject,
                                              cutIn0,
                                              cutOut0,
                                              anchorKeyframe,
                                              wbBounds,
                                              colorDownscaleFactor,
                                              1,
                                              LookAssistDynamicConfig(),
                                              &dynamicCurve, expired, nullptr, {},
                                              nullptr, nullptr, &measuredCut, receipt )
                && !dynamicCurve.isEmpty() )
            {
                if( result && measuredCut )
                {
                    result->measuredFirst = cutIn0;
                    result->measuredLast = cutOut0;
                    result->measuredAnchor = frameIndex;
                }
                receipt->setLookAssistKeyframes( dynamicCurve.serialize() );
                BatchLogger::out( QStringLiteral(
                    "[BATCH] LOOK_ASSIST dynamic_curve source=sampled keyframes=%1 dynamic=%2\n" )
                    .arg( static_cast<int>( dynamicCurve.keyframes.size() ) )
                    .arg( dynamicCurve.isDynamic() ? QStringLiteral("true") : QStringLiteral("false") ) );
            }
        }
    }

    if( result )
    {
        if( timedOut() ) return false;
        result->raw = stats;
        result->processed = useProcessedColorStats;
        result->balance = useProcessedColorStats ? processedColorStats : stats;
        result->bounds = lookAssistWhiteBalanceBounds( stats, scene );
        result->scene = lookAssistSceneName( scene );
        result->wbSource = autoWhiteBalanceSource;
        result->wbDecision = autoWhiteBalanceDecision;
        result->baseTemperature = baseTemperature;
        result->baseTint = baseTint;
        result->wbValid = autoWhiteBalanceValid;
        result->autoChroma = chromaSmoothAutoApplied;
        result->fallback = headlessSafetyFallback;
        result->dependsOnDynamic = preset.dependsOnDynamic;
        if( !headlessSafetyFallback ) result->warning.clear();
    }

    if( !result && !evidenceId.isEmpty() )
    {
#ifdef Q_OS_UNIX
        const QString input = QString::fromUtf8( mlvObject->path );
#else
        const QString input = QString::fromLatin1( mlvObject->path );
#endif
        const QJsonObject controls{
            { "input_clip", QFileInfo( input ).absoluteFilePath() },
            { "run_id", evidenceId },
            { "source_sha256", sourceDigest( mlvObject ) },
            { "gradation", receipt->gradationCurve() },
            { "dynamic_enabled", receipt->lookAssistDynamic() },
            { "exposure", receipt->exposure() }, { "contrast", receipt->contrast() },
            { "pivot", receipt->pivot() }, { "temperature", receipt->temperature() },
            { "tint", receipt->tint() }, { "vibrance", receipt->vibrance() },
            { "shadows", receipt->shadows() }, { "highlights", receipt->highlights() },
            { "raw_black", receipt->rawBlack() }, { "raw_white", receipt->rawWhite() },
            { "chroma_smooth", receipt->chromaSmooth() }, { "analysis_frame", frameIndex },
            { "scene", lookAssistSceneName( scene ) }, { "curve", receipt->lookAssistKeyframes() },
            { "fallback", headlessSafetyFallback }
        };
        BatchLogger::out( QStringLiteral("[BATCH] LOOK_ASSIST controls ")
            + QString::fromUtf8( QJsonDocument( controls ).toJson( QJsonDocument::Compact ) ) + QLatin1Char('\n') );
    }

    const LookAssistAutoWhiteBalancePatch &loggedAutoWbPatch =
        ( wb.tungstenRefined && wb.tungstenPatch.valid ) ? wb.tungstenPatch : autoWbPatch;
    BatchLogger::out( QStringLiteral(
        "[BATCH] LOOK_ASSIST applied frame=%1 scene=%2 median=%3 p95=%4 p99=%5 exposure=%6 temperature=%7 tint=%8 autoWbValid=%9 autoWbSource=%10 autoWbDecision=%11 autoWbDamping=%12 autoWbCandidateTemp=%13 autoWbCandidateTint=%14 chromaSmoothAuto=%15 rawBlack=%16 rawWhite=%17 p05=%18 clipHigh=%19 balanceRGB=%20/%21/%22 balanceSamples=%23 patchValid=%24 patchLuma=%25 patchChroma=%26 patchBlueAmber=%27 patchGreenAxis=%28 refineRenders=%29 refineStartScore=%30 refineScore=%31 refineBlueAmber=%32 refineGreen=%33 masterScenePass=%34 initialPatchChecked=%35 initialPatchRefused=%36 initialPatchBaseChroma=%37 initialPatchFinalChroma=%38 %39 flavor=%40\n" )
        .replace( QLatin1Char('\n'), filmGradeLogTail + QLatin1Char('\n') )
        .arg( frameIndex )
        .arg( lookAssistSceneName( scene ) )
        .arg( stats.median, 0, 'f', 2 )
        .arg( stats.p95, 0, 'f', 2 )
        .arg( stats.p99, 0, 'f', 2 )
        .arg( preset.exposure )
        .arg( finalTemperature )
        .arg( finalTint )
        .arg( autoWhiteBalanceValid ? QStringLiteral("true") : QStringLiteral("false") )
        .arg( autoWhiteBalanceSource )
        .arg( autoWhiteBalanceDecision )
        .arg( autoWhiteBalanceDamping, 0, 'f', 3 )
        .arg( autoWhiteBalanceCandidateTemperature )
        .arg( autoWhiteBalanceCandidateTint )
        .arg( chromaSmoothAutoApplied ? QStringLiteral("true") : QStringLiteral("false") )
        .arg( getMlvBlackLevel( mlvObject ) )
        .arg( getMlvWhiteLevel( mlvObject ) )
        .arg( stats.p05, 0, 'f', 2 )
        .arg( stats.clipHigh, 0, 'f', 4 )
        .arg( stats.balanceR, 0, 'f', 1 )
        .arg( stats.balanceG, 0, 'f', 1 )
        .arg( stats.balanceB, 0, 'f', 1 )
        .arg( stats.balanceSamples )
        .arg( loggedAutoWbPatch.valid ? QStringLiteral("true") : QStringLiteral("false") )
        .arg( loggedAutoWbPatch.luma, 0, 'f', 1 )
        .arg( loggedAutoWbPatch.chroma, 0, 'f', 1 )
        .arg( loggedAutoWbPatch.blueAmberAxis, 0, 'f', 1 )
        .arg( loggedAutoWbPatch.greenAxis, 0, 'f', 1 )
        .arg( wb.refineRenders )
        .arg( wb.refineStartScore, 0, 'f', 2 )
        .arg( wb.refineScore, 0, 'f', 2 )
        .arg( wb.refineBlueAmber, 0, 'f', 1 )
        .arg( wb.refineGreen, 0, 'f', 1 )
        .arg( masterScenePass ? QStringLiteral("true") : QStringLiteral("false") )
        .arg( wb.initialPatchChecked ? QStringLiteral("true") : QStringLiteral("false") )
        .arg( wb.initialPatchRefused ? QStringLiteral("true") : QStringLiteral("false") )
        .arg( wb.initialPatchBaseChroma, 0, 'f', 1 )
        .arg( wb.initialPatchFinalChroma, 0, 'f', 1 )
        .arg( lookAssistDecisionLogFields( stats, decisionTrace ) )
        .arg( lookAssistFlavorName( flavor ) ) );

    return true;
}

mlv_processed_thumbnail_settings_t ReceiptApplier::dynamicLookAssistMeterSettings(
    const lookassist::LookAssistKeyframe &anchorKeyframe )
{
    mlv_processed_thumbnail_settings_t settings;
    memset( &settings, 0, sizeof( settings ) );
    settings.flags = MLV_PROCESSED_THUMBNAIL_APPLY_EXPOSURE
                   | MLV_PROCESSED_THUMBNAIL_APPLY_WHITE_BALANCE
                   | MLV_PROCESSED_THUMBNAIL_APPLY_SIMPLE_CONTRAST
                   | MLV_PROCESSED_THUMBNAIL_APPLY_SHADOWS
                   | MLV_PROCESSED_THUMBNAIL_APPLY_HIGHLIGHTS
                   | MLV_PROCESSED_THUMBNAIL_APPLY_VIBRANCE
                   | MLV_PROCESSED_THUMBNAIL_DISPLAY_LEVELS;
    // The dynamic meter needs ungraded color for neutral-patch selection.
    // Zero is monochrome in processing space. Centered slider vibrance is unity.
    settings.vibrance = receipt_grade::vibrance( 0 );
    settings.exposure_stops = receipt_grade::exposureStops( anchorKeyframe.exposure );
    settings.white_balance_kelvin = anchorKeyframe.temperature;
    settings.white_balance_tint = receipt_grade::tint( anchorKeyframe.tint );

    return settings;
}

static std::atomic<int> s_dynamicCurveSamplingRuns{ 0 };
int ReceiptApplier::dynamicCurveSamplingRuns() { return s_dynamicCurveSamplingRuns.load(); }
static ReceiptApplier::WorkerThreadMaker s_workerThreadMaker;
void ReceiptApplier::setWorkerThreadMakerForTests( WorkerThreadMaker maker ) { s_workerThreadMaker = std::move( maker ); }

bool ReceiptApplier::sampleDynamicLookAssistCurve(mlvObject_t *mlvObject,
                                                  const processingObject_t *baseProcessing,
                                                  int cutIn0,
                                                  int cutOut0,
                                                  const lookassist::LookAssistKeyframe &anchorKeyframe,
                                                  const lookassist::LookAssistWhiteBalanceBounds &wbBounds,
                                                  int downscaleFactor,
                                                  int cpuCores,
                                                  const lookassist::LookAssistDynamicConfig &cfg,
                                                  lookassist::LookAssistKeyframeCurve *outCurve,
                                                  const std::function<bool()> &isCancelled,
                                                  const std::function<void(int completed, int total)> &progressCallback,
                                                  const std::vector<mlvObject_t *> &parallelMlvObjects,
                                                  int *workersStarted,
                                                  int *workersSampled,
                                                  bool *allSamplesMeasured,
                                                  ReceiptSettings *requestedReceipt,
                                                  bool *threadThrew)
{
    ++s_dynamicCurveSamplingRuns;
    const AnalysisIoScope io( isCancelled );
    if( allSamplesMeasured ) *allSamplesMeasured = false;
    if( workersStarted ) *workersStarted = 0;
    if( workersSampled ) *workersSampled = 0;
    if( threadThrew ) *threadThrew = false;
    if( outCurve ) outCurve->keyframes.clear();   // a run that is stopped before it starts leaves no older curve either
    if( isCancelled && isCancelled() ) return false;
    if( !mlvObject || !baseProcessing || !outCurve ) return false;

    const int totalFrames = static_cast<int>( getMlvFrames( mlvObject ) );
    if( totalFrames <= 0 ) return false;
    const int clampedCutIn = qBound( 0, cutIn0, totalFrames - 1 );
    const int clampedCutOut = qBound( clampedCutIn, cutOut0, totalFrames - 1 );

    const int rawW = mlvObject->RAWI.xRes;
    const int rawH = mlvObject->RAWI.yRes;
    if( rawW <= 0 || rawH <= 0 ) return false;

    int ds = downscaleFactor;
    if( ds <= 0 )
    {
        if( rawW > 4000 || rawH > 2500 ) ds = 12;
        else if( rawW > 2800 || rawH > 1900 ) ds = 10;
        else if( rawW > 1800 || rawH > 1200 ) ds = 8;
        else ds = 6;
    }
    const int width = rawW / ds;
    const int height = rawH / ds;
    if( width <= 0 || height <= 0 ) return false;

    const std::vector<int> sampleFrames =
        lookAssistDynamicSampleFrames( clampedCutIn, clampedCutOut, getMlvFramerate( mlvObject ), cfg );
    // A copied anchor alone is not a newly measured curve.
    if( sampleFrames.size() < 2 ) return false;

    const bool rawEnabled = llrpGetFixRawMode( mlvObject );
    const int darkMode = rawEnabled ? llrpGetDarkFrameMode( mlvObject ) : 0;
    const int isoMode = rawEnabled && llrpGetDualIsoValidity( mlvObject ) ? llrpGetDualIsoMode( mlvObject ) : 0;
    QByteArray externalFile;
    if( requestedReceipt && requestedReceipt->rawFixesEnabled() )
    {
        const int requestedDark = requestedReceipt->darkFrameEnabled();
        if( requestedDark > 0 && requestedDark != darkMode ) return false;
        if( requestedReceipt->dualIso() == 2 && isoMode != 2 ) return false;
        if( isoMode == 2 && requestedReceipt->dualIsoPattern() > 0
            && requestedReceipt->dualIsoPattern() != llrawproc_analysis_seed( mlvObject->llrawproc ).diso_pattern )
            return false;
        if( requestedDark == 1 )
        {
            const QString filename = requestedReceipt->darkFrameFileName();
#ifdef Q_OS_UNIX
            externalFile = filename.toUtf8();
#else
            externalFile = filename.toLatin1();
            if( QString::fromLatin1( externalFile ) != filename ) return false;
#endif
        }
    }
    // Do not combine external corrections from separately opened files.
    if( darkMode == 1 && ( externalFile.isEmpty() || !parallelMlvObjects.empty() ) ) return false;

    // The caller's own thread can do all of this work, so an allocation that fails ends it with an exception. What it holds has a guard.
    const AnalysisClone ownClone( processingCloneForAnalysis( baseProcessing ), processingFreeClone );
    processingObject_t *const clone = ownClone.get();
    if( !clone ) return false;

    const auto settings = dynamicLookAssistMeterSettings( anchorKeyframe );

    std::vector<unsigned char> thumb( static_cast<size_t>( width ) * static_cast<size_t>( height ) * 3u, 0 );
    const int cores = qMax( 1, cpuCores );
    const bool rotated180 = ( baseProcessing->transformation == TR_ROT180 );
    const ReadOnlyAnalysis readOnly;

    // RGB can be returned after a correction failed. Verify the mode and
    // outcome on each decoder thread, including Fast and the patch solve.
    std::atomic<bool> missingCorrection{ false };
    uint32_t externalVersion = 0; // external calibration is serial above
    const auto checkCorrections = [&]( mlvObject_t *clip ) {
        bool ok = !darkMode || ( llrpGetDarkFrameMode( clip ) == darkMode && llrpDarkFrameAppliedForCurrentThread( clip ) );
        if( ok && darkMode == 1 )
        {
            pthread_mutex_lock( &clip->llrawproc_mutex );
            const auto *raw = clip->llrawproc;
            ok = raw->dark_frame_loaded_mode == 1 && raw->dark_frame_loaded_filename
                && externalFile == raw->dark_frame_loaded_filename && raw->dark_frame_version
                && ( !externalVersion || externalVersion == raw->dark_frame_version );
            externalVersion = raw->dark_frame_version;
            pthread_mutex_unlock( &clip->llrawproc_mutex );
        }
        if( ok && ( !isoMode || ( llrpGetDualIsoMode( clip ) == isoMode
                                && llrpGetLastDualIsoOutcome() == LLRP_DUAL_ISO_OUTCOME_APPLIED ) ) ) return true;
        missingCorrection.store( true, std::memory_order_relaxed );
        return false;
    };

    // Asked directly before each decode: none starts once the caller has cancelled or its deadline has passed.
    std::atomic<bool> cancelled{ false };
    const auto stopped = [&]() {
        if( !cancelled.load( std::memory_order_acquire ) && isCancelled && isCancelled() ) cancelled.store( true, std::memory_order_release );
        return cancelled.load( std::memory_order_acquire );
    };

    // Render anchor frame once to establish the target midtone luminance.
    const int anchorFrame = qBound( 0, anchorKeyframe.frameIndex, totalFrames - 1 );
    double anchorTargetMedian = 96.0;
    LookAssistStats anchorStats;
    if( !stopped() && get_area_average_downscale_thumnail_with_processing_cachefree(
            mlvObject, anchorFrame, ds, cores, clone, &settings, thumb.data() ) )
    {
        checkCorrections( mlvObject );
        anchorStats = analyzeDynamicLookAssistThumbnail( thumb.data(), width, height );
        if( anchorStats.median >= 8.0 )
            anchorTargetMedian = anchorStats.median;
    }

    // Never compare a partially rendered anchor or reuse it as serial worker scratch.
    const unsigned char *const anchorRgb = anchorStats.balanceFromWholeImage
        || !lookAssistHasNeutralBalanceSamples( anchorStats ) ? nullptr : thumb.data();
    const bool broadAnchor = lookAssistPreferDynamicNeutralBalance( anchorStats, width * height );
    const int totalSamples = static_cast<int>( sampleFrames.size() );
    std::vector<LookAssistDynamicSample> orderedSamples( sampleFrames.size() );

    auto sampleSingleFrame = [&]( mlvObject_t *workerMlv,
                                  processingObject_t *workerProc,
                                  std::vector<unsigned char> &workerThumb,
                                  int workerCores,
                                  int frame ) -> LookAssistDynamicSample
    {
        LookAssistDynamicSample sample;
        sample.frameIndex = frame;
        sample.exposure = anchorKeyframe.exposure;
        sample.temperature = anchorKeyframe.temperature;
        sample.tint = anchorKeyframe.tint;

        if( frame == anchorFrame )
        {
            sample.valid = true;
            return sample;
        }

        if( stopped() ) return sample;
        if( !get_area_average_downscale_thumnail_with_processing_cachefree(
                workerMlv, frame, ds, workerCores, workerProc, &settings, workerThumb.data() ) )
        {
            return sample;
        }

        if( !checkCorrections( workerMlv ) ) return sample;
        const LookAssistStats sStats = analyzeDynamicLookAssistThumbnail( workerThumb.data(), width, height );
        if( sStats.median <= 0.0 )
        {
            return sample;
        }

        sample.exposureFallback = !usableLookAssistExposure( sStats.median );
        int dExp = lookAssistExposureForTarget( sStats.median, anchorTargetMedian, 0 );
        if( dExp > 0 )
        {
            if( sStats.p99 >= 242.0 || sStats.aboveVideoWhite > 0.02 )
            {
                dExp = 0;
            }
            else
            {
                const int maxLiftP95 = ( sStats.p95 >= 1.0 )
                    ? lookAssistExposureForTarget( sStats.p95, 235.0, dExp )
                    : dExp;
                const int maxLiftP99 = ( sStats.p99 >= 1.0 )
                    ? lookAssistExposureForTarget( sStats.p99, 246.0, dExp )
                    : dExp;
                dExp = qMin( dExp, qMax( 0, qMin( maxLiftP95, maxLiftP99 ) ) );
            }
        }
        sample.exposure = qBound( kLookAssistExposureMin, anchorKeyframe.exposure + dExp, kLookAssistExposureMax );

        // The isolated patch solve decodes and reconstructs this frame again.
        // Only skip the patch when both frames have broad neutral midtones.
        // A rejected patch still needs the graded reference for the residual.
        const auto pair = lookAssistDynamicNeutralPair(
            anchorRgb, workerThumb.data(), width * height, anchorStats.median, sStats.median );
        const bool skipPatch = broadAnchor && lookAssistPreferDynamicNeutralBalance( sStats, width * height )
            && lookAssistPreferDynamicNeutralBalance( pair.anchor, width * height )
            && lookAssistPreferDynamicNeutralBalance( pair.sample, width * height );
        LookAssistAutoWhiteBalancePatch patch;
        if( !skipPatch )
            patch = findLookAssistAutoWhiteBalancePatch( workerThumb.data(), width, height, ds, rawW, rawH );
        bool hasPatchSolve = false;
        int solvedTemp = anchorKeyframe.temperature;
        int solvedTint = anchorKeyframe.tint;
        if( patch.valid )
        {
            int solveX = patch.rawX;
            int solveY = patch.rawY;
            lookAssistMapPatchToRawSolveCoords( patch.rawX, patch.rawY, rawW, rawH, rotated180, &solveX, &solveY, ds );
            if( stopped() ) return sample;
            hasPatchSolve = ( findMlvWhiteBalanceIsolated( workerMlv,
                                                           static_cast<uint64_t>( frame ),
                                                           solveX,
                                                           solveY,
                                                           &solvedTemp,
                                                           &solvedTint,
                                                           0 ) != 0 );
        }
        if( hasPatchSolve && !checkCorrections( workerMlv ) ) return sample;
        lookAssistResolveDynamicSampleWhiteBalance(
            pair.sample,
            patch,
            hasPatchSolve,
            solvedTemp,
            solvedTint,
            anchorKeyframe,
            wbBounds,
            &sample.temperature,
            &sample.tint,
            pair.anchor );

        sample.valid = true;
        return sample;
    };

    std::vector<mlvObject_t *> workerMlvs;
    workerMlvs.push_back( mlvObject );
    if( sampleFrames.size() >= 4 )
    {
        for( mlvObject_t *extra : parallelMlvObjects )
        {
            if( extra ) workerMlvs.push_back( extra );
        }
    }

    if( workerMlvs.size() <= 1 )
    {
        std::vector<unsigned char> serialThumb( thumb.size() );
        if( workersStarted ) *workersStarted = 1;
        for( size_t idx = 0; idx < sampleFrames.size(); ++idx )
        {
            if( stopped() ) break;
            orderedSamples[idx] = sampleSingleFrame( mlvObject, clone, serialThumb, cores, sampleFrames[idx] );
            if( workersSampled && sampleFrames[idx] != anchorFrame && orderedSamples[idx].valid )
                *workersSampled = 1;
            if( progressCallback )   // after the sample, as the parallel workers report theirs
            {
                progressCallback( static_cast<int>( idx + 1 ), totalSamples );
            }
        }
    }
    else
    {
        const int perWorkerCores = qMax( 1, cores / static_cast<int>( workerMlvs.size() ) );
        std::atomic<int> completedCount{ 0 };
        std::atomic<bool> threw{ false };
        std::vector<processingObject_t *> extraClones( workerMlvs.size(), nullptr );
        std::vector<AnalysisClone> ownExtraClones;   // freed after the team below has been joined
        ownExtraClones.reserve( workerMlvs.size() );
        extraClones[0] = clone;
        for( size_t w = 1; w < workerMlvs.size(); ++w )
        {
            ownExtraClones.emplace_back( processingCloneForAnalysis( baseProcessing ), processingFreeClone );
            extraClones[w] = ownExtraClones.back().get();
        }
        // Assign one real frame to each live clone before the shared queue.
        // Hold the copy-only anchor until last and retain original output order.
        std::vector<size_t> order;
        for( size_t idx = 0; idx < sampleFrames.size(); ++idx )
            if( sampleFrames[idx] != anchorFrame ) order.push_back( idx );
        for( size_t idx = 0; idx < sampleFrames.size(); ++idx )
            if( sampleFrames[idx] == anchorFrame ) order.push_back( idx );
        const size_t liveCount = std::count_if( extraClones.begin(), extraClones.end(),
                                               []( const auto *p ) { return p != nullptr; } );
        std::atomic<size_t> nextIdx{ liveCount };
        std::vector<unsigned char> metered( workerMlvs.size(), 0 );
        const auto work = [&]( size_t w, size_t first )
        {
            mlvObject_t *wMlv = workerMlvs[w];
            processingObject_t *wProc = extraClones[w];
            const AnalysisIoScope workerIo( stopped );
            const ReadOnlyAnalysis workerReadOnly;
            std::vector<unsigned char> wThumb( static_cast<size_t>( width ) * static_cast<size_t>( height ) * 3u, 0 );
            size_t cursor = first;
            while( cursor < order.size() && !cancelled.load( std::memory_order_acquire ) )
            {
                if( stopped() ) break;
                const size_t idx = order[cursor];
                orderedSamples[idx] = sampleSingleFrame( wMlv, wProc, wThumb, perWorkerCores, sampleFrames[idx] );
                if( sampleFrames[idx] != anchorFrame && orderedSamples[idx].valid ) metered[w] = 1;
                cursor = nextIdx.fetch_add( 1, std::memory_order_relaxed );
                const int done = completedCount.fetch_add( 1, std::memory_order_relaxed ) + 1;
                if( progressCallback )
                {
                    progressCallback( done, totalSamples );
                }
            }
        };
        struct Team   // a started thread is joined on every way out
        {
            std::vector<std::thread> threads;
            void join() { for( auto &t : threads ) if( t.joinable() ) t.join(); }
            ~Team() { join(); }
        } team;
        team.threads.reserve( workerMlvs.size() );
        std::vector<std::pair<size_t, size_t>> here;
        here.reserve( workerMlvs.size() );
        size_t workers = 0;
        for( size_t w = 0; w < workerMlvs.size(); ++w )
        {
            // Never let an allocation failure share mutable processing state.
            // The remaining workers drain the same atomic queue.
            if( !extraClones[w] ) continue;
            const size_t first = workers++;
            // An exception that leaves a thread ends the process. Here it stops the other workers too, and there is no curve.
            const auto one = [&work, &cancelled, &threw, w, first]() {
                try { work( w, first ); }
                catch( ... )
                {
                    threw.store( true, std::memory_order_release );
                    cancelled.store( true, std::memory_order_release );
                }
            };
            try
            {
                team.threads.push_back( s_workerThreadMaker ? s_workerThreadMaker( one ) : std::thread( one ) );
            }
            catch( const std::exception & )
            {
                // The system has no thread for this worker. Its first frame is in nobody else's queue, so its work is done here, once
                // the others are at theirs.
                here.emplace_back( w, first );
            }
        }
        for( const auto &[w, first] : here ) work( w, first );
        team.join();
        if( threadThrew ) *threadThrew = threw.load( std::memory_order_acquire );
        if( workersStarted ) *workersStarted = static_cast<int>( workers );
        if( workersSampled ) *workersSampled = static_cast<int>( std::count( metered.begin(), metered.end(), 1 ) );
    }

    // Asked once more after the last decode: a sample that ended too late gives no curve.
    if( stopped() || missingCorrection.load( std::memory_order_relaxed ) ) return false;

    std::vector<LookAssistDynamicSample> samples;
    samples.reserve( orderedSamples.size() );
    for( const LookAssistDynamicSample &s : orderedSamples )
    {
        if( s.valid ) samples.push_back( s );
    }

    // All callers, including exports without an optional status pointer,
    // must reject a partial run before they can persist a curve.
    // A complete run can still hold a reading too dark to meter. Its curve
    // stays editable, but it is not a measurement.
    if( !finalizeDynamicLookAssistMeasurement( anchorStats.median, darkMode == 1 && !externalVersion,
                                               anchorFrame, sampleFrames, orderedSamples,
                                               samples.size(), allSamplesMeasured ) )
        return false;
    *outCurve = buildLookAssistKeyframeCurve( samples, anchorKeyframe, wbBounds, cfg );
    // Asked a last time directly before the curve is handed over: one that was not ready in time is dropped.
    if( outCurve->isEmpty() || stopped() )
    {
        outCurve->keyframes.clear();
        if( allSamplesMeasured ) *allSamplesMeasured = false;
        return false;
    }
    return true;
}

bool ReceiptApplier::applyDynamicLookAssistForFrame(const lookassist::LookAssistKeyframeCurve &curve,
                                                    processingObject_t *processingObject,
                                                    int frameIndex,
                                                    DynamicLookAssistFrameState *state)
{
    if( curve.isEmpty() || !processingObject ) return false;

    const LookAssistKeyframe kf = curve.evaluate( frameIndex );
    if( state
     && state->initialized
     && state->lastExposure == kf.exposure
     && state->lastTemperature == kf.temperature
     && state->lastTint == kf.tint )
    {
        return false;
    }

    processingSetExposureStops( processingObject, receipt_grade::exposureStops( kf.exposure ) );
    processingSetWhiteBalance( processingObject, kf.temperature, receipt_grade::tint( kf.tint ) );

    if( state )
    {
        state->initialized = true;
        state->lastExposure = kf.exposure;
        state->lastTemperature = kf.temperature;
        state->lastTint = kf.tint;
    }
    return true;
}

/* The one warning applyLookAssistGradeToProcessing writes when the curve is not pushed. It cannot throw: an allocation
 * failure while writing it loses the line, never the job (r3, r2 adversary A7 on 40efaff7). */
static void logLookAssistCurveNotApplied( const char *reason ) noexcept
{
    try
    {
        BatchLogger::err( QStringLiteral( "[BATCH] WARNING LOOK_ASSIST curve not applied: %1\n" )
            .arg( QLatin1String( reason ) ) );
    }
    catch( ... )
    {
    }
}

bool ReceiptApplier::applyLookAssistGradeToProcessing(ReceiptSettings *receipt,
                                                      processingObject_t *processingObject)
{
    if( !receipt || !processingObject ) return false;

    /* Values outside a GUI slider's range grade as the slider's end, as in the GUI (INAPP-BATCH-SPLIT-A-ENGINE-1 sol r3
     * A7): headless Look Assist may have rewritten grade fields since applyToMlv clamped them, as applyGrade notes. */
    clampToGuiRanges( receipt );

    processingSetExposureStops( processingObject, receipt->exposure() / 100.0 + 1.2 );
    processingSetSimpleContrast( processingObject, receipt->contrast() / 100.0 );
    processingSetPivot( processingObject, receipt->pivot() / 100.0 );
    // The vibrance slider's own range (-100..100; adversary A11 on 76653777): an out-of-range receipt value can neither
    // overflow the int sum nor hand pow a negative base.
    const double vibrance = qBound( -100, receipt->vibrance(), 100 );
    processingSetVibrance( processingObject,
                           std::pow( ( vibrance + 100.0 ) / 200.0 * 2.0, std::log( 3.6 ) / std::log( 2.0 ) ) );
    processingSetShadows( processingObject, receipt->shadows() * 1.5 / 100.0 );
    processingSetHighlights( processingObject, receipt->highlights() * 1.5 / 100.0 );

    // The curve is all four channels or none: every C++ allocation (the string, the parse, the knot arrays) happens inside
    // one try before any table moves, so a std::bad_alloc leaves the tables as they were and never escapes the rendered
    // job's own error paths (r3, r2 adversary A7 on 40efaff7). The snapshot below is a malloc, checked.
    std::vector<float> xs[4], ys[4];
    try
    {
        // A default curve is left alone, so a grade without one renders exactly as before.
        const QString curve = receipt->gradationCurve();
        if( lookassist::lookAssistIsDefaultGradationCurve( curve ) ) return true;
        std::vector<lookassist::LookAssistGradationPoint> lines[4];
        bool wellFormed = false;
        // Curves::setConfiguration returns before pushing any table when the string runs out before its fourth line, so a
        // partial curve pushes nothing here either (adversary A3 on 76653777); nor does a line with an x and no y or a
        // token that is no number (r2 adversary A4 on 40efaff7).
        if( lookassist::lookAssistParseGradationCurve( curve, lines, &wellFormed ) != 4 || !wellFormed )
        {
            logLookAssistCurveNotApplied( "malformed gradation curve" );
            return false;
        }
        // A complete channel with zero or one pair resets its table to
        // identity in processingSetGCurve, matching ReceiptGradeApplier.
        // An unmatched coordinate still fails the parse before any write.
        // Copies: the spline helper nudges equal x values in place, as it does on the widget's own arrays.
        for( int channel = 0; channel < 4; ++channel )
        {
            xs[channel].reserve( lines[channel].size() );
            ys[channel].reserve( lines[channel].size() );
            for( const lookassist::LookAssistGradationPoint &point : lines[channel] )
            {
                xs[channel].push_back( point.x );
                ys[channel].push_back( point.y );
            }
        }
    }
    catch( const std::bad_alloc & )
    {
        logLookAssistCurveNotApplied( "out of memory" );
        return false;
    }

    // The four tables as they are, so a channel the setter refuses (a knot the spline cannot use) or cannot build (an
    // allocation) puts all four back: never Y, R and G graded over the old B (r3, r2 adversary A5 on 40efaff7).
    const size_t tableBytes = sizeof( processingObject->gcurve_y );
    uint16_t *snapshot = static_cast<uint16_t *>( malloc( tableBytes * 4 ) );
    if( !snapshot )
    {
        logLookAssistCurveNotApplied( "out of memory" );
        return false;
    }
    uint16_t *tables[4] = { processingObject->gcurve_y, processingObject->gcurve_r,
                            processingObject->gcurve_g, processingObject->gcurve_b };
    for( int channel = 0; channel < 4; ++channel )
        memcpy( snapshot + channel * ( tableBytes / sizeof( uint16_t ) ), tables[channel], tableBytes );
    for( int channel = 0; channel < 4; ++channel )
    {
        float none = 0.0f;
        if( processingSetGCurve( processingObject, static_cast<int>( xs[channel].size() ),
                                 xs[channel].empty() ? &none : xs[channel].data(),
                                 ys[channel].empty() ? &none : ys[channel].data(),
                                 static_cast<uint8_t>( channel ) ) != 0 )
        {
            for( int restore = 0; restore < 4; ++restore )
                memcpy( tables[restore], snapshot + restore * ( tableBytes / sizeof( uint16_t ) ), tableBytes );
            free( snapshot );
            logLookAssistCurveNotApplied( "a channel's curve was refused; all four tables restored" );
            return false;
        }
    }
    free( snapshot );
    return true;
}


/* -----------------------------------------------------------------------
 * printFingerprint()
 *
 * Reads ACTUAL runtime state from the mlvObject/processingObject and
 * prints a structured line.  This proves settings reached the pipeline,
 * not just the ReceiptSettings parser.
 * ----------------------------------------------------------------------- */

void ReceiptApplier::printFingerprint(mlvObject_t *mlvObject,
                                       processingObject_t * /* processingObject */)
{
    llrawprocObject_t *llr = mlvObject->llrawproc;

    BatchLogger::out( QStringLiteral(
        "[BATCH] FINGERPRINT"
        " fixRaw=%1"
        " focusPixels=%2"
        " fpiMethod=%3"
        " badPixels=%4"
        " bpsMethod=%5"
        " bpiMethod=%6"
        " chromaSmooth=%7"
        " patternNoise=%8"
        " verticalStripes=%9"
        " deflickerTarget=%10"
        " dualIso=%11"
        " disoValidity=%12"
        " disoPattern=%13"
        " disoAutoCorr=%14"
        " disoEvCorr=%15"
        " disoBlackDelta=%16"
        " disoAveraging=%17"
        " disoAliasMap=%18"
        " disoFrBlending=%19"
        " darkFrame=%20"
        " rawBlack=%21"
        " rawWhite=%22"
        "\n")
        .arg( llr->fix_raw )
        .arg( llr->focus_pixels )
        .arg( llr->fpi_method )
        .arg( llr->bad_pixels )
        .arg( llr->bps_method )
        .arg( llr->bpi_method )
        .arg( llr->chroma_smooth )
        .arg( llr->pattern_noise )
        .arg( llr->vertical_stripes )
        .arg( llr->deflicker_target )
        .arg( llr->dual_iso )
        .arg( llr->diso_validity )
        .arg( llr->diso_pattern )
        .arg( llr->diso_auto_correction )
        .arg( llr->diso_ev_correction, 0, 'f', 4 )
        .arg( llr->diso_black_delta )
        .arg( llr->diso_averaging )
        .arg( llr->diso_alias_map )
        .arg( llr->diso_frblending )
        .arg( llr->dark_frame )
        .arg( getMlvBlackLevel( mlvObject ) )
        .arg( getMlvWhiteLevel( mlvObject ) )
    );
}

bool ReceiptApplier::resolveBatchDynamicLookAssistCurve(bool lookAssistApplied,
                                                        ReceiptSettings *receipt,
                                                        lookassist::LookAssistKeyframeCurve *outCurve)
{
    if( outCurve ) outCurve->keyframes.clear();
    if( !lookAssistApplied || !receipt || !receipt->lookAssistEnabled() || !receipt->lookAssistDynamic() )
        return false;

    lookassist::LookAssistKeyframeCurve parsed;
    if( !lookassist::LookAssistKeyframeCurve::parse( receipt->lookAssistKeyframes(), &parsed )
     || !parsed.isDynamic() )
    {
        return false;
    }

    if( outCurve ) *outCurve = std::move( parsed );
    return true;
}
