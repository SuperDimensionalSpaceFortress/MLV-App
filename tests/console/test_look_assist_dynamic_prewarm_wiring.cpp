// CPU-S1-FS-PLAY-FREEZE-940MS-1 wiring: both prewarm call sites go through the ONE time-sliced cursor
// (dynamic_prewarm::Slicer, unit-tested in test_look_assist_dynamic_prewarm_slice.cpp). MainWindow.cpp needs a full GUI build
// (not linked into console_tests), so this reads the source as text (mirrors test_playback_fps_meter_wiring.cpp).
#include "../common/minitest.h"
#include "../common/repo_paths.h"

#include <QFile>
#include <QRegularExpression>
#include <QString>
#include <QStringList>
#include <QTextStream>

namespace
{

QString readPrewarmWiringFile(const QString & relativePath)
{
    const QString path = repo_file_path(relativePath);
    ASSERT_FALSE(path.isEmpty());
    QFile file(path);
    ASSERT_TRUE(file.open(QIODevice::ReadOnly | QIODevice::Text));
    QTextStream stream(&file);
    return stream.readAll();
}

QString prewarmWiringBody(const QString & source, const QString & signature, const QString & nextSignature)
{
    const int at = source.indexOf(signature);
    if (at < 0) return QString();
    const int next = source.indexOf(nextSignature, at + signature.size());
    if (next <= at) return QString();
    return source.mid(at, next - at);
}

} // namespace

TEST(LookAssistDynamic, PrewarmCallSitesUseTheOneTimeSlicedCursor)
{
    const QString source = readPrewarmWiringFile(QStringLiteral("platform/qt/MainWindow.cpp"));

    // The prewarm body: one Slicer step, budget decided by playbackPolicyActive(), digest recorded only on completion,
    // and no private whole-clip loop left behind.
    const QString prewarm = prewarmWiringBody(source,
        QStringLiteral("void MainWindow::prewarmDynamicGpuConfigCacheForActiveCurve( dynamic_prewarm::Site site )"),
        QStringLiteral("void MainWindow::startDynamicLookAssistSamplingForReceipt("));
    ASSERT_FALSE(prewarm.isEmpty());
    ASSERT_TRUE(prewarm.contains(QStringLiteral("m_dynamicGpuConfigPrewarmSlicer.stepFrom(")));
    ASSERT_TRUE(prewarm.contains(QStringLiteral("m_dynamicGpuConfigCacheEpoch,")));
    // Adversary r2 pass 2: budgeted only while Play is checked (A4: Stop finishes the pass even under a forced playback policy),
    // and the budget clock starts at the top of the prewarm with a stale-base drop counted as the call's work (A2).
    ASSERT_TRUE(prewarm.contains(QStringLiteral("ui->actionPlay->isChecked(),")));
    ASSERT_FALSE(prewarm.contains(QStringLiteral("playbackPolicyActive(),")));
    const int clockStart = prewarm.indexOf(QStringLiteral("prewarmClock.start();"));
    const int firstEarlyReturn = prewarm.indexOf(QStringLiteral("return;"));
    ASSERT_TRUE(clockStart > 0);
    ASSERT_TRUE(firstEarlyReturn > clockStart);
    ASSERT_TRUE(prewarm.contains(QRegularExpression(QStringLiteral(
        "stepFrom\\(\\s*0\\.0,\\s*droppedStaleBase,"))));
    ASSERT_TRUE(prewarm.contains(QStringLiteral("dynamic_prewarm::kSliceBudgetMs,")));
    ASSERT_TRUE(prewarm.contains(QStringLiteral("logDynamicGpuConfigPrewarmPasses( step.endedPasses );")));
    ASSERT_TRUE(prewarm.contains(QRegularExpression(QStringLiteral(
        "if\\( step\\.passComplete \\)\\s*\\{\\s*m_dynamicGpuConfigCachePrewarmedDigest = "))));
    ASSERT_EQ(1, prewarm.count(QStringLiteral("m_dynamicGpuConfigCachePrewarmedDigest = curveAndBaseDigest")));
    ASSERT_FALSE(prewarm.contains(QStringLiteral("for( int f = 0;")));

    // Site 1: the sampler completion lambda starts the pass (one slice while playing) before logging sample_complete.
    const QString sampling = prewarmWiringBody(source,
        QStringLiteral("void MainWindow::startDynamicLookAssistSamplingForReceipt("),
        QStringLiteral("void MainWindow::applyDynamicLookAssistManualOffset("));
    ASSERT_FALSE(sampling.isEmpty());
    const int lambdaCall = sampling.indexOf(
        QStringLiteral("prewarmDynamicGpuConfigCacheForActiveCurve( dynamic_prewarm::Site::SampleComplete );"));
    const int sampleComplete = sampling.indexOf(QStringLiteral("look_assist.dynamic.sample_complete"));
    ASSERT_TRUE(lambdaCall > 0);
    ASSERT_TRUE(sampleComplete > lambdaCall);

    // Site 2: drawFrame continues the pass one slice per draw while the playback policy is active.
    ASSERT_TRUE(source.contains(QRegularExpression(QStringLiteral(
        "if\\( playbackPolicyActive\\(\\) \\)\\s*\\{\\s*prewarmDynamicGpuConfigCacheForActiveCurve\\( dynamic_prewarm::Site::Draw \\);"))));

    // Site 2b (adversary A2, r2): a pass in progress resumes on EVERY draw, whatever the route or play state (classic CPU draws
    // skip the block above; the paused draw requested on Stop finishes the pass in one call).
    ASSERT_TRUE(source.contains(QRegularExpression(QStringLiteral(
        "prewarmDynamicGpuConfigCacheForActiveCurve\\( dynamic_prewarm::Site::Draw \\);\\s*dynamicPrewarmContinuedThisDraw = true;"))));
    ASSERT_TRUE(source.contains(QRegularExpression(QStringLiteral(
        "if\\( !dynamicPrewarmContinuedThisDraw && m_dynamicGpuConfigPrewarmSlicer\\.active\\(\\) \\)\\s*\\{\\s*"
        "prewarmDynamicGpuConfigCacheForActiveCurve\\( dynamic_prewarm::Site::Draw \\);"))));

    // Exactly those call sites; no caller is left on a whole-pass entry point.
    ASSERT_EQ(4, source.count(QStringLiteral("prewarmDynamicGpuConfigCacheForActiveCurve(")));

    // Adversary A4 (r2): every early return of the prewarm ends a pass in progress with its done=0 record.
    ASSERT_EQ(4, prewarm.count(QStringLiteral("abandonDynamicGpuConfigPrewarmPass();")));

    // The telemetry line keeps the card's shape.
    ASSERT_TRUE(source.contains(QStringLiteral(
        "\"site=%1 playing=%2 tuples=%3 built=%4 slices=%5 total_ms=%6 max_slice_ms=%7 done=%8\"")));
    ASSERT_TRUE(source.contains(QStringLiteral("QStringLiteral(\"look_assist.dynamic.prewarm\")")));
}

TEST(LookAssistDynamic, PrewarmEveryDynamicCacheClearBumpsTheEpoch)
{
    // A clear under a sliced pass must restart its cursor: every clear of the cache bumps the epoch the cursor is keyed on.
    const QStringList files = {QStringLiteral("platform/qt/MainWindow.cpp"), QStringLiteral("platform/qt/MainWindow.h")};
    int clears = 0;
    for (const QString & file : files) {
        const QString source = readPrewarmWiringFile(file);
        const QRegularExpression clearRe(QStringLiteral("m_dynamicGpuConfigCache\\.clear\\(\\);"));
        QRegularExpressionMatchIterator it = clearRe.globalMatch(source);
        while (it.hasNext()) {
            const QRegularExpressionMatch m = it.next();
            const QString after = source.mid(m.capturedEnd(), 120);
            ASSERT_TRUE(QRegularExpression(QStringLiteral("^\\s*\\+\\+m_dynamicGpuConfigCacheEpoch;")).match(after).hasMatch());
            ++clears;
        }
    }
    ASSERT_EQ(5, clears);

    // Adversary A4 (r2): the clears that end the cache's life outside a prewarm call (clip free incl. app close, New Session,
    // receipt reset) also end a pass in progress, so its done=0 record is written even when no further draw comes.
    const QRegularExpression clearAndAbandonRe(QStringLiteral(
        "m_dynamicGpuConfigCache\\.clear\\(\\);\\s*\\+\\+m_dynamicGpuConfigCacheEpoch;\\s*abandonDynamicGpuConfigPrewarmPass\\(\\);"));
    int abandoningClears = 0;
    for (const QString & file : files) {
        QRegularExpressionMatchIterator it = clearAndAbandonRe.globalMatch(readPrewarmWiringFile(file));
        while (it.hasNext()) {
            it.next();
            ++abandoningClears;
        }
    }
    ASSERT_EQ(3, abandoningClears);

    // The prewarm drops a stale-base cache before it keys the pass on the epoch, so its first build cannot clear under it.
    const QString source = readPrewarmWiringFile(QStringLiteral("platform/qt/MainWindow.cpp"));
    const QString prewarm = prewarmWiringBody(source,
        QStringLiteral("void MainWindow::prewarmDynamicGpuConfigCacheForActiveCurve( dynamic_prewarm::Site site )"),
        QStringLiteral("void MainWindow::startDynamicLookAssistSamplingForReceipt("));
    const int staleClear = prewarm.indexOf(QStringLiteral("m_dynamicGpuConfigCache.front().baseConfigGen != baseGen"));
    const int stepCall = prewarm.indexOf(QStringLiteral("m_dynamicGpuConfigPrewarmSlicer.stepFrom("));
    ASSERT_TRUE(staleClear > 0);
    ASSERT_TRUE(stepCall > staleClear);
}
