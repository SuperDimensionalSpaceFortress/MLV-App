// AUTO-DISO-PIXEL-RESCUE-1: the clip decision (src/batch/DualIsoPixelCheck) together with ReceiptApplier and llrawproc. The
// frames are made in memory and reach the resolver through its reader argument; an opened fixture lends its mlvObject_t, and
// its own frames are read only in the rows that say so.
#include "../common/minitest.h"
#include "mlv_pipeline_fixture.h"

#include "../../platform/qt/ExportCodecIds.h"
#include "../../src/batch/BatchResume.h"
#include "../../src/batch/CdngSequenceExport.h"
#include "../../src/batch/DualIsoPixelCheck.h"
#include "../../src/batch/DualIsoPixelCheckXml.h"
#include "../../src/batch/RawLevelsValidator.h"
#include "../../src/batch/ReceiptApplier.h"
#include "../../src/batch/ReceiptLoader.h"
#include "../../src/batch/ReceiptSafety.h"
#include "../../src/mlv/llrawproc/llrawproc.h"

#include <QByteArray>
#include <QDir>
#include <QFile>
#include <QString>
#include <QTemporaryDir>
#include <QXmlStreamWriter>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <functional>
#include <map>
#include <random>
#include <set>
#include <string>
#include <vector>

namespace
{

constexpr int kSide = 256;
constexpr int kBlack14 = 2048;
constexpr int kWhite14 = 15000;

using Scene = std::function<double( uint32_t frame, int x, int y )>;   /* 14-bit units above black */

void hideDualIsoHeader( mlvObject_t *video )
{
    std::memset( &video->DISO, 0, sizeof( video->DISO ) );
    llrpSetDualIsoValidity( video, 0 );
}

/* The opened fixture with the geometry, levels and frame count of a made-up clip that has no Dual ISO header. The object gets
 * its own values back before it is freed. */
class MadeUpClip
{
public:
    MadeUpClip( const Scene &scene, uint32_t frames, int bpp = 14 ) : m_scene( scene ), m_scale( 1 << ( 14 - bpp ) )
    {
        QString error;
        ASSERT_TRUE( m_fixture.openTinyDualIso( &error ) );
        mlvObject_t *v = video();
        m_rawi = v->RAWI;
        m_frames = v->frames;
        m_videoClass = v->MLVI.videoClass;
        m_cachedFrames = v->cached_frames;
        hideDualIsoHeader( v );
        v->frames = frames;
        m_cacheStates.assign( frames, 0 );   /* a cache reset writes one state per frame, and the fixture has room for its own two */
        v->cached_frames = m_cacheStates.data();
        v->MLVI.videoClass &= static_cast<uint16_t>( ~MLV_VIDEO_CLASS_FLAG_LJ92 );
        v->RAWI.xRes = kSide;
        v->RAWI.yRes = kSide;
        v->RAWI.raw_info.width = kSide;
        v->RAWI.raw_info.height = kSide;
        v->RAWI.raw_info.pitch = kSide * bpp / 8;
        v->RAWI.raw_info.bits_per_pixel = bpp;
        v->RAWI.raw_info.black_level = kBlack14 / m_scale;
        v->RAWI.raw_info.white_level = kWhite14 / m_scale;
        v->original_black_level = kBlack14 / m_scale;
        v->original_white_level = kWhite14 / m_scale;
    }
    ~MadeUpClip()
    {
        if( !video() ) return;
        video()->RAWI = m_rawi;
        video()->frames = m_frames;
        video()->cached_frames = m_cachedFrames;
        video()->MLVI.videoClass = m_videoClass;
    }
    mlvObject_t *video() const { return m_fixture.video(); }
    int reads() const { return m_reads; }
    std::vector<uint16_t> frame( uint32_t f ) const
    {
        std::vector<uint16_t> px( kSide * kSide );
        for( int y = 0; y < kSide; ++y )
            for( int x = 0; x < kSide; ++x )
                px[static_cast<size_t>( y ) * kSide + x] = static_cast<uint16_t>(
                    std::min<double>( kWhite14, std::max( 0.0, kBlack14 + m_scene( f, x, y ) ) ) / m_scale + 0.5 );
        return px;
    }
    rawlevels::FrameReader reader( int failAt = -1 )
    {
        return [this, failAt]( uint32_t f, uint16_t *buf ) -> bool
        {
            if( m_reads++ == failAt ) return false;
            const std::vector<uint16_t> px = frame( f );
            std::copy( px.begin(), px.end(), buf );
            return true;
        };
    }
    /* What a consumer does on open: the clip is asked, then the receipt is applied. */
    dualisopixels::Resolution open( ReceiptSettings &receipt, const rawlevels::FrameReader &read )
    {
        m_reads = 0;
        const dualisopixels::Resolution r =
            dualisopixels::resolveReceiptDualIso( &receipt, video(), rawlevels::importPolicy( true ), read );
        ReceiptApplier::applyToMlv( &receipt, video(), m_fixture.processing(), nullptr );
        std::printf( "    %s mode=%d validity=%d\n", qPrintable( dualisopixels::formatFields( r ) ), llrpGetDualIsoMode( video() ),
                     llrpGetDualIsoValidity( video() ) );
        return r;
    }
    dualisopixels::Resolution open( ReceiptSettings &receipt ) { return open( receipt, reader() ); }
    /* The open clip with the state of the controls, as a Dynamic Look Assist sample applies it. */
    void applyLive( ReceiptSettings &receipt )
    {
        ReceiptApplier::applyToMlv( &receipt, video(), m_fixture.processing(), nullptr,
                                    ReceiptApplier::DualIsoSelection::LiveControls );
    }
    /* One llrawproc run on frame f. */
    int run( uint32_t f, std::vector<uint16_t> &out )
    {
        out = frame( f );
        llrpResetLastRunTimingForCurrentThread();
        applyLLRawProcObject( video(), out.data(), out.size() * sizeof( out[0] ) );
        return llrpGetLastDualIsoOutcome();
    }

private:
    MlvPipelineFixture m_fixture;
    Scene m_scene;
    int m_scale;
    int m_reads = 0;
    decltype( mlvObject_t::RAWI ) m_rawi{};
    decltype( mlvObject_t::frames ) m_frames{};
    uint16_t m_videoClass = 0;
    uint8_t *m_cachedFrames = nullptr;
    std::vector<uint8_t> m_cacheStates;
};

double noise( int x, int y )
{
    static const std::vector<double> values = []()
    {
        std::mt19937 rng( 11u );
        std::normal_distribution<double> gauss( 0.0, 1.0 );
        std::vector<double> v( 65536 );
        for( double &n : v ) n = gauss( rng );
        return v;
    }();
    return values[( static_cast<size_t>( y ) * kSide + x ) & 65535];
}

/* A scene with levels all over the range, and the same scene through Dual ISO rows two stops apart. `shift` moves the pattern
 * by that many rows. */
double picture( int x, int y ) { return 60.0 + 9.0 * x + 2.0 * ( ( y / 4 * 4 ) % 64 ) + 4.0 * noise( x, y ); }
double dualRows( int x, int y, int shift = 0 ) { return ( ( y + shift ) & 3 ) < 2 ? 4.0 * picture( x, y ) : picture( x, y ); }

Scene dualScene() { return []( uint32_t, int x, int y ) { return dualRows( x, y ); }; }

std::array<int, 10> dualIsoFields( ReceiptSettings &r )
{
    return { r.dualIso(), r.dualIsoForced(), r.dualIsoAutoCorrected(), r.dualIsoPattern(), r.dualIsoEvCorrection(),
             r.dualIsoBlackDelta(), static_cast<int>( r.dualIsoWhite() ), static_cast<int>( r.dualIsoBlack() ), r.rawBlack(),
             r.rawWhite() };
}

/* The kill switch for one scope. */
struct PixelCheckOff
{
    PixelCheckOff() { qputenv( "MLVAPP_NO_DUAL_ISO_PIXEL_CHECK", "1" ); }
    ~PixelCheckOff() { qunsetenv( "MLVAPP_NO_DUAL_ISO_PIXEL_CHECK" ); }
};

/* Through the batch reader, in the form the writer gives the two fields. */
ReceiptSettings savedAndLoaded( ReceiptSettings &receipt, bool withTag )
{
    QByteArray bytes;
    QXmlStreamWriter writer( &bytes );
    writer.writeStartElement( QStringLiteral( "receipt" ) );
    writer.writeAttribute( QStringLiteral( "version" ), QStringLiteral( "4" ) );
    writer.writeTextElement( QStringLiteral( "dualIsoForced" ), QString::number( receipt.dualIsoForced() ) );
    writer.writeTextElement( QStringLiteral( "dualIso" ), QString::number( receipt.dualIso() ) );
    if( withTag ) dualisopixels::writeReceiptXml( &writer, &receipt );
    writer.writeEndElement();
    ReceiptSettings loaded;
    QString error;
    ASSERT_TRUE( ReceiptLoader::loadFromBytes( bytes, &loaded, &error ) );
    return loaded;
}

}

TEST(DualIsoPixelCheckPipeline, AnOrdinaryClipCostsOneReadAndChangesNothing)
{
    struct Row { const char *name; Scene scene; };
    const std::vector<Row> rows = {
        { "flat", []( uint32_t, int, int ) { return 900.0; } },
        { "gradient", []( uint32_t, int x, int y ) { return 200.0 + 12.0 * y + 3.0 * x; } },
        { "plain coloured", []( uint32_t, int x, int y ) { return ( y & 1 ) ? ( ( x & 1 ) ? 700.0 : 1900.0 ) : ( ( x & 1 ) ? 1900.0 : 2600.0 ); } },
        { "noisy", []( uint32_t, int x, int y ) { return 300.0 + 60.0 * noise( x, y ); } },
        { "picture", []( uint32_t, int x, int y ) { return picture( x, y ); } },
    };
    for( const Row &row : rows )
    {
        std::printf( "    -- %s\n", row.name );
        MadeUpClip asked( row.scene, 5 );
        ReceiptSettings askedReceipt;
        const dualisopixels::Resolution r = asked.open( askedReceipt );
        ASSERT_TRUE( r.asked );
        ASSERT_EQ( 1, asked.reads() );
        ASSERT_EQ( 1, askedReceipt.dualIsoPixelCheck() );
        ASSERT_EQ( 0, llrpGetDualIsoMode( asked.video() ) );

        MadeUpClip plain( row.scene, 5 );
        ReceiptSettings plainReceipt;
        {
            PixelCheckOff off;
            ASSERT_FALSE( plain.open( plainReceipt ).asked );
        }
        ASSERT_EQ( 0, plain.reads() );
        ASSERT_EQ( 0, plainReceipt.dualIsoPixelCheck() );
        ASSERT_TRUE( dualIsoFields( askedReceipt ) == dualIsoFields( plainReceipt ) );
        ASSERT_EQ( llrpGetDualIsoValidity( plain.video() ), llrpGetDualIsoValidity( asked.video() ) );
        std::vector<uint16_t> askedOut;
        std::vector<uint16_t> plainOut;
        ASSERT_EQ( plain.run( 0, plainOut ), asked.run( 0, askedOut ) );
        ASSERT_TRUE( askedOut == plainOut );

        // the next open does not read again
        asked.open( askedReceipt );
        ASSERT_EQ( 0, asked.reads() );
    }
}

TEST(DualIsoPixelCheckPipeline, AFoundClipIsMergedOnEveryFrameAtEveryBitDepth)
{
    for( const int bpp : { 14, 12, 10 } )
    {
        std::printf( "    -- %d bit\n", bpp );
        MadeUpClip clip( dualScene(), 5, bpp );
        ReceiptSettings receipt;
        ASSERT_TRUE( clip.open( receipt ).result.decision == dualisopixels::Decision::Found );
        ASSERT_EQ( 5, clip.reads() );
        ASSERT_EQ( 1, llrpGetDualIsoMode( clip.video() ) );
        ASSERT_EQ( DISO_FORCED, llrpGetDualIsoValidity( clip.video() ) );
        for( uint32_t f = 0; f < 5; ++f )
        {
            std::vector<uint16_t> out;
            ASSERT_EQ( static_cast<int>( LLRP_DUAL_ISO_OUTCOME_APPLIED ), clip.run( f, out ) );
        }
        // reopened: the same mode, and the clip is not read again
        clip.open( receipt );
        ASSERT_EQ( 0, clip.reads() );
        ASSERT_EQ( 2, receipt.dualIsoPixelCheck() );
        ASSERT_EQ( 1, llrpGetDualIsoMode( clip.video() ) );
    }
}

TEST(DualIsoPixelCheckPipeline, ThePatternMayMoveByOneRowPerFrame)
{
    MadeUpClip clip( []( uint32_t f, int x, int y ) { return dualRows( x, y, static_cast<int>( f ) ); }, 5 );
    ReceiptSettings receipt;
    ASSERT_TRUE( clip.open( receipt ).result.decision == dualisopixels::Decision::Found );
    ASSERT_EQ( 0, receipt.dualIsoPattern() );
    for( uint32_t f = 0; f < 5; ++f )
    {
        std::vector<uint16_t> out;
        const int outcome = clip.run( f, out );
        std::printf( "    frame %u outcome=%d\n", f, outcome );
        ASSERT_EQ( static_cast<int>( LLRP_DUAL_ISO_OUTCOME_APPLIED ), outcome );
    }
}

TEST(DualIsoPixelCheckPipeline, AFoundClipIsMergedWithThePatternOfItsReceipt)
{
    // The rows of this clip move by one per frame. Automatic (0) merges every frame. A pattern that the user picked is used for every frame,
    // right or wrong, exactly as on a Force On clip. No frame writes a pattern into the receipt of a found clip, so none is ignored here.
    const Scene moving = []( uint32_t f, int x, int y ) { return dualRows( x, y, static_cast<int>( f ) ); };
    ReceiptSettings saved;
    {
        MadeUpClip shown( moving, 5 );
        ASSERT_TRUE( shown.open( saved ).result.decision == dualisopixels::Decision::Found );
    }
    saved.setDualIsoAutoCorrected( 1 );
    saved.setDualIsoPattern( 1 );
    saved.setDualIsoEvCorrection( -400 );   // the two sliders after the match: two stops, no black delta
    saved.setDualIsoBlackDelta( 0 );
    const auto exported = [&]( int pattern, int check )
    {
        MadeUpClip clip( moving, 5 );
        ReceiptSettings receipt = saved;
        receipt.setDualIsoPattern( pattern );
        receipt.setDualIsoPixelCheck( check );
        clip.open( receipt );
        ASSERT_EQ( 0, clip.reads() );
        ASSERT_EQ( 1, llrpGetDualIsoMode( clip.video() ) );
        std::vector<std::vector<uint16_t>> frames( 5 );
        for( uint32_t f = 0; f < 5; ++f )
        {
            const int outcome = clip.run( f, frames[f] );
            std::printf( "    receipt pattern %d check %d frame %u outcome=%d\n", pattern, check, f, outcome );
            if( pattern == 0 ) ASSERT_EQ( static_cast<int>( LLRP_DUAL_ISO_OUTCOME_APPLIED ), outcome );
        }
        return frames;
    };
    const auto automatic = exported( 0, dualisopixels::Found );
    for( int pattern = 1; pattern <= 4; ++pattern )
    {
        const auto picked = exported( pattern, dualisopixels::Found );
        ASSERT_TRUE( picked == exported( pattern, dualisopixels::Decided ) );
        ASSERT_TRUE( picked != automatic );
    }

    // "Auto Detect Every Frame" too, and a Dynamic Look Assist sample takes what the controls show
    MadeUpClip clip( moving, 5 );
    ReceiptSettings everyFrame = saved;
    everyFrame.setDualIsoPattern( 5 );
    clip.open( everyFrame );
    ASSERT_EQ( 5, clip.video()->llrawproc->diso_pattern );
    // also when no merged frame was shown between the find and the save, so the receipt is not "auto corrected"
    for( int pattern = 0; pattern <= 5; ++pattern )
    {
        ReceiptSettings unshown = saved;
        unshown.setDualIsoAutoCorrected( 0 );
        unshown.setDualIsoPattern( pattern );
        clip.open( unshown );
        ASSERT_EQ( 1, llrpGetDualIsoMode( clip.video() ) );
        ASSERT_EQ( pattern, clip.video()->llrawproc->diso_pattern );
    }
    ReceiptSettings live = saved;
    live.setDualIsoPattern( 3 );
    clip.applyLive( live );
    ASSERT_EQ( 3, clip.video()->llrawproc->diso_pattern );
}

TEST(DualIsoPixelCheckPipeline, AClipIsOneThingFromTheFirstFrameToTheLast)
{
    // a cut from Dual ISO rows to an ordinary scene: not found, and no frame is treated on its own
    MadeUpClip cut( []( uint32_t f, int x, int y ) { return f < 3 ? dualRows( x, y ) : picture( x, y ); }, 5 );
    ReceiptSettings cutReceipt;
    ASSERT_TRUE( cut.open( cutReceipt ).result.decision == dualisopixels::Decision::NotFound );
    ASSERT_EQ( 4, cut.reads() );
    for( uint32_t f = 0; f < 5; ++f )
    {
        std::vector<uint16_t> out;
        ASSERT_EQ( static_cast<int>( LLRP_DUAL_ISO_OUTCOME_NOT_ATTEMPTED ), cut.run( f, out ) );
    }
    // Dual ISO on both sides of a cut, and one frame too dark to tell: found, one mode for all frames
    MadeUpClip dim( []( uint32_t f, int x, int y ) { return f == 2 ? 0.0 : dualRows( x, y, f < 2 ? 0 : 1 ); }, 5 );
    ReceiptSettings dimReceipt;
    ASSERT_TRUE( dim.open( dimReceipt ).result.decision == dualisopixels::Decision::Found );
    for( uint32_t f = 0; f < 5; ++f )
    {
        std::vector<uint16_t> out;
        dim.run( f, out );
        ASSERT_EQ( 1, llrpGetDualIsoMode( dim.video() ) );
        ASSERT_EQ( DISO_FORCED, llrpGetDualIsoValidity( dim.video() ) );
    }
}

TEST(DualIsoPixelCheckPipeline, TheUsersChoiceStays)
{
    MadeUpClip clip( dualScene(), 5 );
    ReceiptSettings receipt;
    clip.open( receipt );
    ASSERT_EQ( 1, llrpGetDualIsoMode( clip.video() ) );

    // the user switches the found clip off (a click sets the mode and the field)
    receipt.setDualIso( 0 );
    receipt.setDualIsoPixelCheck( dualisopixels::checkAfterUserChoice( receipt.dualIsoPixelCheck() ) );
    clip.open( receipt );
    ASSERT_EQ( 0, clip.reads() );
    ASSERT_EQ( 0, llrpGetDualIsoMode( clip.video() ) );
    // and on again: automatic, and then with a pattern that the user picked
    receipt.setDualIso( 1 );
    receipt.setDualIsoPixelCheck( dualisopixels::checkAfterUserChoice( receipt.dualIsoPixelCheck() ) );
    receipt.setDualIsoAutoCorrected( 1 );
    for( const int pattern : { 0, 1 } )
    {
        receipt.setDualIsoPattern( pattern );
        clip.open( receipt );
        ASSERT_EQ( 0, clip.reads() );
        ASSERT_EQ( 1, llrpGetDualIsoMode( clip.video() ) );
        ASSERT_EQ( pattern, clip.video()->llrawproc->diso_pattern );
    }

    // the same after a save and a load, and for a receipt from before the tag
    for( const bool withTag : { true, false } )
    {
        ReceiptSettings off;
        off.setDualIsoForced( DISO_FORCED );
        off.setDualIsoPixelCheck( withTag ? dualisopixels::Decided : dualisopixels::NotAsked );
        ReceiptSettings loaded = savedAndLoaded( off, withTag );
        ASSERT_EQ( 1, loaded.dualIsoPixelCheck() );
        clip.open( loaded );
        ASSERT_EQ( 0, clip.reads() );
        ASSERT_EQ( 0, llrpGetDualIsoMode( clip.video() ) );
    }

    // a found clip that is saved and loaded opens in the same mode, unread
    ReceiptSettings found;
    clip.open( found );
    ReceiptSettings foundAgain = savedAndLoaded( found, true );
    ASSERT_EQ( 2, foundAgain.dualIsoPixelCheck() );
    foundAgain.setDualIsoAutoCorrected( found.dualIsoAutoCorrected() );   // written by the GUI, not by this row's short form
    clip.open( foundAgain );
    ASSERT_EQ( 0, clip.reads() );
    ASSERT_EQ( 1, llrpGetDualIsoMode( clip.video() ) );
}

TEST(DualIsoPixelCheckPipeline, AFailedReadOrTheBudgetLeavesTheClipToBeAskedAgain)
{
    MadeUpClip clip( dualScene(), 5 );
    ReceiptSettings receipt;
    ASSERT_TRUE( clip.open( receipt, clip.reader( 3 ) ).result.decision == dualisopixels::Decision::Incomplete );
    ASSERT_EQ( 0, receipt.dualIsoPixelCheck() );
    ASSERT_EQ( 0, llrpGetDualIsoMode( clip.video() ) );
    double now = 0.0;
    const dualisopixels::Resolution late = dualisopixels::resolveReceiptDualIso(
        &receipt, clip.video(), rawlevels::importPolicy( true ), clip.reader(), [&now]() { return now += 700.0; } );
    ASSERT_TRUE( late.asked && late.result.reason == QStringLiteral( "budget" ) );
    ASSERT_EQ( 0, receipt.dualIsoPixelCheck() );
    // The clip can already be marked as forced by the open before; the next one finds it all the same.
    ASSERT_TRUE( clip.open( receipt ).result.decision == dualisopixels::Decision::Found );
    ASSERT_EQ( 1, llrpGetDualIsoMode( clip.video() ) );
}

// The rows below read the fixture's own frames. This one prints how much of a recorded Dual ISO picture shows the pattern: the
// limit of 60 % (LLRP_DISO_DETECT_YES_SHARE_OF_ALL) has to leave room below it.
TEST(DualIsoPixelCheckPipeline, TheRecordedDualIsoFramesHoldThePatternInMostOfThePicture)
{
    MlvPipelineFixture fixture;
    QString error;
    ASSERT_TRUE( fixture.openTinyDualIso( &error ) );
    const rawlevels::Input input = rawlevels::inputForClip( fixture.video() );
    const rawlevels::FrameReader read = rawlevels::defaultReader( fixture.video() );
    std::vector<uint16_t> px( static_cast<size_t>( input.width ) * static_cast<size_t>( input.height ) );
    for( uint32_t f = 0; f < input.frameCount; ++f )
    {
        ASSERT_TRUE( read( f, px.data() ) );
        llrpDualIsoTiles_t counts;
        const llrpDualIsoPixelAnswer_t answer = llrpCountDualIsoRows( px.data(), input.width, input.height, input.bpp,
                                                                      input.headerBlack, input.headerWhite, &counts );
        const int votes = *std::max_element( counts.votes, counts.votes + 4 );
        std::printf( "    SHARE frame %u of %u, %dx%d: %d of %d tiles hold the pattern (%.3f), %d counted, %d flat, answer %d\n", f,
                     input.frameCount, input.width, input.height, votes, counts.tiles, static_cast<double>( votes ) / counts.tiles,
                     llrpDualIsoCountedTiles( &counts ), counts.votes[4], static_cast<int>( answer ) );
        ASSERT_TRUE( answer == LLRP_DISO_PIXELS_YES );
    }
}

namespace
{

/* The receipt that a found clip has once a frame of it was drawn, with the two automatic values still in it. */
ReceiptSettings shownFind( int ev = 1, int black = -1 )
{
    ReceiptSettings receipt;
    receipt.setDualIsoPixelCheck( 2 );
    receipt.setDualIsoForced( DISO_FORCED );
    receipt.setDualIso( 1 );
    receipt.setDualIsoAutoCorrected( 1 );
    receipt.setDualIsoEvCorrection( ev );
    receipt.setDualIsoBlackDelta( black );
    return receipt;
}

/* The recorded fixture without its Dual ISO header, with a receipt applied to it. */
struct UnmarkedFixture
{
    MlvPipelineFixture fixture;
    explicit UnmarkedFixture( ReceiptSettings receipt )
    {
        QString error;
        ASSERT_TRUE( fixture.openTinyDualIso( &error ) );
        hideDualIsoHeader( fixture.video() );
        ReceiptApplier::applyToMlv( &receipt, fixture.video(), fixture.processing(), nullptr );
    }
    int read( uint32_t frame, bool isolated, std::vector<uint16_t> &out )
    {
        out.assign( static_cast<size_t>( fixture.width() ) * static_cast<size_t>( fixture.height() ), 0 );
        llrpResetLastRunTimingForCurrentThread();
        ASSERT_EQ( 0, isolated ? getMlvRawFrameProcessedUint16Direct( fixture.video(), frame, out.data(), nullptr )
                               : getMlvRawFrameProcessedUint16( fixture.video(), frame, out.data(), nullptr ) );
        return llrpGetLastDualIsoOutcome();
    }
};

/* The first frame as the CDNG export writes it. *ev is the exposure step that the merge found, 0 or 1 when none was merged; *black is the
 * black delta it used. */
QByteArray exportedDng( const ReceiptSettings &receipt, double *ev, int *black = nullptr )
{
    UnmarkedFixture clip( receipt );
    mlvObject_t *video = clip.fixture.video();
    QTemporaryDir dir;
    ASSERT_TRUE( dir.isValid() );
    const ProcessResult result = CdngSequenceExport::exportCdngSequence(
        video, dir.path(), QStringLiteral( "A" ), CODEC_CDNG, CODEC_CNDG_DEFAULT, 1, 1, STRETCH_H_100, STRETCH_V_100, false, true );
    ASSERT_TRUE( result.success );
    ASSERT_EQ( 1, result.framesExported );
    *ev = video->llrawproc->diso_ev_correction;
    if( black ) *black = video->llrawproc->diso_black_delta;
    const QStringList written = QDir( dir.filePath( QStringLiteral( "A" ) ) ).entryList( { QStringLiteral( "*.dng" ) } );
    ASSERT_EQ( 1, static_cast<int>( written.size() ) );
    QFile file( dir.filePath( QStringLiteral( "A/" ) + written.first() ) );
    ASSERT_TRUE( file.open( QIODevice::ReadOnly ) );
    return file.readAll();
}

}

// r14: "auto corrected" with EV 1 and black delta -1 left EV 0 in the decoder, and the seed of an isolated read matched two equal ISO
// values. Both merges were refused, so Look Assist graded a found clip from the rows as they were recorded.
TEST(DualIsoPixelCheckPipeline, AShownFindWithAutomaticValuesIsMergedOnEveryRead)
{
    ReceiptSettings unshown = shownFind();
    unshown.setDualIsoAutoCorrected( 0 );
    int merged = 0;
    for( const bool isolated : { false, true } )
        for( const uint32_t frame : { 0u, 1u } )
        {
            std::vector<uint16_t> shownPixels;
            std::vector<uint16_t> unshownPixels;
            const int shown = UnmarkedFixture( shownFind() ).read( frame, isolated, shownPixels );
            const int before = UnmarkedFixture( unshown ).read( frame, isolated, unshownPixels );
            std::printf( "    %s read, frame %u: outcome=%d, before the first drawn frame %d\n", isolated ? "isolated" : "normal", frame,
                         shown, before );
            merged += shown == static_cast<int>( LLRP_DUAL_ISO_OUTCOME_APPLIED ) && before == shown && shownPixels == unshownPixels;
        }
    ASSERT_EQ( 4, merged );
}

TEST(DualIsoPixelCheckPipeline, AShownFindWithAutomaticValuesIsMergedInTheCdngExport)
{
    ReceiptSettings unshown = shownFind();
    unshown.setDualIsoAutoCorrected( 0 );
    ReceiptSettings off = shownFind();
    off.setDualIso( 0 );
    double shownEv = 0.0;
    double unshownEv = 0.0;
    double offEv = 0.0;
    const QByteArray shownDng = exportedDng( shownFind(), &shownEv );
    const QByteArray unshownDng = exportedDng( unshown, &unshownEv );
    const QByteArray offDng = exportedDng( off, &offEv );
    std::printf( "    EV after the export: shown %.2f, before the first drawn frame %.2f\n", shownEv, unshownEv );
    ASSERT_TRUE( unshownEv <= -0.5 && unshownDng != offDng );
    ASSERT_TRUE( shownEv <= -0.5 );
    ASSERT_TRUE( shownDng == unshownDng );
}

TEST(DualIsoPixelCheckPipeline, AnAutomaticValueOfAForcedClipMeansTheHistogram)
{
    struct Row { int ev; int black; int method; double decoderEv; int decoderBlack; };
    for( const Row &row : { Row{ 1, -1, -2, 1.0, -1 }, Row{ -400, -1, -2, -2.0, -1 }, Row{ 1, 5, -2, 1.0, 5 } } )
    {
        UnmarkedFixture clip( shownFind( row.ev, row.black ) );
        const llrawprocObject_t *raw = clip.fixture.video()->llrawproc;
        std::printf( "    EV %d black %d: method %d EV %.2f black %d\n", row.ev, row.black, raw->diso_auto_correction,
                     raw->diso_ev_correction, raw->diso_black_delta );
        ASSERT_EQ( row.method, raw->diso_auto_correction );
        ASSERT_EQ( row.decoderEv, raw->diso_ev_correction );
        ASSERT_EQ( row.decoderBlack, raw->diso_black_delta );
        // an isolated read starts with the same values
        const llrawproc_runtime_state_t seed = llrawproc_analysis_seed( raw );
        ASSERT_EQ( -2, seed.diso_auto_correction );
        ASSERT_EQ( row.decoderEv, seed.diso_ev_correction );
        ASSERT_EQ( row.decoderBlack, seed.diso_black_delta );
        // and without a seed of its own a forced clip is matched by histogram there too
        clip.fixture.video()->llrawproc->analysis_calibration = {};
        ASSERT_EQ( -2, llrawproc_analysis_seed( raw ).diso_auto_correction );
        ASSERT_EQ( 1.0, llrawproc_analysis_seed( raw ).diso_ev_correction );
        ASSERT_EQ( -1, llrawproc_analysis_seed( raw ).diso_black_delta );
    }
    // two explicit values reach the decoder as they are, as before, and the seed too
    for( const int black : { 0, 5 } )
    {
        UnmarkedFixture both( shownFind( -400, black ) );
        const llrawprocObject_t *raw = both.fixture.video()->llrawproc;
        ASSERT_EQ( -2.0, raw->diso_ev_correction );
        ASSERT_EQ( black, raw->diso_black_delta );
        ASSERT_EQ( -2.0, llrawproc_analysis_seed( raw ).diso_ev_correction );
        ASSERT_EQ( black, llrawproc_analysis_seed( raw ).diso_black_delta );
        ASSERT_EQ( raw->diso_pattern, llrawproc_analysis_seed( raw ).diso_pattern );
    }
    // a forced clip with Dual ISO off gives no seed
    ReceiptSettings switchedOff = shownFind( -400, 5 );
    switchedOff.setDualIso( 0 );
    UnmarkedFixture offClip( switchedOff );
    ASSERT_EQ( 0, offClip.fixture.video()->llrawproc->analysis_calibration.diso_auto_correction );
    // a clip whose header names it is matched by its ISO values, as on master
    MlvPipelineFixture marked;
    QString error;
    ASSERT_TRUE( marked.openTinyDualIso( &error ) );
    ReceiptSettings receipt = shownFind();
    ReceiptApplier::applyToMlv( &receipt, marked.video(), marked.processing(), nullptr );
    ASSERT_EQ( DISO_VALID, llrpGetDualIsoValidity( marked.video() ) );
    ASSERT_EQ( -1, marked.video()->llrawproc->diso_auto_correction );
    ASSERT_EQ( -1, llrawproc_analysis_seed( marked.video()->llrawproc ).diso_auto_correction );
    // also with explicit values in its receipt: an isolated read of such a clip matches by itself, as on master
    MlvPipelineFixture markedExplicit;
    ASSERT_TRUE( markedExplicit.openTinyDualIso( &error ) );
    ReceiptSettings explicitReceipt = shownFind( -400, 5 );
    ReceiptApplier::applyToMlv( &explicitReceipt, markedExplicit.video(), markedExplicit.processing(), nullptr );
    ASSERT_EQ( 0, markedExplicit.video()->llrawproc->analysis_calibration.diso_auto_correction );
}

// r17: Look Assist measures with isolated reads. With an EV and a black delta in the receipt of a forced clip the frames were merged with
// those, and the isolated read matched by itself: on dark rows that sit 60 units higher it found another black delta, so the grade was
// measured on another picture than the one that is exported.
TEST(DualIsoPixelCheckPipeline, AnIsolatedReadOfAForcedClipUsesTheMatchOfItsReceipt)
{
    const Scene raised = []( uint32_t, int x, int y ) { return dualRows( x, y ) + ( ( y & 3 ) < 2 ? 0.0 : 60.0 ); };
    struct Merge { int outcome; std::vector<uint16_t> pixels; };
    const auto merge = [&raised]( ReceiptSettings receipt, bool isolated )
    {
        MadeUpClip clip( raised, 5 );
        ReceiptApplier::applyToMlv( &receipt, clip.video(), clip.video()->processing, nullptr );
        Merge m{};
        if( !isolated )
        {
            m.outcome = clip.run( 0, m.pixels );
            return m;
        }
        m.pixels = clip.frame( 0 );
        llrawprocWorkerState_t worker;
        llrpInitWorkerState( &worker );
        llrpResetLastRunTimingForCurrentThread();
        applyLLRawProcObjectWorkerIsolatedAnalysis( clip.video(), m.pixels.data(), m.pixels.size() * sizeof( m.pixels[0] ), &worker, 0 );
        m.outcome = llrpGetLastDualIsoOutcome();
        llrpFreeWorkerState( &worker );
        return m;
    };
    int same = 0;
    int rows = 0;
    for( const int check : { dualisopixels::Decided, dualisopixels::Found } )
        for( const int black : { 0, 30 } )
        {
            ReceiptSettings receipt = shownFind( -400, black );
            receipt.setDualIsoPixelCheck( check );
            const Merge shown = merge( receipt, false );
            const Merge measured = merge( receipt, true );
            const bool equal = shown.pixels == measured.pixels;
            std::printf( "    check %d black %d: outcome %d, isolated %d, %s pixels\n", check, black, shown.outcome, measured.outcome,
                         equal ? "the same" : "other" );
            ASSERT_EQ( static_cast<int>( LLRP_DUAL_ISO_OUTCOME_APPLIED ), shown.outcome );
            same += measured.outcome == shown.outcome && equal;
            ++rows;
        }
    ASSERT_EQ( rows, same );
    // The control: with automatic values the picture is another one, so the row above can tell the two apart.
    ASSERT_TRUE( merge( shownFind(), false ).pixels != merge( shownFind( -400, 0 ), false ).pixels );

    // r18: EV 0 and black delta 0. In a receipt that is not "auto corrected" they mean automatic. In the other one they are a match that no
    // merge works with: every read is refused, also the isolated one, which matched the clip by itself until r17.
    for( const int check : { dualisopixels::Decided, dualisopixels::Found } )
        for( const int corrected : { 0, 1 } )
        {
            ReceiptSettings receipt = shownFind( 0, 0 );
            receipt.setDualIsoPixelCheck( check );
            receipt.setDualIsoAutoCorrected( corrected );
            const Merge shown = merge( receipt, false );
            const Merge measured = merge( receipt, true );
            std::printf( "    check %d corrected %d EV 0 black 0: outcome %d, isolated %d\n", check, corrected, shown.outcome, measured.outcome );
            const int want = static_cast<int>( corrected ? LLRP_DUAL_ISO_OUTCOME_NOT_APPLIED : LLRP_DUAL_ISO_OUTCOME_APPLIED );
            ASSERT_EQ( want, shown.outcome );
            ASSERT_EQ( want, measured.outcome );
            if( !corrected ) ASSERT_TRUE( shown.pixels == measured.pixels );
        }
}

// r18: one function says which match a receipt gives. Here it is held against the decoder: for every receipt of a forced clip the frames, the
// isolated reads and the record of --resume have the same match, and two receipts have one record exactly when the decoder gets one match.
TEST(DualIsoPixelCheckPipeline, TheDecoderTheSeedAndTheRecordHaveTheSameMatch)
{
    MadeUpClip clip( dualScene(), 5 );
    std::map<std::string, std::array<int, 3>> decoderOf;
    std::set<std::array<int, 3>> matches;
    int receipts = 0;
    int wrong = 0;
    for( const int check : { dualisopixels::Decided, dualisopixels::Found } )
        for( const int corrected : { 0, 1 } )
            for( const int ev : { -1201, -1200, -400, -100, -99, 0, 1 } )
                for( const int black : { -2, -1, 0, 64, 100, 101 } )
                    for( const int pattern : { 0, 1, 5 } )
                    {
                        ReceiptSettings receipt = shownFind( ev, black );
                        receipt.setDualIsoPixelCheck( check );
                        receipt.setDualIsoAutoCorrected( corrected );
                        receipt.setDualIsoPattern( pattern );
                        ReceiptApplier::applyToMlv( &receipt, clip.video(), clip.video()->processing, nullptr );
                        const dualisopixels::ForcedMatch match = dualisopixels::forcedMatchOf( receipt );
                        const llrawprocObject_t *raw = clip.video()->llrawproc;
                        const llrawproc_runtime_state_t seed = llrawproc_analysis_seed( raw );
                        const bool equal = raw->diso_pattern == match.pattern && raw->diso_ev_correction == match.ev()
                            && raw->diso_black_delta == match.blackDelta && raw->diso_auto_correction == -2
                            && seed.diso_pattern == match.pattern && seed.diso_ev_correction == match.ev()
                            && seed.diso_black_delta == match.blackDelta && seed.diso_auto_correction == -2;
                        const std::array<int, 3> decoder = { static_cast<int>( std::lround( raw->diso_ev_correction * 200.0 ) ),
                                                             raw->diso_black_delta, raw->diso_pattern };
                        const std::string record = batch_resume::recordOfMergedClip( "levels", DISO_20BIT, match.evSlider, match.blackDelta,
                                                                                     match.pattern, true, 0, 0, 1, 0 );
                        const bool one = decoderOf.emplace( record, decoder ).first->second == decoder;
                        matches.insert( decoder );
                        if( !equal || !one )
                        {
                            ++wrong;
                            std::printf( "    check %d corrected %d EV %d black %d pattern %d: decoder %.3f/%d/%d seed %.3f/%d/%d record %s\n",
                                         check, corrected, ev, black, pattern, raw->diso_ev_correction, raw->diso_black_delta, raw->diso_pattern,
                                         seed.diso_ev_correction, seed.diso_black_delta, seed.diso_pattern, record.c_str() );
                        }
                        ++receipts;
                    }
    std::printf( "    %d receipts, %d matches, %d wrong\n", receipts, static_cast<int>( matches.size() ), wrong );
    ASSERT_EQ( 504, receipts );
    ASSERT_EQ( 0, wrong );
    ASSERT_EQ( matches.size(), decoderOf.size() );
}

// r23 (sol key on 89dee155, blocker 1): bright rows 0 and 1 in frame 0, rows 2 and 3 in the frames after it, and frame 3 is flat. The check looks
// at the frames 2, 5, 8, 11 and 14, so it finds the clip. The writer prepares itself with frame 0 and then merges the frames in their order. A
// resume that credits the first three frames goes from frame 0 to frame 3, and frame 3 is merged with the other rows. Where the pattern is
// picked, found in each frame, or nothing is merged, both ways give one picture. The decision about the credit is held against the pixels.
TEST(DualIsoPixelCheckPipeline, AResumeLosesThePhaseThatAFlatFrameTakesFromTheFrameBefore)
{
    const Scene scene = []( uint32_t f, int x, int y ) { return f == 3 ? 2452.0 : dualRows( x, y, f == 0 ? 0 : 2 ); };
    struct Merge { int outcome; int pattern; std::vector<uint16_t> pixels; batch_resume::FinishedFrames credit; };
    const auto lastOf = [&scene]( ReceiptSettings receipt, const std::vector<uint32_t> &frames )
    {
        MadeUpClip clip( scene, 17 );
        const int before = receipt.dualIsoPixelCheck();
        clip.open( receipt );
        Merge m{};
        for( const uint32_t f : frames ) m.outcome = clip.run( f, m.pixels );
        m.pattern = clip.video()->llrawproc->diso_pattern;
        m.credit = batch_resume::finishedFrames( before != dualisopixels::Found && receipt.dualIsoPixelCheck() == dualisopixels::Found,
                                                 llrpGetDualIsoMode( clip.video() ) != DISO_OFF,
                                                 dualisopixels::forcedMatchOf( receipt ).pattern == 0, true );
        return m;
    };
    ReceiptSettings picked = shownFind();
    picked.setDualIsoPattern( 1 );
    ReceiptSettings everyFrame = shownFind();
    everyFrame.setDualIsoPattern( 5 );
    ReceiptSettings off = shownFind();
    off.setDualIso( 0 );
    struct Row { const char *name; ReceiptSettings receipt; bool found; };
    for( const Row &row : { Row{ "found by this export", ReceiptSettings(), true }, Row{ "pattern 1", picked, false },
                            Row{ "Auto Detect Every Frame", everyFrame, false }, Row{ "Off", off, false } } )
    {
        const Merge whole = lastOf( row.receipt, { 0, 0, 1, 2, 3 } );
        const Merge resumed = lastOf( row.receipt, { 0, 3 } );
        int other = 0;
        for( size_t i = 0; i < whole.pixels.size(); ++i ) other += whole.pixels[i] != resumed.pixels[i];
        std::printf( "    %s: frame 3 with pattern %d in one go and %d after a resume, outcome %d and %d, %d of %d pixels differ\n", row.name,
                     whole.pattern, resumed.pattern, whole.outcome, resumed.outcome, other, static_cast<int>( whole.pixels.size() ) );
        ASSERT_EQ( whole.outcome, resumed.outcome );
        ASSERT_EQ( row.found, other > 0 );
        ASSERT_TRUE( whole.credit == ( row.found ? batch_resume::FinishedFrames::RowPhaseUnknown : batch_resume::FinishedFrames::Continue ) );
        if( !row.found ) continue;
        ASSERT_EQ( static_cast<int>( LLRP_DUAL_ISO_OUTCOME_APPLIED ), whole.outcome );
        ASSERT_EQ( -3, whole.pattern );
        ASSERT_EQ( -1, resumed.pattern );
    }
}

// r15: a forced clip with an explicit EV and an automatic black delta. A CDNG export calls applyToMlv alone, a rendered batch export also
// receiptPrepareForcedHqRender. Until r14 the first one merged with black delta 0 and the second one with the matched value. This is an
// export from the first frame on. With a later cut-in the CDNG export still matches frame 0, as on master for a Force On clip: a resumed
// export then goes on with the values of the frames that are written already. The rendered export matches the first frame that it writes.
TEST(DualIsoPixelCheckPipeline, ACdngExportAndARenderedExportUseTheSameBlackDelta)
{
    // both exports of the recorded frame
    for( const int ev : { -400, 1 } )
    {
        const ReceiptSettings receipt = shownFind( ev, -1 );
        double cdngEv = 0.0;
        int cdngBlack = -1;
        exportedDng( receipt, &cdngEv, &cdngBlack );
        UnmarkedFixture rendered( receipt );
        ReceiptSettings prepared = receipt;
        ASSERT_TRUE( receiptPrepareForcedHqRender( &prepared, rendered.fixture.video() ) );
        llrpResetLastRunTimingForCurrentThread();
        rendered.fixture.renderFrame16( 0, 1 );
        ASSERT_EQ( static_cast<int>( LLRP_DUAL_ISO_OUTCOME_APPLIED ), llrpGetLastDualIsoOutcome() );
        const llrawprocObject_t *raw = rendered.fixture.video()->llrawproc;
        std::printf( "    receipt EV %d: CDNG EV %.2f black %d, rendered EV %.2f black %d\n", ev, cdngEv, cdngBlack, raw->diso_ev_correction,
                     raw->diso_black_delta );
        ASSERT_TRUE( cdngEv <= -0.5 && cdngBlack >= 0 );
        ASSERT_EQ( raw->diso_ev_correction, cdngEv );
        ASSERT_EQ( raw->diso_black_delta, cdngBlack );
    }

    // the same two ways into the decoder, on a clip whose dark rows sit 60 units higher, so the matched value cannot be the old 0
    struct Merge { int outcome; double ev; int black; std::vector<uint16_t> pixels; };
    const auto merge = []( const Scene &scene, bool rendered )
    {
        MadeUpClip clip( scene, 5 );
        ReceiptSettings receipt = shownFind( -400, -1 );
        clip.open( receipt );
        ASSERT_EQ( 0, clip.reads() );
        if( rendered ) ASSERT_TRUE( receiptPrepareForcedHqRender( &receipt, clip.video() ) );
        Merge m{};
        m.outcome = clip.run( 0, m.pixels );
        m.ev = clip.video()->llrawproc->diso_ev_correction;
        m.black = clip.video()->llrawproc->diso_black_delta;
        std::printf( "    %s: outcome=%d EV %.2f black %d\n", rendered ? "rendered" : "CDNG", m.outcome, m.ev, m.black );
        return m;
    };
    const Scene raised = []( uint32_t, int x, int y ) { return dualRows( x, y ) + ( ( y & 3 ) < 2 ? 0.0 : 60.0 ); };
    const Merge cdng = merge( raised, false );
    const Merge rendered = merge( raised, true );
    ASSERT_EQ( static_cast<int>( LLRP_DUAL_ISO_OUTCOME_APPLIED ), cdng.outcome );
    ASSERT_TRUE( cdng.black > 0 );
    ASSERT_TRUE( cdng.outcome == rendered.outcome && cdng.ev == rendered.ev && cdng.black == rendered.black );
    ASSERT_TRUE( cdng.pixels == rendered.pixels );

    // a frame that cannot be matched is merged by neither
    const Scene dark = []( uint32_t, int, int ) { return 0.0; };
    const int refused = merge( dark, false ).outcome;
    ASSERT_EQ( static_cast<int>( LLRP_DUAL_ISO_OUTCOME_NOT_APPLIED ), refused );
    ASSERT_EQ( refused, merge( dark, true ).outcome );
}

// r14: the editor asks on its GUI thread. The RAW levels step says whether it read the sampled frames from the file; without that no
// frame is read for this check, and the clip stays unasked.
TEST(DualIsoPixelCheckPipeline, TheEditorNeverMakesTheFirstReadOfAFrame)
{
    MlvPipelineFixture fixture;
    QString error;
    ASSERT_TRUE( fixture.openTinyDualIso( &error ) );
    mlvObject_t *video = fixture.video();
    hideDualIsoHeader( video );
    int reads = 0;
    const rawlevels::FrameReader uncached = rawlevels::defaultReader( video );
    const rawlevels::FrameReader counted = [&reads, uncached]( uint32_t f, uint16_t *buf ) { ++reads; return uncached( f, buf ); };
    // the two steps as setSliders makes them
    const auto open = [&]( ReceiptSettings &receipt, bool validate, bool *payloadsRead )
    {
        const rawlevels::Policy policy = rawlevels::importPolicy( validate );
        *payloadsRead = rawlevels::resolveReceiptRawLevels( &receipt, video, policy ).payloadsRead;
        reads = 0;
        const dualisopixels::Resolution r =
            dualisopixels::resolveReceiptDualIso( &receipt, video, policy, counted, rawlevels::Clock(), *payloadsRead );
        std::printf( "    payloads read %d, reads of the check %d: %s\n", *payloadsRead, reads, qPrintable( dualisopixels::formatFields( r ) ) );
        return r;
    };
    bool payloadsRead = false;
    ReceiptSettings fresh;
    ASSERT_TRUE( open( fresh, true, &payloadsRead ).asked );
    ASSERT_TRUE( payloadsRead && reads > 0 );
    ASSERT_EQ( 2, fresh.dualIsoPixelCheck() );
    // the levels of this receipt are known, so its next open only compares the stamp, and that reads the payloads too
    fresh.setDualIsoPixelCheck( 0 );
    fresh.setDualIso( 0 );
    ASSERT_TRUE( open( fresh, true, &payloadsRead ).asked );
    ASSERT_TRUE( payloadsRead );

    ReceiptSettings pinned;
    pinned.setRawLevelsSource( rawlevels::SourceHeaderPinned );
    const dualisopixels::Resolution skipped = open( pinned, true, &payloadsRead );
    ASSERT_FALSE( payloadsRead );
    ASSERT_EQ( 0, reads );
    ASSERT_TRUE( skipped.framesNotRead && !skipped.asked && !skipped.validationOff );
    ASSERT_EQ( 0, pinned.dualIsoPixelCheck() );
    ASSERT_EQ( 0, pinned.dualIso() );
    ASSERT_TRUE( dualisopixels::formatFields( skipped ) == QStringLiteral( "decision=skipped check=0->0 reason=frames_not_read_yet" ) );

    // a payload that could not be read counts as not read
    const uint32_t size = video->video_index[0].frame_size;
    video->video_index[0].frame_size = 0;
    ReceiptSettings unreadable;
    const bool asked = open( unreadable, true, &payloadsRead ).asked;
    video->video_index[0].frame_size = size;
    ASSERT_FALSE( asked || payloadsRead );
    ASSERT_EQ( 0, reads );

    ReceiptSettings unvalidated;
    ASSERT_TRUE( open( unvalidated, false, &payloadsRead ).validationOff );
    ASSERT_FALSE( payloadsRead );
    ASSERT_EQ( 0, reads );

    // batch does not run on the GUI thread: the pinned receipt is asked there
    const rawlevels::Policy policy = rawlevels::importPolicy( true );
    ReceiptApplier::applyToMlv( &pinned, video, fixture.processing(), &policy );
    ASSERT_EQ( 2, pinned.dualIsoPixelCheck() );
    ASSERT_EQ( 1, llrpGetDualIsoMode( video ) );
}

// Through applyToMlv with a policy, as batch does.
TEST(DualIsoPixelCheckPipeline, BatchAsksOnceAndKeepsAUserOff)
{
    const auto open = []( ReceiptSettings &receipt, bool hideHeader, bool validateLevels = true )
    {
        MlvPipelineFixture fixture;
        QString error;
        ASSERT_TRUE( fixture.openTinyDualIso( &error ) );
        if( hideHeader ) hideDualIsoHeader( fixture.video() );
        const rawlevels::Policy policy = rawlevels::importPolicy( validateLevels );
        ReceiptApplier::applyToMlv( &receipt, fixture.video(), fixture.processing(), &policy );
        return llrpGetDualIsoMode( fixture.video() );
    };
    ReceiptSettings unasked;
    ASSERT_EQ( 1, open( unasked, true ) );
    ASSERT_EQ( 2, unasked.dualIsoPixelCheck() );

    ReceiptSettings userOff;
    userOff.setDualIsoPixelCheck( dualisopixels::Decided );
    ASSERT_EQ( 0, open( userOff, true ) );
    ASSERT_EQ( 1, userOff.dualIsoPixelCheck() );

    // the receipt of a marked clip on this one: the sanitizer takes its mode back first, so the clip is asked
    ReceiptSettings ofAMarkedClip;
    ofAMarkedClip.setDualIso( 1 );
    ofAMarkedClip.setDualIsoForced( DISO_VALID );
    ASSERT_EQ( 1, open( ofAMarkedClip, true ) );
    ASSERT_EQ( 2, ofAMarkedClip.dualIsoPixelCheck() );

    // without the RAW levels validation the clip opens as on master, and with this receipt also later, because it holds that choice
    ReceiptSettings unvalidated;
    for( const bool validateLevels : { false, true } )
    {
        ASSERT_EQ( 0, open( unvalidated, true, validateLevels ) );
        ASSERT_EQ( 0, unvalidated.dualIsoPixelCheck() );
        ASSERT_EQ( static_cast<int>( rawlevels::SourceValidationOff ), unvalidated.rawLevelsSource() );
    }

    // a clip whose header names it is never asked
    ReceiptSettings marked;
    ASSERT_EQ( 1, open( marked, false ) );
    ASSERT_EQ( 0, marked.dualIsoPixelCheck() );

    PixelCheckOff off;
    ReceiptSettings killed;
    ASSERT_EQ( 0, open( killed, true ) );
    ASSERT_EQ( 0, killed.dualIsoPixelCheck() );
}
