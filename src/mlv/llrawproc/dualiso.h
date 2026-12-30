/*
 * Copyright (C) 2014 David Milligan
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

#ifndef _dualiso_h
#define _dualiso_h

#include <sys/types.h>
#include <stdint.h>
#include "../raw.h"

#if defined(_MSC_VER)
#define DUALISO_THREAD_LOCAL __declspec(thread)
#else
#define DUALISO_THREAD_LOCAL __thread
#endif

enum
{
    DUALISO_MIX_CURVE_CACHE_SLOTS = 4
};

enum
{
    DUALISO_FULL20_PATH_NONE = 0,
    DUALISO_FULL20_PATH_CPU_FULL20 = 1,
    DUALISO_FULL20_PATH_GPU_PREPARE = 2
};

enum
{
    DUALISO_FULL20_PATTERN_SOURCE_NONE = 0,
    DUALISO_FULL20_PATTERN_SOURCE_FRESH_AUTO = 1,
    DUALISO_FULL20_PATTERN_SOURCE_EXPLICIT_POSITIVE = 2,
    DUALISO_FULL20_PATTERN_SOURCE_CACHED_NEGATIVE = 3,
    DUALISO_FULL20_PATTERN_SOURCE_CACHED_NEGATIVE_REDETECTED = 4,
    DUALISO_FULL20_PATTERN_SOURCE_SPECIAL_AUTO_DETECT = 5,
    DUALISO_FULL20_PATTERN_SOURCE_SPECIAL_AUTO_DEFAULT = 6,
    DUALISO_FULL20_PATTERN_SOURCE_INVALID = 7,
    DUALISO_FULL20_PATTERN_SOURCE_CACHED_NEGATIVE_PREDICTED = 8
};

/* DUALISO-DIM-STRETCH-FROZEN-ROW-PHASE-1: the law a clip shows for its row pattern, that
 * is one step s and one offset o with index p (0..3, iso_patterns order) of camera frame n
 * = (o + s*n) mod 4. A vote is a distinct pair of camera frame number and MEASURED pattern:
 * one the full detector named and the frame was drawn with. So only a pattern that is new in the
 * cache votes: a clip that stands still learns no law and needs none.
 * It is as old as the first run that measured it, and a run is as old as the serial it drew at
 * its start, so it does not matter in which order runs end, also when two of them measure one
 * pair. The law is computed from the newest DUALISO_PHASE_VOTES votes of each source (full
 * resolution, reduced). It is trusted only from DUALISO_PHASE_VOTES_TRUSTED votes on, when
 * every one of them fits and nothing measured since the oldest one contradicts it: no vote of the
 * other source and no sight of either. As long as the source has less than DUALISO_PHASE_VOTES
 * votes, what was measured before the first one counts too. So one contradiction ends the trust at
 * once, until newer votes have pushed it out.
 * A sight is a pattern seen on a numbered frame that is no vote: the cheap probe confirmed the
 * cached one, a reader named one that was not used, or the picture was held in the place of another
 * frame. A sight only takes trust away; it never supports a law or picks between two steps.
 * The model keeps more votes than it uses: a run that ends late can make a vote older, and
 * then the next one in age counts again. That is exact for up to DUALISO_PHASE_VOTES_KEPT -
 * DUALISO_PHASE_VOTES runs of a clip at the same time. All zero = nothing learned. */
#define DUALISO_PHASE_VOTES 16
#define DUALISO_PHASE_VOTES_KEPT 64
#define DUALISO_PHASE_VOTES_TRUSTED 8
enum
{
    DUALISO_PHASE_SOURCE_FULL = 0,
    DUALISO_PHASE_SOURCE_REDUCED = 1
};
typedef struct
{
    uint64_t serial;       /* of the oldest run that measured it, counted over both sources */
    uint32_t camera_frame;
    int32_t pattern_index;
} dualiso_phase_vote_t;
typedef struct
{
    dualiso_phase_vote_t votes[2][DUALISO_PHASE_VOTES_KEPT]; /* [source], oldest first */
    int count[2];
    uint64_t last_serial;  /* the caller draws ++last_serial at the start of a run */
    uint64_t sights[4][4]; /* [step][offset]: serial of the newest sight of either source that gives the step this offset, 0 = none */
} dualiso_phase_model_t;

typedef struct
{
    struct histogram * histograms[4];
    int * data_x;
    int * data_y;
    double * data_w;
    size_t data_capacity;
    uint16_t * output_image;
    size_t output_capacity;
    double last_histogram_ms;
    double last_regression_ms;
    double last_rowscale_ms;
} dualiso_preview_scratch_t;

typedef struct dualiso_full20bit_scratch
{
    uint32_t * raw_buffer_32;
    uint32_t * dark;
    uint32_t * bright;
    uint32_t * fullres;
    uint32_t * halfres;
    uint32_t * fullres_smooth;
    uint32_t * halfres_smooth;
    uint16_t * overexposed;
    uint16_t * alias_map;
    uint16_t * over_aux;
    int * ev_raw2ev;
    float * ev_raw2ev_float;
    int * ev2raw_0;
    double * mix_curve[DUALISO_MIX_CURVE_CACHE_SLOTS];
    float * mix_curve_float[DUALISO_MIX_CURVE_CACHE_SLOTS];
    size_t pixel_capacity;
    size_t ev_raw2ev_capacity;
    size_t ev_raw2ev_float_capacity;
    size_t ev2raw_capacity;
    int ev_lut_valid;
    int ev_lut_float_valid;
    int ev_lut_black;
    int ev_lut_white;
    /* DUALISO-CONFIGURE-CACHE-1 (sol r6 B3): a stamp from dualiso_next_lut_stamp(), taken whenever the table behind
     * it is about to be rewritten, so the GPU backend can tell a rewrite at the same address from no change. */
    uint64_t ev_lut_generation;
    uint64_t mix_curve_generation[DUALISO_MIX_CURVE_CACHE_SLOTS];
    uint64_t fullres_curve_float_as_double_generation;
    size_t mix_curve_capacity[DUALISO_MIX_CURVE_CACHE_SLOTS];
    size_t mix_curve_float_capacity[DUALISO_MIX_CURVE_CACHE_SLOTS];
    int mix_curve_valid[DUALISO_MIX_CURVE_CACHE_SLOTS];
    int mix_curve_float_valid[DUALISO_MIX_CURVE_CACHE_SLOTS];
    uint32_t mix_curve_last_black[DUALISO_MIX_CURVE_CACHE_SLOTS];
    uint32_t mix_curve_last_white[DUALISO_MIX_CURVE_CACHE_SLOTS];
    double mix_curve_last_corr_ev[DUALISO_MIX_CURVE_CACHE_SLOTS];
    double mix_curve_last_overlap[DUALISO_MIX_CURVE_CACHE_SLOTS];
    uint64_t mix_curve_last_used[DUALISO_MIX_CURVE_CACHE_SLOTS];
    uint64_t mix_curve_use_counter;
    double * fullres_curve;
    float * fullres_curve_float;
    double * fullres_curve_float_as_double;
    size_t fullres_curve_capacity;
    size_t fullres_curve_float_capacity;
    size_t fullres_curve_float_as_double_capacity;
    int fullres_curve_valid;
    int fullres_curve_float_valid;
    int fullres_curve_float_as_double_valid;
    int fullres_curve_black;
    int fullres_curve_float_black;
    int fullres_curve_float_as_double_black;

    int * histogram_match_dark;
    int * histogram_match_bright;
    int * histogram_match_tmp;
    int * histogram_match_hi_dark;
    int * histogram_match_hi_bright;
    size_t histogram_match_pixel_capacity;
    size_t histogram_match_sample_capacity;
    size_t histogram_match_highlight_capacity;

    int * identify_histograms;
    size_t identify_histogram_capacity;

    int * amaze_squeezed;
    float ** amaze_rawData_rows;
    float ** amaze_red_rows;
    float ** amaze_green_rows;
    float ** amaze_blue_rows;
    float * amaze_rawData_storage;
    float * amaze_red_storage;
    float * amaze_green_storage;
    float * amaze_blue_storage;
    uint32_t * amaze_gray;
    uint8_t * amaze_edge_direction;
    int * amaze_startchunk_y;
    int * amaze_endchunk_y;
    void * amaze_thread_id;
    void * amaze_arguments;
    size_t amaze_squeezed_capacity;
    size_t amaze_rawData_row_capacity;
    size_t amaze_red_row_capacity;
    size_t amaze_green_row_capacity;
    size_t amaze_blue_row_capacity;
    size_t amaze_row_capacity;
    size_t amaze_row_width;
    size_t amaze_rawData_plane_cell_capacity;
    size_t amaze_red_plane_cell_capacity;
    size_t amaze_green_plane_cell_capacity;
    size_t amaze_blue_plane_cell_capacity;
    size_t amaze_plane_cell_capacity;
    size_t amaze_gray_capacity;
    size_t amaze_edge_direction_capacity;
    size_t amaze_pixel_capacity;
    size_t amaze_startchunk_y_capacity;
    size_t amaze_endchunk_y_capacity;
    size_t amaze_thread_id_capacity;
    size_t amaze_arguments_capacity;
    size_t amaze_thread_capacity;

    /* DUALISO-GPU-AMAZE-RECON-CUDA-1: u8[1<<20], 1 where the DOUBLE fullres curve
     * (build_fullres_curve) is above fullres_thr: the AMaZE edge pass's dark-row test.
     * Keyed on black; the generation is stamped on every rebuild. */
    uint8_t * amaze_fullres_mask;
    size_t amaze_fullres_mask_capacity;
    int amaze_fullres_mask_valid;
    int amaze_fullres_mask_black;
    uint64_t amaze_fullres_mask_generation;

    uint16_t * alias_aux;
    size_t alias_aux_capacity;

    /* CPU-S1-DUALISO-MIX-CHROMA-LEVER-2 K3: per-thread 2x2 chroma-smooth
     * rings (position rows, cell arrays, EV rows), reused across frames. */
    int * mix_chroma_ring;
    size_t mix_chroma_ring_capacity;

    /* DUALISO-DIM-STRETCH-FROZEN-ROW-PHASE-1, per frame. Caller in: the camera frame number, 1 in
     * phase_held when the clip names another frame than the one asked for, the serial of this run,
     * and phase_read, which asks the law of the clip under the lock of the clip and returns without
     * it: again == 0 sets phase_hint to the pattern the law predicts and notes the state of the law in
     * phase_changes, again != 0 clears the hint when that state has changed since. NULL = there is
     * no law to ask, and phase_hint is what the caller set. phase_moves = 1: the clip has shown more
     * than one row pattern, so the full detector looks at every frame the cheap probe can not read,
     * also where the hint changes nothing; a clip that stands still is spared that. The hint is used only for a frame that
     * the full detector does not name another pattern for, where a cached pattern would be kept
     * without a measurement. Resolver out: in phase_answer the pattern the full detector named and
     * the frame was drawn with, in phase_seen (bit 0..3 = index) every other pattern a reader named
     * on it: the cached one confirmed by the cheap probe, or one that was not used. A prediction
     * is never written to the cached pattern (*iso_pattern), so no later run can take it for a
     * measurement. Hint and answer: 0 = none, 1..4 = pattern index + 1. */
    int phase_hint;
    int phase_answer;
    int phase_seen;
    int phase_has_camera_frame;
    uint32_t phase_camera_frame;
    int phase_held;
    uint64_t phase_serial;
    void (*phase_read)(struct dualiso_full20bit_scratch * scratch, int again);
    void * phase_clip;       /* for phase_read, as phase_reduced and phase_changes */
    int phase_reduced;
    int phase_moves;
    uint64_t phase_changes;
} dualiso_full20bit_scratch_t;

typedef struct
{
    double total_ms;
    double pattern_ms;
    double noise_ms;
    double scratch_ms;
    double convert20_ms;
    double match_ms;
    double interp_ms;
    double interp_mean23_ms;
    double interp_amaze_ms;
    double interp_amaze_scratch_ms;
    double interp_amaze_clear_ms;
    double interp_amaze_squeeze_ms;
    double interp_amaze_rawdata_ms;
    double interp_amaze_demosaic_ms;
    double interp_amaze_demosaic_setup_ms;
    double interp_amaze_demosaic_create_ms;
    double interp_amaze_demosaic_join_ms;
    double interp_amaze_demosaic_worker_total_ms;
    double interp_amaze_demosaic_worker_max_ms;
    double interp_amaze_demosaic_worker_count;
    double interp_amaze_postprocess_ms;
    double interp_amaze_grayscale_ms;
    double interp_amaze_edge_init_ms;
    double interp_amaze_lut_ms;
    double interp_amaze_edge_direction_ms;
    double interp_amaze_edge_simd_batches;
    double interp_amaze_edge_allskip_batches;
    double interp_amaze_edge_mixed_batches;
    double interp_amaze_edge_fullsearch_batches;
    double interp_amaze_edge_fullsearch_pixels;
    double interp_amaze_edge_skip_pixels;
    double interp_amaze_edge_scalar_pixels;
    double interp_amaze_actual_interp_ms;
    double interp_border_ms;
    double fullres_ms;
    double mix_ms;
    double mix_curve_select_ms;
    double mix_curve_build_ms;
    double mix_curve_float_ms;
    double mix_ev_lut_ms;
    double mix_halfres_ms;
    double mix_halfres_avx2_bulk_ms;
    double mix_halfres_scalar_tail_ms;
    double mix_chroma_ms;
    double mix_chroma_copy_ms;
    double mix_chroma_fullres_ms;
    double mix_chroma_halfres_ms;
    double mix_chroma_horiz_probe_ms;
    double mix_chroma_vert_probe_ms;
    double mix_chroma_center_probe_ms;
    double mix_chroma_center_gather_probe_ms;
    double mix_chroma_center_arithmetic_probe_ms;
    double mix_chroma_center_store_probe_ms;
    double mix_chroma_center_store_r_probe_ms;
    double mix_chroma_center_store_b_probe_ms;
    double mix_chroma_center_store_r_lookup_probe_ms;
    double mix_chroma_center_store_b_lookup_probe_ms;
    double mix_chroma_center_average_probe_ms;
    double mix_chroma_center_non_average_probe_ms;
    double mix_chroma_center_non_average_choose_true_probe_ms;
    double mix_chroma_center_non_average_choose_false_probe_ms;
    double mix_chroma_center_write_both_count;
    double mix_chroma_center_write_r_only_count;
    double mix_chroma_center_write_b_only_count;
    double mix_chroma_center_write_none_count;
    double mix_chroma_center_use_average_count;
    double mix_chroma_center_choose_ev_lt_eh_count;
    double mix_chroma_halfres_center_probe_ms;
    double mix_chroma_halfres_center_gather_probe_ms;
    double mix_chroma_halfres_center_arithmetic_probe_ms;
    double mix_chroma_halfres_center_store_probe_ms;
    double mix_chroma_halfres_center_store_r_probe_ms;
    double mix_chroma_halfres_center_store_b_probe_ms;
    double mix_chroma_halfres_center_store_r_lookup_probe_ms;
    double mix_chroma_halfres_center_store_b_lookup_probe_ms;
    double mix_chroma_halfres_center_store_r_low_clamp_count;
    double mix_chroma_halfres_center_store_b_low_clamp_count;
    double mix_chroma_halfres_center_store_r_high_clamp_count;
    double mix_chroma_halfres_center_store_b_high_clamp_count;
    double mix_chroma_halfres_center_average_probe_ms;
    double mix_chroma_halfres_center_non_average_probe_ms;
    double mix_chroma_halfres_center_non_average_choose_true_probe_ms;
    double mix_chroma_halfres_center_non_average_choose_false_probe_ms;
    double mix_chroma_halfres_center_non_average_write_r_probe_ms;
    double mix_chroma_halfres_center_non_average_write_b_probe_ms;
    double mix_chroma_halfres_center_non_average_write_both_probe_ms;
    double mix_chroma_halfres_center_write_both_count;
    double mix_chroma_halfres_center_write_r_only_count;
    double mix_chroma_halfres_center_write_b_only_count;
    double mix_chroma_halfres_center_write_none_count;
    double mix_chroma_halfres_center_use_average_count;
    double mix_chroma_halfres_center_choose_ev_lt_eh_count;
    double mix_alias_map_ms;
    double mix_alias_map_setup_ms;
    double mix_alias_map_init_ms;
    double mix_alias_map_copy_ms;
    double mix_alias_map_filter_ms;
    double mix_alias_map_gaussian_ms;
    double mix_alias_map_grayscale_ms;
    double mix_overexposed_ms;
    double final_blend_setup_ms;
    double final_blend_row_kernel_ms;
    double final_blend_raw2ev_gather_probe_ms;
    double final_blend_fullres_curve_gather_probe_ms;
    double final_blend_ev2raw_store_probe_ms;
    double final_blend_arithmetic_probe_ms;
    double final_blend_overexposed_density;
    double final_blend_cap_clamp_pct;
    double final_blend_f_near_0_pct;
    double final_blend_f_near_1_pct;
    double final_blend_ms;
    double convert16_ms;
    double other_ms;
    double mix_curve_corr_ev;
    double mix_curve_overlap;
    int mix_chroma_probe_mode;
    int mix_chroma_probe_stage;
    int mix_halfres_probe_mode;
    int final_blend_probe_mode;
    int mix_curve_rebuilt;
    int mix_curve_global_hit;
    int path_kind;
    int input_width;
    int input_height;
    int playback_preview_scale_factor;
    int pattern_initial;
    int pattern_resolved;
    int pattern_source;
    int pattern_result;
    int phase_verify_enabled;
    int phase_probe_attempted;
    int phase_probe_succeeded;
    int phase_probe_decisive;
    int phase_probe_redetected;
    int phase_cached_pattern;
    int phase_implied_pattern;
    int interp_method;
    int use_alias_map;
    int use_fullres;
    /* CPU-S1-DUALISO-MIX-CHROMA-LEVER-2: 1 when this frame's matched-source
     * 2x2 smooth ran the AVX2 kernel (venue proof of the path taken). */
    int mix_chroma_avx2_used;
    int threads;
    int valid;
} dualiso_full20bit_timing_t;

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
    int reduced_iso_notch;
    /* DUALISO-CONFIGURE-CACHE-1 (sol r6 B3): changes whenever the contents behind raw2ev, ev2raw, mix_curve,
     * fullres_curve or randn05 are rewritten; never 0 when produced by diso_prepare_gpu_recon_state. */
    uint64_t lut_generation;
    /* DUALISO-GPU-AMAZE-RECON-CUDA-1: set only when interp_method == 0 (AMaZE), which only the
     * export prepare (diso_prepare_gpu_export_recon_state) and the mode-2 state capture produce.
     * The CPU AMaZE plane stage's output (after the clamp): plane row r starts at
     * plane + r * amaze_plane_stride floats, amaze_plane_rows rows; amaze_squeezed[height] maps a
     * frame row to its plane row (every entry >= 0); amaze_fullres_mask is u8[1<<20]. The pointers
     * are the worker scratch's and stay valid until that scratch is next used. */
    const float * amaze_red;
    const float * amaze_green;
    const float * amaze_blue;
    const int * amaze_squeezed;
    int amaze_plane_stride;
    int amaze_plane_rows;
    const uint8_t * amaze_fullres_mask;
    uint64_t amaze_fullres_mask_generation;
} dualiso_gpu_recon_state_t;

#ifdef __cplusplus
extern "C" {
#endif

extern DUALISO_THREAD_LOCAL dualiso_full20bit_timing_t g_dualiso_full20bit_timing;

int diso_get_preview(uint16_t * image_data, uint16_t width, uint16_t height, int32_t black, int32_t white, int * iso_pattern, int diso_check, dualiso_preview_scratch_t * scratch);
int diso_get_full20bit(struct raw_info raw_info, uint16_t * image_data, int dark_frame, int iso1, int iso2, int * iso_pattern, int * auto_correction, double * ev_correction, int * black_delta, int interp_method, int use_alias_map, int use_fullres, int chroma_smooth_method, int playback_preview_scale_factor, int threads, dualiso_full20bit_scratch_t * scratch);
int diso_prepare_gpu_recon_state(struct raw_info raw_info, uint16_t * image_data, int dark_frame, int iso1, int iso2, int * iso_pattern, int * auto_correction, double * ev_correction, int * black_delta, int interp_method, int use_alias_map, int use_fullres, int chroma_smooth_method, int playback_preview_scale_factor, int threads, dualiso_full20bit_scratch_t * scratch, dualiso_gpu_recon_state_t * state);
/* DUALISO-GPU-AMAZE-RECON-CUDA-1: the EXPORT prepare. Mean23 (and AMaZE with admit_amaze == 0) is
 * exactly diso_prepare_gpu_recon_state. AMaZE with admit_amaze != 0 runs the CPU prefix of
 * diso_get_full20bit verbatim (convert_to_20bit + match_exposures on the scratch) and the CPU
 * AMaZE plane stage, and returns a state with interp_method 0 and the amaze_* fields set.
 * Playback never calls it: diso_prepare_gpu_recon_state still refuses AMaZE. */
int diso_prepare_gpu_export_recon_state(struct raw_info raw_info, uint16_t * image_data, int dark_frame, int iso1, int iso2, int * iso_pattern, int * auto_correction, double * ev_correction, int * black_delta, int interp_method, int use_alias_map, int use_fullres, int chroma_smooth_method, int playback_preview_scale_factor, int threads, int admit_amaze, dualiso_full20bit_scratch_t * scratch, dualiso_gpu_recon_state_t * state);
void free_dualiso_full20bit_scratch(dualiso_full20bit_scratch_t * scratch);
int dualiso_debug_get_last_gpu_recon_state(dualiso_gpu_recon_state_t * state);
void dualiso_debug_reset_last_gpu_recon_state(void);
/* 0 = off, 1 = capture the Mean23 GPU state (playback, verify export), 2 = also capture an
 * AMaZE state with its planes (DUALISO-GPU-AMAZE-RECON-CUDA-1: a verify-mode export only). */
void dualiso_debug_set_gpu_recon_state_capture_enabled(int enabled);
void dualiso_debug_reset_phase_verify_env_cache(void);
/* Test-only: hook(place) runs on the resolving thread when a cached row pattern is checked, with no
 * lock held: place 0 = before the frame is looked at, 1 = between taking the pattern of the clip's
 * law and drawing the frame with it (only a frame that would be drawn with it comes there).
 * NULL (the default) = none. */
typedef void (*dualiso_phase_test_hook_t)(int place);
void dualiso_debug_set_phase_test_hook(dualiso_phase_test_hook_t hook);
/* Test-only: 1 = there is no memory for the histograms of the probe and the full detector, 0 (the default) = there is. */
void dualiso_debug_set_identify_storage_fails(int fails);
/* The row-pattern law (dualiso_phase_model_t), source = DUALISO_PHASE_SOURCE_*: vote with the
 * serial of the run and its measured pattern index 0..3, known = this source has voted for
 * that pair before (the model itself forgets old ones); returns 1 when the votes have changed.
 * sight: that pattern was seen on that frame,
 * and it is no vote. allowed returns the patterns that fit
 * the law on that frame (bit 0..3 = index), 0 = there is no trusted law. More than one bit is
 * set when the votes fit steps that differ on that frame. predict returns the pattern index + 1
 * when it is the only one, else 0. ask is predict for a frame that is to be drawn: whatever the
 * votes say, it returns 0 unless one single trusted step also explains the last frame that showed
 * each of the four patterns (shown[index] = camera frame + 1, 0 = none; the cached pattern is one of
 * them), what was measured on that frame, and what was measured on the nearest measured frames, that
 * is up to DUALISO_PHASE_VOTES_TRUSTED of them on each side of it.
 * measured has one entry per camera frame from first on, bits as diso_phase_measured. */
int dualiso_phase_model_vote(dualiso_phase_model_t * model, int source, uint64_t serial, uint32_t camera_frame,
                             int pattern_index, int known);
void dualiso_phase_model_sight(dualiso_phase_model_t * model, uint64_t serial, uint32_t camera_frame, int pattern_index);
int dualiso_phase_model_allowed(const dualiso_phase_model_t * model, int source, uint32_t camera_frame);
int dualiso_phase_model_predict(const dualiso_phase_model_t * model, int source, uint32_t camera_frame);
int dualiso_phase_model_ask(const dualiso_phase_model_t * model, int source, uint32_t camera_frame, const uint64_t shown[4],
                            const uint16_t * measured, uint32_t first, uint64_t count);
/* 1 when the clip has shown more than one row pattern (shown as above). */
int dualiso_phase_clip_moves(const uint64_t shown[4]);

/* Test-only: counts how many times the HQ recon entered AMaZE (which == 0)
 * vs mean23 (which == 1) since the last reset. Used by pipeline tests to
 * verify the playback-mean23 override actually flipped the path without a
 * full pixel diff. Implemented as thread-local counters in dualiso.c. */
void dualiso_debug_note_hq_path(int which);
void dualiso_debug_reset_hq_path_counters(void);
unsigned long long dualiso_debug_hq_amaze_count(void);
unsigned long long dualiso_debug_hq_mean23_count(void);

/* Phase E5: thread-local counters for the alias_map and full-res blending
 * stages. Incremented when each stage is taken (use_alias_map != 0 /
 * use_fullres != 0) inside diso_get_full20bit. The reset peer is
 * dualiso_debug_reset_hq_path_counters above. Tests verify that the
 * scale-aware downgrade actually short-circuits these stages without
 * having to diff pixels against an alias_map-on reference. */
unsigned long long dualiso_debug_alias_map_taken_count(void);
unsigned long long dualiso_debug_fullres_blend_taken_count(void);
void dualiso_debug_reset_full20bit_timing(void);
void dualiso_debug_get_full20bit_timing(dualiso_full20bit_timing_t * timing);
int dualiso_mix_chroma_probe_mode(void);

/* PLAYBACK-CUDA-HONOUR-SCALE-1 r2: same-colour vertical notch on a
 * reconstructed Bayer16 frame. Every tap is the pixel's own Bayer colour (row
 * offsets 0, +-2, +-4, +-6 in the same column), weights [1,-6,15,44,15,-6,1]/64:
 * H = 1 - ((1 - cos w) / 2)^3 per colour plane, exactly zero at the 4-row
 * dual-ISO period (plane Nyquist), 0.875 at the 8-row period (a [1,2,1]/4
 * notch keeps only 0.5 there, which failed the lag-4 detail target). The
 * result is clamped to the range of the pixel and its +-2 same-colour
 * neighbours, so the negative taps never ring at edges; the period-4 residual
 * always lies inside that range and is fully removed.
 * Taps outside the frame mirror about y. Bit-exact reference for
 * k_reduced_iso_period_notch (igpu_recon_cuda.cu). out and src must not alias;
 * frames shorter than DUALISO_REDUCED_ISO_NOTCH_MIN_HEIGHT are copied unchanged. */
#define DUALISO_REDUCED_ISO_NOTCH_MIN_HEIGHT 14
void dualiso_reduced_iso_period_notch16(uint16_t * out, const uint16_t * src, int w, int h);

#ifdef __cplusplus
}
#endif

#endif
