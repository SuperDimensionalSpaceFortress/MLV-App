/*!
 * \file PlaybackBackend.cpp
 * \brief PLAYBACK-BACKEND-SETTING-UI-1: the app-only side of the Playback Backend setting (see PlaybackBackend.h).
 */

#include "PlaybackBackend.h"

#include "CrashForensics.h"
#include "DetachedThread.h"
#include "GpuCardIdentity.h"
#include "GpuDeviceLossBreaker.h"

#include <QByteArray>
#include <QDebug>
#include <QString>

#include <algorithm>
#include <atomic>
#include <chrono>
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
// r13 (adversary pass 22 A1): tests only, the install check in place of llrpGpuPlaybackReconBackendInstalled (a stuck file check)
std::atomic<int ( * )( void )> g_installedCheckForTesting{ nullptr };
// r14 (adversary pass 25 A1): tests only, run between the probe thread's start and its detach (a throw = a failed detach)
std::atomic<void ( * )( void )> g_beforeDetachForTesting{ nullptr };
// r22 (adversary a60c26df:A6): tests only, run once the preset change's pins hold their final value
std::atomic<void ( * )( void )> g_afterPresetPinsForTesting{ nullptr };
// Hybrid CPU-decode + OpenGL display: tests only, replaces the DXGI hardware-adapter check
std::atomic<Probe::OpenGl ( * )( QString *reason )> g_openGlProbeForTesting{ nullptr };
constexpr int kOpenGlProbeWaitMs = 2000;
void runAfterPresetPinsForTesting()
{
    if( void ( *hook )( void ) = g_afterPresetPinsForTesting.load() ) hook();
}
// r10 (sol S3): a probe that did not answer within the wait; latched for the session (resetProbeLatchForTesting only)
std::atomic<bool> g_probeTimedOut{ false };

struct ProbeRun
{
    std::mutex mutex;
    std::atomic<bool> finished{ false };   // r17 (f117acbd:A1): read with no lock; stored after the fields, outside the mutex
    // r18 (adversary 383db220:A1): no finish stamp. A time the worker stamped before its release store said nothing about when the
    // waiter could see the result; steady_poll::waitSteadyPolled alone decides "published by the deadline".
    steady_poll::PublishStamp published;   // r18 (adversary a3ad0e1d:A2): taken AFTER the release store of finished
    int installed = -1;
    int usable = 0;
    double ms = 0.0;
    bool lostInProbe = false;
};

/* What CUDA looks like now, for the start (applyAtStartup) and for the preset turned on mid-session (profilingPresetChanged).
 * runProbe false reads only whether the backend DLL is installed (a CPU start's menu). In this order, on this thread with no
 * I/O: a session whose probe timed out is not observed again; a suppressed session makes no CUDA call. Then, on a thread of
 * its own, the file check (r10 adversary A3 on 71e67f52: a metadata query on a slow share is I/O too) and, when installed,
 * the probe (DLL load, symbols, backend create, ABI check); this thread waits at most kProbeWaitMs (sol S3 on da7f8727: a
 * driver stuck in initialisation held the window's thread forever, before the window existed). Detached and shared: a probe
 * that never answers costs the wait. r10 fable B1: no DLL in the application directory is "not installed", nothing loaded. */
Probe observeCuda( bool runProbe )
{
    Probe probe;
    if( g_probeTimedOut.load() )
    {
        // r13 (adversary pass 22 A1 on 864085d3): a CPU start's menu read (runProbe false) that timed out latches the timeout
        // without wedging, because a file check holds no lock. The preset turned on later asks for CUDA here and sets the CUDA
        // flags; without the wedge the GUI prewarm then called the same stuck driver's recon create with no bound, under the
        // latched CPU label. Any CUDA request after a timeout wedges the session, so every create entry refuses.
        if( runProbe ) llrpGpuPlaybackReconSetWedged( 1 );
        probe.cuda = runProbe ? Probe::Cuda::Unavailable : Probe::Cuda::NotProbed;
        probe.reason = QLatin1String( kReasonProbeTimedOut );
        return probe;
    }
    if( runProbe && llrpGpuCudaSuppressed() )
    {
        // A GPU safe start (GpuDeviceLossBreaker::install, called before this) or a device loss: no CUDA call at all.
        probe.cuda = Probe::Cuda::Suppressed;
        probe.reason = QStringLiteral( "GPU safe start" );
        return probe;
    }

    // r19 (adversary 6a14e44d:A6, 4dd9315f:A1): the loader's pins stand while this observation runs (the probe thread alone
    // loads past them, by its probe deadline); the caller sets them again from what it answers, so no render worker loads a DLL
    // under the old label in between
    const int waitMs = g_probeWaitMsForTesting.load() > 0 ? g_probeWaitMsForTesting.load() : kProbeWaitMs;
    const std::chrono::steady_clock::time_point deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds( waitMs );
    const std::shared_ptr<ProbeRun> run = std::make_shared<ProbeRun>();
    std::thread * worker = nullptr;
    try
    {
        int ( *const installedCheck )( void ) = g_installedCheckForTesting.load();
        worker = new std::thread( [run, runProbe, installedCheck, deadline]() {
            // r18 (adversary 383db220:A6): no blocking stage starts at or after the shared deadline. Its result could only be
            // late, and a probe started then (metadata answered at 10002 ms of a 10000 ms wait, before the window's thread woke
            // and wedged the session at 10012 ms) loaded the DLL and created the backend after the wait had given up on it. A
            // worker that stops here publishes nothing, so the waiter reads a timeout. Read right before each stage.
            if( std::chrono::steady_clock::now() >= deadline ) return;
            const int installed = installedCheck ? installedCheck() : llrpGpuPlaybackReconBackendInstalled();
            int usable = 0;
            double ms = 0.0;
            bool lost = false;
            if( runProbe && installed != 0 )
            {
                if( std::chrono::steady_clock::now() >= deadline ) return;
                // PLAYBACK-BACKEND-STARTUP-LOSS-CLIP-KEY-1: a probe's own loss has no clip. r4 (adversary 02665260:A1): marked right
                // before the load and create, the first CUDA work on this thread, so a note older than the mark (an earlier clip
                // render's, kept by a backend replacement and drained by this probe) is not booked as the probe's.
                GpuDeviceLossBreaker::markThisThreadAsCudaProbe();
                // r18 (adversary a3ad0e1d:A1): the loader's own stages (the DLL load and the backend create, each behind a wedge
                // read) refuse on this thread once the deadline has come, before the window's thread wakes to wedge the session
                // r18 (6a14e44d:A1): the loader's clock is sampled BEFORE what is left is measured (a pause between the two can
                // only bring the loader's deadline earlier; the r18 setter sampled after, so a pause there moved it later)
                const long long probeClock = llrpGpuPlaybackReconProbeClockNow(); llrpGpuPlaybackReconSetProbeDeadlineForThisThread( probeClock, std::max<long long>( 0, std::chrono::duration_cast<std::chrono::microseconds>( deadline - std::chrono::steady_clock::now() ).count() ) );
                // Loads igpu_recon_cuda.dll, resolves its symbols, creates the backend and checks the ABI; 0 on any failure.
                // r2 (adversary A1, key3 H6 on d1312e56): it creates the backend the setting selects, by name, never one an
                // inherited GUI-marked MLVAPP_GPU_PLAYBACK_RECON_BACKEND or MLVAPP_GPU_RECON/EXPORT_BACKEND names. A usable
                // probe applies the bundle that pins this same name, so the playback route's later preload is a hit.
                usable = llrpGpuPlaybackReconProbeBackend( CrashForensics::kCudaPlaybackReconBackendName, &ms );
                // r10 adversary A8: the probe's own device loss suppressed CUDA (the breaker recorded it): name it
                lost = !usable && llrpGpuCudaSuppressed() != 0;
            }
            {
                std::lock_guard<std::mutex> lock( run->mutex );
                run->installed = installed;
                run->usable = usable;
                run->ms = ms;
                run->lostInProbe = lost;
            }
            // r17 (adversary f117acbd:A1): published after the mutex is let go, so the waiter's lock on a true flag never waits
            run->finished.store( true, std::memory_order_release );
            run->published.stampAfterPublishing();   // r18 (adversary a3ad0e1d:A2)
            // r11 (adversary A1 on 115f56f4): a probe that returns after the wait leaves the session wedged. It used to clear
            // the wedge, and a late create that succeeded then let the GPU route run CUDA under the latched CPU label.
            // r16 (pass 28 A1): the waiter polls finished on the steady clock; there is no condition to notify
        } );
    }
    catch( const std::system_error & )
    {
        probe.cuda = runProbe ? Probe::Cuda::Unavailable : Probe::Cuda::NotProbed;
        probe.reason = QStringLiteral( "probe thread not started" );
        return probe;
    }
    // r14 (adversary pass 25 A1 on 471437e3): a detach that throws no longer terminates the app; the started probe runs on and
    // is waited for below like a detached one, under the same deadline.
    (void)detachOrKeep( worker, g_beforeDetachForTesting.load() );
    // r16 (adversary pass 28 A1 on 62bcf2f0): a steady poll, never a wait_until that MinGW hands to the wall clock
    // r17 (adversary f117acbd:A1): the peek takes no lock. A worker paused inside its publication (9999 ms into a 10000 ms
    // probe) held run->mutex, and the peek, then the lock below, waited on it past the deadline. With no answer the lock is
    // never taken; with one it is free (finished is stored after the worker lets it go).
    const bool answered = steady_poll::waitSteadyPolled( [&run]() {
        return run->finished.load( std::memory_order_acquire );
    }, deadline ) || run->published.publishedBy( deadline );   // r18 (adversary a3ad0e1d:A2): seen late, released in time
    std::unique_lock<std::mutex> lock( run->mutex, std::defer_lock );
    if( answered ) lock.lock();
    // r10 adversary A4: a result published after the deadline is a timeout too, even when this thread sees it on waking.
    // r18 (adversary 383db220:A1): answered is false for it (seen after the deadline), whatever the worker stamped before.
    if( !answered )
    {
        g_probeTimedOut.store( true );
        // r10 adversary A1: a probe still running may hold the backend mutex for good; the window's thread stops waiting on it.
        // r11 (adversary A1 on 115f56f4): latched for the session, like the timeout itself, so the recon backend a late create
        // makes is never used under the CPU label. Only a CUDA probe can hold that mutex: a menu read (runProbe false) is a file
        // check, no load and no lock, so a slow one wedges nothing. r11 (adversary A1 on 73f48105): set for a result published
        // after the deadline too (finished by the time this thread wakes), whose backend is just as cached.
        if( runProbe ) llrpGpuPlaybackReconSetWedged( 1 );
        probe.cuda = runProbe ? Probe::Cuda::Unavailable : Probe::Cuda::NotProbed;
        probe.reason = QLatin1String( kReasonProbeTimedOut );
        probe.ms = waitMs;
        return probe;
    }
    probe.installed = run->installed;
    if( !runProbe ) return probe;
    if( run->installed == 0 )
    {
        probe.cuda = Probe::Cuda::Unavailable;
        probe.reason = QLatin1String( kReasonNotInstalled );
        return probe;
    }
    probe.ms = run->ms;
    probe.cuda = run->usable ? Probe::Cuda::Usable : Probe::Cuda::Unavailable;
    if( !run->usable ) probe.reason = QLatin1String( run->lostInProbe ? kReasonLostInProbe : kReasonLoadOrCreateFailed );
    return probe;
}

void observeOpenGl( Probe *probe )
{
    if( !probe ) return;
    if( llrpGpuCudaSuppressed() )
    {
        probe->opengl = Probe::OpenGl::Suppressed;
        probe->openglReason = QStringLiteral( "GPU safe start" );
        return;
    }
    if( Probe::OpenGl ( *const hook )( QString * ) = g_openGlProbeForTesting.load() )
    {
        QString reason;
        probe->opengl = hook( &reason );
        probe->openglReason = reason;
        return;
    }
    const GpuCardIdentity::HardwareGpuProbe hw = GpuCardIdentity::probeHardwareDisplayAdapter( kOpenGlProbeWaitMs );
    if( hw.hasHardwareAdapter )
    {
        probe->opengl = Probe::OpenGl::Usable;
        probe->openglReason.clear();
        return;
    }
    probe->opengl = Probe::OpenGl::Unavailable;
    if( !hw.unavailableReason.trimmed().isEmpty() )
        probe->openglReason = hw.unavailableReason.trimmed();
    else
        probe->openglReason = hw.complete ? QLatin1String( kReasonNoHardwareOpenGl ) : QLatin1String( kReasonProbeTimedOut );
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
    if( probeNeeded( setting, overrides ) ) probe = observeCuda( true );
    // r10 (sol S1): the menu says "not installed" also when nothing probed (a CPU setting): a file check, no load, bounded
    else if( !automationRun ) probe = observeCuda( false );
    if( openGlProbeNeeded( setting, overrides, probe ) ) observeOpenGl( &probe );

    Decision decision = resolve( setting, probe, overrides );
    // PLAYBACK-BACKEND-SETTING-UI-1 r19 (adversary 4dd9315f:A1): the preset applies the full CUDA environment whatever was
    // observed, so a start that read the DLL absent labelled "CPU recon (profiling preset: not installed)" while a DLL added
    // before the first clip was loaded by the playback route and ran CUDA recon under that label. The absence is pinned in the
    // loader BEFORE any CUDA row goes on; only the session's next observation (the preset accepted again) lifts it.
    llrpGpuPlaybackReconPinDefaultAbsence( pinsDefaultAbsence( decision, probe ) ? 1 : 0 );
    // r19 (adversary 6a14e44d:A6): and a "GPU safe start" label pins recon off, so a safe start lifted at clip open runs no
    // CUDA recon under it
    llrpGpuPlaybackReconPinOff( pinsReconOff( decision, probe ) ? 1 : 0 );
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
    else if( decision.applyOpenGlBackendEnv )
    {
        CrashForensics::applyOpenGlPlaybackBackendEnvironment(true);
        applied = "opengl";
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
    // r13 (adversary pass 24 A1 on 5d5683ca): a timeout already latched (a CPU start's menu read) wedges the session BEFORE
    // the preset's CUDA environment goes on. observeCuda below wedges it too, but only after the environment was applied, so
    // a render worker scheduled in between read MLVAPP_GPU_PLAYBACK_RECON and entered backend creation unwedged.
    if( presetOn && g_probeTimedOut.load() ) llrpGpuPlaybackReconSetWedged( 1 );
    Session &s = session();
    if( presetOn )
    {
        // r18 (adversary a3ad0e1d:A3): CUDA is observed BEFORE the preset's environment goes on, as applyAtStartup does. With
        // the environment on first, a playback-active HQ Dual ISO frame read MLVAPP_GPU_PLAYBACK_RECON, took the backend mutex
        // before the probe and entered a create stuck in the driver: the probe's timeout wedged later entries but could not free
        // that render worker, and the next settings change waited on it in the render-idle barrier with no bound. Now a probe
        // that times out has wedged the session before any render worker can see the preset's CUDA rows.
        // r10 (sol S4 on da7f8727): the label names what was observed. This start's probe answers when it ran and CUDA is not
        // suppressed since; otherwise CUDA is observed now (observeCuda: suppression, the timed-out latch and "not installed"
        // answer at once, and a probe waits at most kProbeWaitMs). It used to say CUDA with nothing probed.
        auto refreshCudaProbe = [&]()
        {
            const Probe refreshed = observeCuda( true );
            s.probe.cuda = refreshed.cuda;
            s.probe.installed = refreshed.installed;
            s.probe.reason = refreshed.reason;
            s.probe.ms = refreshed.ms;
        };
        if( s.probe.cuda != Probe::Cuda::Usable && s.probe.cuda != Probe::Cuda::Unavailable ) refreshCudaProbe();
        else if( llrpGpuCudaSuppressed() ) refreshCudaProbe();
        // r17 (adversary f117acbd:A7): "not installed" is a file check, and the DLL can be added during the session. The preset
        // reused the start's absence while the live loader could start CUDA recon from the new DLL under a "not installed"
        // label, so an absence is observed again (a bounded file check, then the probe when the DLL is there now).
        // r19 (adversary 6a14e44d:A7, a3ad0e1d:A4): ANY unavailable answer is observed again, not only "not installed". A
        // first file check that read the DLL while the loader's own read found it gone cached the miss under installed=1; the
        // restored DLL was then never re-checked, and the cached miss refused it. The install check re-opens that miss.
        else if( s.probe.cuda == Probe::Cuda::Unavailable ) refreshCudaProbe();
        // r19 (adversary 4dd9315f:A1): pinned from this observation BEFORE the preset's CUDA rows go on
        // r22 (adversary a60c26df:A6): but lifted only AFTER the label this observation earned is published. The lift used to
        // come first, so with the preset's rows already on a render worker passed the pin check and ran CUDA recon while the
        // session still read "not installed" or "GPU safe start". In between, a pin still held refuses CUDA under the new CUDA
        // label for a moment: CPU frames under a CUDA label, never CUDA frames under a CPU label.
        // r23 (adversary 25cc9c1e:A2 sibling): the pins come from the same predicates applyAtStartup uses, on the decision this
        // observation earns, so every CPU-recon label it publishes is pinned (it pinned only "not installed" and a safe start)
        Decision d;
        d.setting = s.start.setting;
        presetDecision( d, s.probe, QStringLiteral( "profiling preset turned on" ) );
        const int pinAbsence = pinsDefaultAbsence( d, s.probe ) ? 1 : 0;
        const int pinOff = pinsReconOff( d, s.probe ) ? 1 : 0;   // r19 (6a14e44d:A6), r23 (25cc9c1e:A2)
        if( pinAbsence ) llrpGpuPlaybackReconPinDefaultAbsence( 1 );
        if( pinOff ) llrpGpuPlaybackReconPinOff( 1 );
        CrashForensics::applyCudaPlaybackProfilingEnvironment( true );
        s.decision = d;
        llrpGpuPlaybackReconPinDefaultAbsence( pinAbsence );
        llrpGpuPlaybackReconPinOff( pinOff );
        runAfterPresetPinsForTesting();
        qInfo().noquote() << QStringLiteral( "playback_backend preset_changed on=1 applied=preset probe=%1 effective=%2" )
                                 .arg( QString::fromLatin1( probeToken( s.probe.cuda ) ) )
                                 .arg( QString::fromLatin1( token( d.effective ) ) );
        return;
    }
    CrashForensics::applyCudaPlaybackProfilingEnvironment( false );
    // r19 (adversary 4dd9315f:A1): the pin belongs to the preset's "not installed" label, which goes with the preset (a user's
    // own GPU request left in the environment is unmanaged and loads what it names)
    // r22 (adversary a60c26df:A6 sibling): lifted only AFTER the label that replaces the pinned one is published (see
    // liftPresetPins); the lift used to come first, so that request ran CUDA recon under "not installed" for a moment.
    const auto liftPresetPins = []()
    {
        llrpGpuPlaybackReconPinDefaultAbsence( 0 );
        llrpGpuPlaybackReconPinOff( 0 );   // r19 (6a14e44d:A6): the safe-start pin goes with the preset's label too
        runAfterPresetPinsForTesting();
    };
    if( s.start.applyCudaBackendEnv )
    {
        // the preset's removal took the shared backend rows with it: put back what this start's setting applied
        CrashForensics::applyCudaPlaybackBackendEnvironment( true );
        s.decision = s.start;
        liftPresetPins();
        qInfo().noquote() << QStringLiteral( "playback_backend preset_changed on=0 applied=backend" );
        return;
    }
    if( s.start.applyOpenGlBackendEnv )
    {
        CrashForensics::applyOpenGlPlaybackBackendEnvironment( true );
        s.decision = s.start;
        liftPresetPins();
        qInfo().noquote() << QStringLiteral( "playback_backend preset_changed on=0 applied=opengl" );
        return;
    }
    if( s.start.managed && s.start.fellBack && s.start.effective == Backend::Cpu
     && s.start.label.startsWith( QLatin1String( "CPU (OpenGL:" ) )
     && !externalGpuEnvPresent( []( const char *name ) { return qgetenv( name ); } ) )
    {
        s.decision = s.start;
        liftPresetPins();
        qInfo().noquote() << QStringLiteral( "playback_backend preset_changed on=0 applied=none" );
        return;
    }
    if( s.decision.applyProfilingPreset && s.decision.managed )
    {
        Decision d = s.decision;
        d.effective = Backend::Cpu;
        d.applyProfilingPreset = false;
        d.label = QStringLiteral( "CPU (profiling preset turned off)" );
        d.reason = QStringLiteral( "profiling preset turned off" );
        // r18 (adversary 383db220:A4 sibling): the user's own GPU request (MLVAPP_GPU_EXPORT on, an unmarked backend row) stays
        // after the preset's marked rows go, and the raw worker still runs CUDA recon under it: not a CPU label
        if( externalGpuEnvPresent( []( const char *name ) { return qgetenv( name ); } ) )
        {
            d.managed = false;
            d.label = QStringLiteral( "Environment" );
            d.reason = QStringLiteral( "profiling preset turned off; gpu backend set in the environment" );
        }
        s.decision = d;
    }
    liftPresetPins();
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

void noteOpenGlDisplayFallbackToCpu( const QString &reason )
{
    Session &s = session();
    const bool activeIsOpenGl = s.decision.managed && s.decision.effective == Backend::OpenGl;
    const bool startIsOpenGl = s.start.managed && ( s.start.effective == Backend::OpenGl || s.start.applyOpenGlBackendEnv );
    if( !activeIsOpenGl && !startIsOpenGl ) return;
    QString cleanReason = reason.trimmed();
    if( cleanReason.isEmpty() ) cleanReason = QStringLiteral( "OpenGL unavailable" );
    s.probe.opengl = Probe::OpenGl::Unavailable;
    s.probe.openglReason = cleanReason;
    auto applyFallback = [&]( Decision &d )
    {
        d.effective = Backend::Cpu;
        d.applyOpenGlBackendEnv = false;
        d.fellBack = true;
        d.label = QStringLiteral( "CPU (OpenGL: " ) + cleanReason + QStringLiteral( ")" );
        d.reason = QStringLiteral( "opengl display failed closed: " ) + cleanReason;
    };
    if( startIsOpenGl ) applyFallback( s.start );
    if( activeIsOpenGl ) applyFallback( s.decision );
    QString logReason = cleanReason;
    logReason.replace( QLatin1Char( '"' ), QLatin1Char( '\'' ) );
    logReason.replace( QLatin1Char( '\r' ), QLatin1Char( ' ' ) );
    logReason.replace( QLatin1Char( '\n' ), QLatin1Char( ' ' ) );
    qWarning().noquote() << QStringLiteral( "playback_backend opengl_fallback effective=cpu reason=\"" )
                         + logReason + QStringLiteral( "\"" );
}

// r11 (Grok G4 on ac39795e): llrawproc answers its UNKNOWN value at once while wedged (no wait on the backend mutex)
QString reconRetainedOutstandingText()
{
    const int count = llrpGpuPlaybackReconRetainedOutstandingCount();
    return count == LLRP_GPU_PLAYBACK_RECON_COUNT_UNKNOWN ? QStringLiteral( "unknown" ) : QString::number( count );
}

QString reconClipDimsBusyRefusalsText()
{
    const uint64_t refusals = llrpGpuPlaybackReconClipDimsChangeRefusals();
    return refusals == LLRP_GPU_PLAYBACK_RECON_REFUSALS_UNKNOWN ? QStringLiteral( "unknown" )
                                                                 : QString::number( static_cast<qulonglong>( refusals ) );
}

void setProbeWaitMsForTesting( int waitMs )
{
    g_probeWaitMsForTesting.store( waitMs > 0 ? waitMs : 0 );
}

void setInstalledCheckForTesting( int ( *check )( void ) )
{
    g_installedCheckForTesting.store( check );
}

void setBeforeDetachForTesting( void ( *hook )( void ) )
{
    g_beforeDetachForTesting.store( hook );
}

void setAfterPresetPinsForTesting( void ( *hook )( void ) )
{
    g_afterPresetPinsForTesting.store( hook );
}

void setOpenGlProbeForTesting( Probe::OpenGl ( *probe )( QString *reason ) )
{
    g_openGlProbeForTesting.store( probe );
}

void resetProbeLatchForTesting()
{
    g_probeTimedOut.store( false );
    llrpGpuPlaybackReconSetWedged( 0 );   // r11: the wedge is latched with it
}

} // namespace playback_backend
