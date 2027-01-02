// LOOK-ASSIST-DUALISO-VSTRIPES-1: the pre-dual-ISO vertical-stripe correction is skipped on dual-ISO frames.
// stripes.c (imported a1ex code) assumes a plain RGGB frame. It rates the columns of an RG row against a green of
// the next row; on an interleaved dual-ISO frame that row can belong to the other ISO field, so the odd-column
// coefficients measure the field gap (clamped near 2^+-1) and the apply pass scales Gr and B by about 1 EV.
//  1. the mechanism, on stripes.c directly (S-0110: rows y%4 in {1,2} bright, {0,3} dark);
//  2. stripes.c still corrects a real 1 % column stripe on a non-dual frame (S-flat);
//  3. applyLLRawProcObjectPreDualIsoFixes leaves a dual-ISO frame alone in every mode (byte-identical to mode 0);
//  4. a non-dual frame (DISO_INVALID) still gets exactly the stripes.c correction (and S-0110 triggers it, so 3
//     cannot pass on an inert fix);
//  5. on the real HQ fixture the stripe setting changes nothing on the full-res render, the scale-2 subset and the
//     DNG frame payload (may be inert on this fixture; 3 and 4 carry the kill power);
//  6. DUALISO-VSTRIPES-PLAN-SKIP-FULLRES-1: the preview-scale plans (CPU and GPU) do not ask for the full-res fix pass
//     for stripes or pattern noise alone, a stripes-only clip below 14 bit is admitted, and dropping that pass leaves
//     the reduced recon byte-equal.
//  7. FORCED-DISO-SKIPS-STRIPE-FIX-1: DISO_FORCED with Dual ISO off is an ordinary clip (the GUI and the receipt loader
//     set that mark on every clip without a Dual ISO header), so stripes and pattern noise run on it in the worker, the
//     player, the rendered export, the CinemaDNG payload and the Look Assist analysis read. With a header, or with a
//     Dual ISO mode on, both stay off.
extern "C" {
#include "../../src/mlv/llrawproc/stripes.h"
}
#include "../common/minitest.h"
#include "../common/hash_helpers.h"
#include "mlv_pipeline_fixture.h"
#include "../../src/mlv/llrawproc/llrawproc.h"
#include "../../src/processing/raw_processing.h"

#include <QtGlobal>

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <map>
#include <string>
#include <vector>

extern "C" int llrawprocChecked14BitFrameSizeForTesting(int width,
                                                         int height,
                                                         uint32_t * frame_size);

namespace {

const int kFixpOne = 65536;

struct ClipGeometry
{
    int width = 0;
    int height = 0;
    int bpp = 0;
    int black = 0;      // clip units
    int white = 0;      // clip units
    int shift = 0;      // 14 - bpp
    int black14 = 0;    // what the worker uses after make_14bit
    int white14 = 0;
    int32_t frameSize14 = 0;
};

ClipGeometry tinyGeometry()
{
    MlvPipelineFixture fixture;
    QString error;
    ASSERT_TRUE(fixture.openTinyDualIso(&error));
    const mlvObject_t * video = fixture.video();
    ClipGeometry g;
    g.width = video->RAWI.xRes;
    g.height = video->RAWI.yRes;
    g.bpp = video->RAWI.raw_info.bits_per_pixel;
    g.black = video->RAWI.raw_info.black_level;
    g.white = video->RAWI.raw_info.white_level;
    std::printf("[vstripes] tiny fixture %dx%d (raw_info %dx%d) bpp=%d black=%d white=%d frame_size=%u\n", g.width,
                g.height, video->RAWI.raw_info.width, video->RAWI.raw_info.height, g.bpp, g.black, g.white,
                static_cast<unsigned>(video->RAWI.raw_info.frame_size));
    ASSERT_TRUE(g.bpp >= 10 && g.bpp <= 14);
    ASSERT_TRUE(g.width % 8 == 0 && g.height % 2 == 0);  // stripes.c walks 8-pixel blocks and row pairs
    g.shift = 14 - g.bpp;
    g.black14 = g.black << g.shift;
    g.white14 = g.white << g.shift;
    if (g.bpp < 14)
    {
        uint32_t frameSize = 0;
        ASSERT_EQ(1, llrawprocChecked14BitFrameSizeForTesting(g.width, g.height, &frameSize));
        g.frameSize14 = static_cast<int32_t>(frameSize);
    }
    else
    {
        g.frameSize14 = static_cast<int32_t>(video->RAWI.raw_info.frame_size);
    }
    return g;
}

int texture(int x, int y) { return ((x * 7 + y * 3) % 17) - 8; }

// S-0110, in 14-bit units: flat RGGB, rows y%4 in {1,2} at black+4800 and {0,3} at black+300, plus a small
// deterministic texture.
std::vector<uint16_t> s0110Frame14(const ClipGeometry & g)
{
    std::vector<uint16_t> frame(static_cast<size_t>(g.width) * static_cast<size_t>(g.height));
    for (int y = 0; y < g.height; ++y)
    {
        const int level = (y % 4 == 1 || y % 4 == 2) ? 4800 : 300;
        for (int x = 0; x < g.width; ++x)
            frame[static_cast<size_t>(y) * g.width + x] = static_cast<uint16_t>(g.black14 + level + texture(x, y));
    }
    return frame;
}

// S-flat, in 14-bit units: black+2000 everywhere, columns x%8==3 at 1.01x the signal. The apply pass treats the
// frame's brightest value as the clip point (stripes.c:375-393) and leaves pixels at it alone, so one highlight pixel
// (column 0, which the detector never reads) keeps that estimate above the striped column.
std::vector<uint16_t> sFlatFrame14(const ClipGeometry & g)
{
    std::vector<uint16_t> frame(static_cast<size_t>(g.width) * static_cast<size_t>(g.height));
    for (int y = 0; y < g.height; ++y)
        for (int x = 0; x < g.width; ++x)
            frame[static_cast<size_t>(y) * g.width + x] =
                static_cast<uint16_t>(g.black14 + ((x % 8 == 3) ? 2020 : 2000));
    frame[0] = static_cast<uint16_t>(g.black14 + 3000);
    return frame;
}

// The same frame at the clip's bit depth (what the decoder hands applyLLRawProcObject).
std::vector<uint16_t> toClipDepth(const ClipGeometry & g, std::vector<uint16_t> frame14)
{
    for (uint16_t & v : frame14) v = static_cast<uint16_t>(v >> g.shift);
    return frame14;
}

stripes_correction detect(const ClipGeometry & g, std::vector<uint16_t> frame14, int mode)
{
    stripes_correction correction;
    std::memset(&correction, 0, sizeof(correction));
    vertical_stripes_scratch_t scratch;
    std::memset(&scratch, 0, sizeof(scratch));
    ASSERT_EQ(1, compute_vertical_stripes_correction_only(&correction, frame14.data(), g.black14, g.white14,
                                                          g.frameSize14, static_cast<uint16_t>(g.width),
                                                          static_cast<uint16_t>(g.height), mode, &scratch));
    free_vertical_stripes_scratch(&scratch);
    std::printf("[vstripes] coefficients:");
    for (int j = 0; j < 8; ++j) std::printf(" %.5f", static_cast<double>(correction.coeffficients[j]) / kFixpOne);
    std::printf(" needed=%d\n", correction.correction_needed);
    return correction;
}

// The stripes.c oracle: what the worker's compute + apply would do to an already-lifted frame.
std::vector<uint16_t> stripesOracle(const ClipGeometry & g, std::vector<uint16_t> lifted14, int mode)
{
    stripes_correction correction;
    std::memset(&correction, 0, sizeof(correction));
    vertical_stripes_scratch_t scratch;
    std::memset(&scratch, 0, sizeof(scratch));
    ASSERT_EQ(1, compute_vertical_stripes_correction_only(&correction, lifted14.data(), g.black14, g.white14,
                                                          g.frameSize14, static_cast<uint16_t>(g.width),
                                                          static_cast<uint16_t>(g.height), mode, &scratch));
    free_vertical_stripes_scratch(&scratch);
    apply_vertical_stripes_correction_only(&correction, lifted14.data(), g.black14, g.white14,
                                           static_cast<uint16_t>(g.width), static_cast<uint16_t>(g.height));
    return lifted14;
}

struct PreDualIsoRun
{
    std::vector<uint16_t> output;
    stripes_correction before;
    stripes_correction after;
};

// One pre-dual-ISO pass on a fresh object (so the worker's stripe scratch starts where the oracle's does), with
// stripes and pattern noise as the only pre-dual-ISO steps.
PreDualIsoRun runPreDualIso(const std::vector<uint16_t> & input, int mode, int validity, int dualIso, bool computeOn,
                            int patternNoise = 0)
{
    MlvPipelineFixture fixture;
    QString error;
    ASSERT_TRUE(fixture.openTinyDualIso(&error));
    mlvObject_t * video = fixture.video();
    llrawprocObject_t * shared = video->llrawproc;
    shared->fix_raw = 1;
    shared->focus_pixels = 0;
    shared->bad_pixels = 0;
    shared->pattern_noise = patternNoise;
    shared->dark_frame = 0;
    shared->dual_iso = dualIso;
    shared->diso_validity = validity;
    llrpSetVerticalStripeMode(video, mode);
    if (computeOn) llrpComputeStripesOn(video);

    PreDualIsoRun run;
    run.before = shared->stripe_corrections;
    run.output = input;
    applyLLRawProcObjectPreDualIsoFixes(video, run.output.data(), run.output.size() * sizeof(uint16_t));
    run.after = shared->stripe_corrections;
    return run;
}

bool zeroed(const stripes_correction & c)
{
    if (c.correction_needed) return false;
    for (int j = 0; j < 8; ++j)
        if (c.coeffficients[j]) return false;
    return true;
}

struct PreviewEnvelope
{
    explicit PreviewEnvelope(int scale)
        : previousMode(processingPlaybackPreviewModeEnabled())
        , previousAggressive(processingPlaybackAggressivePreviewModeEnabled())
        , previousScale(processingPlaybackPreviewScaleFactor())
    {
        processingSetPlaybackPreviewMode(1);
        processingSetPlaybackAggressivePreviewMode(0);
        processingSetPlaybackPreviewScaleFactor(scale);
    }
    ~PreviewEnvelope()
    {
        processingSetPlaybackPreviewScaleFactor(previousScale);
        processingSetPlaybackAggressivePreviewMode(previousAggressive);
        processingSetPlaybackPreviewMode(previousMode);
    }
    int previousMode;
    int previousAggressive;
    int previousScale;
};

struct WorkerState
{
    WorkerState() { llrpInitWorkerState(&state); }
    ~WorkerState() { llrpFreeWorkerState(&state); }
    llrawprocWorkerState_t state;
};

void openHqTiny(MlvPipelineFixture & fixture, int stripesMode)
{
    QString error;
    ASSERT_TRUE(fixture.openTinyDualIso(&error));
    ASSERT_TRUE(fixture.loadReceipt(QStringLiteral("tests/fixtures/receipts/tiny_dual_iso_hq.marxml"), &error));
    ASSERT_TRUE(fixture.applyReceipt(&error));
    ASSERT_TRUE(llrpGetDualIsoValidity(fixture.video()) != DISO_INVALID);
    llrpSetVerticalStripeMode(fixture.video(), stripesMode);
    llrpComputeStripesOn(fixture.video());
}

// #271's scale-2 subset, as RenderFrameThread drives it (plan + run on a worker state, then the process stage).
std::vector<uint8_t> scale2SubsetFrame(MlvPipelineFixture & fixture, uint64_t frame, int * fullResFixes)
{
    const int scale = 2;
    mlvDualIsoPreviewScaleRecon_t plan;
    ASSERT_EQ(1, mlvDualIsoPreviewScaleReconPlan(fixture.video(), scale, &plan));
    ASSERT_EQ(scale, plan.scale);
    *fullResFixes = plan.fullResFixes;
    std::vector<uint16_t> raw(static_cast<size_t>(fixture.width()) * static_cast<size_t>(fixture.height()));
    ASSERT_EQ(0, getMlvRawFrameUint16(fixture.video(), frame, raw.data()));
    std::vector<uint16_t> reduced(static_cast<size_t>(plan.reducedWidth) * static_cast<size_t>(plan.reducedHeight));
    WorkerState worker;
    ASSERT_EQ(1, mlvDualIsoPreviewScaleReconRun(fixture.video(), &plan, raw.data(), reduced.data(),
                                                &worker.state, 1, nullptr, nullptr));
    int w = 0, h = 0;
    mlvFrameOutputDimensions(fixture.video(), scale, &w, &h);
    std::vector<uint8_t> out(static_cast<size_t>(w) * static_cast<size_t>(h) * 3u);
    PreviewEnvelope envelope(scale);
    ASSERT_EQ(1, getMlvProcessedFrame8ScaledFromReducedReconnedRaw16(fixture.video(), frame, reduced.data(),
                                                                     plan.reducedWidth, plan.reducedHeight,
                                                                     plan.scale, out.data(), 1, scale));
    return out;
}

// Header and image bytes of frame 0's DNG payload, on the default CPU export route.
std::string dngPayloadHashOf(MlvPipelineFixture & fixture, int rawState)
{
    qunsetenv("MLVAPP_EXPORT_STAGE_PROFILER");
    qunsetenv("MLVAPP_GPU_EXPORT");
    qunsetenv("MLVAPP_GPU_EXPORT_DLL");
    qunsetenv("MLVAPP_CDNG_EXPORT_PAYLOAD_HANDOFF");
    qunsetenv("MLVAPP_CDNG_EXPORT_ASYNC_WRITER");
    int32_t par[4] = { 1, 1, 1, 1 };
    dngObject_t * dng = initDngObject(fixture.video(), rawState, 1.0, par);
    ASSERT_TRUE(dng != nullptr);
    dngFramePayload_t * payload = buildDngFramePayload(fixture.video(), dng, 0, nullptr);
    ASSERT_TRUE(payload != nullptr);
    ASSERT_TRUE(payload->header_size > 0 && payload->image_size > 0);
    const std::string hash = sha256_bytes(payload->header_buf, payload->header_size)
                           + sha256_bytes(payload->image_buf, payload->image_size);
    freeDngFramePayload(payload);
    freeDngObject(dng);
    return hash;
}

std::string dngPayloadHash(int stripesMode, int rawState)
{
    MlvPipelineFixture fixture;
    openHqTiny(fixture, stripesMode);
    ASSERT_FALSE(fixture.renderFrame16(0, 1).empty());
    return dngPayloadHashOf(fixture, rawState);
}

} // namespace

TEST(DualIsoVerticalStripes, DetectorMeasuresTheFieldGapOnAnInterleavedFrame)
{
    const ClipGeometry g = tinyGeometry();
    const stripes_correction c = detect(g, s0110Frame14(g), 2);
    for (const int j : { 1, 3, 5, 7 })
        ASSERT_TRUE(std::fabs(std::log2(static_cast<double>(c.coeffficients[j]) / kFixpOne)) >= 0.9);
    for (const int j : { 2, 4, 6 })
        ASSERT_NEAR(1.0, static_cast<double>(c.coeffficients[j]) / kFixpOne, 0.002);
    ASSERT_EQ(1, c.correction_needed);
}

TEST(DualIsoVerticalStripes, NonDualFrameStillCorrectsRealStripes)
{
    const ClipGeometry g = tinyGeometry();
    std::vector<uint16_t> frame = sFlatFrame14(g);
    const stripes_correction c = detect(g, frame, 2);
    ASSERT_NEAR(1.0 / 1.01, static_cast<double>(c.coeffficients[3]) / kFixpOne, 0.002);
    for (const int j : { 1, 2, 4, 5, 6, 7 })
        ASSERT_NEAR(1.0, static_cast<double>(c.coeffficients[j]) / kFixpOne, 0.002);
    ASSERT_EQ(1, c.correction_needed);

    apply_vertical_stripes_correction_only(&c, frame.data(), g.black14, g.white14,
                                           static_cast<uint16_t>(g.width), static_cast<uint16_t>(g.height));
    for (int y = 0; y < g.height; y += 7)
        for (int x = 3; x + 1 < g.width; x += 8)
        {
            const size_t i = static_cast<size_t>(y) * g.width + x;
            ASSERT_TRUE(std::abs(static_cast<int>(frame[i]) - static_cast<int>(frame[i - 1])) <= 1);
            ASSERT_TRUE(std::abs(static_cast<int>(frame[i]) - static_cast<int>(frame[i + 1])) <= 1);
        }
}

TEST(DualIsoVerticalStripes, SkippedOnDualIsoFramesInThePreDualIsoPass)
{
    const ClipGeometry g = tinyGeometry();
    const std::vector<uint16_t> input = toClipDepth(g, s0110Frame14(g));
    const PreDualIsoRun off = runPreDualIso(input, 0, DISO_VALID, 1, false);
    std::vector<uint16_t> lifted = input;
    for (uint16_t & v : lifted) v = static_cast<uint16_t>(v << g.shift);
    ASSERT_TRUE(off.output == lifted);  // mode 0 only lifts to 14 bit: stripes is the only pre-dual-ISO step

    struct Case { const char * name; int validity; int mode; int dualIso; bool computeOn; };
    const Case cases[] = {
        { "a DISO_VALID mode 1 after compute-on", DISO_VALID, 1, 1, true },
        { "b DISO_VALID mode 2", DISO_VALID, 2, 1, false },
        { "c DISO_FORCED mode 2", DISO_FORCED, 2, 1, false },
        { "d DISO_VALID mode 2 raw view (dual_iso 0)", DISO_VALID, 2, 0, false },
    };
    for (const Case & c : cases)
    {
        const PreDualIsoRun run = runPreDualIso(input, c.mode, c.validity, c.dualIso, c.computeOn);
        const bool same = run.output == off.output;
        std::printf("[vstripes] %s: %s\n", c.name, same ? "identical to mode 0" : "DIFFERS from mode 0");
        ASSERT_TRUE(same);
        if (c.dualIso == 1 && c.validity == DISO_VALID)
        {
            ASSERT_TRUE(zeroed(run.before));
            ASSERT_TRUE(zeroed(run.after));
        }
    }
}

TEST(DualIsoVerticalStripes, NonDualIsoPreDualIsoPassIsUnchanged)
{
    const ClipGeometry g = tinyGeometry();

    // S-0110 with DISO_INVALID, forced mode. DISO_INVALID is a clip without a Dual ISO header before the GUI or a receipt
    // marks it; after that an ordinary clip is DISO_FORCED with mode 0 (ForcedMarkWithDualIsoOff... below).
    const std::vector<uint16_t> interleaved = toClipDepth(g, s0110Frame14(g));
    const PreDualIsoRun interleavedOff = runPreDualIso(interleaved, 0, DISO_INVALID, 0, false);
    const PreDualIsoRun interleavedForced = runPreDualIso(interleaved, 2, DISO_INVALID, 0, false);
    ASSERT_TRUE(interleavedForced.output != interleavedOff.output);  // S-0110 really triggers the detector
    ASSERT_TRUE(interleavedForced.output == stripesOracle(g, interleavedOff.output, 2));

    // S-flat with DISO_INVALID, mode 1 after compute-on.
    const std::vector<uint16_t> flat = toClipDepth(g, sFlatFrame14(g));
    const PreDualIsoRun flatOff = runPreDualIso(flat, 0, DISO_INVALID, 0, false);
    const PreDualIsoRun flatOn = runPreDualIso(flat, 1, DISO_INVALID, 0, true);
    ASSERT_TRUE(flatOn.output != flatOff.output);
    ASSERT_TRUE(flatOn.output == stripesOracle(g, flatOff.output, 1));
    ASSERT_EQ(1, flatOn.after.correction_needed);
}

TEST(DualIsoVerticalStripes, DualIsoPicturesIgnoreTheStripeSettingOnEveryPath)
{
    qunsetenv("MLVAPP_DISABLE_CPU_DUALISO_PREVIEW_SCALE_RECON");
    qunsetenv("MLVAPP_GPU_PLAYBACK_RECON");

    // (a) full-resolution render, frames 0 and 1.
    {
        MlvPipelineFixture off;
        MlvPipelineFixture forced;
        openHqTiny(off, 0);
        openHqTiny(forced, 2);
        for (const uint64_t frame : { 0u, 1u })
        {
            const std::vector<uint16_t> a = off.renderFrame16(frame, 1);
            const std::vector<uint16_t> b = forced.renderFrame16(frame, 1);
            ASSERT_FALSE(a.empty());
            ASSERT_EQ(sha256_bytes(a.data(), a.size() * sizeof(uint16_t)),
                      sha256_bytes(b.data(), b.size() * sizeof(uint16_t)));
        }
    }

    // (b) preview scale 2 through the scale-2 subset. The receipt keeps focus pixels on, so the full-res fix pass
    // still runs here; stripes alone no longer call for it (PreviewScalePlanTreatsStripesAndPatternNoiseAsInert).
    {
        MlvPipelineFixture off;
        MlvPipelineFixture forced;
        openHqTiny(off, 0);
        openHqTiny(forced, 2);
        ASSERT_FALSE(off.renderFrame8(0).empty());
        ASSERT_FALSE(forced.renderFrame8(0).empty());
        int offFixes = 0;
        int forcedFixes = 0;
        const std::vector<uint8_t> a = scale2SubsetFrame(off, 1, &offFixes);
        const std::vector<uint8_t> b = scale2SubsetFrame(forced, 1, &forcedFixes);
        std::printf("[vstripes] scale-2 plan fullResFixes: stripes 0 -> %d, stripes 2 -> %d\n", offFixes, forcedFixes);
        ASSERT_EQ(1, forcedFixes);
        ASSERT_EQ(sha256_bytes(a.data(), a.size()), sha256_bytes(b.data(), b.size()));
    }

    // (c) the DNG frame payload.
    for (const int rawState : { UNCOMPRESSED_RAW, COMPRESSED_RAW })
        ASSERT_EQ(dngPayloadHash(0, rawState), dngPayloadHash(2, rawState));
}

namespace {

// The HQ tiny clip with only the named fixes active (the receipt turns focus pixels on), primed by a frame-0 render
// so the exposure match has settled at full resolution.
void openHqTinyFixes(MlvPipelineFixture & fixture, int stripesMode, int patternNoise, int focus, int bad)
{
    openHqTiny(fixture, stripesMode);
    mlvObject_t * video = fixture.video();
    video->llrawproc->focus_pixels = focus;
    video->llrawproc->bad_pixels = bad;
    llrpSetPatternNoiseMode(video, patternNoise);
    ASSERT_FALSE(fixture.renderFrame8(0).empty());
    if (stripesMode) llrpComputeStripesOn(video);  // the prime may have claimed the receipt's queued solve
}

struct GpuPlanEnv
{
    GpuPlanEnv() { qputenv("MLVAPP_GPU_PLAYBACK_RECON", "1"); }
    ~GpuPlanEnv() { qunsetenv("MLVAPP_GPU_PLAYBACK_RECON"); }
};

std::vector<uint16_t> reducedRun(MlvPipelineFixture & fixture, const mlvDualIsoPreviewScaleRecon_t & plan,
                                 const std::vector<uint16_t> & raw)
{
    std::vector<uint16_t> full = raw;
    std::vector<uint16_t> reduced(static_cast<size_t>(plan.reducedWidth) * static_cast<size_t>(plan.reducedHeight));
    WorkerState worker;
    ASSERT_EQ(1, mlvDualIsoPreviewScaleReconRun(fixture.video(), &plan, full.data(), reduced.data(), &worker.state, 1,
                                                nullptr, nullptr));
    return reduced;
}

} // namespace

// DUALISO-VSTRIPES-PLAN-SKIP-FULLRES-1: applyLLRawProcObjectWorker skips vertical stripes and pattern noise on a
// dual-ISO frame, so on their own they must not send the reduced recon through the full-res fix pass, and must not
// refuse a clip below 14 bit. Focus and bad pixels still do both.
TEST(DualIsoVerticalStripes, PreviewScalePlanTreatsStripesAndPatternNoiseAsInert)
{
    qunsetenv("MLVAPP_DISABLE_CPU_DUALISO_PREVIEW_SCALE_RECON");
    qunsetenv("MLVAPP_DISABLE_GPU_DUALISO_PREVIEW_SCALE_RECON");
    qunsetenv("MLVAPP_GPU_PLAYBACK_RECON");

    struct Case { const char * name; int stripes; int pattern; int focus; int bad; int fullResFixes; };
    const Case cases[] = {
        { "a stripes 1, solve queued", 1, 0, 0, 0, 0 },
        { "b stripes 2 (forced)", 2, 0, 0, 0, 0 },
        { "c pattern noise only", 0, 1, 0, 0, 0 },
        { "d focus only (control)", 0, 0, 1, 0, 1 },
        { "e bad only (control)", 0, 0, 0, 1, 1 },
    };
    // Every plan case is checked and printed before the one assertion, so a RED run shows each failing case.
    size_t failures = 0;
    const int notch = llrpGpuPlaybackReconReducedIsoNotchAvailable();
    if (notch == 0)
        std::printf("[vstripes] GPU plan half skipped: recon DLL lacks the reduced ISO notch\n");
    for (const Case & c : cases)
    {
        MlvPipelineFixture fixture;
        openHqTinyFixes(fixture, c.stripes, c.pattern, c.focus, c.bad);
        ASSERT_TRUE(fixture.video()->RAWI.raw_info.bits_per_pixel >= 14);
        for (const int scale : { 2, 4 })
        {
            mlvDualIsoPreviewScaleRecon_t plan;
            const int cpu = mlvDualIsoPreviewScaleReconPlan(fixture.video(), scale, &plan);
            const bool cpuOk = cpu == 1 && plan.scale == scale && plan.fullResFixes == c.fullResFixes;
            std::printf("[vstripes] %s: CPU x%d plan %d fullResFixes %d (want %d) reason %s: %s\n", c.name, scale, cpu,
                        plan.fullResFixes, c.fullResFixes, plan.reason, cpuOk ? "ok" : "WRONG");
            failures += cpuOk ? 0 : 1;
            if (notch == 0) continue;
            GpuPlanEnv gpuEnv;
            mlvDualIsoPreviewScaleRecon_t gpuPlan;
            const int gpu = mlvDualIsoGpuPreviewScaleReconPlan(fixture.video(), scale, 0, &gpuPlan);
            const bool gpuOk = gpu == 1 && gpuPlan.scale == scale && gpuPlan.fullResFixes == c.fullResFixes;
            std::printf("[vstripes] %s: GPU x%d plan %d fullResFixes %d (want %d) reason %s: %s\n", c.name, scale, gpu,
                        gpuPlan.fullResFixes, c.fullResFixes, gpuPlan.reason, gpuOk ? "ok" : "WRONG");
            failures += gpuOk ? 0 : 1;
        }
    }

    // Below 14 bit (plan level): stripes alone are admitted, focus pixels are still refused.
    {
        struct SubCase { const char * name; int stripes; int focus; int admitted; };
        const SubCase subCases[] = {
            { "stripes-only 12 bit", 1, 0, 1 },
            { "focus-only 12 bit", 0, 1, 0 },
        };
        for (const SubCase & c : subCases)
        {
            MlvPipelineFixture fixture;
            openHqTinyFixes(fixture, c.stripes, 0, c.focus, 0);
            mlvObject_t * video = fixture.video();
            const int bpp = video->RAWI.raw_info.bits_per_pixel;
            video->RAWI.raw_info.bits_per_pixel = 12;
            mlvDualIsoPreviewScaleRecon_t plan;
            const int got = mlvDualIsoPreviewScaleReconPlan(video, 2, &plan);
            video->RAWI.raw_info.bits_per_pixel = bpp;
            const bool ok = c.admitted
                ? (got == 1 && plan.scale == 2 && plan.fullResFixes == 0)
                : (got == 0 && std::string(plan.reason) == "full-res raw fixes on a clip below 14 bit");
            std::printf("[vstripes] %s: CPU x2 plan %d (want %d) scale %d fullResFixes %d reason %s: %s\n", c.name, got,
                        c.admitted, plan.scale, plan.fullResFixes, plan.reason, ok ? "ok" : "WRONG");
            failures += ok ? 0 : 1;
        }
    }
    ASSERT_EQ(static_cast<size_t>(0), failures);

    // Byte identity: the pass the plan now drops leaves the reduced recon unchanged (stripes 2, focus/bad 0, frame 1).
    {
        MlvPipelineFixture fixture;
        openHqTinyFixes(fixture, 2, 0, 0, 0);
        std::vector<uint16_t> raw(static_cast<size_t>(fixture.width()) * static_cast<size_t>(fixture.height()));
        ASSERT_EQ(0, getMlvRawFrameUint16(fixture.video(), 1, raw.data()));
        for (const int scale : { 2, 4 })
            for (const int tent : { 0, 1 })
            {
                mlvDualIsoPreviewScaleRecon_t plan;
                ASSERT_EQ(1, mlvDualIsoPreviewScaleReconPlan(fixture.video(), scale, &plan));
                ASSERT_EQ(0, plan.fullResFixes);
                plan.phaseTentShrink = tent;
                const std::vector<uint16_t> skipped = reducedRun(fixture, plan, raw);
                plan.fullResFixes = 1;
                const std::vector<uint16_t> withPass = reducedRun(fixture, plan, raw);
                const bool same = skipped == withPass;
                std::printf("[vstripes] x%d tent %d: reduced recon without vs with the full-res pass %s\n", scale, tent,
                            same ? "byte-equal" : "DIFFERS");
                ASSERT_TRUE(same);
            }
    }

    // The scale-2 subset's processed8 output, stripes 0 vs stripes 2 (focus/bad 0): neither runs the pass.
    {
        MlvPipelineFixture off;
        MlvPipelineFixture forced;
        openHqTinyFixes(off, 0, 0, 0, 0);
        openHqTinyFixes(forced, 2, 0, 0, 0);
        int offFixes = -1;
        int forcedFixes = -1;
        const std::vector<uint8_t> a = scale2SubsetFrame(off, 1, &offFixes);
        const std::vector<uint8_t> b = scale2SubsetFrame(forced, 1, &forcedFixes);
        std::printf("[vstripes] scale-2 subset (focus/bad 0) fullResFixes: stripes 0 -> %d, stripes 2 -> %d\n", offFixes,
                    forcedFixes);
        ASSERT_EQ(0, offFixes);
        ASSERT_EQ(0, forcedFixes);
        ASSERT_EQ(sha256_bytes(a.data(), a.size()), sha256_bytes(b.data(), b.size()));
    }
}

namespace {

// FORCED-DISO-SKIPS-STRIPE-FIX-1.

// An ordinary frame with fixed pattern noise, in 14-bit units: flat RGGB at black+2000 plus one offset per column and
// one per row.
std::vector<uint16_t> patternNoiseFrame14(const ClipGeometry & g)
{
    std::vector<uint16_t> frame(static_cast<size_t>(g.width) * static_cast<size_t>(g.height));
    for (int y = 0; y < g.height; ++y)
        for (int x = 0; x < g.width; ++x)
            frame[static_cast<size_t>(y) * g.width + x] = static_cast<uint16_t>(
                g.black14 + 2000 + ((x * 37) % 23 - 11) * 2 + ((y * 29) % 19 - 9) * 2);
    return frame;
}

std::vector<uint16_t> liftedTo14(const ClipGeometry & g, std::vector<uint16_t> frame)
{
    for (uint16_t & v : frame) v = static_cast<uint16_t>(v << g.shift);
    return frame;
}

struct FixCase
{
    const char * name;
    int stripes;
    int pattern;
};

const FixCase kFixCases[] = {
    { "stripes 1, solve queued", 1, 0 },
    { "stripes 2", 2, 0 },
    { "pattern noise 1", 0, 1 },
};

// The render rows look at one frame of a fresh clip, where stripes 2 is the same solve and apply as stripes 1 with its
// solve queued, so they take one stripe case; the worker rows above take both.
const FixCase kRenderFixCases[] = {
    { "stripes 1, solve queued", 1, 0 },
    { "pattern noise 1", 0, 1 },
};

// The tracked clip as a clip WITHOUT a Dual ISO header, with its state set by ReceiptApplier::applyToMlv, the route the
// batch uses. DISO_FORCED with mode 0 is what the GUI sets on every ordinary clip; DISO_INVALID is the oracle.
void openWithoutHeader(MlvPipelineFixture & fixture, int validity, int dualIso, int stripes, int pattern)
{
    QString error;
    ASSERT_TRUE(fixture.openTinyDualIso(&error));
    mlvObject_t * video = fixture.video();
    std::memset(&video->DISO, 0, sizeof(video->DISO));
    llrpSetDualIsoValidity(video, 0);
    ASSERT_EQ(static_cast<int>(DISO_INVALID), llrpGetDualIsoValidity(video));
    ASSERT_TRUE(fixture.loadReceipt(QStringLiteral("tests/fixtures/receipts/tiny_dual_iso_hq.marxml"), &error));
    ReceiptSettings & receipt = fixture.receipt();
    receipt.setDualIsoForced(validity);
    receipt.setDualIso(dualIso);
    receipt.setDualIsoAutoCorrected(0);
    receipt.setVerticalStripes(stripes);
    receipt.setPatternNoise(pattern);
    ASSERT_TRUE(fixture.applyReceipt(&error));
    ASSERT_EQ(validity, llrpGetDualIsoValidity(video));
    ASSERT_EQ(dualIso, llrpGetDualIsoMode(video));
    ASSERT_EQ(stripes, llrpGetVerticalStripeMode(video));
    ASSERT_EQ(pattern, llrpGetPatternNoiseMode(video));
}

typedef std::function<std::string(MlvPipelineFixture &)> Render;

std::string renderWithoutHeader(const Render & render, int validity, int stripes, int pattern)
{
    MlvPipelineFixture fixture;
    openWithoutHeader(fixture, validity, 0, stripes, pattern);
    return render(fixture);
}

// The unmarked clip with both fixes off, rendered once per path and process.
std::string unmarkedOffHash(const char * path, const Render & render)
{
    static std::map<std::string, std::string> hashes;
    std::string & hash = hashes[path];
    if (hash.empty()) hash = renderWithoutHeader(render, DISO_INVALID, 0, 0);
    return hash;
}

// The render entries report no status, and a failed raw read leaves a uniform placeholder. Two placeholders would compare
// equal, so a picture without any variation is a failure here.
template <typename T>
std::string pictureHash(const std::vector<T> & frame)
{
    ASSERT_FALSE(frame.empty());
    bool varies = false;
    for (const T v : frame) varies = varies || v != frame[0];
    ASSERT_TRUE(varies);
    return sha256_bytes(frame.data(), frame.size() * sizeof(T));
}

std::string frame16Hash(MlvPipelineFixture & fixture)
{
    return pictureHash(fixture.renderFrame16(0, 1));
}

std::string frame8Hash(MlvPipelineFixture & fixture)
{
    return pictureHash(fixture.renderFrame8(0, 1));
}

Render frame8ScaledHash(int scale)
{
    return [scale](MlvPipelineFixture & fixture) {
        PreviewEnvelope envelope(scale);
        const std::vector<uint8_t> frame = fixture.renderFrame8Scaled(0, 1, scale);
        return pictureHash(frame); // refuses a uniform placeholder
    };
}

Render dngHash(int rawState)
{
    return [rawState](MlvPipelineFixture & fixture) { return dngPayloadHashOf(fixture, rawState); };
}

std::string analysisReadHash(MlvPipelineFixture & fixture)
{
    std::vector<uint16_t> raw(static_cast<size_t>(fixture.width()) * static_cast<size_t>(fixture.height()));
    ASSERT_EQ(0, getMlvRawFrameProcessedUint16Direct(fixture.video(), 0, raw.data(), nullptr));
    return sha256_bytes(raw.data(), raw.size() * sizeof(uint16_t));
}

// Every fix on the ordinary clip state against the DISO_INVALID oracle. A fix that does not move the oracle's picture is
// a failure too: such a case could not fail. Prints every case; returns the number of failures.
size_t failuresAgainstOracle(const char * path, const Render & render)
{
    size_t failures = 0;
    const std::string off = unmarkedOffHash(path, render);
    for (const FixCase & c : kRenderFixCases)
    {
        const std::string oracle = renderWithoutHeader(render, DISO_INVALID, c.stripes, c.pattern);
        const std::string got = renderWithoutHeader(render, DISO_FORCED, c.stripes, c.pattern);
        const bool moves = oracle != off;
        const bool same = got == oracle;
        std::printf("[forced-diso] %s, %s: the fix %s the oracle's picture; the forced mark with mode 0 %s\n", path, c.name,
                    moves ? "changes" : "DOES NOT CHANGE", same ? "equals the oracle" : "DIFFERS from the oracle");
        failures += (moves && same) ? 0 : 1;
    }
    return failures;
}

} // namespace

// R1: the worker, vertical stripes.
TEST(DualIsoVerticalStripes, ForcedMarkWithDualIsoOffGetsTheStripeFix)
{
    const ClipGeometry g = tinyGeometry();
    const std::vector<uint16_t> flat = toClipDepth(g, sFlatFrame14(g));
    const PreDualIsoRun off = runPreDualIso(flat, 0, DISO_FORCED, 0, false);
    size_t failures = 0;
    for (const int mode : { 1, 2 })
    {
        const PreDualIsoRun on = runPreDualIso(flat, mode, DISO_FORCED, 0, mode == 1);
        const bool moved = on.output != off.output;
        const bool same = on.output == stripesOracle(g, off.output, mode);
        std::printf("[forced-diso] worker, stripes %d: %s, %s the stripes.c oracle\n", mode,
                    moved ? "corrected" : "NOT CORRECTED", same ? "equals" : "DIFFERS from");
        failures += (moved && same) ? 0 : 1;
    }
    ASSERT_EQ(static_cast<size_t>(0), failures);
}

// R2: the worker, pattern noise.
TEST(DualIsoVerticalStripes, ForcedMarkWithDualIsoOffGetsThePatternNoiseFix)
{
    const ClipGeometry g = tinyGeometry();
    const std::vector<uint16_t> input = toClipDepth(g, patternNoiseFrame14(g));
    const PreDualIsoRun off = runPreDualIso(input, 0, DISO_FORCED, 0, false, 0);
    const PreDualIsoRun oracle = runPreDualIso(input, 0, DISO_INVALID, 0, false, 1);
    const PreDualIsoRun on = runPreDualIso(input, 0, DISO_FORCED, 0, false, 1);
    ASSERT_TRUE(oracle.output != off.output);
    ASSERT_TRUE(on.output != off.output);
    ASSERT_TRUE(on.output == oracle.output);
}

// R3: the player at full, half and quarter preview scale. R6: its state comes from the receipt (openWithoutHeader).
TEST(DualIsoVerticalStripes, ForcedMarkWithDualIsoOffIsCorrectedInThePlayer)
{
    size_t failures = failuresAgainstOracle("renderFrame8", frame8Hash);
    failures += failuresAgainstOracle("renderFrame8Scaled 2", frame8ScaledHash(2));
    failures += failuresAgainstOracle("renderFrame8Scaled 4", frame8ScaledHash(4));
    ASSERT_EQ(static_cast<size_t>(0), failures);
}

// R4 (and R6): the rendered export.
TEST(DualIsoVerticalStripes, ForcedMarkWithDualIsoOffIsCorrectedInTheRenderedExport)
{
    ASSERT_EQ(static_cast<size_t>(0), failuresAgainstOracle("renderFrame16", frame16Hash));
}

// R5 (and R6): the CinemaDNG frame payload.
TEST(DualIsoVerticalStripes, ForcedMarkWithDualIsoOffIsCorrectedInTheDngPayload)
{
    size_t failures = failuresAgainstOracle("DNG uncompressed", dngHash(UNCOMPRESSED_RAW));
    failures += failuresAgainstOracle("DNG compressed", dngHash(COMPRESSED_RAW));
    ASSERT_EQ(static_cast<size_t>(0), failures);
}

// R7: the raw read of the Look Assist analysis.
TEST(DualIsoVerticalStripes, ForcedMarkWithDualIsoOffIsCorrectedInTheAnalysisRead)
{
    ASSERT_EQ(static_cast<size_t>(0), failuresAgainstOracle("analysis read", analysisReadHash));
}

// C1 and C2: with a Dual ISO header in every mode, and with the forced mark while a Dual ISO mode is on, both fixes
// leave the frame alone. Each input is one that the same fix does change on an ordinary clip.
TEST(DualIsoVerticalStripes, InterleavedRowsSkipBothFixesInTheWorker)
{
    const ClipGeometry g = tinyGeometry();
    const std::vector<uint16_t> interleaved = toClipDepth(g, s0110Frame14(g));
    const std::vector<uint16_t> noisy = toClipDepth(g, patternNoiseFrame14(g));
    struct State { const char * name; int validity; int dualIso; };
    const State states[] = {
        { "DISO_VALID mode 0", DISO_VALID, 0 },   { "DISO_VALID mode 1", DISO_VALID, 1 },
        { "DISO_VALID mode 2", DISO_VALID, 2 },   { "DISO_FORCED mode 1", DISO_FORCED, 1 },
        { "DISO_FORCED mode 2", DISO_FORCED, 2 },
    };
    size_t failures = 0;
    for (const FixCase & c : kFixCases)
    {
        const std::vector<uint16_t> & input = c.pattern ? noisy : interleaved;
        const std::vector<uint16_t> lifted = liftedTo14(g, input);
        ASSERT_TRUE(runPreDualIso(input, c.stripes, DISO_INVALID, 0, c.stripes == 1, c.pattern).output != lifted);
        for (const State & s : states)
        {
            const bool same =
                runPreDualIso(input, c.stripes, s.validity, s.dualIso, c.stripes == 1, c.pattern).output == lifted;
            std::printf("[forced-diso] %s, %s: %s\n", s.name, c.name, same ? "skipped" : "NOT SKIPPED");
            failures += same ? 0 : 1;
        }
    }
    ASSERT_EQ(static_cast<size_t>(0), failures);
}

// A clip deeper than 14 bit (a 16-bit CinemaDNG) gets neither fix: patternnoise.c reads its samples as int16_t, so 40000
// comes back as 0, and the 32-bit product in stripes.c overflows, so a corrected sample passes the white point.
TEST(DualIsoVerticalStripes, SixteenBitClipGetsNeitherFix)
{
    size_t failures = 0;
    for (const int validity : { DISO_FORCED, DISO_INVALID })
        for (const FixCase & c : kFixCases)
        {
            MlvPipelineFixture fixture;
            QString error;
            ASSERT_TRUE(fixture.openTinyDualIso(&error));
            mlvObject_t * video = fixture.video();
            llrawprocObject_t * shared = video->llrawproc;
            const int width = video->RAWI.xRes;
            const int height = video->RAWI.yRes;
            video->RAWI.raw_info.bits_per_pixel = 16;
            video->RAWI.raw_info.black_level = 1024;
            video->RAWI.raw_info.white_level = 65535;
            video->RAWI.raw_info.frame_size = width * height * 2;
            shared->fix_raw = 1;
            shared->focus_pixels = 0;
            shared->bad_pixels = 0;
            shared->dark_frame = 0;
            shared->dual_iso = 0;
            shared->diso_validity = validity;
            shared->pattern_noise = c.pattern;
            llrpSetVerticalStripeMode(video, c.stripes);
            if (c.stripes == 1) llrpComputeStripesOn(video);

            std::vector<uint16_t> input(static_cast<size_t>(width) * static_cast<size_t>(height), 40000);
            if (c.stripes)
            {
                for (size_t i = 0; i < input.size(); ++i) input[i] = (i % width) % 8 == 3 ? 38000 : 42000;
                input[3] = 43000;
            }
            std::vector<uint16_t> output = input;
            applyLLRawProcObjectPreDualIsoFixes(video, output.data(), output.size() * sizeof(uint16_t));
            const bool same = output == input;
            std::printf("[forced-diso] 16 bit, validity %d, %s: %s (sample 3: %d -> %d)\n", validity, c.name,
                        same ? "left alone" : "CHANGED", static_cast<int>(input[3]), static_cast<int>(output[3]));
            failures += same ? 0 : 1;
        }
    ASSERT_EQ(static_cast<size_t>(0), failures);
}

// C3: Force On (the forced mark with mode 1) merges to the same picture with both fixes on and off.
TEST(DualIsoVerticalStripes, ForcedOnMergeIgnoresBothFixes)
{
    std::string hashes[2];
    for (const int on : { 0, 1 })
    {
        MlvPipelineFixture fixture;
        openWithoutHeader(fixture, DISO_FORCED, 1, on ? 2 : 0, on);
        llrpResetLastRunTimingForCurrentThread();
        hashes[on] = frame16Hash(fixture);
        ASSERT_EQ(static_cast<int>(LLRP_DUAL_ISO_OUTCOME_APPLIED), llrpGetLastDualIsoOutcome());
    }
    std::printf("[forced-diso] merged frame, fixes off %s, on %s\n", hashes[0].c_str(), hashes[1].c_str());
    ASSERT_EQ(hashes[0], hashes[1]);
}

// C4: the preview-scale plan of a forced-on clip does not ask for the full-res pass for either fix alone.
TEST(DualIsoVerticalStripes, ForcedOnPreviewScalePlanTreatsBothFixesAsInert)
{
    qunsetenv("MLVAPP_DISABLE_CPU_DUALISO_PREVIEW_SCALE_RECON");
    qunsetenv("MLVAPP_GPU_PLAYBACK_RECON");
    size_t failures = 0;
    for (const FixCase & c : kFixCases)
    {
        MlvPipelineFixture fixture;
        openWithoutHeader(fixture, DISO_FORCED, 1, c.stripes, c.pattern);
        mlvObject_t * video = fixture.video();
        video->llrawproc->focus_pixels = 0;
        video->llrawproc->bad_pixels = 0;
        ASSERT_FALSE(fixture.renderFrame8(0).empty());  // settles the exposure match at full resolution
        for (const int scale : { 2, 4 })
        {
            mlvDualIsoPreviewScaleRecon_t plan;
            const int got = mlvDualIsoPreviewScaleReconPlan(video, scale, &plan);
            const bool ok = got == 1 && plan.scale == scale && plan.fullResFixes == 0;
            std::printf("[forced-diso] forced on, %s: x%d plan %d fullResFixes %d (want 0) reason %s: %s\n", c.name, scale,
                        got, plan.fullResFixes, plan.reason, ok ? "ok" : "WRONG");
            failures += ok ? 0 : 1;
        }
    }
    ASSERT_EQ(static_cast<size_t>(0), failures);
}

// C5: with both fixes off (the shipping default) the forced mark with mode 0 changes nothing on any path.
TEST(DualIsoVerticalStripes, ForcedMarkWithBothFixesOffMatchesAnUnmarkedClip)
{
    const ClipGeometry g = tinyGeometry();
    const std::vector<uint16_t> input = toClipDepth(g, s0110Frame14(g));
    ASSERT_TRUE(runPreDualIso(input, 0, DISO_FORCED, 0, false).output
                == runPreDualIso(input, 0, DISO_INVALID, 0, false).output);

    struct Path { const char * name; Render render; };
    const Path paths[] = {
        { "renderFrame8", frame8Hash },
        { "renderFrame8Scaled 2", frame8ScaledHash(2) },
        { "renderFrame8Scaled 4", frame8ScaledHash(4) },
        { "renderFrame16", frame16Hash },
        { "DNG uncompressed", dngHash(UNCOMPRESSED_RAW) },
        { "DNG compressed", dngHash(COMPRESSED_RAW) },
        { "analysis read", analysisReadHash },
    };
    for (const Path & p : paths)
    {
        const std::string forced = renderWithoutHeader(p.render, DISO_FORCED, 0, 0);
        std::printf("[forced-diso] both fixes off, %s: %s\n", p.name, forced.c_str());
        ASSERT_EQ(unmarkedOffHash(p.name, p.render), forced);
    }
}

namespace {

// The Dual ISO mode as the app switches it on an open clip (MainWindow::applyEffectiveDualIsoPlaybackSettings): the mode,
// the levels, then the cached frames. The kept debayered frame is found by its frame number alone, so a switch without the
// reset returns the picture of the old mode.
void switchDualIsoMode(MlvPipelineFixture & fixture, int mode)
{
    mlvObject_t * video = fixture.video();
    llrpSetDualIsoMode(video, mode);
    processingSetBlackAndWhiteLevel(video->processing, getMlvBlackLevel(video), getMlvWhiteLevel(video),
                                    getMlvBitdepth(video));
    llrpResetDngBWLevels(video);
    resetMlvCache(video);
    resetMlvCachedFrame(video);
}

struct SwitchedRender
{
    std::string hash;
    uint64_t runs = 0;  // raw worker runs of this render; 0 means that an old picture came back
    int outcome = 0;
};

SwitchedRender renderAfterSwitch(MlvPipelineFixture & fixture, int mode)
{
    switchDualIsoMode(fixture, mode);
    llrpResetLastRunTimingForCurrentThread();
    llrpResetDebugRunCount();
    SwitchedRender render;
    render.hash = frame16Hash(fixture);
    render.runs = llrpGetDebugRunCount();
    render.outcome = llrpGetLastDualIsoOutcome();
    return render;
}

} // namespace

// C6: the Dual ISO mode changes on one open clip with stripes on: off corrects, on skips, off corrects again. (Its first
// step is the fault itself, so this row is red without the repair.)
TEST(DualIsoVerticalStripes, StripeFixFollowsTheDualIsoModeOnOneForcedClip)
{
    // The worker, on the synthetic frame.
    const ClipGeometry g = tinyGeometry();
    const std::vector<uint16_t> flat = toClipDepth(g, sFlatFrame14(g));
    const std::vector<uint16_t> lifted = liftedTo14(g, flat);
    const std::vector<uint16_t> corrected = stripesOracle(g, lifted, 1);
    ASSERT_TRUE(corrected != lifted);
    size_t failures = 0;
    {
        MlvPipelineFixture fixture;
        openWithoutHeader(fixture, DISO_FORCED, 0, 1, 0);
        mlvObject_t * video = fixture.video();
        video->llrawproc->focus_pixels = 0;
        for (const int mode : { 0, 1, 0 })
        {
            llrpSetDualIsoMode(video, mode);
            std::vector<uint16_t> frame = flat;
            applyLLRawProcObjectPreDualIsoFixes(video, frame.data(), frame.size() * sizeof(uint16_t));
            const bool ok = frame == (mode ? lifted : corrected);
            std::printf("[forced-diso] worker, mode %d: %s\n", mode, ok ? "ok" : "WRONG");
            failures += ok ? 0 : 1;
        }
    }

    // The rendered frame. Every step has to run the raw worker again, and a mode-1 step has to merge.
    {
        MlvPipelineFixture off;
        MlvPipelineFixture on;
        openWithoutHeader(off, DISO_FORCED, 0, 0, 0);
        openWithoutHeader(on, DISO_FORCED, 0, 1, 0);
        const std::string oracle = renderWithoutHeader(frame16Hash, DISO_INVALID, 1, 0);
        for (const int mode : { 0, 1, 0 })
        {
            const SwitchedRender plain = renderAfterSwitch(off, mode);
            const SwitchedRender got = renderAfterSwitch(on, mode);
            const int outcome = mode ? LLRP_DUAL_ISO_OUTCOME_APPLIED : LLRP_DUAL_ISO_OUTCOME_NOT_ATTEMPTED;
            const bool fresh = plain.runs > 0 && got.runs > 0 && plain.outcome == outcome && got.outcome == outcome;
            const bool picture = mode ? got.hash == plain.hash : (got.hash == oracle && got.hash != plain.hash);
            std::printf("[forced-diso] renderFrame16, mode %d: picture %s; worker runs %d and %d, Dual ISO outcome %d and %d: "
                        "%s\n", mode, picture ? "ok" : "WRONG", static_cast<int>(plain.runs), static_cast<int>(got.runs),
                        plain.outcome, got.outcome, fresh ? "ok" : "WRONG");
            failures += (picture && fresh) ? 0 : 1;
        }
    }
    ASSERT_EQ(static_cast<size_t>(0), failures);
}
