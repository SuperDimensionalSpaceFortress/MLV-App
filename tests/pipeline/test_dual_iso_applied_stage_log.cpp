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

// The first-open seam of StageTiming.h, so it is defined before any include. NULL except in the child that forces the race.
static void (*g_beforeStageTimingOpenHook)() = nullptr;
#define MLV_STAGE_TIMING_BEFORE_OPEN_FOR_TEST() \
    do { if (g_beforeStageTimingOpenHook) g_beforeStageTimingOpenHook(); } while (0)

#include "../common/minitest.h"

#include "mlv_pipeline_fixture.h"

#include "../../src/debug/StageTiming.h"
#include "../../src/mlv/llrawproc/llrawproc.h"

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
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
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
                  const QString & childTest = QStringLiteral("DualIsoAppliedStageLog.ChildRendersUnderTheReExec"))
{
    QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
    env.remove(QStringLiteral("MLVAPP_STAGE_TIMING"));
    env.remove(QStringLiteral("MLVAPP_STAGE_TIMING_FILE"));
    env.insert(QString::fromLatin1(kChildModeVar), mode);
    env.insert(QStringLiteral("MLVAPP_STAGE_TIMING_FILE"), timingFile);
    if (timingOn) env.insert(QStringLiteral("MLVAPP_STAGE_TIMING"), QStringLiteral("1"));

    QProcess child;
    child.setProcessEnvironment(env);
    child.setProcessChannelMode(QProcess::MergedChannels);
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

// CI-FLAKE-STAGE-TIMING-RECORD-INTERLEAVE-1: a process has ONE stage-timing stream. With two append handles on the log, one
// handle's write can land over the other's: on Windows an append is a seek to the end and then a write, under a lock each
// handle has for itself. Two handles came from two translation units (each had its own function-local static) and from two
// threads that both found no stream open. Each way has its own test, and neither depends on timing.
namespace
{

// Runs `childTest` in `mode` with timing on and compares the log's whole text with the `expected` lines. The child runs
// `childTest` alone, so it never gets back here.
void assertChildWritesExactly(const QString & mode, const QString & childTest, const QStringList & expected,
                              const QString & logName = QStringLiteral("stage-timing.log"))
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString file = dir.filePath(logName);
    const ChildRun run = runChild(mode, file, true, childTest);
    if (run.exitCode != 0) std::cerr << run.output.toStdString() << "\n";
    ASSERT_TRUE(run.finished);
    ASSERT_EQ(0, run.exitCode);
    ASSERT_TRUE(run.output.contains(QStringLiteral("[PASS] ") + childTest));

    QFile log(file);
    ASSERT_TRUE(log.open(QIODevice::ReadOnly | QIODevice::Text));
    const QString text = QString::fromUtf8(log.readAll());
    const QString expectedText = expected.join(QLatin1Char('\n')) + QLatin1Char('\n');
    if (text != expectedText) std::cerr << "stage log:\n" << text.toStdString() << "expected:\n" << expectedText.toStdString();
    ASSERT_TRUE(text == expectedText);
}

struct FirstOpenGate
{
    std::mutex m;
    std::condition_variable cv;
    int arrived = 0;
    int returned = 0;
    FILE * streams[2] = { nullptr, nullptr };   // in the order the threads returned
    void (*beforeSecondOpens)() = nullptr;
    bool timedOut = false;
};

FirstOpenGate g_firstOpenGate;

// Both threads get here with no stream open. The second to arrive goes on only once the first has its stream, so the
// second opens after the first one's stream is in use. The bounds are deadlock guards only.
void holdBothFirstOpens()
{
    FirstOpenGate & gate = g_firstOpenGate;
    std::unique_lock<std::mutex> lock(gate.m);
    const int order = ++gate.arrived;
    gate.cv.notify_all();
    if (!gate.cv.wait_for(lock, std::chrono::seconds(30), [&gate] { return gate.arrived >= 2; })) gate.timedOut = true;
    if (order < 2) return;
    if (!gate.cv.wait_for(lock, std::chrono::seconds(30), [&gate] { return gate.returned >= 1; })) gate.timedOut = true;
    if (gate.beforeSecondOpens) gate.beforeSecondOpens();
}

// Two threads ask for the stream through the hold above; g_firstOpenGate then has what each one got. Asserts nothing.
void raceTheFirstOpen(void (*beforeSecondOpens)())
{
    g_firstOpenGate.beforeSecondOpens = beforeSecondOpens;
    g_beforeStageTimingOpenHook = holdBothFirstOpens;
    const auto openStream = [] {
        FILE * const stream = mlv_stage_timing_stream();
        {
            std::lock_guard<std::mutex> lock(g_firstOpenGate.m);
            g_firstOpenGate.streams[g_firstOpenGate.returned++] = stream;
        }
        g_firstOpenGate.cv.notify_all();
    };
    std::thread one(openStream);
    std::thread two(openStream);
    one.join();
    two.join();
    g_beforeStageTimingOpenHook = nullptr;
}

void makeTheLogsFolder()
{
    QDir().mkpath(QFileInfo(qEnvironmentVariable("MLVAPP_STAGE_TIMING_FILE")).path());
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

    raceTheFirstOpen(nullptr);
    FILE * const * const streams = g_firstOpenGate.streams;
    ASSERT_EQ(2, g_firstOpenGate.arrived);   // both threads found no stream open
    ASSERT_FALSE(g_firstOpenGate.timedOut);
    ASSERT_TRUE(streams[0]!= nullptr && streams[0] != stderr);
    ASSERT_TRUE(streams[1] != nullptr && streams[1] != stderr);
    if (streams[0] != streams[1]) std::cerr << "two streams are open on the log: the threads got different FILE pointers\n";
    ASSERT_TRUE(streams[0] == streams[1]);

    for (int i = 0; i < 2; ++i) {
        std::fprintf(streams[i], "[mlv-stage-timing] frame=%d stage=test_race ms=1.000\n", i);
        std::fflush(streams[i]);
    }
}

TEST(DualIsoAppliedStageLog, ThreadsThatRaceTheFirstOpenShareOneStream)
{
    assertChildWritesExactly(
        QStringLiteral("first_open_race"),
        QStringLiteral("DualIsoAppliedStageLog.ChildRacesTheFirstOpenUnderTheReExec"),
        { QStringLiteral("[mlv-stage-timing] frame=0 stage=test_race ms=1.000"),
          QStringLiteral("[mlv-stage-timing] frame=1 stage=test_race ms=1.000") });
}

// Runs only under the re-exec below (the mode variable unset is a no-op pass).
TEST(DualIsoAppliedStageLog, ChildOpensTheLogAfterAFailedOpenUnderTheReExec)
{
    if (qgetenv(kChildModeVar) != "late_log") return;
    ASSERT_TRUE(mlv_stage_timing_enabled());

    // The first thread cannot open the log (its folder is missing). The folder is there before the second one opens.
    raceTheFirstOpen(makeTheLogsFolder);
    FILE * const * const streams = g_firstOpenGate.streams;
    ASSERT_EQ(2, g_firstOpenGate.arrived);
    ASSERT_FALSE(g_firstOpenGate.timedOut);
    ASSERT_TRUE(streams[0] == stderr);
    if (streams[1] == stderr) std::cerr << "the log opens now, but the failed open left stderr as the stream\n";
    ASSERT_TRUE(streams[1] != nullptr && streams[1] != stderr);
    ASSERT_TRUE(mlv_stage_timing_stream() == streams[1]);

    std::fprintf(streams[1], "[mlv-stage-timing] frame=3 stage=test_late ms=1.000\n");
    std::fflush(streams[1]);
    mlvNoteLlrawprocStageGroupForTest(5, 4.0, 2.0, LLRP_DUAL_ISO_OUTCOME_APPLIED, 0);   // another unit, the same log
}

// (adversary 7ec37874:A1) A log that does not open yet must not send the rest of the process's records to stderr.
TEST(DualIsoAppliedStageLog, LogThatOpensLateGetsEveryLaterRecord)
{
    assertChildWritesExactly(
        QStringLiteral("late_log"),
        QStringLiteral("DualIsoAppliedStageLog.ChildOpensTheLogAfterAFailedOpenUnderTheReExec"),
        { QStringLiteral("[mlv-stage-timing] frame=3 stage=test_late ms=1.000"),
          QStringLiteral("[mlv-stage-timing] frame=5 stage=llrawproc ms=4.000"),
          QStringLiteral("[mlv-stage-timing] frame=5 stage=llrawproc_dual_iso ms=2.000"),
          QStringLiteral("[mlv-stage-timing] frame=5 stage=llrawproc_dual_iso_applied ms=0.000") },
        QStringLiteral("not-there-yet/stage-timing.log"));
}
