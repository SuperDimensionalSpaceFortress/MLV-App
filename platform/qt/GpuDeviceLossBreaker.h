/*!
 * \file GpuDeviceLossBreaker.h
 * \brief GPU device-loss self-healing (GPU-DEVICE-LOSS-SELF-HEAL-1, owner spec
 *        r2 Part 4): detect, suppress CUDA, move playback to the CPU route,
 *        tell the user without interrupting, and persist a per-machine
 *        safe-start flag after repeated losses. The pure rules live in
 *        GpuDeviceLossBreakerCore.h.
 *
 * Detection: faults reach the breaker ONLY through GpuFieldTelemetry's fault
 * listener (noteFault). A device-loss code (700, 702, 719, 999) sets
 * llrpSetGpuCudaSuppressed(1) at once, on the faulting thread, so no CUDA call
 * is made on any thread after it; the rest (settings, notice, refresh) runs on
 * the GUI thread through one queued invoke. No CUDA reset, sync or new CUDA
 * API is ever called here: in-process recreate is GPU-DEVICE-LOSS-INPROCESS-
 * RECREATE-1, the GL context reset GPU-GL-ROBUST-CONTEXT-1.
 *
 * Persisted (automation_settings::openAppSettings): GpuDeviceLoss/RecentLosses
 * and, once two losses hit the same profile within 10 minutes,
 * GpuDeviceLoss/SafeStartEnabled plus the GL renderer, driver, clip profile and
 * UTC it was set on. A flagged launch starts with CUDA suppressed. The flag
 * clears on a GPU or driver change (seen at the start by GpuCardIdentity, which
 * needs no GL surface, and at clip open from the GL surface when there is one),
 * when the user turns the CUDA playback preset on, or with
 * MLVAPP_GPU_SAFE_START=clear (case-insensitive, surrounding whitespace
 * ignored). An identity that is blank or is not an NVIDIA card's is unknown: it
 * is never a change, and the first known one is recorded with the flag kept.
 *
 * MLVAPP_GPU_FAULT_INJECT=<code>@<n> (700|702|719|999) notes one injected
 * fault after the n-th successful "recon:run" / "amaze:*" stage, once per
 * process, through GpuFieldTelemetry::noteFault (venue proof only).
 *
 * With MLVAPP_GPU_TELEMETRY=0 the breaker is inert: install() does nothing, no
 * fault reaches it and a persisted flag is neither read nor cleared
 * (follow-up GPU-DEVICE-LOSS-TELEMETRY-OFF-1).
 */
#ifndef GPU_DEVICE_LOSS_BREAKER_H
#define GPU_DEVICE_LOSS_BREAKER_H

#include "GpuDeviceLossBreakerCore.h"
#include "GpuFieldTelemetry.h"

#include <QString>

#include <functional>
#include <vector>

namespace GpuDeviceLossBreaker {

/*! GUI launches only (never batch or trim). Call right after
 *  GpuFieldTelemetry::install() and before the CUDA preset is applied. */
void install();

/*! The fault listener. Any thread, possibly under a backend lock: atomics and
 *  one queued invoke, plus, for a loss that is not booked against the startup
 *  key, one read of the GL identity under the telemetry mutex
 *  (PLAYBACK-BACKEND-STARTUP-LOSS-CLIP-KEY-1: the loss carries the GL identity
 *  and clip known when it was captured). recordFault took and released that same
 *  mutex on this thread just before calling the listener, so the read adds no
 *  new lock order. A loss that arrives before the QCoreApplication exists (the
 *  startup probe, PLAYBACK-BACKEND-SETTING-UI-1) is kept pending until
 *  deliverPendingSessionLoss(). */
void onFault(const GpuFieldTelemetry::CudaFault & fault);

/*! PLAYBACK-BACKEND-STARTUP-LOSS-CLIP-KEY-1: called on every CUDA probe thread
 *  right before the probe's load and create (PlaybackBackend observeCuda); it
 *  records the wall-clock time. A device loss delivered on this thread is booked
 *  against the startup key (a probe processes no clip) only when its note is not
 *  older than that time (r4, adversary 02665260:A1): an older note the probe
 *  drained keeps the clip key and the capture. */
void markThisThreadAsCudaProbe();

/*! PLAYBACK-BACKEND-SETTING-UI-1 r4 (adversary A1 on d68fe402): main() calls this
 *  right after the application object is constructed. A session loss onFault saw
 *  before the app existed is queued to the GUI thread now (notice, RecentLosses,
 *  safe-start flag), exactly once; with nothing pending it does nothing. */
void deliverPendingSessionLoss();

/*! GPU-LOSS-EMIT-BEFORE-UNLOCK-1: the llrawproc device-loss classifier install()
 *  registers (llrpSetGpuDeviceLossClassifier). Called under the backend mutex:
 *  pure, no lock, no Qt. 1 for a device-loss code, else 0. */
int classifyDeviceLossCodeForBackend(int cudaCode);

/*! GUI thread: the clip just opened. Its profile is the clip half of the key of a
 *  loss captured after it on a thread that is not a CUDA probe thread. */
void noteClipOpened(int width, int height, int bitsPerPixel, bool compressed);

/*! GUI thread: the user turned the CUDA playback preset on. */
void userReenableGpu();

/*! GUI thread. Registering a sink shows a queued startup notice at once. An
 *  empty text means the notice was withdrawn. */
void setNoticeSink(std::function<void(const QString &)> sink);
void setRefreshCallback(std::function<void()> callback);

/*! The notice on display ("" when none). */
QString currentNotice();

/*! This launch started on the CPU route because of the persisted flag. */
bool startedSafe();
/* PLAYBACK-BACKEND-SETTING-UI-1: this process recorded a device loss (onFault). A suppression without one is a safe start. */
bool sessionLost();

/*! MLVAPP_GPU_FAULT_INJECT, read once (function-local static). */
bool faultInjectArmed();
void noteRunStageForInjection(const char * stage);

/*! Test-only: forget the session loss, lift suppression, drop the sinks, the
 *  backend classifier and the clip profile. */
void resetForTesting();

/*! Test-only: install() whatever MLVAPP_GPU_TELEMETRY says, with these in place of
 *  the card read and the GL identity (an empty glIdentity = the real one). */
void installForTesting(std::function<std::vector<GpuDeviceLossBreakerCore::GpuIdentity>()> cardReader,
                       std::function<GpuFieldTelemetry::GlIdentity()> glIdentity);

/*! Test-only, r20 (adversary a3ad0e1d:A7): the same with a card read that carries its completion (CardRead::complete). */
void installWithCardInventoryForTesting(std::function<GpuDeviceLossBreakerCore::CardRead()> cardReader,
                                        std::function<GpuFieldTelemetry::GlIdentity()> glIdentity);

/*! Test-only: onFault and deliverPendingSessionLoss read the application as
 *  absent (a startup before main() constructs it). */
void setApplicationAbsentForTesting(bool absent);

/*! Test-only, PLAYBACK-BACKEND-R5-A1-CARRY-1 (adversary 37b4ee7a:A1): runs in the session-loss handler between its first clock
 *  reading and its opening of the settings store (another instance storing a loss, or the clock stepping, while the handler
 *  runs). Cleared by resetForTesting. */
void setBeforeRecentReadForTesting(std::function<void()> hook);

/*! Test-only, r4 (sol r3c H1): runs at the end of the session-loss handler's read of the stored losses, after every row is read
 *  and before the handler's second clock reading (the clock moving while the store is read). Cleared by resetForTesting. */
void setEndOfRecentReadForTesting(std::function<void()> hook);

/*! Test-only (adversary 4ba63ef8:A1, A7): the session-loss handler's wall clock, in UTC ms; empty = the real one. Cleared by
 *  resetForTesting. */
void setClockForTesting(std::function<long long()> clock);

} // namespace GpuDeviceLossBreaker

#endif // GPU_DEVICE_LOSS_BREAKER_H
