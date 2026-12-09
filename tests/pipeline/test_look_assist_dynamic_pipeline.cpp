#include "../common/minitest.h"
#include "../common/repo_paths.h"

#include "../../platform/qt/DynamicLookAssistSampler.h"
#include "../../platform/qt/ReceiptSettings.h"
#include "../../src/batch/LookAssistAnalysis.h"
#include "../../src/batch/ReceiptApplier.h"
#include "../../src/mlv_include.h"

#include <QCoreApplication>
#include <QFile>
#include <QObject>

#include <atomic>
#include <cstdint>
#include <vector>

using namespace lookassist;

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
