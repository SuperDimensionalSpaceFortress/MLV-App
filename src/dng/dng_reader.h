/*
 * CinemaDNG sequence reader.
 *
 * MLV-App historically only WROTE CinemaDNG (see src/dng/dng.c). This module
 * is the inverse: it parses a single .dng file's TIFF/EP IFD (per the layout
 * produced by dng.c) to recover geometry / calibration metadata, and decodes a
 * frame's bayer payload (uncompressed bit-packed strip OR LJ92 lossless-JPEG)
 * into a uint16 bayer buffer that is byte-for-byte equivalent to what the MLV
 * raw path yields post bit-unpack / LJ92-decode.
 *
 * It additionally enumerates a folder of .dng/.DNG files in natural sort order
 * so a sequence can be played back as a clip. The actual per-frame decode is
 * delegated to the existing reusable codec helpers in dng.c
 * (dng_decompress_image) and lj92 so no demosaic / processing code is
 * reinvented -- the decoded bayer frame is fed straight into the existing
 * AMaZE / processing / display pipeline.
 *
 * This module has NO dependency on Qt or mlvObject_t; it is plain C so it can
 * be reused headlessly (e.g. by a future batch path).
 */

#ifndef _dng_reader_h
#define _dng_reader_h

#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* TIFF Compression tag values a reader keys on (mirrors dng_tag_values.h). */
#define DNG_READER_COMPRESSION_NONE 1  /* packed-bigendian bayer strip      */
#define DNG_READER_COMPRESSION_LJ92 7  /* LJ92 lossless-JPEG bayer stream   */

/* Per-file metadata recovered from one DNG's IFD0 (+ a couple EXIF tags). */
typedef struct
{
    int      valid;            /* 1 once parsed OK                          */

    uint32_t width;            /* tcImageWidth (256)                        */
    uint32_t height;           /* tcImageLength (257)                       */
    uint16_t bits_per_sample;  /* tcBitsPerSample (258)                     */
    uint16_t compression;      /* tcCompression (259): 1 = none, 7 = LJ92   */
    uint32_t rows_per_strip;   /* tcRowsPerStrip (278), one full-frame strip */

    uint64_t strip_offset;     /* tcStripOffsets (273) -- byte pos of strip */
    uint64_t strip_byte_count; /* tcStripByteCounts (279) -- strip length   */

    uint32_t cfa_pattern;      /* packed 2x2 (default RGGB = 0x02010100)    */

    int32_t  black_level;      /* tcBlackLevel (50714)                      */
    int32_t  white_level;      /* tcWhiteLevel (50717)                      */
    int      has_active_area;
    int32_t  active_area[4];   /* tcActiveArea (50829): y1,x1,y2,x2         */
    int      has_default_crop_origin;
    uint32_t default_crop_origin[2]; /* tcDefaultCropOrigin: x,y             */
    int      has_default_crop_size;
    uint32_t default_crop_size[2];   /* tcDefaultCropSize: width,height      */

    /* Color science (each as 9 signed rationals -> stored as int*2 num/den
     * pairs exactly like camid expects: [num,den, num,den, ...]).
     * has_* is 0 when the tag was absent in the file. */
    int      has_color_matrix1;
    int32_t  color_matrix1[18];
    int      has_color_matrix2;
    int32_t  color_matrix2[18];
    int      has_forward_matrix1;
    int32_t  forward_matrix1[18];
    int      has_forward_matrix2;
    int32_t  forward_matrix2[18];

    int      has_as_shot_neutral; /* tcAsShotNeutral (50728): 3 rationals  */
    int32_t  as_shot_neutral[6];  /* [num,den]*3 for R,G,B                 */

    int      has_default_scale;   /* tcDefaultScale (50718): X and Y scale */
    int32_t  default_scale[4];    /* [x_num,x_den,y_num,y_den]             */
    int      has_frame_rate;      /* tcFrameRate (51044): signed rational  */
    int32_t  frame_rate[2];       /* [frames_per_second numerator,denom]    */
    int      has_baseline_exposure;
    int32_t  baseline_exposure[2]; /* tcBaselineExposure signed rational    */
    int      has_baseline_exposure_offset;
    int32_t  baseline_exposure_offset[2];

    /* EXIF metadata from the nested ExifIFD. */
    int      has_iso;
    int32_t  iso;              /* tcISOSpeedRatings (34855)                 */

    char     camera_model[64];        /* tcModel                              */
    char     unique_camera_model[64]; /* tcUniqueCameraModel                  */
} dng_frame_info_t;

#define DNG_WB_FIT_CACHE_SLOTS 64

typedef struct
{
    uint8_t valid;     /* 1 once populated */
    uint8_t ok;        /* 1 iff WB fit succeeded */
    int16_t temp;      /* Kelvin [2000..10000] */
    int16_t tint;      /* receipt tint [-100..100] */
    double neutral[3]; /* exact AsShotNeutral key validated on hit */
} dng_frame_wb_cache_entry_t;

typedef struct
{
    int    valid;
    int    ok;
    double neutral[3];
    int    temp;
    int    tint;
} dng_wb_fit_cache_entry_t;

/* A whole enumerated folder of DNG frames. */
typedef struct
{
    char **  paths;     /* paths[i] = absolute/relative path to frame i     */
    uint32_t count;     /* number of frames                                 */
    dng_frame_info_t info; /* metadata from frame 0 (assumed homogeneous)   */
    void *   wb_fit_mutex; /* dedicated pthread_mutex_t* for single-flight WB fits */
    int      frame0_wb_fitted;  /* 1 once frame 0's (kelvin, tint) are cached */
    int      frame0_wb_ok;      /* 1 iff frame 0's WB fit succeeded           */
    int      frame0_wb_temp;    /* cached Kelvin [2000..10000] for frame 0    */
    int      frame0_wb_tint;    /* cached receipt tint [-100..100] for frame 0 */
    dng_frame_wb_cache_entry_t * frame_wb_cache; /* lazy [count] cache, never evicts */
    dng_wb_fit_cache_entry_t wb_fit_cache[DNG_WB_FIT_CACHE_SLOTS];
    uint32_t wb_fit_cache_next;   /* round-robin eviction cursor              */
    uint64_t wb_fit_cache_hits;   /* cache hits (telemetry / test verification) */
    uint64_t wb_fit_cache_misses; /* cache misses (actual WB fits run)        */
} dng_sequence_t;

/* Every function below that reads a file or decodes a strip returns DNG_STOPPED
 * (dng.h, non-zero) when the analysis budget of the calling thread ended it, and
 * another non-zero value for an error of the file. */

/* Parse a single DNG file's IFD0 into *out. Returns 0 on success, non-zero on
 * error (not a DNG / unreadable / unsupported). Does NOT decode pixels. */
int dng_reader_parse_file(const char * path, dng_frame_info_t * out);

/* Return non-zero only when [offset, offset + length) is wholly contained in
 * an extent of extent_size bytes.  Kept public so hostile TIFF offset tests
 * exercise the exact predicate used by the parser. */
int dng_reader_range_fits(uint64_t offset, uint64_t length, size_t extent_size);

/* Enumerate *.dng / *.DNG in dirPath (natural sorted), parse frame 0's IFD,
 * and fill *seq. Returns 0 on success. On success the caller owns seq and must
 * call dng_sequence_free(). Returns non-zero (and leaves seq zeroed) if the
 * folder has no readable DNG frames. */
int dng_sequence_open(const char * dirPath, dng_sequence_t * seq);

/* Free the path list held by a sequence (does not free seq itself). */
void dng_sequence_free(dng_sequence_t * seq);

/* Per-frame dynamic metadata tags carried by CinemaDNG sequences (e.g. Dynamic
 * Look Assist exports) that may legitimately vary from frame 0. */
typedef struct
{
    int     valid;
    int     has_as_shot_neutral;
    int32_t as_shot_neutral[6];
    int     has_baseline_exposure;
    int32_t baseline_exposure[2];
    int     has_baseline_exposure_offset;
    int32_t baseline_exposure_offset[2];
} dng_frame_dynamic_meta_t;

/* Decode frame `index` of an opened sequence into `out16` (caller-allocated,
 * must hold width*height uint16). Returns 0 on success, non-zero on error.
 * The output is a row-major uint16 bayer frame (values in the low bits at
 * bits_per_sample), identical in layout to getMlvRawFrameUint16's output. */
int dng_sequence_get_bayer16(const dng_sequence_t * seq, uint32_t index, uint16_t * out16);

/* Decode frame `index` into `out16` and optionally populate *metaOut with that
 * frame's validated per-frame dynamic tags (AsShotNeutral / BaselineExposure). */
int dng_sequence_get_bayer16_with_meta(const dng_sequence_t * seq,
                                       uint32_t index,
                                       uint16_t * out16,
                                       dng_frame_dynamic_meta_t * metaOut);

/* Parse and validate frame `index`'s per-frame dynamic tags against seq->info
 * without decoding the pixel strip. Returns 0 on success, non-zero on error. */
int dng_sequence_get_frame_meta(const dng_sequence_t * seq,
                                uint32_t index,
                                dng_frame_dynamic_meta_t * out);

/* Lower-level: decode an already-read strip blob. `info` describes geometry /
 * compression. `strip` / `strip_size` are the raw bytes read from the file at
 * info->strip_offset. Exposed for reuse / testing. Returns 0 on success. */
int dng_reader_decode_strip(const dng_frame_info_t * info,
                            const uint8_t * strip, size_t strip_size,
                            uint16_t * out16);

/* Validate a parsed strip against the retained file extent before allocation.
 * Exposed for hostile sizing tests; returns 0 and writes count+4 on success. */
int dng_reader_strip_allocation_size(const dng_frame_info_t * info,
                                     uint64_t file_size,
                                     size_t * allocation_size);

/* Reject per-frame processing metadata drift that would otherwise be decoded
 * into buffers and calibration state derived from frame zero. Strip offsets,
 * byte counts and compression may vary per frame; geometry/CFA/range may not. */
int dng_reader_processing_metadata_matches(const dng_frame_info_t * expected,
                                           const dng_frame_info_t * candidate);

/* Sequence-frame compatibility check used when reading per-frame Bayer data
 * from a CinemaDNG folder (dng_sequence_get_bayer16). Keeps all geometry,
 * bit-depth, CFA, black/white level, color-matrix, crop, scale, frame-rate,
 * ISO, and camera checks strict while permitting per-frame AsShotNeutral and
 * BaselineExposure / BaselineExposureOffset differences per the CinemaDNG spec. */
int dng_reader_sequence_frame_compatible(const dng_frame_info_t * expected,
                                         const dng_frame_info_t * candidate);

#ifdef __cplusplus
}
#endif

#endif /* _dng_reader_h */
