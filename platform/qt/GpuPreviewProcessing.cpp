#include "GpuPreviewProcessing.h"
#include "PlaybackBlurUploadSplit.h"

#include "../../src/processing/raw_processing.h"
#include "../../src/processing/ThreadExitCache.h"
#include "../../src/debug/StageTiming.h"
#include "../../src/batch/WorkerThreadCount.h"

#include <QElapsedTimer>
#include <QGuiApplication>
#include <QOffscreenSurface>
#include <QOpenGLContext>
#include <QOpenGLExtraFunctions>
#include <QOpenGLFramebufferObject>
#include <QOpenGLFramebufferObjectFormat>
#include <QOpenGLFunctions>
#include <QOpenGLShaderProgram>
#include <QOpenGLTexture>
#include <QSurfaceFormat>
#include <QVector2D>
#include <QVector3D>
#include <QtGlobal>

#include <algorithm>
#include <atomic>
#include <cfloat>
#include <chrono>
#include <cmath>
#include <cstring>
#include <limits>
#include <vector>
#include <omp.h>

#if (defined(__x86_64__) || defined(_M_X64) || defined(__i386__) || defined(_M_IX86)) \
    && (defined(__GNUC__) || defined(__clang__))
#include <immintrin.h>
#define MLVAPP_HAVE_POINTWISE_AVX2 1
#else
#define MLVAPP_HAVE_POINTWISE_AVX2 0
#endif

namespace
{
constexpr float kRec709RgbToY[3] = {
    0.2126729f,
    0.7151522f,
    0.0721750f
};
constexpr int kLutTextureEdge = 256;
constexpr GLfloat kQuadVertices[16] = {
    -1.0f,  1.0f, 0.0f, 1.0f,
     1.0f,  1.0f, 1.0f, 1.0f,
    -1.0f, -1.0f, 0.0f, 0.0f,
     1.0f, -1.0f, 1.0f, 0.0f,
};

bool envFlagEnabled(const QByteArray & value)
{
    if ( value.isEmpty() ) return false;

    const QByteArray normalized = value.trimmed().toLower();
    return normalized == "1"
        || normalized == "true"
        || normalized == "yes"
        || normalized == "on";
}

uint64_t fnv1a64_append(uint64_t hash, const void * data, size_t size)
{
    const uint8_t * bytes = static_cast<const uint8_t *>(data);
    for (size_t index = 0; index < size; ++index)
    {
        hash ^= bytes[index];
        hash *= 1099511628211ull;
    }
    return hash;
}

/* PLAYBACK-GL-PRESENT-SETUP-STALL-1: the per-group LUT digests only need to tell "moved"
 * from "did not move", so they take 8 bytes per step (about 8x cheaper than the
 * byte-wise FNV `signature` uses) and never feed `signature`. */
uint64_t lutGroupDigestAppend(uint64_t hash, const void * data, size_t size)
{
    const uint8_t * bytes = static_cast<const uint8_t *>(data);
    size_t index = 0;
    for (; index + sizeof(uint64_t) <= size; index += sizeof(uint64_t))
    {
        uint64_t word = 0;
        std::memcpy(&word, bytes + index, sizeof(word));
        hash = (hash ^ word) * 0x9E3779B97F4A7C15ull;
        hash ^= hash >> 32;
    }
    for (; index < size; ++index)
    {
        hash = (hash ^ bytes[index]) * 1099511628211ull;
    }
    /* Fold the length in, so an empty table and a missing one stay distinct from a
     * table of zeros. */
    hash = (hash ^ static_cast<uint64_t>(size)) * 0x9E3779B97F4A7C15ull;
    return hash ^ (hash >> 29);
}

uint64_t lutGroupDigestAppend(uint64_t hash, const QByteArray & bytes)
{
    return lutGroupDigestAppend(hash, bytes.constData(), static_cast<size_t>(bytes.size()));
}

template <typename T>
uint64_t lutGroupDigestAppendValue(uint64_t hash, const T & value)
{
    return lutGroupDigestAppend(hash, &value, sizeof(value));
}

void computeLutGroupDigests(GpuPreviewProcessingConfig & config)
{
    const uint64_t seed = 1469598103934665603ull;
    uint64_t * d = config.lutGroupDigests;
    for (int group = 0; group < GpuPreviewLutGroupCount; ++group) d[group] = seed;

    d[GpuPreviewLutGroupLevels] = lutGroupDigestAppend(d[GpuPreviewLutGroupLevels], config.levelsLut);

    uint64_t & matrix = d[GpuPreviewLutGroupMatrix];
    matrix = lutGroupDigestAppend(matrix, config.matrixLutR);
    matrix = lutGroupDigestAppend(matrix, config.matrixLutG);
    matrix = lutGroupDigestAppend(matrix, config.matrixLutB);

    uint64_t & matrixRaw = d[GpuPreviewLutGroupMatrixRaw];
    matrixRaw = lutGroupDigestAppend(matrixRaw, config.matrixLutRawR);
    matrixRaw = lutGroupDigestAppend(matrixRaw, config.matrixLutRawG);
    matrixRaw = lutGroupDigestAppend(matrixRaw, config.matrixLutRawB);

    d[GpuPreviewLutGroupGamma] = lutGroupDigestAppend(d[GpuPreviewLutGroupGamma], config.gammaLut);

    uint64_t & contrast = d[GpuPreviewLutGroupContrastCurve];
    contrast = lutGroupDigestAppendValue(contrast, config.applyInLoopContrast);
    contrast = lutGroupDigestAppend(contrast, config.inLoopContrastCurve);

    uint64_t & shCurve = d[GpuPreviewLutGroupShCurve];
    shCurve = lutGroupDigestAppendValue(shCurve, config.applyShadowsHighlights);
    shCurve = lutGroupDigestAppend(shCurve, config.shadowsHighlightsCurve);

    uint64_t & creative = d[GpuPreviewLutGroupCreative];
    creative = lutGroupDigestAppendValue(creative, config.applyCreativeCurves);
    creative = lutGroupDigestAppend(creative, config.contrastCurveLut);
    creative = lutGroupDigestAppend(creative, config.gradationLutY);
    creative = lutGroupDigestAppend(creative, config.gradationLutR);
    creative = lutGroupDigestAppend(creative, config.gradationLutG);
    creative = lutGroupDigestAppend(creative, config.gradationLutB);

    uint64_t & hueVs = d[GpuPreviewLutGroupHueVs];
    hueVs = lutGroupDigestAppendValue(hueVs, config.applyHueVs);
    hueVs = lutGroupDigestAppend(hueVs, config.hueVsHueCurve);
    hueVs = lutGroupDigestAppend(hueVs, config.hueVsSaturationCurve);
    hueVs = lutGroupDigestAppend(hueVs, config.hueVsLumaCurve);
    hueVs = lutGroupDigestAppend(hueVs, config.lumaVsSaturationCurve);

    uint64_t & lut3d = d[GpuPreviewLutGroupLut3d];
    lut3d = lutGroupDigestAppendValue(lut3d, config.applyLut);
    lut3d = lutGroupDigestAppendValue(lut3d, config.lut3d);
    lut3d = lutGroupDigestAppendValue(lut3d, config.lutDimension);
    lut3d = lutGroupDigestAppend(lut3d, config.lutDomainMin, sizeof(config.lutDomainMin));
    lut3d = lutGroupDigestAppend(lut3d, config.lutDomainMax, sizeof(config.lutDomainMax));
    lut3d = lutGroupDigestAppend(lut3d, config.lutCube);

    uint64_t & highestGreen = d[GpuPreviewLutGroupHighestGreen];
    highestGreen = lutGroupDigestAppendValue(highestGreen, config.highestGreen);
    highestGreen = lutGroupDigestAppendValue(highestGreen, config.gradientHighestGreen);

    uint64_t & highestGreenDiso = d[GpuPreviewLutGroupHighestGreenDiso];
    highestGreenDiso = lutGroupDigestAppendValue(highestGreenDiso, config.highestGreenDiso);
    highestGreenDiso = lutGroupDigestAppendValue(highestGreenDiso, config.gradientHighestGreenDiso);

    d[GpuPreviewLutGroupWbMatrix] = lutGroupDigestAppend(
        d[GpuPreviewLutGroupWbMatrix], config.properWbMatrix, sizeof(config.properWbMatrix));

    /* Everything else `signature` hashes. */
    uint64_t & other = d[GpuPreviewLutGroupOtherUniforms];
    other = lutGroupDigestAppendValue(other, config.useCameraMatrix);
    other = lutGroupDigestAppendValue(other, config.applyGamutCompression);
    other = lutGroupDigestAppendValue(other, config.sourceExposureStops);
    other = lutGroupDigestAppend(other, config.rgbToY, sizeof(config.rgbToY));
    other = lutGroupDigestAppendValue(other, config.applyToning);
    other = lutGroupDigestAppend(other, config.toningGain, sizeof(config.toningGain));
    other = lutGroupDigestAppendValue(other, config.applyVibrance);
    other = lutGroupDigestAppendValue(other, config.vibrance);
    other = lutGroupDigestAppendValue(other, config.applySaturation);
    other = lutGroupDigestAppendValue(other, config.saturation);
    other = lutGroupDigestAppendValue(other, config.sourceContrast);
    other = lutGroupDigestAppendValue(other, config.applyAgx);
    other = lutGroupDigestAppend(other, config.agxForward, sizeof(config.agxForward));
    other = lutGroupDigestAppend(other, config.agxInverse, sizeof(config.agxInverse));
    other = lutGroupDigestAppendValue(other, config.applyVignette);
    other = lutGroupDigestAppendValue(other, config.vignetteStrength);
    other = lutGroupDigestAppend(other, config.vignetteMask);
    other = lutGroupDigestAppendValue(other, config.shadowsHighlightsCurveIndexMask);
    other = lutGroupDigestAppendValue(other, config.lutIntensity);
    other = lutGroupDigestAppendValue(other, config.applyHighlightReconstruction);
    other = lutGroupDigestAppendValue(other, config.highlightReconDualIso);
    other = lutGroupDigestAppendValue(other, config.applyGradient);
    other = lutGroupDigestAppendValue(other, config.applyGradientContrast);
    other = lutGroupDigestAppend(other, config.gradientMatrixLutR);
    other = lutGroupDigestAppend(other, config.gradientMatrixLutG);
    other = lutGroupDigestAppend(other, config.gradientMatrixLutB);
    other = lutGroupDigestAppend(other, config.gradientGammaLut);
    other = lutGroupDigestAppend(other, config.gradientContrastCurve);
    other = lutGroupDigestAppendValue(other, config.applyChroma);
    other = lutGroupDigestAppendValue(other, config.chromaBlurRadius);
    other = lutGroupDigestAppendValue(other, config.applySharpen);
    other = lutGroupDigestAppendValue(other, config.sharpenA);
    other = lutGroupDigestAppendValue(other, config.sharpenX);
    other = lutGroupDigestAppendValue(other, config.sharpenY);
    other = lutGroupDigestAppendValue(other, config.applyMedian);
    other = lutGroupDigestAppendValue(other, config.medianWindow);
    other = lutGroupDigestAppendValue(other, config.medianStrength);
}

float clamp01(float value)
{
    return std::max(0.0f, std::min(1.0f, value));
}

float clamp16(float value)
{
    return std::max(0.0f, std::min(65535.0f, value));
}

float reinhardTonemap(float value)
{
    return (value < 0.0f) ? value : value / (1.0f + value);
}

float reinhardForColour(float value)
{
    return (value < 0.5f)
        ? value
        : (reinhardTonemap((value - 0.5f) / 0.5f) * 0.5f + 0.5f);
}

float reinhardForBlue(float value)
{
    return (value < 0.7f)
        ? value
        : (reinhardTonemap((value - 0.7f) / 0.3f) * 0.3f + 0.7f);
}

const uint16_t * lutValues(const QByteArray & bytes)
{
    return reinterpret_cast<const uint16_t *>(bytes.constData());
}

/* Cap for the unclamped diagonal-matrix LUT (see GpuPreviewProcessingConfig::
 * matrixLutRawR): 20 bits keeps the engine's (4R+11G+B) luma sum below 2^24, so
 * float32 on the GPU holds it exactly. */
constexpr int32_t kMatrixRawMax = (1 << 20) - 1;
/* A degenerate white balance (a tint far past the UI range) gives a NEGATIVE
 * green gain; the engine keeps the negative value in its luma sums and clamps
 * only the curve index and the final pixel, so the raw LUT is signed. The
 * texture stores raw + kMatrixRawBias (always >= 0). */
constexpr int32_t kMatrixRawMin = -(1 << 20);
constexpr int32_t kMatrixRawBias = 1 << 20;
constexpr int kMatrixLutBytes = static_cast<int>(65536u * sizeof(int32_t));

/* The engine's pre_calc_matrix[0|4|8][level] -- UNclamped, in 16-bit code
 * units. Falls back to the clamped uint16 LUT for a hand-built config that did
 * not fill the raw copy. */
int32_t matrixRawValue(const GpuPreviewProcessingConfig & config, int channel, int index)
{
    const QByteArray & raw = (channel == 0) ? config.matrixLutRawR
                           : (channel == 1) ? config.matrixLutRawG
                                            : config.matrixLutRawB;
    if ( raw.size() >= kMatrixLutBytes )
    {
        return reinterpret_cast<const int32_t *>(raw.constData())[index];
    }
    const QByteArray & clamped = (channel == 0) ? config.matrixLutR
                               : (channel == 1) ? config.matrixLutG
                                                : config.matrixLutB;
    if ( clamped.size() < static_cast<int>(65536u * sizeof(uint16_t)) )
    {
        return 0;
    }
    return static_cast<int32_t>(lutValues(clamped)[index]);
}

int levelIndexFromNormalized(float normalized)
{
    return std::max(0, std::min(65535, static_cast<int>(normalized * 65535.0f + 0.5f)));
}

uint16_t sampleLut(const QByteArray & lutBytes, float normalized)
{
    if ( lutBytes.size() < static_cast<int>(65536u * sizeof(uint16_t)) )
    {
        return 0;
    }

    const int index = std::max(0, std::min(65535,
        static_cast<int>(normalized * 65535.0f + 0.5f)));
    return lutValues(lutBytes)[index];
}

float sampleNormalizedLut(const QByteArray & lutBytes, float normalized)
{
    if ( lutBytes.size() < static_cast<int>(65536u * sizeof(uint16_t)) )
    {
        return 0.0f;
    }

    const int index = std::max(0, std::min(65535,
        static_cast<int>(normalized * 65535.0f + 0.5f)));
    return reinterpret_cast<const uint16_t *>(lutBytes.constData())[index] / 65535.0f;
}

/* Hue-vs / luma-vs creative curves are float[36000] in [-1,1]. The CPU
 * reference reads them directly; the GPU uploads each as an R32F texture and
 * samples by the same integer index, so both stay bit-aligned. The index is
 * clamped to [0,35999], as the engine's is (processingHueVsCurveIndex): V == 1.0
 * yields index 36000 and a hue_vs_luma boost past 1.0 more, which the engine
 * used to read past the end of luma_vs_saturation[] (fixed in
 * PLAYBACK-SEEK-RENDER-PARITY-1 r2). */
constexpr int kHueVsCurveSamples = 36000;

float sampleHueVsCurve(const QByteArray & curveBytes, int index)
{
    if ( curveBytes.size() < static_cast<int>(kHueVsCurveSamples * sizeof(float)) )
    {
        return 0.0f;
    }
    const int clamped = std::max(0, std::min(kHueVsCurveSamples - 1, index));
    return reinterpret_cast<const float *>(curveBytes.constData())[clamped];
}

/* In-loop simple-contrast factor: processing->contrast_curve is a double[65536]
 * of per-luma exposure multipliers (raw_processing.c:2954), indexed by the
 * integer luma of the matrix-applied pixel. Carried as float[65536]; the factor
 * is a smooth exposure multiply and the result is quantised to uint16, so the
 * double->float narrowing is well within tolerance. */
constexpr int kInLoopContrastSamples = 65536;

float sampleInLoopContrastFactor(const QByteArray & curveBytes, int index)
{
    if ( curveBytes.size() < static_cast<int>(kInLoopContrastSamples * sizeof(float)) )
    {
        return 1.0f;
    }
    const int clamped = std::max(0, std::min(kInLoopContrastSamples - 1, index));
    return reinterpret_cast<const float *>(curveBytes.constData())[clamped];
}

float sampleShadowsHighlightsFactor(const GpuPreviewProcessingConfig & config,
                                    int pixelIndex)
{
    if ( !config.applyShadowsHighlights
      || !config.shadowsHighlightsFrameStateReady
      || config.shadowsHighlightsBlur.size()
            < static_cast<int>((static_cast<size_t>(pixelIndex) + 1u) * 3u * sizeof(uint16_t)) )
    {
        return 1.0f;
    }

    const uint16_t * blur =
        reinterpret_cast<const uint16_t *>(config.shadowsHighlightsBlur.constData())
        + static_cast<size_t>(pixelIndex) * 3u;
    int bval = 0;
    if ( config.shadowsHighlightsCurveIndexMask )
    {
        bval = blur[0];
    }
    else
    {
        /* The engine reads the UNclamped diagonal-matrix values here
         * (raw_processing.c ~3263 pm0/pm4/pm8[bpix]) and clamps only the final
         * curve index. */
        const int32_t blurR = matrixRawValue(config, 0, blur[0]);
        const int32_t blurG = matrixRawValue(config, 1, blur[1]);
        const int32_t blurB = matrixRawValue(config, 2, blur[2]);
        bval = ((blurR << 2) + (blurG * 11) + blurB) >> 4;
    }

    return sampleInLoopContrastFactor(config.shadowsHighlightsCurve, bval);
}

/* Float32 mirror of fromRGBtoHSV (processing.c:282-308): hsv[0]=H in [0,360),
 * hsv[1]=S, hsv[2]=V. Kept byte-identical (same >= tie ordering) so the CPU
 * reference and the GLSL port agree. */
void previewFromRGBtoHSV(const float rgb[3], float hsv[3])
{
    hsv[0] = 0.0f;
    hsv[2] = std::max(rgb[0], std::max(rgb[1], rgb[2]));
    const float delta = hsv[2] - std::min(rgb[0], std::min(rgb[1], rgb[2]));
    if ( delta < FLT_MIN )
    {
        hsv[1] = 0.0f;
    }
    else
    {
        hsv[1] = delta / hsv[2];
        if ( rgb[0] >= hsv[2] )
        {
            hsv[0] = (rgb[1] - rgb[2]) / delta;
            if ( hsv[0] < 0.0f ) hsv[0] += 6.0f;
        }
        else if ( rgb[1] >= hsv[2] )
        {
            hsv[0] = 2.0f + (rgb[2] - rgb[0]) / delta;
        }
        else
        {
            hsv[0] = 4.0f + (rgb[0] - rgb[1]) / delta;
        }
    }
    hsv[0] *= 60.0f;
}

/* Float32 mirror of fromHSVtoRGB (processing.c:310-363). */
void previewFromHSVtoRGB(const float hsv[3], float rgb[3])
{
    if ( hsv[1] < FLT_MIN )
    {
        rgb[0] = rgb[1] = rgb[2] = hsv[2];
        return;
    }
    const float h = hsv[0] / 60.0f;
    const int i = static_cast<int>(h);
    const float f = h - static_cast<float>(i);
    const float p = hsv[2] * (1.0f - hsv[1]);
    if ( i & 1 )
    {
        const float q = hsv[2] * (1.0f - (hsv[1] * f));
        if ( i == 1 ) { rgb[0] = q; rgb[1] = hsv[2]; rgb[2] = p; }
        else if ( i == 3 ) { rgb[0] = p; rgb[1] = q; rgb[2] = hsv[2]; }
        else { rgb[0] = hsv[2]; rgb[1] = p; rgb[2] = q; }
    }
    else
    {
        const float t = hsv[2] * (1.0f - (hsv[1] * (1.0f - f)));
        if ( i == 0 ) { rgb[0] = hsv[2]; rgb[1] = t; rgb[2] = p; }
        else if ( i == 2 ) { rgb[0] = p; rgb[1] = hsv[2]; rgb[2] = t; }
        else { rgb[0] = t; rgb[1] = p; rgb[2] = hsv[2]; }
    }
}

/* Linear interpolation matching cube_lut.c lerp() for the 1D LUT path. */
float lutLerp(float x, float x1, float x2, float q00, float q01)
{
    if ( (x2 - x1) == 0.0f ) return q00;
    return ((x2 - x) / (x2 - x1)) * q00 + ((x - x1) / (x2 - x1)) * q01;
}

/* Reinhard gamut compression on a white-balanced float triplet
 * (raw_processing.c:3173-3200), shared by the base and gradient layers and
 * mirrored by the in-shader gamut block. */
void applyPreviewGamutCompression(float wb[3], const float rgbToY[3])
{
    const float y = rgbToY[0] * wb[0] + rgbToY[1] * wb[1] + rgbToY[2] * wb[2];
    const float minChannel = std::min(std::min(wb[0], wb[1]), wb[2]);
    float gamutReference[3];
    for (int channel = 0; channel < 3; ++channel)
    {
        const float yToMinChannel = (y != 0.0f) ? ((y - wb[channel]) / y) : 0.0f;
        /* NOT engine-faithful for green, on purpose: the engine uses the plain
         * Reinhard tonemap for channel 1 (raw_processing.c ~3523, and the same
         * split in the fast path and 8-bit kernel), but the pinned
         * tiny_dual_iso.gpu_preview_subset.* / preview_processing.cpu golden
         * hashes were produced with the blue curve here and the golden artifact
         * must not move. The live DISPLAY shader follows the engine; this mirror
         * and the subset shader that is tested against it keep the old curve. */
        const float tonemapped = (channel == 0)
            ? reinhardForColour(yToMinChannel)
            : reinhardForBlue(yToMinChannel);
        gamutReference[channel] = -(tonemapped * y) + y;
    }
    const float gamutMin =
        std::min(std::min(gamutReference[0], gamutReference[1]), gamutReference[2]);
    float desaturateFactor = 1.0f;
    const float denominator = y - minChannel;
    if ( y > 0.0f && std::fabs(denominator) > 1e-8f )
    {
        desaturateFactor = (y - gamutMin) / denominator;
    }
    for (int channel = 0; channel < 3; ++channel)
    {
        wb[channel] = (wb[channel] - y) * desaturateFactor + y;
    }
}

/* CPU box blur replicating the engine blur_image bit-exactly: separable, the
 * window for output j is [j-r+1, j+r+1] clamped (the engine's off-by-one shift),
 * truncating integer divide, uint16 intermediate between the two passes.
 * Disabled channels pass through. Mirrors gpuPreviewProcessingApplyBoxBlurOffscreen
 * (validated 0-LSB vs blur_image). */
void cpuBoxBlur(uint16_t * img, int width, int height, int radius, bool doR, bool doG, bool doB)
{
    if ( radius <= 0 ) return;
    const int diameter = 2 * radius + 1;
    const bool ch[3] = { doR, doG, doB };
    std::vector<uint16_t> temp(static_cast<size_t>(width) * height * 3u);
    /* Rows are independent in each pass (pass 1 reads img, writes temp; pass 2
     * reads temp, writes img), so both run row-parallel with unchanged
     * arithmetic (CPU-PLAYBACK-PREP-WORKER-BUILD-1; tier 1, behind its switch). */
    const bool parallel = gpuPreviewProcessingTier1Enabled();
    #pragma omp parallel for schedule(static) if(parallel && height >= 2)
    for (int y = 0; y < height; ++y)
        for (int x = 0; x < width; ++x)
            for (int c = 0; c < 3; ++c)
            {
                if ( ch[c] )
                {
                    int sum = 0;
                    for (int k = 0; k < diameter; ++k)
                    {
                        int xx = x - radius + 1 + k;
                        xx = xx < 0 ? 0 : (xx >= width ? width - 1 : xx);
                        sum += img[(y * width + xx) * 3 + c];
                    }
                    temp[(y * width + x) * 3 + c] = static_cast<uint16_t>(sum / diameter);
                }
                else
                {
                    temp[(y * width + x) * 3 + c] = img[(y * width + x) * 3 + c];
                }
            }
    #pragma omp parallel for schedule(static) if(parallel && height >= 2)
    for (int y = 0; y < height; ++y)
        for (int x = 0; x < width; ++x)
            for (int c = 0; c < 3; ++c)
            {
                if ( ch[c] )
                {
                    int sum = 0;
                    for (int k = 0; k < diameter; ++k)
                    {
                        int yy = y - radius + 1 + k;
                        yy = yy < 0 ? 0 : (yy >= height ? height - 1 : yy);
                        sum += temp[(yy * width + x) * 3 + c];
                    }
                    img[(y * width + x) * 3 + c] = static_cast<uint16_t>(sum / diameter);
                }
                else
                {
                    img[(y * width + x) * 3 + c] = temp[(y * width + x) * 3 + c];
                }
            }
}

inline int chromaClamp16(int v)
{
    return v < 0 ? 0 : (v > 65535 ? 65535 : v);
}

/* CPU chroma separation/blur post-pass replicating raw_processing.c:1832-1971:
 * RGB->YCbCr (JPEG transform via truncated-int terms), optional box blur of
 * Cb/Cr, YCbCr->RGB. Uses double*(coeff) truncated to int exactly like the engine
 * cs_zone LUTs ((int32)((double)j*coeff)). The GPU path uses RGBA32F LUTs holding
 * the identical truncated integers, so all three (CPU/GPU/engine) agree. */
void cpuChromaPostPass(uint16_t * img, int width, int height, int radius)
{
    const int n = width * height;
    const bool parallel = gpuPreviewProcessingTier1Enabled();
    #pragma omp parallel for schedule(static) if(parallel && n >= 2048)
    for (int i = 0; i < n; ++i)
    {
        const int R = img[i * 3 + 0];
        const int G = img[i * 3 + 1];
        const int B = img[i * 3 + 2];
        const int Y  = static_cast<int>(static_cast<double>(R) * 0.299)
                     + static_cast<int>(static_cast<double>(G) * 0.587)
                     + static_cast<int>(static_cast<double>(B) * 0.114);
        const int Cb = 32768 + static_cast<int>(static_cast<double>(R) * -0.168736)
                     + static_cast<int>(static_cast<double>(G) * -0.331264) + (B >> 1);
        const int Cr = 32768 + (R >> 1) + static_cast<int>(static_cast<double>(G) * -0.418688)
                     + static_cast<int>(static_cast<double>(B) * -0.081312);
        img[i * 3 + 0] = static_cast<uint16_t>(chromaClamp16(Y));
        img[i * 3 + 1] = static_cast<uint16_t>(chromaClamp16(Cb));
        img[i * 3 + 2] = static_cast<uint16_t>(chromaClamp16(Cr));
    }
    if ( radius > 0 )
    {
        cpuBoxBlur(img, width, height, radius, false, true, true);
    }
    #pragma omp parallel for schedule(static) if(parallel && n >= 2048)
    for (int i = 0; i < n; ++i)
    {
        const int Y  = img[i * 3 + 0];
        const int Cb = img[i * 3 + 1];
        const int Cr = img[i * 3 + 2];
        const int R = Y + static_cast<int>(static_cast<double>(Cr - 32768) * 1.402);
        const int G = Y + static_cast<int>(static_cast<double>(Cb - 32768) * -0.344136)
                        + static_cast<int>(static_cast<double>(Cr - 32768) * -0.714136);
        const int B = Y + static_cast<int>(static_cast<double>(Cb - 32768) * 1.772);
        img[i * 3 + 0] = static_cast<uint16_t>(chromaClamp16(R));
        img[i * 3 + 1] = static_cast<uint16_t>(chromaClamp16(G));
        img[i * 3 + 2] = static_cast<uint16_t>(chromaClamp16(B));
    }
}

/* CPU sharpen post-pass replicating raw_processing.c:1849-1965 (standalone: no
 * chroma separation, no sobel mask): a fixed 5-tap cross,
 * sharp = ka[center] - ky[up] - ky[down] - kx[left] - kx[right], clamped.
 * ka=(uint32)(v*a), kx/ky=LIMIT16(v*x/y). First/last column pass through; rows
 * clamp to edge. The engine's bottom row is UB (it sets p_row instead of n_row,
 * leaving n_row uninitialized); the GPU/CPU use a clean clamp instead (documented
 * divergence on the bottom row only, like the vignette per-chunk note). */
void cpuSharpenPostPass(uint16_t * img, int width, int height, double a, double x, double y)
{
    std::vector<uint16_t> src(img, img + static_cast<size_t>(width) * height * 3u);
    auto ka = [&](int v) -> int { return static_cast<int>(static_cast<uint32_t>(static_cast<double>(v) * a)); };
    auto kx = [&](int v) -> int { int t = static_cast<int>(static_cast<double>(v) * x); return t < 0 ? 0 : (t > 65535 ? 65535 : t); };
    auto ky = [&](int v) -> int { int t = static_cast<int>(static_cast<double>(v) * y); return t < 0 ? 0 : (t > 65535 ? 65535 : t); };
    /* Reads only the src copy, writes disjoint rows of img: row-parallel. */
    const bool parallel = gpuPreviewProcessingTier1Enabled();
    #pragma omp parallel for schedule(static) if(parallel && height >= 2)
    for (int yy = 0; yy < height; ++yy)
    {
        const int up = (yy == 0) ? 0 : yy - 1;
        const int dn = (yy == height - 1) ? height - 1 : yy + 1;
        for (int xx = 0; xx < width; ++xx)
            for (int c = 0; c < 3; ++c)
            {
                if ( xx == 0 || xx == width - 1 )
                {
                    img[(yy * width + xx) * 3 + c] = src[(yy * width + xx) * 3 + c];
                    continue;
                }
                const int center = src[(yy * width + xx) * 3 + c];
                const int left  = src[(yy * width + (xx - 1)) * 3 + c];
                const int right = src[(yy * width + (xx + 1)) * 3 + c];
                const int u = src[(up * width + xx) * 3 + c];
                const int d = src[(dn * width + xx) * 3 + c];
                const int sharp = ka(center) - ky(u) - ky(d) - kx(left) - kx(right);
                img[(yy * width + xx) * 3 + c] = static_cast<uint16_t>(chromaClamp16(sharp));
            }
    }
}

/* CPU median denoise post-pass replicating denoise_2D_median_with_context
 * (denoiser_2d_median.c:132-225): per-pixel square-window median (the middle order
 * statistic) blended with the original by strength/100; border pixels (within
 * window/2 of an edge) untouched. */
void cpuMedianPostPass(uint16_t * img, int width, int height, int window, int strength)
{
    if ( strength > 100 ) strength = 100;
    if ( strength == 0 || window == 0 ) return;
    const float strengthF = strength / 100.0f;
    const float antiStrengthF = 1.0f - strengthF;
    const int winSize = window * window;
    const int edge = window / 2;
    const int middle = winSize / 2;
    if ( width <= edge * 2 || height <= edge * 2 ) return;

    std::vector<uint16_t> noisy(img, img + static_cast<size_t>(width) * height * 3u);
    /* Every output pixel reads only the noisy copy, so the window scan runs
     * row-parallel (rows outer, per-thread windows); the order statistic and
     * the blend are unchanged. */
    const bool parallel = gpuPreviewProcessingTier1Enabled();
    #pragma omp parallel for schedule(static) if(parallel && height - 2 * edge >= 2)
    for (int y = edge; y < height - edge; ++y)
    {
        std::vector<int> winR(winSize), winG(winSize), winB(winSize);
        for (int x = edge; x < width - edge; ++x)
        {
            int idx = 0;
            for (int fx = 0; fx < window; ++fx)
                for (int fy = 0; fy < window; ++fy)
                {
                    const int ww = x + fx - edge;
                    const int hh = y + fy - edge;
                    winR[idx] = noisy[(hh * width + ww) * 3 + 0];
                    winG[idx] = noisy[(hh * width + ww) * 3 + 1];
                    winB[idx] = noisy[(hh * width + ww) * 3 + 2];
                    ++idx;
                }
            std::nth_element(winR.begin(), winR.begin() + middle, winR.end());
            std::nth_element(winG.begin(), winG.begin() + middle, winG.end());
            std::nth_element(winB.begin(), winB.begin() + middle, winB.end());
            img[(y * width + x) * 3 + 0] = static_cast<uint16_t>(strengthF * winR[middle] + antiStrengthF * noisy[(y * width + x) * 3 + 0]);
            img[(y * width + x) * 3 + 1] = static_cast<uint16_t>(strengthF * winG[middle] + antiStrengthF * noisy[(y * width + x) * 3 + 1]);
            img[(y * width + x) * 3 + 2] = static_cast<uint16_t>(strengthF * winB[middle] + antiStrengthF * noisy[(y * width + x) * 3 + 2]);
        }
    }
}

void applyPreviewProcessingPixel(const GpuPreviewProcessingConfig & config,
                                 const uint16_t * inputPixel,
                                 uint16_t * outputPixel,
                                 int pixelIndex)
{
    float color[3];
    for (int channel = 0; channel < 3; ++channel)
    {
        color[channel] =
            sampleLut(config.levelsLut, inputPixel[channel] / 65535.0f) / 65535.0f;
    }

    /* UNclamped diagonal-matrix (WB) values, the engine's pm0/pm4/pm8[level]:
     * contrast and shadows/highlights read their luma from these and multiply
     * them before anything clamps (raw_processing.c ~3263-3420). */
    int32_t diagonal[3];
    for (int channel = 0; channel < 3; ++channel)
    {
        diagonal[channel] = matrixRawValue(config, channel, levelIndexFromNormalized(color[channel]));
    }
    float matrixApplied[3];

    /* tmp1 for highlight reconstruction = the diagonal-matrix green BEFORE the
     * vignette/contrast expo multiplies (raw_processing.c:3008 tmp1 = wb_g),
     * clamped to 16 bits by LIMIT16 (raw_processing.c:3422). */
    const float reconMatrixGreen =
        std::max(0, std::min(diagonal[1], 65535)) / 65535.0f;

    /* The engine accumulates expo_correction in double: vignette x shadows/
     * highlights x contrast. */
    double expoCorrection = 1.0;

    /* The gradient layer reuses the SHARED expo_correction (vignette x base
     * in-loop-contrast) and the base luma index cval. Capture them here. */
    float sharedVignetteFactor = 1.0f;
    float sharedShadowsHighlightsFactor = 1.0f;
    float sharedContrastFactor = 1.0f;
    int sharedCval = 0;
    bool sharedHaveCval = false;

    if ( config.applyVignette )
    {
        /* Vignette: a per-pixel exposure multiply, the first expo_correction
         * contributor (raw_processing.c:2881-2889). The engine pre-increments the
         * mask pointer before reading, so pixel i uses mask[i+1]; the last pixel
         * (i+1 >= count) skips the multiply (the vignette_end guard). expo_correction
         * is applied to the matrix value before camera-WB, so it multiplies
         * matrixApplied here (commutes with the in-loop-contrast multiply). The
         * whole-frame flat index matches the GPU's single-pass contract (the engine's
         * per-OpenMP-chunk off-by-one is not reproduced; documented). */
        const int maskCount = static_cast<int>(config.vignetteMask.size() / static_cast<int>(sizeof(float)));
        const int maskIdx = pixelIndex + 1;
        if ( maskIdx < maskCount )
        {
            const float m = reinterpret_cast<const float *>(config.vignetteMask.constData())[maskIdx];
            const double base = 1.0 + (static_cast<double>(m) * config.vignetteStrength / 128.0);
            const float vfactor = static_cast<float>(std::pow(base, 4.0));
            sharedVignetteFactor = vfactor;
            expoCorrection *= vfactor;
        }
    }

    if ( config.applyShadowsHighlights )
    {
        sharedShadowsHighlightsFactor =
            sampleShadowsHighlightsFactor(config, pixelIndex);
        expoCorrection *= sharedShadowsHighlightsFactor;
    }

    if ( config.applyInLoopContrast || config.applyGradientContrast )
    {
        /* In-loop simple-contrast factor (raw_processing.c:2941-2954): a per-pixel
         * exposure multiply by contrast_curve[cval], where cval is the integer
         * luma (4R+11G+B)>>4 of the UNTOUCHED diagonal-matrix pixel ("Contrast on
         * untouched pixel", raw_processing.c ~3283): no vignette, no shadows/
         * highlights, and no 16-bit clamp. The cval is also shared by the gradient
         * layer (base contrast feeds the shared expo_correction; gradient contrast
         * uses the same index into its own curve), so it is computed whenever
         * either the base or the gradient contrast is active. */
        sharedCval = ((diagonal[0] << 2) + (diagonal[1] * 11) + diagonal[2]) >> 4;
        sharedHaveCval = true;
        if ( config.applyInLoopContrast )
        {
            const float factor = sampleInLoopContrastFactor(config.inLoopContrastCurve, sharedCval);
            sharedContrastFactor = factor;
            expoCorrection *= factor;
        }
    }

    /* pix = (uint16_t)LIMIT16((float)(wb * expo_correction)) -- the engine
     * multiplies the UNclamped diagonal value, then clamps and truncates to
     * uint16 BEFORE the camera matrix (raw_processing.c ~3420). */
    for (int channel = 0; channel < 3; ++channel)
    {
        const float scaled = static_cast<float>(
            static_cast<double>(static_cast<float>(diagonal[channel])) * expoCorrection);
        matrixApplied[channel] = std::floor(clamp16(scaled)) / 65535.0f;
    }

    if ( config.applyHighlightReconstruction )
    {
        /* Highlight reconstruction (raw_processing.c:3088-3119): for a clipped
         * green it replaces green with (R+B)/2. The engine applies it to the
         * uint16-quantized diagonal*expo pixel (pix[i] = (uint16)LIMIT16(...)) and
         * keys on tmp1 = (uint16)LIMIT16(diagonal green pre-expo), comparing
         * against the static white-level green (highest_green) or, for dual-ISO,
         * a +/-5000 window around the per-frame highest_green_diso peak plus the
         * pix[1]<1.1*pix[0] && pix[1]<pix[2] green-dominance guard. Enabling recon
         * forces the engine's general loop (uint16-quantize before the 3x3); the
         * subset models the float-3x3 fast path, a structural delta already inside
         * the parity tolerance for the vignette/AgX slices. LIMIT16 is clamp-only;
         * the (uint16) cast truncates toward zero (floor on the clamped value). */
        /* matrixApplied is already the truncated uint16 pix[] / 65535, so
         * rounding recovers the integer exactly (floor would misread a value
         * the float division left a hair below). */
        const float p0 = std::floor(clamp16(matrixApplied[0] * 65535.0f + 0.5f));
        const float p1 = std::floor(clamp16(matrixApplied[1] * 65535.0f + 0.5f));
        const float p2 = std::floor(clamp16(matrixApplied[2] * 65535.0f + 0.5f));
        const float tmp1 = std::floor(clamp16(reconMatrixGreen * 65535.0f + 0.5f));
        bool replace = false;
        if ( config.highlightReconDualIso )
        {
            const float lo = clamp16(static_cast<float>(config.highestGreenDiso) - 5000.0f);
            const float hi = clamp16(static_cast<float>(config.highestGreenDiso) + 5000.0f);
            if ( tmp1 >= lo && tmp1 <= hi && p1 < 1.1f * p0 && p1 < p2 )
            {
                replace = true;
            }
        }
        else if ( tmp1 == static_cast<float>(config.highestGreen) )
        {
            replace = true;
        }
        if ( replace )
        {
            matrixApplied[1] = std::floor((p0 + p2) / 2.0f) / 65535.0f;
        }
    }

    if ( config.useCameraMatrix )
    {
        float wbApplied[3];
        wbApplied[0] = config.properWbMatrix[0] * matrixApplied[0]
                     + config.properWbMatrix[1] * matrixApplied[1]
                     + config.properWbMatrix[2] * matrixApplied[2];
        wbApplied[1] = config.properWbMatrix[3] * matrixApplied[0]
                     + config.properWbMatrix[4] * matrixApplied[1]
                     + config.properWbMatrix[5] * matrixApplied[2];
        wbApplied[2] = config.properWbMatrix[6] * matrixApplied[0]
                     + config.properWbMatrix[7] * matrixApplied[1]
                     + config.properWbMatrix[8] * matrixApplied[2];

        if ( config.applyGamutCompression )
        {
            applyPreviewGamutCompression(wbApplied, config.rgbToY);
        }

        std::memcpy(matrixApplied, wbApplied, sizeof(matrixApplied));
    }

    if ( config.applyAgx )
    {
        /* AgX forward, after WB/gamut and before gamma (raw_processing_8bit_kernel
         * .inc:264-281): clip negatives, scale to 16-bit, apply the compressed-
         * gamut matrix (double accumulation, float coeffs), then (uint16_t)LIMIT16
         * = clamp+truncate, and renormalize so the gamma LUT indexes identically.
         * preview routes through the direct8 kernel that this mirrors. */
        double v[3];
        for (int channel = 0; channel < 3; ++channel)
        {
            v[channel] = static_cast<double>(matrixApplied[channel]) * 65535.0;
            if ( v[channel] < 0.0 ) v[channel] = 0.0;
        }
        const double a[3] = {
            v[0] * config.agxForward[0] + v[1] * config.agxForward[1] + v[2] * config.agxForward[2],
            v[0] * config.agxForward[3] + v[1] * config.agxForward[4] + v[2] * config.agxForward[5],
            v[0] * config.agxForward[6] + v[1] * config.agxForward[7] + v[2] * config.agxForward[8] };
        for (int channel = 0; channel < 3; ++channel)
        {
            const double clamped = a[channel] < 0.0 ? 0.0 : (a[channel] > 65535.0 ? 65535.0 : a[channel]);
            matrixApplied[channel] = static_cast<float>(static_cast<uint16_t>(clamped)) / 65535.0f;
        }
    }

    uint16_t gammaOut[3];
    for (int channel = 0; channel < 3; ++channel)
    {
        const float gammaInput = clamp01(matrixApplied[channel]);
        gammaOut[channel] = sampleLut(config.gammaLut, gammaInput);
    }

    if ( config.applyGradient )
    {
        /* Gradient layer (raw_processing.c:3021-3078 + 3311-3492): a second copy of
         * the pre-creative pipeline through the gradient LUTs, blended into the base
         * in gamma space by the per-pixel mask BEFORE the creative chain (which runs
         * once on the blended result). Shares proper_wb / gamut weights / AgX
         * matrices and the shared expo_correction (vignette x base contrast); adds a
         * gradient-contrast factor, a gradient gamma LUT, and gradient highlight-
         * recon green keys. The engine keeps the gradient pixel a fractional float
         * through Part 1 (LIMIT16 = clamp, not truncate), its recon divides in float,
         * and it truncates only at the gradient gamma index -- all mirrored here. The
         * gradient 3x3/gamut run in float (engine uses double; the <=1 LSB delta
         * after the gamma LUT is within the parity tolerance). */
        float g[3];
        g[0] = sampleNormalizedLut(config.gradientMatrixLutR, color[0]) * 65535.0f;
        g[1] = sampleNormalizedLut(config.gradientMatrixLutG, color[1]) * 65535.0f;
        g[2] = sampleNormalizedLut(config.gradientMatrixLutB, color[2]) * 65535.0f;
        const float gradTmpGreen = g[1];
        float gradContrastFactor = 1.0f;
        if ( config.applyGradientContrast && sharedHaveCval )
        {
            gradContrastFactor = sampleInLoopContrastFactor(config.gradientContrastCurve, sharedCval);
        }
        const float gradExpo = sharedVignetteFactor * sharedShadowsHighlightsFactor
                              * sharedContrastFactor * gradContrastFactor;
        g[0] = clamp16(g[0] * gradExpo);
        g[1] = clamp16(g[1] * gradExpo);
        g[2] = clamp16(g[2] * gradExpo);
        if ( config.applyHighlightReconstruction )
        {
            const float gt1 = std::floor(clamp16(gradTmpGreen + 0.5f));
            bool grep = false;
            if ( config.highlightReconDualIso )
            {
                const float lo = clamp16(static_cast<float>(config.gradientHighestGreenDiso) - 5000.0f);
                const float hi = clamp16(static_cast<float>(config.gradientHighestGreenDiso) + 5000.0f);
                if ( gt1 >= lo && gt1 <= hi && g[1] < 1.1f * g[0] && g[1] < g[2] ) grep = true;
            }
            else if ( gt1 == static_cast<float>(config.gradientHighestGreen) )
            {
                grep = true;
            }
            if ( grep ) g[1] = (g[0] + g[2]) / 2.0f;
        }
        float gm[3] = { g[0] / 65535.0f, g[1] / 65535.0f, g[2] / 65535.0f };
        if ( config.useCameraMatrix )
        {
            float w[3];
            w[0] = config.properWbMatrix[0] * gm[0] + config.properWbMatrix[1] * gm[1] + config.properWbMatrix[2] * gm[2];
            w[1] = config.properWbMatrix[3] * gm[0] + config.properWbMatrix[4] * gm[1] + config.properWbMatrix[5] * gm[2];
            w[2] = config.properWbMatrix[6] * gm[0] + config.properWbMatrix[7] * gm[1] + config.properWbMatrix[8] * gm[2];
            if ( config.applyGamutCompression )
            {
                applyPreviewGamutCompression(w, config.rgbToY);
            }
            gm[0] = w[0]; gm[1] = w[1]; gm[2] = w[2];
        }
        if ( config.applyAgx )
        {
            double v[3];
            for (int channel = 0; channel < 3; ++channel)
            {
                v[channel] = static_cast<double>(gm[channel]) * 65535.0;
                if ( v[channel] < 0.0 ) v[channel] = 0.0;
            }
            const double a[3] = {
                v[0] * config.agxForward[0] + v[1] * config.agxForward[1] + v[2] * config.agxForward[2],
                v[0] * config.agxForward[3] + v[1] * config.agxForward[4] + v[2] * config.agxForward[5],
                v[0] * config.agxForward[6] + v[1] * config.agxForward[7] + v[2] * config.agxForward[8] };
            for (int channel = 0; channel < 3; ++channel)
            {
                const double clamped = a[channel] < 0.0 ? 0.0 : (a[channel] > 65535.0 ? 65535.0 : a[channel]);
                gm[channel] = static_cast<float>(static_cast<uint16_t>(clamped)) / 65535.0f;
            }
        }
        const uint16_t * gradGamma = reinterpret_cast<const uint16_t *>(config.gradientGammaLut.constData());
        uint16_t pixg[3];
        for (int channel = 0; channel < 3; ++channel)
        {
            const int idx = static_cast<int>(clamp16(gm[channel] * 65535.0f));
            pixg[channel] = gradGamma[idx];
        }
        const float blend = (config.gradientMaskData != nullptr)
            ? (static_cast<float>(config.gradientMaskData[pixelIndex]) / 65535.0f) : 0.0f;
        for (int channel = 0; channel < 3; ++channel)
        {
            const float blended = blend * static_cast<float>(pixg[channel])
                                + (1.0f - blend) * static_cast<float>(gammaOut[channel]);
            gammaOut[channel] = static_cast<uint16_t>(blended);
        }
    }

    if ( config.applyHueVs )
    {
        /* Hue-vs / luma-vs creative curves, the FIRST creative stage, matching
         * raw_processing.c:3523-3578: RGB->HSV, four signed-curve adjustments
         * indexed by hue (H*100) and luma (V*36000), HSV->RGB, then rounded back
         * to uint16. Float32 mirrors the shader (+/-1 LSB vs the CPU double
         * pipeline, within engine tolerance). The curve index is clamped to the
         * table (see sampleHueVsCurve), as the engine's is. */
        float rgb[3];
        for (int channel = 0; channel < 3; ++channel)
        {
            rgb[channel] = static_cast<float>(gammaOut[channel]) / 65535.0f;
        }
        float hsl[3];
        previewFromRGBtoHSV(rgb, hsl);

        float sat = 0.0f;
        if ( !(gammaOut[0] == 0 && gammaOut[1] == 0 && gammaOut[2] == 0) )
        {
            const uint16_t biggest = std::max(std::max(gammaOut[0], gammaOut[1]), gammaOut[2]);
            const uint16_t smallest = std::min(std::min(gammaOut[0], gammaOut[1]), gammaOut[2]);
            sat = (static_cast<float>(biggest) - static_cast<float>(smallest))
                / static_cast<float>(biggest);
        }
        sat = 2.0f * sat / (sat * sat + 1.0f);
        if ( sat > 1.0f ) sat = 1.0f;

        const int hueIndex = static_cast<int>(hsl[0] * 100.0f);
        hsl[2] *= 1.0f + (sampleHueVsCurve(config.hueVsLumaCurve, hueIndex) * sat * 2.0f);
        if ( hsl[2] < 0.0f ) hsl[2] = 0.0f;
        hsl[1] *= 1.0f + (sampleHueVsCurve(config.hueVsSaturationCurve, hueIndex) * 2.0f);
        if ( hsl[1] < 0.0f ) hsl[1] = 0.0f;
        hsl[0] += 60.0f * sampleHueVsCurve(config.hueVsHueCurve, hueIndex);
        if ( hsl[0] < 0.0f ) hsl[0] += 360.0f;
        else if ( hsl[0] >= 360.0f ) hsl[0] -= 360.0f;
        const int lumaIndex = static_cast<int>(hsl[2] * 36000.0f);
        hsl[1] *= 1.0f + (sampleHueVsCurve(config.lumaVsSaturationCurve, lumaIndex) * 2.0f);
        if ( hsl[1] < 0.0f ) hsl[1] = 0.0f;

        previewFromHSVtoRGB(hsl, rgb);
        for (int channel = 0; channel < 3; ++channel)
        {
            const int rounded = static_cast<int>(rgb[channel] * 65535.0f + 0.5f);
            gammaOut[channel] = static_cast<uint16_t>(
                rounded < 0 ? 0 : (rounded > 65535 ? 65535 : rounded));
        }
    }

    if ( config.applyVibrance )
    {
        /* Vibrance, before saturation, matching raw_processing.c:3587-3644.
         * pix0 = trunc((pix-Y1)*vibrance) + Y1 (pre_calc_vibrance LUT reduced);
         * positive vibrance blends toward the original by the pixel's own
         * saturation, negative vibrance is just pix0. Float32 mirrors the shader. */
        const int32_t Y1 = ((static_cast<int32_t>(gammaOut[0]) << 2)
                          + (static_cast<int32_t>(gammaOut[1]) * 11)
                          + static_cast<int32_t>(gammaOut[2])) >> 4;
        int32_t pix0[3];
        for (int channel = 0; channel < 3; ++channel)
        {
            pix0[channel] = static_cast<int32_t>(std::trunc(
                (static_cast<float>(gammaOut[channel]) - static_cast<float>(Y1)) * config.vibrance)) + Y1;
        }
        if ( config.vibrance > 1.0f )
        {
            const int biggest = std::max(std::max(int(gammaOut[0]), int(gammaOut[1])), int(gammaOut[2]));
            const int smallest = std::min(std::min(int(gammaOut[0]), int(gammaOut[1])), int(gammaOut[2]));
            float sat = (biggest > 0)
                ? (static_cast<float>(biggest) - static_cast<float>(smallest)) / static_cast<float>(biggest)
                : 0.0f;
            sat = 2.0f * sat / (sat * sat + 1.0f);
            if ( sat > 1.0f ) sat = 1.0f;
            for (int channel = 0; channel < 3; ++channel)
            {
                const float blended = static_cast<float>(gammaOut[channel]) * sat
                                    + static_cast<float>(pix0[channel]) * (1.0f - sat);
                const int32_t b = static_cast<int32_t>(blended);
                gammaOut[channel] = static_cast<uint16_t>(b < 0 ? 0 : (b > 65535 ? 65535 : b));
            }
        }
        else
        {
            for (int channel = 0; channel < 3; ++channel)
            {
                gammaOut[channel] = static_cast<uint16_t>(
                    pix0[channel] < 0 ? 0 : (pix0[channel] > 65535 ? 65535 : pix0[channel]));
            }
        }
    }

    if ( config.applySaturation )
    {
        /* Cross-channel saturation, before toning, matching raw_processing.c
         * 3646-3671: Y1 = (4R+11G+B)>>4 integer luma; out = LIMIT16(trunc((pix-Y1)
         * *saturation) + Y1). The LUT pre_calc_sat[index]=trunc((index-65536)*sat)
         * with index=pix-Y1+65536 reduces to this direct form (float32, matching
         * the shader; +/-1 LSB vs the CPU double LUT, within engine tolerance). */
        const int32_t Y1 = ((static_cast<int32_t>(gammaOut[0]) << 2)
                          + (static_cast<int32_t>(gammaOut[1]) * 11)
                          + static_cast<int32_t>(gammaOut[2])) >> 4;
        for (int channel = 0; channel < 3; ++channel)
        {
            const float chroma = std::trunc(
                (static_cast<float>(gammaOut[channel]) - static_cast<float>(Y1)) * config.saturation);
            const int32_t saturated = static_cast<int32_t>(chroma) + Y1;
            gammaOut[channel] = static_cast<uint16_t>(
                saturated < 0 ? 0 : (saturated > 65535 ? 65535 : saturated));
        }
    }

    for (int channel = 0; channel < 3; ++channel)
    {
        uint16_t value = gammaOut[channel];
        if ( config.applyToning )
        {
            /* Per-channel scalar gain, before the contrast curve, matching
             * raw_processing.c:3685 (truncate to uint16, no clamp). */
            value = static_cast<uint16_t>(static_cast<float>(value) * config.toningGain[channel]);
        }
        if ( config.applyCreativeCurves )
        {
            /* Post-gamma creative curves, mirroring raw_processing.c:3696-3738:
             * contrast curve (pre_calc_curve_r) on all channels, then gradation
             * gcurve_y on all channels, then per-channel gcurve_r/g/b. */
            value = sampleLut(config.contrastCurveLut, value / 65535.0f);
            value = sampleLut(config.gradationLutY, value / 65535.0f);
            const QByteArray & perChannelGradation =
                (channel == 0) ? config.gradationLutR
              : (channel == 1) ? config.gradationLutG
                               : config.gradationLutB;
            value = sampleLut(perChannelGradation, value / 65535.0f);
        }
        outputPixel[channel] = value;
    }

    if ( config.applyAgx )
    {
        /* AgX inverse, at the very end after gamma + all creative stages
         * (raw_processing_8bit_kernel.inc:358-368): undo the compressed-gamut
         * matrix (double accumulation, float coeffs), then (uint16_t)LIMIT16 =
         * clamp+truncate. */
        const double f0 = static_cast<double>(outputPixel[0]);
        const double f1 = static_cast<double>(outputPixel[1]);
        const double f2 = static_cast<double>(outputPixel[2]);
        const double iv[3] = {
            f0 * config.agxInverse[0] + f1 * config.agxInverse[1] + f2 * config.agxInverse[2],
            f0 * config.agxInverse[3] + f1 * config.agxInverse[4] + f2 * config.agxInverse[5],
            f0 * config.agxInverse[6] + f1 * config.agxInverse[7] + f2 * config.agxInverse[8] };
        for (int channel = 0; channel < 3; ++channel)
        {
            const double clamped = iv[channel] < 0.0 ? 0.0 : (iv[channel] > 65535.0 ? 65535.0 : iv[channel]);
            outputPixel[channel] = static_cast<uint16_t>(clamped);
        }
    }

    if ( config.applyLut )
    {
        /* LUT (.cube) is the LAST stage (cube_lut.c:527 apply_lut, run last at
         * raw_processing.c:3767). Coordinates use 1/65535.0 normalization with
         * domain_min subtraction and clamping to [0, dim - 1] (cube_lut.c:519-524
         * lut_clamp_coord, :554-570, :615-617), then 1D per-channel lerp or 3D
         * TETRAHEDRAL interpolation (USE_TRILIN_INT is off in the engine), blended
         * with the pre-LUT pixel by lutIntensity. */
        const float * cube = reinterpret_cast<const float *>(config.lutCube.constData());
        const int dim = config.lutDimension;
        auto computeLutCoord = [&config, dim](uint16_t pix, int ch) -> float {
            const double minD = static_cast<double>(config.lutDomainMin[ch]);
            const double maxD = static_cast<double>(config.lutDomainMax[ch]);
            if (!(maxD > minD) || dim <= 1) return 0.0f;
            const double maxCoordD = static_cast<double>(dim - 1);
            const double v = (static_cast<double>(pix) / 65535.0 - minD) * maxCoordD / (maxD - minD);
            if (!(v >= 0.0)) return 0.0f;
            if (v > maxCoordD) return static_cast<float>(maxCoordD);
            return static_cast<float>(v);
        };
        const float red   = computeLutCoord(outputPixel[0], 0);
        const float green = computeLutCoord(outputPixel[1], 1);
        const float blue  = computeLutCoord(outputPixel[2], 2);
        int r0 = red   < 0.0f ? 0 : static_cast<int>(red);
        int g0 = green < 0.0f ? 0 : static_cast<int>(green);
        int b0 = blue  < 0.0f ? 0 : static_cast<int>(blue);
        int r1 = r0 + 1, g1 = g0 + 1, b1 = b0 + 1;
        if ( r0 >= dim ) r0 = dim - 1;
        if ( g0 >= dim ) g0 = dim - 1;
        if ( b0 >= dim ) b0 = dim - 1;
        if ( r1 >= dim ) r1 = dim - 1;
        if ( g1 >= dim ) g1 = dim - 1;
        if ( b1 >= dim ) b1 = dim - 1;
        const float f1 = config.lutIntensity;
        const float f2 = 1.0f - f1;
        float outC[3];
        if ( !config.lut3d )
        {
            outC[0] = lutLerp(red,   static_cast<float>(r0), static_cast<float>(r1), cube[r0 * 3 + 0], cube[r1 * 3 + 0]);
            outC[1] = lutLerp(green, static_cast<float>(g0), static_cast<float>(g1), cube[g0 * 3 + 1], cube[g1 * 3 + 1]);
            outC[2] = lutLerp(blue,  static_cast<float>(b0), static_cast<float>(b1), cube[b0 * 3 + 2], cube[b1 * 3 + 2]);
        }
        else
        {
            const int dim2 = dim * dim;
            const float rf = red - static_cast<float>(r0);
            const float gf = green - static_cast<float>(g0);
            const float bf = blue - static_cast<float>(b0);
            const float * v0 = cube + ((r0) + (g0) * dim + (b0) * dim2) * 3;
            const float * v3 = cube + ((r1) + (g1) * dim + (b1) * dim2) * 3;
            const float * v1;
            const float * v2;
            float w0, w1, w2, w3;
            if ( gf >= bf && bf >= rf )
            {
                v1 = cube + ((r0) + (g1) * dim + (b0) * dim2) * 3;
                v2 = cube + ((r0) + (g1) * dim + (b1) * dim2) * 3;
                w0 = 1.0f - gf; w1 = gf - bf; w2 = bf - rf; w3 = rf;
            }
            else if ( bf > rf && rf > gf )
            {
                v1 = cube + ((r0) + (g0) * dim + (b1) * dim2) * 3;
                v2 = cube + ((r1) + (g0) * dim + (b1) * dim2) * 3;
                w0 = 1.0f - bf; w1 = bf - rf; w2 = rf - gf; w3 = gf;
            }
            else if ( bf > gf && gf >= rf )
            {
                v1 = cube + ((r0) + (g0) * dim + (b1) * dim2) * 3;
                v2 = cube + ((r0) + (g1) * dim + (b1) * dim2) * 3;
                w0 = 1.0f - bf; w1 = bf - gf; w2 = gf - rf; w3 = rf;
            }
            else if ( rf >= gf && gf > bf )
            {
                v1 = cube + ((r1) + (g0) * dim + (b0) * dim2) * 3;
                v2 = cube + ((r1) + (g1) * dim + (b0) * dim2) * 3;
                w0 = 1.0f - rf; w1 = rf - gf; w2 = gf - bf; w3 = bf;
            }
            else if ( gf > rf && rf >= bf )
            {
                v1 = cube + ((r0) + (g1) * dim + (b0) * dim2) * 3;
                v2 = cube + ((r1) + (g1) * dim + (b0) * dim2) * 3;
                w0 = 1.0f - gf; w1 = gf - rf; w2 = rf - bf; w3 = bf;
            }
            else
            {
                v1 = cube + ((r1) + (g0) * dim + (b0) * dim2) * 3;
                v2 = cube + ((r1) + (g0) * dim + (b1) * dim2) * 3;
                w0 = 1.0f - rf; w1 = rf - bf; w2 = bf - gf; w3 = gf;
            }
            outC[0] = w0 * v0[0] + w1 * v1[0] + w2 * v2[0] + w3 * v3[0];
            outC[1] = w0 * v0[1] + w1 * v1[1] + w2 * v2[1] + w3 * v3[1];
            outC[2] = w0 * v0[2] + w1 * v1[2] + w2 * v2[2] + w3 * v3[2];
        }
        for (int channel = 0; channel < 3; ++channel)
        {
            const float scaled = outC[channel] * 65535.0f;
            const float limited = scaled < 0.0f ? 0.0f : (scaled > 65535.0f ? 65535.0f : scaled);
            const float blended = static_cast<float>(outputPixel[channel]) * f2 + limited * f1;
            const int v = static_cast<int>(blended);
            outputPixel[channel] = static_cast<uint16_t>(v < 0 ? 0 : (v > 65535 ? 65535 : v));
        }
    }
}

QSurfaceFormat previewProcessingSurfaceFormat()
{
    QSurfaceFormat format;
    format.setRenderableType(QSurfaceFormat::OpenGL);
    format.setVersion(2, 0);
    format.setProfile(QSurfaceFormat::NoProfile);
    return format;
}

QString rendererDescriptionFromFunctions(QOpenGLFunctions * functions)
{
    if ( !functions ) return QStringLiteral("unknown");
    const GLubyte * renderer = functions->glGetString(GL_RENDERER);
    if ( !renderer ) return QStringLiteral("unknown");
    return QString::fromLatin1(reinterpret_cast<const char *>(renderer));
}

bool previewProcessingGlDispatchIsReady(QOpenGLContext * context,
                                        QOpenGLFunctions * functions,
                                        QString * reason)
{
    auto fail = [&](const QString & why) -> bool
    {
        if ( reason ) *reason = why;
        return false;
    };

    if ( !context || !context->isValid()
      || QOpenGLContext::currentContext() != context )
    {
        return fail(QStringLiteral("offscreen preview GL context is not current and valid"));
    }
    if ( !functions )
    {
        return fail(QStringLiteral("offscreen preview GL dispatch object is null"));
    }

    /* QOpenGLFunctions is only a wrapper. On a broken/headless platform it can
     * exist while one of the entry points needed by this path is unavailable.
     * Check the dispatch table before any wrapper call that could otherwise
     * become a null control transfer (the hosted CI-1 failure was Rip=0). */
    static constexpr const char * requiredFunctions[] = {
        "glGetString", "glActiveTexture", "glBindTexture", "glTexParameteri",
        "glDrawArrays", "glReadPixels", "glFinish", "glViewport",
        "glClear", "glClearColor", "glDisable", "glGenTextures",
        "glDeleteTextures", "glGenFramebuffers", "glBindFramebuffer",
        "glFramebufferTexture2D", "glCheckFramebufferStatus"
    };
    for (const char * name : requiredFunctions)
    {
        if ( !context->getProcAddress(name) )
        {
            return fail(QStringLiteral("offscreen preview GL dispatch unavailable: %1")
                            .arg(QString::fromLatin1(name)));
        }
    }
    return true;
}

bool previewProcessingTextureIsReady(const QOpenGLTexture * texture)
{
    return texture && texture->isCreated() && texture->isStorageAllocated()
        && texture->textureId() != 0;
}

QOpenGLTexture * createLookupTexture()
{
    QOpenGLTexture * texture = new QOpenGLTexture(QOpenGLTexture::Target2D);
    texture->setFormat(QOpenGLTexture::RGBA16_UNorm);
    texture->setSize(kLutTextureEdge, kLutTextureEdge);
    texture->setMipLevels(1);
    texture->allocateStorage(QOpenGLTexture::RGBA, QOpenGLTexture::UInt16);
    texture->setWrapMode(QOpenGLTexture::ClampToEdge);
    texture->setMinMagFilters(QOpenGLTexture::Nearest, QOpenGLTexture::Nearest);
    return texture;
}

/* hue-vs / luma-vs curves are signed float[36000] in [-1,1]; an R32F texture
 * holds them exactly (the uint16 LUT path would quantize to ~3e-5 and break
 * bit-alignment with the CPU reference and the production float curves).
 * 256 * 141 = 36096 >= 36000 entries, sampled by integer index. */
constexpr int kHueVsCurveTextureWidth = 256;
constexpr int kHueVsCurveTextureHeight = 141;

QOpenGLTexture * createCurveTexture()
{
    QOpenGLTexture * texture = new QOpenGLTexture(QOpenGLTexture::Target2D);
    texture->setFormat(QOpenGLTexture::R32F);
    texture->setSize(kHueVsCurveTextureWidth, kHueVsCurveTextureHeight);
    texture->setMipLevels(1);
    texture->allocateStorage(QOpenGLTexture::Red, QOpenGLTexture::Float32);
    texture->setWrapMode(QOpenGLTexture::ClampToEdge);
    texture->setMinMagFilters(QOpenGLTexture::Nearest, QOpenGLTexture::Nearest);
    return texture;
}

QByteArray packCurveTextureR32F(const QByteArray & curveBytes)
{
    QByteArray packed(kHueVsCurveTextureWidth * kHueVsCurveTextureHeight
                      * static_cast<int>(sizeof(float)), Qt::Uninitialized);
    std::memset(packed.data(), 0, static_cast<size_t>(packed.size()));
    const int wanted = static_cast<int>(kHueVsCurveSamples * sizeof(float));
    if ( curveBytes.size() >= wanted )
    {
        std::memcpy(packed.data(), curveBytes.constData(), static_cast<size_t>(wanted));
    }
    return packed;
}

/* PLAYBACK-SEEK-RENDER-PARITY-1: the display shader's four hue-vs / luma-vs
 * curves in ONE RGBA32F texture (one curve per channel), so the stage costs one
 * sampler unit instead of four. */
QOpenGLTexture * createHueVsCurvesTexture()
{
    QOpenGLTexture * texture = new QOpenGLTexture(QOpenGLTexture::Target2D);
    texture->setFormat(QOpenGLTexture::RGBA32F);
    texture->setSize(kHueVsCurveTextureWidth, kHueVsCurveTextureHeight);
    texture->setMipLevels(1);
    texture->allocateStorage(QOpenGLTexture::RGBA, QOpenGLTexture::Float32);
    texture->setWrapMode(QOpenGLTexture::ClampToEdge);
    texture->setMinMagFilters(QOpenGLTexture::Nearest, QOpenGLTexture::Nearest);
    return texture;
}

/* The in-loop contrast curve has 65536 entries (16-bit luma index) = 256*256,
 * so it fills a full R32F lookup texture. A neutral (empty) curve packs to all
 * 1.0 so the multiply is inert. */
QOpenGLTexture * createContrastCurveTexture()
{
    QOpenGLTexture * texture = new QOpenGLTexture(QOpenGLTexture::Target2D);
    texture->setFormat(QOpenGLTexture::R32F);
    texture->setSize(kLutTextureEdge, kLutTextureEdge);
    texture->setMipLevels(1);
    texture->allocateStorage(QOpenGLTexture::Red, QOpenGLTexture::Float32);
    texture->setWrapMode(QOpenGLTexture::ClampToEdge);
    texture->setMinMagFilters(QOpenGLTexture::Nearest, QOpenGLTexture::Nearest);
    return texture;
}

/* The vignette mask is a full-frame R32F texture (one texel per source pixel,
 * raster-ordered to match the CPU debayered buffer). Dynamic width x height,
 * unlike the fixed-size LUT textures. */
QOpenGLTexture * createVignetteMaskTexture(int width, int height)
{
    QOpenGLTexture * texture = new QOpenGLTexture(QOpenGLTexture::Target2D);
    texture->setFormat(QOpenGLTexture::R32F);
    texture->setSize(width, height);
    texture->setMipLevels(1);
    texture->allocateStorage(QOpenGLTexture::Red, QOpenGLTexture::Float32);
    texture->setWrapMode(QOpenGLTexture::ClampToEdge);
    texture->setMinMagFilters(QOpenGLTexture::Nearest, QOpenGLTexture::Nearest);
    return texture;
}

/* 3D LUT cube as a dim x dim x dim RGBA32F volume texture (Target3D, core since
 * GL 1.2 / sampler3D in GLSL 110). The cube's flat index r + g*dim + b*dim^2 maps
 * to texel (r,g,b) row-major, so the shader samples the 8 corners directly. */
QOpenGLTexture * createLut3dTexture(int dim)
{
    QOpenGLTexture * texture = new QOpenGLTexture(QOpenGLTexture::Target3D);
    texture->setFormat(QOpenGLTexture::RGBA32F);
    texture->setSize(dim, dim, dim);
    texture->setMipLevels(1);
    texture->allocateStorage(QOpenGLTexture::RGBA, QOpenGLTexture::Float32);
    texture->setWrapMode(QOpenGLTexture::ClampToEdge);
    texture->setMinMagFilters(QOpenGLTexture::Nearest, QOpenGLTexture::Nearest);
    return texture;
}

/* 1D LUT as a dim x 1 RGBA32F texture (one texel per cube entry). */
QOpenGLTexture * createLut1dTexture(int dim)
{
    QOpenGLTexture * texture = new QOpenGLTexture(QOpenGLTexture::Target2D);
    texture->setFormat(QOpenGLTexture::RGBA32F);
    texture->setSize(dim, 1);
    texture->setMipLevels(1);
    texture->allocateStorage(QOpenGLTexture::RGBA, QOpenGLTexture::Float32);
    texture->setWrapMode(QOpenGLTexture::ClampToEdge);
    texture->setMinMagFilters(QOpenGLTexture::Nearest, QOpenGLTexture::Nearest);
    return texture;
}

/* Pack the raw RGB float cube (3 floats/entry) into RGBA32F (A=0) for upload. */
QByteArray packLutCubeRgba32F(const QByteArray & cubeBytes, int entries)
{
    QByteArray packed(entries * 4 * static_cast<int>(sizeof(float)), Qt::Uninitialized);
    float * dst = reinterpret_cast<float *>(packed.data());
    const float * src = reinterpret_cast<const float *>(cubeBytes.constData());
    const int srcFloats = cubeBytes.size() / static_cast<int>(sizeof(float));
    for (int e = 0; e < entries; ++e)
    {
        dst[e * 4 + 0] = (e * 3 + 0 < srcFloats) ? src[e * 3 + 0] : 0.0f;
        dst[e * 4 + 1] = (e * 3 + 1 < srcFloats) ? src[e * 3 + 1] : 0.0f;
        dst[e * 4 + 2] = (e * 3 + 2 < srcFloats) ? src[e * 3 + 2] : 0.0f;
        dst[e * 4 + 3] = 0.0f;
    }
    return packed;
}

QByteArray packContrastCurveR32F(const QByteArray & curveBytes)
{
    const int count = kLutTextureEdge * kLutTextureEdge;
    QByteArray packed(count * static_cast<int>(sizeof(float)), Qt::Uninitialized);
    float * dst = reinterpret_cast<float *>(packed.data());
    const int wanted = static_cast<int>(kInLoopContrastSamples * sizeof(float));
    if ( curveBytes.size() >= wanted )
    {
        std::memcpy(packed.data(), curveBytes.constData(), static_cast<size_t>(wanted));
    }
    else
    {
        for (int index = 0; index < count; ++index) dst[index] = 1.0f;
    }
    return packed;
}

QOpenGLTexture * createFrameTexture(int width, int height)
{
    QOpenGLTexture * texture = new QOpenGLTexture(QOpenGLTexture::Target2D);
    texture->setFormat(QOpenGLTexture::RGBA16_UNorm);
    texture->setSize(width, height);
    texture->setMipLevels(1);
    texture->allocateStorage(QOpenGLTexture::RGBA, QOpenGLTexture::UInt16);
    texture->setWrapMode(QOpenGLTexture::ClampToEdge);
    texture->setMinMagFilters(QOpenGLTexture::Nearest, QOpenGLTexture::Nearest);
    return texture;
}

void packRgb16Into(uint16_t * packedValues, const uint16_t * inputRgb16, int pixelCount)
{
    for (int pixelIndex = 0; pixelIndex < pixelCount; ++pixelIndex)
    {
        packedValues[pixelIndex * 4 + 0] = inputRgb16[pixelIndex * 3 + 0];
        packedValues[pixelIndex * 4 + 1] = inputRgb16[pixelIndex * 3 + 1];
        packedValues[pixelIndex * 4 + 2] = inputRgb16[pixelIndex * 3 + 2];
        packedValues[pixelIndex * 4 + 3] = 65535;
    }
}

QByteArray packRgb16Texture(const uint16_t * inputRgb16, int pixelCount)
{
    QByteArray packed(static_cast<int>(pixelCount * 4u * sizeof(uint16_t)), Qt::Uninitialized);
    packRgb16Into(reinterpret_cast<uint16_t *>(packed.data()), inputRgb16, pixelCount);
    return packed;
}

void unpackRgb16Readback(const QByteArray & readbackRgba16,
                         uint16_t * outputRgb16,
                         int width,
                         int height)
{
    const uint16_t * pixels = reinterpret_cast<const uint16_t *>(readbackRgba16.constData());
    for (int y = 0; y < height; ++y)
    {
        const int sourceY = height - 1 - y;
        for (int x = 0; x < width; ++x)
        {
            const int sourceIndex = (sourceY * width + x) * 4;
            const int destIndex = (y * width + x) * 3;
            outputRgb16[destIndex + 0] = pixels[sourceIndex + 0];
            outputRgb16[destIndex + 1] = pixels[sourceIndex + 1];
            outputRgb16[destIndex + 2] = pixels[sourceIndex + 2];
        }
    }
}

bool buildSubsetProgram(QOpenGLShaderProgram * program, QString * reason)
{
    if ( !program ) return false;

    const QByteArray vertexShader = gpuPreviewProcessingVertexShaderSource();
    const QByteArray fragmentShader = gpuPreviewProcessingSubsetFragmentShaderSource();
    if ( !program->addShaderFromSourceCode(QOpenGLShader::Vertex, vertexShader)
      || !program->addShaderFromSourceCode(QOpenGLShader::Fragment, fragmentShader)
      || !program->link() )
    {
        if ( reason )
        {
            *reason = QStringLiteral("QOpenGLShaderProgram preview-processing subset setup failed: %1")
                .arg(program->log());
        }
        return false;
    }
    return true;
}

bool makePreviewProcessingContextCurrent(QOffscreenSurface * surface,
                                         QOpenGLContext * context,
                                         QOpenGLFunctions ** functions,
                                         QString * reason,
                                         QString * rendererDescription)
{
    auto fail = [&](const QString & why) -> bool
    {
        if ( reason ) *reason = why;
        if ( rendererDescription && rendererDescription->isEmpty() )
        {
            *rendererDescription = QStringLiteral("unknown");
        }
        return false;
    };

    if ( !qobject_cast<QGuiApplication *>(QCoreApplication::instance()) )
    {
        return fail(QStringLiteral("QOffscreenSurface requires a QGuiApplication instance"));
    }

    if ( !surface || !context ) return fail(QStringLiteral("QOffscreenSurface setup received null objects"));

    const QSurfaceFormat format = previewProcessingSurfaceFormat();
    surface->setFormat(format);
    surface->create();
    if ( !surface->isValid() )
    {
        return fail(QStringLiteral("QOffscreenSurface creation failed"));
    }

    context->setFormat(surface->requestedFormat());
    if ( !context->create() )
    {
        return fail(QStringLiteral("QOpenGLContext creation failed"));
    }

    if ( !context->makeCurrent(surface) )
    {
        return fail(QStringLiteral("QOffscreenSurface makeCurrent failed"));
    }

    QOpenGLFunctions * glFunctions = context->functions();
    if ( !glFunctions )
    {
        context->doneCurrent();
        return fail(QStringLiteral("QOpenGLContext did not expose QOpenGLFunctions"));
    }

    if ( !previewProcessingGlDispatchIsReady(context, glFunctions, reason) )
    {
        context->doneCurrent();
        return fail(reason ? *reason
                           : QStringLiteral("offscreen preview GL dispatch unavailable"));
    }

    const QString renderer = rendererDescriptionFromFunctions(glFunctions);
    if ( rendererDescription ) *rendererDescription = renderer;
    if ( functions ) *functions = glFunctions;

    /* GPU preview is hardware-only in production: a software rasterizer (llvmpipe,
     * WARP, ...) is slower than the CPU path and offers no benefit, so it is
     * rejected and the caller falls back to CPU. The MLVAPP_GPU_PREVIEW_ALLOW_SOFTWARE
     * diagnostic escape hatch (off by default) lets the CPU-vs-GPU parity harness
     * validate shader *logic* on a software GL backend in headless CI, where no
     * hardware GPU is available; it never changes default/production behaviour. */
    if ( gpuPreviewProcessingRendererIsSoftware(renderer)
      && !envFlagEnabled(qgetenv("MLVAPP_GPU_PREVIEW_ALLOW_SOFTWARE")) )
    {
        context->doneCurrent();
        return fail(QStringLiteral("software rasterizer renderer: %1").arg(renderer));
    }

    return true;
}
}

const char * gpuPreviewProcessingEnvironmentVariableName(void)
{
    return "MLVAPP_EXPERIMENTAL_GPU_PROCESSING";
}

bool gpuPreviewProcessingRequestedByEnvironment(void)
{
    return envFlagEnabled(qgetenv(gpuPreviewProcessingEnvironmentVariableName()));
}

QByteArray gpuPreviewProcessingVertexShaderSource(void)
{
    return QByteArrayLiteral(
        "attribute vec2 position;\n"
        "attribute vec2 texCoord;\n"
        "varying vec2 vTexCoord;\n"
        "void main()\n"
        "{\n"
        "    gl_Position = vec4(position, 0.0, 1.0);\n"
        "    vTexCoord = texCoord;\n"
        "}\n");
}

QByteArray gpuPreviewProcessingDisplayFragmentShaderSource(void)
{
    return QByteArrayLiteral(
        "uniform sampler2D frameTexture;\n"
        "uniform sampler2D levelsLut;\n"
        "uniform sampler2D matrixLutR;\n"
        "uniform sampler2D matrixLutG;\n"
        "uniform sampler2D matrixLutB;\n"
        "uniform sampler2D gammaLut;\n"
        "uniform sampler2D inLoopContrastCurve;\n"
        "uniform sampler2D shadowsHighlightsBlurTexture;\n"
        "uniform sampler2D shadowsHighlightsCurve;\n"
        "uniform vec2 textureSize;\n"
        "uniform int frameTextureMode;\n"
        "uniform int samplingMode;\n"
        "uniform float zebraEnabled;\n"
        "uniform float zebraUnderThreshold;\n"
        "uniform float zebraOverThreshold;\n"
        "uniform float previewProcessingEnabled;\n"
        "uniform float previewUseCameraMatrix;\n"
        "uniform float previewApplyGamutCompression;\n"
        "uniform float previewPreCameraClamp;\n"
        "uniform vec3 previewProperWbRow0;\n"
        "uniform vec3 previewProperWbRow1;\n"
        "uniform vec3 previewProperWbRow2;\n"
        "uniform vec3 previewRgbToY;\n"
        "uniform float previewApplyInLoopContrast;\n"
        "uniform float previewApplyShadowsHighlights;\n"
        "uniform float previewShadowsHighlightsCurveIndexMask;\n"
        "uniform float previewApplyVibrance;\n"
        "uniform float previewVibrance;\n"
        /* PLAYBACK-SEEK-RENDER-PARITY-1: the post-gamma creative chain, in the
         * engine's order (raw_processing.c creative block; direct8 kernel
         * ~298-369): hue-vs -> vibrance -> saturation -> toning -> creative
         * curves (S-curve + gradation, composed) -> AgX inverse; AgX forward
         * sits after the camera matrix / gamut compression. */
        "uniform sampler2D creativeCurveLut;\n"
        "uniform sampler2D hueVsCurves;\n"
        "uniform float previewApplyCreativeCurves;\n"
        "uniform float previewApplySaturation;\n"
        "uniform float previewSaturation;\n"
        "uniform float previewApplyToning;\n"
        "uniform vec3 previewToningGain;\n"
        "uniform float previewApplyHueVs;\n"
        "uniform float previewApplyAgx;\n"
        "uniform vec3 previewAgxFwd0;\n"
        "uniform vec3 previewAgxFwd1;\n"
        "uniform vec3 previewAgxFwd2;\n"
        "uniform vec3 previewAgxInv0;\n"
        "uniform vec3 previewAgxInv1;\n"
        "uniform vec3 previewAgxInv2;\n"
        "uniform float shadowsHighlightsBlurQuarter;\n"
        "uniform vec2 shadowsHighlightsBlurSize;\n"
        "varying vec2 vTexCoord;\n"
        /* PLAYBACK-SH-OFF-CPU-PATH-1: the quarter-res S/H frame state. The
         * texture holds the engine's quarter-res RBF output; shBlurFullAt
         * reproduces its two rgb_u16_upsample_2x_bilinear stages
         * (raw_processing.c) in exact integer arithmetic: even/even copies the
         * source texel, odd columns/rows average with the next texel (clamped
         * to the last one) and truncate, odd/odd averages four and truncates.
         * All values stay below 2^19, so float math is exact. */
        "vec3 shBlurQuarterTexel(vec2 q)\n"
        "{\n"
        "    return floor(texture2D(shadowsHighlightsBlurTexture, (q + vec2(0.5)) / shadowsHighlightsBlurSize).rgb * 65535.0 + 0.5);\n"
        "}\n"
        "vec3 shBlurHalfAt(vec2 h)\n"
        "{\n"
        "    vec2 b = floor(h * 0.5);\n"
        "    vec2 o = h - b * 2.0;\n"
        "    vec2 n = min(b + vec2(1.0), shadowsHighlightsBlurSize - vec2(1.0));\n"
        "    vec3 p00 = shBlurQuarterTexel(b);\n"
        "    if (o.x < 0.5)\n"
        "    {\n"
        "        if (o.y < 0.5) return p00;\n"
        "        return floor((p00 + shBlurQuarterTexel(vec2(b.x, n.y))) * 0.5);\n"
        "    }\n"
        "    vec3 p01 = shBlurQuarterTexel(vec2(n.x, b.y));\n"
        "    if (o.y < 0.5) return floor((p00 + p01) * 0.5);\n"
        "    return floor((p00 + p01 + shBlurQuarterTexel(vec2(b.x, n.y)) + shBlurQuarterTexel(n)) * 0.25);\n"
        "}\n"
        "vec3 shBlurFullAt(vec2 p)\n"
        "{\n"
        "    vec2 b = floor(p * 0.5);\n"
        "    vec2 o = p - b * 2.0;\n"
        "    vec2 n = min(b + vec2(1.0), shadowsHighlightsBlurSize * 2.0 - vec2(1.0));\n"
        "    vec3 p00 = shBlurHalfAt(b);\n"
        "    if (o.x < 0.5)\n"
        "    {\n"
        "        if (o.y < 0.5) return p00;\n"
        "        return floor((p00 + shBlurHalfAt(vec2(b.x, n.y))) * 0.5);\n"
        "    }\n"
        "    vec3 p01 = shBlurHalfAt(vec2(n.x, b.y));\n"
        "    if (o.y < 0.5) return floor((p00 + p01) * 0.5);\n"
        "    return floor((p00 + p01 + shBlurHalfAt(vec2(b.x, n.y)) + shBlurHalfAt(n)) * 0.25);\n"
        "}\n"
        "float cubicWeight(float x)\n"
        "{\n"
        "    x = abs(x);\n"
        "    if (x <= 1.0)\n"
        "    {\n"
        "        return ((1.5 * x - 2.5) * x * x) + 1.0;\n"
        "    }\n"
        "    if (x < 2.0)\n"
        "    {\n"
        "        return (((-0.5 * x + 2.5) * x) - 4.0) * x + 2.0;\n"
        "    }\n"
        "    return 0.0;\n"
        "}\n"
        "vec4 sampleBicubic(vec2 uv)\n"
        "{\n"
        "    vec2 coord = uv * textureSize - 0.5;\n"
        "    vec2 base = floor(coord);\n"
        "    vec2 f = coord - base;\n"
        "    vec4 sum = vec4(0.0);\n"
        "    float totalWeight = 0.0;\n"
        "    for (int j = -1; j <= 2; ++j)\n"
        "    {\n"
        "        for (int i = -1; i <= 2; ++i)\n"
        "        {\n"
        "            float wx = cubicWeight(float(i) - f.x);\n"
        "            float wy = cubicWeight(float(j) - f.y);\n"
        "            float w = wx * wy;\n"
        "            vec2 sampleCoord = (base + vec2(float(i), float(j)) + 0.5) / textureSize;\n"
        "            sum += texture2D(frameTexture, sampleCoord) * w;\n"
        "            totalWeight += w;\n"
        "        }\n"
        "    }\n"
        "    if (totalWeight <= 0.0)\n"
        "    {\n"
        "        return texture2D(frameTexture, uv);\n"
        "    }\n"
        "    return sum / totalWeight;\n"
        "}\n"
        "float sampleBayerRaw(vec2 logicalPixel)\n"
        "{\n"
        "    vec2 clamped = clamp(logicalPixel, vec2(0.0), textureSize - vec2(1.0));\n"
        "    vec2 uv = vec2(clamped.x + 0.5, clamped.y + 0.5) / textureSize;\n"
        "    return texture2D(frameTexture, uv).r;\n"
        "}\n"
        "vec3 debayerBilinearRggb(vec2 outputPixel)\n"
        "{\n"
        "    vec2 corePixel = clamp(outputPixel, vec2(1.0), textureSize - vec2(2.0));\n"
        "    float xParity = mod(corePixel.x, 2.0);\n"
        "    float yParity = mod(corePixel.y, 2.0);\n"
        "    float raw = sampleBayerRaw(corePixel);\n"
        "    float up = sampleBayerRaw(corePixel + vec2(0.0, -1.0));\n"
        "    float down = sampleBayerRaw(corePixel + vec2(0.0, 1.0));\n"
        "    float left = sampleBayerRaw(corePixel + vec2(-1.0, 0.0));\n"
        "    float right = sampleBayerRaw(corePixel + vec2(1.0, 0.0));\n"
        "    float upLeft = sampleBayerRaw(corePixel + vec2(-1.0, -1.0));\n"
        "    float upRight = sampleBayerRaw(corePixel + vec2(1.0, -1.0));\n"
        "    float downLeft = sampleBayerRaw(corePixel + vec2(-1.0, 1.0));\n"
        "    float downRight = sampleBayerRaw(corePixel + vec2(1.0, 1.0));\n"
        "    if (xParity < 0.5 && yParity < 0.5)\n"
        "    {\n"
        "        return vec3(raw,\n"
        "                    (up + down + left + right) * 0.25,\n"
        "                    (upLeft + upRight + downLeft + downRight) * 0.25);\n"
        "    }\n"
        "    if (xParity > 0.5 && yParity > 0.5)\n"
        "    {\n"
        "        return vec3((upLeft + upRight + downLeft + downRight) * 0.25,\n"
        "                    (up + down + left + right) * 0.25,\n"
        "                    raw);\n"
        "    }\n"
        "    if (xParity > 0.5)\n"
        "    {\n"
        "        return vec3((left + right) * 0.5,\n"
        "                    raw,\n"
        "                    (up + down) * 0.5);\n"
        "    }\n"
        "    return vec3((up + down) * 0.5,\n"
        "                raw,\n"
        "                (left + right) * 0.5);\n"
        "}\n"
        "vec4 sampleFrame(vec2 uv)\n"
        "{\n"
        "    if (frameTextureMode == 1)\n"
        "    {\n"
        "        vec2 outputPixel = floor(vec2(uv.x * textureSize.x,\n"
        "                                      (1.0 - uv.y) * textureSize.y));\n"
        "        return vec4(debayerBilinearRggb(outputPixel), 1.0);\n"
        "    }\n"
        "    if (samplingMode == 2)\n"
        "    {\n"
        "        return sampleBicubic(uv);\n"
        "    }\n"
        "    return texture2D(frameTexture, uv);\n"
        "}\n"
        "float sampleU16Lut(sampler2D lut, float value)\n"
        "{\n"
        "    float clamped = clamp(value, 0.0, 1.0);\n"
        "    float index = floor(clamped * 65535.0 + 0.5);\n"
        "    float x = mod(index, 256.0);\n"
        "    float y = floor(index / 256.0);\n"
        "    vec2 uv = (vec2(x, y) + vec2(0.5)) / vec2(256.0, 256.0);\n"
        "    return texture2D(lut, uv).r;\n"
        "}\n"
        /* CUDA-PLAYBACK-LOOK-PARITY-1-LAND r2: the UNCLAMPED diagonal-matrix
         * (WB) value in 16-bit code units. The matrix LUT textures carry the
         * 16-bit clamped value in R (what sampleU16Lut reads) and the full
         * value split across G (low 16 bits) and B (bits 16..19), see
         * gpuPreviewProcessingPackMatrixLookupTextureRgba16. The engine
         * multiplies this unclamped value by the contrast / shadows-highlights
         * factors and clamps afterwards, so a WB-boosted channel above 65535
         * must survive until then. */
        "float sampleMatrixRaw(sampler2D lut, float value)\n"
        "{\n"
        "    float clamped = clamp(value, 0.0, 1.0);\n"
        "    float index = floor(clamped * 65535.0 + 0.5);\n"
        "    float x = mod(index, 256.0);\n"
        "    float y = floor(index / 256.0);\n"
        "    vec2 uv = (vec2(x, y) + vec2(0.5)) / vec2(256.0, 256.0);\n"
        "    vec4 texel = texture2D(lut, uv);\n"
        "    return floor(texel.g * 65535.0 + 0.5) + floor(texel.b * 65535.0 + 0.5) * 65536.0 - 1048576.0;\n"
        "}\n"
        /* LUT read by INTEGER index (the engine's pre_calc_gamma[pix[i]]). */
        "float sampleU16LutIndex(sampler2D lut, float index)\n"
        "{\n"
        "    float i = clamp(index, 0.0, 65535.0);\n"
        "    float x = mod(i, 256.0);\n"
        "    float y = floor(i / 256.0);\n"
        "    vec2 uv = (vec2(x, y) + vec2(0.5)) / vec2(256.0, 256.0);\n"
        "    return texture2D(lut, uv).r;\n"
        "}\n"
        /* PLAYBACK-SEEK-RENDER-PARITY-1: the whole RGBA texel of a 256x256
         * lookup at an integer 16-bit index (the composed creative curves keep
         * one per-channel table in each of R, G, B). */
        "vec4 sampleU16LutTexel(sampler2D lut, float index)\n"
        "{\n"
        "    float i = clamp(index, 0.0, 65535.0);\n"
        "    float x = mod(i, 256.0);\n"
        "    float y = floor(i / 256.0);\n"
        "    vec2 uv = (vec2(x, y) + vec2(0.5)) / vec2(256.0, 256.0);\n"
        "    return texture2D(lut, uv);\n"
        "}\n"
        /* hue-vs / luma-vs curves: float[36000] packed 256 x 141 (one curve per
         * channel), read by integer index like the engine's curve[(uint16_t)x]. */
        "vec4 sampleHueVsCurves(float idx)\n"
        "{\n"
        "    float i = clamp(idx, 0.0, 35999.0);\n"
        "    float x = mod(i, 256.0);\n"
        "    float y = floor(i / 256.0);\n"
        "    vec2 uv = (vec2(x, y) + vec2(0.5)) / vec2(256.0, 141.0);\n"
        "    return texture2D(hueVsCurves, uv);\n"
        "}\n"
        /* fromRGBtoHSV / fromHSVtoRGB of raw_processing.c, as the subset shader. */
        "vec3 displayRGBtoHSV(vec3 rgb)\n"
        "{\n"
        "    float V = max(rgb.r, max(rgb.g, rgb.b));\n"
        "    float delta = V - min(rgb.r, min(rgb.g, rgb.b));\n"
        "    float H = 0.0;\n"
        "    float S = 0.0;\n"
        "    if (delta >= 1.17549435e-38)\n"
        "    {\n"
        "        S = delta / V;\n"
        "        if (rgb.r >= V)\n"
        "        {\n"
        "            H = (rgb.g - rgb.b) / delta;\n"
        "            if (H < 0.0) H += 6.0;\n"
        "        }\n"
        "        else if (rgb.g >= V)\n"
        "        {\n"
        "            H = 2.0 + (rgb.b - rgb.r) / delta;\n"
        "        }\n"
        "        else\n"
        "        {\n"
        "            H = 4.0 + (rgb.r - rgb.g) / delta;\n"
        "        }\n"
        "    }\n"
        "    return vec3(H * 60.0, S, V);\n"
        "}\n"
        "vec3 displayHSVtoRGB(vec3 hsv)\n"
        "{\n"
        "    if (hsv.y < 1.17549435e-38)\n"
        "    {\n"
        "        return vec3(hsv.z);\n"
        "    }\n"
        "    float h = hsv.x / 60.0;\n"
        "    float fi = floor(h);\n"
        "    int i = int(fi);\n"
        "    float f = h - fi;\n"
        "    float p = hsv.z * (1.0 - hsv.y);\n"
        "    if (mod(fi, 2.0) >= 0.5)\n"
        "    {\n"
        "        float q = hsv.z * (1.0 - (hsv.y * f));\n"
        "        if (i == 1) return vec3(q, hsv.z, p);\n"
        "        else if (i == 3) return vec3(p, q, hsv.z);\n"
        "        return vec3(hsv.z, p, q);\n"
        "    }\n"
        "    float t = hsv.z * (1.0 - (hsv.y * (1.0 - f)));\n"
        "    if (i == 0) return vec3(hsv.z, t, p);\n"
        "    else if (i == 2) return vec3(p, hsv.z, t);\n"
        "    return vec3(t, p, hsv.z);\n"
        "}\n"
        "float sampleContrastCurve(sampler2D curve, float idx)\n"
        "{\n"
        "    float i = clamp(idx, 0.0, 65535.0);\n"
        "    float x = mod(i, 256.0);\n"
        "    float y = floor(i / 256.0);\n"
        "    vec2 uv = (vec2(x, y) + vec2(0.5)) / vec2(256.0, 256.0);\n"
        "    return texture2D(curve, uv).r;\n"
        "}\n"
        "vec3 truncToZero(vec3 v)\n"
        "{\n"
        "    return sign(v) * floor(abs(v));\n"
        "}\n"
        "float reinhardTonemap(float x)\n"
        "{\n"
        "    return (x < 0.0) ? x : x / (1.0 + x);\n"
        "}\n"
        "float reinhardForColour(float x)\n"
        "{\n"
        "    return (x < 0.5) ? x : (reinhardTonemap((x - 0.5) / 0.5) * 0.5 + 0.5);\n"
        "}\n"
        "float reinhardForBlue(float x)\n"
        "{\n"
        "    return (x < 0.7) ? x : (reinhardTonemap((x - 0.7) / 0.3) * 0.3 + 0.7);\n"
        "}\n"
        "vec3 applyPreviewProcessing(vec3 color)\n"
        "{\n"
        "    if (previewProcessingEnabled <= 0.5)\n"
        "    {\n"
        "        return color;\n"
        "    }\n"
        "    vec3 leveled = vec3(sampleU16Lut(levelsLut, color.r), sampleU16Lut(levelsLut, color.g), sampleU16Lut(levelsLut, color.b));\n"
        "    vec3 diagonal = vec3(sampleMatrixRaw(matrixLutR, leveled.r), sampleMatrixRaw(matrixLutG, leveled.g), sampleMatrixRaw(matrixLutB, leveled.b));\n"
        "    float expoCorrection = 1.0;\n"
        "    if (previewApplyShadowsHighlights > 0.5)\n"
        "    {\n"
        /* CUDA-PLAYBACK-LOOK-PARITY-1: this display shader's vTexCoord is NOT
         * y-flipped for the already-debayered recon texture (frameTextureMode
         * == 0 samples frameTexture at vTexCoord directly, see sampleFrame
         * above / GpuDisplayWindow's quad comment) -- unlike the subset
         * shader's `1.0 - vTexCoord.y` convention. The blur texture is
         * uploaded in the same row-major raster order as the recon frame
         * data it was computed from, so it is sampled the same (unflipped)
         * way here to stay pixel-aligned with the frame this shader samples. */
        "        vec2 shfc = vTexCoord * textureSize;\n"
        "        vec3 shBlur = (shadowsHighlightsBlurQuarter > 0.5)\n"
        "            ? shBlurFullAt(floor(shfc))\n"
        "            : floor(texture2D(shadowsHighlightsBlurTexture, (floor(shfc) + vec2(0.5)) / textureSize).rgb * 65535.0 + 0.5);\n"
        "        float shBval = shBlur.r;\n"
        "        if (previewShadowsHighlightsCurveIndexMask <= 0.5)\n"
        "        {\n"
        "            float shR = sampleMatrixRaw(matrixLutR, shBlur.r / 65535.0);\n"
        "            float shG = sampleMatrixRaw(matrixLutG, shBlur.g / 65535.0);\n"
        "            float shB = sampleMatrixRaw(matrixLutB, shBlur.b / 65535.0);\n"
        "            shBval = floor((shR * 4.0 + shG * 11.0 + shB) / 16.0);\n"
        "        }\n"
        "        expoCorrection *= sampleContrastCurve(shadowsHighlightsCurve, shBval);\n"
        "    }\n"
        "    if (previewApplyInLoopContrast > 0.5)\n"
        "    {\n"
        "        float cval = floor((diagonal.r * 4.0 + diagonal.g * 11.0 + diagonal.b) / 16.0);\n"
        "        expoCorrection *= sampleContrastCurve(inLoopContrastCurve, cval);\n"
        "    }\n"
        /* CUDA-PLAYBACK-LOOK-PARITY-2: the DECLARED PARITY REFERENCE is the CPU
         * preview route (direct8 when the receipt is eligible and the input is
         * cheap, else the generic 16-bit loop); previewPreCameraClamp is that
         * route's behaviour, decided by the engine (processingCpuRoutePreCameraClamps).
         * Clamped route: the engine multiplies the UNclamped diagonal value by
         * expo_correction and stores pix[i] = (uint16_t)LIMIT16(...) -- clamp, then
         * truncate -- BEFORE the camera matrix (generic loop raw_processing.c ~3420;
         * direct8 kernel only with AgX or contrast/S-H, raw_processing_8bit_kernel.inc
         * ~189-197). Unclamped route (direct8 with none of them, or the 16-bit
         * basic-matrix branch): the float diagonal value goes straight into the
         * camera matrix. */
        "    vec3 pix = diagonal * expoCorrection;\n"
        "    if (previewPreCameraClamp > 0.5)\n"
        "    {\n"
        "        pix = floor(clamp(pix, 0.0, 65535.0));\n"
        "    }\n"
        /* From here on `pix` is in 16-bit CODE units, like the engine's uint16
         * pix[]. The ratios in the gamut compression are scale-invariant; only
         * the near-zero-denominator guard is scaled (1e-8 * 65535). */
        "    if (previewUseCameraMatrix > 0.5)\n"
        "    {\n"
        "        vec3 wbApplied = vec3(dot(previewProperWbRow0, pix), dot(previewProperWbRow1, pix), dot(previewProperWbRow2, pix));\n"
        "        if (previewApplyGamutCompression > 0.5)\n"
        "        {\n"
        "            float Y = dot(previewRgbToY, wbApplied);\n"
        "            float minChannel = min(min(wbApplied.r, wbApplied.g), wbApplied.b);\n"
        "            vec3 gamutReference = vec3(-(reinhardForColour((Y != 0.0) ? ((Y - wbApplied.r) / Y) : 0.0) * Y) + Y,\n"
        "                                      -(reinhardTonemap((Y != 0.0) ? ((Y - wbApplied.g) / Y) : 0.0) * Y) + Y,\n"
        "                                      -(reinhardForBlue((Y != 0.0) ? ((Y - wbApplied.b) / Y) : 0.0) * Y) + Y);\n"
        "            float gamutMin = min(min(gamutReference.r, gamutReference.g), gamutReference.b);\n"
        "            float desaturateFactor = 1.0;\n"
        "            float denom = Y - minChannel;\n"
        "            if (Y > 0.0 && abs(denom) > 0.00065535)\n"
        "            {\n"
        "                desaturateFactor = (Y - gamutMin) / denom;\n"
        "            }\n"
        "            wbApplied = (wbApplied - vec3(Y)) * desaturateFactor + vec3(Y);\n"
        "        }\n"
        "        pix = wbApplied;\n"
        /* PLAYBACK-SEEK-RENDER-PARITY-1: AgX forward, inside the camera-matrix
         * block like the engine (raw_processing.c ~3591): clip negatives, the
         * compressed-gamut matrix, then LIMIT16 stored to uint16. */
        "        if (previewApplyAgx > 0.5)\n"
        "        {\n"
        "            vec3 av = max(pix, 0.0);\n"
        "            pix = floor(clamp(vec3(dot(previewAgxFwd0, av), dot(previewAgxFwd1, av), dot(previewAgxFwd2, av)), 0.0, 65535.0));\n"
        "        }\n"
        "    }\n"
        /* Clamped route: pix[i] = LIMIT16(result) stored to uint16 (truncation),
         * then pre_calc_gamma[pix[i]] (raw_processing.c ~3498, ~3555).
         * Unclamped route: pre_calc_gamma[LIMIT16((uint32_t)result)]
         * (raw_processing_8bit_kernel.inc ~287, and the intrinsics kernel
         * deliberately): truncation toward zero, and a result at or below -1 wraps
         * to a huge uint32 which LIMIT16 turns into 65535 -- reproduced, not
         * "fixed"; the gamut step keeps real pixels from reaching it. */
        "    vec3 gammaIndex = floor(clamp(pix, 0.0, 65535.0));\n"
        "    if (previewPreCameraClamp <= 0.5)\n"
        "    {\n"
        "        vec3 truncated = truncToZero(pix);\n"
        "        gammaIndex = vec3(truncated.r < 0.0 ? 65535.0 : min(truncated.r, 65535.0),\n"
        "                          truncated.g < 0.0 ? 65535.0 : min(truncated.g, 65535.0),\n"
        "                          truncated.b < 0.0 ? 65535.0 : min(truncated.b, 65535.0));\n"
        "    }\n"
        "    vec3 result = vec3(sampleU16LutIndex(gammaLut, gammaIndex.r), sampleU16LutIndex(gammaLut, gammaIndex.g), sampleU16LutIndex(gammaLut, gammaIndex.b));\n"
        /* PLAYBACK-SEEK-RENDER-PARITY-1: hue-vs / luma-vs curves, first in the
         * creative block (raw_processing.c, "Code for HueVs"). Works on the
         * integer 16-bit pixel like the engine's pix[]. */
        "    if (previewApplyHueVs > 0.5)\n"
        "    {\n"
        "        vec3 hp = floor(result * 65535.0 + 0.5);\n"
        "        vec3 hsv = displayRGBtoHSV(hp / 65535.0);\n"
        "        float hsat = 0.0;\n"
        "        if (!(hp.r == 0.0 && hp.g == 0.0 && hp.b == 0.0))\n"
        "        {\n"
        "            float hbig = max(max(hp.r, hp.g), hp.b);\n"
        "            float hsmall = min(min(hp.r, hp.g), hp.b);\n"
        "            hsat = (hbig - hsmall) / hbig;\n"
        "        }\n"
        "        hsat = 2.0 * hsat / (hsat * hsat + 1.0);\n"
        "        hsat = min(hsat, 1.0);\n"
        "        vec4 hueCurves = sampleHueVsCurves(floor(hsv.x * 100.0));\n"
        "        hsv.z *= 1.0 + (hueCurves.b * hsat * 2.0);\n"
        "        hsv.z = max(hsv.z, 0.0);\n"
        "        hsv.y *= 1.0 + (hueCurves.g * 2.0);\n"
        "        hsv.y = max(hsv.y, 0.0);\n"
        "        hsv.x += 60.0 * hueCurves.r;\n"
        "        if (hsv.x < 0.0) hsv.x += 360.0;\n"
        "        else if (hsv.x >= 360.0) hsv.x -= 360.0;\n"
        "        hsv.y *= 1.0 + (sampleHueVsCurves(floor(hsv.z * 36000.0)).a * 2.0);\n"
        "        hsv.y = max(hsv.y, 0.0);\n"
        "        result = floor(clamp(displayHSVtoRGB(hsv) * 65535.0 + 0.5, 0.0, 65535.0)) / 65535.0;\n"
        "    }\n"
        "    if (previewApplyVibrance > 0.5)\n"
        "    {\n"
        "        vec3 vv = floor(result * 65535.0 + 0.5);\n"
        "        float vibY = floor((vv.r * 4.0 + vv.g * 11.0 + vv.b) / 16.0);\n"
        "        vec3 vpix0 = truncToZero((vv - vec3(vibY)) * previewVibrance) + vec3(vibY);\n"
        "        if (previewVibrance > 1.0)\n"
        "        {\n"
        "            float vbig = max(max(vv.r, vv.g), vv.b);\n"
        "            float vsmall = min(min(vv.r, vv.g), vv.b);\n"
        "            float vs = (vbig > 0.0) ? (vbig - vsmall) / vbig : 0.0;\n"
        "            vs = 2.0 * vs / (vs * vs + 1.0);\n"
        "            vs = min(vs, 1.0);\n"
        "            result = clamp(vv * vs + vpix0 * (1.0 - vs), 0.0, 65535.0) / 65535.0;\n"
        "        }\n"
        "        else\n"
        "        {\n"
        "            result = clamp(vpix0, 0.0, 65535.0) / 65535.0;\n"
        "        }\n"
        "    }\n"
        /* PLAYBACK-SEEK-RENDER-PARITY-1: saturation (pre_calc_sat: trunc((pix -
         * Y1) * sat) + Y1, LIMIT16), toning (pix * (dry + wet), truncated), the
         * creative curves (S-curve + lightening, then gradation Y and R/G/B, one
         * composed per-channel table) and the AgX inverse, in engine order. */
        "    if (previewApplySaturation > 0.5)\n"
        "    {\n"
        "        vec3 sv = floor(result * 65535.0 + 0.5);\n"
        "        float satY = floor((sv.r * 4.0 + sv.g * 11.0 + sv.b) / 16.0);\n"
        "        result = clamp(truncToZero((sv - vec3(satY)) * previewSaturation) + vec3(satY), 0.0, 65535.0) / 65535.0;\n"
        "    }\n"
        "    if (previewApplyToning > 0.5)\n"
        "    {\n"
        "        vec3 tv = floor(result * 65535.0 + 0.5);\n"
        "        result = clamp(floor(tv * previewToningGain), 0.0, 65535.0) / 65535.0;\n"
        "    }\n"
        "    if (previewApplyCreativeCurves > 0.5)\n"
        "    {\n"
        "        vec3 cv = floor(result * 65535.0 + 0.5);\n"
        "        result = vec3(sampleU16LutTexel(creativeCurveLut, cv.r).r,\n"
        "                      sampleU16LutTexel(creativeCurveLut, cv.g).g,\n"
        "                      sampleU16LutTexel(creativeCurveLut, cv.b).b);\n"
        "    }\n"
        "    if (previewApplyAgx > 0.5)\n"
        "    {\n"
        "        vec3 iv = floor(result * 65535.0 + 0.5);\n"
        "        result = floor(clamp(vec3(dot(previewAgxInv0, iv), dot(previewAgxInv1, iv), dot(previewAgxInv2, iv)), 0.0, 65535.0)) / 65535.0;\n"
        "    }\n"
        "    return result;\n"
        "}\n"
        "vec4 applyDisplayProcessing(vec4 color)\n"
        "{\n"
        "    color.rgb = applyPreviewProcessing(color.rgb);\n"
        "    if (zebraEnabled > 0.5)\n"
        "    {\n"
        "        float maxChannel = max(max(color.r, color.g), color.b);\n"
        "        float minChannel = min(min(color.r, color.g), color.b);\n"
        "        float lightness = (maxChannel + minChannel) * 0.5;\n"
        "        if (lightness >= zebraOverThreshold)\n"
        "        {\n"
        "            return vec4(1.0, 0.0, 0.0, color.a);\n"
        "        }\n"
        "        if (lightness <= zebraUnderThreshold)\n"
        "        {\n"
        "            return vec4(0.0, 0.0, 1.0, color.a);\n"
        "        }\n"
        "    }\n"
        "    return color;\n"
        "}\n"
        "void main()\n"
        "{\n"
        "    vec4 sampledColor = sampleFrame(vTexCoord);\n"
        "    gl_FragColor = applyDisplayProcessing(sampledColor);\n"
        "}\n");
}

QByteArray gpuPreviewProcessingSubsetFragmentShaderSource(void)
{
    return QByteArrayLiteral(
        "uniform sampler2D frameTexture;\n"
        "uniform sampler2D levelsLut;\n"
        "uniform sampler2D matrixLutR;\n"
        "uniform sampler2D matrixLutG;\n"
        "uniform sampler2D matrixLutB;\n"
        "uniform sampler2D gammaLut;\n"
        "uniform sampler2D contrastCurveLut;\n"
        "uniform sampler2D gradationLutY;\n"
        "uniform sampler2D gradationLutR;\n"
        "uniform sampler2D gradationLutG;\n"
        "uniform sampler2D gradationLutB;\n"
        "uniform sampler2D hueVsHueCurve;\n"
        "uniform sampler2D hueVsSaturationCurve;\n"
        "uniform sampler2D hueVsLumaCurve;\n"
        "uniform sampler2D lumaVsSaturationCurve;\n"
        "uniform sampler2D inLoopContrastCurve;\n"
        "uniform sampler2D shadowsHighlightsBlurTexture;\n"
        "uniform sampler2D shadowsHighlightsCurve;\n"
        "uniform float previewProcessingEnabled;\n"
        "uniform float previewApplyCreativeCurves;\n"
        "uniform float previewApplyToning;\n"
        "uniform vec3 previewToningGain;\n"
        "uniform float previewApplyVibrance;\n"
        "uniform float previewVibrance;\n"
        "uniform float previewApplySaturation;\n"
        "uniform float previewSaturation;\n"
        "uniform float previewApplyHueVs;\n"
        "uniform float previewApplyInLoopContrast;\n"
        "uniform float previewApplyShadowsHighlights;\n"
        "uniform float previewShadowsHighlightsCurveIndexMask;\n"
        "uniform float previewApplyAgx;\n"
        "uniform vec3 previewAgxFwd0;\n"
        "uniform vec3 previewAgxFwd1;\n"
        "uniform vec3 previewAgxFwd2;\n"
        "uniform vec3 previewAgxInv0;\n"
        "uniform vec3 previewAgxInv1;\n"
        "uniform vec3 previewAgxInv2;\n"
        "uniform sampler2D vignetteMask;\n"
        "uniform float previewApplyVignette;\n"
        "uniform float previewVignetteStrength;\n"
        "uniform vec2 frameSize;\n"
        "uniform sampler3D lut3dTexture;\n"
        "uniform sampler2D lut1dTexture;\n"
        "uniform float previewApplyLut;\n"
        "uniform float previewLut3d;\n"
        "uniform float previewLutDimension;\n"
        "uniform float previewLutIntensity;\n"
        "uniform vec3 previewLutDomainMinPixHi;\n"
        "uniform vec3 previewLutDomainMinPixLo;\n"
        "uniform vec3 previewLutPixScale;\n"
        "uniform float previewUseCameraMatrix;\n"
        "uniform float previewApplyGamutCompression;\n"
        "uniform vec3 previewProperWbRow0;\n"
        "uniform vec3 previewProperWbRow1;\n"
        "uniform vec3 previewProperWbRow2;\n"
        "uniform vec3 previewRgbToY;\n"
        "uniform float previewApplyHighlightRecon;\n"
        "uniform float previewHighlightReconDualIso;\n"
        "uniform float previewHighestGreen;\n"
        "uniform float previewHighestGreenDiso;\n"
        "uniform sampler2D gradMatrixLutR;\n"
        "uniform sampler2D gradMatrixLutG;\n"
        "uniform sampler2D gradMatrixLutB;\n"
        "uniform sampler2D gradGammaLut;\n"
        "uniform sampler2D gradientContrastCurve;\n"
        "uniform sampler2D gradientMask;\n"
        "uniform float previewApplyGradient;\n"
        "uniform float previewApplyGradientContrast;\n"
        "uniform float previewGradientHighestGreen;\n"
        "uniform float previewGradientHighestGreenDiso;\n"
        "varying vec2 vTexCoord;\n"
        "float sampleU16Lut(sampler2D lut, float value)\n"
        "{\n"
        "    float clamped = clamp(value, 0.0, 1.0);\n"
        "    float index = floor(clamped * 65535.0 + 0.5);\n"
        "    float x = mod(index, 256.0);\n"
        "    float y = floor(index / 256.0);\n"
        "    vec2 uv = (vec2(x, y) + vec2(0.5)) / vec2(256.0, 256.0);\n"
        "    return texture2D(lut, uv).r;\n"
        "}\n"
        "float sampleU16LutTrunc(sampler2D lut, float value)\n"
        "{\n"
        "    float clamped = clamp(value, 0.0, 1.0);\n"
        "    float index = floor(clamped * 65535.0);\n"
        "    float x = mod(index, 256.0);\n"
        "    float y = floor(index / 256.0);\n"
        "    vec2 uv = (vec2(x, y) + vec2(0.5)) / vec2(256.0, 256.0);\n"
        "    return texture2D(lut, uv).r;\n"
        "}\n"
        /* Unclamped diagonal-matrix value in 16-bit code units; see the display
         * shader's sampleMatrixRaw. */
        "float sampleMatrixRaw(sampler2D lut, float value)\n"
        "{\n"
        "    float clamped = clamp(value, 0.0, 1.0);\n"
        "    float index = floor(clamped * 65535.0 + 0.5);\n"
        "    float x = mod(index, 256.0);\n"
        "    float y = floor(index / 256.0);\n"
        "    vec2 uv = (vec2(x, y) + vec2(0.5)) / vec2(256.0, 256.0);\n"
        "    vec4 texel = texture2D(lut, uv);\n"
        "    return floor(texel.g * 65535.0 + 0.5) + floor(texel.b * 65535.0 + 0.5) * 65536.0 - 1048576.0;\n"
        "}\n"
        "float sampleHueVsCurve(sampler2D curve, float idx)\n"
        "{\n"
        "    float i = clamp(idx, 0.0, 35999.0);\n"
        "    float x = mod(i, 256.0);\n"
        "    float y = floor(i / 256.0);\n"
        "    vec2 uv = (vec2(x, y) + vec2(0.5)) / vec2(256.0, 141.0);\n"
        "    return texture2D(curve, uv).r;\n"
        "}\n"
        "float sampleContrastCurve(sampler2D curve, float idx)\n"
        "{\n"
        "    float i = clamp(idx, 0.0, 65535.0);\n"
        "    float x = mod(i, 256.0);\n"
        "    float y = floor(i / 256.0);\n"
        "    vec2 uv = (vec2(x, y) + vec2(0.5)) / vec2(256.0, 256.0);\n"
        "    return texture2D(curve, uv).r;\n"
        "}\n"
        "vec3 truncToZero(vec3 v)\n"
        "{\n"
        "    return sign(v) * floor(abs(v));\n"
        "}\n"
        "float lutLerp1d(float x, float x1, float x2, float q00, float q01)\n"
        "{\n"
        "    if (x2 - x1 == 0.0) return q00;\n"
        "    return ((x2 - x) / (x2 - x1)) * q00 + ((x - x1) / (x2 - x1)) * q01;\n"
        "}\n"
        "vec3 previewFromRGBtoHSV(vec3 rgb)\n"
        "{\n"
        "    float V = max(rgb.r, max(rgb.g, rgb.b));\n"
        "    float delta = V - min(rgb.r, min(rgb.g, rgb.b));\n"
        "    float H = 0.0;\n"
        "    float S = 0.0;\n"
        "    if (delta >= 1.17549435e-38)\n"
        "    {\n"
        "        S = delta / V;\n"
        "        if (rgb.r >= V)\n"
        "        {\n"
        "            H = (rgb.g - rgb.b) / delta;\n"
        "            if (H < 0.0) H += 6.0;\n"
        "        }\n"
        "        else if (rgb.g >= V)\n"
        "        {\n"
        "            H = 2.0 + (rgb.b - rgb.r) / delta;\n"
        "        }\n"
        "        else\n"
        "        {\n"
        "            H = 4.0 + (rgb.r - rgb.g) / delta;\n"
        "        }\n"
        "    }\n"
        "    return vec3(H * 60.0, S, V);\n"
        "}\n"
        "vec3 previewFromHSVtoRGB(vec3 hsv)\n"
        "{\n"
        "    if (hsv.g < 1.17549435e-38)\n"
        "    {\n"
        "        return vec3(hsv.b);\n"
        "    }\n"
        "    float h = hsv.x / 60.0;\n"
        "    float fi = floor(h);\n"
        "    int i = int(fi);\n"
        "    float f = h - fi;\n"
        "    float p = hsv.z * (1.0 - hsv.y);\n"
        "    if (mod(fi, 2.0) >= 0.5)\n"
        "    {\n"
        "        float q = hsv.z * (1.0 - (hsv.y * f));\n"
        "        if (i == 1) return vec3(q, hsv.z, p);\n"
        "        else if (i == 3) return vec3(p, q, hsv.z);\n"
        "        return vec3(hsv.z, p, q);\n"
        "    }\n"
        "    float t = hsv.z * (1.0 - (hsv.y * (1.0 - f)));\n"
        "    if (i == 0) return vec3(hsv.z, t, p);\n"
        "    else if (i == 2) return vec3(p, hsv.z, t);\n"
        "    return vec3(t, p, hsv.z);\n"
        "}\n"
        "float reinhardTonemap(float x)\n"
        "{\n"
        "    return (x < 0.0) ? x : x / (1.0 + x);\n"
        "}\n"
        "float reinhardForColour(float x)\n"
        "{\n"
        "    return (x < 0.5) ? x : (reinhardTonemap((x - 0.5) / 0.5) * 0.5 + 0.5);\n"
        "}\n"
        "float reinhardForBlue(float x)\n"
        "{\n"
        "    return (x < 0.7) ? x : (reinhardTonemap((x - 0.7) / 0.3) * 0.3 + 0.7);\n"
        "}\n"
        "vec3 applyPreviewProcessing(vec3 color)\n"
        "{\n"
        "    if (previewProcessingEnabled <= 0.5)\n"
        "    {\n"
        "        return color;\n"
        "    }\n"
        "    vec3 leveled = vec3(sampleU16Lut(levelsLut, color.r), sampleU16Lut(levelsLut, color.g), sampleU16Lut(levelsLut, color.b));\n"
        "    vec3 diagonal = vec3(sampleMatrixRaw(matrixLutR, leveled.r), sampleMatrixRaw(matrixLutG, leveled.g), sampleMatrixRaw(matrixLutB, leveled.b));\n"
        "    float reconMatrixGreen = clamp(diagonal.g, 0.0, 65535.0) / 65535.0;\n"
        "    float shadowsHighlightsF = 1.0;\n"
        "    float expoCorrection = 1.0;\n"
        "    if (previewApplyVignette > 0.5)\n"
        "    {\n"
        "        vec2 fc = vec2(vTexCoord.x, 1.0 - vTexCoord.y) * frameSize;\n"
        "        float idx = floor(fc.y) * frameSize.x + floor(fc.x) + 1.0;\n"
        "        if (idx < frameSize.x * frameSize.y)\n"
        "        {\n"
        "            float mx = mod(idx, frameSize.x);\n"
        "            float my = floor(idx / frameSize.x);\n"
        "            float m = texture2D(vignetteMask, (vec2(mx, my) + vec2(0.5)) / frameSize).r;\n"
        "            float base = 1.0 + (m * previewVignetteStrength / 128.0);\n"
        "            float b2 = base * base;\n"
        "            expoCorrection *= b2 * b2;\n"
        "        }\n"
        "    }\n"
        "    if (previewApplyShadowsHighlights > 0.5)\n"
        "    {\n"
        "        vec2 shfc = vec2(vTexCoord.x, 1.0 - vTexCoord.y) * frameSize;\n"
        "        vec3 shBlur = floor(texture2D(shadowsHighlightsBlurTexture, (floor(shfc) + vec2(0.5)) / frameSize).rgb * 65535.0 + 0.5);\n"
        "        float shBval = shBlur.r;\n"
        "        if (previewShadowsHighlightsCurveIndexMask <= 0.5)\n"
        "        {\n"
        "            float shR = sampleMatrixRaw(matrixLutR, shBlur.r / 65535.0);\n"
        "            float shG = sampleMatrixRaw(matrixLutG, shBlur.g / 65535.0);\n"
        "            float shB = sampleMatrixRaw(matrixLutB, shBlur.b / 65535.0);\n"
        "            shBval = floor((shR * 4.0 + shG * 11.0 + shB) / 16.0);\n"
        "        }\n"
        "        shadowsHighlightsF = sampleContrastCurve(shadowsHighlightsCurve, shBval);\n"
        "        expoCorrection *= shadowsHighlightsF;\n"
        "    }\n"
        "    if (previewApplyInLoopContrast > 0.5)\n"
        "    {\n"
        "        float cval = floor((diagonal.r * 4.0 + diagonal.g * 11.0 + diagonal.b) / 16.0);\n"
        "        expoCorrection *= sampleContrastCurve(inLoopContrastCurve, cval);\n"
        "    }\n"
        /* Engine: pix[i] = (uint16_t)LIMIT16(unclamped wb * expo_correction),
         * before the camera matrix (raw_processing.c ~3420). */
        "    vec3 matrixApplied = floor(clamp(diagonal * expoCorrection, 0.0, 65535.0)) / 65535.0;\n"
        "    if (previewApplyHighlightRecon > 0.5)\n"
        "    {\n"
        "        float p0 = floor(clamp(matrixApplied.r * 65535.0 + 0.5, 0.0, 65535.0));\n"
        "        float p1 = floor(clamp(matrixApplied.g * 65535.0 + 0.5, 0.0, 65535.0));\n"
        "        float p2 = floor(clamp(matrixApplied.b * 65535.0 + 0.5, 0.0, 65535.0));\n"
        "        float tmp1 = floor(clamp(reconMatrixGreen * 65535.0 + 0.5, 0.0, 65535.0));\n"
        "        bool replace = false;\n"
        "        if (previewHighlightReconDualIso > 0.5)\n"
        "        {\n"
        "            float lo = clamp(previewHighestGreenDiso - 5000.0, 0.0, 65535.0);\n"
        "            float hi = clamp(previewHighestGreenDiso + 5000.0, 0.0, 65535.0);\n"
        "            if (tmp1 >= lo && tmp1 <= hi && p1 < 1.1 * p0 && p1 < p2) replace = true;\n"
        "        }\n"
        "        else if (tmp1 == previewHighestGreen)\n"
        "        {\n"
        "            replace = true;\n"
        "        }\n"
        "        if (replace) matrixApplied.g = floor((p0 + p2) / 2.0) / 65535.0;\n"
        "    }\n"
        "    if (previewUseCameraMatrix > 0.5)\n"
        "    {\n"
        "        vec3 wbApplied = vec3(dot(previewProperWbRow0, matrixApplied), dot(previewProperWbRow1, matrixApplied), dot(previewProperWbRow2, matrixApplied));\n"
        "        if (previewApplyGamutCompression > 0.5)\n"
        "        {\n"
        "            float Y = dot(previewRgbToY, wbApplied);\n"
        "            float minChannel = min(min(wbApplied.r, wbApplied.g), wbApplied.b);\n"
        "            vec3 gamutReference = vec3(-(reinhardForColour((Y != 0.0) ? ((Y - wbApplied.r) / Y) : 0.0) * Y) + Y,\n"
        "                                      -(reinhardForBlue((Y != 0.0) ? ((Y - wbApplied.g) / Y) : 0.0) * Y) + Y,\n"
        "                                      -(reinhardForBlue((Y != 0.0) ? ((Y - wbApplied.b) / Y) : 0.0) * Y) + Y);\n"
        "            float gamutMin = min(min(gamutReference.r, gamutReference.g), gamutReference.b);\n"
        "            float desaturateFactor = 1.0;\n"
        "            float denom = Y - minChannel;\n"
        "            if (Y > 0.0 && abs(denom) > 0.00000001)\n"
        "            {\n"
        "                desaturateFactor = (Y - gamutMin) / denom;\n"
        "            }\n"
        "            wbApplied = (wbApplied - vec3(Y)) * desaturateFactor + vec3(Y);\n"
        "        }\n"
        "        matrixApplied = wbApplied;\n"
        "    }\n"
        "    if (previewApplyAgx > 0.5)\n"
        "    {\n"
        "        vec3 v = max(matrixApplied * 65535.0, 0.0);\n"
        "        vec3 a = vec3(dot(previewAgxFwd0, v), dot(previewAgxFwd1, v), dot(previewAgxFwd2, v));\n"
        "        matrixApplied = floor(clamp(a, 0.0, 65535.0)) / 65535.0;\n"
        "    }\n"
        "    matrixApplied = clamp(matrixApplied, 0.0, 1.0);\n"
        "    vec3 result = vec3(sampleU16Lut(gammaLut, matrixApplied.r), sampleU16Lut(gammaLut, matrixApplied.g), sampleU16Lut(gammaLut, matrixApplied.b));\n"
        "    if (previewApplyGradient > 0.5)\n"
        "    {\n"
        "        vec2 gfc = vec2(vTexCoord.x, 1.0 - vTexCoord.y) * frameSize;\n"
        "        float gblend = texture2D(gradientMask, (floor(gfc) + vec2(0.5)) / frameSize).r / 65535.0;\n"
        "        vec3 g = vec3(sampleU16Lut(gradMatrixLutR, leveled.r), sampleU16Lut(gradMatrixLutG, leveled.g), sampleU16Lut(gradMatrixLutB, leveled.b)) * 65535.0;\n"
        "        float gtmpGreen = g.g;\n"
        "        float vigF = 1.0;\n"
        "        if (previewApplyVignette > 0.5)\n"
        "        {\n"
        "            float vmidx = floor(gfc.y) * frameSize.x + floor(gfc.x) + 1.0;\n"
        "            if (vmidx < frameSize.x * frameSize.y)\n"
        "            {\n"
        "                float vmx = mod(vmidx, frameSize.x);\n"
        "                float vmy = floor(vmidx / frameSize.x);\n"
        "                float vm = texture2D(vignetteMask, (vec2(vmx, vmy) + vec2(0.5)) / frameSize).r;\n"
        "                float vb = 1.0 + (vm * previewVignetteStrength / 128.0);\n"
        "                float vb2 = vb * vb;\n"
        "                vigF = vb2 * vb2;\n"
        "            }\n"
        "        }\n"
        "        float baseContrastF = 1.0;\n"
        "        float gradContrastF = 1.0;\n"
        "        if (previewApplyInLoopContrast > 0.5 || previewApplyGradientContrast > 0.5)\n"
        "        {\n"
        "            float gcval = floor((diagonal.r * 4.0 + diagonal.g * 11.0 + diagonal.b) / 16.0);\n"
        "            if (previewApplyInLoopContrast > 0.5) baseContrastF = sampleContrastCurve(inLoopContrastCurve, gcval);\n"
        "            if (previewApplyGradientContrast > 0.5) gradContrastF = sampleContrastCurve(gradientContrastCurve, gcval);\n"
        "        }\n"
        "        g = clamp(g * (vigF * shadowsHighlightsF * baseContrastF * gradContrastF), 0.0, 65535.0);\n"
        "        if (previewApplyHighlightRecon > 0.5)\n"
        "        {\n"
        "            float gt1 = floor(clamp(gtmpGreen + 0.5, 0.0, 65535.0));\n"
        "            bool grep = false;\n"
        "            if (previewHighlightReconDualIso > 0.5)\n"
        "            {\n"
        "                float glo = clamp(previewGradientHighestGreenDiso - 5000.0, 0.0, 65535.0);\n"
        "                float ghi = clamp(previewGradientHighestGreenDiso + 5000.0, 0.0, 65535.0);\n"
        "                if (gt1 >= glo && gt1 <= ghi && g.g < 1.1 * g.r && g.g < g.b) grep = true;\n"
        "            }\n"
        "            else if (gt1 == previewGradientHighestGreen)\n"
        "            {\n"
        "                grep = true;\n"
        "            }\n"
        "            if (grep) g.g = (g.r + g.b) / 2.0;\n"
        "        }\n"
        "        vec3 gmv = g / 65535.0;\n"
        "        if (previewUseCameraMatrix > 0.5)\n"
        "        {\n"
        "            vec3 gw = vec3(dot(previewProperWbRow0, gmv), dot(previewProperWbRow1, gmv), dot(previewProperWbRow2, gmv));\n"
        "            if (previewApplyGamutCompression > 0.5)\n"
        "            {\n"
        "                float Y = dot(previewRgbToY, gw);\n"
        "                float minC = min(min(gw.r, gw.g), gw.b);\n"
        "                vec3 gref = vec3(-(reinhardForColour((Y != 0.0) ? ((Y - gw.r) / Y) : 0.0) * Y) + Y,\n"
        "                                 -(reinhardForBlue((Y != 0.0) ? ((Y - gw.g) / Y) : 0.0) * Y) + Y,\n"
        "                                 -(reinhardForBlue((Y != 0.0) ? ((Y - gw.b) / Y) : 0.0) * Y) + Y);\n"
        "                float gmin = min(min(gref.r, gref.g), gref.b);\n"
        "                float gdes = 1.0;\n"
        "                float gden = Y - minC;\n"
        "                if (Y > 0.0 && abs(gden) > 0.00000001) gdes = (Y - gmin) / gden;\n"
        "                gw = (gw - vec3(Y)) * gdes + vec3(Y);\n"
        "            }\n"
        "            gmv = gw;\n"
        "        }\n"
        "        if (previewApplyAgx > 0.5)\n"
        "        {\n"
        "            vec3 av = max(gmv * 65535.0, 0.0);\n"
        "            vec3 aa = vec3(dot(previewAgxFwd0, av), dot(previewAgxFwd1, av), dot(previewAgxFwd2, av));\n"
        "            gmv = floor(clamp(aa, 0.0, 65535.0)) / 65535.0;\n"
        "        }\n"
        "        vec3 pixg = vec3(sampleU16LutTrunc(gradGammaLut, gmv.r), sampleU16LutTrunc(gradGammaLut, gmv.g), sampleU16LutTrunc(gradGammaLut, gmv.b));\n"
        "        vec3 gblended = vec3(gblend) * pixg + vec3(1.0 - gblend) * result;\n"
        "        result = floor(clamp(gblended * 65535.0, 0.0, 65535.0)) / 65535.0;\n"
        "    }\n"
        "    if (previewApplyHueVs > 0.5)\n"
        "    {\n"
        "        vec3 hv = result * 65535.0;\n"
        "        vec3 hsl = previewFromRGBtoHSV(result);\n"
        "        float hsat = 0.0;\n"
        "        if (!(hv.r < 0.5 && hv.g < 0.5 && hv.b < 0.5))\n"
        "        {\n"
        "            float hbig = max(max(hv.r, hv.g), hv.b);\n"
        "            float hsmall = min(min(hv.r, hv.g), hv.b);\n"
        "            hsat = (hbig > 0.0) ? (hbig - hsmall) / hbig : 0.0;\n"
        "        }\n"
        "        hsat = 2.0 * hsat / (hsat * hsat + 1.0);\n"
        "        hsat = min(hsat, 1.0);\n"
        "        float hueIndex = floor(hsl.x * 100.0);\n"
        "        hsl.z *= 1.0 + (sampleHueVsCurve(hueVsLumaCurve, hueIndex) * hsat * 2.0);\n"
        "        hsl.z = max(hsl.z, 0.0);\n"
        "        hsl.y *= 1.0 + (sampleHueVsCurve(hueVsSaturationCurve, hueIndex) * 2.0);\n"
        "        hsl.y = max(hsl.y, 0.0);\n"
        "        hsl.x += 60.0 * sampleHueVsCurve(hueVsHueCurve, hueIndex);\n"
        "        if (hsl.x < 0.0) hsl.x += 360.0;\n"
        "        else if (hsl.x >= 360.0) hsl.x -= 360.0;\n"
        "        float lumaIndex = floor(hsl.z * 36000.0);\n"
        "        hsl.y *= 1.0 + (sampleHueVsCurve(lumaVsSaturationCurve, lumaIndex) * 2.0);\n"
        "        hsl.y = max(hsl.y, 0.0);\n"
        "        vec3 hrgb = previewFromHSVtoRGB(hsl);\n"
        "        result = clamp(floor(hrgb * 65535.0 + 0.5), 0.0, 65535.0) / 65535.0;\n"
        "    }\n"
        "    if (previewApplyVibrance > 0.5)\n"
        "    {\n"
        "        vec3 vv = floor(result * 65535.0 + 0.5);\n"
        "        float vibY = floor((vv.r * 4.0 + vv.g * 11.0 + vv.b) / 16.0);\n"
        "        vec3 vpix0 = truncToZero((vv - vec3(vibY)) * previewVibrance) + vec3(vibY);\n"
        "        if (previewVibrance > 1.0)\n"
        "        {\n"
        "            float vbig = max(max(vv.r, vv.g), vv.b);\n"
        "            float vsmall = min(min(vv.r, vv.g), vv.b);\n"
        "            float vs = (vbig > 0.0) ? (vbig - vsmall) / vbig : 0.0;\n"
        "            vs = 2.0 * vs / (vs * vs + 1.0);\n"
        "            vs = min(vs, 1.0);\n"
        "            result = clamp(vv * vs + vpix0 * (1.0 - vs), 0.0, 65535.0) / 65535.0;\n"
        "        }\n"
        "        else\n"
        "        {\n"
        "            result = clamp(vpix0, 0.0, 65535.0) / 65535.0;\n"
        "        }\n"
        "    }\n"
        "    if (previewApplySaturation > 0.5)\n"
        "    {\n"
        "        vec3 sv = result * 65535.0;\n"
        "        float satY = floor((sv.r * 4.0 + sv.g * 11.0 + sv.b) / 16.0);\n"
        "        result = clamp(truncToZero((sv - vec3(satY)) * previewSaturation) + vec3(satY), 0.0, 65535.0) / 65535.0;\n"
        "    }\n"
        "    if (previewApplyToning > 0.5)\n"
        "    {\n"
        "        result = clamp(truncToZero(result * 65535.0 * previewToningGain), 0.0, 65535.0) / 65535.0;\n"
        "    }\n"
        "    if (previewApplyCreativeCurves > 0.5)\n"
        "    {\n"
        "        result = vec3(sampleU16Lut(contrastCurveLut, result.r), sampleU16Lut(contrastCurveLut, result.g), sampleU16Lut(contrastCurveLut, result.b));\n"
        "        result = vec3(sampleU16Lut(gradationLutY, result.r), sampleU16Lut(gradationLutY, result.g), sampleU16Lut(gradationLutY, result.b));\n"
        "        result = vec3(sampleU16Lut(gradationLutR, result.r), sampleU16Lut(gradationLutG, result.g), sampleU16Lut(gradationLutB, result.b));\n"
        "    }\n"
        "    if (previewApplyAgx > 0.5)\n"
        "    {\n"
        "        vec3 f = result * 65535.0;\n"
        "        vec3 iv = vec3(dot(previewAgxInv0, f), dot(previewAgxInv1, f), dot(previewAgxInv2, f));\n"
        "        result = floor(clamp(iv, 0.0, 65535.0)) / 65535.0;\n"
        "    }\n"
        "    if (previewApplyLut > 0.5)\n"
        "    {\n"
        "        float dimF = previewLutDimension;\n"
        "        vec3 pixv = floor(result * 65535.0 + 0.5);\n"
        "        vec3 sc = clamp(((pixv - previewLutDomainMinPixHi) - previewLutDomainMinPixLo) * previewLutPixScale, vec3(0.0), vec3(dimF - 1.0));\n"
        "        vec3 base = floor(sc);\n"
        "        vec3 i0 = min(base, vec3(dimF - 1.0));\n"
        "        vec3 i1 = min(base + 1.0, vec3(dimF - 1.0));\n"
        "        vec3 outc;\n"
        "        if (previewLut3d > 0.5)\n"
        "        {\n"
        "            vec3 fr = sc - i0;\n"
        "            float rf = fr.r; float gf = fr.g; float bf = fr.b;\n"
        "            vec3 q000 = texture3D(lut3dTexture, (vec3(i0.r, i0.g, i0.b) + 0.5) / dimF).rgb;\n"
        "            vec3 q001 = texture3D(lut3dTexture, (vec3(i0.r, i0.g, i1.b) + 0.5) / dimF).rgb;\n"
        "            vec3 q010 = texture3D(lut3dTexture, (vec3(i0.r, i1.g, i0.b) + 0.5) / dimF).rgb;\n"
        "            vec3 q011 = texture3D(lut3dTexture, (vec3(i0.r, i1.g, i1.b) + 0.5) / dimF).rgb;\n"
        "            vec3 q100 = texture3D(lut3dTexture, (vec3(i1.r, i0.g, i0.b) + 0.5) / dimF).rgb;\n"
        "            vec3 q101 = texture3D(lut3dTexture, (vec3(i1.r, i0.g, i1.b) + 0.5) / dimF).rgb;\n"
        "            vec3 q110 = texture3D(lut3dTexture, (vec3(i1.r, i1.g, i0.b) + 0.5) / dimF).rgb;\n"
        "            vec3 q111 = texture3D(lut3dTexture, (vec3(i1.r, i1.g, i1.b) + 0.5) / dimF).rgb;\n"
        "            if (gf >= bf && bf >= rf) outc = (1.0 - gf) * q000 + (gf - bf) * q010 + (bf - rf) * q011 + rf * q111;\n"
        "            else if (bf > rf && rf > gf) outc = (1.0 - bf) * q000 + (bf - rf) * q001 + (rf - gf) * q101 + gf * q111;\n"
        "            else if (bf > gf && gf >= rf) outc = (1.0 - bf) * q000 + (bf - gf) * q001 + (gf - rf) * q011 + rf * q111;\n"
        "            else if (rf >= gf && gf > bf) outc = (1.0 - rf) * q000 + (rf - gf) * q100 + (gf - bf) * q110 + bf * q111;\n"
        "            else if (gf > rf && rf >= bf) outc = (1.0 - gf) * q000 + (gf - rf) * q010 + (rf - bf) * q110 + bf * q111;\n"
        "            else outc = (1.0 - rf) * q000 + (rf - bf) * q100 + (bf - gf) * q101 + gf * q111;\n"
        "        }\n"
        "        else\n"
        "        {\n"
        "            float r0v = texture2D(lut1dTexture, vec2((i0.r + 0.5) / dimF, 0.5)).r;\n"
        "            float r1v = texture2D(lut1dTexture, vec2((i1.r + 0.5) / dimF, 0.5)).r;\n"
        "            float g0v = texture2D(lut1dTexture, vec2((i0.g + 0.5) / dimF, 0.5)).g;\n"
        "            float g1v = texture2D(lut1dTexture, vec2((i1.g + 0.5) / dimF, 0.5)).g;\n"
        "            float b0v = texture2D(lut1dTexture, vec2((i0.b + 0.5) / dimF, 0.5)).b;\n"
        "            float b1v = texture2D(lut1dTexture, vec2((i1.b + 0.5) / dimF, 0.5)).b;\n"
        "            outc = vec3(lutLerp1d(sc.r, i0.r, i1.r, r0v, r1v), lutLerp1d(sc.g, i0.g, i1.g, g0v, g1v), lutLerp1d(sc.b, i0.b, i1.b, b0v, b1v));\n"
        "        }\n"
        "        vec3 limited = clamp(outc * 65535.0, 0.0, 65535.0);\n"
        "        vec3 blended = pixv * (1.0 - previewLutIntensity) + limited * previewLutIntensity;\n"
        "        result = floor(clamp(blended, 0.0, 65535.0)) / 65535.0;\n"
        "    }\n"
        "    return result;\n"
        "}\n"
        "void main()\n"
        "{\n"
        "    vec2 sourceCoord = vec2(vTexCoord.x, 1.0 - vTexCoord.y);\n"
        "    vec4 sampledColor = texture2D(frameTexture, sourceCoord);\n"
        "    gl_FragColor = vec4(applyPreviewProcessing(sampledColor.rgb), sampledColor.a);\n"
        "}\n");
}

QByteArray gpuPreviewProcessingPackLookupTextureRgba16(const QByteArray & sourceLut)
{
    QByteArray packed(kLutTextureEdge * kLutTextureEdge * 4 * static_cast<int>(sizeof(uint16_t)),
                      Qt::Uninitialized);
    std::memset(packed.data(), 0, static_cast<size_t>(packed.size()));
    if ( sourceLut.size() < static_cast<int>(65536u * sizeof(uint16_t)) )
    {
        return packed;
    }

    const uint16_t * sourceValues = reinterpret_cast<const uint16_t *>(sourceLut.constData());
    uint16_t * destValues = reinterpret_cast<uint16_t *>(packed.data());
    for (int index = 0; index < 65536; ++index)
    {
        const uint16_t value = sourceValues[index];
        destValues[index * 4 + 0] = value;
        destValues[index * 4 + 1] = value;
        destValues[index * 4 + 2] = value;
        destValues[index * 4 + 3] = 65535;
    }
    return packed;
}

QByteArray gpuPreviewProcessingPackMatrixLookupTextureRgba16(const QByteArray & clampedLut,
                                                             const QByteArray & rawLut)
{
    QByteArray packed(kLutTextureEdge * kLutTextureEdge * 4 * static_cast<int>(sizeof(uint16_t)),
                      Qt::Uninitialized);
    std::memset(packed.data(), 0, static_cast<size_t>(packed.size()));
    if ( clampedLut.size() < static_cast<int>(65536u * sizeof(uint16_t)) )
    {
        return packed;
    }

    const uint16_t * clampedValues = reinterpret_cast<const uint16_t *>(clampedLut.constData());
    const int32_t * rawValues = rawLut.size() >= kMatrixLutBytes
        ? reinterpret_cast<const int32_t *>(rawLut.constData())
        : nullptr;
    uint16_t * destValues = reinterpret_cast<uint16_t *>(packed.data());
    for (int index = 0; index < 65536; ++index)
    {
        const int32_t raw = rawValues
            ? std::max<int32_t>(kMatrixRawMin, std::min<int32_t>(kMatrixRawMax, rawValues[index]))
            : static_cast<int32_t>(clampedValues[index]);
        const int32_t biased = raw + kMatrixRawBias;
        destValues[index * 4 + 0] = clampedValues[index];
        destValues[index * 4 + 1] = static_cast<uint16_t>(biased & 0xFFFF);
        destValues[index * 4 + 2] = static_cast<uint16_t>(biased >> 16);
        destValues[index * 4 + 3] = 65535;
    }
    return packed;
}

bool gpuPreviewProcessingEnsureDisplayProgram(QOpenGLShaderProgram *& program,
                                              QObject * shaderParent)
{
    if ( program ) return true;

    const QByteArray vertexShader = gpuPreviewProcessingVertexShaderSource();
    const QByteArray fragmentShader = gpuPreviewProcessingDisplayFragmentShaderSource();

    program = new QOpenGLShaderProgram(shaderParent);
    if ( !program->addShaderFromSourceCode(QOpenGLShader::Vertex, vertexShader)
      || !program->addShaderFromSourceCode(QOpenGLShader::Fragment, fragmentShader)
      || !program->link() )
    {
        qWarning() << "GPU preview-processing display shader setup failed:" << program->log();
        delete program;
        program = nullptr;
        return false;
    }
    return true;
}

QOpenGLTexture * gpuPreviewProcessingCreateOrResizeLookupTexture(QOpenGLTexture * texture,
                                                                 int width,
                                                                 int height)
{
    if ( texture && texture->isCreated() && texture->width() == width && texture->height() == height )
    {
        return texture;
    }

    delete texture;
    texture = new QOpenGLTexture(QOpenGLTexture::Target2D);
    texture->setFormat(QOpenGLTexture::RGBA16_UNorm);
    texture->setSize(width, height);
    texture->setMipLevels(1);
    texture->allocateStorage(QOpenGLTexture::RGBA, QOpenGLTexture::UInt16);
    // FAIL CLOSED (GPU-TEXNR-S1-DARK-GREEN-1 round 2): allocateStorage() is void, so
    // isCreated() is the only signal that the GL texture object actually came into
    // being (e.g. it stays false with no current context or a lost context). A caller
    // that got a non-null pointer back here used to be indistinguishable from one that
    // got a real GPU texture; now a failed allocation returns nullptr instead.
    if ( !texture->isCreated() )
    {
        delete texture;
        return nullptr;
    }
    texture->setWrapMode(QOpenGLTexture::ClampToEdge);
    texture->setMinMagFilters(QOpenGLTexture::Nearest, QOpenGLTexture::Nearest);
    return texture;
}

void gpuPreviewProcessingDestroyLutTextureSet(GpuPreviewProcessingLutTextureSet & set)
{
    delete set.levels;
    delete set.matrixR;
    delete set.matrixG;
    delete set.matrixB;
    delete set.gamma;
    delete set.contrastCurve;
    delete set.shadowsHighlightsCurve;
    delete set.creativeCurves;
    delete set.hueVsCurves;
    set.levels = nullptr;
    set.matrixR = nullptr;
    set.matrixG = nullptr;
    set.matrixB = nullptr;
    set.gamma = nullptr;
    set.contrastCurve = nullptr;
    set.shadowsHighlightsCurve = nullptr;
    set.creativeCurves = nullptr;
    set.hueVsCurves = nullptr;
    set.signature = 0;
    set.rawLutSignature = 0;
    set.signatureValid = false;
    /* The blur texture is per-frame content, tracked independently of
     * signature -- destroyed here too since the whole set (and its GL
     * context ownership) is going away. */
    delete set.shadowsHighlightsBlur;
    set.shadowsHighlightsBlur = nullptr;
    set.shadowsHighlightsBlurWidth = 0;
    set.shadowsHighlightsBlurHeight = 0;
    set.shadowsHighlightsBlurReady = false;
    bool hasAnyBlurPbo = false;
    for ( int i = 0; i < GpuPreviewProcessingLutTextureSet::kShBlurPboRingSize; ++i )
    {
        if ( set.shadowsHighlightsBlurPbos[i] != 0 ) hasAnyBlurPbo = true;
    }
    if ( hasAnyBlurPbo )
    {
        QOpenGLContext * currentContext = QOpenGLContext::currentContext();
        if ( currentContext )
        {
            for ( int i = 0; i < GpuPreviewProcessingLutTextureSet::kShBlurPboRingSize; ++i )
            {
                if ( set.shadowsHighlightsBlurPbos[i] != 0 )
                {
                    const GLuint pbo = set.shadowsHighlightsBlurPbos[i];
                    currentContext->functions()->glDeleteBuffers(1, &pbo);
                }
            }
        }
        for ( int i = 0; i < GpuPreviewProcessingLutTextureSet::kShBlurPboRingSize; ++i )
        {
            set.shadowsHighlightsBlurPbos[i] = 0;
            set.shadowsHighlightsBlurPboBytes[i] = 0;
        }
        set.shadowsHighlightsBlurPboNext = 0;
    }
}

void gpuPreviewProcessingMarkShadowsHighlightsBlurStale(GpuPreviewProcessingLutTextureSet * set)
{
    if ( set ) set->shadowsHighlightsBlurReady = false;
}

void gpuPreviewProcessingUpdateLutTextureSet(GpuPreviewProcessingLutTextureSet & set,
                                             const GpuPreviewProcessingConfig & config,
                                             GpuPresentSetupTiming * setupTiming)
{
    if ( !config.enabled )
    {
        gpuPreviewProcessingDestroyLutTextureSet(set);
        return;
    }
    const bool needCreativeCurves = config.applyCreativeCurves;
    const bool needHueVs = config.applyHueVs;
    if ( gpuPreviewProcessingLutTextureSetKeyMatches(set, config)
      && set.levels && set.matrixR && set.matrixG && set.matrixB && set.gamma
      && set.contrastCurve && set.shadowsHighlightsCurve
      && (!needCreativeCurves || set.creativeCurves)
      && (!needHueVs || set.hueVsCurves) )
    {
        return;
    }
    /* PLAYBACK-GL-PRESENT-SETUP-STALL-1: a rebuild from here on (including one the
     * readiness checks below abandon); name the group that moved. */
    if ( setupTiming )
    {
        setupTiming->lut_rebuilt = true;
        setupTiming->lut_miss = gpuPreviewProcessingLutTextureSetMissGroup(set, config);
    }
    if ( config.levelsLut.size() < static_cast<int>(65536u * sizeof(uint16_t))
      || config.matrixLutR.size() < static_cast<int>(65536u * sizeof(uint16_t))
      || config.matrixLutG.size() < static_cast<int>(65536u * sizeof(uint16_t))
      || config.matrixLutB.size() < static_cast<int>(65536u * sizeof(uint16_t))
      || config.gammaLut.size() < static_cast<int>(65536u * sizeof(uint16_t)) )
    {
        gpuPreviewProcessingDestroyLutTextureSet(set);
        return;
    }

    const bool canIncrementalReuse =
        set.signatureValid
        && set.levels && set.levels->isCreated()
        && set.matrixR && set.matrixR->isCreated()
        && set.matrixG && set.matrixG->isCreated()
        && set.matrixB && set.matrixB->isCreated()
        && set.gamma && set.gamma->isCreated()
        && previewProcessingTextureIsReady(set.contrastCurve)
        && previewProcessingTextureIsReady(set.shadowsHighlightsCurve)
        && (needCreativeCurves == (set.creativeCurves != nullptr))
        && (!needCreativeCurves || previewProcessingTextureIsReady(set.creativeCurves))
        && (needHueVs == (set.hueVsCurves != nullptr))
        && (!needHueVs || previewProcessingTextureIsReady(set.hueVsCurves));

    if ( canIncrementalReuse )
    {
        bool anyGroupDiffers = false;
        for (int g = 0; g < GpuPreviewLutGroupCount; ++g)
        {
            if ( set.lutGroupDigests[g] != config.lutGroupDigests[g] )
            {
                anyGroupDiffers = true;
                break;
            }
        }
        const auto groupChanged = [&](int g) -> bool
        {
            return !anyGroupDiffers || (set.lutGroupDigests[g] != config.lutGroupDigests[g]);
        };

        if ( groupChanged(GpuPreviewLutGroupLevels) )
        {
            const QByteArray levelsBytes = gpuPreviewProcessingPackLookupTextureRgba16(config.levelsLut);
            set.levels->setData(QOpenGLTexture::RGBA, QOpenGLTexture::UInt16, levelsBytes.constData());
        }
        if ( groupChanged(GpuPreviewLutGroupMatrix) || groupChanged(GpuPreviewLutGroupMatrixRaw) )
        {
            const QByteArray matrixRBytes = gpuPreviewProcessingPackMatrixLookupTextureRgba16(config.matrixLutR, config.matrixLutRawR);
            const QByteArray matrixGBytes = gpuPreviewProcessingPackMatrixLookupTextureRgba16(config.matrixLutG, config.matrixLutRawG);
            const QByteArray matrixBBytes = gpuPreviewProcessingPackMatrixLookupTextureRgba16(config.matrixLutB, config.matrixLutRawB);
            set.matrixR->setData(QOpenGLTexture::RGBA, QOpenGLTexture::UInt16, matrixRBytes.constData());
            set.matrixG->setData(QOpenGLTexture::RGBA, QOpenGLTexture::UInt16, matrixGBytes.constData());
            set.matrixB->setData(QOpenGLTexture::RGBA, QOpenGLTexture::UInt16, matrixBBytes.constData());
        }
        if ( groupChanged(GpuPreviewLutGroupGamma) )
        {
            const QByteArray gammaBytes = gpuPreviewProcessingPackLookupTextureRgba16(config.gammaLut);
            set.gamma->setData(QOpenGLTexture::RGBA, QOpenGLTexture::UInt16, gammaBytes.constData());
        }
        if ( groupChanged(GpuPreviewLutGroupContrastCurve) )
        {
            const QByteArray contrastCurveBytes = packContrastCurveR32F(
                config.applyInLoopContrast ? config.inLoopContrastCurve : QByteArray());
            set.contrastCurve->setData(QOpenGLTexture::Red, QOpenGLTexture::Float32, contrastCurveBytes.constData());
        }
        if ( groupChanged(GpuPreviewLutGroupShCurve) )
        {
            const QByteArray shadowsHighlightsCurveBytes = packContrastCurveR32F(
                config.applyShadowsHighlights ? config.shadowsHighlightsCurve : QByteArray());
            set.shadowsHighlightsCurve->setData(QOpenGLTexture::Red, QOpenGLTexture::Float32, shadowsHighlightsCurveBytes.constData());
        }
        if ( set.creativeCurves && groupChanged(GpuPreviewLutGroupCreative) )
        {
            const QByteArray creativeCurvesBytes = gpuPreviewProcessingComposeCreativeCurvesRgba16(config);
            set.creativeCurves->setData(QOpenGLTexture::RGBA, QOpenGLTexture::UInt16, creativeCurvesBytes.constData());
        }
        if ( set.hueVsCurves && groupChanged(GpuPreviewLutGroupHueVs) )
        {
            const QByteArray hueVsCurvesBytes = gpuPreviewProcessingPackHueVsCurvesRgba32F(config);
            set.hueVsCurves->setData(QOpenGLTexture::RGBA, QOpenGLTexture::Float32, hueVsCurvesBytes.constData());
        }

        set.signature = config.signature;
        set.rawLutSignature = config.rawLutSignature;
        std::memcpy(set.lutGroupDigests, config.lutGroupDigests, sizeof(set.lutGroupDigests));
        set.signatureValid = true;
        return;
    }

    const QByteArray levelsBytes = gpuPreviewProcessingPackLookupTextureRgba16(config.levelsLut);
    const QByteArray matrixRBytes = gpuPreviewProcessingPackMatrixLookupTextureRgba16(config.matrixLutR, config.matrixLutRawR);
    const QByteArray matrixGBytes = gpuPreviewProcessingPackMatrixLookupTextureRgba16(config.matrixLutG, config.matrixLutRawG);
    const QByteArray matrixBBytes = gpuPreviewProcessingPackMatrixLookupTextureRgba16(config.matrixLutB, config.matrixLutRawB);
    const QByteArray gammaBytes = gpuPreviewProcessingPackLookupTextureRgba16(config.gammaLut);
    /* Neutral (all-1.0 / all-0.0-with-index-mask-off) curves when the
     * corresponding stage is off, matching packContrastCurveR32F's own
     * neutral-fill behavior in the subset offscreen path, so the shader's
     * previewApplyInLoopContrast/previewApplyShadowsHighlights gate -- not
     * stale curve content -- is what actually decides whether these stages
     * do anything. */
    const QByteArray contrastCurveBytes = packContrastCurveR32F(
        config.applyInLoopContrast ? config.inLoopContrastCurve : QByteArray());
    const QByteArray shadowsHighlightsCurveBytes = packContrastCurveR32F(
        config.applyShadowsHighlights ? config.shadowsHighlightsCurve : QByteArray());

    set.levels = gpuPreviewProcessingCreateOrResizeLookupTexture(set.levels, kLutTextureEdge, kLutTextureEdge);
    set.matrixR = gpuPreviewProcessingCreateOrResizeLookupTexture(set.matrixR, kLutTextureEdge, kLutTextureEdge);
    set.matrixG = gpuPreviewProcessingCreateOrResizeLookupTexture(set.matrixG, kLutTextureEdge, kLutTextureEdge);
    set.matrixB = gpuPreviewProcessingCreateOrResizeLookupTexture(set.matrixB, kLutTextureEdge, kLutTextureEdge);
    set.gamma = gpuPreviewProcessingCreateOrResizeLookupTexture(set.gamma, kLutTextureEdge, kLutTextureEdge);
    delete set.contrastCurve;
    set.contrastCurve = createContrastCurveTexture();
    delete set.shadowsHighlightsCurve;
    set.shadowsHighlightsCurve = createContrastCurveTexture();
    /* PLAYBACK-SEEK-RENDER-PARITY-1: only built while the stage is active, so a
     * receipt without it costs no extra texture. */
    delete set.creativeCurves;
    set.creativeCurves = needCreativeCurves ? createLookupTexture() : nullptr;
    delete set.hueVsCurves;
    set.hueVsCurves = needHueVs ? createHueVsCurvesTexture() : nullptr;
    const QByteArray creativeCurvesBytes = needCreativeCurves
        ? gpuPreviewProcessingComposeCreativeCurvesRgba16(config) : QByteArray();
    const QByteArray hueVsCurvesBytes = needHueVs
        ? gpuPreviewProcessingPackHueVsCurvesRgba32F(config) : QByteArray();

    // FAIL CLOSED (GPU-TEXNR-S1-DARK-GREEN-1 round 2): a real GL allocation failure
    // (lost/recreated context, out of memory) now surfaces as a null member above
    // instead of a stale/half-built set silently being stamped ready. Destroy
    // whatever did get created and leave signatureValid false so the next call
    // retries from scratch rather than presenting with a subset of LUTs bound.
    if ( !set.levels || !set.matrixR || !set.matrixG || !set.matrixB || !set.gamma
      || !previewProcessingTextureIsReady(set.contrastCurve)
      || !previewProcessingTextureIsReady(set.shadowsHighlightsCurve)
      || (needCreativeCurves && !previewProcessingTextureIsReady(set.creativeCurves))
      || (needHueVs && !previewProcessingTextureIsReady(set.hueVsCurves)) )
    {
        gpuPreviewProcessingDestroyLutTextureSet(set);
        return;
    }

    // FAIL CLOSED (GPU-TEXNR-S1-DARK-GREEN-1 round 3): setData() is void, so a failed
    // upload (e.g. a driver rejecting the transfer on an otherwise-created texture) was
    // previously indistinguishable from a successful one -- signatureValid was stamped
    // regardless. Drain any pre-existing GL error first so a stale error from unrelated
    // prior work is never misattributed to these uploads, then check once after all five
    // -- any error found leaves signatureValid false (destroying the whole set, same as
    // an allocation failure above) rather than presenting with corrupt LUT content.
    QOpenGLContext * currentContext = QOpenGLContext::currentContext();
    QOpenGLFunctions * gl = currentContext ? currentContext->functions() : nullptr;
    if ( gl )
    {
        // BOUNDED (GPU-TEXNR-S1-DARK-GREEN-1 round 4, fable minor): on a robustness-
        // enabled context (GL_KHR_robustness), glGetError() can report GL_CONTEXT_LOST
        // (0x0507) persistently until the app handles the reset, which would otherwise
        // spin this drain forever. Cap it at 16 iterations -- comfortably above any real
        // burst of stale errors -- and treat a lost context as not-ready immediately
        // rather than draining through it and attempting five uploads that cannot
        // succeed.
        constexpr GLenum kGlContextLost = 0x0507;
        int drainIterations = 0;
        GLenum drainedError = GL_NO_ERROR;
        while ( drainIterations < 16 && (drainedError = gl->glGetError()) != GL_NO_ERROR )
        {
            if ( drainedError == kGlContextLost )
            {
                gpuPreviewProcessingDestroyLutTextureSet(set);
                return;
            }
            ++drainIterations;
        }
    }

    set.levels->setData(QOpenGLTexture::RGBA, QOpenGLTexture::UInt16, levelsBytes.constData());
    set.matrixR->setData(QOpenGLTexture::RGBA, QOpenGLTexture::UInt16, matrixRBytes.constData());
    set.matrixG->setData(QOpenGLTexture::RGBA, QOpenGLTexture::UInt16, matrixGBytes.constData());
    set.matrixB->setData(QOpenGLTexture::RGBA, QOpenGLTexture::UInt16, matrixBBytes.constData());
    set.gamma->setData(QOpenGLTexture::RGBA, QOpenGLTexture::UInt16, gammaBytes.constData());
    set.contrastCurve->setData(QOpenGLTexture::Red, QOpenGLTexture::Float32, contrastCurveBytes.constData());
    set.shadowsHighlightsCurve->setData(QOpenGLTexture::Red, QOpenGLTexture::Float32, shadowsHighlightsCurveBytes.constData());
    if ( set.creativeCurves )
    {
        set.creativeCurves->setData(QOpenGLTexture::RGBA, QOpenGLTexture::UInt16, creativeCurvesBytes.constData());
    }
    if ( set.hueVsCurves )
    {
        set.hueVsCurves->setData(QOpenGLTexture::RGBA, QOpenGLTexture::Float32, hueVsCurvesBytes.constData());
    }

    const GLenum uploadError = gl ? gl->glGetError() : GL_NO_ERROR;
    if ( !gl || uploadError != GL_NO_ERROR )
    {
        gpuPreviewProcessingDestroyLutTextureSet(set);
        return;
    }

    set.signature = config.signature;
    set.rawLutSignature = config.rawLutSignature;
    std::memcpy(set.lutGroupDigests, config.lutGroupDigests, sizeof(set.lutGroupDigests));
    set.signatureValid = true;
}

bool gpuPreviewProcessingLutTextureSetKeyMatches(const GpuPreviewProcessingLutTextureSet & set,
                                                 const GpuPreviewProcessingConfig & config)
{
    return set.signatureValid
        && set.signature == config.signature
        && set.rawLutSignature == config.rawLutSignature;
}

const char * gpuPreviewProcessingLutGroupName(int group)
{
    static const char * const kNames[GpuPreviewLutGroupCount] = {
        "levels", "matrix", "matrix_raw", "gamma", "contrast_curve", "sh_curve",
        "creative", "hue_vs", "lut3d", "highest_green", "highest_green_diso",
        "wb_matrix", "other_uniforms"
    };
    return (group >= 0 && group < GpuPreviewLutGroupCount) ? kNames[group] : "unknown";
}

const char * gpuPreviewProcessingLutTextureSetMissGroup(const GpuPreviewProcessingLutTextureSet & set,
                                                        const GpuPreviewProcessingConfig & config)
{
    if ( !set.signatureValid ) return "unbuilt";
    for (int group = 0; group < GpuPreviewLutGroupCount; ++group)
    {
        if ( set.lutGroupDigests[group] != config.lutGroupDigests[group] )
        {
            return gpuPreviewProcessingLutGroupName(group);
        }
    }
    return "unknown";
}

bool gpuPreviewProcessingLutTextureSetReady(const GpuPreviewProcessingLutTextureSet & set,
                                            const GpuPreviewProcessingConfig & config)
{
    // FAIL CLOSED (GPU-TEXNR-S1-DARK-GREEN-1 round 2): signatureValid is only set by
    // gpuPreviewProcessingUpdateLutTextureSet() after every LUT texture is confirmed
    // GL-created and uploaded (see above) -- checking it here, not just the pointers,
    // is what makes readiness reflect actual GL success rather than "five non-null
    // C++ wrappers", which a never-created QOpenGLTexture would otherwise satisfy.
    // PLAYBACK-SEEK-RENDER-PARITY-1: an active creative-curve / hue-vs stage is part
    // of the look, not an optional extra -- without its texture the set is NOT ready,
    // so a recon texture is refused rather than presented with the stage dropped.
    return config.enabled
        && set.signatureValid
        && set.levels && set.matrixR && set.matrixG && set.matrixB && set.gamma
        && (!config.applyCreativeCurves || previewProcessingTextureIsReady(set.creativeCurves))
        && (!config.applyHueVs || previewProcessingTextureIsReady(set.hueVsCurves));
}

bool gpuPreviewProcessingReconTexturePresentationRefused(
    bool presentingReconTexture,
    const GpuPreviewProcessingLutTextureSet & set,
    const GpuPreviewProcessingConfig & config)
{
    return presentingReconTexture && !gpuPreviewProcessingLutTextureSetReady(set, config);
}

namespace
{
std::atomic<quint64> g_gpuPresentEventSessionId{0};
std::atomic<qint64> g_gpuPresentEventLastPresentedFrame{-1};
std::atomic<quint64> g_gpuPresentEventTextureReallocs{0};
}

void gpuPresentEventSetContext(quint64 sessionId, qint64 lastPresentedFrame)
{
    g_gpuPresentEventSessionId.store(sessionId, std::memory_order_relaxed);
    g_gpuPresentEventLastPresentedFrame.store(lastPresentedFrame, std::memory_order_relaxed);
}

void gpuPresentEventNoteTextureRealloc(const char * site, int width, int height)
{
    const quint64 count =
        g_gpuPresentEventTextureReallocs.fetch_add(1, std::memory_order_relaxed) + 1;
    qInfo().noquote()
        << QStringLiteral(
               "gpu_present_event kind=%1 session=%2 last_presented_frame=%3 "
               "wall_ms=%4 width=%5 height=%6 count=%7" )
               .arg( QString::fromLatin1( site ) )
               .arg( g_gpuPresentEventSessionId.load( std::memory_order_relaxed ) )
               .arg( g_gpuPresentEventLastPresentedFrame.load( std::memory_order_relaxed ) )
               .arg( mlv_stage_timing_now() * 1000.0, 0, 'f', 3 )
               .arg( width )
               .arg( height )
               .arg( count );
}

quint64 gpuPresentEventTextureReallocCount()
{
    return g_gpuPresentEventTextureReallocs.load(std::memory_order_relaxed);
}

void gpuPresentEventLogReconLine(const char * line)
{
    if ( !line ) return;
    qInfo().noquote()
        << QStringLiteral( "%1 session=%2 last_presented_frame=%3" )
               .arg( QString::fromLatin1( line ) )
               .arg( g_gpuPresentEventSessionId.load( std::memory_order_relaxed ) )
               .arg( g_gpuPresentEventLastPresentedFrame.load( std::memory_order_relaxed ) );
}

const char * gpuPreviewProcessingShBlurUploadModeSwitchName(void)
{
    return "MLVAPP_GPU_SH_BLUR_UPLOAD_MODE";
}

GpuShBlurUploadMode gpuPreviewProcessingShBlurUploadModeFromValue(const QString & value)
{
    const QString mode = value.trimmed().toLower();
    if ( mode == QLatin1String("client") ) return GpuShBlurUploadClient;
    if ( mode == QLatin1String("skip") ) return GpuShBlurUploadSkip;
    if ( mode == QLatin1String("pbo") || mode.isEmpty() ) return GpuShBlurUploadPbo;
    return GpuShBlurUploadPbo;
}

const char * gpuPreviewProcessingShBlurUploadModeName(GpuShBlurUploadMode mode)
{
    switch ( mode )
    {
    case GpuShBlurUploadSkip: return "skip";
    case GpuShBlurUploadPbo: return "pbo";
    case GpuShBlurUploadClient: break;
    }
    return "client";
}

GpuShBlurUploadMode gpuPreviewProcessingShBlurUploadMode(void)
{
    return gpuPreviewProcessingShBlurUploadModeFromValue(
        qEnvironmentVariable(gpuPreviewProcessingShBlurUploadModeSwitchName()));
}

namespace
{
/* One gpu_present_event line whenever the steady upload mode differs from the last one
 * logged, so a leg's records name the mode it ran (bench arms are env-only). */
void noteShBlurUploadMode(GpuShBlurUploadMode mode)
{
    static std::atomic<int> lastLogged{-1};
    if ( lastLogged.exchange(static_cast<int>(mode), std::memory_order_relaxed) == static_cast<int>(mode) ) return;
    gpuPresentEventLogReconLine(
        QStringLiteral("gpu_present_event kind=sh_blur_upload_mode mode=%1")
            .arg(QString::fromLatin1(gpuPreviewProcessingShBlurUploadModeName(mode)))
            .toLatin1().constData());
}

bool noteShBlurPboFallback(const char * why)
{
    static std::atomic<bool> logged{false};
    if ( !logged.exchange(true, std::memory_order_relaxed) )
    {
        gpuPresentEventLogReconLine(
            QStringLiteral("gpu_present_event kind=sh_blur_pbo_fallback reason=%1")
                .arg(QString::fromLatin1(why)).toLatin1().constData());
    }
    return false;
}

/* PLAYBACK-GPU-EPISODIC-STALL-1 r2: the steady blur upload through a pixel unpack
 * buffer. The buffer is orphaned (glBufferData with no data) before every map, so
 * the map never waits for the previous frame's transfer; the blur is packed straight
 * into the mapping (no 2 MB QByteArray), and glTexSubImage2D sources offset 0 of the
 * bound buffer. Returns false, with nothing uploaded and no buffer left bound, when
 * the context cannot do it; the caller then uploads from client memory.
 * laps (optional): PLAYBACK-CUDA-BLUR-UPLOAD-STALL-CODE-1, the wall time of each call. */
bool uploadShBlurThroughPbo(GpuPreviewProcessingLutTextureSet & set,
                            const uint16_t * blurRgb16,
                            int blurWidth,
                            int blurHeight,
                            GpuShBlurUploadLaps * laps)
{
#ifndef GL_PIXEL_UNPACK_BUFFER
#define GL_PIXEL_UNPACK_BUFFER 0x88EC
#endif
#ifndef GL_STREAM_DRAW
#define GL_STREAM_DRAW 0x88E0
#endif
#ifndef GL_MAP_WRITE_BIT
#define GL_MAP_WRITE_BIT 0x0002
#endif
#ifndef GL_MAP_INVALIDATE_BUFFER_BIT
#define GL_MAP_INVALIDATE_BUFFER_BIT 0x0008
#endif
#ifndef GL_MAP_UNSYNCHRONIZED_BIT
#define GL_MAP_UNSYNCHRONIZED_BIT 0x0020
#endif
    QOpenGLContext * context = QOpenGLContext::currentContext();
    if ( !context ) return noteShBlurPboFallback("no_context");
    const bool canMapRange = context->format().version() >= qMakePair(3, 0)
        || ( !context->isOpenGLES() && context->hasExtension(QByteArrayLiteral("GL_ARB_map_buffer_range")) );
    if ( !canMapRange ) return noteShBlurPboFallback("no_map_buffer_range");
    // One call, with the clock read just before and just after it.
    const auto timed = [laps](double GpuShBlurUploadLaps::* part, auto && call)
    {
        playback_blur_split::timeCall(laps ? &(laps->*part) : nullptr, std::chrono::steady_clock::now, call);
    };
    QOpenGLExtraFunctions * gl = context->extraFunctions();
    const int ringSlot = set.shadowsHighlightsBlurPboNext % GpuPreviewProcessingLutTextureSet::kShBlurPboRingSize;
    set.shadowsHighlightsBlurPboNext = (ringSlot + 1) % GpuPreviewProcessingLutTextureSet::kShBlurPboRingSize;
    if ( !set.shadowsHighlightsBlurPbos[ringSlot] )
    {
        GLuint pbo = 0;
        timed(&GpuShBlurUploadLaps::gen_ms, [&] { gl->glGenBuffers(1, &pbo); });
        if ( !pbo ) return noteShBlurPboFallback("gen_buffers");
        set.shadowsHighlightsBlurPbos[ringSlot] = pbo;
        set.shadowsHighlightsBlurPboBytes[ringSlot] = 0;
    }
    const int pixelCount = blurWidth * blurHeight;
    const GLsizeiptr bytes = static_cast<GLsizeiptr>(pixelCount) * 4 * static_cast<GLsizeiptr>(sizeof(uint16_t));
    timed(&GpuShBlurUploadLaps::bind_ms, [&] { gl->glBindBuffer(GL_PIXEL_UNPACK_BUFFER, set.shadowsHighlightsBlurPbos[ringSlot]); });
    GLbitfield mapFlags = GL_MAP_WRITE_BIT | GL_MAP_INVALIDATE_BUFFER_BIT;
    if ( set.shadowsHighlightsBlurPboBytes[ringSlot] != static_cast<int>(bytes) )
    {
        timed(&GpuShBlurUploadLaps::bufferdata_ms, [&] { gl->glBufferData(GL_PIXEL_UNPACK_BUFFER, bytes, nullptr, GL_STREAM_DRAW); });
        set.shadowsHighlightsBlurPboBytes[ringSlot] = static_cast<int>(bytes);
    }
    else
    {
        mapFlags = GL_MAP_WRITE_BIT | GL_MAP_UNSYNCHRONIZED_BIT;
    }
    void * mapped = nullptr;
    timed(&GpuShBlurUploadLaps::map_ms, [&] { mapped = gl->glMapBufferRange(GL_PIXEL_UNPACK_BUFFER, 0, bytes, mapFlags); });
    if ( !mapped )
    {
        timed(&GpuShBlurUploadLaps::bind_ms, [&] { gl->glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0); });
        return noteShBlurPboFallback("map_failed");
    }
    timed(&GpuShBlurUploadLaps::pack_ms, [&] { packRgb16Into(static_cast<uint16_t *>(mapped), blurRgb16, pixelCount); });
    bool unmapped = false;
    timed(&GpuShBlurUploadLaps::unmap_ms, [&] { unmapped = gl->glUnmapBuffer(GL_PIXEL_UNPACK_BUFFER) == GL_TRUE; });
    if ( !unmapped )
    {
        timed(&GpuShBlurUploadLaps::bind_ms, [&] { gl->glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0); });
        return noteShBlurPboFallback("unmap_lost");
    }
    timed(&GpuShBlurUploadLaps::bind_ms, [&] { set.shadowsHighlightsBlur->bind(); });
    timed(&GpuShBlurUploadLaps::texsub_ms, [&] { gl->glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, blurWidth, blurHeight, GL_RGBA, GL_UNSIGNED_SHORT, nullptr); });
    timed(&GpuShBlurUploadLaps::bind_ms, [&] { set.shadowsHighlightsBlur->release(); });
    timed(&GpuShBlurUploadLaps::bind_ms, [&] { gl->glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0); });
    return true;
}
}

bool gpuPreviewProcessingUpdateShadowsHighlightsBlurTexture(
    GpuPreviewProcessingLutTextureSet & set,
    const GpuPreviewProcessingConfig & config,
    int width,
    int height,
    GpuPresentSetupTiming * setupTiming)
{
    if ( !config.enabled || !config.applyShadowsHighlights || width <= 0 || height <= 0
      || !gpuPreviewProcessingHasShadowsHighlightsFrameState(config, width, height) )
    {
        set.shadowsHighlightsBlurReady = false;
        return false;
    }

    /* PLAYBACK-GL-PRESENT-SETUP-STALL-1: wall spans only (nsecsElapsed reads, no GL query
     * or fence), so the drain / upload / check split costs nothing the GPU can see. */
    QElapsedTimer spanTimer;
    if ( setupTiming ) spanTimer.start();
    auto spanMs = [&spanTimer, setupTiming]() -> double
    {
        return setupTiming ? static_cast<double>(spanTimer.nsecsElapsed()) / 1000000.0 : 0.0;
    };

    auto failClosed = [&]() -> bool
    {
        delete set.shadowsHighlightsBlur;
        set.shadowsHighlightsBlur = nullptr;
        set.shadowsHighlightsBlurWidth = 0;
        set.shadowsHighlightsBlurHeight = 0;
        set.shadowsHighlightsBlurReady = false;
        set.shadowsHighlightsBlurQuarter = false;
        return false;
    };

    /* PLAYBACK-SH-OFF-CPU-PATH-1: a quarter-res frame state uploads a
     * (width/4) x (height/4) texture; the display shader upsamples it. */
    const int blurWidth = config.shadowsHighlightsBlurQuarter ? width / 4 : width;
    const int blurHeight = config.shadowsHighlightsBlurQuarter ? height / 4 : height;
    bool allocatedThisCall = false;
    if ( !set.shadowsHighlightsBlur
      || !set.shadowsHighlightsBlur->isCreated()
      || set.shadowsHighlightsBlurWidth != blurWidth
      || set.shadowsHighlightsBlurHeight != blurHeight )
    {
        allocatedThisCall = true;
        const double reallocStartMs = spanMs();
        delete set.shadowsHighlightsBlur;
        set.shadowsHighlightsBlur = createFrameTexture(blurWidth, blurHeight);
        set.shadowsHighlightsBlurWidth = blurWidth;
        set.shadowsHighlightsBlurHeight = blurHeight;
        gpuPresentEventNoteTextureRealloc("sh_blur_texture_realloc", blurWidth, blurHeight);
        if ( setupTiming ) setupTiming->realloc_ms += spanMs() - reallocStartMs;
    }
    set.shadowsHighlightsBlurQuarter = config.shadowsHighlightsBlurQuarter;
    if ( !previewProcessingTextureIsReady(set.shadowsHighlightsBlur) )
    {
        return failClosed();
    }

    const uint16_t * blurRgb16 =
        reinterpret_cast<const uint16_t *>(config.shadowsHighlightsBlur.constData());

    // PLAYBACK-GL-PRESENT-SETUP-STALL-1 (row R3, F-c1): the steady-state upload, into the
    // texture an earlier call created at this exact size and format, takes no glGetError.
    // With the NVIDIA driver's threaded optimisation glGetError makes the GUI thread wait
    // for the driver thread, and this pair ran on every present: the HEAVY pace legs
    // charged 136-421 ms stalls to the drain alone. A same-size, same-format
    // glTexSubImage2D into a created texture can only fail on context loss or out of
    // memory, and context loss already routes through aboutToBeDestroyed ->
    // cleanupGLResources, which destroys this texture so the next call is an allocation
    // upload again (drained and checked below).
    if ( !allocatedThisCall )
    {
        // PLAYBACK-GPU-EPISODIC-STALL-1 r2: the ~250 ms GUI-thread block sits inside this
        // client-memory upload (Bachelor r1 attribution); the mode picks how it is done.
        // Client keeps the pre-r2 span (the setData call alone); Pbo's span is the whole
        // steady upload (map, pack, unmap, glTexSubImage2D); Skip adds nothing. The one
        // client-memory setData below serves Client and a Pbo that could not be set up.
        const GpuShBlurUploadMode mode = gpuPreviewProcessingShBlurUploadMode();
        noteShBlurUploadMode(mode);
        double steadyUploadStartMs = spanMs();
        const bool uploadedThroughPbo = mode == GpuShBlurUploadPbo
            && uploadShBlurThroughPbo(set, blurRgb16, blurWidth, blurHeight,
                                      setupTiming ? &setupTiming->blur_laps : nullptr);
        // GpuShBlurUploadSkip: MEASUREMENT ONLY, the texture keeps its allocation-time blur.
        if ( mode != GpuShBlurUploadSkip && !uploadedThroughPbo )
        {
            const bool afterPbo = mode == GpuShBlurUploadPbo;
            QByteArray packed;
            playback_blur_split::timeCall(setupTiming && afterPbo ? &setupTiming->blur_laps.pack_ms : nullptr, std::chrono::steady_clock::now,
                                          [&] { packed = packRgb16Texture(blurRgb16, blurWidth * blurHeight); });
            if ( !afterPbo ) steadyUploadStartMs = spanMs();
            playback_blur_split::timeCall(setupTiming ? &setupTiming->blur_laps.client_ms : nullptr, std::chrono::steady_clock::now,
                                          [&] { set.shadowsHighlightsBlur->setData(QOpenGLTexture::RGBA, QOpenGLTexture::UInt16, packed.constData()); });
        }
        if ( setupTiming && mode != GpuShBlurUploadSkip )
            setupTiming->blur_laps.route = uploadedThroughPbo ? "pbo"
                : mode == GpuShBlurUploadPbo ? "pbo_then_client" : "client";
        if ( mode != GpuShBlurUploadSkip && setupTiming ) setupTiming->blur_upload_ms += spanMs() - steadyUploadStartMs;
        if ( setupTiming ) setupTiming->blur_steady_upload = mode != GpuShBlurUploadSkip;
        set.shadowsHighlightsBlurReady = true;
        return true;
    }

    const QByteArray packed = packRgb16Texture(blurRgb16, blurWidth * blurHeight);

    // The (re)allocation upload keeps the FAIL CLOSED discipline of
    // gpuPreviewProcessingUpdateLutTextureSet (GPU-TEXNR-S1-DARK-GREEN-1): drain any
    // stale GL error before the upload so it is never misattributed, then confirm the
    // upload actually succeeded rather than trusting setData()'s void return.
    QOpenGLContext * currentContext = QOpenGLContext::currentContext();
    QOpenGLFunctions * gl = currentContext ? currentContext->functions() : nullptr;
    const double drainStartMs = spanMs();
    if ( gl )
    {
        constexpr GLenum kGlContextLost = 0x0507;
        int drainIterations = 0;
        GLenum drainedError = GL_NO_ERROR;
        while ( drainIterations < 16 && (drainedError = gl->glGetError()) != GL_NO_ERROR )
        {
            if ( drainedError == kGlContextLost )
            {
                if ( setupTiming ) setupTiming->blur_drain_ms += spanMs() - drainStartMs;
                return failClosed();
            }
            ++drainIterations;
        }
    }
    const double uploadStartMs = spanMs();
    if ( setupTiming ) setupTiming->blur_drain_ms += uploadStartMs - drainStartMs;

    set.shadowsHighlightsBlur->setData(QOpenGLTexture::RGBA, QOpenGLTexture::UInt16, packed.constData());

    const double checkStartMs = spanMs();
    if ( setupTiming ) setupTiming->blur_upload_ms += checkStartMs - uploadStartMs;
    const GLenum uploadError = gl ? gl->glGetError() : GL_NO_ERROR;
    if ( setupTiming ) setupTiming->blur_check_ms += spanMs() - checkStartMs;
    if ( !gl || uploadError != GL_NO_ERROR )
    {
        return failClosed();
    }

    set.shadowsHighlightsBlurReady = true;
    return true;
}

void gpuPreviewProcessingBindDisplayUniformsAndTextures(
    QOpenGLShaderProgram * program,
    const GpuPreviewProcessingConfig & config,
    const GpuPreviewProcessingLutTextureSet & lutSet,
    const GpuPreviewProcessingDisplayUniforms & uniforms,
    bool lutsReady)
{
    if ( !program ) return;

    program->setUniformValue("textureSize", uniforms.textureSize);
    program->setUniformValue("frameTextureMode", uniforms.frameTextureMode);
    program->setUniformValue("samplingMode", uniforms.samplingMode);
    program->setUniformValue("zebraEnabled", uniforms.zebraEnabled ? 1.0f : 0.0f);
    program->setUniformValue("zebraUnderThreshold", uniforms.zebraUnderThreshold);
    program->setUniformValue("zebraOverThreshold", uniforms.zebraOverThreshold);
    program->setUniformValue("previewProcessingEnabled", lutsReady ? 1.0f : 0.0f);
    program->setUniformValue("previewUseCameraMatrix", config.useCameraMatrix ? 1.0f : 0.0f);
    program->setUniformValue("previewApplyGamutCompression", config.applyGamutCompression ? 1.0f : 0.0f);
    program->setUniformValue("previewPreCameraClamp", config.preCameraClamp ? 1.0f : 0.0f);
    program->setUniformValue("previewProperWbRow0",
                             QVector3D(config.properWbMatrix[0], config.properWbMatrix[1], config.properWbMatrix[2]));
    program->setUniformValue("previewProperWbRow1",
                             QVector3D(config.properWbMatrix[3], config.properWbMatrix[4], config.properWbMatrix[5]));
    program->setUniformValue("previewProperWbRow2",
                             QVector3D(config.properWbMatrix[6], config.properWbMatrix[7], config.properWbMatrix[8]));
    program->setUniformValue("previewRgbToY",
                             QVector3D(config.rgbToY[0], config.rgbToY[1], config.rgbToY[2]));

    if ( lutsReady && lutSet.levels )
    {
        program->setUniformValue("levelsLut", 1);
        lutSet.levels->bind(1);
    }
    if ( lutsReady && lutSet.matrixR )
    {
        program->setUniformValue("matrixLutR", 2);
        lutSet.matrixR->bind(2);
    }
    if ( lutsReady && lutSet.matrixG )
    {
        program->setUniformValue("matrixLutG", 3);
        lutSet.matrixG->bind(3);
    }
    if ( lutsReady && lutSet.matrixB )
    {
        program->setUniformValue("matrixLutB", 4);
        lutSet.matrixB->bind(4);
    }
    if ( lutsReady && lutSet.gamma )
    {
        program->setUniformValue("gammaLut", 5);
        lutSet.gamma->bind(5);
    }

    // CUDA-PLAYBACK-LOOK-PARITY-1: contrast+pivot and shadows/highlights.
    // Each stage's previewApply* gate is bound false whenever its own
    // texture is not ready (independently of the core 5 LUTs via lutsReady),
    // so a contrast-curve or blur-upload failure disables just that one
    // look-parity stage rather than refusing the whole recon presentation --
    // the caller is expected to record the drop via telemetry (round-1 v2.1:
    // no silent drop).
    const bool contrastReady = lutsReady && previewProcessingTextureIsReady(lutSet.contrastCurve);
    program->setUniformValue("previewApplyInLoopContrast",
                             (contrastReady && config.applyInLoopContrast) ? 1.0f : 0.0f);
    if ( contrastReady )
    {
        program->setUniformValue("inLoopContrastCurve", 6);
        lutSet.contrastCurve->bind(6);
    }

    const bool shadowsHighlightsReady =
        lutsReady
        && previewProcessingTextureIsReady(lutSet.shadowsHighlightsCurve)
        && lutSet.shadowsHighlightsBlurReady
        && previewProcessingTextureIsReady(lutSet.shadowsHighlightsBlur);
    program->setUniformValue("previewApplyShadowsHighlights",
                             (shadowsHighlightsReady && config.applyShadowsHighlights) ? 1.0f : 0.0f);
    program->setUniformValue("previewShadowsHighlightsCurveIndexMask",
                             config.shadowsHighlightsCurveIndexMask ? 1.0f : 0.0f);
    program->setUniformValue("shadowsHighlightsBlurQuarter",
                             (shadowsHighlightsReady && lutSet.shadowsHighlightsBlurQuarter) ? 1.0f : 0.0f);
    program->setUniformValue("shadowsHighlightsBlurSize",
                             QVector2D(static_cast<float>(qMax(1, lutSet.shadowsHighlightsBlurWidth)),
                                       static_cast<float>(qMax(1, lutSet.shadowsHighlightsBlurHeight))));
    if ( shadowsHighlightsReady )
    {
        program->setUniformValue("shadowsHighlightsCurve", 7);
        lutSet.shadowsHighlightsCurve->bind(7);
        program->setUniformValue("shadowsHighlightsBlurTexture", 8);
        lutSet.shadowsHighlightsBlur->bind(8);
    }

    program->setUniformValue("previewApplyVibrance", config.applyVibrance ? 1.0f : 0.0f);
    program->setUniformValue("previewVibrance", config.vibrance);

    // PLAYBACK-SEEK-RENDER-PARITY-1: the post-gamma creative chain. Unlike the
    // contrast / S-H gates above, a texture-backed stage here is never bound off
    // while its config flag is on: gpuPreviewProcessingLutTextureSetReady() already
    // requires its texture, so lutsReady false (the passthrough branch, refused for
    // recon textures) is the only way it is not applied.
    // Bound whenever present (like the contrast curve), so the release below mirrors
    // the bind exactly; the uniform gate decides whether the stage runs.
    const bool creativeCurvesReady = lutsReady && previewProcessingTextureIsReady(lutSet.creativeCurves);
    program->setUniformValue("previewApplyCreativeCurves",
                             (creativeCurvesReady && config.applyCreativeCurves) ? 1.0f : 0.0f);
    if ( creativeCurvesReady )
    {
        program->setUniformValue("creativeCurveLut", 9);
        lutSet.creativeCurves->bind(9);
    }
    const bool hueVsReady = lutsReady && previewProcessingTextureIsReady(lutSet.hueVsCurves);
    program->setUniformValue("previewApplyHueVs", (hueVsReady && config.applyHueVs) ? 1.0f : 0.0f);
    if ( hueVsReady )
    {
        program->setUniformValue("hueVsCurves", 10);
        lutSet.hueVsCurves->bind(10);
    }
    program->setUniformValue("previewApplySaturation", config.applySaturation ? 1.0f : 0.0f);
    program->setUniformValue("previewSaturation", config.saturation);
    program->setUniformValue("previewApplyToning", config.applyToning ? 1.0f : 0.0f);
    program->setUniformValue("previewToningGain",
                             QVector3D(config.toningGain[0], config.toningGain[1], config.toningGain[2]));
    program->setUniformValue("previewApplyAgx", config.applyAgx ? 1.0f : 0.0f);
    program->setUniformValue("previewAgxFwd0", QVector3D(config.agxForward[0], config.agxForward[1], config.agxForward[2]));
    program->setUniformValue("previewAgxFwd1", QVector3D(config.agxForward[3], config.agxForward[4], config.agxForward[5]));
    program->setUniformValue("previewAgxFwd2", QVector3D(config.agxForward[6], config.agxForward[7], config.agxForward[8]));
    program->setUniformValue("previewAgxInv0", QVector3D(config.agxInverse[0], config.agxInverse[1], config.agxInverse[2]));
    program->setUniformValue("previewAgxInv1", QVector3D(config.agxInverse[3], config.agxInverse[4], config.agxInverse[5]));
    program->setUniformValue("previewAgxInv2", QVector3D(config.agxInverse[6], config.agxInverse[7], config.agxInverse[8]));
}

void gpuPreviewProcessingReleaseDisplayTextures(const GpuPreviewProcessingLutTextureSet & lutSet,
                                                bool lutsReady)
{
    if ( lutsReady && lutSet.levels ) lutSet.levels->release();
    if ( lutsReady && lutSet.matrixR ) lutSet.matrixR->release();
    if ( lutsReady && lutSet.matrixG ) lutSet.matrixG->release();
    if ( lutsReady && lutSet.matrixB ) lutSet.matrixB->release();
    if ( lutsReady && lutSet.gamma ) lutSet.gamma->release();
    if ( lutsReady && previewProcessingTextureIsReady(lutSet.contrastCurve) )
    {
        lutSet.contrastCurve->release();
    }
    if ( lutsReady
      && previewProcessingTextureIsReady(lutSet.shadowsHighlightsCurve)
      && lutSet.shadowsHighlightsBlurReady
      && previewProcessingTextureIsReady(lutSet.shadowsHighlightsBlur) )
    {
        lutSet.shadowsHighlightsCurve->release();
        lutSet.shadowsHighlightsBlur->release();
    }
    if ( lutsReady && previewProcessingTextureIsReady(lutSet.creativeCurves) )
    {
        lutSet.creativeCurves->release();
    }
    if ( lutsReady && previewProcessingTextureIsReady(lutSet.hueVsCurves) )
    {
        lutSet.hueVsCurves->release();
    }
}

QByteArray gpuPreviewProcessingComposeCreativeCurvesRgba16(const GpuPreviewProcessingConfig & config)
{
    QByteArray packed(kLutTextureEdge * kLutTextureEdge * 4 * static_cast<int>(sizeof(uint16_t)),
                      Qt::Uninitialized);
    const int tableBytes = static_cast<int>(65536u * sizeof(uint16_t));
    auto table = [tableBytes](const QByteArray & bytes) -> const uint16_t *
    {
        return bytes.size() >= tableBytes ? reinterpret_cast<const uint16_t *>(bytes.constData()) : nullptr;
    };
    const uint16_t * curve = table(config.contrastCurveLut);
    const uint16_t * gradationY = table(config.gradationLutY);
    const uint16_t * perChannel[3] = { table(config.gradationLutR),
                                       table(config.gradationLutG),
                                       table(config.gradationLutB) };
    uint16_t * dest = reinterpret_cast<uint16_t *>(packed.data());
    for (int index = 0; index < 65536; ++index)
    {
        const uint16_t curved = curve ? curve[index] : static_cast<uint16_t>(index);
        const uint16_t graded = gradationY ? gradationY[curved] : curved;
        for (int channel = 0; channel < 3; ++channel)
        {
            dest[index * 4 + channel] = perChannel[channel] ? perChannel[channel][graded] : graded;
        }
        dest[index * 4 + 3] = 65535;
    }
    return packed;
}

QByteArray gpuPreviewProcessingPackHueVsCurvesRgba32F(const GpuPreviewProcessingConfig & config)
{
    QByteArray packed(kHueVsCurveTextureWidth * kHueVsCurveTextureHeight * 4
                      * static_cast<int>(sizeof(float)), Qt::Uninitialized);
    std::memset(packed.data(), 0, static_cast<size_t>(packed.size()));
    const int curveBytes = static_cast<int>(kHueVsCurveSamples * sizeof(float));
    const QByteArray * curves[4] = { &config.hueVsHueCurve, &config.hueVsSaturationCurve,
                                     &config.hueVsLumaCurve, &config.lumaVsSaturationCurve };
    float * dest = reinterpret_cast<float *>(packed.data());
    for (int channel = 0; channel < 4; ++channel)
    {
        if ( curves[channel]->size() < curveBytes ) continue;
        const float * source = reinterpret_cast<const float *>(curves[channel]->constData());
        for (int index = 0; index < static_cast<int>(kHueVsCurveSamples); ++index)
        {
            dest[index * 4 + channel] = source[index];
        }
    }
    return packed;
}

QStringList gpuPreviewProcessingDisplayShaderRefusedStages(const GpuPreviewProcessingConfig & config)
{
    QStringList stages;
    if ( !config.enabled ) return stages;
    if ( config.applyVignette ) stages << QStringLiteral("vignette");
    if ( config.applyHighlightReconstruction ) stages << QStringLiteral("highlight_reconstruction");
    if ( config.applyGradient ) stages << QStringLiteral("gradient");
    if ( config.applyLut ) stages << QStringLiteral("lut");
    if ( config.applyChroma ) stages << QStringLiteral("chroma_separation");
    if ( config.applySharpen ) stages << QStringLiteral("sharpen");
    if ( config.applyMedian ) stages << QStringLiteral("median_denoise");
    return stages;
}

QStringList gpuPreviewProcessingDisplayShaderRefusedStages(const processingObject_t * processing)
{
    /* Mirrors gpuPreviewProcessingBuildConfig's stage flags term for term (pinned
     * by GpuPreviewProcessing.DisplayShaderRefusalPredicateMatchesConfigFlags),
     * then names the stages gpuPreviewProcessingIsSupported rejects outright, so
     * the texture-route fallback reason says which one kept playback off the
     * display shader (GpuPreviewProcessing.DisplayShaderRefusalInventoryNamesGateRejectedStages).
     * The config overload cannot name those: their config is disabled. */
    QStringList stages;
    if ( !processing ) return stages;
    if ( processing->vignette_strength != 0
      && processing->vignette_mask != NULL
      && processing->vignette_end > processing->vignette_mask )
    {
        stages << QStringLiteral("vignette");
    }
    if ( processing->highlight_reconstruction != 0 ) stages << QStringLiteral("highlight_reconstruction");
    const bool gradientAdjustments =
        (processing->gradient_exposure_stops < -0.01 || processing->gradient_exposure_stops > 0.01)
     || (processing->gradient_contrast < -0.01 || processing->gradient_contrast > 0.01);
    if ( processing->gradient_enable != 0 && gradientAdjustments && processing->gradient_mask != NULL )
    {
        stages << QStringLiteral("gradient");
    }
    if ( processing->lut_on != 0 && processing->lut != NULL
      && processing->lut->cube != NULL && processing->lut->dimension > 1 )
    {
        stages << QStringLiteral("lut");
    }
    if ( processing->cs_zone.use_cs != 0 ) stages << QStringLiteral("chroma_separation");
    if ( processing->sharpen > 0.005 && processing->sh_masking == 0 && processing->cs_zone.use_cs == 0 )
    {
        stages << QStringLiteral("sharpen");
    }
    if ( processing->denoiserStrength > 0
      && processing->denoiserWindow >= 1 && processing->denoiserWindow <= 5 )
    {
        stages << QStringLiteral("median_denoise");
    }
    /* Rejected by gpuPreviewProcessingIsSupported (same predicates). */
    if ( processing->filter_on ) stages << QStringLiteral("filter");
    if ( processing->denoiserStrength > 0 && processing->denoiserWindow > 5 )
    {
        stages << QStringLiteral("median_denoise_window");
    }
    if ( processing->rbfDenoiserLuma > 0 || processing->rbfDenoiserChroma > 0 ) stages << QStringLiteral("rbf_denoise");
    if ( processing->grainStrength > 0 ) stages << QStringLiteral("grain");
    if ( processing->ca_desaturate > 0 ) stages << QStringLiteral("ca_correction");
    if ( processing->sharpen > 0.005 && processing->sh_masking > 0 ) stages << QStringLiteral("sharpen_edge_mask");
    if ( processing->sharpen > 0.005 && processing->cs_zone.use_cs )
    {
        stages << QStringLiteral("sharpen_with_chroma_separation");
    }
    if ( std::fabs(processing->clarity) >= 0.01 ) stages << QStringLiteral("clarity");
    if ( processing->transformation != TR_NONE ) stages << QStringLiteral("transform");
    return stages;
}

QString gpuPreviewProcessingDisplayShaderRefusalReason(const QStringList & refusedStages)
{
    if ( refusedStages.isEmpty() ) return QString();
    return QStringLiteral("display_shader_refused_stages=") + refusedStages.join(QLatin1Char(','));
}

bool gpuPreviewProcessingRendererIsSoftware(const QString & rendererDescription)
{
    const QString normalized = rendererDescription.trimmed().toLower();
    return normalized.contains(QStringLiteral("llvmpipe"))
        || normalized.contains(QStringLiteral("softpipe"))
        || normalized.contains(QStringLiteral("software rasterizer"))
        || normalized.contains(QStringLiteral("software renderer"))
        || normalized.contains(QStringLiteral("swiftshader"))
        || normalized.contains(QStringLiteral("warp"))
        || normalized.contains(QStringLiteral("microsoft basic render"))
        || normalized.contains(QStringLiteral("gdi generic"));
}

bool gpuPreviewProcessingIsSupported(const processingObject_t * processing,
                                     QString * reason)
{
    auto reject = [&](const QString & why) -> bool
    {
        if ( reason ) *reason = why;
        return false;
    };

    if ( !processing ) return reject(QStringLiteral("processing object missing"));
    /* highlight_reconstruction is now supported: a per-pixel clipped-green replace
     * (green -> (R+B)/2) keyed on the matrix-green white level / dual-ISO peak,
     * ported as a per-pixel stage (no spatial pass). No reject. */
    /* allow_creative_adjustments no longer has its own reject: the GPU subset
     * shader ports every creative-family stage -- the in-loop simple-contrast
     * factor, hue-vs / luma-vs curves, vibrance, saturation, toning, the contrast
     * curve (pre_calc_curve_r) and the gradation curves (gcurve_*). Clips are
     * still failed closed below on the non-creative features the shader does not
     * implement (gradient, LUT, filter, AgX, denoise, grain, CA, sharpen, chroma
     * separation/blur, clarity, vignette, non-Rec709 gamut),
     * which are gated independently of the creative flag. */
    /* gradient is now supported: a second pre-creative pipeline through the
     * gradient LUTs, blended into the base in gamma space by the gradient mask
     * before the creative chain. Ported as a per-pixel stage (no spatial pass).
     * Reject only when enabled-but-unbuilt (no mask), which the subset cannot
     * reproduce. */
    if ( processing->gradient_enable && processing->gradient_mask == NULL )
    {
        return reject(QStringLiteral("gradient mask unavailable"));
    }
    /* 1D/3D .cube LUTs are supported: applied as the last stage (tetrahedral 3D /
     * per-channel-lerp 1D) from a volume/1D texture. Reject only a malformed cube
     * (the subset cannot reproduce a LUT without valid cube data). */
    if ( processing->lut_on
      && (!processing->lut || !processing->lut->cube || processing->lut->dimension <= 1) )
    {
        return reject(QStringLiteral("LUT enabled but cube unavailable"));
    }
    if ( processing->filter_on ) return reject(QStringLiteral("filter enabled"));
    /* AgX is now supported: a forward compressed-gamut matmul before gamma and
     * the inverse after the creative curves, carried as uniform matrices (no new
     * textures). No reject. */
    /* EXR/cyan-highlight mode is compatible with the preview subset as long as
     * gamut compression stays disabled. The config builder already derives that
     * via applyGamutCompression = false, so do not reject it here. */
    /* Median denoise is supported for windows up to 5 (the GLSL window-median is
     * O(winSize^2)); a larger window is rejected. */
    if ( processing->denoiserStrength > 0 && processing->denoiserWindow > 5 )
    {
        return reject(QStringLiteral("median denoiser window exceeds 5"));
    }
    if ( processing->rbfDenoiserLuma > 0 || processing->rbfDenoiserChroma > 0 ) return reject(QStringLiteral("RBF denoiser enabled"));
    if ( processing->grainStrength > 0 ) return reject(QStringLiteral("grain enabled"));
    if ( processing->ca_desaturate > 0 ) return reject(QStringLiteral("CA correction enabled"));
    /* Sharpen is supported standalone (a 5-tap cross post-pass). The engine
     * interleaves sharpen-on-Y inside the chroma YCbCr round-trip and offers an
     * optional sobel edge mask; those combined paths are not yet ported, so reject
     * sharpen + chroma-separation and sharpen + sobel-mask. */
    if ( processing->sharpen > 0.005 && processing->sh_masking > 0 )
    {
        return reject(QStringLiteral("sharpen edge mask enabled"));
    }
    if ( processing->sharpen > 0.005 && processing->cs_zone.use_cs )
    {
        return reject(QStringLiteral("sharpen with chroma separation enabled"));
    }
    /* Chroma separation/blur is supported: a YCbCr round-trip + optional box blur
     * of Cb/Cr as a post-pass. Reject only an over-radius chroma blur (the GPU box
     * blur is float32-exact only up to radius 127); chroma_blur_radius without
     * use_cs is a no-op in the engine, so it needs no reject. */
    if ( processing->cs_zone.use_cs && processing->cs_zone.chroma_blur_radius > 127 )
    {
        return reject(QStringLiteral("chroma blur radius exceeds 127"));
    }
    if ( std::fabs(processing->clarity) >= 0.01 ) return reject(QStringLiteral("clarity enabled"));
    /* Upside Down (TR_ROT180): applyProcessingObject turns the frame before any
     * stage (get_frame_transformed). Neither shader nor the CPU subset reference
     * rotates, so reject: GPU preview processing turns off and playback renders
     * through the engine, which does. */
    if ( processing->transformation != TR_NONE ) return reject(QStringLiteral("transform (upside down) enabled"));
    /* Shadows/highlights are supported when the caller attaches the current
     * frame's blur mask after the production processing pre-pass has refreshed
     * it. No reject here; gpuPreviewProcessingApplyGpuOffscreen fails closed if
     * frame state is missing. */
    /* Vignette is supported via a full-frame R32F mask texture sampled by the
     * fragment's raster index (the vmpix off-by-one + vignette_end guard mirrored).
     * Reject only when the strength is set but the mask buffer was never built
     * (the subset cannot reproduce vignette without the mask). */
    if ( processing->vignette_strength != 0 && processing->vignette_mask == NULL )
    {
        return reject(QStringLiteral("vignette mask unavailable"));
    }
    /* Non-Rec709 gamut is now supported: the gamut is baked into proper_wb_matrix
     * (already applied in-shader) and the gamut-compression luma weights are
     * derived per-gamut in gpuPreviewProcessingBuildConfig (rgbToY). No reject. */

    if ( reason ) reason->clear();
    return true;
}

GpuPreviewProcessingConfig gpuPreviewProcessingBuildConfig(
    const processingObject_t * processing,
    QString * reason)
{
    GpuPreviewProcessingConfig config;
    if ( !gpuPreviewProcessingIsSupported(processing, reason) )
    {
        return config;
    }

    config.enabled = true;
    config.useCameraMatrix = processing->use_cam_matrix > 0;
    config.applyGamutCompression = config.useCameraMatrix && !processing->exr_mode;
    /* Exposure for the supported subset is preserved through the copied LUTs:
     * negative exposure is already folded into pre_calc_matrix, while positive
     * exposure is already folded into pre_calc_gamma. Keep the source value in
     * the config so tests and future readers can verify that relationship. */
    config.sourceExposureStops = static_cast<float>(processing->exposure_stops);
    for (int index = 0; index < 9; ++index)
    {
        config.properWbMatrix[index] = static_cast<float>(processing->proper_wb_matrix[index]);
    }
    /* Gamut-compression desaturation weights. raw_processing derives rgb_to_Y
     * per gamut (second row of inverse(gamut matrix), raw_processing.c ~2680).
     * Rec709 keeps the exact hardcoded constants so the validated golden output
     * is byte-stable; other gamuts use the engine-derived weights so the GPU
     * gamut-compression path matches production. The matrix itself already
     * carries the gamut via proper_wb_matrix. */
    if ( processing->colour_gamut == GAMUT_Rec709 )
    {
        std::memcpy(config.rgbToY, kRec709RgbToY, sizeof(config.rgbToY));
    }
    else
    {
        double gamutRgbToY[3] = { 0.0, 0.0, 0.0 };
        processingGamutRgbToY(processing->colour_gamut, gamutRgbToY);
        for (int index = 0; index < 3; ++index)
        {
            config.rgbToY[index] = static_cast<float>(gamutRgbToY[index]);
        }
    }
    config.levelsLut = QByteArray(
        reinterpret_cast<const char *>(processing->pre_calc_levels),
        static_cast<int>(65536u * sizeof(uint16_t)));
    config.matrixLutR.resize(static_cast<int>(65536u * sizeof(uint16_t)));
    config.matrixLutG.resize(static_cast<int>(65536u * sizeof(uint16_t)));
    config.matrixLutB.resize(static_cast<int>(65536u * sizeof(uint16_t)));
    uint16_t * matrixR = reinterpret_cast<uint16_t *>(config.matrixLutR.data());
    uint16_t * matrixG = reinterpret_cast<uint16_t *>(config.matrixLutG.data());
    uint16_t * matrixB = reinterpret_cast<uint16_t *>(config.matrixLutB.data());
    config.matrixLutRawR.resize(kMatrixLutBytes);
    config.matrixLutRawG.resize(kMatrixLutBytes);
    config.matrixLutRawB.resize(kMatrixLutBytes);
    int32_t * rawR = reinterpret_cast<int32_t *>(config.matrixLutRawR.data());
    int32_t * rawG = reinterpret_cast<int32_t *>(config.matrixLutRawG.data());
    int32_t * rawB = reinterpret_cast<int32_t *>(config.matrixLutRawB.data());
    for (int index = 0; index < 65536; ++index)
    {
        matrixR[index] = static_cast<uint16_t>(qBound(0, processing->pre_calc_matrix[0][index], 65535));
        matrixG[index] = static_cast<uint16_t>(qBound(0, processing->pre_calc_matrix[4][index], 65535));
        matrixB[index] = static_cast<uint16_t>(qBound(0, processing->pre_calc_matrix[8][index], 65535));
        rawR[index] = qBound<int32_t>(kMatrixRawMin, processing->pre_calc_matrix[0][index], kMatrixRawMax);
        rawG[index] = qBound<int32_t>(kMatrixRawMin, processing->pre_calc_matrix[4][index], kMatrixRawMax);
        rawB[index] = qBound<int32_t>(kMatrixRawMin, processing->pre_calc_matrix[8][index], kMatrixRawMax);
    }
    config.gammaLut = QByteArray(
        reinterpret_cast<const char *>(processing->pre_calc_gamma),
        static_cast<int>(65536u * sizeof(uint16_t)));

    /* Slice 1: post-gamma creative curves (contrast + gradation) ported to the
     * GPU subset shader. gpuPreviewProcessingIsSupported only accepts
     * allow_creative_adjustments when the not-yet-ported creative stages are
     * neutral, so these prebuilt uint16[65536] LUTs are safe to apply verbatim.
     * Order matches raw_processing.c:3696-3738. */
    config.applyCreativeCurves = processing->allow_creative_adjustments != 0;
    config.applyToning = processing->allow_creative_adjustments != 0
                      && (processing->toning_dry < 0.998f
                          || std::fabs(processing->toning_wet[0]) > 0.0005f
                          || std::fabs(processing->toning_wet[1]) > 0.0005f
                          || std::fabs(processing->toning_wet[2]) > 0.0005f);
    config.toningGain[0] = static_cast<float>(processing->toning_dry + processing->toning_wet[0]);
    config.toningGain[1] = static_cast<float>(processing->toning_dry + processing->toning_wet[1]);
    config.toningGain[2] = static_cast<float>(processing->toning_dry + processing->toning_wet[2]);
    config.applyVibrance = processing->allow_creative_adjustments != 0
                        && (processing->vibrance > 1.01 || processing->vibrance < 0.99);
    config.vibrance = static_cast<float>(processing->vibrance);
    config.applySaturation = processing->allow_creative_adjustments != 0
                          && (processing->saturation > 1.01 || processing->saturation < 0.99);
    config.saturation = static_cast<float>(processing->saturation);
    config.applyHueVs = processing->allow_creative_adjustments != 0
                     && (processing->hue_vs_hue_used
                      || processing->hue_vs_saturation_used
                      || processing->hue_vs_luma_used
                      || processing->luma_vs_saturation_used);
    if ( config.applyHueVs )
    {
        /* hue-vs / luma-vs curves are float[36000] in [-1,1]; copied verbatim so
         * the CPU reference and the R32F GPU textures share the exact values
         * (raw_processing.c:3523-3578). */
        const int curveBytes = static_cast<int>(36000u * sizeof(float));
        config.hueVsHueCurve = QByteArray(
            reinterpret_cast<const char *>(processing->hue_vs_hue), curveBytes);
        config.hueVsSaturationCurve = QByteArray(
            reinterpret_cast<const char *>(processing->hue_vs_saturation), curveBytes);
        config.hueVsLumaCurve = QByteArray(
            reinterpret_cast<const char *>(processing->hue_vs_luma), curveBytes);
        config.lumaVsSaturationCurve = QByteArray(
            reinterpret_cast<const char *>(processing->luma_vs_saturation), curveBytes);
    }
    config.applyInLoopContrast = processing->allow_creative_adjustments != 0
                              && std::fabs(processing->contrast) >= 0.01;
    config.sourceContrast = static_cast<float>(processing->contrast);
    if ( config.applyInLoopContrast )
    {
        /* contrast_curve is double[65536] per-luma exposure factors; narrow to
         * float[65536] so the GPU R32F texture and the CPU reference share the
         * exact same values (raw_processing.c:2954). */
        config.inLoopContrastCurve.resize(static_cast<int>(65536u * sizeof(float)));
        float * dst = reinterpret_cast<float *>(config.inLoopContrastCurve.data());
        for (int index = 0; index < 65536; ++index)
        {
            dst[index] = static_cast<float>(processing->contrast_curve[index]);
        }
    }
    config.applyAgx = processing->AgX != 0;
    if ( config.applyAgx )
    {
        /* AgX is a forward compressed-gamut matmul before gamma + the inverse
         * after the creative curves (raw_processing_8bit_kernel.inc:264-281 /
         * 358-368). Carry float-narrowed copies of the engine's double matrices;
         * +/-1 LSB vs the production double path, within the parity tolerance. */
        double fwd[9] = { 0.0 };
        double inv[9] = { 0.0 };
        processingAgxMatrices(fwd, inv);
        for (int index = 0; index < 9; ++index)
        {
            config.agxForward[index] = static_cast<float>(fwd[index]);
            config.agxInverse[index] = static_cast<float>(inv[index]);
        }
    }
    config.applyVignette = processing->vignette_strength != 0;
    config.vignetteStrength = processing->vignette_strength;
    if ( config.applyVignette )
    {
        /* The vignette mask is a full-resolution float[w*h] alpha buffer
         * (processing_object.h:209), copied verbatim. Application matches
         * raw_processing.c:2881-2889: expo_correction *= pow(1 + mask*strength/128,
         * 4), with the vmpix pre-increment (pixel i reads mask[i+1]) and the
         * vignette_end guard (last pixel skips). The gate already failed closed if
         * the mask was unbuilt, so it is non-null here. */
        const float * mask = processing->vignette_mask;
        const ptrdiff_t count = (mask && processing->vignette_end > mask)
            ? (processing->vignette_end - mask) : 0;
        if ( count > 0 )
        {
            config.vignetteMask = QByteArray(reinterpret_cast<const char *>(mask),
                                             static_cast<int>(count * static_cast<ptrdiff_t>(sizeof(float))));
        }
        else
        {
            config.applyVignette = false;
        }
    }
    config.applyShadowsHighlights =
        processingHasShadowsHighlightsAdjustments(processing) != 0;
    if ( config.applyShadowsHighlights )
    {
        config.shadowsHighlightsCurve.resize(static_cast<int>(65536u * sizeof(float)));
        float * dst = reinterpret_cast<float *>(config.shadowsHighlightsCurve.data());
        for (int index = 0; index < 65536; ++index)
        {
            dst[index] = static_cast<float>(
                processing->shadows_highlights.shadow_highlight_curve[index]);
        }
        int curveIndexMask = 0;
        (void)processingGetShadowsHighlightsBlurData(
            processing, nullptr, nullptr, nullptr, &curveIndexMask);
        config.shadowsHighlightsCurveIndexMask = curveIndexMask != 0;
    }
    config.applyLut = processing->lut_on != 0 && processing->lut != NULL
                   && processing->lut->cube != NULL && processing->lut->dimension > 1;
    if ( config.applyLut )
    {
        /* LUT (.cube) is the engine's OUTPUT-stage stage (apply_lut, cube_lut.c:209-340,
         * run last at raw_processing.c:3767, not in the creative loop or direct8 kernel).
         * Copy the raw float cube + params; the shader + CPU reference replicate the
         * domain scaling, tetrahedral (3D) / per-channel-lerp (1D) interpolation, and the
         * intensity blend, applied as the last stage. */
        const lut_t * lut = processing->lut;
        config.lut3d = lut->is3d != 0;
        config.lutDimension = lut->dimension;
        const int clampedIntensity = lut->intensity > 100 ? 100 : lut->intensity;
        config.lutIntensity = clampedIntensity / 100.0f;
        for (int i = 0; i < 3; ++i)
        {
            config.lutDomainMin[i] = lut->domain_min[i];
            config.lutDomainMax[i] = lut->domain_max[i];
        }
        const int dim = config.lutDimension;
        const int entries = config.lut3d ? (dim * dim * dim) : dim;
        config.lutCube = QByteArray(reinterpret_cast<const char *>(lut->cube),
                                    entries * 3 * static_cast<int>(sizeof(float)));
    }
    /* Highlight reconstruction: a per-pixel clipped-green replace. highest_green
     * (non-dual-ISO white-level green) is computed once at matrix build
     * (processing_update_highest_green, processing.c:572); highest_green_diso is
     * the per-frame dual-ISO peak from analyse_frame_highest_green -- production
     * must refresh the config per frame so the diso peak is current. */
    config.applyHighlightReconstruction = processing->highlight_reconstruction != 0;
    config.highlightReconDualIso = (processing->dual_iso != NULL && *processing->dual_iso != 0);
    config.highestGreen = static_cast<int>(processing->highest_green);
    config.highestGreenDiso = static_cast<int>(processing->highest_green_diso);

    /* Gradient: a second pre-creative pipeline blended into the base by the
     * per-pixel mask. Active only when enabled with non-trivial gradient
     * exposure/contrast (the engine's use_gradient_adjustments) and a built mask.
     * The mask is carried as a pointer (frame-sized, no companion length here);
     * the callers read it by pixel index / width*height. */
    const bool gradientAdjustments =
        (processing->gradient_exposure_stops < -0.01 || processing->gradient_exposure_stops > 0.01)
     || (processing->gradient_contrast < -0.01 || processing->gradient_contrast > 0.01);
    config.applyGradient = processing->gradient_enable != 0
                        && gradientAdjustments
                        && processing->gradient_mask != NULL;
    if ( config.applyGradient )
    {
        config.gradientMaskData = processing->gradient_mask;
        config.applyGradientContrast = std::fabs(processing->gradient_contrast) >= 0.01;
        config.gradientHighestGreen = static_cast<int>(processing->highest_green_gradient);
        config.gradientHighestGreenDiso = static_cast<int>(processing->highest_green_gradient_diso);
        config.gradientMatrixLutR.resize(static_cast<int>(65536u * sizeof(uint16_t)));
        config.gradientMatrixLutG.resize(static_cast<int>(65536u * sizeof(uint16_t)));
        config.gradientMatrixLutB.resize(static_cast<int>(65536u * sizeof(uint16_t)));
        uint16_t * gmR = reinterpret_cast<uint16_t *>(config.gradientMatrixLutR.data());
        uint16_t * gmG = reinterpret_cast<uint16_t *>(config.gradientMatrixLutG.data());
        uint16_t * gmB = reinterpret_cast<uint16_t *>(config.gradientMatrixLutB.data());
        for (int index = 0; index < 65536; ++index)
        {
            gmR[index] = static_cast<uint16_t>(qBound(0, processing->pre_calc_matrix_gradient[0][index], 65535));
            gmG[index] = static_cast<uint16_t>(qBound(0, processing->pre_calc_matrix_gradient[4][index], 65535));
            gmB[index] = static_cast<uint16_t>(qBound(0, processing->pre_calc_matrix_gradient[8][index], 65535));
        }
        config.gradientGammaLut = QByteArray(
            reinterpret_cast<const char *>(processing->pre_calc_gamma_gradient),
            static_cast<int>(65536u * sizeof(uint16_t)));
        if ( config.applyGradientContrast )
        {
            config.gradientContrastCurve.resize(static_cast<int>(65536u * sizeof(float)));
            float * gdst = reinterpret_cast<float *>(config.gradientContrastCurve.data());
            for (int index = 0; index < 65536; ++index)
            {
                gdst[index] = static_cast<float>(processing->gradient_contrast_curve[index]);
            }
        }
    }
    /* Chroma separation/blur: a YCbCr round-trip post-pass with an optional box
     * blur of Cb/Cr (raw_processing.c:1816-1971). The engine runs the chroma blur
     * only inside the use_cs block, so chroma_blur_radius without use_cs is inert. */
    config.applyChroma = processing->cs_zone.use_cs != 0;
    config.chromaBlurRadius = config.applyChroma
        ? static_cast<int>(processing->cs_zone.chroma_blur_radius) : 0;

    /* Sharpen: a fixed 5-tap cross post-pass (processingSetSharpening,
     * raw_processing.c:4461). Supported standalone (the gate rejects it combined
     * with chroma separation or the sobel mask). Compute the engine's a/x/y from
     * the slider + bias in double so the GPU LUT and CPU reference match exactly. */
    config.applySharpen = processing->sharpen > 0.005
                       && processing->sh_masking == 0
                       && processing->cs_zone.use_cs == 0;
    if ( config.applySharpen )
    {
        const double s = std::pow(processing->sharpen, 1.5) * 0.55;
        config.sharpenX = s * (1.0 - processing->sharpen_bias);
        config.sharpenY = s * (1.0 + processing->sharpen_bias);
        config.sharpenA = 1.0 + (2.0 * config.sharpenX) + (2.0 * config.sharpenY);
    }

    /* Median denoise: per-pixel square-window median blended by strength/100
     * (denoiser_2d_median.c). Supported for windows up to 5 (winSize<=25); larger
     * windows are rejected (the GLSL order-statistic selection is O(winSize^2)). */
    config.applyMedian = processing->denoiserStrength > 0
                      && processing->denoiserWindow >= 1
                      && processing->denoiserWindow <= 5;
    config.medianWindow = static_cast<int>(processing->denoiserWindow);
    config.medianStrength = static_cast<int>(processing->denoiserStrength);
    if ( config.applyCreativeCurves )
    {
        config.contrastCurveLut = QByteArray(
            reinterpret_cast<const char *>(processing->pre_calc_curve_r),
            static_cast<int>(65536u * sizeof(uint16_t)));
        config.gradationLutY = QByteArray(
            reinterpret_cast<const char *>(processing->gcurve_y),
            static_cast<int>(65536u * sizeof(uint16_t)));
        config.gradationLutR = QByteArray(
            reinterpret_cast<const char *>(processing->gcurve_r),
            static_cast<int>(65536u * sizeof(uint16_t)));
        config.gradationLutG = QByteArray(
            reinterpret_cast<const char *>(processing->gcurve_g),
            static_cast<int>(65536u * sizeof(uint16_t)));
        config.gradationLutB = QByteArray(
            reinterpret_cast<const char *>(processing->gcurve_b),
            static_cast<int>(65536u * sizeof(uint16_t)));
    }

    uint64_t hash = 1469598103934665603ull;
    hash = fnv1a64_append(hash, &config.useCameraMatrix, sizeof(config.useCameraMatrix));
    hash = fnv1a64_append(hash, &config.applyGamutCompression, sizeof(config.applyGamutCompression));
    hash = fnv1a64_append(hash, &config.sourceExposureStops, sizeof(config.sourceExposureStops));
    hash = fnv1a64_append(hash, config.properWbMatrix, sizeof(config.properWbMatrix));
    hash = fnv1a64_append(hash, config.rgbToY, sizeof(config.rgbToY));
    hash = fnv1a64_append(hash, config.levelsLut.constData(), static_cast<size_t>(config.levelsLut.size()));
    hash = fnv1a64_append(hash, config.matrixLutR.constData(), static_cast<size_t>(config.matrixLutR.size()));
    hash = fnv1a64_append(hash, config.matrixLutG.constData(), static_cast<size_t>(config.matrixLutG.size()));
    hash = fnv1a64_append(hash, config.matrixLutB.constData(), static_cast<size_t>(config.matrixLutB.size()));
    hash = fnv1a64_append(hash, config.gammaLut.constData(), static_cast<size_t>(config.gammaLut.size()));
    hash = fnv1a64_append(hash, &config.applyCreativeCurves, sizeof(config.applyCreativeCurves));
    hash = fnv1a64_append(hash, &config.applyToning, sizeof(config.applyToning));
    hash = fnv1a64_append(hash, config.toningGain, sizeof(config.toningGain));
    hash = fnv1a64_append(hash, &config.applyVibrance, sizeof(config.applyVibrance));
    hash = fnv1a64_append(hash, &config.vibrance, sizeof(config.vibrance));
    hash = fnv1a64_append(hash, &config.applySaturation, sizeof(config.applySaturation));
    hash = fnv1a64_append(hash, &config.saturation, sizeof(config.saturation));
    hash = fnv1a64_append(hash, &config.applyHueVs, sizeof(config.applyHueVs));
    hash = fnv1a64_append(hash, &config.applyInLoopContrast, sizeof(config.applyInLoopContrast));
    hash = fnv1a64_append(hash, &config.sourceContrast, sizeof(config.sourceContrast));
    hash = fnv1a64_append(hash, &config.applyAgx, sizeof(config.applyAgx));
    hash = fnv1a64_append(hash, config.agxForward, sizeof(config.agxForward));
    hash = fnv1a64_append(hash, config.agxInverse, sizeof(config.agxInverse));
    hash = fnv1a64_append(hash, &config.applyVignette, sizeof(config.applyVignette));
    hash = fnv1a64_append(hash, &config.vignetteStrength, sizeof(config.vignetteStrength));
    hash = fnv1a64_append(hash, config.vignetteMask.constData(), static_cast<size_t>(config.vignetteMask.size()));
    /* The unclamped diagonal-matrix LUTs change the picture through contrast or
     * shadows/highlights (which multiply them before the 16-bit clamp). Hashing
     * them only then keeps every other config's signature (and the pinned golden
     * signatures) exactly as it was. They ALSO reach the camera matrix directly on
     * the unclamped CPU route, so the texture caches additionally key on
     * config.rawLutSignature (set below), which is not part of `signature`. */
    if ( config.applyInLoopContrast || config.applyShadowsHighlights )
    {
        hash = fnv1a64_append(hash, config.matrixLutRawR.constData(), static_cast<size_t>(config.matrixLutRawR.size()));
        hash = fnv1a64_append(hash, config.matrixLutRawG.constData(), static_cast<size_t>(config.matrixLutRawG.size()));
        hash = fnv1a64_append(hash, config.matrixLutRawB.constData(), static_cast<size_t>(config.matrixLutRawB.size()));
    }
    hash = fnv1a64_append(hash, &config.applyShadowsHighlights, sizeof(config.applyShadowsHighlights));
    hash = fnv1a64_append(hash, &config.shadowsHighlightsCurveIndexMask, sizeof(config.shadowsHighlightsCurveIndexMask));
    hash = fnv1a64_append(hash, config.shadowsHighlightsCurve.constData(), static_cast<size_t>(config.shadowsHighlightsCurve.size()));
    hash = fnv1a64_append(hash, &config.applyLut, sizeof(config.applyLut));
    hash = fnv1a64_append(hash, &config.lut3d, sizeof(config.lut3d));
    hash = fnv1a64_append(hash, &config.lutDimension, sizeof(config.lutDimension));
    hash = fnv1a64_append(hash, &config.lutIntensity, sizeof(config.lutIntensity));
    hash = fnv1a64_append(hash, config.lutDomainMin, sizeof(config.lutDomainMin));
    hash = fnv1a64_append(hash, config.lutDomainMax, sizeof(config.lutDomainMax));
    hash = fnv1a64_append(hash, config.lutCube.constData(), static_cast<size_t>(config.lutCube.size()));
    hash = fnv1a64_append(hash, &config.applyHighlightReconstruction, sizeof(config.applyHighlightReconstruction));
    hash = fnv1a64_append(hash, &config.highlightReconDualIso, sizeof(config.highlightReconDualIso));
    hash = fnv1a64_append(hash, &config.highestGreen, sizeof(config.highestGreen));
    hash = fnv1a64_append(hash, &config.highestGreenDiso, sizeof(config.highestGreenDiso));
    hash = fnv1a64_append(hash, &config.applyGradient, sizeof(config.applyGradient));
    hash = fnv1a64_append(hash, &config.applyGradientContrast, sizeof(config.applyGradientContrast));
    hash = fnv1a64_append(hash, &config.gradientHighestGreen, sizeof(config.gradientHighestGreen));
    hash = fnv1a64_append(hash, &config.gradientHighestGreenDiso, sizeof(config.gradientHighestGreenDiso));
    hash = fnv1a64_append(hash, config.gradientMatrixLutR.constData(), static_cast<size_t>(config.gradientMatrixLutR.size()));
    hash = fnv1a64_append(hash, config.gradientMatrixLutG.constData(), static_cast<size_t>(config.gradientMatrixLutG.size()));
    hash = fnv1a64_append(hash, config.gradientMatrixLutB.constData(), static_cast<size_t>(config.gradientMatrixLutB.size()));
    hash = fnv1a64_append(hash, config.gradientGammaLut.constData(), static_cast<size_t>(config.gradientGammaLut.size()));
    hash = fnv1a64_append(hash, config.gradientContrastCurve.constData(), static_cast<size_t>(config.gradientContrastCurve.size()));
    hash = fnv1a64_append(hash, &config.applyChroma, sizeof(config.applyChroma));
    hash = fnv1a64_append(hash, &config.chromaBlurRadius, sizeof(config.chromaBlurRadius));
    hash = fnv1a64_append(hash, &config.applySharpen, sizeof(config.applySharpen));
    hash = fnv1a64_append(hash, &config.sharpenA, sizeof(config.sharpenA));
    hash = fnv1a64_append(hash, &config.sharpenX, sizeof(config.sharpenX));
    hash = fnv1a64_append(hash, &config.sharpenY, sizeof(config.sharpenY));
    hash = fnv1a64_append(hash, &config.applyMedian, sizeof(config.applyMedian));
    hash = fnv1a64_append(hash, &config.medianWindow, sizeof(config.medianWindow));
    hash = fnv1a64_append(hash, &config.medianStrength, sizeof(config.medianStrength));
    hash = fnv1a64_append(hash, config.inLoopContrastCurve.constData(), static_cast<size_t>(config.inLoopContrastCurve.size()));
    hash = fnv1a64_append(hash, config.hueVsHueCurve.constData(), static_cast<size_t>(config.hueVsHueCurve.size()));
    hash = fnv1a64_append(hash, config.hueVsSaturationCurve.constData(), static_cast<size_t>(config.hueVsSaturationCurve.size()));
    hash = fnv1a64_append(hash, config.hueVsLumaCurve.constData(), static_cast<size_t>(config.hueVsLumaCurve.size()));
    hash = fnv1a64_append(hash, config.lumaVsSaturationCurve.constData(), static_cast<size_t>(config.lumaVsSaturationCurve.size()));
    hash = fnv1a64_append(hash, config.contrastCurveLut.constData(), static_cast<size_t>(config.contrastCurveLut.size()));
    hash = fnv1a64_append(hash, config.gradationLutY.constData(), static_cast<size_t>(config.gradationLutY.size()));
    hash = fnv1a64_append(hash, config.gradationLutR.constData(), static_cast<size_t>(config.gradationLutR.size()));
    hash = fnv1a64_append(hash, config.gradationLutG.constData(), static_cast<size_t>(config.gradationLutG.size()));
    hash = fnv1a64_append(hash, config.gradationLutB.constData(), static_cast<size_t>(config.gradationLutB.size()));
    config.signature = hash;
    config.rawLutSignature = gpuPreviewProcessingRawLutSignature(config);
    computeLutGroupDigests(config);
    return config;
}

uint64_t gpuPreviewProcessingConfigBytes(const GpuPreviewProcessingConfig & config)
{
    uint64_t bytes = 0;
    /* capacity, not size: resize() may take more than it was asked for */
    for ( const QByteArray * table : {
              &config.levelsLut, &config.matrixLutR, &config.matrixLutG, &config.matrixLutB,
              &config.matrixLutRawR, &config.matrixLutRawG, &config.matrixLutRawB, &config.gammaLut,
              &config.vignetteMask, &config.shadowsHighlightsBlur, &config.shadowsHighlightsCurve, &config.lutCube,
              &config.gradientMatrixLutR, &config.gradientMatrixLutG, &config.gradientMatrixLutB,
              &config.gradientGammaLut, &config.gradientContrastCurve, &config.inLoopContrastCurve,
              &config.contrastCurveLut, &config.gradationLutY, &config.gradationLutR, &config.gradationLutG,
              &config.gradationLutB, &config.hueVsHueCurve, &config.hueVsSaturationCurve,
              &config.hueVsLumaCurve, &config.lumaVsSaturationCurve } )
    {
        bytes += static_cast<uint64_t>(table->capacity());
    }
    return bytes;
}

uint64_t gpuPreviewProcessingRawLutSignature(const GpuPreviewProcessingConfig & config)
{
    uint64_t hash = 1469598103934665603ull;
    hash = fnv1a64_append(hash, config.matrixLutRawR.constData(), static_cast<size_t>(config.matrixLutRawR.size()));
    hash = fnv1a64_append(hash, config.matrixLutRawG.constData(), static_cast<size_t>(config.matrixLutRawG.size()));
    hash = fnv1a64_append(hash, config.matrixLutRawB.constData(), static_cast<size_t>(config.matrixLutRawB.size()));
    return hash;
}

bool gpuPreviewProcessingNeedsShadowsHighlightsFrameState(
    const GpuPreviewProcessingConfig & config)
{
    return config.enabled && config.applyShadowsHighlights;
}

bool gpuPreviewProcessingDisplayShaderUsesShadowsHighlightsFrameState(
    const GpuPreviewProcessingConfig & config)
{
    /* CUDA-PLAYBACK-LOOK-PARITY-1: the live display shader now also applies
     * shadows/highlights (gpuPreviewProcessingDisplayFragmentShaderSource's
     * shadowsHighlightsBlurTexture/shadowsHighlightsCurve branch), consuming
     * the same per-frame blur frame-state as the offscreen/subset shader via
     * gpuPreviewProcessingUpdateShadowsHighlightsBlurTexture. This is what
     * gates RenderFrameThread's gpuTexNrDisplayLutOnlyShStateBypass -- true
     * here means the fast S/H frame-state refresh actually runs and its
     * result reaches the presenter instead of being silently skipped. */
    return config.enabled && config.applyShadowsHighlights;
}

bool gpuPreviewProcessingDisplayShadowsHighlightsFrameStateBypassed(
    const GpuPreviewProcessingConfig & config,
    const QString & skipShStateEnvironmentValue)
{
    if ( !gpuPreviewProcessingNeedsShadowsHighlightsFrameState(config) )
    {
        return false;
    }
    /* A null QString is "variable not set" (qEnvironmentVariable's contract);
     * set-but-empty is a non-null empty string and counts as set. */
    if ( skipShStateEnvironmentValue.isNull() )
    {
        /* Default: bypass only when the display shader cannot apply S/H. It now
         * can, so the default is NOT bypassed -- the fix this card lands. */
        return !gpuPreviewProcessingDisplayShaderUsesShadowsHighlightsFrameState(config);
    }
    /* "0" always disables the bypass; any other value is the kill switch that
     * FORCES it even though the shader could apply S/H, so a hardware A/B of
     * the S/H display path (CUDA-LOOK-SH-COST-HARDWARE-MEASURE-1) is possible. */
    return skipShStateEnvironmentValue != QStringLiteral("0");
}

bool gpuPreviewProcessingHasShadowsHighlightsFrameState(
    const GpuPreviewProcessingConfig & config,
    int width,
    int height)
{
    if ( !gpuPreviewProcessingNeedsShadowsHighlightsFrameState(config) )
    {
        return true;
    }
    if ( !config.shadowsHighlightsFrameStateReady
      || config.shadowsHighlightsFrameWidth != width
      || config.shadowsHighlightsFrameHeight != height )
    {
        return false;
    }
    if ( config.shadowsHighlightsBlurQuarter
      && ( width % 4 != 0 || height % 4 != 0 ) )
    {
        return false;
    }
    const size_t pixelCount = config.shadowsHighlightsBlurQuarter
        ? static_cast<size_t>(width / 4) * static_cast<size_t>(height / 4)
        : static_cast<size_t>(width) * static_cast<size_t>(height);
    return config.shadowsHighlightsBlur.size()
            == static_cast<int>(pixelCount * 3u * sizeof(uint16_t))
        && config.shadowsHighlightsCurve.size()
            == static_cast<int>(65536u * sizeof(float));
}

const GpuPreviewProcessingConfig & gpuPreviewProcessingResolveFullResShadowsHighlightsBlur(
    const GpuPreviewProcessingConfig & config,
    int width,
    int height,
    GpuPreviewProcessingConfig * expanded)
{
    if ( !config.shadowsHighlightsBlurQuarter || !expanded )
    {
        return config;
    }
    *expanded = config;
    expanded->shadowsHighlightsBlurQuarter = false;
    if ( !gpuPreviewProcessingHasShadowsHighlightsFrameState(config, width, height) )
    {
        expanded->shadowsHighlightsFrameStateReady = false;
        expanded->shadowsHighlightsBlur.clear();
        return *expanded;
    }
    const int requiredBytes = static_cast<int>(static_cast<size_t>(width) * height * 3u * sizeof(uint16_t));
    // Reuse a thread-exit-safe cache across frames (avoids ~24.6 MB OS VirtualAlloc/VirtualFree churn per frame)
    // and skip re-expansion when the quarter-res blur bytes & dimensions are unchanged.
    struct ShBlurExpandTlsCache
    {
        QByteArray fullBuffer;
        QByteArray quarterBytes;
        int width = 0;
        int height = 0;
    };
    ShBlurExpandTlsCache & cache = mlvThreadExitCache<ShBlurExpandTlsCache>();
    const bool quarterMatchesCache =
        cache.width == width
        && cache.height == height
        && cache.fullBuffer.size() == requiredBytes
        && cache.quarterBytes == config.shadowsHighlightsBlur;
    if ( quarterMatchesCache )
    {
        expanded->shadowsHighlightsBlur = cache.fullBuffer;
        return *expanded;
    }
    if ( cache.fullBuffer.size() != requiredBytes || !cache.fullBuffer.isDetached() )
    {
        cache.fullBuffer = QByteArray(requiredBytes, Qt::Uninitialized);
    }
    if ( !processingExpandShadowsHighlightsQuarterBlur(
             reinterpret_cast<const uint16_t *>(config.shadowsHighlightsBlur.constData()),
             width / 4, height / 4,
             reinterpret_cast<uint16_t *>(cache.fullBuffer.data()),
             width, height, gpuPreviewProcessingTier1Enabled() ? omp_get_max_threads() : 1) )
    {
        cache.width = 0;
        cache.height = 0;
        expanded->shadowsHighlightsFrameStateReady = false;
        expanded->shadowsHighlightsBlur.clear();
        return *expanded;
    }
    cache.width = width;
    cache.height = height;
    cache.quarterBytes = config.shadowsHighlightsBlur;
    expanded->shadowsHighlightsBlur = cache.fullBuffer;
    return *expanded;
}

void gpuPreviewProcessingApplyCpuRoute(GpuPreviewProcessingConfig * config,
                                       const processingObject_t * processing,
                                       bool direct8Route)
{
    if ( !config ) return;
    config->preCameraClamp =
        processingCpuRoutePreCameraClamps(processing, direct8Route ? 1 : 0) != 0;
}

namespace
{
/* Wave F4a: cache the immutable QByteArray snapshot of processing->shadows_highlights
 * blur per thread, keyed by the monotonic blur_generation bumped whenever the engine
 * recomputes the blur. On CPU OutputDebayered16 playback where the blur is unchanged
 * between frames, this avoids allocating and copying 24.6 MB on every frame while
 * staying 100% copy-on-write isolated from later engine mutations or clip frees.
 *
 * Serialization contract: callers of gpuPreviewProcessingAttachFrameState() MUST
 * serialize against blur recomputation on the same processingObject_t (in production
 * both blur recomputation and attach run sequentially on RenderFrameThread). */
struct ShBlurAttachCache
{
    const processingObject_t * processing = nullptr;
    const uint16_t * dataPtr = nullptr;
    int byteCount = 0;
    bool quarter = false;
    uint64_t generation = 0;
    QByteArray bytes;
};

QByteArray attachCachedShBlurBytes(const processingObject_t * processing,
                                   const uint16_t * dataPtr,
                                   int byteCount,
                                   bool quarter)
{
    const uint64_t gen = processingGetShadowsHighlightsBlurGeneration(processing);
    ShBlurAttachCache & cache = mlvThreadExitCache<ShBlurAttachCache>();
    if ( gen != 0
      && cache.generation == gen
      && cache.processing == processing
      && cache.dataPtr == dataPtr
      && cache.byteCount == byteCount
      && cache.quarter == quarter
      && cache.bytes.size() == byteCount )
    {
        return cache.bytes;
    }
    QByteArray copy(reinterpret_cast<const char *>(dataPtr), byteCount);
    if ( gen != 0 )
    {
        cache.processing = processing;
        cache.dataPtr = dataPtr;
        cache.byteCount = byteCount;
        cache.quarter = quarter;
        cache.generation = gen;
        cache.bytes = copy;
    }
    return copy;
}
} // namespace

bool gpuPreviewProcessingAttachFrameState(GpuPreviewProcessingConfig * config,
                                          const processingObject_t * processing,
                                          int width,
                                          int height,
                                          QString * reason)
{
    auto fail = [&](const QString & why) -> bool
    {
        if ( config )
        {
            config->shadowsHighlightsFrameStateReady = false;
            config->shadowsHighlightsFrameWidth = 0;
            config->shadowsHighlightsFrameHeight = 0;
            config->shadowsHighlightsBlurQuarter = false;
            config->shadowsHighlightsBlur.clear();
        }
        if ( reason ) *reason = why;
        return false;
    };

    if ( !config )
    {
        return fail(QStringLiteral("preview-processing config missing"));
    }
    if ( !gpuPreviewProcessingNeedsShadowsHighlightsFrameState(*config) )
    {
        if ( reason ) reason->clear();
        return true;
    }
    if ( width <= 0 || height <= 0 )
    {
        return fail(QStringLiteral("shadows/highlights frame dimensions invalid"));
    }

    const uint16_t * quarterData = nullptr;
    int quarterWidth = 0;
    int quarterHeight = 0;
    int quarterFrameWidth = 0;
    int quarterFrameHeight = 0;
    if ( processingGetShadowsHighlightsQuarterBlurData(processing,
                                                       &quarterData,
                                                       &quarterWidth,
                                                       &quarterHeight,
                                                       &quarterFrameWidth,
                                                       &quarterFrameHeight)
      && quarterData )
    {
        /* The quarter refresh is the engine's latest blur computation, so any
         * full-res blur it holds is older: never fall back to it. */
        if ( quarterFrameWidth != width || quarterFrameHeight != height )
        {
            return fail(QStringLiteral(
                "quarter-res shadows/highlights frame state dimensions do not match render frame"));
        }
        int quarterCurveIndexMask = 0;
        (void)processingGetShadowsHighlightsBlurData(processing, nullptr, nullptr, nullptr,
                                                     &quarterCurveIndexMask);
        config->shadowsHighlightsCurveIndexMask = quarterCurveIndexMask != 0;
        config->shadowsHighlightsFrameWidth = width;
        config->shadowsHighlightsFrameHeight = height;
        config->shadowsHighlightsBlurQuarter = true;
        config->shadowsHighlightsBlur = attachCachedShBlurBytes(
            processing,
            quarterData,
            static_cast<int>(static_cast<size_t>(quarterWidth) * quarterHeight
                             * 3u * sizeof(uint16_t)),
            true);
        config->shadowsHighlightsFrameStateReady = true;
        if ( reason ) reason->clear();
        return true;
    }

    const uint16_t * blurData = nullptr;
    int blurWidth = 0;
    int blurHeight = 0;
    int curveIndexMask = 0;
    if ( !processingGetShadowsHighlightsBlurData(processing,
                                                 &blurData,
                                                 &blurWidth,
                                                 &blurHeight,
                                                 &curveIndexMask)
      || !blurData )
    {
        return fail(QStringLiteral("shadows/highlights blur frame unavailable"));
    }
    if ( blurWidth != width || blurHeight != height )
    {
        return fail(QStringLiteral(
            "shadows/highlights blur frame dimensions do not match render frame"));
    }

    const size_t pixelCount =
        static_cast<size_t>(width) * static_cast<size_t>(height);
    const size_t byteCount = pixelCount * 3u * sizeof(uint16_t);
    if ( byteCount > static_cast<size_t>(std::numeric_limits<int>::max()) )
    {
        return fail(QStringLiteral("shadows/highlights blur frame is too large"));
    }

    config->shadowsHighlightsCurveIndexMask = curveIndexMask != 0;
    config->shadowsHighlightsFrameWidth = width;
    config->shadowsHighlightsFrameHeight = height;
    config->shadowsHighlightsBlurQuarter = false;
    config->shadowsHighlightsBlur = attachCachedShBlurBytes(
        processing,
        blurData,
        static_cast<int>(byteCount),
        false);
    config->shadowsHighlightsFrameStateReady = true;
    if ( reason ) reason->clear();
    return true;
}

GpuPreviewProcessingBackendAvailability gpuPreviewProcessingProbeGpuBackend(void)
{
    GpuPreviewProcessingBackendAvailability availability;
    QOffscreenSurface surface;
    QOpenGLContext context;
    QOpenGLFunctions * glFunctions = nullptr;
    if ( !makePreviewProcessingContextCurrent(&surface,
                                              &context,
                                              &glFunctions,
                                              &availability.reason,
                                              &availability.rendererDescription) )
    {
        return availability;
    }

    QOpenGLShaderProgram program;
    QString shaderReason;
    const bool shaderReady = buildSubsetProgram(&program, &shaderReason);
    context.doneCurrent();
    if ( !shaderReady )
    {
        availability.reason = shaderReason;
        return availability;
    }

    availability.available = true;
    availability.reason.clear();
    return availability;
}

uint32_t gpuPreviewProcessingCpuStageMask(const GpuPreviewProcessingConfig & config)
{
    if ( !config.enabled )
    {
        return 0u;
    }
    uint32_t mask = 0u;
    if ( config.applyVignette ) mask |= GpuPreviewCpuStageVignette;
    if ( config.applyShadowsHighlights ) mask |= GpuPreviewCpuStageShadowsHighlights;
    if ( config.applyShadowsHighlights && config.shadowsHighlightsBlurQuarter )
        mask |= GpuPreviewCpuStageShadowsHighlightsQuarter;
    if ( config.applyGradient ) mask |= GpuPreviewCpuStageGradient;
    if ( config.applyLut ) mask |= GpuPreviewCpuStageLut;
    if ( config.applyHighlightReconstruction ) mask |= GpuPreviewCpuStageHighlightRecon;
    if ( config.applyChroma ) mask |= GpuPreviewCpuStageChroma;
    if ( config.applySharpen ) mask |= GpuPreviewCpuStageSharpen;
    if ( config.applyMedian ) mask |= GpuPreviewCpuStageMedian;
    return mask;
}

bool gpuPreviewProcessingCpuHasSpatialPostPass(const GpuPreviewProcessingConfig & config)
{
    return config.enabled
        && ( config.applyChroma || config.applySharpen || config.applyMedian );
}

const char * gpuPreviewProcessingTier1SwitchName(void)
{
    return "MLVAPP_PLAYBACK_PREP_TIER1";
}

bool gpuPreviewProcessingTier1Enabled(void)
{
    /* Wave F4a: default ON unless explicitly disabled ("0", "off", "false", "no"). */
    const QByteArray raw = qgetenv( gpuPreviewProcessingTier1SwitchName() ).trimmed();
    if ( raw.isEmpty() ) return true;
    return raw != "0"
        && raw.compare("false", Qt::CaseInsensitive) != 0
        && raw.compare("off", Qt::CaseInsensitive) != 0
        && raw.compare("no", Qt::CaseInsensitive) != 0;
}

static double cpuReferenceSpanMs(const QElapsedTimer & clock, qint64 startNs)
{
    return static_cast<double>(clock.nsecsElapsed() - startNs) / 1000000.0;
}

const char * gpuPreviewProcessingPointwiseFastKillSwitchName(void)
{
    return "MLVAPP_DISABLE_PREP_POINTWISE_FAST";
}

const char * gpuPreviewProcessingPointwiseFastRefusal(const GpuPreviewProcessingConfig & config)
{
    if ( mlvappEnvFlagEnabled(gpuPreviewProcessingPointwiseFastKillSwitchName()) ) return "kill_switch";
    if ( !config.enabled ) return "config_disabled";
    if ( config.applyVignette ) return "vignette";
    if ( config.applyGradient || config.applyGradientContrast ) return "gradient";
    /* AgX is admitted (CPU-LOOKASSIST-AGX-FASTPATH-1): both matrices are per
     * pixel, and pointwiseFastPixel runs the reference's blocks verbatim. The
     * gradient layer's own AgX copy stays in the reference loop with gradient. */
    if ( config.applyHueVs ) return "hue_vs";
    if ( config.applyLut ) return "lut";
    if ( config.gammaLut.size() < static_cast<int>(65536u * sizeof(uint16_t)) ) return "gamma_lut_missing";
    /* The toning cast (uint16_t)(value * gain) is only defined while the product
     * stays in [0, 65535]; the composite table must not depend on how an
     * out-of-range conversion happens to compile. processingSetToning keeps
     * every gain in [0, 1]. */
    if ( config.applyToning )
    {
        for (int channel = 0; channel < 3; ++channel)
        {
            const float gain = config.toningGain[channel];
            if ( !(gain >= 0.0f && gain <= 1.0f) ) return "toning_gain_range";
        }
    }
    return "";
}

namespace
{

/* Wave F4a r2: own independent byte copies inside PointwiseFastTablesKey and
 * compare contents via memcmp (never pointer identity). That guarantees cache
 * invalidation even if a caller constructs a QByteArray via fromRawData() or
 * mutates bytes through a pre-retained writable pointer. */
bool bytesEqualExact(const std::vector<uint8_t> & cached, const QByteArray & incoming)
{
    const size_t size = static_cast<size_t>(std::max<qsizetype>(0, incoming.size()));
    if ( cached.size() != size ) return false;
    if ( size == 0 ) return true;
    return std::memcmp(cached.data(), incoming.constData(), size) == 0;
}

void copyBytesOwned(std::vector<uint8_t> & dst, const QByteArray & src)
{
    const size_t size = static_cast<size_t>(std::max<qsizetype>(0, src.size()));
    dst.resize(size);
    if ( size > 0 ) std::memcpy(dst.data(), src.constData(), size);
}

struct PointwiseFastTablesKey
{
    bool valid = false;
    bool rawComplete = false;
    bool hasTail = false;
    bool applyToning = false;
    bool applyCreativeCurves = false;
    float toningGain[3] = { 0.0f, 0.0f, 0.0f };
    std::vector<uint8_t> levelsLut;
    std::vector<uint8_t> matrixLutRawR;
    std::vector<uint8_t> matrixLutRawG;
    std::vector<uint8_t> matrixLutRawB;
    std::vector<uint8_t> matrixLutR;
    std::vector<uint8_t> matrixLutG;
    std::vector<uint8_t> matrixLutB;
    std::vector<uint8_t> contrastCurveLut;
    std::vector<uint8_t> gradationLutY;
    std::vector<uint8_t> gradationLutR;
    std::vector<uint8_t> gradationLutG;
    std::vector<uint8_t> gradationLutB;

    bool matches(const GpuPreviewProcessingConfig & config, bool rawComp, bool tailNeeded) const
    {
        if ( !valid || rawComplete != rawComp || hasTail != tailNeeded ) return false;
        if ( !bytesEqualExact(levelsLut, config.levelsLut) ) return false;
        if ( !bytesEqualExact(matrixLutRawR, config.matrixLutRawR)
          || !bytesEqualExact(matrixLutRawG, config.matrixLutRawG)
          || !bytesEqualExact(matrixLutRawB, config.matrixLutRawB) ) return false;
        if ( !rawComp )
        {
            if ( !bytesEqualExact(matrixLutR, config.matrixLutR)
              || !bytesEqualExact(matrixLutG, config.matrixLutG)
              || !bytesEqualExact(matrixLutB, config.matrixLutB) ) return false;
        }
        if ( tailNeeded )
        {
            if ( applyToning != config.applyToning
              || applyCreativeCurves != config.applyCreativeCurves ) return false;
            if ( applyToning && std::memcmp(toningGain, config.toningGain, sizeof(toningGain)) != 0 ) return false;
            if ( applyCreativeCurves )
            {
                if ( !bytesEqualExact(contrastCurveLut, config.contrastCurveLut)
                  || !bytesEqualExact(gradationLutY, config.gradationLutY)
                  || !bytesEqualExact(gradationLutR, config.gradationLutR)
                  || !bytesEqualExact(gradationLutG, config.gradationLutG)
                  || !bytesEqualExact(gradationLutB, config.gradationLutB) ) return false;
            }
        }
        return true;
    }

    void store(const GpuPreviewProcessingConfig & config, bool rawComp, bool tailNeeded)
    {
        valid = true;
        rawComplete = rawComp;
        hasTail = tailNeeded;
        applyToning = config.applyToning;
        applyCreativeCurves = config.applyCreativeCurves;
        std::memcpy(toningGain, config.toningGain, sizeof(toningGain));
        copyBytesOwned(levelsLut, config.levelsLut);
        copyBytesOwned(matrixLutRawR, config.matrixLutRawR);
        copyBytesOwned(matrixLutRawG, config.matrixLutRawG);
        copyBytesOwned(matrixLutRawB, config.matrixLutRawB);
        if ( !rawComp )
        {
            copyBytesOwned(matrixLutR, config.matrixLutR);
            copyBytesOwned(matrixLutG, config.matrixLutG);
            copyBytesOwned(matrixLutB, config.matrixLutB);
        }
        else
        {
            matrixLutR.clear();
            matrixLutG.clear();
            matrixLutB.clear();
        }
        if ( tailNeeded && config.applyCreativeCurves )
        {
            copyBytesOwned(contrastCurveLut, config.contrastCurveLut);
            copyBytesOwned(gradationLutY, config.gradationLutY);
            copyBytesOwned(gradationLutR, config.gradationLutR);
            copyBytesOwned(gradationLutG, config.gradationLutG);
            copyBytesOwned(gradationLutB, config.gradationLutB);
        }
        else
        {
            contrastCurveLut.clear();
            gradationLutY.clear();
            gradationLutR.clear();
            gradationLutG.clear();
            gradationLutB.clear();
        }
    }
};

/* CPU-LOOKASSIST-PLAYBACK-COST-1 / Wave F4a: the per-thread cached tables of
 * the fast path. Each entry is computed by the same helper calls the reference
 * pixel makes (sampleLut, levelIndexFromNormalized, matrixRawValue), and the
 * built tables are reused across frames while `key` byte-matches owned snapshots
 * of the input LUTs (immune to fromRawData / retained writable pointers). */
struct PointwiseFastTables
{
    std::vector<int32_t> diagonal;   /* 3 x 65536: input sample -> unclamped diagonal-matrix value */
    std::vector<int32_t> matrix;     /* 3 x 65536: level -> matrixRawValue, only without the raw LUTs */
    std::vector<uint16_t> tail;      /* 3 x 65536: gamma-space value -> toning + creative curves */
    PointwiseFastTablesKey key;
};

/* Everything the admitted stages read, as raw pointers and plain values. */
struct PointwiseFastView
{
    const int32_t * diagonal[3];
    const int32_t * matrixRaw[3];
    const uint16_t * blur;          /* null: the S/H factor is 1 */
    int blurPixels;
    const float * shCurve;          /* null: factor 1 */
    const float * contrastCurve;    /* null: factor 1 */
    const uint16_t * gamma;
    const uint16_t * tail[3];       /* null: no toning and no creative curves */
    bool shadowsHighlights;
    bool shIndexMask;
    bool inLoopContrast;
    bool highlightRecon;
    bool highlightReconDualIso;
    bool cameraMatrix;
    bool gamutCompression;
    bool vibrance;
    bool saturation;
    bool agx;
    int highestGreen;
    int highestGreenDiso;
    float vibranceValue;
    float saturationValue;
    float properWbMatrix[9];
    float rgbToY[3];
    float agxForward[9];
    float agxInverse[9];
};

/* Writable table pointers for the fill pass (never the per-thread cache itself:
 * the fill runs on every thread of the team). */
struct PointwiseFastFill
{
    int32_t * diagonal;
    int32_t * matrix;     /* null: the raw LUTs are used directly */
    uint16_t * tail;      /* null: no tail table */
};

/* Returns true when the tables must be rebuilt (cache miss). */
bool pointwiseFastPrepare(const GpuPreviewProcessingConfig & config,
                          PointwiseFastTables & tables,
                          PointwiseFastView * view,
                          PointwiseFastFill * fill,
                          bool * rawCompleteOut,
                          bool * tailNeededOut)
{
    const QByteArray * raw[3] = { &config.matrixLutRawR, &config.matrixLutRawG, &config.matrixLutRawB };
    bool rawComplete = true;
    for (int channel = 0; channel < 3; ++channel)
    {
        if ( raw[channel]->size() < kMatrixLutBytes ) rawComplete = false;
    }
    const bool tail = config.applyToning || config.applyCreativeCurves;
    *rawCompleteOut = rawComplete;
    *tailNeededOut = tail;

    const bool cacheHit =
        tables.key.matches(config, rawComplete, tail)
        && tables.diagonal.size() == 3u * 65536u
        && (rawComplete || tables.matrix.size() == 3u * 65536u)
        && (!tail || tables.tail.size() == 3u * 65536u);

    if ( !cacheHit )
    {
        tables.key.valid = false;
        tables.diagonal.resize(3u * 65536u);
        if ( !rawComplete ) tables.matrix.resize(3u * 65536u);
        if ( tail ) tables.tail.resize(3u * 65536u);
    }

    fill->diagonal = tables.diagonal.data();
    if ( rawComplete )
    {
        fill->matrix = nullptr;
        for (int channel = 0; channel < 3; ++channel)
            view->matrixRaw[channel] = reinterpret_cast<const int32_t *>(raw[channel]->constData());
    }
    else
    {
        fill->matrix = tables.matrix.data();
        for (int channel = 0; channel < 3; ++channel)
            view->matrixRaw[channel] = fill->matrix + static_cast<size_t>(channel) * 65536u;
    }
    fill->tail = tail ? tables.tail.data() : nullptr;
    for (int channel = 0; channel < 3; ++channel)
    {
        view->diagonal[channel] = fill->diagonal + static_cast<size_t>(channel) * 65536u;
        view->tail[channel] = tail ? fill->tail + static_cast<size_t>(channel) * 65536u : nullptr;
    }

    view->shadowsHighlights = config.applyShadowsHighlights;
    view->shIndexMask = config.shadowsHighlightsCurveIndexMask;
    view->blur = nullptr;
    view->blurPixels = 0;
    if ( config.applyShadowsHighlights && config.shadowsHighlightsFrameStateReady )
    {
        /* sampleShadowsHighlightsFactor's size test, per pixel: pixelIndex <
         * size / 6. */
        view->blurPixels = config.shadowsHighlightsBlur.size() / static_cast<int>(3u * sizeof(uint16_t));
        if ( view->blurPixels > 0 )
            view->blur = reinterpret_cast<const uint16_t *>(config.shadowsHighlightsBlur.constData());
    }
    view->shCurve = config.shadowsHighlightsCurve.size() >= static_cast<int>(kInLoopContrastSamples * sizeof(float))
        ? reinterpret_cast<const float *>(config.shadowsHighlightsCurve.constData()) : nullptr;
    view->inLoopContrast = config.applyInLoopContrast;
    view->contrastCurve = config.inLoopContrastCurve.size() >= static_cast<int>(kInLoopContrastSamples * sizeof(float))
        ? reinterpret_cast<const float *>(config.inLoopContrastCurve.constData()) : nullptr;
    view->gamma = lutValues(config.gammaLut);
    view->highlightRecon = config.applyHighlightReconstruction;
    view->highlightReconDualIso = config.highlightReconDualIso;
    view->highestGreen = config.highestGreen;
    view->highestGreenDiso = config.highestGreenDiso;
    view->cameraMatrix = config.useCameraMatrix;
    view->gamutCompression = config.applyGamutCompression;
    view->vibrance = config.applyVibrance;
    view->vibranceValue = config.vibrance;
    view->saturation = config.applySaturation;
    view->saturationValue = config.saturation;
    std::memcpy(view->properWbMatrix, config.properWbMatrix, sizeof(view->properWbMatrix));
    std::memcpy(view->rgbToY, config.rgbToY, sizeof(view->rgbToY));
    view->agx = config.applyAgx;
    std::memcpy(view->agxForward, config.agxForward, sizeof(view->agxForward));
    std::memcpy(view->agxInverse, config.agxInverse, sizeof(view->agxInverse));
    return !cacheHit;
}

/* Entry `index` of every table, from the same calls applyPreviewProcessingPixel makes. */
inline void pointwiseFastFillEntry(const GpuPreviewProcessingConfig & config,
                                   const PointwiseFastFill & fill,
                                   int index)
{
    const float color = sampleLut(config.levelsLut, index / 65535.0f) / 65535.0f;
    const int level = levelIndexFromNormalized(color);
    for (int channel = 0; channel < 3; ++channel)
    {
        const size_t slot = static_cast<size_t>(channel) * 65536u + static_cast<size_t>(index);
        fill.diagonal[slot] = matrixRawValue(config, channel, level);
        if ( fill.matrix ) fill.matrix[slot] = matrixRawValue(config, channel, index);
        if ( fill.tail )
        {
            uint16_t value = static_cast<uint16_t>(index);
            if ( config.applyToning )
            {
                value = static_cast<uint16_t>(static_cast<float>(value) * config.toningGain[channel]);
            }
            if ( config.applyCreativeCurves )
            {
                value = sampleLut(config.contrastCurveLut, value / 65535.0f);
                value = sampleLut(config.gradationLutY, value / 65535.0f);
                const QByteArray & perChannelGradation =
                    (channel == 0) ? config.gradationLutR
                  : (channel == 1) ? config.gradationLutG
                                   : config.gradationLutB;
                value = sampleLut(perChannelGradation, value / 65535.0f);
            }
            fill.tail[slot] = value;
        }
    }
}

/* applyPreviewProcessingPixel for the admitted stages, reading the view. Every
 * arithmetic step is the reference's, in the reference's order; only the table
 * lookups changed form. kLookAssist fixes the M16-1243 Look Assist stage set
 * (S/H, in-loop contrast, camera matrix + gamut, vibrance; no highlight
 * reconstruction, no saturation) at compile time. */
template <bool kLookAssist>
inline void pointwiseFastPixel(const PointwiseFastView & v,
                               const uint16_t * inputPixel,
                               uint16_t * outputPixel,
                               int pixelIndex)
{
    const bool shadowsHighlights = kLookAssist || v.shadowsHighlights;
    const bool inLoopContrast = kLookAssist || v.inLoopContrast;
    const bool highlightRecon = !kLookAssist && v.highlightRecon;
    const bool cameraMatrix = kLookAssist || v.cameraMatrix;
    const bool gamutCompression = kLookAssist || v.gamutCompression;
    const bool vibrance = kLookAssist || v.vibrance;
    const bool saturation = !kLookAssist && v.saturation;

    const int32_t diagonal[3] = { v.diagonal[0][inputPixel[0]],
                                  v.diagonal[1][inputPixel[1]],
                                  v.diagonal[2][inputPixel[2]] };
    double expoCorrection = 1.0;
    if ( shadowsHighlights )
    {
        float factor = 1.0f;
        if ( v.blur && pixelIndex < v.blurPixels )
        {
            const uint16_t * blur = v.blur + static_cast<size_t>(pixelIndex) * 3u;
            int bval = 0;
            if ( v.shIndexMask )
            {
                bval = blur[0];
            }
            else
            {
                const int32_t blurR = v.matrixRaw[0][blur[0]];
                const int32_t blurG = v.matrixRaw[1][blur[1]];
                const int32_t blurB = v.matrixRaw[2][blur[2]];
                bval = ((blurR << 2) + (blurG * 11) + blurB) >> 4;
            }
            if ( v.shCurve )
                factor = v.shCurve[std::max(0, std::min(kInLoopContrastSamples - 1, bval))];
        }
        expoCorrection *= factor;
    }
    if ( inLoopContrast )
    {
        const int cval = ((diagonal[0] << 2) + (diagonal[1] * 11) + diagonal[2]) >> 4;
        const float factor = v.contrastCurve
            ? v.contrastCurve[std::max(0, std::min(kInLoopContrastSamples - 1, cval))] : 1.0f;
        expoCorrection *= factor;
    }

    float matrixApplied[3];
    for (int channel = 0; channel < 3; ++channel)
    {
        const float scaled = static_cast<float>(
            static_cast<double>(static_cast<float>(diagonal[channel])) * expoCorrection);
        /* clamp16 returns a value in [0, 65535] (NaN included: it yields
         * 65535), where the int cast's truncation IS std::floor. Dividing
         * directly eliminates the 256 KB code[] LUT while staying bit-exact. */
        matrixApplied[channel] = static_cast<float>(static_cast<int>(clamp16(scaled))) / 65535.0f;
    }

    if ( highlightRecon )
    {
        const float reconMatrixGreen =
            std::max(0, std::min(diagonal[1], 65535)) / 65535.0f;
        const float p0 = std::floor(clamp16(matrixApplied[0] * 65535.0f + 0.5f));
        const float p1 = std::floor(clamp16(matrixApplied[1] * 65535.0f + 0.5f));
        const float p2 = std::floor(clamp16(matrixApplied[2] * 65535.0f + 0.5f));
        const float tmp1 = std::floor(clamp16(reconMatrixGreen * 65535.0f + 0.5f));
        bool replace = false;
        if ( v.highlightReconDualIso )
        {
            const float lo = clamp16(static_cast<float>(v.highestGreenDiso) - 5000.0f);
            const float hi = clamp16(static_cast<float>(v.highestGreenDiso) + 5000.0f);
            if ( tmp1 >= lo && tmp1 <= hi && p1 < 1.1f * p0 && p1 < p2 )
            {
                replace = true;
            }
        }
        else if ( tmp1 == static_cast<float>(v.highestGreen) )
        {
            replace = true;
        }
        if ( replace )
        {
            matrixApplied[1] = std::floor((p0 + p2) / 2.0f) / 65535.0f;
        }
    }

    if ( cameraMatrix )
    {
        const float * wb = v.properWbMatrix;
        float wbApplied[3];
        wbApplied[0] = wb[0] * matrixApplied[0] + wb[1] * matrixApplied[1] + wb[2] * matrixApplied[2];
        wbApplied[1] = wb[3] * matrixApplied[0] + wb[4] * matrixApplied[1] + wb[5] * matrixApplied[2];
        wbApplied[2] = wb[6] * matrixApplied[0] + wb[7] * matrixApplied[1] + wb[8] * matrixApplied[2];
        if ( gamutCompression )
        {
            applyPreviewGamutCompression(wbApplied, v.rgbToY);
        }
        std::memcpy(matrixApplied, wbApplied, sizeof(matrixApplied));
    }

    if ( v.agx )
    {
        /* AgX forward, the reference's block verbatim (double accumulation in
         * the same term order, float coeffs, clamp+truncate, renormalize). */
        double av[3];
        for (int channel = 0; channel < 3; ++channel)
        {
            av[channel] = static_cast<double>(matrixApplied[channel]) * 65535.0;
            if ( av[channel] < 0.0 ) av[channel] = 0.0;
        }
        const double a[3] = {
            av[0] * v.agxForward[0] + av[1] * v.agxForward[1] + av[2] * v.agxForward[2],
            av[0] * v.agxForward[3] + av[1] * v.agxForward[4] + av[2] * v.agxForward[5],
            av[0] * v.agxForward[6] + av[1] * v.agxForward[7] + av[2] * v.agxForward[8] };
        for (int channel = 0; channel < 3; ++channel)
        {
            const double clamped = a[channel] < 0.0 ? 0.0 : (a[channel] > 65535.0 ? 65535.0 : a[channel]);
            matrixApplied[channel] = static_cast<float>(static_cast<uint16_t>(clamped)) / 65535.0f;
        }
    }

    uint16_t gammaOut[3];
    for (int channel = 0; channel < 3; ++channel)
    {
        const float gammaInput = clamp01(matrixApplied[channel]);
        gammaOut[channel] = v.gamma[std::max(0, std::min(65535,
            static_cast<int>(gammaInput * 65535.0f + 0.5f)))];
    }

    if ( vibrance )
    {
        const int32_t Y1 = ((static_cast<int32_t>(gammaOut[0]) << 2)
                          + (static_cast<int32_t>(gammaOut[1]) * 11)
                          + static_cast<int32_t>(gammaOut[2])) >> 4;
        int32_t pix0[3];
        for (int channel = 0; channel < 3; ++channel)
        {
            /* The int cast truncates toward zero like std::trunc; the product
             * is within +-65535 * vibrance, well inside int32. */
            pix0[channel] = static_cast<int32_t>(
                (static_cast<float>(gammaOut[channel]) - static_cast<float>(Y1)) * v.vibranceValue) + Y1;
        }
        if ( v.vibranceValue > 1.0f )
        {
            const int biggest = std::max(std::max(int(gammaOut[0]), int(gammaOut[1])), int(gammaOut[2]));
            const int smallest = std::min(std::min(int(gammaOut[0]), int(gammaOut[1])), int(gammaOut[2]));
            float sat = (biggest > 0)
                ? (static_cast<float>(biggest) - static_cast<float>(smallest)) / static_cast<float>(biggest)
                : 0.0f;
            sat = 2.0f * sat / (sat * sat + 1.0f);
            if ( sat > 1.0f ) sat = 1.0f;
            for (int channel = 0; channel < 3; ++channel)
            {
                const float blended = static_cast<float>(gammaOut[channel]) * sat
                                    + static_cast<float>(pix0[channel]) * (1.0f - sat);
                const int32_t b = static_cast<int32_t>(blended);
                gammaOut[channel] = static_cast<uint16_t>(b < 0 ? 0 : (b > 65535 ? 65535 : b));
            }
        }
        else
        {
            for (int channel = 0; channel < 3; ++channel)
            {
                gammaOut[channel] = static_cast<uint16_t>(
                    pix0[channel] < 0 ? 0 : (pix0[channel] > 65535 ? 65535 : pix0[channel]));
            }
        }
    }

    if ( saturation )
    {
        const int32_t Y1 = ((static_cast<int32_t>(gammaOut[0]) << 2)
                          + (static_cast<int32_t>(gammaOut[1]) * 11)
                          + static_cast<int32_t>(gammaOut[2])) >> 4;
        for (int channel = 0; channel < 3; ++channel)
        {
            const int32_t saturated = static_cast<int32_t>(
                (static_cast<float>(gammaOut[channel]) - static_cast<float>(Y1)) * v.saturationValue) + Y1;
            gammaOut[channel] = static_cast<uint16_t>(
                saturated < 0 ? 0 : (saturated > 65535 ? 65535 : saturated));
        }
    }

    for (int channel = 0; channel < 3; ++channel)
    {
        outputPixel[channel] = v.tail[channel] ? v.tail[channel][gammaOut[channel]] : gammaOut[channel];
    }

    if ( v.agx )
    {
        /* AgX inverse on the tail's uint16 output, the reference's block verbatim. */
        const double f0 = static_cast<double>(outputPixel[0]);
        const double f1 = static_cast<double>(outputPixel[1]);
        const double f2 = static_cast<double>(outputPixel[2]);
        const double iv[3] = {
            f0 * v.agxInverse[0] + f1 * v.agxInverse[1] + f2 * v.agxInverse[2],
            f0 * v.agxInverse[3] + f1 * v.agxInverse[4] + f2 * v.agxInverse[5],
            f0 * v.agxInverse[6] + f1 * v.agxInverse[7] + f2 * v.agxInverse[8] };
        for (int channel = 0; channel < 3; ++channel)
        {
            const double clamped = iv[channel] < 0.0 ? 0.0 : (iv[channel] > 65535.0 ? 65535.0 : iv[channel]);
            outputPixel[channel] = static_cast<uint16_t>(clamped);
        }
    }
}

bool pointwiseFastAvx2Enabled()
{
#if MLVAPP_HAVE_POINTWISE_AVX2
    if ( mlvappEnvFlagEnabled("MLVAPP_DISABLE_AVX2") ) return false;
    static const bool supported = __builtin_cpu_supports("avx2") != 0;
    return supported;
#else
    return false;
#endif
}

#if MLVAPP_HAVE_POINTWISE_AVX2
static inline __attribute__((always_inline, target("avx2")))
__m256 avx2ScaleAndNorm(__m256i vd, __m256d expoLo, __m256d expoHi, __m256 vZero, __m256 v65535)
{
    const __m256 vdf = _mm256_cvtepi32_ps(vd);
    const __m256d dLo = _mm256_mul_pd(_mm256_cvtps_pd(_mm256_castps256_ps128(vdf)), expoLo);
    const __m256d dHi = _mm256_mul_pd(_mm256_cvtps_pd(_mm256_extractf128_ps(vdf, 1)), expoHi);
    const __m256 scaled = _mm256_insertf128_ps(
        _mm256_castps128_ps256(_mm256_cvtpd_ps(dLo)), _mm256_cvtpd_ps(dHi), 1);
    const __m256 clamped = _mm256_max_ps(vZero, _mm256_min_ps(scaled, v65535));
    return _mm256_div_ps(_mm256_cvtepi32_ps(_mm256_cvttps_epi32(clamped)), v65535);
}

static inline __attribute__((always_inline, target("avx2")))
__m256 avx2GamutRef(__m256 w, __m256 y, __m256 yNe0, __m256 vOne, __m256 vHalf,
                    __m256 v07, __m256 v03, __m256 vSign, bool isRed)
{
    const __m256 ratio = _mm256_and_ps(yNe0, _mm256_div_ps(_mm256_sub_ps(y, w), y));
    __m256 tm;
    if ( isRed )
    {
        const __m256 lt = _mm256_cmp_ps(ratio, vHalf, _CMP_LT_OQ);
        const __m256 scaled = _mm256_div_ps(_mm256_sub_ps(ratio, vHalf), vHalf);
        const __m256 mapped = _mm256_div_ps(scaled, _mm256_add_ps(vOne, scaled));
        const __m256 hi = _mm256_add_ps(_mm256_mul_ps(mapped, vHalf), vHalf);
        tm = _mm256_blendv_ps(hi, ratio, lt);
    }
    else
    {
        const __m256 lt = _mm256_cmp_ps(ratio, v07, _CMP_LT_OQ);
        const __m256 scaled = _mm256_div_ps(_mm256_sub_ps(ratio, v07), v03);
        const __m256 mapped = _mm256_div_ps(scaled, _mm256_add_ps(vOne, scaled));
        const __m256 hi = _mm256_add_ps(_mm256_mul_ps(mapped, v03), v07);
        tm = _mm256_blendv_ps(hi, ratio, lt);
    }
    return _mm256_add_ps(_mm256_xor_ps(_mm256_mul_ps(tm, y), vSign), y);
}

static inline __attribute__((always_inline, target("avx2")))
void avx2AgxFwdHalf(__m128 h0, __m128 h1, __m128 h2,
                    const float * fwd,
                    __m256d vdZero, __m256d vd65535,
                    __m128i * o0, __m128i * o1, __m128i * o2)
{
    const __m256d av0 = _mm256_max_pd(vdZero, _mm256_mul_pd(_mm256_cvtps_pd(h0), vd65535));
    const __m256d av1 = _mm256_max_pd(vdZero, _mm256_mul_pd(_mm256_cvtps_pd(h1), vd65535));
    const __m256d av2 = _mm256_max_pd(vdZero, _mm256_mul_pd(_mm256_cvtps_pd(h2), vd65535));
    const __m256d a0 = _mm256_add_pd(
        _mm256_add_pd(_mm256_mul_pd(av0, _mm256_set1_pd(static_cast<double>(fwd[0]))),
                      _mm256_mul_pd(av1, _mm256_set1_pd(static_cast<double>(fwd[1])))),
        _mm256_mul_pd(av2, _mm256_set1_pd(static_cast<double>(fwd[2]))));
    const __m256d a1 = _mm256_add_pd(
        _mm256_add_pd(_mm256_mul_pd(av0, _mm256_set1_pd(static_cast<double>(fwd[3]))),
                      _mm256_mul_pd(av1, _mm256_set1_pd(static_cast<double>(fwd[4])))),
        _mm256_mul_pd(av2, _mm256_set1_pd(static_cast<double>(fwd[5]))));
    const __m256d a2 = _mm256_add_pd(
        _mm256_add_pd(_mm256_mul_pd(av0, _mm256_set1_pd(static_cast<double>(fwd[6]))),
                      _mm256_mul_pd(av1, _mm256_set1_pd(static_cast<double>(fwd[7])))),
        _mm256_mul_pd(av2, _mm256_set1_pd(static_cast<double>(fwd[8]))));
    *o0 = _mm256_cvttpd_epi32(_mm256_min_pd(vd65535, _mm256_max_pd(vdZero, a0)));
    *o1 = _mm256_cvttpd_epi32(_mm256_min_pd(vd65535, _mm256_max_pd(vdZero, a1)));
    *o2 = _mm256_cvttpd_epi32(_mm256_min_pd(vd65535, _mm256_max_pd(vdZero, a2)));
}

static inline __attribute__((always_inline, target("avx2")))
__m256i avx2GammaIdx(__m256 m, __m256 vZero, __m256 vOne, __m256 v65535, __m256 vHalf,
                     __m256i viZero, __m256i vi65535)
{
    const __m256 c = _mm256_max_ps(vZero, _mm256_min_ps(m, vOne));
    const __m256i idx = _mm256_cvttps_epi32(_mm256_add_ps(_mm256_mul_ps(c, v65535), vHalf));
    return _mm256_min_epi32(vi65535, _mm256_max_epi32(viZero, idx));
}

static inline __attribute__((always_inline, target("avx2")))
__m256i avx2VibBlendCh(__m256 fg, __m256i pix0, __m256 sat, __m256 invSat,
                       __m256i viZero, __m256i vi65535)
{
    const __m256 b = _mm256_add_ps(_mm256_mul_ps(fg, sat),
                                   _mm256_mul_ps(_mm256_cvtepi32_ps(pix0), invSat));
    return _mm256_min_epi32(vi65535, _mm256_max_epi32(viZero, _mm256_cvttps_epi32(b)));
}

static inline __attribute__((always_inline, target("avx2")))
void avx2AgxInvHalf(int32_t * p0, int32_t * p1, int32_t * p2,
                    const float * inv,
                    __m256d vdZero, __m256d vd65535)
{
    const __m256d f0 = _mm256_cvtepi32_pd(_mm_load_si128(reinterpret_cast<const __m128i *>(p0)));
    const __m256d f1 = _mm256_cvtepi32_pd(_mm_load_si128(reinterpret_cast<const __m128i *>(p1)));
    const __m256d f2 = _mm256_cvtepi32_pd(_mm_load_si128(reinterpret_cast<const __m128i *>(p2)));
    const __m256d iv0 = _mm256_add_pd(
        _mm256_add_pd(_mm256_mul_pd(f0, _mm256_set1_pd(static_cast<double>(inv[0]))),
                      _mm256_mul_pd(f1, _mm256_set1_pd(static_cast<double>(inv[1])))),
        _mm256_mul_pd(f2, _mm256_set1_pd(static_cast<double>(inv[2]))));
    const __m256d iv1 = _mm256_add_pd(
        _mm256_add_pd(_mm256_mul_pd(f0, _mm256_set1_pd(static_cast<double>(inv[3]))),
                      _mm256_mul_pd(f1, _mm256_set1_pd(static_cast<double>(inv[4])))),
        _mm256_mul_pd(f2, _mm256_set1_pd(static_cast<double>(inv[5]))));
    const __m256d iv2 = _mm256_add_pd(
        _mm256_add_pd(_mm256_mul_pd(f0, _mm256_set1_pd(static_cast<double>(inv[6]))),
                      _mm256_mul_pd(f1, _mm256_set1_pd(static_cast<double>(inv[7])))),
        _mm256_mul_pd(f2, _mm256_set1_pd(static_cast<double>(inv[8]))));
    _mm_store_si128(reinterpret_cast<__m128i *>(p0),
                    _mm256_cvttpd_epi32(_mm256_min_pd(vd65535, _mm256_max_pd(vdZero, iv0))));
    _mm_store_si128(reinterpret_cast<__m128i *>(p1),
                    _mm256_cvttpd_epi32(_mm256_min_pd(vd65535, _mm256_max_pd(vdZero, iv1))));
    _mm_store_si128(reinterpret_cast<__m128i *>(p2),
                    _mm256_cvttpd_epi32(_mm256_min_pd(vd65535, _mm256_max_pd(vdZero, iv2))));
}

/* Wave F4a: 8-pixel-wide AVX2 kernel for pointwiseFastRun. Compiled with
 * target("avx2") (deliberately without FMA contraction) so every floating-point
 * op preserves the exact IEEE-754 rounding order of pointwiseFastPixel (0 LSB
 * vs gpuPreviewProcessingApplyCpuReference). All 8 input pixels are loaded into
 * local registers/arrays before any output store, so in-place inputRgb16 == output16
 * is safe without restrict aliasing assumptions. */
template <bool kLookAssist, bool kOut8>
__attribute__((target("avx2")))
void pointwiseFastBlockAvx2(const PointwiseFastView & v,
                            const uint16_t * inputRgb16,
                            uint16_t * output16,
                            uint8_t * output8,
                            int pixelIndex)
{
    const bool shadowsHighlights = kLookAssist || v.shadowsHighlights;
    const bool inLoopContrast = kLookAssist || v.inLoopContrast;
    const bool cameraMatrix = kLookAssist || v.cameraMatrix;
    const bool gamutCompression = kLookAssist || v.gamutCompression;
    const bool vibrance = kLookAssist || v.vibrance;
    const bool saturation = !kLookAssist && v.saturation;

    alignas(32) int32_t d0[8], d1[8], d2[8];
    const uint16_t * pIn = inputRgb16 + static_cast<size_t>(pixelIndex) * 3u;
    for (int k = 0; k < 8; ++k)
    {
        d0[k] = v.diagonal[0][pIn[k * 3 + 0]];
        d1[k] = v.diagonal[1][pIn[k * 3 + 1]];
        d2[k] = v.diagonal[2][pIn[k * 3 + 2]];
    }
    const __m256i vd0 = _mm256_load_si256(reinterpret_cast<const __m256i *>(d0));
    const __m256i vd1 = _mm256_load_si256(reinterpret_cast<const __m256i *>(d1));
    const __m256i vd2 = _mm256_load_si256(reinterpret_cast<const __m256i *>(d2));
    const __m256i viZero = _mm256_setzero_si256();
    const __m256i vi65535 = _mm256_set1_epi32(65535);
    const __m256i v11 = _mm256_set1_epi32(11);

    __m256d expoLo = _mm256_set1_pd(1.0);
    __m256d expoHi = _mm256_set1_pd(1.0);
    if ( shadowsHighlights && v.blur && v.shCurve && pixelIndex < v.blurPixels )
    {
        alignas(32) float shFactors[8];
        if ( pixelIndex + 8 <= v.blurPixels )
        {
            const uint16_t * bIn = v.blur + static_cast<size_t>(pixelIndex) * 3u;
            if ( v.shIndexMask )
            {
                for (int k = 0; k < 8; ++k)
                    shFactors[k] = v.shCurve[bIn[k * 3]];
            }
            else
            {
                alignas(32) int32_t br[8], bg[8], bb[8];
                for (int k = 0; k < 8; ++k)
                {
                    br[k] = v.matrixRaw[0][bIn[k * 3 + 0]];
                    bg[k] = v.matrixRaw[1][bIn[k * 3 + 1]];
                    bb[k] = v.matrixRaw[2][bIn[k * 3 + 2]];
                }
                const __m256i vbr = _mm256_load_si256(reinterpret_cast<const __m256i *>(br));
                const __m256i vbg = _mm256_load_si256(reinterpret_cast<const __m256i *>(bg));
                const __m256i vbb = _mm256_load_si256(reinterpret_cast<const __m256i *>(bb));
                const __m256i vsum = _mm256_add_epi32(
                    _mm256_add_epi32(_mm256_slli_epi32(vbr, 2), _mm256_mullo_epi32(vbg, v11)), vbb);
                const __m256i vbval = _mm256_min_epi32(
                    _mm256_max_epi32(_mm256_srai_epi32(vsum, 4), viZero),
                    _mm256_set1_epi32(kInLoopContrastSamples - 1));
                alignas(32) int32_t bval[8];
                _mm256_store_si256(reinterpret_cast<__m256i *>(bval), vbval);
                for (int k = 0; k < 8; ++k)
                    shFactors[k] = v.shCurve[bval[k]];
            }
        }
        else
        {
            for (int k = 0; k < 8; ++k)
            {
                if ( pixelIndex + k < v.blurPixels )
                {
                    const uint16_t * blur = v.blur + static_cast<size_t>(pixelIndex + k) * 3u;
                    int bval = 0;
                    if ( v.shIndexMask )
                    {
                        bval = blur[0];
                    }
                    else
                    {
                        const int32_t blurR = v.matrixRaw[0][blur[0]];
                        const int32_t blurG = v.matrixRaw[1][blur[1]];
                        const int32_t blurB = v.matrixRaw[2][blur[2]];
                        bval = ((blurR << 2) + (blurG * 11) + blurB) >> 4;
                    }
                    shFactors[k] = v.shCurve[std::max(0, std::min(kInLoopContrastSamples - 1, bval))];
                }
                else
                {
                    shFactors[k] = 1.0f;
                }
            }
        }
        const __m256 vsh = _mm256_load_ps(shFactors);
        expoLo = _mm256_mul_pd(expoLo, _mm256_cvtps_pd(_mm256_castps256_ps128(vsh)));
        expoHi = _mm256_mul_pd(expoHi, _mm256_cvtps_pd(_mm256_extractf128_ps(vsh, 1)));
    }
    if ( inLoopContrast && v.contrastCurve )
    {
        const __m256i vsum = _mm256_add_epi32(
            _mm256_add_epi32(_mm256_slli_epi32(vd0, 2), _mm256_mullo_epi32(vd1, v11)), vd2);
        const __m256i vcval = _mm256_min_epi32(
            _mm256_max_epi32(_mm256_srai_epi32(vsum, 4), viZero),
            _mm256_set1_epi32(kInLoopContrastSamples - 1));
        alignas(32) int32_t cval[8];
        _mm256_store_si256(reinterpret_cast<__m256i *>(cval), vcval);
        alignas(32) float cFactors[8];
        for (int k = 0; k < 8; ++k)
            cFactors[k] = v.contrastCurve[cval[k]];
        const __m256 vc = _mm256_load_ps(cFactors);
        expoLo = _mm256_mul_pd(expoLo, _mm256_cvtps_pd(_mm256_castps256_ps128(vc)));
        expoHi = _mm256_mul_pd(expoHi, _mm256_cvtps_pd(_mm256_extractf128_ps(vc, 1)));
    }

    const __m256 vZero = _mm256_setzero_ps();
    const __m256 vOne = _mm256_set1_ps(1.0f);
    const __m256 vHalf = _mm256_set1_ps(0.5f);
    const __m256 v65535 = _mm256_set1_ps(65535.0f);

    __m256 m0 = avx2ScaleAndNorm(vd0, expoLo, expoHi, vZero, v65535);
    __m256 m1 = avx2ScaleAndNorm(vd1, expoLo, expoHi, vZero, v65535);
    __m256 m2 = avx2ScaleAndNorm(vd2, expoLo, expoHi, vZero, v65535);

    if ( cameraMatrix )
    {
        const float * wb = v.properWbMatrix;
        __m256 w0 = _mm256_add_ps(
            _mm256_add_ps(_mm256_mul_ps(_mm256_set1_ps(wb[0]), m0),
                          _mm256_mul_ps(_mm256_set1_ps(wb[1]), m1)),
            _mm256_mul_ps(_mm256_set1_ps(wb[2]), m2));
        __m256 w1 = _mm256_add_ps(
            _mm256_add_ps(_mm256_mul_ps(_mm256_set1_ps(wb[3]), m0),
                          _mm256_mul_ps(_mm256_set1_ps(wb[4]), m1)),
            _mm256_mul_ps(_mm256_set1_ps(wb[5]), m2));
        __m256 w2 = _mm256_add_ps(
            _mm256_add_ps(_mm256_mul_ps(_mm256_set1_ps(wb[6]), m0),
                          _mm256_mul_ps(_mm256_set1_ps(wb[7]), m1)),
            _mm256_mul_ps(_mm256_set1_ps(wb[8]), m2));
        if ( gamutCompression )
        {
            const __m256 y = _mm256_add_ps(
                _mm256_add_ps(_mm256_mul_ps(_mm256_set1_ps(v.rgbToY[0]), w0),
                              _mm256_mul_ps(_mm256_set1_ps(v.rgbToY[1]), w1)),
                _mm256_mul_ps(_mm256_set1_ps(v.rgbToY[2]), w2));
            const __m256 minCh = _mm256_min_ps(_mm256_min_ps(w0, w1), w2);
            const __m256 yNe0 = _mm256_cmp_ps(y, vZero, _CMP_NEQ_OQ);
            const __m256 v07 = _mm256_set1_ps(0.7f);
            const __m256 v03 = _mm256_set1_ps(0.3f);
            const __m256 vSign = _mm256_set1_ps(-0.0f);

            const __m256 gr0 = avx2GamutRef(w0, y, yNe0, vOne, vHalf, v07, v03, vSign, true);
            const __m256 gr1 = avx2GamutRef(w1, y, yNe0, vOne, vHalf, v07, v03, vSign, false);
            const __m256 gr2 = avx2GamutRef(w2, y, yNe0, vOne, vHalf, v07, v03, vSign, false);
            const __m256 gamutMin = _mm256_min_ps(_mm256_min_ps(gr0, gr1), gr2);
            const __m256 denom = _mm256_sub_ps(y, minCh);
            const __m256 absDenom = _mm256_andnot_ps(vSign, denom);
            const __m256 cond = _mm256_and_ps(
                _mm256_cmp_ps(y, vZero, _CMP_GT_OQ),
                _mm256_cmp_ps(absDenom, _mm256_set1_ps(1e-8f), _CMP_GT_OQ));
            const __m256 desat = _mm256_blendv_ps(
                vOne, _mm256_div_ps(_mm256_sub_ps(y, gamutMin), denom), cond);
            w0 = _mm256_add_ps(_mm256_mul_ps(_mm256_sub_ps(w0, y), desat), y);
            w1 = _mm256_add_ps(_mm256_mul_ps(_mm256_sub_ps(w1, y), desat), y);
            w2 = _mm256_add_ps(_mm256_mul_ps(_mm256_sub_ps(w2, y), desat), y);
        }
        m0 = w0;
        m1 = w1;
        m2 = w2;
    }

    if ( v.agx )
    {
        const __m256d vdZero = _mm256_setzero_pd();
        const __m256d vd65535 = _mm256_set1_pd(65535.0);
        __m128i lo0, lo1, lo2, hi0, hi1, hi2;
        avx2AgxFwdHalf(_mm256_castps256_ps128(m0), _mm256_castps256_ps128(m1), _mm256_castps256_ps128(m2),
                       v.agxForward, vdZero, vd65535, &lo0, &lo1, &lo2);
        avx2AgxFwdHalf(_mm256_extractf128_ps(m0, 1), _mm256_extractf128_ps(m1, 1), _mm256_extractf128_ps(m2, 1),
                       v.agxForward, vdZero, vd65535, &hi0, &hi1, &hi2);
        m0 = _mm256_div_ps(_mm256_cvtepi32_ps(_mm256_inserti128_si256(_mm256_castsi128_si256(lo0), hi0, 1)), v65535);
        m1 = _mm256_div_ps(_mm256_cvtepi32_ps(_mm256_inserti128_si256(_mm256_castsi128_si256(lo1), hi1, 1)), v65535);
        m2 = _mm256_div_ps(_mm256_cvtepi32_ps(_mm256_inserti128_si256(_mm256_castsi128_si256(lo2), hi2, 1)), v65535);
    }

    alignas(32) int32_t gi0[8], gi1[8], gi2[8];
    _mm256_store_si256(reinterpret_cast<__m256i *>(gi0), avx2GammaIdx(m0, vZero, vOne, v65535, vHalf, viZero, vi65535));
    _mm256_store_si256(reinterpret_cast<__m256i *>(gi1), avx2GammaIdx(m1, vZero, vOne, v65535, vHalf, viZero, vi65535));
    _mm256_store_si256(reinterpret_cast<__m256i *>(gi2), avx2GammaIdx(m2, vZero, vOne, v65535, vHalf, viZero, vi65535));
    alignas(32) int32_t g0[8], g1[8], g2[8];
    for (int k = 0; k < 8; ++k)
    {
        g0[k] = v.gamma[gi0[k]];
        g1[k] = v.gamma[gi1[k]];
        g2[k] = v.gamma[gi2[k]];
    }

    if ( vibrance || saturation )
    {
        __m256i vg0 = _mm256_load_si256(reinterpret_cast<const __m256i *>(g0));
        __m256i vg1 = _mm256_load_si256(reinterpret_cast<const __m256i *>(g1));
        __m256i vg2 = _mm256_load_si256(reinterpret_cast<const __m256i *>(g2));
        if ( vibrance )
        {
            const __m256i vY1 = _mm256_srai_epi32(
                _mm256_add_epi32(_mm256_add_epi32(_mm256_slli_epi32(vg0, 2), _mm256_mullo_epi32(vg1, v11)), vg2), 4);
            const __m256 vY1f = _mm256_cvtepi32_ps(vY1);
            const __m256 vVib = _mm256_set1_ps(v.vibranceValue);
            const __m256 fg0 = _mm256_cvtepi32_ps(vg0);
            const __m256 fg1 = _mm256_cvtepi32_ps(vg1);
            const __m256 fg2 = _mm256_cvtepi32_ps(vg2);
            const __m256i pix0_0 = _mm256_add_epi32(_mm256_cvttps_epi32(_mm256_mul_ps(_mm256_sub_ps(fg0, vY1f), vVib)), vY1);
            const __m256i pix0_1 = _mm256_add_epi32(_mm256_cvttps_epi32(_mm256_mul_ps(_mm256_sub_ps(fg1, vY1f), vVib)), vY1);
            const __m256i pix0_2 = _mm256_add_epi32(_mm256_cvttps_epi32(_mm256_mul_ps(_mm256_sub_ps(fg2, vY1f), vVib)), vY1);
            if ( v.vibranceValue > 1.0f )
            {
                const __m256i vBig = _mm256_max_epi32(_mm256_max_epi32(vg0, vg1), vg2);
                const __m256i vSmall = _mm256_min_epi32(_mm256_min_epi32(vg0, vg1), vg2);
                const __m256 fBig = _mm256_cvtepi32_ps(vBig);
                const __m256 fSmall = _mm256_cvtepi32_ps(vSmall);
                const __m256 bigPos = _mm256_cmp_ps(fBig, vZero, _CMP_GT_OQ);
                __m256 sat = _mm256_and_ps(bigPos, _mm256_div_ps(_mm256_sub_ps(fBig, fSmall), fBig));
                sat = _mm256_div_ps(_mm256_mul_ps(_mm256_set1_ps(2.0f), sat),
                                    _mm256_add_ps(_mm256_mul_ps(sat, sat), vOne));
                sat = _mm256_min_ps(sat, vOne);
                const __m256 invSat = _mm256_sub_ps(vOne, sat);
                vg0 = avx2VibBlendCh(fg0, pix0_0, sat, invSat, viZero, vi65535);
                vg1 = avx2VibBlendCh(fg1, pix0_1, sat, invSat, viZero, vi65535);
                vg2 = avx2VibBlendCh(fg2, pix0_2, sat, invSat, viZero, vi65535);
            }
            else
            {
                vg0 = _mm256_min_epi32(vi65535, _mm256_max_epi32(viZero, pix0_0));
                vg1 = _mm256_min_epi32(vi65535, _mm256_max_epi32(viZero, pix0_1));
                vg2 = _mm256_min_epi32(vi65535, _mm256_max_epi32(viZero, pix0_2));
            }
        }
        if ( saturation )
        {
            const __m256i vY1 = _mm256_srai_epi32(
                _mm256_add_epi32(_mm256_add_epi32(_mm256_slli_epi32(vg0, 2), _mm256_mullo_epi32(vg1, v11)), vg2), 4);
            const __m256 vY1f = _mm256_cvtepi32_ps(vY1);
            const __m256 vSat = _mm256_set1_ps(v.saturationValue);
            vg0 = _mm256_min_epi32(vi65535, _mm256_max_epi32(viZero,
                _mm256_add_epi32(_mm256_cvttps_epi32(_mm256_mul_ps(_mm256_sub_ps(_mm256_cvtepi32_ps(vg0), vY1f), vSat)), vY1)));
            vg1 = _mm256_min_epi32(vi65535, _mm256_max_epi32(viZero,
                _mm256_add_epi32(_mm256_cvttps_epi32(_mm256_mul_ps(_mm256_sub_ps(_mm256_cvtepi32_ps(vg1), vY1f), vSat)), vY1)));
            vg2 = _mm256_min_epi32(vi65535, _mm256_max_epi32(viZero,
                _mm256_add_epi32(_mm256_cvttps_epi32(_mm256_mul_ps(_mm256_sub_ps(_mm256_cvtepi32_ps(vg2), vY1f), vSat)), vY1)));
        }
        _mm256_store_si256(reinterpret_cast<__m256i *>(g0), vg0);
        _mm256_store_si256(reinterpret_cast<__m256i *>(g1), vg1);
        _mm256_store_si256(reinterpret_cast<__m256i *>(g2), vg2);
    }

    if ( v.tail[0] )
    {
        for (int k = 0; k < 8; ++k)
        {
            g0[k] = v.tail[0][g0[k]];
            g1[k] = v.tail[1][g1[k]];
            g2[k] = v.tail[2][g2[k]];
        }
    }

    if ( v.agx )
    {
        const __m256d vdZero = _mm256_setzero_pd();
        const __m256d vd65535 = _mm256_set1_pd(65535.0);
        avx2AgxInvHalf(g0, g1, g2, v.agxInverse, vdZero, vd65535);
        avx2AgxInvHalf(g0 + 4, g1 + 4, g2 + 4, v.agxInverse, vdZero, vd65535);
    }

    if ( kOut8 )
    {
        uint8_t * out = output8 + static_cast<size_t>(pixelIndex) * 3u;
        for (int k = 0; k < 8; ++k)
        {
            out[k * 3 + 0] = static_cast<uint8_t>(g0[k] >> 8);
            out[k * 3 + 1] = static_cast<uint8_t>(g1[k] >> 8);
            out[k * 3 + 2] = static_cast<uint8_t>(g2[k] >> 8);
        }
    }
    else
    {
        uint16_t * out = output16 + static_cast<size_t>(pixelIndex) * 3u;
        for (int k = 0; k < 8; ++k)
        {
            out[k * 3 + 0] = static_cast<uint16_t>(g0[k]);
            out[k * 3 + 1] = static_cast<uint16_t>(g1[k]);
            out[k * 3 + 2] = static_cast<uint16_t>(g2[k]);
        }
    }
}
#endif

/* One frame through the fast path on an explicit team of
 * mlvappPlaybackPrepWorkerThreadCount() threads: cached table fill on miss,
 * then the pixels (independent writes, so the team size cannot change a byte).
 * Out8 stores the developed value >> 8. Returns the team size read inside the region. */
template <bool kOut8>
int pointwiseFastRun(const GpuPreviewProcessingConfig & config,
                     const uint16_t * inputRgb16,
                     uint16_t * output16,
                     uint8_t * output8,
                     int pixelCount)
{
    PointwiseFastTables & tables = mlvThreadExitCache<PointwiseFastTables>();
    PointwiseFastView view;
    PointwiseFastFill fill;
    bool rawComplete = false;
    bool tailNeeded = false;
    const bool needsFill = pointwiseFastPrepare(config, tables, &view, &fill, &rawComplete, &tailNeeded);
    const bool lookAssist = view.shadowsHighlights && view.inLoopContrast && view.cameraMatrix
                         && view.gamutCompression && view.vibrance
                         && !view.highlightRecon && !view.saturation;
    const bool useAvx2 = pointwiseFastAvx2Enabled() && !view.highlightRecon;
    // CPU-S1-FS-SPIKE-TEAM-PARTITION-1 / Wave F4a: prep-side team count.
    const int requested = std::max(1, mlvappPlaybackPrepWorkerThreadCount());
    int team = 1;
    const int blockCount = pixelCount / 8;
    const int tailStart = blockCount * 8;
    #pragma omp parallel num_threads(requested) if(pixelCount >= 2048)
    {
        if ( omp_get_thread_num() == 0 ) team = omp_get_num_threads();
        if ( needsFill )
        {
            #pragma omp for schedule(static)
            for (int index = 0; index < 65536; ++index)
            {
                pointwiseFastFillEntry(config, fill, index);
            }
        }
#if MLVAPP_HAVE_POINTWISE_AVX2
        if ( useAvx2 )
        {
            if ( lookAssist )
            {
                #pragma omp for schedule(guided, 512)
                for (int block = 0; block < blockCount; ++block)
                {
                    pointwiseFastBlockAvx2<true, kOut8>(view, inputRgb16, output16, output8, block * 8);
                }
            }
            else
            {
                #pragma omp for schedule(guided, 512)
                for (int block = 0; block < blockCount; ++block)
                {
                    pointwiseFastBlockAvx2<false, kOut8>(view, inputRgb16, output16, output8, block * 8);
                }
            }
            #pragma omp single nowait
            {
                for (int pixelIndex = tailStart; pixelIndex < pixelCount; ++pixelIndex)
                {
                    uint16_t developed[3];
                    if ( lookAssist )
                        pointwiseFastPixel<true>(view, inputRgb16 + pixelIndex * 3, developed, pixelIndex);
                    else
                        pointwiseFastPixel<false>(view, inputRgb16 + pixelIndex * 3, developed, pixelIndex);
                    if ( kOut8 )
                    {
                        uint8_t * out = output8 + pixelIndex * 3;
                        out[0] = static_cast<uint8_t>( developed[0] >> 8 );
                        out[1] = static_cast<uint8_t>( developed[1] >> 8 );
                        out[2] = static_cast<uint8_t>( developed[2] >> 8 );
                    }
                    else
                    {
                        std::memcpy(output16 + pixelIndex * 3, developed, sizeof(developed));
                    }
                }
            }
        }
        else
#endif
        if ( lookAssist )
        {
            #pragma omp for schedule(guided, 4096)
            for (int pixelIndex = 0; pixelIndex < pixelCount; ++pixelIndex)
            {
                uint16_t developed[3];
                pointwiseFastPixel<true>(view, inputRgb16 + pixelIndex * 3, developed, pixelIndex);
                if ( kOut8 )
                {
                    uint8_t * out = output8 + pixelIndex * 3;
                    out[0] = static_cast<uint8_t>( developed[0] >> 8 );
                    out[1] = static_cast<uint8_t>( developed[1] >> 8 );
                    out[2] = static_cast<uint8_t>( developed[2] >> 8 );
                }
                else
                {
                    std::memcpy(output16 + pixelIndex * 3, developed, sizeof(developed));
                }
            }
        }
        else
        {
            #pragma omp for schedule(guided, 4096)
            for (int pixelIndex = 0; pixelIndex < pixelCount; ++pixelIndex)
            {
                uint16_t developed[3];
                pointwiseFastPixel<false>(view, inputRgb16 + pixelIndex * 3, developed, pixelIndex);
                if ( kOut8 )
                {
                    uint8_t * out = output8 + pixelIndex * 3;
                    out[0] = static_cast<uint8_t>( developed[0] >> 8 );
                    out[1] = static_cast<uint8_t>( developed[1] >> 8 );
                    out[2] = static_cast<uint8_t>( developed[2] >> 8 );
                }
                else
                {
                    std::memcpy(output16 + pixelIndex * 3, developed, sizeof(developed));
                }
            }
        }
    }
    if ( needsFill )
    {
        tables.key.store(config, rawComplete, tailNeeded);
    }
    GpuPreviewProcessingPointwiseDispatchStats & stats =
        mlvThreadExitCache<GpuPreviewProcessingPointwiseDispatchStats>();
#if MLVAPP_HAVE_POINTWISE_AVX2
    stats.usedAvx2 = useAvx2;
    stats.avx2Pixels = useAvx2 ? tailStart : 0;
    stats.scalarTailPixels = useAvx2 ? (pixelCount - tailStart) : pixelCount;
#else
    stats.usedAvx2 = false;
    stats.avx2Pixels = 0;
    stats.scalarTailPixels = pixelCount;
#endif
    stats.tablesRebuilt = needsFill;
    return team;
}

/* gpuPreviewProcessingApplyCpuReferenceTimed's body; allowFast is false only
 * for gpuPreviewProcessingApplyCpuReference, the parity oracle. */
void applyCpuReferenceTimedImpl(const GpuPreviewProcessingConfig & configIn,
                                const uint16_t * inputRgb16,
                                uint16_t * outputRgb16,
                                int width,
                                int height,
                                GpuPreviewProcessingCpuSpans * spans,
                                bool allowFast)
{
    mlvThreadExitCache<GpuPreviewProcessingPointwiseDispatchStats>() =
        GpuPreviewProcessingPointwiseDispatchStats();
    QElapsedTimer clock;
    clock.start();
    if ( spans )
    {
        *spans = GpuPreviewProcessingCpuSpans();
        spans->stageMask = gpuPreviewProcessingCpuStageMask(configIn);
    }
    GpuPreviewProcessingConfig expandedConfig;
    const GpuPreviewProcessingConfig & config =
        gpuPreviewProcessingResolveFullResShadowsHighlightsBlur(configIn, width, height, &expandedConfig);
    if ( spans ) spans->shExpandMs = cpuReferenceSpanMs(clock, 0);
    const int pixelCount = width * height;
    if ( !inputRgb16 || !outputRgb16 || pixelCount <= 0 )
    {
        return;
    }

    if ( !config.enabled )
    {
        if ( inputRgb16 != outputRgb16 )
        {
            std::memcpy(outputRgb16,
                        inputRgb16,
                        static_cast<size_t>(pixelCount) * 3u * sizeof(uint16_t));
        }
        return;
    }

    qint64 spanStartNs = clock.nsecsElapsed();
    const char * refusal = allowFast ? gpuPreviewProcessingPointwiseFastRefusal(config) : "reference_oracle";
    int team = 0;
    if ( refusal[0] == '\0' )
    {
        team = pointwiseFastRun<false>(config, inputRgb16, outputRgb16, nullptr, pixelCount);
    }
    else
    {
        #pragma omp parallel if(pixelCount >= 2048)
        {
            if ( omp_get_thread_num() == 0 ) team = omp_get_num_threads();
            #pragma omp for
            for (int pixelIndex = 0; pixelIndex < pixelCount; ++pixelIndex)
            {
                const uint16_t * inputPixel = inputRgb16 + pixelIndex * 3;
                uint16_t * outputPixel = outputRgb16 + pixelIndex * 3;
                applyPreviewProcessingPixel(config, inputPixel, outputPixel, pixelIndex);
            }
        }
    }
    if ( spans )
    {
        spans->pointwiseMs = cpuReferenceSpanMs(clock, spanStartNs);
        spans->pointwiseFast = refusal[0] == '\0';
        spans->pointwiseOmpThreads = team;
        spans->pointwiseFastRefusal = refusal;
    }

    /* Spatial post-passes on the developed image (raw_processing.c:1816+). Chroma
     * separation/blur runs in YCbCr space; sharpen is a 5-tap cross. They are
     * mutually exclusive in this subset (the engine interleaves sharpen-on-Y with
     * chroma, which the gate rejects as a combined case). */
    if ( config.applyChroma )
    {
        spanStartNs = clock.nsecsElapsed();
        cpuChromaPostPass(outputRgb16, width, height, config.chromaBlurRadius);
        if ( spans ) spans->chromaMs = cpuReferenceSpanMs(clock, spanStartNs);
    }
    if ( config.applySharpen )
    {
        spanStartNs = clock.nsecsElapsed();
        cpuSharpenPostPass(outputRgb16, width, height, config.sharpenA, config.sharpenX, config.sharpenY);
        if ( spans ) spans->sharpenMs = cpuReferenceSpanMs(clock, spanStartNs);
    }
    if ( config.applyMedian )
    {
        spanStartNs = clock.nsecsElapsed();
        cpuMedianPostPass(outputRgb16, width, height, config.medianWindow, config.medianStrength);
        if ( spans ) spans->medianMs = cpuReferenceSpanMs(clock, spanStartNs);
    }
}

} // namespace

bool gpuPreviewProcessingPointwiseAvx2Supported(void)
{
#if MLVAPP_HAVE_POINTWISE_AVX2
    static const bool supported = __builtin_cpu_supports("avx2") != 0;
    return supported;
#else
    return false;
#endif
}

GpuPreviewProcessingPointwiseDispatchStats gpuPreviewProcessingPointwiseLastDispatch(void)
{
    return mlvThreadExitCache<GpuPreviewProcessingPointwiseDispatchStats>();
}

void gpuPreviewProcessingApplyCpuReferenceTimed(const GpuPreviewProcessingConfig & configIn,
                                                const uint16_t * inputRgb16,
                                                uint16_t * outputRgb16,
                                                int width,
                                                int height,
                                                GpuPreviewProcessingCpuSpans * spans)
{
    applyCpuReferenceTimedImpl(configIn, inputRgb16, outputRgb16, width, height, spans, true);
}

void gpuPreviewProcessingApplyCpuReference(const GpuPreviewProcessingConfig & configIn,
                                           const uint16_t * inputRgb16,
                                           uint16_t * outputRgb16,
                                           int width,
                                           int height)
{
    applyCpuReferenceTimedImpl(configIn, inputRgb16, outputRgb16, width, height, nullptr, false);
}

void gpuPreviewProcessingApplyCpuReferenceTo8(const GpuPreviewProcessingConfig & configIn,
                                              const uint16_t * inputRgb16,
                                              uint16_t * scratch16,
                                              uint8_t * outputRgb8,
                                              int width,
                                              int height,
                                              GpuPreviewProcessingCpuSpans * spans)
{
    mlvThreadExitCache<GpuPreviewProcessingPointwiseDispatchStats>() =
        GpuPreviewProcessingPointwiseDispatchStats();
    const int pixelCount = width * height;
    if ( !inputRgb16 || !outputRgb8 || pixelCount <= 0 )
    {
        return;
    }
    QElapsedTimer clock;
    clock.start();
    /* Tier 1 off (MLVAPP_PLAYBACK_PREP_TIER1): the pre-card order, 16-bit pass
     * into the caller's buffer, then the conversion. */
    if ( !configIn.enabled || gpuPreviewProcessingCpuHasSpatialPostPass(configIn)
      || ( scratch16 && !gpuPreviewProcessingTier1Enabled() ) )
    {
        if ( !scratch16 )
        {
            return;
        }
        gpuPreviewProcessingApplyCpuReferenceTimed(configIn, inputRgb16, scratch16,
                                                   width, height, spans);
        const qint64 convertStartNs = clock.nsecsElapsed();
        const int sampleCount = pixelCount * 3;
        #pragma omp parallel for
        for ( int i = 0; i < sampleCount; ++i )
        {
            outputRgb8[i] = static_cast<uint8_t>( scratch16[i] >> 8 );
        }
        if ( spans ) spans->rgb16to8Ms = cpuReferenceSpanMs(clock, convertStartNs);
        return;
    }

    if ( spans )
    {
        *spans = GpuPreviewProcessingCpuSpans();
        spans->stageMask = gpuPreviewProcessingCpuStageMask(configIn);
        spans->fused8 = true;
    }
    GpuPreviewProcessingConfig expandedConfig;
    const GpuPreviewProcessingConfig & config =
        gpuPreviewProcessingResolveFullResShadowsHighlightsBlur(configIn, width, height, &expandedConfig);
    if ( spans ) spans->shExpandMs = cpuReferenceSpanMs(clock, 0);
    const qint64 pointwiseStartNs = clock.nsecsElapsed();
    /* No spatial post-pass reads the 16-bit result, so each pixel is developed
     * into registers and truncated straight to 8 bits: the same (v >> 8) the
     * 16-to-8 conversion applies to the same 16-bit value. */
    const char * refusal = gpuPreviewProcessingPointwiseFastRefusal(config);
    int team = 0;
    if ( refusal[0] == '\0' )
    {
        team = pointwiseFastRun<true>(config, inputRgb16, nullptr, outputRgb8, pixelCount);
    }
    else
    {
        #pragma omp parallel if(pixelCount >= 2048)
        {
            if ( omp_get_thread_num() == 0 ) team = omp_get_num_threads();
            #pragma omp for
            for (int pixelIndex = 0; pixelIndex < pixelCount; ++pixelIndex)
            {
                uint16_t developed[3];
                applyPreviewProcessingPixel(config, inputRgb16 + pixelIndex * 3, developed, pixelIndex);
                uint8_t * out = outputRgb8 + pixelIndex * 3;
                out[0] = static_cast<uint8_t>( developed[0] >> 8 );
                out[1] = static_cast<uint8_t>( developed[1] >> 8 );
                out[2] = static_cast<uint8_t>( developed[2] >> 8 );
            }
        }
    }
    if ( spans )
    {
        spans->pointwiseMs = cpuReferenceSpanMs(clock, pointwiseStartNs);
        spans->pointwiseFast = refusal[0] == '\0';
        spans->pointwiseOmpThreads = team;
        spans->pointwiseFastRefusal = refusal;
    }
}

static bool applyChromaPostPassGpu(uint16_t * img, int width, int height, int radius,
                                   QString * reason, QString * rendererDescription);
static bool applySharpenPostPassGpu(uint16_t * img, int width, int height,
                                    double a, double x, double y,
                                    QString * reason, QString * rendererDescription);
static bool applyMedianPostPassGpu(uint16_t * img, int width, int height,
                                   int window, int strength,
                                   QString * reason, QString * rendererDescription);

/* CUDA-PLAYBACK-LOOK-PARITY-1: offscreen GPU render through the shared
 * production DISPLAY shader/binding path (gpuPreviewProcessingEnsureDisplayProgram
 * + gpuPreviewProcessingUpdateLutTextureSet + gpuPreviewProcessingUpdateShadowsHighlightsBlurTexture
 * + gpuPreviewProcessingBindDisplayUniformsAndTextures), the exact functions
 * GpuDisplayWindow/GpuDisplayViewport call every paint for the live CUDA
 * texture-present fast path -- a parity test through this function exercises
 * the real binding code, not a re-derived copy of it. inputRgb16 is the
 * already-debayered "post-WB-undo" frame (frameTextureMode = 0), matching
 * what that live path presents.
 *
 * Uses a quad with screen-top -> texcoord v=0 (GpuDisplayWindow::paintGL's own
 * `verts`), NOT the generic kQuadVertices the subset offscreen helper below
 * uses (screen-top -> v=1, compensated by that shader's own in-GLSL
 * `1.0 - vTexCoord.y` flip). The display shader does NOT flip in-GLSL
 * (frameTextureMode==0 samples frameTexture at vTexCoord directly, matching
 * production), so this function's quad must supply the flip instead, or a
 * readback compared row-for-row against the CPU reference would come out
 * upside down for a reason that has nothing to do with shader correctness. */
bool gpuPreviewProcessingApplyDisplayGpuOffscreen(const GpuPreviewProcessingConfig & config,
                                                  const uint16_t * inputRgb16,
                                                  uint16_t * outputRgb16,
                                                  int width,
                                                  int height,
                                                  QString * reason,
                                                  QString * rendererDescription)
{
    static constexpr GLfloat kDisplayQuadVertices[16] = {
        -1.0f,  1.0f, 0.0f, 0.0f,
         1.0f,  1.0f, 1.0f, 0.0f,
        -1.0f, -1.0f, 0.0f, 1.0f,
         1.0f, -1.0f, 1.0f, 1.0f,
    };

    auto fail = [&](const QString & why) -> bool
    {
        if ( reason ) *reason = why;
        return false;
    };

    if ( !inputRgb16 || !outputRgb16 || width <= 0 || height <= 0 )
    {
        return fail(QStringLiteral(
            "display preview-processing GPU offscreen input/output buffers are invalid"));
    }

    /* PLAYBACK-SEEK-RENDER-PARITY-1: production never presents a config with a
     * stage the display shader does not apply (the texture route refuses), so
     * neither does this harness -- it would only measure a dropped stage. Checked
     * before any GL work so the refusal itself is testable without a backend. */
    const QString refusal = gpuPreviewProcessingDisplayShaderRefusalReason(
        gpuPreviewProcessingDisplayShaderRefusedStages(config));
    if ( !refusal.isEmpty() )
    {
        return fail(refusal);
    }

    if ( !config.enabled )
    {
        const int pixelCount = width * height;
        if ( inputRgb16 != outputRgb16 )
        {
            std::memcpy(outputRgb16, inputRgb16,
                        static_cast<size_t>(pixelCount) * 3u * sizeof(uint16_t));
        }
        if ( reason ) reason->clear();
        return true;
    }

    QOffscreenSurface surface;
    QOpenGLContext context;
    QOpenGLFunctions * glFunctions = nullptr;
    if ( !makePreviewProcessingContextCurrent(&surface, &context, &glFunctions,
                                              reason, rendererDescription) )
    {
        return false;
    }

    QOpenGLFramebufferObjectFormat fboFormat;
    fboFormat.setAttachment(QOpenGLFramebufferObject::NoAttachment);
    fboFormat.setTextureTarget(GL_TEXTURE_2D);
    fboFormat.setInternalTextureFormat(GL_RGBA16);
    QOpenGLFramebufferObject fbo(width, height, fboFormat);
    if ( !fbo.isValid() )
    {
        context.doneCurrent();
        return fail(QStringLiteral("offscreen display framebuffer creation failed"));
    }

    QOpenGLShaderProgram * program = nullptr;
    if ( !gpuPreviewProcessingEnsureDisplayProgram(program, nullptr) || !program )
    {
        context.doneCurrent();
        return fail(QStringLiteral("offscreen display shader setup failed"));
    }


    GpuPreviewProcessingLutTextureSet lutSet;
    gpuPreviewProcessingUpdateLutTextureSet(lutSet, config);
    const bool lutsReady = gpuPreviewProcessingLutTextureSetReady(lutSet, config);
    if ( !lutsReady )
    {
        gpuPreviewProcessingDestroyLutTextureSet(lutSet);
        delete program;
        context.doneCurrent();
        return fail(QStringLiteral("offscreen display LUT texture upload failed"));
    }
    gpuPreviewProcessingUpdateShadowsHighlightsBlurTexture(lutSet, config, width, height);

    QOpenGLTexture * frameTexture = createFrameTexture(width, height);
    if ( !previewProcessingTextureIsReady(frameTexture) )
    {
        delete frameTexture;
        gpuPreviewProcessingDestroyLutTextureSet(lutSet);
        delete program;
        context.doneCurrent();
        return fail(QStringLiteral("offscreen display frame texture creation failed"));
    }
    const QByteArray packedFrame = packRgb16Texture(inputRgb16, width * height);
    frameTexture->setData(QOpenGLTexture::RGBA, QOpenGLTexture::UInt16, packedFrame.constData());

    if ( !fbo.bind() )
    {
        delete frameTexture;
        gpuPreviewProcessingDestroyLutTextureSet(lutSet);
        delete program;
        context.doneCurrent();
        return fail(QStringLiteral("offscreen display framebuffer bind failed"));
    }
    glFunctions->glViewport(0, 0, width, height);
    glFunctions->glDisable(GL_DEPTH_TEST);
    glFunctions->glDisable(GL_BLEND);
    glFunctions->glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
    glFunctions->glClear(GL_COLOR_BUFFER_BIT);

    program->bind();
    frameTexture->bind(0);
    program->setUniformValue("frameTexture", 0);

    GpuPreviewProcessingDisplayUniforms uniforms;
    uniforms.textureSize = QVector2D(static_cast<float>(width), static_cast<float>(height));
    uniforms.frameTextureMode = 0;
    uniforms.samplingMode = 0;
    uniforms.zebraEnabled = false;
    gpuPreviewProcessingBindDisplayUniformsAndTextures(program, config, lutSet, uniforms, lutsReady);

    const int posLoc = program->attributeLocation("position");
    const int texLoc = program->attributeLocation("texCoord");
    program->enableAttributeArray(posLoc);
    program->enableAttributeArray(texLoc);
    program->setAttributeArray(posLoc, GL_FLOAT, kDisplayQuadVertices, 2, 4 * sizeof(GLfloat));
    program->setAttributeArray(texLoc, GL_FLOAT, kDisplayQuadVertices + 2, 2, 4 * sizeof(GLfloat));
    glFunctions->glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    glFunctions->glFinish();

    QByteArray readback(static_cast<int>(width * height * 4u * sizeof(uint16_t)), Qt::Uninitialized);
    glFunctions->glReadPixels(0, 0, width, height, GL_RGBA, GL_UNSIGNED_SHORT, readback.data());
    unpackRgb16Readback(readback, outputRgb16, width, height);

    program->disableAttributeArray(posLoc);
    program->disableAttributeArray(texLoc);
    frameTexture->release();
    gpuPreviewProcessingReleaseDisplayTextures(lutSet, lutsReady);
    program->release();
    fbo.release();

    delete frameTexture;
    gpuPreviewProcessingDestroyLutTextureSet(lutSet);
    delete program;
    context.doneCurrent();

    if ( reason ) reason->clear();
    return true;
}

bool gpuPreviewProcessingApplyGpuOffscreen(const GpuPreviewProcessingConfig & configIn,
                                           const uint16_t * inputRgb16,
                                           uint16_t * outputRgb16,
                                           int width,
                                           int height,
                                           QString * reason,
                                           QString * rendererDescription)
{
    /* The subset shader samples a full-res blur; a quarter-res frame state is
     * expanded on the CPU first (bit-identical to the legacy blur). */
    GpuPreviewProcessingConfig expandedConfig;
    const GpuPreviewProcessingConfig & config =
        gpuPreviewProcessingResolveFullResShadowsHighlightsBlur(configIn, width, height, &expandedConfig);
    auto fail = [&](const QString & why) -> bool
    {
        if ( reason ) *reason = why;
        return false;
    };

    if ( !inputRgb16 || !outputRgb16 || width <= 0 || height <= 0 )
    {
        return fail(QStringLiteral("preview-processing GPU offscreen input/output buffers are invalid"));
    }

    if ( !config.enabled )
    {
        const int pixelCount = width * height;
        if ( inputRgb16 != outputRgb16 )
        {
            std::memcpy(outputRgb16,
                        inputRgb16,
                        static_cast<size_t>(pixelCount) * 3u * sizeof(uint16_t));
        }
        if ( reason ) reason->clear();
        return true;
    }

    QOffscreenSurface surface;
    QOpenGLContext context;
    QOpenGLFunctions * glFunctions = nullptr;
    if ( !makePreviewProcessingContextCurrent(&surface,
                                              &context,
                                              &glFunctions,
                                              reason,
                                              rendererDescription) )
    {
        return false;
    }

    QOpenGLFramebufferObjectFormat fboFormat;
    fboFormat.setAttachment(QOpenGLFramebufferObject::NoAttachment);
    fboFormat.setTextureTarget(GL_TEXTURE_2D);
    fboFormat.setInternalTextureFormat(GL_RGBA16);
    QOpenGLFramebufferObject fbo(width, height, fboFormat);
    if ( !fbo.isValid() )
    {
        context.doneCurrent();
        return fail(QStringLiteral("QOpenGLFramebufferObject creation failed"));
    }

    QOpenGLShaderProgram program;
    if ( !buildSubsetProgram(&program, reason) )
    {
        context.doneCurrent();
        return false;
    }

    const QByteArray packedFrame = packRgb16Texture(inputRgb16, width * height);
    const QByteArray levelsBytes = gpuPreviewProcessingPackLookupTextureRgba16(config.levelsLut);
    const QByteArray matrixRBytes = gpuPreviewProcessingPackMatrixLookupTextureRgba16(config.matrixLutR, config.matrixLutRawR);
    const QByteArray matrixGBytes = gpuPreviewProcessingPackMatrixLookupTextureRgba16(config.matrixLutG, config.matrixLutRawG);
    const QByteArray matrixBBytes = gpuPreviewProcessingPackMatrixLookupTextureRgba16(config.matrixLutB, config.matrixLutRawB);
    const QByteArray gammaBytes = gpuPreviewProcessingPackLookupTextureRgba16(config.gammaLut);
    const QByteArray contrastBytes = gpuPreviewProcessingPackLookupTextureRgba16(
        config.applyCreativeCurves ? config.contrastCurveLut : config.gammaLut);
    const QByteArray gradationYBytes = gpuPreviewProcessingPackLookupTextureRgba16(
        config.applyCreativeCurves ? config.gradationLutY : config.gammaLut);
    const QByteArray gradationRBytes = gpuPreviewProcessingPackLookupTextureRgba16(
        config.applyCreativeCurves ? config.gradationLutR : config.gammaLut);
    const QByteArray gradationGBytes = gpuPreviewProcessingPackLookupTextureRgba16(
        config.applyCreativeCurves ? config.gradationLutG : config.gammaLut);
    const QByteArray gradationBBytes = gpuPreviewProcessingPackLookupTextureRgba16(
        config.applyCreativeCurves ? config.gradationLutB : config.gammaLut);
    const QByteArray hueVsHueBytes = packCurveTextureR32F(
        config.applyHueVs ? config.hueVsHueCurve : QByteArray());
    const QByteArray hueVsSaturationBytes = packCurveTextureR32F(
        config.applyHueVs ? config.hueVsSaturationCurve : QByteArray());
    const QByteArray hueVsLumaBytes = packCurveTextureR32F(
        config.applyHueVs ? config.hueVsLumaCurve : QByteArray());
    const QByteArray lumaVsSaturationBytes = packCurveTextureR32F(
        config.applyHueVs ? config.lumaVsSaturationCurve : QByteArray());
    const QByteArray inLoopContrastBytes = packContrastCurveR32F(
        config.applyInLoopContrast ? config.inLoopContrastCurve : QByteArray());
    const bool shadowsHighlightsReady =
        gpuPreviewProcessingHasShadowsHighlightsFrameState(config, width, height);
    if ( config.applyShadowsHighlights && !shadowsHighlightsReady )
    {
        context.doneCurrent();
        return fail(QStringLiteral(
            "shadows/highlights frame state missing for GPU preview processing"));
    }
    const bool shadowsHighlightsActiveReady =
        config.applyShadowsHighlights && shadowsHighlightsReady;
    const QByteArray shadowsHighlightsBlurBytes = shadowsHighlightsActiveReady
        ? packRgb16Texture(
            reinterpret_cast<const uint16_t *>(config.shadowsHighlightsBlur.constData()),
            width * height)
        : QByteArray(static_cast<int>(4u * sizeof(uint16_t)), '\0');
    const QByteArray shadowsHighlightsCurveBytes = packContrastCurveR32F(
        config.applyShadowsHighlights ? config.shadowsHighlightsCurve : QByteArray());
    const QByteArray gradMatrixRBytes = gpuPreviewProcessingPackLookupTextureRgba16(
        config.applyGradient ? config.gradientMatrixLutR : config.gammaLut);
    const QByteArray gradMatrixGBytes = gpuPreviewProcessingPackLookupTextureRgba16(
        config.applyGradient ? config.gradientMatrixLutG : config.gammaLut);
    const QByteArray gradMatrixBBytes = gpuPreviewProcessingPackLookupTextureRgba16(
        config.applyGradient ? config.gradientMatrixLutB : config.gammaLut);
    const QByteArray gradGammaBytes = gpuPreviewProcessingPackLookupTextureRgba16(
        config.applyGradient ? config.gradientGammaLut : config.gammaLut);
    const QByteArray gradContrastBytes = packContrastCurveR32F(
        config.applyGradientContrast ? config.gradientContrastCurve : QByteArray());

    QOpenGLTexture * frameTexture = createFrameTexture(width, height);
    QOpenGLTexture * levelsTexture = createLookupTexture();
    QOpenGLTexture * matrixRTexture = createLookupTexture();
    QOpenGLTexture * matrixGTexture = createLookupTexture();
    QOpenGLTexture * matrixBTexture = createLookupTexture();
    QOpenGLTexture * gammaTexture = createLookupTexture();
    QOpenGLTexture * contrastCurveTexture = createLookupTexture();
    QOpenGLTexture * gradationYTexture = createLookupTexture();
    QOpenGLTexture * gradationRTexture = createLookupTexture();
    QOpenGLTexture * gradationGTexture = createLookupTexture();
    QOpenGLTexture * gradationBTexture = createLookupTexture();
    QOpenGLTexture * hueVsHueTexture = createCurveTexture();
    QOpenGLTexture * hueVsSaturationTexture = createCurveTexture();
    QOpenGLTexture * hueVsLumaTexture = createCurveTexture();
    QOpenGLTexture * lumaVsSaturationTexture = createCurveTexture();
    QOpenGLTexture * inLoopContrastTexture = createContrastCurveTexture();
    QOpenGLTexture * shadowsHighlightsBlurTexture = createFrameTexture(
        shadowsHighlightsActiveReady ? width : 1,
        shadowsHighlightsActiveReady ? height : 1);
    QOpenGLTexture * shadowsHighlightsCurveTexture = createContrastCurveTexture();
    const bool vignetteReady = config.applyVignette
        && config.vignetteMask.size() == static_cast<int>(static_cast<size_t>(width) * height * sizeof(float));
    QOpenGLTexture * vignetteMaskTexture = createVignetteMaskTexture(
        vignetteReady ? width : 1, vignetteReady ? height : 1);
    const bool lutActive = config.applyLut && config.lutDimension > 1;
    const bool lut3dActive = lutActive && config.lut3d;
    const bool lut1dActive = lutActive && !config.lut3d;
    QOpenGLTexture * lut3dTexture = createLut3dTexture(lut3dActive ? config.lutDimension : 1);
    QOpenGLTexture * lut1dTexture = createLut1dTexture(lut1dActive ? config.lutDimension : 1);
    QOpenGLTexture * gradMatrixRTexture = createLookupTexture();
    QOpenGLTexture * gradMatrixGTexture = createLookupTexture();
    QOpenGLTexture * gradMatrixBTexture = createLookupTexture();
    QOpenGLTexture * gradGammaTexture = createLookupTexture();
    QOpenGLTexture * gradContrastTexture = createContrastCurveTexture();
    const bool gradientReady = config.applyGradient && config.gradientMaskData != nullptr;
    QByteArray gradientMaskBytes;
    if ( gradientReady )
    {
        gradientMaskBytes.resize(static_cast<int>(static_cast<size_t>(width) * height * sizeof(float)));
        float * gmDst = reinterpret_cast<float *>(gradientMaskBytes.data());
        for (int i = 0; i < width * height; ++i)
        {
            gmDst[i] = static_cast<float>(config.gradientMaskData[i]);
        }
    }
    else
    {
        gradientMaskBytes = QByteArray(static_cast<int>(sizeof(float)), '\0');
    }
    QOpenGLTexture * gradientMaskTexture = createVignetteMaskTexture(
        gradientReady ? width : 1, gradientReady ? height : 1);

    QOpenGLTexture * previewTextures[] = {
        frameTexture, levelsTexture, matrixRTexture, matrixGTexture, matrixBTexture,
        gammaTexture, contrastCurveTexture, gradationYTexture, gradationRTexture,
        gradationGTexture, gradationBTexture, hueVsHueTexture, hueVsSaturationTexture,
        hueVsLumaTexture, lumaVsSaturationTexture, inLoopContrastTexture,
        shadowsHighlightsBlurTexture, shadowsHighlightsCurveTexture, vignetteMaskTexture,
        lut3dTexture, lut1dTexture, gradMatrixRTexture, gradMatrixGTexture,
        gradMatrixBTexture, gradGammaTexture, gradContrastTexture, gradientMaskTexture
    };
    for (QOpenGLTexture * texture : previewTextures)
    {
        if ( !previewProcessingTextureIsReady(texture) )
        {
            for (QOpenGLTexture * allocated : previewTextures) delete allocated;
            context.doneCurrent();
            return fail(QStringLiteral("offscreen preview texture creation/storage failed"));
        }
    }

    frameTexture->setData(QOpenGLTexture::RGBA,
                          QOpenGLTexture::UInt16,
                          packedFrame.constData());
    levelsTexture->setData(QOpenGLTexture::RGBA,
                           QOpenGLTexture::UInt16,
                           levelsBytes.constData());
    matrixRTexture->setData(QOpenGLTexture::RGBA,
                            QOpenGLTexture::UInt16,
                            matrixRBytes.constData());
    matrixGTexture->setData(QOpenGLTexture::RGBA,
                            QOpenGLTexture::UInt16,
                            matrixGBytes.constData());
    matrixBTexture->setData(QOpenGLTexture::RGBA,
                            QOpenGLTexture::UInt16,
                            matrixBBytes.constData());
    gammaTexture->setData(QOpenGLTexture::RGBA,
                          QOpenGLTexture::UInt16,
                          gammaBytes.constData());
    contrastCurveTexture->setData(QOpenGLTexture::RGBA, QOpenGLTexture::UInt16, contrastBytes.constData());
    gradationYTexture->setData(QOpenGLTexture::RGBA, QOpenGLTexture::UInt16, gradationYBytes.constData());
    gradationRTexture->setData(QOpenGLTexture::RGBA, QOpenGLTexture::UInt16, gradationRBytes.constData());
    gradationGTexture->setData(QOpenGLTexture::RGBA, QOpenGLTexture::UInt16, gradationGBytes.constData());
    gradationBTexture->setData(QOpenGLTexture::RGBA, QOpenGLTexture::UInt16, gradationBBytes.constData());
    hueVsHueTexture->setData(QOpenGLTexture::Red, QOpenGLTexture::Float32, hueVsHueBytes.constData());
    hueVsSaturationTexture->setData(QOpenGLTexture::Red, QOpenGLTexture::Float32, hueVsSaturationBytes.constData());
    hueVsLumaTexture->setData(QOpenGLTexture::Red, QOpenGLTexture::Float32, hueVsLumaBytes.constData());
    lumaVsSaturationTexture->setData(QOpenGLTexture::Red, QOpenGLTexture::Float32, lumaVsSaturationBytes.constData());
    inLoopContrastTexture->setData(QOpenGLTexture::Red, QOpenGLTexture::Float32, inLoopContrastBytes.constData());
    shadowsHighlightsBlurTexture->setData(QOpenGLTexture::RGBA,
                                          QOpenGLTexture::UInt16,
                                          shadowsHighlightsBlurBytes.constData());
    shadowsHighlightsCurveTexture->setData(QOpenGLTexture::Red,
                                           QOpenGLTexture::Float32,
                                           shadowsHighlightsCurveBytes.constData());
    const float vignetteDummy = 0.0f;
    vignetteMaskTexture->setData(QOpenGLTexture::Red, QOpenGLTexture::Float32,
                                 vignetteReady ? config.vignetteMask.constData()
                                               : reinterpret_cast<const char *>(&vignetteDummy));
    const QByteArray lutDummy(4 * static_cast<int>(sizeof(float)), '\0');
    const QByteArray lut3dBytes = lut3dActive
        ? packLutCubeRgba32F(config.lutCube, config.lutDimension * config.lutDimension * config.lutDimension)
        : lutDummy;
    const QByteArray lut1dBytes = lut1dActive
        ? packLutCubeRgba32F(config.lutCube, config.lutDimension)
        : lutDummy;
    lut3dTexture->setData(QOpenGLTexture::RGBA, QOpenGLTexture::Float32, lut3dBytes.constData());
    lut1dTexture->setData(QOpenGLTexture::RGBA, QOpenGLTexture::Float32, lut1dBytes.constData());
    gradMatrixRTexture->setData(QOpenGLTexture::RGBA, QOpenGLTexture::UInt16, gradMatrixRBytes.constData());
    gradMatrixGTexture->setData(QOpenGLTexture::RGBA, QOpenGLTexture::UInt16, gradMatrixGBytes.constData());
    gradMatrixBTexture->setData(QOpenGLTexture::RGBA, QOpenGLTexture::UInt16, gradMatrixBBytes.constData());
    gradGammaTexture->setData(QOpenGLTexture::RGBA, QOpenGLTexture::UInt16, gradGammaBytes.constData());
    gradContrastTexture->setData(QOpenGLTexture::Red, QOpenGLTexture::Float32, gradContrastBytes.constData());
    gradientMaskTexture->setData(QOpenGLTexture::Red, QOpenGLTexture::Float32, gradientMaskBytes.constData());

    if ( !fbo.bind() )
    {
        context.doneCurrent();
        return fail(QStringLiteral("offscreen preview framebuffer bind failed"));
    }
    glFunctions->glViewport(0, 0, width, height);
    glFunctions->glDisable(GL_DEPTH_TEST);
    glFunctions->glDisable(GL_BLEND);
    glFunctions->glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
    glFunctions->glClear(GL_COLOR_BUFFER_BIT);

    program.bind();
    program.setUniformValue("frameTexture", 0);
    program.setUniformValue("levelsLut", 1);
    program.setUniformValue("matrixLutR", 2);
    program.setUniformValue("matrixLutG", 3);
    program.setUniformValue("matrixLutB", 4);
    program.setUniformValue("gammaLut", 5);
    program.setUniformValue("contrastCurveLut", 6);
    program.setUniformValue("gradationLutY", 7);
    program.setUniformValue("gradationLutR", 8);
    program.setUniformValue("gradationLutG", 9);
    program.setUniformValue("gradationLutB", 10);
    program.setUniformValue("hueVsHueCurve", 11);
    program.setUniformValue("hueVsSaturationCurve", 12);
    program.setUniformValue("hueVsLumaCurve", 13);
    program.setUniformValue("lumaVsSaturationCurve", 14);
    program.setUniformValue("inLoopContrastCurve", 15);
    program.setUniformValue("shadowsHighlightsBlurTexture", 25);
    program.setUniformValue("shadowsHighlightsCurve", 26);
    program.setUniformValue("vignetteMask", 16);
    program.setUniformValue("previewApplyVignette", vignetteReady ? 1.0f : 0.0f);
    program.setUniformValue("previewVignetteStrength", static_cast<float>(config.vignetteStrength));
    program.setUniformValue("frameSize", QVector2D(static_cast<float>(width), static_cast<float>(height)));
    program.setUniformValue("lut3dTexture", 17);
    program.setUniformValue("lut1dTexture", 18);
    program.setUniformValue("previewApplyLut", lutActive ? 1.0f : 0.0f);
    program.setUniformValue("previewLut3d", lut3dActive ? 1.0f : 0.0f);
    program.setUniformValue("previewLutDimension", static_cast<float>(config.lutDimension));
    program.setUniformValue("previewLutIntensity", config.lutIntensity);
    float lutMinPixHi[3]{};
    float lutMinPixLo[3]{};
    float lutPixScale[3]{};
    for (int c = 0; c < 3; ++c)
    {
        const double minD = static_cast<double>(config.lutDomainMin[c]);
        const double maxD = static_cast<double>(config.lutDomainMax[c]);
        const double minPixD = minD * 65535.0;
        const double hiD = std::round(minPixD);
        lutMinPixHi[c] = static_cast<float>(hiD);
        lutMinPixLo[c] = static_cast<float>(minPixD - hiD);
        lutPixScale[c] = (config.lutDimension > 1 && maxD > minD)
            ? static_cast<float>(static_cast<double>(config.lutDimension - 1) / ((maxD - minD) * 65535.0))
            : 0.0f;
    }
    program.setUniformValue("previewLutDomainMinPixHi", QVector3D(lutMinPixHi[0], lutMinPixHi[1], lutMinPixHi[2]));
    program.setUniformValue("previewLutDomainMinPixLo", QVector3D(lutMinPixLo[0], lutMinPixLo[1], lutMinPixLo[2]));
    program.setUniformValue("previewLutPixScale", QVector3D(lutPixScale[0], lutPixScale[1], lutPixScale[2]));
    program.setUniformValue("previewApplyHueVs", config.applyHueVs ? 1.0f : 0.0f);
    program.setUniformValue("previewApplyInLoopContrast", config.applyInLoopContrast ? 1.0f : 0.0f);
    program.setUniformValue("previewApplyShadowsHighlights",
                            shadowsHighlightsActiveReady ? 1.0f : 0.0f);
    program.setUniformValue("previewShadowsHighlightsCurveIndexMask",
                            config.shadowsHighlightsCurveIndexMask ? 1.0f : 0.0f);
    program.setUniformValue("previewApplyAgx", config.applyAgx ? 1.0f : 0.0f);
    program.setUniformValue("previewAgxFwd0", QVector3D(config.agxForward[0], config.agxForward[1], config.agxForward[2]));
    program.setUniformValue("previewAgxFwd1", QVector3D(config.agxForward[3], config.agxForward[4], config.agxForward[5]));
    program.setUniformValue("previewAgxFwd2", QVector3D(config.agxForward[6], config.agxForward[7], config.agxForward[8]));
    program.setUniformValue("previewAgxInv0", QVector3D(config.agxInverse[0], config.agxInverse[1], config.agxInverse[2]));
    program.setUniformValue("previewAgxInv1", QVector3D(config.agxInverse[3], config.agxInverse[4], config.agxInverse[5]));
    program.setUniformValue("previewAgxInv2", QVector3D(config.agxInverse[6], config.agxInverse[7], config.agxInverse[8]));
    program.setUniformValue("previewApplyCreativeCurves", config.applyCreativeCurves ? 1.0f : 0.0f);
    program.setUniformValue("previewApplyToning", config.applyToning ? 1.0f : 0.0f);
    program.setUniformValue("previewToningGain",
                            QVector3D(config.toningGain[0], config.toningGain[1], config.toningGain[2]));
    program.setUniformValue("previewApplyVibrance", config.applyVibrance ? 1.0f : 0.0f);
    program.setUniformValue("previewVibrance", config.vibrance);
    program.setUniformValue("previewApplySaturation", config.applySaturation ? 1.0f : 0.0f);
    program.setUniformValue("previewSaturation", config.saturation);
    program.setUniformValue("previewProcessingEnabled", config.enabled ? 1.0f : 0.0f);
    program.setUniformValue("previewUseCameraMatrix", config.useCameraMatrix ? 1.0f : 0.0f);
    program.setUniformValue("previewApplyGamutCompression", config.applyGamutCompression ? 1.0f : 0.0f);
    program.setUniformValue("previewProperWbRow0",
                            QVector3D(config.properWbMatrix[0],
                                      config.properWbMatrix[1],
                                      config.properWbMatrix[2]));
    program.setUniformValue("previewProperWbRow1",
                            QVector3D(config.properWbMatrix[3],
                                      config.properWbMatrix[4],
                                      config.properWbMatrix[5]));
    program.setUniformValue("previewProperWbRow2",
                            QVector3D(config.properWbMatrix[6],
                                      config.properWbMatrix[7],
                                      config.properWbMatrix[8]));
    program.setUniformValue("previewRgbToY",
                            QVector3D(config.rgbToY[0],
                                      config.rgbToY[1],
                                      config.rgbToY[2]));
    program.setUniformValue("previewApplyHighlightRecon", config.applyHighlightReconstruction ? 1.0f : 0.0f);
    program.setUniformValue("previewHighlightReconDualIso", config.highlightReconDualIso ? 1.0f : 0.0f);
    program.setUniformValue("previewHighestGreen", static_cast<float>(config.highestGreen));
    program.setUniformValue("previewHighestGreenDiso", static_cast<float>(config.highestGreenDiso));
    program.setUniformValue("gradMatrixLutR", 19);
    program.setUniformValue("gradMatrixLutG", 20);
    program.setUniformValue("gradMatrixLutB", 21);
    program.setUniformValue("gradGammaLut", 22);
    program.setUniformValue("gradientContrastCurve", 23);
    program.setUniformValue("gradientMask", 24);
    program.setUniformValue("previewApplyGradient", gradientReady ? 1.0f : 0.0f);
    program.setUniformValue("previewApplyGradientContrast", config.applyGradientContrast ? 1.0f : 0.0f);
    program.setUniformValue("previewGradientHighestGreen", static_cast<float>(config.gradientHighestGreen));
    program.setUniformValue("previewGradientHighestGreenDiso", static_cast<float>(config.gradientHighestGreenDiso));

    frameTexture->bind(0);
    levelsTexture->bind(1);
    matrixRTexture->bind(2);
    matrixGTexture->bind(3);
    matrixBTexture->bind(4);
    gammaTexture->bind(5);
    contrastCurveTexture->bind(6);
    gradationYTexture->bind(7);
    gradationRTexture->bind(8);
    gradationGTexture->bind(9);
    gradationBTexture->bind(10);
    hueVsHueTexture->bind(11);
    hueVsSaturationTexture->bind(12);
    hueVsLumaTexture->bind(13);
    lumaVsSaturationTexture->bind(14);
    inLoopContrastTexture->bind(15);
    vignetteMaskTexture->bind(16);
    lut3dTexture->bind(17);
    lut1dTexture->bind(18);
    gradMatrixRTexture->bind(19);
    gradMatrixGTexture->bind(20);
    gradMatrixBTexture->bind(21);
    gradGammaTexture->bind(22);
    gradContrastTexture->bind(23);
    gradientMaskTexture->bind(24);
    shadowsHighlightsBlurTexture->bind(25);
    shadowsHighlightsCurveTexture->bind(26);

    const int posLoc = program.attributeLocation("position");
    const int texLoc = program.attributeLocation("texCoord");
    program.enableAttributeArray(posLoc);
    program.enableAttributeArray(texLoc);
    program.setAttributeArray(posLoc, GL_FLOAT, kQuadVertices, 2, 4 * sizeof(GLfloat));
    program.setAttributeArray(texLoc, GL_FLOAT, kQuadVertices + 2, 2, 4 * sizeof(GLfloat));
    glFunctions->glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    glFunctions->glFinish();

    QByteArray readback(static_cast<int>(width * height * 4u * sizeof(uint16_t)), Qt::Uninitialized);
    glFunctions->glReadPixels(0,
                              0,
                              width,
                              height,
                              GL_RGBA,
                              GL_UNSIGNED_SHORT,
                              readback.data());

    unpackRgb16Readback(readback, outputRgb16, width, height);

    program.disableAttributeArray(posLoc);
    program.disableAttributeArray(texLoc);
    frameTexture->release();
    levelsTexture->release();
    matrixRTexture->release();
    matrixGTexture->release();
    matrixBTexture->release();
    gammaTexture->release();
    contrastCurveTexture->release();
    gradationYTexture->release();
    gradationRTexture->release();
    gradationGTexture->release();
    gradationBTexture->release();
    hueVsHueTexture->release();
    hueVsSaturationTexture->release();
    hueVsLumaTexture->release();
    lumaVsSaturationTexture->release();
    inLoopContrastTexture->release();
    vignetteMaskTexture->release();
    lut3dTexture->release();
    lut1dTexture->release();
    gradMatrixRTexture->release();
    gradMatrixGTexture->release();
    gradMatrixBTexture->release();
    gradGammaTexture->release();
    gradContrastTexture->release();
    gradientMaskTexture->release();
    shadowsHighlightsBlurTexture->release();
    shadowsHighlightsCurveTexture->release();
    program.release();
    fbo.release();

    delete frameTexture;
    delete levelsTexture;
    delete matrixRTexture;
    delete matrixGTexture;
    delete matrixBTexture;
    delete gammaTexture;
    delete contrastCurveTexture;
    delete gradationYTexture;
    delete gradationRTexture;
    delete gradationGTexture;
    delete gradationBTexture;
    delete hueVsHueTexture;
    delete hueVsSaturationTexture;
    delete hueVsLumaTexture;
    delete lumaVsSaturationTexture;
    delete inLoopContrastTexture;
    delete vignetteMaskTexture;
    delete lut3dTexture;
    delete lut1dTexture;
    delete gradMatrixRTexture;
    delete gradMatrixGTexture;
    delete gradMatrixBTexture;
    delete gradGammaTexture;
    delete gradContrastTexture;
    delete gradientMaskTexture;
    delete shadowsHighlightsBlurTexture;
    delete shadowsHighlightsCurveTexture;
    context.doneCurrent();

    /* Spatial post-pass on the developed image, in its own GL context (the per-
     * pixel pass above has released this one). Chroma separation/blur reproduces
     * raw_processing.c:1816-1971. */
    if ( config.applyChroma )
    {
        QString chromaReason;
        QString chromaRenderer;
        if ( !applyChromaPostPassGpu(outputRgb16, width, height, config.chromaBlurRadius,
                                     &chromaReason, &chromaRenderer) )
        {
            return fail(chromaReason);
        }
        if ( rendererDescription && !chromaRenderer.isEmpty() )
        {
            *rendererDescription = chromaRenderer;
        }
    }
    if ( config.applySharpen )
    {
        QString sharpenReason;
        QString sharpenRenderer;
        if ( !applySharpenPostPassGpu(outputRgb16, width, height,
                                      config.sharpenA, config.sharpenX, config.sharpenY,
                                      &sharpenReason, &sharpenRenderer) )
        {
            return fail(sharpenReason);
        }
        if ( rendererDescription && !sharpenRenderer.isEmpty() )
        {
            *rendererDescription = sharpenRenderer;
        }
    }
    if ( config.applyMedian )
    {
        QString medianReason;
        QString medianRenderer;
        if ( !applyMedianPostPassGpu(outputRgb16, width, height,
                                     config.medianWindow, config.medianStrength,
                                     &medianReason, &medianRenderer) )
        {
            return fail(medianReason);
        }
        if ( rendererDescription && !medianRenderer.isEmpty() )
        {
            *rendererDescription = medianRenderer;
        }
    }

    if ( reason ) reason->clear();
    return true;
}

QByteArray gpuPreviewProcessingBoxBlurFragmentShaderSource(void)
{
    /* One separable box-blur pass (axis chosen by `horizontal`). Each fragment
     * sums the (2*radius+1)-tap window of EXACT integer texel values, divides by
     * the diameter with a truncating floor (matching the engine's integer
     * sum/blur_diameter), and clamps the tap coordinate to the edge. Disabled
     * channels pass the center texel through unchanged (blur_image leaves
     * do_*=0 channels untouched). Radius<=127 keeps the window sum < 2^24 so the
     * float32 accumulation is exact. */
    return QByteArrayLiteral(
        "uniform sampler2D src;\n"
        "uniform vec2 texSize;\n"
        "uniform float radius;\n"
        "uniform float horizontal;\n"
        "uniform vec3 channelMask;\n"
        "varying vec2 vTexCoord;\n"
        "void main()\n"
        "{\n"
        "    vec2 px = floor(vTexCoord * texSize);\n"
        "    float diameter = 2.0 * radius + 1.0;\n"
        "    vec3 center = floor(texture2D(src, (px + vec2(0.5)) / texSize).rgb * 65535.0 + 0.5);\n"
        "    vec3 sum = vec3(0.0);\n"
        "    for (int k = 0; k < 255; k++)\n"
        "    {\n"
        "        if (float(k) > 2.0 * radius) break;\n"
        "        /* Engine blur_image window for output j is [j-r+1, j+r+1] -- a\n"
        "         * centered box shifted right by exactly one pixel (its off-by-one\n"
        "         * quirk), clamped to the edge. Reproduce that shift here. */\n"
        "        float off = float(k) - radius + 1.0;\n"
        "        vec2 c = px;\n"
        "        if (horizontal > 0.5) c.x = clamp(px.x + off, 0.0, texSize.x - 1.0);\n"
        "        else c.y = clamp(px.y + off, 0.0, texSize.y - 1.0);\n"
        "        sum += floor(texture2D(src, (c + vec2(0.5)) / texSize).rgb * 65535.0 + 0.5);\n"
        "    }\n"
        /* A driver can approximate division with a reciprocal. At integer
         * boundaries the truncated quotient can then be one low or high.
         * Recover the CPU quotient by requiring 0 <= rest < diameter.
         * Even 65536 * 255 fits exactly in the float32 integer range. */
        "    vec3 blurred = floor(sum / diameter);\n"
        "    vec3 rest = sum - blurred * diameter;\n"
        "    blurred += step(vec3(diameter), rest) - (vec3(1.0) - step(vec3(0.0), rest));\n"
        "    vec3 outv = mix(center, blurred, channelMask);\n"
        "    gl_FragColor = vec4(outv / 65535.0, 1.0);\n"
        "}\n");
}

bool gpuPreviewProcessingApplyBoxBlurOffscreen(const uint16_t * inputRgb16,
                                               uint16_t * outputRgb16,
                                               int width,
                                               int height,
                                               int radius,
                                               bool doR,
                                               bool doG,
                                               bool doB,
                                               QString * reason,
                                               QString * rendererDescription)
{
    auto fail = [&](const QString & why) -> bool
    {
        if ( reason ) *reason = why;
        return false;
    };

    if ( !inputRgb16 || !outputRgb16 || width <= 0 || height <= 0 )
    {
        return fail(QStringLiteral("box blur input/output buffers are invalid"));
    }
    if ( radius < 0 )
    {
        return fail(QStringLiteral("box blur radius is negative"));
    }
    if ( radius > 127 )
    {
        return fail(QStringLiteral("box blur radius exceeds the float32-exact limit (127)"));
    }
    if ( radius == 0 )
    {
        std::memcpy(outputRgb16, inputRgb16,
                    static_cast<size_t>(width) * height * 3u * sizeof(uint16_t));
        if ( reason ) reason->clear();
        return true;
    }

    QOffscreenSurface surface;
    QOpenGLContext context;
    QOpenGLFunctions * glFunctions = nullptr;
    if ( !makePreviewProcessingContextCurrent(&surface, &context, &glFunctions,
                                              reason, rendererDescription) )
    {
        return false;
    }

    QOpenGLShaderProgram program;
    {
        const QByteArray vertexShader = gpuPreviewProcessingVertexShaderSource();
        const QByteArray fragmentShader = gpuPreviewProcessingBoxBlurFragmentShaderSource();
        if ( !program.addShaderFromSourceCode(QOpenGLShader::Vertex, vertexShader)
          || !program.addShaderFromSourceCode(QOpenGLShader::Fragment, fragmentShader)
          || !program.link() )
        {
            const QString log = program.log();
            context.doneCurrent();
            return fail(QStringLiteral("box blur shader setup failed: %1").arg(log));
        }
    }

    const QByteArray packedFrame = packRgb16Texture(inputRgb16, width * height);
    QOpenGLTexture * srcTexture = createFrameTexture(width, height);
    if ( !previewProcessingTextureIsReady(srcTexture) )
    {
        delete srcTexture;
        context.doneCurrent();
        return fail(QStringLiteral("box blur source texture creation/storage failed"));
    }
    srcTexture->setData(QOpenGLTexture::RGBA, QOpenGLTexture::UInt16, packedFrame.constData());

    QOpenGLFramebufferObjectFormat fboFormat;
    fboFormat.setAttachment(QOpenGLFramebufferObject::NoAttachment);
    fboFormat.setTextureTarget(GL_TEXTURE_2D);
    fboFormat.setInternalTextureFormat(GL_RGBA16);
    QOpenGLFramebufferObject fboHorizontal(width, height, fboFormat);
    QOpenGLFramebufferObject fboVertical(width, height, fboFormat);
    if ( !fboHorizontal.isValid() || !fboVertical.isValid() )
    {
        delete srcTexture;
        context.doneCurrent();
        return fail(QStringLiteral("box blur framebuffer creation failed"));
    }

    const int posLoc = program.attributeLocation("position");
    const int texLoc = program.attributeLocation("texCoord");

    auto drawPass = [&](GLuint inputTexture, QOpenGLFramebufferObject & target, float horizontal)
        -> bool
    {
        if ( !target.bind() ) return false;
        glFunctions->glViewport(0, 0, width, height);
        glFunctions->glDisable(GL_DEPTH_TEST);
        glFunctions->glDisable(GL_BLEND);
        glFunctions->glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
        glFunctions->glClear(GL_COLOR_BUFFER_BIT);
        program.bind();
        program.setUniformValue("src", 0);
        program.setUniformValue("texSize", QVector2D(static_cast<float>(width), static_cast<float>(height)));
        program.setUniformValue("radius", static_cast<float>(radius));
        program.setUniformValue("horizontal", horizontal);
        program.setUniformValue("channelMask",
                                QVector3D(doR ? 1.0f : 0.0f, doG ? 1.0f : 0.0f, doB ? 1.0f : 0.0f));
        glFunctions->glActiveTexture(GL_TEXTURE0);
        glFunctions->glBindTexture(GL_TEXTURE_2D, inputTexture);
        glFunctions->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glFunctions->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glFunctions->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glFunctions->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        program.enableAttributeArray(posLoc);
        program.enableAttributeArray(texLoc);
        program.setAttributeArray(posLoc, GL_FLOAT, kQuadVertices, 2, 4 * sizeof(GLfloat));
        program.setAttributeArray(texLoc, GL_FLOAT, kQuadVertices + 2, 2, 4 * sizeof(GLfloat));
        glFunctions->glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        glFunctions->glFinish();
        program.disableAttributeArray(posLoc);
        program.disableAttributeArray(texLoc);
        target.release();
        return true;
    };

    /* Horizontal pass into fboHorizontal, then vertical pass reading it into
     * fboVertical. The passes do NOT flip Y (unlike the main preview offscreen),
     * so readback row 0 maps to input row 0 -- the box is symmetric and the
     * edge clamp is position-dependent, so the orientation must match blur_image. */
    if ( !drawPass(srcTexture->textureId(), fboHorizontal, 1.0f)
      || !drawPass(fboHorizontal.texture(), fboVertical, 0.0f) )
    {
        program.release();
        delete srcTexture;
        context.doneCurrent();
        return fail(QStringLiteral("box blur framebuffer bind failed"));
    }

    if ( !fboVertical.bind() )
    {
        program.release();
        delete srcTexture;
        context.doneCurrent();
        return fail(QStringLiteral("box blur framebuffer readback bind failed"));
    }
    QByteArray readback(static_cast<int>(width * height * 4u * sizeof(uint16_t)), Qt::Uninitialized);
    glFunctions->glReadPixels(0, 0, width, height, GL_RGBA, GL_UNSIGNED_SHORT, readback.data());
    fboVertical.release();

    const uint16_t * pixels = reinterpret_cast<const uint16_t *>(readback.constData());
    for (int i = 0; i < width * height; ++i)
    {
        outputRgb16[i * 3 + 0] = pixels[i * 4 + 0];
        outputRgb16[i * 3 + 1] = pixels[i * 4 + 1];
        outputRgb16[i * 3 + 2] = pixels[i * 4 + 2];
    }

    program.release();
    delete srcTexture;
    context.doneCurrent();

    if ( reason ) reason->clear();
    return true;
}

namespace
{
QByteArray chromaForwardShaderSource()
{
    /* RGB -> YCbCr (JPEG transform, raw_processing.c convert_rgb_to_YCbCr_omp).
     * Each term is read from an RGBA32F LUT holding the engine's truncated-int
     * products; the 0.5 R/B terms are integer >>1 (floor(v/2)). */
    return QByteArrayLiteral(
        "uniform sampler2D src;\n"
        "uniform sampler2D fwdR;\n"
        "uniform sampler2D fwdG;\n"
        "uniform sampler2D fwdB;\n"
        "varying vec2 vTexCoord;\n"
        "vec3 chromaLut(sampler2D lut, float v)\n"
        "{\n"
        "    float i = clamp(v, 0.0, 65535.0);\n"
        "    vec2 uv = (vec2(mod(i, 256.0), floor(i / 256.0)) + vec2(0.5)) / 256.0;\n"
        "    return texture2D(lut, uv).rgb;\n"
        "}\n"
        "void main()\n"
        "{\n"
        "    vec3 rgb = floor(texture2D(src, vTexCoord).rgb * 65535.0 + 0.5);\n"
        "    vec3 fr = chromaLut(fwdR, rgb.r);\n"
        "    vec3 fg = chromaLut(fwdG, rgb.g);\n"
        "    vec3 fb = chromaLut(fwdB, rgb.b);\n"
        "    float Y  = fr.r + fg.r + fb.r;\n"
        "    float Cb = 32768.0 + fr.g + fg.g + floor(rgb.b / 2.0);\n"
        "    float Cr = 32768.0 + floor(rgb.r / 2.0) + fg.b + fb.g;\n"
        "    vec3 ycc = clamp(vec3(Y, Cb, Cr), 0.0, 65535.0);\n"
        "    gl_FragColor = vec4(ycc / 65535.0, 1.0);\n"
        "}\n");
}

QByteArray chromaInverseShaderSource()
{
    /* YCbCr -> RGB (raw_processing.c convert_YCbCr_to_rgb_omp). */
    return QByteArrayLiteral(
        "uniform sampler2D src;\n"
        "uniform sampler2D invCr;\n"
        "uniform sampler2D invCb;\n"
        "varying vec2 vTexCoord;\n"
        "vec3 chromaLut(sampler2D lut, float v)\n"
        "{\n"
        "    float i = clamp(v, 0.0, 65535.0);\n"
        "    vec2 uv = (vec2(mod(i, 256.0), floor(i / 256.0)) + vec2(0.5)) / 256.0;\n"
        "    return texture2D(lut, uv).rgb;\n"
        "}\n"
        "void main()\n"
        "{\n"
        "    vec3 ycc = floor(texture2D(src, vTexCoord).rgb * 65535.0 + 0.5);\n"
        "    vec3 icr = chromaLut(invCr, ycc.b);\n"
        "    vec3 icb = chromaLut(invCb, ycc.g);\n"
        "    float R = ycc.r + icr.r;\n"
        "    float G = ycc.r + icb.r + icr.g;\n"
        "    float B = ycc.r + icb.g;\n"
        "    gl_FragColor = vec4(clamp(vec3(R, G, B), 0.0, 65535.0) / 65535.0, 1.0);\n"
        "}\n");
}

/* 256x256 RGBA32F LUT: texel[j] = ((int)((j-bias)*cR), (int)((j-bias)*cG),
 * (int)((j-bias)*cB), 0), matching the engine cs_zone LUT build
 * ((int32)((double)j*coeff)). bias=0 forward, 32768 inverse. */
QByteArray packChromaLutRgba32F(double cR, double cG, double cB, int bias)
{
    QByteArray packed(256 * 256 * 4 * static_cast<int>(sizeof(float)), Qt::Uninitialized);
    float * dst = reinterpret_cast<float *>(packed.data());
    for (int j = 0; j < 65536; ++j)
    {
        const double d = static_cast<double>(j - bias);
        dst[j * 4 + 0] = static_cast<float>(static_cast<int>(d * cR));
        dst[j * 4 + 1] = static_cast<float>(static_cast<int>(d * cG));
        dst[j * 4 + 2] = static_cast<float>(static_cast<int>(d * cB));
        dst[j * 4 + 3] = 0.0f;
    }
    return packed;
}

QOpenGLTexture * createChromaLutTexture()
{
    QOpenGLTexture * texture = new QOpenGLTexture(QOpenGLTexture::Target2D);
    texture->setFormat(QOpenGLTexture::RGBA32F);
    texture->setSize(256, 256);
    texture->setMipLevels(1);
    texture->allocateStorage(QOpenGLTexture::RGBA, QOpenGLTexture::Float32);
    texture->setWrapMode(QOpenGLTexture::ClampToEdge);
    texture->setMinMagFilters(QOpenGLTexture::Nearest, QOpenGLTexture::Nearest);
    return texture;
}
}

static bool applyChromaPostPassGpu(uint16_t * img, int width, int height, int radius,
                                   QString * reason, QString * rendererDescription)
{
    auto fail = [&](const QString & why) -> bool { if ( reason ) *reason = why; return false; };
    if ( !img || width <= 0 || height <= 0 ) return fail(QStringLiteral("chroma post-pass invalid buffer"));

    QOffscreenSurface surface;
    QOpenGLContext context;
    QOpenGLFunctions * gl = nullptr;
    if ( !makePreviewProcessingContextCurrent(&surface, &context, &gl, reason, rendererDescription) )
        return false;

    QOpenGLShaderProgram forwardProgram, inverseProgram, blurProgram;
    const QByteArray vs = gpuPreviewProcessingVertexShaderSource();
    auto buildProg = [&](QOpenGLShaderProgram & p, const QByteArray & fs) -> bool {
        return p.addShaderFromSourceCode(QOpenGLShader::Vertex, vs)
            && p.addShaderFromSourceCode(QOpenGLShader::Fragment, fs)
            && p.link();
    };
    if ( !buildProg(forwardProgram, chromaForwardShaderSource())
      || !buildProg(inverseProgram, chromaInverseShaderSource())
      || !buildProg(blurProgram, gpuPreviewProcessingBoxBlurFragmentShaderSource()) )
    {
        context.doneCurrent();
        return fail(QStringLiteral("chroma shader setup failed"));
    }

    const QByteArray packedFrame = packRgb16Texture(img, width * height);
    QOpenGLTexture * srcTexture = createFrameTexture(width, height);
    srcTexture->setData(QOpenGLTexture::RGBA, QOpenGLTexture::UInt16, packedFrame.constData());

    QOpenGLTexture * fwdR = createChromaLutTexture();
    QOpenGLTexture * fwdG = createChromaLutTexture();
    QOpenGLTexture * fwdB = createChromaLutTexture();
    QOpenGLTexture * invCr = createChromaLutTexture();
    QOpenGLTexture * invCb = createChromaLutTexture();
    QOpenGLTexture * chromaTextures[] = { srcTexture, fwdR, fwdG, fwdB, invCr, invCb };
    for (QOpenGLTexture * texture : chromaTextures)
    {
        if ( !previewProcessingTextureIsReady(texture) )
        {
            for (QOpenGLTexture * allocated : chromaTextures) delete allocated;
            context.doneCurrent();
            return fail(QStringLiteral("chroma texture creation/storage failed"));
        }
    }
    {
        const QByteArray a = packChromaLutRgba32F(0.299, -0.168736, 0.0, 0);
        const QByteArray b = packChromaLutRgba32F(0.587, -0.331264, -0.418688, 0);
        const QByteArray c = packChromaLutRgba32F(0.114, -0.081312, 0.0, 0);
        const QByteArray d = packChromaLutRgba32F(1.402, -0.714136, 0.0, 32768);
        const QByteArray e = packChromaLutRgba32F(-0.344136, 1.772, 0.0, 32768);
        fwdR->setData(QOpenGLTexture::RGBA, QOpenGLTexture::Float32, a.constData());
        fwdG->setData(QOpenGLTexture::RGBA, QOpenGLTexture::Float32, b.constData());
        fwdB->setData(QOpenGLTexture::RGBA, QOpenGLTexture::Float32, c.constData());
        invCr->setData(QOpenGLTexture::RGBA, QOpenGLTexture::Float32, d.constData());
        invCb->setData(QOpenGLTexture::RGBA, QOpenGLTexture::Float32, e.constData());
    }

    QOpenGLFramebufferObjectFormat fmt;
    fmt.setAttachment(QOpenGLFramebufferObject::NoAttachment);
    fmt.setTextureTarget(GL_TEXTURE_2D);
    fmt.setInternalTextureFormat(GL_RGBA16);
    QOpenGLFramebufferObject fboA(width, height, fmt);
    QOpenGLFramebufferObject fboB(width, height, fmt);
    QOpenGLFramebufferObject fboC(width, height, fmt);
    if ( !fboA.isValid() || !fboB.isValid() || !fboC.isValid() )
    {
        delete srcTexture; delete fwdR; delete fwdG; delete fwdB; delete invCr; delete invCb;
        context.doneCurrent();
        return fail(QStringLiteral("chroma framebuffer creation failed"));
    }

    auto drawQuad = [&](QOpenGLShaderProgram & p) {
        const int posLoc = p.attributeLocation("position");
        const int texLoc = p.attributeLocation("texCoord");
        p.enableAttributeArray(posLoc);
        p.enableAttributeArray(texLoc);
        p.setAttributeArray(posLoc, GL_FLOAT, kQuadVertices, 2, 4 * sizeof(GLfloat));
        p.setAttributeArray(texLoc, GL_FLOAT, kQuadVertices + 2, 2, 4 * sizeof(GLfloat));
        gl->glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        gl->glFinish();
        p.disableAttributeArray(posLoc);
        p.disableAttributeArray(texLoc);
    };
    auto beginPass = [&](QOpenGLFramebufferObject & fbo) {
        fbo.bind();
        gl->glViewport(0, 0, width, height);
        gl->glDisable(GL_DEPTH_TEST); gl->glDisable(GL_BLEND);
        gl->glClearColor(0.0f, 0.0f, 0.0f, 1.0f); gl->glClear(GL_COLOR_BUFFER_BIT);
    };

    beginPass(fboA);
    forwardProgram.bind();
    forwardProgram.setUniformValue("src", 0);
    forwardProgram.setUniformValue("fwdR", 1);
    forwardProgram.setUniformValue("fwdG", 2);
    forwardProgram.setUniformValue("fwdB", 3);
    gl->glActiveTexture(GL_TEXTURE0); gl->glBindTexture(GL_TEXTURE_2D, srcTexture->textureId());
    fwdR->bind(1); fwdG->bind(2); fwdB->bind(3);
    drawQuad(forwardProgram);
    forwardProgram.release();
    fboA.release();

    GLuint ycctex = fboA.texture();
    if ( radius > 0 )
    {
        auto blurPass = [&](GLuint inTex, QOpenGLFramebufferObject & target, float horizontal) {
            beginPass(target);
            blurProgram.bind();
            blurProgram.setUniformValue("src", 0);
            blurProgram.setUniformValue("texSize", QVector2D(static_cast<float>(width), static_cast<float>(height)));
            blurProgram.setUniformValue("radius", static_cast<float>(radius));
            blurProgram.setUniformValue("horizontal", horizontal);
            blurProgram.setUniformValue("channelMask", QVector3D(0.0f, 1.0f, 1.0f));
            gl->glActiveTexture(GL_TEXTURE0); gl->glBindTexture(GL_TEXTURE_2D, inTex);
            gl->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
            gl->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
            gl->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            gl->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
            drawQuad(blurProgram);
            blurProgram.release();
            target.release();
        };
        blurPass(fboA.texture(), fboB, 1.0f);
        blurPass(fboB.texture(), fboC, 0.0f);
        ycctex = fboC.texture();
    }

    QOpenGLFramebufferObject & finalFbo = (ycctex == fboB.texture()) ? fboA : fboB;
    beginPass(finalFbo);
    inverseProgram.bind();
    inverseProgram.setUniformValue("src", 0);
    inverseProgram.setUniformValue("invCr", 1);
    inverseProgram.setUniformValue("invCb", 2);
    gl->glActiveTexture(GL_TEXTURE0); gl->glBindTexture(GL_TEXTURE_2D, ycctex);
    invCr->bind(1); invCb->bind(2);
    drawQuad(inverseProgram);
    inverseProgram.release();

    QByteArray readback(static_cast<int>(width * height * 4u * sizeof(uint16_t)), Qt::Uninitialized);
    gl->glReadPixels(0, 0, width, height, GL_RGBA, GL_UNSIGNED_SHORT, readback.data());
    finalFbo.release();

    const uint16_t * px = reinterpret_cast<const uint16_t *>(readback.constData());
    for (int i = 0; i < width * height; ++i)
    {
        img[i * 3 + 0] = px[i * 4 + 0];
        img[i * 3 + 1] = px[i * 4 + 1];
        img[i * 3 + 2] = px[i * 4 + 2];
    }

    delete srcTexture; delete fwdR; delete fwdG; delete fwdB; delete invCr; delete invCb;
    context.doneCurrent();
    if ( reason ) reason->clear();
    return true;
}

namespace
{
QByteArray sharpenShaderSource()
{
    /* Fixed 5-tap cross sharpen (raw_processing.c:1911-1915):
     * sharp = ka[center] - ky[up] - ky[down] - kx[left] - kx[right], clamped.
     * sharpLut holds (ka, kx, ky) per value. First/last column pass through; rows
     * clamp to edge. */
    return QByteArrayLiteral(
        "uniform sampler2D src;\n"
        "uniform vec2 texSize;\n"
        "uniform sampler2D sharpLut;\n"
        "varying vec2 vTexCoord;\n"
        "vec3 slut(float v)\n"
        "{\n"
        "    float i = clamp(v, 0.0, 65535.0);\n"
        "    vec2 uv = (vec2(mod(i, 256.0), floor(i / 256.0)) + vec2(0.5)) / 256.0;\n"
        "    return texture2D(sharpLut, uv).rgb;\n"
        "}\n"
        "vec3 fetch(vec2 p)\n"
        "{\n"
        "    return floor(texture2D(src, (p + vec2(0.5)) / texSize).rgb * 65535.0 + 0.5);\n"
        "}\n"
        "void main()\n"
        "{\n"
        "    vec2 px = floor(vTexCoord * texSize);\n"
        "    vec3 center = fetch(px);\n"
        "    if (px.x < 0.5 || px.x > texSize.x - 1.5)\n"
        "    {\n"
        "        gl_FragColor = vec4(center / 65535.0, 1.0);\n"
        "        return;\n"
        "    }\n"
        "    vec3 left  = fetch(vec2(px.x - 1.0, px.y));\n"
        "    vec3 right = fetch(vec2(px.x + 1.0, px.y));\n"
        "    vec3 up    = fetch(vec2(px.x, max(px.y - 1.0, 0.0)));\n"
        "    vec3 down  = fetch(vec2(px.x, min(px.y + 1.0, texSize.y - 1.0)));\n"
        "    vec3 sharp;\n"
        "    sharp.r = slut(center.r).r - slut(up.r).b - slut(down.r).b - slut(left.r).g - slut(right.r).g;\n"
        "    sharp.g = slut(center.g).r - slut(up.g).b - slut(down.g).b - slut(left.g).g - slut(right.g).g;\n"
        "    sharp.b = slut(center.b).r - slut(up.b).b - slut(down.b).b - slut(left.b).g - slut(right.b).g;\n"
        "    gl_FragColor = vec4(clamp(sharp, 0.0, 65535.0) / 65535.0, 1.0);\n"
        "}\n");
}

/* 256x256 RGBA32F LUT: texel[v] = (ka=(uint32)(v*a), kx=LIMIT16(v*x),
 * ky=LIMIT16(v*y), 0), matching processingSetSharpening. */
QByteArray packSharpenLutRgba32F(double a, double x, double y)
{
    QByteArray packed(256 * 256 * 4 * static_cast<int>(sizeof(float)), Qt::Uninitialized);
    float * dst = reinterpret_cast<float *>(packed.data());
    for (int v = 0; v < 65536; ++v)
    {
        dst[v * 4 + 0] = static_cast<float>(static_cast<uint32_t>(static_cast<double>(v) * a));
        int kxv = static_cast<int>(static_cast<double>(v) * x); kxv = kxv < 0 ? 0 : (kxv > 65535 ? 65535 : kxv);
        int kyv = static_cast<int>(static_cast<double>(v) * y); kyv = kyv < 0 ? 0 : (kyv > 65535 ? 65535 : kyv);
        dst[v * 4 + 1] = static_cast<float>(kxv);
        dst[v * 4 + 2] = static_cast<float>(kyv);
        dst[v * 4 + 3] = 0.0f;
    }
    return packed;
}
}

static bool applySharpenPostPassGpu(uint16_t * img, int width, int height,
                                    double a, double x, double y,
                                    QString * reason, QString * rendererDescription)
{
    auto fail = [&](const QString & why) -> bool { if ( reason ) *reason = why; return false; };
    if ( !img || width <= 0 || height <= 0 ) return fail(QStringLiteral("sharpen post-pass invalid buffer"));

    QOffscreenSurface surface;
    QOpenGLContext context;
    QOpenGLFunctions * gl = nullptr;
    if ( !makePreviewProcessingContextCurrent(&surface, &context, &gl, reason, rendererDescription) )
        return false;

    QOpenGLShaderProgram program;
    if ( !program.addShaderFromSourceCode(QOpenGLShader::Vertex, gpuPreviewProcessingVertexShaderSource())
      || !program.addShaderFromSourceCode(QOpenGLShader::Fragment, sharpenShaderSource())
      || !program.link() )
    {
        const QString log = program.log();
        context.doneCurrent();
        return fail(QStringLiteral("sharpen shader setup failed: %1").arg(log));
    }

    const QByteArray packedFrame = packRgb16Texture(img, width * height);
    QOpenGLTexture * srcTexture = createFrameTexture(width, height);
    srcTexture->setData(QOpenGLTexture::RGBA, QOpenGLTexture::UInt16, packedFrame.constData());
    QOpenGLTexture * sharpLut = createChromaLutTexture();
    const QByteArray lutBytes = packSharpenLutRgba32F(a, x, y);
    sharpLut->setData(QOpenGLTexture::RGBA, QOpenGLTexture::Float32, lutBytes.constData());

    QOpenGLFramebufferObjectFormat fmt;
    fmt.setAttachment(QOpenGLFramebufferObject::NoAttachment);
    fmt.setTextureTarget(GL_TEXTURE_2D);
    fmt.setInternalTextureFormat(GL_RGBA16);
    QOpenGLFramebufferObject fbo(width, height, fmt);
    if ( !fbo.isValid() )
    {
        delete srcTexture; delete sharpLut;
        context.doneCurrent();
        return fail(QStringLiteral("sharpen framebuffer creation failed"));
    }

    fbo.bind();
    gl->glViewport(0, 0, width, height);
    gl->glDisable(GL_DEPTH_TEST); gl->glDisable(GL_BLEND);
    gl->glClearColor(0.0f, 0.0f, 0.0f, 1.0f); gl->glClear(GL_COLOR_BUFFER_BIT);
    program.bind();
    program.setUniformValue("src", 0);
    program.setUniformValue("texSize", QVector2D(static_cast<float>(width), static_cast<float>(height)));
    program.setUniformValue("sharpLut", 1);
    srcTexture->bind(0);
    sharpLut->bind(1);
    const int posLoc = program.attributeLocation("position");
    const int texLoc = program.attributeLocation("texCoord");
    program.enableAttributeArray(posLoc);
    program.enableAttributeArray(texLoc);
    program.setAttributeArray(posLoc, GL_FLOAT, kQuadVertices, 2, 4 * sizeof(GLfloat));
    program.setAttributeArray(texLoc, GL_FLOAT, kQuadVertices + 2, 2, 4 * sizeof(GLfloat));
    gl->glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    gl->glFinish();
    program.disableAttributeArray(posLoc);
    program.disableAttributeArray(texLoc);

    QByteArray readback(static_cast<int>(width * height * 4u * sizeof(uint16_t)), Qt::Uninitialized);
    gl->glReadPixels(0, 0, width, height, GL_RGBA, GL_UNSIGNED_SHORT, readback.data());
    fbo.release();

    const uint16_t * px = reinterpret_cast<const uint16_t *>(readback.constData());
    for (int i = 0; i < width * height; ++i)
    {
        img[i * 3 + 0] = px[i * 4 + 0];
        img[i * 3 + 1] = px[i * 4 + 1];
        img[i * 3 + 2] = px[i * 4 + 2];
    }

    program.release();
    delete srcTexture; delete sharpLut;
    context.doneCurrent();
    if ( reason ) reason->clear();
    return true;
}

namespace
{
QByteArray medianShaderSource()
{
    /* Per-pixel square-window median (the middle order statistic, found by counting
     * so any sort order yields the same value) blended with the original by
     * strength (denoiser_2d_median.c). Window up to 5x5 (25 samples). Border pixels
     * (within window/2 of an edge) pass through. */
    return QByteArrayLiteral(
        "uniform sampler2D src;\n"
        "uniform vec2 texSize;\n"
        "uniform float windowF;\n"
        "uniform float edgeF;\n"
        "uniform float middleF;\n"
        "uniform float strengthF;\n"
        "varying vec2 vTexCoord;\n"
        "void main()\n"
        "{\n"
        "    vec2 px = floor(vTexCoord * texSize);\n"
        "    vec3 center = floor(texture2D(src, (px + vec2(0.5)) / texSize).rgb * 65535.0 + 0.5);\n"
        "    if (px.x < edgeF - 0.5 || px.x > texSize.x - edgeF - 0.5 ||\n"
        "        px.y < edgeF - 0.5 || px.y > texSize.y - edgeF - 0.5)\n"
        "    {\n"
        "        gl_FragColor = vec4(center / 65535.0, 1.0);\n"
        "        return;\n"
        "    }\n"
        "    float wr[25]; float wg[25]; float wb[25];\n"
        "    int n = 0;\n"
        "    for (int fx = 0; fx < 5; fx++)\n"
        "    {\n"
        "        if (float(fx) >= windowF) break;\n"
        "        for (int fy = 0; fy < 5; fy++)\n"
        "        {\n"
        "            if (float(fy) >= windowF) break;\n"
        "            vec2 wpx = vec2(px.x + float(fx) - edgeF, px.y + float(fy) - edgeF);\n"
        "            vec3 s = floor(texture2D(src, (wpx + vec2(0.5)) / texSize).rgb * 65535.0 + 0.5);\n"
        "            wr[n] = s.r; wg[n] = s.g; wb[n] = s.b;\n"
        "            n++;\n"
        "        }\n"
        "    }\n"
        "    int mid = int(middleF + 0.5);\n"
        "    vec3 med = vec3(0.0);\n"
        "    for (int a = 0; a < 25; a++)\n"
        "    {\n"
        "        if (a >= n) break;\n"
        "        float cand = wr[a];\n"
        "        int less = 0; int leq = 0;\n"
        "        for (int b = 0; b < 25; b++)\n"
        "        {\n"
        "            if (b >= n) break;\n"
        "            if (wr[b] < cand) less++;\n"
        "            if (wr[b] <= cand) leq++;\n"
        "        }\n"
        "        if (less <= mid && mid < leq) { med.r = cand; break; }\n"
        "    }\n"
        "    for (int a = 0; a < 25; a++)\n"
        "    {\n"
        "        if (a >= n) break;\n"
        "        float cand = wg[a];\n"
        "        int less = 0; int leq = 0;\n"
        "        for (int b = 0; b < 25; b++)\n"
        "        {\n"
        "            if (b >= n) break;\n"
        "            if (wg[b] < cand) less++;\n"
        "            if (wg[b] <= cand) leq++;\n"
        "        }\n"
        "        if (less <= mid && mid < leq) { med.g = cand; break; }\n"
        "    }\n"
        "    for (int a = 0; a < 25; a++)\n"
        "    {\n"
        "        if (a >= n) break;\n"
        "        float cand = wb[a];\n"
        "        int less = 0; int leq = 0;\n"
        "        for (int b = 0; b < 25; b++)\n"
        "        {\n"
        "            if (b >= n) break;\n"
        "            if (wb[b] < cand) less++;\n"
        "            if (wb[b] <= cand) leq++;\n"
        "        }\n"
        "        if (less <= mid && mid < leq) { med.b = cand; break; }\n"
        "    }\n"
        "    vec3 outv = floor(strengthF * med + (1.0 - strengthF) * center);\n"
        "    gl_FragColor = vec4(clamp(outv, 0.0, 65535.0) / 65535.0, 1.0);\n"
        "}\n");
}
}

static bool applyMedianPostPassGpu(uint16_t * img, int width, int height,
                                   int window, int strength,
                                   QString * reason, QString * rendererDescription)
{
    auto fail = [&](const QString & why) -> bool { if ( reason ) *reason = why; return false; };
    if ( !img || width <= 0 || height <= 0 ) return fail(QStringLiteral("median post-pass invalid buffer"));
    if ( strength > 100 ) strength = 100;
    const int winSize = window * window;
    const int edge = window / 2;
    const int middle = winSize / 2;
    if ( strength == 0 || window == 0 || width <= edge * 2 || height <= edge * 2 )
    {
        if ( reason ) reason->clear();
        return true;  /* engine no-op cases */
    }

    QOffscreenSurface surface;
    QOpenGLContext context;
    QOpenGLFunctions * gl = nullptr;
    if ( !makePreviewProcessingContextCurrent(&surface, &context, &gl, reason, rendererDescription) )
        return false;

    QOpenGLShaderProgram program;
    if ( !program.addShaderFromSourceCode(QOpenGLShader::Vertex, gpuPreviewProcessingVertexShaderSource())
      || !program.addShaderFromSourceCode(QOpenGLShader::Fragment, medianShaderSource())
      || !program.link() )
    {
        const QString log = program.log();
        context.doneCurrent();
        return fail(QStringLiteral("median shader setup failed: %1").arg(log));
    }

    const QByteArray packedFrame = packRgb16Texture(img, width * height);
    QOpenGLTexture * srcTexture = createFrameTexture(width, height);
    srcTexture->setData(QOpenGLTexture::RGBA, QOpenGLTexture::UInt16, packedFrame.constData());

    QOpenGLFramebufferObjectFormat fmt;
    fmt.setAttachment(QOpenGLFramebufferObject::NoAttachment);
    fmt.setTextureTarget(GL_TEXTURE_2D);
    fmt.setInternalTextureFormat(GL_RGBA16);
    QOpenGLFramebufferObject fbo(width, height, fmt);
    if ( !fbo.isValid() )
    {
        delete srcTexture;
        context.doneCurrent();
        return fail(QStringLiteral("median framebuffer creation failed"));
    }

    fbo.bind();
    gl->glViewport(0, 0, width, height);
    gl->glDisable(GL_DEPTH_TEST); gl->glDisable(GL_BLEND);
    gl->glClearColor(0.0f, 0.0f, 0.0f, 1.0f); gl->glClear(GL_COLOR_BUFFER_BIT);
    program.bind();
    program.setUniformValue("src", 0);
    program.setUniformValue("texSize", QVector2D(static_cast<float>(width), static_cast<float>(height)));
    program.setUniformValue("windowF", static_cast<float>(window));
    program.setUniformValue("edgeF", static_cast<float>(edge));
    program.setUniformValue("middleF", static_cast<float>(middle));
    program.setUniformValue("strengthF", static_cast<float>(strength) / 100.0f);
    srcTexture->bind(0);
    const int posLoc = program.attributeLocation("position");
    const int texLoc = program.attributeLocation("texCoord");
    program.enableAttributeArray(posLoc);
    program.enableAttributeArray(texLoc);
    program.setAttributeArray(posLoc, GL_FLOAT, kQuadVertices, 2, 4 * sizeof(GLfloat));
    program.setAttributeArray(texLoc, GL_FLOAT, kQuadVertices + 2, 2, 4 * sizeof(GLfloat));
    gl->glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    gl->glFinish();
    program.disableAttributeArray(posLoc);
    program.disableAttributeArray(texLoc);

    QByteArray readback(static_cast<int>(width * height * 4u * sizeof(uint16_t)), Qt::Uninitialized);
    gl->glReadPixels(0, 0, width, height, GL_RGBA, GL_UNSIGNED_SHORT, readback.data());
    fbo.release();

    const uint16_t * px = reinterpret_cast<const uint16_t *>(readback.constData());
    for (int i = 0; i < width * height; ++i)
    {
        img[i * 3 + 0] = px[i * 4 + 0];
        img[i * 3 + 1] = px[i * 4 + 1];
        img[i * 3 + 2] = px[i * 4 + 2];
    }

    program.release();
    delete srcTexture;
    context.doneCurrent();
    if ( reason ) reason->clear();
    return true;
}
