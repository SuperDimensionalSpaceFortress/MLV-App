#ifndef MLVAPP_STAGE_TIMING_H
#define MLVAPP_STAGE_TIMING_H

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <omp.h>

/* Platform clock headers for mlv_stage_timing_now(); see the note on that
 * function for why omp_get_wtime() alone is not sufficient. */
#if defined(_WIN32)
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#    define MLV_STAGE_TIMING_DEFINED_LEAN
#  endif
#  ifndef NOMINMAX
#    define NOMINMAX
#    define MLV_STAGE_TIMING_DEFINED_NOMINMAX
#  endif
#  include <windows.h>
#  ifdef MLV_STAGE_TIMING_DEFINED_LEAN
#    undef WIN32_LEAN_AND_MEAN
#    undef MLV_STAGE_TIMING_DEFINED_LEAN
#  endif
#  ifdef MLV_STAGE_TIMING_DEFINED_NOMINMAX
#    undef NOMINMAX
#    undef MLV_STAGE_TIMING_DEFINED_NOMINMAX
#  endif
#else
#  include <time.h>
#endif

#ifdef __cplusplus
extern "C" {
#endif

#if defined(_MSC_VER)
#define MLV_STAGE_THREAD_LOCAL __declspec(thread)
#else
#define MLV_STAGE_THREAD_LOCAL __thread
#endif

enum { MLV_STAGE_TIMING_SNAPSHOT_CAPACITY = 32 };

#define MLV_STAGE_DECODE   "decode"
#define MLV_STAGE_RECON    "recon"
#define MLV_STAGE_PROCESS  "process"
#define MLV_STAGE_DISPLAY  "display"
/* EXPORT-RENDER-PIPE-TIMING-1: the rendered (ProRes) batch export's stages. llrawproc_dual_iso is the CDNG export
 * profile's llrawproc_dual_iso_ms (dng.c) by the same name, noted after every llrawproc note in video_mlv.c;
 * export_scale (scaled frame plans only) and export_pipe_write are per frame, export_pipe_drain and export_verify
 * once per clip on its last frame (src/batch/BatchRunner.cpp). Every caller notes them only while
 * mlv_stage_timing_enabled(): the note functions below write the snapshot before they check the flag. */
#define MLV_STAGE_LLRAWPROC_DUAL_ISO  "llrawproc_dual_iso"
/* EXPORT-RENDER-DUALISO-APPLIED-SIGNAL-1: whether that llrawproc run applied dual-ISO (llrpGetLastDualIsoOutcome,
 * llrawproc.h). A marker record, not a timing: ms is always 0.000. Exactly one is written right after each
 * llrawproc_dual_iso record (video_mlv.c mlv_note_llrawproc_stage_group, one write with it: mlv_stage_timing_note_group
 * below); none when the outcome is UNKNOWN. */
#define MLV_STAGE_LLRAWPROC_DUAL_ISO_APPLIED        "llrawproc_dual_iso_applied"
#define MLV_STAGE_LLRAWPROC_DUAL_ISO_NOT_APPLIED    "llrawproc_dual_iso_not_applied"
#define MLV_STAGE_LLRAWPROC_DUAL_ISO_NOT_ATTEMPTED  "llrawproc_dual_iso_not_attempted"
/* r5 (adversary 22d1a0a7 A1): the render-decode mark. One 0.000 record written right after the outcome marker, and
 * only for a llrawproc run made while the render's getMlvProcessedFrame16 entry is on this thread (video_mlv.c). A cache
 * prefetch thread never enters that entry, so its runs carry no mark: the reader binds a frame's outcome to the marked run. */
#define MLV_STAGE_LLRAWPROC_DUAL_ISO_RENDER         "llrawproc_dual_iso_render"
#define MLV_STAGE_EXPORT_SCALE        "export_scale"
#define MLV_STAGE_EXPORT_PIPE_WRITE   "export_pipe_write"
#define MLV_STAGE_EXPORT_PIPE_DRAIN   "export_pipe_drain"
#define MLV_STAGE_EXPORT_VERIFY       "export_verify"

typedef struct
{
    char stage[48];
    double elapsed_ms;
    int used;
} mlv_stage_timing_snapshot_entry_t;

typedef struct
{
    uint64_t frame_index;
    int has_frame_index;
    mlv_stage_timing_snapshot_entry_t entries[MLV_STAGE_TIMING_SNAPSHOT_CAPACITY];
} mlv_stage_timing_snapshot_t;

static MLV_STAGE_THREAD_LOCAL mlv_stage_timing_snapshot_t g_mlv_stage_timing_snapshot = {};

static inline int mlv_stage_timing_enabled(void)
{
    static int initialized = 0;
    static int enabled = 0;
    if (!initialized)
    {
        const char * env = getenv("MLVAPP_STAGE_TIMING");
        enabled = (env != NULL && env[0] != '\0' && strcmp(env, "0") != 0);
        initialized = 1;
    }
    return enabled;
}

/* Test seams on the calling thread: before a unit's one open, and before it settles its stream. Nothing unless a unit
 * defines them before it includes this header (tests/pipeline/test_dual_iso_applied_stage_log.cpp). */
#ifndef MLV_STAGE_TIMING_BEFORE_OPEN_FOR_TEST
#define MLV_STAGE_TIMING_BEFORE_OPEN_FOR_TEST() ((void)0)
#define MLV_STAGE_TIMING_BEFORE_SETTLE_FOR_TEST() ((void)0)
#endif

/* ONE HANDLE ON THE LOG PER PROCESS (CI-FLAKE-STAGE-TIMING-RECORD-INTERLEAVE-1). A record is kept whole by its stream's own
 * lock. On Windows an append is a seek to the end and then a write, under a lock each handle has for itself: with two
 * handles on the log, one handle's record can land over the other's. So the open log is one variable that the linker merges
 * across every translation unit that includes this header, NULL until a unit has opened the log. */
#if defined(_WIN32)
__declspec(selectany) FILE * g_mlv_stage_timing_log = NULL;
#else
__attribute__((weak)) FILE * g_mlv_stage_timing_log = NULL;
#endif

/* Puts `stream` into an empty slot, in one step, and returns what the slot then holds. A NULL `stream` only reads it. */
static inline FILE * mlv_stage_timing_fill_slot(FILE ** slot, FILE * stream)
{
#if defined(_MSC_VER)
    FILE * held = (FILE *)InterlockedCompareExchangePointer((PVOID volatile *)slot, stream, NULL);
    return held ? held : stream;
#else
    FILE * held = NULL;
    return __atomic_compare_exchange_n(slot, &held, stream, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE) ? stream : held;
#endif
}

/* The log (MLVAPP_STAGE_TIMING_FILE), or stderr when no file is named or it does not open. ONE STREAM PER UNIT: a unit
 * settles its stream once (`settled`, a static of a static inline function, is one per unit), and a call that finds it
 * settled opens nothing. So a unit's records never go to two streams, and a failed open leaves the log to the other units. */
static inline FILE * mlv_stage_timing_stream(void)
{
    static FILE * settled = NULL;
    FILE * stream = mlv_stage_timing_fill_slot(&settled, NULL);
    if (stream) return stream;

    stream = mlv_stage_timing_fill_slot(&g_mlv_stage_timing_log, NULL);
    if (!stream)
    {
        MLV_STAGE_TIMING_BEFORE_OPEN_FOR_TEST();
        const char * path = getenv("MLVAPP_STAGE_TIMING_FILE");
        FILE * opened = (path && path[0] != '\0') ? fopen(path, "a") : NULL;
        stream = mlv_stage_timing_fill_slot(&g_mlv_stage_timing_log, opened);
        if (opened && opened != stream) fclose(opened);   /* another thread's handle is the log; this one is unused */
    }
    MLV_STAGE_TIMING_BEFORE_SETTLE_FOR_TEST();
    return mlv_stage_timing_fill_slot(&settled, stream ? stream : stderr);
}

/* HIGH-RESOLUTION MONOTONIC CLOCK.
 *
 * This used to be a bare `omp_get_wtime()`. On the MinGW toolchain this project
 * builds with, `omp_get_wtick()` reports EXACTLY 1.000 ms, so every span shorter
 * than a millisecond measured through it printed `ms=0.000`. Measured 2026-09-02
 * across three Bachelor artifact sets and two build SHAs: 27,081 stage-timing
 * values, ZERO of them non-integer. The emit path is `%.3f` with no rounding, so
 * those integers were the CLOCK, not the code being fast.
 *
 * The consequence was not a rounding nuisance. A stage that truly costs 0.4 ms
 * has a MEDIAN of 0 under 1 ms quantization while its MEAN stays near 0.4, and
 * this board attributed frame time by summing MEDIANS -- so real cost was
 * silently reclassified as "unattributed". Sum of medians 2.000 ms versus sum of
 * means 8.816 ms on the same leg: a 4.4x gap that was an artifact of the clock.
 *
 * QueryPerformanceCounter measures 0.0001 ms steps on the same box (10,000x
 * finer) and reads a deliberately sub-millisecond span as 0.2856 ms. The
 * contract is unchanged -- monotonic seconds from an arbitrary epoch, exactly as
 * omp_get_wtime() -- and omp_get_wtime() remains the fallback on every path that
 * can fail, so a platform without QPC keeps the old behaviour rather than none. */
static inline double mlv_stage_timing_now(void)
{
#if defined(_WIN32)
    static LARGE_INTEGER mlv_stage_timing_qpc_freq;
    static int mlv_stage_timing_qpc_ready = 0;
    LARGE_INTEGER counter;

    if (!mlv_stage_timing_qpc_ready)
    {
        if (!QueryPerformanceFrequency(&mlv_stage_timing_qpc_freq)
         || mlv_stage_timing_qpc_freq.QuadPart <= 0)
        {
            return omp_get_wtime();
        }
        mlv_stage_timing_qpc_ready = 1;
    }

    if (!QueryPerformanceCounter(&counter))
    {
        return omp_get_wtime();
    }

    return (double)counter.QuadPart / (double)mlv_stage_timing_qpc_freq.QuadPart;
#elif defined(CLOCK_MONOTONIC)
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) == 0)
    {
        return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
    }
    return omp_get_wtime();
#else
    return omp_get_wtime();
#endif
}

/* CPU-AMAZE-FULL-RES-OVERLAP-1: one read of the clock above in two forms. `seconds` is what mlv_stage_timing_now() gives
 * for that read. `ticks` is the counter itself, `ticks_per_second` of them a second, so a difference of two samples is
 * exact however long the machine has been up. ticks_per_second is 0 when the counter could not be read and
 * omp_get_wtime() answered: then there are only seconds. */
typedef struct
{
    double seconds;
    int64_t ticks;
    int64_t ticks_per_second;
} mlv_stage_timing_sample_t;

static inline mlv_stage_timing_sample_t mlv_stage_timing_sample_of_counter(int64_t counter, int64_t per_second)
{
    mlv_stage_timing_sample_t sample;
    sample.seconds = (double)counter / (double)per_second;
    sample.ticks = counter;
    sample.ticks_per_second = per_second;
    return sample;
}

static inline mlv_stage_timing_sample_t mlv_stage_timing_sample_of_timespec(int64_t sec, int64_t nsec)
{
    mlv_stage_timing_sample_t sample;
    sample.seconds = (double)sec + (double)nsec * 1e-9;
    sample.ticks = sec * 1000000000 + nsec;
    sample.ticks_per_second = 1000000000;
    return sample;
}

static inline mlv_stage_timing_sample_t mlv_stage_timing_sample(void)
{
    mlv_stage_timing_sample_t fallback;
#if defined(_WIN32)
    LARGE_INTEGER frequency;   /* fixed at boot; reading it is not a clock read */
    LARGE_INTEGER counter;
    if (QueryPerformanceFrequency(&frequency) && frequency.QuadPart > 0 && QueryPerformanceCounter(&counter))
    {
        return mlv_stage_timing_sample_of_counter(counter.QuadPart, frequency.QuadPart);
    }
#elif defined(CLOCK_MONOTONIC)
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) == 0)
    {
        return mlv_stage_timing_sample_of_timespec((int64_t)ts.tv_sec, (int64_t)ts.tv_nsec);
    }
#endif
    fallback.seconds = omp_get_wtime();
    fallback.ticks = 0;
    fallback.ticks_per_second = 0;
    return fallback;
}

static inline uint64_t mlv_stage_timing_now_ns(void)
{
    return (uint64_t)(mlv_stage_timing_now() * 1000000000.0);
}

static inline void mlv_stage_timing_reset_snapshot(void)
{
    memset(&g_mlv_stage_timing_snapshot, 0, sizeof(g_mlv_stage_timing_snapshot));
}

static inline void mlv_stage_timing_note_snapshot(const char * stage, uint64_t frameIndex, double elapsed_ms)
{
    if (!stage || !stage[0])
    {
        return;
    }

    g_mlv_stage_timing_snapshot.frame_index = frameIndex;
    g_mlv_stage_timing_snapshot.has_frame_index = 1;

    for (int index = 0; index < MLV_STAGE_TIMING_SNAPSHOT_CAPACITY; ++index)
    {
        mlv_stage_timing_snapshot_entry_t * entry = &g_mlv_stage_timing_snapshot.entries[index];
        if (entry->used && strcmp(entry->stage, stage) == 0)
        {
            entry->elapsed_ms = elapsed_ms;
            return;
        }
        if (!entry->used)
        {
            strncpy(entry->stage, stage, sizeof(entry->stage) - 1);
            entry->stage[sizeof(entry->stage) - 1] = '\0';
            entry->elapsed_ms = elapsed_ms;
            entry->used = 1;
            return;
        }
    }
}

static inline const mlv_stage_timing_snapshot_t * mlv_stage_timing_get_snapshot(void)
{
    return &g_mlv_stage_timing_snapshot;
}

static inline void mlv_stage_timing_note(const char * stage, uint64_t frameIndex, double startTime)
{
    const double elapsed_ms = (mlv_stage_timing_now() - startTime) * 1000.0;
    mlv_stage_timing_note_snapshot(stage, frameIndex, elapsed_ms);
    if (!mlv_stage_timing_enabled()) return;
    FILE * stream = mlv_stage_timing_stream();
    fprintf(stream, "[mlv-stage-timing] frame=%llu stage=%s ms=%.3f\n",
            (unsigned long long)frameIndex, stage, elapsed_ms);
    fflush(stream);
}

static inline void mlv_stage_timing_note_elapsed(const char * stage, uint64_t frameIndex, double elapsed_ms)
{
    mlv_stage_timing_note_snapshot(stage, frameIndex, elapsed_ms);
    if (!mlv_stage_timing_enabled()) return;
    FILE * stream = mlv_stage_timing_stream();
    fprintf(stream, "[mlv-stage-timing] frame=%llu stage=%s ms=%.3f\n",
            (unsigned long long)frameIndex, stage, elapsed_ms);
    fflush(stream);
}

/* EXPORT-RENDER-DUALISO-APPLIED-SIGNAL-1 r12 (adversary b6751c6b A1): records that the reader reads by their
 * ADJACENCY (video_mlv.c: one llrawproc run's llrawproc, llrawproc_dual_iso, outcome marker and render mark) are written
 * as ONE unit. Each record is formatted into a local buffer, and the buffer goes to the stream in a single fwrite,
 * which the C runtime runs under the stream's own lock. A record another thread writes to that stream therefore lands
 * before or after the group, never inside it. No lock is held across any work but that one write. The record text is
 * the note functions' text above (a stage name is at most 47 characters, the snapshot's limit), so the reader sees the
 * same lines in the same order. Snapshots are written as each note writes them, before the enabled check. */
enum { MLV_STAGE_TIMING_GROUP_CAPACITY = 4, MLV_STAGE_TIMING_GROUP_RECORD_BYTES = 512 };

typedef struct
{
    const char * stage;
    double elapsed_ms;
} mlv_stage_timing_record_t;

static inline void mlv_stage_timing_note_group(uint64_t frameIndex, const mlv_stage_timing_record_t * records, int count)
{
    if (!records || count <= 0) return;
    if (count > MLV_STAGE_TIMING_GROUP_CAPACITY) count = MLV_STAGE_TIMING_GROUP_CAPACITY;
    for (int index = 0; index < count; ++index)
    {
        mlv_stage_timing_note_snapshot(records[index].stage, frameIndex, records[index].elapsed_ms);
    }
    if (!mlv_stage_timing_enabled()) return;
    /* 512 bytes per record holds the longest one (418): 37 fixed characters, 20 frame digits, 47 stage characters and
     * %.3f of the largest double (a sign, 309 integer digits, a point and 3 decimals). */
    char text[MLV_STAGE_TIMING_GROUP_CAPACITY * MLV_STAGE_TIMING_GROUP_RECORD_BYTES];
    size_t used = 0;
    for (int index = 0; index < count; ++index)
    {
        if (!records[index].stage || !records[index].stage[0]) continue;
        const int length = snprintf(text + used, sizeof(text) - used, "[mlv-stage-timing] frame=%llu stage=%.47s ms=%.3f\n",
                                    (unsigned long long)frameIndex, records[index].stage, records[index].elapsed_ms);
        if (length < 0 || (size_t)length >= sizeof(text) - used) break;   /* unreachable by the bound above */
        used += (size_t)length;
    }
    if (used == 0) return;
    FILE * stream = mlv_stage_timing_stream();
    fwrite(text, 1, used, stream);
    fflush(stream);
}

#ifdef __cplusplus
}
#endif

#endif
