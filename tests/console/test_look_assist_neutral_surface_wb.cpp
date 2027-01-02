// LOOK-ASSIST-NEUTRAL-SURFACE-WB-1: the neutral-surface white balance solver and its session anchor.
//
// Every frame here is synthetic. The frames are 120x80, so each tile of the solver's 12x8 grid is a flat 10x10 block and a
// test can say exactly how many of the 96 tiles show what. The coverage limit is 15%: 15 tiles pass, 14 do not.
#include "../common/minitest.h"

#include "../../src/processing/LookAssistNeutralSurfaceWb.h"

#include <algorithm>
#include <climits>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <string>
#include <vector>

using namespace mlvapp::lookassist;

namespace
{

const int kWidth = 120;
const int kHeight = 80;
const int kTileSize = 10;
const int kTilesPerRow = 12;
const int kTotalTiles = 96;

struct Rgb
{
    float r, g, b;
};

const Rgb kConcrete = { 0.56f, 0.50f, 0.43f };
const Rgb kOrangeCourt = { 0.85f, 0.32f, 0.14f };
const Rgb kCandlelight = { 0.65f, 0.42f, 0.22f };
const Rgb kSkin = { 0.72f, 0.54f, 0.43f };
const Rgb kDark = { 0.05f, 0.05f, 0.05f };

void fillRect( std::vector<float> &buf, int x0, int y0, int x1, int y1, const Rgb &c )
{
    for( int y = y0; y < y1; ++y )
    {
        for( int x = x0; x < x1; ++x )
        {
            const size_t idx = ( static_cast<size_t>( y ) * kWidth + static_cast<size_t>( x ) ) * 3u;
            buf[idx + 0] = c.r;
            buf[idx + 1] = c.g;
            buf[idx + 2] = c.b;
        }
    }
}

std::vector<float> makeFrame( const Rgb &c )
{
    std::vector<float> buf( static_cast<size_t>( kWidth ) * kHeight * 3u );
    fillRect( buf, 0, 0, kWidth, kHeight, c );
    return buf;
}

// Paints `count` grid tiles, in reading order, starting at tile `first`.
void fillTiles( std::vector<float> &buf, int first, int count, const Rgb &c )
{
    for( int tile = first; tile < first + count; ++tile )
    {
        const int x0 = ( tile % kTilesPerRow ) * kTileSize;
        const int y0 = ( tile / kTilesPerRow ) * kTileSize;
        fillRect( buf, x0, y0, x0 + kTileSize, y0 + kTileSize, c );
    }
}

NeutralWbResult solve( const std::vector<float> &buf, const NeutralWbConfig &cfg = NeutralWbConfig() )
{
    return solveNeutralSurfaceWbFloat( buf.data(), kWidth, kHeight, cfg );
}

// The upper part is a slightly warm concrete wall, the bottom 45% an orange basketball court.
std::vector<float> gymFrame()
{
    std::vector<float> buf = makeFrame( kConcrete );
    fillRect( buf, 0, 44, kWidth, kHeight, kOrangeCourt );
    return buf;
}

SessionNeutralAnchor gymAnchor()
{
    const SessionNeutralAnchor anchor = solveSessionNeutralAnchor( { solve( gymFrame() ) } );
    ASSERT_TRUE( anchor.valid );
    ASSERT_TRUE( anchor.gainR < 1.0f );
    ASSERT_TRUE( anchor.gainB > 1.0f );
    return anchor;
}

// The clip was not balanced by its own solve, and a valid anchor changes nothing about it: gains, decision and reason stay.
void assertAnchorLeavesAlone( const NeutralWbResult &own, const SessionNeutralAnchor &anchor )
{
    ASSERT_FALSE( own.applied );
    const NeutralWbResult out = applySessionAnchorFallback( own, anchor );
    ASSERT_FALSE( out.applied );
    ASSERT_EQ( 1.0f, out.gainR );
    ASSERT_EQ( 1.0f, out.gainG );
    ASSERT_EQ( 1.0f, out.gainB );
    ASSERT_TRUE( out.decision == own.decision );
    ASSERT_EQ( std::string( own.reason() ), std::string( out.reason() ) );
}

void assertTakesAnchor( const NeutralWbResult &own, const SessionNeutralAnchor &anchor )
{
    ASSERT_FALSE( own.applied );
    ASSERT_EQ( std::string( "low-neutral-coverage" ), std::string( own.reason() ) );
    const NeutralWbResult out = applySessionAnchorFallback( own, anchor );
    ASSERT_TRUE( out.applied );
    ASSERT_TRUE( out.decision == NeutralWbDecision::AppliedSessionAnchor );
    ASSERT_EQ( std::string( "session-anchor-lock" ), std::string( out.reason() ) );
    ASSERT_EQ( anchor.gainR, out.gainR );
    ASSERT_EQ( anchor.gainG, out.gainG );
    ASSERT_EQ( anchor.gainB, out.gainB );
}

std::vector<float> halfSkinHalfCourt()
{
    std::vector<float> buf = makeFrame( kOrangeCourt );
    fillTiles( buf, 0, kTotalTiles / 2, kSkin );
    return buf;
}

std::vector<float> courtWithNeutralTiles( int neutralTiles )
{
    std::vector<float> buf = makeFrame( kOrangeCourt );
    fillTiles( buf, 0, neutralTiles, kConcrete );
    return buf;
}

} // namespace

// ---- the six cases of the first version, every assertion kept ----

TEST( LookAssistNeutralSurfaceWb, GymConcreteWithOrangeCourt )
{
    const NeutralWbResult res = solve( gymFrame() );
    ASSERT_TRUE( res.applied );
    ASSERT_TRUE( res.decision == NeutralWbDecision::AppliedNeutralSurfaceLock );
    ASSERT_TRUE( res.gainR < 1.0f ); // cools red down
    ASSERT_TRUE( res.gainB > 1.0f ); // lifts blue up
    const float postR = 0.56f * res.gainR;
    const float postB = 0.43f * res.gainB;
    ASSERT_TRUE( std::fabs( postR - postB ) < 0.04f ); // near-neutral wall after damped gain
}

TEST( LookAssistNeutralSurfaceWb, CandlelightPreserved )
{
    const NeutralWbResult res = solve( makeFrame( kCandlelight ) );
    ASSERT_TRUE( !res.applied );
}

TEST( LookAssistNeutralSurfaceWb, MixedLightingPreserved )
{
    // Left half warm tungsten indoor wall, right half cool blue window light
    std::vector<float> buf = makeFrame( { 0.58f, 0.50f, 0.43f } );
    fillRect( buf, kWidth / 2, 0, kWidth, kHeight, { 0.43f, 0.50f, 0.58f } );
    const NeutralWbResult res = solve( buf );
    ASSERT_TRUE( !res.applied );
    ASSERT_TRUE( res.decision == NeutralWbDecision::PreservedMixedLighting );
}

TEST( LookAssistNeutralSurfaceWb, SkinCloseUpPreserved )
{
    const NeutralWbResult res = solve( makeFrame( kSkin ) );
    ASSERT_TRUE( !res.applied );
    ASSERT_TRUE( res.decision == NeutralWbDecision::PreservedLowNeutralCoverage );
}

TEST( LookAssistNeutralSurfaceWb, ManualOverridePreserved )
{
    NeutralWbConfig cfg;
    cfg.manualOverride = true;
    const NeutralWbResult res = solve( makeFrame( kConcrete ), cfg );
    ASSERT_TRUE( !res.applied );
    ASSERT_TRUE( res.decision == NeutralWbDecision::PreservedManualOverride );
}

TEST( LookAssistNeutralSurfaceWb, SessionAnchorRescuesCourtHeavyClip )
{
    const NeutralWbResult r1 = solve( gymFrame() );
    ASSERT_TRUE( r1.applied );

    // The orange court fills the whole frame: no neutral wall at all
    const NeutralWbResult r2raw = solve( makeFrame( kOrangeCourt ) );
    ASSERT_TRUE( !r2raw.applied );
    ASSERT_TRUE( r2raw.decision == NeutralWbDecision::PreservedLowNeutralCoverage );

    const SessionNeutralAnchor anchor = solveSessionNeutralAnchor( { r1, r2raw } );
    ASSERT_TRUE( anchor.valid );
    ASSERT_TRUE( anchor.contributingClips == 1 );

    const NeutralWbResult r2anchored = applySessionAnchorFallback( r2raw, anchor );
    ASSERT_TRUE( r2anchored.applied );
    ASSERT_TRUE( r2anchored.decision == NeutralWbDecision::AppliedSessionAnchor );
    ASSERT_TRUE( std::fabs( r2anchored.gainR - r1.gainR ) < 1e-4f );
    ASSERT_TRUE( std::fabs( r2anchored.gainB - r1.gainB ) < 1e-4f );
}

// ---- r2: beside a valid anchor ----

TEST( LookAssistNeutralSurfaceWb, AnchorLeavesCandlelitClipAlone )
{
    const NeutralWbResult own = solve( makeFrame( kCandlelight ) );
    assertAnchorLeavesAlone( own, gymAnchor() );
    ASSERT_EQ( std::string( "low-neutral-coverage-creative-light" ), std::string( own.reason() ) );
    ASSERT_TRUE( own.estimatedKelvin < NeutralWbConfig().minEstimatedKelvin );
}

TEST( LookAssistNeutralSurfaceWb, AnchorLeavesSkinCloseUpAlone )
{
    const NeutralWbResult own = solve( makeFrame( kSkin ) );
    assertAnchorLeavesAlone( own, gymAnchor() );
    ASSERT_EQ( std::string( "low-neutral-coverage-skin" ), std::string( own.reason() ) );
}

TEST( LookAssistNeutralSurfaceWb, CourtHeavyClipStillTakesAnchor )
{
    assertTakesAnchor( solve( makeFrame( kOrangeCourt ) ), gymAnchor() );
}

// Half of what the clip shows is a person, so the wall balance of another clip must not touch it.
TEST( LookAssistNeutralSurfaceWb, AnchorLeavesHalfSkinHalfCourtAlone )
{
    const NeutralWbResult own = solve( halfSkinHalfCourt() );
    assertAnchorLeavesAlone( own, gymAnchor() );
    ASSERT_EQ( std::string( "low-neutral-coverage-skin" ), std::string( own.reason() ) );
}

// The skin share is judged by the same 15% as the neutral share: 15 tiles protect the clip, 14 leave it a court clip.
TEST( LookAssistNeutralSurfaceWb, SkinShareIsJudgedAtTheCoverageLimit )
{
    std::vector<float> below = makeFrame( kOrangeCourt );
    fillTiles( below, 0, 14, { 0.80f, 0.62f, 0.52f } );
    std::vector<float> at = makeFrame( kOrangeCourt );
    fillTiles( at, 0, 15, { 0.80f, 0.62f, 0.52f } );
    assertTakesAnchor( solve( below ), gymAnchor() );
    assertAnchorLeavesAlone( solve( at ), gymAnchor() );
}

// A dark frame measures no light at all, and a few lit court tiles in the dark are not enough to measure one.
TEST( LookAssistNeutralSurfaceWb, AnchorLeavesTooDarkClipAlone )
{
    const NeutralWbResult dark = solve( makeFrame( kDark ) );
    assertAnchorLeavesAlone( dark, gymAnchor() );
    ASSERT_EQ( std::string( "low-neutral-coverage-no-light-estimate" ), std::string( dark.reason() ) );

    std::vector<float> nearlyDark = makeFrame( kDark );
    fillTiles( nearlyDark, 0, 14, kOrangeCourt );
    const NeutralWbResult few = solve( nearlyDark );
    assertAnchorLeavesAlone( few, gymAnchor() );
    ASSERT_EQ( std::string( "low-neutral-coverage-no-light-estimate" ), std::string( few.reason() ) );
}

// A blown-out frame measures no light colour either.
TEST( LookAssistNeutralSurfaceWb, AnchorLeavesOverexposedClipAlone )
{
    const NeutralWbResult own = solve( makeFrame( { 1.0f, 1.0f, 1.0f } ) );
    assertAnchorLeavesAlone( own, gymAnchor() );
    ASSERT_EQ( std::string( "low-neutral-coverage-no-light-estimate" ), std::string( own.reason() ) );
}

// 14 wall tiles are too few to balance the clip, but they show that its light is ordinary: the anchor helps.
// The 15th tile lets the clip balance itself.
TEST( LookAssistNeutralSurfaceWb, OneNeutralTileLessThanTheLimitTakesAnchor )
{
    const NeutralWbResult below = solve( courtWithNeutralTiles( 14 ) );
    ASSERT_EQ( 14, below.qualifyingTiles );
    assertTakesAnchor( below, gymAnchor() );

    const NeutralWbResult at = solve( courtWithNeutralTiles( 15 ) );
    ASSERT_EQ( 15, at.qualifyingTiles );
    ASSERT_TRUE( at.decision == NeutralWbDecision::AppliedNeutralSurfaceLock );
}

// The same 14 tiles in blue-hour light: the clip's own neutral surface says the light is outside the limits.
TEST( LookAssistNeutralSurfaceWb, AnchorLeavesFewNeutralTilesInBlueHourLightAlone )
{
    std::vector<float> buf = makeFrame( kOrangeCourt );
    fillTiles( buf, 0, 14, { 0.42f, 0.50f, 0.58f } );
    const NeutralWbResult own = solve( buf );
    ASSERT_EQ( 14, own.qualifyingTiles );
    assertAnchorLeavesAlone( own, gymAnchor() );
    ASSERT_EQ( std::string( "low-neutral-coverage-creative-light" ), std::string( own.reason() ) );
    ASSERT_TRUE( own.estimatedKelvin > NeutralWbConfig().maxEstimatedKelvin );
}

// A candlelit scene is mostly dark. The part that is lit decides, not its share of the frame.
TEST( LookAssistNeutralSurfaceWb, AnchorLeavesMostlyDarkCandlelitClipAlone )
{
    std::vector<float> buf = makeFrame( kDark );
    fillTiles( buf, 0, 20, kCandlelight );
    const NeutralWbResult own = solve( buf );
    assertAnchorLeavesAlone( own, gymAnchor() );
    ASSERT_EQ( std::string( "low-neutral-coverage-creative-light" ), std::string( own.reason() ) );
}

// The class of the defect, not its one instance: every light outside the limits, from just below 2700 K down to a blue channel
// that is clipped to zero, and the same on the cool side.
TEST( LookAssistNeutralSurfaceWb, AnchorNeverRecoloursLightOutsideTheLimits )
{
    const SessionNeutralAnchor anchor = gymAnchor();
    int frames = 0;
    for( float ratio = 1.9f; ratio < 14.0f; ratio += 0.1f )
    {
        const float strong = 0.70f;
        const float weak = strong / ratio;
        const float middle = 1.1f * std::sqrt( strong * weak );
        assertAnchorLeavesAlone( solve( makeFrame( { strong, middle, weak } ) ), anchor );
        assertAnchorLeavesAlone( solve( makeFrame( { weak, middle, strong } ) ), anchor );
        frames += 2;
    }
    ASSERT_TRUE( frames >= 240 );
    assertAnchorLeavesAlone( solve( makeFrame( { 0.70f, 0.35f, 0.0f } ) ), anchor );
    assertAnchorLeavesAlone( solve( makeFrame( { 0.0f, 0.40f, 0.75f } ) ), anchor );
    assertAnchorLeavesAlone( solve( makeFrame( { 0.70f, 0.35f, 0.25f } ) ), anchor ); // pink sunset
}

// Synthetic skin colours from light to dark. The darkest one is below the luma limit and is still a person.
TEST( LookAssistNeutralSurfaceWb, AnchorNeverRecoloursSkinTones )
{
    const Rgb tones[] = { { 0.86f, 0.66f, 0.55f }, { 0.72f, 0.54f, 0.43f }, { 0.55f, 0.38f, 0.29f },
                          { 0.36f, 0.24f, 0.18f }, { 0.28f, 0.19f, 0.145f } };
    for( const Rgb &tone : tones )
    {
        assertAnchorLeavesAlone( solve( makeFrame( tone ) ), gymAnchor() );
    }
}

TEST( LookAssistNeutralSurfaceWb, ManualOverrideWinsInEveryAnchorCase )
{
    const SessionNeutralAnchor anchor = gymAnchor();
    const std::vector<std::vector<float>> clips = { makeFrame( kCandlelight ),   makeFrame( kSkin ),
                                                    makeFrame( kOrangeCourt ),   halfSkinHalfCourt(),
                                                    makeFrame( kDark ),          courtWithNeutralTiles( 14 ),
                                                    courtWithNeutralTiles( 15 ), gymFrame() };
    NeutralWbConfig manual;
    manual.manualOverride = true;
    for( const std::vector<float> &clip : clips )
    {
        // set before the solve
        const NeutralWbResult own = solve( clip, manual );
        ASSERT_TRUE( own.decision == NeutralWbDecision::PreservedManualOverride );
        assertAnchorLeavesAlone( own, anchor );

        // set only when the anchor is offered: the clip keeps the result it had
        const NeutralWbResult automatic = solve( clip );
        const NeutralWbResult out = applySessionAnchorFallback( automatic, anchor, true );
        ASSERT_TRUE( out.decision == automatic.decision );
        ASSERT_TRUE( out.applied == automatic.applied );
        ASSERT_EQ( automatic.gainR, out.gainR );
        ASSERT_EQ( automatic.gainG, out.gainG );
        ASSERT_EQ( automatic.gainB, out.gainB );
    }
}

// The numbers in the comment above estimateKelvinFromRgb(), and the red/blue ratios at which the two creative limits sit.
TEST( LookAssistNeutralSurfaceWb, KelvinEstimateMatchesItsComment )
{
    ASSERT_NEAR( 14213.0f, detail::estimateKelvinFromRgb( 0.70f, 1.0f, 1.0f ), 15.0f );
    ASSERT_NEAR( 7632.0f, detail::estimateKelvinFromRgb( 0.85f, 1.0f, 1.0f ), 10.0f );
    ASSERT_NEAR( 5500.0f, detail::estimateKelvinFromRgb( 1.00f, 1.0f, 1.0f ), 1.0f );
    ASSERT_NEAR( 3241.0f, detail::estimateKelvinFromRgb( 1.50f, 1.0f, 1.0f ), 5.0f );
    ASSERT_NEAR( 2335.0f, detail::estimateKelvinFromRgb( 2.20f, 1.0f, 1.0f ), 5.0f );

    const NeutralWbConfig cfg;
    ASSERT_TRUE( detail::estimateKelvinFromRgb( 0.855f, 1.0f, 1.0f ) > cfg.maxEstimatedKelvin );
    ASSERT_TRUE( detail::estimateKelvinFromRgb( 0.858f, 1.0f, 1.0f ) < cfg.maxEstimatedKelvin );
    ASSERT_TRUE( detail::estimateKelvinFromRgb( 1.82f, 1.0f, 1.0f ) > cfg.minEstimatedKelvin );
    ASSERT_TRUE( detail::estimateKelvinFromRgb( 1.84f, 1.0f, 1.0f ) < cfg.minEstimatedKelvin );
}

// ---- r4: two lights, skin on the direct lock, 64 bit tiles, the 8 bit override, samples that are not finite ----

namespace
{

const Rgb kStrongCandle = { 0.80f, 0.48f, 0.20f };
const Rgb kBlueHourWindow = { 0.30f, 0.35f, 0.45f };

// `first` tiles of colour a, then `second` tiles of colour b, and concrete in the rest of the 96.
std::vector<float> twoColours( int first, const Rgb &a, int second, const Rgb &b )
{
    std::vector<float> buf = makeFrame( kConcrete );
    fillTiles( buf, 0, first, a );
    fillTiles( buf, first, second, b );
    return buf;
}

// The first `skinPixels` pixels of every tile are skin, the rest is gray.
std::vector<float> partlySkinTiles( int skinPixels )
{
    std::vector<float> buf = makeFrame( { 0.5f, 0.5f, 0.5f } );
    for( int y = 0; y < kHeight; ++y )
    {
        for( int x = 0; x < kWidth; ++x )
        {
            if( ( y % kTileSize ) * kTileSize + x % kTileSize < skinPixels )
            {
                fillRect( buf, x, y, x + 1, y + 1, kSkin );
            }
        }
    }
    return buf;
}

// A concrete frame of any size with one tile of its grid painted orange. It lies in the middle of a buffer three times its
// size whose other parts are orange, so a tile bound that leaves the frame changes the count and does not crash.
NeutralWbResult solveWithOnePaintedTile( int width, int height, int cols, int rows, int paintedCol, int paintedRow )
{
    const size_t samples = static_cast<size_t>( width ) * static_cast<size_t>( height ) * 3u;
    const float court[3] = { kOrangeCourt.r, kOrangeCourt.g, kOrangeCourt.b };
    const float wall[3] = { kConcrete.r, kConcrete.g, kConcrete.b };
    std::vector<float> buf( samples * 3u );
    for( size_t i = 0; i < buf.size(); ++i )
    {
        buf[i] = ( i >= samples && i < 2u * samples ) ? wall[i % 3u] : court[i % 3u];
    }
    const uint64_t x0 = uint64_t( paintedCol ) * uint64_t( width ) / uint64_t( cols );
    const uint64_t x1 = ( uint64_t( paintedCol ) + 1u ) * uint64_t( width ) / uint64_t( cols );
    const uint64_t y0 = uint64_t( paintedRow ) * uint64_t( height ) / uint64_t( rows );
    const uint64_t y1 = ( uint64_t( paintedRow ) + 1u ) * uint64_t( height ) / uint64_t( rows );
    for( uint64_t y = y0; y < y1; ++y )
    {
        for( uint64_t x = x0; x < x1; ++x )
        {
            for( uint64_t c = 0; c < 3u; ++c )
            {
                buf[static_cast<size_t>( samples + ( y * uint64_t( width ) + x ) * 3u + c )] = court[c];
            }
        }
    }
    NeutralWbConfig cfg;
    cfg.gridCols = cols;
    cfg.gridRows = rows;
    return solveNeutralSurfaceWbFloat( buf.data() + samples, width, height, cfg );
}

} // namespace

// Each of these clips has an ordinary median that no tile shows: candlelight beside a blue-hour window, with and without a
// little wall, and three other pairs of a warm and a cool light.
TEST( LookAssistNeutralSurfaceWb, AnchorLeavesTwoLightsInOneClipAlone )
{
    std::vector<float> withWall = makeFrame( kConcrete );
    fillTiles( withWall, 0, 47, kStrongCandle );
    fillTiles( withWall, 61, 35, kBlueHourWindow );
    ASSERT_EQ( 14, solve( withWall ).qualifyingTiles );

    const std::vector<std::vector<float>> clips = {
        withWall,
        twoColours( 48, kStrongCandle, 48, kBlueHourWindow ),
        twoColours( 56, { 0.62f, 0.56f, 0.42f }, 40, { 0.42f, 0.56f, 0.62f } ),
        twoColours( 48, { 0.78f, 0.40f, 0.28f }, 48, { 0.28f, 0.40f, 0.78f } ) };
    const SessionNeutralAnchor anchor = gymAnchor();
    int refused = 0;
    for( const std::vector<float> &clip : clips )
    {
        const NeutralWbResult own = solve( clip );
        ASSERT_FALSE( own.applied );
        if( !applySessionAnchorFallback( own, anchor ).applied
            && std::string( own.reason() ) == "low-neutral-coverage-creative-light" )
        {
            ++refused;
        }
    }
    ASSERT_EQ( 4, refused ); // the message shows how many of the four are left alone
    for( const std::vector<float> &clip : clips )
    {
        assertAnchorLeavesAlone( solve( clip ), anchor );
    }
}

// The class of the defect: every mix of two lights that are each outside the limits, beside 0 to 14 wall tiles.
TEST( LookAssistNeutralSurfaceWb, AnchorNeverRecoloursAMixOfTwoLightsOutsideTheLimits )
{
    const Rgb pairs[][2] = { { kStrongCandle, kBlueHourWindow },
                             { { 0.78f, 0.40f, 0.28f }, { 0.28f, 0.40f, 0.78f } },
                             { kCandlelight, { 0.30f, 0.42f, 0.65f } } };
    const NeutralWbConfig cfg;
    const SessionNeutralAnchor anchor = gymAnchor();
    int frames = 0;
    for( const Rgb( &pair )[2] : pairs )
    {
        ASSERT_TRUE( detail::estimateOwnLightKelvin( pair[0].r, pair[0].g, pair[0].b ) < cfg.minEstimatedKelvin );
        ASSERT_TRUE( detail::estimateOwnLightKelvin( pair[1].r, pair[1].g, pair[1].b ) > cfg.maxEstimatedKelvin );
        for( int wall = 0; wall <= 14; ++wall )
        {
            const int lit = kTotalTiles - wall;
            for( int warm = 0; warm <= lit; ++warm )
            {
                const NeutralWbResult own = solve( twoColours( warm, pair[0], lit - warm, pair[1] ) );
                ASSERT_EQ( wall, own.qualifyingTiles );
                assertAnchorLeavesAlone( own, anchor );
                ++frames;
            }
        }
    }
    ASSERT_EQ( 3 * 1350, frames );
}

// Two lights that are both inside the limits: each one alone takes the anchor, half and half they are mixed light.
TEST( LookAssistNeutralSurfaceWb, AnchorLeavesTilesThatDisagreeAlone )
{
    const Rgb warm = { 0.66f, 0.66f, 0.38f };
    const Rgb cool = { 0.46f, 0.70f, 0.50f };
    assertTakesAnchor( solve( makeFrame( warm ) ), gymAnchor() );
    assertTakesAnchor( solve( makeFrame( cool ) ), gymAnchor() );

    const NeutralWbResult own = solve( twoColours( 48, warm, 48, cool ) );
    ASSERT_EQ( 0, own.qualifyingTiles );
    assertAnchorLeavesAlone( own, gymAnchor() );
    ASSERT_EQ( std::string( "low-neutral-coverage-mixed-light" ), std::string( own.reason() ) );
    ASSERT_TRUE( own.illuminantSpread > NeutralWbConfig().maxSpread );
}

// Tiles just outside the limits, too close to the others to count as mixed light: 15 of 96 protect the clip, 14 do not.
TEST( LookAssistNeutralSurfaceWb, TilesOutsideTheLimitsAreJudgedAtTheCoverageLimit )
{
    const Rgb inside = { 0.68f, 0.68f, 0.40f };
    const Rgb outside = { 0.68f, 0.68f, 0.355f };
    assertTakesAnchor( solve( twoColours( 14, outside, 82, inside ) ), gymAnchor() );
    const NeutralWbResult at = solve( twoColours( 15, outside, 81, inside ) );
    assertAnchorLeavesAlone( at, gymAnchor() );
    ASSERT_EQ( std::string( "low-neutral-coverage-creative-light" ), std::string( at.reason() ) );
}

// Enough wall for a lock of its own, but at least half of what the clip shows is a person.
TEST( LookAssistNeutralSurfaceWb, SkinCloseUpBesideAWallIsNotBalanced )
{
    for( const int skinTiles : { 70, 48 } )
    {
        const NeutralWbResult own = solve( twoColours( skinTiles, kSkin, 0, kSkin ) );
        ASSERT_EQ( kTotalTiles - skinTiles, own.qualifyingTiles );
        assertAnchorLeavesAlone( own, gymAnchor() );
        ASSERT_EQ( std::string( "low-neutral-coverage-skin" ), std::string( own.reason() ) );
    }

    // One skin tile less than half: the wall balances the clip as before.
    const NeutralWbResult below = solve( twoColours( 47, kSkin, 0, kSkin ) );
    ASSERT_TRUE( below.decision == NeutralWbDecision::AppliedNeutralSurfaceLock );
    ASSERT_EQ( gymAnchor().gainR, below.gainR );
    ASSERT_EQ( gymAnchor().gainB, below.gainB );
}

// A tile with exactly half skin pixels is a skin tile. With one pixel less it is a wall tile, as before.
TEST( LookAssistNeutralSurfaceWb, TileOfHalfSkinCountsAsSkin )
{
    const NeutralWbResult below = solve( partlySkinTiles( 49 ) );
    ASSERT_EQ( kTotalTiles, below.qualifyingTiles );
    ASSERT_TRUE( below.applied );

    const NeutralWbResult half = solve( partlySkinTiles( 50 ) );
    ASSERT_EQ( 0, half.qualifyingTiles );
    assertAnchorLeavesAlone( half, gymAnchor() );
    ASSERT_EQ( std::string( "low-neutral-coverage-skin" ), std::string( half.reason() ) );
}

// Dark skin is below the luma limit and still counts as visible, so 15 such tiles beside a court protect the clip.
TEST( LookAssistNeutralSurfaceWb, AnchorLeavesDarkSkinBesideACourtAlone )
{
    std::vector<float> buf = makeFrame( kOrangeCourt );
    fillTiles( buf, 0, 15, { 0.28f, 0.19f, 0.145f } );
    assertAnchorLeavesAlone( solve( buf ), gymAnchor() );
}

// A frame of 50000 x 8 pixels with one tile per pixel, and its transpose. Tile index times frame size passes INT_MAX there.
TEST( LookAssistNeutralSurfaceWb, WideGridMeasuresEveryTile )
{
    const NeutralWbResult wide = solveWithOnePaintedTile( 50000, 8, 50000, 8, 0, 0 );
    ASSERT_EQ( 400000, wide.totalTiles );
    ASSERT_EQ( 399999, wide.qualifyingTiles );
    ASSERT_TRUE( wide.applied );
    ASSERT_NEAR( gymAnchor().gainR, wide.gainR, 1e-5f );

    const NeutralWbResult tall = solveWithOnePaintedTile( 8, 50000, 8, 50000, 0, 0 );
    ASSERT_EQ( 400000, tall.totalTiles );
    ASSERT_EQ( 399999, tall.qualifyingTiles );
    ASSERT_TRUE( tall.applied );
    ASSERT_NEAR( gymAnchor().gainR, tall.gainR, 1e-5f );
}

// Generated sizes on both sides of INT_MAX (46340 squared is below it, 46341 squared is above). The painted tile is placed with
// unsigned 64 bit arithmetic, so exactly one tile is lost only when the solver finds the same bounds.
TEST( LookAssistNeutralSurfaceWb, TileBoundsMatchExactArithmetic )
{
    int solves = 0;
    for( const int side : { 46340, 46341, 50000, 65536 } )
    {
        for( const int tiles : { side, side / 2 + 1 } )
        {
            for( const int painted : { 0, tiles / 2, tiles - 1 } )
            {
                ASSERT_EQ( tiles * 8 - 1, solveWithOnePaintedTile( side, 8, tiles, 8, painted, 3 ).qualifyingTiles );
                ASSERT_EQ( tiles * 8 - 1, solveWithOnePaintedTile( 8, side, 8, tiles, 3, painted ).qualifyingTiles );
                solves += 2;
            }
        }
    }
    ASSERT_EQ( 48, solves );
}

// The size asks for more floats than a vector can hold, so making the conversion buffer would throw. Only one pixel exists, so
// the pixels are not read either.
TEST( LookAssistNeutralSurfaceWb, Rgb8ManualOverrideMakesNoBuffer )
{
    const uint8_t pixel[3] = { 143, 128, 110 };
    NeutralWbConfig manual;
    manual.manualOverride = true;
    const NeutralWbResult res = solveNeutralSurfaceWbRgb8( pixel, INT_MAX, INT_MAX, manual );
    ASSERT_TRUE( res.decision == NeutralWbDecision::PreservedManualOverride );
    ASSERT_FALSE( res.applied );
    ASSERT_EQ( 1.0f, res.gainR );
    ASSERT_EQ( 1.0f, res.gainG );
    ASSERT_EQ( 1.0f, res.gainB );
}

// A sample that is not finite is no measurement. It used to be clamped to 1 or 0 and then judged as a colour.
TEST( LookAssistNeutralSurfaceWb, SamplesThatAreNotFiniteAreNotMeasured )
{
    const float nan = std::numeric_limits<float>::quiet_NaN();
    const float inf = std::numeric_limits<float>::infinity();
    for( const float bad : { nan, inf, -inf } )
    {
        // one bad sample, in each channel, takes exactly its own tile out of the count
        for( size_t channel = 0; channel < 3u; ++channel )
        {
            std::vector<float> one = makeFrame( kConcrete );
            one[( static_cast<size_t>( 25 ) * kWidth + 57u ) * 3u + channel] = bad;
            ASSERT_EQ( kTotalTiles - 1, solve( one ).qualifyingTiles );
        }

        const NeutralWbResult own = solve( makeFrame( { bad, 0.5f, 0.8f } ) );
        assertAnchorLeavesAlone( own, gymAnchor() );
        ASSERT_EQ( std::string( "low-neutral-coverage-no-light-estimate" ), std::string( own.reason() ) );
    }
}

// The direct lock now shares its spread measure with the anchor path. Its numbers are the ones it had before.
TEST( LookAssistNeutralSurfaceWb, DirectLockKeepsItsNumbers )
{
    const NeutralWbResult gym = solve( gymFrame() );
    ASSERT_EQ( 48, gym.qualifyingTiles );
    ASSERT_NEAR( 0.0f, gym.illuminantSpread, 1e-6f );
    ASSERT_NEAR( 0.909524f, gym.gainR, 1e-5f );
    ASSERT_NEAR( 0.994667f, gym.gainG, 1e-5f );
    ASSERT_NEAR( 1.124031f, gym.gainB, 1e-5f );

    const NeutralWbResult mixed = solve( twoColours( 48, { 0.58f, 0.50f, 0.43f }, 48, { 0.43f, 0.50f, 0.58f } ) );
    ASSERT_TRUE( mixed.decision == NeutralWbDecision::PreservedMixedLighting );
    ASSERT_NEAR( 0.070242f, mixed.illuminantSpread, 1e-5f );
}

// ---- r6: the wall tiles are asked about the light by themselves, and half a clip of skin keeps its reason ----

namespace
{

const Rgb kWarmWall = { 0.58f, 0.50f, 0.43f };
const Rgb kCoolWall = { 0.43f, 0.50f, 0.58f };
const Rgb kGray = { 0.50f, 0.50f, 0.50f };

// Neutral tiles that are too textured to be wall: half of the pixels are dark gray, half are light gray.
std::vector<float> texturedGrayFrame()
{
    std::vector<float> buf = makeFrame( { 0.30f, 0.30f, 0.30f } );
    for( int y = 0; y < kHeight; ++y )
    {
        for( int x = y % 2; x < kWidth; x += 2 )
        {
            fillRect( buf, x, y, x + 1, y + 1, { 0.70f, 0.70f, 0.70f } );
        }
    }
    return buf;
}

// `count` tiles from tile `first` on whose first `skinPixels` pixels are skin and whose other pixels are `rest`.
void fillSkinTiles( std::vector<float> &buf, int first, int count, int skinPixels, const Rgb &rest, const Rgb &skin = kSkin )
{
    fillTiles( buf, first, count, rest );
    for( int tile = first; tile < first + count; ++tile )
    {
        const int x0 = ( tile % kTilesPerRow ) * kTileSize;
        const int y0 = ( tile / kTilesPerRow ) * kTileSize;
        for( int p = 0; p < skinPixels; ++p )
        {
            const int x = x0 + p % kTileSize;
            const int y = y0 + p / kTileSize;
            fillRect( buf, x, y, x + 1, y + 1, skin );
        }
    }
}

// The spread of n tiles of colour a and m tiles of colour b: the distance of their chromaticities times sqrt( p * ( 1 - p ) ).
double exactSpread( int n, const Rgb &a, int m, const Rgb &b )
{
    const double sa = double( a.r ) + a.g + a.b;
    const double sb = double( b.r ) + b.g + b.b;
    const double dr = a.r / sa - b.r / sb;
    const double db = a.b / sa - b.b / sb;
    const double p = double( n ) / ( n + m );
    return std::sqrt( ( dr * dr + db * db ) * p * ( 1.0 - p ) );
}

} // namespace

// Seven warm and seven cool wall tiles in a frame of textured gray. The gray tiles thin the spread of the whole frame out, but
// the walls still show two lights, whether the 15th tile is just under, exactly at or just over half skin.
TEST( LookAssistNeutralSurfaceWb, WallsInTwoLightsAreNotThinnedOutByTexturedTiles )
{
    for( const int skinPixels : { 49, 50, 51 } )
    {
        std::vector<float> buf = texturedGrayFrame();
        fillTiles( buf, 0, 7, kWarmWall );
        fillTiles( buf, 7, 7, kCoolWall );
        fillSkinTiles( buf, 14, 1, skinPixels, kGray );
        const NeutralWbResult own = solve( buf );
        ASSERT_EQ( skinPixels < 50 ? 15 : 14, own.qualifyingTiles );
        assertAnchorLeavesAlone( own, gymAnchor() );
        ASSERT_EQ( std::string( skinPixels < 50 ? "mixed-lighting" : "low-neutral-coverage-mixed-light" ),
                   std::string( own.reason() ) );
        ASSERT_TRUE( own.illuminantSpread > NeutralWbConfig().maxSpread );
    }
}

// The same for one light outside the limits: 14 blue-hour wall tiles are below the share that is judged per tile.
TEST( LookAssistNeutralSurfaceWb, WallsInBlueHourLightAreNotThinnedOutByTexturedTiles )
{
    for( const int skinTiles : { 0, 1 } )
    {
        std::vector<float> buf = texturedGrayFrame();
        fillTiles( buf, 0, 14, { 0.42f, 0.50f, 0.58f } );
        fillSkinTiles( buf, 14, skinTiles, 50, kGray );
        const NeutralWbResult own = solve( buf );
        ASSERT_EQ( 14, own.qualifyingTiles );
        assertAnchorLeavesAlone( own, gymAnchor() );
        ASSERT_EQ( std::string( "low-neutral-coverage-creative-light" ), std::string( own.reason() ) );
        ASSERT_TRUE( own.estimatedKelvin > NeutralWbConfig().maxEstimatedKelvin );
    }
}

// Tiles of exactly half skin are no wall, but what lies beside the skin still tells about the light. 15 wall tiles agree here,
// and the tiles with skin show a second light, or most of them one outside the limits.
// r7 changed the colours of both frames: a second light has to show in the pixels beside the skin, and those have to look like
// wall. What the r6 frames give now is pinned in SkinInATileIsNoSecondLight and HalfSkinTilesThatFailAWallGateAreNotHeard.
TEST( LookAssistNeutralSurfaceWb, DirectLockHearsTheLightOfHalfSkinTiles )
{
    std::vector<float> twoLights = makeFrame( kOrangeCourt );
    fillTiles( twoLights, 0, 15, { 0.55f, 0.55f, 0.39f } );
    ASSERT_TRUE( solve( twoLights ).applied );
    fillSkinTiles( twoLights, 15, 14, 50, { 0.485f, 0.41f, 0.56f } );
    const NeutralWbResult mixed = solve( twoLights );
    ASSERT_EQ( 15, mixed.qualifyingTiles );
    assertAnchorLeavesAlone( mixed, gymAnchor() );
    ASSERT_TRUE( mixed.decision == NeutralWbDecision::PreservedMixedLighting );

    std::vector<float> blueLight = makeFrame( kOrangeCourt );
    fillTiles( blueLight, 0, 15, { 0.47f, 0.50f, 0.54f } );
    fillSkinTiles( blueLight, 15, 20, 50, { 0.42f, 0.50f, 0.58f } );
    const NeutralWbResult blue = solve( blueLight );
    ASSERT_EQ( 15, blue.qualifyingTiles );
    assertAnchorLeavesAlone( blue, gymAnchor() );
    ASSERT_TRUE( blue.decision == NeutralWbDecision::PreservedCreativeIlluminant );
}

// The class of the defect, against a formula of its own: 1 to 20 wall tiles in every split of two lights, beside textured gray.
// When the walls disagree the clip is left alone. When they agree it is balanced, so the guard refuses nothing else.
TEST( LookAssistNeutralSurfaceWb, WallsAloneDecideAboutMixedLight )
{
    const SessionNeutralAnchor anchor = gymAnchor();
    const double limit = NeutralWbConfig().maxSpread;
    int refused = 0, balanced = 0;
    for( int walls = 1; walls <= 20; ++walls )
    {
        for( int warm = 0; warm <= walls; ++warm )
        {
            // Both are inside the limits, so only their difference counts.
            const Rgb a = { 0.55f, 0.55f, 0.39f };
            const Rgb b = { 0.485f, 0.41f, 0.56f };
            std::vector<float> buf = texturedGrayFrame();
            fillTiles( buf, 0, warm, a );
            fillTiles( buf, warm, walls - warm, b );
            const NeutralWbResult own = solve( buf );
            ASSERT_EQ( walls, own.qualifyingTiles );
            if( exactSpread( warm, a, walls - warm, b ) > limit )
            {
                assertAnchorLeavesAlone( own, anchor );
                ++refused;
            }
            else
            {
                ASSERT_TRUE( applySessionAnchorFallback( own, anchor ).applied );
                ++balanced;
            }
        }
    }
    ASSERT_EQ( 230, refused + balanced );
    ASSERT_TRUE( refused > 20 );
    ASSERT_TRUE( balanced > 20 );
}

// Half of what the clip shows is skin, so that is the reason, also when some of the other tiles show blue-hour light.
// One skin tile less, and the light is the reason.
TEST( LookAssistNeutralSurfaceWb, HalfAClipOfSkinKeepsTheSkinReason )
{
    for( const int blueTiles : { 14, 16 } )
    {
        std::vector<float> buf = makeFrame( kOrangeCourt );
        fillTiles( buf, 0, 48, kSkin );
        fillTiles( buf, 48, blueTiles, kBlueHourWindow );
        const NeutralWbResult own = solve( buf );
        assertAnchorLeavesAlone( own, gymAnchor() );
        ASSERT_EQ( std::string( "low-neutral-coverage-skin" ), std::string( own.reason() ) );
    }
    std::vector<float> below = makeFrame( kOrangeCourt );
    fillTiles( below, 0, 47, kSkin );
    fillTiles( below, 47, 16, kBlueHourWindow );
    ASSERT_EQ( std::string( "low-neutral-coverage-creative-light" ), std::string( solve( below ).reason() ) );
}

// ---- r7: a tile of exactly half skin shows the light by its other pixels only, and never thins out the wall tiles ----

namespace
{

// Two wall colours that are each inside the limits. In about equal numbers they are mixed light.
const Rgb kLimeWall = { 0.55f, 0.55f, 0.39f };
const Rgb kLilacWall = { 0.485f, 0.41f, 0.56f };
const Rgb kBlueHourWall = { 0.42f, 0.50f, 0.58f };
const Rgb kPaleWall = { 0.51f, 0.46f, 0.585f };
const Rgb kOliveSkin = { 0.66f, 0.465f, 0.244f };

// Everything that decides about the picture is the same, down to the last bit of the gains.
void assertSameOutcome( const NeutralWbResult &expected, const NeutralWbResult &got )
{
    ASSERT_TRUE( expected.decision == got.decision );
    ASSERT_EQ( std::string( expected.reason() ), std::string( got.reason() ) );
    ASSERT_EQ( expected.qualifyingTiles, got.qualifyingTiles );
    ASSERT_EQ( expected.gainR, got.gainR );
    ASSERT_EQ( expected.gainG, got.gainG );
    ASSERT_EQ( expected.gainB, got.gainB );
}

} // namespace

// The walls show two lights. The mean of the added tiles, skin included, lies between the two and used to pull the spread of all
// of them together under the limit.
TEST( LookAssistNeutralSurfaceWb, HalfSkinTilesDoNotHideWallsInTwoLights )
{
    const Rgb besideSkin = { 0.28f, 0.46f, 0.57f };

    std::vector<float> direct = makeFrame( kOrangeCourt );
    fillTiles( direct, 0, 7, kLimeWall );
    fillTiles( direct, 7, 8, kLilacWall );
    fillSkinTiles( direct, 15, 25, 50, besideSkin );
    const NeutralWbResult own = solve( direct );
    ASSERT_EQ( 15, own.qualifyingTiles );
    assertAnchorLeavesAlone( own, gymAnchor() );
    ASSERT_TRUE( own.decision == NeutralWbDecision::PreservedMixedLighting );
    ASSERT_NEAR( exactSpread( 7, kLimeWall, 8, kLilacWall ), own.illuminantSpread, 1e-5 );

    std::vector<float> low = texturedGrayFrame();
    fillTiles( low, 0, 7, kLimeWall );
    fillTiles( low, 7, 7, kLilacWall );
    fillSkinTiles( low, 14, 12, 50, besideSkin );
    const NeutralWbResult few = solve( low );
    ASSERT_EQ( 14, few.qualifyingTiles );
    assertAnchorLeavesAlone( few, gymAnchor() );
    ASSERT_EQ( std::string( "low-neutral-coverage-mixed-light" ), std::string( few.reason() ) );
    ASSERT_NEAR( exactSpread( 7, kLimeWall, 7, kLilacWall ), few.illuminantSpread, 1e-5 );
}

// One light only: the pixels beside the skin have the colour of the wall. The skin itself is no second light.
TEST( LookAssistNeutralSurfaceWb, SkinInATileIsNoSecondLight )
{
    std::vector<float> direct = makeFrame( kOrangeCourt );
    fillTiles( direct, 0, 20, kPaleWall );
    const NeutralWbResult wallOnly = solve( direct );
    ASSERT_TRUE( wallOnly.decision == NeutralWbDecision::AppliedNeutralSurfaceLock );
    fillSkinTiles( direct, 20, 20, 50, kPaleWall, kOliveSkin );
    assertSameOutcome( wallOnly, solve( direct ) );
    ASSERT_NEAR( 1.013072f, wallOnly.gainR, 1e-5f );
    ASSERT_NEAR( 1.100000f, wallOnly.gainG, 1e-5f );
    ASSERT_NEAR( 0.908832f, wallOnly.gainB, 1e-5f );

    for( const std::vector<float> &rest : { texturedGrayFrame(), makeFrame( kOrangeCourt ) } )
    {
        std::vector<float> low = rest;
        fillTiles( low, 0, 12, kPaleWall );
        fillSkinTiles( low, 12, 12, 50, kPaleWall, kOliveSkin );
        const NeutralWbResult own = solve( low );
        ASSERT_EQ( 12, own.qualifyingTiles );
        assertTakesAnchor( own, gymAnchor() );
    }

    // Two walls that differ, but by less than the limit. Only the skin made them mixed light in r6.
    std::vector<float> similar = makeFrame( kOrangeCourt );
    fillTiles( similar, 0, 15, { 0.47f, 0.50f, 0.54f } );
    const NeutralWbResult firstWallOnly = solve( similar );
    fillSkinTiles( similar, 15, 14, 50, { 0.55f, 0.52f, 0.47f } );
    ASSERT_TRUE( firstWallOnly.decision == NeutralWbDecision::AppliedNeutralSurfaceLock );
    assertSameOutcome( firstWallOnly, solve( similar ) );
}

// The class of the first defect: whatever lies beside the skin, no number of such tiles turns a frame that is refused for the
// light of its walls into a lock or an anchor.
TEST( LookAssistNeutralSurfaceWb, HalfSkinTilesNeverRescueARefusedWall )
{
    const Rgb pairs[][2] = { { kLimeWall, kLilacWall }, { kWarmWall, kCoolWall }, { kBlueHourWall, kConcrete } };
    const Rgb besideSkin[] = { kGray, kConcrete, { 0.28f, 0.46f, 0.57f } };
    const SessionNeutralAnchor anchor = gymAnchor();
    int refusedWalls = 0, frames = 0;
    for( const std::vector<float> &rest : { texturedGrayFrame(), makeFrame( kOrangeCourt ) } )
    {
        for( const Rgb( &pair )[2] : pairs )
        {
            for( const int walls : { 2, 6, 14, 15, 20 } )
            {
                for( int first = 0; first <= walls; ++first )
                {
                    std::vector<float> wallOnly = rest;
                    fillTiles( wallOnly, 0, first, pair[0] );
                    fillTiles( wallOnly, first, walls - first, pair[1] );
                    if( applySessionAnchorFallback( solve( wallOnly ), anchor ).applied )
                    {
                        continue;
                    }
                    ++refusedWalls;
                    for( const Rgb &colour : besideSkin )
                    {
                        for( const int count : { 1, 12, 14, 25, 40 } )
                        {
                            std::vector<float> buf = wallOnly;
                            fillSkinTiles( buf, walls, count, 50, colour );
                            assertAnchorLeavesAlone( solve( buf ), anchor );
                            ++frames;
                        }
                    }
                }
            }
        }
    }
    ASSERT_TRUE( refusedWalls > 100 );
    ASSERT_EQ( refusedWalls * 15, frames );
}

// The class of the second defect: half-skin tiles on the very same wall change neither the decision, nor the reason, nor the
// gains, as long as there is too little skin to be a reason of its own (under half of the frame, or under 15% beside too little wall).
TEST( LookAssistNeutralSurfaceWb, HalfSkinTilesOnTheSameWallChangeNothing )
{
    const Rgb skins[] = { kSkin, kOliveSkin, { 0.86f, 0.66f, 0.55f }, { 0.55f, 0.38f, 0.29f } };
    const SessionNeutralAnchor anchor = gymAnchor();
    int colours = 0, balanced = 0, refused = 0;
    for( const Rgb &skin : skins )
    {
        ASSERT_TRUE( detail::isLikelySkinYCbCr( skin.r, skin.g, skin.b ) );
    }
    for( int red = 40; red <= 60; red += 4 )
    {
        for( int blue = 40; blue <= 60; blue += 4 )
        {
            const Rgb wall = { red / 100.0f, 0.50f, blue / 100.0f };
            if( solve( makeFrame( wall ) ).qualifyingTiles != kTotalTiles )
            {
                continue; // too colourful to be wall
            }
            ++colours;
            for( const std::vector<float> &rest : { texturedGrayFrame(), makeFrame( kOrangeCourt ) } )
            {
                for( const int walls : { 1, 8, 14, 15, 20, 40 } )
                {
                    std::vector<float> wallOnly = rest;
                    fillTiles( wallOnly, 0, walls, wall );
                    const NeutralWbResult own = solve( wallOnly );
                    ASSERT_EQ( walls, own.qualifyingTiles );
                    const NeutralWbResult expected = applySessionAnchorFallback( own, anchor );
                    ++( expected.applied ? balanced : refused );
                    for( const int count : { 1, 14, 40 } )
                    {
                        if( count > 14 && walls < 15 )
                        {
                            continue;
                        }
                        for( const Rgb &skin : skins )
                        {
                            std::vector<float> buf = wallOnly;
                            fillSkinTiles( buf, walls, count, 50, wall, skin );
                            assertSameOutcome( expected, applySessionAnchorFallback( solve( buf ), anchor ) );
                        }
                    }
                }
            }
        }
    }
    ASSERT_TRUE( colours >= 20 );
    ASSERT_TRUE( balanced > 100 );
    ASSERT_TRUE( refused > 20 );
}

// What lies beside the skin has to pass the gates of a wall tile, or the tile says nothing. 15 wall tiles agree here, and the
// other tiles hold a bluer light that is refused only when the pixels beside the skin could be wall.
TEST( LookAssistNeutralSurfaceWb, HalfSkinTilesThatFailAWallGateAreNotHeard )
{
    std::vector<float> walls = makeFrame( kOrangeCourt );
    fillTiles( walls, 0, 15, { 0.47f, 0.50f, 0.54f } );
    const NeutralWbResult wallOnly = solve( walls );
    ASSERT_TRUE( wallOnly.decision == NeutralWbDecision::AppliedNeutralSurfaceLock );

    // too colourful, twice, and too dark
    for( const Rgb &colour : { Rgb{ 0.25f, 0.50f, 0.85f }, Rgb{ 0.10f, 0.23f, 0.84f }, Rgb{ 0.168f, 0.20f, 0.232f } } )
    {
        std::vector<float> buf = walls;
        fillSkinTiles( buf, 15, 20, 50, colour );
        assertSameOutcome( wallOnly, solve( buf ) );
    }

    // too textured: every second pixel of the last five rows is bright, the others are dark
    std::vector<float> textured = walls;
    fillSkinTiles( textured, 15, 20, 50, { 0.252f, 0.30f, 0.348f } );
    for( int tile = 15; tile < 35; ++tile )
    {
        for( int p = 51; p < 100; p += 2 )
        {
            const int x = ( tile % kTilesPerRow ) * kTileSize + p % kTileSize;
            const int y = ( tile / kTilesPerRow ) * kTileSize + p / kTileSize;
            fillRect( textured, x, y, x + 1, y + 1, { 0.567f, 0.675f, 0.783f } );
        }
    }
    assertSameOutcome( wallOnly, solve( textured ) );

    // the same hue as a wall
    fillSkinTiles( walls, 15, 20, 50, kBlueHourWall );
    const NeutralWbResult heard = solve( walls );
    assertAnchorLeavesAlone( heard, gymAnchor() );
    ASSERT_TRUE( heard.decision == NeutralWbDecision::PreservedCreativeIlluminant );
}

// ---- r9: tiles are compared by one measure, so skin in some of them is no second light ----

namespace
{

const Rgb kCandleSkin = { 0.70f, 0.42f, 0.20f };

struct Group
{
    int tiles;
    Rgb colour;
};

// The mean colour of a tile with `skinPixels` pixels of skin.
Rgb mixed( const Rgb &skin, int skinPixels, const Rgb &rest )
{
    const float s = skinPixels / 100.0f;
    return { s * skin.r + ( 1 - s ) * rest.r, s * skin.g + ( 1 - s ) * rest.g, s * skin.b + ( 1 - s ) * rest.b };
}

// The spread of any number of groups, in double precision and without the solver.
double groupSpread( const std::vector<Group> &groups )
{
    double n = 0, sr = 0, sb = 0, srr = 0, sbb = 0;
    for( const Group &g : groups )
    {
        const double s = double( g.colour.r ) + g.colour.g + g.colour.b;
        const double r = g.colour.r / s, b = g.colour.b / s;
        n += g.tiles;
        sr += g.tiles * r;
        sb += g.tiles * b;
        srr += g.tiles * r * r;
        sbb += g.tiles * b * b;
    }
    return n > 0 ? std::sqrt( std::max( 0.0, ( srr + sbb ) / n - ( sr * sr + sb * sb ) / ( n * n ) ) ) : 0.0;
}

} // namespace

// Every wall pixel of these frames has the same colour. Some wall tiles hold a little less than half skin, others exactly half.
TEST( LookAssistNeutralSurfaceWb, OneWallWithSkinInItsTilesIsOneLight )
{
    struct Lock
    {
        int skinPixels, walls, halfSkin;
        float r, g, b;
    };
    for( const Lock &c : { Lock{ 49, 20, 20, 0.869002f, 1.044119f, 1.134083f }, Lock{ 48, 20, 14, 0.871578f, 1.045283f, 1.127700f } } )
    {
        std::vector<float> buf = makeFrame( kOrangeCourt );
        fillSkinTiles( buf, 0, c.walls, c.skinPixels, kPaleWall, kOliveSkin );
        fillSkinTiles( buf, c.walls, c.halfSkin, 50, kPaleWall, kOliveSkin );
        const NeutralWbResult own = solve( buf );
        ASSERT_EQ( c.walls, own.qualifyingTiles );
        ASSERT_EQ( std::string( "neutral-surface-lock" ), std::string( own.reason() ) );
        ASSERT_NEAR( c.r, own.gainR, 1e-5f );
        ASSERT_NEAR( c.g, own.gainG, 1e-5f );
        ASSERT_NEAR( c.b, own.gainB, 1e-5f );
    }

    std::vector<float> low = makeFrame( kOrangeCourt );
    fillSkinTiles( low, 0, 12, 49, kPaleWall, kOliveSkin );
    fillSkinTiles( low, 12, 12, 50, kPaleWall, kOliveSkin );
    const NeutralWbResult few = solve( low );
    ASSERT_EQ( 12, few.qualifyingTiles );
    assertTakesAnchor( few, gymAnchor() );
}

// The low-coverage path compares all visible tiles, so the same has to hold for tiles that are no wall: just over half skin here.
TEST( LookAssistNeutralSurfaceWb, TilesJustOverHalfSkinAreNoSecondLight )
{
    std::vector<float> buf = makeFrame( kOrangeCourt );
    fillSkinTiles( buf, 0, 7, 50, kPaleWall, kOliveSkin );
    fillSkinTiles( buf, 7, 7, 51, kPaleWall, kOliveSkin );
    assertTakesAnchor( solve( buf ), gymAnchor() );
}

// Tiles that qualify with the skin in them, but whose other pixels alone fail a gate, are left out when half-skin tiles are
// heard. First wall in the shade, too dark without the skin: the full mean in its place would be a second light. Then a blue
// window beside skin, too colourful to be wall: its own pixels would be a second light that no wall shows.
TEST( LookAssistNeutralSurfaceWb, TilesThatFailAGateWithoutTheirSkinAreLeftOut )
{
    std::vector<float> window = makeFrame( kOrangeCourt );
    fillTiles( window, 0, 15, kGray );
    fillSkinTiles( window, 15, 10, 45, { 0.35f, 0.50f, 0.65f } );
    const NeutralWbResult besideWindow = solve( window );
    ASSERT_EQ( 25, besideWindow.qualifyingTiles );
    ASSERT_TRUE( besideWindow.applied );
    fillSkinTiles( window, 25, 1, 50, kGray );
    assertSameOutcome( besideWindow, solve( window ) );

    const Rgb shade = { 0.5f * kPaleWall.r, 0.5f * kPaleWall.g, 0.5f * kPaleWall.b };
    const Rgb skinInShade = { 0.65f * kOliveSkin.r, 0.65f * kOliveSkin.g, 0.65f * kOliveSkin.b };
    ASSERT_EQ( 0, solve( makeFrame( shade ) ).qualifyingTiles );

    std::vector<float> buf = makeFrame( kOrangeCourt );
    fillSkinTiles( buf, 0, 20, 44, shade, skinInShade );
    const NeutralWbResult wallOnly = solve( buf );
    ASSERT_EQ( 20, wallOnly.qualifyingTiles );
    ASSERT_TRUE( wallOnly.applied );
    ASSERT_TRUE( groupSpread( { { 20, mixed( skinInShade, 44, shade ) }, { 20, kPaleWall } } ) > NeutralWbConfig().maxSpread );
    fillSkinTiles( buf, 20, 20, 50, kPaleWall, kOliveSkin );
    assertSameOutcome( wallOnly, solve( buf ) );
}

// Two lights in a clip with too little wall. Without skin in any tile the first frame would lose one: candlelight on a wall reads
// as skin. The others are refused only because the tiles are also compared without their skin. In the last one, dark tiles that
// only the skin lifts into the luma range must not thin the two lights out.
TEST( LookAssistNeutralSurfaceWb, TwoLightsInAClipWithSkinStayRefused )
{
    std::vector<float> candle = texturedGrayFrame();
    fillSkinTiles( candle, 0, 41, 40, kConcrete, kCandlelight );
    fillSkinTiles( candle, 41, 1, 50, kConcrete );

    std::vector<float> limeAndLilac = texturedGrayFrame();
    fillSkinTiles( limeAndLilac, 0, 20, 34, kLimeWall, kOliveSkin );
    fillSkinTiles( limeAndLilac, 20, 14, 50, kLilacWall, kOliveSkin );

    std::vector<float> lilacAndLime = texturedGrayFrame();
    fillSkinTiles( lilacAndLime, 0, 20, 46, kLilacWall, kCandleSkin );
    fillSkinTiles( lilacAndLime, 20, 14, 50, kLimeWall, kCandleSkin );

    const Rgb skin = { 0.75f, 0.52f, 0.30f };
    std::vector<float> darkTiles = makeFrame( kOrangeCourt );
    fillSkinTiles( darkTiles, 0, 5, 40, { 0.60f, 0.70f, 0.40f }, skin );
    fillSkinTiles( darkTiles, 5, 10, 50, kLilacWall, skin );
    fillSkinTiles( darkTiles, 15, 32, 43, { 0.23f, 0.23f, 0.23f }, skin );

    for( const std::vector<float> &clip : { candle, limeAndLilac, lilacAndLime, darkTiles } )
    {
        const NeutralWbResult own = solve( clip );
        assertAnchorLeavesAlone( own, gymAnchor() );
        ASSERT_EQ( std::string( "low-neutral-coverage-mixed-light" ), std::string( own.reason() ) );
        ASSERT_TRUE( own.illuminantSpread > NeutralWbConfig().maxSpread );
    }
}

// A blue window that skin hides: whole, its tiles are as warm as the half-skin tiles whole. Without the skin the clip shows one
// light, but far outside the Kelvin limits, and no wall tile says so.
TEST( LookAssistNeutralSurfaceWb, BlueLightBehindSkinStaysRefused )
{
    std::vector<float> buf = makeFrame( kOrangeCourt );
    fillSkinTiles( buf, 0, 20, 49, { 0.22f, 0.28f, 0.32f }, kCandleSkin );
    fillSkinTiles( buf, 20, 14, 50, { 0.47f, 0.50f, 0.54f }, kCandleSkin );
    const NeutralWbResult own = solve( buf );
    ASSERT_EQ( 0, own.qualifyingTiles );
    assertAnchorLeavesAlone( own, gymAnchor() );
    ASSERT_EQ( std::string( "low-neutral-coverage-creative-light" ), std::string( own.reason() ) );
    ASSERT_TRUE( own.estimatedKelvin > NeutralWbConfig().maxEstimatedKelvin );
}

// Bright skin lifts whole tiles above the luma range, but their wall pixels are in it and show a second light: on the direct lock
// first, then in a clip with too little wall.
TEST( LookAssistNeutralSurfaceWb, WallBesideBrightSkinIsStillHeard )
{
    const Rgb brightSkin = { 1.0f, 0.86f, 0.75f }, warm = { 0.55f, 0.50f, 0.43f };
    std::vector<float> buf = makeFrame( kOrangeCourt );
    fillTiles( buf, 0, 15, warm );
    fillSkinTiles( buf, 15, 1, 50, warm, kCandleSkin );
    ASSERT_TRUE( solve( buf ).applied );
    fillSkinTiles( buf, 16, 20, 49, { 0.66f, 0.76f, 0.93f }, brightSkin );
    const NeutralWbResult own = solve( buf );
    ASSERT_EQ( 15, own.qualifyingTiles );
    ASSERT_EQ( std::string( "mixed-lighting" ), std::string( own.reason() ) );

    std::vector<float> low = makeFrame( kOrangeCourt );
    fillSkinTiles( low, 0, 10, 49, kPaleWall, kCandleSkin );
    fillSkinTiles( low, 10, 10, 50, kPaleWall, kCandleSkin );
    assertTakesAnchor( solve( low ), gymAnchor() );
    fillSkinTiles( low, 20, 20, 49, { 0.61f, 0.76f, 0.95f }, brightSkin );
    assertAnchorLeavesAlone( solve( low ), gymAnchor() );
}

// The class of the defect: one wall colour, every skin share from 0 to 50 pixels per tile, and a number of half-skin tiles.
// Enough wall for a lock: the half-skin tiles change nothing. Too little: mixed light only when the tiles also disagree with the
// skin in every one of them, which is the older rule and leaves the clip as it is.
TEST( LookAssistNeutralSurfaceWb, EverySkinShareOnOneWallIsOneLight )
{
    const Rgb walls[] = { kPaleWall, kConcrete, kGray, { 0.47f, 0.50f, 0.54f }, { 0.58f, 0.50f, 0.50f }, { 0.54f, 0.50f, 0.38f } };
    const double limit = NeutralWbConfig().maxSpread;
    int locks = 0, anchors = 0, olderRule = 0;
    for( const Rgb &wall : walls )
    {
        for( const Rgb &skin : { kSkin, kOliveSkin, kCandleSkin } )
        {
            ASSERT_TRUE( detail::isLikelySkinYCbCr( skin.r, skin.g, skin.b ) );
            for( const bool textured : { false, true } )
            {
                const std::vector<float> rest = textured ? texturedGrayFrame() : makeFrame( kOrangeCourt );
                for( int share = 0; share <= 50; ++share )
                {
                    for( const int count : { 20, 12 } )
                    {
                        std::vector<float> buf = rest;
                        fillSkinTiles( buf, 0, count, share, wall, skin );
                        const NeutralWbResult without = solve( buf );
                        for( const int halfSkin : { 1, 7, 12, 14 } )
                        {
                            fillSkinTiles( buf, count, halfSkin, 50, wall, skin );
                            const NeutralWbResult own = solve( buf );
                            if( without.applied )
                            {
                                assertSameOutcome( without, own );
                                ++locks;
                            }
                            else if( std::string( own.reason() ) == "low-neutral-coverage-mixed-light" )
                            {
                                const int grayTiles = textured ? kTotalTiles - count - halfSkin : 0;
                                ASSERT_TRUE( groupSpread( { { count, mixed( skin, share, wall ) },
                                                            { halfSkin, mixed( skin, 50, wall ) },
                                                            { grayTiles, kGray } } ) > limit - 1e-5 );
                                ++olderRule;
                            }
                            else
                            {
                                ASSERT_FALSE( own.decision == NeutralWbDecision::PreservedMixedLighting );
                                anchors += applySessionAnchorFallback( own, gymAnchor() ).applied ? 1 : 0;
                            }
                        }
                    }
                }
            }
        }
    }
    ASSERT_TRUE( locks > 1000 );
    ASSERT_TRUE( anchors > 1000 );
    ASSERT_TRUE( olderRule > 0 );
}

// The other side of it: two wall colours that are mixed light without any skin. With at least one half-skin tile the clip is left
// alone at every skin share. Without one, it is as before: left alone while the wall tiles differ enough with the skin in them.
TEST( LookAssistNeutralSurfaceWb, TwoWallsStayMixedLightAtEverySkinShare )
{
    struct Split
    {
        int a, b, halfA, halfB;
    };
    const Split splits[] = { { 10, 10, 7, 7 }, { 10, 10, 1, 0 }, { 10, 10, 0, 1 },  { 7, 7, 1, 1 },   { 6, 6, 3, 3 },
                             { 6, 6, 0, 1 },   { 4, 10, 6, 1 },  { 20, 0, 0, 14 }, { 0, 20, 14, 0 }, { 10, 10, 0, 0 } };
    const Rgb pairs[][2] = { { kLimeWall, kLilacWall }, { kWarmWall, kCoolWall } };
    const double limit = NeutralWbConfig().maxSpread + 1e-5;
    const SessionNeutralAnchor anchor = gymAnchor();
    int withHalfSkin = 0, withoutHalfSkin = 0;
    for( const Rgb( &pair )[2] : pairs )
    {
        for( const Split &s : splits )
        {
            ASSERT_TRUE( exactSpread( s.a + s.halfA, pair[0], s.b + s.halfB, pair[1] ) > limit );
            for( const Rgb &skin : { kSkin, kOliveSkin, kCandleSkin } )
            {
                for( int share = 0; share <= 50; ++share )
                {
                    const bool halfSkin = s.halfA + s.halfB > 0;
                    if( !halfSkin && exactSpread( s.a, mixed( skin, share, pair[0] ), s.b, mixed( skin, share, pair[1] ) ) <= limit )
                    {
                        continue;
                    }
                    for( const std::vector<float> &rest : { makeFrame( kOrangeCourt ), texturedGrayFrame() } )
                    {
                        std::vector<float> buf = rest;
                        fillSkinTiles( buf, 0, s.a, share, pair[0], skin );
                        fillSkinTiles( buf, s.a, s.b, share, pair[1], skin );
                        fillSkinTiles( buf, s.a + s.b, s.halfA, 50, pair[0], skin );
                        fillSkinTiles( buf, s.a + s.b + s.halfA, s.halfB, 50, pair[1], skin );
                        const NeutralWbResult own = solve( buf );
                        if( halfSkin || own.qualifyingTiles == s.a + s.b )
                        {
                            assertAnchorLeavesAlone( own, anchor );
                            ++( halfSkin ? withHalfSkin : withoutHalfSkin );
                        }
                    }
                }
            }
        }
    }
    ASSERT_EQ( 2 * 9 * 3 * 51 * 2, withHalfSkin );
    ASSERT_TRUE( withoutHalfSkin > 50 );
}
