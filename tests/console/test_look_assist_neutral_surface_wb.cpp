// LOOK-ASSIST-NEUTRAL-SURFACE-WB-1: the neutral-surface white balance solver and its session anchor.
//
// Every frame here is synthetic. The frames are 120x80, so each tile of the solver's 12x8 grid is a flat 10x10 block and a
// test can say exactly how many of the 96 tiles show what. The coverage limit is 15%: 15 tiles pass, 14 do not.
#include "../common/minitest.h"

#include "../../src/processing/LookAssistNeutralSurfaceWb.h"

#include <cmath>
#include <cstddef>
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
