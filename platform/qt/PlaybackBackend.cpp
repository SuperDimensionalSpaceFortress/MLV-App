/*!
 * \file PlaybackBackend.cpp
 * \brief PLAYBACK-BACKEND-SETTING-UI-1: the app-only side of the Playback Backend setting (see PlaybackBackend.h).
 */

#include "PlaybackBackend.h"

#include "CrashForensics.h"

#include <QByteArray>
#include <QDebug>
#include <QString>

#include "../../src/mlv/llrawproc/llrawproc.h"

namespace playback_backend
{

namespace
{

struct Session
{
    Decision start;      // what applyAtStartup decided (the preset dialog restores its backend rows)
    Decision decision;   // what is in force now (the label and the menu)
    Probe probe;
};

Session &session()
{
    static Session s;
    return s;
}

const char *probeToken( Probe::Cuda cuda )
{
    switch( cuda )
    {
    case Probe::Cuda::Usable: return "usable";
    case Probe::Cuda::Unavailable: return "unavailable";
    case Probe::Cuda::Suppressed: return "suppressed";
    case Probe::Cuda::NotProbed: break;
    }
    return "notprobed";
}

} // namespace

void applyAtStartup( bool automationRun, bool gpuFlagOnCommandLine )
{
    bool stale = false;
    const Backend setting = readSetting( &stale );

    Overrides overrides;
    overrides.automationRun = automationRun;
    overrides.gpuFlagOnCommandLine = gpuFlagOnCommandLine;
    overrides.externalGpuEnv = externalGpuEnvPresent( []( const char *name ) { return qgetenv( name ); } );
    overrides.profilingPresetOn = CrashForensics::cudaPlaybackProfilingSettingsEnabled();

    Probe probe;
    if( probeNeeded( setting, overrides ) )
    {
        // A GPU safe start (GpuDeviceLossBreaker::install, called before this) or a device loss: no CUDA call at all.
        if( llrpGpuCudaSuppressed() )
        {
            probe.cuda = Probe::Cuda::Suppressed;
            probe.reason = QStringLiteral( "GPU safe start" );
        }
        else
        {
            // Loads igpu_recon_cuda.dll, resolves its symbols, creates the backend and checks the ABI; 0 on any failure.
            // r2 (adversary A1, key3 H6 on d1312e56): it creates the backend the setting selects, by name, never one an
            // inherited GUI-marked MLVAPP_GPU_PLAYBACK_RECON_BACKEND or MLVAPP_GPU_RECON/EXPORT_BACKEND names. A usable
            // probe applies the bundle that pins this same name, so the playback route's later preload is a hit.
            double ms = 0.0;
            const int usable = llrpGpuPlaybackReconProbeBackend( CrashForensics::kCudaPlaybackReconBackendName, &ms );
            probe.ms = ms;
            probe.cuda = usable ? Probe::Cuda::Usable : Probe::Cuda::Unavailable;
            if( !usable ) probe.reason = QStringLiteral( "backend load or create failed" );
        }
    }

    Decision decision = resolve( setting, probe, overrides );
    const char *applied = "none";
    if( decision.applyProfilingPreset )
    {
        CrashForensics::applyCudaPlaybackProfilingEnvironment(true);
        applied = "preset";
    }
    else if( decision.applyCudaBackendEnv )
    {
        CrashForensics::applyCudaPlaybackBackendEnvironment(true);
        applied = "backend";
    }
    else if( decision.clearManagedBackendEnv && managedGpuEnvPresent( []( const char *name ) { return qgetenv( name ); } ) )
    {
        // adversary A3 (e901c6bf): GUI-marked CUDA values a parent process left would keep the GPU route on under a CPU
        // decision. Only marked values go; the user's own (unmarked) values made this start unmanaged long before here.
        CrashForensics::applyCudaPlaybackBackendEnvironment(false);
        applied = "cleared";
    }

    session().start = decision;
    session().decision = decision;
    session().probe = probe;

    QString reason = decision.reason;
    reason.replace( QLatin1Char( '"' ), QLatin1Char( '\'' ) );
    reason.replace( QLatin1Char( '\r' ), QLatin1Char( ' ' ) );
    reason.replace( QLatin1Char( '\n' ), QLatin1Char( ' ' ) );
    qInfo().noquote() << QStringLiteral( "playback_backend setting=%1 stale=%2 probe=%3 probe_ms=%4 effective=%5 applied=%6" )
                             .arg( QString::fromLatin1( token( setting ) ) )
                             .arg( stale ? 1 : 0 )
                             .arg( QString::fromLatin1( probeToken( probe.cuda ) ) )
                             .arg( probe.ms, 0, 'f', 3 )
                             .arg( decision.managed ? QString::fromLatin1( token( decision.effective ) )
                                                    : QStringLiteral( "unmanaged" ) )
                             .arg( QString::fromLatin1( applied ) )
                         + QStringLiteral( " reason=\"" ) + reason + QStringLiteral( "\"" );
}

void profilingPresetChanged( bool presetOn )
{
    CrashForensics::applyCudaPlaybackProfilingEnvironment( presetOn );
    Session &s = session();
    if( presetOn )
    {
        Decision d;
        d.setting = s.start.setting;
        d.effective = Backend::Cuda;
        d.managed = true;
        d.applyProfilingPreset = true;
        d.label = QStringLiteral( "CUDA (profiling preset)" );
        d.reason = QStringLiteral( "profiling preset turned on" );
        s.decision = d;
        qInfo().noquote() << QStringLiteral( "playback_backend preset_changed on=1 applied=preset" );
        return;
    }
    if( s.start.applyCudaBackendEnv )
    {
        // the preset's removal took the shared backend rows with it: put back what this start's setting applied
        CrashForensics::applyCudaPlaybackBackendEnvironment( true );
        s.decision = s.start;
        qInfo().noquote() << QStringLiteral( "playback_backend preset_changed on=0 applied=backend" );
        return;
    }
    if( s.decision.applyProfilingPreset && s.decision.managed )
    {
        Decision d = s.decision;
        d.effective = Backend::Cpu;
        d.applyProfilingPreset = false;
        d.label = QStringLiteral( "CPU (profiling preset turned off)" );
        d.reason = QStringLiteral( "profiling preset turned off" );
        s.decision = d;
    }
    qInfo().noquote() << QStringLiteral( "playback_backend preset_changed on=0 applied=none" );
}

const Decision &sessionDecision()
{
    return session().decision;
}

const Probe &sessionProbe()
{
    return session().probe;
}

} // namespace playback_backend
