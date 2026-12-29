/*!
 * \file PlaybackBackend.h
 * \brief PLAYBACK-BACKEND-SETTING-UI-1: applies the user's Playback Backend setting once, at app start (main.cpp, before the
 *        QApplication and the GL decisions). The policy is PlaybackBackendPolicy.h; this is the app-only side: the CUDA probe,
 *        the environment, the one log line and the session's decision for the menu and the info label.
 */

#ifndef PLAYBACKBACKEND_H
#define PLAYBACKBACKEND_H

#include "PlaybackBackendPolicy.h"
#include "CrashForensics.h"
#include "../../src/mlv/llrawproc/llrawproc.h"

namespace playback_backend
{

// A hardware display adapter alone only authorizes the display shader. Compute
// requires an explicit process-start override. Never read mutable session state
// on render workers, or carry an inherited GUI-managed override into playback.
inline bool openGlComputeRequested( const QByteArray &backend, bool guiManaged )
{
    return !guiManaged && backend.trimmed().compare(
        CrashForensics::kOpenGlPlaybackReconBackendName, Qt::CaseInsensitive ) == 0;
}

inline bool openGlComputeRequested()
{
    static const bool requested = openGlComputeRequested(
        qgetenv( "MLVAPP_GPU_PLAYBACK_RECON_BACKEND" ),
        guiManagedMarkerSet( qgetenv( "MLVAPP_GPU_PLAYBACK_RECON_BACKEND_GUI_MANAGED" ) ) );
    return requested;
}

class OpenGlReconScope
{
public:
    explicit OpenGlReconScope(bool admitted)
        : previous(llrpSetOpenGlReconRouteForCurrentThread(
              openGlComputeRequested() ? (admitted ? 1 : -1) : 0)) {}
    ~OpenGlReconScope() { llrpSetOpenGlReconRouteForCurrentThread(previous); }
    OpenGlReconScope(const OpenGlReconScope &) = delete;
    OpenGlReconScope &operator=(const OpenGlReconScope &) = delete;
private:
    int previous;
};

inline bool useOpenGlCompute( bool requested, bool supported, bool failed, bool suppressed )
{
    return requested && supported && !failed && !suppressed;
}


/*! \brief Reads the setting, the preset and the overrides; probes CUDA only when it can change the outcome (never when CUDA is
 *  suppressed: no CUDA call at all); applies the decided environment; logs one line. Called once, normal GUI starts only. */
void applyAtStartup( bool automationRun, bool gpuFlagOnCommandLine );

/*! \brief Performance Profiling accepted mid-session (the dialog persists the preset itself). On: the preset's full environment,
 *  as on the base. Off: the preset's environment is removed, then the backend rows THIS start's setting applied are restored
 *  (the two share their *_GUI_MANAGED markers; adversary A1 on e901c6bf). The session label follows what is now set. */
void profilingPresetChanged( bool presetOn );

/*! \brief This session's decision and probe (defaults when applyAtStartup never ran: smoke, profile, batch, trim). */
const Decision &sessionDecision();
const Probe &sessionProbe();

/*! \brief Called on the GUI thread if an active hybrid OpenGL display window fails closed back to the CPU QGraphicsView
 *  (e.g. Qt could not create a valid hardware OpenGL 3.3+ context). Updates the session decision and label to reflect CPU fallback. */
void noteOpenGlDisplayFallbackToCpu( const QString &reason );

/*! \brief r10 (sol S3 on da7f8727): how long the window's thread waits for the CUDA probe, which runs on its own thread. A probe
 *  that has not answered by then (a driver stuck in initialisation) reads Unavailable, "probe timed out", for the rest of the
 *  session, and the start goes on with CPU; nothing probes CUDA from the window's thread again in this session. 10 s: five
 *  times the 2 s bound of the DXGI card read the start already waits on, and well above a cold CUDA initialisation (the
 *  probe's own probe_ms), so only a stuck driver reaches it; the next start probes again. */
constexpr int kProbeWaitMs = 10000;

/*! \brief r11 (Grok G4 on ac39795e): the recon backend's two counts the playback session summary prints at every Stop
 *  (finishPlaybackSmokeTelemetry, on the window's thread), as log text: the number, or "unknown" when the session is wedged
 *  (a probe that timed out may still hold the backend mutex; the reads then answer at once and never wait on it). */
QString reconRetainedOutstandingText();
QString reconClipDimsBusyRefusalsText();

/*! \brief Tests only: the wait in place of kProbeWaitMs (0 restores it), and the session latch cleared. */
void setProbeWaitMsForTesting( int waitMs );
void resetProbeLatchForTesting();
/*! \brief Tests only (r13, adversary pass 22 A1): the DLL install check the probe thread runs, in place of
 *  llrpGpuPlaybackReconBackendInstalled (nullptr restores it), so a test can stall a CPU start's menu read. */
void setInstalledCheckForTesting( int ( *check )( void ) );
/*! \brief Tests only (r14, adversary pass 25 A1): run between the probe thread's start and its detach (nullptr clears it); a
 *  std::system_error it throws stands for a failed detach, which must neither terminate the app nor lose the probe's answer. */
void setBeforeDetachForTesting( void ( *hook )( void ) );
/*! \brief Tests only (r22, adversary a60c26df:A6): run by profilingPresetChanged once the loader's two pins hold their final
 *  value for this change (nullptr clears it), so a test reads the pins and the session label a render worker would see then. */
void setAfterPresetPinsForTesting( void ( *hook )( void ) );
/*! \brief Tests only: replaces the start-time hardware OpenGL adapter check (nullptr restores GpuCardIdentity::probeHardwareDisplayAdapter). */
void setOpenGlProbeForTesting( Probe::OpenGl ( *probe )( QString *reason ) );

} // namespace playback_backend

#endif // PLAYBACKBACKEND_H
