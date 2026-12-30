/*!
 * \file test_dual_iso_applied_stage_log.cpp
 * \brief EXPORT-RENDER-DUALISO-APPLIED-SIGNAL-1.
 *        (1) DualIsoAppliedOutcome: llrpGetLastDualIsoOutcome() (llrawproc.h) after a run through each entry, on the tiny
 *        dual-ISO fixture (CPU path). These live here, not in test_dual_iso_pipeline.cpp, because that file is a pinned
 *        generator source of tests/fixtures/golden/pipeline_hashes.provenance.json and these tests add no golden.
 *        (2) DualIsoAppliedStageLog: the rendered export's stage-timing log carries, right after every
 *        llrawproc_dual_iso record, one 0.000 marker record naming whether that llrawproc run applied dual-ISO
 *        (src/mlv/video_mlv.c mlv_note_llrawproc_stage_group, src/debug/StageTiming.h MLV_STAGE_LLRAWPROC_DUAL_ISO_*).
 *        A child renders one processed16 frame of the tiny dual-ISO fixture; mlv_stage_timing_enabled() caches the
 *        flag for the life of the process, so each setting runs in a re-exec of this binary (the pattern of
 *        test_batch_render_stage_timing.cpp) with its own environment.
 */

// The seams of StageTiming.h, so they are defined before any include. NULL except in the children that force a schedule. A
// hook runs once, on the first thread that gets to its seam, and the other thread does all its work inside it: the order is
// fixed, and nothing waits on time.
static void (*g_beforeStageTimingOpenHook)() = nullptr;
static void (*g_beforeStageTimingSettleHook)() = nullptr;
static void runStageTimingHookOnce(void (*&hook)())
{
    if (!hook) return;
    void (* const run)() = hook;
    hook = nullptr;
    run();
}
#define MLV_STAGE_TIMING_BEFORE_OPEN_FOR_TEST() runStageTimingHookOnce(g_beforeStageTimingOpenHook)
#define MLV_STAGE_TIMING_BEFORE_SETTLE_FOR_TEST() runStageTimingHookOnce(g_beforeStageTimingSettleHook)

#include "../common/minitest.h"

#include "mlv_pipeline_fixture.h"

#include "live_display_meter.h"

#include "../../src/batch/ReceiptApplier.h"
#include "../../src/batch/ReceiptSafety.h"
#include "../../src/debug/StageTiming.h"
#include "../../src/mlv/llrawproc/llrawproc.h"

#include <QByteArray>
#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QProcess>
#include <QProcessEnvironment>
#include <QRegularExpression>
#include <QString>
#include <QStringList>
#include <QTemporaryDir>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <initializer_list>
#include <iostream>
#include <mutex>
#include <thread>
#include <vector>

// (1) llrpGetLastDualIsoOutcome() through both run entries (full-res applyLLRawProcObject and the scaled
// applyLLRawProcObject_with_dims). CPU path: the GPU export / playback opt-ins stay at their defaults (off), and the
// coordinate raw fixes are off so the scaled entry admits the run and a not-applied run restores the decode exactly.
static void open_dual_iso_outcome_fixture(MlvPipelineFixture & fixture)
{
    QString error_message;
    ASSERT_TRUE(fixture.openTinyDualIso(&error_message));
    ASSERT_TRUE(fixture.loadReceipt(QStringLiteral("tests/fixtures/receipts/tiny_dual_iso_hq.marxml"), &error_message));
    fixture.receipt().setFocusPixels(0);
    fixture.receipt().setBadPixels(0);
    fixture.receipt().setVerticalStripes(0);
    fixture.receipt().setPatternNoise(0);
    ASSERT_TRUE(fixture.applyReceipt(&error_message));
    ASSERT_EQ(1, llrpGetDualIsoMode(fixture.video()));
    ASSERT_TRUE(llrpGetDualIsoValidity(fixture.video()) != 0);
    ASSERT_EQ(0, llrpGetDualIsoInterpolationMethod(fixture.video()));
}

static std::vector<uint16_t> decode_dual_iso_outcome_frame(MlvPipelineFixture & fixture)
{
    std::vector<uint16_t> raw(static_cast<std::size_t>(fixture.width()) * static_cast<std::size_t>(fixture.height()));
    ASSERT_EQ(0, getMlvRawFrameUint16(fixture.video(), 0, raw.data()));
    return raw;
}

// One llrawproc run on a copy of `source` through the chosen entry, from a cleared (UNKNOWN) last-run record. Returns
// the outcome; `out` holds the run's output and `with_dims_rc` the scaled entry's return code.
static int run_dual_iso_outcome(MlvPipelineFixture & fixture,
                                bool with_dims,
                                const std::vector<uint16_t> & source,
                                std::vector<uint16_t> & out,
                                int * with_dims_rc = nullptr)
{
    out = source;
    llrpResetLastRunTimingForCurrentThread();
    ASSERT_EQ(static_cast<int>(LLRP_DUAL_ISO_OUTCOME_UNKNOWN), llrpGetLastDualIsoOutcome());
    if (with_dims)
    {
        const int rc = applyLLRawProcObject_with_dims(fixture.video(),
                                                      out.data(),
                                                      out.size() * sizeof(out[0]),
                                                      fixture.width(),
                                                      fixture.height());
        if (with_dims_rc) *with_dims_rc = rc;
    }
    else
    {
        applyLLRawProcObject(fixture.video(), out.data(), out.size() * sizeof(out[0]));
    }
    return llrpGetLastDualIsoOutcome();
}

TEST(DualIsoAppliedOutcome, ReconstructionThatRunsReportsApplied)
{
    for (const bool with_dims : { false, true })
    {
        for (const int interpolation : { 0, 1 })
        {
            MlvPipelineFixture fixture;
            open_dual_iso_outcome_fixture(fixture);
            llrpSetDualIsoInterpolationMethod(fixture.video(), interpolation);
            const std::vector<uint16_t> source = decode_dual_iso_outcome_frame(fixture);
            std::vector<uint16_t> out;
            int rc = -1;
            const int outcome = run_dual_iso_outcome(fixture, with_dims, source, out, &rc);
            if (outcome != LLRP_DUAL_ISO_OUTCOME_APPLIED)
            {
                std::fprintf(stderr, "with_dims=%d interpolation=%d outcome=%d\n", with_dims ? 1 : 0, interpolation, outcome);
            }
            ASSERT_EQ(static_cast<int>(LLRP_DUAL_ISO_OUTCOME_APPLIED), outcome);
            if (with_dims) ASSERT_EQ(1, rc);
            ASSERT_FALSE(out == source);   // the reconstruction rewrote the decode
            // The outcome and the rewritten decode are the run proof; the time is only well formed.
            ASSERT_TRUE(llrpGetLastDualIsoMilliseconds() >= 0.0);
        }
    }
}

TEST(DualIsoAppliedOutcome, AttemptedReconstructionThatFailsReportsNotAppliedAndRestoresTheDecode)
{
    for (const bool with_dims : { false, true })
    {
        MlvPipelineFixture fixture;
        open_dual_iso_outcome_fixture(fixture);
        // diso_get_full20bit accepts interpolation 0 (AMaZE) and 1 (mean23) only: 2 fails the attempted recon.
        llrpSetDualIsoInterpolationMethod(fixture.video(), 2);
        const std::vector<uint16_t> source = decode_dual_iso_outcome_frame(fixture);
        std::vector<uint16_t> out;
        int rc = -1;
        ASSERT_EQ(static_cast<int>(LLRP_DUAL_ISO_OUTCOME_NOT_APPLIED),
                  run_dual_iso_outcome(fixture, with_dims, source, out, &rc));
        if (with_dims) ASSERT_EQ(0, rc);
        ASSERT_TRUE(out == source);   // restored to the pre-run decode
        ASSERT_TRUE(llrpGetLastDualIsoMilliseconds() >= 0.0);
    }
}

TEST(DualIsoAppliedOutcome, RunWithoutDualIsoReportsNotAttempted)
{
    for (const bool with_dims : { false, true })
    {
        MlvPipelineFixture fixture;
        open_dual_iso_outcome_fixture(fixture);
        const std::vector<uint16_t> source = decode_dual_iso_outcome_frame(fixture);
        std::vector<uint16_t> out;
        llrpSetDualIsoMode(fixture.video(), 0);
        ASSERT_EQ(static_cast<int>(LLRP_DUAL_ISO_OUTCOME_NOT_ATTEMPTED),
                  run_dual_iso_outcome(fixture, with_dims, source, out));
        ASSERT_EQ(0.0, llrpGetLastDualIsoMilliseconds());

        // Raw corrections off: the run returns before its dual-ISO block, still a recorded run.
        llrpSetDualIsoMode(fixture.video(), 1);
        llrpSetFixRawMode(fixture.video(), 0);
        ASSERT_EQ(static_cast<int>(LLRP_DUAL_ISO_OUTCOME_NOT_ATTEMPTED),
                  run_dual_iso_outcome(fixture, with_dims, source, out));
    }
}

// r3 (adversary 928fad78 A5): a dual_iso mode that names neither reconstruction (a receipt can carry any integer,
// ReceiptApplier.cpp forwards it to llrpSetDualIsoMode) runs no reconstruction, so the run is NOT_ATTEMPTED with a
// zero dual-ISO time and the output of a dual_iso=0 run, never an "attempted" NOT_APPLIED. Both entries.
TEST(DualIsoAppliedOutcome, ModeThatNamesNoReconstructionReportsNotAttempted)
{
    for (const bool with_dims : { false, true })
    {
        for (const int mode : { 3, 4, -1 })
        {
            MlvPipelineFixture fixture;
            open_dual_iso_outcome_fixture(fixture);
            const std::vector<uint16_t> source = decode_dual_iso_outcome_frame(fixture);
            std::vector<uint16_t> off_out;
            llrpSetDualIsoMode(fixture.video(), 0);
            ASSERT_EQ(static_cast<int>(LLRP_DUAL_ISO_OUTCOME_NOT_ATTEMPTED),
                      run_dual_iso_outcome(fixture, with_dims, source, off_out));

            std::vector<uint16_t> out;
            llrpSetDualIsoMode(fixture.video(), mode);
            // (adversary 9a8772dd A3: the value is stored as off, so every reader of dual_iso -- the worker, its pixel repairs, processing -- runs as dual_iso=0)
            ASSERT_EQ(0, llrpGetDualIsoMode(fixture.video()));
            const int outcome = run_dual_iso_outcome(fixture, with_dims, source, out);
            if (outcome != LLRP_DUAL_ISO_OUTCOME_NOT_ATTEMPTED)
            {
                std::fprintf(stderr, "with_dims=%d mode=%d outcome=%d\n", with_dims ? 1 : 0, mode, outcome);
            }
            ASSERT_EQ(static_cast<int>(LLRP_DUAL_ISO_OUTCOME_NOT_ATTEMPTED), outcome);
            ASSERT_EQ(0.0, llrpGetLastDualIsoMilliseconds());
            ASSERT_TRUE(out == off_out);   // nothing dual-ISO ran: the dual_iso=0 output
        }
    }
}

// r11 (key3 opus r10 hardening): the playback runtime setter clamps the mode as llrpSetDualIsoMode does
// (llrawproc.c llrpSetDualIsoPlaybackRuntimeState): 1 and 2 are kept, any other value is stored as 0.
TEST(DualIsoAppliedOutcome, PlaybackRuntimeSetterStoresAModeThatNamesNoReconstructionAsOff)
{
    MlvPipelineFixture fixture;
    open_dual_iso_outcome_fixture(fixture);
    for (const int mode : { 1, 2, 3, 4, -1, 0 })
    {
        llrpSetDualIsoPlaybackRuntimeState(fixture.video(), mode, 0, 0, 0, 0, 0);
        const int expected = (mode == 1 || mode == 2) ? mode : 0;
        if (llrpGetDualIsoMode(fixture.video()) != expected)
        {
            std::fprintf(stderr, "mode=%d stored=%d\n", mode, llrpGetDualIsoMode(fixture.video()));
        }
        ASSERT_EQ(expected, llrpGetDualIsoMode(fixture.video()));
    }
}

TEST(DualIsoAppliedOutcome, PreviewModeReportsWhetherTheRowscaleApplied)
{
    MlvPipelineFixture fixture;
    open_dual_iso_outcome_fixture(fixture);
    llrpSetDualIsoMode(fixture.video(), 2);
    const std::vector<uint16_t> source = decode_dual_iso_outcome_frame(fixture);
    std::vector<uint16_t> out;

    // A flat frame has no interlaced exposures to detect: diso_get_preview returns 0 (with no cached pattern).
    const int black = fixture.video()->RAWI.raw_info.black_level;
    const int white = fixture.video()->RAWI.raw_info.white_level;
    const std::vector<uint16_t> flat(source.size(), static_cast<uint16_t>((black + white) / 2));
    fixture.video()->llrawproc->diso_pattern = 0;
    ASSERT_EQ(static_cast<int>(LLRP_DUAL_ISO_OUTCOME_NOT_APPLIED), run_dual_iso_outcome(fixture, false, flat, out));

    fixture.video()->llrawproc->diso_pattern = 0;
    ASSERT_EQ(static_cast<int>(LLRP_DUAL_ISO_OUTCOME_APPLIED), run_dual_iso_outcome(fixture, false, source, out));

    // The scaled entry runs the HQ reconstruction only (dual_iso == 1): preview mode is not attempted there.
    ASSERT_EQ(static_cast<int>(LLRP_DUAL_ISO_OUTCOME_NOT_ATTEMPTED), run_dual_iso_outcome(fixture, true, source, out));
}

// r4 (adversary 25ae968d A6): constant rows repeating lo, lo, hi, hi pass the interlace detection, but every
// histogram is one bin, so no point passes diso_get_preview's outlier filter: weight 0, a and b NaN. That run
// rowscaled with NaN and returned 1 (APPLIED). No fit is no preview: NOT_APPLIED, and no rowscale is written, so the
// frame stays as it reached the preview. Here no earlier correction changes it (individual corrections off, no dark
// frame), so that is the decode (the LJ92 row below pins the restricted-range case, adversary 47510cb1 A2 the rest).
TEST(DualIsoAppliedOutcome, PreviewWithNoRegressionSampleIsNotApplied)
{
    MlvPipelineFixture fixture;
    open_dual_iso_outcome_fixture(fixture);
    llrpSetDualIsoMode(fixture.video(), 2);
    const int black = fixture.video()->RAWI.raw_info.black_level;
    const int white = fixture.video()->RAWI.raw_info.white_level;
    const uint16_t lo = static_cast<uint16_t>(black + (white - black) / 5);
    const uint16_t hi = static_cast<uint16_t>(black + 2 * (white - black) / 5);
    const int width = fixture.width();
    std::vector<uint16_t> rows(static_cast<std::size_t>(width) * static_cast<std::size_t>(fixture.height()));
    for (std::size_t i = 0; i < rows.size(); ++i)
    {
        const std::size_t y = i / static_cast<std::size_t>(width);
        rows[i] = (y % 4 < 2) ? lo : hi;
    }
    // r5 (hosted CI run 45766702862): the tiny fixture is restricted-range lossless (LJ92, white < 15000), and that path
    // rescales the whole frame's range before the preview, with or without a fit (llrawproc.c scale_restricted_range).
    // These rows are synthetic, not a decode, so this row clears the LJ92 class flag: the run then reaches the preview
    // with the frame untouched, and `out == rows` proves that no rowscale ran.
    fixture.video()->MLVI.videoClass &= static_cast<uint16_t>(~MLV_VIDEO_CLASS_FLAG_LJ92);
    std::vector<uint16_t> out;
    fixture.video()->llrawproc->diso_pattern = 0;
    const int outcome = run_dual_iso_outcome(fixture, false, rows, out);
    if (outcome != LLRP_DUAL_ISO_OUTCOME_NOT_APPLIED)
    {
        std::fprintf(stderr, "outcome=%d lo=%d hi=%d pattern=%d\n", outcome, lo, hi, fixture.video()->llrawproc->diso_pattern);
    }
    ASSERT_EQ(static_cast<int>(LLRP_DUAL_ISO_OUTCOME_NOT_APPLIED), outcome);
    ASSERT_TRUE(out == rows);   // no rowscale ran: the frame is the decode
}

// r11 (sol r10 A2, verbatim repro): the same no-fit preview on a restricted-range lossless frame, LJ92 flag SET. RAWI
// 64x64, pitch 64, 14 bits, black 2048, white 4095, valid mode 2, ISO 100/800, pattern 0, raw fixes on, individual
// corrections off; pixels[y*64+x] = (y%4<2) ? 2457 : 2867. llrawproc.c range-scales the frame (scale_restricted_range:
// span 2047 -> bd 11, no digital-gain bit below ISO 6400, white 2047*8 = 16376, ratio 14328/2047) and resets the
// output levels BEFORE the preview, then the preview refuses (one-bin histograms, no regression sample). The run is
// NOT_APPLIED and no rowscale is written, but the frame is the range-scaled one (4911/7781), not the decode: no
// restore is made on a preview refusal (hub ruling r11: the claim is scoped, no pixel-restore path is added).
TEST(DualIsoAppliedOutcome, RestrictedRangePreviewWithNoRegressionSampleIsNotAppliedAndStaysRangeScaled)
{
    MlvPipelineFixture fixture;
    open_dual_iso_outcome_fixture(fixture);
    llrpSetDualIsoMode(fixture.video(), 2);
    mlvObject_t * video = fixture.video();
    // The tiny fixture (native run r11: 1808x2268, black 2047, white 6000, ISO 100/1600) supplies a valid dual-ISO LJ92
    // object; the repro's geometry, levels and ISOs are set on it, as sol's repro states them (applyLLRawProcObject reads
    // RAWI.xRes/yRes and RAWI.raw_info, and the ISOs from the llrawproc object).
    const int width = 64;
    const int height = 64;
    video->RAWI.xRes = width;
    video->RAWI.yRes = height;
    video->RAWI.raw_info.width = width;
    video->RAWI.raw_info.height = height;
    video->RAWI.raw_info.pitch = width;
    video->RAWI.raw_info.black_level = 2048;
    video->RAWI.raw_info.white_level = 4095;
    video->llrawproc->diso1 = 100;
    video->llrawproc->diso2 = 800;
    if (video->RAWI.raw_info.bits_per_pixel != 14 || llrpGetDualIsoValidity(video) == 0)
    {
        std::fprintf(stderr, "bits=%d validity=%d\n", video->RAWI.raw_info.bits_per_pixel, llrpGetDualIsoValidity(video));
    }
    ASSERT_EQ(14, video->RAWI.raw_info.bits_per_pixel);
    ASSERT_TRUE(llrpGetDualIsoValidity(video) != 0);   // valid mode 2
    ASSERT_EQ(2, llrpGetDualIsoMode(video));
    ASSERT_TRUE((video->MLVI.videoClass & MLV_VIDEO_CLASS_FLAG_LJ92) != 0);   // kept SET: the restricted-range path

    std::vector<uint16_t> rows(static_cast<std::size_t>(width) * static_cast<std::size_t>(height));
    for (std::size_t i = 0; i < rows.size(); ++i)
    {
        const std::size_t y = i / static_cast<std::size_t>(width);
        rows[i] = (y % 4 < 2) ? 2457 : 2867;
    }
    video->llrawproc->diso_pattern = 0;
    llrpResetLastOutputLevelsForCurrentThread();
    std::vector<uint16_t> out;
    const int outcome = run_dual_iso_outcome(fixture, false, rows, out);
    if (outcome != LLRP_DUAL_ISO_OUTCOME_NOT_APPLIED)
    {
        std::fprintf(stderr, "outcome=%d pattern=%d\n", outcome, video->llrawproc->diso_pattern);
    }
    ASSERT_EQ(static_cast<int>(LLRP_DUAL_ISO_OUTCOME_NOT_APPLIED), outcome);

    // Exact oracle in integers: scaled = round((p - 2048) * 14328 / 2047 + 2048), round half up.
    const auto range_scaled = [](int p) { return ((p - 2048) * 2 * 14328 + 2047) / (2 * 2047) + 2048; };
    ASSERT_EQ(4911, range_scaled(2457));
    ASSERT_EQ(7781, range_scaled(2867));
    int mismatches = 0;
    for (std::size_t i = 0; i < out.size(); ++i)
    {
        const std::size_t y = i / static_cast<std::size_t>(width);
        const uint16_t expected = (y % 4 < 2) ? 4911 : 7781;
        if (out[i] != expected && mismatches++ < 4)
        {
            std::fprintf(stderr, "pixel %zu (y=%zu): got %d expected %d\n", i, y, out[i], expected);
        }
    }
    ASSERT_EQ(0, mismatches);   // range-scaled, not the decode and not rowscaled
    ASSERT_FALSE(out == rows);

    // The levels the run left the frame at agree with the range-scaled pixels: black kept, white the scaled 16376.
    int bit_depth = -1;
    int black_level = -1;
    int white_level = -1;
    ASSERT_EQ(1, llrpLastOutputLevelsForCurrentThread(video, &bit_depth, &black_level, &white_level));
    if (bit_depth != 14 || black_level != 2048 || white_level != 16376)
    {
        std::fprintf(stderr, "levels bits=%d black=%d white=%d\n", bit_depth, black_level, white_level);
    }
    ASSERT_EQ(14, bit_depth);
    ASSERT_EQ(2048, black_level);
    ASSERT_EQ(16376, white_level);
}

TEST(DualIsoAppliedOutcome, ResetIsUnknownAndSaveRestoreRoundTripsTheOutcome)
{
    MlvPipelineFixture fixture;
    open_dual_iso_outcome_fixture(fixture);
    const std::vector<uint16_t> source = decode_dual_iso_outcome_frame(fixture);
    std::vector<uint16_t> out;

    ASSERT_EQ(static_cast<int>(LLRP_DUAL_ISO_OUTCOME_APPLIED), run_dual_iso_outcome(fixture, false, source, out));
    llrpSaveLastRunTimingForCurrentThread();
    llrpResetLastRunTimingForCurrentThread();
    ASSERT_EQ(static_cast<int>(LLRP_DUAL_ISO_OUTCOME_UNKNOWN), llrpGetLastDualIsoOutcome());
    llrpRestoreLastRunTimingForCurrentThread();
    ASSERT_EQ(static_cast<int>(LLRP_DUAL_ISO_OUTCOME_APPLIED), llrpGetLastDualIsoOutcome());

    // A later run between the save and the restore does not leak through the restore.
    llrpSetDualIsoInterpolationMethod(fixture.video(), 2);
    ASSERT_EQ(static_cast<int>(LLRP_DUAL_ISO_OUTCOME_NOT_APPLIED), run_dual_iso_outcome(fixture, true, source, out));
    llrpSaveLastRunTimingForCurrentThread();
    llrpSetDualIsoMode(fixture.video(), 0);
    ASSERT_EQ(static_cast<int>(LLRP_DUAL_ISO_OUTCOME_NOT_ATTEMPTED), run_dual_iso_outcome(fixture, false, source, out));
    llrpRestoreLastRunTimingForCurrentThread();
    ASSERT_EQ(static_cast<int>(LLRP_DUAL_ISO_OUTCOME_NOT_APPLIED), llrpGetLastDualIsoOutcome());
}

// BATCH-FORCED-DUAL-ISO-METER-CALIBRATION-1: an isolated analysis render (the Look Assist display meter) of a forced HQ
// clip starts from the calibration the live render uses. A forced clip has equal ISOs, so the match by ISO every other
// clip starts from gives 0 EV and the reconstruction refuses to merge: the meter read an unmerged picture.
struct ForcedHqCalibration
{
    const char * name;
    int ev;      // the receipt's slider value: 1 is automatic, else EV * 200
    int black;   // -1 is automatic
};

static const ForcedHqCalibration kForcedHqCalibrations[] = { { "manual", -800, 0 }, { "automatic", 1, -1 } };

// The fixture above as a forced HQ clip, prepared as the batch runner prepares one. The receipt's own raw levels are
// another clip's; a detected clip is given the clip's levels by the receipt sanitizer, so a forced one gets them here.
static void open_forced_hq_fixture(MlvPipelineFixture & fixture, const ForcedHqCalibration & calibration)
{
    open_dual_iso_outcome_fixture(fixture);
    mlvObject_t * video = fixture.video();
    llrpSetDualIsoValidity(video, 1);
    fixture.receipt().setDualIsoForced(1);
    fixture.receipt().setDualIso(1);
    fixture.receipt().setDualIsoEvCorrection(calibration.ev);
    fixture.receipt().setDualIsoBlackDelta(calibration.black);
    fixture.receipt().setRawBlack(getMlvOriginalBlackLevel(video) * 10);
    fixture.receipt().setRawWhite(getMlvOriginalWhiteLevel(video));
    QString error_message;
    ASSERT_TRUE(fixture.applyReceipt(&error_message));
    ASSERT_TRUE(receiptPrepareForcedHqRender(&fixture.receipt(), video));
    ASSERT_EQ(1, llrpGetDualIsoValidity(video));
    ASSERT_EQ(1, llrpGetDualIsoMode(video));
    ASSERT_EQ(video->llrawproc->diso1, video->llrawproc->diso2);
}

// Frame 0 through llrawproc: the isolated analysis entry or the live one. `outcome` is that run's dual-ISO outcome.
static std::vector<uint16_t> processed_raw_frame(MlvPipelineFixture & fixture, bool isolated, int * outcome)
{
    std::vector<uint16_t> raw(static_cast<std::size_t>(fixture.width()) * static_cast<std::size_t>(fixture.height()));
    int bit_shift = -1;
    llrpResetLastRunTimingForCurrentThread();
    ASSERT_EQ(0, isolated ? getMlvRawFrameProcessedUint16Direct(fixture.video(), 0, raw.data(), &bit_shift)
                          : getMlvRawFrameProcessedUint16(fixture.video(), 0, raw.data(), &bit_shift));
    *outcome = llrpGetLastDualIsoOutcome();
    return raw;
}

static std::size_t differing_pixels(const std::vector<uint16_t> & a, const std::vector<uint16_t> & b)
{
    ASSERT_EQ(a.size(), b.size());
    std::size_t differing = 0;
    for (std::size_t i = 0; i < a.size(); ++i) differing += a[i] != b[i] ? 1 : 0;
    return differing;
}

TEST(DualIsoAppliedOutcome, IsolatedRunOfAForcedHqClipMergesAsTheLiveRunDoes)
{
    // The detected clip sets the standard: its isolated run equals its live run byte for byte.
    {
        MlvPipelineFixture isolated_fixture;
        MlvPipelineFixture live_fixture;
        open_dual_iso_outcome_fixture(isolated_fixture);
        open_dual_iso_outcome_fixture(live_fixture);
        int isolated_outcome = -1;
        int live_outcome = -1;
        const std::vector<uint16_t> isolated = processed_raw_frame(isolated_fixture, true, &isolated_outcome);
        const std::vector<uint16_t> live = processed_raw_frame(live_fixture, false, &live_outcome);
        std::printf("[FORCED-SEED] detected isolated=%d live=%d differing=%zu\n", isolated_outcome, live_outcome,
                    differing_pixels(isolated, live));
        ASSERT_EQ(static_cast<int>(LLRP_DUAL_ISO_OUTCOME_APPLIED), live_outcome);
        ASSERT_EQ(static_cast<int>(LLRP_DUAL_ISO_OUTCOME_APPLIED), isolated_outcome);
        ASSERT_TRUE(isolated == live);
    }
    bool as_live = true;
    for (const ForcedHqCalibration & calibration : kForcedHqCalibrations)
    {
        MlvPipelineFixture isolated_fixture;
        MlvPipelineFixture live_fixture;
        open_forced_hq_fixture(isolated_fixture, calibration);
        open_forced_hq_fixture(live_fixture, calibration);
        // First with no live render before it, then after one (which has published what it measured). The isolated run equals
        // the first live render both times. A second live render starts from the published match, whose black delta is in
        // whole steps, so it is printed beside the first one and not compared.
        std::vector<uint16_t> first_live;
        for (const bool after_live : { false, true })
        {
            int outcome = -1;
            if (after_live)
            {
                processed_raw_frame(isolated_fixture, false, &outcome);
                ASSERT_EQ(static_cast<int>(LLRP_DUAL_ISO_OUTCOME_APPLIED), outcome);
            }
            int isolated_outcome = -1;
            int live_outcome = -1;
            const std::vector<uint16_t> isolated = processed_raw_frame(isolated_fixture, true, &isolated_outcome);
            const std::vector<uint16_t> live = processed_raw_frame(live_fixture, false, &live_outcome);
            if (!after_live) first_live = live;
            const std::size_t differing = differing_pixels(isolated, first_live);
            std::printf("[FORCED-SEED] forced %s after_live=%d isolated=%d live=%d differing=%zu this_live_differs_from_first=%zu "
                        "isolated_differs_from_this_live=%zu\n", calibration.name, after_live ? 1 : 0, isolated_outcome,
                        live_outcome, differing, differing_pixels(live, first_live), differing_pixels(isolated, live));
            ASSERT_EQ(static_cast<int>(LLRP_DUAL_ISO_OUTCOME_APPLIED), live_outcome);
            as_live = as_live && isolated_outcome == LLRP_DUAL_ISO_OUTCOME_APPLIED && differing == 0;
        }
    }
    ASSERT_TRUE(as_live);
}

TEST(DualIsoAppliedOutcome, DisplayMeterOfAForcedHqClipReadsTheMergedPicture)
{
    const int downscale = 8;   // what Look Assist takes for this 1808x2268 clip
    // The meter averages a reduced picture and the live render a debayered one, so their medians may differ a little.
    // The detected clip sets how much.
    double tolerance = -1.0;
    {
        MlvPipelineFixture meter_fixture;
        MlvPipelineFixture live_fixture;
        open_dual_iso_outcome_fixture(meter_fixture);
        open_dual_iso_outcome_fixture(live_fixture);
        lookassist::LookAssistStats meter;
        ASSERT_TRUE(ReceiptApplier::lookAssistDisplayMeter(meter_fixture.video(), 0, downscale, 1, &meter));
        lookassist::LookAssistStats live;
        ASSERT_TRUE(liveDisplayMeter(live_fixture.video(), downscale, true, &live));
        tolerance = std::abs(meter.median - live.median);
        std::printf("[FORCED-METER] detected meter=%.3f live=%.3f\n", meter.median, live.median);
        ASSERT_TRUE(live.median > 0.0);
    }
    bool as_live = true;
    for (const ForcedHqCalibration & calibration : kForcedHqCalibrations)
    {
        MlvPipelineFixture meter_fixture;
        MlvPipelineFixture live_fixture;
        open_forced_hq_fixture(meter_fixture, calibration);
        open_forced_hq_fixture(live_fixture, calibration);
        lookassist::LookAssistStats meter;
        ASSERT_TRUE(ReceiptApplier::lookAssistDisplayMeter(meter_fixture.video(), 0, downscale, 1, &meter));
        lookassist::LookAssistStats live;
        ASSERT_TRUE(liveDisplayMeter(live_fixture.video(), downscale, true, &live));
        std::printf("[FORCED-METER] forced %s meter=%.3f live=%.3f tolerance=%.3f\n", calibration.name, meter.median,
                    live.median, tolerance);
        ASSERT_TRUE(live.median > 0.0);
        as_live = as_live && std::abs(meter.median - live.median) <= tolerance;
    }
    ASSERT_TRUE(as_live);
}

// Only a forced clip in HQ mode starts from the shared calibration. Every other isolated run is the same bytes whatever a
// live render left in the shared fields (the values below merge a detected clip visibly wrong when they are used). In Fast
// mode a positive pattern is the one chosen on the controls, which an isolated run does take (LOOK-ASSIST-DYNAMIC-1), so
// what a render left there is a negative one.
TEST(DualIsoAppliedOutcome, IsolatedRunOfEveryOtherClipIgnoresTheSharedCalibration)
{
    struct Case { const char * name; bool forced; int mode; int pattern; };
    const Case cases[] = { { "detected_hq", false, 1, 3 }, { "detected_fast", false, 2, -3 }, { "detected_off", false, 0, 3 },
                           { "forced_fast", true, 2, -3 }, { "forced_off", true, 0, 3 } };
    bool same = true;
    for (const Case & c : cases)
    {
        std::vector<uint16_t> outputs[2];
        int outcomes[2] = { -1, -1 };
        for (const int odd : { 0, 1 })
        {
            MlvPipelineFixture fixture;
            if (c.forced) open_forced_hq_fixture(fixture, kForcedHqCalibrations[1]);
            else open_dual_iso_outcome_fixture(fixture);
            llrpSetDualIsoMode(fixture.video(), c.mode);
            llrawprocObject_t * shared = fixture.video()->llrawproc;
            shared->diso_auto_correction = -1;
            shared->diso_pattern = odd ? c.pattern : 0;
            shared->diso_ev_correction = odd ? -2.0 : 1.0;
            shared->diso_black_delta = odd ? 40 : -1;
            outputs[odd] = processed_raw_frame(fixture, true, &outcomes[odd]);
            ASSERT_EQ(odd ? c.pattern : 0, shared->diso_pattern);   // an isolated run publishes nothing
            ASSERT_EQ(odd ? 40 : -1, shared->diso_black_delta);
        }
        for (const int odd : { 0, 1 })
        {
            const QByteArray digest = QCryptographicHash::hash(
                QByteArray::fromRawData(reinterpret_cast<const char *>(outputs[odd].data()),
                                        static_cast<int>(outputs[odd].size() * sizeof(uint16_t))),
                QCryptographicHash::Sha256).toHex();
            std::printf("[SEED-UNCHANGED] %s fields=%s outcome=%d sha256=%s\n", c.name, odd ? "odd" : "default",
                        outcomes[odd], digest.constData());
        }
        same = same && outputs[0] == outputs[1] && outcomes[0] == outcomes[1];
    }
    ASSERT_TRUE(same);
}

// r4 (adversary A2): a live run writes the match it found into the shared fields that also hold what a forced HQ clip asks
// for. An isolated run that starts from that match gives another answer than one made before the live run. The clip and its
// frames are made in memory: only the raw processing object is under test.
namespace
{

constexpr int kMemoryWidth = 256;
constexpr int kMemoryHeight = 192;

struct MemoryCalibration
{
    const char * name;
    int autoCorrection;   // -2 matches by histogram, -1 by ISO
    double ev;            // 1 is automatic
    int black;            // -1 is automatic
};

const MemoryCalibration kMemoryAutomatic = { "automatic", -2, 1.0, -1 };
const MemoryCalibration kMemoryRequests[] = { kMemoryAutomatic,
                                              { "automatic_ev", -2, 1.0, 0 },
                                              { "automatic_black", -2, -2.0, -1 },
                                              { "manual", -2, -2.0, 0 } };

struct ForcedHqMemoryClip
{
    mlvObject_t * video = initMlvObject();

    explicit ForcedHqMemoryClip(const MemoryCalibration & request)
    {
        video->RAWI.xRes = kMemoryWidth;
        video->RAWI.yRes = kMemoryHeight;
        video->RAWI.raw_info.width = kMemoryWidth;
        video->RAWI.raw_info.height = kMemoryHeight;
        video->RAWI.raw_info.pitch = kMemoryWidth;
        video->RAWI.raw_info.frame_size = kMemoryWidth * kMemoryHeight * 14 / 8;
        video->RAWI.raw_info.bits_per_pixel = 14;
        video->RAWI.raw_info.black_level = 2048;
        video->RAWI.raw_info.white_level = 15000;
        video->RAWI.raw_info.cfa_pattern = 0x02010100;
        llrawprocObject_t * shared = video->llrawproc;
        shared->fix_raw = 1;
        shared->vertical_stripes = 0;
        shared->focus_pixels = 0;
        shared->bad_pixels = 0;
        shared->pattern_noise = 0;
        shared->chroma_smooth = 0;
        shared->dark_frame = 0;
        shared->diso_validity = 1;   // forced, so both ISOs are the same
        shared->dual_iso = 1;
        shared->diso1 = 100;
        shared->diso2 = 100;
        shared->diso_averaging = 1;
        shared->diso_alias_map = 0;
        shared->diso_frblending = 0;
        ask(request);
    }
    ~ForcedHqMemoryClip() { freeMlvObject(video); }
    ForcedHqMemoryClip(const ForcedHqMemoryClip &) = delete;
    ForcedHqMemoryClip & operator=(const ForcedHqMemoryClip &) = delete;

    void ask(const MemoryCalibration & request)
    {
        video->llrawproc->diso_pattern = 0;
        video->llrawproc->diso_auto_correction = request.autoCorrection;
        video->llrawproc->diso_ev_correction = request.ev;
        video->llrawproc->diso_black_delta = request.black;
    }
};

// Frame 0 has two exposures that a match by histogram can pair. Frame 1 has two exposures of one value each, which give the
// match nothing to work on: it merges only with a match found elsewhere. Frame 2 is one value, with no exposures at all.
const char * const kMemoryFrameNames[] = { "ramps", "two_values", "flat" };

std::vector<uint16_t> memoryFrame(int index)
{
    std::vector<uint16_t> raw;
    raw.reserve(static_cast<std::size_t>(kMemoryWidth) * kMemoryHeight);
    for (int y = 0; y < kMemoryHeight; ++y)
    {
        const bool bright = y % 4 < 2;
        for (int x = 0; x < kMemoryWidth; ++x)
        {
            const int value = index == 0 ? (bright ? 2048 + 160 + 16 * x + 4 * y : 2048 + 40 + 4 * x + y)
                            : index == 1 ? (bright ? 6000 : 3000)
                                         : 4000;
            raw.push_back(static_cast<uint16_t>(value));
        }
    }
    return raw;
}

struct MemoryRun
{
    int outcome = -1;
    std::vector<uint16_t> raw;
    bool operator==(const MemoryRun & other) const { return outcome == other.outcome && raw == other.raw; }
};

MemoryRun isolatedMemoryRun(ForcedHqMemoryClip & clip, int frame)
{
    MemoryRun run;
    run.raw = memoryFrame(frame);
    const llrawprocObject_t before = *clip.video->llrawproc;
    llrawprocWorkerState_t worker;
    llrpInitWorkerState(&worker);
    llrpResetLastRunTimingForCurrentThread();
    applyLLRawProcObjectWorkerIsolatedAnalysis(clip.video, run.raw.data(), run.raw.size() * sizeof(run.raw[0]), &worker, 0);
    run.outcome = llrpGetLastDualIsoOutcome();
    llrpFreeWorkerState(&worker);
    const llrawprocObject_t & after = *clip.video->llrawproc;   // an isolated run publishes nothing
    ASSERT_EQ(before.diso_pattern, after.diso_pattern);
    ASSERT_EQ(before.diso_auto_correction, after.diso_auto_correction);
    ASSERT_EQ(before.diso_ev_correction, after.diso_ev_correction);
    ASSERT_EQ(before.diso_black_delta, after.diso_black_delta);
    return run;
}

MemoryRun liveMemoryRun(ForcedHqMemoryClip & clip, int frame, bool with_dims)
{
    MemoryRun run;
    run.raw = memoryFrame(frame);
    const std::size_t bytes = run.raw.size() * sizeof(run.raw[0]);
    llrpResetLastRunTimingForCurrentThread();
    if (with_dims) applyLLRawProcObject_with_dims(clip.video, run.raw.data(), bytes, kMemoryWidth, kMemoryHeight);
    else applyLLRawProcObject(clip.video, run.raw.data(), bytes);
    run.outcome = llrpGetLastDualIsoOutcome();
    return run;
}

void printMemoryRun(const char * request, const char * step, int frame, const ForcedHqMemoryClip & clip, const MemoryRun & run,
                    const MemoryRun & expected)
{
    const llrawprocObject_t * shared = clip.video->llrawproc;
    std::printf("[FORCED-ORDER] %s %s frame=%s outcome=%d expected=%d differing=%zu shared=%d/%d/%.4f/%d\n", request, step,
                kMemoryFrameNames[frame], run.outcome, expected.outcome, differing_pixels(run.raw, expected.raw),
                shared->diso_pattern, shared->diso_auto_correction, shared->diso_ev_correction, shared->diso_black_delta);
}

} // namespace

TEST(DualIsoAppliedOutcome, IsolatedRunOfAForcedHqClipIsTheSameBeforeAndAfterALiveRun)
{
    bool same = true;
    for (const bool with_dims : { false, true })
    {
        for (const MemoryCalibration & request : kMemoryRequests)
        {
            // Isolated first: this clip never has a live run.
            ForcedHqMemoryClip isolated_only(request);
            MemoryRun first[3];
            for (int frame = 0; frame < 3; ++frame) first[frame] = isolatedMemoryRun(isolated_only, frame);

            // Live first, on frame 0 and then on frame 1. The isolated runs come after each of them.
            ForcedHqMemoryClip live_first(request);
            for (const int live_frame : { 0, 1 })
            {
                const MemoryRun live = liveMemoryRun(live_first, live_frame, with_dims);
                const char * const step = live_frame == 0 ? "live_ramps" : "live_two_values";
                printMemoryRun(request.name, step, live_frame, live_first, live, first[live_frame]);
                // Frame 1 merges too, with the match that frame 0 left: the shared fields do hold a usable match.
                ASSERT_EQ(static_cast<int>(LLRP_DUAL_ISO_OUTCOME_APPLIED), live.outcome);
                if (live_frame == 0 && !with_dims) ASSERT_TRUE(live == first[0]);   // the first live run and the isolated run agree
                for (int frame = 0; frame < 3; ++frame)
                {
                    const MemoryRun after = isolatedMemoryRun(live_first, frame);
                    printMemoryRun(request.name, live_frame == 0 ? "after_live_ramps" : "after_live_two_values", frame, live_first,
                                   after, first[frame]);
                    same = same && after == first[frame];
                }
            }
            ASSERT_EQ(static_cast<int>(LLRP_DUAL_ISO_OUTCOME_APPLIED), first[0].outcome);
            if (request.ev == 1.0)   // no match of its own and none asked for: the picture stays unmerged
                ASSERT_EQ(static_cast<int>(LLRP_DUAL_ISO_OUTCOME_NOT_APPLIED), first[1].outcome);
        }
    }
    ASSERT_TRUE(same);
}

// (adversary 6af47160 A1) A batch run meters before its first live render. A frame that gives the match nothing to work on is then
// metered unmerged, while the export merges it with the match of the frames before it. That is so for what the clip asks for and
// for the match by ISO that every isolated run started from before this card. Each row stands beside what the export makes.
TEST(DualIsoAppliedOutcome, IsolatedRunOfAForcedHqClipBeforeAnyLiveRunMergesOnlyAFrameWithItsOwnMatch)
{
    const MemoryCalibration by_iso = { "match_by_iso", -1, 1.0, -1 };
    ForcedHqMemoryClip exported(kMemoryAutomatic);
    MemoryRun live[2];
    for (const int frame : { 0, 1 })
    {
        live[frame] = liveMemoryRun(exported, frame, false);
        ASSERT_EQ(static_cast<int>(LLRP_DUAL_ISO_OUTCOME_APPLIED), live[frame].outcome);
    }
    for (const MemoryCalibration & request : { kMemoryAutomatic, by_iso })
    {
        ForcedHqMemoryClip clip(request);
        MemoryRun run[2];
        for (const int frame : { 0, 1 })
        {
            run[frame] = isolatedMemoryRun(clip, frame);
            printMemoryRun(request.name, "before_any_live", frame, clip, run[frame], live[frame]);
        }
        const bool asked = request.autoCorrection == kMemoryAutomatic.autoCorrection;
        ASSERT_EQ(static_cast<int>(asked ? LLRP_DUAL_ISO_OUTCOME_APPLIED : LLRP_DUAL_ISO_OUTCOME_NOT_APPLIED), run[0].outcome);
        ASSERT_EQ(static_cast<int>(LLRP_DUAL_ISO_OUTCOME_NOT_APPLIED), run[1].outcome);
    }
}

// The row pattern that the scaled playback path detects ahead of its first render is a detection too, not a request.
TEST(DualIsoAppliedOutcome, IsolatedRunOfAForcedHqClipIgnoresADetectedRowPattern)
{
    ForcedHqMemoryClip clip(kMemoryAutomatic);
    MemoryRun first[3];
    for (int frame = 0; frame < 3; ++frame) first[frame] = isolatedMemoryRun(clip, frame);
    std::vector<uint16_t> ramps = memoryFrame(0);
    llrpEnsureDualIsoPatternSeeded(clip.video, ramps.data(), kMemoryWidth, kMemoryHeight);
    ASSERT_TRUE(clip.video->llrawproc->diso_pattern < 0);
    bool same = true;
    for (const bool after_live : { false, true })
    {
        if (after_live) ASSERT_EQ(static_cast<int>(LLRP_DUAL_ISO_OUTCOME_APPLIED), liveMemoryRun(clip, 0, false).outcome);
        for (int frame = 0; frame < 3; ++frame)
        {
            const MemoryRun after = isolatedMemoryRun(clip, frame);
            printMemoryRun("automatic", after_live ? "seeded_then_live" : "seeded", frame, clip, after, first[frame]);
            same = same && after == first[frame];
        }
    }
    ASSERT_TRUE(same);
}

// What is set after a live run is a request again, and the next isolated run starts from it: it equals the isolated run of a
// clip that asked for these values from the start.
TEST(DualIsoAppliedOutcome, IsolatedRunOfAForcedHqClipTakesWhatIsSetAfterALiveRun)
{
    ForcedHqMemoryClip clip(kMemoryAutomatic);
    llrawprocObject_t * shared = clip.video->llrawproc;
    const MemoryRun automatic = isolatedMemoryRun(clip, 0);
    ASSERT_EQ(static_cast<int>(LLRP_DUAL_ISO_OUTCOME_APPLIED), liveMemoryRun(clip, 0, false).outcome);
    const MemoryCalibration found = { "back_to_found", shared->diso_auto_correction, shared->diso_ev_correction,
                                      shared->diso_black_delta };
    ASSERT_TRUE(found.ev < 0.0 && found.black >= 0);

    bool as_asked = true;
    const auto check = [&](const char * name, int frame) {
        const MemoryCalibration asked = { name, shared->diso_auto_correction, shared->diso_ev_correction, shared->diso_black_delta };
        ForcedHqMemoryClip fresh(asked);
        const MemoryRun expected = isolatedMemoryRun(fresh, frame);
        const MemoryRun run = isolatedMemoryRun(clip, frame);
        printMemoryRun(name, "edited", frame, clip, run, expected);
        as_asked = as_asked && run == expected;
        return run;
    };

    shared->diso_ev_correction = -3.0;   // one slider moved, the rest is still the match
    ASSERT_FALSE(check("ev_edit", 0) == automatic);
    ASSERT_EQ(static_cast<int>(LLRP_DUAL_ISO_OUTCOME_APPLIED), check("ev_edit", 1).outcome);

    // A live run at the moved value, and then the found values set by hand: they are a request now.
    ASSERT_EQ(static_cast<int>(LLRP_DUAL_ISO_OUTCOME_APPLIED), liveMemoryRun(clip, 0, false).outcome);
    shared->diso_auto_correction = found.autoCorrection;
    shared->diso_ev_correction = found.ev;
    shared->diso_black_delta = found.black;
    ASSERT_EQ(static_cast<int>(LLRP_DUAL_ISO_OUTCOME_APPLIED), check(found.name, 1).outcome);

    shared->diso_black_delta = found.black + 20;
    ASSERT_FALSE(check("black_edit", 0) == automatic);

    clip.ask({ "match_by_iso", -1, 1.0, -1 });   // equal ISOs: nothing to match by
    ASSERT_EQ(static_cast<int>(LLRP_DUAL_ISO_OUTCOME_NOT_APPLIED), check("match_by_iso", 1).outcome);

    clip.ask(kMemoryAutomatic);
    ASSERT_TRUE(check("match_again", 0) == automatic);
    ASSERT_TRUE(as_asked);
}

// (adversary c2764304 A3) A slider that is moved and set back to the found value before any live run has set that value: it is
// a request. The sliders write the field and then reset the pixel maps (MainWindow.cpp, the EV and black delta sliders). A
// reset alone, as every other raw control makes one, sets nothing.
TEST(DualIsoAppliedOutcome, IsolatedRunOfAForcedHqClipTakesASliderSetBackToTheFoundValue)
{
    for (const char * const slider : { "none", "ev", "black" })
    {
        ForcedHqMemoryClip clip(kMemoryAutomatic);
        llrawprocObject_t * shared = clip.video->llrawproc;
        const MemoryRun automatic = isolatedMemoryRun(clip, 1);
        ASSERT_EQ(static_cast<int>(LLRP_DUAL_ISO_OUTCOME_APPLIED), liveMemoryRun(clip, 0, false).outcome);
        const MemoryCalibration found = { "found", shared->diso_auto_correction, shared->diso_ev_correction, shared->diso_black_delta };
        const bool ev = std::strcmp(slider, "ev") == 0;
        const bool black = std::strcmp(slider, "black") == 0;
        for (const bool back : { false, true })
        {
            if (ev) shared->diso_ev_correction = back ? found.ev : -3.0;
            if (black) shared->diso_black_delta = back ? found.black : found.black + 1;
            llrpResetFpmStatus(clip.video);
            llrpResetBpmStatus(clip.video);
        }
        ForcedHqMemoryClip fresh(found);
        const MemoryRun expected = ev || black ? isolatedMemoryRun(fresh, 1) : automatic;
        const MemoryRun run = isolatedMemoryRun(clip, 1);
        printMemoryRun(slider, "set_back", 1, clip, run, expected);
        ASSERT_EQ(static_cast<int>(ev || black ? LLRP_DUAL_ISO_OUTCOME_APPLIED : LLRP_DUAL_ISO_OUTCOME_NOT_APPLIED), expected.outcome);
        ASSERT_TRUE(run == expected);
    }
}

namespace
{

const char * const kChildModeVar = "MLVAPP_TEST_DUAL_ISO_APPLIED_STAGE_LOG_CHILD";

const char * const kDualIsoStages[] = {
    MLV_STAGE_LLRAWPROC_DUAL_ISO,
    MLV_STAGE_LLRAWPROC_DUAL_ISO_APPLIED,
    MLV_STAGE_LLRAWPROC_DUAL_ISO_NOT_APPLIED,
    MLV_STAGE_LLRAWPROC_DUAL_ISO_NOT_ATTEMPTED,
    MLV_STAGE_LLRAWPROC_DUAL_ISO_RENDER,
};

bool snapshotHasStage(const char * stage)
{
    const mlv_stage_timing_snapshot_t * snapshot = mlv_stage_timing_get_snapshot();
    for (int i = 0; i < MLV_STAGE_TIMING_SNAPSHOT_CAPACITY; ++i) {
        if (snapshot->entries[i].used && std::strcmp(snapshot->entries[i].stage, stage) == 0) return true;
    }
    return false;
}

struct ChildRun
{
    int exitCode = -1;
    bool finished = false;
    QString output;
};

ChildRun runChild(const QString & mode, const QString & timingFile, bool timingOn,
                  const QString & childTest = QStringLiteral("DualIsoAppliedStageLog.ChildRendersUnderTheReExec"),
                  const QString & stderrFile = QString())
{
    QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
    env.remove(QStringLiteral("MLVAPP_STAGE_TIMING"));
    env.remove(QStringLiteral("MLVAPP_STAGE_TIMING_FILE"));
    env.insert(QString::fromLatin1(kChildModeVar), mode);
    env.insert(QStringLiteral("MLVAPP_STAGE_TIMING_FILE"), timingFile);
    if (timingOn) env.insert(QStringLiteral("MLVAPP_STAGE_TIMING"), QStringLiteral("1"));

    QProcess child;
    child.setProcessEnvironment(env);
    child.setProcessChannelMode(stderrFile.isEmpty() ? QProcess::MergedChannels : QProcess::SeparateChannels);
    if (!stderrFile.isEmpty()) child.setStandardErrorFile(stderrFile);   // truncated, not appended: `2>file`
    child.start(QCoreApplication::applicationFilePath(), { QStringLiteral("--gtest_filter=") + childTest });
    ChildRun run;
    if (!child.waitForStarted(30000)) return run;
    run.finished = child.waitForFinished(300000);
    if (!run.finished) child.kill();
    run.output = QString::fromLocal8Bit(child.readAll());
    run.exitCode = child.exitCode();
    return run;
}

// Every llrawproc_dual_iso record is directly followed by exactly one `stage=llrawproc_dual_iso_<outcome> ms=0.000` record of
// its frame, and no marker appears anywhere else. Opening the clip and applying the receipt run llrawproc too (before the
// receipt's dual-ISO settings are live), so the render's own run is the LAST llrawproc_dual_iso record (the one before the
// frame's processed16_total): the line right after it must be exactly `stage=<marker> ms=0.000`.
void assertMarkersFollowEachDualIsoRecord(const QString & path, const QString & marker)
{
    QFile log(path);
    ASSERT_TRUE(log.open(QIODevice::ReadOnly | QIODevice::Text));
    const QStringList lines = QString::fromUtf8(log.readAll()).split(QLatin1Char('\n'), Qt::SkipEmptyParts);
    const QRegularExpression record(QStringLiteral(
        "^\\[mlv-stage-timing\\] frame=(?<f>[0-9]{1,12}) stage=(?<s>[a-z0-9_]{1,64}) ms=(?<ms>[0-9]{1,12}(?:\\.[0-9]{1,9})?)$"));
    const QStringList markers = { QStringLiteral(MLV_STAGE_LLRAWPROC_DUAL_ISO_APPLIED),
                                  QStringLiteral(MLV_STAGE_LLRAWPROC_DUAL_ISO_NOT_APPLIED),
                                  QStringLiteral(MLV_STAGE_LLRAWPROC_DUAL_ISO_NOT_ATTEMPTED) };
    int dualIsoRecords = 0;
    int markerRecords = 0;
    int renderMarks = 0;
    int renderMarkLine = -1;
    int lastDualIso = -1;
    int processed16 = -1;
    for (int i = 0; i < lines.size(); ++i) {
        const QRegularExpressionMatch hit = record.match(lines[i]);
        if (!hit.hasMatch()) std::cerr << "not a stage record: " << lines[i].toStdString() << "\n";
        ASSERT_TRUE(hit.hasMatch());
        const QString stage = hit.captured(QStringLiteral("s"));
        if (stage == QStringLiteral("processed16_total")) processed16 = i;
        if (markers.contains(stage)) ++markerRecords;
        if (stage == QStringLiteral(MLV_STAGE_LLRAWPROC_DUAL_ISO_RENDER)) {
            ++renderMarks;
            renderMarkLine = i;
        }
        if (stage != QStringLiteral(MLV_STAGE_LLRAWPROC_DUAL_ISO)) continue;
        ++dualIsoRecords;
        lastDualIso = i;
        ASSERT_TRUE(i + 1 < lines.size());
        const QRegularExpressionMatch next = record.match(lines[i + 1]);
        ASSERT_TRUE(next.hasMatch());
        if (!markers.contains(next.captured(QStringLiteral("s")))) {
            std::cerr << "after: " << lines[i].toStdString() << "\nno marker, got: " << lines[i + 1].toStdString() << "\n";
        }
        ASSERT_TRUE(markers.contains(next.captured(QStringLiteral("s"))));
        ASSERT_TRUE(next.captured(QStringLiteral("f")) == hit.captured(QStringLiteral("f")));
        ASSERT_TRUE(next.captured(QStringLiteral("ms")) == QStringLiteral("0.000"));
    }
    ASSERT_TRUE(dualIsoRecords >= 1);
    ASSERT_EQ(dualIsoRecords, markerRecords);
    ASSERT_TRUE(processed16 > lastDualIso);   // the render's run is the last one, inside the rendered frame
    const QRegularExpressionMatch render = record.match(lines[lastDualIso]);
    const QString expected = QStringLiteral("[mlv-stage-timing] frame=%1 stage=%2 ms=0.000")
                                 .arg(render.captured(QStringLiteral("f")), marker);
    if (lines[lastDualIso + 1] != expected) {
        std::cerr << "after: " << lines[lastDualIso].toStdString() << "\nexpected: " << expected.toStdString()
                  << "\ngot: " << lines[lastDualIso + 1].toStdString() << "\n";
    }
    ASSERT_TRUE(lines[lastDualIso + 1] == expected);
    // r5 (adversary 22d1a0a7 A1): the render's run, and only it, carries the render-decode mark, right after its outcome
    // marker. The open and receipt runs before it never enter getMlvProcessedFrame16, so they carry none.
    const QString expectedMark = QStringLiteral("[mlv-stage-timing] frame=%1 stage=%2 ms=0.000")
                                     .arg(render.captured(QStringLiteral("f")),
                                          QStringLiteral(MLV_STAGE_LLRAWPROC_DUAL_ISO_RENDER));
    if (renderMarks != 1 || renderMarkLine != lastDualIso + 2) {
        std::cerr << "render marks=" << renderMarks << " at line " << renderMarkLine << ", expected one at line "
                  << (lastDualIso + 2) << "\n";
    }
    ASSERT_EQ(1, renderMarks);
    ASSERT_EQ(lastDualIso + 2, renderMarkLine);
    ASSERT_TRUE(lines[renderMarkLine] == expectedMark);
}

} // namespace

// Runs only under the re-exec below (the mode variable unset is a no-op pass, so the hosted shards may run it directly).
TEST(DualIsoAppliedStageLog, ChildRendersUnderTheReExec)
{
    const QByteArray mode = qgetenv(kChildModeVar);
    if (mode.isEmpty()) return;

    MlvPipelineFixture fixture;
    QString error_message;
    ASSERT_TRUE(fixture.openTinyDualIso(&error_message));
    ASSERT_TRUE(fixture.loadReceipt(QStringLiteral("tests/fixtures/receipts/tiny_dual_iso_hq.marxml"), &error_message));
    ASSERT_TRUE(fixture.applyReceipt(&error_message));
    ASSERT_EQ(1, llrpGetDualIsoMode(fixture.video()));
    if (mode == "not_applied") llrpSetDualIsoInterpolationMethod(fixture.video(), 2);

    mlv_stage_timing_reset_snapshot();
    const std::vector<uint16_t> frame = fixture.renderFrame16(0, 1);
    ASSERT_FALSE(frame.empty());

    // (the snapshot is thread-local and the render may run llrawproc on another thread, so the parent reads the log file; with
    // timing off the file is never opened, and this thread's snapshot carries none of the dual-ISO names)
    if (mode == "off") {
        ASSERT_FALSE(mlv_stage_timing_enabled());
        for (const char * stage : kDualIsoStages) ASSERT_FALSE(snapshotHasStage(stage));
    } else {
        ASSERT_TRUE(mode == "applied" || mode == "not_applied");
        ASSERT_TRUE(mlv_stage_timing_enabled());
    }
}

TEST(DualIsoAppliedStageLog, MarkerFollowsEachDualIsoRecordWhenTimingIsOnAndNothingWhenOff)
{
    if (!qgetenv(kChildModeVar).isEmpty()) return;   // a child never re-executes itself

    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString childPass = QStringLiteral("[PASS] DualIsoAppliedStageLog.ChildRendersUnderTheReExec");

    const QString offFile = dir.filePath(QStringLiteral("stage-timing-off.log"));
    const ChildRun off = runChild(QStringLiteral("off"), offFile, false);
    if (off.exitCode != 0) std::cerr << off.output.toStdString() << "\n";
    ASSERT_TRUE(off.finished);
    ASSERT_EQ(0, off.exitCode);
    ASSERT_TRUE(off.output.contains(childPass));
    ASSERT_FALSE(QFile::exists(offFile));   // timing off: the stage-timing file is never opened

    const QString appliedFile = dir.filePath(QStringLiteral("stage-timing-applied.log"));
    const ChildRun applied = runChild(QStringLiteral("applied"), appliedFile, true);
    if (applied.exitCode != 0) std::cerr << applied.output.toStdString() << "\n";
    ASSERT_TRUE(applied.finished);
    ASSERT_EQ(0, applied.exitCode);
    ASSERT_TRUE(applied.output.contains(childPass));
    assertMarkersFollowEachDualIsoRecord(appliedFile, QStringLiteral(MLV_STAGE_LLRAWPROC_DUAL_ISO_APPLIED));

    const QString notAppliedFile = dir.filePath(QStringLiteral("stage-timing-not-applied.log"));
    const ChildRun notApplied = runChild(QStringLiteral("not_applied"), notAppliedFile, true);
    if (notApplied.exitCode != 0) std::cerr << notApplied.output.toStdString() << "\n";
    ASSERT_TRUE(notApplied.finished);
    ASSERT_EQ(0, notApplied.exitCode);
    ASSERT_TRUE(notApplied.output.contains(childPass));
    assertMarkersFollowEachDualIsoRecord(notAppliedFile, QStringLiteral(MLV_STAGE_LLRAWPROC_DUAL_ISO_NOT_APPLIED));
}

// r12 (adversary b6751c6b A1): one llrawproc run's records (llrawproc, llrawproc_dual_iso, the outcome marker, the render
// mark) reach the stage log as ONE unit, so a concurrent run (the cache worker beside the render) never lands inside it.
// The interleave is forced, not timed: the test seam (video_mlv.h) runs a hook after each write a group makes, and on the
// first group's thread that hook lets the second thread write its whole group before the first goes on. A writer that
// writes the records one by one is split there; one that writes the group at once is not.
namespace
{

struct InterleaveGate
{
    std::mutex m;
    std::condition_variable cv;
    std::thread::id first;
    bool firstWrote = false;
    bool secondDone = false;
    bool timedOut = false;
};

void letTheSecondGroupWriteAfterTheFirstWrite(void * context)
{
    InterleaveGate * gate = static_cast<InterleaveGate *>(context);
    std::unique_lock<std::mutex> lock(gate->m);
    if (std::this_thread::get_id() != gate->first || gate->firstWrote) return;
    gate->firstWrote = true;
    gate->cv.notify_all();
    // a deadlock bound only (the second thread is released by the notify above, not by time)
    if (!gate->cv.wait_for(lock, std::chrono::seconds(30), [gate] { return gate->secondDone; })) gate->timedOut = true;
}

} // namespace

// Runs only under the re-exec below (the mode variable unset is a no-op pass).
TEST(DualIsoAppliedStageLog, ChildWritesTwoInterleavedGroupsUnderTheReExec)
{
    if (qgetenv(kChildModeVar) != "interleave") return;
    ASSERT_TRUE(mlv_stage_timing_enabled());

    InterleaveGate gate;
    mlvSetLlrawprocStageGroupWriteHookForTest(letTheSecondGroupWriteAfterTheFirstWrite, &gate);
    std::thread render([&gate] {
        {
            std::lock_guard<std::mutex> lock(gate.m);
            gate.first = std::this_thread::get_id();
        }
        mlvNoteLlrawprocStageGroupForTest(7, 5.0, 2.0, LLRP_DUAL_ISO_OUTCOME_APPLIED, 1);
    });
    bool secondSawFirst = false;
    std::thread cache([&gate, &secondSawFirst] {
        {
            std::unique_lock<std::mutex> lock(gate.m);
            secondSawFirst = gate.cv.wait_for(lock, std::chrono::seconds(30), [&gate] { return gate.firstWrote; });
        }
        mlvNoteLlrawprocStageGroupForTest(9, 4.0, 1.0, LLRP_DUAL_ISO_OUTCOME_NOT_ATTEMPTED, 0);
        {
            std::lock_guard<std::mutex> lock(gate.m);
            gate.secondDone = true;
        }
        gate.cv.notify_all();
    });
    render.join();
    cache.join();
    mlvSetLlrawprocStageGroupWriteHookForTest(nullptr, nullptr);
    ASSERT_TRUE(secondSawFirst);
    ASSERT_FALSE(gate.timedOut);
    // an UNKNOWN outcome (no run recorded) writes the two timing records and no marker, so no render mark either
    mlvNoteLlrawprocStageGroupForTest(11, 3.0, 0.0, LLRP_DUAL_ISO_OUTCOME_UNKNOWN, 1);
}

TEST(DualIsoAppliedStageLog, ConcurrentRunsKeepEachGroupWholeUnderAForcedInterleave)
{
    if (!qgetenv(kChildModeVar).isEmpty()) return;   // a child never re-executes itself

    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString file = dir.filePath(QStringLiteral("stage-timing-interleave.log"));
    const ChildRun run = runChild(QStringLiteral("interleave"), file, true,
                                  QStringLiteral("DualIsoAppliedStageLog.ChildWritesTwoInterleavedGroupsUnderTheReExec"));
    if (run.exitCode != 0) std::cerr << run.output.toStdString() << "\n";
    ASSERT_TRUE(run.finished);
    ASSERT_EQ(0, run.exitCode);
    ASSERT_TRUE(run.output.contains(QStringLiteral("[PASS] DualIsoAppliedStageLog.ChildWritesTwoInterleavedGroupsUnderTheReExec")));

    QFile log(file);
    ASSERT_TRUE(log.open(QIODevice::ReadOnly | QIODevice::Text));
    const QStringList lines = QString::fromUtf8(log.readAll()).split(QLatin1Char('\n'), Qt::SkipEmptyParts);
    const QStringList expected = {
        QStringLiteral("[mlv-stage-timing] frame=7 stage=llrawproc ms=5.000"),
        QStringLiteral("[mlv-stage-timing] frame=7 stage=llrawproc_dual_iso ms=2.000"),
        QStringLiteral("[mlv-stage-timing] frame=7 stage=llrawproc_dual_iso_applied ms=0.000"),
        QStringLiteral("[mlv-stage-timing] frame=7 stage=llrawproc_dual_iso_render ms=0.000"),
        QStringLiteral("[mlv-stage-timing] frame=9 stage=llrawproc ms=4.000"),
        QStringLiteral("[mlv-stage-timing] frame=9 stage=llrawproc_dual_iso ms=1.000"),
        QStringLiteral("[mlv-stage-timing] frame=9 stage=llrawproc_dual_iso_not_attempted ms=0.000"),
        QStringLiteral("[mlv-stage-timing] frame=11 stage=llrawproc ms=3.000"),
        QStringLiteral("[mlv-stage-timing] frame=11 stage=llrawproc_dual_iso ms=0.000"),
    };
    if (lines != expected) {
        std::cerr << "stage log (" << lines.size() << " lines):\n";
        for (const QString & line : lines) std::cerr << "  " << line.toStdString() << "\n";
    }
    ASSERT_EQ(expected.size(), lines.size());
    for (int i = 0; i < expected.size(); ++i) {
        if (lines[i] != expected[i]) std::cerr << "line " << i << ": expected " << expected[i].toStdString() << "\n";
        ASSERT_TRUE(lines[i] == expected[i]);
    }
}

// CI-FLAKE-STAGE-TIMING-RECORD-INTERLEAVE-1: a process has ONE handle on the stage-timing log, and a translation unit has ONE
// stream for its whole life. With two append handles on the log, one handle's write can land over the other's: on Windows an
// append is a seek to the end and then a write, under a lock each handle has for itself. A unit that changes from stderr to
// the log can do the same when stderr is that file. Each way has its own test, and none depends on timing.
namespace
{

// Runs `childTest` in `mode` with timing on and compares the log's whole text with the `expected` lines. The child runs
// `childTest` alone, so it never gets back here. A `lateLog` is in a folder that is not there when the child starts.
// `stderrIsTheLog` starts the child with `2>stage-timing.log`, a file that the child later links into that folder.
void assertChildWritesExactly(const QString & mode, const QString & childTest, const QStringList & expected,
                              bool lateLog = false, bool stderrIsTheLog = false)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString stderrFile = dir.filePath(QStringLiteral("stage-timing.log"));
    const QString file = lateLog ? dir.filePath(QStringLiteral("not-there-yet/stage-timing.log")) : stderrFile;
    const ChildRun run = runChild(mode, file, true, childTest, stderrIsTheLog ? stderrFile : QString());

    QFile log(file);
    QString text = log.open(QIODevice::ReadOnly | QIODevice::Text) ? QString::fromUtf8(log.readAll()) : QString();
    // the test program's own first line on stderr
    if (stderrIsTheLog && text.startsWith(QStringLiteral("[RECEIVED-FILTER]"))) text.remove(0, text.indexOf(QLatin1Char('\n')) + 1);
    const QString expectedText = expected.join(QLatin1Char('\n')) + QLatin1Char('\n');
    if (run.exitCode != 0 || text != expectedText) {
        std::cerr << "mode " << mode.toStdString() << ", child output:\n" << run.output.toStdString() << "stage log:\n"
                  << text.toStdString() << "expected:\n" << expectedText.toStdString();
    }
    ASSERT_TRUE(run.finished);
    ASSERT_EQ(0, run.exitCode);
    ASSERT_TRUE(run.output.contains(QStringLiteral("[PASS] ") + childTest));
    ASSERT_TRUE(text == expectedText);
}

FILE * g_otherThreadsStream = nullptr;

void anotherThreadTakesTheStream()
{
    std::thread([] { g_otherThreadsStream = mlv_stage_timing_stream(); }).join();
}

void makeTheLogsFolder()
{
    QDir().mkpath(QFileInfo(qEnvironmentVariable("MLVAPP_STAGE_TIMING_FILE")).path());
}

// The log opens from here on, as a second name of stderr's file, and another thread of this unit writes a group.
void anotherThreadWritesAGroupOnceTheLogOpens()
{
    makeTheLogsFolder();
    const std::filesystem::path name = QFileInfo(qEnvironmentVariable("MLVAPP_STAGE_TIMING_FILE")).filesystemFilePath();
    std::filesystem::create_hard_link(name.parent_path().parent_path() / name.filename(), name);
    std::thread([] {
        const mlv_stage_timing_record_t records[] = { { "llrawproc", 4.0 }, { "llrawproc_dual_iso", 2.0 },
                                                      { "llrawproc_dual_iso_applied", 0.0 } };
        mlv_stage_timing_note_group(9, records, 3);
    }).join();
}

} // namespace

// Runs only under the re-exec below (the mode variable unset is a no-op pass).
TEST(DualIsoAppliedStageLog, ChildWritesFromTwoTranslationUnitsUnderTheReExec)
{
    if (qgetenv(kChildModeVar) != "two_units") return;
    ASSERT_TRUE(mlv_stage_timing_enabled());

    // Not flushed: the record stays in this stream's buffer. The group (video_mlv.c) writes and flushes, so it takes this
    // record out ahead of it when the two units share the stream, and passes it when they do not.
    FILE * const stream = mlv_stage_timing_stream();
    ASSERT_TRUE(stream != stderr);
    std::fprintf(stream, "[mlv-stage-timing] frame=3 stage=test_unit ms=1.000\n");
    mlvNoteLlrawprocStageGroupForTest(5, 4.0, 2.0, LLRP_DUAL_ISO_OUTCOME_APPLIED, 0);
    std::fflush(stream);
}

TEST(DualIsoAppliedStageLog, TranslationUnitsShareOneStream)
{
    assertChildWritesExactly(
        QStringLiteral("two_units"),
        QStringLiteral("DualIsoAppliedStageLog.ChildWritesFromTwoTranslationUnitsUnderTheReExec"),
        { QStringLiteral("[mlv-stage-timing] frame=3 stage=test_unit ms=1.000"),
          QStringLiteral("[mlv-stage-timing] frame=5 stage=llrawproc ms=4.000"),
          QStringLiteral("[mlv-stage-timing] frame=5 stage=llrawproc_dual_iso ms=2.000"),
          QStringLiteral("[mlv-stage-timing] frame=5 stage=llrawproc_dual_iso_applied ms=0.000") });
}

// Runs only under the re-exec below (the mode variable unset is a no-op pass).
TEST(DualIsoAppliedStageLog, ChildRacesTheFirstOpenUnderTheReExec)
{
    if (qgetenv(kChildModeVar) != "first_open_race") return;
    ASSERT_TRUE(mlv_stage_timing_enabled());

    // Both threads find no log open. The other one opens it and has its stream before this one opens it again.
    g_beforeStageTimingOpenHook = anotherThreadTakesTheStream;
    FILE * const stream = mlv_stage_timing_stream();
    ASSERT_TRUE(g_otherThreadsStream != nullptr && g_otherThreadsStream != stderr);
    if (stream != g_otherThreadsStream) std::cerr << "the two threads got different streams\n";
    ASSERT_TRUE(stream == g_otherThreadsStream);

    // Not flushed, as above: the other unit's group comes after these two only if it has the same stream.
    std::fprintf(g_otherThreadsStream, "[mlv-stage-timing] frame=0 stage=test_race ms=1.000\n");
    std::fprintf(stream, "[mlv-stage-timing] frame=1 stage=test_race ms=1.000\n");
    mlvNoteLlrawprocStageGroupForTest(5, 4.0, 2.0, LLRP_DUAL_ISO_OUTCOME_APPLIED, 0);

    // The handle that lost is closed: on Windows a file that is still open here cannot be renamed.
    std::fclose(stream);
    const QString name = qEnvironmentVariable("MLVAPP_STAGE_TIMING_FILE");
    ASSERT_TRUE(QFile::rename(name, name + QStringLiteral(".moved")));
    ASSERT_TRUE(QFile::rename(name + QStringLiteral(".moved"), name));
}

TEST(DualIsoAppliedStageLog, ThreadsThatRaceTheFirstOpenShareOneStream)
{
    assertChildWritesExactly(
        QStringLiteral("first_open_race"),
        QStringLiteral("DualIsoAppliedStageLog.ChildRacesTheFirstOpenUnderTheReExec"),
        { QStringLiteral("[mlv-stage-timing] frame=0 stage=test_race ms=1.000"),
          QStringLiteral("[mlv-stage-timing] frame=1 stage=test_race ms=1.000"),
          QStringLiteral("[mlv-stage-timing] frame=5 stage=llrawproc ms=4.000"),
          QStringLiteral("[mlv-stage-timing] frame=5 stage=llrawproc_dual_iso ms=2.000"),
          QStringLiteral("[mlv-stage-timing] frame=5 stage=llrawproc_dual_iso_applied ms=0.000") });
}

// The tests above fix the order of two threads, so an exchange made of a load and then a store would pass them. Here two
// threads fill the same empty slot at once, many times, and must agree on every one. A correct exchange always passes.
TEST(DualIsoAppliedStageLog, SlotKeepsOneStreamWhenTwoThreadsFillItAtOnce)
{
    constexpr int rounds = 20000;
    char addresses[2] = {};   // stand for two streams; never read or written
    std::vector<FILE *> filled(rounds, nullptr);
    std::vector<FILE *> got[2] = { std::vector<FILE *>(rounds), std::vector<FILE *>(rounds) };
    std::atomic<int> arrivals{ 0 };
    const auto fill = [&](int who) {
        for (int round = 0; round < rounds; ++round) {
            arrivals.fetch_add(1);
            for (int spins = 1; arrivals.load() < 2 * (round + 1); ++spins) {
                if (spins % 256 == 0) std::this_thread::yield();
            }
            got[who][round] = mlv_stage_timing_fill_slot(&filled[round], reinterpret_cast<FILE *>(&addresses[who]));
        }
    };
    std::thread other(fill, 1);
    fill(0);
    other.join();

    int disagreements = 0;
    for (int round = 0; round < rounds; ++round) {
        if (got[0][round] != got[1][round] || got[0][round] != filled[round] || !filled[round]) ++disagreements;
    }
    ASSERT_EQ(0, disagreements);
}

// Runs only under the re-exec below (the mode variable unset is a no-op pass).
TEST(DualIsoAppliedStageLog, ChildOpensTheLogLateUnderTheReExec)
{
    const QByteArray mode = qgetenv(kChildModeVar);
    const bool stopsBeforeSettle = mode == "late_before_settle";
    if (mode != "late_unit" && mode != "late_thread" && mode != "late_after_settle" && !stopsBeforeSettle) return;
    ASSERT_TRUE(mlv_stage_timing_enabled());

    if (mode == "late_unit" || mode == "late_thread") {
        // The log's folder is missing, so the first open fails. In late_thread a second thread of this unit finds no log
        // open either, and its own open succeeds after the first thread has settled the unit on stderr.
        if (mode == "late_thread") {
            g_beforeStageTimingOpenHook = [] { anotherThreadTakesTheStream(); makeTheLogsFolder(); };
        } else {
            anotherThreadTakesTheStream();
            makeTheLogsFolder();
        }
        FILE * const stream = mlv_stage_timing_stream();
        ASSERT_TRUE(g_otherThreadsStream == stderr);
        if (stream != stderr) std::cerr << "one unit has two streams: stderr, then the log\n";
        ASSERT_TRUE(stream == stderr);
        ASSERT_TRUE(mlv_stage_timing_stream() == stderr);
        mlvNoteLlrawprocStageGroupForTest(5, 4.0, 2.0, LLRP_DUAL_ISO_OUTCOME_APPLIED, 0);   // another unit: the log
        return;
    }

    // stderr is the log's file, at an offset of its own. This thread's open fails; it stops there, before or after its
    // unit has settled, while the log starts to open and another thread writes a group; then it writes its own record.
    if (stopsBeforeSettle) g_beforeStageTimingSettleHook = anotherThreadWritesAGroupOnceTheLogOpens;
    FILE * const stream = mlv_stage_timing_stream();
    if (!stopsBeforeSettle) {
        ASSERT_TRUE(stream == stderr);
        anotherThreadWritesAGroupOnceTheLogOpens();
    }
    std::fprintf(stream, "[mlv-stage-timing] frame=7 stage=raw_uint16 ms=1.000\n");
    std::fflush(stream);
}

// (adversary 7ec37874:A1) One failed open does not take the log away from the other units, and the unit that failed keeps
// stderr. A handle that its own unit does not use is the log for the others.
TEST(DualIsoAppliedStageLog, UnitThatCannotOpenTheLogKeepsStderrAndALaterUnitGetsTheLog)
{
    for (const char * mode : { "late_unit", "late_thread" }) {
        assertChildWritesExactly(
            QString::fromLatin1(mode),
            QStringLiteral("DualIsoAppliedStageLog.ChildOpensTheLogLateUnderTheReExec"),
            { QStringLiteral("[mlv-stage-timing] frame=5 stage=llrawproc ms=4.000"),
              QStringLiteral("[mlv-stage-timing] frame=5 stage=llrawproc_dual_iso ms=2.000"),
              QStringLiteral("[mlv-stage-timing] frame=5 stage=llrawproc_dual_iso_applied ms=0.000") },
            true);
    }
}

// (sol key r2 blocker on 3a6d551d) A record on its way to stderr must not land over a group of its own unit.
TEST(DualIsoAppliedStageLog, RecordsOfOneUnitStayWholeWhenTheLogOpensLateAndStderrIsTheLog)
{
    for (const char * mode : { "late_after_settle", "late_before_settle" }) {
        assertChildWritesExactly(
            QString::fromLatin1(mode),
            QStringLiteral("DualIsoAppliedStageLog.ChildOpensTheLogLateUnderTheReExec"),
            { QStringLiteral("[mlv-stage-timing] frame=9 stage=llrawproc ms=4.000"),
              QStringLiteral("[mlv-stage-timing] frame=9 stage=llrawproc_dual_iso ms=2.000"),
              QStringLiteral("[mlv-stage-timing] frame=9 stage=llrawproc_dual_iso_applied ms=0.000"),
              QStringLiteral("[mlv-stage-timing] frame=7 stage=raw_uint16 ms=1.000") },
            true, true);
    }
}
