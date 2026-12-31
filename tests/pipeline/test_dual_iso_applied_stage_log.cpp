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
#include "playback_path_test_state.h"

#include "../../src/debug/StageTiming.h"
#include "../../src/dng/dng_reader.h"
#include "../../src/mlv/llrawproc/llrawproc.h"
#include "../../src/mlv/mcraw/mcraw.h"

#include <QByteArray>
#include <QCoreApplication>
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
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <initializer_list>
#include <iostream>
#include <memory>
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

// CLIP-RECOVERY-ZERO-BYTE-AND-DUALISO-1: clips below 14 bit whose picture is smaller than the sensor area. The picture is
// 64x64; raw_info says 80x72 (the sensor area) or 64x64. All samples are made up here.
namespace
{

constexpr int kPicture = 64;
constexpr int kSensorWidth = 80;
constexpr int kSensorHeight = 72;

struct SmallPictureClip
{
    MlvPipelineFixture fixture;

    SmallPictureClip(int bits, bool smaller_than_sensor)
    {
        open_dual_iso_outcome_fixture(fixture);
        mlvObject_t * video = fixture.video();
        video->MLVI.videoClass &= static_cast<uint16_t>(~MLV_VIDEO_CLASS_FLAG_LJ92);   // uncompressed, as 10 and 12 bit clips are
        const int width = smaller_than_sensor ? kSensorWidth : kPicture;
        const int height = smaller_than_sensor ? kSensorHeight : kPicture;
        video->RAWI.xRes = kPicture;
        video->RAWI.yRes = kPicture;
        video->RAWI.raw_info.width = width;
        video->RAWI.raw_info.height = height;
        video->RAWI.raw_info.pitch = width * bits / 8;
        video->RAWI.raw_info.frame_size = width * height * bits / 8;
        video->RAWI.raw_info.bits_per_pixel = bits;
        video->RAWI.raw_info.black_level = 2048 >> (14 - bits);
        video->RAWI.raw_info.white_level = 15000 >> (14 - bits);
        video->llrawproc->diso1 = 100;
        video->llrawproc->diso2 = 800;
        video->llrawproc->diso_pattern = 0;
        llrpResetDngBWLevels(video);
        llrpResetBpmStatus(video);
    }
};

// Two dark rows, two bright rows, 3 stops apart, over a smooth ramp, in the clip's own bit depth.
std::vector<uint16_t> interleaved_rows(int bits)
{
    const int shift = 14 - bits;
    std::vector<uint16_t> rows(static_cast<std::size_t>(kPicture) * kPicture);
    for (int y = 0; y < kPicture; ++y)
    {
        for (int x = 0; x < kPicture; ++x)
        {
            const int signal = 64 + 16 * x + 4 * y;   // 14 bit: 64..1324, so the bright rows stay below 15000
            const int value = 2048 + ((y % 4 < 2) ? signal : 8 * signal);
            rows[static_cast<std::size_t>(y) * kPicture + x] = static_cast<uint16_t>(value >> shift);
        }
    }
    return rows;
}

} // namespace

// R1. The lift took its size from the sensor area, refused the picture, and the run ended before the merge.
TEST(DualIsoAppliedOutcome, PictureSmallerThanTheSensorIsMergedBelow14Bit)
{
    for (const int bits : { 10, 12 })
    {
        const std::vector<uint16_t> source = interleaved_rows(bits);
        for (const bool with_dims : { false, true })
        {
            for (const int interpolation : { 0, 1 })
            {
                std::vector<uint16_t> out[2];
                for (const bool smaller : { true, false })
                {
                    SmallPictureClip clip(bits, smaller);
                    llrpSetDualIsoInterpolationMethod(clip.fixture.video(), interpolation);
                    const int outcome = run_dual_iso_outcome(clip.fixture, with_dims, source, out[smaller ? 0 : 1]);
                    if (outcome != LLRP_DUAL_ISO_OUTCOME_APPLIED)
                    {
                        std::fprintf(stderr, "bits=%d with_dims=%d interpolation=%d smaller=%d outcome=%d output==input:%d\n",
                                     bits, with_dims ? 1 : 0, interpolation, smaller ? 1 : 0, outcome,
                                     out[smaller ? 0 : 1] == source ? 1 : 0);
                    }
                    ASSERT_EQ(static_cast<int>(LLRP_DUAL_ISO_OUTCOME_APPLIED), outcome);
                }
                ASSERT_FALSE(out[0] == source);
                ASSERT_TRUE(out[0] == out[1]);
            }
        }
    }
}

// R2. The same refusal skipped the raw fixes of a clip without Dual ISO: one hot pixel, bad-pixel fix on.
TEST(DualIsoAppliedOutcome, PictureSmallerThanTheSensorGetsItsRawFixesBelow14Bit)
{
    for (const int bits : { 10, 12 })
    {
        const int shift = 14 - bits;
        std::vector<uint16_t> source(static_cast<std::size_t>(kPicture) * kPicture, static_cast<uint16_t>(3072 >> shift));
        const std::size_t hot = 32u * kPicture + 32u;
        source[hot] = static_cast<uint16_t>(14000 >> shift);
        std::vector<uint16_t> out[2];
        for (const bool smaller : { true, false })
        {
            SmallPictureClip clip(bits, smaller);
            llrpSetDualIsoMode(clip.fixture.video(), 0);
            clip.fixture.video()->llrawproc->diso_validity = DISO_INVALID;
            llrpSetBadPixelMode(clip.fixture.video(), 1);
            ASSERT_EQ(static_cast<int>(LLRP_DUAL_ISO_OUTCOME_NOT_ATTEMPTED),
                      run_dual_iso_outcome(clip.fixture, false, source, out[smaller ? 0 : 1]));
        }
        if (out[0] == source) std::fprintf(stderr, "bits=%d: the hot pixel was not repaired\n", bits);
        ASSERT_FALSE(out[0] == source);
        ASSERT_TRUE(out[0] == out[1]);
        ASSERT_EQ(3072 >> shift, static_cast<int>(out[0][hot]));
    }
}

// Adversary pass 1, A4. The dark frame has the clip's own bit depth, and the frame is lifted to 14 bit when it is subtracted.
// 12 bit: 1000 - 640 + 512 = 872; unlifted dark samples gave (4000 - 640 + 512) / 4 = 968. Sample 0 is far below its dark
// sample and must end at 0, not at white.
TEST(DualIsoAppliedOutcome, DarkFrameIsSubtractedInTheScaleOfTheFrameBelow14Bit)
{
    for (const int bits : { 10, 12 })
    {
        const int shift = 12 - bits;
        std::vector<uint16_t> source(static_cast<std::size_t>(kPicture) * kPicture, static_cast<uint16_t>(1000 >> shift));
        source[0] = static_cast<uint16_t>(512 >> shift);
        source[1] = static_cast<uint16_t>(4093 >> shift);   // its dark sample is below black, so it ends above white
        for (const bool smaller : { true, false })
        {
            for (const bool with_dims : { false, true })
            {
                SmallPictureClip clip(bits, smaller);
                mlvObject_t * video = clip.fixture.video();
                llrpSetDualIsoMode(video, 0);
                video->llrawproc->diso_validity = DISO_INVALID;
                llrawprocObject_t * raw = video->llrawproc;
                raw->dark_frame_size = static_cast<uint32_t>(source.size() * sizeof(source[0]));
                raw->dark_frame_data = static_cast<uint16_t *>(std::calloc(raw->dark_frame_size + 4u, 1));   // freed with the clip
                ASSERT_TRUE(raw->dark_frame_data != nullptr);
                std::fill_n(raw->dark_frame_data, source.size(), static_cast<uint16_t>(640 >> shift));
                raw->dark_frame_data[0] = static_cast<uint16_t>(2048 >> shift);
                raw->dark_frame_data[1] = static_cast<uint16_t>(508 >> shift);
                raw->dark_frame_hdr.bits_per_pixel = static_cast<uint32_t>(bits);
                raw->dark_frame_hdr.black_level = static_cast<uint32_t>(512 >> shift);
                raw->dark_frame_loaded_mode = 2;   // DF_INT (darkframe.h)
                raw->dark_frame = 2;
                raw->dark_frame_version++;
                std::vector<uint16_t> out;
                run_dual_iso_outcome(clip.fixture, with_dims, source, out);
                const int sample = out[100];
                if (sample != 872 >> shift || out[0] != 0)
                {
                    std::fprintf(stderr, "bits=%d smaller=%d with_dims=%d: sample %d, expected %d; dark pixel %d\n", bits,
                                 smaller ? 1 : 0, with_dims ? 1 : 0, sample, 872 >> shift, out[0]);
                }
                ASSERT_EQ(872 >> shift, sample);
                ASSERT_EQ(0, static_cast<int>(out[0]));
                // Pass 2, A5: white stays white. It rounded up to 1 << bits, which the packing of the bit depth cuts to 0.
                ASSERT_EQ((1 << bits) - 1, static_cast<int>(out[1]));
            }
        }
    }
}

// R3. The size argument must be the picture's: any other size leaves the buffer as it was, and nothing behind it is written.
TEST(DualIsoAppliedOutcome, PictureSizeBoundsTheLiftBelow14Bit)
{
    constexpr uint16_t kMarker = 0xA5A5;
    const std::size_t picture_words = static_cast<std::size_t>(kPicture) * kPicture;
    const std::size_t sensor_words = static_cast<std::size_t>(kSensorWidth) * kSensorHeight;
    for (const int bits : { 10, 12 })
    {
        std::vector<uint16_t> source = interleaved_rows(bits);
        source.resize(sensor_words + 64u, kMarker);
        for (const bool with_dims : { false, true })
        {
            for (const std::size_t words : { picture_words, picture_words - 1u, sensor_words })
            {
                SmallPictureClip clip(bits, true);
                llrpSetDualIsoInterpolationMethod(clip.fixture.video(), 1);
                std::vector<uint16_t> out = source;
                if (with_dims)
                {
                    const int rc = applyLLRawProcObject_with_dims(clip.fixture.video(), out.data(), words * sizeof(out[0]),
                                                                  kPicture, kPicture);
                    ASSERT_EQ(words == picture_words ? 1 : 0, rc);
                }
                else
                {
                    applyLLRawProcObject(clip.fixture.video(), out.data(), words * sizeof(out[0]));
                }
                if (words != picture_words && out != source)
                {
                    std::fprintf(stderr, "bits=%d with_dims=%d words=%zu: a wrong size was processed\n",
                                 bits, with_dims ? 1 : 0, words);
                }
                ASSERT_EQ(words != picture_words, out == source);
                ASSERT_TRUE(std::all_of(out.begin() + static_cast<std::ptrdiff_t>(picture_words), out.end(),
                                        [](uint16_t word) { return word == kMarker; }));
            }
        }
    }
}

// R4 and R5. The stop before the Dual ISO merge hands the frame to a second run, which lifts it to 14 bit itself, so the
// frame must come back in the clip's own bit depth. The bad-pixel fix is on and finds nothing on a smooth ramp.
static void assert_pre_dual_iso_fixes_return_the_input(bool smaller_than_sensor)
{
    for (const int bits : { 10, 12 })
    {
        const std::vector<uint16_t> source = interleaved_rows(bits);
        SmallPictureClip clip(bits, smaller_than_sensor);
        llrpSetBadPixelMode(clip.fixture.video(), 1);
        std::vector<uint16_t> out = source;
        applyLLRawProcObjectPreDualIsoFixes(clip.fixture.video(), out.data(), out.size() * sizeof(out[0]));
        ASSERT_EQ(1, clip.fixture.video()->llrawproc->playback_pre_dualiso_fix_completed);
        if (out != source)
        {
            std::fprintf(stderr, "bits=%d: sample 0 went in as %d and came back as %d\n", bits, source[0], out[0]);
        }
        ASSERT_TRUE(out == source);
    }
}

TEST(DualIsoAppliedOutcome, PreDualIsoFixesReturnTheClipsOwnBitDepth)
{
    assert_pre_dual_iso_fixes_return_the_input(false);
}

TEST(DualIsoAppliedOutcome, PreDualIsoFixesReturnTheClipsOwnBitDepthForASmallerPicture)
{
    assert_pre_dual_iso_fixes_return_the_input(true);
}

// A fix can end above white: here the pattern-noise fix lifts every 16th column, the saturated rows included. No sample may
// come back above what the clip's bit depth can hold, or the next lift would pass 14 bit.
TEST(DualIsoAppliedOutcome, PreDualIsoFixesKeepEverySampleInsideTheClipsOwnBitDepth)
{
    for (const int bits : { 10, 12 })
    {
        const int shift = 14 - bits;
        const int sample_max = (1 << bits) - 1;
        std::vector<uint16_t> source(static_cast<std::size_t>(kPicture) * kPicture);
        for (int y = 0; y < kPicture; ++y)
        {
            for (int x = 0; x < kPicture; ++x)
            {
                const int value = (y >= 24 && y < 32) ? sample_max : (3072 - (x % 16 == 5 ? 160 : 0)) >> shift;
                source[static_cast<std::size_t>(y) * kPicture + x] = static_cast<uint16_t>(value);
            }
        }
        SmallPictureClip clip(bits, false);
        llrpSetDualIsoMode(clip.fixture.video(), 0);
        clip.fixture.video()->llrawproc->diso_validity = DISO_INVALID;
        llrpSetPatternNoiseMode(clip.fixture.video(), 1);
        std::vector<uint16_t> out = source;
        applyLLRawProcObjectPreDualIsoFixes(clip.fixture.video(), out.data(), out.size() * sizeof(out[0]));
        ASSERT_TRUE(out[8u * kPicture + 21u] > source[8u * kPicture + 21u]);   // the fix worked on the dark columns
        const int highest = *std::max_element(out.begin(), out.end());
        if (highest > sample_max) std::fprintf(stderr, "bits=%d: highest sample %d, limit %d\n", bits, highest, sample_max);
        ASSERT_TRUE(highest <= sample_max);
    }
}

// R6. The whole reduced-size route on an uncompressed 12 bit clip that this test writes: 256x256 picture, 288x264 sensor area.
namespace
{

constexpr int kRoutePicture = 256;

template <typename Block>
void append_block(QByteArray & bytes, const Block & block)
{
    bytes.append(reinterpret_cast<const char *>(&block), static_cast<int>(sizeof block));
}

std::vector<uint16_t> route_rows(int bits = 12)
{
    // 12 bit, black 128. Dark rows 128 + 10..50, bright rows 128 + 80..400. Lifted twice, the brightest sample is
    // 528 * 16 = 8448, still a 14 bit number, so the bug reading is not cut off at white. 10 bit: a quarter of each.
    std::vector<uint16_t> rows(static_cast<std::size_t>(kRoutePicture) * kRoutePicture);
    for (int y = 0; y < kRoutePicture; ++y)
    {
        for (int x = 0; x < kRoutePicture; ++x)
        {
            const int signal = 10 + (40 * x) / (kRoutePicture - 1);
            rows[static_cast<std::size_t>(y) * kRoutePicture + x] =
                static_cast<uint16_t>((128 + ((y % 4 < 2) ? signal : 8 * signal)) >> (12 - bits));
        }
    }
    return rows;
}

bool write_route_clip(const QString & path, int bits = 12, bool smaller_than_sensor = true)
{
    const int sensor_width = smaller_than_sensor ? 288 : kRoutePicture;
    const int sensor_height = smaller_than_sensor ? 264 : kRoutePicture;
    mlv_file_hdr_t header = {};
    std::memcpy(header.fileMagic, "MLVI", 4);
    header.blockSize = sizeof header;
    std::memcpy(header.versionString, "v2.0", 4);
    header.fileCount = 1;
    header.videoClass = MLV_VIDEO_CLASS_RAW;
    header.videoFrameCount = 1;
    header.sourceFpsNom = 25000;
    header.sourceFpsDenom = 1000;

    mlv_rawi_hdr_t rawi = {};
    std::memcpy(rawi.blockType, "RAWI", 4);
    rawi.blockSize = sizeof rawi;
    rawi.timestamp = 1000;
    rawi.xRes = kRoutePicture;
    rawi.yRes = kRoutePicture;
    rawi.raw_info.api_version = 1;
    rawi.raw_info.width = sensor_width;
    rawi.raw_info.height = sensor_height;
    rawi.raw_info.pitch = sensor_width * bits / 8;
    rawi.raw_info.frame_size = sensor_width * sensor_height * bits / 8;
    rawi.raw_info.bits_per_pixel = bits;
    rawi.raw_info.black_level = 128 >> (12 - bits);
    rawi.raw_info.white_level = 3750 >> (12 - bits);
    rawi.raw_info.cfa_pattern = 0x02010100;
    rawi.raw_info.calibration_illuminant1 = 21;
    // The camera is unknown, so the colour matrix comes from here. All zero would be 0 / 0 and a white picture.
    const int32_t color_matrix[9] = { 6722, -635, -963, -4287, 12460, 2028, -908, 2162, 5668 };
    for (int i = 0; i < 9; ++i)
    {
        rawi.raw_info.color_matrix1[2 * i] = color_matrix[i];
        rawi.raw_info.color_matrix1[2 * i + 1] = 10000;
    }

    std::vector<uint16_t> rows = route_rows(bits);
    std::vector<uint16_t> packed(rows.size() * static_cast<std::size_t>(bits) / 16u);
    dng_pack_image_bits(packed.data(), rows.data(), kRoutePicture, kRoutePicture, static_cast<uint32_t>(bits), 0);
    mlv_vidf_hdr_t vidf = {};
    std::memcpy(vidf.blockType, "VIDF", 4);
    vidf.blockSize = static_cast<uint32_t>(sizeof vidf + packed.size() * sizeof(packed[0]));
    vidf.timestamp = 2000;

    QByteArray bytes;
    append_block(bytes, header);
    append_block(bytes, rawi);
    append_block(bytes, vidf);
    bytes.append(reinterpret_cast<const char *>(packed.data()), static_cast<int>(packed.size() * sizeof(packed[0])));
    QFile file(path);
    return file.open(QIODevice::WriteOnly) && file.write(bytes) == bytes.size();
}

// The mean of the finished 16 bit picture at `scale`, bad-pixel fix on or off.
double route_mean(const QString & path, int scale, bool fix)
{
    MlvPipelineFixture fixture;
    QString error_message;
    ASSERT_TRUE(fixture.openClipFile(path, &error_message));
    mlvObject_t * video = fixture.video();
    std::vector<uint16_t> decoded(static_cast<std::size_t>(kRoutePicture) * kRoutePicture);
    ASSERT_EQ(0, getMlvRawFrameUint16(video, 0, decoded.data()));
    ASSERT_TRUE(decoded == route_rows());

    llrpSetFixRawMode(video, 1);
    video->llrawproc->diso_validity = DISO_VALID;
    video->llrawproc->diso1 = 100;
    video->llrawproc->diso2 = 800;
    video->llrawproc->diso_auto_correction = -1;
    video->llrawproc->diso_ev_correction = 1;
    video->llrawproc->diso_black_delta = -1;
    llrpSetDualIsoMode(video, 1);
    llrpSetDualIsoInterpolationMethod(video, 1);
    llrpSetFocusPixelMode(video, 0);
    llrpSetVerticalStripeMode(video, 0);
    llrpSetPatternNoiseMode(video, 0);
    llrpSetBadPixelMode(video, fix ? 1 : 0);
    ASSERT_TRUE(llrpHQDualIso(video));

    const std::vector<uint16_t> frame = fixture.renderFrame16Scaled(0, 1, scale);
    // The pre-recon route ran: x2 is path 4 and x4 is path 3, and with the fix on the fixes ran ahead of the shrink.
    if (mlv_phase4bv2_last_path_taken() != (scale == 2 ? 4 : 3))
    {
        std::fprintf(stderr, "scale=%d fix=%d path=%d reason=%s\n", scale, fix ? 1 : 0, mlv_phase4bv2_last_path_taken(),
                     mlv_phase4bv2_last_fallback_reason());
    }
    ASSERT_EQ(scale == 2 ? 4 : 3, mlv_phase4bv2_last_path_taken());
    ASSERT_EQ(fix ? 1 : 0, video->llrawproc->playback_pre_dualiso_fix_completed);
    ASSERT_EQ(static_cast<std::size_t>(kRoutePicture / scale) * (kRoutePicture / scale) * 3u, frame.size());
    double sum = 0.0;
    for (const uint16_t value : frame) sum += value;
    return sum / static_cast<double>(frame.size());
}

} // namespace

TEST(DualIsoAppliedOutcome, ReducedSizeRouteIsAsBrightWithARawFixThatFindsNothing)
{
    // The fix finds nothing on this ramp, so the right reading is 1 time the picture without the fix. The bug lifts the
    // samples a second time, 4 times for 12 bit, black included: light 4 * (512 + s) - 512 = 1536 + 4 s in place of s, so
    // more than 4 times the light. The default tone curve is no steeper than a gamma of 3.15, so a picture with 4 times the
    // light has at least 4^(1/3.15) = 1.55 times the value. The limit of 1.10 lies between 1.00 and 1.55.
    constexpr double kLimit = 1.10;
    ScopedPlaybackPathTestState path_state(ScopedPlaybackPathTestState::Processed8PrefetchPolicy::Disabled);
    playbackPathTestSetEnv("MLVAPP_DISABLE_QUARTERRES_X2_PREVIEW", "1");   // x2: the same route with and without the fix
    playbackPathTestResetEnvCaches();
    mlvSetPlaybackAggressivePreviewMode(0);

    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString path = dir.filePath(QStringLiteral("route.testclip"));
    ASSERT_TRUE(write_route_clip(path));
    for (const int scale : { 2, 4 })
    {
        const double without_fix = route_mean(path, scale, false);
        const double with_fix = route_mean(path, scale, true);
        const double ratio = with_fix / without_fix;
        std::fprintf(stderr, "scale=%d mean without fix=%.1f with fix=%.1f ratio=%.3f\n", scale, without_fix, with_fix, ratio);
        ASSERT_TRUE(without_fix > 0.0);
        ASSERT_TRUE(without_fix < 65535.0 / 1.55);   // room for the bug reading: a white picture could not show it
        ASSERT_TRUE(ratio < kLimit);
        ASSERT_TRUE(ratio > 1.0 / kLimit);
    }
}

// Round r2, A. A run that ends in the clip's own bit depth also ends at the clip's own levels: the samples and the levels go up
// to 14 bit together and come back together.
namespace
{

struct Levels { int bits, black, white; };

// What the thread's last run reports and what the clip object holds afterwards must both be `expected`.
void assert_levels(const char * where, mlvObject_t * video, const Levels & expected)
{
    Levels last = {};
    ASSERT_EQ(1, llrpLastOutputLevelsForCurrentThread(video, &last.bits, &last.black, &last.white));
    const Levels held = { video->llrawproc->dng_bit_depth, video->llrawproc->dng_black_level, video->llrawproc->dng_white_level };
    for (const Levels & levels : { last, held })
    {
        if (levels.bits != expected.bits || levels.black != expected.black || levels.white != expected.white)
        {
            std::fprintf(stderr, "%s: levels %d/%d/%d, expected %d/%d/%d\n", where, levels.bits, levels.black, levels.white,
                         expected.bits, expected.black, expected.white);
        }
        ASSERT_EQ(expected.bits, levels.bits);
        ASSERT_EQ(expected.black, levels.black);
        ASSERT_EQ(expected.white, levels.white);
    }
}

std::string clip_label(int bits, bool smaller, bool with_dims)
{
    return "bits=" + std::to_string(bits) + (smaller ? " cropped" : " full size") + (with_dims ? " with_dims" : "");
}

} // namespace

TEST(DualIsoAppliedOutcome, RunWithoutAMergeEndsAtTheClipsOwnLevelsBelow14Bit)
{
    for (const int bits : { 10, 12 })
    {
        for (const bool smaller : { true, false })
        {
            for (const bool with_dims : { false, true })
            {
                const std::vector<uint16_t> source = interleaved_rows(bits);
                SmallPictureClip clip(bits, smaller);
                mlvObject_t * video = clip.fixture.video();
                llrpSetDualIsoMode(video, 0);
                std::vector<uint16_t> out;
                run_dual_iso_outcome(clip.fixture, with_dims, source, out);
                ASSERT_TRUE(out == source);
                assert_levels(clip_label(bits, smaller, with_dims).c_str(), video,
                              { bits, 2048 >> (14 - bits), 15000 >> (14 - bits) });
            }
        }
    }
}

// The full mode is on, but the clip has no Dual ISO data, so there is no merge and nothing stays at 14 bit.
TEST(DualIsoAppliedOutcome, FullModeOnAClipWithoutDualIsoDataReturnsTheInputBelow14Bit)
{
    for (const int bits : { 10, 12 })
    {
        for (const bool smaller : { true, false })
        {
            for (const bool with_dims : { false, true })
            {
                const std::vector<uint16_t> source = interleaved_rows(bits);
                SmallPictureClip clip(bits, smaller);
                mlvObject_t * video = clip.fixture.video();
                llrpSetDualIsoMode(video, 1);
                video->llrawproc->diso_validity = DISO_INVALID;
                std::vector<uint16_t> out;
                run_dual_iso_outcome(clip.fixture, with_dims, source, out);
                const std::string label = clip_label(bits, smaller, with_dims);
                if (out != source) std::fprintf(stderr, "%s: sample 0 was %d, is %d\n", label.c_str(), source[0], out[0]);
                ASSERT_TRUE(out == source);
                assert_levels(label.c_str(), video, { bits, 2048 >> (14 - bits), 15000 >> (14 - bits) });
            }
        }
    }
}

// The preview mode stretches a restricted lossless range: 14 bit 2048..4092 becomes 2048..16352, so 12 bit 512..4088. These
// levels, not the clip's 512..1023, belong to the samples of this run.
TEST(DualIsoAppliedOutcome, PreviewModeKeepsTheStretchedRangeInTheClipsOwnBitDepth)
{
    std::vector<uint16_t> source = interleaved_rows(12);
    for (uint16_t & sample : source) sample = static_cast<uint16_t>(std::min(1023, 512 + (sample - 512) / 5));
    SmallPictureClip clip(12, true);
    mlvObject_t * video = clip.fixture.video();
    video->MLVI.videoClass |= MLV_VIDEO_CLASS_FLAG_LJ92;
    video->RAWI.raw_info.white_level = 1023;
    llrpResetDngBWLevels(video);
    llrpSetDualIsoMode(video, 2);
    std::vector<uint16_t> out;
    run_dual_iso_outcome(clip.fixture, false, source, out);
    ASSERT_TRUE(*std::max_element(out.begin(), out.end()) <= 4095);
    assert_levels("preview", video, { 12, 512, 4088 });
}

// The file that a CinemaDNG export writes: tags 258, 50714 and 50717 are the clip's, and its strip holds the clip's samples.
TEST(DualIsoAppliedOutcome, DngExportBelow14BitHasTheBitDepthAndTheLevelsOfItsSamples)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    int wrong = 0;
    for (const int bits : { 10, 12 })
    {
        const std::vector<uint16_t> source = route_rows(bits);
        for (const bool smaller : { true, false })
        {
            const QString clip_path = dir.filePath(QStringLiteral("levels-%1-%2.testclip").arg(bits).arg(smaller ? 1 : 0));
            ASSERT_TRUE(write_route_clip(clip_path, bits, smaller));
            for (const bool full_mode_without_data : { false, true })
            {
                for (const int raw_state : { UNCOMPRESSED_RAW, COMPRESSED_RAW })
                {
                    MlvPipelineFixture fixture;
                    QString error_message;
                    ASSERT_TRUE(fixture.openClipFile(clip_path, &error_message));
                    mlvObject_t * video = fixture.video();
                    llrpSetFixRawMode(video, 1);
                    video->llrawproc->diso_validity = DISO_INVALID;
                    llrpSetDualIsoMode(video, full_mode_without_data ? 1 : 0);
                    llrpSetFocusPixelMode(video, 0);
                    llrpSetBadPixelMode(video, 0);
                    llrpSetVerticalStripeMode(video, 0);
                    llrpSetPatternNoiseMode(video, 0);
                    // The DNG reader refuses a file without a camera name, a white balance or an ISO value.
                    std::memcpy(video->IDNT.cameraName, "Test Camera", sizeof "Test Camera");
                    video->WBAL.wb_mode = 6;   // WB_CUSTOM: the gains are the white balance
                    video->WBAL.wbgain_r = video->WBAL.wbgain_g = video->WBAL.wbgain_b = 1024;
                    video->EXPO.isoValue = 100;

                    QByteArray dng_path = dir.filePath(QStringLiteral("frame.dng")).toLocal8Bit();
                    int32_t par[4] = { 1, 1, 1, 1 };
                    dngObject_t * dng = initDngObject(video, raw_state, 25.0, par);
                    ASSERT_TRUE(dng != nullptr);
                    const int saved = saveDngFrame(video, dng, 0, dng_path.data(), nullptr);
                    freeDngObject(dng);
                    ASSERT_EQ(0, saved);

                    dng_frame_info_t info = {};
                    ASSERT_EQ(0, dng_reader_parse_file(dng_path.constData(), &info));
                    ASSERT_EQ(static_cast<uint32_t>(kRoutePicture), info.width);
                    ASSERT_EQ(static_cast<uint32_t>(kRoutePicture), info.height);
                    QFile file(QString::fromLocal8Bit(dng_path));
                    ASSERT_TRUE(file.open(QIODevice::ReadOnly));
                    ASSERT_TRUE(file.seek(static_cast<qint64>(info.strip_offset)));
                    const QByteArray strip = file.read(static_cast<qint64>(info.strip_byte_count));
                    // the strip is read at the clip's bit depth: that is how it was packed
                    dng_frame_info_t own = info;
                    own.bits_per_sample = static_cast<uint16_t>(bits);
                    std::vector<uint16_t> decoded(source.size());
                    const int read = dng_reader_decode_strip(&own, reinterpret_cast<const uint8_t *>(strip.constData()),
                                                             static_cast<std::size_t>(strip.size()), decoded.data());
                    const bool samples_ok = read == 0 && decoded == source;
                    const int black = 128 >> (12 - bits);
                    const int white = 3750 >> (12 - bits);
                    if (info.bits_per_sample != bits || info.black_level != black || info.white_level != white || !samples_ok)
                    {
                        ++wrong;
                        std::fprintf(stderr, "bits=%d %s %s full mode=%d: tags 258=%d 50714=%d 50717=%d, expected %d %d %d; "
                                     "samples %s\n", bits, smaller ? "cropped" : "full size",
                                     raw_state == COMPRESSED_RAW ? "compressed" : "uncompressed", full_mode_without_data ? 1 : 0,
                                     info.bits_per_sample, info.black_level, info.white_level, bits, black, white,
                                     samples_ok ? "equal" : "differ");
                    }
                }
            }
        }
    }
    ASSERT_EQ(0, wrong);
}

// Round r3, point 3. A folder of 12 bit DNG files and a 12 bit McRAW file, both without a sensor size in the header, exported
// again with a forced merge and without one.
namespace
{

// One frame of route_rows() in the older McRAW layout: 16 even and 16 odd samples in turn, each group with a head that says
// 16 bit big endian, reference 0.
bool write_route_mcraw(const QString & path)
{
    const std::vector<uint16_t> rows = route_rows();
    QByteArray frame;
    for (std::size_t start = 0; start < rows.size(); start += 32)
    {
        for (std::size_t odd = 0; odd < 2; ++odd)
        {
            frame.append('\xf0').append('\x00');
            for (std::size_t x = odd; x < 32; x += 2)
                frame.append(static_cast<char>(rows[start + x] >> 8)).append(static_cast<char>(rows[start + x] & 0xff));
        }
    }
    frame.append(QByteArray(4, '\x00'));
    const QByteArray file_data = R"({"whiteLevel":3750,"blackLevel":128,"sensorArrangement":"rggb"})";
    const QByteArray frame_data = R"({"width":256,"height":256,"pixelFormat":"raw16","compressionType":6,"iso":100})";
    mr_hdr_t header = {};
    std::memcpy(header.ident, MCRAW_CONTAINER_ID, 7);
    header.version = MCRAW_CONTAINER_VERSION;
    QByteArray bytes;
    append_block(bytes, header);
    append_block(bytes, mr_item_t{ METADATA, static_cast<uint32_t>(file_data.size()) });
    bytes += file_data;
    const mr_buffer_offset_t entry = { static_cast<int64_t>(bytes.size()), 0 };
    append_block(bytes, mr_item_t{ BUFFER, static_cast<uint32_t>(frame.size()) });
    bytes += frame;
    append_block(bytes, mr_item_t{ METADATA, static_cast<uint32_t>(frame_data.size()) });
    bytes += frame_data;
    const int64_t index = bytes.size();
    append_block(bytes, entry);
    append_block(bytes, mr_item_t{ BUFFER_INDEX, sizeof(mr_buffer_index_t) });
    append_block(bytes, mr_buffer_index_t{ static_cast<int32_t>(MCRAW_INDEX_MAGIC_NUMBER), 1, index });
    QFile file(path);
    return file.open(QIODevice::WriteOnly) && file.write(bytes) == bytes.size();
}

using VideoPtr = std::unique_ptr<mlvObject_t, decltype(&freeMlvObject)>;

VideoPtr open_reexport_clip(const QString & path, bool folder, bool merge)
{
    VideoPtr video(initMlvObject(), freeMlvObject);
    disableMlvCaching(video.get());
    QByteArray name = path.toLocal8Bit();
    char error[1024] = {};
    const int opened = folder ? openDngFolderClip(video.get(), name.data(), MLV_OPEN_FULL, error)
                              : openMcrawClip(video.get(), name.data(), MLV_OPEN_FULL, error);
    if (opened != MLV_ERR_NONE) std::fprintf(stderr, "%s\n", error);
    ASSERT_EQ(static_cast<int>(MLV_ERR_NONE), opened);
    ASSERT_EQ(12, static_cast<int>(getMlvBitdepth(video.get())));
    std::memcpy(video->IDNT.cameraName, "Test Camera", sizeof "Test Camera");
    llrpSetFixRawMode(video.get(), 1);
    llrpSetFocusPixelMode(video.get(), 0);
    llrpSetBadPixelMode(video.get(), 0);
    llrpSetVerticalStripeMode(video.get(), 0);
    llrpSetPatternNoiseMode(video.get(), 0);
    llrpSetDualIsoMode(video.get(), merge ? 1 : 0);
    if (merge)
    {
        llrpSetDualIsoValidity(video.get(), 1);   // the user's "force" switch
        llrpSetDualIsoInterpolationMethod(video.get(), 1);
        video->llrawproc->diso1 = 100;
        video->llrawproc->diso2 = 800;
        video->llrawproc->diso_auto_correction = -1;
        video->llrawproc->diso_ev_correction = 1;
        video->llrawproc->diso_black_delta = -1;
    }
    return video;
}

// Saves frame 0 and reads it back; the strip is read at the bit depth `bits`. False = the strip is not `bits` wide.
bool export_and_read(mlvObject_t * video, int raw_state, const QString & path, int bits, dng_frame_info_t & info,
                     std::vector<uint16_t> & samples)
{
    QByteArray name = path.toLocal8Bit();
    int32_t par[4] = { 1, 1, 1, 1 };
    dngObject_t * dng = initDngObject(video, raw_state, 25.0, par);
    ASSERT_TRUE(dng != nullptr);
    const int saved = saveDngFrame(video, dng, 0, name.data(), nullptr);
    freeDngObject(dng);
    ASSERT_EQ(0, saved);
    ASSERT_EQ(0, dng_reader_parse_file(name.constData(), &info));
    QFile file(path);
    ASSERT_TRUE(file.open(QIODevice::ReadOnly));
    ASSERT_TRUE(file.seek(static_cast<qint64>(info.strip_offset)));
    const QByteArray strip = file.read(static_cast<qint64>(info.strip_byte_count));
    samples.assign(static_cast<std::size_t>(kRoutePicture) * kRoutePicture, 0);
    if (raw_state == UNCOMPRESSED_RAW && strip.size() != static_cast<qint64>(samples.size()) * bits / 8) return false;
    if (raw_state == UNCOMPRESSED_RAW && bits == 16)
    {
        // TIFF stores 16 bit samples in the byte order of the file, here "II". dng_reader_decode_strip() swaps them whatever the
        // header says, so they are read here directly.
        ASSERT_TRUE(file.seek(0));
        ASSERT_TRUE(file.read(2) == QByteArray("II"));
        const auto * bytes = reinterpret_cast<const uint8_t *>(strip.constData());
        for (std::size_t i = 0; i < samples.size(); ++i)
            samples[i] = static_cast<uint16_t>(bytes[2 * i] | (bytes[2 * i + 1] << 8));
        return true;
    }
    dng_frame_info_t own = info;
    own.bits_per_sample = static_cast<uint16_t>(bits);
    return dng_reader_decode_strip(&own, reinterpret_cast<const uint8_t *>(strip.constData()),
                                   static_cast<std::size_t>(strip.size()), samples.data()) == 0;
}

} // namespace

TEST(DualIsoAppliedOutcome, ReexportOfADngFolderAndOfMcrawTakesStripAndTagsFromTheSameRun)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString folder_path = dir.filePath(QStringLiteral("folder"));
    ASSERT_TRUE(QDir().mkpath(folder_path));
    const QString mcraw_path = dir.filePath(QStringLiteral("route.mcraw"));
    ASSERT_TRUE(write_route_mcraw(mcraw_path));
    dng_frame_info_t info = {};
    std::vector<uint16_t> samples;
    {
        const QString clip_path = dir.filePath(QStringLiteral("source.testclip"));
        ASSERT_TRUE(write_route_clip(clip_path));
        MlvPipelineFixture fixture;
        QString error_message;
        ASSERT_TRUE(fixture.openClipFile(clip_path, &error_message));
        mlvObject_t * video = fixture.video();
        std::memcpy(video->IDNT.cameraName, "Test Camera", sizeof "Test Camera");
        video->WBAL.wb_mode = 6;
        video->WBAL.wbgain_r = video->WBAL.wbgain_g = video->WBAL.wbgain_b = 1024;
        video->EXPO.isoValue = 100;
        llrpSetFixRawMode(video, 0);
        ASSERT_TRUE(export_and_read(video, UNCOMPRESSED_RAW, folder_path + QStringLiteral("/frame_000000.dng"), 12, info, samples));
        ASSERT_TRUE(samples == route_rows());
    }

    int wrong = 0;
    int not_merged = 0;
    for (const bool folder : { true, false })
    {
        for (const bool merge : { false, true })
        {
            // The finished run: its samples and its levels are what the file must hold.
            const VideoPtr reference = open_reexport_clip(folder ? folder_path : mcraw_path, folder, merge);
            std::vector<uint16_t> expected(static_cast<std::size_t>(kRoutePicture) * kRoutePicture);
            ASSERT_EQ(0, getMlvRawFrameUint16(reference.get(), 0, expected.data()));
            ASSERT_TRUE(expected == route_rows());
            llrpResetLastRunTimingForCurrentThread();
            applyLLRawProcObject(reference.get(), expected.data(), expected.size() * sizeof(expected[0]));
            const bool merged = llrpGetLastDualIsoOutcome() == LLRP_DUAL_ISO_OUTCOME_APPLIED;
            Levels run = {};
            // A run that reports no levels (the merge base refuses these clips) leaves the clip's own.
            if (!llrpLastOutputLevelsForCurrentThread(reference.get(), &run.bits, &run.black, &run.white)) run = { 12, 128, 3750 };
            if (merged != merge) ++not_merged;
            if (!merge) ASSERT_TRUE(expected == route_rows());
            ASSERT_EQ(merged ? 16 : 12, run.bits);

            for (const int raw_state : { UNCOMPRESSED_RAW, COMPRESSED_RAW })
            {
                const VideoPtr video = open_reexport_clip(folder ? folder_path : mcraw_path, folder, merge);
                const bool readable = export_and_read(video.get(), raw_state, dir.filePath(QStringLiteral("again.dng")), run.bits,
                                                      info, samples);
                const bool samples_ok = readable && samples == expected;
                const bool tags_ok = info.bits_per_sample == run.bits && info.black_level == run.black && info.white_level == run.white;
                if (!samples_ok || !tags_ok) ++wrong;
                std::fprintf(stderr, "%s %s forced merge=%d applied=%d: tags 258=%d 50714=%d 50717=%d, the run %d %d %d; strip %llu "
                             "bytes, samples %s\n", folder ? "folder" : "mcraw",
                             raw_state == COMPRESSED_RAW ? "compressed" : "uncompressed", merge ? 1 : 0, merged ? 1 : 0,
                             info.bits_per_sample, info.black_level, info.white_level, run.bits, run.black, run.white,
                             static_cast<unsigned long long>(info.strip_byte_count), samples_ok ? "equal" : "differ");
            }
        }
    }
    ASSERT_EQ(0, wrong);
    ASSERT_EQ(0, not_merged);
}

// The scaled entry refuses a dark frame of another size. A refused frame is still the caller's, so it goes back as it came.
TEST(DualIsoAppliedOutcome, RefusedDarkFrameSizeReturnsTheInputBelow14Bit)
{
    for (const int bits : { 10, 12 })
    {
        const std::vector<uint16_t> source = interleaved_rows(bits);
        SmallPictureClip clip(bits, false);
        llrawprocObject_t * raw = clip.fixture.video()->llrawproc;
        raw->dark_frame_size = 64;
        raw->dark_frame_data = static_cast<uint16_t *>(std::calloc(raw->dark_frame_size + 4u, 1));   // freed with the clip
        ASSERT_TRUE(raw->dark_frame_data != nullptr);
        raw->dark_frame_hdr.bits_per_pixel = static_cast<uint32_t>(bits);
        raw->dark_frame_loaded_mode = 2;   // DF_INT (darkframe.h)
        raw->dark_frame = 2;
        raw->dark_frame_version++;
        std::vector<uint16_t> out;
        int rc = -1;
        run_dual_iso_outcome(clip.fixture, true, source, out, &rc);
        ASSERT_EQ(0, rc);
        if (out != source) std::fprintf(stderr, "bits=%d: sample 0 was %d, is %d\n", bits, source[0], out[0]);
        ASSERT_TRUE(out == source);
    }
}

// sol 9. The raw fixes are switched off between the lift and the second look at the switch: the frame goes back as it came.
// The test holds the lock that the run needs for its second look, so the order does not depend on time.
TEST(DualIsoAppliedOutcome, RawFixSwitchedOffDuringTheRunReturnsTheInputBelow14Bit)
{
    for (const int bits : { 10, 12 })
    {
        for (const bool with_dims : { false, true })
        {
            const std::vector<uint16_t> source = interleaved_rows(bits);
            SmallPictureClip clip(bits, false);
            mlvObject_t * video = clip.fixture.video();
            std::vector<uint16_t> out = source;
            std::vector<uint16_t> lifted = source;
            for (uint16_t & sample : lifted) sample = static_cast<uint16_t>(sample << (14 - bits));
            const std::size_t bytes = out.size() * sizeof(out[0]);
            llrawprocWorkerState_t worker;   // the run's own, so that it takes no lock before the lift
            llrpInitWorkerState(&worker);
            pthread_mutex_lock(&video->llrawproc_mutex);
            std::thread run([&] {
                if (with_dims)
                    applyLLRawProcObjectWorker_with_dims(video, out.data(), bytes, kPicture, kPicture, &worker, 0);
                else
                    applyLLRawProcObjectWorker(video, out.data(), bytes, &worker, 0);
            });
            // The run stops at the lock. The last sample is lifted last or by another thread of the lift, so all are looked at.
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);   // a bound for a hang only
            const auto all_lifted = [&] {
                for (std::size_t i = 0; i < out.size(); ++i)
                    if (__atomic_load_n(&out[i], __ATOMIC_ACQUIRE) != lifted[i]) return false;
                return true;
            };
            bool seen = all_lifted();
            while (!seen && std::chrono::steady_clock::now() < deadline)
            {
                std::this_thread::yield();
                seen = all_lifted();
            }
            video->llrawproc->fix_raw = 0;
            pthread_mutex_unlock(&video->llrawproc_mutex);
            run.join();
            llrpFreeWorkerState(&worker);
            ASSERT_TRUE(seen);
            if (out != source)
                std::fprintf(stderr, "bits=%d with_dims=%d: sample 0 was %d, is %d\n", bits, with_dims ? 1 : 0, source[0], out[0]);
            ASSERT_TRUE(out == source);
        }
    }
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
