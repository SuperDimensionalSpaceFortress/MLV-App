// AUTO-DISO-PIXEL-RESCUE-1: the Dual ISO row detector (src/mlv/llrawproc/dualiso_detect.h) on synthetic frames, and the clip
// decision (src/batch/DualIsoPixelCheck) with a fake reader and a fake clock. No clip is opened.
#include "../common/minitest.h"
#include "../common/repo_paths.h"

#include "../../platform/qt/ReceiptSettings.h"
#include "../../src/batch/DualIsoPixelCheck.h"
#include "../../src/batch/DualIsoPixelCheckXml.h"
#include "../../src/batch/ReceiptSafety.h"

#include <QFile>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <functional>
#include <initializer_list>
#include <new>
#include <random>
#include <string>
#include <vector>

namespace
{

constexpr int kBlack = 2048;
constexpr int kWhite = 15000;
using Level = std::function<double( int, int )>;

std::vector<uint16_t> frame( int w, int h, const Level &level, int bpp = 14 )
{
    const double scale = 1 << ( 14 - bpp );
    std::vector<uint16_t> px( static_cast<size_t>( w ) * h );
    for( int y = 0; y < h; ++y )
        for( int x = 0; x < w; ++x )
            px[static_cast<size_t>( y ) * w + x] = static_cast<uint16_t>( std::max( 0.0, ( kBlack + level( x, y ) ) / scale + 0.5 ) );
    return px;
}

llrpDualIsoPixelAnswer_t ask( const Level &level, int w = 256, int h = 256, int bpp = 14 )
{
    const int scale = 1 << ( 14 - bpp );
    const std::vector<uint16_t> px = frame( w, h, level, bpp );
    return llrpDetectDualIsoRows( px.data(), w, h, bpp, kBlack / scale, kWhite / scale );
}

/* rows repeated down the frame, levels above black in 14 bits */
Level rows( std::initializer_list<double> values )
{
    const std::vector<double> v( values );
    return [v]( int, int y ) { return v[static_cast<size_t>( y ) % v.size()]; };
}

const char *name( llrpDualIsoPixelAnswer_t a )
{
    return a == LLRP_DISO_PIXELS_YES ? "yes" : a == LLRP_DISO_PIXELS_NO ? "no" : "unknown";
}

#define ASSERT_ANSWER( WANT, ... ) \
    do { \
        const llrpDualIsoPixelAnswer_t got = ( __VA_ARGS__ ); \
        if( got != LLRP_DISO_PIXELS_##WANT ) std::printf( "    got %s, want " #WANT "\n", name( got ) ); \
        ASSERT_TRUE( got == LLRP_DISO_PIXELS_##WANT ); \
    } while( 0 )

}

// ---- the detector ----------------------------------------------------------------------------------------------------

TEST(DualIsoDetect, TheFourRowPatternsAreFoundAtEveryBitDepth)
{
    for( const int bpp : { 14, 12, 10 } )
    {
        ASSERT_ANSWER( YES, ask( rows( { 1600, 1600, 400, 400 } ), 256, 256, bpp ) );
        ASSERT_ANSWER( YES, ask( rows( { 1600, 400, 400, 1600 } ), 256, 256, bpp ) );
        ASSERT_ANSWER( YES, ask( rows( { 400, 400, 1600, 1600 } ), 256, 256, bpp ) );
        ASSERT_ANSWER( YES, ask( rows( { 400, 1600, 1600, 400 } ), 256, 256, bpp ) );
        ASSERT_ANSWER( NO, ask( rows( { 900 } ), 256, 256, bpp ) );
        ASSERT_ANSWER( YES, ask( rows( { 150, 9, 9, 150 } ), 256, 256, bpp ) );
        ASSERT_ANSWER( UNKNOWN, ask( rows( { 2, 8, 8, 2 } ), 256, 256, bpp ) );
    }
}

TEST(DualIsoDetect, TheLiteralsOfTheDesign)
{
    // A scene that repeats every four sensor rows over the whole width cannot be told from Dual ISO in one frame. This is the
    // known limit of the check; the user switches the clip off and it stays off.
    ASSERT_ANSWER( YES, ask( rows( { 600, 200, 200, 600 } ) ) );
    // An 8-row pattern on a tall frame: the old code stepped by 8 rows there and saw only the first half of it.
    const llrpDualIsoPixelAnswer_t eight = ask( rows( { 600, 600, 200, 200, 200, 200, 200, 200 } ), 256, 2160 );
    std::printf( "    8-row pattern at 2160 lines: %s\n", name( eight ) );
    ASSERT_TRUE( eight != LLRP_DISO_PIXELS_YES );
    // A plain coloured surface: the rows of the two filter pairs differ, the rows of one filter do not.
    ASSERT_ANSWER( NO, ask( rows( { 2000, 700, 2000, 700 } ) ) );
    // One pair alone differs: that is no Dual ISO, which gives both pairs the same gain.
    ASSERT_ANSWER( NO, ask( rows( { 1600, 900, 400, 900 } ) ) );
    ASSERT_ANSWER( NO, ask( rows( { 900, 1600, 900, 400 } ) ) );
    ASSERT_ANSWER( YES, ask( rows( { 150, 9, 9, 150 } ) ) );
    ASSERT_ANSWER( UNKNOWN, ask( rows( { 2, 8, 8, 2 } ) ) );
}

TEST(DualIsoDetect, TilesClippedInBothFieldsDoNotCount)
{
    // the top 30 % of the central area clipped in both fields, the rest Dual ISO
    const Level dual = rows( { 4000, 4000, 700, 700 } );
    const auto clippedAbove = [&dual]( int line ) -> Level
    {
        return [dual, line]( int x, int y ) { return y < line ? kWhite - kBlack : dual( x, y ); };
    };
    ASSERT_ANSWER( YES, ask( clippedAbove( 52 + 46 ) ) );
    // nothing but clipped tiles says nothing
    ASSERT_ANSWER( UNKNOWN, ask( clippedAbove( 256 ) ) );
    // 0.90 of the range: a pair at 0.95 is clipped, one at 0.85 is a flat bright surface
    ASSERT_ANSWER( UNKNOWN, ask( rows( { 0.95 * ( kWhite - kBlack ) } ) ) );
    ASSERT_ANSWER( NO, ask( rows( { 0.85 * ( kWhite - kBlack ) } ) ) );
    // a quarter of the pair's samples: the bright rows half clipped and the dark ones close below is a clipped pair, not flat
    const double top = kWhite - kBlack;
    const auto partly = [top]( int share ) -> Level
    {
        return [top, share]( int x, int y ) { return ( y & 3 ) < 2 ? ( x % 10 < share ? top : 0.80 * top ) : 0.70 * top; };
    };
    ASSERT_ANSWER( UNKNOWN, ask( partly( 6 ), 1000, 256 ) );   // 0.30 of the pair, in every band (150 wide)
    ASSERT_ANSWER( NO, ask( partly( 4 ), 1000, 256 ) );        // 0.20
}

TEST(DualIsoDetect, EachLimitIsPinnedOnBothSides)
{
    // ratio 1.5
    ASSERT_ANSWER( YES, ask( rows( { 1530, 1530, 1000, 1000 } ) ) );
    ASSERT_ANSWER( NO, ask( rows( { 1470, 1470, 1000, 1000 } ) ) );
    // brighter row at least 32 above black
    ASSERT_ANSWER( YES, ask( rows( { 34, 34, 2, 2 } ) ) );
    ASSERT_ANSWER( UNKNOWN, ask( rows( { 30, 30, 2, 2 } ) ) );
    // difference at least 16: with the signal floor at 32 and the ratio at 1.5 it decides only for bright rows from 32 to 48.
    ASSERT_EQ( 1, llrpDualIsoPairState( 47.0, 31.0, 0.0 ) );   // ratio 1.516, difference 16
    ASSERT_EQ( 0, llrpDualIsoPairState( 46.0, 30.5, 0.0 ) );   // ratio 1.508, difference 15.5
    // the ratio, the signs and the two "does not count" cases
    ASSERT_EQ( 1, llrpDualIsoPairState( 48.0, 32.0, 0.0 ) );
    ASSERT_EQ( 0, llrpDualIsoPairState( 47.0, 32.0, 0.0 ) );
    ASSERT_EQ( -1, llrpDualIsoPairState( 32.0, 48.0, 0.0 ) );
    ASSERT_EQ( 2, llrpDualIsoPairState( 31.0, -5.0, 0.0 ) );
    ASSERT_EQ( 2, llrpDualIsoPairState( 9000.0, 9000.0, 0.25 ) );
    ASSERT_EQ( 0, llrpDualIsoPairState( 9000.0, 9000.0, 0.24 ) );

    // The share of tiles, over the 39 tile rows of the central area of a 260-line frame: the margin is 260 * 20 / 100 = 52, a
    // multiple of 4, so the first row is 52; the lower border starts at 260 - 52 = 208; ( 208 - 52 ) / 4 = 39. Flat above a line.
    const Level dual = rows( { 1600, 1600, 400, 400 } );
    const auto flatRows = [&dual]( int tileRows, double flat ) -> Level
    {
        return [dual, tileRows, flat]( int x, int y ) { return y < 52 + 4 * tileRows ? flat : dual( x, y ); };
    };
    ASSERT_ANSWER( YES, ask( flatRows( 7, 900 ), 256, 260 ) );       // 32 of 39 = 0.821
    ASSERT_ANSWER( UNKNOWN, ask( flatRows( 8, 900 ), 256, 260 ) );   // 31 of 39 = 0.795
    ASSERT_ANSWER( UNKNOWN, ask( flatRows( 19, 900 ), 256, 260 ) );  // 0.487 flat
    ASSERT_ANSWER( NO, ask( flatRows( 20, 900 ), 256, 260 ) );       // 0.513 flat
    // enough counted tiles: at least 32 (8 tile rows x 4 bands); the rest is dark
    ASSERT_ANSWER( YES, ask( flatRows( 39 - 8, 0 ), 256, 260 ) );
    ASSERT_ANSWER( UNKNOWN, ask( flatRows( 39 - 7, 0 ), 256, 260 ) );
    // The same 32 with two bands lit, so that no band is short of tiles: 2 x 15 and 2 x 16. The outer bands of 256 columns: the
    // margin is 51, the first column 52, and ( 256 - 51 - 52 ) / 4 = 38 wide.
    const auto twoBands = [&dual]( int tileRows ) -> Level
    {
        return [dual, tileRows]( int x, int y )
        { return y < 52 + 4 * tileRows && ( x < 52 + 38 || x >= 52 + 3 * 38 ) ? dual( x, y ) : 0.0; };
    };
    ASSERT_ANSWER( UNKNOWN, ask( twoBands( 15 ), 256, 260 ) );
    ASSERT_ANSWER( YES, ask( twoBands( 16 ), 256, 260 ) );
    // and at least one in eight: 1024 lines have 154 tile rows (204 to 819), so 18 are too few and 20 enough
    const auto lit = [&dual]( int tileRows ) -> Level
    {
        return [dual, tileRows]( int x, int y ) { return y < 204 + 4 * tileRows ? dual( x, y ) : 0.0; };
    };
    ASSERT_ANSWER( UNKNOWN, ask( lit( 18 ), 256, 1024 ) );
    ASSERT_ANSWER( YES, ask( lit( 20 ), 256, 1024 ) );
}

/* "One in eight" against the exact share, for every height from 400 to 1100 in steps of 7 and lit tiles on both sides of the
 * limit. 32 of 260 tiles is 0.123 and too few; a limit rounded down to whole tiles let it pass. The 260: 434 lines have a
 * margin of 86, so the first row is 88 and the lower border starts at 348; ( 348 - 88 ) / 4 = 65 tile rows of 4 bands. */
TEST(DualIsoDetect, OneTileInEightIsNotRounded)
{
    const Level dual = rows( { 1600, 1600, 400, 400 } );
    ASSERT_ANSWER( UNKNOWN, ask( [&dual]( int x, int y ) { return y >= 88 && y < 120 ? dual( x, y ) : 0.0; }, 256, 434 ) );
    int points = 0;
    int roundedWouldPass = 0;
    for( int h = 400; h <= 1100; h += 7 )
    {
        const int margin = h * 20 / 100;
        const int y0 = ( margin + 3 ) / 4 * 4;
        const int tileRows = ( h - margin - y0 ) / 4;
        for( int litRows = std::max( 0, tileRows / 8 - 1 ); litRows <= tileRows / 8 + 2; ++litRows )
        {
            const int tiles = 4 * tileRows;
            const int counted = 4 * litRows;
            const bool enough = counted >= 32 && 8 * counted >= tiles;
            const llrpDualIsoPixelAnswer_t got =
                ask( [&dual, y0, litRows]( int x, int y ) { return y >= y0 && y < y0 + 4 * litRows ? dual( x, y ) : 0.0; }, 64, h );
            if( ( got == LLRP_DISO_PIXELS_YES ) != enough )
                std::printf( "    %d lines: %d of %d tiles: %s\n", h, counted, tiles, name( got ) );
            ASSERT_TRUE( got == ( enough ? LLRP_DISO_PIXELS_YES : LLRP_DISO_PIXELS_UNKNOWN ) );
            ++points;
            roundedWouldPass += !enough && counted >= 32 && counted >= tiles / 8;
        }
    }
    std::printf( "    one in eight: %d points, %d where a rounded limit differs\n", points, roundedWouldPass );
    ASSERT_EQ( 404, points );
    ASSERT_TRUE( roundedWouldPass > 0 );
}

TEST(DualIsoDetect, EveryBandWithEnoughTilesMustShowThePattern)
{
    // bands of a 500-pixel frame: 100..174, 174..248, 248..322, 322..396 (74 wide)
    const Level dual = rows( { 1600, 1600, 400, 400 } );
    const auto bands = [&dual]( std::array<int, 4> kind ) -> Level   // 0 dark, 1 dual, 2 flat, 3 the other phase
    {
        return [dual, kind]( int x, int y ) -> double
        {
            const int band = std::min( 3, std::max( 0, ( x - 100 ) / 74 ) );
            if( kind[band] == 0 ) return 0.0;
            if( kind[band] == 1 ) return dual( x, y );
            if( kind[band] == 3 ) return dual( x, y + 1 );
            return 900.0;
        };
    };
    ASSERT_ANSWER( YES, ask( bands( { 1, 1, 1, 1 } ), 500, 256 ) );
    ASSERT_ANSWER( YES, ask( bands( { 1, 0, 0, 1 } ), 500, 256 ) );      // dark bands do not vote
    ASSERT_ANSWER( UNKNOWN, ask( bands( { 1, 0, 0, 0 } ), 500, 256 ) );  // one lit band is not a frame
    ASSERT_ANSWER( UNKNOWN, ask( bands( { 1, 1, 1, 2 } ), 500, 256 ) );
    ASSERT_ANSWER( UNKNOWN, ask( bands( { 1, 1, 1, 3 } ), 500, 256 ) );  // the same rows in another phase
    ASSERT_ANSWER( NO, ask( bands( { 1, 2, 2, 2 } ), 500, 256 ) );

    // One band flat in part, on 260 lines: rows 52 to 207, ( 208 - 52 ) / 4 = 39 tile rows. All 39 of three bands vote, so the
    // frame's own share stays above 0.80 and the band's share decides: 24 of 39 = 0.615 passes, 23 of 39 = 0.590 does not.
    const auto lastBandFlat = [&dual]( int tileRows ) -> Level
    {
        return [dual, tileRows]( int x, int y ) { return x >= 322 && y < 52 + 4 * tileRows ? 900.0 : dual( x, y ); };
    };
    ASSERT_ANSWER( YES, ask( lastBandFlat( 15 ), 500, 260 ) );
    ASSERT_ANSWER( UNKNOWN, ask( lastBandFlat( 16 ), 500, 260 ) );
    // A band votes from 8 counted tiles: 8 flat ones in the last band stop the YES, 7 do not.
    const auto lastBandFew = [&dual]( int tileRows ) -> Level
    {
        return [dual, tileRows]( int x, int y )
        { return x < 322 ? dual( x, y ) : ( y < 52 + 4 * tileRows ? 900.0 : 0.0 ); };
    };
    ASSERT_ANSWER( UNKNOWN, ask( lastBandFew( 8 ), 500, 260 ) );
    ASSERT_ANSWER( YES, ask( lastBandFew( 7 ), 500, 260 ) );
    // the outer 20 % is not looked at
    const Level bordered = [&dual]( int x, int y ) { return x < 100 || x >= 400 || y < 52 || y >= 208 ? 900.0 : dual( x, y ); };
    ASSERT_ANSWER( YES, ask( bordered, 500, 260 ) );
}

/* Nothing of the outer 20 % counts, for every height from 100 to 300 and every width from 60 to 300. A scan that starts at the
 * margin rounded DOWN takes up to three rows and one column of the border; bands as wide as the central area with a start
 * rounded up take one column of the right border. */
TEST(DualIsoDetect, TheOuterFifthNeverCounts)
{
    const Level dual = rows( { 1600, 1600, 400, 400 } );
    // 256 lines: margin 51, first row 52. Rows 48 to 79 hold the pattern, and 52 to 79 are 7 tile rows, 28 tiles: too few.
    ASSERT_ANSWER( UNKNOWN, ask( [&dual]( int x, int y ) { return y >= 48 && y < 80 ? dual( x, y ) : 0.0; } ) );
    ASSERT_ANSWER( UNKNOWN, ask( [&dual]( int x, int y ) { return y >= 51 && y < 80 ? dual( x, y ) : 0.0; } ) );

    // Both borders hold the pattern and the central area `lit` tile rows of it. 7 rows are 28 tiles and 32 are needed, so
    // one row of tiles taken from a border turns the answer.
    int heights = 0;
    for( int h = 100; h <= 300; ++h )
    {
        const int margin = h * 20 / 100;
        const int y0 = ( margin + 3 ) / 4 * 4;
        ASSERT_TRUE( y0 >= margin && ( h - margin - y0 ) / 4 >= 9 );
        const auto lit = [&]( int tileRows ) -> Level
        {
            return [dual, h, margin, y0, tileRows]( int x, int y )
            {
                const bool border = y < margin || y >= h - margin;
                return border || ( y >= y0 + 4 && y < y0 + 4 + 4 * tileRows ) ? dual( x, y ) : 0.0;
            };
        };
        const llrpDualIsoPixelAnswer_t few = ask( lit( 7 ), 64, h );
        const llrpDualIsoPixelAnswer_t enough = ask( lit( 8 ), 64, h );
        if( few != LLRP_DISO_PIXELS_UNKNOWN || enough != LLRP_DISO_PIXELS_YES )
            std::printf( "    %d lines: 7 tile rows %s, 8 tile rows %s\n", h, name( few ), name( enough ) );
        ASSERT_TRUE( few == LLRP_DISO_PIXELS_UNKNOWN );
        ASSERT_TRUE( enough == LLRP_DISO_PIXELS_YES );
        ++heights;
    }
    // The left and the right border are black in the bright rows and full in the dark ones: one column of it in a band makes the
    // dark rows of that band as bright as the bright ones.
    int widths = 0;
    for( int w = 60; w <= 300; ++w )
    {
        const int margin = w * 20 / 100;
        const llrpDualIsoPixelAnswer_t got = ask( [&]( int x, int y )
        {
            if( x >= margin && x < w - margin ) return dual( x, y );
            return ( y & 3 ) < 2 ? 0.0 : 65535.0 - kBlack - 0.5;
        }, w, 128 );
        if( got != LLRP_DISO_PIXELS_YES ) std::printf( "    %d columns: %s\n", w, name( got ) );
        ASSERT_TRUE( got == LLRP_DISO_PIXELS_YES );
        ++widths;
    }
    std::printf( "    outer fifth: %d heights, %d widths\n", heights, widths );
    ASSERT_EQ( 201, heights );
    ASSERT_EQ( 241, widths );
}

TEST(DualIsoDetect, OrdinaryPicturesAreNotDualIso)
{
    std::mt19937 rng( 7u );
    std::normal_distribution<double> gauss( 0.0, 1.0 );
    std::vector<double> noise( 65536 );
    for( double &n : noise ) n = gauss( rng );
    const auto n = [&noise]( int x, int y ) { return noise[( static_cast<size_t>( y ) * 256 + x ) % noise.size()]; };
    ASSERT_ANSWER( NO, ask( []( int, int y ) { return 500.0 + y * 10.0; } ) );                          // gradient
    ASSERT_ANSWER( NO, ask( [&n]( int x, int y ) { return 60.0 + 10.0 * n( x, y ); } ) );                // dim and noisy
    ASSERT_ANSWER( UNKNOWN, ask( [&n]( int x, int y ) { return 6.0 * n( x, y ); } ) );                   // lens cap
    // a pattern that changes phase half way down
    ASSERT_TRUE( ask( []( int, int y ) { return ( ( ( y & 3 ) == 0 || ( y & 3 ) == 3 ) != ( y >= 128 ) ) ? 400.0 : 1600.0; } )
                 != LLRP_DISO_PIXELS_YES );
    // stripes that repeat every 2, 3, 5, 6, 7, 8 and 16 rows
    for( const int period : { 2, 3, 5, 6, 7, 8, 16 } )
    {
        const llrpDualIsoPixelAnswer_t got = ask( [period]( int, int y ) { return y % period < ( period + 1 ) / 2 ? 1600.0 : 400.0; }, 256, 1080 );
        std::printf( "    stripes every %d rows: %s\n", period, name( got ) );
        ASSERT_TRUE( got != LLRP_DISO_PIXELS_YES );
    }
    // Dual ISO rows under strong noise are still found
    ASSERT_ANSWER( YES, ask( [&n]( int x, int y ) { return ( ( y & 3 ) < 2 ? 300.0 : 75.0 ) + 25.0 * n( x, y ); } ) );
}

TEST(DualIsoDetect, BadInputIsUnknown)
{
    const std::vector<uint16_t> px = frame( 256, 256, rows( { 1600, 1600, 400, 400 } ) );
    ASSERT_ANSWER( UNKNOWN, llrpDetectDualIsoRows( nullptr, 256, 256, 14, kBlack, kWhite ) );
    ASSERT_ANSWER( UNKNOWN, llrpDetectDualIsoRows( px.data(), 0, 256, 14, kBlack, kWhite ) );
    ASSERT_ANSWER( UNKNOWN, llrpDetectDualIsoRows( px.data(), 256, -1, 14, kBlack, kWhite ) );
    ASSERT_ANSWER( UNKNOWN, llrpDetectDualIsoRows( px.data(), 8, 8, 14, kBlack, kWhite ) );
    ASSERT_ANSWER( UNKNOWN, llrpDetectDualIsoRows( px.data(), 256, 256, 16, kBlack, kWhite ) );
    ASSERT_ANSWER( UNKNOWN, llrpDetectDualIsoRows( px.data(), 256, 256, 14, kWhite, kBlack ) );
    // a range of 256 is the least that is judged
    const std::vector<uint16_t> dim = frame( 256, 256, rows( { 120, 120, 40, 40 } ) );
    ASSERT_ANSWER( YES, llrpDetectDualIsoRows( dim.data(), 256, 256, 14, kBlack, kBlack + 256 ) );
    ASSERT_ANSWER( UNKNOWN, llrpDetectDualIsoRows( dim.data(), 256, 256, 14, kBlack, kBlack + 255 ) );
}

// ---- the clip decision -----------------------------------------------------------------------------------------------

namespace
{

constexpr int kW = 128;
constexpr int kH = 128;

/* One letter per frame of the clip: y = Dual ISO rows, n = flat, u = black, x = unreadable, t = the reader throws. */
struct FakeClip
{
    std::string letters;
    int reads = 0;
    double now = 0.0;
    double readMs = 1.0;

    rawlevels::FrameReader reader()
    {
        return [this]( uint32_t f, uint16_t *buf ) -> bool
        {
            ++reads;
            now += readMs;
            const char c = letters.at( f );
            if( c == 't' ) throw std::bad_alloc();
            if( c == 'x' ) return false;
            const std::vector<uint16_t> px =
                frame( kW, kH, c == 'y' ? rows( { 1600, 1600, 400, 400 } ) : rows( { c == 'n' ? 900.0 : 0.0 } ) );
            std::copy( px.begin(), px.end(), buf );
            return true;
        };
    }
    rawlevels::Clock clock() { return [this]() { return now; }; }
    rawlevels::Input input() const
    {
        rawlevels::Input in;
        in.headerBlack = kBlack;
        in.headerWhite = kWhite;
        in.bpp = 14;
        in.frameCount = static_cast<uint32_t>( letters.size() );
        in.width = kW;
        in.height = kH;
        return in;
    }
    dualisopixels::Result check() { return dualisopixels::checkFrames( input(), reader(), clock() ); }
};

struct FakeVideo
{
    mlvObject_t video{};
    llrawprocObject_t llrawproc{};
    explicit FakeVideo( uint32_t frames )
    {
        video.llrawproc = &llrawproc;
        video.RAWI.raw_info.bits_per_pixel = 14;
        video.RAWI.raw_info.black_level = kBlack;
        video.RAWI.raw_info.white_level = kWhite;
        video.RAWI.xRes = kW;
        video.RAWI.yRes = kH;
        video.original_black_level = kBlack;
        video.original_white_level = kWhite;
        video.MLVI.videoClass = 1;
        video.frames = frames;
    }
};

dualisopixels::Resolution resolve( ReceiptSettings *receipt, FakeVideo &video, FakeClip &clip )
{
    return dualisopixels::resolveReceiptDualIso( receipt, &video.video, clip.reader(), clip.clock() );
}

}

TEST(DualIsoPixelDecision, TheVotingTable)
{
    using dualisopixels::Decision;
    struct Row { const char *letters; Decision decision; int reads; const char *reason; };
    const Row table[] = {
        { "yyyyy", Decision::Found, 5, "" },      { "yyyuu", Decision::Found, 5, "" },
        { "uyuyy", Decision::Found, 5, "" },      { "yyuuu", Decision::NotFound, 5, "" },
        { "uuuuu", Decision::NotFound, 5, "" },   { "nyyyy", Decision::NotFound, 1, "" },
        { "yyyyn", Decision::NotFound, 5, "" },   { "yyynn", Decision::NotFound, 4, "" },
        { "yy", Decision::Found, 2, "" },         { "yu", Decision::NotFound, 2, "" },
        { "yyy", Decision::Found, 3, "" },        { "yyu", Decision::NotFound, 3, "" },
        { "yyyy", Decision::Found, 4, "" },       { "yyyu", Decision::NotFound, 4, "" },
        { "y", Decision::NotFound, 1, "" },
        { "xyyyy", Decision::Incomplete, 1, "read" }, { "yyyyx", Decision::Incomplete, 5, "read" },
        { "yyt", Decision::Incomplete, 3, "error" },
    };
    for( const Row &row : table )
    {
        FakeClip clip;
        clip.letters = row.letters;
        const dualisopixels::Result r = clip.check();
        std::printf( "    %s: decision=%d reads=%d reason=%s\n", row.letters, static_cast<int>( r.decision ), clip.reads,
                     qPrintable( r.reason ) );
        ASSERT_TRUE( r.decision == row.decision );
        ASSERT_EQ( row.reads, clip.reads );
        ASSERT_TRUE( r.reason == QLatin1String( row.reason ) );
    }
    // a long clip: the five frames of the RAW levels step, and no other
    FakeClip clip;
    clip.letters = std::string( 101, 'n' );
    for( const uint32_t f : rawlevels::sampleFrames( 101 ) ) clip.letters[f] = 'y';
    ASSERT_TRUE( clip.check().decision == Decision::Found );
    ASSERT_EQ( 5, clip.reads );
}

/* TIMING-BOUND-SWEEP: the budget is 2000 ms and is met AT 2000. For every read time from 0 to 1000 ms in steps of 25, and for
 * a clip of each kind, against an oracle written from the rule: a read starts only while less than the budget is spent, and
 * a decision made at or after the budget is not a decision. */
TEST(DualIsoPixelDecision, TheBudgetHoldsForEveryReadTime)
{
    using dualisopixels::Decision;
    int rowsRun = 0;
    int overBudget = 0;
    for( const char *letters : { "yyyyy", "nnnnn", "uuuuu", "yyyun", "yy", "uy" } )
    {
        for( int step = 0; step <= 40; ++step )
        {
            FakeClip clip;
            clip.letters = letters;
            clip.readMs = step * 25.0;
            double spent = 0.0;
            int reads = 0;
            int yes = 0;
            bool no = false;
            bool late = false;
            const int frames = static_cast<int>( clip.letters.size() );
            for( int f = 0; f < frames && !no && !late; ++f )
            {
                if( spent >= 2000.0 ) { late = true; break; }
                spent += clip.readMs;
                ++reads;
                yes += letters[f] == 'y';
                no = letters[f] == 'n';
            }
            late = late || spent >= 2000.0;
            const Decision want = late ? Decision::Incomplete
                                : !no && ( frames < 5 ? yes == frames : yes >= 3 ) ? Decision::Found : Decision::NotFound;
            const dualisopixels::Result r = clip.check();
            if( r.decision != want || clip.reads != reads )
                std::printf( "    %s at %.0f ms: decision=%d want=%d reads=%d want=%d\n", letters, clip.readMs,
                             static_cast<int>( r.decision ), static_cast<int>( want ), clip.reads, reads );
            ASSERT_TRUE( r.decision == want );
            ASSERT_EQ( reads, clip.reads );
            ASSERT_EQ( late, r.reason == QStringLiteral( "budget" ) );
            ++rowsRun;
            overBudget += late;
        }
    }
    std::printf( "    budget sweep: %d rows, %d over the budget\n", rowsRun, overBudget );
    ASSERT_EQ( 246, rowsRun );
    ASSERT_TRUE( overBudget > 0 && overBudget < rowsRun );
}

/* TIMING-BOUND-SWEEP: the time a decision reports is the time that was tested. The clock moves by 0 to 406 ms at every
 * reading (steps of 7) and by 0, 100 or 399 ms in every read, so the budget runs out between any two steps of the check. */
TEST(DualIsoPixelDecision, ADecisionNeverReportsATimeOverTheBudget)
{
    using dualisopixels::Decision;
    // the readings of a two-frame clip: start, before each read, after the last. A further one would say 2000.
    FakeClip two;
    two.letters = "yy";
    const std::vector<double> readings = { 0.0, 0.0, 1000.0, 1999.0, 2000.0 };
    size_t at = 0;
    const dualisopixels::Result last = dualisopixels::checkFrames(
        two.input(), two.reader(), [&]() { return readings[std::min( at++, readings.size() - 1 )]; } );
    ASSERT_TRUE( last.decision == Decision::Found );
    ASSERT_TRUE( last.ms == 1999.0 );

    int points = 0;
    int decided = 0;
    for( const char *letters : { "yyyyy", "uuuuu", "yn" } )
        for( const double readMs : { 0.0, 100.0, 399.0 } )
            for( int tick = 0; tick <= 406; tick += 7 )
            {
                FakeClip clip;
                clip.letters = letters;
                clip.readMs = readMs;
                const dualisopixels::Result r = dualisopixels::checkFrames(
                    clip.input(), clip.reader(), [&clip, tick]() { const double t = clip.now; clip.now += tick; return t; } );
                const bool inTime = r.ms < 2000.0;
                if( ( r.decision != Decision::Incomplete ) != inTime )
                    std::printf( "    %s read %.0f tick %d: decision=%d ms=%.0f\n", letters, readMs, tick,
                                 static_cast<int>( r.decision ), r.ms );
                ASSERT_EQ( inTime, r.decision != Decision::Incomplete );
                ASSERT_EQ( !inTime, r.reason == QStringLiteral( "budget" ) );
                ++points;
                decided += inTime;
            }
    std::printf( "    clock sweep: %d points, %d decided in time\n", points, decided );
    ASSERT_EQ( 531, points );
    ASSERT_TRUE( decided > 0 && decided < points );

    // a read that fails: "read" inside the budget, "budget" from 2000 ms on
    for( int readMs = 1900; readMs <= 2100; readMs += 25 )
    {
        FakeClip clip;
        clip.letters = "xyyyy";
        clip.readMs = readMs;
        const dualisopixels::Result r = clip.check();
        ASSERT_TRUE( r.decision == Decision::Incomplete );
        ASSERT_TRUE( r.reason == QLatin1String( readMs < 2000 ? "read" : "budget" ) );
    }
}

namespace
{

/* The renderer as the wait sees it: its mutex is held until heldUntil and it has work until busyUntil. */
struct FakeRenderer
{
    double &now;
    double heldUntil;
    double busyUntil;
    bool isIdleNoWait() const { return now >= heldUntil && now >= busyUntil; }
};

/* The same renderer read through isIdle(), which waits for the mutex. */
struct BlockingRenderer : FakeRenderer
{
    bool isIdleNoWait() const { now = std::max( now, heldUntil ); return FakeRenderer::isIdleNoWait(); }
};

}

/* TIMING-BOUND-SWEEP: the wait for the renderer never passes the budget by more than its own pause. The mutex is held for 0 to
 * 2400 ms in steps of 25, the renderer has work for 0, 500, 1990, 2000 or 2100 ms, a pause takes 1 or 15 ms, and the wait
 * begins at 0, 1000, 1999 or 2000 ms. The last part is the control: a read that waits for the mutex breaks the bound. */
TEST(DualIsoPixelDecision, TheWaitForTheRendererStaysInTheBudget)
{
    int points = 0;
    int idle = 0;
    int blockedPast = 0;
    for( int held = 0; held <= 2400; held += 25 )
        for( const double busy : { 0.0, 500.0, 1990.0, 2000.0, 2100.0 } )
            for( const double pauseMs : { 1.0, 15.0 } )
                for( const double entry : { 0.0, 1000.0, 1999.0, 2000.0 } )
                {
                    double now = entry;
                    FakeRenderer renderer{ now, static_cast<double>( held ), busy };
                    const bool got = dualisopixels::waitForIdleRenderer( &renderer, [&now]() { return now; },
                                                                         [&now, pauseMs]() { now += pauseMs; } );
                    const double wait = std::max( 0.0, std::max<double>( held, busy ) - entry );
                    const bool want = entry + std::ceil( wait / pauseMs ) * pauseMs < 2000.0;
                    if( got != want || now > std::max( entry, 2000.0 + pauseMs ) )
                        std::printf( "    held %d busy %.0f pause %.0f entry %.0f: %d want %d at %.0f ms\n", held, busy, pauseMs,
                                     entry, got, want, now );
                    ASSERT_EQ( want, got );
                    ASSERT_TRUE( now <= std::max( entry, 2000.0 + pauseMs ) );
                    ++points;
                    idle += got;

                    now = entry;
                    BlockingRenderer blocking{ { now, static_cast<double>( held ), busy } };
                    dualisopixels::waitForIdleRenderer( &blocking, [&now]() { return now; }, [&now, pauseMs]() { now += pauseMs; } );
                    blockedPast += now > std::max( entry, 2000.0 + pauseMs );
                }
    std::printf( "    renderer wait: %d points, %d idle in time; a blocking read passes the bound at %d\n", points, idle, blockedPast );
    ASSERT_EQ( 3880, points );
    ASSERT_TRUE( idle > 0 && idle < points );
    ASSERT_TRUE( blockedPast > 0 );
    // no renderer: only the budget counts
    FakeRenderer *none = nullptr;
    ASSERT_TRUE( dualisopixels::waitForIdleRenderer( none, []() { return 1999.0; }, []() {} ) );
    ASSERT_FALSE( dualisopixels::waitForIdleRenderer( none, []() { return 2000.0; }, []() {} ) );
}

TEST(DualIsoPixelDecision, TheSanitizerComesBeforeTheQuestion)
{
    // A receipt that a marked clip left (HQ, "the header says so", never asked) on a clip that nothing marks.
    const auto markedClipReceipt = []()
    {
        ReceiptSettings receipt;
        receipt.setDualIso( 1 );
        receipt.setDualIsoForced( DISO_VALID );
        return receipt;
    };
    FakeClip clip;
    clip.letters = "yyyyy";
    FakeVideo video( 5 );
    ReceiptSettings sanitized = markedClipReceipt();
    ASSERT_TRUE( receiptSanitizeClipLocalDualIsoState( &sanitized, &video.video ) );
    ASSERT_TRUE( resolve( &sanitized, video, clip ).result.decision == dualisopixels::Decision::Found );
    ASSERT_EQ( 1, sanitized.dualIso() );
    ASSERT_EQ( DISO_FORCED, sanitized.dualIsoForced() );
    // the other way round the mode of the other clip still stands and nothing is asked
    ReceiptSettings raw = markedClipReceipt();
    ASSERT_FALSE( resolve( &raw, video, clip ).asked );
}

TEST(DualIsoPixelDecision, OnlyAnUnaskedReceiptOfAnUnmarkedClipIsAsked)
{
    const auto run = []( const std::function<void( ReceiptSettings &, FakeVideo & )> &change, uint32_t frames = 5 )
    {
        FakeClip clip;
        clip.letters = std::string( frames, 'y' );
        FakeVideo video( frames );
        ReceiptSettings receipt;
        change( receipt, video );
        const int before = receipt.dualIsoPixelCheck();
        const dualisopixels::Resolution r = resolve( &receipt, video, clip );
        ASSERT_EQ( r.asked, clip.reads > 0 );
        if( !r.asked ) ASSERT_EQ( before, receipt.dualIsoPixelCheck() );
        return r.asked;
    };
    ASSERT_TRUE( run( []( ReceiptSettings &, FakeVideo & ) {} ) );
    ASSERT_FALSE( run( []( ReceiptSettings &r, FakeVideo & ) { r.setDualIsoPixelCheck( 1 ); } ) );
    ASSERT_FALSE( run( []( ReceiptSettings &r, FakeVideo & ) { r.setDualIsoPixelCheck( 2 ); } ) );
    ASSERT_FALSE( run( []( ReceiptSettings &r, FakeVideo & ) { r.setDualIso( 1 ); } ) );
    ASSERT_FALSE( run( []( ReceiptSettings &r, FakeVideo & ) { r.setDualIso( 2 ); } ) );
    ASSERT_FALSE( run( []( ReceiptSettings &r, FakeVideo & ) { r.setRawFixesEnabled( false ); } ) );
    ASSERT_FALSE( run( []( ReceiptSettings &, FakeVideo &v ) { v.video.DISO.blockType[0] = 'D'; v.video.DISO.dualMode = 1; } ) );
    ASSERT_TRUE( run( []( ReceiptSettings &, FakeVideo &v ) { v.video.DISO.blockType[0] = 'D'; v.video.DISO.isoValue = 1600; } ) );
    ASSERT_FALSE( run( []( ReceiptSettings &, FakeVideo &v ) { v.video.is_preview_open = 1; } ) );
    ASSERT_FALSE( run( []( ReceiptSettings &, FakeVideo &v ) { v.video.MLVI.videoClass |= MLV_VIDEO_CLASS_FLAG_MCRAW; } ) );
    ASSERT_FALSE( run( []( ReceiptSettings &, FakeVideo & ) {}, 1 ) );
    // the forced flag the GUI puts on every import does not keep a clip from being asked
    ASSERT_TRUE( run( []( ReceiptSettings &r, FakeVideo & ) { r.setDualIsoForced( DISO_FORCED ); } ) );
    for( const char *value : { "1", "yes" } )
    {
        qputenv( "MLVAPP_NO_DUAL_ISO_PIXEL_CHECK", value );
        const bool asked = run( []( ReceiptSettings &, FakeVideo & ) {} );
        qunsetenv( "MLVAPP_NO_DUAL_ISO_PIXEL_CHECK" );
        ASSERT_FALSE( asked );
    }
    qputenv( "MLVAPP_NO_DUAL_ISO_PIXEL_CHECK", "0" );
    const bool askedAtZero = run( []( ReceiptSettings &, FakeVideo & ) {} );
    qunsetenv( "MLVAPP_NO_DUAL_ISO_PIXEL_CHECK" );
    ASSERT_TRUE( askedAtZero );
}

TEST(DualIsoPixelDecision, WhatEachOutcomeWrites)
{
    const auto fields = []( ReceiptSettings &r )
    {
        return std::array<int, 7>{ r.dualIso(), r.dualIsoForced(), r.dualIsoAutoCorrected(), r.dualIsoPattern(),
                                   r.dualIsoEvCorrection(), r.dualIsoBlackDelta(), r.dualIsoPixelCheck() };
    };
    const auto run = [&]( const std::string &letters, double readMs )
    {
        FakeClip clip;
        clip.letters = letters;
        clip.readMs = readMs;
        FakeVideo video( static_cast<uint32_t>( letters.size() ) );
        ReceiptSettings receipt;
        receipt.setDualIsoForced( 0 );
        receipt.setDualIsoAutoCorrected( 1 );
        receipt.setDualIsoPattern( 3 );
        receipt.setDualIsoEvCorrection( -400 );
        receipt.setDualIsoBlackDelta( 7 );
        const dualisopixels::Resolution r = resolve( &receipt, video, clip );
        std::printf( "    %s\n", qPrintable( dualisopixels::formatFields( r ) ) );
        return fields( receipt );
    };
    const std::array<int, 7> found = { 1, DISO_FORCED, 0, 0, 1, -1, 2 };
    const std::array<int, 7> notFound = { 0, 0, 1, 3, -400, 7, 1 };
    const std::array<int, 7> untouched = { 0, 0, 1, 3, -400, 7, 0 };
    ASSERT_TRUE( run( "yyyyy", 1.0 ) == found );
    ASSERT_TRUE( run( "nnnnn", 1.0 ) == notFound );
    ASSERT_TRUE( run( "uuuuu", 1.0 ) == notFound );
    ASSERT_TRUE( run( "yyyyx", 1.0 ) == untouched );
    ASSERT_TRUE( run( "yyyyy", 500.0 ) == untouched );
}

TEST(DualIsoPixelDecision, TheLogLineNamesTheFramesTheAnswersAndTheDecision)
{
    FakeClip clip;
    clip.letters = "yuyyy";
    FakeVideo video( 5 );
    ReceiptSettings receipt;
    ASSERT_TRUE( dualisopixels::formatFields( resolve( &receipt, video, clip ) )
                 == QStringLiteral( "decision=found frames=5/5 answers=yes,unknown,yes,yes,yes check=0->2 ms=5.0" ) );
    FakeClip bad;
    bad.letters = "xyyyy";
    ReceiptSettings fresh;
    ASSERT_TRUE( dualisopixels::formatFields( resolve( &fresh, video, bad ) )
                 == QStringLiteral( "decision=incomplete frames=0/5 answers=none check=0->0 ms=1.0 reason=read" ) );
    // a decision in time does not print the budget
    dualisopixels::Resolution almost;
    almost.result.ms = 1999.96;
    ASSERT_TRUE( dualisopixels::formatFields( almost ).endsWith( QStringLiteral( " ms=1999.9" ) ) );
}

TEST(DualIsoPixelDecision, TheLevelsTheRawStepMeasuredAreUsed)
{
    // Data clipped at 6000 in both fields under a header that says 15000: by the header the clipped rows are a flat surface
    // (NO), by the measured white they say nothing.
    FakeVideo video( 5 );
    int reads = 0;
    const rawlevels::FrameReader reader = [&reads]( uint32_t, uint16_t *buf )
    {
        ++reads;
        const std::vector<uint16_t> px = frame( kW, kH, rows( { 6000.0 - kBlack } ) );
        std::copy( px.begin(), px.end(), buf );
        return true;
    };
    ReceiptSettings byHeader;
    dualisopixels::resolveReceiptDualIso( &byHeader, &video.video, reader );
    ASSERT_EQ( 1, reads );
    ReceiptSettings measured;
    measured.setRawLevelsSource( rawlevels::SourceAuto );
    measured.setRawBlack( kBlack * 10 );
    measured.setRawWhite( 6000 );
    reads = 0;
    dualisopixels::resolveReceiptDualIso( &measured, &video.video, reader );
    ASSERT_EQ( 5, reads );
}

TEST(DualIsoPixelDecision, ADefaultReceiptIsATemplate)
{
    // a mode found on the clip the template came from does not go to the next clip
    ReceiptSettings found;
    FakeClip clip;
    clip.letters = "yyyyy";
    FakeVideo video( 5 );
    resolve( &found, video, clip );
    ASSERT_EQ( 2, found.dualIsoPixelCheck() );
    dualisopixels::clearForDefaultReceipt( &found );
    ReceiptSettings fresh;
    ASSERT_EQ( 0, found.dualIsoPixelCheck() );
    ASSERT_EQ( fresh.dualIso(), found.dualIso() );
    ASSERT_EQ( fresh.dualIsoForced(), found.dualIsoForced() );
    ASSERT_EQ( fresh.dualIsoEvCorrection(), found.dualIsoEvCorrection() );
    ASSERT_EQ( fresh.dualIsoBlackDelta(), found.dualIsoBlackDelta() );
    // a mode the user saved in the template stays, and only the check is cleared
    ReceiptSettings chosen;
    chosen.setDualIso( 2 );
    chosen.setDualIsoPixelCheck( 1 );
    dualisopixels::clearForDefaultReceipt( &chosen );
    ASSERT_EQ( 2, chosen.dualIso() );
    ASSERT_EQ( 0, chosen.dualIsoPixelCheck() );
}

TEST(DualIsoPixelDecision, OnOverAFindKeepsTheFind)
{
    // The GUI keeps mode 1 of a forced receipt without a merged frame only for Found. A click on On, or a paste of a found
    // receipt, once made it Decided, and the next open switched Dual ISO off.
    for( int check = 0; check <= 2; ++check )
        for( int mode = 0; mode <= 2; ++mode )
            ASSERT_EQ( check == 2 && mode == 1 ? 2 : 1, dualisopixels::checkAfterUserChoice( check, mode ) );

    ReceiptSettings receipt;
    FakeClip clip;
    clip.letters = "yyyyy";
    FakeVideo video( 5 );
    resolve( &receipt, video, clip );
    // copied and pasted: twice through the same rule
    ReceiptSettings pasted;
    pasted.setDualIso( receipt.dualIso() );
    pasted.setDualIsoPixelCheck( dualisopixels::checkAfterUserChoice( receipt.dualIsoPixelCheck(), receipt.dualIso() ) );
    pasted.setDualIsoPixelCheck( dualisopixels::checkAfterUserChoice( pasted.dualIsoPixelCheck(), pasted.dualIso() ) );
    ASSERT_EQ( 1, pasted.dualIso() );
    ASSERT_EQ( 2, pasted.dualIsoPixelCheck() );
    // Off is the user's: it is Decided, and the clip is not asked again
    receipt.setDualIso( 0 );
    receipt.setDualIsoPixelCheck( dualisopixels::checkAfterUserChoice( receipt.dualIsoPixelCheck(), 0 ) );
    ASSERT_EQ( 1, receipt.dualIsoPixelCheck() );
    clip.reads = 0;
    ASSERT_FALSE( resolve( &receipt, video, clip ).asked );
    ASSERT_EQ( 0, clip.reads );
    ASSERT_EQ( 0, receipt.dualIso() );
}

TEST(DualIsoPixelDecision, TheReceiptTag)
{
    const auto read = []( const QByteArray &element )
    {
        ReceiptSettings receipt;
        receipt.setDualIsoPixelCheck( 55 );
        QXmlStreamReader xml( element );
        xml.readNextStartElement();
        if( !dualisopixels::readReceiptXmlElement( &xml, &receipt ) ) return -1;
        return receipt.dualIsoPixelCheck();
    };
    for( int value = 0; value <= 2; ++value )
    {
        ReceiptSettings receipt;
        receipt.setDualIsoPixelCheck( value );
        QByteArray bytes;
        QXmlStreamWriter writer( &bytes );
        dualisopixels::writeReceiptXml( &writer, &receipt );
        ASSERT_EQ( value, read( bytes ) );
    }
    // nothing a writer writes: left alone as decided
    for( const char *text : { "", " 0", "3", "-1", "bad", "0x0", "99999999999" } )
        ASSERT_EQ( 1, read( QByteArray( "<dualIsoPixelCheck>" ) + text + "</dualIsoPixelCheck>" ) );
    for( const char *text : { "-0", "00", "000000000", "01", "+0", "0 " } )
        ASSERT_EQ( 1, read( QByteArray( "<dualIsoPixelCheck>" ) + text + "</dualIsoPixelCheck>" ) );
    // every text of up to three of these characters: only "0", "1" and "2" are what the writer writes
    const std::string alphabet = "0123-+ .x";
    std::vector<std::string> texts = { "" };
    for( size_t from = 0, length = 1; length <= 3; ++length )
    {
        const size_t to = texts.size();
        for( ; from < to; ++from )
            for( const char c : alphabet ) texts.push_back( texts[from] + c );
    }
    ASSERT_EQ( 1 + 9 + 81 + 729, static_cast<int>( texts.size() ) );
    for( const std::string &text : texts )
    {
        const int want = text == "0" ? 0 : text == "2" ? 2 : 1;
        const int got = read( QByteArray( "<dualIsoPixelCheck>" ) + text.c_str() + "</dualIsoPixelCheck>" );
        if( got != want ) std::printf( "    \"%s\" reads as %d, want %d\n", text.c_str(), got, want );
        ASSERT_EQ( want, got );
    }
    // another element, and one of an extension
    ASSERT_EQ( -1, read( "<dualIso>0</dualIso>" ) );
    ASSERT_EQ( -1, read( "<x:dualIsoPixelCheck xmlns:x=\"urn:x\">0</x:dualIsoPixelCheck>" ) );
}

TEST(DualIsoPixelDecision, TheCostWithoutTheDecoder)
{
    // Printed, not asserted: the time of the check itself. The frame is in memory, so the decoder's time comes on top of it.
    struct Size { int w; int h; };
    for( const Size size : { Size{ 1920, 1080 }, Size{ 5760, 3240 } } )
    {
        for( const bool dual : { false, true } )
        {
            const std::vector<uint16_t> px = frame( size.w, size.h, dual ? rows( { 1600, 1600, 400, 400 } ) : rows( { 900 } ) );
            int reads = 0;
            const rawlevels::FrameReader reader = [&px, &reads]( uint32_t, uint16_t *buf )
            {
                ++reads;
                std::copy( px.begin(), px.end(), buf );
                return true;
            };
            rawlevels::Input in;
            in.headerBlack = kBlack;
            in.headerWhite = kWhite;
            in.frameCount = 100;
            in.width = size.w;
            in.height = size.h;
            std::vector<double> ms;
            for( int i = 0; i < 9; ++i ) ms.push_back( dualisopixels::checkFrames( in, reader ).ms );
            std::sort( ms.begin(), ms.end() );
            ASSERT_EQ( dual ? 45 : 9, reads );
            std::printf( "    cost %dx%d %s: %d frame(s), median %.2f ms, max %.2f ms\n", size.w, size.h,
                         dual ? "found" : "ordinary", reads / 9, ms[4], ms[8] );
        }
    }
}

// ---- the GUI call sites ----------------------------------------------------------------------------------------------
// MainWindow.cpp is not linked into a test program, so these rows read it as text.

namespace
{

QString repoSource( const QString &path )
{
    QFile file( repo_file_path( path ) );
    ASSERT_TRUE( file.open( QIODevice::ReadOnly | QIODevice::Text ) );
    return QString::fromUtf8( file.readAll() );
}

QString mainWindowSource() { return repoSource( QStringLiteral( "platform/qt/MainWindow.cpp" ) ); }

/* From the definition `signature` to the next line that is only a closing brace. */
QString memberBody( const QString &source, const char *signature )
{
    const qsizetype at = source.indexOf( QLatin1String( signature ) );
    ASSERT_TRUE( at >= 0 );
    const qsizetype end = source.indexOf( QLatin1String( "\n}\n" ), at );
    ASSERT_TRUE( end > at );
    return source.mid( at, end - at ).simplified();
}

}

TEST(DualIsoPixelGuiWiring, OpeningAClipAsksItBeforeTheModeIsResolved)
{
    const QString body = memberBody( mainWindowSource(), "void MainWindow::setSliders(ReceiptSettings *receipt, bool paste)" );
    const qsizetype sanitizer = body.indexOf( QStringLiteral( "receiptSanitizeClipLocalDualIsoState( receipt, m_pMlvObject );" ) );
    const qsizetype levels = body.indexOf( QStringLiteral( "resolveRawLevelsForReceipt( receipt, false );" ) );
    const qsizetype pixels = body.indexOf( QStringLiteral( "resolveDualIsoPixelsForReceipt( receipt );" ) );
    const qsizetype forced = body.indexOf( QStringLiteral( "if( receipt->dualIsoForced() == -1 )" ) );
    ASSERT_TRUE( sanitizer >= 0 && sanitizer < levels && levels < pixels && pixels < forced );
    // a found clip keeps mode 1; every other forced clip starts as off, as before
    ASSERT_TRUE( body.contains( QStringLiteral(
        "else if( requestedDualIsoMode != 2 && !( requestedDualIsoMode == 1 && receipt->dualIsoPixelCheck() == dualisopixels::Found ) ) "
        "{ receipt->setDualIso( 0 ); }" ) ) );
}

TEST(DualIsoPixelGuiWiring, EveryCallerSanitizesThenValidatesTheLevelsThenAsks)
{
    // The editor is the row above. The parity run: one call with the policy of its GUI side does all three for the headless side,
    // as in a batch export, and the GUI side starts from the header of the clip.
    const QString parity = memberBody( mainWindowSource(), "int MainWindow::runReceiptParity(" );
    const qsizetype opened = parity.indexOf( QStringLiteral( "importNewMlv( clipPath );" ) );
    const qsizetype fromHeader = parity.indexOf( QStringLiteral( "llrpSetDualIsoValidity( m_pMlvObject, 0 );" ) );
    const qsizetype gui = parity.indexOf( QStringLiteral( "setSliders( ACTIVE_RECEIPT, false );" ) );
    ASSERT_TRUE( opened >= 0 && opened < fromHeader && fromHeader < gui );
    ASSERT_EQ( 0, static_cast<int>( parity.count( QStringLiteral( "resolveReceiptDualIso(" ) ) ) );
    // batch: both exports pass a policy, and applyToMlv holds the order
    const QString batch = repoSource( QStringLiteral( "src/batch/BatchRunner.cpp" ) );
    ASSERT_EQ( 2, static_cast<int>( batch.count( QStringLiteral( "ReceiptApplier::applyToMlv(" ) ) ) );
    ASSERT_EQ( 2, static_cast<int>( batch.count(
        QStringLiteral( "ReceiptApplier::applyToMlv( receipt, mlvObject, processingObject, &rawLevelsPolicy );" ) ) ) );
    struct Order { const char *file; const char *from; const char *sanitizer; const char *levels; const char *ask; const char *after; };
    const Order orders[] = {
        { "src/batch/ReceiptApplier.cpp", "void ReceiptApplier::applyToMlv(", "receiptSanitizeClipLocalDualIsoState( receipt, mlvObject );",
          "rawlevels::resolveReceiptRawLevels( receipt, mlvObject, *rawLevels, reader );",
          "dualisopixels::resolveReceiptDualIso( receipt, mlvObject, reader );", "if( receipt->dualIsoForced() == -1 )" },
        { "platform/qt/SessionThumbnailLookAssistWorker.h", "static Result runJob(",
          "receiptSanitizeClipLocalDualIsoState(&result.gradedReceipt, mlv);",
          "rawlevels::resolveReceiptRawLevels(&result.gradedReceipt, mlv, job.rawPolicy);",
          "dualisopixels::resolveReceiptDualIso(&result.gradedReceipt, mlv);", "ReceiptApplier::applyToMlv(&result.gradedReceipt, mlv," },
    };
    for( const Order &o : orders )
    {
        const QString text = repoSource( QString::fromLatin1( o.file ) );
        const qsizetype from = text.indexOf( QLatin1String( o.from ) );
        ASSERT_TRUE( from >= 0 );
        const qsizetype sanitizer = text.indexOf( QLatin1String( o.sanitizer ), from );
        const qsizetype levels = text.indexOf( QLatin1String( o.levels ), from );
        const qsizetype ask = text.indexOf( QLatin1String( o.ask ), from );
        const qsizetype after = text.indexOf( QLatin1String( o.after ), from );
        const bool inOrder = sanitizer >= 0 && sanitizer < levels && levels < ask && ask < after;
        if( !inOrder ) std::printf( "    %s: not in this order\n", o.file );
        ASSERT_TRUE( inOrder );
    }
}

TEST(DualIsoPixelGuiWiring, TheWaitForTheRendererDoesNotBlock)
{
    const QString body = memberBody( mainWindowSource(), "void MainWindow::resolveDualIsoPixelsForReceipt( ReceiptSettings *receipt )" );
    ASSERT_TRUE( body.contains( QStringLiteral( "return dualisopixels::waitForIdleRenderer( m_pRenderThread, "
                                                "[&budget]() { return budget.elapsed(); }, []() { QThread::msleep( 1 ); } ) "
                                                "&& uncached( frame, buf );" ) ) );
    ASSERT_FALSE( body.contains( QStringLiteral( "isIdle()" ) ) );
}

TEST(DualIsoPixelGuiWiring, AClickOnADualIsoButtonIsTheUsersDecision)
{
    const QString source = mainWindowSource();
    ASSERT_TRUE( memberBody( source, "void MainWindow::setupRawLevelsActions()" ).contains( QStringLiteral(
        "{ ui->toolButtonDualIsoOff, ui->toolButtonDualIsoOn, ui->toolButtonDualIsoPreview } ) "
        "connect( button, &QAbstractButton::clicked, this, [this]() { markDualIsoDecidedByUser(); } );" ) ) );
    ASSERT_TRUE( memberBody( source, "void MainWindow::markDualIsoDecidedByUser()" ).contains(
        QStringLiteral( "ACTIVE_RECEIPT->setDualIsoPixelCheck( dualisopixels::checkAfterUserChoice( "
                        "ACTIVE_RECEIPT->dualIsoPixelCheck(), toolButtonDualIsoCurrentIndex() ) );" ) ) );
}

TEST(DualIsoPixelGuiWiring, TheFieldFollowsTheReceipt)
{
    const QString source = mainWindowSource();
    struct Row { const char *signature; const char *statement; };
    const Row table[] = {
        { "void MainWindow::resetReceiptWithDefault( ReceiptSettings *receipt )", "dualisopixels::clearForDefaultReceipt( receipt );" },
        { "void MainWindow::readXmlElementsFromFile(", "receipt->setDualIsoPixelCheck( dualisopixels::kCheckWithoutTag );" },
        { "void MainWindow::readXmlElementsFromFile(", "dualisopixels::readReceiptXmlElement( Rxml, receipt )" },
        { "void MainWindow::writeXmlElementsToFile(", "dualisopixels::writeReceiptXml( xmlWriter, receipt );" },
        { "void MainWindow::resetSliders( void )", "sliders->setDualIsoPixelCheck( dualisopixels::Decided );" },
        { "void MainWindow::replaceReceipt(",
          "if( paste && cdui->checkBoxDualIso->isChecked() ) receiptTarget->setDualIsoPixelCheck( "
          "dualisopixels::checkAfterUserChoice( receiptSource->dualIsoPixelCheck(), receiptSource->dualIso() ) );" },
        { "bool MainWindow::addClipToExportQueue(", "receipt->setDualIsoPixelCheck( GET_RECEIPT( row )->dualIsoPixelCheck() );" },
        { "void MainWindow::on_actionResetReceipt_triggered()",
          "ACTIVE_RECEIPT->setDualIsoPixelCheck( receipt->dualIsoPixelCheck() );" },
        // Both sides of the parity run ask the clip: setSliders for the GUI side, applyToMlv with a policy for the headless one.
        // This row once asked for a call before applyToMlv, which skipped the sanitizer and the RAW levels.
        { "int MainWindow::runReceiptParity(",
          "const rawlevels::Policy headlessRawLevels = rawLevelsImportPolicy( false ); "
          "ReceiptApplier::applyToMlv( &headlessReceipt, video, processing, &headlessRawLevels );" },
    };
    for( const Row &row : table )
    {
        const bool there = memberBody( source, row.signature ).contains( QLatin1String( row.statement ) );
        if( !there ) std::printf( "    not in %s: %s\n", row.signature, row.statement );
        ASSERT_TRUE( there );
    }
}
