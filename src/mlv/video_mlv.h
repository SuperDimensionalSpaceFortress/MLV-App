#ifndef _video_mlv_
#define _video_mlv_

#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#include "raw.h"
#include "mlv.h"
#include "../processing/raw_processing.h"

/* mlvObject_t */
#include "mlv_object.h"

/* Usefull macros */
#include "macros.h"

/* All functions in one */
mlvObject_t * initMlvObjectWithClip(char * mlvPath, int preview, int * err, char * error_message);
mlvObject_t * initMlvObjectWithMcrawClip(char * mlvPath, int preview, int * err, char * error_message);
/* Open a folder of CinemaDNG frames as a clip (per-frame .dng source). */
mlvObject_t * initMlvObjectWithDngFolder(char * dirPath, int preview, int * err, char * error_message);

/* Initialises an MLV object. That's all you need to know */
mlvObject_t * initMlvObject();

/* Prints everything you'll ever need to know */
void printMlvInfo(mlvObject_t * video);

/* Reads an MLV file in to a video object(mlvObject_t struct)
 * only puts frame indexes and metadata in to the mlvObject_t, 
 * no debayering or processing */
int openMlvClip(mlvObject_t * video, char * mlvPath, int open_mode, char * error_message);
int openMcrawClip(mlvObject_t * video, char * mcrawPath, int open_mode, char * error_message);
int openDngFolderClip(mlvObject_t * video, char * dirPath, int open_mode, char * error_message);

/* LOOK-ASSIST-DYNAMIC-1 (r8): Per-frame dynamic exposure & white balance
 * recovered from a CinemaDNG sequence's BaselineExposure / AsShotNeutral tags
 * so reopened Dynamic CinemaDNG folders preserve per-frame grades across
 * playback, rendering, and CinemaDNG re-export. */
typedef struct
{
    int      valid;
    int      has_as_shot_neutral;
    int32_t  as_shot_neutral[6];  /* exact DNG rational pairs [rN,rD, gN,gD, bN,bD] */
    uint32_t wb_gains[3];         /* scaled by 1024, same convention as WBAL.wbgain_{r,g,b} */
    int      wb_controls_fitted;  /* 1 iff wb_temperature/wb_tint were fitted/resolved */
    int      wb_temperature;      /* Kelvin [2000..10000] fitted from AsShotNeutral */
    int      wb_tint;             /* receipt tint [-100..100] fitted from AsShotNeutral */
    int      frame0_wb_temperature; /* cached frame-0 Kelvin when wb_controls_fitted == 1 */
    int      frame0_wb_tint;        /* cached frame-0 tint when wb_controls_fitted == 1 */
    int      has_baseline_exposure;
    int32_t  exposure_bias[2];    /* signed rational EV, same convention as RAWI.raw_info.exposure_bias */
    double   exposure_stops;      /* (double)exposure_bias[0] / (double)exposure_bias[1] */
    int      wb_differs_from_frame0; /* 1 iff AsShotNeutral differs from frame 0 */
    int      differs_from_frame0; /* 1 iff BaselineExposure or AsShotNeutral differs from frame 0 */
} mlv_dng_frame_grade_t;

/* Query frameIndex's validated per-frame BaselineExposure and AsShotNeutral
 * from an opened CinemaDNG sequence. Read-only on video pixels/headers (thread-safe).
 * fitWbMode:
 *   0 = raw tags only (skip WB fit completely; used by DNG re-export)
 *   1 = fit WB controls whenever the frame's effective neutral differs from frame 0
 *       (including when frame 0 has AsShotNeutral and a later frame omits it,
 *       yielding effective unity neutral {1.0, 1.0, 1.0}); caches results per frame
 *       without eviction so seek/loop/lookahead never repeat fits
 *   2 = always populate wb_temperature/wb_tint (using cached per-frame/frame-0 fit)
 * Returns 1 and populates *out on success; 0 otherwise. */
int getMlvDngFrameGradeEx(const mlvObject_t * video,
                          uint64_t frameIndex,
                          int fitWbMode,
                          mlv_dng_frame_grade_t * out);

/* Convenience wrapper calling getMlvDngFrameGradeEx(video, frameIndex, 2, out). */
int getMlvDngFrameGrade(const mlvObject_t * video,
                        uint64_t frameIndex,
                        mlv_dng_frame_grade_t * out);

/* Read-only cache statistics for the per-sequence DNG AsShotNeutral WB fit cache. */
void getMlvDngWbFitCacheStats(const mlvObject_t * video,
                              uint64_t * hits,
                              uint64_t * misses);

/* Return the immutable open-time AsShotNeutral WB fit (Kelvin [2000..10000],
 * receipt tint [-100..100]) for an opened CinemaDNG sequence, matching the
 * exact anchor used by per-frame dynamic WB deltas without 1/1024 WBAL truncation.
 * Returns 1 on success, 0 if not an opened CinemaDNG sequence or fit failed. */
int getMlvDngOpenTimeWbAnchor(const mlvObject_t * video,
                              int * outTemp,
                              int * outTint);

/* Shared exposure clamping for reopened CinemaDNG BaselineExposure across CPU
 * render (video_mlv.c) and GPU preview (MainWindow.cpp). Clamps dngBaselineEv
 * in double before narrowing so extreme DNG rationals cannot overflow int, and
 * uses the exact same slider-unit domain [-400..400] <-> [-2.8..+5.2] stops. */
int mlvDngClampBaselineExposureSliderUnits(int baseSliderUnits, double dngBaselineEv);
double mlvDngApplyBaselineExposureStops(double baseExposureStops, double dngBaselineEv);

/* Overflow-resilient per-frame CinemaDNG tag decoders (r10):
 * - mlvDngCombineBaselineExposure combines BaselineExposure + BaselineExposureOffset
 *   in double and falls back to a bounded 1e-6 signed rational when exact rational
 *   addition overflows INT32_MAX (e.g. 1/50000 + 1/50001).
 * - mlvDngDecodeAsShotNeutral validates positive finite AsShotNeutral rationals
 *   independently of legacy 1/1024 gain quantization (e.g. 1/2048). */
int mlvDngCombineBaselineExposure(const int32_t baseline[2],
                                  const int32_t offset[2],
                                  double * outStops,
                                  int32_t outBias[2]);
int mlvDngDecodeAsShotNeutral(const int32_t neutralRational[6],
                              double outNeutral[3],
                              uint32_t outWbGains[3]);

/* Validate hostile frame metadata before allocating/reading compressed or
 * packed RAW bytes. Exposed for sizing regression tests. */
int mlvRawFrameInputCapacity(int width, int height, int bitdepth,
                             uint32_t encoded_size,
                             size_t * packed_size,
                             size_t * allocation_size);

/* The linearisation LUT is indexed by a full 16-bit sample, so it is always
 * allocated at this entry count and a CURV block may never claim more. */
#define MLV_LINEARISE_LUT_ENTRIES 65536u

/* Bound the file-controlled CURV payload to that allocation before any read.
 * Returns 0 for a block that is short, empty, oversized, or whose payload is
 * not a whole number of uint16 samples. Exposed for sizing regression tests. */
int mlvCurvLutEntryCount(uint32_t block_size, uint32_t * lut_entries);

/* Fixed prefix of the bayer JPEG2000 VIDF payload: layout version plus an
 * offset/size pair per quarter-resolution channel. */
#define MLV_JPEG2K_BAYER_HEADER_BYTES 36u

/* Validate the file-controlled JPEG2000 bayer channel table against the frame
 * bytes actually read and against the RAWI geometry, before any pointer
 * arithmetic or decode. Returns the quarter-frame dimensions every channel must
 * decode to. Exposed for sizing regression tests. */
int mlvJpeg2kBayerLayoutIsValid(size_t frame_size, int width, int height,
                                const uint32_t * offsets,
                                const uint32_t * sizes,
                                uint32_t * quarter_width,
                                uint32_t * quarter_height);

/* Validate CinemaDNG folder metadata before it is narrowed into RAWI's
 * uint16 geometry or used by legacy int-indexed processing paths. */
int mlvDngSequenceGeometryIsRepresentable(uint32_t width, uint32_t height,
                                          uint32_t bits_per_sample,
                                          size_t * pixel_count);

/* The current shared debayer pipeline consumes RGGB samples only. */
int mlvDngCfaPatternIsSupported(uint32_t cfa_pattern);

/* Convert three positive AsShotNeutral rationals into bounded MLV WB gains. */
int mlvDngAsShotNeutralToWbGains(const int32_t neutral[6], uint32_t gains[3]);

/* Convert DNG DefaultScale X/Y rationals to the exact small-integer sampling
 * ratio consumed by RAWC/getMlvAspectRatio(). */
int mlvDngDefaultScaleToSampling(const int32_t scale[4],
                                 uint32_t * sampling_x,
                                 uint32_t * sampling_y);

/* Return non-zero only for exact RAWC aspect ratios representable by the
 * application's horizontal/vertical stretch controls in every output path. */
int mlvDngAspectRatioIsSupported(uint32_t sampling_x, uint32_t sampling_y);

/* Add BaselineExposure and BaselineExposureOffset without signed overflow,
 * normalize the result, and retain an exact signed rational for re-export. */
int mlvDngBaselineExposureToBias(const int32_t baseline[2],
                                 const int32_t offset[2],
                                 int32_t bias[2]);

/* return error codes of and open modes of openMlvClip() */
enum mlv_err { MLV_ERR_NONE, MLV_ERR_OPEN, MLV_ERR_IO, MLV_ERR_CORRUPTED, MLV_ERR_INVALID };
enum open_mode { MLV_OPEN_FULL, MLV_OPEN_MAPP, MLV_OPEN_PREVIEW, MLV_OPEN_SCAN };

/* Functions for saving cut or averaged MLV */
int saveMlvHeaders(mlvObject_t * video, FILE * output_mlv, int export_audio, int export_mode, uint32_t frame_start, uint32_t frame_end, const char * version, char * error_message);
int saveMlvAVFrame(mlvObject_t * video, FILE * output_mlv, int export_audio, int export_mode, uint32_t frame_start, uint32_t frame_end, uint32_t frame_index, uint64_t * avg_buf, char * error_message);
enum export_mode { MLV_FAST_PASS, MLV_LJ92, MLV_DECOMPRESS, MLV_AVERAGED_FRAME, MLV_DF_INT, MLV_JP2K_LOW, MLV_JP2K_MED, MLV_JP2K_HIGH, MLV_JP2K_VERYHIGH, MLV_JP2K_VISULOSSLESS };
/* from darkframe.c */
extern int df_init(mlvObject_t * video);

/* Frees all memory and closes file.
 *
 * Lifetime contract: the caller must stop and join foreground render/UI/API
 * users before calling this function.  freeMlvObject fences the asynchronous
 * workers owned by the object (including cache workers and admitted cache
 * topology operations); cache lifecycle admission is not a general external
 * reference count for arbitrary concurrent render calls. */
void freeMlvObject(mlvObject_t * video);

/* To enable and disable caching */
void disableMlvCaching(mlvObject_t * video);
void enableMlvCaching(mlvObject_t * video);
/* Reset cache, to recache all frames, clears simgle frame cache too */
void resetMlvCache(mlvObject_t * video);
void invalidateMlvProcessedPreviewCache(mlvObject_t * video);
/* Invalidates processed8 slots and barriers publication by the asynchronous
 * prefetch worker. Foreground render lifecycle serialization remains the
 * caller's responsibility, as it was for invalidateMlvProcessedPreviewCache. */
void mlvInvalidateProcessed8PrefetchCache(mlvObject_t * video);
void mlvCancelPreviewPrefetch(mlvObject_t * video);
/* For setting how much can be cached - "MegaBytes" == MebiBytes (thanks dmilligan) */
void setMlvRawCacheLimitMegaBytes(mlvObject_t * video, uint64_t megaByteLimit);
void setMlvRawCacheLimitFrames(mlvObject_t * video, uint64_t frameLimit);

/* Links processing settings() with an MLV object */
void setMlvProcessing(mlvObject_t * video, processingObject_t * processing);
/* Function for WB Picker */
void findMlvWhiteBalance(mlvObject_t * video, uint64_t frameIndex, int posX, int posY, int *wbTemp, int *wbTint, int mode);
/* Look Assist's solve: a clone at the display levels (mlvSetAnalysisProcessingDisplayLevels), live object untouched.
 * Returns 1 when a valid white-balance solution was found, 0 when the patch was rejected or allocation failed. */
int findMlvWhiteBalanceAtAnalysisLevels(mlvObject_t * video, uint64_t frameIndex, int posX, int posY, int *wbTemp, int *wbTint, int mode);
int findMlvWhiteBalanceIsolated(mlvObject_t * video, uint64_t frameIndex, int posX, int posY, int *wbTemp, int *wbTint, int mode);
/* Same as findMlvWhiteBalanceIsolated, but clones from a caller-owned snapshot processingObject_t instead of
 * reading live video->processing concurrently, and runs raw debayer under read-only llrawproc isolation. */
int findMlvWhiteBalanceIsolatedWithProcessing(mlvObject_t * video, const processingObject_t * sourceProcessing, uint64_t frameIndex, int posX, int posY, int *wbTemp, int *wbTint, int mode);

/* Functions for getting processed MLV frames - uses the 'processing' module,
 * Avalible in 8 and 16 bit! Neither is faster as processing for both is done in 16 bit,
 * only use more than one thread in threads argument for speedier preview, not for export
 * as it may have minor artifacts (though I haven't found them yet) */
void getMlvProcessedFrame8(mlvObject_t * video, uint64_t frameIndex, uint8_t * outputFrame, int threads);
/* The documented opt-in is the literal 1. All evidence writers and map gates share it. */
static inline int mlvLookAssistEvidenceEnabled(void)
{
    const char *value = getenv("MLVAPP_PROFILE_LOOK_ASSIST_RECEIPT");
    return value && strcmp(value, "1") == 0;
}
/* Read on the calling thread immediately after getMlvProcessedFrame16. */
int mlvLastRenderDecodeFailed(void);
void getMlvProcessedFrame16(mlvObject_t * video, uint64_t frameIndex, uint16_t * outputFrame, int threads);
/* RENDER-DEBAYER-FAILURE-BLACK-FRAME-1: valid on the calling thread right after getMlvProcessedFrame8 / 16 or their
 * Scaled forms (the ...FromRaw16 / ...FromReconnedRaw16 entries never set or reset it), while that clip is still open.
 * 1 = the output is not a picture (no memory for the debayer or a buffer, or a raw read that failed): do not write or
 * keep it. 0 for a frame that mlvFrameIsKnownBad() reports by the time this is asked, whoever found it unreadable: ask
 * that function, after this one, and ask this one once per render. A render that sets it has stored no processed
 * picture; a raw frame it decoded before it failed may stay in the raw cache. */
int mlvLastFrameRenderFailed(void);
/* TEST SEAM ONLY (tests/pipeline/test_batch_runner_cli.cpp): runs on the rendering thread after each failure a render
 * notes, before the call returns (NULL, the default, runs nothing). */
void mlvSetFrameRenderFailedHookForTest(void (*hook)(void *), void * context);
/* EXPORT-RENDER-DUALISO-APPLIED-SIGNAL-1 r12, TEST SEAM ONLY (tests/pipeline/test_dual_iso_applied_stage_log.cpp):
 * the hook runs on the writing thread after each write a llrawproc stage group makes to the stage-timing stream
 * (NULL, the default, runs nothing); the note writes one group (llrawproc, llrawproc_dual_iso, the outcome marker
 * and, when render is non-zero, the render mark) through the same writer every llrawproc site uses. */
void mlvSetLlrawprocStageGroupWriteHookForTest(void (*hook)(void *), void * context);
void mlvNoteLlrawprocStageGroupForTest(uint64_t frameIndex, double llrawproc_ms, double dual_iso_ms, int outcome, int render);

/* Phase 4A: scale-aware processed-frame getters.
 *
 * The scaleFactor contract is:
 *   - must be 1, 2, 4, or 8
 *   - must be a power of two (Phase 4B will reject non-power-of-two values
 *     to preserve the 2x2 Bayer block alignment)
 *   - if scaleFactor is invalid, the call is treated as scaleFactor == 1
 *
 * Phase 4A note: the rendering pipeline still produces full-resolution
 * output regardless of scaleFactor. The parameter is observed only by:
 *   1. the processed8/16 cache key (so a scale=1 result cannot satisfy a
 *      scale=2 lookup, and vice versa), and
 *   2. mlvFrameOutputDimensions() reporting (always returns full res in
 *      Phase 4A).
 *
 * Phase 4B will add the fused-downsample-and-debayer that actually
 * produces a smaller buffer for scaleFactor > 1. Callers wiring through
 * the scaled API today are forward-compatible: their output buffer must be
 * sized to mlvFrameOutputDimensions(), and once Phase 4B lands the same
 * call site automatically gets the smaller render. */
/* Fast/subset playback-preview level sync (see video_mlv.c): the subset path
 * renders via the GPU-preview config instead of the classic cores, so it must
 * mirror their per-frame dual-ISO black/white level sync before the config is
 * built. Check first (no mutation), then sync under a render-idle guard. */
int mlvProcessingDualIsoBlackWhiteLevelsOutOfSync(mlvObject_t * video);
void mlvSyncProcessingDualIsoBlackWhiteLevels(mlvObject_t * video);
/* Analysis renders give a caller-owned processing clone fixed levels, whatever render last
 * synced the live object (never touching it). Both return 1 when they apply. Outside HQ Dual
 * ISO both take the levels the display render syncs to; in HQ Dual ISO they differ:
 * DisplayLevels: the levels the display render uses for the analysed frame (its recon's output
 * levels): the picture the display shows. Call llrpResetLastOutputLevelsForCurrentThread()
 * before the raw read, this after it.
 * ClipLevels: the judgement calibration -- the clip (receipt) levels, i.e. the display's picture
 * log2(display range / clip range) EV brighter (1.82 EV on restricted-range lossless clips),
 * which every Look Assist threshold is calibrated on. */
int mlvSetAnalysisProcessingDisplayLevels(mlvObject_t * video, processingObject_t * analysis_processing);
int mlvSetAnalysisProcessingClipLevels(mlvObject_t * video, processingObject_t * analysis_processing);

void getMlvProcessedFrame8Scaled(mlvObject_t * video,
                                 uint64_t frameIndex,
                                 uint8_t * outputFrame,
                                 int threads,
                                 int scaleFactor);
/* Nonzero when playback preview of the CURRENT receipt at `scaleFactor` takes the
 * direct-8-bit CPU route (the one the CUDA display path replaces): the receipt
 * is direct8-eligible AND the direct8 input is cheap for the effective scale.
 * It is the very predicate getMlvProcessedFrame8Scaled dispatches on, and it
 * sets up that dispatch's playback-preview envelope itself (preview mode on,
 * restored on return), so the answer does not depend on the caller's
 * thread-local preview state. `phase3RawEntry` != 0 answers for a frame the CPU
 * would render from Phase 3 raw (the ...FromRaw16 / ...FromReconnedRaw16 entries),
 * which skip the cheapness gate at scale > 1. Also returns, through
 * `preCameraClamp` (may be NULL), whether the chosen route clamps the WB-matrix
 * output before the camera matrix (processingCpuRoutePreCameraClamps). */
int mlvPreviewPlaybackCpuRoute(mlvObject_t * video,
                               int scaleFactor,
                               int phase3RawEntry,
                               int * preCameraClamp);
/* Render-thread-only playback helpers: both REQUIRE an active playback-preview
 * envelope (RenderFrameThread's PlaybackPreviewModeGuard) -- they inherit the
 * preview mode + preview scale factor and manage only the aggressive sub-flag,
 * unlike getMlvProcessedFrame8Scaled which establishes the envelope itself.
 * See the full contract note at their definitions in video_mlv.c. Not
 * general-purpose; calling outside that envelope mis-gates the direct8 path. */
int getMlvProcessedFrame8ScaledFromRaw16(mlvObject_t * video,
                                         uint64_t frameIndex,
                                         const uint16_t * decodedRawFrame,
                                         uint8_t * outputFrame,
                                         int threads,
                                         int scaleFactor);
int getMlvProcessedFrame8ScaledFromReconnedRaw16(mlvObject_t * video,
                                                 uint64_t frameIndex,
                                                 const uint16_t * reconnedRawFrame,
                                                 uint8_t * outputFrame,
                                                 int threads,
                                                 int scaleFactor,
                                                 int allowScale1StateDebayer);

/* LOOK-ASSIST-DYNAMIC-1: thread-local processing override for single-frame dynamic
 * Look Assist renders. When non-NULL on the calling thread, getMlvProcessedFrame8*
 * and getMlvProcessedFrame16* read this render-owned clone instead of video->processing
 * so the shared GUI processingObject_t is never mutated from a render worker thread.
 * Returns the previous override pointer for RAII restoration. */
processingObject_t * mlvSetThreadLocalProcessingOverride(processingObject_t * processing);

/* CPU-DEBAYERED16-REUSE-PHASE3-RECON-1: the debayered-16 render of a frame whose
 * full-resolution llrawproc (dual-ISO recon included) the phase-3 recon worker
 * already ran. On entry the first Width * Height uint16 words of
 * reconnedRawScratch hold that reconstructed Bayer; the buffer must be Width *
 * Height * sizeof(float) and is clobbered. Writes Width * Height * 3 uint16 to
 * outputFrame, which must not overlap the scratch. Runs exactly the debayer tail
 * getMlvRawFrameDebayered runs after its own decode + llrawproc, with no decode
 * and no llrawproc, and never reads or writes the single-frame or AMaZE frame
 * caches (export, the WB picker and Look Assist's WB solve read those). Returns
 * 1 on success, 0 (nothing written) when the arguments are invalid or a frame
 * cache could serve this frame (mlvRawDebayerCacheMayServeFrame).
 * reconHqDualIso is llrpHQDualIso as the recon worker ran (r3): it selects the
 * bit shift, and is never re-read from the live object here. */
int getMlvRawFrameDebayeredFromReconnedRaw16(mlvObject_t * video,
                                             uint64_t frameIndex,
                                             float * reconnedRawScratch,
                                             uint16_t * outputFrame,
                                             int reconHqDualIso);
/* CPU-DEBAYERED16-HONOUR-SCALE-1: the debayered-16 render of a frame the phase-3
 * recon worker reconstructed at preview scale 2 or 4
 * (mlvDualIsoPreviewScaleReconRun). Debayers reducedReconnedRaw (reducedWidth x
 * reducedHeight) with bilinear (0) or AMaZE (1) into outputFrame and repeats
 * the last row up to Height / reconScale rows, so outputFrame holds
 * (Width / reconScale) x (Height / reconScale) RGB16 pixels, returned in
 * outWidth / outHeight. No decode, no llrawproc, no cache read or publish.
 * For bilinear, a nonzero bit shift is applied to reducedReconnedRaw in place.
 * Returns 1 on success, 0 (nothing written) unless reconScale is 2 or 4,
 * reducedWidth == Width / reconScale, 0 < reducedHeight <= Height / reconScale,
 * and the debayer is bilinear (0) or AMaZE (1, with even reducedWidth >= 36,
 * even reducedHeight >= 36, and manual chromatic aberration off:
 * |ca_red| < 0.1 && |ca_blue| < 0.1). reconHqDualIso selects the bit shift as
 * in ...FromReconnedRaw16. */
int getMlvRawFrameDebayeredFromReducedReconnedRaw16(mlvObject_t * video,
                                                    uint64_t frameIndex,
                                                    const uint16_t * reducedReconnedRaw,
                                                    int reducedWidth,
                                                    int reducedHeight,
                                                    int reconScale,
                                                    uint16_t * outputFrame,
                                                    int reconHqDualIso,
                                                    int * outWidth,
                                                    int * outHeight);
/* Test-only: an error added to the reduced entry's bit shift (0 in production). */
void mlvSetDebayered16ReducedReconBitShiftErrorForTesting(int error);
/* CPU-DUALISO-PREVIEW-SCALE-VERIFY-1 r3: the reconned debayers clear the calling
 * thread's last decode and llrawproc records (getMlvLastRawUint16*, llrpGetLast*).
 * A thread that decoded and reconstructed the frame itself saves them before the
 * debayer and restores them after, so they keep describing that frame. One saved
 * copy per thread. */
void mlvSaveLastDecodeAndLlrawprocTelemetryForCurrentThread(void);
void mlvRestoreLastDecodeAndLlrawprocTelemetryForCurrentThread(void);
/* Nonzero when getMlvRawFrameDebayered could serve frameIndex from the AMaZE
 * frame cache: the cache is running, or this frame is already cached. */
int mlvRawDebayerCacheMayServeFrame(mlvObject_t * video, uint64_t frameIndex);
/* CPU-DEBAYERED16-REUSE-PHASE3-RECON-1 r2: a fingerprint of every setting that
 * selects what llrawproc makes of a frame and the bit shift the debayer applies
 * to its output: the raw levels and bit depth, the llrawproc settings the
 * processed-frame cache keys on (fix_raw, dual-ISO mode and validity, chroma
 * smooth, ...), the dual-ISO pattern, EV correction and black delta (r3; recon
 * inputs that recon also publishes, so a clip's first recon may move them), and
 * the dark frame and pixel maps by version. The dng_* levels recon publishes are
 * excluded. Equal
 * fingerprints before and after a recon and at its consumption mean the recon
 * was made under the settings the render would run llrawproc with. */
uint64_t getMlvLlrawprocSettingsFingerprint(mlvObject_t * video);

/* CPU-DUALISO-AT-PREVIEW-SCALE-1: phase-3 dual-ISO reconstruction at the
 * playback preview scale. The recon worker reconstructs a Bayer shrunk by the
 * phase tent at x2/x4 (centred same-ISO-class bins) or the Phase 4B x8 kernel
 * (whole 4-row ISO blocks) instead of the full sensor, and the process stage debayers it at that
 * size. Playback only: export and full-quality entries never call these.
 * CPU-DUALISO-REDUCED-ISO-NOTCH-1: the CPU reduced recon ends with the reduced
 * ISO-period notch (LLRP_WITH_DIMS_REDUCED_ISO_NOTCH), as the CUDA one does. */
typedef struct
{
    int scale;              /* reduced recon scale (2/4/8); 1 = full resolution */
    int fullWidth;
    int fullHeight;
    int sourceHeight;       /* rows the kernel reads (height cropped to its block) */
    int reducedWidth;
    int reducedHeight;
    int fullResFixes;       /* focus/bad pixel fixes run at full res first (stripes/pattern noise are inert on dual ISO) */
    const char * reason;    /* "none" when reduced, otherwise why full resolution */
    int phaseTentShrink;    /* 1: shrink with pl_downsample_bayer_to_bayer_phase_tent (both
                             * plans, x2/x4); 0: the Phase 4B decimator (x8) */
} mlvDualIsoPreviewScaleRecon_t;

/* Process-wide counters of the phase-tent shrink (successful shrinks and their summed
 * downsample time in microseconds), for the play-stop summary. */
uint64_t mlvDualIsoPhaseTentShrinkFrames(void);
uint64_t mlvDualIsoPhaseTentShrinkMicros(void);

/* Decide the recon scale for `requestedScale`. Returns 1 when the reduced path
 * may run (plan->scale > 1), 0 when the frame must be reconstructed at full
 * resolution (plan->reason says why). Kill switch:
 * MLVAPP_DISABLE_CPU_DUALISO_PREVIEW_SCALE_RECON=1. */
int mlvDualIsoPreviewScaleReconPlan(mlvObject_t * video,
                                    int requestedScale,
                                    mlvDualIsoPreviewScaleRecon_t * plan);
/* Run the planned reduced recon: seed the ISO pattern from `fullRaw`, apply the
 * full-res fixes in place when planned, shrink into `reducedOut` (capacity
 * reducedWidth*reducedHeight words) and reconstruct it on `worker` without
 * publishing estimates to the shared llrawproc state, then apply the reduced
 * ISO-period notch to it (LLRP_WITH_DIMS_REDUCED_ISO_NOTCH; a notch that cannot
 * get its scratch fails the run like a failed recon). Returns 1 on success,
 * 0 if it failed before touching `fullRaw` (reconstruct it at full res), -1 if
 * it failed after the full-res fixes changed `fullRaw` (decode it again). */
int mlvDualIsoPreviewScaleReconRun(mlvObject_t * video,
                                   const mlvDualIsoPreviewScaleRecon_t * plan,
                                   uint16_t * fullRaw,
                                   uint16_t * reducedOut,
                                   llrawprocWorkerState_t * worker,
                                   int threads,
                                   double * fullResFixesMs,
                                   double * downsampleMs);
/* The first half of ...Run: seed the ISO pattern, run the planned full-res
 * fixes in place and shrink into `reducedOut`. Returns 1 (fullRaw untouched)
 * or 2 (fixes changed fullRaw) on success, 0 / -1 on failure as ...Run. */
int mlvDualIsoPreviewScaleReconShrink(mlvObject_t * video,
                                      const mlvDualIsoPreviewScaleRecon_t * plan,
                                      uint16_t * fullRaw,
                                      uint16_t * reducedOut,
                                      llrawprocWorkerState_t * worker,
                                      int threads,
                                      double * fullResFixesMs,
                                      double * downsampleMs);

/* PLAYBACK-CUDA-HONOUR-SCALE-1: the GPU sibling. The plan admits x2/x4 only
 * when MLVAPP_GPU_PLAYBACK_RECON is set (x8 and every CPU-plan refusal stay
 * full resolution; kill switch MLVAPP_DISABLE_GPU_DUALISO_PREVIEW_SCALE_RECON=1).
 * Decide it ONCE per play session (sessionLatched=0), then re-derive the dims
 * per frame with sessionLatched=1 so the frame size never changes mid-session.
 * ...Run shrinks as above, then runs the CUDA texture route on the reduced
 * Bayer (LLRP_WITH_DIMS_GPU_PLAYBACK_TEXTURE): `reducedOut` ends as the
 * prepared recon input and the reconstruction is the retained device output
 * (llrpGpuPlaybackReconGetLastRetainedDeviceBayer16). Returns as ...Run. */
int mlvDualIsoGpuPreviewScaleReconPlan(mlvObject_t * video,
                                       int requestedScale,
                                       int sessionLatched,
                                       mlvDualIsoPreviewScaleRecon_t * plan);
int mlvDualIsoGpuPreviewScaleReconRun(mlvObject_t * video,
                                      const mlvDualIsoPreviewScaleRecon_t * plan,
                                      uint16_t * fullRaw,
                                      uint16_t * reducedOut,
                                      llrawprocWorkerState_t * worker,
                                      int threads,
                                      double * fullResFixesMs,
                                      double * downsampleMs);
/* Process stage for a reduced recon (same envelope contract as
 * getMlvProcessedFrame8ScaledFromReconnedRaw16). The frame is published under
 * mlvReducedReconProcessedFrameSignature(), never the full-recon signature, so
 * a paused or scrubbed frame can never be served the preview recon. */
int getMlvProcessedFrame8ScaledFromReducedReconnedRaw16(mlvObject_t * video,
                                                        uint64_t frameIndex,
                                                        const uint16_t * reducedReconnedRaw,
                                                        int reducedWidth,
                                                        int reducedHeight,
                                                        int reconScale,
                                                        uint8_t * outputFrame,
                                                        int threads,
                                                        int scaleFactor);
uint64_t mlvReducedReconProcessedFrameSignature(uint64_t fullReconSignature, int reconScale);
uint64_t mlvProcessedFrameSignatureWithScale(mlvObject_t * video, uint64_t frameIndex, int scaleFactor);
void getMlvProcessedFrame16Scaled(mlvObject_t * video,
                                  uint64_t frameIndex,
                                  uint16_t * outputFrame,
                                  int threads,
                                  int scaleFactor);

/* Reports the (width,height) a Phase-4-aware caller should size the output
 * buffer for. In Phase 4A this always returns the full sensor dimensions
 * (the pipeline still renders at scale=1 internally). In Phase 4B it will
 * return W/scaleFactor and H/scaleFactor when scaleFactor > 1. For x8,
 * trailing partial 8x8 edge blocks are ignored in preview, so dimensions are
 * floor(W/8) and floor(H/8).
 * scaleFactor must be 1, 2, 4, or 8; invalid values are treated as 1. */
void mlvFrameOutputDimensions(mlvObject_t * video,
                              int scaleFactor,
                              int * outWidth,
                              int * outHeight);
double getMlvLastRawUint16Milliseconds(void);
double getMlvLastRawUint16DiskReadMilliseconds(void);
double getMlvLastRawUint16DecompressMilliseconds(void);
double getMlvLastRawUint16DecompressPrepareMilliseconds(void);
double getMlvLastRawUint16DecompressExecuteMilliseconds(void);
int getMlvLastRawUint16Lj92Pred6SplitActive(void);
int getMlvLastRawUint16Lj92Pred6SplitRequested(void);
int getMlvLastRawUint16Lj92GenericSplitActive(void);
int getMlvLastRawUint16Lj92GenericSplitRequested(void);
int getMlvLastRawUint16Lj92Pred1FastPathActive(void);
int getMlvLastRawUint16Lj92Pred1FastPathMeasurementRequested(void);
int getMlvLastRawUint16Lj92Pred1FastPathMeasurementActive(void);
int getMlvLastRawUint16Lj92Pred1FastPathEligible(void);
int getMlvLastRawUint16Lj92ScanComponentCount(void);
int getMlvLastRawUint16Lj92WriteLength(void);
int getMlvLastRawUint16Lj92ExpectedWriteLength(void);
int getMlvLastRawUint16Lj92SkipLength(void);
int getMlvLastRawUint16Lj92LinearizeActive(void);
int getMlvLastRawUint16Lj92ComponentCount(void);
int getMlvLastRawUint16Lj92Predictor(void);
double getMlvLastRawUint16Lj92Pred6TotalMilliseconds(void);
double getMlvLastRawUint16Lj92Pred6BitstreamMilliseconds(void);
double getMlvLastRawUint16Lj92Pred6PredictorMilliseconds(void);
double getMlvLastRawUint16Lj92GenericTotalMilliseconds(void);
double getMlvLastRawUint16Lj92GenericBitstreamMilliseconds(void);
double getMlvLastRawUint16Lj92GenericPredictorMilliseconds(void);
double getMlvLastRawUint16Lj92Pred1FastPathTotalMilliseconds(void);
double getMlvLastRawUint16Lj92Pred1FastPathBitstreamMilliseconds(void);
double getMlvLastRawUint16Lj92Pred1FastPathPredictorMilliseconds(void);
double getMlvLastRawUint16UnpackMilliseconds(void);
double getMlvLastRawUint16CopyMilliseconds(void);
int getMlvLastRawUint16PrefetchHit(void);
/* PLAYBACK-LJ92-DECODE-THROUGHPUT-1: how the caller's last getMlvRawFrameUint16 got its frame (thread-local to the
 * caller), the LJ92 ms that produced the frame (on whichever thread decoded it) and the in-flight wait ms. */
#define MLV_RAW_UINT16_SOURCE_NONE 0
#define MLV_RAW_UINT16_SOURCE_HIT 1
#define MLV_RAW_UINT16_SOURCE_INFLIGHT_WAIT_HIT 2
#define MLV_RAW_UINT16_SOURCE_DIRECT 3
int getMlvLastRawUint16Source(void);
const char * mlvRawUint16SourceName(int source);
double getMlvLastRawUint16FrameLj92Milliseconds(void);
double getMlvLastRawUint16InflightWaitMilliseconds(void);
uint32_t mlvRawUint16PrefetchLookaheadForTesting(const mlvObject_t * video);
int mlvRawUint16PrefetchAllowedForTesting(const mlvObject_t * video);
/* Parks the prefetch worker after it claims a slot, before it decodes into it (process-wide). */
void mlvSetRawUint16PrefetchHoldBeforeDecodeForTesting(int enabled);
int mlvWaitForRawUint16PrefetchHeldBeforeDecodeForTesting(uint32_t timeout_ms);
int mlvWaitForRawUint16PrefetchIdleForTesting(mlvObject_t * video, uint32_t timeout_ms);
uint64_t getMlvRawUint16PrefetchDecodeFailures(mlvObject_t * video);
/* PLAYBACK-LJ92-DECODE-THROUGHPUT-1: object-scoped prefetch counters (any thread). */
void getMlvRawUint16PrefetchStats(mlvObject_t * video, mlvRawUint16PrefetchStats_t * stats);
void mlvResetRawUint16PrefetchStats(mlvObject_t * video);
/* Test hooks. k < 0 clears the override (the env knob decides), k = 0 turns prefetch off (every read decodes on the
 * caller), k > 0 is the decoder count. Call it before the request that starts an object's decoders. */
void mlvSetRawUint16PrefetchDecodersForTesting(int k);
int mlvRawUint16PrefetchDecodersFromEnvValueForTesting(const char * value);
/* K bounded by a host of cpuCores logical cores: min(requestedK, max(1, cpuCores - 2)); cpuCores <= 0 is unknown. */
int mlvRawUint16PrefetchBoundDecodersForTesting(int requestedK, int cpuCores);
/* Fills frames (ascending) with the frames claimed by prefetch workers (foreground = 0) or by foreground readers
 * (foreground = 1); returns the claim count. */
int mlvRawUint16PrefetchClaimsForTesting(mlvObject_t * video, int foreground, uint64_t * frames, int capacity);
int mlvRawUint16PrefetchHeldCountForTesting(void);
/* Parks a foreground reader's miss path right before its own decode (process-wide). */
void mlvSetRawUint16ForegroundHoldBeforeDecodeForTesting(int enabled);
int mlvRawUint16ForegroundHeldCountForTesting(void);
/* Per-frame count of getMlvRawFrameUint16Direct calls; counts only while enabled. Resetting clears every count. */
void mlvResetRawUint16DecodeCountsForTesting(int enabled);
uint32_t mlvRawUint16DecodeCountForTesting(uint64_t frameIndex);
double getMlvLastLlrawprocMilliseconds(void);
double getMlvLastRawFloatConvertMilliseconds(void);
double getMlvLastDebayeredFrameMilliseconds(void);
void resetMlvLastDebayerStageMilliseconds(void);
double getMlvLastDebayerWbPrepareMilliseconds(void);
double getMlvLastDebayerCaMilliseconds(void);
double getMlvLastDebayerKernelMilliseconds(void);
double getMlvLastDebayerWbUndoMilliseconds(void);
/* debayerBasicU16 that records getMlvLastDebayerKernelMilliseconds for this thread. */
void debayerBasicU16RecordingKernelMilliseconds(uint16_t * output_frame, uint16_t * raw_frame, int width, int height,
                                                int threads, int bit_shift);
double getMlvLastProcessingMilliseconds(void);
double getMlvLastProcessed16TotalMilliseconds(void);
double getMlvLastProcessed16For8BitMilliseconds(void);
double getMlvLastProcessed16To8BitMilliseconds(void);
double getMlvLastProcessed16CacheStoreMilliseconds(void);
double getMlvLastProcessed8TotalMilliseconds(void);
double getMlvLastProcessed8CacheStoreMilliseconds(void);
int getMlvLastProcessed8DirectPathActive(void);
int getMlvLastProcessed8CacheHit(void);
int getMlvLastProcessed8CacheHitScaleFactor(void);
int getMlvLastProcessed8PrefetchHit(void);
int getMlvProcessed8PrefetchEnabledForTesting(const mlvObject_t * video);
int mlvWaitForProcessed8PrefetchIdleForTesting(mlvObject_t * video, uint32_t timeout_ms);
void mlvSetProcessed8PrefetchPrepareFailuresForTesting(mlvObject_t * video, int count);
void mlvSetProcessed8PrefetchPauseBeforeStoreForTesting(mlvObject_t * video, int enabled);
int mlvWaitForProcessed8PrefetchPausedBeforeStoreForTesting(mlvObject_t * video,
                                                            uint32_t timeout_ms);

/* Phase 4B-v2/v3/v4 telemetry — for parity tests and diagnostics. Returns the
 * path taken on the most recent v2 entry on the calling thread:
 *   8 = v4 x8 full-XY pre-recon (Y-cropped if necessary)
 *   4 = x2 full-XY pre-recon (Y-cropped if necessary)
 *   3 = v3 full-XY pre-recon (Y-cropped if necessary)
 *   2 = v2 X-only pre-recon fallback
 *   0 = v2 entry not invoked / rejected before path selection. */
int mlv_phase4bv2_last_path_taken(void);
const char * mlv_phase4bv2_last_fallback_reason(void);
/* Number of source rows cropped from the bottom edge by the v3/v4 Y-crop
 * wrapper on the most recent v2 entry on the calling thread. 0 if no
 * Y-cropped path was taken or if the clip was already path-aligned. */
int mlv_phase4bv3_last_y_crop_rows(void);

/* Playback preview contract selected by the GUI/profile environment.
 * Sharp/Smooth is 0; Aggressive Performance is non-zero. */
void mlvSetPlaybackAggressivePreviewMode(int enabled);
int mlvPlaybackAggressivePreviewMode(void);

/* Round-3 item 1: GUI-selected playback preview resolution (proxy level).
 * -1 = Auto (per-scale tuned default), 0 = Full (no preview proxy),
 * 1 = Half (one internal halving per axis), 2 = Quarter (two halvings where
 * a core exists; falls back to Half otherwise). The MLVAPP_DISABLE_* env
 * kill switches keep precedence over this value. */
void mlvSetPlaybackProxyLevel(int level);
int mlvPlaybackProxyLevel(void);

/* Fast-mode x4 HQ escape hatch: when enabled, scale=4 Dual ISO playback may
 * use the same pre-recon fast-HQ gate as Aggressive preview without forcing
 * the preview rowscale override. */
void mlvSetPlaybackFastX4HqPathMode(int enabled);
int mlvPlaybackFastX4HqPathMode(void);

/* Test-only hook: clear cached Phase 4B env-var values so subsequent calls
 * re-read getenv(). Used by parity tests that flip the kill switches or HQ
 * fast-path override mid-process. */
void mlv_phase4bv_reset_env_cache_for_testing(void);

/* Unpacks the bits of a frame to get a bayer B&W image (without black level correction)
 * Needs memory to return to, sized: sizeof(float) * getMlvHeight(urvid) * getMlvWidth(urvid)
 * Output values will be in range 0-65535 (16 bit), float is only because AMAzE uses it */
int getMlvRawFrameUint16(mlvObject_t * video, uint64_t frameIndex, uint16_t * unpackedFrame);
/* PLAYBACK-SOURCE-FRAME-IDENTITY-1: a 64-bit identity of a frame's SOURCE picture, for the
 * --visual-capture-dir writer's visual.json source_id / source_difference. For LJ92 (r5, adversary r5 A1
 * on e57fd03e and opus r3 B1 on 27da457e) it is FNV-1a 64 over the picture liblj92 DECODES from the
 * frame's encoded VIDF payload (mlvLj92FrameSourceHash64), so two frames that decode alike always share
 * an identity and two that decode differently never do (up to a 64-bit collision). For JPEG2K (r9, r8 adversary
 * pass 2 A1 = Dot B2) it is mlvJpeg2kFrameSourceHash64 over the frame_size bytes read: the picture the display's
 * OpenJPH decode DECODES from the four declared channel spans, never the codestream bytes. For uncompressed RAW it is FNV-1a 64
 * over the packed RAW size the decoder unpacks. The bytes are read under main_file_mutex[chunk]. Returns 0 and sets
 * *hashOut on success; nonzero (no identity, so the writer omits the field) for NULL inputs, MCRAW and
 * CinemaDNG-folder sources (MLV containers only), an index out of range, a missing index or file, a zero
 * byte count, an encoded frame_size the decoder refuses (mlvRawFrameInputCapacity, r5), a failed seek (r5),
 * a frame whose VIDF header at block_offset cannot be read (the display refuses it, r11), a short read, an LJ92 frame the display decode refuses (lj92_open/lj92_decode fail, or the decoded size
 * or bit depth is not RAWI's), or a JPEG2K frame the display decode refuses (version not 1, a channel table
 * mlvJpeg2kBayerLayoutIsValid rejects, a probe, geometry or decode failure) or any JPEG2K frame on a build without ENABLE_JPEG2K. Not for the
 * playback path: it reads disk and decodes.
 */
int getMlvFrameSourceHash64(mlvObject_t * video, uint64_t frameIndex, uint64_t * hashOut);
/* The LJ92 half of getMlvFrameSourceHash64, over one in-memory payload: decodes a private copy with liblj92
 * (lj92_open, then lj92_decode of every sample, no skip, no linearisation, as the display decode calls it) and
 * returns FNV-1a 64 over the decoded samples only (r5 pass 2 A1: not the header's shape). r6: liblj92 never reads
 * past `length` (a scan that runs out reads zero bits), so bytes after the payload cannot change it. Bytes the decoder never
 * uses -- COM/APPn segments, header fields it ignores, a table symbol the bitstream never selects, bytes after
 * the scan -- cannot change it; any change to the decoded picture does. Returns 0 and sets *hashOut, or
 * nonzero (no identity) for NULL inputs, a payload under 4 bytes or over INT_MAX, or a payload liblj92 refuses.
 * The caller's payload is never written. */
int mlvLj92FrameSourceHash64(const uint8_t * data, size_t length, uint64_t * hashOut);
/* The JPEG2K half of getMlvFrameSourceHash64 (r9), over one in-memory frame payload of `length` (frame_size) bytes:
 * the payload is decoded by the display's own JPEG2K decode (the same parse, layout check and OpenJPH probe/decode of each
 * channel span) into private quarter buffers, and FNV-1a 64 runs over the decoded samples as the display stores them
 * (clamped to uint16, 2 bytes LE), channel 0..3 (x0y0, x1y0, x0y1, x1y1), row-major. Codestream bytes are never the id: two
 * payloads that decode to one picture (an equal-length COM comment, bytes outside the spans, where a span lies) share it,
 * and a changed sample changes it (up to a 64-bit collision). Returns 0 and sets *hashOut, or nonzero (no identity, and
 * *hashOut untouched) for NULL inputs, a payload under the header size, a header version other than 1, a channel table or
 * geometry mlvJpeg2kBayerLayoutIsValid rejects, a probe, geometry or decode failure, and always on a build without
 * ENABLE_JPEG2K (it never falls back to hashing bytes). */
int mlvJpeg2kFrameSourceHash64(const uint8_t * data, size_t length, int width, int height, uint64_t * hashOut);
/* PLAYBACK-STARTUP-WAIT-S1-RECON-WARM-RUN-1: getMlvRawFrameUint16 without the LJ92 prefetch ring -- never served from
 * it, never stored into it and never schedules read-ahead -- so a throwaway decode (the paused recon warm run) leaves
 * no frame a later request could hit. Same return contract (0 = ok). */
int getMlvRawFrameUint16Uncached(mlvObject_t * video, uint64_t frameIndex, uint16_t * unpackedFrame);
int getMlvRawFrameProcessedUint16Direct(mlvObject_t * video,
                                        uint64_t frameIndex,
                                        uint16_t * outputFrame,
                                        int * bit_shift);
/* LOOK-ASSIST-SAMPLER-FINISH-TIME-1: keeps ONE decoded and corrected Bayer frame, for the calling thread only, so that the
 * dynamic Look Assist sampler does not repair a Dual ISO frame again for its white balance patch. Between Begin and End the
 * first successful getMlvRawFrameProcessedUint16Direct() of exactly this clip and frame on this thread is kept, and each
 * later one gets a copy, with the bit shift, output levels, dark-frame mark and Dual ISO outcome of the frame's own run
 * (llrpSetLastRunResultForCurrentThread). Every other clip, frame, thread and entry, the chroma smooth override included,
 * decodes as always, and so does this one when the decode or a correction failed.
 * Nothing is allocated for the kept frame. It stays in the Bayer buffer that a scaled analysis picture leaves on its thread, so no
 * other picture has less memory because of it. It is gone when something else uses that buffer, and a thread that has no buffer
 * of this size keeps no frame: the next reader then decodes.
 * The copy is the frame as its own run made it, on purpose: a pixel map file that somebody puts in place after that run is
 * seen by the next frame, and not by a second reader that would then judge another picture than the first one did.
 * Only for a caller that changes no raw setting of the clip between the two. Begin again replaces the frame. */
void mlvAnalysisFrameReuseBegin(const mlvObject_t * video, uint64_t frameIndex);
void mlvAnalysisFrameReuseEnd(void);
/* TEST SEAM ONLY, for the whole process: OFF arms nothing, NO_MEMORY keeps no frame, as without a buffer. */
#define MLV_ANALYSIS_FRAME_REUSE_ON 0
#define MLV_ANALYSIS_FRAME_REUSE_OFF 1
#define MLV_ANALYSIS_FRAME_REUSE_NO_MEMORY 2
void mlvSetAnalysisFrameReuseModeForTest(int mode);
int getMlvRawFrameProcessedUint16DirectWithChromaSmooth(mlvObject_t * video,
                                                        uint64_t frameIndex,
                                                        uint16_t * outputFrame,
                                                        int * bit_shift,
                                                        int chroma_smooth_method);
int getMlvRawFrameProcessedUint16(mlvObject_t * video,
                                  uint64_t frameIndex,
                                  uint16_t * outputFrame,
                                  int * bit_shift);
void getMlvRawFrameFloat(mlvObject_t * video, uint64_t frameIndex, float * outputFrame);

/* Gets a debayered 16 bit frame */
void getMlvRawFrameDebayered(mlvObject_t * video, uint64_t frameIndex, uint16_t * outputFrame);

/* For processing only, no use to average library user ;) Camera RGB -> sRGB */
void getMlvCameraTosRGBMatrix(mlvObject_t * video, double * outputMatrix); /* Still havent had any success here */

/* Gets image aspect ratio according to RAWC block info, calculating from binnin + skipping values */
float getMlvAspectRatio(mlvObject_t * video);

/* Set imaginary lossless bit depth value */
void setMlvLosslessBpp(mlvObject_t * video);

/******************************** 
 ********* PRIVATE AREA *********
 ********************************/

/* Add as many of these as you want :) */
void an_mlv_cache_thread(mlvObject_t * video);

/* Test-only fault injection for cache-worker plane allocation. */
void mlvCacheSetAllocationFailureForTesting(int enabled);
void mlvCacheSetRawAcquisitionFailureForTesting(int enabled);

/* Test-only barrier for validating the async launch/count lifetime contract. */
void mlvCacheSetWorkerStartPauseForTesting(int enabled);
void mlvCacheSetWorkerBeforePublishPauseForTesting(int enabled);
int mlvCacheWorkerBeforePublishPausedForTesting(void);
void mlvCacheSetLifecyclePauseForTesting(int enabled);
int mlvCacheLifecyclePausedForTesting(void);

/* Test-only ordinal fault injection for cache resize allocations. */
void mlvCacheSetResizeAllocationFailureForTesting(int allocation_index);

/* Marks all frames as not cached */
void mark_mlv_uncached(mlvObject_t * video);

/* Clears cache by freeing then reallocating (RAM usage down until frames written) */
void clear_mlv_cache(mlvObject_t * video);

/* Cache window helpers */
int mlv_frame_in_cache_window(mlvObject_t * video, uint64_t frameIndex);
uint64_t mlv_cache_slot_for_frame(mlvObject_t * video, uint64_t frameIndex);
void mlv_cache_ensure_window(mlvObject_t * video, uint64_t frameIndex);
void mlv_cache_request_playback_preroll(mlvObject_t * video,
                                        uint64_t currentFrame,
                                        uint64_t lastFrameInclusive,
                                        uint64_t lookaheadFrames);

/* Returns 1 on success, or 0 if all are cached */
int find_mlv_frame_to_cache(mlvObject_t * video, uint64_t *index); /* Outputs to *index */

/* Adds one thread; query the active total through mlvCacheWorkerCount(). */
void add_mlv_cache_thread(mlvObject_t * video);
int mlvCacheWorkerCount(mlvObject_t * video);
int mlvCacheShouldStop(mlvObject_t * video);
void mlvCacheSetStop(mlvObject_t * video, int stop);

/* PLAYBACK-CORRUPT-FRAME-SKIP-AND-SEEK-1: frame-health registry (frame_caching.c). A frame becomes BAD when its source
 * data fails to decode (read, open, decode, size mismatch, placeholder, LJ92 entropy starvation), never on a resource
 * failure. BAD is terminal for the object's lifetime: decode failure depends on the file bytes only, not on settings.
 * Without a registry (preview open) every frame is UNKNOWN and nothing is marked. */
int mlvFrameHealthInit(mlvObject_t * video);          /* (re)allocates for video->frames, all UNKNOWN; 0 = ok */
void mlvFrameHealthFree(mlvObject_t * video);
int mlvFrameIsKnownBad(mlvObject_t * video, uint64_t frameIndex);
int mlvMarkFrameBad(mlvObject_t * video, uint64_t frameIndex);   /* 1 only when this call newly marked it */
int64_t mlvBadFrameCount(mlvObject_t * video);
int mlvCopyBadFrames(mlvObject_t * video, uint64_t * out, int capacity);  /* ascending; returns the number written */
/* The frame to show for `requested`: itself when not known bad, else the previous good frame, else (a leading bad run)
 * the first good frame after it; -1 when every frame is bad. Registry and index only: it never decodes. */
int64_t mlvResolveDisplayFrame(mlvObject_t * video, uint64_t requested);
/* r2 test hooks: a pause (us) at the start of mlvMarkFrameBad (0 = off); the next resync of the open's walk fails as
 * an allocation failure (1) or a read error (2), one-shot (0 = off). r6: mode 3 = its first window read returns short
 * with no stream error, as when the file shrinks during the open. */
void mlvSetMarkFrameBadDelayForTesting(int microseconds);
void mlvSetResyncFailureForTesting(int mode);
/* r8 (sol A1 on 9272f19b): the n-th read the walk's block validators make from now on (n >= 1) fails once as a stream
 * error; 0 = off. Pending returns the reads still to go (0 once it fired, or when off). */
void mlvSetWalkReadFailureForTesting(int64_t nth);
int64_t mlvWalkReadFailurePendingForTesting(void);

/* OLD DEPRACTEDFSDJKHJKLAJSKDLJ KLSDJKL AJSD LKSAJDLKSAJDLK DKJS */
void cache_mlv_frames(mlvObject_t * video);

/* Gets a debayered frame; how is it different from getMlvRawFrameDebayered?... it doesn't get it from cache ever
 * also you must allocate it some temporary memory because that's how it works and you shouldnt be looking anyway */
void get_mlv_raw_frame_debayered(mlvObject_t * video,
                                  uint64_t frame_index,
                                  float * temp_memory,
                                  uint16_t * output_frame,
                                  int debayer_type ); /* Debayer type: a doesMlvAlwaysUseAmaze value, see getMlvDebayerName */
int get_mlv_raw_frame_debayered_with_status(mlvObject_t * video,
                                            uint64_t frame_index,
                                            float * temp_memory,
                                            uint16_t * output_frame,
                                            int debayer_type ); /* Same as get_mlv_raw_frame_debayered; returns 1 on success, 0 on decode failure */
int get_mlv_raw_frame_debayered_isolated_analysis(mlvObject_t * video,
                                                  uint64_t frame_index,
                                                  float * temp_memory,
                                                  uint16_t * output_frame,
                                                  int debayer_type ); /* Debayer type: a doesMlvAlwaysUseAmaze value, see getMlvDebayerName; returns 1 on success, 0 on decode failure */
/* The tail both of the above run after their decode + llrawproc (see frame_caching.c). */
int get_mlv_raw_frame_debayered_from_processed_raw_u16_dims(mlvObject_t * video,
                                                            uint64_t frame_index,
                                                            int width,
                                                            int height,
                                                            float * temp_memory,
                                                            uint16_t * output_frame,
                                                            int debayer_type,
                                                            int bit_shift,
                                                            int debayer_threads,
                                                            int zero_output_on_error,
                                                            const char * capture_path_label);
int get_mlv_raw_frame_debayered_from_processed_raw_u16(mlvObject_t * video,
                                                       uint64_t frame_index,
                                                       float * temp_memory,
                                                       uint16_t * output_frame,
                                                       int debayer_type,
                                                       int bit_shift,
                                                       int debayer_threads,
                                                       const char * capture_path_label);
const char * getMlvDebayerName(int debayer_type); /* name of a doesMlvAlwaysUseAmaze value (macros.h setters); "unknown" otherwise */
/* Cache-free isolated-analysis source for reduced thumbnails. This decodes and
 * runs llrawproc at full resolution through the direct path, then emits a
 * reduced RGB16 frame via Bayer->RGB block averaging. Returns 1 on success. */
int get_mlv_raw_frame_debayered_isolated_analysis_scaled(mlvObject_t * video,
                                                         uint64_t frame_index,
                                                         uint16_t * output_frame,
                                                         int scale_factor,
                                                         int threads,
                                                         int * out_width,
                                                         int * out_height,
                                                         int * out_scale_factor);

/* Thumbnail Creation with a downscaled raw image sub-sampling algorithm is used. */
int create_thumbnail(mlvObject_t * video, uint8_t * thumbnail_img, int downscaled_factor, int width, int height, int threads);

/* Thumbnail Creation with full debayer, but downscaled image processing. Returns 1 when out_buffer was rendered, 0 when
 * it was not (an allocation or clone failure): the buffer is then left as it was, so a caller that measures it must
 * check the result (LOOK-ASSIST-GREEN-ARTIFACT-FALLBACK-AT-LIFTED-EXPOSURE-1 r3, adversary pass 5 A1). */
int get_area_average_downscale_thumnail(mlvObject_t *video, int frame_index, int downscale_factor, int cpu_cores, unsigned char *out_buffer);

enum mlv_processed_thumbnail_settings_flags
{
    MLV_PROCESSED_THUMBNAIL_APPLY_WHITE_BALANCE   = 1u << 0,
    MLV_PROCESSED_THUMBNAIL_APPLY_EXPOSURE        = 1u << 1,
    MLV_PROCESSED_THUMBNAIL_APPLY_SIMPLE_CONTRAST = 1u << 2,
    MLV_PROCESSED_THUMBNAIL_APPLY_PIVOT           = 1u << 3,
    MLV_PROCESSED_THUMBNAIL_APPLY_SHADOWS         = 1u << 4,
    MLV_PROCESSED_THUMBNAIL_APPLY_HIGHLIGHTS      = 1u << 5,
    MLV_PROCESSED_THUMBNAIL_APPLY_VIBRANCE        = 1u << 6,
    MLV_PROCESSED_THUMBNAIL_APPLY_RAW_LEVELS      = 1u << 7,
    MLV_PROCESSED_THUMBNAIL_APPLY_CHROMA_SMOOTH   = 1u << 8,
    /* LOOK-ASSIST-ANALYSIS-TRUE-LEVELS-1: render at the DISPLAY's levels (mlvSetAnalysisProcessingDisplayLevels)
     * instead of the judgement calibration (mlvSetAnalysisProcessingClipLevels). For a render whose brightness is
     * itself the answer: the display-space exposure meter. */
    MLV_PROCESSED_THUMBNAIL_DISPLAY_LEVELS        = 1u << 9,
    /* Keep the caller-snapshotted non-HQ RAW black/white levels already loaded into analysis_processing
     * (never re-read live video->RAWI concurrently from a worker thread); HQ Dual-ISO still uses its
     * thread-local output levels. */
    MLV_PROCESSED_THUMBNAIL_KEEP_CLONE_LEVELS     = 1u << 10
};

typedef struct mlv_processed_thumbnail_settings
{
    uint32_t flags;
    double white_balance_kelvin;
    double white_balance_tint;
    double exposure_stops;
    double simple_contrast;
    double pivot;
    double shadows;
    double highlights;
    double vibrance;
    float raw_black_level;
    int raw_white_level;
    int raw_bit_depth;
    int source_chroma_smooth_method;
} mlv_processed_thumbnail_settings_t;

/* Same live/cache-backed source and downscale path as
 * get_area_average_downscale_thumnail, but renders through a caller-owned
 * processing object. Returns 1 on success.
 * The optional settings are applied only to that caller-owned processing object;
 * this function never mutates video->processing, receipts, or playback preview
 * globals. Use the cache-free sibling for detached analysis workers. */
int get_area_average_downscale_thumnail_with_processing(
    mlvObject_t *video,
    int frame_index,
    int downscale_factor,
    int cpu_cores,
    processingObject_t *analysis_processing,
    const mlv_processed_thumbnail_settings_t *settings,
    unsigned char *out_buffer);

/* Cache-free sibling for detached analysis workers. It first tries the reduced
 * direct isolated-analysis RGB16 source, then falls back to full-resolution
 * get_mlv_raw_frame_debayered_isolated_analysis with bilinear debayering. Both
 * paths use the same downscale and caller-owned processing path as
 * get_area_average_downscale_thumnail_with_processing. Returns 1 on success and
 * never mutates video->processing, receipts, playback preview globals, or the
 * playback cache. */
int get_area_average_downscale_thumnail_with_processing_cachefree(
    mlvObject_t *video,
    int frame_index,
    int downscale_factor,
    int cpu_cores,
    processingObject_t *analysis_processing,
    const mlv_processed_thumbnail_settings_t *settings,
    unsigned char *out_buffer);

int prepare_area_average_downscale_thumnail_source_cachefree(
    mlvObject_t *video,
    int frame_index,
    int downscale_factor,
    int cpu_cores,
    processingObject_t *levels_processing,
    const mlv_processed_thumbnail_settings_t *settings,
    uint16_t *out_downscaled_rgb16);

int render_area_average_downscale_thumnail_from_prepared_rgb16(
    int frame_index,
    int raw_w,
    int raw_h,
    int downscale_factor,
    int cpu_cores,
    processingObject_t *analysis_processing,
    const processingObject_t *prepared_levels_processing,
    const mlv_processed_thumbnail_settings_t *settings,
    const uint16_t *downscaled_rgb16,
    unsigned char *out_buffer);

/* Thumbnail Creation with full debayer and downscale, before color processing */
void get_area_average_downscale_raw_thumnail(mlvObject_t *video, int frame_index, int downscale_factor, unsigned char *out_buffer);

/* Fast subsampled RAW thumbnail (2x2 Bayer quad per downscaled cell, no full-res debayer) for brightness probing */
void get_fast_subsampled_raw_thumbnail(mlvObject_t *video, int frame_index, int downscale_factor, unsigned char *out_buffer);

#endif
