/*
 * Copyright (C) 2017 bouncyball
 *
 * This program is free software; you can redistribute it and/or
 * modify it under the terms of the GNU General Public License
 * as published by the Free Software Foundation; either version 2
 * of the License, or (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program; if not, write to the
 * Free Software Foundation, Inc.,
 * 51 Franklin Street, Fifth Floor,
 * Boston, MA  02110-1301, USA.
 */

#ifndef _llrawproc_h
#define _llrawproc_h

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "llrawproc_object.h"
#include "../mlv_object.h"

#ifdef __cplusplus
extern "C" {
#endif

llrawprocObject_t * initLLRawProcObject();
void freeLLRawProcObject(mlvObject_t * video);

/* all low level raw processing takes place here.
 * LJ92-PREFETCH-SHARED-VIDF-HEADER-RACE-1: source_frame is the frame raw_image_buff was decoded from (for a held frame the
 * frame it holds, not the one asked for). Focus and bad pixels are sensor places, so they need that frame's crop offset.
 * Product code calls the ...ForFrame entry points. The names without it do not say which frame they correct: they use the
 * offset of the last header read, which is right only when nothing else read a frame since. */
#define LLRP_SOURCE_FRAME_UNKNOWN UINT64_MAX
void applyLLRawProcObjectForFrame(mlvObject_t * video, uint16_t * raw_image_buff, size_t raw_image_size, uint64_t source_frame);
void applyLLRawProcObjectWorkerForFrame(mlvObject_t * video,
                                        uint16_t * raw_image_buff,
                                        size_t raw_image_size,
                                        llrawprocWorkerState_t * worker,
                                        int stop_before_dual_iso,
                                        uint64_t source_frame);
void applyLLRawProcObjectWorkerIsolatedAnalysisForFrame(mlvObject_t * video,
                                                        uint16_t * raw_image_buff,
                                                        size_t raw_image_size,
                                                        llrawprocWorkerState_t * worker,
                                                        int stop_before_dual_iso,
                                                        uint64_t source_frame);
void applyLLRawProcObjectWorkerIsolatedAnalysisWithChromaSmoothForFrame(mlvObject_t * video,
                                                                        uint16_t * raw_image_buff,
                                                                        size_t raw_image_size,
                                                                        llrawprocWorkerState_t * worker,
                                                                        int stop_before_dual_iso,
                                                                        int chroma_smooth_method,
                                                                        uint64_t source_frame);
void applyLLRawProcObject(mlvObject_t * video, uint16_t * raw_image_buff, size_t raw_image_size);
void llrpInitWorkerState(llrawprocWorkerState_t * worker);
void llrpFreeWorkerState(llrawprocWorkerState_t * worker);
void applyLLRawProcObjectWorker(mlvObject_t * video,
                                uint16_t * raw_image_buff,
                                size_t raw_image_size,
                                llrawprocWorkerState_t * worker,
                                int stop_before_dual_iso);
void applyLLRawProcObjectWorkerIsolatedAnalysis(mlvObject_t * video,
                                                uint16_t * raw_image_buff,
                                                size_t raw_image_size,
                                                llrawprocWorkerState_t * worker,
                                                int stop_before_dual_iso);
void applyLLRawProcObjectWorkerIsolatedAnalysisWithChromaSmooth(mlvObject_t * video,
                                                                uint16_t * raw_image_buff,
                                                                size_t raw_image_size,
                                                                llrawprocWorkerState_t * worker,
                                                                int stop_before_dual_iso,
                                                                int chroma_smooth_method);
/* While enabled on the calling thread, an ISOLATED analysis render (the IsolatedAnalysis entry points above) reads the shared
 * object but never writes it: focus/bad pixel map preparation, their versions and status, the force-search reset and
 * the vertical-stripe one-shot all land in a private per-thread shadow. Off by default; only measure-only analysis
 * (the Look Assist window-lit verification) turns it on. Returns the previous value. */
int llrpSetIsolatedAnalysisSharedStateReadOnlyForCurrentThread(int enabled);
/* Tells this thread that the frame being processed is a DNG export frame. Dual ISO AMaZE runs on the GPU only while it
 * is on. dng.c turns it on around its applyLLRawProcObject call and puts the old value back; playback, preview and
 * rendered export never set it. Off by default. Returns the previous value. */
int llrpSetDngExportForCurrentThread(int enabled);
/* The output levels (dng bit depth / black / white) of the last llrawproc run on the calling thread that completed for
 * `video`, live or isolated: the levels its frame is at, which a display render syncs the processing object to. Returns
 * 0 when no run completed for `video` since the last reset on this thread (e.g. the frame came from a cache). */
void llrpResetLastOutputLevelsForCurrentThread(void);
/* Actual subtraction on this thread's latest decode. Reset together with output levels. */
int llrpDarkFrameAppliedForCurrentThread(const mlvObject_t * video);
int llrpLastOutputLevelsForCurrentThread(const mlvObject_t * video, int * bit_depth, int * black_level, int * white_level);
void llrpSetGpuPlaybackReconAllowedForCurrentThread(int enabled);
void llrpSetGpuPlaybackReconTexturePresentPreferredForCurrentThread(int enabled);
void llrpSetGpuPlaybackReconTexturePrepareOnlyForCurrentThread(int enabled);
/* Thread-scoped OpenGL routing for Qt's prepare-only path. Negative means
 * explicitly selected but unavailable, zero leaves native CUDA policy alone.
 * The setter returns the previous value for nested planning scopes. */
int llrpSetOpenGlReconRouteForCurrentThread(int route);
int llrpOpenGlReconRouteForCurrentThread(void);
int llrpResetGpuPlaybackReconRunForTesting(void);
int llrpGpuPlaybackReconLastRunAttemptedForTesting(void);
int llrpGpuPlaybackReconLastRunRcForTesting(void);
int llrpGpuPlaybackReconLastUsedForTesting(void);
void llrpSetGpuPlaybackReconLastUsedForTesting(int used);
int llrpGpuPlaybackReconLastStateValidForTesting(void);
int llrpGpuPlaybackReconLastPrepareOnlyForTesting(void);

#define LLRP_GPU_PLAYBACK_RECON_RAW2EV_COUNT (1u << 20)
#define LLRP_GPU_PLAYBACK_RECON_EV2RAW_COUNT (24u * 65536u)
#define LLRP_GPU_PLAYBACK_RECON_RANDN05_COUNT 1024u
#define LLRP_GPU_PLAYBACK_RECON_RC_UNSUPPORTED_STATE 3
/* PLAYBACK-CUDA-HONOUR-SCALE-1: the run needed a clip of different dimensions
 * while retained device outputs were still outstanding; set_clip would have
 * freed them under a presenter, so it was refused. */
#define LLRP_GPU_PLAYBACK_RECON_RC_CLIP_DIMS_BUSY 7
/* PLAYBACK-CUDA-HONOUR-SCALE-1 r2: a reduced-dims run on a recon DLL without
 * igpu_recon_set_reduced_iso_notch, refused so a meshy frame is never shown. */
#define LLRP_GPU_PLAYBACK_RECON_RC_NO_REDUCED_ISO_NOTCH 8
/* GPU-DEVICE-LOSS-SELF-HEAL-1: refused without any CUDA call because CUDA is
 * suppressed process-wide after a device loss (llrpSetGpuCudaSuppressed). */
#define LLRP_GPU_PLAYBACK_RECON_RC_CUDA_SUPPRESSED (-20)
#define LLRP_GPU_RETAINED_OUTSTANDING_MAX 32

typedef struct
{
    int valid;
    int width;
    int height;
    int black_level;
    int white_level;
    int white_darkened;
    int black_delta;
    double ev_correction;
    double dark_noise;
    int interp_method;
    int use_alias_map;
    int use_fullres;
    int chroma_smooth_method;
    int playback_preview_scale_factor;
    int is_bright[4];
    const int * raw2ev;
    const int * ev2raw;
    const double * mix_curve;
    const double * fullres_curve;
    const float * randn05;
    int apply_dither;
    /* CUDA-REDUCED-RECON-FALLBACK-TEX-NR-1: 1 when this prepared state is for a
     * reduced-scale (x2/x4) GPU recon that requires the backend's reduced
     * ISO-period notch kernel. Carried with the state so direct device and GL
     * texture runs apply the notch identically to retained-device runs. */
    int reduced_iso_notch;
    /* Zero-based identity of the frame this state was prepared for. The async-H2D
     * preupload gate in llrawproc_gpu_recon_run_backend() keys on this value
     * to decide whether a previously host-staged upload matches the frame
     * about to be reconstructed. It MUST be supplied explicitly by whichever
     * side builds this struct (RenderFrameThread.cpp / MainWindow.cpp) --
     * it used to travel as an ambient MLV_THREAD_LOCAL armed on the render
     * worker thread and read on the GL presentation thread, which never
     * bridged the two and left async H2D permanently disarmed. See
     * .claude-state/project-memory/async-h2d-frameid-crosses-a-subsystem-boundary-20260905.md. */
    uint64_t frame_id;
    /* DUALISO-CONFIGURE-CACHE-1 (sol r6 B3): a stamp that changes whenever the CONTENTS behind raw2ev, ev2raw,
     * mix_curve or fullres_curve are rewritten. The backend skips a LUT upload only when pointers, levels and this
     * stamp all match; a writer that rewrites a table in place MUST give the state a new stamp. 0 = the builder
     * keeps no stamp (its tables are immutable while referenced), so only the pointers distinguish them. */
    uint64_t lut_generation;
} llrpGpuPlaybackReconState_t;

typedef struct
{
    int available;
    int accepted;
    int used;
    int exact_match;
    int submitted_while_prior_run_active;
    int ready_before_run;
    double host_staging_ms;
    double upload_ms;
    double upload_wait_ms;
} llrpGpuPlaybackReconPreuploadStatus_t;

/* Render-worker-thread-only: the preupload status of whichever recon call
 * applyLLRawProcObjectWorker() itself just made on THIS thread (retained-
 * device or synchronous-CPU16 playback path). Same-thread producer and
 * consumer -- see the comment on the backing TLS in llrawproc.c. */
int llrpGpuPlaybackReconLastPreuploadStatusForTesting(
    llrpGpuPlaybackReconPreuploadStatus_t * status);

typedef struct
{
    int available;
    double upload_ms;
    double kernel_ms;
    double interop_ms;
    double total_ms;
    double wall_ms;
    double host_gap_ms;
    double context_ms;
    double setup_ms;
    double recon_wall_ms;
    double amaze_wall_ms;
    double post_ms;
    /* Populated from the SAME run_backend() invocation that filled the
     * timing fields above -- an explicit OUT param, not the old ambient
     * thread-local, so it is safe to read from any thread that owns this
     * timing_out pointer. */
    llrpGpuPlaybackReconPreuploadStatus_t preupload;
} llrpGpuPlaybackReconTiming_t;

/* The CUDA slot API reserves zero for an unavailable token. Both producer and
 * consumer translate the public zero-based frame identity at this boundary.
 * UINT64_MAX cannot be represented without aliasing zero: use synchronous work. */
static inline uint64_t llrpGpuPlaybackReconFrameToken(uint64_t frame_id)
{
    return frame_id == UINT64_MAX ? 0 : frame_id + 1u;
}

/* Shared compare-and-reject: MainWindow calls this with the frame identity a
 * prepared llrpGpuPlaybackReconState_t was built for and the frame actually
 * being presented. A mismatch means the prepared state does not provably
 * belong to this frame, so this returns the UINT64_MAX "not armed" sentinel
 * (llrpGpuPlaybackReconFrameToken() maps it to token 0) instead of the
 * prepared frame_id -- both llrawproc_gpu_recon_run_backend()'s token gate
 * and GpuDisplayViewport/Window's retained-device-buffer gate key off the
 * same sentinel, so this one function is the single source of the decision
 * both of them act on. Pulled out to a pure, header-only function (rather
 * than left inline in MainWindow.cpp) specifically so it is unit-testable
 * without a GUI harness. */
static inline uint64_t llrpGpuPlaybackReconFrameIdAfterCompareAndReject(
    uint64_t prepared_frame_id, uint64_t display_frame_id)
{
    return prepared_frame_id == display_frame_id ? prepared_frame_id : UINT64_MAX;
}

/* Shared by both display adapters (GpuDisplayViewport.cpp, GpuDisplayWindow.cpp),
 * at both the public entry point and the internal submit function that backs
 * it, so there is exactly one implementation of "is this retained device
 * buffer usable for this frame" for all of them to key off. Previously each
 * of those call sites reimplemented this boolean inline, which let sol's
 * pre-review #2 hardening finding stand: a regression in any one copy had no
 * automated test, because the tests/gui directory (the only harness that can
 * instantiate a real adapter) is an excluded path for this card, and the pure-function
 * compare-and-reject tests never invoked an adapter. Pulling this out here
 * makes it directly unit-testable without a GUI harness, the same reasoning
 * that pulled llrpGpuPlaybackReconFrameIdAfterCompareAndReject() out above --
 * a mismatched frame's compare-and-reject leaves frame_id at the UINT64_MAX
 * "not armed" sentinel, which llrpGpuPlaybackReconFrameToken() maps to token
 * 0, and that must disqualify the retained-buffer shortcut exactly as it
 * disqualifies the run_backend() token gate. */
static inline int llrpGpuPlaybackReconRetainedDeviceBufferValid(
    const uint16_t * retained_device_bayer16,
    int retained_device_width,
    int retained_device_height,
    int expected_width,
    int expected_height,
    int validation_probe_texture,
    uint64_t state_frame_id)
{
    return retained_device_bayer16 != NULL
        && retained_device_width == expected_width
        && retained_device_height == expected_height
        && !validation_probe_texture
        && llrpGpuPlaybackReconFrameToken( state_frame_id ) != 0;
}

/* Shared by both display adapters. Preupload status belongs to the recon run,
 * including when its scalar timer is unavailable. A retained-device handoff
 * without a recon call supplies a zero-initialized recon timing here. */
static inline llrpGpuPlaybackReconTiming_t llrpGpuPlaybackReconCombineTiming(
    const llrpGpuPlaybackReconTiming_t * recon,
    int debayer_available, double upload_ms, double kernel_ms,
    double interop_ms, double total_ms)
{
    llrpGpuPlaybackReconTiming_t combined;
    memset(&combined, 0, sizeof(combined));
    combined.preupload = recon->preupload;
    combined.available = recon->available || debayer_available;
    combined.upload_ms = (recon->available ? recon->upload_ms : 0.0)
        + (debayer_available ? upload_ms : 0.0);
    combined.kernel_ms = (recon->available ? recon->kernel_ms : 0.0)
        + (debayer_available ? kernel_ms : 0.0);
    combined.interop_ms = (recon->available ? recon->interop_ms : 0.0)
        + (debayer_available ? interop_ms : 0.0);
    combined.total_ms = (recon->available ? recon->total_ms : 0.0)
        + (debayer_available ? total_ms : 0.0);
    return combined;
}

typedef struct
{
    int valid;
    const uint16_t * device_bayer16;
    int width;
    int height;
    uint64_t token;
} llrpGpuPlaybackRetainedDeviceBayer16_t;

typedef struct
{
    int available;
    int attempted;
    int unavailable;
    char requested_backend[128];
    char requested_path[1024];
    char resolved_path[1024];
    char description[1024];
} llrpGpuPlaybackReconBackendInfo_t;

int llrpGpuPlaybackReconGetLastPreparedState(llrpGpuPlaybackReconState_t * state);
size_t llrpGpuPlaybackReconGetLastInputBayer16(uint16_t * output,
                                               size_t output_words);
int llrpGpuPlaybackReconGetBackendInfo(llrpGpuPlaybackReconBackendInfo_t * info);
/* As above, waiting at most wait_ms for the backend lock; 0 if it ran out. */
int llrpGpuPlaybackReconGetBackendInfoWithin(llrpGpuPlaybackReconBackendInfo_t * info, int wait_ms);
/* PLAYBACK-STARTUP-WAIT-S1-FIRST-PRESENT-SETUP-1 Row B: load and create the playback recon backend now (while
 * paused) instead of on the first Play frame's render thread. Exactly the mutex-guarded loader the playback runs
 * use, with the same prefer_playback_dll=1, so the first run neither releases nor reloads it. Never configures a
 * clip or LUTs and never runs. 1 when the backend is available; load_ms (may be NULL) receives the call's wall
 * time. Always 0 in a build without the GPU recon loader. */
int llrpGpuPlaybackReconPreloadBackend(double * load_ms);
/* PLAYBACK-BACKEND-SETTING-UI-1 r2: as llrpGpuPlaybackReconPreloadBackend, but creates the backend NAMED here instead of
 * the one the environment names (the startup probe passes the name the applied bundle pins). 0 for a NULL or empty
 * name, and always 0 in a build without the GPU recon loader. */
int llrpGpuPlaybackReconProbeBackend(const char * backend_name, double * load_ms);
/* PLAYBACK-BACKEND-SETTING-UI-1 r10 (fable B1 on da7f8727): is the playback backend DLL installed? Without an
 * MLVAPP_GPU_PLAYBACK_RECON_DLL / _RECON_DLL / _EXPORT_DLL path, the loader takes igpu_recon_cuda.dll ONLY from the
 * application directory (never the working directory or PATH). 1: that file is there (or a test seam stands in for
 * the DLL, or r11: it cannot be ruled out, e.g. access denied); 0: it is observed absent, and the loader will load nothing;
 * -1: unknown until a load is tried: an explicit DLL path is set (the user's own choice), or r11 (adversary A5) the
 * application-directory path cannot be formed (the loader then loads nothing). A file check only: no load, no lock.
 * Always 0 in a build without the GPU recon loader. */
int llrpGpuPlaybackReconBackendInstalled(void);
/* PLAYBACK-BACKEND-SETTING-UI-1 r19 (adversary 4dd9315f:A1): PlaybackBackend pins the default DLL's absence while the session's
 * label says "not installed" and the CUDA environment is on anyway (the profiling preset applies it whatever was observed).
 * While pinned, the loader refuses the default application-directory DLL (one added since, or one still cached), so the route
 * stays the CPU recon the label names. r24 (adversary d7d4c8d1:A2): it refuses every other DLL key too (an explicit
 * MLVAPP_GPU_EXPORT_DLL the raw worker's export lookup takes, or a playback DLL path set after the label). Only the session's own probe (the one thread with a probe deadline,
 * llrpGpuPlaybackReconSetProbeDeadlineForThisThread) loads past the pin, and the session sets the pin again from that probe's
 * answer, so no other thread loads a DLL between the check and the new label. */
void llrpGpuPlaybackReconPinDefaultAbsence(int pinned);
int llrpGpuPlaybackReconDefaultAbsencePinned(void);
/* r19 (adversary 6a14e44d:A6): PlaybackBackend pins recon OFF while the session's label says "CPU recon (profiling preset:
 * GPU safe start)" and the preset's CUDA environment is on. A clip open can lift the safe start (GpuDeviceLossBreaker), and
 * the loader then started CUDA recon from any DLL under that label. While pinned the loader refuses every recon DLL except on
 * the session's own probe thread; the session lifts it from that probe's answer (the preset accepted again), or when the preset
 * is turned off. */
void llrpGpuPlaybackReconPinOff(int pinned);
int llrpGpuPlaybackReconPinnedOff(void);
/* r10 (adversary A1 on 71e67f52): a startup probe that timed out may hold the backend mutex for good. While wedged, the info
 * read only takes the mutex if it is free, and the availability checks, the preload and the GL reset answer "no backend" at
 * once instead of waiting. PlaybackBackend sets it on a probe timeout; r11 (adversary A1 on 115f56f4): it stays set for the
 * session, a late return included, so a backend a late create makes is never used under the session's CPU label.
 * r11 (Grok G4 on ac39795e): EVERY blocking acquisition of the backend mutex outside the test seams checks it first: the
 * recon run, the copy to GL, the retained release, the outstanding count, the size-change refusals and the notch read too
 * (tools/repo_hygiene/test_gpu_recon_backend_mutex_wedge_census.py lists them and fails on a new unguarded one). */
void llrpGpuPlaybackReconSetWedged(int wedged);
int llrpGpuPlaybackReconWedged(void);
/* PLAYBACK-BACKEND-SETTING-UI-1 r18 (adversary a3ad0e1d:A1): a bounded probe's worker hands its shared deadline to the loader
 * (what is left of it, in microseconds, measured AFTER sampled_qpc = llrpGpuPlaybackReconProbeClockNow(), so a pause between
 * the two can only bring the deadline earlier; none left means it has come; r18 6a14e44d:A1). On this thread only, llrpGpuPlaybackReconWedged() then answers 1 once the
 * deadline has come, so every wedge read before a loader stage (the DLL load, the backend create) refuses a stage the waiter has
 * already given up on, before the window's thread has woken to set the session's wedge. */
void llrpGpuPlaybackReconSetProbeDeadlineForThisThread(long long sampled_qpc, long long remaining_us);
long long llrpGpuPlaybackReconProbeClockNow(void);
/* PLAYBACK-STARTUP-WAIT-S1-RECON-WARM-RUN-1: the paused recon warm run (platform/qt/PlaybackReconWarmRun.h) runs the
 * Play frame-0 prepare-only recon on the recon worker thread. Save moves this thread's last-run playback recon state
 * (what the llrpGpuPlaybackReconGetLast* calls return) aside and leaves it empty; Restore drops what the warm left and
 * puts the saved state back, so nothing on the thread can read the warm's prepared state or retained output. Save
 * returns an opaque heap snapshot (NULL when it cannot allocate: the warm then skips); Restore frees it. */
void * llrpGpuPlaybackReconSaveLastRunState(void);
void llrpGpuPlaybackReconRestoreLastRunState(void * snapshot);
/* PLAYBACK-STARTUP-WAIT-S1-WARM-RECON-DETERMINISM-1 F-a: the shared dual-ISO runtime state every run is seeded from
 * (the ISO pattern, the auto / ev / black-delta exposure match and the DNG levels), read under llrawproc_mutex. A run
 * publishes it when it changed, so the paused warm reads it before and after its run: a change means the warm solved
 * the match that Play frame 0 will start from, settled. 0 when video or out is NULL. Equal compares every field
 * exactly (auto included). */
int llrpGetSharedRuntimeState(mlvObject_t * video, llrawproc_runtime_state_t * out);
int llrpSharedRuntimeStateEqual(const llrawproc_runtime_state_t * lhs, const llrawproc_runtime_state_t * rhs);
/* The calling thread's last recon run's set_clip / set_luts wall time (0 when that run needed neither). */
double llrpGpuPlaybackReconLastSetClipMilliseconds(void);
double llrpGpuPlaybackReconLastSetLutsMilliseconds(void);
int llrpGpuPlaybackReconPreuploadFrame(uint64_t frame_id,
                                      const uint16_t * raw_input_bayer14,
                                      size_t raw_image_size);
/* Test-only synchronous observer: substitutes for upload on the current thread.
 * The observer must copy the bytes before returning; NULL restores real upload. */
typedef void (*llrpGpuPlaybackPreuploadObserver_t)(uint64_t, const uint16_t *, size_t);
void llrpSetGpuPlaybackPreuploadObserverForTesting(llrpGpuPlaybackPreuploadObserver_t observer);
int llrpGpuPlaybackReconResetGlTextureResources(void);
int llrpGpuPlaybackReconDrainBroken(void);
int llrpGpuPlaybackReconRunGlTexture(const llrpGpuPlaybackReconState_t * state,
                                     const uint16_t * raw_input_bayer14,
                                     size_t raw_image_size,
                                     unsigned int gl_texture_id,
                                     int * rc_out,
                                     llrpGpuPlaybackReconTiming_t * timing_out);
int llrpGpuPlaybackReconRunDeviceBayer16(const llrpGpuPlaybackReconState_t * state,
                                         const uint16_t * raw_input_bayer14,
                                         size_t raw_image_size,
                                         const uint16_t ** device_bayer16_out,
                                         int * width_out,
                                         int * height_out,
                                         int * rc_out,
                                         llrpGpuPlaybackReconTiming_t * timing_out);
int llrpGpuPlaybackReconRunRetainedDeviceBayer16(
    const llrpGpuPlaybackReconState_t * state,
    const uint16_t * raw_input_bayer14,
    size_t raw_image_size,
    llrpGpuPlaybackRetainedDeviceBayer16_t * retained_out,
    int * rc_out,
    llrpGpuPlaybackReconTiming_t * timing_out);
int llrpGpuPlaybackReconGetLastRetainedDeviceBayer16(
    llrpGpuPlaybackRetainedDeviceBayer16_t * retained_out);
int llrpGpuPlaybackReconReleaseRetainedDeviceBayer16(uint64_t token);
/* PLAYBACK-CUDA-HONOUR-SCALE-1: retained outputs not yet released, and how
 * many runs were refused because they needed new clip dimensions meanwhile.
 * PLAYBACK-BACKEND-SETTING-UI-1 r11 (Grok G4): in a wedged session
 * (llrpGpuPlaybackReconWedged) neither waits on the backend mutex; each
 * answers its UNKNOWN value below at once. */
#define LLRP_GPU_PLAYBACK_RECON_COUNT_UNKNOWN (-1)
#define LLRP_GPU_PLAYBACK_RECON_REFUSALS_UNKNOWN ((uint64_t)-1)
int llrpGpuPlaybackReconRetainedOutstandingCount(void);
/* HFR-NATIVE-M16-1457-GUI-TEXTURE-PRESENT-OFFLOAD-1 r7: the deferred-release
 * lever's engagement. A release that finds the backend mutex busy is queued
 * (deferred) and run by the next mutex holder (drained); one that takes the
 * mutex itself, or that the lever is off for, or that finds the queue full, is
 * sync. Counters are cumulative for the process; max_depth is the deepest the
 * queue has been since the last call with reset_max_depth=1 (which restarts it
 * at the current depth); pending is the queue now. enabled is
 * MLVAPP_GPU_RECON_RELEASE_DEFERRED (read once; default 1, 0 = blocking). */
typedef struct
{
    int enabled;
    uint64_t deferred;
    uint64_t sync;
    uint64_t drained;
    int max_depth;
    int pending;
} llrpGpuReconReleaseStats_t;
void llrpGpuPlaybackReconReleaseStats(llrpGpuReconReleaseStats_t * out, int reset_max_depth);
uint64_t llrpGpuPlaybackReconClipDimsChangeRefusals(void);
/* PLAYBACK-CUDA-HONOUR-SCALE-1 r2: 1 when the loaded recon backend exports
 * igpu_recon_set_reduced_iso_notch, 0 when a loaded backend lacks it, -1 when
 * no backend is loaded yet (this never loads one; a reduced run on a backend
 * without the symbol is refused by the run path either way). */
int llrpGpuPlaybackReconReducedIsoNotchAvailable(void);
/* Cumulative igpu_recon_set_clip / set_luts calls made by the C seam. */
uint64_t llrpGpuPlaybackReconSetClipCount(void);
uint64_t llrpGpuPlaybackReconSetLutsCount(void);
/* DUALISO-CONFIGURE-CACHE-1: cumulative igpu_recon_set_iso_pattern calls (the pattern-only configure that
 * replaces a set_clip + set_luts when only the ISO pattern moved). Additive; the two counts above keep
 * their meaning. */
uint64_t llrpGpuPlaybackReconSetIsoPatternCount(void);
/* DUALISO-CONFIGURE-CACHE-1 r22 (sol r21 #1): each of the three counts above is incremented BEFORE its native
 * call (a reader that does not see the new count read before the backend changed). This returns 1 and the three
 * counts as the calling thread's last recon run read them under the backend mutex, after its configure and before
 * its run, or 0 when no run on this thread recorded them since the last call; either way it clears them. NULL
 * outputs are allowed (a call with all NULLs only clears). The warm-output reuse key (PlaybackReconWarmRun.h)
 * uses it so that its counts describe the backend state its own recon ran with. */
int llrpGpuPlaybackReconTakeLastRunConfigureCounts(uint64_t * set_clip, uint64_t * set_luts, uint64_t * set_pattern,
                                                   uint64_t * configure_generation);
/* r22 adversary A1: one count that every native configure (set_iso_pattern, set_clip, set_luts) increments before
 * its call. A reader that loads it LAST, and still sees the value it expects, read before any configure stored
 * anything after that value; three per-kind loads alone cannot give that (a configure can land between them). */
uint64_t llrpGpuPlaybackReconConfigureGeneration(void);
/* One line per set_clip / set_luts event (frame, wall ms, dims), emitted after
 * the backend mutex is released. NULL uninstalls. */
typedef void (*llrpGpuReconEventLogger_t)(const char * line);
void llrpSetGpuReconEventLogger(llrpGpuReconEventLogger_t logger);
/* GPU-FIELD-TELEMETRY-1: one call per recon backend stage call ("recon:set_clip",
 * "recon:set_luts", "recon:run"), emitted after the backend mutex is released.
 * rc is the backend's return code. On success ms is the stage time (host-timed
 * for set_clip/set_luts, the backend's own total_ms for run) and the CUDA fields
 * are 0/NULL, role NULL. On rc != 0, ms is -1 and cuda_code/cuda_name/site come
 * from the DLL's optional igpu_recon_drain_cuda_errors (r5): EVERY code noted on
 * the call's channel (preupload or render) during the call, one call per code,
 * oldest first: role "primary" for the first, "secondary" for the rest (e.g. a
 * cleanup's code after a failed map). None noted: one "primary" call with
 * 0/NULL, a validation failure, not a CUDA fault. Codes still pending when a
 * call starts were noted by a call nothing captures (GL copy, GL reset, a
 * retain after a successful run): each is emitted first, as stage
 * "recon:uncaptured", rc 0, role "orphan", with its own site, never as the new
 * call's. dropped (r5) is the number of notes the channel's queue dropped
 * since the previous drain, carried by the first record of that drain.
 * noted_utc_ms (GPU-FIELD-TELEMETRY-FAULT-UTC-STAMP-1) is the note's own
 * igpu_cuda_error_t.utc_ms, the wall clock when the DLL noted the code: an
 * orphan can be drained a call, a view close or an app exit later. 0 when
 * there is no note (a success, or a failure with no code noted).
 * A failed async preupload (llrpGpuPlaybackReconPreuploadFrame) is reported as
 * "recon:preupload" on the preupload's own thread, failure only; its "no free
 * slot" back-pressure return is not reported unless a CUDA code was noted.
 * NULL uninstalls; with no sink the cost is one pointer test per call, and with
 * a sink one relaxed load per call while no code is pending.
 * PLAYBACK-BACKEND-STARTUP-LOSS-CLIP-KEY-1 r4/r5: when the CUDA probe's
 * availability check (llrpGpuPlaybackReconProbeBackend) is refused, the codes
 * kept from before its own create (a released backend's, the destroy of the
 * backend this check replaced included) are emitted first, as
 * "recon:uncaptured" orphans. The codes noted from its create on (its create's,
 * and the cleanup of the backend it failed to make) follow as orphans of stage
 * LLRP_GPU_STAGE_PROBE_CREATE, so a listener can tell the probe's own code from
 * an older one by the record alone. r5: the check makes no drain call of its
 * own; a loaded backend's pending codes stay for the next captured call.
 * r8: a DLL with no sequence word but with its pending words (r5, r6) splits
 * each channel at its pending count read at the mark: a code is sent as the
 * probe's only when it was queued behind every code pending then.
 * r11 (sol r10 B1, B2): a code is the probe's only by its identity, never by
 * its place alone: it lies provably after the mark AND its site is a "create:"
 * site (only igpu_recon_create notes those, and it runs only under the backend
 * mutex the probe holds). r14: or one of the exact sites a DLL built before
 * r11 noted inside igpu_recon_create ("cudaSetDevice(dev)",
 * "cudaGetDeviceProperties(&prop, dev)", "stream_rc", "const_rc"; no version
 * notes them anywhere else). A code whose owner the record cannot prove goes out as
 * LLRP_GPU_STAGE_PROBE_UNATTRIBUTED: one provably after the mark at any other
 * site (another operation's), one the pending split cannot place because the
 * ring dropped notes after the mark, and every appended code of a DLL that gave
 * the mark no count. A listener books no key for it (neither the open clip nor
 * the startup key) and never sets safe start from it. */
#define LLRP_GPU_STAGE_PROBE_CREATE "recon:probe_create"
#define LLRP_GPU_STAGE_PROBE_UNATTRIBUTED "recon:probe_unattributed"
typedef void (*llrpGpuStageTelemetrySink_t)(const char * stage, int rc, double ms,
                                            int cuda_code, const char * cuda_name,
                                            const char * site, const char * role,
                                            unsigned long long dropped, double noted_utc_ms);
void llrpSetGpuStageTelemetrySink(llrpGpuStageTelemetrySink_t sink);
llrpGpuStageTelemetrySink_t llrpGetGpuStageTelemetrySinkForTesting(void);
/* GPU-DEVICE-LOSS-SELF-HEAL-1: one process-wide flag, set by
 * GpuDeviceLossBreaker after a device loss or from the persisted safe-start
 * flag. While set, every CUDA entry refuses before taking any lock or touching
 * the backend: the recon run (rc LLRP_GPU_PLAYBACK_RECON_RC_CUDA_SUPPRESSED),
 * the playback recon gate, the async preupload and the GL copy, and every CUDA
 * AMaZE entry in GpuDebayer.cpp. r6: each one reads the flag again once its
 * serializing lock is held (and an AMaZE run after its telemetry entry), so a
 * caller queued through a loss never submits. Release, destroy and teardown
 * are never gated. One aligned load per check. GPU-LOSS-EMIT-BEFORE-UNLOCK-1:
 * the backend's serializing sections set the flag before releasing the lock
 * when a captured code is a device loss, so no caller can enter between the
 * faulting call's unlock and its emit. */
void llrpSetGpuCudaSuppressed(int suppressed);
int llrpGpuCudaSuppressed(void);
/* GPU-LOSS-EMIT-BEFORE-UNLOCK-1: returns non-zero for a device-loss CUDA code. Set by
 * GpuDeviceLossBreaker::install(); NULL (no breaker) = no suppression before unlock. Must be
 * pure: no lock, no Qt. */
typedef int (*llrpGpuDeviceLossClassifier_t)(int cuda_code);
void llrpSetGpuDeviceLossClassifier(llrpGpuDeviceLossClassifier_t classifier);
/* r6 terminal drain: a code noted after the last captured call has no later
 * call to drain it at entry. llrpGpuPlaybackReconResetGlTextureResources (the
 * GPU view releasing its GL resources) drains both channels after its reset,
 * and session end calls this before the backend is unloaded. Each code still
 * pending is emitted as a "recon:uncaptured" orphan with its own site, and so
 * is each code a released backend (a DLL switch) still held before it was
 * freed (its destroy's gl_cache:unregister, ...), kept until then. Waits
 * at most wait_ms for the backend mutex (-1 if it stayed busy); with no sink
 * nothing is drained (0). Returns the records emitted. */
int llrpGpuPlaybackReconDrainCudaErrorsAtTeardown(int wait_ms);
int llrpGpuPlaybackReconCopyLastDeviceBayer16ToGlTexture(unsigned int gl_texture_id,
                                                         int * rc_out);
int llrpGpuPlaybackReconRunCpu16Probe(const llrpGpuPlaybackReconState_t * state,
                                      const uint16_t * raw_input_bayer14,
                                      size_t raw_image_size,
                                      uint16_t * output_bayer16,
                                      int * rc_out,
                                      llrpGpuPlaybackReconTiming_t * timing_out);

typedef struct
{
    int attempted;
    int rc;
    int replaced;
    int trusted;
    int allocated_bytes_valid;
    uint64_t allocated_bytes;
    int skip_code;
    /* EXPORT-PROFILE-GPU-RECON-CACHE-COUNTERS-1: this export run's GPU Dual-ISO recon configure outcome (all 0 when
     * the run never reached the configure decision: CPU-only, skipped, backend unavailable). configure_evaluated:
     * the decision was reached. cache_hit: evaluated and no configure call was made (set_iso_pattern, set_clip,
     * set_luts or set_reduced_iso_notch). set_iso_pattern / set_luts / set_reduced_iso_notch: that call was made.
     * set_clip_reason: llrpGpuReconSetClipReason_t (NONE when set_clip was not called). configure_failed: a
     * configure call made by this run returned non-zero. */
    int configure_evaluated;
    int cache_hit;
    int set_iso_pattern;
    int set_clip_reason;
    int set_luts;
    int configure_failed;
    int set_reduced_iso_notch;
} llrpGpuExportTelemetry_t;

/* Why a GPU recon run called set_clip. The numbers are fixed (the export profile JSON writes each one's name):
 * append only. */
typedef enum
{
    LLRP_GPU_RECON_SET_CLIP_REASON_NONE = 0,
    LLRP_GPU_RECON_SET_CLIP_REASON_FIRST = 1,
    LLRP_GPU_RECON_SET_CLIP_REASON_DIMS = 2,
    LLRP_GPU_RECON_SET_CLIP_REASON_PATTERN = 3,
    LLRP_GPU_RECON_SET_CLIP_REASON_LEVELS = 4,
    LLRP_GPU_RECON_SET_CLIP_REASON_COUNT = 5
} llrpGpuReconSetClipReason_t;

typedef enum
{
    LLRP_GPU_EXPORT_SKIP_NONE = 0,
    LLRP_GPU_EXPORT_SKIP_DISABLED = 1,
    LLRP_GPU_EXPORT_SKIP_NOT_DUAL_ISO = 2,
    LLRP_GPU_EXPORT_SKIP_EMPTY_RAW_IMAGE = 3,
    LLRP_GPU_EXPORT_SKIP_BACKEND_UNAVAILABLE = 4,
    LLRP_GPU_EXPORT_SKIP_INPUT_ALLOC_FAILED = 5,
    LLRP_GPU_EXPORT_SKIP_PLAYBACK_RECON_USED = 6,
    LLRP_GPU_EXPORT_SKIP_DUAL_ISO_RECON_FAILED = 7,
    LLRP_GPU_EXPORT_SKIP_MISSING_INPUT = 8,
    LLRP_GPU_EXPORT_SKIP_MISSING_RECON_STATE = 9,
    LLRP_GPU_EXPORT_SKIP_INVALID_RECON_STATE = 10,
    LLRP_GPU_EXPORT_SKIP_SIZE_MISMATCH = 11,
    LLRP_GPU_EXPORT_SKIP_OUTPUT_ALLOC_FAILED = 12,
    /* The recon state was refused because the effective Dual-ISO interpolation is
     * not Mean23 (the CUDA recon runs DISOI_MEAN23 only). Codes are written by number
     * to the export profile JSON: append new codes only, never renumber. */
    LLRP_GPU_EXPORT_SKIP_UNSUPPORTED_INTERPOLATION = 13,
    LLRP_GPU_EXPORT_SKIP_COUNT = 14
} llrpGpuExportSkipCode_t;

void llrpGetLastGpuExportTelemetry(llrpGpuExportTelemetry_t * telemetry);

/* Playback-only helper: apply the full-res raw coordinate/fix stages and stop
 * before Dual ISO recon. Used by the x4 quality-preserving early-reduction
 * prototype so the raw fixes can happen before the reduced path runs. */
void applyLLRawProcObjectPreDualIsoFixesForFrame(mlvObject_t * video,
                                                 uint16_t * raw_image_buff,
                                                 size_t raw_image_size,
                                                 uint64_t source_frame);
void applyLLRawProcObjectPreDualIsoFixes(mlvObject_t * video,
                                         uint16_t * raw_image_buff,
                                         size_t raw_image_size);

/* Phase 4B-v2: scaled variant for the downsample-BEFORE-llrawproc path.
 * Runs the same pipeline as applyLLRawProcObject but on a buffer whose
 * dimensions differ from video->RAWI.xRes / yRes. The override_w and
 * override_h MUST match the actual buffer dimensions (rows*cols*sizeof
 * uint16_t == raw_image_size). The 4-row dual-ISO pattern must be
 * preserved by the caller — the recon code reads is_bright[y%4] and the
 * caller's downsample kernel must guarantee row 0,1,2,3 of the input
 * carry the same brightness pattern as the corresponding source rows.
 *
 * Subset of operations applied:
 *  - dark frame subtraction (size-agnostic)
 *  - HQ Dual ISO recon (operates on raw_info.width/height)
 *  - chroma smooth (size-agnostic)
 *  - 14-bit lift / undo
 * NOT applied (pre-downsample at full res only when enabled, or skipped by
 * Aggressive Performance preview):
 *  - focus pixel interpolation (uses absolute sensor coords)
 *  - bad pixel interpolation (same)
 *  - vertical stripes (uses absolute column index)
 *  - pattern noise fix
 *
 * Returns 1 if the scaled application is safe or intentionally approximate
 * for aggressive preview, 0 if not (in which case the caller must fall back
 * to the v1 full-res llrawproc + post-downsample path). */
int applyLLRawProcObject_with_dims(mlvObject_t * video,
                                   uint16_t * raw_image_buff,
                                   size_t raw_image_size,
                                   int override_w,
                                   int override_h);

/* CPU-DUALISO-AT-PREVIEW-SCALE-1: applyLLRawProcObject_with_dims on a caller-
 * owned worker state (the phase-3 recon worker's), with flags:
 *  - FULLRES_FIXES_APPLIED: the coordinate-sensitive fixes (focus, bad pixels,
 *    vertical stripes, pattern noise) already ran on the full-resolution frame,
 *    so their being enabled does not reject the scaled call;
 *  - NO_PUBLISH: the dual-ISO runtime state (pattern, auto/ev correction, black
 *    delta) estimated on the reduced buffer is never published to the shared
 *    llrawproc object that exports and paused frames read. */
#define LLRP_WITH_DIMS_FULLRES_FIXES_APPLIED 0x1
#define LLRP_WITH_DIMS_NO_PUBLISH 0x2
/* PLAYBACK-CUDA-HONOUR-SCALE-1: instead of the CPU dual-ISO recon, run the
 * GPU playback texture route on the reduced buffer: prepare the recon state,
 * preupload, and reconstruct into a retained device Bayer (the same calls the
 * full-resolution prepare-only branch of applyLLRawProcObjectWorker makes).
 * The buffer itself ends as the prepared recon INPUT. Requires the thread's GPU
 * playback recon, texture-present and prepare-only opt-ins; returns 0 whenever
 * any step refuses (the buffer is then no longer a clean decode). */
#define LLRP_WITH_DIMS_GPU_PLAYBACK_TEXTURE 0x4
/* CPU-DUALISO-REDUCED-ISO-NOTCH-1: after a successful CPU dual-ISO recon, apply
 * the reduced ISO-period notch (dualiso_reduced_iso_period_notch16) to the
 * reduced Bayer, as the CUDA reduced route's last kernel does. Only the CPU
 * reduced route (mlvDualIsoPreviewScaleReconRun) passes it; ignored with
 * GPU_PLAYBACK_TEXTURE (the backend notches). If the notch scratch cannot be
 * grown the call fails like a failed recon (returns 0). */
#define LLRP_WITH_DIMS_REDUCED_ISO_NOTCH 0x8
/* Process-wide counters of that notch (notched frames, summed notch time in
 * microseconds), for the play-stop summary. */
uint64_t mlvDualIsoReducedIsoNotchFrames(void);
uint64_t mlvDualIsoReducedIsoNotchMicros(void);
/* Tests only: 1 makes the notch's scratch allocation fail. */
void llrpFailReducedIsoNotchScratchForTesting(int fail);
int applyLLRawProcObjectWorker_with_dims(mlvObject_t * video,
                                         uint16_t * raw_image_buff,
                                         size_t raw_image_size,
                                         int override_w,
                                         int override_h,
                                         llrawprocWorkerState_t * worker,
                                         int flags);
double llrpGetLastSharedLockMilliseconds(void);
double llrpGetLastDualIsoRefineLockMilliseconds(void);
double llrpGetLastPublishLockMilliseconds(void);
double llrpGetLastTotalMilliseconds(void);
double llrpGetLastDarkFrameMilliseconds(void);
double llrpGetLastVerticalStripesMilliseconds(void);
double llrpGetLastFocusPixelsMilliseconds(void);
double llrpGetLastBadPixelsMilliseconds(void);
double llrpGetLastPatternNoiseMilliseconds(void);
double llrpGetLastPreDualIsoFixMilliseconds(void);
int llrpGetLastPreDualIsoFixCompleted(void);
void llrpResetLastPreDualIsoFixTelemetry(void);
void llrpResetLastRunTimingForCurrentThread(void);
/* Save / restore every record llrpResetLastRunTimingForCurrentThread clears
 * (one saved copy per thread). */
void llrpSaveLastRunTimingForCurrentThread(void);
void llrpRestoreLastRunTimingForCurrentThread(void);
double llrpGetLastDualIsoMilliseconds(void);
/* EXPORT-RENDER-DUALISO-APPLIED-SIGNAL-1: whether this thread's last llrawproc run applied dual-ISO.
 * Thread-local last-run convention, the same reset and save/restore as llrpGetLastDualIsoMilliseconds:
 * each run entry starts at NOT_ATTEMPTED, a run that enters the dual-ISO block is NOT_APPLIED until its
 * reconstruction (or preview rowscale) succeeds, then APPLIED. UNKNOWN = no llrawproc run recorded on this
 * thread since the last llrpResetLastRunTimingForCurrentThread (or none at all). A GPU prepare-only run
 * counts as APPLIED (its recon state is ready) though no CPU buffer was produced. */
typedef enum
{
    LLRP_DUAL_ISO_OUTCOME_UNKNOWN = 0,
    LLRP_DUAL_ISO_OUTCOME_NOT_ATTEMPTED = 1,
    LLRP_DUAL_ISO_OUTCOME_NOT_APPLIED = 2,
    LLRP_DUAL_ISO_OUTCOME_APPLIED = 3
} llrpDualIsoOutcome_t;
int llrpGetLastDualIsoOutcome(void);
double llrpGetLastChromaSmoothMilliseconds(void);
/* LLRAWPROC-RESIDUAL-SUBTIMERS-1: the steps inside the llrawproc wall that the
 * seven stage timers above (dark frame .. chroma smooth) do not cover, timed
 * with the same clock on the same thread-local last-run convention. Every
 * field is disjoint from those seven and from the others here, so the playback
 * llrawproc_other_ms is the wall minus all of them. The scaled (with_dims)
 * entry sets every field; the full-resolution entry sets the LUT fields only.
 * lut_rebuild_ms / lut_rebuilds count the raw2ev/ev2raw rebuilds in
 * llrawproc_worker_ensure_luts on either entry (a cache hit costs nothing). */
typedef struct
{
    double setup_ms;               /* entry to make_14bit: extents, worker acquire, raw_info */
    double make_14bit_ms;          /* make_14bit, plus undo_14bit on the success path */
    double lut_rebuild_ms;         /* raw2ev/ev2raw rebuilds in ensure_luts */
    int lut_rebuilds;
    double snapshot_lock_wait_ms;  /* pthread_mutex_lock of the shared-state snapshot */
    double snapshot_locked_ms;     /* held: df_init, dark-frame copy sync, snapshot */
    double failure_backup_ms;      /* dual-ISO failure backup copy (LJ92 restricted) */
    double publish_ms;             /* runtime-state capture, publish lock or restore */
} llrpResidualSubstageTiming_t;
void llrpGetLastResidualSubstageTiming(llrpResidualSubstageTiming_t * timing);
/* CUDA-RECON-DUALISO-TIMER-SPLIT-1: where the dual_iso stage timer's time goes
 * on the CUDA texture route (LLRP_WITH_DIMS_GPU_PLAYBACK_TEXTURE). Every field
 * is INSIDE llrawproc_dual_iso_ms (not part of the residual set above), timed
 * with the same clock on the same thread-local last-run convention and reset
 * at the same points. The backend fields accumulate over every
 * llrawproc_gpu_recon_run_backend call on this thread during the run
 * (backend_calls counts them), so they stay zero on a CPU recon.
 *   prepare_ms        diso_prepare_gpu_recon_state (CPU match + state)
 *   preupload_ms      llrpGpuPlaybackReconPreuploadFrame (async H2D submit)
 *   mutex_wait_ms     pthread_mutex_lock of the GPU recon backend mutex (also
 *                     booked by a call the suppression re-check then refuses)
 *   configure_ms      held, before the run: checks, set_clip, set_luts, notch
 *                     (or up to a refusal under the lock)
 *   run_wall_ms       host wall of igpu_recon_run / run_preuploaded
 *   run_gpu_ms        the backend's own event span of that run (upload ..
 *                     handoff, igpu_recon_last_timing total_ms)
 *   sync_ms           run_wall_ms - run_gpu_ms, floored at 0: wall-clock
 *                     remainder of the run not covered by the recorded event
 *                     pairs; not a device sync time (host setup before the
 *                     first event, bookkeeping after the last, any stream wait)
 *   post_run_ms       held, after the run: device output query, retain (D2D
 *                     copy + stream sync), allocated bytes, timing read
 * dual_iso_ms of the same run, minus prepare, preupload, mutex_wait, configure,
 * run_wall and post_run, is the dual_iso time outside the GPU route's steps. */
typedef struct
{
    double prepare_ms;
    double preupload_ms;
    double mutex_wait_ms;
    double configure_ms;
    double run_wall_ms;
    double run_gpu_ms;
    double sync_ms;
    double post_run_ms;
    int backend_calls;
} llrpDualIsoGpuSplitTiming_t;
void llrpGetLastDualIsoGpuSplitTiming(llrpDualIsoGpuSplitTiming_t * timing);
void llrpGetLastDualIsoFull20bitTiming(dualiso_full20bit_timing_t * timing);
/* CPU-S1-DUALISO-MIX-CHROMA-LEVER-2 r3: the number of llrawproc runs started
 * on this thread (both entries count, at the point they reset the last-run
 * records). Equal before and after a frame = that frame ran no llrawproc here,
 * so the last-run records above are an earlier frame's. */
uint64_t llrpGetRunGenerationForCurrentThread(void);
/* DUALISO-FULL20-PUBLISH-FRAME-SCOPED-1 (Dot G1): the frame-scoped read of the
 * full20 last-run record. generationAtFrameStart is
 * llrpGetRunGenerationForCurrentThread() taken when the frame began. If an
 * llrawproc run started on this thread since then, timing receives that run's
 * record; otherwise (a processed8/processed16/debayered cache hit that ran no
 * llrawproc) it receives the unmeasured record (valid=0, every ms 0,
 * interp_method=-1, final_blend_probe_mode=-1, path_kind=NONE,
 * pattern_source=NONE), never an earlier frame's. */
void llrpGetDualIsoFull20bitTimingForRunSince(uint64_t generationAtFrameStart,
                                              dualiso_full20bit_timing_t * timing);
double llrpGetLastDualIsoPreviewHistogramMilliseconds(void);
double llrpGetLastDualIsoPreviewRegressionMilliseconds(void);
double llrpGetLastDualIsoPreviewRowscaleMilliseconds(void);
void llrpResetDebugPixelMapCopyCount(void);
uint64_t llrpGetDebugPixelMapCopyCount(void);
void llrpResetDebugDarkFrameCopyCount(void);
uint64_t llrpGetDebugDarkFrameCopyCount(void);
void llrpResetDebugRuntimePublishCount(void);
uint64_t llrpGetDebugRuntimePublishCount(void);
void llrpResetDebugRunCount(void);
uint64_t llrpGetDebugRunCount(void);

/* Detect focus dot fix mode according to RAWC block info (binning + skipping) and camera ID
   Return value 0 = off, 1 = On, 2 = CropRec */
int llrpDetectFocusDotFixMode(mlvObject_t * video);

/* LLRawProcObject all member variable handling functions */
enum { FR_OFF, FR_ON };
int llrpGetFixRawMode(mlvObject_t * video);
void llrpSetFixRawMode(mlvObject_t * video, int value);

enum { VS_OFF, VS_ON, VS_FORCE };
int llrpGetVerticalStripeMode(mlvObject_t * video);
void llrpSetVerticalStripeMode(mlvObject_t * video, int value);
void llrpComputeStripesOn(mlvObject_t * video);

enum { FP_OFF, FP_ON, FP_CROPREC };
int llrpGetFocusPixelMode(mlvObject_t * video);
void llrpSetFocusPixelMode(mlvObject_t * video, int value);

enum { FPI_MLVFS, FPI_RAW2DNG };
int llrpGetFocusPixelInterpolationMethod(mlvObject_t * video);
void llrpSetFocusPixelInterpolationMethod(mlvObject_t * video, int value);

enum { BP_OFF, BP_ON, FP_AGGRESSIVE };
int llrpGetBadPixelMode(mlvObject_t * video);
void llrpSetBadPixelMode(mlvObject_t * video, int value);

enum { BPS_NORMAL, BPS_FORCE };
int llrpGetBadPixelSearchMethod(mlvObject_t * video);
void llrpSetBadPixelSearchMethod(mlvObject_t * video, int value);

enum { BPI_MLVFS, BPI_RAW2DNG };
int llrpGetBadPixelInterpolationMethod(mlvObject_t * video);
void llrpSetBadPixelInterpolationMethod(mlvObject_t * video, int value);

enum { CS_OFF, CS_2x2, CS_3x3, CS_5x5 };
int llrpGetChromaSmoothMode(mlvObject_t * video);
void llrpSetChromaSmoothMode(mlvObject_t * video, int value);

enum { PN_OFF, PN_ON };
int llrpGetPatternNoiseMode(mlvObject_t * video);
void llrpSetPatternNoiseMode(mlvObject_t * video, int value);

int llrpGetDeflickerTarget(mlvObject_t * video);
void llrpSetDeflickerTarget(mlvObject_t * video, int value);

/* dual iso stuff */
enum { DISO_OFF, DISO_20BIT, DISO_FAST };
int llrpGetDualIsoMode(mlvObject_t * video);
void llrpSetDualIsoMode(mlvObject_t * video, int value);

enum { DISOI_AMAZE, DISOI_MEAN23 };
int llrpGetDualIsoInterpolationMethod(mlvObject_t * video);
void llrpSetDualIsoInterpolationMethod(mlvObject_t * video, int value);

/* Playback-only override: when non-zero, applyLLRawProcObject forces the
 * HQ dual ISO recon (dual_iso == DISO_20BIT) onto the mean23 interpolation
 * regardless of what the receipt selected. The receipt's stored value is
 * not modified, so paused/scrubbing/export keep the authored choice (e.g.
 * AMaZE). Set/cleared by the GUI in MainWindow::applyEffectiveDualIsoPlaybackSettings
 * based on effectiveDualIsoPlaybackRuntimeSettings(). */
int llrpGetDualIsoPlaybackForceMean23(mlvObject_t * video);
void llrpSetDualIsoPlaybackForceMean23(mlvObject_t * video, int value);

int llrpGetDualIsoAliasMapMode(mlvObject_t * video);
void llrpSetDualIsoAliasMapMode(mlvObject_t * video, int value);

int llrpGetDualIsoFullResBlendingMode(mlvObject_t * video);
void llrpSetDualIsoFullResBlendingMode(mlvObject_t * video, int value);

/* Phase E5: playback-only overrides that force the HQ dual ISO recon to
 * skip alias_map suppression and full-res blending. The GUI sets these
 * non-zero when playback is active AND HQ recon would run AND the active
 * playback scale factor is >= 4 (see MainWindow::applyEffectiveDualIsoPlaybackSettings).
 * Receipt-authored values for diso_alias_map / diso_frblending are not
 * modified, so paused/scrubbing/export still apply the receipt's intended
 * quality. Diagnostic env var MLVAPP_PLAYBACK_KEEP_ALIAS_MAP_AT_SCALE=1
 * forces the override off (matches the precedent set by the rowscale and
 * mean23 escape hatches). */
int llrpGetDualIsoPlaybackForceDisableAliasMap(mlvObject_t * video);
void llrpSetDualIsoPlaybackForceDisableAliasMap(mlvObject_t * video, int value);

/* Playback runtime fast/quality state can flip while worker threads are
 * rendering. Apply the coupled fields under one llrawproc mutex so workers
 * never capture a half-HQ/half-fast state. */
void llrpSetDualIsoPlaybackRuntimeState(mlvObject_t * video,
                                        int mode,
                                        int interpolation,
                                        int alias_map,
                                        int fullres_blending,
                                        int playback_force_mean23,
                                        int playback_force_disable_alias_map);

enum { DISO_INVALID, DISO_FORCED, DISO_VALID }; // Return values
int llrpGetDualIsoValidity(mlvObject_t * video);
void llrpSetDualIsoValidity(mlvObject_t * video, int diso_force);

int llrpHQDualIso(mlvObject_t * video);

/* Detect+seed shared->diso_pattern from a full-res raw frame when unseeded, so
 * the scaled playback recon does not mis-detect the dual-ISO row pattern from
 * downsampled data (the x8/x4 cold pink). No-op when not dual-ISO, already
 * seeded, or detection fails. */
void llrpEnsureDualIsoPatternSeeded(mlvObject_t * video, uint16_t * raw_full, int full_w, int full_h);

void llrpResetDngBWLevels(mlvObject_t * video);

/* reset focus/bad pixel map status */
void llrpResetFpmStatus(mlvObject_t * video);
void llrpResetBpmStatus(mlvObject_t * video);

/* dark frame stuff */
void llrpInitDarkFrameExtFileName(mlvObject_t * video, char * df_filename);
void llrpFreeDarkFrameExtFileName(mlvObject_t * video);

int llrpGetDarkFrameMode(mlvObject_t * video);
void llrpSetDarkFrameMode(mlvObject_t * video, int value);

int llrpGetDarkFrameExtStatus(mlvObject_t * video);
int llrpGetDarkFrameIntStatus(mlvObject_t * video);

int llrpValidateExtDarkFrame(mlvObject_t * video, char * df_filename, char * error_message);

#ifdef __cplusplus
}
#endif

#endif
