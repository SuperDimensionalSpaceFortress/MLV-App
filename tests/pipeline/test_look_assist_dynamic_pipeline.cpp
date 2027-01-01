#include "../common/minitest.h"
#include "../common/repo_paths.h"

#include "../../platform/qt/DynamicLookAssistSampler.h"
#include "../../platform/qt/DualIsoPatternMapping.h"
#include "../../platform/qt/ReceiptSettings.h"
#include "../../src/batch/CdngSequenceExport.h"
#include "../../src/batch/LookAssistAnalysis.h"
#include "../../src/batch/ReceiptApplier.h"
#include "../../src/dng/dng_reader.h"
#include "../../src/mlv_include.h"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QObject>
#include <QTemporaryDir>

#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <cstdint>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <system_error>
#include <thread>
#include <vector>

using namespace lookassist;

TEST(LookAssistDynamicPipeline, DynamicMeterPreservesColorForNeutralPatchSelection)
{
    const LookAssistKeyframe anchor{89, 380, 6330, -12};
    const auto meter = ReceiptApplier::dynamicLookAssistMeterSettings(anchor);
    ASSERT_TRUE(meter.flags & MLV_PROCESSED_THUMBNAIL_DISPLAY_LEVELS);
    ASSERT_TRUE(meter.flags & MLV_PROCESSED_THUMBNAIL_APPLY_WHITE_BALANCE);
    ASSERT_EQ(6330, meter.white_balance_kelvin);
    ASSERT_TRUE(std::abs(meter.white_balance_tint + 1.2) < 1e-6);
    ASSERT_TRUE(meter.flags & MLV_PROCESSED_THUMBNAIL_APPLY_VIBRANCE);
    // Zero in processing space destroys the chroma needed to reject colored patches.
    ASSERT_EQ(1.0, meter.vibrance);
}

TEST(LookAssistDynamicPipeline, PrivateDecoderRejectsDifferentLinearisation)
{
    auto mock = std::make_unique<mlvObject_t>();
    const auto absent = DynamicLookAssistSampler::linearisationId(mock.get());
    ASSERT_FALSE(absent.isEmpty());
    std::vector<uint16_t> table(MLV_LINEARISE_LUT_ENTRIES, 0);
    mock->linearise_lut = table.data();
    const auto zero = DynamicLookAssistSampler::linearisationId(mock.get());
    ASSERT_TRUE(absent != zero);
    table.back() = 123;
    const auto changed = DynamicLookAssistSampler::linearisationId(mock.get());
    ASSERT_TRUE(zero != changed);
    DynamicLookAssistSampler::Job job;
    job.clipPath = repo_file_path(QStringLiteral("tests/fixtures/clips/tiny_dual_iso.mlv"));
    ASSERT_TRUE(QFile::exists(job.clipPath));
    job.liveLinearisation = changed;
    job.cutOut0 = 1;
    job.receiptIdentity = &job.receipt;
    DynamicLookAssistSampler sampler;
    QObject receiver;
    int replies = 0;
    DynamicLookAssistSampler::Result result;
    sampler.start(job, &receiver, [&](const DynamicLookAssistSampler::Result &r) { result = r; ++replies; });
    ASSERT_TRUE(sampler.waitForIdle(30000));
    QCoreApplication::processEvents();
    ASSERT_EQ(1, replies);
    ASSERT_FALSE(result.success);
    ASSERT_EQ(0, result.workersStarted);
    ASSERT_FALSE(result.allSamplesMeasured);

    // With matching decoder state, a malformed fourth channel must still
    // stop the job before any frame is metered.
    job.liveLinearisation = absent;
    job.receipt.setGradationCurve(QStringLiteral("1e-5;1e-5;0.5;0.62;1;1;?1e-5;1e-5;1;1;?1e-5;1e-5;1;1;?0.5;"));
    sampler.start(job, &receiver, [&](const DynamicLookAssistSampler::Result &r) { result = r; ++replies; });
    ASSERT_TRUE(sampler.waitForIdle(30000));
    QCoreApplication::processEvents();
    ASSERT_EQ(2, replies);
    ASSERT_FALSE(result.success);
    ASSERT_EQ(0, result.workersStarted);
    ASSERT_FALSE(result.allSamplesMeasured);
}

TEST(LookAssistDynamicPipeline, LiveDualIsoCalibrationSurvivesIsolatedWorkerReset)
{
    const QString path = repo_file_path(QStringLiteral("tests/fixtures/clips/large_dual_iso.mlv"));
    if (!QFile::exists(path)) SKIP_TEST("large_dual_iso.mlv fixture not available");
    auto *clip = DynamicLookAssistSampler::openPrivateClipForSampling(path);
    ASSERT_TRUE(clip != nullptr);
    auto *proc = initProcessingObject();
    ASSERT_TRUE(proc != nullptr);
    setMlvProcessing(clip, proc);
    auto *raw = clip->llrawproc;
    raw->diso_validity = DISO_VALID;
    raw->diso1 = 100;
    raw->diso2 = 800;
    ReceiptSettings live;
    live.setRawFixesEnabled(true);
    live.setDualIso(1);
    live.setDualIsoAutoCorrected(1);
    ASSERT_FALSE(ReceiptApplier::hasLiveDualIsoCalibration(live));
    live.setDualIsoForced(DISO_VALID);
    ASSERT_FALSE(ReceiptApplier::hasLiveDualIsoCalibration(live));
    live.setDualIsoPattern(4);
    ASSERT_FALSE(ReceiptApplier::hasLiveDualIsoCalibration(live));
    live.setDualIsoEvCorrection(-99);
    ASSERT_FALSE(ReceiptApplier::hasLiveDualIsoCalibration(live));
    live.setDualIsoEvCorrection(-100);
    ASSERT_TRUE(ReceiptApplier::hasLiveDualIsoCalibration(live));
    live.setDualIsoEvCorrection(-400);
    live.setDualIsoBlackDelta(64);
    live.setDarkFrameEnabled(0);
    ReceiptSettings imported = live;
    ReceiptApplier::applyToMlv(&live, clip, proc, nullptr, ReceiptApplier::DualIsoSelection::LiveControls);
    ASSERT_EQ(1, llrpGetDualIsoMode(clip));
    ASSERT_EQ(1, int(live.dualIsoAutoCorrected()));
    ASSERT_EQ(4, raw->diso_pattern);
    ASSERT_EQ(-2.0, raw->diso_ev_correction);
    ASSERT_EQ(64, raw->diso_black_delta);
    raw->diso_pattern = 2;
    raw->diso_ev_correction = -3.0;
    raw->diso_black_delta = 8;
    const auto seed = llrawproc_analysis_seed(raw);
    ASSERT_EQ(4, seed.diso_pattern);
    ASSERT_EQ(-2.0, seed.diso_ev_correction);
    ASSERT_EQ(64, seed.diso_black_delta);
    ASSERT_EQ(0, seed.dng_black_level);
    // An unsaved edit before the first display may have only one manual
    // correction. Neither automatic sentinel should reuse a previous frame.
    live.setDualIsoAutoCorrected(0);
    live.setDualIsoEvCorrection(1);
    ReceiptApplier::applyToMlv(&live, clip, proc, nullptr, ReceiptApplier::DualIsoSelection::LiveControls);
    const auto autoEv = llrawproc_analysis_seed(raw);
    ASSERT_EQ(1.0, autoEv.diso_ev_correction);
    ASSERT_EQ(64, autoEv.diso_black_delta);
    ASSERT_EQ(4, autoEv.diso_pattern);
    ASSERT_EQ(-1, autoEv.diso_auto_correction);
    raw->diso_validity = DISO_INVALID;
    live.setDualIsoForced(DISO_FORCED);
    live.setDualIsoEvCorrection(-400);
    live.setDualIsoBlackDelta(-1);
    ReceiptApplier::applyToMlv(&live, clip, proc, nullptr, ReceiptApplier::DualIsoSelection::LiveControls);
    const auto forced = llrawproc_analysis_seed(raw);
    ASSERT_EQ(DISO_FORCED, llrpGetDualIsoValidity(clip));
    ASSERT_EQ(-2, forced.diso_auto_correction);
    ASSERT_EQ(-2.0, forced.diso_ev_correction);
    ASSERT_EQ(-1, forced.diso_black_delta);
    raw->diso_validity = DISO_VALID;
    ReceiptApplier::applyToMlv(&imported, clip, proc);
    ASSERT_EQ(0, int(imported.dualIsoAutoCorrected()));
    const auto reset = llrawproc_analysis_seed(raw);
    ASSERT_EQ(0, reset.diso_pattern);
    ASSERT_EQ(1.0, reset.diso_ev_correction);
    ASSERT_EQ(-1, reset.diso_black_delta);
    freeMlvObject(clip);
    processingFreeClone(proc);
}

TEST(LookAssistDynamicPipeline, FastToHqAndRecalibrationUseDecoderInsteadOfStaleSliders)
{
    using Sampler = DynamicLookAssistSampler;
    const auto path = repo_file_path(QStringLiteral("tests/fixtures/clips/tiny_dual_iso.mlv"));
    auto *clip = Sampler::openPrivateClipForSampling(path);
    ASSERT_TRUE(clip != nullptr);
    auto *proc = initProcessingObject();
    ASSERT_TRUE(proc != nullptr);
    setMlvProcessing(clip, proc);
    auto *raw = clip->llrawproc;
    raw->diso_validity = DISO_VALID;
    raw->diso1 = 100;
    raw->diso2 = 800;
    ReceiptSettings sliders;
    sliders.setRawFixesEnabled(true);
    sliders.setDualIsoForced(DISO_VALID);
    sliders.setDualIso(1);
    sliders.setDualIsoAutoCorrected(1);
    sliders.setDualIsoPattern(1);
    sliders.setDualIsoEvCorrection(0);
    sliders.setDualIsoBlackDelta(0);
    sliders.setDarkFrameEnabled(0);
    sliders.setFocusPixels(0);
    sliders.setBadPixels(0);
    sliders.setVerticalStripes(0);
    sliders.setPatternNoise(0);
    sliders.setDualIsoInterpolation(1);
    auto controls = sliders;
    ReceiptApplier::applyToMlv(&controls, clip, proc, nullptr, ReceiptApplier::DualIsoSelection::LiveControls);
    raw->diso_pattern = 1;
    raw->diso_auto_correction = -1;
    raw->diso_ev_correction = 1.0;
    raw->diso_black_delta = -1;
    llrpSetDualIsoMode(clip, 2);
    llrpSetDualIsoMode(clip, 1);
    llrawproc_runtime_state_t automatic{};
    ASSERT_TRUE(Sampler::captureCalibration(clip, sliders, automatic));
    ASSERT_EQ(1, automatic.diso_pattern);
    ASSERT_EQ(-1, automatic.diso_auto_correction);
    ASSERT_EQ(1.0, automatic.diso_ev_correction);
    ASSERT_EQ(-1, automatic.diso_black_delta);
    std::vector<uint16_t> original(size_t(getMlvWidth(clip)) * getMlvHeight(clip));
    ASSERT_EQ(0, getMlvRawFrameUint16(clip, 0, original.data()));
    auto decoded = original;
    auto reconstruct = [&] {
        llrpResetLastRunTimingForCurrentThread();
        ASSERT_EQ(0, getMlvRawFrameProcessedUint16Direct(clip, 0, decoded.data(), nullptr));
        return llrpGetLastDualIsoOutcome();
    };
    // Reproduce the old false positive. Direct reading succeeds even with no reconstruction.
    raw->analysis_calibration = {1, -1, 0.0, 0, 0, 0, 0};
    ASSERT_EQ(int(LLRP_DUAL_ISO_OUTCOME_NOT_APPLIED), reconstruct());
    LookAssistDynamicConfig cfg;
    cfg.sampleIntervalSeconds = 0.01;
    LookAssistKeyframeCurve curve;
    bool measured = true;
    auto sample = [&] {
        return ReceiptApplier::sampleDynamicLookAssistCurve(
            clip, proc, 0, 1, LookAssistKeyframe{0, 140, 5600, 0}, LookAssistWhiteBalanceBounds{},
            4, 1, cfg, &curve, nullptr, nullptr, {}, nullptr, nullptr, &measured);
    };
    ASSERT_FALSE(sample());
    ASSERT_FALSE(measured);
    ASSERT_TRUE(curve.isEmpty());
    ASSERT_TRUE(Sampler::installCalibration(clip, automatic));
    ASSERT_EQ(int(LLRP_DUAL_ISO_OUTCOME_APPLIED), reconstruct());
    ASSERT_FALSE(decoded == original);
    ASSERT_TRUE(sample());
    ASSERT_FALSE(curve.isEmpty());
    sliders.setDualIsoEvCorrection(-400);
    sliders.setDualIsoBlackDelta(64);
    for (const auto &expected : std::vector<llrawproc_runtime_state_t>{
             {1,-1,1.0,-1,0,0,0}, {1,-2,1.0,-1,0,0,0}, {-2,-1,1.0,64,0,0,0},
             {1,-1,-2.0,-1,0,0,0}, {1,-2,-2.013,64,0,0,0},
             {1,1,-3.0,0,0,0,0}, {1,2,-3.0,64,0,0,0}})
    {
        raw->diso_pattern = expected.diso_pattern;
        raw->diso_auto_correction = expected.diso_auto_correction;
        raw->diso_ev_correction = expected.diso_ev_correction;
        raw->diso_black_delta = expected.diso_black_delta;
        llrawproc_runtime_state_t snapshot{};
        ASSERT_TRUE(Sampler::captureCalibration(clip, sliders, snapshot));
        ASSERT_TRUE(llrpSharedRuntimeStateEqual(&expected, &snapshot));
        ASSERT_TRUE(Sampler::installCalibration(clip, snapshot));
        const auto seed = llrawproc_analysis_seed(raw);
        ASSERT_TRUE(llrpSharedRuntimeStateEqual(&expected, &seed));
        ASSERT_EQ(bool(llrpSharedRuntimeStateEqual(&automatic, &expected)),
                  Sampler::calibrationId(automatic) == Sampler::calibrationId(snapshot));
    }
    // A second edit can arrive before the decoder consumes the first reset.
    llrawproc_runtime_state_t modeChange{1,-1,1.0,15,0,0,0};
    dualIsoResetForDarkFrame( modeChange, true );
    ASSERT_EQ(-1, modeChange.diso_auto_correction);
    ASSERT_EQ(-1, modeChange.diso_black_delta);
    ASSERT_EQ(1.0, modeChange.diso_ev_correction);
    llrawproc_runtime_state_t patternChange{2,-2,-3.0,-1,0,0,0};
    dualIsoResetForPattern( patternChange, false, true );
    ASSERT_EQ(-2, patternChange.diso_auto_correction);
    ASSERT_EQ(1.0, patternChange.diso_ev_correction);
    ASSERT_EQ(-1, patternChange.diso_black_delta);
    llrawproc_runtime_state_t manual{1,1,-3.0,64,0,0,0};
    dualIsoResetForPattern( manual, false, true );
    ASSERT_EQ(64, manual.diso_black_delta);
    dualIsoResetForDarkFrame( manual, true );
    ASSERT_EQ(-3.0, manual.diso_ev_correction);
    ASSERT_EQ(-1, manual.diso_black_delta);
    dualIsoResetForPattern( manual, true, true );
    ASSERT_EQ(-2, manual.diso_auto_correction);
    ASSERT_EQ(1.0, manual.diso_ev_correction);
    // The selected method must be armed exactly once even if the user
    // resets both controls before the next render. A stale positive method
    // would otherwise silently apply zero black or skip HQ reconstruction.
    raw->diso2 = 1600;
    for (int method : {1, 2})
    {
        ASSERT_EQ(-method, dualIsoMethodForReset(method, true));
        ASSERT_EQ(-method, dualIsoMethodForReset(-method, true));
        for (const auto &bad : std::vector<llrawproc_runtime_state_t>{
                 {1,method,-3.0,-1,0,0,0}, {1,method,1.0,64,0,0,0}, {1,method,1.0,-1,0,0,0}})
        {
            raw->diso_auto_correction = method;
            raw->diso_ev_correction = bad.diso_ev_correction;
            raw->diso_black_delta = bad.diso_black_delta;
            llrawproc_runtime_state_t refused{};
            ASSERT_FALSE(Sampler::captureCalibration(clip, sliders, refused));
            ASSERT_FALSE(Sampler::installCalibration(clip, bad));
        }
    }
    // ISO 100/1600, no dark frame. Automatic EV is four stops and the
    // matching black correction is 15 in 14-bit units. Compare real decodes.
    for (const auto &pending : std::vector<llrawproc_runtime_state_t>{
             {1,-1,-3.0,-1,0,0,0}, {1,-1,1.0,64,0,0,0}, {1,-1,1.0,-1,0,0,0}})
    {
        raw->diso_auto_correction = dualIsoMethodForReset(pending.diso_auto_correction, true);
        raw->diso_ev_correction = pending.diso_ev_correction;
        raw->diso_black_delta = pending.diso_black_delta;
        llrawproc_runtime_state_t captured{};
        ASSERT_TRUE(Sampler::captureCalibration(clip, sliders, captured));
        ASSERT_TRUE(Sampler::installCalibration(clip, captured));
        ASSERT_EQ(int(LLRP_DUAL_ISO_OUTCOME_APPLIED), reconstruct());
        const auto actual = decoded;
        auto explicitSeed = pending;
        if (explicitSeed.diso_ev_correction == 1.0) explicitSeed.diso_ev_correction = -4.0;
        if (explicitSeed.diso_black_delta == -1) explicitSeed.diso_black_delta = 15;
        ASSERT_TRUE(Sampler::installCalibration(clip, explicitSeed));
        ASSERT_EQ(int(LLRP_DUAL_ISO_OUTCOME_APPLIED), reconstruct());
        ASSERT_TRUE(decoded == actual);
        explicitSeed.diso_black_delta = 0;
        ASSERT_TRUE(Sampler::installCalibration(clip, explicitSeed));
        ASSERT_EQ(int(LLRP_DUAL_ISO_OUTCOME_APPLIED), reconstruct());
        ASSERT_FALSE(decoded == actual);
    }
    raw->diso_ev_correction = 0.0;
    ASSERT_FALSE(Sampler::captureCalibration(clip, sliders, automatic));
    freeMlvObject(clip);
    processingFreeClone(proc);
}

// A click to on reads the RAW state first. Another thread then takes its lock and keeps it, as the load of a dark frame does. Both reads
// of the sampler's start still answer, with the values of that first read. A first read that finds the lock taken knows nothing.
TEST(LookAssistDynamicPipeline, AReadBeforeTheClickAnswersWhileAnotherThreadHoldsTheRawState)
{
    using Sampler = DynamicLookAssistSampler;
    auto *clip = Sampler::openPrivateClipForSampling(repo_file_path(QStringLiteral("tests/fixtures/clips/tiny_dual_iso.mlv")));
    auto *other = Sampler::openPrivateClipForSampling(repo_file_path(QStringLiteral("tests/fixtures/clips/tiny_dual_iso.mlv")));
    ASSERT_TRUE(clip != nullptr && other != nullptr);
    auto *raw = clip->llrawproc;
    raw->diso_validity = DISO_VALID;
    llrpSetFixRawMode(clip, 1);
    llrpSetDualIsoMode(clip, 1);
    raw->diso_pattern = -2;
    raw->diso_auto_correction = -1;
    raw->diso_ev_correction = -2.0;
    raw->diso_black_delta = 64;
    raw->dark_frame_size = 64;
    raw->dark_frame_data = static_cast<uint16_t *>(calloc(raw->dark_frame_size + 4, 1));
    ASSERT_TRUE(raw->dark_frame_data != nullptr);
    raw->dark_frame_loaded_mode = 1;
    ReceiptSettings hq;
    hq.setRawFixesEnabled(true);
    hq.setDualIso(1);
    ReceiptSettings fast = hq;
    fast.setDualIso(2);
    fast.setDualIsoPattern(dualIsoUiPatternIndexFromCorePattern(-2));

    llrawproc_runtime_state_t plain{};
    ASSERT_TRUE(Sampler::captureCalibration(clip, hq, plain));
    const QByteArray plainDark = Sampler::darkFrameId(clip);
    ASSERT_FALSE(plainDark.isEmpty());
    Sampler::RawRead read, late;
    ASSERT_TRUE(read.take(clip));
    ASSERT_EQ(-2, read.state().diso_pattern);

    // The holder lets go when it is told to. When a read waits for the lock, nobody tells it, and it lets go after 3000 ms.
    std::mutex mutex;
    std::condition_variable changed;
    bool held = false, release = false, waitedFor = false;
    std::thread holder([&] {
        pthread_mutex_lock(&clip->llrawproc_mutex);
        std::unique_lock<std::mutex> lock(mutex);
        held = true;
        changed.notify_all();
        waitedFor = !changed.wait_for(lock, std::chrono::milliseconds(3000), [&] { return release; });
        pthread_mutex_unlock(&clip->llrawproc_mutex);
    });
    {
        std::unique_lock<std::mutex> lock(mutex);
        changed.wait(lock, [&] { return held; });
    }
    const bool tookLate = late.take(clip);
    llrawproc_runtime_state_t inHq{}, inFast{};
    bool hqKnown = false, fastKnown = false, otherIsOther = false;
    QByteArray dark;
    {
        const Sampler::RawRead::Use use(read);
        hqKnown = Sampler::captureCalibration(clip, hq, inHq);
        fastKnown = Sampler::captureCalibration(clip, fast, inFast);
        dark = Sampler::darkFrameId(clip);
        otherIsOther = Sampler::darkFrameId(other).isEmpty();   // another clip is read as always
    }
    const bool ended = Sampler::RawRead::inUse(clip) == nullptr;
    {
        std::lock_guard<std::mutex> lock(mutex);
        release = true;
    }
    changed.notify_all();
    holder.join();
    ASSERT_FALSE(waitedFor);
    ASSERT_FALSE(tookLate);
    ASSERT_TRUE(hqKnown && fastKnown && otherIsOther && ended);
    ASSERT_TRUE(Sampler::calibrationId(plain) == Sampler::calibrationId(inHq));
    ASSERT_TRUE(dark == plainDark);

    // With the lock free again the state is read anew, and one that is not in use changes no answer.
    raw->diso_pattern = 3;
    ASSERT_TRUE(late.take(clip));
    ASSERT_EQ(3, late.state().diso_pattern);
    ASSERT_TRUE(Sampler::captureCalibration(clip, hq, inHq));
    ASSERT_EQ(3, inHq.diso_pattern);
    freeMlvObject(other);
    freeMlvObject(clip);
}

TEST(LookAssistDynamicPipeline, LiveDualIsoOffSurvivesPrivateSetupAndMissingInternalDarkFails)
{
    const QString path = repo_file_path(QStringLiteral("tests/fixtures/clips/large_dual_iso.mlv"));
    if (!QFile::exists(path)) SKIP_TEST("large_dual_iso.mlv fixture not available");
    mlvObject_t *clip = DynamicLookAssistSampler::openPrivateClipForSampling(path);
    ASSERT_TRUE(clip != nullptr);
    processingObject_t *proc = initProcessingObject();
    ASSERT_TRUE(proc != nullptr);
    setMlvProcessing(clip, proc);
    setMlvCpuCores(clip, 2);
    clip->llrawproc->diso_validity = DISO_VALID;
    clip->llrawproc->diso1 = 100;
    clip->llrawproc->diso2 = 800;
    ReceiptSettings live;
    live.setRawFixesEnabled(true);
    live.setDualIso(0);
    live.setDarkFrameEnabled(0);
    ReceiptSettings imported = live;
    ReceiptApplier::applyToMlv(&imported, clip, proc);
    ASSERT_EQ(1, llrpGetDualIsoMode(clip));
    ReceiptApplier::applyToMlv(&live, clip, proc, nullptr, ReceiptApplier::DualIsoSelection::LiveControls);
    ASSERT_EQ(0, llrpGetDualIsoMode(clip));
    ASSERT_EQ(0, int(live.dualIso()));

    // A neutral internal calibration first succeeds. Then point its read
    // past EOF while keeping the video frames intact. No fixture is edited.
    llrpSetDarkFrameMode(clip, 2);
    auto *raw = clip->llrawproc;
    raw->dark_frame_size = uint32_t(clip->RAWI.xRes) * clip->RAWI.yRes * sizeof(uint16_t);
    raw->dark_frame_data = static_cast<uint16_t *>(calloc(raw->dark_frame_size + 4, 1));
    ASSERT_TRUE(raw->dark_frame_data != nullptr);
    raw->dark_frame_loaded_mode = 2;
    raw->dark_frame_hdr.black_level = 0;
    LookAssistDynamicConfig config;
    config.maxKeyframes = 5;
    config.sampleIntervalSeconds = 0.06;
    const int last = int(getMlvFrames(clip)) - 1;
    ASSERT_TRUE(lookAssistDynamicSampleFrames(0, last, getMlvFramerate(clip), config).size() >= 4);
    LookAssistKeyframeCurve curve;
    bool measured = false;
    auto sample = [&]() {
        return ReceiptApplier::sampleDynamicLookAssistCurve(
            clip, proc, 0, last, LookAssistKeyframe{0, 140, 5600, 0}, LookAssistWhiteBalanceBounds{},
            8, 2, config, &curve, nullptr, nullptr, {}, nullptr, nullptr, &measured);
    };
    ASSERT_TRUE(sample());
    ASSERT_TRUE(llrpDarkFrameAppliedForCurrentThread(clip));

    // One bad private worker must invalidate the whole pass, even when
    // the anchor and the first worker both decoded correctly.
    auto *extra = DynamicLookAssistSampler::openPrivateClipForSampling(path);
    ASSERT_TRUE(extra != nullptr);
    auto *extraProc = initProcessingObject();
    ASSERT_TRUE(extraProc != nullptr);
    setMlvProcessing(extra, extraProc);
    ReceiptApplier::applyToMlv(&live, extra, extraProc, nullptr, ReceiptApplier::DualIsoSelection::LiveControls);
    memcpy(extra->DARK.blockType, "DARK", 4);
    extra->DARK.blockSize = sizeof(extra->DARK) + 16;
    extra->dark_frame_offset = uint64_t(1) << 34;
    llrpSetDarkFrameMode(extra, 2);
    int started = 0;
    measured = true;
    const bool mixed = ReceiptApplier::sampleDynamicLookAssistCurve(
        clip, proc, 0, last, LookAssistKeyframe{0, 140, 5600, 0}, LookAssistWhiteBalanceBounds{},
        8, 2, config, &curve, nullptr, nullptr, {extra}, &started, nullptr, &measured);
    freeMlvObject(extra);
    processingFreeClone(extraProc);
    ASSERT_EQ(2, started);
    ASSERT_FALSE(mixed);
    ASSERT_FALSE(measured);
    ASSERT_TRUE(curve.isEmpty());

    llrpSetDarkFrameMode(clip, 0);
    llrpSetDarkFrameMode(clip, 2);
    memcpy(clip->DARK.blockType, "DARK", 4);
    clip->DARK.blockSize = sizeof(clip->DARK) + 16;
    clip->dark_frame_offset = uint64_t(1) << 34;
    measured = true;
    ASSERT_FALSE(sample());
    ASSERT_FALSE(measured);
    ASSERT_TRUE(curve.isEmpty());
    ASSERT_FALSE(llrpDarkFrameAppliedForCurrentThread(clip));
    freeMlvObject(clip);
    processingFreeClone(proc);
}

TEST(LookAssistDynamicPipeline, FastPatternSurvivesDisabledHqSliders)
{
    const QString path = repo_file_path(QStringLiteral("tests/fixtures/clips/large_dual_iso.mlv"));
    if (!QFile::exists(path)) SKIP_TEST("large_dual_iso.mlv fixture not available");
    auto *clip = DynamicLookAssistSampler::openPrivateClipForSampling(path);
    ASSERT_TRUE(clip != nullptr);
    auto *proc = initProcessingObject();
    ASSERT_TRUE(proc != nullptr);
    setMlvProcessing(clip, proc);
    auto *raw = clip->llrawproc;
    raw->diso_validity = DISO_VALID;
    raw->diso1 = 100;
    raw->diso2 = 800;
    ReceiptSettings live;
    live.setRawFixesEnabled(true);
    live.setDualIso(2);
    live.setDualIsoPattern(1);
    live.setDualIsoEvCorrection(0);
    live.setDualIsoBlackDelta(0);
    live.setDarkFrameEnabled(0);
    ASSERT_FALSE(ReceiptApplier::hasLiveDualIsoCalibration(live));
    ReceiptApplier::applyToMlv(&live, clip, proc, nullptr, ReceiptApplier::DualIsoSelection::LiveControls);
    const int pattern = raw->diso_pattern;
    const int privatePattern = llrawproc_analysis_seed(raw).diso_pattern;
    raw->diso_pattern = 3; // Direct GUI export samples the current live clip.
    const int exportPattern = llrawproc_analysis_seed(raw).diso_pattern;
    /* The fault that the merge-base has with Dynamic off too: its analysis always looked for the rows itself (pattern 0), so with
     * rows picked by hand it measured another picture than the one on screen. */
    std::vector<uint16_t> shown(size_t(getMlvWidth(clip)) * getMlvHeight(clip));
    auto measured = shown;
    auto lookedFor = shown;
    int equal = 0, other = 0, failed = 0;
    for (int picked = 1; picked <= 4; ++picked)
    {
        raw->diso_pattern = 0;
        failed += getMlvRawFrameProcessedUint16Direct(clip, 0, lookedFor.data(), nullptr);
        raw->diso_pattern = picked;
        failed += getMlvRawFrameProcessedUint16(clip, 0, shown.data(), nullptr);
        failed += getMlvRawFrameProcessedUint16Direct(clip, 0, measured.data(), nullptr);
        equal += measured == shown;
        other += lookedFor != shown;
    }
    freeMlvObject(clip);
    processingFreeClone(proc);
    ASSERT_EQ(1, pattern);
    ASSERT_EQ(1, privatePattern);
    ASSERT_EQ(3, exportPattern);
    ASSERT_EQ(0, failed);
    ASSERT_EQ(4, equal);
    ASSERT_TRUE(other >= 3);   // all but the one that the search finds
}

// A made-up RAW state behind a made-up clip. No file is opened.
struct RawStateOnly
{
    llrawprocObject_t raw{};
    std::unique_ptr<mlvObject_t> clip = std::make_unique<mlvObject_t>();
    std::vector<uint16_t> dark = std::vector<uint16_t>(8 * 4 + 2, 0);
    std::vector<char> selected{'s', 0}, loaded{'s', 0};

    RawStateOnly()
    {
        clip->llrawproc = &raw;
        clip->RAWI.xRes = 8;
        clip->RAWI.yRes = 4;
        pthread_mutex_init(&clip->llrawproc_mutex, nullptr);
        raw.fix_raw = 1;
        raw.dual_iso = 1;
        raw.diso_validity = DISO_VALID;
        raw.diso_auto_correction = -1;
        raw.diso_ev_correction = 1;
        raw.diso_black_delta = -1;
    }
    ~RawStateOnly() { pthread_mutex_destroy(&clip->llrawproc_mutex); }
    // An external dark frame whose picture has this value. 0: none is loaded.
    void load(uint16_t value)
    {
        std::fill(dark.begin(), dark.end(), value);
        raw.dark_frame = value ? 1 : 0;
        raw.dark_frame_loaded_mode = raw.dark_frame;
        raw.dark_frame_filename = value ? selected.data() : nullptr;
        raw.dark_frame_loaded_filename = value ? loaded.data() : nullptr;
        raw.dark_frame_data = value ? dark.data() : nullptr;
        raw.dark_frame_size = value ? uint32_t(8 * 4 * sizeof(uint16_t)) : 0;
    }
    void match(int pattern, double ev, int black)
    {
        raw.diso_pattern = pattern;
        raw.diso_ev_correction = ev;
        raw.diso_black_delta = black;
    }
};

// The wait for the HQ match keeps the dark frame that the click read. Every pair of a picture at the click and one at the restart.
TEST(LookAssistDynamicPipeline, AWaitForTheMatchKnowsTheDarkFrameThatTheClickRead)
{
    using Sampler = DynamicLookAssistSampler;
    int same = 0, other = 0;
    for (uint16_t atClick = 0; atClick < 4; ++atClick)
        for (uint16_t atRestart = 0; atRestart < 4; ++atRestart)
        {
            RawStateOnly state;
            state.load(atClick);
            Sampler::RawRead click, restart;
            ASSERT_TRUE(click.take(state.clip.get()));
            QByteArray id, digest;
            {
                const Sampler::RawRead::Use use(click);
                id = Sampler::darkFrameId(state.clip.get());
                digest = Sampler::RawRead::inUse(state.clip.get())->darkFrameDigest();
            }
            ASSERT_EQ(atClick == 0, id.isEmpty());
            ASSERT_EQ(atClick == 0, digest.isEmpty());
            state.load(0);          // subtraction off, then the selection that is there at the restart
            state.load(atRestart);
            ASSERT_TRUE(restart.take(state.clip.get()));
            ASSERT_EQ(atClick == atRestart, restart.sameDarkFrame(id, digest));
            ASSERT_EQ(atClick == atRestart, restart.sameDarkFrame(id, QByteArray()));   // a caller that knows only the id
            ++(atClick == atRestart ? same : other);
        }
    ASSERT_TRUE(same == 4 && other == 12);

    // The same picture with another black level, and a file that is selected and not loaded yet, are no longer what the click read.
    RawStateOnly state;
    state.load(7);
    Sampler::RawRead click, restart;
    ASSERT_TRUE(click.take(state.clip.get()));
    const QByteArray id = Sampler::darkFrameId(state.clip.get());
    const QByteArray digest = click.darkFrameDigest();
    ASSERT_FALSE(digest.isEmpty());
    state.raw.dark_frame_hdr.black_level = 1;
    ASSERT_TRUE(restart.take(state.clip.get()));
    ASSERT_FALSE(restart.sameDarkFrame(id, digest));
    state.raw.dark_frame_hdr.black_level = 0;
    state.selected[0] = 'o';
    ASSERT_TRUE(restart.take(state.clip.get()));
    ASSERT_FALSE(restart.sameDarkFrame(id, digest));
    state.selected[0] = 's';
    ASSERT_TRUE(restart.take(state.clip.get()));
    ASSERT_TRUE(restart.sameDarkFrame(id, digest));
}

// The steps of the wait on a fake clock, with the real lock and the real reads. The window cannot be run here, so a source check in the
// console tests holds that its handler has the same steps in the same order. Swept: the time of the match, of a change of the dark frame,
// of the lock another thread holds, and the time between two previews, on both sides of the limit.
TEST(LookAssistDynamicPipeline, AWaitForTheMatchNeverRestartsWithAnotherDarkFrame)
{
    using Sampler = DynamicLookAssistSampler;
    constexpr int bound = 5000;
    RawStateOnly state;
    mlvObject_t *clip = state.clip.get();
    int points = 0, restarts = 0, changed = 0, timeouts = 0;
    for (const int step : {40, 333, 1000})
        for (const int settled : {0, 40, 2000, 4960, 4999, 5000, 5040})
            for (const int changeAt : {-1, 0, 1, 1999, 2000, 2001, 4960, 5000, 6000})
                for (const int heldFrom : {0, 1000, 1999, 4000})
                    for (const int heldFor : {0, 1, 900, 3000, 6000})
                    {
                        state.load(1);
                        Sampler::RawRead click;
                        ASSERT_TRUE(click.take(clip));
                        const QByteArray id = Sampler::darkFrameId(clip);
                        const QByteArray digest = click.darkFrameDigest();
                        bool finished = false, restarted = false, cancelled = false, freeInTime = false;
                        int refused = 0, previews = 0;
                        for (int now = step; now < bound + 2 * step && !finished; now += step)
                        {
                            const bool isChanged = changeAt >= 0 && now >= changeAt;
                            const bool held = now >= heldFrom && now < heldFrom + heldFor;
                            state.load(isChanged ? 2 : 1);
                            if (!held && !isChanged && now >= settled && now < bound) freeInTime = true;
                            if (held) pthread_mutex_lock(&clip->llrawproc_mutex);
                            Sampler::RawRead raw;
                            const bool known = raw.take(clip);
                            if (held) pthread_mutex_unlock(&clip->llrawproc_mutex);
                            ASSERT_EQ(!held, known);
                            if (known && !raw.sameDarkFrame(id, digest)) { finished = cancelled = true; break; }
                            if (!known || now < settled) { ++previews; refused += !known; continue; }
                            if (!look_assist_lifecycle::takeCalibrationPreview(finished, now, bound)) continue;
                            restarted = true;
                            // Another thread has the lock again by the time that the start reads.
                            pthread_mutex_lock(&clip->llrawproc_mutex);
                            {
                                const Sampler::RawRead::Use use(raw);
                                const bool sameId = Sampler::darkFrameId(clip) == id;
                                const bool sameDigest = Sampler::darkFrameDigest(clip) == digest;
                                pthread_mutex_unlock(&clip->llrawproc_mutex);
                                ASSERT_TRUE(sameId && sameDigest);
                            }
                            ASSERT_TRUE(!isChanged && now < bound);
                        }
                        ASSERT_EQ(freeInTime, restarted);   // no restart is lost, and none is made up
                        ASSERT_FALSE(restarted && cancelled);
                        ASSERT_TRUE(refused <= previews);
                        ++points;
                        restarts += restarted;
                        changed += cancelled;
                        timeouts += !restarted && !cancelled;
                    }
    ASSERT_EQ(3 * 7 * 9 * 4 * 5, points);
    ASSERT_TRUE(restarts > 100 && changed > 100 && timeouts > 100);
}

// A paused clip: one preview before the match, and one only settled preview after it. The same steps again, with the timer of the wait, the
// real lock and the real reads, on a clock that the test sets and that each read moves on by the time of its hash. Swept over both sides of
// the limit: the time of the settled preview, the time at which the other thread lets go of the lock, the time of a hash, a window thread
// that is busy across the limit (then the preview is handed over late and before the overdue timer), a cancel, and a changed dark frame.
// No read starts at the limit or after it, no look follows a cancel, the wait always ends once, and a preview that could be read in time
// gives its one curve.
TEST(LookAssistDynamicPipeline, TheOnlySettledPreviewIsReadAgainUntilTheLimitAndNeverAfterIt)
{
    using Sampler = DynamicLookAssistSampler;
    using namespace look_assist_lifecycle;
    constexpr int bound = 5000, never = 1000000, step = 10;
    RawStateOnly state;
    mlvObject_t *clip = state.clip.get();
    int points = 0, curves = 0, curvesAfterAMiss = 0, timeouts = 0, cancels = 0, changes = 0;
    int lateReads = 0, looksAfterCancel = 0, lost = 0, madeUp = 0, endedWrong = 0, wrongReason = 0, tooMany = 0;
    for (const int settled : {100, 4800, 4980, 4989, 4990, 4991, 4998, 4999, 5000, 5001})
        for (const int release : {-1, 0, 1, 9, 10, 11, 200, never})   // after the settled preview; -1: nobody holds the lock then
            for (const int heldFrom : {0, settled - 1})
                for (const int hash : {0, 3, 40})
                    for (const int busyUntil : {0, bound, bound + 1, bound + 40})   // busy from 4990 on
                        for (const int cancelAfter : {-1, 5, 100})
                            for (const bool changed : {false, true})
                            {
                                const int heldUntil = release < 0 ? -1 : release == never ? never : settled + release;
                                const int cancelAt = cancelAfter < 0 ? never : settled + cancelAfter;
                                state.load(1);
                                Sampler::RawRead request;
                                ASSERT_TRUE(request.take(clip));
                                const QByteArray id = Sampler::darkFrameId(clip);
                                const QByteArray digest = request.darkFrameDigest();
                                int now = 0, looks = 0, curve = 0, curveAt = -1, misses = 0, seen = 0;
                                bool finished = false, again = false, cancelled = false, timedOut = false, darkChanged = false;
                                bool lateChange = false;
                                int timerAt = bound;
                                const auto waited = [&now]() -> qint64 { return now; };
                                const auto look = [&] {   // onFrameReady
                                    if (finished) return;
                                    if (calibrationReadDelayMs(waited, bound, false) < 0) return;
                                    ++looks;
                                    lateReads += now >= bound;
                                    looksAfterCancel += now >= cancelAt;
                                    const bool isSettled = now >= settled;
                                    const bool held = now >= heldFrom && now < heldUntil;
                                    state.load(changed && isSettled ? 2 : 1);
                                    if (held) pthread_mutex_lock(&clip->llrawproc_mutex);
                                    Sampler::RawRead raw;
                                    const bool known = raw.take(clip);
                                    if (held) pthread_mutex_unlock(&clip->llrawproc_mutex);
                                    if (known) now += hash;
                                    if (calibrationReadTooLate(waited, bound, seen)) return;
                                    if (known && !raw.sameDarkFrame(id, digest))
                                    {
                                        finished = darkChanged = true;
                                        lateChange = now >= bound;   // by the end of the read, not by its start
                                        return;
                                    }
                                    again = !known;
                                    if (!known)
                                    {
                                        ++misses;
                                        timerAt = now + qMax(1, calibrationReadDelayMs(waited, bound, true));
                                        return;
                                    }
                                    if (!isSettled) return;
                                    if (!takeCalibrationPreview(finished, now, bound)) return;
                                    ++curve;
                                    curveAt = now;
                                };
                                const int previews[] = {20, settled};
                                int next = 0;
                                for (int turns = 0; !finished && turns < 3000; ++turns)
                                {
                                    const int previewAt = next < 2 ? previews[next] : 2 * never;
                                    int due = qMin(qMin(previewAt, timerAt), cancelAt);
                                    if (busyUntil && due >= 4990 && due < busyUntil) due = busyUntil;
                                    now = qMax(now, due);
                                    if (cancelAt <= now) { finished = cancelled = true; break; }   // it stops the timer
                                    if (previewAt <= now) { ++next; look(); continue; }
                                    timerAt = 2 * never;
                                    if (again) look();
                                    if (finished || timerAt < 2 * never) continue;
                                    if (!dualIsoAutoCalibrationWaitExpired(now, bound)) timerAt = now + qMax(1, bound - now);
                                    else finished = timedOut = true;
                                }
                                ++points;
                                endedWrong += curve + cancelled + timedOut + darkChanged != 1;
                                wrongReason += lateChange;
                                madeUp += curve && (curveAt >= bound || curveAt >= cancelAt + hash || changed || heldUntil == never);
                                tooMany += looks > (bound - settled) / step + (settled - 20) / step + 6;
                                // The first look that finds the lock free. With a busy thread its time is not known this exactly.
                                int first = settled;
                                while (first < heldUntil && first < bound) first += step;
                                if (!busyUntil && !changed)
                                {
                                    const bool inTime = first < bound && first + hash < bound && first < cancelAt;
                                    lost += inTime && !curve;
                                    madeUp += !inTime && curve;
                                }
                                curves += curve;
                                curvesAfterAMiss += curve && misses;
                                cancels += cancelled;
                                timeouts += timedOut;
                                changes += darkChanged;
                            }
    ASSERT_EQ(10 * 8 * 2 * 3 * 4 * 3 * 2, points);
    ASSERT_EQ(0, lateReads);
    ASSERT_EQ(0, wrongReason);
    ASSERT_EQ(0, lost);
    ASSERT_EQ(0, madeUp);
    ASSERT_EQ(0, looksAfterCancel);
    ASSERT_EQ(0, endedWrong);
    ASSERT_EQ(0, tooMany);
    ASSERT_TRUE(curves > 100 && curvesAfterAMiss > 100 && timeouts > 100 && cancels > 100 && changes > 100);

    // The decision alone, for every millisecond around the limit and for limits down to none: a look again never comes after the limit.
    for (const int limit : {0, 1, 5, 10, 11, 5000})
        for (int at = qMax(0, limit - 30); at <= limit + 30; ++at)
        {
            const auto clock = [at]() -> qint64 { return at; };
            const int read = calibrationReadDelayMs(clock, limit, false), later = calibrationReadDelayMs(clock, limit, true);
            ASSERT_EQ(at < limit ? 0 : -1, read);
            ASSERT_TRUE(at < limit ? later >= 1 && later <= step && at + later <= limit : later == -1);
        }
}

// A read that starts inside the limit and is back inside it, on it or after it. The steps of the handler once more, with the real read, the
// real capture and a clock that the test moves: by the hash of the read, by the copy of the controls and by the capture of the match. The
// request ends by what the read found when the clock says so at that step, and else by the timeout, which has seen the preview. Swept: the
// start of the read, the three durations, what has changed, and whether the preview is looked at again after a held lock.
TEST(LookAssistDynamicPipeline, WhatAReadFindsCountsOnlyWhenItIsBackInsideTheLimit)
{
    using Sampler = DynamicLookAssistSampler;
    using namespace look_assist_lifecycle;
    enum Change { Nothing, Picture, Selection, Mode, Changes };
    constexpr int bound = 5000;
    RawStateOnly state;
    mlvObject_t *clip = state.clip.get();
    ReceiptSettings receipt;
    receipt.setRawFixesEnabled(true);
    receipt.setDualIso(1);
    int points = 0, wrong = 0, uncounted = 0, onLimit = 0, late = 0, ended[Changes] = {};
    for (const int change : {Nothing, Picture, Selection, Mode})
        for (const int start : {4900, 4959, 4960, 4961, 4995, 4998, 4999, 5000})
            for (const int hash : {0, 1, 2, 5, 39, 40, 41, 100})
                for (const int controls : {0, 1, 40})
                    for (const int capture : {0, 1, 40})
                        for (const bool again : {false, true})
                        {
                            state.load(1);
                            state.raw.diso_auto_correction = -1;
                            Sampler::RawRead request;
                            ASSERT_TRUE(request.take(clip));
                            // A changed selection decides only for a request whose dark frame was not known.
                            const QByteArray id = change == Selection ? Sampler::RawRead::unknownDarkFrame() : Sampler::darkFrameId(clip);
                            const QByteArray digest = change == Selection ? QByteArray() : request.darkFrameDigest();
                            if (change == Picture) state.load(2);
                            if (change == Mode) state.raw.diso_auto_correction = -2;

                            int now = start, seen = again ? 1 : 0;
                            bool finished = false;
                            std::string answer;
                            const auto waited = [&now]() -> qint64 { return now; };
                            const auto look = [&] {   // onFrameReady
                                if (calibrationReadDelayMs(waited, bound, false) < 0) return;
                                seen -= again;
                                Sampler::RawRead raw;
                                const bool known = raw.take(clip);
                                now += hash;
                                if (calibrationReadTooLate(waited, bound, seen)) return;
                                if (known && !raw.sameDarkFrame(id, digest)) { finished = true; answer = "dark_frame_changed"; return; }
                                now += controls;
                                if (calibrationReadTooLate(waited, bound, seen)) return;
                                if (id == Sampler::RawRead::unknownDarkFrame() && change == Selection) { finished = true; answer = "dark_frame_changed"; return; }
                                llrawproc_runtime_state_t cal{};
                                const Sampler::RawRead::Use use(raw);
                                const bool captured = known && Sampler::captureCalibration(clip, receipt, cal);
                                now += capture;
                                if (!captured) { answer = "not captured"; return; }
                                if (calibrationReadTooLate(waited, bound, seen)) return;
                                if (cal.diso_auto_correction != -1) { finished = true; answer = "calibration_mode_changed"; return; }
                                if (takeCalibrationPreview(finished, now, bound)) answer = "restart";
                            };
                            look();
                            if (!finished && answer.empty()) answer = dualIsoAutoCalibrationTimeoutReason(seen, false);

                            // The answer that the numbers give. A look that is not allowed to read has not seen a new preview.
                            const int decidedAt = start + hash + (change == Picture ? 0 : controls) + (change == Picture || change == Selection ? 0 : capture);
                            const char *const found[Changes] = {"restart", "dark_frame_changed", "dark_frame_changed", "calibration_mode_changed"};
                            const bool inTime = decidedAt < bound;
                            const bool counted = start < bound || again;
                            const std::string expected = inTime ? found[change] : counted ? "ui_unsynced" : "no_preview";
                            wrong += answer != expected;
                            uncounted += !inTime && seen != int(counted);
                            ++points;
                            onLimit += decidedAt == bound && start < bound;
                            late += decidedAt > bound && start < bound;
                            ended[change] += inTime;
                        }
    ASSERT_EQ(4 * 8 * 8 * 3 * 3 * 2, points);
    ASSERT_EQ(0, wrong);
    ASSERT_EQ(0, uncounted);
    ASSERT_TRUE(onLimit > 50 && late > 500);
    for (const int inTime : ended) ASSERT_TRUE(inTime > 100);

    // The question alone, on both sides of limits down to none.
    for (const int limit : {0, 1, 5, 10, 5000})
        for (int at = qMax(0, limit - 3); at <= limit + 3; ++at)
        {
            int seen = 4;
            ASSERT_EQ(at >= limit, calibrationReadTooLate([at]() -> qint64 { return at; }, limit, seen));
            ASSERT_EQ(at >= limit ? 5 : 4, seen);
        }
}

// A start that is not a click, while another thread holds the lock from before it. The request reads its dark frame without waiting: it is
// not known then, and a later read cannot find it changed (the window compares the selection of the file instead). With no time left the
// lock is not even tried.
TEST(LookAssistDynamicPipeline, AStartThatIsNoClickNeverWaitsForTheRawState)
{
    using Sampler = DynamicLookAssistSampler;
    RawStateOnly state;
    mlvObject_t *clip = state.clip.get();
    state.load(3);
    const QByteArray plain = Sampler::darkFrameId(clip);
    struct Request { QByteArray id, digest; };
    const auto request = [&](bool mayRead) {   // the lines of the window
        Sampler::RawRead own;
        const Sampler::RawRead::Use use(own.takeOrUnknown(clip, mayRead));
        const QByteArray id = Sampler::darkFrameId(clip);
        const auto *read = Sampler::RawRead::inUse(clip);
        return Request{id, read ? read->darkFrameDigest() : QByteArray()};
    };

    // When a read waits for the lock, nobody tells the holder to let go, and it does so after 3000 ms.
    std::mutex mutex;
    std::condition_variable changed;
    bool held = false, release = false, waitedFor = false;
    std::thread holder([&] {
        pthread_mutex_lock(&clip->llrawproc_mutex);
        std::unique_lock<std::mutex> lock(mutex);
        held = true;
        changed.notify_all();
        waitedFor = !changed.wait_for(lock, std::chrono::milliseconds(3000), [&] { return release; });
        pthread_mutex_unlock(&clip->llrawproc_mutex);
    });
    {
        std::unique_lock<std::mutex> lock(mutex);
        changed.wait(lock, [&] { return held; });
    }
    const Request refused = request(true);
    {
        std::lock_guard<std::mutex> lock(mutex);
        release = true;
    }
    changed.notify_all();
    holder.join();
    ASSERT_FALSE(waitedFor);
    ASSERT_TRUE(refused.id == Sampler::RawRead::unknownDarkFrame() && refused.digest.isEmpty());

    // Free again: known, id and digest. With no time left: not known, although the lock is free.
    const Request known = request(true), late = request(false);
    ASSERT_TRUE(known.id == plain && !known.digest.isEmpty());
    ASSERT_TRUE(late.id == Sampler::RawRead::unknownDarkFrame() && late.digest.isEmpty());
    ASSERT_TRUE(Sampler::RawRead::inUse(clip) == nullptr && Sampler::darkFrameId(clip) == plain);
    for (const uint16_t value : {0, 3, 4})
    {
        state.load(value);
        Sampler::RawRead later;
        ASSERT_TRUE(later.take(clip));
        ASSERT_TRUE(Sampler::darkFrameId(clip) != Sampler::RawRead::unknownDarkFrame());
        ASSERT_TRUE(later.sameDarkFrame(refused.id, refused.digest));
        ASSERT_EQ(value == 3, later.sameDarkFrame(known.id, known.digest));
    }
}

namespace {

// Another thread has the lock of the RAW state from here until letGo(). It only tries for the lock, and lets go by itself after 10 s, so a
// read that waits for the lock ends too, and ok() is false then. ok(): it had the lock from before the constructor was back until letGo().
class HeldRawState
{
public:
    explicit HeldRawState(mlvObject_t *clip)
        : m_thread([this, clip] {
              const bool got = pthread_mutex_trylock(&clip->llrawproc_mutex) == 0;
              std::unique_lock<std::mutex> lock(m_mutex);
              m_tried = true;
              m_got = got;
              m_changed.notify_all();
              if (!got) return;
              const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(10);
              // A release that comes after the end is none, also when this thread sees both at once.
              m_told = m_changed.wait_until(lock, end, [this] { return m_release; }) && m_releasedAt < end;
              pthread_mutex_unlock(&clip->llrawproc_mutex);
          })
    {
        std::unique_lock<std::mutex> lock(m_mutex);
        m_inTime = m_changed.wait_for(lock, std::chrono::seconds(10), [this] { return m_tried; }) && m_got;
    }
    ~HeldRawState() { letGo(); }
    void letGo()
    {
        if (!m_thread.joinable()) return;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_release = true;
            m_releasedAt = std::chrono::steady_clock::now();
        }
        m_changed.notify_all();
        m_thread.join();
    }
    bool ok() const { return m_inTime && m_told; }   // after letGo()

private:
    std::mutex m_mutex;
    std::condition_variable m_changed;
    bool m_tried = false, m_got = false, m_inTime = false, m_told = false, m_release = false;
    std::chrono::steady_clock::time_point m_releasedAt;
    std::thread m_thread;
};

// The jobs for which the worker of this one sampler opens the clip while this lives, as the worker has them. Read them when it is idle.
struct WorkedJobs
{
    static const DynamicLookAssistSampler *&only() { static const DynamicLookAssistSampler *sampler = nullptr; return sampler; }
    static std::vector<DynamicLookAssistSampler::Job> &jobs()
    {
        static std::vector<DynamicLookAssistSampler::Job> all;
        return all;
    }
    explicit WorkedJobs(const DynamicLookAssistSampler &sampler)
    {
        jobs().clear();
        only() = &sampler;
        DynamicLookAssistSampler::jobWatchForTest() = [](const DynamicLookAssistSampler &from, const DynamicLookAssistSampler::Job &job) {
            if (&from == only()) jobs().push_back(job);
        };
    }
    ~WorkedJobs()
    {
        DynamicLookAssistSampler::jobWatchForTest() = nullptr;
        only() = nullptr;
    }
};

struct Sampled
{
    DynamicLookAssistSampler::Job job;   // as fillDarkFrame() left it
    int worked = 0;                      // how often the worker went on to the clip of the job
    QByteArray received;                 // the digest that the job had then
    int answers = 0;
    bool success = false;
};

// The start of the sampler: fillDarkFrame(), which the window calls for its job, and then the real sampler with that job. The job names no
// clip, so a worker that goes on with it ends at the open, and no file is touched. read: the read that is in use for it, null for none.
// held: another thread has the lock meanwhile. saved: the receipt of the job. The window is not run here: that it calls fillDarkFrame() on
// the job that it submits, with the read of its click in use, is held by the source checks in tests/console/test_look_assist_scene.cpp.
Sampled sampleWith(RawStateOnly &state, const DynamicLookAssistSampler::RawRead *read, bool held, const ReceiptSettings &saved = {})
{
    using Sampler = DynamicLookAssistSampler;
    mlvObject_t *clip = state.clip.get();
    Sampled out;
    QObject receiver;
    Sampler sampler;
    const WorkedJobs worked(sampler);
    std::unique_ptr<HeldRawState> holder;
    if (held) holder = std::make_unique<HeldRawState>(clip);
    {
        std::optional<Sampler::RawRead::Use> use;
        if (read) use.emplace(*read);
        out.job.cutOut0 = 1;
        out.job.receipt = saved;
        Sampler::fillDarkFrame(out.job, clip, QStringLiteral("dark"));
        sampler.start(out.job, &receiver, [&](const Sampler::Result &result) { ++out.answers; out.success = result.success; });
    }
    if (holder) holder->letGo();
    ASSERT_TRUE(sampler.waitForIdle(30000));
    ASSERT_TRUE(!holder || holder->ok());
    QCoreApplication::processEvents();
    out.worked = int(WorkedJobs::jobs().size());
    if (out.worked) out.received = WorkedJobs::jobs().front().expectedDarkFrame;
    return out;
}

} // namespace

// The click reads the RAW state, and then another thread takes the lock. A job made after that still gets the digest that the click has
// read, and the worker of the sampler goes on with that same digest. Without the read of the click a held lock leaves the job with none, and
// the worker refuses a job that needs one.
TEST(LookAssistDynamicPipeline, TheSamplerGetsTheDarkFrameDigestOfTheClickWhileAnotherThreadHoldsTheRawState)
{
    using Sampler = DynamicLookAssistSampler;
    for (const uint16_t picture : {0, 3})   // 0: no dark frame is loaded
        for (const bool held : {false, true})
        {
            RawStateOnly state;
            state.load(picture);
            const QByteArray shown = ReceiptApplier::loadedDarkFrameDigest(state.clip.get());
            ASSERT_EQ(picture == 0, shown.isEmpty());
            Sampler::RawRead click;
            ASSERT_TRUE(click.take(state.clip.get()));
            const Sampled look = sampleWith(state, &click, held);
            ASSERT_EQ(picture != 0, look.job.requireDarkFrame);
            ASSERT_TRUE(look.job.expectedDarkFrame == shown);
            ASSERT_EQ(1, look.worked);
            ASSERT_TRUE(look.received == shown);
            ASSERT_TRUE(look.answers == 1 && !look.success);      // there is no clip to open

            const bool refused = picture && held;
            const Sampled noClick = sampleWith(state, nullptr, held);
            ASSERT_TRUE(noClick.job.expectedDarkFrame == (refused ? QByteArray() : shown));
            ASSERT_EQ(refused ? 0 : 1, noClick.worked);
            ASSERT_TRUE(noClick.received == noClick.job.expectedDarkFrame);
            ASSERT_TRUE(noClick.answers == 1 && !noClick.success);
        }
}

// The whole of what the start fills in from the click, for every receipt that it can come with. The digest that the receipt was saved with
// counts only for the file that is selected now, and the worker refuses the job when it is another one than that of the click. With the RAW
// fixes off the job needs no dark frame, whatever is loaded.
TEST(LookAssistDynamicPipeline, TheSamplerJobIsFilledFromTheClickAndRefusedWithAnotherSavedDarkFrame)
{
    using Sampler = DynamicLookAssistSampler;
    int refusals = 0;
    for (const bool fixes : {true, false})
        for (const bool held : {false, true})
            for (const bool sameFile : {true, false})
                for (const int saved : {0, 1, 2})   // the digest in the receipt: none, that of the click, another one
                {
                    RawStateOnly state;
                    state.load(3);
                    const QByteArray digest = ReceiptApplier::loadedDarkFrameDigest(state.clip.get());
                    ASSERT_FALSE(digest.isEmpty());
                    state.raw.fix_raw = fixes;
                    Sampler::RawRead click;
                    ASSERT_TRUE(click.take(state.clip.get()));
                    ReceiptSettings receipt;
                    receipt.setDarkFrameFileName(sameFile ? QStringLiteral("dark") : QStringLiteral("other"));
                    const QString hex = saved == 0 ? QString() : saved == 1 ? QString::fromLatin1(digest.toHex()) : QStringLiteral("00ff");
                    receipt.setDarkFrameDigest(hex);

                    Sampled look = sampleWith(state, &click, held, receipt);
                    const bool refused = fixes && sameFile && saved == 2;
                    ASSERT_EQ(fixes, look.job.requireDarkFrame);
                    ASSERT_TRUE(look.job.expectedDarkFrame == (fixes && !refused ? digest : QByteArray()));
                    ASSERT_EQ(refused ? 0 : 1, look.worked);
                    ASSERT_TRUE(look.received == look.job.expectedDarkFrame);
                    ASSERT_TRUE(look.answers == 1 && !look.success);
                    ASSERT_EQ(fixes, look.job.receipt.rawFixesEnabled());
                    ASSERT_EQ(fixes ? 1 : 0, look.job.receipt.darkFrameEnabled());
                    ASSERT_TRUE(look.job.receipt.darkFrameFileName() == (fixes ? QStringLiteral("dark") : QString()));
                    ASSERT_TRUE(look.job.receipt.darkFrameDigest() == (fixes && sameFile ? hex : QString()));
                    refusals += refused;
                }
    ASSERT_EQ(2, refusals);
}

// The dark frame changes between the click and the start. A later read is not the same dark frame as that of the click, which is what ends
// the wait for the HQ match without a start. A start at once still gives the sampler the digest of the click, so the job is marked with
// another digest than that of the dark frame which is loaded by then. When none is selected by then, the job needs none and has none.
TEST(LookAssistDynamicPipeline, TheSamplerNeverGetsAChangedDarkFrameForTheOneOfTheClick)
{
    using Sampler = DynamicLookAssistSampler;
    for (const uint16_t later : {3, 4, 0})   // the same picture, another one, none
        for (const bool held : {false, true})
        {
            RawStateOnly state;
            mlvObject_t *clip = state.clip.get();
            state.load(3);
            Sampler::RawRead click, restart;
            ASSERT_TRUE(click.take(clip));
            const QByteArray id = Sampler::darkFrameId(clip);
            const QByteArray digest = click.darkFrameDigest();
            ASSERT_FALSE(digest.isEmpty());
            state.load(later);
            const QByteArray shown = ReceiptApplier::loadedDarkFrameDigest(clip);
            ASSERT_EQ(later == 3, shown == digest);

            ASSERT_TRUE(restart.take(clip));
            ASSERT_EQ(later == 3, restart.sameDarkFrame(id, digest));
            const Sampled again = sampleWith(state, &restart, held);
            ASSERT_TRUE(again.worked == 1 && again.job.expectedDarkFrame == shown && again.received == shown);

            const Sampled atOnce = sampleWith(state, &click, held);
            ASSERT_EQ(later != 0, atOnce.job.requireDarkFrame);
            ASSERT_TRUE(atOnce.job.expectedDarkFrame == (later ? digest : QByteArray()));
            ASSERT_TRUE(atOnce.worked == 1 && atOnce.received == atOnce.job.expectedDarkFrame);
            ASSERT_EQ(later != 4, atOnce.received == shown);
        }
}

// A solver's curve for editing keeps the dark frame that the solver had. With the same one on screen the curve can get its credit. With
// another one, or none, the job is the same and only the credit is lost.
TEST(LookAssistDynamicPipeline, TheSolversCurveKeepsItsDarkFrameAndLosesOnlyTheCreditToAnotherOne)
{
    using Sampler = DynamicLookAssistSampler;
    for (const uint16_t later : {3, 4, 0})   // on screen by now: the same picture, another one, none
        for (const bool fixes : {true, false})
        {
            RawStateOnly state;
            mlvObject_t *clip = state.clip.get();
            state.load(3);
            const QByteArray digest = ReceiptApplier::loadedDarkFrameDigest(clip);
            ASSERT_FALSE(digest.isEmpty());
            Sampler::Job job;
            job.rawStateMatches = true;
            job.receipt.setRawFixesEnabled(fixes);
            job.receipt.setDarkFrameEnabled(1);
            job.receipt.setDarkFrameDigest(QString::fromLatin1(digest.toHex()));
            state.load(later);
            Sampler::fillDarkFrame(job, clip, QStringLiteral("other"), true);
            ASSERT_EQ(fixes, job.requireDarkFrame);
            ASSERT_TRUE(job.expectedDarkFrame == (fixes ? digest : QByteArray()));
            ASSERT_EQ(!fixes || later == 3, job.rawStateMatches);
            ASSERT_TRUE(job.receipt.darkFrameDigest() == QString::fromLatin1(digest.toHex()));
        }
}

// The credit of the private solve and the match that it is for come from one read under the lock. While another thread holds that lock,
// for example half way through writing a match, there is no credit and no wait.
TEST(LookAssistDynamicPipeline, ThePrivateSolveGetsNoCreditWhileAnotherThreadHoldsTheRawState)
{
    using Sampler = DynamicLookAssistSampler;
    RawStateOnly state;
    mlvObject_t *clip = state.clip.get();
    const llrawprocObject_t measured = state.raw;
    bool credit = false;
    int runs = 0;
    llrawproc_runtime_state_t seen{};
    const auto decide = [&] {
        credit = false;
        return Sampler::RawRead::whileStill(clip, [&](const llrawproc_runtime_state_t &now) {
            ++runs;
            seen = now;
            credit = Sampler::measuredAsOnScreen(measured, *clip->llrawproc);
        });
    };
    state.match(-3, -2.9, 12);
    ASSERT_TRUE(decide() && credit && runs == 1);
    ASSERT_TRUE(seen.diso_pattern == -3 && seen.diso_auto_correction == -1 && seen.diso_ev_correction == -2.9 && seen.diso_black_delta == 12);
    const auto proved = seen;

    // The holder writes the pattern, then waits before it writes the rest. When somebody waits for the lock, nobody tells it to go on.
    std::mutex mutex;
    std::condition_variable moved;
    bool half = false, release = false, waitedFor = false;
    std::thread holder([&] {
        pthread_mutex_lock(&clip->llrawproc_mutex);
        std::unique_lock<std::mutex> lock(mutex);
        state.raw.diso_pattern = -2;
        half = true;
        moved.notify_all();
        waitedFor = !moved.wait_for(lock, std::chrono::milliseconds(3000), [&] { return release; });
        state.raw.diso_ev_correction = -4.0;
        state.raw.diso_black_delta = 30;
        pthread_mutex_unlock(&clip->llrawproc_mutex);
    });
    {
        std::unique_lock<std::mutex> lock(mutex);
        moved.wait(lock, [&] { return half; });
    }
    const bool decided = decide();
    const bool creditWhileHeld = credit;
    Sampler::RawRead late;
    const bool boundWhileHeld = late.takeUnchanged(clip, proved);
    {
        std::lock_guard<std::mutex> lock(mutex);
        release = true;
    }
    moved.notify_all();
    holder.join();
    ASSERT_FALSE(waitedFor);
    ASSERT_TRUE(!decided && !creditWhileHeld && !boundWhileHeld);
    ASSERT_EQ(1, runs);

    // Free again. The new match gets its own credit, and the credit of before does not bind to it.
    ASSERT_FALSE(late.takeUnchanged(clip, proved));
    ASSERT_TRUE(decide() && credit && seen.diso_ev_correction == -4.0);
    ASSERT_TRUE(late.takeUnchanged(clip, seen));
}

// The later bind takes the credit only for the match that the credit is for: each part of it alone is enough to decline.
TEST(LookAssistDynamicPipeline, ThePrivateSolveBindsOnlyToTheMatchItsCreditIsFor)
{
    using Sampler = DynamicLookAssistSampler;
    int equal = 0, declined = 0;
    for (const int method : {-1, -2})
        for (const int patternA : {-3, 0, 2}) for (const int patternB : {-3, 0, 2})
            for (const double evA : {1.0, -2.9}) for (const double evB : {1.0, -2.9})
                for (const int blackA : {-1, 12}) for (const int blackB : {-1, 12})
                    for (const int methodB : {-1, -2})
                    {
                        RawStateOnly state;
                        state.raw.diso_auto_correction = method;
                        state.match(patternA, evA, blackA);
                        llrawproc_runtime_state_t credited{};
                        ASSERT_TRUE(Sampler::RawRead::whileStill(state.clip.get(), [&](const llrawproc_runtime_state_t &now) { credited = now; }));
                        state.raw.diso_auto_correction = methodB;
                        state.match(patternB, evB, blackB);
                        state.raw.dng_white_level = 999;   // a level that every frame writes is no part of the match
                        const bool same = method == methodB && patternA == patternB && evA == evB && blackA == blackB;
                        Sampler::RawRead read;
                        ASSERT_EQ(same, read.takeUnchanged(state.clip.get(), credited));
                        ++(same ? equal : declined);
                    }
    ASSERT_TRUE(equal == 24 && declined == 552);
    // Without a RAW state there is nothing to read.
    Sampler::RawRead read;
    ASSERT_FALSE(read.takeUnchanged(nullptr, {}));
    ASSERT_FALSE(Sampler::RawRead::whileStill(nullptr, [](const llrawproc_runtime_state_t &) {}));
}

// The solve on the export's private clip counts as the measurement of the grade on screen only for the same RAW state.
TEST(LookAssistDynamicPipeline, ThePrivateSolveProvesOnlyTheRawStateItMeasured)
{
    llrawprocObject_t measured{};
    measured.fix_raw = 1;
    measured.dual_iso = 1;
    measured.diso_auto_correction = -1;
    measured.diso_ev_correction = 1;
    measured.diso_black_delta = -1;
    llrawprocObject_t screen = measured;
    // On screen the automatic match has been worked out from a frame, and the solve may have changed the chroma smoothing.
    screen.diso_pattern = -3;
    screen.diso_ev_correction = -2.9;
    screen.diso_black_delta = 12;
    screen.chroma_smooth = 3;
    ASSERT_TRUE(DynamicLookAssistSampler::measuredAsOnScreen(measured, screen));

    const auto refused = [&](const std::function<void(llrawprocObject_t &)> &change) {
        llrawprocObject_t other = screen;
        change(other);
        return !DynamicLookAssistSampler::measuredAsOnScreen(measured, other);
    };
    ASSERT_TRUE(refused([](llrawprocObject_t &raw) { raw.diso_pattern = 2; }));            // a pattern set by hand
    ASSERT_TRUE(refused([](llrawprocObject_t &raw) { raw.diso_auto_correction = 1; }));    // no automatic match
    ASSERT_TRUE(refused([](llrawprocObject_t &raw) { raw.diso_auto_correction = -2; }));   // the other method
    ASSERT_TRUE(refused([](llrawprocObject_t &raw) { raw.dual_iso = 2; }));
    ASSERT_TRUE(refused([](llrawprocObject_t &raw) { raw.dual_iso = 0; }));
    ASSERT_TRUE(refused([](llrawprocObject_t &raw) { raw.diso_averaging = 1; }));
    ASSERT_TRUE(refused([](llrawprocObject_t &raw) { raw.diso_alias_map = 1; }));
    ASSERT_TRUE(refused([](llrawprocObject_t &raw) { raw.diso_frblending = 1; }));
    ASSERT_TRUE(refused([](llrawprocObject_t &raw) { raw.fix_raw = 0; }));
    ASSERT_TRUE(refused([](llrawprocObject_t &raw) { raw.vertical_stripes = 1; }));
    ASSERT_TRUE(refused([](llrawprocObject_t &raw) { raw.focus_pixels = 1; }));
    ASSERT_TRUE(refused([](llrawprocObject_t &raw) { raw.fpi_method = 1; }));
    ASSERT_TRUE(refused([](llrawprocObject_t &raw) { raw.bad_pixels = 1; }));
    ASSERT_TRUE(refused([](llrawprocObject_t &raw) { raw.bps_method = 1; }));
    ASSERT_TRUE(refused([](llrawprocObject_t &raw) { raw.bpi_method = 1; }));
    ASSERT_TRUE(refused([](llrawprocObject_t &raw) { raw.pattern_noise = 1; }));
    ASSERT_TRUE(refused([](llrawprocObject_t &raw) { raw.deflicker_target = 1; }));
    ASSERT_TRUE(refused([](llrawprocObject_t &raw) { raw.dark_frame = 1; }));
    // The same mode on both clips does not say that both have the same external picture. An internal one belongs to the clip.
    measured.dark_frame = screen.dark_frame = 1;
    ASSERT_FALSE(DynamicLookAssistSampler::measuredAsOnScreen(measured, screen));
    measured.dark_frame = screen.dark_frame = 2;
    ASSERT_TRUE(DynamicLookAssistSampler::measuredAsOnScreen(measured, screen));
    measured.dark_frame = screen.dark_frame = 0;

    // Fast is read with the pattern set by hand. A detected one (negative) and none are both the automatic pattern.
    measured.dual_iso = screen.dual_iso = 2;
    ASSERT_TRUE(DynamicLookAssistSampler::measuredAsOnScreen(measured, screen));
    screen.diso_pattern = 2;
    ASSERT_FALSE(DynamicLookAssistSampler::measuredAsOnScreen(measured, screen));
    measured.diso_pattern = 2;
    ASSERT_TRUE(DynamicLookAssistSampler::measuredAsOnScreen(measured, screen));
    // With the RAW corrections off on both, none of their settings is in the picture.
    measured.fix_raw = screen.fix_raw = 0;
    screen.bad_pixels = 1;
    ASSERT_TRUE(DynamicLookAssistSampler::measuredAsOnScreen(measured, screen));
}

TEST(LookAssistDynamicPipeline, MissingSampleCannotPublishAnAnchorOnlyCurve)
{
    const QString path = repo_file_path(QStringLiteral("tests/fixtures/clips/large_dual_iso.mlv"));
    if (!QFile::exists(path)) SKIP_TEST("large_dual_iso.mlv fixture not available");
    auto *clip = DynamicLookAssistSampler::openPrivateClipForSampling(path);
    ASSERT_TRUE(clip != nullptr);
    auto *proc = initProcessingObject();
    ASSERT_TRUE(proc != nullptr);
    setMlvProcessing(clip, proc);
    ReceiptSettings live;
    live.setRawFixesEnabled(false);
    ReceiptApplier::applyToMlv(&live, clip, proc);
    processingSetExposureStops(proc, receipt_grade::exposureStops(140));
    processingSetWhiteBalance(proc, 5600, 0.0);
    LookAssistDynamicConfig config;
    config.sampleIntervalSeconds = 0.01;
    LookAssistKeyframeCurve curve;
    bool measured = false;
    auto sample = [&] {
        return ReceiptApplier::sampleDynamicLookAssistCurve(
            clip, proc, 0, 1, LookAssistKeyframe{0, 140, 5600, 0}, LookAssistWhiteBalanceBounds{},
            8, 1, config, &curve, nullptr, nullptr, {}, nullptr, nullptr, &measured);
    };
    ASSERT_TRUE(sample());
    ASSERT_TRUE(measured);
    // The deadline passes before the first sample, after each of the others, or after the last one, which is too late as well.
    for (int inTime = 0; inTime <= 2; ++inTime)
    {
        int done = 0, total = 0;
        measured = true;
        const bool late = ReceiptApplier::sampleDynamicLookAssistCurve(
            clip, proc, 0, 1, LookAssistKeyframe{0, 140, 5600, 0}, LookAssistWhiteBalanceBounds{},
            8, 1, config, &curve, [&] { return done >= inTime; }, [&](int n, int of) { done = n; total = of; },
            {}, nullptr, nullptr, &measured);
        ASSERT_FALSE(late);
        ASSERT_FALSE(measured);
        ASSERT_TRUE(curve.isEmpty());
        ASSERT_EQ(inTime, done);
        ASSERT_EQ(inTime ? 2 : 0, total);
    }
    // It passes while the curve is built from all of them: that curve is not handed over.
    measured = true;
    const bool built = ReceiptApplier::sampleDynamicLookAssistCurve(
        clip, proc, 0, 1, LookAssistKeyframe{0, 140, 5600, 0}, LookAssistWhiteBalanceBounds{},
        8, 1, config, &curve, [&] { return !curve.isEmpty(); }, nullptr, {}, nullptr, nullptr, &measured);
    ASSERT_FALSE(built);
    ASSERT_FALSE(measured);
    ASSERT_TRUE(curve.isEmpty());
    // Change only the in-memory index of this private handle.
    clip->video_index[1].frame_offset = uint64_t(1) << 40;
    const bool ok = sample();
    freeMlvObject(clip);
    processingFreeClone(proc);
    ASSERT_FALSE(ok);
    ASSERT_FALSE(measured);
    ASSERT_TRUE(curve.isEmpty());
}

TEST(LookAssistDynamicPipeline, ParallelDualIsoCurveMatchesSingleConfiguredHandle)
{
    DynamicLookAssistSampler::Job job;
    job.clipPath = repo_file_path(QStringLiteral("tests/fixtures/clips/large_dual_iso.mlv"));
    if (!QFile::exists(job.clipPath)) SKIP_TEST("large_dual_iso.mlv fixture not available");
    job.receipt.setLookAssistEnabled(true);
    job.receipt.setLookAssistDynamic(true);
    job.receipt.setRawFixesEnabled(true);
    job.receipt.setDualIso(1);
    job.receipt.setDualIsoAutoCorrected(1);
    job.receipt.setChromaSmooth(1);
    job.receiptIdentity = &job.receipt;
    job.anchorKeyframe = LookAssistKeyframe{0, 140, 5600, 0};
    job.workerCount = 2; // Exercise parallel sampling even on small CI runners.
    job.config.maxKeyframes = 5;
    job.config.sampleIntervalSeconds = 0.06;
    job.downscaleFactor = 8;

    mlvObject_t *clip = DynamicLookAssistSampler::openPrivateClipForSampling(job.clipPath);
    ASSERT_TRUE(clip != nullptr);
    processingObject_t *proc = initProcessingObject();
    ASSERT_TRUE(proc != nullptr);
    setMlvProcessing(clip, proc);
    setMlvCpuCores(clip, 2);
    job.cutOut0 = static_cast<int>(getMlvFrames(clip)) - 1;
    ASSERT_TRUE(lookAssistDynamicSampleFrames(0, job.cutOut0, getMlvFramerate(clip), job.config).size() >= 4);
    ReceiptSettings receipt = job.receipt;
    ReceiptApplier::applyToMlv(&receipt, clip, proc);
    ReceiptApplier::applyLookAssistGradeToProcessing(&receipt, proc);
    processingSetExposureStops(proc, receipt_grade::exposureStops(job.anchorKeyframe.exposure));
    processingSetWhiteBalance(proc, job.anchorKeyframe.temperature, 0.0);
    LookAssistKeyframeCurve serial;
    int serialWorkers = 0;
    const bool ok = ReceiptApplier::sampleDynamicLookAssistCurve(
        clip, proc, 0, job.cutOut0, job.anchorKeyframe, job.wbBounds,
        job.downscaleFactor, 2, job.config, &serial, nullptr, nullptr, {}, &serialWorkers);
    freeMlvObject(clip);
    processingFreeClone(proc);
    ASSERT_TRUE(ok);
    ASSERT_EQ(1, serialWorkers);

    DynamicLookAssistSampler sampler;
    DynamicLookAssistSampler::Result parallel;
    QObject receiver;
    sampler.start(job, &receiver, [&](const DynamicLookAssistSampler::Result &r) { parallel = r; });
    ASSERT_TRUE(sampler.waitForIdle(90000));
    QCoreApplication::processEvents();
    ASSERT_TRUE(parallel.success);
    // A failed second open or clone can silently run the serial path.
    ASSERT_EQ(2, parallel.workersStarted);
    ASSERT_EQ(2, parallel.workersSampled);
    ASSERT_EQ(serial.serialize().toStdString(), parallel.curve.serialize().toStdString());

    // External validation can change between two private opens. Even when the
    // first open falls back to no correction, never try a second validation.
    QTemporaryDir empty;
    ASSERT_TRUE(empty.isValid());
    job.receipt.setDarkFrameEnabled(1);
    job.receipt.setDarkFrameFileName(empty.filePath(QStringLiteral("! Dark.mlv")));
    DynamicLookAssistSampler::Result external;
    sampler.start(job, &receiver, [&](const DynamicLookAssistSampler::Result &r) { external = r; });
    ASSERT_TRUE(sampler.waitForIdle(90000));
    QCoreApplication::processEvents();
    ASSERT_FALSE(external.success);
    ASSERT_FALSE(external.allSamplesMeasured);
    ASSERT_TRUE(external.curve.isEmpty());
}

// Adversary A2 on b718561c (LOOK-ASSIST-APPLY-79S-ON-MASTER-1): the system gives a thread to some of the workers only, or to none. The
// one that asked does the work of the others, so the curve and the counts are the same, and no started thread is left behind.
TEST(LookAssistDynamicPipeline, WorkersWithoutAThreadAreDoneByTheOneThatAsked)
{
    DynamicLookAssistSampler::Job job;
    job.clipPath = repo_file_path(QStringLiteral("tests/fixtures/clips/large_dual_iso.mlv"));
    if (!QFile::exists(job.clipPath)) SKIP_TEST("large_dual_iso.mlv fixture not available");
    job.receipt.setLookAssistEnabled(true);
    job.receipt.setLookAssistDynamic(true);
    job.receipt.setRawFixesEnabled(true);
    job.receipt.setDualIso(1);
    job.receipt.setDualIsoAutoCorrected(1);
    job.receipt.setChromaSmooth(1);
    job.receiptIdentity = &job.receipt;
    job.anchorKeyframe = LookAssistKeyframe{0, 140, 5600, 0};
    job.workerCount = 4;
    job.config.maxKeyframes = 5;
    job.config.sampleIntervalSeconds = 0.06;   // 0.05 and less count as not set
    job.downscaleFactor = 8;
    mlvObject_t *clip = DynamicLookAssistSampler::openPrivateClipForSampling(job.clipPath);
    ASSERT_TRUE(clip != nullptr);
    job.cutOut0 = static_cast<int>(getMlvFrames(clip)) - 1;
    const size_t samples = lookAssistDynamicSampleFrames(0, job.cutOut0, getMlvFramerate(clip), job.config).size();
    freeMlvObject(clip);
    ASSERT_TRUE(samples >= 4);   // with fewer there is no team

    struct Undo { ~Undo() { ReceiptApplier::setWorkerThreadMakerForTests(nullptr); } } undo;
    DynamicLookAssistSampler::Result whole;
    for (const int refused : {0, 2, 13, 15})   // a bit for each worker, in the order in which they ask
    {
        int asked = 0;
        ReceiptApplier::setWorkerThreadMakerForTests([&](std::function<void()> work) {
            if (refused >> asked++ & 1) throw std::system_error(std::make_error_code(std::errc::resource_unavailable_try_again));
            return std::thread(std::move(work));
        });
        DynamicLookAssistSampler sampler;
        DynamicLookAssistSampler::Result result;
        sampler.start(job, nullptr, [&](const DynamicLookAssistSampler::Result &r) { result = r; });
        ASSERT_TRUE(sampler.waitForIdle(90000));
        ASSERT_EQ(4, asked);
        ASSERT_TRUE(result.success);
        ASSERT_EQ(4, result.workersStarted);
        if (!refused) whole = result;
        ASSERT_EQ(whole.workersSampled, result.workersSampled);
        ASSERT_EQ(whole.allSamplesMeasured, result.allSamplesMeasured);
        ASSERT_EQ(whole.curve.serialize().toStdString(), result.curve.serialize().toStdString());
    }
}

TEST(LookAssistDynamicPipeline, MultiFrameBackgroundSamplerFullOpenAndCleanStopJoin)
{
    const QString clipPath = repo_file_path(QStringLiteral("tests/fixtures/clips/tiny_dual_iso.mlv"));
    ASSERT_FALSE(clipPath.isEmpty());
    if (!QFile::exists(clipPath))
    {
        SKIP_TEST("tiny_dual_iso.mlv fixture not available");
    }

    // Blocker #1 proof: openPrivateClipForSampling must open with full frame index (> 1 frame),
    // NOT MLV_OPEN_PREVIEW (which exposes only frame 0).
    mlvObject_t *opened = DynamicLookAssistSampler::openPrivateClipForSampling(clipPath);
    ASSERT_TRUE(opened != nullptr);
    const int totalFrames = static_cast<int>(getMlvFrames(opened));
    const double fps = getMlvFramerate(opened);
    freeMlvObject(opened);
    ASSERT_TRUE(totalFrames > 1);

    // Verify sample schedule spans frames > 0 with short interval.
    LookAssistDynamicConfig cfg;
    cfg.sampleIntervalSeconds = 0.01;
    const std::vector<int> schedule = lookAssistDynamicSampleFrames(0, totalFrames - 1, fps > 0.0 ? fps : 24.0, cfg);
    ASSERT_TRUE(schedule.size() >= 2);
    ASSERT_TRUE(schedule.back() > 0);

    // Run DynamicLookAssistSampler end-to-end across frames 0 .. totalFrames-1, then verify clean stopAndJoin().
    DynamicLookAssistSampler sampler;
    DynamicLookAssistSampler::Job job;
    job.clipPath = clipPath;
    job.receipt.setLookAssistEnabled(true);
    job.receipt.setLookAssistDynamic(true);
    job.receiptIdentity = &job.receipt;
    job.cutIn0 = 0;
    job.cutOut0 = totalFrames - 1;
    job.anchorKeyframe = LookAssistKeyframe{ 0, 0, 5600, 0 };
    job.config = cfg;
    job.downscaleFactor = 6;

    std::atomic<bool> completed{ false };
    DynamicLookAssistSampler::Result captured;
    QObject receiver;
    const uint64_t gen = sampler.start(
        job,
        &receiver,
        [&](const DynamicLookAssistSampler::Result &res)
        {
            captured = res;
            completed.store(true, std::memory_order_release);
        });
    ASSERT_TRUE(sampler.waitForIdle(30000));
    QCoreApplication::processEvents();
    ASSERT_TRUE(completed.load(std::memory_order_acquire));
    ASSERT_EQ(gen, captured.generation);
    ASSERT_TRUE(captured.success);
    ASSERT_FALSE(captured.cancelled);
    ASSERT_FALSE(captured.curve.isEmpty());

    // Rapid start -> cancel -> stopAndJoin lifecycle must never hang or deliver stale callbacks.
    std::atomic<int> cancelledHits{ 0 };
    sampler.start(job, &receiver, [&](const DynamicLookAssistSampler::Result &) {
        cancelledHits.fetch_add(1, std::memory_order_relaxed);
    });
    sampler.cancel();
    sampler.stopAndJoin();
    QCoreApplication::processEvents();
    ASSERT_EQ(0, cancelledHits.load(std::memory_order_relaxed));
}

// PLAYBACK-CUDA-BLUR-UPLOAD-STALL-CODE-1 r4: one clip, so the frames are sampled in turn. A progress count says that sample
// has finished: the clip file has been read for it. The player's silence limit on a sampler child relies on that.
TEST(LookAssistDynamicPipeline, ProgressIsReportedAfterTheSampleItCounts)
{
    const QString clipPath = repo_file_path(QStringLiteral("tests/fixtures/clips/tiny_dual_iso.mlv"));
    if (!QFile::exists(clipPath))
    {
        SKIP_TEST("tiny_dual_iso.mlv fixture not available");
    }
    mlvObject_t *mlv = DynamicLookAssistSampler::openPrivateClipForSampling(clipPath);
    ASSERT_TRUE(mlv != nullptr);
    ASSERT_TRUE(getMlvFrames(mlv) >= 2u);
    processingObject_t *proc = initProcessingObject();
    ASSERT_TRUE(proc != nullptr);
    setMlvProcessing(mlv, proc);

    LookAssistDynamicConfig cfg;
    cfg.sampleIntervalSeconds = 0.01;
    const LookAssistKeyframe anchor{ 1, 0, 5600, 0 };   // metered first; the first sample, frame 0, is another frame
    const LookAssistWhiteBalanceBounds bounds{ 2000, 10000, -100, 100 };
    LookAssistKeyframeCurve curve;
    long beforeFirst = -1;
    std::vector<long> atProgress;
    std::vector<int> counts;
    const bool ok = ReceiptApplier::sampleDynamicLookAssistCurve(
        mlv, proc, 0, 1, anchor, bounds, 6, 1, cfg, &curve,
        [&]() { if (beforeFirst < 0) beforeFirst = std::ftell(mlv->file[0]); return false; },
        [&](int completed, int) { counts.push_back(completed); atProgress.push_back(std::ftell(mlv->file[0])); });
    freeMlvObject(mlv);
    freeProcessingObject(proc);
    ASSERT_TRUE(ok);
    ASSERT_TRUE(beforeFirst >= 0);
    ASSERT_EQ(size_t(2), counts.size());
    for (size_t i = 0; i < counts.size(); ++i) ASSERT_EQ(static_cast<int>(i) + 1, counts[i]);
    ASSERT_TRUE(atProgress.front() != beforeFirst);
}

// A1 of the review of dcf2bd72. The sampler takes the Fast pattern from the controls, the picture on screen has the decoder's. An
// edit made while a frame was drawing used to stay on the control alone, and the curve measured with it was certified.
TEST(LookAssistDynamicPipeline, AFastPatternThatHasNotReachedTheDecoderIsNoGradeOnScreen)
{
    using Sampler = DynamicLookAssistSampler;
    auto *clip = Sampler::openPrivateClipForSampling(repo_file_path(QStringLiteral("tests/fixtures/clips/tiny_dual_iso.mlv")));
    ASSERT_TRUE(clip != nullptr);
    auto *proc = initProcessingObject();
    ASSERT_TRUE(proc != nullptr);
    setMlvProcessing(clip, proc);
    auto *raw = clip->llrawproc;
    raw->diso_validity = DISO_VALID;
    raw->diso1 = 100;
    raw->diso2 = 800;
    ReceiptSettings controls;
    controls.setRawFixesEnabled(true);
    controls.setDualIsoForced(DISO_VALID);
    controls.setDualIso(2);
    controls.setDarkFrameEnabled(0);
    const auto onScreen = [&] {
        llrawproc_runtime_state_t out{};
        out.diso_auto_correction = 1;
        const bool ok = Sampler::captureCalibration(clip, controls, out);
        const llrawproc_runtime_state_t none{};
        ASSERT_TRUE(llrpSharedRuntimeStateEqual(&none, &out));   // Fast has no calibration to hand on, now as before
        return ok;
    };

    // The order of the finding: idle with one pattern, another one chosen during a render, the end of that render.
    controls.setDualIsoPattern(3);
    auto applied = controls;
    ReceiptApplier::applyToMlv(&applied, clip, proc, nullptr, ReceiptApplier::DualIsoSelection::LiveControls);
    ASSERT_TRUE(onScreen());
    controls.setDualIsoPattern(4);
    ASSERT_FALSE(onScreen());
    raw->diso_pattern = dualIsoCorePatternFromUiIndex(4);
    ASSERT_TRUE(onScreen());

    // Every control against every state of the decoder. A pattern that it detected is negative, and the control shows its number.
    for (int shown = 0; shown <= 4; ++shown)
        for (int live = -4; live <= 4; ++live)
        {
            controls.setDualIsoPattern(shown);
            raw->diso_pattern = live;
            ASSERT_EQ(shown == std::abs(live), onScreen());
        }
    // No Dual ISO picture, no pattern to compare.
    controls.setDualIsoPattern(3);
    raw->diso_pattern = 4;
    controls.setRawFixesEnabled(false);
    ASSERT_TRUE(onScreen());
    controls.setRawFixesEnabled(true);
    controls.setDualIso(0);
    ASSERT_TRUE(onScreen());
    controls.setDualIso(2);
    ASSERT_FALSE(onScreen());
    raw->diso_validity = DISO_INVALID;
    ASSERT_TRUE(onScreen());
    freeMlvObject(clip);
    processingFreeClone(proc);
}

// A3 of the same review. The oracle runs the sampler's own scheduling by hand: worker number w starts with frame w of the cut, the
// anchor last, and a complete run metered every frame but the anchor. Those counts are accepted and no others.
TEST(LookAssistDynamicPipeline, OnlyTheCountsOfACompleteRunAreAccepted)
{
    using Sampler = DynamicLookAssistSampler;
    int legal = 0, refused = 0;
    for (int samples = 2; samples <= 12; ++samples)
        for (int asked = 1; asked <= 4; ++asked)
        {
            Sampler::Job job;
            job.workerCount = asked;
            job.cutOut0 = 99;
            const int most = samples < 4 ? 1 : asked;
            for (int started = 0; started <= 5; ++started)
                for (int sampled = 0; sampled <= 5; ++sampled)
                {
                    int metered = 0;
                    for (int worker = 0; worker < started; ++worker) metered += worker < samples - 1;
                    const bool real = started >= 1 && started <= most && sampled == metered;
                    ASSERT_EQ(real, Sampler::validMeasurementCounts(job, started, sampled, true, samples, samples - 1));
                    ASSERT_FALSE(Sampler::validMeasurementCounts(job, started, sampled, false, samples, samples - 1));
                    // Without the schedule a real run is still never refused, for a cut of this many frames or of many more.
                    job.cutOut0 = samples - 1;
                    if (real) ASSERT_TRUE(Sampler::validMeasurementCounts(job, started, sampled, true));
                    job.cutOut0 = 99;
                    if (real) ASSERT_TRUE(Sampler::validMeasurementCounts(job, started, sampled, true));
                    if (sampled < started && sampled < 3) ASSERT_FALSE(Sampler::validMeasurementCounts(job, started, sampled, true));
                    ++(real ? legal : refused);
                }
        }
    ASSERT_TRUE(legal > 80 && refused > 1000);
    // The case of the finding: four workers, one of which metered.
    Sampler::Job job;
    job.workerCount = 4;
    job.cutOut0 = 99;
    ASSERT_FALSE(Sampler::validMeasurementCounts(job, 4, 1, true));
    ASSERT_FALSE(Sampler::validMeasurementCounts(job, 4, 1, true, 48, 47));
}

// A4 of the same review. The sampler asks directly before each frame it reads. From the first yes on it reads nothing, the anchor
// that sets the target included, which used to be read before the first question. The file is wound back at the start and at the yes:
// two reads of one frame end at the same place, so the place alone would not show the second one. The decoder asks as well, before
// each of its own reads. The first round answers no throughout and counts the questions; every one of them is then answered yes once.
TEST(LookAssistDynamicPipeline, NoFrameIsReadOnceTheSamplerIsStopped)
{
    const QString clipPath = repo_file_path(QStringLiteral("tests/fixtures/clips/tiny_dual_iso.mlv"));
    if (!QFile::exists(clipPath)) SKIP_TEST("tiny_dual_iso.mlv fixture not available");
    int complete = 0;
    std::set<long> places;   // where the file stood at a yes
    for (int last = 0; last <= complete; ++last)   // the question that is answered yes, 0 for none
    {
        mlvObject_t *mlv = DynamicLookAssistSampler::openPrivateClipForSampling(clipPath);
        ASSERT_TRUE(mlv != nullptr);
        processingObject_t *proc = initProcessingObject();
        ASSERT_TRUE(proc != nullptr);
        setMlvProcessing(mlv, proc);
        LookAssistDynamicConfig cfg;
        cfg.sampleIntervalSeconds = 0.01;
        LookAssistKeyframeCurve curve;
        int asked = 0;
        std::rewind(mlv->file[0]);
        long stoppedAt = -1;
        const bool ok = ReceiptApplier::sampleDynamicLookAssistCurve(
            mlv, proc, 0, 1, LookAssistKeyframe{1, 0, 5600, 0}, LookAssistWhiteBalanceBounds{2000, 10000, -100, 100}, 6, 1, cfg, &curve,
            [&]() {
                if (++asked != last) return last && asked > last;
                stoppedAt = std::ftell(mlv->file[0]);
                std::rewind(mlv->file[0]);
                return true;
            });
        const long after = std::ftell(mlv->file[0]);
        freeMlvObject(mlv);
        freeProcessingObject(proc);
        ASSERT_EQ(last == 0, ok);
        ASSERT_EQ(ok, stoppedAt < 0);
        if (ok)
        {
            complete = asked;
            continue;
        }
        ASSERT_TRUE(curve.isEmpty());
        if (last == 1) ASSERT_EQ(0L, stoppedAt);   // nothing is read before the first question
        ASSERT_EQ(0L, after);
        places.insert(stoppedAt);
    }
    ASSERT_TRUE(complete >= 3);   // the anchor and the two samples, at least
    ASSERT_TRUE(places.size() >= 3);   // before any read, after the anchor and after the other sample
}

TEST(LookAssistDynamicPipeline, ThreadLocalProcessingOverrideIsolatesSharedProcessing)
{
    const QString clipPath = repo_file_path(QStringLiteral("tests/fixtures/clips/tiny_dual_iso.mlv"));
    ASSERT_FALSE(clipPath.isEmpty());
    if (!QFile::exists(clipPath))
    {
        SKIP_TEST("tiny_dual_iso.mlv fixture not available");
    }

    mlvObject_t *mlv = DynamicLookAssistSampler::openPrivateClipForSampling(clipPath);
    ASSERT_TRUE(mlv != nullptr);
    processingObject_t *sharedProc = initProcessingObject();
    ASSERT_TRUE(sharedProc != nullptr);
    setMlvProcessing(mlv, sharedProc);
    disableMlvCaching(mlv);
    setMlvCpuCores(mlv, 1);

    processingSetExposureStops(sharedProc, 0.0);
    processingSetWhiteBalance(sharedProc, 5500, 0.0);

    const int w = static_cast<int>(getMlvWidth(mlv));
    const int h = static_cast<int>(getMlvHeight(mlv));
    ASSERT_TRUE(w > 0 && h > 0);
    const size_t rgbBytes = static_cast<size_t>(w) * static_cast<size_t>(h) * 3u;
    std::vector<uint8_t> baseFrame(rgbBytes, 0);
    std::vector<uint8_t> overrideFrame(rgbBytes, 0);
    std::vector<uint8_t> afterFrame(rgbBytes, 0);

    getMlvProcessedFrame8(mlv, 0, baseFrame.data(), 1);

    processingObject_t *clone = processingCloneForAnalysis(sharedProc);
    ASSERT_TRUE(clone != nullptr);
    processingSetExposureStops(clone, 2.0);
    processingSetWhiteBalance(clone, 7500, 0.5);

    processingObject_t *prev = mlvSetThreadLocalProcessingOverride(clone);
    ASSERT_TRUE(prev == nullptr);
    getMlvProcessedFrame8(mlv, 0, overrideFrame.data(), 1);
    mlvSetThreadLocalProcessingOverride(prev);

    // Shared processingObject_t must remain 100% untouched.
    ASSERT_NEAR(0.0, sharedProc->exposure_stops, 1e-9);
    ASSERT_NEAR(5500.0, processingGetWhiteBalanceKelvin(sharedProc), 1e-6);
    ASSERT_NEAR(0.0, processingGetWhiteBalanceTint(sharedProc), 1e-6);

    // Override frame must differ from base frame (brighter due to +2 stops).
    uint64_t baseSum = 0, overrideSum = 0;
    for (size_t i = 0; i < rgbBytes; ++i)
    {
        baseSum += baseFrame[i];
        overrideSum += overrideFrame[i];
    }
    ASSERT_TRUE(overrideSum > baseSum);

    // Subsequent frame after clearing override must match base frame bit-for-bit (zero state bleed).
    getMlvProcessedFrame8(mlv, 0, afterFrame.data(), 1);
    ASSERT_TRUE(baseFrame == afterFrame);

    processingFreeClone(clone);
    freeMlvObject(mlv);
    freeProcessingObject(sharedProc);
}

TEST(LookAssistDynamicPipeline, HeadlessApplyPreservesSavedCurveAndCoversMasterFallback)
{
    const QString clipPath = repo_file_path(QStringLiteral("tests/fixtures/clips/tiny_dual_iso.mlv"));
    ASSERT_FALSE(clipPath.isEmpty());
    if (!QFile::exists(clipPath))
    {
        SKIP_TEST("tiny_dual_iso.mlv fixture not available");
    }

    mlvObject_t *mlv = DynamicLookAssistSampler::openPrivateClipForSampling(clipPath);
    ASSERT_TRUE(mlv != nullptr);
    processingObject_t *proc = initProcessingObject();
    ASSERT_TRUE(proc != nullptr);
    setMlvProcessing(mlv, proc);
    disableMlvCaching(mlv);
    setMlvCpuCores(mlv, 1);

    // 1. Saved dynamic curve (including manual trims) must be preserved verbatim by applyHeadlessLookAssist.
    const QString savedCurveStr = QStringLiteral("0:45:5250:-6;2:115:6350:8");
    ReceiptSettings savedReceipt;
    savedReceipt.setLookAssistEnabled(true);
    savedReceipt.setLookAssistDynamic(true);
    savedReceipt.setLookAssistKeyframes(savedCurveStr);
    ReceiptApplier::applyToMlv(&savedReceipt, mlv, proc);
    ASSERT_TRUE(ReceiptApplier::applyHeadlessLookAssist(&savedReceipt, mlv, proc, 0, false));
    ASSERT_EQ(savedCurveStr.toStdString(), savedReceipt.lookAssistKeyframes().toStdString());

    // 2. Empty dynamic curve on masterScenePass=true (daylight fallback path) must still sample a valid curve.
    ReceiptSettings fallbackReceipt;
    fallbackReceipt.setLookAssistEnabled(true);
    fallbackReceipt.setLookAssistDynamic(true);
    fallbackReceipt.setLookAssistKeyframes(QString());
    ReceiptApplier::applyToMlv(&fallbackReceipt, mlv, proc);
    ASSERT_TRUE(ReceiptApplier::applyHeadlessLookAssist(&fallbackReceipt, mlv, proc, 0, true));
    LookAssistKeyframeCurve parsedFallback;
    ASSERT_TRUE(LookAssistKeyframeCurve::parse(fallbackReceipt.lookAssistKeyframes(), &parsedFallback));
    ASSERT_FALSE(parsedFallback.isEmpty());

    freeMlvObject(mlv);
    freeProcessingObject(proc);
}

TEST(LookAssistDynamicPipeline, DynamicCinemaDngExportsReopenAndDecodeEveryFrame)
{
    const QString clipPath = repo_file_path(QStringLiteral("tests/fixtures/clips/tiny_dual_iso.mlv"));
    ASSERT_FALSE(clipPath.isEmpty());
    if (!QFile::exists(clipPath))
    {
        SKIP_TEST("tiny_dual_iso.mlv fixture not available");
    }

    mlvObject_t *mlv = DynamicLookAssistSampler::openPrivateClipForSampling(clipPath);
    ASSERT_TRUE(mlv != nullptr);
    const uint32_t totalFrames = getMlvFrames(mlv);
    ASSERT_TRUE(totalFrames >= 2u);
    const uint32_t exportCount = totalFrames > 4u ? 4u : totalFrames;
    processingObject_t *proc = initProcessingObject();
    ASSERT_TRUE(proc != nullptr);
    setMlvProcessing(mlv, proc);
    disableMlvCaching(mlv);
    setMlvCpuCores(mlv, 1);

    LookAssistKeyframeCurve dynamicCurve;
    dynamicCurve.keyframes = {
        { 0, 100, 5000, -4 },
        { static_cast<int>(exportCount - 1u), 250, 6800,  6 }
    };
    ASSERT_TRUE(dynamicCurve.isDynamic());

    QTemporaryDir tempDir;
    ASSERT_TRUE(tempDir.isValid());
    const QString outDir = tempDir.path();
    const QString clipBase = QStringLiteral("dyn_cdng_test");

    const ProcessResult exportRes = CdngSequenceExport::exportCdngSequence(
        mlv,
        outDir,
        clipBase,
        CODEC_CDNG_LOSSLESS,
        CODEC_CNDG_DEFAULT,
        1,
        exportCount,
        1.0,
        1.0,
        false,
        false,
        nullptr,
        true,
        0,
        nullptr,
        nullptr,
        &dynamicCurve);
    ASSERT_TRUE(exportRes.success);
    ASSERT_EQ(static_cast<int>(exportCount), exportRes.framesExported);

    const QString seqDir = QDir(outDir).filePath(clipBase);
    QStringList dngFiles = QDir(seqDir).entryList(QStringList() << QStringLiteral("*.dng"), QDir::Files, QDir::Name);
    ASSERT_EQ(static_cast<int>(exportCount), dngFiles.size());

    // Confirm first and last frame actually carry distinct dynamic BaselineExposure & AsShotNeutral tags.
    dng_frame_info_t info0{};
    dng_frame_info_t infoLast{};
    ASSERT_EQ(0, dng_reader_parse_file(QDir(seqDir).filePath(dngFiles.first()).toLocal8Bit().constData(), &info0));
    ASSERT_EQ(0, dng_reader_parse_file(QDir(seqDir).filePath(dngFiles.last()).toLocal8Bit().constData(), &infoLast));
    ASSERT_TRUE(info0.has_baseline_exposure && infoLast.has_baseline_exposure);
    ASSERT_TRUE(info0.has_as_shot_neutral && infoLast.has_as_shot_neutral);
    ASSERT_TRUE(std::memcmp(info0.baseline_exposure, infoLast.baseline_exposure, sizeof(info0.baseline_exposure)) != 0);
    ASSERT_TRUE(std::memcmp(info0.as_shot_neutral, infoLast.as_shot_neutral, sizeof(info0.as_shot_neutral)) != 0);

    // Sequence-frame compatibility must allow dynamic AsShotNeutral & BaselineExposure while staying strict on geometry/CFA/denominators.
    ASSERT_TRUE(dng_reader_sequence_frame_compatible(&info0, &infoLast));
    dng_frame_info_t badGeom = infoLast;
    badGeom.width += 2;
    ASSERT_FALSE(dng_reader_sequence_frame_compatible(&info0, &badGeom));
    dng_frame_info_t badCfa = infoLast;
    badCfa.cfa_pattern ^= 1u;
    ASSERT_FALSE(dng_reader_sequence_frame_compatible(&info0, &badCfa));
    dng_frame_info_t badDenom = infoLast;
    badDenom.baseline_exposure[1] = 0;
    ASSERT_FALSE(dng_reader_sequence_frame_compatible(&info0, &badDenom));

    // Reopen the exported dynamic CinemaDNG folder via openDngFolderClip and decode EVERY frame cleanly!
    mlvObject_t *reopened = initMlvObject();
    ASSERT_TRUE(reopened != nullptr);
    disableMlvCaching(reopened);
    setMlvCpuCores(reopened, 1);
    char errMsg[256] = { 0 };
    QByteArray seqDirBytes = seqDir.toLocal8Bit();
    ASSERT_EQ(MLV_ERR_NONE, openDngFolderClip(reopened, seqDirBytes.data(), MLV_OPEN_FULL, errMsg));
    ASSERT_EQ(exportCount, getMlvFrames(reopened));

    processingObject_t *reopenProc = initProcessingObject();
    ASSERT_TRUE(reopenProc != nullptr);
    setMlvProcessing(reopened, reopenProc);

    const uint32_t w = getMlvWidth(reopened);
    const uint32_t h = getMlvHeight(reopened);
    ASSERT_TRUE(w > 0 && h > 0);

    // r12/r13 #2: verify getMlvDngFrameGradeEx skips the 161k-candidate WB fit when fitWbMode=0 (DNG re-export)
    // and when fitWbMode=1 on a frame matching frame 0's WB, while caching frame-0 AND every differing frame's WB.
    uint64_t cacheHits = 0;
    uint64_t cacheMisses = 0;
    mlv_dng_frame_grade_t rawOnlyGrade{};
    ASSERT_EQ(1, getMlvDngFrameGradeEx(reopened, exportCount - 1u, 0, &rawOnlyGrade));
    ASSERT_EQ(0, rawOnlyGrade.wb_controls_fitted);
    ASSERT_EQ(1, rawOnlyGrade.wb_differs_from_frame0);
    ASSERT_EQ(0, std::memcmp(infoLast.as_shot_neutral, rawOnlyGrade.as_shot_neutral, sizeof(infoLast.as_shot_neutral)));

    mlv_dng_frame_grade_t f0FastGrade{};
    ASSERT_EQ(1, getMlvDngFrameGradeEx(reopened, 0, 1, &f0FastGrade));
    ASSERT_EQ(0, f0FastGrade.wb_controls_fitted);
    ASSERT_EQ(0, f0FastGrade.wb_differs_from_frame0);
    getMlvDngWbFitCacheStats(reopened, &cacheHits, &cacheMisses);
    ASSERT_EQ(static_cast<uint64_t>(0), cacheHits);
    ASSERT_EQ(static_cast<uint64_t>(0), cacheMisses);

    mlv_dng_frame_grade_t lastFastGrade{};
    ASSERT_EQ(1, getMlvDngFrameGradeEx(reopened, exportCount - 1u, 1, &lastFastGrade));
    ASSERT_EQ(1, lastFastGrade.wb_controls_fitted);
    ASSERT_EQ(1, lastFastGrade.wb_differs_from_frame0);
    ASSERT_TRUE(lastFastGrade.wb_temperature > lastFastGrade.frame0_wb_temperature + 800);
    // Verify coarse-to-fine fitter matches an independent direct call on the last frame's AsShotNeutral.
    double lastNeutralDirect[3] = { 1.0, 1.0, 1.0 };
    uint32_t lastGainsDirect[3] = { 1024u, 1024u, 1024u };
    ASSERT_EQ(1, mlvDngDecodeAsShotNeutral(infoLast.as_shot_neutral, lastNeutralDirect, lastGainsDirect));
    int expectedLastTemp = 0;
    int expectedLastTint = 0;
    ASSERT_EQ(1, processingWhiteBalanceControlsForAsShotNeutral(lastNeutralDirect, &expectedLastTemp, &expectedLastTint));
    ASSERT_EQ(expectedLastTemp, lastFastGrade.wb_temperature);
    ASSERT_EQ(expectedLastTint, lastFastGrade.wb_tint);
    uint64_t hitsAfterFirst = 0;
    uint64_t missesAfterFirst = 0;
    getMlvDngWbFitCacheStats(reopened, &hitsAfterFirst, &missesAfterFirst);
    ASSERT_EQ(static_cast<uint64_t>(2), missesAfterFirst);

    // Second query for the same differing frame must hit the per-sequence WB fit cache (zero new misses!).
    mlv_dng_frame_grade_t lastFastGradeRepeat{};
    ASSERT_EQ(1, getMlvDngFrameGradeEx(reopened, exportCount - 1u, 1, &lastFastGradeRepeat));
    ASSERT_EQ(lastFastGrade.wb_temperature, lastFastGradeRepeat.wb_temperature);
    ASSERT_EQ(lastFastGrade.wb_tint, lastFastGradeRepeat.wb_tint);
    uint64_t hitsAfterRepeat = 0;
    uint64_t missesAfterRepeat = 0;
    getMlvDngWbFitCacheStats(reopened, &hitsAfterRepeat, &missesAfterRepeat);
    ASSERT_EQ(missesAfterFirst, missesAfterRepeat);
    ASSERT_TRUE(hitsAfterRepeat > hitsAfterFirst);

    // r8/r9 #2: verify absolute per-frame BaselineExposure (+1.0 EV on frame 0, +2.5 EV on last)
    // and AsShotNeutral are recovered on reopen (not dropped to 0 / frame 0).
    mlv_dng_frame_grade_t grade0{};
    mlv_dng_frame_grade_t gradeLast{};
    ASSERT_EQ(1, getMlvDngFrameGrade(reopened, 0, &grade0));
    ASSERT_EQ(1, getMlvDngFrameGrade(reopened, exportCount - 1u, &gradeLast));
    ASSERT_TRUE(grade0.valid && gradeLast.valid);
    ASSERT_EQ(0, grade0.differs_from_frame0);
    ASSERT_EQ(1, gradeLast.differs_from_frame0);
    ASSERT_NEAR(1.0, grade0.exposure_stops, 0.05);
    ASSERT_NEAR(2.5, gradeLast.exposure_stops, 0.05);
    ASSERT_NEAR(1.5, gradeLast.exposure_stops - grade0.exposure_stops, 0.1);
    ASSERT_TRUE(gradeLast.wb_temperature > grade0.wb_temperature + 800);
    ASSERT_TRUE(gradeLast.wb_gains[0] != grade0.wb_gains[0]
             || gradeLast.wb_gains[2] != grade0.wb_gains[2]);
    ASSERT_EQ(0, std::memcmp(info0.as_shot_neutral, grade0.as_shot_neutral, sizeof(info0.as_shot_neutral)));
    ASSERT_EQ(0, std::memcmp(infoLast.as_shot_neutral, gradeLast.as_shot_neutral, sizeof(infoLast.as_shot_neutral)));

    // r9 #1 & #3: shared CPU/GPU clamping parity at slider +350 + +0.5 EV, plus extreme rational overflow safety.
    ASSERT_EQ(400, mlvDngClampBaselineExposureSliderUnits(350, 0.5));
    ASSERT_NEAR(receipt_grade::exposureStops(400),
                mlvDngApplyBaselineExposureStops(receipt_grade::exposureStops(350), 0.5),
                1e-9);
    ASSERT_EQ(400, mlvDngClampBaselineExposureSliderUnits(0, 21474836.0));
    ASSERT_EQ(-400, mlvDngClampBaselineExposureSliderUnits(0, -21474836.0));
    ASSERT_NEAR(5.2, mlvDngApplyBaselineExposureStops(1.2, 21474836.0), 1e-9);
    ASSERT_NEAR(-2.8, mlvDngApplyBaselineExposureStops(1.2, -21474836.0), 1e-9);
    ASSERT_EQ(50, mlvDngClampBaselineExposureSliderUnits(50, std::numeric_limits<double>::quiet_NaN()));
    ASSERT_EQ(50, mlvDngClampBaselineExposureSliderUnits(50, std::numeric_limits<double>::infinity()));

    std::vector<uint16_t> bayer(static_cast<size_t>(w) * static_cast<size_t>(h), 0);
    std::vector<uint8_t> rgb8(static_cast<size_t>(w) * static_cast<size_t>(h) * 3u, 0);
    uint64_t frame0DynamicSum = 0;
    uint64_t lastFrameDynamicSum = 0;
    const double entryExp = reopenProc->exposure_stops;
    const double entryKelvin = processingGetWhiteBalanceKelvin(reopenProc);
    for (uint32_t f = 0; f < exportCount; ++f)
    {
        std::fill(bayer.begin(), bayer.end(), 0);
        ASSERT_EQ(0, getMlvRawFrameUint16(reopened, f, bayer.data()));
        uint64_t bayerSum = 0;
        for (uint16_t v : bayer) bayerSum += v;
        ASSERT_TRUE(bayerSum > 0);

        std::fill(rgb8.begin(), rgb8.end(), 0);
        getMlvProcessedFrame8(reopened, f, rgb8.data(), 1);
        uint64_t rgbSum = 0;
        for (uint8_t v : rgb8) rgbSum += v;
        ASSERT_TRUE(rgbSum > 0);
        if (f == 0) frame0DynamicSum = rgbSum;
        if (f == exportCount - 1u) lastFrameDynamicSum = rgbSum;
    }

    // Shared processingObject_t must never be mutated by per-frame DNG overrides.
    ASSERT_NEAR(entryExp, reopenProc->exposure_stops, 1e-9);
    ASSERT_NEAR(entryKelvin, processingGetWhiteBalanceKelvin(reopenProc), 1e-9);

    // r9 #2: Frame 0 itself (+1.0 EV absolute BaselineExposure) must render strictly brighter than
    // forced un-biased static processing, AND last frame (+2.5 EV) must render strictly brighter than forced static.
    std::vector<uint8_t> frame0StaticRgb8(static_cast<size_t>(w) * static_cast<size_t>(h) * 3u, 0);
    std::vector<uint8_t> lastFrameStaticRgb8(static_cast<size_t>(w) * static_cast<size_t>(h) * 3u, 0);
    processingObject_t *prevOv = mlvSetThreadLocalProcessingOverride(reopenProc);
    getMlvProcessedFrame8(reopened, 0, frame0StaticRgb8.data(), 1);
    getMlvProcessedFrame8(reopened, exportCount - 1u, lastFrameStaticRgb8.data(), 1);
    mlvSetThreadLocalProcessingOverride(prevOv);
    uint64_t frame0StaticSum = 0;
    for (uint8_t v : frame0StaticRgb8) frame0StaticSum += v;
    uint64_t lastFrameStaticSum = 0;
    for (uint8_t v : lastFrameStaticRgb8) lastFrameStaticSum += v;
    ASSERT_TRUE(frame0DynamicSum > frame0StaticSum);
    ASSERT_TRUE(lastFrameDynamicSum > lastFrameStaticSum);

    // r9 #4: Re-exporting the reopened Dynamic CinemaDNG folder without overrides must preserve
    // exact BaselineExposure and AsShotNeutral rationals per frame (zero 1/1024 truncation).
    const QString reexportOutDir = QDir(tempDir.path()).filePath(QStringLiteral("reexport"));
    const QString reexportBase = QStringLiteral("dyn_cdng_reexport");
    const ProcessResult reexportRes = CdngSequenceExport::exportCdngSequence(
        reopened,
        reexportOutDir,
        reexportBase,
        CODEC_CDNG_LOSSLESS,
        CODEC_CNDG_DEFAULT,
        1,
        exportCount,
        1.0,
        1.0,
        false,
        false,
        nullptr,
        false,
        0);
    ASSERT_TRUE(reexportRes.success);
    const QString reexportSeqDir = QDir(reexportOutDir).filePath(reexportBase);
    QStringList reexportDngs = QDir(reexportSeqDir).entryList(QStringList() << QStringLiteral("*.dng"), QDir::Files, QDir::Name);
    ASSERT_EQ(static_cast<int>(exportCount), reexportDngs.size());
    // r10 #5: verify exact BaselineExposure & AsShotNeutral across ALL exported frames (including interior frames).
    for (uint32_t f = 0; f < exportCount; ++f)
    {
        dng_frame_info_t origInfo{};
        dng_frame_info_t reInfo{};
        ASSERT_EQ(0, dng_reader_parse_file(QDir(seqDir).filePath(dngFiles[static_cast<int>(f)]).toLocal8Bit().constData(), &origInfo));
        ASSERT_EQ(0, dng_reader_parse_file(QDir(reexportSeqDir).filePath(reexportDngs[static_cast<int>(f)]).toLocal8Bit().constData(), &reInfo));
        ASSERT_EQ(static_cast<int64_t>(origInfo.baseline_exposure[0]) * reInfo.baseline_exposure[1],
                  static_cast<int64_t>(reInfo.baseline_exposure[0]) * origInfo.baseline_exposure[1]);
        ASSERT_EQ(0, std::memcmp(origInfo.as_shot_neutral, reInfo.as_shot_neutral, sizeof(origInfo.as_shot_neutral)));
    }
    dng_frame_info_t reInfo0{};
    dng_frame_info_t reInfoLast{};
    ASSERT_EQ(0, dng_reader_parse_file(QDir(reexportSeqDir).filePath(reexportDngs.first()).toLocal8Bit().constData(), &reInfo0));
    ASSERT_EQ(0, dng_reader_parse_file(QDir(reexportSeqDir).filePath(reexportDngs.last()).toLocal8Bit().constData(), &reInfoLast));
    ASSERT_TRUE(std::memcmp(reInfo0.baseline_exposure, reInfoLast.baseline_exposure, sizeof(reInfo0.baseline_exposure)) != 0);
    ASSERT_TRUE(std::memcmp(reInfo0.as_shot_neutral, reInfoLast.as_shot_neutral, sizeof(reInfo0.as_shot_neutral)) != 0);

    // r10 #2: Preview vs rendered export parity when a reopened Dynamic CinemaDNG ALSO has an active
    // Dynamic Look Assist curve: ScopedDynamicExportOverride prevents double-applying the embedded DNG
    // +2.5 EV grade on top of Look Assist's solved curve, matching render-thread preview clone byte-for-byte.
    LookAssistKeyframeCurve lookAssistCurveOnDng;
    lookAssistCurveOnDng.keyframes = {
        { 0, -20, 5200, 0 },
        { static_cast<int>(exportCount - 1u), 40, 6000, 2 }
    };
    const uint32_t lastIdx = exportCount - 1u;
    const LookAssistKeyframe expectedLastKf = lookAssistCurveOnDng.evaluate(static_cast<int>(lastIdx));

    // Preview route (RenderFrameThread): render-thread clone with Look Assist curve applied via TLS override.
    processingObject_t *previewClone = processingCloneForRenderOverride(reopenProc);
    ASSERT_TRUE(previewClone != nullptr);
    processingSetExposureStops(previewClone, receipt_grade::exposureStops(expectedLastKf.exposure));
    processingSetWhiteBalance(previewClone, expectedLastKf.temperature, receipt_grade::tint(expectedLastKf.tint));
    std::vector<uint16_t> previewRgb16(static_cast<size_t>(w) * static_cast<size_t>(h) * 3u, 0);
    {
        ReceiptApplier::ScopedDynamicExportOverride previewGuard(true, previewClone);
        getMlvProcessedFrame16(reopened, lastIdx, previewRgb16.data(), 1);
    }
    processingFreeClone(previewClone);

    // Export route (BatchRunner / MainWindow): applyDynamicLookAssistForFrame + ScopedDynamicExportOverride.
    ReceiptApplier::DynamicLookAssistFrameState exportDynState;
    ASSERT_TRUE(ReceiptApplier::applyDynamicLookAssistForFrame(
        lookAssistCurveOnDng, reopenProc, static_cast<int>(lastIdx), &exportDynState));
    std::vector<uint16_t> exportRgb16(static_cast<size_t>(w) * static_cast<size_t>(h) * 3u, 0);
    {
        ReceiptApplier::ScopedDynamicExportOverride exportGuard(true, reopenProc);
        getMlvProcessedFrame16(reopened, lastIdx, exportRgb16.data(), 1);
    }
    ASSERT_EQ(0, std::memcmp(previewRgb16.data(), exportRgb16.data(), previewRgb16.size() * sizeof(uint16_t)));

    // r10 #3 & #4: overflow-resilient BaselineExposure+Offset (1/50000 + 1/50001) and small AsShotNeutral (1/2048).
    const int32_t bigDenBaseline[2] = { 1, 50000 };
    const int32_t bigDenOffset[2]   = { 1, 50001 };
    double combinedStops = 0.0;
    int32_t combinedBias[2] = { 0, 0 };
    ASSERT_EQ(1, mlvDngCombineBaselineExposure(bigDenBaseline, bigDenOffset, &combinedStops, combinedBias));
    ASSERT_NEAR((1.0 / 50000.0) + (1.0 / 50001.0), combinedStops, 1e-12);
    ASSERT_TRUE(combinedBias[1] > 0);
    ASSERT_NEAR(combinedStops, static_cast<double>(combinedBias[0]) / static_cast<double>(combinedBias[1]), 1e-6);

    const int32_t smallNeutralRat[6] = { 1, 2048, 1, 1, 1, 1 };
    double decodedNeutral[3] = { 0.0, 0.0, 0.0 };
    uint32_t decodedGains[3] = { 0, 0, 0 };
    ASSERT_EQ(1, mlvDngDecodeAsShotNeutral(smallNeutralRat, decodedNeutral, decodedGains));
    ASSERT_NEAR(1.0 / 2048.0, decodedNeutral[0], 1e-12);
    ASSERT_NEAR(1.0, decodedNeutral[1], 1e-12);
    ASSERT_NEAR(1.0, decodedNeutral[2], 1e-12);
    ASSERT_TRUE(decodedGains[0] >= 1u);

    // r11 #2: Re-exporting a reopened Dynamic CinemaDNG (+1.0 EV on frame 0, +2.5 EV on last) WITH an active
    // Dynamic Look Assist curve (0.0 EV on frame 0, +1.0 EV on last) must REPLACE (not double-add) source
    // DNG BaselineExposure, writing exact 0.0 EV and +1.0 EV instead of +1.0 EV and +3.5 EV!
    LookAssistKeyframeCurve replaceCurve;
    replaceCurve.keyframes = {
        { 0, 0, 5200, 0 },
        { static_cast<int>(lastIdx), 100, 6200, 2 }
    };
    const QString dynReexportOutDir = QDir(tempDir.path()).filePath(QStringLiteral("reexport_with_dyn_curve"));
    const QString dynReexportBase = QStringLiteral("dyn_cdng_replaced");
    const ProcessResult dynReexportRes = CdngSequenceExport::exportCdngSequence(
        reopened,
        dynReexportOutDir,
        dynReexportBase,
        CODEC_CDNG_LOSSLESS,
        CODEC_CNDG_DEFAULT,
        1,
        exportCount,
        1.0,
        1.0,
        false,
        false,
        nullptr,
        true,
        0,
        nullptr,
        nullptr,
        &replaceCurve);
    ASSERT_TRUE(dynReexportRes.success);
    const QString dynReexportSeqDir = QDir(dynReexportOutDir).filePath(dynReexportBase);
    QStringList dynReexportDngs = QDir(dynReexportSeqDir).entryList(QStringList() << QStringLiteral("*.dng"), QDir::Files, QDir::Name);
    ASSERT_EQ(static_cast<int>(exportCount), dynReexportDngs.size());
    dng_frame_info_t dynReInfo0{};
    dng_frame_info_t dynReInfoLast{};
    ASSERT_EQ(0, dng_reader_parse_file(QDir(dynReexportSeqDir).filePath(dynReexportDngs.first()).toLocal8Bit().constData(), &dynReInfo0));
    ASSERT_EQ(0, dng_reader_parse_file(QDir(dynReexportSeqDir).filePath(dynReexportDngs.last()).toLocal8Bit().constData(), &dynReInfoLast));
    ASSERT_TRUE(dynReInfo0.has_baseline_exposure && dynReInfo0.baseline_exposure[1] != 0);
    ASSERT_TRUE(dynReInfoLast.has_baseline_exposure && dynReInfoLast.baseline_exposure[1] != 0);
    ASSERT_NEAR(0.0,
                static_cast<double>(dynReInfo0.baseline_exposure[0]) / static_cast<double>(dynReInfo0.baseline_exposure[1]),
                1e-6);
    ASSERT_NEAR(1.0,
                static_cast<double>(dynReInfoLast.baseline_exposure[0]) / static_cast<double>(dynReInfoLast.baseline_exposure[1]),
                1e-6);

    // r11 #1: Opening a CinemaDNG folder whose frame 0 has AsShotNeutral = 1/2048 and
    // BaselineExposure = 1/50000 + BaselineExposureOffset = 1/50001 must open and decode cleanly!
    const QString edgeFolder = QDir(tempDir.path()).filePath(QStringLiteral("edge_frame0_dng"));
    ASSERT_TRUE(QDir().mkpath(edgeFolder));
    const QString edgeDngPath = QDir(edgeFolder).filePath(QStringLiteral("edge_000000.dng"));
    {
        QFile srcDng(QDir(seqDir).filePath(dngFiles.first()));
        ASSERT_TRUE(srcDng.open(QIODevice::ReadOnly));
        QByteArray bytes = srcDng.readAll();
        const size_t totalBytes = static_cast<size_t>(bytes.size());
        ASSERT_TRUE(totalBytes > 64u);

        auto readLe16 = [&](size_t off) -> uint16_t {
            return static_cast<uint16_t>(static_cast<uint8_t>(bytes[static_cast<int>(off)]))
                 | (static_cast<uint16_t>(static_cast<uint8_t>(bytes[static_cast<int>(off + 1u)])) << 8);
        };
        auto readLe32 = [&](size_t off) -> uint32_t {
            return static_cast<uint32_t>(static_cast<uint8_t>(bytes[static_cast<int>(off)]))
                 | (static_cast<uint32_t>(static_cast<uint8_t>(bytes[static_cast<int>(off + 1u)])) << 8)
                 | (static_cast<uint32_t>(static_cast<uint8_t>(bytes[static_cast<int>(off + 2u)])) << 16)
                 | (static_cast<uint32_t>(static_cast<uint8_t>(bytes[static_cast<int>(off + 3u)])) << 24);
        };
        auto writeLe32 = [&](size_t off, uint32_t val) {
            bytes[static_cast<int>(off + 0u)] = static_cast<char>(val & 0xffu);
            bytes[static_cast<int>(off + 1u)] = static_cast<char>((val >> 8) & 0xffu);
            bytes[static_cast<int>(off + 2u)] = static_cast<char>((val >> 16) & 0xffu);
            bytes[static_cast<int>(off + 3u)] = static_cast<char>((val >> 24) & 0xffu);
        };

        const size_t ifdOffset = static_cast<size_t>(readLe32(4u));
        ASSERT_TRUE(ifdOffset >= 8u && ifdOffset <= totalBytes && 2u <= totalBytes - ifdOffset);
        const size_t entryCount = static_cast<size_t>(readLe16(ifdOffset));
        const size_t entriesStart = ifdOffset + 2u;
        ASSERT_TRUE(entryCount <= (totalBytes - entriesStart) / 12u);
        bool patchedNeutral = false;
        bool patchedBaseExp = false;
        bool patchedBaseExpOff = false;
        for (size_t e = 0; e < entryCount; ++e)
        {
            const size_t entryOff = entriesStart + e * 12u;
            const uint16_t tag = readLe16(entryOff);
            const size_t valOff = static_cast<size_t>(readLe32(entryOff + 8u));
            if (tag == 50728 && valOff <= totalBytes && 24u <= totalBytes - valOff) // AsShotNeutral
            {
                writeLe32(valOff + 0u, 1u);
                writeLe32(valOff + 4u, 2048u);
                writeLe32(valOff + 8u, 1u);
                writeLe32(valOff + 12u, 1u);
                writeLe32(valOff + 16u, 1u);
                writeLe32(valOff + 20u, 1u);
                patchedNeutral = true;
            }
            else if (tag == 50730 && valOff <= totalBytes && 8u <= totalBytes - valOff) // BaselineExposure
            {
                writeLe32(valOff + 0u, 1u);
                writeLe32(valOff + 4u, 50000u);
                patchedBaseExp = true;
            }
            else if (tag == 51109 && valOff <= totalBytes && 8u <= totalBytes - valOff) // BaselineExposureOffset
            {
                writeLe32(valOff + 0u, 1u);
                writeLe32(valOff + 4u, 50001u);
                patchedBaseExpOff = true;
            }
        }
        ASSERT_TRUE(patchedNeutral && patchedBaseExp && patchedBaseExpOff);

        QFile dstDng(edgeDngPath);
        ASSERT_TRUE(dstDng.open(QIODevice::WriteOnly | QIODevice::Truncate));
        ASSERT_EQ(bytes.size(), dstDng.write(bytes));
    }

    mlvObject_t *edgeReopened = initMlvObject();
    ASSERT_TRUE(edgeReopened != nullptr);
    disableMlvCaching(edgeReopened);
    setMlvCpuCores(edgeReopened, 1);
    char edgeErr[256] = { 0 };
    QByteArray edgeFolderBytes = edgeFolder.toLocal8Bit();
    ASSERT_EQ(MLV_ERR_NONE, openDngFolderClip(edgeReopened, edgeFolderBytes.data(), MLV_OPEN_FULL, edgeErr));
    ASSERT_EQ(1u, getMlvFrames(edgeReopened));
    mlv_dng_frame_grade_t edgeGrade{};
    ASSERT_EQ(1, getMlvDngFrameGrade(edgeReopened, 0, &edgeGrade));
    ASSERT_TRUE(edgeGrade.valid && edgeGrade.has_as_shot_neutral && edgeGrade.has_baseline_exposure);
    ASSERT_EQ(1, edgeGrade.as_shot_neutral[0]);
    ASSERT_EQ(2048, edgeGrade.as_shot_neutral[1]);
    ASSERT_NEAR((1.0 / 50000.0) + (1.0 / 50001.0), edgeGrade.exposure_stops, 1e-12);
    // r14 #2: Unrepresentable neutral (1/2048) fails processingWhiteBalanceControlsForAsShotNeutral ->
    // MUST NOT mark wb_controls_fitted = 1 with bogus 6000K/0, and repeated query hits cached failure.
    ASSERT_EQ(0, edgeGrade.wb_controls_fitted);
    uint64_t edgeHits1 = 0, edgeMisses1 = 0;
    getMlvDngWbFitCacheStats(edgeReopened, &edgeHits1, &edgeMisses1);
    ASSERT_EQ(1u, edgeMisses1);
    mlv_dng_frame_grade_t edgeGradeRepeat{};
    ASSERT_EQ(1, getMlvDngFrameGradeEx(edgeReopened, 0, 2, &edgeGradeRepeat));
    ASSERT_EQ(0, edgeGradeRepeat.wb_controls_fitted);
    uint64_t edgeHits2 = 0, edgeMisses2 = 0;
    getMlvDngWbFitCacheStats(edgeReopened, &edgeHits2, &edgeMisses2);
    ASSERT_EQ(edgeMisses1, edgeMisses2);
    int rejTemp = -1, rejTint = -1;
    ASSERT_EQ(0, processingWhiteBalanceControlsForAsShotNeutral(decodedNeutral, &rejTemp, &rejTint));
    std::vector<uint16_t> edgeBayer(static_cast<size_t>(w) * static_cast<size_t>(h), 0);
    ASSERT_EQ(0, getMlvRawFrameUint16(edgeReopened, 0, edgeBayer.data()));
    freeMlvObject(edgeReopened);

    // r13 #1: Tagged frame 0 (AsShotNeutral present) -> untagged frame 1 (AsShotNeutral omitted):
    // frame 1's effective neutral is unity {1.0, 1.0, 1.0} and MUST be fitted in both mode 1 and mode 2,
    // matching rendered output and re-exported DNG unity AsShotNeutral.
    const QString mixedTagFolder = QDir(tempDir.path()).filePath(QStringLiteral("tagged_f0_untagged_f1"));
    ASSERT_TRUE(QDir().mkpath(mixedTagFolder));
    {
        QFile srcDng(QDir(seqDir).filePath(dngFiles.first()));
        ASSERT_TRUE(srcDng.open(QIODevice::ReadOnly));
        const QByteArray frame0Bytes = srcDng.readAll();
        QByteArray frame1Bytes = frame0Bytes;
        const size_t totalBytes = static_cast<size_t>(frame1Bytes.size());
        ASSERT_TRUE(totalBytes > 64u);
        auto readLe16 = [&](const QByteArray &buf, size_t off) -> uint16_t {
            return static_cast<uint16_t>(static_cast<uint8_t>(buf[static_cast<int>(off)]))
                 | (static_cast<uint16_t>(static_cast<uint8_t>(buf[static_cast<int>(off + 1u)])) << 8);
        };
        auto readLe32 = [&](const QByteArray &buf, size_t off) -> uint32_t {
            return static_cast<uint32_t>(static_cast<uint8_t>(buf[static_cast<int>(off)]))
                 | (static_cast<uint32_t>(static_cast<uint8_t>(buf[static_cast<int>(off + 1u)])) << 8)
                 | (static_cast<uint32_t>(static_cast<uint8_t>(buf[static_cast<int>(off + 2u)])) << 16)
                 | (static_cast<uint32_t>(static_cast<uint8_t>(buf[static_cast<int>(off + 3u)])) << 24);
        };
        const size_t ifdOffset = static_cast<size_t>(readLe32(frame1Bytes, 4u));
        ASSERT_TRUE(ifdOffset >= 8u && ifdOffset <= totalBytes && 2u <= totalBytes - ifdOffset);
        const size_t entryCount = static_cast<size_t>(readLe16(frame1Bytes, ifdOffset));
        const size_t entriesStart = ifdOffset + 2u;
        ASSERT_TRUE(entryCount <= (totalBytes - entriesStart) / 12u);
        bool strippedNeutralTag = false;
        for (size_t e = 0; e < entryCount; ++e)
        {
            const size_t entryOff = entriesStart + e * 12u;
            if (readLe16(frame1Bytes, entryOff) == 50728)
            {
                // Rewrite tag code to an unknown private tag (65000) so frame 1 omits AsShotNeutral cleanly.
                frame1Bytes[static_cast<int>(entryOff + 0u)] = static_cast<char>(65000u & 0xffu);
                frame1Bytes[static_cast<int>(entryOff + 1u)] = static_cast<char>((65000u >> 8) & 0xffu);
                strippedNeutralTag = true;
                break;
            }
        }
        ASSERT_TRUE(strippedNeutralTag);

        QFile f0Out(QDir(mixedTagFolder).filePath(QStringLiteral("mix_000000.dng")));
        ASSERT_TRUE(f0Out.open(QIODevice::WriteOnly | QIODevice::Truncate));
        ASSERT_EQ(frame0Bytes.size(), f0Out.write(frame0Bytes));
        QFile f1Out(QDir(mixedTagFolder).filePath(QStringLiteral("mix_000001.dng")));
        ASSERT_TRUE(f1Out.open(QIODevice::WriteOnly | QIODevice::Truncate));
        ASSERT_EQ(frame1Bytes.size(), f1Out.write(frame1Bytes));
    }

    mlvObject_t *mixedSeq = initMlvObject();
    ASSERT_TRUE(mixedSeq != nullptr);
    disableMlvCaching(mixedSeq);
    setMlvCpuCores(mixedSeq, 1);
    char mixedErr[256] = { 0 };
    QByteArray mixedFolderBytes = mixedTagFolder.toLocal8Bit();
    ASSERT_EQ(MLV_ERR_NONE, openDngFolderClip(mixedSeq, mixedFolderBytes.data(), MLV_OPEN_FULL, mixedErr));
    ASSERT_EQ(2u, getMlvFrames(mixedSeq));
    processingObject_t *mixedProc = initProcessingObject();
    ASSERT_TRUE(mixedProc != nullptr);
    setMlvProcessing(mixedSeq, mixedProc);

    // r14 #2 & Minor #2: Compare frame 1's fitted outcome directly against an independent unity-neutral fit.
    // Unity {1, 1, 1} is outside the Canon sensor WB locus (processingWhiteBalanceControlsForAsShotNeutral -> 0),
    // so getMlvDngFrameGradeEx attempts the fit (caching the miss once) and accurately reports
    // wb_controls_fitted == expectedUnityOk (0) instead of applying a bogus 6000K/0 fallback.
    const double unityNeutral[3] = { 1.0, 1.0, 1.0 };
    int expectedUnityTemp = 6000;
    int expectedUnityTint = 0;
    const int expectedUnityOk =
        processingWhiteBalanceControlsForAsShotNeutral(unityNeutral, &expectedUnityTemp, &expectedUnityTint);

    mlv_dng_frame_grade_t g1Mode1{};
    mlv_dng_frame_grade_t g1Mode2{};
    ASSERT_EQ(1, getMlvDngFrameGradeEx(mixedSeq, 1, 1, &g1Mode1));
    uint64_t mixHitsAfterFirst = 0, mixMissesAfterFirst = 0;
    getMlvDngWbFitCacheStats(mixedSeq, &mixHitsAfterFirst, &mixMissesAfterFirst);
    ASSERT_EQ(2u, mixMissesAfterFirst); // frame 0 + frame 1 both attempted (untagged frame 1 was NOT skipped!)
    ASSERT_EQ(1, getMlvDngFrameGradeEx(mixedSeq, 1, 2, &g1Mode2));
    ASSERT_EQ(0, g1Mode1.has_as_shot_neutral);
    ASSERT_EQ(1, g1Mode1.wb_differs_from_frame0);
    ASSERT_EQ(expectedUnityOk, g1Mode1.wb_controls_fitted);
    ASSERT_EQ(expectedUnityOk, g1Mode2.wb_controls_fitted);
    ASSERT_EQ(g1Mode1.wb_temperature, g1Mode2.wb_temperature);
    ASSERT_EQ(g1Mode1.wb_tint, g1Mode2.wb_tint);
    if (expectedUnityOk)
    {
        ASSERT_EQ(expectedUnityTemp, g1Mode1.wb_temperature);
        ASSERT_EQ(expectedUnityTint, g1Mode1.wb_tint);
    }
    // Verify Tier-1 per-frame cache serves repeated frame-1 query with zero new misses.
    uint64_t mixHitsAfterSecond = 0, mixMissesAfterSecond = 0;
    getMlvDngWbFitCacheStats(mixedSeq, &mixHitsAfterSecond, &mixMissesAfterSecond);
    ASSERT_EQ(mixMissesAfterFirst, mixMissesAfterSecond);
    ASSERT_TRUE(mixHitsAfterSecond > mixHitsAfterFirst);

    // Re-exporting mixedSeq must preserve frame 0's AsShotNeutral and write unity AsShotNeutral on frame 1.
    const QString mixedReOut = QDir(tempDir.path()).filePath(QStringLiteral("mixed_reexport"));
    const ProcessResult mixedReRes = CdngSequenceExport::exportCdngSequence(
        mixedSeq, mixedReOut, QStringLiteral("mix_re"), CODEC_CDNG_LOSSLESS, CODEC_CNDG_DEFAULT,
        1, 2, 1.0, 1.0, false, false, nullptr, false, 0);
    ASSERT_TRUE(mixedReRes.success);
    const QString mixedReSeq = QDir(mixedReOut).filePath(QStringLiteral("mix_re"));
    QStringList mixedReDngs = QDir(mixedReSeq).entryList(QStringList() << QStringLiteral("*.dng"), QDir::Files, QDir::Name);
    ASSERT_EQ(2, mixedReDngs.size());
    dng_frame_info_t mixRe0{};
    dng_frame_info_t mixRe1{};
    ASSERT_EQ(0, dng_reader_parse_file(QDir(mixedReSeq).filePath(mixedReDngs[0]).toLocal8Bit().constData(), &mixRe0));
    ASSERT_EQ(0, dng_reader_parse_file(QDir(mixedReSeq).filePath(mixedReDngs[1]).toLocal8Bit().constData(), &mixRe1));
    ASSERT_EQ(0, std::memcmp(info0.as_shot_neutral, mixRe0.as_shot_neutral, sizeof(info0.as_shot_neutral)));
    ASSERT_TRUE(mixRe1.has_as_shot_neutral);
    // Unity AsShotNeutral: R/G/B rationals all equal 1.0 (1024/1024).
    ASSERT_EQ(mixRe1.as_shot_neutral[0], mixRe1.as_shot_neutral[1]);
    ASSERT_EQ(mixRe1.as_shot_neutral[2], mixRe1.as_shot_neutral[3]);
    ASSERT_EQ(mixRe1.as_shot_neutral[4], mixRe1.as_shot_neutral[5]);

    freeMlvObject(mixedSeq);
    processingFreeClone(mixedProc);

    freeMlvObject(reopened);
    processingFreeClone(reopenProc);
    freeMlvObject(mlv);
    processingFreeClone(proc);
}

TEST(LookAssistDynamicPipeline, RenderOverrideClonePreservesVignetteAndGradientMasks)
{
    const QString clipPath = repo_file_path(QStringLiteral("tests/fixtures/clips/tiny_dual_iso.mlv"));
    ASSERT_FALSE(clipPath.isEmpty());
    if (!QFile::exists(clipPath))
    {
        SKIP_TEST("tiny_dual_iso.mlv fixture not available");
    }

    mlvObject_t *mlv = DynamicLookAssistSampler::openPrivateClipForSampling(clipPath);
    ASSERT_TRUE(mlv != nullptr);
    processingObject_t *srcProc = initProcessingObject();
    ASSERT_TRUE(srcProc != nullptr);
    setMlvProcessing(mlv, srcProc);
    disableMlvCaching(mlv);
    setMlvCpuCores(mlv, 1);

    const uint16_t w = static_cast<uint16_t>(getMlvWidth(mlv));
    const uint16_t h = static_cast<uint16_t>(getMlvHeight(mlv));
    const size_t pixels = static_cast<size_t>(w) * static_cast<size_t>(h);
    ASSERT_TRUE(pixels > 0);

    // Enable strong vignette and gradient masks on srcProc.
    processingSetVignetteStrength(srcProc, -80);
    processingSetVignetteMask(srcProc, w, h, 0.35f, 0.0f, 1.0f, 1.0f);
    processingSetGradientEnable(srcProc, 1);
    processingSetGradientExposure(srcProc, -2.0);
    processingSetGradientMask(srcProc, w, h, 0.0f, 0.0f, static_cast<float>(w), static_cast<float>(h));

    processingObject_t *overrideClone = processingCloneForRenderOverride(srcProc);
    ASSERT_TRUE(overrideClone != nullptr);
    ASSERT_TRUE(overrideClone->vignette_mask != nullptr);
    ASSERT_TRUE(overrideClone->vignette_mask != srcProc->vignette_mask);
    ASSERT_EQ(pixels, overrideClone->vignette_mask_pixels);
    ASSERT_TRUE(overrideClone->vignette_end == overrideClone->vignette_mask + pixels);
    ASSERT_EQ(0, std::memcmp(overrideClone->vignette_mask, srcProc->vignette_mask, pixels * sizeof(float)));

    ASSERT_TRUE(overrideClone->gradient_mask != nullptr);
    ASSERT_TRUE(overrideClone->gradient_mask != srcProc->gradient_mask);
    ASSERT_EQ(pixels, overrideClone->gradient_mask_pixels);
    ASSERT_EQ(0, std::memcmp(overrideClone->gradient_mask, srcProc->gradient_mask, pixels * sizeof(uint16_t)));

    // Render with srcProc directly vs overrideClone under TLS override -> must be bit-for-bit identical!
    std::vector<uint8_t> directFrame(pixels * 3u, 0);
    std::vector<uint8_t> overrideFrame(pixels * 3u, 0);
    getMlvProcessedFrame8(mlv, 0, directFrame.data(), 1);

    processingObject_t *prev = mlvSetThreadLocalProcessingOverride(overrideClone);
    getMlvProcessedFrame8(mlv, 0, overrideFrame.data(), 1);
    mlvSetThreadLocalProcessingOverride(prev);
    ASSERT_TRUE(directFrame == overrideFrame);

    // Contrast with processingCloneForAnalysis (which intentionally strips masks): proves masks actually affected pixels.
    processingObject_t *analysisClone = processingCloneForAnalysis(srcProc);
    ASSERT_TRUE(analysisClone != nullptr);
    ASSERT_TRUE(analysisClone->vignette_mask == nullptr);
    ASSERT_TRUE(analysisClone->gradient_mask == nullptr);
    std::vector<uint8_t> noMaskFrame(pixels * 3u, 0);
    prev = mlvSetThreadLocalProcessingOverride(analysisClone);
    getMlvProcessedFrame8(mlv, 0, noMaskFrame.data(), 1);
    mlvSetThreadLocalProcessingOverride(prev);
    ASSERT_TRUE(directFrame != noMaskFrame);

    processingFreeClone(analysisClone);
    // r10 #1: when vignette_strength == 0 and gradient_enable == 0, processingCloneForRenderOverride
    // must SKIP deep-copying full-res masks (leaving both NULL so playback clones stay ~10 KB, not ~47 MiB).
    processingSetVignetteStrength(srcProc, 0);
    processingSetGradientEnable(srcProc, 0);
    ASSERT_TRUE(srcProc->vignette_mask != nullptr);
    ASSERT_TRUE(srcProc->gradient_mask != nullptr);
    processingObject_t *disabledMasksClone = processingCloneForRenderOverride(srcProc);
    ASSERT_TRUE(disabledMasksClone != nullptr);
    ASSERT_TRUE(disabledMasksClone->vignette_mask == nullptr);
    ASSERT_EQ(static_cast<size_t>(0), disabledMasksClone->vignette_mask_pixels);
    ASSERT_TRUE(disabledMasksClone->gradient_mask == nullptr);
    ASSERT_EQ(static_cast<size_t>(0), disabledMasksClone->gradient_mask_pixels);
    processingFreeClone(disabledMasksClone);

    processingFreeClone(overrideClone);
    freeMlvObject(mlv);
    processingFreeClone(srcProc);
}

TEST(LookAssistDynamicPipeline, SamplerQueuedCallbackBeforeStopAndJoinIsNoOp)
{
    const QString clipPath = repo_file_path(QStringLiteral("tests/fixtures/clips/tiny_dual_iso.mlv"));
    ASSERT_FALSE(clipPath.isEmpty());
    if (!QFile::exists(clipPath))
    {
        SKIP_TEST("tiny_dual_iso.mlv fixture not available");
    }

    std::atomic<int> callbackCount{ 0 };
    QObject receiver;
    {
        DynamicLookAssistSampler sampler;
        DynamicLookAssistSampler::Job job;
        job.clipPath = clipPath;
        job.receipt.setLookAssistEnabled(true);
        job.receipt.setLookAssistDynamic(true);
        job.receiptIdentity = &job.receipt;
        job.cutIn0 = 0;
        job.cutOut0 = 2;
        job.anchorKeyframe = LookAssistKeyframe{ 0, 0, 5600, 0 };
        job.config.sampleIntervalSeconds = 0.01;
        job.downscaleFactor = 6;

        sampler.start(job, &receiver, [&](const DynamicLookAssistSampler::Result &) {
            callbackCount.fetch_add(1, std::memory_order_relaxed);
        });
        // Wait until the worker has finished and QUEUED its callback on Qt's event loop,
        // WITHOUT calling processEvents().
        ASSERT_TRUE(sampler.waitForIdle(30000));
        // Now stop, join, and destroy the sampler BEFORE draining Qt's event loop!
        sampler.stopAndJoin();
    }
    // Drain the queued callback after stopAndJoin() + sampler destruction: MUST be a safe no-op.
    QCoreApplication::processEvents();
    ASSERT_EQ(0, callbackCount.load(std::memory_order_relaxed));

    // r4 #1: receiver destroyed BEFORE stopAndJoin() while worker is active must synchronize
    // with m_deliveryMutex via DirectConnection destroyed signal and never crash or deliver.
    std::atomic<int> destroyedCallbackCount{ 0 };
    DynamicLookAssistSampler sampler2;
    {
        QObject transientReceiver;
        DynamicLookAssistSampler::Job job;
        job.clipPath = clipPath;
        job.receipt.setLookAssistEnabled(true);
        job.receipt.setLookAssistDynamic(true);
        job.receiptIdentity = &job.receipt;
        job.cutIn0 = 0;
        job.cutOut0 = 2;
        job.anchorKeyframe = LookAssistKeyframe{ 0, 0, 5600, 0 };
        job.config.sampleIntervalSeconds = 0.01;
        job.downscaleFactor = 6;
        sampler2.start(job, &transientReceiver, [&](const DynamicLookAssistSampler::Result &) {
            destroyedCallbackCount.fetch_add(1, std::memory_order_relaxed);
        });
        // Destroy transientReceiver immediately while worker is running / delivering.
    }
    ASSERT_TRUE(sampler2.waitForIdle(30000));
    QCoreApplication::processEvents();
    ASSERT_EQ(0, destroyedCallbackCount.load(std::memory_order_relaxed));

    // r5 #1: destroying a PREVIOUS receiver after a replacement job started on a NEW receiver
    // must NOT cancel the replacement job's generation!
    std::atomic<int> replacementHits{ 0 };
    QObject newReceiver;
    {
        QObject oldReceiver;
        DynamicLookAssistSampler::Job job;
        job.clipPath = clipPath;
        job.receipt.setLookAssistEnabled(true);
        job.receipt.setLookAssistDynamic(true);
        job.receiptIdentity = &job.receipt;
        job.cutIn0 = 0;
        job.cutOut0 = 2;
        job.anchorKeyframe = LookAssistKeyframe{ 0, 0, 5600, 0 };
        job.config.sampleIntervalSeconds = 0.01;
        job.downscaleFactor = 6;
        sampler2.start(job, &oldReceiver, [&](const DynamicLookAssistSampler::Result &) {});
        sampler2.start(job, &newReceiver, [&](const DynamicLookAssistSampler::Result &res) {
            if (res.success && !res.cancelled) replacementHits.fetch_add(1, std::memory_order_relaxed);
        });
        // oldReceiver is destroyed here while newReceiver's job is active.
    }
    ASSERT_TRUE(sampler2.waitForIdle(30000));
    QCoreApplication::processEvents();
    ASSERT_EQ(1, replacementHits.load(std::memory_order_relaxed));
    sampler2.stopAndJoin();
}

TEST(LookAssistDynamicPipeline, ExactWbFitterUnboundedCacheAndUntaggedFrame0)
{
    // r15 #1: Exact monotone branch-and-bound WB fitter must match the 161,001 exhaustive grid
    // on both Pass-14 counterexamples where a 200 K coarse search failed:
    // - Astra counterexample: {1.0, 0.9936077784264692, 0.25301119256692123} -> (2040 K, tint -7)
    // - Sol counterexample:   {0.26389990, 0.72053023, 1.0}                  -> (10000 K, tint -75)
    {
        const double astraNeutral[3] = { 1.0, 0.9936077784264692, 0.25301119256692123 };
        int aTemp = 0, aTint = 0;
        ASSERT_EQ(1, processingWhiteBalanceControlsForAsShotNeutral(astraNeutral, &aTemp, &aTint));
        ASSERT_EQ(2040, aTemp);
        ASSERT_EQ(-7, aTint);

        const double solNeutral[3] = { 0.26389990, 0.72053023, 1.0 };
        int sTemp = 0, sTint = 0;
        ASSERT_EQ(1, processingWhiteBalanceControlsForAsShotNeutral(solNeutral, &sTemp, &sTint));
        ASSERT_EQ(10000, sTemp);
        ASSERT_EQ(-75, sTint);
    }

    // Export a 1-frame template DNG from tiny_dual_iso.mlv to build synthetic multi-frame folders.
    const QString clipPath = repo_file_path(QStringLiteral("tests/fixtures/clips/tiny_dual_iso.mlv"));
    ASSERT_FALSE(clipPath.isEmpty());
    if (!QFile::exists(clipPath))
    {
        SKIP_TEST("tiny_dual_iso.mlv fixture not available");
    }

    mlvObject_t *mlv = DynamicLookAssistSampler::openPrivateClipForSampling(clipPath);
    ASSERT_TRUE(mlv != nullptr);
    processingObject_t *proc = initProcessingObject();
    ASSERT_TRUE(proc != nullptr);
    setMlvProcessing(mlv, proc);
    disableMlvCaching(mlv);
    setMlvCpuCores(mlv, 1);

    QTemporaryDir tempDir;
    ASSERT_TRUE(tempDir.isValid());
    const QString tmplOutDir = QDir(tempDir.path()).filePath(QStringLiteral("tmpl"));
    const ProcessResult tmplRes = CdngSequenceExport::exportCdngSequence(
        mlv, tmplOutDir, QStringLiteral("t"), CODEC_CDNG_LOSSLESS, CODEC_CNDG_DEFAULT,
        1, 1, 1.0, 1.0, false, false, nullptr, false, 0);
    ASSERT_TRUE(tmplRes.success);
    freeMlvObject(mlv);
    processingFreeClone(proc);

    const QString tmplSeqDir = QDir(tmplOutDir).filePath(QStringLiteral("t"));
    QStringList tmplFiles = QDir(tmplSeqDir).entryList(QStringList() << QStringLiteral("*.dng"), QDir::Files, QDir::Name);
    ASSERT_EQ(1, tmplFiles.size());
    QFile tmplFile(QDir(tmplSeqDir).filePath(tmplFiles.first()));
    ASSERT_TRUE(tmplFile.open(QIODevice::ReadOnly));
    const QByteArray baseDng = tmplFile.readAll();
    const size_t totalBytes = static_cast<size_t>(baseDng.size());
    ASSERT_TRUE(totalBytes > 64u);

    auto readLe16 = [&](const QByteArray &buf, size_t off) -> uint16_t {
        return static_cast<uint16_t>(static_cast<uint8_t>(buf[static_cast<int>(off)]))
             | (static_cast<uint16_t>(static_cast<uint8_t>(buf[static_cast<int>(off + 1u)])) << 8);
    };
    auto readLe32 = [&](const QByteArray &buf, size_t off) -> uint32_t {
        return static_cast<uint32_t>(static_cast<uint8_t>(buf[static_cast<int>(off)]))
             | (static_cast<uint32_t>(static_cast<uint8_t>(buf[static_cast<int>(off + 1u)])) << 8)
             | (static_cast<uint32_t>(static_cast<uint8_t>(buf[static_cast<int>(off + 2u)])) << 16)
             | (static_cast<uint32_t>(static_cast<uint8_t>(buf[static_cast<int>(off + 3u)])) << 24);
    };
    auto writeLe32 = [&](QByteArray &buf, size_t off, uint32_t v) {
        buf[static_cast<int>(off + 0u)] = static_cast<char>(v & 0xffu);
        buf[static_cast<int>(off + 1u)] = static_cast<char>((v >> 8) & 0xffu);
        buf[static_cast<int>(off + 2u)] = static_cast<char>((v >> 16) & 0xffu);
        buf[static_cast<int>(off + 3u)] = static_cast<char>((v >> 24) & 0xffu);
    };

    const size_t ifdOffset = static_cast<size_t>(readLe32(baseDng, 4u));
    ASSERT_TRUE(ifdOffset >= 8u && ifdOffset <= totalBytes && 2u <= totalBytes - ifdOffset);
    const size_t entryCount = static_cast<size_t>(readLe16(baseDng, ifdOffset));
    const size_t entriesStart = ifdOffset + 2u;
    ASSERT_TRUE(entryCount <= (totalBytes - entriesStart) / 12u);

    size_t neutralEntryOff = 0;
    size_t neutralValOff = 0;
    bool foundNeutral = false;
    for (size_t e = 0; e < entryCount; ++e)
    {
        const size_t entryOff = entriesStart + e * 12u;
        if (readLe16(baseDng, entryOff) == 50728)
        {
            const size_t valOff = static_cast<size_t>(readLe32(baseDng, entryOff + 8u));
            ASSERT_TRUE(valOff <= totalBytes && 24u <= totalBytes - valOff);
            neutralEntryOff = entryOff;
            neutralValOff = valOff;
            foundNeutral = true;
            break;
        }
    }
    ASSERT_TRUE(foundNeutral);

    auto makePatchedNeutralDng = [&](uint32_t rNum, uint32_t rDen, uint32_t bNum, uint32_t bDen) -> QByteArray {
        QByteArray out = baseDng;
        writeLe32(out, neutralValOff + 0u, rNum);
        writeLe32(out, neutralValOff + 4u, rDen);
        writeLe32(out, neutralValOff + 8u, 1u);
        writeLe32(out, neutralValOff + 12u, 1u);
        writeLe32(out, neutralValOff + 16u, bNum);
        writeLe32(out, neutralValOff + 20u, bDen);
        return out;
    };

    // r15 #2 + eviction-resistance (> 64 distinct neutrals):
    // Build a 70-frame DNG folder where every frame has a distinct valid AsShotNeutral.
    const uint32_t kFrameCount = 70u;
    const QString evictFolder = QDir(tempDir.path()).filePath(QStringLiteral("evict_70_frames"));
    ASSERT_TRUE(QDir().mkpath(evictFolder));
    for (uint32_t f = 0; f < kFrameCount; ++f)
    {
        const uint32_t rNum = 390u + f * 2u;
        const uint32_t bNum = 560u + f * 2u;
        const QByteArray bytes = makePatchedNeutralDng(rNum, 1000u, bNum, 1000u);
        const QString path = QDir(evictFolder).filePath(QStringLiteral("ev_%1.dng").arg(f, 6, 10, QLatin1Char('0')));
        QFile out(path);
        ASSERT_TRUE(out.open(QIODevice::WriteOnly | QIODevice::Truncate));
        ASSERT_EQ(bytes.size(), out.write(bytes));
    }

    mlvObject_t *evictSeq = initMlvObject();
    ASSERT_TRUE(evictSeq != nullptr);
    disableMlvCaching(evictSeq);
    setMlvCpuCores(evictSeq, 1);
    char evictErr[256] = { 0 };
    QByteArray evictFolderBytes = evictFolder.toLocal8Bit();
    ASSERT_EQ(MLV_ERR_NONE, openDngFolderClip(evictSeq, evictFolderBytes.data(), MLV_OPEN_FULL, evictErr));
    ASSERT_EQ(kFrameCount, getMlvFrames(evictSeq));

    mlv_dng_frame_grade_t gFrame1Initial{};
    for (uint32_t f = 1u; f < kFrameCount; ++f)
    {
        mlv_dng_frame_grade_t g{};
        ASSERT_EQ(1, getMlvDngFrameGradeEx(evictSeq, f, 1, &g));
        ASSERT_EQ(1, g.wb_controls_fitted);
        if (f == 1u) gFrame1Initial = g;
    }
    uint64_t hitsBeforeRevisit = 0, missesBeforeRevisit = 0;
    getMlvDngWbFitCacheStats(evictSeq, &hitsBeforeRevisit, &missesBeforeRevisit);
    ASSERT_EQ(static_cast<uint64_t>(kFrameCount), missesBeforeRevisit); // frame 0 + frames 1..69

    // Revisit frame 1 after > 64 distinct neutrals overflowed the 64-slot ring:
    // Tier-1 per-frame cache must serve frame 1 with ZERO new misses!
    mlv_dng_frame_grade_t gFrame1Revisit{};
    ASSERT_EQ(1, getMlvDngFrameGradeEx(evictSeq, 1u, 1, &gFrame1Revisit));
    ASSERT_EQ(1, gFrame1Revisit.wb_controls_fitted);
    ASSERT_EQ(gFrame1Initial.wb_temperature, gFrame1Revisit.wb_temperature);
    ASSERT_EQ(gFrame1Initial.wb_tint, gFrame1Revisit.wb_tint);
    uint64_t hitsAfterRevisit = 0, missesAfterRevisit = 0;
    getMlvDngWbFitCacheStats(evictSeq, &hitsAfterRevisit, &missesAfterRevisit);
    ASSERT_EQ(missesBeforeRevisit, missesAfterRevisit);
    ASSERT_TRUE(hitsAfterRevisit > hitsBeforeRevisit);

    // r15 #2: Mutate frame 1's AsShotNeutral on disk while sequence is open ->
    // Tier-1 per-frame cache MUST validate neutral[3], miss, and refit the new neutral!
    {
        const QByteArray mutatedBytes = makePatchedNeutralDng(520u, 1000u, 480u, 1000u);
        const QString f1Path = QDir(evictFolder).filePath(QStringLiteral("ev_000001.dng"));
        QFile f1Out(f1Path);
        ASSERT_TRUE(f1Out.open(QIODevice::WriteOnly | QIODevice::Truncate));
        ASSERT_EQ(mutatedBytes.size(), f1Out.write(mutatedBytes));
    }
    const double mutatedNeutral[3] = { 0.520, 1.0, 0.480 };
    int expectedMutTemp = 0, expectedMutTint = 0;
    ASSERT_EQ(1, processingWhiteBalanceControlsForAsShotNeutral(mutatedNeutral, &expectedMutTemp, &expectedMutTint));
    ASSERT_TRUE(expectedMutTemp != gFrame1Initial.wb_temperature || expectedMutTint != gFrame1Initial.wb_tint);

    mlv_dng_frame_grade_t gFrame1Mutated{};
    ASSERT_EQ(1, getMlvDngFrameGradeEx(evictSeq, 1u, 1, &gFrame1Mutated));
    ASSERT_EQ(1, gFrame1Mutated.wb_controls_fitted);
    ASSERT_EQ(expectedMutTemp, gFrame1Mutated.wb_temperature);
    ASSERT_EQ(expectedMutTint, gFrame1Mutated.wb_tint);
    uint64_t hitsAfterMut = 0, missesAfterMut = 0;
    getMlvDngWbFitCacheStats(evictSeq, &hitsAfterMut, &missesAfterMut);
    ASSERT_EQ(missesAfterRevisit + 1u, missesAfterMut);

    // r16 #2 (tagged frame 0 edited on disk): dng_sequence_get_frame_meta must reparse frame 0
    // from disk instead of returning stale seq->info, and fit the live edited AsShotNeutral!
    {
        const QByteArray mutatedF0 = makePatchedNeutralDng(520u, 1000u, 480u, 1000u);
        const QString f0Path = QDir(evictFolder).filePath(QStringLiteral("ev_000000.dng"));
        QFile f0Out(f0Path);
        ASSERT_TRUE(f0Out.open(QIODevice::WriteOnly | QIODevice::Truncate));
        ASSERT_EQ(mutatedF0.size(), f0Out.write(mutatedF0));
    }
    mlv_dng_frame_grade_t g0EvictEdited{};
    ASSERT_EQ(1, getMlvDngFrameGradeEx(evictSeq, 0u, 2, &g0EvictEdited));
    ASSERT_EQ(1, g0EvictEdited.has_as_shot_neutral);
    ASSERT_EQ(1, g0EvictEdited.wb_differs_from_frame0);
    ASSERT_EQ(1, g0EvictEdited.wb_controls_fitted);
    ASSERT_EQ(expectedMutTemp, g0EvictEdited.wb_temperature);
    ASSERT_EQ(expectedMutTint, g0EvictEdited.wb_tint);
    freeMlvObject(evictSeq);

    // r15 #3: Untagged frame 0 (no AsShotNeutral -> base 6000 K / 0) -> tagged frame 1 (valid AsShotNeutral):
    // frame 1 MUST return wb_controls_fitted == 1 anchored at frame0=(6000, 0)!
    const QString untaggedF0Folder = QDir(tempDir.path()).filePath(QStringLiteral("untagged_f0_tagged_f1"));
    ASSERT_TRUE(QDir().mkpath(untaggedF0Folder));
    {
        QByteArray untaggedF0 = baseDng;
        untaggedF0[static_cast<int>(neutralEntryOff + 0u)] = static_cast<char>(65000u & 0xffu);
        untaggedF0[static_cast<int>(neutralEntryOff + 1u)] = static_cast<char>((65000u >> 8) & 0xffu);
        const QByteArray taggedF1 = makePatchedNeutralDng(420u, 1000u, 720u, 1000u);

        QFile f0(QDir(untaggedF0Folder).filePath(QStringLiteral("u_000000.dng")));
        ASSERT_TRUE(f0.open(QIODevice::WriteOnly | QIODevice::Truncate));
        ASSERT_EQ(untaggedF0.size(), f0.write(untaggedF0));
        QFile f1(QDir(untaggedF0Folder).filePath(QStringLiteral("u_000001.dng")));
        ASSERT_TRUE(f1.open(QIODevice::WriteOnly | QIODevice::Truncate));
        ASSERT_EQ(taggedF1.size(), f1.write(taggedF1));
    }
    const double taggedF1Neutral[3] = { 0.420, 1.0, 0.720 };
    int expectedTaggedTemp = 0, expectedTaggedTint = 0;
    ASSERT_EQ(1, processingWhiteBalanceControlsForAsShotNeutral(taggedF1Neutral, &expectedTaggedTemp, &expectedTaggedTint));

    mlvObject_t *untaggedSeq = initMlvObject();
    ASSERT_TRUE(untaggedSeq != nullptr);
    disableMlvCaching(untaggedSeq);
    setMlvCpuCores(untaggedSeq, 1);
    char untaggedErr[256] = { 0 };
    QByteArray untaggedBytes = untaggedF0Folder.toLocal8Bit();
    ASSERT_EQ(MLV_ERR_NONE, openDngFolderClip(untaggedSeq, untaggedBytes.data(), MLV_OPEN_FULL, untaggedErr));
    ASSERT_EQ(2u, getMlvFrames(untaggedSeq));

    mlv_dng_frame_grade_t gTagged1{};
    ASSERT_EQ(1, getMlvDngFrameGradeEx(untaggedSeq, 1u, 1, &gTagged1));
    ASSERT_EQ(1, gTagged1.has_as_shot_neutral);
    ASSERT_EQ(1, gTagged1.wb_differs_from_frame0);
    ASSERT_EQ(1, gTagged1.wb_controls_fitted);
    ASSERT_EQ(6000, gTagged1.frame0_wb_temperature);
    ASSERT_EQ(0, gTagged1.frame0_wb_tint);
    ASSERT_EQ(expectedTaggedTemp, gTagged1.wb_temperature);
    ASSERT_EQ(expectedTaggedTint, gTagged1.wb_tint);

    // r16 #1: Non-zero base receipt tint (+50 -> 5.0 input, ~2.973 nonlinear render tint) +
    // dynamic frame tint delta must invert clone->wb_tint back to linear input space before adding
    // the delta, matching a direct processingSetWhiteBalance(ref, targetKelvin, 5.0 + deltaTint/10.0)
    // pixel-for-pixel (and strictly differing from double-converting the nonlinear render tint).
    ASSERT_TRUE(gTagged1.wb_tint != gTagged1.frame0_wb_tint);
    processingObject_t *tintBaseProc = initProcessingObject();
    ASSERT_TRUE(tintBaseProc != nullptr);
    processingSetWhiteBalance(tintBaseProc, 5500.0, 5.0);
    ASSERT_NEAR(5.0, processingRenderTintToInputTint(tintBaseProc->wb_tint), 1e-12);
    setMlvProcessing(untaggedSeq, tintBaseProc);

    const uint32_t uw = getMlvWidth(untaggedSeq);
    const uint32_t uh = getMlvHeight(untaggedSeq);
    ASSERT_TRUE(uw > 0 && uh > 0);
    std::vector<uint16_t> actualRgb16(static_cast<size_t>(uw) * static_cast<size_t>(uh) * 3u, 0);
    getMlvProcessedFrame16(untaggedSeq, 1u, actualRgb16.data(), 1);

    const double expectedTargetKelvin = std::clamp(
        5500.0 + static_cast<double>(gTagged1.wb_temperature - gTagged1.frame0_wb_temperature),
        2000.0, 10000.0);
    const double expectedTargetTintInput = std::clamp(
        5.0 + static_cast<double>(gTagged1.wb_tint - gTagged1.frame0_wb_tint) / 10.0,
        -10.0, 10.0);
    processingObject_t *refTintProc = processingCloneForRenderOverride(tintBaseProc);
    ASSERT_TRUE(refTintProc != nullptr);
    refTintProc->wb_tint = std::numeric_limits<double>::quiet_NaN();
    processingSetWhiteBalance(refTintProc, expectedTargetKelvin, expectedTargetTintInput);
    std::vector<uint16_t> refRgb16(actualRgb16.size(), 0);
    {
        processingObject_t *prevOv = mlvSetThreadLocalProcessingOverride(refTintProc);
        getMlvProcessedFrame16(untaggedSeq, 1u, refRgb16.data(), 1);
        mlvSetThreadLocalProcessingOverride(prevOv);
    }
    ASSERT_EQ(0, std::memcmp(actualRgb16.data(), refRgb16.data(), actualRgb16.size() * sizeof(uint16_t)));

    // Verify the old buggy double-nonlinear-tint path would have produced different wb_tint AND pixels.
    processingObject_t *buggyTintProc = processingCloneForRenderOverride(tintBaseProc);
    ASSERT_TRUE(buggyTintProc != nullptr);
    const double buggyTintArg = std::clamp(
        tintBaseProc->wb_tint + static_cast<double>(gTagged1.wb_tint - gTagged1.frame0_wb_tint) / 10.0,
        -10.0, 10.0);
    processingSetWhiteBalance(buggyTintProc, expectedTargetKelvin, buggyTintArg);
    ASSERT_TRUE(std::abs(refTintProc->wb_tint - buggyTintProc->wb_tint) > 0.5);
    std::vector<uint16_t> buggyRgb16(actualRgb16.size(), 0);
    {
        processingObject_t *prevOv = mlvSetThreadLocalProcessingOverride(buggyTintProc);
        getMlvProcessedFrame16(untaggedSeq, 1u, buggyRgb16.data(), 1);
        mlvSetThreadLocalProcessingOverride(prevOv);
    }
    ASSERT_TRUE(std::memcmp(buggyRgb16.data(), refRgb16.data(), refRgb16.size() * sizeof(uint16_t)) != 0);
    processingFreeClone(buggyTintProc);
    processingFreeClone(refTintProc);

    // r16 #2 (untagged frame 0 edited on disk to tagged): reparsing frame 0 from disk must pick up
    // the new AsShotNeutral and fit it (not return stale (6000, 0) from open-time seq->info)!
    {
        const QByteArray liveTaggedF0 = makePatchedNeutralDng(420u, 1000u, 720u, 1000u);
        QFile f0(QDir(untaggedF0Folder).filePath(QStringLiteral("u_000000.dng")));
        ASSERT_TRUE(f0.open(QIODevice::WriteOnly | QIODevice::Truncate));
        ASSERT_EQ(liveTaggedF0.size(), f0.write(liveTaggedF0));
    }
    mlv_dng_frame_grade_t g0LiveMode1{};
    mlv_dng_frame_grade_t g0LiveMode2{};
    ASSERT_EQ(1, getMlvDngFrameGradeEx(untaggedSeq, 0u, 1, &g0LiveMode1));
    ASSERT_EQ(1, getMlvDngFrameGradeEx(untaggedSeq, 0u, 2, &g0LiveMode2));
    ASSERT_EQ(1, g0LiveMode1.has_as_shot_neutral);
    ASSERT_EQ(1, g0LiveMode1.wb_differs_from_frame0);
    ASSERT_EQ(1, g0LiveMode1.wb_controls_fitted);
    ASSERT_EQ(1, g0LiveMode2.wb_controls_fitted);
    ASSERT_EQ(expectedTaggedTemp, g0LiveMode1.wb_temperature);
    ASSERT_EQ(expectedTaggedTint, g0LiveMode1.wb_tint);
    ASSERT_EQ(expectedTaggedTemp, g0LiveMode2.wb_temperature);
    ASSERT_EQ(expectedTaggedTint, g0LiveMode2.wb_tint);

    freeMlvObject(untaggedSeq);
    processingFreeClone(tintBaseProc);

    // r17: Export a CinemaDNG at exact 6000 K / tint 0, reopen it, and initialize receipt WB
    // through ReceiptApplier::asShotWhiteBalanceControls() -> must recover exact 6000 K / 0
    // from the immutable open-time AsShotNeutral anchor (NOT 6010 K / 4 from 1/1024 WBAL truncation)!
    {
        mlvObject_t *src6k = DynamicLookAssistSampler::openPrivateClipForSampling(clipPath);
        ASSERT_TRUE(src6k != nullptr);
        processingObject_t *proc6k = initProcessingObject();
        ASSERT_TRUE(proc6k != nullptr);
        setMlvProcessing(src6k, proc6k);
        disableMlvCaching(src6k);
        setMlvCpuCores(src6k, 1);
        processingSetWhiteBalance(proc6k, 6000.0, 0.0);

        const QString out6kDir = QDir(tempDir.path()).filePath(QStringLiteral("exact_6000k_reopen"));
        const ProcessResult res6k = CdngSequenceExport::exportCdngSequence(
            src6k, out6kDir, QStringLiteral("wb6k"), CODEC_CDNG_LOSSLESS, CODEC_CNDG_DEFAULT,
            1, 1, 1.0, 1.0, false, false, nullptr, true, 0);
        ASSERT_TRUE(res6k.success);
        freeMlvObject(src6k);
        processingFreeClone(proc6k);

        mlvObject_t *reopen6k = initMlvObject();
        ASSERT_TRUE(reopen6k != nullptr);
        disableMlvCaching(reopen6k);
        setMlvCpuCores(reopen6k, 1);
        char err6k[256] = { 0 };
        QByteArray dir6kBytes = QDir(out6kDir).filePath(QStringLiteral("wb6k")).toLocal8Bit();
        ASSERT_EQ(MLV_ERR_NONE, openDngFolderClip(reopen6k, dir6kBytes.data(), MLV_OPEN_FULL, err6k));

        int recTemp = -1;
        int recTint = -1;
        ASSERT_TRUE(ReceiptApplier::asShotWhiteBalanceControls(reopen6k, &recTemp, &recTint));
        ASSERT_EQ(6000, recTemp);
        ASSERT_EQ(0, recTint);

        int anchorTemp = -1;
        int anchorTint = -1;
        ASSERT_EQ(1, getMlvDngOpenTimeWbAnchor(reopen6k, &anchorTemp, &anchorTint));
        ASSERT_EQ(6000, anchorTemp);
        ASSERT_EQ(0, anchorTint);
        freeMlvObject(reopen6k);
    }
}
