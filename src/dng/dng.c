/*
 * Copyright (C) 2014 David Milligan
 *
 * Updated and modified by bouncyball (2016-2017)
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
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <limits.h>
#include <errno.h>
#include <pthread.h>
#include <time.h>

#if defined(_WIN32) || defined(__WIN32)
#include <windows.h>
#endif

#include "dng.h"
#include "../mlv/analysis_io.h"
#include "dng_tag_codes.h"
#include "dng_tag_types.h"
#include "dng_tag_values.h"
#include "../mlv/camid/camera_id.h"
#include "../mlv/video_mlv.h"

#include "../mlv/liblj92/lj92.h"
#include "../mlv/llrawproc/llrawproc.h"
#include "../mlv/mcraw/mcraw.h"
#include "../mlv/macros.h"

#define IFD0_COUNT 41
#define EXIF_IFD_COUNT 11
#define PACK(a) (((uint16_t)a[1] << 16) | ((uint16_t)a[0]))
#define PACK2(a,b) (((uint16_t)b << 16) | ((uint16_t)a))
#define STRING_ENTRY(a,b,c) (uint32_t)(strlen(a) + 1), add_string(a, b, c)
#define RATIONAL_ENTRY(a,b,c,d) (d/2), add_array(a, b, c, d)
#define RATIONAL_ENTRY2(a,b,c,d) 1, add_rational(a, b, c, d)
#define ARRAY_ENTRY(a,b,c,d) d, add_array(a, b, c, d)
#define HEADER_SIZE 1536
#define COUNT(x) ((int)(sizeof(x)/sizeof((x)[0])))

#define SOFTWARE_NAME "MLV App"
#define MIN(a,b) (((a)<(b))?(a):(b))
#define MAX(a,b) (((a)>(b))?(a):(b))
#define COERCE(x,lo,hi) MAX(MIN((x),(hi)),(lo))
#define ABS(a) ((a) > 0 ? (a) : -(a))
#define ROR16(v,a) ((v) >> (a) | (v) << (16-(a)))
#define ROL16(v,a) ((v) << (a) | (v) >> (16-(a)))
#define log2(x) log((float)(x))/log(2.)

#ifndef MLVAPP_GIT_SHA
#define MLVAPP_GIT_SHA "unknown"
#endif

#ifdef __WIN32
#define FMT_SIZE "%u"
#else
#define FMT_SIZE "%zu"
#endif

#define DNG_PAYLOAD_WRITER_DEFAULT_QUEUE_DEPTH 1
#define DNG_PAYLOAD_WRITER_MAX_QUEUE_DEPTH 8
#define DNG_PAYLOAD_WRITER_DEFAULT_THREAD_COUNT 1
#define DNG_PAYLOAD_WRITER_MAX_THREAD_COUNT 4
#define DNG_PAYLOAD_WRITER_MAX_DEBUG_DELAY_MS 60000
#define DNG_ASYNC_WRITER_COMPRESS_ENV "MLVAPP_CDNG_EXPORT_ASYNC_WRITER_COMPRESS"
#define DNG_COMPRESS_PLACEMENT_PRODUCER "producer_before_payload"
#define DNG_COMPRESS_PLACEMENT_WRITER "async_writer_after_payload"

static uint64_t file_set_pos(FILE *stream, uint64_t offset, int whence)
{
#if defined(__WIN32)
    return fseeko64(stream, offset, whence);
#else
    return fseek(stream, offset, whence);
#endif
}

enum { IMG_SIZE_UNPACKED, IMG_SIZE_PACKED, IMG_SIZE_LOSLESS };

static void apply_llrawproc_locked(mlvObject_t * mlv_data, uint16_t * image_buf_unpacked, uint64_t image_size_unpacked)
{
    const int previous = llrpSetDngExportForCurrentThread(1); /* only a DNG export frame may use GPU AMaZE */
    applyLLRawProcObject(mlv_data, image_buf_unpacked, image_size_unpacked);
    (void)llrpSetDngExportForCurrentThread(previous);
}

typedef enum
{
    EXPORT_PROFILE_RAW_READ,
    EXPORT_PROFILE_RAW_DECODE,
    EXPORT_PROFILE_RAW_UNPACK,
    EXPORT_PROFILE_LLRAWPROC,
    EXPORT_PROFILE_LLRAWPROC_TOTAL,
    EXPORT_PROFILE_LLRAWPROC_DARK_FRAME,
    EXPORT_PROFILE_LLRAWPROC_VERTICAL_STRIPES,
    EXPORT_PROFILE_LLRAWPROC_FOCUS_PIXELS,
    EXPORT_PROFILE_LLRAWPROC_BAD_PIXELS,
    EXPORT_PROFILE_LLRAWPROC_PATTERN_NOISE,
    EXPORT_PROFILE_LLRAWPROC_PRE_DUALISO_FIX,
    EXPORT_PROFILE_LLRAWPROC_DUAL_ISO,
    EXPORT_PROFILE_LLRAWPROC_CHROMA_SMOOTH,
    EXPORT_PROFILE_LLRAWPROC_SHARED_LOCK,
    EXPORT_PROFILE_LLRAWPROC_DUALISO_REFINE_LOCK,
    EXPORT_PROFILE_LLRAWPROC_PUBLISH_LOCK,
    EXPORT_PROFILE_LLRAWPROC_OTHER,
    EXPORT_PROFILE_DNG_HEADER,
    EXPORT_PROFILE_DNG_PACK,
    EXPORT_PROFILE_DNG_COMPRESS,
    EXPORT_PROFILE_DNG_COMPRESS_ENCODE,
    EXPORT_PROFILE_DNG_COMPRESS_COPY,
    EXPORT_PROFILE_DNG_COMPRESS_CLEANUP,
    EXPORT_PROFILE_PAYLOAD_CLONE,
    EXPORT_PROFILE_DISK_WRITE,
    EXPORT_PROFILE_WRITER_QUEUE_WAIT,
    EXPORT_PROFILE_QUEUE_IDLE,
    EXPORT_PROFILE_PRODUCER_QUEUE_IDLE,
    EXPORT_PROFILE_PRODUCER_FRAME,
    EXPORT_PROFILE_FRAME_TOTAL,
    EXPORT_PROFILE_STAGE_COUNT
} exportProfileStage_t;

#define EXPORT_PROFILE_PATH_MAX 1024
#define EXPORT_PROFILE_BUILD_ID_MAX 128

typedef struct
{
    int active;
    uint32_t frame_index;
    int raw_input_state;
    int raw_output_state;
    int success;
    char clip_path[EXPORT_PROFILE_PATH_MAX];
    double stages_ms[EXPORT_PROFILE_STAGE_COUNT];
    uint32_t stage_mask;
    int gpu_export_attempted;
    int gpu_export_rc;
    int gpu_export_replaced;
    int gpu_export_trusted;
    int gpu_export_allocated_bytes_valid;
    uint64_t gpu_export_allocated_bytes;
    int gpu_export_skip_code;
    /* EXPORT-PROFILE-GPU-RECON-CACHE-COUNTERS-1: this frame's GPU recon configure outcome (llrpGpuExportTelemetry_t) */
    int gpu_recon_configure_evaluated;
    int gpu_recon_cache_hit;
    int gpu_recon_set_iso_pattern;
    int gpu_recon_set_clip_reason;
    int gpu_recon_set_luts;
    int gpu_recon_set_reduced_iso_notch;
    int gpu_recon_configure_failed;
    int dng_compress_bytes_valid;
    uint64_t dng_compress_input_bytes;
    uint64_t dng_compress_output_bytes;
} exportProfileFrame_t;

static exportProfileFrame_t * g_export_profile_frames = NULL;
static size_t g_export_profile_frame_count = 0;
static size_t g_export_profile_frame_capacity = 0;
static char g_export_profile_path[EXPORT_PROFILE_PATH_MAX] = "";
static char g_export_profile_build_id[EXPORT_PROFILE_BUILD_ID_MAX] = "";
static int g_export_profile_atexit_registered = 0;
static int g_export_profile_write_in_progress = 0;
static double g_export_profile_last_frame_finish_ms = 0.0;
static double g_export_profile_last_producer_finish_ms = 0.0;
static unsigned g_export_profile_async_writer_thread_count = 0;
static unsigned g_export_profile_async_writer_queue_capacity = 0;
static unsigned g_export_profile_async_writer_max_queued = 0;
static unsigned g_export_profile_async_writer_jobs_started = 0;
static unsigned g_export_profile_async_writer_jobs_finished = 0;
static unsigned g_export_profile_async_writer_max_active = 0;
static int g_export_profile_async_writer_compress_used = 0;
static int g_export_profile_field_log_appended = 0;
static pthread_mutex_t g_export_profile_mutex = PTHREAD_MUTEX_INITIALIZER;

static int export_profile_env_truthy(const char * value)
{
    if(value == NULL || value[0] == '\0') return 0;
    if(strcmp(value, "0") == 0) return 0;
    if(strcmp(value, "false") == 0 || strcmp(value, "FALSE") == 0) return 0;
    if(strcmp(value, "off") == 0 || strcmp(value, "OFF") == 0) return 0;
    if(strcmp(value, "no") == 0 || strcmp(value, "NO") == 0) return 0;
    return 1;
}

static const char * export_profile_raw_state_name(int state)
{
    switch(state)
    {
        case UNCOMPRESSED_RAW:  return "uncompressed_raw";
        case COMPRESSED_RAW:    return "compressed_raw";
        case UNCOMPRESSED_ORIG: return "uncompressed_original";
        case COMPRESSED_ORIG:   return "compressed_original";
        default:                return "unknown";
    }
}

static const char * export_profile_gpu_export_skip_reason(int skip_code)
{
    switch(skip_code)
    {
        case LLRP_GPU_EXPORT_SKIP_NONE:                 return "none";
        case LLRP_GPU_EXPORT_SKIP_DISABLED:             return "disabled";
        case LLRP_GPU_EXPORT_SKIP_NOT_DUAL_ISO:         return "not_dual_iso";
        case LLRP_GPU_EXPORT_SKIP_EMPTY_RAW_IMAGE:      return "empty_raw_image";
        case LLRP_GPU_EXPORT_SKIP_BACKEND_UNAVAILABLE:  return "backend_unavailable";
        case LLRP_GPU_EXPORT_SKIP_INPUT_ALLOC_FAILED:   return "input_alloc_failed";
        case LLRP_GPU_EXPORT_SKIP_PLAYBACK_RECON_USED:  return "playback_recon_used";
        case LLRP_GPU_EXPORT_SKIP_DUAL_ISO_RECON_FAILED:
                                                            return "dual_iso_recon_failed";
        case LLRP_GPU_EXPORT_SKIP_MISSING_INPUT:        return "missing_input";
        case LLRP_GPU_EXPORT_SKIP_MISSING_RECON_STATE:  return "missing_recon_state";
        case LLRP_GPU_EXPORT_SKIP_INVALID_RECON_STATE:  return "invalid_recon_state";
        case LLRP_GPU_EXPORT_SKIP_SIZE_MISMATCH:        return "size_mismatch";
        case LLRP_GPU_EXPORT_SKIP_OUTPUT_ALLOC_FAILED:  return "output_alloc_failed";
        case LLRP_GPU_EXPORT_SKIP_UNSUPPORTED_INTERPOLATION:
                                                            return "unsupported_interpolation";
        default:                                        return "unknown";
    }
}

static const char * export_profile_gpu_recon_set_clip_reason(int reason)
{
    switch(reason)
    {
        case LLRP_GPU_RECON_SET_CLIP_REASON_FIRST:   return "first";
        case LLRP_GPU_RECON_SET_CLIP_REASON_DIMS:    return "dims";
        case LLRP_GPU_RECON_SET_CLIP_REASON_PATTERN: return "pattern";
        case LLRP_GPU_RECON_SET_CLIP_REASON_LEVELS:  return "levels";
        default:                                     return "none";
    }
}

static const char * export_profile_stage_name(exportProfileStage_t stage)
{
    switch(stage)
    {
        case EXPORT_PROFILE_RAW_READ:     return "raw_read_ms";
        case EXPORT_PROFILE_RAW_DECODE:   return "raw_decode_ms";
        case EXPORT_PROFILE_RAW_UNPACK:   return "raw_unpack_ms";
        case EXPORT_PROFILE_LLRAWPROC:    return "llrawproc_ms";
        case EXPORT_PROFILE_LLRAWPROC_TOTAL:
                                          return "llrawproc_total_ms";
        case EXPORT_PROFILE_LLRAWPROC_DARK_FRAME:
                                          return "llrawproc_dark_frame_ms";
        case EXPORT_PROFILE_LLRAWPROC_VERTICAL_STRIPES:
                                          return "llrawproc_vertical_stripes_ms";
        case EXPORT_PROFILE_LLRAWPROC_FOCUS_PIXELS:
                                          return "llrawproc_focus_pixels_ms";
        case EXPORT_PROFILE_LLRAWPROC_BAD_PIXELS:
                                          return "llrawproc_bad_pixels_ms";
        case EXPORT_PROFILE_LLRAWPROC_PATTERN_NOISE:
                                          return "llrawproc_pattern_noise_ms";
        case EXPORT_PROFILE_LLRAWPROC_PRE_DUALISO_FIX:
                                          return "llrawproc_pre_dualiso_fix_ms";
        case EXPORT_PROFILE_LLRAWPROC_DUAL_ISO:
                                          return "llrawproc_dual_iso_ms";
        case EXPORT_PROFILE_LLRAWPROC_CHROMA_SMOOTH:
                                          return "llrawproc_chroma_smooth_ms";
        case EXPORT_PROFILE_LLRAWPROC_SHARED_LOCK:
                                          return "llrawproc_shared_lock_ms";
        case EXPORT_PROFILE_LLRAWPROC_DUALISO_REFINE_LOCK:
                                          return "llrawproc_dualiso_refine_lock_ms";
        case EXPORT_PROFILE_LLRAWPROC_PUBLISH_LOCK:
                                          return "llrawproc_publish_lock_ms";
        case EXPORT_PROFILE_LLRAWPROC_OTHER:
                                          return "llrawproc_other_ms";
        case EXPORT_PROFILE_DNG_HEADER:   return "dng_header_ms";
        case EXPORT_PROFILE_DNG_PACK:     return "dng_pack_ms";
        case EXPORT_PROFILE_DNG_COMPRESS: return "dng_compress_ms";
        case EXPORT_PROFILE_DNG_COMPRESS_ENCODE:
                                          return "dng_compress_encode_ms";
        case EXPORT_PROFILE_DNG_COMPRESS_COPY:
                                          return "dng_compress_copy_ms";
        case EXPORT_PROFILE_DNG_COMPRESS_CLEANUP:
                                          return "dng_compress_cleanup_ms";
        case EXPORT_PROFILE_PAYLOAD_CLONE: return "payload_clone_ms";
        case EXPORT_PROFILE_DISK_WRITE:   return "disk_write_ms";
        case EXPORT_PROFILE_WRITER_QUEUE_WAIT:
                                          return "writer_queue_wait_ms";
        case EXPORT_PROFILE_QUEUE_IDLE:   return "queue_idle_ms";
        case EXPORT_PROFILE_PRODUCER_QUEUE_IDLE:
                                          return "producer_queue_idle_ms";
        case EXPORT_PROFILE_PRODUCER_FRAME:
                                          return "producer_frame_ms";
        case EXPORT_PROFILE_FRAME_TOTAL:  return "frame_total_ms";
        default:                          return "unknown_ms";
    }
}

static void export_profile_copy_string(char * dst, size_t dst_size, const char * src)
{
    if(dst_size == 0) return;
    if(src == NULL) src = "";
    strncpy(dst, src, dst_size - 1);
    dst[dst_size - 1] = '\0';
}

static double export_profile_now_ms(void)
{
#if defined(_WIN32) || defined(__WIN32)
    static LARGE_INTEGER freq = { 0 };
    LARGE_INTEGER now;
    if(freq.QuadPart == 0) QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&now);
    return ((double)now.QuadPart * 1000.0) / (double)freq.QuadPart;
#elif defined(CLOCK_MONOTONIC)
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1000000.0;
#else
    return ((double)clock() * 1000.0) / (double)CLOCKS_PER_SEC;
#endif
}

static void export_profile_write_json(void);

static void export_profile_reset_frames(void)
{
    free(g_export_profile_frames);
    g_export_profile_frames = NULL;
    g_export_profile_frame_count = 0;
    g_export_profile_frame_capacity = 0;
    g_export_profile_last_frame_finish_ms = 0.0;
    g_export_profile_last_producer_finish_ms = 0.0;
    g_export_profile_async_writer_thread_count = 0;
    g_export_profile_async_writer_queue_capacity = 0;
    g_export_profile_async_writer_max_queued = 0;
    g_export_profile_async_writer_jobs_started = 0;
    g_export_profile_async_writer_jobs_finished = 0;
    g_export_profile_async_writer_max_active = 0;
    g_export_profile_async_writer_compress_used = 0;
}

void resetDngExportProfilerForTesting(void)
{
    pthread_mutex_lock(&g_export_profile_mutex);
    g_export_profile_path[0] = '\0';
    g_export_profile_build_id[0] = '\0';
    export_profile_reset_frames();
    pthread_mutex_unlock(&g_export_profile_mutex);
}

static void export_profile_note_async_writer_threads(size_t thread_count)
{
    pthread_mutex_lock(&g_export_profile_mutex);
    g_export_profile_async_writer_thread_count = (unsigned)thread_count;
    pthread_mutex_unlock(&g_export_profile_mutex);
}

static void export_profile_note_async_writer_queue(size_t capacity, size_t queued)
{
    pthread_mutex_lock(&g_export_profile_mutex);
    if(capacity > (size_t)g_export_profile_async_writer_queue_capacity)
    {
        g_export_profile_async_writer_queue_capacity = (unsigned)capacity;
    }
    if(queued > (size_t)g_export_profile_async_writer_max_queued)
    {
        g_export_profile_async_writer_max_queued = (unsigned)queued;
    }
    pthread_mutex_unlock(&g_export_profile_mutex);
}

static void export_profile_note_async_writer_activity(size_t active,
                                                      size_t jobs_started,
                                                      size_t jobs_finished)
{
    pthread_mutex_lock(&g_export_profile_mutex);
    if(active > (size_t)g_export_profile_async_writer_max_active)
    {
        g_export_profile_async_writer_max_active = (unsigned)active;
    }
    if(jobs_started > (size_t)g_export_profile_async_writer_jobs_started)
    {
        g_export_profile_async_writer_jobs_started = (unsigned)jobs_started;
    }
    if(jobs_finished > (size_t)g_export_profile_async_writer_jobs_finished)
    {
        g_export_profile_async_writer_jobs_finished = (unsigned)jobs_finished;
    }
    pthread_mutex_unlock(&g_export_profile_mutex);
}

static void export_profile_note_async_writer_compress_used(void)
{
    pthread_mutex_lock(&g_export_profile_mutex);
    g_export_profile_async_writer_compress_used = 1;
    pthread_mutex_unlock(&g_export_profile_mutex);
}

static int dng_async_writer_compress_env_enabled(void)
{
    return export_profile_env_truthy(getenv(DNG_ASYNC_WRITER_COMPRESS_ENV));
}

/* Debug-only millisecond env value, gated on the export profiler (on, profile file set). The
 * value must be decimal digits only: a sign, leading whitespace or trailing characters
 * ("1garbage", " 300", "300 ") read as off, never as a prefix. Capped at
 * DNG_PAYLOAD_WRITER_MAX_DEBUG_DELAY_MS. Returns 0 when off. */
static unsigned dng_payload_writer_debug_ms_from_env(const char * name)
{
    const char * profiler_enabled = getenv("MLVAPP_EXPORT_STAGE_PROFILER");
    const char * profile_file = getenv("MLVAPP_EXPORT_STAGE_PROFILE_FILE");
    const char * value = getenv(name);
    char * end = NULL;
    long parsed = 0;
    if(!export_profile_env_truthy(profiler_enabled) || profile_file == NULL || profile_file[0] == '\0')
    {
        return 0;
    }
    if(value == NULL || value[0] < '0' || value[0] > '9')
    {
        return 0;
    }

    parsed = strtol(value, &end, 10);
    if(end == value || *end != '\0' || parsed <= 0)
    {
        return 0;
    }
    if(parsed > DNG_PAYLOAD_WRITER_MAX_DEBUG_DELAY_MS)
    {
        return DNG_PAYLOAD_WRITER_MAX_DEBUG_DELAY_MS;
    }
    return (unsigned)parsed;
}

static unsigned dng_payload_writer_debug_delay_ms_from_env(void)
{
    return dng_payload_writer_debug_ms_from_env("MLVAPP_CDNG_EXPORT_ASYNC_WRITER_DEBUG_DELAY_MS");
}

static void dng_payload_writer_debug_delay(void)
{
    const unsigned delay_ms = dng_payload_writer_debug_delay_ms_from_env();
    if(delay_ms == 0)
    {
        return;
    }
#if defined(_WIN32) || defined(__WIN32)
    Sleep(delay_ms);
#elif defined(CLOCK_MONOTONIC)
    struct timespec delay;
    delay.tv_sec = (time_t)(delay_ms / 1000u);
    delay.tv_nsec = (long)(delay_ms % 1000u) * 1000000L;
    nanosleep(&delay, NULL);
#else
    const clock_t start = clock();
    const clock_t ticks = (clock_t)(((double)delay_ms / 1000.0) * (double)CLOCKS_PER_SEC);
    while((clock() - start) < ticks) {}
#endif
}

/* Debug-only ordering guarantee for the writer-queue fill test. Same gates and parser as the
 * delay above (profiler on, profile file set) plus
 * MLVAPP_CDNG_EXPORT_ASYNC_WRITER_DEBUG_HOLD_UNTIL_FULL_MS: on its first dequeue only, after the
 * delay above, the writer thread holds until the queue is full (or finish is called), and the
 * value is the upper bound on that wait. Later dequeues get only the delay. Inert when unset.
 * Returns the bound in ms, 0 when the hold is off. */
static unsigned dng_payload_writer_debug_hold_bound_ms_from_env(void)
{
    return dng_payload_writer_debug_ms_from_env("MLVAPP_CDNG_EXPORT_ASYNC_WRITER_DEBUG_HOLD_UNTIL_FULL_MS");
}

static int export_profile_configure_from_env(void)
{
    const char * enabled = getenv("MLVAPP_EXPORT_STAGE_PROFILER");
    const char * output_path = getenv("MLVAPP_EXPORT_STAGE_PROFILE_FILE");
    const char * build_id = getenv("MLVAPP_EXPORT_STAGE_PROFILE_BUILD_ID");

    if(!export_profile_env_truthy(enabled) || output_path == NULL || output_path[0] == '\0')
    {
        return 0;
    }

    if(strcmp(g_export_profile_path, output_path) != 0)
    {
        if(g_export_profile_path[0] != '\0')
        {
            export_profile_write_json();
        }
        export_profile_reset_frames();
    }

    export_profile_copy_string(g_export_profile_path, sizeof(g_export_profile_path), output_path);
    if(build_id != NULL && build_id[0] != '\0')
    {
        export_profile_copy_string(g_export_profile_build_id, sizeof(g_export_profile_build_id), build_id);
    }
    else
    {
        export_profile_copy_string(g_export_profile_build_id,
                                   sizeof(g_export_profile_build_id),
                                   __DATE__ " " __TIME__);
    }

    if(!g_export_profile_atexit_registered)
    {
        atexit(export_profile_write_json);
        g_export_profile_atexit_registered = 1;
    }

    return 1;
}

static void export_profile_frame_begin(exportProfileFrame_t * frame,
                                       mlvObject_t * mlv_data,
                                       dngObject_t * dng_data,
                                       uint32_t frame_index)
{
    if(frame == NULL) return;
    memset(frame, 0, sizeof(*frame));
    pthread_mutex_lock(&g_export_profile_mutex);
    if(!export_profile_configure_from_env())
    {
        pthread_mutex_unlock(&g_export_profile_mutex);
        return;
    }

    const double frame_start_ms = export_profile_now_ms();
    frame->active = 1;
    frame->frame_index = frame_index;
    frame->raw_input_state = dng_data ? dng_data->raw_input_state : -1;
    frame->raw_output_state = dng_data ? dng_data->raw_output_state : -1;
    frame->success = 0;
    if(g_export_profile_last_frame_finish_ms > 0.0)
    {
        const double idle_ms = frame_start_ms - g_export_profile_last_frame_finish_ms;
        frame->stages_ms[EXPORT_PROFILE_QUEUE_IDLE] = idle_ms > 0.0 ? idle_ms : 0.0;
        frame->stage_mask |= (1u << EXPORT_PROFILE_QUEUE_IDLE);
    }
    if(g_export_profile_last_producer_finish_ms > 0.0)
    {
        const double idle_ms = frame_start_ms - g_export_profile_last_producer_finish_ms;
        frame->stages_ms[EXPORT_PROFILE_PRODUCER_QUEUE_IDLE] = idle_ms > 0.0 ? idle_ms : 0.0;
        frame->stage_mask |= (1u << EXPORT_PROFILE_PRODUCER_QUEUE_IDLE);
    }
    export_profile_copy_string(frame->clip_path,
                               sizeof(frame->clip_path),
                               mlv_data ? mlv_data->path : "");
    pthread_mutex_unlock(&g_export_profile_mutex);
}

static double export_profile_stage_begin(exportProfileFrame_t * frame)
{
    return (frame != NULL && frame->active) ? export_profile_now_ms() : 0.0;
}

static void export_profile_stage_end(exportProfileFrame_t * frame,
                                     exportProfileStage_t stage,
                                     double start_ms)
{
    if(frame == NULL || !frame->active || stage < 0 || stage >= EXPORT_PROFILE_STAGE_COUNT)
    {
        return;
    }
    frame->stages_ms[stage] += export_profile_now_ms() - start_ms;
    frame->stage_mask |= (1u << stage);
}

static void export_profile_stage_set(exportProfileFrame_t * frame,
                                     exportProfileStage_t stage,
                                     double value_ms)
{
    if(frame == NULL || !frame->active || stage < 0 || stage >= EXPORT_PROFILE_STAGE_COUNT)
    {
        return;
    }
    frame->stages_ms[stage] = value_ms > 0.0 ? value_ms : 0.0;
    frame->stage_mask |= (1u << stage);
}

static void export_profile_note_llrawproc_breakdown(exportProfileFrame_t * frame)
{
    const double dark_frame_ms = llrpGetLastDarkFrameMilliseconds();
    const double vertical_stripes_ms = llrpGetLastVerticalStripesMilliseconds();
    const double focus_pixels_ms = llrpGetLastFocusPixelsMilliseconds();
    const double bad_pixels_ms = llrpGetLastBadPixelsMilliseconds();
    const double pattern_noise_ms = llrpGetLastPatternNoiseMilliseconds();
    const double dual_iso_ms = llrpGetLastDualIsoMilliseconds();
    const double chroma_smooth_ms = llrpGetLastChromaSmoothMilliseconds();
    const double total_ms = llrpGetLastTotalMilliseconds();
    const double known_ms =
        dark_frame_ms +
        vertical_stripes_ms +
        focus_pixels_ms +
        bad_pixels_ms +
        pattern_noise_ms +
        dual_iso_ms +
        chroma_smooth_ms;

    export_profile_stage_set(frame, EXPORT_PROFILE_LLRAWPROC_TOTAL, total_ms);
    export_profile_stage_set(frame, EXPORT_PROFILE_LLRAWPROC_DARK_FRAME, dark_frame_ms);
    export_profile_stage_set(frame, EXPORT_PROFILE_LLRAWPROC_VERTICAL_STRIPES, vertical_stripes_ms);
    export_profile_stage_set(frame, EXPORT_PROFILE_LLRAWPROC_FOCUS_PIXELS, focus_pixels_ms);
    export_profile_stage_set(frame, EXPORT_PROFILE_LLRAWPROC_BAD_PIXELS, bad_pixels_ms);
    export_profile_stage_set(frame, EXPORT_PROFILE_LLRAWPROC_PATTERN_NOISE, pattern_noise_ms);
    export_profile_stage_set(frame, EXPORT_PROFILE_LLRAWPROC_PRE_DUALISO_FIX, llrpGetLastPreDualIsoFixMilliseconds());
    export_profile_stage_set(frame, EXPORT_PROFILE_LLRAWPROC_DUAL_ISO, dual_iso_ms);
    export_profile_stage_set(frame, EXPORT_PROFILE_LLRAWPROC_CHROMA_SMOOTH, chroma_smooth_ms);
    export_profile_stage_set(frame, EXPORT_PROFILE_LLRAWPROC_SHARED_LOCK, llrpGetLastSharedLockMilliseconds());
    export_profile_stage_set(frame,
                             EXPORT_PROFILE_LLRAWPROC_DUALISO_REFINE_LOCK,
                             llrpGetLastDualIsoRefineLockMilliseconds());
    export_profile_stage_set(frame, EXPORT_PROFILE_LLRAWPROC_PUBLISH_LOCK, llrpGetLastPublishLockMilliseconds());
    export_profile_stage_set(frame,
                             EXPORT_PROFILE_LLRAWPROC_OTHER,
                             total_ms > known_ms ? total_ms - known_ms : 0.0);
}

static void export_profile_note_gpu_export_telemetry(exportProfileFrame_t * frame)
{
    llrpGpuExportTelemetry_t telemetry = { 0 };
    if(frame == NULL || !frame->active)
    {
        return;
    }

    llrpGetLastGpuExportTelemetry(&telemetry);
    frame->gpu_export_attempted = telemetry.attempted ? 1 : 0;
    frame->gpu_export_rc = telemetry.rc;
    frame->gpu_export_replaced = telemetry.replaced ? 1 : 0;
    frame->gpu_export_trusted = telemetry.trusted ? 1 : 0;
    frame->gpu_export_allocated_bytes_valid =
        telemetry.allocated_bytes_valid ? 1 : 0;
    frame->gpu_export_allocated_bytes = telemetry.allocated_bytes;
    frame->gpu_export_skip_code = telemetry.skip_code;
    frame->gpu_recon_configure_evaluated = telemetry.configure_evaluated ? 1 : 0;
    frame->gpu_recon_cache_hit = telemetry.cache_hit ? 1 : 0;
    frame->gpu_recon_set_iso_pattern = telemetry.set_iso_pattern ? 1 : 0;
    frame->gpu_recon_set_clip_reason =
        (telemetry.set_clip_reason > LLRP_GPU_RECON_SET_CLIP_REASON_NONE
      && telemetry.set_clip_reason < LLRP_GPU_RECON_SET_CLIP_REASON_COUNT)
            ? telemetry.set_clip_reason
            : LLRP_GPU_RECON_SET_CLIP_REASON_NONE;
    frame->gpu_recon_set_luts = telemetry.set_luts ? 1 : 0;
    frame->gpu_recon_set_reduced_iso_notch = telemetry.set_reduced_iso_notch ? 1 : 0;
    frame->gpu_recon_configure_failed = telemetry.configure_failed ? 1 : 0;
}

static void export_profile_note_dng_compress_bytes(exportProfileFrame_t * frame,
                                                   uint64_t input_bytes,
                                                   uint64_t output_bytes,
                                                   int valid)
{
    if(frame == NULL || !frame->active)
    {
        return;
    }

    frame->dng_compress_bytes_valid = valid ? 1 : 0;
    frame->dng_compress_input_bytes = input_bytes;
    frame->dng_compress_output_bytes = output_bytes;
}

static uint64_t dng_compress_input_bytes_for_frame(const mlvObject_t * mlv_data)
{
    if(mlv_data == NULL)
    {
        return 0;
    }

    return (uint64_t)mlv_data->RAWI.xRes *
           (uint64_t)mlv_data->RAWI.yRes *
           (uint64_t)sizeof(uint16_t);
}

static void export_profile_note_producer_finish(exportProfileFrame_t * frame)
{
    if(frame == NULL || !frame->active) return;
    const double finish_ms = export_profile_now_ms();
    pthread_mutex_lock(&g_export_profile_mutex);
    g_export_profile_last_producer_finish_ms = finish_ms;
    pthread_mutex_unlock(&g_export_profile_mutex);
}

static void export_profile_producer_finish(exportProfileFrame_t * frame,
                                           double profile_frame_start)
{
    if(frame == NULL || !frame->active) return;
    export_profile_stage_end(frame, EXPORT_PROFILE_PRODUCER_FRAME, profile_frame_start);
    export_profile_note_producer_finish(frame);
}

static void export_profile_frame_finish(exportProfileFrame_t * frame, int success)
{
    exportProfileFrame_t * next = NULL;
    const double finish_ms = export_profile_now_ms();
    if(frame == NULL || !frame->active) return;

    pthread_mutex_lock(&g_export_profile_mutex);
    frame->success = success ? 1 : 0;
    if(g_export_profile_frame_count == g_export_profile_frame_capacity)
    {
        size_t new_capacity = g_export_profile_frame_capacity ? g_export_profile_frame_capacity * 2 : 64;
        exportProfileFrame_t * grown = (exportProfileFrame_t*)realloc(g_export_profile_frames,
            new_capacity * sizeof(exportProfileFrame_t));
        if(grown == NULL)
        {
            g_export_profile_last_frame_finish_ms = finish_ms;
            pthread_mutex_unlock(&g_export_profile_mutex);
            return;
        }
        g_export_profile_frames = grown;
        g_export_profile_frame_capacity = new_capacity;
    }

    next = &g_export_profile_frames[g_export_profile_frame_count++];
    *next = *frame;
    g_export_profile_last_frame_finish_ms = finish_ms;
    pthread_mutex_unlock(&g_export_profile_mutex);
}

static int export_profile_double_compare(const void * lhs, const void * rhs)
{
    const double a = *(const double*)lhs;
    const double b = *(const double*)rhs;
    return (a > b) - (a < b);
}

static int export_profile_stage_value(const exportProfileFrame_t * frame,
                                      const char * stage_name,
                                      double * value)
{
    if(frame == NULL || value == NULL) return 0;

    if(strcmp(stage_name, "raw_read_decode_unpack_ms") == 0)
    {
        const uint32_t raw_mask =
            (1u << EXPORT_PROFILE_RAW_READ) |
            (1u << EXPORT_PROFILE_RAW_DECODE) |
            (1u << EXPORT_PROFILE_RAW_UNPACK);
        if((frame->stage_mask & raw_mask) == 0) return 0;
        *value = frame->stages_ms[EXPORT_PROFILE_RAW_READ] +
                 frame->stages_ms[EXPORT_PROFILE_RAW_DECODE] +
                 frame->stages_ms[EXPORT_PROFILE_RAW_UNPACK];
        return 1;
    }

    if(strcmp(stage_name, "writer_completion_lag_ms") == 0)
    {
        double frame_total_ms = 0.0;
        double producer_frame_ms = 0.0;
        if(!export_profile_stage_value(frame, "frame_total_ms", &frame_total_ms) ||
           !export_profile_stage_value(frame, "producer_frame_ms", &producer_frame_ms))
        {
            return 0;
        }
        *value = frame_total_ms >= producer_frame_ms
            ? frame_total_ms - producer_frame_ms
            : 0.0;
        return 1;
    }

    for(int stage = 0; stage < EXPORT_PROFILE_STAGE_COUNT; stage++)
    {
        if(strcmp(stage_name, export_profile_stage_name((exportProfileStage_t)stage)) == 0)
        {
            if((frame->stage_mask & (1u << stage)) == 0) return 0;
            *value = frame->stages_ms[stage];
            return 1;
        }
    }

    return 0;
}

static void export_profile_write_json_string(FILE * file, const char * value)
{
    fputc('"', file);
    if(value)
    {
        for(const unsigned char * p = (const unsigned char*)value; *p; p++)
        {
            switch(*p)
            {
                case '\\': fputs("\\\\", file); break;
                case '"':  fputs("\\\"", file); break;
                case '\b': fputs("\\b", file); break;
                case '\f': fputs("\\f", file); break;
                case '\n': fputs("\\n", file); break;
                case '\r': fputs("\\r", file); break;
                case '\t': fputs("\\t", file); break;
                default:
                    if(*p < 0x20) fprintf(file, "\\u%04x", *p);
                    else fputc(*p, file);
                    break;
            }
        }
    }
    fputc('"', file);
}

static const char * export_profile_env_nonempty(const char * name)
{
    const char * value = getenv(name);
    return (value != NULL && value[0] != '\0') ? value : NULL;
}

static void export_profile_write_json_string_or_null(FILE * file,
                                                     const char * value)
{
    if(value != NULL && value[0] != '\0')
    {
        export_profile_write_json_string(file, value);
    }
    else
    {
        fputs("null", file);
    }
}

static void export_profile_write_json_integer_or_null(FILE * file,
                                                      const char * value)
{
    char * end = NULL;
    if(value == NULL || value[0] == '\0')
    {
        fputs("null", file);
        return;
    }

    long long parsed = strtoll(value, &end, 10);
    if(end == value || (end != NULL && *end != '\0') || parsed < 0)
    {
        fputs("null", file);
        return;
    }

    fprintf(file, "%lld", parsed);
}

static void export_profile_write_machine_fingerprint(FILE * file)
{
    const char * build_sha =
        export_profile_env_nonempty("MLVAPP_MACHINE_FINGERPRINT_BUILD_SHA");
    if(build_sha == NULL || build_sha[0] == '\0')
    {
        build_sha = (g_export_profile_build_id[0] != '\0')
            ? g_export_profile_build_id
            : MLVAPP_GIT_SHA;
    }

    fputs("{\"schema\":\"machine-fingerprint.v1\"", file);
    fputs(",\"build_sha\":", file);
    export_profile_write_json_string_or_null(file, build_sha);
    fputs(",\"gpu_name\":", file);
    export_profile_write_json_string_or_null(
        file,
        export_profile_env_nonempty("MLVAPP_MACHINE_FINGERPRINT_GPU_NAME"));
    fputs(",\"gpu_driver_version\":", file);
    export_profile_write_json_string_or_null(
        file,
        export_profile_env_nonempty("MLVAPP_MACHINE_FINGERPRINT_GPU_DRIVER_VERSION"));
    fputs(",\"gpu_compute_capability\":", file);
    export_profile_write_json_string_or_null(
        file,
        export_profile_env_nonempty("MLVAPP_MACHINE_FINGERPRINT_GPU_COMPUTE_CAPABILITY"));
    fputs(",\"gpu_vram_total_mb\":", file);
    export_profile_write_json_integer_or_null(
        file,
        export_profile_env_nonempty("MLVAPP_MACHINE_FINGERPRINT_GPU_VRAM_TOTAL_MB"));
    fputs(",\"cpu_model\":", file);
    export_profile_write_json_string_or_null(
        file,
        export_profile_env_nonempty("MLVAPP_MACHINE_FINGERPRINT_CPU_MODEL"));
    fputs(",\"cpu_cores\":", file);
    export_profile_write_json_integer_or_null(
        file,
        export_profile_env_nonempty("MLVAPP_MACHINE_FINGERPRINT_CPU_CORES"));
    fputs(",\"cpu_threads\":", file);
    export_profile_write_json_integer_or_null(
        file,
        export_profile_env_nonempty("MLVAPP_MACHINE_FINGERPRINT_CPU_THREADS"));
    fputs(",\"ram_total_mb\":", file);
    export_profile_write_json_integer_or_null(
        file,
        export_profile_env_nonempty("MLVAPP_MACHINE_FINGERPRINT_RAM_TOTAL_MB"));
    fputs(",\"os_version\":", file);
    export_profile_write_json_string_or_null(
        file,
        export_profile_env_nonempty("MLVAPP_MACHINE_FINGERPRINT_OS_VERSION"));
    fputs("}", file);
}

static void export_profile_write_stage_stats(FILE * file,
                                             const char * name,
                                             int comma)
{
    double * values = NULL;
    size_t count = 0;
    double sum = 0.0;

    values = (double*)malloc(g_export_profile_frame_count * sizeof(double));
    if(values == NULL)
    {
        if(comma) fputs(",\n", file);
        fprintf(file, "    ");
        export_profile_write_json_string(file, name);
        fputs(": {\"samples\":0,\"avg_ms\":0,\"p50_ms\":0,\"p95_ms\":0}", file);
        return;
    }

    for(size_t i = 0; i < g_export_profile_frame_count; i++)
    {
        double value = 0.0;
        if(export_profile_stage_value(&g_export_profile_frames[i], name, &value))
        {
            values[count++] = value;
            sum += value;
        }
    }

    qsort(values, count, sizeof(double), export_profile_double_compare);

    const double avg = count ? sum / (double)count : 0.0;
    const double p50 = count ? values[(size_t)((count - 1) * 0.50)] : 0.0;
    const double p95 = count ? values[(size_t)((count - 1) * 0.95)] : 0.0;

    if(comma) fputs(",\n", file);
    fprintf(file, "    ");
    export_profile_write_json_string(file, name);
    fprintf(file,
            ": {\"samples\":%u,\"avg_ms\":%.6f,\"p50_ms\":%.6f,\"p95_ms\":%.6f}",
            (unsigned)count,
            avg,
            p50,
            p95);
    free(values);
}

typedef struct
{
    const char * limiting_stage;
    const char * source_stage;
    const char * suggested_optimization;
    double median_ms;
    double p95_ms;
    unsigned samples;
} exportProfileBottleneck_t;

static int export_profile_compute_stage_percentiles(const char * name,
                                                    double * median_ms,
                                                    double * p95_ms,
                                                    unsigned * samples)
{
    double * values = NULL;
    size_t count = 0;

    if(median_ms) *median_ms = 0.0;
    if(p95_ms) *p95_ms = 0.0;
    if(samples) *samples = 0;

    values = (double*)malloc(g_export_profile_frame_count * sizeof(double));
    if(values == NULL) return 0;

    for(size_t i = 0; i < g_export_profile_frame_count; i++)
    {
        double value = 0.0;
        if(export_profile_stage_value(&g_export_profile_frames[i], name, &value))
        {
            values[count++] = value;
        }
    }

    if(count == 0)
    {
        free(values);
        return 0;
    }

    qsort(values, count, sizeof(double), export_profile_double_compare);
    if(median_ms) *median_ms = values[(size_t)((count - 1) * 0.50)];
    if(p95_ms) *p95_ms = values[(size_t)((count - 1) * 0.95)];
    if(samples) *samples = (unsigned)count;
    free(values);
    return 1;
}

static const char * export_profile_suggested_optimization(const char * bottleneck)
{
    if(strcmp(bottleneck, "decode-bound") == 0)
        return "parallelize_lj92_decode";
    if(strcmp(bottleneck, "recon-bound") == 0)
        return "optimize_dual_iso_recon";
    if(strcmp(bottleneck, "compress-bound") == 0)
        return "parallelize_or_offload_dng_compress";
    if(strcmp(bottleneck, "write-bound") == 0)
        return "increase_async_writer_depth_or_storage_bandwidth";
    return "collect_more_stage_samples";
}

static exportProfileBottleneck_t export_profile_select_bottleneck(void)
{
    static const struct
    {
        const char * label;
        const char * stage_name;
    } candidates[] =
    {
        { "decode-bound", "raw_read_decode_unpack_ms" },
        { "recon-bound", "llrawproc_total_ms" },
        { "compress-bound", "dng_compress_ms" },
        { "write-bound", "disk_write_ms" }
    };

    exportProfileBottleneck_t result;
    memset(&result, 0, sizeof(result));
    result.limiting_stage = "unknown";
    result.source_stage = "unknown";
    result.suggested_optimization =
        export_profile_suggested_optimization(result.limiting_stage);

    for(size_t i = 0; i < sizeof(candidates) / sizeof(candidates[0]); i++)
    {
        double median_ms = 0.0;
        double p95_ms = 0.0;
        unsigned samples = 0;
        if(!export_profile_compute_stage_percentiles(candidates[i].stage_name,
                                                     &median_ms,
                                                     &p95_ms,
                                                     &samples))
        {
            continue;
        }
        if(strcmp(result.limiting_stage, "unknown") == 0
        || median_ms > result.median_ms)
        {
            result.limiting_stage = candidates[i].label;
            result.source_stage = candidates[i].stage_name;
            result.suggested_optimization =
                export_profile_suggested_optimization(candidates[i].label);
            result.median_ms = median_ms;
            result.p95_ms = p95_ms;
            result.samples = samples;
        }
    }

    return result;
}

static void export_profile_write_bottleneck(FILE * file,
                                            const exportProfileBottleneck_t * bottleneck)
{
    const exportProfileBottleneck_t fallback = export_profile_select_bottleneck();
    const exportProfileBottleneck_t * value =
        bottleneck != NULL ? bottleneck : &fallback;

    fputs("{\"schema\":\"mlvapp.bottleneck-rollup.v1\"", file);
    fputs(",\"limiting_stage\":", file);
    export_profile_write_json_string(file, value->limiting_stage);
    fputs(",\"source_stage\":", file);
    export_profile_write_json_string(file, value->source_stage);
    fprintf(file,
            ",\"median_ms\":%.6f,\"p95_ms\":%.6f,\"samples\":%u",
            value->median_ms,
            value->p95_ms,
            value->samples);
    fputs(",\"suggested_optimization\":", file);
    export_profile_write_json_string(file, value->suggested_optimization);
    fputs("}", file);
}

static void export_profile_append_perf_field_log(
    const exportProfileBottleneck_t * bottleneck)
{
    const char * path = export_profile_env_nonempty("MLVAPP_PERF_FIELD_LOG_PATH");
    FILE * log = NULL;
    if(!export_profile_env_truthy(getenv("MLVAPP_PERF_FIELD_LOG")) || path == NULL)
    {
        return;
    }
    if(g_export_profile_field_log_appended)
    {
        return;
    }

    log = fopen(path, "ab");
    if(log == NULL) return;

    g_export_profile_field_log_appended = 1;
    fputs("{\"schema\":\"mlvapp.perf-field-log.v1\"", log);
    fputs(",\"kind\":\"export\"", log);
    fputs(",\"machineFingerprint\":", log);
    export_profile_write_machine_fingerprint(log);
    fprintf(log, ",\"frame_count\":%u", (unsigned)g_export_profile_frame_count);
    fputs(",\"pipeline_counts\":{}", log);
    fputs(",\"presented_fps\":null,\"timeline_fps\":null", log);
    fputs(",\"fallback_count\":", log);
    fprintf(log, "%u", 0u);
    fputs(",\"fallback_reason_histogram\":{}", log);
    fputs(",\"bottleneck\":", log);
    export_profile_write_bottleneck(log, bottleneck);
    fputs(",\"suggested_optimization\":", log);
    export_profile_write_json_string(
        log,
        bottleneck != NULL
            ? bottleneck->suggested_optimization
            : export_profile_suggested_optimization("unknown"));
    fputs("}\n", log);
    fclose(log);
}

static void export_profile_write_json(void)
{
    FILE * file = NULL;
    time_t now;
    struct tm * utc;
    char generated[64] = "";
    unsigned gpu_export_attempted_frames = 0;
    unsigned gpu_export_replaced_frames = 0;
    unsigned gpu_export_trusted_frames = 0;
    unsigned gpu_export_allocated_bytes_valid_frames = 0;
    unsigned gpu_export_skipped_frames = 0;
    unsigned gpu_export_skip_counts[LLRP_GPU_EXPORT_SKIP_COUNT] = {0};
    uint64_t gpu_export_max_allocated_bytes = 0;
    unsigned gpu_recon_configure_evaluated_frames = 0;
    unsigned gpu_recon_cache_hit_frames = 0;
    unsigned gpu_recon_set_iso_pattern_frames = 0;
    unsigned gpu_recon_set_clip_frames = 0;
    unsigned gpu_recon_set_clip_reason_counts[LLRP_GPU_RECON_SET_CLIP_REASON_COUNT] = {0};
    unsigned gpu_recon_set_luts_frames = 0;
    unsigned gpu_recon_set_reduced_iso_notch_frames = 0;
    unsigned gpu_recon_configure_failed_frames = 0;
    unsigned dng_compress_bytes_valid_frames = 0;
    uint64_t dng_compress_input_bytes_total = 0;
    uint64_t dng_compress_output_bytes_total = 0;
    int async_writer_compress_used = 0;
    exportProfileBottleneck_t bottleneck;

    if(g_export_profile_write_in_progress) return;
    if(g_export_profile_path[0] == '\0' || g_export_profile_frame_count == 0) return;

    for(size_t i = 0; i < g_export_profile_frame_count; i++)
    {
        const exportProfileFrame_t * frame = &g_export_profile_frames[i];
        if(frame->gpu_export_attempted)
        {
            gpu_export_attempted_frames++;
        }
        if(frame->gpu_export_replaced)
        {
            gpu_export_replaced_frames++;
        }
        if(frame->gpu_export_trusted)
        {
            gpu_export_trusted_frames++;
        }
        if(frame->gpu_export_skip_code > LLRP_GPU_EXPORT_SKIP_NONE
        && frame->gpu_export_skip_code < LLRP_GPU_EXPORT_SKIP_COUNT)
        {
            gpu_export_skipped_frames++;
            gpu_export_skip_counts[frame->gpu_export_skip_code]++;
        }
        if(frame->gpu_export_allocated_bytes_valid)
        {
            gpu_export_allocated_bytes_valid_frames++;
            if(frame->gpu_export_allocated_bytes > gpu_export_max_allocated_bytes)
            {
                gpu_export_max_allocated_bytes = frame->gpu_export_allocated_bytes;
            }
        }
        if(frame->gpu_recon_configure_evaluated) gpu_recon_configure_evaluated_frames++;
        if(frame->gpu_recon_cache_hit) gpu_recon_cache_hit_frames++;
        if(frame->gpu_recon_set_iso_pattern) gpu_recon_set_iso_pattern_frames++;
        if(frame->gpu_recon_set_clip_reason > LLRP_GPU_RECON_SET_CLIP_REASON_NONE
        && frame->gpu_recon_set_clip_reason < LLRP_GPU_RECON_SET_CLIP_REASON_COUNT)
        {
            gpu_recon_set_clip_frames++;
            gpu_recon_set_clip_reason_counts[frame->gpu_recon_set_clip_reason]++;
        }
        if(frame->gpu_recon_set_luts) gpu_recon_set_luts_frames++;
        if(frame->gpu_recon_set_reduced_iso_notch) gpu_recon_set_reduced_iso_notch_frames++;
        if(frame->gpu_recon_configure_failed) gpu_recon_configure_failed_frames++;
        if(frame->dng_compress_bytes_valid)
        {
            dng_compress_bytes_valid_frames++;
            dng_compress_input_bytes_total += frame->dng_compress_input_bytes;
            dng_compress_output_bytes_total += frame->dng_compress_output_bytes;
        }
    }
    /* This writer is also called from profile-path rollover while
     * g_export_profile_mutex is already held. The rest of this JSON snapshot
     * reads profiler globals lock-free, so do not re-enter the mutex here. */
    async_writer_compress_used = g_export_profile_async_writer_compress_used;
    bottleneck = export_profile_select_bottleneck();

    g_export_profile_write_in_progress = 1;
    file = fopen(g_export_profile_path, "wb");
    if(file == NULL)
    {
        g_export_profile_write_in_progress = 0;
        return;
    }

    now = time(NULL);
    utc = gmtime(&now);
    if(utc)
    {
        strftime(generated, sizeof(generated), "%Y-%m-%dT%H:%M:%SZ", utc);
    }

    fputs("{\n", file);
    fputs("  \"schema\":\"mlvapp.export_stage_profile.v1\",\n", file);
    fputs("  \"enabled_by\":\"MLVAPP_EXPORT_STAGE_PROFILER\",\n", file);
    fputs("  \"profile_file_env\":\"MLVAPP_EXPORT_STAGE_PROFILE_FILE\",\n", file);
    fputs("  \"build_id\":", file);
    export_profile_write_json_string(file, g_export_profile_build_id);
    fputs(",\n", file);
    fprintf(file,
            "  \"payload_handoff_env_enabled\":%s,\n",
            export_profile_env_truthy(getenv("MLVAPP_CDNG_EXPORT_PAYLOAD_HANDOFF"))
                ? "true"
                : "false");
    fprintf(file,
            "  \"async_writer_env_enabled\":%s,\n",
            export_profile_env_truthy(getenv("MLVAPP_CDNG_EXPORT_ASYNC_WRITER"))
                ? "true"
                : "false");
    fprintf(file,
            "  \"async_writer_compress_env_enabled\":%s,\n",
            dng_async_writer_compress_env_enabled() ? "true" : "false");
    fputs("  \"generated_utc\":", file);
    export_profile_write_json_string(file, generated);
    fputs(",\n", file);
    fputs("  \"machineFingerprint\":", file);
    export_profile_write_machine_fingerprint(file);
    fputs(",\n", file);
    fprintf(file, "  \"frame_count\":%u,\n", (unsigned)g_export_profile_frame_count);
    fputs("  \"queue_idle_supported\":true,\n", file);
    fprintf(file,
            "  \"async_writer_thread_count\":%u,\n",
            g_export_profile_async_writer_thread_count);
    fprintf(file,
            "  \"async_writer_queue_capacity\":%u,\n",
            g_export_profile_async_writer_queue_capacity);
    fprintf(file,
            "  \"async_writer_max_queued\":%u,\n",
            g_export_profile_async_writer_max_queued);
    fprintf(file,
            "  \"async_writer_jobs_started\":%u,\n",
            g_export_profile_async_writer_jobs_started);
    fprintf(file,
            "  \"async_writer_jobs_finished\":%u,\n",
            g_export_profile_async_writer_jobs_finished);
    fprintf(file,
            "  \"async_writer_max_active\":%u,\n",
            g_export_profile_async_writer_max_active);
    fprintf(file,
            "  \"async_writer_debug_delay_ms\":%u,\n",
            dng_payload_writer_debug_delay_ms_from_env());
    fprintf(file,
            "  \"gpu_export_attempted_frames\":%u,\n",
            gpu_export_attempted_frames);
    fprintf(file,
            "  \"gpu_export_replaced_frames\":%u,\n",
            gpu_export_replaced_frames);
    fprintf(file,
            "  \"gpu_export_trusted_frames\":%u,\n",
            gpu_export_trusted_frames);
    fprintf(file,
            "  \"gpu_export_allocated_bytes_valid_frames\":%u,\n",
            gpu_export_allocated_bytes_valid_frames);
    fprintf(file,
            "  \"gpu_export_max_allocated_bytes\":%llu,\n",
            (unsigned long long)gpu_export_max_allocated_bytes);
    fprintf(file,
            "  \"gpu_export_skipped_frames\":%u,\n",
            gpu_export_skipped_frames);
    fputs("  \"gpu_export_skip_reason_counts\":{", file);
    for(int skip_code = LLRP_GPU_EXPORT_SKIP_DISABLED;
        skip_code < LLRP_GPU_EXPORT_SKIP_COUNT;
        skip_code++)
    {
        if(skip_code > LLRP_GPU_EXPORT_SKIP_DISABLED)
        {
            fputs(",", file);
        }
        export_profile_write_json_string(file,
            export_profile_gpu_export_skip_reason(skip_code));
        fprintf(file, ":%u", gpu_export_skip_counts[skip_code]);
    }
    fputs("},\n", file);
    fprintf(file,
            "  \"gpu_recon_configure_evaluated_frames\":%u,\n",
            gpu_recon_configure_evaluated_frames);
    fprintf(file,
            "  \"gpu_recon_cache_hit_frames\":%u,\n",
            gpu_recon_cache_hit_frames);
    fprintf(file,
            "  \"gpu_recon_set_iso_pattern_frames\":%u,\n",
            gpu_recon_set_iso_pattern_frames);
    fprintf(file,
            "  \"gpu_recon_set_clip_frames\":%u,\n",
            gpu_recon_set_clip_frames);
    fputs("  \"gpu_recon_set_clip_reason_counts\":{", file);
    for(int reason = LLRP_GPU_RECON_SET_CLIP_REASON_FIRST;
        reason < LLRP_GPU_RECON_SET_CLIP_REASON_COUNT;
        reason++)
    {
        if(reason > LLRP_GPU_RECON_SET_CLIP_REASON_FIRST)
        {
            fputs(",", file);
        }
        export_profile_write_json_string(file, export_profile_gpu_recon_set_clip_reason(reason));
        fprintf(file, ":%u", gpu_recon_set_clip_reason_counts[reason]);
    }
    fputs("},\n", file);
    fprintf(file,
            "  \"gpu_recon_set_luts_frames\":%u,\n",
            gpu_recon_set_luts_frames);
    fprintf(file,
            "  \"gpu_recon_set_reduced_iso_notch_frames\":%u,\n",
            gpu_recon_set_reduced_iso_notch_frames);
    fprintf(file,
            "  \"gpu_recon_configure_failed_frames\":%u,\n",
            gpu_recon_configure_failed_frames);
    fprintf(file,
            "  \"dng_compress_bytes_valid_frames\":%u,\n",
            dng_compress_bytes_valid_frames);
    fprintf(file,
            "  \"dng_compress_input_bytes_total\":%llu,\n",
            (unsigned long long)dng_compress_input_bytes_total);
    fprintf(file,
            "  \"dng_compress_output_bytes_total\":%llu,\n",
            (unsigned long long)dng_compress_output_bytes_total);
    fputs("  \"dng_compress_placement\":", file);
    export_profile_write_json_string(
        file,
        async_writer_compress_used
            ? DNG_COMPRESS_PLACEMENT_WRITER
            : DNG_COMPRESS_PLACEMENT_PRODUCER);
    fputs(",\n", file);
    fprintf(file,
            "  \"async_writer_can_overlap_dng_compress\":%s,\n",
            async_writer_compress_used ? "true" : "false");
    fputs("  \"stages\":{\n", file);
    export_profile_write_stage_stats(file, "raw_read_decode_unpack_ms", 0);
    export_profile_write_stage_stats(file, "raw_read_ms", 1);
    export_profile_write_stage_stats(file, "raw_decode_ms", 1);
    export_profile_write_stage_stats(file, "raw_unpack_ms", 1);
    export_profile_write_stage_stats(file, "llrawproc_ms", 1);
    export_profile_write_stage_stats(file, "llrawproc_total_ms", 1);
    export_profile_write_stage_stats(file, "llrawproc_dark_frame_ms", 1);
    export_profile_write_stage_stats(file, "llrawproc_vertical_stripes_ms", 1);
    export_profile_write_stage_stats(file, "llrawproc_focus_pixels_ms", 1);
    export_profile_write_stage_stats(file, "llrawproc_bad_pixels_ms", 1);
    export_profile_write_stage_stats(file, "llrawproc_pattern_noise_ms", 1);
    export_profile_write_stage_stats(file, "llrawproc_pre_dualiso_fix_ms", 1);
    export_profile_write_stage_stats(file, "llrawproc_dual_iso_ms", 1);
    export_profile_write_stage_stats(file, "llrawproc_chroma_smooth_ms", 1);
    export_profile_write_stage_stats(file, "llrawproc_shared_lock_ms", 1);
    export_profile_write_stage_stats(file, "llrawproc_dualiso_refine_lock_ms", 1);
    export_profile_write_stage_stats(file, "llrawproc_publish_lock_ms", 1);
    export_profile_write_stage_stats(file, "llrawproc_other_ms", 1);
    export_profile_write_stage_stats(file, "dng_header_ms", 1);
    export_profile_write_stage_stats(file, "dng_pack_ms", 1);
    export_profile_write_stage_stats(file, "dng_compress_ms", 1);
    export_profile_write_stage_stats(file, "dng_compress_encode_ms", 1);
    export_profile_write_stage_stats(file, "dng_compress_copy_ms", 1);
    export_profile_write_stage_stats(file, "dng_compress_cleanup_ms", 1);
    export_profile_write_stage_stats(file, "payload_clone_ms", 1);
    export_profile_write_stage_stats(file, "disk_write_ms", 1);
    export_profile_write_stage_stats(file, "writer_queue_wait_ms", 1);
    export_profile_write_stage_stats(file, "queue_idle_ms", 1);
    export_profile_write_stage_stats(file, "producer_queue_idle_ms", 1);
    export_profile_write_stage_stats(file, "producer_frame_ms", 1);
    export_profile_write_stage_stats(file, "writer_completion_lag_ms", 1);
    export_profile_write_stage_stats(file, "frame_total_ms", 1);
    fputs("  },\n", file);
    fputs("  \"bottleneck\":", file);
    export_profile_write_bottleneck(file, &bottleneck);
    fputs(",\n", file);
    fputs("  \"frames\":[\n", file);
    for(size_t i = 0; i < g_export_profile_frame_count; i++)
    {
        const exportProfileFrame_t * frame = &g_export_profile_frames[i];
        if(i) fputs(",\n", file);
        fputs("    {", file);
        fputs("\"clip\":", file);
        export_profile_write_json_string(file, frame->clip_path);
        fprintf(file,
                ",\"frame_index\":%u,\"raw_input_state\":",
                frame->frame_index);
        export_profile_write_json_string(file, export_profile_raw_state_name(frame->raw_input_state));
        fputs(",\"raw_output_state\":", file);
        export_profile_write_json_string(file, export_profile_raw_state_name(frame->raw_output_state));
        fprintf(file, ",\"success\":%s", frame->success ? "true" : "false");
        fprintf(file,
                ",\"gpu_export_attempted\":%s,\"gpu_export_rc\":%d"
                ",\"gpu_export_replaced\":%s"
                ",\"gpu_export_trusted\":%s"
                ",\"gpu_export_allocated_bytes_valid\":%s"
                ",\"gpu_export_allocated_bytes\":%llu"
                ",\"gpu_export_skip_code\":%d"
                ",\"gpu_export_skip_reason\":",
                frame->gpu_export_attempted ? "true" : "false",
                frame->gpu_export_rc,
                frame->gpu_export_replaced ? "true" : "false",
                frame->gpu_export_trusted ? "true" : "false",
                frame->gpu_export_allocated_bytes_valid ? "true" : "false",
                (unsigned long long)frame->gpu_export_allocated_bytes,
                frame->gpu_export_skip_code);
        export_profile_write_json_string(file,
            export_profile_gpu_export_skip_reason(frame->gpu_export_skip_code));
        fprintf(file,
                ",\"gpu_recon_configure_evaluated\":%s"
                ",\"gpu_recon_cache_hit\":%s"
                ",\"gpu_recon_set_iso_pattern\":%s"
                ",\"gpu_recon_set_clip_reason\":",
                frame->gpu_recon_configure_evaluated ? "true" : "false",
                frame->gpu_recon_cache_hit ? "true" : "false",
                frame->gpu_recon_set_iso_pattern ? "true" : "false");
        export_profile_write_json_string(file,
            export_profile_gpu_recon_set_clip_reason(frame->gpu_recon_set_clip_reason));
        fprintf(file,
                ",\"gpu_recon_set_luts\":%s"
                ",\"gpu_recon_set_reduced_iso_notch\":%s"
                ",\"gpu_recon_configure_failed\":%s",
                frame->gpu_recon_set_luts ? "true" : "false",
                frame->gpu_recon_set_reduced_iso_notch ? "true" : "false",
                frame->gpu_recon_configure_failed ? "true" : "false");
        fprintf(file,
                ",\"dng_compress_bytes_valid\":%s"
                ",\"dng_compress_input_bytes\":%llu"
                ",\"dng_compress_output_bytes\":%llu",
                frame->dng_compress_bytes_valid ? "true" : "false",
                (unsigned long long)frame->dng_compress_input_bytes,
                (unsigned long long)frame->dng_compress_output_bytes);

        for(int stage = 0; stage < EXPORT_PROFILE_STAGE_COUNT; stage++)
        {
            if((frame->stage_mask & (1u << stage)) == 0) continue;
            fprintf(file, ",");
            export_profile_write_json_string(file, export_profile_stage_name((exportProfileStage_t)stage));
            fprintf(file, ":%.6f", frame->stages_ms[stage]);
        }

        {
            double raw_total = 0.0;
            if(export_profile_stage_value(frame, "raw_read_decode_unpack_ms", &raw_total))
            {
                fputs(",", file);
                export_profile_write_json_string(file, "raw_read_decode_unpack_ms");
                fprintf(file, ":%.6f", raw_total);
            }
        }
        {
            double writer_lag = 0.0;
            if(export_profile_stage_value(frame, "writer_completion_lag_ms", &writer_lag))
            {
                fputs(",", file);
                export_profile_write_json_string(file, "writer_completion_lag_ms");
                fprintf(file, ":%.6f", writer_lag);
            }
        }

        fputs("}", file);
    }
    fputs("\n  ]\n", file);
    fputs("}\n", file);
    fclose(file);
    export_profile_append_perf_field_log(&bottleneck);
    g_export_profile_write_in_progress = 0;
}

//MLV WB modes
enum
{
    WB_AUTO         = 0,
    WB_SUNNY        = 1,
    WB_SHADE        = 8,
    WB_CLOUDY       = 2,
    WB_TUNGSTEN     = 3,
    WB_FLUORESCENT  = 4,
    WB_FLASH        = 5,
    WB_CUSTOM       = 6,
    WB_KELVIN       = 9
};

/*****************************************************************************************************
 * Kelvin/Green to RGB Multipliers from UFRAW
 *****************************************************************************************************/

#define COLORS 3

/* Convert between Temperature and RGB.
 * Base on information from http://www.brucelindbloom.com/
 * The fit for D-illuminant between 4000K and 23000K are from CIE
 * The generalization to 2000K < T < 4000K and the blackbody fits
 * are my own and should be taken with a grain of salt.
 */
static const double XYZ_to_RGB[3][3] = {
    { 3.24071,    -0.969258,  0.0556352 },
    { -1.53726,    1.87599,    -0.203996 },
    { -0.498571,    0.0415557,  1.05707 }
};

static const double xyz_rgb[3][3] = {
    { 0.412453, 0.357580, 0.180423 },
    { 0.212671, 0.715160, 0.072169 },
    { 0.019334, 0.119193, 0.950227 }
};

static inline void temperature_to_RGB(double T, double RGB[3])
{
    int c;
    double xD, yD, X, Y, Z, max;
    // Fit for CIE Daylight illuminant
    if (T <= 4000)
    {
        xD = 0.27475e9 / (T * T * T) - 0.98598e6 / (T * T) + 1.17444e3 / T + 0.145986;
    }
    else if (T <= 7000)
    {
        xD = -4.6070e9 / (T * T * T) + 2.9678e6 / (T * T) + 0.09911e3 / T + 0.244063;
    }
    else
    {
        xD = -2.0064e9 / (T * T * T) + 1.9018e6 / (T * T) + 0.24748e3 / T + 0.237040;
    }
    yD = -3 * xD * xD + 2.87 * xD - 0.275;
    
    // Fit for Blackbody using CIE standard observer function at 2 degrees
    //xD = -1.8596e9/(T*T*T) + 1.37686e6/(T*T) + 0.360496e3/T + 0.232632;
    //yD = -2.6046*xD*xD + 2.6106*xD - 0.239156;
    
    // Fit for Blackbody using CIE standard observer function at 10 degrees
    //xD = -1.98883e9/(T*T*T) + 1.45155e6/(T*T) + 0.364774e3/T + 0.231136;
    //yD = -2.35563*xD*xD + 2.39688*xD - 0.196035;
    
    X = xD / yD;
    Y = 1;
    Z = (1 - xD - yD) / yD;
    max = 0;
    for (c = 0; c < 3; c++) {
        RGB[c] = X * XYZ_to_RGB[0][c] + Y * XYZ_to_RGB[1][c] + Z * XYZ_to_RGB[2][c];
        if (RGB[c] > max) max = RGB[c];
    }
    for (c = 0; c < 3; c++) RGB[c] = RGB[c] / max;
}

static inline void pseudoinverse (double (*in)[3], double (*out)[3], int size)
{
    double work[3][6], num;
    int i, j, k;
    
    for (i=0; i < 3; i++) {
        for (j=0; j < 6; j++)
            work[i][j] = j == i+3;
        for (j=0; j < 3; j++)
            for (k=0; k < size; k++)
                work[i][j] += in[k][i] * in[k][j];
    }
    for (i=0; i < 3; i++) {
        num = work[i][i];
        for (j=0; j < 6; j++)
            work[i][j] /= num;
        for (k=0; k < 3; k++) {
            if (k==i) continue;
            num = work[k][i];
            for (j=0; j < 6; j++)
                work[k][j] -= work[i][j] * num;
        }
    }
    for (i=0; i < size; i++)
        for (j=0; j < 3; j++)
            for (out[i][j]=k=0; k < 3; k++)
                out[i][j] += work[j][k+3] * in[i][k];
}

static inline void cam_xyz_coeff (double cam_xyz[4][3], float pre_mul[4], float rgb_cam[3][4])
{
    double cam_rgb[4][3], inverse[4][3], num;
    int i, j, k;
    
    for (i=0; i < COLORS; i++)                /* Multiply out XYZ colorspace */
        for (j=0; j < 3; j++)
            for (cam_rgb[i][j] = k=0; k < 3; k++)
                cam_rgb[i][j] += cam_xyz[i][k] * xyz_rgb[k][j];
    
    for (i=0; i < COLORS; i++) {                /* Normalize cam_rgb so that */
        for (num=j=0; j < 3; j++)                /* cam_rgb * (1,1,1) is (1,1,1,1) */
            num += cam_rgb[i][j];
        for (j=0; j < 3; j++)
            cam_rgb[i][j] /= num;
        pre_mul[i] = 1 / num;
    }
    pseudoinverse (cam_rgb, inverse, COLORS);
    for (i=0; i < 3; i++)
        for (j=0; j < COLORS; j++)
            rgb_cam[i][j] = inverse[j][i];
}


static void kelvin_green_to_multipliers(double temperature, double green, double chanMulArray[3], uint32_t cam_id)
{
    float pre_mul[4], rgb_cam[3][4];
    double cam_xyz[4][3];
    double rgbWB[3];
    double cam_rgb[3][3];
    double rgb_cam_transpose[4][3];
    int c, cc, i, j;

    int32_t * color_matrix = camidGetColorMatrix2(cam_id);
    for (i = 0; i < 9; i++)
    {
        cam_xyz[i/3][i%3] = (double)color_matrix[i*2] / (double)color_matrix[i*2 + 1];
    }
    
    for (i = 9; i < 12; i++)
    {
        cam_xyz[i/3][i%3] = 0;
    }
    
    cam_xyz_coeff (cam_xyz, pre_mul, rgb_cam);
    
    for (i = 0; i < 4; i++) for (j = 0; j < 3; j++)
    {
        rgb_cam_transpose[i][j] = rgb_cam[j][i];
    }
    
    pseudoinverse(rgb_cam_transpose, cam_rgb, 3);
    
    temperature_to_RGB(temperature, rgbWB);
    rgbWB[1] = rgbWB[1] / green;
    
    for (c = 0; c < 3; c++)
    {
        double chanMulInv = 0;
        for (cc = 0; cc < 3; cc++)
            chanMulInv += 1 / pre_mul[c] * cam_rgb[c][cc] * rgbWB[cc];
        chanMulArray[c] = 1 / chanMulInv;
    }
    
    /* normalize green multiplier */
    chanMulArray[0] /= chanMulArray[1];
    chanMulArray[2] /= chanMulArray[1];
    chanMulArray[1] = 1;
}

static void get_white_balance(mlv_wbal_hdr_t wbal_hdr, int32_t *wbal, uint32_t cam_id)
{
    if(wbal_hdr.wb_mode == WB_CUSTOM)
    {
        wbal[0] = wbal_hdr.wbgain_r; wbal[1] = wbal_hdr.wbgain_g;
        wbal[2] = wbal_hdr.wbgain_g; wbal[3] = wbal_hdr.wbgain_g;
        wbal[4] = wbal_hdr.wbgain_b; wbal[5] = wbal_hdr.wbgain_g;
    }
    else
    {
        double kelvin = 5500;
        double green = 1.0;
        
        //TODO: G/M shift, not sure how this relates to "green" parameter
        if(wbal_hdr.wb_mode == WB_AUTO || wbal_hdr.wb_mode == WB_KELVIN)
        {
            kelvin = wbal_hdr.kelvin;
        }
        else if(wbal_hdr.wb_mode == WB_SUNNY)
        {
            kelvin = 5500;
        }
        else if(wbal_hdr.wb_mode == WB_SHADE)
        {
            kelvin = 7000;
        }
        else if(wbal_hdr.wb_mode == WB_CLOUDY)
        {
            kelvin = 6000;
        }
        else if(wbal_hdr.wb_mode == WB_TUNGSTEN)
        {
            kelvin = 3200;
        }
        else if(wbal_hdr.wb_mode == WB_FLUORESCENT)
        {
            kelvin = 4000;
        }
        else if(wbal_hdr.wb_mode == WB_FLASH)
        {
            kelvin = 5500;
        }
        double chanMulArray[3];
        kelvin_green_to_multipliers(kelvin, green, chanMulArray, cam_id);
        wbal[0] = 1000000; wbal[1] = (int32_t)(chanMulArray[0] * 1000000);
        wbal[2] = 1000000; wbal[3] = (int32_t)(chanMulArray[1] * 1000000);
        wbal[4] = 1000000; wbal[5] = (int32_t)(chanMulArray[2] * 1000000);
    }
}

/*****************************************************************************************************/

static int32_t dng_clamp_double_to_int32(double value)
{
    if (value > 2147483647.0) return 2147483647;
    if (value < -2147483648.0) return (int32_t)-2147483647 - 1;
    return (int32_t)lrint(value);
}

static void dng_add_srational(int32_t value[2], const int32_t add[2])
{
    const int32_t value_den = value[1] ? value[1] : 1;
    const int32_t add_den = add[1] ? add[1] : 1;
    const double combined =
        ((double)value[0] / (double)value_den) +
        ((double)add[0] / (double)add_den);
    value[0] = dng_clamp_double_to_int32(combined * 10000.0);
    value[1] = 10000;
}


static uint16_t tiff_header[] = { byteOrderII, magicTIFF, 8, 0};

struct directory_entry {
    uint16_t tag;
    uint16_t type;
    uint32_t count;
    uint32_t value;
};

/* CDNG tag codes */
enum
{
    tcTimeCodes             = 51043,
    tcTStop                 = 51058,
    tcReelName              = 51081,
    tcCameraLabel           = 51105,
};

static uint32_t add_array(int32_t * array, uint8_t * buffer, uint32_t * data_offset, size_t length)
{
    uint32_t result = *data_offset;
    memcpy(buffer + result, array, length * sizeof(int32_t));
    *data_offset += length * sizeof(int32_t);
    return result;
}

static uint32_t add_string(const char * str, uint8_t * buffer, uint32_t * data_offset)
{
    uint32_t result = 0;
    size_t length = strlen(str) + 1;
    if(length <= 4)
    {
        //we can fit in 4 bytes, so just pack the string into result
        memcpy(&result, str, length);
    }
    else
    {
        result = *data_offset;
        memcpy(buffer + result, str, length);
        *data_offset += length;
        //align to 2 bytes
        if(*data_offset % 2) *data_offset += 1;
    }
    return result;
}

static uint32_t add_rational(int32_t numerator, int32_t denominator, uint8_t * buffer, uint32_t * data_offset)
{
    uint32_t result = *data_offset;
    memcpy(buffer + *data_offset, &numerator, sizeof(int32_t));
    *data_offset += sizeof(int32_t);
    memcpy(buffer + *data_offset, &denominator, sizeof(int32_t));
    *data_offset += sizeof(int32_t);
    return result;
}

static inline uint8_t to_tc_byte(int value)
{
    return (((value / 10) << 4) | (value % 10));
}

static uint32_t add_timecode(double framerate, int frame, uint8_t * buffer, uint32_t * data_offset)
{
    uint32_t result = *data_offset;
    memset(buffer + *data_offset, 0, 8);
    int hours, minutes, seconds, frames;
    
    /*
    //use drop frame if the framerate is close to 30 / 1.001
    int drop_frame = round((1.0 - framerate / ceil(framerate)) * 1000) == 1 && ceil(framerate) == 30;
    
    if (drop_frame)
    {
        int d = frame / 17982;
        int m = frame % 17982;
        int f = frame + 18 * d + 2 * (MAX(0, m - 2) / 1798);
        
        hours = ((f / 30) / 60) / 60;
        minutes = ((f / 30) / 60) % 60;
        seconds = (f / 30) % 60;
        frames = f % 30;
    }
    */
    
    //round the framerate to the next largest integral framerate
    //tc will not match real world time if framerate is not an integer
    double time = framerate == 0 ? 0 : frame / (framerate > 1 ? round(framerate) : framerate);
    hours = (int)floor(time / 3600);
    minutes = ((int)floor(time / 60)) % 60;
    seconds = ((int)floor(time)) % 60;
    frames = framerate > 1 ? (frame % ((int)round(framerate))) : 0;
    
    buffer[*data_offset] = to_tc_byte(frames) & 0x3F;
    //if(drop_frame) buffer[*data_offset] = buffer[*data_offset] | (1 << 7); //set the drop frame bit
    buffer[*data_offset + 1] = to_tc_byte(seconds) & 0x7F;
    buffer[*data_offset + 2] = to_tc_byte(minutes) & 0x7F;
    buffer[*data_offset + 3] = to_tc_byte(hours) & 0x3F;
    
    *data_offset += 8;
    return result;
}

static void add_ifd(struct directory_entry * ifd, uint8_t * header, size_t * position, int count, uint32_t next_ifd_offset)
{
    *(uint16_t*)(header + *position) = count;
    *position += sizeof(uint16_t);
    memcpy(header + *position, ifd, count * sizeof(struct directory_entry));
    *position += count * sizeof(struct directory_entry);
    memcpy(header + *position, &next_ifd_offset, sizeof(uint32_t));
    *position += sizeof(uint32_t);
}

static char * format_datetime(char * datetime,
                              size_t datetime_capacity,
                              mlvObject_t * mlv_data,
                              uint32_t frame_index)
{
    /* VIDF is mutable decode scratch and cache workers can advance it while a
     * different frame is exported.  Bind DateTime to the indexed target frame
     * instead, which is immutable after clip indexing. */
    const uint64_t frame_timestamp = mlv_data->video_index[frame_index].frame_time;
    /* MCRAW currently indexes milliseconds and CinemaDNG folders use a
     * synthetic ordinal. Their historical DateTime behavior is clip-local
     * RTCI with no frame offset, so preserve it until those formats expose a
     * canonical microsecond timestamp. */
    const int source_has_mlv_microsecond_timestamps =
        (mlv_data->MLVI.videoClass & (MLV_VIDEO_CLASS_FLAG_MCRAW
                                      | MLV_VIDEO_CLASS_FLAG_DNGSEQ)) == 0;
    const uint64_t elapsed_seconds = source_has_mlv_microsecond_timestamps
        && frame_timestamp >= mlv_data->RTCI.timestamp
            ? (frame_timestamp - mlv_data->RTCI.timestamp) / 1000000u
            : 0u;
    const uint64_t seconds = (uint64_t)mlv_data->RTCI.tm_sec + elapsed_seconds;
    const uint64_t minutes = (uint64_t)mlv_data->RTCI.tm_min + seconds / 60u;
    const uint64_t hours = (uint64_t)mlv_data->RTCI.tm_hour + minutes / 60u;
    const uint64_t days = (uint64_t)mlv_data->RTCI.tm_mday + hours / 24u;
    //TODO: days could also overflow in the month, but this is no longer simple modulo arithmetic like with hr:min:sec
    snprintf(datetime,
             datetime_capacity,
             "%04d:%02d:%02llu %02llu:%02llu:%02llu",
             1900 + mlv_data->RTCI.tm_year,
             mlv_data->RTCI.tm_mon + 1,
             (unsigned long long)days,
             (unsigned long long)(hours % 24u),
             (unsigned long long)(minutes % 60u),
             (unsigned long long)(seconds % 60u));
    return datetime;
}

int dngFormatDateTimeForFrameForTesting(mlvObject_t * mlv_data,
                                        uint32_t frame_index,
                                        char * datetime,
                                        size_t datetime_capacity)
{
    if(!mlv_data || !mlv_data->video_index || !datetime
       || datetime_capacity == 0 || frame_index >= mlv_data->frames) {
        return 0;
    }

    format_datetime(datetime, datetime_capacity, mlv_data, frame_index);
    return 1;
}

/* returns the size of uncompressed image data. does not include header */
static size_t dng_get_image_size(mlvObject_t * mlv_data, int size_mode, uint64_t frame_index)
{
    if(!mlv_data) return 0;
    switch(size_mode)
    {
        case IMG_SIZE_PACKED:
        {
            const uint32_t bpp = mlv_data->RAWI.raw_info.bits_per_pixel;
            if(mlv_data->RAWI.xRes == 0 || mlv_data->RAWI.yRes == 0
               || bpp == 0 || bpp > 16
               || (size_t)mlv_data->RAWI.xRes > SIZE_MAX / (size_t)mlv_data->RAWI.yRes)
                return 0;
            const size_t pixels = (size_t)mlv_data->RAWI.xRes * (size_t)mlv_data->RAWI.yRes;
            if(pixels > SIZE_MAX / (size_t)bpp) return 0;
            const size_t bits = pixels * (size_t)bpp;
            /* The legacy pack/unpack API exposes uint16_t words rather than a
             * byte capacity. Refuse a partial final word so every caller and
             * the bit helpers agree on the exact writable extent. */
            return (bits & 15u) == 0 ? bits / 8u : 0;
        }
            break;
        case IMG_SIZE_LOSLESS:
            return mlv_data->video_index[frame_index].frame_size;
            break;
        case IMG_SIZE_UNPACKED:
        default:
            if(mlv_data->RAWI.xRes == 0 || mlv_data->RAWI.yRes == 0
               || (size_t)mlv_data->RAWI.xRes > SIZE_MAX / (size_t)mlv_data->RAWI.yRes)
                return 0;
            {
                const size_t pixels = (size_t)mlv_data->RAWI.xRes * (size_t)mlv_data->RAWI.yRes;
                return pixels <= SIZE_MAX / sizeof(uint16_t)
                    ? pixels * sizeof(uint16_t) : 0;
            }
            break;
    }
}

int loadDngPropertiesString(char *props_buffer, char *key, char *value, int max_size)
{
    if (props_buffer == NULL) {
        return -1;
    }

    char *p = strstr(props_buffer, key);
    char *d = value;

    int len = 0;

    if (p != NULL)
    {
        p += strlen(key) + 2;

        while (*p != 0 && *p != '\n' && *p != '\r' && len < max_size - 1)
        {
            *d++ = *p++;
            len++;
        }
    }

    *d = 0;

    return len;
}

int loadDngPropertiesInt(char *props_buffer, char *key, int *value)
{
    if (props_buffer == NULL) {
        return -1;
    }

    int res = 0;

    char *p = strstr(props_buffer, key);

    if (p != NULL)
    {
        p += strlen(key) + 2;

        res = atoi(p);
    }

    *value = res;

    return res;
}

/* generates the CDNG header. The result is written into dng_data struct */
static void dng_fill_header(mlvObject_t * mlv_data, dngObject_t * dng_data, uint32_t frame_index, const char *props_filename)
{
    uint8_t * header = dng_data->header_buf;
    size_t position = 0;
    if(header)
    {
        memset(header, 0 , HEADER_SIZE);
        memcpy(header + position, tiff_header, sizeof(tiff_header));
        position += sizeof(tiff_header);
        
        uint32_t exif_ifd_offset = (uint32_t)(position + sizeof(uint16_t) + IFD0_COUNT * sizeof(struct directory_entry) + sizeof(uint32_t));
        uint32_t data_offset = exif_ifd_offset + sizeof(uint16_t) + EXIF_IFD_COUNT * sizeof(struct directory_entry) + sizeof(uint32_t);

        camera_id_t *camid = camidGet(mlv_data->IDNT.cameraModel);

        /* Use camid from mlv_data if current cam is default */
        if (!camid->cameraModel) {
            camid = &mlv_data->camid;
        }

        char *props_buffer = NULL;

        if (props_filename != NULL)
        {
            FILE *fd = fopen(props_filename, "rb");

            if (fd != NULL)
            {
                fseek(fd, 0, SEEK_END);
                long file_size = ftell(fd);
                fseek(fd, 0, SEEK_SET);

                props_buffer = (char*)malloc(file_size + 1);
                fread(props_buffer, file_size, 1, fd);
                props_buffer[file_size] = '\0';
                fclose(fd);
            }
        }

        /* 'Make' Tag */
        char make[33] = { 0 };
        memcpy(make, mlv_data->IDNT.cameraName, 32);
        char * space = strchr(make, ' ');
        if(space) *space = 0x0;

        /* 'Camera Model Name' Tag */
        char model[33] = { 0 };
        memcpy(model, mlv_data->IDNT.cameraName, 32);

        /* 'Camera Serial Number' Tag */
        char serial[33] = { 0 };
        memcpy(serial, mlv_data->IDNT.cameraSerial, 32);
        
        /* 'Unique Camera Model' Tag */
        const char * unique_model = camid->cameraName[UNIQ];

        char unique_model2[64] = "";
        if (loadDngPropertiesString(props_buffer, "UniqueCameraModel", unique_model2, 64) > 0) {
            unique_model = unique_model2;
        }

        int black_level = mlv_data->llrawproc->dng_black_level;
        loadDngPropertiesInt(props_buffer, "BlackLevel", &black_level);

        int white_level = mlv_data->llrawproc->dng_white_level;
        loadDngPropertiesInt(props_buffer, "WhiteLevel", &white_level);

        if(dng_data->overrides.enabled)
        {
            if(dng_data->overrides.black_level_enabled)
            {
                black_level = dng_data->overrides.black_level;
            }
            if(dng_data->overrides.white_level_enabled)
            {
                white_level = dng_data->overrides.white_level;
            }
        }

        /* Focal resolution stuff. Work on local copies; the sampling/aspect
           adjustments below must not mutate the shared camera database. */
        int32_t focal_resolution_x[2] = { camid->focal_resolution_x[0], camid->focal_resolution_x[1] };
        int32_t focal_resolution_y[2] = { camid->focal_resolution_y[0], camid->focal_resolution_y[1] };

        /* Picture aspect ratio */
        int manual_ar = 0;
        int32_t pic_ar[4] = {1,1,1,1};
        int32_t * par = NULL;
        if(dng_data->par[0])
        {
#ifndef STDOUT_SILENT
            //printf("cDNG: manual aspect ratio used\n");
#endif
            manual_ar = 1;
            par = dng_data->par;
        }
        else
        {
#ifndef STDOUT_SILENT
            printf("cDNG: auto detected aspect ratio used\n");
#endif
            par = pic_ar;
        }

        /* If RAWC block present calculate AR and FR from binning/skipping values */
        if(mlv_data->RAWC.blockType[0])
        {
            int sampling_x = mlv_data->RAWC.binning_x + mlv_data->RAWC.skipping_x;
            int sampling_y = mlv_data->RAWC.binning_y + mlv_data->RAWC.skipping_y;

            if(!manual_ar)
            {
                par[2] = sampling_y; par[3] = sampling_x;
            }

            focal_resolution_x[1] = focal_resolution_x[1] * sampling_x;
            focal_resolution_y[1] = focal_resolution_y[1] * sampling_y;
        }
        else // use old method to calculate aspect ratio and detect crop_rec
        {
            double rawW = mlv_data->RAWI.raw_info.active_area.x2 - mlv_data->RAWI.raw_info.active_area.x1;
            double rawH = mlv_data->RAWI.raw_info.active_area.y2 - mlv_data->RAWI.raw_info.active_area.y1;
            double aspect_ratio = rawW / rawH;
            //check the aspect ratio of the original raw buffer, if it's > 2 and we're not in crop mode, then this is probably squeezed footage
            if(aspect_ratio > 2.0 && rawH <= 720 && llrpDetectFocusDotFixMode(mlv_data) != 2)
            {
                if(!manual_ar)
                {
                    // 5x3 line skpping
                    par[2] = 5; par[3] = 3;
                }

                focal_resolution_x[1] = focal_resolution_x[1] * 3;
                focal_resolution_y[1] = focal_resolution_y[1] * 5;
            }
            //if the width is larger than 2000, we're probably not in crop mode
            else if(rawW < 2000)
            {
                focal_resolution_x[1] = focal_resolution_x[1] * 3;
                focal_resolution_y[1] = focal_resolution_y[1] * 3;
            }
        }

        /* Clamp the DNG tag in the local dng_active_area below. A single-frame
         * export borrows the viewer's RAWI, including its source identity. */
        /* FPS stuff*/
        int32_t frame_rate[2] = {mlv_data->MLVI.sourceFpsNom, mlv_data->MLVI.sourceFpsDenom};
        if(dng_data->fps_float > 0)
        {
            frame_rate[0] = (int32_t)(dng_data->fps_float * 1000);
            frame_rate[1] = 1000;
        }
        double frame_rate_f = frame_rate[1] == 0 ? 0 : (double)frame_rate[0] / (double)frame_rate[1];
        
        /* Date */
        char datetime[255];

        /* Baseline exposure stuff */
        mlv_dng_frame_grade_t dng_frame_grade;
        memset(&dng_frame_grade, 0, sizeof(dng_frame_grade));
        const int has_dng_frame_grade =
            isDngFolderLoaded(mlv_data)
            && getMlvDngFrameGradeEx(mlv_data, frame_index, 0, &dng_frame_grade);

        int32_t basline_exposure[2] = {
            has_dng_frame_grade ? dng_frame_grade.exposure_bias[0] : mlv_data->RAWI.raw_info.exposure_bias[0],
            has_dng_frame_grade ? dng_frame_grade.exposure_bias[1] : mlv_data->RAWI.raw_info.exposure_bias[1]
        };
        if(basline_exposure[1] == 0)
        {
            basline_exposure[0] = 0;
            basline_exposure[1] = 1;
        }
        if(dng_data->overrides.enabled
        && dng_data->overrides.baseline_exposure_enabled)
        {
            if(dng_data->overrides.baseline_exposure_replace)
            {
                basline_exposure[0] = dng_data->overrides.baseline_exposure[0];
                basline_exposure[1] = dng_data->overrides.baseline_exposure[1];
                if(basline_exposure[1] == 0)
                {
                    basline_exposure[0] = 0;
                    basline_exposure[1] = 1;
                }
            }
            else
            {
                dng_add_srational(basline_exposure,
                                  dng_data->overrides.baseline_exposure);
            }
        }

        int32_t dng_active_area[4] = {
            mlv_data->RAWI.raw_info.dng_active_area[0],
            mlv_data->RAWI.raw_info.dng_active_area[1],
            mlv_data->RAWI.raw_info.dng_active_area[2],
            mlv_data->RAWI.raw_info.dng_active_area[3]
        };
        if(dng_active_area[0] < 0 || dng_active_area[1] < 0
           || dng_active_area[2] <= dng_active_area[0]
           || dng_active_area[3] <= dng_active_area[1]
           || (uint32_t)dng_active_area[2] > mlv_data->RAWI.yRes
           || (uint32_t)dng_active_area[3] > mlv_data->RAWI.xRes)
        {
            dng_active_area[0] = 0;
            dng_active_area[1] = 0;
            dng_active_area[2] = mlv_data->RAWI.yRes;
            dng_active_area[3] = mlv_data->RAWI.xRes;
        }
        const int32_t active_width = dng_active_area[3] - dng_active_area[1];
        const int32_t active_height = dng_active_area[2] - dng_active_area[0];
        int32_t default_crop_origin[2] = {
            mlv_data->RAWI.raw_info.crop.origin[0],
            mlv_data->RAWI.raw_info.crop.origin[1]
        };
        int32_t default_crop_size[2] = {
            mlv_data->RAWI.raw_info.crop.size[0],
            mlv_data->RAWI.raw_info.crop.size[1]
        };
        if(default_crop_origin[0] < 0 || default_crop_origin[1] < 0
           || default_crop_size[0] <= 0 || default_crop_size[1] <= 0
           || default_crop_origin[0] > UINT16_MAX
           || default_crop_origin[1] > UINT16_MAX
           || default_crop_size[0] > UINT16_MAX
           || default_crop_size[1] > UINT16_MAX
           || (int64_t)default_crop_origin[0] + default_crop_size[0] > active_width
           || (int64_t)default_crop_origin[1] + default_crop_size[1] > active_height)
        {
            default_crop_origin[0] = 0;
            default_crop_origin[1] = 0;
            default_crop_size[0] = active_width;
            default_crop_size[1] = active_height;
        }

        /* Time code stuff */
        //number of frames since midnight
        int tc_frame = (int)mlv_data->video_index[frame_index].frame_number;// + (uint64_t)((mlv_data->RTCI.tm_hour * 3600 + mlv_data->RTCI.tm_min * 60 + mlv_data->RTCI.tm_sec) * mlv_data->MLVI.sourceFpsNom) / (uint64_t)mlv_data->MLVI.sourceFpsDenom;
        
        /* White balance stuff */
        int32_t wbal[6];
        if(has_dng_frame_grade && dng_frame_grade.has_as_shot_neutral)
        {
            memcpy(wbal, dng_frame_grade.as_shot_neutral, sizeof(wbal));
        }
        else
        {
            mlv_wbal_hdr_t effective_wbal = mlv_data->WBAL;
            if(has_dng_frame_grade)
            {
                effective_wbal.wb_mode = WB_CUSTOM;
                effective_wbal.wbgain_r = dng_frame_grade.wb_gains[0];
                effective_wbal.wbgain_g = dng_frame_grade.wb_gains[1];
                effective_wbal.wbgain_b = dng_frame_grade.wb_gains[2];
            }
            get_white_balance(effective_wbal, wbal, mlv_data->IDNT.cameraModel);
        }
        if(dng_data->overrides.enabled
        && dng_data->overrides.as_shot_neutral_enabled)
        {
            memcpy(wbal,
                   dng_data->overrides.as_shot_neutral,
                   sizeof(wbal));
        }

        uint32_t cfa_pattern = mlv_data->RAWI.raw_info.cfa_pattern;
        if (cfa_pattern == 0) {
            cfa_pattern = 0x02010100;   // RGGB
        }

        /* tcReelName — pick the basename after the last path separator.
         * Handle both '/' and '\\' on every platform because Qt / CLI
         * paths on Windows often arrive with forward slashes. If we only
         * checked one separator the wrong flavour leaked the whole
         * absolute path into tcReelName and made DNG output
         * host-path-dependent — see
         * .claude/profiling/20260422-clipgolden-investigation/findings.md.
         */
        /* The viewer still owns the original path after a frame export. */
        const char *base = mlv_data->path;
        const char *slash = strrchr(base, '/');
        if (slash) base = slash + 1;
        slash = strrchr(base, '\\');
        if (slash) base = slash + 1;
        const char *dot = strrchr(base, '.');
        size_t length = dot ? (size_t)(dot - base) : strlen(base);
        char reel_name[256];
        if (length >= sizeof(reel_name)) length = sizeof(reel_name) - 1;
        memcpy(reel_name, base, length);
        reel_name[length] = '\0';


        /* Fill up IFD structs */
        struct directory_entry IFD0[IFD0_COUNT] =
        {
            {tcNewSubFileType,              ttLong,     1,      sfMainImage},
            {tcImageWidth,                  ttLong,     1,      mlv_data->RAWI.xRes},
            {tcImageLength,                 ttLong,     1,      mlv_data->RAWI.yRes},
            {tcBitsPerSample,               ttShort,    1,      mlv_data->llrawproc->dng_bit_depth},
            {tcCompression,                 ttShort,    1,      (!(dng_data->raw_output_state % 2)) ? ccUncompressed : ccJPEG},
            {tcPhotometricInterpretation,   ttShort,    1,      piCFA},
            {tcFillOrder,                   ttShort,    1,      1},
            {tcMake,                        ttAscii,    STRING_ENTRY(make, header, &data_offset)},
            {tcModel,                       ttAscii,    STRING_ENTRY(model, header, &data_offset)},
            {tcStripOffsets,                ttLong,     1,      (uint32_t)HEADER_SIZE},
            {tcOrientation,                 ttShort,    1,      1},
            {tcSamplesPerPixel,             ttShort,    1,      1},
            {tcRowsPerStrip,                ttShort,    1,      mlv_data->RAWI.yRes},
            {tcStripByteCounts,             ttLong,     1,      dng_data->image_size},
            {tcPlanarConfiguration,         ttShort,    1,      pcInterleaved},
            {tcSoftware,                    ttAscii,    STRING_ENTRY(SOFTWARE_NAME, header, &data_offset)},
            {tcDateTime,                    ttAscii,    STRING_ENTRY(format_datetime(datetime, sizeof(datetime), mlv_data, frame_index), header, &data_offset)},
            {tcCFARepeatPatternDim,         ttShort,    2,      0x00020002}, //2x2
            {tcCFAPattern,                  ttByte,     4,      cfa_pattern},
            {tcExifIFD,                     ttLong,     1,      exif_ifd_offset},
            {tcDNGVersion,                  ttByte,     4,      0x00000401}, //1.4.0.0 in little endian
            {tcUniqueCameraModel,           ttAscii,    STRING_ENTRY(unique_model, header, &data_offset)},
            {tcBlackLevel,                  ttLong,     1,      black_level},
            {tcWhiteLevel,                  ttLong,     1,      white_level},
            {tcDefaultScale,                ttRational, RATIONAL_ENTRY(par, header, &data_offset, 4)},
            {tcDefaultCropOrigin,           ttShort,    2,      PACK(default_crop_origin)},
            {tcDefaultCropSize,             ttShort,    2,      PACK(default_crop_size)},
            {tcColorMatrix1,                ttSRational,RATIONAL_ENTRY(camid->ColorMatrix1, header, &data_offset, 18)},
            {tcColorMatrix2,                ttSRational,RATIONAL_ENTRY(camid->ColorMatrix2, header, &data_offset, 18)},
            {tcAsShotNeutral,               ttRational, RATIONAL_ENTRY(wbal, header, &data_offset, 6)},
            {tcBaselineExposure,            ttSRational,RATIONAL_ENTRY(basline_exposure, header, &data_offset, 2)},
            {tcCameraSerialNumber,          ttAscii,    STRING_ENTRY(serial, header, &data_offset)},
            {tcCalibrationIlluminant1,      ttShort,    1,      lsStandardLightA},
            {tcCalibrationIlluminant2,      ttShort,    1,      lsD65},
            {tcActiveArea,                  ttLong,     ARRAY_ENTRY(dng_active_area, header, &data_offset, 4)},
            {tcForwardMatrix1,              ttSRational,RATIONAL_ENTRY(camid->ForwardMatrix1, header, &data_offset, 18)},
            {tcForwardMatrix2,              ttSRational,RATIONAL_ENTRY(camid->ForwardMatrix2, header, &data_offset, 18)},
            {tcTimeCodes,                   ttByte,     8,      add_timecode(frame_rate_f, tc_frame, header, &data_offset)},
            {tcFrameRate,                   ttSRational,RATIONAL_ENTRY(frame_rate, header, &data_offset, 2)},
            {tcReelName,                    ttAscii,    STRING_ENTRY(reel_name, header, &data_offset)},
            {tcBaselineExposureOffset,      ttSRational,RATIONAL_ENTRY2(0, 1, header, &data_offset)},
        };
        
        struct directory_entry EXIF_IFD[EXIF_IFD_COUNT] =
        {
            {tcExposureTime,                ttRational, RATIONAL_ENTRY2((int32_t)mlv_data->EXPO.shutterValue, 1000000, header, &data_offset)},
            {tcFNumber,                     ttRational, RATIONAL_ENTRY2(mlv_data->LENS.aperture, 100, header, &data_offset)},
            {tcISOSpeedRatings,             ttShort,    1,      mlv_data->EXPO.isoValue},
            {tcSensitivityType,             ttShort,    1,      stISOSpeed},
            {tcExifVersion,                 ttUndefined,4,      0x30333230},
            {tcSubjectDistance,             ttRational, RATIONAL_ENTRY2(mlv_data->LENS.focalDist, 1, header, &data_offset)},
            {tcFocalLength,                 ttRational, RATIONAL_ENTRY2(mlv_data->LENS.focalLength, 1, header, &data_offset)},
            {tcFocalPlaneXResolutionExif,   ttRational, RATIONAL_ENTRY(focal_resolution_x, header, &data_offset, 2)},
            {tcFocalPlaneYResolutionExif,   ttRational, RATIONAL_ENTRY(focal_resolution_y, header, &data_offset, 2)},
            {tcFocalPlaneResolutionUnitExif,ttShort,    1,      camid->focal_unit}, //inches
            {tcLensModelExif,               ttAscii,    STRING_ENTRY((char*)mlv_data->LENS.lensName, header, &data_offset)},
        };
        
        /* update the StripOffsets to the correct location
           the image data starts where our extra data ends */
        IFD0[9].value = data_offset;

        add_ifd(IFD0, header, &position, IFD0_COUNT, 0);
        add_ifd(EXIF_IFD, header, &position, EXIF_IFD_COUNT, 0);
        
        /* set real header size */
        dng_data->header_size = data_offset;

        if (props_buffer != NULL) {
            free(props_buffer);
        }
    }
}

/* unpack bits to 16 bit little endian and converts to real 14bit if less then 14bit depth detected
   output_buffer - the buffer where the result will be written
   input_buffer - a buffer containing the packed imaged data
   width - image width
   height - image height
   bpp - raw data bits per pixel
*/
void dng_unpack_image_bits(uint16_t * output_buffer, uint16_t * input_buffer, int width, int height, uint32_t bpp)
{
    if (!output_buffer || !input_buffer || width <= 0 || height <= 0 || bpp == 0 || bpp > 16
        || (size_t)width > SIZE_MAX / (size_t)height) {
        return;
    }
    const size_t pixel_count = (size_t)width * (size_t)height;
    if (pixel_count > SIZE_MAX / (size_t)bpp) {
        return;
    }
    const size_t packed_words = (pixel_count * (size_t)bpp + 15u) / 16u;
    uint32_t mask = bpp == 16u ? UINT16_MAX : ((UINT32_C(1) << bpp) - 1u);
    uint16_t *packed_bits = input_buffer;
    uint16_t *unpacked_bits = output_buffer;

    #pragma omp parallel for
    for (size_t pixel_index = 0; pixel_index < pixel_count; pixel_index++)
    {
        const size_t bits_offset = pixel_index * (size_t)bpp;
        const size_t bits_address = bits_offset / 16u;
        const uint32_t bits_shift = (uint32_t)(bits_offset % 16u);

        const uint32_t first_bits = 16u - bits_shift;
        uint32_t data;
        if (first_bits >= bpp) {
            data = (uint32_t)packed_bits[bits_address] >> (first_bits - bpp);
        } else {
            const uint32_t remaining_bits = bpp - first_bits;
            const uint32_t low_part = (uint32_t)packed_bits[bits_address]
                & ((UINT32_C(1) << first_bits) - 1u);
            const uint32_t high_part = bits_address + 1u < packed_words
                ? (uint32_t)packed_bits[bits_address + 1u] >> (16u - remaining_bits)
                : 0u;
            data = (low_part << remaining_bits) | high_part;
        }
        unpacked_bits[pixel_index] = (uint16_t)(data & mask);
    }
}

/* pack bits to 16 bit little endian and convert to big endian (raw payload DNG spec)
   output_buffer - the buffer where the result will be written
   input_buffer - a buffer containing the unpacked imaged data
   width - image width
   height - image height
   bpp - raw data bits per pixel 
*/
void dng_pack_image_bits(uint16_t * output_buffer, uint16_t * input_buffer, int width, int height, uint32_t bpp, int big_endian)
{
    if (!output_buffer || !input_buffer || width <= 0 || height <= 0 || bpp == 0 || bpp > 16
        || (size_t)width > SIZE_MAX / (size_t)height) {
        return;
    }
    const size_t pixel_count = (size_t)width * (size_t)height;
    if (pixel_count > SIZE_MAX / (size_t)bpp) {
        return;
    }
    const size_t total_bits = pixel_count * (size_t)bpp;
    /* All production callers retain 16-bit-word packed payloads. Refuse an
     * odd trailing byte because this legacy pointer-only API has no capacity
     * parameter with which to prove that a final full word is writable. */
    if ((total_bits & 15u) != 0) {
        return;
    }
    const size_t packed_words = (total_bits + 15u) / 16u;
    const uint32_t mask = bpp == 16u ? UINT16_MAX : ((UINT32_C(1) << bpp) - 1u);
    uint16_t *unpacked_bits = input_buffer;
    uint16_t *packed_bits = output_buffer;

    memset(packed_bits, 0, packed_words * sizeof(*packed_bits));
    for (size_t pixel_index = 0; pixel_index < pixel_count; pixel_index++)
    {
        const size_t bits_offset = pixel_index * (size_t)bpp;
        const size_t bits_address = bits_offset / 16u;
        const uint32_t bits_shift = (uint32_t)(bits_offset % 16u);
        const uint32_t first_bits = 16u - bits_shift;
        const uint32_t data = (uint32_t)unpacked_bits[pixel_index] & mask;

        if (first_bits >= bpp) {
            packed_bits[bits_address] = (uint16_t)(packed_bits[bits_address]
                | (uint16_t)(data << (first_bits - bpp)));
        } else {
            const uint32_t remaining_bits = bpp - first_bits;
            packed_bits[bits_address] = (uint16_t)(packed_bits[bits_address]
                | (uint16_t)(data >> remaining_bits));
            if (bits_address + 1u < packed_words) {
                packed_bits[bits_address + 1u] = (uint16_t)(packed_bits[bits_address + 1u]
                    | (uint16_t)(data << (16u - remaining_bits)));
            }
        }
    }

    if (big_endian) {
        for (size_t word_index = 0; word_index < packed_words; ++word_index) {
            packed_bits[word_index] = ROL16(packed_bits[word_index], 8);
        }
    }
}

/* decompress LJ92 image to output_buffer */
int dng_decompress_image(uint16_t * output_buffer, size_t output_buffer_capacity, uint16_t * input_buffer, size_t input_buffer_size, int width, int height, uint32_t bpp)
{
    if (!output_buffer || !input_buffer || input_buffer_size == 0 || input_buffer_size > (size_t)INT_MAX
        || width <= 0 || height <= 0
        || (size_t)width > SIZE_MAX / (size_t)height
        || (size_t)width * (size_t)height > SIZE_MAX / sizeof(uint16_t)) {
        return LJ92_ERROR_CORRUPT;
    }
    const size_t expected_pixels = (size_t)width * (size_t)height;
    const size_t expected_bytes = expected_pixels * sizeof(uint16_t);
    if (output_buffer_capacity < expected_bytes || bpp == 0 || bpp > 16) {
        return LJ92_ERROR_CORRUPT;
    }
    int components = 1;
    int decoded_bpp = 0;
    lj92 decoder_object;

    const uint32_t expected_bpp = bpp;
    if (mlvAnalysisStopped()) return LJ92_ERROR_CORRUPT;
    int ret = lj92_open(&decoder_object, (uint8_t*)input_buffer, input_buffer_size, &width, &height, &decoded_bpp, &components);
    if(ret != LJ92_ERROR_NONE)
    {
#ifndef STDOUT_SILENT
        printf("LJ92 decoder: Failed with error code (%d)\n", ret);
#endif
        memset(output_buffer, 0, expected_bytes);
        return ret;
    }

    size_t decoded_pixels = 0;
    if (width <= 0 || height <= 0 || components <= 0
        || (size_t)width > SIZE_MAX / (size_t)height
        || (size_t)width * (size_t)height > SIZE_MAX / (size_t)components) {
        ret = LJ92_ERROR_CORRUPT;
    } else {
        decoded_pixels = (size_t)width * (size_t)height * (size_t)components;
    }
    /* Native output is one component. Retain compatibility with valid
     * two-component lossless JPEGs only when their decoded sample total and
     * bit depth match the caller's retained RAW geometry exactly. */
    if (ret == LJ92_ERROR_NONE
        && ((components != 1 && components != 2) || decoded_bpp != (int)expected_bpp
            || decoded_pixels != expected_pixels || expected_pixels > (size_t)INT_MAX)) {
        ret = LJ92_ERROR_CORRUPT;
    }
    if (ret == LJ92_ERROR_NONE) {
        if (mlvAnalysisStopped()) { lj92_close(decoder_object); return LJ92_ERROR_CORRUPT; }
        ret = lj92_decode(decoder_object, output_buffer, (int)expected_pixels, 0, NULL, 0);
    }
    if(ret != LJ92_ERROR_NONE)
    {
#ifndef STDOUT_SILENT
        printf("LJ92 decoder: Failed with error code (%d)\n", ret);
#endif
        memset(output_buffer, 0, expected_bytes);
    }

    lj92_close(decoder_object);
    return ret;
}

int dng_lj92_output_capacity(int width, int height, size_t * output_capacity)
{
    if (!output_capacity || width <= 0 || height <= 1 || (height & 1) != 0
        || width > UINT16_MAX / 2 || height / 2 > UINT16_MAX
        || (size_t)width > SIZE_MAX / (size_t)height) {
        return 0;
    }
    const size_t input_pixels = (size_t)width * (size_t)height;
    if (input_pixels > (SIZE_MAX - 200u) / 3u) {
        return 0;
    }
    const int encoded_width = width * 2;
    const int encoded_height = height / 2;
    if (encoded_height <= 0 || encoded_width > INT_MAX / encoded_height
        || encoded_width * encoded_height > (INT_MAX - 200) / 3) {
        return 0;
    }
    *output_capacity = input_pixels * 3u + 200u;
    return 1;
}

static int dng_compress_image_profiled(uint16_t * output_buffer,
                                       size_t output_buffer_capacity,
                                       uint16_t * input_buffer,
                                       size_t * output_buffer_size,
                                       int width,
                                       int height,
                                       uint32_t bpp,
                                       exportProfileFrame_t * profile_frame)
{
    if (!output_buffer || !input_buffer || !output_buffer_size
        || width <= 0 || height <= 0 || bpp == 0 || bpp > 16 || width > INT_MAX / 2
        || (size_t)width > SIZE_MAX / (size_t)height
        || (size_t)width * (size_t)height > SIZE_MAX / sizeof(uint16_t)) {
        if (output_buffer_size) *output_buffer_size = 0;
        return LJ92_ERROR_CORRUPT;
    }
    size_t maximum_encoded_size = 0;
    if (!dng_lj92_output_capacity(width, height, &maximum_encoded_size)
        || output_buffer_capacity == 0) {
        *output_buffer_size = 0;
        return LJ92_ERROR_CORRUPT;
    }
    uint8_t * compressed = NULL;
    int new_width = width * 2;
    int new_height = height / 2;

    double profile_stage_start = export_profile_stage_begin(profile_frame);
    if (new_height <= 0 || new_width > INT_MAX / new_height) {
        return LJ92_ERROR_CORRUPT;
    }
    int encoded_length = 0;
    int ret = lj92_encode(input_buffer, new_width, new_height, (int)bpp,
                          new_width * new_height, 0, NULL, 0,
                          &compressed, &encoded_length);
    if (ret == LJ92_ERROR_NONE
        && (!compressed || encoded_length < 0
            || (size_t)encoded_length > maximum_encoded_size
            || (size_t)encoded_length > output_buffer_capacity)) {
        ret = LJ92_ERROR_CORRUPT;
    }
    export_profile_stage_end(profile_frame, EXPORT_PROFILE_DNG_COMPRESS_ENCODE, profile_stage_start);

    if(ret == LJ92_ERROR_NONE)
    {
        *output_buffer_size = (size_t)encoded_length;
        profile_stage_start = export_profile_stage_begin(profile_frame);
        memcpy(output_buffer, compressed, *output_buffer_size);
        export_profile_stage_end(profile_frame, EXPORT_PROFILE_DNG_COMPRESS_COPY, profile_stage_start);
#ifndef STDOUT_SILENT
        size_t input_buffer_size = (size_t)width * (size_t)height * sizeof(uint16_t);
        printf("LJ92 encoder: "FMT_SIZE" -> "FMT_SIZE" (%2.2f%% ratio)\n", *output_buffer_size, input_buffer_size, ((float)*output_buffer_size * 100.0f) / (float)input_buffer_size);
#endif
    }
    else
    {
        *output_buffer_size = 0;
#ifndef STDOUT_SILENT
        printf("LJ92 encoder: failed with error code (%d)\n", ret);
#endif
    }

    if(compressed)
    {
        profile_stage_start = export_profile_stage_begin(profile_frame);
        free(compressed);
        export_profile_stage_end(profile_frame, EXPORT_PROFILE_DNG_COMPRESS_CLEANUP, profile_stage_start);
    }

    return ret;
}

/* compress input_buffer to LJ92 image */
int dng_compress_image(uint16_t * output_buffer, size_t output_buffer_capacity, uint16_t * input_buffer, size_t * output_buffer_size, int width, int height, uint32_t bpp)
{
    return dng_compress_image_profiled(output_buffer,
                                      output_buffer_capacity,
                                      input_buffer,
                                      output_buffer_size,
                                      width,
                                      height,
                                      bpp,
                                      NULL);
}

/* changes endianness of the 16 bit buffer values
   DNG spec: 10/12/14bit raw should be big endian, 8/16/32bit raw can be little endian
   input_buffer - pointer to the buffer
   buf_size - the size of the buffer in bytes
*/
static void dng_reverse_byte_order(uint16_t * input_buffer, size_t buf_size)
{
    uint32_t index_max = buf_size / 2;

    #pragma omp parallel for
    for (uint32_t index = 0; index < index_max; index++)
    {
        input_buffer[index] = ROL16(input_buffer[index], 8);
    }
}

static void dng_reset_deferred_payload_compress(dngObject_t * dng_data)
{
    if(!dng_data) return;
    dng_data->defer_payload_compress = 0;
    dng_data->payload_compress_width = 0;
    dng_data->payload_compress_height = 0;
    dng_data->payload_compress_bpp = 0;
    dng_data->payload_compress_input_bytes = 0;
}

static int dng_frame_request_is_valid(const mlvObject_t * mlv_data,
                                      const dngObject_t * dng_data,
                                      uint32_t frame_index)
{
    if(!mlv_data || !dng_data || !mlv_data->video_index
       || frame_index >= mlv_data->frames) {
        return 0;
    }
    if(isDngFolderLoaded(mlv_data)) return 1;
    if(!mlv_data->file) return 0;

    const uint16_t chunk_num = mlv_data->video_index[frame_index].chunk_num;
    if(isMcrawLoaded(mlv_data)) {
        return chunk_num == 0 && mlv_data->file[0];
    }
    /* PLAYBACK-CORRUPT-FRAME-SKIP-AND-SEEK-1 r1 adversary A6: a placeholder entry (frame_size 0: the frame's block was
     * lost and the resilient walk kept its slot) has no data. Refusing it sends the frame through the existing
     * per-frame failure path (saveDngFrame != 0 -> BatchPrompts::shouldSkipFrame), never a copy of another frame. */
    if(mlv_data->video_index[frame_index].frame_size == 0) return 0;
    return mlv_data->filenum > 0 && (int)chunk_num < mlv_data->filenum
        && mlv_data->file[chunk_num];
}

static int dng_defer_compress_to_payload(dngObject_t * dng_data,
                                         mlvObject_t * mlv_data,
                                         uint32_t frame_index,
                                         uint32_t bpp)
{
    if(!dng_data || !mlv_data) return 1;
    if(!dng_data->image_buf || !dng_data->image_buf_unpacked) return 1;

    uint16_t * ready_image = dng_data->image_buf_unpacked;
    dng_data->image_buf_unpacked = dng_data->image_buf;
    dng_data->image_buf = ready_image;
    dng_data->image_size =
        dng_get_image_size(mlv_data, IMG_SIZE_UNPACKED, frame_index);
    dng_data->defer_payload_compress = 1;
    dng_data->payload_compress_width = mlv_data->RAWI.xRes;
    dng_data->payload_compress_height = mlv_data->RAWI.yRes;
    dng_data->payload_compress_bpp = bpp;
    dng_data->payload_compress_input_bytes =
        dng_compress_input_bytes_for_frame(mlv_data);
    export_profile_note_async_writer_compress_used();
    return 0;
}

static int dng_prepare_compressed_frame(mlvObject_t * mlv_data,
                                        dngObject_t * dng_data,
                                        uint32_t frame_index,
                                        uint32_t bpp,
                                        int defer_compress_to_payload,
                                        exportProfileFrame_t * profile_frame)
{
    if(defer_compress_to_payload)
    {
        return dng_defer_compress_to_payload(dng_data,
                                             mlv_data,
                                             frame_index,
                                             bpp);
    }

    double profile_stage_start = export_profile_stage_begin(profile_frame);
    const int ret = dng_compress_image_profiled(dng_data->image_buf,
                                                dng_data->image_capacity,
                                                dng_data->image_buf_unpacked,
                                                &dng_data->image_size,
                                                mlv_data->RAWI.xRes,
                                                mlv_data->RAWI.yRes,
                                                bpp,
                                                profile_frame);
    export_profile_stage_end(profile_frame,
                             EXPORT_PROFILE_DNG_COMPRESS,
                             profile_stage_start);
    export_profile_note_dng_compress_bytes(
        profile_frame,
        dng_compress_input_bytes_for_frame(mlv_data),
        (uint64_t)dng_data->image_size,
        ret == 0);
    return ret;
}

/* 1 when the finished run left 16 bit samples of a Dual ISO merge in a DNG folder or McRAW clip of fewer bits. The strip must
 * follow the same levels that dng_fill_header writes into the tags. */
static int dng_frame_is_merged_to_16bit(const mlvObject_t * mlv_data)
{
    return mlv_data->llrawproc->dng_bit_depth == 16 && mlv_data->RAWI.raw_info.bits_per_pixel != 16;
}

/* build whole DNG frame (header + image), process image if needed and put to the dng struct ready to save */
static int dng_get_frame(mlvObject_t * mlv_data,
                         dngObject_t * dng_data,
                         uint32_t frame_index,
                         const char *prop_filename,
                         exportProfileFrame_t * profile_frame,
                         int defer_compress_to_payload)
{
    if(!dng_frame_request_is_valid(mlv_data, dng_data, frame_index)) return 1;

    int ret = 0;
    double profile_stage_start = 0.0;
    dng_reset_deferred_payload_compress(dng_data);
    llrpResetDngBWLevels(mlv_data);

    /* A CinemaDNG-folder clip has no backing MLV FILE*. Decode it through the
     * folder reader, then enter the same llrawproc + pack/compress boundary as
     * other inputs. This also makes folder-open -> DNG re-export a real
     * supported path instead of falling through to file_set_pos(NULL, ...). */
    if(isDngFolderLoaded(mlv_data))
    {
        profile_stage_start = export_profile_stage_begin(profile_frame);
        if(getMlvRawFrameUint16(mlv_data, frame_index,
                                dng_data->image_buf_unpacked) != 0)
        {
            export_profile_stage_end(profile_frame, EXPORT_PROFILE_RAW_DECODE,
                                     profile_stage_start);
            return LJ92_ERROR_CORRUPT;
        }
        export_profile_stage_end(profile_frame, EXPORT_PROFILE_RAW_DECODE,
                                 profile_stage_start);

        profile_stage_start = export_profile_stage_begin(profile_frame);
        apply_llrawproc_locked(mlv_data, dng_data->image_buf_unpacked,
                               dng_data->image_size_unpacked);
        export_profile_stage_end(profile_frame, EXPORT_PROFILE_LLRAWPROC,
                                 profile_stage_start);
        export_profile_note_llrawproc_breakdown(profile_frame);
        export_profile_note_gpu_export_telemetry(profile_frame);
        const int merged = dng_frame_is_merged_to_16bit(mlv_data);

        if(dng_data->raw_output_state == COMPRESSED_RAW
           || dng_data->raw_output_state == COMPRESSED_ORIG)
        {
            ret = dng_prepare_compressed_frame(
                mlv_data, dng_data, frame_index,
                merged ? 16 : mlv_data->RAWI.raw_info.bits_per_pixel,
                defer_compress_to_payload, profile_frame);
            if(ret != 0) return ret;
        }
        else
        {
            dng_data->image_size = dng_get_image_size(
                mlv_data, merged ? IMG_SIZE_UNPACKED : IMG_SIZE_PACKED, frame_index);
            if(dng_data->image_size == 0
               || dng_data->image_size > dng_data->image_capacity)
                return LJ92_ERROR_CORRUPT;
            profile_stage_start = export_profile_stage_begin(profile_frame);
            if(merged) memcpy(dng_data->image_buf, dng_data->image_buf_unpacked, dng_data->image_size);
            else dng_pack_image_bits(dng_data->image_buf,
                                dng_data->image_buf_unpacked,
                                mlv_data->RAWI.xRes,
                                mlv_data->RAWI.yRes,
                                mlv_data->RAWI.raw_info.bits_per_pixel,
                                1);
            export_profile_stage_end(profile_frame, EXPORT_PROFILE_DNG_PACK,
                                     profile_stage_start);
        }
    }
    else
    {
        FILE *fd = mlv_data->file[mlv_data->video_index[frame_index].chunk_num];

        if (isMcrawLoaded(mlv_data))
        {
        /* Move to start of frame in file and read the RAW data */
        profile_stage_start = export_profile_stage_begin(profile_frame);
        if(file_set_pos(fd, mlv_data->video_index[frame_index].block_offset,
                        SEEK_SET) != 0) {
            export_profile_stage_end(profile_frame, EXPORT_PROFILE_RAW_READ,
                                     profile_stage_start);
            return LJ92_ERROR_CORRUPT;
        }

        mr_item_t item = {};

        if (fread(&item, sizeof(mr_item_t), 1, fd) != 1)
        {
            export_profile_stage_end(profile_frame, EXPORT_PROFILE_RAW_READ, profile_stage_start);
#ifndef STDOUT_SILENT
            printf("Can not read raw frame from %s\n", mlv_data->path);
#endif
            return -1;
        }

        size_t stored_size = item.size;

        if (stored_size > dng_data->image_capacity) {
            void * replacement = realloc(dng_data->image_buf2, stored_size);
            if(!replacement) {
                export_profile_stage_end(profile_frame, EXPORT_PROFILE_RAW_READ, profile_stage_start);
                return -1;
            }
            dng_data->image_buf2 = replacement;
        }

        if (fread(dng_data->image_buf2, stored_size, 1, fd) != 1)
        {
            export_profile_stage_end(profile_frame, EXPORT_PROFILE_RAW_READ, profile_stage_start);
#ifndef STDOUT_SILENT
            printf("Can not read raw frame from %s\n", mlv_data->path);
#endif
            return -1;
        }
        export_profile_stage_end(profile_frame, EXPORT_PROFILE_RAW_READ, profile_stage_start);

        profile_stage_start = export_profile_stage_begin(profile_frame);
        int64_t ret = mr_decode_video_frame((uint8_t*)dng_data->image_buf_unpacked,
                                            (uint8_t*)dng_data->image_buf2,
                                            stored_size,
                                            mlv_data->RAWI.xRes,
                                            mlv_data->RAWI.yRes,
                                            mlv_data->compression_type);
        export_profile_stage_end(profile_frame, EXPORT_PROFILE_RAW_DECODE, profile_stage_start);

        if (ret <= 0)
        {
#ifndef STDOUT_SILENT
            printf("mcraw decoder: Failed with error code (%ld)\n", ret);
#endif
            return -1;
        }

        /* apply low level raw processing to the unpacked_frame */
        profile_stage_start = export_profile_stage_begin(profile_frame);
        apply_llrawproc_locked(mlv_data, dng_data->image_buf_unpacked, dng_data->image_size_unpacked);
        export_profile_stage_end(profile_frame, EXPORT_PROFILE_LLRAWPROC, profile_stage_start);
        export_profile_note_llrawproc_breakdown(profile_frame);
        export_profile_note_gpu_export_telemetry(profile_frame);
        const int merged = dng_frame_is_merged_to_16bit(mlv_data);

        if (dng_data->raw_output_state == COMPRESSED_RAW || dng_data->raw_output_state == COMPRESSED_ORIG)
        {
            ret = dng_prepare_compressed_frame(mlv_data,
                                               dng_data,
                                               frame_index,
                                               merged ? 16 : mlv_data->RAWI.raw_info.bits_per_pixel,
                                               defer_compress_to_payload,
                                               profile_frame);
        }
        else   // uncompressed and fast pass
        {
            dng_data->image_size = dng_get_image_size(
                mlv_data, merged ? IMG_SIZE_UNPACKED : IMG_SIZE_PACKED, frame_index);
            if(dng_data->image_size == 0
                || dng_data->image_size > dng_data->image_capacity)
                return LJ92_ERROR_CORRUPT;
            profile_stage_start = export_profile_stage_begin(profile_frame);
            if(merged) memcpy(dng_data->image_buf, dng_data->image_buf_unpacked, dng_data->image_size);
            else dng_pack_image_bits(dng_data->image_buf,
                                dng_data->image_buf_unpacked,
                                mlv_data->RAWI.xRes,
                                mlv_data->RAWI.yRes,
                                mlv_data->RAWI.raw_info.bits_per_pixel,
                                1);
            export_profile_stage_end(profile_frame, EXPORT_PROFILE_DNG_PACK, profile_stage_start);
        }
    }
        else
        {
        /* Move to start of frame in file and read the RAW data */
        profile_stage_start = export_profile_stage_begin(profile_frame);
        if(file_set_pos(fd, mlv_data->video_index[frame_index].frame_offset,
                        SEEK_SET) != 0) {
            export_profile_stage_end(profile_frame, EXPORT_PROFILE_RAW_READ,
                                     profile_stage_start);
            return LJ92_ERROR_CORRUPT;
        }

        if (dng_data->raw_input_state == COMPRESSED_RAW) /* If lossless, decompress or pass trough */
        {
            dng_data->image_size = dng_get_image_size(mlv_data, IMG_SIZE_LOSLESS, frame_index);
            if(dng_data->image_size == 0 || dng_data->image_size > dng_data->image_capacity)
            {
                export_profile_stage_end(profile_frame, EXPORT_PROFILE_RAW_READ, profile_stage_start);
                return LJ92_ERROR_CORRUPT;
            }
            if(fread(dng_data->image_buf, dng_data->image_size, 1, fd) != 1)
            {
                export_profile_stage_end(profile_frame, EXPORT_PROFILE_RAW_READ, profile_stage_start);
#ifndef STDOUT_SILENT
                printf("Can not read raw frame from %s\n", mlv_data->path);
#endif
                return LJ92_ERROR_CORRUPT;
            }
            else
            {
                export_profile_stage_end(profile_frame, EXPORT_PROFILE_RAW_READ, profile_stage_start);
            }

            if(dng_data->raw_output_state == COMPRESSED_ORIG)
            {
                // do nothing, compressed raw data is ready to save unchanged
            }
            else
            {
                profile_stage_start = export_profile_stage_begin(profile_frame);
                ret = dng_decompress_image(dng_data->image_buf_unpacked,
                                           dng_data->image_capacity,
                                           dng_data->image_buf,
                                           dng_data->image_size,
                                           mlv_data->RAWI.xRes,
                                           mlv_data->RAWI.yRes,
                                           mlv_data->RAWI.raw_info.bits_per_pixel);
                export_profile_stage_end(profile_frame, EXPORT_PROFILE_RAW_DECODE, profile_stage_start);

                /* apply low level raw processing to the unpacked_frame */
                profile_stage_start = export_profile_stage_begin(profile_frame);
                apply_llrawproc_locked(mlv_data, dng_data->image_buf_unpacked, dng_data->image_size_unpacked);
                export_profile_stage_end(profile_frame, EXPORT_PROFILE_LLRAWPROC, profile_stage_start);
                export_profile_note_llrawproc_breakdown(profile_frame);
                export_profile_note_gpu_export_telemetry(profile_frame);

                if(dng_data->raw_output_state == COMPRESSED_RAW)
                {
                    ret = dng_prepare_compressed_frame(
                        mlv_data,
                        dng_data,
                        frame_index,
                        (llrpHQDualIso(mlv_data))
                            ? 16
                            : mlv_data->RAWI.raw_info.bits_per_pixel,
                        defer_compress_to_payload,
                        profile_frame);
                }
                else
                {
                    profile_stage_start = export_profile_stage_begin(profile_frame);
                    if(!llrpHQDualIso(mlv_data))
                    {
                        dng_data->image_size = dng_get_image_size(mlv_data, IMG_SIZE_PACKED, frame_index);
                        dng_pack_image_bits(dng_data->image_buf,
                                            dng_data->image_buf_unpacked,
                                            mlv_data->RAWI.xRes,
                                            mlv_data->RAWI.yRes,
                                            mlv_data->RAWI.raw_info.bits_per_pixel,
                                            1);
                    }
                    else
                    {
                        dng_data->image_size = dng_get_image_size(mlv_data, IMG_SIZE_UNPACKED, frame_index);
                        memcpy(dng_data->image_buf, dng_data->image_buf_unpacked, dng_data->image_size);
                    }
                    export_profile_stage_end(profile_frame, EXPORT_PROFILE_DNG_PACK, profile_stage_start);
                }
            }
        }
        else /* If uncompressed, unpack to 16bit or pass trough */
        {
            dng_data->image_size = dng_get_image_size(mlv_data, IMG_SIZE_PACKED, frame_index);
            if(dng_data->image_size == 0 || dng_data->image_size > dng_data->image_capacity)
            {
                export_profile_stage_end(profile_frame, EXPORT_PROFILE_RAW_READ, profile_stage_start);
                return LJ92_ERROR_CORRUPT;
            }
            if(fread(dng_data->image_buf, dng_data->image_size, 1, fd) != 1)
            {
                export_profile_stage_end(profile_frame, EXPORT_PROFILE_RAW_READ, profile_stage_start);
#ifndef STDOUT_SILENT
                printf("Can not read raw frame from %s\n", mlv_data->path);
#endif
                return LJ92_ERROR_CORRUPT;
            }
            else
            {
                export_profile_stage_end(profile_frame, EXPORT_PROFILE_RAW_READ, profile_stage_start);
            }

            if(dng_data->raw_output_state == UNCOMPRESSED_ORIG)
            {
                profile_stage_start = export_profile_stage_begin(profile_frame);
                dng_reverse_byte_order(dng_data->image_buf, dng_data->image_size);
                export_profile_stage_end(profile_frame, EXPORT_PROFILE_DNG_PACK, profile_stage_start);
            }
            else
            {
                profile_stage_start = export_profile_stage_begin(profile_frame);
                dng_unpack_image_bits(dng_data->image_buf_unpacked,
                                      dng_data->image_buf,
                                      mlv_data->RAWI.xRes,
                                      mlv_data->RAWI.yRes,
                                      mlv_data->RAWI.raw_info.bits_per_pixel);
                export_profile_stage_end(profile_frame, EXPORT_PROFILE_RAW_UNPACK, profile_stage_start);

                /* apply low level raw processing to the unpacked_frame */
                profile_stage_start = export_profile_stage_begin(profile_frame);
                apply_llrawproc_locked(mlv_data, dng_data->image_buf_unpacked, dng_data->image_size_unpacked);
                export_profile_stage_end(profile_frame, EXPORT_PROFILE_LLRAWPROC, profile_stage_start);
                export_profile_note_llrawproc_breakdown(profile_frame);
                export_profile_note_gpu_export_telemetry(profile_frame);

                if(dng_data->raw_output_state == COMPRESSED_RAW)
                {
                    ret = dng_prepare_compressed_frame(
                        mlv_data,
                        dng_data,
                        frame_index,
                        (llrpHQDualIso(mlv_data))
                            ? 16
                            : mlv_data->RAWI.raw_info.bits_per_pixel,
                        defer_compress_to_payload,
                        profile_frame);
                }
                else
                {
                    profile_stage_start = export_profile_stage_begin(profile_frame);
                    if(!llrpHQDualIso(mlv_data))
                    {
                        dng_data->image_size = dng_get_image_size(mlv_data, IMG_SIZE_PACKED, frame_index);
                        dng_pack_image_bits(dng_data->image_buf,
                                            dng_data->image_buf_unpacked,
                                            mlv_data->RAWI.xRes,
                                            mlv_data->RAWI.yRes,
                                            mlv_data->RAWI.raw_info.bits_per_pixel,
                                            1);
                    }
                    else
                    {
                        dng_data->image_size = dng_get_image_size(mlv_data, IMG_SIZE_UNPACKED, frame_index);
                        memcpy(dng_data->image_buf, dng_data->image_buf_unpacked, dng_data->image_size);
                    }
                    export_profile_stage_end(profile_frame, EXPORT_PROFILE_DNG_PACK, profile_stage_start);
                }
            }
        }
    }
    }

    profile_stage_start = export_profile_stage_begin(profile_frame);
    dng_fill_header(mlv_data, dng_data, frame_index, prop_filename);
    export_profile_stage_end(profile_frame, EXPORT_PROFILE_DNG_HEADER, profile_stage_start);
    return ret;
}

/* init DNG data struct */
dngObject_t * initDngObject(mlvObject_t * mlv_data, int raw_state, double fps, int32_t par[4])
{
    dngObject_t * dng_data = calloc(1, sizeof(dngObject_t));

    if(!dng_data || !mlv_data) {
        free(dng_data);
        return NULL;
    }

    if(mlv_data->RAWI.xRes == 0 || mlv_data->RAWI.yRes == 0
       || mlv_data->RAWI.raw_info.bits_per_pixel == 0
       || mlv_data->RAWI.raw_info.bits_per_pixel > 16) {
        free(dng_data);
        return NULL;
    }

    /* Fast/original export promises byte-for-byte payload pass-through. A
     * CinemaDNG folder may mix compressed and uncompressed frames, while its
     * current source abstraction exposes decoded bayer samples rather than a
     * retained per-frame strip. Refuse this mode instead of silently applying
     * llrawproc and rewriting the payload under a pass-through label. */
    if(isDngFolderLoaded(mlv_data)
       && (raw_state == UNCOMPRESSED_ORIG || raw_state == COMPRESSED_ORIG)) {
        free(dng_data);
        return NULL;
    }

    dng_data->fps_float = fps;
    memcpy(dng_data->par, par, sizeof(int32_t) * 4);

    dng_data->raw_input_state = (mlv_data->MLVI.videoClass & MLV_VIDEO_CLASS_FLAG_LJ92) ? COMPRESSED_RAW : UNCOMPRESSED_RAW;
    dng_data->raw_output_state = (dng_data->raw_input_state && (raw_state == 2)) ? COMPRESSED_ORIG : raw_state;

    dng_data->header_size = HEADER_SIZE;
    dng_data->header_buf = malloc(dng_data->header_size);

    dng_data->image_size_unpacked = dng_get_image_size(mlv_data, IMG_SIZE_UNPACKED, 0);
    size_t compressed_capacity = 0;
    if(dng_data->image_size_unpacked == 0
       || !dng_lj92_output_capacity(mlv_data->RAWI.xRes,
                                 mlv_data->RAWI.yRes,
                                 &compressed_capacity)) {
        free(dng_data->header_buf);
        free(dng_data);
        return NULL;
    }
    dng_data->image_size = dng_data->image_size_unpacked;
    dng_data->image_capacity = compressed_capacity > dng_data->image_size_unpacked
        ? compressed_capacity : dng_data->image_size_unpacked;
    dng_data->image_buf = malloc(dng_data->image_capacity);
    dng_data->image_buf2 = malloc(dng_data->image_capacity);
    dng_data->image_buf_unpacked = malloc(dng_data->image_capacity);

    if(!dng_data->header_buf || !dng_data->image_buf || !dng_data->image_buf2
       || !dng_data->image_buf_unpacked) {
        free(dng_data->header_buf);
        free(dng_data->image_buf);
        free(dng_data->image_buf2);
        free(dng_data->image_buf_unpacked);
        free(dng_data);
        return NULL;
    }

    return dng_data;
}

void setDngExportOverrides(dngObject_t * dng_data, const dngExportOverrides_t * overrides)
{
    if(!dng_data) return;

    memset(&dng_data->overrides, 0, sizeof(dng_data->overrides));
    if(overrides)
    {
        dng_data->overrides = *overrides;
    }
}

/* sol r3 A1 (IN-APP-BATCH-PROCESSING-1): a DNG is written as <name>.partial and renamed to <name> only once
 * every byte is on disk and the file is closed. A run stopped mid-write (the Batch panel's Pause kills the
 * child; the async writer's threads finish out of order) therefore never leaves a half-written frame under
 * its final name, and `--resume` can trust every frame file it finds. */
#define DNG_PARTIAL_SUFFIX ".partial"

/* sol r4b A5: two writers of one frame (two exports into one folder) must never share a partial file: one
 * could rename the other's half-written bytes into place. Each partial file is named for this process and a
 * process-wide counter and created with O_EXCL, so it is new and this writer's alone. */
#if defined(_WIN32) || defined(__WIN32)
#include <fcntl.h>
#include <io.h>
#include <process.h>
#include <share.h>
#include <sys/stat.h>
#else
#include <fcntl.h>
#include <unistd.h>
#include <signal.h>
#include <sys/stat.h> /* r7: stat finds an existing final, which a re-export writes in place */
#include <sys/file.h> /* DNG-PUBLISH-RACE-HARDEN-1 r11 (adversary 381633c0 A1): flock between the token cut and a rewrite */
/* adversary e542ecc0 A5: glibc declares O_PATH only under _GNU_SOURCE, which this C file does not set before its first
 * include; the kernel's asm-generic value (every Linux architecture but alpha, parisc and sparc) is used then. */
#if defined(__linux__) && !defined(O_PATH) && !defined(__alpha__) && !defined(__hppa__) && !defined(__sparc__)
#define O_PATH 010000000
#endif
#if defined(__linux__)
#include <sys/syscall.h> /* r8 (adversary 1b65e7a6 A3): renameat2 RENAME_NOREPLACE */
#endif
#endif

static volatile long dng_partial_counter = 0;

/* adversary b8c1326a A1: whether the process whose id a partial's .<pid>-<n>.partial token names may still be
 * writing it. A resume sweep must not delete a partial another running export owns. This process counts as alive, a
 * process the caller may not query counts as alive, and only a pid known gone counts as dead. */
/* adversary 86382f40 A3: a query that FAILS (ERROR_NO_SYSTEM_RESOURCES, WAIT_FAILED, EAGAIN, ...) cannot see the
 * writer, so it counts as alive; only an answer that the process is gone is dead. */
int dngPartialWriterAliveFromWin32Query(int opened, unsigned long open_error, unsigned long wait_result)
{
    if(!opened) return open_error == 87ul ? 0 : 1; /* ERROR_INVALID_PARAMETER: no process has that id */
    return wait_result == 0ul ? 0 : 1;             /* WAIT_OBJECT_0: the process handle is signalled, it exited */
}

int dngPartialWriterAliveFromKill(int kill_rc, int kill_errno)
{
    if(kill_rc == 0) return 1;
    return kill_errno == ESRCH ? 0 : 1; /* only "no such process" is dead */
}

/* r7 (adversary c5d51302 A2): the test-only failure seam (dng.h). */
static volatile int dng_replace_failure_stage = 0;
static volatile unsigned long long dng_seam_number_shift = 0; /* r5 test seams 28, 29: added to every number read */

void dngSetReplaceFailureForTesting(int stage)
{
    dng_seam_number_shift = 0;
    dng_replace_failure_stage = stage;
}

/* DNG-PUBLISH-RACE-HARDEN-1 (adversary 646e6838 A1): the rule (dng.h) for publishing without a hard link, compiled on
 * every host. Only an answer that the system has no atomic no-replace rename refuses typed (3); any other failure is a
 * generic one (2). No answer leads to a rename that replaces. */
int dngNoLinkPublishOutcome(int noreplace_rc, int noreplace_errno, int primitive_compiled)
{
    if(!primitive_compiled) return 3;
    if(noreplace_rc == 0) return 0;
    if(noreplace_errno == EEXIST) return 1;
    if(noreplace_errno == ENOSYS || noreplace_errno == EINVAL) return 3;
#ifdef ENOTSUP
    if(noreplace_errno == ENOTSUP) return 3;
#endif
#ifdef EOPNOTSUPP
    if(noreplace_errno == EOPNOTSUPP) return 3;
#endif
    return 2;
}

/* r5 (opus key3 B1): the rule (dng.h), compiled on every host. r7 (adversary 2c37cbc5 A1): equal bytes alone are not this
 * file (another writer's frame has the same bytes), and a risen count with unreadable bytes is not either (the final can
 * be moved off after the link and replaced). A different number decides nothing alone; with it, only equal bytes AND
 * equal attributes AND a partial name not shown to be another file's are this file. */
int dngPublishedFinalOutcome(int number_same, int bytes_same, int attrs_same, int source_same)
{
    if(number_same == 1) return 0;
    return bytes_same == 1 && attrs_same == 1 && source_same != 0 ? 0 : 2;
}

/* r9 (HUB RULING 2026-12-04T18:14:28Z G5): the time part of the attribute compare (dng.h), compiled on every host. Before
 * r9 only the modification second was compared, so a file another process wrote in the same second with this writer's
 * bytes read as this file on the rename path. Now both the modification and the change time, to the nanosecond where
 * the build reads it: one file under two names has one inode and so one pair of times. */
int dngFileTimesSame(long long a_mtime_sec, long long a_mtime_nsec, long long a_ctime_sec, long long a_ctime_nsec,
                     long long b_mtime_sec, long long b_mtime_nsec, long long b_ctime_sec, long long b_ctime_nsec,
                     int nsec_known)
{
    if(a_mtime_sec != b_mtime_sec || a_ctime_sec != b_ctime_sec) return 0;
    if(nsec_known && (a_mtime_nsec != b_mtime_nsec || a_ctime_nsec != b_ctime_nsec)) return 0;
    return 1;
}

/* r10 (Grok G8, hub ACK 7429209284): the rule (dng.h), compiled on every host. r12 (adversary f792e342 A1): the r10
 * dngFileTimesProven (times proven when neither nanosecond value is a whole millisecond) is gone: Linux stamps inode
 * times from its coarse clock, one value per tick (1 to 10 ms) with arbitrary nanoseconds, so two files written in one
 * tick read equal "proven" times on any volume. The POSIX publication passes times_proven 0. */
int dngPublishedFinalProofOutcome(int number_same, int bytes_same, int attrs_same, int source_same, int times_proven,
                                  int token_same)
{
    if(token_same == 0) return 2;         /* the final does not end in this writer's token */
    if(number_same == 1) return 0;
    if(times_proven != 1 && token_same != 1) return 2; /* coarse times prove nothing without the token */
    return dngPublishedFinalOutcome(number_same, bytes_same, attrs_same, source_same);
}

/* r16 (adversary 9b682a88 A2): the waits of a retry loop that keeps a total budget (dng.h), compiled on every host. Before
 * r16 the flock wait counted only the sleeps it asked for (300 of 10 ms, "3 s in all") and the Windows removal backoff
 * did the same (226 ms), so the time each try took and each late wake-up came on top, without limit. */
long long dngRetryWaitNs(long long elapsed_ns, long long step_ns, long long budget_ns)
{
    if(elapsed_ns < 0) elapsed_ns = 0;
    if(step_ns < 1) step_ns = 1;
    if(elapsed_ns >= budget_ns) return -1;
    const long long left = budget_ns - elapsed_ns;
    return step_ns < left ? step_ns : left;
}

int dngRetryWait(long long started_ns, long long * slept_ns, long long step_ns, long long budget_ns,
                 long long (*now_ns)(void * ctx), void (*sleep_ns)(void * ctx, long long ns), void * ctx)
{
    long long elapsed = now_ns(ctx) - started_ns;
    if(elapsed < *slept_ns) elapsed = *slept_ns; /* a clock that stands still (or cannot be read): the sleeps count */
    const long long wait = dngRetryWaitNs(elapsed, step_ns, budget_ns);
    if(wait < 0) return -1;
    sleep_ns(ctx, wait);
    *slept_ns += wait;
    return 0;
}

int dngRetryWithinBudget(int (*try_once)(void * ctx), long long step_ns, long long budget_ns,
                         long long (*now_ns)(void * ctx), void (*sleep_ns)(void * ctx, long long ns), void * ctx)
{
    const long long started = now_ns(ctx);
    long long slept = 0;
    for(;;)
    {
        const int got = try_once(ctx);
        if(got != 0) return got > 0 ? 1 : 0;
        if(dngRetryWait(started, &slept, step_ns, budget_ns, now_ns, sleep_ns, ctx) != 0) return 0;
    }
}

/* r16: the real clock and sleep of those loops. Without a monotonic clock the time reads 0 and the sleeps alone count. */
static long long dng_retry_now_ns(void * ctx)
{
    (void)ctx;
#if defined(_WIN32) || defined(__WIN32)
    LARGE_INTEGER freq, now;
    if(!QueryPerformanceFrequency(&freq) || freq.QuadPart <= 0 || !QueryPerformanceCounter(&now)) return 0;
    return (now.QuadPart / freq.QuadPart) * 1000000000LL + ((now.QuadPart % freq.QuadPart) * 1000000000LL) / freq.QuadPart;
#elif defined(CLOCK_MONOTONIC)
    struct timespec ts;
    if(clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0;
    return (long long)ts.tv_sec * 1000000000LL + (long long)ts.tv_nsec;
#else
    return 0;
#endif
}

static void dng_retry_sleep_ns(void * ctx, long long ns)
{
    (void)ctx;
#if defined(_WIN32) || defined(__WIN32)
    Sleep((DWORD)((ns + 999999LL) / 1000000LL));
#elif defined(CLOCK_MONOTONIC)
    struct timespec delay;
    delay.tv_sec = (time_t)(ns / 1000000000LL);
    delay.tv_nsec = (long)(ns % 1000000000LL);
    (void)nanosleep(&delay, NULL);
#else
    (void)ns;
#endif
}

/* the errno dngCommitPartial leaves with DNG_COMMIT_NO_ATOMIC_PUBLISH */
#if defined(ENOTSUP)
#define DNG_NO_ATOMIC_PUBLISH_ERRNO ENOTSUP
#elif defined(EOPNOTSUPP)
#define DNG_NO_ATOMIC_PUBLISH_ERRNO EOPNOTSUPP
#else
#define DNG_NO_ATOMIC_PUBLISH_ERRNO ENOSYS
#endif

/* DNG-PUBLISH-RACE-HARDEN-1 (adversary 646e6838 A3): dng_copy_into_existing_final's answer when a second name was found
 * after the final's file was truncated: the file is already removed from the aside name, so dngCommitPartial must not
 * ask again (that would publish the partial as a new final); it fails the frame with DNG_COMMIT_FINAL_HAS_LINKS. */
#define DNG_COPY_HAS_LINKS_FINAL_REMOVED (-2)

int dngPartialWriterIsAlive(unsigned long pid)
{
    if(pid == 0) return 0;
#if defined(_WIN32) || defined(__WIN32)
    if(pid == (unsigned long)GetCurrentProcessId()) return 1;
    HANDLE h = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, (DWORD)pid);
    if(!h) return dngPartialWriterAliveFromWin32Query(0, (unsigned long)GetLastError(), 0ul);
    const DWORD wait = WaitForSingleObject(h, 0);
    CloseHandle(h);
    return dngPartialWriterAliveFromWin32Query(1, 0ul, (unsigned long)wait);
#else
    if(pid == (unsigned long)getpid()) return 1;
    const pid_t p = (pid_t)pid;
    if(p <= 0 || (unsigned long)p != pid) return 0;
    const int rc = kill(p, 0);
    return dngPartialWriterAliveFromKill(rc, rc == 0 ? 0 : errno);
#endif
}

size_t dngPartialFilenameBytes(const char * dng_filename)
{
    return strlen(dng_filename) + sizeof(DNG_PARTIAL_SUFFIX) + 48;
}

/* sol r6 A3: the longest file name (leaf) the file systems we write to accept: NAME_MAX 255 bytes, and NTFS 255
 * UTF-16 units, which a 255-byte leaf never exceeds. */
#define DNG_PARTIAL_NAME_MAX 255

int dngPartialFilenameFor(const char * dng_filename, unsigned long pid, unsigned long n, char * out, size_t out_bytes)
{
#if defined(_WIN32) || defined(__WIN32)
    return dngPartialFilenameForRules(dng_filename, pid, n, "/\\", out, out_bytes);
#else
    return dngPartialFilenameForRules(dng_filename, pid, n, "/", out, out_bytes);
#endif
}

int dngPartialFilenameForRules(const char * dng_filename, unsigned long pid, unsigned long n, const char * separators,
                               char * out, size_t out_bytes)
{
    if(!dng_filename || !separators || !out) return 1;
    char token[64];
    const int token_len = snprintf(token, sizeof(token), ".%lu-%lu%s", pid, n, DNG_PARTIAL_SUFFIX);
    if(token_len < 0 || (size_t)token_len >= sizeof(token) || token_len >= DNG_PARTIAL_NAME_MAX) return 1;
    /* The leaf starts after the last separator: '/' or '\\' on Windows (MLV App writes both there), '/' only on
     * POSIX, where a backslash is an ordinary file-name byte (r8b A5). A final leaf the file system accepts must
     * not fail because <leaf><token> is longer than the limit: the leaf is shortened to fit, never inside a UTF-8
     * sequence, and the token stays whole, so the name is still this writer's. */
    const size_t len = strlen(dng_filename);
    size_t leaf_start = len;
    while(leaf_start > 0 && !strchr(separators, dng_filename[leaf_start - 1])) leaf_start--;
    size_t keep = len - leaf_start;
    if(keep + (size_t)token_len > DNG_PARTIAL_NAME_MAX)
    {
        keep = DNG_PARTIAL_NAME_MAX - (size_t)token_len;
        while(keep > 0 && ((unsigned char)dng_filename[leaf_start + keep] & 0xC0) == 0x80) keep--;
    }
    const int written = snprintf(out, out_bytes, "%.*s%s", (int)(leaf_start + keep), dng_filename, token);
    return (written < 0 || (size_t)written >= out_bytes) ? 1 : 0;
}

/* INAPP-BATCH-SPLIT-B-RUNNER-1 F3: the \\?\ form of an absolute path (GetFullPathNameW's output): "\\?\" before a
 * drive path, "\\?\UNC\" in place of the leading "\\" of a \\server\share path, an existing \\?\ or \\.\ path
 * unchanged. Pure, so it is tested on every platform. Returns 0, or 1 when out (out_chars wide characters) is too
 * small or an argument is NULL. */
int dngLongPathFromFullPathW(const wchar_t * full_path, wchar_t * out, size_t out_chars)
{
    if(!full_path || !out || out_chars == 0) return 1;
    const wchar_t * prefix = L"\\\\?\\";
    const wchar_t * rest = full_path;
    if(wcsncmp(full_path, L"\\\\?\\", 4) == 0 || wcsncmp(full_path, L"\\\\.\\", 4) == 0)
    {
        prefix = L"";
    }
    else if(full_path[0] == L'\\' && full_path[1] == L'\\')
    {
        prefix = L"\\\\?\\UNC\\";
        rest = full_path + 2;
    }
    if(wcslen(prefix) + wcslen(rest) + 1 > out_chars) return 1;
    wcscpy(out, prefix);
    wcscat(out, rest);
    return 0;
}

#if defined(_WIN32) || defined(__WIN32)
/* F3 (Windows MAX_PATH): the partial name adds about 16 characters to the final path, and MLV App has no
 * longPathAware manifest, so the narrow _open and MoveFileExA fail past 259 characters where master's fopen of the
 * final name still worked. The partial and the final are therefore addressed through wide \\?\ paths: the narrow
 * name is read in the code page the narrow CRT uses (CP_ACP), made absolute by GetFullPathNameW (which is not
 * limited to MAX_PATH) and prefixed. Returns a malloc'd path, or NULL; *full_chars (when given) is the length of
 * the absolute path without the prefix. */
static wchar_t * dng_long_path_w(const char * path, size_t * full_chars)
{
    const int wide_chars = MultiByteToWideChar(CP_ACP, 0, path, -1, NULL, 0);
    if(wide_chars <= 0) return NULL;
    wchar_t * wide = (wchar_t*)malloc((size_t)wide_chars * sizeof(wchar_t));
    if(!wide) return NULL;
    if(MultiByteToWideChar(CP_ACP, 0, path, -1, wide, wide_chars) <= 0) { free(wide); return NULL; }
    const DWORD need = GetFullPathNameW(wide, 0, NULL, NULL);
    if(need == 0) { free(wide); return NULL; }
    wchar_t * full = (wchar_t*)malloc((size_t)need * sizeof(wchar_t));
    if(!full) { free(wide); return NULL; }
    const DWORD got = GetFullPathNameW(wide, need, full, NULL);
    free(wide);
    if(got == 0 || got >= need) { free(full); return NULL; }
    if(full_chars) *full_chars = (size_t)got;
    const size_t out_chars = (size_t)got + 9;
    wchar_t * out = (wchar_t*)malloc(out_chars * sizeof(wchar_t));
    if(out && dngLongPathFromFullPathW(full, out, out_chars)) { free(out); out = NULL; }
    free(full);
    return out;
}
/* r7 (adversary 2c37cbc5 A3): Windows has no dng_remove_partial any more; dng_remove_name_of_file removes a name through
 * the handle it checked */
#else
/* adversary 4c5834af A2: a partial's path is longer than its final's by the .<pid>-<n>.partial token, so a final whose
 * path fits PATH_MAX can have a partial whose path does not (ENAMETOOLONG). The partial then is addressed relative to
 * its folder (openat/renameat/unlinkat): the folder's path is shorter than the final's, and the leaf fits NAME_MAX
 * (dngPartialFilenameFor). Returns 0 with *dirfd open (close with dng_close_dir) and *leaf pointing into path. */
static int dng_open_dir_of(const char * path, int * dirfd, const char ** leaf)
{
    const char * slash = strrchr(path, '/');
    if(!slash) { *dirfd = AT_FDCWD; *leaf = path; return 0; }
    const size_t dir_len = (size_t)(slash - path);
    char * dir = (char*)malloc(dir_len + 2);
    if(!dir) return 1;
    if(dir_len == 0) { dir[0] = '/'; dir[1] = '\0'; }
    else { memcpy(dir, path, dir_len); dir[dir_len] = '\0'; }
    /* adversary e542ecc0 A5: the folder needs search permission only (as the final's own path did), not read: a
     * write+search folder (0300) cannot be opened O_RDONLY. O_PATH (Linux) or O_SEARCH asks for search only; O_RDONLY
     * stays the fallback where neither exists or the kernel refuses it. errno is the real cause on failure. */
    int fd = -1;
#if defined(O_PATH)
    fd = open(dir, O_PATH | O_DIRECTORY);
#elif defined(O_SEARCH)
    fd = open(dir, O_SEARCH | O_DIRECTORY);
#endif
    if(fd < 0)
    {
#if defined(O_PATH) || defined(O_SEARCH)
        const int search_errno = errno;
        fd = open(dir, O_RDONLY | O_DIRECTORY);
        if(fd < 0 && errno == EACCES && search_errno != EINVAL) errno = search_errno;
#else
        fd = open(dir, O_RDONLY | O_DIRECTORY);
#endif
    }
    const int open_errno = errno;
    free(dir);
    errno = open_errno;
    if(fd < 0) return 1;
    *dirfd = fd;
    *leaf = slash + 1;
    return 0;
}

static void dng_close_dir(int dirfd)
{
    if(dirfd >= 0) close(dirfd);
}

/* DNG-PUBLISH-RACE-HARDEN-1 r3 (adversary b8af20ff A2): 0 removed, -1 not, with errno (the caller that relies on the
 * name being gone checks it: dng_remove_name_of_file) */
static int dng_remove_partial(const char * partial)
{
    if(remove(partial) == 0) return 0;
    if(errno != ENAMETOOLONG) return -1;
    int dirfd = -1;
    const char * leaf = NULL;
    if(dng_open_dir_of(partial, &dirfd, &leaf)) return -1;
    const int rc = unlinkat(dirfd, leaf, 0);
    const int at_errno = errno;
    dng_close_dir(dirfd);
    errno = at_errno;
    return rc == 0 ? 0 : -1;
}

/* r7 (adversary c5d51302 A1/A2): opened read-write, so a re-export can copy the finished partial into an existing final
 * (dngCommitPartial); `mode` is the create mode (0600 when it replaces an existing final, 0666 for a new one). */
static int dng_open_partial_fd(const char * partial, mode_t mode)
{
    const int fd = open(partial, O_RDWR | O_CREAT | O_EXCL, mode);
    if(fd >= 0 || errno != ENAMETOOLONG) return fd;
    int dirfd = -1;
    const char * leaf = NULL;
    if(dng_open_dir_of(partial, &dirfd, &leaf)) return -1; /* adversary e542ecc0 A5: the folder's real errno */
    const int at_fd = openat(dirfd, leaf, O_RDWR | O_CREAT | O_EXCL, mode);
    const int at_errno = errno;
    dng_close_dir(dirfd);
    errno = at_errno;
    return at_fd;
}

/* rename(partial, final), or, when the partial's path is too long, renameat within their shared folder */
static int dng_rename_partial(const char * partial, const char * final_name)
{
    if(rename(partial, final_name) == 0) return 0;
    if(errno != ENAMETOOLONG) return 1;
    int dirfd = -1;
    const char * partial_leaf = NULL;
    if(dng_open_dir_of(partial, &dirfd, &partial_leaf)) return 1;
    const char * final_slash = strrchr(final_name, '/');
    const char * final_leaf = final_slash ? final_slash + 1 : final_name;
    const size_t partial_dir_len = (size_t)(partial_leaf - partial);
    const size_t final_dir_len = (size_t)(final_leaf - final_name);
    int ret = 1;
    if(partial_dir_len == final_dir_len && strncmp(partial, final_name, partial_dir_len) == 0)
        ret = renameat(dirfd, partial_leaf, dirfd, final_leaf) == 0 ? 0 : 1;
    dng_close_dir(dirfd);
    return ret;
}
#endif

/* DNG-PUBLISH-RACE-HARDEN-1 r3 (adversary 7c02dc03 A1/A2): which file the open descriptor `fd` is (POSIX st_dev and
 * st_ino, Windows volume serial and file index), read on the handle, never through a name another process could have
 * given to another file. 0 with the identity, 1 when it cannot be read (the arguments are then unchanged). */
#if defined(_WIN32) || defined(__WIN32)
static int dng_handle_identity(HANDLE h, unsigned long long * id_volume, unsigned long long * id_file)
{
    BY_HANDLE_FILE_INFORMATION info;
    if(!GetFileInformationByHandle(h, &info)) return 1;
    *id_volume = (unsigned long long)info.dwVolumeSerialNumber;
    *id_file = (((unsigned long long)info.nFileIndexHigh << 32) | (unsigned long long)info.nFileIndexLow)
               + dng_seam_number_shift;
    return 0;
}
#endif
static int dng_fd_identity(int fd, unsigned long long * id_volume, unsigned long long * id_file)
{
#if defined(_WIN32) || defined(__WIN32)
    const intptr_t handle = _get_osfhandle(fd);
    if(handle == -1) return 1;
    return dng_handle_identity((HANDLE)handle, id_volume, id_file);
#else
    struct stat st;
    if(fstat(fd, &st) != 0) return 1;
    *id_volume = (unsigned long long)st.st_dev;
    *id_file = (unsigned long long)st.st_ino + dng_seam_number_shift;
    return 0;
#endif
}
#if !defined(_WIN32) && !defined(__WIN32)
/* r5 (fable B1): the identity of the held file `fd` read again (kept as it was when that fails or fd is -1). Used after
 * each of this writer's own renames and writes: some file systems make the number out of the start cluster or the
 * directory slot, so it changes then, and an older number would not match the writer's own file any more. */
static void dng_refresh_identity(int fd, unsigned long long * id_volume, unsigned long long * id_file)
{
    if(fd >= 0) (void)dng_fd_identity(fd, id_volume, id_file);
}
#endif
static int dng_name_identity(const char * path, unsigned long long * id_volume, unsigned long long * id_file);
static int dng_fd_names_and_size(int fd, long * links, long long * size);
static int dng_remove_name_of_file(const char * path, unsigned long long id_volume, unsigned long long id_file);
static void dng_seam_add_name(const char * existing, const char * new_name); /* r4 B1: called above its definition */

FILE * dngOpenPartial(const char * dng_filename, char ** partial_filename)
{
    *partial_filename = NULL;
#if defined(_WIN32) || defined(__WIN32)
    /* F3: the base's limit on the FINAL name is kept: a final whose full path is MAX_PATH (260) characters or longer
     * fails here exactly as master's fopen of it did. Only the partial's extra characters may pass the limit. */
    {
        size_t final_chars = 0;
        wchar_t * final_w = dng_long_path_w(dng_filename, &final_chars);
        const int final_ok = final_w != NULL && final_chars < MAX_PATH;
        free(final_w);
        if(!final_ok) return NULL;
    }
#endif
    const size_t bytes = dngPartialFilenameBytes(dng_filename);
    char * partial = (char*)malloc(bytes);
    if(!partial) return NULL;
#if !defined(_WIN32) && !defined(__WIN32)
    /* r7 (adversary c5d51302 A1/A2, supersedes the r4 fchmod and the r6 fchown): an existing final is never replaced
     * by this partial; dngCommitPartial copies the finished bytes into the final's own file, which keeps its owner,
     * group, mode and ACL. The partial then only holds the frame while it is written, so it is created owner-only:
     * with a default ACL on the folder, the create mode's group bits set the ACL mask, so no inherited named entry
     * can read it. No metadata call is made on it, so none can fail and leave it wider than the final. A new final
     * is published by the rename and keeps the base's 0666-under-the-umask create mode. */
    struct stat final_st;
    const mode_t create_mode = ( stat(dng_filename, &final_st) == 0 && S_ISREG(final_st.st_mode) ) ? 0600 : 0666;
#endif
    for(int attempt = 0; attempt < 16; attempt++)
    {
#if defined(_WIN32) || defined(__WIN32)
        const unsigned long n = (unsigned long)InterlockedIncrement(&dng_partial_counter);
        if(dngPartialFilenameFor(dng_filename, (unsigned long)_getpid(), n, partial, bytes)) break;
        wchar_t * partial_w = dng_long_path_w(partial, NULL);
        if(!partial_w) break;
        const int fd = _wopen(partial_w, _O_RDWR | _O_CREAT | _O_EXCL | _O_BINARY, _S_IREAD | _S_IWRITE);
        const int open_errno = errno;
        free(partial_w);
        errno = open_errno;
#else
        const unsigned long n = (unsigned long)__sync_add_and_fetch(&dng_partial_counter, 1);
        if(dngPartialFilenameFor(dng_filename, (unsigned long)getpid(), n, partial, bytes)) break;
        const int fd = dng_open_partial_fd(partial, create_mode); /* adversary 4c5834af A2 */
#endif
        if(fd < 0)
        {
            if(errno == EEXIST) continue;
            break;
        }
#if defined(_WIN32) || defined(__WIN32)
        FILE * dngf = _fdopen(fd, "w+b");
#else
        FILE * dngf = fdopen(fd, "w+b");
#endif
        if(!dngf)
        {
            /* r3 (adversary 7c02dc03 A1): removed only while the name still names the file just created. r4 (adversary
             * 8b16bb02 A3): POSIX removes it while it is still open, so its identity cannot be another file's */
            unsigned long long created_volume = 0, created_file = 0;
            const int have_created_id = dng_fd_identity(fd, &created_volume, &created_file) == 0;
#if defined(_WIN32) || defined(__WIN32)
            _close(fd);
            if(have_created_id) dng_remove_name_of_file(partial, created_volume, created_file);
#else
            if(have_created_id) dng_remove_name_of_file(partial, created_volume, created_file);
            close(fd);
#endif
            break;
        }
        *partial_filename = partial;
        return dngf;
    }
    const int open_errno = errno; /* adversary e542ecc0 A5: the caller sees why the partial could not be made */
    free(partial);
    errno = open_errno;
    return NULL;
}

/* 1 when dng_filename names an existing regular file (an existing final that a re-export writes in place). */
static int dng_final_exists(const char * dng_filename)
{
#if defined(_WIN32) || defined(__WIN32)
    wchar_t * final_w = dng_long_path_w(dng_filename, NULL);
    if(!final_w) return 0;
    const DWORD attributes = GetFileAttributesW(final_w);
    free(final_w);
    return attributes != INVALID_FILE_ATTRIBUTES && !(attributes & FILE_ATTRIBUTE_DIRECTORY);
#else
    struct stat st;
    return stat(dng_filename, &st) == 0 && S_ISREG(st.st_mode);
#endif
}

static int dng_write_all(int fd, const unsigned char * data, size_t size)
{
    while(size > 0)
    {
#if defined(_WIN32) || defined(__WIN32)
        const unsigned chunk = size > 0x40000000u ? 0x40000000u : (unsigned)size;
        const int wrote = _write(fd, data, chunk);
#else
        const ssize_t wrote = write(fd, data, size);
        if(wrote < 0 && errno == EINTR) continue;
#endif
        if(wrote <= 0) return 1;
        data += wrote;
        size -= (size_t)wrote;
    }
    return 0;
}

#if !defined(_WIN32) && !defined(__WIN32)
/* r8 (adversary 1b65e7a6 A3): the atomic no-replace rename within one folder (`dirfd`, or AT_FDCWD for whole paths):
 * 0 renamed, -1 with errno. DNG-PUBLISH-RACE-HARDEN-1 (adversary 646e6838 A1): the Linux form needs the syscall
 * number, which this file leaves out under __STRICT_ANSI__ (clang/gcc -std=c99) as it did before; such a build, and any
 * system without the call, compiles no primitive and refuses typed (never a clobber). */
#if defined(__linux__) && defined(SYS_renameat2) && !defined(__STRICT_ANSI__)
#define DNG_HAVE_RENAME_NOREPLACE 1
static int dng_renameat_noreplace(int dirfd, const char * from, const char * to)
{
    return syscall(SYS_renameat2, dirfd, from, dirfd, to, 1u /* RENAME_NOREPLACE */) == 0 ? 0 : -1;
}
#elif defined(__APPLE__) && defined(RENAME_EXCL)
#define DNG_HAVE_RENAME_NOREPLACE 1
static int dng_renameat_noreplace(int dirfd, const char * from, const char * to)
{
    if(dirfd == AT_FDCWD) return renamex_np(from, to, RENAME_EXCL) == 0 ? 0 : -1;
    return renameatx_np(dirfd, from, dirfd, to, RENAME_EXCL) == 0 ? 0 : -1;
}
#else
#define DNG_HAVE_RENAME_NOREPLACE 0
#endif

/* r8 (adversary 1b65e7a6 A3): rename(from, to) that never replaces `to`. DNG-PUBLISH-RACE-HARDEN-1 (adversary
 * 646e6838 A1): classified by dngNoLinkPublishOutcome: 0 renamed, 1 `to` exists, 2 another failure, 3 no atomic
 * no-replace rename here (none compiled; FreeBSD, an old kernel or a FUSE file system without rename2 answer
 * ENOSYS/EINVAL/ENOTSUP). A path too long for the call (ENAMETOOLONG) is renamed relative to the shared folder, never
 * refused or replaced for its length. */
static int dng_rename_noreplace(const char * from, const char * to)
{
#if DNG_HAVE_RENAME_NOREPLACE
    int rc = dng_renameat_noreplace(AT_FDCWD, from, to);
    if(rc != 0 && errno == ENAMETOOLONG)
    {
        int dirfd = -1;
        const char * from_leaf = NULL;
        if(dng_open_dir_of(from, &dirfd, &from_leaf)) return 2;
        const char * to_slash = strrchr(to, '/');
        const char * to_leaf = to_slash ? to_slash + 1 : to;
        const size_t from_dir_len = (size_t)(from_leaf - from);
        const size_t to_dir_len = (size_t)(to_leaf - to);
        if(from_dir_len == to_dir_len && strncmp(from, to, from_dir_len) == 0)
            rc = dng_renameat_noreplace(dirfd, from_leaf, to_leaf);
        else
            errno = EXDEV; /* not one folder: a generic failure */
        const int at_errno = errno;
        dng_close_dir(dirfd);
        errno = at_errno;
    }
    return dngNoLinkPublishOutcome(rc, rc == 0 ? 0 : errno, 1);
#else
    (void)from;
    (void)to;
    return dngNoLinkPublishOutcome(-1, ENOSYS, 0);
#endif
}
#endif

/* r8 (adversary 1b65e7a6 A1): 1 when `path` is a symbolic link (Windows: a reparse point), which names another file. */
static int dng_path_is_link(const char * path)
{
#if defined(_WIN32) || defined(__WIN32)
    wchar_t * path_w = dng_long_path_w(path, NULL);
    if(!path_w) return 0;
    const DWORD attributes = GetFileAttributesW(path_w);
    free(path_w);
    return attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_REPARSE_POINT);
#else
    struct stat st;
    return lstat(path, &st) == 0 && S_ISLNK(st.st_mode);
#endif
}

/* r4 (sol B2): 1 when `path` is a name of the file id_volume/id_file; 0 when it is not or that cannot be told. */
static int dng_name_is_file(const char * path, unsigned long long id_volume, unsigned long long id_file)
{
    unsigned long long volume = 0, file = 0;
    return dng_name_identity(path, &volume, &file) == 0 && volume == id_volume && file == id_file;
}

#if defined(_WIN32) || defined(__WIN32)
/* r4 (sol B2, the Windows sibling): renames the file id_volume/id_file from from_w to to_w by its handle (what
 * MoveFileExW does with a name): the handle is opened, checked to be that file, and renamed, so a file another process
 * puts under from_w is never moved. Not onto an existing name unless `replace`. Returns 0, or 1 with *move_error
 * (ERROR_FILE_INVALID: from_w is another file, nothing changed). seam_name is the narrow from_w for test stage 20. */
static int dng_move_file_w(const wchar_t * from_w, const wchar_t * to_w, int replace, unsigned long long id_volume,
                           unsigned long long id_file, const char * seam_name, DWORD * move_error)
{
    const HANDLE h = CreateFileW(from_w, DELETE | SYNCHRONIZE | FILE_READ_ATTRIBUTES,
                                 FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING,
                                 FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_WRITE_THROUGH, NULL);
    if(h == INVALID_HANDLE_VALUE)
    {
        *move_error = GetLastError();
        return 1;
    }
    int ret = 1;
    unsigned long long h_volume = 0, h_file = 0;
    const size_t name_bytes = wcslen(to_w) * sizeof(wchar_t);
    FILE_RENAME_INFO * rename_info = (FILE_RENAME_INFO*)calloc(1, sizeof(FILE_RENAME_INFO) + name_bytes);
    if(!rename_info) *move_error = ERROR_NOT_ENOUGH_MEMORY;
    else if(dng_handle_identity(h, &h_volume, &h_file) != 0) *move_error = GetLastError();
    else if(h_volume != id_volume || h_file != id_file) *move_error = ERROR_FILE_INVALID;
    else
    {
        if(dng_replace_failure_stage == 20 && seam_name) /* test seam: another process takes the name after the check */
            dng_seam_add_name(seam_name, seam_name);
        rename_info->ReplaceIfExists = replace ? TRUE : FALSE;
        rename_info->FileNameLength = (DWORD)name_bytes;
        memcpy(rename_info->FileName, to_w, name_bytes);
        if(SetFileInformationByHandle(h, FileRenameInfo, rename_info, (DWORD)(sizeof(FILE_RENAME_INFO) + name_bytes)))
            ret = 0;
        else *move_error = GetLastError();
    }
    free(rename_info);
    CloseHandle(h);
    return ret;
}
#endif

#if !defined(_WIN32) && !defined(__WIN32)
/* r5 (opus key3 B1): flags that open a file only to compare its bytes: never through a symbolic link, and never waiting
 * for the other end of a FIFO */
#if defined(O_NOFOLLOW) && defined(O_NONBLOCK)
#define DNG_OPEN_COMPARE_FLAGS (O_RDONLY | O_NOFOLLOW | O_NONBLOCK)
#elif defined(O_NOFOLLOW)
#define DNG_OPEN_COMPARE_FLAGS (O_RDONLY | O_NOFOLLOW)
#else
#define DNG_OPEN_COMPARE_FLAGS O_RDONLY
#endif
static int dng_open_for_compare(const char * path)
{
    if(dng_replace_failure_stage == 42) /* r11 test seam (adversary 4a99a657 A3): every read-back open fails (EIO) */
    {
        errno = EIO;
        return -1;
    }
    const int fd = open(path, DNG_OPEN_COMPARE_FLAGS);
    if(fd >= 0 || errno != ENAMETOOLONG) return fd;
    int dirfd = -1;
    const char * leaf = NULL;
    if(dng_open_dir_of(path, &dirfd, &leaf)) return -1;
    const int at_fd = openat(dirfd, leaf, DNG_OPEN_COMPARE_FLAGS);
    dng_close_dir(dirfd);
    return at_fd;
}

/* r9 (G5): the nanoseconds of a struct stat's modification and change times where this build has them. macOS names them
 * st_mtimespec/st_ctimespec; glibc (POSIX 2008 visible), musl and the BSDs define st_mtime as st_mtim.tv_sec, which is
 * the sign that st_mtim/st_ctim exist. Otherwise only the seconds are compared (DNG_ST_NSEC_KNOWN 0). */
#if defined(__APPLE__)
#define DNG_ST_MTIME_NSEC(s) ((long long)(s).st_mtimespec.tv_nsec)
#define DNG_ST_CTIME_NSEC(s) ((long long)(s).st_ctimespec.tv_nsec)
#define DNG_ST_NSEC_KNOWN 1
#elif defined(st_mtime)
#define DNG_ST_MTIME_NSEC(s) ((long long)(s).st_mtim.tv_nsec)
#define DNG_ST_CTIME_NSEC(s) ((long long)(s).st_ctim.tv_nsec)
#define DNG_ST_NSEC_KNOWN 1
#else
#define DNG_ST_MTIME_NSEC(s) 0LL
#define DNG_ST_CTIME_NSEC(s) 0LL
#define DNG_ST_NSEC_KNOWN 0
#endif

/* r5: reads up to `size` bytes at `offset`, all of them unless the file ends first; the count, or -1 on an error */
static long long dng_read_at(int fd, unsigned char * data, size_t size, long long offset)
{
    size_t done = 0;
    while(done < size)
    {
        const ssize_t got = pread(fd, data + done, size - done, (off_t)(offset + (long long)done));
        if(got < 0 && errno == EINTR) continue;
        if(got < 0) return -1;
        if(got == 0) break;
        done += (size_t)got;
    }
    return (long long)done;
}

/* r10 (Grok G8, hub ACK 7429209284): the per-writer proof for a publication by name on a volume whose times do not
 * tell two files apart (vfat, exFAT, HFS+, a build that reads only seconds; r12: any Linux volume). A random token is
 * written at the end of the held partial before the link or the no-replace rename, the final's name is asked for it,
 * and the token is truncated off again. Another process's file with this writer's bytes does not end in it.
 * r12 (adversary f792e342 A1): on every volume, since no volume's times are proven (dngPublishedFinalProofOutcome). */
#define DNG_WRITER_TOKEN_BYTES 16
static volatile unsigned long dng_writer_token_counter = 0;

/* fills `token` from /dev/urandom; where that cannot be read, from the pid, the time, a counter and an address, mixed */
static void dng_writer_token_fill(unsigned char * token)
{
    size_t got = 0;
    const int fd = open("/dev/urandom", O_RDONLY);
    while(fd >= 0 && got < DNG_WRITER_TOKEN_BYTES)
    {
        const ssize_t r = read(fd, token + got, DNG_WRITER_TOKEN_BYTES - got);
        if(r < 0 && errno == EINTR) continue;
        if(r <= 0) break;
        got += (size_t)r;
    }
    if(fd >= 0) close(fd);
    if(got == DNG_WRITER_TOKEN_BYTES) return;
    unsigned long long x = (unsigned long long)getpid() * 0x9E3779B97F4A7C15ULL ^ (unsigned long long)time(NULL)
                           ^ (unsigned long long)(uintptr_t)token ^ ((unsigned long long)++dng_writer_token_counter << 40);
    for(size_t i = 0; i < DNG_WRITER_TOKEN_BYTES; i++)
    {
        x += 0x9E3779B97F4A7C15ULL; /* splitmix64 */
        unsigned long long z = x;
        z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
        z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
        token[i] = (unsigned char)((z ^ (z >> 31)) >> 24);
    }
}

/* writes a new token at the end of the open file `fd`; 0 with *token_at = the size before it, 1 when it could not be
 * written (the file is cut back to that size then) */
static int dng_append_writer_token(int fd, unsigned char * token, long long * token_at)
{
    struct stat st;
    if(fstat(fd, &st) != 0) return 1;
    dng_writer_token_fill(token);
    const long long at = (long long)st.st_size;
    size_t done = 0;
    while(done < DNG_WRITER_TOKEN_BYTES)
    {
        const ssize_t wrote = pwrite(fd, token + done, DNG_WRITER_TOKEN_BYTES - done, (off_t)(at + (long long)done));
        if(wrote < 0 && errno == EINTR) continue;
        if(wrote <= 0)
        {
            (void)ftruncate(fd, (off_t)at);
            return 1;
        }
        done += (size_t)wrote;
    }
    *token_at = at;
    return 0;
}

/* r12 (adversary 6f85d955 A1): an exclusive flock of `fd`; 1 granted, 0 not (seam 43: a volume without flock).
 * r12 (adversary f792e342 A2): never a blocking wait. Another process can hold a lock on the file for as long as it
 * likes, and a blocking flock then never returned (the final kept aside, the commit and its writer thread hung). Each
 * attempt is LOCK_NB, a busy lock is asked again after 10 ms, and then the lock is not granted (0), which every caller
 * handles as a volume without flock.
 * r16 (adversary 9b682a88 A2): "3 s in all" counted only the 300 sleeps, so the time of each flock call and each late
 * wake-up came on top. Now the 3 s budget is read on the monotonic clock (dngRetryWithinBudget): a sleep never runs
 * past it, no try starts later than one late wake-up after it, and the wait ends within 3 s plus one LOCK_NB call and
 * one late wake-up. The last sleep is followed by its LOCK_NB try (the budget bounds the waiting: dng.h). */
#define DNG_LOCK_STEP_NS 10000000LL
#define DNG_LOCK_BUDGET_NS 3000000000LL
static int dng_lock_try(void * ctx)
{
    if(flock(*(const int *)ctx, LOCK_EX | LOCK_NB) == 0) return 1;
    if(errno == EINTR) return 0;
#if defined(EWOULDBLOCK)
    if(errno == EAGAIN || errno == EWOULDBLOCK) return 0;
#else
    if(errno == EAGAIN) return 0;
#endif
    return -1;
}

static int dng_lock_fd(int fd)
{
    if(dng_replace_failure_stage == 43) /* r12 test seam: flock is not supported on this volume */
    {
        errno = EOPNOTSUPP;
        return 0;
    }
    return dngRetryWithinBudget(dng_lock_try, DNG_LOCK_STEP_NS, DNG_LOCK_BUDGET_NS, dng_retry_now_ns, dng_retry_sleep_ns,
                                &fd);
}

/* r12: whether the open file `fd` ends in `token` at token_at and nothing after it: 1 yes, 0 no, -1 cannot be read */
static int dng_fd_ends_in_token(int fd, const unsigned char * token, long long token_at)
{
    struct stat st;
    unsigned char tail[DNG_WRITER_TOKEN_BYTES];
    if(fstat(fd, &st) != 0) return -1;
    if((long long)st.st_size != token_at + DNG_WRITER_TOKEN_BYTES) return 0;
    if(dng_read_at(fd, tail, DNG_WRITER_TOKEN_BYTES, token_at) != (long long)DNG_WRITER_TOKEN_BYTES) return -1;
    return memcmp(tail, token, DNG_WRITER_TOKEN_BYTES) == 0 ? 1 : 0;
}

/* cuts the token off the open file `fd` again: 0 when the file no longer carries it afterwards, 1 when not shown.
 * r11 (adversary 4a99a657 A1): only while the file still ends in this token and nothing after it. Once published, its
 * file can be rewritten in place by another writer's re-export of the same final (dng_copy_into_existing_final); a
 * truncate to this writer's length would then cut that writer's frame. A file of another size or tail is no longer
 * this writer's tokened file, so nothing is cut (0).
 * r11 (adversary 381633c0 A1): the check and the truncate run under an exclusive flock of this descriptor, and every
 * in-place rewrite of an existing final takes the same lock on its own descriptor before its truncation and keeps it
 * until its last write is done (dng_lock_for_rewrite), so a rewrite is either wholly before the check (the size or the
 * tail then differs) or wholly after the truncate.
 * r12 (adversary 6f85d955 A1): where no flock is granted (an error other than EINTR: a volume without flock, ENOLCK),
 * a file that may be published (`published` 1) is never cut: 1, and dngCommitPartial then reports the token
 * (dng_publish_no_clobber). Before r12 the check and the truncate ran unlocked there, and an in-place re-export by
 * another writer in between was cut to this writer's length. A partial that was never published (`published` 0: its
 * link or rename found a final, or was refused) has no other writer, so its token is still cut unlocked. */
static int dng_drop_writer_token(int fd, const unsigned char * token, long long token_at, int published)
{
    if(dng_replace_failure_stage == 39 || dng_replace_failure_stage == 40 || dng_replace_failure_stage == 42
       || dng_replace_failure_stage == 44)
        return 1; /* test seam: fails without effect */
    const int locked = dng_lock_fd(fd);
    if(!locked && published) return 1; /* r12 (adversary 6f85d955 A1): never cut a published file unlocked */
    int ret = 1;
    const int ends = dng_fd_ends_in_token(fd, token, token_at);
    if(ends == 0) ret = 0;
    else if(ends == 1)
    {
        for(int attempt = 0; attempt < 8; attempt++)
        {
            if(ftruncate(fd, (off_t)token_at) == 0) break;
            if(errno != EINTR) break;
        }
        struct stat st;
        ret = fstat(fd, &st) == 0 && (long long)st.st_size == token_at ? 0 : 1;
    }
    if(locked) (void)flock(fd, LOCK_UN);
    return ret;
}

/* r11 (adversary 381633c0 A1): the lock an in-place rewrite of an existing final holds from before its truncation until
 * its descriptor is closed (dng_drop_writer_token). r12 (adversary 6f85d955 A1): 1 when granted; 0 when not, and the
 * rewrite then leaves the final untouched (the frame fails), so no file is rewritten in place without the lock. Before
 * r12 a volume without flock rewrote unlocked, and a token cut could truncate that rewrite. */
static int dng_lock_for_rewrite(int fd)
{
    return dng_lock_fd(fd);
}

/* whether the file `path` opens ends in `token` at token_at (and nothing after it): 1 yes, 0 no, -1 cannot be read */
static int dng_name_has_writer_token(const char * path, const unsigned char * token, long long token_at)
{
    const int fd = dng_open_for_compare(path);
    if(fd < 0) return -1;
    int same = -1;
    struct stat st;
    unsigned char tail[DNG_WRITER_TOKEN_BYTES];
    if(fstat(fd, &st) == 0)
    {
        if(!S_ISREG(st.st_mode) || (long long)st.st_size != token_at + DNG_WRITER_TOKEN_BYTES) same = 0;
        else if(dng_read_at(fd, tail, DNG_WRITER_TOKEN_BYTES, token_at) == (long long)DNG_WRITER_TOKEN_BYTES)
            same = memcmp(tail, token, DNG_WRITER_TOKEN_BYTES) == 0;
    }
    close(fd);
    return same;
}

/* r5 (opus key3 B1): whether the bytes of `path` are the held file's: 1 equal, 0 different (or `path` is not a regular
 * file), -1 when either cannot be read. Sizes are not asked: both files are read to their ends.
 * r7 (adversary 2c37cbc5 A1): *attrs_same is whether the attributes of the file `path` opened are the held file's: link
 * count, size, mode, owner and modification time (seconds), all of the file, not of a name, so a drive that numbers each
 * name still reports them alike for two names of one file; -1 when either cannot be read.
 * r9 (G5): the modification and change times are compared to the nanosecond where the build reads them
 * (dngFileTimesSame). */
static int dng_name_has_bytes_of(const char * path, int held_fd, int * attrs_same)
{
    *attrs_same = -1;
    if(held_fd < 0) return -1;
    const int fd = dng_open_for_compare(path);
    if(fd < 0) return -1;
    int same = -1;
    struct stat st, held_st;
    const size_t buffer_bytes = (size_t)1 << 16;
    unsigned char * buffer = (unsigned char*)malloc(2 * buffer_bytes);
    if(buffer && fstat(fd, &st) == 0)
    {
        if(fstat(held_fd, &held_st) == 0)
            *attrs_same = st.st_nlink == held_st.st_nlink && st.st_size == held_st.st_size
                          && st.st_mode == held_st.st_mode && st.st_uid == held_st.st_uid
                          /* r11 test seam 37 to 41 (r12: and 43, 44): a coarse-time volume reads both files' times as
                           * one FAT step */
                          && ((dng_replace_failure_stage >= 37 && dng_replace_failure_stage <= 41)
                              || dng_replace_failure_stage == 43 || dng_replace_failure_stage == 44 ||
                              dngFileTimesSame((long long)st.st_mtime, DNG_ST_MTIME_NSEC(st), (long long)st.st_ctime,
                                              DNG_ST_CTIME_NSEC(st), (long long)held_st.st_mtime,
                                              DNG_ST_MTIME_NSEC(held_st), (long long)held_st.st_ctime,
                                              DNG_ST_CTIME_NSEC(held_st), DNG_ST_NSEC_KNOWN) == 1);
        if(!S_ISREG(st.st_mode)) same = 0;
        else
        {
            (void)fsync(held_fd); /* a network drive: the bytes are on the server before the other name is read */
            for(long long offset = 0; same == -1; offset += (long long)buffer_bytes)
            {
                const long long held_got = dng_read_at(held_fd, buffer, buffer_bytes, offset);
                const long long got = dng_read_at(fd, buffer + buffer_bytes, buffer_bytes, offset);
                if(held_got < 0 || got < 0) break;
                if(got != held_got || memcmp(buffer, buffer + buffer_bytes, (size_t)got) != 0) same = 0;
                else if((size_t)got < buffer_bytes) same = 1;
            }
        }
    }
    free(buffer);
    close(fd);
    return same;
}

/* r5 (opus key3 B1): whether `to`, just published from `from`, is this writer's file (dngPublishedFinalOutcome): 0 or 2.
 * Read on the held descriptor where it is readable, otherwise on `from`, while that still has this file's number.
 * r7 (adversary 2c37cbc5 A1): the bytes and the attributes are read on the same descriptor. `linked` is 1 after link()
 * (`from` must still name this file), 0 after a no-replace rename (which takes `from` away, so it is not asked).
 * r10 (Grok G8): decided by dngPublishedFinalProofOutcome. `times_proven` is 0 on POSIX since r12 (adversary f792e342
 * A1: no volume's times are proven), 1 on Windows, which reads nothing back; `token` (NULL: none written) is the per-writer token at token_at, asked on `to` first. */
static int dng_published_outcome(const char * from, const char * to, int held_fd, unsigned long long from_volume,
                                 unsigned long long from_file, int number_same, int linked, int times_proven,
                                 const unsigned char * token, long long token_at)
{
    const int token_same = token ? dng_name_has_writer_token(to, token, token_at) : -1;
    if(number_same == 1 || token_same == 0)
        return dngPublishedFinalProofOutcome(number_same, -1, -1, -1, times_proven, token_same);
    unsigned long long volume = 0, file = 0;
    const int source_id = dng_name_identity(from, &volume, &file);
    const int source_same = source_id < 0 ? -1 : (source_id == 0 && volume == from_volume && file == from_file);
    int attrs_same = -1;
    int bytes_same = dng_name_has_bytes_of(to, held_fd, &attrs_same);
    if(bytes_same < 0 && source_same == 1)
    {
        const int source_fd = dng_open_for_compare(from);
        if(source_fd >= 0 && dng_fd_identity(source_fd, &volume, &file) == 0 && volume == from_volume && file == from_file)
            bytes_same = dng_name_has_bytes_of(to, source_fd, &attrs_same);
        if(source_fd >= 0) close(source_fd);
    }
    return dngPublishedFinalProofOutcome(number_same, bytes_same, attrs_same, linked ? source_same : -1, times_proven,
                                         token_same);
}
#endif

/* r7 (adversary dea6e562 A1): gives `from` the name `to` only when nothing is named `to`. r2 (adversary 5d26a69f A1):
 * on success `from` no longer names the file on every path (POSIX: the link's old name is removed here; a no-replace
 * rename or the Windows move consumed it), so the caller removes nothing by that name: once it is free, another writer
 * (another host with the same pid and counter) may already hold it, and a removal would delete that file. Returns 0 when published, 1
 * when `to` exists (nothing changed), 2 on another failure, 3 when this file system offers no way to publish without
 * the risk of replacing (nothing changed). POSIX: link (linkat in the shared folder when a path is too long); where the
 * file system has no hard links (EPERM, ENOTSUP, EOPNOTSUPP, ENOSYS, EMLINK, EXDEV), only an atomic no-replace rename
 * (dng_rename_noreplace), and 3 where there is none. DNG-PUBLISH-RACE-HARDEN-1 (adversary 646e6838 A1): the r8 fallback
 * (an lstat of `to`, then a rename that replaces) is gone: a final published between the two was clobbered. No path
 * here renames over an existing name. Windows: a rename by handle without replace (dng_move_file_w, what MoveFileExW
 * does by name), atomic and no-replace on every volume type (NTFS, FAT, exFAT, SMB), so it never answers 3.
 * r3 (adversary b8af20ff A2): 4 when `to` was published by link() but `from` still names the file (its removal failed,
 * checked by dng_remove_name_of_file): the base hid that failure and answered 0, leaving the partial as the final's
 * second name, so every later re-export of that final was refused. The caller fails the frame and removes nothing by
 * the name `from` again (it was asked and retried there). Windows never answers 4 (one atomic move).
 * r3 (adversary 7c02dc03 A2): `from` is removed only while it names the file the caller holds (from_volume/from_file),
 * never a file another process put under that name after the link.
 * r4 (sol B2, adversary 2d3ca47a A2): and only that file is ever reported published. Windows moves it by its handle,
 * after checking that the handle is that file, so no swap of the name can matter. POSIX has no call that links or
 * renames by descriptor for an ordinary user, so `from` is checked before and `to` is read back after: 2 unless `to` is
 * that file. r7 (adversary 2c37cbc5 A4): `to` is then always left, since it may be a final another writer published
 * meanwhile, even from the same partial name (r4 removed it when it shared a number with `from`). The gap that stays needs
 * a same-user rename of this writer's tokened name between two calls, and the frame fails then too. FAT and exFAT make a file id out of the directory slot, so a swap into the same slot cannot
 * be told apart there.
 * r5 (opus key3 B1): some drives give each name of one file its own number (sshfs, SMB noserverino), so on POSIX a `to`
 * whose number differs is not refused for that alone: dng_published_outcome asks the bytes, the attributes (r7: no longer
 * the link count's rise) and the partial's name, and only a `to` those do not show to be this file answers 2. held_fd is the caller's descriptor of this file (POSIX; -1 = none).
 * r5 (fable B1): its number is read again on held_fd before each comparison.
 * r10 (Grok G8): one try; dng_publish_no_clobber (below) adds the per-writer token around it where the held file's times
 * are not proven (times_proven, token and token_at are passed to dng_published_outcome).
 * r11 (adversary 4a99a657 A1): after link() the token is cut off here, right after the read-back and while `from` still
 * names the file: a second name makes every other writer's in-place re-export of the final refuse (and retry) before it
 * writes, so the truncate cannot cut that writer's frame. *token_dropped: -1 not tried here, 0 cut, 1 not shown. */
static int dng_publish_no_clobber_once(const char * from, const char * to, unsigned long long from_volume,
                                       unsigned long long from_file, int held_fd, int times_proven,
                                       const unsigned char * token, long long token_at, int * token_dropped)
{
    *token_dropped = -1;
    if(dng_replace_failure_stage == 5) return 3; /* test seam: no hard links and no atomic no-replace rename */
#if defined(_WIN32) || defined(__WIN32)
    (void)held_fd; /* the move is by handle and gives one file one name, so nothing is read back */
    (void)times_proven;
    (void)token;
    (void)token_at;
    wchar_t * from_w = dng_long_path_w(from, NULL);
    wchar_t * to_w = dng_long_path_w(to, NULL);
    int ret = 2;
    if(from_w && to_w)
    {
        DWORD move_error = ERROR_SUCCESS;
        if(dng_move_file_w(from_w, to_w, 0, from_volume, from_file, from, &move_error) == 0) ret = 0;
        else if(move_error == ERROR_ALREADY_EXISTS || move_error == ERROR_FILE_EXISTS) ret = 1;
    }
    free(from_w);
    free(to_w);
    return ret;
#else
    dng_refresh_identity(held_fd, &from_volume, &from_file);
    if(!dng_name_is_file(from, from_volume, from_file)) return 2; /* r4: nothing changed */
    if(dng_replace_failure_stage == 20 || dng_replace_failure_stage == 27 || dng_replace_failure_stage == 31
       || dng_replace_failure_stage == 38)
        dng_seam_add_name(from, from); /* test seam: another process takes the name `from` right before the link */
    int linked;
    if(dng_replace_failure_stage == 38 || dng_replace_failure_stage == 41 || dng_replace_failure_stage == 42)
        /* r11 test seam: no hard links (vfat): the no-replace rename */
    {
        linked = -1;
        errno = EPERM;
    }
    else linked = link(from, to);
    if(linked != 0 && errno == ENAMETOOLONG)
    {
        int dirfd = -1;
        const char * from_leaf = NULL;
        if(dng_open_dir_of(from, &dirfd, &from_leaf)) return 2;
        const char * to_slash = strrchr(to, '/');
        const char * to_leaf = to_slash ? to_slash + 1 : to;
        const size_t from_dir_len = (size_t)(from_leaf - from);
        const size_t to_dir_len = (size_t)(to_leaf - to);
        if(from_dir_len == to_dir_len && strncmp(from, to, from_dir_len) == 0)
            linked = linkat(dirfd, from_leaf, dirfd, to_leaf, 0);
        else
            errno = EXDEV;
        const int at_errno = errno;
        dng_close_dir(dirfd);
        errno = at_errno;
    }
    if(linked == 0)
    {
        unsigned long long to_volume = 0, to_file = 0;
        const int to_id = dng_name_identity(to, &to_volume, &to_file);
        if(to_id == 1) return 2; /* r4: another process took the final away again */
        if(dng_replace_failure_stage == 26 || dng_replace_failure_stage == 27 || dng_replace_failure_stage == 31)
            to_file++; /* test seam: the final reports a file number of its own */
        dng_refresh_identity(held_fd, &from_volume, &from_file);
        const int number_same = to_id != 0 ? -1 : (to_volume == from_volume && to_file == from_file);
        /* r4 (sol B2): another file was linked, or another writer replaced `to` since. r7 (adversary 2c37cbc5 A4): `to`
         * is left as it is. That the file under `to` also has the name `from` does not show that this call made `to`:
         * another writer can publish its own file from that same partial name (its process reused the name after this
         * file was moved off it), and removing `to` would delete that writer's published final. */
        if(dng_published_outcome(from, to, held_fd, from_volume, from_file, number_same, 1, times_proven, token, token_at)
           != 0)
            return 2;
        if(token) *token_dropped = dng_drop_writer_token(held_fd, token, token_at, 1); /* r11 A1: two names yet */
        /* r2 (adversary 5d26a69f A1): `from` goes here, so every path consumes it. r3 (adversary b8af20ff A2): and that
         * is checked: removed while it still names the published file, retried, and 4 when it cannot be shown gone.
         * r3 (adversary 7c02dc03 A2): bound to the identity known before the link, never one read after it. */
        if(dng_replace_failure_stage == 18) /* test seam: another process moves this file away from the name `from` */
            dng_seam_add_name(from, from); /* and puts its own file under it (existing == new_name) */
        return dng_remove_name_of_file(from, from_volume, from_file) == 0 ? 0 : 4;
    }
    if(errno == EEXIST) return 1;
    if(errno == EPERM || errno == ENOTSUP || errno == EOPNOTSUPP || errno == ENOSYS || errno == EMLINK
       || errno == EXDEV)
    {
        /* r8 (adversary 1b65e7a6 A3): no hard links here, so the rename must not replace a final that appeared: an
         * atomic no-replace rename where the system has one (Linux renameat2 RENAME_NOREPLACE, macOS renamex_np
         * RENAME_EXCL, both through dng_rename_noreplace). DNG-PUBLISH-RACE-HARDEN-1 (adversary 646e6838 A1):
         * otherwise the typed refusal (3); checking the name's absence before a replacing rename left a window in
         * which another writer's final was clobbered. */
        const int renamed = dng_rename_noreplace(from, to);
        if(renamed != 0) return renamed;
        /* r4 (sol B2): read back; a file that is not this one is left, the rename gave it its only name. r5: the number
         * is read again after the rename, and a different one alone does not refuse (a rename raises no link count) */
        unsigned long long to_volume = 0, to_file = 0;
        const int to_id = dng_name_identity(to, &to_volume, &to_file);
        if(to_id == 1) return 2;
        if(dng_replace_failure_stage == 42) to_file++; /* r11 test seam: the final reports a number of its own (sshfs) */
        dng_refresh_identity(held_fd, &from_volume, &from_file);
        const int number_same = to_id != 0 ? -1 : (to_volume == from_volume && to_file == from_file);
        return dng_published_outcome(from, to, held_fd, from_volume, from_file, number_same, 0, times_proven, token,
                                     token_at);
    }
    return 2;
#endif
}

/* r10 (Grok G8, hub ACK 7429209284): dng_publish_no_clobber_once, with the per-writer proof on POSIX. Where the held
 * file's times are not proven for its volume (r12: every volume, adversary f792e342 A1; where the partial can be locked)
 * and `may_tag` is 1 (the caller's held_fd is this writer's partial, open read-write), a random token is written at the
 * partial's end before the link or the no-replace rename and the final's name must end in it; it is cut off again
 * afterwards. A token that cannot be written publishes nothing (2). A token that cannot be cut off fails the frame: an
 * existing final answers 2 (the partial is never copied into it with the token). r11 (Grok G11): where this file may be
 * under the final's name with the token still at its end (after a proven publication, 0 or 4, and, adversary 4a99a657
 * A3, after a link or rename whose read-back could not prove it, 2, unless the final's name is shown to hold another
 * file or nothing), that name is removed while it names this file: 5 when this tokened file is then not under it (the
 * frame fails; another writer's final may stand there), else 6 (the final may hold the frame followed by the token, and
 * this code says so). After a 2 the partial's name is removed too, while it names this file (the commit's cleanup does
 * not ask it after 5 or 6). r11 (A1): after link() the token is cut off inside dng_publish_no_clobber_once while the
 * file still has two names; after a no-replace rename it is cut here, only while the file still ends in it.
 * Windows moves by handle and reads nothing back, so it writes no token.
 * may_tag 0 (the put-back of a final kept aside, whose answer only matters when it is 3) writes none, and with unproven
 * times its read-back then proves nothing but the held file's number. */
static int dng_publish_no_clobber(const char * from, const char * to, unsigned long long from_volume,
                                  unsigned long long from_file, int held_fd, int may_tag)
{
    int token_dropped = -1;
#if defined(_WIN32) || defined(__WIN32)
    (void)may_tag;
    return dng_publish_no_clobber_once(from, to, from_volume, from_file, held_fd, 1, NULL, -1, &token_dropped);
#else
    /* r12 (adversary f792e342 A1): times never prove the final is this file (0), so the token is written wherever it
     * can later be cut off under the lock: the partial is asked for the flock first (and let go). A volume that grants
     * none gets no token, and its final is then only this file when it has the held file's number (a drive that numbers
     * each name fails the frame there, 2): never a cut, a rewrite or a removal without the lock. */
    unsigned char token[DNG_WRITER_TOKEN_BYTES];
    long long token_at = -1;
    int lockable = 0;
    if(may_tag && held_fd >= 0 && dng_replace_failure_stage != 5)
    {
        lockable = dng_lock_fd(held_fd);
        if(lockable) (void)flock(held_fd, LOCK_UN);
    }
    if(lockable && dng_append_writer_token(held_fd, token, &token_at) != 0) return 2;
    const int ret = dng_publish_no_clobber_once(from, to, from_volume, from_file, held_fd, 0,
                                                token_at >= 0 ? token : NULL, token_at, &token_dropped);
    if(token_at < 0) return ret;
    if(dng_replace_failure_stage == 41 && ret == 0 && token_dropped < 0)
        dng_seam_add_name(to, NULL); /* test seam: another writer re-exports the final in place right now */
    /* r12 (adversary 6f85d955 A1): `published` 0 only where nothing was published (1, 3): that partial is cut unlocked */
    if(token_dropped == 0
       || (token_dropped < 0 && dng_drop_writer_token(held_fd, token, token_at, ret != 1 && ret != 3) == 0))
        return ret;
    if(ret == 1 || ret == 3) return ret == 1 ? 2 : 3; /* nothing published: the commit's cleanup takes the partial */
    unsigned long long volume = 0, file = 0;
    if(ret == 2 && (dng_name_has_writer_token(to, token, token_at) == 0 || dng_name_identity(to, &volume, &file) == 1))
        return 2; /* the final's name holds another file, or nothing: this tokened file was not published there */
    if(dng_replace_failure_stage == 44 && ret == 0)
        dng_seam_add_name(to, NULL); /* r12 test seam: another writer re-exports the final in place right now */
    /* r12 (adversary 6f85d955 A1, the class sibling of the cut): the final's name is removed below by this file's
     * identity, and an in-place re-export by another writer keeps that identity, so the removal would delete that
     * writer's published frame. It runs under the same flock as the cut and the rewrite, and only while this file still
     * ends in this writer's token: a file that no longer does was rewritten by another writer and stands (ret, as a cut
     * that finds another tail). Without the lock nothing published is touched: 6, the final may hold the frame and the
     * token (after a 2 the partial's own name is still removed, while it names this file). */
    const int locked = dng_lock_fd(held_fd);
    if(locked && dng_fd_ends_in_token(held_fd, token, token_at) == 0)
    {
        (void)flock(held_fd, LOCK_UN);
        return ret;
    }
    /* r11 (Grok G11): this file may be the final with the token at its end. A drive that numbers each name reports the
     * final as another file to the identity-bound removal (which then removes nothing), so the token is asked again. */
    dng_refresh_identity(held_fd, &from_volume, &from_file);
    if(ret == 2) (void)dng_remove_name_of_file(from, from_volume, from_file);
    if(!locked) return 6;
    (void)dng_remove_name_of_file(to, from_volume, from_file);
    const int left = dng_name_has_writer_token(to, token, token_at);
    const int outcome = left == 0 || (left < 0 && dng_name_identity(to, &volume, &file) == 1) ? 5 : 6;
    (void)flock(held_fd, LOCK_UN);
    return outcome;
#endif
}

/* r7 (adversary dea6e562 A1): the closed partial, opened again for reading (the replace copies from it). */
static FILE * dng_open_partial_for_read(const char * partial)
{
#if defined(_WIN32) || defined(__WIN32)
    wchar_t * partial_w = dng_long_path_w(partial, NULL);
    if(!partial_w) return NULL;
    FILE * in = _wfopen(partial_w, L"rb");
    free(partial_w);
    return in;
#else
    FILE * in = fopen(partial, "rb");
    if(in || errno != ENAMETOOLONG) return in;
    int dirfd = -1;
    const char * leaf = NULL;
    if(dng_open_dir_of(partial, &dirfd, &leaf)) return NULL;
    const int fd = openat(dirfd, leaf, O_RDONLY);
    dng_close_dir(dirfd);
    if(fd < 0) return NULL;
    in = fdopen(fd, "rb");
    if(!in) close(fd);
    return in;
#endif
}

/* r8 (adversary dea6e562 A2): how many names the open file `fd` has (hard links). DNG-PUBLISH-RACE-HARDEN-1 (adversary
 * 646e6838 A3): and its size, both read on the handle; non-zero when either cannot be read. Windows: FileStandardInfo,
 * which needs no access right on the handle (the aside is opened write-only). */
static int dng_fd_names_and_size(int fd, long * links, long long * size)
{
#if defined(_WIN32) || defined(__WIN32)
    const intptr_t handle = _get_osfhandle(fd);
    if(handle == -1) return 1;
    FILE_STANDARD_INFO info;
    if(!GetFileInformationByHandleEx((HANDLE)handle, FileStandardInfo, &info, sizeof(info))) return 1;
    *links = (long)info.NumberOfLinks;
    *size = (long long)info.EndOfFile.QuadPart;
#else
    struct stat st;
    if(fstat(fd, &st) != 0) return 1;
    *links = (long)st.st_nlink;
    *size = (long long)st.st_size;
#endif
    return 0;
}

/* DNG-PUBLISH-RACE-HARDEN-1 (adversary 646e6838 A3): truncates the open file `fd` only while it has one name, read on
 * the held handle immediately before the truncation. Returns 0 truncated; 1 untouched (another name, a count that
 * cannot be read, or a truncation that failed with the size unchanged), with *other_names set when another name was
 * seen; 2 possibly damaged (the truncation failed and the size read again differs, or cannot be read). POSIX: an
 * interrupted truncation (EINTR) reads the count again and retries, at most 8 tries. A failed truncation counts as
 * untouched only on a fresh size read that matches the size before the first try. */
static int dng_truncate_if_sole_name(int fd, int * other_names)
{
    *other_names = 0;
    long long first_size = -1;
    for(int attempt = 0; attempt < 8; attempt++)
    {
        long links = -1;
        long long size = -1;
        const int unreadable = dng_fd_names_and_size(fd, &links, &size);
        if(attempt == 0)
        {
            if(unreadable) return 1;
            first_size = size;
        }
        else if(unreadable || size != first_size)
        {
            *other_names = !unreadable && links > 1;
            return 2; /* an interrupted try may have taken effect */
        }
        if(dng_replace_failure_stage == 3) links = 2; /* test seam: a name was added after the open */
        if(links != 1)
        {
            *other_names = links > 1;
            return 1;
        }
        int truncate_rc;
        if(dng_replace_failure_stage == 7)
        {
            truncate_rc = -1; /* test seam: fails without effect */
            errno = EIO;
        }
        else
        {
#if defined(_WIN32) || defined(__WIN32)
            truncate_rc = _chsize(fd, 0);
#else
            truncate_rc = ftruncate(fd, 0);
#endif
            if(truncate_rc == 0 && (dng_replace_failure_stage == 6 || dng_replace_failure_stage == 10))
            {
                truncate_rc = -1; /* test seam: took effect, then reports failure */
                errno = EIO;
            }
        }
        if(truncate_rc == 0) return 0;
#if !defined(_WIN32) && !defined(__WIN32)
        if(errno == EINTR) continue;
#endif
        long long size_after = -1;
        const int unreadable_after = dng_fd_names_and_size(fd, &links, &size_after);
        if(dng_replace_failure_stage == 10) links = 2; /* test seam: a name was added before the truncation */
        /* r1 (adversary 550fbb1f A2): a second name seen on this read is reported, so the refusal stays typed */
        if(!unreadable_after && links > 1) *other_names = 1;
        if(unreadable_after || size_after != first_size) return 2;
        return 1;
    }
    /* every try was interrupted: untouched only if the size still matches */
    long links = -1;
    long long size_after = -1;
    const int unreadable_after = dng_fd_names_and_size(fd, &links, &size_after);
    if(!unreadable_after && links > 1) *other_names = 1;
    if(unreadable_after || size_after != first_size) return 2;
    return 1;
}

#if !defined(_WIN32) && !defined(__WIN32)

/* r7 (e44e3d87 A1-A4): opens an existing file for writing, openat in its folder when the path is too long. */
/* r8 (adversary 1b65e7a6 A1): never through a symbolic link (ELOOP), which would write the file it names */
#ifdef O_NOFOLLOW
#define DNG_OPEN_EXISTING_FLAGS (O_WRONLY | O_NOFOLLOW)
#else
#define DNG_OPEN_EXISTING_FLAGS O_WRONLY
#endif
static int dng_open_existing_for_write(const char * path)
{
    const int fd = open(path, DNG_OPEN_EXISTING_FLAGS);
    if(fd >= 0 || errno != ENAMETOOLONG) return fd;
    int dirfd = -1;
    const char * leaf = NULL;
    if(dng_open_dir_of(path, &dirfd, &leaf)) return -1;
    const int at_fd = openat(dirfd, leaf, DNG_OPEN_EXISTING_FLAGS);
    const int at_errno = errno;
    dng_close_dir(dirfd);
    errno = at_errno;
    return at_fd;
}
#endif

/* DNG-PUBLISH-RACE-HARDEN-1 r2 (hub ruling on the OWNER-FOOTAGE-NO-HARDLINK-1 guard): the test seam that stands in for
 * another process adding the name `new_name` to the file `existing`. The writer adds nothing itself: it only calls the
 * hook a test installed (dngSetReplaceAddNameHookForTesting, default NULL = no-op), and the test's own code adds the
 * name. */
static dngReplaceAddNameHook_t volatile dng_replace_add_name_hook = NULL;

void dngSetReplaceAddNameHookForTesting(dngReplaceAddNameHook_t hook)
{
    dng_replace_add_name_hook = hook;
}

static void dng_seam_add_name(const char * existing, const char * new_name)
{
    const dngReplaceAddNameHook_t hook = dng_replace_add_name_hook;
    if(hook) hook(existing, new_name);
}

/* DNG-PUBLISH-RACE-HARDEN-1 r1 (adversary 550fbb1f A1, 2a283ffb A1): which file the name `path` itself is (POSIX
 * st_dev and st_ino, never through a symbolic link, folder-relative when the path is longer than PATH_MAX; Windows
 * volume serial and file index, opened with no access right, so a deny-all handle does not block it). Returns 0 with
 * the identity, 1 when no such name exists, -1 when it cannot be told. */
#if defined(_WIN32) || defined(__WIN32)
static int dng_file_id_w(const char * path, BY_HANDLE_FILE_INFORMATION * info, int * missing)
{
    *missing = 0;
    wchar_t * path_w = dng_long_path_w(path, NULL);
    if(!path_w) return 1;
    const HANDLE h = CreateFileW(path_w, 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING,
                                 FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, NULL);
    const DWORD open_error = GetLastError();
    free(path_w);
    if(h == INVALID_HANDLE_VALUE)
    {
        *missing = open_error == ERROR_FILE_NOT_FOUND || open_error == ERROR_PATH_NOT_FOUND;
        return 1;
    }
    const BOOL ok = GetFileInformationByHandle(h, info);
    CloseHandle(h);
    return ok ? 0 : 1;
}
#endif

static int dng_name_identity(const char * path, unsigned long long * id_volume, unsigned long long * id_file)
{
#if defined(_WIN32) || defined(__WIN32)
    BY_HANDLE_FILE_INFORMATION info;
    int missing = 0;
    if(dng_file_id_w(path, &info, &missing)) return missing ? 1 : -1;
    *id_volume = (unsigned long long)info.dwVolumeSerialNumber;
    *id_file = (((unsigned long long)info.nFileIndexHigh << 32) | (unsigned long long)info.nFileIndexLow)
               + dng_seam_number_shift;
    return 0;
#else
    struct stat st;
    int rc = lstat(path, &st);
    if(rc != 0 && errno == ENAMETOOLONG)
    {
        int dirfd = -1;
        const char * leaf = NULL;
        if(dng_open_dir_of(path, &dirfd, &leaf)) return -1;
        rc = fstatat(dirfd, leaf, &st, AT_SYMLINK_NOFOLLOW);
        const int at_errno = errno;
        dng_close_dir(dirfd);
        errno = at_errno;
    }
    if(rc != 0) return errno == ENOENT ? 1 : -1;
    *id_volume = (unsigned long long)st.st_dev;
    *id_file = (unsigned long long)st.st_ino + dng_seam_number_shift;
    return 0;
#endif
}

/* DNG-PUBLISH-RACE-HARDEN-1 r3 (adversary b8af20ff A2): removes the name `path` of the file id_volume/id_file and shows
 * it gone. A failed removal (EIO, ...) is never taken as done: the name is asked again and the removal retried while it
 * still names that file, at most 8 tries. Returns 0 when `path` no longer names that file (removed, absent, or by now
 * another file's name, which is never removed), 1 when it still does or that cannot be told.
 * r3 (adversary 7c02dc03 A1): the name is asked BEFORE every removal, so a file another process put under the name
 * (after moving this one away) is never removed. r13 (adversary 433136df A1): the gap that stayed (a swap between that
 * check and the unlink; POSIX has no unlink-if-this-file) is closed: the name is moved onto this writer's own private
 * name first and the file is checked and removed there (dng_remove_name_by_moving_aside), and any other file is given
 * the name back. What stays is a same-user process renaming this writer's own fresh private name at that instant.
 * r7 (adversary 2c37cbc5 A3): Windows closes that gap. The name is opened with DELETE access and without delete sharing,
 * the identity is read on that handle, and the name is removed through it: while the handle is open no other process can
 * rename or delete the file, so the name removed is the name checked. r9 (HUB RULING 2026-12-04T18:14:28Z, G7): the
 * removal is FileDispositionInfoEx (class 21) with POSIX semantics first, then, on a volume without it (FAT), the older
 * FileDispositionInfo after the name was moved out of the folder by the same handle (G6, dng_rename_handle_aside_w).
 * A name another process holds open without delete sharing (a scanner, a sync client, an indexer) cannot be opened so
 * (ERROR_SHARING_VIOLATION), nor can a name still delete-pending (ERROR_ACCESS_DENIED; r10, Grok G9: both wait):
 * it is retried after a short wait that doubles (2, 4, ... 64, then 100 ms), and then left (1). Before r9 the 8 tries
 * ran back to back, all within a moment, so such a handle held for a few milliseconds failed a re-export whose final
 * already held the new frame (DNG_COMMIT_PARTIAL_LEFT).
 * r16 (adversary 9b682a88 A2 sibling): "226 ms in all, never more" counted only the waits asked for; Sleep wakes on the
 * system timer tick (often 15.6 ms), so the 7 waits took longer, and each try's own time came on top. Now the 226 ms are
 * read on the monotonic clock (dngRetryWait): a wait is cut to what is left, none starts once they are spent, and the
 * retries end within 226 ms plus one try and one late wake-up. Every wait is followed by its try, the last one too: on an
 * exact clock the eighth try starts at 226 ms, as in r9 (dng.h: the budget bounds the waiting, not the last try). */
#if defined(_WIN32) || defined(__WIN32)
static const DWORD dng_remove_retry_wait_ms[7] = { 2, 4, 8, 16, 32, 64, 100 };
#define DNG_REMOVE_RETRY_BUDGET_NS 226000000LL

/* r9 (HUB RULING 2026-12-04T18:14:28Z, G6): gives the file open as `h` (by the name path_w, with DELETE access) a new name
 * in its folder that nothing has (".dnggone-<pid>-<n>", a short leaf of its own, so a leaf at the 255-character limit
 * can still be moved: adversary bfd76849 A1), by the handle, without replacing. The older
 * FileDispositionInfo leaves a removed name in the folder ("delete pending") until the file's last handle closes, which
 * the writer's own pin keeps open; then the take-away's move onto the aside name fails. Moving the name off first frees
 * it at once; the new name goes with the last handle. 0 with *renamed_w (the caller frees it), 1 when not renamed. */
static int dng_rename_handle_aside_w(HANDLE h, const wchar_t * path_w, wchar_t ** renamed_w)
{
    static volatile LONG gone_counter = 0;
    *renamed_w = NULL;
    const wchar_t * slash = wcsrchr(path_w, L'\\');
    if(!slash) return 1;
    const size_t path_chars = (size_t)(slash - path_w) + 1; /* the folder, with its trailing backslash */
    for(int attempt = 0; attempt < 4; attempt++)
    {
        char suffix[64];
        snprintf(suffix, sizeof(suffix), ".dnggone-%lu-%ld", (unsigned long)GetCurrentProcessId(),
                 (long)InterlockedIncrement(&gone_counter));
        const size_t suffix_chars = strlen(suffix);
        wchar_t * name_w = (wchar_t*)malloc((path_chars + suffix_chars + 1) * sizeof(wchar_t));
        if(!name_w) return 1;
        memcpy(name_w, path_w, path_chars * sizeof(wchar_t));
        for(size_t i = 0; i < suffix_chars; i++) name_w[path_chars + i] = (wchar_t)(unsigned char)suffix[i];
        name_w[path_chars + suffix_chars] = L'\0';
        const size_t name_bytes = (path_chars + suffix_chars) * sizeof(wchar_t);
        FILE_RENAME_INFO * rename_info = (FILE_RENAME_INFO*)calloc(1, sizeof(FILE_RENAME_INFO) + name_bytes);
        if(!rename_info)
        {
            free(name_w);
            return 1;
        }
        rename_info->ReplaceIfExists = FALSE;
        rename_info->FileNameLength = (DWORD)name_bytes;
        memcpy(rename_info->FileName, name_w, name_bytes);
        const BOOL ok = SetFileInformationByHandle(h, FileRenameInfo, rename_info,
                                                   (DWORD)(sizeof(FILE_RENAME_INFO) + name_bytes));
        const DWORD rename_error = GetLastError();
        free(rename_info);
        if(ok)
        {
            *renamed_w = name_w;
            return 0;
        }
        free(name_w);
        if(rename_error != ERROR_ALREADY_EXISTS && rename_error != ERROR_FILE_EXISTS) return 1;
    }
    return 1;
}

/* r9 (G6): gives the file open as `h` the name to_w back, by the handle, without replacing; 0 done, 1 not */
static int dng_rename_handle_back_w(HANDLE h, const wchar_t * to_w)
{
    const size_t name_bytes = wcslen(to_w) * sizeof(wchar_t);
    FILE_RENAME_INFO * rename_info = (FILE_RENAME_INFO*)calloc(1, sizeof(FILE_RENAME_INFO) + name_bytes);
    if(!rename_info) return 1;
    rename_info->ReplaceIfExists = FALSE;
    rename_info->FileNameLength = (DWORD)name_bytes;
    memcpy(rename_info->FileName, to_w, name_bytes);
    const BOOL ok = SetFileInformationByHandle(h, FileRenameInfo, rename_info,
                                               (DWORD)(sizeof(FILE_RENAME_INFO) + name_bytes));
    free(rename_info);
    return ok ? 0 : 1;
}
#else
/* DNG-PUBLISH-RACE-HARDEN-1 r13 (adversary 433136df A1): a descriptor that pins the file under `path` now (never through
 * a symbolic link, never waiting on a FIFO; Linux O_PATH opens nothing of the file itself), so its number can be read
 * again after this writer's own rename (r5, fable B1: some file systems number a file by its directory slot). -1 when
 * none can be had. */
#if defined(O_PATH) && defined(O_NOFOLLOW)
#define DNG_PIN_FLAGS (O_PATH | O_NOFOLLOW)
#else
#define DNG_PIN_FLAGS DNG_OPEN_COMPARE_FLAGS
#endif
static int dng_pin_name(const char * path)
{
    const int fd = open(path, DNG_PIN_FLAGS);
    if(fd >= 0 || errno != ENAMETOOLONG) return fd;
    int dirfd = -1;
    const char * leaf = NULL;
    if(dng_open_dir_of(path, &dirfd, &leaf)) return -1;
    const int at_fd = openat(dirfd, leaf, DNG_PIN_FLAGS);
    dng_close_dir(dirfd);
    return at_fd;
}

/* r13 (A1): gives the file under this writer's own name `aside` the name `path` back, never replacing a file under
 * `path`: the atomic no-replace rename, or where the system has none a hard link (the private name then goes). 0 done,
 * 1 not (the file stays whole under `aside`). */
static int dng_put_name_back(const char * aside, const char * path)
{
    const int renamed = dng_replace_failure_stage == 46 ? 3 /* test seam: no atomic no-replace rename */
                                                        : dng_rename_noreplace(aside, path);
    if(renamed == 0) return 0;
    if(renamed != 3) return 1;
    int linked = link(aside, path);
    if(linked != 0 && errno == ENAMETOOLONG)
    {
        int dirfd = -1;
        const char * aside_leaf = NULL;
        if(dng_open_dir_of(aside, &dirfd, &aside_leaf)) return 1;
        const char * path_slash = strrchr(path, '/');
        const char * path_leaf = path_slash ? path_slash + 1 : path;
        if((size_t)(aside_leaf - aside) == (size_t)(path_leaf - path) && strncmp(aside, path, (size_t)(path_leaf - path)) == 0)
            linked = linkat(dirfd, aside_leaf, dirfd, path_leaf, 0);
        dng_close_dir(dirfd);
    }
    if(linked != 0) return 1;
    (void)dng_remove_partial(aside); /* the file keeps `path`; only this writer's own private name goes */
    return 0;
}

/* r13 (adversary 433136df A1): POSIX has no removal by descriptor, so a name removed by its spelling after an identity
 * check could have been given to another process's file in between (this file moved away, a new file put under the
 * name), and remove() then deleted that file. Now the name is first moved, by one atomic rename, onto a fresh name of
 * this writer's own (dngPartialFilenameFor with this pid and a new n), and the file is checked THERE: whatever the rename
 * took is under a name no other writer makes or removes, so only this file is ever removed. Any other file (or one that
 * cannot be told) is given the name `path` back, never replacing a name, and the caller asks the name again.
 * The move is the atomic no-replace rename onto an unused name (it needs no new inode, so a full inode table does not
 * stop it); where the system has none, the fresh name is first reserved O_EXCL (as dng_copy_into_existing_final's aside)
 * and the rename replaces only that empty reservation of this writer's. The pin (dng_pin_name) must be this file before
 * the move, and its number is read again after it.
 * Returns 0 removed; 1 not removed and nothing of this file left under another name (`path` did not name it when taken,
 * and was put back; or the move could not be made): ask the name again; 2 not removed, and the taken file may be left
 * under this writer's private name (the put back failed): stop, never shown gone. */
static int dng_remove_name_by_moving_aside(const char * path, unsigned long long id_volume, unsigned long long id_file)
{
    const int pin = dng_pin_name(path);
    if(pin >= 0)
    {
        unsigned long long pin_volume = 0, pin_file = 0;
        const int pin_id = dng_fd_identity(pin, &pin_volume, &pin_file);
        if(pin_id != 0 || pin_volume != id_volume || pin_file != id_file)
        {
            close(pin);
            return 1; /* another file is under the name by now (or it cannot be told): asked again, nothing moved */
        }
    }
    const size_t aside_bytes = dngPartialFilenameBytes(path);
    char * aside = (char*)malloc(aside_bytes);
    if(!aside)
    {
        if(pin >= 0) close(pin);
        return 1;
    }
    int moved = 0;
    for(int attempt = 0; attempt < 16 && !moved; attempt++)
    {
        const unsigned long n = (unsigned long)__sync_add_and_fetch(&dng_partial_counter, 1);
        if(dngPartialFilenameFor(path, (unsigned long)getpid(), n, aside, aside_bytes)) break;
        if((dng_replace_failure_stage == 45 || dng_replace_failure_stage == 46) && attempt == 0)
            dng_seam_add_name(path, path); /* test seam: another process swaps its file onto the name, before the move */
        const int renamed = dng_replace_failure_stage == 46 ? 3 /* test seam: no atomic no-replace rename */
                                                            : dng_rename_noreplace(path, aside);
        if(renamed == 0) moved = 1;
        else if(renamed == 1) continue; /* the fresh name is taken: another n */
        else if(renamed == 3)
        {
            const int reserve_fd = dng_open_partial_fd(aside, 0600);
            if(reserve_fd < 0)
            {
                if(errno == EEXIST) continue;
                break;
            }
            unsigned long long reserve_volume = 0, reserve_file = 0;
            const int have_reserve_id = dng_fd_identity(reserve_fd, &reserve_volume, &reserve_file) == 0;
            close(reserve_fd); /* r5 (opus key3 H1): an SMB server refuses a rename over a file open there */
            if(have_reserve_id && dng_name_is_file(aside, reserve_volume, reserve_file) && dng_rename_partial(path, aside) == 0)
                moved = 1;
            else
            {
                (void)dng_remove_partial(aside); /* this writer's own empty reservation */
                break;
            }
        }
        else break;
    }
    int ret = 1;
    if(moved)
    {
        if(pin >= 0) dng_refresh_identity(pin, &id_volume, &id_file);
        unsigned long long moved_volume = 0, moved_file = 0;
        const int moved_id = dng_name_identity(aside, &moved_volume, &moved_file);
        if(moved_id == 0 && moved_volume == id_volume && moved_file == id_file && dng_remove_partial(aside) == 0)
            ret = 0;
        else
            /* another process's file, one that cannot be told, or this file whose removal failed: back under `path` */
            ret = dng_put_name_back(aside, path) == 0 ? 1 : 2;
    }
    if(pin >= 0) close(pin);
    free(aside);
    return ret;
}
#endif

static int dng_remove_name_of_file(const char * path, unsigned long long id_volume, unsigned long long id_file)
{
#if defined(_WIN32) || defined(__WIN32)
    const long long retry_started = dng_retry_now_ns(NULL);
    long long retry_slept = 0;
    for(int attempt = 0; attempt < 8; attempt++)
    {
        if(dng_replace_failure_stage == 34 && attempt == 0) /* test seam: another process holds the name open, briefly */
            dng_seam_add_name(path, NULL);
        wchar_t * path_w = dng_long_path_w(path, NULL);
        if(!path_w) return 1;
        const HANDLE h = CreateFileW(path_w, DELETE | FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                                     OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, NULL);
        const DWORD open_error = GetLastError();
        if(h == INVALID_HANDLE_VALUE)
        {
            free(path_w);
            if(open_error == ERROR_FILE_NOT_FOUND || open_error == ERROR_PATH_NOT_FOUND) return 0; /* gone */
            if(open_error == ERROR_SHARING_VIOLATION || open_error == ERROR_ACCESS_DENIED)
            {
                /* r9 (G7), r10 (Grok G9): a sharing violation and an access denied (a delete-pending name answers it)
                 * both wait, and only before another try (none after the eighth). r16: within the 226 ms budget. */
                if(attempt < 7 && dngRetryWait(retry_started, &retry_slept, (long long)dng_remove_retry_wait_ms[attempt] * 1000000LL,
                                               DNG_REMOVE_RETRY_BUDGET_NS, dng_retry_now_ns, dng_retry_sleep_ns, NULL) != 0)
                    break; /* the budget is spent: left (1) */
                continue;
            }
            return 1; /* cannot tell */
        }
        unsigned long long volume = 0, file = 0;
        if(dng_handle_identity(h, &volume, &file) != 0)
        {
            CloseHandle(h);
            free(path_w);
            return 1; /* cannot tell */
        }
        if(volume != id_volume || file != id_file)
        {
            CloseHandle(h);
            free(path_w);
            return 0; /* another file's name: never this writer's to remove */
        }
        if(dng_replace_failure_stage == 32) /* test seam: another process swaps its own file onto the name right now */
            dng_seam_add_name(path, path);
        int removed = -1;
        int name_lost = 0; /* r9 (G6): the name was moved off and could not be given back */
        if(dng_replace_failure_stage != 16 && dng_replace_failure_stage != 25) /* test seam: fails without effect */
        {
            /* POSIX semantics (FileDispositionInfoEx, class 21, flags DELETE | POSIX_SEMANTICS), as DeleteFileW uses:
             * the name leaves the folder when this handle closes, even while another handle (the writer's own pin)
             * is open. */
            ULONG disposition_ex = 0x1u | 0x2u;
            /* test seam 33, 35, 36: the volume has no class 21 (FAT), so the older call is taken */
            if(dng_replace_failure_stage != 33 && dng_replace_failure_stage != 35 && dng_replace_failure_stage != 36
               && SetFileInformationByHandle(h, (FILE_INFO_BY_HANDLE_CLASS)21, &disposition_ex, sizeof(disposition_ex)))
                removed = 0;
            else
            {
                /* r9 (G6): the older FileDispositionInfo, after the name was moved off (above): the name `path` is free
                 * at once, and the moved name goes with the file's last handle. When the move cannot be made the name
                 * stays "delete pending" while any other handle is open, so it is asked again below. When the
                 * disposition then fails, the name is given back. */
                wchar_t * gone_w = NULL;
                const int moved_off = dng_replace_failure_stage != 36 /* test seam: the name cannot be moved off */
                                      && dng_rename_handle_aside_w(h, path_w, &gone_w) == 0;
                FILE_DISPOSITION_INFO disposition;
                disposition.DeleteFile = TRUE;
                if(SetFileInformationByHandle(h, FileDispositionInfo, &disposition, sizeof(disposition)))
                    removed = moved_off ? 0 : 1;
                else if(moved_off && dng_rename_handle_back_w(h, path_w) != 0) name_lost = 1;
                free(gone_w);
            }
        }
        CloseHandle(h); /* the name goes with the last handle */
        if(removed == 1)
        {
            /* r9 (adversary bfd76849 A1): the delete-pending name leaves the folder only with the file's last handle;
             * while another process holds one (with delete sharing) the name is still there, so it is not shown gone
             * and the caller reports it (DNG_COMMIT_PARTIAL_LEFT for a partial). Asked once, right after the close. */
            const DWORD left_attributes = GetFileAttributesW(path_w);
            const DWORD left_error = GetLastError();
            free(path_w);
            if(left_attributes == INVALID_FILE_ATTRIBUTES
               && (left_error == ERROR_FILE_NOT_FOUND || left_error == ERROR_PATH_NOT_FOUND))
                return 0;
            return 1;
        }
        free(path_w);
        if(removed == 0) return 0;
        if(name_lost) return 1; /* this file is under a ".gone" name it could not be shown to leave */
    }
    return 1;
#else
    for(int attempt = 0; attempt < 8; attempt++)
    {
        unsigned long long volume = 0, file = 0;
        const int id = dng_name_identity(path, &volume, &file);
        if(id == 1) return 0;  /* gone */
        if(id != 0) return 1;  /* cannot tell */
        if(volume != id_volume || file != id_file) return 0; /* another file's name: never this writer's to remove */
        if(dng_replace_failure_stage == 32) /* test seam: another process swaps its own file onto the name right now */
            dng_seam_add_name(path, path);
        int removed;
        if(dng_replace_failure_stage == 16 || dng_replace_failure_stage == 25 || dng_replace_failure_stage == 40)
        {
            removed = 1; /* test seam: every removal of a name of this file fails without effect */
            errno = EIO;
        }
        /* r13 (adversary 433136df A1): never remove(path) by its spelling after the check above: the name is moved onto
         * this writer's own private name first and the file is checked there (dng_remove_name_by_moving_aside) */
        else removed = dng_remove_name_by_moving_aside(path, id_volume, id_file);
        if(removed == 0) return 0;
        if(removed == 2) return 1; /* the taken file may be under the private name: never shown gone */
    }
    return 1;
#endif
}

/* DNG-PUBLISH-RACE-HARDEN-1 r1 (adversary 550fbb1f A1; 2a283ffb A1-A3): after a failed rewrite, takes the final's own
 * name off the written (possibly incomplete) file `id_volume`/`id_file`, which another process may have given it at
 * any time (a hard link through the aside name). The caller removes its aside name FIRST, so from then on no process
 * can add a name through it; this is asked after that, so a link made after the last count is still found. The final's
 * name is never unlinked by name (that could remove a final another writer published meanwhile): it is moved onto the
 * aside name just freed (no new name or inode is needed, so a full inode table cannot stop it) and removed there only
 * when that is still this file; another writer's final is put back with no clobber, and an unknown answer leaves the
 * moved file under the aside name, never back under the final's name. Returns 0 when the final's name is not (or no
 * longer) on this file, 1 when it is or cannot be shown not to be (the commit then never reports it removed);
 * *was_this_file is set when the final's name was found on this file.
 * r3 (adversary b8af20ff A1): while the moved file is under the aside name, a process can link that name back to the
 * final's name; the base removed the aside and answered 0 without asking again, so the commit reported the final removed
 * while its name was on the damaged file. Now the final's name is asked again after every take-away, and only an answer
 * that it is off this file (absent, or another file) ends with 0; at most 8 tries, then 1. r3 (A2): the aside's removal
 * is checked (dng_remove_name_of_file); while the aside still names this file the answer is 1. */
/* r6 (adversary 2c37cbc5 A2): how many names the pinned file `held` has (POSIX a descriptor, Windows a HANDLE), read on
 * the pin; -1 when there is no pin or it cannot be read */
static long dng_held_file_names(intptr_t held)
{
#if defined(_WIN32) || defined(__WIN32)
    BY_HANDLE_FILE_INFORMATION info;
    if(held == (intptr_t)INVALID_HANDLE_VALUE || !GetFileInformationByHandle((HANDLE)held, &info)) return -1;
    return (long)info.nNumberOfLinks;
#else
    struct stat st;
    if(held < 0 || fstat((int)held, &st) != 0) return -1;
    return (long)st.st_nlink;
#endif
}

static int dng_take_final_name_off_file(const char * dng_filename, const char * aside, unsigned long long id_volume,
                                        unsigned long long id_file, intptr_t held, int * was_this_file)
{
    /* r5 (fable B1): `held` is the caller's pin of this file (POSIX a descriptor, Windows a HANDLE; -1 = none). The number
     * is read again on it after this function's own rename, which changes it where it is made out of the directory slot
     * (FAT, exFAT): the moved file would otherwise read as another writer's final and be put back under the final's name */
    *was_this_file = 0;
    for(int attempt = 0; attempt < 8; attempt++)
    {
        unsigned long long final_volume = 0, final_file = 0;
        const int final_id = dng_name_identity(dng_filename, &final_volume, &final_file);
        if(final_id == 1) return 0;  /* no final */
        if(final_id != 0) return 1;  /* cannot tell */
        if(dng_replace_failure_stage == 30) final_file += 1; /* test seam: the final's name reports a number of its own */
        /* r6 (adversary 2c37cbc5 A2): a different number is not proof on a drive that numbers each name (sshfs, SMB
         * noserverino): the final's name can still be on this file. It is shown off only while this file has no name left
         * (its aside name was removed, checked, before this call), so no name of it can be the final's; otherwise 1 */
        if(final_volume != id_volume || final_file != id_file) return dng_held_file_names(held) == 0 ? 0 : 1;
        *was_this_file = 1;
        if(dng_replace_failure_stage == 12) return 1; /* test seam: the name cannot be taken away */
        if(dng_replace_failure_stage == 14 && attempt == 0) /* test seam: another writer publishes its final here */
            dng_seam_add_name(NULL, dng_filename);
#if defined(_WIN32) || defined(__WIN32)
        wchar_t * final_w = dng_long_path_w(dng_filename, NULL);
        wchar_t * aside_w = dng_long_path_w(aside, NULL);
        const int moved = final_w && aside_w && MoveFileExW(final_w, aside_w, 0);
        free(final_w);
        free(aside_w);
        if(moved && dng_replace_failure_stage == 29) dng_seam_number_shift = 1; /* test seam: the move renumbers it */
        if(moved && held != (intptr_t)INVALID_HANDLE_VALUE) (void)dng_handle_identity((HANDLE)held, &id_volume, &id_file);
#else
        /* r2 (adversary d7fb14c2 A2): an atomic no-replace rename only, never a replacing one: the aside name was freed,
         * so another writer may have created a file under it meanwhile, and that file is never overwritten. Where none
         * exists (or the name is taken) the final's name stays, and the commit never reports it removed. */
        const int moved = dng_rename_noreplace(dng_filename, aside) == 0;
        if(moved && dng_replace_failure_stage == 29) dng_seam_number_shift = 1; /* test seam: the move renumbers it */
        dng_refresh_identity((int)held, &id_volume, &id_file);
#endif
        if(!moved) return 1;
        unsigned long long moved_volume = 0, moved_file = 0;
        const int moved_id = dng_name_identity(aside, &moved_volume, &moved_file);
        if(moved_id == 0 && moved_volume == id_volume && moved_file == id_file)
        {
            if(dng_replace_failure_stage == 15 && attempt == 0)
                dng_seam_add_name(aside, dng_filename); /* test seam: linked back to the final's name through the aside */
            /* this file: the aside name goes, checked (r3 A2): while it still names this file, a name can be linked
             * through it, so the final is not shown off */
            if(dng_remove_name_of_file(aside, id_volume, id_file) != 0) return 1;
        }
        else if(moved_id != 0) return 1; /* r4 (fable, opus): the aside may still be this file, and then is not shown off */
        else if(dng_publish_no_clobber(aside, dng_filename, moved_volume, moved_file, -1, 0) == 0)
        {
            /* another writer's final, published in between: back under its name, which consumed the aside name (r2,
             * adversary 5d26a69f A1: never removed again, it may already be another writer's) */
            if(dng_replace_failure_stage == 14) /* test seam: another writer now creates a file under the freed aside name */
                dng_seam_add_name(NULL, aside);
        }
        /* r3 (A1): the final's name is asked again: it may have been linked back to this file through the aside */
    }
    return 1;
}

/* r7 (adversary c5d51302 A1/A2, redesigned for e44e3d87 A1-A4): publishes the finished partial (an open read-write
 * stream, flushed) over an EXISTING final in the final's own file, so the final keeps its inode and with it its owner,
 * group, mode and every ACL entry (POSIX ACLs, a Windows DACL), with no metadata call to fail.
 * 1. The final is renamed aside to a fresh name of this writer's (dngPartialFilenameFor with this pid and a new n, so
 *    no other writer can hold or remove it). From here no byte is ever written under the final's name.
 * 2. The aside is opened for writing (Windows: deny all sharing), truncated and filled with the partial's bytes.
 * 3. The aside is renamed back over the final's name (a final published meanwhile by another writer is replaced:
 *    the last writer wins, as with the base's fopen).
 * Returns 0 when the final holds every new byte; -1 when the final no longer exists (nothing was done; the caller
 * publishes the partial by rename); 1 on any other failure, and then the frame fails:
 *  - before the aside is truncated, the aside is renamed back unless a final was published meanwhile, so the old
 *    final is untouched (if even that fails, the aside keeps the old bytes under a tokened partial name);
 *  - after it is truncated, the aside is removed, so the final's name is absent (never damaged, A1/A3) and --resume
 *    exports that frame again.
 * Cleanup only ever touches this writer's own aside name (A2), and no two writers share a file, so no lock is needed
 * (A4).
 * r8 (adversary dea6e562 A2): DNG_COMMIT_FINAL_HAS_LINKS when the final's file has another name (a hard link): it is
 * never truncated or written, and goes back under the final's name as above.
 * DNG-PUBLISH-RACE-HARDEN-1 (adversary 646e6838 A1/A3):
 *  - POSIX pre-flight: a final this writer cannot open for writing (read-only, ...) fails the frame (1) and one with a
 *    second name is refused (DNG_COMMIT_FINAL_HAS_LINKS) before anything is moved, so neither ever depends on the put
 *    back; -1 when it vanished. The checks after the move stay (another process can act in between).
 *  - the put back of an untouched aside never replaces a name: where the file system has neither hard links nor an
 *    atomic no-replace rename it answers 3, and then the aside keeps the old bytes under this writer's tokened partial
 *    name (only a race after the pre-flight leads there) and this returns DNG_COMMIT_NO_ATOMIC_PUBLISH (a second name
 *    keeps priority: DNG_COMMIT_FINAL_HAS_LINKS);
 *  - a second name found after the last write: DNG_COPY_HAS_LINKS_FINAL_REMOVED (the written file is removed from the
 *    aside name, never put back under the final's name). */
static int dng_copy_into_existing_final(FILE * partial, const char * dng_filename)
{
    if(dng_replace_failure_stage == 1) return 1; /* test seam: the final cannot be taken for the replace */
    /* r8 (adversary 1b65e7a6 A1): a final that is a symbolic link names another file, which writing through it would
     * truncate under that file's own name: refused like a second hard link, before anything is moved. A link that
     * appears after this check is never opened through (O_NOFOLLOW, the reparse check below). */
    if(dng_path_is_link(dng_filename)) return DNG_COMMIT_FINAL_HAS_LINKS;
    if(fseek(partial, 0, SEEK_SET) != 0) return 1;
    const size_t aside_bytes = dngPartialFilenameBytes(dng_filename);
    char * aside = (char*)malloc(aside_bytes);
    if(!aside) return 1;
    /* r1 (adversary 2a283ffb A1-A3): which file this is, so a failed rewrite can later find the final's name on it
     * (dng_take_final_name_off_file). r2 (adversary d7fb14c2 A1): the file stays pinned (a handle held until the end of
     * this call), so its identity cannot be given to another file after this writer removes its own names: a final
     * another writer publishes meanwhile can then never match it. The identity is read on the pin.
     * r4 (class of sol B2/B3): pinned before the move, so the file that is moved, truncated, written and put back is
     * shown to be this one at each step; a file another process puts under the aside name is never any of these.
     * Without a pin or an identity nothing is moved. */
    unsigned long long file_volume = 0, file_id = 0;
    int fd = -1;
#if !defined(_WIN32) && !defined(__WIN32)
    /* DNG-PUBLISH-RACE-HARDEN-1 (adversary 646e6838 A1): the pre-flight (above). Opening for writing changes nothing in
     * the file (no O_TRUNC). Windows needs none: its put back is atomic and no-replace on every volume. r4: this is the
     * descriptor the new bytes are written through (the aside is never opened by name). */
    fd = dng_open_existing_for_write(dng_filename);
    if(fd < 0)
    {
        const int open_errno = errno;
        free(aside);
        if(open_errno == ELOOP) return DNG_COMMIT_FINAL_HAS_LINKS;
        return open_errno == ENOENT ? -1 : 1; /* nothing was moved: the final is untouched */
    }
    long probe_links = -1;
    long long probe_size = -1;
    const int probe_unreadable = dng_fd_names_and_size(fd, &probe_links, &probe_size)
                                 || dng_fd_identity(fd, &file_volume, &file_id);
    const int pin = probe_unreadable || probe_links != 1 ? -1 : dup(fd);
    if(pin < 0)
    {
        close(fd);
        free(aside);
        return !probe_unreadable && probe_links != 1 ? DNG_COMMIT_FINAL_HAS_LINKS : 1;
    }
#endif
    /* 1: move the final aside */
    int moved = 0;
    int vanished = 0;
#if defined(_WIN32) || defined(__WIN32)
    wchar_t * final_w = dng_long_path_w(dng_filename, NULL);
    wchar_t * aside_w = NULL;
    HANDLE pin = INVALID_HANDLE_VALUE;
    if(!final_w) { free(aside); return 1; }
    for(int attempt = 0; attempt < 16 && !moved && !vanished; attempt++)
    {
        const unsigned long n = (unsigned long)InterlockedIncrement(&dng_partial_counter);
        if(dngPartialFilenameFor(dng_filename, (unsigned long)_getpid(), n, aside, aside_bytes)) break;
        free(aside_w);
        aside_w = dng_long_path_w(aside, NULL);
        if(!aside_w) break;
        /* the pin: attributes only, sharing everything: the deny-all handle below does not block it, and it blocks no
         * rename or delete of this file */
        DWORD move_error = ERROR_SUCCESS;
        BY_HANDLE_FILE_INFORMATION pin_info;
        if(pin != INVALID_HANDLE_VALUE) CloseHandle(pin);
        pin = CreateFileW(final_w, FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                          OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, NULL);
        if(pin == INVALID_HANDLE_VALUE || !GetFileInformationByHandle(pin, &pin_info)) move_error = GetLastError();
        else
        {
            file_volume = (unsigned long long)pin_info.dwVolumeSerialNumber;
            file_id = ((unsigned long long)pin_info.nFileIndexHigh << 32) | (unsigned long long)pin_info.nFileIndexLow;
            if(dng_move_file_w(final_w, aside_w, 0, file_volume, file_id, NULL, &move_error) == 0)
            {
                /* read again: FAT and exFAT make the id out of the directory slot, which the rename can change */
                if(GetFileInformationByHandle(pin, &pin_info))
                {
                    file_volume = (unsigned long long)pin_info.dwVolumeSerialNumber;
                    file_id = ((unsigned long long)pin_info.nFileIndexHigh << 32)
                              | (unsigned long long)pin_info.nFileIndexLow;
                }
                moved = 1;
                break;
            }
        }
        if(move_error == ERROR_FILE_NOT_FOUND || move_error == ERROR_PATH_NOT_FOUND) vanished = 1;
        else if(move_error != ERROR_ALREADY_EXISTS && move_error != ERROR_FILE_EXISTS
                && move_error != ERROR_FILE_INVALID) /* another writer's final took the name: pinned again */
            break;
    }
    if(!moved)
    {
        if(pin != INVALID_HANDLE_VALUE) CloseHandle(pin);
        free(aside_w);
        free(final_w);
        free(aside);
        return vanished ? -1 : 1; /* nothing was moved: the final is untouched */
    }
#else
    for(int attempt = 0; attempt < 16 && !moved && !vanished; attempt++)
    {
        const unsigned long n = (unsigned long)__sync_add_and_fetch(&dng_partial_counter, 1);
        if(dngPartialFilenameFor(dng_filename, (unsigned long)getpid(), n, aside, aside_bytes)) break;
        /* adversary dea6e562 A3: the aside name is reserved exclusively (O_EXCL, as every partial is) before the final
         * is renamed over it, so a writer elsewhere with the same pid can never hold the same name: the rename then
         * only replaces this writer's own empty reservation. */
        const int reserve_fd = dng_open_partial_fd(aside, 0600);
        if(reserve_fd < 0)
        {
            if(errno == EEXIST) continue;
            break;
        }
        /* r3 (adversary 7c02dc03 A1): the reservation's identity, read on its handle */
        unsigned long long reserve_volume = 0, reserve_file = 0;
        const int have_reserve_id = dng_fd_identity(reserve_fd, &reserve_volume, &reserve_file) == 0;
        int reserve_pin = reserve_fd;
#if defined(O_PATH) && defined(O_NOFOLLOW)
        /* r5 (opus key3 H1): an SMB server refuses a rename over a file that is open there. An O_PATH descriptor pins the
         * reservation without opening it on the server, so the real one is closed before the rename, as the base did.
         * Where that cannot be had (no O_PATH, as on macOS, or a path too long) the reservation stays open as in r4. */
        if(have_reserve_id)
        {
            unsigned long long path_volume = 0, path_file = 0;
            const int path_pin = open(aside, O_PATH | O_NOFOLLOW);
            if(path_pin >= 0 && dng_fd_identity(path_pin, &path_volume, &path_file) == 0 && path_volume == reserve_volume
               && path_file == reserve_file)
            {
                close(reserve_fd);
                reserve_pin = path_pin;
            }
            else if(path_pin >= 0) close(path_pin);
        }
#endif
        /* r4 (class of sol B3): the rename replaces whatever the aside name is, so it runs only while that is this
         * writer's reservation, held open so its identity stays its own (one gap between the check and the rename stays,
         * as for an unlink) */
        int rename_errno = EBUSY;
        if(have_reserve_id && dng_name_is_file(aside, reserve_volume, reserve_file))
        {
            if(dng_rename_partial(dng_filename, aside) == 0) moved = 1;
            else rename_errno = errno;
        }
        if(!moved && have_reserve_id) /* this writer's own empty reservation, only while the name still names it */
            dng_remove_name_of_file(aside, reserve_volume, reserve_file);
        close(reserve_pin);
        if(moved) break;
        if(rename_errno == ENOENT) vanished = 1;
        else break;
    }
    if(!moved)
    {
        close(fd);
        close(pin);
        free(aside);
        return vanished ? -1 : 1; /* nothing was moved: the final is untouched */
    }
    /* r5 (fable B1): read again after the rename, as Windows does above */
    dng_refresh_identity(pin, &file_volume, &file_id);
#endif
    if(dng_replace_failure_stage == 24) /* test seam: another process takes the aside name right after the move */
        dng_seam_add_name(aside, aside);
    /* 2: write the new bytes into the aside, the final's own file */
    int aside_is_link = 0; /* r8 (adversary 1b65e7a6 A1) */
    /* r4 (class of sol B2/B3): which file an untouched aside is put back as; normally this final's own file */
    unsigned long long restore_volume = file_volume, restore_file = file_id;
    int restore = 1;
#if defined(_WIN32) || defined(__WIN32)
    aside_is_link = dng_path_is_link(aside);
    if(aside_is_link || _wsopen_s(&fd, aside_w, _O_WRONLY | _O_BINARY, _SH_DENYRW, _S_IREAD | _S_IWRITE) != 0) fd = -1;
    unsigned long long opened_volume = 0, opened_file = 0;
    if(fd >= 0
       && (dng_fd_identity(fd, &opened_volume, &opened_file) != 0 || opened_volume != file_volume
           || opened_file != file_id))
    {
        _close(fd); /* r4: another process's file under the aside name: never truncated */
        fd = -1;
    }
#else
    int restore_is_own_file = 1;
    if(!dng_name_is_file(aside, file_volume, file_id))
    {
        restore_is_own_file = 0;
        /* r4: the aside is not the file that was opened, so it is not written. When that file has no name left, another
         * writer replaced it with its own final, which was the one moved: it goes back (below). Otherwise another
         * process put its own file under the aside name, and that file is left there. */
        long pin_links = -1;
        long long pin_size = -1;
        close(fd);
        fd = -1;
        restore = dng_fd_names_and_size(pin, &pin_links, &pin_size) == 0 && pin_links == 0
                  && dng_name_identity(aside, &restore_volume, &restore_file) == 0;
        if(restore) aside_is_link = dng_path_is_link(aside);
    }
#endif
    /* r8 (adversary dea6e562 A2): a file with another name besides this aside (a hard link to the final, or the same
     * file moved aside by a writer of that other name) is never written: its bytes would appear under the other name
     * too, an interruption would leave that name damaged, and two writers would interleave their bytes in it. The file
     * is left untouched and goes back under the final's name (the untouched branch below). A count that cannot be read
     * fails the frame the same way (never truncated).
     * DNG-PUBLISH-RACE-HARDEN-1 (adversary 646e6838 A3; the r8 text said no name could be added once the file is open,
     * which is false): any process that can see the aside name can add a hard link to it at any time (POSIX link(),
     * for the same owner wherever protected_hardlinks is off; on Windows adding a name needs only FILE_WRITE_ATTRIBUTES,
     * which the _SH_DENYRW handle does not block). So the count is read on the held handle right before the
     * truncation (dng_truncate_if_sole_name), not once at the open. One gap cannot be closed: a link added between that
     * read and the truncation. The count is read again after the last write; a second name there fails the frame typed
     * (DNG_COMMIT_FINAL_HAS_LINKS) and the file is removed from the aside name, never put back under the final's name,
     * so nothing is published. The write is finished rather than stopped when a link appears, so when every write
     * succeeds the other name then holds the complete new frame, not an empty or half-written one; after a failed write
     * or truncation it holds what was written. A link added after that second read is a name for the complete new
     * frame, which then goes back under the final's name too.
     * r1 (adversary 550fbb1f A1/A2): the second read runs after a failed copy too, so a late name always gives the
     * typed refusal. r1 (adversary 2a283ffb A1-A3): after any failed rewrite the aside name is removed first and then
     * the final's own name, if any process linked it to this file (even after the last count), is taken off it
     * (dng_take_final_name_off_file), so the final is absent; the refusal is typed only when that is shown, otherwise
     * the frame fails with the generic 1 and the final's name can remain on the damaged file (a process that holds
     * another name of this file, or keeps it open without delete sharing on Windows, can always do that). While the
     * new bytes are written, a reader of such a name can see them incomplete: that is the same irreducible gap. */
    int has_other_names = aside_is_link;
    int truncate_result = 1; /* 0 truncated, 1 untouched, 2 possibly damaged */
    if(fd >= 0)
    {
        int other_names = 0;
#if !defined(_WIN32) && !defined(__WIN32)
        /* r11 (adversary 381633c0 A1): held until fd is closed, after the last write. r12 (adversary 6f85d955 A1): not
         * granted, the final is never truncated: untouched (1), it goes back under its name and the frame fails */
        if(dng_lock_for_rewrite(fd))
#endif
            truncate_result = dng_truncate_if_sole_name(fd, &other_names);
        if(other_names) has_other_names = 1;
    }
    const int truncated = truncate_result == 0;
    const int damaged = truncate_result == 2;
    int failed = !truncated;
    if(truncated)
    {
        if(dng_replace_failure_stage == 28) dng_seam_number_shift = 1; /* test seam: the rewrite changes the file number */
        if(dng_replace_failure_stage == 9) /* test seam: another process links the aside after the truncation */
        {
            const size_t alias_bytes = strlen(dng_filename) + sizeof(".seam-link");
            char * alias = (char*)malloc(alias_bytes);
            if(alias)
            {
                snprintf(alias, alias_bytes, "%s.seam-link", dng_filename);
                dng_seam_add_name(aside, alias);
                free(alias);
            }
        }
        const size_t buffer_bytes = (size_t)1 << 20;
        unsigned char * buffer = (unsigned char*)malloc(buffer_bytes);
        if(!buffer) failed = 1;
        while(!failed)
        {
            const size_t got = fread(buffer, 1, buffer_bytes, partial);
            if(got == 0)
            {
                if(ferror(partial)) failed = 1;
                break;
            }
            if(dng_replace_failure_stage == 2 /* test seam: a write into the final's file fails */
               || dng_replace_failure_stage == 9 || dng_replace_failure_stage == 11
               || dng_replace_failure_stage == 13 || dng_replace_failure_stage == 14
               || dng_replace_failure_stage == 15 || dng_replace_failure_stage == 16
               || dng_replace_failure_stage == 17 || dng_replace_failure_stage == 29 || dng_replace_failure_stage == 30
               || dng_replace_failure_stage == 33 || dng_write_all(fd, buffer, got) != 0)
                failed = 1;
        }
        free(buffer);
        /* DNG-PUBLISH-RACE-HARDEN-1 (adversary 646e6838 A3): the names again, after the last write (above); r1
         * (adversary 550fbb1f A2): after a failed copy too, so a late name is never reported as a generic failure */
        if(dng_replace_failure_stage == 8 || dng_replace_failure_stage == 12 || dng_replace_failure_stage == 30)
            dng_seam_add_name(aside, dng_filename); /* test seam: linked back */
        long links_after = -1;
        long long size_after = -1;
        const int unreadable = dng_fd_names_and_size(fd, &links_after, &size_after);
        if(dng_replace_failure_stage == 4) links_after = 2; /* test seam: a name was added during the write */
        if(unreadable || links_after != 1) failed = 1;
        if(!unreadable && links_after > 1) has_other_names = 1;
        if(dng_replace_failure_stage == 11 || dng_replace_failure_stage == 13 || dng_replace_failure_stage == 14
           || dng_replace_failure_stage == 15 || dng_replace_failure_stage == 16 || dng_replace_failure_stage == 29
           || dng_replace_failure_stage == 33)
            /* test seam: linked back after the last count */
            dng_seam_add_name(aside, dng_filename);
    }
#if defined(_WIN32) || defined(__WIN32)
    if(fd >= 0 && _close(fd) != 0) failed = 1;
#else
    if(fd >= 0 && close(fd) != 0) failed = 1;
#endif
    /* r5 (fable B1): the number is read again on the pin after the truncation and the writes, which change it where it is
     * made out of the start cluster (a FAT driver); the comparisons below would take the writer's own file for another */
#if defined(_WIN32) || defined(__WIN32)
    (void)dng_handle_identity(pin, &file_volume, &file_id);
#else
    dng_refresh_identity(pin, &file_volume, &file_id);
#endif
    /* 3: put the file back under the final's name */
    int restore_refused = 0;
    int final_name_left = 0; /* r1 (adversary 2a283ffb A3) */
    if(!failed)
    {
        if(dng_replace_failure_stage == 22) /* test seam: another process takes the aside name before the last rename */
            dng_seam_add_name(aside, aside);
#if defined(_WIN32) || defined(__WIN32)
        DWORD move_error = ERROR_SUCCESS;
        if(dng_move_file_w(aside_w, final_w, 1, file_volume, file_id, NULL, &move_error) != 0) failed = 1;
#else
        /* r4 (class of sol B2): checked before, so another process's file is not renamed over the final, and read back
         * after, so only this file under the final's name is success */
        if(!dng_name_is_file(aside, file_volume, file_id) || dng_rename_partial(aside, dng_filename) != 0) failed = 1;
        else
        {
            dng_refresh_identity(pin, &file_volume, &file_id); /* r5 (fable B1): after the rename */
            if(!dng_name_is_file(dng_filename, file_volume, file_id)) failed = 1;
        }
#endif
        /* the bytes are new: after a failure the final's name stays absent, resume redoes it. r3 (adversary 7c02dc03 A1):
         * the aside is removed only while it still names this file. r4: asked after a success too (POSIX rename does
         * nothing when both names are this file), so a success never leaves the aside as a second name */
        if(dng_remove_name_of_file(aside, file_volume, file_id) != 0) failed = 1;
    }
    else if(truncated || damaged)
    {
        /* damaged: the final's name stays absent, never damaged, resume redoes it. r3 (adversary b8af20ff A2): the
         * removal is checked: while the aside still names this file a name can be linked through it, so the final is
         * then never reported removed (the frame fails with the generic 1). */
        if(dng_replace_failure_stage == 17) /* test seam: another process moves this file away from the aside name and */
            dng_seam_add_name(aside, aside); /* puts its own file under it (existing == new_name) */
        const int aside_left = dng_remove_name_of_file(aside, file_volume, file_id) != 0;
        if(dng_replace_failure_stage == 13) /* test seam: another writer now creates a file under the freed aside name */
            dng_seam_add_name(NULL, aside);
        /* r1 (adversary 550fbb1f A1; 2a283ffb A1-A3): the aside name is gone, so no name can be added through it any
         * more; now the final's own name, if any process linked it to this file at any time, is taken off it. Asked
         * on every damaged failure, not only after a second name was counted (a link can follow the last count). */
        int final_was_this_file = 0;
        if(aside_left
           || dng_take_final_name_off_file(dng_filename, aside, file_volume, file_id, (intptr_t)pin, &final_was_this_file)
                  != 0)
            final_name_left = 1;
        if(final_was_this_file) has_other_names = 1;
    }
    else if(restore)
    {
        /* untouched: back under the final's name, unless another writer published a final meanwhile (no clobber) */
        /* 0 consumed the aside name (r2); 4 (r3, adversary b8af20ff A2): the old final is back but the aside still names
         * it; the frame fails here anyway (failed is set) and the aside is not removed again. r4: only the file moved
         * aside is put back, never another process's file under the aside name (2, nothing changed) */
#if defined(_WIN32) || defined(__WIN32)
        const int held_fd = -1;
#else
        /* r5: the pin holds this final's own file, not another writer's that was moved in its place (checked above) */
        const int held_fd = restore_is_own_file ? pin : -1;
#endif
        const int restored = dng_publish_no_clobber(aside, dng_filename, restore_volume, restore_file, held_fd, 0);
        /* DNG-PUBLISH-RACE-HARDEN-1 (adversary 646e6838 A1): no atomic no-replace publication here: the aside keeps
         * the old bytes under this writer's tokened name rather than risk replacing a final published meanwhile */
        if(restored == 3) restore_refused = 1;
    }
    if(dng_replace_failure_stage == 28 || dng_replace_failure_stage == 29)
        dng_seam_number_shift = 0; /* test seam: only this file's number changed */
#if defined(_WIN32) || defined(__WIN32)
    if(pin != INVALID_HANDLE_VALUE) CloseHandle(pin); /* r2 (adversary d7fb14c2 A1): only after the take-away */
    free(aside_w);
    free(final_w);
#else
    close(pin); /* r2 (adversary d7fb14c2 A1): only after the take-away */
#endif
    free(aside);
    /* r1 (adversary 2a283ffb A3): "removed" only when the final's name is shown off this file; otherwise the frame
     * fails with the generic 1 (the final's name may then still be on the damaged file: see the residual gap above) */
    if(failed && has_other_names && !final_name_left)
        return (truncated || damaged) ? DNG_COPY_HAS_LINKS_FINAL_REMOVED : DNG_COMMIT_FINAL_HAS_LINKS;
    if(restore_refused) return DNG_COMMIT_NO_ATOMIC_PUBLISH;
    return failed;
}

/* Close the partial file and, when write_failed is 0 and the close succeeds, publish it as dng_filename: a new final by
 * moving the partial over the name, an existing final by copying the bytes into it (r7, dng_copy_into_existing_final).
 * Returns 0 on success, non-zero on every failure (dng.h names the typed ones). The partial's name is removed only while
 * it is shown to be this writer's file; a name that another process has taken, or that cannot be told, is left (r4). */
int dngCommitPartial(FILE * dngf, char * partial_filename, const char * dng_filename, int write_failed)
{
    int ret = write_failed ? 1 : 0;
    /* r8 (adversary 1b65e7a6 A2): the partial (created read-write) stays open until it is published by name, so a
     * replace reads its bytes back through this stream: opening it again by name fails where the umask left the owner
     * no read bit. Flushed first, so a write error still fails the frame; closed (and its close checked, as the base
     * did) before a publication by name, which Windows cannot do to an open file. */
    FILE * open_partial = dngf;
    /* r3 (adversary 7c02dc03 A1/A2): which file the partial is, read on its handle while it is surely this writer's,
     * so its name is only ever removed (by the publication or the cleanup below) while it still names this file */
    unsigned long long partial_volume = 0, partial_file = 0;
    int have_partial_id = dng_replace_failure_stage != 21 /* test seam: the identity cannot be read */
        && dng_fd_identity(fileno(open_partial), &partial_volume, &partial_file) == 0;
#if !defined(_WIN32) && !defined(__WIN32)
    /* r4 (adversary 8b16bb02 A3): held open until the cleanup is done, so the file system cannot give this inode to
     * another file after the close below (NTFS file ids carry a sequence number and are not given again) */
    const int partial_pin = have_partial_id ? dup(fileno(open_partial)) : -1;
    if(partial_pin < 0) have_partial_id = 0;
#endif
    if(fflush(open_partial) != 0 || ferror(open_partial)) ret = 1;
#if !defined(_WIN32) && !defined(__WIN32)
    dng_refresh_identity(partial_pin, &partial_volume, &partial_file); /* r5 (fable B1): after the last write */
#endif
    /* r4 (sol B3, adversary 2d3ca47a A3): with no identity no name can be shown to be this file: nothing is published or
     * removed, and the outcome says that the partial is left */
    if(!have_partial_id) ret = DNG_COMMIT_PARTIAL_LEFT;
    if(ret)
    {
        fclose(open_partial);
        open_partial = NULL;
        if(dng_replace_failure_stage == 21) /* test seam: then another process takes the closed partial's name */
            dng_seam_add_name(partial_filename, partial_filename);
    }
    /* adversary dea6e562 A1: a new final is published only where no final is (dng_publish_no_clobber, F3 wide paths
     * on Windows, 4c5834af A2 long paths on POSIX). When a final appears meanwhile (another writer restored or
     * published it), it is replaced in its own file instead, so its owner, group, mode and ACL survive; when a final
     * vanishes during a replace, the partial is published as new. Bounded, and every way out fails the frame closed. */
    int done = 0;
    int linked_refusals = 0;
    int partial_consumed = 0; /* r2 (adversary 5d26a69f A1): the publication took the partial's name away */
    for(int attempt = 0; !ret && !done && attempt < 8; attempt++)
    {
        if(dng_final_exists(dng_filename))
        {
            FILE * in = open_partial ? open_partial : dng_open_partial_for_read(partial_filename);
            unsigned long long in_volume = 0, in_file = 0;
            if(in && in != open_partial
               && (dng_fd_identity(fileno(in), &in_volume, &in_file) != 0 || in_volume != partial_volume
                   || in_file != partial_file))
            {
                fclose(in); /* r4 (class of sol B2): another process's file under the partial's name: never copied */
                in = NULL;
            }
            const int copied = in ? dng_copy_into_existing_final(in, dng_filename) : 1;
            if(in && in != open_partial) fclose(in);
            if(copied == -1) continue; /* the final vanished: publish the partial as a new final */
            /* r8 (adversary dea6e562 A2): a second name can be another writer's publication in flight (POSIX publishes
             * by link, then removes the partial's name), so the refusal is asked again; a lasting hard link is refused
             * on every attempt and the frame fails with the typed code. */
            if(copied == DNG_COMMIT_FINAL_HAS_LINKS) { linked_refusals++; continue; }
            /* DNG-PUBLISH-RACE-HARDEN-1 (adversary 646e6838 A1/A3): a second name found after the final's file was
             * written (that file is already off the final's name: asking again would publish the partial as a new
             * final), and an untouched final kept aside where no atomic no-replace publication exists, both end the
             * commit with their typed code. */
            ret = copied == DNG_COPY_HAS_LINKS_FINAL_REMOVED ? DNG_COMMIT_FINAL_HAS_LINKS : copied;
            done = 1;
            break;
        }
        if(open_partial)
        {
            const int closed = fclose(open_partial);
            open_partial = NULL;
            if(closed != 0)
            {
                ret = 1;
                done = 1;
                break;
            }
        }
        if(dng_replace_failure_stage == 19) /* test seam: another process takes the closed partial's name */
            dng_seam_add_name(partial_filename, partial_filename);
        if(dng_replace_failure_stage == 23) /* test seam: another writer publishes its final first */
            dng_seam_add_name(NULL, dng_filename);
#if defined(_WIN32) || defined(__WIN32)
        const int held_fd = -1;
#else
        const int held_fd = partial_pin;
#endif
        /* r10 (Grok G8): may_tag 1: held_fd is this writer's read-write partial, so the per-writer token may be written */
        const int published = dng_publish_no_clobber(partial_filename, dng_filename, partial_volume, partial_file, held_fd,
                                                     1);
        if(dng_replace_failure_stage == 23) /* test seam: then another process takes the closed partial's name */
            dng_seam_add_name(partial_filename, partial_filename);
        if(published == 1) continue; /* a final appeared: replace it in its own file */
        /* r3 (adversary b8af20ff A2): 4 = published, but the partial's name could not be shown gone (it was asked and
         * retried there): the frame fails and that name is not removed again here. r11 (Grok G11): typed, as
         * DNG_COMMIT_PARTIAL_LEFT (the final holds the whole frame; before r11 the generic 1, and in r10 4 also meant
         * a token that could not be cut off). 5 and 6 = published, but the per-writer token could not be cut off the
         * file: 5 the final's name was then removed (DNG_COMMIT_TOKEN_FINAL_REMOVED), 6 it was not shown gone and holds
         * the frame followed by the 16 token bytes (DNG_COMMIT_TOKEN_FINAL_LEFT). No name is removed again here. */
        if(published == 0 || published == 4 || published == 5 || published == 6) partial_consumed = 1;
        /* DNG-PUBLISH-RACE-HARDEN-1 (adversary 646e6838 A1): 3 = no hard links and no atomic no-replace rename here:
         * nothing was published, never by a rename that could replace a final published meanwhile */
        ret = published == 0   ? 0
              : published == 3 ? DNG_COMMIT_NO_ATOMIC_PUBLISH
              : published == 4 ? DNG_COMMIT_PARTIAL_LEFT
              : published == 5 ? DNG_COMMIT_TOKEN_FINAL_REMOVED
              : published == 6 ? DNG_COMMIT_TOKEN_FINAL_LEFT
                               : 1;
        done = 1;
    }
    if(!done && !ret) ret = linked_refusals ? DNG_COMMIT_FINAL_HAS_LINKS : 1;
    if(open_partial) fclose(open_partial); /* a replace read every byte back through it; its close publishes nothing */
    /* r2 (adversary 5d26a69f A1): a published new final already consumed the partial's name, which is never removed
     * again (another writer may hold it by then); otherwise the partial goes */
    /* r3 (adversary 7c02dc03 A1): only while the name still names this writer's partial. r4 (sol B3): with no identity it
     * is left; (adversary 8b16bb02 A4): a frame whose partial cannot be shown gone is not reported as success */
#if !defined(_WIN32) && !defined(__WIN32)
    dng_refresh_identity(partial_pin, &partial_volume, &partial_file); /* r5 (fable B1) */
#endif
    if(!partial_consumed && have_partial_id
       && dng_remove_name_of_file(partial_filename, partial_volume, partial_file) != 0 && ret == 0)
        ret = DNG_COMMIT_PARTIAL_LEFT;
#if !defined(_WIN32) && !defined(__WIN32)
    if(partial_pin >= 0) close(partial_pin);
#endif
    free(partial_filename);
    if(ret == DNG_COMMIT_FINAL_HAS_LINKS) errno = EMLINK;
    else if(ret == DNG_COMMIT_PARTIAL_LEFT || ret == DNG_COMMIT_TOKEN_FINAL_REMOVED || ret == DNG_COMMIT_TOKEN_FINAL_LEFT)
        errno = EIO;
    else if(ret == DNG_COMMIT_NO_ATOMIC_PUBLISH) errno = DNG_NO_ATOMIC_PUBLISH_ERRNO;
    return ret;
}

static int dng_write_buffers(FILE * dngf,
                             const uint8_t * header_buf,
                             size_t header_size,
                             const uint8_t * image_buf,
                             size_t image_size)
{
    if(!dngf || !header_buf || !image_buf) return 1;

    if(fwrite(header_buf, header_size, 1, dngf) != 1)
    {
        return 1;
    }

    if(fwrite(image_buf, image_size, 1, dngf) != 1)
    {
        return 1;
    }

    return 0;
}

static dngFramePayload_t * dng_take_ready_frame_payload(dngObject_t * dng_data,
                                                        uint32_t frame_index)
{
    if(!dng_data) return NULL;
    if(!dng_data->header_buf || !dng_data->image_buf) return NULL;

    uint16_t * replacement_image = (uint16_t*)malloc(dng_data->image_capacity);
    uint8_t * payload_header = (uint8_t*)malloc(dng_data->header_size);
    if(!replacement_image || !payload_header)
    {
        if(replacement_image) free(replacement_image);
        if(payload_header) free(payload_header);
        return NULL;
    }

    dngFramePayload_t * payload = calloc(1, sizeof(dngFramePayload_t));
    if(!payload)
    {
        free(replacement_image);
        free(payload_header);
        return NULL;
    }

    payload->frame_index = frame_index;
    payload->raw_input_state = dng_data->raw_input_state;
    payload->raw_output_state = dng_data->raw_output_state;
    payload->compression_deferred = dng_data->defer_payload_compress;
    payload->compression_width = dng_data->payload_compress_width;
    payload->compression_height = dng_data->payload_compress_height;
    payload->compression_bpp = dng_data->payload_compress_bpp;
    payload->compression_input_bytes = dng_data->payload_compress_input_bytes;
    payload->header_size = dng_data->header_size;
    payload->image_size = dng_data->image_size;
    payload->image_capacity = dng_data->image_capacity;
    payload->header_buf = payload_header;
    payload->image_buf = (uint8_t*)dng_data->image_buf;

    memcpy(payload->header_buf, dng_data->header_buf, payload->header_size);
    dng_data->image_buf = replacement_image;
    dng_reset_deferred_payload_compress(dng_data);
    return payload;
}

dngFramePayload_t * buildDngFramePayload(mlvObject_t * mlv_data,
                                         dngObject_t * dng_data,
                                         uint32_t frame_index,
                                         const char *prop_filename)
{
    if(!dng_frame_request_is_valid(mlv_data, dng_data, frame_index)) return NULL;

    if(dng_get_frame(mlv_data, dng_data, frame_index, prop_filename, NULL, 0) != 0)
    {
        return NULL;
    }

    return dng_take_ready_frame_payload(dng_data, frame_index);
}

static int dng_patch_header_long_tag(uint8_t * header,
                                     size_t header_size,
                                     uint16_t tag,
                                     uint32_t value)
{
    if(!header || header_size < 10) return 1;

    uint32_t ifd_offset = 0;
    memcpy(&ifd_offset, header + 4, sizeof(ifd_offset));
    if((size_t)ifd_offset + sizeof(uint16_t) > header_size) return 1;

    uint16_t entry_count = 0;
    memcpy(&entry_count, header + ifd_offset, sizeof(entry_count));
    size_t entry_offset = (size_t)ifd_offset + sizeof(uint16_t);
    for(uint16_t i = 0; i < entry_count; i++)
    {
        if(entry_offset + sizeof(struct directory_entry) > header_size)
        {
            return 1;
        }

        struct directory_entry entry;
        memcpy(&entry, header + entry_offset, sizeof(entry));
        if(entry.tag == tag)
        {
            entry.value = value;
            memcpy(header + entry_offset, &entry, sizeof(entry));
            return 0;
        }
        entry_offset += sizeof(struct directory_entry);
    }

    return 1;
}

static int dng_prepare_payload_for_write(dngFramePayload_t * payload,
                                         exportProfileFrame_t * profile_frame)
{
    if(!payload) return 1;
    if(!payload->compression_deferred) return 0;
    if(!payload->image_buf || payload->image_capacity < payload->image_size)
    {
        return 1;
    }
    if(payload->compression_width <= 0 || payload->compression_height <= 0)
    {
        return 1;
    }
    if(payload->compression_bpp == 0)
    {
        return 1;
    }

    size_t output_size = payload->image_capacity;
    double profile_stage_start = export_profile_stage_begin(profile_frame);
    const int ret = dng_compress_image_profiled((uint16_t*)payload->image_buf,
                                                payload->image_capacity,
                                                (uint16_t*)payload->image_buf,
                                                &output_size,
                                                payload->compression_width,
                                                payload->compression_height,
                                                payload->compression_bpp,
                                                profile_frame);
    export_profile_stage_end(profile_frame,
                             EXPORT_PROFILE_DNG_COMPRESS,
                             profile_stage_start);
    export_profile_note_dng_compress_bytes(
        profile_frame,
        payload->compression_input_bytes,
        (uint64_t)output_size,
        ret == 0);
    if(ret != 0)
    {
        return 1;
    }
    if(output_size > UINT32_MAX)
    {
        return 1;
    }

    payload->image_size = output_size;
    if(dng_patch_header_long_tag(payload->header_buf,
                                 payload->header_size,
                                 tcStripByteCounts,
                                 (uint32_t)payload->image_size) != 0)
    {
        return 1;
    }
    return 0;
}

static int writeDngFramePayloadPrepared(dngFramePayload_t * payload,
                                        const char * dng_filename)
{
    if(!payload || !dng_filename) return 1;

    char * partial_filename = NULL;
    FILE * dngf = dngOpenPartial(dng_filename, &partial_filename);
    if(!dngf) return 1;

    const int ret = dng_write_buffers(dngf,
                                      payload->header_buf,
                                      payload->header_size,
                                      payload->image_buf,
                                      payload->image_size);
    return dngCommitPartial(dngf, partial_filename, dng_filename, ret);
}

static int writeDngFramePayloadProfiled(dngFramePayload_t * payload,
                                        const char * dng_filename,
                                        exportProfileFrame_t * profile_frame)
{
    if(dng_prepare_payload_for_write(payload, profile_frame) != 0) return 1;
    return writeDngFramePayloadPrepared(payload, dng_filename);
}

int writeDngFramePayload(dngFramePayload_t * payload, const char * dng_filename)
{
    return writeDngFramePayloadProfiled(payload, dng_filename, NULL);
}

void freeDngFramePayload(dngFramePayload_t * payload)
{
    if(!payload) return;
    if(payload->header_buf) free(payload->header_buf);
    if(payload->image_buf) free(payload->image_buf);
    free(payload);
}

static char * dng_strdup(const char * value)
{
    if(!value) return NULL;
    const size_t bytes = strlen(value) + 1;
    char * copy = (char*)malloc(bytes);
    if(copy) memcpy(copy, value, bytes);
    return copy;
}

static void dng_print_saved_frame_status_for_state(int raw_output_state,
                                                   uint32_t frame_index,
                                                   const char * dng_filename)
{
#ifndef STDOUT_SILENT
    if (!frame_index)
    {
        switch (raw_output_state)
        {
            case UNCOMPRESSED_RAW:
                printf("\nWriting uncompressed frames...\n");
                break;
            case COMPRESSED_RAW:
                printf("\nWriting losless frames...\n");
                break;
            case UNCOMPRESSED_ORIG:
                printf("\nPassing through original uncompressed raw...\n");
                break;
            case COMPRESSED_ORIG:
                printf("\nPassing through original lossless raw...\n");
                break;
        }
    }
    printf("Current frame '%s' (frames saved: %u)\n", dng_filename, frame_index + 1);
#else
    (void)raw_output_state;
    (void)frame_index;
    (void)dng_filename;
#endif
}

static void dng_print_saved_frame_status(const dngObject_t * dng_data,
                                         uint32_t frame_index,
                                         const char * dng_filename)
{
    dng_print_saved_frame_status_for_state(
        dng_data ? dng_data->raw_output_state : -1,
        frame_index,
        dng_filename);
}

typedef struct
{
    dngFramePayload_t * payload;
    char * dng_filename;
    exportProfileFrame_t profile_frame;
    double profile_frame_start;
} dngPayloadWriterJob_t;

struct dngPayloadWriter
{
    pthread_t * threads;
    pthread_mutex_t mutex;
    pthread_cond_t can_produce;
    pthread_cond_t can_consume;
    size_t thread_count;
    size_t threads_started;
    int stopping;
    int first_error;
    size_t queue_capacity;
    size_t queue_count;
    size_t queue_head;
    size_t queue_tail;
    size_t active_jobs;
    size_t jobs_started;
    size_t jobs_finished;
    size_t jobs_committed; /* sol r7b A5: frames written and committed under their final name */
    int debug_hold_pending;
    unsigned debug_hold_bound;
    int debug_hold_result;
    dngPayloadWriterJob_t * jobs;
};

static size_t dng_payload_writer_queue_depth_from_env(void)
{
    const char * value = getenv("MLVAPP_CDNG_EXPORT_ASYNC_WRITER_QUEUE_DEPTH");
    char * end = NULL;
    long parsed = 0;
    if(value == NULL || value[0] == '\0')
    {
        return DNG_PAYLOAD_WRITER_DEFAULT_QUEUE_DEPTH;
    }

    parsed = strtol(value, &end, 10);
    if(end == value || parsed < DNG_PAYLOAD_WRITER_DEFAULT_QUEUE_DEPTH)
    {
        return DNG_PAYLOAD_WRITER_DEFAULT_QUEUE_DEPTH;
    }
    if(parsed > DNG_PAYLOAD_WRITER_MAX_QUEUE_DEPTH)
    {
        return DNG_PAYLOAD_WRITER_MAX_QUEUE_DEPTH;
    }
    return (size_t)parsed;
}

static size_t dng_payload_writer_thread_count_from_env(void)
{
    const char * value = getenv("MLVAPP_CDNG_EXPORT_ASYNC_WRITER_THREADS");
    char * end = NULL;
    long parsed = 0;
    if(value == NULL || value[0] == '\0')
    {
        return DNG_PAYLOAD_WRITER_DEFAULT_THREAD_COUNT;
    }

    parsed = strtol(value, &end, 10);
    if(end == value || parsed < DNG_PAYLOAD_WRITER_DEFAULT_THREAD_COUNT)
    {
        return DNG_PAYLOAD_WRITER_DEFAULT_THREAD_COUNT;
    }
    if(parsed > DNG_PAYLOAD_WRITER_MAX_THREAD_COUNT)
    {
        return DNG_PAYLOAD_WRITER_MAX_THREAD_COUNT;
    }
    return (size_t)parsed;
}

/* Absolute CLOCK_REALTIME deadline bound_ms from now for pthread_cond_timedwait.
 * Returns 0 on success, non-zero when the clock cannot be read. */
static int dng_payload_writer_debug_deadline(unsigned bound_ms, struct timespec * deadline)
{
    if(clock_gettime(CLOCK_REALTIME, deadline) != 0)
    {
        return 1;
    }
    deadline->tv_sec += (time_t)(bound_ms / 1000u);
    deadline->tv_nsec += (long)(bound_ms % 1000u) * 1000000L;
    if(deadline->tv_nsec >= 1000000000L)
    {
        deadline->tv_sec += 1;
        deadline->tv_nsec -= 1000000000L;
    }
    return 0;
}

/* Caller holds writer->mutex. Parks the writer until the queue is full or finish was called.
 * A bounded wait that runs out first, while the producer is still running (stopping unset), is
 * loud: stderr plus first_error, so finish fails. Once finish has set stopping, no further frame
 * can arrive, so a queue that is not full is the producer's choice and the hold ends as STOPPED,
 * not as an error, even when the deadline also passed. The outcome is published in
 * debug_hold_result and can_produce is broadcast so dngPayloadWriterDebugWaitHoldResult wakes. */
static void dng_payload_writer_debug_hold_until_full(dngPayloadWriter_t * writer)
{
    const unsigned bound_ms = writer->debug_hold_bound;
    struct timespec deadline;
    int timed_out = dng_payload_writer_debug_deadline(bound_ms, &deadline);

    while(!timed_out && writer->debug_hold_pending
          && writer->queue_count < writer->queue_capacity && !writer->stopping)
    {
        if(pthread_cond_timedwait(&writer->can_consume, &writer->mutex, &deadline) == ETIMEDOUT)
        {
            timed_out = 1;
        }
    }

    /* Another writer thread already ended the hold and published its outcome. */
    if(!writer->debug_hold_pending)
    {
        return;
    }

    if(writer->queue_count >= writer->queue_capacity)
    {
        writer->debug_hold_result = DNG_PAYLOAD_WRITER_DEBUG_HOLD_FILLED;
    }
    else if(writer->stopping)
    {
        writer->debug_hold_result = DNG_PAYLOAD_WRITER_DEBUG_HOLD_STOPPED;
    }
    else
    {
        fprintf(stderr,
                "[dng] async writer debug hold timed out after %u ms with the queue not full\n",
                bound_ms);
        if(writer->first_error == 0)
        {
            writer->first_error = 1;
        }
        writer->debug_hold_result = DNG_PAYLOAD_WRITER_DEBUG_HOLD_TIMED_OUT;
    }
    writer->debug_hold_pending = 0;
    pthread_cond_broadcast(&writer->can_produce);
}

static void * dng_payload_writer_main(void * opaque)
{
    dngPayloadWriter_t * writer = (dngPayloadWriter_t*)opaque;

    for(;;)
    {
        dngPayloadWriterJob_t job;
        size_t active_jobs = 0;
        size_t jobs_started = 0;
        size_t jobs_finished = 0;
        memset(&job, 0, sizeof(job));

        pthread_mutex_lock(&writer->mutex);
        while(writer->queue_count == 0 && !writer->stopping)
        {
            pthread_cond_wait(&writer->can_consume, &writer->mutex);
        }
        if(writer->queue_count == 0 && writer->stopping)
        {
            pthread_mutex_unlock(&writer->mutex);
            break;
        }
        pthread_mutex_unlock(&writer->mutex);
        dng_payload_writer_debug_delay();
        pthread_mutex_lock(&writer->mutex);
        if(writer->debug_hold_pending)
        {
            dng_payload_writer_debug_hold_until_full(writer);
        }
        if(writer->queue_count == 0)
        {
            pthread_mutex_unlock(&writer->mutex);
            continue;
        }
        job = writer->jobs[writer->queue_head];
        memset(&writer->jobs[writer->queue_head], 0, sizeof(writer->jobs[writer->queue_head]));
        writer->queue_head = (writer->queue_head + 1) % writer->queue_capacity;
        writer->queue_count--;
        writer->active_jobs++;
        writer->jobs_started++;
        active_jobs = writer->active_jobs;
        jobs_started = writer->jobs_started;
        jobs_finished = writer->jobs_finished;
        pthread_cond_signal(&writer->can_produce);
        pthread_mutex_unlock(&writer->mutex);
        export_profile_note_async_writer_activity(active_jobs,
                                                  jobs_started,
                                                  jobs_finished);

        const int prepare_ret =
            dng_prepare_payload_for_write(job.payload, &job.profile_frame);
        int write_ret = 1;
        if(prepare_ret == 0)
        {
            const double write_start = export_profile_stage_begin(&job.profile_frame);
            write_ret = writeDngFramePayloadPrepared(job.payload, job.dng_filename);
            export_profile_stage_end(&job.profile_frame, EXPORT_PROFILE_DISK_WRITE, write_start);
        }
        export_profile_stage_end(&job.profile_frame, EXPORT_PROFILE_FRAME_TOTAL, job.profile_frame_start);
        export_profile_frame_finish(&job.profile_frame, write_ret == 0);

        if(write_ret == 0)
        {
            dng_print_saved_frame_status_for_state(
                job.payload ? job.payload->raw_output_state : -1,
                job.payload ? job.payload->frame_index : 0,
                job.dng_filename ? job.dng_filename : "");
        }

        freeDngFramePayload(job.payload);
        free(job.dng_filename);

        pthread_mutex_lock(&writer->mutex);
        if(write_ret != 0 && writer->first_error == 0)
        {
            writer->first_error = write_ret;
        }
        if(write_ret == 0)
        {
            writer->jobs_committed++;
        }
        if(writer->active_jobs > 0)
        {
            writer->active_jobs--;
        }
        writer->jobs_finished++;
        active_jobs = writer->active_jobs;
        jobs_started = writer->jobs_started;
        jobs_finished = writer->jobs_finished;
        pthread_cond_signal(&writer->can_produce);
        pthread_mutex_unlock(&writer->mutex);
        export_profile_note_async_writer_activity(active_jobs,
                                                  jobs_started,
                                                  jobs_finished);
    }

    return NULL;
}

dngPayloadWriter_t * createDngPayloadWriter(void)
{
    dngPayloadWriter_t * writer = (dngPayloadWriter_t*)calloc(1, sizeof(dngPayloadWriter_t));
    if(!writer) return NULL;

    writer->queue_capacity = dng_payload_writer_queue_depth_from_env();
    writer->thread_count = dng_payload_writer_thread_count_from_env();
    writer->debug_hold_bound = dng_payload_writer_debug_hold_bound_ms_from_env();
    writer->debug_hold_pending = writer->debug_hold_bound != 0u;
    writer->debug_hold_result = writer->debug_hold_pending
        ? DNG_PAYLOAD_WRITER_DEBUG_HOLD_PENDING
        : DNG_PAYLOAD_WRITER_DEBUG_HOLD_OFF;
    writer->jobs = (dngPayloadWriterJob_t*)calloc(writer->queue_capacity, sizeof(dngPayloadWriterJob_t));
    if(!writer->jobs)
    {
        free(writer);
        return NULL;
    }
    writer->threads = (pthread_t*)calloc(writer->thread_count, sizeof(pthread_t));
    if(!writer->threads)
    {
        free(writer->jobs);
        free(writer);
        return NULL;
    }

    if(pthread_mutex_init(&writer->mutex, NULL) != 0)
    {
        free(writer->threads);
        free(writer->jobs);
        free(writer);
        return NULL;
    }
    if(pthread_cond_init(&writer->can_produce, NULL) != 0)
    {
        pthread_mutex_destroy(&writer->mutex);
        free(writer->threads);
        free(writer->jobs);
        free(writer);
        return NULL;
    }
    if(pthread_cond_init(&writer->can_consume, NULL) != 0)
    {
        pthread_cond_destroy(&writer->can_produce);
        pthread_mutex_destroy(&writer->mutex);
        free(writer->threads);
        free(writer->jobs);
        free(writer);
        return NULL;
    }
    for(size_t i = 0; i < writer->thread_count; i++)
    {
        if(pthread_create(&writer->threads[i], NULL, dng_payload_writer_main, writer) != 0)
        {
            pthread_mutex_lock(&writer->mutex);
            writer->stopping = 1;
            pthread_cond_broadcast(&writer->can_consume);
            pthread_mutex_unlock(&writer->mutex);
            for(size_t j = 0; j < writer->threads_started; j++)
            {
                pthread_join(writer->threads[j], NULL);
            }
            pthread_cond_destroy(&writer->can_consume);
            pthread_cond_destroy(&writer->can_produce);
            pthread_mutex_destroy(&writer->mutex);
            free(writer->threads);
            free(writer->jobs);
            free(writer);
            return NULL;
        }
        writer->threads_started++;
    }
    export_profile_note_async_writer_threads(writer->thread_count);
    export_profile_note_async_writer_queue(writer->queue_capacity, 0);
    return writer;
}

static int enqueueDngPayloadWriterJob(dngPayloadWriter_t * writer,
                                      dngFramePayload_t * payload,
                                      const char * dng_filename,
                                      exportProfileFrame_t * profile_frame,
                                      double profile_frame_start)
{
    if(!writer || !payload || !dng_filename || !profile_frame) return 1;

    char * filename_copy = dng_strdup(dng_filename);
    if(!filename_copy) return 1;

    double wait_start = 0.0;
    int waited_for_writer = 0;
    size_t queued_after_enqueue = 0;
    size_t queue_capacity = 0;
    pthread_mutex_lock(&writer->mutex);
    while(writer->queue_count >= writer->queue_capacity && writer->first_error == 0 && !writer->stopping)
    {
        if(!waited_for_writer)
        {
            wait_start = export_profile_stage_begin(profile_frame);
            waited_for_writer = 1;
        }
        pthread_cond_wait(&writer->can_produce, &writer->mutex);
    }
    if(waited_for_writer)
    {
        export_profile_stage_end(profile_frame,
                                 EXPORT_PROFILE_WRITER_QUEUE_WAIT,
                                 wait_start);
    }
    if(writer->first_error != 0 || writer->stopping)
    {
        const int ret = writer->first_error ? writer->first_error : 1;
        pthread_mutex_unlock(&writer->mutex);
        free(filename_copy);
        return ret;
    }

    writer->jobs[writer->queue_tail].payload = payload;
    writer->jobs[writer->queue_tail].dng_filename = filename_copy;
    export_profile_stage_end(profile_frame, EXPORT_PROFILE_PRODUCER_FRAME, profile_frame_start);
    writer->jobs[writer->queue_tail].profile_frame = *profile_frame;
    writer->jobs[writer->queue_tail].profile_frame_start = profile_frame_start;
    writer->queue_tail = (writer->queue_tail + 1) % writer->queue_capacity;
    writer->queue_count++;
    queued_after_enqueue = writer->queue_count;
    queue_capacity = writer->queue_capacity;
    pthread_cond_signal(&writer->can_consume);
    if(writer->debug_hold_pending)
    {
        /* Debug hold only: wake every writer thread parked in the hold, not just one. */
        pthread_cond_broadcast(&writer->can_consume);
    }
    pthread_mutex_unlock(&writer->mutex);
    export_profile_note_async_writer_threads(writer->thread_count);
    export_profile_note_async_writer_queue(queue_capacity, queued_after_enqueue);
    export_profile_note_producer_finish(profile_frame);
    return 0;
}

static int dng_should_defer_compress_to_async_writer(const dngObject_t * dng_data)
{
    return dng_data
        && dng_data->raw_output_state == COMPRESSED_RAW
        && dng_async_writer_compress_env_enabled();
}

int dngPayloadWriterDebugWaitHoldResult(dngPayloadWriter_t * writer, unsigned wait_ms)
{
    struct timespec deadline;
    int result = DNG_PAYLOAD_WRITER_DEBUG_HOLD_OFF;
    if(!writer) return DNG_PAYLOAD_WRITER_DEBUG_HOLD_OFF;

    pthread_mutex_lock(&writer->mutex);
    if(writer->debug_hold_result == DNG_PAYLOAD_WRITER_DEBUG_HOLD_PENDING
       && dng_payload_writer_debug_deadline(wait_ms, &deadline) == 0)
    {
        while(writer->debug_hold_result == DNG_PAYLOAD_WRITER_DEBUG_HOLD_PENDING)
        {
            if(pthread_cond_timedwait(&writer->can_produce, &writer->mutex, &deadline) == ETIMEDOUT)
            {
                break;
            }
        }
    }
    result = writer->debug_hold_result;
    pthread_mutex_unlock(&writer->mutex);
    return result;
}

int finishDngPayloadWriter(dngPayloadWriter_t * writer)
{
    return finishDngPayloadWriterCounted(writer, NULL);
}

int finishDngPayloadWriterCounted(dngPayloadWriter_t * writer, size_t * committed)
{
    if(committed) *committed = 0;
    if(!writer) return 0;

    pthread_mutex_lock(&writer->mutex);
    writer->stopping = 1;
    pthread_cond_broadcast(&writer->can_consume);
    pthread_mutex_unlock(&writer->mutex);

    for(size_t i = 0; i < writer->threads_started; i++)
    {
        pthread_join(writer->threads[i], NULL);
    }

    const int ret = writer->first_error;
    if(committed) *committed = writer->jobs_committed;
    pthread_cond_destroy(&writer->can_consume);
    pthread_cond_destroy(&writer->can_produce);
    pthread_mutex_destroy(&writer->mutex);
    free(writer->threads);
    free(writer->jobs);
    free(writer);
    return ret;
}

int saveDngFrameViaAsyncPayloadWriter(dngPayloadWriter_t * writer,
                                      mlvObject_t * mlv_data,
                                      dngObject_t * dng_data,
                                      uint32_t frame_index,
                                      char * dng_filename,
                                      const char *prop_filename)
{
    if(!writer || !dng_filename
       || !dng_frame_request_is_valid(mlv_data, dng_data, frame_index)) {
        return 1;
    }

    exportProfileFrame_t profile_frame;
    double profile_frame_start = 0.0;
    double profile_stage_start = 0.0;
    dngFramePayload_t * payload = NULL;

    export_profile_frame_begin(&profile_frame, mlv_data, dng_data, frame_index);
    profile_frame_start = export_profile_stage_begin(&profile_frame);

    if(dng_get_frame(mlv_data,
                     dng_data,
                     frame_index,
                     prop_filename,
                     &profile_frame,
                     dng_should_defer_compress_to_async_writer(dng_data)) != 0)
    {
        export_profile_producer_finish(&profile_frame, profile_frame_start);
        export_profile_stage_end(&profile_frame, EXPORT_PROFILE_FRAME_TOTAL, profile_frame_start);
        export_profile_frame_finish(&profile_frame, 0);
        return 1;
    }

    profile_stage_start = export_profile_stage_begin(&profile_frame);
    payload = dng_take_ready_frame_payload(dng_data, frame_index);
    export_profile_stage_end(&profile_frame, EXPORT_PROFILE_PAYLOAD_CLONE, profile_stage_start);
    if(!payload)
    {
        export_profile_producer_finish(&profile_frame, profile_frame_start);
        export_profile_stage_end(&profile_frame, EXPORT_PROFILE_FRAME_TOTAL, profile_frame_start);
        export_profile_frame_finish(&profile_frame, 0);
        return 1;
    }

    const int enqueue_ret = enqueueDngPayloadWriterJob(writer,
                                                       payload,
                                                       dng_filename,
                                                       &profile_frame,
                                                       profile_frame_start);
    if(enqueue_ret != 0)
    {
        freeDngFramePayload(payload);
        export_profile_producer_finish(&profile_frame, profile_frame_start);
        export_profile_stage_end(&profile_frame, EXPORT_PROFILE_FRAME_TOTAL, profile_frame_start);
        export_profile_frame_finish(&profile_frame, 0);
        return 1;
    }

    return 0;
}

int saveDngFrameViaPayload(mlvObject_t * mlv_data,
                           dngObject_t * dng_data,
                           uint32_t frame_index,
                           char * dng_filename,
                           const char *prop_filename)
{
    if(!dng_filename
       || !dng_frame_request_is_valid(mlv_data, dng_data, frame_index)) {
        return 1;
    }

    exportProfileFrame_t profile_frame;
    double profile_frame_start = 0.0;
    double profile_stage_start = 0.0;
    dngFramePayload_t * payload = NULL;

    export_profile_frame_begin(&profile_frame, mlv_data, dng_data, frame_index);
    profile_frame_start = export_profile_stage_begin(&profile_frame);

    if(dng_get_frame(mlv_data, dng_data, frame_index, prop_filename, &profile_frame, 0) != 0)
    {
        export_profile_producer_finish(&profile_frame, profile_frame_start);
        export_profile_stage_end(&profile_frame, EXPORT_PROFILE_FRAME_TOTAL, profile_frame_start);
        export_profile_frame_finish(&profile_frame, 0);
        return 1;
    }

    profile_stage_start = export_profile_stage_begin(&profile_frame);
    payload = dng_take_ready_frame_payload(dng_data, frame_index);
    export_profile_stage_end(&profile_frame, EXPORT_PROFILE_PAYLOAD_CLONE, profile_stage_start);
    if(!payload)
    {
        export_profile_producer_finish(&profile_frame, profile_frame_start);
        export_profile_stage_end(&profile_frame, EXPORT_PROFILE_FRAME_TOTAL, profile_frame_start);
        export_profile_frame_finish(&profile_frame, 0);
        return 1;
    }

    profile_stage_start = export_profile_stage_begin(&profile_frame);
    const int write_ret = writeDngFramePayload(payload, dng_filename);
    export_profile_stage_end(&profile_frame, EXPORT_PROFILE_DISK_WRITE, profile_stage_start);
    export_profile_producer_finish(&profile_frame, profile_frame_start);
    export_profile_stage_end(&profile_frame, EXPORT_PROFILE_FRAME_TOTAL, profile_frame_start);
    export_profile_frame_finish(&profile_frame, write_ret == 0);
    freeDngFramePayload(payload);

    if(write_ret != 0)
    {
        return 1;
    }

    dng_print_saved_frame_status(dng_data, frame_index, dng_filename);
    return 0;
}

/* save DNG file */
int saveDngFrame(mlvObject_t * mlv_data, dngObject_t * dng_data, uint32_t frame_index, char * dng_filename, const char *prop_filename)
{
    if(!dng_filename
       || !dng_frame_request_is_valid(mlv_data, dng_data, frame_index)) return 1;
    exportProfileFrame_t profile_frame;
    double profile_frame_start = 0.0;
    double profile_stage_start = 0.0;

    export_profile_frame_begin(&profile_frame, mlv_data, dng_data, frame_index);
    profile_frame_start = export_profile_stage_begin(&profile_frame);

    char * partial_filename = NULL;
    FILE* dngf = dngOpenPartial(dng_filename, &partial_filename);
    if (!dngf)
    {
        export_profile_producer_finish(&profile_frame, profile_frame_start);
        export_profile_stage_end(&profile_frame, EXPORT_PROFILE_FRAME_TOTAL, profile_frame_start);
        export_profile_frame_finish(&profile_frame, 0);
        return 1;
    }

    /* get filled dng_data struct */
    if(dng_get_frame(mlv_data, dng_data, frame_index, prop_filename, &profile_frame, 0) != 0)
    {
        dngCommitPartial(dngf, partial_filename, dng_filename, 1);
        export_profile_producer_finish(&profile_frame, profile_frame_start);
        export_profile_stage_end(&profile_frame, EXPORT_PROFILE_FRAME_TOTAL, profile_frame_start);
        export_profile_frame_finish(&profile_frame, 0);
        return 1;
    }

    profile_stage_start = export_profile_stage_begin(&profile_frame);

    if(dng_write_buffers(dngf,
                         dng_data->header_buf,
                         dng_data->header_size,
                         (const uint8_t *)dng_data->image_buf,
                         dng_data->image_size) != 0)
    {
        dngCommitPartial(dngf, partial_filename, dng_filename, 1);
        export_profile_stage_end(&profile_frame, EXPORT_PROFILE_DISK_WRITE, profile_stage_start);
        export_profile_producer_finish(&profile_frame, profile_frame_start);
        export_profile_stage_end(&profile_frame, EXPORT_PROFILE_FRAME_TOTAL, profile_frame_start);
        export_profile_frame_finish(&profile_frame, 0);
        return 1;
    }

    if(dngCommitPartial(dngf, partial_filename, dng_filename, 0) != 0)
    {
        export_profile_stage_end(&profile_frame, EXPORT_PROFILE_DISK_WRITE, profile_stage_start);
        export_profile_producer_finish(&profile_frame, profile_frame_start);
        export_profile_stage_end(&profile_frame, EXPORT_PROFILE_FRAME_TOTAL, profile_frame_start);
        export_profile_frame_finish(&profile_frame, 0);
        return 1;
    }
    export_profile_stage_end(&profile_frame, EXPORT_PROFILE_DISK_WRITE, profile_stage_start);
    export_profile_producer_finish(&profile_frame, profile_frame_start);
    export_profile_stage_end(&profile_frame, EXPORT_PROFILE_FRAME_TOTAL, profile_frame_start);
    export_profile_frame_finish(&profile_frame, 1);
    dng_print_saved_frame_status(dng_data, frame_index, dng_filename);
    return 0;
}

/* free all buffers used for DNG creation */
void freeDngObject(dngObject_t * dng_data)
{
    if(!dng_data) return;
    export_profile_write_json();
    if(dng_data->header_buf) free(dng_data->header_buf);
    if(dng_data->image_buf) free(dng_data->image_buf);
    if(dng_data->image_buf2) free(dng_data->image_buf2);
    if(dng_data->image_buf_unpacked) free(dng_data->image_buf_unpacked);
    free(dng_data);
}
