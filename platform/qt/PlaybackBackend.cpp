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
    Decision decision;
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
            // The same DLL and backend name the playback route uses, so its later preload is a hit.
            double ms = 0.0;
            const int usable = llrpGpuPlaybackReconPreloadBackend( &ms );
            probe.ms = ms;
            probe.cuda = usable ? Probe::Cuda::Usable : Probe::Cuda::Unavailable;
            if( !usable ) probe.reason = QStringLiteral( "backend load or create failed" );
        }
    }

    const Decision decision = resolve( setting, probe, overrides );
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

const Decision &sessionDecision()
{
    return session().decision;
}

const Probe &sessionProbe()
{
    return session().probe;
}

} // namespace playback_backend
