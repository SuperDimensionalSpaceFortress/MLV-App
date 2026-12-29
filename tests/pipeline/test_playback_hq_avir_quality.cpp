// CPU-SCALE8-CONSUMER-SCOPE-1 G3: the playback hq_avir downscale (MainWindow::buildPlaybackPrepResult,
// downscaleBranch "hq_avir") moved from avir::CImageResizer<> with CImageResizerParamsUltra to
// avir::CImageResizer<avir::fpclass_float4> (SSE2) with CImageResizerParamsDef. That is a filter
// change, not only SIMD, so this test measures it: it runs both resizers exactly as the branch calls
// them (8-bit RGB, 3 channels, no source stride) on a real rendered frame of the large dual-ISO fixture
// and on a synthetic zone plate (the worst case for a filter change: every spatial frequency up to
// Nyquist), at the fit-to-window ratios playback uses, and pins the difference to explicit tolerances.
// A later filter-quality change has to move a threshold here on purpose.
#include "../common/minitest.h"
#include "../common/repo_paths.h"
#include "mlv_pipeline_fixture.h"

#include "../../platform/qt/avir/avir.h"
#if defined(__SSE2__) || defined(_M_X64) || defined(_M_AMD64)
#include "../../platform/qt/avir/avir_float4_sse.h"
#define HQ_AVIR_TEST_HAS_FLOAT4 1
#endif

#include <QString>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <vector>

namespace {

struct DiffMetric
{
    double psnr = 0.0;
    double meanAbs = 0.0;
    int maxAbs = 0;
    double over4Fraction = 0.0;   // share of samples that differ by more than 4 (of 255)
};

DiffMetric diffOf(const std::vector<uint8_t> & a, const std::vector<uint8_t> & b)
{
    DiffMetric m;
    if (a.size() != b.size() || a.empty()) return m;
    double sumSq = 0.0;
    double sumAbs = 0.0;
    size_t over4 = 0;
    for (size_t i = 0; i < a.size(); ++i)
    {
        const int d = std::abs(static_cast<int>(a[i]) - static_cast<int>(b[i]));
        sumSq += static_cast<double>(d) * d;
        sumAbs += d;
        m.maxAbs = std::max(m.maxAbs, d);
        if (d > 4) ++over4;
    }
    const double mse = sumSq / static_cast<double>(a.size());
    m.psnr = mse > 0.0 ? 10.0 * std::log10(255.0 * 255.0 / mse) : 99.0;
    m.meanAbs = sumAbs / static_cast<double>(a.size());
    m.over4Fraction = static_cast<double>(over4) / static_cast<double>(a.size());
    return m;
}

// The resizer both playback avir branches (hq_avir, stretch_avir) ran before this PR; export keeps it.
std::vector<uint8_t> resizeUltra(const std::vector<uint8_t> & src, int w, int h, int nw, int nh)
{
    std::vector<uint8_t> out(static_cast<size_t>(nw) * static_cast<size_t>(nh) * 3u);
    avir::CImageResizerParamsUltra params;
    avir::CImageResizer<> resizer(8, 0, params);
    resizer.resizeImage(src.data(), w, h, 0, out.data(), nw, nh, 3, 0, nullptr);
    return out;
}

// The PR's resizer: PlaybackAvirResizer (float4 on SSE2 hosts) with CImageResizerParamsDef.
std::vector<uint8_t> resizeDefPlayback(const std::vector<uint8_t> & src, int w, int h, int nw, int nh)
{
    std::vector<uint8_t> out(static_cast<size_t>(nw) * static_cast<size_t>(nh) * 3u);
    avir::CImageResizerParamsDef params;
#ifdef HQ_AVIR_TEST_HAS_FLOAT4
    avir::CImageResizer<avir::fpclass_float4> resizer(8, 0, params);
#else
    avir::CImageResizer<> resizer(8, 0, params);
#endif
    resizer.resizeImage(src.data(), w, h, 0, out.data(), nw, nh, 3, 0, nullptr);
    return out;
}

// Def with the scalar type: separates the filter change from the float4 change.
std::vector<uint8_t> resizeDefScalar(const std::vector<uint8_t> & src, int w, int h, int nw, int nh)
{
    std::vector<uint8_t> out(static_cast<size_t>(nw) * static_cast<size_t>(nh) * 3u);
    avir::CImageResizerParamsDef params;
    avir::CImageResizer<> resizer(8, 0, params);
    resizer.resizeImage(src.data(), w, h, 0, out.data(), nw, nh, 3, 0, nullptr);
    return out;
}

std::vector<uint8_t> zonePlate(int w, int h)
{
    std::vector<uint8_t> img(static_cast<size_t>(w) * static_cast<size_t>(h) * 3u);
    const double cx = w * 0.5;
    const double cy = h * 0.5;
    const double k = 3.14159265358979323846 / static_cast<double>(std::max(w, h));
    for (int y = 0; y < h; ++y)
    {
        for (int x = 0; x < w; ++x)
        {
            const double dx = x - cx;
            const double dy = y - cy;
            const double v = 0.5 + 0.5 * std::cos(k * (dx * dx + dy * dy));
            const uint8_t g = static_cast<uint8_t>(std::lround(v * 255.0));
            uint8_t * p = &img[(static_cast<size_t>(y) * w + x) * 3u];
            p[0] = g;
            p[1] = static_cast<uint8_t>(255 - g);
            p[2] = static_cast<uint8_t>((x * 255) / std::max(1, w - 1));
        }
    }
    return img;
}

void reportAndCheck(const char * image, const std::vector<uint8_t> & src, int w, int h,
                    double minPsnr, double maxMeanAbs, int maxMaxAbs, double maxOver4)
{
    // Fit-to-window targets: about 1/2, 1/2.37 (a 2.5K frame in a ~1080-wide viewport), 1/3 and 1/4,
    // plus a 1.5x upsample: the sibling stretch_avir branch (aligned to the same resizer) can stretch up.
    const double ratios[] = { 0.5, 1.0 / 2.37, 1.0 / 3.0, 0.25, 1.5 };
    for (const double r : ratios)
    {
        const int nw = std::max(16, static_cast<int>(std::lround(w * r)));
        const int nh = std::max(16, static_cast<int>(std::lround(h * r)));
        const std::vector<uint8_t> ultra = resizeUltra(src, w, h, nw, nh);
        const std::vector<uint8_t> defPlayback = resizeDefPlayback(src, w, h, nw, nh);
        const std::vector<uint8_t> defScalar = resizeDefScalar(src, w, h, nw, nh);
        const DiffMetric pr = diffOf(ultra, defPlayback);
        const DiffMetric filterOnly = diffOf(ultra, defScalar);
        const DiffMetric simdOnly = diffOf(defScalar, defPlayback);
        std::printf("[hq-avir-quality] %s %dx%d -> %dx%d ultra-vs-def_float4 psnr=%.2f dB mean_abs=%.4f max_abs=%d over4=%.5f"
                    " | ultra-vs-def_scalar psnr=%.2f max_abs=%d | def_scalar-vs-def_float4 psnr=%.2f max_abs=%d\n",
                    image, w, h, nw, nh, pr.psnr, pr.meanAbs, pr.maxAbs, pr.over4Fraction,
                    filterOnly.psnr, filterOnly.maxAbs, simdOnly.psnr, simdOnly.maxAbs);
        ASSERT_TRUE(pr.psnr >= minPsnr);
        ASSERT_TRUE(pr.meanAbs <= maxMeanAbs);
        ASSERT_TRUE(pr.maxAbs <= maxMaxAbs);
        ASSERT_TRUE(pr.over4Fraction <= maxOver4);
        // The float4 type itself changes almost nothing: the difference is the filter parameters.
        ASSERT_TRUE(simdOnly.maxAbs <= 2);
    }
}

} // namespace

TEST(PlaybackHqAvirQuality, DefFloat4StaysWithinTheUltraToleranceOnARealFrame)
{
    MlvPipelineFixture fixture;
    QString error;
    ASSERT_TRUE(fixture.openClipFile(repo_file_path(QStringLiteral("tests/fixtures/clips/large_dual_iso.mlv")), &error));
    ASSERT_TRUE(fixture.loadReceipt(QStringLiteral("tests/fixtures/receipts/large_dual_iso_hq.marxml"), &error));
    ASSERT_TRUE(fixture.applyReceipt(&error));
    const std::vector<uint8_t> frame = fixture.renderFrame8(0);
    ASSERT_EQ(static_cast<size_t>(fixture.width()) * static_cast<size_t>(fixture.height()) * 3u, frame.size());
    // Measured on 2026-12-12 (1808x2268 -> 904x1134, 763x957, 603x756, 452x567, 2712x3402): PSNR
    // 60.2-63.5 dB, mean |diff| 0.03-0.06, max |diff| 1, no sample over 4. Thresholds leave headroom,
    // not room for a visible change.
    reportAndCheck("large_dual_iso_frame0", frame, fixture.width(), fixture.height(),
                   /*minPsnr=*/55.0, /*maxMeanAbs=*/0.15, /*maxMaxAbs=*/3, /*maxOver4=*/0.0);
}

TEST(PlaybackHqAvirQuality, DefFloat4StaysWithinTheUltraToleranceOnAZonePlate)
{
    const int w = 1920;
    const int h = 1080;
    const std::vector<uint8_t> plate = zonePlate(w, h);
    // Measured on 2026-12-12 (1920x1080 -> 960x540, 810x456, 640x360, 480x270, 2880x1620): PSNR
    // 38.2-44.2 dB, mean |diff| 0.58-1.59, max |diff| 13-20, 3.7-12.8% of samples over 4 (in the near-Nyquist rings,
    // where the Def and Ultra filter parameters differ most).
    reportAndCheck("zone_plate", plate, w, h,
                   /*minPsnr=*/37.0, /*maxMeanAbs=*/2.0, /*maxMaxAbs=*/24, /*maxOver4=*/0.15);
}
