#include "../common/minitest.h"
#include "../common/repo_paths.h"

#include "../../platform/qt/ExportReceiptClone.h"
#include "../../platform/qt/ReceiptSettings.h"
#include "../../platform/qt/LookAssistLifecyclePolicy.h"
#include "../../src/batch/LookAssistAnalysis.h"
#include "../../src/batch/ReceiptApplier.h"
#include "../../src/batch/ReceiptGradeMapping.h"
#include "../../src/batch/ReceiptLoader.h"

#include <QByteArray>
#include <QFile>
#include <QTemporaryDir>
#include <QXmlStreamWriter>

#include <algorithm>
#include <cmath>
#include <memory>
#include <tuple>
#include <vector>

using namespace lookassist;

TEST(LookAssistDynamic, SparseNeutralFallbackCannotSetWhiteBalance)
{
    std::vector<unsigned char> rgb(100 * 100 * 3, 45);
    const auto neutral = analyzeLookAssistThumbnail(rgb.data(), 100, 100);
    const LookAssistKeyframe anchor{0, 0, 6000, 0};
    for (int count : {32, 99})
    {
        for (int i = 0; i < 10000; ++i)
        {
            rgb[3 * i] = rgb[3 * i + 1] = i < count ? 45 : 60;
            rgb[3 * i + 2] = i < count ? 45 : 200;
        }
        const auto sparse = analyzeLookAssistThumbnail(rgb.data(), 100, 100);
        ASSERT_EQ(count, sparse.balanceSamples);
        for (bool sparseAnchor : {true, false})
        {
            int temperature = 0, tint = 0;
            lookAssistResolveDynamicSampleWhiteBalance(sparseAnchor ? neutral : sparse, {}, false, 0, 0,
                anchor, {}, &temperature, &tint, sparseAnchor ? sparse : neutral);
            ASSERT_EQ(anchor.temperature, temperature);
            ASSERT_EQ(anchor.tint, tint);
        }
    }
}

TEST(LookAssistDynamic, BrightnessAlonePreservesNeutralChromaticity)
{
    const LookAssistKeyframe anchor{0, 0, 6000, 0};
    const auto uniform = [](int r, int g, int b) {
        std::vector<unsigned char> rgb;
        for (int i = 0; i < 256; ++i)
        {
            rgb.push_back(r);
            rgb.push_back(g);
            rgb.push_back(b);
        }
        return analyzeLookAssistThumbnail(rgb.data(), 16, 16);
    };
    for (int green : {77, 80, 83})
    {
        const auto dim = uniform(84, green, 76);
        const auto bright = uniform(168, green * 2, 152);
        ASSERT_TRUE(lookAssistPreferDynamicNeutralBalance(dim, 256));
        ASSERT_TRUE(lookAssistPreferDynamicNeutralBalance(bright, 256));
        for (bool rising : {true, false})
        {
            int temperature = 0, tint = 0;
            lookAssistResolveDynamicSampleWhiteBalance(rising ? bright : dim, {}, false, 0, 0,
                anchor, {}, &temperature, &tint, rising ? dim : bright);
            ASSERT_EQ(anchor.temperature, temperature);
            ASSERT_EQ(anchor.tint, tint);
        }
    }
}

TEST(LookAssistDynamic, ExchangingBrightnessOnTwoSurfacesKeepsTheirWhiteBalance)
{
    std::vector<unsigned char> ref, sample;
    for (int i = 0; i < 256; ++i)
    {
        ref.insert(ref.end(), {88, 80, 74, 146, 160, 174});
        sample.insert(sample.end(), {176, 160, 148, 73, 80, 87});
    }
    const LookAssistKeyframe anchor{0, 0, 6000, 0};
    for (bool reverse : {false, true})
    {
        const auto pair = lookAssistDynamicNeutralPair(reverse ? sample.data() : ref.data(),
            reverse ? ref.data() : sample.data(), 512, 80, 80);
        ASSERT_EQ(512, pair.anchor.neutralMidtoneSamples);
        ASSERT_TRUE(lookAssistPreferDynamicNeutralBalance(pair.sample, 512));
        int temp = 0, tint = 0;
        lookAssistResolveDynamicSampleWhiteBalance(pair.sample, {}, false, 0, 0,
            anchor, {}, &temp, &tint, pair.anchor);
        ASSERT_EQ(anchor.temperature, temp);
        ASSERT_EQ(anchor.tint, tint);
    }
}

TEST(LookAssistDynamic, DimSharedNeutralsCanCorrectARejectedPatchWithoutSkippingTheSolve)
{
    std::vector<unsigned char> ref(512 * 3, 80), sample;
    for (int i = 0; i < 512; ++i) sample.insert(sample.end(), {27, 32, 37});
    const auto pair = lookAssistDynamicNeutralPair(ref.data(), sample.data(), 512, 80, 31);
    ASSERT_EQ(512, pair.sample.balanceSamples);
    ASSERT_EQ(0, pair.sample.neutralMidtoneSamples);
    ASSERT_FALSE(lookAssistPreferDynamicNeutralBalance(pair.anchor, 512));
    ASSERT_FALSE(lookAssistPreferDynamicNeutralBalance(pair.sample, 512));
    const LookAssistKeyframe anchor{0, 0, 6000, 0};
    int temp = 0, tint = 0;
    lookAssistResolveDynamicSampleWhiteBalance(pair.sample, {}, false, 0, 0,
        anchor, {}, &temp, &tint, pair.anchor);
    ASSERT_TRUE(temp > anchor.temperature);
    ASSERT_EQ(anchor.tint, tint);
}

TEST(LookAssistDynamic, ManualRecutKeepsOnlyOrderedSourceKeys)
{
    LookAssistKeyframeCurve curve;
    ASSERT_FALSE(look_assist_lifecycle::curveFitsSource(curve, 600));
    curve.keyframes.push_back({0, 120, 6000, 0});
    ASSERT_TRUE(look_assist_lifecycle::curveFitsSource(curve, 600));
    curve.keyframes.push_back({599, 40, 6000, 0});
    ASSERT_TRUE(look_assist_lifecycle::curveFitsSource(curve, 600));
    ASSERT_FALSE(look_assist_lifecycle::curveFitsSource(curve, 599));
    curve.keyframes.back().frameIndex = 0;
    ASSERT_FALSE(look_assist_lifecycle::curveFitsSource(curve, 600));
    curve.keyframes.front().frameIndex = -1;
    ASSERT_FALSE(look_assist_lifecycle::curveFitsSource(curve, 600));
}

TEST(LookAssistDynamic, PublishingProcessingLevelsDoesNotChangeTheSamplingGrade)
{
    // At clip open the sanitizer has cleared both derived levels. A baseline
    // refresh can save the decoder's processing levels before sampling ends.
    const auto grade = [](ReceiptSettings live) {
        look_assist_lifecycle::clearDerivedDualIsoLevels(live);
        return std::make_tuple(live.dualIsoWhite(), live.dualIsoBlack(), live.rawWhite(),
                               live.rawBlack(), live.dualIsoEvCorrection(), live.dualIsoBlackDelta());
    };
    for (bool dualIso : {false, true})
    {
        ReceiptSettings receipt;
        ASSERT_TRUE(receipt.wasNeverLoaded());
        ASSERT_EQ(0u, receipt.dualIsoWhite());
        ASSERT_EQ(0u, receipt.dualIsoBlack());
        receipt.setDualIsoForced(dualIso ? 2 : 0);
        receipt.setDualIso(dualIso ? 1 : 0);
        receipt.setRawWhite(15000);
        receipt.setRawBlack(20480);
        const auto launch = grade(receipt);
        // setReceipt saves processing levels on *both* kinds of first open.
        const unsigned white = dualIso ? 59580u : 15000u;
        const unsigned black = dualIso ? 8192u : 2048u;
        receipt.setDualIsoWhite(white);
        receipt.setDualIsoBlack(black);
        ASSERT_TRUE(grade(receipt) == launch);
        ASSERT_EQ(white, receipt.dualIsoWhite());
        ASSERT_EQ(black, receipt.dualIsoBlack());
        auto edited = receipt;
        edited.setRawWhite(14999);
        ASSERT_FALSE(grade(edited) == launch);
        edited = receipt;
        edited.setRawBlack(20481);
        ASSERT_FALSE(grade(edited) == launch);
        edited = receipt;
        edited.setDualIsoEvCorrection(-800);
        ASSERT_FALSE(grade(edited) == launch);
        edited = receipt;
        edited.setDualIsoBlackDelta(23);
        ASSERT_FALSE(grade(edited) == launch);
    }
}

TEST(LookAssistDynamic, PendingAutoCalibrationWaitsUntilResolvedBeforeSampling)
{
    using namespace look_assist_lifecycle;

    // Pending Match Exposures seeds (-1/1/-1, -2/1/-1, partial EV or delta reset)
    // must wait instead of locking launchGrade before the preview resolves.
    ASSERT_TRUE(dualIsoAutoCalibrationPending(true, 1, -1, 1.0, -1));
    ASSERT_TRUE(dualIsoAutoCalibrationPending(true, 1, -2, 1.0, -1));
    ASSERT_TRUE(dualIsoAutoCalibrationPending(true, 1, -1, 1.0, 15));
    ASSERT_TRUE(dualIsoAutoCalibrationPending(true, 1, -1, -4.0, -1));
    ASSERT_FALSE(dualIsoAutoCalibrationPending(true, 1, -1, -4.0, 15));
    ASSERT_FALSE(dualIsoAutoCalibrationPending(true, 1, 1, -4.0, 15));
    ASSERT_FALSE(dualIsoAutoCalibrationPending(true, 2, -1, 1.0, -1));
    ASSERT_FALSE(dualIsoAutoCalibrationPending(false, 1, -1, 1.0, -1));

    const int evSliderResolved = dualIsoEvSliderValueFromCore(-4.0, -1200, 0);
    ASSERT_EQ(-800, evSliderResolved);
    ASSERT_EQ(-1200, dualIsoEvSliderValueFromCore(-7.0, -1200, 0));
    ASSERT_EQ(0, dualIsoEvSliderValueFromCore(1.0, -1200, 0));

    // Pending seed waits even when receipt and sliders already look populated.
    ASSERT_FALSE(dualIsoAutoCalibrationSettledForSampling(
        true, 1, 1, -1, 1.0, -1, true, 1, -1, 1, -800, 0, 15, 0));
    // Resolved decoder state waits while drawFrameReady() has not yet mirrored
    // dualIsoAutoCorrected, auto-detected pattern, EV slider, or black delta.
    ASSERT_FALSE(dualIsoAutoCalibrationSettledForSampling(
        true, 1, -2, -1, -4.0, 15, false, 1, 1, 1, -800, evSliderResolved, 15, 15));
    ASSERT_FALSE(dualIsoAutoCalibrationSettledForSampling(
        true, 1, -2, -1, -4.0, 15, true, 0, 1, 1, -800, evSliderResolved, 15, 15));
    ASSERT_FALSE(dualIsoAutoCalibrationSettledForSampling(
        true, 1, -2, -1, -4.0, 15, true, 1, 1, 0, -800, evSliderResolved, 15, 15));
    ASSERT_FALSE(dualIsoAutoCalibrationSettledForSampling(
        true, 1, -2, -1, -4.0, 15, true, 1, 1, 1, -600, evSliderResolved, 15, 15));
    ASSERT_FALSE(dualIsoAutoCalibrationSettledForSampling(
        true, 1, -2, -1, -4.0, 15, true, 1, 1, 1, -800, evSliderResolved, 0, 15));

    // Once drawFrameReady() mirrors the resolved calibration, launch proceeds
    // (including dark-frame black delta == 0).
    ASSERT_TRUE(dualIsoAutoCalibrationSettledForSampling(
        true, 1, -2, -1, -4.0, 15, true, 1, 1, 1, -800, evSliderResolved, 15, 15));
    ASSERT_TRUE(dualIsoAutoCalibrationSettledForSampling(
        true, 1, 1, -1, -4.0, 0, true, 0, -1, 0, -800, evSliderResolved, 0, 0));
    // Non-HQ and manual calibration paths are never deferred.
    ASSERT_TRUE(dualIsoAutoCalibrationSettledForSampling(
        false, 1, 1, -1, 1.0, -1, false, 0, -1, 0, 0, 0, 0, 0));
    ASSERT_TRUE(dualIsoAutoCalibrationSettledForSampling(
        true, 2, 1, -1, 1.0, -1, false, 0, -1, 0, 0, 0, 0, 0));
    ASSERT_TRUE(dualIsoAutoCalibrationSettledForSampling(
        true, 1, 1, 1, -4.0, 15, false, 0, -1, 0, 0, -800, 0, 15));

    ASSERT_EQ(std::string("no_preview"), std::string(dualIsoAutoCalibrationTimeoutReason(0, true)));
    ASSERT_EQ(std::string("still_pending"), std::string(dualIsoAutoCalibrationTimeoutReason(2, true)));
    ASSERT_EQ(std::string("ui_unsynced"), std::string(dualIsoAutoCalibrationTimeoutReason(1, false)));
    ASSERT_FALSE(dualIsoAutoCalibrationWaitExpired(4999, 5000));
    ASSERT_TRUE(dualIsoAutoCalibrationWaitExpired(5000, 5000));
    ASSERT_TRUE(dualIsoAutoCalibrationWaitExpired(5001, 5000));
    ASSERT_TRUE(dualIsoAutoCalibrationWaitExpired(0, 0));

    QFile file(repo_file_path(QStringLiteral("platform/qt/MainWindow.cpp")));
    ASSERT_TRUE(file.open(QIODevice::ReadOnly | QIODevice::Text));
    const QString src = QString::fromUtf8(file.readAll());
    const int start = src.indexOf(QStringLiteral("void MainWindow::startDynamicLookAssistSamplingForReceipt("));
    const int lock = src.indexOf(QStringLiteral("const QByteArray launchGrade = dynamicSamplingGrade( &job.calibration );"), start);
    ASSERT_TRUE(start > 0 && lock > start);
    const QString preLaunch = src.mid(start, lock - start);
    ASSERT_TRUE(preLaunch.contains(QStringLiteral("dualIsoAutoCalibrationSettledForSampling(")));
    ASSERT_TRUE(preLaunch.contains(QStringLiteral("kAutoCalibrationWaitBoundMs = 5000")));
    ASSERT_TRUE(preLaunch.contains(QStringLiteral("look_assist.dynamic.auto_calibration_wait_timeout")));
    ASSERT_TRUE(preLaunch.contains(QStringLiteral("dualIsoAutoCalibrationTimeoutReason(")));
    ASSERT_TRUE(preLaunch.contains(QStringLiteral("dualIsoAutoCalibrationWaitExpired(")));
    ASSERT_TRUE(preLaunch.contains(QStringLiteral("setTimerType( Qt::PreciseTimer )")));
    ASSERT_TRUE(preLaunch.contains(QStringLiteral("waitTimeoutTimer->start( qMax( 1, remainingMs ) )")));
    ASSERT_TRUE(preLaunch.contains(QStringLiteral("requestFrameRefresh( calibrationPending, \"look-assist-dynamic-auto-calibration\", ")));
    ASSERT_EQ(3, src.count(QStringLiteral("if( !dynamicSamplingStartedAsync && !isDynamicAutoCalibrationWaitActive() )")));
}

TEST(LookAssistDynamic, GenuineManualEditDuringOrAfterAutoCalibrationStillCancelsPublication)
{
    QFile file(repo_file_path(QStringLiteral("platform/qt/MainWindow.cpp")));
    ASSERT_TRUE(file.open(QIODevice::ReadOnly | QIODevice::Text));
    const QString src = QString::fromUtf8(file.readAll());
    const int start = src.indexOf(QStringLiteral("void MainWindow::startDynamicLookAssistSamplingForReceipt("));
    const int lock = src.indexOf(QStringLiteral("const QByteArray launchGrade = dynamicSamplingGrade( &job.calibration );"), start);
    const int worker = src.indexOf(QStringLiteral("m_dynamicLookAssistSampler.start("), lock);
    const int install = src.indexOf(QStringLiteral("ACTIVE_RECEIPT->setLookAssistKeyframes("), worker);
    ASSERT_TRUE(start > 0 && lock > start && worker > lock && install > worker);

    const QString preLaunch = src.mid(start, lock - start);
    ASSERT_TRUE(preLaunch.contains(QStringLiteral("m_lookAssistManualEditSerial != manualEditSerialAtDefer")));
    ASSERT_TRUE(preLaunch.contains(QStringLiteral("cancelWait( \"manual_edit\" );")));
    ASSERT_TRUE(preLaunch.contains(QStringLiteral("cal.diso_auto_correction != expectedAutoCorrection")));
    ASSERT_TRUE(preLaunch.contains(QStringLiteral("cancelWait( \"calibration_mode_changed\" );")));
    ASSERT_TRUE(preLaunch.contains(QStringLiteral("m_dynamicAutoCalibrationWaitGeneration != waitGen")));
    ASSERT_TRUE(preLaunch.contains(QStringLiteral("m_dynamicLookAssistSampler.generation() != expectedSamplerGen")));
    ASSERT_TRUE(preLaunch.contains(QStringLiteral("m_clipOpenGeneration != expectedClipOpenGen")));

    // Landing check remains strict after auto-calibration resolves and launches.
    const QString landing = src.mid(worker, install - worker);
    ASSERT_TRUE(landing.contains(QStringLiteral(": !launchGrade.isEmpty() && launchGrade == dynamicSamplingGrade();")));
    ASSERT_TRUE(landing.contains(QStringLiteral("if( !sameGrade || ")));
    ASSERT_TRUE(landing.contains(QStringLiteral("QStringLiteral(\"reason=grade_changed\")")));
    ASSERT_FALSE(landing.contains(QStringLiteral("dualIsoAutoCalibration")));
}

TEST(LookAssistDynamic, CancellingPendingAutoCalibrationWaitReleasesOrphanedProgress)
{
    using look_assist_lifecycle::activeAsyncLookAssistWorkersForProgress;
    using look_assist_lifecycle::shouldClearDynamicWaitProgressOnCancel;
    using look_assist_lifecycle::shouldClearLookAssistProgressWhenIdle;
    using look_assist_lifecycle::shouldClearLookAssistStatusMessage;
    ASSERT_TRUE(shouldClearDynamicWaitProgressOnCancel(true, false, false, 0));
    ASSERT_FALSE(shouldClearDynamicWaitProgressOnCancel(false, false, false, 0));
    ASSERT_FALSE(shouldClearDynamicWaitProgressOnCancel(true, true, false, 0));
    ASSERT_FALSE(shouldClearDynamicWaitProgressOnCancel(true, false, true, 0));
    ASSERT_FALSE(shouldClearDynamicWaitProgressOnCancel(true, false, false, 1));
    // Invalidated async worker remains counted until thread exit, but no longer
    // owns progress once m_lookAssistAsyncTarget is cleared.
    ASSERT_EQ(0, activeAsyncLookAssistWorkersForProgress(1, false));
    ASSERT_TRUE(shouldClearDynamicWaitProgressOnCancel(
        true, false, false, activeAsyncLookAssistWorkersForProgress(1, false)));
    // A current non-invalidated worker still owns progress until landing.
    ASSERT_EQ(1, activeAsyncLookAssistWorkersForProgress(1, true));
    ASSERT_FALSE(shouldClearDynamicWaitProgressOnCancel(
        true, false, false, activeAsyncLookAssistWorkersForProgress(1, true)));
    // Clearing the last owner releases orphaned progress even when hadWait is false
    // (e.g., Dynamic Off followed by Look Assist Off, flavor regrade, or clip close).
    ASSERT_TRUE(shouldClearLookAssistProgressWhenIdle(false, false, false, 0));
    ASSERT_FALSE(shouldClearLookAssistProgressWhenIdle(true, false, false, 0));
    ASSERT_FALSE(shouldClearLookAssistProgressWhenIdle(false, true, false, 0));
    ASSERT_FALSE(shouldClearLookAssistProgressWhenIdle(false, false, true, 0));
    ASSERT_FALSE(shouldClearLookAssistProgressWhenIdle(false, false, false, 1));
    // Idle progress cleanup may clear only a status bar message owned by Look Assist.
    ASSERT_TRUE(shouldClearLookAssistStatusMessage(
        QStringLiteral("Analyzing Look Assist..."), QStringLiteral("Analyzing Look Assist...")));
    ASSERT_FALSE(shouldClearLookAssistStatusMessage(
        QStringLiteral("GPU safe-start notice"), QStringLiteral("Analyzing Look Assist...")));
    ASSERT_FALSE(shouldClearLookAssistStatusMessage(
        QStringLiteral("Playback backend set to CUDA; takes effect at next start"), QString()));
    ASSERT_FALSE(shouldClearLookAssistStatusMessage(QString(), QString()));

    QFile header(repo_file_path(QStringLiteral("platform/qt/MainWindow.h")));
    ASSERT_TRUE(header.open(QIODevice::ReadOnly | QIODevice::Text));
    const QString hsrc = QString::fromUtf8(header.readAll());
    const int clearHelper = hsrc.indexOf(QStringLiteral("void clearLookAssistProgressIfUnowned()"));
    const int helper = hsrc.indexOf(QStringLiteral("void releaseDynamicAutoCalibrationWaitProgress()"));
    ASSERT_TRUE(clearHelper > 0 && helper > clearHelper);
    const QString clearBody = hsrc.mid(clearHelper, helper - clearHelper);
    ASSERT_TRUE(clearBody.contains(QStringLiteral("activeAsyncLookAssistWorkersForProgress(")));
    ASSERT_TRUE(clearBody.contains(QStringLiteral("shouldClearLookAssistProgressWhenIdle(")));
    ASSERT_TRUE(clearBody.contains(QStringLiteral("m_lookAssistAsyncTarget != nullptr")));
    ASSERT_TRUE(hsrc.mid(helper, 200).contains(QStringLiteral("clearLookAssistProgressIfUnowned();")));

    QFile file(repo_file_path(QStringLiteral("platform/qt/MainWindow.cpp")));
    ASSERT_TRUE(file.open(QIODevice::ReadOnly | QIODevice::Text));
    const QString src = QString::fromUtf8(file.readAll());
    const int start = src.indexOf(QStringLiteral("void MainWindow::startDynamicLookAssistSamplingForReceipt("));
    const int lock = src.indexOf(QStringLiteral("const QByteArray launchGrade = dynamicSamplingGrade( &job.calibration );"), start);
    ASSERT_TRUE(start > 0 && lock > start);
    const QString preLaunch = src.mid(start, lock - start);
    ASSERT_EQ(2, preLaunch.count(QStringLiteral("releaseDynamicAutoCalibrationWaitProgress();")));
    const int toggleDynamic = src.indexOf(QStringLiteral("void MainWindow::on_checkBoxLookAssistDynamic_clicked("));
    ASSERT_TRUE(toggleDynamic > 0);
    ASSERT_TRUE(src.mid(toggleDynamic, src.indexOf(QStringLiteral("void MainWindow::on_checkBoxLutEnable_clicked("), toggleDynamic) - toggleDynamic).contains(QStringLiteral("releaseDynamicAutoCalibrationWaitProgress();")));
    const int toggleLook = src.indexOf(QStringLiteral("void MainWindow::on_checkBoxLookAssistEnable_clicked("));
    ASSERT_TRUE(toggleLook > 0);
    const QString toggleLookBody = src.mid(toggleLook, 3000);
    const int targetReset = toggleLookBody.indexOf(QStringLiteral("m_lookAssistAsyncTarget = nullptr;"));
    const int releaseCall = toggleLookBody.indexOf(QStringLiteral("releaseDynamicAutoCalibrationWaitProgress();"));
    ASSERT_TRUE(targetReset > 0 && releaseCall > targetReset);
    const int drain = src.indexOf(QStringLiteral("void MainWindow::drainLookAssistWorkers("));
    ASSERT_TRUE(drain > 0 && src.mid(drain, 600).contains(QStringLiteral("clearLookAssistProgressIfUnowned();")));
    const int disable = src.indexOf(QStringLiteral("void MainWindow::invalidateLookAssistAsyncOnDisable("));
    ASSERT_TRUE(disable > 0 && src.mid(disable, 700).contains(QStringLiteral("clearLookAssistProgressIfUnowned();")));
    const int manualEdit = src.indexOf(QStringLiteral("void MainWindow::invalidateLookAssistAsyncOnManualEdit("));
    ASSERT_TRUE(manualEdit > 0 && src.mid(manualEdit, 1200).contains(QStringLiteral("clearLookAssistProgressIfUnowned();")));
    const int updateProgress = src.indexOf(QStringLiteral("void MainWindow::updateLookAssistProgress("));
    // PR 1168 and PR 1089 each kept their own owned message. One owner is left:
    // two could each clear or keep a text that the other one had shown.
    ASSERT_FALSE((src + hsrc).contains(QStringLiteral("StatusBarMessage")));
    ASSERT_EQ(1, hsrc.count(QStringLiteral("look_assist_lifecycle::ProgressMessage ")));
    const int clearProgress = src.indexOf(QStringLiteral("void MainWindow::clearLookAssistProgress("));
    ASSERT_TRUE(updateProgress > 0 && clearProgress > updateProgress);
    ASSERT_TRUE(src.mid(updateProgress, clearProgress - updateProgress).contains(QStringLiteral("m_lookAssistProgressMessage.show( statusBar(), message );")));
    ASSERT_TRUE(src.mid(clearProgress, 300).contains(QStringLiteral("m_lookAssistProgressMessage.clear( statusBar() );")));
    const int resumeAutoPlay = src.indexOf(QStringLiteral("void MainWindow::maybeResumeAutoPlayNextAfterLookAssist("));
    ASSERT_TRUE(resumeAutoPlay > 0 && src.mid(resumeAutoPlay, 1200).contains(QStringLiteral("m_lookAssistProgressMessage.clear( statusBar() );")));
    const int scheduleAutoPlay = src.indexOf(QStringLiteral("void MainWindow::scheduleAutoPlayNextClip("));
    ASSERT_TRUE(scheduleAutoPlay > 0 && src.mid(scheduleAutoPlay, 1800).contains(QStringLiteral("m_lookAssistProgressMessage.show( statusBar(), msg );")));
    ASSERT_FALSE(src.mid(updateProgress, scheduleAutoPlay - updateProgress).contains(QStringLiteral("statusBar()->clearMessage()")));
    QFile policyFile(repo_file_path(QStringLiteral("platform/qt/LookAssistLifecyclePolicy.h")));
    ASSERT_TRUE(policyFile.open(QIODevice::ReadOnly | QIODevice::Text));
    ASSERT_TRUE(QString::fromUtf8(policyFile.readAll()).contains(QStringLiteral("shouldClearLookAssistStatusMessage( bar->currentMessage(), previous )")));

    // The owner itself: it takes back only its own text, and only once.
    struct Bar
    {
        QString text;
        QString currentMessage() const { return text; }
        void showMessage(const QString &t, int) { text = t; }
        void clearMessage() { text.clear(); }
    } bar;
    look_assist_lifecycle::ProgressMessage owner;
    owner.show(&bar, QStringLiteral("Waiting for Dual ISO calibration..."));
    owner.show(&bar, QStringLiteral("Keyframing Look..."));
    owner.clear(&bar);
    ASSERT_TRUE(bar.text.isEmpty());
    owner.show(&bar, QStringLiteral("Keyframing Look..."));
    bar.text = QStringLiteral("GPU safe-start notice");
    owner.clear(&bar);
    ASSERT_TRUE(bar.text == QStringLiteral("GPU safe-start notice"));
    bar.text = QStringLiteral("Keyframing Look...");   // the same words, shown by somebody else after it let go
    owner.clear(&bar);
    ASSERT_FALSE(bar.text.isEmpty());
}

// PR 1168 + PR 1089: a Dual ISO calibration wait, a refused request and a refused landing all reach the ready gate.
TEST(LookAssistDynamic, EveryRefusedSampleReachesTheAutomatedPlayGate)
{
    QFile file(repo_file_path(QStringLiteral("platform/qt/MainWindow.cpp")));
    ASSERT_TRUE(file.open(QIODevice::ReadOnly | QIODevice::Text));
    const QString src = QString::fromUtf8(file.readAll()).simplified();
    const auto between = [&](const char *from, const char *to) {
        const int begin = src.indexOf(QString::fromLatin1(from));
        const int end = src.indexOf(QString::fromLatin1(to), begin);
        ASSERT_TRUE(begin > 0 && end > begin);
        return src.mid(begin, end - begin);
    };
    const QString state = between("AutomatedLook MainWindow::automatedLookState()", "bool MainWindow::automatedLookBudgetAvailable(");
    ASSERT_TRUE(state.contains(QStringLiteral(
        "look.setDynamicWork( m_dynamicLookAssistSampler.isSamplingInFlight(), isDynamicAutoCalibrationWaitActive(), "
        "m_failedAutomatedLookGeneration, m_dynamicLookAssistSampler.generation() ); return look;")));
    ASSERT_TRUE(state.indexOf(QStringLiteral("look.needsCurve =")) < state.indexOf(QStringLiteral("look.setDynamicWork(")));
    ASSERT_TRUE(state.indexOf(QStringLiteral("look.safetyFallback =")) < state.indexOf(QStringLiteral("look.setDynamicWork(")));

    const QString launch = between("void MainWindow::startDynamicLookAssistSamplingForReceipt(", "m_dynamicLookAssistSampler.start(");
    for (const char *refusal : {
             "if( job.liveLinearisation.isEmpty() ) { noteDynamicLookSampleRefused(); return; }",
             "captureCalibration( m_pMlvObject, job.receipt, liveCalibration ) ) { noteDynamicLookSampleRefused(); return; }",
             "if( launchGrade.isEmpty() && !solverEdit ) { noteDynamicLookSampleRefused(); return; }",
             "noteDynamicLookSampleRefused(); clearLookAssistProgress(); maybeResumeAutoPlayNextAfterLookAssist( receipt ); } };",   // cancelled
             "noteDynamicLookSampleRefused(); clearLookAssistProgress(); maybeResumeAutoPlayNextAfterLookAssist( receipt ); } );",   // timed out
             "if( !m_dynamicLookAssistSampler.isSamplingInFlight() && !isDynamicAutoCalibrationWaitActive() ) "
             "{ clearLookAssistProgress(); maybeResumeAutoPlayNextAfterLookAssist( receipt ); } };"})   // restarted, no sample
        ASSERT_EQ(1, launch.count(QString::fromLatin1(refusal)));

    // The landing: every guard of both sides stands before the curve is stored, and each refusal answers the wait.
    const QString landing = between("result.recordFields() );", "ACTIVE_RECEIPT->setLookAssistKeyframes(");
    for (const char *guard : {
             "result.cancelled || !result.success || sourceMismatch",
             "std::chrono::steady_clock::now() >= sampledDeadline",
             "!result.allSamplesMeasured && ( preparing || !result.curve.isDynamic() )",
             "!sampledTarget.matches( automatedLookTarget() )",
             "receiptOwnedByLoadedClip( \"look-assist-dynamic-apply\" )",
             "m_nextClipAdmission.current( sampledTicket )",
             // An automated start always takes the second branch: the whole grade, with the Dual ISO match.
             "const bool solverEditing = solverEdit && !preparing;",
             "const bool sameGrade = solverEditing ? ACTIVE_RECEIPT->pendingLookCurve().inputs == curveInputs "
             ": !launchGrade.isEmpty() && launchGrade == dynamicSamplingGrade(); "
             "if( !sameGrade || !look_assist_lifecycle::curveFitsSource( result.curve, totalFrames ) )",
             "QStringLiteral(\"reason=grade_changed\") ); noteDynamicLookSampleRefused(); "
             "resumeIfWaiting( result.receiptIdentity ); return; }"})
        ASSERT_EQ(1, landing.count(QString::fromLatin1(guard)));
}

TEST(LookAssistDynamic, ReplayChecksWorkerInputsBeforeLandingAndReadsTheAppliedPlaybackPolicy)
{
    QFile file(repo_file_path(QStringLiteral("platform/qt/MainWindow.cpp")));
    ASSERT_TRUE(file.open(QIODevice::ReadOnly | QIODevice::Text));
    const QString src = QString::fromUtf8(file.readAll());
    const int snapshot = src.indexOf(QStringLiteral("QByteArray MainWindow::dynamicSamplingGrade( llrawproc_runtime_state_t *snapshot )"));
    const int replay = src.indexOf(QStringLiteral("QString MainWindow::dynamicReplayBinding( const llrawproc_runtime_state_t *sampled )"), snapshot);
    const int start = src.indexOf(QStringLiteral("const QByteArray launchGrade = dynamicSamplingGrade( &job.calibration );"), replay);
    const int worker = src.indexOf(QStringLiteral("m_dynamicLookAssistSampler.start("), start);
    const int check = src.indexOf(QStringLiteral("launchGrade == dynamicSamplingGrade()"), worker);
    const int install = src.indexOf(QStringLiteral("ACTIVE_RECEIPT->setLookAssistKeyframes("), worker);
    ASSERT_TRUE(snapshot > 0 && snapshot < replay && replay < start && start < worker && worker < check && check < install);
    const auto inputs = src.mid(snapshot, replay - snapshot);
    ASSERT_TRUE(inputs.contains(QStringLiteral("captureReceiptControls( &live );")));
    ASSERT_TRUE(inputs.contains(QStringLiteral("live.setExposure( 0 );")));
    ASSERT_TRUE(inputs.contains(QStringLiteral("live.setTemperature( 6000 );")));
    ASSERT_TRUE(inputs.contains(QStringLiteral("live.setTint( 0 );")));
    ASSERT_FALSE(inputs.contains(QStringLiteral("live.setRawBlack(")));
    ASSERT_FALSE(inputs.contains(QStringLiteral("live.setRawWhite(")));
    const auto clear = QStringLiteral("look_assist_lifecycle::clearDerivedDualIsoLevels( live );");
    const int normalized = inputs.indexOf(clear);
    ASSERT_TRUE(normalized > inputs.indexOf(QStringLiteral("captureReceiptControls( &live );")));
    ASSERT_TRUE(normalized < inputs.indexOf(QStringLiteral("writeXmlElementsToFile( &writer, &live );")));
    ASSERT_FALSE(src.mid(replay, start - replay).contains(clear));
    ASSERT_TRUE(src.mid(replay, start - replay).contains(QStringLiteral("writeXmlElementsToFile( &writer, &live );")));
    ASSERT_TRUE(src.contains(QStringLiteral("job.receipt.rawBlack() == ui->horizontalSliderRawBlack->value()")));
    const int copy = src.indexOf(QStringLiteral("job.receipt = *receipt;"), replay);
    ASSERT_TRUE(copy > replay && copy < start);
    ASSERT_TRUE(src.mid(copy, start - copy).contains(QStringLiteral("captureReceiptControls( &job.receipt );")));
    ASSERT_TRUE(inputs.contains(QStringLiteral("captureCalibration( m_pMlvObject, live, calibration )")));
    ASSERT_TRUE(inputs.contains(QStringLiteral("if( snapshot ) *snapshot = calibration;")));
    ASSERT_TRUE(inputs.contains(QStringLiteral("calibrationId( calibration )")));
    ASSERT_TRUE(src.mid(replay, copy - replay).contains(QStringLiteral("calibrationId( calibration )")));
    ASSERT_TRUE(src.mid(start, worker - start).contains(QStringLiteral("calibrationId( job.calibration )")));
    for (const auto &input : {"chromaSmooth", "dualIso", "dualIsoInterpolation", "dualIsoAliasMap", "dualIsoFrBlending"})
        ASSERT_TRUE(src.mid(start, worker - start).contains(QStringLiteral("job.receipt.%1() ==").arg(input)));
    for (const auto &input : {"effectivePlaybackScaleFactorForRequest()", "m_playbackQualityMode"})
    {
        ASSERT_FALSE(inputs.contains(input));
        ASSERT_TRUE(src.mid(replay, copy - replay).contains(input));
    }
    // The RAW match is part of the one measured fact, which the sampler computes and the gate and this log both read.
    ASSERT_TRUE(src.mid(start, worker - start).contains(QStringLiteral("job.rawStateMatches = rawMatches;")));
    ASSERT_FALSE(src.mid(worker, install - worker).contains(QStringLiteral("rawMatches")));
    // The log line has what the credit has, so it cannot say measured=1 for a curve that gets none.
    ASSERT_EQ(1, src.count(QStringLiteral(".arg( bool01( measured ) )")));
    ASSERT_EQ(0, src.count(QStringLiteral(".arg( bool01( result.allSamplesMeasured ) )")));
    QFile samplerFile(repo_file_path(QStringLiteral("platform/qt/DynamicLookAssistSampler.h")));
    ASSERT_TRUE(samplerFile.open(QIODevice::ReadOnly | QIODevice::Text));
    ASSERT_TRUE(QString::fromUtf8(samplerFile.readAll()).simplified().contains(QStringLiteral(
        "result.allSamplesMeasured = result.success && result.allSamplesMeasured "
        "&& result.workersSampled > 0 && task.job.rawStateMatches;")));
    // Trimming the saved keys while they are sampled again is no other grade; the replay proof still names the keys.
    ASSERT_TRUE(inputs.indexOf(QStringLiteral("live.setLookAssistKeyframes( QString() );"))
                > inputs.indexOf(QStringLiteral("captureReceiptControls( &live );")));
    ASSERT_FALSE(src.mid(replay, start - replay).contains(QStringLiteral("setLookAssistKeyframes(")));
    ASSERT_TRUE(src.mid(replay, copy - replay).contains(QStringLiteral("if( sampled ) calibration = *sampled;")));
    ASSERT_TRUE(src.mid(start, worker - start).contains(QStringLiteral("const auto launchCalibration = job.calibration;")));
    ASSERT_TRUE(src.indexOf(QStringLiteral(".arg( dynamicReplayBinding( &launchCalibration ) )"), install) > install);
    ASSERT_EQ(1, src.count(QStringLiteral(".arg( dynamicReplayBinding() )")));
    ASSERT_EQ(3, src.count(QStringLiteral("dynamicSamplingStartedAsync = m_dynamicLookAssistSampler.isSamplingInFlight();")));
    const int applied = src.indexOf(QStringLiteral("const auto replayEvidence = "));
    ASSERT_TRUE(applied > 0);
    ASSERT_TRUE(src.mid(applied, 1600).contains(QStringLiteral("llrpGetDualIsoAliasMapMode( m_pMlvObject )")));
    ASSERT_TRUE(src.mid(applied, 1600).contains(QStringLiteral("llrpGetDualIsoPlaybackForceDisableAliasMap( m_pMlvObject )")));
    ASSERT_EQ(2, src.count(QStringLiteral("replayEvidence()")));
    ASSERT_EQ(2, src.count(QStringLiteral("dualIsoMethodForReset( m_pMlvObject->llrawproc->diso_auto_correction,")));
    ASSERT_EQ(1, src.count(QStringLiteral("dualIsoResetForDarkFrame( *m_pMlvObject->llrawproc,")));
    ASSERT_EQ(1, src.count(QStringLiteral("dualIsoResetForPattern( *m_pMlvObject->llrawproc,")));
}

TEST(LookAssistDynamic, StrictMeasurementRequiresTheActualTargetAndConsistentCorrection)
{
    ASSERT_FALSE(lookAssistDynamicMeasurementComplete(1, false, true));
    ASSERT_FALSE(lookAssistDynamicMeasurementComplete(7, false, true));
    ASSERT_TRUE(lookAssistDynamicMeasurementComplete(8, false, true));
    ASSERT_FALSE(lookAssistDynamicMeasurementComplete(96, false, false));
    ASSERT_FALSE(lookAssistDynamicMeasurementComplete(96, true, true));

    // Regression (sol r39 B1): cut 0..1, anchor 0, medians 96, 1 (exposureFallback on frame 1)
    // must never be overwritten to allSamplesMeasured=true.
    {
        const std::vector<int> frames = {0, 1};
        std::vector<LookAssistDynamicSample> readings(2);
        readings[0].frameIndex = 0;
        readings[0].valid = true;
        readings[0].exposureFallback = !usableLookAssistExposure(96.0);
        readings[1].frameIndex = 1;
        readings[1].valid = true;
        readings[1].exposureFallback = !usableLookAssistExposure(1.0);
        bool measured = true;
        ASSERT_TRUE(finalizeDynamicLookAssistMeasurement(96.0, false, 0, frames, readings, 2, &measured));
        ASSERT_FALSE(measured);

        readings[1].exposureFallback = !usableLookAssistExposure(96.0);
        ASSERT_TRUE(finalizeDynamicLookAssistMeasurement(96.0, false, 0, frames, readings, 2, &measured));
        ASSERT_TRUE(measured);
    }

    // Regression (sol r40 #4): manual varying fallback curve (allSamplesMeasured=false)
    // remains publishable as an editable estimate without certifying Play; singleton fallback drops. A curve that is sampled in
    // place of the export's solver (solverStart) is the exception: that solver keeps one key too, still without certifying Play.
    {
        QFile samplerFile(repo_file_path(QStringLiteral("platform/qt/DynamicLookAssistSampler.h")));
        ASSERT_TRUE(samplerFile.open(QIODevice::ReadOnly | QIODevice::Text));
        const QString samplerSrc = QString::fromUtf8(samplerFile.readAll());
        ASSERT_TRUE(samplerSrc.contains(QStringLiteral("return ok && !curve.isEmpty() && ( allSamplesMeasured || curve.isDynamic() );")));
        ASSERT_EQ(1, samplerSrc.count(QStringLiteral(
            "else if( shouldPublishSampledCurve( ok, result.allSamplesMeasured || task.job.solverStart, curve ) )")));
        ASSERT_EQ(1, samplerSrc.count(QStringLiteral("shouldPublishSampledCurve( ok, ")));
    }
}

TEST(LookAssistDynamic, BrightnessCannotSwitchTheReferenceSurface)
{
    auto scene = [](int gain) {
        std::vector<unsigned char> rgb;
        for (int i = 0; i < 512; ++i)
        {
            rgb.push_back((i < 320 ? 125 : 76) * gain);
            rgb.push_back((i < 320 ? 121 : 80) * gain);
            rgb.push_back((i < 320 ? 109 : 84) * gain);
        }
        return rgb;
    };
    const auto low = scene(1), high = scene(2);
    const auto dim = analyzeLookAssistThumbnail(low.data(), 32, 16);
    const auto bright = analyzeLookAssistThumbnail(high.data(), 32, 16);
    const auto pair = lookAssistDynamicNeutralPair(low.data(), high.data(), 512, dim.median, bright.median);
    ASSERT_EQ(192, pair.anchor.balanceSamples);
    ASSERT_TRUE(lookAssistPreferDynamicNeutralBalance(pair.anchor, 512));
    ASSERT_TRUE(lookAssistPreferDynamicNeutralBalance(pair.sample, 512));
    const LookAssistKeyframe anchor{0, 0, 6000, 0};
    for (bool rising : {true, false})
    {
        int temperature = 0, tint = 0;
        lookAssistResolveDynamicSampleWhiteBalance(rising ? bright : dim, {}, false, 0, 0,
            anchor, {}, &temperature, &tint, rising ? dim : bright);
        ASSERT_EQ(anchor.temperature, temperature);
        ASSERT_EQ(anchor.tint, tint);
        lookAssistResolveDynamicSampleWhiteBalance(rising ? pair.sample : pair.anchor, {}, false, 0, 0,
            anchor, {}, &temperature, &tint, rising ? pair.anchor : pair.sample);
        ASSERT_EQ(anchor.temperature, temperature);
        ASSERT_EQ(anchor.tint, tint);
    }
}

TEST(LookAssistDynamic, HighlightMajorityCannotSteerSharedMidtones)
{
    std::vector<unsigned char> ref(512 * 3, 120), sample(ref);
    for (int i = 128; i < 512; ++i)
    {
        for (int c = 0; c < 3; ++c)
        {
            ref[3*i+c] = 220;
            sample[3*i+c] = 212 + 8*c;
        }
    }
    const auto scene = analyzeDynamicLookAssistThumbnail(sample.data(), 32, 16);
    ASSERT_EQ(120, scene.balanceR);
    ASSERT_EQ(120, scene.balanceB);
    ASSERT_EQ(212, analyzeLookAssistThumbnail(sample.data(), 32, 16).balanceR);
    const auto pair = lookAssistDynamicNeutralPair(ref.data(), sample.data(), 512, 220, 218);
    ASSERT_EQ(128, pair.sample.balanceSamples);
    ASSERT_TRUE(lookAssistPreferDynamicNeutralBalance(pair.sample, 512));
    const LookAssistKeyframe anchor{0, 0, 6000, 0};
    int temp = 0, tint = 0;
    lookAssistResolveDynamicSampleWhiteBalance(pair.sample, {}, false, 0, 0,
        anchor, {}, &temp, &tint, pair.anchor);
    ASSERT_EQ(anchor.temperature, temp);
    ASSERT_EQ(anchor.tint, tint);
}

TEST(LookAssistDynamic, SharedMidtonesRetainRealColorChangesAndRejectDisjointSupport)
{
    const LookAssistKeyframe anchor{0, 0, 6000, 0};
    std::vector<unsigned char> ref, sample;
    for (int i = 0; i < 512; ++i)
    {
        if (i < 320) ref.insert(ref.end(), {125, 121, 109});
        else ref.insert(ref.end(), {0, 0, 0});
        if (i < 128) sample.insert(sample.end(), {250, 242, 218});
        else sample.insert(sample.end(), {125, 121, 109});
    }
    for (bool changeCast : {false, true})
    {
        if (changeCast)
            for (int i = 128; i < 320; ++i) std::swap(sample[3*i], sample[3*i+2]);
        const auto pair = lookAssistDynamicNeutralPair(ref.data(), sample.data(), 512, 120, 120);
        ASSERT_EQ(192, pair.anchor.balanceSamples);
        ASSERT_TRUE(lookAssistPreferDynamicNeutralBalance(pair.anchor, 512));
        ASSERT_TRUE(lookAssistPreferDynamicNeutralBalance(pair.sample, 512));
        int temperature = 0, tint = 0;
        lookAssistResolveDynamicSampleWhiteBalance(pair.sample, {}, false, 0, 0,
            anchor, {}, &temperature, &tint, pair.anchor);
        if (changeCast) ASSERT_TRUE(temperature > anchor.temperature);
        else ASSERT_EQ(anchor.temperature, temperature);
        ASSERT_EQ(anchor.tint, tint);
    }
    std::fill(sample.begin(), sample.begin() + 320 * 3, 0);
    const auto disjoint = lookAssistDynamicNeutralPair(ref.data(), sample.data(), 512, 120, 120);
    ASSERT_FALSE(lookAssistPreferDynamicNeutralBalance(disjoint.sample, 512));
    ASSERT_EQ(0, disjoint.anchor.balanceSamples);
}

TEST(LookAssistDynamic, ShadowNeutralsDoNotCountAsBroadMidtones)
{
    std::vector<unsigned char> rgb;
    for (int i = 0; i < 512; ++i)
    {
        rgb.push_back(i < 128 ? 23 : i < 192 ? 120 : 210);
        rgb.push_back(i < 128 ? 23 : i < 192 ? 120 : 80);
        rgb.push_back(i < 128 ? 23 : i < 192 ? 120 : 20);
    }
    const auto scene = analyzeLookAssistThumbnail(rgb.data(), 32, 16);
    ASSERT_TRUE(scene.median >= 64);
    ASSERT_EQ(64, scene.neutralMidtoneSamples);
    ASSERT_FALSE(lookAssistPreferDynamicNeutralBalance(scene, 512));
}

TEST(LookAssistDynamic, VeryLargeSampleSpacingPreservesOnlyEndpoints)
{
    LookAssistDynamicConfig cfg;
    cfg.sampleIntervalSeconds = 134217728.0;
    for (double fps : {32.0, 1.0e308})
    {
        const auto frames = lookAssistDynamicSampleFrames(0, 10, fps, cfg);
        ASSERT_EQ(size_t(2), frames.size());
        ASSERT_EQ(0, frames.front());
        ASSERT_EQ(10, frames.back());
    }
}

TEST(LookAssistDynamic, SampleScheduleRespectsIntervalEndpointsAndCap)
{
    LookAssistDynamicConfig cfg;
    cfg.sampleIntervalSeconds = 1.25;
    cfg.maxKeyframes = 48;

    // Invalid range -> empty
    ASSERT_TRUE(lookAssistDynamicSampleFrames(10, 5, 24.0, cfg).empty());

    // Single frame -> {cutIn0}
    const std::vector<int> single = lookAssistDynamicSampleFrames(42, 42, 24.0, cfg);
    ASSERT_EQ(static_cast<size_t>(1), single.size());
    ASSERT_EQ(42, single[0]);

    // 10-second 24 fps clip (frames 0..239): step = round(24 * 1.25) = 30
    const std::vector<int> mediumClip = lookAssistDynamicSampleFrames(0, 239, 24.0, cfg);
    ASSERT_TRUE(mediumClip.size() >= 2 && mediumClip.size() <= static_cast<size_t>(cfg.maxKeyframes));
    ASSERT_EQ(0, mediumClip.front());
    ASSERT_EQ(239, mediumClip.back());
    for (size_t i = 1; i < mediumClip.size(); ++i)
    {
        ASSERT_TRUE(mediumClip[i] > mediumClip[i - 1]);
    }
    ASSERT_EQ(30, mediumClip[1] - mediumClip[0]);

    // Very long clip (600 s @ 24 fps = 14400 frames): capped to cfg.maxKeyframes (48)
    const std::vector<int> longClip = lookAssistDynamicSampleFrames(100, 14499, 24.0, cfg);
    ASSERT_EQ(static_cast<size_t>(48), longClip.size());
    ASSERT_EQ(100, longClip.front());
    ASSERT_EQ(14499, longClip.back());
    for (size_t i = 1; i < longClip.size(); ++i)
    {
        ASSERT_TRUE(longClip[i] > longClip[i - 1]);
    }
}

TEST(LookAssistDynamic, MonotoneCubicHermiteZeroOvershootAndMiredWb)
{
    // Plateau -> Ramp -> Plateau: zero overshoot anywhere.
    LookAssistKeyframeCurve plateauCurve;
    plateauCurve.keyframes = {
        { 0,   0, 5000,  0 },
        { 50,  0, 5000,  0 },
        { 100, 100, 5000, 10 },
        { 150, 100, 5000, 10 }
    };

    for (int f = -10; f <= 50; ++f)
    {
        const LookAssistKeyframe kf = plateauCurve.evaluate(f);
        ASSERT_EQ(0, kf.exposure);
        ASSERT_EQ(0, kf.tint);
    }
    int prevExp = 0;
    int prevTint = 0;
    for (int f = 50; f <= 100; ++f)
    {
        const LookAssistKeyframe kf = plateauCurve.evaluate(f);
        ASSERT_TRUE(kf.exposure >= prevExp && kf.exposure <= 100);
        ASSERT_TRUE(kf.tint >= prevTint && kf.tint <= 10);
        prevExp = kf.exposure;
        prevTint = kf.tint;
    }
    for (int f = 100; f <= 180; ++f)
    {
        const LookAssistKeyframe kf = plateauCurve.evaluate(f);
        ASSERT_EQ(100, kf.exposure);
        ASSERT_EQ(10, kf.tint);
    }

    // Mired-space WB interpolation: midpoint of 3000 K (333.33 mired) and 6000 K (166.67 mired)
    // is 250 mired = 4000 K (NOT linear Kelvin 4500 K), quantized to 10 K steps.
    LookAssistKeyframeCurve wbCurve;
    wbCurve.keyframes = {
        { 0,   0, 3000, 0 },
        { 100, 0, 6000, 0 }
    };
    const LookAssistKeyframe mid = wbCurve.evaluate(50);
    ASSERT_EQ(4000, mid.temperature);
    for (int f = 0; f <= 100; f += 7)
    {
        const LookAssistKeyframe kf = wbCurve.evaluate(f);
        ASSERT_EQ(0, kf.temperature % 10);
        ASSERT_TRUE(kf.temperature >= 3000 && kf.temperature <= 6000);
    }
}

TEST(LookAssistDynamic, HysteresisAntiPumpMedian3SpikeRejectionAndBounds)
{
    LookAssistDynamicConfig cfg;
    LookAssistKeyframe anchor{ 0, 50, 5600, -4 };
    LookAssistWhiteBalanceBounds daylightBounds;
    daylightBounds.minTemperature = 4800;
    daylightBounds.maxTemperature = 10000;
    daylightBounds.minTint = -35;
    daylightBounds.maxTint = 10;

    // 1. Constant lighting with sub-deadband jitter -> collapses to 1 anchor keyframe (no pumping).
    std::vector<LookAssistDynamicSample> jitterSamples;
    for (int i = 0; i < 12; ++i)
    {
        LookAssistDynamicSample s;
        s.frameIndex = i * 30;
        s.valid = true;
        s.exposure = anchor.exposure + ((i % 2 == 0) ? 5 : -5);
        s.temperature = anchor.temperature + ((i % 2 == 0) ? 80 : -80); // ~2.5 mired < 8 mired deadband
        s.tint = anchor.tint + ((i % 2 == 0) ? 1 : -1);
        jitterSamples.push_back(s);
    }
    const LookAssistKeyframeCurve flatCurve =
        buildLookAssistKeyframeCurve(jitterSamples, anchor, daylightBounds, cfg);
    ASSERT_EQ(static_cast<size_t>(1), flatCurve.keyframes.size());
    ASSERT_FALSE(flatCurve.isDynamic());
    ASSERT_EQ(anchor.exposure, flatCurve.keyframes[0].exposure);
    ASSERT_EQ(anchor.temperature, flatCurve.keyframes[0].temperature);
    ASSERT_EQ(anchor.tint, flatCurve.keyframes[0].tint);

    // 2. Single interior flash spike -> 3-tap median completely rejects it -> collapses to 1 keyframe.
    std::vector<LookAssistDynamicSample> spikeSamples;
    for (int i = 0; i < 9; ++i)
    {
        LookAssistDynamicSample s;
        s.frameIndex = i * 30;
        s.valid = true;
        s.exposure = anchor.exposure;
        s.temperature = anchor.temperature;
        s.tint = anchor.tint;
        if (i == 4)
        {
            s.exposure = anchor.exposure + 190;
            s.temperature = 3200;
            s.tint = 20;
        }
        spikeSamples.push_back(s);
    }
    const LookAssistKeyframeCurve despikedCurve =
        buildLookAssistKeyframeCurve(spikeSamples, anchor, daylightBounds, cfg);
    ASSERT_EQ(static_cast<size_t>(1), despikedCurve.keyframes.size());
    ASSERT_FALSE(despikedCurve.isDynamic());

    // 3. Real lighting shift with plateau before and after + extreme excursion / WB out-of-bounds.
    std::vector<LookAssistDynamicSample> rampSamples;
    for (int i = 0; i < 16; ++i)
    {
        LookAssistDynamicSample s;
        s.frameIndex = i * 30;
        s.valid = true;
        if (i < 6)
        {
            s.exposure = anchor.exposure;
            s.temperature = anchor.temperature;
            s.tint = anchor.tint;
        }
        else
        {
            // Push past excursion cap (+350 > +200) and below daylight WB min (3000 < 4800).
            s.exposure = anchor.exposure + 350;
            s.temperature = 3000;
            s.tint = 40;
        }
        rampSamples.push_back(s);
    }
    const LookAssistKeyframeCurve rampCurve =
        buildLookAssistKeyframeCurve(rampSamples, anchor, daylightBounds, cfg);
    ASSERT_TRUE(rampCurve.isDynamic());
    ASSERT_TRUE(rampCurve.keyframes.size() >= 2);
    // Every knot must respect daylight WB bounds and excursion caps around anchor.
    for (const LookAssistKeyframe &kf : rampCurve.keyframes)
    {
        ASSERT_TRUE(kf.exposure >= anchor.exposure - cfg.maxExposureExcursion
                 && kf.exposure <= anchor.exposure + cfg.maxExposureExcursion);
        ASSERT_TRUE(kf.temperature >= daylightBounds.minTemperature
                 && kf.temperature <= daylightBounds.maxTemperature);
        ASSERT_TRUE(kf.tint >= daylightBounds.minTint
                 && kf.tint <= daylightBounds.maxTint);
    }
    // End of clip must be significantly brighter than start.
    const LookAssistKeyframe startEval = rampCurve.evaluate(0);
    const LookAssistKeyframe endEval = rampCurve.evaluate(15 * 30);
    ASSERT_TRUE(endEval.exposure > startEval.exposure + 100);
}

TEST(LookAssistDynamic, ManualOffsetAndStrictSerialization)
{
    LookAssistKeyframeCurve curve;
    curve.keyframes = {
        { 0,   20, 5000, -5 },
        { 60,  80, 6200,  2 },
        { 120, 380, 9800, 95 }
    };

    const QString encoded = curve.serialize();
    ASSERT_EQ(std::string("0:20:5000:-5;60:80:6200:2;120:380:9800:95"), encoded.toStdString());

    LookAssistKeyframeCurve parsed;
    ASSERT_TRUE(LookAssistKeyframeCurve::parse(encoded, &parsed));
    ASSERT_EQ(curve.keyframes.size(), parsed.keyframes.size());
    for (size_t i = 0; i < curve.keyframes.size(); ++i)
    {
        ASSERT_TRUE(curve.keyframes[i] == parsed.keyframes[i]);
    }

    // Manual offset shifts every keyframe and clamps to slider bounds.
    parsed.applyManualOffset(50, 500, 10);
    ASSERT_EQ(70, parsed.keyframes[0].exposure);
    ASSERT_EQ(5500, parsed.keyframes[0].temperature);
    ASSERT_EQ(5, parsed.keyframes[0].tint);
    ASSERT_EQ(400, parsed.keyframes[2].exposure);
    ASSERT_EQ(10000, parsed.keyframes[2].temperature);
    ASSERT_EQ(100, parsed.keyframes[2].tint);

    // Strict parser rejection cases.
    LookAssistKeyframeCurve bad;
    ASSERT_FALSE(LookAssistKeyframeCurve::parse(QString(), &bad));
    ASSERT_FALSE(LookAssistKeyframeCurve::parse(QStringLiteral("0:20:5000:0;"), &bad));          // trailing ;
    ASSERT_FALSE(LookAssistKeyframeCurve::parse(QStringLiteral("0:20:5000"), &bad));            // 3 fields
    ASSERT_FALSE(LookAssistKeyframeCurve::parse(QStringLiteral("-1:0:5000:0"), &bad));          // negative frame
    ASSERT_FALSE(LookAssistKeyframeCurve::parse(QStringLiteral("10:0:5000:0;10:5:5000:0"), &bad)); // non-increasing
    ASSERT_FALSE(LookAssistKeyframeCurve::parse(QStringLiteral("10:0:5000:0;5:5:5000:0"), &bad));  // decreasing
    ASSERT_FALSE(LookAssistKeyframeCurve::parse(QStringLiteral("0:401:5000:0"), &bad));         // exp > 400
    ASSERT_FALSE(LookAssistKeyframeCurve::parse(QStringLiteral("0:0:1999:0"), &bad));           // temp < 2000
    ASSERT_FALSE(LookAssistKeyframeCurve::parse(QStringLiteral("0:0:5000:101"), &bad));         // tint > 100
    ASSERT_FALSE(LookAssistKeyframeCurve::parse(QStringLiteral("0:abc:5000:0"), &bad));         // non-int

    // Cap at 256 keyframes: 256 parses, 257 fails.
    QStringList list256;
    for (int i = 0; i < 256; ++i)
        list256.append(QStringLiteral("%1:0:5600:0").arg(i));
    ASSERT_TRUE(LookAssistKeyframeCurve::parse(list256.join(QLatin1Char(';')), &bad));
    ASSERT_EQ(static_cast<size_t>(256), bad.keyframes.size());

    list256.append(QStringLiteral("256:0:5600:0"));
    ASSERT_FALSE(LookAssistKeyframeCurve::parse(list256.join(QLatin1Char(';')), &bad));
    ASSERT_TRUE(bad.isEmpty());
}

TEST(LookAssistDynamic, XmlRoundTripAndByteIdenticalStaticXml)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());

    const QString dynamicXmlPath = dir.filePath(QStringLiteral("dynamic.marxml"));
    {
        QFile f(dynamicXmlPath);
        ASSERT_TRUE(f.open(QIODevice::WriteOnly | QIODevice::Text));
        QXmlStreamWriter w(&f);
        w.setAutoFormatting(true);
        w.writeStartDocument();
        w.writeStartElement(QStringLiteral("receipt"));
        w.writeAttribute(QStringLiteral("version"), QStringLiteral("4"));
        w.writeTextElement(QStringLiteral("lookAssistEnabled"), QStringLiteral("1"));
        w.writeTextElement(QStringLiteral("lookAssistDynamic"), QStringLiteral("1"));
        w.writeTextElement(QStringLiteral("lookAssistKeyframes"), QStringLiteral("0:10:5200:-3;60:90:6100:4"));
        w.writeEndElement();
        w.writeEndDocument();
    }

    ReceiptSettings loaded;
    QString err;
    ASSERT_TRUE(ReceiptLoader::loadFromFile(dynamicXmlPath, &loaded, &err));
    ASSERT_TRUE(loaded.lookAssistEnabled());
    ASSERT_TRUE(loaded.lookAssistDynamic());
    ASSERT_EQ(std::string("0:10:5200:-3;60:90:6100:4"), loaded.lookAssistKeyframes().toStdString());

    // Loading a Static XML (no dynamic tags) into an already-dynamic ReceiptSettings MUST reset both fields.
    const QString staticXmlPath = dir.filePath(QStringLiteral("static.marxml"));
    {
        QFile f(staticXmlPath);
        ASSERT_TRUE(f.open(QIODevice::WriteOnly | QIODevice::Text));
        QXmlStreamWriter w(&f);
        w.setAutoFormatting(true);
        w.writeStartDocument();
        w.writeStartElement(QStringLiteral("receipt"));
        w.writeAttribute(QStringLiteral("version"), QStringLiteral("4"));
        w.writeTextElement(QStringLiteral("lookAssistEnabled"), QStringLiteral("1"));
        w.writeEndElement();
        w.writeEndDocument();
    }
    ASSERT_TRUE(ReceiptLoader::loadFromFile(staticXmlPath, &loaded, &err));
    ASSERT_FALSE(loaded.lookAssistDynamic());
    ASSERT_TRUE(loaded.lookAssistKeyframes().isEmpty());

    // Verify MainWindow::writeXmlElementsToFile omits dynamic tags whenever lookAssistDynamic() is false
    // (preserving byte-identical static XML).
    const QString mainWindowPath = repo_file_path(QStringLiteral("platform/qt/MainWindow.cpp"));
    ASSERT_FALSE(mainWindowPath.isEmpty());
    QFile mwFile(mainWindowPath);
    ASSERT_TRUE(mwFile.open(QIODevice::ReadOnly | QIODevice::Text));
    const QString mwSource = QString::fromUtf8(mwFile.readAll());
    ASSERT_TRUE(mwSource.contains(QStringLiteral("if( receipt->lookAssistDynamic() )")));
    ASSERT_TRUE(mwSource.contains(QStringLiteral("xmlWriter->writeTextElement( \"lookAssistDynamic\"")));
    ASSERT_TRUE(mwSource.contains(QStringLiteral("xmlWriter->writeTextElement( \"lookAssistKeyframes\"")));
}

TEST(LookAssistDynamic, ExportReceiptCloneAndApplyDynamicForFrameParity)
{
    ReceiptSettings src;
    src.setLookAssistEnabled(true);
    src.setLookAssistDynamic(true);
    src.setLookAssistKeyframes(QStringLiteral("0:0:5000:0;100:120:6400:-8"));

    ReceiptSettings dst;
    export_receipt::copyLookAssistAndRawLevelsForExport(&dst, &src, true);
    ASSERT_TRUE(dst.lookAssistDynamic());
    ASSERT_EQ(src.lookAssistKeyframes().toStdString(), dst.lookAssistKeyframes().toStdString());

    LookAssistKeyframeCurve curve;
    ASSERT_TRUE(LookAssistKeyframeCurve::parse(dst.lookAssistKeyframes(), &curve));

    auto processing = std::make_unique<processingObject_t>();
    *processing = {};
    ReceiptApplier::DynamicLookAssistFrameState state;

    // Frame 0: first apply updates processing and returns true.
    ASSERT_TRUE(ReceiptApplier::applyDynamicLookAssistForFrame(curve, processing.get(), 0, &state));
    ASSERT_NEAR(receipt_grade::exposureStops(0), processing->exposure_stops, 1e-9);
    ASSERT_NEAR(5000.0, processing->kelvin, 1e-9);
    ASSERT_NEAR(receipt_grade::tint(0), processing->wb_tint, 1e-9);

    // Repeating frame 0 (identical quantized values): returns false (no redundant LUT rebuild).
    ASSERT_FALSE(ReceiptApplier::applyDynamicLookAssistForFrame(curve, processing.get(), 0, &state));

    // Frame 100: quantized values changed -> returns true and matches receipt_grade mapping.
    ASSERT_TRUE(ReceiptApplier::applyDynamicLookAssistForFrame(curve, processing.get(), 100, &state));
    ASSERT_NEAR(receipt_grade::exposureStops(120), processing->exposure_stops, 1e-9);
    ASSERT_NEAR(6400.0, processing->kelvin, 1e-9);
    ASSERT_NEAR(receipt_grade::tint(-8), processing->wb_tint, 1e-9);
    ASSERT_FALSE(ReceiptApplier::applyDynamicLookAssistForFrame(curve, processing.get(), 100, &state));
}

TEST(LookAssistDynamic, StrictXmlBoundaryValidationAndCanonicalization)
{
    bool valid = false;
    ASSERT_TRUE(parseLookAssistDynamicXmlFlag(QStringLiteral("1"), &valid));
    ASSERT_TRUE(valid);
    ASSERT_TRUE(parseLookAssistDynamicXmlFlag(QStringLiteral(" true "), &valid));
    ASSERT_TRUE(valid);
    ASSERT_TRUE(parseLookAssistDynamicXmlFlag(QStringLiteral("TRUE"), &valid));
    ASSERT_TRUE(valid);

    ASSERT_FALSE(parseLookAssistDynamicXmlFlag(QStringLiteral("0"), &valid));
    ASSERT_TRUE(valid);
    ASSERT_FALSE(parseLookAssistDynamicXmlFlag(QStringLiteral("false"), &valid));
    ASSERT_TRUE(valid);
    ASSERT_FALSE(parseLookAssistDynamicXmlFlag(QStringLiteral("FALSE"), &valid));
    ASSERT_TRUE(valid);

    // Garbage flags must fail closed to false with valid=false.
    ASSERT_FALSE(parseLookAssistDynamicXmlFlag(QStringLiteral("2"), &valid));
    ASSERT_FALSE(valid);
    ASSERT_FALSE(parseLookAssistDynamicXmlFlag(QStringLiteral("yes"), &valid));
    ASSERT_FALSE(valid);
    ASSERT_FALSE(parseLookAssistDynamicXmlFlag(QStringLiteral("abc"), &valid));
    ASSERT_FALSE(valid);
    ASSERT_FALSE(parseLookAssistDynamicXmlFlag(QStringLiteral(""), &valid));
    ASSERT_FALSE(valid);

    // Keyframe canonicalizer accepts valid curves and strips invalid/unsorted ones.
    ASSERT_EQ(std::string("0:10:5200:-3;60:90:6100:4"),
              canonicalizeLookAssistKeyframes(QStringLiteral(" 0:10:5200:-3;60:90:6100:4 ")).toStdString());
    ASSERT_TRUE(canonicalizeLookAssistKeyframes(QStringLiteral("10:0:5000:0;5:0:5000:0")).isEmpty());
    ASSERT_TRUE(canonicalizeLookAssistKeyframes(QStringLiteral("0:999:5000:0")).isEmpty());
    ASSERT_TRUE(canonicalizeLookAssistKeyframes(QStringLiteral("garbage")).isEmpty());

    // End-to-end ReceiptLoader XML boundary rejection.
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString badXmlPath = dir.filePath(QStringLiteral("malformed_dynamic.marxml"));
    {
        QFile f(badXmlPath);
        ASSERT_TRUE(f.open(QIODevice::WriteOnly | QIODevice::Text));
        QXmlStreamWriter w(&f);
        w.setAutoFormatting(true);
        w.writeStartDocument();
        w.writeStartElement(QStringLiteral("receipt"));
        w.writeAttribute(QStringLiteral("version"), QStringLiteral("4"));
        w.writeTextElement(QStringLiteral("lookAssistEnabled"), QStringLiteral("1"));
        w.writeTextElement(QStringLiteral("lookAssistDynamic"), QStringLiteral("2"));
        w.writeTextElement(QStringLiteral("lookAssistKeyframes"), QStringLiteral("10:0:5000:0;5:0:5000:0"));
        w.writeEndElement();
        w.writeEndDocument();
    }
    ReceiptSettings loaded;
    QString err;
    ASSERT_TRUE(ReceiptLoader::loadFromFile(badXmlPath, &loaded, &err));
    ASSERT_FALSE(loaded.lookAssistDynamic());
    ASSERT_TRUE(loaded.lookAssistKeyframes().isEmpty());

    // Valid "true" flag + valid keyframes round-trip canonically.
    const QString trueXmlPath = dir.filePath(QStringLiteral("true_dynamic.marxml"));
    {
        QFile f(trueXmlPath);
        ASSERT_TRUE(f.open(QIODevice::WriteOnly | QIODevice::Text));
        QXmlStreamWriter w(&f);
        w.setAutoFormatting(true);
        w.writeStartDocument();
        w.writeStartElement(QStringLiteral("receipt"));
        w.writeAttribute(QStringLiteral("version"), QStringLiteral("4"));
        w.writeTextElement(QStringLiteral("lookAssistEnabled"), QStringLiteral("1"));
        w.writeTextElement(QStringLiteral("lookAssistDynamic"), QStringLiteral("true"));
        w.writeTextElement(QStringLiteral("lookAssistKeyframes"), QStringLiteral("0:10:5200:-3;60:90:6100:4"));
        w.writeEndElement();
        w.writeEndDocument();
    }
    ASSERT_TRUE(ReceiptLoader::loadFromFile(trueXmlPath, &loaded, &err));
    ASSERT_TRUE(loaded.lookAssistDynamic());
    ASSERT_EQ(std::string("0:10:5200:-3;60:90:6100:4"), loaded.lookAssistKeyframes().toStdString());
}

TEST(LookAssistDynamic, CdngResumeDigestDistinguishesCurvesAndSkipsStatic)
{
    LookAssistKeyframeCurve emptyCurve;
    ASSERT_TRUE(lookAssistDynamicCurveDigest(emptyCurve).isEmpty());

    LookAssistKeyframeCurve staticCurve;
    staticCurve.keyframes = { { 0, 20, 5600, 0 } };
    ASSERT_TRUE(lookAssistDynamicCurveDigest(staticCurve).isEmpty());

    LookAssistKeyframeCurve curveA;
    curveA.keyframes = { { 0, 20, 5400, -2 }, { 60, 100, 6200, 4 } };
    const QString digestA1 = lookAssistDynamicCurveDigest(curveA);
    const QString digestA2 = lookAssistDynamicCurveDigest(curveA);
    ASSERT_EQ(16, digestA1.size());
    ASSERT_EQ(digestA1.toStdString(), digestA2.toStdString());

    LookAssistKeyframeCurve curveB = curveA;
    curveB.keyframes[1].exposure = 110;
    const QString digestB = lookAssistDynamicCurveDigest(curveB);
    ASSERT_EQ(16, digestB.size());
    ASSERT_TRUE(digestA1 != digestB);
}

TEST(LookAssistDynamic, ExportReadinessAndInFlightManualTrimWiring)
{
    // Static Look Assist landed -> frozen.
    ASSERT_TRUE(export_receipt::shouldFreezeLookAssistWithDynamicReadiness(
        true, true, false, QString()));
    // Dynamic Look Assist landed with valid curve -> frozen (preserves user trims).
    ASSERT_TRUE(export_receipt::shouldFreezeLookAssistWithDynamicReadiness(
        true, true, true, QStringLiteral("0:10:5200:0;30:80:6000:2")));
    // Dynamic Look Assist landed but curve still pending (empty or malformed) -> NOT frozen.
    ASSERT_FALSE(export_receipt::shouldFreezeLookAssistWithDynamicReadiness(
        true, true, true, QString()));
    ASSERT_FALSE(export_receipt::shouldFreezeLookAssistWithDynamicReadiness(
        true, true, true, QStringLiteral("malformed")));
    // r4 #3: Dynamic Look Assist that ALREADY reverted via safety fallback -> settled, freeze baseline verbatim!
    ASSERT_TRUE(export_receipt::shouldFreezeLookAssistWithDynamicReadiness(
        true, true, true, QString(), true));
    // Look Assist disabled -> stays frozen even if dynamic bit is set.
    ASSERT_TRUE(export_receipt::shouldFreezeLookAssistWithDynamicReadiness(
        true, false, true, QString()));
    // Base not frozen -> stays not frozen.
    ASSERT_FALSE(export_receipt::shouldFreezeLookAssistWithDynamicReadiness(
        false, true, true, QStringLiteral("0:10:5200:0;30:80:6000:2")));

    // Verify async Look Assist landing, clean sampler shutdown, and in-flight trim wiring in MainWindow.cpp.
    const QString mainWindowPath = repo_file_path(QStringLiteral("platform/qt/MainWindow.cpp"));
    ASSERT_FALSE(mainWindowPath.isEmpty());
    QFile mwFile(mainWindowPath);
    ASSERT_TRUE(mwFile.open(QIODevice::ReadOnly | QIODevice::Text));
    const QString mwSource = QString::fromUtf8(mwFile.readAll());
    ASSERT_TRUE(mwSource.contains(QStringLiteral("m_dynamicLookAssistSampler.stopAndJoin();")));
    ASSERT_TRUE(mwSource.contains(QStringLiteral("startDynamicLookAssistSamplingForReceipt( activeReceipt, r.analysisFrame, m_lastLookAssistWbBounds );")));
    ASSERT_TRUE(mwSource.contains(QStringLiteral("look_assist_lifecycle::deliveryCurve(")));
    ASSERT_TRUE(mwSource.contains(QStringLiteral("dExp, dTemp, dTint, editedCurve, &keptSavedEdit );")));
    ASSERT_FALSE(mwSource.contains(QStringLiteral("landedCurve.applyManualOffset(")));
    ASSERT_TRUE(mwSource.contains(QStringLiteral("export_receipt::shouldFreezeLookAssistWithDynamicReadiness(")));

    // Source-pin RenderFrameThread.cpp: must use mlvSetThreadLocalProcessingOverride, never mutate m_pMlvObject->processing.
    const QString rftPath = repo_file_path(QStringLiteral("platform/qt/RenderFrameThread.cpp"));
    QFile rftFile(rftPath);
    ASSERT_TRUE(rftFile.open(QIODevice::ReadOnly | QIODevice::Text));
    const QString rftSource = QString::fromUtf8(rftFile.readAll());
    ASSERT_TRUE(rftSource.contains(QStringLiteral("mlvSetThreadLocalProcessingOverride")));
    ASSERT_FALSE(rftSource.contains(QStringLiteral("processingSetExposureStops( m_pMlvObject->processing")));

    // Source-pin DynamicLookAssistSampler.h: must open with MLV_OPEN_FULL (not MLV_OPEN_PREVIEW) and join on shutdown.
    const QString samplerPath = repo_file_path(QStringLiteral("platform/qt/DynamicLookAssistSampler.h"));
    QFile samplerFile(samplerPath);
    ASSERT_TRUE(samplerFile.open(QIODevice::ReadOnly | QIODevice::Text));
    const QString samplerSource = QString::fromUtf8(samplerFile.readAll());
    ASSERT_TRUE(samplerSource.contains(QStringLiteral("MLV_OPEN_FULL")));
    ASSERT_FALSE(samplerSource.contains(QStringLiteral("MLV_OPEN_PREVIEW")));
    ASSERT_TRUE(samplerSource.contains(QStringLiteral("void stopAndJoin()")));
    // stopAndJoin() wakes the Qt worker thread, waits for it to end and only then deletes it.
    ASSERT_TRUE(samplerSource.contains(QStringLiteral("QThread::create(")));
    ASSERT_TRUE(samplerSource.contains(QStringLiteral("m_thread->start();")));
    const int stopAt = samplerSource.indexOf(QStringLiteral("void stopAndJoin()"));
    const int wakeAt = samplerSource.indexOf(QStringLiteral("m_cv.notify_all();"), stopAt);
    const int joinAt = samplerSource.indexOf(QStringLiteral("m_thread->wait();"), wakeAt);
    const int deleteAt = samplerSource.indexOf(QStringLiteral("m_thread.reset();"), joinAt);
    const int stopEnd = samplerSource.indexOf(QStringLiteral("\n    }\n"), stopAt);
    ASSERT_TRUE(stopAt > 0 && wakeAt > stopAt && joinAt > wakeAt && deleteAt > joinAt && stopEnd > deleteAt);
    ASSERT_TRUE(samplerSource.contains(QStringLiteral("processingFreeClone( privateProc )")));
    ASSERT_TRUE(samplerSource.contains(QStringLiteral("if( stoppedPtr->load( std::memory_order_acquire ) ) return;")));
    ASSERT_TRUE(samplerSource.contains(QStringLiteral("Qt::DirectConnection")));
    ASSERT_TRUE(samplerSource.contains(QStringLiteral("genPtr->compare_exchange_strong(")));

    // Major #3 + r4 #2: pending manual trim delta math + <=1-keyframe direct receipt application (with bounds clamping).
    const export_receipt::DynamicPendingTrimDelta noTrim =
        export_receipt::computeDynamicPendingTrimDelta(40, 5600, -2, 40, 5600, -2);
    ASSERT_FALSE(noTrim.active);
    const export_receipt::DynamicPendingTrimDelta trim =
        export_receipt::computeDynamicPendingTrimDelta(75, 5950, 3, 40, 5600, -2);
    ASSERT_TRUE(trim.active);
    ASSERT_EQ(35, trim.dExp);
    ASSERT_EQ(350, trim.dTemp);
    ASSERT_EQ(5, trim.dTint);
    LookAssistKeyframeCurve sampledCurve;
    sampledCurve.keyframes = { { 0, 40, 5600, -2 }, { 60, 120, 6200, 4 } };
    sampledCurve.applyManualOffset(trim.dExp, trim.dTemp, trim.dTint);
    ASSERT_EQ(75, sampledCurve.keyframes[0].exposure);
    ASSERT_EQ(5950, sampledCurve.keyframes[0].temperature);
    ASSERT_EQ(3, sampledCurve.keyframes[0].tint);
    ASSERT_EQ(155, sampledCurve.keyframes[1].exposure);
    ASSERT_EQ(6550, sampledCurve.keyframes[1].temperature);
    ASSERT_EQ(9, sampledCurve.keyframes[1].tint);

    // <= 1 keyframe (constant-lighting collapse or 1-frame cut): pending trim applies directly onto receipt & clamps.
    ReceiptSettings singleKfReceipt;
    singleKfReceipt.setExposure(380);
    singleKfReceipt.setTemperature(9800);
    singleKfReceipt.setTint(98);
    export_receipt::applyDynamicPendingTrimToReceipt(&singleKfReceipt, trim);
    ASSERT_EQ(400, singleKfReceipt.exposure());
    ASSERT_EQ(10000, singleKfReceipt.temperature());
    ASSERT_EQ(100, singleKfReceipt.tint());

    ReceiptSettings defaultTempReceipt;
    defaultTempReceipt.setExposure(20);
    defaultTempReceipt.setTemperature(-1);
    defaultTempReceipt.setTint(-5);
    export_receipt::applyDynamicPendingTrimToReceipt(&defaultTempReceipt, trim);
    ASSERT_EQ(55, defaultTempReceipt.exposure());
    ASSERT_EQ(6350, defaultTempReceipt.temperature());
    ASSERT_EQ(0, defaultTempReceipt.tint());

    // Blocker #2 + Majors #3, #4, #5 + r4/r5 source pins in MainWindow.cpp.
    ASSERT_TRUE(mwSource.contains(QStringLiteral("processingCloneForRenderOverride( m_pProcessingObject )")));
    ASSERT_TRUE(mwSource.contains(QStringLiteral("m_exportPendingDynamicTrims")));
    ASSERT_TRUE(mwSource.contains(QStringLiteral("m_lookAssistSafetyFallbackReceipts.remove( receiptTarget )")));
    ASSERT_TRUE(mwSource.contains(QStringLiteral("&& !m_exportQueue.first()->isExportSnapshot()")));
    ASSERT_TRUE(mwSource.contains(QStringLiteral("&& !m_lastLookAssistSafetyFallback")));
    ASSERT_TRUE(mwSource.contains(QStringLiteral("avfDynamicActive")));
}

// Blocker 2 of the review of 93be90c7. On master the curve is there when the user edits, and each step of a slider moves its keys and
// stops them at the end of the range. The first two rows are the ones of the finding: the sum of their steps gives 190 and 421.
TEST(LookAssistDynamic, EditsOfAPendingCurveEndAsOnACurveThatIsThere)
{
    enum { Exposure, Temperature, Tint };
    const auto step = [](int control, int delta, auto &&move) {
        move(control == Exposure ? delta : 0, control == Temperature ? delta : 0, control == Tint ? delta : 0);
    };
    struct Row { int control; std::vector<int> slider; int key; int expected; };
    for (const Row &row : {Row{Exposure, {149, 400, 149}, 190, 149}, Row{Exposure, {149, 400, 380}, 190, 380},
                           Row{Exposure, {-100, -400, -100}, -150, -100}, Row{Exposure, {149, 160, 149}, 190, 190},
                           Row{Temperature, {5600, 10000, 5600}, 6100, 5600}, Row{Temperature, {5600, 2000, 5600}, 5000, 5600},
                           Row{Tint, {40, 100, 40}, 55, 40}, Row{Tint, {-40, -100, -40}, -55, -40}})
    {
        LookAssistKeyframeCurve there;
        there.keyframes = {{0, 10, 5400, 5}, {30, 10, 5400, 5}};
        LookAssistKeyframe &last = there.keyframes.back();
        int &key = row.control == Exposure ? last.exposure : row.control == Temperature ? last.temperature : last.tint;
        key = row.key;
        const LookAssistKeyframeCurve sampled = there;
        lookassist::LookAssistManualEdits edits;
        for (size_t i = 1; i < row.slider.size(); ++i)
        {
            const int delta = row.slider[i] - row.slider[i - 1];
            step(row.control, delta, [&](int e, int t, int n) { there.applyManualOffset(e, t, n); edits.step(e, t, n); });
        }
        ASSERT_EQ(row.expected, key);   // master
        ASSERT_EQ(there.serialize().toStdString(), edits.applied(sampled).serialize().toStdString());
    }

    // Any history, on keys all over the ranges.
    quint32 next = 1;
    const auto random = [&next](int low, int high) {
        next = next * 1664525u + 1013904223u;
        return low + int((next >> 8) % quint32(high - low + 1));
    };
    for (int run = 0; run < 400; ++run)
    {
        LookAssistKeyframeCurve there;
        for (int frame = 0; frame < 5; ++frame)
            there.keyframes.push_back({frame, random(-400, 400), random(2000, 10000), random(-100, 100)});
        const LookAssistKeyframeCurve sampled = there;
        lookassist::LookAssistManualEdits edits;
        for (int i = random(0, 9); i > 0; --i)
        {
            const int control = random(0, 2);
            const int most = control == Exposure ? 800 : control == Temperature ? 8000 : 200;
            step(control, random(-most, most), [&](int e, int t, int n) { there.applyManualOffset(e, t, n); edits.step(e, t, n); });
        }
        ASSERT_EQ(there.serialize().toStdString(), edits.applied(sampled).serialize().toStdString());
    }

    // The window leaves a curve of one key alone, as the sliders hold that grade.
    LookAssistKeyframeCurve one;
    one.keyframes = {{0, 190, 6100, 55}};
    lookassist::LookAssistManualEdits edits;
    edits.step(251, 0, 0);
    ASSERT_TRUE(edits.applied(one).keyframes == one.keyframes);

    // Adversary A1 on 649990b4: the record of the landing has the three sums, and the range of the keys when a sum hides a stop. With the
    // input of the finding, 100 -> 400 -> 100, the sum is 0 and the key of 200 ends at 100.
    ASSERT_TRUE(edits.stops().isEmpty());
    lookassist::LookAssistManualEdits hidden;
    hidden.step(300, 0, 0);
    hidden.step(-300, 0, 0);
    ASSERT_EQ(0, hidden.exposure.add);
    ASSERT_EQ(100, hidden.exposure.applied(100));
    ASSERT_EQ(100, hidden.exposure.applied(200));
    ASSERT_EQ(std::string("-400:100;2000:10000;-100:100"), hidden.stops().toStdString());
}

// Blocker 1 of the review of 93be90c7, with the contrast of the finding. The grade has landed, its curve has not, and the user sets the
// contrast to 100 and queues an export. The export takes that grade as it is and gets the curve that is owed: no second solve.
TEST(LookAssistDynamic, AnExportQueuedWhileTheCurveIsPendingKeepsTheGradeOfTheUser)
{
    const auto owner = std::make_shared<int>(1);
    const std::shared_ptr<const lookassist::LookAssistCurveInputs> inputs(
        owner, reinterpret_cast<const lookassist::LookAssistCurveInputs *>(owner.get()));   // never read
    ReceiptSettings row;
    row.setLookAssistEnabled(true);
    row.setLookAssistDynamic(true);
    row.setLookAssistGradeLanded(true);
    row.setPendingLookCurve({inputs, {}});
    row.setContrast(100);
    row.stepPendingLookCurve(251, 0, 0);
    export_receipt::storeDynamicKeyframes(&row, QString(), true);   // as setReceipt() does before each export
    ASSERT_TRUE(row.pendingLookCurve().inputs == inputs);
    ASSERT_EQ(251, row.pendingLookCurve().edits.exposure.add);

    const auto freeze = [&row] {
        return export_receipt::shouldFreezeLookAssistWithDynamicReadiness(
            export_receipt::shouldFreezeLookAssistForExport(row.lookAssistEnabled(), row.lookAssistGradeLanded(), false),
            row.lookAssistEnabled(), row.lookAssistDynamic(), row.lookAssistKeyframes(), false, row.pendingLookCurve().inputs != nullptr);
    };
    ASSERT_TRUE(freeze());
    ReceiptSettings job;
    job.setContrast(row.contrast());
    export_receipt::copyLookAssistAndRawLevelsForExport(&job, &row, freeze());
    ASSERT_FALSE(export_receipt::shouldRunLookAssistInSetSliders(true, &job));
    ASSERT_EQ(100, job.contrast());
    ASSERT_TRUE(job.pendingLookCurve().inputs == inputs);
    ASSERT_EQ(251, job.pendingLookCurve().edits.exposure.add);

    // A grade that has not landed is still solved in the export.
    row.setLookAssistGradeLanded(false);
    ASSERT_FALSE(freeze());
    // The keys take the place of the pending curve, and whatever clears the keys of a receipt clears that too.
    ReceiptSettings landed = row, cleared = row, off = row;
    landed.setLookAssistKeyframes(QStringLiteral("0:10:5200:0;30:80:6000:2"));
    cleared.setLookAssistKeyframes(QString());
    export_receipt::storeDynamicKeyframes(&off, QString(), false);
    for (const ReceiptSettings &receipt : {landed, cleared, off}) ASSERT_TRUE(receipt.pendingLookCurve().inputs == nullptr);
    ASSERT_TRUE(row.pendingLookCurve().inputs == inputs);
    // And the other way round: a receipt has its keys or a curve that is still to come (adversary A9 on 649990b4).
    landed.setPendingLookCurve({inputs, {}});
    ASSERT_TRUE(landed.lookAssistKeyframes().isEmpty() && landed.pendingLookCurve().inputs == inputs);
    landed.setLookAssistKeyframes(QStringLiteral("0:10:5200:0;30:80:6000:2"));
    landed.setPendingLookCurve({});
    ASSERT_FALSE(landed.lookAssistKeyframes().isEmpty());
}

// Read only, because the window cannot be run here: it takes the steps above, on each way out of the time that the curve is pending.
TEST(LookAssistDynamic, TheWindowKeepsThePendingCurveOnItsReceipt)
{
    QFile file(repo_file_path(QStringLiteral("platform/qt/MainWindow.cpp")));
    ASSERT_TRUE(file.open(QIODevice::ReadOnly | QIODevice::Text));
    const QString src = QString::fromUtf8(file.readAll()).simplified();
    const auto body = [&](const char *from, const char *to) {
        const int begin = src.indexOf(QString::fromLatin1(from));
        const int end = src.indexOf(QString::fromLatin1(to), begin + 1);
        return begin > 0 && end > begin ? src.mid(begin, end - begin) : QString();
    };
    const auto inOrder = [](const QString &text, std::initializer_list<const char *> steps) {
        int last = -1;
        for (const char *step : steps)
        {
            const int at = text.indexOf(QString::fromLatin1(step));
            if (at <= last || text.count(QString::fromLatin1(step)) != 1) return false;
            last = at;
        }
        return true;
    };
    // The start puts the offered inputs on a receipt that has neither keys nor a pending curve, and an ordinary apply samples from them.
    // First the source: the clip can have been opened again from another file under its name (adversary A4 on 649990b4).
    ASSERT_TRUE(inOrder(body("void MainWindow::startDynamicLookAssistSamplingForReceipt(", "void MainWindow::applyDynamicLookAssistManualOffset("), {
        "owed && !DynamicLookAssistSampler::isOfSource( *owed, m_pMlvObject ) ) receipt->setPendingLookCurve( {} );",
        "if( offeredInputs && !receipt->pendingLookCurve().inputs && receipt->lookAssistEnabled() && receipt->lookAssistDynamic() "
        "&& lookassist::canonicalizeLookAssistKeyframes( receipt->lookAssistKeyframes() ).isEmpty() "
        "&& solversCut( *offeredInputs ).first < solversCut( *offeredInputs ).second ) "
        "receipt->setPendingLookCurve( { offeredInputs, {} } );",
        "const auto curveInputs = curveOwed ? receipt->pendingLookCurve().inputs : offeredInputs;",
        "const bool solverEdit = curveOwed && !( currentLookTimer().isValid() || m_nextClipAdmission.pending() );",
        // The start does not wait for a render (blocker 2 of the review of 8d2f749a): every read of the RAW state on screen is within one
        // that only tries the lock.
        "std::optional<DynamicLookAssistSampler::TryRead> launchRead( std::in_place, m_pMlvObject, solverEdit ); "
        "const QByteArray launchGrade = dynamicSamplingGrade( &job.calibration );",
        "job.liveDarkFrame = DynamicLookAssistSampler::darkFrameId( m_pMlvObject );",
        "launchRead.reset();",
        "DynamicLookAssistSampler::fillDarkFrame( job, m_pMlvObject, ui->lineEditDarkFrameFile->text(), solverEdit );",
        // The files are asked again when the curve lands (blocker 3 of that review).
        "if( curveInputs ) job.stampAtDelivery = [this]() { "
        "return m_pMlvObject ? DynamicLookAssistSampler::openStamp( m_pMlvObject ) : QByteArray(); };",
        "m_dynamicLookAssistSampler.start( std::move( job ),",
        // The landing: the edits of the receipt, one by one, and the sum of the sliders on every other route.
        "const lookassist::PendingLookCurve owed = solverCurve && ACTIVE_RECEIPT->pendingLookCurve().inputs == curveInputs "
        "? ACTIVE_RECEIPT->pendingLookCurve() : lookassist::PendingLookCurve();",
        "const int dExp = owed.inputs ? 0 : ui->horizontalSliderExposure->value() - launchExp;",
        "const auto landedCurve = owed.edits.applied( delivered );",
        "ACTIVE_RECEIPT->setLookAssistKeyframes( deliveredKeys );",
        // The credit is for the grade on screen, asked for without a wait for a render (adversary A5 on 649990b4).
        "bool sameScreen = !solverEditing; if( DynamicLookAssistSampler::RawRead now; solverEditing && now.take( m_pMlvObject ) ) "
        "{ const DynamicLookAssistSampler::RawRead::Use use( now ); "
        "sameScreen = !launchGrade.isEmpty() && launchGrade == dynamicSamplingGrade(); }",
        "const bool measured = result.allSamplesMeasured && ( !solverCurve || ( sameScreen &&",
        // The record of the landing does not wait either.
        "std::optional<DynamicLookAssistSampler::TryRead> landingRead( std::in_place, m_pMlvObject, solverEditing );",
        "launchGrade, landedCurve.keyframes.size(), owed.inputs ? launchExp : ui->horizontalSliderExposure->value(),",
        ".arg( dynamicReplayBinding( &launchCalibration ) )",
        "landingRead.reset();"}));
    // Each step of a slider.
    ASSERT_TRUE(inOrder(body("void MainWindow::applyDynamicLookAssistManualOffset(", "void MainWindow::resumeOwedLookCurve("), {
        "if( ACTIVE_RECEIPT->pendingLookCurve().inputs && receiptOwnedByLoadedClip( \"look-assist-dynamic-offset\" ) ) "
        "{ ACTIVE_RECEIPT->stepPendingLookCurve( dExp, dTemp, dTint ); return; }",
        "m_activeDynamicLookCurve.applyManualOffset( dExp, dTemp, dTint );"}));
    // Each place that has cancelled the sampler and then gets no new solve: a clip that comes back, a Stop, and a cut whose solve gave way
    // to an edit (adversary A2 on 649990b4).
    ASSERT_EQ(6, src.count(QStringLiteral("resumeOwedLookCurve(); return;")));
    ASSERT_TRUE(body("void MainWindow::on_spinBoxCutIn_valueChanged(", "void MainWindow::on_spinBoxCutOut_valueChanged(").contains(QStringLiteral(
        "finish(); if( !m_cutInLookPending ) resumeOwedLookCurve(); return;")));
    ASSERT_TRUE(body("void MainWindow::resumePendingLookAssistAfterPlayStop(", "void MainWindow::executePendingLookAssistResume(").contains(
        QStringLiteral("if( m_lookAssistResumeSuppressDepth == 0 ) resumeOwedLookCurve(); return;")));
    ASSERT_TRUE(inOrder(body("void MainWindow::resumeOwedLookCurve(", "GpuPreviewProcessingConfig MainWindow::"), {
        "if( !inputs || !receiptOwnedByLoadedClip( \"look-assist-owed-curve\" ) ) return;",
        // The worker can still fail. It is then started once more, for this request (adversary A2 on ea16a3e6).
        "if( m_dynamicLookAssistSampler.isSamplingInFlight() ) { m_owedLookCurveWanted = m_dynamicLookAssistSampler.generation(); return; }",
        "startDynamicLookAssistSamplingForReceipt( ACTIVE_RECEIPT, inputs->anchor.frameIndex, inputs->wbBounds );"}));
    ASSERT_EQ(1, src.count(QStringLiteral("m_failedAutomatedLookGeneration = result.generation; clearDynamicPendingTrim(); "
                                          "resumeIfWaiting( result.receiptIdentity ); "
                                          "if( m_owedLookCurveWanted == result.generation ) resumeOwedLookCurve(); } return; }")));
    // The record of the landing explains the keys, also after a stop at the end of a slider.
    ASSERT_EQ(1, src.count(QStringLiteral("const QString trimStops = owedTrim.stops().isEmpty() ? QString() "
                                          ": QStringLiteral(\" trim_ranges=\") + owedTrim.stops();")));
    ASSERT_EQ(1, src.count(QStringLiteral(".arg( toolButtonChromaSmoothCurrentIndex() ) + trimStops );")));
    // The controls on their way into the receipt, a paste within one clip, and the queue of the export.
    ASSERT_TRUE(body("void MainWindow::setReceipt(", "void MainWindow::replaceReceipt(").contains(QStringLiteral(
        "export_receipt::storeDynamicKeyframes( receipt, export_receipt::serializedDynamicKeyframesForSetReceipt(")));
    ASSERT_EQ(1, src.count(QStringLiteral("receiptTarget->setPendingLookCurve( receiptSource->pendingLookCurve() );")));
    ASSERT_EQ(1, src.count(QStringLiteral("safetyFallbackLanded, rowReceipt->pendingLookCurve().inputs != nullptr );")));
    // The export samples the curve on its clip before the sliders are set, and only for a job that is not solved again.
    ASSERT_TRUE(inOrder(body("void MainWindow::exportHandler( void )", "//Fill label in StatusDialog"), {
        "job->isExportSnapshot() && job->pendingLookCurve().inputs",
        "DynamicLookAssistSampler::finishPendingCurve( *job, m_pMlvObject, job->fileName() );",
        "if( !sampled ) m_exportCurvesLost << job->fileName();",
        "setSliders( m_exportQueue.first(), false );",
        // Without that curve the job stays frozen at the grade of the sliders, so the export measures none around the edited ones
        // (blocker 1 of the review of 8d2f749a), and the message at the end of the batch names the clip.
        "&& !m_exportQueue.first()->isExportSnapshot()",
        "ReceiptApplier::sampleDynamicLookAssistCurve( m_pMlvObject,"}));
    const QString exportBody = body("void MainWindow::exportHandler( void )", "void MainWindow::on_actionPlay_triggered(");
    ASSERT_FALSE(exportBody.isEmpty() || exportBody.contains(QStringLiteral("setExportSnapshot(")));
    ASSERT_TRUE(inOrder(exportBody, {
        "m_exportCurvesLost.clear();",
        "const bool showResult = ui->actionNotificationExportFinished->isChecked() || !lostCurves.isEmpty();",
        "if( showResult ) QMessageBox::warning( this, tr( \"Export\" ), tr( \"Not every file was exported completely.\" ) + lostCurves );",
        "if( showResult ) QMessageBox::information( this, tr( \"Export\" ), tr( \"Export is ready.\" ) + lostCurves );",
        "if( showResult ) QMessageBox::information( this, tr( \"Export\" ), tr( \"Export aborted.\" ) + lostCurves );"}));
    // Every file that the user writes gets the keys of a pending curve (adversary A1 on b718561c). They are measured on a copy, and before
    // the old file is opened: that empties it, and the measurement can take a while.
    ASSERT_TRUE(inOrder(body("void MainWindow::saveSession(QString fileName)", "void MainWindow::resetReceiptWithDefault("), {
        "setReceipt( ACTIVE_RECEIPT );",
        // One limit for all clips of the file, taken before the first of them.
        "const auto until = std::chrono::steady_clock::now() + lookassist::kCurveWaitForFile; "
        "for( int i = 0; i < SESSION_CLIP_COUNT; i++ ) { rows.push_back( *GET_RECEIPT(i) ); if( !finishCurveForFile( rows.back(), GET_CLIP(i)->getPath(), until ) )",
        "file.open(QIODevice::WriteOnly);",
        "look_assist_lifecycle::sessionReceipt( rows[size_t(i)], rawlevels::levelsOwnership( GET_RECEIPT(i) ) );",
        "file.close();",
        "warnOfCurvesNotInFile( unmeasured );"}));
    ASSERT_TRUE(inOrder(body("void MainWindow::on_actionExportReceipt_triggered()", "void MainWindow::readXmlElementsFromFile("), {
        "setReceipt( ACTIVE_RECEIPT );",
        "ReceiptSettings saved = *GET_RECEIPT( clipToExport );",
        "finishCurveForFile( saved, GET_CLIP( clipToExport )->getPath(), std::chrono::steady_clock::now() + lookassist::kCurveWaitForFile );",
        "file.open(QIODevice::WriteOnly);",
        "writeXmlElementsToFile( &xmlWriter, &saved );",
        "file.close();",
        "warnOfCurvesNotInFile("}));
    // The message says nothing about what the file holds: neither path looks whether the write worked (adversary A4 on 3c85b7c2).
    ASSERT_TRUE(body("void MainWindow::warnOfCurvesNotInFile(", "void MainWindow::saveSession(QString fileName)").contains(QStringLiteral(
        "tr( \"The dynamic Look Assist curve of these clips could not be measured, so it is not saved:\\n%1\" )")));
    // The batch solves a receipt without keys again, which undoes the edits. So there is no job without them.
    ASSERT_TRUE(inOrder(body("void MainWindow::batchQueueAddClips(", "bool MainWindow::writeReceiptFile("), {
        "setReceipt( ACTIVE_RECEIPT );",
        "const auto until = std::chrono::steady_clock::now() + lookassist::kCurveWaitForFile; for( const QString &path : paths )",
        "ReceiptSettings queued = *receipt; if( !finishCurveForFile( queued, path, until ) ) { problems <<",
        "if( !writeReceiptFile( clip.receiptPath, &queued ) )",
        "m_pBatchManager->addJob( job, frames,"}));
    ASSERT_TRUE(inOrder(body("bool MainWindow::finishCurveForFile(", "void MainWindow::warnOfCurvesNotInFile("), {
        "if( !copy.pendingLookCurve().inputs || export_receipt::isLookAssistDisabledByEnv() ) return true;",
        "DynamicLookAssistSampler::finishForFile( copy, clipPath, [until]() { return std::chrono::steady_clock::now() >= until; } );"}));
    // The inputs name the files as they were before the solve decoded a frame of them (adversary A2 on 4c5c87b9). A write during the
    // solve then makes them another file for whoever samples that curve.
    ASSERT_EQ(1, src.count(QStringLiteral("DynamicLookAssistSampler::sourceId(")));
    ASSERT_TRUE(inOrder(body("SessionThumbnailLookAssistWorker::openPrivateClip( path, mlvappEffectiveWorkerThreadCount() ),",
                             "m_lookAssistApplyTiming.curveDeferred = decision.curveDeferred;"), {
        "const QByteArray openedAs = visual_capture_source_difference::SourceWriteGuard::openStamp( video->file, video->filenum );",
        "ReceiptApplier::applyToMlv( &grade, video.get(), processing.get(), &policy,",
        "solved = ReceiptApplier::applyHeadlessLookAssist(",
        "curveSource = DynamicLookAssistSampler::sourceId( video.get(), openedAs );"}));
}

TEST(LookAssistDynamic, R7SafetyFallbackToggleResetKeyframesAndBatchNoLookAssistParity)
{
    // 1. Dynamic toggle after safety fallback (or MLVAPP_NO_LOOK_ASSIST=1) must NOT sample or erase fallback state.
    ASSERT_FALSE(export_receipt::shouldStartDynamicLookAssistOnToggle(true, true, true, false));
    ASSERT_FALSE(export_receipt::shouldStartDynamicLookAssistOnToggle(true, true, false, true));
    ASSERT_TRUE(export_receipt::shouldStartDynamicLookAssistOnToggle(true, true, false, false));
    ASSERT_FALSE(export_receipt::shouldStartDynamicLookAssistOnToggle(true, false, false, false));
    ASSERT_FALSE(export_receipt::shouldStartDynamicLookAssistOnToggle(false, true, false, false));

    // 2. setReceipt() only persists an active curve owned by the target receipt;
    //    reset/replace with an empty curve clears stored keyframes.
    const QString savedCurve = QStringLiteral("0:20:5400:0;30:80:6000:4");
    ASSERT_EQ(savedCurve.toStdString(),
              export_receipt::serializedDynamicKeyframesForSetReceipt(true, true, true, savedCurve).toStdString());
    ASSERT_TRUE(export_receipt::serializedDynamicKeyframesForSetReceipt(true, true, false, savedCurve).isEmpty());
    ASSERT_TRUE(export_receipt::serializedDynamicKeyframesForSetReceipt(true, true, true, QString()).isEmpty());
    ASSERT_TRUE(export_receipt::serializedDynamicKeyframesForSetReceipt(false, true, true, savedCurve).isEmpty());
    ASSERT_TRUE(export_receipt::serializedDynamicKeyframesForSetReceipt(true, false, true, savedCurve).isEmpty());

    // 3. Batch export Dynamic gate requires lookAssistApplied (MLVAPP_NO_LOOK_ASSIST=1 parity
    //    between rendered video export and CinemaDNG export).
    ReceiptSettings dynamicReceipt;
    dynamicReceipt.setLookAssistEnabled(true);
    dynamicReceipt.setLookAssistDynamic(true);
    dynamicReceipt.setLookAssistKeyframes(savedCurve);

    LookAssistKeyframeCurve resolvedCurve;
    ASSERT_FALSE(ReceiptApplier::resolveBatchDynamicLookAssistCurve(false, &dynamicReceipt, &resolvedCurve));
    ASSERT_TRUE(resolvedCurve.isEmpty());

    ASSERT_TRUE(ReceiptApplier::resolveBatchDynamicLookAssistCurve(true, &dynamicReceipt, &resolvedCurve));
    ASSERT_TRUE(resolvedCurve.isDynamic());
    ASSERT_EQ(static_cast<size_t>(2), resolvedCurve.keyframes.size());

    // Static / disabled / single-keyframe receipts stay inactive even when lookAssistApplied == true.
    ReceiptSettings singleKfReceipt = dynamicReceipt;
    singleKfReceipt.setLookAssistKeyframes(QStringLiteral("0:20:5400:0"));
    ASSERT_FALSE(ReceiptApplier::resolveBatchDynamicLookAssistCurve(true, &singleKfReceipt, &resolvedCurve));
    ASSERT_TRUE(resolvedCurve.isEmpty());

    ReceiptSettings disabledReceipt = dynamicReceipt;
    disabledReceipt.setLookAssistEnabled(false);
    ASSERT_FALSE(ReceiptApplier::resolveBatchDynamicLookAssistCurve(true, &disabledReceipt, &resolvedCurve));

    // Source wiring pins in MainWindow.cpp & BatchRunner.cpp.
    const QString mainWindowPath = repo_file_path(QStringLiteral("platform/qt/MainWindow.cpp"));
    QFile mwFile(mainWindowPath);
    ASSERT_TRUE(mwFile.open(QIODevice::ReadOnly | QIODevice::Text));
    const QString mwSource = QString::fromUtf8(mwFile.readAll());

    const int togglePos = mwSource.indexOf(QStringLiteral("void MainWindow::on_checkBoxLookAssistDynamic_clicked("));
    ASSERT_TRUE(togglePos >= 0);
    const int toggleEnd = mwSource.indexOf(QStringLiteral("void MainWindow::on_checkBoxLutEnable_clicked("), togglePos);
    ASSERT_TRUE(toggleEnd > togglePos);
    const QString toggleBody = mwSource.mid(togglePos, toggleEnd - togglePos);
    ASSERT_FALSE(toggleBody.contains(QStringLiteral("m_lookAssistSafetyFallbackReceipts.remove(")));
    ASSERT_TRUE(toggleBody.contains(QStringLiteral("export_receipt::shouldStartDynamicLookAssistOnToggle(")));
    ASSERT_TRUE(toggleBody.contains(QStringLiteral("m_lookAssistSafetyFallbackReceipts.contains( ACTIVE_RECEIPT )")));

    const int resetPos = mwSource.indexOf(QStringLiteral("void MainWindow::on_actionResetReceipt_triggered()"));
    ASSERT_TRUE(resetPos >= 0);
    const int resetEnd = mwSource.indexOf(QStringLiteral("void MainWindow::on_actionCopyRecept_triggered()"), resetPos);
    ASSERT_TRUE(resetEnd > resetPos);
    const QString resetBody = mwSource.mid(resetPos, resetEnd - resetPos);
    const int clearKfPos = resetBody.indexOf(QStringLiteral("resetDynamicLookAssistStateForReceipt( ACTIVE_RECEIPT );"));
    const int setReceiptPos = resetBody.indexOf(QStringLiteral("setReceipt( ACTIVE_RECEIPT );"));
    ASSERT_TRUE(clearKfPos >= 0 && setReceiptPos > clearKfPos);
    const QString mwHeaderPath = repo_file_path(QStringLiteral("platform/qt/MainWindow.h"));
    QFile mwHeaderFile(mwHeaderPath);
    ASSERT_TRUE(mwHeaderFile.open(QIODevice::ReadOnly | QIODevice::Text));
    const QString mwHeaderSource = QString::fromUtf8(mwHeaderFile.readAll());
    const int helperPos = mwHeaderSource.indexOf(QStringLiteral("void resetDynamicLookAssistStateForReceipt("));
    ASSERT_TRUE(helperPos >= 0);
    const int helperEnd = mwHeaderSource.indexOf(QStringLiteral("\n    }"), helperPos);
    ASSERT_TRUE(helperEnd > helperPos);
    const QString helperBody = mwHeaderSource.mid(helperPos, helperEnd - helperPos);
    ASSERT_TRUE(helperBody.contains(QStringLiteral("receipt->setLookAssistKeyframes( QString() );")));
    ASSERT_TRUE(helperBody.contains(QStringLiteral("m_activeDynamicLookCurve.keyframes.clear();")));
    ASSERT_TRUE(helperBody.contains(QStringLiteral("m_lookAssistSafetyFallbackReceipts.remove( receipt );")));
    ASSERT_TRUE(mwSource.contains(QStringLiteral("export_receipt::serializedDynamicKeyframesForSetReceipt(")));

    const QString batchPath = repo_file_path(QStringLiteral("src/batch/BatchRunner.cpp"));
    QFile batchFile(batchPath);
    ASSERT_TRUE(batchFile.open(QIODevice::ReadOnly | QIODevice::Text));
    const QString batchSource = QString::fromUtf8(batchFile.readAll());
    ASSERT_TRUE(batchSource.contains(QStringLiteral(
        "ReceiptApplier::resolveBatchDynamicLookAssistCurve(\n"
        "            lookAssistApplied, receipt, &renderedDynamicCurve )"))
        || batchSource.contains(QStringLiteral(
        "ReceiptApplier::resolveBatchDynamicLookAssistCurve(\r\n"
        "            lookAssistApplied, receipt, &renderedDynamicCurve )")));
    ASSERT_TRUE(batchSource.contains(QStringLiteral(
        "ReceiptApplier::resolveBatchDynamicLookAssistCurve(\n"
        "            lookAssistApplied, receipt, &cdngDynamicCurve )"))
        || batchSource.contains(QStringLiteral(
        "ReceiptApplier::resolveBatchDynamicLookAssistCurve(\r\n"
        "            lookAssistApplied, receipt, &cdngDynamicCurve )")));

    // r8 #1: MLVAPP_NO_LOOK_ASSIST=1 suppresses GUI Dynamic toggle, background sampling, preview, and GUI exports.
    ASSERT_TRUE(toggleBody.contains(QStringLiteral("export_receipt::isLookAssistDisabledByEnv()")));
    ASSERT_TRUE(mwSource.contains(QStringLiteral("!export_receipt::isLookAssistDisabledByEnv()")));
    const int samplerStartPos = mwSource.indexOf(QStringLiteral("void MainWindow::startDynamicLookAssistSamplingForReceipt("));
    ASSERT_TRUE(samplerStartPos >= 0);
    const QString samplerStartHead = mwSource.mid(samplerStartPos, 400);
    ASSERT_TRUE(samplerStartHead.contains(QStringLiteral("if( export_receipt::isLookAssistDisabledByEnv() )")));

    // r8 #2: flavor switch (via on_checkBoxLookAssistEnable_clicked(true)) unconditionally clears previous flavor's
    // active and serialized dynamic keyframes so the new flavor never reloads the previous flavor's curve.
    const int enablePos = mwSource.indexOf(QStringLiteral("void MainWindow::on_checkBoxLookAssistEnable_clicked("));
    ASSERT_TRUE(enablePos >= 0);
    const QString enableHead = mwSource.mid(enablePos, 5000);
    const int clearCurvePos = enableHead.indexOf(QStringLiteral("m_activeDynamicLookCurve.keyframes.clear();"));
    const int clearReceiptKfPos = enableHead.indexOf(QStringLiteral("ACTIVE_RECEIPT->setLookAssistKeyframes( QString() );"));
    const int ifCheckedPos = enableHead.indexOf(QStringLiteral("if( checked )"));
    ASSERT_TRUE(clearCurvePos >= 0 && clearReceiptKfPos >= 0 && ifCheckedPos > clearReceiptKfPos && ifCheckedPos > clearCurvePos);

    // r12/r13 #4: exercise applyDynamicLookaheadPreviewConfig directly for both GPU and CPU preview modes,
    // verifying an active current frame followed by an inactive lookahead frame restores baseCfg on both fields.
    struct FakePreviewConfig { int expTag = 0; };
    const FakePreviewConfig baseCfg{ 10 };
    const FakePreviewConfig currentOverriddenCfg{ 250 };
    const FakePreviewConfig futureDynCfg{ 180 };

    // GPU preview mode: current active -> future inactive restores BOTH gpuPreviewProcessingConfig and gpuPresentationOptions.previewProcessing.
    FakePreviewConfig gpuCfg = currentOverriddenCfg;
    FakePreviewConfig gpuPresCfg = currentOverriddenCfg;
    int dynBuilds = 0;
    int baseBuilds = 0;
    export_receipt::applyDynamicLookaheadPreviewConfig(
        true, false, true, false, &gpuCfg, &gpuPresCfg,
        [&]() { ++dynBuilds; return futureDynCfg; },
        [&]() { ++baseBuilds; return baseCfg; });
    ASSERT_EQ(0, dynBuilds);
    ASSERT_EQ(1, baseBuilds);
    ASSERT_EQ(baseCfg.expTag, gpuCfg.expTag);
    ASSERT_EQ(baseCfg.expTag, gpuPresCfg.expTag);

    // CPU preview mode: current active -> future inactive restores gpuPreviewProcessingConfig (leaving gpuPresCfg untouched).
    FakePreviewConfig cpuCfg = currentOverriddenCfg;
    FakePreviewConfig cpuPresCfg = currentOverriddenCfg;
    export_receipt::applyDynamicLookaheadPreviewConfig(
        false, true, true, false, &cpuCfg, &cpuPresCfg,
        [&]() { ++dynBuilds; return futureDynCfg; },
        [&]() { ++baseBuilds; return baseCfg; });
    ASSERT_EQ(0, dynBuilds);
    ASSERT_EQ(2, baseBuilds);
    ASSERT_EQ(baseCfg.expTag, cpuCfg.expTag);
    ASSERT_EQ(currentOverriddenCfg.expTag, cpuPresCfg.expTag);

    // GPU preview mode: future active updates BOTH fields to futureDynCfg.
    export_receipt::applyDynamicLookaheadPreviewConfig(
        true, false, true, true, &gpuCfg, &gpuPresCfg,
        [&]() { ++dynBuilds; return futureDynCfg; },
        [&]() { ++baseBuilds; return baseCfg; });
    ASSERT_EQ(1, dynBuilds);
    ASSERT_EQ(2, baseBuilds);
    ASSERT_EQ(futureDynCfg.expTag, gpuCfg.expTag);
    ASSERT_EQ(futureDynCfg.expTag, gpuPresCfg.expTag);

    // Both inactive: neither builder runs.
    export_receipt::applyDynamicLookaheadPreviewConfig(
        true, false, false, false, &gpuCfg, &gpuPresCfg,
        [&]() { ++dynBuilds; return futureDynCfg; },
        [&]() { ++baseBuilds; return baseCfg; });
    ASSERT_EQ(1, dynBuilds);
    ASSERT_EQ(2, baseBuilds);

    ASSERT_TRUE(mwSource.contains(QStringLiteral("export_receipt::applyDynamicLookaheadPreviewConfig(")));
}

TEST(LookAssistDynamic, WarmGradeSurvivesPatchFallbackAtMidtoneBoundary)
{
    const LookAssistKeyframe anchor{0, 0, 5600, 3};
    const LookAssistWhiteBalanceBounds bounds{2000, 10000, -100, 100};
    LookAssistStats reference;
    reference.neutralMidtoneSamples = reference.balanceSamples = 30000;
    reference.balanceR = 128.5;
    reference.balanceG = 123.3;
    reference.balanceB = 116.3;
    for (int anchorMedian : {122, 60})
    {
        reference.median = anchorMedian;
        for (int sampleMedian : {63, 64})
        {
            auto sample = reference;
            sample.median = sampleMedian;
            const bool broad = lookAssistPreferDynamicNeutralBalance(reference, 64000)
                            && lookAssistPreferDynamicNeutralBalance(sample, 64000);
            ASSERT_EQ(anchorMedian >= 64 && sampleMedian >= 64, broad);
            int temp = 0, tint = 0;
            lookAssistResolveDynamicSampleWhiteBalance(sample, {}, false, 0, 0, anchor, bounds,
                                                       &temp, &tint, reference);
            ASSERT_EQ(anchor.temperature, temp);
            ASSERT_EQ(anchor.tint, tint);

            // A missing reference must not turn the grade into an absolute cast.
            lookAssistResolveDynamicSampleWhiteBalance(sample, {}, false, 0, 0, anchor, bounds,
                                                       &temp, &tint, {});
            ASSERT_EQ(anchor.temperature, temp);
            ASSERT_EQ(anchor.tint, tint);
        }
    }
}

TEST(LookAssistDynamic, ConstantWarmGradeKeepsAnchorButActualLightingChangeMoves)
{
    const LookAssistKeyframe anchor{0, 0, 5600, 3};
    const LookAssistWhiteBalanceBounds bounds{2000, 10000, -100, 100};
    LookAssistStats reference;
    reference.median = 122;
    reference.neutralMidtoneSamples = reference.balanceSamples = 30000;
    reference.balanceR = 128.5;
    reference.balanceG = 123.3;
    reference.balanceB = 116.3;
    ASSERT_TRUE(lookAssistPreferDynamicNeutralBalance(reference, 64000));
    for (bool changeLight : {false, true})
    {
        std::vector<LookAssistDynamicSample> samples;
        for (int i = 0; i < 11; ++i)
        {
            LookAssistStats stats = reference;
            if (changeLight && i >= 4)
            {
                stats.balanceR = 116;
                stats.balanceB = 128;
                stats.balanceG = 132;
            }
            ASSERT_TRUE(lookAssistPreferDynamicNeutralBalance(stats, 64000));
            LookAssistDynamicSample sample;
            sample.frameIndex = i * 30;
            sample.exposure = anchor.exposure;
            sample.temperature = anchor.temperature;
            sample.tint = anchor.tint;
            sample.valid = true;
            if (i != 0)
                lookAssistResolveDynamicSampleWhiteBalance(stats, {}, false, 0, 0, anchor, bounds,
                                                          &sample.temperature, &sample.tint, reference);
            samples.push_back(sample);
        }
        const auto curve = buildLookAssistKeyframeCurve(samples, anchor, bounds);
        ASSERT_FALSE(curve.isEmpty());
        if (!changeLight)
        {
            ASSERT_EQ(anchor.temperature, curve.keyframes.front().temperature);
            ASSERT_EQ(anchor.tint, curve.keyframes.front().tint);
            ASSERT_FALSE(curve.isDynamic());
        }
        else
        {
            ASSERT_TRUE(curve.isDynamic());
            ASSERT_TRUE(curve.keyframes.back().temperature > anchor.temperature);
            ASSERT_TRUE(curve.keyframes.back().tint > anchor.tint);
        }
    }
}

TEST(LookAssistDynamic, BroadMidtoneNeutralsResistChangingPatchColors)
{
    const LookAssistKeyframe anchor{0, 380, 6330, -12};
    const LookAssistWhiteBalanceBounds bounds{4800, 10000, -22, 10};
    LookAssistAutoWhiteBalancePatch patch;
    patch.valid = true;
    patch.luma = 165;
    patch.chroma = 9;
    std::vector<LookAssistDynamicSample> samples;
    for (int i = 0; i < 12; ++i)
    {
        // The same lighting, with changing foreground patches in the frame.
        LookAssistStats stats;
        stats.median = 119;
        stats.neutralMidtoneSamples = stats.balanceSamples = 30000;
        stats.balanceR = 113;
        stats.balanceG = 129;
        stats.balanceB = 123;
        const bool broad = lookAssistPreferDynamicNeutralBalance(stats, 64000);
        ASSERT_TRUE(broad);
        LookAssistDynamicSample s;
        s.frameIndex = i * 30;
        s.valid = true;
        s.exposure = anchor.exposure;
        auto reference = stats;
        reference.balanceR = reference.balanceG = reference.balanceB = 120;
        lookAssistResolveDynamicSampleWhiteBalance(stats, patch, !broad,
            i % 2 ? 7550 : 8400, 24, anchor, bounds, &s.temperature, &s.tint, reference);
        ASSERT_TRUE(s.temperature >= anchor.temperature && s.temperature < 7100);
        ASSERT_TRUE(s.tint > anchor.tint && s.tint <= bounds.maxTint);
        samples.push_back(s);
    }
    const auto curve = buildLookAssistKeyframeCurve(samples, anchor, bounds);
    ASSERT_FALSE(curve.isEmpty());
    for (const auto &key : curve.keyframes)
    {
        ASSERT_EQ(anchor.exposure, key.exposure);
        ASSERT_TRUE(key.temperature >= anchor.temperature && key.temperature < 7100);
    }
}

TEST(LookAssistDynamic, LowConfidenceAndStrongCastsKeepThePatchSolve)
{
    LookAssistStats stats;
    stats.neutralMidtoneSamples = stats.balanceSamples = 250;
    stats.median = 128;
    stats.balanceR = stats.balanceG = stats.balanceB = 128;
    ASSERT_TRUE(lookAssistPreferDynamicNeutralBalance(stats, 1000));
    ASSERT_FALSE(lookAssistPreferDynamicNeutralBalance(stats, 1001));
    ASSERT_FALSE(lookAssistPreferDynamicNeutralBalance(stats, 0));
    stats.median = 12;
    ASSERT_FALSE(lookAssistPreferDynamicNeutralBalance(stats, 1000));
    stats.median = 128;
    stats.balanceG = 146;
    ASSERT_FALSE(lookAssistPreferDynamicNeutralBalance(stats, 1000));
    stats.balanceG = 128;
    for (const int direction : {-1, 1})
    {
        stats.balanceB = 128 + direction * 22;
        ASSERT_FALSE(lookAssistPreferDynamicNeutralBalance(stats, 1000));
        LookAssistAutoWhiteBalancePatch patch;
        patch.valid = true;
        patch.luma = 160;
        patch.chroma = 3;
        int temperature = 0, tint = 0;
        lookAssistResolveDynamicSampleWhiteBalance(stats, patch, true, 6000 + direction * 1400,
            4, LookAssistKeyframe{0, 200, 6000, 0}, LookAssistWhiteBalanceBounds{}, &temperature, &tint, {});
        ASSERT_EQ(6000 + direction * 1400, temperature);
    }
}

TEST(LookAssistDynamic, RejectedPatchSolveFallsBackToNeutralBalanceWhiteBalance)
{
    LookAssistStats stats;
    stats.neutralMidtoneSamples = stats.balanceSamples = 250;
    stats.balanceR = 148.0;
    stats.balanceG = 132.0;
    stats.balanceB = 112.0; // warm cast: B - R = -36

    LookAssistAutoWhiteBalancePatch patch;
    patch.valid = true;
    patch.luma = 180.0;
    patch.chroma = 1.0;

    LookAssistKeyframe anchor;
    anchor.frameIndex = 0;
    anchor.exposure = 0;
    anchor.temperature = 6000;
    anchor.tint = 0;

    LookAssistWhiteBalanceBounds bounds;
    bounds.minTemperature = 2500;
    bounds.maxTemperature = 10000;
    bounds.minTint = -50;
    bounds.maxTint = 50;

    auto reference = stats;
    reference.balanceR = reference.balanceG = reference.balanceB = 128;
    int rejectedTemp = 0;
    int rejectedTint = 0;
    lookAssistResolveDynamicSampleWhiteBalance(
        stats, patch, /*hasPatchSolve=*/false,
        anchor.temperature, anchor.tint,
        anchor, bounds, &rejectedTemp, &rejectedTint, reference );
    ASSERT_TRUE( rejectedTemp < anchor.temperature - 500 );

    int acceptedTemp = 0;
    int acceptedTint = 0;
    lookAssistResolveDynamicSampleWhiteBalance(
        stats, patch, /*hasPatchSolve=*/true,
        anchor.temperature, anchor.tint,
        anchor, bounds, &acceptedTemp, &acceptedTint, reference );
    ASSERT_EQ( anchor.temperature, acceptedTemp );
    ASSERT_EQ( anchor.tint, acceptedTint );

    const QString applierPath = repo_file_path(QStringLiteral("src/batch/ReceiptApplier.cpp"));
    QFile applierFile(applierPath);
    ASSERT_TRUE(applierFile.open(QIODevice::ReadOnly | QIODevice::Text));
    const QString applierSrc = QString::fromUtf8(applierFile.readAll());
    const int assignPos = applierSrc.indexOf(QStringLiteral("hasPatchSolve = ( findMlvWhiteBalanceIsolated("));
    ASSERT_TRUE(assignPos >= 0);
    const int semiPos = applierSrc.indexOf(QLatin1Char(';'), assignPos);
    ASSERT_TRUE(semiPos > assignPos);
    ASSERT_TRUE(applierSrc.mid(assignPos, semiPos - assignPos + 1).contains(QStringLiteral("!= 0 );")));
}
