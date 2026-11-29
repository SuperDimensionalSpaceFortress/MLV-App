/* IN-APP-BATCH-ORCHESTRATOR-PARITY-1: the Batch Queue's exit-code retry policy, no-progress watchdog, resume
 * detection, raw-level review rule and run report, ported from MLV-Batch-Orchestrator.
 *
 *  - exit 0 is Done, 1 is Done but Review, 2 and 5 (and a Windows loader failure) are final and pause the
 *    queue, 3, 4 and a crash retry while attempts are left (default 0, OrchestratorConfig.cs);
 *  - a user stop is neither success nor failure; a watchdog kill is a retryable failure whatever the exit;
 *  - the watchdog fires once silent >= interval, never when disabled or before the first progress;
 *  - a clip folder with any DNG means resume;
 *  - rawBlack / rawWhite far from 2048 / 6000 send a clip to Review with a plain reason; fingerprints are
 *    attributed to the clip of the last file event;
 *  - the report counts Processed / Review / Failed from the settling attempt, writes four files atomically,
 *    neutralizes CSV formulas and escapes Markdown cells. */

#include "../common/minitest.h"

#include "../../platform/qt/BatchRetryPolicy.h"
#include "../../platform/qt/BatchReviewRules.h"
#include "../../platform/qt/BatchRunReport.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QTemporaryDir>

#include <string>

namespace {

std::string outcome(const BatchRetryDecision &d)
{
    return BatchRetryPolicy::outcomeName(d.outcome).toStdString();
}

QJsonObject fileEvent(const QString &clip)
{
    QJsonObject o;
    o.insert(QStringLiteral("event"), QStringLiteral("file"));
    o.insert(QStringLiteral("clip"), clip);
    return o;
}

QJsonObject rawFingerprint(double black, double white)
{
    QJsonObject o;
    o.insert(QStringLiteral("event"), QStringLiteral("fingerprint"));
    o.insert(QStringLiteral("kind"), QStringLiteral("raw"));
    o.insert(QStringLiteral("fixRaw"), 1.0);
    o.insert(QStringLiteral("rawBlack"), black);
    o.insert(QStringLiteral("rawWhite"), white);
    return o;
}

QJsonObject gradeFingerprint()
{
    QJsonObject o;
    o.insert(QStringLiteral("event"), QStringLiteral("fingerprint"));
    o.insert(QStringLiteral("kind"), QStringLiteral("grade"));
    o.insert(QStringLiteral("rawBlack"), 1.0); /* not a raw fingerprint: must be ignored */
    return o;
}

QueuedJob makeJob(const QString &id, const QStringList &clipPaths, QueuedJobState state, int exitCode)
{
    QueuedJob q;
    q.job.id = id;
    q.job.name = id;
    q.job.outputPath = QStringLiteral("D:/out");
    for (const QString &p : clipPaths) {
        BatchJobClip c;
        c.path = p;
        q.job.clips << c;
    }
    q.state = state;
    q.exitCode = exitCode;
    return q;
}

BatchRunEvent ev(const QString &type, const QString &jobId, const QString &clip = QString(),
                 const QString &message = QString())
{
    BatchRunEvent e;
    e.atMs = 1700000000000LL;
    e.type = type;
    e.jobId = jobId;
    e.clip = clip;
    e.message = message;
    return e;
}

BatchRunEvent clipDone(const QString &jobId, const QString &clip, qint64 exported, double seconds)
{
    BatchRunEvent e = ev(QStringLiteral("clip_done"), jobId, clip);
    e.exported = exported;
    e.skipped = 0;
    e.elapsedSeconds = seconds;
    return e;
}

QString readAll(const QString &path)
{
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly)) return QString();
    return QString::fromUtf8(f.readAll());
}

} // namespace

/* ---- retry policy ---- */

TEST(BatchRetryPolicy, ExitZeroIsDoneAndOneIsDoneForReview)
{
    const BatchRetryDecision ok = BatchRetryPolicy::decide(0, 0, false, false, 3);
    ASSERT_EQ(std::string("done"), outcome(ok));
    ASSERT_FALSE(ok.needsReview);
    const BatchRetryDecision partial = BatchRetryPolicy::decide(1, 0, false, false, 3);
    ASSERT_EQ(std::string("partial"), outcome(partial));
    ASSERT_TRUE(partial.needsReview);
    ASSERT_FALSE(partial.pausesQueue);
    ASSERT_TRUE(partial.reason.contains(QStringLiteral("skipped")));
}

TEST(BatchRetryPolicy, UsageAndReceiptFailuresAreFinalAndPauseTheQueue)
{
    for (int code : {2, 5, BatchRetryPolicy::kStatusDllNotFound, BatchRetryPolicy::kStatusInvalidImageFormat}) {
        const BatchRetryDecision d = BatchRetryPolicy::decide(code, 0, false, false, 3);
        ASSERT_EQ(std::string("final"), outcome(d));
        ASSERT_TRUE(d.pausesQueue);
        ASSERT_EQ(0, d.attempt);
        ASSERT_TRUE(d.reason.contains(QStringLiteral("paused")));
    }
    ASSERT_TRUE(BatchRetryPolicy::decide(5, 0, false, false, 3).reason.contains(QStringLiteral("receipt")));
}

TEST(BatchRetryPolicy, InputAndExportFailuresRetryUntilAttemptsRunOut)
{
    for (int code : {3, 4, -1, 7}) {
        const BatchRetryDecision first = BatchRetryPolicy::decide(code, 0, false, false, 2);
        ASSERT_EQ(std::string("retry"), outcome(first));
        ASSERT_EQ(1, first.attempt);
        ASSERT_TRUE(first.reason.contains(QStringLiteral("Retry 1 of 2")));
        const BatchRetryDecision second = BatchRetryPolicy::decide(code, 1, false, false, 2);
        ASSERT_EQ(std::string("retry"), outcome(second));
        ASSERT_EQ(2, second.attempt);
        const BatchRetryDecision last = BatchRetryPolicy::decide(code, 2, false, false, 2);
        ASSERT_EQ(std::string("final"), outcome(last));
        ASSERT_FALSE(last.pausesQueue);
        ASSERT_TRUE(last.reason.contains(QStringLiteral("Gave up after 2 retries")));
    }
}

TEST(BatchRetryPolicy, DefaultIsNoRetries)
{
    ASSERT_EQ(0, BatchRetryPolicy::kDefaultMaxRetries);
    const BatchRetryDecision d = BatchRetryPolicy::decide(4, 0, false, false);
    ASSERT_EQ(std::string("final"), outcome(d));
    ASSERT_FALSE(d.pausesQueue);
}

TEST(BatchRetryPolicy, ChildErrorBecomesPartOfTheReasonVerbatim)
{
    const BatchRetryDecision d =
        BatchRetryPolicy::decide(4, 0, false, false, 1, QStringLiteral("disk full at 100%2"));
    ASSERT_TRUE(d.reason.contains(QStringLiteral("disk full at 100%2")));
    ASSERT_TRUE(d.reason.contains(QStringLiteral("Retry 1 of 1")));
}

TEST(BatchRetryPolicy, UserStopIsNeitherSuccessNorFailure)
{
    const BatchRetryDecision d = BatchRetryPolicy::decide(4, 1, true, false, 3);
    ASSERT_EQ(std::string("stopped"), outcome(d));
    ASSERT_EQ(1, d.attempt);
    ASSERT_FALSE(d.pausesQueue);
}

TEST(BatchRetryPolicy, WatchdogKillIsARetryableFailureWhateverTheExitCode)
{
    const QString why = BatchWatchdog::reason(0, 601000);
    const BatchRetryDecision retry = BatchRetryPolicy::decide(0, 0, true, true, 1, why);
    ASSERT_EQ(std::string("retry"), outcome(retry));
    ASSERT_TRUE(retry.reason.contains(QStringLiteral("No progress for 601 s")));
    const BatchRetryDecision exhausted = BatchRetryPolicy::decide(2, 1, true, true, 1, why);
    ASSERT_EQ(std::string("final"), outcome(exhausted));
    ASSERT_FALSE(exhausted.pausesQueue);
}

/* ---- watchdog ---- */

TEST(BatchWatchdog, FiresOnceSilentForTheInterval)
{
    ASSERT_EQ(qint64(600000), BatchWatchdog::kDefaultIntervalMs);
    ASSERT_FALSE(BatchWatchdog::shouldFire(1000, 1000 + 599999));
    ASSERT_TRUE(BatchWatchdog::shouldFire(1000, 1000 + 600000));
    ASSERT_TRUE(BatchWatchdog::shouldFire(1000, 1000 + 900000));
    ASSERT_FALSE(BatchWatchdog::shouldFire(1000, 5000, 5000));
    ASSERT_TRUE(BatchWatchdog::shouldFire(1000, 6000, 5000));
}

TEST(BatchWatchdog, DisabledOrNeverStartedDoesNotFire)
{
    ASSERT_FALSE(BatchWatchdog::shouldFire(0, 99999999, 0));
    ASSERT_FALSE(BatchWatchdog::shouldFire(0, 99999999, -5));
    ASSERT_FALSE(BatchWatchdog::shouldFire(-1, 99999999, 1000));
}

/* ---- resume detection ---- */

TEST(BatchResumeDetector, AnyDngInTheClipFolderMeansResume)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    QueuedJob q = makeJob(QStringLiteral("r"), QStringList() << QStringLiteral("C:/c/A") << QStringLiteral("C:/c/B"),
                          QueuedJobState::Paused, -1);
    q.job.outputPath = dir.path();
    ASSERT_EQ(QDir(dir.path()).filePath(QStringLiteral("B")).toStdString(),
              BatchResumeDetector::clipOutputFolder(q.job, 1).toStdString());
    ASSERT_FALSE(BatchResumeDetector::jobHasPartialExport(q.job));

    ASSERT_TRUE(QDir(dir.path()).mkpath(QStringLiteral("B")));
    ASSERT_FALSE(BatchResumeDetector::jobHasPartialExport(q.job)); /* an empty folder is not a partial export */
    QFile other(QDir(dir.path()).filePath(QStringLiteral("B/B.wav")));
    ASSERT_TRUE(other.open(QIODevice::WriteOnly));
    other.close();
    ASSERT_FALSE(BatchResumeDetector::jobHasPartialExport(q.job));

    QFile dng(QDir(dir.path()).filePath(QStringLiteral("B/B_000003.dng")));
    ASSERT_TRUE(dng.open(QIODevice::WriteOnly));
    dng.close();
    ASSERT_TRUE(BatchResumeDetector::hasPartialExport(QDir(dir.path()).filePath(QStringLiteral("B"))));
    ASSERT_TRUE(BatchResumeDetector::jobHasPartialExport(q.job));
    ASSERT_FALSE(BatchResumeDetector::hasPartialExport(QString()));
}

/* ---- review rules ---- */

TEST(BatchReviewRules, ExpectedLevelsDoNotNeedReview)
{
    const BatchReviewResult r = BatchReviewRules::evaluate(QList<QJsonObject>() << rawFingerprint(2047, 6000));
    ASSERT_FALSE(r.needsReview);
    ASSERT_EQ(2047, r.rawBlack);
    ASSERT_EQ(6000, r.rawWhite);
    ASSERT_TRUE(r.reasons.isEmpty());
    /* exactly at the tolerance is still fine (|d| > tolerance flags) */
    ASSERT_FALSE(BatchReviewRules::evaluate(QList<QJsonObject>() << rawFingerprint(2248, 8000)).needsReview);
}

TEST(BatchReviewRules, FarLevelsNeedReviewWithPlainReasons)
{
    const BatchReviewResult black = BatchReviewRules::evaluate(QList<QJsonObject>() << rawFingerprint(512, 6000));
    ASSERT_TRUE(black.needsReview);
    ASSERT_EQ(1, black.reasons.size());
    ASSERT_EQ(std::string("Raw black level is 512, more than 200 away from the expected 2048."),
              black.reasons.first().toStdString());

    const BatchReviewResult both = BatchReviewRules::evaluate(QList<QJsonObject>() << rawFingerprint(0, 16383));
    ASSERT_EQ(2, both.reasons.size());
    ASSERT_TRUE(both.reasons.at(1).startsWith(QStringLiteral("Raw white level is 16383")));
}

TEST(BatchReviewRules, MissingLevelsZeroToleranceAndGradeFingerprintsAreSkipped)
{
    QJsonObject noLevels;
    noLevels.insert(QStringLiteral("event"), QStringLiteral("fingerprint"));
    noLevels.insert(QStringLiteral("kind"), QStringLiteral("raw"));
    ASSERT_FALSE(BatchReviewRules::evaluate(QList<QJsonObject>() << noLevels).needsReview);
    ASSERT_FALSE(BatchReviewRules::evaluate(QList<QJsonObject>() << gradeFingerprint()).needsReview);
    ASSERT_FALSE(BatchReviewRules::evaluate(QList<QJsonObject>()).needsReview);

    BatchReviewConfig off;
    off.rawBlackTolerance = 0;
    off.rawWhiteTolerance = 0;
    ASSERT_FALSE(BatchReviewRules::evaluate(QList<QJsonObject>() << rawFingerprint(0, 100), off).needsReview);

    /* the last raw fingerprint wins; a later grade fingerprint does not reset it */
    const BatchReviewResult last = BatchReviewRules::evaluate(
        QList<QJsonObject>() << rawFingerprint(0, 100) << rawFingerprint(2048, 6000) << gradeFingerprint());
    ASSERT_FALSE(last.needsReview);
    ASSERT_EQ(2048, last.rawBlack);
}

TEST(BatchFingerprintTracker, AttributesFingerprintsToTheClipOfTheLastFileEvent)
{
    BatchFingerprintTracker t;
    t.observe(fileEvent(QStringLiteral("A")));
    t.observe(rawFingerprint(2048, 6000));
    t.observe(gradeFingerprint());
    t.observe(fileEvent(QStringLiteral("B")));
    t.observe(rawFingerprint(128, 1023));
    ASSERT_EQ(2, t.fingerprints(QStringLiteral("A")).size());
    ASSERT_EQ(1, t.fingerprints(QStringLiteral("B")).size());
    ASSERT_FALSE(BatchReviewRules::evaluate(t.fingerprints(QStringLiteral("A"))).needsReview);
    ASSERT_TRUE(BatchReviewRules::evaluate(t.fingerprints(QStringLiteral("B"))).needsReview);
    t.observe(fileEvent(QStringLiteral("B"))); /* B started again: its old fingerprint no longer counts */
    ASSERT_EQ(0, t.fingerprints(QStringLiteral("B")).size());
    ASSERT_EQ(std::string("B"), t.currentClip().toStdString());
    t.clear();
    ASSERT_EQ(0, t.fingerprints(QStringLiteral("A")).size());
}

/* ---- run report ---- */

TEST(BatchRunEvent, TranslatesTheChildsClipEvents)
{
    QJsonObject done;
    done.insert(QStringLiteral("event"), QStringLiteral("done"));
    done.insert(QStringLiteral("clip"), QStringLiteral("A"));
    done.insert(QStringLiteral("exported"), 40.0);
    done.insert(QStringLiteral("skipped"), 2.0);
    done.insert(QStringLiteral("elapsed"), 4.0);
    BatchRunEvent e;
    ASSERT_TRUE(BatchRunEvent::fromChildEvent(QStringLiteral("j"), 5, done, &e));
    ASSERT_EQ(std::string("clip_done"), e.type.toStdString());
    ASSERT_EQ(qint64(40), e.exported);
    ASSERT_EQ(qint64(2), e.skipped);

    QJsonObject fail;
    fail.insert(QStringLiteral("event"), QStringLiteral("fail"));
    fail.insert(QStringLiteral("clip"), QStringLiteral("B"));
    fail.insert(QStringLiteral("error"), QStringLiteral("cannot open"));
    ASSERT_TRUE(BatchRunEvent::fromChildEvent(QStringLiteral("j"), 5, fail, &e));
    ASSERT_EQ(std::string("clip_failed"), e.type.toStdString());
    ASSERT_EQ(std::string("cannot open"), e.message.toStdString());

    QJsonObject frame;
    frame.insert(QStringLiteral("event"), QStringLiteral("frame"));
    ASSERT_FALSE(BatchRunEvent::fromChildEvent(QStringLiteral("j"), 5, frame, &e));

    const QJsonObject json = ev(QStringLiteral("job_started"), QStringLiteral("j")).toJson();
    ASSERT_FALSE(json.contains(QStringLiteral("exitCode")));
    ASSERT_EQ(std::string("job_started"), json.value(QStringLiteral("type")).toString().toStdString());
}

TEST(BatchRunReport, CountsDestinationsFromTheSettlingAttempt)
{
    QList<QueuedJob> jobs;
    jobs << makeJob(QStringLiteral("ok"), QStringList() << QStringLiteral("C:/c/A") << QStringLiteral("C:/c/B"),
                    QueuedJobState::Done, 0)
         << makeJob(QStringLiteral("bad"), QStringList() << QStringLiteral("C:/c/C"), QueuedJobState::Failed, 2)
         << makeJob(QStringLiteral("part"), QStringList() << QStringLiteral("C:/c/D"), QueuedJobState::Done, 1)
         << makeJob(QStringLiteral("gone"), QStringList() << QStringLiteral("C:/c/E"), QueuedJobState::Cancelled, -1);

    QList<BatchRunEvent> t;
    /* "ok": attempt 1 fails B and gets a stale review on A, attempt 2 settles both */
    t << ev(QStringLiteral("job_started"), QStringLiteral("ok"))
      << ev(QStringLiteral("review_flagged"), QStringLiteral("ok"), QStringLiteral("A"), QStringLiteral("stale"))
      << ev(QStringLiteral("clip_failed"), QStringLiteral("ok"), QStringLiteral("B"), QStringLiteral("locked"))
      << ev(QStringLiteral("retry_scheduled"), QStringLiteral("ok"), QString(), QStringLiteral("The export failed (exit 4). Retry 1 of 1 scheduled."))
      << ev(QStringLiteral("job_started"), QStringLiteral("ok"))
      << clipDone(QStringLiteral("ok"), QStringLiteral("A"), 100, 10.0)
      << ev(QStringLiteral("review_flagged"), QStringLiteral("ok"), QStringLiteral("B"),
            QStringLiteral("Raw black level is 512, more than 200 away from the expected 2048."))
      << clipDone(QStringLiteral("ok"), QStringLiteral("B"), 50, 10.0)
      << ev(QStringLiteral("job_started"), QStringLiteral("bad"))
      << ev(QStringLiteral("clip_failed"), QStringLiteral("bad"), QStringLiteral("C"), QStringLiteral("bad receipt"))
      << ev(QStringLiteral("job_started"), QStringLiteral("part"))
      << ev(QStringLiteral("review_flagged"), QStringLiteral("part"), QString(),
            QStringLiteral("The export finished, but at least one clip or frame was skipped (exit 1)."))
      << clipDone(QStringLiteral("part"), QStringLiteral("D"), 10, 0.0);

    const BatchRunReport r = batch_run_report::build(jobs, t, 1700000000000LL, 1700000065000LL,
                                                     QStringLiteral("HOST"));
    ASSERT_EQ(4, r.totalJobs);
    ASSERT_EQ(2, r.doneJobs);
    ASSERT_EQ(1, r.failedJobs);
    ASSERT_EQ(1, r.cancelledJobs);
    ASSERT_EQ(2, r.reviewJobs);
    ASSERT_EQ(5, r.totalClips);
    ASSERT_EQ(1, r.processedClips);
    ASSERT_EQ(2, r.reviewClips);
    ASSERT_EQ(1, r.failedClips);
    ASSERT_EQ(qint64(160), r.framesExported);
    ASSERT_NEAR(7.5, r.averageFps, 1e-9); /* 150 frames over 20 s; the 0 s clip does not count */

    ASSERT_EQ(std::string("Processed"), r.clips.at(0).destination.toStdString()); /* the stale review is gone */
    ASSERT_EQ(std::string("Review"), r.clips.at(1).destination.toStdString());
    ASSERT_EQ(std::string("Failed"), r.clips.at(2).destination.toStdString());
    ASSERT_EQ(std::string("bad receipt"), r.clips.at(2).error.toStdString());
    ASSERT_EQ(std::string("Review"), r.clips.at(3).destination.toStdString());
    ASSERT_EQ(std::string("Cancelled"), r.clips.at(4).destination.toStdString());
    ASSERT_EQ(1, r.jobs.at(0).retryAttempts);
    ASSERT_TRUE(r.jobs.at(0).needsReview);
    ASSERT_FALSE(r.jobs.at(1).needsReview);
}

TEST(BatchRunReport, CsvNeutralizesFormulasAndQuotes)
{
    ASSERT_EQ(std::string("plain"), batch_run_report::csvField(QStringLiteral("plain"), true).toStdString());
    ASSERT_EQ(std::string("\"'=HYPERLINK(1)\""),
              batch_run_report::csvField(QStringLiteral("=HYPERLINK(1)"), true).toStdString());
    ASSERT_EQ(std::string("\"' @x\""), batch_run_report::csvField(QStringLiteral(" @x"), true).toStdString());
    ASSERT_EQ(std::string("-1"), batch_run_report::csvField(QStringLiteral("-1"), false).toStdString());
    ASSERT_EQ(std::string("\"a,\"\"b\"\"\""), batch_run_report::csvField(QStringLiteral("a,\"b\""), true).toStdString());
    ASSERT_EQ(std::string("01:01:05"), batch_run_report::formatElapsed(3665.9).toStdString());
    ASSERT_EQ(std::string("00:00:00"), batch_run_report::formatElapsed(-3.0).toStdString());
}

TEST(BatchRunReport, WritesFourFilesWithAUniqueBaseName)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    QList<QueuedJob> jobs;
    jobs << makeJob(QStringLiteral("x"), QStringList() << QStringLiteral("C:/c/A|B"), QueuedJobState::Failed, 4);
    QList<BatchRunEvent> t;
    t << ev(QStringLiteral("job_started"), QStringLiteral("x"))
      << ev(QStringLiteral("clip_failed"), QStringLiteral("x"), QStringLiteral("A|B"), QStringLiteral("=bad\nline"));
    const BatchRunReport r = batch_run_report::build(jobs, t, 1700000000000LL, 1700000001000LL, QStringLiteral("HOST"));

    BatchRunReportPaths p;
    QString error;
    ASSERT_TRUE(batch_run_report::write(r, dir.filePath(QStringLiteral("reports")), &p, &error));
    ASSERT_TRUE(QFileInfo::exists(p.json));
    ASSERT_TRUE(QFileInfo::exists(p.csv));
    ASSERT_TRUE(QFileInfo::exists(p.markdown));
    ASSERT_TRUE(QFileInfo::exists(p.events));
    ASSERT_EQ(std::string("20231114-221321-000.json"), QFileInfo(p.json).fileName().toStdString());

    const QJsonObject root = QJsonDocument::fromJson(readAll(p.json).toUtf8()).object();
    ASSERT_EQ(std::string(BatchRunReport::kSchema), root.value(QStringLiteral("schema")).toString().toStdString());
    ASSERT_EQ(std::string("20231114-221321-000.events.jsonl"), root.value(QStringLiteral("eventLog")).toString().toStdString());
    ASSERT_EQ(1, root.value(QStringLiteral("totals")).toObject().value(QStringLiteral("failedClips")).toInt());

    const QStringList lines = readAll(p.events).split(QLatin1Char('\n'), Qt::SkipEmptyParts);
    ASSERT_EQ(2, lines.size());
    ASSERT_EQ(std::string("clip_failed"),
              QJsonDocument::fromJson(lines.at(1).toUtf8()).object().value(QStringLiteral("type")).toString().toStdString());

    ASSERT_TRUE(readAll(p.csv).contains(QStringLiteral("\"'=bad\nline\"")));
    const QString md = readAll(p.markdown);
    ASSERT_TRUE(md.contains(QStringLiteral("A\\|B")));
    ASSERT_TRUE(md.contains(QStringLiteral("=bad line")));
    ASSERT_TRUE(md.contains(QStringLiteral("## Action Items")));

    BatchRunReportPaths again;
    ASSERT_TRUE(batch_run_report::write(r, dir.filePath(QStringLiteral("reports")), &again, &error));
    ASSERT_EQ(std::string("20231114-221321-000-1.json"), QFileInfo(again.json).fileName().toStdString());
}

TEST(BatchRunReport, AppendEventKeepsEarlierLines)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString path = dir.filePath(QStringLiteral("live/run.jsonl"));
    ASSERT_TRUE(batch_run_report::appendEvent(path, ev(QStringLiteral("session_started"), QString())));
    ASSERT_TRUE(batch_run_report::appendEvent(path, ev(QStringLiteral("job_started"), QStringLiteral("j"))));
    ASSERT_EQ(2, readAll(path).split(QLatin1Char('\n'), Qt::SkipEmptyParts).size());
    ASSERT_FALSE(batch_run_report::appendEvent(QString(), ev(QStringLiteral("x"), QString())));
}
