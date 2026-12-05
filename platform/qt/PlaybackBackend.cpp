/*!
 * \file PlaybackBackend.cpp
 * \brief PLAYBACK-BACKEND-SETTING-UI-1: the app-only side of the Playback Backend setting (see PlaybackBackend.h).
 */

#include "PlaybackBackend.h"

#include "CrashForensics.h"

#include <QByteArray>
#include <QDebug>
#include <QString>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <system_error>
#include <thread>

#include "../../src/mlv/llrawproc/llrawproc.h"

namespace playback_backend
{

namespace
{

std::atomic<int> g_probeWaitMsForTesting{ 0 };
// r10 (sol S3): a probe that did not answer within the wait; latched for the session (resetProbeLatchForTesting only)
std::atomic<bool> g_probeTimedOut{ false };

struct ProbeRun
{
    std::mutex mutex;
    std::condition_variable done;
    bool finished = false;
    int usable = 0;
    double ms = 0.0;
};

/* What CUDA looks like now, for the start (applyAtStartup) and for the preset turned on mid-session (profilingPresetChanged).
 * In this order: a suppressed session makes no CUDA call; a probe that timed out earlier in the session is not repeated;
 * r10 (fable B1 on da7f8727): no backend DLL in the application directory is "not installed", with nothing loaded, no
 * search and no wait; otherwise the probe (DLL load, symbols, backend create, ABI check) runs on its own thread and this
 * thread waits at most kProbeWaitMs (sol S3: a driver stuck in initialisation held the window's thread forever, before the
 * window existed). Detached and shared, as GpuCardIdentity::readNvidiaCards: a probe that never answers costs the wait. */
Probe observeCuda()
{
    Probe probe;
    probe.installed = llrpGpuPlaybackReconBackendInstalled();
    if( llrpGpuCudaSuppressed() )
    {
        // A GPU safe start (GpuDeviceLossBreaker::install, called before this) or a device loss: no CUDA call at all.
        probe.cuda = Probe::Cuda::Suppressed;
        probe.reason = QStringLiteral( "GPU safe start" );
        return probe;
    }
    if( g_probeTimedOut.load() )
    {
        probe.cuda = Probe::Cuda::Unavailable;
        probe.reason = QLatin1String( kReasonProbeTimedOut );
        return probe;
    }
    if( probe.installed == 0 )
    {
        probe.cuda = Probe::Cuda::Unavailable;
        probe.reason = QLatin1String( kReasonNotInstalled );
        return probe;
    }

    const int waitMs = g_probeWaitMsForTesting.load() > 0 ? g_probeWaitMsForTesting.load() : kProbeWaitMs;
    const std::shared_ptr<ProbeRun> run = std::make_shared<ProbeRun>();
    try
    {
        std::thread( [run]() {
            // Loads igpu_recon_cuda.dll, resolves its symbols, creates the backend and checks the ABI; 0 on any failure.
            // r2 (adversary A1, key3 H6 on d1312e56): it creates the backend the setting selects, by name, never one an
            // inherited GUI-marked MLVAPP_GPU_PLAYBACK_RECON_BACKEND or MLVAPP_GPU_RECON/EXPORT_BACKEND names. A usable
            // probe applies the bundle that pins this same name, so the playback route's later preload is a hit.
            double ms = 0.0;
            const int usable = llrpGpuPlaybackReconProbeBackend( CrashForensics::kCudaPlaybackReconBackendName, &ms );
            std::lock_guard<std::mutex> lock( run->mutex );
            run->usable = usable;
            run->ms = ms;
            run->finished = true;
            run->done.notify_all();
        } ).detach();
    }
    catch( const std::system_error & )
    {
        probe.cuda = Probe::Cuda::Unavailable;
        probe.reason = QStringLiteral( "probe thread not started" );
        return probe;
    }
    std::unique_lock<std::mutex> lock( run->mutex );
    if( !run->done.wait_for( lock, std::chrono::milliseconds( waitMs ), [&run]() { return run->finished; } ) )
    {
        g_probeTimedOut.store( true );
        probe.cuda = Probe::Cuda::Unavailable;
        probe.reason = QLatin1String( kReasonProbeTimedOut );
        probe.ms = waitMs;
        return probe;
    }
    probe.ms = run->ms;
    probe.cuda = run->usable ? Probe::Cuda::Usable : Probe::Cuda::Unavailable;
    if( !run->usable ) probe.reason = QLatin1String( kReasonLoadOrCreateFailed );
    return probe;
}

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
    if( probeNeeded( setting, overrides ) ) probe = observeCuda();
    // r10 (sol S1): the menu says "not installed" also when nothing probed (a CPU setting): a file check, no load
    else if( !automationRun ) probe.installed = llrpGpuPlaybackReconBackendInstalled();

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
        // r10 (sol S4 on da7f8727): the label names what was observed. This start's probe answers when it ran and CUDA is not
        // suppressed since; otherwise CUDA is observed now (observeCuda: suppression, the timed-out latch and "not installed"
        // answer at once, and a probe waits at most kProbeWaitMs). It used to say CUDA with nothing probed.
        if( s.probe.cuda != Probe::Cuda::Usable && s.probe.cuda != Probe::Cuda::Unavailable ) s.probe = observeCuda();
        else if( llrpGpuCudaSuppressed() ) s.probe = observeCuda();
        Decision d;
        d.setting = s.start.setting;
        presetDecision( d, s.probe, QStringLiteral( "profiling preset turned on" ) );
        s.decision = d;
        qInfo().noquote() << QStringLiteral( "playback_backend preset_changed on=1 applied=preset probe=%1 effective=%2" )
                                 .arg( QString::fromLatin1( probeToken( s.probe.cuda ) ) )
                                 .arg( QString::fromLatin1( token( d.effective ) ) );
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

void setProbeWaitMsForTesting( int waitMs )
{
    g_probeWaitMsForTesting.store( waitMs > 0 ? waitMs : 0 );
}

void resetProbeLatchForTesting()
{
    g_probeTimedOut.store( false );
}

} // namespace playback_backend
