// CPU-DUALISO-AT-PREVIEW-SCALE-1: the phase-3 recon worker reconstructs dual ISO at
// the playback preview scale (mlvDualIsoPreviewScaleReconPlan / ...Run) and the
// process stage consumes it (getMlvProcessedFrame8ScaledFromReducedReconnedRaw16).
// These tests drive those entries exactly as RenderFrameThread does, on the fixture
// clips, and pin:
//  (a) export/full-quality output is untouched by the new path (same bytes as a
//      clean object; the suite-wide --check-golden hashes cover the rest);
//  (b) playback at x2 and x4 takes the reduced path;
//  (c) the reduced preview is within a stated tolerance of the downscaled full-res
//      recon, including per-channel cast bounds;
//  (d) mutation: forcing full resolution (the kill switch) makes (b)'s check fail;
//  (e) a reduced-scale playback session publishes nothing to the shared llrawproc
//      state, so a later export in the same process equals a fresh-process export;
//  (f) the reduced frame is published under a signature distinct from the full
//      recon, so a paused/scrubbed full-path render is never served it.
#include "../common/minitest.h"
#include "../common/repo_paths.h"
#include "mlv_pipeline_fixture.h"
#include "dualiso_mesh_metrics.h"
#include "../../src/mlv/llrawproc/llrawproc.h"
#include "../../src/mlv/llrawproc/dualiso.h"
#include "../../src/processing/raw_processing.h"
#include "../../src/processing/playback_downsample.h"
#include "playback_path_test_state.h"
#include "../../platform/qt/PlaybackInfoLabelPolicy.h"
#include "../../platform/qt/Debayered16ReconReusePolicy.h"

#include <QDir>
#include <QImage>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#ifdef _WIN32
#define CPU_DUALISO_TEST_SETENV(name, value) _putenv_s((name), (value))
#define CPU_DUALISO_TEST_UNSETENV(name) _putenv_s((name), "")
#else
#define CPU_DUALISO_TEST_SETENV(name, value) setenv((name), (value), 1)
#define CPU_DUALISO_TEST_UNSETENV(name) unsetenv((name))
#endif

namespace {

const char * const kKillSwitch = "MLVAPP_DISABLE_CPU_DUALISO_PREVIEW_SCALE_RECON";

// RenderFrameThread's PlaybackPreviewModeGuard, for the duration of one render.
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

struct KillSwitchGuard
{
    KillSwitchGuard() { CPU_DUALISO_TEST_UNSETENV(kKillSwitch); CPU_DUALISO_TEST_UNSETENV("MLVAPP_GPU_PLAYBACK_RECON"); }
    ~KillSwitchGuard() { CPU_DUALISO_TEST_UNSETENV(kKillSwitch); }
};

bool openHqFixture(MlvPipelineFixture & fixture, bool large)
{
    QString error;
    const bool opened = large
        ? fixture.openClipFile(repo_file_path(QStringLiteral("tests/fixtures/clips/large_dual_iso.mlv")), &error)
        : fixture.openTinyDualIso(&error);
    if (!opened) return false;
    if (!fixture.loadReceipt(large ? QStringLiteral("tests/fixtures/receipts/large_dual_iso_hq.marxml")
                                   : QStringLiteral("tests/fixtures/receipts/tiny_dual_iso_hq.marxml"),
                             &error)) return false;
    return fixture.applyReceipt(&error);
}

std::vector<uint16_t> decodeRaw(MlvPipelineFixture & fixture, uint64_t frame)
{
    std::vector<uint16_t> raw(static_cast<size_t>(fixture.width()) * static_cast<size_t>(fixture.height()));
    const int rc = getMlvRawFrameUint16(fixture.video(), frame, raw.data());
    if (rc != 0)
    {
        std::printf("[cpu-dualiso-preview-scale] frame %d raw decode rc=%d\n", static_cast<int>(frame), rc);
        raw.clear();
    }
    return raw;
}

size_t outputBytes(MlvPipelineFixture & fixture, int scale)
{
    int w = 0, h = 0;
    mlvFrameOutputDimensions(fixture.video(), scale, &w, &h);
    return static_cast<size_t>(w) * static_cast<size_t>(h) * 3u;
}

// What RenderFrameThread does for one frame on the reduced path: recon worker
// (plan + run on a worker state), then the process stage. Returns false whenever
// any step declines, i.e. whenever the frame would have been reconstructed at full
// resolution instead. outPlan/outFrame are filled on success.
bool reducedPathTaken(MlvPipelineFixture & fixture, uint64_t frame, int scale,
                      mlvDualIsoPreviewScaleRecon_t * outPlan, std::vector<uint8_t> * outFrame,
                      std::vector<uint16_t> * outReducedBayer = nullptr)
{
    mlvDualIsoPreviewScaleRecon_t plan;
    if (!mlvDualIsoPreviewScaleReconPlan(fixture.video(), scale, &plan) || plan.scale != scale)
    {
        std::printf("[cpu-dualiso-preview-scale] frame %d x%d full res: %s\n",
                    static_cast<int>(frame), scale, plan.reason);
        return false;
    }
    std::vector<uint16_t> raw = decodeRaw(fixture, frame);
    if (raw.empty()) return false;
    std::vector<uint16_t> reduced(static_cast<size_t>(plan.reducedWidth) * static_cast<size_t>(plan.reducedHeight));
    WorkerState worker;
    const int rc = mlvDualIsoPreviewScaleReconRun(fixture.video(), &plan, raw.data(), reduced.data(),
                                                  &worker.state, 1, nullptr, nullptr);
    if (rc != 1)
    {
        std::printf("[cpu-dualiso-preview-scale] frame %d x%d run rc=%d\n", static_cast<int>(frame), scale, rc);
        return false;
    }
    std::vector<uint8_t> out(outputBytes(fixture, scale));
    PreviewEnvelope envelope(scale);
    if (getMlvProcessedFrame8ScaledFromReducedReconnedRaw16(fixture.video(), frame, reduced.data(),
                                                            plan.reducedWidth, plan.reducedHeight, plan.scale,
                                                            out.data(), 1, scale) != 1)
    {
        std::printf("[cpu-dualiso-preview-scale] frame %d x%d process stage declined\n",
                    static_cast<int>(frame), scale);
        return false;
    }
    if (outPlan) *outPlan = plan;
    if (outFrame) *outFrame = out;
    if (outReducedBayer) *outReducedBayer = reduced;
    return true;
}

// The pre-card phase-3 playback frame: full-sensor recon on a worker state, then
// the reconned-raw process stage (Bayer->RGB box downsample at the preview scale).
bool fullReconPreview(MlvPipelineFixture & fixture, uint64_t frame, int scale, std::vector<uint8_t> * outFrame)
{
    std::vector<uint16_t> raw = decodeRaw(fixture, frame);
    if (raw.empty()) return false;
    WorkerState worker;
    applyLLRawProcObjectWorker(fixture.video(), raw.data(), raw.size() * sizeof(uint16_t), &worker.state, 0);
    std::vector<uint8_t> out(outputBytes(fixture, scale));
    PreviewEnvelope envelope(scale);
    if (getMlvProcessedFrame8ScaledFromReconnedRaw16(fixture.video(), frame, raw.data(), out.data(), 1, scale, 0) != 1)
        return false;
    *outFrame = out;
    return true;
}

struct SharedDualIsoState
{
    int pattern = 0;
    int autoCorrection = 0;
    double evCorrection = 0.0;
    int blackDelta = 0;
};

SharedDualIsoState sharedState(MlvPipelineFixture & fixture)
{
    SharedDualIsoState s;
    s.pattern = fixture.video()->llrawproc->diso_pattern;
    s.autoCorrection = fixture.video()->llrawproc->diso_auto_correction;
    s.evCorrection = fixture.video()->llrawproc->diso_ev_correction;
    s.blackDelta = fixture.video()->llrawproc->diso_black_delta;
    return s;
}

} // namespace

// (b) x2 and x4 playback reconstruct at the preview scale once a full-resolution
// recon has settled the exposure match (the first export-path render does that, as
// the first full-res playback frame does in the app).
TEST(CpuDualIsoPreviewScale, PlaybackAtScale2And4TakesReducedRecon)
{
    KillSwitchGuard guard;
    MlvPipelineFixture fixture;
    ASSERT_TRUE(openHqFixture(fixture, false));
    ASSERT_TRUE(llrpHQDualIso(fixture.video()) != 0);
    ASSERT_FALSE(fixture.renderFrame8(0).empty());

    for (const int scale : { 2, 4 })
    {
        mlvDualIsoPreviewScaleRecon_t plan;
        std::vector<uint8_t> frame;
        ASSERT_TRUE(reducedPathTaken(fixture, 1, scale, &plan, &frame));
        ASSERT_EQ(scale, plan.scale);
        ASSERT_EQ(fixture.width() / scale, plan.reducedWidth);
        ASSERT_TRUE(plan.reducedHeight > 0);
        ASSERT_TRUE(plan.reducedHeight <= fixture.height() / scale);
        ASSERT_EQ(std::string("none"), std::string(plan.reason));
        ASSERT_EQ(outputBytes(fixture, scale), frame.size());
    }

    // Scale 1 is never reduced.
    mlvDualIsoPreviewScaleRecon_t plan1;
    ASSERT_EQ(0, mlvDualIsoPreviewScaleReconPlan(fixture.video(), 1, &plan1));
    ASSERT_EQ(1, plan1.scale);
}

// (d) Mutation of (b): forcing full resolution in playback (the kill switch that
// production honours) makes exactly the check (b) relies on fail, at both scales.
TEST(CpuDualIsoPreviewScale, ForcingFullResInPlaybackFailsReducedPathCheck)
{
    KillSwitchGuard guard;
    MlvPipelineFixture fixture;
    ASSERT_TRUE(openHqFixture(fixture, false));
    ASSERT_FALSE(fixture.renderFrame8(0).empty());
    ASSERT_TRUE(reducedPathTaken(fixture, 1, 4, nullptr, nullptr));

    CPU_DUALISO_TEST_SETENV(kKillSwitch, "1");
    for (const int scale : { 2, 4 })
    {
        ASSERT_FALSE(reducedPathTaken(fixture, 1, scale, nullptr, nullptr));
        mlvDualIsoPreviewScaleRecon_t plan;
        ASSERT_EQ(0, mlvDualIsoPreviewScaleReconPlan(fixture.video(), scale, &plan));
        ASSERT_EQ(1, plan.scale);
        ASSERT_TRUE(std::strstr(plan.reason, kKillSwitch) != nullptr);
    }
    // The CUDA backend's GPU recon also forces the full-resolution path.
    CPU_DUALISO_TEST_UNSETENV(kKillSwitch);
    CPU_DUALISO_TEST_SETENV("MLVAPP_GPU_PLAYBACK_RECON", "1");
    ASSERT_FALSE(reducedPathTaken(fixture, 1, 4, nullptr, nullptr));
    CPU_DUALISO_TEST_UNSETENV("MLVAPP_GPU_PLAYBACK_RECON");
}

// The exposure match is not estimated on reduced data: while histogram matching
// (auto -2) has not settled at full resolution, the plan keeps full resolution.
TEST(CpuDualIsoPreviewScale, UnsettledHistogramMatchKeepsFullResolution)
{
    KillSwitchGuard guard;
    MlvPipelineFixture fixture;
    ASSERT_TRUE(openHqFixture(fixture, false));
    fixture.video()->llrawproc->diso_auto_correction = -2;
    fixture.video()->llrawproc->diso_ev_correction = 1;
    fixture.video()->llrawproc->diso_black_delta = -1;
    mlvDualIsoPreviewScaleRecon_t plan;
    ASSERT_EQ(0, mlvDualIsoPreviewScaleReconPlan(fixture.video(), 4, &plan));
    ASSERT_TRUE(std::strstr(plan.reason, "exposure match") != nullptr);
}

// (c) Tolerance against the downscaled full-res recon (the pre-card playback frame
// at the same preview scale), on the large fixture. Metric, on the 8-bit preview
// over the rows both frames reconstruct:
//  - per-channel mean ratio reduced/full within 1 +/- 0.03 (a cast moves R and B
//    against G; the x2/x4 magenta casts that shipped before were > 10 %),
//  - R/G and B/G mean ratios within 0.03 of the full recon's (cast, independent of
//    overall exposure),
//  - PSNR >= 24 dB and mean absolute error <= 6 code values (structure; the reduced
//    recon decimates whole 4-row ISO blocks, so it aliases rather than blurs).
TEST(CpuDualIsoPreviewScale, ReducedPreviewWithinToleranceOfDownscaledFullRecon)
{
    KillSwitchGuard guard;
    MlvPipelineFixture fixture;
    ASSERT_TRUE(openHqFixture(fixture, true));
    ASSERT_FALSE(fixture.renderFrame8(0).empty());

    for (const int scale : { 2, 4 })
    {
        mlvDualIsoPreviewScaleRecon_t plan;
        std::vector<uint8_t> reduced;
        std::vector<uint8_t> full;
        ASSERT_TRUE(reducedPathTaken(fixture, 2, scale, &plan, &reduced));
        ASSERT_TRUE(fullReconPreview(fixture, 2, scale, &full));
        ASSERT_EQ(full.size(), reduced.size());

        const size_t rowBytes = static_cast<size_t>(plan.reducedWidth) * 3u;
        const size_t compared = rowBytes * static_cast<size_t>(plan.reducedHeight);
        double sumReduced[3] = { 0.0, 0.0, 0.0 };
        double sumFull[3] = { 0.0, 0.0, 0.0 };
        double sumAbs = 0.0;
        double sumSq = 0.0;
        for (size_t i = 0; i < compared; ++i)
        {
            const double r = reduced[i];
            const double f = full[i];
            sumReduced[i % 3] += r;
            sumFull[i % 3] += f;
            sumAbs += std::fabs(r - f);
            sumSq += (r - f) * (r - f);
        }
        const double mae = sumAbs / static_cast<double>(compared);
        const double mse = sumSq / static_cast<double>(compared);
        const double psnr = mse > 0.0 ? 10.0 * std::log10(255.0 * 255.0 / mse) : 99.0;
        double ratio[3];
        for (int c = 0; c < 3; ++c) ratio[c] = sumFull[c] > 0.0 ? sumReduced[c] / sumFull[c] : 1.0;
        const double rgReduced = sumReduced[0] / sumReduced[1];
        const double rgFull = sumFull[0] / sumFull[1];
        const double bgReduced = sumReduced[2] / sumReduced[1];
        const double bgFull = sumFull[2] / sumFull[1];
        std::printf("[cpu-dualiso-preview-scale] x%d reduced %dx%d: mean ratio R=%.4f G=%.4f B=%.4f "
                    "R/G %.4f vs %.4f B/G %.4f vs %.4f MAE=%.3f PSNR=%.2f dB\n",
                    scale, plan.reducedWidth, plan.reducedHeight, ratio[0], ratio[1], ratio[2],
                    rgReduced, rgFull, bgReduced, bgFull, mae, psnr);
        for (int c = 0; c < 3; ++c) ASSERT_NEAR(1.0, ratio[c], 0.03);
        ASSERT_NEAR(rgFull, rgReduced, 0.03);
        ASSERT_NEAR(bgFull, bgReduced, 0.03);
        ASSERT_TRUE(psnr >= 24.0);
        ASSERT_TRUE(mae <= 6.0);
    }
}

// (a)+(e) A reduced-scale playback session in this process leaves the shared
// llrawproc state exactly where the full-res render left it, and the export path
// (getMlvProcessedFrame8/16, never the preview entries) then produces the same
// bytes as a fresh object that never played.
TEST(CpuDualIsoPreviewScale, ExportAfterReducedPlaybackEqualsFreshProcessExport)
{
    KillSwitchGuard guard;
    MlvPipelineFixture played;
    ASSERT_TRUE(openHqFixture(played, false));
    ASSERT_FALSE(played.renderFrame8(0).empty());
    const SharedDualIsoState settled = sharedState(played);
    for (const uint64_t frame : { 0u, 1u })  // the tiny fixture has two frames
    {
        ASSERT_TRUE(reducedPathTaken(played, frame, 4, nullptr, nullptr));
        ASSERT_TRUE(reducedPathTaken(played, frame, 2, nullptr, nullptr));
    }
    const SharedDualIsoState after = sharedState(played);
    ASSERT_EQ(settled.pattern, after.pattern);
    ASSERT_EQ(settled.autoCorrection, after.autoCorrection);
    ASSERT_EQ(settled.evCorrection, after.evCorrection);
    ASSERT_EQ(settled.blackDelta, after.blackDelta);
    const std::vector<uint8_t> played8 = played.renderFrame8(1);
    const std::vector<uint16_t> played16 = played.renderFrame16(1);

    MlvPipelineFixture fresh;
    ASSERT_TRUE(openHqFixture(fresh, false));
    ASSERT_FALSE(fresh.renderFrame8(0).empty());
    const std::vector<uint8_t> fresh8 = fresh.renderFrame8(1);
    const std::vector<uint16_t> fresh16 = fresh.renderFrame16(1);

    ASSERT_FALSE(fresh8.empty());
    ASSERT_TRUE(played8 == fresh8);
    ASSERT_FALSE(fresh16.empty());
    ASSERT_TRUE(played16 == fresh16);
}

// (e) The scaled llrawproc subset estimates the exposure match from whatever it is
// handed; with NO_PUBLISH that estimate never reaches the shared object. Mutation:
// the same call without the flag publishes (this is why the plan also refuses an
// unsettled match).
TEST(CpuDualIsoPreviewScale, ScaledSubsetNoPublishKeepsSharedExposureMatch)
{
    KillSwitchGuard guard;
    for (const bool publish : { false, true })
    {
        MlvPipelineFixture fixture;
        ASSERT_TRUE(openHqFixture(fixture, false));
        const int fullW = fixture.width();
        const int sourceH = (fixture.height() / 16) * 16;
        std::vector<uint16_t> raw = decodeRaw(fixture, 0);
        ASSERT_FALSE(raw.empty());
        llrpEnsureDualIsoPatternSeeded(fixture.video(), raw.data(), fullW, fixture.height());
        fixture.video()->llrawproc->diso_auto_correction = -2;
        fixture.video()->llrawproc->diso_ev_correction = 1;
        fixture.video()->llrawproc->diso_black_delta = -1;
        std::vector<uint16_t> reduced(static_cast<size_t>(fullW / 4) * static_cast<size_t>(sourceH / 4));
        int w = 0, h = 0;
        ASSERT_EQ(0, pl_downsample_bayer_to_bayer_4x(raw.data(), fullW, sourceH, reduced.data(), &w, &h, 1));
        WorkerState worker;
        const int flags = LLRP_WITH_DIMS_FULLRES_FIXES_APPLIED | (publish ? 0 : LLRP_WITH_DIMS_NO_PUBLISH);
        ASSERT_EQ(1, applyLLRawProcObjectWorker_with_dims(fixture.video(), reduced.data(),
                                                          reduced.size() * sizeof(uint16_t), w, h,
                                                          &worker.state, flags));
        const SharedDualIsoState s = sharedState(fixture);
        if (publish)
        {
            ASSERT_TRUE(s.evCorrection != 1.0 || s.blackDelta != -1);
        }
        else
        {
            ASSERT_EQ(1.0, s.evCorrection);
            ASSERT_EQ(-1, s.blackDelta);
            ASSERT_EQ(-2, s.autoCorrection);
        }
    }
}

// (f) The reduced frame is published under a signature that no full-recon lookup
// can match, so the current-frame signature (which the GUI display path keys on)
// differs between the reduced and the full recon of the same frame, and a later
// full-path render of that frame at the same scale (pause / scrub) is not served
// the reduced pixels: it equals the same render on a fresh object.
TEST(CpuDualIsoPreviewScale, ReducedReconUsesDistinctProcessedFrameSignature)
{
    KillSwitchGuard guard;
    for (const int scale : { 2, 4 })
    {
        const uint64_t base = 0x0123456789abcdefull;
        ASSERT_NE(base, mlvReducedReconProcessedFrameSignature(base, scale));
        ASSERT_NE(mlvReducedReconProcessedFrameSignature(base, 2), mlvReducedReconProcessedFrameSignature(base, 4));
    }

    MlvPipelineFixture fixture;
    ASSERT_TRUE(openHqFixture(fixture, false));
    ASSERT_FALSE(fixture.renderFrame8(0).empty());
    ASSERT_TRUE(reducedPathTaken(fixture, 1, 4, nullptr, nullptr));
    const uint64_t fullSignature = mlvProcessedFrameSignatureWithScale(fixture.video(), 1, 4);
    ASSERT_EQ(1, fixture.video()->current_processed_frame_8bit_active);
    ASSERT_EQ(mlvReducedReconProcessedFrameSignature(fullSignature, 4),
              fixture.video()->current_processed_frame_8bit_signature);
    ASSERT_NE(fullSignature, fixture.video()->current_processed_frame_8bit_signature);

    std::vector<uint8_t> afterReduced(outputBytes(fixture, 4));
    getMlvProcessedFrame8Scaled(fixture.video(), 1, afterReduced.data(), 1, 4);

    MlvPipelineFixture fresh;
    ASSERT_TRUE(openHqFixture(fresh, false));
    ASSERT_FALSE(fresh.renderFrame8(0).empty());
    std::vector<uint8_t> freshFrame(outputBytes(fresh, 4));
    getMlvProcessedFrame8Scaled(fresh.video(), 1, freshFrame.data(), 1, 4);
    ASSERT_TRUE(afterReduced == freshFrame);
}

// CPU-DUALISO-REDUCED-ISO-NOTCH-1: the CPU reduced route (the recon worker's plan + run,
// then the process stage, at playback hint 0 as the worker runs it) applies the reduced
// ISO-period notch (dualiso_reduced_iso_period_notch16) to its reduced recon, as the CUDA
// reduced route does in its last kernel. Large fixture, frame 2, x2 and x4; ref_box is the
// full-res recon's preview at the same scale (fullReconPreview). Gates, pre-registered:
//  B1 the route's reduced Bayer == the notch of the same recon without it, exactly;
//  L1 rowPeriod4Energy <= 0.02;  L2 columnPeriod4Energy <= 3 x ref_box + 0.02;
//  L4 per-channel mean route / ref_box within 0.02;  L3 lag-4 detail >= 0.55 x ref_box.
// Reported only: the same metrics without the notch, and the notch's cost (scratch notch
// plus copy-back, median of 50) at the M16-1243 reduced sizes. MLVAPP_NOTCH_EYEBALL_DIR
// writes the 8-bit route, unnotched and ref_box previews as PNGs.
// Mutations: notch never applied, applied twice, in place, applied for flags 0 (the
// helper then notches too) all fail B1.
TEST(CpuDualIsoPreviewScale, ReducedRouteNotchesTheIsoPeriod)
{
    using namespace dualiso_mesh_metrics;
    KillSwitchGuard guard;
    MlvPipelineFixture fixture;
    ASSERT_TRUE(openHqFixture(fixture, true));
    ASSERT_FALSE(fixture.renderFrame8(0).empty());
    mlvObject_t * video = fixture.video();
    const char * eyeballDir = std::getenv("MLVAPP_NOTCH_EYEBALL_DIR");
    bool pass = true;
    for (const int scale : { 2, 4 })
    {
        mlvDualIsoPreviewScaleRecon_t plan;
        std::vector<uint8_t> route;
        std::vector<uint16_t> routeBayer;
        const uint64_t notchFrames = mlvDualIsoReducedIsoNotchFrames();
        ASSERT_TRUE(reducedPathTaken(fixture, 2, scale, &plan, &route, &routeBayer));
        ASSERT_EQ(notchFrames + 1, mlvDualIsoReducedIsoNotchFrames());
        const int rw = plan.reducedWidth;
        const int rh = plan.reducedHeight;
        int w = 0, h = 0;
        mlvFrameOutputDimensions(video, scale, &w, &h);
        ASSERT_EQ(rw, w);

        const std::vector<uint16_t> unnotched = unnotchedCpuReducedRecon(video, plan, decodeRaw(fixture, 2));
        ASSERT_EQ(routeBayer.size(), unnotched.size());
        ASSERT_EQ(notchFrames + 1, mlvDualIsoReducedIsoNotchFrames());
        std::vector<uint16_t> expected(unnotched.size());
        dualiso_reduced_iso_period_notch16(expected.data(), unnotched.data(), rw, rh);
        const bool b1 = routeBayer == expected;

        std::vector<uint8_t> off(outputBytes(fixture, scale));
        {
            PreviewEnvelope envelope(scale);
            ASSERT_EQ(1, getMlvProcessedFrame8ScaledFromReducedReconnedRaw16(video, 2, unnotched.data(), rw, rh,
                                                                             plan.scale, off.data(), 1, scale));
        }
        std::vector<uint8_t> refBox;
        ASSERT_TRUE(fullReconPreview(fixture, 2, scale, &refBox));
        ASSERT_EQ(route.size(), refBox.size());

        const double l1 = rowPeriod4Energy(route, w, rh);
        const double l1Off = rowPeriod4Energy(off, w, rh);
        const double l1Box = rowPeriod4Energy(refBox, w, rh);
        const double l2 = columnPeriod4Energy(route, w, rh);
        const double l2Off = columnPeriod4Energy(off, w, rh);
        const double l2Box = columnPeriod4Energy(refBox, w, rh);
        const double l3 = lag4VerticalLumaDetail(route, w, rh);
        const double l3Off = lag4VerticalLumaDetail(off, w, rh);
        const double l3Box = lag4VerticalLumaDetail(refBox, w, rh);
        std::printf("[cpu-dualiso-preview-scale] notch x%d %dx%d: B1 route == notch(unnotched) %s "
                    "(route == unnotched %s) | L1 row-p4 %.4f <= 0.02 (unnotched %.4f, ref_box %.4f) | "
                    "L2 col-p4 %.4f (unnotched %.4f, ref_box %.4f, bound %.4f) | L3 lag4 %.4f / ref_box %.4f = %.4f "
                    "(tripwire >= 0.55; unnotched %.4f)\n",
                    scale, rw, rh, b1 ? "yes" : "NO", routeBayer == unnotched ? "yes" : "no",
                    l1, l1Off, l1Box, l2, l2Off, l2Box, 3.0 * l2Box + 0.02, l3, l3Box, l3 / l3Box, l3Off / l3Box);
        pass = pass && b1;
        pass = pass && l1 <= 0.02;
        pass = pass && l2 <= 3.0 * l2Box + 0.02;
        pass = pass && l3 >= 0.55 * l3Box;
        for (int c = 0; c < 3; ++c)
        {
            const double ratio = channelMean(route, w, rh, c) / channelMean(refBox, w, rh, c);
            const double ratioOff = channelMean(off, w, rh, c) / channelMean(refBox, w, rh, c);
            std::printf("[cpu-dualiso-preview-scale] notch x%d L4 channel %d route/ref_box %.4f (within 0.02; "
                        "unnotched %.4f)\n", scale, c, ratio, ratioOff);
            pass = pass && std::fabs(ratio - 1.0) <= 0.02;
        }

        if (eyeballDir && *eyeballDir)
        {
            QDir().mkpath(QString::fromLocal8Bit(eyeballDir));
            auto save = [&](const std::vector<uint8_t> & rgb, const char * label) {
                const QString path = QString::fromLocal8Bit(eyeballDir)
                                   + QStringLiteral("/x%1-%2.png").arg(scale).arg(QLatin1String(label));
                QImage(rgb.data(), w, rh, w * 3, QImage::Format_RGB888).copy().save(path);
            };
            save(route, "route");
            save(off, "unnotched");
            save(refBox, "ref_box");
        }
    }

    // Cost: the notch into a scratch plus the copy back, as the route runs it, at the
    // M16-1243 reduced sizes (x4 452x564, x2 904x1132). Report only; the gate is read
    // on the build host (<= 0.6 ms at x4, <= 2.0 ms at x2).
    for (const int scale : { 4, 2 })
    {
        const int cw = scale == 4 ? 452 : 904;
        const int ch = scale == 4 ? 564 : 1132;
        std::vector<uint16_t> src(static_cast<size_t>(cw) * ch), scratch(src.size());
        uint32_t seed = 12345u;
        for (uint16_t & v : src)
        {
            seed = seed * 1664525u + 1013904223u;
            v = static_cast<uint16_t>(2048u + (seed >> 20));
        }
        std::vector<double> ms;
        for (int rep = 0; rep < 50; ++rep)
        {
            const auto t0 = std::chrono::steady_clock::now();
            dualiso_reduced_iso_period_notch16(scratch.data(), src.data(), cw, ch);
            std::memcpy(src.data(), scratch.data(), src.size() * sizeof(uint16_t));
            const auto t1 = std::chrono::steady_clock::now();
            ms.push_back(std::chrono::duration<double, std::milli>(t1 - t0).count());
        }
        std::nth_element(ms.begin(), ms.begin() + ms.size() / 2, ms.end());
        std::printf("[cpu-dualiso-preview-scale] notch cost x%d %dx%d: median %.3f ms of 50 (gate <= %.1f ms)\n",
                    scale, cw, ch, ms[ms.size() / 2], scale == 4 ? 0.6 : 2.0);
    }
    ASSERT_TRUE(pass);
}

// CPU-DUALISO-REDUCED-ISO-NOTCH-1: a notch that cannot get its scratch fails the reduced
// run like a failed recon, so the worker reconstructs that frame at full resolution and
// nothing is published or counted. Mutation: presenting the unnotched recon instead.
TEST(CpuDualIsoPreviewScale, ReducedIsoNotchScratchFailureFallsBackToFullRes)
{
    KillSwitchGuard guard;
    MlvPipelineFixture fixture;
    ASSERT_TRUE(openHqFixture(fixture, false));
    ASSERT_FALSE(fixture.renderFrame8(0).empty());
    const SharedDualIsoState settled = sharedState(fixture);
    const uint64_t notchFrames = mlvDualIsoReducedIsoNotchFrames();
    for (const int scale : { 2, 4 })
    {
        llrpFailReducedIsoNotchScratchForTesting(1);
        const bool taken = reducedPathTaken(fixture, 1, scale, nullptr, nullptr);
        llrpFailReducedIsoNotchScratchForTesting(0);
        ASSERT_FALSE(taken);
    }
    ASSERT_EQ(notchFrames, mlvDualIsoReducedIsoNotchFrames());
    const SharedDualIsoState after = sharedState(fixture);
    ASSERT_EQ(settled.pattern, after.pattern);
    ASSERT_EQ(settled.autoCorrection, after.autoCorrection);
    ASSERT_EQ(settled.evCorrection, after.evCorrection);
    ASSERT_EQ(settled.blackDelta, after.blackDelta);
    ASSERT_TRUE(reducedPathTaken(fixture, 1, 4, nullptr, nullptr));
    ASSERT_EQ(notchFrames + 1, mlvDualIsoReducedIsoNotchFrames());
}

// HFR-NATIVE-M16-1457-RECON-LUT-KEEP-1: the NO_PUBLISH tail of the scaled llrawproc
// subset restores the worker's runtime levels when its reduced-data estimate differs
// from the shared seed. Its raw2ev/ev2raw LUTs depend only on the black level they
// were built for, so that restore keeps them: the next call on the same worker with an
// unchanged black level rebuilds nothing (on 381d2133 it rebuilt both tables, ~16 ms on
// the M16-1457 recon worker), keeps the same tables, and produces the same bytes as a
// worker forced to rebuild (the pre-card behaviour). A changed black level still
// rebuilds. The shared seed below (auto -2, ev 1, black delta -1) makes the subset
// estimate, so the restore really runs; the publish arm proves the estimate differs.
namespace {

const size_t kLutKeepEvResolution = 65536u;  // EV_RESOLUTION (pixelproc.c)

struct LutKeepCall
{
    int rc = 0;
    int lutRebuilds = -1;
    std::vector<uint16_t> out;
};

void seedUnsettledExposureMatch(MlvPipelineFixture & fixture, std::vector<uint16_t> & raw)
{
    llrpEnsureDualIsoPatternSeeded(fixture.video(), raw.data(), fixture.width(), fixture.height());
    fixture.video()->llrawproc->diso_auto_correction = -2;
    fixture.video()->llrawproc->diso_ev_correction = 1;
    fixture.video()->llrawproc->diso_black_delta = -1;
}

LutKeepCall scaledSubsetCall(MlvPipelineFixture & fixture, const std::vector<uint16_t> & raw,
                             llrawprocWorkerState_t * worker, int flags)
{
    LutKeepCall call;
    const int fullW = fixture.width();
    const int sourceH = (fixture.height() / 16) * 16;
    call.out.assign(static_cast<size_t>(fullW / 4) * static_cast<size_t>(sourceH / 4), 0);
    int w = 0, h = 0;
    if (pl_downsample_bayer_to_bayer_4x(raw.data(), fullW, sourceH, call.out.data(), &w, &h, 1) != 0)
        return call;
    call.rc = applyLLRawProcObjectWorker_with_dims(fixture.video(), call.out.data(),
                                                   call.out.size() * sizeof(uint16_t), w, h, worker, flags);
    llrpResidualSubstageTiming_t residual;
    llrpGetLastResidualSubstageTiming(&residual);
    call.lutRebuilds = residual.lut_rebuilds;
    return call;
}

// raw2ev is EV_RESOLUTION entries; ev2raw points 10 * EV_RESOLUTION into a
// 24 * EV_RESOLUTION allocation (pixelproc.c get_ev2raw).
bool lutsEqual(const llrawprocWorkerState_t & a, const llrawprocWorkerState_t & b)
{
    if (!a.raw2ev || !a.ev2raw || !b.raw2ev || !b.ev2raw) return false;
    const ptrdiff_t ev2rawBase = 10 * static_cast<ptrdiff_t>(kLutKeepEvResolution);
    return std::memcmp(a.raw2ev, b.raw2ev, kLutKeepEvResolution * sizeof(int)) == 0
        && std::memcmp(a.ev2raw - ev2rawBase, b.ev2raw - ev2rawBase,
                       24u * kLutKeepEvResolution * sizeof(int)) == 0;
}

} // namespace

TEST(CpuDualIsoPreviewScale, NoPublishRestoreKeepsValidLuts)
{
    KillSwitchGuard guard;
    const int noPublish = LLRP_WITH_DIMS_FULLRES_FIXES_APPLIED | LLRP_WITH_DIMS_NO_PUBLISH;

    // Publish arm: the same call without NO_PUBLISH publishes a different estimate,
    // so with NO_PUBLISH the runtime state differs from the seed and is restored.
    {
        MlvPipelineFixture fixture;
        ASSERT_TRUE(openHqFixture(fixture, false));
        std::vector<uint16_t> raw = decodeRaw(fixture, 0);
        ASSERT_FALSE(raw.empty());
        seedUnsettledExposureMatch(fixture, raw);
        WorkerState worker;
        ASSERT_EQ(1, scaledSubsetCall(fixture, raw, &worker.state, LLRP_WITH_DIMS_FULLRES_FIXES_APPLIED).rc);
        const SharedDualIsoState s = sharedState(fixture);
        ASSERT_TRUE(s.evCorrection != 1.0 || s.blackDelta != -1);
    }

    MlvPipelineFixture fixture;
    ASSERT_TRUE(openHqFixture(fixture, false));
    std::vector<uint16_t> raw = decodeRaw(fixture, 0);
    ASSERT_FALSE(raw.empty());
    seedUnsettledExposureMatch(fixture, raw);
    const int32_t black = static_cast<int32_t>(fixture.video()->RAWI.raw_info.black_level);

    WorkerState kept;
    const LutKeepCall first = scaledSubsetCall(fixture, raw, &kept.state, noPublish);
    ASSERT_EQ(1, first.rc);
    ASSERT_EQ(1, first.lutRebuilds);                 // a fresh worker builds its tables once
    ASSERT_EQ(1.0, kept.state.diso_ev_correction);   // restored to the seed
    ASSERT_EQ(-1, kept.state.diso_black_delta);
    ASSERT_EQ(black, kept.state.prev_black_level);   // 381d2133: -1 (tables discarded)
    const int * const raw2ev = kept.state.raw2ev;
    const int * const ev2raw = kept.state.ev2raw;

    // The pre-card behaviour, emulated: the restore discarded the tables.
    WorkerState rebuilt;
    ASSERT_EQ(1, scaledSubsetCall(fixture, raw, &rebuilt.state, noPublish).rc);
    rebuilt.state.prev_black_level = -1;

    const LutKeepCall second = scaledSubsetCall(fixture, raw, &kept.state, noPublish);
    ASSERT_EQ(1, second.rc);
    ASSERT_EQ(0, second.lutRebuilds);                // 381d2133: 1
    ASSERT_TRUE(kept.state.raw2ev == raw2ev);
    ASSERT_TRUE(kept.state.ev2raw == ev2raw);

    const LutKeepCall secondRebuilt = scaledSubsetCall(fixture, raw, &rebuilt.state, noPublish);
    ASSERT_EQ(1, secondRebuilt.rc);
    ASSERT_EQ(1, secondRebuilt.lutRebuilds);
    ASSERT_TRUE(lutsEqual(kept.state, rebuilt.state)); // kept tables == freshly built ones
    ASSERT_TRUE(second.out == secondRebuilt.out);       // byte-identical output
    ASSERT_TRUE(second.out == first.out);
}

TEST(CpuDualIsoPreviewScale, NoPublishRestoreStillRebuildsLutsOnBlackLevelChange)
{
    KillSwitchGuard guard;
    const int noPublish = LLRP_WITH_DIMS_FULLRES_FIXES_APPLIED | LLRP_WITH_DIMS_NO_PUBLISH;
    MlvPipelineFixture fixture;
    ASSERT_TRUE(openHqFixture(fixture, false));
    std::vector<uint16_t> raw = decodeRaw(fixture, 0);
    ASSERT_FALSE(raw.empty());
    seedUnsettledExposureMatch(fixture, raw);
    const int black = fixture.video()->RAWI.raw_info.black_level;

    WorkerState worker;
    ASSERT_EQ(1, scaledSubsetCall(fixture, raw, &worker.state, noPublish).rc);
    ASSERT_EQ(black, worker.state.prev_black_level);
    const LutKeepCall same = scaledSubsetCall(fixture, raw, &worker.state, noPublish);
    ASSERT_EQ(0, same.lutRebuilds);

    const int changedBlack = black + 16;
    fixture.video()->RAWI.raw_info.black_level = changedBlack;
    const LutKeepCall changed = scaledSubsetCall(fixture, raw, &worker.state, noPublish);
    WorkerState fresh;
    const LutKeepCall freshCall = scaledSubsetCall(fixture, raw, &fresh.state, noPublish);
    fixture.video()->RAWI.raw_info.black_level = black;
    ASSERT_TRUE(changed.lutRebuilds >= 1);
    ASSERT_EQ(freshCall.lutRebuilds, changed.lutRebuilds);
    ASSERT_EQ(freshCall.rc, changed.rc);
    ASSERT_EQ(fresh.state.prev_black_level, worker.state.prev_black_level);
    ASSERT_TRUE(worker.state.prev_black_level == changedBlack || worker.state.prev_black_level == -1);
    if (worker.state.prev_black_level == changedBlack)
    {
        ASSERT_TRUE(lutsEqual(worker.state, fresh.state));
    }
    ASSERT_TRUE(changed.out == freshCall.out);
}

// Parity on the real routes: s1 (full-res worker recon) and s2/s4
// (mlvDualIsoPreviewScaleReconRun), frames 0,1,0,1 on one persistent worker, against
// the same sequence with the tables discarded before every call (381d2133's restore).
// Byte-identical, no tolerance.
TEST(CpuDualIsoPreviewScale, LutKeepIsByteIdenticalAtScale1And2And4)
{
    KillSwitchGuard guard;
    MlvPipelineFixture fixture;
    ASSERT_TRUE(openHqFixture(fixture, false));
    ASSERT_FALSE(fixture.renderFrame8(0).empty());
    const uint64_t frames[] = { 0u, 1u, 0u, 1u };

    {
        WorkerState kept;
        WorkerState rebuilt;
        for (const uint64_t frame : frames)
        {
            std::vector<uint16_t> a = decodeRaw(fixture, frame);
            std::vector<uint16_t> b = a;
            ASSERT_FALSE(a.empty());
            applyLLRawProcObjectWorker(fixture.video(), a.data(), a.size() * sizeof(uint16_t), &kept.state, 0);
            rebuilt.state.prev_black_level = -1;
            applyLLRawProcObjectWorker(fixture.video(), b.data(), b.size() * sizeof(uint16_t), &rebuilt.state, 0);
            ASSERT_TRUE(a == b);
        }
    }

    for (const int scale : { 2, 4 })
    {
        mlvDualIsoPreviewScaleRecon_t plan;
        ASSERT_TRUE(mlvDualIsoPreviewScaleReconPlan(fixture.video(), scale, &plan) && plan.scale == scale);
        WorkerState kept;
        WorkerState rebuilt;
        int keptRebuildsAfterFirst = 0;
        bool firstCall = true;
        for (const uint64_t frame : frames)
        {
            std::vector<uint16_t> raw = decodeRaw(fixture, frame);
            ASSERT_FALSE(raw.empty());
            std::vector<uint16_t> raw2 = raw;
            const size_t n = static_cast<size_t>(plan.reducedWidth) * static_cast<size_t>(plan.reducedHeight);
            std::vector<uint16_t> a(n), b(n);
            ASSERT_EQ(1, mlvDualIsoPreviewScaleReconRun(fixture.video(), &plan, raw.data(), a.data(),
                                                        &kept.state, 1, nullptr, nullptr));
            llrpResidualSubstageTiming_t residual;
            llrpGetLastResidualSubstageTiming(&residual);
            if (!firstCall) keptRebuildsAfterFirst += residual.lut_rebuilds;
            firstCall = false;
            rebuilt.state.prev_black_level = -1;
            ASSERT_EQ(1, mlvDualIsoPreviewScaleReconRun(fixture.video(), &plan, raw2.data(), b.data(),
                                                        &rebuilt.state, 1, nullptr, nullptr));
            ASSERT_TRUE(a == b);
        }
        std::printf("[cpu-dualiso-preview-scale] lut-keep x%d: rebuilds after the first call %d\n",
                    scale, keptRebuildsAfterFirst);
        ASSERT_EQ(0, keptRebuildsAfterFirst);
    }
}

namespace {

// The route facts RenderFrameThread hands the playback info label for a CPU 8-bit frame the engine just returned
// (MainWindow::presentedPlaybackRouteCode reads them from that frame's telemetry): the active scale, the direct-8 flag and
// the thread-local route tag, all read from the engine. A CPU 8-bit frame never has a GPU debayer or a GPU recon, and its
// processed stage is measured on a cache hit as on a render (the r13 replay case).
playback_info_label::PresentedRouteFacts engineRouteFactsOfLastFrame8(MlvPipelineFixture & fixture)
{
    playback_info_label::PresentedRouteFacts r;
    r.contextValid = true;
    r.activeScale = fixture.video()->playback_scale_factor_active;
    r.gpuDebayer = false;
    r.processedStageMeasured = true;
    r.direct8 = getMlvLastProcessed8DirectPathActive() != 0;
    r.gpuRecon = false;
    r.routeTag = mlv_phase4bv2_last_path_taken();
    return r;
}

QString labelDebayerOf(const playback_info_label::PresentedRouteFacts & route)
{
    playback_info_label::Facts f;
    f.processingBadge = QStringLiteral("CPU");
    f.debayer = QStringLiteral("AMaZE");
    f.requestedScale = 1;
    f.presentedScale = 1;
    f.presentedValid = true;
    f.presentedFrameScale = route.activeScale;
    f.dualIsoClip = true;
    f.dualIsoOn = true;
    f.presentedRoute = playback_info_label::presentedRouteOfFrame(route);
    return playback_info_label::debayerField(f);
}

} // namespace

// LOOK-LABEL-ENGINE-REPLAY-REGRESSION-1 (sol hardening on #834, B1 class; the engine half of
// tests/console/test_playback_info_label.cpp R13B1CachedDirect8FrameReplaysRouteZeroNotAnOlderProxy, which runs the label on
// hand-built replayed facts and pins the engine resets only as source text). This drives the engine as the render thread does:
// HQ Dual-ISO clip at Full scale, Preview Resolution Auto, so the x1 proxy renders an older frame and leaves its proxy route
// tag (6/7/9/10) on this thread. Preview Resolution Full: direct-8 renders frame N at full resolution (cache miss, the tag is
// stored with the frame). The same-frame redraw (a fullscreen toggle) is a processed-8 cache hit: the direct-8 flag is clear,
// so the label trusts the replayed tag. The replayed tag and the label facts must equal the first render's (route 0, the
// selected AMaZE), never the older proxy (the pre-r13 engine stored and replayed it: "AMaZE->Bilinear (Half proxy)" over a
// full-resolution AMaZE frame). Scale 1 only: B1 (every scale > 1 route writes its own tag) is not on master.
TEST(CpuDualIsoPreviewScale, SameFrameScaleOneCacheReplayKeepsTheFirstRendersRouteNotAnOlderProxy)
{
    KillSwitchGuard guard;
    ScopedPlaybackPathTestState playbackPathState(ScopedPlaybackPathTestState::Processed8PrefetchPolicy::Disabled);
    mlvSetPlaybackProxyLevel(-1);

    MlvPipelineFixture fixture;
    QString error;
    ASSERT_TRUE(fixture.openTinyDualIso(&error));
    ASSERT_TRUE(fixture.loadReceipt(QStringLiteral("tests/fixtures/receipts/tiny_dual_iso_hq.marxml"), &error));
    fixture.receipt().setFocusPixels(0);
    ASSERT_TRUE(fixture.applyReceipt(&error));
    ASSERT_TRUE(llrpHQDualIso(fixture.video()) != 0);
    // the x1 proxy core's own eligibility (mlv_x1_reduced_proxy_would_engage): the fixture must reach it, never skip
    ASSERT_EQ(0, fixture.width() % 4);
    ASSERT_TRUE((fixture.height() / 16) * 16 >= 16);

    // (1) Preview Resolution Auto: the playback dispatch refuses direct-8 at x1 and the proxy renders an older frame
    ASSERT_EQ(0, mlvPreviewPlaybackCpuRoute(fixture.video(), 1, 0, nullptr));
    const std::vector<uint8_t> older = fixture.renderFrame8Scaled(1, 1, 1);
    ASSERT_FALSE(older.empty());
    ASSERT_EQ(1, fixture.video()->playback_scale_factor_active);
    const int olderProxy = mlv_phase4bv2_last_path_taken();
    std::printf("[cpu-dualiso-preview-scale] replay: older x1 proxy route tag %d\n", olderProxy);
    ASSERT_TRUE(playback_info_label::proxyRouteHalvings(olderProxy) > 0);
    ASSERT_TRUE(labelDebayerOf(engineRouteFactsOfLastFrame8(fixture)).contains(QStringLiteral("proxy")));

    // (2) Preview Resolution Full: frame N renders through direct-8 at full resolution (miss; the tag is stored with it)
    mlvSetPlaybackProxyLevel(0);
    ASSERT_EQ(1, mlvPreviewPlaybackCpuRoute(fixture.video(), 1, 0, nullptr));
    const std::vector<uint8_t> first = fixture.renderFrame8Scaled(0, 1, 1);
    ASSERT_FALSE(first.empty());
    ASSERT_EQ(0, getMlvLastProcessed8CacheHit());
    ASSERT_EQ(1, getMlvLastProcessed8DirectPathActive());
    ASSERT_EQ(1, fixture.video()->playback_scale_factor_active);
    const int firstTag = mlv_phase4bv2_last_path_taken();
    const playback_info_label::PresentedRouteFacts firstFacts = engineRouteFactsOfLastFrame8(fixture);
    const QString firstDebayer = labelDebayerOf(firstFacts);
    ASSERT_EQ(0, firstTag);
    ASSERT_EQ(0, playback_info_label::presentedRouteOfFrame(firstFacts));
    ASSERT_EQ(std::string("AMaZE"), firstDebayer.toStdString());

    // (3) the same-frame redraw: a processed-8 cache hit at scale 1 replays the stored tag, and the direct-8 flag is clear
    const std::vector<uint8_t> replay = fixture.renderFrame8Scaled(0, 1, 1);
    ASSERT_TRUE(first == replay);
    ASSERT_EQ(1, getMlvLastProcessed8CacheHit());
    ASSERT_EQ(1, getMlvLastProcessed8CacheHitScaleFactor());
    ASSERT_EQ(0, getMlvLastProcessed8DirectPathActive());
    ASSERT_EQ(1, fixture.video()->playback_scale_factor_active);
    const int replayTag = mlv_phase4bv2_last_path_taken();
    const playback_info_label::PresentedRouteFacts replayFacts = engineRouteFactsOfLastFrame8(fixture);
    std::printf("[cpu-dualiso-preview-scale] replay: first render tag %d, replayed tag %d\n", firstTag, replayTag);
    ASSERT_EQ(firstTag, replayTag);
    ASSERT_NE(olderProxy, replayTag);
    ASSERT_EQ(firstFacts.activeScale, replayFacts.activeScale);
    ASSERT_EQ(firstFacts.routeTag, replayFacts.routeTag);
    ASSERT_EQ(playback_info_label::presentedRouteOfFrame(firstFacts),
              playback_info_label::presentedRouteOfFrame(replayFacts));
    ASSERT_EQ(firstDebayer.toStdString(), labelDebayerOf(replayFacts).toStdString());
    ASSERT_FALSE(labelDebayerOf(replayFacts).contains(QStringLiteral("proxy")));
}

TEST(CpuDualIsoPreviewScale, Scale8CropsNonMultipleOf32Height)
{
    KillSwitchGuard guard;
    MlvPipelineFixture fixture;
    ASSERT_TRUE(openHqFixture(fixture, true));
    ASSERT_EQ(0, fixture.width() % 16);
    ASSERT_TRUE(fixture.height() >= 64);

    const uint16_t origYRes = fixture.video()->RAWI.yRes;
    const uint16_t testHeight = (origYRes % 32 == 0) ? static_cast<uint16_t>(origYRes - 4) : origYRes;
    fixture.video()->RAWI.yRes = testHeight;

    mlvDualIsoPreviewScaleRecon_t plan;
    const int planned = mlvDualIsoPreviewScaleReconPlan(fixture.video(), 8, &plan);
    fixture.video()->RAWI.yRes = origYRes;

    ASSERT_EQ(1, planned);
    ASSERT_EQ(8, plan.scale);
    ASSERT_EQ(static_cast<int>((testHeight / 32) * 32), plan.sourceHeight);
    ASSERT_EQ(fixture.width() / 8, plan.reducedWidth);
    ASSERT_EQ(plan.sourceHeight / 8, plan.reducedHeight);
}

namespace {

// CPU-SCALE8-CONSUMER-SCOPE-1 G1: the two consumers of the recon worker's CPU reduced recon.
enum class ReducedReconConsumer { Processed8, AdmittedDebayered16 };

struct ReducedConsumerOutcome
{
    int planScale = 0;      // the scale the worker asked the plan for
    bool planned = false;   // the plan admitted it
    int plannedScale = 0;   // plan.scale
    bool accepted = false;  // the consumer rendered from the reduced recon (renderedFromReducedRecon)
};

// What RenderFrameThread does for one frame of `consumer` at playback scale `playbackScale`: the
// worker plans at cpuReducedReconPlanScale (reconFrameForWorker), runs the recon, and the consumer
// either renders from it or declines. forcePlanScale > 0 overrides the plan scale (mutation rows).
ReducedConsumerOutcome driveReducedConsumer(MlvPipelineFixture & fixture, uint64_t frame, int playbackScale,
                                            ReducedReconConsumer consumer, int forcePlanScale = 0)
{
    ReducedConsumerOutcome outcome;
    const bool admittedDebayered16 = consumer == ReducedReconConsumer::AdmittedDebayered16;
    outcome.planScale = forcePlanScale > 0 ? forcePlanScale
                                           : cpuReducedReconPlanScale(admittedDebayered16, playbackScale);
    mlvDualIsoPreviewScaleRecon_t plan;
    if (!mlvDualIsoPreviewScaleReconPlan(fixture.video(), outcome.planScale, &plan))
    {
        std::printf("[cpu-scale8-consumer] x%d plan x%d refused: %s\n", playbackScale, outcome.planScale, plan.reason);
        return outcome;
    }
    outcome.planned = true;
    outcome.plannedScale = plan.scale;
    std::vector<uint16_t> raw = decodeRaw(fixture, frame);
    if (raw.empty()) return outcome;
    std::vector<uint16_t> reduced(static_cast<size_t>(plan.reducedWidth) * static_cast<size_t>(plan.reducedHeight));
    WorkerState worker;
    if (mlvDualIsoPreviewScaleReconRun(fixture.video(), &plan, raw.data(), reduced.data(),
                                       &worker.state, 1, nullptr, nullptr) != 1)
    {
        std::printf("[cpu-scale8-consumer] x%d run at x%d declined\n", playbackScale, plan.scale);
        return outcome;
    }
    if (!admittedDebayered16)
    {
        std::vector<uint8_t> out(outputBytes(fixture, playbackScale));
        PreviewEnvelope envelope(playbackScale);
        outcome.accepted = getMlvProcessedFrame8ScaledFromReducedReconnedRaw16(
                               fixture.video(), frame, reduced.data(), plan.reducedWidth, plan.reducedHeight,
                               plan.scale, out.data(), 1, playbackScale) == 1;
    }
    else
    {
        // The render's reuse gate (reuse.honourScaleAdmitted) and then the reduced debayer.
        const bool gate = plan.scale == debayered16HonourScaleReducedReconScale(playbackScale);
        std::vector<uint16_t> out(static_cast<size_t>(fixture.width()) * static_cast<size_t>(fixture.height()) * 3u);
        int outWidth = 0;
        int outHeight = 0;
        outcome.accepted = gate
            && getMlvRawFrameDebayeredFromReducedReconnedRaw16(
                   fixture.video(), frame, reduced.data(), plan.reducedWidth, plan.reducedHeight, plan.scale,
                   out.data(), llrpHQDualIso(fixture.video()) ? 1 : 0, &outWidth, &outHeight) == 1;
    }
    std::printf("[cpu-scale8-consumer] x%d %s plan=x%d accepted=%d\n", playbackScale,
                admittedDebayered16 ? "debayered16" : "processed8", plan.scale, outcome.accepted ? 1 : 0);
    return outcome;
}

} // namespace

// CPU-SCALE8-CONSUMER-SCOPE-1 G1 (a): a processed8 request at x8 plans the reduced recon at x8 (the only
// scale getMlvProcessedFrame8ScaledFromReducedReconnedRaw16 accepts at x8) and renders from it. On
// 5624fe5f the worker mapped every x8 plan to x4 and processed8 threw the recon away.
TEST(CpuDualIsoPreviewScale, Scale8Processed8PlansAtScale8AndRendersFromTheReducedRecon)
{
    KillSwitchGuard guard;
    MlvPipelineFixture fixture;
    ASSERT_TRUE(openHqFixture(fixture, true));
    ASSERT_TRUE(llrpHQDualIso(fixture.video()) != 0);
    ASSERT_FALSE(fixture.renderFrame8(0).empty());

    ASSERT_EQ(8, cpuReducedReconPlanScale(false, 8));
    const ReducedConsumerOutcome outcome = driveReducedConsumer(fixture, 1, 8, ReducedReconConsumer::Processed8);
    ASSERT_EQ(8, outcome.planScale);
    ASSERT_TRUE(outcome.planned);
    ASSERT_EQ(8, outcome.plannedScale);
    ASSERT_TRUE(outcome.accepted);
}

// CPU-SCALE8-CONSUMER-SCOPE-1 G1 (b), adversarial pairing: drive every reduced playback scale through BOTH
// consumers and require the planned recon scale to be the scale that consumer accepts, and the consumer to
// render from it. The mutation rows feed each consumer the other consumer's x8 plan and require a decline,
// so a plan scale shared across consumers (the 5624fe5f defect) cannot pass.
TEST(CpuDualIsoPreviewScale, EveryReducedScalePlansTheReconScaleEachConsumerAccepts)
{
    KillSwitchGuard guard;
    MlvPipelineFixture fixture;
    ASSERT_TRUE(openHqFixture(fixture, true));
    ASSERT_TRUE(llrpHQDualIso(fixture.video()) != 0);
    ASSERT_FALSE(fixture.renderFrame8(0).empty());

    for (const int scale : { 2, 4, 8 })
    {
        const ReducedConsumerOutcome processed8 =
            driveReducedConsumer(fixture, 1, scale, ReducedReconConsumer::Processed8);
        ASSERT_EQ(scale, processed8.planScale);
        ASSERT_TRUE(processed8.planned);
        ASSERT_EQ(scale, processed8.plannedScale);
        ASSERT_TRUE(processed8.accepted);

        const ReducedConsumerOutcome debayered16 =
            driveReducedConsumer(fixture, 1, scale, ReducedReconConsumer::AdmittedDebayered16);
        ASSERT_EQ(debayered16HonourScaleReducedReconScale(scale), debayered16.planScale);
        ASSERT_TRUE(debayered16.planned);
        ASSERT_EQ(debayered16HonourScaleReducedReconScale(scale), debayered16.plannedScale);
        ASSERT_TRUE(debayered16.accepted);
    }
    // x8 only: the two consumers need different recon scales.
    ASSERT_EQ(4, cpuReducedReconPlanScale(true, 8));
    ASSERT_EQ(8, cpuReducedReconPlanScale(false, 8));
    const ReducedConsumerOutcome processed8OnX4 =
        driveReducedConsumer(fixture, 1, 8, ReducedReconConsumer::Processed8, 4);
    ASSERT_TRUE(processed8OnX4.planned);
    ASSERT_FALSE(processed8OnX4.accepted);
    const ReducedConsumerOutcome debayered16OnX8 =
        driveReducedConsumer(fixture, 1, 8, ReducedReconConsumer::AdmittedDebayered16, 8);
    ASSERT_TRUE(debayered16OnX8.planned);
    ASSERT_FALSE(debayered16OnX8.accepted);
    // Scale 1 plans nothing for either consumer.
    ASSERT_EQ(1, cpuReducedReconPlanScale(false, 1));
    ASSERT_EQ(1, cpuReducedReconPlanScale(true, 1));
}
