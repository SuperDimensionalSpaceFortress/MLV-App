/*
 * Copyright (C) 2017 Bouncyball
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

#include <stdio.h>
#include <stdint.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#ifdef _OPENMP
#include <omp.h>
#endif

#include "llrawproc.h"
#include "pixelproc.h"
#include "stripes.h"
#include "patternnoise.h"
#include "dualiso.h"
#include "hist.h"
#include "darkframe.h"
#include "../../../tools/gpu/igpu_recon.h"
#include "../../../tools/gpu/igpu_cuda_error.h"
#include "../../debug/StageTiming.h"
#include "../../processing/raw_processing.h"
#include "../pipeline_stage_capture.h"
#include "../video_mlv.h"

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

#define MIN(a,b) (((a)<(b))?(a):(b))
#define MAX(a,b) (((a)>(b))?(a):(b))
#define COERCE(x,lo,hi) MAX(MIN((x),(hi)),(lo))
#define ABS(a) ((a) > 0 ? (a) : -(a))

#if defined(_MSC_VER)
#define MLV_THREAD_LOCAL __declspec(thread)
#else
#define MLV_THREAD_LOCAL __thread
#endif

static MLV_THREAD_LOCAL double g_llrawproc_last_shared_lock_ms = 0.0;
static MLV_THREAD_LOCAL double g_llrawproc_last_dualiso_refine_lock_ms = 0.0;
static MLV_THREAD_LOCAL double g_llrawproc_last_publish_lock_ms = 0.0;
static MLV_THREAD_LOCAL double g_llrawproc_last_total_ms = 0.0;
static MLV_THREAD_LOCAL double g_llrawproc_last_dark_frame_ms = 0.0;
static MLV_THREAD_LOCAL const mlvObject_t * g_llrawproc_subtracted_video = NULL;
static MLV_THREAD_LOCAL double g_llrawproc_last_vertical_stripes_ms = 0.0;
static MLV_THREAD_LOCAL double g_llrawproc_last_focus_pixels_ms = 0.0;
static MLV_THREAD_LOCAL double g_llrawproc_last_bad_pixels_ms = 0.0;
static MLV_THREAD_LOCAL double g_llrawproc_last_pattern_noise_ms = 0.0;
static MLV_THREAD_LOCAL double g_llrawproc_last_pre_dualiso_fix_ms = 0.0;
/* PROD-TELEMETRY-DURATION-AS-PROOF-3: thread-local companion to the ms value
 * above, read by production telemetry so a fast pass that completes within
 * one fallback-clock tick isn't misreported as "did not run". Thread-local
 * (like the ms field it mirrors) so it never races the processed8-prefetch
 * worker thread, which renders through this same code on the same shared
 * mlvObject concurrently with the foreground thread. */
static MLV_THREAD_LOCAL int g_llrawproc_last_pre_dualiso_fix_completed = 0;
static MLV_THREAD_LOCAL double g_llrawproc_last_dual_iso_ms = 0.0;
/* EXPORT-RENDER-DUALISO-APPLIED-SIGNAL-1: llrpDualIsoOutcome_t of this thread's last run (llrawproc.h). */
static MLV_THREAD_LOCAL int g_llrawproc_last_dual_iso_outcome = LLRP_DUAL_ISO_OUTCOME_UNKNOWN;
static MLV_THREAD_LOCAL double g_llrawproc_last_chroma_smooth_ms = 0.0;
static MLV_THREAD_LOCAL dualiso_full20bit_timing_t g_llrawproc_last_dual_iso_full20bit_timing = {0};
/* CPU-S1-DUALISO-MIX-CHROMA-LEVER-2 r3 (adversary e4160976 A1): counts the
 * llrawproc runs that started on this thread. Only a run rewrites the last-run
 * records above; a render that skips llrawproc (a processed8/16 or debayered
 * cache hit) leaves them as the previous run left them. A caller that compares
 * the count across one frame knows whether the records describe that frame.
 * Never saved, restored or reset (llrpGetRunGenerationForCurrentThread). */
static MLV_THREAD_LOCAL uint64_t g_llrawproc_run_generation = 0;
static MLV_THREAD_LOCAL llrpResidualSubstageTiming_t g_llrawproc_last_residual = {0};
/* CUDA-RECON-DUALISO-TIMER-SPLIT-1: inside the dual_iso timer (llrawproc.h). */
static MLV_THREAD_LOCAL llrpDualIsoGpuSplitTiming_t g_llrawproc_last_dual_iso_gpu_split = {0};
static double g_llrawproc_last_preview_histogram_ms = 0.0;
static double g_llrawproc_last_preview_regression_ms = 0.0;
static double g_llrawproc_last_preview_rowscale_ms = 0.0;
static MLV_THREAD_LOCAL uint64_t g_llrawproc_debug_pixel_map_copy_count = 0;
static MLV_THREAD_LOCAL uint64_t g_llrawproc_debug_dark_frame_copy_count = 0;
static MLV_THREAD_LOCAL uint64_t g_llrawproc_debug_runtime_publish_count = 0;
/* Full-resolution llrawproc runs (applyLLRawProcObjectWorker past its fix_raw gate) on this thread. */
static MLV_THREAD_LOCAL uint64_t g_llrawproc_debug_run_count = 0;
static MLV_THREAD_LOCAL int g_llrawproc_analysis_isolation_enabled = 0;
static MLV_THREAD_LOCAL int g_llrawproc_analysis_chroma_smooth_override_enabled = 0;
static MLV_THREAD_LOCAL int g_llrawproc_analysis_chroma_smooth_override = CS_OFF;
/* LOOK-ASSIST-WINDOW-LIT-INTERIOR-1: see llrpSetIsolatedAnalysisSharedStateReadOnlyForCurrentThread(). The shadow is
 * per thread and keeps its own pixel-map storage between calls, so an early return never leaks or frees it. */
static MLV_THREAD_LOCAL int g_llrawproc_analysis_shared_read_only = 0;
/* 1 only while dng.c processes an export frame on this thread (llrpSetDngExportForCurrentThread). */
static MLV_THREAD_LOCAL int g_llrawproc_dng_export_active = 0;
static MLV_THREAD_LOCAL llrawprocObject_t g_llrawproc_read_only_shadow;
/* LOOK-ASSIST-ANALYSIS-TRUE-LEVELS-1: see llrpLastOutputLevelsForCurrentThread(). */
static MLV_THREAD_LOCAL const mlvObject_t * g_llrawproc_last_output_levels_video = NULL;
static MLV_THREAD_LOCAL int g_llrawproc_last_output_bit_depth = 0;
static MLV_THREAD_LOCAL int g_llrawproc_last_output_black_level = 0;
static MLV_THREAD_LOCAL int g_llrawproc_last_output_white_level = 0;

static int llrawproc_analysis_thread_count(mlvObject_t * video, int isolated_analysis)
{
    if (isolated_analysis)
    {
        return 1;
    }
    return video ? video->cpu_cores : 1;
}

static int llrawproc_normalize_chroma_smooth_method(int method)
{
    if (method < CS_OFF || method > CS_5x5)
    {
        return CS_OFF;
    }
    return method;
}

static int llrawproc_analysis_chroma_smooth_method(int shared_method,
                                                   int isolated_analysis)
{
    if (isolated_analysis
     && g_llrawproc_analysis_chroma_smooth_override_enabled)
    {
        return g_llrawproc_analysis_chroma_smooth_override;
    }
    return shared_method;
}

/* Diagnostic-only escape hatch: set MLVAPP_DISABLE_DUALISO_PLAYBACK_MEAN23_OVERRIDE=1
 * to make applyLLRawProcObject ignore the diso_playback_force_mean23 field
 * and let the receipt's diso_averaging flow through untouched. This is the
 * peer of MLVAPP_PROFILE_DISABLE_DUALISO_OVERRIDE (which exists on the GUI
 * side at platform/qt/DualIsoPlaybackPolicy.h:24-43); both are intended for
 * A/B harness runs where we want to measure the cost of the override
 * itself. NOT for production playback.
 *
 * Cached after first read so the per-frame fast-path stays branchless;
 * tests reset it via llrpReinitMean23OverrideDispatchForTesting() (mirrors
 * dualisoHqReinitDispatchForTesting at dualiso.c). */
static int g_dualiso_playback_mean23_override_env_cache = -1;

static void llrawproc_fill_unmeasured_full20bit_timing(dualiso_full20bit_timing_t * t)
{
    memset(t, 0, sizeof(*t));
    t->interp_method = -1;
    t->final_blend_probe_mode = -1;
    t->path_kind = DUALISO_FULL20_PATH_NONE;
    t->pattern_source = DUALISO_FULL20_PATTERN_SOURCE_NONE;
}

static void llrawproc_reset_dual_iso_full20bit_timing(void)
{
    llrawproc_fill_unmeasured_full20bit_timing(&g_llrawproc_last_dual_iso_full20bit_timing);
}

static int dualiso_playback_mean23_override_disabled_via_env(void)
{
    if (g_dualiso_playback_mean23_override_env_cache < 0)
    {
        const char * v = getenv("MLVAPP_DISABLE_DUALISO_PLAYBACK_MEAN23_OVERRIDE");
        if (v && *v && strcmp(v, "0") != 0
                  && strcmp(v, "false") != 0
                  && strcmp(v, "FALSE") != 0
                  && strcmp(v, "False") != 0)
        {
            g_dualiso_playback_mean23_override_env_cache = 1;
        }
        else
        {
            g_dualiso_playback_mean23_override_env_cache = 0;
        }
    }
    return g_dualiso_playback_mean23_override_env_cache;
}

/* Test-only hook: force re-evaluation of the env-disable cache from the
 * current process env. Mirrors dualisoHqReinitDispatchForTesting. Not in
 * the public header; tests forward-declare it. */
int llrpReinitMean23OverrideDispatchForTesting(void);
int llrpReinitMean23OverrideDispatchForTesting(void)
{
    g_dualiso_playback_mean23_override_env_cache = -1;
    return dualiso_playback_mean23_override_disabled_via_env();
}

/* Phase E5: peer of MLVAPP_DISABLE_DUALISO_PLAYBACK_MEAN23_OVERRIDE for the
 * scale-aware alias_map downgrade. The downgrade is opt-in (default OFF)
 * at the GUI policy layer, so this env-disable is mostly a symmetry tool
 * — set MLVAPP_DISABLE_ALIAS_MAP_DOWNGRADE_OVERRIDE=1 to make the
 * per-frame fast-path treat diso_playback_force_disable_alias_map as if it
 * were 0, even when the GUI policy has flipped it on (e.g. via the
 * MLVAPP_PLAYBACK_DOWNGRADE_ALIAS_MAP_AT_SCALE=1 opt-in). Useful for
 * headless A/B harnesses that want to force the field on for cache-key
 * tests but still measure the full receipt-authored pipeline cost.
 *
 * Cache reset hook for tests: llrpReinitKeepHeavyStagesAtScaleDispatchForTesting. */
static int g_dualiso_playback_disable_alias_map_downgrade_env_cache = -1;

static int dualiso_playback_alias_map_downgrade_disabled_via_env(void)
{
    if (g_dualiso_playback_disable_alias_map_downgrade_env_cache < 0)
    {
        const char * v = getenv("MLVAPP_DISABLE_ALIAS_MAP_DOWNGRADE_OVERRIDE");
        if (v && *v && strcmp(v, "0") != 0
                  && strcmp(v, "false") != 0
                  && strcmp(v, "FALSE") != 0
                  && strcmp(v, "False") != 0)
        {
            g_dualiso_playback_disable_alias_map_downgrade_env_cache = 1;
        }
        else
        {
            g_dualiso_playback_disable_alias_map_downgrade_env_cache = 0;
        }
    }
    return g_dualiso_playback_disable_alias_map_downgrade_env_cache;
}

int llrpReinitKeepHeavyStagesAtScaleDispatchForTesting(void);
int llrpReinitKeepHeavyStagesAtScaleDispatchForTesting(void)
{
    g_dualiso_playback_disable_alias_map_downgrade_env_cache = -1;
    return dualiso_playback_alias_map_downgrade_disabled_via_env();
}

static int llrawproc_env_truthy_value(const char * v)
{
    return v && *v
        && strcmp(v, "0") != 0
        && strcmp(v, "false") != 0
        && strcmp(v, "FALSE") != 0
        && strcmp(v, "False") != 0;
}

static int llrawproc_gpu_export_enabled(void)
{
    return llrawproc_env_truthy_value(getenv("MLVAPP_GPU_EXPORT"));
}

static int llrawproc_gpu_export_trusted_enabled(void)
{
    return llrawproc_env_truthy_value(getenv("MLVAPP_GPU_EXPORT_TRUSTED"));
}

static MLV_THREAD_LOCAL int g_llrawproc_gpu_playback_recon_allowed = 0;
static MLV_THREAD_LOCAL int g_llrawproc_gpu_playback_texture_present_preferred = 0;
static MLV_THREAD_LOCAL int g_llrawproc_gpu_playback_texture_prepare_only_allowed = 0;
static MLV_THREAD_LOCAL llrpGpuPlaybackPreuploadObserver_t g_llrawproc_preupload_observer = NULL;

void llrpSetGpuPlaybackPreuploadObserverForTesting(llrpGpuPlaybackPreuploadObserver_t observer)
{
    g_llrawproc_preupload_observer = observer;
}

static int llrawproc_observe_preupload_for_testing(uint64_t frame_id,
                                                  const uint16_t * input,
                                                  size_t bytes)
{
    if (g_llrawproc_preupload_observer && input && bytes
     && llrpGpuPlaybackReconFrameToken(frame_id) != 0
     && llrawproc_env_truthy_value(getenv("MLVAPP_GPU_PLAYBACK_RECON_ASYNC_H2D")))
    {
        g_llrawproc_preupload_observer(frame_id, input, bytes);
        return 1;
    }
    return 0;
}

void llrpSetGpuPlaybackReconAllowedForCurrentThread(int enabled);
void llrpSetGpuPlaybackReconAllowedForCurrentThread(int enabled)
{
    g_llrawproc_gpu_playback_recon_allowed = enabled != 0;
}

void llrpSetGpuPlaybackReconTexturePresentPreferredForCurrentThread(int enabled);
void llrpSetGpuPlaybackReconTexturePresentPreferredForCurrentThread(int enabled)
{
    g_llrawproc_gpu_playback_texture_present_preferred = enabled != 0;
}

void llrpSetGpuPlaybackReconTexturePrepareOnlyForCurrentThread(int enabled);
void llrpSetGpuPlaybackReconTexturePrepareOnlyForCurrentThread(int enabled)
{
    g_llrawproc_gpu_playback_texture_prepare_only_allowed = enabled != 0;
}

static MLV_THREAD_LOCAL int g_open_gl_recon_route = 0;

int llrpSetOpenGlReconRouteForCurrentThread(int route)
{
    const int previous = g_open_gl_recon_route;
    g_open_gl_recon_route = route;
    return previous;
}

int llrpOpenGlReconRouteForCurrentThread(void)
{
    return g_open_gl_recon_route;
}

static int llrawproc_gpu_playback_recon_enabled(void)
{
    if(llrpGpuCudaSuppressed()) return 0;
    if (g_open_gl_recon_route)
        return g_open_gl_recon_route > 0
            && g_llrawproc_gpu_playback_recon_allowed
            && g_llrawproc_gpu_playback_texture_prepare_only_allowed
            && g_llrawproc_gpu_playback_texture_present_preferred;
    return g_llrawproc_gpu_playback_recon_allowed
        && llrawproc_env_truthy_value(getenv("MLVAPP_GPU_PLAYBACK_RECON"));
}

static int llrawproc_gpu_playback_retain_device_output_enabled(void)
{
    return !g_open_gl_recon_route && llrawproc_env_truthy_value(
        getenv("MLVAPP_GPU_PLAYBACK_RECON_RETAIN_DEVICE_OUTPUT"));
}

static int llrawproc_gpu_playback_recon_output_validation_enabled(void)
{
    return llrawproc_env_truthy_value(
        getenv("MLVAPP_GPU_PLAYBACK_RECON_VALIDATE_OUTPUT"));
}

static MLV_THREAD_LOCAL int g_llrawproc_gpu_export_last_run_attempted = 0;
static MLV_THREAD_LOCAL int g_llrawproc_gpu_export_last_run_rc = 0;
static MLV_THREAD_LOCAL int g_llrawproc_gpu_export_last_replaced = 0;
static MLV_THREAD_LOCAL int g_llrawproc_gpu_export_last_trusted = 0;
static MLV_THREAD_LOCAL int g_llrawproc_gpu_export_last_mismatch = 0;
static MLV_THREAD_LOCAL int g_llrawproc_gpu_export_last_apply_dither = 0;
static MLV_THREAD_LOCAL int g_llrawproc_gpu_export_last_allocated_bytes_valid = 0;
static MLV_THREAD_LOCAL uint64_t g_llrawproc_gpu_export_last_allocated_bytes = 0;
static MLV_THREAD_LOCAL int g_llrawproc_gpu_export_last_skip_code = LLRP_GPU_EXPORT_SKIP_NONE;
static MLV_THREAD_LOCAL unsigned long long g_llrawproc_gpu_export_last_mismatch_count = 0;
static MLV_THREAD_LOCAL unsigned long long g_llrawproc_gpu_export_last_mismatch_first_index = 0;
static MLV_THREAD_LOCAL int g_llrawproc_gpu_export_last_mismatch_first_cpu = 0;
static MLV_THREAD_LOCAL int g_llrawproc_gpu_export_last_mismatch_first_gpu = 0;
static MLV_THREAD_LOCAL int g_llrawproc_gpu_export_last_mismatch_max_abs = 0;
static MLV_THREAD_LOCAL int g_llrawproc_gpu_playback_last_run_attempted = 0;
static MLV_THREAD_LOCAL int g_llrawproc_gpu_playback_last_run_rc = 0;
static MLV_THREAD_LOCAL int g_llrawproc_gpu_playback_last_used = 0;
static MLV_THREAD_LOCAL int g_llrawproc_gpu_playback_last_state_valid = 0;
static MLV_THREAD_LOCAL int g_llrawproc_gpu_playback_last_prepare_only = 0;
static MLV_THREAD_LOCAL dualiso_gpu_recon_state_t g_llrawproc_gpu_playback_last_prepared_state = {0};
static MLV_THREAD_LOCAL uint16_t *g_llrawproc_gpu_playback_last_input_bayer16 = NULL;
static MLV_THREAD_LOCAL size_t g_llrawproc_gpu_playback_last_input_words = 0;
static MLV_THREAD_LOCAL llrpGpuPlaybackRetainedDeviceBayer16_t
    g_llrawproc_gpu_playback_last_retained_device_bayer16 = {0};
/* Populated ONLY from the timing_out of a run_backend() call made HERE, on
 * the render worker thread, inside applyLLRawProcObjectWorker (the retained-
 * device and synchronous-CPU16 playback paths below) -- read back on the
 * SAME thread, synchronously, by insertGpuPlaybackReconRunTelemetry()
 * (RenderFrameThread.cpp) right after this function returns. This is NOT the
 * cross-thread ambient token removed elsewhere in this file: writer and
 * reader are provably the same thread for the lifetime of one frame. */
static MLV_THREAD_LOCAL llrpGpuPlaybackReconPreuploadStatus_t
    g_llrawproc_gpu_playback_last_preupload_status = {0};
/* PLAYBACK-STARTUP-WAIT-S1-RECON-WARM-RUN-1: the wall time run_backend() already measures for its set_clip / set_luts
 * calls, kept for the calling thread (0 when the run needed neither). Read only by the paused warm run's log line. */
static MLV_THREAD_LOCAL double g_llrawproc_gpu_last_set_clip_ms = 0.0;
static MLV_THREAD_LOCAL double g_llrawproc_gpu_last_set_luts_ms = 0.0;
/* EXPORT-PROFILE-GPU-RECON-CACHE-COUNTERS-1: the configure outcome of the calling thread's latest run_backend() call
 * (any route), reset at its entry like the two timings above and set at its final return, after every post-unlock
 * callback (a run nested in one cannot overwrite it). The export route copies it right after its own run
 * into g_llrawproc_gpu_export_last_configure, so a later playback run on the thread never changes what an export
 * frame reports. Independent of the process-wide configure counts and their take-and-clear (playback warm gate). */
typedef struct
{
    int evaluated;
    int set_iso_pattern;
    int set_clip_reason;    /* llrpGpuReconSetClipReason_t */
    int set_luts;
    int set_notch;          /* set_reduced_iso_notch was called */
    int failed;
} llrawprocGpuReconConfigureOutcome_t;
static MLV_THREAD_LOCAL llrawprocGpuReconConfigureOutcome_t g_llrawproc_gpu_last_run_configure_outcome = {0};
static MLV_THREAD_LOCAL llrawprocGpuReconConfigureOutcome_t g_llrawproc_gpu_export_last_configure = {0};

static void llrawproc_gpu_export_reset_last_run_state(void)
{
    memset(&g_llrawproc_gpu_export_last_configure, 0, sizeof(g_llrawproc_gpu_export_last_configure));
    g_llrawproc_gpu_export_last_run_attempted = 0;
    g_llrawproc_gpu_export_last_run_rc = 0;
    g_llrawproc_gpu_export_last_replaced = 0;
    g_llrawproc_gpu_export_last_trusted = 0;
    g_llrawproc_gpu_export_last_mismatch = 0;
    g_llrawproc_gpu_export_last_apply_dither = 0;
    g_llrawproc_gpu_export_last_allocated_bytes_valid = 0;
    g_llrawproc_gpu_export_last_allocated_bytes = 0;
    g_llrawproc_gpu_export_last_skip_code = LLRP_GPU_EXPORT_SKIP_NONE;
    g_llrawproc_gpu_export_last_mismatch_count = 0;
    g_llrawproc_gpu_export_last_mismatch_first_index = 0;
    g_llrawproc_gpu_export_last_mismatch_first_cpu = 0;
    g_llrawproc_gpu_export_last_mismatch_first_gpu = 0;
    g_llrawproc_gpu_export_last_mismatch_max_abs = 0;
}

static void llrawproc_gpu_export_set_skip_code(int skip_code)
{
    if(!g_llrawproc_gpu_export_last_run_attempted)
    {
        g_llrawproc_gpu_export_last_skip_code = skip_code;
    }
}

static void llrawproc_gpu_playback_reset_last_run_state(void)
{
    g_llrawproc_gpu_playback_last_run_attempted = 0;
    g_llrawproc_gpu_playback_last_run_rc = 0;
    g_llrawproc_gpu_playback_last_used = 0;
    g_llrawproc_gpu_playback_last_state_valid = 0;
    g_llrawproc_gpu_playback_last_prepare_only = 0;
    memset(&g_llrawproc_gpu_playback_last_prepared_state, 0,
           sizeof(g_llrawproc_gpu_playback_last_prepared_state));
    if(g_llrawproc_gpu_playback_last_input_bayer16)
    {
        free(g_llrawproc_gpu_playback_last_input_bayer16);
        g_llrawproc_gpu_playback_last_input_bayer16 = NULL;
    }
    g_llrawproc_gpu_playback_last_input_words = 0;
    memset(&g_llrawproc_gpu_playback_last_retained_device_bayer16,
           0,
           sizeof(g_llrawproc_gpu_playback_last_retained_device_bayer16));
    memset(&g_llrawproc_gpu_playback_last_preupload_status,
           0,
           sizeof(g_llrawproc_gpu_playback_last_preupload_status));
}

static int llrawproc_gpu_playback_take_last_input_bayer16(uint16_t * owned_input,
                                                          size_t input_words)
{
    if(!owned_input || input_words == 0)
    {
        if(g_llrawproc_gpu_playback_last_input_bayer16)
        {
            free(g_llrawproc_gpu_playback_last_input_bayer16);
            g_llrawproc_gpu_playback_last_input_bayer16 = NULL;
        }
        g_llrawproc_gpu_playback_last_input_words = 0;
        return 0;
    }

    if(g_llrawproc_gpu_playback_last_input_bayer16)
    {
        free(g_llrawproc_gpu_playback_last_input_bayer16);
    }
    g_llrawproc_gpu_playback_last_input_bayer16 = owned_input;
    g_llrawproc_gpu_playback_last_input_words = input_words;
    return 1;
}

int llrpResetGpuExportRunForTesting(void);
int llrpResetGpuExportRunForTesting(void)
{
    llrawproc_gpu_export_reset_last_run_state();
    return 1;
}

int llrpResetGpuPlaybackReconRunForTesting(void);
int llrpResetGpuPlaybackReconRunForTesting(void)
{
    llrawproc_gpu_playback_reset_last_run_state();
    return 1;
}

/* PLAYBACK-STARTUP-WAIT-S1-RECON-WARM-RUN-1: this thread's last-run playback recon state, moved aside for the paused
 * warm run and put back after it (llrawproc.h). The owned input copy moves with it, so neither side frees the other's. */
typedef struct
{
    int run_attempted;
    int run_rc;
    int used;
    int state_valid;
    int prepare_only;
    dualiso_gpu_recon_state_t prepared_state;
    uint16_t * input_bayer16;
    size_t input_words;
    llrpGpuPlaybackRetainedDeviceBayer16_t retained_device_bayer16;
    llrpGpuPlaybackReconPreuploadStatus_t preupload_status;
} llrawprocGpuPlaybackLastRunSnapshot_t;

void * llrpGpuPlaybackReconSaveLastRunState(void)
{
    llrawprocGpuPlaybackLastRunSnapshot_t * snapshot =
        (llrawprocGpuPlaybackLastRunSnapshot_t *)calloc(1, sizeof(*snapshot));
    if(!snapshot) return NULL;
    snapshot->run_attempted = g_llrawproc_gpu_playback_last_run_attempted;
    snapshot->run_rc = g_llrawproc_gpu_playback_last_run_rc;
    snapshot->used = g_llrawproc_gpu_playback_last_used;
    snapshot->state_valid = g_llrawproc_gpu_playback_last_state_valid;
    snapshot->prepare_only = g_llrawproc_gpu_playback_last_prepare_only;
    snapshot->prepared_state = g_llrawproc_gpu_playback_last_prepared_state;
    snapshot->input_bayer16 = g_llrawproc_gpu_playback_last_input_bayer16;
    snapshot->input_words = g_llrawproc_gpu_playback_last_input_words;
    snapshot->retained_device_bayer16 = g_llrawproc_gpu_playback_last_retained_device_bayer16;
    snapshot->preupload_status = g_llrawproc_gpu_playback_last_preupload_status;
    /* the snapshot owns the input copy now; the reset below must not free it */
    g_llrawproc_gpu_playback_last_input_bayer16 = NULL;
    g_llrawproc_gpu_playback_last_input_words = 0;
    llrawproc_gpu_playback_reset_last_run_state();
    return snapshot;
}

void llrpGpuPlaybackReconRestoreLastRunState(void * snapshot_handle)
{
    llrawprocGpuPlaybackLastRunSnapshot_t * snapshot =
        (llrawprocGpuPlaybackLastRunSnapshot_t *)snapshot_handle;
    /* drop what the warm left (frees its owned input copy) */
    llrawproc_gpu_playback_reset_last_run_state();
    if(!snapshot) return;
    g_llrawproc_gpu_playback_last_run_attempted = snapshot->run_attempted;
    g_llrawproc_gpu_playback_last_run_rc = snapshot->run_rc;
    g_llrawproc_gpu_playback_last_used = snapshot->used;
    g_llrawproc_gpu_playback_last_state_valid = snapshot->state_valid;
    g_llrawproc_gpu_playback_last_prepare_only = snapshot->prepare_only;
    g_llrawproc_gpu_playback_last_prepared_state = snapshot->prepared_state;
    g_llrawproc_gpu_playback_last_input_bayer16 = snapshot->input_bayer16;
    g_llrawproc_gpu_playback_last_input_words = snapshot->input_words;
    g_llrawproc_gpu_playback_last_retained_device_bayer16 = snapshot->retained_device_bayer16;
    g_llrawproc_gpu_playback_last_preupload_status = snapshot->preupload_status;
    free(snapshot);
}

double llrpGpuPlaybackReconLastSetClipMilliseconds(void)
{
    return g_llrawproc_gpu_last_set_clip_ms;
}

double llrpGpuPlaybackReconLastSetLutsMilliseconds(void)
{
    return g_llrawproc_gpu_last_set_luts_ms;
}

int llrpGpuExportLastRunAttemptedForTesting(void);
int llrpGpuExportLastRunAttemptedForTesting(void)
{
    return g_llrawproc_gpu_export_last_run_attempted;
}

int llrpGpuExportLastRunRcForTesting(void);
int llrpGpuExportLastRunRcForTesting(void)
{
    return g_llrawproc_gpu_export_last_run_rc;
}

int llrpGpuExportLastReplacedForTesting(void);
int llrpGpuExportLastReplacedForTesting(void)
{
    return g_llrawproc_gpu_export_last_replaced;
}

int llrpGpuExportLastTrustedForTesting(void);
int llrpGpuExportLastTrustedForTesting(void)
{
    return g_llrawproc_gpu_export_last_trusted;
}

int llrpGpuExportLastMismatchForTesting(void);
int llrpGpuExportLastMismatchForTesting(void)
{
    return g_llrawproc_gpu_export_last_mismatch;
}

int llrpGpuExportLastApplyDitherForTesting(void);
int llrpGpuExportLastApplyDitherForTesting(void)
{
    return g_llrawproc_gpu_export_last_apply_dither;
}

unsigned long long llrpGpuExportLastMismatchCountForTesting(void);
unsigned long long llrpGpuExportLastMismatchCountForTesting(void)
{
    return g_llrawproc_gpu_export_last_mismatch_count;
}

unsigned long long llrpGpuExportLastMismatchFirstIndexForTesting(void);
unsigned long long llrpGpuExportLastMismatchFirstIndexForTesting(void)
{
    return g_llrawproc_gpu_export_last_mismatch_first_index;
}

int llrpGpuExportLastMismatchFirstCpuForTesting(void);
int llrpGpuExportLastMismatchFirstCpuForTesting(void)
{
    return g_llrawproc_gpu_export_last_mismatch_first_cpu;
}

int llrpGpuExportLastMismatchFirstGpuForTesting(void);
int llrpGpuExportLastMismatchFirstGpuForTesting(void)
{
    return g_llrawproc_gpu_export_last_mismatch_first_gpu;
}

int llrpGpuExportLastMismatchMaxAbsForTesting(void);
int llrpGpuExportLastMismatchMaxAbsForTesting(void)
{
    return g_llrawproc_gpu_export_last_mismatch_max_abs;
}

int llrpGpuExportLastSkipCodeForTesting(void);
int llrpGpuExportLastSkipCodeForTesting(void)
{
    return g_llrawproc_gpu_export_last_skip_code;
}

/* DUALISO-GPU-AMAZE-INTERP-EXPORT-1 r1: the skip code for an export frame whose GPU
 * recon state was refused or not captured. The CUDA recon admits interp_method 1
 * (DISOI_MEAN23) only (diso_prepare_gpu_recon_state, dualiso.c:7320, and the state
 * capture, dualiso.c:6881), so under any other EFFECTIVE interpolation (the
 * diso_averaging local after the playback Mean23 override) the refusal is the
 * interpolation's and is reported as unsupported_interpolation. Under Mean23 the
 * caller's code is kept (fullres off, chroma above 2x2, a failed match, ...).
 * Reporting only: it never changes which frames reach the GPU.
 * DUALISO-GPU-AMAZE-RECON-CUDA-1: an export frame may now run AMaZE on the GPU when AMaZE is
 * admitted (llrawproc_gpu_export_amaze_admitted), so the code names the interpolation only when
 * it was NOT admitted; an admitted AMaZE frame whose state was refused keeps the caller's code. */
static int llrawproc_gpu_export_refused_state_skip_code(int interp_method,
                                                        int amaze_admitted,
                                                        int refused_code)
{
    if(interp_method == DISOI_MEAN23) return refused_code;
    if(interp_method == DISOI_AMAZE && amaze_admitted) return refused_code;
    return LLRP_GPU_EXPORT_SKIP_UNSUPPORTED_INTERPOLATION;
}

int llrpGpuExportReconStateSkipCodeForTesting(int interp_method);
int llrpGpuExportReconStateSkipCodeForTesting(int interp_method)
{
    return llrawproc_gpu_export_refused_state_skip_code(
        interp_method, 0, LLRP_GPU_EXPORT_SKIP_INVALID_RECON_STATE);
}

int llrpGpuExportReconStateSkipCodeAdmittedForTesting(int interp_method, int amaze_admitted);
int llrpGpuExportReconStateSkipCodeAdmittedForTesting(int interp_method, int amaze_admitted)
{
    return llrawproc_gpu_export_refused_state_skip_code(
        interp_method, amaze_admitted, LLRP_GPU_EXPORT_SKIP_INVALID_RECON_STATE);
}

/* DUALISO-GPU-AMAZE-RECON-CUDA-1: MLVAPP_GPU_EXPORT_AMAZE is the kill switch. r5 (fable/opus r4
 * note): it trips on the same false spellings as MLVAPP_GPU_EXPORT ("0", "false", "FALSE", "False");
 * unset or empty leaves AMaZE admissible. Read per frame: the export reads its other switches per frame. */
static int llrawproc_gpu_export_amaze_env_allows(void)
{
    const char * v = getenv("MLVAPP_GPU_EXPORT_AMAZE");
    return !v || !*v || llrawproc_env_truthy_value(v);
}

int llrpGpuPlaybackReconLastRunAttemptedForTesting(void);
int llrpGpuPlaybackReconLastRunAttemptedForTesting(void)
{
    return g_llrawproc_gpu_playback_last_run_attempted;
}

int llrpGpuPlaybackReconLastRunRcForTesting(void);
int llrpGpuPlaybackReconLastRunRcForTesting(void)
{
    return g_llrawproc_gpu_playback_last_run_rc;
}

int llrpGpuPlaybackReconLastUsedForTesting(void);
int llrpGpuPlaybackReconLastUsedForTesting(void)
{
    return g_llrawproc_gpu_playback_last_used;
}

/* CPU-DEBAYERED16-REUSE-PHASE3-RECON-1 r3: stands in for a CUDA playback recon
 * on this thread, so the recon-provenance handoff can be tested on a host with
 * no CUDA device. */
void llrpSetGpuPlaybackReconLastUsedForTesting(int used);
void llrpSetGpuPlaybackReconLastUsedForTesting(int used)
{
    g_llrawproc_gpu_playback_last_used = used ? 1 : 0;
}

int llrpGpuPlaybackReconLastStateValidForTesting(void);
int llrpGpuPlaybackReconLastStateValidForTesting(void)
{
    return g_llrawproc_gpu_playback_last_state_valid;
}

int llrpGpuPlaybackReconLastPrepareOnlyForTesting(void);
int llrpGpuPlaybackReconLastPrepareOnlyForTesting(void)
{
    return g_llrawproc_gpu_playback_last_prepare_only;
}

/* Render-worker-thread-only preupload status: see the comment on
 * g_llrawproc_gpu_playback_last_preupload_status above. Despite the
 * "-ForTesting" naming convention shared with this file's other same-thread
 * accessors, this one has a real caller: RenderFrameThread.cpp reads it,
 * same-thread, immediately after applyLLRawProcObjectWorker() returns. */
int llrpGpuPlaybackReconLastPreuploadStatusForTesting(
    llrpGpuPlaybackReconPreuploadStatus_t * status);
int llrpGpuPlaybackReconLastPreuploadStatusForTesting(
    llrpGpuPlaybackReconPreuploadStatus_t * status)
{
    if(!status) return 0;
    *status = g_llrawproc_gpu_playback_last_preupload_status;
    return status->available;
}

static void llrawproc_gpu_playback_public_state_from_dualiso(
    const dualiso_gpu_recon_state_t * state,
    llrpGpuPlaybackReconState_t * out)
{
    if(!out) return;
    memset(out, 0, sizeof(*out));
    if(!state || !state->valid) return;

    out->valid = state->valid;
    out->width = state->width;
    out->height = state->height;
    out->black_level = state->black_level;
    out->white_level = state->white_level;
    out->white_darkened = state->white_darkened;
    out->black_delta = state->black_delta;
    out->ev_correction = state->ev_correction;
    out->dark_noise = state->dark_noise;
    out->interp_method = state->interp_method;
    out->use_alias_map = state->use_alias_map;
    out->use_fullres = state->use_fullres;
    out->chroma_smooth_method = state->chroma_smooth_method;
    out->playback_preview_scale_factor = state->playback_preview_scale_factor;
    memcpy(out->is_bright, state->is_bright, sizeof(out->is_bright));
    out->raw2ev = state->raw2ev;
    out->ev2raw = state->ev2raw;
    out->mix_curve = state->mix_curve;
    out->fullres_curve = state->fullres_curve;
    out->randn05 = state->randn05;
    out->apply_dither = state->apply_dither;
    out->reduced_iso_notch = state->reduced_iso_notch ? 1 : 0;
    out->lut_generation = state->lut_generation;
}

static int llrawproc_gpu_playback_dualiso_state_from_public(
    const llrpGpuPlaybackReconState_t * state,
    dualiso_gpu_recon_state_t * out)
{
    if(!out) return 0;
    memset(out, 0, sizeof(*out));
    if(!state || !state->valid) return 0;
    if(state->width <= 0 || state->height <= 0) return 0;
    if(!state->raw2ev || !state->ev2raw || !state->mix_curve || !state->fullres_curve) return 0;
    if(state->apply_dither && !state->randn05) return 0;

    out->valid = state->valid;
    out->width = state->width;
    out->height = state->height;
    out->black_level = state->black_level;
    out->white_level = state->white_level;
    out->white_darkened = state->white_darkened;
    out->black_delta = state->black_delta;
    out->ev_correction = state->ev_correction;
    out->dark_noise = state->dark_noise;
    out->interp_method = state->interp_method;
    out->use_alias_map = state->use_alias_map;
    out->use_fullres = state->use_fullres;
    out->chroma_smooth_method = state->chroma_smooth_method;
    out->playback_preview_scale_factor = state->playback_preview_scale_factor;
    memcpy(out->is_bright, state->is_bright, sizeof(out->is_bright));
    out->raw2ev = state->raw2ev;
    out->ev2raw = state->ev2raw;
    out->mix_curve = state->mix_curve;
    out->fullres_curve = state->fullres_curve;
    out->randn05 = state->randn05;
    out->apply_dither = state->apply_dither;
    out->reduced_iso_notch = state->reduced_iso_notch ? 1 : 0;
    out->lut_generation = state->lut_generation;
    return 1;
}

static int llrawproc_gpu_playback_recon_state_matches_validated_config(
    const dualiso_gpu_recon_state_t * state)
{
    if(!state || !state->valid) return 0;

    /* The no-readback playback path is admitted ONLY for the proven HQ
     * (high-quality) recon config class:
     *   interp_method == 1 (Mean23, DISOI_MEAN23), use_alias_map == 0 or 1, use_fullres == 1,
     *   chroma_smooth_method == 0 or 1 (off or 2x2).
     * Any other config (AMaZE interp_method 0, invalid alias flag, fullres off, or
     * unsupported chroma smoothing) is unproven for the no-readback bridge and
     * must stay fail-closed so the CPU readback path is used instead. */
    if(state->interp_method != 1) return 0;
    if(state->use_alias_map != 0 && state->use_alias_map != 1) return 0;
    if(state->use_fullres != 1) return 0;
    if(state->chroma_smooth_method < 0 || state->chroma_smooth_method > 1) return 0;
    if(g_open_gl_recon_route && state->chroma_smooth_method != 0) return 0;

    /* Within the HQ-config class, admit by DEFAULT for arbitrary
     * is_bright / ev_correction / black_delta. These vary per clip
     * (auto-correction, exposure matching) and were proven 0-LSB vs the CPU
     * oracle for the live M16-1327 non-base state: cuda_recon_parity passes
     * 0 LSB at every stage for the exact live levels/ev, and the 4090
     * end-to-end run showed the no-readback GL texture == the recon-output
     * bayer oracle 0 LSB (gl_oracle_match=1, mismatch 0). The earlier
     * base-config-only restriction (black_delta==0, |ev|==3.0,
     * is_bright=={1,1,0,0}) was a validation-conservatism gate, not a
     * correctness boundary.
     *
     * NOTE: the legacy diagnostic env MLVAPP_GPU_PLAYBACK_RECON_ALLOW_ANY_HQ_STATE
     * is now a no-op superset -- the HQ class it used to gate is admitted by
     * default, so reaching this point already implies admission. */
    return 1;
}

int llrpGpuPlaybackReconGetLastPreparedState(llrpGpuPlaybackReconState_t * state);
int llrpGpuPlaybackReconGetLastPreparedState(llrpGpuPlaybackReconState_t * state)
{
    llrawproc_gpu_playback_public_state_from_dualiso(
        &g_llrawproc_gpu_playback_last_prepared_state,
        state);
    return state && state->valid;
}

size_t llrpGpuPlaybackReconGetLastInputBayer16(uint16_t * output,
                                               size_t output_words);
size_t llrpGpuPlaybackReconGetLastInputBayer16(uint16_t * output,
                                               size_t output_words)
{
    const size_t words = g_llrawproc_gpu_playback_last_input_words;
    if(!output || output_words == 0 || !g_llrawproc_gpu_playback_last_input_bayer16)
    {
        return words;
    }
    if(output_words < words)
    {
        return words;
    }
    memcpy(output,
           g_llrawproc_gpu_playback_last_input_bayer16,
           words * sizeof(uint16_t));
    return words;
}

int llrpGpuPlaybackReconGetLastRetainedDeviceBayer16(
    llrpGpuPlaybackRetainedDeviceBayer16_t * retained_out);
int llrpGpuPlaybackReconGetLastRetainedDeviceBayer16(
    llrpGpuPlaybackRetainedDeviceBayer16_t * retained_out)
{
    if(!retained_out) return 0;
    *retained_out = g_llrawproc_gpu_playback_last_retained_device_bayer16;
    return retained_out->valid
        && retained_out->device_bayer16
        && retained_out->width > 0
        && retained_out->height > 0
        && retained_out->token != 0;
}

void llrpGetLastGpuExportTelemetry(llrpGpuExportTelemetry_t * telemetry)
{
    if(!telemetry) return;
    memset(telemetry, 0, sizeof(*telemetry));
    telemetry->attempted = g_llrawproc_gpu_export_last_run_attempted;
    telemetry->rc = g_llrawproc_gpu_export_last_run_rc;
    telemetry->replaced = g_llrawproc_gpu_export_last_replaced;
    telemetry->trusted = g_llrawproc_gpu_export_last_trusted;
    telemetry->allocated_bytes_valid =
        g_llrawproc_gpu_export_last_allocated_bytes_valid;
    telemetry->allocated_bytes = g_llrawproc_gpu_export_last_allocated_bytes;
    telemetry->skip_code = g_llrawproc_gpu_export_last_skip_code;
    telemetry->configure_evaluated = g_llrawproc_gpu_export_last_configure.evaluated;
    telemetry->set_iso_pattern = g_llrawproc_gpu_export_last_configure.set_iso_pattern;
    telemetry->set_clip_reason = g_llrawproc_gpu_export_last_configure.set_clip_reason;
    telemetry->set_luts = g_llrawproc_gpu_export_last_configure.set_luts;
    telemetry->configure_failed = g_llrawproc_gpu_export_last_configure.failed;
    telemetry->set_reduced_iso_notch = g_llrawproc_gpu_export_last_configure.set_notch;
    telemetry->cache_hit = telemetry->configure_evaluated
        && !telemetry->set_iso_pattern
        && telemetry->set_clip_reason == LLRP_GPU_RECON_SET_CLIP_REASON_NONE
        && !telemetry->set_luts
        && !telemetry->set_reduced_iso_notch;
}

#if defined(_WIN32)
typedef igpu_recon_backend* (*llrawproc_gpu_create_fn)(const char*);
typedef void (*llrawproc_gpu_destroy_fn)(igpu_recon_backend*);
typedef int (*llrawproc_gpu_abi_version_fn)(igpu_recon_backend*);
typedef const char* (*llrawproc_gpu_describe_fn)(igpu_recon_backend*);
typedef int (*llrawproc_gpu_set_clip_fn)(igpu_recon_backend*, const igpu_recon_clip_t*);
typedef int (*llrawproc_gpu_set_luts_fn)(igpu_recon_backend*, const igpu_recon_luts_t*);
typedef int (*llrawproc_gpu_run_fn)(igpu_recon_backend*,
                                    const igpu_recon_frame_t*,
                                    const uint16_t*,
                                    igpu_recon_out_kind,
                                    uint16_t*,
                                    unsigned int);
typedef int (*llrawproc_gpu_preupload_frame_fn)(igpu_recon_backend*,
                                                uint64_t,
                                                const uint16_t*,
                                                size_t,
                                                int);
typedef int (*llrawproc_gpu_run_preuploaded_fn)(igpu_recon_backend*,
                                                uint64_t,
                                                const igpu_recon_frame_t*,
                                                const uint16_t*,
                                                igpu_recon_out_kind,
                                                uint16_t*,
                                                unsigned int);
typedef int (*llrawproc_gpu_last_preupload_status_fn)(
    igpu_recon_backend*,
    igpu_recon_preupload_status_t*);
typedef int (*llrawproc_gpu_last_timing_fn)(igpu_recon_backend*, igpu_recon_timing_t*);
typedef int (*llrawproc_gpu_last_device_output_fn)(igpu_recon_backend*,
                                                   const uint16_t**,
                                                   int*,
                                                   int*);
typedef int (*llrawproc_gpu_retain_last_device_output_fn)(igpu_recon_backend*,
                                                          const uint16_t**,
                                                          int*,
                                                          int*,
                                                          uint64_t*);
typedef int (*llrawproc_gpu_release_retained_device_output_fn)(igpu_recon_backend*,
                                                               uint64_t);
typedef int (*llrawproc_gpu_copy_last_device_output_to_gl_texture_fn)(
    igpu_recon_backend*,
    unsigned int);
typedef int (*llrawproc_gpu_allocated_bytes_fn)(igpu_recon_backend*, uint64_t*);
typedef int (*llrawproc_gpu_reset_gl_texture_resources_fn)(igpu_recon_backend*);
typedef int (*llrawproc_gpu_set_reduced_iso_notch_fn)(igpu_recon_backend*, int);
/* DUALISO-CONFIGURE-CACHE-1: optional igpu_recon_set_iso_pattern (store-only pattern update). */
typedef int (*llrawproc_gpu_set_iso_pattern_fn)(igpu_recon_backend*, const int*);
/* DUALISO-GPU-AMAZE-RECON-CUDA-1: optional igpu_recon_set_amaze_frame (one-shot AMaZE planes). */
typedef int (*llrawproc_gpu_set_amaze_frame_fn)(igpu_recon_backend*, const igpu_recon_amaze_frame_t*);
typedef int (*llrawproc_gpu_take_cuda_error_fn)(int, igpu_cuda_error_t*);
typedef int (*llrawproc_gpu_drain_cuda_errors_fn)(int, igpu_cuda_error_t*, int, unsigned long long*);
typedef const volatile long * (*llrawproc_gpu_cuda_error_pending_word_fn)(int);
typedef const volatile unsigned long long * (*llrawproc_gpu_cuda_error_sequence_word_fn)(void);

typedef struct
{
    const int * raw2ev;
    const int * ev2raw;
    const double * mix_curve;
    const double * fullres_curve;
    const float * randn05;
    int black_level;
    int white_level;
    int apply_dither;
    double ev_correction;
    double dark_noise;
    uint64_t lut_generation;   /* sol r6 B3: the contents behind the pointers above (llrpGpuPlaybackReconState_t) */
} llrawprocGpuReconLutsKey_t;

typedef struct
{
    HMODULE dll;
    int attempted;
    int unavailable;
    char backend_name[128];
    char dll_path[1024];
    char dll_resolved_path[1024];
    igpu_recon_backend * backend;
    llrawproc_gpu_create_fn create;
    llrawproc_gpu_destroy_fn destroy;
    llrawproc_gpu_abi_version_fn abi_version;
    llrawproc_gpu_describe_fn describe;
    llrawproc_gpu_set_clip_fn set_clip;
    llrawproc_gpu_set_luts_fn set_luts;
    llrawproc_gpu_run_fn run;
    llrawproc_gpu_preupload_frame_fn preupload_frame;
    llrawproc_gpu_run_preuploaded_fn run_preuploaded;
    llrawproc_gpu_last_preupload_status_fn last_preupload_status;
    llrawproc_gpu_last_timing_fn last_timing;
    llrawproc_gpu_last_device_output_fn last_device_output;
    llrawproc_gpu_retain_last_device_output_fn retain_last_device_output;
    llrawproc_gpu_release_retained_device_output_fn release_retained_device_output;
    llrawproc_gpu_copy_last_device_output_to_gl_texture_fn copy_last_device_output_to_gl_texture;
    llrawproc_gpu_allocated_bytes_fn allocated_bytes;
    llrawproc_gpu_reset_gl_texture_resources_fn reset_gl_texture_resources;
    llrawproc_gpu_set_reduced_iso_notch_fn set_reduced_iso_notch;
    llrawproc_gpu_set_iso_pattern_fn set_iso_pattern;
    /* DUALISO-GPU-AMAZE-RECON-CUDA-1: optional. NULL (an older DLL) means AMaZE is not admitted. */
    llrawproc_gpu_set_amaze_frame_fn set_amaze_frame;
    /* GPU-FIELD-TELEMETRY-1: optional; called only on a failed stage call.
     * r4: the DLL hands each noted code out once, per channel, under its own
     * mutex, so a bypass preupload and a render never share a cursor. */
    llrawproc_gpu_take_cuda_error_fn take_cuda_error;
    /* r5: optional. drain hands out every note pending on a channel at once;
     * cuda_error_pending[c] is the channel's pending count in the DLL, read
     * with one relaxed load at each captured call's entry (NULL: no check). */
    llrawproc_gpu_drain_cuda_errors_fn drain_cuda_errors;
    const volatile long * cuda_error_pending[2];
    /* PLAYBACK-BACKEND-STARTUP-LOSS-CLIP-KEY-1 r7 (adversary 4b0306a5:A1): optional igpu_recon_cuda_error_sequence_word,
     * the address of the DLL's newest note sequence number (every queued note carries its own). Fetched with the pending
     * words; read with one atomic load at a probe's mark only (llrawproc_gpu_probe_boundary_mark), so the mark makes no call
     * into the DLL and takes none of its locks. r6 read igpu_recon_last_cuda_error there, under the slot's untimed mutex. */
    const volatile unsigned long long * cuda_error_sequence;
    int clip_configured;
    igpu_recon_clip_t configured_clip;
    int luts_configured;
    llrawprocGpuReconLutsKey_t configured_luts_key;
    /* DUALISO-CONFIGURE-CACHE-1: the sticky notch flag the backend holds. Cleared (with the rest of
     * this struct) by every release, so a recreated backend is told its notch again. */
    int notch_configured;
    int configured_notch;
    /* PLAYBACK-CUDA-HONOUR-SCALE-1: retained device outputs handed out and not
     * yet released. igpu_recon_set_clip frees EVERY retained output, in use or
     * not, so a clip whose dimensions differ is refused while any is
     * outstanding (a presenter could still be reading one). */
    uint64_t retained_outstanding_tokens[LLRP_GPU_RETAINED_OUTSTANDING_MAX];
    int retained_outstanding_count;
    uint64_t clip_dims_change_refusals;
} llrawprocGpuExportBackend_t;

static llrawprocGpuExportBackend_t g_llrawproc_gpu_export_backend = {0};
static pthread_mutex_t g_llrawproc_gpu_recon_backend_mutex = PTHREAD_MUTEX_INITIALIZER;
/* PLAYBACK-CUDA-HONOUR-SCALE-1 r2: present-gap instrumentation. Outside the
 * backend struct so a backend release does not reset them. */
static volatile LONG64 g_llrawproc_gpu_set_clip_count = 0;
static volatile LONG64 g_llrawproc_gpu_set_luts_count = 0;
/* DUALISO-CONFIGURE-CACHE-1: additive; igpu_recon_set_clip / set_luts keep their meaning. */
static volatile LONG64 g_llrawproc_gpu_set_iso_pattern_count = 0;
/* r22 (sol r21 #1, the warm's side of the same gate): the three counts as THIS thread's last
 * llrawproc_gpu_recon_run_backend read them, under the backend mutex, after its configure and before its run. The
 * counts are published before every native configure (see the configure block), so any configure the warm's key
 * does not count started after this snapshot, i.e. after the backend state the warm's recon ran with; a count read
 * after the run instead (outside the lock) could take in another thread's configure whose native call had not yet
 * happened. Taken and cleared by llrpGpuPlaybackReconTakeLastRunConfigureCounts. */
static MLV_THREAD_LOCAL int g_llrawproc_gpu_last_run_configure_counts_valid = 0;
static MLV_THREAD_LOCAL uint64_t g_llrawproc_gpu_last_run_configure_counts[4] = { 0, 0, 0, 0 };
/* r22 adversary A1: ONE count every native configure (set_iso_pattern, set_clip, set_luts) publishes to before its
 * call, after its own per-kind count. The present reads it LAST: three per-kind loads cannot share one instant, so a
 * configure published and stored between the present's luts load and its pattern load was invisible to all three; a
 * store before the generation load is always preceded by a generation increment that load sees. */
static volatile LONG64 g_llrawproc_gpu_configure_generation = 0;
static llrpGpuReconEventLogger_t g_llrawproc_gpu_recon_event_logger = NULL;
static llrpGpuStageTelemetrySink_t g_llrawproc_gpu_stage_telemetry_sink = NULL;
/* adversary r14 A1: a logger may uninstall itself (llrpSetGpuReconEventLogger(NULL)) from inside its own call. Each event
 * therefore reads the global once, into a local, and calls only a non-NULL value; a check of the global followed by a
 * second read of it would call the NULL the logger had just stored. */
static void llrawproc_gpu_emit_recon_event(const char * line)
{
    const llrpGpuReconEventLogger_t logger = g_llrawproc_gpu_recon_event_logger;
    if(logger) logger(line);
}
static volatile LONG g_llrawproc_gpu_recon_run_active = 0;
static volatile LONG g_llrawproc_gpu_preupload_bypass_active = 0;
/* GPU-DEVICE-LOSS-SELF-HEAL-1: see llrpSetGpuCudaSuppressed in llrawproc.h. */
static volatile LONG g_llrawproc_gpu_cuda_suppressed = 0;
static volatile LONG g_llrawproc_gpu_recon_drain_broken = 0;
/* r10 (CoS #437): frames that passed run_backend's check before the lock and
 * are about to take the backend mutex; a test's pre-lock rendezvous. */
static volatile LONG g_llrawproc_gpu_recon_lock_arrivals = 0;

void llrpSetGpuCudaSuppressed(int suppressed)
{
    InterlockedExchange(&g_llrawproc_gpu_cuda_suppressed, suppressed ? 1 : 0);
}

int llrpGpuCudaSuppressed(void)
{
    return g_llrawproc_gpu_cuda_suppressed != 0;
}

/* HFR-NATIVE-M16-1457-GUI-TEXTURE-PRESENT-OFFLOAD-1 r7: deferred retained-token
 * releases. The GUI thread returns a presented frame's slot right after its
 * texture present, and that release (two host flag stores in the backend) used
 * to wait for the backend mutex, which a recon run holds for its whole run,
 * GPU wait included: 6-10 ms of the GUI thread on some slip frames. With the
 * lever on, a release that finds the mutex busy queues its token here and
 * returns; whoever holds the mutex next runs the queued releases (the drain
 * below), and a recon run drains once more just before it unlocks, which is
 * the moment the waiting release used to get the lock. So no release runs
 * earlier than it did before; the backend's pool sees it at the same moment or
 * later. Lock order: backend mutex, then the ring mutex, never the reverse;
 * the ring mutex is never held across a backend call.
 * MLVAPP_GPU_RECON_RELEASE_DEFERRED=0 (read once) is the blocking release. */
#define LLRAWPROC_GPU_RELEASE_RING_CAPACITY LLRP_GPU_RETAINED_OUTSTANDING_MAX
static pthread_mutex_t g_llrawproc_gpu_release_ring_mutex = PTHREAD_MUTEX_INITIALIZER;
static uint64_t g_llrawproc_gpu_release_ring[LLRAWPROC_GPU_RELEASE_RING_CAPACITY];
static int g_llrawproc_gpu_release_ring_count = 0;
static int g_llrawproc_gpu_release_max_depth = 0;          /* under the ring mutex */
static volatile LONG64 g_llrawproc_gpu_release_deferred = 0;
static volatile LONG64 g_llrawproc_gpu_release_sync = 0;
static volatile LONG64 g_llrawproc_gpu_release_drained = 0;
static int g_llrawproc_gpu_release_deferred_env_cache = -1;

static int llrawproc_gpu_release_deferred_enabled(void)
{
    if(g_llrawproc_gpu_release_deferred_env_cache < 0)
    {
        const char * v = getenv("MLVAPP_GPU_RECON_RELEASE_DEFERRED");
        g_llrawproc_gpu_release_deferred_env_cache =
            (v && *v && (strcmp(v, "0") == 0
                      || strcmp(v, "false") == 0
                      || strcmp(v, "FALSE") == 0
                      || strcmp(v, "False") == 0)) ? 0 : 1;
    }
    return g_llrawproc_gpu_release_deferred_env_cache;
}

/* Test-only: read MLVAPP_GPU_RECON_RELEASE_DEFERRED again; returns the new value. */
int llrpReinitGpuReconReleaseDeferredForTesting(void);
int llrpReinitGpuReconReleaseDeferredForTesting(void)
{
    g_llrawproc_gpu_release_deferred_env_cache = -1;
    return llrawproc_gpu_release_deferred_enabled();
}

/* Caller holds g_llrawproc_gpu_recon_backend_mutex. The synchronous release's
 * body: the backend's release, then the token leaves the outstanding list on
 * rc 0 or 1 (a backend that is gone answers -3 and the token stays). */
static int llrawproc_gpu_recon_release_token_locked(uint64_t token)
{
    llrawprocGpuExportBackend_t * g = &g_llrawproc_gpu_export_backend;
    int rc = -1;
    if(g->backend && !g->unavailable && g->release_retained_device_output)
    {
        rc = g->release_retained_device_output(g->backend, token);
    }
    else
    {
        rc = -3;
    }
    if(rc == 0 || rc == 1)
    {
        int i;
        for(i = 0; i < g->retained_outstanding_count; ++i)
        {
            if(g->retained_outstanding_tokens[i] == token)
            {
                g->retained_outstanding_tokens[i] =
                    g->retained_outstanding_tokens[--g->retained_outstanding_count];
                break;
            }
        }
    }
    return rc;
}

/* Caller holds g_llrawproc_gpu_recon_backend_mutex: runs every queued release,
 * in queue order. The ring is emptied under its own mutex first, so a release
 * queued meanwhile waits for the next drain. One relaxed load when empty. */
static void llrawproc_gpu_recon_drain_deferred_releases_locked(void)
{
    uint64_t tokens[LLRAWPROC_GPU_RELEASE_RING_CAPACITY];
    int count;
    int i;
    if(__atomic_load_n(&g_llrawproc_gpu_release_ring_count, __ATOMIC_RELAXED) == 0) return;
    pthread_mutex_lock(&g_llrawproc_gpu_release_ring_mutex);
    count = g_llrawproc_gpu_release_ring_count;
    memcpy(tokens, g_llrawproc_gpu_release_ring, sizeof(tokens[0]) * (size_t)count);
    __atomic_store_n(&g_llrawproc_gpu_release_ring_count, 0, __ATOMIC_RELAXED);
    pthread_mutex_unlock(&g_llrawproc_gpu_release_ring_mutex);
    for(i = 0; i < count; ++i)
    {
        (void)llrawproc_gpu_recon_release_token_locked(tokens[i]);
        InterlockedIncrement64(&g_llrawproc_gpu_release_drained);
    }
}

/* 1 when queued, 0 when the ring is full (the caller then releases blocking). */
static int llrawproc_gpu_recon_queue_release(uint64_t token)
{
    int queued = 0;
    pthread_mutex_lock(&g_llrawproc_gpu_release_ring_mutex);
    if(g_llrawproc_gpu_release_ring_count < LLRAWPROC_GPU_RELEASE_RING_CAPACITY)
    {
        g_llrawproc_gpu_release_ring[g_llrawproc_gpu_release_ring_count] = token;
        __atomic_store_n(&g_llrawproc_gpu_release_ring_count,
                         g_llrawproc_gpu_release_ring_count + 1, __ATOMIC_RELAXED);
        if(g_llrawproc_gpu_release_ring_count > g_llrawproc_gpu_release_max_depth)
        {
            g_llrawproc_gpu_release_max_depth = g_llrawproc_gpu_release_ring_count;
        }
        queued = 1;
    }
    pthread_mutex_unlock(&g_llrawproc_gpu_release_ring_mutex);
    if(queued) InterlockedIncrement64(&g_llrawproc_gpu_release_deferred);
    return queued;
}

void llrpGpuPlaybackReconReleaseStats(llrpGpuReconReleaseStats_t * out, int reset_max_depth)
{
    if(!out) return;
    memset(out, 0, sizeof(*out));
    out->enabled = llrawproc_gpu_release_deferred_enabled();
    out->deferred = (uint64_t)InterlockedCompareExchange64(&g_llrawproc_gpu_release_deferred, 0, 0);
    out->sync = (uint64_t)InterlockedCompareExchange64(&g_llrawproc_gpu_release_sync, 0, 0);
    out->drained = (uint64_t)InterlockedCompareExchange64(&g_llrawproc_gpu_release_drained, 0, 0);
    pthread_mutex_lock(&g_llrawproc_gpu_release_ring_mutex);
    out->max_depth = g_llrawproc_gpu_release_max_depth;
    out->pending = g_llrawproc_gpu_release_ring_count;
    if(reset_max_depth) g_llrawproc_gpu_release_max_depth = g_llrawproc_gpu_release_ring_count;
    pthread_mutex_unlock(&g_llrawproc_gpu_release_ring_mutex);
}

/* Caller holds g_llrawproc_gpu_recon_backend_mutex; info is zeroed. */
static void llrawproc_gpu_recon_fill_backend_info(llrpGpuPlaybackReconBackendInfo_t * info)
{
    llrawprocGpuExportBackend_t * g = &g_llrawproc_gpu_export_backend;
    const char * description = NULL;
    info->available = (g->backend && !g->unavailable) ? 1 : 0;
    info->attempted = g->attempted;
    info->unavailable = g->unavailable;
    snprintf(info->requested_backend,
             sizeof(info->requested_backend),
             "%s",
             g->backend_name);
    snprintf(info->requested_path,
             sizeof(info->requested_path),
             "%s",
             g->dll_path);
    snprintf(info->resolved_path,
             sizeof(info->resolved_path),
             "%s",
             g->dll_resolved_path);
    if(g->backend && g->describe)
    {
        description = g->describe(g->backend);
    }
    snprintf(info->description,
             sizeof(info->description),
             "%s",
             description ? description : "");
}

/* PLAYBACK-BACKEND-SETTING-UI-1 r13 (adversary pass 22 A2 on 864085d3): the app's acquisition of the backend mutex. A
 * caller that passed its wedge check just before a startup probe got stuck in create (holding this mutex) used to block in
 * pthread_mutex_lock for good: setting the wedge could not wake it, and the dialog then waited for that render worker with no
 * deadline. Each slice is now one non-blocking attempt; when the mutex is busy the latched wedge is read, a wedged session
 * gives up with 0 (no lock taken), and otherwise the waiter pauses before the next slice: a yield for the first
 * LLRAWPROC_GPU_RECON_LOCK_YIELD_SLICES slices (a short hold hands over at once), then Sleep(1) (one timer tick: 1 ms during
 * Play, which raises the timer resolution, at most ~15.6 ms otherwise). r13 (adversary pass 23 A1 on 9927a2dd): every wait is
 * relative and monotonic; the earlier pthread_mutex_timedlock slice took an absolute CLOCK_REALTIME deadline, so a wall clock
 * stepped back after it was read stretched the slice by the step before the wedge was read again. So a waiter leaves at most
 * one pause after the wedge is set; r16 (pass 28 A2): the slice that wins re-reads the wedge and lets go on it. 1: held. Tests replace one attempt with llrpSetGpuReconLockSliceForTesting
 * (the slice index in, 0 acquired / non-zero busy back; no pause is taken under it), so the bound is swept without real time.
 *
 * r21 (Grok CoS G8 on 471437e3, option b): past the yield slices the pause is no longer Sleep(1). A Sleep(1) poller could
 * miss the handoff (it slept through a release, and a worker that let go and took the mutex again won every time), and it
 * paid up to one timer tick per slice on the playback path. It now sleeps on the release count with WaitOnAddress, which
 * every release of the backend mutex and every wedge set bumps and wakes (llrawproc_gpu_recon_wake_waiters), as the old
 * blocking pthread_mutex_lock was woken by the release, so a busy mutex is taken in the slice after its release. The count
 * is read before each attempt and WaitOnAddress compares it atomically with going to sleep, so a release between the
 * attempt and the wait ends the wait at once (no lost wake). The wake path takes no lock (adversary 48141834:A2: an SRW
 * gate there let a waiter descheduled inside it hold up the GUI thread's wedge set). An ordinary waiter sleeps with no
 * timeout (48141834:A1); only a probe thread, whose own deadline is a wedge that nothing sets, sleeps no longer than what is
 * left of that deadline (llrawproc_gpu_recon_wait_timeout_ms, relative, no wall clock). Tests drive the wait past the yield
 * slices with llrpSetGpuReconLockWaitForTesting (called where the wait would be, under the slice seam), cap an ordinary
 * wait with llrpSetGpuReconLockBackstopMsForTesting (so a missed wake fails a test instead of hanging it), and read
 * llrpGpuReconLockBusySlicesForTesting (busy slices, contended path only) and llrpGpuReconLockLastTimeoutMsForTesting. */
#define LLRAWPROC_GPU_RECON_LOCK_YIELD_SLICES 64u
typedef BOOL (WINAPI * llrawproc_wait_on_address_fn)(volatile VOID * address, PVOID compare, SIZE_T size, DWORD ms);
typedef VOID (WINAPI * llrawproc_wake_by_address_fn)(PVOID address);
static int (* volatile g_llrawproc_gpu_recon_lock_slice_for_testing)(unsigned slice) = NULL;
static void (* volatile g_llrawproc_gpu_recon_lock_wait_for_testing)(unsigned slice) = NULL;
static PVOID volatile g_llrawproc_gpu_recon_wait_on_address = NULL;   /* WaitOnAddress, resolved once from kernelbase */
static PVOID volatile g_llrawproc_gpu_recon_wake_by_address = NULL;   /* WakeByAddressAll */
static volatile LONG g_llrawproc_gpu_recon_address_wait_state = 0;    /* 0 unresolved, 1 resolved, -1 missing */
static volatile LONG g_llrawproc_gpu_recon_release_epoch = 0;
static volatile LONG g_llrawproc_gpu_recon_lock_test_cap_ms = 0;     /* test seam: 0 = an ordinary wait has no timeout */
static volatile LONG g_llrawproc_gpu_recon_lock_last_timeout_ms = 0;
static volatile LONG g_llrawproc_gpu_recon_lock_busy_slices = 0;
static DWORD llrawproc_gpu_recon_wait_timeout_ms(void);   /* defined beside the probe deadline it reads */
void llrpSetGpuReconLockSliceForTesting(int (*slice)(unsigned slice));
void llrpSetGpuReconLockSliceForTesting(int (*slice)(unsigned slice))
{
    g_llrawproc_gpu_recon_lock_slice_for_testing = slice;
}

void llrpSetGpuReconLockWaitForTesting(void (*wait)(unsigned slice));
void llrpSetGpuReconLockWaitForTesting(void (*wait)(unsigned slice))
{
    g_llrawproc_gpu_recon_lock_wait_for_testing = wait;
}

/* test seam: caps an ordinary waiter's sleep at ms (0 = no cap, the app's value) */
void llrpSetGpuReconLockBackstopMsForTesting(unsigned long ms);
void llrpSetGpuReconLockBackstopMsForTesting(unsigned long ms)
{
    InterlockedExchange(&g_llrawproc_gpu_recon_lock_test_cap_ms, (LONG)ms);
}

long llrpGpuReconLockBusySlicesForTesting(void);
long llrpGpuReconLockBusySlicesForTesting(void)
{
    return InterlockedCompareExchange(&g_llrawproc_gpu_recon_lock_busy_slices, 0, 0);
}

/* the timeout the last wait computed before any test cap (INFINITE for an ordinary waiter) */
unsigned long llrpGpuReconLockLastTimeoutMsForTesting(void);
unsigned long llrpGpuReconLockLastTimeoutMsForTesting(void)
{
    return (unsigned long)(DWORD)InterlockedCompareExchange(&g_llrawproc_gpu_recon_lock_last_timeout_ms, 0, 0);
}

/* 1 when WaitOnAddress and WakeByAddressAll are there (Windows 8 and later; kernelbase is in every process) */
static LONG llrawproc_gpu_recon_address_wait(void)
{
    const LONG state = InterlockedCompareExchange(&g_llrawproc_gpu_recon_address_wait_state, 0, 0);
    if(state != 0) return state;
    {
        const HMODULE kernelbase = GetModuleHandleW(L"kernelbase.dll");
        FARPROC const wait = kernelbase ? GetProcAddress(kernelbase, "WaitOnAddress") : NULL;
        FARPROC const wake = kernelbase ? GetProcAddress(kernelbase, "WakeByAddressAll") : NULL;
        if(!wait || !wake) { InterlockedExchange(&g_llrawproc_gpu_recon_address_wait_state, -1); return -1; }
        InterlockedExchangePointer(&g_llrawproc_gpu_recon_wait_on_address, (PVOID)wait);
        InterlockedExchangePointer(&g_llrawproc_gpu_recon_wake_by_address, (PVOID)wake);
        InterlockedExchange(&g_llrawproc_gpu_recon_address_wait_state, 1);
        return 1;
    }
}

/* r21 (adversary a60c26df:A1): the two lookups above take the loader lock, which a probe thread stuck inside a DLL load
 * holds, so they run once at process start (C runtime init of the executable, one thread, before any probe exists) and
 * never on the wake path. A waiter that still finds them unresolved (a build without constructor support) resolves them
 * itself, before it sleeps. */
#if defined(__GNUC__)
__attribute__((constructor)) static void llrawproc_gpu_recon_resolve_address_wait_at_start(void)
{
    (void)llrawproc_gpu_recon_address_wait();
}
#endif

/* r21 (G8): called after every release of the backend mutex, and by a wedge set. Takes no lock and makes no loader call
 * (48141834:A2, a60c26df:A1): it bumps the release count, then, once WaitOnAddress is resolved, wakes every thread asleep
 * on it. Unresolved, no thread can be asleep on the count: a waiter resolves before it sleeps, and the count it compares
 * was read before this bump. */
static void llrawproc_gpu_recon_wake_waiters(void)
{
    InterlockedIncrement(&g_llrawproc_gpu_recon_release_epoch);
    if(InterlockedCompareExchange(&g_llrawproc_gpu_recon_address_wait_state, 0, 0) == 1)
        ((llrawproc_wake_by_address_fn)InterlockedCompareExchangePointer(&g_llrawproc_gpu_recon_wake_by_address, NULL, NULL))(
            (PVOID)&g_llrawproc_gpu_recon_release_epoch);
}

/* r21 (G8): one wait slice. Returns at a release or a wedge set after `released` was read (at once when one already
 * happened), and a probe thread by its own deadline. Without WaitOnAddress it is the old one-tick poll, which reads the
 * wedge (the probe's deadline included) first (a60c26df:A3). */
static void llrawproc_gpu_recon_wait_for_release(LONG released)
{
    DWORD timeout;
    LONG compare = released;
    if(llrpGpuPlaybackReconWedged()) return;
    if(llrawproc_gpu_recon_address_wait() != 1) { Sleep(1); return; }   /* no WaitOnAddress (before Windows 8): one tick */
    timeout = llrawproc_gpu_recon_wait_timeout_ms();
    InterlockedExchange(&g_llrawproc_gpu_recon_lock_last_timeout_ms, (LONG)timeout);
    {
        const DWORD cap = (DWORD)InterlockedCompareExchange(&g_llrawproc_gpu_recon_lock_test_cap_ms, 0, 0);
        if(cap != 0 && cap < timeout) timeout = cap;
    }
    (void)((llrawproc_wait_on_address_fn)InterlockedCompareExchangePointer(&g_llrawproc_gpu_recon_wait_on_address, NULL, NULL))(
        (volatile VOID *)&g_llrawproc_gpu_recon_release_epoch, &compare, sizeof(compare), timeout);
}

static int llrawproc_gpu_recon_lock_slice(unsigned slice)
{
    int (* const seam)(unsigned) = g_llrawproc_gpu_recon_lock_slice_for_testing;
    if(seam) return seam(slice);
    return pthread_mutex_trylock(&g_llrawproc_gpu_recon_backend_mutex);
}

static int llrawproc_gpu_recon_lock_unless_wedged(void)
{
    unsigned slice = 0;
    for(;;)
    {
        const LONG released = InterlockedCompareExchange(&g_llrawproc_gpu_recon_release_epoch, 0, 0);   /* r21 (G8): before the attempt */
        if(llrawproc_gpu_recon_lock_slice(slice) == 0) { if(!llrpGpuPlaybackReconWedged()) return 1; pthread_mutex_unlock(&g_llrawproc_gpu_recon_backend_mutex); llrawproc_gpu_recon_wake_waiters(); return 0; }   /* 48141834:A3: a probe thread's own deadline wedges only it, so its give-back wakes the others too */
        InterlockedIncrement(&g_llrawproc_gpu_recon_lock_busy_slices);
        if(llrpGpuPlaybackReconWedged()) return 0;
        if(!g_llrawproc_gpu_recon_lock_slice_for_testing)
        {
            if(slice < LLRAWPROC_GPU_RECON_LOCK_YIELD_SLICES) SwitchToThread();
            else llrawproc_gpu_recon_wait_for_release(released);
        }
        else if(slice >= LLRAWPROC_GPU_RECON_LOCK_YIELD_SLICES && g_llrawproc_gpu_recon_lock_wait_for_testing)
        {
            g_llrawproc_gpu_recon_lock_wait_for_testing(slice);
        }
        ++slice;
    }
}

int llrpGpuPlaybackReconGetBackendInfo(llrpGpuPlaybackReconBackendInfo_t * info);
int llrpGpuPlaybackReconGetBackendInfo(llrpGpuPlaybackReconBackendInfo_t * info)
{
    if(!info) return 0;
    /* r10 adversary A1: a wedged session never waits on the mutex a stuck probe holds (the field log's describe, the
     * playback summary lines) */
    if(llrpGpuPlaybackReconWedged()) return llrpGpuPlaybackReconGetBackendInfoWithin(info, 0);
    memset(info, 0, sizeof(*info));
    if(!llrawproc_gpu_recon_lock_unless_wedged()) return 0;   /* r13 (pass 22 A2): wedged while it waited, info zeroed */
    llrawproc_gpu_recon_drain_deferred_releases_locked();
    llrawproc_gpu_recon_fill_backend_info(info);
    pthread_mutex_unlock(&g_llrawproc_gpu_recon_backend_mutex);
    llrawproc_gpu_recon_wake_waiters();
    return 1;
}

/* GPU-FIELD-TELEMETRY-EXIT-DEADLINE-1: as above, but waits at most wait_ms for
 * the backend mutex (a backend call stuck at app close holds it). Returns 0,
 * info zeroed, if the wait ran out. */
int llrpGpuPlaybackReconGetBackendInfoWithin(llrpGpuPlaybackReconBackendInfo_t * info, int wait_ms);
int llrpGpuPlaybackReconGetBackendInfoWithin(llrpGpuPlaybackReconBackendInfo_t * info, int wait_ms)
{
    const ULONGLONG deadline = GetTickCount64() + (ULONGLONG)(wait_ms > 0 ? wait_ms : 0);
    if(!info) return 0;
    memset(info, 0, sizeof(*info));
    while(pthread_mutex_trylock(&g_llrawproc_gpu_recon_backend_mutex) != 0)
    {
        if(GetTickCount64() >= deadline || llrpGpuPlaybackReconWedged()) return 0;   /* r16 (pass 28 A6): never waits on a wedge */
        Sleep(1);
    }
    llrawproc_gpu_recon_drain_deferred_releases_locked();
    llrawproc_gpu_recon_fill_backend_info(info);
    pthread_mutex_unlock(&g_llrawproc_gpu_recon_backend_mutex);
    llrawproc_gpu_recon_wake_waiters();
    return 1;
}

#ifndef LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR
#define LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR 0x00000100
#endif
#ifndef LOAD_LIBRARY_SEARCH_DEFAULT_DIRS
#define LOAD_LIBRARY_SEARCH_DEFAULT_DIRS 0x00001000
#endif

/* PLAYBACK-BACKEND-SETTING-UI-1 r10 (fable B1 on da7f8727): the default DLL. The loader compares the POINTER below to know
 * that no explicit path was set, and then loads igpu_recon_cuda.dll from the application directory only. The text is also
 * the cache key (g->dll_path): r10 adversary A2 on 71e67f52, an explicit MLVAPP_GPU_PLAYBACK_RECON_DLL=igpu_recon_cuda.dll
 * (loaded through the search path) had the same key as the default, so one reused the other's backend or cached miss.
 * '<' and '>' cannot appear in a Windows path, so no explicit path can equal this key. */
static const char g_llrawproc_gpu_recon_default_dll[] = "<application directory>\\igpu_recon_cuda.dll";

/* r10 adversary A1 on 71e67f52: a startup probe that timed out may hold g_llrawproc_gpu_recon_backend_mutex for good (a
 * driver stuck in create). PlaybackBackend marks the session wedged then, and the entry points the window's thread reaches
 * in a CPU session stop waiting on that mutex: the info read takes it only if free, the availability checks, the preload
 * and the GL reset answer "no backend" at once. r11 (adversary A1 on 115f56f4): latched for the session (a late return no
 * longer clears it), so a backend a late create makes is never used under the session's CPU label. */
static volatile LONG g_llrawproc_gpu_recon_wedged = 0; static volatile LONG g_llrawproc_gpu_recon_default_absence_pinned = 0;   /* r19 (4dd9315f:A1): 1 while the session's label says the default DLL is not installed: the loader refuses it until an install check sees it */ static volatile LONG g_llrawproc_gpu_recon_pinned_off = 0;   /* r19 (6a14e44d:A6): 1 while the session's label says CPU recon for a GPU safe start: every recon DLL is refused, a lifted safe start included, until the session observes CUDA again */
static MLV_THREAD_LOCAL LONGLONG g_llrawproc_gpu_recon_probe_deadline_qpc = 0;   /* r18 (a3ad0e1d:A1): this probe thread's deadline (QPC ticks), 0 = none */
void llrpGpuPlaybackReconSetWedged(int wedged)
{
    InterlockedExchange(&g_llrawproc_gpu_recon_wedged, wedged ? 1 : 0);
    if(wedged) llrawproc_gpu_recon_wake_waiters();   /* r21 (G8): a waiter in the backend-lock wait reads the wedge now */
}
void llrpGpuPlaybackReconSetProbeDeadlineForThisThread(long long sampled_qpc, long long remaining_us) { LARGE_INTEGER freq; g_llrawproc_gpu_recon_probe_deadline_qpc = 0; if(QueryPerformanceFrequency(&freq) && freq.QuadPart > 0) g_llrawproc_gpu_recon_probe_deadline_qpc = (LONGLONG)sampled_qpc + (LONGLONG)((double)remaining_us * (double)freq.QuadPart / 1000000.0); }   /* r18 (a3ad0e1d:A1; 6a14e44d:A1): what was left when the caller measured it, from a clock sampled BEFORE that measure, so a pause can only bring the deadline earlier */
int llrpGpuPlaybackReconWedged(void)
{
    LARGE_INTEGER now; return InterlockedCompareExchange(&g_llrawproc_gpu_recon_wedged, 0, 0) != 0 || (g_llrawproc_gpu_recon_probe_deadline_qpc != 0 && QueryPerformanceCounter(&now) && now.QuadPart >= g_llrawproc_gpu_recon_probe_deadline_qpc);   /* r18 (a3ad0e1d:A1): past this probe thread's own deadline, every loader stage refuses as if wedged */
}

/* r21 (48141834:A1): an ordinary waiter sleeps until a release or a wedge set wakes it (INFINITE). A probe thread's own
 * deadline is a wedge nothing sets, so it sleeps no longer than what is left of it, rounded DOWN to whole ms (a60c26df:A3:
 * rounding up asked for 1 ms with 0.4 ms left; under 1 ms left it asks 0 and the loop re-reads the deadline). */
static DWORD llrawproc_gpu_recon_wait_timeout_ms(void)
{
    LARGE_INTEGER now, freq;
    LONGLONG left;
    if(g_llrawproc_gpu_recon_probe_deadline_qpc == 0) return INFINITE;
    if(!QueryPerformanceCounter(&now) || !QueryPerformanceFrequency(&freq) || freq.QuadPart <= 0) return 0;
    left = g_llrawproc_gpu_recon_probe_deadline_qpc - now.QuadPart;
    if(left <= 0) return 0;
    left = left * 1000 / freq.QuadPart;
    return left >= (LONGLONG)INFINITE ? INFINITE - 1 : (DWORD)left;
}
long long llrpGpuPlaybackReconProbeClockNow(void) { LARGE_INTEGER now; return QueryPerformanceCounter(&now) ? (long long)now.QuadPart : 0; }   /* r18 (6a14e44d:A1): the loader's clock, sampled by the probe worker before it measures what is left */
/* The user's explicit DLL path, or NULL when none is set. */
static const char * llrawproc_gpu_recon_backend_dll_env(int prefer_playback_dll)
{
    const char * dll_path = NULL;

    if(prefer_playback_dll)
    {
        dll_path = getenv("MLVAPP_GPU_PLAYBACK_RECON_DLL");
        if(!dll_path || !*dll_path) dll_path = getenv("MLVAPP_GPU_RECON_DLL");
        if(!dll_path || !*dll_path) dll_path = getenv("MLVAPP_GPU_EXPORT_DLL");
    }
    else
    {
        dll_path = getenv("MLVAPP_GPU_EXPORT_DLL");
        if(!dll_path || !*dll_path) dll_path = getenv("MLVAPP_GPU_RECON_DLL");
    }

    return (dll_path && *dll_path && strcmp(dll_path, g_llrawproc_gpu_recon_default_dll) != 0) ? dll_path : NULL;   /* r17 (62bcf2f0:A3): the default's own key text names the default, never a second explicit entry under that key */
}

static const char * llrawproc_gpu_recon_backend_dll_path(int prefer_playback_dll)
{
    const char * dll_path = llrawproc_gpu_recon_backend_dll_env(prefer_playback_dll);
    return dll_path ? dll_path : g_llrawproc_gpu_recon_default_dll;
}

/* PLAYBACK-BACKEND-SETTING-UI-1 r11 (adversary A4 on 115f56f4): what GetFileAttributesW said about the application
 * directory's DLL. Only an observed absence (file or path not found) or a directory is "not there"; any other failure
 * (access denied, a sharing violation, a network error) may hide a real DLL, so it reads as there and the loader tries the
 * absolute path itself, whose failure is then reported as a failed load, not as "not installed". */
static int llrawproc_gpu_recon_dll_attributes_present(DWORD attributes, DWORD last_error)
{
    if(attributes != INVALID_FILE_ATTRIBUTES) return (attributes & FILE_ATTRIBUTE_DIRECTORY) == 0;
    return last_error != ERROR_FILE_NOT_FOUND && last_error != ERROR_PATH_NOT_FOUND;
}

/* Test-only: the decision above for a given attributes word and GetLastError() value. */
int llrpGpuReconDllAttributesPresentForTesting(unsigned long attributes, unsigned long last_error);
int llrpGpuReconDllAttributesPresentForTesting(unsigned long attributes, unsigned long last_error)
{
    return llrawproc_gpu_recon_dll_attributes_present((DWORD)attributes, (DWORD)last_error);
}

/* r10 (fable B1): <application dir>\igpu_recon_cuda.dll, the directory of the running executable, into out (capacity in
 * wide characters). 1 when that file is there (r11: or cannot be ruled out, see above); 0 when it is not; r11 (adversary A5
 * on 73f48105): -1 when the path cannot be formed (GetModuleFileNameW failed or truncated, or the name does not fit), which
 * is no observed absence either. The loader loads only on 1 (fail closed: nothing is loaded on 0 or -1). A file check only.
 * A bare-name LoadLibrary searched the working directory and PATH as well, so a DLL of that name planted there was loaded
 * and its DllMain run on every default start of a release that ships none. */
static int llrawproc_gpu_recon_app_dir_dll_present(wchar_t * out, DWORD cap)
{
    static const wchar_t name[] = L"igpu_recon_cuda.dll";
    const DWORD name_chars = (DWORD)(sizeof(name) / sizeof(name[0]));   /* with the terminating NUL */
    DWORD n;
    DWORD dir_end = 0;
    DWORD i;
    DWORD attributes;

    if(!out || cap == 0) return -1;
    n = GetModuleFileNameW(NULL, out, cap);
    if(n == 0 || n >= cap) return -1;                                   /* failed or truncated: unknown */
    for(i = 0; i < n; ++i)
    {
        if(out[i] == L'\\' || out[i] == L'/') dir_end = i + 1;
    }
    if(dir_end == 0 || dir_end + name_chars > cap) return -1;
    memcpy(out + dir_end, name, sizeof(name));
    attributes = GetFileAttributesW(out);
    return llrawproc_gpu_recon_dll_attributes_present(attributes,
                                                      attributes == INVALID_FILE_ATTRIBUTES ? GetLastError() : 0);
}

static const char * llrawproc_gpu_recon_backend_name(int prefer_playback_dll)
{
    const char * backend_name = NULL;

    if(prefer_playback_dll)
    {
        backend_name = getenv("MLVAPP_GPU_PLAYBACK_RECON_BACKEND");
        if(!backend_name || !*backend_name) backend_name = getenv("MLVAPP_GPU_RECON_BACKEND");
        if(!backend_name || !*backend_name) backend_name = getenv("MLVAPP_GPU_EXPORT_BACKEND");
    }
    else
    {
        backend_name = getenv("MLVAPP_GPU_EXPORT_BACKEND");
        if(!backend_name || !*backend_name) backend_name = getenv("MLVAPP_GPU_RECON_BACKEND");
    }

    return (backend_name && *backend_name) ? backend_name : "cuda";
}

static void llrawproc_gpu_stage_telemetry_keep_released(llrawprocGpuExportBackend_t * g); static volatile LONG g_llrawproc_gpu_export_release_count = 0;   /* r22 (adversary 25cc9c1e:A1) test-only: teardowns run (each may call DLL code) */
/* r23 (adversary 25cc9c1e:A1): a load or create that returned after the probe deadline is abandoned, never released: no destroy, no error drain, no FreeLibrary (each runs DLL code), whatever it returned. The module and any backend stay as a stuck driver leaves them; the loader keeps only its name, path and unavailable mark, so no later teardown reaches a stale DLL pointer. */ static void llrawproc_gpu_export_backend_abandon(llrawprocGpuExportBackend_t * g) { char name[sizeof(g->backend_name)]; char path[sizeof(g->dll_path)]; memcpy(name, g->backend_name, sizeof(name)); memcpy(path, g->dll_path, sizeof(path)); memset(g, 0, sizeof(*g)); memcpy(g->backend_name, name, sizeof(name)); memcpy(g->dll_path, path, sizeof(path)); g->attempted = 1; g->unavailable = 1; }
static void llrawproc_gpu_export_backend_release(llrawprocGpuExportBackend_t * g)
{
    /* A decoder may be submitting N+1 while the recon call owns the main
     * mutex.  Teardown is serialized by that mutex, then waits for the narrow
     * lock-bypass call to return before freeing the backend. */
    while(InterlockedCompareExchange(
              &g_llrawproc_gpu_preupload_bypass_active, 0, 0) != 0)
    {
        Sleep(0);
    }
    if(g->backend && g->destroy)
    {
        g->destroy(g->backend);
    }
    /* r6: what the DLL still holds (its destroy's gl_cache:unregister, ...)
     * would be discarded with it: keep it for the next emit. */
    llrawproc_gpu_stage_telemetry_keep_released(g);
    if(g->dll)
    {
        FreeLibrary(g->dll);
    }
    memset(g, 0, sizeof(*g)); InterlockedIncrement(&g_llrawproc_gpu_export_release_count);
}

static void llrawproc_gpu_export_backend_mark_unavailable(llrawprocGpuExportBackend_t * g,
                                                          const char * dll_path,
                                                          const char * backend_name)
{
    llrawproc_gpu_export_backend_release(g);
    g->attempted = 1;
    g->unavailable = 1;
    snprintf(g->backend_name,
             sizeof(g->backend_name),
             "%s",
             backend_name ? backend_name : "");
    snprintf(g->dll_path, sizeof(g->dll_path), "%s", dll_path ? dll_path : "");
}

/* create returned NULL, or a backend of another ABI (destroyed here). r6: what
 * create (create:device_count, ...) and this destroy noted is kept by the
 * release before FreeLibrary, although no call was ever captured. */
static void llrawproc_gpu_export_backend_create_failed(llrawprocGpuExportBackend_t * g,
                                                       const char * dll_path,
                                                       const char * backend_name)
{
    if(g->backend)
    {
        g->destroy(g->backend);
    }
    g->backend = NULL;
    llrawproc_gpu_export_backend_mark_unavailable(g, dll_path, backend_name);
}

/* ---- In-process fake backend: an executable, GPU-less consume-side proof ----
 *
 * This board has no NVIDIA GPU, so igpu_recon_cuda.dll cannot load here (see
 * tools/gpu/backend/dll_test.cpp). The real consuming logic under test --
 * llrawproc_gpu_recon_run_backend()'s token match/mismatch/fallback decision
 * -- lives entirely on the C side of the igpu_recon_backend seam, so a fake
 * implementation of that same seam (bypassing LoadLibrary, installed
 * directly into g_llrawproc_gpu_export_backend's function-pointer table)
 * exercises the identical decision code a real CUDA backend would, without
 * any device. This is the "seam at the token-match function" alternative to
 * a real fake DLL. */
static int g_llrawproc_fake_gpu_backend_installed = 0;
static char g_llrawproc_fake_gpu_backend_sentinel;
static igpu_recon_clip_t g_llrawproc_fake_gpu_backend_clip = {0};
static uint64_t g_llrawproc_fake_gpu_backend_preupload_token = 0;
static uint16_t * g_llrawproc_fake_gpu_backend_preupload_bytes = NULL;
static size_t g_llrawproc_fake_gpu_backend_preupload_byte_count = 0;
static int g_llrawproc_fake_gpu_backend_preupload_submitted_while_prior_run_active = 0;
static igpu_recon_preupload_status_t g_llrawproc_fake_gpu_backend_last_status = {0};
static uint16_t * g_llrawproc_fake_gpu_backend_last_device_output = NULL;
static int g_llrawproc_fake_gpu_backend_last_device_width = 0;
static int g_llrawproc_fake_gpu_backend_last_device_height = 0;
/* PLAYBACK-CUDA-HONOUR-SCALE-1 r2: the optional reduced-ISO-notch extension.
 * The sticky flag mirrors the CUDA backend's; runs record what they saw. */
static int g_llrawproc_fake_gpu_backend_reduced_iso_notch = 0;
static int g_llrawproc_fake_gpu_backend_last_run_reduced_iso_notch = -1;
static uint64_t g_llrawproc_fake_gpu_backend_runs_with_notch = 0;
static uint64_t g_llrawproc_fake_gpu_backend_runs_without_notch = 0;
static uint64_t g_llrawproc_fake_gpu_backend_notch_set_calls = 0;
/* DUALISO-CONFIGURE-CACHE-1: set_iso_pattern calls, and the pattern the latest run saw. */
static uint64_t g_llrawproc_fake_gpu_backend_pattern_set_calls = 0;
static int g_llrawproc_fake_gpu_backend_last_run_is_bright[4] = {-1, -1, -1, -1};
/* The whole configured state (clip, LUT pointers, notch) the latest run executed under. */
static igpu_recon_clip_t g_llrawproc_fake_gpu_backend_last_run_clip = {0};
static igpu_recon_luts_t g_llrawproc_fake_gpu_backend_last_run_luts = {0};
static int g_llrawproc_fake_gpu_backend_last_run_state_valid = 0;
/* DUALISO-GPU-AMAZE-RECON-CUDA-1: the fake's igpu_recon_set_amaze_frame. It copies what it is handed
 * (as the CUDA backend uploads it), holds it for ONE run (the run clears it), and records the
 * interpolation of every run and whether that run had a fresh AMaZE frame. An interp-0 run without
 * one returns 3, as the CUDA backend does. */
static int g_llrawproc_fake_gpu_backend_amaze_frame_pending = 0;
static float * g_llrawproc_fake_gpu_backend_amaze_planes[3] = { NULL, NULL, NULL };
static int * g_llrawproc_fake_gpu_backend_amaze_squeezed = NULL;
static uint8_t * g_llrawproc_fake_gpu_backend_amaze_mask = NULL;
static int g_llrawproc_fake_gpu_backend_amaze_stride = 0;
static int g_llrawproc_fake_gpu_backend_amaze_rows = 0;
static int g_llrawproc_fake_gpu_backend_amaze_squeezed_count = 0;
static uint64_t g_llrawproc_fake_gpu_backend_amaze_mask_generation = 0;
static uint64_t g_llrawproc_fake_gpu_backend_amaze_set_calls = 0;
static uint64_t g_llrawproc_fake_gpu_backend_interp0_runs = 0;
static int g_llrawproc_fake_gpu_backend_last_run_interp = -1;
static int g_llrawproc_fake_gpu_backend_last_run_had_amaze_frame = 0;
/* r2 adversary A2: one-shot set_amaze_frame failure injection (llrpFakeGpuBackendInjectAmazeFrameFailureForTesting). */
static int g_llrawproc_fake_gpu_backend_inject_amaze_rc = 0;
static int g_llrawproc_fake_gpu_backend_inject_amaze_cuda_code = 0;
static char g_llrawproc_fake_gpu_backend_inject_amaze_cuda_name[48] = {0};
/* r2 adversary 92af8544 A1: one-shot "the CPU16 output was written, then the run failed". */
static int g_llrawproc_fake_gpu_backend_inject_run_after_output_rc = 0;

static void llrawproc_fake_gpu_backend_free_amaze_frame(void)
{
    int i;
    for(i = 0; i < 3; ++i)
    {
        free(g_llrawproc_fake_gpu_backend_amaze_planes[i]);
        g_llrawproc_fake_gpu_backend_amaze_planes[i] = NULL;
    }
    free(g_llrawproc_fake_gpu_backend_amaze_squeezed);
    g_llrawproc_fake_gpu_backend_amaze_squeezed = NULL;
    free(g_llrawproc_fake_gpu_backend_amaze_mask);
    g_llrawproc_fake_gpu_backend_amaze_mask = NULL;
    g_llrawproc_fake_gpu_backend_amaze_stride = 0;
    g_llrawproc_fake_gpu_backend_amaze_rows = 0;
    g_llrawproc_fake_gpu_backend_amaze_squeezed_count = 0;
    g_llrawproc_fake_gpu_backend_amaze_mask_generation = 0;
    g_llrawproc_fake_gpu_backend_amaze_frame_pending = 0;
}
/* GPU-FIELD-TELEMETRY-1: the fake's igpu_recon_take_cuda_error queues (one per
 * channel, each code handed out once, as igpu_cuda_error_slot.h does), and a
 * one-shot run failure a test injects (rc 0 = none armed). */
#define LLRAWPROC_FAKE_GPU_CUDA_ERROR_PENDING IGPU_CUDA_ERROR_PENDING_MAX
typedef struct
{
    igpu_cuda_error_t note[LLRAWPROC_FAKE_GPU_CUDA_ERROR_PENDING];
    int oldest;
    int size;
    unsigned long long dropped;
    unsigned long long dropped_reported;
} llrawprocFakeGpuCudaErrorRing_t;
static llrawprocFakeGpuCudaErrorRing_t g_llrawproc_fake_gpu_backend_cuda_errors[2];
static volatile long g_llrawproc_fake_gpu_backend_cuda_error_pending[2];
static volatile unsigned long long g_llrawproc_fake_gpu_backend_cuda_error_count = 0;   /* r7: also the fake's sequence word */
/* r7 test-only (adversary 4b0306a5:A1): calls into the fake's error exports that a real DLL serves under its error slot's
 * mutex (take, drain), counted so a test can show what a probe calls before its create. */
static volatile LONG g_llrawproc_fake_gpu_backend_locked_error_calls = 0;
/* r5: notes a test arms to be noted INSIDE the fake's next call on a channel
 * (run for render, preupload_frame for preupload), before its injected
 * failure's own note: what a failing map and then its cleanup do. */
#define LLRAWPROC_FAKE_GPU_CUDA_ERROR_ARMED_MAX 4
typedef struct
{
    int code;
    char name[48];
    char site[96];
} llrawprocFakeGpuCudaErrorArmed_t;
static llrawprocFakeGpuCudaErrorArmed_t
    g_llrawproc_fake_gpu_backend_cuda_error_armed[2][LLRAWPROC_FAKE_GPU_CUDA_ERROR_ARMED_MAX];
static int g_llrawproc_fake_gpu_backend_cuda_error_armed_count[2];
static int g_llrawproc_fake_gpu_backend_inject_run_rc = 0;
static int g_llrawproc_fake_gpu_backend_inject_cuda_code = 0;
static char g_llrawproc_fake_gpu_backend_inject_cuda_name[48] = {0};
static int g_llrawproc_fake_gpu_backend_inject_preupload_rc = 0;
static int g_llrawproc_fake_gpu_backend_inject_preupload_cuda_code = 0;
static char g_llrawproc_fake_gpu_backend_inject_preupload_cuda_name[48] = {0};

/* As a real backend's failure branch: queue the code on its channel (a full
 * queue drops its oldest); code 0 notes nothing. */
static void llrawproc_fake_gpu_backend_note_cuda_error(int channel,
                                                       int code,
                                                       const char * name,
                                                       const char * site)
{
    llrawprocFakeGpuCudaErrorRing_t * r;
    igpu_cuda_error_t * e;
    FILETIME now;
    ULARGE_INTEGER ticks;
    if(code == 0 || channel < 0 || channel > 1) return;
    /* As igpu_cuda_error_slot.h's note(): wall clock when noted, Unix epoch ms. */
    GetSystemTimeAsFileTime(&now);
    ticks.LowPart = now.dwLowDateTime;
    ticks.HighPart = now.dwHighDateTime;
    r = &g_llrawproc_fake_gpu_backend_cuda_errors[channel];
    if(r->size == LLRAWPROC_FAKE_GPU_CUDA_ERROR_PENDING)
    {
        r->oldest = (r->oldest + 1) % LLRAWPROC_FAKE_GPU_CUDA_ERROR_PENDING;
        --r->size;
        ++r->dropped;
    }
    e = &r->note[(r->oldest + r->size) % LLRAWPROC_FAKE_GPU_CUDA_ERROR_PENDING];
    memset(e, 0, sizeof(*e));
    e->code = code;
    snprintf(e->name, sizeof(e->name), "%s", name ? name : "");
    snprintf(e->site, sizeof(e->site), "%s", site ? site : "");
    e->utc_ms = (double)(ticks.QuadPart - 116444736000000000ULL) / 10000.0;
    e->count = ++g_llrawproc_fake_gpu_backend_cuda_error_count;
    ++r->size;
    __atomic_store_n(&g_llrawproc_fake_gpu_backend_cuda_error_pending[channel], r->size, __ATOMIC_RELAXED);
}

/* r5: inside a fake call, note what the test armed for this channel. */
static void llrawproc_fake_gpu_backend_note_armed(int channel)
{
    int i;
    for(i = 0; i < g_llrawproc_fake_gpu_backend_cuda_error_armed_count[channel]; ++i)
    {
        const llrawprocFakeGpuCudaErrorArmed_t * a =
            &g_llrawproc_fake_gpu_backend_cuda_error_armed[channel][i];
        llrawproc_fake_gpu_backend_note_cuda_error(channel, a->code, a->name, a->site);
    }
    g_llrawproc_fake_gpu_backend_cuda_error_armed_count[channel] = 0;
}

/* Deterministic, invertible-by-inspection stand-in for real reconstruction:
 * output[i] = input[i] + 1. Its ONLY job is to let a test tell "the fake ran
 * on THESE bytes" apart from "the fake ran on THOSE bytes" -- exact numeric
 * behavior is not the point. With the reduced ISO notch on, the C reference
 * notch is applied to that output, as the CUDA backend's last kernel does. */
static void llrawproc_fake_gpu_backend_transform(const uint16_t * in,
                                                 uint16_t * out,
                                                 size_t pixel_count)
{
    size_t i;
    for(i = 0; i < pixel_count; ++i)
    {
        out[i] = (uint16_t)(in[i] + 1u);
    }
    if(g_llrawproc_fake_gpu_backend_reduced_iso_notch == 1)
    {
        const int w = g_llrawproc_fake_gpu_backend_clip.width;
        const int h = g_llrawproc_fake_gpu_backend_clip.height;
        uint16_t * src = (uint16_t *)malloc(pixel_count * sizeof(uint16_t));
        if(src && (size_t)w * (size_t)h == pixel_count)
        {
            memcpy(src, out, pixel_count * sizeof(uint16_t));
            dualiso_reduced_iso_period_notch16(out, src, w, h);
        }
        free(src);
    }
}

static int llrawproc_fake_gpu_backend_set_reduced_iso_notch(igpu_recon_backend * b,
                                                            int enable)
{
    (void)b;
    if(enable != 0 && enable != 1) return -1;
    g_llrawproc_fake_gpu_backend_reduced_iso_notch = enable;
    ++g_llrawproc_fake_gpu_backend_notch_set_calls;
    return 0;
}

/* DUALISO-CONFIGURE-CACHE-1 r22 (sol r21 #1) test-only: called by the fake's set_iso_pattern (kind 0), set_clip (1)
 * and set_luts (2) right AFTER the fake stored the new configure state and BEFORE the call returns to
 * llrawproc_gpu_recon_run_backend: the window in which the native state has changed and the caller has not yet run
 * its next statement. A test reads the process-wide configure counts from inside it. NULL (the default, and always
 * in the app) calls nothing. Stored and read like the after-unlock hook (InterlockedExchangePointer). */
static PVOID volatile g_llrawproc_fake_gpu_backend_after_store_hook = NULL;

void llrpSetFakeGpuBackendAfterConfigureStoreHookForTesting(void (*hook)(int kind));
void llrpSetFakeGpuBackendAfterConfigureStoreHookForTesting(void (*hook)(int kind))
{
    InterlockedExchangePointer(&g_llrawproc_fake_gpu_backend_after_store_hook, (PVOID)hook);
}

static void llrawproc_fake_gpu_backend_after_store(int kind)
{
    void (*hook)(int) = (void (*)(int))InterlockedCompareExchangePointer(
        &g_llrawproc_fake_gpu_backend_after_store_hook, NULL, NULL);
    if(hook) hook(kind);
}

/* DUALISO-CONFIGURE-CACHE-1: the fake's igpu_recon_set_iso_pattern. It stores the pattern only, as the
 * CUDA backend does; the pattern a run sees is whatever the clip or this call last stored. */
static int llrawproc_fake_gpu_backend_set_iso_pattern(igpu_recon_backend * b, const int * is_bright)
{
    int i;
    (void)b;
    if(!is_bright) return -1;
    for(i = 0; i < 4; ++i)
    {
        if(is_bright[i] != 0 && is_bright[i] != 1) return -1;
    }
    memcpy(g_llrawproc_fake_gpu_backend_clip.is_bright, is_bright, sizeof(g_llrawproc_fake_gpu_backend_clip.is_bright));
    ++g_llrawproc_fake_gpu_backend_pattern_set_calls;
    llrawproc_fake_gpu_backend_after_store(0);
    return 0;
}

/* DUALISO-GPU-AMAZE-RECON-CUDA-1: validated like the CUDA backend's (same refusals), then copied. */
static int llrawproc_fake_gpu_backend_set_amaze_frame(igpu_recon_backend * b,
                                                     const igpu_recon_amaze_frame_t * frame)
{
    const int w = g_llrawproc_fake_gpu_backend_clip.width;
    const int h = g_llrawproc_fake_gpu_backend_clip.height;
    size_t plane_cells;
    int i;
    (void)b;
    ++g_llrawproc_fake_gpu_backend_amaze_set_calls;
    llrawproc_fake_gpu_backend_free_amaze_frame();
    llrawproc_fake_gpu_backend_note_armed(IGPU_CUDA_ERROR_CHANNEL_RENDER);
    if(g_llrawproc_fake_gpu_backend_inject_amaze_rc != 0)
    {
        const int injected_rc = g_llrawproc_fake_gpu_backend_inject_amaze_rc;
        g_llrawproc_fake_gpu_backend_inject_amaze_rc = 0;
        llrawproc_fake_gpu_backend_note_cuda_error(IGPU_CUDA_ERROR_CHANNEL_RENDER,
                                                   g_llrawproc_fake_gpu_backend_inject_amaze_cuda_code,
                                                   g_llrawproc_fake_gpu_backend_inject_amaze_cuda_name,
                                                   "fake:set_amaze_frame");
        return injected_rc;
    }
    /* r5 (sol r4 B2): the backend's AMaZE floor too (igpu_recon.h IGPU_RECON_AMAZE_MIN_DIM). */
    if(!frame || !frame->red || !frame->green || !frame->blue || !frame->squeezed
     || !frame->fullres_mask
     || w < IGPU_RECON_AMAZE_MIN_DIM || h < IGPU_RECON_AMAZE_MIN_DIM
     || frame->plane_rows != h || frame->plane_stride < w + 2)
    {
        return -1;
    }
    for(i = 0; i < h; ++i)
    {
        if(frame->squeezed[i] < 0 || frame->squeezed[i] >= frame->plane_rows) return -1;
    }
    plane_cells = (size_t)frame->plane_rows * (size_t)frame->plane_stride;
    for(i = 0; i < 3; ++i)
    {
        const float * src = i == 0 ? frame->red : i == 1 ? frame->green : frame->blue;
        g_llrawproc_fake_gpu_backend_amaze_planes[i] = (float *)malloc(plane_cells * sizeof(float));
        if(!g_llrawproc_fake_gpu_backend_amaze_planes[i])
        {
            llrawproc_fake_gpu_backend_free_amaze_frame();
            return -1;
        }
        memcpy(g_llrawproc_fake_gpu_backend_amaze_planes[i], src, plane_cells * sizeof(float));
    }
    g_llrawproc_fake_gpu_backend_amaze_squeezed = (int *)malloc((size_t)h * sizeof(int));
    g_llrawproc_fake_gpu_backend_amaze_mask = (uint8_t *)malloc((size_t)1 << 20);
    if(!g_llrawproc_fake_gpu_backend_amaze_squeezed || !g_llrawproc_fake_gpu_backend_amaze_mask)
    {
        llrawproc_fake_gpu_backend_free_amaze_frame();
        return -1;
    }
    memcpy(g_llrawproc_fake_gpu_backend_amaze_squeezed, frame->squeezed, (size_t)h * sizeof(int));
    memcpy(g_llrawproc_fake_gpu_backend_amaze_mask, frame->fullres_mask, (size_t)1 << 20);
    g_llrawproc_fake_gpu_backend_amaze_stride = frame->plane_stride;
    g_llrawproc_fake_gpu_backend_amaze_rows = frame->plane_rows;
    g_llrawproc_fake_gpu_backend_amaze_squeezed_count = h;
    g_llrawproc_fake_gpu_backend_amaze_mask_generation = frame->fullres_mask_generation;
    g_llrawproc_fake_gpu_backend_amaze_frame_pending = 1;
    return 0;
}

/* r5 (sol r4 B2) test-only: calls the fake's set_amaze_frame directly, as a direct-ABI caller would
 * (the export prepare's own 33 x 33 guard never lets a small frame reach it), on a width x height clip
 * with otherwise valid planes (stride width + 2, plane_rows height, squeezed[y] = y). Returns the
 * setter's rc (-2 when the test buffers cannot be allocated); *armed is 1 when a frame was left
 * pending. The fake's clip and frame are restored before it returns. */
int llrpFakeGpuBackendSetAmazeFrameGeometryForTesting(int width, int height, int * armed);
int llrpFakeGpuBackendSetAmazeFrameGeometryForTesting(int width, int height, int * armed)
{
    const igpu_recon_clip_t saved_clip = g_llrawproc_fake_gpu_backend_clip;
    const int stride = width + 2;
    const size_t cells = (width > 0 && height > 0) ? (size_t)stride * (size_t)height : 1;
    float * plane = (float *)calloc(cells, sizeof(float));
    int * squeezed = (int *)calloc(height > 0 ? (size_t)height : 1, sizeof(int));
    uint8_t * mask = (uint8_t *)calloc((size_t)1 << 20, 1);
    igpu_recon_amaze_frame_t frame;
    int rc = -2;
    int i;
    if(armed) *armed = 0;
    if(plane && squeezed && mask)
    {
        for(i = 0; i < height; ++i) squeezed[i] = i;
        g_llrawproc_fake_gpu_backend_clip.width = width;
        g_llrawproc_fake_gpu_backend_clip.height = height;
        memset(&frame, 0, sizeof(frame));
        frame.red = plane;
        frame.green = plane;
        frame.blue = plane;
        frame.squeezed = squeezed;
        frame.plane_stride = stride;
        frame.plane_rows = height;
        frame.fullres_mask = mask;
        frame.fullres_mask_generation = 1;
        rc = llrawproc_fake_gpu_backend_set_amaze_frame(NULL, &frame);
        if(armed) *armed = g_llrawproc_fake_gpu_backend_amaze_frame_pending;
        llrawproc_fake_gpu_backend_free_amaze_frame();
    }
    g_llrawproc_fake_gpu_backend_clip = saved_clip;
    free(plane);
    free(squeezed);
    free(mask);
    return rc;
}

static int llrawproc_fake_gpu_backend_abi_version(igpu_recon_backend * b)
{
    (void)b;
    return IGPU_RECON_ABI_VERSION;
}

static const char * llrawproc_fake_gpu_backend_describe(igpu_recon_backend * b)
{
    (void)b;
    return "fake-test-backend (no GPU, C-seam only)";
}

/* Mirrors igpu_recon_cuda.cu's retained slots: a set_clip at new dims frees
 * every retained output whether or not it is in use, which is the hazard the
 * C seam guards; at unchanged dims (levels or ISO pattern moved) it keeps them. */
static uint64_t g_llrawproc_fake_gpu_backend_next_token = 1;
static int g_llrawproc_fake_gpu_backend_in_use_count = 0;
static int g_llrawproc_fake_gpu_backend_freed_in_use = 0;

static int llrawproc_fake_gpu_backend_set_clip(igpu_recon_backend * b,
                                               const igpu_recon_clip_t * clip)
{
    (void)b;
    if(!clip) return -1;
    if(clip->width != g_llrawproc_fake_gpu_backend_clip.width
    || clip->height != g_llrawproc_fake_gpu_backend_clip.height)
    {
        g_llrawproc_fake_gpu_backend_freed_in_use += g_llrawproc_fake_gpu_backend_in_use_count;
        g_llrawproc_fake_gpu_backend_in_use_count = 0;
    }
    g_llrawproc_fake_gpu_backend_clip = *clip;
    llrawproc_fake_gpu_backend_after_store(1);
    return 0;
}

int llrpFakeGpuBackendFreedInUseRetainedForTesting(void);
int llrpFakeGpuBackendFreedInUseRetainedForTesting(void)
{
    return g_llrawproc_fake_gpu_backend_freed_in_use;
}

/* r7 test-only: how many times the fake's release ran, cumulative (a token
 * released twice is counted twice). */
static volatile LONG64 g_llrawproc_fake_gpu_backend_release_calls = 0;

uint64_t llrpFakeGpuBackendReleaseCallsForTesting(void);
uint64_t llrpFakeGpuBackendReleaseCallsForTesting(void)
{
    return (uint64_t)InterlockedCompareExchange64(&g_llrawproc_fake_gpu_backend_release_calls, 0, 0);
}

static igpu_recon_luts_t g_llrawproc_fake_gpu_backend_luts = {0};
/* DUALISO-CONFIGURE-CACHE-1 test-only: what the fake "device" holds, as entry 0 of each table at its latest
 * set_luts (0 raw2ev, 1 ev2raw, 2 mix_curve, 3 fullres_curve, 4 randn05). Entry 0 only: some fixtures pass
 * one-element tables. A pointer compare cannot tell an in-place content change from none. */
static int g_llrawproc_fake_gpu_backend_lut_shadow_valid[5];
static double g_llrawproc_fake_gpu_backend_lut_shadow[5];

static int llrawproc_fake_gpu_backend_set_luts(igpu_recon_backend * b,
                                               const igpu_recon_luts_t * luts)
{
    (void)b;
    if(!luts) return 0;
    if(luts->raw2ev) g_llrawproc_fake_gpu_backend_luts.raw2ev = luts->raw2ev;
    if(luts->ev2raw) g_llrawproc_fake_gpu_backend_luts.ev2raw = luts->ev2raw;
    if(luts->mix_curve) g_llrawproc_fake_gpu_backend_luts.mix_curve = luts->mix_curve;
    if(luts->fullres_curve) g_llrawproc_fake_gpu_backend_luts.fullres_curve = luts->fullres_curve;
    if(luts->randn05) g_llrawproc_fake_gpu_backend_luts.randn05 = luts->randn05;
    if(luts->raw2ev) { g_llrawproc_fake_gpu_backend_lut_shadow_valid[0] = 1; g_llrawproc_fake_gpu_backend_lut_shadow[0] = luts->raw2ev[0]; }
    if(luts->ev2raw) { g_llrawproc_fake_gpu_backend_lut_shadow_valid[1] = 1; g_llrawproc_fake_gpu_backend_lut_shadow[1] = luts->ev2raw[0]; }
    if(luts->mix_curve) { g_llrawproc_fake_gpu_backend_lut_shadow_valid[2] = 1; g_llrawproc_fake_gpu_backend_lut_shadow[2] = luts->mix_curve[0]; }
    if(luts->fullres_curve) { g_llrawproc_fake_gpu_backend_lut_shadow_valid[3] = 1; g_llrawproc_fake_gpu_backend_lut_shadow[3] = luts->fullres_curve[0]; }
    if(luts->randn05) { g_llrawproc_fake_gpu_backend_lut_shadow_valid[4] = 1; g_llrawproc_fake_gpu_backend_lut_shadow[4] = luts->randn05[0]; }
    llrawproc_fake_gpu_backend_after_store(2);
    return 0;
}

/* DUALISO-CONFIGURE-CACHE-1 test-only: entry 0 of table `which` (see above) as the fake's latest set_luts took it.
 * Returns 0 when that table was never uploaded since the fake was installed. */
int llrpFakeGpuBackendDeviceLutEntryForTesting(int which, double * value);
int llrpFakeGpuBackendDeviceLutEntryForTesting(int which, double * value)
{
    if(which < 0 || which > 4 || !g_llrawproc_fake_gpu_backend_lut_shadow_valid[which]) return 0;
    if(value) *value = g_llrawproc_fake_gpu_backend_lut_shadow[which];
    return 1;
}

static void llrawproc_fake_gpu_backend_dump_blob(const char * dir, const char * name,
                                                 const void * data, size_t bytes)
{
    char path[1200];
    FILE * f;
    if(!data || bytes == 0) return;
    snprintf(path, sizeof(path), "%s/%s", dir, name);
    f = fopen(path, "wb");
    if(!f) return;
    fwrite(data, 1, bytes, f);
    fclose(f);
}

/* PLAYBACK-CUDA-HONOUR-SCALE-1 r2 (c1): with MLVAPP_FAKE_GPU_RECON_DUMP_DIR set,
 * each fake run writes the exact input, LUTs and scalars a real backend would
 * have received, in tools/gpu/backend/dll_test.cpp's vectors layout, so the
 * production DLL can be replayed on them on a CUDA venue. Test-only. */
static void llrawproc_fake_gpu_backend_dump_vectors(const igpu_recon_frame_t * frame,
                                                    const uint16_t * in_bayer14,
                                                    size_t pixel_count)
{
    const char * dir = getenv("MLVAPP_FAKE_GPU_RECON_DUMP_DIR");
    const igpu_recon_clip_t * c = &g_llrawproc_fake_gpu_backend_clip;
    const igpu_recon_luts_t * l = &g_llrawproc_fake_gpu_backend_luts;
    char path[1200];
    FILE * f;
    if(!dir || !*dir || !frame || !in_bayer14) return;
    llrawproc_fake_gpu_backend_dump_blob(dir, "in.u16", in_bayer14, pixel_count * sizeof(uint16_t));
    llrawproc_fake_gpu_backend_dump_blob(dir, "raw2ev.i32", l->raw2ev,
                                         (size_t)LLRP_GPU_PLAYBACK_RECON_RAW2EV_COUNT * sizeof(int));
    llrawproc_fake_gpu_backend_dump_blob(dir, "ev2raw.i32", l->ev2raw,
                                         (size_t)LLRP_GPU_PLAYBACK_RECON_EV2RAW_COUNT * sizeof(int));
    llrawproc_fake_gpu_backend_dump_blob(dir, "mix_curve.f64", l->mix_curve,
                                         (size_t)LLRP_GPU_PLAYBACK_RECON_RAW2EV_COUNT * sizeof(double));
    llrawproc_fake_gpu_backend_dump_blob(dir, "fullres_curve.f64", l->fullres_curve,
                                         (size_t)LLRP_GPU_PLAYBACK_RECON_RAW2EV_COUNT * sizeof(double));
    if(frame->apply_dither)
    {
        llrawproc_fake_gpu_backend_dump_blob(dir, "randn05.f32", l->randn05,
                                             (size_t)LLRP_GPU_PLAYBACK_RECON_RANDN05_COUNT * sizeof(float));
    }
    snprintf(path, sizeof(path), "%s/scalars.txt", dir);
    f = fopen(path, "w");
    if(!f) return;
    fprintf(f, "width=%d\nheight=%d\nblack_level=%d\nwhite_level=%d\n",
            c->width, c->height, c->black_level, c->white_level);
    fprintf(f, "is_bright=%d,%d,%d,%d\n",
            c->is_bright[0], c->is_bright[1], c->is_bright[2], c->is_bright[3]);
    fprintf(f, "white_darkened=%d\nblack_delta=%d\nev_correction=%.17g\ndark_noise=%.17g\n",
            frame->white_darkened, frame->black_delta, frame->ev_correction, frame->dark_noise);
    fprintf(f, "interp_method=%d\nuse_alias_map=%d\nuse_fullres=%d\nchroma_smooth_method=%d\n",
            frame->interp_method, frame->use_alias_map, frame->use_fullres,
            frame->chroma_smooth_method);
    fprintf(f, "apply_dither=%d\nplayback_preview_scale_factor=%d\n",
            frame->apply_dither, frame->playback_preview_scale_factor);
    fclose(f);
}

static int llrawproc_fake_gpu_backend_run(igpu_recon_backend * b,
                                          const igpu_recon_frame_t * frame,
                                          const uint16_t * in_bayer14,
                                          igpu_recon_out_kind out_kind,
                                          uint16_t * out_bayer16,
                                          unsigned int gl_texture)
{
    const size_t pixel_count = (size_t)g_llrawproc_fake_gpu_backend_clip.width
        * (size_t)g_llrawproc_fake_gpu_backend_clip.height;
    /* DUALISO-GPU-AMAZE-RECON-CUDA-1 (r2 adversary A4): an AMaZE frame is one-shot and EVERY run
     * consumes it, a refused or failing run included, before any return. */
    const int had_amaze_frame = g_llrawproc_fake_gpu_backend_amaze_frame_pending;
    g_llrawproc_fake_gpu_backend_amaze_frame_pending = 0;
    (void)b;
    (void)gl_texture;
    if(!in_bayer14 || pixel_count == 0) return -1;
    llrawproc_fake_gpu_backend_note_armed(IGPU_CUDA_ERROR_CHANNEL_RENDER);
    if(g_llrawproc_fake_gpu_backend_inject_run_rc != 0)
    {
        /* Mirrors a real backend's failure branch: note the CUDA code (if any)
         * into the slot, then return the failing rc. One-shot. */
        const int injected_rc = g_llrawproc_fake_gpu_backend_inject_run_rc;
        g_llrawproc_fake_gpu_backend_inject_run_rc = 0;
        llrawproc_fake_gpu_backend_note_cuda_error(IGPU_CUDA_ERROR_CHANNEL_RENDER,
                                                   g_llrawproc_fake_gpu_backend_inject_cuda_code,
                                                   g_llrawproc_fake_gpu_backend_inject_cuda_name,
                                                   "fake:run");
        return injected_rc;
    }
    {
        g_llrawproc_fake_gpu_backend_last_run_interp = frame ? frame->interp_method : -1;
        g_llrawproc_fake_gpu_backend_last_run_had_amaze_frame = had_amaze_frame;
        if(frame && frame->interp_method == 0)
        {
            ++g_llrawproc_fake_gpu_backend_interp0_runs;
            if(!had_amaze_frame) return 3;
        }
        else if(frame && frame->interp_method != 1)
        {
            return 3;
        }
    }
    llrawproc_fake_gpu_backend_dump_vectors(frame, in_bayer14, pixel_count);
    g_llrawproc_fake_gpu_backend_last_run_reduced_iso_notch =
        g_llrawproc_fake_gpu_backend_reduced_iso_notch;
    memcpy(g_llrawproc_fake_gpu_backend_last_run_is_bright,
           g_llrawproc_fake_gpu_backend_clip.is_bright,
           sizeof(g_llrawproc_fake_gpu_backend_last_run_is_bright));
    g_llrawproc_fake_gpu_backend_last_run_clip = g_llrawproc_fake_gpu_backend_clip;
    g_llrawproc_fake_gpu_backend_last_run_luts = g_llrawproc_fake_gpu_backend_luts;
    g_llrawproc_fake_gpu_backend_last_run_state_valid = 1;
    if(g_llrawproc_fake_gpu_backend_reduced_iso_notch == 1)
        ++g_llrawproc_fake_gpu_backend_runs_with_notch;
    else
        ++g_llrawproc_fake_gpu_backend_runs_without_notch;
    if(out_kind == IGPU_OUT_CPU16)
    {
        if(!out_bayer16) return -1;
        llrawproc_fake_gpu_backend_transform(in_bayer14, out_bayer16, pixel_count);
        if(g_llrawproc_fake_gpu_backend_inject_run_after_output_rc != 0)
        {
            /* r2 adversary 92af8544 A1: the output is written, then a later CUDA call fails. */
            const int injected_rc = g_llrawproc_fake_gpu_backend_inject_run_after_output_rc;
            g_llrawproc_fake_gpu_backend_inject_run_after_output_rc = 0;
            llrawproc_fake_gpu_backend_note_cuda_error(IGPU_CUDA_ERROR_CHANNEL_RENDER, 702,
                                                       "cudaErrorLaunchTimeout", "fake:run_after_output");
            return injected_rc;
        }
    }
    else if(out_kind == IGPU_OUT_DEVICE_BAYER16)
    {
        uint16_t * device_output = (uint16_t *)realloc(
            g_llrawproc_fake_gpu_backend_last_device_output,
            pixel_count * sizeof(uint16_t));
        if(!device_output) return -1;
        g_llrawproc_fake_gpu_backend_last_device_output = device_output;
        llrawproc_fake_gpu_backend_transform(
            in_bayer14, device_output, pixel_count);
        g_llrawproc_fake_gpu_backend_last_device_width =
            g_llrawproc_fake_gpu_backend_clip.width;
        g_llrawproc_fake_gpu_backend_last_device_height =
            g_llrawproc_fake_gpu_backend_clip.height;
    }
    /* IGPU_OUT_GL_TEXTURE: no real GL context on this board. Succeeding
     * without touching gl_texture is sufficient to exercise the token
     * match/mismatch decision above this seam; pixel-level GL parity is a
     * GPU-leg-only proof (see round summary). */
    return 0;
}

static int llrawproc_fake_gpu_backend_preupload_frame(igpu_recon_backend * b,
                                                      uint64_t frame_token,
                                                      const uint16_t * in_bayer14,
                                                      size_t input_bytes,
                                                      int submitted_while_prior_run_active)
{
    uint16_t * copy;
    (void)b;
    if(!in_bayer14 || input_bytes == 0) return -1;
    llrawproc_fake_gpu_backend_note_armed(IGPU_CUDA_ERROR_CHANNEL_PREUPLOAD);
    if(g_llrawproc_fake_gpu_backend_inject_preupload_rc != 0)
    {
        /* As a real preupload's failure branch (e.g. preupload:malloc_device):
         * note the code, return the failing rc, stage nothing. One-shot. */
        const int injected_rc = g_llrawproc_fake_gpu_backend_inject_preupload_rc;
        g_llrawproc_fake_gpu_backend_inject_preupload_rc = 0;
        llrawproc_fake_gpu_backend_note_cuda_error(IGPU_CUDA_ERROR_CHANNEL_PREUPLOAD,
                                                   g_llrawproc_fake_gpu_backend_inject_preupload_cuda_code,
                                                   g_llrawproc_fake_gpu_backend_inject_preupload_cuda_name,
                                                   "fake:preupload");
        return injected_rc;
    }
    copy = (uint16_t *)malloc(input_bytes);
    if(!copy) return -1;
    memcpy(copy, in_bayer14, input_bytes);
    free(g_llrawproc_fake_gpu_backend_preupload_bytes);
    g_llrawproc_fake_gpu_backend_preupload_bytes = copy;
    g_llrawproc_fake_gpu_backend_preupload_byte_count = input_bytes;
    g_llrawproc_fake_gpu_backend_preupload_token = frame_token;
    g_llrawproc_fake_gpu_backend_preupload_submitted_while_prior_run_active =
        submitted_while_prior_run_active;
    return 0;
}

static int llrawproc_fake_gpu_backend_run_preuploaded(igpu_recon_backend * b,
                                                      uint64_t frame_token,
                                                      const igpu_recon_frame_t * frame,
                                                      const uint16_t * in_bayer14,
                                                      igpu_recon_out_kind out_kind,
                                                      uint16_t * out_bayer16,
                                                      unsigned int gl_texture)
{
    const size_t pixel_count = (size_t)g_llrawproc_fake_gpu_backend_clip.width
        * (size_t)g_llrawproc_fake_gpu_backend_clip.height;
    const size_t expected_bytes = pixel_count * sizeof(uint16_t);
    const int token_matches =
        g_llrawproc_fake_gpu_backend_preupload_token != 0
        && g_llrawproc_fake_gpu_backend_preupload_token == frame_token;
    const int bytes_match =
        token_matches
        && g_llrawproc_fake_gpu_backend_preupload_byte_count == expected_bytes
        && in_bayer14 != NULL
        && memcmp(g_llrawproc_fake_gpu_backend_preupload_bytes,
                  in_bayer14,
                  expected_bytes) == 0;

    memset(&g_llrawproc_fake_gpu_backend_last_status,
           0,
           sizeof(g_llrawproc_fake_gpu_backend_last_status));
    g_llrawproc_fake_gpu_backend_last_status.accepted = token_matches ? 1 : 0;
    g_llrawproc_fake_gpu_backend_last_status.used = bytes_match ? 1 : 0;
    g_llrawproc_fake_gpu_backend_last_status.exact_match = bytes_match ? 1 : 0;
    g_llrawproc_fake_gpu_backend_last_status.submitted_while_prior_run_active =
        g_llrawproc_fake_gpu_backend_preupload_submitted_while_prior_run_active;
    g_llrawproc_fake_gpu_backend_last_status.ready_before_run = 1;
    g_llrawproc_fake_gpu_backend_last_status.host_staging_ms = 1.0;
    g_llrawproc_fake_gpu_backend_last_status.upload_ms = 2.0;
    g_llrawproc_fake_gpu_backend_last_status.upload_wait_ms = 0.5;

    /* Real backends run on the current live bytes regardless of whether the
     * preupload was used -- a rejected/mismatched preupload falls back to
     * the ordinary synchronous path, it does not fail the call. This is what
     * lets a test assert output parity between the preuploaded and
     * synchronous paths on a mismatch. */
    return llrawproc_fake_gpu_backend_run(
        b, frame, in_bayer14, out_kind, out_bayer16, gl_texture);
}

static int llrawproc_fake_gpu_backend_last_preupload_status(
    igpu_recon_backend * b, igpu_recon_preupload_status_t * status)
{
    (void)b;
    if(!status) return -1;
    *status = g_llrawproc_fake_gpu_backend_last_status;
    return 0;
}

/* CUDA-RECON-DUALISO-TIMER-SPLIT-1 r2 test-only: the fake's timing getter
 * sleeps this many ms (0, the default, sleeps not at all), so a test can pin
 * where a slow timing read is booked in the dual_iso split. */
static volatile LONG g_llrawproc_fake_gpu_backend_last_timing_delay_ms = 0;

void llrpSetFakeGpuBackendLastTimingDelayMsForTesting(int delay_ms);
void llrpSetFakeGpuBackendLastTimingDelayMsForTesting(int delay_ms)
{
    InterlockedExchange(&g_llrawproc_fake_gpu_backend_last_timing_delay_ms,
                        (LONG)(delay_ms > 0 ? delay_ms : 0));
}

static int llrawproc_fake_gpu_backend_last_timing(igpu_recon_backend * b,
                                                   igpu_recon_timing_t * t)
{
    const LONG delay_ms =
        InterlockedCompareExchange(&g_llrawproc_fake_gpu_backend_last_timing_delay_ms, 0, 0);
    (void)b;
    if(delay_ms > 0) Sleep((DWORD)delay_ms);
    if(!t) return -1;
    memset(t, 0, sizeof(*t));
    t->upload_ms = 1.0;
    t->kernel_ms = 1.0;
    t->download_ms = 1.0;
    t->total_ms = 3.0;
    return 0;
}

static int llrawproc_fake_gpu_backend_take_cuda_error(int channel, igpu_cuda_error_t * out)
{
    llrawprocFakeGpuCudaErrorRing_t * r;
    InterlockedIncrement(&g_llrawproc_fake_gpu_backend_locked_error_calls);
    if(!out || channel < 0 || channel > 1) return -1;
    r = &g_llrawproc_fake_gpu_backend_cuda_errors[channel];
    memset(out, 0, sizeof(*out));
    if(r->size == 0) return 0;
    *out = r->note[r->oldest];
    r->oldest = (r->oldest + 1) % LLRAWPROC_FAKE_GPU_CUDA_ERROR_PENDING;
    --r->size;
    __atomic_store_n(&g_llrawproc_fake_gpu_backend_cuda_error_pending[channel], r->size, __ATOMIC_RELAXED);
    return 0;
}

/* r5: as igpu_cuda_error_slot.h's drain(). */
static int llrawproc_fake_gpu_backend_drain_cuda_errors(int channel,
                                                        igpu_cuda_error_t * out,
                                                        int capacity,
                                                        unsigned long long * dropped)
{
    llrawprocFakeGpuCudaErrorRing_t * r;
    int i, n;
    InterlockedIncrement(&g_llrawproc_fake_gpu_backend_locked_error_calls);
    if(!out || capacity < LLRAWPROC_FAKE_GPU_CUDA_ERROR_PENDING || channel < 0 || channel > 1) return -1;
    r = &g_llrawproc_fake_gpu_backend_cuda_errors[channel];
    n = r->size;
    for(i = 0; i < n; ++i)
        out[i] = r->note[(r->oldest + i) % LLRAWPROC_FAKE_GPU_CUDA_ERROR_PENDING];
    r->oldest = 0;
    r->size = 0;
    __atomic_store_n(&g_llrawproc_fake_gpu_backend_cuda_error_pending[channel], 0, __ATOMIC_RELAXED);
    if(dropped) *dropped = r->dropped - r->dropped_reported;
    r->dropped_reported = r->dropped;
    return n;
}

static const volatile long * llrawproc_fake_gpu_backend_cuda_error_pending_word(int channel)
{
    if(channel < 0 || channel > 1) return NULL;
    return &g_llrawproc_fake_gpu_backend_cuda_error_pending[channel];
}

/* r7: as igpu_cuda_error_slot.h's sequence_word(): the sequence number of the newest note (0 = none yet), no lock. */
static const volatile unsigned long long * llrawproc_fake_gpu_backend_cuda_error_sequence_word(void)
{
    return &g_llrawproc_fake_gpu_backend_cuda_error_count;
}

/* r7 test-only: the fake's locked error-export calls so far; reset (non-zero) zeroes the count after reading it. */
long llrpFakeGpuBackendLockedErrorCallsForTesting(int reset);
long llrpFakeGpuBackendLockedErrorCallsForTesting(int reset)
{
    return reset ? InterlockedExchange(&g_llrawproc_fake_gpu_backend_locked_error_calls, 0)
                 : InterlockedCompareExchange(&g_llrawproc_fake_gpu_backend_locked_error_calls, 0, 0);
}

/* Test-only: the fake's next run returns rc (non-zero) and, when cuda_code is
 * non-zero, first notes (cuda_code, name) on the RENDER channel, as a real
 * backend's CK failure branch does. */
void llrpFakeGpuBackendInjectRunFailureForTesting(int rc, int cuda_code, const char * name);
void llrpFakeGpuBackendInjectRunFailureForTesting(int rc, int cuda_code, const char * name)
{
    g_llrawproc_fake_gpu_backend_inject_run_rc = rc;
    g_llrawproc_fake_gpu_backend_inject_cuda_code = cuda_code;
    snprintf(g_llrawproc_fake_gpu_backend_inject_cuda_name,
             sizeof(g_llrawproc_fake_gpu_backend_inject_cuda_name),
             "%s", name ? name : "");
}

/* DUALISO-GPU-AMAZE-RECON-CUDA-1 r2 (adversary A2) test-only: the fake's next set_amaze_frame
 * returns rc (non-zero) and, when cuda_code is non-zero, first notes (cuda_code, name) on the
 * RENDER channel (site "fake:set_amaze_frame"), as the CUDA setter's CK failure branch does. */
void llrpFakeGpuBackendInjectAmazeFrameFailureForTesting(int rc, int cuda_code, const char * name);
void llrpFakeGpuBackendInjectAmazeFrameFailureForTesting(int rc, int cuda_code, const char * name)
{
    g_llrawproc_fake_gpu_backend_inject_amaze_rc = rc;
    g_llrawproc_fake_gpu_backend_inject_amaze_cuda_code = cuda_code;
    snprintf(g_llrawproc_fake_gpu_backend_inject_amaze_cuda_name,
             sizeof(g_llrawproc_fake_gpu_backend_inject_amaze_cuda_name),
             "%s", name ? name : "");
}

/* DUALISO-GPU-AMAZE-RECON-CUDA-1 r2 (adversary 92af8544 A1) test-only: the fake's next CPU16 run
 * writes its output into the caller's buffer and THEN returns rc (non-zero), noting 702. */
void llrpFakeGpuBackendInjectRunFailureAfterOutputForTesting(int rc);
void llrpFakeGpuBackendInjectRunFailureAfterOutputForTesting(int rc)
{
    g_llrawproc_fake_gpu_backend_inject_run_after_output_rc = rc;
}

/* Test-only: the fake's next preupload_frame returns rc (non-zero) and, when
 * cuda_code is non-zero, first notes it on the PREUPLOAD channel (site
 * fake:preupload). */
void llrpFakeGpuBackendInjectPreuploadFailureForTesting(int rc, int cuda_code, const char * name);
void llrpFakeGpuBackendInjectPreuploadFailureForTesting(int rc, int cuda_code, const char * name)
{
    g_llrawproc_fake_gpu_backend_inject_preupload_rc = rc;
    g_llrawproc_fake_gpu_backend_inject_preupload_cuda_code = cuda_code;
    snprintf(g_llrawproc_fake_gpu_backend_inject_preupload_cuda_name,
             sizeof(g_llrawproc_fake_gpu_backend_inject_preupload_cuda_name),
             "%s", name ? name : "");
}

/* Test-only (r4): note a code on a channel without failing any call, as a
 * failure branch on another thread does between a call's note and its
 * capture. */
void llrpFakeGpuBackendNoteCudaErrorForTesting(int channel, int cuda_code, const char * name, const char * site);
void llrpFakeGpuBackendNoteCudaErrorForTesting(int channel, int cuda_code, const char * name, const char * site)
{
    llrawproc_fake_gpu_backend_note_cuda_error(channel, cuda_code, name, site);
}

/* Test-only (r5): arm a note the fake makes INSIDE its next call on `channel`
 * (run / run_preuploaded for render, preupload_frame for preupload), before
 * that call's injected failure notes its own code. Arms in order; up to 4. */
void llrpFakeGpuBackendArmCudaNoteForTesting(int channel, int cuda_code, const char * name, const char * site);
void llrpFakeGpuBackendArmCudaNoteForTesting(int channel, int cuda_code, const char * name, const char * site)
{
    llrawprocFakeGpuCudaErrorArmed_t * a;
    if(channel < 0 || channel > 1
     || g_llrawproc_fake_gpu_backend_cuda_error_armed_count[channel] >= LLRAWPROC_FAKE_GPU_CUDA_ERROR_ARMED_MAX)
        return;
    a = &g_llrawproc_fake_gpu_backend_cuda_error_armed[channel]
                                                      [g_llrawproc_fake_gpu_backend_cuda_error_armed_count[channel]++];
    a->code = cuda_code;
    snprintf(a->name, sizeof(a->name), "%s", name ? name : "");
    snprintf(a->site, sizeof(a->site), "%s", site ? site : "");
}

/* Test-only (r5): the fake's pending count on a channel (what the entry check
 * reads), and its monotonic dropped count. */
long llrpFakeGpuBackendCudaErrorsPendingForTesting(int channel, unsigned long long * dropped_total);
long llrpFakeGpuBackendCudaErrorsPendingForTesting(int channel, unsigned long long * dropped_total)
{
    if(channel < 0 || channel > 1) return -1;
    if(dropped_total) *dropped_total = g_llrawproc_fake_gpu_backend_cuda_errors[channel].dropped;
    return __atomic_load_n(&g_llrawproc_fake_gpu_backend_cuda_error_pending[channel], __ATOMIC_RELAXED);
}

static int llrawproc_fake_gpu_backend_last_device_output(
    igpu_recon_backend * b,
    const uint16_t ** device_bayer16,
    int * width,
    int * height)
{
    (void)b;
    if(!g_llrawproc_fake_gpu_backend_last_device_output) return -1;
    if(device_bayer16) *device_bayer16 = g_llrawproc_fake_gpu_backend_last_device_output;
    if(width) *width = g_llrawproc_fake_gpu_backend_last_device_width;
    if(height) *height = g_llrawproc_fake_gpu_backend_last_device_height;
    return 0;
}

static int llrawproc_fake_gpu_backend_retain_last_device_output(
    igpu_recon_backend * b,
    const uint16_t ** device_bayer16,
    int * width,
    int * height,
    uint64_t * token)
{
    const int rc = llrawproc_fake_gpu_backend_last_device_output(
        b, device_bayer16, width, height);
    if(rc != 0) return rc;
    if(token) *token = g_llrawproc_fake_gpu_backend_next_token++;
    ++g_llrawproc_fake_gpu_backend_in_use_count;
    return 0;
}

static int llrawproc_fake_gpu_backend_release_retained_device_output(
    igpu_recon_backend * b, uint64_t token)
{
    (void)b;
    (void)token;
    InterlockedIncrement64(&g_llrawproc_fake_gpu_backend_release_calls);
    if(g_llrawproc_fake_gpu_backend_in_use_count > 0)
    {
        --g_llrawproc_fake_gpu_backend_in_use_count;
    }
    return 0;
}

/* r6: as igpu_recon_reset_gl_texture_resources, whose cudaSetDevice failure
 * notes reset_gl:set_device: it notes what the test armed. */
static int llrawproc_fake_gpu_backend_reset_gl_texture_resources(igpu_recon_backend * b)
{
    (void)b;
    llrawproc_fake_gpu_backend_note_armed(IGPU_CUDA_ERROR_CHANNEL_RENDER);
    return 0;
}

/* PLAYBACK-BACKEND-STARTUP-LOSS-CLIP-KEY-1 r5 test-only (adversary faf16828:A1): called by the fake's destroy, which the
 * create-for-testing route also uses, as igpu_recon_destroy's GL cache reset on a backend that holds a cached GL resource
 * notes gl_cache:unregister while a backend replacement releases it. NULL in the app. */
typedef void (*llrawproc_gpu_destroy_for_testing_fn)(void * backend);
static llrawproc_gpu_destroy_for_testing_fn g_llrawproc_gpu_destroy_for_testing = NULL;
int llrpSetGpuReconDestroyForTesting(void (*destroy)(void * backend));
int llrpSetGpuReconDestroyForTesting(void (*destroy)(void * backend))
{
    g_llrawproc_gpu_destroy_for_testing = destroy;
    return 1;
}

/* r6: as igpu_recon_destroy, whose GL cache reset can note gl_cache:unregister
 * just before the DLL is freed: it notes what the test armed. */
static void llrawproc_fake_gpu_backend_destroy(igpu_recon_backend * b)
{
    llrawproc_fake_gpu_backend_note_armed(IGPU_CUDA_ERROR_CHANNEL_RENDER);
    if(g_llrawproc_gpu_destroy_for_testing) g_llrawproc_gpu_destroy_for_testing((void *)b);
}

/* Test-only hook: install (1) or remove (0) the fake backend above in place
 * of any real DLL-loaded backend. Installing releases whatever backend is
 * currently configured (real or fake); removing releases the fake and
 * leaves the next call to load a real backend normally. */
int llrpInstallFakeGpuPlaybackReconBackendForTesting(int install);
int llrpInstallFakeGpuPlaybackReconBackendForTesting(int install)
{
    llrawprocGpuExportBackend_t * g = &g_llrawproc_gpu_export_backend;
    pthread_mutex_lock(&g_llrawproc_gpu_recon_backend_mutex);
    llrawproc_gpu_recon_drain_deferred_releases_locked();
    llrawproc_gpu_export_backend_release(g);
    free(g_llrawproc_fake_gpu_backend_preupload_bytes);
    g_llrawproc_fake_gpu_backend_preupload_bytes = NULL;
    g_llrawproc_fake_gpu_backend_preupload_byte_count = 0;
    g_llrawproc_fake_gpu_backend_preupload_token = 0;
    free(g_llrawproc_fake_gpu_backend_last_device_output);
    g_llrawproc_fake_gpu_backend_last_device_output = NULL;
    g_llrawproc_fake_gpu_backend_last_device_width = 0;
    g_llrawproc_fake_gpu_backend_last_device_height = 0;
    memset(&g_llrawproc_fake_gpu_backend_clip, 0, sizeof(g_llrawproc_fake_gpu_backend_clip));
    memset(&g_llrawproc_fake_gpu_backend_luts, 0, sizeof(g_llrawproc_fake_gpu_backend_luts));
    memset(g_llrawproc_fake_gpu_backend_lut_shadow_valid, 0, sizeof(g_llrawproc_fake_gpu_backend_lut_shadow_valid));
    memset(g_llrawproc_fake_gpu_backend_lut_shadow, 0, sizeof(g_llrawproc_fake_gpu_backend_lut_shadow));
    memset(&g_llrawproc_fake_gpu_backend_last_status, 0, sizeof(g_llrawproc_fake_gpu_backend_last_status));
    g_llrawproc_fake_gpu_backend_next_token = 1;
    g_llrawproc_fake_gpu_backend_in_use_count = 0;
    g_llrawproc_fake_gpu_backend_freed_in_use = 0;
    g_llrawproc_fake_gpu_backend_reduced_iso_notch = 0;
    g_llrawproc_fake_gpu_backend_last_run_reduced_iso_notch = -1;
    g_llrawproc_fake_gpu_backend_runs_with_notch = 0;
    g_llrawproc_fake_gpu_backend_runs_without_notch = 0;
    g_llrawproc_fake_gpu_backend_notch_set_calls = 0;
    g_llrawproc_fake_gpu_backend_pattern_set_calls = 0;
    llrawproc_fake_gpu_backend_free_amaze_frame();
    g_llrawproc_fake_gpu_backend_amaze_set_calls = 0;
    g_llrawproc_fake_gpu_backend_interp0_runs = 0;
    g_llrawproc_fake_gpu_backend_last_run_interp = -1;
    g_llrawproc_fake_gpu_backend_last_run_had_amaze_frame = 0;
    memset(g_llrawproc_fake_gpu_backend_last_run_is_bright, 0xff, sizeof(g_llrawproc_fake_gpu_backend_last_run_is_bright));
    memset(&g_llrawproc_fake_gpu_backend_last_run_clip, 0, sizeof(g_llrawproc_fake_gpu_backend_last_run_clip));
    memset(&g_llrawproc_fake_gpu_backend_last_run_luts, 0, sizeof(g_llrawproc_fake_gpu_backend_last_run_luts));
    g_llrawproc_fake_gpu_backend_last_run_state_valid = 0;
    memset(&g_llrawproc_fake_gpu_backend_luts, 0, sizeof(g_llrawproc_fake_gpu_backend_luts));
    memset(&g_llrawproc_fake_gpu_backend_clip, 0, sizeof(g_llrawproc_fake_gpu_backend_clip));
    memset(g_llrawproc_fake_gpu_backend_cuda_errors, 0, sizeof(g_llrawproc_fake_gpu_backend_cuda_errors));
    g_llrawproc_fake_gpu_backend_cuda_error_pending[0] = 0;
    g_llrawproc_fake_gpu_backend_cuda_error_pending[1] = 0;
    g_llrawproc_fake_gpu_backend_cuda_error_armed_count[0] = 0;
    g_llrawproc_fake_gpu_backend_cuda_error_armed_count[1] = 0;
    g_llrawproc_fake_gpu_backend_cuda_error_count = 0;
    g_llrawproc_fake_gpu_backend_inject_run_rc = 0;
    g_llrawproc_fake_gpu_backend_inject_cuda_code = 0;
    g_llrawproc_fake_gpu_backend_inject_cuda_name[0] = '\0';
    g_llrawproc_fake_gpu_backend_inject_preupload_rc = 0;
    g_llrawproc_fake_gpu_backend_inject_preupload_cuda_code = 0;
    g_llrawproc_fake_gpu_backend_inject_preupload_cuda_name[0] = '\0';
    g_llrawproc_fake_gpu_backend_inject_amaze_rc = 0;
    g_llrawproc_fake_gpu_backend_inject_amaze_cuda_code = 0;
    g_llrawproc_fake_gpu_backend_inject_amaze_cuda_name[0] = '\0';
    g_llrawproc_fake_gpu_backend_inject_run_after_output_rc = 0;
    if(install)
    {
        g->backend = (igpu_recon_backend *)&g_llrawproc_fake_gpu_backend_sentinel;
        g->attempted = 1;
        g->unavailable = 0;
        snprintf(g->backend_name, sizeof(g->backend_name), "%s", "fake-test-backend");
        snprintf(g->dll_path, sizeof(g->dll_path), "%s", "<in-process-fake>");
        snprintf(g->dll_resolved_path, sizeof(g->dll_resolved_path), "%s", "<in-process-fake>");
        g->abi_version = llrawproc_fake_gpu_backend_abi_version;
        g->describe = llrawproc_fake_gpu_backend_describe;
        g->set_clip = llrawproc_fake_gpu_backend_set_clip;
        g->set_luts = llrawproc_fake_gpu_backend_set_luts;
        g->run = llrawproc_fake_gpu_backend_run;
        g->preupload_frame = llrawproc_fake_gpu_backend_preupload_frame;
        g->run_preuploaded = llrawproc_fake_gpu_backend_run_preuploaded;
        g->last_preupload_status = llrawproc_fake_gpu_backend_last_preupload_status;
        g->last_timing = llrawproc_fake_gpu_backend_last_timing;
        g->last_device_output = llrawproc_fake_gpu_backend_last_device_output;
        g->retain_last_device_output = llrawproc_fake_gpu_backend_retain_last_device_output;
        g->release_retained_device_output = llrawproc_fake_gpu_backend_release_retained_device_output;
        g->set_reduced_iso_notch = llrawproc_fake_gpu_backend_set_reduced_iso_notch;
        g->set_iso_pattern = llrawproc_fake_gpu_backend_set_iso_pattern;
        g->set_amaze_frame = llrawproc_fake_gpu_backend_set_amaze_frame;
        g->reset_gl_texture_resources = llrawproc_fake_gpu_backend_reset_gl_texture_resources;
        g->destroy = llrawproc_fake_gpu_backend_destroy;
        g->take_cuda_error = llrawproc_fake_gpu_backend_take_cuda_error;
        g->drain_cuda_errors = llrawproc_fake_gpu_backend_drain_cuda_errors;
        g->cuda_error_pending[0] = llrawproc_fake_gpu_backend_cuda_error_pending_word(0);
        g->cuda_error_pending[1] = llrawproc_fake_gpu_backend_cuda_error_pending_word(1);
        g_llrawproc_fake_gpu_backend_installed = 1;
    }
    else
    {
        g_llrawproc_fake_gpu_backend_installed = 0;
    }
    pthread_mutex_unlock(&g_llrawproc_gpu_recon_backend_mutex);
    llrawproc_gpu_recon_wake_waiters();
    return 1;
}

/* r6 test-only: the create-failure branch on the installed fake, as if create
 * had noted what the test armed and returned NULL. The fake is released. */
int llrpFakeGpuBackendFailCreateForTesting(void);
int llrpFakeGpuBackendFailCreateForTesting(void)
{
    llrawprocGpuExportBackend_t * g = &g_llrawproc_gpu_export_backend;
    if(!g_llrawproc_fake_gpu_backend_installed) return 0;
    pthread_mutex_lock(&g_llrawproc_gpu_recon_backend_mutex);
    llrawproc_gpu_recon_drain_deferred_releases_locked();
    llrawproc_fake_gpu_backend_note_armed(IGPU_CUDA_ERROR_CHANNEL_RENDER);
    g->backend = NULL;
    llrawproc_gpu_export_backend_create_failed(g, "<in-process-fake>", "fake-test-backend");
    g_llrawproc_fake_gpu_backend_installed = 0;
    pthread_mutex_unlock(&g_llrawproc_gpu_recon_backend_mutex);
    llrawproc_gpu_recon_wake_waiters();
    return 1;
}

/* GPU-FIELD-TELEMETRY-EXIT-DEADLINE-1 test-only: take (1) or release (0) the
 * backend mutex, as a backend call stuck at app close holds it. The thread
 * that took it releases it. */
void llrpHoldGpuReconBackendMutexForTesting(int hold);
void llrpHoldGpuReconBackendMutexForTesting(int hold)
{
    if(hold)
    {
        pthread_mutex_lock(&g_llrawproc_gpu_recon_backend_mutex);
        llrawproc_gpu_recon_drain_deferred_releases_locked();
    }
    else { pthread_mutex_unlock(&g_llrawproc_gpu_recon_backend_mutex); llrawproc_gpu_recon_wake_waiters(); }
}

/* GPU-DEVICE-LOSS-SELF-HEAL-1 r10 test-only: how many frames have passed
 * run_backend's check before the lock and reached the backend mutex. */
long llrpGpuReconBackendLockArrivalsForTesting(void);
long llrpGpuReconBackendLockArrivalsForTesting(void)
{
    return InterlockedCompareExchange(&g_llrawproc_gpu_recon_lock_arrivals, 0, 0);
}

/* TEST SEAM (GPU-LOSS-EMIT-BEFORE-UNLOCK-1), not a production feature: only
 * tests/pipeline/test_gpu_device_loss_selfheal.cpp sets the hook. Called by
 * each capturing section (run_backend, the preupload, the GL reset and the
 * teardown drain) right after it releases the backend mutex (and the bypass
 * claim) and before it emits to the telemetry sink: the gap a test holds open.
 * NULL (the default, and always in the app) calls nothing: one pointer load.
 * r4 (Iverson 6227232346): the slot is written with InterlockedExchangePointer and
 * read with InterlockedCompareExchangePointer(&p, NULL, NULL), like the file's other
 * cross-thread state (InterlockedExchange in llrpSetGpuCudaSuppressed), not a plain
 * volatile load/store. The slot holds the function pointer as a PVOID. */
static PVOID volatile g_llrawproc_gpu_recon_after_unlock_hook = NULL;

void llrpSetGpuReconAfterUnlockHookForTesting(void (*hook)(void));
void llrpSetGpuReconAfterUnlockHookForTesting(void (*hook)(void))
{
    InterlockedExchangePointer(&g_llrawproc_gpu_recon_after_unlock_hook, (PVOID)hook);
}

static void llrawproc_gpu_recon_after_unlock_for_testing(void)
{
    void (*hook)(void) = (void (*)(void))InterlockedCompareExchangePointer(
        &g_llrawproc_gpu_recon_after_unlock_hook, NULL, NULL);
    if(hook) hook();
}

/* Test-only: model an older DLL (present=0) that lacks
 * igpu_recon_set_reduced_iso_notch, or restore the symbol (present=1). */
int llrpSetFakeGpuBackendReducedIsoNotchSymbolForTesting(int present);
int llrpSetFakeGpuBackendReducedIsoNotchSymbolForTesting(int present)
{
    llrawprocGpuExportBackend_t * g = &g_llrawproc_gpu_export_backend;
    if(!g_llrawproc_fake_gpu_backend_installed) return 0;
    pthread_mutex_lock(&g_llrawproc_gpu_recon_backend_mutex);
    llrawproc_gpu_recon_drain_deferred_releases_locked();
    g->set_reduced_iso_notch =
        present ? llrawproc_fake_gpu_backend_set_reduced_iso_notch : NULL;
    if(!present) g_llrawproc_fake_gpu_backend_reduced_iso_notch = 0;
    /* DUALISO-CONFIGURE-CACHE-1: the symbol came or went, so what was last told to it is unknown. */
    g->notch_configured = 0;
    pthread_mutex_unlock(&g_llrawproc_gpu_recon_backend_mutex);
    llrawproc_gpu_recon_wake_waiters();
    return 1;
}

/* DUALISO-CONFIGURE-CACHE-1 test-only: model an older DLL (present=0) that lacks
 * igpu_recon_set_iso_pattern, or restore the symbol (present=1). */
int llrpSetFakeGpuBackendIsoPatternSymbolForTesting(int present);
int llrpSetFakeGpuBackendIsoPatternSymbolForTesting(int present)
{
    llrawprocGpuExportBackend_t * g = &g_llrawproc_gpu_export_backend;
    if(!g_llrawproc_fake_gpu_backend_installed) return 0;
    pthread_mutex_lock(&g_llrawproc_gpu_recon_backend_mutex);
    llrawproc_gpu_recon_drain_deferred_releases_locked();
    g->set_iso_pattern = present ? llrawproc_fake_gpu_backend_set_iso_pattern : NULL;
    pthread_mutex_unlock(&g_llrawproc_gpu_recon_backend_mutex);
    llrawproc_gpu_recon_wake_waiters();
    return 1;
}

/* DUALISO-GPU-AMAZE-RECON-CUDA-1 test-only: model an older DLL (present=0) that lacks
 * igpu_recon_set_amaze_frame, or restore the symbol (present=1). */
int llrpSetFakeGpuBackendAmazeFrameSymbolForTesting(int present);
int llrpSetFakeGpuBackendAmazeFrameSymbolForTesting(int present)
{
    llrawprocGpuExportBackend_t * g = &g_llrawproc_gpu_export_backend;
    if(!g_llrawproc_fake_gpu_backend_installed) return 0;
    pthread_mutex_lock(&g_llrawproc_gpu_recon_backend_mutex);
    llrawproc_gpu_recon_drain_deferred_releases_locked();
    g->set_amaze_frame = present ? llrawproc_fake_gpu_backend_set_amaze_frame : NULL;
    pthread_mutex_unlock(&g_llrawproc_gpu_recon_backend_mutex);
    llrawproc_gpu_recon_wake_waiters();
    return 1;
}

/* DUALISO-GPU-AMAZE-RECON-CUDA-1 test-only: what the fake's AMaZE seam saw. The interpolation of its
 * latest run (-1 before any), whether that run had a fresh AMaZE frame, how many interp-0 runs and
 * set_amaze_frame calls it took, and the copy of the latest AMaZE frame it accepted (planes of
 * rows x stride floats, squeezed[rows], mask[1<<20]; NULL when none). Returns the interp-0 run count. */
uint64_t llrpFakeGpuBackendAmazeStateForTesting(int * last_run_interp,
                                                int * last_run_had_amaze_frame,
                                                uint64_t * set_calls,
                                                const float ** red,
                                                const float ** green,
                                                const float ** blue,
                                                const int ** squeezed,
                                                int * stride,
                                                int * rows,
                                                const uint8_t ** mask,
                                                uint64_t * mask_generation);
uint64_t llrpFakeGpuBackendAmazeStateForTesting(int * last_run_interp,
                                                int * last_run_had_amaze_frame,
                                                uint64_t * set_calls,
                                                const float ** red,
                                                const float ** green,
                                                const float ** blue,
                                                const int ** squeezed,
                                                int * stride,
                                                int * rows,
                                                const uint8_t ** mask,
                                                uint64_t * mask_generation)
{
    if(last_run_interp) *last_run_interp = g_llrawproc_fake_gpu_backend_last_run_interp;
    if(last_run_had_amaze_frame) *last_run_had_amaze_frame = g_llrawproc_fake_gpu_backend_last_run_had_amaze_frame;
    if(set_calls) *set_calls = g_llrawproc_fake_gpu_backend_amaze_set_calls;
    if(red) *red = g_llrawproc_fake_gpu_backend_amaze_planes[0];
    if(green) *green = g_llrawproc_fake_gpu_backend_amaze_planes[1];
    if(blue) *blue = g_llrawproc_fake_gpu_backend_amaze_planes[2];
    if(squeezed) *squeezed = g_llrawproc_fake_gpu_backend_amaze_squeezed;
    if(stride) *stride = g_llrawproc_fake_gpu_backend_amaze_stride;
    if(rows) *rows = g_llrawproc_fake_gpu_backend_amaze_rows;
    if(mask) *mask = g_llrawproc_fake_gpu_backend_amaze_mask;
    if(mask_generation) *mask_generation = g_llrawproc_fake_gpu_backend_amaze_mask_generation;
    return g_llrawproc_fake_gpu_backend_interp0_runs;
}

/* DUALISO-CONFIGURE-CACHE-1 test-only: how many set_iso_pattern calls the fake took, and the ISO pattern
 * its most recent run saw ({-1,-1,-1,-1} before any run). */
void llrpFakeGpuBackendIsoPatternStateForTesting(uint64_t * set_calls, int * last_run_is_bright4);
void llrpFakeGpuBackendIsoPatternStateForTesting(uint64_t * set_calls, int * last_run_is_bright4)
{
    if(set_calls) *set_calls = g_llrawproc_fake_gpu_backend_pattern_set_calls;
    if(last_run_is_bright4)
        memcpy(last_run_is_bright4, g_llrawproc_fake_gpu_backend_last_run_is_bright,
               sizeof(g_llrawproc_fake_gpu_backend_last_run_is_bright));
}

/* DUALISO-CONFIGURE-CACHE-1 test-only: the whole backend state the fake's latest run executed under: the clip it
 * held (dims, levels, ISO pattern), the LUT pointers it held and its notch flag. Returns 0 before any run. */
int llrpFakeGpuBackendLastRunStateForTesting(int * width, int * height, int * black, int * white,
                                             int * is_bright4, const void ** raw2ev, const void ** ev2raw,
                                             const void ** mix, const void ** fullres, const void ** randn,
                                             int * notch);
int llrpFakeGpuBackendLastRunStateForTesting(int * width, int * height, int * black, int * white,
                                             int * is_bright4, const void ** raw2ev, const void ** ev2raw,
                                             const void ** mix, const void ** fullres, const void ** randn,
                                             int * notch)
{
    if(!g_llrawproc_fake_gpu_backend_last_run_state_valid) return 0;
    if(width) *width = g_llrawproc_fake_gpu_backend_last_run_clip.width;
    if(height) *height = g_llrawproc_fake_gpu_backend_last_run_clip.height;
    if(black) *black = g_llrawproc_fake_gpu_backend_last_run_clip.black_level;
    if(white) *white = g_llrawproc_fake_gpu_backend_last_run_clip.white_level;
    if(is_bright4) memcpy(is_bright4, g_llrawproc_fake_gpu_backend_last_run_clip.is_bright, 4 * sizeof(int));
    if(raw2ev) *raw2ev = g_llrawproc_fake_gpu_backend_last_run_luts.raw2ev;
    if(ev2raw) *ev2raw = g_llrawproc_fake_gpu_backend_last_run_luts.ev2raw;
    if(mix) *mix = g_llrawproc_fake_gpu_backend_last_run_luts.mix_curve;
    if(fullres) *fullres = g_llrawproc_fake_gpu_backend_last_run_luts.fullres_curve;
    if(randn) *randn = g_llrawproc_fake_gpu_backend_last_run_luts.randn05;
    if(notch) *notch = g_llrawproc_fake_gpu_backend_last_run_reduced_iso_notch;
    return 1;
}

/* Test-only: the notch flag the most recent fake run saw (-1 before any run),
 * how many runs saw 1 and 0, and how many set() calls the seam made. */
void llrpFakeGpuBackendReducedIsoNotchStateForTesting(int * last_run_flag,
                                                      uint64_t * runs_with_notch,
                                                      uint64_t * runs_without_notch,
                                                      uint64_t * set_calls);
void llrpFakeGpuBackendReducedIsoNotchStateForTesting(int * last_run_flag,
                                                      uint64_t * runs_with_notch,
                                                      uint64_t * runs_without_notch,
                                                      uint64_t * set_calls)
{
    if(last_run_flag) *last_run_flag = g_llrawproc_fake_gpu_backend_last_run_reduced_iso_notch;
    if(runs_with_notch) *runs_with_notch = g_llrawproc_fake_gpu_backend_runs_with_notch;
    if(runs_without_notch) *runs_without_notch = g_llrawproc_fake_gpu_backend_runs_without_notch;
    if(set_calls) *set_calls = g_llrawproc_fake_gpu_backend_notch_set_calls;
}

/* Test-only hook: clear the sticky LoadLibrary result so a focused test can
 * exercise missing-DLL fallback without poisoning later in-process cases. */
int llrpResetGpuExportBackendForTesting(void);
int llrpResetGpuExportBackendForTesting(void)
{
    llrawproc_gpu_export_backend_release(&g_llrawproc_gpu_export_backend);
    g_llrawproc_fake_gpu_backend_installed = 0; InterlockedExchange(&g_llrawproc_gpu_recon_default_absence_pinned, 0); InterlockedExchange(&g_llrawproc_gpu_recon_pinned_off, 0);   /* r19 (4dd9315f:A1, 6a14e44d:A6) */
    llrawproc_gpu_export_reset_last_run_state();
    return 1;
}

int llrpGpuExportBackendAttemptedForTesting(void);
int llrpGpuExportBackendAttemptedForTesting(void)
{
    return g_llrawproc_gpu_export_backend.attempted;
} int llrpGpuExportBackendReleasesForTesting(void); int llrpGpuExportBackendReleasesForTesting(void) { return (int)InterlockedCompareExchange(&g_llrawproc_gpu_export_release_count, 0, 0); }   /* r22 (25cc9c1e:A1) */

int llrpGpuExportBackendUnavailableForTesting(void);
int llrpGpuExportBackendUnavailableForTesting(void)
{
    return g_llrawproc_gpu_export_backend.unavailable;
}

/* PLAYBACK-BACKEND-STARTUP-LOSS-CLIP-KEY-1 r8 (adversary 301908d5:A1): every export lookup of the loader goes through here,
 * so each GetProcAddress (it takes the loader lock) starts only after a fresh probe deadline read of its own, never on an
 * earlier lookup's or callback's. Past the deadline it looks nothing up, returns NULL and sets *refused (it stays set, and
 * every later lookup refuses too), and the loader abandons the module once the lookups end: a refused lookup is never read
 * as a missing export of a live backend. Test-only: a hook called with each name just before the lookup's deadline read
 * (the fake clock of PlaybackBackendApply.EveryLoaderLookupStartsBeforeTheDeadlineAcrossEveryLookupPosition), and the count of
 * the lookups made. */
static void (*g_llrawproc_gpu_export_lookup_hook_for_testing)(const char * name) = NULL;
static volatile LONG g_llrawproc_gpu_export_lookups_made = 0;
void llrpSetGpuExportLookupHookForTesting(void (*hook)(const char * name));
void llrpSetGpuExportLookupHookForTesting(void (*hook)(const char * name)) { g_llrawproc_gpu_export_lookup_hook_for_testing = hook; }
long llrpGpuExportLookupsMadeForTesting(int reset);
long llrpGpuExportLookupsMadeForTesting(int reset)
{
    return reset ? InterlockedExchange(&g_llrawproc_gpu_export_lookups_made, 0)
                 : InterlockedCompareExchange(&g_llrawproc_gpu_export_lookups_made, 0, 0);
}

static FARPROC llrawproc_gpu_export_lookup(HMODULE dll, const char * name, int * refused)
{
    if(g_llrawproc_gpu_export_lookup_hook_for_testing) g_llrawproc_gpu_export_lookup_hook_for_testing(name);
    if(*refused || llrpGpuPlaybackReconWedged()) { *refused = 1; return NULL; }
    InterlockedIncrement(&g_llrawproc_gpu_export_lookups_made);
    return GetProcAddress(dll, name);
}

static FARPROC llrawproc_gpu_export_resolve(HMODULE dll, const char * name, int * refused)
{
    FARPROC proc = llrawproc_gpu_export_lookup(dll, name, refused);
    if(!proc && !*refused)
    {
#ifndef STDOUT_SILENT
        printf("MLVAPP_GPU_EXPORT: missing backend symbol %s\n", name);
#endif
    }
    return proc;
}

/* PLAYBACK-BACKEND-SETTING-UI-1 r2 test-only: stands in for LoadLibrary and the DLL's igpu_recon_create
 * (device detection) while the backend name still comes from the real resolution below. NULL in the app. */
typedef void * (*llrawproc_gpu_create_for_testing_fn)(const char * backend_name);
static llrawproc_gpu_create_for_testing_fn g_llrawproc_gpu_create_for_testing = NULL;
static volatile LONG g_llrawproc_gpu_recon_install_seen = 0;   /* r18 (383db220:A2): 1 when the latest install check saw the default DLL; r22 (a60c26df:A5): or checked an explicit path it cannot read */
int llrpSetGpuReconCreateForTesting(void * (*create)(const char * backend_name));
int llrpSetGpuReconCreateForTesting(void * (*create)(const char * backend_name))
{
    g_llrawproc_gpu_create_for_testing = create;
    return 1;
}
/* PLAYBACK-BACKEND-STARTUP-LOSS-CLIP-KEY-1 r5 pass 1 test-only (adversary c32d2535:A3): with 1, the create-for-testing route
 * also takes the in-process fake's error exports (take, drain, pending word), so the DLL's own notes, pending before the
 * create included, are drained by the release as a real DLL's are. r5 pass 2 (69460492:A2): with 2, the same without the
 * pending word, as a DLL that predates it. 0 (the default) keeps the route as it was. r6 (adversary 11788aac:A1): modes 1
 * and 2 also take the fake's note count for the mark; with 3, take and drain alone, so the mark reads no note count. r7
 * (adversary 4b0306a5:A1): that count is the fake's sequence word (igpu_recon_cuda_error_sequence_word), read with one
 * atomic load; mode 3 stands for every DLL built before it (r6 read igpu_recon_last_cuda_error, a locked call). r8 (adversary
 * 301908d5:A2): mode 3 is now a DLL with neither word (built before r5); mode 4, the pending words and no sequence word,
 * stands for an r5 or r6 DLL, whose mark reads the pending counts (LLRAWPROC_GPU_PROBE_OLDER_BY_PENDING). */
static volatile LONG g_llrawproc_gpu_create_for_testing_fake_errors = 0;
int llrpSetGpuReconCreateForTestingFakeErrors(int mode);
int llrpSetGpuReconCreateForTestingFakeErrors(int mode)
{
    InterlockedExchange(&g_llrawproc_gpu_create_for_testing_fake_errors, (mode >= 1 && mode <= 4) ? mode : 0);
    return 1;
}
static int llrawproc_gpu_recon_note_install_check(int present) { InterlockedExchange(&g_llrawproc_gpu_recon_install_seen, present == 1 ? 1 : 0); return present; }   /* r19: the default-absence pin is NOT lifted here (a render worker could load between this check and the label) */ void llrpGpuPlaybackReconPinDefaultAbsence(int pinned) { InterlockedExchange(&g_llrawproc_gpu_recon_default_absence_pinned, pinned ? 1 : 0); } int llrpGpuPlaybackReconDefaultAbsencePinned(void) { return InterlockedCompareExchange(&g_llrawproc_gpu_recon_default_absence_pinned, 0, 0) != 0; }   /* r19 (4dd9315f:A1): see llrawproc.h */ void llrpGpuPlaybackReconPinOff(int pinned) { InterlockedExchange(&g_llrawproc_gpu_recon_pinned_off, pinned ? 1 : 0); } int llrpGpuPlaybackReconPinnedOff(void) { return InterlockedCompareExchange(&g_llrawproc_gpu_recon_pinned_off, 0, 0) != 0; }   /* r19 (6a14e44d:A6): see llrawproc.h */
/* r10 (fable B1): see llrawproc.h. The two test seams stand in for an installed DLL, as they do in the loader. r18 (383db220:A2): each answer is noted for the loader's cached default miss (llrawproc_gpu_export_backend_available_named). */
int llrpGpuPlaybackReconBackendInstalled(void)
{
    wchar_t app_dll[4096];
    if(g_llrawproc_fake_gpu_backend_installed || g_llrawproc_gpu_create_for_testing) return llrawproc_gpu_recon_note_install_check(1);
    if(llrawproc_gpu_recon_backend_dll_env(1)) { InterlockedExchange(&g_llrawproc_gpu_recon_install_seen, 1); return -1; }   /* r22 (a60c26df:A5 = 48141834:A7): an explicit path cannot be read from here, so the next attempt re-observes its cached miss */
    return llrawproc_gpu_recon_note_install_check(llrawproc_gpu_recon_app_dir_dll_present(app_dll, (DWORD)(sizeof(app_dll) / sizeof(app_dll[0]))));
}

/* r11 test-only (adversary A5 on 73f48105): the application-directory check with a buffer of cap wide characters, so a
 * path that does not fit (GetModuleFileNameW truncates) is exercised: 1 there, 0 observed absent, -1 cannot be formed. */
int llrpGpuReconAppDirDllPresentWithCapacityForTesting(unsigned long cap);
int llrpGpuReconAppDirDllPresentWithCapacityForTesting(unsigned long cap)
{
    wchar_t app_dll[4096];
    if(cap > (unsigned long)(sizeof(app_dll) / sizeof(app_dll[0]))) cap = (unsigned long)(sizeof(app_dll) / sizeof(app_dll[0]));
    return llrawproc_gpu_recon_app_dir_dll_present(app_dll, (DWORD)cap);
}

/* PLAYBACK-BACKEND-STARTUP-LOSS-CLIP-KEY-1 r5 (adversary faf16828:A1): where the CUDA probe's own work starts in the released
 * notes. The probe's guarded check (llrawproc_gpu_recon_backend_available_guarded, the one caller that names its backend)
 * lends the loader its record through g_llrawproc_gpu_probe_boundary for the length of its check, under the backend mutex;
 * every other check leaves it NULL. The loader marks each channel's released-notes count and drops immediately before the
 * probe's own create (the test seam and the DLL route), so the release of a backend this check replaced (its destroy's
 * gl_cache:unregister, kept by keep_released) and of a cached miss lie before the mark, and only what the create and its
 * failure's cleanup noted lies after it. No mark (refused before any create): nothing is the probe's own.
 * r5 pass 1 (adversary c32d2535:A3): a freshly loaded DLL can already hold notes on its channels before the create. The
 * release after a failed create drains them ahead of the create's own, so they are older too.
 * r6 (adversary 11788aac:A1): r5 counted them from the pending word, less the ring's evictions bounded by the drops drained
 * after the mark; a ring that had already dropped notes before the mark over-counted the evictions and labelled an older
 * note the probe's. Every note the DLL queues carries its sequence number (igpu_cuda_error_t.count, counted on both
 * channels since the DLL loaded), so the mark reads the newest one. A note drained after the mark is the probe's exactly
 * when its count is past that: no eviction or drop can move it. older_rule says how the appended notes split.
 * r7 (adversary 4b0306a5:A1): r6 read that number with igpu_recon_last_cuda_error, a call that takes the DLL's error-slot
 * mutex (untimed) between the loader's last deadline read and the create. The mark now reads the DLL's sequence word
 * (igpu_recon_cuda_error_sequence_word, fetched with the pending words) with one atomic load: no call, no lock. */
#define LLRAWPROC_GPU_PROBE_OLDER_NONE 0   /* the backend has no note queue (no take, no drain): nothing drained after the mark predates it */
#define LLRAWPROC_GPU_PROBE_OLDER_BY_SEQ 1 /* a note with count <= seq is older, one past it is the probe's */
#define LLRAWPROC_GPU_PROBE_OLDER_ALL 2    /* a note queue but no count at the mark (no sequence word and, r8, no pending
                                            * words: a DLL built before r5, or the deadline passed before they were
                                            * fetched): no note is proven the
                                            * probe's; r11 (sol r10 B2 sibling): nor
                                            * older, so every appended note goes out
                                            * unattributed, never charged to a clip */
/* r8 (adversary 301908d5:A2): a DLL built before r7 (no sequence word) that has its pending words: the mark reads each
 * channel's pending note count with one atomic load (no call, no lock, as the sequence word). A drain hands a channel's notes
 * out oldest first, and the probe's create can only queue notes behind those pending at the mark, so on each channel the first
 * pending[channel] notes drained after the mark are older and the rest are the probe's. A ring eviction after the mark
 * removes older notes first, so the count can only call a probe's note older, never an older note the probe's: exact when
 * the ring evicts nothing after the mark, and short of the probe's own (never past them) otherwise. r6's last-error read
 * gave such a DLL the exact split with a locked call before the create (4b0306a5:A1); r7 sent all its notes out as older.
 * r11 (sol r10 B2): "short of the probe's own" sent a probe's evicting note out as older, which charges the open clip. Only
 * pending - (drops drained after the mark) notes are now older; the rest of the pending count goes out unattributed. */
#define LLRAWPROC_GPU_PROBE_OLDER_BY_PENDING 3
typedef struct
{
    int marked;
    int count[2];
    unsigned long long dropped[2];
    int older_rule;
    unsigned long long seq;
    long pending[2];   /* r8: LLRAWPROC_GPU_PROBE_OLDER_BY_PENDING only, each channel's pending note count at the mark */
} llrawprocGpuProbeBoundary_t;
static llrawprocGpuProbeBoundary_t * g_llrawproc_gpu_probe_boundary = NULL;   /* guarded by the backend mutex */
static void llrawproc_gpu_probe_boundary_mark(const llrawprocGpuExportBackend_t * g);

/* backend_name_override: NULL resolves the name from the environment (llrawproc_gpu_recon_backend_name). */
static int llrawproc_gpu_export_backend_available_named(int prefer_playback_dll, const char * backend_name_override)
{
    llrawprocGpuExportBackend_t * g = &g_llrawproc_gpu_export_backend;
    const char * dll_path;
    const char * backend_name;

    (void)prefer_playback_dll;
    /* PLAYBACK-BACKEND-SETTING-UI-1 r11 (adversary A2 on 73f48105): read again under the backend mutex, which every caller
     * holds here. A caller that passed its check before the lock and waited there while a startup probe held it sees the
     * session wedged once it gets the lock (the wedge is latched), and takes its no-backend refusal instead of the backend a
     * late create left behind. */
    if(llrpGpuPlaybackReconWedged()) return 0;
    if(g_llrawproc_fake_gpu_backend_installed)
    {
        /* llrpInstallFakeGpuPlaybackReconBackendForTesting() already
         * populated g->backend and every fn pointer this function would
         * otherwise resolve via LoadLibrary/GetProcAddress; skip all of
         * that and just report the fake as available. */
        return g->backend != NULL;
    }

    dll_path = llrawproc_gpu_recon_backend_dll_path(prefer_playback_dll);
    backend_name = backend_name_override ? backend_name_override
                                         : llrawproc_gpu_recon_backend_name(prefer_playback_dll); if(g_llrawproc_gpu_recon_probe_deadline_qpc == 0 && (llrpGpuPlaybackReconPinnedOff() || llrpGpuPlaybackReconDefaultAbsencePinned())) return 0;   /* r19 (4dd9315f:A1, 6a14e44d:A6): a DLL the session labelled "not installed" or "GPU safe start" runs no CUDA recon under that label; only the session's own probe (the one thread with a probe deadline) loads past the pin, and the session lifts it from that probe's answer. r24 (d7d4c8d1:A2): the "not installed" pin refuses every DLL key, as the safe-start pin does: an explicit export or playback DLL path ran CUDA recon under that CPU-recon label */

    if(g->backend)
    {
        if(strcmp(g->dll_path, dll_path) == 0
        && strcmp(g->backend_name, backend_name) == 0) return 1;
        llrawproc_gpu_export_backend_release(g);
    }
    if(g->unavailable)
    {
        if(strcmp(g->dll_path, dll_path) == 0   /* r18 (383db220:A2): a default miss is kept until an install check sees the DLL (the preset turned on after it was added); r22 (a60c26df:A5): an explicit path's miss until any install check of it */
        && strcmp(g->backend_name, backend_name) == 0 && !InterlockedExchange(&g_llrawproc_gpu_recon_install_seen, 0)) return 0;
        llrawproc_gpu_export_backend_release(g);
    }

    g->attempted = 1; InterlockedExchange(&g_llrawproc_gpu_recon_install_seen, 0);   /* r18 (383db220:A2): this attempt is the re-observation */
    snprintf(g->backend_name, sizeof(g->backend_name), "%s", backend_name);
    snprintf(g->dll_path, sizeof(g->dll_path), "%s", dll_path);

    if(g_llrawproc_gpu_create_for_testing)
    {
        /* the in-process fake's function table with the test's create: no DLL, the real name */
        snprintf(g->dll_resolved_path, sizeof(g->dll_resolved_path), "%s", "<create-for-testing>");
        g->abi_version = llrawproc_fake_gpu_backend_abi_version;
        g->describe = llrawproc_fake_gpu_backend_describe;
        g->set_clip = llrawproc_fake_gpu_backend_set_clip;
        g->set_luts = llrawproc_fake_gpu_backend_set_luts;
        g->run = llrawproc_fake_gpu_backend_run;
        g->last_timing = llrawproc_fake_gpu_backend_last_timing;
        g->destroy = llrawproc_fake_gpu_backend_destroy;
        if(InterlockedCompareExchange(&g_llrawproc_gpu_create_for_testing_fake_errors, 0, 0) != 0)
        {
            g->take_cuda_error = llrawproc_fake_gpu_backend_take_cuda_error;
            g->drain_cuda_errors = llrawproc_fake_gpu_backend_drain_cuda_errors;
            const LONG fake_errors = InterlockedCompareExchange(&g_llrawproc_gpu_create_for_testing_fake_errors, 0, 0);
            if(fake_errors == 1 || fake_errors == 2)
                g->cuda_error_sequence = llrawproc_fake_gpu_backend_cuda_error_sequence_word();
            if(fake_errors == 1 || fake_errors == 4)   /* r8 (301908d5:A2): 4, the pending words and no sequence word */
            {
                g->cuda_error_pending[0] = llrawproc_fake_gpu_backend_cuda_error_pending_word(0);
                g->cuda_error_pending[1] = llrawproc_fake_gpu_backend_cuda_error_pending_word(1);
            }
        }
        llrawproc_gpu_probe_boundary_mark(g);   /* r5 (faf16828:A1): the probe's own codes start here */
        g->backend = (igpu_recon_backend *)g_llrawproc_gpu_create_for_testing(backend_name); if(llrpGpuPlaybackReconWedged()) { llrawproc_gpu_export_backend_abandon(g); return 0; }   /* r19 (6a14e44d:A3): as the DLL route below: a late create is never used; r23 (25cc9c1e:A1): a late NULL is abandoned too, never torn down */
        if(!g->backend)
        {
            llrawproc_gpu_export_backend_create_failed(g, dll_path, backend_name);
            return 0;
        }
        g->clip_configured = 0;
        g->luts_configured = 0;
        g->notch_configured = 0;
        return 1;
    }

    if(dll_path == g_llrawproc_gpu_recon_default_dll)
    {
        /* r10 (fable B1 on da7f8727): no explicit path, so ONLY <application dir>\igpu_recon_cuda.dll, by its absolute
         * path. Absent there: unavailable at once, with no search at all. Present: its own dependencies resolve from its
         * directory and the default safe directories (application directory, System32), never the working directory or
         * PATH. */
        wchar_t app_dll[4096];
        /* r11 (adversary A5 on 73f48105): only 1 loads; -1 (the path could not be formed) never loads a partial path */
        if(llrawproc_gpu_recon_app_dir_dll_present(app_dll, (DWORD)(sizeof(app_dll) / sizeof(app_dll[0]))) != 1)
        {
            llrawproc_gpu_export_backend_mark_unavailable(g, dll_path, backend_name);
            return 0;
        }
        if(llrpGpuPlaybackReconWedged()) { return 0; } g->dll = LoadLibraryExW(app_dll, NULL, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
    }
    else
    {
        /* MLVAPP_GPU_EXPORT_DLL (pinned worker): UTF-8->UTF-16 full path + restricted LoadLibraryExW; standalone legacy overrides keep LoadLibraryA */
        if(llrpGpuPlaybackReconWedged()) { return 0; } { const char *exp_sha = getenv("MLVAPP_GPU_EXPORT_EXPECTED_DLL_SHA256"); if(!prefer_playback_dll && exp_sha && exp_sha[0] != '\0') { wchar_t wd[4096], wf[4096]; int wn = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, dll_path, -1, wd, 4096); DWORD fl = (wn > 0) ? GetFullPathNameW(wd, 4096, wf, NULL) : 0; g->dll = (fl > 0 && fl < 4096) ? LoadLibraryExW(wf, NULL, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32) : NULL; } else { g->dll = LoadLibraryA(dll_path); } } /* r16 (aa73021f:A2) + IN-APP-BATCH-GPU-EXPORT-GATE-1 r17 */
    }
    if(!g->dll)
    {
        llrawproc_gpu_export_backend_mark_unavailable(g, dll_path, backend_name);
        return 0;
    } if(llrpGpuPlaybackReconWedged()) { llrawproc_gpu_export_backend_abandon(g); return 0; /* r19 (6a14e44d:A3): a load that returned after the deadline resolves no export and calls no DLL function; r23 (25cc9c1e:A1): nor its unload (process detach) */ }
    if(!GetModuleFileNameA(g->dll, g->dll_resolved_path, sizeof(g->dll_resolved_path)))
    {
        snprintf(g->dll_resolved_path,
                 sizeof(g->dll_resolved_path),
                 "%s",
                 dll_path);
    }

    int lookup_refused = 0;   /* r8 (adversary 301908d5:A1): set by the first lookup refused past the deadline */
#define LLRAWPROC_GPU_LOOKUP(symbol) llrawproc_gpu_export_lookup(g->dll, symbol, &lookup_refused)
#define LLRAWPROC_GPU_RESOLVE_TYPED(member, type, symbol) \
    do { \
        union { FARPROC raw; type typed; } resolved; \
        resolved.raw = llrawproc_gpu_export_resolve(g->dll, symbol, &lookup_refused); \
        g->member = resolved.typed; \
    } while(0)

    LLRAWPROC_GPU_RESOLVE_TYPED(create, llrawproc_gpu_create_fn, "igpu_recon_create");
    LLRAWPROC_GPU_RESOLVE_TYPED(destroy, llrawproc_gpu_destroy_fn, "igpu_recon_destroy");
    LLRAWPROC_GPU_RESOLVE_TYPED(abi_version, llrawproc_gpu_abi_version_fn, "igpu_recon_abi_version");
    LLRAWPROC_GPU_RESOLVE_TYPED(describe, llrawproc_gpu_describe_fn, "igpu_recon_describe");
    LLRAWPROC_GPU_RESOLVE_TYPED(set_clip, llrawproc_gpu_set_clip_fn, "igpu_recon_set_clip");
    LLRAWPROC_GPU_RESOLVE_TYPED(set_luts, llrawproc_gpu_set_luts_fn, "igpu_recon_set_luts");
    LLRAWPROC_GPU_RESOLVE_TYPED(run, llrawproc_gpu_run_fn, "igpu_recon_run");
    LLRAWPROC_GPU_RESOLVE_TYPED(last_timing, llrawproc_gpu_last_timing_fn, "igpu_recon_last_timing");
    {
        union { FARPROC raw; llrawproc_gpu_preupload_frame_fn typed; } resolved;
        resolved.raw = LLRAWPROC_GPU_LOOKUP("igpu_recon_preupload_frame");
        g->preupload_frame = resolved.typed;
    }
    {
        union { FARPROC raw; llrawproc_gpu_run_preuploaded_fn typed; } resolved;
        resolved.raw = LLRAWPROC_GPU_LOOKUP("igpu_recon_run_preuploaded");
        g->run_preuploaded = resolved.typed;
    }
    {
        union { FARPROC raw; llrawproc_gpu_last_preupload_status_fn typed; } resolved;
        resolved.raw = LLRAWPROC_GPU_LOOKUP("igpu_recon_last_preupload_status");
        g->last_preupload_status = resolved.typed;
    }
    {
        union { FARPROC raw; llrawproc_gpu_last_device_output_fn typed; } resolved;
        resolved.raw = LLRAWPROC_GPU_LOOKUP("igpu_recon_last_device_output");
        g->last_device_output = resolved.typed;
    }
    {
        union { FARPROC raw; llrawproc_gpu_retain_last_device_output_fn typed; } resolved;
        resolved.raw = LLRAWPROC_GPU_LOOKUP("igpu_recon_retain_last_device_output");
        g->retain_last_device_output = resolved.typed;
    }
    {
        union { FARPROC raw; llrawproc_gpu_release_retained_device_output_fn typed; } resolved;
        resolved.raw = LLRAWPROC_GPU_LOOKUP("igpu_recon_release_retained_device_output");
        g->release_retained_device_output = resolved.typed;
    }
    {
        union { FARPROC raw; llrawproc_gpu_copy_last_device_output_to_gl_texture_fn typed; } resolved;
        resolved.raw = LLRAWPROC_GPU_LOOKUP("igpu_recon_copy_last_device_output_to_gl_texture");
        g->copy_last_device_output_to_gl_texture = resolved.typed;
    }
    {
        union { FARPROC raw; llrawproc_gpu_allocated_bytes_fn typed; } resolved;
        resolved.raw = LLRAWPROC_GPU_LOOKUP("igpu_recon_allocated_bytes");
        g->allocated_bytes = resolved.typed;
    }
    {
        union { FARPROC raw; llrawproc_gpu_reset_gl_texture_resources_fn typed; } resolved;
        resolved.raw = LLRAWPROC_GPU_LOOKUP("igpu_recon_reset_gl_texture_resources");
        g->reset_gl_texture_resources = resolved.typed;
    }
    {
        union { FARPROC raw; llrawproc_gpu_set_reduced_iso_notch_fn typed; } resolved;
        resolved.raw = LLRAWPROC_GPU_LOOKUP("igpu_recon_set_reduced_iso_notch");
        g->set_reduced_iso_notch = resolved.typed;
    }
    {
        union { FARPROC raw; llrawproc_gpu_set_iso_pattern_fn typed; } resolved;
        resolved.raw = LLRAWPROC_GPU_LOOKUP("igpu_recon_set_iso_pattern");
        g->set_iso_pattern = resolved.typed;
    }
    {
        union { FARPROC raw; llrawproc_gpu_set_amaze_frame_fn typed; } resolved;
        resolved.raw = LLRAWPROC_GPU_LOOKUP("igpu_recon_set_amaze_frame");
        g->set_amaze_frame = resolved.typed;
    }
    {
        union { FARPROC raw; llrawproc_gpu_take_cuda_error_fn typed; } resolved;
        resolved.raw = LLRAWPROC_GPU_LOOKUP("igpu_recon_take_cuda_error");
        g->take_cuda_error = resolved.typed;
    }
    {
        union { FARPROC raw; llrawproc_gpu_drain_cuda_errors_fn typed; } resolved;
        resolved.raw = LLRAWPROC_GPU_LOOKUP("igpu_recon_drain_cuda_errors");
        g->drain_cuda_errors = resolved.typed;
    }
    {
        union { FARPROC raw; llrawproc_gpu_cuda_error_pending_word_fn typed; } resolved;
        union { FARPROC raw; llrawproc_gpu_cuda_error_sequence_word_fn typed; } sequence;
        resolved.raw = LLRAWPROC_GPU_LOOKUP("igpu_recon_cuda_error_pending_word");
        /* PLAYBACK-BACKEND-STARTUP-LOSS-CLIP-KEY-1 r7 (4b0306a5:A1): the sequence word's address, for the probe's mark. Its
         * symbol is looked up with the others, before any callback (r7 pass 1, b6832e0f:A1: a lookup placed after the
         * pending-word callbacks started with no deadline read before it); its callback, a lock-free address read, starts
         * only after a fresh deadline read, as the pending words' do, and those stay the last step before the final gate. */
        sequence.raw = LLRAWPROC_GPU_LOOKUP("igpu_recon_cuda_error_sequence_word");
        if(sequence.typed && (g->drain_cuda_errors || g->take_cuda_error) && !llrpGpuPlaybackReconWedged())
            g->cuda_error_sequence = sequence.typed();
        if(resolved.typed && g->drain_cuda_errors && !llrpGpuPlaybackReconWedged())   /* r19 (6a14e44d:A3): no pending-word callback after the deadline */
            g->cuda_error_pending[IGPU_CUDA_ERROR_CHANNEL_RENDER] =
                resolved.typed(IGPU_CUDA_ERROR_CHANNEL_RENDER);
        if(resolved.typed && g->drain_cuda_errors && g->cuda_error_pending[IGPU_CUDA_ERROR_CHANNEL_RENDER] && !llrpGpuPlaybackReconWedged())   /* r8 (301908d5:A3): each callback reads the deadline itself, never on the one before it */
            g->cuda_error_pending[IGPU_CUDA_ERROR_CHANNEL_PREUPLOAD] =
                resolved.typed(IGPU_CUDA_ERROR_CHANNEL_PREUPLOAD);
    }

#undef LLRAWPROC_GPU_LOOKUP
    if(lookup_refused) { llrawproc_gpu_export_backend_abandon(g); return 0; }   /* r8 (301908d5:A1): a lookup refused past the deadline; the module is left loaded and unused, as every late stage leaves it (r23, 25cc9c1e:A1) */
#undef LLRAWPROC_GPU_RESOLVE_TYPED

    if(!g->create || !g->destroy || !g->abi_version || !g->describe ||
       !g->set_clip || !g->set_luts || !g->run || !g->last_timing)
    {
        if(llrpGpuPlaybackReconWedged()) { llrawproc_gpu_export_backend_abandon(g); return 0; } llrawproc_gpu_export_backend_mark_unavailable(g, dll_path, backend_name);   /* r23 (25cc9c1e:A1 sibling): the deadline passed while the exports were resolved: no unload */
        return 0;
    }
    llrawproc_gpu_probe_boundary_mark(g); if(llrpGpuPlaybackReconWedged()) { llrawproc_gpu_export_backend_abandon(g); return 0; }   /* r16 (aa73021f:A2): no fresh create after the wedge; r23 (25cc9c1e:A1 sibling): and no unload either; r5 (faf16828:A1): the probe's own codes start at this create; r7 (4b0306a5:A1): the mark is one atomic load of the sequence word, with no DLL call, and this read follows it */
    g->backend = g->create(backend_name); if(llrpGpuPlaybackReconWedged()) { llrawproc_gpu_export_backend_abandon(g); return 0; }   /* r19 (6a14e44d:A3): a create that returned after the deadline gets no ABI call, no destroy and no unload (each runs DLL code): the backend and its module are left as a stuck driver leaves them, never used; r23 (25cc9c1e:A1): a NULL it returned as well (create_failed drained and unloaded it) */
    if(!g->backend || g->abi_version(g->backend) != IGPU_RECON_ABI_VERSION || llrpGpuPlaybackReconWedged())   /* r23 (25cc9c1e:A1 sibling): an ABI call that returned after the deadline */
    {
        if(llrpGpuPlaybackReconWedged()) { llrawproc_gpu_export_backend_abandon(g); return 0; } llrawproc_gpu_export_backend_create_failed(g, dll_path, backend_name);
        return 0;
    }
    /* DUALISO-CONFIGURE-CACHE-1: a new backend holds no clip, LUTs or notch flag. */
    g->clip_configured = 0;
    g->luts_configured = 0;
    g->notch_configured = 0;

    return 1;
}

static int llrawproc_gpu_export_backend_available(int prefer_playback_dll)
{
    return llrawproc_gpu_export_backend_available_named(prefer_playback_dll, NULL);
}

/* Defined after the stage-telemetry leftovers helpers (PLAYBACK-BACKEND-SETTING-UI-1 r3): it captures, scans and emits. */
static int llrawproc_gpu_recon_backend_available_guarded(int prefer_playback_dll, const char * backend_name);

/* DUALISO-GPU-AMAZE-RECON-CUDA-1: the export backend resolved igpu_recon_set_amaze_frame. Resolved by
 * name, outside the required ABI-v2 set: an older DLL lacks it, and AMaZE then stays on the CPU. */
static int llrawproc_gpu_export_amaze_symbol_present(void)
{
    int present = 0;
    if(llrpGpuPlaybackReconWedged()) return 0;   /* r10 adversary A1 */
    if(!llrawproc_gpu_recon_lock_unless_wedged()) return 0;   /* r13 (pass 22 A2): wedged while it waited */
    llrawproc_gpu_recon_drain_deferred_releases_locked();
    if(!llrpGpuCudaSuppressed() && llrawproc_gpu_export_backend_available(0))
        present = g_llrawproc_gpu_export_backend.set_amaze_frame != NULL;
    pthread_mutex_unlock(&g_llrawproc_gpu_recon_backend_mutex);
    llrawproc_gpu_recon_wake_waiters();
    return present;
}

/* PLAYBACK-STARTUP-WAIT-S1-FIRST-PRESENT-SETUP-1 Row B: the playback runs pass prefer_playback_dll=1, so this loads
 * the same DLL/backend name and the first run's llrawproc_gpu_export_backend_available(1) is a hit. */
int llrpGpuPlaybackReconPreloadBackend(double * load_ms)
{
    const double start_s = mlv_stage_timing_now();
    const int available = llrawproc_gpu_recon_backend_available_guarded(1, NULL);
    if(load_ms) *load_ms = (mlv_stage_timing_now() - start_s) * 1000.0;
    return available;
}

/* PLAYBACK-BACKEND-SETTING-UI-1 r2 (adversary A1, key3 H6 on d1312e56): the startup probe names its backend instead of
 * reading MLVAPP_GPU_PLAYBACK_RECON_BACKEND / _RECON_BACKEND / _EXPORT_BACKEND, so an inherited value cannot make it
 * examine a backend other than the one the applied bundle pins. Same DLL path and loader as the preload above. */
int llrpGpuPlaybackReconProbeBackend(const char * backend_name, double * load_ms)
{
    const double start_s = mlv_stage_timing_now();
    const int available = (backend_name && *backend_name)
        ? llrawproc_gpu_recon_backend_available_guarded(1, backend_name)
        : 0;
    if(load_ms) *load_ms = (mlv_stage_timing_now() - start_s) * 1000.0;
    return available;
}

/* GPU-FIELD-TELEMETRY-1: one stage call's outcome, captured under the backend
 * mutex (or the preupload bypass claim) and handed to the sink after it is
 * released. */
/* r5: the notes one drain took off a channel (heap, failure paths only). */
typedef struct
{
    igpu_cuda_error_t * notes; /* NULL when the drain found nothing */
    int count;
    unsigned long long dropped; /* the channel's drops since the previous drain */
} llrawprocGpuCudaNotes_t;

typedef struct
{
    const char * stage;
    int rc;
    double ms;
    llrawprocGpuCudaNotes_t orphans; /* pending at the call's entry: not this call's */
    llrawprocGpuCudaNotes_t noted;   /* noted during this failed call: [0] primary */
    int probe_own_from; /* PLAYBACK-BACKEND-STARTUP-LOSS-CLIP-KEY-1 r5: set by take_probe_refused only; orphans[probe_own_from,
                         * count) are the refused probe's own, [0, probe_own_from) older (emit_checked) */
    int probe_after_mark_from; /* r11 (sol r10 B1, B2): orphans[probe_own_from, probe_after_mark_from) cannot be placed on either
                                * side of the mark (unattributed); from it on they lie provably after the mark, and each is the
                                * probe's only by its create: site (llrawproc_gpu_note_is_the_creates) */
} llrawprocGpuStageTelemetryEvent_t;

/* GPU-LOSS-EMIT-BEFORE-UNLOCK-1: see llrpSetGpuDeviceLossClassifier in llrawproc.h.
 * r4 (Iverson 6227232346): written with InterlockedExchangePointer and read with
 * InterlockedCompareExchangePointer(&p, NULL, NULL), not as a plain volatile. In the
 * app it is set once, when the breaker installs (GpuDeviceLossBreaker.cpp, before any
 * backend caller runs), and cleared only by its resetForTesting. Held as a PVOID. */
static PVOID volatile g_llrawproc_gpu_device_loss_classifier = NULL;

void llrpSetGpuDeviceLossClassifier(llrpGpuDeviceLossClassifier_t classifier)
{
    InterlockedExchangePointer(&g_llrawproc_gpu_device_loss_classifier, (PVOID)classifier);
}

/* GPU-LOSS-EMIT-BEFORE-UNLOCK-1: caller holds the backend mutex (or the preupload bypass
 * claim) and has not released it yet. A device-loss code among the captured notes sets
 * the flag now; the sink still gets every record after the unlock. */
static void llrawproc_gpu_suppress_on_device_loss_locked(const llrawprocGpuStageTelemetryEvent_t * ev, int count)
{
    const llrpGpuDeviceLossClassifier_t classifier = (llrpGpuDeviceLossClassifier_t)
        InterlockedCompareExchangePointer(&g_llrawproc_gpu_device_loss_classifier, NULL, NULL);
    int i;
    int j;
    if(!classifier) return;
    for(i = 0; i < count; ++i)
    {
        for(j = 0; j < ev[i].orphans.count; ++j)
        {
            if(classifier(ev[i].orphans.notes[j].code))
            {
                llrpSetGpuCudaSuppressed(1);
                return;
            }
        }
        for(j = 0; j < ev[i].noted.count; ++j)
        {
            if(classifier(ev[i].noted.notes[j].code))
            {
                llrpSetGpuCudaSuppressed(1);
                return;
            }
        }
    }
}

/* r5: take every note pending on `channel` (failure / non-empty path only).
 * Prefers the r5 drain export; an r4 DLL is drained by repeated takes. */
static void llrawproc_gpu_stage_telemetry_drain(llrawprocGpuExportBackend_t * g,
                                                int channel,
                                                llrawprocGpuCudaNotes_t * out)
{
    igpu_cuda_error_t * notes;
    unsigned long long dropped = 0;
    int n = 0;
    int i;
    if(!g->drain_cuda_errors && !g->take_cuda_error) return;
    notes = (igpu_cuda_error_t *)calloc(IGPU_CUDA_ERROR_PENDING_MAX, sizeof(*notes));
    if(!notes) return;
    if(g->drain_cuda_errors)
    {
        n = g->drain_cuda_errors(channel, notes, IGPU_CUDA_ERROR_PENDING_MAX, &dropped);
    }
    else
    {
        while(n < IGPU_CUDA_ERROR_PENDING_MAX
           && g->take_cuda_error(channel, &notes[n]) == 0
           && notes[n].code != 0)
            ++n;
    }
    if(n < 0) n = 0;
    if(n == 0 && dropped == 0)
    {
        free(notes);
        return;
    }
    for(i = 0; i < n; ++i)
    {
        notes[i].name[sizeof(notes[i].name) - 1] = '\0';
        notes[i].site[sizeof(notes[i].site) - 1] = '\0';
    }
    out->notes = notes;
    out->count = n;
    out->dropped = dropped;
}

/* r6: codes a released backend still held, per channel, taken before its DLL
 * was freed. Guarded by the backend mutex; emitted as orphans by the next
 * terminal drain (GL reset or session end), so no captured call's entry pays
 * for them. */
static llrawprocGpuCudaNotes_t g_llrawproc_gpu_released_notes[2];

/* r6: appends src's notes (and drops) to dst, oldest first, and empties src. */
static void llrawproc_gpu_cuda_notes_append(llrawprocGpuCudaNotes_t * dst, llrawprocGpuCudaNotes_t * src)
{
    igpu_cuda_error_t * merged;
    if(src->count == 0 && src->dropped == 0)
    {
        free(src->notes);
        memset(src, 0, sizeof(*src));
        return;
    }
    if(dst->count == 0 && dst->dropped == 0)
    {
        free(dst->notes);
        *dst = *src;
        memset(src, 0, sizeof(*src));
        return;
    }
    dst->dropped += src->dropped;
    if(src->count > 0)
    {
        merged = (igpu_cuda_error_t *)realloc(dst->notes,
                                              (size_t)(dst->count + src->count) * sizeof(*merged));
        if(merged)
        {
            memcpy(merged + dst->count, src->notes, (size_t)src->count * sizeof(*merged));
            dst->notes = merged;
            dst->count += src->count;
        }
        else
        {
            dst->dropped += (unsigned long long)src->count;
        }
    }
    free(src->notes);
    memset(src, 0, sizeof(*src));
}

/* r6: the released backend's leftovers on `channel` go ahead of `orphans`
 * (they are older). Caller holds the backend mutex. */
static void llrawproc_gpu_stage_telemetry_take_released(int channel, llrawprocGpuCudaNotes_t * orphans)
{
    llrawprocGpuCudaNotes_t merged = g_llrawproc_gpu_released_notes[channel];
    memset(&g_llrawproc_gpu_released_notes[channel], 0, sizeof(g_llrawproc_gpu_released_notes[channel]));
    llrawproc_gpu_cuda_notes_append(&merged, orphans);
    *orphans = merged;
}

/* r6: called by the backend release between destroy and FreeLibrary (caller
 * holds the backend mutex, no preupload in flight). With a sink installed,
 * every code the DLL still holds is kept for the next emit, also when create
 * failed and there is no backend (the drain exports are the DLL's, not the
 * backend's). */
static void llrawproc_gpu_stage_telemetry_keep_released(llrawprocGpuExportBackend_t * g)
{
    int channel;
    /* adversary r14 A1 sibling sweep: read the global once, into a local, like the other sink sites. */
    const llrpGpuStageTelemetrySink_t sink = g_llrawproc_gpu_stage_telemetry_sink;
    if(!sink) return;
    for(channel = 0; channel < 2; ++channel)
    {
        llrawprocGpuCudaNotes_t taken;
        memset(&taken, 0, sizeof(taken));
        if(g->cuda_error_pending[channel]
         && __atomic_load_n(g->cuda_error_pending[channel], __ATOMIC_RELAXED) == 0)
            continue;
        llrawproc_gpu_stage_telemetry_drain(g, channel, &taken);
        llrawproc_gpu_cuda_notes_append(&g_llrawproc_gpu_released_notes[channel], &taken);
    }
}

/* PLAYBACK-BACKEND-SETTING-UI-1 r3 test-only: notes `code` on a released-notes channel, as a create that failed on a
 * device would leave it. Called from a create-for-testing callback, which runs under the backend mutex. channel -1
 * frees and empties both channels. */
int llrpNoteReleasedCudaErrorForTesting(int channel, int code);
int llrpNoteReleasedCudaErrorForTesting(int channel, int code)
{
    llrawprocGpuCudaNotes_t one;
    if(channel == -1)
    {
        for(channel = 0; channel < 2; ++channel)
        {
            free(g_llrawproc_gpu_released_notes[channel].notes);
            memset(&g_llrawproc_gpu_released_notes[channel], 0, sizeof(g_llrawproc_gpu_released_notes[channel]));
        }
        return 1;
    }
    if(channel < 0 || channel > 1) return 0;
    memset(&one, 0, sizeof(one));
    one.notes = (igpu_cuda_error_t *)calloc(1, sizeof(*one.notes));
    if(!one.notes) return 0;
    one.notes[0].code = code;
    snprintf(one.notes[0].site, sizeof(one.notes[0].site), "%s", "create:device_count");
    one.count = 1;
    llrawproc_gpu_cuda_notes_append(&g_llrawproc_gpu_released_notes[channel], &one);
    return 1;
}

/* PLAYBACK-BACKEND-STARTUP-LOSS-CLIP-KEY-1 r5 pass 1 test-only (adversary c32d2535:A2): `dropped` notes a channel lost with
 * no note kept (a full ring, or a failed append), as a release's drain reports them. Under the backend mutex, as above. */
int llrpNoteReleasedCudaDropsForTesting(int channel, unsigned long long dropped);
int llrpNoteReleasedCudaDropsForTesting(int channel, unsigned long long dropped)
{
    llrawprocGpuCudaNotes_t none;
    if(channel < 0 || channel > 1) return 0;
    memset(&none, 0, sizeof(none));
    none.dropped = dropped;
    llrawproc_gpu_cuda_notes_append(&g_llrawproc_gpu_released_notes[channel], &none);
    return 1;
}

/* r5: at the entry of a captured call (sink installed). Codes still pending on
 * the call's channel were noted by a call nothing captured (GL copy, GL reset,
 * a retain after a successful run, ...): they are taken now, so they are
 * emitted against their own site and never credited to this call. While the
 * channel is empty this costs one relaxed atomic load. Caller holds the
 * backend mutex or the preupload bypass claim. */
static void llrawproc_gpu_stage_telemetry_enter(llrawprocGpuExportBackend_t * g,
                                                llrawprocGpuStageTelemetryEvent_t * ev,
                                                int channel)
{
    memset(ev, 0, sizeof(*ev));
    if(g->cuda_error_pending[channel]
     && __atomic_load_n(g->cuda_error_pending[channel], __ATOMIC_RELAXED) != 0)
    {
        llrawproc_gpu_stage_telemetry_drain(g, channel, &ev->orphans);
    }
}

/* Caller holds g_llrawproc_gpu_recon_backend_mutex or the preupload bypass
 * claim (either keeps the DLL's functions alive), and entered `ev` with
 * llrawproc_gpu_stage_telemetry_enter before the call. On rc != 0 EVERY code
 * noted on `channel` during the call is taken (r5): the first is the call's
 * primary code, the rest (a cleanup after the failure, ...) its secondary
 * codes, and the channel is left empty, so a later call never inherits one.
 * With none noted the failure was a validation return and reports code 0. */
static void llrawproc_gpu_stage_telemetry_capture(llrawprocGpuExportBackend_t * g,
                                                  llrawprocGpuStageTelemetryEvent_t * ev,
                                                  const char * stage,
                                                  int channel,
                                                  int rc,
                                                  double ms)
{
    ev->stage = stage;
    ev->rc = rc;
    ev->ms = rc == 0 ? ms : -1.0;
    if(rc != 0) llrawproc_gpu_stage_telemetry_drain(g, channel, &ev->noted);
}

/* After the backend mutex / bypass claim is released: the entry's orphans,
 * then the call (emit_call; a failure as one record per noted code), then
 * frees the notes. */
static void llrawproc_gpu_stage_telemetry_emit(llrpGpuStageTelemetrySink_t sink,
                                               llrawprocGpuStageTelemetryEvent_t * ev,
                                               int emit_call)
{
    int i;
    for(i = 0; i < ev->orphans.count; ++i)
    {
        const igpu_cuda_error_t * e = &ev->orphans.notes[i];
        sink("recon:uncaptured", 0, -1.0, e->code, e->name, e->site, "orphan",
             i == 0 ? ev->orphans.dropped : 0, e->utc_ms);
    }
    /* PLAYBACK-BACKEND-STARTUP-LOSS-CLIP-KEY-1 r6 (adversary 91a3d27e:A2 sibling): drops with no surviving note (a drain that
     * returned none, after takes emptied a ring that had overflowed) go out on one code-0 record, as a failed call's drops
     * with no noted code do ("primary" below), never discarded with an empty buffer. */
    if(ev->orphans.count == 0 && ev->orphans.dropped != 0)
        sink("recon:uncaptured", 0, -1.0, 0, NULL, NULL, "orphan", ev->orphans.dropped, 0.0);
    if(emit_call)
    {
        if(ev->rc == 0)
        {
            sink(ev->stage, 0, ev->ms, 0, NULL, NULL, NULL, 0, 0.0);
        }
        else if(ev->noted.count == 0)
        {
            sink(ev->stage, ev->rc, ev->ms, 0, NULL, NULL, "primary", ev->noted.dropped, 0.0);
        }
        for(i = 0; ev->rc != 0 && i < ev->noted.count; ++i)
        {
            const igpu_cuda_error_t * e = &ev->noted.notes[i];
            sink(ev->stage, ev->rc, ev->ms, e->code, e->name, e->site,
                 i == 0 ? "primary" : "secondary", i == 0 ? ev->noted.dropped : 0, e->utc_ms);
        }
    }
    if(ev->orphans.notes)
    {
        free(ev->orphans.notes);
        ev->orphans.notes = NULL;
    }
    if(ev->noted.notes)
    {
        free(ev->noted.notes);
        ev->noted.notes = NULL;
    }
}

/* r6 terminal drain (teardown paths only: the GL reset and session end). A
 * code noted after the last captured call (the GL reset's reset_gl:set_device
 * when the view closes after its last render, ...) has no later entry drain to
 * take it, so it is taken here into ev[channel].orphans for emit (emit_call 0).
 * The preupload channel is left alone while a bypassing preupload is in flight:
 * that call captures its own codes. A released backend's leftovers (kept by
 * the release before FreeLibrary) go first. Caller holds the backend mutex. */
static void llrawproc_gpu_stage_telemetry_take_leftovers(llrawprocGpuExportBackend_t * g,
                                                         llrawprocGpuStageTelemetryEvent_t ev[2])
{
    int channel;
    memset(ev, 0, 2 * sizeof(*ev));
    for(channel = 0; channel < 2; ++channel)
    {
        const int bypassed = channel == IGPU_CUDA_ERROR_CHANNEL_PREUPLOAD
            && InterlockedCompareExchange(&g_llrawproc_gpu_preupload_bypass_active, 0, 0) != 0;
        const int empty = g->cuda_error_pending[channel]
            && __atomic_load_n(g->cuda_error_pending[channel], __ATOMIC_RELAXED) == 0;
        if(!bypassed && !empty)
            llrawproc_gpu_stage_telemetry_drain(g, channel, &ev[channel].orphans);
        if(g_llrawproc_gpu_released_notes[channel].count != 0
         || g_llrawproc_gpu_released_notes[channel].dropped != 0)
            llrawproc_gpu_stage_telemetry_take_released(channel, &ev[channel].orphans);
    }
}

/* After the backend mutex is released: the leftovers as orphans. Returns how
 * many records were emitted. */
static int llrawproc_gpu_stage_telemetry_emit_leftovers(llrpGpuStageTelemetrySink_t sink,
                                                        llrawprocGpuStageTelemetryEvent_t ev[2])
{
    /* r6 (91a3d27e:A2 sibling): a drop-only channel is one record */
    const int emitted = (ev[0].orphans.count != 0 ? ev[0].orphans.count : (ev[0].orphans.dropped != 0 ? 1 : 0))
                      + (ev[1].orphans.count != 0 ? ev[1].orphans.count : (ev[1].orphans.dropped != 0 ? 1 : 0));
    llrawproc_gpu_stage_telemetry_emit(sink, &ev[0], 0);
    llrawproc_gpu_stage_telemetry_emit(sink, &ev[1], 0);
    return emitted;
}

/* PLAYBACK-BACKEND-SETTING-UI-1 r3 (adversary A1, both passes): a refused availability check (create failed, or the DLL
 * lacks a symbol) has released the backend, so the codes its create noted (create:device_count, ...) sit in the released
 * notes. Take them under the backend mutex; the caller scans them for a device loss as its last statement before the
 * unlock, and hands them to the sink after it, so the breaker hears of the loss now, not at the next terminal drain. */
static void llrawproc_gpu_stage_telemetry_take_refused(llrawprocGpuStageTelemetryEvent_t ev[2])
{
    int channel;
    memset(ev, 0, 2 * sizeof(*ev));
    for(channel = 0; channel < 2; ++channel)
    {
        if(g_llrawproc_gpu_released_notes[channel].count != 0
         || g_llrawproc_gpu_released_notes[channel].dropped != 0)
            llrawproc_gpu_stage_telemetry_take_released(channel, &ev[channel].orphans);
    }
}

/* r5 (adversary faf16828:A1): see g_llrawproc_gpu_probe_boundary. Caller holds the backend mutex; reads llrawproc's own
 * released notes. Outside a probe's check it does nothing. r6 (adversary 11788aac:A1): a backend with a note queue also has
 * its newest note sequence number read. r7 (adversary 4b0306a5:A1): with one atomic load of the DLL's sequence word, so the
 * mark calls nothing in the DLL and waits on none of its locks; the loader's wedge check follows the mark before the create,
 * as before. The load acquires: the DLL stores the word after it queues the note, so every note it numbers is queued. */
static void llrawproc_gpu_probe_boundary_mark(const llrawprocGpuExportBackend_t * g)
{
    llrawprocGpuProbeBoundary_t * const b = g_llrawproc_gpu_probe_boundary;
    int channel;
    if(!b) return;
    for(channel = 0; channel < 2; ++channel)
    {
        b->count[channel] = g_llrawproc_gpu_released_notes[channel].count;
        b->dropped[channel] = g_llrawproc_gpu_released_notes[channel].dropped;
        b->pending[channel] = 0;
    }
    b->seq = 0;
    b->older_rule = LLRAWPROC_GPU_PROBE_OLDER_NONE;
    if(g->drain_cuda_errors || g->take_cuda_error)
    {
        b->older_rule = LLRAWPROC_GPU_PROBE_OLDER_ALL;
        if(g->cuda_error_sequence)
        {
            b->seq = __atomic_load_n(g->cuda_error_sequence, __ATOMIC_ACQUIRE);
            b->older_rule = LLRAWPROC_GPU_PROBE_OLDER_BY_SEQ;
        }
        else if(g->drain_cuda_errors && g->cuda_error_pending[0] && g->cuda_error_pending[1])
        {
            /* r8 (adversary 301908d5:A2): see LLRAWPROC_GPU_PROBE_OLDER_BY_PENDING; one atomic load per channel, no call */
            for(channel = 0; channel < 2; ++channel)
            {
                const long pending = __atomic_load_n(g->cuda_error_pending[channel], __ATOMIC_ACQUIRE);
                b->pending[channel] = pending < 0 ? 0 : pending;
            }
            b->older_rule = LLRAWPROC_GPU_PROBE_OLDER_BY_PENDING;
        }
    }
    b->marked = 1;
}

/* r5 (adversary faf16828:A1, A2): a refused probe check's take, split at the probe's mark. Each channel's released notes
 * go, whole and in order, to ev[channel]; ev[channel].probe_own_from is where the probe's own start. Notes before it are
 * older (a backend the check replaced, a released backend's kept codes); from it on they are the probe's (its create and
 * its failure's cleanup). With no mark (refused before any create) every note is older. Caller holds the backend mutex.
 * Makes no DLL call: what a loaded backend still holds pending stays on its channel for the next captured call (r4's
 * pre-take drained it here with no deadline read).
 * r5 pass 1/2 (adversary c32d2535, 69460492): one buffer per channel and an index, so the split allocates nothing and loses
 * nothing (c32:A1), labels a known own note as the probe's (69460492:A3), and the channel's drops ride on its first emitted
 * note as the base reported them (c32:A2; the drops a drain reports are the oldest notes the ring evicted). The DLL's notes
 * pending at the mark (c32:A3) are older too. r6 (adversary 11788aac:A1): which appended notes those are is read from each
 * note's own sequence number against the one the mark read (LLRAWPROC_GPU_PROBE_OLDER_BY_SEQ), never from the pending count
 * and the drops: a drain hands a channel's notes out oldest first, so the older ones are a prefix, and the probe's own
 * start after the last note at or before the mark (a stray older count later in the run moves the start past it: unproven
 * notes are never the probe's). A note queue with no count at the mark (LLRAWPROC_GPU_PROBE_OLDER_ALL) cannot show which
 * notes its create made, so all its notes are older (69460492:A2): the startup key is booked only on proof. A backend with
 * no note queue (LLRAWPROC_GPU_PROBE_OLDER_NONE) drains nothing, so what was appended after the mark is the probe's. */
static void llrawproc_gpu_stage_telemetry_take_probe_refused(llrawprocGpuStageTelemetryEvent_t ev[4],
                                                             const llrawprocGpuProbeBoundary_t * b)
{
    int channel;
    memset(ev, 0, 4 * sizeof(*ev));
    for(channel = 0; channel < 2; ++channel)
    {
        llrawprocGpuCudaNotes_t * const notes = &ev[channel].orphans;
        int at;
        int after;
        int i;
        *notes = g_llrawproc_gpu_released_notes[channel];
        memset(&g_llrawproc_gpu_released_notes[channel], 0, sizeof(g_llrawproc_gpu_released_notes[channel]));
        at = notes->count;
        after = notes->count;
        if(b->marked)
        {
            const int kept = b->count[channel] < 0 ? 0 : (b->count[channel] > notes->count ? notes->count : b->count[channel]);
            at = kept;
            after = kept;
            if(b->older_rule == LLRAWPROC_GPU_PROBE_OLDER_ALL)
                after = notes->count;   /* r11 (sol r10 B2 sibling): no count at the mark, so no appended note is placed */
            else if(b->older_rule == LLRAWPROC_GPU_PROBE_OLDER_BY_SEQ)
            {
                for(i = kept; i < notes->count; ++i)
                    if(notes->notes[i].count <= b->seq) at = i + 1;
                after = at;
            }
            else if(b->older_rule == LLRAWPROC_GPU_PROBE_OLDER_BY_PENDING)   /* r8 (301908d5:A2) */
            {
                /* r11 (sol r10 B2): an eviction after the mark removes the oldest notes, so of the first `pending` appended
                 * notes only pending - (drops drained after the mark) are surely older; the rest of them may be the create's
                 * (unattributed), and every note past them was queued after the mark. A drop reported after the mark that
                 * predates it only widens the unattributed share: it never sends a note out as older or as the probe's. */
                const long pending = b->pending[channel] < 0 ? 0 : b->pending[channel];
                const unsigned long long drops = notes->dropped > b->dropped[channel] ? notes->dropped - b->dropped[channel] : 0ULL;
                const long sure = drops >= (unsigned long long)pending ? 0 : pending - (long)drops;
                at = (long)(notes->count - kept) <= sure ? notes->count : kept + (int)sure;
                after = (long)(notes->count - kept) <= pending ? notes->count : kept + (int)pending;
            }
        }
        ev[channel].probe_own_from = at;
        ev[channel].probe_after_mark_from = after < at ? at : after;
    }
}

/* r11 (sol r10 B1; prior 4b0306a5:A2, b6832e0f:A2): the identity half of "the probe's own". Only igpu_recon_create notes a
 * create: site (create:device_count, create:set_device, ...), and the loader calls it only under the backend mutex the probe
 * holds, so a note of another operation queued after the mark never carries one.
 * r14 (adversary 09272715:A1): a DLL built before r11 (which the loader still serves: the pending-word split is for it)
 * notes create's CKN failures at the stringized call, as its CKN took no site. Those exact sites are the create's too: every
 * fork/master igpu_recon_cuda.cu version notes them only inside igpu_recon_create (the r14 run's create-sites history scan),
 * so its proven create loss books the startup key instead of going out unattributed. Matched whole, never as a prefix. */
static int llrawproc_gpu_note_is_the_creates(const igpu_cuda_error_t * e)
{
    static const char * const legacy_create_sites[] = {
        "cudaSetDevice(dev)", "cudaGetDeviceProperties(&prop, dev)", "stream_rc", "const_rc"
    };
    size_t i;
    if(!e) return 0;
    if(strncmp(e->site, "create:", 7) == 0) return 1;
    for(i = 0; i < sizeof(legacy_create_sites) / sizeof(legacy_create_sites[0]); ++i)
        if(strcmp(e->site, legacy_create_sites[i]) == 0) return 1;
    return 0;
}

/* After the unlock: emitted as orphans, or freed when no sink is installed. */
static void llrawproc_gpu_stage_telemetry_emit_refused(llrpGpuStageTelemetrySink_t sink,
                                                       llrawprocGpuStageTelemetryEvent_t ev[2])
{
    if(sink)
    {
        llrawproc_gpu_stage_telemetry_emit_leftovers(sink, ev);
        return;
    }
    free(ev[0].orphans.notes);
    free(ev[1].orphans.notes);
}

/* The guarded availability check's emit, after the unlock. For a refused probe with a sink, ev[0..1] hold each channel's
 * codes split at ev[channel].probe_own_from (llrawproc_gpu_stage_telemetry_take_probe_refused, r5); otherwise ev[2..3]
 * hold the refused check's codes. PLAYBACK-BACKEND-STARTUP-LOSS-CLIP-KEY-1 r4 (adversary 02665260:A1, bd22b3c0:A2): the
 * older codes go first, both channels, as "recon:uncaptured"; a probe's own then go as LLRP_GPU_STAGE_PROBE_CREATE, so
 * GpuDeviceLossBreaker books only those on the startup key, whatever thread delivers them and whatever their note times
 * say. A channel's drops ride on its first emitted note. A check that is not the probe's emits as before. */
static void llrawproc_gpu_stage_telemetry_emit_checked(llrpGpuStageTelemetrySink_t sink,
                                                       llrawprocGpuStageTelemetryEvent_t ev[4],
                                                       int probe)
{
    int channel;
    int i;
    if(!sink || !probe)
    {
        llrawproc_gpu_stage_telemetry_emit_refused(sink, ev);
        llrawproc_gpu_stage_telemetry_emit_refused(sink, ev + 2);
        return;
    }
    for(channel = 0; channel < 2; ++channel)
    {
        const llrawprocGpuCudaNotes_t * const n = &ev[channel].orphans;
        for(i = 0; i < ev[channel].probe_own_from && i < n->count; ++i)
            sink("recon:uncaptured", 0, -1.0, n->notes[i].code, n->notes[i].name, n->notes[i].site, "orphan",
                 i == 0 ? n->dropped : 0, n->notes[i].utc_ms);
        /* r6 (adversary 91a3d27e:A2): drops with no surviving note on the channel go out on one code-0 older record (no note
         * proves them the probe's), never discarded with the empty share */
        if(n->count == 0 && n->dropped != 0)
            sink("recon:uncaptured", 0, -1.0, 0, NULL, NULL, "orphan", n->dropped, 0.0);
    }
    /* r11 (sol r10 B1, B2): what follows the older share goes out in order, each note as the probe's only when it lies provably
     * after the mark and carries a create: site; any other (a note the split cannot place, or another operation's) goes out
     * as LLRP_GPU_STAGE_PROBE_UNATTRIBUTED, which books no key and sets no safe start (GpuDeviceLossBreaker) */
    for(channel = 0; channel < 2; ++channel)
    {
        const llrawprocGpuCudaNotes_t * const n = &ev[channel].orphans;
        for(i = ev[channel].probe_own_from < 0 ? 0 : ev[channel].probe_own_from; i < n->count; ++i)
        {
            const int own = i >= ev[channel].probe_after_mark_from && llrawproc_gpu_note_is_the_creates(&n->notes[i]);
            sink(own ? LLRP_GPU_STAGE_PROBE_CREATE : LLRP_GPU_STAGE_PROBE_UNATTRIBUTED, 0, -1.0, n->notes[i].code,
                 n->notes[i].name, n->notes[i].site, "orphan", i == 0 ? n->dropped : 0, n->notes[i].utc_ms);
        }
    }
    for(channel = 0; channel < 4; ++channel)
    {
        free(ev[channel].orphans.notes);
        ev[channel].orphans.notes = NULL;
    }
}

/* backend_name: NULL resolves the name from the environment. PLAYBACK-BACKEND-SETTING-UI-1 r3: the name is a parameter
 * of this one body, not a second unlocking body. It captures (a refused check's released notes), scans them just before
 * the unlock and emits after it, so the device-loss guard discovers it as a capturing section
 * (GpuDeviceLossBreaker.EveryCapturingUnlockSuppressesOnADeviceLossBeforeReleasing). */
static int llrawproc_gpu_recon_backend_available_guarded(int prefer_playback_dll, const char * backend_name)
{
    int available = 0;
    const llrpGpuStageTelemetrySink_t sink = g_llrawproc_gpu_stage_telemetry_sink;
    /* PLAYBACK-BACKEND-STARTUP-LOSS-CLIP-KEY-1 r4: only the CUDA probe (llrpGpuPlaybackReconProbeBackend) names its backend */
    const int probe = backend_name != NULL;
    /* [0..1] a refused probe's codes kept from before its own create, [2..3] the probe's own from that create on (a refused
     * check that is not the probe's: all of them, emitted as before) */
    llrawprocGpuStageTelemetryEvent_t refused[4];
    llrawprocGpuProbeBoundary_t boundary;   /* r5 (faf16828:A1): marked by the loader right before the probe's create */
    memset(refused, 0, sizeof(refused));
    memset(&boundary, 0, sizeof(boundary));
    /* r10 adversary A1: a wedged session (a startup probe stuck holding the mutex) has no backend: no wait */
    if(llrpGpuPlaybackReconWedged()) return 0;
    /* r13 (adversary pass 22 A2 on 864085d3): a render worker that passed the check above and then met a probe stuck in
     * create no longer waits here for good: wedged while it waits, it refuses (the dialog's wait for render idle ends). */
    if(!llrawproc_gpu_recon_lock_unless_wedged()) return 0;
    llrawproc_gpu_recon_drain_deferred_releases_locked();
    /* PLAYBACK-BACKEND-STARTUP-LOSS-CLIP-KEY-1 r5 (adversary faf16828:A1, A2): a probe lends the loader its boundary record,
     * which the loader marks right before the probe's own create, and its refused take splits the released notes there.
     * r4's pre-take (take_leftovers before the check) is gone: it drained the loaded backend's channels, a DLL call with no
     * read of the probe's deadline (A2), and a backend the check then replaced kept its destroy's codes after it, inside the
     * probe's own share (A1). Without a sink nothing is split (nothing would be emitted). */
    if(probe && sink) g_llrawproc_gpu_probe_boundary = &boundary;
    /* GPU-DEVICE-LOSS-SELF-HEAL-1 r6: the check can create the backend (a CUDA
     * call), so a suppressed session reads it as unavailable, under the lock. */
    if(!llrpGpuCudaSuppressed())
    {
        available = llrawproc_gpu_export_backend_available_named(prefer_playback_dll, backend_name);
        if(!available && probe && sink) llrawproc_gpu_stage_telemetry_take_probe_refused(refused, &boundary);
        else if(!available) llrawproc_gpu_stage_telemetry_take_refused(refused + 2);
    }
    g_llrawproc_gpu_probe_boundary = NULL;
    llrawproc_gpu_suppress_on_device_loss_locked(refused, 4);
    pthread_mutex_unlock(&g_llrawproc_gpu_recon_backend_mutex);
    llrawproc_gpu_recon_wake_waiters();
    llrawproc_gpu_stage_telemetry_emit_checked(sink, refused, probe);
    return available;
}

int llrpGpuPlaybackReconDrainCudaErrorsAtTeardown(int wait_ms);
int llrpGpuPlaybackReconDrainCudaErrorsAtTeardown(int wait_ms)
{
    llrawprocGpuExportBackend_t * g = &g_llrawproc_gpu_export_backend;
    const llrpGpuStageTelemetrySink_t sink = g_llrawproc_gpu_stage_telemetry_sink;
    const ULONGLONG deadline = GetTickCount64() + (ULONGLONG)(wait_ms > 0 ? wait_ms : 0);
    llrawprocGpuStageTelemetryEvent_t leftovers[2];
    if(!sink) return 0;
    /* Bounded: a backend call stuck past the wait must not hold exit. */
    while(pthread_mutex_trylock(&g_llrawproc_gpu_recon_backend_mutex) != 0)
    {
        if(GetTickCount64() >= deadline || llrpGpuPlaybackReconWedged()) return -1;   /* r16 (pass 28 A6 sibling) */
        Sleep(1);
    }
    llrawproc_gpu_recon_drain_deferred_releases_locked();
    llrawproc_gpu_stage_telemetry_take_leftovers(g, leftovers);
    llrawproc_gpu_suppress_on_device_loss_locked(leftovers, 2);
    pthread_mutex_unlock(&g_llrawproc_gpu_recon_backend_mutex);
    llrawproc_gpu_recon_wake_waiters();
    llrawproc_gpu_recon_after_unlock_for_testing();
    return llrawproc_gpu_stage_telemetry_emit_leftovers(sink, leftovers);
}

/* igpu_recon_preupload_frame's "no free slot" return: back-pressure, not a
 * fault (the frame takes the synchronous upload path). */
#define LLRAWPROC_GPU_PREUPLOAD_NO_FREE_SLOT_RC 4

int llrpGpuPlaybackReconPreuploadFrame(uint64_t frame_id,
                                      const uint16_t * raw_input_bayer14,
                                      size_t raw_image_size);
int llrpGpuPlaybackReconPreuploadFrame(uint64_t frame_id,
                                      const uint16_t * raw_input_bayer14,
                                      size_t raw_image_size)
{
    llrawprocGpuExportBackend_t * g = &g_llrawproc_gpu_export_backend;
    int locked = 0;
    int run_active = 0;
    int bypass_claimed = 0;
    int suppressed = 0;
    int rc = 0;
    llrpGpuStageTelemetrySink_t telemetry_sink = NULL;
    llrawprocGpuStageTelemetryEvent_t telemetry_event;
    int telemetry_entered = 0;
    int telemetry_pending = 0;
    const uint64_t frame_token = llrpGpuPlaybackReconFrameToken(frame_id);
    if(llrpGpuCudaSuppressed() || llrpGpuPlaybackReconWedged()) return 0;   /* r17 (adversary 43ca31af:A1): no fresh CUDA upload in a wedged session */
    if(!llrawproc_env_truthy_value(
           getenv("MLVAPP_GPU_PLAYBACK_RECON_ASYNC_H2D"))
     || !raw_input_bayer14
     || raw_image_size == 0
     || frame_token == 0)
    {
        return 0;
    }

    if(llrawproc_observe_preupload_for_testing(frame_id, raw_input_bayer14, raw_image_size))
    {
        return 1;
    }
    locked = pthread_mutex_trylock(&g_llrawproc_gpu_recon_backend_mutex) == 0;
    if(locked) llrawproc_gpu_recon_drain_deferred_releases_locked();
    if(!locked)
    {
        /* Claim before inspecting run_active so teardown, if it owns the
         * mutex, must wait before freeing the backend pointer. */
        InterlockedIncrement(&g_llrawproc_gpu_preupload_bypass_active);
        bypass_claimed = 1;
    }
    run_active =
        InterlockedCompareExchange(&g_llrawproc_gpu_recon_run_active, 0, 0) != 0;
    if(!locked && !run_active)
    {
        InterlockedDecrement(&g_llrawproc_gpu_preupload_bypass_active);
        return 0;
    }

    /* If the mutex is held by the active recon call, the backend/function
     * pointers cannot be replaced until that call clears run_active and
     * releases the mutex.  This narrow bypass is what permits N+1 upload to
     * overlap N's kernels without racing backend teardown. */
    /* GPU-DEVICE-LOSS-SELF-HEAL-1 r6: the flag is read again once the lock (or
     * the bypass claim) is held: a loss delivered since the check above stops
     * this upload too. */
    suppressed = llrpGpuCudaSuppressed() || llrpGpuPlaybackReconWedged();   /* r17 (43ca31af:A1): the wedge is read again under the lock or claim */
    if(!suppressed
     && g->backend
     && g->clip_configured
     && g->preupload_frame
     && g->run_preuploaded
     && g->last_preupload_status)
    {
        /* r5: codes left on the preupload channel are emitted as orphans,
         * never as this preupload's. While the channel is empty this is one
         * relaxed load; the event is set up only when something is pending
         * or the call fails. */
        telemetry_sink = g_llrawproc_gpu_stage_telemetry_sink;
        if(telemetry_sink
         && g->cuda_error_pending[IGPU_CUDA_ERROR_CHANNEL_PREUPLOAD]
         && __atomic_load_n(g->cuda_error_pending[IGPU_CUDA_ERROR_CHANNEL_PREUPLOAD],
                            __ATOMIC_RELAXED) != 0)
        {
            llrawproc_gpu_stage_telemetry_enter(g, &telemetry_event,
                                                IGPU_CUDA_ERROR_CHANNEL_PREUPLOAD);
            telemetry_entered = 1;
        }
        rc = g->preupload_frame(g->backend,
                                frame_token,
                                raw_input_bayer14,
                                raw_image_size,
                                run_active);
        if(rc == -3) InterlockedExchange(&g_llrawproc_gpu_recon_drain_broken, 1);
        /* GPU-FIELD-TELEMETRY-1: a failed preupload is reported here, on its
         * own thread; a later successful render would never read the slot.
         * Failure branch only: the success path is unchanged. */
        if(rc != 0 && telemetry_sink)
        {
            if(!telemetry_entered)
            {
                memset(&telemetry_event, 0, sizeof(telemetry_event));
                telemetry_entered = 1;
            }
            llrawproc_gpu_stage_telemetry_capture(g, &telemetry_event,
                                                  "recon:preupload",
                                                  IGPU_CUDA_ERROR_CHANNEL_PREUPLOAD,
                                                  rc, 0.0);
            telemetry_pending = rc != LLRAWPROC_GPU_PREUPLOAD_NO_FREE_SLOT_RC
                || telemetry_event.noted.count != 0;
        }
    }
    if(telemetry_entered) llrawproc_gpu_suppress_on_device_loss_locked(&telemetry_event, 1);
    if(locked) { pthread_mutex_unlock(&g_llrawproc_gpu_recon_backend_mutex); llrawproc_gpu_recon_wake_waiters(); }
    if(bypass_claimed)
    {
        InterlockedDecrement(&g_llrawproc_gpu_preupload_bypass_active);
    }
    llrawproc_gpu_recon_after_unlock_for_testing();
    if(telemetry_entered)
    {
        llrawproc_gpu_stage_telemetry_emit(telemetry_sink, &telemetry_event, telemetry_pending);
    }
    return !suppressed && rc == 0;
}

static void llrawproc_gpu_recon_luts_key_from_state(
    const dualiso_gpu_recon_state_t * state,
    llrawprocGpuReconLutsKey_t * key)
{
    if(!key) return;
    memset(key, 0, sizeof(*key));
    if(!state) return;
    key->raw2ev = state->raw2ev;
    key->ev2raw = state->ev2raw;
    key->mix_curve = state->mix_curve;
    key->fullres_curve = state->fullres_curve;
    key->randn05 = state->randn05;
    key->black_level = state->black_level;
    key->white_level = state->white_level;
    key->apply_dither = state->apply_dither;
    key->ev_correction = state->ev_correction;
    key->dark_noise = state->dark_noise;
    key->lut_generation = state->lut_generation;
}

/* CUDA-RECON-DUALISO-TIMER-SPLIT-1 (adversary r1 A1): a run_backend call refused
 * after it took the backend mutex still books what it spent there. Refused by the
 * suppression re-check (before the acquire stamp): the whole wait, as one call. */
static void llrawproc_gpu_split_book_suppressed_wait(double lock_start_s)
{
    g_llrawproc_last_dual_iso_gpu_split.mutex_wait_ms +=
        (mlv_stage_timing_now() - lock_start_s) * 1000.0;
    g_llrawproc_last_dual_iso_gpu_split.backend_calls++;
}

/* ...refused by a later check (after the acquire stamp, which booked the wait):
 * the held time so far, as configure_ms. */
static void llrawproc_gpu_split_book_held_refusal(double lock_acquired_s)
{
    g_llrawproc_last_dual_iso_gpu_split.configure_ms +=
        (mlv_stage_timing_now() - lock_acquired_s) * 1000.0;
}

static int llrawproc_gpu_recon_run_backend(const dualiso_gpu_recon_state_t * state,
                                           const uint16_t * gpu_input,
                                           uint16_t * gpu_output,
                                           unsigned int gl_texture_id,
                                           igpu_recon_out_kind out_kind,
                                           size_t raw_image_size,
                                           int prefer_playback_dll,
                                           uint64_t frame_id,
                                           int * rc_out,
                                           uint64_t * allocated_bytes_out,
                                           int * allocated_bytes_valid_out,
                                           llrpGpuPlaybackReconTiming_t * timing_out,
                                           const uint16_t ** device_bayer16_out,
                                           int * device_width_out,
                                           int * device_height_out,
                                           llrpGpuPlaybackRetainedDeviceBayer16_t * retained_out,
                                           int reduced_iso_notch)
{
    llrawprocGpuExportBackend_t * g = &g_llrawproc_gpu_export_backend;
    igpu_recon_clip_t clip;
    igpu_recon_luts_t luts;
    igpu_recon_frame_t frame;
    llrawprocGpuReconLutsKey_t luts_key;
    int rc = 0;
    int set_clip_rc = 0;
    int set_luts_rc = 0;
    int set_clip_called = 0;
    const char * set_clip_changed = "none";
    int set_clip_reason = LLRP_GPU_RECON_SET_CLIP_REASON_NONE;   /* set_clip_changed, as its enum */
    int set_notch_called = 0;
    int set_notch_rc = 0;
    llrawprocGpuReconConfigureOutcome_t configure_outcome;
    int set_luts_called = 0;
    /* DUALISO-CONFIGURE-CACHE-1: the pattern-only configure. */
    int set_pattern_called = 0;
    /* adversary r13 A1: each configure event reports the ordinal of ITS call, taken under the lock where the call is
     * made. The logger runs after the unlock, where the global counters already hold a later frame's value. */
    long long set_clip_count = 0;
    long long set_luts_count = 0;
    long long set_pattern_count = 0;
    int set_pattern_rc = 0;
    double set_pattern_start_s = 0.0;
    double set_pattern_ms = 0.0;
    double set_clip_start_s = 0.0;
    double set_clip_ms = 0.0;
    double set_luts_start_s = 0.0;
    double set_luts_ms = 0.0;
    const size_t pixel_count = raw_image_size / sizeof(uint16_t);
    const llrpGpuStageTelemetrySink_t telemetry_sink = g_llrawproc_gpu_stage_telemetry_sink;
    /* set_clip, set_luts, set_amaze_frame, run, retain (DUALISO-GPU-AMAZE-RECON-CUDA-1 r2 adversary A2:
     * every CUDA-touching call made under this lock is captured, so a device-loss code it notes reaches
     * the suppression scan before the unlock). telemetry_emit_call[i] == 0 keeps a SUCCESSFUL retain
     * out of the sink (its records are unchanged from before); a failed one is emitted. */
    llrawprocGpuStageTelemetryEvent_t telemetry_events[5];
    int telemetry_emit_call[5] = { 1, 1, 1, 1, 1 };
    llrawprocGpuStageTelemetryEvent_t * run_event = NULL;
    int telemetry_event_count = 0;
    int run_called = 0;
    int run_rc = 0;
    /* CUDA-RECON-DUALISO-TIMER-SPLIT-1 (llrpDualIsoGpuSplitTiming_t). */
    double split_lock_acquired_s = 0.0;
    double split_run_start_s = 0.0;
    double split_run_end_s = 0.0;
    if(rc_out) *rc_out = -1;
    if(allocated_bytes_out) *allocated_bytes_out = 0;
    if(allocated_bytes_valid_out) *allocated_bytes_valid_out = 0;
    if(timing_out) memset(timing_out, 0, sizeof(*timing_out));
    if(device_bayer16_out) *device_bayer16_out = NULL;
    if(device_width_out) *device_width_out = 0;
    if(device_height_out) *device_height_out = 0;
    if(retained_out) memset(retained_out, 0, sizeof(*retained_out));
    g_llrawproc_gpu_last_set_clip_ms = 0.0;
    g_llrawproc_gpu_last_set_luts_ms = 0.0;
    memset(&g_llrawproc_gpu_last_run_configure_outcome, 0, sizeof(g_llrawproc_gpu_last_run_configure_outcome));
    memset(&configure_outcome, 0, sizeof(configure_outcome));
    /* GPU-DEVICE-LOSS-SELF-HEAL-1: after a device loss no CUDA call is made on
     * any thread; checked before any lock or backend access (the fast path),
     * and again once the backend mutex is held (r6). */
    if(llrpGpuCudaSuppressed())
    {
        if(rc_out) *rc_out = LLRP_GPU_PLAYBACK_RECON_RC_CUDA_SUPPRESSED;
        return 0;
    }
    if(!state || !state->valid || !gpu_input || raw_image_size == 0) return 0;
    if(out_kind == IGPU_OUT_CPU16 && !gpu_output) return 0;
    if(out_kind == IGPU_OUT_GL_TEXTURE && gl_texture_id == 0) return 0;
    if(pixel_count != (size_t)state->width * (size_t)state->height) return 0;
    if(prefer_playback_dll
     && !llrawproc_gpu_playback_recon_state_matches_validated_config(state))
    {
        if(rc_out) *rc_out = LLRP_GPU_PLAYBACK_RECON_RC_UNSUPPORTED_STATE;
        return 0;
    }

    memset(&clip, 0, sizeof(clip));
    clip.width = state->width;
    clip.height = state->height;
    clip.black_level = state->black_level;
    clip.white_level = state->white_level;
    memcpy(clip.is_bright, state->is_bright, sizeof(clip.is_bright));

    memset(&luts, 0, sizeof(luts));
    luts.raw2ev = state->raw2ev;
    luts.ev2raw = state->ev2raw;
    luts.mix_curve = state->mix_curve;
    luts.fullres_curve = state->fullres_curve;
    luts.randn05 = state->randn05;
    llrawproc_gpu_recon_luts_key_from_state(state, &luts_key);

    memset(&frame, 0, sizeof(frame));
    frame.ev_correction = state->ev_correction;
    frame.black_delta = state->black_delta;
    frame.white_darkened = state->white_darkened;
    frame.dark_noise = state->dark_noise;
    frame.interp_method = state->interp_method;
    frame.use_alias_map = state->use_alias_map;
    frame.use_fullres = state->use_fullres;
    frame.chroma_smooth_method = state->chroma_smooth_method;
    frame.playback_preview_scale_factor = state->playback_preview_scale_factor;
    frame.apply_dither = state->apply_dither;

    /* PLAYBACK-BACKEND-SETTING-UI-1 r11 (Grok G4 on ac39795e): a wedged session (a startup probe stuck holding this mutex)
     * has no backend, as the not-available refusal below answers: no wait. */
    if(llrpGpuPlaybackReconWedged()) return 0;
    InterlockedIncrement(&g_llrawproc_gpu_recon_lock_arrivals);
    const double split_lock_start_s = mlv_stage_timing_now();
    if(!llrawproc_gpu_recon_lock_unless_wedged()) return 0;   /* r13 (pass 22 A2): wedged while it waited */
    /* r6 (CoS #437, guard under the serializing lock): a caller that passed the
     * check above and then waited here through a loss must not reach CUDA. */
    if(llrpGpuCudaSuppressed())
    {
        llrawproc_gpu_recon_drain_deferred_releases_locked();
        llrawproc_gpu_split_book_suppressed_wait(split_lock_start_s);
        pthread_mutex_unlock(&g_llrawproc_gpu_recon_backend_mutex);
        llrawproc_gpu_recon_wake_waiters();
        if(rc_out) *rc_out = LLRP_GPU_PLAYBACK_RECON_RC_CUDA_SUPPRESSED;
        return 0;
    }
    /* CUDA-RECON-DUALISO-TIMER-SPLIT-1: the wait for the backend mutex (the
     * suppression read above is a single volatile flag load). Every later
     * refusal books its held time (llrawproc_gpu_split_book_held_refusal). */
    split_lock_acquired_s = mlv_stage_timing_now();
    g_llrawproc_last_dual_iso_gpu_split.mutex_wait_ms +=
        (split_lock_acquired_s - split_lock_start_s) * 1000.0;
    g_llrawproc_last_dual_iso_gpu_split.backend_calls++;
    /* r7: queued releases run before this run reads the outstanding count or
     * retains an output (llrawproc_gpu_recon_drain_deferred_releases_locked). */
    llrawproc_gpu_recon_drain_deferred_releases_locked();
    if(!llrawproc_gpu_export_backend_available(prefer_playback_dll))
    {
        /* PLAYBACK-BACKEND-SETTING-UI-1 r3 (adversary A1 sibling): the failed create's codes, taken, scanned just before
         * the unlock and emitted after it (llrawproc_gpu_stage_telemetry_take_refused). */
        const llrpGpuStageTelemetrySink_t refused_sink = g_llrawproc_gpu_stage_telemetry_sink;
        llrawprocGpuStageTelemetryEvent_t refused[2];
        llrawproc_gpu_split_book_held_refusal(split_lock_acquired_s);
        llrawproc_gpu_stage_telemetry_take_refused(refused);
        llrawproc_gpu_suppress_on_device_loss_locked(refused, 2);
        pthread_mutex_unlock(&g_llrawproc_gpu_recon_backend_mutex);
        llrawproc_gpu_recon_wake_waiters();
        llrawproc_gpu_stage_telemetry_emit_refused(refused_sink, refused);
        return 0;
    }
    if(out_kind == IGPU_OUT_DEVICE_BAYER16 && !g->last_device_output)
    {
        llrawproc_gpu_split_book_held_refusal(split_lock_acquired_s);
        pthread_mutex_unlock(&g_llrawproc_gpu_recon_backend_mutex);
        llrawproc_gpu_recon_wake_waiters();
        if(rc_out) *rc_out = -3;
        return 0;
    }
    /* DUALISO-CONFIGURE-CACHE-1. What the backend holds, per input it reads:
     *   clip geometry (width, height, black, white)  -> igpu_recon_set_clip (buffers, constants)
     *   ISO pattern is_bright[4]                      -> igpu_recon_set_iso_pattern, else set_clip
     *   LUT key (pointers, levels, dither, ev, noise) -> igpu_recon_set_luts
     *   notch flag                                    -> igpu_recon_set_reduced_iso_notch
     * The dual-ISO prepare re-derives the pattern per frame (M16-1457: 1438 of 1439 frames differ
     * from the previous one at constant dims and levels); the backend's run re-pushes the pattern
     * constants itself and set_clip never touches the LUT buffers, so a pattern-only change must
     * neither re-upload the LUTs nor pay a set_clip. Geometry changes keep the full set_clip plus
     * set_luts of before. */
    const int clip_matches =
        g->clip_configured
        && memcmp(&g->configured_clip, &clip, sizeof(clip)) == 0;
    const int geometry_matches =
        g->clip_configured
        && g->configured_clip.width == clip.width
        && g->configured_clip.height == clip.height
        && g->configured_clip.black_level == clip.black_level
        && g->configured_clip.white_level == clip.white_level;
    const int luts_match =
        g->luts_configured
        && memcmp(&g->configured_luts_key, &luts_key, sizeof(luts_key)) == 0;
    int need_set_pattern = !clip_matches && geometry_matches && g->set_iso_pattern != NULL;
    int need_set_clip = !clip_matches && !need_set_pattern;
    const int need_set_luts = (need_set_clip && !geometry_matches) || !luts_match;

    if(need_set_clip
     && g->clip_configured
     && g->retained_outstanding_count > 0
     && (g->configured_clip.width != clip.width
      || g->configured_clip.height != clip.height))
    {
        ++g->clip_dims_change_refusals;
        llrawproc_gpu_split_book_held_refusal(split_lock_acquired_s);
        pthread_mutex_unlock(&g_llrawproc_gpu_recon_backend_mutex);
        llrawproc_gpu_recon_wake_waiters();
        if(rc_out) *rc_out = LLRP_GPU_PLAYBACK_RECON_RC_CLIP_DIMS_BUSY;
        return 0;
    }
    if(reduced_iso_notch && !g->set_reduced_iso_notch)
    {
        /* An older DLL: a reduced recon without the notch shows the ISO mesh. */
        llrawproc_gpu_split_book_held_refusal(split_lock_acquired_s);
        pthread_mutex_unlock(&g_llrawproc_gpu_recon_backend_mutex);
        llrawproc_gpu_recon_wake_waiters();
        if(rc_out) *rc_out = LLRP_GPU_PLAYBACK_RECON_RC_NO_REDUCED_ISO_NOTCH;
        return 0;
    }
    /* r22 (sol r21 #1): each configure count is PUBLISHED BEFORE its native call. The warm-output reuse gate
     * (PlaybackWarmOutputReusePolicy.h decide()) reads these counts on the GUI thread with no lock; published after
     * the call, a decision whose reads all land between the native store and the increment saw the warm's counts
     * and returned a hit although the backend already held the new state. InterlockedIncrement64 is a full barrier,
     * so the new count is visible before the native call starts, and every read that does not see it was taken
     * before the backend changed. A refused call stays counted: the count says "a configure was attempted", which
     * is what the gate needs; the timing and rc fields still describe the call itself. */
    if(need_set_pattern)
    {
        set_pattern_count = (long long)InterlockedIncrement64(&g_llrawproc_gpu_set_iso_pattern_count);
        InterlockedIncrement64(&g_llrawproc_gpu_configure_generation);
        set_pattern_start_s = mlv_stage_timing_now();
        set_pattern_rc = g->set_iso_pattern(g->backend, clip.is_bright);
        set_pattern_ms = (mlv_stage_timing_now() - set_pattern_start_s) * 1000.0;
        set_pattern_called = 1;
        if(set_pattern_rc == 0)
        {
            memcpy(g->configured_clip.is_bright, clip.is_bright, sizeof(clip.is_bright));
        }
        else
        {
            /* The backend refused the pattern: configure in full, as an older DLL would. */
            need_set_pattern = 0;
            need_set_clip = 1;
        }
    }
    if(need_set_clip)
    {
        if(!g->clip_configured)
        {
            set_clip_changed = "first";
            set_clip_reason = LLRP_GPU_RECON_SET_CLIP_REASON_FIRST;
        }
        else if(g->configured_clip.width != clip.width
             || g->configured_clip.height != clip.height)
        {
            set_clip_changed = "dims";
            set_clip_reason = LLRP_GPU_RECON_SET_CLIP_REASON_DIMS;
        }
        else if(memcmp(g->configured_clip.is_bright, clip.is_bright, sizeof(clip.is_bright)) != 0)
        {
            set_clip_changed = "pattern";
            set_clip_reason = LLRP_GPU_RECON_SET_CLIP_REASON_PATTERN;
        }
        else
        {
            set_clip_changed = "levels";
            set_clip_reason = LLRP_GPU_RECON_SET_CLIP_REASON_LEVELS;
        }
        llrawprocGpuStageTelemetryEvent_t * set_clip_event = NULL;
        if(telemetry_sink)
        {
            set_clip_event = &telemetry_events[telemetry_event_count++];
            llrawproc_gpu_stage_telemetry_enter(g, set_clip_event, IGPU_CUDA_ERROR_CHANNEL_RENDER);
        }
        set_clip_count = (long long)InterlockedIncrement64(&g_llrawproc_gpu_set_clip_count);   /* r22: before the call */
        InterlockedIncrement64(&g_llrawproc_gpu_configure_generation);
        set_clip_start_s = mlv_stage_timing_now();
        rc = g->set_clip(g->backend, &clip);
        set_clip_ms = (mlv_stage_timing_now() - set_clip_start_s) * 1000.0;
        g_llrawproc_gpu_last_set_clip_ms = set_clip_ms;
        set_clip_rc = rc;
        set_clip_called = 1;
        if(set_clip_event)
            llrawproc_gpu_stage_telemetry_capture(g, set_clip_event,
                                                  "recon:set_clip",
                                                  IGPU_CUDA_ERROR_CHANNEL_RENDER, rc, set_clip_ms);
        if(rc == 0)
        {
            g->configured_clip = clip;
            g->clip_configured = 1;
            /* set_clip leaves the LUT buffers alone; a geometry change keeps the re-upload of before. */
            if(!geometry_matches) g->luts_configured = 0;
        }
        else
        {
            g->clip_configured = 0;
            g->luts_configured = 0;
        }
    }
    if(rc == 0 && need_set_luts)
    {
        llrawprocGpuStageTelemetryEvent_t * set_luts_event = NULL;
        if(telemetry_sink)
        {
            set_luts_event = &telemetry_events[telemetry_event_count++];
            llrawproc_gpu_stage_telemetry_enter(g, set_luts_event, IGPU_CUDA_ERROR_CHANNEL_RENDER);
        }
        set_luts_count = (long long)InterlockedIncrement64(&g_llrawproc_gpu_set_luts_count);   /* r22: before the call */
        InterlockedIncrement64(&g_llrawproc_gpu_configure_generation);
        set_luts_start_s = mlv_stage_timing_now();
        rc = g->set_luts(g->backend, &luts);
        set_luts_ms = (mlv_stage_timing_now() - set_luts_start_s) * 1000.0;
        g_llrawproc_gpu_last_set_luts_ms = set_luts_ms;
        set_luts_rc = rc;
        set_luts_called = 1;
        if(set_luts_event)
            llrawproc_gpu_stage_telemetry_capture(g, set_luts_event,
                                                  "recon:set_luts",
                                                  IGPU_CUDA_ERROR_CHANNEL_RENDER, rc, set_luts_ms);
        if(rc == 0)
        {
            g->configured_luts_key = luts_key;
            g->luts_configured = 1;
        }
        else
        {
            g->luts_configured = 0;
        }
    }
    if(rc == 0 && g->set_reduced_iso_notch)
    {
        /* Sticky in the backend, 1 only for reduced dims: told once per change, not once per run. */
        const int want_notch = reduced_iso_notch ? 1 : 0;
        if(!g->notch_configured || g->configured_notch != want_notch)
        {
            rc = g->set_reduced_iso_notch(g->backend, want_notch);
            set_notch_called = 1;
            set_notch_rc = rc;
            if(rc == 0)
            {
                g->notch_configured = 1;
                g->configured_notch = want_notch;
            }
            else
            {
                g->notch_configured = 0;
            }
        }
    }
    /* EXPORT-PROFILE-GPU-RECON-CACHE-COUNTERS-1: this run reached the configure decision (no refusal above); what it
     * called, from the locals the calls already set. A refused set_iso_pattern that fell back to set_clip has both. */
    configure_outcome.evaluated = 1;
    configure_outcome.set_iso_pattern = set_pattern_called;
    configure_outcome.set_clip_reason = set_clip_called ? set_clip_reason : LLRP_GPU_RECON_SET_CLIP_REASON_NONE;
    configure_outcome.set_luts = set_luts_called;
    configure_outcome.set_notch = set_notch_called;
    configure_outcome.failed = (set_pattern_called && set_pattern_rc != 0)
                            || (set_clip_called && set_clip_rc != 0)
                            || (set_luts_called && set_luts_rc != 0)
                            || (set_notch_called && set_notch_rc != 0);
    if(rc == 0)
    {
        /* r22: still under the backend mutex, after this run's configure: what the warm's reuse key counts. */
        g_llrawproc_gpu_last_run_configure_counts[0] =
            (uint64_t)InterlockedCompareExchange64(&g_llrawproc_gpu_set_clip_count, 0, 0);
        g_llrawproc_gpu_last_run_configure_counts[1] =
            (uint64_t)InterlockedCompareExchange64(&g_llrawproc_gpu_set_luts_count, 0, 0);
        g_llrawproc_gpu_last_run_configure_counts[2] =
            (uint64_t)InterlockedCompareExchange64(&g_llrawproc_gpu_set_iso_pattern_count, 0, 0);
        g_llrawproc_gpu_last_run_configure_counts[3] =
            (uint64_t)InterlockedCompareExchange64(&g_llrawproc_gpu_configure_generation, 0, 0);
        g_llrawproc_gpu_last_run_configure_counts_valid = 1;
    }
    if(rc == 0 && state->interp_method == 0)
    {
        /* DUALISO-GPU-AMAZE-RECON-CUDA-1: an AMaZE run needs its CPU planes handed over right before
         * the run, under this mutex (the backend holds them for one run). Only the export prepare and
         * the mode-2 state capture produce an interp-0 state; playback refused it above. */
        igpu_recon_amaze_frame_t amaze_frame;
        if(!g->set_amaze_frame
         || !state->amaze_red || !state->amaze_green || !state->amaze_blue
         || !state->amaze_squeezed || !state->amaze_fullres_mask
         || state->amaze_plane_rows != state->height
         || state->amaze_plane_stride < state->width + 2)
        {
            rc = 3;
        }
        else
        {
            llrawprocGpuStageTelemetryEvent_t * amaze_event = NULL;
            double amaze_start_s = 0.0;
            memset(&amaze_frame, 0, sizeof(amaze_frame));
            amaze_frame.red = state->amaze_red;
            amaze_frame.green = state->amaze_green;
            amaze_frame.blue = state->amaze_blue;
            amaze_frame.squeezed = state->amaze_squeezed;
            amaze_frame.plane_stride = state->amaze_plane_stride;
            amaze_frame.plane_rows = state->amaze_plane_rows;
            amaze_frame.fullres_mask = state->amaze_fullres_mask;
            amaze_frame.fullres_mask_generation = state->amaze_fullres_mask_generation;
            if(telemetry_sink)
            {
                amaze_event = &telemetry_events[telemetry_event_count++];
                llrawproc_gpu_stage_telemetry_enter(g, amaze_event, IGPU_CUDA_ERROR_CHANNEL_RENDER);
            }
            amaze_start_s = mlv_stage_timing_now();
            rc = g->set_amaze_frame(g->backend, &amaze_frame);
            if(amaze_event)
                llrawproc_gpu_stage_telemetry_capture(g, amaze_event,
                                                      "recon:set_amaze_frame",
                                                      IGPU_CUDA_ERROR_CHANNEL_RENDER, rc,
                                                      (mlv_stage_timing_now() - amaze_start_s) * 1000.0);
        }
    }
    if(rc == 0)
    {
        const uint64_t frame_token = llrpGpuPlaybackReconFrameToken(frame_id);
        int used_run_preuploaded = 0;
        if(telemetry_sink)
        {
            run_event = &telemetry_events[telemetry_event_count++];
            llrawproc_gpu_stage_telemetry_enter(g, run_event, IGPU_CUDA_ERROR_CHANNEL_RENDER);
        }
        InterlockedExchange(&g_llrawproc_gpu_recon_run_active, 1);
        if(prefer_playback_dll
         && llrawproc_env_truthy_value(
                getenv("MLVAPP_GPU_PLAYBACK_RECON_ASYNC_H2D"))
         && frame_token != 0
         && g->run_preuploaded
         && g->last_preupload_status)
        {
            used_run_preuploaded = 1;
            split_run_start_s = mlv_stage_timing_now();
            rc = g->run_preuploaded(g->backend,
                                    frame_token,
                                    &frame,
                                    gpu_input,
                                    out_kind,
                                    gpu_output,
                                    gl_texture_id);
        }
        else
        {
            split_run_start_s = mlv_stage_timing_now();
            rc = g->run(g->backend,
                        &frame,
                        gpu_input,
                        out_kind,
                        gpu_output,
                        gl_texture_id);
        }
        split_run_end_s = mlv_stage_timing_now();
        InterlockedExchange(&g_llrawproc_gpu_recon_run_active, 0);
        run_called = 1;
        run_rc = rc;
        /* Only a run_preuploaded() call this invocation can have updated the
         * backend's last_preupload_status -- the plain run() path (taken on
         * an unarmed/frame_id-mismatched token, or with ASYNC_H2D off) does
         * not touch it, so querying it unconditionally here would report a
         * PRIOR frame's successful preupload as this frame's status. Scope
         * it to this call: leave timing_out->preupload at its memset-zero
         * ("unavailable") default whenever run_preuploaded was not used. */
        if(used_run_preuploaded && g->last_preupload_status && timing_out)
        {
            igpu_recon_preupload_status_t status;
            memset(&status, 0, sizeof(status));
            if(g->last_preupload_status(g->backend, &status) == 0)
            {
                timing_out->preupload.available = 1;
                timing_out->preupload.accepted = status.accepted;
                timing_out->preupload.used = status.used;
                timing_out->preupload.exact_match = status.exact_match;
                timing_out->preupload.submitted_while_prior_run_active =
                    status.submitted_while_prior_run_active;
                timing_out->preupload.ready_before_run =
                    status.ready_before_run;
                timing_out->preupload.host_staging_ms =
                    status.host_staging_ms;
                timing_out->preupload.upload_ms = status.upload_ms;
                timing_out->preupload.upload_wait_ms = status.upload_wait_ms;
            }
        }
    }
    if(rc == 0
     && out_kind == IGPU_OUT_DEVICE_BAYER16
     && g->last_device_output
     && device_bayer16_out
     && device_width_out
     && device_height_out)
    {
        const uint16_t * device_bayer16 = NULL;
        int device_width = 0;
        int device_height = 0;
        const int device_rc =
            g->last_device_output(g->backend,
                                  &device_bayer16,
                                  &device_width,
                                  &device_height);
        if(device_rc == 0
        && device_bayer16
        && device_width == state->width
        && device_height == state->height)
        {
            *device_bayer16_out = device_bayer16;
            *device_width_out = device_width;
            *device_height_out = device_height;
        }
        else
        {
            rc = device_rc != 0 ? device_rc : -4;
        }
    }
    if(rc == 0
     && out_kind == IGPU_OUT_DEVICE_BAYER16
     && retained_out
     && !g->retain_last_device_output)
    {
        rc = -6;
    }
    if(rc == 0
     && out_kind == IGPU_OUT_DEVICE_BAYER16
     && retained_out
     && g->retain_last_device_output)
    {
        const uint16_t * retained_device_bayer16 = NULL;
        int retained_width = 0;
        int retained_height = 0;
        uint64_t retained_token = 0;
        llrawprocGpuStageTelemetryEvent_t * retain_event = NULL;
        const double retain_start_s = mlv_stage_timing_now();
        if(telemetry_sink)
        {
            /* adversary A2 sibling: the retain copies device memory (cudaMalloc/cudaMemcpy). */
            retain_event = &telemetry_events[telemetry_event_count];
            telemetry_emit_call[telemetry_event_count] = 0;
            telemetry_event_count++;
            llrawproc_gpu_stage_telemetry_enter(g, retain_event, IGPU_CUDA_ERROR_CHANNEL_RENDER);
        }
        const int retained_rc =
            g->retain_last_device_output(g->backend,
                                         &retained_device_bayer16,
                                         &retained_width,
                                         &retained_height,
                                         &retained_token);
        if(retain_event)
        {
            llrawproc_gpu_stage_telemetry_capture(g, retain_event,
                                                  "recon:retain",
                                                  IGPU_CUDA_ERROR_CHANNEL_RENDER, retained_rc,
                                                  (mlv_stage_timing_now() - retain_start_s) * 1000.0);
            if(retained_rc != 0) telemetry_emit_call[telemetry_event_count - 1] = 1;
        }
        if(retained_rc == 0
        && retained_device_bayer16
        && retained_width == state->width
        && retained_height == state->height
        && retained_token != 0)
        {
            retained_out->valid = 1;
            retained_out->device_bayer16 = retained_device_bayer16;
            retained_out->width = retained_width;
            retained_out->height = retained_height;
            retained_out->token = retained_token;
            if(g->retained_outstanding_count < LLRP_GPU_RETAINED_OUTSTANDING_MAX)
            {
                g->retained_outstanding_tokens[g->retained_outstanding_count++] =
                    retained_token;
            }
            if(device_bayer16_out) *device_bayer16_out = retained_device_bayer16;
            if(device_width_out) *device_width_out = retained_width;
            if(device_height_out) *device_height_out = retained_height;
        }
        else
        {
            rc = retained_rc != 0 ? retained_rc : -5;
        }
    }
    if(g->allocated_bytes && allocated_bytes_out && allocated_bytes_valid_out)
    {
        uint64_t allocated_bytes = 0;
        if(g->allocated_bytes(g->backend, &allocated_bytes) == 0)
        {
            *allocated_bytes_out = allocated_bytes;
            *allocated_bytes_valid_out = 1;
        }
    }
    if(g->last_timing && timing_out)
    {
        igpu_recon_timing_t timing;
        memset(&timing, 0, sizeof(timing));
        if(g->last_timing(g->backend, &timing) == 0)
        {
            timing_out->available = 1;
            timing_out->upload_ms = timing.upload_ms;
            timing_out->kernel_ms = timing.kernel_ms;
            timing_out->interop_ms = timing.download_ms;
            timing_out->total_ms = timing.total_ms;
        }
    }
    if(run_event && run_called)
    {
        double run_ms = 0.0;
        if(run_rc == 0)
        {
            if(timing_out && timing_out->available)
            {
                run_ms = timing_out->total_ms;
            }
            else if(g->last_timing)
            {
                igpu_recon_timing_t timing;
                memset(&timing, 0, sizeof(timing));
                if(g->last_timing(g->backend, &timing) == 0) run_ms = timing.total_ms;
            }
        }
        llrawproc_gpu_stage_telemetry_capture(g, run_event,
                                              "recon:run",
                                              IGPU_CUDA_ERROR_CHANNEL_RENDER, run_rc, run_ms);
    }
    {
        /* CUDA-RECON-DUALISO-TIMER-SPLIT-1: held time before and after the run.
         * The GPU span is the backend's own event total for a successful run
         * (from timing_out, or read here when the caller passed none); when the
         * backend has no timing the run's wall stays unsplit (run_gpu_ms and sync_ms 0).
         * Taken before the device-loss scan, whose cost is not counted. */
        llrpDualIsoGpuSplitTiming_t * split = &g_llrawproc_last_dual_iso_gpu_split;
        /* Adversary r1 pass 3 A1: a caller that asks for no timing (the export
         * paths pass NULL timing_out) still gets the span split, read from the
         * backend as the recon:run stage event above reads it.
         * Adversary r1 passes 4-5 A1 (folded in r2): that fallback read is held
         * work after the run, so it runs BEFORE the held-end stamp and a slow
         * timing getter is booked to post_run_ms, not to the enclosing other_ms. */
        double split_span_ms = -1.0;
        if(run_called && run_rc == 0 && timing_out && timing_out->available)
        {
            split_span_ms = timing_out->total_ms;
        }
        else if(run_called && run_rc == 0 && g->last_timing)
        {
            igpu_recon_timing_t split_timing;
            memset(&split_timing, 0, sizeof(split_timing));
            if(g->last_timing(g->backend, &split_timing) == 0) split_span_ms = split_timing.total_ms;
        }
        const double split_held_end_s = mlv_stage_timing_now();
        if(run_called)
        {
            const double run_wall_ms = (split_run_end_s - split_run_start_s) * 1000.0;
            split->configure_ms += (split_run_start_s - split_lock_acquired_s) * 1000.0;
            split->run_wall_ms += run_wall_ms;
            split->post_run_ms += (split_held_end_s - split_run_end_s) * 1000.0;
            if(split_span_ms >= 0.0)
            {
                split->run_gpu_ms += split_span_ms;
                /* sync_ms (CoS #745 I1a): wall-clock remainder of the run not
                 * covered by the recorded event pairs; not a device sync time.
                 * Host setup before the first event and bookkeeping after the
                 * last one land here as well as any wait for the stream. */
                split->sync_ms += MAX(0.0, run_wall_ms - split_span_ms);
            }
        }
        else
        {
            split->configure_ms += (split_held_end_s - split_lock_acquired_s) * 1000.0;
        }
    }
    /* r7: releases queued during this run run now, the moment a blocking
     * release would have taken the mutex. The device-loss scan stays the last
     * statement before the unlock (GPU-LOSS-EMIT-BEFORE-UNLOCK-1). */
    llrawproc_gpu_recon_drain_deferred_releases_locked();
    llrawproc_gpu_suppress_on_device_loss_locked(telemetry_events, telemetry_event_count);
    pthread_mutex_unlock(&g_llrawproc_gpu_recon_backend_mutex);
    llrawproc_gpu_recon_wake_waiters();
    llrawproc_gpu_recon_after_unlock_for_testing();

    if(telemetry_sink)
    {
        int i;
        for(i = 0; i < telemetry_event_count; ++i)
        {
            llrawproc_gpu_stage_telemetry_emit(telemetry_sink, &telemetry_events[i], telemetry_emit_call[i]);
        }
    }

    if(g_llrawproc_gpu_recon_event_logger && (set_clip_called || set_luts_called || set_pattern_called))
    {
        char line[256];
        if(set_pattern_called)
        {
            snprintf(line, sizeof(line),
                     "gpu_recon_event kind=set_iso_pattern frame=%llu wall_ms=%.3f dur_ms=%.3f "
                     "width=%d height=%d rc=%d count=%lld pattern=%d%d%d%d",
                     (unsigned long long)frame_id, set_pattern_start_s * 1000.0, set_pattern_ms,
                     clip.width, clip.height, set_pattern_rc,
                     set_pattern_count,
                     clip.is_bright[0], clip.is_bright[1], clip.is_bright[2], clip.is_bright[3]);
            llrawproc_gpu_emit_recon_event(line);
        }
        if(set_clip_called)
        {
            snprintf(line, sizeof(line),
                     "gpu_recon_event kind=set_clip frame=%llu wall_ms=%.3f dur_ms=%.3f "
                     "width=%d height=%d rc=%d count=%lld changed=%s black=%d white=%d",
                     (unsigned long long)frame_id, set_clip_start_s * 1000.0, set_clip_ms,
                     clip.width, clip.height, set_clip_rc,
                     set_clip_count, set_clip_changed,
                     clip.black_level, clip.white_level);
            llrawproc_gpu_emit_recon_event(line);
        }
        if(set_luts_called)
        {
            snprintf(line, sizeof(line),
                     "gpu_recon_event kind=set_luts frame=%llu wall_ms=%.3f dur_ms=%.3f "
                     "width=%d height=%d rc=%d count=%lld",
                     (unsigned long long)frame_id, set_luts_start_s * 1000.0, set_luts_ms,
                     clip.width, clip.height, set_luts_rc,
                     set_luts_count);
            llrawproc_gpu_emit_recon_event(line);
        }
    }

    /* EXPORT-PROFILE-GPU-RECON-CACHE-COUNTERS-1 (adversary a6c336c1 A2): published here, after every post-unlock
     * callback (test hook, telemetry sink, event logger), so a run_backend() nested inside one of them on this
     * thread cannot leave its outcome where the caller reads this run's. */
    g_llrawproc_gpu_last_run_configure_outcome = configure_outcome;
    if(rc == -3) InterlockedExchange(&g_llrawproc_gpu_recon_drain_broken, 1);
    if(rc_out) *rc_out = rc;
    return rc == 0;
}

int llrpGpuPlaybackReconDrainBroken(void);
int llrpGpuPlaybackReconDrainBroken(void)
{
    return InterlockedCompareExchange(&g_llrawproc_gpu_recon_drain_broken, 0, 0) != 0 ? 1 : 0;
}

int llrpGpuPlaybackReconResetGlTextureResources(void);
int llrpGpuPlaybackReconResetGlTextureResources(void)
{
    llrawprocGpuExportBackend_t * g = &g_llrawproc_gpu_export_backend;
    int ok = 1;
    llrpGpuStageTelemetrySink_t telemetry_sink = NULL;
    llrawprocGpuStageTelemetryEvent_t leftovers[2];
    if(llrpGpuPlaybackReconWedged()) return 0;   /* r10 adversary A1: the GPU window's teardown never waits on a stuck probe */
    if(!llrawproc_gpu_recon_lock_unless_wedged()) return 0;   /* r13 (pass 22 A2): wedged while it waited */
    llrawproc_gpu_recon_drain_deferred_releases_locked();
    if(g->backend && g->reset_gl_texture_resources)
    {
        const int reset_rc = g->reset_gl_texture_resources(g->backend);
        if(reset_rc == -3) InterlockedExchange(&g_llrawproc_gpu_recon_drain_broken, 1);
        ok = (reset_rc == 0) ? 1 : 0;
    }
    /* r6: the GPU view releases its GL resources here, possibly after its
     * last render: the terminal drain, so the reset's own code is kept. */
    telemetry_sink = g_llrawproc_gpu_stage_telemetry_sink;
    if(telemetry_sink) llrawproc_gpu_stage_telemetry_take_leftovers(g, leftovers);
    if(telemetry_sink) llrawproc_gpu_suppress_on_device_loss_locked(leftovers, 2);
    pthread_mutex_unlock(&g_llrawproc_gpu_recon_backend_mutex);
    llrawproc_gpu_recon_wake_waiters();
    llrawproc_gpu_recon_after_unlock_for_testing();
    if(telemetry_sink) llrawproc_gpu_stage_telemetry_emit_leftovers(telemetry_sink, leftovers);
    return ok;
}

static int llrawproc_gpu_recon_run_cpu16(const dualiso_gpu_recon_state_t * state,
                                         const uint16_t * gpu_input,
                                         uint16_t * gpu_output,
                                         size_t raw_image_size,
                                         int prefer_playback_dll,
                                         uint64_t frame_id,
                                         int * rc_out,
                                         uint64_t * allocated_bytes_out,
                                         int * allocated_bytes_valid_out,
                                         llrpGpuPlaybackReconTiming_t * timing_out)
{
    return llrawproc_gpu_recon_run_backend(state,
                                          gpu_input,
                                          gpu_output,
                                          0,
                                          IGPU_OUT_CPU16,
                                          raw_image_size,
                                          prefer_playback_dll,
                                          frame_id,
                                           rc_out,
                                           allocated_bytes_out,
                                           allocated_bytes_valid_out,
                                           timing_out,
                                           NULL,
                                           NULL,
                                           NULL,
                                           NULL,
                                           0);
}

static int llrawproc_gpu_export_try_replace(uint16_t * cpu_output,
                                            const uint16_t * gpu_input,
                                            size_t raw_image_size,
                                            int interp_method,
                                            int amaze_admitted)
{
    dualiso_gpu_recon_state_t state;
    uint16_t * gpu_output = NULL;
    int rc = 0;
    uint64_t allocated_bytes = 0;
    int allocated_bytes_valid = 0;
    const size_t pixel_count = raw_image_size / sizeof(uint16_t);

    llrawproc_gpu_export_reset_last_run_state();
    if(!llrawproc_gpu_export_enabled())
    {
        llrawproc_gpu_export_set_skip_code(LLRP_GPU_EXPORT_SKIP_DISABLED);
        return 0;
    }
    if(!cpu_output || !gpu_input)
    {
        llrawproc_gpu_export_set_skip_code(LLRP_GPU_EXPORT_SKIP_MISSING_INPUT);
        return 0;
    }
    /* The state capture (dualiso.c:6881) publishes no state for an interpolation the
     * GPU cannot run, so AMaZE lands here: name the interpolation, not the state. */
    if(!dualiso_debug_get_last_gpu_recon_state(&state))
    {
        llrawproc_gpu_export_set_skip_code(llrawproc_gpu_export_refused_state_skip_code(
            interp_method, amaze_admitted, LLRP_GPU_EXPORT_SKIP_MISSING_RECON_STATE));
        return 0;
    }
    if(!state.valid)
    {
        llrawproc_gpu_export_set_skip_code(llrawproc_gpu_export_refused_state_skip_code(
            interp_method, amaze_admitted, LLRP_GPU_EXPORT_SKIP_INVALID_RECON_STATE));
        return 0;
    }
    if(pixel_count != (size_t)state.width * (size_t)state.height)
    {
        llrawproc_gpu_export_set_skip_code(LLRP_GPU_EXPORT_SKIP_SIZE_MISMATCH);
        return 0;
    }
    g_llrawproc_gpu_export_last_apply_dither = state.apply_dither;

    gpu_output = (uint16_t *)malloc(raw_image_size);
    if(!gpu_output)
    {
        llrawproc_gpu_export_set_skip_code(LLRP_GPU_EXPORT_SKIP_OUTPUT_ALLOC_FAILED);
        return 0;
    }

    g_llrawproc_gpu_export_last_run_attempted = 1;
    g_llrawproc_gpu_export_last_skip_code = LLRP_GPU_EXPORT_SKIP_NONE;
    (void)llrawproc_gpu_recon_run_cpu16(&state,
                                        gpu_input,
                                        gpu_output,
                                        raw_image_size,
                                        0,
                                        0,
                                        &rc,
                                        &allocated_bytes,
                                        &allocated_bytes_valid,
                                        NULL);
    g_llrawproc_gpu_export_last_configure = g_llrawproc_gpu_last_run_configure_outcome;
    g_llrawproc_gpu_export_last_run_rc = rc;
    if(allocated_bytes_valid)
    {
        g_llrawproc_gpu_export_last_allocated_bytes_valid = 1;
        g_llrawproc_gpu_export_last_allocated_bytes = allocated_bytes;
    }
    if(rc == 0 && memcmp(cpu_output, gpu_output, raw_image_size) == 0)
    {
        g_llrawproc_gpu_export_last_replaced = 1;
        memcpy(cpu_output, gpu_output, raw_image_size);
        free(gpu_output);
        return 1;
    }
    if(rc == 0)
    {
        unsigned long long mismatch_count = 0;
        for(size_t i = 0; i < pixel_count; ++i)
        {
            int cpu = (int)cpu_output[i];
            int gpu = (int)gpu_output[i];
            int diff = cpu - gpu;
            if(diff)
            {
                int abs_diff = diff < 0 ? -diff : diff;
                if(mismatch_count == 0)
                {
                    g_llrawproc_gpu_export_last_mismatch_first_index = (unsigned long long)i;
                    g_llrawproc_gpu_export_last_mismatch_first_cpu = cpu;
                    g_llrawproc_gpu_export_last_mismatch_first_gpu = gpu;
                }
                if(abs_diff > g_llrawproc_gpu_export_last_mismatch_max_abs)
                {
                    g_llrawproc_gpu_export_last_mismatch_max_abs = abs_diff;
                }
                ++mismatch_count;
            }
        }
        g_llrawproc_gpu_export_last_mismatch_count = mismatch_count;
        g_llrawproc_gpu_export_last_mismatch = 1;
    }

    free(gpu_output);
    return 0;
}

static int llrawproc_gpu_export_try_trusted(const dualiso_gpu_recon_state_t * state,
                                            const uint16_t * gpu_input,
                                            uint16_t * gpu_output,
                                            size_t raw_image_size)
{
    int rc = 0;
    uint64_t allocated_bytes = 0;
    int allocated_bytes_valid = 0;
    const size_t pixel_count = raw_image_size / sizeof(uint16_t);

    llrawproc_gpu_export_reset_last_run_state();
    if(!llrawproc_gpu_export_enabled())
    {
        llrawproc_gpu_export_set_skip_code(LLRP_GPU_EXPORT_SKIP_DISABLED);
        return 0;
    }
    if(!llrawproc_gpu_export_trusted_enabled())
    {
        return 0;
    }
    if(!gpu_input || !gpu_output)
    {
        llrawproc_gpu_export_set_skip_code(LLRP_GPU_EXPORT_SKIP_MISSING_INPUT);
        return 0;
    }
    if(!state)
    {
        llrawproc_gpu_export_set_skip_code(LLRP_GPU_EXPORT_SKIP_MISSING_RECON_STATE);
        return 0;
    }
    if(!state->valid)
    {
        llrawproc_gpu_export_set_skip_code(LLRP_GPU_EXPORT_SKIP_INVALID_RECON_STATE);
        return 0;
    }
    if(pixel_count != (size_t)state->width * (size_t)state->height)
    {
        llrawproc_gpu_export_set_skip_code(LLRP_GPU_EXPORT_SKIP_SIZE_MISMATCH);
        return 0;
    }
    g_llrawproc_gpu_export_last_apply_dither = state->apply_dither;
    g_llrawproc_gpu_export_last_run_attempted = 1;
    g_llrawproc_gpu_export_last_skip_code = LLRP_GPU_EXPORT_SKIP_NONE;
    (void)llrawproc_gpu_recon_run_cpu16(state,
                                        gpu_input,
                                        gpu_output,
                                        raw_image_size,
                                        0,
                                        0,
                                        &rc,
                                        &allocated_bytes,
                                        &allocated_bytes_valid,
                                        NULL);
    g_llrawproc_gpu_export_last_configure = g_llrawproc_gpu_last_run_configure_outcome;
    g_llrawproc_gpu_export_last_run_rc = rc;
    if(allocated_bytes_valid)
    {
        g_llrawproc_gpu_export_last_allocated_bytes_valid = 1;
        g_llrawproc_gpu_export_last_allocated_bytes = allocated_bytes;
    }
    if(rc == 0)
    {
        g_llrawproc_gpu_export_last_replaced = 1;
        g_llrawproc_gpu_export_last_trusted = 1;
        return 1;
    }
    /* DUALISO-GPU-AMAZE-RECON-CUDA-1 r2 adversary 92af8544 A1: a backend can write its output into
     * gpu_output (the frame buffer the CPU fallback reconstructs) and THEN fail (a CUDA call after
     * the D2H copy). The caller's CPU recon must start from the original Bayer14, so the frame is
     * restored from the input copy whenever the run did not succeed. gpu_input is the byte copy of
     * that buffer taken before any recon (llrawproc.c, gpu_export_input). */
    if(gpu_input != gpu_output)
    {
        memcpy(gpu_output, gpu_input, raw_image_size);
    }
    return 0;
}

static int llrawproc_gpu_playback_try_reconstruct(const dualiso_gpu_recon_state_t * state,
                                                  const uint16_t * gpu_input,
                                                  uint16_t * gpu_output,
                                                  size_t raw_image_size,
                                                  uint64_t frame_id)
{
    uint16_t * gpu_recon_output = NULL;
    int rc = -1;
    llrpGpuPlaybackReconTiming_t timing;
    int result;

    memset(&timing, 0, sizeof(timing));
    llrawproc_gpu_playback_reset_last_run_state();
    g_llrawproc_gpu_playback_last_state_valid =
        (state && state->valid) ? 1 : 0;
    if(state && state->valid)
    {
        g_llrawproc_gpu_playback_last_prepared_state = *state;
    }
    if(!state || !state->valid || !gpu_input || !gpu_output || raw_image_size == 0)
    {
        return 0;
    }

    gpu_recon_output = (uint16_t *)malloc(raw_image_size);
    if(!gpu_recon_output)
    {
        g_llrawproc_gpu_playback_last_run_rc = -2;
        return 0;
    }

    g_llrawproc_gpu_playback_last_run_attempted = 1;
    /* frame_id is threaded in explicitly by the caller (applyLLRawProcObjectWorker),
     * which captured it once from the same-thread ambient accessor rather than
     * having this consuming path re-read it itself. */
    result = llrawproc_gpu_recon_run_cpu16(state,
                                           gpu_input,
                                           gpu_recon_output,
                                           raw_image_size,
                                           1,
                                           frame_id,
                                           &rc,
                                           NULL,
                                           NULL,
                                           &timing);
    /* Same-thread status handoff to insertGpuPlaybackReconRunTelemetry()
     * (RenderFrameThread.cpp), win or lose -- a rejected/mismatched preupload
     * is exactly the case async-H2D telemetry needs to show. */
    g_llrawproc_gpu_playback_last_preupload_status = timing.preupload;
    if(result)
    {
        memcpy(gpu_output, gpu_recon_output, raw_image_size);
        free(gpu_recon_output);
        g_llrawproc_gpu_playback_last_run_rc = rc;
        g_llrawproc_gpu_playback_last_used = 1;
        return 1;
    }

    free(gpu_recon_output);
    g_llrawproc_gpu_playback_last_run_rc = rc;
    return 0;
}

int llrpGpuPlaybackReconRunGlTexture(const llrpGpuPlaybackReconState_t * state,
                                     const uint16_t * raw_input_bayer14,
                                     size_t raw_image_size,
                                     unsigned int gl_texture_id,
                                     int * rc_out,
                                     llrpGpuPlaybackReconTiming_t * timing_out);
int llrpGpuPlaybackReconRunGlTexture(const llrpGpuPlaybackReconState_t * state,
                                     const uint16_t * raw_input_bayer14,
                                     size_t raw_image_size,
                                     unsigned int gl_texture_id,
                                     int * rc_out,
                                     llrpGpuPlaybackReconTiming_t * timing_out)
{
    dualiso_gpu_recon_state_t private_state;
    if(rc_out) *rc_out = -1;
    if(timing_out) memset(timing_out, 0, sizeof(*timing_out));
    if(!llrawproc_gpu_playback_dualiso_state_from_public(state, &private_state))
    {
        return 0;
    }
    return llrawproc_gpu_recon_run_backend(&private_state,
                                          raw_input_bayer14,
                                          NULL,
                                          gl_texture_id,
                                          IGPU_OUT_GL_TEXTURE,
                                          raw_image_size,
                                          1,
                                          state->frame_id,
                                           rc_out,
                                           NULL,
                                           NULL,
                                           timing_out,
                                           NULL,
                                           NULL,
                                           NULL,
                                           NULL,
                                           (state && state->reduced_iso_notch) ? 1 : 0);
}

int llrpGpuPlaybackReconRunDeviceBayer16(const llrpGpuPlaybackReconState_t * state,
                                         const uint16_t * raw_input_bayer14,
                                         size_t raw_image_size,
                                         const uint16_t ** device_bayer16_out,
                                         int * width_out,
                                         int * height_out,
                                         int * rc_out,
                                         llrpGpuPlaybackReconTiming_t * timing_out);
int llrpGpuPlaybackReconRunDeviceBayer16(const llrpGpuPlaybackReconState_t * state,
                                         const uint16_t * raw_input_bayer14,
                                         size_t raw_image_size,
                                         const uint16_t ** device_bayer16_out,
                                         int * width_out,
                                         int * height_out,
                                         int * rc_out,
                                         llrpGpuPlaybackReconTiming_t * timing_out)
{
    dualiso_gpu_recon_state_t private_state;
    if(rc_out) *rc_out = -1;
    if(timing_out) memset(timing_out, 0, sizeof(*timing_out));
    if(device_bayer16_out) *device_bayer16_out = NULL;
    if(width_out) *width_out = 0;
    if(height_out) *height_out = 0;
    if(!device_bayer16_out || !width_out || !height_out) return 0;
    if(!llrawproc_gpu_playback_dualiso_state_from_public(state, &private_state))
    {
        return 0;
    }
    return llrawproc_gpu_recon_run_backend(&private_state,
                                          raw_input_bayer14,
                                          NULL,
                                          0,
                                          IGPU_OUT_DEVICE_BAYER16,
                                          raw_image_size,
                                          1,
                                          state->frame_id,
                                          rc_out,
                                          NULL,
                                          NULL,
                                          timing_out,
                                          device_bayer16_out,
                                          width_out,
                                          height_out,
                                          NULL,
                                          (state && state->reduced_iso_notch) ? 1 : 0);
}

int llrpGpuPlaybackReconRunRetainedDeviceBayer16(
    const llrpGpuPlaybackReconState_t * state,
    const uint16_t * raw_input_bayer14,
    size_t raw_image_size,
    llrpGpuPlaybackRetainedDeviceBayer16_t * retained_out,
    int * rc_out,
    llrpGpuPlaybackReconTiming_t * timing_out);
static int llrawproc_gpu_playback_run_retained(
    const llrpGpuPlaybackReconState_t * state,
    const uint16_t * raw_input_bayer14,
    size_t raw_image_size,
    llrpGpuPlaybackRetainedDeviceBayer16_t * retained_out,
    int * rc_out,
    llrpGpuPlaybackReconTiming_t * timing_out,
    int reduced_iso_notch);
int llrpGpuPlaybackReconRunRetainedDeviceBayer16(
    const llrpGpuPlaybackReconState_t * state,
    const uint16_t * raw_input_bayer14,
    size_t raw_image_size,
    llrpGpuPlaybackRetainedDeviceBayer16_t * retained_out,
    int * rc_out,
    llrpGpuPlaybackReconTiming_t * timing_out)
{
    return llrawproc_gpu_playback_run_retained(state, raw_input_bayer14, raw_image_size,
                                               retained_out, rc_out, timing_out,
                                               (state && state->reduced_iso_notch) ? 1 : 0);
}

/* DUALISO-CONFIGURE-CACHE-1 r3 test-only: one run exactly as the reduced route makes it (reduced_iso_notch=1,
 * through llrawproc_gpu_playback_run_retained), with the retained output released at once so a later run may
 * change dims. Only the reduced route passes the notch flag, and it needs a whole MLV frame to get there. */
int llrpGpuPlaybackReconRunReducedNotchProbeForTesting(const llrpGpuPlaybackReconState_t * state,
                                                       const uint16_t * raw_input_bayer14,
                                                       size_t raw_image_size,
                                                       int * rc_out);
static int llrawproc_gpu_playback_run_retained(
    const llrpGpuPlaybackReconState_t * state,
    const uint16_t * raw_input_bayer14,
    size_t raw_image_size,
    llrpGpuPlaybackRetainedDeviceBayer16_t * retained_out,
    int * rc_out,
    llrpGpuPlaybackReconTiming_t * timing_out,
    int reduced_iso_notch);
int llrpGpuPlaybackReconRunReducedNotchProbeForTesting(const llrpGpuPlaybackReconState_t * state,
                                                       const uint16_t * raw_input_bayer14,
                                                       size_t raw_image_size,
                                                       int * rc_out)
{
    llrpGpuPlaybackRetainedDeviceBayer16_t retained;
    llrpGpuPlaybackReconTiming_t timing;
    memset(&retained, 0, sizeof(retained));
    const int used = llrawproc_gpu_playback_run_retained(state, raw_input_bayer14, raw_image_size,
                                                         &retained, rc_out, &timing, 1);
    if(used && retained.token) llrpGpuPlaybackReconReleaseRetainedDeviceBayer16(retained.token);
    return used;
}

/* PLAYBACK-CUDA-HONOUR-SCALE-1 r2: reduced_iso_notch=1 only for the reduced
 * route (llrawproc_with_dims_gpu_playback_texture). */
static int llrawproc_gpu_playback_run_retained(
    const llrpGpuPlaybackReconState_t * state,
    const uint16_t * raw_input_bayer14,
    size_t raw_image_size,
    llrpGpuPlaybackRetainedDeviceBayer16_t * retained_out,
    int * rc_out,
    llrpGpuPlaybackReconTiming_t * timing_out,
    int reduced_iso_notch)
{
    dualiso_gpu_recon_state_t private_state;
    const uint16_t * device_bayer16 = NULL;
    int width = 0;
    int height = 0;
    if(rc_out) *rc_out = -1;
    if(timing_out) memset(timing_out, 0, sizeof(*timing_out));
    if(retained_out) memset(retained_out, 0, sizeof(*retained_out));
    if(!retained_out) return 0;
    if(!llrawproc_gpu_playback_dualiso_state_from_public(state, &private_state))
    {
        return 0;
    }
    return llrawproc_gpu_recon_run_backend(&private_state,
                                          raw_input_bayer14,
                                          NULL,
                                          0,
                                          IGPU_OUT_DEVICE_BAYER16,
                                          raw_image_size,
                                          1,
                                          state->frame_id,
                                          rc_out,
                                          NULL,
                                          NULL,
                                          timing_out,
                                          &device_bayer16,
                                          &width,
                                          &height,
                                          retained_out,
                                          reduced_iso_notch);
}

int llrpGpuPlaybackReconCopyLastDeviceBayer16ToGlTexture(unsigned int gl_texture_id,
                                                         int * rc_out);
int llrpGpuPlaybackReconCopyLastDeviceBayer16ToGlTexture(unsigned int gl_texture_id,
                                                         int * rc_out)
{
    llrawprocGpuExportBackend_t * g = &g_llrawproc_gpu_export_backend;
    int rc = -1;
    /* DUALISO-GPU-AMAZE-RECON-CUDA-1 r2 adversary A2 sibling: the copy is a CUDA call made under the
     * backend mutex, so it is captured and scanned for a device-loss code before the unlock, like
     * run_backend's calls. A successful copy emits nothing new (its sink records are unchanged). */
    const llrpGpuStageTelemetrySink_t telemetry_sink = g_llrawproc_gpu_stage_telemetry_sink;
    llrawprocGpuStageTelemetryEvent_t copy_event;
    int copy_captured = 0;
    if(rc_out) *rc_out = -1;
    if(llrpGpuCudaSuppressed())
    {
        if(rc_out) *rc_out = LLRP_GPU_PLAYBACK_RECON_RC_CUDA_SUPPRESSED;
        return 0;
    }
    if(gl_texture_id == 0) return 0;
    /* r11 (Grok G4): wedged, there is no backend (the -3 of the no-backend branch below), and no wait on a stuck probe */
    if(llrpGpuPlaybackReconWedged())
    {
        if(rc_out) *rc_out = -3;
        return 0;
    }

    if(!llrawproc_gpu_recon_lock_unless_wedged())   /* r13 (pass 22 A2): wedged while it waited, the same -3 */
    {
        if(rc_out) *rc_out = -3;
        return 0;
    }
    llrawproc_gpu_recon_drain_deferred_releases_locked();
    /* r6: read again under the lock (see llrawproc_gpu_recon_run_backend). */
    if(llrpGpuCudaSuppressed())
    {
        rc = LLRP_GPU_PLAYBACK_RECON_RC_CUDA_SUPPRESSED;
    }
    else if(g->backend && !g->unavailable && g->copy_last_device_output_to_gl_texture)
    {
        const double copy_start_s = mlv_stage_timing_now();
        if(telemetry_sink)
            llrawproc_gpu_stage_telemetry_enter(g, &copy_event, IGPU_CUDA_ERROR_CHANNEL_RENDER);
        rc = g->copy_last_device_output_to_gl_texture(g->backend, gl_texture_id);
        if(rc == -3) InterlockedExchange(&g_llrawproc_gpu_recon_drain_broken, 1);
        if(telemetry_sink)
        {
            llrawproc_gpu_stage_telemetry_capture(g, &copy_event, "recon:copy_to_gl",
                                                  IGPU_CUDA_ERROR_CHANNEL_RENDER, rc,
                                                  (mlv_stage_timing_now() - copy_start_s) * 1000.0);
            copy_captured = 1;
        }
    }
    else
    {
        rc = -3;
    }
    /* r4 (GPU-LOSS-EMIT-BEFORE-UNLOCK-1 census): the device-loss scan is the one statement just
     * ahead of the unlock, as in every other capturing section. */
    if(copy_captured) llrawproc_gpu_suppress_on_device_loss_locked(&copy_event, 1);
    pthread_mutex_unlock(&g_llrawproc_gpu_recon_backend_mutex);
    llrawproc_gpu_recon_wake_waiters();
    if(copy_captured)
        llrawproc_gpu_stage_telemetry_emit(telemetry_sink, &copy_event, rc != 0);

    if(rc_out) *rc_out = rc;
    return rc == 0;
}

int llrpGpuPlaybackReconReleaseRetainedDeviceBayer16(uint64_t token);
int llrpGpuPlaybackReconReleaseRetainedDeviceBayer16(uint64_t token)
{
    int rc = -1;
    if(token == 0) return 1;

    /* r7: with the lever on, a busy backend mutex queues the release (see
     * llrawproc_gpu_recon_drain_deferred_releases_locked) and returns 1. */
    if(llrawproc_gpu_release_deferred_enabled())
    {
        if(pthread_mutex_trylock(&g_llrawproc_gpu_recon_backend_mutex) == 0)
        {
            llrawproc_gpu_recon_drain_deferred_releases_locked();
            rc = llrawproc_gpu_recon_release_token_locked(token);
            pthread_mutex_unlock(&g_llrawproc_gpu_recon_backend_mutex);
            llrawproc_gpu_recon_wake_waiters();
            InterlockedIncrement64(&g_llrawproc_gpu_release_sync);
            return rc == 0 || rc == 1;
        }
        if(llrawproc_gpu_recon_queue_release(token))
        {
            /* The holder may have run its last drain before this push: if the
             * mutex is free now, drain here rather than wait for the next holder. */
            if(pthread_mutex_trylock(&g_llrawproc_gpu_recon_backend_mutex) == 0)
            {
                llrawproc_gpu_recon_drain_deferred_releases_locked();
                pthread_mutex_unlock(&g_llrawproc_gpu_recon_backend_mutex);
                llrawproc_gpu_recon_wake_waiters();
            }
            return 1;
        }
        /* Ring full: the blocking release below; the token is never dropped. */
    }

    /* r11 (Grok G4): wedged, the release never waits on a stuck probe. The token is queued for the next holder (the probe
     * itself drains it if it returns), whatever the lever says; a full ring answers 0 and the token stays outstanding. */
    if(llrpGpuPlaybackReconWedged()) return llrawproc_gpu_recon_queue_release(token);
    if(!llrawproc_gpu_recon_lock_unless_wedged()) return llrawproc_gpu_recon_queue_release(token);   /* r13 (pass 22 A2) */
    llrawproc_gpu_recon_drain_deferred_releases_locked();
    rc = llrawproc_gpu_recon_release_token_locked(token);
    pthread_mutex_unlock(&g_llrawproc_gpu_recon_backend_mutex);
    llrawproc_gpu_recon_wake_waiters();
    InterlockedIncrement64(&g_llrawproc_gpu_release_sync);

    return rc == 0 || rc == 1;
}

int llrpGpuPlaybackReconRetainedOutstandingCount(void)
{
    int count;
    /* r11 (Grok G4): the session summary reads this on the window's thread at every Stop; wedged, it answers
     * LLRP_GPU_PLAYBACK_RECON_COUNT_UNKNOWN at once instead of waiting on the mutex a stuck probe holds. */
    if(llrpGpuPlaybackReconWedged()) return LLRP_GPU_PLAYBACK_RECON_COUNT_UNKNOWN;
    if(!llrawproc_gpu_recon_lock_unless_wedged()) return LLRP_GPU_PLAYBACK_RECON_COUNT_UNKNOWN;   /* r13 (pass 22 A2) */
    /* r7: queued releases first, so the count is what the blocking release gave. */
    llrawproc_gpu_recon_drain_deferred_releases_locked();
    count = g_llrawproc_gpu_export_backend.retained_outstanding_count;
    pthread_mutex_unlock(&g_llrawproc_gpu_recon_backend_mutex);
    llrawproc_gpu_recon_wake_waiters();
    return count;
}

uint64_t llrpGpuPlaybackReconClipDimsChangeRefusals(void)
{
    uint64_t refusals;
    /* r11 (Grok G4): as the outstanding count above: wedged, LLRP_GPU_PLAYBACK_RECON_REFUSALS_UNKNOWN and no wait */
    if(llrpGpuPlaybackReconWedged()) return LLRP_GPU_PLAYBACK_RECON_REFUSALS_UNKNOWN;
    if(!llrawproc_gpu_recon_lock_unless_wedged()) return LLRP_GPU_PLAYBACK_RECON_REFUSALS_UNKNOWN;   /* r13 (pass 22 A2) */
    llrawproc_gpu_recon_drain_deferred_releases_locked();
    refusals = g_llrawproc_gpu_export_backend.clip_dims_change_refusals;
    pthread_mutex_unlock(&g_llrawproc_gpu_recon_backend_mutex);
    llrawproc_gpu_recon_wake_waiters();
    return refusals;
}

int llrpGpuPlaybackReconReducedIsoNotchAvailable(void)
{
    llrawprocGpuExportBackend_t * g = &g_llrawproc_gpu_export_backend;
    int available = -1;
    /* r11 (Grok G4): wedged, no backend is loaded as far as this session can see: -1, and no wait */
    if(llrpGpuPlaybackReconWedged()) return available;
    if(!llrawproc_gpu_recon_lock_unless_wedged()) return available;   /* r13 (pass 22 A2): wedged while it waited */
    llrawproc_gpu_recon_drain_deferred_releases_locked();
    if(g->backend && !g->unavailable)
    {
        available = g->set_reduced_iso_notch ? 1 : 0;
    }
    pthread_mutex_unlock(&g_llrawproc_gpu_recon_backend_mutex);
    llrawproc_gpu_recon_wake_waiters();
    return available;
}

uint64_t llrpGpuPlaybackReconSetClipCount(void)
{
    return (uint64_t)InterlockedCompareExchange64(&g_llrawproc_gpu_set_clip_count, 0, 0);
}

uint64_t llrpGpuPlaybackReconSetLutsCount(void)
{
    return (uint64_t)InterlockedCompareExchange64(&g_llrawproc_gpu_set_luts_count, 0, 0);
}

uint64_t llrpGpuPlaybackReconSetIsoPatternCount(void)
{
    return (uint64_t)InterlockedCompareExchange64(&g_llrawproc_gpu_set_iso_pattern_count, 0, 0);
}

uint64_t llrpGpuPlaybackReconConfigureGeneration(void)
{
    return (uint64_t)InterlockedCompareExchange64(&g_llrawproc_gpu_configure_generation, 0, 0);
}

int llrpGpuPlaybackReconTakeLastRunConfigureCounts(uint64_t * set_clip, uint64_t * set_luts, uint64_t * set_pattern,
                                                   uint64_t * configure_generation)
{
    const int valid = g_llrawproc_gpu_last_run_configure_counts_valid;
    if(valid)
    {
        if(set_clip) *set_clip = g_llrawproc_gpu_last_run_configure_counts[0];
        if(set_luts) *set_luts = g_llrawproc_gpu_last_run_configure_counts[1];
        if(set_pattern) *set_pattern = g_llrawproc_gpu_last_run_configure_counts[2];
        if(configure_generation) *configure_generation = g_llrawproc_gpu_last_run_configure_counts[3];
    }
    g_llrawproc_gpu_last_run_configure_counts_valid = 0;
    return valid;
}

void llrpSetGpuReconEventLogger(llrpGpuReconEventLogger_t logger)
{
    g_llrawproc_gpu_recon_event_logger = logger;
}

void llrpSetGpuStageTelemetrySink(llrpGpuStageTelemetrySink_t sink)
{
    g_llrawproc_gpu_stage_telemetry_sink = sink;
}

llrpGpuStageTelemetrySink_t llrpGetGpuStageTelemetrySinkForTesting(void)
{
    return g_llrawproc_gpu_stage_telemetry_sink;
}

int llrpGpuPlaybackReconRunCpu16Probe(const llrpGpuPlaybackReconState_t * state,
                                      const uint16_t * raw_input_bayer14,
                                      size_t raw_image_size,
                                      uint16_t * output_bayer16,
                                      int * rc_out,
                                      llrpGpuPlaybackReconTiming_t * timing_out);
int llrpGpuPlaybackReconRunCpu16Probe(const llrpGpuPlaybackReconState_t * state,
                                      const uint16_t * raw_input_bayer14,
                                      size_t raw_image_size,
                                      uint16_t * output_bayer16,
                                      int * rc_out,
                                      llrpGpuPlaybackReconTiming_t * timing_out)
{
    dualiso_gpu_recon_state_t private_state;
    if(rc_out) *rc_out = -1;
    if(timing_out) memset(timing_out, 0, sizeof(*timing_out));
    if(!output_bayer16) return 0;
    if(!llrawproc_gpu_playback_dualiso_state_from_public(state, &private_state))
    {
        return 0;
    }
    return llrawproc_gpu_recon_run_backend(&private_state,
                                          raw_input_bayer14,
                                          output_bayer16,
                                          0,
                                          IGPU_OUT_CPU16,
                                          raw_image_size,
                                          1,
                                          state->frame_id,
                                           rc_out,
                                           NULL,
                                           NULL,
                                           timing_out,
                                           NULL,
                                           NULL,
                                           NULL,
                                           NULL,
                                           (state && state->reduced_iso_notch) ? 1 : 0);
}

/* EXPORT-PROFILE-GPU-RECON-CACHE-COUNTERS-1 test-only: one trusted export run (llrawproc_gpu_export_try_trusted,
 * under its own MLVAPP_GPU_EXPORT / MLVAPP_GPU_EXPORT_TRUSTED opt-ins) on a public state, so a test reads that
 * run's llrpGetLastGpuExportTelemetry. Returns try_trusted's result (0 also for a state that does not convert). */
int llrpGpuExportTryTrustedProbeForTesting(const llrpGpuPlaybackReconState_t * state,
                                           const uint16_t * raw_input_bayer14,
                                           size_t raw_image_size,
                                           uint16_t * output_bayer16);
int llrpGpuExportTryTrustedProbeForTesting(const llrpGpuPlaybackReconState_t * state,
                                           const uint16_t * raw_input_bayer14,
                                           size_t raw_image_size,
                                           uint16_t * output_bayer16)
{
    dualiso_gpu_recon_state_t private_state;
    if(!llrawproc_gpu_playback_dualiso_state_from_public(state, &private_state)) return 0;
    return llrawproc_gpu_export_try_trusted(&private_state, raw_input_bayer14, output_bayer16, raw_image_size);
}
#else
static int llrawproc_gpu_export_backend_available(int prefer_playback_dll)
{
    (void)prefer_playback_dll;
    return 0;
}

static int llrawproc_gpu_recon_backend_available_guarded(int prefer_playback_dll, const char * backend_name)
{
    (void)backend_name;
    return llrawproc_gpu_export_backend_available(prefer_playback_dll);
}

static int llrawproc_gpu_export_amaze_symbol_present(void)
{
    return 0;
}

int llrpGpuPlaybackReconPreloadBackend(double * load_ms)
{
    if(load_ms) *load_ms = 0.0;
    return 0;
}

int llrpGpuPlaybackReconProbeBackend(const char * backend_name, double * load_ms)
{
    (void)backend_name;
    if(load_ms) *load_ms = 0.0;
    return 0;
}

int llrpGpuPlaybackReconBackendInstalled(void)
{
    return 0;
}
void llrpGpuPlaybackReconSetProbeDeadlineForThisThread(long long sampled_qpc, long long remaining_us) { (void)sampled_qpc; (void)remaining_us; } long long llrpGpuPlaybackReconProbeClockNow(void) { return 0; } void llrpGpuPlaybackReconPinDefaultAbsence(int pinned) { (void)pinned; } int llrpGpuPlaybackReconDefaultAbsencePinned(void) { return 0; } void llrpGpuPlaybackReconPinOff(int pinned) { (void)pinned; } int llrpGpuPlaybackReconPinnedOff(void) { return 0; }
void llrpGpuPlaybackReconSetWedged(int wedged)
{
    (void)wedged;
}

int llrpGpuPlaybackReconWedged(void)
{
    return 0;
}

void llrpSetGpuReconLockSliceForTesting(int (*slice)(unsigned slice));
void llrpSetGpuReconLockSliceForTesting(int (*slice)(unsigned slice))
{
    (void)slice;
}

void llrpSetGpuReconLockWaitForTesting(void (*wait)(unsigned slice));
void llrpSetGpuReconLockWaitForTesting(void (*wait)(unsigned slice))
{
    (void)wait;
}

void llrpSetGpuReconLockBackstopMsForTesting(unsigned long ms);
void llrpSetGpuReconLockBackstopMsForTesting(unsigned long ms)
{
    (void)ms;
}

long llrpGpuReconLockBusySlicesForTesting(void);
long llrpGpuReconLockBusySlicesForTesting(void)
{
    return 0;
}

unsigned long llrpGpuReconLockLastTimeoutMsForTesting(void);
unsigned long llrpGpuReconLockLastTimeoutMsForTesting(void)
{
    return 0;
}

int llrpResetGpuExportBackendForTesting(void);
int llrpResetGpuExportBackendForTesting(void)
{
    return 1;
}

int llrpSetGpuReconCreateForTesting(void * (*create)(const char * backend_name));
int llrpSetGpuReconCreateForTesting(void * (*create)(const char * backend_name))
{
    (void)create;
    return 0;
}

int llrpNoteReleasedCudaErrorForTesting(int channel, int code);
int llrpNoteReleasedCudaErrorForTesting(int channel, int code)
{
    (void)channel;
    (void)code;
    return 0;
}

int llrpGpuExportBackendAttemptedForTesting(void);
int llrpGpuExportBackendAttemptedForTesting(void)
{
    return 0;
} int llrpGpuExportBackendReleasesForTesting(void); int llrpGpuExportBackendReleasesForTesting(void) { return 0; }   /* r22 (25cc9c1e:A1) */

int llrpGpuExportBackendUnavailableForTesting(void);
int llrpGpuExportBackendUnavailableForTesting(void)
{
    return 1;
}

/* RenderFrameThread is shared by every desktop platform, while the dynamic
 * GPU recon backend is Windows-only.  Keep the public preupload API complete
 * here and fail closed when that backend cannot exist. */
int llrpGpuPlaybackReconPreuploadFrame(uint64_t frame_id,
                                      const uint16_t * raw_input_bayer14,
                                      size_t raw_image_size);
int llrpGpuPlaybackReconPreuploadFrame(uint64_t frame_id,
                                      const uint16_t * raw_input_bayer14,
                                      size_t raw_image_size)
{
    if(llrawproc_observe_preupload_for_testing(frame_id, raw_input_bayer14, raw_image_size))
    {
        return 1;
    }
    (void)frame_id;
    (void)raw_input_bayer14;
    (void)raw_image_size;
    return 0;
}

static int llrawproc_gpu_export_try_replace(uint16_t * cpu_output,
                                            const uint16_t * gpu_input,
                                            size_t raw_image_size,
                                            int interp_method,
                                            int amaze_admitted)
{
    (void)cpu_output;
    (void)gpu_input;
    (void)raw_image_size;
    (void)interp_method;
    (void)amaze_admitted;
    return 0;
}

static int llrawproc_gpu_export_try_trusted(const dualiso_gpu_recon_state_t * state,
                                            const uint16_t * gpu_input,
                                            uint16_t * gpu_output,
                                            size_t raw_image_size)
{
    (void)state;
    (void)gpu_input;
    (void)gpu_output;
    (void)raw_image_size;
    return 0;
}

static int llrawproc_gpu_playback_try_reconstruct(const dualiso_gpu_recon_state_t * state,
                                                  const uint16_t * gpu_input,
                                                  uint16_t * gpu_output,
                                                  size_t raw_image_size,
                                                  uint64_t frame_id)
{
    (void)state;
    (void)gpu_input;
    (void)gpu_output;
    (void)raw_image_size;
    (void)frame_id;
    llrawproc_gpu_playback_reset_last_run_state();
    g_llrawproc_gpu_playback_last_run_attempted = 1;
    g_llrawproc_gpu_playback_last_run_rc = -1;
    return 0;
}

int llrpGpuPlaybackReconRunGlTexture(const llrpGpuPlaybackReconState_t * state,
                                     const uint16_t * raw_input_bayer14,
                                     size_t raw_image_size,
                                     unsigned int gl_texture_id,
                                     int * rc_out,
                                     llrpGpuPlaybackReconTiming_t * timing_out);
int llrpGpuPlaybackReconRunGlTexture(const llrpGpuPlaybackReconState_t * state,
                                     const uint16_t * raw_input_bayer14,
                                     size_t raw_image_size,
                                     unsigned int gl_texture_id,
                                     int * rc_out,
                                     llrpGpuPlaybackReconTiming_t * timing_out)
{
    (void)state;
    (void)raw_input_bayer14;
    (void)raw_image_size;
    (void)gl_texture_id;
    if(rc_out) *rc_out = -1;
    if(timing_out) memset(timing_out, 0, sizeof(*timing_out));
    return 0;
}

int llrpGpuPlaybackReconRunDeviceBayer16(const llrpGpuPlaybackReconState_t * state,
                                         const uint16_t * raw_input_bayer14,
                                         size_t raw_image_size,
                                         const uint16_t ** device_bayer16_out,
                                         int * width_out,
                                         int * height_out,
                                         int * rc_out,
                                         llrpGpuPlaybackReconTiming_t * timing_out);
int llrpGpuPlaybackReconRunDeviceBayer16(const llrpGpuPlaybackReconState_t * state,
                                         const uint16_t * raw_input_bayer14,
                                         size_t raw_image_size,
                                         const uint16_t ** device_bayer16_out,
                                         int * width_out,
                                         int * height_out,
                                         int * rc_out,
                                         llrpGpuPlaybackReconTiming_t * timing_out)
{
    (void)state;
    (void)raw_input_bayer14;
    (void)raw_image_size;
    if(device_bayer16_out) *device_bayer16_out = NULL;
    if(width_out) *width_out = 0;
    if(height_out) *height_out = 0;
    if(rc_out) *rc_out = -1;
    if(timing_out) memset(timing_out, 0, sizeof(*timing_out));
    return 0;
}

int llrpGpuPlaybackReconRunRetainedDeviceBayer16(
    const llrpGpuPlaybackReconState_t * state,
    const uint16_t * raw_input_bayer14,
    size_t raw_image_size,
    llrpGpuPlaybackRetainedDeviceBayer16_t * retained_out,
    int * rc_out,
    llrpGpuPlaybackReconTiming_t * timing_out);
int llrpGpuPlaybackReconRunRetainedDeviceBayer16(
    const llrpGpuPlaybackReconState_t * state,
    const uint16_t * raw_input_bayer14,
    size_t raw_image_size,
    llrpGpuPlaybackRetainedDeviceBayer16_t * retained_out,
    int * rc_out,
    llrpGpuPlaybackReconTiming_t * timing_out)
{
    (void)state;
    (void)raw_input_bayer14;
    (void)raw_image_size;
    if(retained_out) memset(retained_out, 0, sizeof(*retained_out));
    if(rc_out) *rc_out = -1;
    if(timing_out) memset(timing_out, 0, sizeof(*timing_out));
    return 0;
}

int llrpGpuPlaybackReconReleaseRetainedDeviceBayer16(uint64_t token);
int llrpGpuPlaybackReconReleaseRetainedDeviceBayer16(uint64_t token)
{
    (void)token;
    return 1;
}

int llrpGpuPlaybackReconCopyLastDeviceBayer16ToGlTexture(unsigned int gl_texture_id,
                                                         int * rc_out);
int llrpGpuPlaybackReconCopyLastDeviceBayer16ToGlTexture(unsigned int gl_texture_id,
                                                         int * rc_out)
{
    (void)gl_texture_id;
    if(rc_out) *rc_out = -1;
    return 0;
}

int llrpGpuPlaybackReconRunCpu16Probe(const llrpGpuPlaybackReconState_t * state,
                                      const uint16_t * raw_input_bayer14,
                                      size_t raw_image_size,
                                      uint16_t * output_bayer16,
                                      int * rc_out,
                                      llrpGpuPlaybackReconTiming_t * timing_out);
int llrpGpuPlaybackReconRunCpu16Probe(const llrpGpuPlaybackReconState_t * state,
                                      const uint16_t * raw_input_bayer14,
                                      size_t raw_image_size,
                                      uint16_t * output_bayer16,
                                      int * rc_out,
                                      llrpGpuPlaybackReconTiming_t * timing_out)
{
    (void)state;
    (void)raw_input_bayer14;
    (void)raw_image_size;
    (void)output_bayer16;
    if(rc_out) *rc_out = -1;
    if(timing_out) memset(timing_out, 0, sizeof(*timing_out));
    return 0;
}

int llrpGpuExportTryTrustedProbeForTesting(const llrpGpuPlaybackReconState_t * state,
                                           const uint16_t * raw_input_bayer14,
                                           size_t raw_image_size,
                                           uint16_t * output_bayer16);
int llrpGpuExportTryTrustedProbeForTesting(const llrpGpuPlaybackReconState_t * state,
                                           const uint16_t * raw_input_bayer14,
                                           size_t raw_image_size,
                                           uint16_t * output_bayer16)
{
    (void)state;
    (void)raw_input_bayer14;
    (void)raw_image_size;
    (void)output_bayer16;
    return 0;
}

int llrpGpuPlaybackReconGetBackendInfo(llrpGpuPlaybackReconBackendInfo_t * info);
int llrpGpuPlaybackReconGetBackendInfo(llrpGpuPlaybackReconBackendInfo_t * info)
{
    if(!info) return 0;
    memset(info, 0, sizeof(*info));
    info->unavailable = 1;
    snprintf(info->requested_backend,
             sizeof(info->requested_backend),
             "%s",
             "cuda");
    return 1;
}

int llrpGpuPlaybackReconGetBackendInfoWithin(llrpGpuPlaybackReconBackendInfo_t * info, int wait_ms);
int llrpGpuPlaybackReconGetBackendInfoWithin(llrpGpuPlaybackReconBackendInfo_t * info, int wait_ms)
{
    (void)wait_ms;
    return llrpGpuPlaybackReconGetBackendInfo(info);
}

int llrpGpuPlaybackReconResetGlTextureResources(void);
int llrpGpuPlaybackReconResetGlTextureResources(void)
{
    return 0;
}

int llrpGpuPlaybackReconDrainBroken(void);
int llrpGpuPlaybackReconDrainBroken(void)
{
    return 0;
}

int llrpGpuPlaybackReconRetainedOutstandingCount(void)
{
    return 0;
}

/* r7: no backend in this build, so nothing is ever queued. */
void llrpGpuPlaybackReconReleaseStats(llrpGpuReconReleaseStats_t * out, int reset_max_depth)
{
    (void)reset_max_depth;
    if(out) memset(out, 0, sizeof(*out));
}

int llrpReinitGpuReconReleaseDeferredForTesting(void);
int llrpReinitGpuReconReleaseDeferredForTesting(void)
{
    return 0;
}

uint64_t llrpGpuPlaybackReconClipDimsChangeRefusals(void)
{
    return 0;
}

static int llrawproc_gpu_playback_run_retained(
    const llrpGpuPlaybackReconState_t * state,
    const uint16_t * raw_input_bayer14,
    size_t raw_image_size,
    llrpGpuPlaybackRetainedDeviceBayer16_t * retained_out,
    int * rc_out,
    llrpGpuPlaybackReconTiming_t * timing_out,
    int reduced_iso_notch)
{
    (void)reduced_iso_notch;
    return llrpGpuPlaybackReconRunRetainedDeviceBayer16(state, raw_input_bayer14, raw_image_size,
                                                        retained_out, rc_out, timing_out);
}

int llrpGpuPlaybackReconReducedIsoNotchAvailable(void)
{
    return -1;
}

uint64_t llrpGpuPlaybackReconSetClipCount(void)
{
    return 0;
}

uint64_t llrpGpuPlaybackReconSetLutsCount(void)
{
    return 0;
}

uint64_t llrpGpuPlaybackReconSetIsoPatternCount(void)
{
    return 0;
}

uint64_t llrpGpuPlaybackReconConfigureGeneration(void)
{
    return 0;
}

int llrpGpuPlaybackReconTakeLastRunConfigureCounts(uint64_t * set_clip, uint64_t * set_luts, uint64_t * set_pattern,
                                                   uint64_t * configure_generation)
{
    (void)set_clip;
    (void)set_luts;
    (void)set_pattern;
    (void)configure_generation;
    return 0;
}

void llrpSetGpuReconEventLogger(llrpGpuReconEventLogger_t logger)
{
    (void)logger;
}

void llrpSetGpuStageTelemetrySink(llrpGpuStageTelemetrySink_t sink)
{
    (void)sink;
}

/* GPU-DEVICE-LOSS-SELF-HEAL-1: no recon backend here, but GpuDebayer.cpp and
 * the playback gate read the same flag on every platform. */
static volatile int g_llrawproc_gpu_cuda_suppressed = 0;

void llrpSetGpuCudaSuppressed(int suppressed)
{
    __atomic_store_n(&g_llrawproc_gpu_cuda_suppressed, suppressed ? 1 : 0, __ATOMIC_SEQ_CST);
}

int llrpGpuCudaSuppressed(void)
{
    return __atomic_load_n(&g_llrawproc_gpu_cuda_suppressed, __ATOMIC_RELAXED) != 0;
}

void llrpSetGpuDeviceLossClassifier(llrpGpuDeviceLossClassifier_t classifier)
{
    (void)classifier;
}

int llrpGpuPlaybackReconDrainCudaErrorsAtTeardown(int wait_ms)
{
    (void)wait_ms;
    return 0;
}

llrpGpuStageTelemetrySink_t llrpGetGpuStageTelemetrySinkForTesting(void)
{
    return NULL;
}
#endif

static int llrawproc_worker_copy_pixel_map(pixel_map * destination,
                                           const pixel_map * source)
{
    if (!destination || !source)
    {
        return 0;
    }

    destination->type = source->type;
    destination->count = source->count;

    if (!source->pixels || source->count == 0)
    {
        return 1;
    }

    if (destination->capacity < source->count)
    {
        pixel_xy * resized = realloc(destination->pixels, source->count * sizeof(pixel_xy));
        if (!resized)
        {
            destination->count = 0;
            return 0;
        }
        destination->pixels = resized;
        destination->capacity = source->count;
    }

    memcpy(destination->pixels, source->pixels, source->count * sizeof(pixel_xy));
    g_llrawproc_debug_pixel_map_copy_count++;
    return 1;
}

static int llrawproc_worker_ensure_u16_copy(uint16_t ** destination,
                                            uint32_t * capacity_bytes,
                                            const uint16_t * source,
                                            uint32_t source_bytes)
{
    if (!destination || !capacity_bytes)
    {
        return 0;
    }

    if (!source || source_bytes == 0)
    {
        return 1;
    }

    if (*capacity_bytes < source_bytes)
    {
        uint16_t * resized = realloc(*destination, source_bytes);
        if (!resized)
        {
            return 0;
        }
        *destination = resized;
        *capacity_bytes = source_bytes;
    }

    memcpy(*destination, source, source_bytes);
    return 1;
}

static void llrawproc_free_worker_state(llrawprocWorkerState_t * worker)
{
    if (!worker) return;

    free_luts(worker->raw2ev, worker->ev2raw);
    worker->raw2ev = NULL;
    worker->ev2raw = NULL;
    worker->prev_black_level = -1;
    free(worker->focus_pixel_map_copy.pixels);
    memset(&worker->focus_pixel_map_copy, 0, sizeof(worker->focus_pixel_map_copy));
    free(worker->bad_pixel_map_copy.pixels);
    memset(&worker->bad_pixel_map_copy, 0, sizeof(worker->bad_pixel_map_copy));
    worker->focus_pixel_map_version = 0;
    worker->bad_pixel_map_version = 0;
    free(worker->dark_frame_data_copy);
    worker->dark_frame_data_copy = NULL;
    worker->dark_frame_size = 0;
    worker->dark_frame_capacity = 0;
    worker->dark_frame_version = 0;
    memset(&worker->dark_frame_hdr_copy, 0, sizeof(worker->dark_frame_hdr_copy));

    free(worker->chroma_smooth_scratch.buffer);
    worker->chroma_smooth_scratch.buffer = NULL;
    worker->chroma_smooth_scratch.capacity = 0;

    free_pattern_noise_scratch(&worker->pattern_noise_scratch);
    free_vertical_stripes_scratch(&worker->vertical_stripes_scratch);

    free(worker->diso_preview_scratch.data_x);
    free(worker->diso_preview_scratch.data_y);
    free(worker->diso_preview_scratch.data_w);
    free(worker->diso_preview_scratch.output_image);
    for(int i = 0; i < 4; i++) hist_destroy(worker->diso_preview_scratch.histograms[i]);
    memset(&worker->diso_preview_scratch, 0, sizeof(worker->diso_preview_scratch));

    free_dualiso_full20bit_scratch(&worker->diso_full20bit_scratch);
    memset(&worker->diso_full20bit_scratch, 0, sizeof(worker->diso_full20bit_scratch));

    free(worker->dual_iso_failure_backup);
    worker->dual_iso_failure_backup = NULL;
    worker->dual_iso_failure_backup_capacity_bytes = 0;

    free(worker->reduced_iso_notch_scratch);
    worker->reduced_iso_notch_scratch = NULL;
    worker->reduced_iso_notch_scratch_capacity = 0;

    worker->dng_bit_depth = 0;
    worker->dng_black_level = 0;
    worker->dng_white_level = 0;
}

void llrpInitWorkerState(llrawprocWorkerState_t * worker)
{
    if (!worker) return;

    memset(worker, 0, sizeof(*worker));
    worker->prev_black_level = -1;
}

void llrpFreeWorkerState(llrawprocWorkerState_t * worker)
{
    if (!worker) return;

    llrawproc_free_worker_state(worker);
    llrpInitWorkerState(worker);
}

static uint32_t llrawproc_next_version(uint32_t current_version)
{
    current_version++;
    return current_version ? current_version : 1u;
}

static void llrawproc_bump_focus_map_version(llrawprocObject_t * shared)
{
    if (!shared) return;
    shared->focus_pixel_map_version = llrawproc_next_version(shared->focus_pixel_map_version);
}

static void llrawproc_bump_bad_map_version(llrawprocObject_t * shared)
{
    if (!shared) return;
    shared->bad_pixel_map_version = llrawproc_next_version(shared->bad_pixel_map_version);
}

static const pixel_map * llrawproc_worker_get_focus_map_copy(llrawprocWorkerState_t * worker,
                                                             const llrawprocObject_t * shared)
{
    if (!worker || !shared || shared->fpm_status != 2)
    {
        return NULL;
    }

    if (worker->focus_pixel_map_version != shared->focus_pixel_map_version)
    {
        if (!llrawproc_worker_copy_pixel_map(&worker->focus_pixel_map_copy, &shared->focus_pixel_map))
        {
            return NULL;
        }
        worker->focus_pixel_map_version = shared->focus_pixel_map_version;
    }

    return &worker->focus_pixel_map_copy;
}

static const pixel_map * llrawproc_worker_get_bad_map_copy(llrawprocWorkerState_t * worker,
                                                           const llrawprocObject_t * shared)
{
    if (!worker || !shared || shared->bpm_status != 2)
    {
        return NULL;
    }

    if (worker->bad_pixel_map_version != shared->bad_pixel_map_version)
    {
        if (!llrawproc_worker_copy_pixel_map(&worker->bad_pixel_map_copy, &shared->bad_pixel_map))
        {
            return NULL;
        }
        worker->bad_pixel_map_version = shared->bad_pixel_map_version;
    }

    return &worker->bad_pixel_map_copy;
}

static int llrawproc_worker_sync_dark_frame_copy(llrawprocWorkerState_t * worker,
                                                 const llrawprocObject_t * shared)
{
    if (!worker || !shared)
    {
        return 0;
    }

    if (worker->dark_frame_version == shared->dark_frame_version)
    {
        return 1;
    }

    if (!shared->dark_frame_data || shared->dark_frame_size == 0)
    {
        worker->dark_frame_size = 0;
        memset(&worker->dark_frame_hdr_copy, 0, sizeof(worker->dark_frame_hdr_copy));
        worker->dark_frame_version = shared->dark_frame_version;
        return 1;
    }

    if (!llrawproc_worker_ensure_u16_copy(&worker->dark_frame_data_copy,
                                          &worker->dark_frame_capacity,
                                          shared->dark_frame_data,
                                          shared->dark_frame_size))
    {
        return 0;
    }

    worker->dark_frame_size = shared->dark_frame_size;
    worker->dark_frame_hdr_copy = shared->dark_frame_hdr;
    worker->dark_frame_version = shared->dark_frame_version;
    g_llrawproc_debug_dark_frame_copy_count++;
    return 1;
}

static void llrawproc_worker_reset_dng_bw_levels(llrawprocWorkerState_t * worker,
                                                 const struct raw_info * raw_info)
{
    if (!worker || !raw_info) return;

    worker->dng_bit_depth = raw_info->bits_per_pixel;
    worker->dng_black_level = raw_info->black_level;
    worker->dng_white_level = raw_info->white_level;
}

static llrawproc_runtime_state_t llrawproc_capture_worker_runtime_state(const llrawprocWorkerState_t * worker)
{
    llrawproc_runtime_state_t state = { 0 };
    if (!worker) return state;

    state.diso_pattern = worker->diso_pattern;
    state.diso_auto_correction = worker->diso_auto_correction;
    state.diso_ev_correction = worker->diso_ev_correction;
    state.diso_black_delta = worker->diso_black_delta;
    state.dng_bit_depth = worker->dng_bit_depth;
    state.dng_black_level = worker->dng_black_level;
    state.dng_white_level = worker->dng_white_level;
    return state;
}

/* The levels this thread's last completed run left its frame at: what a live run publishes and a display render
 * syncs the processing object to, recorded for isolated runs too (they never publish). */
static void llrawproc_note_output_levels(const mlvObject_t * video, const llrawproc_runtime_state_t * state)
{
    g_llrawproc_last_output_levels_video = video;
    g_llrawproc_last_output_bit_depth = state->dng_bit_depth;
    g_llrawproc_last_output_black_level = state->dng_black_level;
    g_llrawproc_last_output_white_level = state->dng_white_level;
}

int llrpDarkFrameAppliedForCurrentThread(const mlvObject_t * video)
{
    return video && g_llrawproc_subtracted_video == video;
}

void llrpResetLastOutputLevelsForCurrentThread(void)
{
    g_llrawproc_subtracted_video = NULL;
    g_llrawproc_last_output_levels_video = NULL;
}

int llrpLastOutputLevelsForCurrentThread(const mlvObject_t * video, int * bit_depth, int * black_level, int * white_level)
{
    if (!video || g_llrawproc_last_output_levels_video != video) return 0;
    if (bit_depth) *bit_depth = g_llrawproc_last_output_bit_depth;
    if (black_level) *black_level = g_llrawproc_last_output_black_level;
    if (white_level) *white_level = g_llrawproc_last_output_white_level;
    return 1;
}

/* HFR-NATIVE-M16-1457-RECON-LUT-KEEP-1: the runtime levels only. The worker's
 * raw2ev/ev2raw LUTs are left alone: they are a pure function of the black level
 * they were built for (get_raw2ev/get_ev2raw read nothing else but the
 * compile-time EV_RESOLUTION), which prev_black_level records and
 * llrawproc_worker_ensure_luts compares, and no step writes into them. */
static void llrawproc_restore_worker_runtime_levels(
    llrawprocWorkerState_t * worker,
    const llrawproc_runtime_state_t * state)
{
    if (!worker || !state) return;

    worker->diso_pattern = state->diso_pattern;
    worker->diso_auto_correction = state->diso_auto_correction;
    worker->diso_ev_correction = state->diso_ev_correction;
    worker->diso_black_delta = state->diso_black_delta;
    worker->dng_bit_depth = state->dng_bit_depth;
    worker->dng_black_level = state->dng_black_level;
    worker->dng_white_level = state->dng_white_level;
}

/* The failure-path restore: the levels, and the LUTs invalidated. */
static void llrawproc_restore_worker_runtime_state(
    llrawprocWorkerState_t * worker,
    const llrawproc_runtime_state_t * state)
{
    if (!worker || !state) return;

    llrawproc_restore_worker_runtime_levels(worker, state);
    worker->prev_black_level = -1;
}

/* CPU-DUALISO-REDUCED-ISO-NOTCH-1: process-wide counters of the reduced ISO notch on
 * the CPU reduced route (notched frames and their summed notch time in microseconds),
 * for the play-stop summary. */
static uint64_t g_llrawproc_reduced_iso_notch_frames = 0;
static uint64_t g_llrawproc_reduced_iso_notch_micros = 0;
static int g_llrawproc_reduced_iso_notch_scratch_fail_for_testing = 0;

uint64_t mlvDualIsoReducedIsoNotchFrames(void)
{
    return __atomic_load_n(&g_llrawproc_reduced_iso_notch_frames, __ATOMIC_RELAXED);
}

uint64_t mlvDualIsoReducedIsoNotchMicros(void)
{
    return __atomic_load_n(&g_llrawproc_reduced_iso_notch_micros, __ATOMIC_RELAXED);
}

void llrpFailReducedIsoNotchScratchForTesting(int fail)
{
    g_llrawproc_reduced_iso_notch_scratch_fail_for_testing = fail ? 1 : 0;
}

/* The reduced ISO notch on a reduced recon, through the worker's scratch, then
 * copied back. Returns 0 when the scratch cannot be grown (buffer untouched). */
static int llrawproc_worker_reduced_iso_notch(llrawprocWorkerState_t * worker,
                                              uint16_t * buffer,
                                              int width,
                                              int height)
{
    const size_t samples = (size_t)width * (size_t)height;
    if (g_llrawproc_reduced_iso_notch_scratch_fail_for_testing) return 0;
    if (worker->reduced_iso_notch_scratch_capacity < samples)
    {
        uint16_t * resized = (uint16_t *)realloc(worker->reduced_iso_notch_scratch,
                                                 samples * sizeof(uint16_t));
        if (!resized) return 0;
        worker->reduced_iso_notch_scratch = resized;
        worker->reduced_iso_notch_scratch_capacity = samples;
    }
    dualiso_reduced_iso_period_notch16(worker->reduced_iso_notch_scratch, buffer, width, height);
    memcpy(buffer, worker->reduced_iso_notch_scratch, samples * sizeof(uint16_t));
    return 1;
}

static uint16_t * llrawproc_worker_capture_dual_iso_failure_backup(
    llrawprocWorkerState_t * worker,
    const uint16_t * source,
    size_t source_bytes)
{
    if (!worker || !source || source_bytes == 0)
    {
        return NULL;
    }

    if (worker->dual_iso_failure_backup_capacity_bytes < source_bytes)
    {
        uint16_t * resized = (uint16_t *)realloc(worker->dual_iso_failure_backup,
                                                 source_bytes);
        if (!resized)
        {
            return NULL;
        }
        worker->dual_iso_failure_backup = resized;
        worker->dual_iso_failure_backup_capacity_bytes = source_bytes;
    }

    memcpy(worker->dual_iso_failure_backup, source, source_bytes);
    return worker->dual_iso_failure_backup;
}

static llrawproc_runtime_state_t llrawproc_capture_shared_runtime_state(const llrawprocObject_t * shared)
{
    llrawproc_runtime_state_t state = { 0 };
    if (!shared) return state;

    state.diso_pattern = shared->diso_pattern;
    state.diso_auto_correction = shared->diso_auto_correction;
    state.diso_ev_correction = shared->diso_ev_correction;
    state.diso_black_delta = shared->diso_black_delta;
    state.dng_bit_depth = shared->dng_bit_depth;
    state.dng_black_level = shared->dng_black_level;
    state.dng_white_level = shared->dng_white_level;
    return state;
}

static int llrawproc_runtime_state_equal(const llrawproc_runtime_state_t * lhs,
                                         const llrawproc_runtime_state_t * rhs,
                                         int compare_auto_correction)
{
    if (!lhs || !rhs) return 0;

    if (lhs->diso_pattern != rhs->diso_pattern) return 0;
    if (compare_auto_correction && lhs->diso_auto_correction != rhs->diso_auto_correction) return 0;
    if (lhs->diso_ev_correction != rhs->diso_ev_correction) return 0;
    if (lhs->diso_black_delta != rhs->diso_black_delta) return 0;
    if (lhs->dng_bit_depth != rhs->dng_bit_depth) return 0;
    if (lhs->dng_black_level != rhs->dng_black_level) return 0;
    if (lhs->dng_white_level != rhs->dng_white_level) return 0;
    return 1;
}

int llrpGetSharedRuntimeState(mlvObject_t * video, llrawproc_runtime_state_t * out)
{
    if (!video || !video->llrawproc || !out) return 0;
    pthread_mutex_lock(&video->llrawproc_mutex);
    *out = llrawproc_capture_shared_runtime_state(video->llrawproc);
    pthread_mutex_unlock(&video->llrawproc_mutex);
    return 1;
}

int llrpSharedRuntimeStateEqual(const llrawproc_runtime_state_t * lhs, const llrawproc_runtime_state_t * rhs)
{
    return llrawproc_runtime_state_equal(lhs, rhs, 1);
}

static void llrawproc_worker_ensure_luts(llrawprocWorkerState_t * worker, int32_t black_level)
{
    if (!worker) return;

    if (worker->prev_black_level == black_level && worker->raw2ev && worker->ev2raw)
    {
        return;
    }

    const double rebuild_start = mlv_stage_timing_now();
    free_luts(worker->raw2ev, worker->ev2raw);
    worker->raw2ev = get_raw2ev(black_level);
    worker->ev2raw = get_ev2raw(black_level);
    worker->prev_black_level = black_level;
    g_llrawproc_last_residual.lut_rebuild_ms += (mlv_stage_timing_now() - rebuild_start) * 1000.0;
    g_llrawproc_last_residual.lut_rebuilds++;
}

static llrawprocWorkerState_t * llrawproc_acquire_worker_state(mlvObject_t * video)
{
    if (!video) return NULL;

    pthread_t thread_id = pthread_self();
    llrawprocWorkerState_t * slot = NULL;

    pthread_mutex_lock(&video->llrawproc_worker_mutex);

    if (!video->llrawproc_workers)
    {
        const uint32_t initial_capacity = (uint32_t)MAX(video->cpu_cores + 4, 16);
        video->llrawproc_workers = calloc(initial_capacity, sizeof(llrawprocWorkerState_t));
        if (video->llrawproc_workers)
        {
            video->llrawproc_worker_capacity = initial_capacity;
        }
    }

    for (uint32_t i = 0; i < video->llrawproc_worker_capacity; ++i)
    {
        if (video->llrawproc_workers[i].in_use
         && pthread_equal(video->llrawproc_workers[i].thread_id, thread_id))
        {
            slot = &video->llrawproc_workers[i];
            break;
        }
    }

    if (!slot)
    {
        for (uint32_t i = 0; i < video->llrawproc_worker_capacity; ++i)
        {
            if (!video->llrawproc_workers[i].in_use)
            {
                slot = &video->llrawproc_workers[i];
                memset(slot, 0, sizeof(*slot));
                slot->in_use = 1;
                slot->thread_id = thread_id;
                slot->prev_black_level = -1;
                break;
            }
        }
    }

    if (!slot)
    {
#ifndef STDOUT_SILENT
        fprintf(stderr, "llrawproc: worker pool exhausted, using stack scratch for this call.\n");
#endif
    }

    pthread_mutex_unlock(&video->llrawproc_worker_mutex);
    return slot;
}

/* Called with llrawproc_mutex held: diso_pattern was just measured, but on no numbered frame. */
static void llrawproc_diso_phase_stop_locked(llrawprocObject_t * shared)
{
    shared->diso_phase_unseen_serial = ++shared->diso_phase.last_serial;
    shared->diso_phase_changes++;
}

/* 1 when the newest vote of that source is newer than the last pattern the law has not seen. */
static int llrawproc_diso_phase_saw_later(const llrawprocObject_t * shared, int source)
{
    const int count = shared->diso_phase.count[source];
    return count > 0 && shared->diso_phase.votes[source][count - 1].serial > shared->diso_phase_unseen_serial;
}

static void llrawproc_publish_worker_results(mlvObject_t * video,
                                             const llrawproc_runtime_state_t * runtime_state,
                                             int publish_auto_correction)
{
    if (!video || !video->llrawproc || !runtime_state) return;

    video->llrawproc->diso_pattern = runtime_state->diso_pattern;
    if (publish_auto_correction)
    {
        video->llrawproc->diso_auto_correction = runtime_state->diso_auto_correction;
    }
    video->llrawproc->diso_ev_correction = runtime_state->diso_ev_correction;
    video->llrawproc->diso_black_delta = runtime_state->diso_black_delta;
    video->llrawproc->dng_bit_depth = runtime_state->dng_bit_depth;
    video->llrawproc->dng_black_level = runtime_state->dng_black_level;
    video->llrawproc->dng_white_level = runtime_state->dng_white_level;
    g_llrawproc_debug_runtime_publish_count++;
}

/* A numbered frame that was marked bad since its run started counts as a held picture from then on. */
static void llrawproc_diso_phase_recheck(mlvObject_t * video, dualiso_full20bit_scratch_t * scratch)
{
    if (!g_llrawproc_dng_export_active && mlvFrameIsKnownBad(video, mlv_pipeline_capture_get_current_frame())) scratch->phase_held = 1;
}

/* DUALISO-DIM-STRETCH-FROZEN-ROW-PHASE-1. scratch->phase_read, called by the resolver with no lock held. A reduced frame reads
 * its own votes first; the shrink keeps the row pattern index, so the full ones are a valid fallback. */
static void llrawproc_diso_phase_read(dualiso_full20bit_scratch_t * scratch, int again)
{
    mlvObject_t * video = scratch->phase_clip;
    const llrawprocObject_t * shared = video->llrawproc;
    pthread_mutex_lock(&video->llrawproc_mutex);
    llrawproc_diso_phase_recheck(video, scratch);
    if (!again || scratch->phase_held || shared->diso_phase_changes != scratch->phase_changes) scratch->phase_hint = 0;
    scratch->phase_changes = shared->diso_phase_changes;
    scratch->phase_moves = !scratch->phase_held && dualiso_phase_clip_moves(shared->diso_phase_shown);
    const int full_later = llrawproc_diso_phase_saw_later(shared, DUALISO_PHASE_SOURCE_FULL);
    for (int reduced = scratch->phase_reduced; !again && !scratch->phase_held && !scratch->phase_hint && reduced >= 0; reduced--)
    {
        if (!full_later && !(reduced && llrawproc_diso_phase_saw_later(shared, DUALISO_PHASE_SOURCE_REDUCED))) continue;
        scratch->phase_hint = dualiso_phase_model_ask(&shared->diso_phase, reduced ? DUALISO_PHASE_SOURCE_REDUCED : DUALISO_PHASE_SOURCE_FULL,
            scratch->phase_camera_frame, shared->diso_phase_shown, shared->diso_phase_measured, shared->diso_phase_measured_first,
            shared->diso_phase_measured_count);
    }
    pthread_mutex_unlock(&video->llrawproc_mutex);
}

/* Called with llrawproc_mutex held, on every frame: clears the worker's hint and answer and sets its camera frame number. The
 * number comes from the clip's index of the frame this thread announced (mlv_pipeline_capture_set_current_frame). Without one,
 * and in a DNG folder or an MC RAW clip, whose index holds ordinals that hide a lost frame, a frame neither predicts nor
 * votes. The same holds for a known-bad frame: the clip names the good frame that is held in its place (lock-free lookup), but
 * when frames were marked bad after the decode, that is not the one whose pixels are here. A bad mark is final, so a frame that
 * is not bad now was decoded under its own number. A DNG export decodes the entry itself. */
static void llrawproc_diso_phase_begin_locked(mlvObject_t * video, llrawprocWorkerState_t * worker,
                                              int reduced, int isolated_analysis)
{
    dualiso_full20bit_scratch_t * scratch = &worker->diso_full20bit_scratch;
    llrawprocObject_t * shared = video->llrawproc;
    const uint64_t frame_index = mlv_pipeline_capture_get_current_frame();

    scratch->phase_hint = scratch->phase_answer = scratch->phase_seen = scratch->phase_moves = scratch->phase_held = scratch->phase_has_camera_frame = 0;
    scratch->phase_read = NULL;
    if (isolated_analysis || !video->video_index || frame_index >= video->frames) return;
    if (video->MLVI.videoClass & (MLV_VIDEO_CLASS_FLAG_MCRAW | MLV_VIDEO_CLASS_FLAG_DNGSEQ)) return;

    const int64_t source = g_llrawproc_dng_export_active ? (int64_t)frame_index : mlvResolveDisplayFrame(video, frame_index);
    if (source < 0) return;

    scratch->phase_has_camera_frame = 1;
    scratch->phase_camera_frame = video->video_index[source].frame_number;
    scratch->phase_held = (uint64_t)source != frame_index;
    scratch->phase_serial = ++shared->diso_phase.last_serial;
    scratch->phase_clip = video;
    scratch->phase_reduced = reduced;
    /* The one-time histogram match reads the row pattern and its result is kept for the clip: never from a prediction. */
    if (shared->diso_auto_correction == -2 && (shared->diso_ev_correction == 1.0 || shared->diso_black_delta == -1)) return;
    if (!scratch->phase_held) scratch->phase_read = llrawproc_diso_phase_read;
}

/* The most camera numbers a clip may span. A clip that spans more has a damaged number in its index. */
#define LLRAWPROC_DISO_PHASE_NUMBERS_MAX ((uint64_t)1 << 24)

/* The entries of diso_phase_measured, from the smallest camera number of the clip to its largest. Tried once per clip. */
static void llrawproc_diso_phase_measured_init(const mlvObject_t * video)
{
    llrawprocObject_t * shared = video->llrawproc;
    uint32_t first = UINT32_MAX, last = 0;
    shared->diso_phase_measured_tried = 1;
    for (uint64_t i = 0; i < video->frames; i++)
    {
        const uint32_t number = video->video_index[i].frame_number;
        if (number < first) first = number;
        if (number > last) last = number;
    }
    const uint64_t numbers = video->frames ? (uint64_t)last - first + 1 : 0;
    if (numbers == 0 || numbers > LLRAWPROC_DISO_PHASE_NUMBERS_MAX) return;
    shared->diso_phase_measured = calloc((size_t)numbers, sizeof(uint16_t));
    shared->diso_phase_measured_first = first;
    shared->diso_phase_measured_count = shared->diso_phase_measured ? numbers : 0;
}

/* Called with llrawproc_mutex held: this run saw that pattern on its numbered frame. A pair that is new to this source is a vote or
 * else a sight; a known vote can only become older, and what changes nothing is no news. A held picture can only end trust: near its
 * number, which can be the wrong one, no law is used any more (all four patterns count as seen there). */
static void llrawproc_diso_phase_saw_locked(llrawprocObject_t * shared, const dualiso_full20bit_scratch_t * scratch,
                                            int reduced, int pattern_index, int vote)
{
    const uint64_t place = (uint64_t)scratch->phase_camera_frame - shared->diso_phase_measured_first;
    if (place >= shared->diso_phase_measured_count) return;
    uint16_t * const measured = &shared->diso_phase_measured[place];
    const uint64_t shown = (uint64_t)scratch->phase_camera_frame + 1;
    const int pair = 1 << (pattern_index + (reduced ? 4 : 0)), bit = vote ? pair : pair << 8;
    const int known = (*measured & (pair | bit)) != 0;
    const int replay = (*measured & bit) && shared->diso_phase_shown[pattern_index] == shown;
    int news = 0;
    for (int source = 0; !replay && source < 2; source++)  /* does it take trust away? */
        if (dualiso_phase_model_allowed(&shared->diso_phase, source, scratch->phase_camera_frame) & ~(1 << pattern_index)) news = 1;
    *measured |= (uint16_t)(scratch->phase_held ? 15 << 8 : bit);
    if (!scratch->phase_held) shared->diso_phase_shown[pattern_index] = shown;
    if (vote) news |= dualiso_phase_model_vote(&shared->diso_phase, reduced ? DUALISO_PHASE_SOURCE_REDUCED : DUALISO_PHASE_SOURCE_FULL,
                                               scratch->phase_serial, scratch->phase_camera_frame, pattern_index, known);
    else if (!known) dualiso_phase_model_sight(&shared->diso_phase, scratch->phase_serial, scratch->phase_camera_frame, pattern_index);
    if (news) shared->diso_phase_changes++;
}

/* 1 when this run applied the recon on a numbered frame and saw a row pattern on it. */
static int llrawproc_diso_phase_saw(const llrawprocWorkerState_t * worker)
{
    return g_llrawproc_last_dual_iso_outcome == LLRP_DUAL_ISO_OUTCOME_APPLIED
        && worker->diso_full20bit_scratch.phase_has_camera_frame
        && (worker->diso_full20bit_scratch.phase_answer > 0 || worker->diso_full20bit_scratch.phase_seen);
}

/* Called with llrawproc_mutex held, once at the end of a run, before its results are published. pattern_published: the run
 * puts a new pattern into the shared object. A pattern on a held picture always stops the law. */
static void llrawproc_diso_phase_end_locked(mlvObject_t * video, llrawprocWorkerState_t * worker, int reduced, int pattern_published)
{
    dualiso_full20bit_scratch_t * scratch = &worker->diso_full20bit_scratch;
    const int saw = llrawproc_diso_phase_saw(worker);
    if (saw) llrawproc_diso_phase_recheck(video, scratch);
    if (saw && !video->llrawproc->diso_phase_measured_tried) llrawproc_diso_phase_measured_init(video);
    for (int i = 0; saw && i < 4; i++)
        if (scratch->phase_answer == i + 1) llrawproc_diso_phase_saw_locked(video->llrawproc, scratch, reduced, i, !scratch->phase_held);
        else if (scratch->phase_seen & (1 << i)) llrawproc_diso_phase_saw_locked(video->llrawproc, scratch, reduced, i, 0);
    if (saw ? scratch->phase_held || (pattern_published && !scratch->phase_answer) : pattern_published) llrawproc_diso_phase_stop_locked(video->llrawproc);
}

/* Points the worker at a private copy of the shared object: every scalar copied, the two pixel maps deep-copied into the
 * shadow's own storage. Called with llrawproc_mutex held. Whatever the render then prepares, searches, bumps or claims
 * (pixel maps and their versions, bpm/fpm status, the stripe one-shot) lands in the copy and is never published. */
static llrawprocObject_t * llrawproc_read_only_shadow(llrawprocObject_t * shared)
{
    llrawprocObject_t * shadow = &g_llrawproc_read_only_shadow;
    const pixel_map focus_storage = shadow->focus_pixel_map;
    const pixel_map bad_storage = shadow->bad_pixel_map;
    *shadow = *shared;
    shadow->focus_pixel_map = focus_storage;
    shadow->bad_pixel_map = bad_storage;
    /* An allocation failure leaves that copy empty (count 0): the analysis picture interpolates fewer pixels, and
     * nothing shared is touched either way. */
    (void)llrawproc_worker_copy_pixel_map(&shadow->focus_pixel_map, &shared->focus_pixel_map);
    (void)llrawproc_worker_copy_pixel_map(&shadow->bad_pixel_map, &shared->bad_pixel_map);
    return shadow;
}

static void llrawproc_reset_force_bad_pixel_search(mlvObject_t * video, int bad_pixels)
{
    if (!video || !video->llrawproc || bad_pixels != 2) return;

    const double reset_lock_start = mlv_stage_timing_now();
    pthread_mutex_lock(&video->llrawproc_mutex);
    if (video->llrawproc->bpm_status == 2)
    {
        video->llrawproc->bpm_status = 1;
        video->llrawproc->bad_pixel_map.count = 0;
    }
    pthread_mutex_unlock(&video->llrawproc_mutex);
    g_llrawproc_last_shared_lock_ms += (mlv_stage_timing_now() - reset_lock_start) * 1000.0;
#ifndef STDOUT_SILENT
    printf("Searching bad pixels for every frame\n");
#endif
}

/* this is DNG feature only */
static void deflicker(mlvObject_t * video, uint16_t * raw_image_buff, size_t raw_image_size)
{
    uint16_t black = video->RAWI.raw_info.black_level;
    uint16_t white = (1 << video->RAWI.raw_info.bits_per_pixel) - 1;

    struct histogram * hist = hist_create(white);
    hist_add(hist, raw_image_buff + 1, (uint32_t)((raw_image_size - 1) / 2), 1);
    uint16_t median = hist_median(hist);
    double correction = log2((double) (video->llrawproc->deflicker_target - black) / (median - black));
    video->RAWI.raw_info.exposure_bias[0] = correction * 10000;
    video->RAWI.raw_info.exposure_bias[1] = 10000;
}

static int llrawproc_checked_14bit_frame_extents(int width,
                                                int height,
                                                size_t * pixel_count,
                                                uint32_t * frame_size)
{
    if (!pixel_count || !frame_size || width <= 0 || height <= 0)
    {
        return 0;
    }

    const size_t checked_width = (size_t)width;
    const size_t checked_height = (size_t)height;
    if (checked_width > SIZE_MAX / checked_height)
    {
        return 0;
    }
    const size_t checked_pixels = checked_width * checked_height;
    if (checked_pixels > SIZE_MAX / 14u)
    {
        return 0;
    }
    const size_t checked_frame_size = checked_pixels * 14u / 8u;
    if (checked_frame_size > UINT32_MAX)
    {
        return 0;
    }

    *pixel_count = checked_pixels;
    *frame_size = (uint32_t)checked_frame_size;
    return 1;
}

/* Production-linked arithmetic seam; it performs no allocation or frame
 * access and lets boundary tests exercise otherwise impractical dimensions. */
int llrawprocChecked14BitFrameSizeForTesting(int width,
                                             int height,
                                             uint32_t * frame_size);
int llrawprocChecked14BitFrameSizeForTesting(int width,
                                             int height,
                                             uint32_t * frame_size)
{
    size_t pixel_count = 0;
    return llrawproc_checked_14bit_frame_extents(width,
                                                height,
                                                &pixel_count,
                                                frame_size);
}

/* convert uncompressed 10/12bit raw data to 14bit for subsequent processing */
static int make_14bit(uint16_t * raw_image_buff, size_t raw_image_size, struct raw_info * raw_info)
{
    size_t expected_pixel_count = 0;
    uint32_t frame_size = 0;
    if (!raw_image_buff || !raw_info
        || raw_info->bits_per_pixel <= 0 || raw_info->bits_per_pixel >= 14
        || !llrawproc_checked_14bit_frame_extents(raw_info->width,
                                                  raw_info->height,
                                                  &expected_pixel_count,
                                                  &frame_size)
        || expected_pixel_count > SIZE_MAX / sizeof(uint16_t)
        || expected_pixel_count * sizeof(uint16_t) != raw_image_size)
    {
        return 0;
    }

    const int bits_shift = 14 - raw_info->bits_per_pixel;
    const int level_scale = 1 << bits_shift;
    if (raw_info->black_level < 0 || raw_info->white_level < 0
        || raw_info->black_level > INT_MAX / level_scale
        || raw_info->white_level > INT_MAX / level_scale)
    {
        return 0;
    }

    raw_info->black_level *= level_scale;
    raw_info->white_level *= level_scale;
    raw_info->bits_per_pixel = 14;
    raw_info->frame_size = frame_size;

    #pragma omp parallel for
    for(size_t i = 0; i < expected_pixel_count; ++i)
    {
        raw_image_buff[i] <<= bits_shift;
    }
    return 1;
}

/* undo 14bit conversion to initial bit depth with rounding error minimizing */
static void undo_14bit(uint16_t * raw_image_buff, size_t raw_image_size, uint32_t bpp)
{
    uint32_t pixel_count = raw_image_size / 2;
    int bits_shift = 14 - bpp;
    /* calculate rounding number to be added to the raw value before shifting right to minimize rounding error */
    uint32_t rounding_number = (uint32_t)pow(2, bits_shift - 1);

    #pragma omp parallel for
    for(uint32_t i = 0; i < pixel_count; ++i)
    {
        raw_image_buff[i] = (raw_image_buff[i] + rounding_number) >> bits_shift;
    }
}

/* rescale restricted to imaginary 10-12bit levels of lossless raw data to about real 14bit range */
static int scale_restricted_range(struct raw_info * raw_info,
                                  uint16_t * image_data,
                                  size_t pixel_count,
                                  int low_iso,
                                  int high_iso)
{
    if (!raw_info || !image_data || pixel_count == 0
        || raw_info->width <= 0 || raw_info->height <= 0)
    {
        return 0;
    }

    const size_t width = (size_t)raw_info->width;
    const size_t height = (size_t)raw_info->height;
    if (width > SIZE_MAX / height || width * height != pixel_count
        || raw_info->black_level < 0 || raw_info->black_level > 16383
        || raw_info->white_level < 0 || raw_info->white_level > 16383
        || raw_info->white_level <= raw_info->black_level)
    {
        return 0;
    }

    const int32_t signal_span = raw_info->white_level - raw_info->black_level;
    const double bd_value = ceil(log2((double)signal_span));
    if (!isfinite(bd_value) || bd_value < 0.0 || bd_value > 14.0)
    {
        return 0;
    }
    const int32_t bd = (int32_t)bd_value;

    // Digital gain? Add 1 bit…
    int32_t add_bit = 0;

    if (low_iso != high_iso && high_iso >= 6400)
    {
        add_bit = 1;
    }

    const int32_t actual_shift = bd + add_bit;
    const int32_t scaled_shift = 14 - bd;
    if (actual_shift < 0 || actual_shift > 15
        || scaled_shift < 0 || scaled_shift > 14)
    {
        return 0;
    }

    const uint32_t actual_span = (1u << (uint32_t)actual_shift) - 1u;
    const uint32_t scaled_factor = 1u << (uint32_t)scaled_shift;
    const int64_t actual_white_wide = (int64_t)raw_info->black_level + actual_span;
    const int64_t scaled_white_wide = (int64_t)signal_span * scaled_factor;
    if (actual_white_wide <= raw_info->black_level || actual_white_wide > INT_MAX
        || scaled_white_wide <= raw_info->black_level || scaled_white_wide > 16383)
    {
        return 0;
    }

    const int32_t actual_white_level = (int32_t)actual_white_wide;
    const int32_t scaled_white_level = (int32_t)scaled_white_wide;

    const double scale_ratio =
        (double)(scaled_white_level - raw_info->black_level)
        / (double)(actual_white_level - raw_info->black_level);
    if (!isfinite(scale_ratio) || scale_ratio <= 0.0)
    {
        return 0;
    }

    #pragma omp parallel for
    for (size_t i = 0; i < pixel_count; ++i)
    {
        const double scaled =
            (double)(image_data[i] - raw_info->black_level) * scale_ratio
            + raw_info->black_level;
        image_data[i] = scaled <= 0.0
                      ? 0
                      : scaled >= 16383.0
                      ? 16383
                      : (uint16_t)(scaled + 0.5);
    }
    raw_info->white_level = scaled_white_level;
    return 1;
}

/* Production-linked fail-closed seam for hostile arithmetic tests. */
int llrawprocScaleRestrictedRangeForTesting(struct raw_info * raw_info,
                                            uint16_t * image_data,
                                            size_t pixel_count,
                                            int low_iso,
                                            int high_iso);
int llrawprocScaleRestrictedRangeForTesting(struct raw_info * raw_info,
                                            uint16_t * image_data,
                                            size_t pixel_count,
                                            int low_iso,
                                            int high_iso)
{
    return scale_restricted_range(raw_info,
                                  image_data,
                                  pixel_count,
                                  low_iso,
                                  high_iso);
}

/* initialise low level raw processing struct */
llrawprocObject_t * initLLRawProcObject()
{
    llrawprocObject_t * llrawproc = calloc(1, sizeof(llrawprocObject_t));

    /* set defaults */
    llrawproc->vertical_stripes = 1;
    llrawproc->focus_pixels = 0;
    llrawproc->fpi_method = 0;
    llrawproc->bad_pixels = 1;
    llrawproc->bps_method = 0;
    llrawproc->bpi_method = 0;
    llrawproc->chroma_smooth = 0;
    llrawproc->pattern_noise = 0;
    llrawproc->deflicker_target = 0;
    llrawproc->fpm_status = 0;
    llrawproc->bpm_status = 0;
    llrawproc->compute_stripes = 0;
    llrawproc->dual_iso = 0;
    llrawproc->diso_pattern = 0;
    llrawproc->diso_auto_correction = -1;
    llrawproc->diso_ev_correction = 0;
    llrawproc->diso_black_delta = 0;
    llrawproc->diso_averaging = 0;
    llrawproc->diso_playback_force_mean23 = 0;
    llrawproc->diso_alias_map = 0;
    llrawproc->diso_frblending = 1;
    llrawproc->diso_playback_force_disable_alias_map = 0;
    llrawproc->playback_pre_dualiso_fix_ms = 0.0;
    llrawproc->playback_pre_dualiso_fix_completed = 0;
    llrawproc->dark_frame = 0;

    llrawproc->dark_frame_filename = NULL;
    llrawproc->dark_frame_loaded_filename = NULL;
    llrawproc->dark_frame_loaded_mode = DF_OFF;
    llrawproc->dark_frame_data = NULL;
    llrawproc->dark_frame_size = 0;
    llrawproc->dark_frame_version = 1;

    llrawproc->raw2ev = NULL;
    llrawproc->ev2raw = NULL;

    llrawproc->prev_black_level = -1;

    llrawproc->focus_pixel_map.type = PIX_FOCUS;
    llrawproc->focus_pixel_map.pixels = NULL;
    llrawproc->focus_pixel_map_version = 1;
    llrawproc->bad_pixel_map.type = PIX_BAD;
    llrawproc->bad_pixel_map.pixels = NULL;
    llrawproc->bad_pixel_map_version = 1;

    return llrawproc;
}

void freeLLRawProcObject(mlvObject_t * video)
{
    df_free_filename(video);
    df_free(video);

    if (video->llrawproc_workers)
    {
        for (uint32_t i = 0; i < video->llrawproc_worker_capacity; ++i)
        {
            if (video->llrawproc_workers[i].in_use)
            {
                llrawproc_free_worker_state(&video->llrawproc_workers[i]);
            }
        }
        free(video->llrawproc_workers);
        video->llrawproc_workers = NULL;
        video->llrawproc_worker_capacity = 0;
    }

    free_luts(video->llrawproc->raw2ev, video->llrawproc->ev2raw);
    free(video->llrawproc->chroma_smooth_scratch.buffer);
    free_pattern_noise_scratch(&video->llrawproc->pattern_noise_scratch);
    free(video->llrawproc->diso_preview_scratch.data_x);
    free(video->llrawproc->diso_preview_scratch.data_y);
    free(video->llrawproc->diso_preview_scratch.data_w);
    free(video->llrawproc->diso_preview_scratch.output_image);
    for(int i = 0; i < 4; i++) hist_destroy(video->llrawproc->diso_preview_scratch.histograms[i]);
    free_dualiso_full20bit_scratch(&video->llrawproc->diso_full20bit_scratch);
    free_pixel_maps(&(video->llrawproc->focus_pixel_map), &(video->llrawproc->bad_pixel_map));
    free(video->llrawproc->diso_phase_measured);
    free(video->llrawproc);
}

/* all low level raw processing takes place here */
void applyLLRawProcObjectWorker(mlvObject_t * video,
                                uint16_t * raw_image_buff,
                                size_t raw_image_size,
                                llrawprocWorkerState_t * supplied_worker,
                                int stop_before_dual_iso)
{
    const double apply_start = mlv_stage_timing_now();
    llrawprocObject_t * shared = video ? video->llrawproc : NULL;
    const int isolated_analysis = g_llrawproc_analysis_isolation_enabled;
    const int llrawproc_threads =
        llrawproc_analysis_thread_count(video, isolated_analysis);
    llrawprocWorkerState_t stack_worker;
    llrawprocWorkerState_t * worker = supplied_worker;
    int using_stack_worker = 0;

    llrawproc_gpu_export_reset_last_run_state();
    llrawproc_gpu_export_set_skip_code((!isolated_analysis && llrawproc_gpu_export_enabled())
        ? LLRP_GPU_EXPORT_SKIP_NOT_DUAL_ISO
        : LLRP_GPU_EXPORT_SKIP_DISABLED);
    g_llrawproc_last_shared_lock_ms = 0.0;
    g_llrawproc_last_dualiso_refine_lock_ms = 0.0;
    g_llrawproc_last_publish_lock_ms = 0.0;
    g_llrawproc_last_total_ms = 0.0;
    g_llrawproc_last_dark_frame_ms = 0.0;
    g_llrawproc_subtracted_video = NULL;
    g_llrawproc_last_vertical_stripes_ms = 0.0;
    g_llrawproc_last_focus_pixels_ms = 0.0;
    g_llrawproc_last_bad_pixels_ms = 0.0;
    g_llrawproc_last_pattern_noise_ms = 0.0;
    g_llrawproc_last_pre_dualiso_fix_ms = 0.0;
    g_llrawproc_last_pre_dualiso_fix_completed = 0;
    g_llrawproc_last_dual_iso_ms = 0.0;
    g_llrawproc_last_dual_iso_outcome = LLRP_DUAL_ISO_OUTCOME_NOT_ATTEMPTED;
    g_llrawproc_last_chroma_smooth_ms = 0.0;
    memset(&g_llrawproc_last_residual, 0, sizeof(g_llrawproc_last_residual));
    memset(&g_llrawproc_last_dual_iso_gpu_split, 0, sizeof(g_llrawproc_last_dual_iso_gpu_split));
    llrawproc_reset_dual_iso_full20bit_timing();
    g_llrawproc_run_generation++;
    g_llrawproc_last_preview_histogram_ms = 0.0;
    g_llrawproc_last_preview_regression_ms = 0.0;
    g_llrawproc_last_preview_rowscale_ms = 0.0;
    llrawproc_gpu_playback_reset_last_run_state();
    g_llrawproc_debug_pixel_map_copy_count = 0;
    g_llrawproc_debug_dark_frame_copy_count = 0;
    if (!video || !shared || !shared->fix_raw)
    {
        g_llrawproc_last_total_ms = (mlv_stage_timing_now() - apply_start) * 1000.0;
        return;
    }
    g_llrawproc_debug_run_count++;

    double dark_frame_ms = 0.0;
    double vertical_stripes_ms = 0.0;
    double focus_pixels_ms = 0.0;
    double bad_pixels_ms = 0.0;
    double pattern_noise_ms = 0.0;
    double dual_iso_ms = 0.0;
    double chroma_smooth_ms = 0.0;

    if (worker && !worker->raw2ev && !worker->ev2raw && worker->prev_black_level == 0)
    {
        worker->prev_black_level = -1;
    }
    if (!worker)
    {
        memset(&stack_worker, 0, sizeof(stack_worker));
        stack_worker.prev_black_level = -1;
        worker = llrawproc_acquire_worker_state(video);
        if (!worker)
        {
            worker = &stack_worker;
            using_stack_worker = 1;
        }
    }

    struct raw_info raw_info = video->RAWI.raw_info;
    const int original_bits_per_pixel = video->RAWI.raw_info.bits_per_pixel;
    const int x_res = video->RAWI.xRes;
    const int y_res = video->RAWI.yRes;
    const int camera_id = video->IDNT.cameraModel;
    const int pan_pos_x = video->VIDF.panPosX;
    const int pan_pos_y = video->VIDF.panPosY;
    const int raw_width = video->RAWI.raw_info.width;
    const int raw_height = video->RAWI.raw_info.height;
    const int crop_rec_mode = (llrpDetectFocusDotFixMode(video) == 2) ? 1 : 0;
    const int unified_mode = (video->MLVI.videoClass & MLV_VIDEO_CLASS_FLAG_LJ92) ? 5 : 0;

    int focus_pixels = 0;
    int fpi_method = 0;
    int bad_pixels = 0;
    int bps_method = 0;
    int bpi_method = 0;
    int chroma_smooth_mode = 0;
    int pattern_noise_mode = 0;
    int diso_validity = 0;
    int dual_iso_mode = 0;
    int diso1 = 0;
    int diso2 = 0;
    int diso_averaging = 0;
    int diso_alias_map = 0;
    int diso_frblending = 0;
    int dark_frame_mode = 0;
    int vertical_stripes_mode = 0;
    int worker_diso_pattern = 0;
    int worker_diso_auto_correction = 0;
    double worker_diso_ev_correction = 0.0;
    int worker_diso_black_delta = 0;
    int apply_dark_frame_outside_lock = 0;
    const uint16_t * dark_frame_data_for_subtraction = NULL;
    uint32_t dark_frame_size_for_subtraction = 0;
    uint32_t dark_frame_black_level = 0;
    const pixel_map * focus_map_for_interpolation = NULL;
    const pixel_map * bad_map_for_interpolation = NULL;
    int focus_status_snapshot = 0;
    int bad_status_snapshot = 0;
    int focus_interpolate_outside_lock = 0;
    int bad_interpolate_outside_lock = 0;
    int bad_force_reset_after_interpolation = 0;
    int apply_vertical_stripes_outside_lock = 0;
    stripes_correction stripe_correction_snapshot = { 0 };
    int compute_vertical_stripes_outside_lock = 0;
    int claimed_vertical_stripes_request = 0;
    int vertical_stripes_compute_succeeded = 0;

    if (original_bits_per_pixel < 14)
    {
        if (!make_14bit(raw_image_buff, raw_image_size, &raw_info))
        {
            if (using_stack_worker) llrawproc_free_worker_state(worker);
            return;
        }
    }

    llrawproc_worker_reset_dng_bw_levels(worker, &raw_info);
    llrawproc_worker_ensure_luts(worker, raw_info.black_level);

    double shared_lock_start = mlv_stage_timing_now();
    pthread_mutex_lock(&video->llrawproc_mutex);

    if (!shared->fix_raw)
    {
        pthread_mutex_unlock(&video->llrawproc_mutex);
        g_llrawproc_last_shared_lock_ms = (mlv_stage_timing_now() - shared_lock_start) * 1000.0;
        g_llrawproc_last_total_ms = (mlv_stage_timing_now() - apply_start) * 1000.0;
        if (using_stack_worker) llrawproc_free_worker_state(worker);
        return;
    }

    /* Read-only isolated analysis: run df_init() and sync the worker's dark-frame copy from the real object BEFORE
     * snapshotting the thread-private shadow, so a pending dark-frame reload can never leave the shadow pointing at a
     * freed buffer. Map versions are zeroed (0 is never a shared version) so the worker copies the shadow's maps; the
     * isolated entry points pass a private worker they free afterwards.
     */
    const int shared_read_only = isolated_analysis && g_llrawproc_analysis_shared_read_only;
    if (shared_read_only)
    {
        worker->focus_pixel_map_version = 0;
        worker->bad_pixel_map_version = 0;
    }

    if (!df_init(video))
    {
        const double dark_frame_start = mlv_stage_timing_now();
        if (llrawproc_worker_sync_dark_frame_copy(worker, shared)
         && worker->dark_frame_data_copy
         && worker->dark_frame_size == raw_image_size)
        {
            apply_dark_frame_outside_lock = 1;
            dark_frame_data_for_subtraction = worker->dark_frame_data_copy;
            dark_frame_size_for_subtraction = worker->dark_frame_size;
            dark_frame_black_level = worker->dark_frame_hdr_copy.black_level;
        }
        else
        {
#ifndef STDOUT_SILENT
            printf("Subtracting Dark Frame... ");
#endif
            df_subtract(video, raw_image_buff, raw_image_size);
            if (shared->dark_frame_data && shared->dark_frame_size == raw_image_size)
                g_llrawproc_subtracted_video = video;
#ifndef STDOUT_SILENT
            printf("Done\n\n");
#endif
        }
        dark_frame_ms += (mlv_stage_timing_now() - dark_frame_start) * 1000.0;
    }
    if (shared_read_only) shared = llrawproc_read_only_shadow(shared);
    focus_pixels = shared->focus_pixels;
    fpi_method = shared->fpi_method;
    bad_pixels = shared->bad_pixels;
    bps_method = shared->bps_method;
    bpi_method = shared->bpi_method;
    chroma_smooth_mode =
        llrawproc_analysis_chroma_smooth_method(shared->chroma_smooth,
                                                isolated_analysis);
    pattern_noise_mode = shared->pattern_noise;
    diso_validity = shared->diso_validity;
    dual_iso_mode = shared->dual_iso;
    diso1 = shared->diso1;
    diso2 = shared->diso2;
    diso_averaging = shared->diso_averaging;
    /* Playback-only fast-path override: when set by the GUI playback policy
     * (platform/qt/DualIsoPlaybackPolicy.h), force HQ recon (dual_iso == 1)
     * to use mean23 instead of AMaZE. mean23 is also a matched-pair recon,
     * so the cast still closes; AMaZE costs ~150-200 ms p95 on 5K dual ISO,
     * mean23 costs ~30-50 ms. The receipt's authored diso_averaging is
     * preserved (the override only reads the flag here, never writes the
     * shared field) so paused/scrubbing/export keep AMaZE.
     *
     * Cache invalidation: diso_playback_force_mean23 is hashed by
     * mlv_hash_llrawproc_state, so the processed-frame cache slot signature
     * differs between playback-active (override=1) and paused (override=0)
     * — the same frame index produces two cache slots, and switching from
     * playback to paused presents the AMaZE pixels not the mean23 ones. */
    if (!isolated_analysis
        && shared->diso_playback_force_mean23 != 0
        && !dualiso_playback_mean23_override_disabled_via_env())
    {
        diso_averaging = 1; /* DISOI_MEAN23 */
    }
    diso_alias_map = shared->diso_alias_map;
    diso_frblending = shared->diso_frblending;
    /* Phase E5 playback-only fast-path override: at scale >= 4 the GUI
     * policy disables alias_map suppression because the 4x4 downsample is
     * itself an anti-aliasing operation. That stage costs ~4-9 ms/frame on
     * 5K dual-ISO clips. Receipt-authored values are not modified, so
     * paused/scrubbing/export keep diso_alias_map untouched. Cache
     * invalidation: the override field is hashed by
     * mlv_hash_llrawproc_state, so playback-active and paused produce
     * different cache slot signatures for the same frame index. */
    if (!isolated_analysis
        && !dualiso_playback_alias_map_downgrade_disabled_via_env())
    {
        if (shared->diso_playback_force_disable_alias_map != 0)
        {
            diso_alias_map = 0;
        }
    }
    worker_diso_pattern = shared->diso_pattern;
    worker_diso_auto_correction = shared->diso_auto_correction;
    worker_diso_ev_correction = shared->diso_ev_correction;
    worker_diso_black_delta = shared->diso_black_delta;
    worker->seeded_runtime_state = llrawproc_capture_shared_runtime_state(shared);
    if (isolated_analysis)
    {
        const llrawproc_runtime_state_t analysis_seed = llrawproc_analysis_seed(shared);
        worker_diso_pattern = analysis_seed.diso_pattern;
        worker_diso_auto_correction = analysis_seed.diso_auto_correction;
        worker_diso_ev_correction = analysis_seed.diso_ev_correction;
        worker_diso_black_delta = analysis_seed.diso_black_delta;
        worker->seeded_runtime_state = analysis_seed;
    }
    llrawproc_diso_phase_begin_locked(video, worker, 0, isolated_analysis);
    dark_frame_mode = shared->dark_frame;
    vertical_stripes_mode = shared->vertical_stripes;

    /* LOOK-ASSIST-DUALISO-VSTRIPES-1: no vertical-stripe fix on a dual-ISO frame. The detector (stripes.c) rates the
     * RG row's columns against a green of the next row; with the ISO fields interleaved in row pairs that row can be the
     * other field, so the odd-column coefficients measure the field gap (clamped near 2^+-1) and the apply pass scales
     * Gr and B by about 1 EV, mostly in the bright field. Pattern noise is skipped the same way below. */
    if (diso_validity) vertical_stripes_mode = 0;
    if (vertical_stripes_mode)
    {
        stripe_correction_snapshot = shared->stripe_corrections;
        compute_vertical_stripes_outside_lock = (shared->compute_stripes || vertical_stripes_mode == 2);
        if (shared->compute_stripes)
        {
            /* Claim the queued recompute before unlock so only one worker
               solves/publishes a one-shot request. Forced mode still
               recomputes every frame via vertical_stripes_mode == 2. */
            claimed_vertical_stripes_request = 1;
            shared->compute_stripes = 0;
        }
        if (!compute_vertical_stripes_outside_lock)
        {
            apply_vertical_stripes_outside_lock = stripe_correction_snapshot.correction_needed;
        }
    }

    if (compute_vertical_stripes_outside_lock)
    {
        pthread_mutex_unlock(&video->llrawproc_mutex);
        g_llrawproc_last_shared_lock_ms = (mlv_stage_timing_now() - shared_lock_start) * 1000.0;

        const double vertical_stripes_start = mlv_stage_timing_now();
        vertical_stripes_compute_succeeded = compute_vertical_stripes_correction_only(&stripe_correction_snapshot,
                                                                                      raw_image_buff,
                                                                                      raw_info.black_level,
                                                                                      raw_info.white_level,
                                                                                      raw_info.frame_size,
                                                                                      x_res,
                                                                                      y_res,
                                                                                      vertical_stripes_mode,
                                                                                      &worker->vertical_stripes_scratch);
        vertical_stripes_ms += (mlv_stage_timing_now() - vertical_stripes_start) * 1000.0;

        const double stripes_publish_lock_start = mlv_stage_timing_now();
        pthread_mutex_lock(&video->llrawproc_mutex);
        if (vertical_stripes_compute_succeeded)
        {
            shared->stripe_corrections = stripe_correction_snapshot;
        }
        else if (claimed_vertical_stripes_request)
        {
            shared->compute_stripes = 1;
        }
        const double stripes_publish_lock_end = mlv_stage_timing_now();
        g_llrawproc_last_shared_lock_ms += (stripes_publish_lock_end - stripes_publish_lock_start) * 1000.0;
        shared_lock_start = stripes_publish_lock_end;
        stripe_correction_snapshot = shared->stripe_corrections;
        apply_vertical_stripes_outside_lock = stripe_correction_snapshot.correction_needed;
    }

    if (focus_pixels)
    {
        const double focus_pixels_start = mlv_stage_timing_now();
        if (shared->fpm_status < 2)
        {
            int crop_rec = crop_rec_mode ? 1 : (focus_pixels == 2);
            prepare_focus_pixel_map(&shared->focus_pixel_map,
                                    &shared->fpm_status,
                                    camera_id,
                                    raw_width,
                                    raw_height,
                                    crop_rec,
                                    unified_mode);
            llrawproc_bump_focus_map_version(shared);
        }
        focus_status_snapshot = shared->fpm_status;
        if (focus_status_snapshot == 2)
        {
            focus_map_for_interpolation = llrawproc_worker_get_focus_map_copy(worker, shared);
            focus_interpolate_outside_lock = (focus_map_for_interpolation != NULL);
        }
        else focus_interpolate_outside_lock = 0;
        focus_pixels_ms += (mlv_stage_timing_now() - focus_pixels_start) * 1000.0;
    }

    if (bad_pixels)
    {
        const double bad_pixels_start = mlv_stage_timing_now();
        if (shared->bpm_status < 2 || (shared->bpm_status == 2 && bad_pixels == 2))
        {
            bad_force_reset_after_interpolation = prepare_bad_pixel_map(&shared->bad_pixel_map,
                                                                        &shared->bpm_status,
                                                                        raw_image_buff,
                                                                        camera_id,
                                                                        x_res,
                                                                        y_res,
                                                                        pan_pos_x,
                                                                        pan_pos_y,
                                                                        raw_width,
                                                                        raw_height,
                                                                        raw_info.black_level,
                                                                        bad_pixels,
                                                                        bps_method,
                                                                        worker->raw2ev);
            llrawproc_bump_bad_map_version(shared);
        }
        bad_status_snapshot = shared->bpm_status;
        if (bad_status_snapshot == 2)
        {
            bad_map_for_interpolation = llrawproc_worker_get_bad_map_copy(worker, shared);
            bad_interpolate_outside_lock = (bad_map_for_interpolation != NULL);
        }
        else bad_interpolate_outside_lock = 0;
        bad_pixels_ms += (mlv_stage_timing_now() - bad_pixels_start) * 1000.0;
    }

    pthread_mutex_unlock(&video->llrawproc_mutex);
    g_llrawproc_last_shared_lock_ms += (mlv_stage_timing_now() - shared_lock_start) * 1000.0;

    worker->diso_pattern = worker_diso_pattern;
    worker->diso_auto_correction = worker_diso_auto_correction;
    worker->diso_ev_correction = worker_diso_ev_correction;
    worker->diso_black_delta = worker_diso_black_delta;

    if (apply_dark_frame_outside_lock)
    {
        const double dark_frame_start = mlv_stage_timing_now();
        df_subtract_snapshot(dark_frame_data_for_subtraction,
                             dark_frame_size_for_subtraction,
                             dark_frame_black_level,
                             raw_info.bits_per_pixel,
                             raw_image_buff,
                             raw_image_size);
        g_llrawproc_subtracted_video = video;
        dark_frame_ms += (mlv_stage_timing_now() - dark_frame_start) * 1000.0;
    }

    if (apply_vertical_stripes_outside_lock)
    {
        const double vertical_stripes_start = mlv_stage_timing_now();
        apply_vertical_stripes_correction_only(&stripe_correction_snapshot,
                                               raw_image_buff,
                                               raw_info.black_level,
                                               raw_info.white_level,
                                               x_res,
                                               y_res);
        vertical_stripes_ms += (mlv_stage_timing_now() - vertical_stripes_start) * 1000.0;
    }

    if (focus_pixels && focus_interpolate_outside_lock && focus_status_snapshot == 2 && focus_map_for_interpolation)
    {
        const double focus_pixels_start = mlv_stage_timing_now();
        interpolate_focus_pixel_map(focus_map_for_interpolation,
                                    raw_image_buff,
                                    x_res,
                                    y_res,
                                    pan_pos_x,
                                    pan_pos_y,
                                    fpi_method,
                                    dual_iso_mode,
                                    worker->raw2ev,
                                    worker->ev2raw);
        focus_pixels_ms += (mlv_stage_timing_now() - focus_pixels_start) * 1000.0;
    }

    if (bad_pixels && bad_interpolate_outside_lock && bad_status_snapshot == 2 && bad_map_for_interpolation)
    {
        const double bad_pixels_start = mlv_stage_timing_now();
        interpolate_bad_pixel_map(bad_map_for_interpolation,
                                  raw_image_buff,
                                  x_res,
                                  y_res,
                                  pan_pos_x,
                                  pan_pos_y,
                                  bpi_method,
                                  dual_iso_mode,
                                  worker->raw2ev,
                                  worker->ev2raw);
        if (bad_force_reset_after_interpolation && !shared_read_only)
        {
            llrawproc_reset_force_bad_pixel_search(video, bad_pixels);
        }
        bad_pixels_ms += (mlv_stage_timing_now() - bad_pixels_start) * 1000.0;
    }

    if (!diso_validity && pattern_noise_mode)
    {
        const double pattern_noise_start = mlv_stage_timing_now();
#ifndef STDOUT_SILENT
        printf("Fixing pattern noise... ");
#endif
        fix_pattern_noise((int16_t *)raw_image_buff,
                          x_res,
                          y_res,
                          raw_info.white_level,
                          0,
                          &worker->pattern_noise_scratch);
#ifndef STDOUT_SILENT
        printf("Done\n\n");
#endif
        pattern_noise_ms += (mlv_stage_timing_now() - pattern_noise_start) * 1000.0;
    }

    if (stop_before_dual_iso)
    {
        g_llrawproc_last_pre_dualiso_fix_ms = (mlv_stage_timing_now() - apply_start) * 1000.0;
        g_llrawproc_last_total_ms = g_llrawproc_last_pre_dualiso_fix_ms;
        g_llrawproc_last_pre_dualiso_fix_completed = 1;
        if (shared)
        {
            shared->playback_pre_dualiso_fix_ms = g_llrawproc_last_pre_dualiso_fix_ms;
            shared->playback_pre_dualiso_fix_completed = 1;
        }
        if (using_stack_worker) llrawproc_free_worker_state(worker);
        return;
    }

    int publish_auto_correction = 1;

    /* S1_pre_dualiso capture: post focus pixel / bad pixel / chroma smooth /
     * pattern noise / dark frame / vertical stripes, but pre Dual ISO recon.
     * Inert when MLVAPP_PIPELINE_CAPTURE_DIR is unset. The current frame
     * index is read from the thread-local set by the caller of
     * applyLLRawProcObject. */
    {
        const uint64_t frame_index = mlv_pipeline_capture_get_current_frame();
        if (mlv_pipeline_capture_should_capture_frame(frame_index))
        {
            mlv_pipeline_capture_meta_t meta;
            memset(&meta, 0, sizeof meta);
            meta.stage = MLV_PIPELINE_STAGE_S1_PRE_DUALISO;
            meta.format = MLV_PIPELINE_FORMAT_UINT16_MONO;
            meta.format_label = "uint16_bayer_pre_dualiso";
            meta.width = x_res;
            meta.height = y_res;
            meta.bytes_per_line = x_res * (int)sizeof(uint16_t);
            meta.bytes_per_pixel = (int)sizeof(uint16_t);
            meta.channels = 1;
            meta.bit_depth = 16;
            meta.dual_iso_mode = (dual_iso_mode == 0) ? "off"
                               : (dual_iso_mode == 1) ? "full"
                               : (dual_iso_mode == 2) ? "preview"
                               : "unknown";
            meta.debayer_mode = "n/a";
            meta.scaler = "none";
            meta.path_label = "applyLLRawProcObject_pre_dualiso";
            mlv_pipeline_capture(frame_index, raw_image_buff, &meta);
        }
    }

    /* EXPORT-RENDER-DUALISO-APPLIED-SIGNAL-1 r3 (adversary 928fad78 A5): only the two modes that name a reconstruction
     * (1 = full, 2 = preview) enter the block. Another value (a receipt can carry any integer, ReceiptApplier.cpp
     * forwards it) ran neither branch below but was range-scaled and reported as an attempt; it now runs as dual_iso=0
     * and the run stays NOT_ATTEMPTED with a zero dual-ISO time. */
    if (diso_validity && (dual_iso_mode == 1 || dual_iso_mode == 2))
    {
        /* Attempted: every early return below reports NOT_APPLIED. */
        g_llrawproc_last_dual_iso_outcome = LLRP_DUAL_ISO_OUTCOME_NOT_APPLIED;
        raw_info.width = x_res;
        raw_info.height = y_res;
        raw_info.pitch = x_res;
        raw_info.active_area.x1 = 0;
        raw_info.active_area.y1 = 0;
        raw_info.active_area.x2 = raw_info.width;
        raw_info.active_area.y2 = raw_info.height;

        uint16_t * dual_iso_failure_backup = NULL;
        int restricted_lossless = (video->MLVI.videoClass & MLV_VIDEO_CLASS_FLAG_LJ92) && raw_info.white_level < 15000;
        size_t restricted_pixel_count = 0;

        if (restricted_lossless)
        {
            uint32_t restricted_frame_size = 0;
            if (!llrawproc_checked_14bit_frame_extents(raw_info.width,
                                                       raw_info.height,
                                                       &restricted_pixel_count,
                                                       &restricted_frame_size)
                || restricted_pixel_count > SIZE_MAX / sizeof(uint16_t)
                || restricted_pixel_count * sizeof(uint16_t) != raw_image_size)
            {
                if (original_bits_per_pixel < 14)
                {
                    undo_14bit(raw_image_buff,
                               raw_image_size,
                               original_bits_per_pixel);
                }
                if (using_stack_worker) llrawproc_free_worker_state(worker);
                return;
            }
            if (dual_iso_mode == 1)
            {
                dual_iso_failure_backup =
                    llrawproc_worker_capture_dual_iso_failure_backup(
                        worker,
                        raw_image_buff,
                        raw_image_size);
                if (!dual_iso_failure_backup)
                {
                    if (original_bits_per_pixel < 14)
                    {
                        undo_14bit(raw_image_buff,
                                   raw_image_size,
                                   original_bits_per_pixel);
                    }
                    if (using_stack_worker) llrawproc_free_worker_state(worker);
                    return;
                }
            }
            const double dual_iso_start = mlv_stage_timing_now();
#ifndef STDOUT_SILENT
            printf("\nScaling raw data range...\n");
            printf("Raw_Black = %d, Raw_White = %d <= BEFORE SCALING\n", raw_info.black_level, raw_info.white_level);
#endif
            int low_iso = MIN(diso1, diso2);
            int high_iso = MAX(diso1, diso2);
            if (!scale_restricted_range(&raw_info,
                                        raw_image_buff,
                                        restricted_pixel_count,
                                        low_iso,
                                        high_iso))
            {
                if (original_bits_per_pixel < 14)
                {
                    undo_14bit(raw_image_buff,
                               raw_image_size,
                               original_bits_per_pixel);
                }
                if (using_stack_worker) llrawproc_free_worker_state(worker);
                return;
            }
            llrawproc_worker_reset_dng_bw_levels(worker, &raw_info);
#ifndef STDOUT_SILENT
            printf("Raw_Black = %d, Raw_White = %d <= AFTER SCALING\n", raw_info.black_level, raw_info.white_level);
#endif
            dual_iso_ms += (mlv_stage_timing_now() - dual_iso_start) * 1000.0;
        }

        if (dual_iso_mode == 1)
        {
            const double dual_iso_start = mlv_stage_timing_now();
            uint16_t * gpu_export_input = NULL;
            uint16_t * gpu_playback_input = NULL;
            int gpu_playback_input_owned_by_last_snapshot = 0;
            int gpu_playback_input_borrowed_from_raw_image = 0;
            const int gpu_export_requested =
                isolated_analysis ? 0 : llrawproc_gpu_export_enabled();
            const int gpu_export_trusted_requested =
                gpu_export_requested && llrawproc_gpu_export_trusted_enabled();
            const int gpu_playback_output_validation_requested =
                llrawproc_gpu_playback_recon_output_validation_enabled();
            int gpu_playback_recon_used = 0;
            int gpu_export_trusted_attempted = 0;
            int gpu_export_trusted_used = 0;
            int dual_iso_recon_ok = 0;
            int capture_gpu_recon_state = 0;
            int gpu_playback_no_readback_post_recon_fix_ran = 0;
            int gpu_playback_prepare_only_used = 0;
            int explicit_auto_correction = 0;
            double explicit_ev_correction = worker->diso_ev_correction;
            int explicit_black_delta = worker->diso_black_delta;
            const int has_explicit_auto_match =
                (worker->diso_auto_correction < 0) &&
                (worker->diso_ev_correction != 1) &&
                (worker->diso_black_delta != -1);

            int * auto_correction_ptr = has_explicit_auto_match
                ? &explicit_auto_correction
                : &worker->diso_auto_correction;
            double * ev_correction_ptr = has_explicit_auto_match
                ? &explicit_ev_correction
                : &worker->diso_ev_correction;
            int * black_delta_ptr = has_explicit_auto_match
                ? &explicit_black_delta
                : &worker->diso_black_delta;

            publish_auto_correction = !has_explicit_auto_match;

            if (gpu_export_requested)
            {
                if (raw_image_size == 0)
                {
                    llrawproc_gpu_export_set_skip_code(LLRP_GPU_EXPORT_SKIP_EMPTY_RAW_IMAGE);
                }
                else if (!llrawproc_gpu_recon_backend_available_guarded(0, NULL))
                {
                    llrawproc_gpu_export_set_skip_code(LLRP_GPU_EXPORT_SKIP_BACKEND_UNAVAILABLE);
                }
                else
                {
                    gpu_export_input = (uint16_t *)malloc(raw_image_size);
                    if (gpu_export_input)
                    {
                        memcpy(gpu_export_input, raw_image_buff, raw_image_size);
                        llrawproc_gpu_export_set_skip_code(LLRP_GPU_EXPORT_SKIP_MISSING_RECON_STATE);
                    }
                    else
                    {
                        llrawproc_gpu_export_set_skip_code(LLRP_GPU_EXPORT_SKIP_INPUT_ALLOC_FAILED);
                    }
                }
            }
            /* DUALISO-GPU-AMAZE-RECON-CUDA-1: an EXPORT frame may run AMaZE on the GPU when the
             * backend has the optional AMaZE seam and the kill switch is not set. r6 (adversary
             * 06e05c77 A2): the export environment variables also reach playback and preview
             * renders, so this also needs the DNG export flag, which only dng.c sets. */
            const int gpu_export_amaze_admitted =
                g_llrawproc_dng_export_active
                && gpu_export_input != NULL
                && diso_averaging == DISOI_AMAZE
                && llrawproc_gpu_export_amaze_env_allows()
                && llrawproc_gpu_export_amaze_symbol_present();
            if (!isolated_analysis
             && llrawproc_gpu_playback_recon_enabled()
             && raw_image_size > 0)
            {
                llrawproc_gpu_playback_reset_last_run_state();
                if (g_llrawproc_gpu_playback_texture_prepare_only_allowed
                 && g_llrawproc_gpu_playback_texture_present_preferred
                 && !gpu_playback_output_validation_requested
                 && !gpu_export_input)
                {
                    gpu_playback_input = raw_image_buff;
                    gpu_playback_input_borrowed_from_raw_image = 1;
                }
                else
                {
                    gpu_playback_input = (uint16_t *)malloc(raw_image_size);
                }
                if (gpu_playback_input)
                {
                    if (!gpu_playback_input_borrowed_from_raw_image)
                    {
                        memcpy(gpu_playback_input, raw_image_buff, raw_image_size);
                    }
                    /* No-readback eligibility (effectiveness-based, fail-closed):
                     * the CUDA->GL R16 texture the no-readback path presents is
                     * the RECON-ONLY Dual ISO bayer. The post-recon focus-pixel /
                     * bad-pixel interpolation (below, ~2509-2553) mutates
                     * raw_image_buff IN PLACE after diso_get_full20bit, and the
                     * CUDA backend has no focus/bad-pixel code. Store the input
                     * bayer now; if that interpolation ACTUALLY runs for this frame
                     * (map ready and applied), the stored input is RETRACTED right
                     * after that block so the Qt layer falls back to the
                     * CPU-readback bayer (which includes the fixes). Gating on the
                     * actual fix-effect -- NOT the focus_pixels/bad_pixels mode
                     * flags (bad_pixels defaults to 1) -- lets the no-readback path
                     * engage for the common case where the fix is a no-op, while
                     * staying fail-closed when it would change pixels. NOTE:
                     * vertical_stripes is PRE-recon and pattern_noise does not run
                     * for dual-iso frames, so they need no gate here. */
                    if (g_llrawproc_gpu_playback_texture_present_preferred
                     && !gpu_playback_input_borrowed_from_raw_image)
                    {
                        gpu_playback_input_owned_by_last_snapshot =
                            llrawproc_gpu_playback_take_last_input_bayer16(
                                gpu_playback_input,
                                raw_image_size / sizeof(uint16_t));
                    }
                }
            }

            if (gpu_playback_input)
            {
                /* Single, same-thread capture point: read the ambient current-frame
                 * accessor exactly once here, then thread the value explicitly as a
                 * plain parameter into every consuming path below (staging, the
                 * retained-device frame_id, and the synchronous CPU16 fallback) --
                 * none of those call mlv_pipeline_capture_get_current_frame() itself
                 * any more. This is a same-thread, synchronous value the whole time
                 * (this function runs on the render worker thread that just set it,
                 * see RenderFrameThread.cpp); explicit threading removes the need for
                 * a reader three call-sites down to re-derive that invariant. */
                const uint64_t gpu_playback_current_frame_index =
                    mlv_pipeline_capture_get_current_frame();
                dualiso_gpu_recon_state_t gpu_playback_state;
                memset(&gpu_playback_state, 0, sizeof(gpu_playback_state));
                /* Prepare may resolve Dual ISO pattern/match fields; CPU fallback
                 * intentionally reuses those idempotent resolved values below. */
                if (diso_prepare_gpu_recon_state(raw_info,
                                                 gpu_playback_input,
                                                 dark_frame_mode,
                                                 diso1,
                                                 diso2,
                                                 &worker->diso_pattern,
                                                 auto_correction_ptr,
                                                 ev_correction_ptr,
                                                 black_delta_ptr,
                                                 diso_averaging,
                                                 diso_alias_map,
                                                 diso_frblending,
                                                 chroma_smooth_mode,
                                                 isolated_analysis
                                                     ? 0
                                                     : processingPlaybackPreviewModeEnabled()
                                                     ? ((video && video->playback_scale_factor_active > 0)
                                                         ? video->playback_scale_factor_active
                                                         : processingPlaybackPreviewScaleFactor())
                                                     : 0,
                                                 llrawproc_threads,
                                                 &worker->diso_full20bit_scratch,
                                                 &gpu_playback_state))
                {
                    g_llrawproc_gpu_playback_last_state_valid =
                        gpu_playback_state.valid ? 1 : 0;
                    g_llrawproc_gpu_playback_last_prepared_state =
                        gpu_playback_state;
                }
                {
                    const int gpu_playback_post_recon_fix_would_run =
                        (focus_pixels && focus_interpolate_outside_lock
                         && focus_status_snapshot == 2 && focus_map_for_interpolation)
                     || (bad_pixels && bad_interpolate_outside_lock
                         && bad_status_snapshot == 2 && bad_map_for_interpolation);
                    const int gpu_playback_prepare_only_allowed =
                        g_llrawproc_gpu_playback_texture_prepare_only_allowed
                        && g_llrawproc_gpu_playback_texture_present_preferred
                        && !gpu_playback_output_validation_requested
                        && !gpu_export_input
                        && gpu_playback_state.valid
                        && llrawproc_gpu_playback_recon_state_matches_validated_config(
                            &gpu_playback_state)
                        && !gpu_playback_post_recon_fix_would_run;
                    if (gpu_playback_prepare_only_allowed)
                    {
                        /* Stage exactly the corrected input consumed by recon.
                         * Decode output can still change during RAW preparation;
                         * the backend deliberately rejects different bytes even
                         * when the frame token matches. The call copies into its
                         * pinned slot before this worker can reuse the buffer. */
                        if (!g_open_gl_recon_route)
                            (void)llrpGpuPlaybackReconPreuploadFrame(
                                gpu_playback_current_frame_index,
                                gpu_playback_input,
                                raw_image_size);
                        if (llrawproc_gpu_playback_retain_device_output_enabled())
                        {
                            llrpGpuPlaybackReconState_t public_gpu_playback_state;
                            llrpGpuPlaybackRetainedDeviceBayer16_t retained_device;
                            llrpGpuPlaybackReconTiming_t retained_timing;
                            int retained_rc = -1;
                            memset(&public_gpu_playback_state,
                                   0,
                                   sizeof(public_gpu_playback_state));
                            memset(&retained_device, 0, sizeof(retained_device));
                            memset(&retained_timing, 0, sizeof(retained_timing));
                            llrawproc_gpu_playback_public_state_from_dualiso(
                                &gpu_playback_state,
                                &public_gpu_playback_state);
                            /* Explicit, not ambient: gpu_playback_current_frame_index
                             * was captured once above and threaded down as a plain
                             * parameter, rather than re-reading the thread-local
                             * accessor here. */
                            public_gpu_playback_state.frame_id =
                                gpu_playback_current_frame_index;
                            g_llrawproc_gpu_playback_last_run_attempted = 1;
                            if (llrpGpuPlaybackReconRunRetainedDeviceBayer16(
                                    &public_gpu_playback_state,
                                    gpu_playback_input,
                                    raw_image_size,
                                    &retained_device,
                                    &retained_rc,
                                    &retained_timing)
                             && retained_device.valid)
                            {
                                g_llrawproc_gpu_playback_last_retained_device_bayer16 =
                                    retained_device;
                                g_llrawproc_gpu_playback_last_run_rc = retained_rc;
                                g_llrawproc_gpu_playback_last_used = 1;
                            }
                            else
                            {
                                memset(
                                    &g_llrawproc_gpu_playback_last_retained_device_bayer16,
                                    0,
                                    sizeof(g_llrawproc_gpu_playback_last_retained_device_bayer16));
                                g_llrawproc_gpu_playback_last_run_rc = retained_rc;
                            }
                            /* Same-thread status handoff to
                             * insertGpuPlaybackReconRunTelemetry()
                             * (RenderFrameThread.cpp): this is the ONLY call
                             * that actually invokes the backend for this
                             * frame's retained-device output, so it is the
                             * only place that can observe whether the
                             * preupload staged above was accepted and used. */
                            g_llrawproc_gpu_playback_last_preupload_status =
                                retained_timing.preupload;
                        }
                        dual_iso_recon_ok = 1;
                        gpu_playback_prepare_only_used = 1;
                        g_llrawproc_gpu_playback_last_prepare_only = 1;
                        if (!llrawproc_gpu_playback_retain_device_output_enabled()
                         || g_llrawproc_gpu_playback_last_retained_device_bayer16.valid)
                        {
                            g_llrawproc_gpu_playback_last_run_rc = 0;
                        }
                    }
                    else if (gpu_playback_state.valid
                     && !g_llrawproc_gpu_playback_texture_present_preferred
                     && llrawproc_gpu_playback_try_reconstruct(&gpu_playback_state,
                                                               gpu_playback_input,
                                                               raw_image_buff,
                                                               raw_image_size,
                                                               gpu_playback_current_frame_index))
                    {
                        dual_iso_recon_ok = 1;
                        gpu_playback_recon_used = 1;
                    }
                }
            }

            if (!gpu_playback_recon_used
             && gpu_export_trusted_requested
             && gpu_export_input)
            {
                dualiso_gpu_recon_state_t gpu_export_state;
                memset(&gpu_export_state, 0, sizeof(gpu_export_state));
                if (diso_prepare_gpu_export_recon_state(raw_info,
                                                        gpu_export_input,
                                                        dark_frame_mode,
                                                        diso1,
                                                        diso2,
                                                        &worker->diso_pattern,
                                                        auto_correction_ptr,
                                                        ev_correction_ptr,
                                                        black_delta_ptr,
                                                        diso_averaging,
                                                        diso_alias_map,
                                                        diso_frblending,
                                                        chroma_smooth_mode,
                                                        isolated_analysis
                                                            ? 0
                                                            : processingPlaybackPreviewModeEnabled()
                                                            ? ((video && video->playback_scale_factor_active > 0)
                                                                ? video->playback_scale_factor_active
                                                                : processingPlaybackPreviewScaleFactor())
                                                            : 0,
                                                        llrawproc_threads,
                                                        gpu_export_amaze_admitted,
                                                        &worker->diso_full20bit_scratch,
                                                        &gpu_export_state))
                {
                    gpu_export_trusted_used =
                        llrawproc_gpu_export_try_trusted(&gpu_export_state,
                                                         gpu_export_input,
                                                         raw_image_buff,
                                                         raw_image_size);
                    gpu_export_trusted_attempted =
                        g_llrawproc_gpu_export_last_run_attempted;
                    if (gpu_export_trusted_used)
                    {
                        dual_iso_recon_ok = 1;
                    }
                }
                else
                {
                    llrawproc_gpu_export_set_skip_code(
                        llrawproc_gpu_export_refused_state_skip_code(
                            diso_averaging, gpu_export_amaze_admitted,
                            LLRP_GPU_EXPORT_SKIP_INVALID_RECON_STATE));
                }
            }

            if (!gpu_playback_recon_used
             && !gpu_export_trusted_used
             && !gpu_playback_prepare_only_used)
            {
                const int capture_playback_texture =
                    gpu_playback_input != NULL
                    && g_llrawproc_gpu_playback_texture_present_preferred;
                capture_gpu_recon_state =
                    (gpu_export_input != NULL && !gpu_export_trusted_requested)
                    || capture_playback_texture;
                /* DUALISO-GPU-AMAZE-RECON-CUDA-1: mode 2 (an AMaZE state with its planes) only for a
                 * verify-mode export frame with no playback texture, and only when admitted. */
                if (capture_gpu_recon_state
                 && gpu_export_input != NULL
                 && !gpu_export_trusted_requested
                 && !capture_playback_texture
                 && gpu_export_amaze_admitted)
                {
                    capture_gpu_recon_state = 2;
                }
                dualiso_debug_set_gpu_recon_state_capture_enabled(capture_gpu_recon_state);
                dual_iso_recon_ok =
                    diso_get_full20bit(raw_info,
                                       raw_image_buff,
                                       dark_frame_mode,
                                       diso1,
                                       diso2,
                                       &worker->diso_pattern,
                                       auto_correction_ptr,
                                       ev_correction_ptr,
                                       black_delta_ptr,
                                       diso_averaging,
                                       diso_alias_map,
                                       diso_frblending,
                                       chroma_smooth_mode,
                                       isolated_analysis
                                           ? 0
                                           : processingPlaybackPreviewModeEnabled()
                                           ? ((video && video->playback_scale_factor_active > 0)
                                               ? video->playback_scale_factor_active
                                               : processingPlaybackPreviewScaleFactor())
                                           : 0,
                                       llrawproc_threads,
                                       &worker->diso_full20bit_scratch);
            }
            /* P3 diagnostic (gated, one-shot): snapshot the RECON-ONLY bayer here --
             * raw_image_buff is the diso_get_full20bit output, BEFORE the post-recon
             * raw-fix stages (focus pixels, etc.). The live-vector dump's out.u16 is
             * captured AFTER the full pipeline, so dumping recon_only.u16 here lets the
             * offline triad isolate a recon state-capture desync (recon_only vs
             * backend_cpu) from post-recon stages (recon_only vs out.u16). */
            if (!gpu_playback_recon_used
             && !gpu_playback_prepare_only_used
             && dual_iso_recon_ok
             && g_llrawproc_gpu_playback_texture_present_preferred)
            {
                static int recon_only_dumped = 0;
                const char * dump_dir =
                    getenv("MLVAPP_GPU_PLAYBACK_RECON_DUMP_LIVE_VECTOR_DIR");
                if (!recon_only_dumped && dump_dir && *dump_dir
                 && strcmp(dump_dir, "0") != 0 && raw_image_buff && raw_image_size > 0)
                {
                    char recon_only_path[1200];
                    snprintf(recon_only_path, sizeof(recon_only_path),
                             "%s/recon_only.u16", dump_dir);
                    FILE * recon_only_f = fopen(recon_only_path, "wb");
                    if (recon_only_f)
                    {
                        fwrite(raw_image_buff, 1, raw_image_size, recon_only_f);
                        fclose(recon_only_f);
                        recon_only_dumped = 1;
                    }
                }
            }
            if (!gpu_playback_recon_used
             && !gpu_playback_prepare_only_used
             && dual_iso_recon_ok
             && gpu_playback_input
             && !g_open_gl_recon_route
             && g_llrawproc_gpu_playback_texture_present_preferred
             && capture_gpu_recon_state)
            {
                dualiso_gpu_recon_state_t cpu_oracle_state;
                memset(&cpu_oracle_state, 0, sizeof(cpu_oracle_state));
                if (dualiso_debug_get_last_gpu_recon_state(&cpu_oracle_state)
                 && cpu_oracle_state.valid)
                {
                    g_llrawproc_gpu_playback_last_state_valid = 1;
                    g_llrawproc_gpu_playback_last_prepared_state = cpu_oracle_state;
                }
            }
            if (gpu_export_input)
            {
                if (gpu_export_trusted_used)
                {
                    /* Trusted mode already wrote the GPU recon into raw_image_buff. */
                }
                else if (gpu_export_trusted_requested)
                {
                    if (!gpu_export_trusted_attempted)
                    {
                        llrawproc_gpu_export_set_skip_code(
                            llrawproc_gpu_export_refused_state_skip_code(
                                diso_averaging, gpu_export_amaze_admitted,
                                LLRP_GPU_EXPORT_SKIP_INVALID_RECON_STATE));
                    }
                }
                else if (gpu_playback_recon_used)
                {
                    llrawproc_gpu_export_set_skip_code(LLRP_GPU_EXPORT_SKIP_PLAYBACK_RECON_USED);
                }
                else if (!dual_iso_recon_ok)
                {
                    llrawproc_gpu_export_set_skip_code(LLRP_GPU_EXPORT_SKIP_DUAL_ISO_RECON_FAILED);
                }
                else
                {
                    llrawproc_gpu_export_try_replace(raw_image_buff,
                                                     gpu_export_input,
                                                     raw_image_size,
                                                     diso_averaging,
                                                     gpu_export_amaze_admitted);
                }
                free(gpu_export_input);
            }
            if (gpu_playback_input)
            {
                if (!gpu_playback_input_owned_by_last_snapshot
                 && !gpu_playback_input_borrowed_from_raw_image)
                {
                    free(gpu_playback_input);
                }
            }
            dualiso_debug_set_gpu_recon_state_capture_enabled(0);
            dualiso_debug_get_full20bit_timing(
                &g_llrawproc_last_dual_iso_full20bit_timing);
            dual_iso_ms += (mlv_stage_timing_now() - dual_iso_start) * 1000.0;

            if (!dual_iso_recon_ok)
            {
                if (dual_iso_failure_backup)
                {
                    memcpy(raw_image_buff, dual_iso_failure_backup, raw_image_size);
                }
                if (original_bits_per_pixel < 14)
                {
                    undo_14bit(raw_image_buff,
                               raw_image_size,
                               original_bits_per_pixel);
                }
                llrawproc_restore_worker_runtime_state(
                    worker,
                    &worker->seeded_runtime_state);
            }
            else
            {
                g_llrawproc_last_dual_iso_outcome = LLRP_DUAL_ISO_OUTCOME_APPLIED;
                if (has_explicit_auto_match)
                {
                    worker->diso_ev_correction = explicit_ev_correction;
                    worker->diso_black_delta = explicit_black_delta;
                }

                {
                    int bits_shift = 16 - raw_info.bits_per_pixel;
                    worker->dng_black_level = raw_info.black_level << bits_shift;
                    worker->dng_white_level = raw_info.white_level << bits_shift;
                    worker->dng_bit_depth = 16;
                }

            if (gpu_playback_prepare_only_used)
            {
                /* The CPU recon/display buffer is intentionally not produced in
                 * this admitted no-readback mode; skip post-recon CPU-only raw
                 * fixes after proving above that they would not run for this
                 * frame. If they would run, prepare-only is not admitted and the
                 * existing CPU/readback path remains the fallback. */
                focus_pixels = 0;
                bad_pixels = 0;
            }

            const double refine_lock_start = mlv_stage_timing_now();
            int post_recon_luts_active = 0;
            focus_status_snapshot = 0;
            bad_status_snapshot = 0;
            focus_interpolate_outside_lock = 0;
            bad_interpolate_outside_lock = 0;
            bad_force_reset_after_interpolation = 0;
            focus_map_for_interpolation = NULL;
            bad_map_for_interpolation = NULL;
            if (bad_pixels)
            {
                llrawproc_worker_ensure_luts(worker, worker->dng_black_level);
                post_recon_luts_active = 1;
            }
            pthread_mutex_lock(&video->llrawproc_mutex);
            if (focus_pixels)
            {
                if (shared->fpm_status < 2)
                {
                    int crop_rec = crop_rec_mode ? 1 : (focus_pixels == 2);
                    prepare_focus_pixel_map(&shared->focus_pixel_map,
                                            &shared->fpm_status,
                                            camera_id,
                                            raw_width,
                                            raw_height,
                                            crop_rec,
                                            unified_mode);
                    llrawproc_bump_focus_map_version(shared);
                }
                focus_status_snapshot = shared->fpm_status;
                if (focus_status_snapshot == 2)
                {
                    focus_map_for_interpolation = llrawproc_worker_get_focus_map_copy(worker, shared);
                    focus_interpolate_outside_lock = (focus_map_for_interpolation != NULL);
                }
                else focus_interpolate_outside_lock = 0;
            }

            if (bad_pixels)
            {
                if (shared->bpm_status < 2 || (shared->bpm_status == 2 && bad_pixels == 2))
                {
                    bad_force_reset_after_interpolation = prepare_bad_pixel_map(&shared->bad_pixel_map,
                                                                                &shared->bpm_status,
                                                                                raw_image_buff,
                                                                                camera_id,
                                                                                x_res,
                                                                                y_res,
                                                                                pan_pos_x,
                                                                                pan_pos_y,
                                                                                raw_width,
                                                                                raw_height,
                                                                                raw_info.black_level,
                                                                                bad_pixels,
                                                                                bps_method,
                                                                                worker->raw2ev);
                    llrawproc_bump_bad_map_version(shared);
                }
                bad_status_snapshot = shared->bpm_status;
                if (bad_status_snapshot == 2)
                {
                    bad_map_for_interpolation = llrawproc_worker_get_bad_map_copy(worker, shared);
                    bad_interpolate_outside_lock = (bad_map_for_interpolation != NULL);
                }
                else bad_interpolate_outside_lock = 0;
            }
            pthread_mutex_unlock(&video->llrawproc_mutex);
            g_llrawproc_last_dualiso_refine_lock_ms += (mlv_stage_timing_now() - refine_lock_start) * 1000.0;
            g_llrawproc_last_shared_lock_ms += g_llrawproc_last_dualiso_refine_lock_ms;

            if (focus_pixels && focus_interpolate_outside_lock && focus_status_snapshot == 2 && focus_map_for_interpolation)
            {
                if (!post_recon_luts_active)
                {
                    llrawproc_worker_ensure_luts(worker, worker->dng_black_level);
                    post_recon_luts_active = 1;
                }
                const double focus_pixels_start = mlv_stage_timing_now();
                interpolate_focus_pixel_map(focus_map_for_interpolation,
                                            raw_image_buff,
                                            x_res,
                                            y_res,
                                            pan_pos_x,
                                            pan_pos_y,
                                            2,
                                            0,
                                            worker->raw2ev,
                                            worker->ev2raw);
                focus_pixels_ms += (mlv_stage_timing_now() - focus_pixels_start) * 1000.0;
            }

            if (bad_pixels && bad_interpolate_outside_lock && bad_status_snapshot == 2 && bad_map_for_interpolation)
            {
                if (!post_recon_luts_active)
                {
                    llrawproc_worker_ensure_luts(worker, worker->dng_black_level);
                    post_recon_luts_active = 1;
                }
                const double bad_pixels_start = mlv_stage_timing_now();
                interpolate_bad_pixel_map(bad_map_for_interpolation,
                                          raw_image_buff,
                                          x_res,
                                          y_res,
                                          pan_pos_x,
                                          pan_pos_y,
                                          2,
                                          0,
                                          worker->raw2ev,
                                          worker->ev2raw);
                if (bad_force_reset_after_interpolation && !shared_read_only)
                {
                    llrawproc_reset_force_bad_pixel_search(video, bad_pixels);
                }
                bad_pixels_ms += (mlv_stage_timing_now() - bad_pixels_start) * 1000.0;
            }

            /* No-readback retract: if the post-recon focus/bad-pixel interpolation
             * actually ran for this frame (mirrors the exact apply conditions at
             * ~2508 / ~2529 above), the recon-only no-readback texture would differ
             * from the CPU display frame. Drop the stored no-readback input so the
             * Qt layer falls back to the CPU-readback bayer (which has the fixes).
             * These predicates are unchanged since the interpolation ran. */
            gpu_playback_no_readback_post_recon_fix_ran =
                (focus_pixels && focus_interpolate_outside_lock
                 && focus_status_snapshot == 2 && focus_map_for_interpolation)
             || (bad_pixels && bad_interpolate_outside_lock
                 && bad_status_snapshot == 2 && bad_map_for_interpolation);
            if (gpu_playback_no_readback_post_recon_fix_ran
             && g_llrawproc_gpu_playback_texture_present_preferred)
            {
                if (g_llrawproc_gpu_playback_last_input_bayer16)
                {
                    free(g_llrawproc_gpu_playback_last_input_bayer16);
                    g_llrawproc_gpu_playback_last_input_bayer16 = NULL;
                }
                g_llrawproc_gpu_playback_last_input_words = 0;
            }

            if (post_recon_luts_active)
            {
                llrawproc_worker_ensure_luts(worker, raw_info.black_level);
            }
            }
            dual_iso_failure_backup = NULL;
        }
        else if (dual_iso_mode == 2)
        {
            const double dual_iso_start = mlv_stage_timing_now();
            const int dual_iso_preview_ok =
                diso_get_preview(raw_image_buff,
                                 raw_info.width,
                                 raw_info.height,
                                 raw_info.black_level,
                                 raw_info.white_level,
                                 &worker->diso_pattern,
                                 0,
                                 &worker->diso_preview_scratch);
            g_llrawproc_last_dual_iso_outcome = dual_iso_preview_ok
                ? LLRP_DUAL_ISO_OUTCOME_APPLIED
                : LLRP_DUAL_ISO_OUTCOME_NOT_APPLIED;
            dual_iso_ms += (mlv_stage_timing_now() - dual_iso_start) * 1000.0;
            g_llrawproc_last_preview_histogram_ms = worker->diso_preview_scratch.last_histogram_ms;
            g_llrawproc_last_preview_regression_ms = worker->diso_preview_scratch.last_regression_ms;
            g_llrawproc_last_preview_rowscale_ms = worker->diso_preview_scratch.last_rowscale_ms;
        }
    }

    /* S2_post_dualiso capture: post Dual ISO recon (full HQ or preview
     * rowscale), before chroma smooth. If dual_iso_mode==0 the capture
     * happens with no transformation since the if-block above was
     * skipped — useful as a "this clip has no Dual ISO" baseline. */
    {
        const uint64_t frame_index = mlv_pipeline_capture_get_current_frame();
        if (mlv_pipeline_capture_should_capture_frame(frame_index))
        {
            mlv_pipeline_capture_meta_t meta;
            memset(&meta, 0, sizeof meta);
            meta.stage = MLV_PIPELINE_STAGE_S2_POST_DUALISO;
            meta.format = MLV_PIPELINE_FORMAT_UINT16_MONO;
            meta.format_label = "uint16_bayer_post_dualiso";
            meta.width = x_res;
            meta.height = y_res;
            meta.bytes_per_line = x_res * (int)sizeof(uint16_t);
            meta.bytes_per_pixel = (int)sizeof(uint16_t);
            meta.channels = 1;
            meta.bit_depth = 16;
            meta.dual_iso_mode = (dual_iso_mode == 0) ? "off"
                               : (dual_iso_mode == 1) ? "full"
                               : (dual_iso_mode == 2) ? "preview"
                               : "unknown";
            meta.debayer_mode = "n/a";
            meta.scaler = "none";
            meta.path_label = "applyLLRawProcObject_post_dualiso";
            mlv_pipeline_capture(frame_index, raw_image_buff, &meta);
        }
    }

    if (chroma_smooth_mode && dual_iso_mode != 1)
    {
        const double chroma_smooth_start = mlv_stage_timing_now();
#ifndef STDOUT_SILENT
        printf("\nUsing chroma smooth method: '%dx%d'\n\n", chroma_smooth_mode, chroma_smooth_mode);
#endif
        chroma_smooth(chroma_smooth_mode,
                      raw_image_buff,
                      x_res,
                      y_res,
                      raw_info.black_level,
                      raw_info.white_level,
                      worker->raw2ev,
                      worker->ev2raw,
                      &worker->chroma_smooth_scratch);
        chroma_smooth_ms += (mlv_stage_timing_now() - chroma_smooth_start) * 1000.0;
    }

    if (original_bits_per_pixel < 14 && dual_iso_mode != 1)
    {
        undo_14bit(raw_image_buff, raw_image_size, video->RAWI.raw_info.bits_per_pixel);
    }

    {
        const llrawproc_runtime_state_t runtime_state = llrawproc_capture_worker_runtime_state(worker);
        llrawproc_note_output_levels(video, &runtime_state);
        const int runtime_state_changed =
            !llrawproc_runtime_state_equal(&runtime_state,
                                           &worker->seeded_runtime_state,
                                           publish_auto_correction);
        const int phase_saw = llrawproc_diso_phase_saw(worker);
        if (!isolated_analysis && (runtime_state_changed || phase_saw))
        {
            const double publish_lock_start = mlv_stage_timing_now();
            pthread_mutex_lock(&video->llrawproc_mutex);
            llrawproc_diso_phase_end_locked(video, worker, 0,
                runtime_state_changed && runtime_state.diso_pattern != worker->seeded_runtime_state.diso_pattern);
            if (runtime_state_changed) llrawproc_publish_worker_results(video, &runtime_state, publish_auto_correction);
            pthread_mutex_unlock(&video->llrawproc_mutex);
            g_llrawproc_last_publish_lock_ms += (mlv_stage_timing_now() - publish_lock_start) * 1000.0;
            g_llrawproc_last_shared_lock_ms += g_llrawproc_last_publish_lock_ms;
        }
    }

    /* deflicker RAW data by changing 'tcBaselineExposure' tag in the exported DNG */
    /*
    if (video->llrawproc->deflicker_target)
    {
#ifndef STDOUT_SILENT
        printf("Per-frame exposure compensation: 'ON'\nDeflicker target: '%d'\n\n", video->llrawproc->deflicker_target);
#endif
        deflicker(video, raw_image_buff, raw_image_size);
    }
    */

#ifndef STDOUT_SILENT
    if (video->processing
     && raw_image_buff
     && raw_image_size / sizeof(*raw_image_buff) > 1000)
    {
        printf("raw_image_buff[1000] = %u, Proc_Black = %f, Proc_White = %d, Raw_Black = %d, Raw_White = %d <= THE END OF LLRAWPROC\n",
               (unsigned int)raw_image_buff[1000],
               (double)video->processing->black_level,
               video->processing->white_level,
               video->RAWI.raw_info.black_level,
               video->RAWI.raw_info.white_level);
    }
#endif

    g_llrawproc_last_dark_frame_ms = dark_frame_ms;
    g_llrawproc_last_vertical_stripes_ms = vertical_stripes_ms;
    g_llrawproc_last_focus_pixels_ms = focus_pixels_ms;
    g_llrawproc_last_bad_pixels_ms = bad_pixels_ms;
    g_llrawproc_last_pattern_noise_ms = pattern_noise_ms;
    g_llrawproc_last_dual_iso_ms = dual_iso_ms;
    g_llrawproc_last_chroma_smooth_ms = chroma_smooth_ms;
    g_llrawproc_last_total_ms = (mlv_stage_timing_now() - apply_start) * 1000.0;

    if (using_stack_worker)
    {
        llrawproc_free_worker_state(worker);
    }
}

static void applyLLRawProcObjectWorkerIsolatedAnalysisInternal(
    mlvObject_t * video,
    uint16_t * raw_image_buff,
    size_t raw_image_size,
    llrawprocWorkerState_t * worker,
    int stop_before_dual_iso,
    int chroma_smooth_override_enabled,
    int chroma_smooth_method)
{
    const int previous_isolation = g_llrawproc_analysis_isolation_enabled;
    const int previous_override_enabled =
        g_llrawproc_analysis_chroma_smooth_override_enabled;
    const int previous_override = g_llrawproc_analysis_chroma_smooth_override;
#ifdef _OPENMP
    const int previous_omp_threads = omp_get_max_threads();
    omp_set_num_threads(1);
#endif
    g_llrawproc_analysis_isolation_enabled = 1;
    g_llrawproc_analysis_chroma_smooth_override_enabled =
        chroma_smooth_override_enabled ? 1 : 0;
    g_llrawproc_analysis_chroma_smooth_override =
        llrawproc_normalize_chroma_smooth_method(chroma_smooth_method);
    applyLLRawProcObjectWorker(video,
                               raw_image_buff,
                               raw_image_size,
                               worker,
                               stop_before_dual_iso);
    g_llrawproc_analysis_chroma_smooth_override_enabled =
        previous_override_enabled;
    g_llrawproc_analysis_chroma_smooth_override = previous_override;
    g_llrawproc_analysis_isolation_enabled = previous_isolation;
#ifdef _OPENMP
    omp_set_num_threads(previous_omp_threads);
#endif
}

void applyLLRawProcObjectWorkerIsolatedAnalysis(mlvObject_t * video,
                                                uint16_t * raw_image_buff,
                                                size_t raw_image_size,
                                                llrawprocWorkerState_t * worker,
                                                int stop_before_dual_iso)
{
    applyLLRawProcObjectWorkerIsolatedAnalysisInternal(video,
                                                       raw_image_buff,
                                                       raw_image_size,
                                                       worker,
                                                       stop_before_dual_iso,
                                                       0,
                                                       CS_OFF);
}

void applyLLRawProcObjectWorkerIsolatedAnalysisWithChromaSmooth(mlvObject_t * video,
                                                                uint16_t * raw_image_buff,
                                                                size_t raw_image_size,
                                                                llrawprocWorkerState_t * worker,
                                                                int stop_before_dual_iso,
                                                                int chroma_smooth_method)
{
    applyLLRawProcObjectWorkerIsolatedAnalysisInternal(video,
                                                       raw_image_buff,
                                                       raw_image_size,
                                                       worker,
                                                       stop_before_dual_iso,
                                                       1,
                                                       chroma_smooth_method);
}

int llrpSetDngExportForCurrentThread(int enabled)
{
    const int previous = g_llrawproc_dng_export_active;
    g_llrawproc_dng_export_active = enabled ? 1 : 0;
    return previous;
}

int llrpSetIsolatedAnalysisSharedStateReadOnlyForCurrentThread(int enabled)
{
    const int previous = g_llrawproc_analysis_shared_read_only;
    g_llrawproc_analysis_shared_read_only = enabled ? 1 : 0;
    if (previous && !enabled) { free_pixel_maps(&g_llrawproc_read_only_shadow.focus_pixel_map, &g_llrawproc_read_only_shadow.bad_pixel_map); memset(&g_llrawproc_read_only_shadow.focus_pixel_map, 0, sizeof(g_llrawproc_read_only_shadow.focus_pixel_map)); memset(&g_llrawproc_read_only_shadow.bad_pixel_map, 0, sizeof(g_llrawproc_read_only_shadow.bad_pixel_map)); }
    return previous; }

void applyLLRawProcObject(mlvObject_t * video, uint16_t * raw_image_buff, size_t raw_image_size)
{
    applyLLRawProcObjectWorker(video, raw_image_buff, raw_image_size, NULL, 0);
}

void applyLLRawProcObjectPreDualIsoFixes(mlvObject_t * video,
                                         uint16_t * raw_image_buff,
                                         size_t raw_image_size)
{
    applyLLRawProcObjectWorker(video, raw_image_buff, raw_image_size, NULL, 1);
}

/* Phase 4B-v2: scaled-buffer entry point. Runs a SUBSET of the llrawproc
 * pipeline on a buffer whose dimensions differ from
 * video->RAWI.xRes/yRes. The subset includes only the size-agnostic
 * stages (HQ Dual ISO recon, dark frame subtraction, chroma smooth, 14-bit
 * conversion). Pre-downsample stages (focus pixel, bad pixel, vertical
 * stripes, pattern noise) are NOT applied here — the caller must apply
 * them at full res before downsampling, OR ensure they are disabled in
 * the receipt. Aggressive preview is the one deliberate exception: it may
 * skip those coordinate-sensitive stages to keep reduction ahead of Dual
 * ISO/debayer for coarse deep preview.
 *
 * Returns 1 if the scaled application is safe (caller can proceed), 0 if
 * a feature in the receipt is incompatible with the scaled path (caller
 * must fall back to the v1 full-res path).
 *
 * Threading: this function is callable from playback worker threads. It
 * shares the per-clip worker state with applyLLRawProcObject (acquires the
 * worker via llrawproc_acquire_worker_state). The shared->diso_pattern
 * field is read but not written from the scaled path — so the iso pattern
 * detection MUST have been seeded by a prior full-res render. */
static int llrawproc_apply_with_dims_internal(mlvObject_t * video,
                                              uint16_t * raw_image_buff,
                                              size_t raw_image_size,
                                              int override_w,
                                              int override_h,
                                              llrawprocWorkerState_t * supplied_worker,
                                              int flags);

int applyLLRawProcObject_with_dims(mlvObject_t * video,
                                   uint16_t * raw_image_buff,
                                   size_t raw_image_size,
                                   int override_w,
                                   int override_h)
{
    /* LOOK-LABEL-PLAYBACK-INFO-1 r16 (adversary pass 17 A2 on 06faad35): every
     * caller (the x1 half/quarter proxy cores and the scaled pre-recon routes in
     * video_mlv.c) runs THIS frame's recon on the CPU here, so the thread's "last
     * recon used CUDA" state describes this recon, as the recon worker's entry
     * below already does. Without it a Half proxy frame after a GPU-reconstructed
     * Full frame kept used=1 and the info label refused the proxy's route tag. */
    llrawproc_gpu_playback_reset_last_run_state();
    return llrawproc_apply_with_dims_internal(video, raw_image_buff, raw_image_size,
                                              override_w, override_h, NULL, 0);
}

/* CPU-DUALISO-AT-PREVIEW-SCALE-1: the same scaled subset for the phase-3 recon
 * worker, on the worker state that thread owns (applyLLRawProcObjectWorker's
 * contract) instead of a pool slot keyed by thread id. flags: see
 * LLRP_WITH_DIMS_* in llrawproc.h. */
int applyLLRawProcObjectWorker_with_dims(mlvObject_t * video,
                                         uint16_t * raw_image_buff,
                                         size_t raw_image_size,
                                         int override_w,
                                         int override_h,
                                         llrawprocWorkerState_t * worker,
                                         int flags)
{
    /* GPU-DEVICE-LOSS-SELF-HEAL-1 r4: this is the recon worker's reduced recon, so
     * the thread's "last recon used CUDA" state describes THIS recon, as in
     * applyLLRawProcObjectWorker. Without it, a CPU reduced recon after a device
     * loss kept the last CUDA frame's flag, and the render refused every one
     * ("recon ran on the CUDA playback recon"). The GPU texture branch resets it too. */
    llrawproc_gpu_playback_reset_last_run_state();
    return llrawproc_apply_with_dims_internal(video, raw_image_buff, raw_image_size,
                                              override_w, override_h, worker, flags);
}

/* PLAYBACK-CUDA-HONOUR-SCALE-1: the full-resolution prepare-only branch of
 * applyLLRawProcObjectWorker (prepare, preupload, retained-device recon) on a
 * reduced raw_info. No new kernels: the backend reallocates for the reduced
 * clip in set_clip, which the C seam refuses while retained outputs of other
 * dimensions are outstanding. Returns 1 only with a valid retained output. */
static int llrawproc_with_dims_gpu_playback_texture(mlvObject_t * video,
                                                    struct raw_info raw_info,
                                                    uint16_t * raw_image_buff,
                                                    size_t raw_image_size,
                                                    int dark_frame_mode,
                                                    int diso1,
                                                    int diso2,
                                                    llrawprocWorkerState_t * worker,
                                                    int * auto_correction_ptr,
                                                    double * ev_correction_ptr,
                                                    int * black_delta_ptr,
                                                    int diso_averaging,
                                                    int diso_alias_map,
                                                    int diso_frblending,
                                                    int chroma_smooth_mode,
                                                    int llrawproc_threads)
{
    dualiso_gpu_recon_state_t gpu_playback_state;
    llrpGpuPlaybackReconState_t public_gpu_playback_state;
    llrpGpuPlaybackRetainedDeviceBayer16_t retained_device;
    llrpGpuPlaybackReconTiming_t retained_timing;
    int retained_rc = -1;

    llrawproc_gpu_playback_reset_last_run_state();
    if (llrpGpuCudaSuppressed())
    {
        g_llrawproc_gpu_playback_last_run_rc =
            LLRP_GPU_PLAYBACK_RECON_RC_CUDA_SUPPRESSED;
        return 0;
    }
    if (!llrawproc_gpu_playback_recon_enabled()
     || !g_llrawproc_gpu_playback_texture_prepare_only_allowed
     || !g_llrawproc_gpu_playback_texture_present_preferred
     || llrawproc_gpu_playback_recon_output_validation_enabled()
     || raw_image_size == 0)
    {
        return 0;
    }

    const uint64_t frame_index = mlv_pipeline_capture_get_current_frame();
    /* The reduced Bayer is reconstructed at its own size and presented without a
     * further downscale: it is the x1 recon of a smaller image, so it takes the
     * x1 playback hint (which arms the fullres mesh guard). Passing the preview
     * scale here left the 4-row ISO mesh in flat areas on the first venue leg. */
    const int playback_hint = processingPlaybackPreviewModeEnabled() ? 1 : 0;
    memset(&gpu_playback_state, 0, sizeof(gpu_playback_state));
    const double prepare_start = mlv_stage_timing_now();
    const int prepared = diso_prepare_gpu_recon_state(raw_info,
                                      raw_image_buff,
                                      dark_frame_mode,
                                      diso1,
                                      diso2,
                                      &worker->diso_pattern,
                                      auto_correction_ptr,
                                      ev_correction_ptr,
                                      black_delta_ptr,
                                      diso_averaging,
                                      diso_alias_map,
                                      diso_frblending,
                                      chroma_smooth_mode,
                                      playback_hint,
                                      llrawproc_threads,
                                      &worker->diso_full20bit_scratch,
                                      &gpu_playback_state);
    /* CUDA-RECON-DUALISO-TIMER-SPLIT-1: inside the caller's dual_iso timer. */
    g_llrawproc_last_dual_iso_gpu_split.prepare_ms +=
        (mlv_stage_timing_now() - prepare_start) * 1000.0;
    if (!prepared
     || !gpu_playback_state.valid
     || !llrawproc_gpu_playback_recon_state_matches_validated_config(&gpu_playback_state))
    {
        return 0;
    }
    gpu_playback_state.reduced_iso_notch = 1;

    if (g_open_gl_recon_route)
    {
        // The GL shader consumes the host Bayer directly and applies its own
        // reduced notch. No CUDA DLL, preupload or retained device pointer.
        if (g_open_gl_recon_route < 0 || llrpGpuCudaSuppressed()) return 0;
        memset(&g_llrawproc_gpu_playback_last_retained_device_bayer16, 0,
               sizeof(g_llrawproc_gpu_playback_last_retained_device_bayer16));
    }
    else if (llrawproc_gpu_playback_retain_device_output_enabled())
    {
        const double preupload_start = mlv_stage_timing_now();
        (void)llrpGpuPlaybackReconPreuploadFrame(frame_index, raw_image_buff, raw_image_size);
        g_llrawproc_last_dual_iso_gpu_split.preupload_ms +=
            (mlv_stage_timing_now() - preupload_start) * 1000.0;
        memset(&public_gpu_playback_state, 0, sizeof(public_gpu_playback_state));
        memset(&retained_device, 0, sizeof(retained_device));
        memset(&retained_timing, 0, sizeof(retained_timing));
        llrawproc_gpu_playback_public_state_from_dualiso(&gpu_playback_state,
                                                         &public_gpu_playback_state);
        public_gpu_playback_state.frame_id = frame_index;
        g_llrawproc_gpu_playback_last_run_attempted = 1;
        /* r2: the reduced run ends with the same-colour ISO-period notch (the
         * backend refuses it, LLRP_GPU_PLAYBACK_RECON_RC_NO_REDUCED_ISO_NOTCH, on a
         * DLL without the extension). */
        const int retained_ok =
            llrawproc_gpu_playback_run_retained(&public_gpu_playback_state,
                                                raw_image_buff,
                                                raw_image_size,
                                                &retained_device,
                                                &retained_rc,
                                                &retained_timing,
                                                1)
            && retained_device.valid;
        g_llrawproc_gpu_playback_last_preupload_status = retained_timing.preupload;
        g_llrawproc_gpu_playback_last_run_rc = retained_rc;
        if (!retained_ok)
        {
            return 0;
        }
        g_llrawproc_gpu_playback_last_retained_device_bayer16 = retained_device;
        g_llrawproc_gpu_playback_last_used = 1;
    }
    else
    {
        /* CUDA-REDUCED-RECON-FALLBACK-TEX-NR-1 (Part A): normal GUI CUDA
         * playback does not set MLVAPP_GPU_PLAYBACK_RECON_RETAIN_DEVICE_OUTPUT;
         * mirror full-res applyLLRawProcObjectWorker by allowing prepare-only
         * handoff to the presenter (direct_device_bayer16 / gl_r16_bridge) with
         * reduced_iso_notch=1 on the prepared state. Fail closed here if CUDA
         * is suppressed, the playback recon backend is unavailable, or the DLL
         * lacks the reduced ISO notch, before publishing prepared state or
         * letting the process stage skip CPU debayer. */
        if (llrpGpuCudaSuppressed())
        {
            g_llrawproc_gpu_playback_last_run_rc =
                LLRP_GPU_PLAYBACK_RECON_RC_CUDA_SUPPRESSED;
            return 0;
        }
        if (!llrawproc_gpu_recon_backend_available_guarded(1, NULL))
        {
            g_llrawproc_gpu_playback_last_run_rc =
                llrpGpuCudaSuppressed()
                    ? LLRP_GPU_PLAYBACK_RECON_RC_CUDA_SUPPRESSED
                    : -1;
            return 0;
        }
        const int notch_available = llrpGpuPlaybackReconReducedIsoNotchAvailable();
        if (notch_available != 1)
        {
            g_llrawproc_gpu_playback_last_run_rc =
                (notch_available == 0)
                    ? LLRP_GPU_PLAYBACK_RECON_RC_NO_REDUCED_ISO_NOTCH
                    : -1;
            return 0;
        }
        if (llrpGpuCudaSuppressed())
        {
            g_llrawproc_gpu_playback_last_run_rc =
                LLRP_GPU_PLAYBACK_RECON_RC_CUDA_SUPPRESSED;
            return 0;
        }
        const double preupload_start = mlv_stage_timing_now();
        (void)llrpGpuPlaybackReconPreuploadFrame(frame_index, raw_image_buff, raw_image_size);
        g_llrawproc_last_dual_iso_gpu_split.preupload_ms +=
            (mlv_stage_timing_now() - preupload_start) * 1000.0;
        memset(&g_llrawproc_gpu_playback_last_retained_device_bayer16,
               0,
               sizeof(g_llrawproc_gpu_playback_last_retained_device_bayer16));
    }
    g_llrawproc_gpu_playback_last_state_valid = gpu_playback_state.valid ? 1 : 0;
    g_llrawproc_gpu_playback_last_prepared_state = gpu_playback_state;
    g_llrawproc_gpu_playback_last_prepare_only = 1;
    g_llrawproc_gpu_playback_last_run_rc = 0;
    return 1;
}

static int llrawproc_apply_with_dims_internal(mlvObject_t * video,
                                              uint16_t * raw_image_buff,
                                              size_t raw_image_size,
                                              int override_w,
                                              int override_h,
                                              llrawprocWorkerState_t * supplied_worker,
                                              int flags)
{
    const double apply_start = mlv_stage_timing_now();
    llrawprocObject_t * shared = video ? video->llrawproc : NULL;
    const int isolated_analysis = g_llrawproc_analysis_isolation_enabled;
    const int llrawproc_threads =
        llrawproc_analysis_thread_count(video, isolated_analysis);
    llrawprocWorkerState_t stack_worker;
    llrawprocWorkerState_t * worker = NULL;
    int using_stack_worker = 0;

    g_llrawproc_last_shared_lock_ms = 0.0;
    g_llrawproc_last_dualiso_refine_lock_ms = 0.0;
    g_llrawproc_last_publish_lock_ms = 0.0;
    g_llrawproc_last_total_ms = 0.0;
    g_llrawproc_last_dark_frame_ms = 0.0;
    g_llrawproc_subtracted_video = NULL;
    g_llrawproc_last_vertical_stripes_ms = 0.0;
    g_llrawproc_last_focus_pixels_ms = 0.0;
    g_llrawproc_last_bad_pixels_ms = 0.0;
    g_llrawproc_last_pattern_noise_ms = 0.0;
    g_llrawproc_last_dual_iso_ms = 0.0;
    g_llrawproc_last_dual_iso_outcome = LLRP_DUAL_ISO_OUTCOME_NOT_ATTEMPTED;
    g_llrawproc_last_chroma_smooth_ms = 0.0;
    memset(&g_llrawproc_last_residual, 0, sizeof(g_llrawproc_last_residual));
    memset(&g_llrawproc_last_dual_iso_gpu_split, 0, sizeof(g_llrawproc_last_dual_iso_gpu_split));
    llrawproc_reset_dual_iso_full20bit_timing();
    g_llrawproc_run_generation++;
    g_llrawproc_last_preview_histogram_ms = 0.0;
    g_llrawproc_last_preview_regression_ms = 0.0;
    g_llrawproc_last_preview_rowscale_ms = 0.0;

    if (!video || !shared || !shared->fix_raw)
    {
        g_llrawproc_last_total_ms = (mlv_stage_timing_now() - apply_start) * 1000.0;
        return 1; /* nothing to do — no recon, no fix */
    }
    size_t override_pixel_count = 0;
    uint32_t override_frame_size = 0;
    if (!llrawproc_checked_14bit_frame_extents(override_w,
                                              override_h,
                                              &override_pixel_count,
                                              &override_frame_size)
        || override_pixel_count > SIZE_MAX / sizeof(uint16_t)
        || override_pixel_count * sizeof(uint16_t) != raw_image_size)
    {
        return 0;
    }

    /* Bail if the receipt enables features that are unsafe at scaled
     * resolution. Aggressive preview explicitly treats those stages as
     * skippable approximations; sharp/smooth playback falls back to the
     * conservative full-res path. A caller that already ran them on the
     * full-resolution frame says so with LLRP_WITH_DIMS_FULLRES_FIXES_APPLIED. */
    if (!mlvPlaybackAggressivePreviewMode()
        && !(flags & LLRP_WITH_DIMS_FULLRES_FIXES_APPLIED))
    {
        if (shared->focus_pixels) return 0;
        if (shared->bad_pixels) return 0;
        if (shared->vertical_stripes) return 0;
        if (shared->pattern_noise) return 0;
    }

    memset(&stack_worker, 0, sizeof(stack_worker));
    stack_worker.prev_black_level = -1;
    worker = supplied_worker;
    if (worker && !worker->raw2ev && !worker->ev2raw && worker->prev_black_level == 0)
    {
        worker->prev_black_level = -1;
    }
    if (!worker)
    {
        worker = llrawproc_acquire_worker_state(video);
    }
    if (!worker)
    {
        worker = &stack_worker;
        using_stack_worker = 1;
    }

    /* Build a local raw_info with the override dimensions. The dual ISO
     * recon reads raw_info.width/height/pitch + active_area. */
    struct raw_info raw_info = video->RAWI.raw_info;
    const int original_bits_per_pixel = video->RAWI.raw_info.bits_per_pixel;

    raw_info.width = override_w;
    raw_info.height = override_h;
    /* The Dual ISO core receives uint16_t samples and defines pitch in
     * samples, matching the full-resolution caller. */
    raw_info.pitch = override_w;
    raw_info.frame_size = override_frame_size;
    raw_info.active_area.x1 = 0;
    raw_info.active_area.y1 = 0;
    raw_info.active_area.x2 = override_w;
    raw_info.active_area.y2 = override_h;

    int diso_validity = 0;
    int dual_iso_mode = 0;
    int diso1 = 0;
    int diso2 = 0;
    int diso_averaging = 0;
    int diso_alias_map = 0;
    int diso_frblending = 0;
    int chroma_smooth_mode = 0;
    int dark_frame_mode = 0;
    int worker_diso_pattern = 0;
    int worker_diso_auto_correction = 0;
    double worker_diso_ev_correction = 0.0;
    int worker_diso_black_delta = 0;
    int apply_dark_frame_outside_lock = 0;
    const uint16_t * dark_frame_data_for_subtraction = NULL;
    uint32_t dark_frame_size_for_subtraction = 0;
    uint32_t dark_frame_black_level = 0;

    const double make_14bit_start = mlv_stage_timing_now();
    g_llrawproc_last_residual.setup_ms = (make_14bit_start - apply_start) * 1000.0;
    if (original_bits_per_pixel < 14)
    {
        if (!make_14bit(raw_image_buff, raw_image_size, &raw_info))
        {
            if (using_stack_worker) llrawproc_free_worker_state(worker);
            return 0;
        }
    }
    g_llrawproc_last_residual.make_14bit_ms = (mlv_stage_timing_now() - make_14bit_start) * 1000.0;

    llrawproc_worker_reset_dng_bw_levels(worker, &raw_info);
    llrawproc_worker_ensure_luts(worker, raw_info.black_level);

    double shared_lock_start = mlv_stage_timing_now();
    pthread_mutex_lock(&video->llrawproc_mutex);
    const double shared_lock_acquired = mlv_stage_timing_now();
    g_llrawproc_last_residual.snapshot_lock_wait_ms = (shared_lock_acquired - shared_lock_start) * 1000.0;
    if (!shared->fix_raw)
    {
        pthread_mutex_unlock(&video->llrawproc_mutex);
        g_llrawproc_last_shared_lock_ms = (mlv_stage_timing_now() - shared_lock_start) * 1000.0;
        g_llrawproc_last_total_ms = (mlv_stage_timing_now() - apply_start) * 1000.0;
        if (using_stack_worker) llrawproc_free_worker_state(worker);
        return 1;
    }

    /* Dark frame: only safe if its dimensions match the override. */
    if (!df_init(video))
    {
        if (llrawproc_worker_sync_dark_frame_copy(worker, shared)
         && worker->dark_frame_data_copy
         && worker->dark_frame_size == raw_image_size)
        {
            apply_dark_frame_outside_lock = 1;
            dark_frame_data_for_subtraction = worker->dark_frame_data_copy;
            dark_frame_size_for_subtraction = worker->dark_frame_size;
            dark_frame_black_level = worker->dark_frame_hdr_copy.black_level;
        }
        /* If the dark frame size doesn't match the scaled buffer, we
         * can't apply it at scale — bail and let the caller fall back. */
        else if (worker->dark_frame_size != 0)
        {
            pthread_mutex_unlock(&video->llrawproc_mutex);
            g_llrawproc_last_shared_lock_ms = (mlv_stage_timing_now() - shared_lock_start) * 1000.0;
            g_llrawproc_last_total_ms = (mlv_stage_timing_now() - apply_start) * 1000.0;
            if (using_stack_worker) llrawproc_free_worker_state(worker);
            return 0;
        }
    }

    diso_validity = shared->diso_validity;
    dual_iso_mode = shared->dual_iso;
    diso1 = shared->diso1;
    diso2 = shared->diso2;
    diso_averaging = shared->diso_averaging;
    if (!isolated_analysis
        && shared->diso_playback_force_mean23 != 0
        && !dualiso_playback_mean23_override_disabled_via_env())
    {
        diso_averaging = 1; /* DISOI_MEAN23 */
    }
    diso_alias_map = shared->diso_alias_map;
    diso_frblending = shared->diso_frblending;
    /* Phase E5 scale-aware downgrade: see note in applyLLRawProcObject. */
    if (!isolated_analysis
        && !dualiso_playback_alias_map_downgrade_disabled_via_env())
    {
        if (shared->diso_playback_force_disable_alias_map != 0)
        {
            diso_alias_map = 0;
        }
    }
    worker_diso_pattern = shared->diso_pattern;
    worker_diso_auto_correction = shared->diso_auto_correction;
    worker_diso_ev_correction = shared->diso_ev_correction;
    worker_diso_black_delta = shared->diso_black_delta;
    worker->seeded_runtime_state = llrawproc_capture_shared_runtime_state(shared);
    if (isolated_analysis)
    {
        const llrawproc_runtime_state_t analysis_seed = llrawproc_analysis_seed(shared);
        worker_diso_pattern = analysis_seed.diso_pattern;
        worker_diso_auto_correction = analysis_seed.diso_auto_correction;
        worker_diso_ev_correction = analysis_seed.diso_ev_correction;
        worker_diso_black_delta = analysis_seed.diso_black_delta;
        worker->seeded_runtime_state = analysis_seed;
    }
    llrawproc_diso_phase_begin_locked(video, worker, 1, isolated_analysis);
    dark_frame_mode = shared->dark_frame;
    chroma_smooth_mode =
        llrawproc_analysis_chroma_smooth_method(shared->chroma_smooth,
                                                isolated_analysis);

    pthread_mutex_unlock(&video->llrawproc_mutex);
    {
        const double shared_lock_end = mlv_stage_timing_now();
        g_llrawproc_last_shared_lock_ms += (shared_lock_end - shared_lock_start) * 1000.0;
        g_llrawproc_last_residual.snapshot_locked_ms = (shared_lock_end - shared_lock_acquired) * 1000.0;
    }

    worker->diso_pattern = worker_diso_pattern;
    worker->diso_auto_correction = worker_diso_auto_correction;
    worker->diso_ev_correction = worker_diso_ev_correction;
    worker->diso_black_delta = worker_diso_black_delta;

    if (apply_dark_frame_outside_lock)
    {
        const double dark_frame_start = mlv_stage_timing_now();
        df_subtract_snapshot(dark_frame_data_for_subtraction,
                             dark_frame_size_for_subtraction,
                             dark_frame_black_level,
                             raw_info.bits_per_pixel,
                             raw_image_buff,
                             raw_image_size);
        g_llrawproc_subtracted_video = video;
        g_llrawproc_last_dark_frame_ms = (mlv_stage_timing_now() - dark_frame_start) * 1000.0;
    }

    int publish_auto_correction = 1;
    double dual_iso_ms = 0.0;
    double chroma_smooth_ms = 0.0;

    if (diso_validity && dual_iso_mode == 1)
    {
        /* Attempted: every early return below reports NOT_APPLIED. */
        g_llrawproc_last_dual_iso_outcome = LLRP_DUAL_ISO_OUTCOME_NOT_APPLIED;
        int restricted_lossless = (video->MLVI.videoClass & MLV_VIDEO_CLASS_FLAG_LJ92) && raw_info.white_level < 15000;
        uint16_t * dual_iso_failure_backup = NULL;
        if (restricted_lossless)
        {
            const double failure_backup_start = mlv_stage_timing_now();
            dual_iso_failure_backup =
                llrawproc_worker_capture_dual_iso_failure_backup(
                    worker,
                    raw_image_buff,
                    raw_image_size);
            if (!dual_iso_failure_backup)
            {
                if (original_bits_per_pixel < 14)
                {
                    undo_14bit(raw_image_buff,
                               raw_image_size,
                               original_bits_per_pixel);
                }
                if (using_stack_worker) llrawproc_free_worker_state(worker);
                return 0;
            }
            const double dual_iso_start = mlv_stage_timing_now();
            g_llrawproc_last_residual.failure_backup_ms =
                (dual_iso_start - failure_backup_start) * 1000.0;
            int low_iso = MIN(diso1, diso2);
            int high_iso = MAX(diso1, diso2);
            if (!scale_restricted_range(&raw_info,
                                        raw_image_buff,
                                        override_pixel_count,
                                        low_iso,
                                        high_iso))
            {
                if (original_bits_per_pixel < 14)
                {
                    undo_14bit(raw_image_buff,
                               raw_image_size,
                               original_bits_per_pixel);
                }
                llrawproc_restore_worker_runtime_state(
                    worker,
                    &worker->seeded_runtime_state);
                if (using_stack_worker) llrawproc_free_worker_state(worker);
                return 0;
            }
            llrawproc_worker_reset_dng_bw_levels(worker, &raw_info);
            dual_iso_ms += (mlv_stage_timing_now() - dual_iso_start) * 1000.0;
        }

        const double dual_iso_start = mlv_stage_timing_now();
        int explicit_auto_correction = 0;
        double explicit_ev_correction = worker->diso_ev_correction;
        int explicit_black_delta = worker->diso_black_delta;
        const int has_explicit_auto_match =
            (worker->diso_auto_correction < 0) &&
            (worker->diso_ev_correction != 1) &&
            (worker->diso_black_delta != -1);

        int * auto_correction_ptr = has_explicit_auto_match
            ? &explicit_auto_correction
            : &worker->diso_auto_correction;
        double * ev_correction_ptr = has_explicit_auto_match
            ? &explicit_ev_correction
            : &worker->diso_ev_correction;
        int * black_delta_ptr = has_explicit_auto_match
            ? &explicit_black_delta
            : &worker->diso_black_delta;

        publish_auto_correction = !has_explicit_auto_match;

        const int dual_iso_recon_core_ok =
            (flags & LLRP_WITH_DIMS_GPU_PLAYBACK_TEXTURE)
            ? (!isolated_analysis
               && llrawproc_with_dims_gpu_playback_texture(video,
                                                           raw_info,
                                                           raw_image_buff,
                                                           raw_image_size,
                                                           dark_frame_mode,
                                                           diso1,
                                                           diso2,
                                                           worker,
                                                           auto_correction_ptr,
                                                           ev_correction_ptr,
                                                           black_delta_ptr,
                                                           diso_averaging,
                                                           diso_alias_map,
                                                           diso_frblending,
                                                           chroma_smooth_mode,
                                                           llrawproc_threads))
            : diso_get_full20bit(raw_info,
                               raw_image_buff,
                               dark_frame_mode,
                               diso1,
                               diso2,
                               &worker->diso_pattern,
                               auto_correction_ptr,
                               ev_correction_ptr,
                               black_delta_ptr,
                               diso_averaging,
                               diso_alias_map,
                               diso_frblending,
                               chroma_smooth_mode,
                               isolated_analysis
                                   ? 0
                                   : processingPlaybackPreviewModeEnabled()
                                   ? ((video && video->playback_scale_factor_active > 0)
                                       ? video->playback_scale_factor_active
                                       : processingPlaybackPreviewScaleFactor())
                                   : 0,
                               llrawproc_threads,
                               &worker->diso_full20bit_scratch);
        dualiso_debug_get_full20bit_timing(
            &g_llrawproc_last_dual_iso_full20bit_timing);
        dual_iso_ms += (mlv_stage_timing_now() - dual_iso_start) * 1000.0;

        /* CPU-DUALISO-REDUCED-ISO-NOTCH-1: the CPU reduced route's recon takes the
         * reduced ISO-period notch the CUDA reduced route runs as its last kernel.
         * A scratch that cannot be grown fails the call like a failed recon. */
        int reduced_iso_notch_ok = 1;
        if (dual_iso_recon_core_ok
            && (flags & LLRP_WITH_DIMS_REDUCED_ISO_NOTCH)
            && !(flags & LLRP_WITH_DIMS_GPU_PLAYBACK_TEXTURE))
        {
            const double notch_start = mlv_stage_timing_now();
            reduced_iso_notch_ok = llrawproc_worker_reduced_iso_notch(worker,
                                                                      raw_image_buff,
                                                                      override_w,
                                                                      override_h);
            const double notch_ms = (mlv_stage_timing_now() - notch_start) * 1000.0;
            dual_iso_ms += notch_ms;
            if (reduced_iso_notch_ok)
            {
                __atomic_fetch_add(&g_llrawproc_reduced_iso_notch_frames, 1, __ATOMIC_RELAXED);
                __atomic_fetch_add(&g_llrawproc_reduced_iso_notch_micros,
                                   (uint64_t)(notch_ms * 1000.0 + 0.5), __ATOMIC_RELAXED);
            }
        }
        const int dual_iso_recon_ok = dual_iso_recon_core_ok && reduced_iso_notch_ok;

        if (!dual_iso_recon_ok)
        {
            if (dual_iso_failure_backup)
            {
                memcpy(raw_image_buff, dual_iso_failure_backup, raw_image_size);
            }
            if (original_bits_per_pixel < 14)
            {
                undo_14bit(raw_image_buff,
                           raw_image_size,
                           original_bits_per_pixel);
            }
            llrawproc_restore_worker_runtime_state(
                worker,
                &worker->seeded_runtime_state);
            g_llrawproc_last_dual_iso_ms = dual_iso_ms;
            g_llrawproc_last_total_ms =
                (mlv_stage_timing_now() - apply_start) * 1000.0;
            if (using_stack_worker)
            {
                llrawproc_free_worker_state(worker);
            }
            return 0;
        }
        g_llrawproc_last_dual_iso_outcome = LLRP_DUAL_ISO_OUTCOME_APPLIED;
        if (has_explicit_auto_match)
        {
            worker->diso_ev_correction = explicit_ev_correction;
            worker->diso_black_delta = explicit_black_delta;
        }

        {
            int bits_shift = 16 - raw_info.bits_per_pixel;
            worker->dng_black_level = raw_info.black_level << bits_shift;
            worker->dng_white_level = raw_info.white_level << bits_shift;
            worker->dng_bit_depth = 16;
        }

        llrawproc_worker_ensure_luts(worker, raw_info.black_level);
    }

    if (chroma_smooth_mode && dual_iso_mode != 1)
    {
        const double chroma_smooth_start = mlv_stage_timing_now();
        chroma_smooth(chroma_smooth_mode,
                      raw_image_buff,
                      override_w,
                      override_h,
                      raw_info.black_level,
                      raw_info.white_level,
                      worker->raw2ev,
                      worker->ev2raw,
                      &worker->chroma_smooth_scratch);
        chroma_smooth_ms += (mlv_stage_timing_now() - chroma_smooth_start) * 1000.0;
    }

    if (original_bits_per_pixel < 14 && dual_iso_mode != 1)
    {
        const double undo_14bit_start = mlv_stage_timing_now();
        undo_14bit(raw_image_buff, raw_image_size, video->RAWI.raw_info.bits_per_pixel);
        g_llrawproc_last_residual.make_14bit_ms += (mlv_stage_timing_now() - undo_14bit_start) * 1000.0;
    }

    const double publish_start = mlv_stage_timing_now();
    {
        const llrawproc_runtime_state_t runtime_state = llrawproc_capture_worker_runtime_state(worker);
        llrawproc_note_output_levels(video, &runtime_state);
        const int runtime_state_changed =
            !llrawproc_runtime_state_equal(&runtime_state,
                                           &worker->seeded_runtime_state,
                                           publish_auto_correction);
        const int publish = runtime_state_changed && !(flags & LLRP_WITH_DIMS_NO_PUBLISH);
        const int phase_saw = llrawproc_diso_phase_saw(worker);
        if (!isolated_analysis && (publish || phase_saw))
        {
            const double publish_lock_start = mlv_stage_timing_now();
            pthread_mutex_lock(&video->llrawproc_mutex);
            llrawproc_diso_phase_end_locked(video, worker, 1,
                publish && runtime_state.diso_pattern != worker->seeded_runtime_state.diso_pattern);
            if (publish) llrawproc_publish_worker_results(video, &runtime_state, publish_auto_correction);
            pthread_mutex_unlock(&video->llrawproc_mutex);
            g_llrawproc_last_publish_lock_ms += (mlv_stage_timing_now() - publish_lock_start) * 1000.0;
            g_llrawproc_last_shared_lock_ms += g_llrawproc_last_publish_lock_ms;
        }
        if (runtime_state_changed && (flags & LLRP_WITH_DIMS_NO_PUBLISH))
        {
            /* Estimates made on reduced data never reach the shared object
             * that exports and paused frames read; the next call reseeds
             * this worker from the shared state. A successful run's LUTs
             * stay valid (keyed on the black level), so they are kept
             * rather than rebuilt on the next frame. */
            llrawproc_restore_worker_runtime_levels(worker, &worker->seeded_runtime_state);
        }
    }

    g_llrawproc_last_dual_iso_ms = dual_iso_ms;
    g_llrawproc_last_chroma_smooth_ms = chroma_smooth_ms;
    {
        const double apply_end = mlv_stage_timing_now();
        g_llrawproc_last_residual.publish_ms = (apply_end - publish_start) * 1000.0;
        g_llrawproc_last_total_ms = (apply_end - apply_start) * 1000.0;
    }

    if (using_stack_worker)
    {
        llrawproc_free_worker_state(worker);
    }
    return 1;
}

double llrpGetLastSharedLockMilliseconds(void)
{
    return g_llrawproc_last_shared_lock_ms;
}

double llrpGetLastDualIsoRefineLockMilliseconds(void)
{
    return g_llrawproc_last_dualiso_refine_lock_ms;
}

double llrpGetLastPublishLockMilliseconds(void)
{
    return g_llrawproc_last_publish_lock_ms;
}

double llrpGetLastTotalMilliseconds(void)
{
    return g_llrawproc_last_total_ms;
}

double llrpGetLastDarkFrameMilliseconds(void)
{
    return g_llrawproc_last_dark_frame_ms;
}

double llrpGetLastVerticalStripesMilliseconds(void)
{
    return g_llrawproc_last_vertical_stripes_ms;
}

double llrpGetLastFocusPixelsMilliseconds(void)
{
    return g_llrawproc_last_focus_pixels_ms;
}

double llrpGetLastBadPixelsMilliseconds(void)
{
    return g_llrawproc_last_bad_pixels_ms;
}

double llrpGetLastPatternNoiseMilliseconds(void)
{
    return g_llrawproc_last_pattern_noise_ms;
}

double llrpGetLastPreDualIsoFixMilliseconds(void)
{
    return g_llrawproc_last_pre_dualiso_fix_ms;
}

int llrpGetLastPreDualIsoFixCompleted(void)
{
    return g_llrawproc_last_pre_dualiso_fix_completed;
}

/* PROD-TELEMETRY-DURATION-AS-PROOF-3: mlv_render_scaled_rgb16_v2 and
 * mlv_render_scaled_rgb16_from_raw (video_mlv.c) can render a frame via the
 * phase4b scaled-buffer path (applyLLRawProcObject_with_dims), which never
 * touches these thread-local statics -- so without an explicit reset at
 * each of those functions' per-frame entry points, a frame that does NOT
 * run the isolated pre-dualiso fix this call would still read the
 * completed flag (and ms value) left behind by an earlier frame on the
 * same render thread. */
void llrpResetLastPreDualIsoFixTelemetry(void)
{
    g_llrawproc_last_pre_dualiso_fix_ms = 0.0;
    g_llrawproc_last_pre_dualiso_fix_completed = 0;
}

/* CPU-DEBAYERED16-REUSE-PHASE3-RECON-1: a render that consumes another thread's
 * llrawproc output runs none here, so it clears this thread's last-run stage
 * timings (the per-stage getters below) instead of reporting an earlier frame's. */
void llrpResetLastRunTimingForCurrentThread(void)
{
    g_llrawproc_last_shared_lock_ms = 0.0;
    g_llrawproc_last_dualiso_refine_lock_ms = 0.0;
    g_llrawproc_last_publish_lock_ms = 0.0;
    g_llrawproc_last_total_ms = 0.0;
    g_llrawproc_last_dark_frame_ms = 0.0;
    g_llrawproc_subtracted_video = NULL;
    g_llrawproc_last_vertical_stripes_ms = 0.0;
    g_llrawproc_last_focus_pixels_ms = 0.0;
    g_llrawproc_last_bad_pixels_ms = 0.0;
    g_llrawproc_last_pattern_noise_ms = 0.0;
    g_llrawproc_last_dual_iso_ms = 0.0;
    g_llrawproc_last_dual_iso_outcome = LLRP_DUAL_ISO_OUTCOME_UNKNOWN;
    g_llrawproc_last_chroma_smooth_ms = 0.0;
    memset(&g_llrawproc_last_residual, 0, sizeof(g_llrawproc_last_residual));
    memset(&g_llrawproc_last_dual_iso_gpu_split, 0, sizeof(g_llrawproc_last_dual_iso_gpu_split));
    llrawproc_reset_dual_iso_full20bit_timing();
    llrpResetLastPreDualIsoFixTelemetry();
}

/* CPU-DUALISO-PREVIEW-SCALE-VERIFY-1 r3: every record the reset above clears.
 * A thread that ran the llrawproc it then consumes saves them before the
 * consuming debayer's reset and restores them after (video_mlv.c,
 * mlvSaveLastDecodeAndLlrawprocTelemetryForCurrentThread). */
#define LLRP_LAST_RUN_TIMING(X) \
    X(double, g_llrawproc_last_shared_lock_ms) \
    X(double, g_llrawproc_last_dualiso_refine_lock_ms) \
    X(double, g_llrawproc_last_publish_lock_ms) \
    X(double, g_llrawproc_last_total_ms) \
    X(double, g_llrawproc_last_dark_frame_ms) \
    X(double, g_llrawproc_last_vertical_stripes_ms) \
    X(double, g_llrawproc_last_focus_pixels_ms) \
    X(double, g_llrawproc_last_bad_pixels_ms) \
    X(double, g_llrawproc_last_pattern_noise_ms) \
    X(double, g_llrawproc_last_dual_iso_ms) \
    X(int, g_llrawproc_last_dual_iso_outcome) \
    X(double, g_llrawproc_last_chroma_smooth_ms) \
    X(llrpResidualSubstageTiming_t, g_llrawproc_last_residual) \
    X(llrpDualIsoGpuSplitTiming_t, g_llrawproc_last_dual_iso_gpu_split) \
    X(dualiso_full20bit_timing_t, g_llrawproc_last_dual_iso_full20bit_timing) \
    X(double, g_llrawproc_last_pre_dualiso_fix_ms) \
    X(int, g_llrawproc_last_pre_dualiso_fix_completed)

typedef struct
{
#define LLRP_SAVED_LAST_RUN_RECORD(type, name) type name;
    LLRP_LAST_RUN_TIMING(LLRP_SAVED_LAST_RUN_RECORD)
#undef LLRP_SAVED_LAST_RUN_RECORD
} llrawproc_saved_last_run_timing_t;
static MLV_THREAD_LOCAL llrawproc_saved_last_run_timing_t g_llrawproc_saved_last_run_timing;

void llrpSaveLastRunTimingForCurrentThread(void)
{
#define LLRP_SAVE_LAST_RUN_RECORD(type, name) g_llrawproc_saved_last_run_timing.name = name;
    LLRP_LAST_RUN_TIMING(LLRP_SAVE_LAST_RUN_RECORD)
#undef LLRP_SAVE_LAST_RUN_RECORD
}

void llrpRestoreLastRunTimingForCurrentThread(void)
{
#define LLRP_RESTORE_LAST_RUN_RECORD(type, name) name = g_llrawproc_saved_last_run_timing.name;
    LLRP_LAST_RUN_TIMING(LLRP_RESTORE_LAST_RUN_RECORD)
#undef LLRP_RESTORE_LAST_RUN_RECORD
}

double llrpGetLastDualIsoMilliseconds(void)
{
    return g_llrawproc_last_dual_iso_ms;
}

int llrpGetLastDualIsoOutcome(void)
{
    return g_llrawproc_last_dual_iso_outcome;
}

double llrpGetLastChromaSmoothMilliseconds(void)
{
    return g_llrawproc_last_chroma_smooth_ms;
}

void llrpGetLastResidualSubstageTiming(llrpResidualSubstageTiming_t * timing)
{
    if (!timing) return;
    *timing = g_llrawproc_last_residual;
}

void llrpGetLastDualIsoGpuSplitTiming(llrpDualIsoGpuSplitTiming_t * timing)
{
    if (!timing) return;
    *timing = g_llrawproc_last_dual_iso_gpu_split;
}

void llrpGetLastDualIsoFull20bitTiming(dualiso_full20bit_timing_t * timing)
{
    if (!timing) return;
    *timing = g_llrawproc_last_dual_iso_full20bit_timing;
}

uint64_t llrpGetRunGenerationForCurrentThread(void)
{
    return g_llrawproc_run_generation;
}

void llrpGetDualIsoFull20bitTimingForRunSince(uint64_t generationAtFrameStart,
                                              dualiso_full20bit_timing_t * timing)
{
    if (!timing) return;
    if (g_llrawproc_run_generation != generationAtFrameStart)
    {
        *timing = g_llrawproc_last_dual_iso_full20bit_timing;
    }
    else
    {
        llrawproc_fill_unmeasured_full20bit_timing(timing);
    }
}

double llrpGetLastDualIsoPreviewHistogramMilliseconds(void)
{
    return g_llrawproc_last_preview_histogram_ms;
}

double llrpGetLastDualIsoPreviewRegressionMilliseconds(void)
{
    return g_llrawproc_last_preview_regression_ms;
}

double llrpGetLastDualIsoPreviewRowscaleMilliseconds(void)
{
    return g_llrawproc_last_preview_rowscale_ms;
}

void llrpResetDebugPixelMapCopyCount(void)
{
    g_llrawproc_debug_pixel_map_copy_count = 0;
}

uint64_t llrpGetDebugPixelMapCopyCount(void)
{
    return g_llrawproc_debug_pixel_map_copy_count;
}

void llrpResetDebugRunCount(void)
{
    g_llrawproc_debug_run_count = 0;
}

uint64_t llrpGetDebugRunCount(void)
{
    return g_llrawproc_debug_run_count;
}

void llrpResetDebugDarkFrameCopyCount(void)
{
    g_llrawproc_debug_dark_frame_copy_count = 0;
}

uint64_t llrpGetDebugDarkFrameCopyCount(void)
{
    return g_llrawproc_debug_dark_frame_copy_count;
}

void llrpResetDebugRuntimePublishCount(void)
{
    g_llrawproc_debug_runtime_publish_count = 0;
}

uint64_t llrpGetDebugRuntimePublishCount(void)
{
    return g_llrawproc_debug_runtime_publish_count;
}

/* Detect focus dot fix mode according to RAWC block info (binning + skipping) and camera ID
   Return value 0 = off, 1 = On, 2 = CropRec */
int llrpDetectFocusDotFixMode(mlvObject_t * video)
{
    switch(video->IDNT.cameraModel)
    {
        case 0x80000331: // EOSM
        case 0x80000355: // EOSM2
        case 0x80000346: // 100D
        case 0x80000301: // 650D
        case 0x80000326: // 700D
            if(video->RAWC.blockType[0])
            {
                int sampling_x = video->RAWC.binning_x + video->RAWC.skipping_x;
                int sampling_y = video->RAWC.binning_y + video->RAWC.skipping_y;
                if( (video->RAWI.raw_info.height < 900) && !(sampling_y == 5 && sampling_x == 3) )
                {
                    return 2;
                }
            }
            return 1;

        default: // All other cameras
            return 0;
    }
}

/* LLRawProcObject variable handling */
int llrpGetFixRawMode(mlvObject_t * video)
{
    return video->llrawproc->fix_raw;
}

void llrpSetFixRawMode(mlvObject_t * video, int value)
{
    video->llrawproc->fix_raw = value;
}

int llrpGetVerticalStripeMode(mlvObject_t * video)
{
    return video->llrawproc->vertical_stripes;
}

void llrpSetVerticalStripeMode(mlvObject_t * video, int value)
{
    video->llrawproc->vertical_stripes = value;
}

void llrpComputeStripesOn(mlvObject_t * video)
{
    pthread_mutex_lock(&video->llrawproc_mutex);
    video->llrawproc->compute_stripes = 1;
    pthread_mutex_unlock(&video->llrawproc_mutex);
}

int llrpGetFocusPixelMode(mlvObject_t * video)
{
    return video->llrawproc->focus_pixels;
}

void llrpSetFocusPixelMode(mlvObject_t * video, int value)
{
    video->llrawproc->focus_pixels = value;
}

int llrpGetFocusPixelInterpolationMethod(mlvObject_t * video)
{
    return video->llrawproc->fpi_method;
}

void llrpSetFocusPixelInterpolationMethod(mlvObject_t * video, int value)
{
    video->llrawproc->fpi_method = value;
}

int llrpGetBadPixelMode(mlvObject_t * video)
{
    return video->llrawproc->bad_pixels;
}

void llrpSetBadPixelMode(mlvObject_t * video, int value)
{
    video->llrawproc->bad_pixels = value;
}

int llrpGetBadPixelSearchMethod(mlvObject_t *video)
{
    return video->llrawproc->bps_method;
}

void llrpSetBadPixelSearchMethod(mlvObject_t * video, int value)
{
    video->llrawproc->bps_method = value;
}

int llrpGetBadPixelInterpolationMethod(mlvObject_t * video)
{
    return video->llrawproc->bpi_method;
}

void llrpSetBadPixelInterpolationMethod(mlvObject_t * video, int value)
{
    video->llrawproc->bpi_method = value;
}

int llrpGetChromaSmoothMode(mlvObject_t * video)
{
    return video->llrawproc->chroma_smooth;
}

void llrpSetChromaSmoothMode(mlvObject_t * video, int value)
{
    video->llrawproc->chroma_smooth = value;
}

int llrpGetPatternNoiseMode(mlvObject_t * video)
{
    return video->llrawproc->pattern_noise;
}

void llrpSetPatternNoiseMode(mlvObject_t * video, int value)
{
    video->llrawproc->pattern_noise = value;
}

int llrpGetDeflickerTarget(mlvObject_t * video)
{
    return video->llrawproc->deflicker_target;
}

void llrpSetDeflickerTarget(mlvObject_t * video, int value)
{
    video->llrawproc->deflicker_target = value;
}

int llrpGetDualIsoMode(mlvObject_t * video)
{
    return video->llrawproc->dual_iso;
}

void llrpSetDualIsoMode(mlvObject_t * video, int value)
{
    /* r3 (adversary 9a8772dd A3): 1 (full) and 2 (preview) are the only modes; any other value is off (0) for every reader. */
    video->llrawproc->dual_iso = (value == 1 || value == 2) ? value : 0;
}

int llrpGetDualIsoInterpolationMethod(mlvObject_t * video)
{
    return video->llrawproc->diso_averaging;
}

void llrpSetDualIsoInterpolationMethod(mlvObject_t * video, int value)
{
    video->llrawproc->diso_averaging = value;
}

int llrpGetDualIsoPlaybackForceMean23(mlvObject_t * video)
{
    return video->llrawproc->diso_playback_force_mean23;
}

void llrpSetDualIsoPlaybackForceMean23(mlvObject_t * video, int value)
{
    video->llrawproc->diso_playback_force_mean23 = value ? 1 : 0;
}

int llrpGetDualIsoAliasMapMode(mlvObject_t * video)
{
    return video->llrawproc->diso_alias_map;
}

void llrpSetDualIsoAliasMapMode(mlvObject_t * video, int value)
{
    video->llrawproc->diso_alias_map = value;
}

int llrpGetDualIsoFullResBlendingMode(mlvObject_t * video)
{
    return video->llrawproc->diso_frblending;
}

void llrpSetDualIsoFullResBlendingMode(mlvObject_t * video, int value)
{
    video->llrawproc->diso_frblending = value;
}

int llrpGetDualIsoPlaybackForceDisableAliasMap(mlvObject_t * video)
{
    return video->llrawproc->diso_playback_force_disable_alias_map;
}

void llrpSetDualIsoPlaybackForceDisableAliasMap(mlvObject_t * video, int value)
{
    video->llrawproc->diso_playback_force_disable_alias_map = value ? 1 : 0;
}

void llrpSetDualIsoPlaybackRuntimeState(mlvObject_t * video,
                                        int mode,
                                        int interpolation,
                                        int alias_map,
                                        int fullres_blending,
                                        int playback_force_mean23,
                                        int playback_force_disable_alias_map)
{
    if (!video || !video->llrawproc) return;

    pthread_mutex_lock(&video->llrawproc_mutex);
    video->llrawproc->dual_iso = (mode == 1 || mode == 2) ? mode : 0;   /* r3 A3: as llrpSetDualIsoMode */
    video->llrawproc->diso_averaging = interpolation;
    video->llrawproc->diso_alias_map = alias_map;
    video->llrawproc->diso_frblending = fullres_blending;
    video->llrawproc->diso_playback_force_mean23 =
        playback_force_mean23 ? 1 : 0;
    video->llrawproc->diso_playback_force_disable_alias_map =
        playback_force_disable_alias_map ? 1 : 0;
    pthread_mutex_unlock(&video->llrawproc_mutex);
}

int llrpGetDualIsoValidity(mlvObject_t * video)
{
    return video->llrawproc->diso_validity;
}

void llrpSetDualIsoValidity(mlvObject_t * video, int diso_force)
{
    int iso1 = (int)video->EXPO.isoValue;

    if (iso1 < 100)
    {
        iso1 = 100;
    }

    if (diso_force)
    {
        video->llrawproc->diso_validity = DISO_FORCED;

        video->llrawproc->diso1 = iso1;
        video->llrawproc->diso2 = iso1;
    }
    else if (video->DISO.blockType[0] && video->DISO.dualMode)
    {
        video->llrawproc->diso_validity = DISO_VALID;

        int iso2 = (int)video->DISO.isoValue;

        if (iso2 < 0)
        {
            if (iso2 < -6)
            {
                iso2 = iso1 / pow(2, ABS(iso2) - 6);
            }
            else
            {
                iso2 = iso1 * pow(2, ABS(7 + iso2));
            }

            iso2 = COERCE(iso2, 100, 3200);
        }
        else if ((iso2 >= 0) && (iso2 < 100))
        {
            iso2 = iso1 * pow(2, iso2) / (iso1 / 100);
        }

        video->llrawproc->diso1 = iso1;
        video->llrawproc->diso2 = iso2;
    }
    else
    {
        video->llrawproc->diso_validity = DISO_INVALID;
    }
}

int llrpHQDualIso(mlvObject_t * video)
{
    return (video->llrawproc->dual_iso == 1) && video->llrawproc->diso_validity && (llrpGetFixRawMode(video));
}

/* Seed shared->diso_pattern from a FULL-RESOLUTION raw frame when it is still
 * unseeded (0). The scaled (reduced-resolution) playback recon detects the
 * dual-ISO bright/dark row pattern from the data it is handed; on 8x/4x
 * downsampled data that detection is unreliable (the row distinction is
 * averaged away), so on the cold pass — before any full-res render has seeded
 * the pattern, e.g. the processed8 prefetch worker reconstructing scaled frames
 * at play start — it mis-detects and emits the green-dropped "x8 cold pink".
 * Detecting once from the full-res raw (row pattern intact) and publishing the
 * SAME negative -1..-4 encoding that diso_get_full20bit / diso_get_preview both
 * consume gives the scaled recon a correct seed. diso_check=1 is detect-only and
 * READ-ONLY on raw_full. No-op when not dual-ISO, already seeded, or detection
 * fails — so it can only improve, never regress (and never returns failure to a
 * caller, unlike the reverted defer guard). */
void llrpEnsureDualIsoPatternSeeded(mlvObject_t * video, uint16_t * raw_full, int full_w, int full_h)
{
    if (!video || !video->llrawproc || !raw_full) return;
    llrawprocObject_t * shared = video->llrawproc;
    if (!shared->fix_raw || !shared->diso_validity || shared->dual_iso != 1) return;
    if (shared->diso_pattern != 0) return;
    if (full_w <= 0 || full_h <= 0 || full_w > 65535 || full_h > 65535) return;

    int detected = 0;
    if (diso_get_preview(raw_full,
                         (uint16_t)full_w,
                         (uint16_t)full_h,
                         (int32_t)video->RAWI.raw_info.black_level,
                         (int32_t)video->RAWI.raw_info.white_level,
                         &detected,
                         1 /* diso_check: detect-only, read-only on raw_full */,
                         NULL)
        && detected != 0)
    {
        pthread_mutex_lock(&video->llrawproc_mutex);
        if (shared->diso_pattern == 0)
        {
            shared->diso_pattern = detected;
            llrawproc_diso_phase_stop_locked(shared);
        }
        pthread_mutex_unlock(&video->llrawproc_mutex);

        static int s_log_diso_seed = -1;
        if (s_log_diso_seed < 0)
        {
            const char * v = getenv("MLVAPP_LOG_DISO_SEED");
            s_log_diso_seed = (v && v[0] && v[0] != '0') ? 1 : 0;
        }
        if (s_log_diso_seed)
        {
            fprintf(stderr, "[DISO_SEED] seeded diso_pattern=%d from full-res %dx%d\n",
                    detected, full_w, full_h);
        }
    }
}

void llrpResetDngBWLevels(mlvObject_t * video)
{
    video->llrawproc->dng_bit_depth = video->RAWI.raw_info.bits_per_pixel;
    video->llrawproc->dng_black_level = video->RAWI.raw_info.black_level;
    video->llrawproc->dng_white_level = video->RAWI.raw_info.white_level;
}

void llrpResetFpmStatus(mlvObject_t * video)
{
    pthread_mutex_lock(&video->llrawproc_mutex);
    reset_fpm_status(&(video->llrawproc->focus_pixel_map), &(video->llrawproc->fpm_status));
    llrawproc_bump_focus_map_version(video->llrawproc);
    pthread_mutex_unlock(&video->llrawproc_mutex);
}

void llrpResetBpmStatus(mlvObject_t * video)
{
    pthread_mutex_lock(&video->llrawproc_mutex);
    reset_bpm_status(&(video->llrawproc->bad_pixel_map), &(video->llrawproc->bpm_status));
    llrawproc_bump_bad_map_version(video->llrawproc);
    pthread_mutex_unlock(&video->llrawproc_mutex);
}

/* dark frame stuff */
void llrpInitDarkFrameExtFileName(mlvObject_t * video, char * df_filename)
{
    pthread_mutex_lock(&video->llrawproc_mutex);
    const int changed = !video->llrawproc->dark_frame_filename
                     || strcmp(video->llrawproc->dark_frame_filename, df_filename) != 0;
    df_free_filename(video);
    df_init_filename(video, df_filename);
    if (changed) df_free(video);
    pthread_mutex_unlock(&video->llrawproc_mutex);
}

void llrpFreeDarkFrameExtFileName(mlvObject_t * video)
{
    pthread_mutex_lock(&video->llrawproc_mutex);
    const int changed = video->llrawproc->dark_frame_filename != NULL;
    df_free_filename(video);
    if (changed) df_free(video);
    pthread_mutex_unlock(&video->llrawproc_mutex);
}

int llrpGetDarkFrameMode(mlvObject_t * video)
{
    return video->llrawproc->dark_frame;
}

void llrpSetDarkFrameMode(mlvObject_t * video, int value)
{
    pthread_mutex_lock(&video->llrawproc_mutex);
    if (video->llrawproc->dark_frame != value)
    {
        video->llrawproc->dark_frame = value;
        df_free(video);
    }
    else
    {
        video->llrawproc->dark_frame = value;
    }
    pthread_mutex_unlock(&video->llrawproc_mutex);
}

int llrpGetDarkFrameExtStatus(mlvObject_t * video)
{
    if(video->llrawproc->dark_frame_filename) return 1;
    return 0;
}

int llrpGetDarkFrameIntStatus(mlvObject_t * video)
{
    if(video->DARK.blockType[0]) return 1;
    return 0;
}

int llrpValidateExtDarkFrame(mlvObject_t * video, char * df_filename, char * error_message)
{
    return df_validate(video, df_filename, error_message);
}
