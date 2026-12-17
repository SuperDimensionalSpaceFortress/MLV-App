#include "../common/minitest.h"
#include "../common/test_artifacts.h"

#include "mlv_pipeline_fixture.h"

#include "../../platform/qt/DualIsoPreviewMask.h"
#include "../../platform/qt/AmazePreviewMask.h"
#include "../../platform/qt/GpuPreviewProcessing.h"
#include "../../src/processing/raw_processing.h"
#include "../../src/processing/rbfilter/rbf_wrapper.h"
#include "../../src/debayer/debayer.h"
#include "../../src/mlv/video_mlv.h"
#include "../../src/debug/StageTiming.h"

#include <QtGlobal>
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

/* PLAYBACK-SH-OFF-CPU-PATH-1: the quarter-res shadows/highlights frame state
 * must reproduce the legacy full-res frame state (debayerBasicU16 +
 * processingRefreshShadowsHighlightsBlurFromRgb16 in the standard x1 preview
 * lane) BIT-EXACTLY. Tolerance: 0 LSB on every channel of every pixel. */

namespace {

void open_fixture(MlvPipelineFixture & fixture)
{
    QString error_message;
    ASSERT_TRUE(fixture.openTinyDualIso(&error_message));
    ASSERT_TRUE(fixture.loadReceipt(QStringLiteral("tests/fixtures/receipts/tiny_dual_iso_hq.marxml"), &error_message));
    ASSERT_TRUE(fixture.applyReceipt(&error_message));
    processingObject_t * processing = fixture.processing();
    processingAllowCreativeAdjustments(processing);
    /* The owner's Look Assist night preset S/H (32 / -26). */
    processingSetShadows(processing, 0.32);
    processingSetHighlights(processing, -0.26);
    (void)fixture.renderFrame16(0, /*threads=*/1);
}

/* The exact preview state RenderFrameThread sets around the fast S/H refresh. */
struct PreviewState
{
    int mode;
    int aggressive;
    int scale;
    explicit PreviewState(int scaleFactor, int aggressiveMode = -1)
        : mode(processingPlaybackPreviewModeEnabled())
        , aggressive(processingPlaybackAggressivePreviewModeEnabled())
        , scale(processingPlaybackPreviewScaleFactor())
    {
        processingSetPlaybackPreviewMode(1);
        processingSetPlaybackAggressivePreviewMode(
            aggressiveMode >= 0 ? aggressiveMode : (mlvPlaybackAggressivePreviewMode() != 0 ? 1 : 0));
        processingSetPlaybackPreviewScaleFactor(scaleFactor);
    }
    ~PreviewState()
    {
        processingSetPlaybackPreviewScaleFactor(scale);
        processingSetPlaybackAggressivePreviewMode(aggressive);
        processingSetPlaybackPreviewMode(mode);
    }
};

double median(std::vector<double> v)
{
    if (v.empty()) return 0.0;
    std::sort(v.begin(), v.end());
    return v[v.size() / 2];
}

int host_threads()
{
    return qBound(1, static_cast<int>(std::thread::hardware_concurrency()), 16);
}

/* Legacy path: what RenderFrameThread ran per frame before this card. */
std::vector<uint16_t> legacy_full_res_blur(processingObject_t * processing,
                                           std::vector<uint16_t> & bayer,
                                           int w, int h, int threads, int bitShift)
{
    std::vector<uint16_t> rgb(static_cast<size_t>(w) * h * 3u);
    debayerBasicU16(rgb.data(), bayer.data(), w, h, threads, bitShift);
    PreviewState state(1);
    ASSERT_NE(0, processingRefreshShadowsHighlightsBlurFromRgb16(processing, rgb.data(), w, h, threads, 0));
    ASSERT_EQ(1, processingGetLastShadowsHighlightsQuarterresPathTakenForTesting());
    const uint16_t * blur = nullptr;
    int bw = 0, bh = 0;
    ASSERT_NE(0, processingGetShadowsHighlightsBlurData(processing, &blur, &bw, &bh, nullptr));
    ASSERT_EQ(w, bw);
    ASSERT_EQ(h, bh);
    return std::vector<uint16_t>(blur, blur + static_cast<size_t>(w) * h * 3u);
}

/* New path: quarter-only refresh, then the exact expander. */
std::vector<uint16_t> quarter_blur(processingObject_t * processing,
                                   std::vector<uint16_t> & bayer,
                                   int w, int h, int threads, int bitShift,
                                   int * qwOut = nullptr, int * qhOut = nullptr)
{
    PreviewState state(1);
    ASSERT_NE(0, processingShadowsHighlightsQuarterFrameStateEligible(w, h));
    ASSERT_NE(0, processingRefreshShadowsHighlightsQuarterBlurFromBayer16(processing, bayer.data(), w, h, threads, bitShift));
    const uint16_t * quarter = nullptr;
    int qw = 0, qh = 0, fw = 0, fh = 0;
    ASSERT_NE(0, processingGetShadowsHighlightsQuarterBlurData(processing, &quarter, &qw, &qh, &fw, &fh));
    ASSERT_EQ(w / 4, qw);
    ASSERT_EQ(h / 4, qh);
    ASSERT_EQ(w, fw);
    ASSERT_EQ(h, fh);
    if (qwOut) *qwOut = qw;
    if (qhOut) *qhOut = qh;
    std::vector<uint16_t> full(static_cast<size_t>(w) * h * 3u, 0);
    ASSERT_NE(0, processingExpandShadowsHighlightsQuarterBlur(quarter, qw, qh, full.data(), w, h, threads));
    return full;
}

struct ChannelDiff
{
    int maxAbs[3] = { 0, 0, 0 };
    double meanAbs[3] = { 0.0, 0.0, 0.0 };
    size_t differing = 0;
};

ChannelDiff diff_rgb16(const std::vector<uint16_t> & a, const std::vector<uint16_t> & b)
{
    ChannelDiff d;
    ASSERT_EQ(a.size(), b.size());
    double sum[3] = { 0.0, 0.0, 0.0 };
    for (size_t i = 0; i < a.size(); ++i)
    {
        const int delta = std::abs(static_cast<int>(a[i]) - static_cast<int>(b[i]));
        const int c = static_cast<int>(i % 3u);
        d.maxAbs[c] = std::max(d.maxAbs[c], delta);
        sum[c] += delta;
        if (delta) ++d.differing;
    }
    const double n = static_cast<double>(a.size() / 3u);
    for (int c = 0; c < 3; ++c) d.meanAbs[c] = n > 0 ? sum[c] / n : 0.0;
    return d;
}

void record_and_assert_exact(const std::string & label, const ChannelDiff & d)
{
    char buf[256];
    std::snprintf(buf, sizeof(buf), "max_abs=%d/%d/%d mean_abs=%.6f/%.6f/%.6f differing=%zu",
                  d.maxAbs[0], d.maxAbs[1], d.maxAbs[2],
                  d.meanAbs[0], d.meanAbs[1], d.meanAbs[2], d.differing);
    std::printf("[SH-QUARTER-PARITY] %s %s\n", label.c_str(), buf);
    test_artifacts::record("sh_quarter_parity." + label, buf);
    ASSERT_EQ(static_cast<size_t>(0), d.differing);
}

std::vector<uint16_t> synthetic_bayer(int w, int h, unsigned seed, int maxValue)
{
    std::vector<uint16_t> bayer(static_cast<size_t>(w) * h);
    unsigned state = seed;
    for (int y = 0; y < h; ++y)
    {
        for (int x = 0; x < w; ++x)
        {
            state = state * 1664525u + 1013904223u;
            /* Smooth gradient plus noise plus a hard edge, so both the
             * bilateral range term and the clamped borders are exercised. */
            const int base = (x * maxValue) / (w * 2) + (y * maxValue) / (h * 2);
            const int edge = (x > w / 3 && y < (2 * h) / 3) ? maxValue / 3 : 0;
            const int noise = static_cast<int>((state >> 16) % 4096u) - 2048;
            bayer[static_cast<size_t>(y) * w + x] =
                static_cast<uint16_t>(qBound(0, base + edge + noise, maxValue));
        }
    }
    return bayer;
}

} // namespace

TEST(ShFrameStateProxy, QuarterFrameStateMatchesLegacyFullResBlurOnFixtureFrames)
{
    MlvPipelineFixture fixture;
    open_fixture(fixture);
    const int w = fixture.width();
    const int h = fixture.height();
    ASSERT_EQ(0, w % 4);
    ASSERT_EQ(0, h % 4);
    const int bpp = fixture.video()->RAWI.raw_info.bits_per_pixel;
    const int shifts[2] = { 0, 16 - bpp };
    const uint64_t frames = getMlvFrames(fixture.video());
    const uint64_t frameIndices[2] = { 0, frames > 1 ? frames - 1 : 0 };
    /* Each frame runs both bit shifts, and each shift runs single- and
     * multi-threaded across the two frames (4 full-res combinations). */
    for (int fi = 0; fi < 2; ++fi)
    {
        const uint64_t frame = frameIndices[fi];
        std::vector<uint16_t> raw(static_cast<size_t>(w) * h);
        ASSERT_EQ(0, getMlvRawFrameUint16(fixture.video(), frame, raw.data()));
        for (int si = 0; si < 2; ++si)
        {
            const int shift = shifts[si];
            {
                const int threads = ((fi + si) % 2 == 0) ? 1 : host_threads();
                std::vector<uint16_t> legacyBayer = raw;
                std::vector<uint16_t> quarterBayer = raw;
                const std::vector<uint16_t> legacy =
                    legacy_full_res_blur(fixture.processing(), legacyBayer, w, h, threads, shift);
                const std::vector<uint16_t> expanded =
                    quarter_blur(fixture.processing(), quarterBayer, w, h, threads, shift);
                const std::string label = "fixture_f" + std::to_string(frame)
                    + "_shift" + std::to_string(shift) + "_t" + std::to_string(threads);
                record_and_assert_exact(label, diff_rgb16(legacy, expanded));
                /* debayerBasicU16's in-place shift of the Bayer buffer is kept. */
                ASSERT_TRUE(legacyBayer == quarterBayer);
            }
        }
    }
}

TEST(ShFrameStateProxy, QuarterFrameStateMatchesLegacyOnSyntheticSizesAndFullRange)
{
    MlvPipelineFixture fixture;
    open_fixture(fixture);
    const struct { int w; int h; int maxValue; unsigned seed; } cases[] = {
        { 8, 8, 65535, 1u },
        { 64, 48, 16383, 2u },
        { 120, 84, 65535, 3u },
        { 1808 / 4, 2268 / 4 + 1, 65535, 4u },   /* 452 x 568: quarter dims 113 x 142 (odd x) */
    };
    for (const auto & c : cases)
    {
        std::vector<uint16_t> bayer = synthetic_bayer(c.w, c.h, c.seed, c.maxValue);
        std::vector<uint16_t> legacyBayer = bayer;
        std::vector<uint16_t> quarterBayer = bayer;
        const std::vector<uint16_t> legacy =
            legacy_full_res_blur(fixture.processing(), legacyBayer, c.w, c.h, host_threads(), 0);
        const std::vector<uint16_t> expanded =
            quarter_blur(fixture.processing(), quarterBayer, c.w, c.h, host_threads(), 0);
        record_and_assert_exact("synthetic_" + std::to_string(c.w) + "x" + std::to_string(c.h),
                                diff_rgb16(legacy, expanded));
    }
}

TEST(ShFrameStateProxy, PreparedDualIsoSkyMatchesReconstructedGradient)
{
    MlvPipelineFixture fixture;
    open_fixture(fixture);
    auto *processing = fixture.processing();
    constexpr int w = 1808, h = 2268, black = 2047;
    processingSetBlackAndWhiteLevel(processing, black, 16200, 14);
    processingSetShadows(processing, -0.27);
    processingSetHighlights(processing, -0.735);
    // A smooth four-stop bracket. Averaging the unscaled ISO rows crosses
    // 8188, the 16-bit black level, even though the entire sky is lit.
    for (int phase = 0; phase < 4; ++phase)
    {
        std::array<int, 4> bright{};
        for (int k = 0; k < 4; ++k) bright[k] = ((k + phase) & 2) != 0;
        std::vector<uint16_t> src(w * h), reference(w * h), matched(w * h);
        for (int y = 0; y < h; ++y)
            for (int x = 0; x < w; ++x)
            {
                const int signal = 500 + x / 5;
                src[y * w + x] = black + (bright[y & 3] ? 16 : 1) * signal;
                reference[y * w + x] = 4 * (black + signal);
            }
        const auto original = src;
        const auto bad = quarter_blur(processing, src, w, h, 1, 0);
        ASSERT_EQ(0, *std::min_element(bad.begin(), bad.end()));
        ASSERT_TRUE(*std::max_element(bad.begin(), bad.end()) > 0);
        dual_iso_preview::matchMaskRows(src.data(), matched.data(), w, h,
                                        bright, black * 64, 16200 * 64, 0, -4.0, false, 2);
        ASSERT_TRUE(src == original);
        ASSERT_TRUE(matched == reference);
        const auto fixed = quarter_blur(processing, matched, w, h, 2, 0);
        ASSERT_TRUE(*std::min_element(fixed.begin(), fixed.end()) > 0);
        ASSERT_TRUE(fixed == quarter_blur(processing, reference, w, h, 1, 0));
    }
}

TEST(ShFrameStateProxy, ClippedHighRowsUseUnclippedSameColourSignal)
{
    MlvPipelineFixture fixture;
    open_fixture(fixture);
    auto *processing = fixture.processing();
    constexpr int w = 768, h = 96, black = 2048, white = 15000;
    processingSetBlackAndWhiteLevel(processing, black, white, 14);
    processingSetShadows(processing, -0.27);
    processingSetHighlights(processing, -0.735);
    for (int phase = 0; phase < 4; ++phase)
    {
        std::array<int, 4> bright{};
        for (int k = 0; k < 4; ++k) bright[k] = ((k + phase) & 2) != 0;
        for (int ev : {2, 3})
        for (int delta : {0, 8, -8})
        {
            std::vector<uint16_t> src(w * h), reference(w * h), matched(w * h);
            const int gain = 1 << ev;
            for (int y = 0; y < h; ++y)
                for (int x = 0; x < w; ++x)
                {
                    // Ramp across high-ISO clipping, a saturated flat and a hard edge.
                    const int signal = x < 512 ? x * 20 : (x < 704 ? 10000 : 500);
                    const int low = black + signal + delta;
                    const int high = std::min(white, black + signal * gain);
                    src[y * w + x] = bright[y & 3] ? high : low;
                    reference[y * w + x] = 4 * (black + signal) + 4 * delta / gain;
                }
            const auto original = src;
            for (bool reduced : {false, true})
            {
                dual_iso_preview::matchMaskRows(src.data(), matched.data(), w, h,
                    bright, black * 64, white * 64, delta * 64, ev, reduced, 2);
                ASSERT_EQ(reference[600], matched[600]);
                ASSERT_TRUE(matched == reference);
                ASSERT_TRUE(src == original);
            }
            if (delta == 0 && ev == 2)
                ASSERT_TRUE(quarter_blur(processing, matched, w, h, 2, 0) ==
                            quarter_blur(processing, reference, w, h, 1, 0));
        }
    }
}

extern "C" int llrawprocMaskWhiteForTesting(struct raw_info *, int, int, int, int, int);

TEST(ShFrameStateProxy, MaskWhiteFollowsThePreparedSampleDomain)
{
    for (int bits : {10, 12, 14})
    {
        struct raw_info info = {};
        info.bits_per_pixel = bits;
        info.black_level = 2048 >> (14 - bits);
        info.white_level = 6144 >> (14 - bits);
        ASSERT_EQ(15040 * 64, llrawprocMaskWhiteForTesting(&info, info.black_level,
                                                           15040 >> (14 - bits), 0, 100, 400));
        ASSERT_EQ(0, llrawprocMaskWhiteForTesting(&info, info.black_level, 0, 0, 100, 400));
    }
    struct raw_info info = {};
    info.bits_per_pixel = 14;
    info.black_level = 2048;
    info.white_level = 5500;
    // A restricted original and an edited level within the same code width
    // both map the compression endpoint to the promoted playback white.
    for (int iso : {400, 6400})
        ASSERT_EQ(13808 * 64, llrawprocMaskWhiteForTesting(&info, 2048, 5500, 1, 100, iso));
    // Increasing white across the 12/13-bit boundary changes the live affine
    // transform. Apply it to the original 12-bit endpoint, not the slider.
    info.white_level = 7048;
    ASSERT_EQ(6024 * 64, llrawprocMaskWhiteForTesting(&info, 2048, 5500, 1, 100, 400));
    // Editing raw_level below physical sensor clip clamps unclipped sites to 16383,
    // so post-scale codes cannot distinguish physical clipping; disable substitution.
    info.white_level = 6048;
    ASSERT_EQ(16384 * 64, llrawprocMaskWhiteForTesting(&info, 2048, 15000, 1, 100, 400));
}

TEST(ShFrameStateProxy, SensorClippingDoesNotFollowTheEditableWhiteSlider)
{
    const std::array<int, 4> bright{{1, 1, 0, 0}};
    const uint16_t src[] = {8000, 15000, 5000, 6500, 8000, 15000, 5000, 6500};
    uint16_t dst[8]{};
    for (int sliderWhite : {6000, 15000, 16383})
    for (bool reduced : {false, true})
    {
        struct raw_info info = {};
        info.bits_per_pixel = 14;
        info.black_level = 2048;
        info.white_level = sliderWhite;
        const int sensorWhite20 = llrawprocMaskWhiteForTesting(&info, 2048, 15000, 0, 100, 400);
        ASSERT_EQ(15000 * 64, sensorWhite20);
        dual_iso_preview::matchMaskRows(src, dst, 1, 8, bright, 2048 * 64, sensorWhite20,
                                        0, 2.0, reduced, 1);
        ASSERT_EQ(reduced ? 17072 : 14144, dst[4]);
        ASSERT_EQ(26000, dst[5]);
    }
}

TEST(ShFrameStateProxy, ClippedMaskUsesOnlyValidSameColourNeighbours)
{
    const std::array<int, 4> bright{{1, 1, 0, 0}};
    // Two present neighbours (including a zero-valued dark sample) average together;
    // a missing neighbour at an image edge uses only the present neighbour.
    constexpr int black = 2048, white = 15000;
    const uint16_t src[] = {white, white, 11000, 9000, white, white, 13000, 0, white};
    uint16_t dst[9]{};
    dual_iso_preview::matchMaskRows(src, dst, 1, 9, bright, black * 64, white * 64,
                                    0, 2.0, false, 1);
    ASSERT_EQ(44000, dst[0]);
    ASSERT_EQ(36000, dst[1]);
    ASSERT_EQ(48000, dst[4]);
    ASSERT_EQ(21144, dst[5]);
    ASSERT_EQ(0, dst[7]);
    ASSERT_EQ(52000, dst[8]);

    // Neither neighbours below the high-ISO floor nor missing neighbours
    // justify darkening a saturated highlight. Values one code below white
    // keep their own signal even against a much brighter background.
    const uint16_t edge[] = {white, white, 0, 2048, white, white - 1, 0, white};
    dual_iso_preview::matchMaskRows(edge, dst, 1, 8, bright, black * 64, white * 64,
                                    0, 2.0, false, 2);
    ASSERT_EQ(21144, dst[0]);
    ASSERT_EQ(21144, dst[1]);
    ASSERT_EQ(21144, dst[4]);
    ASSERT_EQ(21143, dst[5]);

    const uint16_t validZero[] = {0, 0, 0, 0, white, 0, 10000, 0, 0};
    uint16_t validZeroDst[9]{};
    dual_iso_preview::matchMaskRows(validZero, validZeroDst, 1, 9, bright, black * 64, white * 64,
                                    0, 2.0, false, 1);
    ASSERT_EQ(21144, validZeroDst[4]);

    // When black20 == 0, a zero-valued present neighbor is a valid dark sample.
    const std::array<int, 4> brightZero{{0, 0, 1, 0}};
    const uint16_t zeroBlack[] = {0, 0, 100, 0, 80};
    uint16_t zeroDst[5]{};
    dual_iso_preview::matchMaskRows(zeroBlack, zeroDst, 1, 5, brightZero, 0, 6400,
                                    0, 2.0, false, 1);
    ASSERT_EQ(160, zeroDst[2]);
}

TEST(ShFrameStateProxy, PreparedMaskHonoursDeltaZeroSamplesAndPartialPairs)
{
    const std::array<int, 4> bright{{0, 1, 1, 0}};
    const uint16_t src[] = {0, 2100, 2400, 2600, 2200, 2300};
    uint16_t dst[6]{};
    dual_iso_preview::matchMaskRows(src, dst, 1, 6, bright, 2000 * 64, 15000 * 64,
                                    10 * 64, 1.0, true, 1);
    // The first and third rows share a colour, as do the second and fourth.
    ASSERT_EQ((0 + 8820) / 2, dst[0]);
    ASSERT_EQ(dst[0], dst[2]);
    ASSERT_EQ((8220 + 10380) / 2, dst[1]);
    ASSERT_EQ(dst[1], dst[3]);
    ASSERT_EQ(8780, dst[4]);
    ASSERT_EQ(8620, dst[5]);
}

TEST(ShFrameStateProxy, QuarterFrameStateRefusesOutsideTheStandardX1Lane)
{
    /* The CUDA texture route runs only at scale 1; at scales 2 and 4 (and in
     * aggressive preview, or for sizes that are not multiples of 4) the
     * quarter refresh refuses, so those frames keep the unchanged legacy path. */
    MlvPipelineFixture fixture;
    open_fixture(fixture);
    processingObject_t * processing = fixture.processing();
    std::vector<uint16_t> bayer = synthetic_bayer(64, 48, 7u, 65535);
    for (int scale : { 2, 4 })
    {
        PreviewState state(scale, 0);
        ASSERT_EQ(0, processingShadowsHighlightsQuarterFrameStateEligible(64, 48));
        ASSERT_EQ(0, processingRefreshShadowsHighlightsQuarterBlurFromBayer16(processing, bayer.data(), 64, 48, 1, 0));
    }
    {
        PreviewState state(1, 1);
        ASSERT_EQ(0, processingRefreshShadowsHighlightsQuarterBlurFromBayer16(processing, bayer.data(), 64, 48, 1, 0));
    }
    {
        PreviewState state(1, 0);
        std::vector<uint16_t> odd = synthetic_bayer(66, 48, 8u, 65535);
        ASSERT_EQ(0, processingRefreshShadowsHighlightsQuarterBlurFromBayer16(processing, odd.data(), 66, 48, 1, 0));
        ASSERT_EQ(0, processingRefreshShadowsHighlightsQuarterBlurFromBayer16(processing, odd.data(), 64, 46, 1, 0));
    }
    ASSERT_EQ(0, processingGetShadowsHighlightsQuarterBlurData(processing, nullptr, nullptr, nullptr, nullptr, nullptr));
}

TEST(ShFrameStateProxy, AnyOtherBlurComputationInvalidatesTheQuarterState)
{
    MlvPipelineFixture fixture;
    open_fixture(fixture);
    processingObject_t * processing = fixture.processing();
    std::vector<uint16_t> bayer = synthetic_bayer(64, 48, 9u, 65535);
    std::vector<uint16_t> copy = bayer;
    (void)quarter_blur(processing, copy, 64, 48, 1, 0);
    ASSERT_NE(0, processingGetShadowsHighlightsQuarterBlurData(processing, nullptr, nullptr, nullptr, nullptr, nullptr));
    copy = bayer;
    (void)legacy_full_res_blur(processing, copy, 64, 48, 1, 0);
    ASSERT_EQ(0, processingGetShadowsHighlightsQuarterBlurData(processing, nullptr, nullptr, nullptr, nullptr, nullptr));
    /* A full render (the CPU route) also recomputes and invalidates it. */
    copy = bayer;
    (void)quarter_blur(processing, copy, 64, 48, 1, 0);
    (void)fixture.renderFrame16(1, /*threads=*/1);
    ASSERT_EQ(0, processingGetShadowsHighlightsQuarterBlurData(processing, nullptr, nullptr, nullptr, nullptr, nullptr));
}

TEST(ShFrameStateProxy, StageCostBeforeAndAfterInformational)
{
    /* INFORMATIONAL: per-frame S/H frame-state cost, legacy vs quarter, on
     * THIS host at the fixture's real 1808x2268. Only measurement invariants
     * are asserted; the numbers are host-specific (the hub VM is CPU-
     * contended) and are not a venue claim. */
    MlvPipelineFixture fixture;
    open_fixture(fixture);
    const int w = fixture.width();
    const int h = fixture.height();
    std::vector<uint16_t> raw(static_cast<size_t>(w) * h);
    ASSERT_EQ(0, getMlvRawFrameUint16(fixture.video(), 0, raw.data()));
    const int threads = host_threads();
    const int iterations = 6;
    std::vector<double> legacyDebayer, legacyRefresh, legacyCopy, legacyTotal;
    std::vector<double> quarterRefresh, quarterCopy, quarterTotal;
    std::vector<uint16_t> rgb(static_cast<size_t>(w) * h * 3u);
    for (int i = 0; i < iterations; ++i)
    {
        std::vector<uint16_t> bayer = raw;
        double t0 = mlv_stage_timing_now();
        debayerBasicU16(rgb.data(), bayer.data(), w, h, threads, 0);
        const double t1 = mlv_stage_timing_now();
        {
            PreviewState state(1);
            ASSERT_NE(0, processingRefreshShadowsHighlightsBlurFromRgb16(fixture.processing(), rgb.data(), w, h, threads, 0));
        }
        const double t2 = mlv_stage_timing_now();
        const uint16_t * blur = nullptr;
        int bw = 0, bh = 0;
        ASSERT_NE(0, processingGetShadowsHighlightsBlurData(fixture.processing(), &blur, &bw, &bh, nullptr));
        /* gpuPreviewProcessingAttachFrameState's QByteArray copy. */
        const QByteArray copy(reinterpret_cast<const char *>(blur), static_cast<int>(static_cast<size_t>(bw) * bh * 6u));
        const double t3 = mlv_stage_timing_now();
        ASSERT_TRUE(!copy.isEmpty());
        legacyDebayer.push_back((t1 - t0) * 1000.0);
        legacyRefresh.push_back((t2 - t1) * 1000.0);
        legacyCopy.push_back((t3 - t2) * 1000.0);
        legacyTotal.push_back((t3 - t0) * 1000.0);

        bayer = raw;
        t0 = mlv_stage_timing_now();
        {
            PreviewState state(1);
            ASSERT_NE(0, processingRefreshShadowsHighlightsQuarterBlurFromBayer16(fixture.processing(), bayer.data(), w, h, threads, 0));
        }
        const double q1 = mlv_stage_timing_now();
        const uint16_t * quarter = nullptr;
        int qw = 0, qh = 0;
        ASSERT_NE(0, processingGetShadowsHighlightsQuarterBlurData(fixture.processing(), &quarter, &qw, &qh, nullptr, nullptr));
        const QByteArray qcopy(reinterpret_cast<const char *>(quarter), static_cast<int>(static_cast<size_t>(qw) * qh * 6u));
        const double q2 = mlv_stage_timing_now();
        ASSERT_TRUE(!qcopy.isEmpty());
        quarterRefresh.push_back((q1 - t0) * 1000.0);
        quarterCopy.push_back((q2 - q1) * 1000.0);
        quarterTotal.push_back((q2 - t0) * 1000.0);
    }
    for (size_t i = 0; i < legacyTotal.size(); ++i)
    {
        ASSERT_TRUE(legacyTotal[i] > 0.0 && quarterTotal[i] > 0.0);
    }
    char buf[512];
    std::snprintf(buf, sizeof(buf),
                  "%dx%d threads=%d legacy(debayer=%.2f refresh=%.2f attach_copy=%.2f total=%.2f) "
                  "quarter(refresh=%.2f attach_copy=%.2f total=%.2f) ms, medians of %d; "
                  "full-res blur bytes %zu -> quarter %zu",
                  w, h, threads,
                  median(legacyDebayer), median(legacyRefresh), median(legacyCopy), median(legacyTotal),
                  median(quarterRefresh), median(quarterCopy), median(quarterTotal), iterations,
                  static_cast<size_t>(w) * h * 6u, static_cast<size_t>(w / 4) * (h / 4) * 6u);
    std::printf("[SH-STAGE-COST] %s\n", buf);
    test_artifacts::record("sh_quarter_stage_cost", buf);
}

namespace {

/* The display-shader route: the GPU preview subset (as the display parity
 * tests in test_gpu_preview_processing.cpp configure it) plus the night preset
 * S/H, with LUTs primed by one render. */
GpuPreviewProcessingConfig build_display_config(MlvPipelineFixture & fixture)
{
    processingObject_t * processing = fixture.processing();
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
    processing->vignette_strength = 0;
    processingSetGamut(processing, GAMUT_Rec709);
    processingAllowCreativeAdjustments(processing);
    processingSetShadows(processing, 0.32);
    processingSetHighlights(processing, -0.26);
    (void)fixture.renderFrame16(1, /*threads=*/1);
    QString reason;
    if (!gpuPreviewProcessingIsSupported(processing, &reason))
    {
        ::minitest::fail(__FILE__, __LINE__, "gpuPreviewProcessingIsSupported", reason.toStdString());
    }
    GpuPreviewProcessingConfig config = gpuPreviewProcessingBuildConfig(processing, &reason);
    ASSERT_TRUE(config.enabled);
    ASSERT_TRUE(config.applyShadowsHighlights);
    return config;
}

struct AttachedPair
{
    GpuPreviewProcessingConfig full;
    GpuPreviewProcessingConfig quarter;
    std::vector<uint16_t> frame;   /* debayered display input */
};

AttachedPair attach_full_and_quarter(MlvPipelineFixture & fixture, uint64_t frameIndex)
{
    AttachedPair pair;
    const GpuPreviewProcessingConfig base = build_display_config(fixture);
    processingObject_t * processing = fixture.processing();
    const int w = fixture.width();
    const int h = fixture.height();
    std::vector<uint16_t> raw(static_cast<size_t>(w) * h);
    ASSERT_EQ(0, getMlvRawFrameUint16(fixture.video(), frameIndex, raw.data()));
    QString reason;
    /* RenderFrameThread's shift for non-HQ-dual-ISO frames: 16 - bits_per_pixel. */
    const int shift = 16 - fixture.video()->RAWI.raw_info.bits_per_pixel;

    std::vector<uint16_t> legacyBayer = raw;
    (void)legacy_full_res_blur(processing, legacyBayer, w, h, host_threads(), shift);
    pair.full = base;
    ASSERT_TRUE(gpuPreviewProcessingAttachFrameState(&pair.full, processing, w, h, &reason));
    ASSERT_TRUE(!pair.full.shadowsHighlightsBlurQuarter);
    ASSERT_EQ(static_cast<int>(static_cast<size_t>(w) * h * 6u), pair.full.shadowsHighlightsBlur.size());

    std::vector<uint16_t> quarterBayer = raw;
    (void)quarter_blur(processing, quarterBayer, w, h, host_threads(), shift);
    pair.quarter = base;
    ASSERT_TRUE(gpuPreviewProcessingAttachFrameState(&pair.quarter, processing, w, h, &reason));
    ASSERT_TRUE(pair.quarter.shadowsHighlightsBlurQuarter);
    ASSERT_EQ(static_cast<int>(static_cast<size_t>(w / 4) * (h / 4) * 6u), pair.quarter.shadowsHighlightsBlur.size());
    ASSERT_TRUE(gpuPreviewProcessingHasShadowsHighlightsFrameState(pair.quarter, w, h));

    pair.frame.assign(static_cast<size_t>(w) * h * 3u, 0);
    debayerBasicU16(pair.frame.data(), legacyBayer.data(), w, h, 1, 0);
    return pair;
}

} // namespace

TEST(ShFrameStateProxy, CpuReferenceWithQuarterFrameStateMatchesFullResFrameState)
{
    MlvPipelineFixture fixture;
    open_fixture(fixture);
    const int w = fixture.width();
    const int h = fixture.height();
    const AttachedPair pair = attach_full_and_quarter(fixture, 1);
    GpuPreviewProcessingConfig expanded;
    const GpuPreviewProcessingConfig & resolved =
        gpuPreviewProcessingResolveFullResShadowsHighlightsBlur(pair.quarter, w, h, &expanded);
    ASSERT_TRUE(!resolved.shadowsHighlightsBlurQuarter);
    ASSERT_TRUE(resolved.shadowsHighlightsBlur == pair.full.shadowsHighlightsBlur);

    std::vector<uint16_t> fromFull(pair.frame.size(), 0);
    std::vector<uint16_t> fromQuarter(pair.frame.size(), 0);
    gpuPreviewProcessingApplyCpuReference(pair.full, pair.frame.data(), fromFull.data(), w, h);
    gpuPreviewProcessingApplyCpuReference(pair.quarter, pair.frame.data(), fromQuarter.data(), w, h);
    record_and_assert_exact("cpu_reference_picture", diff_rgb16(fromFull, fromQuarter));

    /* S/H is visibly active in this picture (so the parity is not vacuous). */
    GpuPreviewProcessingConfig shOff = pair.full;
    shOff.applyShadowsHighlights = false;
    std::vector<uint16_t> noSh(pair.frame.size(), 0);
    gpuPreviewProcessingApplyCpuReference(shOff, pair.frame.data(), noSh.data(), w, h);
    ASSERT_TRUE(noSh != fromFull);
}

TEST(ShFrameStateProxy, RbfParallelVerticalLeavesFixtureExportFramesUnchanged)
{
    /* PLAYBACK-SH-RBF-PARALLEL-1: the processed-export path
     * (getMlvProcessedFrame16) with the HQ receipt, Look Assist S/H and the
     * RBF denoiser must be byte-identical with the serial vertical passes. */
    MlvPipelineFixture fixture;
    open_fixture(fixture);
    processingObject_t * processing = fixture.processing();
    auto render = [&](int mode, uint64_t frame, int luma) {
        recursive_bf_set_parallel_vertical_override(mode);
        processing->rbfDenoiserLuma = luma;
        processing->rbfDenoiserChroma = luma / 2;
        processing->rbfDenoiserRange = 55;
        return fixture.renderFrame16(frame, host_threads());
    };
    for (uint64_t frame = 0; frame < 2; ++frame)
    {
        const std::vector<uint16_t> serial = render(0, frame, 60);
        /* Not vacuous: the RBF denoiser and S/H each change this export frame. */
        ASSERT_TRUE(render(0, frame, 0) != serial);
        processingSetShadows(processing, 0.0);
        processingSetHighlights(processing, 0.0);
        ASSERT_TRUE(render(0, frame, 60) != serial);
        processingSetShadows(processing, 0.32);
        processingSetHighlights(processing, -0.26);
        record_and_assert_exact("export_frame_serial_vs_parallel_vertical", diff_rgb16(serial, render(1, frame, 60)));
    }
    recursive_bf_set_parallel_vertical_override(-1);
}

TEST(ShFrameStateProxy, DisplayShaderWithQuarterFrameStateMatchesFullResFrameState)
{
    /* The live CUDA texture-present presenters draw through this display
     * shader + binding path (gpuPreviewProcessingApplyDisplayGpuOffscreen uses
     * the same Update/Bind functions). Quarter-res frame state must give the
     * same 16-bit output as the legacy full-res frame state. */
    MlvPipelineFixture fixture;
    open_fixture(fixture);
    const int w = fixture.width();
    const int h = fixture.height();
    const AttachedPair pair = attach_full_and_quarter(fixture, 1);

    qputenv("MLVAPP_GPU_PREVIEW_ALLOW_SOFTWARE", QByteArray("1"));
    std::vector<uint16_t> fromFull(pair.frame.size(), 0);
    std::vector<uint16_t> fromQuarter(pair.frame.size(), 0);
    QString reason;
    QString renderer;
    if (!gpuPreviewProcessingApplyDisplayGpuOffscreen(pair.full, pair.frame.data(), fromFull.data(), w, h, &reason, &renderer))
    {
        const GpuPreviewProcessingBackendAvailability availability = gpuPreviewProcessingProbeGpuBackend();
        if (availability.available)
        {
            ::minitest::fail(__FILE__, __LINE__, "display shader failed on a working GL backend", reason.toStdString());
        }
        /* The hosted "Display parity (software GL required, never skipped)"
         * step sets this: there an unavailable backend is a failure, not a skip. */
        if (qEnvironmentVariableIntValue("MLVAPP_REQUIRE_DISPLAY_PARITY_GL") != 0)
        {
            ::minitest::fail(__FILE__, __LINE__,
                             "MLVAPP_REQUIRE_DISPLAY_PARITY_GL is set but the display shader cannot run",
                             availability.reason.toStdString());
        }
        SKIP_TEST(std::string("no GL backend: ") + availability.reason.toStdString());
    }
    ASSERT_TRUE(gpuPreviewProcessingApplyDisplayGpuOffscreen(pair.quarter, pair.frame.data(), fromQuarter.data(), w, h, &reason, &renderer));
    std::printf("[SH-QUARTER-PARITY] display renderer=%s\n", renderer.toStdString().c_str());
    record_and_assert_exact("display_shader_picture", diff_rgb16(fromFull, fromQuarter));

    GpuPreviewProcessingConfig shOff = pair.full;
    shOff.applyShadowsHighlights = false;
    std::vector<uint16_t> noSh(pair.frame.size(), 0);
    ASSERT_TRUE(gpuPreviewProcessingApplyDisplayGpuOffscreen(shOff, pair.frame.data(), noSh.data(), w, h, &reason, &renderer));
    ASSERT_TRUE(noSh != fromFull);

    /* Kill-switch shape: frame state never attached -> the shader leaves S/H
     * out exactly as before (pre-fix look), quarter or not. */
    GpuPreviewProcessingConfig bypassed = build_display_config(fixture);
    std::vector<uint16_t> bypassedOut(pair.frame.size(), 0);
    ASSERT_TRUE(gpuPreviewProcessingApplyDisplayGpuOffscreen(bypassed, pair.frame.data(), bypassedOut.data(), w, h, &reason, &renderer));
    ASSERT_TRUE(bypassedOut == noSh);
}

#ifdef MLV_TEST_MASK_ALLOCATION
extern "C" void processingFailMaskResizeForTesting(int ordinal);
extern "C" void failNextRbfWorkspaceForTesting();

TEST(ShFrameStateProxy, FailedCpuProcessingCannotCacheOrPackOldPixels)
{
    for (int depth : {16, 8})
    {
        MlvPipelineFixture fixture;
        QString error;
        ASSERT_TRUE(fixture.openTinyDualIso(&error));
        ASSERT_TRUE(fixture.loadReceipt(QStringLiteral("tests/fixtures/receipts/tiny_dual_iso_hq.marxml"), &error));
        ASSERT_TRUE(fixture.applyReceipt(&error));
        auto *video = fixture.video();
        auto *processing = fixture.processing();
        processingAllowCreativeAdjustments(processing);
        processingSetShadows(processing, 0.32);
        // Grain forces the 8-bit caller through the 16-bit packdown.
        if (depth == 8) processing->grainStrength = 2;
        const size_t words = fixture.width() * fixture.height() * 3;
        std::vector<uint16_t> full(words, 0xaaaa);
        std::vector<uint8_t> packed(words, 0xaa);
        processingFailMaskResizeForTesting(1);
        if (depth == 16) getMlvProcessedFrame16(video, 0, full.data(), 1);
        else getMlvProcessedFrame8(video, 0, packed.data(), 1);
        processingFailMaskResizeForTesting(0);
        ASSERT_FALSE(video->current_processed_frame_active);
        ASSERT_FALSE(video->current_processed_frame_8bit_active);
        if (depth == 16)
        {
            ASSERT_TRUE(std::all_of(full.begin(), full.end(), [](uint16_t v) { return v == 0; }));
            getMlvProcessedFrame16(video, 0, full.data(), 1);
            ASSERT_TRUE(std::any_of(full.begin(), full.end(), [](uint16_t v) { return v != 0; }));
        }
        else
        {
            ASSERT_TRUE(std::all_of(packed.begin(), packed.end(), [](uint8_t v) { return v == 0; }));
            getMlvProcessedFrame8(video, 0, packed.data(), 1);
            ASSERT_TRUE(std::any_of(packed.begin(), packed.end(), [](uint8_t v) { return v != 0; }));
        }
    }
}

TEST(ShFrameStateProxy, RefusedDirect8FrameClearsLegacyOutputAndCanRetry)
{
    MlvPipelineFixture fixture;
    QString error;
    ASSERT_TRUE(fixture.openTinyDualIso(&error));
    auto *video = fixture.video();
    auto *processing = fixture.processing();
    processingAllowCreativeAdjustments(processing);
    processing->use_cam_matrix = 1;
    processingSetShadows(processing, 0.32);
    ASSERT_TRUE(processingCanUseDirect8BitOutput(processing));

    const size_t bytes = static_cast<size_t>(fixture.width()) * fixture.height() * 3u;
    std::vector<uint8_t> output(bytes + 1u, 0xaa);
    processingFailMaskResizeForTesting(1);
    getMlvProcessedFrame8(video, 0, output.data(), 1);
    processingFailMaskResizeForTesting(0);

    ASSERT_FALSE(video->current_processed_frame_8bit_active);
    ASSERT_TRUE(std::all_of(output.begin(), output.end() - 1, [](uint8_t value) { return value == 0; }));
    ASSERT_EQ(0xaa, output.back());
    getMlvProcessedFrame8(video, 0, output.data(), 1);
    ASSERT_TRUE(std::any_of(output.begin(), output.end() - 1, [](uint8_t value) { return value != 0; }));
    ASSERT_EQ(0xaa, output.back());

    {
        MlvPipelineFixture statusFixture;
        QString statusError;
        ASSERT_TRUE(statusFixture.openTinyDualIso(&statusError));
        auto *statusVideo = statusFixture.video();
        auto *statusProcessing = statusFixture.processing();
        processingAllowCreativeAdjustments(statusProcessing);
        statusProcessing->use_cam_matrix = 1;
        processingSetShadows(statusProcessing, 0.32);
        ASSERT_TRUE(processingCanUseDirect8BitOutput(statusProcessing));

        std::fill(output.begin(), output.end(), 0xaa);
        processingFailMaskResizeForTesting(1);
        ASSERT_EQ(0, getMlvProcessedFrame8WithStatus(statusVideo, 0, output.data(), 1));
        processingFailMaskResizeForTesting(0);
        ASSERT_FALSE(statusVideo->current_processed_frame_8bit_active);
        ASSERT_TRUE(std::all_of(output.begin(), output.end() - 1, [](uint8_t value) { return value == 0; }));
        ASSERT_EQ(0xaa, output.back());
        ASSERT_EQ(1, getMlvProcessedFrame8WithStatus(statusVideo, 0, output.data(), 1));
        ASSERT_TRUE(std::any_of(output.begin(), output.end() - 1, [](uint8_t value) { return value != 0; }));
        ASSERT_EQ(0xaa, output.back());
    }
}

TEST(ShFrameStateProxy, RawFrameFloatWithStatusRejectsNullAndInvalidInput)
{
    std::array<float, 4> out{};
    ASSERT_EQ(0, getMlvRawFrameFloatWithStatus(nullptr, 0, out.data()));
    MlvPipelineFixture fixture;
    QString error;
    ASSERT_TRUE(fixture.openTinyDualIso(&error));
    ASSERT_EQ(0, getMlvRawFrameFloatWithStatus(fixture.video(), 0, nullptr));
    std::vector<float> valid(static_cast<size_t>(fixture.width()) * fixture.height(), 0.0f);
    ASSERT_EQ(1, getMlvRawFrameFloatWithStatus(fixture.video(), 0, valid.data()));
}

TEST(ShFrameStateProxy, SmallMasksMatchColdAndWarmWorkers)
{
    // A 64x36 image uses a 16x9 mask. Warmed scratch used to hide a cold refusal.
    const int w = 16, h = 9;
    std::vector<uint16_t> input(w * (h+1) * 3, 4096), cold(w*h*3, 65535), warm(cold.size(), 0);
    std::vector<uint16_t> bigger(input.size());
    std::thread worker([&] {
        recursive_bf_wrap(input.data(), cold.data(), .0025f, .16f, w, h, 3);
        recursive_bf_wrap(input.data(), bigger.data(), .0025f, .16f, w, h+1, 3);
        recursive_bf_wrap(input.data(), warm.data(), .0025f, .16f, w, h, 3);
    });
    worker.join();
    ASSERT_TRUE(cold == warm);
    ASSERT_TRUE(std::find(cold.begin(), cold.end(), 65535) == cold.end());
    for (int width : {2, 3, 8, 9})
    for (int height : {2, 3, 8, 9})
    {
        std::fill(cold.begin(), cold.end(), 65535);
        ASSERT_TRUE(recursive_bf_wrap(input.data(), cold.data(), .0025f, .16f, width, height, 3));
        const auto end = cold.begin() + width * height * 3;
        ASSERT_TRUE(std::find(cold.begin(), end, 65535) == end);
        ASSERT_TRUE(std::all_of(end, cold.end(), [](uint16_t v) { return v == 65535; }));
    }
    ASSERT_FALSE(recursive_bf_wrap(input.data(), cold.data(), .0025f, .16f, 1, 9, 3));
    ASSERT_FALSE(recursive_bf_wrap(input.data(), cold.data(), .0025f, .16f, 16, 10000, 3));
}

TEST(ShFrameStateProxy, FullAmazeFilterWorkspaceFailureIsRecoverable)
{
    MlvPipelineFixture fixture;
    open_fixture(fixture);
    auto *processing = fixture.processing();
    auto config = build_display_config(fixture);
    ASSERT_TRUE(config.applyShadowsHighlights);
    bool threw = false, accepted = false, published = false, recovered = false;
    std::thread worker([&] {
        PreviewState state(1, 0);
        std::vector<uint16_t> scratch;
        std::vector<float> bayer(128 * 96, 12000.0f);
        failNextRbfWorkspaceForTesting();
        try {
            accepted = amaze_preview::refreshMask(processing, bayer, 128, 96, 1, scratch);
        } catch (const std::bad_alloc &) {
            threw = true;
        }
        published = processingGetShadowsHighlightsBlurData(processing, nullptr, nullptr, nullptr, nullptr);
        recovered = amaze_preview::refreshMask(processing, bayer, 128, 96, 1, scratch);
    });
    worker.join();
    ASSERT_FALSE(threw);
    ASSERT_FALSE(accepted);
    ASSERT_FALSE(published);
    ASSERT_TRUE(recovered);
}


TEST(ShFrameStateProxy, FailedFullAmazeMaskResizeWithholdsTheFrameAndCanRetry)
{
    MlvPipelineFixture fixture;
    open_fixture(fixture);
    auto *processing = fixture.processing();
    GpuPreviewProcessingConfig config = build_display_config(fixture);
    ASSERT_TRUE(config.applyShadowsHighlights);
    std::vector<uint16_t> scratch;
    QString reason;
    for (int scale : {1, 2})
    {
        PreviewState state(scale, 0);
        const int allocations = scale == 1 ? 5 : 3;
        for (int failAt = 1; failAt <= allocations; ++failAt)
        {
            // Change all scratch sizes on each iteration, including quarter to half.
            const int w = 128 + 8 * failAt, h = 96 + 8 * failAt;
            std::vector<float> bayer(w * h, 12000.0f);
            ASSERT_TRUE(processingShadowsHighlightsQuarterFrameStateEligible(w, h) == (scale == 1));
            processingFailMaskResizeForTesting(failAt);
            const bool refreshed = amaze_preview::refreshMask(processing, bayer, w, h, 1, scratch);
            processingFailMaskResizeForTesting(0);
            ASSERT_FALSE(refreshed);
            ASSERT_FALSE(processingGetShadowsHighlightsBlurData(processing, nullptr, nullptr, nullptr, nullptr));
            ASSERT_FALSE(gpuPreviewProcessingAttachFrameState(&config, processing, w, h, &reason));
            ASSERT_FALSE(config.shadowsHighlightsFrameStateReady);
            ASSERT_TRUE(amaze_preview::refreshMask(processing, bayer, w, h, 1, scratch));
            ASSERT_TRUE(gpuPreviewProcessingAttachFrameState(&config, processing, w, h, &reason));
        }
    }
}
#endif

TEST(ShFrameStateProxy, FullAmazeRefreshAfterReducedPlaybackUsesCurrentPreWhiteBalanceBayer)
{
    MlvPipelineFixture fixture;
    open_fixture(fixture);
    auto *processing = fixture.processing();
    GpuPreviewProcessingConfig config = build_display_config(fixture);
    ASSERT_TRUE(config.applyShadowsHighlights);
    const int w = 64, h = 48;
    std::vector<uint16_t> reduced(w * h * 3 / 4, 9000);
    std::vector<float> bayer(w * h, 12000.0f);
    const auto original = bayer;
    std::vector<uint16_t> scratch;
    QString reason;
    {
        PreviewState half(2);
        ASSERT_TRUE(processingRefreshShadowsHighlightsBlurFromRgb16(
            processing, reduced.data(), w/2, h/2, 1, 0));
    }
    // A reduced mask cannot be attached to the next Full texture.
    ASSERT_FALSE(gpuPreviewProcessingAttachFrameState(&config, processing, w, h, &reason));
    ASSERT_FALSE(config.shadowsHighlightsFrameStateReady);
    PreviewState full(1);
    ASSERT_TRUE(amaze_preview::refreshMask(processing, bayer, w, h, 1, scratch));
    ASSERT_TRUE(bayer == original);
    ASSERT_TRUE(gpuPreviewProcessingAttachFrameState(&config, processing, w, h, &reason));
    ASSERT_TRUE(config.shadowsHighlightsFrameStateReady);
    ASSERT_EQ(w, config.shadowsHighlightsFrameWidth);
    ASSERT_EQ(h, config.shadowsHighlightsFrameHeight);
    const auto first = config.shadowsHighlightsBlur;
    ASSERT_FALSE(first.isEmpty());
    // Same dimensions, different frame. The old mask must not survive.
    std::fill(bayer.begin(), bayer.end(), 35000.0f);
    ASSERT_TRUE(amaze_preview::refreshMask(processing, bayer, w, h, 1, scratch));
    ASSERT_TRUE(gpuPreviewProcessingAttachFrameState(&config, processing, w, h, &reason));
    ASSERT_TRUE(config.shadowsHighlightsBlur != first);
    bayer.pop_back();
    ASSERT_FALSE(amaze_preview::refreshMask(processing, bayer, w, h, 1, scratch));
    ASSERT_FALSE(amaze_preview::refreshMask(nullptr, bayer, w, h, 1, scratch));
}

#ifdef MLV_TEST_MASK_ALLOCATION
TEST(ShFrameStateProxy, FailedDirect8MaskDoesNotPublishScratch)
{
    QString error;
    MlvPipelineFixture fixture;
    ASSERT_TRUE(fixture.openTinyDualIso(&error));
    ASSERT_TRUE(fixture.loadReceipt(QStringLiteral("tests/fixtures/receipts/tiny_dual_iso_preview.marxml"), &error));
    ASSERT_TRUE(fixture.applyReceipt(&error));
    processingAllowCreativeAdjustments(fixture.processing());
    fixture.processing()->use_cam_matrix = 1;
    processingSetShadows(fixture.processing(), 0.32);
    ASSERT_TRUE(processingCanUseDirect8BitOutput(fixture.processing()));
    std::vector<uint16_t> raw(static_cast<size_t>(fixture.width()) * fixture.height());
    ASSERT_EQ(0, getMlvRawFrameUint16(fixture.video(), 0, raw.data()));
    int width = 0, height = 0;
    mlvFrameOutputDimensions(fixture.video(), 2, &width, &height);
    std::vector<uint8_t> output(static_cast<size_t>(width) * height * 3u, 0xab);
    const auto prior = output;
    processingFailMaskResizeForTesting(1);
    int result = getMlvProcessedFrame8ScaledFromRaw16(fixture.video(), 0, raw.data(), output.data(), 1, 2);
    processingFailMaskResizeForTesting(0);
    ASSERT_EQ(0, result);
    ASSERT_FALSE(fixture.video()->current_processed_frame_8bit_active);
    ASSERT_TRUE(output != prior);
    ASSERT_TRUE(std::all_of(output.begin(), output.end(), [](uint8_t v) { return v == 0; }));
    ASSERT_EQ(1, getMlvProcessedFrame8ScaledFromRaw16(fixture.video(), 0, raw.data(), output.data(), 1, 2));
    ASSERT_TRUE(output != prior);
}
#endif
