// AUTO-DISO-PIXEL-RESCUE-1: the Dual ISO row detector (src/mlv/llrawproc/dualiso_detect.h) on synthetic frames, and the clip
// decision (src/batch/DualIsoPixelCheck) with a fake reader and a fake clock. No clip is opened.
#include "../common/minitest.h"
#include "../common/repo_paths.h"

#include "../../platform/qt/ReceiptSettings.h"
#include "../../src/batch/BatchResume.h"
#include "../../src/batch/DualIsoPixelCheck.h"
#include "../../src/batch/DualIsoPixelCheckXml.h"
#include "../../src/batch/ReceiptSafety.h"

#include <QFile>
#include <QRegularExpression>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <functional>
#include <initializer_list>
#include <new>
#include <random>
#include <set>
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

QString repoText( const char *path )
{
    QFile file( repo_file_path( QString::fromLatin1( path ) ) );
    ASSERT_TRUE( file.open( QIODevice::ReadOnly | QIODevice::Text ) );
    return QString::fromUtf8( file.readAll() );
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

/* The adversary's frame: raw levels of 10000 and 6000 in a file that says white 6000. Both fields are over the white level, so the rows say
 * nothing about a gain, but every tile voted for the pattern. A column counts only when both of its darker samples are below the clipped
 * level. */
TEST(DualIsoDetect, RowsThatDifferOnlyOverTheWhiteLevelDoNotCount)
{
    // `dark` and `bright` are raw levels, `phase` moves the pattern by one row; in every 20 columns `lit` of the darker samples are at `dark`
    // and the others at 9000, which is still a clear step below 14000
    const auto answer = []( int phase, int bright, int dark, int white, int lit = 20 )
    {
        const std::vector<uint16_t> px = frame( 400, 256, [=]( int x, int y ) -> double
        { return ( ( ( y + phase ) & 3 ) < 2 ? bright : x % 20 < lit ? dark : 9000 ) - kBlack; } );
        return llrpDetectDualIsoRows( px.data(), 400, 256, 14, kBlack, white );
    };
    for( const int phase : { 0, 1, 2, 3 } )
    {
        ASSERT_ANSWER( UNKNOWN, answer( phase, 10000, 6000, 6000 ) );
        ASSERT_ANSWER( YES, answer( phase, 10000, 6000, 15000 ) );   // the same rows under a white level that fits them
        // both sides of the limit: black 2048 and white 6048 clip from 2048 + 0.9 * 4000 = 5648 on
        ASSERT_ANSWER( UNKNOWN, answer( phase, 10000, 5648, 6048 ) );
        ASSERT_ANSWER( YES, answer( phase, 10000, 5647, 6048 ) );
        // the bright field alone clipped is ordinary Dual ISO
        ASSERT_ANSWER( YES, answer( phase, 6048, 3000, 6048 ) );
        // the share of the columns: 15 of 20 with a darker sample that is not clipped are the 0.75
        ASSERT_ANSWER( YES, answer( phase, 14000, 3000, 6048, 15 ) );
        ASSERT_ANSWER( UNKNOWN, answer( phase, 14000, 3000, 6048, 14 ) );
    }
    // One pair clipped in both fields is enough: the rows y and y + 2 say nothing here, whatever y + 1 and y + 3 say.
    for( const int clippedPair : { 0, 1 } )
    {
        const std::vector<uint16_t> px = frame( 400, 256, [clippedPair]( int, int y ) -> double
        {
            const bool bright = ( y & 3 ) < 2;
            return ( ( y & 1 ) == clippedPair ? ( bright ? 10000 : 6000 ) : ( bright ? 5000 : 3000 ) ) - kBlack;
        } );
        ASSERT_ANSWER( UNKNOWN, llrpDetectDualIsoRows( px.data(), 400, 256, 14, kBlack, 6000 ) );
    }
    // Against an exact count in whole numbers: 400 frames with random levels around the white level.
    std::mt19937 rng( 17u );
    const auto pick = [&rng]( int from, int to ) { return std::uniform_int_distribution<int>( from, to )( rng ); };
    int yes = 0;
    int refused = 0;
    for( int i = 0; i < 400; ++i )
    {
        const int white = kBlack + 10 * pick( 300, 700 );
        const int dark = pick( kBlack + 200, std::min( white + 1500, kBlack + 7000 ) );
        const int bright = pick( 2 * ( dark - kBlack ) + kBlack, 16383 );   // at least one stop, so the rows always step
        const bool darkClipped = 10 * ( dark - kBlack ) >= 9 * ( white - kBlack );
        const llrpDualIsoPixelAnswer_t got = answer( i & 3, bright, dark, white );
        if( ( got == LLRP_DISO_PIXELS_YES ) == darkClipped )
            std::printf( "    bright %d dark %d white %d: %s\n", bright, dark, white, name( got ) );
        ASSERT_TRUE( got == ( darkClipped ? LLRP_DISO_PIXELS_UNKNOWN : LLRP_DISO_PIXELS_YES ) );
        ++( darkClipped ? refused : yes );
    }
    std::printf( "    levels around the white level: %d yes, %d refused\n", yes, refused );
    ASSERT_TRUE( yes > 50 && refused > 50 );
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
    ASSERT_EQ( 1, llrpDualIsoPairState( 47.0, 31.0, 1.0, 0.0 ) );   // ratio 1.516, difference 16
    ASSERT_EQ( 0, llrpDualIsoPairState( 46.0, 30.5, 1.0, 0.0 ) );   // ratio 1.508, difference 15.5
    // the ratio, the signs and the two "does not count" cases
    ASSERT_EQ( 1, llrpDualIsoPairState( 48.0, 32.0, 1.0, 0.0 ) );
    ASSERT_EQ( 0, llrpDualIsoPairState( 47.0, 32.0, 1.0, 0.0 ) );
    ASSERT_EQ( -1, llrpDualIsoPairState( 32.0, 48.0, 1.0, 0.0 ) );
    ASSERT_EQ( 2, llrpDualIsoPairState( 31.0, -5.0, 1.0, 0.0 ) );
    ASSERT_EQ( 2, llrpDualIsoPairState( 9000.0, 9000.0, 1.0, 0.25 ) );
    ASSERT_EQ( 0, llrpDualIsoPairState( 9000.0, 9000.0, 1.0, 0.24 ) );

    // The share of flat tiles, over the 39 tile rows of the central area of a 260-line frame: the margin is 260 * 20 / 100 = 52, a
    // multiple of 4, so the first row is 52; the lower border starts at 260 - 52 = 208; ( 208 - 52 ) / 4 = 39. Flat above a line.
    const Level dual = rows( { 1600, 1600, 400, 400 } );
    const auto flatRows = [&dual]( int tileRows ) -> Level
    {
        return [dual, tileRows]( int x, int y ) { return y < 52 + 4 * tileRows ? 900.0 : dual( x, y ); };
    };
    ASSERT_ANSWER( UNKNOWN, ask( flatRows( 19 ), 256, 260 ) );  // 0.487 flat
    ASSERT_ANSWER( NO, ask( flatRows( 20 ), 256, 260 ) );       // 0.513 flat
    // Enough counted tiles for a NO: at least 32 (8 tile rows x 4 bands); the rest is dark. A YES needs far more of the frame, so
    // these limits are pinned on a flat surface.
    const auto flatAbove = []( int line ) -> Level { return [line]( int, int y ) { return y < line ? 900.0 : 0.0; }; };
    ASSERT_ANSWER( NO, ask( flatAbove( 52 + 4 * 8 ), 256, 260 ) );
    ASSERT_ANSWER( UNKNOWN, ask( flatAbove( 52 + 4 * 7 ), 256, 260 ) );
    // The same 32 with two bands lit, so that no band is short of tiles: 2 x 15 and 2 x 16. The outer bands of 256 columns: the
    // margin is 51, the first column 52, and ( 256 - 51 - 52 ) / 4 = 38 wide.
    const auto twoBands = []( int tileRows ) -> Level
    {
        return [tileRows]( int x, int y )
        { return y < 52 + 4 * tileRows && ( x < 52 + 38 || x >= 52 + 3 * 38 ) ? 900.0 : 0.0; };
    };
    ASSERT_ANSWER( UNKNOWN, ask( twoBands( 15 ), 256, 260 ) );
    ASSERT_ANSWER( NO, ask( twoBands( 16 ), 256, 260 ) );
    // and at least one in eight: 1024 lines have 152 tile rows (208 to 815), so 18 are too few and 19 enough
    ASSERT_ANSWER( UNKNOWN, ask( flatAbove( 208 + 4 * 18 ), 256, 1024 ) );
    ASSERT_ANSWER( NO, ask( flatAbove( 208 + 4 * 19 ), 256, 1024 ) );
    // The 32 for a YES, in a small frame that is all pattern: 55 lines have the rows 12 to 43 (8 tile rows), 54 lines 12 to 39 (7).
    ASSERT_ANSWER( YES, ask( dual, 256, 55 ) );
    ASSERT_ANSWER( UNKNOWN, ask( dual, 256, 54 ) );
}

/* A pair that just meets a limit counts, whatever the levels are. The detector once divided the sum of a row before it took black away,
 * and the rounded mean of a pair at exactly 1.5 fell below 1.5: every tile was flat and the clip was ordinary for good. */
TEST(DualIsoDetect, ALimitIsNotLostToADivision)
{
    // The adversary's two frames. 320 columns: four bands of 48 from column 64, and any 48 columns hold one whole period. The sums above
    // black are 4614 and 3076, a ratio of exactly 1.5, and then 1538 and 770, a difference of exactly 16 for each of 48 columns.
    ASSERT_ANSWER( YES, ask( []( int x, int y ) { return ( y & 3 ) < 2 ? ( x % 48 < 6 ? 97.0 : 96.0 ) : ( x % 48 < 4 ? 65.0 : 64.0 ); }, 320, 256 ) );
    const std::vector<uint16_t> difference = frame( 320, 256, []( int x, int y )
        { return 2020 - kBlack + ( ( y & 3 ) < 2 ? 32.0 : 16.0 ) + ( x % 48 < 2 ? 1.0 : 0.0 ); } );
    ASSERT_ANSWER( YES, llrpDetectDualIsoRows( difference.data(), 320, 256, 14, 2020, kWhite ) );

    // Against an exact oracle in whole numbers: 900 frames with the sum of a bright row at one of the three limits or up to 2 off it. 160
    // columns: four bands of 24 from column 32.
    std::mt19937 rng( 31u );
    const auto pick = [&rng]( int from, int to ) { return std::uniform_int_distribution<int>( from, to )( rng ); };
    int onALimit = 0;
    int yes = 0;
    int no = 0;
    int unknown = 0;
    for( int i = 0; i < 900; ++i )
    {
        const int black = pick( 1800, 2300 );
        const int off = pick( -2, 2 );
        const int lo = i % 3 == 0 ? pick( 24 * 70, 24 * 400 ) : i % 3 == 1 ? pick( 24 * 17, 24 * 31 ) : pick( 0, 24 * 8 );
        const int hi = ( i % 3 == 0 ? 3 * lo / 2 : i % 3 == 1 ? lo + 24 * 16 : 24 * 32 ) + off;
        const std::vector<uint16_t> px = frame( 160, 128, [black, lo, hi]( int x, int y ) -> double
        {
            const int sum = ( y & 3 ) < 2 ? hi : lo;
            return black - kBlack + sum / 24 + ( x % 24 < sum % 24 ? 1 : 0 );
        } );
        const bool lit = hi >= 24 * 32;
        const bool steps = hi - lo >= 24 * 16 && 2 * hi >= 3 * lo;
        const llrpDualIsoPixelAnswer_t want = !lit ? LLRP_DISO_PIXELS_UNKNOWN : steps ? LLRP_DISO_PIXELS_YES : LLRP_DISO_PIXELS_NO;
        const llrpDualIsoPixelAnswer_t got = llrpDetectDualIsoRows( px.data(), 160, 128, 14, black, kWhite );
        if( got != want ) std::printf( "    black %d sums %d and %d: %s, want %s\n", black, hi, lo, name( got ), name( want ) );
        ASSERT_TRUE( got == want );
        onALimit += hi == 24 * 32 || ( lit && ( hi - lo == 24 * 16 || 2 * hi == 3 * lo ) );
        yes += want == LLRP_DISO_PIXELS_YES;
        no += want == LLRP_DISO_PIXELS_NO;
        unknown += want == LLRP_DISO_PIXELS_UNKNOWN;
    }
    std::printf( "    exact limits: %d on a limit, %d yes, %d no, %d unknown\n", onALimit, yes, no, unknown );
    ASSERT_TRUE( onALimit > 50 && yes > 50 && no > 50 && unknown > 50 );
}

/* On a dark surface one bright column of 60 lifts the mean of a band's row over the ratio. A tile speaks for its band only when most of
 * its columns show the step. */
TEST(DualIsoDetect, AFewColumnsDoNotSpeakForATile)
{
    // The adversary's frame: 400 x 400, 100 above black, and 5952 above black on two of four rows in the columns 139 to 260 and the
    // rows 80 to 319. The bands are 60 wide from column 80, so the outer two hold one bright column each. All 240 tiles voted.
    ASSERT_ANSWER( UNKNOWN, ask( []( int x, int y )
        { return x >= 139 && x <= 260 && y >= 80 && y <= 319 && ( y & 3 ) < 2 ? 5952.0 : 100.0; }, 400, 400 ) );
    // The class: the texture reaches `reach` columns into both outer bands. 45 of 60 is the 0.75 that makes them vote.
    int found = 0;
    for( const bool noisy : { false, true } )
    {
        std::mt19937 rng( 5u );
        std::normal_distribution<double> gauss( 0.0, 6.0 );
        for( int reach = 0; reach <= 60; ++reach )
        {
            const llrpDualIsoPixelAnswer_t got = ask( [&]( int x, int y )
            {
                const bool bright = x >= 140 - reach && x < 260 + reach && ( y & 3 ) < 2;
                return ( bright ? 5952.0 : 100.0 ) + ( noisy ? gauss( rng ) : 0.0 );
            }, 400, 400 );
            const bool want = reach >= 45;
            if( ( got == LLRP_DISO_PIXELS_YES ) != want ) std::printf( "    reach %d noisy %d: %s\n", reach, noisy, name( got ) );
            ASSERT_TRUE( got == ( want ? LLRP_DISO_PIXELS_YES : LLRP_DISO_PIXELS_UNKNOWN ) );
            found += want;
        }
    }
    ASSERT_EQ( 32, found );
    // One column, on both sides of its three limits: a signal of 16, a difference of 8 and a ratio of 1.25. The dark one may lie below
    // black.
    ASSERT_TRUE( llrpDualIsoColumnSteps( 30.5, 22.5 ) );
    ASSERT_FALSE( llrpDualIsoColumnSteps( 30.0, 22.5 ) );
    ASSERT_TRUE( llrpDualIsoColumnSteps( 1250.0, 1000.0 ) );
    ASSERT_FALSE( llrpDualIsoColumnSteps( 1249.0, 1000.0 ) );
    ASSERT_TRUE( llrpDualIsoColumnSteps( 16.0, -4.0 ) );
    ASSERT_FALSE( llrpDualIsoColumnSteps( 15.5, -4.0 ) );
    ASSERT_FALSE( llrpDualIsoColumnSteps( 32.0, 40.0 ) );
    // The second pass's frames, in bands 60 wide. Half of the columns show both steps, a quarter only the even one and a quarter only the
    // odd one: each step alone was in 45 of 60.
    ASSERT_ANSWER( UNKNOWN, ask( []( int x, int y ) -> double
    {
        const int row = y & 3;
        return row == 0 ? ( x % 4 != 3 ? 1600.0 : 400.0 ) : row == 1 ? ( x % 4 != 2 ? 1600.0 : 400.0 ) : 400.0;
    }, 400, 400 ) );
    // A quarter of the columns lit, the others at black in two rows and 8 below it in the other two: no light is no step.
    ASSERT_ANSWER( UNKNOWN, ask( []( int x, int y )
        { return x % 4 == 3 ? ( ( y & 3 ) < 2 ? 1600.0 : 400.0 ) : ( y & 3 ) < 2 ? 0.0 : -8.0; }, 400, 400 ) );
    // `both` of 20 columns show both steps and the rest one of them in turn: 15 of 20 is the 0.75, for every phase.
    for( const int phase : { 0, 1, 2, 3 } )
        for( const int both : { 14, 15 } )
        {
            const llrpDualIsoPixelAnswer_t got = ask( [phase, both]( int x, int y ) -> double
            {
                const int row = ( y + phase ) & 3;
                const int column = x % 20;
                const bool shows = column < both || ( ( y & 1 ) == ( column & 1 ) );
                return row < 2 && shows ? 1600.0 : 400.0;
            }, 400, 400 );
            if( ( got == LLRP_DISO_PIXELS_YES ) != ( both == 15 ) ) std::printf( "    phase %d both %d: %s\n", phase, both, name( got ) );
            ASSERT_TRUE( got == ( both == 15 ? LLRP_DISO_PIXELS_YES : LLRP_DISO_PIXELS_UNKNOWN ) );
        }
    // The columns must step the way the means do: `same` of 10 do, by 5600, and the others step back by 600. The bands are 150 wide.
    const auto mixed = []( int same ) -> Level
    {
        return [same]( int x, int y ) -> double
        {
            const bool first = ( y & 3 ) < 2;
            return x % 10 < same ? ( first ? 6000.0 : 400.0 ) : ( first ? 400.0 : 1000.0 );
        };
    };
    ASSERT_ANSWER( YES, ask( mixed( 8 ), 1000, 256 ) );
    ASSERT_ANSWER( UNKNOWN, ask( mixed( 7 ), 1000, 256 ) );
}

namespace
{

/* What a tile of the central area holds, by band (0 to 3) and tile row (0 to 39): 'd' Dual ISO rows, 'f' flat, 'k' black, 'c'
 * clipped in every row. 270 lines have a margin of 54, so the first row is 56 and the lower border starts at 216: 40 tile rows, 10
 * in each strip. 256 columns: four bands of 38 from column 52. 160 tiles in all. Outside of them the frame is black. */
constexpr int kMapHeight = 270;
using TileMap = std::function<char( int band, int row )>;

Level tiles( const TileMap &map )
{
    return [map]( int x, int y ) -> double
    {
        if( x < 52 || x >= 52 + 4 * 38 || y < 56 || y >= 216 ) return 0.0;
        const char kind = map( ( x - 52 ) / 38, ( y - 56 ) / 4 );
        return kind == 'd' ? ( ( y & 3 ) < 2 ? 1600.0 : 400.0 ) : kind == 'f' ? 900.0 : kind == 'c' ? kWhite - kBlack : 0.0;
    };
}

llrpDualIsoPixelAnswer_t askTiles( const TileMap &map ) { return ask( tiles( map ), 256, kMapHeight ); }

}

/* The review's two ordinary frames, as literal inputs. Before this rule 76 agreeing tiles in two bands, and 40 in a frame that is
 * mostly clipped, made the clip Dual ISO. */
TEST(DualIsoDetect, APatternInAPartOfThePictureIsNotDualIso)
{
    const Level texture = rows( { 1600, 1600, 400, 400 } );
    // A: the pattern in the columns 52 to 127, black elsewhere
    ASSERT_ANSWER( UNKNOWN, ask( [&texture]( int x, int y ) { return x >= 52 && x <= 127 ? texture( x, y ) : 0.0; } ) );
    // B: the pattern in the rows 164 to 203, white elsewhere
    ASSERT_ANSWER( UNKNOWN, ask( [&texture]( int x, int y ) { return y >= 164 && y <= 203 ? texture( x, y ) : kWhite - kBlack; } ) );
    // The class, not only the two literals: every rectangle of bands and strips holds the pattern and the rest is black or clipped.
    // Found only where at least three bands and three strips hold it, which is also more than 60 % of the tiles except for 3 x 3.
    int found = 0;
    int points = 0;
    for( const char rest : { 'k', 'c' } )
        for( int band0 = 0; band0 < 4; ++band0 )
            for( int band1 = band0; band1 < 4; ++band1 )
                for( int strip0 = 0; strip0 < 4; ++strip0 )
                    for( int strip1 = strip0; strip1 < 4; ++strip1 )
                    {
                        const int bands = band1 - band0 + 1;
                        const int strips = strip1 - strip0 + 1;
                        const bool want = bands >= 3 && strips >= 3 && bands * strips * 10 >= 0.60 * 160;
                        const llrpDualIsoPixelAnswer_t got = askTiles( [&]( int band, int row )
                        {
                            return band >= band0 && band <= band1 && row / 10 >= strip0 && row / 10 <= strip1 ? 'd' : rest;
                        } );
                        if( got != ( want ? LLRP_DISO_PIXELS_YES : LLRP_DISO_PIXELS_UNKNOWN ) )
                            std::printf( "    bands %d-%d strips %d-%d in '%c': %s\n", band0, band1, strip0, strip1, rest, name( got ) );
                        ASSERT_TRUE( got == ( want ? LLRP_DISO_PIXELS_YES : LLRP_DISO_PIXELS_UNKNOWN ) );
                        found += want;
                        ++points;
                    }
    std::printf( "    pattern in a part: %d rectangles, %d found\n", points, found );
    ASSERT_EQ( 200, points );
    ASSERT_EQ( 10, found );   // 4 x 4 once, 3 x 4 and 4 x 3 twice each, for black and for clipped
}

TEST(DualIsoDetect, TheShareAndTheSpreadArePinnedOnBothSides)
{
    // 60 % of ALL tiles. The first three bands hold the first three strips (90 of 160, every part has its share), and tiles of the
    // last strip come on top: 96 of 160 is 0.600, 95 is 0.594.
    const auto share = []( int extra ) -> TileMap
    {
        return [extra]( int band, int row )
        { return band < 3 && ( row < 30 || ( row - 30 ) * 3 + band < extra ) ? 'd' : 'k'; };
    };
    ASSERT_ANSWER( YES, askTiles( share( 6 ) ) );
    ASSERT_ANSWER( UNKNOWN, askTiles( share( 5 ) ) );
    ASSERT_ANSWER( UNKNOWN, askTiles( share( 0 ) ) );
    // The same limit to one tile in 400, because 160 tiles cannot tell 0.595 from 0.60. 670 lines have a margin of 134, the first row is
    // 136 and ( 536 - 136 ) / 4 = 100 tile rows. Three bands hold 75 of them, and tiles of the last strip come on top: 240 of 400 is
    // 0.600, 239 is 0.5975.
    const auto tallShare = []( int extra ) -> Level
    {
        return [extra]( int x, int y ) -> double
        {
            if( x < 52 || x >= 52 + 3 * 38 || y < 136 || y >= 536 ) return 0.0;
            const int row = ( y - 136 ) / 4;
            if( row >= 75 && ( row - 75 ) * 3 + ( x - 52 ) / 38 >= extra ) return 0.0;
            return ( y & 3 ) < 2 ? 1600.0 : 400.0;
        };
    };
    ASSERT_ANSWER( YES, ask( tallShare( 15 ), 256, 670 ) );
    ASSERT_ANSWER( UNKNOWN, ask( tallShare( 14 ), 256, 670 ) );
    // Three strips: two are full, the last holds 5 of 10 rows, and the third 6 of 10 (0.60) or 5.
    const auto strips = []( int third ) -> TileMap
    {
        return [third]( int, int row ) { return row < 20 || row % 10 < ( row < 30 ? third : 5 ) ? 'd' : 'k'; };
    };
    ASSERT_ANSWER( YES, askTiles( strips( 6 ) ) );
    ASSERT_ANSWER( UNKNOWN, askTiles( strips( 5 ) ) );        // 30 of 40 rows in every band, but only two strips
    // Three bands: two are full, the last holds 5 of the 10 rows of each strip, and the third 24 of its 40 (0.60) or 23.
    const auto bands = []( int third ) -> TileMap
    {
        return [third]( int band, int row )
        { return band < 2 || ( band == 3 ? row % 10 < 5 : row % 10 < 6 && row / 10 * 6 + row % 10 < third ) ? 'd' : 'k'; };
    };
    ASSERT_ANSWER( YES, askTiles( bands( 24 ) ) );
    ASSERT_ANSWER( UNKNOWN, askTiles( bands( 23 ) ) );
    // 80 % of the counted tiles, with the flat ones spread over the strips: 32 of 160 flat pass (0.800), one more does not (0.794)
    const auto spread = []( bool oneMore ) -> TileMap
    { return [oneMore]( int band, int row ) { return row % 5 == 4 || ( oneMore && row == 0 && band == 0 ) ? 'f' : 'd'; }; };
    ASSERT_ANSWER( YES, askTiles( spread( false ) ) );
    ASSERT_ANSWER( UNKNOWN, askTiles( spread( true ) ) );
    // A strip that mostly shows something else stops the YES, as a band does: 4 of its 10 rows flat pass, 5 do not
    const auto flatTop = []( int flat ) -> TileMap { return [flat]( int, int row ) { return row < flat ? 'f' : 'd'; }; };
    ASSERT_ANSWER( YES, askTiles( flatTop( 4 ) ) );
    ASSERT_ANSWER( UNKNOWN, askTiles( flatTop( 5 ) ) );
    // and it does so from 8 counted tiles on
    const auto fewFlat = []( int flat ) -> TileMap
    { return [flat]( int band, int row ) { return row >= 10 ? 'd' : row * 4 + band < flat ? 'f' : 'k'; }; };
    ASSERT_ANSWER( YES, askTiles( fewFlat( 7 ) ) );
    ASSERT_ANSWER( UNKNOWN, askTiles( fewFlat( 8 ) ) );
}

/* The rule against an exact oracle: 1000 made-up frames of tiles, each tile Dual ISO, flat or black, with shares around the limits.
 * The oracle counts in whole numbers (60 % is 3 of 5, 80 % is 4 of 5), so no rounding of the detector can agree with itself. */
TEST(DualIsoDetect, TheRuleAgreesWithAnExactCount)
{
    std::mt19937 rng( 23u );
    std::uniform_int_distribution<int> percent( 0, 99 );
    int yes = 0;
    int no = 0;
    int unknown = 0;
    for( int i = 0; i < 1000; ++i )
    {
        std::array<char, 160> kind{};
        const int dualPercent = 50 + percent( rng ) / 2;
        const int flatPercent = i % 4 == 0 ? percent( rng ) : percent( rng ) / 8;
        const int weakBand = percent( rng ) % 5;     // 4: none
        const int weakStrip = percent( rng ) % 5;
        for( int t = 0; t < 160; ++t )
        {
            const bool weak = t % 4 == weakBand || t / 40 == weakStrip;
            kind[static_cast<size_t>( t )] = percent( rng ) < flatPercent ? 'f' : percent( rng ) < ( weak ? dualPercent / 2 : dualPercent ) ? 'd' : 'k';
        }
        std::array<int, 4> bandDual{}, bandFlat{}, stripDual{}, stripFlat{};
        int dual = 0;
        int flat = 0;
        for( int t = 0; t < 160; ++t )
        {
            const char k = kind[static_cast<size_t>( t )];
            const size_t band = static_cast<size_t>( t % 4 );
            const size_t strip = static_cast<size_t>( t / 40 );
            dual += k == 'd';
            flat += k == 'f';
            bandDual[band] += k == 'd';
            bandFlat[band] += k == 'f';
            stripDual[strip] += k == 'd';
            stripFlat[strip] += k == 'f';
        }
        int bands = 0;
        int strips = 0;
        bool against = false;
        for( size_t p = 0; p < 4; ++p )
        {
            bands += 5 * bandDual[p] >= 3 * 40;
            strips += 5 * stripDual[p] >= 3 * 40;
            against = against || ( bandDual[p] + bandFlat[p] >= 8 && 5 * bandDual[p] < 3 * ( bandDual[p] + bandFlat[p] ) )
                              || ( stripDual[p] + stripFlat[p] >= 8 && 5 * stripDual[p] < 3 * ( stripDual[p] + stripFlat[p] ) );
        }
        const int counted = dual + flat;
        const llrpDualIsoPixelAnswer_t want =
            counted < 32 || 8 * counted < 160 ? LLRP_DISO_PIXELS_UNKNOWN
            : 2 * flat > counted ? LLRP_DISO_PIXELS_NO
            : 5 * dual >= 4 * counted && 5 * dual >= 3 * 160 && bands >= 3 && strips >= 3 && !against ? LLRP_DISO_PIXELS_YES
                                                                                                     : LLRP_DISO_PIXELS_UNKNOWN;
        const llrpDualIsoPixelAnswer_t got =
            askTiles( [&kind]( int band, int row ) { return kind[static_cast<size_t>( row * 4 + band )]; } );
        if( got != want )
            std::printf( "    frame %d: %d dual, %d flat, %d bands, %d strips: %s, want %s\n", i, dual, flat, bands, strips, name( got ),
                         name( want ) );
        ASSERT_TRUE( got == want );
        yes += want == LLRP_DISO_PIXELS_YES;
        no += want == LLRP_DISO_PIXELS_NO;
        unknown += want == LLRP_DISO_PIXELS_UNKNOWN;
    }
    std::printf( "    exact count: %d yes, %d no, %d unknown\n", yes, no, unknown );
    ASSERT_TRUE( yes > 50 && no > 50 && unknown > 50 );
}

/* "One in eight" against the exact share, for every height from 400 to 1100 in steps of 7 and lit tiles on both sides of the
 * limit. 32 of 260 tiles is 0.123 and too few; a limit rounded down to whole tiles let it pass. The 260: a fifth of 436 lines is
 * 87.2, so the margin is 88 and the lower border starts at 348; ( 348 - 88 ) / 4 = 65 tile rows of 4 bands. The lit
 * tiles are a flat surface: so few tiles can say NO, but never YES. */
TEST(DualIsoDetect, OneTileInEightIsNotRounded)
{
    ASSERT_ANSWER( UNKNOWN, ask( []( int, int y ) { return y >= 88 && y < 120 ? 900.0 : 0.0; }, 256, 436 ) );
    int points = 0;
    int roundedWouldPass = 0;
    for( int h = 400; h <= 1100; h += 7 )
    {
        const int margin = ( h + 4 ) / 5;
        const int y0 = ( margin + 3 ) / 4 * 4;
        const int tileRows = ( h - margin - y0 ) / 4;
        for( int litRows = std::max( 0, tileRows / 8 - 1 ); litRows <= tileRows / 8 + 2; ++litRows )
        {
            const int tiles = 4 * tileRows;
            const int counted = 4 * litRows;
            const bool enough = counted >= 32 && 8 * counted >= tiles;
            const llrpDualIsoPixelAnswer_t got =
                ask( [y0, litRows]( int, int y ) { return y >= y0 && y < y0 + 4 * litRows ? 900.0 : 0.0; }, 64, h );
            if( ( got == LLRP_DISO_PIXELS_NO ) != enough )
                std::printf( "    %d lines: %d of %d tiles: %s\n", h, counted, tiles, name( got ) );
            ASSERT_TRUE( got == ( enough ? LLRP_DISO_PIXELS_NO : LLRP_DISO_PIXELS_UNKNOWN ) );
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
    ASSERT_ANSWER( YES, ask( bands( { 1, 0, 1, 1 } ), 500, 256 ) );      // one dark band does not vote
    ASSERT_ANSWER( UNKNOWN, ask( bands( { 1, 0, 0, 1 } ), 500, 256 ) );  // half of the picture is not enough
    ASSERT_ANSWER( UNKNOWN, ask( bands( { 1, 0, 0, 0 } ), 500, 256 ) );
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

/* Nothing of the outer 20 % counts, for every height from 100 to 300 and every width from 60 to 300. A row or a column that the
 * fifth covers in part belongs to it: the oracle here is ( n + 4 ) / 5, the fifth rounded up. A scan that starts at the margin
 * rounded DOWN takes up to three rows and one column of the border; bands as wide as the central area with a start rounded up take
 * one column of the right border. This row once took the detector's own rounded-down margin for its oracle and missed that. */
TEST(DualIsoDetect, TheOuterFifthNeverCounts)
{
    const Level dual = rows( { 1600, 1600, 400, 400 } );
    // The adversary's frame: a fifth of 104 lines is 20.8, so row 20 is border. Rows 20 to 51 are flat and lit; from 24 on they are
    // 7 tile rows, 28 tiles. With the tiles of row 20 they were 32 and said NO.
    ASSERT_ANSWER( UNKNOWN, ask( []( int, int y ) { return y >= 20 && y < 52 ? 900.0 : 0.0; }, 320, 104 ) );
    // 256 lines: margin 52. Rows 48 to 79 are flat and lit, and 52 to 79 are 7 tile rows, 28 tiles: too few for a NO.
    ASSERT_ANSWER( UNKNOWN, ask( []( int, int y ) { return y >= 48 && y < 80 ? 900.0 : 0.0; } ) );
    ASSERT_ANSWER( UNKNOWN, ask( []( int, int y ) { return y >= 51 && y < 80 ? 900.0 : 0.0; } ) );

    // Both borders are flat and lit, and so are `lit` tile rows of the central area. 7 rows are 28 tiles and 32 are needed, so
    // one row of tiles taken from a border turns the answer.
    int heights = 0;
    for( int h = 100; h <= 300; ++h )
    {
        const int margin = ( h + 4 ) / 5;
        const int y0 = ( margin + 3 ) / 4 * 4;
        ASSERT_TRUE( y0 >= margin && ( h - margin - y0 ) / 4 >= 9 );
        const auto lit = [&]( int tileRows ) -> Level
        {
            return [h, margin, y0, tileRows]( int, int y )
            {
                const bool border = y < margin || y >= h - margin;
                return border || ( y >= y0 + 4 && y < y0 + 4 + 4 * tileRows ) ? 900.0 : 0.0;
            };
        };
        const llrpDualIsoPixelAnswer_t few = ask( lit( 7 ), 64, h );
        const llrpDualIsoPixelAnswer_t enough = ask( lit( 8 ), 64, h );
        if( few != LLRP_DISO_PIXELS_UNKNOWN || enough != LLRP_DISO_PIXELS_NO )
            std::printf( "    %d lines: 7 tile rows %s, 8 tile rows %s\n", h, name( few ), name( enough ) );
        ASSERT_TRUE( few == LLRP_DISO_PIXELS_UNKNOWN );
        ASSERT_TRUE( enough == LLRP_DISO_PIXELS_NO );
        ++heights;
    }
    // The left and the right border are black in the bright rows and full in the dark ones: one column of it in a band makes the
    // dark rows of that band as bright as the bright ones.
    int widths = 0;
    for( int w = 60; w <= 300; ++w )
    {
        const int margin = ( w + 4 ) / 5;
        const std::vector<uint16_t> px = frame( w, 128, [&]( int x, int y )
        {
            if( x >= margin && x < w - margin ) return dual( x, y );
            return ( y & 3 ) < 2 ? 0.0 : 65535.0 - kBlack - 0.5;
        } );
        // counted, not only answered: three clean bands are enough for a YES, and a border column spoils only the outer ones
        llrpDualIsoTiles_t counts;
        const llrpDualIsoPixelAnswer_t got = llrpCountDualIsoRows( px.data(), w, 128, 14, kBlack, kWhite, &counts );
        if( got != LLRP_DISO_PIXELS_YES || counts.votes[0] != counts.tiles )
            std::printf( "    %d columns: %s, %d of %d tiles\n", w, name( got ), counts.votes[0], counts.tiles );
        ASSERT_TRUE( got == LLRP_DISO_PIXELS_YES );
        ASSERT_EQ( counts.tiles, counts.votes[0] );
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

TEST(DualIsoDetect, TheCountsAreOfAllTiles)
{
    // input A of the review: 38 tile rows, two of four bands
    const std::vector<uint16_t> px = frame( 256, 256, []( int x, int y ) { return x >= 52 && x <= 127 ? ( ( y & 3 ) < 2 ? 1600.0 : 400.0 ) : 0.0; } );
    llrpDualIsoTiles_t counts;
    llrpCountDualIsoRows( px.data(), 256, 256, 14, kBlack, kWhite, &counts );
    ASSERT_EQ( 152, counts.tiles );
    ASSERT_EQ( 76, counts.votes[0] );
    ASSERT_EQ( 76, llrpDualIsoCountedTiles( &counts ) );
    // refused input leaves no old numbers behind
    llrpCountDualIsoRows( px.data(), 256, 256, 16, kBlack, kWhite, &counts );
    ASSERT_EQ( 0, counts.tiles + llrpDualIsoCountedTiles( &counts ) );
}

// ---- the clip decision -----------------------------------------------------------------------------------------------

namespace
{

constexpr int kW = 128;
constexpr int kH = 128;

/* One letter per frame of the clip: y = Dual ISO rows, n = flat, u = black, x = unreadable, t = the reader throws, i = it throws
 * something that is no std::exception. */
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
            if( c == 'i' ) throw 7;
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
    return dualisopixels::resolveReceiptDualIso( receipt, &video.video, rawlevels::importPolicy( true ), clip.reader(), clip.clock() );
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
        { "yyt", Decision::Incomplete, 3, "error" }, { "iy", Decision::Incomplete, 1, "error" },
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
    // the readings of a two-frame clip: start, before and after each read, and at the end. A further one would say 2000.
    FakeClip two;
    two.letters = "yy";
    const std::vector<double> readings = { 0.0, 0.0, 500.0, 1000.0, 1500.0, 1999.0, 2000.0 };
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

/* TIMING-BOUND-SWEEP: a frame that comes after the budget is not looked at. For every read time from 0 to 2400 ms in steps of 25, and
 * for a first reading that comes 0 or 10 ms before the first read: the answers are those of the frames that came before 2000 ms. The
 * scan of a big frame takes tens of milliseconds, and it once ran for a frame that came at 2100 ms, only to be thrown away. */
TEST(DualIsoPixelDecision, NoFrameIsLookedAtAfterTheBudget)
{
    int points = 0;
    int lateFrames = 0;
    for( const double lead : { 0.0, 10.0 } )
        for( int readMs = 0; readMs <= 2400; readMs += 25 )
        {
            FakeClip clip;
            clip.letters = "yyyyy";
            clip.readMs = readMs;
            bool started = false;
            const dualisopixels::Result r = dualisopixels::checkFrames( clip.input(), clip.reader(), [&clip, &started, lead]()
            {
                const double t = clip.now;
                if( !started ) clip.now += lead;
                started = true;
                return t;
            } );
            int reads = 0;
            int inTime = 0;
            for( double t = lead; reads < 5 && t < 2000.0; )
            {
                ++reads;
                t += readMs;
                inTime += t < 2000.0;
            }
            const int looked = static_cast<int>( r.answers.size() );
            if( looked != inTime || clip.reads != reads )
                std::printf( "    read %d ms, lead %.0f: %d read, %d looked at, want %d and %d\n", readMs, lead, clip.reads, looked, reads, inTime );
            ASSERT_EQ( reads, clip.reads );
            ASSERT_EQ( inTime, looked );
            ++points;
            lateFrames += reads - inTime;
        }
    std::printf( "    late frames: %d points, %d frames came too late\n", points, lateFrames );
    ASSERT_EQ( 194, points );
    ASSERT_TRUE( lateFrames > 0 );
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

/* TIMING-BOUND-SWEEP: the wait and the check on one clock, composed as the editor does it. The renderer is busy until 1900 to
 * 2100 ms in steps of 1, a pause takes 1 or 15 ms, the frame read 0, 1 or 50 ms, and the check reads the clock 0 to 20 ms after the
 * editor started. An open that ran out of time says "budget", never "read". The last part is the control: with a clock of its own
 * for the wait, started `lead` ms before the check's, the two disagree. */
TEST(DualIsoPixelDecision, TheWaitAndTheCheckCountFromOneStart)
{
    using dualisopixels::Decision;
    int points = 0;
    int outOfTime = 0;
    int twoClocksBlameTheRead = 0;
    for( int busy = 1900; busy <= 2100; ++busy )
        for( const double pauseMs : { 1.0, 15.0 } )
            for( const double readMs : { 0.0, 1.0, 50.0 } )
                for( const double lead : { 0.0, 5.0, 20.0 } )
                    for( const bool oneClock : { true, false } )
                    {
                        FakeClip clip;
                        clip.letters = "yy";
                        clip.readMs = readMs;
                        FakeRenderer renderer{ clip.now, 0.0, static_cast<double>( busy ) };
                        clip.now = lead;                  // the editor started at 0; the first reading of the check comes now
                        double start = -1.0;
                        const rawlevels::Clock clock = [&clip, &start]()
                        {
                            if( start < 0.0 ) start = clip.now;
                            return clip.now - start;
                        };
                        const rawlevels::Clock early = [&clip]() { return clip.now; };
                        const rawlevels::FrameReader read = clip.reader();
                        const rawlevels::FrameReader reader = [&]( uint32_t frame, uint16_t *buf )
                        {
                            return dualisopixels::waitForIdleRenderer( &renderer, oneClock ? clock : early,
                                                                       [&clip, pauseMs]() { clip.now += pauseMs; } )
                                && read( frame, buf );
                        };
                        const dualisopixels::Result r = dualisopixels::checkFrames( clip.input(), reader, clock );
                        const bool inTime = clock() < 2000.0;
                        if( !oneClock )
                        {
                            twoClocksBlameTheRead += r.reason == QStringLiteral( "read" );
                            continue;
                        }
                        if( ( r.decision == Decision::Found ) != inTime || ( r.reason == QStringLiteral( "budget" ) ) == inTime )
                            std::printf( "    busy %d pause %.0f read %.0f lead %.0f: decision=%d reason=%s at %.0f ms\n", busy, pauseMs,
                                         readMs, lead, static_cast<int>( r.decision ), qPrintable( r.reason ), clock() );
                        ASSERT_EQ( inTime, r.decision == Decision::Found );
                        ASSERT_EQ( !inTime, r.reason == QStringLiteral( "budget" ) );
                        ++points;
                        outOfTime += !inTime;
                    }
    std::printf( "    one clock: %d points, %d out of time; with two clocks %d blame the read\n", points, outOfTime, twoClocksBlameTheRead );
    ASSERT_EQ( 3618, points );
    ASSERT_TRUE( outOfTime > 0 && outOfTime < points );
    ASSERT_TRUE( twoClocksBlameTheRead > 0 );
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
    const rawlevels::Policy policy = rawlevels::importPolicy( true );
    dualisopixels::resolveReceiptDualIso( &byHeader, &video.video, policy, reader );
    ASSERT_EQ( 1, reads );
    ReceiptSettings measured;
    measured.setRawLevelsSource( rawlevels::SourceAuto );
    measured.setRawBlack( kBlack * 10 );
    measured.setRawWhite( 6000 );
    reads = 0;
    dualisopixels::resolveReceiptDualIso( &measured, &video.video, policy, reader );
    ASSERT_EQ( 5, reads );
}

/* With the RAW levels validation off no frame is read on open, whatever the clip holds: a read on a share that hangs would hold
 * the window. The clip stays unasked, and the log says why. A receipt that was opened that way keeps its mark, so batch and a
 * later open agree with it. */
TEST(DualIsoPixelDecision, WithTheRawLevelsValidationOffNoFrameIsRead)
{
    for( int source = rawlevels::SourceLegacy; source <= rawlevels::SourceValidationOff; ++source )
        for( const bool enabled : { true, false } )
        {
            FakeClip clip;
            clip.letters = "yyyyy";
            clip.readMs = 30000.0;   // the share of the review: one read takes 30 s
            FakeVideo video( 5 );
            ReceiptSettings receipt;
            receipt.setRawLevelsSource( source );
            const dualisopixels::Resolution r = dualisopixels::resolveReceiptDualIso(
                &receipt, &video.video, rawlevels::importPolicy( enabled ), clip.reader(), clip.clock() );
            const bool read = enabled && source != rawlevels::SourceValidationOff;
            ASSERT_EQ( read ? 1 : 0, clip.reads );
            ASSERT_EQ( read, r.asked );
            ASSERT_EQ( !read, r.validationOff );
            ASSERT_EQ( 0, receipt.dualIsoPixelCheck() );
            ASSERT_EQ( 0, receipt.dualIso() );
            if( !read )
                ASSERT_TRUE( dualisopixels::formatFields( r )
                             == QStringLiteral( "decision=skipped check=0->0 reason=raw_levels_validation_off" ) );
        }
    // only a clip that would have been asked is named in the log
    const rawlevels::Policy off = rawlevels::importPolicy( false );
    FakeClip clip;
    clip.letters = "yyyyy";
    FakeVideo video( 5 );
    ReceiptSettings decided;
    decided.setDualIsoPixelCheck( dualisopixels::Decided );
    ASSERT_FALSE( dualisopixels::resolveReceiptDualIso( &decided, &video.video, off, clip.reader() ).validationOff );
    FakeVideo marked( 5 );
    marked.video.DISO.blockType[0] = 'D';
    marked.video.DISO.dualMode = 1;
    ReceiptSettings fresh;
    ASSERT_FALSE( dualisopixels::resolveReceiptDualIso( &fresh, &marked.video, off, clip.reader() ).validationOff );
    ASSERT_EQ( 0, clip.reads );
}

/* The editor may only read frames that the RAW levels step has just read. Everything that keeps a clip from being asked comes first, so
 * the log names only a clip that would have been asked. */
TEST(DualIsoPixelDecision, WithoutAnEarlierReadTheClipStaysUnasked)
{
    const auto ask = []( ReceiptSettings &receipt, FakeVideo &video, FakeClip &clip, bool enabled, bool mayReadFirst )
    {
        return dualisopixels::resolveReceiptDualIso( &receipt, &video.video, rawlevels::importPolicy( enabled ), clip.reader(), clip.clock(),
                                                     mayReadFirst );
    };
    FakeClip clip;
    clip.letters = "yyyyy";
    FakeVideo video( 5 );
    ReceiptSettings receipt;
    const dualisopixels::Resolution r = ask( receipt, video, clip, true, false );
    ASSERT_EQ( 0, clip.reads );
    ASSERT_TRUE( r.framesNotRead && !r.asked && !r.validationOff );
    ASSERT_EQ( 0, receipt.dualIsoPixelCheck() );
    ASSERT_EQ( 0, receipt.dualIso() );
    ASSERT_TRUE( dualisopixels::formatFields( r ) == QStringLiteral( "decision=skipped check=0->0 reason=frames_not_read_yet" ) );
    const dualisopixels::Resolution off = ask( receipt, video, clip, false, false );
    ASSERT_TRUE( off.validationOff && !off.framesNotRead );
    ReceiptSettings decided;
    decided.setDualIsoPixelCheck( dualisopixels::Decided );
    ASSERT_FALSE( ask( decided, video, clip, true, false ).framesNotRead );
    ASSERT_EQ( 0, clip.reads );
    // the same clip on a later open whose levels step reads
    ASSERT_TRUE( ask( receipt, video, clip, true, true ).asked );
    ASSERT_EQ( 2, receipt.dualIsoPixelCheck() );
}

/* A session thumbnail that comes back late. `started` is the receipt that the job got, `made` what the job's check put into its copy. */
TEST(DualIsoPixelDecision, AThumbnailOfOtherSettingsIsThrownAway)
{
    const auto fits = []( ReceiptSettings started, ReceiptSettings made, ReceiptSettings now, bool validationOn = true )
    {
        return dualisopixels::thumbnailStillFits( started, made, now, validationOn );
    };
    const ReceiptSettings unasked;
    ReceiptSettings found;
    FakeClip clip;
    clip.letters = "yyyyy";
    FakeVideo video( 5 );
    resolve( &found, video, clip );
    ASSERT_EQ( 1, found.dualIso() );
    ReceiptSettings ordinary;
    ordinary.setDualIsoPixelCheck( dualisopixels::Decided );

    // nothing happened meanwhile, or the clip was opened and gave the same answer
    ASSERT_TRUE( fits( unasked, found, unasked ) );
    ASSERT_TRUE( fits( unasked, found, found ) );
    ASSERT_TRUE( fits( unasked, ordinary, unasked ) );
    ASSERT_TRUE( fits( unasked, ordinary, ordinary ) );
    // an Off that was pasted or clicked before the clip was ever asked changes the check alone, and the picture is a merged one
    ASSERT_FALSE( fits( unasked, found, ordinary ) );
    // The editor opened the clip since and left it unasked, because its levels are pinned to the header: it shows the clip unmerged.
    ReceiptSettings opened = unasked;
    opened.setLoaded();
    ASSERT_FALSE( fits( unasked, found, opened ) );
    ASSERT_TRUE( fits( unasked, ordinary, opened ) );
    opened = found;
    opened.setLoaded();
    ASSERT_TRUE( fits( unasked, found, opened ) );
    ASSERT_TRUE( fits( unasked, found, opened, false ) );
    // Not opened yet, but it will open unmerged: the validation was switched off meanwhile, or the RAW levels of the clip were changed. The
    // editor then asks with other levels than the job did, or does not ask at all. An unmerged picture is right in any case.
    ASSERT_FALSE( fits( unasked, found, unasked, false ) );
    ASSERT_TRUE( fits( unasked, ordinary, unasked, false ) );
    const std::vector<std::function<void( ReceiptSettings & )>> levels = {
        []( ReceiptSettings &r ) { r.setRawLevelsSource( rawlevels::SourceHeaderPinned ); },
        []( ReceiptSettings &r ) { r.setRawBlack( kBlack * 10 + 10 ); }, []( ReceiptSettings &r ) { r.setRawWhite( kWhite - 1 ); },
    };
    for( size_t i = 0; i < levels.size(); ++i )
    {
        ReceiptSettings changed = unasked;
        levels[i]( changed );
        if( fits( unasked, found, changed ) ) std::printf( "    change %d of the levels is not seen\n", static_cast<int>( i ) );
        ASSERT_FALSE( fits( unasked, found, changed ) );
        ASSERT_TRUE( fits( unasked, ordinary, changed ) );
        // the job got these levels too, or the clip was found with them
        ASSERT_TRUE( fits( changed, found, changed ) );
        ReceiptSettings asked = found;
        levels[i]( asked );
        ASSERT_TRUE( fits( unasked, found, asked ) );
    }
    // Off, Preview, and the other settings of a found clip
    ReceiptSettings now = found;
    now.setDualIso( 0 );
    ASSERT_FALSE( fits( unasked, found, now ) );
    ASSERT_FALSE( fits( found, found, now ) );
    const std::vector<std::function<void( ReceiptSettings & )>> changes = {
        []( ReceiptSettings &r ) { r.setDualIso( 2 ); }, []( ReceiptSettings &r ) { r.setDualIsoPattern( 5 ); },
        []( ReceiptSettings &r ) { r.setDualIsoEvCorrection( -400 ); }, []( ReceiptSettings &r ) { r.setDualIsoBlackDelta( 7 ); },
        []( ReceiptSettings &r ) { r.setDualIsoInterpolation( r.dualIsoInterpolation() + 1 ); },
        []( ReceiptSettings &r ) { r.setDualIsoAliasMap( r.dualIsoAliasMap() + 1 ); },
        []( ReceiptSettings &r ) { r.setDualIsoFrBlending( r.dualIsoFrBlending() + 1 ); },
        []( ReceiptSettings &r ) { r.setDualIsoForced( DISO_VALID ); }, []( ReceiptSettings &r ) { r.setRawFixesEnabled( false ); },
    };
    for( size_t i = 0; i < changes.size(); ++i )
    {
        now = found;
        changes[i]( now );
        const bool kept = fits( unasked, found, now ) || fits( found, found, now );
        if( kept ) std::printf( "    change %d is not seen\n", static_cast<int>( i ) );
        ASSERT_FALSE( kept );
    }
    // the raw fix switch decides whether the clip is asked, also on a clip with Dual ISO off
    now = ordinary;
    now.setRawFixesEnabled( false );
    ASSERT_FALSE( fits( unasked, ordinary, now ) );
    // On, clicked on a clip that is off
    now = ordinary;
    now.setDualIso( 1 );
    ASSERT_FALSE( fits( ordinary, ordinary, now ) );

    // A clip whose header names it, opened and drawn meanwhile: the calibration in its receipt has no effect, and its picture stays.
    ReceiptSettings marked;
    marked.setDualIso( 1 );
    marked.setDualIsoForced( DISO_VALID );
    now = marked;
    now.setDualIsoAutoCorrected( 1 );
    now.setDualIsoPattern( 2 );
    now.setDualIsoEvCorrection( -600 );
    now.setDualIsoBlackDelta( 3 );
    ASSERT_TRUE( fits( unasked, marked, now ) );
}

/* On purpose: the receipt changed from "not asked" while the job ran, but to the very settings that the job found itself. The picture
 * stays; without that, opening a clip soon after an import would drop a correct one. */
TEST(DualIsoPixelDecision, AThumbnailStaysWhenTheOpenedClipGaveTheSameAnswer)
{
    struct Row { const char *letters; int check; int mode; };
    for( const Row &row : { Row{ "yyyyy", dualisopixels::Found, 1 }, Row{ "nnnnn", dualisopixels::Decided, 0 } } )
    {
        // the job's check and the editor's check, each on its own copy of the unasked receipt
        ReceiptSettings started;
        ReceiptSettings made = started;
        ReceiptSettings now = started;
        for( ReceiptSettings *receipt : { &made, &now } )
        {
            FakeClip clip;
            clip.letters = row.letters;
            FakeVideo video( 5 );
            resolve( receipt, video, clip );
        }
        ASSERT_EQ( 0, started.dualIsoPixelCheck() );
        ASSERT_EQ( row.check, now.dualIsoPixelCheck() );
        ASSERT_EQ( row.mode, now.dualIso() );
        ASSERT_TRUE( dualisopixels::thumbnailStillFits( started, made, now, true ) );
        // Showing a frame marks the receipt and writes nothing else into it on a found clip, so the picture still stays. A pattern in it is
        // the user's choice.
        for( int pattern = 0; row.mode == 1 && pattern <= 5; ++pattern )
        {
            ReceiptSettings shown = now;
            shown.setDualIsoAutoCorrected( 1 );
            shown.setDualIsoPattern( pattern );
            ASSERT_EQ( pattern == 0, dualisopixels::thumbnailStillFits( started, made, shown, true ) );
        }
        // one click on the other mode, and it is another picture
        now.setDualIso( 1 - row.mode );
        ASSERT_FALSE( dualisopixels::thumbnailStillFits( started, made, now, true ) );
    }
}

/* The Dual ISO box of any clip, pasted onto a found one, which is then opened again: what counts is the state after the sanitizer. With a
 * pasted DISO_VALID the sanitizer took mode and validity away, and On merged nothing afterwards. Only a found clip holds a picked pattern:
 * in the box of any other clip a pattern of 1 to 4 can be the one of a frame of that clip. */
TEST(DualIsoPixelDecision, AFindSurvivesThePasteOfAnyDualIsoBox)
{
    for( const int source : { dualisopixels::NotAsked, dualisopixels::Decided, dualisopixels::Found } )
        for( const int forced : { DISO_INVALID, DISO_FORCED, DISO_VALID } )
            for( int mode = 0; mode <= 2; ++mode )
                for( int pattern = 0; pattern <= 5; ++pattern )
                {
                    ReceiptSettings target;
                    target.setDualIsoPixelCheck( dualisopixels::Found );
                    target.setDualIsoForced( forced );
                    target.setDualIso( mode );
                    target.setDualIsoAutoCorrected( 1 );
                    target.setDualIsoPattern( pattern );
                    target.setDualIsoEvCorrection( -600 );
                    target.setDualIsoBlackDelta( 3 );
                    dualisopixels::keepFindAfterPaste( &target, source );
                    FakeVideo video( 5 );
                    receiptSanitizeClipLocalDualIsoState( &target, &video.video );
                    ASSERT_EQ( DISO_FORCED, target.dualIsoForced() );
                    ASSERT_EQ( mode, target.dualIso() );
                    ASSERT_EQ( dualisopixels::Found, target.dualIsoPixelCheck() );
                    // the calibration of a clip with other validity says nothing about this one
                    const bool own = forced == DISO_FORCED;
                    const bool picked = pattern == 5 || ( own && source == dualisopixels::Found );
                    ASSERT_EQ( own ? 1 : 0, target.dualIsoAutoCorrected() );
                    ASSERT_EQ( picked ? pattern : 0, target.dualIsoPattern() );
                    ASSERT_EQ( own ? -600 : 1, target.dualIsoEvCorrection() );
                    ASSERT_EQ( own ? 3 : -1, target.dualIsoBlackDelta() );
                }
    // a clip that was not found is left alone
    ReceiptSettings ordinary;
    ordinary.setDualIsoPixelCheck( dualisopixels::Decided );
    ordinary.setDualIsoForced( DISO_VALID );
    ordinary.setDualIsoPattern( 3 );
    dualisopixels::keepFindAfterPaste( &ordinary, dualisopixels::Decided );
    ASSERT_EQ( DISO_VALID, ordinary.dualIsoForced() );
    ASSERT_EQ( 3, ordinary.dualIsoPattern() );
    dualisopixels::keepFindAfterPaste( nullptr, dualisopixels::Found );
}

/* No frame writes a pattern into the receipt of a found clip, so every pattern there is the user's. On a Force On clip that a merged frame
 * made "auto corrected" only "Auto Detect Every Frame" is surely one. A clip with a Dual ISO header (DISO_VALID) opens as on master. */
TEST(DualIsoPixelDecision, OnlyAPatternThatTheUserPickedIsTakenFromAReceipt)
{
    for( int check = 0; check <= 2; ++check )
        for( const int forced : { DISO_INVALID, DISO_FORCED, DISO_VALID } )
            for( const int corrected : { 0, 1 } )
                for( int pattern = -1; pattern <= 6; ++pattern )
                {
                    const bool held = check == dualisopixels::Found && forced == DISO_FORCED;
                    const bool kept = check == dualisopixels::Found || ( forced == DISO_FORCED && corrected == 1 );
                    const int want = held && pattern >= 1 && pattern <= 5 ? pattern : kept && pattern == 5 ? 5 : 0;
                    ASSERT_EQ( want, dualisopixels::savedPatternToStartWith( check, forced, corrected, pattern ) );
                }
}

namespace
{

ReceiptSettings forcedReceipt( int check, int corrected, int ev, int black, int pattern )
{
    ReceiptSettings r;
    r.setDualIsoPixelCheck( check );
    r.setDualIsoForced( DISO_FORCED );
    r.setDualIso( DISO_20BIT );
    r.setDualIsoAutoCorrected( corrected );
    r.setDualIsoEvCorrection( ev );
    r.setDualIsoBlackDelta( black );
    r.setDualIsoPattern( pattern );
    return r;
}

std::array<int, 3> matchIn( ReceiptSettings &r ) { return { r.dualIsoEvCorrection(), r.dualIsoBlackDelta(), r.dualIsoPattern() }; }

/* The editor, as far as the match of a forced clip goes: the controls, the decoder and the receipt, moved as MainWindow does it in
 * setSliders, drawFrameReady, setReceipt and the handlers. The GUI rows below read that the calls stand there. */
struct Editor
{
    ReceiptSettings receipt;
    int evSlider = 0;
    int blackSlider = 0;
    int patternBox = 0;
    double ev = 1.0;
    int black = -1;
    int pattern = 0;       // 0: found for every frame
    bool pending = false;

    explicit Editor( int check ) : receipt( forcedReceipt( check, 0, 1, -1, 0 ) ) { open(); }
    void open()
    {
        const dualisopixels::ForcedMatch match = dualisopixels::forcedMatchOf( receipt );
        evSlider = receipt.dualIsoAutoCorrected() ? std::min( 0, receipt.dualIsoEvCorrection() ) : 0;
        blackSlider = receipt.dualIsoAutoCorrected() ? std::max( 0, receipt.dualIsoBlackDelta() ) : 0;
        patternBox = receipt.dualIsoAutoCorrected() ? receipt.dualIsoPattern() : 0;
        ev = 1.0;
        black = -1;
        pattern = dualisopixels::savedPatternToStartWith( receipt.dualIsoPixelCheck(), receipt.dualIsoForced(), receipt.dualIsoAutoCorrected(),
                                                          receipt.dualIsoPattern() );
        if( pattern != 0 ) patternBox = pattern;
        pending = false;
        if( !dualisopixels::holdsOwnMatch( receipt ) ) return;
        receipt.setDualIsoEvCorrection( match.evSlider );
        receipt.setDualIsoBlackDelta( match.blackDelta );
        ev = match.ev();
        black = match.blackDelta;
        if( match.evSlider != 1 ) evSlider = match.evSlider;
        if( match.blackDelta != -1 ) blackSlider = match.blackDelta;
    }
    /* A frame whose own match is `matchedEv`, `matchedBlack` and row pattern `rows`. */
    void frame( double matchedEv, int matchedBlack, int rows )
    {
        if( ev == 1.0 ) ev = matchedEv;
        if( black == -1 ) black = matchedBlack;
        receipt.setDualIsoAutoCorrected( 1 );
        evSlider = static_cast<int>( ev * 200 - 0.5 );
        blackSlider = black;
        if( pattern != 0 ) return;   // a picked pattern is used as it is, and stays on the control
        patternBox = rows;
        if( !dualisopixels::holdsOwnMatch( receipt ) ) receipt.setDualIsoPattern( rows );
    }
    void save()
    {
        ReceiptSettings before = receipt;
        receipt.setDualIsoPattern( patternBox );
        receipt.setDualIsoEvCorrection( evSlider );
        receipt.setDualIsoBlackDelta( blackSlider );
        dualisopixels::keepHeldMatch( &receipt, before );
    }
    /* value 1 (EV) and -1 (black delta) are the double clicks. While the renderer is busy the decoder is not touched. */
    void edit( dualisopixels::MatchEdit what, int value, bool busy = false )
    {
        using dualisopixels::MatchEdit;
        const auto shown = pending ? dualisopixels::forcedMatchOf( receipt ) : dualisopixels::matchOfDecoder( ev, black );
        const bool held = dualisopixels::holdMatchEdit( &receipt, what, value, shown );
        pending = pending || held;
        if( what == MatchEdit::Ev && value != 1 ) evSlider = value;
        if( what == MatchEdit::BlackDelta && value != -1 ) blackSlider = value;
        if( what == MatchEdit::Pattern ) patternBox = value;
        if( busy ) return;
        const bool again = what == MatchEdit::Pattern || what == MatchEdit::MatchAgain;
        if( what == MatchEdit::Pattern ) pattern = value;
        if( again || what == MatchEdit::Ev ) ev = again || value == 1 ? 1.0 : value / 200.0;
        if( again || what == MatchEdit::BlackDelta ) black = again ? -1 : value;
        idle();
    }
    void idle()
    {
        if( !pending ) return;
        pending = false;
        pattern = dualisopixels::forcedMatchOf( receipt ).pattern;   // the pending edit of the control comes first
        ev = dualisopixels::forcedMatchOf( receipt ).ev();
        black = dualisopixels::forcedMatchOf( receipt ).blackDelta;
    }
};

/* The record of a merged clip with the default reconstruction. */
std::string mergedRecord( int mode, int ev, int black, int pattern, bool perFrame, const std::string &levels )
{
    return batch_resume::recordOfMergedClip( levels, mode, ev, black, pattern, perFrame, 0, 0, 1, 0 );
}

}

/* Every pair of receipts of one forced clip, for two attempts of a CDNG export.The frames of the first one are continued exactly when both
 * receipts give the same match; which one that is, is written out here. A pipeline row holds the same function against the decoder. */
TEST(DualIsoPixelDecision, AResumeContinuesExactlyTheFramesOfTheSameMatch)
{
    const std::string levels = batch_resume::rawLevelsRecord( 2048, 15000, 0, true, 1, 0, std::string(), false );
    struct Attempt { std::string record; std::array<int, 3> match; };
    std::vector<Attempt> attempts;
    for( const int check : { dualisopixels::Decided, dualisopixels::Found } )
        for( const int corrected : { 0, 1 } )
            for( const int ev : { -1201, -1200, -400, -100, -99, 0, 1 } )
                for( const int black : { -2, -1, 0, 64, 100, 101 } )
                    for( const int pattern : { 0, 1, 5 } )
                    {
                        ReceiptSettings r = forcedReceipt( check, corrected, ev, black, pattern );
                        // what no merge can use counts only in an "auto corrected" receipt; the rest is automatic
                        const bool usable = ev != -1201 && ev != -99 && ev != 0 && black != -2 && black != 101;
                        const bool found = check == dualisopixels::Found;
                        const int rows = found || corrected ? pattern : 0;
                        const std::array<int, 3> want = { usable || corrected ? ev : 1, usable || corrected ? black : -1, rows };
                        const dualisopixels::ForcedMatch got = dualisopixels::forcedMatchOf( r );
                        const bool equal = want == std::array<int, 3>{ got.evSlider, got.blackDelta, got.pattern };
                        if( !equal )
                            std::printf( "    check %d corrected %d EV %d black %d pattern %d: match %d/%d/%d\n", check, corrected, ev, black,
                                         pattern, got.evSlider, got.blackDelta, got.pattern );
                        ASSERT_TRUE( equal );
                        attempts.push_back(
                            { mergedRecord( DISO_20BIT, got.evSlider, got.blackDelta, got.pattern, true, levels ), want } );
                    }
    ASSERT_EQ( 504, static_cast<int>( attempts.size() ) );
    int wrong = 0;
    int continued = 0;
    for( const Attempt &before : attempts )
        for( const Attempt &now : attempts )
        {
            const bool same = before.match == now.match;
            wrong += batch_resume::resumeCutInForLevels( 3, 1, before.record, now.record ) != ( same ? 3u : 1u );
            continued += same;
        }
    std::printf( "    %d of %d pairs are continued, %d wrong\n", continued, 504 * 504, wrong );
    ASSERT_EQ( 0, wrong );
    // an earlier build wrote no match, so its frames are written again, once
    for( const Attempt &now : attempts ) ASSERT_EQ( 1u, batch_resume::resumeCutInForLevels( 3, 1, levels, now.record ) );
    // nothing changes for a clip that is not forced
    ASSERT_EQ( levels, mergedRecord( DISO_OFF, -400, 7, 3, true, levels ) );
    ASSERT_EQ( levels, mergedRecord( DISO_OFF, -400, 7, 0, false, levels ) );
    // MLVAPP_DISO_PER_FRAME_PHASE=0 keeps the pattern of the first frame. Only an automatic pattern depends on it.
    for( int pattern = 0; pattern <= 5; ++pattern )
    {
        const std::string perFrame = mergedRecord( DISO_20BIT, -400, 0, pattern, true, levels );
        const std::string held = mergedRecord( DISO_20BIT, -400, 0, pattern, false, levels );
        ASSERT_EQ( pattern == 0 ? 1u : 3u, batch_resume::resumeCutInForLevels( 3, 1, held, perFrame ) );
        ASSERT_EQ( pattern == 0 ? 1u : 3u, batch_resume::resumeCutInForLevels( 3, 1, perFrame, held ) );
        ASSERT_EQ( 3u, batch_resume::resumeCutInForLevels( 3, 1, held, held ) );
    }

    // On and Preview both merge with the pattern of the receipt. The switch is read as in dualiso.c. The rows BatchRunnerCli.DisoMatch* run the
    // exports.
    const QString batch = repoText( "src/batch/BatchRunner.cpp" ).simplified();
    const qsizetype added = batch.indexOf( QStringLiteral(
        "const dualisopixels::ForcedMatch forcedMatch = dualisopixels::forcedMatchOf( *receipt ); "
        "const bool forcedClipIsMerged = receipt->dualIsoForced() == DISO_FORCED "
        "&& !CdngSequenceExport::writesRecordedFrames( cdngCodecProfile, isMcrawLoaded( mlvObject ) ) "
        "&& CdngSequenceExport::writesWithRawFixes( receipt->rawFixesEnabled(), lookAssistApplied ); "
        "levelsRecord = batch_resume::recordOfMergedClip( levelsRecord, forcedClipIsMerged ? llrpGetDualIsoMode( mlvObject ) : DISO_OFF, "
        "forcedMatch.evSlider, forcedMatch.blackDelta, forcedMatch.pattern, "
        "!qgetenv( \"MLVAPP_DISO_PER_FRAME_PHASE\" ).startsWith( '0' ), // as dualiso_phase_verify_enabled() reads it "
        "llrpGetDualIsoInterpolationMethod( mlvObject ), llrpGetDualIsoAliasMapMode( mlvObject ), "
        "llrpGetDualIsoFullResBlendingMode( mlvObject ), "
        "qEnvironmentVariableIsSet( \"MLVAPP_EXPORT_BAKE_CHROMA_SMOOTH\" ) ? llrpGetChromaSmoothMode( mlvObject ) : 0 ); // as the writer "
        "std::string priorRecord;" ) );
    // the last word of the record: nothing is added to it after the match
    ASSERT_TRUE( added >= 0 && added > batch.indexOf( QStringLiteral( "levelsRecord += \" dyn=\"" ) ) );
    ASSERT_TRUE( repoText( "src/mlv/llrawproc/dualiso.c" ).simplified().contains( QStringLiteral(
        "getenv(\"MLVAPP_DISO_PER_FRAME_PHASE\"); g_dualiso_phase_verify_enabled_cache = (v && v[0] == '0') ? 0 : 1;" ) ) );
}

// The record names what the merge of each mode uses, and nothing else. Preview uses the row pattern alone (diso_get_preview): 1 to 4 as it is,
// anything else is found in the first frame and then kept, whatever the diagnostic switch says.
TEST(DualIsoPixelDecision, TheRecordNamesOnlyWhatTheMergeOfItsModeUses)
{
    int wrong = 0;
    for( const int ev : { -600, -400, 0, 1 } )
        for( const int black : { -1, 0, 7 } )
            for( const int reconstruction : { 0, 1, 2, 3, 4, 5, 6, 7 } )
                for( const bool perFrame : { true, false } )
                    for( int pattern = -4; pattern <= 6; ++pattern )
                    {
                        const auto record = [&]( int mode )
                            { return batch_resume::recordOfMergedClip( "x", mode, ev, black, pattern, perFrame, reconstruction & 1,
                                                                       reconstruction & 2, reconstruction & 4, reconstruction & 3 ); };
                        const std::string preview = pattern == 1 ? "merged x match=preview/1 end" : pattern == 2 ? "merged x match=preview/2 end"
                            : pattern == 3 ? "merged x match=preview/3 end" : pattern == 4 ? "merged x match=preview/4 end"
                                                                                           : "merged x match=preview/0 end";
                        wrong += record( DISO_FAST ) != preview;
                        // Off, and a mode that the decoder does not know: nothing is merged
                        wrong += record( DISO_OFF ) != "x" || record( 3 ) != "x" || record( -1 ) != "x";
                    }
    ASSERT_EQ( 0, wrong );
    // On keeps its full text
    const auto on = []( int ev, int black, int pattern, bool perFrame, int interpolation, int aliasMap, int fullRes, int chroma )
        { return batch_resume::recordOfMergedClip( "x", DISO_20BIT, ev, black, pattern, perFrame, interpolation, aliasMap, fullRes, chroma ); };
    ASSERT_EQ( std::string( "merged x match=-400/0/2 interpolation=0 aliasmap=0 fullres=1 chroma=0 end" ), on( -400, 0, 2, true, 0, 0, 1, 0 ) );
    ASSERT_EQ( std::string( "merged x match=-400/0/2 interpolation=0 aliasmap=0 fullres=1 chroma=3 end" ), on( -400, 0, 2, false, 0, 0, 1, 3 ) );
    ASSERT_EQ( std::string( "merged x match=-600/7/2 interpolation=1 aliasmap=0 fullres=1 chroma=0 end" ), on( -600, 7, 2, true, 1, 0, 1, 0 ) );
    ASSERT_EQ( std::string( "merged x match=1/-1/0/each interpolation=0 aliasmap=1 fullres=1 chroma=1 end" ), on( 1, -1, 0, true, 0, 1, 1, 1 ) );
    ASSERT_EQ( std::string( "merged x match=1/-1/0/held interpolation=0 aliasmap=0 fullres=0 chroma=0 end" ), on( 1, -1, 0, false, 0, 0, 0, 0 ) );
    // as the decoder reads them: the alias map and the blending are on with any value but 0, and no smoothing has a number outside 1 to 3
    ASSERT_EQ( on( 1, -1, 0, true, 0, 1, 1, 0 ), on( 1, -1, 0, true, 0, 2, -1, 4 ) );
    ASSERT_EQ( on( 1, -1, 0, true, 0, 1, 1, 0 ), on( 1, -1, 0, true, 0, 1, 1, -1 ) );
    // the decoder: Preview gets the pattern and no other value of the match, and reads no switch. On gets the four settings of the reconstruction.
    const QString decoder = repoText( "src/mlv/llrawproc/llrawproc.c" ).simplified();
    ASSERT_TRUE( decoder.contains( QStringLiteral(
        "diso_get_preview(raw_image_buff, raw_info.width, raw_info.height, raw_info.black_level, raw_info.white_level, "
        "&worker->diso_pattern, 0, &worker->diso_preview_scratch);" ) ) );
    ASSERT_TRUE( decoder.contains( QStringLiteral(
        "diso_get_full20bit(raw_info, raw_image_buff, dark_frame_mode, diso1, diso2, &worker->diso_pattern, auto_correction_ptr, "
        "ev_correction_ptr, black_delta_ptr, diso_averaging, diso_alias_map, diso_frblending, chroma_smooth_mode," ) ) );
    ASSERT_TRUE( repoText( "src/batch/CdngSequenceExport.cpp" ).simplified().contains( QStringLiteral(
        "if( !qEnvironmentVariableIsSet( \"MLVAPP_EXPORT_BAKE_CHROMA_SMOOTH\" ) ) { llrpSetChromaSmoothMode( mlvObject, 0 ); }" ) ) );
    // the writer and the check of a written DNG ask the same function as the record
    ASSERT_TRUE( repoText( "src/batch/CdngSequenceExport.cpp" ).simplified().contains( QStringLiteral(
        "if( writesWithRawFixes( rawFixEnabled, applyLookAssistDngDefaults ) ) { mlvObject->llrawproc->fix_raw = 1; }" ) ) );
    ASSERT_TRUE( repoText( "src/batch/BatchRunner.cpp" ).simplified().contains( QStringLiteral(
        "if( CdngSequenceExport::writesWithRawFixes( rawFixesEnabled, lookAssistApplied ) ) mlvObject->llrawproc->fix_raw = 1;" ) ) );
}

/* r21: a record that lost its end, cut at every byte and held against the record of every setting: the same and other merges, and clips that are
 * not merged. Until r20 the record of a held pattern, cut before "/held", was the record of a pattern found in each frame. */
TEST(DualIsoPixelDecision, ARecordThatWasCutShortIsNoRecord)
{
    std::set<std::string> whole;
    std::vector<std::string> merged;
    for( const int mode : { DISO_OFF, DISO_20BIT, DISO_FAST } )
        for( const std::string tail : { "", " laGrade=10,1.5,1,2.25", " laGrade=100,1.5,1,2.25", " laGrade=100,1.5,1,2.25 dyn=0123456789abcdef" } )
        {
            const std::string levels = batch_resume::rawLevelsRecord( 2048, 15000, 2, true, mode, 0, std::string(), !tail.empty() ) + tail;
            whole.insert( levels );   // a clip that is not merged, for example a forced one that is set back to its header
            if( mode == DISO_OFF ) continue;
            for( const int ev : { -400, -40, 1 } )
                for( const int black : { -1, 1, 10 } )
                    for( int pattern = 0; pattern <= 5; ++pattern )
                        for( const bool perFrame : { true, false } )
                            for( int reconstruction = 0; reconstruction < 16; ++reconstruction )
                            {
                                merged.push_back( batch_resume::recordOfMergedClip( levels, mode, ev, black, pattern, perFrame, reconstruction & 1,
                                                                                    reconstruction & 2, reconstruction & 4, reconstruction & 8 ? 1 : 0 ) );
                                whole.insert( merged.back() );
                            }
        }
    // On: 3 EV x 3 black x (2 automatic + 5 picked patterns) x 16; Preview: patterns 0 to 4; 4 tails each; and 12 records without a merge
    ASSERT_EQ( 4 * ( 3 * 3 * 7 * 16 + 5 ) + 12, static_cast<int>( whole.size() ) );
    int cuts = 0;
    int accepted = 0;
    for( const std::string &record : std::set<std::string>( merged.begin(), merged.end() ) )
    {
        ASSERT_EQ( 3u, batch_resume::resumeCutInForLevels( 3, 1, record, record ) );
        for( size_t length = 0; length < record.size(); ++length )
        {
            // as the runner reads the file: without white space at its ends
            const std::string cut = QByteArray::fromStdString( record.substr( 0, length ) ).trimmed().toStdString();
            const auto same = whole.find( cut );
            ++cuts;
            if( same == whole.end() ) continue;
            accepted += batch_resume::resumeCutInForLevels( 3, 1, cut, *same ) != 1u;
            if( accepted == 1 ) std::printf( "    '%s' is taken for '%s'\n", cut.c_str(), same->c_str() );
        }
    }
    std::printf( "    %d cuts of %d records, %d accepted\n", cuts, 4 * ( 3 * 3 * 7 * 16 + 5 ), accepted );
    ASSERT_TRUE( cuts > 200000 );
    ASSERT_EQ( 0, accepted );
}

/* r23: the decision whether a resume leaves finished frames as they are, for every combination of its four inputs, and the one place that asks it.
 * The rows BatchRunnerCli.DisoMatch* run the exports, and a row of DualIsoPixelCheckPipeline holds the decision against the pixels. */
TEST(DualIsoPixelDecision, AResumeCreditsNoFrameOfAClipThatThisExportFoundWithAnAutomaticPattern)
{
    using batch_resume::FinishedFrames;
    struct Row { const char *name; bool found; bool merged; bool automatic; FinishedFrames want; };
    for( const Row &row : {
             Row{ "found by this export, automatic pattern", true, true, true, FinishedFrames::RowPhaseUnknown },
             Row{ "found by this export, picked pattern or Auto Detect Every Frame", true, true, false, FinishedFrames::Continue },
             Row{ "found by this export, the recorded frames are copied", true, false, true, FinishedFrames::Continue },
             Row{ "found by this export, copied, picked pattern", true, false, false, FinishedFrames::Continue },
             Row{ "held by the receipt, automatic pattern", false, true, true, FinishedFrames::Continue },
             Row{ "held by the receipt, picked pattern or Auto Detect Every Frame", false, true, false, FinishedFrames::Continue },
             Row{ "Off, or a clip without Dual ISO", false, false, true, FinishedFrames::Continue },
             Row{ "Off, picked pattern", false, false, false, FinishedFrames::Continue } } )
    {
        const bool right = batch_resume::finishedFrames( row.found, row.merged, row.automatic, true ) == row.want;
        if( !right ) std::printf( "    wrong: %s\n", row.name );
        ASSERT_TRUE( right );
        // another record, or none: no credit, whatever the clip is
        ASSERT_TRUE( batch_resume::finishedFrames( row.found, row.merged, row.automatic, false ) == FinishedFrames::OtherRecord );
    }

    // The export asks this function once, before the first credit, with these inputs. Each later place asks only whether the record still counts.
    const QString batch = repoText( "src/batch/BatchRunner.cpp" ).simplified();
    const auto at = [&batch]( const char *text ) { return batch.indexOf( QString::fromLatin1( text ) ); };
    const qsizetype before = at( "const int pixelCheckOfTheReceipt = receipt->dualIsoPixelCheck(); "
                                 "ReceiptApplier::applyToMlv( receipt, mlvObject, processingObject, &rawLevelsPolicy );" );
    const qsizetype found = at( "const bool foundByThisExport = pixelCheckOfTheReceipt != dualisopixels::Found "
                                "&& receipt->dualIsoPixelCheck() == dualisopixels::Found;" );
    const qsizetype asked = at( "const batch_resume::FinishedFrames finished = batch_resume::finishedFrames( foundByThisExport, forcedClipIsMerged, "
                                "forcedMatch.pattern == 0, !priorRecord.empty() && priorRecord == levelsRecord );" );
    const qsizetype used = at( "finishedFramesWrittenAgain = finished == batch_resume::FinishedFrames::RowPhaseUnknown && ( resumeAllPresent || "
                               "effectiveCutIn > cutIn ); if( finished == batch_resume::FinishedFrames::Continue && ( resumeAllPresent || "
                               "effectiveCutIn > cutIn ) )" );
    const qsizetype complete = at( "if( resumeAllPresent ) { if( !finishedFramesWrittenAgain && !priorRecord.empty() && "
                                   "priorRecord == levelsRecord ) {" );
    const qsizetype cutIn = at( "creditedCutIn = finishedFramesWrittenAgain ? cutIn : "
                                "batch_resume::resumeCutInForLevels( effectiveCutIn, cutIn, priorRecord, levelsRecord );" );
    const qsizetype current = at( "levelsRecordCurrent = !priorRecord.empty() && priorRecord == levelsRecord;" );
    // The sound of a clip whose finished frames are written again stays. No tracked clip has sound, so this is all that shows it.
    const qsizetype sound = at( "batch_resume::writesAudio( effectiveCutIn == cutIn, finishedFramesWrittenAgain )," );
    ASSERT_TRUE( before >= 0 && before < found && found < asked && asked < used && used < complete && complete < cutIn && cutIn < current
                 && current < sound );
    ASSERT_TRUE( batch_resume::writesAudio( true, false ) );
    ASSERT_FALSE( batch_resume::writesAudio( true, true ) );
    ASSERT_FALSE( batch_resume::writesAudio( false, false ) );
    ASSERT_FALSE( batch_resume::writesAudio( false, true ) );
    ASSERT_EQ( 1, static_cast<int>( batch.count( QStringLiteral( "finishedFrames(" ) ) ) );
    ASSERT_EQ( 2, static_cast<int>( batch.count( QStringLiteral( "foundByThisExport" ) ) ) );
    ASSERT_EQ( 3, static_cast<int>( batch.count( QStringLiteral( "priorRecord == levelsRecord" ) ) ) );
}

/* A found clip, saved at every moment. What its receipt holds is what the user chose, and automatic otherwise. */
TEST(DualIsoPixelDecision, AFoundClipIsSavedWithTheChoiceOfTheUserOnly)
{
    using dualisopixels::MatchEdit;
    using Match = std::array<int, 3>;   // EV, black delta, pattern
    const Match automatic = { 1, -1, 0 };
    const auto saved = []( Editor e ) { e.save(); return matchIn( e.receipt ); };
    const Editor opened( dualisopixels::Found );
    ASSERT_TRUE( saved( opened ) == automatic );
    // open, frame, save: the match of that frame is not a choice. Opened and saved again, with and without a frame.
    Editor e = opened;
    for( int round = 0; round < 3; ++round )
    {
        e.frame( -2.0, 7, 3 );
        ASSERT_EQ( -400, e.evSlider );
        ASSERT_TRUE( saved( e ) == automatic );
        e.save();
        e.open();
        ASSERT_TRUE( e.ev == 1.0 && e.black == -1 );
        ASSERT_TRUE( saved( e ) == automatic );
    }
    // A black delta before any frame: the EV stays automatic. After a frame the decoder keeps the EV of that frame, and so does the receipt.
    for( const int chosen : { 0, 5, 100 } )
        for( const bool afterAFrame : { false, true } )
        {
            e = opened;
            if( afterAFrame ) e.frame( -2.0, 7, 3 );
            e.edit( MatchEdit::BlackDelta, chosen );
            const Match want = { afterAFrame ? -400 : 1, chosen, 0 };
            ASSERT_TRUE( saved( e ) == want );
            e.frame( -2.0, 7, 3 );
            e.save();
            ASSERT_TRUE( matchIn( e.receipt ) == want );
            e.open();
            ASSERT_EQ( chosen, e.black );
            ASSERT_EQ( chosen, e.blackSlider );
            ASSERT_TRUE( saved( e ) == want );
            e.frame( -3.0, 9, 1 );
            ASSERT_TRUE( saved( e ) == want );
            // the double click takes the choice back
            e.edit( MatchEdit::BlackDelta, -1 );
            ASSERT_TRUE( saved( e )[1] == -1 );   // not ASSERT_EQ: it would keep a reference into a temporary
        }
    // the same for the EV; 0 is a choice too, although nothing merges with it
    for( const int chosen : { -1200, -300, -99, 0 } )
    {
        e = opened;
        e.edit( MatchEdit::Ev, chosen );
        ASSERT_TRUE( saved( e ) == ( Match{ chosen, -1, 0 } ) );
        e.save();
        e.open();
        ASSERT_TRUE( e.ev == chosen / 200.0 && e.evSlider == chosen );
        ASSERT_TRUE( saved( e ) == ( Match{ chosen, -1, 0 } ) );
    }
    e.frame( -2.0, 7, 3 );
    e.edit( MatchEdit::Ev, 1 );
    ASSERT_TRUE( saved( e ) == ( Match{ 1, 7, 0 } ) );
    // another pattern, and the match buttons, start the match again; a frame does not take the pattern away
    e.edit( MatchEdit::Pattern, 5 );
    ASSERT_TRUE( saved( e ) == ( Match{ 1, -1, 5 } ) );
    e.edit( MatchEdit::Ev, -300 );
    e.patternBox = 2;   // Preview shows the pattern of its frame
    ASSERT_TRUE( saved( e ) == ( Match{ -300, -1, 5 } ) );
    e.edit( MatchEdit::MatchAgain, 0 );
    ASSERT_TRUE( saved( e ) == ( Match{ 1, -1, 5 } ) );
    // A picked pattern is held like the other two, also over frames of another pattern, and the clip opens and exports with it. Automatic
    // takes it back.
    for( int picked = 1; picked <= 5; ++picked )
        for( const bool busy : { false, true } )
        {
            e = opened;
            e.frame( -2.0, 7, 3 );
            e.edit( MatchEdit::Pattern, picked, busy );
            ASSERT_TRUE( saved( e ) == ( Match{ 1, -1, picked } ) );
            e.idle();
            ASSERT_TRUE( e.pattern == picked && e.ev == 1.0 && e.black == -1 );
            for( int round = 0; round < 2; ++round )
            {
                e.frame( -2.0, 7, 3 );
                ASSERT_EQ( picked, e.patternBox );
                e.save();
                ASSERT_TRUE( matchIn( e.receipt ) == ( Match{ 1, -1, picked } ) );
                ASSERT_EQ( picked, dualisopixels::forcedMatchOf( e.receipt ).pattern );
                e.open();
                ASSERT_TRUE( e.pattern == picked && e.patternBox == picked );
            }
            e.edit( MatchEdit::Pattern, 0 );
            e.frame( -2.0, 7, 3 );
            ASSERT_TRUE( saved( e ) == automatic );
        }
    // Two edits while the renderer is busy: both are held, and the decoder gets both when it is idle.
    e = opened;
    e.edit( MatchEdit::Ev, -300, true );
    e.edit( MatchEdit::BlackDelta, 20, true );
    ASSERT_TRUE( e.ev == 1.0 && e.black == -1 );
    ASSERT_TRUE( saved( e ) == ( Match{ -300, 20, 0 } ) );
    e.idle();
    ASSERT_TRUE( e.ev == -1.5 && e.black == 20 );
    // a receipt that holds what the controls leave behind, 0 and 0, gives the same match before and after its first frame
    e = opened;
    e.receipt = forcedReceipt( dualisopixels::Found, 0, 0, 0, 0 );
    e.open();
    e.frame( -2.0, 7, 3 );
    ASSERT_TRUE( saved( e ) == automatic );
    // every position of the slider comes back from the decoder as itself, and 1 is automatic
    for( int position = -1200; position <= 0; ++position )
        ASSERT_EQ( position, dualisopixels::matchOfDecoder( position / 200.0, 7 ).evSlider );
    ASSERT_TRUE( dualisopixels::matchOfDecoder( 1.0, -1 ) == dualisopixels::ForcedMatch() );
}

/* The user's own Force On keeps what master saves: the controls as they are, and the pattern of the frame. */
TEST(DualIsoPixelDecision, AForceOnClipIsSavedAsOnMaster)
{
    using dualisopixels::MatchEdit;
    for( const int check : { dualisopixels::NotAsked, dualisopixels::Decided } )
    {
        Editor e( check );
        e.receipt.setDualIsoAutoCorrected( 1 );
        e.save();
        ASSERT_TRUE( matchIn( e.receipt ) == ( std::array<int, 3>{ 0, 0, 0 } ) );
        // open, frame, save
        e = Editor( check );
        e.frame( -2.0, 7, 3 );
        e.save();
        ASSERT_TRUE( matchIn( e.receipt ) == ( std::array<int, 3>{ -400, 7, 3 } ) );
        ASSERT_EQ( 1, e.receipt.dualIsoAutoCorrected() );
        // an edit reaches the receipt when the controls are saved, not before
        const std::array<int, 3> before = matchIn( e.receipt );
        e.edit( MatchEdit::BlackDelta, 0 );
        ASSERT_TRUE( matchIn( e.receipt ) == before );
        e.save();
        ASSERT_TRUE( matchIn( e.receipt ) == ( std::array<int, 3>{ -400, 0, 3 } ) );
    }
    // A clip with a Dual ISO header is no found one, whatever its receipt says.
    ReceiptSettings marked = forcedReceipt( dualisopixels::Found, 1, -400, 7, 3 );
    marked.setDualIsoForced( DISO_VALID );
    ASSERT_FALSE( dualisopixels::holdsOwnMatch( marked ) );
    ASSERT_FALSE( dualisopixels::holdMatchEdit( &marked, MatchEdit::Ev, -300, dualisopixels::ForcedMatch() ) );
    ASSERT_FALSE( dualisopixels::holdMatchEdit( nullptr, MatchEdit::Ev, -300, dualisopixels::ForcedMatch() ) );
    dualisopixels::keepHeldMatch( nullptr, marked );
}

/* The adversary's clip: 320 x 104, frame 0 flat and lit in the rows 20 to 51, the other four frames Dual ISO. Row 20 is border, so frame 0
 * says nothing and the clip is found. With the border's tiles counted frame 0 said NO and ended the check. */
TEST(DualIsoPixelDecision, ABorderRowDoesNotEndTheCheck)
{
    int reads = 0;
    const rawlevels::FrameReader reader = [&reads]( uint32_t f, uint16_t *buf )
    {
        ++reads;
        const std::vector<uint16_t> px = frame( 320, 104, f == 0 ? Level( []( int, int y ) { return y >= 20 && y < 52 ? 900.0 : 0.0; } )
                                                                 : rows( { 1600, 1600, 400, 400 } ) );
        std::copy( px.begin(), px.end(), buf );
        return true;
    };
    rawlevels::Input in;
    in.headerBlack = kBlack;
    in.headerWhite = kWhite;
    in.bpp = 14;
    in.frameCount = 5;
    in.width = 320;
    in.height = 104;
    ASSERT_TRUE( dualisopixels::checkFrames( in, reader, []() { return 0.0; } ).decision == dualisopixels::Decision::Found );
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
    // so does the user's Preview on a clip that was found
    chosen.setDualIsoPixelCheck( 2 );
    dualisopixels::clearForDefaultReceipt( &chosen );
    ASSERT_EQ( 2, chosen.dualIso() );
    ASSERT_EQ( 0, chosen.dualIsoPixelCheck() );
}

TEST(DualIsoPixelDecision, OnOverAFindKeepsTheFind)
{
    // The GUI keeps mode 1 of a forced receipt without a merged frame only for Found. A click on On, or a paste of a found
    // receipt, once made it Decided, and the next open switched Dual ISO off. Off made it Decided until r11: after Off and On batch took
    // the pattern of the shown frame for the user's and merged every frame with it. The mode itself says Off.
    for( int check = 0; check <= 2; ++check ) ASSERT_EQ( check == 2 ? 2 : 1, dualisopixels::checkAfterUserChoice( check ) );
    // Pasted: the target's own find stays, also under an Off from an ordinary clip, which once made it Decided. A pasted find stays one.
    for( int target = 0; target <= 2; ++target )
        for( int source = 0; source <= 2; ++source )
            ASSERT_EQ( target == 2 || source == 2 ? 2 : 1, dualisopixels::checkAfterPaste( target, source ) );

    ReceiptSettings receipt;
    FakeClip clip;
    clip.letters = "yyyyy";
    FakeVideo video( 5 );
    resolve( &receipt, video, clip );
    // copied and pasted: twice through the same rule
    ReceiptSettings pasted;
    pasted.setDualIso( receipt.dualIso() );
    pasted.setDualIsoPixelCheck( dualisopixels::checkAfterUserChoice( receipt.dualIsoPixelCheck() ) );
    pasted.setDualIsoPixelCheck( dualisopixels::checkAfterUserChoice( pasted.dualIsoPixelCheck() ) );
    ASSERT_EQ( 1, pasted.dualIso() );
    ASSERT_EQ( 2, pasted.dualIsoPixelCheck() );
    // Off is the user's: the clip stays off and is not asked again, and the find is still known when it is switched on
    receipt.setDualIso( 0 );
    receipt.setDualIsoPixelCheck( dualisopixels::checkAfterUserChoice( receipt.dualIsoPixelCheck() ) );
    ASSERT_EQ( 2, receipt.dualIsoPixelCheck() );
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

QString repoSource( const QString &path ) { return repoText( path.toLatin1().constData() ); }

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
    // what the levels step says about its reads goes straight into the question
    const qsizetype levels = body.indexOf( QStringLiteral( "const bool sampledFramesRead = resolveRawLevelsForReceipt( receipt, false );" ) );
    const qsizetype pixels = body.indexOf( QStringLiteral( "resolveDualIsoPixelsForReceipt( receipt, sampledFramesRead );" ) );
    const qsizetype forced = body.indexOf( QStringLiteral( "if( receipt->dualIsoForced() == -1 )" ) );
    ASSERT_TRUE( sanitizer >= 0 && sanitizer < levels && levels < pixels && pixels < forced );
    // a found clip in the forced mode keeps mode 1; every other clip without a header starts as off, as before. Batch asks for the forced
    // mode too, so a receipt that says found but not forced is off in both.
    ASSERT_TRUE( body.contains( QStringLiteral(
        "else if( requestedDualIsoMode != 2 && !( requestedDualIsoMode == 1 && receipt->dualIsoForced() == DISO_FORCED "
        "&& receipt->dualIsoPixelCheck() == dualisopixels::Found ) ) { receipt->setDualIso( 0 ); }" ) ) );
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
          "dualisopixels::resolveReceiptDualIso( receipt, mlvObject, *rawLevels, reader );", "if( receipt->dualIsoForced() == -1 )" },
        { "platform/qt/SessionThumbnailLookAssistWorker.h", "static Result runJob(",
          "receiptSanitizeClipLocalDualIsoState(&result.gradedReceipt, mlv);",
          // the icon asks a clip only when the editor does
          "const bool framesRead = rawlevels::resolveReceiptRawLevels(&result.gradedReceipt, mlv, job.rawPolicy).payloadsRead;",
          "dualisopixels::resolveReceiptDualIso(&result.gradedReceipt, mlv, job.rawPolicy, rawlevels::FrameReader(), rawlevels::Clock(), "
          "framesRead);", "ReceiptApplier::applyToMlv(&result.gradedReceipt, mlv," },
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
    const QString body =
        memberBody( mainWindowSource(), "void MainWindow::resolveDualIsoPixelsForReceipt( ReceiptSettings *receipt, bool framesRead )" );
    ASSERT_TRUE( body.contains( QStringLiteral( "return dualisopixels::waitForIdleRenderer( m_pRenderThread, clock, "
                                                "[]() { QThread::msleep( 1 ); } ) && uncached( frame, buf );" ) ) );
    ASSERT_FALSE( body.contains( QStringLiteral( "isIdle()" ) ) );
    // The check gets the same clock, with a first reading of 0, and the policy of the RAW levels step.
    ASSERT_TRUE( body.contains( QStringLiteral( "const rawlevels::Clock clock = [&budget]() -> double "
                                                "{ if( budget.isValid() ) return budget.nsecsElapsed() / 1000000.0; "
                                                "budget.start(); return 0.0; };" ) ) );
    ASSERT_EQ( 1, static_cast<int>( body.count( QStringLiteral( "budget.start();" ) ) ) );
    ASSERT_TRUE( body.contains( QStringLiteral(
        "dualisopixels::resolveReceiptDualIso( receipt, m_pMlvObject, rawLevelsImportPolicy( false ), reader, clock, framesRead ); "
        "if( resolution.asked || resolution.validationOff || resolution.framesNotRead ) logInteractionEvent(" ) ) );
    ASSERT_TRUE( memberBody( mainWindowSource(), "bool MainWindow::resolveRawLevelsForReceipt(" )
                     .endsWith( QStringLiteral( "return resolution.payloadsRead;" ) ) );
}

TEST(DualIsoPixelGuiWiring, ALateThumbnailIsComparedBeforeItIsShown)
{
    const QString source = mainWindowSource();
    const QString body = memberBody( source, "void MainWindow::enqueueSessionThumbnailLookAssist( ClipInformation *clip )" );
    const qsizetype started = body.indexOf( QStringLiteral( "ReceiptSettings started = result.initialReceipt;" ) );
    const qsizetype made = body.indexOf( QStringLiteral( "ReceiptSettings made = result.gradedReceipt;" ) );
    // a click on the clip on screen is in the controls, not yet in its receipt
    const qsizetype live = body.indexOf( QStringLiteral(
        "ReceiptSettings now = *targetReceipt; // The controls of the clip on screen reach its receipt only when it is left or saved, so a "
        "click is looked up there. if( targetRow == SESSION_ACTIVE_CLIP_ROW && receiptOwnedByLoadedClip( \"thumbnail-dual-iso\" ) ) "
        "captureDualIsoChoices( &now );" ) );
    ASSERT_TRUE( memberBody( source, "void MainWindow::captureDualIsoChoices( ReceiptSettings *receipt )" ).endsWith( QStringLiteral(
        "{ receipt->setRawFixesEnabled( ui->checkBoxRawFixEnable->isChecked() ); receipt->setDualIso( toolButtonDualIsoCurrentIndex() ); "
        "if( !dualisopixels::holdsOwnMatch( *receipt ) ) receipt->setDualIsoPattern( ui->DualIsoPatternComboBox->currentIndex() ); "
        "receipt->setDualIsoInterpolation( toolButtonDualIsoInterpolationCurrentIndex() ); "
        "receipt->setDualIsoAliasMap( toolButtonDualIsoAliasMapCurrentIndex() ); "
        "receipt->setDualIsoFrBlending( toolButtonDualIsoFullresBlendingCurrentIndex() );" ) ) );
    const qsizetype compared = body.indexOf( QStringLiteral(
        "if( !dualisopixels::thumbnailStillFits( started, made, now, rawLevelsImportPolicy( false ).enabled ) ) return;" ) );
    const qsizetype counted = body.indexOf( QStringLiteral( "m_preGradedThumbnailClips.insert( result.clipPtrKey );" ) );
    const qsizetype shown = body.indexOf( QStringLiteral( "QIcon( pic ), Qt::DecorationRole" ) );
    ASSERT_TRUE( started >= 0 && made >= 0 && started < live && made < live && live < compared && compared < counted && counted < shown );
}

/* EV, black delta and pattern on the controls can come from a matched frame or from the user. Only the user's edit runs the handlers. */
TEST(DualIsoPixelGuiWiring, AnEditOfTheMatchDropsALateThumbnail)
{
    const QString source = mainWindowSource();
    // first in the three handlers, before any return: an edit made while a frame is drawn counts too
    struct Handler { const char *signature; const char *note; };
    for( const Handler &h : {
             Handler{ "void MainWindow::on_horizontalSliderDualIsoEvCorrection_valueChanged(int position)", "Ev, position );" },
             Handler{ "void MainWindow::on_horizontalSliderDualIsoBlackDelta_valueChanged(int position)", "BlackDelta, position );" },
             Handler{ "void MainWindow::on_DualIsoPatternComboBox_currentIndexChanged(int index)", "Pattern, index );" } } )
    {
        const QString body = memberBody( source, h.signature );
        ASSERT_TRUE( body.startsWith( QLatin1String( h.signature )
                                      + QStringLiteral( " { noteDualIsoMatchEditedByUser( dualisopixels::MatchEdit::" ) + QLatin1String( h.note ) ) );
        // last: the decoder gets the whole match that the receipt holds
        ASSERT_TRUE( body.endsWith( QStringLiteral( "m_frameChanged = true; applyPendingDualIsoMatch();" ) ) );
    }
    for( const char *handler : { "void MainWindow::on_toolButtonDualIsoMatchExposures1_clicked()",
                                 "void MainWindow::on_toolButtonDualIsoMatchExposures2_clicked()" } )
    {
        const QString body = memberBody( source, handler );
        ASSERT_TRUE( body.startsWith( QLatin1String( handler ) + QStringLiteral(
            " { noteDualIsoMatchEditedByUser( dualisopixels::MatchEdit::MatchAgain, 0 ); if( !m_fileLoaded || m_frameStillDrawing ) return;" ) ) );
        ASSERT_TRUE( body.endsWith( QStringLiteral( "m_frameChanged = true; applyPendingDualIsoMatch();" ) ) );
    }
    ASSERT_TRUE( memberBody( source, "void MainWindow::noteDualIsoMatchEditedByUser( dualisopixels::MatchEdit edit, int value )" )
                     .contains( QStringLiteral(
        "if( !m_fileLoaded || m_setSliders || !receiptOwnedByLoadedClip( \"dual_iso.match\" ) ) return; "
        "m_dualIsoMatchEditedClips.insert( reinterpret_cast<quintptr>( GET_CLIP( SESSION_ACTIVE_CLIP_ROW ) ) );" ) ) );
    const QString jobs = memberBody( source, "void MainWindow::enqueueSessionThumbnailLookAssist( ClipInformation *clip )" );
    const qsizetype dropped =
        jobs.indexOf( QStringLiteral( "if( m_dualIsoMatchEditedClips.contains( result.clipPtrKey ) ) return;" ) );
    ASSERT_TRUE( dropped >= 0 && dropped < jobs.indexOf( QStringLiteral( "m_preGradedThumbnailClips.insert( result.clipPtrKey );" ) ) );
    // A new job of the clip on screen is made with its controls, and the edited match among them. So the edit is in the job of every clip,
    // and it is forgotten for every clip: a mark that stayed threw away each later thumbnail of the clip on screen.
    const qsizetype taken = jobs.indexOf( QStringLiteral(
        "GET_CLIP( SESSION_ACTIVE_CLIP_ROW ) == clip && !clipReceipt->wasNeverLoaded() && receiptOwnedByLoadedClip( \"thumbnail-job\" ) ) "
        "{ if( m_dualIsoMatchEditedClips.contains( job.clipPtrKey ) && !dualisopixels::holdsOwnMatch( *clipReceipt ) ) "
        "{ clipReceipt->setDualIsoEvCorrection( ui->horizontalSliderDualIsoEvCorrection->value() ); "
        "clipReceipt->setDualIsoBlackDelta( ui->horizontalSliderDualIsoBlackDelta->value() ); } "
        "captureDualIsoChoices( clipReceipt ); } "
        "m_dualIsoMatchEditedClips.remove( job.clipPtrKey ); "
        "job.initialReceipt = *clipReceipt;" ) );
    ASSERT_TRUE( taken >= 0 && taken < jobs.indexOf( QStringLiteral( "m_sessionThumbnailLookAssistWorker.enqueue(" ) ) );
    ASSERT_TRUE( memberBody( source, "void MainWindow::deleteSession()" ).contains( QStringLiteral( "m_dualIsoMatchEditedClips.clear();" ) ) );
}

/* The match of a found clip lives in its receipt. It is written there by an edit, read from there by setSliders, and given to the decoder
 * when the renderer is idle. No frame writes it. */
TEST(DualIsoPixelGuiWiring, TheReceiptHoldsTheMatchOfAFoundClip)
{
    const QString source = mainWindowSource();
    ASSERT_TRUE( memberBody( source, "void MainWindow::noteDualIsoMatchEditedByUser( dualisopixels::MatchEdit edit, int value )" )
                     .endsWith( QStringLiteral(
        "if( edit == dualisopixels::MatchEdit::Pattern && value == m_pendingDualIsoPattern ) return; "
        "// While an earlier edit waits for the renderer, the receipt is ahead of the decoder. "
        "const dualisopixels::ForcedMatch shown = m_pendingDualIsoMatch ? dualisopixels::forcedMatchOf( *ACTIVE_RECEIPT ) "
        ": dualisopixels::matchOfDecoder( m_pMlvObject->llrawproc->diso_ev_correction, m_pMlvObject->llrawproc->diso_black_delta ); "
        "if( dualisopixels::holdMatchEdit( ACTIVE_RECEIPT, edit, value, shown ) ) m_pendingDualIsoMatch = true;" ) ) );
    const QString apply = memberBody( source, "void MainWindow::applyPendingDualIsoMatch()" );
    ASSERT_TRUE( apply.contains( QStringLiteral(
        "{ if( !m_pendingDualIsoMatch || !m_fileLoaded || m_frameStillDrawing ) return; m_pendingDualIsoMatch = false; "
        "if( !receiptOwnedByLoadedClip( \"dual_iso.pending\" ) || !dualisopixels::holdsOwnMatch( *ACTIVE_RECEIPT ) ) return; "
        "const dualisopixels::ForcedMatch match = dualisopixels::forcedMatchOf( *ACTIVE_RECEIPT );" ) ) );
    ASSERT_TRUE( apply.contains( QStringLiteral(
        "raw->diso_auto_correction = -2; raw->diso_ev_correction = match.ev(); raw->diso_black_delta = match.blackDelta;" ) ) );
    // both places where a render ends, after the pattern, which starts the match again
    const QString flat = source.simplified();
    ASSERT_EQ( 2, static_cast<int>( flat.count( QRegularExpression(
        QStringLiteral( "applyPendingDualIsoPattern\\(\\); // [^;]* applyPendingDualIsoMatch\\(\\);" ) ) ) ) );
    const QString open = memberBody( source, "void MainWindow::setSliders(ReceiptSettings *receipt, bool paste)" );
    const qsizetype read = open.indexOf( QStringLiteral(
        "const dualisopixels::ForcedMatch heldDualIsoMatch = dualisopixels::forcedMatchOf( *receipt ); const int savedDualIsoPattern =" ) );
    const qsizetype put = open.indexOf( QStringLiteral(
        "if( dualisopixels::holdsOwnMatch( *receipt ) ) { receipt->setDualIsoEvCorrection( heldDualIsoMatch.evSlider ); "
        "receipt->setDualIsoBlackDelta( heldDualIsoMatch.blackDelta ); "
        "m_pMlvObject->llrawproc->diso_ev_correction = heldDualIsoMatch.ev(); "
        "m_pMlvObject->llrawproc->diso_black_delta = heldDualIsoMatch.blackDelta;" ) );
    ASSERT_TRUE( read >= 0 && put > open.lastIndexOf( QStringLiteral( "m_pMlvObject->llrawproc->diso_black_delta = -1;" ) ) );
    // The dark frame step asks for a new black delta (dualIsoResetForDarkFrame), so the match is put after its last call. A dark frame that is
    // changed later puts it again.
    ASSERT_TRUE( put > open.lastIndexOf( QStringLiteral( "setToolButtonDarkFrameSubtraction(" ) ) );
    ASSERT_TRUE( put > open.lastIndexOf( QStringLiteral( "on_lineEditDarkFrameFile_textChanged(" ) ) );
    const QString darkFrame = memberBody( source, "void MainWindow::toolButtonDarkFrameSubtractionChanged( bool checked )" );
    ASSERT_TRUE( darkFrame.contains( QStringLiteral( "dualIsoResetForDarkFrame(" ) ) );
    ASSERT_TRUE( darkFrame.endsWith( QStringLiteral(
        "m_frameChanged = true; if( !m_setSliders ) { m_pendingDualIsoMatch = true; applyPendingDualIsoMatch(); }" ) ) );
    ASSERT_TRUE( memberBody( source, "void MainWindow::drawFrameReady()" ).contains( QStringLiteral(
        "receiptWrites.pattern = receiptWrites.pattern && !dualisopixels::holdsOwnMatch( *ACTIVE_RECEIPT );" ) ) );
}

/* The solver opens the clip again. A clip that the editor left unasked must stay unasked there. */
TEST(DualIsoPixelGuiWiring, TheLookAssistSolverDoesNotAskTheClipAgain)
{
    const QString source = mainWindowSource().simplified();
    const qsizetype copy = source.indexOf( QStringLiteral( "ReceiptSettings grade = *receipt;" ) );
    const qsizetype settled = source.indexOf(
        QStringLiteral( "grade.setDualIsoPixelCheck( dualisopixels::checkAfterUserChoice( grade.dualIsoPixelCheck() ) );" ), copy );
    const qsizetype applied = source.indexOf( QStringLiteral( "ReceiptApplier::applyToMlv( &grade, video.get()," ), copy );
    ASSERT_TRUE( copy >= 0 && copy < settled && settled < applied );
    // what that statement does to an unasked clip whose frames all say yes, when the reads are allowed
    ReceiptSettings unasked;
    unasked.setDualIsoPixelCheck( dualisopixels::checkAfterUserChoice( unasked.dualIsoPixelCheck() ) );
    FakeClip clip;
    clip.letters = "yyyyy";
    FakeVideo video( 5 );
    ASSERT_FALSE( resolve( &unasked, video, clip ).asked );
    ASSERT_EQ( 0, clip.reads );
    ASSERT_EQ( 0, unasked.dualIso() );
}

TEST(DualIsoPixelGuiWiring, ASavedAutoDetectEveryFrameReachesTheRenderer)
{
    // Read before the controls are touched, and put into the decoder and the control after both branches set them to automatic.
    const QString body = memberBody( mainWindowSource(), "void MainWindow::setSliders(ReceiptSettings *receipt, bool paste)" );
    const qsizetype read = body.indexOf( QStringLiteral(
        "const int savedDualIsoPattern = dualisopixels::savedPatternToStartWith( receipt->dualIsoPixelCheck(), receipt->dualIsoForced(), "
        "receipt->dualIsoAutoCorrected(), receipt->dualIsoPattern() ); if( !receipt->dualIsoAutoCorrected() )" ) );
    const qsizetype asked = body.indexOf( QStringLiteral( "resolveDualIsoPixelsForReceipt( receipt, sampledFramesRead );" ) );
    const qsizetype automatic = body.lastIndexOf( QStringLiteral( "m_pMlvObject->llrawproc->diso_pattern = 0;" ) );
    const qsizetype applied = body.indexOf( QStringLiteral(
        "if( savedDualIsoPattern != 0 ) { const QSignalBlocker blocker( ui->DualIsoPatternComboBox ); "
        "ui->DualIsoPatternComboBox->setCurrentIndex( savedDualIsoPattern ); "
        "m_pMlvObject->llrawproc->diso_pattern = savedDualIsoPattern; } m_pendingDualIsoPattern = -1;" ) );
    ASSERT_TRUE( asked >= 0 && asked < read && read < automatic && automatic < applied );
}

TEST(DualIsoPixelGuiWiring, AClickOnADualIsoButtonIsTheUsersDecision)
{
    const QString source = mainWindowSource();
    ASSERT_TRUE( memberBody( source, "void MainWindow::setupRawLevelsActions()" ).contains( QStringLiteral(
        "{ ui->toolButtonDualIsoOff, ui->toolButtonDualIsoOn, ui->toolButtonDualIsoPreview } ) "
        "connect( button, &QAbstractButton::clicked, this, [this]() { markDualIsoDecidedByUser(); } );" ) ) );
    ASSERT_TRUE( memberBody( source, "void MainWindow::markDualIsoDecidedByUser()" ).contains(
        QStringLiteral( "ACTIVE_RECEIPT->setDualIsoPixelCheck( dualisopixels::checkAfterUserChoice( "
                        "ACTIVE_RECEIPT->dualIsoPixelCheck() ) );" ) ) );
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
        // A copy fills the clipboard through this function too: what the clipboard held is not the find of a clip.
        { "void MainWindow::replaceReceipt(",
          "if( paste && cdui->checkBoxDualIso->isChecked() ) receiptTarget->setDualIsoPixelCheck( dualisopixels::checkAfterPaste( "
          "receiptTarget == m_pReceiptClipboard ? int( dualisopixels::NotAsked ) : receiptTarget->dualIsoPixelCheck(), "
          "receiptSource->dualIsoPixelCheck() ) );" },
        // after the last field of the box
        { "void MainWindow::replaceReceipt(",
          "receiptTarget->setDualIsoBlack( receiptSource->dualIsoBlack() ); "
          "if( paste && cdui->checkBoxDualIso->isChecked() ) dualisopixels::keepFindAfterPaste( receiptTarget, "
          "receiptSource->dualIsoPixelCheck() );" },
        // Every save fills the receipt from the controls here. The shared capture itself must not do it: the private look compares its
        // receipt with the sliders.
        { "void MainWindow::setReceipt( ReceiptSettings *receipt )",
          "ReceiptSettings before = *receipt; captureReceiptControls( receipt ); dualisopixels::keepHeldMatch( receipt, before );" },
        { "bool MainWindow::addClipToExportQueue(", "receipt->setDualIsoPixelCheck( GET_RECEIPT( row )->dualIsoPixelCheck() );" },
        // the answer together with its match: a match that the user chose before the reset does not stay
        { "void MainWindow::on_actionResetReceipt_triggered()",
          "ACTIVE_RECEIPT->setDualIsoPixelCheck( receipt->dualIsoPixelCheck() ); "
          "ACTIVE_RECEIPT->setDualIsoForced( receipt->dualIsoForced() ); ACTIVE_RECEIPT->setDualIsoPattern( receipt->dualIsoPattern() ); "
          "ACTIVE_RECEIPT->setDualIsoEvCorrection( receipt->dualIsoEvCorrection() ); "
          "ACTIVE_RECEIPT->setDualIsoBlackDelta( receipt->dualIsoBlackDelta() );" },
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
