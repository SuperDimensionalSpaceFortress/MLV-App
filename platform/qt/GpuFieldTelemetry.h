/*!
 * \file GpuFieldTelemetry.h
 * \brief Local-first GPU field telemetry (GPU-FIELD-TELEMETRY-1, owner spec r2
 *        Part 3): per-stage timings, every non-success CUDA return code with
 *        its call site, the GL identity and robustness reset status, and
 *        whether the System log holds nvlddmkm 153 / Display 4101 since app
 *        start. Written to <logs>/gpu-field-telemetry.jsonl (rotated at 1 MiB,
 *        3 kept) in CrashForensics::logsDirectoryPath().
 *
 * ON by default; MLVAPP_GPU_TELEMETRY=0|off|false|no removes all telemetry
 * work: install() installs no sink, no file is written, no thread starts.
 * Upload is not implemented ("upload":"none").
 *
 * Cost: no new CUDA call and no synchronisation anywhere. Stage times come from
 * the per-frame timings the backends already compute. One mutex plus a stats add
 * per backend call. Writes are never per frame: flush() runs at session end
 * (GUI thread, bounded), once after a fault (worker thread: waits 5 s, reads the
 * System log, writes; debounced to one per 10 s) and on noteClip (GUI, cold).
 * Never the NVIDIA management library or its CLI (either wakes a sleeping dGPU;
 * a console text census pins it): the GPU model is the CUDA describe string or
 * GL_RENDERER, the driver is parsed from GL_VERSION.
 *
 * GPU-DEVICE-LOSS-SELF-HEAL-1 consumes this seam: setFaultListener(),
 * isDeviceLossCode() and noteRecovery().
 */
#ifndef GPU_FIELD_TELEMETRY_H
#define GPU_FIELD_TELEMETRY_H

#include <QString>

#include <functional>

class QOpenGLContext;

namespace GpuFieldTelemetry {

/*! MLVAPP_GPU_TELEMETRY read once (a function-local static); unset = ON. */
bool enabled();

/*! Installs the llrawproc recon stage sink and the session-end flush. Call once
 *  at startup, not in batch mode. No-op when disabled or when the logs
 *  directory is unknown. */
void install();

/*! A successful backend stage call and its time in ms. */
void noteStage(const char * dll, const char * stage, double ms);

struct CudaFault
{
    const char * dll = nullptr;      /* "recon" | "amaze" */
    const char * stage = nullptr;    /* e.g. "recon:run", "amaze:r16_gl" */
    int rc = 0;                      /* backend return code */
    int cudaCode = 0;                /* 0 = none noted (validation failure) */
    const char * cudaName = nullptr; /* cudaGetErrorName, or NULL */
    const char * site = nullptr;     /* failing call site text, or NULL */
    /* Wall clock when the fault was noted, Unix epoch ms: the backend sinks pass
     * the DLL note's own utc_ms (a note can be drained much later). 0 = unknown:
     * noteFault then stamps the time it records it. The listener gets the value
     * written. */
    double utcMs = 0.0;
    /* r5: "primary" (NULL means primary), "secondary" (another code the same
     * failed call noted, e.g. its cleanup's) or "orphan" (noted by a call
     * nothing captured; stage "recon:uncaptured"). */
    const char * role = nullptr;
    unsigned long long dropped = 0;  /* notes the DLL queue dropped before this one */
};

/*! A failed backend stage call (rc != 0). Recorded at once, written by the
 *  after-fault flush; the fault listener (if any) is called on the caller's
 *  thread. */
void noteFault(const CudaFault & fault);

/*! 700, 702, 719 and the "unknown" rule (999). */
bool isDeviceLossCode(int cudaCode);

/*! GPU-DEVICE-LOSS-SELF-HEAL-1 subscribes here. Pass an empty function to
 *  unsubscribe. */
void setFaultListener(std::function<void(const CudaFault &)> listener);

/*! Reserved for GPU-DEVICE-LOSS-SELF-HEAL-1: writes one recovery line. */
void noteRecovery(const char * what, const char * outcome);

/*! The clip just opened. Only the basename's hash is kept (clip_hash). */
void noteClip(int width, int height, int bitsPerPixel, bool compressed,
              bool dualIsoGpu, const QString & basename);

/*! The GL identity, recorded once (the first call wins). */
void noteGlIdentity(const QString & renderer, const QString & vendor,
                    const QString & version, const QString & resetStrategy,
                    const QString & resetStatus);

/*! Reads the identity from `context`, which must be current (call it from
 *  initializeGL), and records it with noteGlIdentity. No context or format is
 *  changed: GL_RESET_NOTIFICATION_STRATEGY is read only on a context with
 *  GL_KHR_robustness or GL_ARB_robustness ("unsupported" otherwise), and
 *  glGetGraphicsResetStatus only when the strategy is lose-context. Creating a
 *  robust context is GPU-DEVICE-LOSS-SELF-HEAL-1's. Used by both GL present
 *  surfaces (GpuDisplayViewport and GpuDisplayWindow). */
void noteGlContext(QOpenGLContext * context);

/*! GPU-DEVICE-LOSS-SELF-HEAL-1: the recorded GL renderer and driver (sanitized;
 *  empty until noteGlIdentity ran). Read-only. PLAYBACK-BACKEND-STARTUP-LOSS-CLIP-KEY-1
 *  r8 (adversary b6832e0f:A3): takes no lock (a snapshot published once), so a
 *  device-loss capture on any thread never waits behind a flush. */
struct GlIdentity
{
    QString renderer;
    QString driver;
};
GlIdentity glIdentity();
/*! r8 test-only (adversary b6832e0f:A3): runs whileHeld with the telemetry state mutex held, as a flush's snapshot does. */
void withStateLockHeldForTesting(const std::function<void()> & whileHeld);

/*! Writes the session snapshot (stage lines, unwritten faults, ...). */
void flush(const char * reason);

/*! clip_hash: first 12 hex of SHA-256 of the file name alone (any directory
 *  part is dropped first). */
QString clipHash(const QString & basenameOrPath);

/*! Test-only: runs the real session end once (r6: its terminal drain of both
 *  backend DLLs, then the final flush), then re-arms it. */
void sessionEndForTesting();

/*! Test-only (POST-SESSION-LATE-FAULT-1): `hook` runs inside every flush after
 *  it took its snapshot and before it writes; nullptr removes it. */
void setAfterTakeForTesting(void (*hook)(const char * reason));

/*! Test-only (r7): the normal GUI close against a log in `logsDir`, with both
 *  backend sinks installed as install() installs them (it never reads
 *  enabled()): `beforeSessionEnd`, then aboutToQuit's session end, then
 *  `afterSessionEnd` (what ~MainWindow runs: the GPU views' destroyTexture and
 *  its GL resets), then the post routine ~QApplication runs, then
 *  `afterPostRoutine`, then the join of any exit write still running. Then it
 *  uninstalls and re-arms. Does nothing if install() already ran. */
void appCloseForTesting(const QString & logsDir, const std::function<void()> & beforeSessionEnd,
                        const std::function<void()> & afterSessionEnd,
                        const std::function<void()> & afterPostRoutine = std::function<void()>());

} // namespace GpuFieldTelemetry

#endif // GPU_FIELD_TELEMETRY_H
