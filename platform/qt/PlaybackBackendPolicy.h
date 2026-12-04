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
#include <QString>
#include <QVariant>

#include <cstring>
#include <functional>

namespace playback_backend
{

enum class Backend { Auto = 0, Cuda, Cpu };

/*! \brief One selectable backend. The table below is the ONLY list of backends: no other code may enumerate them.
 *  OpenGL is one more row here ({OpenGl, "opengl", "OpenGL", false}) plus one capability field in Probe. */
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

/*! \brief A stored value: missing (invalid) reads Auto, not stale; a string parses; any other type (an int written by some
 *  other build, a bool, a list) reads Auto with *stale. */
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

/*! \brief What the start-time CUDA probe (llrpGpuPlaybackReconProbeBackend, by name; r2) found. */
struct Probe
{
    enum class Cuda { NotProbed, Usable, Unavailable, Suppressed } cuda = Cuda::NotProbed;
    QString reason;           // why Unavailable ("backend load or create failed")
    double ms = 0.0;
};

/*! \brief What outranks the setting at this start. */
struct Overrides
{
    bool automationRun = false;          // --profile-playback, --gui-smoke-playback, MLVAPP_AUTOPLAY_SECONDS
    bool gpuFlagOnCommandLine = false;   // a --gpu-* flag (main.cpp hasGpuRelatedFlag)
    bool externalGpuEnv = false;         // a GPU backend variable the user set (externalGpuEnvPresent)
    bool profilingPresetOn = false;      // Performance Profiling > "Scoped CUDA playback profiling preset"
};

/*! \brief The probe (a CUDA DLL load and backend create) runs only when its answer can change what is applied. */
inline bool probeNeeded( Backend setting, const Overrides &o )
{
    if( o.automationRun || o.gpuFlagOnCommandLine || o.externalGpuEnv || o.profilingPresetOn ) return false;
    return setting != Backend::Cpu;
}

struct Decision
{
    Backend setting = Backend::Auto;
    Backend effective = Backend::Auto;   // meaningful only when managed (an unmanaged start keeps Auto: not decided here)
    bool managed = false;                // the app decided the backend at this start
    bool applyCudaBackendEnv = false;    // CrashForensics::applyCudaPlaybackBackendEnvironment(true)
    bool applyProfilingPreset = false;   // CrashForensics::applyCudaPlaybackProfilingEnvironment(true) (the base behaviour)
    bool fellBack = false;               // CUDA was chosen and is not usable: CPU in use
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

/*! \brief The start-time decision, in this order:
 *  a. automation run: unmanaged, label "" (smoke / profile / autoplay unchanged). The preset keeps its base behaviour.
 *  b. profiling preset on: the preset is applied exactly as on the base (effective CUDA, "CUDA (profiling preset)").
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
        d.managed = true;
        d.effective = Backend::Cuda;
        d.label = QStringLiteral( "CUDA (profiling preset)" );
        d.reason = QStringLiteral( "profiling preset on" );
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
    if( usable )
    {
        d.effective = Backend::Cuda;
        d.applyCudaBackendEnv = true;
        d.clearManagedBackendEnv = false;
        d.label = setting == Backend::Cuda ? QStringLiteral( "CUDA" ) : QStringLiteral( "CUDA (Auto)" );
        d.reason = QStringLiteral( "cuda usable" );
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
    d.label = probe.cuda == Probe::Cuda::Suppressed ? QStringLiteral( "CPU (Auto: GPU safe start)" )
                                                    : QStringLiteral( "CPU (Auto: no usable CUDA device)" );
    return d;
}

/*! \brief The label for now: a CUDA decision whose CUDA is suppressed now reads CPU. lostThisSession is the breaker's own
 *  record (GpuDeviceLossBreaker::sessionLost); without one the suppression is a GPU safe start (adversary A5 on e901c6bf and
 *  pass-2 A2 on 10a55068: a launch-time copy went stale once the safe start was lifted mid-session). */
inline QString sessionLabel( const Decision &decision, bool cudaSuppressedNow, bool lostThisSession = true )
{
    if( decision.managed && decision.effective == Backend::Cuda && cudaSuppressedNow )
        return lostThisSession ? QStringLiteral( "CPU (CUDA lost this session)" ) : QStringLiteral( "CPU (GPU safe start)" );
    return decision.label;
}

/*! \brief A row's text in the menu: what it would do on this machine, from this start's probe. */
inline QString menuText( const Row &row, Backend stored, const Decision &decision, const Probe &probe )
{
    const QString base = QString::fromLatin1( row.menuText );
    if( row.id == Backend::Auto )
    {
        if( probe.cuda == Probe::Cuda::NotProbed ) return base + QStringLiteral( " (checked at next start)" );
        return base + ( probe.cuda == Probe::Cuda::Usable ? QStringLiteral( " (CUDA)" ) : QStringLiteral( " (CPU)" ) );
    }
    if( row.needsCudaDevice )
    {
        if( probe.cuda == Probe::Cuda::NotProbed ) return base + QStringLiteral( " (checked at next start)" );
        // the stored choice that fell back at this start, or one chosen during it on a machine the probe found no device on
        if( stored == row.id && ( ( decision.setting == row.id && decision.fellBack ) || probe.cuda != Probe::Cuda::Usable ) )
            return base + QStringLiteral( " (no usable device: CPU in use)" );
    }
    return base;
}

/*! \brief A CUDA row is enabled iff the probe said usable, the probe did not run, or it is the stored choice (a stale
 *  choice stays visible and selectable). Every other row is always enabled. */
inline bool rowEnabled( const Row &row, Backend stored, const Probe &probe )
{
    if( !row.needsCudaDevice ) return true;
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

/*! \brief Any GPU request set to a non-empty value WITHOUT its *_GUI_MANAGED marker is the user's explicit request, and so is
 *  one the GUI never manages, marker or not (guiManagesName): a CPU start could not clear it. */
inline bool externalGpuEnvPresent( const std::function<QByteArray( const char * )> &get )
{
    for( const char *name : kExternalGpuRequestEnvNames )
    {
        if( get( name ).isEmpty() ) continue;
        if( !guiManagesName( name ) || !guiManagedMarkerSet( get( guiManagedMarker( name ).constData() ) ) ) return true;
    }
    return false;
}

/*! \brief A GUI-marked backend value (or the marked legacy viewport) is present: something a GUI apply set, in this process or
 *  a parent's. CrashForensics::applyCudaPlaybackBackendEnvironment(false) removes exactly these. */
inline bool managedGpuEnvPresent( const std::function<QByteArray( const char * )> &get )
{
    for( const char *name : kBackendEnvNames )
        if( guiManagedMarkerSet( get( guiManagedMarker( name ).constData() ) ) ) return true;
    return guiManagedMarkerSet( get( "MLVAPP_EXPERIMENTAL_GL_VIEWPORT_GUI_MANAGED" ) );
}

} // namespace playback_backend

#endif // PLAYBACKBACKENDPOLICY_H
