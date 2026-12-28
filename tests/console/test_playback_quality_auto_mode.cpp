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

#include <QByteArray>
#include <QFile>
#include <QString>

#include <cstdlib>
#include <map>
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

/* CPU-AUTO-SCALE-RECOVERY-ON-MASTER-1: a 24 fps clip and two loads. */
constexpr double kCpuBudgetMs = 1000.0 / 24.0;

struct CpuSample
{
    double workMs;
    double presentMs;
};

constexpr CpuSample kCpuLight = { 10.0, 41.7 };
constexpr CpuSample kCpuHeavy = { 60.0, 60.0 };

struct CpuScaleRun
{
    PlaybackQualityCpuAutoScaleController ctrl;
    int scale;

    explicit CpuScaleRun( int startScale )
        : scale( startScale )
    {
        ctrl.reset( startScale );
    }

    int step( const CpuSample & sample )
    {
        scale = ctrl.recordFrameAndDecide(
            scale, sample.workMs, sample.presentMs, kCpuBudgetMs );
        return scale;
    }

    void feed( const CpuSample & sample, int count )
    {
        for ( int i = 0; i < count; ++i ) step( sample );
    }

    /* The number of samples until the scale is `target`; -1 when `limit`
     * samples were not enough. */
    int samplesUntil( int target, const CpuSample & sample, int limit )
    {
        for ( int i = 1; i <= limit; ++i )
        {
            if ( step( sample ) == target ) return i;
        }
        return -1;
    }
};

/* A passing overload of `steps` steps down from full resolution, then a light
 * load in the same Play. The first step back up comes at light sample 52, each
 * further one 28 samples (warmup and upgrade window) later. */
void expect_recovery_after_passing_overload( int steps )
{
    CpuScaleRun run( 1 );
    run.feed( kCpuHeavy, 14 * steps );
    ASSERT_EQ( 1 << steps, run.scale );

    std::vector<int> stepsUpAt;
    for ( int sample = 1; sample <= 2000; ++sample )
    {
        const int before = run.scale;
        run.step( kCpuLight );
        if ( run.scale != before )
        {
            ASSERT_EQ( before / 2, run.scale );
            stepsUpAt.push_back( sample );
        }
    }
    ASSERT_EQ( 1, run.scale );
    ASSERT_EQ( static_cast<size_t>( steps ), stepsUpAt.size() );
    for ( int i = 0; i < steps; ++i )
    {
        ASSERT_EQ( 52 + 28 * i, stepsUpAt[static_cast<size_t>( i )] );
    }
    ASSERT_EQ( 1, run.ctrl.minAllowedScale() );
}

/* Clears one environment variable for a row and puts it back. */
struct ScopedClearedEnv
{
    explicit ScopedClearedEnv( const char * name )
        : m_name( name ), m_wasSet( qEnvironmentVariableIsSet( name ) ), m_old( qgetenv( name ) )
    {
        qunsetenv( name );
    }
    ~ScopedClearedEnv()
    {
        if ( m_wasSet ) qputenv( m_name, m_old );
    }
    const char * m_name;
    bool m_wasSet;
    QByteArray m_old;
};

bool controller_owns( PlaybackQualityMode mode,
                      int envScale = 0,
                      int guiScale = 0,
                      bool pinnedX8 = false,
                      bool diagnostic = false,
                      bool playing = true,
                      bool cuda = false,
                      bool reconRequested = true )
{
    return playbackCpuAutoScaleControllerOwnsScale(
        playing, cuda, reconRequested, mode, envScale, guiScale, pinnedX8, diagnostic );
}

/* One Play in Auto quality, in the order of MainWindow::finishPresentedFrame:
 * the ownership, the sampler with both functions, then the controller. */
struct AutoQualityPlay
{
    PlaybackQualityAutoSampler sampler;
    PlaybackQualityCpuAutoScaleController ctrl;
    bool cuda;
    int targetFps;
    int scale;
    int startScale;
    bool hq = true;
    size_t intervals = 0;
    PlaybackQualityAutoDecisionReason reason = PlaybackQualityAutoDecisionReason::WarmupHq;

    explicit AutoQualityPlay( bool cudaUsable, int autoTargetFps = 24 )
        : cuda( cudaUsable ),
          targetFps( autoTargetFps ),
          scale( playbackQualityScaleFactorForMode(
              PlaybackQualityMode::Auto, false, cudaUsable, 3840, 2160 ) ),
          startScale( scale )
    {
        ctrl.reset( scale );
    }

    void present( const CpuSample & sample )
    {
        const bool owns = controller_owns(
            PlaybackQualityMode::Auto, 0, 0, false, false, true, cuda );
        sampler.recordFrameMs( sample.presentMs );
        ++intervals;
        if ( intervals % kWin == 0 )
        {
            const PlaybackQualityAutoSampler::Decision decision =
                playbackAutoDecisionForScaleOwner(
                    sampler.decideNextSlot( targetFps, /*dualIsoActive*/false ), owns, scale, hq );
            reason = decision.reason;
            scale = decision.scaleFactor;
            hq = decision.useHqMean23;
        }
        if ( owns )
        {
            scale = ctrl.recordFrameAndDecide(
                scale, sample.workMs, sample.presentMs, kCpuBudgetMs );
        }
    }
};

/* A function body of MainWindow.cpp, from its signature to the closing brace in
 * column 0, with every run of white space made one space. Empty when absent. */
QString main_window_function( const QString & signature )
{
    QFile file( repo_file_path( QStringLiteral( "platform/qt/MainWindow.cpp" ) ) );
    if ( !file.open( QIODevice::ReadOnly | QIODevice::Text ) ) return QString();
    const QString source = QString::fromUtf8( file.readAll() );
    const int begin = source.indexOf( signature );
    if ( begin < 0 ) return QString();
    const int end = source.indexOf( QStringLiteral( "\n}\n" ), begin );
    if ( end < 0 ) return QString();
    return source.mid( begin, end - begin ).simplified();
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
    /* Plain steps down keep every scale open: only a failed upgrade locks one. */
    ASSERT_EQ( 1, ctrl.minAllowedScale() );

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

/* CPU-AUTO-SCALE-RECOVERY-ON-MASTER-1, row 1. */
TEST(PlaybackQualityCpuAutoScaleRecovery, PassingOverloadOfOneStepRecoversInTheSamePlay)
{
    CpuScaleRun run( 1 );
    run.feed( kCpuHeavy, 14 );
    ASSERT_EQ( 2, run.scale );
    ASSERT_EQ( 1, run.ctrl.minAllowedScale() );

    expect_recovery_after_passing_overload( 1 );
}

TEST(PlaybackQualityCpuAutoScaleRecovery, PassingOverloadOfTwoStepsRecoversInTheSamePlay)
{
    expect_recovery_after_passing_overload( 2 );
}

TEST(PlaybackQualityCpuAutoScaleRecovery, PassingOverloadOfThreeStepsRecoversInTheSamePlay)
{
    expect_recovery_after_passing_overload( 3 );
}

/* Row 2: one present interval of 90 ms is enough for a step down. */
TEST(PlaybackQualityCpuAutoScaleRecovery, OneLateFrameCostsAtMostSixtySamples)
{
    CpuScaleRun run( 1 );
    run.feed( kCpuLight, 30 );
    ASSERT_EQ( 1, run.scale );
    run.step( CpuSample{ 10.0, 90.0 } );
    ASSERT_EQ( 2, run.scale );
    const int back = run.samplesUntil( 1, kCpuLight, 60 );
    ASSERT_EQ( 52, back );
}

/* Row 4: the age of the upgrade when its scale is left. 48 samples are the
 * probation; an older upgrade held, so leaving it is a plain step down. */
TEST(PlaybackQualityCpuAutoScaleRecovery, OnlyAnUpgradeInsideItsProbationLocksTheScale)
{
    std::map<int, int> limitByAge;
    for ( int lightSamples = 0; lightSamples <= 77; ++lightSamples )
    {
        CpuScaleRun run( 2 );
        ASSERT_EQ( 28, run.samplesUntil( 1, kCpuLight, 100 ) );
        run.feed( kCpuLight, lightSamples );
        ASSERT_EQ( 1, run.scale );
        const int heavySamples = run.samplesUntil( 2, kCpuHeavy, 100 );
        ASSERT_TRUE( heavySamples > 0 );
        limitByAge[lightSamples + heavySamples] = run.ctrl.minAllowedScale();
    }
    for ( int age = 14; age <= 80; ++age )
    {
        ASSERT_TRUE( limitByAge.count( age ) == 1 );
        const std::string limitAtAge = "age " + std::to_string( age ) + " limit "
            + std::to_string( limitByAge[age] );
        ASSERT_EQ( "age " + std::to_string( age ) + " limit " + ( age <= 48 ? "2" : "1" ),
                   limitAtAge );
    }
}

/* Row 5: a load that comes and goes. Each upgrade that is left again doubles
 * the wait for the next one, up to 384 samples, and reset() forgets it. */
TEST(PlaybackQualityCpuAutoScaleRecovery, RepeatedOverloadsWaitLongerForEachUpgrade)
{
    CpuScaleRun run( 1 );
    const int expected[] = { 52, 100, 196, 388, 388 };
    for ( const int samples : expected )
    {
        run.feed( kCpuLight, 60 );
        ASSERT_EQ( 1, run.scale );
        ASSERT_TRUE( run.samplesUntil( 2, kCpuHeavy, 100 ) > 0 );
        ASSERT_EQ( samples, run.samplesUntil( 1, kCpuLight, 1000 ) );
    }

    run.ctrl.reset( 1 );
    run.feed( kCpuHeavy, 14 );
    ASSERT_EQ( 2, run.scale );
    ASSERT_EQ( 52, run.samplesUntil( 1, kCpuLight, 1000 ) );
}

/* Row 6: little work, but the frames still come late. */
TEST(PlaybackQualityCpuAutoScaleRecovery, NoUpgradeWhileTheCadenceMissesItsBudget)
{
    CpuScaleRun run( 8 );
    for ( int i = 0; i < 200; ++i )
    {
        run.step( CpuSample{ 5.0, 60.0 } );
        ASSERT_EQ( 8, run.scale );
    }
}

/* An unknown cadence does not hold it back: no interval yet, or only gaps longer
 * than the 500 ms filter lets in. */
TEST(PlaybackQualityCpuAutoScaleRecovery, UnknownCadenceDoesNotBlockAnUpgrade)
{
    CpuScaleRun run( 8 );
    ASSERT_EQ( 28, run.samplesUntil( 4, CpuSample{ 5.0, 0.0 }, 100 ) );
    CpuScaleRun gaps( 2 );
    ASSERT_EQ( 28, gaps.samplesUntil( 1, CpuSample{ 5.0, 501.0 }, 100 ) );
}

/* One overload doubles the wait once, however many scales it steps through: only
 * the first of its steps leaves the scale of the latest upgrade. */
TEST(PlaybackQualityCpuAutoScaleRecovery, OneOverloadOfTwoStepsDoublesTheWaitOnce)
{
    CpuScaleRun run( 8 );
    run.feed( kCpuLight, 56 );
    ASSERT_EQ( 2, run.scale );
    run.feed( kCpuHeavy, 28 );
    ASSERT_EQ( 8, run.scale );
    ASSERT_EQ( 100, run.samplesUntil( 4, kCpuLight, 1000 ) );
}

/* The budget is one frame of the clip, at any positive rate. A clip of 1 fps that
 * is on time does not step down for 60 ms of work. */
TEST(PlaybackQualityCpuAutoScaleRecovery, TheBudgetFollowsAVerySlowClip)
{
    ASSERT_NEAR( 1000.0 / 24.0, playbackCpuAutoScaleBudgetMs( 24.0 ), 1e-9 );
    ASSERT_NEAR( 1000.0 / 60.0, playbackCpuAutoScaleBudgetMs( 60.0 ), 1e-9 );
    ASSERT_NEAR( 1000.0, playbackCpuAutoScaleBudgetMs( 1.0 ), 1e-9 );
    ASSERT_NEAR( 2000.0, playbackCpuAutoScaleBudgetMs( 0.5 ), 1e-9 );
    /* No usable rate: 24 fps. */
    ASSERT_NEAR( 1000.0 / 24.0, playbackCpuAutoScaleBudgetMs( 0.0 ), 1e-9 );
    ASSERT_NEAR( 1000.0 / 24.0, playbackCpuAutoScaleBudgetMs( -1.0 ), 1e-9 );

    PlaybackQualityCpuAutoScaleController ctrl;
    ctrl.reset( 2 );
    int scale = 2;
    for ( int i = 0; i < 28; ++i )
    {
        scale = ctrl.recordFrameAndDecide(
            scale, 60.0, 1000.0, playbackCpuAutoScaleBudgetMs( 1.0 ) );
        ASSERT_TRUE( scale <= 2 );
    }
}

/* Row 7: a machine that holds the rate only at scale 4. */
TEST(PlaybackQualityCpuAutoScaleRecovery, SlowMachineSettlesAfterOneFailedTrial)
{
    CpuScaleRun run( 1 );
    std::vector<int> scales;
    int lastMove = 0;
    for ( int sample = 1; sample <= 94 + 2000; ++sample )
    {
        const int before = run.scale;
        run.step( before <= 2 ? kCpuHeavy : kCpuLight );
        if ( run.scale != before )
        {
            scales.push_back( run.scale );
            lastMove = sample;
        }
    }
    ASSERT_EQ( 4u, scales.size() );
    ASSERT_EQ( 2, scales[0] );
    ASSERT_EQ( 4, scales[1] );
    ASSERT_EQ( 2, scales[2] );
    ASSERT_EQ( 4, scales[3] );
    ASSERT_EQ( 94, lastMove );
    ASSERT_EQ( 4, run.ctrl.minAllowedScale() );
}

/* Row 8: who sets the scale. The three rows before the table name the cases in
 * which the rule changed. */
TEST(PlaybackQualityScaleOwner, AutoQualityBelongsToTheControllerWithoutCuda)
{
    ASSERT_TRUE( controller_owns( PlaybackQualityMode::Auto ) );
    ASSERT_FALSE( controller_owns( PlaybackQualityMode::Auto, 0, 0, false, false, true, /*cuda*/true ) );
    ASSERT_FALSE( controller_owns( PlaybackQualityMode::Auto, 0, 0, false, /*diagnostic*/true ) );
}

TEST(PlaybackQualityScaleOwner, EnvAutoBelongsToTheControllerWhateverTheGuiSays)
{
    ASSERT_TRUE( controller_owns( PlaybackQualityMode::HighQuality, -1, 0 ) );
    ASSERT_TRUE( controller_owns( PlaybackQualityMode::HighQuality, -1, 4 ) );
}

TEST(PlaybackQualityScaleOwner, APinnedX8BelongsToThePolicy)
{
    ASSERT_FALSE( controller_owns( PlaybackQualityMode::Fast, 0, 0, /*pinnedX8*/true ) );
}

TEST(PlaybackQualityScaleOwner, TableOfAllInputs)
{
    const PlaybackQualityMode modes[] = {
        PlaybackQualityMode::Fast, PlaybackQualityMode::HighQuality, PlaybackQualityMode::Auto,
        PlaybackQualityMode::Phase3Fast, PlaybackQualityMode::Phase3HQ };
    const int envScales[] = { 0, -1, 1, 2, 4, 8 };
    const int guiScales[] = { 0, 1, 2, 4, 8 };
    int owned = 0;
    int ownedInMode[5] = { 0, 0, 0, 0, 0 };
    for ( const PlaybackQualityMode mode : modes )
    for ( const int env : envScales )
    for ( const int gui : guiScales )
    for ( int bits = 0; bits < 16; ++bits )
    {
        const bool playing = ( bits & 1 ) != 0;
        const bool cuda = ( bits & 2 ) != 0;
        const bool pinned = ( bits & 4 ) != 0;
        const bool diagnostic = ( bits & 8 ) != 0;
        const bool owns = controller_owns( mode, env, gui, pinned, diagnostic, playing, cuda );
        if ( !playing || cuda || pinned || diagnostic ) ASSERT_FALSE( owns );
        if ( env > 0 ) ASSERT_FALSE( owns );
        if ( env == 0 && gui != 0 ) ASSERT_FALSE( owns );
        if ( owns )
        {
            ++owned;
            ++ownedInMode[static_cast<int>( mode )];
        }
    }
    /* One combination of the four flags, times env auto with any of five GUI
     * scales plus no env with an automatic GUI scale. */
    for ( const int count : ownedInMode ) ASSERT_EQ( 6, count );
    ASSERT_EQ( 30, owned );
}

/* Row 9: Auto quality on a CPU-only machine. */
TEST(PlaybackQualityScaleOwner, AutoQualityWithoutCudaIsNeverCoarserThanItsStartOnALightLoad)
{
    ScopedClearedEnv scaleEnv( "MLVAPP_PLAYBACK_SCALE_FACTOR" );
    AutoQualityPlay play( /*cudaUsable*/false );
    ASSERT_EQ( 2, play.startScale );
    for ( int i = 0; i < 300; ++i )
    {
        play.present( kCpuLight );
        ASSERT_TRUE( play.scale <= play.startScale );
        ASSERT_TRUE( play.hq );
    }
    ASSERT_EQ( 1, play.scale );
    /* Look Assist waits while the reason is warmup_hq. */
    expect_reason( "steady_hq", play.reason );
}

/* The default Auto target is 30 fps. A 24 fps clip never reaches it, so the
 * sampler always reports a missed target; that must not cost scale or HQ. */
TEST(PlaybackQualityScaleOwner, TheAutoTargetDoesNotCoarsenAClipThatHoldsItsRate)
{
    ScopedClearedEnv scaleEnv( "MLVAPP_PLAYBACK_SCALE_FACTOR" );
    AutoQualityPlay play( /*cudaUsable*/false, PlaybackQualitySettings::kDefaultAutoTargetFps() );
    for ( int i = 0; i < 300; ++i )
    {
        play.present( kCpuLight );
        ASSERT_TRUE( play.scale <= play.startScale );
        ASSERT_TRUE( play.hq );
    }
    ASSERT_EQ( 1, play.scale );
    expect_reason( "missed_target_fast", play.reason );
}

TEST(PlaybackQualityScaleOwner, AutoQualityWithoutCudaRecoversFromAPassingOverload)
{
    ScopedClearedEnv scaleEnv( "MLVAPP_PLAYBACK_SCALE_FACTOR" );
    AutoQualityPlay play( /*cudaUsable*/false );
    for ( int i = 0; i < 100; ++i ) play.present( kCpuLight );
    ASSERT_EQ( 1, play.scale );

    int coarsest = play.scale;
    for ( int i = 0; i < 20; ++i )
    {
        play.present( kCpuHeavy );
        if ( play.scale > coarsest ) coarsest = play.scale;
    }
    ASSERT_EQ( 4, coarsest );
    ASSERT_EQ( 1, play.ctrl.minAllowedScale() );

    for ( int i = 0; i < 300; ++i ) play.present( kCpuLight );
    ASSERT_EQ( 1, play.scale );
    ASSERT_TRUE( play.hq );
}

/* The HQ choice is the controller's session's own: a missed target of the
 * sampler (Fast, no HQ) does not take it away. */
TEST(PlaybackQualityScaleOwner, AMissedTargetKeepsScaleAndHqWhenTheControllerOwnsThem)
{
    PlaybackQualityAutoSampler sampler;
    feed_n( sampler, 80.0, kWin );
    const PlaybackQualityAutoSampler::Decision raw = sampler.decideNextSlot( 24, false );
    ASSERT_EQ( 4, raw.scaleFactor );
    ASSERT_FALSE( raw.useHqMean23 );

    const PlaybackQualityAutoSampler::Decision kept =
        playbackAutoDecisionForScaleOwner( raw, /*controllerOwnsScale*/true, 2, true );
    ASSERT_EQ( 2, kept.scaleFactor );
    ASSERT_TRUE( kept.useHqMean23 );
    ASSERT_TRUE( raw.reason == kept.reason );
    ASSERT_EQ( raw.averageFrameMs, kept.averageFrameMs );
    ASSERT_EQ( raw.frameBudgetMs, kept.frameBudgetMs );
    ASSERT_EQ( raw.sampleCount, kept.sampleCount );
    ASSERT_EQ( raw.sharperHeadroomScaleAllowed, kept.sharperHeadroomScaleAllowed );
}

TEST(PlaybackQualityScaleOwner, ACudaSessionKeepsTheSamplersDecision)
{
    const bool owns = controller_owns(
        PlaybackQualityMode::Auto, 0, 0, false, false, true, /*cuda*/true );
    ASSERT_FALSE( owns );
    const double intervals[] = { 15.0, 41.7, 80.0 };
    for ( const double intervalMs : intervals )
    for ( int bits = 0; bits < 8; ++bits )
    for ( const size_t samples : { size_t( 1 ), kWin } )
    {
        PlaybackQualityAutoSampler sampler;
        feed_n( sampler, intervalMs, samples );
        const PlaybackQualityAutoSampler::Decision raw = sampler.decideNextSlot(
            24, ( bits & 1 ) != 0, ( bits & 2 ) != 0, ( bits & 4 ) != 0 );
        /* An active state that no sampler decision has: scale 1 without HQ. */
        const PlaybackQualityAutoSampler::Decision applied =
            playbackAutoDecisionForScaleOwner( raw, owns, 1, false );
        ASSERT_EQ( raw.scaleFactor, applied.scaleFactor );
        ASSERT_EQ( raw.useHqMean23, applied.useHqMean23 );
        ASSERT_TRUE( raw.reason == applied.reason );
        ASSERT_EQ( raw.sharperHeadroomScaleAllowed, applied.sharperHeadroomScaleAllowed );
        ASSERT_EQ( raw.averageFrameMs, applied.averageFrameMs );
        ASSERT_EQ( raw.frameBudgetMs, applied.frameBudgetMs );
        ASSERT_EQ( raw.sampleCount, applied.sampleCount );
    }
}

/* Row 10: the call sites in MainWindow. */
TEST(PlaybackQualityScaleOwner, FinishPresentedFrameAsksOnceAndGatesBothSides)
{
    const QString finish = main_window_function(
        QStringLiteral( "void MainWindow::finishPresentedFrame( uint64_t displayFrame," ) );
    ASSERT_FALSE( finish.isEmpty() );

    ASSERT_EQ( 1, static_cast<int>( finish.count(
        QStringLiteral( "cpuAutoScaleControllerOwnsScale(" ) ) ) );
    ASSERT_EQ( 1, static_cast<int>( finish.count(
        QStringLiteral( "cpuAutoScaleOwnsScale = " ) ) ) );

    const QString owns = main_window_function(
        QStringLiteral( "bool MainWindow::cpuAutoScaleControllerOwnsScale( void ) const" ) );
    ASSERT_TRUE( owns.contains(
        QStringLiteral( "{ if( !ui->actionPlay->isChecked() ) { return false; }" ) ) );
    ASSERT_TRUE( owns.contains( QStringLiteral(
        "return playbackCpuAutoScaleControllerOwnsScale( true, cudaPlaybackReconBackendUsable(), "
        "playback_recon_requested_by_environment(), "
        "playbackQualityModeFromInt( m_playbackQualityMode ), envScaleOverride, "
        "m_playbackScaleFactorOverride, playbackScalePolicyPinsX8( envScaleOverride ), "
        "autoDiagnosticActive );" ) ) );

    const int owner = static_cast<int>( finish.indexOf( QStringLiteral(
        "const bool cpuAutoScaleOwnsScale = cpuAutoScaleControllerOwnsScale();" ) ) );
    const int autoBlock = static_cast<int>( finish.indexOf(
        QStringLiteral( "if( ui->actionPlay->isChecked() && m_playbackQualityMode == 2 )" ) ) );
    const int sampler = static_cast<int>( finish.indexOf(
        QStringLiteral( "decision = m_playbackQualitySampler.decideNextSlot(" ) ) );
    const int suppressed = static_cast<int>( finish.indexOf(
        QStringLiteral( "fastDecisionSuppressed = true;" ) ) );
    const int applied = static_cast<int>( finish.indexOf( QStringLiteral(
        "decision = playbackAutoDecisionForScaleOwner( decision, cpuAutoScaleOwnsScale, "
        "m_playbackQualityActiveScale, m_playbackQualityActiveHq );" ) ) );
    const int changed = static_cast<int>( finish.indexOf(
        QStringLiteral( "effectiveQualityChanged = decision.scaleFactor" ) ) );
    const int gate = static_cast<int>( finish.indexOf(
        QStringLiteral( "if( cpuAutoScaleOwnsScale ) {" ) ) );
    const int controller = static_cast<int>( finish.indexOf(
        QStringLiteral( "m_cpuAutoScaleController.recordFrameAndDecide(" ) ) );
    ASSERT_TRUE( owner >= 0 );
    ASSERT_TRUE( autoBlock > owner );
    ASSERT_TRUE( sampler > autoBlock );
    ASSERT_TRUE( suppressed > sampler );
    ASSERT_TRUE( applied > suppressed );
    ASSERT_TRUE( changed > applied );
    ASSERT_TRUE( gate > changed );
    ASSERT_TRUE( controller > gate );
    /* The sampler runs whoever owns the scale. */
    ASSERT_FALSE( finish.mid( autoBlock, sampler - autoBlock )
                      .contains( QStringLiteral( "cpuAutoScaleOwnsScale" ) ) );
    /* Nothing between the gate and the controller asks again or leaves. */
    const QString gated = finish.mid( gate, controller - gate );
    ASSERT_FALSE( gated.contains( QStringLiteral( "m_playbackQualityMode" ) ) );
    ASSERT_FALSE( gated.contains( QStringLiteral( "return" ) ) );
    ASSERT_EQ( 1, static_cast<int>( gated.count( QStringLiteral( "if(" ) ) ) );
    ASSERT_TRUE( gated.contains( QStringLiteral(
        "const double budgetMs = playbackCpuAutoScaleBudgetMs( getPlaybackFramerate() );" ) ) );
}

TEST(PlaybackQualityScaleOwner, ThePolicyDecisionUsesTheSharedX8Member)
{
    const QString policy = main_window_function(
        QStringLiteral( "int MainWindow::playbackScaleFactorPolicyDecision( void ) const" ) );
    /* The pin comes right after the fixed env scale, before any other return. */
    ASSERT_TRUE( policy.contains( QStringLiteral(
        "{ return envScale; } if( playbackScalePolicyPinsX8( envScale ) ) { return 8; }" ) ) );
    ASSERT_FALSE( policy.contains( QStringLiteral( "llrpGetDualIsoMode" ) ) );
    const QString pins = main_window_function(
        QStringLiteral( "bool MainWindow::playbackScalePolicyPinsX8( int envScale ) const" ) );
    ASSERT_TRUE( pins.contains( QStringLiteral( "llrpGetDualIsoMode( m_pMlvObject )" ) ) );
}
