/* IN-APP-BATCH-QUEUE-1: the persistent batch queue's state and progress arithmetic.
 *
 *  - the queue survives a save/load round trip in order, and a job that was Running comes back Paused;
 *  - add refuses an empty or duplicate id; move and remove keep the order right;
 *  - frame events drive per-job frames, fps and ETA;
 *  - the cumulative bar is weighted by frames (a long clip moves it more), counts Done jobs as complete
 *    and leaves Cancelled ones out;
 *  - a worker child that cannot start is never left counted as running (fable key3 B3). */

#include "../common/minitest.h"

#include "../../platform/qt/BatchJobStore.h"
#include "../../platform/qt/BatchWorkerPool.h"

#include <QCoreApplication>
#include <QDir>
#include <QEventLoop>
#include <QThread>
#include <QFile>
#include <QJsonObject>
#include <QTemporaryDir>

#include <string>

#include <QJsonArray>
#include <QJsonDocument>
#include <QVector>

#ifdef Q_OS_UNIX
#include <sys/stat.h>
#include <sys/types.h>
#endif

#ifdef Q_OS_WIN
#include <QElapsedTimer>
#include <QFileInfo>
#include <QProcess>
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <tlhelp32.h>
#endif

namespace {

BatchJob makeJob(const QString &id, const QString &clipPath)
{
    BatchJob job;
    job.id = id;
    job.name = id;
    BatchJobClip clip;
    clip.path = clipPath;
    job.clips << clip;
    job.outputPath = QStringLiteral("D:/out");
    return job;
}

QJsonObject frameEvent(qint64 done, qint64 total, qint64 ms)
{
    QJsonObject o;
    o.insert(QStringLiteral("event"), QStringLiteral("frame"));
    o.insert(QStringLiteral("clip"), QStringLiteral("A"));
    o.insert(QStringLiteral("frame"), static_cast<double>(done));
    o.insert(QStringLiteral("total"), static_cast<double>(total));
    o.insert(QStringLiteral("ms"), static_cast<double>(ms));
    return o;
}

} // namespace

TEST(BatchJobStore, PersistsTheQueueInOrder)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    QString error;
    {
        BatchJobStore store(dir.path());
        ASSERT_TRUE(store.add(makeJob(QStringLiteral("a"), QStringLiteral("C:/c/A")), 100, &error));
        ASSERT_TRUE(store.add(makeJob(QStringLiteral("b"), QStringLiteral("C:/c/B")), 50, &error));
        ASSERT_TRUE(store.add(makeJob(QStringLiteral("c"), QStringLiteral("C:/c/C")), 10, &error));
        store.find(QStringLiteral("b"))->state = QueuedJobState::Running;
        store.find(QStringLiteral("b"))->framesDone = 20;
        store.find(QStringLiteral("c"))->state = QueuedJobState::Failed;
        store.find(QStringLiteral("c"))->message = QStringLiteral("exit 5: receipt");
        ASSERT_TRUE(store.move(QStringLiteral("c"), -2));
        ASSERT_TRUE(store.save(&error));
        ASSERT_TRUE(store.writeJobFile(*store.find(QStringLiteral("a")), &error));
        ASSERT_TRUE(QFile::exists(store.jobFilePath(QStringLiteral("a"))));
    }
    BatchJobStore back(dir.path());
    ASSERT_TRUE(back.load(&error));
    ASSERT_EQ(3, back.count());
    ASSERT_EQ(std::string("c"), back.at(0).job.id.toStdString());
    ASSERT_EQ(std::string("a"), back.at(1).job.id.toStdString());
    ASSERT_EQ(std::string("b"), back.at(2).job.id.toStdString());
    ASSERT_TRUE(back.at(2).state == QueuedJobState::Paused); /* was Running when the app stopped */
    ASSERT_EQ(20, (int)back.at(2).framesDone);
    ASSERT_EQ(50, (int)back.at(2).framesTotal);
    ASSERT_TRUE(back.at(0).state == QueuedJobState::Failed);
    ASSERT_EQ(std::string("exit 5: receipt"), back.at(0).message.toStdString());
    ASSERT_EQ(std::string("a"), back.nextQueued().toStdString());
}

TEST(BatchJobStore, MissingQueueIsEmptyAndBadQueueIsAnError)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    QString error;
    BatchJobStore store(dir.path());
    ASSERT_TRUE(store.load(&error));
    ASSERT_EQ(0, store.count());

    QFile file(store.queueFilePath());
    ASSERT_TRUE(file.open(QIODevice::WriteOnly));
    file.write("{\"schema\":\"something-else/2\",\"jobs\":[]}");
    file.close();
    ASSERT_TRUE(!store.load(&error));
    ASSERT_TRUE(!error.isEmpty());
}

TEST(BatchJobStore, AddMoveRemove)
{
    BatchJobStore store(QStringLiteral("unused"));
    QString error;
    ASSERT_TRUE(!store.add(makeJob(QString(), QStringLiteral("C:/c/A")), 0, &error));
    ASSERT_TRUE(store.add(makeJob(QStringLiteral("a"), QStringLiteral("C:/c/A")), 0, &error));
    ASSERT_TRUE(!store.add(makeJob(QStringLiteral("a"), QStringLiteral("C:/c/A")), 0, &error));
    BatchJob noClips = makeJob(QStringLiteral("z"), QStringLiteral("C:/c/Z"));
    noClips.clips.clear();
    ASSERT_TRUE(!store.add(noClips, 0, &error));
    ASSERT_TRUE(store.add(makeJob(QStringLiteral("b"), QStringLiteral("C:/c/B")), 0, &error));
    ASSERT_TRUE(!store.move(QStringLiteral("a"), -1));
    ASSERT_TRUE(store.move(QStringLiteral("a"), +1));
    ASSERT_EQ(std::string("b"), store.at(0).job.id.toStdString());
    ASSERT_TRUE(store.remove(QStringLiteral("b")));
    ASSERT_TRUE(!store.remove(QStringLiteral("b")));
    ASSERT_EQ(1, store.count());
    const QString id1 = store.newJobId();
    ASSERT_TRUE(!id1.isEmpty());
    ASSERT_TRUE(store.indexOf(id1) < 0);
}

TEST(BatchJobStore, FrameEventsDriveFramesFpsAndEta)
{
    BatchJobStore store(QStringLiteral("unused"));
    QString error;
    ASSERT_TRUE(store.add(makeJob(QStringLiteral("a"), QStringLiteral("C:/c/A")), 90, &error));
    QueuedJob *q = store.find(QStringLiteral("a"));
    q->state = QueuedJobState::Running;
    ASSERT_TRUE(BatchJobStore::applyEvent(q, frameEvent(1, 100, 1000)));
    ASSERT_EQ(1, (int)q->framesDone);
    ASSERT_EQ(100, (int)q->framesTotal); /* the child's own total replaces the estimate */
    ASSERT_TRUE(BatchJobStore::applyEvent(q, frameEvent(21, 100, 3000)));
    ASSERT_NEAR(10.0, q->fps, 1e-9);     /* 20 frames in 2 s */
    ASSERT_EQ(7900, (int)q->etaMs);      /* 79 frames left at 10 fps */

    QJsonObject fail;
    fail.insert(QStringLiteral("event"), QStringLiteral("fail"));
    fail.insert(QStringLiteral("error"), QStringLiteral("disk full"));
    ASSERT_TRUE(BatchJobStore::applyEvent(q, fail));
    ASSERT_EQ(std::string("disk full"), q->message.toStdString());

    QJsonObject log;
    log.insert(QStringLiteral("event"), QStringLiteral("log"));
    ASSERT_TRUE(!BatchJobStore::applyEvent(q, log));

    BatchJobStore::resetRun(q);
    ASSERT_EQ(0, (int)q->framesDone);
    ASSERT_EQ(90, (int)q->framesTotal);
    ASSERT_EQ(-1, (int)q->etaMs);
}

TEST(BatchJobStore, CumulativeBarIsWeightedByFrames)
{
    BatchJobStore store(QStringLiteral("unused"));
    QString error;
    ASSERT_TRUE(store.add(makeJob(QStringLiteral("long"), QStringLiteral("C:/c/L")), 900, &error));
    ASSERT_TRUE(store.add(makeJob(QStringLiteral("short"), QStringLiteral("C:/c/S")), 100, &error));
    ASSERT_TRUE(store.add(makeJob(QStringLiteral("gone"), QStringLiteral("C:/c/G")), 5000, &error));
    store.find(QStringLiteral("gone"))->state = QueuedJobState::Cancelled;

    /* The short clip finished: 100 of 1000 frames, not one job of two. */
    store.find(QStringLiteral("short"))->state = QueuedJobState::Done;
    ASSERT_NEAR(0.1, BatchJobStore::cumulativeFraction(store.jobs()), 1e-9);

    /* Halfway through the long clip. */
    QueuedJob *l = store.find(QStringLiteral("long"));
    l->state = QueuedJobState::Running;
    l->framesDone = 450;
    ASSERT_NEAR(0.55, BatchJobStore::cumulativeFraction(store.jobs()), 1e-9);
    ASSERT_EQ(550, (int)BatchJobStore::cumulativeFramesDone(store.jobs()));
    ASSERT_EQ(1000, (int)BatchJobStore::cumulativeFramesTotal(store.jobs()));

    ASSERT_EQ(-1, (int)BatchJobStore::cumulativeEtaMs(store.jobs()));
    l->fps = 45.0;
    ASSERT_EQ(10000, (int)BatchJobStore::cumulativeEtaMs(store.jobs())); /* 450 frames at 45 fps */

    BatchJobStore empty(QStringLiteral("unused"));
    ASSERT_NEAR(0.0, BatchJobStore::cumulativeFraction(empty.jobs()), 1e-12);
}

/* fable key3 B3: a child that cannot start is never left counted as running. On Windows QProcess reports
 * FailedToStart from inside start(): start() then returns false (the manager marks the job Failed) and no
 * jobFinished fires, so nothing can overwrite Failed with Running. Where the failure arrives later instead,
 * it finishes the job with -1 exactly once. */
TEST(BatchWorkerPool, AChildThatCannotStartIsNeverLeftRunning)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString jobFile = dir.filePath(QStringLiteral("job.json"));
    {
        QFile f(jobFile);
        ASSERT_TRUE(f.open(QIODevice::WriteOnly));
        f.write("{}");
    }
    BatchWorkerPool pool;
    pool.setProgram(dir.filePath(QStringLiteral("no-such-program.exe")));
    int finished = 0;
    int lastExit = 0;
    QObject::connect(&pool, &BatchWorkerPool::jobFinished, [&](const QString &, int exitCode, bool) {
        ++finished; lastExit = exitCode; });

    QString error;
    const bool started = pool.start(QStringLiteral("j1"), jobFile, &error);
    if( !started )
    {
        ASSERT_TRUE(!error.isEmpty());
        ASSERT_EQ(0, finished);
    }
    else
    {
        /* Bounded by iterations, not by a clock: the async failure is a queued event. */
        for( int i = 0; i < 500 && pool.runningCount() > 0; ++i )
        {
            QCoreApplication::processEvents(QEventLoop::AllEvents);
            QThread::msleep(10);
        }
        ASSERT_EQ(1, finished);
        ASSERT_EQ(-1, lastExit);
    }
    ASSERT_EQ(0, pool.runningCount());
    ASSERT_TRUE(!pool.isRunning(QStringLiteral("j1")));
}

/* sol r4b A7: one job that exports the same clip twice (two output names) counts both exports: each FILE event
 * opens the next clip, so the second export's first frame does not replace the first export's 100. */
TEST(BatchJobStore, OneClipExportedTwiceCountsBothExports)
{
    BatchJobStore store(QStringLiteral("unused"));
    QString error;
    BatchJob job = makeJob(QStringLiteral("a"), QStringLiteral("C:/c/A"));
    job.clips << job.clips.first();
    ASSERT_TRUE(store.add(job, 200, &error));
    QueuedJob *q = store.find(QStringLiteral("a"));
    QJsonObject file;
    file.insert(QStringLiteral("event"), QStringLiteral("file"));
    file.insert(QStringLiteral("clip"), QStringLiteral("A"));
    ASSERT_TRUE(BatchJobStore::applyEvent(q, file));
    ASSERT_TRUE(BatchJobStore::applyEvent(q, frameEvent(100, 100, 1000)));
    ASSERT_TRUE(BatchJobStore::applyEvent(q, file));
    ASSERT_TRUE(BatchJobStore::applyEvent(q, frameEvent(1, 100, 2000)));
    ASSERT_EQ(101, (int)q->framesDone);
    ASSERT_EQ(200, (int)q->framesTotal);
    BatchJobStore::resetRun(q);
    ASSERT_EQ(0, q->clipOccurrence);
}

/* sol r5 A2: a job id names jobs/<id>, which removal deletes recursively; ".", ".." and separators are refused
 * when added and dropped when read back. */
TEST(BatchJobStore, JobIdsAreLettersDigitsDashAndUnderscore)
{
    BatchJobStore store(QStringLiteral("unused"));
    QString error;
    for( const char *bad : { ".", "..", "a/b", "a\\b", "a b", "" } )
        ASSERT_TRUE(!store.add(makeJob(QString::fromLatin1(bad), QStringLiteral("C:/c/A")), 0, &error));
    ASSERT_TRUE(store.add(makeJob(QStringLiteral("20261130T053000-ab12CD34_x"), QStringLiteral("C:/c/A")), 0, &error));

    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    BatchJobStore disk(dir.path());
    QFile file(disk.queueFilePath());
    ASSERT_TRUE(file.open(QIODevice::WriteOnly));
    file.write("{\"schema\":\"mlvapp.batch-queue/1\",\"jobs\":["
               "{\"job\":{\"id\":\".\",\"clips\":[\"C:/c/A\"],\"output\":\"D:/out\"}},"
               "{\"job\":{\"id\":\"ok\",\"clips\":[\"C:/c/B\"],\"output\":\"D:/out\"}}]}");
    file.close();
    ASSERT_TRUE(disk.load(&error));
    ASSERT_TRUE(disk.indexOf(QStringLiteral(".")) < 0);
    ASSERT_TRUE(disk.indexOf(QStringLiteral("ok")) >= 0);
}

/* sol r5 A3: a resumed clip's RESUME event credits the frames already on disk, so one frame into a resume of
 * frame 91 of 200 shows 91/200, not 1/110. */
TEST(BatchJobStore, AResumedClipKeepsTheFramesAlreadyOnDisk)
{
    BatchJobStore store(QStringLiteral("unused"));
    QString error;
    ASSERT_TRUE(store.add(makeJob(QStringLiteral("a"), QStringLiteral("C:/c/A")), 200, &error));
    QueuedJob *q = store.find(QStringLiteral("a"));
    QJsonObject file;
    file.insert(QStringLiteral("event"), QStringLiteral("file"));
    file.insert(QStringLiteral("clip"), QStringLiteral("A"));
    ASSERT_TRUE(BatchJobStore::applyEvent(q, file));
    QJsonObject resume;
    resume.insert(QStringLiteral("event"), QStringLiteral("resume"));
    resume.insert(QStringLiteral("clip"), QStringLiteral("A"));
    resume.insert(QStringLiteral("state"), QStringLiteral("advancing"));
    resume.insert(QStringLiteral("credit"), 90.0);
    ASSERT_TRUE(BatchJobStore::applyEvent(q, resume));
    ASSERT_TRUE(BatchJobStore::applyEvent(q, frameEvent(1, 110, 1000)));
    ASSERT_EQ(91, (int)q->framesDone);
    ASSERT_EQ(200, (int)q->framesTotal);
}

/* sol r6 A5, the json's input: two 100-frame clips; A runs frame 1 at 100 ms to frame 100 at 10000 ms, then B
 * resumes with 90 frames credited and reaches its frame 1 at 10100 ms. 100 frames were processed in 10 s: 10 fps,
 * and the 9 frames left take 900 ms. The credit is done work, not speed. */
TEST(BatchJobStore, FpsAndEtaCountOnlyFramesProcessedInThisRun)
{
    BatchJobStore store(QStringLiteral("unused"));
    QString error;
    BatchJob job = makeJob(QStringLiteral("a"), QStringLiteral("C:/c/A"));
    BatchJobClip b;
    b.path = QStringLiteral("C:/c/B");
    job.clips << b;
    ASSERT_TRUE(store.add(job, 200, &error));
    QueuedJob *q = store.find(QStringLiteral("a"));
    q->state = QueuedJobState::Running;
    QJsonObject file;
    file.insert(QStringLiteral("event"), QStringLiteral("file"));
    ASSERT_TRUE(BatchJobStore::applyEvent(q, file));
    ASSERT_TRUE(BatchJobStore::applyEvent(q, frameEvent(1, 100, 100)));
    ASSERT_TRUE(BatchJobStore::applyEvent(q, frameEvent(100, 100, 10000)));
    ASSERT_NEAR(10.0, q->fps, 1e-9);
    QJsonObject done;
    done.insert(QStringLiteral("event"), QStringLiteral("done"));
    done.insert(QStringLiteral("exported"), 100.0);
    ASSERT_TRUE(BatchJobStore::applyEvent(q, done));
    ASSERT_TRUE(BatchJobStore::applyEvent(q, file));
    QJsonObject resume;
    resume.insert(QStringLiteral("event"), QStringLiteral("resume"));
    resume.insert(QStringLiteral("credit"), 90.0);
    ASSERT_TRUE(BatchJobStore::applyEvent(q, resume));
    ASSERT_TRUE(BatchJobStore::applyEvent(q, frameEvent(1, 10, 10100)));
    ASSERT_EQ(191, (int)q->framesDone);
    ASSERT_EQ(200, (int)q->framesTotal);
    ASSERT_NEAR(10.0, q->fps, 1e-9);
    ASSERT_EQ(900, (int)q->etaMs);
    ASSERT_EQ(900, (int)BatchJobStore::cumulativeEtaMs(store.jobs()));
}

/* INAPP-BATCH-SPLIT-C-GUI-1 r4 B3 (adversary r2 A2, sol r3 B3, sol's literal sequence): a three-clip resumed job,
 * estimate 300. A: FRAME 1/100 at 100 ms, FRAME 100/100 at 10000 ms, DONE exported=100. B was complete on disk: the
 * child says RESUME already_complete existing=100 (no credit field) and DONE exported=0 skipped=100. C: FRAME 1/100 at
 * 10100 ms. This run processed 100 frames in 10 s: 10 fps, and the 99 frames left take 9900 ms. B's 100 frames are
 * done work (201/300), never speed (not 20 fps / 4950 ms). Sibling: a FAIL's skipped frames and a resume credit are
 * not speed either. */
TEST(BatchJobStore, AnAlreadyCompleteResumedClipIsProgressNotSpeed)
{
    auto settle = [](const char *kind, double exported, double skipped) {
        QJsonObject o;
        o.insert(QStringLiteral("event"), QString::fromLatin1(kind));
        o.insert(QStringLiteral("clip"), QStringLiteral("A"));
        o.insert(QStringLiteral("exported"), exported);
        o.insert(QStringLiteral("skipped"), skipped);
        return o;
    };
    QJsonObject file;
    file.insert(QStringLiteral("event"), QStringLiteral("file"));
    QJsonObject complete;
    complete.insert(QStringLiteral("event"), QStringLiteral("resume"));
    complete.insert(QStringLiteral("clip"), QStringLiteral("B"));
    complete.insert(QStringLiteral("state"), QStringLiteral("already_complete"));
    complete.insert(QStringLiteral("existing"), 100.0);
    complete.insert(QStringLiteral("highestSuffix"), 99.0);

    BatchJobStore store(QStringLiteral("unused"));
    QString error;
    BatchJob job = makeJob(QStringLiteral("abc"), QStringLiteral("C:/c/A"));
    job.resume = true;
    for (const char *path : { "C:/c/B", "C:/c/C" })
    {
        BatchJobClip c;
        c.path = QString::fromLatin1(path);
        job.clips << c;
    }
    ASSERT_TRUE(store.add(job, 300, &error));
    QueuedJob *q = store.find(QStringLiteral("abc"));
    q->state = QueuedJobState::Running;
    ASSERT_TRUE(BatchJobStore::applyEvent(q, file));
    ASSERT_TRUE(BatchJobStore::applyEvent(q, frameEvent(1, 100, 100)));
    ASSERT_TRUE(BatchJobStore::applyEvent(q, frameEvent(100, 100, 10000)));
    ASSERT_TRUE(BatchJobStore::applyEvent(q, settle("done", 100.0, 0.0)));
    ASSERT_TRUE(BatchJobStore::applyEvent(q, file));
    ASSERT_TRUE(BatchJobStore::applyEvent(q, complete));
    ASSERT_TRUE(BatchJobStore::applyEvent(q, settle("done", 0.0, 100.0)));
    ASSERT_EQ(200, (int)q->framesDone);
    ASSERT_TRUE(BatchJobStore::applyEvent(q, file));
    ASSERT_TRUE(BatchJobStore::applyEvent(q, frameEvent(1, 100, 10100)));
    ASSERT_EQ(201, (int)q->framesDone);
    ASSERT_EQ(300, (int)q->framesTotal);
    ASSERT_NEAR(10.0, q->fps, 1e-9);
    ASSERT_EQ(9900, (int)q->etaMs);
    ASSERT_EQ(9900, (int)BatchJobStore::cumulativeEtaMs(store.jobs()));

    /* sibling: a clip that fails having skipped 50 frames already on disk adds no speed either */
    BatchJob two = makeJob(QStringLiteral("two"), QStringLiteral("C:/c/A"));
    BatchJobClip b;
    b.path = QStringLiteral("C:/c/B");
    two.clips << b;
    BatchJobClip c;
    c.path = QStringLiteral("C:/c/C");
    two.clips << c;
    ASSERT_TRUE(store.add(two, 300, &error));
    q = store.find(QStringLiteral("two"));
    ASSERT_TRUE(BatchJobStore::applyEvent(q, file));
    ASSERT_TRUE(BatchJobStore::applyEvent(q, frameEvent(1, 100, 100)));
    ASSERT_TRUE(BatchJobStore::applyEvent(q, frameEvent(100, 100, 10000)));
    ASSERT_TRUE(BatchJobStore::applyEvent(q, settle("done", 100.0, 0.0)));
    ASSERT_TRUE(BatchJobStore::applyEvent(q, file));
    ASSERT_TRUE(BatchJobStore::applyEvent(q, settle("fail", 0.0, 50.0)));
    ASSERT_TRUE(BatchJobStore::applyEvent(q, file));
    ASSERT_TRUE(BatchJobStore::applyEvent(q, frameEvent(1, 100, 10100)));
    ASSERT_NEAR(10.0, q->fps, 1e-9);
}

/* sol r6 A6, the json's input: one session clip with cut 1..100 whose source is gone before the start. The job
 * fails having exported nothing; the queue must show 0 frames done and 0%, not 100/100. A Done job still counts
 * complete. */
TEST(BatchJobStore, AFailedJobCountsOnlyTheFramesItExported)
{
    BatchJobStore store(QStringLiteral("unused"));
    QString error;
    ASSERT_TRUE(store.add(makeJob(QStringLiteral("gone"), QStringLiteral("C:/c/G")), 100, &error));
    QueuedJob *q = store.find(QStringLiteral("gone"));
    q->state = QueuedJobState::Failed;
    q->exitCode = 3;
    ASSERT_EQ(0, (int)BatchJobStore::cumulativeFramesDone(store.jobs()));
    ASSERT_NEAR(0.0, BatchJobStore::cumulativeFraction(store.jobs()), 1e-12);

    ASSERT_TRUE(store.add(makeJob(QStringLiteral("ok"), QStringLiteral("C:/c/O")), 50, &error));
    store.find(QStringLiteral("ok"))->state = QueuedJobState::Done;
    ASSERT_EQ(50, (int)BatchJobStore::cumulativeFramesDone(store.jobs()));
    ASSERT_EQ(50, (int)BatchJobStore::cumulativeFramesTotal(store.jobs()));
    ASSERT_NEAR(1.0, BatchJobStore::cumulativeFraction(store.jobs()), 1e-12);

    /* failed part way: its 30 exported frames count, the 70 it never wrote do not (re-found: add() may move
     * the list, so q can dangle) */
    store.find(QStringLiteral("gone"))->framesDone = 30;
    ASSERT_EQ(80, (int)BatchJobStore::cumulativeFramesDone(store.jobs()));
    ASSERT_EQ(80, (int)BatchJobStore::cumulativeFramesTotal(store.jobs()));
}

/* sol r7b A5, the json's input: a CDNG job whose one frame was queued (FRAME 1/1) but never committed fails with
 * exported=0; the queue shows 0 frames done, not 1. The FAIL line's count settles the clip: frame events are
 * provisional. Part way (5/10 seen, 3 committed) settles at 3, and a resumed clip keeps its credit (4 + 1). */
TEST(BatchJobStore, AFailEventSettlesTheClipAtItsExportedFrames)
{
    auto fail = [](double exported) {
        QJsonObject o;
        o.insert(QStringLiteral("event"), QStringLiteral("fail"));
        o.insert(QStringLiteral("clip"), QStringLiteral("A"));
        o.insert(QStringLiteral("error"), QStringLiteral("CDNG payload writer failed during async flush"));
        o.insert(QStringLiteral("exported"), exported);
        o.insert(QStringLiteral("skipped"), 0.0);
        return o;
    };
    QJsonObject file;
    file.insert(QStringLiteral("event"), QStringLiteral("file"));
    file.insert(QStringLiteral("clip"), QStringLiteral("A"));

    BatchJobStore store(QStringLiteral("unused"));
    QString error;
    ASSERT_TRUE(store.add(makeJob(QStringLiteral("q"), QStringLiteral("C:/c/A")), 1, &error));
    QueuedJob *q = store.find(QStringLiteral("q"));
    ASSERT_TRUE(BatchJobStore::applyEvent(q, file));
    ASSERT_TRUE(BatchJobStore::applyEvent(q, frameEvent(1, 1, 100)));
    ASSERT_EQ(1, (int)q->framesDone);
    ASSERT_TRUE(BatchJobStore::applyEvent(q, fail(0.0)));
    ASSERT_EQ(0, (int)q->framesDone);
    q->state = QueuedJobState::Failed;
    ASSERT_EQ(0, (int)BatchJobStore::cumulativeFramesDone(store.jobs()));

    ASSERT_TRUE(store.add(makeJob(QStringLiteral("p"), QStringLiteral("C:/c/A")), 10, &error));
    q = store.find(QStringLiteral("p"));
    ASSERT_TRUE(BatchJobStore::applyEvent(q, file));
    ASSERT_TRUE(BatchJobStore::applyEvent(q, frameEvent(5, 10, 100)));
    ASSERT_TRUE(BatchJobStore::applyEvent(q, fail(3.0)));
    ASSERT_EQ(3, (int)q->framesDone);

    ASSERT_TRUE(store.add(makeJob(QStringLiteral("r"), QStringLiteral("C:/c/A")), 10, &error));
    q = store.find(QStringLiteral("r"));
    ASSERT_TRUE(BatchJobStore::applyEvent(q, file));
    QJsonObject resume;
    resume.insert(QStringLiteral("event"), QStringLiteral("resume"));
    resume.insert(QStringLiteral("credit"), 4.0);
    ASSERT_TRUE(BatchJobStore::applyEvent(q, resume));
    ASSERT_TRUE(BatchJobStore::applyEvent(q, frameEvent(2, 6, 100)));
    ASSERT_EQ(6, (int)q->framesDone);
    ASSERT_TRUE(BatchJobStore::applyEvent(q, fail(1.0)));
    ASSERT_EQ(5, (int)q->framesDone);
}

/* sol r6 A4 sibling: an entry that cannot be read is dropped from the list but written back verbatim, so a save
 * never erases it. */
TEST(BatchJobStore, AnUnreadableEntrySurvivesASave)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    BatchJobStore disk(dir.path());
    {
        QFile file(disk.queueFilePath());
        ASSERT_TRUE(file.open(QIODevice::WriteOnly));
        file.write("{\"schema\":\"mlvapp.batch-queue/1\",\"jobs\":["
                   "{\"job\":{\"id\":\"keepme\",\"clips\":\"not a list\"},\"state\":\"paused\"},"
                   "7,"
                   "{\"job\":{\"id\":\"ok\",\"clips\":[\"C:/c/B\"],\"output\":\"D:/out\"}}]}");
    }
    QString error;
    ASSERT_TRUE(disk.load(&error));
    ASSERT_EQ(1, disk.count());
    ASSERT_TRUE(disk.save(&error));
    QByteArray bytes;
    {
        /* closed before the next save: Windows refuses to replace a file that is still open */
        QFile back(disk.queueFilePath());
        ASSERT_TRUE(back.open(QIODevice::ReadOnly));
        bytes = back.readAll();
    }
    ASSERT_TRUE(bytes.contains("keepme"));
    ASSERT_TRUE(bytes.contains("not a list"));
    BatchJobStore again(dir.path());
    ASSERT_TRUE(again.load(&error));
    ASSERT_EQ(1, again.count());
    ASSERT_TRUE(again.save(&error));
    QFile twice(again.queueFilePath());
    ASSERT_TRUE(twice.open(QIODevice::ReadOnly));
    ASSERT_TRUE(twice.readAll().contains("keepme"));
}
/* INAPP-BATCH-SPLIT-C-GUI-1 (sol r8b A1, the json's input with placeholder clip paths): a job of clips A and B, ten
 * frames each; B's receipt is missing, so B fails in its setup, before any FILE event. Events: file A, frame A 10/10,
 * done A exported=10, fail B exported=0. A's ten DNGs exist, so the failed job shows 10 frames done, not 0: a FAIL
 * with no FILE of its own settles a new clip, never the previous one. Sibling (skip-errors): a third clip C after
 * that keeps its own count too, and B failing after its FILE settles B alone. */
TEST(BatchJobStore, AClipThatFailsBeforeItsFileLeavesEarlierClipsTheirFrames)
{
    auto event = [](const char *kind, double exported) {
        QJsonObject o;
        o.insert(QStringLiteral("event"), QString::fromLatin1(kind));
        o.insert(QStringLiteral("clip"), QStringLiteral("A"));
        o.insert(QStringLiteral("exported"), exported);
        o.insert(QStringLiteral("skipped"), 0.0);
        return o;
    };
    QJsonObject fileA;
    fileA.insert(QStringLiteral("event"), QStringLiteral("file"));
    fileA.insert(QStringLiteral("clip"), QStringLiteral("A"));
    fileA.insert(QStringLiteral("frames"), 10.0);
    QJsonObject failB = event("fail", 0.0);
    failB.insert(QStringLiteral("clip"), QStringLiteral("B"));
    failB.insert(QStringLiteral("error"), QStringLiteral("job clip setup failed (exit 5)"));

    BatchJobStore store(QStringLiteral("unused"));
    QString error;
    BatchJob job = makeJob(QStringLiteral("ab"), QStringLiteral("C:/clips/A"));
    BatchJobClip b;
    b.path = QStringLiteral("C:/clips/B");
    b.receiptPath = QStringLiteral("C:/receipts/missing");
    job.clips << b;
    ASSERT_TRUE(store.add(job, 20, &error));
    QueuedJob *q = store.find(QStringLiteral("ab"));
    ASSERT_TRUE(BatchJobStore::applyEvent(q, fileA));
    ASSERT_TRUE(BatchJobStore::applyEvent(q, frameEvent(10, 10, 1000)));
    ASSERT_TRUE(BatchJobStore::applyEvent(q, event("done", 10.0)));
    ASSERT_EQ(10, (int)q->framesDone);
    ASSERT_TRUE(BatchJobStore::applyEvent(q, failB));
    ASSERT_EQ(10, (int)q->framesDone);
    q->state = QueuedJobState::Failed;
    ASSERT_EQ(10, (int)BatchJobStore::cumulativeFramesDone(store.jobs()));

    /* skip-errors: A done (10), B fails before its FILE (0), C exports 5 of 10 and fails after its FILE with 3 */
    BatchJob abc = makeJob(QStringLiteral("abc"), QStringLiteral("C:/clips/A"));
    abc.clips << b;
    BatchJobClip c;
    c.path = QStringLiteral("C:/clips/C");
    abc.clips << c;
    ASSERT_TRUE(store.add(abc, 30, &error));
    q = store.find(QStringLiteral("abc"));
    ASSERT_TRUE(BatchJobStore::applyEvent(q, fileA));
    ASSERT_TRUE(BatchJobStore::applyEvent(q, frameEvent(10, 10, 1000)));
    ASSERT_TRUE(BatchJobStore::applyEvent(q, event("done", 10.0)));
    ASSERT_TRUE(BatchJobStore::applyEvent(q, failB));
    QJsonObject fileC = fileA;
    fileC.insert(QStringLiteral("clip"), QStringLiteral("C"));
    ASSERT_TRUE(BatchJobStore::applyEvent(q, fileC));
    ASSERT_TRUE(BatchJobStore::applyEvent(q, frameEvent(5, 10, 2000)));
    ASSERT_EQ(15, (int)q->framesDone);
    QJsonObject failC = event("fail", 3.0);
    failC.insert(QStringLiteral("clip"), QStringLiteral("C"));
    ASSERT_TRUE(BatchJobStore::applyEvent(q, failC));
    ASSERT_EQ(13, (int)q->framesDone);
}

/* IN-APP-BATCH-GPU-EXPORT-GATE-1: non-GPU CLI switches (such as MLVAPP_CDNG_EXPORT_ASYNC_WRITER) reach the child
 * unchanged, while MLVAPP_GPU_EXPORT and MLVAPP_GPU_EXPORT_TRUSTED are strictly gated by the gpuExport flag:
 * stripped for CPU jobs (even if set in the shell) and set to 1 for verified GPU jobs. */
TEST(BatchWorkerPool, TheChildGetsTheGpuExportSwitchesOfTheApp)
{
    QProcessEnvironment base;
    base.insert(QStringLiteral("MLVAPP_GPU_EXPORT"), QStringLiteral("1"));
    base.insert(QStringLiteral("MLVAPP_GPU_EXPORT_TRUSTED"), QStringLiteral("1"));
    base.insert(QStringLiteral("MLVAPP_CDNG_EXPORT_ASYNC_WRITER"), QStringLiteral("1"));

    const QProcessEnvironment cpuEnv = BatchWorkerPool::childEnvironment(base, false);
    ASSERT_TRUE(!cpuEnv.contains(QStringLiteral("MLVAPP_GPU_EXPORT")));
    ASSERT_TRUE(!cpuEnv.contains(QStringLiteral("MLVAPP_GPU_EXPORT_TRUSTED")));
    ASSERT_TRUE(cpuEnv.value(QStringLiteral("MLVAPP_CDNG_EXPORT_ASYNC_WRITER")) == QStringLiteral("1"));

    const QProcessEnvironment gpuEnv = BatchWorkerPool::childEnvironment(QProcessEnvironment(), true);
    ASSERT_TRUE(gpuEnv.value(QStringLiteral("MLVAPP_GPU_EXPORT")) == QStringLiteral("1"));
    ASSERT_TRUE(gpuEnv.value(QStringLiteral("MLVAPP_GPU_EXPORT_TRUSTED")) == QStringLiteral("1"));

    ASSERT_TRUE(BatchWorkerPool::childArguments(QStringLiteral("C:/q/job.json"))
                == (QStringList() << QStringLiteral("--batch") << QStringLiteral("--job") << QStringLiteral("C:/q/job.json")
                                  << QStringLiteral("--progress-json")));
}

/* INAPP-BATCH-SPLIT-C-GUI-1 r5 (adversary f8b017a7 A1, the json's input with placeholder clip paths): a skip-errors
 * job of clips "1" (receipt missing) and B, one frame each. The child says FAIL clip=1 exported=0 before any FILE,
 * then FILE B, FRAME B 1/1, and crashes before B's frame is committed. The leading FAIL's clip and B's first
 * occurrence must never share a key: B is not settled, so the crash drops it back to 0 and the job reads 0, not 1. */
TEST(BatchJobStore, ALeadingSetupFailureNeverSettlesTheNextClip)
{
    BatchJobStore store(QStringLiteral("unused"));
    QString error;
    BatchJob job = makeJob(QStringLiteral("ab"), QStringLiteral("C:/clips/1"));
    job.clips[0].outputName = QStringLiteral("1");
    job.clips[0].receiptPath = QStringLiteral("C:/receipts/missing");
    BatchJobClip b;
    b.path = QStringLiteral("C:/clips/B");
    b.outputName = QStringLiteral("B");
    job.clips << b;
    ASSERT_TRUE(store.add(job, 2, &error));
    QueuedJob *q = store.find(QStringLiteral("ab"));
    q->state = QueuedJobState::Running;
    QJsonObject fail;
    fail.insert(QStringLiteral("event"), QStringLiteral("fail"));
    fail.insert(QStringLiteral("clip"), QStringLiteral("1"));
    fail.insert(QStringLiteral("error"), QStringLiteral("job clip setup failed (exit 5)"));
    fail.insert(QStringLiteral("exported"), 0.0);
    QJsonObject file;
    file.insert(QStringLiteral("event"), QStringLiteral("file"));
    file.insert(QStringLiteral("clip"), QStringLiteral("B"));
    file.insert(QStringLiteral("frames"), 1.0);
    QJsonObject frame = frameEvent(1, 1, 100);
    frame.insert(QStringLiteral("clip"), QStringLiteral("B"));
    ASSERT_TRUE(BatchJobStore::applyEvent(q, fail));
    ASSERT_TRUE(BatchJobStore::applyEvent(q, file));
    ASSERT_TRUE(BatchJobStore::applyEvent(q, frame));
    ASSERT_EQ(1, (int)q->framesDone);
    BatchJobStore::settleUncommitted(q);
    ASSERT_EQ(0, (int)q->framesDone);
    q->state = QueuedJobState::Failed;
    ASSERT_EQ(0, (int)BatchJobStore::cumulativeFramesDone(store.jobs()));
}

#ifdef Q_OS_WIN
/* INAPP-BATCH-SPLIT-C-GUI-1 r5 (adversary 09c50a6c A2, the json's input): a window starts a long batch child, and
 * then only the window is terminated abruptly (no destructor runs). The child must die with it, or a reopened queue
 * (whose lock died with the window) would start a second worker on the same output. The window is this test
 * executable in --batch-pool-holder mode (test_main.cpp); its child is this executable again, which only sleeps. */
TEST(BatchWorkerPool, AChildDiesWithTheWindowThatStartedIt)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString exe = QCoreApplication::applicationFilePath();
    QProcess holder;
    holder.setProgram(exe);
    holder.setArguments(QStringList() << QStringLiteral("--batch-pool-holder") << dir.path());
    holder.start();
    ASSERT_TRUE(holder.waitForStarted(30000));
    QByteArray out;
    QElapsedTimer timer;
    timer.start();
    while (!out.contains("HOLDING") && timer.elapsed() < 60000 && holder.state() == QProcess::Running)
    {
        holder.waitForReadyRead(500);
        out += holder.readAllStandardOutput();
    }
    ASSERT_TRUE(out.contains("HOLDING"));

    const DWORD holderPid = static_cast<DWORD>(holder.processId());
    const QString exeName = QFileInfo(exe).fileName();
    DWORD childPid = 0;
    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    ASSERT_TRUE(snapshot != INVALID_HANDLE_VALUE);
    PROCESSENTRY32W entry;
    entry.dwSize = sizeof(entry);
    for (BOOL ok = Process32FirstW(snapshot, &entry); ok; ok = Process32NextW(snapshot, &entry))
    {
        if (entry.th32ParentProcessID == holderPid
         && QString::fromWCharArray(entry.szExeFile).compare(exeName, Qt::CaseInsensitive) == 0)
            childPid = entry.th32ProcessID;
    }
    CloseHandle(snapshot);
    ASSERT_TRUE(childPid != 0);
    HANDLE child = OpenProcess(SYNCHRONIZE | PROCESS_TERMINATE, FALSE, childPid);
    ASSERT_TRUE(child != nullptr);

    holder.kill(); /* TerminateProcess: the window ends with no destructor and no cleanup */
    holder.waitForFinished(10000);
    const DWORD waited = WaitForSingleObject(child, 10000);
    if (waited != WAIT_OBJECT_0) TerminateProcess(child, 1); /* never leave the RED case's orphan running */
    CloseHandle(child);
    ASSERT_TRUE(waited == WAIT_OBJECT_0);
}

/* INAPP-BATCH-SPLIT-C-GUI-1 r6 (adversary b5b3d699 A3): a rendered export is a child with an encoder of its own. Stopping
 * the job (pause or cancel) ends both, and the job's slot is free only once both are gone, so the next job never starts
 * beside an encoder that still writes. The child is this executable in "tree" mode (test_main.cpp). */
TEST(BatchWorkerPool, StoppingAJobEndsItsEncoderBeforeTheSlotIsFree)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString jobFile = QDir(dir.path()).filePath(QStringLiteral("job.json"));
    {
        QFile file(jobFile);
        ASSERT_TRUE(file.open(QIODevice::WriteOnly));
        file.write("{}");
    }
    qputenv("MLVAPP_TEST_BATCH_SLEEPER", "tree");
    qputenv("MLVAPP_TEST_BATCH_EXE", QCoreApplication::applicationFilePath().toLocal8Bit());
    BatchWorkerPool pool;
    DWORD encoderPid = 0;
    bool finished = false;
    bool stoppedFlag = false;
    QObject::connect(&pool, &BatchWorkerPool::jobEvent, [&](const QString &, const QJsonObject &event) {
        if (event.value(QStringLiteral("event")).toString() == QStringLiteral("encoder"))
            encoderPid = static_cast<DWORD>(event.value(QStringLiteral("pid")).toDouble());
    });
    QObject::connect(&pool, &BatchWorkerPool::jobFinished, [&](const QString &, int, bool stopped) {
        finished = true;
        stoppedFlag = stopped;
    });
    QString error;
    const bool started = pool.start(QStringLiteral("tree"), jobFile, &error);
    qunsetenv("MLVAPP_TEST_BATCH_SLEEPER");
    qunsetenv("MLVAPP_TEST_BATCH_EXE");
    ASSERT_TRUE(started);
    QElapsedTimer timer;
    timer.start();
    while (!encoderPid && !finished && timer.elapsed() < 60000)
        QCoreApplication::processEvents(QEventLoop::WaitForMoreEvents | QEventLoop::AllEvents, 100);
    ASSERT_TRUE(encoderPid != 0);
    HANDLE encoder = OpenProcess(SYNCHRONIZE | PROCESS_TERMINATE, FALSE, encoderPid);
    ASSERT_TRUE(encoder != nullptr);

    pool.stop(QStringLiteral("tree"));
    timer.restart();
    while (!finished && timer.elapsed() < 30000) QCoreApplication::processEvents(QEventLoop::AllEvents, 50);
    const DWORD waited = WaitForSingleObject(encoder, 0); /* gone at the moment the slot was given back */
    if (waited != WAIT_OBJECT_0) TerminateProcess(encoder, 1); /* never leave the RED case's orphan running */
    CloseHandle(encoder);
    ASSERT_TRUE(finished);
    ASSERT_TRUE(stoppedFlag);
    ASSERT_TRUE(waited == WAIT_OBJECT_0);
    ASSERT_TRUE(pool.hasFreeSlot());
}
#endif

/* INAPP-BATCH-SPLIT-C-GUI-1 (adversary df68a662 A1, the json's input with a placeholder clip path): one paused CDNG
 * job with no estimate (estimateTotal 0, framesTotal 0, resume on) whose 100 DNGs are all on disk. The child says
 * FILE A frames=100, RESUME A already_complete existing=100, DONE A exported=0 skipped=100, and exits 0. DONE settles
 * the clip at 100 and the job's totals follow at once (not only on a FRAME event), so the Done row and the
 * frame-weighted Batch bar both read 100/100. Sibling: a FAIL also refreshes the total, not only the frames done. */
TEST(BatchJobStore, ADoneEventRefreshesTheJobTotals)
{
    BatchJobStore store(QStringLiteral("unused"));
    QString error;
    BatchJob job = makeJob(QStringLiteral("done"), QStringLiteral("C:/clips/A"));
    job.resume = true;
    ASSERT_TRUE(store.add(job, 0, &error));
    QueuedJob *q = store.find(QStringLiteral("done"));
    q->state = QueuedJobState::Running;
    QJsonObject file;
    file.insert(QStringLiteral("event"), QStringLiteral("file"));
    file.insert(QStringLiteral("clip"), QStringLiteral("A"));
    file.insert(QStringLiteral("frames"), 100.0);
    QJsonObject resume;
    resume.insert(QStringLiteral("event"), QStringLiteral("resume"));
    resume.insert(QStringLiteral("clip"), QStringLiteral("A"));
    resume.insert(QStringLiteral("state"), QStringLiteral("already_complete"));
    resume.insert(QStringLiteral("existing"), 100.0);
    resume.insert(QStringLiteral("highestSuffix"), 99.0);
    QJsonObject done;
    done.insert(QStringLiteral("event"), QStringLiteral("done"));
    done.insert(QStringLiteral("clip"), QStringLiteral("A"));
    done.insert(QStringLiteral("exported"), 0.0);
    done.insert(QStringLiteral("skipped"), 100.0);
    done.insert(QStringLiteral("elapsed"), 0.0);
    ASSERT_TRUE(BatchJobStore::applyEvent(q, file));
    ASSERT_TRUE(BatchJobStore::applyEvent(q, resume));
    ASSERT_TRUE(BatchJobStore::applyEvent(q, done));
    ASSERT_EQ(100, (int)q->framesDone);
    ASSERT_EQ(100, (int)q->framesTotal);
    q->state = QueuedJobState::Done;
    ASSERT_EQ(100, (int)BatchJobStore::cumulativeFramesDone(store.jobs()));
    ASSERT_EQ(100, (int)BatchJobStore::cumulativeFramesTotal(store.jobs()));
    ASSERT_NEAR(1.0, BatchJobStore::cumulativeFraction(store.jobs()), 1e-12);

    /* sibling: no estimate, FILE then FAIL with 7 committed and no FRAME event: 7 done and the total is not 0 */
    BatchJob other = makeJob(QStringLiteral("fail"), QStringLiteral("C:/clips/B"));
    ASSERT_TRUE(store.add(other, 0, &error));
    q = store.find(QStringLiteral("fail"));
    ASSERT_TRUE(BatchJobStore::applyEvent(q, file));
    QJsonObject fail;
    fail.insert(QStringLiteral("event"), QStringLiteral("fail"));
    fail.insert(QStringLiteral("clip"), QStringLiteral("B"));
    fail.insert(QStringLiteral("error"), QStringLiteral("disk full"));
    fail.insert(QStringLiteral("exported"), 7.0);
    fail.insert(QStringLiteral("skipped"), 0.0);
    ASSERT_TRUE(BatchJobStore::applyEvent(q, fail));
    ASSERT_EQ(7, (int)q->framesDone);
    ASSERT_TRUE(q->framesTotal >= 7);
}

/* ---- INAPP-BATCH-GUI-HARDENING-1 r1 (PR #970 r16 items 6, 10, 7, 8 = sol S5, S9, S6, S7) ---- */

namespace {

QByteArray queueText(const QList<QByteArray> &entries)
{
    QByteArray text("{\"schema\":\"mlvapp.batch-queue/1\",\"jobs\":[");
    for (int i = 0; i < entries.size(); ++i)
    {
        if (i) text += ',';
        text += entries.at(i);
    }
    text += "]}";
    return text;
}

bool writeBytes(const QString &path, const QByteArray &bytes)
{
    QFile file(path);
    if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate)) return false;
    return file.write(bytes) == bytes.size();
}

QByteArray readBytes(const QString &path)
{
    /* closed before the next save: Windows refuses to replace a file that is still open */
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) return QByteArray();
    return file.readAll();
}

QByteArray entryText(const QByteArray &id, const QByteArray &fields)
{
    QByteArray e("{\"job\":{\"id\":\"");
    e += id;
    e += "\",\"clips\":[\"C:/clips/A\"],\"output\":\"D:/out\"}";
    if (!fields.isEmpty())
    {
        e += ',';
        e += fields;
    }
    e += '}';
    return e;
}

/* The saved file holds this entry's TEXT byte for byte (the reader kept it verbatim). r2 (sol B2): never compared
 * through QJsonDocument, which rounds a number past 2^53 on both sides and so cannot see a value the save changed. */
bool savedHoldsVerbatim(const QByteArray &savedBytes, const QByteArray &entry)
{
    return savedBytes.contains(entry);
}

QJsonObject batchEvent(const char *kind, const char *clip)
{
    QJsonObject o;
    o.insert(QStringLiteral("event"), QString::fromLatin1(kind));
    o.insert(QStringLiteral("clip"), QString::fromLatin1(clip));
    return o;
}

QJsonObject settleEvent(const char *kind, const char *clip, double exported)
{
    QJsonObject o = batchEvent(kind, clip);
    o.insert(QStringLiteral("exported"), exported);
    o.insert(QStringLiteral("skipped"), 0.0);
    if (QByteArray(kind) == "fail") o.insert(QStringLiteral("error"), QStringLiteral("job clip setup failed (exit 5)"));
    return o;
}

QJsonObject clipFrame(const char *clip, double done, double total, double ms)
{
    QJsonObject o = batchEvent("frame", clip);
    o.insert(QStringLiteral("frame"), done);
    o.insert(QStringLiteral("total"), total);
    o.insert(QStringLiteral("ms"), ms);
    return o;
}

} // namespace

/* S5 (r16 item 6), the json's input: a queue.json with one good entry and entries this build cannot interpret: an
 * unknown state, and counts that are fractional, negative, past 2^53 or a string, and a gpuExport that is a string.
 * None of them is listed (a lenient reader turned "verifying" into Queued and cast 0.5, -1 and 2^53+2 into counts,
 * the last one undefined behaviour); each is kept verbatim, saved back unchanged, and survives a second round trip. */
TEST(BatchJobStore, AnEntryWithAnUnknownStateOrABadCountIsKeptVerbatim)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QByteArray good = entryText("ok", "\"state\":\"paused\",\"framesDone\":3,\"framesTotal\":10");
    const QList<QByteArray> bad = {
        entryText("s1", "\"state\":\"verifying\""),
        entryText("f1", "\"framesDone\":0.5"),
        entryText("f2", "\"framesDone\":-1"),
        entryText("f3", "\"framesDone\":9007199254740994"),
        entryText("f4", "\"framesDone\":\"12\""),
        entryText("g1", "\"gpuExport\":\"yes\""),
    };
    BatchJobStore disk(dir.path());
    ASSERT_TRUE(writeBytes(disk.queueFilePath(), queueText(QList<QByteArray>() << good << bad)));
    QString error;
    ASSERT_TRUE(disk.load(&error));
    ASSERT_EQ(1, disk.count());
    ASSERT_EQ(std::string("ok"), disk.at(0).job.id.toStdString());
    ASSERT_EQ(3, (int)disk.at(0).framesDone);
    ASSERT_EQ(10, (int)disk.at(0).framesTotal);
    for (const char *id : {"s1", "f1", "f2", "f3", "f4", "g1"}) ASSERT_TRUE(disk.idInUse(QString::fromLatin1(id)));
    ASSERT_TRUE(disk.save(&error));
    const QByteArray bytes = readBytes(disk.queueFilePath());
    ASSERT_TRUE(bytes.contains("verifying"));
    ASSERT_TRUE(bytes.contains("9007199254740994"));
    const QJsonArray saved = QJsonDocument::fromJson(bytes).object().value(QStringLiteral("jobs")).toArray();
    ASSERT_EQ(7, (int)saved.size());
    for (const QByteArray &entry : bad) ASSERT_TRUE(savedHoldsVerbatim(bytes, entry));

    BatchJobStore again(dir.path());
    ASSERT_TRUE(again.load(&error));
    ASSERT_EQ(1, again.count());
    ASSERT_TRUE(again.save(&error));
    const QByteArray twice = readBytes(again.queueFilePath());
    for (const QByteArray &entry : bad) ASSERT_TRUE(savedHoldsVerbatim(twice, entry));
}

/* S5 property test (FIX-ROUND-CLASS-SWEEP-1 item 4): entries generated over value classes for every field the reader
 * takes, written as JSON TEXT, are each either listed with exactly the oracle's values or kept verbatim, as an
 * independent oracle that follows the rule decides. The oracle never asks Qt: every case carries its own verdict.
 *   state: absent (Queued) or one of six exact strings, else kept;
 *   framesDone, framesTotal, estimateTotal: absent (0; estimateTotal defaults to framesTotal) or an integral number
 *     in [0, 2^53], else kept;
 *   exitCode: absent (-1) or an integral number in the int range, else kept;
 *   outputClaimed, gpuExport: absent (false) or a bool, else kept;  message: absent ("") or a string, else kept. */
TEST(BatchJobStore, TheQueueEntryReaderMatchesAnExactOracle)
{
    struct Case { const char *text; bool ok; qint64 value; const char *str; }; /* text nullptr: the key is absent */
    const QVector<Case> states = {
        {nullptr, true, int(QueuedJobState::Queued), nullptr},
        {"\"queued\"", true, int(QueuedJobState::Queued), nullptr},
        {"\"running\"", true, int(QueuedJobState::Paused), nullptr}, /* a saved running job comes back Paused */
        {"\"paused\"", true, int(QueuedJobState::Paused), nullptr},
        {"\"done\"", true, int(QueuedJobState::Done), nullptr},
        {"\"failed\"", true, int(QueuedJobState::Failed), nullptr},
        {"\"cancelled\"", true, int(QueuedJobState::Cancelled), nullptr},
        {"\"verifying\"", false, 0, nullptr},
        {"\"Queued\"", false, 0, nullptr},
        {"\"\"", false, 0, nullptr},
        {"\"done \"", false, 0, nullptr},
        {"3", false, 0, nullptr},
        {"null", false, 0, nullptr},
        {"true", false, 0, nullptr},
        {"[]", false, 0, nullptr},
        {"{}", false, 0, nullptr},
    };
    const QVector<Case> counts = {
        {nullptr, true, 0, nullptr},
        {"0", true, 0, nullptr},
        {"1", true, 1, nullptr},
        {"-0", true, 0, nullptr},
        {"12.0", true, 12, nullptr},
        {"1e2", true, 100, nullptr},
        {"9007199254740991", true, 9007199254740991LL, nullptr},
        {"9007199254740992", true, 9007199254740992LL, nullptr},
        {"-1", false, 0, nullptr},
        {"9007199254740994", false, 0, nullptr},
#if QT_VERSION >= QT_VERSION_CHECK(6, 0, 0)
        {"9007199254740993", false, 0, nullptr}, /* exact as an integer, but rounds to 2^53 as a double */
#endif
        {"18446744073709551616", false, 0, nullptr},
        {"1e300", false, 0, nullptr},
        {"0.5", false, 0, nullptr},
        {"2.5", false, 0, nullptr},
        {"-0.5", false, 0, nullptr},
        {"\"12\"", false, 0, nullptr},
        {"true", false, 0, nullptr},
        {"false", false, 0, nullptr},
        {"null", false, 0, nullptr},
        {"[]", false, 0, nullptr},
        {"[3]", false, 0, nullptr},
        {"{}", false, 0, nullptr},
    };
    const QVector<Case> exitCodes = {
        {nullptr, true, -1, nullptr},
        {"0", true, 0, nullptr},
        {"-1", true, -1, nullptr},
        {"3", true, 3, nullptr},
        {"2147483647", true, 2147483647LL, nullptr},
        {"-2147483648", true, -2147483647LL - 1, nullptr},
        {"5.0", true, 5, nullptr},
        {"2147483648", false, 0, nullptr},
        {"-2147483649", false, 0, nullptr},
        {"1.5", false, 0, nullptr},
        {"1e300", false, 0, nullptr},
        {"\"3\"", false, 0, nullptr},
        {"null", false, 0, nullptr},
        {"true", false, 0, nullptr},
        {"[]", false, 0, nullptr},
    };
    const QVector<Case> bools = {
        {nullptr, true, 0, nullptr},
        {"true", true, 1, nullptr},
        {"false", true, 0, nullptr},
        {"\"yes\"", false, 0, nullptr},
        {"\"true\"", false, 0, nullptr},
        {"1", false, 0, nullptr},
        {"0", false, 0, nullptr},
        {"null", false, 0, nullptr},
        {"[]", false, 0, nullptr},
        {"{}", false, 0, nullptr},
    };
    const QVector<Case> messages = {
        {nullptr, true, 0, ""},
        {"\"hi\"", true, 0, "hi"},
        {"\"\"", true, 0, ""},
        {"\"exit 5: receipt\"", true, 0, "exit 5: receipt"},
        {"5", false, 0, nullptr},
        {"null", false, 0, nullptr},
        {"true", false, 0, nullptr},
        {"[]", false, 0, nullptr},
        {"{}", false, 0, nullptr},
    };
    /* field order: state, framesDone, framesTotal, estimateTotal, exitCode, outputClaimed, gpuExport, message */
    const char *keys[8] = {"state", "framesDone", "framesTotal", "estimateTotal", "exitCode", "outputClaimed",
                           "gpuExport", "message"};
    const QVector<Case> *tables[8] = {&states, &counts, &counts, &counts, &exitCodes, &bools, &bools, &messages};

    QVector<QVector<int>> picks;
    /* every case of every field, the others absent */
    for (int f = 0; f < 8; ++f)
        for (int c = 0; c < tables[f]->size(); ++c)
        {
            QVector<int> p(8, 0);
            p[f] = c;
            picks << p;
        }
    /* mixed entries: a fixed-seed LCG, so a failure reproduces */
    quint32 seed = 0x5eed1234u;
    auto next = [&seed](int n) { seed = seed * 1664525u + 1013904223u; return int((seed >> 8) % quint32(n)); };
    for (int i = 0; i < 400; ++i)
    {
        QVector<int> p(8, 0);
        for (int f = 0; f < 8; ++f)
        {
            /* mostly valid cases, so whole valid entries with many keys present are common */
            const int roll = next(4);
            int c = next(tables[f]->size());
            if (roll != 0)
                for (int tries = 0; tries < 8 && !tables[f]->at(c).ok; ++tries) c = next(tables[f]->size());
            p[f] = c;
        }
        picks << p;
    }

    QList<QByteArray> entries;
    for (int i = 0; i < picks.size(); ++i)
    {
        QByteArray fields;
        for (int f = 0; f < 8; ++f)
        {
            const Case &c = tables[f]->at(picks[i][f]);
            if (!c.text) continue;
            if (!fields.isEmpty()) fields += ',';
            fields += '"';
            fields += keys[f];
            fields += "\":";
            fields += c.text;
        }
        entries << entryText("e" + QByteArray::number(i), fields);
    }

    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    BatchJobStore store(dir.path());
    ASSERT_TRUE(writeBytes(store.queueFilePath(), queueText(entries)));
    QString error;
    ASSERT_TRUE(store.load(&error));
    ASSERT_TRUE(store.save(&error));
    const QByteArray savedBytes = readBytes(store.queueFilePath());
    const QJsonArray saved = QJsonDocument::fromJson(savedBytes).object().value(QStringLiteral("jobs")).toArray();

    std::string mismatches;
    int mismatchCount = 0;
    int listedExpected = 0;
    auto note = [&](int i, const std::string &what) {
        if (++mismatchCount <= 25) mismatches += "e" + std::to_string(i) + ": " + what + "\n";
    };
    for (int i = 0; i < picks.size(); ++i)
    {
        bool ok = true;
        for (int f = 0; f < 8; ++f) ok = ok && tables[f]->at(picks[i][f]).ok;
        const QString id = QStringLiteral("e%1").arg(i);
        const int index = store.indexOf(id);
        if (!ok)
        {
            if (index >= 0) note(i, "listed, but the oracle keeps it verbatim: " + entries.at(i).toStdString());
            else if (!savedHoldsVerbatim(savedBytes, entries.at(i))) note(i, "not saved back verbatim");
            else if (!store.idInUse(id)) note(i, "its id is not reserved");
            continue;
        }
        ++listedExpected;
        if (index < 0)
        {
            note(i, "kept, but the oracle lists it: " + entries.at(i).toStdString());
            continue;
        }
        const QueuedJob &q = store.at(index);
        const Case &state = states.at(picks[i][0]);
        const qint64 done = counts.at(picks[i][1]).value;
        const qint64 total = counts.at(picks[i][2]).value;
        const Case &estimate = counts.at(picks[i][3]);
        const qint64 expectEstimate = estimate.text ? estimate.value : total;
        const bool wasRunning = state.text && QByteArray(state.text) == "\"running\"";
        const bool claimed = bools.at(picks[i][5]).value != 0 || done > 0 || wasRunning;
        if (int(q.state) != int(state.value)) note(i, "state");
        if (q.framesDone != done) note(i, "framesDone=" + std::to_string(q.framesDone));
        if (q.framesTotal != total) note(i, "framesTotal=" + std::to_string(q.framesTotal));
        if (q.estimateTotal != expectEstimate) note(i, "estimateTotal=" + std::to_string(q.estimateTotal));
        if (qint64(q.exitCode) != exitCodes.at(picks[i][4]).value) note(i, "exitCode=" + std::to_string(q.exitCode));
        if (q.outputClaimed != claimed) note(i, "outputClaimed");
        if (q.gpuExport != (bools.at(picks[i][6]).value != 0)) note(i, "gpuExport");
        if (q.message.toStdString() != std::string(messages.at(picks[i][7]).str)) note(i, "message");
    }
    if (store.count() != listedExpected)
        note(-1, "listed " + std::to_string(store.count()) + ", oracle " + std::to_string(listedExpected));
    ASSERT_EQ(std::string(), mismatchCount ? std::to_string(mismatchCount) + " mismatches\n" + mismatches : std::string());
    ASSERT_EQ((int)picks.size(), (int)saved.size());
}

/* S9 (r16 item 10): a queue.json that exists but is not a regular file is refused before it is opened, with a typed
 * error. On Windows the case is a folder named queue.json. The FIFO case (open() would block on it) and the symlink
 * case (a link to a regular file still loads: the link policy is unchanged) build only under Q_OS_UNIX; the Windows
 * host that runs this suite does not run them. */
TEST(BatchJobStore, AQueueFileThatIsNotARegularFileIsRefusedBeforeItIsOpened)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    BatchJobStore store(dir.path());
    ASSERT_TRUE(QDir(dir.path()).mkdir(QStringLiteral("queue.json")));
    QString error;
    ASSERT_TRUE(!store.load(&error));
    ASSERT_TRUE(error.contains(QStringLiteral("is not a regular file")));
    ASSERT_EQ(0, store.count());
#ifdef Q_OS_UNIX
    QTemporaryDir fifoDir;
    ASSERT_TRUE(fifoDir.isValid());
    BatchJobStore fifo(fifoDir.path());
    ASSERT_EQ(0, ::mkfifo(QFile::encodeName(fifo.queueFilePath()).constData(), 0600));
    error.clear();
    ASSERT_TRUE(!fifo.load(&error)); /* returns: a reader that opened the FIFO would block here with no writer */
    ASSERT_TRUE(error.contains(QStringLiteral("is not a regular file")));

    QTemporaryDir linkDir;
    ASSERT_TRUE(linkDir.isValid());
    BatchJobStore linked(linkDir.path());
    const QString target = QDir(linkDir.path()).filePath(QStringLiteral("real-queue.json"));
    ASSERT_TRUE(writeBytes(target, queueText(QList<QByteArray>() << entryText("ok", QByteArray()))));
    ASSERT_TRUE(QFile::link(target, linked.queueFilePath()));
    ASSERT_TRUE(linked.load(&error));
    ASSERT_EQ(1, linked.count());
#endif
}

/* S6 (r16 item 7): a clip a DONE or FAIL settled is seen even when it has no total of its own, and it counts at its
 * settled frames. (a) estimate 200 over two clips: A fails in its setup (exported=0, before any FILE), B exports 100 of
 * 100: the total is 100, not 200 (A gave up its estimate share). (b) estimate 20: A reaches 5 of 10 and fails with 3
 * committed: the total is 13 (3 plus B's share 10), not 20 (A gave up its unwritten remainder). */
TEST(BatchJobStore, ASettledClipWithoutATotalGivesUpItsEstimateShare)
{
    BatchJobStore store(QStringLiteral("unused"));
    QString error;
    BatchJob ab = makeJob(QStringLiteral("ab"), QStringLiteral("C:/clips/A"));
    BatchJobClip b;
    b.path = QStringLiteral("C:/clips/B");
    ab.clips << b;
    ASSERT_TRUE(store.add(ab, 200, &error));
    QueuedJob *q = store.find(QStringLiteral("ab"));
    q->state = QueuedJobState::Running;
    ASSERT_TRUE(BatchJobStore::applyEvent(q, settleEvent("fail", "A", 0.0)));
    ASSERT_TRUE(BatchJobStore::applyEvent(q, batchEvent("file", "B")));
    ASSERT_TRUE(BatchJobStore::applyEvent(q, clipFrame("B", 100, 100, 1000)));
    ASSERT_TRUE(BatchJobStore::applyEvent(q, settleEvent("done", "B", 100.0)));
    ASSERT_EQ(100, (int)q->framesDone);
    ASSERT_EQ(100, (int)q->framesTotal);

    BatchJob ab2 = ab;
    ab2.id = QStringLiteral("ab2");
    ASSERT_TRUE(store.add(ab2, 20, &error));
    q = store.find(QStringLiteral("ab2"));
    q->state = QueuedJobState::Running;
    ASSERT_TRUE(BatchJobStore::applyEvent(q, batchEvent("file", "A")));
    ASSERT_TRUE(BatchJobStore::applyEvent(q, clipFrame("A", 5, 10, 1000)));
    ASSERT_EQ(20, (int)q->framesTotal); /* A open at its own total 10, B's share 10: unchanged by this round */
    ASSERT_TRUE(BatchJobStore::applyEvent(q, settleEvent("fail", "A", 3.0)));
    ASSERT_EQ(3, (int)q->framesDone);
    ASSERT_EQ(13, (int)q->framesTotal);
}

/* S7 (r16 item 8): every DONE or FAIL that arrives with no clip open is a clip of its own. A job exports clip A twice
 * (output names A1 and A2) and then B, estimate 30; both exports of A fail in their setup before any FILE, then B
 * exports 10 of 10. The two failures are two clips, each settled at 0, so the total is 10. Keyed by name they were one
 * clip, and the second export's estimate share stayed: 20 (with or without S6, so this row proves S7 alone). */
TEST(BatchJobStore, EachSetupFailureBeforeAnyFileIsItsOwnClip)
{
    BatchJobStore store(QStringLiteral("unused"));
    QString error;
    BatchJob job = makeJob(QStringLiteral("aab"), QStringLiteral("C:/clips/A"));
    job.clips[0].outputName = QStringLiteral("A1");
    BatchJobClip a2;
    a2.path = QStringLiteral("C:/clips/A");
    a2.outputName = QStringLiteral("A2");
    job.clips << a2;
    BatchJobClip b;
    b.path = QStringLiteral("C:/clips/B");
    job.clips << b;
    ASSERT_TRUE(store.add(job, 30, &error));
    QueuedJob *q = store.find(QStringLiteral("aab"));
    q->state = QueuedJobState::Running;
    ASSERT_TRUE(BatchJobStore::applyEvent(q, settleEvent("fail", "A", 0.0)));
    ASSERT_TRUE(BatchJobStore::applyEvent(q, settleEvent("fail", "A", 0.0)));
    ASSERT_TRUE(BatchJobStore::applyEvent(q, batchEvent("file", "B")));
    ASSERT_TRUE(BatchJobStore::applyEvent(q, clipFrame("B", 10, 10, 1000)));
    ASSERT_TRUE(BatchJobStore::applyEvent(q, settleEvent("done", "B", 10.0)));
    ASSERT_EQ(10, (int)q->framesDone);
    ASSERT_EQ(10, (int)q->framesTotal);
}

/* ---- INAPP-BATCH-GUI-HARDENING-1 r2 (sol r1 B1, B2, B4, B5 on cb0774a5) ---- */

/* B1: Qt parses a JSON number into a double, so a literal that is NOT a whole number but rounds to one
 * (1.00000000000000001, 2147483647.00000001, 9007199254740992.1) read as an integer and was listed. Each is kept
 * verbatim, and the save writes its own text back. */
TEST(BatchJobStore, AFractionalCountThatRoundsToAWholeNumberIsKeptVerbatim)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QList<QByteArray> bad = {
        entryText("t1", "\"framesTotal\":1.00000000000000001"),
        entryText("d1", "\"framesDone\":9007199254740992.1"),
        entryText("e1", "\"estimateTotal\":9007199254740992.1"),
        entryText("x1", "\"exitCode\":2147483647.00000001"),
        entryText("x2", "\"exitCode\":-2147483648.0000000001"),
        entryText("t2", "\"framesTotal\":100000000000000000001e-20"),
    };
    BatchJobStore store(dir.path());
    ASSERT_TRUE(writeBytes(store.queueFilePath(), queueText(bad)));
    QString error;
    ASSERT_TRUE(store.load(&error));
    ASSERT_EQ(0, store.count());
    ASSERT_TRUE(store.save(&error));
    const QByteArray bytes = readBytes(store.queueFilePath());
    for (const QByteArray &entry : bad) ASSERT_TRUE(savedHoldsVerbatim(bytes, entry));
}

/* B2: a kept entry is saved back as its own text, so a number Qt cannot hold exactly (a future field past 2^63, a
 * count past 2^53) is not rewritten. The reader's listed rows and the kept rows both survive a second round trip. */
TEST(BatchJobStore, AKeptEntryIsSavedBackAsItsOwnText)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QByteArray good = entryText("ok", "\"state\":\"queued\",\"framesTotal\":10");
    const QList<QByteArray> kept = {
        entryText("s1", "\"state\":\"verifying\",\"futureCounter\":9223372036854775809"),
        entryText("s2", "\"state\":\"verifying\",\"futureRatio\":0.1000000000000000055511151231257827,\"n\":-0.0e-7"),
        QByteArray("[1, 2.50, \"x\"]"),
        QByteArray("12345678901234567890123"),
    };
    BatchJobStore store(dir.path());
    ASSERT_TRUE(writeBytes(store.queueFilePath(), queueText(QList<QByteArray>() << good << kept)));
    QString error;
    ASSERT_TRUE(store.load(&error));
    ASSERT_EQ(1, store.count());
    ASSERT_TRUE(store.save(&error));
    const QByteArray once = readBytes(store.queueFilePath());
    for (const QByteArray &entry : kept) ASSERT_TRUE(savedHoldsVerbatim(once, entry));

    BatchJobStore again(dir.path());
    ASSERT_TRUE(again.load(&error));
    ASSERT_EQ(1, again.count());
    ASSERT_EQ(10, (int)again.at(0).framesTotal);
    ASSERT_TRUE(again.save(&error));
    const QByteArray twice = readBytes(again.queueFilePath());
    for (const QByteArray &entry : kept) ASSERT_TRUE(savedHoldsVerbatim(twice, entry));
}

/* B1/B2 differential test (FIX-ROUND-CLASS-SWEEP-1 item 4): numeric literals GENERATED from a known exact value, so the
 * oracle is the construction, never a parse. Each value N is written in many spellings (plain, "-", ".000", an
 * exponent that moves the decimal point, trailing zeros with a negative exponent, e/E/e+), and each spelling also with a
 * nonzero digit past the decimal point (a value that is not whole). A count field lists the entry iff the value is
 * whole and in [0, 2^53]; exitCode iff whole and in the int range. A listed entry holds exactly N; any other is kept
 * and saved back as its own text. */
TEST(BatchJobStore, NumericQueueFieldsMatchAnExactConstructionOracle)
{
    const qint64 p53 = qint64(1) << 53;
    QVector<qint64> values = {0, 1, 7, 12, 100, 1000000, 2147483647LL, 2147483648LL, -1, -2147483647LL - 1,
                              -2147483649LL, p53 - 1, p53, p53 + 1, p53 + 2, 1000000000000000LL,
                              9223372036854775807LL, -9223372036854775807LL};
    quint64 seed = 0x9e3779b97f4a7c15ull;
    auto next = [&seed]() { seed = seed * 6364136223846793005ull + 1442695040888963407ull; return seed >> 11; };
    for (int i = 0; i < 60; ++i) values << qint64(next() % quint64(p53 + 3));
    for (int i = 0; i < 20; ++i) values << qint64(next() % 4294967296ull) - 2147483648LL;

    struct Gen { QByteArray text; qint64 value; bool whole; };
    QVector<Gen> gens;
    for (qint64 n : values)
    {
        const bool neg = n < 0;
        const quint64 magnitude = neg ? quint64(-(n + 1)) + 1u : quint64(n);
        const QByteArray digits = QByteArray::number(magnitude);
        const QByteArray sign = neg ? "-" : "";
        auto add = [&](const QByteArray &t, bool whole) { gens << Gen{t, n, whole}; };
        add(sign + digits, true);
        add(sign + digits + ".000", true);
        add(sign + digits + ".0000000000000000000001", false);
        add(sign + digits + ".5", false);
        /* JSON allows no leading zero, so 0 is spelled 0e-5, and its not-whole twin 1e-5 */
        add(sign + (magnitude ? digits + "00000" : QByteArray("0")) + "e-5", true);
        add(sign + (magnitude ? digits + "00001" : QByteArray("1")) + "e-5", false);
        add(sign + (magnitude ? digits + "0000000000000000000000" : QByteArray("0")) + "E-22", true);
        add(sign + (magnitude ? digits + "0000000000000000000001" : QByteArray("1")) + "E-22", false);
        for (int p = 1; p <= digits.size() + 2; ++p)
        {
            /* digits with the decimal point moved p places left, then an exponent of p moves it back */
            QByteArray padded = digits;
            while (padded.size() <= p) padded.prepend('0');
            const QByteArray mantissa = padded.left(padded.size() - p) + "." + padded.mid(padded.size() - p);
            add(sign + mantissa + "e" + QByteArray::number(p), true);
            add(sign + mantissa + "e+" + QByteArray::number(p), true);
            add(sign + mantissa + "1E" + QByteArray::number(p), false);
        }
    }

    const char *keys[4] = {"framesDone", "framesTotal", "estimateTotal", "exitCode"};
    QList<QByteArray> entries;
    struct Expect { int key; qint64 value; bool listed; };
    QVector<Expect> expects;
    for (int g = 0; g < gens.size(); ++g)
    {
        const int k = g % 4;
        const qint64 lo = k == 3 ? -2147483647LL - 1 : 0;
        const qint64 hi = k == 3 ? 2147483647LL : p53;
        const Gen &gen = gens.at(g);
        expects << Expect{k, gen.value, gen.whole && gen.value >= lo && gen.value <= hi};
        entries << entryText("n" + QByteArray::number(g), "\"" + QByteArray(keys[k]) + "\":" + gen.text);
        /* the generator writes only JSON: a spelling Qt refuses is a bug of this test, named here */
        ASSERT_EQ(std::string(), QJsonDocument::fromJson(entries.last()).isObject() ? std::string()
                                                                                    : entries.last().toStdString());
    }

    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    BatchJobStore store(dir.path());
    ASSERT_TRUE(writeBytes(store.queueFilePath(), queueText(entries)));
    QString error;
    const bool loaded = store.load(&error);
    ASSERT_EQ(std::string(), loaded ? std::string() : error.toStdString());
    ASSERT_TRUE(store.save(&error));
    const QByteArray savedBytes = readBytes(store.queueFilePath());

    std::string mismatches;
    int mismatchCount = 0;
    auto note = [&](int g, const std::string &what) {
        if (++mismatchCount <= 25) mismatches += entries.at(g).toStdString() + ": " + what + "\n";
    };
    for (int g = 0; g < gens.size(); ++g)
    {
        const int index = store.indexOf(QStringLiteral("n%1").arg(g));
        const Expect &e = expects.at(g);
        if (!e.listed)
        {
            if (index >= 0) note(g, "listed, but the value is not whole or out of range");
            else if (!savedHoldsVerbatim(savedBytes, entries.at(g))) note(g, "not saved back as its own text");
            continue;
        }
        if (index < 0)
        {
            note(g, "kept, but the value is whole and in range");
            continue;
        }
        const QueuedJob &q = store.at(index);
        const qint64 got = e.key == 0 ? q.framesDone : e.key == 1 ? q.framesTotal : e.key == 2 ? q.estimateTotal
                                                                                               : qint64(q.exitCode);
        if (got != e.value) note(g, "read " + std::to_string(got) + ", exact " + std::to_string(e.value));
    }
    ASSERT_EQ(std::string(), mismatchCount ? std::to_string(mismatchCount) + " mismatches of "
                                                 + std::to_string(gens.size()) + "\n" + mismatches : std::string());
}

/* B4: the row ETA follows the remaining frames whenever the totals change, not only on a FRAME. Estimate 30 over A, B,
 * C; A runs 9/10 at 900 ms and 10/10 at 1000 ms (10 fps, 20 left: 2000 ms); DONE A 10 then B fails in its setup
 * (exported 0): 10 left, so the row and the queue both read 1000 ms. */
TEST(BatchJobStore, TheRowEtaFollowsTheTotalsASettledClipChanges)
{
    BatchJobStore store(QStringLiteral("unused"));
    QString error;
    BatchJob job = makeJob(QStringLiteral("abc"), QStringLiteral("C:/clips/A"));
    for (const char *p : {"C:/clips/B", "C:/clips/C"})
    {
        BatchJobClip c;
        c.path = QString::fromLatin1(p);
        job.clips << c;
    }
    ASSERT_TRUE(store.add(job, 30, &error));
    QueuedJob *q = store.find(QStringLiteral("abc"));
    q->state = QueuedJobState::Running;
    ASSERT_TRUE(BatchJobStore::applyEvent(q, batchEvent("file", "A")));
    ASSERT_TRUE(BatchJobStore::applyEvent(q, clipFrame("A", 9, 10, 900)));
    ASSERT_TRUE(BatchJobStore::applyEvent(q, clipFrame("A", 10, 10, 1000)));
    ASSERT_EQ(2000, (int)q->etaMs);
    ASSERT_TRUE(BatchJobStore::applyEvent(q, settleEvent("done", "A", 10.0)));
    ASSERT_EQ(2000, (int)q->etaMs);
    ASSERT_TRUE(BatchJobStore::applyEvent(q, settleEvent("fail", "B", 0.0)));
    ASSERT_EQ(10, (int)q->framesDone);
    ASSERT_EQ(20, (int)q->framesTotal);
    ASSERT_EQ(1000, (int)BatchJobStore::cumulativeEtaMs(store.jobs()));
    ASSERT_EQ(1000, (int)q->etaMs);

    /* a RESUME credit changes the totals too: estimate 20 over A and B at 10 fps on A, then B resumes with 5 on disk */
    BatchJob ab = makeJob(QStringLiteral("ab"), QStringLiteral("C:/clips/A"));
    BatchJobClip b;
    b.path = QStringLiteral("C:/clips/B");
    ab.clips << b;
    ASSERT_TRUE(store.add(ab, 20, &error));
    q = store.find(QStringLiteral("ab"));
    q->state = QueuedJobState::Running;
    ASSERT_TRUE(BatchJobStore::applyEvent(q, batchEvent("file", "A")));
    ASSERT_TRUE(BatchJobStore::applyEvent(q, clipFrame("A", 9, 10, 900)));
    ASSERT_TRUE(BatchJobStore::applyEvent(q, clipFrame("A", 10, 10, 1000)));
    ASSERT_EQ(1000, (int)q->etaMs); /* 10 left at 10 fps */
    ASSERT_TRUE(BatchJobStore::applyEvent(q, settleEvent("done", "A", 10.0)));
    ASSERT_TRUE(BatchJobStore::applyEvent(q, batchEvent("file", "B")));
    QJsonObject resume = batchEvent("resume", "B");
    resume.insert(QStringLiteral("credit"), 5.0);
    ASSERT_TRUE(BatchJobStore::applyEvent(q, resume));
    ASSERT_EQ(15, (int)q->framesDone);
    ASSERT_EQ(20, (int)q->framesTotal);
    ASSERT_EQ(500, (int)q->etaMs); /* 5 left at 10 fps */
}

/* B5: progress a clip reports before any FILE (a FRAME, a RESUME credit) settles with that clip's DONE or FAIL, as it
 * did before this card; only a DONE or FAIL with nothing pending is a clip of its own (S7). */
TEST(BatchJobStore, ProgressBeforeAnyFileSettlesWithItsOwnClip)
{
    BatchJobStore store(QStringLiteral("unused"));
    QString error;
    /* one clip, no estimate: FRAME A 5/10, DONE A exported=3: 3 of 3, never 8 of 13 */
    ASSERT_TRUE(store.add(makeJob(QStringLiteral("f"), QStringLiteral("C:/clips/A")), 0, &error));
    QueuedJob *q = store.find(QStringLiteral("f"));
    q->state = QueuedJobState::Running;
    ASSERT_TRUE(BatchJobStore::applyEvent(q, clipFrame("A", 5, 10, 1000)));
    ASSERT_TRUE(BatchJobStore::applyEvent(q, settleEvent("done", "A", 3.0)));
    ASSERT_EQ(3, (int)q->framesDone);
    ASSERT_EQ(3, (int)q->framesTotal);

    /* one clip, no estimate: RESUME A credit=4, FAIL A exported=1: settled at 5 of 5 (credit plus committed) */
    ASSERT_TRUE(store.add(makeJob(QStringLiteral("r"), QStringLiteral("C:/clips/A")), 0, &error));
    q = store.find(QStringLiteral("r"));
    q->state = QueuedJobState::Running;
    QJsonObject resume = batchEvent("resume", "A");
    resume.insert(QStringLiteral("credit"), 4.0);
    ASSERT_TRUE(BatchJobStore::applyEvent(q, resume));
    ASSERT_TRUE(BatchJobStore::applyEvent(q, settleEvent("fail", "A", 1.0)));
    ASSERT_EQ(5, (int)q->framesDone);
    ASSERT_EQ(5, (int)q->framesTotal);

    /* two clips, no estimate: A fails in its setup, then B reports FRAME 5/10 and DONE exported=3, all before any FILE:
     * B's frame never lands on A's settled key, and B settles at 3: 3 of 3 */
    BatchJob ab = makeJob(QStringLiteral("ab"), QStringLiteral("C:/clips/A"));
    BatchJobClip b;
    b.path = QStringLiteral("C:/clips/B");
    ab.clips << b;
    ASSERT_TRUE(store.add(ab, 0, &error));
    q = store.find(QStringLiteral("ab"));
    q->state = QueuedJobState::Running;
    ASSERT_TRUE(BatchJobStore::applyEvent(q, settleEvent("fail", "A", 0.0)));
    ASSERT_TRUE(BatchJobStore::applyEvent(q, clipFrame("B", 5, 10, 1000)));
    ASSERT_TRUE(BatchJobStore::applyEvent(q, settleEvent("done", "B", 3.0)));
    ASSERT_EQ(3, (int)q->framesDone);
    ASSERT_EQ(3, (int)q->framesTotal);

    /* FILE opens the clip after pre-FILE progress was settled: the next clip is its own occurrence, never the name key */
    BatchJob ab2 = ab;
    ab2.id = QStringLiteral("ab2");
    ASSERT_TRUE(store.add(ab2, 0, &error));
    q = store.find(QStringLiteral("ab2"));
    q->state = QueuedJobState::Running;
    ASSERT_TRUE(BatchJobStore::applyEvent(q, clipFrame("A", 5, 10, 1000)));
    ASSERT_TRUE(BatchJobStore::applyEvent(q, settleEvent("done", "A", 5.0)));
    ASSERT_TRUE(BatchJobStore::applyEvent(q, batchEvent("file", "B")));
    ASSERT_TRUE(BatchJobStore::applyEvent(q, clipFrame("B", 2, 4, 2000)));
    ASSERT_EQ(7, (int)q->framesDone);
    ASSERT_EQ(9, (int)q->framesTotal);
    ASSERT_TRUE(BatchJobStore::applyEvent(q, settleEvent("done", "B", 4.0)));
    ASSERT_EQ(9, (int)q->framesDone);
    ASSERT_EQ(9, (int)q->framesTotal);

    /* a stop after a pre-FILE FRAME (no DONE): the frame is provisional and drops back to 0 */
    ASSERT_TRUE(store.add(makeJob(QStringLiteral("s"), QStringLiteral("C:/clips/A")), 10, &error));
    q = store.find(QStringLiteral("s"));
    q->state = QueuedJobState::Running;
    ASSERT_TRUE(BatchJobStore::applyEvent(q, clipFrame("A", 5, 10, 1000)));
    BatchJobStore::settleUncommitted(q);
    ASSERT_EQ(0, (int)q->framesDone);
}

/* B6 (sol r1 B6): the queue file is opened by openRegularFileForRead, which decides the type on the OPENED file, so the
 * isFile() check before it is only an early message: a FIFO swapped in after that check is refused, never waited on.
 * Called here with no check before it. A regular file opens and reads; a folder is refused with the typed error. The
 * writerless-FIFO case (a blocking open() would hang this test) builds only under Q_OS_UNIX; this Windows host and the
 * hosted CI jobs do not run it. */
TEST(BatchJobStore, TheQueueFileOpenDecidesItsTypeOnTheOpenedFile)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString regular = QDir(dir.path()).filePath(QStringLiteral("queue.json"));
    ASSERT_TRUE(writeBytes(regular, QByteArray("{}")));
    QString error;
    {
        QFile file;
        ASSERT_TRUE(BatchJobStore::openRegularFileForRead(regular, &file, &error));
        ASSERT_EQ(std::string("{}"), file.readAll().toStdString());
    }
    const QString folder = QDir(dir.path()).filePath(QStringLiteral("folder.json"));
    ASSERT_TRUE(QDir().mkpath(folder));
    {
        QFile file;
        error.clear();
        ASSERT_TRUE(!BatchJobStore::openRegularFileForRead(folder, &file, &error));
        ASSERT_TRUE(error.contains(QStringLiteral("is not a regular file")));
    }
#ifdef Q_OS_UNIX
    const QString fifo = QDir(dir.path()).filePath(QStringLiteral("fifo.json"));
    ASSERT_EQ(0, ::mkfifo(QFile::encodeName(fifo).constData(), 0600));
    {
        QFile file;
        error.clear();
        ASSERT_TRUE(!BatchJobStore::openRegularFileForRead(fifo, &file, &error)); /* returns: never blocks */
        ASSERT_TRUE(error.contains(QStringLiteral("is not a regular file")));
    }
#endif
}
