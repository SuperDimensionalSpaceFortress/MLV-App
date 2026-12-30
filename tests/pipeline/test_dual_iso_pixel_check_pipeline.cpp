// AUTO-DISO-PIXEL-RESCUE-1: the clip decision (src/batch/DualIsoPixelCheck) together with ReceiptApplier and llrawproc. The
// frames are made in memory and reach the resolver through its reader argument; an opened fixture lends its mlvObject_t, and
// its own frames are read only in the rows that say so.
#include "../common/minitest.h"
#include "mlv_pipeline_fixture.h"

#include "../../src/batch/DualIsoPixelCheck.h"
#include "../../src/batch/DualIsoPixelCheckXml.h"
#include "../../src/batch/RawLevelsValidator.h"
#include "../../src/batch/ReceiptApplier.h"
#include "../../src/batch/ReceiptLoader.h"
#include "../../src/mlv/llrawproc/llrawproc.h"

#include <QByteArray>
#include <QString>
#include <QXmlStreamWriter>

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <functional>
#include <random>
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
        hideDualIsoHeader( v );
        v->frames = frames;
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

TEST(DualIsoPixelCheckPipeline, ASavedFindStillLooksForThePatternOfEveryFrame)
{
    // Showing a frame of a found clip makes the receipt "auto corrected" and writes the row pattern of THAT frame into it: 1 for
    // frame 0 of this clip. A batch export of the saved receipt once took it for a choice and merged every frame with it.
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
            if( check == dualisopixels::Found ) ASSERT_EQ( static_cast<int>( LLRP_DUAL_ISO_OUTCOME_APPLIED ), outcome );
        }
        return frames;
    };
    const auto automatic = exported( 0, dualisopixels::Found );
    for( int pattern = 1; pattern <= 4; ++pattern ) ASSERT_TRUE( exported( pattern, dualisopixels::Found ) == automatic );
    // the control: a forced clip that was not found keeps the pattern of its receipt, and that is another picture here
    ASSERT_TRUE( exported( 1, dualisopixels::Decided )[1] != automatic[1] );

    // "Auto Detect Every Frame" is only ever the user's, and a Dynamic Look Assist sample takes what the controls show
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
        ASSERT_EQ( pattern == 5 ? 5 : 0, clip.video()->llrawproc->diso_pattern );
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
    // and on again, after a frame wrote its pattern into the receipt: batch looks for the pattern of every frame, as after the find
    receipt.setDualIso( 1 );
    receipt.setDualIsoPixelCheck( dualisopixels::checkAfterUserChoice( receipt.dualIsoPixelCheck() ) );
    receipt.setDualIsoAutoCorrected( 1 );
    receipt.setDualIsoPattern( 1 );
    clip.open( receipt );
    ASSERT_EQ( 0, clip.reads() );
    ASSERT_EQ( 1, llrpGetDualIsoMode( clip.video() ) );
    ASSERT_EQ( 0, clip.video()->llrawproc->diso_pattern );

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
