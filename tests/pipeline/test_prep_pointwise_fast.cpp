// CPU-LOOKASSIST-PLAYBACK-COST-1: the prep route's pointwise fast path.
//  F1  it is ADMITTED for the M16-1243 Look Assist ON stage set (levels, WB
//      matrix, full-res shadows/highlights, in-loop contrast, camera matrix +
//      gamut compression, gamma, vibrance, creative curves) and for Look Assist OFF,
//      each with AgX off and with AgX on (CPU-LOOKASSIST-AGX-FASTPATH-1: the
//      cinematic and classic Look Assist renders, and AgX's default-on LA off).
//  F2  it is BYTE-IDENTICAL (max abs diff 0, all three channels) to
//      gpuPreviewProcessingApplyCpuReference -- the reference loop, which is the
//      CUDA/GL parity oracle and never takes the fast path -- on a 1808x2268
//      synthetic frame: 16-bit (ApplyCpuReferenceTimed, and To8's 16-bit route,
//      the tier-1-off default) and fused 8-bit, at OpenMP 1 and 4. The team size
//      the pass reports is read inside its region.
//  F3  every parity-fixture stage config, each on a fresh processing object and
//      asserted to enable exactly the stages it is named for: admitted ones (AgX
//      included) match; refused ones (vignette, gradient, hue-vs, LUT) name the
//      stage, fall back to the reference loop and still match; the kill switch
//      does the same.
//  F4  opt-in (MLVAPP_PREP_POINTWISE_FAST_BENCH=1, never in CI): reference vs
//      fast on a std::thread, as the prep thread runs it, for Look Assist on with
//      AgX off and for the three AgX-on shapes. Printed, never asserted.
// No assertion here reads a duration.
#include "../common/minitest.h"

#include "mlv_pipeline_fixture.h"

#include "../../platform/qt/GpuPreviewProcessing.h"
#include "../../platform/qt/PlaybackPrepCpuRoute.h"
#include "../../platform/qt/PlaybackScaling.h"
#include "../../platform/qt/avir/avirthreadpool.h"
#include "../../src/processing/raw_processing.h"
#include "../../src/batch/WorkerThreadCount.h"

#include <QByteArray>
#include <QString>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <future>
#include <string>
#include <thread>
#include <vector>
#include <omp.h>

namespace {

/* One environment variable for one scope (unset when value is null). */
struct EnvScope
{
    EnvScope(const char * name, const char * value)
        : name(name), had(qEnvironmentVariableIsSet(name)), previous(qgetenv(name))
    {
        if (value) qputenv(name, QByteArray(value));
        else qunsetenv(name);
    }
    ~EnvScope()
    {
        if (had) qputenv(name, previous);
        else qunsetenv(name);
    }
    const char * name;
    bool had;
    QByteArray previous;
};

struct OmpThreads
{
    explicit OmpThreads(int n) : previous(omp_get_max_threads()) { omp_set_num_threads(n); }
    ~OmpThreads() { omp_set_num_threads(previous); }
    int previous;
};

/* CPU-S1-FS-SPIKE-TEAM-PARTITION-1 r3 (sol H3; adversary pass 2 A4 / pass 3 A1): the OpenMP limits a
 * test inherits from its environment. dyn-var and max-active-levels-var can be set through the API,
 * so they are pinned for the scope (dynamic off, at least one active level) and restored after.
 * OMP_THREAD_LIMIT is read once when the runtime starts and no API lifts it (unsetting the variable
 * in-process changes nothing), so a team the runtime cannot give is expected at its cap
 * (ompTeamExpected) and the caller reports that it was capped. */
struct OmpRuntimeLimitsScope
{
    OmpRuntimeLimitsScope() : dynamic(omp_get_dynamic()), levels(omp_get_max_active_levels())
    {
        omp_set_dynamic(0);
        if (levels < 1) omp_set_max_active_levels(1);
    }
    ~OmpRuntimeLimitsScope()
    {
        omp_set_dynamic(dynamic);
        omp_set_max_active_levels(levels);
    }
    int dynamic;
    int levels;
};

int ompTeamExpected(int requested)
{
    const int limit = omp_get_thread_limit();
    return (limit > 0 && limit < requested) ? limit : requested;
}

void openFixture(MlvPipelineFixture & fixture)
{
    QString error_message;
    ASSERT_TRUE(fixture.openTinyDualIso(&error_message));
    ASSERT_TRUE(fixture.loadReceipt(QStringLiteral("tests/fixtures/receipts/tiny_dual_iso_hq.marxml"), &error_message));
    ASSERT_TRUE(fixture.applyReceipt(&error_message));
}

/* A new processing object on the open clip, with the receipt applied again (which
 * also resets the clip's dual-ISO mode). */
void freshProcessing(MlvPipelineFixture & fixture)
{
    QString error_message;
    ASSERT_TRUE(fixture.resetProcessing(&error_message));
    ASSERT_TRUE(fixture.applyReceipt(&error_message));
}

/* Every unported or spatial stage off (test_playback_prep_worker.cpp configureBaseSubset). */
void configureBaseSubset(processingObject_t * processing)
{
    processing->AgX = 0;
    processingDontAllowCreativeAdjustments(processing);
    processing->highlight_reconstruction = 0;
    processing->gradient_enable = 0;
    processing->lut_on = 0;
    processing->filter_on = 0;
    processing->exr_mode = 0;
    processing->denoiserStrength = 0;
    processing->rbfDenoiserLuma = 0;
    processing->rbfDenoiserChroma = 0;
    processing->grainStrength = 0;
    processing->ca_desaturate = 0;
    processing->sharpen = 0.0;
    processing->cs_zone.use_cs = 0;
    processing->cs_zone.chroma_blur_radius = 0;
    processing->clarity = 0.0;
    processing->shadows_highlights.shadows = 0.0;
    processing->shadows_highlights.highlights = 0.0;
    processing->vignette_strength = 0;
    processingSetGamut(processing, GAMUT_Rec709);
}

/* The M16-1243 Look Assist preset (receipt 4402ae33, gui_smoke.visual_state:
 * exposure=380 contrast=55 pivot=50 shadows=-8 highlights=-43 vibrance=11
 * temperature=6485 tint=-12) through MainWindow's slider maps
 * (MainWindow.cpp on_horizontalSlider*_valueChanged). */
void applyM16LookAssistPreset(processingObject_t * p)
{
    processingAllowCreativeAdjustments(p);
    processingSetExposureStops(p, 380 / 100.0 + 1.2);
    processingSetWhiteBalance(p, 6485.0, -12 / 10.0);
    processingSetSimpleContrast(p, 55 / 100.0);
    processingSetPivot(p, 50 / 100.0);
    processingSetShadows(p, -8 * 1.5 / 100.0);
    processingSetHighlights(p, -43 * 1.5 / 100.0);
    processingSetVibrance(p, std::pow((11 + 100) / 200.0 * 2.0, std::log(3.6) / std::log(2.0)));
}

/* The M16-1243 classic Look Assist preset (r3 D1 receipt 245f23d0: exposure=380
 * contrast=15 pivot=55 shadows=12 highlights=-28 vibrance=5 temperature=6485
 * tint=-12), through the same slider maps. */
void applyM16ClassicLookAssistPreset(processingObject_t * p)
{
    processingAllowCreativeAdjustments(p);
    processingSetExposureStops(p, 380 / 100.0 + 1.2);
    processingSetWhiteBalance(p, 6485.0, -12 / 10.0);
    processingSetSimpleContrast(p, 15 / 100.0);
    processingSetPivot(p, 55 / 100.0);
    processingSetShadows(p, 12 * 1.5 / 100.0);
    processingSetHighlights(p, -28 * 1.5 / 100.0);
    processingSetVibrance(p, std::pow((5 + 100) / 200.0 * 2.0, std::log(3.6) / std::log(2.0)));
}

/* Look Assist off: the Standard profile's creative curves, every slider at its
 * neutral position, the same WB. */
void applyLookAssistOff(processingObject_t * p)
{
    processingAllowCreativeAdjustments(p);
    processingSetExposureStops(p, 0 / 100.0 + 1.2);
    processingSetSimpleContrast(p, 0.0);
    processingSetShadows(p, 0.0);
    processingSetHighlights(p, 0.0);
    processingSetVibrance(p, 1.0);
    processingSetWhiteBalance(p, 6485.0, -12 / 10.0);
}

/* Deterministic synthetic RGB16 frame: full-range ramps (every LUT index), a band
 * of clipped / black / single-channel-clipped blocks, and a dark noisy gradient
 * like the real clip (median 32/255 before the preset). */
std::vector<uint16_t> makeSyntheticFrame(int width, int height, uint32_t seed)
{
    std::vector<uint16_t> frame(static_cast<size_t>(width) * height * 3u);
    uint32_t state = seed;
    auto next = [&state]() -> uint32_t { state = state * 1664525u + 1013904223u; return state >> 8; };
    for (int y = 0; y < height; ++y)
        for (int x = 0; x < width; ++x)
        {
            uint16_t * px = frame.data() + (static_cast<size_t>(y) * width + x) * 3u;
            if (y < height / 8)
            {
                const uint32_t v = static_cast<uint32_t>((static_cast<uint64_t>(x) * 65535u) / (width - 1));
                px[0] = static_cast<uint16_t>(v);
                px[1] = static_cast<uint16_t>(65535u - v);
                px[2] = static_cast<uint16_t>((v + 21845u) & 0xFFFFu);
            }
            else if (y < height / 4)
            {
                switch ((x / 64 + y / 64) % 5)
                {
                case 0: px[0] = px[1] = px[2] = 65535; break;
                case 1: px[0] = px[1] = px[2] = 0; break;
                case 2: px[0] = static_cast<uint16_t>(next()); px[1] = 65535; px[2] = static_cast<uint16_t>(next()); break;
                case 3: px[0] = 65535; px[1] = static_cast<uint16_t>(next()); px[2] = 65535; break;
                default:
                    for (int c = 0; c < 3; ++c) px[c] = static_cast<uint16_t>(next());
                    break;
                }
            }
            else
            {
                const double base = 1500.0 + 22000.0 * (static_cast<double>(x) / width)
                                                     * (static_cast<double>(y) / height);
                const double factors[3] = { 1.05, 1.0, 0.82 };
                for (int c = 0; c < 3; ++c)
                {
                    const int noise = static_cast<int>(next() % 4097u) - 2048;
                    const int v = static_cast<int>(base * factors[c]) + noise;
                    px[c] = static_cast<uint16_t>(v < 0 ? 0 : (v > 65535 ? 65535 : v));
                }
            }
        }
    return frame;
}

/* A smooth frame-sized S/H "blur": the 8x8 block mean of the frame. Byte identity
 * does not depend on it being the engine's RBF output, only on it being the
 * same bytes for both loops. */
std::vector<uint16_t> makeBlockBlur(const std::vector<uint16_t> & frame, int width, int height)
{
    std::vector<uint16_t> blur(frame.size());
    for (int by = 0; by < height; by += 8)
        for (int bx = 0; bx < width; bx += 8)
        {
            const int ey = std::min(height, by + 8);
            const int ex = std::min(width, bx + 8);
            for (int c = 0; c < 3; ++c)
            {
                uint64_t sum = 0;
                for (int y = by; y < ey; ++y)
                    for (int x = bx; x < ex; ++x)
                        sum += frame[(static_cast<size_t>(y) * width + x) * 3u + c];
                const uint16_t mean = static_cast<uint16_t>(sum / static_cast<uint64_t>((ey - by) * (ex - bx)));
                for (int y = by; y < ey; ++y)
                    for (int x = bx; x < ex; ++x)
                        blur[(static_cast<size_t>(y) * width + x) * 3u + c] = mean;
            }
        }
    return blur;
}

void attachBlur(GpuPreviewProcessingConfig * config, const std::vector<uint16_t> & blur,
                int width, int height, bool quarter)
{
    config->shadowsHighlightsFrameStateReady = true;
    config->shadowsHighlightsFrameWidth = width;
    config->shadowsHighlightsFrameHeight = height;
    config->shadowsHighlightsBlurQuarter = quarter;
    config->shadowsHighlightsBlur = QByteArray(reinterpret_cast<const char *>(blur.data()),
                                               static_cast<int>(blur.size() * sizeof(uint16_t)));
}

GpuPreviewProcessingConfig buildConfig(MlvPipelineFixture & fixture,
                                       const std::function<void(processingObject_t *)> & setup)
{
    processingObject_t * p = fixture.processing();
    ASSERT_TRUE(p != nullptr);
    configureBaseSubset(p);
    setup(p);
    (void)fixture.renderDebayeredFrame16(0); /* settle the LUTs like the engine sweep tests */
    QString reason;
    if (!gpuPreviewProcessingIsSupported(p, &reason))
        ::minitest::fail(__FILE__, __LINE__, "config supported", reason.toStdString());
    const GpuPreviewProcessingConfig config = gpuPreviewProcessingBuildConfig(p, &reason);
    ASSERT_TRUE(config.enabled);
    return config;
}

int maxAbsDiff16(const std::vector<uint16_t> & a, const std::vector<uint16_t> & b, int * firstIndex)
{
    int worst = 0;
    *firstIndex = -1;
    for (size_t i = 0; i < a.size(); ++i)
    {
        const int d = std::abs(static_cast<int>(a[i]) - static_cast<int>(b[i]));
        if (d > 0 && *firstIndex < 0) *firstIndex = static_cast<int>(i);
        worst = std::max(worst, d);
    }
    return worst;
}

int maxAbsDiff8(const std::vector<uint8_t> & out8, const std::vector<uint16_t> & ref16, int * firstIndex)
{
    int worst = 0;
    *firstIndex = -1;
    for (size_t i = 0; i < out8.size(); ++i)
    {
        const int d = std::abs(static_cast<int>(out8[i]) - static_cast<int>(ref16[i] >> 8));
        if (d > 0 && *firstIndex < 0) *firstIndex = static_cast<int>(i);
        worst = std::max(worst, d);
    }
    return worst;
}

void failDiff(const char * file, int line, const std::string & what, const std::string & label,
              int worst, int firstIndex)
{
    ::minitest::fail(file, line, what,
                     label + " max_abs_diff=" + std::to_string(worst)
                     + " first_sample=" + std::to_string(firstIndex));
}

/* The whole contract for one config on one frame: the reference loop's output,
 * then the 16-bit Timed entry, To8's 16-bit route (tier 1 off, the default) and
 * the fused 8-bit entry, each at OpenMP 1 and 4. expectedRefusal "" = admitted. */
void checkConfig(const std::string & label, const GpuPreviewProcessingConfig & config,
                 const std::vector<uint16_t> & frame, int width, int height,
                 const char * expectedRefusal)
{
    const bool admitted = expectedRefusal[0] == '\0';
    std::vector<uint16_t> ref(frame.size(), 0);
    gpuPreviewProcessingApplyCpuReference(config, frame.data(), ref.data(), width, height);
    const bool spatial = gpuPreviewProcessingCpuHasSpatialPostPass(config);
    for (int threads : { 1, 4 })
    {
        const std::string tag = label + ".omp" + std::to_string(threads);
        const std::string threadText = std::to_string(threads);
        /* test_runtime::force_single_threaded_pipeline sets MLVAPP_FORCE_SINGLETHREAD
         * for the whole binary; the fast path's team comes from
         * mlvappEffectivePlaybackWorkerThreadCount, so MLVAPP_FORCE_THREADS picks it. */
        EnvScope single("MLVAPP_FORCE_SINGLETHREAD", nullptr);
        EnvScope forced("MLVAPP_FORCE_THREADS", threadText.c_str());
        EnvScope tier1(gpuPreviewProcessingTier1SwitchName(), "0");
        OmpRuntimeLimitsScope limits;
        OmpThreads scope(threads);
        const int team = ompTeamExpected(threads);
        if (team != threads)
            std::printf("[PREP-FAST] %s: team %d capped to %d by omp_get_thread_limit()\n", tag.c_str(), threads, team);

        GpuPreviewProcessingCpuSpans spans;
        std::vector<uint16_t> out16(frame.size(), 0);
        gpuPreviewProcessingApplyCpuReferenceTimed(config, frame.data(), out16.data(), width, height, &spans);
        if (std::string(expectedRefusal) != spans.pointwiseFastRefusal)
            ::minitest::fail(__FILE__, __LINE__, "fast-path refusal", tag + " expected=\"" + expectedRefusal
                             + "\" got=\"" + spans.pointwiseFastRefusal + "\"");
        ASSERT_EQ(admitted, spans.pointwiseFast);
        ASSERT_EQ(team, spans.pointwiseOmpThreads);
        int first = -1;
        int worst = maxAbsDiff16(out16, ref, &first);
        if (worst != 0) failDiff(__FILE__, __LINE__, "Timed 16-bit == reference", tag, worst, first);

        GpuPreviewProcessingCpuSpans spans8;
        std::vector<uint16_t> scratch(frame.size(), 0);
        std::vector<uint8_t> out8(frame.size(), 0);
        gpuPreviewProcessingApplyCpuReferenceTo8(config, frame.data(), scratch.data(), out8.data(),
                                                 width, height, &spans8);
        ASSERT_TRUE(!spans8.fused8);
        ASSERT_EQ(admitted, spans8.pointwiseFast);
        ASSERT_EQ(team, spans8.pointwiseOmpThreads);
        worst = maxAbsDiff8(out8, ref, &first);
        if (worst != 0) failDiff(__FILE__, __LINE__, "To8 16-bit route == reference >> 8", tag, worst, first);

        if (!spatial)
        {
            GpuPreviewProcessingCpuSpans spansF;
            std::vector<uint8_t> fused(frame.size(), 0);
            gpuPreviewProcessingApplyCpuReferenceTo8(config, frame.data(), nullptr, fused.data(),
                                                     width, height, &spansF);
            ASSERT_TRUE(spansF.fused8);
            ASSERT_EQ(admitted, spansF.pointwiseFast);
            ASSERT_EQ(team, spansF.pointwiseOmpThreads);
            worst = maxAbsDiff8(fused, ref, &first);
            if (worst != 0) failDiff(__FILE__, __LINE__, "fused 8-bit == reference >> 8", tag, worst, first);
        }
    }
    std::printf("[PREP-FAST] %s %dx%d refusal=\"%s\" byte-identical at omp 1,4\n",
                label.c_str(), width, height, expectedRefusal);
}

constexpr int kFullWidth = 1808;   /* M16-1243 at s1 (playback_prep processed dims) */
constexpr int kFullHeight = 2268;
constexpr int kMatrixWidth = 452;  /* the stage matrix: a quarter of each side */
constexpr int kMatrixHeight = 568;

/* Both AgX matrices have a non-zero off-diagonal, so an AgX case cannot pass by
 * the matrices being the identity. */
bool agxMatricesMixChannels(const GpuPreviewProcessingConfig & config)
{
    bool forward = false;
    bool inverse = false;
    for (int row = 0; row < 3; ++row)
        for (int col = 0; col < 3; ++col)
            if (row != col)
            {
                if (config.agxForward[row * 3 + col] != 0.0f) forward = true;
                if (config.agxInverse[row * 3 + col] != 0.0f) inverse = true;
            }
    return forward && inverse;
}

/* preset: the Look Assist slider set; agx: AgX on, as every venue Look Assist
 * render runs it (configureBaseSubset turns it off). */
GpuPreviewProcessingConfig buildLookAssistOnConfig(MlvPipelineFixture & fixture,
                                                   const std::vector<uint16_t> & blur,
                                                   int width, int height,
                                                   void (*preset)(processingObject_t *) = applyM16LookAssistPreset,
                                                   bool agx = false)
{
    GpuPreviewProcessingConfig config = buildConfig(fixture, [preset, agx](processingObject_t * p) {
        preset(p);
        if (agx) processingEnableAgX(p);
    });
    /* The stage set the venue log reports for M16-1243 LA on. */
    ASSERT_TRUE(config.applyShadowsHighlights);
    ASSERT_TRUE(config.applyInLoopContrast);
    ASSERT_TRUE(config.applyVibrance);
    ASSERT_TRUE(config.applyCreativeCurves);
    ASSERT_TRUE(config.useCameraMatrix);
    ASSERT_TRUE(config.applyGamutCompression);
    ASSERT_EQ(agx, config.applyAgx);
    if (agx) ASSERT_TRUE(agxMatricesMixChannels(config));
    ASSERT_TRUE(!config.applyVignette && !config.applyGradient && !config.applyGradientContrast
                && !config.applyLut && !config.applyHighlightReconstruction && !config.applyHueVs
                && !config.applySaturation && !config.applyToning);
    ASSERT_TRUE(!gpuPreviewProcessingCpuHasSpatialPostPass(config));
    attachBlur(&config, blur, width, height, false);
    ASSERT_EQ(static_cast<uint32_t>(GpuPreviewCpuStageShadowsHighlights),
              gpuPreviewProcessingCpuStageMask(config));
    return config;
}

/* The optional stages one stage-matrix case may turn on: the config's stage flags,
 * plus the settings the base subset does not reset (camera matrix, gamut, WB,
 * exposure, the dual-ISO switch the HL-recon cases flip). A case's mask must equal
 * the stages it is named for, so no setting from another case rides along. */
enum CaseStage : uint32_t
{
    kStageCreative       = 1u << 0,
    kStageToning         = 1u << 1,
    kStageSaturation     = 1u << 2,
    kStageVibrance       = 1u << 3,
    kStageInLoopContrast = 1u << 4,
    kStageHueVs          = 1u << 5,
    kStageAgx            = 1u << 6,
    kStageVignette       = 1u << 7,
    kStageShadowsHighlights = 1u << 8,
    kStageLut            = 1u << 9,
    kStageHighlightRecon = 1u << 10,
    kStageGradient       = 1u << 11,
    kStageChroma         = 1u << 12,
    kStageSharpen        = 1u << 13,
    kStageMedian         = 1u << 14,
    kStageNoCameraMatrix = 1u << 15,
    kStageNoGamutCompression = 1u << 16,   /* camera matrix on, compression off (exr_mode) */
    kStageGamut          = 1u << 17,       /* not Rec709 */
    kStageWb             = 1u << 18,       /* kelvin or tint off the receipt's */
    kStageExposure       = 1u << 19,       /* exposure off the receipt's */
    kStageDualIsoOff     = 1u << 20        /* the receipt's dual ISO switched off */
};

const char * const kCaseStageNames[] = {
    "creative", "toning", "saturation", "vibrance", "in_loop_contrast", "hue_vs", "agx",
    "vignette", "shadows_highlights", "lut", "highlight_recon", "gradient", "chroma",
    "sharpen", "median", "no_camera_matrix", "no_gamut_compression", "gamut", "wb",
    "exposure", "dual_iso_off"
};

std::string caseStageText(uint32_t mask)
{
    std::string text;
    for (size_t bit = 0; bit < sizeof(kCaseStageNames) / sizeof(kCaseStageNames[0]); ++bit)
        if (mask & (1u << bit))
            text += (text.empty() ? "" : "|") + std::string(kCaseStageNames[bit]);
    return text.empty() ? "none" : text;
}

/* The receipt's settings on a freshly opened fixture, before any case touches it. */
struct ReceiptBaseline
{
    double kelvin = 0.0;
    double tint = 0.0;
    double exposure = 0.0;
    bool dualIso = false;
};

ReceiptBaseline captureBaseline(const processingObject_t * p)
{
    ReceiptBaseline baseline;
    baseline.kelvin = p->kelvin;
    baseline.tint = p->wb_tint;
    baseline.exposure = p->exposure_stops;
    baseline.dualIso = p->dual_iso != nullptr && *p->dual_iso != 0;
    return baseline;
}

uint32_t caseStageMask(const GpuPreviewProcessingConfig & c, const processingObject_t * p,
                       const ReceiptBaseline & baseline)
{
    uint32_t mask = 0;
    if (c.applyCreativeCurves) mask |= kStageCreative;
    if (c.applyToning) mask |= kStageToning;
    if (c.applySaturation) mask |= kStageSaturation;
    if (c.applyVibrance) mask |= kStageVibrance;
    if (c.applyInLoopContrast) mask |= kStageInLoopContrast;
    if (c.applyHueVs) mask |= kStageHueVs;
    if (c.applyAgx) mask |= kStageAgx;
    if (c.applyVignette) mask |= kStageVignette;
    if (c.applyShadowsHighlights) mask |= kStageShadowsHighlights;
    if (c.applyLut) mask |= kStageLut;
    if (c.applyHighlightReconstruction) mask |= kStageHighlightRecon;
    if (c.applyGradient) mask |= kStageGradient;
    if (c.applyChroma) mask |= kStageChroma;
    if (c.applySharpen) mask |= kStageSharpen;
    if (c.applyMedian) mask |= kStageMedian;
    if (!c.useCameraMatrix) mask |= kStageNoCameraMatrix;
    if (c.useCameraMatrix && !c.applyGamutCompression) mask |= kStageNoGamutCompression;
    if (p->colour_gamut != GAMUT_Rec709) mask |= kStageGamut;
    if (p->kelvin != baseline.kelvin || p->wb_tint != baseline.tint) mask |= kStageWb;
    if (p->exposure_stops != baseline.exposure) mask |= kStageExposure;
    if (baseline.dualIso && !c.highlightReconDualIso) mask |= kStageDualIsoOff;
    return mask;
}

} // namespace

TEST(PrepPointwiseFast, LookAssistOnAndOffAreAdmittedAndByteIdenticalAtFullSize)
{
    MlvPipelineFixture fixture;
    openFixture(fixture);
    const std::vector<uint16_t> frame = makeSyntheticFrame(kFullWidth, kFullHeight, 0x1243u);
    const std::vector<uint16_t> blur = makeBlockBlur(frame, kFullWidth, kFullHeight);

    const GpuPreviewProcessingConfig laOn = buildLookAssistOnConfig(fixture, blur, kFullWidth, kFullHeight);
    ASSERT_EQ(std::string(""), std::string(gpuPreviewProcessingPointwiseFastRefusal(laOn)));
    checkConfig("m16_la_on", laOn, frame, kFullWidth, kFullHeight, "");

    /* The engine's other S/H mode: the curve indexed by the blur's first channel. */
    GpuPreviewProcessingConfig laOnIndexMask = laOn;
    laOnIndexMask.shadowsHighlightsCurveIndexMask = !laOn.shadowsHighlightsCurveIndexMask;
    checkConfig("m16_la_on.sh_index_mask_flipped", laOnIndexMask, frame, kFullWidth, kFullHeight, "");

    /* Look Assist off, on a fresh fixture (the preset's contrast and vibrance stay
     * on a processing object). */
    MlvPipelineFixture offFixture;
    openFixture(offFixture);
    const GpuPreviewProcessingConfig laOff = buildConfig(offFixture, applyLookAssistOff);
    ASSERT_TRUE(!laOff.applyShadowsHighlights && !laOff.applyInLoopContrast && !laOff.applyVibrance);
    ASSERT_EQ(std::string(""), std::string(gpuPreviewProcessingPointwiseFastRefusal(laOff)));
    checkConfig("m16_la_off", laOff, frame, kFullWidth, kFullHeight, "");
}

/* CPU-S1-PACE-NEXT-LEVER-1 (Part B): with tier 1 off the CPU prep route's 16-bit buffer is
 * the workspace's persistent scratch (never zero-filled) instead of a per-frame
 * value-initialised vector. Pinned: for every config that reaches the unfused 16-bit pass
 * (disabled, enabled without and with a spatial post-pass, the Look Assist pointwise
 * subset), at the s1 size and an odd size, out8 from a scratch PRE-FILLED with 0xA5A5 is
 * byte-identical to out8 from the old zeroed buffer, and the route wrote that scratch. */
TEST(PrepPointwiseFast, Tier1OffWorkspaceScratchIsByteIdenticalWhenPoisoned)
{
    EnvScope tier1(gpuPreviewProcessingTier1SwitchName(), "0");
    ASSERT_TRUE(!gpuPreviewProcessingTier1Enabled());

    MlvPipelineFixture offFixture;
    openFixture(offFixture);
    const GpuPreviewProcessingConfig enabledPointwise = buildConfig(offFixture, applyLookAssistOff);
    ASSERT_TRUE(enabledPointwise.enabled);
    ASSERT_TRUE(!gpuPreviewProcessingCpuHasSpatialPostPass(enabledPointwise));

    MlvPipelineFixture sharpenFixture;
    openFixture(sharpenFixture);
    const GpuPreviewProcessingConfig enabledSpatial = buildConfig(sharpenFixture, [](processingObject_t * p) {
        applyLookAssistOff(p);
        processingSetSharpening(p, 0.5);
    });
    ASSERT_TRUE(gpuPreviewProcessingCpuHasSpatialPostPass(enabledSpatial));

    GpuPreviewProcessingConfig disabled = enabledPointwise;
    disabled.enabled = false;

    struct Size { int w; int h; };
    for (const Size size : { Size{ kFullWidth, kFullHeight }, Size{ 1809, 1133 } })
    {
        const std::vector<uint16_t> frame = makeSyntheticFrame(size.w, size.h, 0x5A5Au + size.w);
        const std::vector<uint16_t> blur = makeBlockBlur(frame, size.w, size.h);
        MlvPipelineFixture laFixture;
        openFixture(laFixture);
        const GpuPreviewProcessingConfig lookAssist = buildLookAssistOnConfig(laFixture, blur, size.w, size.h);
        const struct { const char * label; const GpuPreviewProcessingConfig * config; } cases[] = {
            { "disabled", &disabled },
            { "enabled_pointwise", &enabledPointwise },
            { "enabled_spatial_sharpen", &enabledSpatial },
            { "look_assist_cinematic_pointwise", &lookAssist },
        };
        const size_t words = static_cast<size_t>(size.w) * static_cast<size_t>(size.h) * 3u;
        for (const auto & c : cases)
        {
            const std::string label = std::string(c.label) + "." + std::to_string(size.w) + "x" + std::to_string(size.h);
            /* The old per-frame buffer: value-initialised. */
            std::vector<uint16_t> zeroed(words, 0);
            std::vector<uint8_t> oracle8(words, 0);
            gpuPreviewProcessingApplyCpuReferenceTo8(*c.config, frame.data(), zeroed.data(), oracle8.data(),
                                                     size.w, size.h, nullptr);

            PlaybackPrepCpuWorkspace workspace;
            uint16_t * poisoned = workspace.scratch16(size.w, size.h);
            ASSERT_TRUE(poisoned != nullptr);
            std::fill(poisoned, poisoned + words, static_cast<uint16_t>(0xA5A5));
            std::vector<uint8_t> out8;
            const PlaybackPrepCpuRouteResult route =
                playbackPrepCpuRouteRun(workspace, *c.config, 1, frame.data(), size.w, size.h,
                                        PlaybackPrepReducedDecision(), &out8);
            ASSERT_EQ(1, route.reducedFactor);
            ASSERT_TRUE(!route.spans.fused8);
            /* The route used the workspace scratch (same buffer, no reallocation) ... */
            ASSERT_EQ(1u, static_cast<unsigned>(workspace.scratch16Allocations()));
            ASSERT_TRUE(workspace.scratch16(size.w, size.h) == poisoned);
            if (std::all_of(poisoned, poisoned + words, [](uint16_t v) { return v == 0xA5A5; }))
                ::minitest::fail(__FILE__, __LINE__, "route wrote the workspace scratch", label);
            /* ... and no stage read a word before writing it. */
            ASSERT_EQ(oracle8.size(), out8.size());
            if (out8 != oracle8)
            {
                size_t first = 0;
                while (first < out8.size() && out8[first] == oracle8[first]) ++first;
                ::minitest::fail(__FILE__, __LINE__, "poisoned scratch out8 == zeroed buffer out8",
                                 label + " first_byte=" + std::to_string(first));
            }
            std::printf("[PREP-SCRATCH] %s byte-identical with a 0xA5A5 scratch\n", label.c_str());
        }
    }
}

/* CPU-S1-PACE-NEXT-LEVER-1 r3: the playing route's 8-bit buffer is recycled through a
 * PlaybackPrepRgb8Pool (prep thread takes, GUI thread gives back after the present), the
 * hand-off MainWindow::buildPlaybackPrepResult / onPlaybackPrepResultReady run. Pinned, for
 * tier 1 off and on, the full-size configs (disabled, pointwise, sharpen post-pass, Look Assist
 * pointwise subset) and the x2 reduced path: over six frames (two alternating inputs) the route
 * allocates out8 ONCE, and every frame -- developed into a recycled buffer pre-filled with 0xA5
 * -- is byte-identical to the same frame developed into a fresh vector (the r2 behaviour). */
TEST(PrepPointwiseFast, CpuRouteRecycledOut8IsByteIdenticalWhenPoisoned)
{
    MlvPipelineFixture offFixture;
    openFixture(offFixture);
    const GpuPreviewProcessingConfig enabledPointwise = buildConfig(offFixture, applyLookAssistOff);
    ASSERT_TRUE(enabledPointwise.enabled);
    MlvPipelineFixture sharpenFixture;
    openFixture(sharpenFixture);
    const GpuPreviewProcessingConfig enabledSpatial = buildConfig(sharpenFixture, [](processingObject_t * p) {
        applyLookAssistOff(p);
        processingSetSharpening(p, 0.5);
    });
    ASSERT_TRUE(gpuPreviewProcessingCpuHasSpatialPostPass(enabledSpatial));
    GpuPreviewProcessingConfig disabled = enabledPointwise;
    disabled.enabled = false;

    const int w = kFullWidth;
    const int h = kFullHeight;
    const std::vector<uint16_t> frames[2] = { makeSyntheticFrame(w, h, 0x7101u), makeSyntheticFrame(w, h, 0x7202u) };
    const std::vector<uint16_t> blur = makeBlockBlur(frames[0], w, h);
    MlvPipelineFixture laFixture;
    openFixture(laFixture);
    const GpuPreviewProcessingConfig lookAssist = buildLookAssistOnConfig(laFixture, blur, w, h);

    PlaybackPrepReducedDecision full;
    PlaybackPrepReducedDecision x2;
    x2.factor = 2;
    x2.residual = 2;
    const struct { const char * label; const GpuPreviewProcessingConfig * config; const PlaybackPrepReducedDecision * decision; } cases[] = {
        { "disabled", &disabled, &full },
        { "enabled_pointwise", &enabledPointwise, &full },
        { "enabled_spatial_sharpen", &enabledSpatial, &full },
        { "look_assist_cinematic_pointwise", &lookAssist, &full },
        { "enabled_pointwise_x2", &enabledPointwise, &x2 },
    };
    for (const char * tier1Value : { "0", static_cast<const char *>(nullptr), "1" })
    {
        EnvScope tier1(gpuPreviewProcessingTier1SwitchName(), tier1Value);
        const bool expectedOn = (tier1Value == nullptr || std::strcmp(tier1Value, "0") != 0);
        ASSERT_EQ(expectedOn, gpuPreviewProcessingTier1Enabled());
        for (const auto & c : cases)
        {
            const std::string label = std::string(c.label) + (expectedOn ? ".tier1_on" : ".tier1_off");
            PlaybackPrepRgb8Pool pool;
            pool.open(1);   /* r4: a playing span */
            PlaybackPrepCpuWorkspace workspace;
            int allocations = 0;
            const int kFrames = 6;
            for (int f = 0; f < kFrames; ++f)
            {
                const std::vector<uint16_t> & frame = frames[f % 2];
                /* The oracle: the same frame into a fresh vector on a fresh workspace (r2). */
                PlaybackPrepCpuWorkspace oracleWorkspace;
                std::vector<uint8_t> oracle8;
                const PlaybackPrepCpuRouteResult oracleRoute =
                    playbackPrepCpuRouteRun(oracleWorkspace, *c.config, 1, frame.data(), w, h, *c.decision, &oracle8);
                ASSERT_TRUE(oracleRoute.out8Allocated);

                /* Prep thread: take, develop, hand off (moved into the result). */
                std::vector<uint8_t> out8 = pool.take();
                const PlaybackPrepCpuRouteResult route =
                    playbackPrepCpuRouteRun(workspace, *c.config, 1, frame.data(), w, h, *c.decision, &out8);
                ASSERT_EQ(oracleRoute.reducedFactor, route.reducedFactor);
                if (route.out8Allocated) ++allocations;
                if (out8 != oracle8)
                {
                    size_t first = 0;
                    while (first < out8.size() && first < oracle8.size() && out8[first] == oracle8[first]) ++first;
                    ::minitest::fail(__FILE__, __LINE__, "recycled out8 == fresh out8",
                                     label + " frame=" + std::to_string(f) + " first_byte=" + std::to_string(first)
                                     + " size=" + std::to_string(out8.size()) + "/" + std::to_string(oracle8.size()));
                }
                std::vector<uint8_t> handedOff = std::move(out8);
                /* GUI thread after the present: stale bytes, then back to the pool. */
                std::fill(handedOff.begin(), handedOff.end(), static_cast<uint8_t>(0xA5));
                pool.give(std::move(handedOff), 1);   /* one playing generation */
            }
            if (allocations != 1)
                ::minitest::fail(__FILE__, __LINE__, "out8 allocated once over six frames",
                                 label + " allocations=" + std::to_string(allocations));
            ASSERT_EQ(1u, static_cast<unsigned>(pool.held()));
            ASSERT_EQ(1u, static_cast<unsigned>(pool.takeMisses()));
            ASSERT_EQ(static_cast<unsigned>(kFrames - 1), static_cast<unsigned>(pool.takeHits()));
            std::printf("[PREP-OUT8-POOL] %s allocations=%d over %d frames, byte-identical\n",
                        label.c_str(), allocations, kFrames);
        }
    }
}

/* Adversary A3 on e7e5271e: with no input the route develops nothing; a recycled out8 (stale bytes)
 * must come back as the zeroed buffer a fresh vector was, never as the previous frame. */
TEST(PrepPointwiseFast, CpuRouteNullInputZeroesARecycledOut8)
{
    MlvPipelineFixture offFixture;
    openFixture(offFixture);
    const GpuPreviewProcessingConfig config = buildConfig(offFixture, applyLookAssistOff);
    PlaybackPrepCpuWorkspace workspace;
    for (const auto & dims : { std::pair<int, int>{ 1, 1 }, std::pair<int, int>{ 64, 32 } })
    {
        std::vector<uint8_t> out8(static_cast<size_t>(dims.first) * dims.second * 3u, static_cast<uint8_t>(0xA5));
        const PlaybackPrepCpuRouteResult route =
            playbackPrepCpuRouteRun(workspace, config, 1, nullptr, dims.first, dims.second, PlaybackPrepReducedDecision(), &out8);
        ASSERT_TRUE(!route.out8Allocated);
        ASSERT_EQ(static_cast<size_t>(dims.first) * dims.second * 3u, out8.size());
        if (!std::all_of(out8.begin(), out8.end(), [](uint8_t v) { return v == 0; }))
            ::minitest::fail(__FILE__, __LINE__, "null input leaves a zeroed out8",
                             std::to_string(dims.first) + "x" + std::to_string(dims.second));
    }
}

/* Adversary A1 on c76e4457 (major), kept under r4's generation-keyed pool: freeActiveMlvObjectAfterLifecycleBarrier
 * cleared the pool, then clearPresentationForClipOpen's invalidation gave the queued result's 12.3 MB buffer
 * back into it. r4 (Dot B1; adversary A1/A2 on ebe2c4aa): the pool recycles only between open(play-start
 * generation) and clear(); a give from before the play-start is freed; take() changes nothing; the floor
 * never goes down. */
TEST(PrepPointwiseFast, Rgb8PoolGiveBelowTheClearFloorIsFreed)
{
    PlaybackPrepRgb8Pool pool;
    pool.give(std::vector<uint8_t>(64), 7);         /* before any play-start: closed */
    ASSERT_EQ(0u, static_cast<unsigned>(pool.held()));
    pool.open(7);                                   /* play-start at generation 7 */
    pool.give(std::vector<uint8_t>(64), 7);
    ASSERT_EQ(1u, static_cast<unsigned>(pool.held()));
    pool.clear(8);                                  /* stop at generation 8: closed, floor 9 */
    ASSERT_EQ(0u, static_cast<unsigned>(pool.held()));
    pool.give(std::vector<uint8_t>(12301632u), 7);  /* the late give of a task admitted at 7 */
    pool.give(std::vector<uint8_t>(64), 8);         /* a task at the stop's own generation */
    ASSERT_TRUE(pool.take().capacity() == 0);       /* take() does not reopen anything */
    pool.give(std::vector<uint8_t>(64), 9);         /* a paused seek at 9 */
    ASSERT_EQ(0u, static_cast<unsigned>(pool.held()));
    pool.open(10);                                  /* play-start bumped to 10 */
    pool.give(std::vector<uint8_t>(64), 9);         /* the paused frame, given back after the start */
    ASSERT_EQ(0u, static_cast<unsigned>(pool.held()));
    pool.give(std::vector<uint8_t>(64), 11);        /* a mid-play bump (scale change) recycles */
    ASSERT_EQ(1u, static_cast<unsigned>(pool.held()));
    pool.clear(3);                                  /* an older generation never lowers the floor */
    pool.open(5);
    pool.give(std::vector<uint8_t>(64), 9);
    ASSERT_EQ(0u, static_cast<unsigned>(pool.held()));
    pool.give(std::vector<uint8_t>(64), 10);
    ASSERT_EQ(1u, static_cast<unsigned>(pool.held()));
    pool.clear(UINT64_MAX);                         /* saturates, no wrap to floor 0 */
    pool.give(std::vector<uint8_t>(64), UINT64_MAX);
    ASSERT_EQ(0u, static_cast<unsigned>(pool.held()));
}

/* r4 (adversary A1 on ebe2c4aa): a frame admitted before a play-start (paused seek, or an in-flight task
 * across the last stop) and given back after the open, on another thread, is never held. */
TEST(PrepPointwiseFast, Rgb8PoolPrePlayStartTaskGivenAfterOpenIsFreed)
{
    PlaybackPrepRgb8Pool pool;
    pool.clear(8);                                   /* stop at 8 */
    std::promise<void> opened;
    std::future<void> openedF = opened.get_future();
    std::thread worker([&]() {
        const uint64_t pausedGeneration = 9;         /* admitted during the paused seek */
        std::vector<uint8_t> out8(12301632u, static_cast<uint8_t>(0x5A));
        openedF.wait();                              /* parked across the play-start */
        pool.give(std::move(out8), pausedGeneration);
    });
    pool.open(10);                                   /* play-start bumped to 10 */
    opened.set_value();
    worker.join();
    ASSERT_EQ(0u, static_cast<unsigned>(pool.held()));
    pool.give(std::vector<uint8_t>(64), 10);         /* the playing span's own frame recycles */
    ASSERT_EQ(1u, static_cast<unsigned>(pool.held()));
}
/* r4: the same schedule as Rgb8PoolTaskParkedAcrossStopClearRetainsNothing, every order of the old task's
 * take/give against the clear (take before or after it, give after it; then give before it), on real threads. */
TEST(PrepPointwiseFast, Rgb8PoolEveryOrderOfOldTaskAndClearRetainsNothing)
{
    const uint64_t g = 7;
    for (int order = 0; order < 2; ++order)
    {
        PlaybackPrepRgb8Pool pool;
        pool.open(g);
        pool.give(std::vector<uint8_t>(4096), g);
        pool.give(std::vector<uint8_t>(2048), g);
        std::promise<void> tookP, cleared, gaveP;
        std::future<void> tookF = tookP.get_future(), clearedF = cleared.get_future(), gaveF = gaveP.get_future();
        std::thread worker([&]() {
            if (order == 1) clearedF.wait();          /* 1: take after the clear */
            std::vector<uint8_t> out8 = pool.take();
            out8.assign(4096, static_cast<uint8_t>(0x5A));
            tookP.set_value();
            if (order == 0) clearedF.wait();          /* 0: take before, give after */
            pool.give(std::move(out8), g);
            gaveP.set_value();
        });
        if (order == 0) tookF.wait();
        pool.clear(g + 1);
        cleared.set_value();
        gaveF.wait();
        worker.join();
        if (pool.held() != 0)
            ::minitest::fail(__FILE__, __LINE__, "no buffer retained", "order=" + std::to_string(order));
    }
    /* give before the clear: the clear frees it */
    PlaybackPrepRgb8Pool pool;
    pool.open(g);
    std::thread worker([&]() { std::vector<uint8_t> out8 = pool.take(); out8.assign(64, 0); pool.give(std::move(out8), g); });
    worker.join();
    ASSERT_EQ(1u, static_cast<unsigned>(pool.held()));
    pool.clear(g + 1);
    ASSERT_EQ(0u, static_cast<unsigned>(pool.held()));
}
/* CPU-S1-PACE-NEXT-LEVER-1 r4 (Dot B1 / adversary A1 on 391464de, major): a worker admitted at
 * generation g, parked before take(), resumes after play-stop's clear(); take() reopened the pool
 * and the generation-drop give() kept 12,301,632 bytes after the drain. Deterministic barrier
 * schedule on a real second thread (promises, no sleeps). */
TEST(PrepPointwiseFast, Rgb8PoolTaskParkedAcrossStopClearRetainsNothing)
{
    const size_t kFrameBytes = 12301632u;   /* 1808 x 2268 x 3 */
    const uint64_t g = 7;                    /* the playing generation the task was admitted at */
    PlaybackPrepRgb8Pool pool;
    pool.open(g);                                     /* play-start at g */
    pool.give(std::vector<uint8_t>(kFrameBytes), g);   /* a presented frame at g recycled */
    ASSERT_EQ(1u, static_cast<unsigned>(pool.held()));

    std::promise<void> admitted, resume, done;
    std::future<void> admittedF = admitted.get_future();
    std::future<void> resumeF = resume.get_future();
    std::future<void> doneF = done.get_future();
    std::thread worker([&]() {
        const uint64_t taskGeneration = g;   /* passed the generation check at g */
        admitted.set_value();
        resumeF.wait();                       /* parked before take() */
        std::vector<uint8_t> out8 = pool.take();
        out8.assign(kFrameBytes, static_cast<uint8_t>(0x5A));   /* the build */
        pool.give(std::move(out8), taskGeneration);   /* the generation-drop give */
        done.set_value();
    });
    admittedF.wait();
    /* play-stop: invalidate bumps g -> g+1, then the clear */
    pool.clear(g + 1);
    resume.set_value();
    doneF.wait();
    worker.join();                             /* drain complete */
    if (pool.held() != 0)
        ::minitest::fail(__FILE__, __LINE__, "no buffer retained after stop + drain",
                         "held=" + std::to_string(pool.held()));

    /* Next playback (play-start bumps to g+2): legitimate reuse still hits. */
    pool.open(g + 2);
    std::vector<uint8_t> first = pool.take();
    first.assign(kFrameBytes, 0);
    pool.give(std::move(first), g + 2);
    ASSERT_EQ(1u, static_cast<unsigned>(pool.held()));
    const uint64_t hitsBefore = pool.takeHits();
    const std::vector<uint8_t> reused = pool.take();
    ASSERT_TRUE(reused.capacity() >= kFrameBytes);
    ASSERT_EQ(static_cast<unsigned>(hitsBefore + 1), static_cast<unsigned>(pool.takeHits()));
}

/* r4, adversary A1 on ebe2c4aa (major): after play-stop at generation 8 (floor 9), a paused seek bumped the
 * generation to 9 and the paused GPU16 result's 12,301,632-byte buffer, given back at 9, was held while
 * stopped. A stopped pool holds nothing. */
TEST(PrepPointwiseFast, Rgb8PoolPausedFrameAfterStopIsNotHeld)
{
    PlaybackPrepRgb8Pool pool;
    pool.clear(8);                                    /* play-stop at generation 8 */
    pool.give(std::vector<uint8_t>(12301632u), 9);    /* paused seek: generation 9, its presented give */
    pool.give(std::vector<uint8_t>(12301632u), 10);   /* another paused seek */
    if (pool.held() != 0)
        ::minitest::fail(__FILE__, __LINE__, "a stopped pool holds no paused frame's buffer",
                         "held=" + std::to_string(pool.held()));
}

/* r4, adversary A2 on ebe2c4aa (minor): clear(UINT64_MAX) saturated the floor at UINT64_MAX and a give at
 * UINT64_MAX was held. */
TEST(PrepPointwiseFast, Rgb8PoolMaxGenerationClearHoldsNothing)
{
    PlaybackPrepRgb8Pool pool;
    pool.clear(UINT64_MAX);
    pool.give(std::vector<uint8_t>(64), UINT64_MAX);
    if (pool.held() != 0)
        ::minitest::fail(__FILE__, __LINE__, "nothing held after clear(UINT64_MAX)", "held=" + std::to_string(pool.held()));
}

/* The pool itself: bounded, largest-capacity first, empty buffers never held, clear() frees. */
TEST(PrepPointwiseFast, Rgb8PoolIsBoundedAndHandsBackTheLargest)
{
    PlaybackPrepRgb8Pool pool;
    pool.open(1);
    ASSERT_TRUE(pool.take().capacity() == 0);
    pool.give(std::vector<uint8_t>(), 1);
    ASSERT_EQ(0u, static_cast<unsigned>(pool.held()));
    pool.give(std::vector<uint8_t>(16), 1);
    pool.give(std::vector<uint8_t>(64), 1);
    pool.give(std::vector<uint8_t>(32), 1);
    ASSERT_EQ(static_cast<unsigned>(PlaybackPrepRgb8Pool::kMaxHeld), static_cast<unsigned>(pool.held()));
    const std::vector<uint8_t> a = pool.take();
    ASSERT_TRUE(a.capacity() >= 64u);
    ASSERT_EQ(1u, static_cast<unsigned>(pool.held()));
    pool.clear(1);
    ASSERT_EQ(0u, static_cast<unsigned>(pool.held()));
    ASSERT_TRUE(pool.take().capacity() == 0);
}

/* CPU-LOOKASSIST-AGX-FASTPATH-1: the shapes every committed M16-1243 CPU venue leg
 * renders. AgX is on by default (raw_processing.c initProcessingObject) and in
 * both Look Assist flavours, so these are the configs the prep worker actually
 * sees; each is on a fresh fixture so no slider from another shape rides along. */
TEST(PrepPointwiseFast, AgxOnLookAssistShapesAreAdmittedAndByteIdenticalAtFullSize)
{
    const std::vector<uint16_t> frame = makeSyntheticFrame(kFullWidth, kFullHeight, 0x1243u);
    const std::vector<uint16_t> blur = makeBlockBlur(frame, kFullWidth, kFullHeight);

    /* a) cinematic Look Assist on (C1, C3). */
    MlvPipelineFixture cinematicFixture;
    openFixture(cinematicFixture);
    const GpuPreviewProcessingConfig cinematic = buildLookAssistOnConfig(
        cinematicFixture, blur, kFullWidth, kFullHeight, applyM16LookAssistPreset, true);
    ASSERT_EQ(std::string(""), std::string(gpuPreviewProcessingPointwiseFastRefusal(cinematic)));
    checkConfig("m16_cinematic_agx_on", cinematic, frame, kFullWidth, kFullHeight, "");

    /* d) the same with the engine's other S/H mode. */
    GpuPreviewProcessingConfig cinematicIndexMask = cinematic;
    cinematicIndexMask.shadowsHighlightsCurveIndexMask = !cinematic.shadowsHighlightsCurveIndexMask;
    checkConfig("m16_cinematic_agx_on.sh_index_mask_flipped", cinematicIndexMask,
                frame, kFullWidth, kFullHeight, "");

    /* b) classic Look Assist on (D1). */
    MlvPipelineFixture classicFixture;
    openFixture(classicFixture);
    const GpuPreviewProcessingConfig classic = buildLookAssistOnConfig(
        classicFixture, blur, kFullWidth, kFullHeight, applyM16ClassicLookAssistPreset, true);
    checkConfig("m16_classic_agx_on", classic, frame, kFullWidth, kFullHeight, "");

    /* c) Look Assist off with AgX at its default (D2). */
    MlvPipelineFixture offFixture;
    openFixture(offFixture);
    const GpuPreviewProcessingConfig laOff = buildConfig(offFixture, [](processingObject_t * p) {
        applyLookAssistOff(p);
        processingEnableAgX(p);
    });
    ASSERT_TRUE(laOff.applyAgx);
    ASSERT_TRUE(!laOff.applyShadowsHighlights && !laOff.applyInLoopContrast && !laOff.applyVibrance);
    ASSERT_TRUE(!laOff.applyVignette && !laOff.applyGradient && !laOff.applyGradientContrast
                && !laOff.applyLut && !laOff.applyHueVs);
    checkConfig("m16_la_off_agx_on", laOff, frame, kFullWidth, kFullHeight, "");
}

TEST(PrepPointwiseFast, EveryParityFixtureStageMatchesAndRefusedStagesFallBack)
{
    const int w = kMatrixWidth;
    const int h = kMatrixHeight;
    const std::vector<uint16_t> frame = makeSyntheticFrame(w, h, 0xC0FFEEu);
    const std::vector<uint16_t> blur = makeBlockBlur(frame, w, h);
    const uint16_t uw = static_cast<uint16_t>(w);
    const uint16_t uh = static_cast<uint16_t>(h);

    struct Case
    {
        const char * label;
        const char * refusal;
        uint32_t stages;   /* caseStageMask the case must produce, and nothing else */
        std::function<void(processingObject_t *)> setup;
        int blurMode;   /* 0 none, 1 full-res, 2 quarter-res, 3 frame state not ready, 4 short blur */
    };
    constexpr uint32_t kSh = kStageCreative | kStageShadowsHighlights;
    constexpr uint32_t kM16 = kStageCreative | kStageInLoopContrast | kStageShadowsHighlights | kStageVibrance
                            | kStageWb | kStageExposure;
    constexpr uint32_t kCombo = kStageCreative | kStageToning | kStageSaturation | kStageVibrance | kStageInLoopContrast;
    /* The setups more than one case uses; an AgX case is the same setup plus
     * processingEnableAgX. */
    const std::function<void(processingObject_t *)> vignetteSetup = [uw, uh](processingObject_t * p) {
        processingSetVignetteMask(p, uw, uh, 0.5f, 0.2f, 1.0f, 1.4f); processingSetVignetteStrength(p, 60); };
    const std::function<void(processingObject_t *)> gradientSetup = [uw, uh](processingObject_t * p) {
        processingSetGradientEnable(p, 1);
        processingSetGradientMask(p, uw, uh, 0.0f, 0.0f, static_cast<float>(uw), static_cast<float>(uh));
        processingSetGradientExposure(p, 1.0); };
    const std::function<void(processingObject_t *)> hueVsSetup = [](processingObject_t * p) {
        processingAllowCreativeAdjustments(p);
        for (int i = 0; i < 36000; ++i) p->hue_vs_hue[i] = 0.5f;
        p->hue_vs_hue_used = 1; };
    const std::function<void(processingObject_t *)> lut3dSetup = [](processingObject_t * p) {
        lut_t * lut = p->lut;
        ASSERT_TRUE(lut != nullptr);
        if (lut->cube) { free(lut->cube); lut->cube = nullptr; }
        const int dim = 17;
        lut->dimension = static_cast<uint16_t>(dim);
        lut->is3d = 1;
        lut->intensity = 100;
        for (int i = 0; i < 3; ++i) { lut->domain_min[i] = 0.0f; lut->domain_max[i] = 1.0f; }
        lut->cube = static_cast<float *>(malloc(static_cast<size_t>(dim) * dim * dim * 3 * sizeof(float)));
        ASSERT_TRUE(lut->cube != nullptr);
        for (int e = 0; e < dim * dim * dim; ++e)
            for (int c = 0; c < 3; ++c)
                lut->cube[e * 3 + c] = static_cast<float>((e * 3 + c) % dim) / (dim - 1);
        p->lut_on = 1; };
    const std::function<void(processingObject_t *)> comboSetup = [](processingObject_t * p) {
        processingAllowCreativeAdjustments(p); processingSetToning(p, 255, 192, 0, 40);
        processingSetSaturation(p, 1.5); processingSetVibrance(p, 0.6); processingSetSimpleContrast(p, 1.0); };
    const std::function<void(processingObject_t *)> hlReconDualIsoSetup = [](processingObject_t * p) {
        p->highlight_reconstruction = 1; if (p->dual_iso) *p->dual_iso = 1; p->highest_green_diso = 30000; };
    auto withAgx = [](std::function<void(processingObject_t *)> setup) {
        return std::function<void(processingObject_t *)>([setup](processingObject_t * p) {
            setup(p);
            processingEnableAgX(p);
        });
    };
    const Case cases[] = {
        { "plain", "", 0, [](processingObject_t *) {}, 0 },
        { "creative_standard", "", kStageCreative, [](processingObject_t * p) { processingAllowCreativeAdjustments(p); }, 0 },
        { "toning", "", kStageCreative | kStageToning, [](processingObject_t * p) { processingAllowCreativeAdjustments(p); processingSetToning(p, 255, 192, 0, 40); }, 0 },
        { "saturation", "", kStageCreative | kStageSaturation, [](processingObject_t * p) { processingAllowCreativeAdjustments(p); processingSetSaturation(p, 1.5); }, 0 },
        { "vibrance_up", "", kStageCreative | kStageVibrance, [](processingObject_t * p) { processingAllowCreativeAdjustments(p); processingSetVibrance(p, 1.5); }, 0 },
        { "vibrance_down", "", kStageCreative | kStageVibrance, [](processingObject_t * p) { processingAllowCreativeAdjustments(p); processingSetVibrance(p, 0.6); }, 0 },
        { "in_loop_contrast", "", kStageCreative | kStageInLoopContrast, [](processingObject_t * p) { processingAllowCreativeAdjustments(p); processingSetSimpleContrast(p, 1.0); }, 0 },
        { "gamut_rec2020", "", kStageGamut, [](processingObject_t * p) { processingSetGamut(p, GAMUT_Rec2020); }, 0 },
        { "exr_mode", "", kStageNoGamutCompression, [](processingObject_t * p) { p->exr_mode = 1; }, 0 },
        { "no_camera_matrix", "", kStageNoCameraMatrix, [](processingObject_t * p) { p->use_cam_matrix = 0; }, 0 },
        { "wb_3000k", "", kStageWb, [](processingObject_t * p) { processingSetWhiteBalance(p, 3000.0, 0.0); }, 0 },
        { "hl_recon", "", kStageHighlightRecon | kStageDualIsoOff, [](processingObject_t * p) { p->highlight_reconstruction = 1; if (p->dual_iso) *p->dual_iso = 0; }, 0 },
        { "hl_recon_dual_iso", "", kStageHighlightRecon, hlReconDualIsoSetup, 0 },
        { "sh_full", "", kSh, [](processingObject_t * p) { processingAllowCreativeAdjustments(p); processingSetShadows(p, 0.32); processingSetHighlights(p, -0.26); }, 1 },
        { "sh_quarter", "", kSh, [](processingObject_t * p) { processingAllowCreativeAdjustments(p); processingSetShadows(p, 0.32); processingSetHighlights(p, -0.26); }, 2 },
        { "sh_no_frame_state", "", kSh, [](processingObject_t * p) { processingAllowCreativeAdjustments(p); processingSetShadows(p, 0.32); processingSetHighlights(p, -0.26); }, 3 },
        { "sh_short_blur", "", kSh, [](processingObject_t * p) { processingAllowCreativeAdjustments(p); processingSetShadows(p, 0.32); processingSetHighlights(p, -0.26); }, 4 },
        { "night_preset", "", kSh | kStageInLoopContrast | kStageVibrance, [](processingObject_t * p) {
              processingAllowCreativeAdjustments(p); processingSetSimpleContrast(p, 0.14); processingSetPivot(p, 0.46);
              processingSetShadows(p, 0.32); processingSetHighlights(p, -0.26); processingSetVibrance(p, 1.03); }, 1 },
        { "m16_la_on", "", kM16, applyM16LookAssistPreset, 1 },
        { "m16_la_on_hl_recon_dual_iso", "", kM16 | kStageHighlightRecon, [](processingObject_t * p) {
              applyM16LookAssistPreset(p); p->highlight_reconstruction = 1; if (p->dual_iso) *p->dual_iso = 1; p->highest_green_diso = 30000; }, 1 },
        { "chroma_r2", "", kStageChroma, [](processingObject_t * p) { processingEnableChromaSeparation(p); processingSetChromaBlurRadius(p, 2); }, 0 },
        { "sharpen", "", kStageSharpen, [](processingObject_t * p) { processingSetSharpening(p, 0.5); }, 0 },
        { "median_w3", "", kStageMedian, [](processingObject_t * p) { p->denoiserWindow = 3; p->denoiserStrength = 80; }, 0 },
        /* AgX (CPU-LOOKASSIST-AGX-FASTPATH-1): admitted alone and with every
         * stage that changes what reaches its forward or inverse matrix. */
        { "agx", "", kStageAgx, [](processingObject_t * p) { processingEnableAgX(p); }, 0 },
        { "agx_m16_la_on", "", kM16 | kStageAgx, withAgx(applyM16LookAssistPreset), 1 },
        { "agx_combo_toning_saturation_vibrance_contrast", "", kCombo | kStageAgx, withAgx(comboSetup), 0 },
        { "agx_hl_recon_dual_iso", "", kStageHighlightRecon | kStageAgx, withAgx(hlReconDualIsoSetup), 0 },
        { "agx_no_camera_matrix", "", kStageNoCameraMatrix | kStageAgx,
          withAgx([](processingObject_t * p) { p->use_cam_matrix = 0; }), 0 },
        { "agx_exr_mode", "", kStageNoGamutCompression | kStageAgx,
          withAgx([](processingObject_t * p) { p->exr_mode = 1; }), 0 },
        { "agx_gamut_rec2020", "", kStageGamut | kStageAgx,
          withAgx([](processingObject_t * p) { processingSetGamut(p, GAMUT_Rec2020); }), 0 },
        /* Refused: the stages the fast path does not carry, alone and with AgX
         * (the refusal names the uncarried stage, never AgX). */
        { "vignette", "vignette", kStageVignette, vignetteSetup, 0 },
        { "gradient", "gradient", kStageGradient, gradientSetup, 0 },
        { "hue_vs", "hue_vs", kStageCreative | kStageHueVs, hueVsSetup, 0 },
        { "lut3d", "lut", kStageLut, lut3dSetup, 0 },
        { "agx_vignette", "vignette", kStageVignette | kStageAgx, withAgx(vignetteSetup), 0 },
        { "agx_gradient", "gradient", kStageGradient | kStageAgx, withAgx(gradientSetup), 0 },
        { "agx_hue_vs", "hue_vs", kStageCreative | kStageHueVs | kStageAgx, withAgx(hueVsSetup), 0 },
        { "agx_lut3d", "lut", kStageLut | kStageAgx, withAgx(lut3dSetup), 0 },
        /* Intentional combinations, named as such (the single-stage cases above
         * once reached these only through settings left on a shared object). */
        { "combo_toning_saturation_vibrance_contrast", "", kCombo, comboSetup, 0 },
        { "combo_no_camera_matrix_wb_3000k", "", kStageNoCameraMatrix | kStageWb, [](processingObject_t * p) {
              p->use_cam_matrix = 0; processingSetWhiteBalance(p, 3000.0, 0.0); }, 0 },
        { "combo_m16_la_on_no_camera_matrix", "", kM16 | kStageNoCameraMatrix, [](processingObject_t * p) {
              applyM16LookAssistPreset(p); p->use_cam_matrix = 0; }, 1 },
    };

    int checked = 0;
    /* One open clip; a fresh processing object per case, so nothing one case sets
     * reaches the next (reopening the clip per case costs ~2 s each in its first
     * dual-ISO render). */
    MlvPipelineFixture fixture;
    openFixture(fixture);
    std::string stageMismatches;
    for (const Case & c : cases)
    {
        freshProcessing(fixture);
        const ReceiptBaseline baseline = captureBaseline(fixture.processing());
        GpuPreviewProcessingConfig config = buildConfig(fixture, c.setup);
        const uint32_t stages = caseStageMask(config, fixture.processing(), baseline);
        if (stages != c.stages)
            stageMismatches += std::string(" ") + c.label + ": expected=" + caseStageText(c.stages)
                             + " got=" + caseStageText(stages) + ";";
        if (config.applyAgx) ASSERT_TRUE(agxMatricesMixChannels(config));
        if (c.blurMode != 0) ASSERT_TRUE(config.applyShadowsHighlights);
        if (c.blurMode == 1)
        {
            attachBlur(&config, blur, w, h, false);
        }
        else if (c.blurMode == 2)
        {
            std::vector<uint16_t> quarter(static_cast<size_t>(w / 4) * (h / 4) * 3u);
            ASSERT_TRUE(processingRgbU16BoxDownsample(blur.data(), quarter.data(), w, h, 4, 1) != 0);
            attachBlur(&config, quarter, w, h, true);
        }
        else if (c.blurMode == 3)
        {
            config.shadowsHighlightsFrameStateReady = false;
            config.shadowsHighlightsBlur.clear();
        }
        else if (c.blurMode == 4)
        {
            /* A blur that covers only the first half of the frame: the reference
             * reads factor 1 past its end. */
            attachBlur(&config, blur, w, h, false);
            config.shadowsHighlightsBlur.truncate(config.shadowsHighlightsBlur.size() / 2);
        }
        checkConfig(c.label, config, frame, w, h, c.refusal);
        ++checked;
    }
    ASSERT_EQ(static_cast<int>(sizeof(cases) / sizeof(cases[0])), checked);
    if (!stageMismatches.empty())
        ::minitest::fail(__FILE__, __LINE__, "each case enables only its own stages", stageMismatches);
}

/* CPU-S1-FS-SPIKE-TEAM-PARTITION-1: the prep partition sizes the pointwise fast path's team
 * (mlvappPlaybackPrepWorkerThreadCount) and the prep thread's own team (rgb16to8 on the To8
 * route). Both outputs are byte-identical to the reference at teams 1, 6 and 16 (forced, so the
 * team is exact on any host), and MLVAPP_PLAYBACK_PREP_OMP_THREADS=6 with no override reaches the
 * fast path as the clamped count with the same bytes. */
TEST(PrepPointwiseFast, PrepTeamPartitionIsByteIdenticalAtTeams1And6And16)
{
    MlvPipelineFixture fixture;
    openFixture(fixture);
    const std::vector<uint16_t> frame = makeSyntheticFrame(kMatrixWidth, kMatrixHeight, 0x7EA3u);
    const std::vector<uint16_t> blur = makeBlockBlur(frame, kMatrixWidth, kMatrixHeight);
    const GpuPreviewProcessingConfig laOn = buildLookAssistOnConfig(fixture, blur, kMatrixWidth, kMatrixHeight);
    std::vector<uint16_t> ref(frame.size(), 0);
    gpuPreviewProcessingApplyCpuReference(laOn, frame.data(), ref.data(), kMatrixWidth, kMatrixHeight);
    EnvScope tier1(gpuPreviewProcessingTier1SwitchName(), "0");
    EnvScope prepUnset("MLVAPP_PLAYBACK_PREP_OMP_THREADS", nullptr);
    OmpRuntimeLimitsScope limits;
    std::string capped;   /* teams the runtime's thread limit could not give (r3: skip, never a false failure) */
    for (int threads : { 1, 6, 16 })
    {
        const std::string threadText = std::to_string(threads);
        EnvScope single("MLVAPP_FORCE_SINGLETHREAD", nullptr);
        EnvScope forced("MLVAPP_FORCE_THREADS", threadText.c_str());
        OmpThreads scope(threads);
        const int team = ompTeamExpected(threads);
        if (team != threads) capped += " team" + threadText + "->" + std::to_string(team);
        GpuPreviewProcessingCpuSpans spans;
        std::vector<uint16_t> out16(frame.size(), 0);
        gpuPreviewProcessingApplyCpuReferenceTimed(laOn, frame.data(), out16.data(), kMatrixWidth, kMatrixHeight, &spans);
        ASSERT_TRUE(spans.pointwiseFast);
        ASSERT_EQ(team, spans.pointwiseOmpThreads);
        int first = -1;
        int worst = maxAbsDiff16(out16, ref, &first);
        if (worst != 0) failDiff(__FILE__, __LINE__, "partition Timed 16-bit == reference", "team" + threadText, worst, first);
        GpuPreviewProcessingCpuSpans spans8;
        std::vector<uint16_t> scratch(frame.size(), 0);
        std::vector<uint8_t> out8(frame.size(), 0);
        gpuPreviewProcessingApplyCpuReferenceTo8(laOn, frame.data(), scratch.data(), out8.data(),
                                                 kMatrixWidth, kMatrixHeight, &spans8);
        ASSERT_EQ(team, spans8.pointwiseOmpThreads);
        worst = maxAbsDiff8(out8, ref, &first);
        if (worst != 0) failDiff(__FILE__, __LINE__, "partition To8 == reference >> 8", "team" + threadText, worst, first);
    }
    {
        EnvScope single("MLVAPP_FORCE_SINGLETHREAD", nullptr);
        EnvScope forced("MLVAPP_FORCE_THREADS", nullptr);
        EnvScope recon("MLVAPP_PLAYBACK_RECON_OMP_THREADS", nullptr);
        EnvScope prep("MLVAPP_PLAYBACK_PREP_OMP_THREADS", "6");
        int expected = 0;
        mlvappResolvePlaybackTeamPartition(QThread::idealThreadCount(),
                                           mlvappEffectivePlaybackWorkerThreadCount(),
                                           0, 6, nullptr, &expected);
        ASSERT_EQ(expected, mlvappPlaybackPrepWorkerThreadCount());
        const int team = ompTeamExpected(expected);
        if (team != expected) capped += " knob6->" + std::to_string(team);
        GpuPreviewProcessingCpuSpans spans;
        std::vector<uint16_t> out16(frame.size(), 0);
        gpuPreviewProcessingApplyCpuReferenceTimed(laOn, frame.data(), out16.data(), kMatrixWidth, kMatrixHeight, &spans);
        ASSERT_TRUE(spans.pointwiseFast);
        ASSERT_EQ(team, spans.pointwiseOmpThreads);
        int first = -1;
        const int worst = maxAbsDiff16(out16, ref, &first);
        if (worst != 0) failDiff(__FILE__, __LINE__, "prep knob 6 == reference", "knob6", worst, first);
    }
    if (!capped.empty())
        SKIP_TEST("bytes matched, but omp_get_thread_limit()=" + std::to_string(omp_get_thread_limit())
                  + " (OMP_THREAD_LIMIT, fixed at runtime start) capped" + capped
                  + ", so the exact teams this test pins were not exercised");
    std::printf("[PREP-FAST] partition teams 1,6,16 and knob 6 byte-identical\n");
}

TEST(PrepPointwiseFast, KillSwitchRestoresTheReferenceLoop)
{
    MlvPipelineFixture fixture;
    openFixture(fixture);
    const std::vector<uint16_t> frame = makeSyntheticFrame(kMatrixWidth, kMatrixHeight, 0x5EEDu);
    const std::vector<uint16_t> blur = makeBlockBlur(frame, kMatrixWidth, kMatrixHeight);
    const GpuPreviewProcessingConfig laOn = buildLookAssistOnConfig(fixture, blur, kMatrixWidth, kMatrixHeight);
    const char * name = gpuPreviewProcessingPointwiseFastKillSwitchName();
    ASSERT_EQ(std::string("MLVAPP_DISABLE_PREP_POINTWISE_FAST"), std::string(name));
    for (const char * on : { "1", "true", "yes", "on", " ON " })
    {
        EnvScope kill(name, on);
        checkConfig(std::string("kill_switch.") + on, laOn, frame, kMatrixWidth, kMatrixHeight, "kill_switch");
    }
    for (const char * off : { "0", "", "off", "2" })
    {
        EnvScope kill(name, off);
        ASSERT_EQ(std::string(""), std::string(gpuPreviewProcessingPointwiseFastRefusal(laOn)));
    }

    /* The cinematic AgX-on shape the venue legs render, on a fresh fixture. */
    MlvPipelineFixture agxFixture;
    openFixture(agxFixture);
    const GpuPreviewProcessingConfig cinematicAgx = buildLookAssistOnConfig(
        agxFixture, blur, kMatrixWidth, kMatrixHeight, applyM16LookAssistPreset, true);
    {
        EnvScope kill(name, "1");
        checkConfig("kill_switch.cinematic_agx_on", cinematicAgx, frame, kMatrixWidth, kMatrixHeight, "kill_switch");
    }
    EnvScope unset(name, nullptr);
    ASSERT_EQ(std::string(""), std::string(gpuPreviewProcessingPointwiseFastRefusal(laOn)));
    ASSERT_EQ(std::string(""), std::string(gpuPreviewProcessingPointwiseFastRefusal(cinematicAgx)));
}

TEST(PrepPointwiseFast, OptInBenchmarkOnAPrepStyleThread)
{
    if (qgetenv("MLVAPP_PREP_POINTWISE_FAST_BENCH") != QByteArrayLiteral("1"))
    {
        SKIP_TEST("opt-in: set MLVAPP_PREP_POINTWISE_FAST_BENCH=1");
    }
    const std::vector<uint16_t> frame = makeSyntheticFrame(kFullWidth, kFullHeight, 0x1243u);
    const std::vector<uint16_t> blur = makeBlockBlur(frame, kFullWidth, kFullHeight);
    /* Each shape on its own fixture, as the full-size admission tests build them. */
    struct BenchConfig
    {
        const char * name;
        GpuPreviewProcessingConfig config;
    };
    std::vector<BenchConfig> configs;
    {
        MlvPipelineFixture fixture;
        openFixture(fixture);
        configs.push_back({ "la_on", buildLookAssistOnConfig(fixture, blur, kFullWidth, kFullHeight) });
    }
    {
        MlvPipelineFixture fixture;
        openFixture(fixture);
        configs.push_back({ "cinematic_agx_on", buildLookAssistOnConfig(
            fixture, blur, kFullWidth, kFullHeight, applyM16LookAssistPreset, true) });
    }
    {
        MlvPipelineFixture fixture;
        openFixture(fixture);
        configs.push_back({ "classic_agx_on", buildLookAssistOnConfig(
            fixture, blur, kFullWidth, kFullHeight, applyM16ClassicLookAssistPreset, true) });
    }
    {
        MlvPipelineFixture fixture;
        openFixture(fixture);
        configs.push_back({ "la_off_agx_on", buildConfig(fixture, [](processingObject_t * p) {
            applyLookAssistOff(p);
            processingEnableAgX(p);
        }) });
    }
    const char * kill = gpuPreviewProcessingPointwiseFastKillSwitchName();
    EnvScope killUnset(kill, nullptr);
    /* Production thread counts: no test-harness override, so the fast team is
     * the playback worker count (min(idealThreadCount, 16)). */
    EnvScope single("MLVAPP_FORCE_SINGLETHREAD", nullptr);
    EnvScope forced("MLVAPP_FORCE_THREADS", nullptr);

    constexpr int kReps = 7;
    auto median = [](std::vector<double> v) { std::sort(v.begin(), v.end()); return v[v.size() / 2]; };
    bool allIdentical = true;
    for (const BenchConfig & bench : configs)
    {
        const GpuPreviewProcessingConfig & config = bench.config;
        std::vector<double> refMs, fastMs, refMs1, fastMs1;
        int workerMaxThreads = 0, refTeam = 0, fastTeam = 0;
        bool identical = true;
        /* A plain std::thread, as MainWindow::playbackPrepThreadLoop is: its OpenMP
         * ICVs are the process defaults, not the render thread's. */
        std::thread worker([&]() {
            workerMaxThreads = omp_get_max_threads();
            std::vector<uint16_t> refOut(frame.size()), fastOut(frame.size());
            for (int rep = 0; rep < kReps; ++rep)
            {
                for (int leg = 0; leg < 2; ++leg)
                {
                    const bool reference = ((rep + leg) % 2) == 0;   /* interleaved, alternating first */
                    GpuPreviewProcessingCpuSpans spans;
                    if (reference)
                    {
                        qputenv(kill, QByteArray("1"));
                        gpuPreviewProcessingApplyCpuReferenceTimed(config, frame.data(), refOut.data(),
                                                                   kFullWidth, kFullHeight, &spans);
                        qunsetenv(kill);
                        refMs.push_back(spans.pointwiseMs);
                        refTeam = spans.pointwiseOmpThreads;
                    }
                    else
                    {
                        gpuPreviewProcessingApplyCpuReferenceTimed(config, frame.data(), fastOut.data(),
                                                                   kFullWidth, kFullHeight, &spans);
                        fastMs.push_back(spans.pointwiseMs);
                        fastTeam = spans.pointwiseOmpThreads;
                        if (!spans.pointwiseFast) identical = false;
                    }
                }
                if (refOut != fastOut) identical = false;
            }
            /* Scaling: both loops on one thread (3 reps each, interleaved). */
            omp_set_num_threads(1);
            qputenv("MLVAPP_FORCE_THREADS", QByteArray("1"));
            for (int rep = 0; rep < 3; ++rep)
            {
                GpuPreviewProcessingCpuSpans spans;
                qputenv(kill, QByteArray("1"));
                gpuPreviewProcessingApplyCpuReferenceTimed(config, frame.data(), refOut.data(),
                                                           kFullWidth, kFullHeight, &spans);
                qunsetenv(kill);
                refMs1.push_back(spans.pointwiseMs);
                gpuPreviewProcessingApplyCpuReferenceTimed(config, frame.data(), fastOut.data(),
                                                           kFullWidth, kFullHeight, &spans);
                fastMs1.push_back(spans.pointwiseMs);
                if (refOut != fastOut || spans.pointwiseOmpThreads != 1 || !spans.pointwiseFast) identical = false;
            }
            qunsetenv("MLVAPP_FORCE_THREADS");
        });
        worker.join();
        const double refMed = median(refMs);
        const double fastMed = median(fastMs);
        std::printf("[PREP-FAST-BENCH] config=%s agx=%d frame=%dx%d reps=%d worker_omp_get_max_threads=%d "
                    "reference_team=%d fast_team=%d reference_median_ms=%.3f fast_median_ms=%.3f "
                    "speedup=%.3f byte_identical=%d\n",
                    bench.name, config.applyAgx ? 1 : 0, kFullWidth, kFullHeight, kReps, workerMaxThreads,
                    refTeam, fastTeam, refMed, fastMed, fastMed > 0.0 ? refMed / fastMed : 0.0, identical ? 1 : 0);
        for (int rep = 0; rep < kReps; ++rep)
            std::printf("[PREP-FAST-BENCH] config=%s rep=%d reference_ms=%.3f fast_ms=%.3f\n",
                        bench.name, rep, refMs[rep], fastMs[rep]);
        std::printf("[PREP-FAST-BENCH] config=%s one_thread reference_median_ms=%.3f fast_median_ms=%.3f "
                    "speedup=%.3f reference_ns_per_px=%.2f fast_ns_per_px=%.2f\n",
                    bench.name, median(refMs1), median(fastMs1),
                    median(fastMs1) > 0.0 ? median(refMs1) / median(fastMs1) : 0.0,
                    median(refMs1) * 1.0e6 / (static_cast<double>(kFullWidth) * kFullHeight),
                    median(fastMs1) * 1.0e6 / (static_cast<double>(kFullWidth) * kFullHeight));
        if (!identical) allIdentical = false;
    }
    ASSERT_TRUE(allIdentical);
}

TEST(PrepPointwiseFast, Avx2MatchesScalarAndOracleBitExactly)
{
    MlvPipelineFixture laFixture;
    openFixture(laFixture);
    MlvPipelineFixture offFixture;
    openFixture(offFixture);

    const bool hostHasAvx2 = gpuPreviewProcessingPointwiseAvx2Supported();
    bool provedAvx2BulkAndScalarTail = false;

    struct Dim { int w; int h; };
    const Dim dims[] = { { 7, 3 }, { 8, 2 }, { 15, 5 }, { 129, 73 } };
    for (const Dim dim : dims)
    {
        const int totalPixels = dim.w * dim.h;
        const int expectedAvx2Pixels = (totalPixels / 8) * 8;
        const int expectedTailPixels = totalPixels - expectedAvx2Pixels;
        const std::vector<uint16_t> frame = makeSyntheticFrame(dim.w, dim.h, 0xA0B0u + dim.w * 17u);
        const std::vector<uint16_t> blur = makeBlockBlur(frame, dim.w, dim.h);

        GpuPreviewProcessingConfig laAgx = buildLookAssistOnConfig(
            laFixture, blur, dim.w, dim.h, applyM16LookAssistPreset, true);
        GpuPreviewProcessingConfig laIndexMask = laAgx;
        laIndexMask.shadowsHighlightsCurveIndexMask = !laAgx.shadowsHighlightsCurveIndexMask;
        GpuPreviewProcessingConfig laLowVib = laAgx;
        laLowVib.vibrance = 0.65f;
        laLowVib.applySaturation = true;
        laLowVib.saturation = 1.25f;
        laLowVib.applyToning = true;
        laLowVib.toningGain[0] = 0.92f;
        laLowVib.toningGain[1] = 0.85f;
        laLowVib.toningGain[2] = 0.78f;

        const GpuPreviewProcessingConfig offAgx = buildConfig(offFixture, [](processingObject_t * p) {
            applyLookAssistOff(p);
            processingEnableAgX(p);
        });

        const GpuPreviewProcessingConfig * configs[] = { &laAgx, &laIndexMask, &laLowVib, &offAgx };
        for (size_t ci = 0; ci < sizeof(configs) / sizeof(configs[0]); ++ci)
        {
            const GpuPreviewProcessingConfig & cfg = *configs[ci];
            std::vector<uint16_t> oracle(frame.size(), 0);
            gpuPreviewProcessingApplyCpuReference(cfg, frame.data(), oracle.data(), dim.w, dim.h);

            std::vector<uint16_t> avx16(frame.size(), 0), scalar16(frame.size(), 0);
            std::vector<uint16_t> avxInPlace16 = frame;
            std::vector<uint16_t> scalarInPlace16 = frame;
            std::vector<uint8_t> avx8(frame.size(), 0), scalar8(frame.size(), 0);
            auto assertDispatchZeroed = []() {
                const GpuPreviewProcessingPointwiseDispatchStats z =
                    gpuPreviewProcessingPointwiseLastDispatch();
                ASSERT_FALSE(z.usedAvx2);
                ASSERT_EQ(0, z.avx2Pixels);
                ASSERT_EQ(0, z.scalarTailPixels);
                ASSERT_FALSE(z.tablesRebuilt);
            };
            {
                EnvScope avxOn("MLVAPP_DISABLE_AVX2", nullptr);
                EnvScope t1On(gpuPreviewProcessingTier1SwitchName(), "1");
                gpuPreviewProcessingApplyCpuReferenceTimed(cfg, frame.data(), avx16.data(), dim.w, dim.h, nullptr);
                const GpuPreviewProcessingPointwiseDispatchStats stats16 = gpuPreviewProcessingPointwiseLastDispatch();
                ASSERT_EQ(hostHasAvx2, stats16.usedAvx2);
                ASSERT_EQ(hostHasAvx2 ? expectedAvx2Pixels : 0, stats16.avx2Pixels);
                ASSERT_EQ(hostHasAvx2 ? expectedTailPixels : totalPixels, stats16.scalarTailPixels);
                if (hostHasAvx2 && stats16.avx2Pixels > 0 && stats16.scalarTailPixels > 0)
                    provedAvx2BulkAndScalarTail = true;

                /* In-place RGB16 (src == dst) must stay 0-LSB bit-exact with no aliasing UB. */
                gpuPreviewProcessingApplyCpuReferenceTimed(cfg, avxInPlace16.data(), avxInPlace16.data(), dim.w, dim.h, nullptr);
                const GpuPreviewProcessingPointwiseDispatchStats statsInPlace = gpuPreviewProcessingPointwiseLastDispatch();
                ASSERT_EQ(hostHasAvx2, statsInPlace.usedAvx2);
                ASSERT_EQ(hostHasAvx2 ? expectedAvx2Pixels : 0, statsInPlace.avx2Pixels);
                ASSERT_EQ(hostHasAvx2 ? expectedTailPixels : totalPixels, statsInPlace.scalarTailPixels);

                gpuPreviewProcessingApplyCpuReferenceTo8(cfg, frame.data(), nullptr, avx8.data(), dim.w, dim.h, nullptr);
                const GpuPreviewProcessingPointwiseDispatchStats stats8 = gpuPreviewProcessingPointwiseLastDispatch();
                ASSERT_EQ(hostHasAvx2, stats8.usedAvx2);
                ASSERT_EQ(hostHasAvx2 ? expectedAvx2Pixels : 0, stats8.avx2Pixels);
                ASSERT_EQ(hostHasAvx2 ? expectedTailPixels : totalPixels, stats8.scalarTailPixels);

                /* Refused and early-return calls must zero stale dispatch stats for both RGB16 and RGB8. */
                {
                    EnvScope killSwitch(gpuPreviewProcessingPointwiseFastKillSwitchName(), "1");
                    std::vector<uint16_t> refused16(frame.size(), 0);
                    gpuPreviewProcessingApplyCpuReferenceTimed(cfg, frame.data(), refused16.data(), dim.w, dim.h, nullptr);
                    assertDispatchZeroed();

                    /* Re-populate, then verify refused RGB8 zeroes stats. */
                    {
                        EnvScope killOff(gpuPreviewProcessingPointwiseFastKillSwitchName(), nullptr);
                        gpuPreviewProcessingApplyCpuReferenceTimed(cfg, frame.data(), avx16.data(), dim.w, dim.h, nullptr);
                        ASSERT_EQ(totalPixels, gpuPreviewProcessingPointwiseLastDispatch().avx2Pixels
                                               + gpuPreviewProcessingPointwiseLastDispatch().scalarTailPixels);
                    }
                    std::vector<uint8_t> refused8(frame.size(), 0);
                    gpuPreviewProcessingApplyCpuReferenceTo8(cfg, frame.data(), nullptr, refused8.data(), dim.w, dim.h, nullptr);
                    assertDispatchZeroed();
                }
                /* Early-return calls (width == 0 / null output) must also zero stale dispatch stats. */
                gpuPreviewProcessingApplyCpuReferenceTimed(cfg, frame.data(), avx16.data(), dim.w, dim.h, nullptr);
                ASSERT_EQ(totalPixels, gpuPreviewProcessingPointwiseLastDispatch().avx2Pixels
                                       + gpuPreviewProcessingPointwiseLastDispatch().scalarTailPixels);
                gpuPreviewProcessingApplyCpuReferenceTimed(cfg, frame.data(), nullptr, 0, dim.h, nullptr);
                assertDispatchZeroed();

                gpuPreviewProcessingApplyCpuReferenceTo8(cfg, frame.data(), nullptr, avx8.data(), dim.w, dim.h, nullptr);
                ASSERT_EQ(totalPixels, gpuPreviewProcessingPointwiseLastDispatch().avx2Pixels
                                       + gpuPreviewProcessingPointwiseLastDispatch().scalarTailPixels);
                gpuPreviewProcessingApplyCpuReferenceTo8(cfg, frame.data(), nullptr, nullptr, 0, dim.h, nullptr);
                assertDispatchZeroed();
            }
            {
                EnvScope avxOff("MLVAPP_DISABLE_AVX2", "1");
                EnvScope t1On(gpuPreviewProcessingTier1SwitchName(), "1");
                gpuPreviewProcessingApplyCpuReferenceTimed(cfg, frame.data(), scalar16.data(), dim.w, dim.h, nullptr);
                const GpuPreviewProcessingPointwiseDispatchStats stats16 = gpuPreviewProcessingPointwiseLastDispatch();
                ASSERT_FALSE(stats16.usedAvx2);
                ASSERT_EQ(0, stats16.avx2Pixels);
                ASSERT_EQ(totalPixels, stats16.scalarTailPixels);

                gpuPreviewProcessingApplyCpuReferenceTimed(cfg, scalarInPlace16.data(), scalarInPlace16.data(), dim.w, dim.h, nullptr);
                const GpuPreviewProcessingPointwiseDispatchStats statsInPlace = gpuPreviewProcessingPointwiseLastDispatch();
                ASSERT_FALSE(statsInPlace.usedAvx2);
                ASSERT_EQ(0, statsInPlace.avx2Pixels);
                ASSERT_EQ(totalPixels, statsInPlace.scalarTailPixels);

                gpuPreviewProcessingApplyCpuReferenceTo8(cfg, frame.data(), nullptr, scalar8.data(), dim.w, dim.h, nullptr);
                const GpuPreviewProcessingPointwiseDispatchStats stats8 = gpuPreviewProcessingPointwiseLastDispatch();
                ASSERT_FALSE(stats8.usedAvx2);
                ASSERT_EQ(0, stats8.avx2Pixels);
                ASSERT_EQ(totalPixels, stats8.scalarTailPixels);
            }
            int first = -1;
            ASSERT_EQ(0, maxAbsDiff16(avx16, oracle, &first));
            ASSERT_EQ(0, maxAbsDiff16(avxInPlace16, oracle, &first));
            ASSERT_EQ(0, maxAbsDiff16(scalar16, oracle, &first));
            ASSERT_EQ(0, maxAbsDiff16(scalarInPlace16, oracle, &first));
            ASSERT_EQ(0, maxAbsDiff8(avx8, oracle, &first));
            ASSERT_EQ(0, maxAbsDiff8(scalar8, oracle, &first));
        }
    }
    if (hostHasAvx2)
    {
        ASSERT_TRUE(provedAvx2BulkAndScalarTail);
    }
}

TEST(PrepPointwiseFast, TablesCacheRebuildsOnMutatedConfigAndStaysBitExact)
{
    MlvPipelineFixture fixture;
    openFixture(fixture);
    const int w = 64, h = 48;
    const std::vector<uint16_t> frame = makeSyntheticFrame(w, h, 0xCA5Eu);
    const std::vector<uint16_t> blur = makeBlockBlur(frame, w, h);
    GpuPreviewProcessingConfig cfg = buildLookAssistOnConfig(
        fixture, blur, w, h, applyM16LookAssistPreset, true);

    /* Run on a fresh std::thread so the thread-local PointwiseFastTables cache
     * starts cold regardless of what previous tests ran on the main thread. */
    std::string threadFailure;
    std::thread worker([&]() {
        try
        {
            auto verify = [&](const GpuPreviewProcessingConfig & c, bool expectRebuild) {
                std::vector<uint16_t> oracle(frame.size(), 0);
                std::vector<uint16_t> fast(frame.size(), 0);
                gpuPreviewProcessingApplyCpuReference(c, frame.data(), oracle.data(), w, h);
                gpuPreviewProcessingApplyCpuReferenceTimed(c, frame.data(), fast.data(), w, h, nullptr);
                ASSERT_EQ(expectRebuild, gpuPreviewProcessingPointwiseLastDispatch().tablesRebuilt);
                int first = -1;
                ASSERT_EQ(0, maxAbsDiff16(fast, oracle, &first));
            };

            /* First call builds tables; second call with identical config hits cache. */
            verify(cfg, true);
            verify(cfg, false);

            /* Mutate toningGain without updating signature -> cache MUST detect and rebuild. */
            cfg.applyToning = true;
            cfg.toningGain[0] = 0.5f;
            cfg.toningGain[1] = 0.75f;
            cfg.toningGain[2] = 0.9f;
            verify(cfg, true);
            verify(cfg, false);

            /* Prime the cache directly from a QByteArray::fromRawData() buffer with
             * distinct bytes (expect rebuild, then cache hit), then mutate that same
             * backing buffer in place -> owned key copy MUST detect and rebuild! */
            std::vector<uint16_t> rawLevels(65536u);
            for (int i = 0; i < 65536; ++i) rawLevels[static_cast<size_t>(i)] = static_cast<uint16_t>((i * 5 + 17) & 0xFFFF);
            cfg.levelsLut = QByteArray::fromRawData(
                reinterpret_cast<const char *>(rawLevels.data()),
                static_cast<int>(rawLevels.size() * sizeof(uint16_t)));
            verify(cfg, true);  /* distinct bytes -> builds & caches from fromRawData */
            verify(cfg, false); /* identical bytes -> cache hit */
            for (int i = 0; i < 65536; ++i) rawLevels[static_cast<size_t>(i)] = static_cast<uint16_t>((i * 3) & 0xFFFF);
            verify(cfg, true);  /* mutated in place at same address -> MUST rebuild */
            verify(cfg, false);

            /* Prime the cache from a QByteArray with distinct bytes while holding a
             * pre-retained writable .data() pointer (expect rebuild, then cache hit),
             * then mutate through that pointer in place -> MUST detect and rebuild! */
            QByteArray ownedLevels(static_cast<int>(65536u * sizeof(uint16_t)), Qt::Uninitialized);
            uint16_t * retainedWritable = reinterpret_cast<uint16_t *>(ownedLevels.data());
            for (int i = 0; i < 65536; ++i) retainedWritable[i] = static_cast<uint16_t>((i * 7 + 31) & 0xFFFF);
            cfg.levelsLut = ownedLevels;
            verify(cfg, true);  /* distinct bytes -> builds & caches while pointer retained */
            verify(cfg, false); /* identical bytes -> cache hit */
            for (int i = 0; i < 65536; ++i) retainedWritable[i] = static_cast<uint16_t>(65535 - i);
            verify(cfg, true);  /* mutated through pre-retained pointer -> MUST rebuild */
            verify(cfg, false);

            /* Clear matrixLutRawR to exercise the fallback clamped matrix table path. */
            cfg.matrixLutRawR.clear();
            verify(cfg, true);
            verify(cfg, false);
        }
        catch (const std::exception & ex)
        {
            threadFailure = ex.what();
        }
    });
    worker.join();
    if (!threadFailure.empty())
    {
        ::minitest::fail(__FILE__, __LINE__, "worker cache checks passed", threadFailure);
    }
}

TEST(PrepPointwiseFast, AttachFrameStateSharesUnchangedBlurAndRefreshesOnRecompute)
{
    MlvPipelineFixture fixture;
    openFixture(fixture);
    processingObject_t * p = fixture.processing();
    ASSERT_TRUE(p != nullptr);
    configureBaseSubset(p);
    applyM16LookAssistPreset(p);
    (void)fixture.renderFrame16(0, 1);
    const int w = fixture.width();
    const int h = fixture.height();
    QString reason;
    const GpuPreviewProcessingConfig base = gpuPreviewProcessingBuildConfig(p, &reason);
    ASSERT_TRUE(base.enabled && base.applyShadowsHighlights);
    const uint64_t gen0 = processingGetShadowsHighlightsBlurGeneration(p);
    ASSERT_TRUE(gen0 > 0);

    GpuPreviewProcessingConfig a = base;
    GpuPreviewProcessingConfig b = base;
    ASSERT_TRUE(gpuPreviewProcessingAttachFrameState(&a, p, w, h, &reason));
    ASSERT_TRUE(gpuPreviewProcessingAttachFrameState(&b, p, w, h, &reason));
    ASSERT_EQ(a.shadowsHighlightsBlur.size(), b.shadowsHighlightsBlur.size());
    /* Unchanged blur generation -> COW-shared buffer (zero deep copy!). */
    ASSERT_TRUE(a.shadowsHighlightsBlur.constData() == b.shadowsHighlightsBlur.constData());

    /* Refresh blur from a different frame -> generation advances and new snapshot is created. */
    std::vector<uint16_t> diffFrame = makeSyntheticFrame(w, h, 0xBEEFu);
    ASSERT_NE(0, processingRefreshShadowsHighlightsBlurFromRgb16(p, diffFrame.data(), w, h, 1, 0));
    const uint64_t gen1 = processingGetShadowsHighlightsBlurGeneration(p);
    ASSERT_TRUE(gen1 > gen0);

    GpuPreviewProcessingConfig c = base;
    ASSERT_TRUE(gpuPreviewProcessingAttachFrameState(&c, p, w, h, &reason));
    ASSERT_TRUE(c.shadowsHighlightsBlur.constData() != a.shadowsHighlightsBlur.constData());
    ASSERT_EQ(a.shadowsHighlightsBlur.size(), c.shadowsHighlightsBlur.size());
}

TEST(PrepPointwiseFast, StretchAvirPackedRgb8StrideCopiesExactRowsAtNonMultipleOf4Widths)
{
    const int srcW = 27;
    const int srcH = 19;
    std::vector<uint8_t> src(static_cast<size_t>(srcW) * static_cast<size_t>(srcH) * 3u);
    for (int y = 0; y < srcH; ++y)
    {
        for (int x = 0; x < srcW; ++x)
        {
            const size_t idx = (static_cast<size_t>(y) * static_cast<size_t>(srcW) + static_cast<size_t>(x)) * 3u;
            src[idx + 0] = static_cast<uint8_t>((x * 9 + y * 5 + 11) & 0xFF);
            src[idx + 1] = static_cast<uint8_t>((x * 3 + y * 13 + 71) & 0xFF);
            src[idx + 2] = static_cast<uint8_t>((x * 17 + y * 7 + 149) & 0xFF);
        }
    }

    const struct { int outW; int outH; } cases[] = {
        { 13, 9 },
        { 101, 17 },
    };
    avir::CImageResizerParamsUltra roptions;
    avir::CImageResizer<> resizer(8, 0, roptions);
    for (const auto & c : cases)
    {
        const int packedBpl = c.outW * 3;
        const int expectedAlignedBpl = (packedBpl + 3) & ~3;
        ASSERT_TRUE(expectedAlignedBpl > packedBpl);

        /* Pre-poison a larger pooled backing buffer so stale 0xA5 bytes sit right
         * past backing.size() in its capacity (reproducing the pooled-vector hazard). */
        const size_t packedBytes = static_cast<size_t>(packedBpl) * static_cast<size_t>(c.outH);
        std::vector<uint8_t> backing(packedBytes + 256u, 0xA5u);
        backing.resize(packedBytes);

        avir::CImageResizerVars vars; /* nullptr ThreadPool: single-threaded deterministic run */
        resizer.resizeImage(src.data(), srcW, srcH, 0,
                            backing.data(), c.outW, c.outH, 3, 0, &vars);

        const QImage displayImage = playbackWrapRgb8Image(backing.data(), c.outW, c.outH);
        ASSERT_FALSE(displayImage.isNull());
        ASSERT_EQ(packedBpl, displayImage.bytesPerLine());

        /* Copy into a pre-poisoned pooled preparedImage buffer. */
        const size_t alignedBytes = static_cast<size_t>(expectedAlignedBpl) * static_cast<size_t>(c.outH);
        std::vector<uint8_t> prepared(alignedBytes + 128u, 0x5Au);
        int actualBpl = 0;
        ASSERT_TRUE(playbackCopyRgb8ImageToAlignedBuffer(displayImage, prepared, &actualBpl));
        ASSERT_EQ(expectedAlignedBpl, actualBpl);
        ASSERT_EQ(alignedBytes, prepared.size());

        for (int y = 0; y < c.outH; ++y)
        {
            const uint8_t * expectedRow = backing.data() + static_cast<size_t>(y) * static_cast<size_t>(packedBpl);
            const uint8_t * actualRow = prepared.data() + static_cast<size_t>(y) * static_cast<size_t>(expectedAlignedBpl);
            ASSERT_EQ(0, std::memcmp(actualRow, expectedRow, static_cast<size_t>(packedBpl)));
            for (int p = packedBpl; p < expectedAlignedBpl; ++p)
            {
                ASSERT_EQ(0u, static_cast<unsigned>(actualRow[p]));
            }
        }
    }
}
