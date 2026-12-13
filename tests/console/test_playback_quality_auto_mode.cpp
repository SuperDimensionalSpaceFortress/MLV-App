/* Phase 4E: GUI-grade Playback Quality dial — Auto-mode cadence sampler.
 *
 * Verifies the PlaybackQualityAutoSampler's adaptive logic:
 *   - Until 16 frames are recorded, the sampler optimistically picks HQ x4.
 *   - With cadences below frame budget, sampler stays at HQ x4 (steady).
 *   - With cadences above frame budget, Sharp/Smooth downgrades to Fast x4.
 *   - After warmup, Aggressive Dual ISO switches to HQ x8.
 *   - With cadences above frame budget, Aggressive non-DI switches to HQ x8.
 *   - With huge headroom and no validated capability, sampler holds HQ x4.
 *   - With huge headroom plus validated capability, sampler upgrades to HQ x2.
 *   - Sharp/Smooth Dual-ISO clips never get x2; they stay at x4 even with headroom.
 *   - reset() clears the window and re-enters optimistic warmup. */

#include "../common/minitest.h"
#include "../common/repo_paths.h"

#include <QFile>
#include <QString>
#include <QTextStream>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <string>
#include <vector>

#include "../../platform/qt/PlaybackQualityPolicy.h"

namespace
{

constexpr size_t kWin = PlaybackQualityAutoSampler::kSlidingWindow;

void feed_n( PlaybackQualityAutoSampler & s, double ms, size_t n )
{
    for ( size_t i = 0; i < n; ++i ) s.recordFrameMs( ms );
}

void expect_reason( const char * expected,
                    PlaybackQualityAutoDecisionReason actual )
{
    ASSERT_EQ( std::string( expected ),
               std::string( playbackQualityAutoDecisionReasonName( actual ) ) );
}

void set_aggressive_preview_env( const char * value )
{
#ifdef _WIN32
    static std::string env;
    env = std::string( "MLVAPP_PLAYBACK_AGGRESSIVE_PREVIEW=" ) + value;
    _putenv( env.c_str() );
#else
    setenv( "MLVAPP_PLAYBACK_AGGRESSIVE_PREVIEW", value, 1 );
#endif
}

void set_preview_mode_env( const char * value )
{
#ifdef _WIN32
    static std::string env;
    env = std::string( "MLVAPP_PLAYBACK_PREVIEW_MODE=" ) + value;
    _putenv( env.c_str() );
#else
    setenv( "MLVAPP_PLAYBACK_PREVIEW_MODE", value, 1 );
#endif
}

void clear_preview_mode_env()
{
#ifdef _WIN32
    _putenv( "MLVAPP_PLAYBACK_AGGRESSIVE_PREVIEW=" );
    _putenv( "MLVAPP_PLAYBACK_PREVIEW_MODE=" );
#else
    unsetenv( "MLVAPP_PLAYBACK_AGGRESSIVE_PREVIEW" );
    unsetenv( "MLVAPP_PLAYBACK_PREVIEW_MODE" );
#endif
}

} // namespace

TEST(PlaybackQualityModeOverride, ParsesNumbersAndNames)
{
    int mode = -1;
    ASSERT_TRUE( playbackQualityModeParseOverride( "0", &mode ) );
    ASSERT_EQ( static_cast<int>( PlaybackQualityMode::Fast ), mode );

    ASSERT_TRUE( playbackQualityModeParseOverride( "prioritize-smoothness", &mode ) );
    ASSERT_EQ( static_cast<int>( PlaybackQualityMode::Fast ), mode );

    ASSERT_TRUE( playbackQualityModeParseOverride( "HQ", &mode ) );
    ASSERT_EQ( static_cast<int>( PlaybackQualityMode::HighQuality ), mode );

    ASSERT_TRUE( playbackQualityModeParseOverride( "prioritize_quality", &mode ) );
    ASSERT_EQ( static_cast<int>( PlaybackQualityMode::HighQuality ), mode );

    ASSERT_TRUE( playbackQualityModeParseOverride( "auto", &mode ) );
    ASSERT_EQ( static_cast<int>( PlaybackQualityMode::Auto ), mode );

    ASSERT_TRUE( playbackQualityModeParseOverride( "phase3-fast", &mode ) );
    ASSERT_EQ( static_cast<int>( PlaybackQualityMode::Phase3Fast ), mode );

    ASSERT_TRUE( playbackQualityModeParseOverride( "phase3_hq", &mode ) );
    ASSERT_EQ( static_cast<int>( PlaybackQualityMode::Phase3HQ ), mode );
}

TEST(PlaybackQualityModeOverride, RejectsInvalidValues)
{
    int mode = 123;
    ASSERT_FALSE( playbackQualityModeParseOverride( "", &mode ) );
    ASSERT_EQ( 123, mode );

    ASSERT_FALSE( playbackQualityModeParseOverride( "turbo", &mode ) );
    ASSERT_EQ( 123, mode );

    ASSERT_FALSE( playbackQualityModeParseOverride( "8", &mode ) );
    ASSERT_EQ( 123, mode );
}

TEST(PlaybackPreviewModeOverride, ParsesCaseInsensitiveEnvNames)
{
    clear_preview_mode_env();
    ASSERT_EQ( -1, playbackPreviewAggressiveEnvOverride() );

    set_preview_mode_env( "Aggressive" );
    ASSERT_EQ( 1, playbackPreviewAggressiveEnvOverride() );

    set_preview_mode_env( "AGGRESSIVE-PERFORMANCE" );
    ASSERT_EQ( 1, playbackPreviewAggressiveEnvOverride() );

    set_preview_mode_env( "Sharp-Smooth" );
    ASSERT_EQ( 0, playbackPreviewAggressiveEnvOverride() );

    set_preview_mode_env( "ON" );
    ASSERT_EQ( 1, playbackPreviewAggressiveEnvOverride() );

    set_preview_mode_env( "Sharp" );
    set_aggressive_preview_env( "FAST" );
    ASSERT_EQ( 1, playbackPreviewAggressiveEnvOverride() );

    set_aggressive_preview_env( "Off" );
    ASSERT_EQ( 0, playbackPreviewAggressiveEnvOverride() );

    set_aggressive_preview_env( "not-valid" );
    ASSERT_EQ( 0, playbackPreviewAggressiveEnvOverride() );

    clear_preview_mode_env();
}

TEST(PlaybackQualityAutoTelemetry, ConvertsMillisecondsToFpsEquivalent)
{
    ASSERT_NEAR( 62.5, playbackQualityFpsEquivalentForFrameMs( 16.0 ), 0.001 );
    ASSERT_NEAR( 30.0, playbackQualityFpsEquivalentForFrameMs( 1000.0 / 30.0 ), 0.001 );
    ASSERT_NEAR( 0.0, playbackQualityFpsEquivalentForFrameMs( 0.0 ), 0.001 );
    ASSERT_NEAR( 0.0, playbackQualityFpsEquivalentForFrameMs( -5.0 ), 0.001 );
}

TEST(PlaybackQualityAutoSampler, OptimisticUntilWindowFull)
{
    PlaybackQualityAutoSampler s;
    /* No samples yet — should pick HQ x4. */
    auto d = s.decideNextSlot( 30, /*dualIsoActive*/false );
    ASSERT_EQ( 4, d.scaleFactor );
    ASSERT_TRUE( d.useHqMean23 );
    expect_reason( "warmup_hq", d.reason );
    ASSERT_FALSE( d.sharperHeadroomScaleAllowed );
    ASSERT_EQ( 0u, d.sampleCount );
    ASSERT_NEAR( 1000.0 / 30.0, d.frameBudgetMs, 0.001 );
    ASSERT_NEAR( 0.0, d.averageFrameMs, 0.001 );

    /* Even after 15 frames (one short of full window), still optimistic. */
    feed_n( s, 100.0, kWin - 1 ); /* 100 ms is way over budget for 30 fps */
    d = s.decideNextSlot( 30, false );
    ASSERT_EQ( 4, d.scaleFactor );
    ASSERT_TRUE( d.useHqMean23 );
    expect_reason( "warmup_hq", d.reason );
    ASSERT_EQ( kWin - 1, d.sampleCount );
}

TEST(PlaybackQualityAutoSampler, AggressiveDualIsoStartsAtHqx8)
{
    PlaybackQualityAutoSampler s;
    auto d = s.decideNextSlot( 30,
                               /*dualIsoActive*/true,
                               /*aggressivePreviewActive*/true );
    ASSERT_EQ( 8, d.scaleFactor );
    ASSERT_TRUE( d.useHqMean23 );
    expect_reason( "aggressive_dual_iso_deep_hq", d.reason );

    /* A partial warmup window should also stay in the deep early-reduced
     * preview instead of spending the first slot in the slower x4 state. */
    feed_n( s, 80.0, kWin - 1 );
    d = s.decideNextSlot( 30,
                          /*dualIsoActive*/true,
                          /*aggressivePreviewActive*/true );
    ASSERT_EQ( 8, d.scaleFactor );
    ASSERT_TRUE( d.useHqMean23 );
    expect_reason( "aggressive_dual_iso_deep_hq", d.reason );
    ASSERT_EQ( kWin - 1, d.sampleCount );
}

TEST(PlaybackQualityAutoSampler, DowngradesToFastOnCadenceMiss)
{
    PlaybackQualityAutoSampler s;
    /* 30 fps target = 33.33 ms budget. Feed 80 ms cadence (way over). */
    feed_n( s, 80.0, kWin );
    auto d = s.decideNextSlot( 30, /*dualIsoActive*/false );
    ASSERT_EQ( 4, d.scaleFactor );
    ASSERT_FALSE( d.useHqMean23 );
    expect_reason( "missed_target_fast", d.reason );
    ASSERT_EQ( kWin, d.sampleCount );
    ASSERT_NEAR( 80.0, d.averageFrameMs, 0.001 );

    /* Same logic at 24 fps target. */
    PlaybackQualityAutoSampler s24;
    feed_n( s24, 60.0, kWin );
    d = s24.decideNextSlot( 24, false );
    ASSERT_EQ( 4, d.scaleFactor );
    ASSERT_FALSE( d.useHqMean23 );
    expect_reason( "missed_target_fast", d.reason );
    ASSERT_NEAR( 1000.0 / 24.0, d.frameBudgetMs, 0.001 );
}

TEST(PlaybackQualityAutoSampler, AggressiveCadenceMissUsesHqx8)
{
    PlaybackQualityAutoSampler s;
    feed_n( s, 80.0, kWin );
    auto d = s.decideNextSlot( 30,
                               /*dualIsoActive*/true,
                               /*aggressivePreviewActive*/true );
    ASSERT_EQ( 8, d.scaleFactor );
    ASSERT_TRUE( d.useHqMean23 );

    PlaybackQualityAutoSampler nonDi;
    feed_n( nonDi, 80.0, kWin );
    d = nonDi.decideNextSlot( 30,
                              /*dualIsoActive*/false,
                              /*aggressivePreviewActive*/true );
    ASSERT_EQ( 8, d.scaleFactor );
    ASSERT_TRUE( d.useHqMean23 );
    expect_reason( "missed_target_aggressive_deep_hq", d.reason );
}

TEST(PlaybackQualityAutoSampler, AggressiveDualIsoUsesHqx8AfterWarmup)
{
    PlaybackQualityAutoSampler s;
    /* 24 fps target = 41.67 ms. This is meeting target, but Aggressive
     * Dual ISO still chooses the deeper early-reduced preview after warmup. */
    feed_n( s, 35.0, kWin );
    auto d = s.decideNextSlot( 24,
                               /*dualIsoActive*/true,
                               /*aggressivePreviewActive*/true );
    ASSERT_EQ( 8, d.scaleFactor );
    ASSERT_TRUE( d.useHqMean23 );

    PlaybackQualityAutoSampler nonDi;
    feed_n( nonDi, 35.0, kWin );
    d = nonDi.decideNextSlot( 24,
                              /*dualIsoActive*/false,
                              /*aggressivePreviewActive*/true );
    ASSERT_EQ( 4, d.scaleFactor );
    ASSERT_TRUE( d.useHqMean23 );
    expect_reason( "steady_hq", d.reason );
}

TEST(PlaybackQualityAutoSampler, StaysAtHqx4WhenMeetingTarget)
{
    PlaybackQualityAutoSampler s;
    /* 30 fps target = 33.33 ms; feed exactly at budget — within tolerance. */
    feed_n( s, 33.0, kWin );
    auto d = s.decideNextSlot( 30, /*dualIsoActive*/false );
    ASSERT_EQ( 4, d.scaleFactor );
    ASSERT_TRUE( d.useHqMean23 );
    expect_reason( "steady_hq", d.reason );

    /* Slightly over budget but within +10% tolerance — also stay at HQ x4. */
    PlaybackQualityAutoSampler s2;
    feed_n( s2, 36.0, kWin ); /* 36 ms vs 33.33 ms budget = +8% */
    d = s2.decideNextSlot( 30, false );
    ASSERT_EQ( 4, d.scaleFactor );
    ASSERT_TRUE( d.useHqMean23 );
    expect_reason( "steady_hq", d.reason );
}

TEST(PlaybackQualityAutoSampler, UpgradesToHqx2OnNonDIWithHeadroom)
{
    PlaybackQualityAutoSampler s;
    /* 30 fps target = 33.33 ms; feed 15 ms (way under budget). */
    feed_n( s, 15.0, kWin );
    auto d = s.decideNextSlot( 30,
                               /*dualIsoActive*/false,
                               /*aggressivePreviewActive*/false,
                               /*sharperHeadroomScaleAllowed*/true );
    ASSERT_EQ( 2, d.scaleFactor );
    ASSERT_TRUE( d.useHqMean23 );
    expect_reason( "headroom_non_dual_iso_sharper_hq", d.reason );
    ASSERT_TRUE( d.sharperHeadroomScaleAllowed );
}

TEST(PlaybackQualityAutoSampler, HoldsHqx4UntilHeadroomCapabilityIsValidated)
{
    PlaybackQualityAutoSampler s;
    feed_n( s, 15.0, kWin );
    auto d = s.decideNextSlot( 30, /*dualIsoActive*/false );
    ASSERT_EQ( 4, d.scaleFactor );
    ASSERT_TRUE( d.useHqMean23 );
    expect_reason( "headroom_waiting_for_validated_capability", d.reason );
    ASSERT_FALSE( d.sharperHeadroomScaleAllowed );
}

TEST(PlaybackQualityAutoCapabilityTracker, LatchesOnlyAfterValidatedNoReadback)
{
    PlaybackQualityAutoCapabilityTracker tracker;
    ASSERT_FALSE( tracker.validatedNoReadbackObserved() );
    ASSERT_FALSE( tracker.sharperHeadroomScaleAllowed() );
    ASSERT_FALSE( tracker.lastObservationDemotedCapability() );

    ASSERT_FALSE( tracker.notePresentedPipeline( false ) );
    ASSERT_FALSE( tracker.validatedNoReadbackObserved() );
    ASSERT_FALSE( tracker.sharperHeadroomScaleAllowed() );
    ASSERT_FALSE( tracker.lastObservationDemotedCapability() );

    ASSERT_FALSE( tracker.notePresentedPipeline( false,
                                                 /*gpuTextureNoReadbackCandidate*/true ) );
    ASSERT_FALSE( tracker.validatedNoReadbackObserved() );
    ASSERT_FALSE( tracker.lastObservationDemotedCapability() );

    ASSERT_TRUE( tracker.notePresentedPipeline( true ) );
    ASSERT_TRUE( tracker.validatedNoReadbackObserved() );
    ASSERT_TRUE( tracker.sharperHeadroomScaleAllowed() );
    ASSERT_FALSE( tracker.lastObservationDemotedCapability() );

    ASSERT_TRUE( tracker.notePresentedPipeline( false ) );
    ASSERT_TRUE( tracker.validatedNoReadbackObserved() );
    ASSERT_FALSE( tracker.lastObservationDemotedCapability() );

    PlaybackQualityAutoSampler s;
    feed_n( s, 15.0, kWin );
    auto d = s.decideNextSlot( 30,
                               /*dualIsoActive*/false,
                               /*aggressivePreviewActive*/false,
                               tracker.sharperHeadroomScaleAllowed() );
    ASSERT_EQ( 2, d.scaleFactor );
    ASSERT_TRUE( d.useHqMean23 );
    expect_reason( "headroom_non_dual_iso_sharper_hq", d.reason );

    ASSERT_FALSE( tracker.notePresentedPipeline(
        false, /*gpuTextureNoReadbackCandidate*/true ) );
    ASSERT_FALSE( tracker.validatedNoReadbackObserved() );
    ASSERT_FALSE( tracker.sharperHeadroomScaleAllowed() );
    ASSERT_TRUE( tracker.lastObservationDemotedCapability() );

    ASSERT_TRUE( tracker.notePresentedPipeline( true,
                                                /*gpuTextureNoReadbackCandidate*/true ) );
    ASSERT_TRUE( tracker.validatedNoReadbackObserved() );
    ASSERT_TRUE( tracker.sharperHeadroomScaleAllowed() );
    ASSERT_FALSE( tracker.lastObservationDemotedCapability() );

    tracker.reset();
    ASSERT_FALSE( tracker.validatedNoReadbackObserved() );
    ASSERT_FALSE( tracker.sharperHeadroomScaleAllowed() );
    ASSERT_FALSE( tracker.lastObservationDemotedCapability() );
}

TEST(PlaybackQualityAutoCapabilityTracker, ResetClearsRunScopedProof)
{
    PlaybackQualityAutoCapabilityTracker tracker;
    ASSERT_TRUE( tracker.notePresentedPipeline( true,
                                                /*gpuTextureNoReadbackCandidate*/true ) );
    ASSERT_TRUE( tracker.validatedNoReadbackObserved() );
    ASSERT_TRUE( tracker.sharperHeadroomScaleAllowed() );

    ASSERT_FALSE( tracker.notePresentedPipeline(
        false, /*gpuTextureNoReadbackCandidate*/true ) );
    ASSERT_TRUE( tracker.lastObservationDemotedCapability() );

    tracker.reset();
    ASSERT_FALSE( tracker.validatedNoReadbackObserved() );
    ASSERT_FALSE( tracker.sharperHeadroomScaleAllowed() );
    ASSERT_FALSE( tracker.lastObservationDemotedCapability() );
}

TEST(PlaybackQualityAutoCapabilityTracker, DualIsoObservationDoesNotAllowNonDualIsoHeadroom)
{
    PlaybackQualityAutoCapabilityTracker tracker;
    ASSERT_TRUE( tracker.notePresentedPipeline(
        true,
        /*gpuTextureNoReadbackCandidate*/true,
        /*dualIsoActive*/true ) );
    ASSERT_TRUE( tracker.validatedNoReadbackObserved() );
    ASSERT_FALSE( tracker.sharperHeadroomScaleAllowed() );

    PlaybackQualityAutoSampler s;
    feed_n( s, 15.0, kWin );
    auto d = s.decideNextSlot( 30,
                               /*dualIsoActive*/false,
                               /*aggressivePreviewActive*/false,
                               tracker.sharperHeadroomScaleAllowed() );
    ASSERT_EQ( 4, d.scaleFactor );
    ASSERT_TRUE( d.useHqMean23 );
    expect_reason( "headroom_waiting_for_validated_capability", d.reason );

    ASSERT_TRUE( tracker.notePresentedPipeline(
        true,
        /*gpuTextureNoReadbackCandidate*/true,
        /*dualIsoActive*/false ) );
    ASSERT_TRUE( tracker.sharperHeadroomScaleAllowed() );
}

TEST(PlaybackQualityAutoSampler, DualIsoNeverDowngradesToHqx2)
{
    PlaybackQualityAutoSampler s;
    /* Same headroom as the previous test, but dual ISO active. */
    feed_n( s, 15.0, kWin );
    auto d = s.decideNextSlot( 30, /*dualIsoActive*/true );
    ASSERT_EQ( 4, d.scaleFactor );
    ASSERT_TRUE( d.useHqMean23 );
    expect_reason( "steady_hq", d.reason );
}

TEST(PlaybackQualityAutoSampler, EdgeCaseExactlyAtTarget)
{
    PlaybackQualityAutoSampler s;
    /* Exactly at budget should stay at HQ x4 (within +10% tolerance,
     * not enough headroom for x2 upgrade which needs <65% of budget). */
    const double budgetMs = 1000.0 / 30.0;
    feed_n( s, budgetMs, kWin );
    auto d = s.decideNextSlot( 30, false );
    ASSERT_EQ( 4, d.scaleFactor );
    ASSERT_TRUE( d.useHqMean23 );
}

TEST(PlaybackQualityAutoSampler, ResetReturnsToOptimisticWarmup)
{
    PlaybackQualityAutoSampler s;
    feed_n( s, 80.0, kWin );
    auto d = s.decideNextSlot( 30, false );
    ASSERT_EQ( 4, d.scaleFactor ); /* downgraded */
    ASSERT_FALSE( d.useHqMean23 );

    s.reset();
    d = s.decideNextSlot( 30, false );
    ASSERT_EQ( 4, d.scaleFactor ); /* optimistic again */
    ASSERT_TRUE( d.useHqMean23 );
    expect_reason( "warmup_hq", d.reason );
    ASSERT_EQ( 0u, d.sampleCount );
}

TEST(PlaybackQualityAutoSampler, SlidingWindowEvictsOldSamples)
{
    PlaybackQualityAutoSampler s;
    /* Fill with 80 ms (over budget) ... */
    feed_n( s, 80.0, kWin );
    auto d = s.decideNextSlot( 30, false );
    ASSERT_EQ( 4, d.scaleFactor );
    ASSERT_FALSE( d.useHqMean23 );

    /* ... then feed 16 fast frames; the slow ones should be fully evicted. */
    feed_n( s, 15.0, kWin );
    d = s.decideNextSlot( 30,
                          /*dualIsoActive*/false,
                          /*aggressivePreviewActive*/false,
                          /*sharperHeadroomScaleAllowed*/true );
    ASSERT_EQ( 2, d.scaleFactor ); /* upgrade to HQ x2 */
    ASSERT_TRUE( d.useHqMean23 );
    expect_reason( "headroom_non_dual_iso_sharper_hq", d.reason );
}

TEST(PlaybackQualityAutoSampler, IgnoresNonPositiveFrameMs)
{
    PlaybackQualityAutoSampler s;
    /* Inject zero/negative samples — should be ignored. */
    s.recordFrameMs( 0.0 );
    s.recordFrameMs( -1.0 );
    feed_n( s, 80.0, kWin ); /* still triggers the over-budget downgrade */
    auto d = s.decideNextSlot( 30, false );
    ASSERT_EQ( 4, d.scaleFactor );
    ASSERT_FALSE( d.useHqMean23 );
}

TEST(PlaybackQualityAutoSampler, CpuAutoScaleStepsDownOnWeakCpuAndUpOnFastCpu)
{
    PlaybackQualityCpuAutoScaleController ctrl;
    ctrl.reset();
    const double budgetMs = 1000.0 / 24.0; /* 41.67 ms */
    int scale = 1;

    /* 4 warmup frames even if slow do not trigger downgrade. */
    for ( int i = 0; i < 4; ++i )
        scale = ctrl.recordFrameAndDecide( scale, 60.0, 60.0, budgetMs );
    ASSERT_EQ( 1, scale );

    /* 10 over-budget frames step down 1 -> 2 -> 4 -> 8. */
    for ( int i = 0; i < 10; ++i )
        scale = ctrl.recordFrameAndDecide( scale, 50.0, 50.0, budgetMs );
    ASSERT_EQ( 2, scale );

    for ( int i = 0; i < 4 + 10; ++i )
        scale = ctrl.recordFrameAndDecide( scale, 50.0, 50.0, budgetMs );
    ASSERT_EQ( 4, scale );

    for ( int i = 0; i < 4 + 10; ++i )
        scale = ctrl.recordFrameAndDecide( scale, 50.0, 50.0, budgetMs );
    ASSERT_EQ( 8, scale );
    /* r1 (A2 / Dot b / G10-G11): transient downgrades that were not failed upgrades leave the floor open. */
    ASSERT_EQ( 1, ctrl.minAllowedScale() );

    /* In the SAME session (no reset), once the cooldown has passed and headroom is sustained, it recovers
     * 8 -> 4 -> 2 -> 1. */
    std::vector<int> steps;
    for ( int i = 0; i < 4 + 48 + 3 * ( 4 + 24 ); ++i )
    {
        const int prev = scale;
        scale = ctrl.recordFrameAndDecide( scale, 10.0, 41.7, budgetMs );
        if ( scale != prev ) steps.push_back( scale );
    }
    ASSERT_EQ( 3u, steps.size() );
    ASSERT_EQ( 4, steps[0] );
    ASSERT_EQ( 2, steps[1] );
    ASSERT_EQ( 1, steps[2] );

    /* On a fresh fast/future CPU play starting at 8 (no failed rungs, no cooldown), it upgrades 8 -> 4 -> 2 -> 1. */
    ctrl.reset();
    scale = 8;
    for ( int i = 0; i < 4 + 24; ++i )
        scale = ctrl.recordFrameAndDecide( scale, 10.0, 41.7, budgetMs );
    ASSERT_EQ( 4, scale );

    for ( int i = 0; i < 4 + 24; ++i )
        scale = ctrl.recordFrameAndDecide( scale, 10.0, 41.7, budgetMs );
    ASSERT_EQ( 2, scale );

    for ( int i = 0; i < 4 + 24; ++i )
        scale = ctrl.recordFrameAndDecide( scale, 10.0, 41.7, budgetMs );
    ASSERT_EQ( 1, scale );
}

TEST(PlaybackQualityAutoSampler, CpuAutoScaleLocksMinAllowedScaleAfterFailedUpgrade)
{
    PlaybackQualityCpuAutoScaleController ctrl;
    ctrl.reset();
    const double budgetMs = 1000.0 / 24.0;
    int scale = 2;

    /* Upgrade 2 -> 1 after warmup + 24 fast frames. */
    for ( int i = 0; i < 4 + 24; ++i )
        scale = ctrl.recordFrameAndDecide( scale, 10.0, 41.7, budgetMs );
    ASSERT_EQ( 1, scale );

    /* Upgraded rung (1) misses target -> steps back to 2 and pins minAllowedScale = 2. */
    for ( int i = 0; i < 4 + 10; ++i )
        scale = ctrl.recordFrameAndDecide( scale, 55.0, 55.0, budgetMs );
    ASSERT_EQ( 2, scale );
    ASSERT_EQ( 2, ctrl.minAllowedScale() );

    /* Even if work drops again, it stays at 2 for the rest of the session (no oscillation). */
    for ( int i = 0; i < 120; ++i )
        scale = ctrl.recordFrameAndDecide( scale, 10.0, 41.7, budgetMs );
    ASSERT_EQ( 2, scale );
}

/* CPU-AUTO-RESOLUTION-CADENCE-1 r1 (adversary A2, Dot blocker b, Grok G10/G11): a transient overload that was
 * not a failed upgrade must not pin the floor; the controller recovers to the prior rung in the same session,
 * and never inside the upgrade cooldown (the anti-oscillation hysteresis window). No reset() between phases. */
TEST(PlaybackQualityAutoSampler, CpuAutoScaleR1A2TransientDowngradeRecoversInSameSession)
{
    PlaybackQualityCpuAutoScaleController ctrl;
    ctrl.reset();
    const double budgetMs = 1000.0 / 24.0;
    int scale = 2;
    for ( int i = 0; i < 14; ++i )
        scale = ctrl.recordFrameAndDecide( scale, 50.0, 50.0, budgetMs );
    ASSERT_EQ( 4, scale );
    ASSERT_EQ( 1, ctrl.minAllowedScale() );
    int recoveredAt = -1;
    for ( int i = 0; i < 120; ++i )
    {
        const int prev = scale;
        scale = ctrl.recordFrameAndDecide( scale, 10.0, 1000.0 / 24.0, budgetMs );
        if ( prev == 4 && scale == 2 && recoveredAt < 0 ) recoveredAt = i;
    }
    ASSERT_TRUE( recoveredAt >= 0 );
    ASSERT_TRUE( recoveredAt >= PlaybackQualityCpuAutoScaleController::kUpgradeCooldownFrames );
    ASSERT_TRUE( scale <= 2 );
    ASSERT_EQ( 1, ctrl.minAllowedScale() );
}

/* r1 (Grok G11 adversarial row): alternating heavy and light segments never oscillate faster than the cooldown,
 * never pin the floor permanently, and every light segment recovers to Full. */
TEST(PlaybackQualityAutoSampler, CpuAutoScaleR1AlternatingLoadNoFastOscillationNoPermanentPin)
{
    PlaybackQualityCpuAutoScaleController ctrl;
    ctrl.reset();
    const double budgetMs = 1000.0 / 24.0;
    int scale = 2;
    int frame = 0;
    int lastDowngradeFrame = -1;
    for ( int cycle = 0; cycle < 4; ++cycle )
    {
        for ( int i = 0; i < 30; ++i, ++frame )
        {
            const int prev = scale;
            scale = ctrl.recordFrameAndDecide( scale, 50.0, 50.0, budgetMs );
            if ( scale > prev ) lastDowngradeFrame = frame;
        }
        for ( int i = 0; i < 200; ++i, ++frame )
        {
            const int prev = scale;
            scale = ctrl.recordFrameAndDecide( scale, 10.0, 1000.0 / 24.0, budgetMs );
            if ( scale < prev && lastDowngradeFrame >= 0 )
                ASSERT_TRUE( frame - lastDowngradeFrame >= PlaybackQualityCpuAutoScaleController::kUpgradeCooldownFrames );
            if ( scale > prev ) lastDowngradeFrame = frame;
        }
        ASSERT_EQ( 1, scale );
        ASSERT_EQ( 1, ctrl.minAllowedScale() );
    }
}

/* r1 (adversary A13): persistent missed cadence (intervals far above the budget, delay ahead of the timed work)
 * is overload, never headroom. Boundary control: 500 ms behaves the same as 600 ms. */
TEST(PlaybackQualityAutoSampler, CpuAutoScaleR1A13LongCadenceIntervalsAreOverloadNotHeadroom)
{
    const double budgetMs = 1000.0 / 24.0;
    for ( const double intervalMs : { 500.0, 600.0, 2000.0 } )
    {
        PlaybackQualityCpuAutoScaleController ctrl;
        ctrl.reset();
        int scale = 2;
        int finest = 2;
        for ( int i = 0; i < 28; ++i )
        {
            scale = ctrl.recordFrameAndDecide( scale, 10.0, intervalMs, budgetMs );
            if ( scale < finest ) finest = scale;
        }
        ASSERT_EQ( 2, finest );
        ASSERT_TRUE( scale >= 4 );
    }
}

/* r1 TIMING_SWEEP: every timing input of the controller loop, swept across its bound on both sides with a fake
 * clock (the inputs are the samples themselves; no sleeps). Interval 25..1000 ms in 25 ms steps, work 2.5..100 ms
 * in 2.5 ms steps, against the 24 fps budget; 28 presentations from a Half seed. */
TEST(PlaybackQualityAutoSampler, CpuAutoScaleR1TimingSweepIntervalAndWork)
{
    const double budgetMs = 1000.0 / 24.0;
    for ( int step = 1; step <= 40; ++step )
    {
        const double intervalMs = 25.0 * step;
        PlaybackQualityCpuAutoScaleController ctrl;
        ctrl.reset();
        int scale = 2;
        for ( int i = 0; i < 14; ++i )
            scale = ctrl.recordFrameAndDecide( scale, 10.0, intervalMs, budgetMs );
        const int expect14 = intervalMs > budgetMs * 1.10 ? 4 : 2;
        ASSERT_EQ( expect14, scale );
        for ( int i = 14; i < 28; ++i )
            scale = ctrl.recordFrameAndDecide( scale, 10.0, intervalMs, budgetMs );
        const int expect28 = intervalMs > budgetMs * 1.10 ? 8 : 1;
        ASSERT_EQ( expect28, scale );
    }
    for ( int step = 1; step <= 40; ++step )
    {
        const double workMs = 2.5 * step;
        PlaybackQualityCpuAutoScaleController ctrl;
        ctrl.reset();
        int scale = 2;
        for ( int i = 0; i < 14; ++i )
            scale = ctrl.recordFrameAndDecide( scale, workMs, budgetMs, budgetMs );
        const int expect14 = workMs > budgetMs * 0.95 ? 4 : 2;
        ASSERT_EQ( expect14, scale );
        for ( int i = 14; i < 28; ++i )
            scale = ctrl.recordFrameAndDecide( scale, workMs, budgetMs, budgetMs );
        const int expect28 = workMs > budgetMs * 0.95 ? 8 : ( workMs < budgetMs * 0.42 ? 1 : 2 );
        ASSERT_EQ( expect28, scale );
    }
}

namespace
{
QString cpuAutoScaleSourceFile( const char *relative )
{
    const QString path = repo_file_path( QString::fromLatin1( relative ) );
    QFile file( path );
    if ( path.isEmpty() || !file.open( QIODevice::ReadOnly | QIODevice::Text ) ) return QString();
    QTextStream stream( &file );
    return stream.readAll();
}

QString cpuAutoScaleBodyBetween( const QString &source, const QString &signature, const QString &nextSignature )
{
    const int at = source.indexOf( signature );
    const int next = source.indexOf( nextSignature, at );
    if ( at < 0 || next <= at ) return QString();
    return source.mid( at, next - at );
}
} // namespace

/* r1 wiring pins for the MainWindow integration (A1/Dot a/G8, A3, A4, A5, A6, A7, A11): the policy helpers are
 * unit-tested above; these pin that finishPresentedFrame and the request policy actually use them. */
TEST(PlaybackQualityAutoSampler, CpuAutoScaleR1MainWindowWiring)
{
    const QString source = cpuAutoScaleSourceFile( "platform/qt/MainWindow.cpp" );
    ASSERT_FALSE( source.isEmpty() );
    const QString finish = cpuAutoScaleBodyBetween(
        source, QStringLiteral( "void MainWindow::finishPresentedFrame(" ),
        QStringLiteral( "splitStep( playback_startup_split::StepAuto );" ) );
    ASSERT_FALSE( finish.isEmpty() );
    /* A1 / Dot a / G8: Auto quality is not excluded; one ownership predicate gates the controller and keeps the
     * Auto sampler from overwriting the controller's scale. */
    ASSERT_FALSE( finish.contains( QStringLiteral( "m_playbackQualityMode != static_cast<int>( PlaybackQualityMode::Auto )" ) ) );
    ASSERT_TRUE( finish.contains( QStringLiteral( "playbackCpuAutoScaleControllerOwnsScale(" ) ) );
    ASSERT_TRUE( finish.contains( QStringLiteral( "decision.scaleFactor = m_playbackQualityActiveScale;" ) ) );
    /* A4: the env auto alias (-1) is automatic, not a block. */
    ASSERT_FALSE( finish.contains( QStringLiteral( "playback_scale_factor_env_override() == 0" ) ) );
    /* A11: the request policy and the ownership gate share the Fast Dual ISO x8 pin. */
    /* r1b A1: the two live callers use the member wrapper; the wrapper calls the shared policy helper. */
    ASSERT_TRUE( source.count( QStringLiteral( "playbackScalePolicyPinsFastDualIsoX8Now()" ) ) >= 2 );
    ASSERT_TRUE( source.contains( QStringLiteral( "return playbackScalePolicyPinsFastDualIsoX8(" ) ) );
    /* A5: active work, not queue wait; cadence from the presenter hand-off. */
    ASSERT_FALSE( finish.contains( QStringLiteral( "+ m_lastDrawFrameReadyTotalMs;" ) ) );
    ASSERT_TRUE( finish.contains( QStringLiteral( "playbackCpuAutoScaleWorkMs(" ) ) );
    ASSERT_TRUE( finish.contains( QStringLiteral( "playback_prep_worker_build_ms" ) ) );
    ASSERT_TRUE( finish.contains( QStringLiteral( "m_lastPlaybackPresentEndStageTime" ) ) );
    /* A7: the clip's own rate, never 24 fps for a 1 fps clip. */
    ASSERT_FALSE( finish.contains( QStringLiteral( "getPlaybackFramerate() > 1.0" ) ) );
    ASSERT_TRUE( finish.contains( QStringLiteral( "playbackCpuAutoScaleBudgetMs(" ) ) );
    /* A3 (r1b A2/A3): the controller is fed the measured achieved scale of each presented frame. */
    ASSERT_TRUE( finish.contains( QStringLiteral( "m_cpuAutoScaleAchievedScale" ) ) );
    ASSERT_TRUE( source.contains( QStringLiteral( "m_cpuAutoScaleAchievedScale =" ) ) );
    /* r1b A4: the image hand-off region counts as work. */
    ASSERT_TRUE( finish.contains( QStringLiteral( "playback_prep_region_image_ms" ) ) );
    /* r1b A6: re-selecting the Auto target or the active quality mode keeps the floor. */
    const QString autoTarget = cpuAutoScaleBodyBetween(
        source, QStringLiteral( "void MainWindow::applyPlaybackAutoTargetFps( int targetFps, bool persist )" ),
        QStringLiteral( "if ( ui->actionPlaybackAutoTarget24 )" ) );
    ASSERT_TRUE( autoTarget.contains( QStringLiteral( "resetPlaybackQualityAutoRunState( true );" ) ) );
    const QString qualityMode = cpuAutoScaleBodyBetween(
        source, QStringLiteral( "void MainWindow::applyPlaybackQualityMode( int mode, bool persist, bool forceRefresh )" ),
        QStringLiteral( "if ( persist )" ) );
    ASSERT_TRUE( qualityMode.contains( QStringLiteral( "resetPlaybackQualityAutoRunState( mode == previousMode );" ) ) );
    /* A6: a conform change keeps the session floor. */
    const QString conform = cpuAutoScaleBodyBetween(
        source, QStringLiteral( "void MainWindow::applyPlaybackConformSettings( bool persist )" ),
        QStringLiteral( "refreshPlaybackFpsStatus();" ) );
    ASSERT_TRUE( conform.contains( QStringLiteral( "resetPlaybackQualityAutoRunState( true )" ) ) );
}

/* r1 (A1 / Dot a / G8 prevention row): on a non-CUDA machine with automatic scale the controller owns the scale
 * in EVERY quality mode, Auto included; only the Fast Dual ISO x8 pin, a fixed scale, CUDA or a stop take it away. */
TEST(PlaybackQualityAutoSampler, CpuAutoScaleR1OwnershipModeTable)
{
    const PlaybackQualityMode modes[] = {
        PlaybackQualityMode::Fast, PlaybackQualityMode::HighQuality, PlaybackQualityMode::Auto,
        PlaybackQualityMode::Phase3Fast, PlaybackQualityMode::Phase3HQ };
    for ( const PlaybackQualityMode mode : modes )
    {
        const bool pinnedSingleIso = playbackScalePolicyPinsFastDualIsoX8( true, mode, false, false );
        ASSERT_FALSE( pinnedSingleIso );
        ASSERT_TRUE( playbackCpuAutoScaleControllerOwnsScale( true, false, 0, 0, pinnedSingleIso ) );
        /* A4: the env auto alias is automatic, whatever the GUI holds. */
        ASSERT_TRUE( playbackCpuAutoScaleControllerOwnsScale( true, false, -1, 0, pinnedSingleIso ) );
        ASSERT_TRUE( playbackCpuAutoScaleControllerOwnsScale( true, false, -1, 1, pinnedSingleIso ) );
        /* Fixed scales, CUDA and a stopped player never run the controller. */
        for ( const int fixed : { 1, 2, 4, 8 } )
        {
            ASSERT_FALSE( playbackCpuAutoScaleControllerOwnsScale( true, false, fixed, 0, pinnedSingleIso ) );
            ASSERT_FALSE( playbackCpuAutoScaleControllerOwnsScale( true, false, 0, fixed, pinnedSingleIso ) );
        }
        ASSERT_FALSE( playbackCpuAutoScaleControllerOwnsScale( true, true, 0, 0, pinnedSingleIso ) );
        ASSERT_FALSE( playbackCpuAutoScaleControllerOwnsScale( false, false, 0, 0, pinnedSingleIso ) );
    }
    /* A11: Fast Dual ISO (and Auto + aggressive preview Dual ISO) pins x8 under automatic scale; the controller
     * then does not run, so it never logs a step the request ignores. */
    ASSERT_TRUE( playbackScalePolicyPinsFastDualIsoX8( true, PlaybackQualityMode::Fast, false, true ) );
    ASSERT_TRUE( playbackScalePolicyPinsFastDualIsoX8( true, PlaybackQualityMode::Auto, true, true ) );
    ASSERT_FALSE( playbackScalePolicyPinsFastDualIsoX8( true, PlaybackQualityMode::Auto, false, true ) );
    ASSERT_FALSE( playbackScalePolicyPinsFastDualIsoX8( true, PlaybackQualityMode::HighQuality, true, true ) );
    ASSERT_FALSE( playbackScalePolicyPinsFastDualIsoX8( false, PlaybackQualityMode::Fast, false, true ) );
    ASSERT_FALSE( playbackCpuAutoScaleControllerOwnsScale(
        true, false, 0, 0, playbackScalePolicyPinsFastDualIsoX8( true, PlaybackQualityMode::Fast, false, true ) ) );
}

/* r1 (A3), r1b (A2/A3): the cap is measured. A route that develops x8 requests at x4 (single ISO, kill switch)
 * retires x8 and holds x4 under sustained overload; a route that reduces nothing (scopes visible) retires x2
 * and holds Full; a route that presents x8 (Processed8 dual ISO recon) keeps it. */
TEST(PlaybackQualityAutoSampler, CpuAutoScaleR1A3NeverHoldsAnUnpresentableRung)
{
    const double budgetMs = 1000.0 / 24.0;
    struct Route { int finestPresentable; int expectFinal; };
    for ( const Route route : { Route{ 4, 4 }, Route{ 1, 1 }, Route{ 8, 8 }, Route{ 2, 2 } } )
    {
        PlaybackQualityCpuAutoScaleController ctrl;
        ctrl.reset();
        int scale = 2;
        int achieved = std::min( 2, route.finestPresentable );
        int maxSeenAfterCap = 0;
        for ( int i = 0; i < 260; ++i )
        {
            scale = ctrl.recordFrameAndDecide( scale, 80.0, 80.0, budgetMs, achieved );
            achieved = std::min( scale, route.finestPresentable );   /* next presented frame */
            if ( i >= 200 && i < 230 && scale > maxSeenAfterCap ) maxSeenAfterCap = scale;
        }
        ASSERT_EQ( route.expectFinal, scale );
        ASSERT_EQ( route.expectFinal, maxSeenAfterCap );
        ASSERT_EQ( route.expectFinal, ctrl.maxScale() );
    }
}

/* r1c (A1): a rung retired while the route could not reduce (zebras on) is re-probed in the same play once the
 * route can reduce again (zebras off), so sustained overload is not stuck at Full. */
TEST(PlaybackQualityAutoSampler, CpuAutoScaleR1cA1RetiredRungIsReprobedAfterARouteChange)
{
    const double budgetMs = 1000.0 / 24.0;
    PlaybackQualityCpuAutoScaleController ctrl;
    ctrl.reset();
    int scale = 2;
    int finestPresentable = 1;
    int achieved = 1;
    /* r3 (adversary r2 A1): each unpresentable rung is retired on its own, so a route that reduces nothing tries
     * x2, x4 and x8 (7 frames each) before it settles at Full: 24 frames. */
    for ( int i = 0; i < 24; ++i )
    {
        scale = ctrl.recordFrameAndDecide( scale, 55.0, 55.0, budgetMs, achieved );
        achieved = std::min( scale, finestPresentable );
    }
    ASSERT_EQ( 1, scale );
    ASSERT_EQ( 1, ctrl.maxScale() );
    finestPresentable = 8;   /* zebras turned off without stopping */
    int coarsest = 1;
    for ( int i = 0; i < PlaybackQualityCpuAutoScaleController::kCapReprobeFrames + 40; ++i )
    {
        scale = ctrl.recordFrameAndDecide( scale, 55.0, 55.0, budgetMs, achieved );
        achieved = std::min( scale, finestPresentable );
        if ( scale > coarsest ) coarsest = scale;
    }
    ASSERT_TRUE( coarsest >= 2 );
    ASSERT_EQ( 8, ctrl.maxScale() );
}

/* r1c (A3): a keep-floor window reset at the SAME budget (conform pick that leaves a native 24 fps clip at 24 fps,
 * re-selecting the active quality mode or Auto target) keeps the upgrade probation, so the failed upgrade still
 * locks. */
TEST(PlaybackQualityAutoSampler, CpuAutoScaleR1cA3SameBudgetWindowResetKeepsProbation)
{
    const double budgetMs = 1000.0 / 24.0;
    PlaybackQualityCpuAutoScaleController ctrl;
    ctrl.reset();
    int scale = 2;
    for ( int i = 0; i < 28; ++i )
        scale = ctrl.recordFrameAndDecide( scale, 10.0, 42.0, budgetMs );
    ASSERT_EQ( 1, scale );
    ctrl.resetWindows();
    for ( int i = 0; i < 14; ++i )
        scale = ctrl.recordFrameAndDecide( scale, 55.0, 55.0, budgetMs );
    ASSERT_EQ( 2, scale );
    ASSERT_EQ( 2, ctrl.minAllowedScale() );
    for ( int i = 0; i < 200; ++i )
        scale = ctrl.recordFrameAndDecide( scale, 10.0, 42.0, budgetMs );
    ASSERT_EQ( 2, scale );
}

/* r1b (A5): a conform pick right after an upgrade voids that upgrade's probation; a downgrade under the new
 * budget is transient and the controller recovers. */
TEST(PlaybackQualityAutoSampler, CpuAutoScaleR1bA5ConformVoidsUpgradeProbation)
{
    const double budget24 = 1000.0 / 24.0;
    const double budget25 = 1000.0 / 25.0;
    PlaybackQualityCpuAutoScaleController ctrl;
    ctrl.reset();
    int scale = 2;
    for ( int i = 0; i < 28; ++i )
        scale = ctrl.recordFrameAndDecide( scale, 10.0, 42.0, budget24 );
    ASSERT_EQ( 1, scale );
    ctrl.resetWindows();   /* the conform handler's keep-floor path */
    for ( int i = 0; i < 14; ++i )
        scale = ctrl.recordFrameAndDecide( scale, 55.0, 55.0, budget25 );
    ASSERT_EQ( 2, scale );
    ASSERT_EQ( 1, ctrl.minAllowedScale() );
    for ( int i = 0; i < 200; ++i )
        scale = ctrl.recordFrameAndDecide( scale, 10.0, 40.0, budget25 );
    ASSERT_EQ( 1, scale );
}

/* r1b (A7): eight on-time intervals and two 300 ms gaps per ten frames is ~10.7 fps delivered: overload, never
 * headroom. */
TEST(PlaybackQualityAutoSampler, CpuAutoScaleR1bA7IntermittentGapsAreACadenceMiss)
{
    const double budgetMs = 1000.0 / 24.0;
    PlaybackQualityCpuAutoScaleController ctrl;
    ctrl.reset();
    int scale = 2;
    int finest = 2;
    for ( int i = 0; i < 40; ++i )
    {
        scale = ctrl.recordFrameAndDecide( scale, 10.0, ( i % 10 ) >= 8 ? 300.0 : 42.0, budgetMs );
        if ( scale < finest ) finest = scale;
    }
    ASSERT_EQ( 2, finest );
    ASSERT_TRUE( scale >= 4 );
}

/* r1b (A8): a 1/16 fps native clip (16000 ms budget) whose intervals are 20000 ms is missing cadence; no clamp
 * turns it into headroom. */
TEST(PlaybackQualityAutoSampler, CpuAutoScaleR1bA8LowNativeRateLongIntervalsAreOverload)
{
    const double budgetMs = playbackCpuAutoScaleBudgetMs( 1.0 / 16.0 );
    ASSERT_TRUE( std::fabs( budgetMs - 16000.0 ) < 1e-6 );
    PlaybackQualityCpuAutoScaleController ctrl;
    ctrl.reset();
    int scale = 2;
    int finest = 2;
    for ( int i = 0; i < 28; ++i )
    {
        scale = ctrl.recordFrameAndDecide( scale, 10.0, 20000.0, budgetMs );
        if ( scale < finest ) finest = scale;
    }
    ASSERT_EQ( 2, finest );
    ASSERT_TRUE( scale >= 4 );
}

/* r1 (A7): the budget is the clip's own rate (1 fps -> 1000 ms), and valid work far inside it never downgrades. */
TEST(PlaybackQualityAutoSampler, CpuAutoScaleR1A7BudgetIsTheClipRate)
{
    ASSERT_TRUE( std::fabs( playbackCpuAutoScaleBudgetMs( 1.0 ) - 1000.0 ) < 1e-9 );
    ASSERT_TRUE( std::fabs( playbackCpuAutoScaleBudgetMs( 24.0 ) - 1000.0 / 24.0 ) < 1e-9 );
    ASSERT_TRUE( std::fabs( playbackCpuAutoScaleBudgetMs( 0.5 ) - 2000.0 ) < 1e-9 );
    ASSERT_TRUE( std::fabs( playbackCpuAutoScaleBudgetMs( 0.0 ) - 1000.0 / 24.0 ) < 1e-9 );
    ASSERT_TRUE( std::fabs( playbackCpuAutoScaleBudgetMs( -5.0 ) - 1000.0 / 24.0 ) < 1e-9 );
    ASSERT_TRUE( std::fabs( playbackCpuAutoScaleBudgetMs( std::nan( "" ) ) - 1000.0 / 24.0 ) < 1e-9 );
    PlaybackQualityCpuAutoScaleController ctrl;
    ctrl.reset();
    int scale = 2;
    for ( int i = 0; i < 14; ++i )
        scale = ctrl.recordFrameAndDecide( scale, 80.0, 1000.0, playbackCpuAutoScaleBudgetMs( 1.0 ) );
    ASSERT_EQ( 2, scale );
}

/* r1 (A5): active work only; the adversary's frame (10 ms render, 4 ms prep, 2 ms present/finish, 27 ms queued)
 * is 16 ms of work and does not downgrade at 24 fps. */
namespace
{
PlaybackCpuAutoScaleWorkSpans cpuAutoWorkSpans( double renderMs, double prepBuildMs, double imageMs, double presentMs,
                                                double finishMs )
{
    PlaybackCpuAutoScaleWorkSpans s;
    s.renderWorkMs = renderMs;
    s.prepBuildMs = prepBuildMs;
    s.imageHandOffMs = imageMs;
    s.presentMs = presentMs;
    s.finishMs = finishMs;
    return s;
}
} // namespace

TEST(PlaybackQualityAutoSampler, CpuAutoScaleR1A5WorkIsActiveWorkOnly)
{
    ASSERT_TRUE( std::fabs( playbackCpuAutoScaleWorkMs( cpuAutoWorkSpans( 10.0, 4.0, 0.0, 1.0, 1.0 ) ) - 16.0 ) < 1e-9 );
    ASSERT_TRUE( std::fabs( playbackCpuAutoScaleWorkMs( cpuAutoWorkSpans( 10.0, -3.0, 0.0, std::nan( "" ), 2.0 ) ) - 12.0 ) < 1e-9 );
    ASSERT_TRUE( playbackCpuAutoScaleWorkMs( cpuAutoWorkSpans( 0.0, 0.0, 0.0, 0.0, 0.0 ) ) == 0.0 );
    const double budgetMs = 1000.0 / 24.0;
    PlaybackQualityCpuAutoScaleController ctrl;
    ctrl.reset();
    int scale = 2;
    for ( int i = 0; i < 14; ++i )
        scale = ctrl.recordFrameAndDecide( scale, playbackCpuAutoScaleWorkMs( cpuAutoWorkSpans( 10.0, 4.0, 0.0, 1.0, 1.0 ) ), budgetMs, budgetMs );
    ASSERT_EQ( 2, scale );
    /* r1b (A4): the 25 ms image hand-off counts -- 10 + 4 + 25 + 1 + 2 = 42 ms is over the 39.6 ms threshold. */
    const double withHandOff = playbackCpuAutoScaleWorkMs( cpuAutoWorkSpans( 10.0, 4.0, 25.0, 1.0, 2.0 ) );
    ASSERT_TRUE( std::fabs( withHandOff - 42.0 ) < 1e-9 );
    ctrl.reset();
    scale = 2;
    for ( int i = 0; i < 14; ++i )
        scale = ctrl.recordFrameAndDecide( scale, withHandOff, 42.0, budgetMs );
    ASSERT_EQ( 4, scale );
}

/* r1 (A6): resetWindows() keeps a failed-upgrade floor; a different frame budget re-opens every rung; reset()
 * (a new session) clears it. */
TEST(PlaybackQualityAutoSampler, CpuAutoScaleR1A6FloorSurvivesWindowResetAndFollowsBudget)
{
    const double budgetMs = 1000.0 / 24.0;
    PlaybackQualityCpuAutoScaleController ctrl;
    ctrl.reset();
    int scale = 2;
    for ( int i = 0; i < 4 + 24; ++i )
        scale = ctrl.recordFrameAndDecide( scale, 10.0, budgetMs, budgetMs );
    ASSERT_EQ( 1, scale );
    for ( int i = 0; i < 4 + 10; ++i )
        scale = ctrl.recordFrameAndDecide( scale, 55.0, 55.0, budgetMs );
    ASSERT_EQ( 2, scale );
    ASSERT_EQ( 2, ctrl.minAllowedScale() );
    ctrl.resetWindows();
    for ( int i = 0; i < 200; ++i )
        scale = ctrl.recordFrameAndDecide( scale, 10.0, budgetMs, budgetMs );
    ASSERT_EQ( 2, scale );
    ASSERT_EQ( 2, ctrl.minAllowedScale() );
    /* 25 fps after a conform: the floor learned at 24 fps no longer applies. */
    const double budget25 = 1000.0 / 25.0;
    for ( int i = 0; i < 200; ++i )
        scale = ctrl.recordFrameAndDecide( scale, 10.0, budget25, budget25 );
    ASSERT_EQ( 1, scale );
    ASSERT_EQ( 1, ctrl.minAllowedScale() );
    ctrl.reset();
    ASSERT_EQ( 1, ctrl.minAllowedScale() );
}

/* r2 wiring pins (adversary r1c A2 and A5 on 23409b9c). A2: the work sample counts the Phase3 workers' decode and
 * recon (stamped at every telemetry level, not only under smoke timeline telemetry), the non-CUDA RGB16 present
 * call (the prep GPU region, timed before the present span), the GUI pre-enqueue work and the tail advance that
 * runs after the decision. A5: an ignored GUI scale override or preview mode (an env override has precedence)
 * keeps the learned floor instead of taking the full reset. */
TEST(PlaybackQualityAutoSampler, CpuAutoScaleR2WiringA2A5)
{
    const QString source = cpuAutoScaleSourceFile( "platform/qt/MainWindow.cpp" );
    ASSERT_FALSE( source.isEmpty() );
    const QString finish = cpuAutoScaleBodyBetween(
        source, QStringLiteral( "void MainWindow::finishPresentedFrame(" ),
        QStringLiteral( "splitStep( playback_startup_split::StepAuto );" ) );
    ASSERT_FALSE( finish.isEmpty() );
    for ( const char *key : { "phase3_decode_active_ms", "phase3_recon_active_ms", "playback_prep_region_gpu_ms",
                              "playback_prep_pre_enqueue_ms", "playback_prep_region_setup_ms" } )
    {
        ASSERT_TRUE( finish.contains( QString::fromLatin1( key ) ) );
    }
    ASSERT_TRUE( finish.contains( QStringLiteral( "m_cpuAutoScalePendingTailAdvanceMs" ) ) );
    ASSERT_TRUE( source.contains( QStringLiteral( "m_cpuAutoScalePendingTailAdvanceMs = m_lastDrawFrameReadyAdvanceMs;" ) ) );
    const QString render = cpuAutoScaleSourceFile( "platform/qt/RenderFrameThread.cpp" );
    ASSERT_FALSE( render.isEmpty() );
    ASSERT_TRUE( render.contains( QStringLiteral( "slot.phase3DecodeActiveMs =" ) ) );
    ASSERT_TRUE( render.contains( QStringLiteral( "slot.phase3ReconActiveMs =" ) ) );
    ASSERT_TRUE( render.contains( QStringLiteral( "QStringLiteral(\"phase3_decode_active_ms\"), workerDecodeActiveMs" ) ) );
    ASSERT_TRUE( render.contains( QStringLiteral( "QStringLiteral(\"phase3_recon_active_ms\"), workerReconActiveMs" ) ) );
    const QString header = cpuAutoScaleSourceFile( "platform/qt/RenderFrameThread.h" );
    ASSERT_TRUE( header.contains( QStringLiteral( "phase3DecodeActiveMs = 0.0;" ) ) );
    ASSERT_TRUE( header.contains( QStringLiteral( "phase3ReconActiveMs = 0.0;" ) ) );

    const QString scaleOverride = cpuAutoScaleBodyBetween(
        source, QStringLiteral( "void MainWindow::applyPlaybackScaleFactorOverride( int scaleFactor, bool persist )" ),
        QStringLiteral( "const int newEffectiveScale = effectivePlaybackScaleFactorForRequest();" ) );
    ASSERT_FALSE( scaleOverride.isEmpty() );
    ASSERT_FALSE( scaleOverride.contains( QStringLiteral( "resetPlaybackQualityAutoRunState();" ) ) );
    ASSERT_TRUE( scaleOverride.contains(
        QStringLiteral( "playbackScaleOverrideChangeKeepsCpuAutoScaleFloor( playback_scale_factor_env_override() )" ) ) );
    const QString previewMode = cpuAutoScaleBodyBetween(
        source, QStringLiteral( "void MainWindow::applyPlaybackPreviewMode(" ),
        QStringLiteral( "void MainWindow::applyPlaybackPreviewResolution(" ) );
    ASSERT_FALSE( previewMode.isEmpty() );
    ASSERT_FALSE( previewMode.contains( QStringLiteral( "resetPlaybackQualityAutoRunState();" ) ) );
    const int before = previewMode.indexOf( QStringLiteral( "const int effectiveAggressiveBefore = mlvPlaybackAggressivePreviewMode();" ) );
    const int set = previewMode.indexOf( QStringLiteral( "mlvSetPlaybackAggressivePreviewMode(" ) );
    ASSERT_TRUE( before >= 0 && set > before );
    ASSERT_TRUE( previewMode.contains( QStringLiteral( "playbackPreviewModeChangeKeepsCpuAutoScaleFloor( effectiveAggressiveBefore," ) ) );
}

namespace
{
/* The adversary's r1c A2 frame: 8 ms decode, 24 ms recon on the Phase3 workers, 6 ms render, 2 ms prep build,
 * 1 ms image, 1 ms present, 1 ms finish = 43 ms of active work. */
PlaybackCpuAutoScaleWorkSpans cpuAutoPhase3Frame( double reconMs, double rgb16PresentMs )
{
    PlaybackCpuAutoScaleWorkSpans s = cpuAutoWorkSpans( 6.0, 2.0, 1.0, 1.0, 1.0 );
    s.phase3DecodeMs = 8.0;
    s.phase3ReconMs = reconMs;
    s.prepGpuMs = rgb16PresentMs;
    return s;
}
} // namespace

/* r2 (r1c A2): with the Phase3 worker stages counted the adversary's frame is 43 ms, over the 39.58 ms downgrade
 * threshold, so x2 steps DOWN at the 14th present instead of upgrading to Full at the 28th on 11 ms. The second
 * accepted shape -- 11 ms in the five r1 spans plus a 32 ms non-CUDA RGB16 present call -- is 43 ms too. */
TEST(PlaybackQualityAutoSampler, CpuAutoScaleR2A2Phase3StagesAndRgb16PresentAreWork)
{
    const double budgetMs = 1000.0 / 24.0;
    const double phase3Work = playbackCpuAutoScaleWorkMs( cpuAutoPhase3Frame( 24.0, 0.0 ) );
    ASSERT_TRUE( std::fabs( phase3Work - 43.0 ) < 1e-9 );
    PlaybackCpuAutoScaleWorkSpans rgb16 = cpuAutoWorkSpans( 6.0, 2.0, 1.0, 1.0, 1.0 );
    rgb16.prepGpuMs = 32.0;
    const double rgb16Work = playbackCpuAutoScaleWorkMs( rgb16 );
    ASSERT_TRUE( std::fabs( rgb16Work - 43.0 ) < 1e-9 );
    for ( const double workMs : { phase3Work, rgb16Work } )
    {
        PlaybackQualityCpuAutoScaleController ctrl;
        ctrl.reset();
        int scale = 2;
        int finest = 2;
        for ( int i = 0; i < 14; ++i )
        {
            scale = ctrl.recordFrameAndDecide( scale, workMs, 42.0, budgetMs );
            if ( scale < finest ) finest = scale;
        }
        ASSERT_EQ( 4, scale );
        ASSERT_EQ( 2, finest );
    }
    /* The r1 sum (11 ms, workers and RGB16 present left out) is what upgraded the overloaded frame. */
    PlaybackQualityCpuAutoScaleController old;
    old.reset();
    int scale = 2;
    for ( int i = 0; i < 28; ++i )
        scale = old.recordFrameAndDecide( scale, playbackCpuAutoScaleWorkMs( cpuAutoWorkSpans( 6.0, 2.0, 1.0, 1.0, 1.0 ) ), 42.0, budgetMs );
    ASSERT_EQ( 1, scale );
}

/* r2 (r1c A2 class: an active stage left out of the sample): every span field counts exactly once, alone and
 * together; negative and non-finite parts count as zero in every field. */
TEST(PlaybackQualityAutoSampler, CpuAutoScaleR2EveryWorkSpanCountsOnce)
{
    double PlaybackCpuAutoScaleWorkSpans::*fields[] = {
        &PlaybackCpuAutoScaleWorkSpans::phase3DecodeMs, &PlaybackCpuAutoScaleWorkSpans::phase3ReconMs,
        &PlaybackCpuAutoScaleWorkSpans::renderWorkMs, &PlaybackCpuAutoScaleWorkSpans::preEnqueueMs,
        &PlaybackCpuAutoScaleWorkSpans::prepBuildMs, &PlaybackCpuAutoScaleWorkSpans::prepSetupMs,
        &PlaybackCpuAutoScaleWorkSpans::prepGpuMs, &PlaybackCpuAutoScaleWorkSpans::imageHandOffMs,
        &PlaybackCpuAutoScaleWorkSpans::presentMs, &PlaybackCpuAutoScaleWorkSpans::finishMs,
        &PlaybackCpuAutoScaleWorkSpans::tailAdvanceMs,
        /* r3 (adversary r2 A2) */
        &PlaybackCpuAutoScaleWorkSpans::drawReadyEarlyMs, &PlaybackCpuAutoScaleWorkSpans::dispatchTailMs,
        /* r4 (adversary r3 pass 3 A6) */
        &PlaybackCpuAutoScaleWorkSpans::rawProducerMs };
    ASSERT_EQ( sizeof( PlaybackCpuAutoScaleWorkSpans ), sizeof( fields ) / sizeof( fields[0] ) * sizeof( double ) );
    PlaybackCpuAutoScaleWorkSpans all;
    double expected = 0.0;
    int k = 0;
    for ( auto field : fields )
    {
        for ( const double v : { 0.5, 7.0, 33.25 } )
        {
            PlaybackCpuAutoScaleWorkSpans one;
            one.*field = v;
            ASSERT_TRUE( std::fabs( playbackCpuAutoScaleWorkMs( one ) - v ) < 1e-12 );
        }
        for ( const double bad : { -4.0, std::nan( "" ), HUGE_VAL } )
        {
            PlaybackCpuAutoScaleWorkSpans one;
            one.*field = bad;
            ASSERT_TRUE( playbackCpuAutoScaleWorkMs( one ) == 0.0 );
        }
        const double v = 1.0 + 0.125 * static_cast<double>( ++k );
        all.*field = v;
        expected += v;
    }
    ASSERT_TRUE( std::fabs( playbackCpuAutoScaleWorkMs( all ) - expected ) < 1e-12 );
}

/* r2 (r1c A2) timing sweep over the two stages r1 left out: the recon worker 0..40 ms (step 2) against the RGB16
 * present call 0..40 ms (step 4), the other spans fixed at 11 ms (decode 0), 42 ms cadence, 24 fps budget.
 * At 14 and 28 presents the rung follows the summed work (11..91 ms) against the 0.95 (39.58 ms) and 0.42
 * (17.5 ms) thresholds -- both sides of each bound are crossed inside the sweep. */
TEST(PlaybackQualityAutoSampler, CpuAutoScaleR2TimingSweepPhase3ReconAndRgb16Present)
{
    const double budgetMs = 1000.0 / 24.0;
    int downgraded = 0;
    int held = 0;
    int upgraded = 0;
    int points = 0;
    for ( int recon = 0; recon <= 40; recon += 2 )
    {
        for ( int rgb16 = 0; rgb16 <= 40; rgb16 += 4 )
        {
            ++points;
            PlaybackCpuAutoScaleWorkSpans s = cpuAutoPhase3Frame( static_cast<double>( recon ), static_cast<double>( rgb16 ) );
            s.phase3DecodeMs = 0.0;
            const double workMs = playbackCpuAutoScaleWorkMs( s );
            ASSERT_TRUE( std::fabs( workMs - ( 11.0 + recon + rgb16 ) ) < 1e-9 );
            PlaybackQualityCpuAutoScaleController ctrl;
            ctrl.reset();
            int scale = 2;
            for ( int i = 0; i < 14; ++i )
                scale = ctrl.recordFrameAndDecide( scale, workMs, 42.0, budgetMs );
            const bool over = workMs > budgetMs * 0.95;
            ASSERT_EQ( over ? 4 : 2, scale );
            if ( over ) ++downgraded; else ++held;
            for ( int i = 14; i < 28; ++i )
                scale = ctrl.recordFrameAndDecide( scale, workMs, 42.0, budgetMs );
            const int expect28 = over ? 8 : ( workMs < budgetMs * 0.42 ? 1 : 2 );
            ASSERT_EQ( expect28, scale );
            if ( expect28 == 1 ) ++upgraded;
        }
    }
    ASSERT_EQ( 231, points );
    ASSERT_TRUE( downgraded > 0 );
    ASSERT_TRUE( held > upgraded );
    ASSERT_TRUE( upgraded > 0 );
}

/* r2b wiring pins (adversary r2 on 0579b89a). A6: the explicit Auto fast-path diagnostics (ForceFast / SuppressFast)
 * keep their x4 control scale -- the CPU controller does not own the scale under them. A3: a Preview Resolution pick
 * that leaves both proxy cores' effective state unchanged (MLVAPP_DISABLE_*_PREVIEW pin them) keeps the floor. A5: the
 * Phase3 workers' active timers exclude the stage-timing CSV sink (its mutex and flush). */
TEST(PlaybackQualityAutoSampler, CpuAutoScaleR2bWiringA3A5A6)
{
    const QString source = cpuAutoScaleSourceFile( "platform/qt/MainWindow.cpp" );
    ASSERT_FALSE( source.isEmpty() );
    const QString finish = cpuAutoScaleBodyBetween(
        source, QStringLiteral( "void MainWindow::finishPresentedFrame(" ),
        QStringLiteral( "splitStep( playback_startup_split::StepAuto );" ) );
    ASSERT_FALSE( finish.isEmpty() );
    ASSERT_TRUE( finish.contains( QStringLiteral( "playback_auto_fast_path_diag_mode() != PlaybackAutoFastPathDiagnosticMode::Normal" ) ) );
    ASSERT_TRUE( finish.contains( QStringLiteral( "!autoFastPathDiagnosticActive" ) ) );
    const QString previewRes = cpuAutoScaleBodyBetween(
        source, QStringLiteral( "void MainWindow::applyPlaybackPreviewResolution(" ),
        QStringLiteral( "void MainWindow::initPlaybackPreviewResolutionFromSettings(" ) );
    ASSERT_FALSE( previewRes.isEmpty() );
    ASSERT_FALSE( previewRes.contains( QStringLiteral( "resetPlaybackQualityAutoRunState();" ) ) );
    ASSERT_TRUE( previewRes.contains( QStringLiteral( "playbackProxyCoresEffectiveMask(" ) ) );
    const int maskBefore = previewRes.indexOf( QStringLiteral( "const int proxyCoresBefore =" ) );
    const int setLevel = previewRes.indexOf( QStringLiteral( "mlvSetPlaybackProxyLevel(" ) );
    ASSERT_TRUE( maskBefore >= 0 && setLevel > maskBefore );

    const QString render = cpuAutoScaleSourceFile( "platform/qt/RenderFrameThread.cpp" );
    ASSERT_FALSE( render.isEmpty() );
    const QString decode = cpuAutoScaleBodyBetween(
        render, QStringLiteral( "void RenderFrameThread::decodeFrameForWorker(" ),
        QStringLiteral( "void RenderFrameThread::signalDecodeDoneFromWorker(" ) );
    ASSERT_FALSE( decode.isEmpty() );
    const int decodeEnter = decode.indexOf( QStringLiteral( "\"enter\"" ) );
    const int decodeActiveStart = decode.indexOf( QStringLiteral( "const double decodeActiveStartStageTime = mlv_stage_timing_now();" ) );
    ASSERT_TRUE( decodeEnter >= 0 && decodeActiveStart > decodeEnter );
    ASSERT_TRUE( decode.contains( QStringLiteral( "decodeEndStageTime - decodeActiveStartStageTime" ) ) );
    const QString recon = cpuAutoScaleBodyBetween(
        render, QStringLiteral( "void RenderFrameThread::reconFrameForWorker(" ),
        QStringLiteral( "void RenderFrameThread::signalReconDoneFromWorker(" ) );
    ASSERT_FALSE( recon.isEmpty() );
    const int reconEnter = recon.indexOf( QStringLiteral( "\"enter\"" ) );
    const int reconActiveStart = recon.indexOf( QStringLiteral( "const double reconActiveStartStageTime = mlv_stage_timing_now();" ) );
    const int reconActiveEnd = recon.indexOf( QStringLiteral( "const double reconActiveEndStageTime = mlv_stage_timing_now();" ) );
    const int reconLeave = recon.indexOf( QStringLiteral( "\"leave\"" ) );
    ASSERT_TRUE( reconEnter >= 0 && reconActiveStart > reconEnter );
    ASSERT_TRUE( reconActiveEnd >= 0 && reconLeave > reconActiveEnd );
    ASSERT_TRUE( recon.contains( QStringLiteral( "reconActiveEndStageTime - reconActiveStartStageTime" ) ) );
}

/* r2b (adversary r2 A3): the proxy-core mask mirrors video_mlv.c. With both MLVAPP_DISABLE_*_PREVIEW set the pick
 * Full -> Half -> Quarter changes nothing (floor kept); unset, Full vs Half/Auto vs Quarter are three workloads. */
TEST(PlaybackQualityAutoSampler, CpuAutoScaleR2bA3ProxyCoreMaskFollowsTheEffectiveCores)
{
    for ( const int level : { -1, 0, 1, 2 } )
    {
        ASSERT_EQ( 0, playbackProxyCoresEffectiveMask( level, "1", "1" ) );
        ASSERT_EQ( 0, playbackProxyCoresEffectiveMask( level, "true", "yes" ) );
        ASSERT_EQ( level == 2 ? 7 : 3, playbackProxyCoresEffectiveMask( level, "0", "false" ) );
    }
    ASSERT_EQ( 0, playbackProxyCoresEffectiveMask( 0, nullptr, "" ) );
    ASSERT_EQ( 3, playbackProxyCoresEffectiveMask( 1, nullptr, nullptr ) );
    ASSERT_EQ( 3, playbackProxyCoresEffectiveMask( -1, "", "" ) );
    ASSERT_EQ( 7, playbackProxyCoresEffectiveMask( 2, nullptr, nullptr ) );
    /* Half-res core pinned off: Quarter's second halving does not exist either. */
    ASSERT_EQ( 2, playbackProxyCoresEffectiveMask( 2, "1", nullptr ) );
    ASSERT_EQ( playbackProxyCoresEffectiveMask( 1, "1", nullptr ), playbackProxyCoresEffectiveMask( 2, "1", nullptr ) );
}

/* r2 (r1c A5): the reset kind follows the EFFECTIVE policy. With MLVAPP_PLAYBACK_SCALE_FACTOR set (auto alias or
 * fixed) a GUI scale pick is ignored and keeps the floor; with it unset the pick is effective and resets. With an
 * env preview-mode override the effective aggressive mode is unchanged and the floor is kept. */
TEST(PlaybackQualityAutoSampler, CpuAutoScaleR2A5IgnoredOverrideKeepsTheFloor)
{
    for ( const int env : { -1, 1, 2, 4, 8 } )
        ASSERT_TRUE( playbackScaleOverrideChangeKeepsCpuAutoScaleFloor( env ) );
    for ( const int env : { 0, 3, 16, -2 } )
        ASSERT_FALSE( playbackScaleOverrideChangeKeepsCpuAutoScaleFloor( env ) );
    ASSERT_TRUE( playbackPreviewModeChangeKeepsCpuAutoScaleFloor( 0, 0 ) );
    ASSERT_TRUE( playbackPreviewModeChangeKeepsCpuAutoScaleFloor( 1, 1 ) );
    ASSERT_TRUE( playbackPreviewModeChangeKeepsCpuAutoScaleFloor( 2, 1 ) );
    ASSERT_FALSE( playbackPreviewModeChangeKeepsCpuAutoScaleFloor( 0, 1 ) );
    ASSERT_FALSE( playbackPreviewModeChangeKeepsCpuAutoScaleFloor( 1, 0 ) );

    /* The adversary's sequence under env auto: teach floor = 2, pick Full in the scale menu while playing, then
     * 200 headroom samples. The kept floor never retries the failed Full rung. */
    const double budgetMs = 1000.0 / 24.0;
    PlaybackQualityCpuAutoScaleController ctrl;
    ctrl.reset();
    int scale = 2;
    for ( int i = 0; i < 28; ++i )
        scale = ctrl.recordFrameAndDecide( scale, 10.0, 42.0, budgetMs );
    ASSERT_EQ( 1, scale );
    for ( int i = 0; i < 14; ++i )
        scale = ctrl.recordFrameAndDecide( scale, 55.0, 55.0, budgetMs );
    ASSERT_EQ( 2, scale );
    ASSERT_EQ( 2, ctrl.minAllowedScale() );
    if ( playbackScaleOverrideChangeKeepsCpuAutoScaleFloor( -1 ) ) ctrl.resetWindows(); else ctrl.reset();
    int finest = scale;
    for ( int i = 0; i < 200; ++i )
    {
        scale = ctrl.recordFrameAndDecide( scale, 10.0, 42.0, budgetMs );
        if ( scale < finest ) finest = scale;
    }
    ASSERT_EQ( 2, finest );
    ASSERT_EQ( 2, ctrl.minAllowedScale() );
}

/* r3 (adversary r2 A1): the adversary's route -- 1920x1090 single ISO, CPU Processed8: x2 presents, x4 resolves to
 * x1 (1090 is not divisible by 4), x8 presents at 240x136 through the generic kernel. Under 55 ms overload the
 * controller retires x4 alone and reaches x8, and holds it across the 240-frame re-probe. */
TEST(PlaybackQualityAutoSampler, CpuAutoScaleR3A1HoleRungDoesNotBlockACoarserRung)
{
    const double budgetMs = 1000.0 / 24.0;
    const auto presented = []( int s ) { return s == 4 ? 1 : s; };
    PlaybackQualityCpuAutoScaleController ctrl;
    ctrl.reset();
    int scale = 2;
    int achieved = presented( scale );
    int framesAt8 = 0;
    for ( int i = 0; i < 600; ++i )
    {
        scale = ctrl.recordFrameAndDecide( scale, 55.0, 55.0, budgetMs, achieved );
        achieved = presented( scale );
        if ( i >= 60 && scale == 8 ) ++framesAt8;
        if ( i == 60 )
        {
            ASSERT_TRUE( ctrl.rungRetired( 4 ) );
            ASSERT_FALSE( ctrl.rungRetired( 8 ) );
            ASSERT_EQ( 8, ctrl.maxScale() );
        }
    }
    ASSERT_EQ( 8, scale );
    ASSERT_EQ( 540, framesAt8 );
    ASSERT_EQ( 8, ctrl.maxScale() );
}

/* r3 (adversary r2 A1) property / timing sweep over the retire and re-probe bounds: every presentability pattern of
 * the rungs 2, 4, 8 (a hole presents at x1 or at the rung below), against overload work 40..96 ms (step 4) and
 * headroom work 4..16 ms (step 4), over 600 frames (two 240-frame re-probes). Under overload the rung settles at the
 * coarsest presentable rung (Full when none); under headroom at Full; and no unpresentable rung is ever held for
 * more than kWarmupFrames + kUnpresentableSamples frames in a row. */
TEST(PlaybackQualityAutoSampler, CpuAutoScaleR3A1RetireSweepEveryPresentabilityPattern)
{
    using Ctrl = PlaybackQualityCpuAutoScaleController;
    const double budgetMs = 1000.0 / 24.0;
    int points = 0;
    for ( int mask = 0; mask < 8; ++mask )
    {
        const auto presentable = [mask]( int s ) {
            return s == 1 || ( s == 2 && ( mask & 1 ) ) || ( s == 4 && ( mask & 2 ) ) || ( s == 8 && ( mask & 4 ) );
        };
        const int coarsestPresentable = ( mask & 4 ) ? 8 : ( mask & 2 ) ? 4 : ( mask & 1 ) ? 2 : 1;
        for ( const bool holeAtRungBelow : { false, true } )
        {
            const auto presented = [&]( int s ) { return presentable( s ) ? s : ( holeAtRungBelow ? s / 2 : 1 ); };
            for ( int work = 4; work <= 96; work += 4 )
            {
                if ( work > 16 && work < 40 ) continue;
                const bool overload = work >= 40;
                ++points;
                Ctrl ctrl;
                ctrl.reset();
                int scale = overload ? 2 : 8;
                int achieved = presented( scale );
                int holeRun = 0;
                int maxHoleRun = 0;
                int prevScale = 0;
                bool settled = true;
                for ( int i = 0; i < 600; ++i )
                {
                    /* consecutive frames on ONE unpresentable rung */
                    holeRun = presentable( scale ) ? 0 : ( scale == prevScale ? holeRun + 1 : 1 );
                    prevScale = scale;
                    if ( holeRun > maxHoleRun ) maxHoleRun = holeRun;
                    scale = ctrl.recordFrameAndDecide( scale, static_cast<double>( work ), 42.0, budgetMs, achieved );
                    achieved = presented( scale );
                    if ( i >= 150 && i < 230 && scale != ( overload ? coarsestPresentable : 1 ) ) settled = false;
                }
                ASSERT_TRUE( settled );
                ASSERT_TRUE( maxHoleRun <= Ctrl::kWarmupFrames + Ctrl::kUnpresentableSamples );
            }
        }
    }
    ASSERT_EQ( 8 * 2 * 19, points );
}

/* r3 (adversary r2 A2) wiring: the sample's GUI spans tile draw-ready -> pending store. The early window runs from
 * the stamp before the early-advance decision to display_start (the early timerFrameEvent inside it); pre-enqueue
 * runs display_start -> enqueueTime; the dispatch tail runs enqueueTime -> the pending store, so the owned RGB16 copy
 * falls inside it. finishPresentedFrame reads both new keys. */
TEST(PlaybackQualityAutoSampler, CpuAutoScaleR3A2GuiSpansTileDrawReadyToPendingStore)
{
    const QString source = cpuAutoScaleSourceFile( "platform/qt/MainWindow.cpp" );
    ASSERT_FALSE( source.isEmpty() );
    const QString finish = cpuAutoScaleBodyBetween(
        source, QStringLiteral( "void MainWindow::finishPresentedFrame(" ),
        QStringLiteral( "splitStep( playback_startup_split::StepAuto );" ) );
    ASSERT_FALSE( finish.isEmpty() );
    ASSERT_TRUE( finish.contains( QStringLiteral( "QStringLiteral(\"playback_draw_ready_early_window_ms\")" ) ) );
    ASSERT_TRUE( finish.contains( QStringLiteral( "QStringLiteral(\"playback_prep_dispatch_tail_ms\")" ) ) );

    const QString draw = cpuAutoScaleBodyBetween(
        source, QStringLiteral( "void MainWindow::drawFrameReady()" ),
        QStringLiteral( "enqueuePlaybackPrepTask( std::move( task ), handoffStartStageTime );" ) );
    ASSERT_FALSE( draw.isEmpty() );
    const int earlyStart = draw.indexOf( QStringLiteral( "const double drawReadyBeforeEarlyAdvanceStageTime = mlv_stage_timing_now();" ) );
    const int earlyCall = draw.indexOf( QStringLiteral( "timerFrameEvent( predictiveGpuTexNrEarlyAdvance );" ) );
    const int displayStart = draw.indexOf( QStringLiteral( "const double display_start = mlv_stage_timing_now();" ) );
    const int earlyKey = draw.indexOf( QStringLiteral( "QStringLiteral(\"playback_draw_ready_early_window_ms\")" ) );
    const int taskCopy = draw.indexOf( QStringLiteral( "task.readyFrame = readyFrame;" ) );
    const int enqueueStamp = draw.indexOf( QStringLiteral( "task.enqueueTime = mlv_stage_timing_now();" ) );
    const int ownedCopy = draw.indexOf( QStringLiteral( "task.ownedSourceImage16.assign(" ) );
    ASSERT_TRUE( earlyStart >= 0 && earlyCall > earlyStart && displayStart > earlyCall );
    ASSERT_TRUE( earlyKey > displayStart && taskCopy > earlyKey );
    ASSERT_TRUE( enqueueStamp > taskCopy && ownedCopy > enqueueStamp );
    ASSERT_TRUE( draw.contains( QStringLiteral( "( display_start - drawReadyBeforeEarlyAdvanceStageTime ) * 1000.0" ) ) );
    ASSERT_TRUE( draw.contains( QStringLiteral( "( task.enqueueTime - display_start ) * 1000.0" ) ) );

    const QString enqueue = cpuAutoScaleBodyBetween(
        source, QStringLiteral( "void MainWindow::enqueuePlaybackPrepTask(" ),
        QStringLiteral( "void MainWindow::invalidatePlaybackPrepForDisplayChange(" ) );
    ASSERT_FALSE( enqueue.isEmpty() );
    /* r3 (adversary r3 A3): the tail closes BEFORE the pending mutex, so lock contention is not work. */
    const int ownedMove = enqueue.indexOf( QStringLiteral( "PlaybackPrepTask ownedTask = std::move( task );" ) );
    const int tailKey = enqueue.indexOf( QStringLiteral( "QStringLiteral(\"playback_prep_dispatch_tail_ms\")" ) );
    const int lock = enqueue.indexOf( QStringLiteral( "std::lock_guard<std::mutex> lk( m_playbackPrepMutex );" ) );
    ASSERT_TRUE( ownedMove >= 0 && tailKey > ownedMove && lock > tailKey );
    ASSERT_TRUE( enqueue.contains( QStringLiteral( "( dispatchTailEnd - ownedTask.enqueueTime ) * 1000.0" ) ) );
}

/* r3 wiring pins for adversary r3 on d75059fc. A2: the worker's build span opens before the task copy (a deep copy
 * of the owned RGB16 frame). A3: the Phase3 decode span excludes the raw-prefetch in-flight wait. A4: SuppressFast
 * seeds the x4 diagnostic control scale like ForceFast. */
TEST(PlaybackQualityAutoSampler, CpuAutoScaleR3bWiringA2A3A4)
{
    const QString source = cpuAutoScaleSourceFile( "platform/qt/MainWindow.cpp" );
    ASSERT_FALSE( source.isEmpty() );
    const QString build = cpuAutoScaleBodyBetween(
        source, QStringLiteral( "MainWindow::PlaybackPrepResult MainWindow::buildPlaybackPrepResult(" ),
        QStringLiteral( "QElapsedTimer prepSpanClock;" ) );
    ASSERT_FALSE( build.isEmpty() );
    const int imageStart = build.indexOf( QStringLiteral( "const double image_start = mlv_stage_timing_now();" ) );
    const int taskCopy = build.indexOf( QStringLiteral( "result.task = task;" ) );
    ASSERT_TRUE( imageStart >= 0 && taskCopy > imageStart );

    const QString seed = cpuAutoScaleBodyBetween(
        source, QStringLiteral( "void MainWindow::seedPlaybackQualityActiveStateForCurrentContext( void )" ),
        QStringLiteral( "void MainWindow::resetPlaybackQualityAutoRunState(" ) );
    ASSERT_FALSE( seed.isEmpty() );
    const int suppress = seed.indexOf( QStringLiteral( "== PlaybackAutoFastPathDiagnosticMode::SuppressFast )" ) );
    ASSERT_TRUE( suppress >= 0 );
    ASSERT_TRUE( seed.indexOf( QStringLiteral( "m_playbackQualityActiveScale = 4;" ), suppress ) > suppress );

    const QString render = cpuAutoScaleSourceFile( "platform/qt/RenderFrameThread.cpp" );
    const QString decode = cpuAutoScaleBodyBetween(
        render, QStringLiteral( "void RenderFrameThread::decodeFrameForWorker(" ),
        QStringLiteral( "void RenderFrameThread::signalDecodeDoneFromWorker(" ) );
    ASSERT_FALSE( decode.isEmpty() );
    const int capture = decode.indexOf( QStringLiteral( "captureRawUint16DecodeTelemetry( slot.rawDecodeTelemetry," ) );
    const int active = decode.indexOf( QStringLiteral( "slot.phase3DecodeActiveMs =" ) );
    ASSERT_TRUE( capture >= 0 && active > capture );
    /* r4 (adversary r3 pass 3 A4): every wait in the span, from the thread's cumulative total, not the last read's. */
    ASSERT_TRUE( decode.mid( active, 400 ).contains( QStringLiteral( "getMlvThreadWaitTotalMilliseconds() - decodeActiveStartThreadWaitMs" ) ) );
}

/* r3 (adversary r3 A6): a budget change re-opens retired rungs. 3840x2160 at 60 fps retires x2, x4 and x8 (all
 * presented at x1); a 24 fps conform with Zoom Fit then makes x2 presentable: under 50 ms overload x2 is tried at the
 * first downgrade window (warmup + 10 samples), not after the 240-frame re-probe. */
TEST(PlaybackQualityAutoSampler, CpuAutoScaleR3A6BudgetChangeReopensRetiredRungs)
{
    PlaybackQualityCpuAutoScaleController ctrl;
    ctrl.reset();
    int scale = 2;
    int achieved = 1;
    for ( int i = 0; i < 40; ++i )
    {
        scale = ctrl.recordFrameAndDecide( scale, 50.0, 50.0, 1000.0 / 60.0, achieved );
        achieved = 1;
    }
    ASSERT_EQ( 1, scale );
    ASSERT_EQ( 1, ctrl.maxScale() );
    ctrl.resetWindows();   /* the conform pick keeps the floor (resetPlaybackQualityAutoRunState( true )) */
    int firstX2 = -1;
    for ( int i = 0; i < 60; ++i )
    {
        scale = ctrl.recordFrameAndDecide( scale, 50.0, 50.0, 1000.0 / 24.0, achieved );
        achieved = std::min( scale, 2 );
        if ( scale == 2 && firstX2 < 0 ) firstX2 = i;
    }
    ASSERT_TRUE( firstX2 >= 0 && firstX2 <= 14 );
}

/* r3 (adversary r3 A5) differential test against an exact oracle: the seed's env acceptance equals the request
 * parser's, QString::trimmed().toInt() with the value one of 1/2/4/8, over generated prefixes, values and suffixes. */
TEST(PlaybackQualityAutoSampler, CpuAutoScaleR3A5SeedEnvParserMatchesTheRequestParser)
{
    const QByteArray saved = qgetenv( "MLVAPP_PLAYBACK_SCALE_FACTOR" );
    const bool hadSaved = qEnvironmentVariableIsSet( "MLVAPP_PLAYBACK_SCALE_FACTOR" );
    qunsetenv( "MLVAPP_PLAYBACK_SCALE_FACTOR" );
    const int fallback = playbackQualityScaleFactorForMode( PlaybackQualityMode::HighQuality, false, false, 1920, 1080 );
    int points = 0;
    int accepted = 0;
    for ( const char *pre : { "", " ", "\t", "\v", "\f", "+", " +", "++", "-", "0", "00", "+0", " \r\n" } )
    {
        for ( const char *val : { "1", "2", "4", "8", "3", "16", "x", "" } )
        {
            for ( const char *post : { "", " ", "\n", "\v", "junk", "+" } )
            {
                const QByteArray raw = QByteArray( pre ) + val + post;
                if ( raw.isEmpty() ) continue;
                ++points;
                bool ok = false;
                const int parsed = QString::fromLatin1( raw ).trimmed().toInt( &ok );
                const bool oracle = ok && ( parsed == 1 || parsed == 2 || parsed == 4 || parsed == 8 );
                qputenv( "MLVAPP_PLAYBACK_SCALE_FACTOR", raw );
                const int seed =
                    playbackQualityScaleFactorForMode( PlaybackQualityMode::HighQuality, false, false, 1920, 1080 );
                ASSERT_EQ( oracle ? parsed : fallback, seed );
                if ( oracle ) ++accepted;
            }
        }
    }
    if ( hadSaved ) qputenv( "MLVAPP_PLAYBACK_SCALE_FACTOR", saved ); else qunsetenv( "MLVAPP_PLAYBACK_SCALE_FACTOR" );
    ASSERT_TRUE( points > 500 && accepted > 0 );
}

/* r3 adversary pass 2 (1bd79a55) A3: a budget change smaller than any epsilon (30.0000000333 fps -> 30 fps conform)
 * still re-opens retired rungs. */
TEST(PlaybackQualityAutoSampler, CpuAutoScaleR3cA3AnyBudgetChangeReopensRungs)
{
    const double before = 1000.0 / ( 3000000001.0 / 100000000.0 );
    const double after = 1000.0 / 30.0;
    ASSERT_TRUE( before != after && std::fabs( before - after ) < 1e-6 );
    PlaybackQualityCpuAutoScaleController ctrl;
    ctrl.reset();
    int scale = 2;
    for ( int i = 0; i < 40; ++i )
        scale = ctrl.recordFrameAndDecide( scale, 40.0, 40.0, before, 1 );
    ASSERT_EQ( 1, scale );
    ASSERT_EQ( 1, ctrl.maxScale() );
    ctrl.resetWindows();
    int firstX2 = -1;
    for ( int i = 0; i < 60 && firstX2 < 0; ++i )
    {
        scale = ctrl.recordFrameAndDecide( scale, 40.0, 40.0, after, std::min( scale, 2 ) );
        if ( scale == 2 ) firstX2 = i;
    }
    ASSERT_TRUE( firstX2 >= 0 && firstX2 <= 14 );
}

/* r3 adversary pass 2 A4: keep-floor window resets every five presentations (alternating Auto target picks) on a
 * hole rung (x4 presented at x1, x8 presentable) still retire x4 and reach x8. Sweep over the reset period 1..8
 * presentations: x8 is reached within 8 x (period + 1) frames whenever a post-warmup sample fits in the period. */
TEST(PlaybackQualityAutoSampler, CpuAutoScaleR3cA4RepeatedWindowResetsStillRetireAHoleRung)
{
    const double budgetMs = 1000.0 / 24.0;
    const auto presented = []( int s ) { return s == 4 ? 1 : s; };
    for ( int period = 1; period <= 8; ++period )
    {
        PlaybackQualityCpuAutoScaleController ctrl;
        ctrl.reset();
        int scale = 4;
        int achieved = presented( scale );
        int reachedAt = -1;
        for ( int i = 0; i < 400 && reachedAt < 0; ++i )
        {
            if ( i > 0 && i % period == 0 ) ctrl.resetWindows();
            scale = ctrl.recordFrameAndDecide( scale, 55.0, 55.0, budgetMs, achieved );
            achieved = presented( scale );
            if ( scale == 8 ) reachedAt = i;
        }
        const bool sampleFits = period > PlaybackQualityCpuAutoScaleController::kWarmupFrames;
        if ( sampleFits )
        {
            ASSERT_TRUE( reachedAt >= 0 );
            ASSERT_TRUE( reachedAt <= 8 * ( period + 1 ) );
        }
    }
}

/* r3 adversary pass 2 A1/A2 wiring: the controller's render span opens at drawFrame entry (the slot prologue counted)
 * and subtracts a raw-prefetch in-flight wait taken on the render thread; finishPresentedFrame reads it. */
TEST(PlaybackQualityAutoSampler, CpuAutoScaleR3cWiringRenderSpan)
{
    const QString render = cpuAutoScaleSourceFile( "platform/qt/RenderFrameThread.cpp" );
    ASSERT_FALSE( render.isEmpty() );
    const QString draw = cpuAutoScaleBodyBetween(
        render, QStringLiteral( "void RenderFrameThread::drawFrame( int slotIndex," ),
        QStringLiteral( "QStringLiteral(\"render_thread_total_ms\")" ) );
    ASSERT_FALSE( draw.isEmpty() );
    /* r4: the entry stamp is cpuAutoRenderEntryStageTime (r3's second drawFrameEntryStageTime redeclared the
     * detailed-timeline stamp and MLVApp did not compile, build-final-2); the wait is the thread's cumulative
     * difference (adversary r3 pass 3 A2/A4/A5, CpuAutoScaleR4WiringThreadWaitTotalAndProducer). */
    ASSERT_EQ( 1, draw.count( QStringLiteral( "const double drawFrameEntryStageTime" ) ) );
    const int entry = draw.indexOf( QStringLiteral( "const double cpuAutoRenderEntryStageTime = mlv_stage_timing_now();" ) );
    const int slotRef = draw.indexOf( QStringLiteral( "FrameSlot &slot = m_frameSlots[slotIndex];" ) );
    const int renderStart = draw.indexOf( QStringLiteral( "const double render_start = mlv_stage_timing_now();" ) );
    const int key = draw.indexOf( QStringLiteral( "QStringLiteral(\"cpu_auto_render_active_ms\")" ) );
    ASSERT_TRUE( entry >= 0 && slotRef > entry && renderStart > slotRef && key > renderStart );
    const QString span = draw.mid( key, 600 );
    ASSERT_TRUE( span.contains( QStringLiteral( "renderThreadEndStageTime - cpuAutoRenderEntryStageTime" ) ) );
    ASSERT_TRUE( span.contains( QStringLiteral( "cpuAutoRenderThreadWaitMs" ) ) );
    const QString source = cpuAutoScaleSourceFile( "platform/qt/MainWindow.cpp" );
    const QString finish = cpuAutoScaleBodyBetween(
        source, QStringLiteral( "void MainWindow::finishPresentedFrame(" ),
        QStringLiteral( "splitStep( playback_startup_split::StepAuto );" ) );
    ASSERT_TRUE( finish.contains( QStringLiteral( "stageTiming.value( QStringLiteral(\"cpu_auto_render_active_ms\") )" ) ) );
}

/* r3 adversary pass 1 (d75059fc) A7 wiring: a Phase3 worker recon the render REFUSED (it rendered its own) is not
 * charged to the presented frame: phase3_recon_active_ms is removed once renderConsumedWorkerRecon is known false. */
TEST(PlaybackQualityAutoSampler, CpuAutoScaleR3cA7RefusedWorkerReconIsNotCharged)
{
    const QString render = cpuAutoScaleSourceFile( "platform/qt/RenderFrameThread.cpp" );
    ASSERT_FALSE( render.isEmpty() );
    const QString draw = cpuAutoScaleBodyBetween(
        render, QStringLiteral( "void RenderFrameThread::drawFrame( int slotIndex," ),
        QStringLiteral( "QStringLiteral(\"render_thread_total_ms\")" ) );
    ASSERT_FALSE( draw.isEmpty() );
    const int published = draw.indexOf( QStringLiteral( "QStringLiteral(\"phase3_recon_active_ms\"), workerReconActiveMs" ) );
    const int gate = draw.indexOf( QStringLiteral( "if( !renderConsumedWorkerRecon )" ) );
    const int removed = draw.indexOf( QStringLiteral( "slot.stageTimingTelemetry.remove( QStringLiteral(\"phase3_recon_active_ms\") );" ) );
    ASSERT_TRUE( published >= 0 && gate > published && removed > gate );
}

/* r3 (adversary r2 A2) behaviour + timing sweep: the adversary's frames -- 38 ms in the r2 spans, 42 ms cadence --
 * plus the early window (the early timerFrameEvent) 0..8 ms (step 0.5) and the dispatch tail (owned RGB16 copy)
 * 0..8 ms (step 0.5). At the 14th present x2 steps down to x4 exactly when the sum crosses 0.95 x budget (39.58 ms);
 * the adversary's 4 ms copy alone, and the 4 ms early advance alone, each make it 42 ms and step down. */
TEST(PlaybackQualityAutoSampler, CpuAutoScaleR3A2EarlyAdvanceAndOwnedCopyAreWork)
{
    const double budgetMs = 1000.0 / 24.0;
    int points = 0;
    int down = 0;
    int held = 0;
    for ( int e = 0; e <= 16; ++e )
    {
        for ( int t = 0; t <= 16; ++t )
        {
            ++points;
            PlaybackCpuAutoScaleWorkSpans s = cpuAutoWorkSpans( 30.0, 4.0, 2.0, 1.0, 1.0 );
            s.drawReadyEarlyMs = 0.5 * e;
            s.dispatchTailMs = 0.5 * t;
            const double workMs = playbackCpuAutoScaleWorkMs( s );
            ASSERT_TRUE( std::fabs( workMs - ( 38.0 + 0.5 * e + 0.5 * t ) ) < 1e-9 );
            PlaybackQualityCpuAutoScaleController ctrl;
            ctrl.reset();
            int scale = 2;
            for ( int i = 0; i < 14; ++i )
                scale = ctrl.recordFrameAndDecide( scale, workMs, 42.0, budgetMs );
            const bool over = workMs > budgetMs * 0.95;
            ASSERT_EQ( over ? 4 : 2, scale );
            over ? ++down : ++held;
            if ( ( e == 8 && t == 0 ) || ( e == 0 && t == 8 ) ) ASSERT_EQ( 4, scale );
        }
    }
    ASSERT_EQ( 289, points );
    ASSERT_TRUE( down > 0 && held > 0 );
}

/* CPU-AUTO-RESOLUTION-CADENCE-1 r4 (adversary r3 pass 3 A1): keep-floor window resets at ANY period -- including
 * every 1..4 presentations, which r3's sweep exempted -- cannot hold a hole rung. The adversary's input: CPU Auto,
 * current x4 presented at x1, x8 presentable, 24 fps, 55 ms work and cadence, Auto Target alternating 24/30 after
 * every four presentations (resetWindows each time). Sweep: reset period 1..8 x work 40..96 ms (step 4); x4 retires
 * within kWarmupFrames + kUnpresentableSamples presentations and the overload reaches x8 within that plus 2 frames. */
TEST(PlaybackQualityAutoSampler, CpuAutoScaleR4A1ResetsAtAnyPeriodRetireAHoleRung)
{
    const double budgetMs = 1000.0 / 24.0;
    const auto presented = []( int s ) { return s == 4 ? 1 : s; };
    const int bound = PlaybackQualityCpuAutoScaleController::kWarmupFrames
                    + PlaybackQualityCpuAutoScaleController::kUnpresentableSamples + 2;
    int points = 0;
    for ( int period = 1; period <= 8; ++period )
    {
        for ( int w = 40; w <= 96; w += 4 )
        {
            ++points;
            PlaybackQualityCpuAutoScaleController ctrl;
            ctrl.reset();
            int scale = 4;
            int achieved = presented( scale );
            int reachedAt = -1;
            for ( int i = 0; i < 400 && reachedAt < 0; ++i )
            {
                if ( i > 0 && i % period == 0 ) ctrl.resetWindows();
                scale = ctrl.recordFrameAndDecide( scale, static_cast<double>( w ), static_cast<double>( w ),
                                                   budgetMs, achieved );
                achieved = presented( scale );
                if ( scale == 8 ) reachedAt = i;
            }
            ASSERT_TRUE( reachedAt >= 0 );
            ASSERT_TRUE( reachedAt <= bound );
            ASSERT_TRUE( ctrl.rungRetired( 4 ) );
        }
    }
    ASSERT_EQ( 8 * 15, points );
}

/* r4 (A1): the in-flight guard is kept -- the first kWarmupFrames presentations after a REAL rung change never count,
 * so frames still in flight at the old rung cannot retire the new one; a presentable rung is never retired. */
TEST(PlaybackQualityAutoSampler, CpuAutoScaleR4A1InFlightFramesAfterAStepNeverRetire)
{
    const double budgetMs = 1000.0 / 24.0;
    PlaybackQualityCpuAutoScaleController ctrl;
    ctrl.reset();
    /* x2 is presentable; after the step to x2 the next kWarmupFrames presentations still arrive at x1 (in flight). */
    int scale = 2;
    for ( int i = 0; i < PlaybackQualityCpuAutoScaleController::kWarmupFrames; ++i )
    {
        ctrl.resetWindows();
        scale = ctrl.recordFrameAndDecide( scale, 20.0, 41.0, budgetMs, 1 );
        ASSERT_EQ( 2, scale );
    }
    for ( int i = 0; i < 300; ++i )
    {
        if ( i % 3 == 0 ) ctrl.resetWindows();
        scale = ctrl.recordFrameAndDecide( scale, 30.0, 41.0, budgetMs, scale );
    }
    ASSERT_TRUE( !ctrl.rungRetired( 2 ) );
    ASSERT_EQ( 2, scale );
}

/* r4 (adversary r3 pass 3 A2/A4/A5): an active span subtracts EVERY wait the thread took inside it. A4's input: frame
 * 20 waits 12 ms for in-flight raw and proves corrupt; recovery reads frame 19 after a second 3 ms wait; 54 ms of wall
 * time is 39 ms of work (the last-read snapshot kept only 3 ms -> 51 ms). A2's input: an inline recon's 8 ms raw wait
 * inside a 46 ms render span is 38 ms. A5's: an 8 ms AMaZE cache poll inside the span is subtracted the same way.
 * Property sweep against the exact oracle max(0, span - max(0, wait)), and non-finite inputs. */
TEST(PlaybackQualityAutoSampler, CpuAutoScaleR4ActiveSpanSubtractsEveryThreadWait)
{
    ASSERT_TRUE( std::fabs( playbackCpuAutoActiveSpanMs( 54.0, 12.0 + 3.0 ) - 39.0 ) < 1e-9 );
    ASSERT_TRUE( std::fabs( playbackCpuAutoActiveSpanMs( 46.0, 8.0 ) - 38.0 ) < 1e-9 );
    ASSERT_TRUE( playbackCpuAutoActiveSpanMs( 5.0, 8.0 ) == 0.0 );
    ASSERT_TRUE( playbackCpuAutoActiveSpanMs( std::nan( "" ), 1.0 ) == 0.0 );
    ASSERT_TRUE( playbackCpuAutoActiveSpanMs( 10.0, std::nan( "" ) ) == 10.0 );
    ASSERT_TRUE( playbackCpuAutoActiveSpanMs( 10.0, -4.0 ) == 10.0 );
    ASSERT_TRUE( playbackCpuAutoActiveSpanMs( -1.0, 0.0 ) == 0.0 );
    int points = 0;
    for ( int s = 0; s <= 200; ++s )
    {
        for ( int w = -8; w <= 240; w += 2 )
        {
            ++points;
            const double span = 0.5 * s;
            const double wait = 0.5 * w;
            const double oracle = std::max( 0.0, span - std::max( 0.0, wait ) );
            ASSERT_TRUE( std::fabs( playbackCpuAutoActiveSpanMs( span, wait ) - oracle ) < 1e-12 );
        }
    }
    ASSERT_EQ( 201 * 125, points );
}

/* r4 timing sweep (TIMING-BOUND-SWEEP-TEST-BEFORE-LEGS-1): the waits are timing inputs of the controller's sample. Over
 * active work 30..50 ms (step 0.5) and total in-span wait 0..20 ms (step 0.5, split across two waits as in A4), the
 * x2 -> x4 step at the 14th presentation depends on the active work alone: it steps exactly when work > 0.95 x budget
 * (39.58 ms at 24 fps), whatever the wait. Before r4 the render span kept all but the last wait. */
TEST(PlaybackQualityAutoSampler, CpuAutoScaleR4WaitSweepDecisionFollowsActiveWorkOnly)
{
    const double budgetMs = 1000.0 / 24.0;
    int points = 0;
    int down = 0;
    int held = 0;
    for ( int a = 60; a <= 100; ++a )
    {
        for ( int w = 0; w <= 40; ++w )
        {
            ++points;
            const double active = 0.5 * a;
            const double firstWait = 0.25 * w;
            const double secondWait = 0.25 * w;
            const double span = active + firstWait + secondWait;
            PlaybackCpuAutoScaleWorkSpans s;
            s.renderWorkMs = playbackCpuAutoActiveSpanMs( span, firstWait + secondWait );
            const double workMs = playbackCpuAutoScaleWorkMs( s );
            ASSERT_TRUE( std::fabs( workMs - active ) < 1e-9 );
            PlaybackQualityCpuAutoScaleController ctrl;
            ctrl.reset();
            int scale = 2;
            for ( int i = 0; i < 14; ++i )
                scale = ctrl.recordFrameAndDecide( scale, workMs, 41.0, budgetMs );
            const bool over = active > budgetMs * 0.95;
            ASSERT_EQ( over ? 4 : 2, scale );
            over ? ++down : ++held;
        }
    }
    ASSERT_EQ( 41 * 41, points );
    ASSERT_TRUE( down > 0 && held > 0 );
}

/* r4 (adversary r3 pass 3 A3): the Phase3 worker's decode counts only when its raw made the frame. A3's input: recon
 * reuse disabled, prefetch disabled, an 8 ms worker decode and 35 ms of fallback + present work: the fallback obtained
 * its own raw, so the sample is 35 ms, not 43 ms. Full truth table. */
TEST(PlaybackQualityAutoSampler, CpuAutoScaleR4A3WorkerDecodeCountsOnlyWhenItsRawMadeTheFrame)
{
    for ( int m = 0; m < 8; ++m )
    {
        const bool decoded = ( m & 1 ) != 0;
        const bool held = ( m & 2 ) != 0;
        const bool ownRead = ( m & 4 ) != 0;
        ASSERT_EQ( decoded && held && !ownRead, playbackCpuAutoWorkerRawContributed( decoded, held, ownRead ) );
    }
    PlaybackCpuAutoScaleWorkSpans s;
    s.renderWorkMs = 35.0;
    s.phase3DecodeMs = playbackCpuAutoWorkerRawContributed( true, true, true ) ? 8.0 : 0.0;
    ASSERT_TRUE( std::fabs( playbackCpuAutoScaleWorkMs( s ) - 35.0 ) < 1e-9 );
    s.phase3DecodeMs = playbackCpuAutoWorkerRawContributed( true, true, false ) ? 8.0 : 0.0;
    ASSERT_TRUE( std::fabs( playbackCpuAutoScaleWorkMs( s ) - 43.0 ) < 1e-9 );
}

/* r4 (adversary r3 pass 3 A6): a prefetch hit's producer cost is in the sample. A6's input: an LJ92 ready hit the
 * prefetch worker decoded in 24 ms, 2 ms for Phase3 to obtain it, 20 ms for the rest, 42 ms cadence at 24 fps: 46 ms
 * steps x2 -> x4 (22 ms held x2). A direct decode adds nothing (it is inside its reader's span). */
TEST(PlaybackQualityAutoSampler, CpuAutoScaleR4A6PrefetchProducerCostIsWork)
{
    ASSERT_TRUE( playbackCpuAutoRawProducerMs( true, 24.0 ) == 24.0 );
    ASSERT_TRUE( playbackCpuAutoRawProducerMs( false, 24.0 ) == 0.0 );
    ASSERT_TRUE( playbackCpuAutoRawProducerMs( true, -1.0 ) == 0.0 );
    ASSERT_TRUE( playbackCpuAutoRawProducerMs( true, std::nan( "" ) ) == 0.0 );
    const double budgetMs = 1000.0 / 24.0;
    PlaybackCpuAutoScaleWorkSpans s;
    s.phase3DecodeMs = 2.0;
    s.renderWorkMs = 20.0;
    s.rawProducerMs = playbackCpuAutoRawProducerMs( true, 24.0 );
    const double workMs = playbackCpuAutoScaleWorkMs( s );
    ASSERT_TRUE( std::fabs( workMs - 46.0 ) < 1e-9 );
    PlaybackQualityCpuAutoScaleController ctrl;
    ctrl.reset();
    int scale = 2;
    for ( int i = 0; i < 14; ++i )
        scale = ctrl.recordFrameAndDecide( scale, workMs, 42.0, budgetMs );
    ASSERT_EQ( 4, scale );
}

/* r4 wiring (A2-A6): video_mlv.c books every wait into the thread's cumulative total (the in-flight condvar wait, the
 * PROBING wait, the AMaZE cache poll) and counts own raw reads (Direct and a prefetch hit); the decode and recon
 * workers and drawFrame take differences of it; drawFrame drops a worker decode the render did not consume and
 * publishes the producer cost; finishPresentedFrame reads it. */
TEST(PlaybackQualityAutoSampler, CpuAutoScaleR4WiringThreadWaitTotalAndProducer)
{
    const QString core = cpuAutoScaleSourceFile( "src/mlv/video_mlv.c" );
    ASSERT_FALSE( core.isEmpty() );
    const QString tryCopy = cpuAutoScaleBodyBetween(
        core, QStringLiteral( "static int mlv_raw_uint16_prefetch_try_copy(mlvObject_t * video," ),
        QStringLiteral( "*claimGeneration = video->raw_uint16_prefetch_generation;" ) );
    ASSERT_TRUE( tryCopy.contains( QStringLiteral( "mlv_note_thread_wait(waitStart, waitEnd);" ) ) );
    const QString direct = cpuAutoScaleBodyBetween(
        core, QStringLiteral( "static int getMlvRawFrameUint16Direct(mlvObject_t * video, uint64_t frameIndex, uint16_t * unpackedFrame)\n{" ),
        QStringLiteral( "static int getMlvRawFrameUint16DirectStatus(mlvObject_t * video, uint64_t frameIndex, uint16_t * unpackedFrame)\n{" ) );
    ASSERT_TRUE( direct.contains( QStringLiteral( "++g_mlv_thread_raw_read_count;" ) ) );
    ASSERT_TRUE( direct.contains( QStringLiteral( "mlv_note_thread_wait(probingWaitStart, mlv_stage_timing_now());" ) ) );
    const QString uint16Reader = cpuAutoScaleBodyBetween(
        core, QStringLiteral( "int getMlvRawFrameUint16(mlvObject_t * video, uint64_t frameIndex, uint16_t * unpackedFrame)\n{" ),
        QStringLiteral( "/* A miss: this reader holds the claim" ) );
    ASSERT_TRUE( uint16Reader.contains( QStringLiteral( "++g_mlv_thread_raw_read_count;" ) ) );
    const int poll = core.indexOf( QStringLiteral( "const double cacheWaitStart = mlv_stage_timing_now();" ) );
    ASSERT_TRUE( poll >= 0 );
    const QString pollBody = core.mid( poll, 1600 );
    ASSERT_TRUE( pollBody.contains( QStringLiteral( "mlv_note_thread_wait(cacheWaitStart, mlv_stage_timing_now());\n                memcpy(outputFrame," ) ) );
    ASSERT_TRUE( pollBody.contains( QStringLiteral( "usleep(100);\n        }\n        mlv_note_thread_wait(cacheWaitStart, mlv_stage_timing_now());" ) ) );

    const QString render = cpuAutoScaleSourceFile( "platform/qt/RenderFrameThread.cpp" );
    ASSERT_FALSE( render.isEmpty() );
    const QString decode = cpuAutoScaleBodyBetween(
        render, QStringLiteral( "void RenderFrameThread::decodeFrameForWorker(" ),
        QStringLiteral( "void RenderFrameThread::signalDecodeDoneFromWorker(" ) );
    ASSERT_TRUE( decode.contains( QStringLiteral( "const double decodeActiveStartThreadWaitMs = getMlvThreadWaitTotalMilliseconds();" ) ) );
    ASSERT_TRUE( decode.contains( QStringLiteral( "getMlvThreadWaitTotalMilliseconds() - decodeActiveStartThreadWaitMs" ) ) );
    ASSERT_TRUE( render.contains( QStringLiteral( "getMlvThreadWaitTotalMilliseconds() - reconActiveStartThreadWaitMs" ) ) );
    const QString draw = cpuAutoScaleBodyBetween(
        render, QStringLiteral( "void RenderFrameThread::drawFrame( int slotIndex," ),
        QStringLiteral( "QStringLiteral(\"render_thread_total_ms\")" ) );
    ASSERT_FALSE( draw.isEmpty() );
    const int entryWait = draw.indexOf( QStringLiteral( "const double cpuAutoRenderEntryThreadWaitMs = getMlvThreadWaitTotalMilliseconds();" ) );
    const int entryReads = draw.indexOf( QStringLiteral( "const uint64_t cpuAutoRenderEntryRawReads = getMlvThreadRawReadCount();" ) );
    const int slotRef = draw.indexOf( QStringLiteral( "FrameSlot &slot = m_frameSlots[slotIndex];" ) );
    ASSERT_TRUE( entryWait >= 0 && entryReads > entryWait && slotRef > entryReads );
    const int key = draw.indexOf( QStringLiteral( "QStringLiteral(\"cpu_auto_render_active_ms\")" ) );
    ASSERT_TRUE( key > slotRef );
    ASSERT_TRUE( draw.mid( key, 300 ).contains( QStringLiteral( "playbackCpuAutoActiveSpanMs( ( renderThreadEndStageTime - cpuAutoRenderEntryStageTime ) * 1000.0" ) ) );
    ASSERT_TRUE( draw.contains( QStringLiteral( "getMlvThreadWaitTotalMilliseconds() - cpuAutoRenderEntryThreadWaitMs" ) ) );
    const int gate = draw.indexOf( QStringLiteral( "playbackCpuAutoWorkerRawContributed( workerDecodedRaw,\n                                             decodedRawFrame != nullptr && !cpuAutoRenderRefusedWorkerRaw,\n                                             cpuAutoRenderReadOwnRaw );" ) );
    const int removed = draw.indexOf( QStringLiteral( "slot.stageTimingTelemetry.remove( QStringLiteral(\"phase3_decode_active_ms\") );" ) );
    ASSERT_TRUE( gate > key && removed > gate );
    ASSERT_TRUE( draw.contains( QStringLiteral( "QStringLiteral(\"cpu_auto_raw_producer_ms\")" ) ) );

    const QString source = cpuAutoScaleSourceFile( "platform/qt/MainWindow.cpp" );
    const QString finish = cpuAutoScaleBodyBetween(
        source, QStringLiteral( "void MainWindow::finishPresentedFrame(" ),
        QStringLiteral( "splitStep( playback_startup_split::StepAuto );" ) );
    ASSERT_TRUE( finish.contains( QStringLiteral( "workSpans.rawProducerMs = stageTiming.value( QStringLiteral(\"cpu_auto_raw_producer_ms\") ).toDouble();" ) ) );
}

/* r4 fix iteration 1 (adversary r4 pass on d128b634) A1/A3/A4 wiring.
 * A1: a render that held the worker's raw but made its frame another way (the Processed8 fallback to a processed8
 * cache hit; a refused Debayered16 reconned slot) sets cpuAutoRenderRefusedWorkerRaw, which the gate reads.
 * A3: only a prefetch WORKER's decode is an uncharged producer cost -- a foreground-stored slot records 0, and the
 * first copy takes the cost and zeroes it (counts once); the sample reads producerMs, never frameLj92Ms.
 * A4: an inline recon's saved read counts only when the inline recon was consumed. */
TEST(PlaybackQualityAutoSampler, CpuAutoScaleR4bWiringRefusedRawUnchargedProducerInlineGate)
{
    const QString render = cpuAutoScaleSourceFile( "platform/qt/RenderFrameThread.cpp" );
    ASSERT_FALSE( render.isEmpty() );
    const QString draw = cpuAutoScaleBodyBetween(
        render, QStringLiteral( "void RenderFrameThread::drawFrame( int slotIndex," ),
        QStringLiteral( "QStringLiteral(\"render_thread_total_ms\")" ) );
    ASSERT_FALSE( draw.isEmpty() );
    const int decl = draw.indexOf( QStringLiteral( "bool cpuAutoRenderRefusedWorkerRaw = false;" ) );
    const int p8Fallback = draw.indexOf( QStringLiteral( "getMlvProcessedFrame8Scaled( m_pMlvObject," ) );
    const int p8Refused = draw.indexOf( QStringLiteral( "if( decodedRawFrame ) cpuAutoRenderRefusedWorkerRaw = true;" ) );
    ASSERT_TRUE( decl >= 0 && p8Fallback > decl && p8Refused > p8Fallback );
    const int d16Consumed = draw.indexOf( QStringLiteral( "const bool consumedPhase3Recon =" ) );
    const int d16Refused = draw.indexOf( QStringLiteral( "if( decodedRawFrame != nullptr && decodedRawFrameAlreadyReconned && !consumedPhase3Recon )\n            cpuAutoRenderRefusedWorkerRaw = true;" ) );
    ASSERT_TRUE( d16Consumed > decl && d16Refused > d16Consumed );
    ASSERT_TRUE( draw.contains( QStringLiteral( "const bool inlineReconReadTelemetry = rawFromWorker && !workerDecodedRaw && inlineReconConsumed;" ) ) );
    ASSERT_TRUE( draw.contains( QStringLiteral( "producerMs = workerRawTelemetry.producerMs;" ) ) );
    ASSERT_TRUE( draw.contains( QStringLiteral( "producerMs = getMlvLastRawUint16ProducerMilliseconds();" ) ) );
    const int producerKey = draw.indexOf( QStringLiteral( "QStringLiteral(\"cpu_auto_raw_producer_ms\")" ) );
    ASSERT_TRUE( producerKey >= 0 );
    ASSERT_FALSE( draw.mid( producerKey - 1200, 1200 ).contains( QStringLiteral( "frameLj92Ms" ) ) );
    ASSERT_TRUE( render.contains( QStringLiteral( "raw.producerMs = getMlvLastRawUint16ProducerMilliseconds();" ) ) );

    const QString core = cpuAutoScaleSourceFile( "src/mlv/video_mlv.c" );
    ASSERT_FALSE( core.isEmpty() );
    /* the foreground store (mlv_raw_uint16_prefetch_store_frame) records no uncharged cost */
    ASSERT_TRUE( core.contains( QStringLiteral( "video->raw_uint16_prefetch_slot_decode_ms[slot] = decodeMs;\n                /* r4 (adversary r4 A3): a foreground reader's decode is charged in that reader's span. */\n                video->raw_uint16_prefetch_slot_uncharged_ms[slot] = 0.0;" ) ) );
    /* the worker's publish records it */
    ASSERT_TRUE( core.contains( QStringLiteral( "video->raw_uint16_prefetch_slot_uncharged_ms[slot] = workerLj92Ms;" ) ) );
    /* the copy takes it once */
    const QString tryCopy = cpuAutoScaleBodyBetween(
        core, QStringLiteral( "static int mlv_raw_uint16_prefetch_try_copy(mlvObject_t * video," ),
        QStringLiteral( "else if (!video->raw_uint16_prefetch_stop" ) );
    const int take = tryCopy.indexOf( QStringLiteral( "g_mlv_last_raw_uint16_producer_ms = video->raw_uint16_prefetch_slot_uncharged_ms[slot];" ) );
    const int zero = tryCopy.indexOf( QStringLiteral( "video->raw_uint16_prefetch_slot_uncharged_ms[slot] = 0.0;" ) );
    ASSERT_TRUE( take >= 0 && zero > take );
    /* a direct decode leaves it 0 (reset at entry and in the per-entry reset list) */
    ASSERT_TRUE( core.contains( QStringLiteral( "X(double, g_mlv_last_raw_uint16_producer_ms, 0.0)" ) ) );
    ASSERT_TRUE( core.contains( QStringLiteral( "g_mlv_last_raw_uint16_inflight_wait_ms = 0.0;\n    g_mlv_last_raw_uint16_producer_ms = 0.0;" ) ) );
}

/* r4 fix iteration 2 (adversary r4 pass on be302fae) A3: the OutputProcessed16 branch hands the processed16 entry only
 * its destination buffer -- it never consumes the worker's Bayer, and a processed16 cache hit reads no raw -- so a held
 * worker raw is marked refused there and its decode is not charged. */
TEST(PlaybackQualityAutoSampler, CpuAutoScaleR4cProcessed16NeverConsumesTheWorkerRaw)
{
    const QString render = cpuAutoScaleSourceFile( "platform/qt/RenderFrameThread.cpp" );
    ASSERT_FALSE( render.isEmpty() );
    const QString draw = cpuAutoScaleBodyBetween(
        render, QStringLiteral( "void RenderFrameThread::drawFrame( int slotIndex," ),
        QStringLiteral( "QStringLiteral(\"render_thread_total_ms\")" ) );
    ASSERT_FALSE( draw.isEmpty() );
    const int branch = draw.indexOf( QStringLiteral( "else if ( outputMode == OutputProcessed16 && !slot.rawImage16.empty() )" ) );
    const int entry = draw.indexOf( QStringLiteral( "getMlvProcessedFrame16Scaled( m_pMlvObject," ), branch );
    const int refused = draw.indexOf( QStringLiteral( "if( decodedRawFrame ) cpuAutoRenderRefusedWorkerRaw = true;   /* r4 (adversary r4 pass 2 A3) */" ), branch );
    const int next = draw.indexOf( QStringLiteral( "else if ( outputMode == OutputDebayered16 && !slot.rawImage16.empty() )" ), branch );
    ASSERT_TRUE( branch >= 0 && entry > branch && refused > entry && next > refused );
    ASSERT_TRUE( playbackCpuAutoWorkerRawContributed( true, true && !true, false ) == false );
}

/* r4 fix iteration 1 A3 behaviour: the producer cost of one worker-decoded slot counts once over any number of copies,
 * and a foreground-stored slot (whose decode its reader already paid) adds nothing however often it is copied. The
 * model is the slot rule above: uncharged = worker ? decode : 0; a copy takes uncharged and zeroes it. */
TEST(PlaybackQualityAutoSampler, CpuAutoScaleR4bProducerCostCountsOncePerWorkerDecode)
{
    for ( int copies = 1; copies <= 6; ++copies )
    {
        for ( int worker = 0; worker <= 1; ++worker )
        {
            double uncharged = worker ? 24.0 : 0.0;   /* the publish */
            double charged = 0.0;
            for ( int c = 0; c < copies; ++c )
            {
                const double taken = uncharged;     /* the copy */
                uncharged = 0.0;
                charged += playbackCpuAutoRawProducerMs( true, taken );
            }
            ASSERT_TRUE( std::fabs( charged - ( worker ? 24.0 : 0.0 ) ) < 1e-12 );
        }
    }
}
