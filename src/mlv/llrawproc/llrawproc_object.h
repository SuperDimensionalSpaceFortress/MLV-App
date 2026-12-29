/*
 * Copyright (C) 2014 David Milligan
 * Copyright (C) 2017 Magic Lantern Team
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

#ifndef _llrawproc_object_h
#define _llrawproc_object_h

#include <sys/types.h>
#include <pthread.h>
#include "pixelproc.h"
#include "stripes.h"
#include "dualiso.h"
#include "patternnoise.h"
#include "../mlv.h"

typedef struct
{
    int diso_pattern;
    int diso_auto_correction;
    double diso_ev_correction;
    int diso_black_delta;
    int dng_bit_depth;
    int dng_black_level;
    int dng_white_level;
} llrawproc_runtime_state_t;

typedef struct
{
    pthread_t thread_id;
    int in_use;

    int * raw2ev;
    int * ev2raw;
    int32_t prev_black_level;
    pixel_map focus_pixel_map_copy;
    pixel_map bad_pixel_map_copy;
    uint32_t focus_pixel_map_version;
    uint32_t bad_pixel_map_version;
    uint16_t * dark_frame_data_copy;
    uint32_t dark_frame_size;
    uint32_t dark_frame_capacity;
    uint32_t dark_frame_version;
    mlv_dark_hdr_t dark_frame_hdr_copy;

    chroma_smooth_scratch_t chroma_smooth_scratch;
    pattern_noise_scratch_t pattern_noise_scratch;
    vertical_stripes_scratch_t vertical_stripes_scratch;
    dualiso_preview_scratch_t diso_preview_scratch;
    dualiso_full20bit_scratch_t diso_full20bit_scratch;
    uint16_t * dual_iso_failure_backup;
    size_t dual_iso_failure_backup_capacity_bytes;
    /* CPU-DUALISO-REDUCED-ISO-NOTCH-1: the reduced ISO notch's output (it cannot
     * run in place), grown on demand; capacity in samples. */
    uint16_t * reduced_iso_notch_scratch;
    size_t reduced_iso_notch_scratch_capacity;

    int diso_pattern;
    int diso_auto_correction;
    double diso_ev_correction;
    int diso_black_delta;

    int dng_bit_depth;
    int dng_black_level;
    int dng_white_level;
    llrawproc_runtime_state_t seeded_runtime_state;
} llrawprocWorkerState_t;

/* Low level raw processing object */
typedef struct
{
    /* flags */ 
    int fix_raw;          // apply raw fixes or not, 0 = do not apply, 1 = apply
    int vertical_stripes; // fix vertical stripes, 0 = do not fix", 1 = fix, 2 = compute stripes for every frame
    int compute_stripes;  // 0 = do not compute stripes, 1 = compute stripes
    int focus_pixels;     // fix focus pixels, 0 = do not fix, 1 = fix, 2 = generates focus pixel map for crop_rec mode
    int fpi_method;       // focus pixel interpolation method: 0 = mlvfs, 1 = raw2dng
    int fpm_status;       // focus pixel map status: 0 = not loaded, 1 = loaded, 2 = not exist
    int bad_pixels;       // fix bad pixels, 0 = do not fix, 1 = fix, 2 = force searching for every frame
    int bps_method;       // bad pixel search method: 0 = normal, 1 = aggresive
    int bpi_method;       // bad pixel interpolation method: 0 = mlvfs, 1 = raw2dng
    int bpm_status;       // bad pixel map status: 0 = not loaded, 1 = loaded, 2 = not exist, 3 = no bad pixels found
    int chroma_smooth;    // chroma smooth, 2 = cs2x2, 3 cs3x3, 5 = cs5x5
    int pattern_noise;    // fix pattern noise (0, 1)
    int deflicker_target; // deflicker value
    chroma_smooth_scratch_t chroma_smooth_scratch;
    pattern_noise_scratch_t pattern_noise_scratch;

    int diso_validity;    // Dual iso status:
                          // 0 = not valid (no DISO block found, can be older dual iso clip),
                          // 1 = forced (forced to be processed as dual iso when older dual iso clip w/o DISO block is loaded),
                          // 2 = valid (DISO block is found, means this is real dual iso clip)

    int dual_iso;         // use dualiso processing, 0 = do not use, 1 = full 20 bit processing, 2 = preview processing
    int diso1;
    int diso2;
    int diso_pattern;

    int diso_auto_correction; // 1 = match by ISO
                              // 2 = match by histogram
                              // negative values (-1, -2) are used to force auto correction

    double diso_ev_correction; // from -6 to 0, 1 = auto correct
    int diso_black_delta;      // from 0 to 100, -1 = auto correct

    int diso_averaging;   // dual iso interpolation method, 0 = amaze-edge, 1 = mean23
    /* Playback-only override: when non-zero, applyLLRawProcObject forces
     * the HQ recon (dual_iso == 1) to use mean23 instead of whatever the
     * receipt's diso_averaging selects. Cleared/restored automatically by
     * the GUI when playback stops, mirroring the rowscale-mode override at
     * platform/qt/DualIsoPlaybackPolicy.h. The receipt's authored value is
     * left untouched for paused/scrubbing/export. Diagnostic env var
     * MLVAPP_DISABLE_DUALISO_PLAYBACK_MEAN23_OVERRIDE bypasses the override
     * for A/B harness runs. */
    int diso_playback_force_mean23;
    int diso_alias_map;   // flag for Alias Map switchin on/off
    int diso_frblending;  // flag for Fullres Blending switching on/off
    /* Phase E5 playback-only override: when non-zero, applyLLRawProcObject
     * forces the HQ recon to skip alias_map suppression regardless of what
     * diso_alias_map selects. Set/cleared by the GUI when (a) playback is
     * active, (b) HQ recon would otherwise run, AND (c) the active playback
     * scale factor is >= 4. The 4x4 downsample is itself an anti-aliasing
     * operation, so alias_map produces diminishing returns at scale 4
     * while costing ~4-9 ms/frame. The receipt's authored value is left
     * untouched, so paused/scrubbing/export keep the user's intended
     * quality. Diagnostic env var MLVAPP_PLAYBACK_KEEP_ALIAS_MAP_AT_SCALE=1
     * disables the override at the GUI policy layer (see
     * platform/qt/DualIsoPlaybackPolicy.h) and the cached env-disable check
     * at llrawproc.c also short-circuits the per-frame fast-path. */
    int diso_playback_force_disable_alias_map;
    double playback_pre_dualiso_fix_ms;
    /* 1 when the pre-dual-ISO fix pass ran to its stop_before_dual_iso return for the current frame; reset with
     * playback_pre_dualiso_fix_ms. Proof that the pass ran, independent of the timer's resolution (a 1 ms
     * omp_get_wtime fallback can read a real, fast pass as 0.0 ms). */
    int playback_pre_dualiso_fix_completed;
    int dark_frame;       // flag for Dark Frame subtraction mode 0 = off, 1 = ext, 2 = int
    dualiso_preview_scratch_t diso_preview_scratch;
    dualiso_full20bit_scratch_t diso_full20bit_scratch;

    /* cDNG bit depth and black/white levels */
    int dng_bit_depth;
    int dng_black_level;
    int dng_white_level;

    /* external dark frame file name */
    char * dark_frame_filename;
    char * dark_frame_loaded_filename;
    int dark_frame_loaded_mode;
    /* external dark frame block header */
    mlv_dark_hdr_t dark_frame_hdr;
    /* external dark frame buffer pointer and its size */
    uint16_t * dark_frame_data;
    uint32_t dark_frame_size;
    uint32_t dark_frame_version;

    /* LUTs */
    int * raw2ev;
    int * ev2raw;
    
    /* used to check whether the black level has changed (for updating the LUTs) */
    int32_t prev_black_level;

    /* pixel maps */
    pixel_map focus_pixel_map;
    pixel_map bad_pixel_map;
    uint32_t focus_pixel_map_version;
    uint32_t bad_pixel_map_version;

    /* stripe corrections */
    stripes_correction stripe_corrections;

    /* Private sampler only. A nonzero correction mode pins an immutable
     * calibration, independent of previous frame analyses and DNG levels. */
    llrawproc_runtime_state_t analysis_calibration;

    /* A live run writes the match it found into the same diso_* fields that hold the calibration the clip asks for.
     * diso_found is the last match so written (valid when diso_found_published is set), and diso_requested is what the
     * fields held before it. Only the four diso_* values count. */
    llrawproc_runtime_state_t diso_requested;
    llrawproc_runtime_state_t diso_found;
    int diso_found_published;

} llrawprocObject_t;

/* The four diso_* fields as they are now. */
static inline llrawproc_runtime_state_t llrawproc_shared_calibration(const llrawprocObject_t *shared)
{
    const llrawproc_runtime_state_t now = { shared->diso_pattern, shared->diso_auto_correction,
                                            shared->diso_ev_correction, shared->diso_black_delta, 0, 0, 0 };
    return now;
}

/* Whether the fields still hold the match of a live run. Anything else was set since then: it is a request. */
static inline int llrawproc_shared_calibration_is_found(const llrawprocObject_t *shared)
{
    return shared->diso_found_published
        && shared->diso_pattern == shared->diso_found.diso_pattern
        && shared->diso_auto_correction == shared->diso_found.diso_auto_correction
        && shared->diso_ev_correction == shared->diso_found.diso_ev_correction
        && shared->diso_black_delta == shared->diso_found.diso_black_delta;
}

/* Called with llrawproc_mutex held: by a live run when it takes the fields and again before it writes its match, and by
 * llrpResetFpmStatus, which follows every edit. */
static inline void llrawproc_note_requested_calibration(llrawprocObject_t *shared)
{
    if (llrawproc_shared_calibration_is_found(shared)) return;
    shared->diso_requested = llrawproc_shared_calibration(shared);
    shared->diso_found_published = 0;
}

static inline llrawproc_runtime_state_t llrawproc_analysis_seed(const llrawprocObject_t *shared)
{
    /* Fast reconstruction uses the selected row pattern even when the HQ
     * sliders are disabled. A negative pattern is an earlier auto detection. */
    if (shared->dual_iso == 2)
    {
        const int fixed = shared->diso_pattern > 0 ? shared->diso_pattern : 0;
        const llrawproc_runtime_state_t fast = { fixed, -1, 1.0, -1, 0, 0, 0 };
        return fast;
    }
    if (shared->analysis_calibration.diso_auto_correction)
        return shared->analysis_calibration;
    /* A forced clip in HQ mode (diso_validity 1, dual_iso 1) has equal ISOs, so matching by ISO cannot merge it: it
     * starts from the calibration the clip asks for, never from the match a live run found, so the order of the runs
     * does not count. A negative pattern is always a detection. */
    if (shared->diso_validity == 1 && shared->dual_iso == 1)
    {
        llrawproc_runtime_state_t forced = llrawproc_shared_calibration_is_found(shared)
            ? shared->diso_requested
            : llrawproc_shared_calibration(shared);
        if (forced.diso_pattern < 0) forced.diso_pattern = 0;
        return forced;
    }
    const llrawproc_runtime_state_t automatic = { 0, -1, 1.0, -1, 0, 0, 0 };
    return automatic;
}

#endif
