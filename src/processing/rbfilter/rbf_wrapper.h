/*!
* \file rbf_wrapper.h
* \author masc4ii
* \copyright 2019
* \brief Wrapper for rbfilter
*/

#ifndef RBF_WRAP_H
#define RBF_WRAP_H

#ifdef __cplusplus
extern "C" {
#endif

#include <stdint.h>

typedef struct recursive_bf_timing_t
{
        double total_ms;
        double boundary_ms;
        double range_table_ms;
        double left_ms;
        double right_ms;
        double horizontal_average_ms;
        double vertical_down_ms;
        double vertical_up_first_line_ms;
        double vertical_up_body_ms;
        double vertical_up_body_diff_ms;
        double vertical_up_body_store_ms;
        double vertical_up_body_store_factor_ms;
        double vertical_up_body_store_color_ms;
        double vertical_up_body_store_color_src_ms;
        double vertical_up_body_store_color_prev_ms;
        double vertical_up_body_store_color_assign_ms;
        double vertical_up_ms;
        double output_ms;
} recursive_bf_timing_t;

/* Return 1 only when a complete filtered image was written. */
extern int recursive_bf_wrap(
        uint16_t * img_in,
        uint16_t * img_out,
        float sigma_spatial, float sigma_range,
        int width, int height, int channel);

extern int recursive_bf_wrap_with_output_lut(
        uint16_t * img_in,
        uint16_t * img_out,
        float sigma_spatial, float sigma_range,
        int width, int height, int channel,
        const uint16_t * output_lut);

extern int recursive_bf_wrap_with_curve_index_lut(
        uint16_t * img_in,
        uint16_t * img_out,
        float sigma_spatial, float sigma_range,
        int width, int height, int channel,
        const uint16_t * output_lut,
        const int32_t * output_curve_r,
        const int32_t * output_curve_g,
        const int32_t * output_curve_b);

extern void recursive_bf_get_last_timing(recursive_bf_timing_t * timing);

/* MLVAPP_RBF_PARALLEL=1 opts in to the parallel filter (column-parallel
 * vertical passes), bit-exact to the legacy passes; off by default.
 * MLVAPP_RBF_MAX_THREADS caps its team. mode -1 follows the env var, 0 forces
 * the legacy passes, 1 forces the parallel filter (tests and benchmarks).
 * Bit-exactness holds for channel == 3 only, so images with another channel
 * count always take the legacy passes, even when the parallel filter is on. */
extern void recursive_bf_set_parallel_vertical_override(int mode);
/* Nonzero when the wrapper will run the parallel filter. Only the exact,
 * case-insensitive values 1/true/yes/on enable MLVAPP_RBF_PARALLEL. */
extern int recursive_bf_parallel_enabled(void);
/* Tests: re-read MLVAPP_RBF_PARALLEL on the next query. */
extern void recursive_bf_reset_parallel_env_cache_for_testing(void);
/* Tests: nonzero when this thread's last wrapped filter call ran the
 * parallel filter (the dispatch taken, not the predicate). */
extern int recursive_bf_last_filter_was_parallel(void);
/* PLAYBACK-GPU-EPISODIC-STALL-1 r2: the legacy passes run their serial vertical
 * pair as sections of a default-size OpenMP team, so libgomp keeps its threads
 * from call to call. MLVAPP_RBF_VERTICAL_TWO_THREAD_TEAM=1 (1/true/yes/on, read
 * once) restores the pre-r2 num_threads(2) team, which retires and re-creates the
 * surplus threads on every call. The picture is the same either way. mode -1
 * follows the env var, 0 forces the default-size team, 1 the two-thread team. */
extern void recursive_bf_set_two_thread_vertical_team_override(int mode);
extern int recursive_bf_two_thread_vertical_team_enabled(void);

#ifdef __cplusplus
}
#endif

#endif // RBF_WRAP_H
