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
    ASSERT_TRUE(landing.contains(QStringLiteral("if( launchGrade.isEmpty() || launchGrade != dynamicSamplingGrade()")));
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
             "if( launchGrade.isEmpty() ) { noteDynamicLookSampleRefused(); return; }",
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
             "if( launchGrade.isEmpty() || launchGrade != dynamicSamplingGrade() "
             "|| !look_assist_lifecycle::curveFitsSource( result.curve, totalFrames ) )",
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
    const int check = src.indexOf(QStringLiteral("launchGrade != dynamicSamplingGrade()"), worker);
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
    ASSERT_EQ(1, src.count(QStringLiteral(".arg( bool01( result.allSamplesMeasured ) )")));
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
    // remains publishable as an editable estimate without certifying Play; singleton fallback drops.
    {
        QFile samplerFile(repo_file_path(QStringLiteral("platform/qt/DynamicLookAssistSampler.h")));
        ASSERT_TRUE(samplerFile.open(QIODevice::ReadOnly | QIODevice::Text));
        const QString samplerSrc = QString::fromUtf8(samplerFile.readAll());
        ASSERT_TRUE(samplerSrc.contains(QStringLiteral("return ok && !curve.isEmpty() && ( allSamplesMeasured || curve.isDynamic() );")));
        ASSERT_TRUE(samplerSrc.contains(QStringLiteral("else if( shouldPublishSampledCurve( ok, result.allSamplesMeasured, curve ) )")));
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

namespace {

// Names only: nothing is opened here.
const QString kDarkFrame = QStringLiteral("dark frame");
const QString kOtherDarkFrame = QStringLiteral("other dark frame");
const QString kDigestA = QString(64, QLatin1Char('a'));
const QString kDigestB = QString(64, QLatin1Char('b'));
const QString kDynamicKeys = QStringLiteral("0:20:5400:0;30:80:6000:4");

// A reopened clip whose grade was refused: the baseline is on the sliders, the saved keys are active, and the receipt names dark frame A.
ReceiptSettings refusedReceipt()
{
    ReceiptSettings receipt;
    receipt.setRawFixesEnabled(true);
    receipt.setLookAssistEnabled(true);
    receipt.setLookAssistDynamic(true);
    receipt.setLookAssistKeyframes(kDynamicKeys);
    receipt.setLookAssistGradeLanded(false);
    receipt.setDarkFrameEnabled(1);
    receipt.setDarkFrameFileName(kDarkFrame);
    receipt.setDarkFrameDigest(kDigestA);
    return receipt;
}

// A model of setReceipt() with Look Assist and Dynamic on: the keys it leaves in the active receipt with this dark frame on screen.
QString keysAfterSave(ReceiptSettings receipt, const QString &loadedDigest, int mode = 1, const QString &name = kDarkFrame, bool rawFixes = true)
{
    const bool savedUse = look_assist_lifecycle::usesExternalDarkFrame(receipt);
    const QString savedName = receipt.darkFrameFileName();
    const QString savedDigest = receipt.darkFrameDigest();
    receipt.setRawFixesEnabled(rawFixes);
    receipt.setDarkFrameDigest(loadedDigest);
    receipt.setDarkFrameFileName(name);
    receipt.setDarkFrameEnabled(mode);
    const bool active = !look_assist_lifecycle::curveOfAnotherDarkFrame(receipt, savedUse, savedName, savedDigest);
    return export_receipt::serializedDynamicKeyframesForSetReceipt(
        true, true, active, active ? receipt.lookAssistKeyframes() : QString());
}

// A model of replaceReceipt() with Dark Frame Subtraction checked. The Enable box of RAW Correction, when checked too, takes the keys away.
ReceiptSettings afterPaste(ReceiptSettings target, ReceiptSettings source, bool rawEnable = false)
{
    const QString before = target.darkFrameDigest();
    target.setDarkFrameDigest(look_assist_lifecycle::darkFrameDigestAfterPaste(target, source, !rawEnable));
    look_assist_lifecycle::noteDarkFrameDigestBesideKeys(target, before);
    target.setDarkFrameFileName(source.darkFrameFileName());
    target.setDarkFrameEnabled(source.darkFrameEnabled());
    if (rawEnable) target.setLookAssistKeyframes(QString());
    return target;
}

QString windowSource()
{
    QFile file(repo_file_path(QStringLiteral("platform/qt/MainWindow.cpp")));
    ASSERT_TRUE(file.open(QIODevice::ReadOnly | QIODevice::Text));
    return QString::fromUtf8(file.readAll()).simplified();
}

} // namespace

// Two whole digests, another picture under the same name, and no grade has landed: the saved keys count as those of the dark frame before.
TEST(LookAssistDynamic, SavedKeysOfAnotherDarkFrameGoWhileNoGradeHasLanded)
{
    ASSERT_TRUE(keysAfterSave(refusedReceipt(), kDigestB).isEmpty());
}

TEST(LookAssistDynamic, SavedKeysStayWhenNothingSaysThatTheirDarkFrameIsGone)
{
    const std::string kept = kDynamicKeys.toStdString();
    ASSERT_EQ(kept, keysAfterSave(refusedReceipt(), kDigestA).toStdString());

    // Once a grade has landed, this decision does not judge the keys.
    ReceiptSettings landed = refusedReceipt();
    landed.setLookAssistGradeLanded(true);
    ASSERT_EQ(kept, keysAfterSave(landed, kDigestB).toStdString());

    // Another file name is taken as the user's own choice.
    ASSERT_EQ(kept, keysAfterSave(refusedReceipt(), kDigestB, 1, kOtherDarkFrame).toStdString());

    // A receipt from before the digest was saved.
    ReceiptSettings unnamed = refusedReceipt();
    unnamed.setDarkFrameDigest(QString());
    ASSERT_EQ(kept, keysAfterSave(unnamed, kDigestB).toStdString());

    // Nothing known of the dark frame on screen, as with raw fixes off.
    ASSERT_EQ(kept, keysAfterSave(refusedReceipt(), QString()).toStdString());

    // No external dark frame in use: none, or the one inside the clip.
    ASSERT_EQ(kept, keysAfterSave(refusedReceipt(), kDigestB, 0).toStdString());
    ASSERT_EQ(kept, keysAfterSave(refusedReceipt(), kDigestB, 2).toStdString());
}

// White space in the saved digest and capital letters are no other picture. A capture that can read the loaded dark frame writes its digest
// in the usual form. One that finds the lock taken keeps the saved text under the same file name.
TEST(LookAssistDynamic, SavedKeysStayWhenTheSameDigestIsWrittenInAnotherWay)
{
    const std::string kept = kDynamicKeys.toStdString();
    ReceiptSettings written = refusedReceipt();
    written.setDarkFrameDigest(QStringLiteral(" %1 ").arg(kDigestA));
    ASSERT_EQ(kept, keysAfterSave(written, kDigestA).toStdString());
    ASSERT_EQ(kept, keysAfterSave(written, written.darkFrameDigest()).toStdString());   // a render had the lock
    ASSERT_TRUE(keysAfterSave(written, kDigestB).isEmpty());
    written.setDarkFrameDigest(kDigestA.toUpper());
    ASSERT_EQ(kept, keysAfterSave(written, kDigestA).toStdString());
    written.setDarkFrameDigest(QStringLiteral("  "));
    ASSERT_EQ(kept, keysAfterSave(written, kDigestB).toStdString());
    written.setDarkFrameDigest(kDigestA.left(32) + QLatin1Char('\n') + kDigestA.mid(32));
    ASSERT_EQ(kept, keysAfterSave(written, kDigestA).toStdString());
    ASSERT_TRUE(keysAfterSave(written, kDigestB).isEmpty());
}

// A digest that is damaged names no picture, so it decides nothing: not against the same picture and not against another one.
TEST(LookAssistDynamic, SavedKeysStayWhenADigestIsDamaged)
{
    const std::string kept = kDynamicKeys.toStdString();
    const QStringList damaged = {
        kDigestA.left(40),
        kDigestA.left(63),
        kDigestA + QLatin1Char('a'),
        kDigestA.left(63) + QLatin1Char('g'),
    };
    for (const QString &digest : damaged)
    {
        ReceiptSettings receipt = refusedReceipt();
        receipt.setDarkFrameDigest(digest);
        ASSERT_EQ(kept, keysAfterSave(receipt, kDigestA).toStdString());
        ASSERT_EQ(kept, keysAfterSave(receipt, kDigestB).toStdString());
        ASSERT_EQ(kept, keysAfterSave(refusedReceipt(), digest).toStdString());
    }
}

// The digest is left over in a receipt that did not use the external dark frame. With a mode that the app does not know (3 here) the clip can
// still open with it on screen, because the file name selects that button. The app writes no digest beside any mode but 1.
TEST(LookAssistDynamic, SavedKeysStayWhenTheReceiptDidNotUseItsExternalDarkFrame)
{
    for (int mode : {-1, 0, 2, 3})
    {
        ReceiptSettings receipt = refusedReceipt();
        receipt.setDarkFrameEnabled(mode);
        ASSERT_EQ(kDynamicKeys.toStdString(), keysAfterSave(receipt, kDigestB).toStdString());
    }
}

// With raw fixes off the clip uses no dark frame, whatever the receipt names. Pasting only the dark frame onto such a clip leaves it a digest
// that its keys were not measured with.
TEST(LookAssistDynamic, SavedKeysStayWhenRawFixesWereOffBeforeTheSave)
{
    ReceiptSettings receipt = refusedReceipt();
    receipt.setRawFixesEnabled(false);
    ASSERT_EQ(kDynamicKeys.toStdString(), keysAfterSave(receipt, kDigestB).toStdString());
}

// A capture with raw fixes off clears the digest. The decision does not rely on that.
TEST(LookAssistDynamic, SavedKeysStayWhenRawFixesAreOffAfterTheSave)
{
    ASSERT_EQ(kDynamicKeys.toStdString(), keysAfterSave(refusedReceipt(), kDigestB, 1, kDarkFrame, false).toStdString());
}

// Every place of one digest, with the changes named below. What each change means is known from how it was made.
TEST(LookAssistDynamic, OnlyAWholeDigestOfAnotherPictureDropsTheSavedKeys)
{
    const std::string kept = kDynamicKeys.toStdString();
    const QString digest = QStringLiteral("0123456789abcdef0f1e2d3c4b5a69788796a5b4c3d2e1f000112233445566ff");
    ASSERT_EQ(64, digest.size());
    const auto check = [&](const QString &text, bool drops) {
        ReceiptSettings saved = refusedReceipt();
        saved.setDarkFrameDigest(text);
        ASSERT_EQ(drops ? std::string() : kept, keysAfterSave(saved, digest).toStdString());
        saved.setDarkFrameDigest(digest);
        ASSERT_EQ(drops ? std::string() : kept, keysAfterSave(saved, text).toStdString());
    };
    check(digest, false);
    check(digest.toUpper(), false);
    for (int length = 0; length < 64; ++length)
        check(digest.left(length), false);
    for (int at = 0; at < 64; ++at)
    {
        const QString before = digest.left(at);
        const QString after = digest.mid(at + 1);
        check(before + after, false);                                      // a digit is lost
        check(before + QLatin1Char('7') + digest.mid(at), false);          // a digit too many
        for (const QChar blank : {QChar(' '), QChar('\t'), QChar('\r'), QChar('\n')})
            check(before + blank + digest.mid(at), false);                 // the same picture
        for (const QChar strange : {QChar('g'), QChar('-'), QChar(0xe9), QChar(0xff11)})
            check(before + strange + after, false);                        // no hexadecimal digit
        const QChar other = digest.at(at) == QLatin1Char('7') ? QLatin1Char('8') : QLatin1Char('7');
        check(before + other + after, true);                               // whole, and another picture
        check(before + QLatin1Char('\n') + other + after, true);
        check(before.toUpper() + other + after.toUpper(), true);
    }
}

// The keys were measured with B, and another receipt with A under the same file name is pasted, the dark frame only. The digest beside the
// keys still names B. With B on screen the save keeps them, and with A on screen it drops them.
TEST(LookAssistDynamic, APastedDarkFrameLeavesTheDigestOfTheKeysThatStay)
{
    ReceiptSettings target = refusedReceipt();
    target.setDarkFrameDigest(kDigestB);
    for (const QString &pasted : {kDigestA, QString(), kDigestA.left(63)})
    {
        ReceiptSettings source = refusedReceipt();
        source.setDarkFrameDigest(pasted);
        ReceiptSettings receipt = afterPaste(target, source);
        ASSERT_EQ(kDigestB.toStdString(), receipt.darkFrameDigest().toStdString());
        ASSERT_EQ(kDynamicKeys.toStdString(), keysAfterSave(receipt, kDigestB).toStdString());
        ASSERT_TRUE(keysAfterSave(receipt, kDigestA).isEmpty());
    }

    // The external dark frame is pasted away, and a later paste brings it back with A. The digest still names the picture of the keys.
    ReceiptSettings unused = refusedReceipt();
    unused.setDarkFrameEnabled(0);
    unused.setDarkFrameDigest(QString());
    ReceiptSettings receipt = afterPaste(target, unused);
    ASSERT_EQ(0, receipt.darkFrameEnabled());
    ASSERT_EQ(kDigestB.toStdString(), receipt.darkFrameDigest().toStdString());
    receipt = afterPaste(receipt, refusedReceipt());
    ASSERT_EQ(1, receipt.darkFrameEnabled());
    ASSERT_EQ(kDynamicKeys.toStdString(), keysAfterSave(receipt, kDigestB).toStdString());
    ASSERT_TRUE(keysAfterSave(receipt, kDigestA).isEmpty());
}

// Every other paste brings the digest of its source, as it always did.
TEST(LookAssistDynamic, EveryOtherPastedDarkFrameBringsItsOwnDigest)
{
    ReceiptSettings target = refusedReceipt();
    target.setDarkFrameDigest(kDigestB);
    ReceiptSettings source = refusedReceipt();
    const auto digestAfter = [&source](const ReceiptSettings &receipt, bool rawEnable = false) {
        return afterPaste(receipt, source, rawEnable).darkFrameDigest().toStdString();
    };
    const std::string pasted = kDigestA.toStdString();

    ReceiptSettings otherFile = target;
    otherFile.setDarkFrameFileName(kOtherDarkFrame);
    ASSERT_EQ(pasted, digestAfter(otherFile));

    ReceiptSettings noKeys = target;
    noKeys.setLookAssistKeyframes(QString());
    ASSERT_EQ(pasted, digestAfter(noKeys));
    ASSERT_EQ(pasted, digestAfter(target, true));   // the Enable box too, so no key stays

    // The target names no picture that its keys were measured with.
    for (const QString &digest : {QString(), QStringLiteral("  "), kDigestB.left(63)})
    {
        ReceiptSettings unnamed = target;
        unnamed.setDarkFrameDigest(digest);
        ASSERT_EQ(pasted, digestAfter(unnamed));
    }
    ReceiptSettings fixesOff = target;
    fixesOff.setRawFixesEnabled(false);
    ASSERT_EQ(pasted, digestAfter(fixesOff));
}

// Another file with A is pasted beside the keys of B. The digest no longer names the picture of the keys, so the next paste brings its own.
TEST(LookAssistDynamic, APastedDarkFrameOfAnotherFileDoesNotHoldItsDigest)
{
    ReceiptSettings target = refusedReceipt();
    target.setDarkFrameDigest(kDigestB);
    ReceiptSettings source = refusedReceipt();
    source.setDarkFrameFileName(kOtherDarkFrame);
    ReceiptSettings receipt = afterPaste(target, source);
    ASSERT_EQ(kDigestA.toStdString(), receipt.darkFrameDigest().toStdString());
    source.setDarkFrameDigest(kDigestB);
    receipt = afterPaste(receipt, source);
    ASSERT_EQ(kDigestB.toStdString(), receipt.darkFrameDigest().toStdString());
}

// The open and batch compare the text of the digest, so the one that stays is written in the usual form.
TEST(LookAssistDynamic, TheDigestThatAPasteLeavesIsWrittenInTheUsualForm)
{
    ReceiptSettings target = refusedReceipt();
    for (const QString &own : {QStringLiteral(" %1 ").arg(kDigestB), kDigestB.toUpper()})
    {
        target.setDarkFrameDigest(own);
        ReceiptSettings source = refusedReceipt();
        for (const QString &pasted : {kDigestB, kDigestA})
        {
            source.setDarkFrameDigest(pasted);
            ASSERT_EQ(kDigestB.toStdString(), afterPaste(target, source).darkFrameDigest().toStdString());
        }
    }
}

// Keys that are not in use, with Look Assist or Dynamic off, hold no digest: an export of the receipt leaves them out.
TEST(LookAssistDynamic, KeysThatAreNotInUseHoldNoDigest)
{
    ReceiptSettings enabledOff = refusedReceipt();
    enabledOff.setDarkFrameDigest(kDigestB);
    ReceiptSettings dynamicOff = enabledOff;
    enabledOff.setLookAssistEnabled(false);
    dynamicOff.setLookAssistDynamic(false);
    ASSERT_EQ(kDigestA.toStdString(), afterPaste(enabledOff, refusedReceipt()).darkFrameDigest().toStdString());
    ASSERT_EQ(kDigestA.toStdString(), afterPaste(dynamicOff, refusedReceipt()).darkFrameDigest().toStdString());
}

// The note is made when the digest changes beside keys, in whatever way, and it goes with the keys. The same digest in another form, and a
// receipt without keys, need none.
TEST(LookAssistDynamic, ADigestThatChangesBesideTheKeysIsNoted)
{
    const auto noted = [](ReceiptSettings receipt, const QString &digest) {
        const QString before = receipt.darkFrameDigest();
        receipt.setDarkFrameDigest(digest);
        look_assist_lifecycle::noteDarkFrameDigestBesideKeys(receipt, before);
        return receipt;
    };
    for (const QString &digest : {kDigestB, QString(), kDigestA.left(63)})
        ASSERT_TRUE(noted(refusedReceipt(), digest).darkFrameOfKeysUnknown());
    ASSERT_FALSE(noted(refusedReceipt(), QStringLiteral(" %1").arg(kDigestA.toUpper())).darkFrameOfKeysUnknown());

    ReceiptSettings receipt = noted(refusedReceipt(), kDigestB);
    ReceiptSettings back = noted(receipt, kDigestB);
    ASSERT_TRUE(back.darkFrameOfKeysUnknown());
    back.setLookAssistKeyframes(kDynamicKeys);   // a store writes the same keys again
    ASSERT_TRUE(back.darkFrameOfKeysUnknown());
    ASSERT_EQ(kDigestA.toStdString(), afterPaste(back, refusedReceipt()).darkFrameDigest().toStdString());
    back.setLookAssistKeyframes(QString());
    ASSERT_FALSE(back.darkFrameOfKeysUnknown());
    ASSERT_FALSE(noted(back, kDigestA).darkFrameOfKeysUnknown());

    receipt.setDarkFrameOfKeysUnknown(false);    // newly measured keys
    ASSERT_EQ(kDigestB.toStdString(), afterPaste(receipt, refusedReceipt()).darkFrameDigest().toStdString());
}

// The digest is asked for while the target still has its own file name and mode. The clipboard always takes the digest of the clip that is
// copied. This row reads the source text of the window and does not run it.
TEST(LookAssistDynamic, ReplaceReceiptAsksForTheDigestBeforeItPastesTheDarkFrame)
{
    const QString window = windowSource();
    ASSERT_EQ(1, window.count(QStringLiteral("receiptTarget->setDarkFrameDigest(")));
    ASSERT_EQ(1, window.count(QStringLiteral("receiptTarget->setDarkFrameFileName(")));
    ASSERT_EQ(1, window.count(QStringLiteral("receiptTarget->setDarkFrameEnabled(")));
    ASSERT_TRUE(window.contains(QStringLiteral(
        "const bool keysStay = receiptTarget != m_pReceiptClipboard && !cdui->checkBoxRawCorrectEnable->isChecked(); "
        "const QString digestBefore = receiptTarget->darkFrameDigest(); "
        "receiptTarget->setDarkFrameDigest( look_assist_lifecycle::darkFrameDigestAfterPaste( *receiptTarget, *receiptSource, keysStay ) ); "
        "look_assist_lifecycle::noteDarkFrameDigestBesideKeys( *receiptTarget, digestBefore ); "
        "receiptTarget->setDarkFrameFileName( receiptSource->darkFrameFileName() ); "
        "receiptTarget->setDarkFrameEnabled( receiptSource->darkFrameEnabled() ); }")));
    ASSERT_TRUE(window.contains(QStringLiteral("darkFrameDigestAfterPaste( *receiptTarget, *receiptSource, keysStay )")));
}

// captureReceiptControls() can write another name and digest over the old ones, and the keys are written from the active curve. This row
// reads the source text of the window and does not run it.
TEST(LookAssistDynamic, SetReceiptAsksForTheSavedDarkFrameBeforeItWritesTheNewOne)
{
    const QString window = windowSource();
    const int from = window.indexOf(QStringLiteral("void MainWindow::setReceipt( ReceiptSettings *receipt )"));
    const int end = window.indexOf(QStringLiteral("void MainWindow::captureReceiptControls( ReceiptSettings *receipt )"), from);
    ASSERT_TRUE(from > 0 && end > from);
    const QString body = window.mid(from, end - from);
    const int detached = body.indexOf(QStringLiteral("if( m_slidersDetachedFromReceipt ) return;"));
    const int use = body.indexOf(QStringLiteral("const bool savedDarkUse = look_assist_lifecycle::usesExternalDarkFrame( *receipt );"));
    const int name = body.indexOf(QStringLiteral("const QString savedDarkName = receipt->darkFrameFileName();"));
    const int digest = body.indexOf(QStringLiteral("const QString savedDarkDigest = receipt->darkFrameDigest();"));
    const int capture = body.indexOf(QStringLiteral("captureReceiptControls( receipt );"));
    ASSERT_TRUE(detached > 0 && use > detached && name > detached && digest > detached);
    ASSERT_TRUE(capture > use && capture > name && capture > digest);
    const int drop = body.indexOf(QStringLiteral(
        "if( receipt == m_activeDynamicLookReceipt "
        "&& look_assist_lifecycle::curveOfAnotherDarkFrame( *receipt, savedDarkUse, savedDarkName, savedDarkDigest ) ) "
        "{ m_activeDynamicLookCurve.keyframes.clear(); m_activeDynamicLookReceipt = nullptr;"));
    const int match = body.indexOf(QStringLiteral("const bool activeCurveMatchesReceipt ="));
    const int keys = body.indexOf(QStringLiteral("export_receipt::serializedDynamicKeyframesForSetReceipt("));
    ASSERT_TRUE(drop > capture && match > drop && keys > match);
    ASSERT_TRUE(body.contains(QStringLiteral("curveOfAnotherDarkFrame( *receipt, savedDarkUse, savedDarkName, savedDarkDigest )")));
    ASSERT_TRUE(body.contains(QStringLiteral(
        "captureReceiptControls( receipt ); look_assist_lifecycle::noteDarkFrameDigestBesideKeys( *receipt, savedDarkDigest );")));
}

/* Dynamic switched off and on again after a refused open can sample with the dark frame on screen. When a render had the lock at every save
 * until then, the receipt still names the one before, and a later save could take the new keys for the old ones. The file name goes in with
 * the digest: a capture that cannot read the digest keeps the saved one only under the same name. The window is checked by its source text. */
TEST(LookAssistDynamic, ADeliveredCurveBringsItsDarkFrameIntoTheReceipt)
{
    const QString window = windowSource();
    const int keys = window.indexOf(QStringLiteral("ACTIVE_RECEIPT->setLookAssistKeyframes( deliveredKeys );"));
    const int done = window.indexOf(QStringLiteral("QStringLiteral(\"look_assist.dynamic.sample_complete\")"), keys);
    ASSERT_TRUE(keys > 0 && done > keys);
    ASSERT_TRUE(window.mid(keys, done - keys).contains(QStringLiteral(
        "if( requireDarkFrame && !keptSavedEdit ) "
        "{ ACTIVE_RECEIPT->setDarkFrameFileName( ui->lineEditDarkFrameFile->text() ); "
        "ACTIVE_RECEIPT->setDarkFrameDigest( QString::fromLatin1( sampledDarkFrame.toHex() ) ); "
        "ACTIVE_RECEIPT->setDarkFrameOfKeysUnknown( false ); }")));
    ASSERT_TRUE(window.contains(QStringLiteral(
        "if( external ) { receipt->setDarkFrameFileName( grade.darkFrameFileName() ); "
        "const QString digestBefore = receipt->darkFrameDigest(); receipt->setDarkFrameDigest( grade.darkFrameDigest() ); "
        "look_assist_lifecycle::noteDarkFrameDigestBesideKeys( *receipt, digestBefore ); }")));

    ReceiptSettings delivered = refusedReceipt();
    delivered.setDarkFrameDigest(kDigestB);
    ASSERT_EQ(kDynamicKeys.toStdString(), keysAfterSave(delivered, kDigestB).toStdString());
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
