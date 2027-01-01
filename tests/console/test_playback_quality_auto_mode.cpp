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

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <limits>
#include <map>
#include <string>
#include <utility>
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
    double budgetMs;

    explicit CpuScaleRun( int startScale, double frameBudgetMs = kCpuBudgetMs )
        : scale( startScale ), budgetMs( frameBudgetMs )
    {
        ctrl.reset( startScale );
    }

    int step( const CpuSample & sample )
    {
        scale = ctrl.recordFrameAndDecide(
            scale, sample.workMs, sample.presentMs, budgetMs );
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

/* All the waits one after the other: 48, 96, 192 and so on to 12288. */
constexpr int kAllWaits = 24528;

/* The period with which the scale moved for ever before r4 (sol on 0943a35ec), much
 * longer than the period of the load. A check that the scale has settled covers
 * three of these periods, or of the load when that is longer. */
constexpr int kOldScalePeriod = 13079;

/* The most changes of scale in one Play, whatever the load does and however long it
 * lasts: three steps down at first, three failed trials of each of the scales 1, 2
 * and 4 with at most three steps up and three down, and three last steps up. */
constexpr int kMostScaleChanges = 3 + 9 * 6 + 3;

struct ScaleChanges
{
    int count = 0;
    int last = 0; /* the sample of the last change, counted from 1 */
    int scale = 1;
};

/* Repeats `light` light samples, `heavy` heavy ones and `light2` light ones from
 * full resolution, `samples` samples in all. */
ScaleChanges scale_changes_of_a_loop( int light, int heavy, int light2, int samples )
{
    CpuScaleRun run( 1 );
    ScaleChanges changes;
    const int lap = light + heavy + light2;
    for ( int sample = 0; sample < samples; ++sample )
    {
        const int at = sample % lap;
        const int before = run.scale;
        if ( run.step( at >= light && at < light + heavy ? kCpuHeavy : kCpuLight ) != before )
        {
            ++changes.count;
            changes.last = sample + 1;
        }
    }
    changes.scale = run.scale;
    return changes;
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
                      bool reconRequested = true,
                      bool cudaSeen = false )
{
    return playbackCpuAutoScaleControllerOwnsScale(
        playing, cuda, reconRequested, cudaSeen, mode, envScale, guiScale, pinnedX8, diagnostic );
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

    /* MainWindow::applyPlaybackAutoTargetFps during this Play. */
    void changeAutoTarget( int autoTargetFps )
    {
        const bool owns = controller_owns(
            PlaybackQualityMode::Auto, 0, 0, false, false, true, cuda );
        targetFps = autoTargetFps;
        sampler.reset();
        intervals = 0;
        reason = PlaybackQualityAutoDecisionReason::WarmupHq;
        hq = true;
        scale = playbackScaleAfterAutoRunReset( ctrl, scale, startScale, owns );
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

/* r14, sol on c7a52abac, blocker 3: a plain step down comes back only when the mean work of the last
 * 24 samples is below 42 percent of the budget, 17.5 ms at 24 fps. With 18 ms, every frame on time,
 * the scale stays at x2 for the rest of the Play, although x1 is not given up. */
TEST(PlaybackQualityCpuAutoScaleRecovery, AStepDownStaysWhileTheWorkLeavesTooLittleRoom)
{
    for ( const double workMs : { 10.0, 17.0, 17.4, 17.6, 18.0, 25.0, 39.0 } )
    {
        CpuScaleRun run( 1 );
        run.feed( kCpuHeavy, 14 );
        ASSERT_EQ( 2, run.scale );
        const CpuSample onTime{ workMs, kCpuBudgetMs };
        ASSERT_EQ( workMs < 17.5 ? 52 : -1, run.samplesUntil( 1, onTime, 20000 ) );
        ASSERT_EQ( workMs < 17.5 ? 1 : 2, run.scale );
        ASSERT_EQ( 1, run.ctrl.minAllowedScale() );
    }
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

/* Row 5: a load that comes and goes. Each upgrade that is left again doubles the
 * wait for the next one. The third one gives the scale up (r4), until reset(). */
TEST(PlaybackQualityCpuAutoScaleRecovery, RepeatedOverloadsWaitLongerForEachUpgrade)
{
    CpuScaleRun run( 1 );
    for ( int play = 0; play < 2; ++play )
    {
        for ( const int samples : { 52, 100, 196 } )
        {
            run.feed( kCpuLight, 60 );
            ASSERT_EQ( 1, run.scale );
            ASSERT_TRUE( run.samplesUntil( 2, kCpuHeavy, 100 ) > 0 );
            ASSERT_EQ( 1, run.ctrl.minAllowedScale() );
            ASSERT_EQ( samples, run.samplesUntil( 1, kCpuLight, 20000 ) );
        }
        run.feed( kCpuLight, 60 );
        ASSERT_TRUE( run.samplesUntil( 2, kCpuHeavy, 100 ) > 0 );
        ASSERT_EQ( 2, run.ctrl.minAllowedScale() );
        ASSERT_EQ( -1, run.samplesUntil( 1, kCpuLight, 3 * kOldScalePeriod ) );
        ASSERT_EQ( 2, run.scale );

        run.ctrl.reset( 1 );
        run.scale = 1;
    }
}

/* r5: the exact length of each wait. Three trials of each of the scales 1, 2 and 4, each
 * one left after its probation; the third gives the scale up. The upgrade comes on light
 * sample wait + 4: the four samples of the warmup do not count down. */
TEST(PlaybackQualityCpuAutoScaleRecovery, EachWaitIsTwiceTheOneBefore)
{
    CpuScaleRun run( 1 );
    run.feed( kCpuLight, 60 );
    int wait = 48;
    int last = 0;
    for ( const int scale : { 1, 2, 4 } )
    {
        ASSERT_EQ( scale, run.scale );
        ASSERT_TRUE( run.samplesUntil( 2 * scale, kCpuHeavy, 100 ) > 0 );
        for ( int trial = 0; trial < 3; ++trial )
        {
            last = run.samplesUntil( scale, kCpuLight, 20000 );
            ASSERT_EQ( wait + 4, last );
            run.feed( kCpuLight, 60 );
            ASSERT_EQ( scale, run.scale );
            ASSERT_TRUE( run.samplesUntil( 2 * scale, kCpuHeavy, 100 ) > 0 );
            ASSERT_EQ( trial < 2 ? scale : 2 * scale, run.ctrl.minAllowedScale() );
            wait *= 2;
        }
    }
    ASSERT_EQ( 12288 + 4, last ); /* the ninth and longest */
    ASSERT_EQ( -1, run.samplesUntil( 4, kCpuLight, 3 * kOldScalePeriod ) );
    ASSERT_EQ( 8, run.scale );
}

/* r4, sol 1: the literal input of the key, an overload of 3 samples that comes back
 * every 451 samples. The scale went 8, 4, 2, 4, 8 for ever, once in 13079 samples.
 * Now sample 28476 is the last change. This overload costs a step at every scale, so
 * only scale 8 is quiet. */
TEST(PlaybackQualityCpuAutoScaleRecovery, AnOverloadThatKeepsComingBackSettles)
{
    ASSERT_TRUE( 3 * kOldScalePeriod >= 3 * ( 60 + 3 + 388 ) );
    const ScaleChanges changes =
        scale_changes_of_a_loop( 60, 3, 388, 28476 + 3 * kOldScalePeriod );
    ASSERT_EQ( 28476, changes.last );
    ASSERT_EQ( 25, changes.count );
    ASSERT_EQ( 8, changes.scale );
}

/* The other input of the key: 470 light samples and 3 heavy ones. */
TEST(PlaybackQualityCpuAutoScaleRecovery, AnOverloadEvery473SamplesSettles)
{
    const ScaleChanges changes =
        scale_changes_of_a_loop( 470, 3, 0, 29799 + 3 * kOldScalePeriod );
    ASSERT_EQ( 29799, changes.last );
    ASSERT_EQ( 25, changes.count );
    ASSERT_EQ( 8, changes.scale );
}

/* The same for every period of the overload, shorter and longer than each wait. After
 * all the waits, and one lap with a warmup and an upgrade window for each change that
 * is possible, nothing moves any more. */
TEST(PlaybackQualityCpuAutoScaleRecovery, NoPeriodOfAnOverloadKeepsTheScaleMoving)
{
    std::vector<std::pair<int, int>> loops;
    for ( const int heavy : { 3, 14, 28, 60 } )
    for ( int light = 20; light <= 2000; light += 90 )
    {
        loops.push_back( { light, heavy } );
    }
    for ( const int light : { 5000, 12287, 12288, 12289, 13000 } ) loops.push_back( { light, 3 } );

    std::string worst;
    for ( const std::pair<int, int> & loop : loops )
    {
        const int lap = loop.first + loop.second;
        const int settled = kAllWaits + kMostScaleChanges * ( lap + 28 );
        const ScaleChanges changes = scale_changes_of_a_loop(
            loop.first, loop.second, 0, settled + 3 * std::max( lap, kOldScalePeriod ) );
        if ( ( changes.last > settled || changes.count > kMostScaleChanges ) && worst.empty() )
        {
            worst = "light " + std::to_string( loop.first ) + " heavy "
                + std::to_string( loop.second ) + ": change " + std::to_string( changes.count )
                + " at sample " + std::to_string( changes.last ) + ", settled is "
                + std::to_string( settled );
        }
    }
    ASSERT_EQ( std::string(), worst );
}

/* Loads without a period. Even seeds: stretches of 1 to 600 samples, each heavy below a
 * scale of its own. Odd seeds: short overloads of 3 to 14 samples, 60 to 959 light ones
 * apart. The number of changes has a fixed limit, however long the Play is. */
TEST(PlaybackQualityCpuAutoScaleRecovery, NoLoadChangesTheScaleMoreThanSixtyTimes)
{
    ASSERT_EQ( 60, kMostScaleChanges );
    int most = 0;
    for ( uint32_t seed = 1; seed <= 20; ++seed )
    {
        uint32_t state = seed;
        const auto next = [&state]( uint32_t range )
        {
            state = state * 1664525u + 1013904223u;
            return static_cast<int>( ( state >> 8 ) % range );
        };
        CpuScaleRun run( 1 );
        int changes = 0;
        int heavyBelow = 1;
        int left = 0;
        for ( int sample = 0; sample < 400000; ++sample )
        {
            if ( left == 0 )
            {
                const bool overloadEnds = heavyBelow != 1;
                left = seed % 2 == 0 ? 1 + next( 600 ) : overloadEnds ? 60 + next( 900 ) : 3 + next( 12 );
                heavyBelow = seed % 2 == 0 ? 1 << next( 5 ) : overloadEnds ? 1 : 16;
            }
            --left;
            const int before = run.scale;
            if ( run.step( before < heavyBelow ? kCpuHeavy : kCpuLight ) != before ) ++changes;
        }
        most = std::max( most, changes );
    }
    ASSERT_TRUE( most > 3 );
    ASSERT_TRUE( most <= kMostScaleChanges );
}

/* r2, luna 1 and sol 2: a clip slower than 2 fps has intervals above 500 ms all the
 * time. A late one is a late frame there, not a pause. */
TEST(PlaybackQualityCpuAutoScaleRecovery, ALateSlowClipIsNotSharpened)
{
    CpuScaleRun twoAndAHalf( 8, playbackCpuAutoScaleBudgetMs( 2.5 ) );
    twoAndAHalf.feed( CpuSample{ 5.0, 501.0 }, 28 );
    ASSERT_EQ( 8, twoAndAHalf.scale );
    CpuScaleRun justInside( 8, playbackCpuAutoScaleBudgetMs( 2.5 ) );
    justInside.feed( CpuSample{ 5.0, 500.0 }, 28 );
    ASSERT_EQ( 8, justInside.scale );

    CpuScaleRun one( 2, playbackCpuAutoScaleBudgetMs( 1.0 ) );
    for ( int i = 0; i < 28; ++i )
    {
        one.step( CpuSample{ 60.0, 1250.0 } );
        ASSERT_TRUE( one.scale >= 2 );
    }
}

TEST(PlaybackQualityCpuAutoScaleRecovery, ASlowClipOnTimeIsSharpenedAsBefore)
{
    CpuScaleRun twoAndAHalf( 8, playbackCpuAutoScaleBudgetMs( 2.5 ) );
    ASSERT_EQ( 28, twoAndAHalf.samplesUntil( 4, CpuSample{ 5.0, 400.0 }, 100 ) );
    CpuScaleRun one( 2, playbackCpuAutoScaleBudgetMs( 1.0 ) );
    ASSERT_EQ( 28, one.samplesUntil( 1, CpuSample{ 60.0, 1000.0 }, 100 ) );
}

/* One pause in a clip of 1 fps that is on time: a gap of four frames counts, a
 * longer one does not. */
TEST(PlaybackQualityCpuAutoScaleRecovery, AGapOfMoreThanFourFramesIsAPause)
{
    CpuScaleRun late( 1, playbackCpuAutoScaleBudgetMs( 1.0 ) );
    late.feed( CpuSample{ 60.0, 1000.0 }, 30 );
    late.step( CpuSample{ 60.0, 4000.0 } );
    ASSERT_EQ( 2, late.scale );

    CpuScaleRun paused( 1, playbackCpuAutoScaleBudgetMs( 1.0 ) );
    paused.feed( CpuSample{ 60.0, 1000.0 }, 30 );
    paused.step( CpuSample{ 60.0, 4001.0 } );
    paused.feed( CpuSample{ 60.0, 1000.0 }, 60 );
    ASSERT_EQ( 1, paused.scale );
}

/* Which intervals count, for every rate from 1 to 120 fps: with little work the
 * scale steps down if and only if the interval counts and is late. All limits are
 * whole numbers here: 1.10 frames is 11000 / fps tenths of a millisecond. */
TEST(PlaybackQualityCpuAutoScaleRecovery, OnlyClipsBelowEightFpsCountLongerIntervals)
{
    std::string wrong;
    int newlyCounted = 0;
    for ( int fps = 1; fps <= 120; ++fps )
    {
        std::vector<int> intervals = { 499, 500, 501, 4000 / fps, 4000 / fps + 1 };
        for ( int ms = 1; ms <= 4600; ms += 13 ) intervals.push_back( ms );
        for ( const int ms : intervals )
        {
            if ( ms * fps * 10 == 11000 ) continue; /* on the limit itself */
            const bool late = ms * fps * 10 > 11000;
            const bool oldRule = ms <= 500;
            const bool counts = oldRule || ms * fps <= 4000;
            if ( fps >= 8 ) ASSERT_EQ( oldRule, counts );
            if ( counts && !oldRule ) ++newlyCounted;
            CpuScaleRun run( 1, playbackCpuAutoScaleBudgetMs( fps ) );
            run.feed( CpuSample{ 0.5, static_cast<double>( ms ) }, 14 );
            if ( ( run.scale == 2 ) != ( counts && late ) && wrong.empty() )
            {
                wrong = std::to_string( fps ) + " fps, " + std::to_string( ms ) + " ms";
            }
        }
    }
    ASSERT_TRUE( newlyCounted > 100 );
    ASSERT_EQ( std::string(), wrong );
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

/* r7, adversary 9f20a668 A4: the frames came late, and then their interval is not known any
 * more. The late ones hold an upgrade back only while ten of them are among the last 24
 * samples, whether the new samples are pauses or have no interval. */
TEST(PlaybackQualityCpuAutoScaleRecovery, AnOldCadenceLeavesTheWindow)
{
    for ( const double unknown : { 0.0, 501.0 } )
    for ( int late = 0; late <= 60; ++late )
    {
        CpuScaleRun run( 8 );
        run.feed( CpuSample{ 5.0, 60.0 }, 4 + late );
        ASSERT_EQ( 8, run.scale );
        const int wanted = std::max( 24 - late, 15 ); /* ASSERT_EQ keeps a reference */
        ASSERT_EQ( wanted, run.samplesUntil( 4, CpuSample{ 5.0, unknown }, 200 ) );
    }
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

/* r7, adversary 892a2360 A5: a clip rate is a quotient of two numbers of the file, and
 * either can be 0. Whatever comes out, the budget is positive and finite: one frame where
 * the rate has one, else one frame of 24 fps. */
TEST(PlaybackQualityCpuAutoScaleRecovery, AnyRateGivesAUsableBudget)
{
    const double inf = std::numeric_limits<double>::infinity();
    std::vector<double> rates = { inf, -inf, std::numeric_limits<double>::quiet_NaN(), 0.0, -0.0, -1.0,
                                  1e-310, std::numeric_limits<double>::denorm_min(),
                                  std::numeric_limits<double>::max(), 0.5, 1.0, 24.0, 60.0 };
    const double parts[] = { 0.0, 1.0, 1001.0, 24000.0, 30000.0, 60000.0, 4294967295.0 };
    for ( const double numerator : parts )
    for ( const double denominator : parts ) rates.push_back( numerator / denominator );

    int fallbacks = 0;
    for ( const double rate : rates )
    {
        const double budgetMs = playbackCpuAutoScaleBudgetMs( rate );
        ASSERT_TRUE( std::isfinite( budgetMs ) );
        ASSERT_TRUE( budgetMs > 0.0 );
        const bool usable = rate >= 1e-300 && rate <= std::numeric_limits<double>::max();
        ASSERT_EQ( usable ? 1000.0 / rate : 1000.0 / 24.0, budgetMs );
        if ( !usable ) ++fallbacks;

        /* Such a clip steps down under an overload, as a clip of 24 fps does. */
        if ( !usable )
        {
            CpuScaleRun run( 1, budgetMs );
            ASSERT_EQ( 14, run.samplesUntil( 2, kCpuHeavy, 100 ) );
        }
    }
    /* Eight of the list, 0 / x six times and x / 0 seven times. */
    ASSERT_EQ( 21, fallbacks );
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

/* r2, luna 3 and sol 4: a display that can run OpenGL compute reads as usable
 * reconstruction, also when MLVAPP_GPU_PLAYBACK_RECON=0 switches it off. */
TEST(PlaybackQualityScaleOwner, ReconstructionThatIsSwitchedOffOwnsNoScale)
{
    ASSERT_TRUE( controller_owns( PlaybackQualityMode::Auto, 0, 0, false, false, true,
                                  /*cuda*/true, /*reconRequested*/false ) );
    ASSERT_FALSE( controller_owns( PlaybackQualityMode::Auto, 0, 0, false, false, true,
                                   /*cuda*/true, /*reconRequested*/true ) );
}

/* r4, sol 2: what was seen counts, not how the switch reads. Without a usable backend,
 * also after the CUDA device was lost, the controller takes over as on master. */
TEST(PlaybackQualityScaleOwner, ACudaFrameKeepsTheControllerOut)
{
    for ( const bool reconRequested : { false, true } )
    {
        ASSERT_FALSE( controller_owns( PlaybackQualityMode::Auto, 0, 0, false, false, true,
                                       /*cuda*/true, reconRequested, /*cudaSeen*/true ) );
        ASSERT_TRUE( controller_owns( PlaybackQualityMode::Auto, 0, 0, false, false, true,
                                      /*cuda*/false, reconRequested, /*cudaSeen*/true ) );
    }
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
    for ( int bits = 0; bits < 64; ++bits )
    {
        const bool playing = ( bits & 1 ) != 0;
        const bool cuda = ( bits & 2 ) != 0;
        const bool pinned = ( bits & 4 ) != 0;
        const bool diagnostic = ( bits & 8 ) != 0;
        const bool recon = ( bits & 16 ) != 0;
        const bool seen = ( bits & 32 ) != 0;
        const bool owns =
            controller_owns( mode, env, gui, pinned, diagnostic, playing, cuda, recon, seen );
        if ( !playing || ( cuda && ( recon || seen ) ) || pinned || diagnostic ) ASSERT_FALSE( owns );
        if ( env > 0 ) ASSERT_FALSE( owns );
        if ( env == 0 && gui != 0 ) ASSERT_FALSE( owns );
        if ( owns )
        {
            ++owned;
            ++ownedInMode[static_cast<int>( mode )];
        }
    }
    /* Five combinations of the six flags (four without a usable backend, one with a
     * usable one that is neither requested nor seen), times env auto with any of five
     * GUI scales plus no env with an automatic GUI scale. */
    for ( const int count : ownedInMode ) ASSERT_EQ( 30, count );
    ASSERT_EQ( 150, owned );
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

/* r2, luna 2 and sol 3: the Auto Target menu during Play. It is the sampler's
 * target, so a scale of the controller stays, with its limit and its wait. */
TEST(PlaybackQualityScaleOwner, ANewAutoTargetKeepsTheControllersScale)
{
    ScopedClearedEnv scaleEnv( "MLVAPP_PLAYBACK_SCALE_FACTOR" );
    AutoQualityPlay play( /*cudaUsable*/false );
    ASSERT_EQ( 2, play.startScale );
    for ( int i = 0; i < 100; ++i ) play.present( kCpuLight );
    ASSERT_EQ( 1, play.scale );

    play.changeAutoTarget( 60 );
    ASSERT_EQ( 1, play.scale );
    ASSERT_EQ( 1, play.ctrl.minAllowedScale() );
    expect_reason( "warmup_hq", play.reason );
    for ( int i = 0; i < 300; ++i )
    {
        play.present( kCpuLight );
        ASSERT_EQ( 1, play.scale );
    }
    /* The sampler goes on with the new target. */
    expect_reason( "missed_target_fast", play.reason );
}

TEST(PlaybackQualityScaleOwner, ANewAutoTargetKeepsTheControllersLimit)
{
    ScopedClearedEnv scaleEnv( "MLVAPP_PLAYBACK_SCALE_FACTOR" );
    AutoQualityPlay play( /*cudaUsable*/false );
    for ( int i = 0; i < 200; ++i ) play.present( play.scale <= 2 ? kCpuHeavy : kCpuLight );
    ASSERT_EQ( 4, play.scale );
    ASSERT_EQ( 4, play.ctrl.minAllowedScale() );

    play.changeAutoTarget( 60 );
    ASSERT_EQ( 4, play.scale );
    ASSERT_EQ( 4, play.ctrl.minAllowedScale() );
    for ( int i = 0; i < 2000; ++i )
    {
        play.present( play.scale <= 2 ? kCpuHeavy : kCpuLight );
        ASSERT_EQ( 4, play.scale );
    }
}

TEST(PlaybackQualityScaleOwner, ANewAutoTargetKeepsTheControllersWait)
{
    ScopedClearedEnv scaleEnv( "MLVAPP_PLAYBACK_SCALE_FACTOR" );
    /* The menu is used at every point of a doubled wait of 100 samples. */
    for ( int changeAt = 0; changeAt < 100; ++changeAt )
    {
        AutoQualityPlay play( /*cudaUsable*/false );
        for ( int i = 0; i < 100; ++i ) play.present( kCpuLight );
        ASSERT_EQ( 1, play.scale );
        for ( int i = 0; i < 14 && play.scale == 1; ++i ) play.present( kCpuHeavy );
        ASSERT_EQ( 2, play.scale );
        int back = 0;
        for ( int i = 0; i < 200 && play.scale == 2; ++i )
        {
            if ( i == changeAt ) play.changeAutoTarget( 60 );
            play.present( kCpuLight );
            ++back;
        }
        ASSERT_EQ( 100, back );
    }
}

/* r4: the menu gives no new trials of a scale that has failed. */
TEST(PlaybackQualityScaleOwner, ANewAutoTargetKeepsTheControllersTrials)
{
    ScopedClearedEnv scaleEnv( "MLVAPP_PLAYBACK_SCALE_FACTOR" );
    AutoQualityPlay play( /*cudaUsable*/false );
    for ( int trial = 0; trial < 3; ++trial )
    {
        for ( int i = 0; i < 400; ++i ) play.present( kCpuLight );
        ASSERT_EQ( 1, play.scale );
        play.changeAutoTarget( trial % 2 == 0 ? 60 : 24 );
        for ( int i = 0; i < 14 && play.scale == 1; ++i ) play.present( kCpuHeavy );
        ASSERT_EQ( 2, play.scale );
    }
    for ( int i = 0; i < 3 * kOldScalePeriod; ++i )
    {
        play.present( kCpuLight );
        ASSERT_EQ( 2, play.scale );
    }
}

/* As on master: the sampler's scale starts again with the new target. */
TEST(PlaybackQualityScaleOwner, ANewAutoTargetResetsACudaSession)
{
    ScopedClearedEnv scaleEnv( "MLVAPP_PLAYBACK_SCALE_FACTOR" );
    AutoQualityPlay play( /*cudaUsable*/true );
    ASSERT_EQ( 4, play.startScale );
    play.scale = 2;
    play.changeAutoTarget( 60 );
    ASSERT_EQ( 4, play.scale );
    ASSERT_EQ( 1, play.ctrl.minAllowedScale() );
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
        /* r7, adversary 2e221bba A4 and 9f20a668 A1: the loss is read last. */
        "const bool backendUsable = cudaPlaybackReconBackendUsable( /*forScaleOwner*/ true ); "
        "const bool reconRequested = playback_recon_requested_by_environment(); "
        "const bool cudaSuppressed = llrpGpuCudaSuppressed() != 0; "
        "const bool deviceLost = GpuDeviceLossBreaker::sessionLost(); "
        "return playbackCpuAutoScaleControllerOwnsScale( true, "
        "playbackCudaReconUsableForScaleOwner( backendUsable, "
        "m_cudaReconSeenInThisPlay, cudaSuppressed, deviceLost ), "
        "reconRequested, m_cudaReconSeenInThisPlay, "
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

/* r6, adversary c22a937a A2: every frame is on the screen on time, 1000 / 24 ms after the one
 * before, and has 10 ms of work. Only the time that a frame is prepared for the screen
 * changes once, from 50 to 5 ms. Measured from preparation to preparation that is a mean of
 * 46.2 ms over ten frames, and x1 would go to x2. So the window measures from hand-off to
 * hand-off.
 * r7, adversary 892a2360 A1: the same for a stamp that is taken after the hand-off. One frame
 * whose finish comes `delay` ms later than that of the others reads as a late frame. */
TEST(PlaybackQualityScaleOwner, TheCadenceIsMeasuredFromScreenToScreen)
{
    const double period = 1000.0 / 24.0;
    CpuScaleRun shown( 1 );
    CpuScaleRun prepared( 1 );
    shown.feed( CpuSample{ 10.0, period }, 4 );
    prepared.feed( CpuSample{ 10.0, period }, 4 );
    double lastPrepared = 0.0;
    double lastShown = 50.0;
    for ( int i = 1; i <= 10; ++i )
    {
        const double shownAt = 50.0 + i * period;
        const double preparedAt = shownAt - 5.0;
        shown.step( CpuSample{ 10.0, shownAt - lastShown } );
        prepared.step( CpuSample{ 10.0, preparedAt - lastPrepared } );
        lastShown = shownAt;
        lastPrepared = preparedAt;
    }
    ASSERT_EQ( 1, shown.scale );
    ASSERT_EQ( 2, prepared.scale ); /* the input is one that the wrong stamp fails on */

    for ( int delay = 0; delay <= 200; delay += 10 )
    {
        CpuScaleRun handedOff( 1 );
        CpuScaleRun finished( 1 );
        for ( int i = 1; i <= 14; ++i )
        {
            handedOff.step( CpuSample{ 10.0, period } );
            finished.step( CpuSample{ 10.0, i == 14 ? period + delay : period } );
        }
        ASSERT_EQ( 1, handedOff.scale );
        ASSERT_EQ( delay > period ? 2 : 1, finished.scale );
    }

    const QString finish = main_window_function(
        QStringLiteral( "void MainWindow::finishPresentedFrame( uint64_t displayFrame," ) );
    ASSERT_TRUE( finish.contains( QStringLiteral(
        "if( cpuAutoScaleOwnsScale ) {" ) ) );
    ASSERT_TRUE( finish.contains( QStringLiteral(
        "const MainWindowCpuAutoScaleSample sample = mainWindowCpuAutoScaleSample( "
        "readyFrame.stageTimingTelemetry, m_lastDrawFrameReadyTotalMs, "
        "m_lastPlaybackPresentEndStageTime, m_cpuAutoScaleLastPresentTime ); "
        "m_cpuAutoScaleLastPresentTime = sample.lastPresentTime;" ) ) );
    ASSERT_TRUE( finish.contains( QStringLiteral(
        "m_cpuAutoScaleController.recordFrameAndDecide( "
        "previousScale, sample.workMs, sample.presentIntervalMs, budgetMs );" ) ) );
    /* The presenter stamps the hand-off once, before it finishes the frame. */
    const QString present = main_window_function( QStringLiteral(
        "void MainWindow::presentPlaybackPreparedFrame( const PlaybackPrepResult &result )" ) );
    const int stamped = static_cast<int>( present.indexOf( QStringLiteral(
        "m_lastPlaybackPresentEndStageTime = presentHandOffStageTime > 0.0 "
        "? presentHandOffStageTime : presentEndStageTime;" ) ) );
    ASSERT_TRUE( stamped >= 0 );
    ASSERT_TRUE( present.indexOf( QStringLiteral( "finishPresentedFrame( display_frame," ) ) > stamped );
    ASSERT_EQ( 1, static_cast<int>( present.count(
        QStringLiteral( "m_lastPlaybackPresentEndStageTime = " ) ) ) );
    ASSERT_FALSE( finish.contains( QStringLiteral( "m_lastPlaybackPresentEndStageTime = " ) ) );
}

/* r4, sol 2: a CUDA frame is noted before the ownership of the same frame is asked, and
 * only the start of a Play forgets it. The gate has two callers: the update per frame
 * and the Auto Target menu. */
TEST(PlaybackQualityScaleOwner, ACudaFrameIsNotedForTheWholePlay)
{
    const QString record = main_window_function( QStringLiteral(
        "void MainWindow::recordPresentedFrame( const RenderFrameThread::ReadyFrame &readyFrame," ) );
    ASSERT_TRUE( record.contains( QStringLiteral(
        "const MainWindowCudaReconOfFrame cudaRecon = "
        "mainWindowCudaReconOfPresentedFrame( readyFrame.stageTimingTelemetry ); "
        "if( cudaRecon.playbackRecon ) { m_r16AdmissionSeedState.observedCudaRecon = true; } "
        "if( cudaRecon.anyRecon ) { m_cudaReconSeenInThisPlay = true; }" ) ) );

    const QString finish = main_window_function(
        QStringLiteral( "void MainWindow::finishPresentedFrame( uint64_t displayFrame," ) );
    const int noted = static_cast<int>( finish.indexOf(
        QStringLiteral( "recordPresentedFrame( readyFrame, requestContext );" ) ) );
    ASSERT_TRUE( noted >= 0 );
    ASSERT_TRUE( finish.indexOf( QStringLiteral( "cpuAutoScaleControllerOwnsScale(" ) ) > noted );

    const QString toggled = main_window_function(
        QStringLiteral( "void MainWindow::on_actionPlay_toggled(" ) );
    ASSERT_TRUE( toggled.contains( QStringLiteral(
        "m_cudaReconSeenInThisPlay = false; resetPlaybackQualityAutoRunState();" ) ) );

    QFile file( repo_file_path( QStringLiteral( "platform/qt/MainWindow.cpp" ) ) );
    ASSERT_TRUE( file.open( QIODevice::ReadOnly | QIODevice::Text ) );
    const QString source = QString::fromUtf8( file.readAll() );
    /* Cleared at Play, set at one frame, read twice in one ownership call and once in the
     * question about the backend that this call asks. */
    ASSERT_EQ( 5, static_cast<int>( source.count( QStringLiteral( "m_cudaReconSeenInThisPlay" ) ) ) );
    ASSERT_EQ( 3, static_cast<int>( source.count(
        QStringLiteral( "cpuAutoScaleControllerOwnsScale(" ) ) ) );
}

/* Only the Auto Target menu may keep the controller's scale. Its question is asked
 * before the reset, which clears a part of the answer. */
TEST(PlaybackQualityScaleOwner, OnlyTheAutoTargetMenuKeepsTheControllersScale)
{
    const QString target = main_window_function(
        QStringLiteral( "void MainWindow::applyPlaybackAutoTargetFps( int targetFps, bool persist )" ) );
    ASSERT_EQ( 1, static_cast<int>( target.count( QStringLiteral(
        "resetPlaybackQualityAutoRunState( cpuAutoScaleControllerOwnsScale() );" ) ) ) );

    const QString reset = main_window_function( QStringLiteral(
        "void MainWindow::resetPlaybackQualityAutoRunState( bool controllerKeepsScale )" ) );
    ASSERT_TRUE( reset.contains( QStringLiteral(
        "{ const int activeScale = m_playbackQualityActiveScale; "
        "seedPlaybackQualityActiveStateForCurrentContext();" ) ) );
    ASSERT_TRUE( reset.contains( QStringLiteral(
        "m_playbackQualityActiveScale = playbackScaleAfterAutoRunReset( m_cpuAutoScaleController, "
        "activeScale, m_playbackQualityActiveScale, controllerKeepsScale );" ) ) );
    ASSERT_TRUE( reset.contains( QStringLiteral(
        "if( !controllerKeepsScale ) { m_cpuAutoScaleLastPresentTime = 0.0; }" ) ) );
    ASSERT_FALSE( reset.contains( QStringLiteral( "m_cpuAutoScaleController.reset(" ) ) );

    QFile file( repo_file_path( QStringLiteral( "platform/qt/MainWindow.cpp" ) ) );
    ASSERT_TRUE( file.open( QIODevice::ReadOnly | QIODevice::Text ) );
    const QString source = QString::fromUtf8( file.readAll() );
    const int all = static_cast<int>( source.count(
        QStringLiteral( " resetPlaybackQualityAutoRunState(" ) ) );
    const int plain = static_cast<int>( source.count(
        QStringLiteral( " resetPlaybackQualityAutoRunState();" ) ) );
    ASSERT_TRUE( plain > 0 );
    ASSERT_EQ( plain + 1, all );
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
