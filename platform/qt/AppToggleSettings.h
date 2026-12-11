/*!
 * \file AppToggleSettings.h
 * \brief SETTINGS-MENU-ENV-TOGGLES-1: single source of truth for owner-facing
 *        playback, GPU, display, pipeline, audio, and CPU/SIMD toggles.
 *
 * Pure (QtCore only) and C++14/Qt5 + C++17/Qt6 compatible so console_tests,
 * gui_tests, and MLVApp all compile and test the exact same descriptor table,
 * precedence resolver, and startup QSettings-to-environment bridge.
 *
 * Precedence (strict):
 *   1. External MLVAPP_* environment variable (always wins; never overwritten).
 *      For startup-bridged toggles, even a malformed/unrecognized external value
 *      is preserved untouched for the runtime consumer (which falls back to its
 *      shipping default and ignores QSettings), so resolve() reports it as
 *      env-overridden with envValueUnrecognized=true and the shipping default.
 *   2. Persisted QSettings value (reusing existing keys such as Playback/Backend,
 *      Playback/VSync, Playback/ScopesDuringPlayback,
 *      Playback/AutoHideEditPanelDuringPlayback, Playback/ConformEnabled)
 *   3. Shipping default (never altered)
 *
 * Thread-safety & child-process isolation:
 *   - Process environment mutation (qputenv / qunsetenv) happens ONLY ONCE at
 *     startup in applyStartupEnvironmentFromSettings(), before any worker
 *     threads, QApplication, or MainWindow exist. No post-startup code ever
 *     mutates the process environment.
 *   - Variables written by THIS process at startup are tracked in an in-process
 *     registry (never by trusting an inherited *_GUI_MANAGED env var from a
 *     parent process). Pre-existing external environment variables are NEVER
 *     overwritten, even if their text does not parse as a known token.
 *   - stripGuiManagedEnvVars(QProcessEnvironment &) removes this process's
 *     startup-bridged variables when spawning child processes (e.g. --batch
 *     workers in BatchWorkerPool) so GUI playback toggles never leak into
 *     batch exports.
 */

#ifndef APPTOGGLESETTINGS_H
#define APPTOGGLESETTINGS_H

#include "AutomationSettings.h"
#include "GpuFieldTelemetryCore.h"
#include "PlaybackAmazeOffloadPolicy.h"
#include "PlaybackAutoHideEditPanelPolicy.h"
#include "PlaybackAvSyncPolicy.h"
#include "PlaybackBackendPolicy.h"
#include "PlaybackConformPolicy.h"
#include "PlaybackDecodeRenderOverlap.h"
#include "PlaybackEnvFlags.h"
#include "PlaybackScopesDuringPlayback.h"
#include "PlaybackSwapInterval.h"
#include "WindowsFullscreenBorderPolicy.h"
#include "../../src/batch/EnvFlags.h"

#include <QByteArray>
#include <QMetaType>
#include <QProcessEnvironment>
#include <QSet>
#include <QSettings>
#include <QString>
#include <QVariant>
#include <QtGlobal>

#include <cstring>
#include <functional>
#include <mutex>

namespace app_toggle_settings
{

enum class ToggleGroup
{
    GpuPlayback = 0,
    DisplayPresentation = 1,
    PlaybackPipelineAudio = 2,
    CpuSimdThreading = 3
};

inline const char * groupLabel( ToggleGroup group )
{
    switch( group )
    {
    case ToggleGroup::GpuPlayback:
        return "GPU Playback & Acceleration";
    case ToggleGroup::DisplayPresentation:
        return "Display & Presentation";
    case ToggleGroup::PlaybackPipelineAudio:
        return "Playback Pipeline, Preroll & Audio";
    case ToggleGroup::CpuSimdThreading:
        return "CPU / SIMD & Threading";
    }
    return "Playback";
}

enum class ValueKind
{
    Bool = 0,
    Enum = 1,
    Int = 2
};

enum class ApplyTiming
{
    Immediate = 0,
    RestartRequired = 1
};

inline const char * applyTimingLabel( ApplyTiming timing )
{
    switch( timing )
    {
    case ApplyTiming::Immediate:
        return "Immediate";
    case ApplyTiming::RestartRequired:
        return "Requires restart";
    }
    return "Requires restart";
}

enum class ToggleId
{
    // Group 1: GPU Playback & Acceleration
    PlaybackBackend = 0,
    GpuAmazeOffload,
    GpuRoutePrewarm,
    GpuClockKick,
    GpuWarmOutputReuse,
    GpuFieldTelemetry,

    // Group 2: Display & Presentation
    VSync,
    ScopesDuringPlayback,
    AutoHideEditPanel,
    GpuWindowPaintPerSubmit,
    WindowsFullscreenBorder,
    HqPlaybackDownscale,

    // Group 3: Playback Pipeline, Preroll & Audio
    ConformEnabled,
    PlayStartPreroll,
    RawUint16Prefetch,
    RenderLookaheadFrames,
    AvSync,
    AsyncAudioStart,

    // Group 4: CPU / SIMD & Threading
    Avx2Enabled,
    PlaybackThreadCap,
    PlaybackMaxThreads,

    Count
};

struct EnumOption
{
    const char * token;
    const char * label;
    int intValue;
};

constexpr EnumOption kBackendOptions[] = {
    { "auto",   "Auto (CUDA, then OpenGL, otherwise CPU)", static_cast<int>( playback_backend::Backend::Auto ) },
    { "cuda",   "CUDA (GPU acceleration)",                 static_cast<int>( playback_backend::Backend::Cuda ) },
    { "opengl", "OpenGL (CPU Decode + GPU Display)",       static_cast<int>( playback_backend::Backend::OpenGl ) },
    { "cpu",    "CPU (software pipeline)",                 static_cast<int>( playback_backend::Backend::Cpu ) },
};
constexpr int kBackendOptionCount = static_cast<int>( sizeof( kBackendOptions ) / sizeof( kBackendOptions[0] ) );
static_assert( kBackendOptionCount == playback_backend::kRowCount,
               "kBackendOptions must stay in lockstep with playback_backend::kRows" );

constexpr EnumOption kScopesOptions[] = {
    { "hide",      "Hide during playback (best GPU fps)", static_cast<int>( PlaybackScopesMode::Hide ) },
    { "throttled", "Throttled updates",                   static_cast<int>( PlaybackScopesMode::Throttled ) },
    { "live",      "Live (every presented frame)",        static_cast<int>( PlaybackScopesMode::Live ) },
};
constexpr int kScopesOptionCount = static_cast<int>( sizeof( kScopesOptions ) / sizeof( kScopesOptions[0] ) );

constexpr EnumOption kLookaheadOptions[] = {
    { "auto", "Auto (2 on CUDA texture route, 0 on CPU)", -1 },
    { "0",    "0 (Off)",                                   0 },
    { "1",    "1 frame",                                   1 },
    { "2",    "2 frames",                                  2 },
    { "3",    "3 frames",                                  3 },
};
constexpr int kLookaheadOptionCount = static_cast<int>( sizeof( kLookaheadOptions ) / sizeof( kLookaheadOptions[0] ) );

struct ToggleDescriptor
{
    ToggleId id;
    const char * stableKey;
    ToggleGroup group;
    const char * label;
    const char * description;
    const char * settingsKey;
    const char * primaryEnvVar;
    const char * secondaryEnvVar;
    ValueKind kind;
    ApplyTiming timing;
    bool defaultBool;
    int defaultInt;
    int minInt;
    int maxInt;
    const char * defaultToken;
    const EnumOption * options;
    int optionCount;
    bool envInverted;
    bool managedEnvAtStartup;
    bool envOverrideAutomationOnly;
};

constexpr ToggleDescriptor kDescriptors[] = {
    // --- Group 1: GPU Playback & Acceleration ---
    {
        ToggleId::PlaybackBackend,
        "playback.backend",
        ToggleGroup::GpuPlayback,
        "Playback backend",
        "Choose Auto (use CUDA when a compatible card and backend DLL are available), CUDA, or CPU. "
        "Shares the exact Playback > Playback Backend setting (Playback/Backend). "
        "Overridden when external GPU backend environment variables (e.g. MLVAPP_GPU_PLAYBACK_RECON, "
        "MLVAPP_EXPERIMENTAL_GPU_PROCESSING, MLVAPP_EXPERIMENTAL_GL_VIEWPORT, MLVAPP_GPU_EXPORT) are set.",
        playback_backend::kSettingsKey,
        "MLVAPP_GPU_PLAYBACK_RECON",
        nullptr,
        ValueKind::Enum,
        ApplyTiming::RestartRequired,
        false,
        static_cast<int>( playback_backend::Backend::Auto ),
        0,
        2,
        "auto",
        kBackendOptions,
        kBackendOptionCount,
        false,
        false,
        false
    },
    {
        ToggleId::GpuAmazeOffload,
        "gpu.amaze_offload",
        ToggleGroup::GpuPlayback,
        "Async GPU AMaZE demosaic offload",
        "Overlap CUDA AMaZE demosaic into a ring of device output slots ahead of the GUI present step. "
        "Env override: MLVAPP_PLAYBACK_AMAZE_OFFLOAD (1/0).",
        "Playback/GpuAmazeOffload",
        playback_amaze_offload::kEnvName,
        nullptr,
        ValueKind::Bool,
        ApplyTiming::RestartRequired,
        true,
        1,
        0,
        1,
        nullptr,
        nullptr,
        0,
        false,
        true,
        false
    },
    {
        ToggleId::GpuRoutePrewarm,
        "gpu.route_prewarm",
        ToggleGroup::GpuPlayback,
        "Prewarm GPU playback route while paused",
        "Warm the CUDA texture playback route while paused so Play start avoids first-frame setup stalls. "
        "Env override: MLVAPP_PLAYBACK_ROUTE_PREWARM (1/0).",
        "Playback/GpuRoutePrewarm",
        "MLVAPP_PLAYBACK_ROUTE_PREWARM",
        nullptr,
        ValueKind::Bool,
        ApplyTiming::RestartRequired,
        true,
        1,
        0,
        1,
        nullptr,
        nullptr,
        0,
        false,
        true,
        false
    },
    {
        ToggleId::GpuClockKick,
        "gpu.clock_kick",
        ToggleGroup::GpuPlayback,
        "GPU clock kick at Play start",
        "Optional warm-up kick at Play start (and mid-playback if clocks dip) to keep GPU clocks out of idle. "
        "On by default. Env override: MLVAPP_PLAYBACK_GPU_CLOCK_KICK (1/0).",
        "Playback/GpuClockKick",
        "MLVAPP_PLAYBACK_GPU_CLOCK_KICK",
        nullptr,
        ValueKind::Bool,
        ApplyTiming::RestartRequired,
        true,
        1,
        0,
        1,
        nullptr,
        nullptr,
        0,
        false,
        true,
        false
    },
    {
        ToggleId::GpuWarmOutputReuse,
        "gpu.warm_output_reuse",
        ToggleGroup::GpuPlayback,
        "Reuse warm GPU output on first Play frame",
        "Experimental: reuse the paused prewarmed GPU texture directly on the first Play frame. "
        "Off by default. Env override: MLVAPP_PLAYBACK_WARM_OUTPUT_REUSE (1/0).",
        "Playback/GpuWarmOutputReuse",
        "MLVAPP_PLAYBACK_WARM_OUTPUT_REUSE",
        nullptr,
        ValueKind::Bool,
        ApplyTiming::RestartRequired,
        false,
        0,
        0,
        1,
        nullptr,
        nullptr,
        0,
        false,
        true,
        false
    },
    {
        ToggleId::GpuFieldTelemetry,
        "gpu.field_telemetry",
        ToggleGroup::GpuPlayback,
        "Local GPU field telemetry log",
        "Write local-only GPU stability and fault logs (never uploaded; powers GPU device-loss recovery). "
        "Env override: MLVAPP_GPU_TELEMETRY (1/0).",
        "Playback/GpuFieldTelemetry",
        GpuFieldTelemetryCore::kEnvEnable,
        nullptr,
        ValueKind::Bool,
        ApplyTiming::RestartRequired,
        true,
        1,
        0,
        1,
        nullptr,
        nullptr,
        0,
        false,
        true,
        false
    },

    // --- Group 2: Display & Presentation ---
    {
        ToggleId::VSync,
        "display.vsync",
        ToggleGroup::DisplayPresentation,
        "VSync (prevent tearing)",
        "Synchronize OpenGL playback surface swaps to display vertical blanking. "
        "Shares Playback > Playback Quality > VSync (Playback/VSync). "
        "Env override: MLVAPP_SWAP_INTERVAL (1/0).",
        "Playback/VSync",
        "MLVAPP_SWAP_INTERVAL",
        nullptr,
        ValueKind::Bool,
        ApplyTiming::RestartRequired,
        true,
        1,
        0,
        1,
        nullptr,
        nullptr,
        0,
        false,
        false,
        false
    },
    {
        ToggleId::ScopesDuringPlayback,
        "display.scopes_during_playback",
        ToggleGroup::DisplayPresentation,
        "Scopes during playback",
        "Choose whether visible scopes pause during playback (keeping GPU zero-readback active), update "
        "throttled, or update on every presented frame. Shares Playback/ScopesDuringPlayback. "
        "Env override: MLVAPP_PLAYBACK_SCOPES_DURING_PLAYBACK (automation runs only; ignored in ordinary "
        "GUI sessions per PSO-01 so the saved setting wins).",
        "Playback/ScopesDuringPlayback",
        "MLVAPP_PLAYBACK_SCOPES_DURING_PLAYBACK",
        nullptr,
        ValueKind::Enum,
        ApplyTiming::Immediate,
        false,
        static_cast<int>( PlaybackScopesMode::Hide ),
        0,
        2,
        "hide",
        kScopesOptions,
        kScopesOptionCount,
        false,
        false,
        true
    },
    {
        ToggleId::AutoHideEditPanel,
        "display.autohide_edit_panel",
        ToggleGroup::DisplayPresentation,
        "Auto-hide edit panel during playback",
        "Automatically hide the Edit panel during windowed playback and restore it on stop. "
        "Shares Playback/AutoHideEditPanelDuringPlayback. "
        "Env override: MLVAPP_PLAYBACK_AUTOHIDE_EDIT_PANEL (automation runs only; ignored in ordinary "
        "GUI sessions so the saved setting wins).",
        "Playback/AutoHideEditPanelDuringPlayback",
        "MLVAPP_PLAYBACK_AUTOHIDE_EDIT_PANEL",
        nullptr,
        ValueKind::Bool,
        ApplyTiming::Immediate,
        true,
        1,
        0,
        1,
        nullptr,
        nullptr,
        0,
        false,
        false,
        true
    },
    {
        ToggleId::GpuWindowPaintPerSubmit,
        "display.gpu_paint_per_submit",
        ToggleGroup::DisplayPresentation,
        "GPU window paint-per-submit",
        "Paint each submitted GPU playback frame promptly instead of coalescing behind Qt update timers. "
        "Env override: MLVAPP_GPU_WINDOW_PAINT_PER_SUBMIT (0 disables; any other set value enables).",
        "Playback/GpuWindowPaintPerSubmit",
        "MLVAPP_GPU_WINDOW_PAINT_PER_SUBMIT",
        nullptr,
        ValueKind::Bool,
        ApplyTiming::RestartRequired,
        true,
        1,
        0,
        1,
        nullptr,
        nullptr,
        0,
        false,
        true,
        false
    },
    {
        ToggleId::WindowsFullscreenBorder,
        "display.windows_fullscreen_border",
        ToggleGroup::DisplayPresentation,
        "Windows fullscreen HDR border guard",
        "Keep DWM composition active in Windows fullscreen OpenGL mode to prevent exclusive-fullscreen HDR drops "
        "or monitor blanking. Env override: MLVAPP_WINDOWS_FULLSCREEN_BORDER (1/0).",
        "Playback/WindowsFullscreenBorder",
        windows_fullscreen_border::kEnvVarName,
        nullptr,
        ValueKind::Bool,
        ApplyTiming::RestartRequired,
        windows_fullscreen_border::kDefaultEnabled,
        1,
        0,
        1,
        nullptr,
        nullptr,
        0,
        false,
        true,
        false
    },
    {
        ToggleId::HqPlaybackDownscale,
        "display.hq_downscale",
        ToggleGroup::DisplayPresentation,
        "High-quality CPU playback downscale (anti-moire)",
        "Use wide-support Lanczos/AVIR downscaling when reducing full-resolution CPU frames to fit the viewer. "
        "Env override: MLVAPP_DISABLE_PLAYBACK_HQ_DOWNSCALE (0 keeps enabled; any other set value disables).",
        "Playback/HqDownscale",
        "MLVAPP_DISABLE_PLAYBACK_HQ_DOWNSCALE",
        nullptr,
        ValueKind::Bool,
        ApplyTiming::RestartRequired,
        true,
        1,
        0,
        1,
        nullptr,
        nullptr,
        0,
        true,
        true,
        false
    },

    // --- Group 3: Playback Pipeline, Preroll & Audio ---
    {
        ToggleId::ConformEnabled,
        "playback.conform_enabled",
        ToggleGroup::PlaybackPipelineAudio,
        "High frame rate conform (slow-motion HFR)",
        "Play high-frame-rate clips above the threshold as slow motion at the conform target rate. "
        "Shares Playback > High Frame Rate Conform (Playback/ConformEnabled). "
        "Env override: MLVAPP_PLAYBACK_CONFORM (1/0).",
        "Playback/ConformEnabled",
        "MLVAPP_PLAYBACK_CONFORM",
        nullptr,
        ValueKind::Bool,
        ApplyTiming::Immediate,
        playback_conform::kDefaultEnabled,
        1,
        0,
        1,
        nullptr,
        nullptr,
        0,
        false,
        false,
        false
    },
    {
        ToggleId::PlayStartPreroll,
        "playback.play_start_preroll",
        ToggleGroup::PlaybackPipelineAudio,
        "Play-start frame preroll",
        "Pre-buffer the initial playback frames at Play start for smoother ramp-up. "
        "Env override: MLVAPP_DISABLE_PLAY_START_PREROLL (0/false keeps enabled; any other non-empty value disables).",
        "Playback/PlayStartPreroll",
        "MLVAPP_DISABLE_PLAY_START_PREROLL",
        nullptr,
        ValueKind::Bool,
        ApplyTiming::RestartRequired,
        true,
        1,
        0,
        1,
        nullptr,
        nullptr,
        0,
        true,
        true,
        false
    },
    {
        ToggleId::RawUint16Prefetch,
        "playback.raw_prefetch",
        ToggleGroup::PlaybackPipelineAudio,
        "Raw frame read-ahead prefetch",
        "Decode upcoming compressed raw frames ahead of playback on background prefetch workers. "
        "Env override: MLVAPP_DISABLE_RAW_UINT16_PREFETCH (1/true/yes/on disables).",
        "Playback/RawUint16Prefetch",
        "MLVAPP_DISABLE_RAW_UINT16_PREFETCH",
        nullptr,
        ValueKind::Bool,
        ApplyTiming::RestartRequired,
        true,
        1,
        0,
        1,
        nullptr,
        nullptr,
        0,
        true,
        true,
        false
    },
    {
        ToggleId::RenderLookaheadFrames,
        "playback.render_lookahead_frames",
        ToggleGroup::PlaybackPipelineAudio,
        "Render lookahead frames",
        "Speculative frames queued ahead of the current playback target to overlap decode, recon, and render. "
        "Auto uses 2 on the CUDA texture route and 0 on other routes. "
        "Env override: MLVAPP_PLAYBACK_RENDER_LOOKAHEAD_FRAMES (0..3).",
        "Playback/RenderLookaheadFrames",
        "MLVAPP_PLAYBACK_RENDER_LOOKAHEAD_FRAMES",
        "MLVAPP_GPU_TEX_NR_LOOKAHEAD_FRAMES",
        ValueKind::Enum,
        ApplyTiming::RestartRequired,
        false,
        -1,
        -1,
        playback_overlap::kMaxLookaheadFrames,
        "auto",
        kLookaheadOptions,
        kLookaheadOptionCount,
        false,
        true,
        false
    },
    {
        ToggleId::AvSync,
        "playback.av_sync",
        ToggleGroup::PlaybackPipelineAudio,
        "Continuous audio/video drift sync",
        "Continuously monitor and correct audio/video drift during Drop Frame playback. "
        "Inactive if Asynchronous Audio Start Thread is disabled. "
        "Env override: MLVAPP_PLAYBACK_AV_SYNC (1/0).",
        "Playback/AvSync",
        "MLVAPP_PLAYBACK_AV_SYNC",
        nullptr,
        ValueKind::Bool,
        ApplyTiming::RestartRequired,
        true,
        1,
        0,
        1,
        nullptr,
        nullptr,
        0,
        false,
        true,
        false
    },
    {
        ToggleId::AsyncAudioStart,
        "playback.async_audio_start",
        ToggleGroup::PlaybackPipelineAudio,
        "Asynchronous audio start thread",
        "Prepare and start audio playback on a dedicated worker thread so Play start does not stall the UI. "
        "Env override: MLVAPP_PLAYBACK_AUDIO_SYNC_LEGACY (1/true/on/yes disables).",
        "Playback/AsyncAudioStart",
        "MLVAPP_PLAYBACK_AUDIO_SYNC_LEGACY",
        nullptr,
        ValueKind::Bool,
        ApplyTiming::RestartRequired,
        true,
        1,
        0,
        1,
        nullptr,
        nullptr,
        0,
        true,
        true,
        false
    },

    // --- Group 4: CPU / SIMD & Threading ---
    {
        ToggleId::Avx2Enabled,
        "cpu.avx2_enabled",
        ToggleGroup::CpuSimdThreading,
        "AVX2 / FMA SIMD CPU acceleration",
        "Use AVX2+FMA vectorized kernels for debayer, dual-ISO, downsample, and raw processing when supported by the CPU. "
        "Env override: MLVAPP_DISABLE_AVX2 (1/true/yes/on disables).",
        "Performance/Avx2Enabled",
        "MLVAPP_DISABLE_AVX2",
        nullptr,
        ValueKind::Bool,
        ApplyTiming::RestartRequired,
        true,
        1,
        0,
        1,
        nullptr,
        nullptr,
        0,
        true,
        true,
        false
    },
    {
        ToggleId::PlaybackThreadCap,
        "cpu.playback_thread_cap",
        ToggleGroup::CpuSimdThreading,
        "Cap playback worker threads",
        "Limit automatic playback worker thread count (default cap 16) to avoid CPU oversubscription on high-core hosts. "
        "Env override: MLVAPP_DISABLE_PLAYBACK_THREAD_CAP (1/true/yes/on disables).",
        "Performance/PlaybackThreadCapEnabled",
        "MLVAPP_DISABLE_PLAYBACK_THREAD_CAP",
        nullptr,
        ValueKind::Bool,
        ApplyTiming::RestartRequired,
        true,
        1,
        0,
        1,
        nullptr,
        nullptr,
        0,
        true,
        true,
        false
    },
    {
        ToggleId::PlaybackMaxThreads,
        "cpu.playback_max_threads",
        ToggleGroup::CpuSimdThreading,
        "Max playback worker threads",
        "Maximum CPU worker threads used during playback when the thread cap is enabled (0 = Auto, up to 16). "
        "Env override: MLVAPP_PLAYBACK_MAX_THREADS (also overridden by MLVAPP_DISABLE_PLAYBACK_THREAD_CAP=1, "
        "MLVAPP_FORCE_THREADS, or MLVAPP_FORCE_SINGLETHREAD).",
        "Performance/PlaybackMaxThreads",
        "MLVAPP_PLAYBACK_MAX_THREADS",
        nullptr,
        ValueKind::Int,
        ApplyTiming::RestartRequired,
        false,
        0,
        0,
        64,
        nullptr,
        nullptr,
        0,
        false,
        true,
        false
    },
};

constexpr int kDescriptorCount = static_cast<int>( sizeof( kDescriptors ) / sizeof( kDescriptors[0] ) );
static_assert( kDescriptorCount == static_cast<int>( ToggleId::Count ),
               "kDescriptors must match ToggleId::Count" );

inline const ToggleDescriptor * descriptors( int * outCount )
{
    if( outCount ) *outCount = kDescriptorCount;
    return kDescriptors;
}

inline const ToggleDescriptor & descriptor( ToggleId id )
{
    const int idx = static_cast<int>( id );
    if( idx >= 0 && idx < kDescriptorCount ) return kDescriptors[idx];
    return kDescriptors[0];
}

namespace detail
{

struct ProcessManagedEnvRegistry
{
    std::mutex mutex;
    QSet<QString> names;
};

/* Heap-allocated and never destroyed (mirroring GpuFieldTelemetry.cpp) so
 * shutdown never hits static-destruction ordering issues. */
inline ProcessManagedEnvRegistry & managedRegistry()
{
    static ProcessManagedEnvRegistry * reg = new ProcessManagedEnvRegistry();
    return *reg;
}

inline void recordProcessManagedEnv( const char * envName )
{
    if( !envName || !*envName ) return;
    ProcessManagedEnvRegistry & reg = managedRegistry();
    std::lock_guard<std::mutex> lock( reg.mutex );
    reg.names.insert( QString::fromLatin1( envName ) );
}

inline void removeProcessManagedEnv( const char * envName )
{
    if( !envName || !*envName ) return;
    ProcessManagedEnvRegistry & reg = managedRegistry();
    std::lock_guard<std::mutex> lock( reg.mutex );
    reg.names.remove( QString::fromLatin1( envName ) );
}

} // namespace detail

/*! \brief True iff THIS process wrote \a envName during applyStartupEnvironmentFromSettings().
 *  Never trusts an inherited *_GUI_MANAGED env var from a parent process. */
inline bool isProcessManagedEnv( const char * envName )
{
    if( !envName || !*envName ) return false;
    detail::ProcessManagedEnvRegistry & reg = detail::managedRegistry();
    std::lock_guard<std::mutex> lock( reg.mutex );
    return reg.names.contains( QString::fromLatin1( envName ) );
}

/*! \brief Strips every startup-bridged toggle variable that THIS process wrote
 *  from \a env before spawning a child process (e.g. BatchWorkerPool --batch).
 *  External user environment variables are untouched. */
inline void stripGuiManagedEnvVars( QProcessEnvironment & env )
{
    QSet<QString> snapshot;
    {
        detail::ProcessManagedEnvRegistry & reg = detail::managedRegistry();
        std::lock_guard<std::mutex> lock( reg.mutex );
        snapshot = reg.names;
    }
    for( QSet<QString>::const_iterator it = snapshot.constBegin(); it != snapshot.constEnd(); ++it )
    {
        env.remove( *it );
    }
}

/*! \brief Test-only: clears the in-process managed-env registry. */
inline void resetProcessManagedEnvRegistryForTesting()
{
    detail::ProcessManagedEnvRegistry & reg = detail::managedRegistry();
    std::lock_guard<std::mutex> lock( reg.mutex );
    reg.names.clear();
}

struct EnvLookup
{
    std::function<bool( const char * )> isSet;
    std::function<QByteArray( const char * )> get;
    std::function<bool( const char * )> isProcessManaged;
    bool automationIsolated = false;
};

inline EnvLookup processEnvLookup()
{
    EnvLookup env;
    env.isSet = []( const char * name ) { return qEnvironmentVariableIsSet( name ); };
    env.get = []( const char * name ) { return qgetenv( name ); };
    env.isProcessManaged = []( const char * name ) { return isProcessManagedEnv( name ); };
    env.automationIsolated = automation_settings::isolated();
    return env;
}

inline bool isManagedByThisProcess( const char * envName, const EnvLookup & env )
{
    if( !envName || !*envName ) return false;
    return env.isProcessManaged ? env.isProcessManaged( envName ) : false;
}

/*! \brief Reads \a envName iff it is externally set (not written by THIS process's
 *  startup bridge). Never ignores an env var merely because an inherited
 *  *_GUI_MANAGED marker happens to be set in the environment. */
inline bool readExternalEnv( const char * envName, const EnvLookup & env, QByteArray * outRaw )
{
    if( !envName || !*envName ) return false;
    if( !env.isSet || !env.isSet( envName ) ) return false;
    if( isManagedByThisProcess( envName, env ) ) return false;
    if( outRaw ) *outRaw = env.get( envName );
    return true;
}

/*! \brief Matches qEnvironmentVariableIntValue() (base 0: decimal, 0x hex, 0 octal). */
inline bool parseEnvIntBase0( const QByteArray & raw, int * outValue )
{
    const QByteArray trimmed = raw.trimmed();
    if( trimmed.isEmpty() ) return false;
    bool ok = false;
    const int value = trimmed.toInt( &ok, 0 );
    if( !ok ) return false;
    if( outValue ) *outValue = value;
    return true;
}

inline int parsePositiveEnvInt( const QByteArray & raw, bool * outOk )
{
    int value = 0;
    if( parseEnvIntBase0( raw, &value ) && value > 0 )
    {
        if( outOk ) *outOk = true;
        return value;
    }
    if( outOk ) *outOk = false;
    return 0;
}

/*! \brief Exact parity with WorkerThreadCount.h:38 (qEnvironmentVariableIntValue("MLVAPP_FORCE_SINGLETHREAD") > 0):
 *  only a valid positive base-0 integer activates the single-thread override; non-integer garbage is ignored. */
inline bool parseForceSingleThreadExternal( const EnvLookup & env, QString * outRaw )
{
    QByteArray raw;
    if( !readExternalEnv( "MLVAPP_FORCE_SINGLETHREAD", env, &raw ) ) return false;
    int intVal = 0;
    if( parseEnvIntBase0( raw, &intVal ) && intVal > 0 )
    {
        if( outRaw ) *outRaw = QString::fromLocal8Bit( raw );
        return true;
    }
    return false;
}

inline bool parseForceThreadsExternal( const EnvLookup & env, int * outThreads, QString * outRaw )
{
    QByteArray raw;
    if( !readExternalEnv( "MLVAPP_FORCE_THREADS", env, &raw ) ) return false;
    bool ok = false;
    const int v = parsePositiveEnvInt( raw, &ok );
    if( !ok ) return false;
    if( outThreads ) *outThreads = v;
    if( outRaw ) *outRaw = QString::fromLocal8Bit( raw );
    return true;
}

/*! \brief Exact parity with PlaybackBackendPolicy.h externalGpuEnvPresent.
 *  When true, PlaybackBackendPolicy::resolve() marks the session unmanaged
 *  with label "Environment" (never forcing a "CUDA" or "CPU" backend token). */
inline bool findExternalPlaybackBackendEnv( const EnvLookup & env,
                                            QString * outVarName,
                                            QString * outRawValue )
{
    auto isBackendGuiManaged = [&env]( const char * name ) -> bool
    {
        if( !playback_backend::guiManagesName( name ) ) return false;
        const QByteArray marker = playback_backend::guiManagedMarker( name );
        return playback_backend::guiManagedMarkerSet( env.get( marker.constData() ) );
    };

    for( const char * name : playback_backend::kExternalGpuRequestEnvNames )
    {
        const QByteArray raw = env.get( name );
        if( raw.isEmpty() ) continue;
        if( isBackendGuiManaged( name ) ) continue;
        if( outVarName ) *outVarName = QString::fromLatin1( name );
        if( outRawValue ) *outRawValue = QString::fromLocal8Bit( raw );
        return true;
    }

    const QByteArray gpuExportRaw = env.get( playback_backend::kRawWorkerGpuSwitchEnvName );
    if( playback_backend::llrawprocEnvTruthy( gpuExportRaw ) )
    {
        if( outVarName ) *outVarName = QString::fromLatin1( playback_backend::kRawWorkerGpuSwitchEnvName );
        if( outRawValue ) *outRawValue = QString::fromLocal8Bit( gpuExportRaw );
        return true;
    }
    return false;
}

/*! \brief Exact parser matching debayer.c / raw_processing.c / playback_downsample.c / dualiso.c
 *  for MLVAPP_DISABLE_AVX2: returns 1 when disabled, 0 when explicitly off, -1 when unrecognized/empty. */
inline int parseAvx2DisableEnv( const QByteArray & raw )
{
    if( raw.isEmpty() ) return -1;
    const char * v = raw.constData();
    if( std::strcmp( v, "1" ) == 0 || std::strcmp( v, "true" ) == 0
     || std::strcmp( v, "TRUE" ) == 0 || std::strcmp( v, "True" ) == 0
     || std::strcmp( v, "yes" ) == 0 || std::strcmp( v, "on" ) == 0 )
    {
        return 1;
    }
    const QByteArray trimmed = raw.trimmed().toLower();
    if( trimmed.isEmpty() ) return -1;
    if( trimmed == "0" || trimmed == "false" || trimmed == "no" || trimmed == "off" )
    {
        return 0;
    }
    return -1;
}

struct ResolvedToggle
{
    ToggleId id = ToggleId::PlaybackBackend;
    bool hasStoredValue = false;

    bool storedBool = false;
    int storedInt = 0;
    QString storedToken;

    bool effectiveBool = false;
    int effectiveInt = 0;
    QString effectiveToken;

    bool isOverriddenByEnv = false;
    bool envValueUnrecognized = false;
    QString overridingEnvVar;
    QString overridingEnvRawValue;

    QString envOverrideDisplayText() const
    {
        if( !isOverriddenByEnv ) return QString();
        if( envValueUnrecognized )
        {
            return QStringLiteral( "Overridden by environment: %1=%2 (unrecognized; using default)" )
                .arg( overridingEnvVar, overridingEnvRawValue );
        }
        return QStringLiteral( "Overridden by environment: %1=%2" )
            .arg( overridingEnvVar, overridingEnvRawValue );
    }
};

inline QString lookaheadTokenForInt( int value )
{
    if( value < 0 ) return QStringLiteral( "auto" );
    const int clamped = qBound( 0, value, playback_overlap::kMaxLookaheadFrames );
    return QString::number( clamped );
}

inline int parseStoredLookaheadInt( const QVariant & value )
{
    if( !value.isValid() ) return -1;
    const int type = value.userType();
    if( type == QMetaType::QString || type == QMetaType::QByteArray )
    {
        const QString text = value.toString().trimmed().toLower();
        if( text.isEmpty() || text == QLatin1String( "auto" ) ) return -1;
        bool ok = false;
        const int parsed = text.toInt( &ok );
        if( !ok || parsed < 0 ) return -1;
        return qBound( 0, parsed, playback_overlap::kMaxLookaheadFrames );
    }
    bool ok = false;
    const int parsed = value.toInt( &ok );
    if( !ok || parsed < 0 ) return -1;
    return qBound( 0, parsed, playback_overlap::kMaxLookaheadFrames );
}

inline int parseStoredMaxThreadsInt( const QVariant & value )
{
    if( !value.isValid() ) return 0;
    bool ok = false;
    const int parsed = value.toInt( &ok );
    if( !ok || parsed <= 0 ) return 0;
    return qBound( 1, parsed, 64 );
}

namespace detail
{

inline void markUnrecognizedExternalOverride( ResolvedToggle & r,
                                              const ToggleDescriptor & d,
                                              const char * envName,
                                              const QByteArray & raw )
{
    r.isOverriddenByEnv = true;
    r.envValueUnrecognized = true;
    r.overridingEnvVar = QString::fromLatin1( envName );
    r.overridingEnvRawValue = QString::fromLocal8Bit( raw );
    if( d.kind == ValueKind::Bool )
    {
        r.effectiveBool = d.defaultBool;
        r.effectiveInt = d.defaultBool ? 1 : 0;
    }
    else if( d.kind == ValueKind::Enum )
    {
        r.effectiveInt = d.defaultInt;
        r.effectiveToken = QString::fromLatin1( d.defaultToken );
    }
    else
    {
        r.effectiveInt = d.defaultInt;
    }
}

} // namespace detail

inline ResolvedToggle resolve( ToggleId id, QSettings & settings, const EnvLookup & env )
{
    const ToggleDescriptor & d = descriptor( id );
    ResolvedToggle r;
    r.id = id;
    const QString key = QString::fromLatin1( d.settingsKey );
    r.hasStoredValue = settings.contains( key );
    const QVariant rawStored = r.hasStoredValue ? settings.value( key ) : QVariant();

    // 1. Read stored value (falling back to shipping default when absent/invalid).
    switch( id )
    {
    case ToggleId::PlaybackBackend:
    {
        const playback_backend::Backend b = playback_backend::parseSettingValue( rawStored, nullptr );
        r.storedInt = static_cast<int>( b );
        r.storedToken = QString::fromLatin1( playback_backend::token( b ) );
        r.effectiveInt = r.storedInt;
        r.effectiveToken = r.storedToken;
        break;
    }
    case ToggleId::ScopesDuringPlayback:
    {
        const int parsed = r.hasStoredValue
            ? playbackScopesModeFromToken( rawStored.toString().toLatin1() )
            : -1;
        const PlaybackScopesMode mode = parsed >= 0
            ? static_cast<PlaybackScopesMode>( parsed )
            : PlaybackScopesSettings::kDefaultMode();
        r.storedInt = static_cast<int>( mode );
        r.storedToken = QString::fromLatin1( playbackScopesModeToken( mode ) );
        r.effectiveInt = r.storedInt;
        r.effectiveToken = r.storedToken;
        break;
    }
    case ToggleId::RenderLookaheadFrames:
    {
        r.storedInt = parseStoredLookaheadInt( rawStored );
        r.storedToken = lookaheadTokenForInt( r.storedInt );
        r.effectiveInt = r.storedInt;
        r.effectiveToken = r.storedToken;
        break;
    }
    case ToggleId::PlaybackMaxThreads:
    {
        r.storedInt = parseStoredMaxThreadsInt( rawStored );
        r.effectiveInt = r.storedInt;
        break;
    }
    default:
    {
        r.storedBool = playback_conform::storedBoolOr( rawStored, d.defaultBool );
        r.storedInt = r.storedBool ? 1 : 0;
        r.effectiveBool = r.storedBool;
        r.effectiveInt = r.storedInt;
        break;
    }
    }

    // 2. Check external environment overrides (exact parser parity with runtime consumers).
    switch( id )
    {
    case ToggleId::PlaybackBackend:
    {
        // Matches PlaybackBackendPolicy.h:265: any external GPU env var leaves the backend
        // unmanaged with label "Environment" (never guessing "CUDA" for e.g. GL_VIEWPORT=1).
        QString envName;
        QString envVal;
        if( findExternalPlaybackBackendEnv( env, &envName, &envVal ) )
        {
            r.isOverriddenByEnv = true;
            r.overridingEnvVar = envName;
            r.overridingEnvRawValue = envVal;
            r.effectiveInt = -1;
            r.effectiveToken = QStringLiteral( "environment" );
        }
        return r;
    }
    case ToggleId::VSync:
    {
        // Direct QSettings-backed: invalid/empty env var falls back to QSettings (PlaybackSwapInterval.h).
        QByteArray raw;
        if( readExternalEnv( d.primaryEnvVar, env, &raw ) )
        {
            const int parsed = playbackSwapIntervalFromEnvValue( raw );
            if( parsed >= 0 )
            {
                r.isOverriddenByEnv = true;
                r.overridingEnvVar = QString::fromLatin1( d.primaryEnvVar );
                r.overridingEnvRawValue = QString::fromLocal8Bit( raw );
                r.effectiveBool = ( parsed != 0 );
                r.effectiveInt = r.effectiveBool ? 1 : 0;
            }
        }
        return r;
    }
    case ToggleId::ScopesDuringPlayback:
    {
        // Direct QSettings-backed: honored only in automation runs (PSO-01); invalid/empty falls back to QSettings.
        QByteArray raw;
        if( readExternalEnv( d.primaryEnvVar, env, &raw ) )
        {
            const int parsed = playbackScopesModeEnvOverride( raw, env.automationIsolated );
            if( parsed >= 0 )
            {
                const PlaybackScopesMode mode = static_cast<PlaybackScopesMode>( parsed );
                r.isOverriddenByEnv = true;
                r.overridingEnvVar = QString::fromLatin1( d.primaryEnvVar );
                r.overridingEnvRawValue = QString::fromLocal8Bit( raw );
                r.effectiveInt = parsed;
                r.effectiveToken = QString::fromLatin1( playbackScopesModeToken( mode ) );
            }
        }
        return r;
    }
    case ToggleId::AutoHideEditPanel:
    {
        // Direct QSettings-backed: honored only in automation runs; invalid/empty falls back to QSettings.
        QByteArray raw;
        if( env.automationIsolated && readExternalEnv( d.primaryEnvVar, env, &raw ) )
        {
            const int parsed = playback_autohide_edit_panel::parseEnvOverrideToken( raw );
            if( parsed >= 0 )
            {
                r.isOverriddenByEnv = true;
                r.overridingEnvVar = QString::fromLatin1( d.primaryEnvVar );
                r.overridingEnvRawValue = QString::fromLocal8Bit( raw );
                r.effectiveBool = ( parsed != 0 );
                r.effectiveInt = r.effectiveBool ? 1 : 0;
            }
        }
        return r;
    }
    case ToggleId::ConformEnabled:
    {
        // Direct QSettings-backed: invalid/empty env var falls back to QSettings (PlaybackConformPolicy.h).
        QByteArray raw;
        if( readExternalEnv( d.primaryEnvVar, env, &raw ) )
        {
            const int parsed = playback_conform::conformEnabledFromEnvValue( raw );
            if( parsed >= 0 )
            {
                r.isOverriddenByEnv = true;
                r.overridingEnvVar = QString::fromLatin1( d.primaryEnvVar );
                r.overridingEnvRawValue = QString::fromLocal8Bit( raw );
                r.effectiveBool = ( parsed != 0 );
                r.effectiveInt = r.effectiveBool ? 1 : 0;
            }
        }
        return r;
    }
    case ToggleId::AvSync:
    {
        QByteArray raw;
        if( readExternalEnv( d.primaryEnvVar, env, &raw ) )
        {
            if( raw == QByteArrayLiteral( "0" ) || raw == QByteArrayLiteral( "1" ) )
            {
                r.isOverriddenByEnv = true;
                r.overridingEnvVar = QString::fromLatin1( d.primaryEnvVar );
                r.overridingEnvRawValue = QString::fromLocal8Bit( raw );
                r.effectiveBool = ( raw == QByteArrayLiteral( "1" ) );
                r.effectiveInt = r.effectiveBool ? 1 : 0;
            }
            else
            {
                detail::markUnrecognizedExternalOverride( r, d, d.primaryEnvVar, raw );
            }
        }
        return r;
    }
    case ToggleId::GpuFieldTelemetry:
    {
        // Exact parity with GpuFieldTelemetryCore::parseEnabled(): empty/whitespace keeps default ON
        // (and blocks QSettings bridge because the external env var is preserved).
        QByteArray raw;
        if( readExternalEnv( d.primaryEnvVar, env, &raw ) )
        {
            if( raw.trimmed().isEmpty() )
            {
                detail::markUnrecognizedExternalOverride( r, d, d.primaryEnvVar, raw );
            }
            else
            {
                r.isOverriddenByEnv = true;
                r.overridingEnvVar = QString::fromLatin1( d.primaryEnvVar );
                r.overridingEnvRawValue = QString::fromLocal8Bit( raw );
                r.effectiveBool = GpuFieldTelemetryCore::parseEnabled( raw.constData() );
                r.effectiveInt = r.effectiveBool ? 1 : 0;
            }
        }
        return r;
    }
    case ToggleId::GpuWindowPaintPerSubmit:
    {
        // Exact parity with GpuDisplayWindow.cpp:118: unset -> default ON;
        // literal "0" -> OFF; any other set value -> ON.
        QByteArray raw;
        if( readExternalEnv( d.primaryEnvVar, env, &raw ) )
        {
            r.isOverriddenByEnv = true;
            r.overridingEnvVar = QString::fromLatin1( d.primaryEnvVar );
            r.overridingEnvRawValue = QString::fromLocal8Bit( raw );
            r.effectiveBool = ( raw != QByteArrayLiteral( "0" ) );
            r.effectiveInt = r.effectiveBool ? 1 : 0;
        }
        return r;
    }
    case ToggleId::HqPlaybackDownscale:
    {
        // Exact parity with MainWindow.cpp:5467: unset -> default ON;
        // set to trimmed "0" -> ON; any other set value (including "", "false", "off", "1") -> OFF.
        QByteArray raw;
        if( readExternalEnv( d.primaryEnvVar, env, &raw ) )
        {
            const bool disabled = ( raw.trimmed() != QByteArrayLiteral( "0" ) );
            r.isOverriddenByEnv = true;
            r.overridingEnvVar = QString::fromLatin1( d.primaryEnvVar );
            r.overridingEnvRawValue = QString::fromLocal8Bit( raw );
            r.effectiveBool = !disabled;
            r.effectiveInt = r.effectiveBool ? 1 : 0;
        }
        return r;
    }
    case ToggleId::PlayStartPreroll:
    {
        // Exact parity with MainWindow.cpp:2267: empty/whitespace keeps default ON (unrecognized/empty
        // external var blocks QSettings bridge); trimmed "0"/ci "false" -> ON; any other non-empty -> OFF.
        QByteArray raw;
        if( readExternalEnv( d.primaryEnvVar, env, &raw ) )
        {
            const QString trimmed = QString::fromLocal8Bit( raw ).trimmed();
            if( trimmed.isEmpty() )
            {
                detail::markUnrecognizedExternalOverride( r, d, d.primaryEnvVar, raw );
            }
            else
            {
                const bool disabled = ( trimmed != QLatin1String( "0" )
                    && trimmed.compare( QLatin1String( "false" ), Qt::CaseInsensitive ) != 0 );
                r.isOverriddenByEnv = true;
                r.overridingEnvVar = QString::fromLatin1( d.primaryEnvVar );
                r.overridingEnvRawValue = QString::fromLocal8Bit( raw );
                r.effectiveBool = !disabled;
                r.effectiveInt = r.effectiveBool ? 1 : 0;
            }
        }
        return r;
    }
    case ToggleId::RawUint16Prefetch:
    {
        // Exact parity with video_mlv.c:257 (mlv_env_value_is_truthy):
        // "1"/ci "true"/"yes"/"on" disables; "0"/"false"/"no"/"off" keeps enabled;
        // any other present external value keeps default ON (and blocks QSettings bridge).
        QByteArray raw;
        if( readExternalEnv( d.primaryEnvVar, env, &raw ) )
        {
            const QByteArray lower = raw.toLower();
            if( lower == "1" || lower == "true" || lower == "yes" || lower == "on" )
            {
                r.isOverriddenByEnv = true;
                r.overridingEnvVar = QString::fromLatin1( d.primaryEnvVar );
                r.overridingEnvRawValue = QString::fromLocal8Bit( raw );
                r.effectiveBool = false;
                r.effectiveInt = 0;
            }
            else if( lower == "0" || lower == "false" || lower == "no" || lower == "off" )
            {
                r.isOverriddenByEnv = true;
                r.overridingEnvVar = QString::fromLatin1( d.primaryEnvVar );
                r.overridingEnvRawValue = QString::fromLocal8Bit( raw );
                r.effectiveBool = true;
                r.effectiveInt = 1;
            }
            else
            {
                detail::markUnrecognizedExternalOverride( r, d, d.primaryEnvVar, raw );
            }
        }
        return r;
    }
    case ToggleId::Avx2Enabled:
    {
        QByteArray raw;
        if( readExternalEnv( d.primaryEnvVar, env, &raw ) )
        {
            const int parsed = parseAvx2DisableEnv( raw );
            if( parsed >= 0 )
            {
                r.isOverriddenByEnv = true;
                r.overridingEnvVar = QString::fromLatin1( d.primaryEnvVar );
                r.overridingEnvRawValue = QString::fromLocal8Bit( raw );
                r.effectiveBool = ( parsed == 0 );
                r.effectiveInt = r.effectiveBool ? 1 : 0;
            }
            else
            {
                detail::markUnrecognizedExternalOverride( r, d, d.primaryEnvVar, raw );
            }
        }
        return r;
    }
    case ToggleId::RenderLookaheadFrames:
    {
        const char * candidates[2] = { d.primaryEnvVar, d.secondaryEnvVar };
        const char * firstUnrecognizedName = nullptr;
        QByteArray firstUnrecognizedRaw;
        for( int i = 0; i < 2; ++i )
        {
            if( !candidates[i] ) continue;
            QByteArray raw;
            if( !readExternalEnv( candidates[i], env, &raw ) ) continue;
            int parsed = 0;
            if( parseEnvIntBase0( raw, &parsed ) )
            {
                const int clamped = qBound( 0, parsed, playback_overlap::kMaxLookaheadFrames );
                r.isOverriddenByEnv = true;
                r.overridingEnvVar = QString::fromLatin1( candidates[i] );
                r.overridingEnvRawValue = QString::fromLocal8Bit( raw );
                r.effectiveInt = clamped;
                r.effectiveToken = lookaheadTokenForInt( clamped );
                return r;
            }
            if( !firstUnrecognizedName )
            {
                firstUnrecognizedName = candidates[i];
                firstUnrecognizedRaw = raw;
            }
        }
        if( firstUnrecognizedName )
        {
            detail::markUnrecognizedExternalOverride( r, d, firstUnrecognizedName, firstUnrecognizedRaw );
        }
        return r;
    }
    case ToggleId::PlaybackThreadCap:
    {
        QString forceRaw;
        if( parseForceSingleThreadExternal( env, &forceRaw ) )
        {
            r.isOverriddenByEnv = true;
            r.overridingEnvVar = QStringLiteral( "MLVAPP_FORCE_SINGLETHREAD" );
            r.overridingEnvRawValue = forceRaw;
            r.effectiveBool = false;
            r.effectiveInt = 0;
            return r;
        }
        int forcedThreads = 0;
        if( parseForceThreadsExternal( env, &forcedThreads, &forceRaw ) )
        {
            r.isOverriddenByEnv = true;
            r.overridingEnvVar = QStringLiteral( "MLVAPP_FORCE_THREADS" );
            r.overridingEnvRawValue = forceRaw;
            r.effectiveBool = false;
            r.effectiveInt = 0;
            return r;
        }
        QByteArray raw;
        if( readExternalEnv( d.primaryEnvVar, env, &raw ) )
        {
            const playback_env_flag::Value parsed = playback_env_flag::parse( raw.constData() );
            if( parsed == playback_env_flag::Value::On || parsed == playback_env_flag::Value::Off )
            {
                const bool disabled = mlvappEnvFlagEnabled( raw );
                r.isOverriddenByEnv = true;
                r.overridingEnvVar = QString::fromLatin1( d.primaryEnvVar );
                r.overridingEnvRawValue = QString::fromLocal8Bit( raw );
                r.effectiveBool = !disabled;
                r.effectiveInt = r.effectiveBool ? 1 : 0;
            }
            else
            {
                detail::markUnrecognizedExternalOverride( r, d, d.primaryEnvVar, raw );
            }
        }
        return r;
    }
    case ToggleId::PlaybackMaxThreads:
    {
        QString forceRaw;
        if( parseForceSingleThreadExternal( env, &forceRaw ) )
        {
            r.isOverriddenByEnv = true;
            r.overridingEnvVar = QStringLiteral( "MLVAPP_FORCE_SINGLETHREAD" );
            r.overridingEnvRawValue = forceRaw;
            r.effectiveInt = 1;
            return r;
        }
        int forcedThreads = 0;
        if( parseForceThreadsExternal( env, &forcedThreads, &forceRaw ) )
        {
            r.isOverriddenByEnv = true;
            r.overridingEnvVar = QStringLiteral( "MLVAPP_FORCE_THREADS" );
            r.overridingEnvRawValue = forceRaw;
            r.effectiveInt = forcedThreads; // unclamped: preserve exact external thread count
            return r;
        }
        QByteArray disableCapRaw;
        if( readExternalEnv( "MLVAPP_DISABLE_PLAYBACK_THREAD_CAP", env, &disableCapRaw )
         && mlvappEnvFlagEnabled( disableCapRaw ) )
        {
            r.isOverriddenByEnv = true;
            r.overridingEnvVar = QStringLiteral( "MLVAPP_DISABLE_PLAYBACK_THREAD_CAP" );
            r.overridingEnvRawValue = QString::fromLocal8Bit( disableCapRaw );
            r.effectiveInt = 0;
            return r;
        }
        QByteArray raw;
        if( readExternalEnv( d.primaryEnvVar, env, &raw ) )
        {
            bool ok = false;
            const int parsed = parsePositiveEnvInt( raw, &ok );
            if( ok )
            {
                r.isOverriddenByEnv = true;
                r.overridingEnvVar = QString::fromLatin1( d.primaryEnvVar );
                r.overridingEnvRawValue = QString::fromLocal8Bit( raw );
                r.effectiveInt = parsed; // unclamped: display exact external value even if > 64
            }
            else
            {
                detail::markUnrecognizedExternalOverride( r, d, d.primaryEnvVar, raw );
            }
        }
        return r;
    }
    default:
    {
        // PlaybackEnvFlags.h exact parser (GpuAmazeOffload, GpuRoutePrewarm, GpuClockKick,
        // GpuWarmOutputReuse, WindowsFullscreenBorder, AsyncAudioStart).
        QByteArray raw;
        if( readExternalEnv( d.primaryEnvVar, env, &raw ) )
        {
            const playback_env_flag::Value parsed = playback_env_flag::parse( raw.constData() );
            if( parsed == playback_env_flag::Value::On || parsed == playback_env_flag::Value::Off )
            {
                const bool envBool = ( parsed == playback_env_flag::Value::On );
                r.isOverriddenByEnv = true;
                r.overridingEnvVar = QString::fromLatin1( d.primaryEnvVar );
                r.overridingEnvRawValue = QString::fromLocal8Bit( raw );
                r.effectiveBool = d.envInverted ? !envBool : envBool;
                r.effectiveInt = r.effectiveBool ? 1 : 0;
            }
            else
            {
                detail::markUnrecognizedExternalOverride( r, d, d.primaryEnvVar, raw );
            }
        }
        return r;
    }
    }
}

inline ResolvedToggle resolve( ToggleId id )
{
    auto setStore = automation_settings::openAppSettings();
    return resolve( id, *setStore, processEnvLookup() );
}

/*! \brief Non-syncing staged writes (call settings.sync() once after batching edits). */
inline void stageBoolSetting( ToggleId id, bool value, QSettings & settings )
{
    const ToggleDescriptor & d = descriptor( id );
    settings.setValue( QString::fromLatin1( d.settingsKey ), value );
}

inline void stageIntSetting( ToggleId id, int value, QSettings & settings )
{
    const ToggleDescriptor & d = descriptor( id );
    const int clamped = qBound( d.minInt, value, d.maxInt );
    settings.setValue( QString::fromLatin1( d.settingsKey ), clamped );
}

inline void stageTokenSetting( ToggleId id, const QString & token, QSettings & settings )
{
    const ToggleDescriptor & d = descriptor( id );
    const QString key = QString::fromLatin1( d.settingsKey );
    if( id == ToggleId::PlaybackBackend )
    {
        const playback_backend::Backend b = playback_backend::parseSetting( token, nullptr );
        settings.setValue( key, QString::fromLatin1( playback_backend::token( b ) ) );
    }
    else if( id == ToggleId::ScopesDuringPlayback )
    {
        const int parsed = playbackScopesModeFromToken( token.toLatin1() );
        const PlaybackScopesMode mode = parsed >= 0
            ? static_cast<PlaybackScopesMode>( parsed )
            : PlaybackScopesSettings::kDefaultMode();
        settings.setValue( key, QString::fromLatin1( playbackScopesModeToken( mode ) ) );
    }
    else if( id == ToggleId::RenderLookaheadFrames )
    {
        const int parsed = parseStoredLookaheadInt( QVariant( token ) );
        settings.setValue( key, parsed );
    }
    else
    {
        settings.setValue( key, token );
    }
}

inline void stageResetAllToDefaults( QSettings & settings )
{
    for( int i = 0; i < kDescriptorCount; ++i )
    {
        settings.remove( QString::fromLatin1( kDescriptors[i].settingsKey ) );
    }
}

inline bool writeBoolSetting( ToggleId id, bool value, QSettings & settings )
{
    stageBoolSetting( id, value, settings );
    settings.sync();
    return settings.status() == QSettings::NoError;
}

inline bool writeIntSetting( ToggleId id, int value, QSettings & settings )
{
    stageIntSetting( id, value, settings );
    settings.sync();
    return settings.status() == QSettings::NoError;
}

inline bool writeTokenSetting( ToggleId id, const QString & token, QSettings & settings )
{
    stageTokenSetting( id, token, settings );
    settings.sync();
    return settings.status() == QSettings::NoError;
}

inline bool writeBoolSetting( ToggleId id, bool value )
{
    auto setStore = automation_settings::openAppSettings();
    return writeBoolSetting( id, value, *setStore );
}

inline bool writeIntSetting( ToggleId id, int value )
{
    auto setStore = automation_settings::openAppSettings();
    return writeIntSetting( id, value, *setStore );
}

inline bool writeTokenSetting( ToggleId id, const QString & token )
{
    if( id == ToggleId::PlaybackBackend )
    {
        const playback_backend::Backend b = playback_backend::parseSetting( token, nullptr );
        return playback_backend::writeSetting( b );
    }
    auto setStore = automation_settings::openAppSettings();
    return writeTokenSetting( id, token, *setStore );
}

/*! \brief Removes all stored toggle keys from QSettings, restoring shipping defaults
 *  (external environment variables are never touched). */
inline bool resetAllToDefaults( QSettings & settings )
{
    stageResetAllToDefaults( settings );
    settings.sync();
    return settings.status() == QSettings::NoError;
}

inline bool resetAllToDefaults()
{
    auto setStore = automation_settings::openAppSettings();
    return resetAllToDefaults( *setStore );
}

namespace detail
{

inline bool hasPreExistingExternalEnvForDescriptor( const ToggleDescriptor & d, const EnvLookup & env )
{
    // Never overwrite any pre-existing external env var, even if its raw text does not parse.
    if( d.primaryEnvVar && env.isSet && env.isSet( d.primaryEnvVar )
     && !isManagedByThisProcess( d.primaryEnvVar, env ) )
    {
        return true;
    }
    if( d.secondaryEnvVar && env.isSet && env.isSet( d.secondaryEnvVar )
     && !isManagedByThisProcess( d.secondaryEnvVar, env ) )
    {
        return true;
    }
    return false;
}

inline void applyManagedEnvForDescriptor( const ToggleDescriptor & d,
                                          const ResolvedToggle & resolved,
                                          const EnvLookup & env )
{
    if( !d.primaryEnvVar || !*d.primaryEnvVar ) return;
    if( resolved.isOverriddenByEnv ) return;
    if( hasPreExistingExternalEnvForDescriptor( d, env ) ) return;

    bool needOverride = false;
    QByteArray targetValue;

    if( d.kind == ValueKind::Bool )
    {
        if( resolved.storedBool != d.defaultBool )
        {
            needOverride = true;
            const bool envFlag = d.envInverted ? !resolved.storedBool : resolved.storedBool;
            targetValue = envFlag ? QByteArrayLiteral( "1" ) : QByteArrayLiteral( "0" );
        }
    }
    else if( d.id == ToggleId::RenderLookaheadFrames )
    {
        if( resolved.storedInt >= 0 )
        {
            needOverride = true;
            targetValue = QByteArray::number( qBound( 0, resolved.storedInt, playback_overlap::kMaxLookaheadFrames ) );
        }
    }
    else if( d.id == ToggleId::PlaybackMaxThreads )
    {
        if( resolved.storedInt > 0 )
        {
            needOverride = true;
            targetValue = QByteArray::number( qBound( 1, resolved.storedInt, d.maxInt ) );
        }
    }

    if( needOverride )
    {
        qputenv( d.primaryEnvVar, targetValue );
        recordProcessManagedEnv( d.primaryEnvVar );
    }
    else if( isManagedByThisProcess( d.primaryEnvVar, env ) )
    {
        qunsetenv( d.primaryEnvVar );
        removeProcessManagedEnv( d.primaryEnvVar );
    }
}

} // namespace detail

/*! \brief MUST ONLY be called ONCE at single-threaded startup in main() (normal interactive
 *  GUI launches, after automation_settings::isolate and before GpuFieldTelemetry /
 *  PlaybackBackend / MainWindow / any worker thread). Bridges persisted non-default toggle
 *  values into their MLVAPP_* env vars, recording them in the in-process registry so child
 *  processes can strip them and the UI never confuses them with external overrides.
 *  Never overwrites any pre-existing external env var. */
inline void applyStartupEnvironmentFromSettings( QSettings & settings )
{
    const EnvLookup env = processEnvLookup();
    for( int i = 0; i < kDescriptorCount; ++i )
    {
        const ToggleDescriptor & d = kDescriptors[i];
        if( !d.managedEnvAtStartup ) continue;
        const ResolvedToggle resolved = resolve( d.id, settings, env );
        detail::applyManagedEnvForDescriptor( d, resolved, env );
    }
}

inline void applyStartupEnvironmentFromSettings()
{
    auto setStore = automation_settings::openAppSettings();
    applyStartupEnvironmentFromSettings( *setStore );
}

} // namespace app_toggle_settings

#endif // APPTOGGLESETTINGS_H
