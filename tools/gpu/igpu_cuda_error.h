/* igpu_cuda_error.h - C ABI for the last CUDA error a backend DLL saw
 * (GPU-FIELD-TELEMETRY-1).
 *
 * Both CUDA backend DLLs keep ONE DLL-global slot holding the most recent
 * non-success cudaError_t any of their failure branches observed (CK / CKN /
 * check_cuda and the explicit map/copy/unmap rc checks). The slot is written
 * only on failure, under a mutex; the success path is unchanged. The app's
 * field telemetry reads it after a backend call returns rc != 0, so a sticky
 * fault (700 / 702 / 719) lands in the local log with the call site that saw it.
 *
 * Both functions are OPTIONAL exports: older DLLs omit them, and callers must
 * resolve them with GetProcAddress and treat a missing symbol as "no CUDA code".
 * Each returns 0 and copies the slot (code 0 = no error seen yet), or -1 for a
 * NULL out pointer.
 */
#ifndef IGPU_CUDA_ERROR_H
#define IGPU_CUDA_ERROR_H

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    int code;                 /* cudaError_t value; 0 = none */
    char name[48];            /* cudaGetErrorName(code), NUL-terminated */
    char site[96];            /* failing call / site text, truncated, NUL-terminated */
    double utc_ms;            /* wall clock when noted, Unix epoch ms */
    unsigned long long count; /* failures noted since the DLL loaded */
} igpu_cuda_error_t;

int igpu_recon_last_cuda_error(igpu_cuda_error_t * out);
int igpu_amaze_debayer_last_cuda_error(igpu_cuda_error_t * out);

/* r4: the recon DLL also queues each note on one of two channels, picked by its
 * site: "preupload:" sites (igpu_recon_preupload_frame and its helpers, which
 * run on the async H2D caller's thread and can overlap a render call) go to
 * PREUPLOAD, every other site to RENDER. igpu_recon_take_cuda_error hands out
 * the oldest note of a channel not yet taken, exactly once (code 0 = none
 * pending); count is the note's sequence number. Optional export, like the
 * reader above. Returns 0, or -1 for a NULL out pointer or an unknown channel. */
#define IGPU_CUDA_ERROR_CHANNEL_RENDER 0
#define IGPU_CUDA_ERROR_CHANNEL_PREUPLOAD 1
int igpu_recon_take_cuda_error(int channel, igpu_cuda_error_t * out);

/* r5: notes a channel holds before it drops its oldest. */
#define IGPU_CUDA_ERROR_PENDING_MAX 8

/* r5, optional exports. igpu_recon_drain_cuda_errors copies EVERY note pending
 * on `channel`, oldest first, into out[0..n) and empties the channel in one
 * step; capacity must be at least IGPU_CUDA_ERROR_PENDING_MAX. *dropped
 * (optional) receives the notes the channel dropped since the previous drain.
 * Returns n (0 = none pending), or -1 for a bad argument.
 * igpu_recon_cuda_error_pending_word returns the address of the channel's
 * pending-note count (stable while the DLL is loaded; NULL for an unknown
 * channel). A caller reads it with one relaxed atomic load to skip the drain,
 * and its lock, when the channel is empty. */
int igpu_recon_drain_cuda_errors(int channel, igpu_cuda_error_t * out, int capacity,
                                 unsigned long long * dropped);
const volatile long * igpu_recon_cuda_error_pending_word(int channel);

/* PLAYBACK-BACKEND-STARTUP-LOSS-CLIP-KEY-1 r7, optional export: the address of
 * the DLL's note sequence word, the count of the newest note queued on either
 * channel (igpu_cuda_error_t.count of that note; 0 = none yet). Stable while
 * the DLL is loaded; it takes no lock. A caller reads it with one atomic load,
 * so a probe can mark where its own notes start without a call into the DLL
 * (igpu_recon_last_cuda_error takes the error slot's mutex). */
const volatile unsigned long long * igpu_recon_cuda_error_sequence_word(void);

/* r6, optional exports: the same two over the AMaZE DLL's own slot (the same
 * igpu_cuda_error_slot.h). Every AMaZE site is a render-channel site. */
int igpu_amaze_debayer_drain_cuda_errors(int channel, igpu_cuda_error_t * out, int capacity,
                                         unsigned long long * dropped);
const volatile long * igpu_amaze_debayer_cuda_error_pending_word(int channel);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* IGPU_CUDA_ERROR_H */
