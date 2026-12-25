/*!
 * \file PlaybackBackendPolicy.h
 * \brief PLAYBACK-BACKEND-SETTING-UI-1: the user's playback backend setting (Playback > Playback Backend: Auto / CUDA / CPU).
 *        Pure (QtCore only), so console_tests pins it; the probe and the environment are applied by PlaybackBackend.cpp.
 *
 * Owner, 2026-12-01: "CUDA vs CPU playback needs to be a setting in the UI and enabled if a CUDA card is detected.
 * Eventually we will have an OpenGL playback option as well."
 *
 * The backend is chosen ONCE, at app start, before the QApplication exists: QT_OPENGL, AA_ShareOpenGLContexts and the GPU
 * display surface are process-start decisions. A change in the menu is persisted and takes effect at the next start.
 */

#ifndef PLAYBACKBACKENDPOLICY_H
#define PLAYBACKBACKENDPOLICY_H

#include "AutomationSettings.h"

#include <QByteArray>
#include <QMetaType>
#include <QSettings>
#include <QSize>
#include <QString>
#include <QVariant>

#include <algorithm>
#include <cstring>
#include <functional>

namespace playback_backend
{

enum class Backend { Auto = 0, Cuda, OpenGl, Cpu };

/*! \brief One selectable backend. The table below is the ONLY list of backends: no other code may enumerate them. */
struct Row
{
    Backend id;
    const char *token;        // the persisted value; never changes once shipped
    const char *menuText;
    bool needsCudaDevice;     // the row is only enabled where the CUDA probe said usable (or it is the stored choice)
};

// No inline variables: the Qt 5 macOS configuration builds the app as C++14 (MLVApp.pro). A namespace-scope constexpr
// object has internal linkage, so every translation unit gets its own identical copy.
constexpr Row kRows[] = {
    { Backend::Auto, "auto", "Auto", false },
    { Backend::Cuda, "cuda", "CUDA", true },
    { Backend::OpenGl, "opengl", "OpenGL (CPU Decode + GPU Display)", false },
    { Backend::Cpu, "cpu", "CPU", false },
};
constexpr int kRowCount = static_cast<int>( sizeof( kRows ) / sizeof( kRows[0] ) );

/*! \brief The persisted key. The value is the row TOKEN string, never an int, so a new row never shifts stored values. */
constexpr const char *kSettingsKey = "Playback/Backend";

inline const Row &rowFor( Backend id )
{
    for( const Row &row : kRows )
        if( row.id == id ) return row;
    return kRows[0];
}

inline const char *token( Backend id ) { return rowFor( id ).token; }

/*! \brief Trimmed and case-folded. Empty or unknown (an "opengl" from a newer build, "2", garbage) reads Auto with *stale. */
inline Backend parseSetting( const QString &raw, bool *stale )
{
    const QString folded = raw.trimmed().toLower();
    for( const Row &row : kRows )
    {
        if( folded == QLatin1String( row.token ) )
        {
            if( stale ) *stale = false;
            return row.id;
        }
    }
    if( stale ) *stale = true;
    return Backend::Auto;
}

/*! \brief A stored value: missing (invalid) reads Auto, not stale; a string, or a byte array (read as UTF-8 text, as some
 *  QSettings formats return one), parses; any other type (an int written by some other build, a bool, a list) reads Auto
 *  with *stale. r11 (adversary A9 on 115f56f4): this said "a string parses" while the byte-array case was pinned. */
inline Backend parseSettingValue( const QVariant &value, bool *stale )
{
    if( !value.isValid() )
    {
        if( stale ) *stale = false;
        return Backend::Auto;
    }
    const int type = value.userType();   // Qt 5 and Qt 6 (QVariant::metaType is Qt 6 only)
    if( type == QMetaType::QString ) return parseSetting( value.toString(), stale );
    if( type == QMetaType::QByteArray ) return parseSetting( QString::fromUtf8( value.toByteArray() ), stale );
    if( stale ) *stale = true;
    return Backend::Auto;
}

inline Backend readSetting( bool *stale )
{
    auto setStore = automation_settings::openAppSettings(); QSettings &set = *setStore;
    const QString key = QString::fromLatin1( kSettingsKey );
    return parseSettingValue( set.contains( key ) ? set.value( key ) : QVariant(), stale );
}

/*! \brief Persists ONLY this key (as its token). False when the store refused the write (adversary pass-2 A4 on 10a55068:
 *  the menu must not report a choice the next start will not see). */
inline bool writeSetting( Backend id )
{
    const QString key = QString::fromLatin1( kSettingsKey );
    auto setStore = automation_settings::openAppSettings(); QSettings &set = *setStore;
    const bool had = set.contains( key );
    const QVariant previous = set.value( key );
    set.setValue( key, QString::fromLatin1( token( id ) ) );
    set.sync();
    if( set.status() == QSettings::NoError ) return true;
    // Refused: Qt keeps an unsaved key in its per-file cache, so later reads in this process (the menu's check mark) would
    // show a choice the file does not hold. Put the stored value back in memory.
    if( had ) set.setValue( key, previous );
    else set.remove( key );
    return false;
}

/*! \brief What the start-time CUDA probe (llrpGpuPlaybackReconProbeBackend, by name; r2) and OpenGL hardware-adapter probe found. */
struct Probe
{
    enum class Cuda { NotProbed, Usable, Unavailable, Suppressed } cuda = Cuda::NotProbed;
    enum class OpenGl { NotProbed, Usable, Unavailable, Suppressed } opengl = OpenGl::NotProbed;
    QString reason;           // why CUDA Unavailable (kReasonNotInstalled, kReasonProbeTimedOut, kReasonLoadOrCreateFailed)
    QString openglReason;     // why OpenGL Unavailable (kReasonNoHardwareOpenGl, kReasonSoftwareOpenGl, ...)
    double ms = 0.0;
    // r10 (sol S1 on da7f8727): llrpGpuPlaybackReconBackendInstalled(), read at every managed start whether or not the probe
    // runs (a file check, no load): 1 the backend DLL is in the application directory, 0 it is not, -1 unknown (an explicit
    // DLL path is set, or nothing was read).
    int installed = -1;
};

// r10: the reasons the start-time probe names (PlaybackBackend.cpp).
constexpr const char *kReasonNotInstalled = "not installed";              // fable B1, sol S1: no DLL in the application directory
constexpr const char *kReasonProbeTimedOut = "probe timed out";           // sol S3: the probe did not answer within the bound
constexpr const char *kReasonLoadOrCreateFailed = "backend load or create failed";
constexpr const char *kReasonLostInProbe = "device lost during the probe";   // r10 adversary A8 on 71e67f52
constexpr const char *kReasonNoHardwareOpenGl = "no hardware OpenGL GPU";
constexpr const char *kReasonSoftwareOpenGl = "software OpenGL renderer";

/*! \brief r10 (sol S1): the backend DLL is known to be absent from the application directory. */
inline bool backendNotInstalled( const Probe &probe )
{
    return probe.installed == 0 || ( probe.cuda == Probe::Cuda::Unavailable && probe.reason == QLatin1String( kReasonNotInstalled ) );
}

/*! \brief PLAYBACK-BACKEND-SETTING-UI-1 r19 (adversary 4dd9315f:A1): this observation's answer is "not installed" (the file
 *  check read the default DLL absent), the one answer the loader's default-DLL pin (llrpGpuPlaybackReconPinDefaultAbsence)
 *  holds to. */
inline bool observedNotInstalled( const Probe &probe )
{
    return probe.cuda == Probe::Cuda::Unavailable && probe.installed == 0;
}

/*! \brief What outranks the setting at this start. */
struct Overrides
{
    bool automationRun = false;          // --profile-playback, --gui-smoke-playback, MLVAPP_AUTOPLAY_SECONDS
    bool gpuFlagOnCommandLine = false;   // a --gpu-* flag (main.cpp hasGpuRelatedFlag)
    bool externalGpuEnv = false;         // a GPU backend variable the user set (externalGpuEnvPresent)
    bool profilingPresetOn = false;      // Performance Profiling > "Scoped CUDA playback profiling preset"
};

/*! \brief The probe (a CUDA DLL load and backend create) runs only when its answer can change what is applied or what the
 *  label says. r10 (sol S4 on da7f8727): the profiling preset's label names the backend the probe observed, so a preset start
 *  outside an automation run probes too (it used to report CUDA unprobed on a CPU-only host). */
inline bool probeNeeded( Backend setting, const Overrides &o )
{
    if( o.automationRun ) return false;
    if( o.profilingPresetOn ) return true;
    if( o.gpuFlagOnCommandLine || o.externalGpuEnv ) return false;
    return setting == Backend::Auto || setting == Backend::Cuda;
}

/*! \brief Whether the start-time hardware OpenGL adapter check runs: always for an explicit OpenGL setting,
 *  and for Auto after a conclusive non-suppressed CUDA miss (not timed out, not device-lost). Never makes a CUDA call. */
inline bool openGlProbeNeeded( Backend setting, const Overrides &o, const Probe &cudaProbe = Probe() )
{
    if( o.automationRun ) return false;
    if( o.profilingPresetOn ) return false;
    if( o.gpuFlagOnCommandLine || o.externalGpuEnv ) return false;
    if( setting == Backend::OpenGl ) return true;
    if( setting == Backend::Auto
     && cudaProbe.cuda == Probe::Cuda::Unavailable
     && cudaProbe.reason != QLatin1String( kReasonProbeTimedOut )
     && cudaProbe.reason != QLatin1String( kReasonLostInProbe ) )
        return true;
    return false;
}

struct Decision
{
    Backend setting = Backend::Auto;
    Backend effective = Backend::Auto;   // meaningful only when managed (an unmanaged start keeps Auto: not decided here)
    bool managed = false;                // the app decided the backend at this start
    bool applyCudaBackendEnv = false;    // CrashForensics::applyCudaPlaybackBackendEnvironment(true)
    bool applyOpenGlBackendEnv = false;  // CrashForensics::applyOpenGlPlaybackBackendEnvironment(true)
    bool applyProfilingPreset = false;   // CrashForensics::applyCudaPlaybackProfilingEnvironment(true) (the base behaviour)
    bool fellBack = false;               // CUDA or OpenGL was chosen and is not usable: CPU in use
    bool clearManagedBackendEnv = false; // managed and nothing applied: remove GUI-marked backend values a parent left
    QString label;                       // the info label's backend ("" = nothing shown)
    QString reason;                      // the log's reason
};

inline QString unavailableReason( const Probe &probe )
{
    if( probe.cuda == Probe::Cuda::Suppressed ) return QStringLiteral( "GPU safe start" );
    const QString reason = probe.reason.trimmed();
    if( !reason.isEmpty() ) return reason;
    return probe.cuda == Probe::Cuda::NotProbed ? QStringLiteral( "not probed" ) : QStringLiteral( "unknown" );
}

inline QString openGlUnavailableReason( const Probe &probe )
{
    if( probe.opengl == Probe::OpenGl::Suppressed ) return QStringLiteral( "GPU safe start" );
    const QString reason = probe.openglReason.trimmed();
    if( !reason.isEmpty() ) return reason;
    return probe.opengl == Probe::OpenGl::NotProbed ? QStringLiteral( "not probed" ) : QStringLiteral( "unknown" );
}

inline bool autoCanFallbackToOpenGl( const Probe &probe )
{
    if( probe.cuda == Probe::Cuda::Usable || probe.cuda == Probe::Cuda::Suppressed ) return false;
    if( probe.opengl != Probe::OpenGl::Usable ) return false;
    if( probe.reason == QLatin1String( kReasonProbeTimedOut )
     || probe.reason == QLatin1String( kReasonLostInProbe ) ) return false;
    return true;
}

/*! \brief The preset's decision from what the probe observed (r10, sol S4 on da7f8727). The preset's environment is applied as
 *  on the base either way; the effective backend and the label are CUDA only when the probe found CUDA usable, and otherwise
 *  CPU recon with the reason ("CPU recon (profiling preset: not installed)"): the recon route falls back to CPU, while the
 *  preset's CUDA AMaZE request stands on its own DLL (r16, pass 28 A5). */
inline void presetDecision( Decision &d, const Probe &probe, const QString &reasonPrefix )
{
    d.managed = true;
    d.applyProfilingPreset = true;
    if( probe.cuda == Probe::Cuda::Usable )
    {
        d.effective = Backend::Cuda;
        d.label = QStringLiteral( "CUDA (profiling preset)" );
        d.reason = reasonPrefix;
        return;
    }
    // PLAYBACK-BACKEND-SETTING-UI-1 r16 (adversary pass 28 A5 on 62bcf2f0, aa73021f:A7): the probe answers for the recon backend
    // only. The preset still turns on GPU processing and CUDA AMaZE, whose own DLL (igpu_amaze_debayer_cuda.dll) may load when the
    // recon DLL does not, so a bare "CPU" named a route that could run CUDA AMaZE. The label names the part it observed.
    d.effective = Backend::Cpu;
    d.label = QStringLiteral( "CPU recon (profiling preset: " ) + unavailableReason( probe ) + QStringLiteral( ")" );
    d.reason = reasonPrefix + QStringLiteral( "; cuda " ) + unavailableReason( probe );
}

/*! \brief r19 (adversary 4dd9315f:A1): a managed decision that turns CUDA rows on (the preset applies them whatever it
 *  observed) while its label says the DLL is not installed pins that absence in the loader, so a DLL added later never runs
 *  CUDA recon under the "not installed" label. */
inline bool pinsDefaultAbsence( const Decision &d, const Probe &probe )
{
    return d.managed && ( d.applyProfilingPreset || d.applyCudaBackendEnv ) && observedNotInstalled( probe );
}

/*! \brief r19 (adversary 6a14e44d:A6): the same for a GPU safe start. The preset's label says "CPU recon (profiling preset:
 *  GPU safe start)" while its CUDA rows are on; a clip open that lifts the safe start (another driver) let the loader start CUDA
 *  recon under that label. Recon is pinned off (llrpGpuPlaybackReconPinOff) until the session's own probe re-observes CUDA.
 *  PLAYBACK-BACKEND-SETTING-UI-1 r23 (adversary 25cc9c1e:A2): ANY observation short of usable that the absence pin does not
 *  cover, not only a safe start. An observation that failed with no refusal latch (the probe thread could not start, a create
 *  that found no device) labelled "CPU recon (profiling preset: ...)" with neither pin, and the preset's CUDA rows let a later
 *  preload create and run CUDA recon under that label. A CPU-recon label now always comes with one of the two pins. */
inline bool pinsReconOff( const Decision &d, const Probe &probe )
{
    return d.managed && ( d.applyProfilingPreset || d.applyCudaBackendEnv ) && probe.cuda != Probe::Cuda::Usable
        && !observedNotInstalled( probe );
}

/*! \brief The start-time decision, in this order:
 *  a. automation run: unmanaged, label "" (smoke / profile / autoplay unchanged). The preset keeps its base behaviour.
 *  b. profiling preset on: the preset is applied exactly as on the base; r10 (sol S4): effective CUDA and "CUDA (profiling
 *     preset)" only when the probe found CUDA usable, otherwise CPU with the reason (presetDecision).
 *     DEVIATION from the card's order (it had the flag / env branch first): on the base the preset was applied in every
 *     normal-GUI start, a --gpu-* flag or an external GPU env included, and its behaviour must stay byte-identical.
 *  c. a --gpu-* flag or an external GPU env: unmanaged, "Command line" / "Environment"; the setting is not applied.
 *  d. CPU: nothing applied.
 *  e. CUDA: usable gives the CUDA backend env; otherwise CPU with the reason (fellBack).
 *  f. Auto: usable gives the CUDA backend env; otherwise CPU.
 *  In d-f a decision that applies nothing clears GUI-marked backend values a parent process left (adversary A3 on
 *  e901c6bf: a CPU choice kept an inherited CUDA bundle); an unmarked value is a request and never reaches d-f. */
inline Decision resolve( Backend setting, const Probe &probe, const Overrides &o )
{
    Decision d;
    d.setting = setting;
    d.applyProfilingPreset = o.profilingPresetOn;
    if( o.automationRun )
    {
        d.reason = QStringLiteral( "automation run" );
        return d;
    }
    if( o.profilingPresetOn )
    {
        presetDecision( d, probe, QStringLiteral( "profiling preset on" ) );
        return d;
    }
    if( o.gpuFlagOnCommandLine || o.externalGpuEnv )
    {
        d.label = o.gpuFlagOnCommandLine ? QStringLiteral( "Command line" ) : QStringLiteral( "Environment" );
        d.reason = o.gpuFlagOnCommandLine ? QStringLiteral( "gpu flag on the command line" )
                                          : QStringLiteral( "gpu backend set in the environment" );
        return d;
    }
    d.managed = true;
    d.clearManagedBackendEnv = true;   // cleared again below when CUDA is applied
    const bool usable = probe.cuda == Probe::Cuda::Usable;
    if( setting == Backend::Cpu )
    {
        d.effective = Backend::Cpu;
        d.label = QStringLiteral( "CPU" );
        d.reason = QStringLiteral( "setting cpu" );
        return d;
    }
    if( setting == Backend::OpenGl )
    {
        if( probe.opengl == Probe::OpenGl::Usable && probe.cuda != Probe::Cuda::Suppressed )
        {
            d.effective = Backend::OpenGl;
            d.applyOpenGlBackendEnv = true;
            d.clearManagedBackendEnv = false;
            d.label = QStringLiteral( "OpenGL" );
            d.reason = QStringLiteral( "opengl usable" );
            return d;
        }
        d.effective = Backend::Cpu;
        d.fellBack = true;
        d.reason = probe.cuda == Probe::Cuda::Suppressed ? QStringLiteral( "GPU safe start" ) : openGlUnavailableReason( probe );
        d.label = QStringLiteral( "CPU (OpenGL unavailable: " ) + d.reason + QStringLiteral( ")" );
        return d;
    }
    if( usable )
    {
        d.effective = Backend::Cuda;
        d.applyCudaBackendEnv = true;
        d.clearManagedBackendEnv = false;
        d.label = setting == Backend::Cuda ? QStringLiteral( "CUDA" ) : QStringLiteral( "CUDA (Auto)" );
        d.reason = QStringLiteral( "cuda usable" );
        return d;
    }
    if( setting == Backend::Auto && autoCanFallbackToOpenGl( probe ) )
    {
        d.effective = Backend::OpenGl;
        d.applyOpenGlBackendEnv = true;
        d.clearManagedBackendEnv = false;
        d.label = QStringLiteral( "OpenGL (Auto)" );
        d.reason = QStringLiteral( "opengl usable" );
        return d;
    }
    d.effective = Backend::Cpu;
    d.reason = unavailableReason( probe );
    if( setting == Backend::Cuda )
    {
        d.fellBack = true;
        d.label = QStringLiteral( "CPU (CUDA unavailable: " ) + d.reason + QStringLiteral( ")" );
        return d;
    }
    if( probe.cuda == Probe::Cuda::Suppressed ) d.label = QStringLiteral( "CPU (Auto: GPU safe start)" );
    // r10 (sol S1, S3): a reason the probe knows exactly ("not installed", "probe timed out") is named; a failed load or
    // create, or no reason, keeps the device wording
    else if( d.reason == QLatin1String( kReasonLoadOrCreateFailed ) || probe.reason.trimmed().isEmpty() )
        d.label = QStringLiteral( "CPU (Auto: no usable CUDA device)" );
    else d.label = QStringLiteral( "CPU (Auto: " ) + d.reason + QStringLiteral( ")" );
    return d;
}

/*! \brief The label for now: a CUDA/OpenGL decision whose GPU is suppressed now reads CPU. lostThisSession is the breaker's own
 *  record (GpuDeviceLossBreaker::sessionLost); without one the suppression is a GPU safe start (adversary A5 on e901c6bf and
 *  pass-2 A2 on 10a55068: a launch-time copy went stale once the safe start was lifted mid-session). */
inline QString sessionLabel( const Decision &decision, bool cudaSuppressedNow, bool lostThisSession = true )
{
    if( decision.managed && decision.effective == Backend::Cuda && cudaSuppressedNow )
        return lostThisSession ? QStringLiteral( "CPU (CUDA lost this session)" ) : QStringLiteral( "CPU (GPU safe start)" );
    if( decision.managed && decision.effective == Backend::OpenGl && cudaSuppressedNow )
        return lostThisSession ? QStringLiteral( "CPU (OpenGL lost this session)" ) : QStringLiteral( "CPU (GPU safe start)" );
    return decision.label;
}

/*! \brief A row's text in the menu: what it would do on this machine, from this start's probe. */
inline QString menuText( const Row &row, Backend stored, const Decision &decision, const Probe &probe )
{
    const QString base = QString::fromLatin1( row.menuText );
    if( row.id == Backend::Auto )
    {
        if( probe.cuda == Probe::Cuda::Usable ) return base + QStringLiteral( " (CUDA)" );
        if( autoCanFallbackToOpenGl( probe ) ) return base + QStringLiteral( " (OpenGL)" );
        if( probe.cuda == Probe::Cuda::NotProbed ) return base + QStringLiteral( " (checked at next start)" );
        return base + QStringLiteral( " (CPU)" );
    }
    if( row.id == Backend::OpenGl )
    {
        if( stored == Backend::OpenGl
         && ( ( decision.setting == Backend::OpenGl && decision.fellBack )
           || probe.opengl == Probe::OpenGl::Unavailable
           || probe.opengl == Probe::OpenGl::Suppressed ) )
            return base + QStringLiteral( " (unavailable: CPU in use)" );
        return base;
    }
    if( row.needsCudaDevice )
    {
        // r10 (sol S1 on da7f8727): the release ships no backend DLL; say so whether or not the probe ran
        if( backendNotInstalled( probe ) ) return base + QStringLiteral( " (" ) + QLatin1String( kReasonNotInstalled ) + QStringLiteral( ")" );
        if( probe.cuda == Probe::Cuda::NotProbed ) return base + QStringLiteral( " (checked at next start)" );
        // the stored choice that fell back at this start, or one chosen during it on a machine the probe found no device on
        if( stored == row.id && ( ( decision.setting == row.id && decision.fellBack ) || probe.cuda != Probe::Cuda::Usable ) )
            return base + QStringLiteral( " (no usable device: CPU in use)" );
    }
    return base;
}

/*! \brief A CUDA row is enabled iff the probe said usable, the probe did not run, or it is the stored choice (a stale
 *  choice stays visible and selectable). Every other row is always enabled. r10 (sol S1): a CUDA row is disabled whenever the
 *  backend DLL is not installed, the stored choice included (it stays visible with its check mark and "(not installed)"). */
inline bool rowEnabled( const Row &row, Backend stored, const Probe &probe )
{
    if( !row.needsCudaDevice ) return true;
    if( backendNotInstalled( probe ) ) return false;
    return probe.cuda == Probe::Cuda::Usable || probe.cuda == Probe::Cuda::NotProbed || stored == row.id;
}

/*! \brief The variables CrashForensics::applyCudaPlaybackBackendEnvironment manages (each with a *_GUI_MANAGED marker). */
constexpr const char *kBackendEnvNames[] = {
    "MLVAPP_EXPERIMENTAL_GL_WINDOW_VIEWPORT",
    "MLVAPP_EXPERIMENTAL_GPU_PROCESSING",
    "MLVAPP_GPU_PLAYBACK_RECON",
    "MLVAPP_GPU_PLAYBACK_RECON_BACKEND",
    "MLVAPP_EXPERIMENTAL_GPU_PLAYBACK_RECON_TEXTURE_PRESENT",
    "MLVAPP_EXPERIMENTAL_GPU_AMAZE_DEBAYER",
    "MLVAPP_EXPERIMENTAL_GPU_AMAZE_TEXTURE_PRESENT",
};

/*! \brief Every GPU request main.cpp honours for the GL decisions (shouldPreferDesktopOpenGl / shouldShareOpenGlContexts): the
 *  backend rows plus the legacy widget viewport and the GPU bilinear debayer (adversary A4 on e901c6bf: Auto used to apply
 *  the CUDA bundle over a requested MLVAPP_EXPERIMENTAL_GL_VIEWPORT and swap the widget viewport for the GPU window). */
constexpr const char *kExternalGpuRequestEnvNames[] = {
    "MLVAPP_EXPERIMENTAL_GL_WINDOW_VIEWPORT",
    "MLVAPP_EXPERIMENTAL_GPU_PROCESSING",
    "MLVAPP_GPU_PLAYBACK_RECON",
    "MLVAPP_GPU_PLAYBACK_RECON_BACKEND",
    "MLVAPP_EXPERIMENTAL_GPU_PLAYBACK_RECON_TEXTURE_PRESENT",
    "MLVAPP_EXPERIMENTAL_GPU_AMAZE_DEBAYER",
    "MLVAPP_EXPERIMENTAL_GPU_AMAZE_TEXTURE_PRESENT",
    "MLVAPP_EXPERIMENTAL_GL_VIEWPORT",
    "MLVAPP_EXPERIMENTAL_GPU_DEBAYER",
};

inline QByteArray guiManagedMarker( const char *name )
{
    return QByteArray( name ) + QByteArrayLiteral( "_GUI_MANAGED" );
}

/*! \brief A *_GUI_MANAGED marker counts exactly as CrashForensics' unsetManagedEnv counts it (envFlagEnabled: non-empty after
 *  trimming and not 0 / false / off / no), so "managed" here and "removed" there never disagree (pass-2 A1 on 10a55068). */
inline bool guiManagedMarkerSet( const QByteArray &raw )
{
    const QByteArray value = raw.trimmed().toLower();
    return !value.isEmpty() && value != QByteArrayLiteral( "0" ) && value != QByteArrayLiteral( "false" )
        && value != QByteArrayLiteral( "off" ) && value != QByteArrayLiteral( "no" );
}

/*! \brief A variable a GUI apply sets with a *_GUI_MANAGED marker and CrashForensics::applyCudaPlaybackBackendEnvironment(false)
 *  removes: the backend rows and the legacy widget viewport. r8 (adversary A5 on 6242e41a): the GUI never marks
 *  MLVAPP_EXPERIMENTAL_GPU_DEBAYER, and the cleanup never removes it, so a marker beside it is no marker. */
inline bool guiManagesName( const char *name )
{
    for( const char *managed : kBackendEnvNames )
        if( std::strcmp( managed, name ) == 0 ) return true;
    return std::strcmp( name, "MLVAPP_EXPERIMENTAL_GL_VIEWPORT" ) == 0;
}

/*! \brief PLAYBACK-BACKEND-SETTING-UI-1 r18 (adversary 383db220:A4): a switch as llrawproc reads it (llrawproc.c
 *  llrawproc_env_truthy_value): set, non-empty and none of "0", "false", "FALSE", "False", exactly as written. */
inline bool llrawprocEnvTruthy( const QByteArray &raw )
{
    return !raw.isEmpty() && raw != QByteArrayLiteral( "0" ) && raw != QByteArrayLiteral( "false" )
        && raw != QByteArrayLiteral( "FALSE" ) && raw != QByteArrayLiteral( "False" );
}

/*! \brief The raw worker's own CUDA switch (llrawproc_gpu_export_enabled): with it on, the HQ Dual ISO frame path calls the CUDA
 *  recon backend and shows its result whatever the playback backend setting says. The GUI never sets it. */
constexpr const char *kRawWorkerGpuSwitchEnvName = "MLVAPP_GPU_EXPORT";

/*! \brief Any GPU request set to a non-empty value WITHOUT its *_GUI_MANAGED marker is the user's explicit request, and so is
 *  one the GUI never manages, marker or not (guiManagesName): a CPU start could not clear it. r18 (adversary 383db220:A4): so
 *  is the raw worker's MLVAPP_GPU_EXPORT switch when llrawproc reads it as on. A managed CPU start used to label the session
 *  "CPU" while that switch ran CUDA recon into every displayed HQ Dual ISO frame; the start is now unmanaged ("Environment"). */
inline bool externalGpuEnvPresent( const std::function<QByteArray( const char * )> &get )
{
    for( const char *name : kExternalGpuRequestEnvNames )
    {
        if( get( name ).isEmpty() ) continue;
        if( !guiManagesName( name ) || !guiManagedMarkerSet( get( guiManagedMarker( name ).constData() ) ) ) return true;
    }
    return llrawprocEnvTruthy( get( kRawWorkerGpuSwitchEnvName ) );
}

/*! \brief A GUI-marked backend value (or the marked legacy viewport) is present: something a GUI apply set, in this process or
 *  a parent's. CrashForensics::applyCudaPlaybackBackendEnvironment(false) removes exactly these. */
inline bool managedGpuEnvPresent( const std::function<QByteArray( const char * )> &get )
{
    for( const char *name : kBackendEnvNames )
        if( guiManagedMarkerSet( get( guiManagedMarker( name ).constData() ) ) ) return true;
    return guiManagedMarkerSet( get( "MLVAPP_EXPERIMENTAL_GL_VIEWPORT_GUI_MANAGED" ) );
}

/*! \brief Pure fail-closed eligibility gate for the hybrid CPU-decode + OpenGL display shader route.
 *  Rejects software OpenGL renderers (Microsoft Basic Render Driver, GDI Generic, llvmpipe, softpipe,
 *  SwiftShader, WARP), OpenGL Core Profile contexts (GLSL 110 + client vertex arrays require Compatibility
 *  or NoProfile), OpenGL contexts below 3.3, GPU-suppressed / device-loss sessions, and shader
 *  compile/link failures. */
inline const char *openGlDisplayShaderRefusalReason( int glMajorVersion,
                                                     int glMinorVersion,
                                                     bool isSoftwareRenderer,
                                                     bool gpuSuppressed,
                                                     bool displayShaderCompiled,
                                                     bool isCoreProfile = false )
{
    if( gpuSuppressed ) return "gpu_suppressed";
    if( isSoftwareRenderer ) return "software_renderer";
    if( isCoreProfile ) return "core_profile_unsupported";
    if( glMajorVersion < 3 || ( glMajorVersion == 3 && glMinorVersion < 3 ) ) return "opengl_below_3_3";
    if( !displayShaderCompiled ) return "shader_compile_failed";
    return "";
}

inline bool openGlDisplayShaderEligible( int glMajorVersion,
                                         int glMinorVersion,
                                         bool isSoftwareRenderer,
                                         bool gpuSuppressed,
                                         bool displayShaderCompiled,
                                         bool isCoreProfile = false )
{
    return openGlDisplayShaderRefusalReason(
        glMajorVersion, glMinorVersion, isSoftwareRenderer, gpuSuppressed, displayShaderCompiled, isCoreProfile )[0] == '\0';
}

/*! \brief Pure fail-closed eligibility gate for the OpenGL 4.3+ compute shader
 *  Dual-ISO + AMaZE zero-readback route. Rejects GPU-suppressed sessions,
 *  software OpenGL renderers, OpenGL Core Profile contexts, OpenGL contexts
 *  below 4.3, and compute shader compile/link failures. */
inline const char *openGlComputeReconRefusalReason( int glMajorVersion,
                                                    int glMinorVersion,
                                                    bool isSoftwareRenderer,
                                                    bool gpuSuppressed,
                                                    bool computeShaderCompiled,
                                                    bool isCoreProfile = false )
{
    if( gpuSuppressed ) return "gpu_suppressed";
    if( isSoftwareRenderer ) return "software_renderer";
    if( isCoreProfile ) return "core_profile_unsupported";
    if( glMajorVersion < 4 || ( glMajorVersion == 4 && glMinorVersion < 3 ) ) return "opengl_below_4_3";
    if( !computeShaderCompiled ) return "shader_compile_failed";
    return "";
}

inline bool openGlComputeReconEligible( int glMajorVersion,
                                        int glMinorVersion,
                                        bool isSoftwareRenderer,
                                        bool gpuSuppressed,
                                        bool computeShaderCompiled,
                                        bool isCoreProfile = false )
{
    return openGlComputeReconRefusalReason(
        glMajorVersion, glMinorVersion, isSoftwareRenderer, gpuSuppressed, computeShaderCompiled, isCoreProfile )[0] == '\0';
}

/*! \brief Pure gate for skipping CPU RGB16->RGB8 reference grading & software upscale on the playback-prep
 *  worker when GpuDisplayWindow's OpenGL display shader will process and present the RGB16 frame directly.
 *  \a openGlRgb16ShaderEligible MUST be snapshotted on the GUI thread when constructing the prep task
 *  (never read from GpuDisplayWindow on a worker thread). Fails closed whenever scopes, S6 pipeline capture,
 *  or frame-grab hooks need CPU RGB8 pixels, when an unsupported display-shader stage is active, or when the
 *  hybrid OpenGL display shader is not active/ready. */
inline bool canSkipCpuPrepForOpenGlRgb16Display( bool gpu16PreviewActive,
                                                 bool hasRgb16Source,
                                                 bool displayShaderCompatible,
                                                 bool openGlRgb16ShaderEligible,
                                                 bool scopesVisible,
                                                 bool captureOrGrabActive )
{
    return gpu16PreviewActive
        && hasRgb16Source
        && displayShaderCompatible
        && openGlRgb16ShaderEligible
        && !scopesVisible
        && !captureOrGrabActive;
}

/*! \brief Whether an exposed GpuDisplayWindow must fail closed and restore its replaced QGraphicsView.
 *  An unexposed window has not created its GL context yet and is NOT failed. Once exposed:
 *  - A missing/invalid GL context, a Core Profile context (stack client vertex arrays fail with
 *    GL_INVALID_OPERATION without a VAO), or a failed passthrough shader always restores the CPU view.
 *  - When hardware GL is required (hybrid OpenGL display sessions), a software renderer or OpenGL < 3.3
 *    also restores the CPU view so the session falls back cleanly to visible CPU QGraphicsView rendering. */
inline bool gpuWindowMustRestoreCpuView( bool exposed,
                                         bool contextValid,
                                         bool glInitialized,
                                         int glMajor,
                                         int glMinor,
                                         bool isSoftwareRenderer,
                                         bool passthroughProgramFailed,
                                         bool requireHardwareGl,
                                         bool isCoreProfile = false )
{
    if( !exposed ) return false;
    if( !contextValid ) return true;
    if( passthroughProgramFailed ) return true;
    if( glInitialized && isCoreProfile ) return true;
    if( glInitialized && requireHardwareGl )
    {
        if( isSoftwareRenderer ) return true;
        if( glMajor < 3 || ( glMajor == 3 && glMinor < 3 ) ) return true;
    }
    return false;
}

/*! \brief Target pixel dimensions for synchronous RGB16->RGB8 fallback when presenting onto the CPU QGraphicsView.
 *  Matches MainWindow's normal CPU display geometry (zoom-to-fit at DPR, or anamorphic de-squeeze to sceneWidth x sceneHeight,
 *  or native sourceWidth x sourceHeight when 1:1 unstretched). */
inline QSize cpuFallbackDisplayTargetSize( int sourceWidth,
                                           int sourceHeight,
                                           int sceneWidth,
                                           int sceneHeight,
                                           bool zoomFitEnabled,
                                           double devicePixelRatio,
                                           double stretchX,
                                           double stretchY )
{
    if( sourceWidth <= 0 || sourceHeight <= 0 ) return QSize();
    if( zoomFitEnabled && sceneWidth > 0 && sceneHeight > 0 )
    {
        const double dpr = devicePixelRatio > 0.0 ? devicePixelRatio : 1.0;
        return QSize( std::max( 1, static_cast<int>( sceneWidth * dpr ) ),
                      std::max( 1, static_cast<int>( sceneHeight * dpr ) ) );
    }
    if( ( stretchX != 1.0 || stretchY != 1.0 ) && sceneWidth > 0 && sceneHeight > 0 )
    {
        return QSize( sceneWidth, sceneHeight );
    }
    return QSize( sourceWidth, sourceHeight );
}

/*! \brief Whether an installed GpuDisplayWindow should temporarily yield back to the replaced QGraphicsView
 *  (GraphicsZoomView) so interactive Zoom 100% / wheel-zoom / pan works without altering the GL window's
 *  letterboxed fit quad. Never re-activates a window that permanently failed closed to CPU. */
inline bool gpuWindowShouldSuspendForZoom( bool zoomFitEnabled, bool permanentlyRestored )
{
    return !zoomFitEnabled && !permanentlyRestored;
}

} // namespace playback_backend

#endif // PLAYBACKBACKENDPOLICY_H
