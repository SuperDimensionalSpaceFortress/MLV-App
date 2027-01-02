#ifndef _raw_processing_
#define _raw_processing_

#include <stdint.h>

#include "processing_object.h"
#include "filter/filter.h"

/* Intitialises a 'processing object' which is a structure 
 * that makes it easy to contol all the processing */
processingObject_t * initProcessingObject();
/* Opposite of the first fucntion */
void freeProcessingObject(processingObject_t * processing);
/* Clone enough processing state for isolated analysis routines that mutate WB/search tables. */
processingObject_t * processingCloneForAnalysis(const processingObject_t * processing);
/* Deep clone for per-frame CPU render overrides (e.g. Dynamic Look Assist):
 * extends processingCloneForAnalysis by also cloning vignette_mask / vignette_end
 * and gradient_mask so CPU preview matches rendered export 1:1. Free with processingFreeClone(). */
processingObject_t * processingCloneForRenderOverride(const processingObject_t * processing);
void processingFreeClone(processingObject_t * processing);


/* Set processing gamut */
void processingSetGamut(processingObject_t * processing, int gamut);
int processingGetGamut(processingObject_t * processing);
/* Luma weights (rgb_to_Y) for a colour gamut: the second row of the inverse of
 * the gamut's RGB->XYZ matrix, matching the per-gamut derivation in the main
 * processing loop. Lets the GPU preview config use gamut-correct gamut-
 * compression weights instead of assuming Rec709. Explicit C linkage so the C++
 * GPU-preview TU (which includes this header without an extern "C" wrap and is
 * the only one that calls a raw_processing function directly) resolves the C
 * symbol that raw_processing.c (compiled as C) actually exports. */
#ifdef __cplusplus
extern "C" {
#endif
void processingGamutRgbToY(int colour_gamut, double out_rgb_to_Y[3]);
/* AgX compressed-gamut matrix (forward) and its inverse, for the GPU preview
 * port of the AgX stage. Computed in the engine TU (where the file-scope
 * agx_compressed_matrix and invertMatrix live) so the C++ TU never references
 * the engine global directly. */
void processingAgxMatrices(double out_forward[9], double out_inverse[9]);
int processingHasShadowsHighlightsAdjustments(const processingObject_t * processing);
/* Nonzero when the CPU route (direct8 kernel when direct8Route != 0, else the
 * generic 16-bit loop) clamps + truncates the WB-matrix output to uint16 before
 * the camera matrix. See the definition for the exact predicates. Inside the
 * extern "C" block because the GPU-preview TU calls it. */
int processingCpuRoutePreCameraClamps(const processingObject_t * processing, int direct8Route);
int processingGetShadowsHighlightsBlurData(const processingObject_t * processing,
                                           const uint16_t ** data,
                                           int * width,
                                           int * height,
                                           int * curveIndexMask);
/* Monotonic globally-unique generation bumped atomically whenever this
 * processingObject_t's S/H blur (full-res or quarter-res) is recomputed.
 * Callers reading blur data and generation (e.g., gpuPreviewProcessingAttachFrameState)
 * must serialize with blur recomputation on the same processingObject_t. */
uint64_t processingGetShadowsHighlightsBlurGeneration(const processingObject_t * processing);
int processingRefreshShadowsHighlightsBlurFromRgb16(processingObject_t * processing,
                                                    uint16_t * inputImage,
                                                    int width,
                                                    int height,
                                                    int threads,
                                                    int forceExportPolicy);
/* PLAYBACK-SH-OFF-CPU-PATH-1: quarter-res shadows/highlights frame state.
 * Eligible only in the standard x1 playback-preview lane (preview mode on,
 * aggressive off, scale 1, quarter-res RBF lane taken) for width and height
 * that are multiples of 4, unless MLVAPP_DISABLE_SH_QUARTER_FRAME_STATE is set.
 * The refresh computes, straight from the Bayer frame, exactly the RBF output
 * that debayerBasicU16 + processingRefreshShadowsHighlightsBlurFromRgb16(.., 0)
 * compute in that lane, and stops before the two upsample stages; it applies
 * debayerBasicU16's in-place bitShift to bayer. Returns 0 (state untouched,
 * use the full-res path) when not eligible. The expander runs the lane's two
 * upsample stages, so expand(quarter) is bit-identical to the full-res blur. */
int processingShadowsHighlightsQuarterFrameStateEligible(int width, int height);
int processingRefreshShadowsHighlightsQuarterBlurFromBayer16(processingObject_t * processing,
                                                             uint16_t * bayer,
                                                             int width,
                                                             int height,
                                                             int threads,
                                                             int bitShift);
int processingGetShadowsHighlightsQuarterBlurData(const processingObject_t * processing,
                                                  const uint16_t ** data,
                                                  int * quarterWidth,
                                                  int * quarterHeight,
                                                  int * frameWidth,
                                                  int * frameHeight);
int processingExpandShadowsHighlightsQuarterBlur(const uint16_t * quarter,
                                                 int quarterWidth,
                                                 int quarterHeight,
                                                 uint16_t * output,
                                                 int frameWidth,
                                                 int frameHeight,
                                                 int threads);
/* CPU-PLAYBACK-PREP-WORKER-BUILD-1: the shadows/highlights quarter lane's own
 * integer RGB16 box reduction (factor 2: one 2x2 box; factor 4: two 2x2 box
 * stages), exported for the CPU playback prep worker's reduced-scale path.
 * dst is (src_w / factor) x (src_h / factor). Returns 0 for any other factor
 * or for dims not divisible by it. */
int processingRgbU16BoxDownsample(const uint16_t * src,
                                  uint16_t * dst,
                                  int src_w,
                                  int src_h,
                                  int factor,
                                  int threads);
/* One 2x bilinear upsample stage of processingExpandShadowsHighlightsQuarterBlur
 * (the same function, not a copy): quarter -> half for the x2 reduced path. */
int processingRgbU16Upsample2xBilinear(const uint16_t * src,
                                       int src_w,
                                       int src_h,
                                       uint16_t * dst,
                                       int dst_w,
                                       int dst_h,
                                       int threads);
/* Test seams: process-global call counts (not timings). */
unsigned long processingDebugFullInitCount(void);        /* initProcessingObject() calls */
unsigned long processingDebugFinalMatrixPrintCount(void); /* processing_update_matrices printMatrix call site */
unsigned long processingDebugGammaTableFillCount(void);         /* pre_calc_gamma fills */
unsigned long processingDebugGammaGradientTableFillCount(void); /* pre_calc_gamma_gradient fills */
#ifdef __cplusplus
}
#endif
#define GAMUT_Rec709 0
#define GAMUT_Rec2020 1
#define GAMUT_ACES_AP0 2
#define GAMUT_AdobeRGB 3
#define GAMUT_ProPhotoRGB 4
#define GAMUT_XYZ 5
#define GAMUT_AlexaWideGamutRGB 6
#define GAMUT_SonySGamut3 7
#define GAMUT_DavinciWideGamut 8
#define GAMUT_ACES_AP1 9
#define GAMUT_Canon_Cinema 10
#define GAMUT_PanasonivV 11


/* Tonemapping function, really this can be a tonemapping function, a log
 * function or any other gamma or transfer function */
void processingSetTonemappingFunction(processingObject_t * processing, int function);
int processingGetTonemappingFunction(processingObject_t * processing);
/* Set transfer funtion in old way */
void processingSetGammaAndTonemapping(processingObject_t * processing, double gamma, int tonemapping);
#define TONEMAP_None 0
#define TONEMAP_Reinhard 1
#define TONEMAP_Tangent 2
#define TONEMAP_AlexaLogC 3
#define TONEMAP_CineonLog 4
#define TONEMAP_SonySLog 5
#define TONEMAP_sRGB 6
#define TONEMAP_Rec709 7
#define TONEMAP_HLG 8
#define TONEMAP_DavinciIntermediate 9
#define TONEMAP_Reinhard_3_5 10 /* Reinhard 3/5 */
#define TONEMAP_CanonLog 11
#define TONEMAP_PanasonicVLog 12


/* Transfer funciton, the correct version of "Gamma" or "Log" */
int processingSetTransferFunction(processingObject_t * processing, char * function); /* Nonzero return value = Failure, transfer function unchanged */
char * processingGetTransferFunction(processingObject_t * processing); /* Read */


/* why does gradient have a gamma  */
void processingSetGamma(processingObject_t * processing, double gammaValue);
#define processingGetGamma(processing) (processing)->gamma_power
void processingSetGammaGradient(processingObject_t * processing, double gammaValue);



/* Set one of default image profiles */
void processingSetImageProfile(processingObject_t * processing, int imageProfile);
/* INAPP-BATCH-SPLIT-A-ENGINE-1 (sol r8b A4): the row counts of default_image_profiles and colour_gamuts, so the
 * valid arguments are 0..count-1. processingSetImageProfile and processingSetGamut index those tables without a
 * check; a caller holding an index from outside the program (a receipt) checks it against these first.
 * Explicit C linkage: C++ files include this header both with and without an extern "C" wrap. */
#ifdef __cplusplus
extern "C" {
#endif
int processingGetImageProfileCount(void);
int processingGetGamutCount(void);
#ifdef __cplusplus
}
#endif
/* imageProfile argument options: */
#define PROFILE_STANDARD    0   /* Gamma Corrected */
#define PROFILE_TONEMAPPED  1   /* Gamma Corrected + Tonemapped */
#define PROFILE_FILM        2   /* Gamma Corrected + inverse tangent tonemap */
#define PROFILE_ALEXA_LOG   3   /* Alexa log (A form of Log-C) */
#define PROFILE_CINEON_LOG  4   /* Cineon Log */
#define PROFILE_SONY_LOG_3  5   /* Sony S-Log 3 */
#define PROFILE_LINEAR      6   /* Linear, idk who would want this */
#define PROFILE_SRGB        7	/* sRGB */
#define PROFILE_REC709      8	/* Rec. 709 (HDTV) */
#define PROFILE_DWG_INT     9   /* Davinci Wide Gamut Intermediate */
#define PROFILE_FUJI_FLOG   10   /* Fujifilm F-log */
#define PROFILE_CANON_LOG   11   /* Canon Log */


/* Process a RAW frame with settings from a processing object
 * - image must be debayered and RGB plz + thx! */
void applyProcessingObject( processingObject_t * processing, 
                            int imageX, int imageY, 
                            uint16_t * __restrict inputImage, 
                            uint16_t * __restrict outputImage,
                            int threads, int imageChanged, uint64_t frameIndex );
int processingCanUseDirect8BitOutput(const processingObject_t * processing);
const char * processingGetDirect8IncompatibilityReason(const processingObject_t * processing);
/* Nonzero when the runtime dispatcher selected the AVX2+FMA variant of the
 * direct processed8 fast path. Probes CPU features and the MLVAPP_DISABLE_AVX2
 * kill switch on first call. */
int processingFastPathAvx2Active(void);
/* Nonzero when the runtime dispatcher selected the hand-tuned AVX2 + FMA
 * intrinsics variant of the direct processed8 fast path. The intrinsics
 * variant is now the default on AVX2+FMA hosts; set
 * MLVAPP_DISABLE_AVX2_INTRIN_DIRECT8=1 to keep the autovec AVX2 variant.
 * Still subject to MLVAPP_DISABLE_AVX2 and CPU feature support. */
int processingFastPathAvx2IntrinActive(void);
void processingResetLastTimingTelemetry(void);
void processingSetPlaybackPreviewMode(int enabled);
int processingPlaybackPreviewModeEnabled(void);
void processingSetPlaybackAggressivePreviewMode(int enabled);
int processingPlaybackAggressivePreviewModeEnabled(void);
void processingSetPlaybackPreviewScaleFactor(int scaleFactor);
int processingPlaybackPreviewScaleFactor(void);
void processingResetShadowsHighlightsProbeModeCacheForTesting(void);
void processingResetShadowsHighlightsQuarterresEnvCacheForTesting(void);
int processingRgbU16UpsampleExact2xMatchesGenericForTesting(const uint16_t * src,
                                                            int src_w,
                                                            int src_h,
                                                            int threads);
int processingRgbU16DownsampleExact4xMatchesTwoStepForTesting(const uint16_t * src,
                                                              int src_w,
                                                              int src_h,
                                                              int threads);
void applyProcessingObject8( processingObject_t * processing,
                             int imageX, int imageY,
                             uint16_t * __restrict inputImage,
                             uint8_t * __restrict outputImage,
                             int threads, int imageChanged, uint64_t frameIndex );
double processingGetLastSetupMilliseconds(void);
double processingGetLastShadowsHighlightsPrepMilliseconds(void);
double processingGetLastShadowsHighlightsResizeMilliseconds(void);
double processingGetLastShadowsHighlightsCopyMilliseconds(void);
double processingGetLastShadowsHighlightsFilterMilliseconds(void);
double processingGetLastShadowsHighlightsFilterFullresMilliseconds(void);
double processingGetLastShadowsHighlightsFilterHalfresDownsampleMilliseconds(void);
double processingGetLastShadowsHighlightsFilterHalfresRbfMilliseconds(void);
double processingGetLastShadowsHighlightsFilterHalfresUpsampleMilliseconds(void);
double processingGetLastShadowsHighlightsFilterQuarterresDownsampleMilliseconds(void);
double processingGetLastShadowsHighlightsFilterQuarterresRbfMilliseconds(void);
double processingGetLastShadowsHighlightsFilterQuarterresUpsampleMilliseconds(void);
int processingGetLastShadowsHighlightsQuarterresPathTakenForTesting(void);
int processingGetAggressiveX2ShadowsHighlightsQuarterresCacheForTesting(void);
int processingGetLastShadowsHighlightsQuarterresDownsampleCompletedForTesting(void);
int processingGetLastShadowsHighlightsQuarterresRbfCompletedForTesting(void);
int processingGetLastShadowsHighlightsQuarterresUpsampleCompletedForTesting(void);
int processingGetLastShadowsHighlightsHalfresDownsampleCompletedForTesting(void);
int processingGetLastShadowsHighlightsHalfresRbfCompletedForTesting(void);
int processingGetLastShadowsHighlightsHalfresUpsampleCompletedForTesting(void);
int processingGetLastShadowsHighlightsFullresCompletedForTesting(void);
int processingGetLastShadowsHighlightsPrepRunCountForTesting(void);
int processingGetLastShadowsHighlightsFilterRunCountForTesting(void);
double processingGetLastShadowsHighlightsRbfTotalMilliseconds(void);
double processingGetLastShadowsHighlightsRbfBoundaryMilliseconds(void);
double processingGetLastShadowsHighlightsRbfRangeTableMilliseconds(void);
double processingGetLastShadowsHighlightsRbfLeftMilliseconds(void);
double processingGetLastShadowsHighlightsRbfRightMilliseconds(void);
double processingGetLastShadowsHighlightsRbfHorizontalAverageMilliseconds(void);
double processingGetLastShadowsHighlightsRbfVerticalDownMilliseconds(void);
double processingGetLastShadowsHighlightsRbfVerticalUpFirstLineMilliseconds(void);
double processingGetLastShadowsHighlightsRbfVerticalUpBodyMilliseconds(void);
double processingGetLastShadowsHighlightsRbfVerticalUpBodyDiffMilliseconds(void);
double processingGetLastShadowsHighlightsRbfVerticalUpBodyStoreMilliseconds(void);
double processingGetLastShadowsHighlightsRbfVerticalUpBodyStoreFactorMilliseconds(void);
double processingGetLastShadowsHighlightsRbfVerticalUpBodyStoreColorMilliseconds(void);
double processingGetLastShadowsHighlightsRbfVerticalUpBodyStoreColorSrcMilliseconds(void);
double processingGetLastShadowsHighlightsRbfVerticalUpBodyStoreColorPrevMilliseconds(void);
double processingGetLastShadowsHighlightsRbfVerticalUpBodyStoreColorAssignMilliseconds(void);
double processingGetLastShadowsHighlightsRbfVerticalUpMilliseconds(void);
double processingGetLastShadowsHighlightsRbfOutputMilliseconds(void);
double processingGetLastHighestGreenMilliseconds(void);
double processingGetLastCoreMilliseconds(void);
double processingGetLastDenoiseMilliseconds(void);
double processingGetLastRbfMilliseconds(void);
double processingGetLastCaMilliseconds(void);
double processingGetLastChromaMilliseconds(void);
double processingGetLastSharpenMilliseconds(void);
double processingGetLastGrainMilliseconds(void);
double processingGetLastCoreLevelsMilliseconds(void);
double processingGetLastCoreColorMilliseconds(void);
double processingGetLastCoreColorMainMilliseconds(void);
double processingGetLastCoreColorGradientMilliseconds(void);
double processingGetLastCoreColorMainPreludeMilliseconds(void);
double processingGetLastCoreColorMainPreludeVignetteMilliseconds(void);
double processingGetLastCoreColorMainPreludeCreativeMilliseconds(void);
double processingGetLastCoreColorMainPreludeCreativeShadowsMilliseconds(void);
double processingGetLastCoreColorMainPreludeCreativeContrastMilliseconds(void);
double processingGetLastCoreColorMainPreludeWbMilliseconds(void);
double processingGetLastCoreColorMainPreludeWbMatrixMilliseconds(void);
double processingGetLastCoreColorMainPreludeWbMatrixRMilliseconds(void);
double processingGetLastCoreColorMainPreludeWbMatrixGMilliseconds(void);
double processingGetLastCoreColorMainPreludeWbMatrixBMilliseconds(void);
double processingGetLastCoreColorMainPreludeWbGradientMatrixMilliseconds(void);
double processingGetLastCoreColorMainPreludeWbExposureMilliseconds(void);
double processingGetLastCoreColorMainPreludeWbGamutMilliseconds(void);
double processingGetLastCoreColorMainPreludeWbReconMilliseconds(void);
double processingGetLastCoreColorCamMilliseconds(void);
double processingGetLastCoreColorCamMainMilliseconds(void);
double processingGetLastCoreColorCamGradientMilliseconds(void);
double processingGetLastCoreColorCamWbMilliseconds(void);
double processingGetLastCoreColorCamWbMatrixMilliseconds(void);
double processingGetLastCoreColorCamWbGamutMilliseconds(void);
double processingGetLastCoreColorCamWbDesatMilliseconds(void);
double processingGetLastCoreColorCamAgxMilliseconds(void);
double processingGetLastCoreColorCamAgxClipMilliseconds(void);
double processingGetLastCoreColorCamAgxClipNegRCount(void);
double processingGetLastCoreColorCamAgxClipNegGCount(void);
double processingGetLastCoreColorCamAgxClipNegBCount(void);
double processingGetLastCoreColorCamAgxMatrixMilliseconds(void);
double processingGetLastCoreColorCamAgxMatrixRMilliseconds(void);
double processingGetLastCoreColorCamAgxMatrixGMilliseconds(void);
double processingGetLastCoreColorCamAgxMatrixBMilliseconds(void);
double processingGetLastCoreColorCamAgxMatrixRHiCount(void);
double processingGetLastCoreColorCamAgxMatrixGHiCount(void);
double processingGetLastCoreColorCamAgxMatrixBHiCount(void);
double processingGetLastCoreColorGammaMilliseconds(void);
double processingGetLastCoreColorGammaMainMilliseconds(void);
double processingGetLastCoreColorGammaGradientMilliseconds(void);
double processingGetLastCoreCreativeMilliseconds(void);
double processingGetLastCoreCreativeHueVsMilliseconds(void);
double processingGetLastCoreCreativeVibranceMilliseconds(void);
double processingGetLastCoreCreativeSaturationMilliseconds(void);
double processingGetLastCoreCreativeToningMilliseconds(void);
double processingGetLastCoreCreativeCurveMilliseconds(void);
double processingGetLastCoreCreativeGradationMilliseconds(void);
double processingGetLastCoreCreativeAgxInverseMilliseconds(void);
double processingGetLastCoreOutputMilliseconds(void);
double processingGetLastDirect8MatrixMilliseconds(void);
double processingGetLastDirect8GammaMilliseconds(void);
double processingGetLastDirect8CurvesMilliseconds(void);

/* This is for EXR output, works exactly the same as applyprocessing object,
 * except output is float and ready for EXR export. */
void processingGetFloatOutputForEXR( processingObject_t * processing, 
                                     int imageX, int imageY, 
                                     uint16_t * inputImage, 
                                     float * outputImage,
                                     int threads, int imageChanged, uint64_t frameIndex );


/* Enable/disable the filter module (filter/filter.h) */
#define processingEnableFilters(processing) processing->filter_on = 1
#define processingDisableFilters(processing) processing->filter_on = 0

/* Enable/disable the LUT module (lut3d.h) */
#define processingEnableLut(processing) processing->lut_on = 1
#define processingDisableLut(processing) processing->lut_on = 0

/* Setup LUT strength */
void processingSetLutStrength(processingObject_t *processing, uint8_t strength);

/* Highlights/shadows, input: -1.0 to +1.0 (show as -100 to +100) */
void processingSetHighlights(processingObject_t * processing, double value);
void processingSetShadows(processingObject_t * processing, double value);



/* Set contrast(S-curve really) - important: precalculates values, 
 * so don't do it manually, we r OOPing so hard right now */
void processingSetContrast( processingObject_t * processing, 
                            double DCRange,  /* Dark contrast range: 0.0 to 1.0 */
                            double DCFactor, /* Dark contrast strength: 0.0 to 8.0(any range really) */
                            double LCRange,  /* Light contrast range */
                            double LCFactor, /* Light contrast strength */ 
                            double lighten   /* 0-1 (for good highlight rolloff) */ );
void processingSetDCRange(processingObject_t * processing, double DCRange);
void processingSetDCFactor(processingObject_t * processing, double DCFactor);
void processingSetLCRange(processingObject_t * processing, double LCRange);
void processingSetLCFactor(processingObject_t * processing, double LCFactor);
void processingSetLightening(processingObject_t * processing, double lighten); /* RANGE IS 0.0-0.6 */
/* For getting info about contrast */
#define processingGetDCRange(processing) (processing)->dark_contrast_range
#define processingGetDCFactor(processing) (processing)->dark_contrast_factor
#define processingGetLCRange(processing) (processing)->light_contrast_range
#define processingGetLCFactor(processing) (processing)->light_contrast_factor
#define processingGetLightening(processing) (processing)->lighten



/* Set sharpening, 0.0-1.0 range */
void processingSetSharpening(processingObject_t * processing, double sharpen);
#define processingGetSharpening(processing) (processing)->sharpen
/* Set direction bias... 0=equal, -1=horizontal, 1=vertical */
void processingSetSharpeningBias(processingObject_t * processing, double bias);
#define processingGetSharpeningBias(processing) (processing)->sharpen_bias
/* Set sharpen masking, 0..100 */
#define processingSetSharpenMasking(processing, value) (processing)->sh_masking = (value)


/* 3-way correction, range of saturation and hue is 0.0-1.0 (Currently not doing anything) */
void processingSet3WayCorrection( processingObject_t * processing,
                                  double highlightHue, double highlightSaturation,
                                  double midtoneHue, double midtoneSaturation,
                                  double shadowHue, double shadowSaturation );


/* Enable/disable highlight reconstruction */
#define processingEnableChromaSeparation(processing) (processing)->cs_zone.use_cs = 1
#define processingDisableChromaSeparation(processing) (processing)->cs_zone.use_cs = 0
#define processingUsesChromaSeparation(processing) (processing)->cs_zone.use_cs /* A checking function */


/* Chroma blur - to enable it, you MUST enable chroma separation too. */
#define processingSetChromaBlurRadius(processing, radius) (processing)->cs_zone.chroma_blur_radius = (radius)
#define processingGetChromaBlurRadius(processing) (processing)->cs_zone.chroma_blur_radius

/* Denoiser */
#define processingSetDenoiserWindow(processing, window) (processing)->denoiserWindow = (window)
#define processingGetDenoiserWindow(processing) (processing)->denoiserWindow
#define processingSetDenoiserStrength(processing, strength) (processing)->denoiserStrength = (strength)
#define processingGetDenoiserStrength(processing) (processing)->denoiserStrength

#define processingSetRbfDenoiserLuma(processing, strength) (processing)->rbfDenoiserLuma = (strength)
#define processingGetRbfDenoiserLuma(processing) (processing)->rbfDenoiserLuma
#define processingSetRbfDenoiserChroma(processing, strength) (processing)->rbfDenoiserChroma = (strength)
#define processingGetRbfDenoiserChroma(processing) (processing)->rbfDenoiserChroma
#define processingSetRbfDenoiserRange(processing, strength) (processing)->rbfDenoiserRange = (strength)
#define processingGetRbfDenoiserRange(processing) (processing)->rbfDenoiserRange

/* Grain */
#define processingSetGrainStrength(processing, strength) (processing)->grainStrength = (strength)
#define processingSetGrainLumaWeight(processing, strength) (processing)->grainLumaWeight = (strength)

/* Vignette */
void processingSetVignetteStrength(processingObject_t * processing, int8_t value);
void processingSetVignetteMask(processingObject_t * processing, uint16_t width, uint16_t height, float radius, float shape, float xStretch, float yStretch);

/* Gradient */
void processingSetGradientMask(processingObject_t * processing, uint16_t width, uint16_t height, float x1, float y1, float x2, float y2 );
void processingSetGradientExposure(processingObject_t * processing, double value);
#define processingGetGradientExposure(processing) (processing)->gradient_exposure_stops
#define processingSetGradientEnable(processing, value) (processing)->gradient_enable = (value)
#define processingIsGradientEnabled(processing) (processing)->gradient_enable
/* Gradient simple contrast */
void processingSetSimpleContrastGradient(processingObject_t * processing, double value);
#define processingGetSimpleContrastGradient(processing) (processing)->gradient_contrast
/* Calculate gradient contrast exposure LUT */
void processing_update_contrast_curve_gradient(processingObject_t * processing);


/* Enable/disable highlight reconstruction */
#define processingEnableHighlightReconstruction(processing) (processing)->highlight_reconstruction = 1
#define processingDisableHighlightReconstruction(processing) (processing)->highlight_reconstruction = 0

/* Enable/disable creative adjustments when log active */
#define processingAllowCreativeAdjustments(processing) (processing)->allow_creative_adjustments = 1
#define processingDontAllowCreativeAdjustments(processing) (processing)->allow_creative_adjustments = 0
#define processingGetAllowedCreativeAdjustments(processing) ((processing)->allow_creative_adjustments)

/* Toning */
void processingSetToning(processingObject_t * processing, uint8_t r, uint8_t g, uint8_t b, uint8_t strength);

/* Use or not use camera matrix - compatibility mode */
#define processingUseCamMatrix(processing) (processing)->use_cam_matrix = 1
#define processingUseCamMatrixDanne(processing) (processing)->use_cam_matrix = 2
#define processingDontUseCamMatrix(processing) (processing)->use_cam_matrix = 0
#define processingGetUsedCamMatrix(processing) ((processing)->use_cam_matrix)

/* EXR mode */
#define processingEnableExr(processing) (processing)->exr_mode = 1
#define processingDisableExr(processing) (processing)->exr_mode = 0

/* AgX mode */
#define processingEnableAgX(processing) (processing)->AgX = 1
#define processingDisableAgX(processing) (processing)->AgX = 0

/* Set Camera RAW matrix (matrix A is for tungsten) */
void processingSetCamMatrix(processingObject_t * processing, double * camMatrix, double * camMatrixA);



/* Sets a processing object's Exposure: 0 = no adjustment */
void processingSetExposureStops(processingObject_t * processing, double exposureStops);
/* Gets a processing object's exposure value in stops */
#define processingGetExposureStops(processing) (processing)->exposure_stops

/* Set simple contrast */
void processingSetSimpleContrast(processingObject_t * processing, double value);
#define processingGetSimpleContrast(processing) (processing)->contrast
/* Set pivot */
void processingSetPivot(processingObject_t * processing, double value);
#define processingGetPivot(processing) (processing)->pivot
/* Calculate contrast exposure LUT */
void processing_update_contrast_curve(processingObject_t * processing);

/* Set clarity */
void processingSetClarity(processingObject_t * processing, double value);
#define processingGetClarity(processing) (processing)->clarity
/* Calculate contrast exposure LUT */
void processing_update_clarity_curve(processingObject_t * processing);

/* Set white balance by kelvin and/or tint value; Kelvin range: 2500-10000, tint -10 to +10 */
void processingSetWhiteBalance(processingObject_t * processing, double WBKelvin, double WBTint);
void processingSetWhiteBalanceKelvin(processingObject_t * processing, double WBKelvin);
void processingSetWhiteBalanceTint(processingObject_t * processing, double WBTint);
/* Fit a DNG AsShotNeutral triplet to the existing receipt Kelvin/tint model.
 * `neutral` is R,G,B and must be positive. Outputs use the GUI's exact units:
 * Kelvin 2000..10000 and integer tint -100..100. */
int processingWhiteBalanceControlsForAsShotNeutral(const double neutral[3],
                                                    int * wbTemp,
                                                    int * wbTint);
#define processingGetWhiteBalanceKelvin(processing) (processing)->kelvin
#define processingGetWhiteBalanceTint(processing) (processing)->wb_tint
/* Invert the nonlinear render tint stored in processing->wb_tint back to the
 * linear input tint scale [-10.0, +10.0] accepted by processingSetWhiteBalance(). */
double processingRenderTintToInputTint(double renderTint);
void processingFindWhiteBalance(processingObject_t * processing,
                                int imageX, int imageY,
                                uint16_t * __restrict inputImage,
                                int posX, int posY,
                                int *wbTemp, int *wbTint, int mode);
/* Look Assist auto-patch variant: additionally rejects partially/near-clipped neutral
 * highlights so clipped windows cannot slam auto-WB to 2300 K, while keeping manual
 * eyedropper clicks (processingFindWhiteBalance) unaffected on bright unclipped patches.
 * Returns 1 when a valid white-balance solution was found, 0 when the patch was rejected. */
int processingFindWhiteBalanceForAutoPatch(processingObject_t * processing,
                                           int imageX, int imageY,
                                           uint16_t * __restrict inputImage,
                                           int posX, int posY,
                                            int *wbTemp, int *wbTint, int mode);


/* RAW-LEVELS-BIT-DEPTH-SCALE-1: the one rule that brings a clip's black and white level to the 16-bit domain. The setter
 * below and the per-render check in video_mlv.c (mlv_compute_desired_processing_bw_levels) both use it, so the check expects
 * exactly what the setter stores. Any bit depth gives a shift of 0..16, and a scaled level above the limit saturates. The
 * limit is the largest float below 2^31, because black_level is a float that is also read as an int. The caller handles a
 * level below 0. */
#define PROCESSING_SCALED_LEVEL_MAX 2147483520
static inline double processingLevelScaleTo16Bit(int mlvBitDepth)
{
    const int bits_shift = (mlvBitDepth >= 16) ? 0 : (mlvBitDepth <= 0) ? 16 : 16 - mlvBitDepth;
    return (double)(1u << bits_shift);
}
static inline double processingSaturateScaledLevel(double level)
{
    return (level < (double)PROCESSING_SCALED_LEVEL_MAX) ? level : (double)PROCESSING_SCALED_LEVEL_MAX;
}
static inline double processingScaledBlackLevel(float mlvBlackLevel, int mlvBitDepth)
{
    return processingSaturateScaledLevel((double)mlvBlackLevel * processingLevelScaleTo16Bit(mlvBitDepth));
}
static inline int processingScaledWhiteLevel(int mlvWhiteLevel, int mlvBitDepth)
{
    /* Lowering white level a bit avoids pink grain in highlight reconstruction */
    return (int)processingSaturateScaledLevel((double)mlvWhiteLevel * processingLevelScaleTo16Bit(mlvBitDepth) * 0.993);
}

/* Black/white level set. A level below 0 leaves the stored one as it is. */
void processingSetBlackLevel(processingObject_t * processing, float mlvBlackLevel, int mlvBitDepth);
void processingSetWhiteLevel(processingObject_t * processing, int mlvWhiteLevel, int mlvBitDepth);
void processingSetBlackAndWhiteLevel(processingObject_t * processing,
                                      float mlvBlackLevel, int mlvWhiteLevel, int mlvBitDepth );

/* Get black/white level */
#define processingGetBlackLevel(processing) (processing)->black_level
#define processingGetWhiteLevel(processing) (processing)->white_level

/* Saturation setting: 1.0 = no saturation added, 0.0 = black and white ... */
void processingSetSaturation(processingObject_t * processing, double saturationFactor);
/* Get saturation - I don't see the use but maybe useful */
#define processingGetSaturation(processing) (processing)->saturation

/* Vibrance setting: 1.0 = no vibrance added, 0.0 = black and white ... */
void processingSetVibrance(processingObject_t * processing, double vibranceFactor);
/* Get vibrance */
#define processingGetVibrance(processing) (processing)->vibrance

/* Enable/disable tonemapping - DEPRECATED!!! (made private) */
#define processingEnableTonemapping(processing) processing_enable_tonemapping(processing)
#define processingDisableTonemapping(processing) processing_disable_tonemapping(processing)

/* Set transformation */
void processingSetTransformation(processingObject_t * processing, int transformation);

/* Set gradation curve. Returns 0 when the table was written (num < 2 writes the identity), nonzero when it was left as
 * it is: a knot the spline cannot use, a failed allocation or a spline error (EXPORT-PRORES-LOOK-ASSIST-1 r3). */
int processingSetGCurve(processingObject_t * processing, int num, float * pXin, float * pYin, uint8_t channel);

/* Set Hue vs. Luma curve */
void processingSetHueVsCurves(processingObject_t * processing, int num, float * pXin, float * pYin, uint8_t channel);

/* Set CA filter parameter */
#define processingSetCaDesaturate(processing, value) (processing)->ca_desaturate = (value)
#define processingSetCaRadius(processing, value) (processing)->ca_radius = (value)

/*
 *******************************************************************************
 * THE FOLLOWING FUNCTIONS ARE PRIVATE AND NO USE OUTSIDE OF raw_processing.c
 ******************************************************************************
 */

typedef struct {
    double levels_ms;
    double color_ms;
    double color_main_ms;
    double color_gradient_ms;
    double color_main_prelude_ms;
    double color_main_prelude_vignette_ms;
    double color_main_prelude_creative_ms;
    double color_main_prelude_creative_shadows_ms;
    double color_main_prelude_creative_contrast_ms;
    double color_main_prelude_wb_ms;
    double color_main_prelude_wb_matrix_ms;
    double color_main_prelude_wb_matrix_r_ms;
    double color_main_prelude_wb_matrix_g_ms;
    double color_main_prelude_wb_matrix_b_ms;
    double color_main_prelude_wb_gradient_matrix_ms;
    double color_main_prelude_wb_exposure_ms;
    double color_main_prelude_wb_gamut_ms;
    double color_main_prelude_wb_recon_ms;
    double color_cam_ms;
    double color_cam_main_ms;
    double color_cam_gradient_ms;
    double color_cam_wb_ms;
    double color_cam_wb_matrix_ms;
    double color_cam_wb_gamut_ms;
    double color_cam_wb_desat_ms;
    double color_cam_agx_ms;
    double color_cam_agx_clip_ms;
    double color_cam_agx_clip_neg_r_count;
    double color_cam_agx_clip_neg_g_count;
    double color_cam_agx_clip_neg_b_count;
    double color_cam_agx_matrix_ms;
    double color_cam_agx_matrix_r_ms;
    double color_cam_agx_matrix_g_ms;
    double color_cam_agx_matrix_b_ms;
    double color_cam_agx_matrix_r_hi_count;
    double color_cam_agx_matrix_g_hi_count;
    double color_cam_agx_matrix_b_hi_count;
    double color_gamma_ms;
    double color_gamma_main_ms;
    double color_gamma_gradient_ms;
    double creative_ms;
    double creative_hue_vs_ms;
    double creative_vibrance_ms;
    double creative_saturation_ms;
    double creative_toning_ms;
    double creative_curve_ms;
    double creative_gradation_ms;
    double creative_agx_inverse_ms;
    double output_ms;
} processing_core_timing_t;

/* Private function */
void apply_processing_object(processingObject_t * processing,
                              int imageX, int imageY,
                              uint16_t * __restrict inputImage,
                              uint16_t * __restrict outputImage,
                              uint16_t * __restrict blurImage,
                              uint16_t * __restrict gradientMask,
                              float *vignetteMask,
                              processing_core_timing_t * core_timing);

/* Index into the float[36000] hue-vs / luma-vs tables (processing_object.h) from
 * a scaled value (hue * 100 or V * 36000), truncated as before and clamped to the
 * last entry. V == 1 (any clipped highlight) or a hue_vs_luma boost past 1 used
 * to read luma_vs_saturation[36000] and beyond. NaN maps to 0. */
static inline int processingHueVsCurveIndex(double scaled)
{
    if( !(scaled > 0.0) ) return 0;
    if( scaled >= 35999.0 ) return 35999;
    return (int)scaled;
}

/* Pass frame buffer and do the transform on it */
void get_frame_transformed(processingObject_t * processing, uint16_t * frame_buf , uint16_t imageX, uint16_t imageY);

/* Useful info:
 * http://www.magiclantern.fm/forum/index.php?topic=19270
 * Thanks a1ex & g3gg0 */

typedef struct {
    processingObject_t * processing;
    int imageX, imageY;
    uint16_t * inputImage;
    uint16_t * outputImage;
    uint16_t * blurImage;
    uint16_t * gradientMask;
    float * vignetteMask;
    processing_core_timing_t * core_timing;
} apply_processing_parameters_t;

/* applyProcessingObject but with one argument for pthreading  */
void processing_object_thread(apply_processing_parameters_t * p);

/* Calculate shadow/hiughlight exposure LUT */
void processing_update_shadow_highlight_curve(processingObject_t * processing);

/* Adds contrast to a single pixel in a S-curvey way, 
 * input pixel must be 0.0 - 1.0 and a double float */
double add_contrast( double pixel,
                     double dark_contrast_range, 
                     double dark_contrast_factor, 
                     double light_contrast_range, 
                     double light_contrast_factor );

/* Enable/disable tonemapping */
void processing_enable_tonemapping(processingObject_t * processing);
void processing_disable_tonemapping(processingObject_t * processing);

/* Returns multipliers for white balance by (linearly) interpolating measured 
 * Canon values... stupidly simple, also range limited to 2500-10000 */
void get_kelvin_multipliers_rgb(double kelvin, double * multiplier_output);
void get_kelvin_multipliers_xyz(double T, double * RGB);

/* Calculates final_matrix, incorporating white balance, exposure and all the XYZ stuff */
void processing_update_matrices(processingObject_t * processing);
void processing_update_matrices_gradient(processingObject_t * processing);

/* Calculates green clip value, so highlight reconstruction can work */
void processing_update_highest_green(processingObject_t * processing);
void processing_update_highest_green_gradient(processingObject_t * processing);

/* Precalculates curve with contrast and colour correction */
void processing_update_curves(processingObject_t * processing);

/* Analyse dual iso frame to find highest green for highlight reconstruction */
void analyse_frame_highest_green(processingObject_t * processing,
                                  int imageX, int imageY,
                                  uint16_t * __restrict inputImage);

/* Pretty good function */
void hsv_to_rgb(double hue, double saturation, double value, double * rgb);

/* 3 way colour correction */
void colour_correct_3_way( double * rgb,
                           double h_hue, double h_sat,
                           double m_hue, double m_sat,
                           double s_hue, double s_sat );

/* Just a awful box blur right now */
void blur_image( uint16_t * __restrict in,
                 uint16_t * __restrict out,
                 int width, int height, int radius,
                 int do_r, int do_g, int do_b,
                 int start_y, int end_y );
/* JUst to be separate */
void convert_rgb_to_YCbCr(uint16_t * __restrict img, int32_t size, int32_t ** lut);
void convert_YCbCr_to_rgb(uint16_t * __restrict img, int32_t size, int32_t ** lut);

/* Tonemapping funtions */

/* Uncharted and Reinhard: http://filmicworlds.com/blog/filmic-tonemapping-operators/ */
double uncharted_tonemap(double x);
double UnchartedTonemap(double x);
double ReinhardTonemap(double x);
/* Inverse tangent based tonemap - interesting... filmmic? */
double TangentTonemap(double x);
float TangentTonemap_f(float x);
/* Canon C-Log: http://learn.usa.canon.com/app/pdfs/white_papers/White_Paper_Clog_optoelectronic.pdf */
double CanonCLogTonemap(double x); /* Not working right */
float CanonCLogTonemap_f(float x);
/* Calculate Alexa Log curve (iso 800 version), from here: http://www.vocas.nl/webfm_send/964 */
double AlexaLogCTonemap(double x);
float AlexaLogCTonemap_f(float x);
/* Cineon Log, formula from here: http://www.magiclantern.fm/forum/index.php?topic=15801.msg158145#msg158145 */
double CineonLogTonemap(double x);
float CineonLogTonemap_f(float x);
/* Sony S-Log3, from here: https://www.sony.de/pro/support/attachment/1237494271390/1237494271406/technical-summary-for-s-gamut3-cine-s-log3-and-s-gamut3-s-log3.pdf */
double SonySLogTonemap(double x);
float SonySLogTonemap_f(float x);
/* Davinci Intermediate Log, formula from here: https://documents.blackmagicdesign.com/InformationNotes/DaVinci_Resolve_17_Wide_Gamut_Intermediate.pdf?_v=1628751610000 */
double DavinciIntermediateTonemap(double x);
float DavinciIntermediateTonemap_f(float x);

/* Little image buffer 'class' for storing stuff that takes long to compute,
 * like blur (unused so far) */

#endif
