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
    ctrl.reset( 1 );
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
    ASSERT_EQ( 8, ctrl.minAllowedScale() );

    /* On a fresh fast/future CPU play starting at 8 (no failed rungs), it upgrades 8 -> 4 -> 2 -> 1. */
    ctrl.reset( 8 );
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
    ctrl.reset( 2 );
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
    ctrl.reset( 2 );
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
    ctrl.reset( 2 );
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
        ctrl.reset( 2 );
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
        ctrl.reset( 2 );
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
        ctrl.reset( 2 );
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
    ASSERT_TRUE( source.count( QStringLiteral( "playbackScalePolicyPinsFastDualIsoX8(" ) ) >= 2 );
    /* A5: active work, not queue wait; cadence from the presenter hand-off. */
    ASSERT_FALSE( finish.contains( QStringLiteral( "+ m_lastDrawFrameReadyTotalMs;" ) ) );
    ASSERT_TRUE( finish.contains( QStringLiteral( "playbackCpuAutoScaleWorkMs(" ) ) );
    ASSERT_TRUE( finish.contains( QStringLiteral( "playback_prep_worker_build_ms" ) ) );
    ASSERT_TRUE( finish.contains( QStringLiteral( "m_lastPlaybackPresentEndStageTime" ) ) );
    /* A7: the clip's own rate, never 24 fps for a 1 fps clip. */
    ASSERT_FALSE( finish.contains( QStringLiteral( "getPlaybackFramerate() > 1.0" ) ) );
    ASSERT_TRUE( finish.contains( QStringLiteral( "playbackCpuAutoScaleBudgetMs(" ) ) );
    /* A3: the controller is capped at the finest rung the prep can present. */
    ASSERT_TRUE( finish.contains( QStringLiteral( "m_cpuAutoScaleX8Presentable" ) ) );
    /* A6: a conform change keeps the session floor. */
    const QString conform = cpuAutoScaleBodyBetween(
        source, QStringLiteral( "void MainWindow::applyPlaybackConformSettings( bool persist )" ),
        QStringLiteral( "refreshPlaybackFpsStatus();" ) );
    ASSERT_TRUE( conform.contains( QStringLiteral( "resetPlaybackQualityAutoRunState( true )" ) ) );
}
