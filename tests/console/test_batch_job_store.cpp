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

#include <functional>
#include <new>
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
#include <QPointer>
#include <QProcess>
#include <atomic>
#include <cstdio>
#include <memory>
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
    HANDLE encoder = nullptr;
    DWORD atRelease = WAIT_FAILED;
    QObject::connect(&pool, &BatchWorkerPool::jobEvent, [&](const QString &, const QJsonObject &event) {
        if (event.value(QStringLiteral("event")).toString() == QStringLiteral("encoder"))
            encoderPid = static_cast<DWORD>(event.value(QStringLiteral("pid")).toDouble());
    });
    QObject::connect(&pool, &BatchWorkerPool::jobFinished, [&](const QString &, int, bool stopped) {
        /* CI-FLAKE-BATCH-WORKER-POOL-STOP-ENCODER-WAIT-1 r15 (sol key r14): sampled inside the release itself, since the
         * encoder may be signaled between this signal and the check after the loop below */
        if (encoder) atRelease = WaitForSingleObject(encoder, 0);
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
    encoder = OpenProcess(SYNCHRONIZE | PROCESS_TERMINATE, FALSE, encoderPid);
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
    ASSERT_TRUE(atRelease == WAIT_OBJECT_0);
    ASSERT_TRUE(pool.hasFreeSlot());
}

/* CI-FLAKE-BATCH-WORKER-POOL-STOP-ENCODER-WAIT-1 (hosted runs 49214616812, 49186129637 at :758 above): the kernel lowers a
 * job's ActiveProcesses before the exiting process object is signaled, so a job that counts no processes can still hold
 * one that a zero-timeout wait sees running. The slot is free only once every process handle of the tree is signaled.
 * The process here is a live sleeper (this executable in --batch mode) outside any job: its count says "none active"
 * while its handle is still unsignaled, which is the race window held open. */
TEST(BatchWorkerPool, AJobThatCountsNoProcessesIsNotSettledWhileOneStillRuns)
{
    struct SleeperGuard
    {
        QProcess process;
        HANDLE handle = nullptr;
        ~SleeperGuard()
        {
            if (process.state() != QProcess::NotRunning)
            {
                process.kill();
                process.waitForFinished(30000);
            }
            if (handle) CloseHandle(handle);
        }
    } sleeper;
    QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
    env.insert(QStringLiteral("MLVAPP_TEST_BATCH_SLEEPER"), QStringLiteral("1"));
    sleeper.process.setProcessEnvironment(env);
    sleeper.process.setProgram(QCoreApplication::applicationFilePath());
    sleeper.process.setArguments(QStringList() << QStringLiteral("--batch"));
    sleeper.process.start();
    ASSERT_TRUE(sleeper.process.waitForStarted(30000));
    sleeper.handle = OpenProcess(SYNCHRONIZE, FALSE, static_cast<DWORD>(sleeper.process.processId()));
    ASSERT_TRUE(sleeper.handle != nullptr);

    const auto never = []() { return false; };
    ASSERT_TRUE(!BatchWorkerPool::treeSettled(false, QVector<void*>() << sleeper.handle, never));
    ASSERT_TRUE(!BatchWorkerPool::treeSettled(true, QVector<void*>(), never));

    sleeper.process.kill();
    ASSERT_TRUE(sleeper.process.waitForFinished(30000));
    ASSERT_TRUE(BatchWorkerPool::treeSettled(false, QVector<void*>() << sleeper.handle, never));
    /* r8 (adversary f75cc0e5 A3): a spent wait starts no handle wait, so even a signaled handle is not confirmed */
    ASSERT_TRUE(!BatchWorkerPool::treeSettled(false, QVector<void*>() << sleeper.handle, []() { return true; }));
    CloseHandle(sleeper.handle);
    sleeper.handle = nullptr;
}

namespace {

/* Holds back every callback of the process's default thread pool, which is where Qt completes a QProcess's pipe reads:
 * the pool is at its thread limit, each of its threads waits in one of these work items, and more of them are queued. Below
 * the limit nothing is held back: the pool adds a thread for a signaled wait even while items are queued. Each item says
 * that it runs long, so the pool gets to the limit in about a second (r23: 768 threads measured; without it, one thread per
 * 0.16 s). The probe shows that the hold is real: it is a thread-pool wait on an event that is already signaled, and its
 * callback does not run while the hold is on. The items give up by themselves after holdMs, so a shutdown that waits for a
 * pipe callback still ends, and expired then says so. */
struct HeldThreadPool
{
    enum { items = 3000, holdMs = 20000 };
    HANDLE release = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    HANDLE probeEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    std::atomic<int> entered{ 0 };
    std::atomic<bool> expired{ false };
    std::atomic<bool> probeRan{ false };
    PTP_WORK work = CreateThreadpoolWork(&HeldThreadPool::hold, this, nullptr);
    PTP_WAIT probe = CreateThreadpoolWait(&HeldThreadPool::ran, this, nullptr);

    static void CALLBACK hold(PTP_CALLBACK_INSTANCE instance, void *self, PTP_WORK)
    {
        HeldThreadPool *pool = static_cast<HeldThreadPool *>(self);
        CallbackMayRunLong(instance); /* its answer does not matter: at the limit it is FALSE */
        ++pool->entered;
        if (WaitForSingleObject(pool->release, holdMs) == WAIT_OBJECT_0) return;
        pool->expired = true;
        SetEvent(pool->release);
    }
    static void CALLBACK ran(PTP_CALLBACK_INSTANCE, void *self, PTP_WAIT, TP_WAIT_RESULT)
    {
        static_cast<HeldThreadPool *>(self)->probeRan = true;
    }
    /* Whether the pool is full: no thread was added for a while, items are left over, and the probe got no thread either.
     * r24 (review of c20fb4b2, A2): false too when an object is missing or the probe's event was not signaled, since a probe
     * that was never armed proves nothing. */
    bool fill()
    {
        if (!release || !probeEvent || !work || !probe)
        {
            std::printf("[ERROR] held thread pool: an event or a pool object was not created\n");
            return false;
        }
        for (int i = 0; i < items; ++i) SubmitThreadpoolWork(work);
        for (int before = -1; before != entered.load();)
        {
            before = entered.load();
            Sleep(500);
        }
        SetThreadpoolWait(probe, probeEvent, nullptr);
        const bool signaled = SetEvent(probeEvent) != FALSE;
        Sleep(500);
        std::printf("[INFO] held thread pool: threads=%d items=%d signaled=%d probe_ran=%d\n", entered.load(), items, signaled,
                    probeRan.load());
        std::fflush(stdout);
        return signaled && entered.load() < items && !probeRan;
    }
    /* r24 (A2): ends the hold. Whether the probe's callback then runs: it was armed and signaled, and only the hold kept it. */
    bool letGo()
    {
        if (!SetEvent(release)) return false;
        for (int i = 0; i < 1000 && !probeRan; ++i) Sleep(10);
        return probeRan;
    }
    ~HeldThreadPool()
    {
        if (release) SetEvent(release);
        if (work)
        {
            WaitForThreadpoolWorkCallbacks(work, FALSE);
            CloseThreadpoolWork(work);
        }
        if (probe)
        {
            SetThreadpoolWait(probe, nullptr, nullptr);
            WaitForThreadpoolWaitCallbacks(probe, TRUE);
            CloseThreadpoolWait(probe);
        }
        if (probeEvent) CloseHandle(probeEvent);
        if (release) CloseHandle(release);
    }
};

} // namespace

/* CI-FLAKE-BATCH-WORKER-POOL-STOP-ENCODER-WAIT-1 r21 (sol key r20): the worker has ended, but the callback of its output
 * pipe does not come back. Qt's waitForFinished and ~QProcess wait for that callback with no time limit, so a shutdown
 * that enters either one ends only once the callback has run. stopAndWaitAll returns while the callbacks are still held
 * back, for budgets of 100, 500 (two workers) and 3000 ms. Live workers and a real clock: what is asserted is the order
 * (it returned before the hold ended), not a duration. The first pool is stopped with nothing held back. */
TEST(BatchWorkerPool, TheShutdownWaitEndsWhileThePipeCallbacksAreHeldBack)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString jobFile = QDir(dir.path()).filePath(QStringLiteral("job.json"));
    {
        QFile file(jobFile);
        ASSERT_TRUE(file.open(QIODevice::WriteOnly));
        file.write("{}");
    }
    struct Row { bool held; int budgetMs; int workers; };
    const Row rows[] = { { false, 3000, 1 }, { true, 100, 1 }, { true, 500, 2 }, { true, 3000, 1 } };
    const int rowCount = 4;
    BatchWorkerPool pools[4];
    int lines = 0;
    int workers = 0;
    int startFailures = 0;
    qputenv("MLVAPP_TEST_BATCH_SLEEPER", "env_hold"); /* says one line, then sleeps with its pipes open */
    /* r24 (review of c20fb4b2, A3): the line names this variable, so the workers do not get the shell's */
    const bool hadCuda = qEnvironmentVariableIsSet("CUDA_VISIBLE_DEVICES");
    const QByteArray cuda = qgetenv("CUDA_VISIBLE_DEVICES");
    qunsetenv("CUDA_VISIBLE_DEVICES");
    for (int r = 0; r < rowCount; ++r)
    {
        QObject::connect(&pools[r], &BatchWorkerPool::jobEvent, [&](const QString &, const QJsonObject &) { ++lines; });
        for (int w = 0; w < rows[r].workers; ++w, ++workers)
        {
            QString error;
            if (!pools[r].start(QString::number(w), jobFile, &error)) ++startFailures;
        }
    }
    qunsetenv("MLVAPP_TEST_BATCH_SLEEPER");
    if (hadCuda) qputenv("CUDA_VISIBLE_DEVICES", cuda);
    ASSERT_EQ(0, startFailures);
    QElapsedTimer timer;
    timer.start();
    while (lines < workers && timer.elapsed() < 60000) QCoreApplication::processEvents(QEventLoop::AllEvents, 50);
    ASSERT_EQ(workers, lines);
    QList<QPointer<QProcess>> processes;
    for (BatchWorkerPool &pool : pools)
        for (QProcess *process : pool.findChildren<QProcess *>()) processes << process;
    ASSERT_EQ(workers, (int)processes.size());

    bool gone[4] = {};
    {
        std::unique_ptr<HeldThreadPool> hold;
        for (int r = 0; r < rowCount; ++r)
        {
            if (rows[r].held && !hold)
            {
                hold.reset(new HeldThreadPool);
                ASSERT_TRUE(hold->fill());
            }
            timer.restart();
            gone[r] = pools[r].stopAndWaitAll(rows[r].budgetMs);
            std::printf("[INFO] shutdown wait: held=%d budget_ms=%d workers=%d took_ms=%lld gone=%d hold_expired=%d\n", rows[r].held,
                        rows[r].budgetMs, rows[r].workers, static_cast<long long>(timer.elapsed()), gone[r], hold && hold->expired);
            std::fflush(stdout);
            ASSERT_EQ(0, pools[r].runningCount());
            ASSERT_TRUE(!hold || !hold->expired); /* it returned while the callbacks were held back */
            ASSERT_TRUE(!hold || !hold->probeRan); /* and they were: the hold was real */
        }
        ASSERT_TRUE(hold->letGo()); /* r24 (A2): and the probe was armed: its callback runs once nothing holds it back */
    }
    ASSERT_TRUE(gone[0]);
    ASSERT_TRUE(gone[3]);

    /* nothing is left behind once an event loop runs, and what a worker had said is still not reported after the stop */
    const auto left = [&]() {
        int n = 0;
        for (const QPointer<QProcess> &process : processes) n += process ? 1 : 0;
        return n;
    };
    timer.restart();
    while (left() > 0 && timer.elapsed() < 30000)
    {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 50);
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
    }
    ASSERT_EQ(0, left());
    ASSERT_EQ(workers, lines);
}
#endif

/* CI-FLAKE-BATCH-WORKER-POOL-STOP-ENCODER-WAIT-1 (adversary b44b6d63 A3, the json's input): stopAndWaitAll(3000), the
 * child's own process confirmed at 2900 ms, a tree probe starts at 2999 ms and its accounting query returns at 3025 ms.
 * The probe is told the wait is spent and starts no further step. TB-01 sweep: a three-step probe, started at every ms
 * from 2900 to 3100 in 5 ms steps, with step durations 0, 1, 10, 25, 50 and 100 ms: no step ever starts at or after the
 * 3000 ms deadline, and the tree counts as gone exactly when all three steps end before it. */
TEST(BatchWorkerPool, NoProbeStepStartsOnceTheSharedWaitIsSpent)
{
    qint64 now = 2999;
    int laterSteps = 0;
    const auto clock = [&]() { return now; };
    const bool gone = BatchWorkerPool::waitForTree(
        3000, clock,
        [&](const std::function<bool()> &spent) { now = 3025; if (spent()) return false; ++laterSteps; return true; },
        [&](int ms) { now += ms; });
    ASSERT_TRUE(!gone);
    ASSERT_EQ(0, laterSteps);

    int points = 0;
    for (qint64 start = 2900; start <= 3100; start += 5)
        for (int stepMs : { 0, 1, 10, 25, 50, 100 })
        {
            now = start;
            int lateStarts = 0;
            const bool sweptGone = BatchWorkerPool::waitForTree(
                3000, clock,
                [&](const std::function<bool()> &spent) {
                    for (int s = 0; s < 3; ++s)
                    {
                        if (spent()) return false;
                        if (now >= 3000) ++lateStarts;
                        now += stepMs;
                    }
                    return true;
                },
                [&](int ms) { now += ms; });
            ASSERT_EQ(0, lateStarts);
            ASSERT_EQ(start + 3 * stepMs < 3000, sweptGone);
            ++points;
        }
    ASSERT_EQ(41 * 6, points);
}

/* Adversary e242d87f A3 (the json's input): stopAndWaitAll(3000) and the child's own process was confirmed at 2900 ms. A
 * tree probe at 2999 ms says pending and leaves 1 ms; the 1 ms sleep resumes at 3025 ms, after the encoder signaled at
 * 3010 ms. The wait is spent: no probe starts after it, and the tree is not confirmed gone. Siblings: a probe begun in
 * time that ends late does not count, and no probe starts once the process wait spent the budget. */
TEST(BatchWorkerPool, NoTreeProbeCountsAfterTheSharedDeadline)
{
    qint64 now = 2900;
    int probes = 0;
    const auto clock = [&]() { return now; };
    typedef const std::function<bool()> &Spent;
    const bool gone = BatchWorkerPool::waitForTree(
        3000, clock, [&](Spent) { ++probes; if (probes == 1) { now = 2999; return false; } return true; },
        [&](int ms) { ASSERT_EQ(1, ms); now = 3025; });
    ASSERT_TRUE(!gone);
    ASSERT_EQ(1, probes);

    now = 2990;
    ASSERT_TRUE(!BatchWorkerPool::waitForTree(3000, clock, [&](Spent) { now = 3010; return true; }, [&](int) { now += 10; }));

    now = 3000;
    probes = 0;
    ASSERT_TRUE(!BatchWorkerPool::waitForTree(3000, clock, [&](Spent) { ++probes; return true; }, [&](int) { now += 10; }));
    ASSERT_EQ(0, probes);

    now = 0;
    ASSERT_TRUE(BatchWorkerPool::waitForTree(3000, clock, [&](Spent) { now += 5; return true; }, [&](int) { now += 10; }));
}

/* Adversary b18048d4 A2 (the json's input): stopAndWaitAll(3000), and the child's own process ended at 2900 ms. The
 * tree gets what is left of the one 3000 ms wait (100 ms), never a fresh 3000 ms of its own. */
TEST(BatchWorkerPool, TheTreeWaitSharesOneDeadlineWithTheProcessWait)
{
    ASSERT_EQ(100, BatchWorkerPool::treeWaitBudgetMs(3000, 2900));
    ASSERT_EQ(0, BatchWorkerPool::treeWaitBudgetMs(3000, 3300));
    ASSERT_EQ(3000, BatchWorkerPool::treeWaitBudgetMs(3000, 0));
}

/* r24, review of c20fb4b2, A1 (its input is the row "no handle, confirmed with the worker"): the shutdown could not open a
 * handle of its own for worker 8000, and the tree check then confirmed 8000 through the handle an earlier census held. The
 * worker's end is proven, so the shutdown answers true. Generated table over (own wait: ended, timed out, no handle) x (tree:
 * confirmed with the worker held, confirmed without it, not confirmed) x every ordered list of up to three of the pids 8000,
 * 9000, 7000. A confirmed tree that never held the worker proves nothing about it. (Timed out and confirmed cannot meet in
 * one stopAndWaitAll, whose tree wait has only what the process wait left; the rule is defined there all the same.) */
TEST(BatchWorkerPool, AConfirmedTreeProvesTheWorkersEndOnlyIfItHeldTheWorker)
{
    const char *const waitNames[] = { "ended", "timed out", "no handle" };
    const char *const treeNames[] = { "confirmed with the worker", "confirmed without the worker", "not confirmed" };
    const bool expected[3][3] = { { true, true, false }, { true, false, false }, { true, false, false } };
    const quint32 pids[] = { 8000u, 9000u, 7000u };
    int points = 0;
    int wrong[3][3] = {};
    for (int code = 0; code < 64; ++code) /* three base-4 digits: a pid, or 3 for none */
    {
        QVector<quint32> held;
        bool wellFormed = true;
        for (int k = 0, c = code; k < 3; ++k, c /= 4)
        {
            if (c % 4 == 3) continue;
            if (held.size() != k || held.contains(pids[c % 4])) wellFormed = false; /* a gap, or a pid twice */
            held << pids[c % 4];
        }
        if (!wellFormed) continue;
        for (int own = 0; own < 3; ++own)
            for (bool confirmed : { true, false })
            {
                const int tree = !confirmed ? 2 : held.contains(8000u) ? 0 : 1;
                if (BatchWorkerPool::childEnded(own == 0, confirmed, held, 8000u) != expected[own][tree]) ++wrong[own][tree];
                ++points;
            }
    }
    std::string wrongRows;
    for (int own = 0; own < 3; ++own)
        for (int tree = 0; tree < 3; ++tree)
            if (wrong[own][tree]) wrongRows += std::string("[") + waitNames[own] + ", " + treeNames[tree] + "]";
    ASSERT_EQ(std::string(), wrongRows);
    ASSERT_EQ((1 + 3 + 6 + 6) * 3 * 2, points);
}

/* r7, adversary 1159b71c A2 (the json's input): the job answers ERROR_MORE_DATA to every read, each time holding one more
 * process than the room it was given (64/65/64, 81/82/81, ...), and pid 9000, there before the first read, is in no
 * slice. The census never ended whole, so it is lost, and a lost census never confirms the tree, even with no active
 * process and every held handle signaled. Siblings: a Failed read is no census either; a Short read's pids are held
 * before the job is asked again (nothing read is dropped); a huge NumberOfAssignedProcesses asks for no more than
 * censusMaxCapacity. */
TEST(BatchWorkerPool, ACensusThatNeverEndsWholeNeverConfirmsTheTree)
{
    typedef BatchWorkerPool::CensusRead R;
    int reads = 0;
    QVector<quint32> held;
    const auto hold = [&](quint32 pid) { held.append(pid); return true; };
    const auto never = []() { return false; };
    QVector<quint32> owed;
    const bool whole = BatchWorkerPool::takeCensus(
        [&](quint32 capacity, QVector<quint32> &pids, quint32 &assigned) {
            ++reads;
            for (quint32 i = 0; i < capacity; ++i) pids.append(10000 + 4 * i);
            assigned = capacity + 1;
            return R::Short;
        },
        hold, never, owed);
    ASSERT_TRUE(!whole);
    ASSERT_EQ((int)BatchWorkerPool::censusReads, reads);
    ASSERT_TRUE(!held.contains(9000u));
    ASSERT_TRUE(!BatchWorkerPool::treeGone(true, false, false, QVector<void*>(), never));
    ASSERT_TRUE(BatchWorkerPool::treeGone(false, false, false, QVector<void*>(), never));
    ASSERT_TRUE(!BatchWorkerPool::treeGone(false, false, true, QVector<void*>(), never));

    held.clear();
    ASSERT_TRUE(!BatchWorkerPool::takeCensus(
        [](quint32, QVector<quint32> &, quint32 &) { return R::Failed; }, hold, never, owed));

    held.clear();
    reads = 0;
    ASSERT_TRUE(BatchWorkerPool::takeCensus(
        [&](quint32 capacity, QVector<quint32> &pids, quint32 &assigned) {
            ++reads;
            assigned = 65;
            if (capacity < 65)
            {
                for (quint32 i = 0; i < capacity; ++i) pids.append(10000 + 4 * i);
                return R::Short;
            }
            for (quint32 i = 0; i < 65; ++i) pids.append(10000 + 4 * i);
            return R::Whole;
        },
        hold, never, owed));
    ASSERT_EQ(2, reads);
    ASSERT_EQ(64 + 65, held.size());

    quint32 largest = 0;
    ASSERT_TRUE(!BatchWorkerPool::takeCensus(
        [&](quint32 capacity, QVector<quint32> &, quint32 &assigned) {
            largest = qMax(largest, capacity);
            assigned = 0xFFFFFFFFu;
            return R::Short;
        },
        hold, never, owed));
    ASSERT_TRUE(owed.isEmpty());
    ASSERT_TRUE(largest <= (quint32)BatchWorkerPool::censusMaxCapacity);
}

/* r7, adversary 1159b71c A1 (the json's input): stopAndWaitAll(3000), the root confirmed at 2900 ms, the census read
 * starts at 2999 ms and returns at 3025 ms listing unheld pid 9000. The wait is spent, so no hold (OpenProcess) starts,
 * and the census does not count as whole. TB-01 sweep: a census of one whole read listing n pids (n = 1, 2, 4), started
 * at every ms from 2900 to 3100 in 5 ms steps, with read durations 0, 1, 10, 25, 50 and 100 ms and hold (OpenProcess)
 * durations 0 and 5 ms: no read, no hold and no membership check ever starts at or after the 3000 ms deadline. r7
 * (adversary 2354944c A2): a hold whose OpenProcess returns after the deadline starts no membership check and answers
 * undecided, so the census is whole exactly when every pid's open returned before the deadline. */
TEST(BatchWorkerPool, NoCensusStepStartsOnceTheSharedWaitIsSpent)
{
    typedef BatchWorkerPool::CensusRead R;
    qint64 now = 2999;
    int holds = 0;
    const auto spent = [&]() { return BatchWorkerPool::treeWaitBudgetMs(3000, now) <= 0; };
    QVector<quint32> owed;
    const bool whole = BatchWorkerPool::takeCensus(
        [&](quint32, QVector<quint32> &pids, quint32 &assigned) { now = 3025; pids.append(9000); assigned = 1; return R::Whole; },
        [&](quint32) { ++holds; return true; }, spent, owed);
    ASSERT_TRUE(!whole);
    ASSERT_EQ(0, holds);

    int points = 0;
    for (qint64 start = 2900; start <= 3100; start += 5)
        for (int readMs : { 0, 1, 10, 25, 50, 100 })
            for (int holdMs : { 0, 5 })
                for (int n : { 1, 2, 4 })
                {
                    now = start;
                    int lateStarts = 0;
                    QVector<quint32> sweptOwed;
                    const bool sweptWhole = BatchWorkerPool::takeCensus(
                        [&](quint32, QVector<quint32> &pids, quint32 &assigned) {
                            if (now >= 3000) ++lateStarts;
                            now += readMs;
                            for (int i = 0; i < n; ++i) pids.append(9000 + 4 * i);
                            assigned = n;
                            return R::Whole;
                        },
                        [&](quint32) {
                            if (now >= 3000) ++lateStarts;
                            now += holdMs; /* OpenProcess */
                            if (spent()) return false; /* r7 (2354944c A2): no membership check after the deadline */
                            if (now >= 3000) ++lateStarts;
                            return true;
                        },
                        spent, sweptOwed);
                    ASSERT_EQ(0, lateStarts);
                    ASSERT_EQ(start < 3000 && start + readMs + n * holdMs < 3000, sweptWhole);
                    ++points;
                }
    ASSERT_EQ(41 * 6 * 2 * 3, points);
}

/* r7, adversary 2354944c A2 (the json's input): stopAndWaitAll(3000), a whole census lists pid 9000, its hold begins at
 * 2999 ms and OpenProcess returns a handle at 3025 ms. The hold starts no membership check and answers undecided, and
 * the census is not whole. A3 (the json's input): a whole census lists root 8000 and encoder 9000; 9000 is still in the
 * job but denies PROCESS_QUERY_LIMITED_INFORMATION (ERROR_ACCESS_DENIED, 5). A denied open is not proof of anything, so
 * it is undecided and the census is not whole: the tree is never confirmed while 9000 may run. pidCheck's other
 * answers: ERROR_INVALID_PARAMETER (87) is gone; an opened pid that IsProcessInJob places outside the job is residual
 * r2; a membership that cannot be read is undecided. */
TEST(BatchWorkerPool, AnUndecidedOrCutShortPidCheckLeavesTheCensusNotWhole)
{
    typedef BatchWorkerPool::CensusRead R;
    typedef BatchWorkerPool::PidCheck P;
    ASSERT_TRUE(BatchWorkerPool::pidCheck(false, 5, false, false) == P::Undecided);
    ASSERT_TRUE(BatchWorkerPool::pidCheck(false, 87, false, false) == P::Gone);
    ASSERT_TRUE(BatchWorkerPool::pidCheck(false, 8, false, false) == P::Undecided);
    ASSERT_TRUE(BatchWorkerPool::pidCheck(true, 0, true, false) == P::Other);
    ASSERT_TRUE(BatchWorkerPool::pidCheck(true, 0, false, false) == P::Undecided);
    ASSERT_TRUE(BatchWorkerPool::pidCheck(true, 0, true, true) == P::Held);

    const auto never = []() { return false; };
    const auto both = [](quint32, QVector<quint32> &pids, quint32 &assigned) {
        pids << 8000u << 9000u;
        assigned = 2;
        return R::Whole;
    };
    /* r8 (adversary 5e4e1ad5 A1/A2): the denied 9000 is owed, and a tree that owes a pid is not gone */
    QVector<quint32> owed;
    BatchWorkerPool::takeCensus(both, [](quint32 pid) {
        return BatchWorkerPool::pidCheck(pid != 9000u, 5, pid != 9000u, true) != P::Undecided;
    }, never, owed);
    ASSERT_TRUE(owed == QVector<quint32>() << 9000u);
    ASSERT_TRUE(!BatchWorkerPool::treeGone(false, !owed.isEmpty(), false, QVector<void*>(), never));
    owed.clear();
    ASSERT_TRUE(BatchWorkerPool::takeCensus(both, [](quint32 pid) {
        return BatchWorkerPool::pidCheck(pid != 9000u, 87, pid != 9000u, true) != P::Undecided;
    }, never, owed));
    ASSERT_TRUE(owed.isEmpty());

    qint64 now = 2999;
    int membershipChecks = 0;
    const auto spent = [&]() { return BatchWorkerPool::treeWaitBudgetMs(3000, now) <= 0; };
    ASSERT_TRUE(!BatchWorkerPool::takeCensus(
        [](quint32, QVector<quint32> &pids, quint32 &assigned) { pids << 9000u; assigned = 1; return R::Whole; },
        [&](quint32) {
            now = 3025; /* OpenProcess returned */
            if (spent()) return false;
            ++membershipChecks;
            return true;
        },
        spent, owed));
    ASSERT_EQ(0, membershipChecks);
    ASSERT_TRUE(owed == QVector<quint32>() << 9000u); /* cut short: owed, never dropped */
}

/* r8, adversary f75cc0e5 A2 (the json's input): concurrency 1, a paused worker with one encoder is stopped. stop()'s kill
 * census is whole (both handles held), the kill lands and both handles signal; only finish()'s redundant kill census
 * fails, once (ERROR_NOT_ENOUGH_MEMORY). That later census re-lists a tree already held and killed, so the tree is not
 * lost. It is incomplete, so its slot is held, and given back once a later census ends whole (r24, review of c20fb4b2, A4:
 * the state this input leaves, no longer a closed one). Property over every sequence of 1 to 5 kill census outcomes (whole
 * or not), folded as killTree folds them: the tree is lost exactly when its first kill census did not end whole (the oracle), so a
 * census that was not whole before any whole one still loses it (r7, adversary 1159b71c A2). */
TEST(BatchWorkerPool, ALaterKillCensusThatFailsDoesNotLoseATreeAWholeOneHeld)
{
    const auto never = []() { return false; };
    bool lost = BatchWorkerPool::killCensusLatch(false, false, true); /* stop(): whole */
    lost = BatchWorkerPool::killCensusLatch(lost, true, false);      /* finish(): out of memory */
    ASSERT_TRUE(!lost);
    BatchWorkerPool::CensusState tree;
    tree.lost = lost;
    tree.incomplete = true; /* finish()'s census */
    ASSERT_TRUE(!BatchWorkerPool::treeGone(tree.lost, tree.open(), false, QVector<void*>(), never));
    tree.incomplete = false; /* a tick's census, whole */
    ASSERT_TRUE(BatchWorkerPool::treeGone(tree.lost, tree.open(), false, QVector<void*>(), never));

    int sequences = 0;
    for (int length = 1; length <= 5; ++length)
        for (int bits = 0; bits < (1 << length); ++bits)
        {
            bool sequenceLost = false;
            bool earlierWhole = false;
            for (int k = 0; k < length; ++k)
            {
                const bool thisWhole = ((bits >> k) & 1) != 0;
                sequenceLost = BatchWorkerPool::killCensusLatch(sequenceLost, earlierWhole, thisWhole);
                if (thisWhole) earlierWhole = true;
            }
            ASSERT_EQ((bits & 1) == 0, sequenceLost);
            ++sequences;
        }
    ASSERT_EQ(2 + 4 + 8 + 16 + 32, sequences);
}

/* r8, adversary f75cc0e5 A3 (the json's input, the handle-wait sibling): stopAndWaitAll(3000), the tree probe's first
 * zero-time handle wait starts at 2999 ms and returns signaled at 3025 ms with another handle queued. The wait is spent,
 * so the second handle wait never starts and the members are not confirmed signaled. TB-01 sweep, through waitForTree
 * with its own sleeps: a probe of n member waits (n = 1, 2, 4) whose first wait starts at every ms from 2900 to 3100 in
 * 5 ms steps, each wait taking 0, 1, 10, 25, 50 or 100 ms, with every handle signaled or the last one not: no handle
 * wait ever starts at or after the 3000 ms deadline, and the tree counts as gone exactly when every handle answered
 * signaled before it. */
TEST(BatchWorkerPool, NoHandleWaitStartsOnceTheSharedWaitIsSpent)
{
    qint64 now = 2999;
    int waits = 0;
    const auto spent = [&]() { return BatchWorkerPool::treeWaitBudgetMs(3000, now) <= 0; };
    ASSERT_TRUE(!BatchWorkerPool::membersSignaled(2, [&](int) { ++waits; now = 3025; return true; }, spent));
    ASSERT_EQ(1, waits);
    /* r8, advisory 5e4e1ad5 A5 (the json's input): nothing to wait for, but the wait is spent: not confirmed */
    ASSERT_TRUE(!BatchWorkerPool::membersSignaled(0, [](int) { return false; }, []() { return true; }));
    ASSERT_TRUE(BatchWorkerPool::membersSignaled(0, [](int) { return false; }, []() { return false; }));

    const auto clock = [&]() { return now; };
    int points = 0;
    for (qint64 start = 2900; start <= 3100; start += 5)
        for (int waitMs : { 0, 1, 10, 25, 50, 100 })
            for (int n : { 1, 2, 4 })
                for (bool lastSignaled : { true, false })
                {
                    now = start;
                    int lateStarts = 0;
                    const bool gone = BatchWorkerPool::waitForTree(
                        3000, clock,
                        [&](const std::function<bool()> &probeSpent) {
                            return BatchWorkerPool::membersSignaled(
                                n,
                                [&](int i) {
                                    if (now >= 3000) ++lateStarts;
                                    now += waitMs; /* WaitForSingleObject(h, 0) */
                                    return lastSignaled || i < n - 1;
                                },
                                probeSpent);
                        },
                        [&](int ms) { now += ms; });
                    ASSERT_EQ(0, lateStarts);
                    ASSERT_EQ(lastSignaled && start + n * waitMs < 3000, gone);
                    ++points;
                }
    ASSERT_EQ(41 * 6 * 3 * 2, points);
}

/* r8, adversary 5b052375 A2 (the json's input): concurrency 1, a paused tree of worker 8000 and encoder 9000. Only the
 * first process-id list query of stop()'s kill census fails (ERROR_NOT_ENOUGH_MEMORY); the next one lists both. The
 * census asks again inside its censusReads reads, so it ends whole, both are held, and the tree is not lost (it no longer
 * holds the slot forever). The same for a pid whose check is undecided once (an OpenProcess that fails once): the census
 * asks again and holds it. Property, against an oracle, over every sequence of censusReads attempts, each a Failed read,
 * a Whole read with an undecided pid, a Short read or a Whole read with every pid decided: the census is whole exactly
 * when the last read that listed the job was a Whole one (r10, adversary 8077d1a0 A2). Advisory 5b052375 A3 (the json's input): a read that starts at 2999 ms and returns
 * Whole, listing nothing, at 3025 ms ended after the wait, so the census is not whole. TB-01 sweep: f failed reads
 * (f = 0, 1, 3), then a Whole read listing one pid, the first read starting at every ms from 2900 to 3100 in 5 ms steps,
 * each read taking 0, 1, 10, 25, 50 or 100 ms and the hold 0 or 5 ms: no read and no hold starts at or after the 3000 ms
 * deadline, and the census is whole exactly when the hold returned before it. */
TEST(BatchWorkerPool, AKillCensusAsksAgainAfterAReadOrPidCheckThatFailedOnce)
{
    typedef BatchWorkerPool::CensusRead R;
    const auto never = []() { return false; };
    int reads = 0;
    QVector<quint32> held;
    QVector<quint32> owed;
    ASSERT_TRUE(BatchWorkerPool::takeCensus(
        [&](quint32, QVector<quint32> &pids, quint32 &assigned) {
            if (++reads == 1) return R::Failed;
            pids << 8000u << 9000u;
            assigned = 2;
            return R::Whole;
        },
        [&](quint32 pid) { held.append(pid); return true; }, never, owed));
    ASSERT_EQ(2, reads);
    ASSERT_TRUE(held.contains(8000u) && held.contains(9000u));
    const bool lost = BatchWorkerPool::killCensusLatch(false, false, true);
    ASSERT_TRUE(BatchWorkerPool::treeGone(lost, !owed.isEmpty(), false, QVector<void*>(), never));

    int opens = 0;
    held.clear();
    ASSERT_TRUE(BatchWorkerPool::takeCensus(
        [](quint32, QVector<quint32> &pids, quint32 &assigned) { pids << 8000u << 9000u; assigned = 2; return R::Whole; },
        [&](quint32 pid) {
            if (held.contains(pid)) return true;
            if (pid == 9000u && ++opens == 1) return false; /* OpenProcess fails once: undecided */
            held.append(pid);
            return true;
        },
        never, owed));
    ASSERT_TRUE(held.contains(9000u));
    ASSERT_TRUE(owed.isEmpty());

    /* r8 (adversary 5e4e1ad5 A1/A2): the oracle. r10 (adversary 8077d1a0 A2): whole = the last read that listed the job
     * (kinds 1, 2 and 3) listed it whole (kinds 1 and 3); 7000, the undecided pid of kind 1, stays owed once listed, so it
     * is owed at the end exactly when a kind 1 read came before the first kind 3 read (the census stops at a whole read
     * that leaves nothing owed). */
    int sequences = 0;
    const int kinds = 4; /* 0 Failed, 1 Whole with an undecided pid, 2 Short, 3 Whole and decided */
    int total = 1;
    for (int k = 0; k < BatchWorkerPool::censusReads; ++k) total *= kinds;
    for (int code = 0; code < total; ++code)
    {
        int attempt = 0;
        bool oracle = false;
        bool oracleOwed = false;
        for (int k = 0, c = code; k < BatchWorkerPool::censusReads; ++k, c /= kinds)
        {
            const int kind = c % kinds;
            if (kind == 1) oracle = oracleOwed = true;
            if (kind == 2) oracle = false;
            if (kind == 3)
            {
                oracle = true;
                if (!oracleOwed) break;
            }
        }
        QVector<quint32> sequenceOwed;
        const bool whole = BatchWorkerPool::takeCensus(
            [&](quint32, QVector<quint32> &pids, quint32 &assigned) {
                int c = code;
                for (int k = 0; k < attempt; ++k) c /= kinds;
                const int kind = c % kinds;
                ++attempt;
                assigned = 1;
                if (kind == 0) return R::Failed;
                pids << (kind == 1 ? 7000u : 8000u);
                return kind == 2 ? R::Short : R::Whole;
            },
            [](quint32 pid) { return pid != 7000u; }, never, sequenceOwed);
        ASSERT_EQ(oracle, whole);
        ASSERT_EQ(oracleOwed, sequenceOwed.contains(7000u));
        ASSERT_TRUE(!sequenceOwed.contains(8000u));
        ++sequences;
    }
    ASSERT_EQ(total, sequences);

    qint64 now = 2999;
    const auto spent = [&]() { return BatchWorkerPool::treeWaitBudgetMs(3000, now) <= 0; };
    ASSERT_TRUE(!BatchWorkerPool::takeCensus(
        [&](quint32, QVector<quint32> &, quint32 &assigned) { now = 3025; assigned = 0; return R::Whole; },
        [](quint32) { return true; }, spent, owed));

    int points = 0;
    for (qint64 start = 2900; start <= 3100; start += 5)
        for (int readMs : { 0, 1, 10, 25, 50, 100 })
            for (int holdMs : { 0, 5 })
                for (int f : { 0, 1, 3 })
                {
                    now = start;
                    int lateStarts = 0;
                    int sweptReads = 0;
                    QVector<quint32> sweptOwed;
                    const bool sweptWhole = BatchWorkerPool::takeCensus(
                        [&](quint32, QVector<quint32> &pids, quint32 &assigned) {
                            if (now >= 3000) ++lateStarts;
                            now += readMs;
                            assigned = 1;
                            if (sweptReads++ < f) return R::Failed;
                            pids << 9000u;
                            return R::Whole;
                        },
                        [&](quint32) {
                            if (now >= 3000) ++lateStarts;
                            now += holdMs; /* OpenProcess */
                            return !spent();
                        },
                        spent, sweptOwed);
                    ASSERT_EQ(0, lateStarts);
                    ASSERT_EQ(start + (f + 1) * readMs + holdMs < 3000, sweptWhole);
                    ++points;
                }
    ASSERT_EQ(41 * 6 * 2 * 3, points);
}

/* r8, adversary 5e4e1ad5 A1 (the json's input): a Whole read lists worker 8000 and encoder 9000; 8000 is held, 9000's
 * open is denied; 9000 then leaves the job's list before it is signaled, so the next read lists only 8000. 9000 stays
 * owed (it is checked again although no read lists it), and a tree that owes a pid is not gone, also with no active
 * process. Only a check that decides it (its freed process object, ERROR_INVALID_PARAMETER) clears it; then the tree
 * may go. A2 (the json's input): stop()'s whole census held only 8000; 9000, created after it, appears in all four reads
 * of a later census and denies every open. It is owed, so the slot is held even after the job counts no active process.
 * A3 (the json's input): only the first read's allocation throws std::bad_alloc; the census asks again and ends whole.
 * A hold that throws leaves its pid owed. */
TEST(BatchWorkerPool, APidACensusCouldNotDecideIsOwedUntilACheckDecidesIt)
{
    typedef BatchWorkerPool::CensusRead R;
    const auto never = []() { return false; };
    QVector<quint32> owed;
    QVector<quint32> held;
    bool freed = false; /* 9000's process object */
    const auto hold = [&](quint32 pid) {
        if (pid == 9000u) return freed; /* denied while its object lives; Gone (87) once freed */
        if (!held.contains(pid)) held.append(pid);
        return true;
    };
    int reads = 0;
    const auto listing = [&](quint32, QVector<quint32> &pids, quint32 &assigned) {
        pids << 8000u;
        if (++reads == 1) pids << 9000u; /* 9000 then leaves the job's list, still unsignaled */
        assigned = static_cast<quint32>(pids.size());
        return R::Whole;
    };
    ASSERT_TRUE(BatchWorkerPool::takeCensus(listing, hold, never, owed));
    ASSERT_TRUE(owed == QVector<quint32>() << 9000u);
    ASSERT_TRUE(!BatchWorkerPool::treeGone(false, !owed.isEmpty(), false, QVector<void*>(), never));
    /* a later census, the job counting no active process and listing nothing: 9000 is still checked */
    const auto empty = [](quint32, QVector<quint32> &, quint32 &assigned) { assigned = 0; return R::Whole; };
    BatchWorkerPool::takeCensus(empty, hold, never, owed);
    ASSERT_TRUE(owed == QVector<quint32>() << 9000u);
    freed = true;
    ASSERT_TRUE(BatchWorkerPool::takeCensus(empty, hold, never, owed));
    ASSERT_TRUE(owed.isEmpty());
    ASSERT_TRUE(BatchWorkerPool::treeGone(false, !owed.isEmpty(), false, QVector<void*>(), never));

    /* A2: a later census whose four reads all list the new, denied 9000 */
    owed.clear();
    freed = false;
    int laterReads = 0;
    BatchWorkerPool::takeCensus(
        [&](quint32, QVector<quint32> &pids, quint32 &assigned) {
            ++laterReads;
            pids << 8000u << 9000u;
            assigned = 2;
            return R::Whole;
        },
        hold, never, owed);
    ASSERT_EQ((int)BatchWorkerPool::censusReads, laterReads);
    ASSERT_TRUE(owed == QVector<quint32>() << 9000u);
    ASSERT_TRUE(!BatchWorkerPool::treeGone(false, !owed.isEmpty(), false, QVector<void*>(), never));

    /* A3: the first read's allocation throws; a hold that throws leaves its pid owed */
    owed.clear();
    int allocations = 0;
    bool threw = false;
    bool whole = false;
    try
    {
        whole = BatchWorkerPool::takeCensus(
            [&](quint32, QVector<quint32> &pids, quint32 &assigned) {
                if (++allocations == 1) throw std::bad_alloc();
                pids << 8000u;
                assigned = 1;
                return R::Whole;
            },
            hold, never, owed);
    }
    catch (...)
    {
        threw = true;
    }
    ASSERT_TRUE(!threw);
    ASSERT_TRUE(whole);
    ASSERT_EQ(2, allocations);
    ASSERT_TRUE(owed.isEmpty());

    int holdCalls = 0;
    threw = false;
    try
    {
        BatchWorkerPool::takeCensus(
            [](quint32, QVector<quint32> &pids, quint32 &assigned) { pids << 8000u; assigned = 1; return R::Whole; },
            [&](quint32) -> bool { if (++holdCalls == 1) throw std::bad_alloc(); return true; }, never, owed);
    }
    catch (...)
    {
        threw = true;
    }
    ASSERT_TRUE(!threw);
    ASSERT_EQ(2, holdCalls); /* owed after the throw, then checked again and decided */
    ASSERT_TRUE(owed.isEmpty());
}

/* r9, adversary 9ca82620 A1 (the json's input): owed = [9000], the held root 8000 is signaled and the job counts no active
 * process, every process-id list read fails (ERROR_NOT_ENOUGH_MEMORY, 8) and OpenProcess(9000) would answer
 * ERROR_INVALID_PARAMETER (87, Gone). A failed read lists nothing, but the owed pid is still checked on that attempt, so
 * 9000 is decided. The census is incomplete all the same, so the slot is given back only after one that ends whole (r24,
 * review of c20fb4b2, A4). Sibling: a read that throws checks it too. Property, against an oracle, over
 * every sequence of censusReads attempts, each a Failed read, a throwing read, a Short read or a Whole read (both listing
 * the decided 8000), with the owed 7000 decided at its k-th check (k = 1 .. censusReads + 1): every attempt checks 7000
 * while it is owed (min(k, censusReads) checks), it is owed at the end exactly when k > censusReads, and the census is
 * whole exactly when the last attempt that listed the job (Short or Whole) read it whole (r10, adversary 8077d1a0 A2;
 * a Whole read that leaves nothing owed ends the census). */
TEST(BatchWorkerPool, AnOwedPidIsCheckedAgainOnAnAttemptWhoseReadFailed)
{
    typedef BatchWorkerPool::CensusRead R;
    const auto never = []() { return false; };
    QVector<quint32> owed;
    owed << 9000u;
    int reads = 0;
    int checks = 0;
    BatchWorkerPool::CensusState tree;
    tree.incomplete = !BatchWorkerPool::takeCensus(
        [&](quint32, QVector<quint32> &, quint32 &) { ++reads; return R::Failed; },
        [&](quint32 pid) { ++checks; return pid == 9000u; /* 87: Gone */ }, never, owed);
    ASSERT_TRUE(tree.incomplete);
    ASSERT_EQ((int)BatchWorkerPool::censusReads, reads);
    ASSERT_EQ(1, checks);
    ASSERT_TRUE(owed.isEmpty());
    tree.owed = owed;
    ASSERT_TRUE(!BatchWorkerPool::treeGone(tree.lost, tree.open(), false, QVector<void*>(), never));
    tree.incomplete = !BatchWorkerPool::takeCensus(
        [](quint32, QVector<quint32> &, quint32 &assigned) { assigned = 0; return R::Whole; }, [](quint32) { return true; }, never,
        tree.owed);
    ASSERT_TRUE(BatchWorkerPool::treeGone(tree.lost, tree.open(), false, QVector<void*>(), never));

    owed.clear();
    owed << 9000u;
    checks = 0;
    BatchWorkerPool::takeCensus(
        [](quint32, QVector<quint32> &, quint32 &) -> R { throw std::bad_alloc(); },
        [&](quint32) { ++checks; return true; }, never, owed);
    ASSERT_EQ(1, checks);
    ASSERT_TRUE(owed.isEmpty());

    const int kinds = 4; /* 0 Failed, 1 throws, 2 Short, 3 Whole */
    int total = 1;
    for (int k = 0; k < BatchWorkerPool::censusReads; ++k) total *= kinds;
    int points = 0;
    for (int code = 0; code < total; ++code)
        for (int decideAt = 1; decideAt <= BatchWorkerPool::censusReads + 1; ++decideAt)
        {
            bool oracleWhole = false;
            for (int k = 0, c = code; k < BatchWorkerPool::censusReads; ++k, c /= kinds)
            {
                if (c % kinds == 2) oracleWhole = false;
                if (c % kinds == 3) oracleWhole = true;
                if (c % kinds == 3 && k + 1 >= decideAt) break; /* 7000 decided at this attempt's check: nothing owed */
            }
            int attempt = 0;
            int checks7000 = 0;
            QVector<quint32> sequenceOwed;
            sequenceOwed << 7000u;
            const bool whole = BatchWorkerPool::takeCensus(
                [&](quint32, QVector<quint32> &pids, quint32 &assigned) -> R {
                    int c = code;
                    for (int k = 0; k < attempt; ++k) c /= kinds;
                    ++attempt;
                    assigned = 1;
                    switch (c % kinds)
                    {
                    case 0: return R::Failed;
                    case 1: throw std::bad_alloc();
                    case 2: pids << 8000u; return R::Short;
                    default: pids << 8000u; return R::Whole;
                    }
                },
                [&](quint32 pid) { return pid != 7000u || ++checks7000 >= decideAt; }, never, sequenceOwed);
            /* r11: a copy, never qMin's reference. qMin returns a const reference to its smaller argument; when that is the
             * temporary (int)censusReads (decideAt >= censusReads), ASSERT_EQ's `const auto &` bound a reference to a
             * temporary that died with the full expression, and the optimised build read 0 (expected=0, actual=4). */
            const int expectedChecks7000 = qMin(decideAt, (int)BatchWorkerPool::censusReads);
            ASSERT_EQ(expectedChecks7000, checks7000);
            ASSERT_EQ(decideAt > BatchWorkerPool::censusReads, sequenceOwed.contains(7000u));
            ASSERT_TRUE(!sequenceOwed.contains(8000u));
            ASSERT_EQ(oracleWhole, whole);
            ++points;
        }
    ASSERT_EQ(total * (BatchWorkerPool::censusReads + 1), points);
}

/* r9, adversary 9ca82620 A2 (the json's input): a prior whole kill census holds worker 8000; a later census lists encoder
 * 9000 with nothing owed, and its own bookkeeping (check.append(9000)) throws std::bad_alloc before 9000 is owed. The job
 * then counts no active process while 9000 may still run. A census whose bookkeeping throws may have dropped a listed pid,
 * so the tree is lost (censusLost) and never confirmed gone, also after a later whole kill census (the latch keeps it); a
 * census that does not throw leaves censusLost as it was. */
TEST(BatchWorkerPool, ACensusWhoseBookkeepingThrowsLosesTheTree)
{
    const auto never = []() { return false; };
    bool censusLost = BatchWorkerPool::killCensusLatch(false, false, true); /* the prior whole kill census */
    ASSERT_TRUE(!censusLost);
    const QVector<quint32> owed; /* 9000 never reached it */
    bool threw = false;
    bool whole = true;
    try
    {
        whole = BatchWorkerPool::censusOrLost([]() -> bool { throw std::bad_alloc(); /* check.append(9000) */ }, censusLost);
    }
    catch (...)
    {
        threw = true;
    }
    ASSERT_TRUE(!threw);
    ASSERT_TRUE(!whole);
    ASSERT_TRUE(censusLost);
    ASSERT_TRUE(!BatchWorkerPool::treeGone(censusLost, !owed.isEmpty(), false, QVector<void*>(), never));
    ASSERT_TRUE(BatchWorkerPool::killCensusLatch(censusLost, true, true));

    bool kept = false;
    ASSERT_TRUE(BatchWorkerPool::censusOrLost([]() { return true; }, kept));
    ASSERT_TRUE(!kept);
    ASSERT_TRUE(!BatchWorkerPool::censusOrLost([]() { return false; }, kept));
    ASSERT_TRUE(!kept);
}

/* r9, adversary 9ca82620 A3 (the json's input): stopAndWaitAll(3000) starts a process-id list read at 2999 ms that returns
 * Whole with [9000] at 3025 ms. Nothing more runs: no check list, no hold; 9000 is owed and the census is not whole.
 * Sibling (the suffix recording): a read at 2990 ms lists 8000 and 9000, and 8000's hold returns at 3025 ms. No further
 * hold starts and nothing is recorded after it: every pid of the attempt was owed before the first hold, so owed is
 * [8000, 9000] as it was then. TB-01 sweep: a census whose read starts at every ms from 2900 to 3100 in 5 ms steps, reads
 * of 0, 1, 10, 25, 50 and 100 ms, holds of 0 and 5 ms, n = 1, 2, 4 listed pids, and nothing or 7000 owed before it: no
 * read and no hold starts at or after the 3000 ms deadline, and owed is exactly, by the oracle, what was owed before the
 * read (a read that starts too late), that plus the read's pids (a read that ends too late), every pid of the attempt (a
 * hold that starts or ends too late), or nothing (every hold returned in time, and the census is then whole). */
TEST(BatchWorkerPool, NoCensusBookkeepingRunsOnceTheSharedWaitIsSpent)
{
    typedef BatchWorkerPool::CensusRead R;
    qint64 now = 2999;
    int holds = 0;
    const auto spent = [&]() { return BatchWorkerPool::treeWaitBudgetMs(3000, now) <= 0; };
    QVector<quint32> owed;
    ASSERT_TRUE(!BatchWorkerPool::takeCensus(
        [&](quint32, QVector<quint32> &pids, quint32 &assigned) { now = 3025; pids << 9000u; assigned = 1; return R::Whole; },
        [&](quint32) { ++holds; return true; }, spent, owed));
    ASSERT_EQ(0, holds);
    ASSERT_TRUE(owed == QVector<quint32>() << 9000u);

    now = 2990;
    owed.clear();
    ASSERT_TRUE(!BatchWorkerPool::takeCensus(
        [&](quint32, QVector<quint32> &pids, quint32 &assigned) { pids << 8000u << 9000u; assigned = 2; return R::Whole; },
        [&](quint32) { ++holds; now = 3025; return true; }, spent, owed));
    ASSERT_EQ(1, holds);
    ASSERT_TRUE(owed == QVector<quint32>() << 8000u << 9000u);

    int points = 0;
    for (qint64 start = 2900; start <= 3100; start += 5)
        for (int readMs : { 0, 1, 10, 25, 50, 100 })
            for (int holdMs : { 0, 5 })
                for (int n : { 1, 2, 4 })
                    for (bool owedBefore : { false, true })
                    {
                        QVector<quint32> before;
                        if (owedBefore) before << 7000u;
                        QVector<quint32> listed;
                        for (int i = 0; i < n; ++i) listed << quint32(9000 + 4 * i);
                        QVector<quint32> expected;
                        bool expectedWhole = false;
                        if (start >= 3000) expected = before;
                        else if (start + readMs >= 3000) expected = before + listed;
                        else if (start + readMs + (before.size() + n) * holdMs >= 3000) expected = before + listed;
                        else expectedWhole = true;

                        now = start;
                        int lateStarts = 0;
                        QVector<quint32> sweptOwed = before;
                        const bool sweptWhole = BatchWorkerPool::takeCensus(
                            [&](quint32, QVector<quint32> &pids, quint32 &assigned) {
                                if (now >= 3000) ++lateStarts;
                                now += readMs;
                                pids = listed;
                                assigned = quint32(n);
                                return R::Whole;
                            },
                            [&](quint32) {
                                if (now >= 3000) ++lateStarts;
                                now += holdMs; /* OpenProcess and IsProcessInJob */
                                return true;
                            },
                            spent, sweptOwed);
                        ASSERT_EQ(0, lateStarts);
                        ASSERT_TRUE(sweptOwed == expected);
                        ASSERT_EQ(expectedWhole, sweptWhole);
                        ++points;
                    }
    ASSERT_EQ(41 * 6 * 2 * 3 * 2, points);
}

namespace {
/* r9, adversary e59820bd A1: a census whose copy throws std::bad_alloc, the allocation libstdc++'s std::function makes for a
 * callable over 16 bytes (trackMembers' census captures four references) */
struct CensusWhoseCopyThrows
{
    bool *ran;
    explicit CensusWhoseCopyThrows(bool *r) : ran(r) {}
    CensusWhoseCopyThrows(const CensusWhoseCopyThrows &other) : ran(other.ran) { throw std::bad_alloc(); }
    bool operator()() const { *ran = true; return true; }
};
} // namespace

/* r9, adversary e59820bd A1 (the json's input, at the seam): closing the window runs a census whose setup allocation fails
 * (std::bad_alloc while the census callable is copied into a std::function, before censusOrLost's try). Nothing reaches
 * the kill or the shutdown: censusOrLost takes the census as it is, without a copy, and runs it. */
TEST(BatchWorkerPool, SettingUpACensusThrowsNothingIntoAKillOrAShutdown)
{
    bool ran = false;
    bool censusLost = false;
    bool threw = false;
    bool whole = false;
    const CensusWhoseCopyThrows census(&ran);
    try
    {
        whole = BatchWorkerPool::censusOrLost(census, censusLost);
    }
    catch (...)
    {
        threw = true;
    }
    ASSERT_TRUE(!threw);
    ASSERT_TRUE(ran);
    ASSERT_TRUE(whole);
    ASSERT_TRUE(!censusLost);
}

/* r9, adversary e59820bd A2 (the json's input): stopAndWaitAll(3000), a whole read lists unheld encoder 9000, OpenProcess
 * returns its handle at 2998 ms, IsProcessInJob starts at 2998 ms and answers TRUE (in the job) at 3025 ms. That check
 * ended after the wait, so nothing joins the tree's members, the handle is closed and the pid is not decided (it stays
 * owed). A4 (the hold sibling): the held-pid lookup starts at 2999 ms and misses at 3001 ms; no OpenProcess starts. TB-01
 * sweep: a check starting at every ms from 2900 to 3100 in 5 ms steps, lookups of 0, 1 and 10 ms, opens of 0, 1, 10 and
 * 25 ms and membership reads of 0, 1, 10, 25 and 50 ms: no open, no membership read and no keep starts at or after the
 * 3000 ms deadline, the pid joins the members exactly when its membership read returned before it, and every handle
 * opened and not kept is closed. */
TEST(BatchWorkerPool, NoPidCheckStepRunsOnceTheSharedWaitIsSpent)
{
    qint64 now = 2998;
    const auto spent = [&]() { return BatchWorkerPool::treeWaitBudgetMs(3000, now) <= 0; };
    int opens = 0;
    int kept = 0;
    int closed = 0;
    void *const handle = reinterpret_cast<void *>(quintptr(0x9000));
    const auto open = [&](quint32, unsigned long &error) -> void * { ++opens; error = 0; return handle; };
    const auto lateMembership = [&](void *, bool &in) { now = 3025; in = true; return true; };
    const auto close = [&](void *) { ++closed; };
    const auto keep = [&](void *, quint32) { ++kept; };
    ASSERT_TRUE(!BatchWorkerPool::holdPid(9000u, [](quint32) { return false; }, open, lateMembership, close, keep, spent));
    ASSERT_EQ(0, kept);
    ASSERT_EQ(1, closed);

    now = 2999;
    opens = 0;
    ASSERT_TRUE(!BatchWorkerPool::holdPid(9000u, [&](quint32) { now = 3001; return false; }, open, lateMembership, close,
                                          keep, spent));
    ASSERT_EQ(0, opens);

    int points = 0;
    for (qint64 start = 2900; start <= 3100; start += 5)
        for (int lookupMs : { 0, 1, 10 })
            for (int openMs : { 0, 1, 10, 25 })
                for (int membershipMs : { 0, 1, 10, 25, 50 })
                {
                    now = start;
                    int lateStarts = 0;
                    int sweptOpens = 0;
                    int sweptKept = 0;
                    int sweptClosed = 0;
                    const bool decided = BatchWorkerPool::holdPid(
                        9000u,
                        [&](quint32) { now += lookupMs; return false; },
                        [&](quint32, unsigned long &error) -> void * {
                            if (now >= 3000) ++lateStarts;
                            ++sweptOpens;
                            now += openMs;
                            error = 0;
                            return handle;
                        },
                        [&](void *, bool &in) {
                            if (now >= 3000) ++lateStarts;
                            now += membershipMs;
                            in = true;
                            return true;
                        },
                        [&](void *) { ++sweptClosed; },
                        [&](void *, quint32) {
                            if (now >= 3000) ++lateStarts;
                            ++sweptKept;
                        },
                        spent);
                    const bool inTime = start + lookupMs + openMs + membershipMs < 3000;
                    ASSERT_EQ(0, lateStarts);
                    ASSERT_EQ(inTime, decided);
                    ASSERT_EQ(inTime ? 1 : 0, sweptKept);
                    ASSERT_EQ(sweptOpens - sweptKept, sweptClosed);
                    ++points;
                }
    ASSERT_EQ(41 * 3 * 4 * 5, points);
}

/* r9, adversary e59820bd A3 (the json's input): a Short read lists the first 64 of 4096 assigned pids, the next read lists
 * all 4096 and returns at 2998 ms, nothing owed. Uniting them (the owed, then what the read listed, without repeats) asks
 * spent() before every pid it adds, so a deadline that passes during the union stops it at the next pid; here it does not
 * pass, and the union asks at least 4096 times before the first hold. Sibling (the final bookkeeping): owed [8000, 9000],
 * hold(8000) decided and hold(9000) not, both in time: spent() is asked again after the last hold's own check and before
 * owed is published as [9000]. */
TEST(BatchWorkerPool, TheCensusAsksTheDeadlineBeforeEachUnionStepAndBeforeItPublishes)
{
    typedef BatchWorkerPool::CensusRead R;
    qint64 now = 2990;
    int queries = 0;
    const auto spent = [&]() { ++queries; return BatchWorkerPool::treeWaitBudgetMs(3000, now) <= 0; };
    int reads = 0;
    int queriesBeforeFirstHold = -1;
    QVector<quint32> owed;
    ASSERT_TRUE(BatchWorkerPool::takeCensus(
        [&](quint32 capacity, QVector<quint32> &pids, quint32 &assigned) {
            ++reads;
            assigned = 4096;
            const quint32 n = qMin<quint32>(capacity, 4096u);
            for (quint32 i = 0; i < n; ++i) pids << 10000u + 4u * i;
            if (reads == 2)
            {
                now = 2998;
                queries = 0;
            }
            return n < 4096u ? R::Short : R::Whole;
        },
        [&](quint32) {
            if (reads == 2 && queriesBeforeFirstHold < 0) queriesBeforeFirstHold = queries;
            return true;
        },
        spent, owed));
    ASSERT_EQ(2, reads);
    ASSERT_TRUE(queriesBeforeFirstHold >= 4096);
    ASSERT_TRUE(owed.isEmpty());

    now = 2990;
    owed.clear();
    owed << 8000u << 9000u;
    bool lastHoldReturned = false;
    int queriesBeforePublish = 0;
    const QVector<quint32> both = QVector<quint32>() << 8000u << 9000u;
    const auto watching = [&]() {
        if (lastHoldReturned && owed == both) ++queriesBeforePublish;
        return BatchWorkerPool::treeWaitBudgetMs(3000, now) <= 0;
    };
    BatchWorkerPool::takeCensus(
        [](quint32, QVector<quint32> &, quint32 &assigned) { assigned = 0; return R::Whole; },
        [&](quint32 pid) {
            if (pid == 9000u) lastHoldReturned = true;
            return pid == 8000u;
        },
        watching, owed);
    ASSERT_TRUE(owed == QVector<quint32>() << 9000u);
    ASSERT_TRUE(queriesBeforePublish >= 2);
}

/* r9, adversary 58774617 A3 (the json's input): the first read is Short (64 of 4096 assigned), the second asks with
 * capacity 8192, and the read's own setup (its native buffer) takes the wait. The census, not the read, gives the list
 * room for capacity pids, before it asks spent() and calls the read, so no setup of the list starts inside the read
 * after the deadline and collecting a list never allocates: every read is handed a list with room for its capacity. */
TEST(BatchWorkerPool, TheCensusGivesEachReadRoomForEveryPidItMayList)
{
    typedef BatchWorkerPool::CensusRead R;
    const auto never = []() { return false; };
    QVector<quint32> owed;
    int reads = 0;
    int roomy = 0;
    ASSERT_TRUE(BatchWorkerPool::takeCensus(
        [&](quint32 capacity, QVector<quint32> &pids, quint32 &assigned) {
            ++reads;
            if (pids.capacity() >= static_cast<qsizetype>(capacity)) ++roomy;
            assigned = 4096;
            const quint32 n = qMin<quint32>(capacity, 4096u);
            for (quint32 i = 0; i < n; ++i) pids << 10000u + 4u * i;
            return n < 4096u ? R::Short : R::Whole;
        },
        [](quint32) { return true; }, never, owed));
    ASSERT_EQ(2, reads);
    ASSERT_EQ(2, roomy);
}

/* r9, adversary 58774617 A2 (the json's input): pid 9000 opens at 2997 ms, its membership read answers "in the job" at
 * 2999 ms, and keeping its handle returns at 3025 ms. The check ended after the wait, so it does not count as decided (the
 * pid stays owed; what keep recorded is a live member's handle, held until closeTree). Advisory 58774617 A4: a membership
 * read that throws closes the opened handle before the exception leaves holdPid. */
TEST(BatchWorkerPool, APidCheckWhoseKeepEndsAfterTheWaitIsNotDecided)
{
    qint64 now = 2997;
    const auto spent = [&]() { return BatchWorkerPool::treeWaitBudgetMs(3000, now) <= 0; };
    void *const handle = reinterpret_cast<void *>(quintptr(0x9000));
    int kept = 0;
    int closed = 0;
    ASSERT_TRUE(!BatchWorkerPool::holdPid(
        9000u, [](quint32) { return false; },
        [&](quint32, unsigned long &error) -> void * { error = 0; return handle; },
        [&](void *, bool &in) { now = 2999; in = true; return true; },
        [&](void *) { ++closed; },
        [&](void *, quint32) { ++kept; now = 3025; },
        spent));
    ASSERT_EQ(1, kept);

    now = 2990;
    closed = 0;
    bool threw = false;
    try
    {
        BatchWorkerPool::holdPid(
            9000u, [](quint32) { return false; },
            [&](quint32, unsigned long &error) -> void * { error = 0; return handle; },
            [](void *, bool &) -> bool { throw std::bad_alloc(); },
            [&](void *) { ++closed; },
            [&](void *, quint32) { ++kept; },
            spent);
    }
    catch (...)
    {
        threw = true;
    }
    ASSERT_TRUE(threw);
    ASSERT_EQ(1, closed);
}

namespace {
/* r10, adversary cb701453 A1: trackMembers' hold captures three values (24 bytes), so turning it into a std::function
 * allocates in libstdc++. This hold's copy throws std::bad_alloc the way that allocation can, once. */
struct HoldWhoseCopyThrows
{
    int *copies;
    explicit HoldWhoseCopyThrows(int *c) : copies(c) {}
    HoldWhoseCopyThrows(const HoldWhoseCopyThrows &other) : copies(other.copies) { ++*copies; throw std::bad_alloc(); }
    bool operator()(quint32) const { return true; }
};
/* the read sibling: a read whose copy throws, listing worker 8000 and encoder 9000 whole */
struct ReadWhoseCopyThrows
{
    int *copies;
    explicit ReadWhoseCopyThrows(int *c) : copies(c) {}
    ReadWhoseCopyThrows(const ReadWhoseCopyThrows &other) : copies(other.copies) { ++*copies; throw std::bad_alloc(); }
    BatchWorkerPool::CensusRead operator()(quint32, QVector<quint32> &pids, quint32 &assigned) const
    {
        pids << 8000u << 9000u;
        assigned = 2;
        return BatchWorkerPool::CensusRead::Whole;
    }
};
} // namespace

/* r10, adversary cb701453 A1 (the json's input): a paused job runs worker 8000 and encoder 9000, and only the allocation
 * that turns the census's hold into a std::function throws std::bad_alloc. Nothing has been read, so nothing may be lost:
 * the census hands read and hold to takeCensus by reference (a std::function made from a std::reference_wrapper never
 * throws), never copies either, and ends whole with both decided. Both processes then end, the next census lists nothing
 * whole, and the tree is gone, so the slot is freed. The read sibling: a read whose copy throws, the same. */
TEST(BatchWorkerPool, ACensusWhoseSetupFailsOnceDoesNotLoseTheTree)
{
    typedef BatchWorkerPool::CensusRead R;
    const auto never = []() { return false; };
    const auto nothingListed = [](quint32, QVector<quint32> &, quint32 &assigned) { assigned = 0; return R::Whole; };
    for (int sibling = 0; sibling < 2; ++sibling)
    {
        int copies = 0;
        bool censusLost = false;
        QVector<quint32> owed;
        bool threw = false;
        bool whole = false;
        try
        {
            if (sibling == 0)
                whole = BatchWorkerPool::censusOf(
                    [](quint32, QVector<quint32> &pids, quint32 &assigned) { pids << 8000u << 9000u; assigned = 2; return R::Whole; },
                    HoldWhoseCopyThrows(&copies), never, owed, censusLost);
            else
                whole = BatchWorkerPool::censusOf(ReadWhoseCopyThrows(&copies), [](quint32) { return true; }, never, owed,
                                                  censusLost);
        }
        catch (...)
        {
            threw = true;
        }
        ASSERT_TRUE(!threw);
        ASSERT_EQ(0, copies);
        ASSERT_TRUE(whole);
        ASSERT_TRUE(!censusLost);
        ASSERT_TRUE(owed.isEmpty());
        ASSERT_TRUE(BatchWorkerPool::censusOf(nothingListed, [](quint32) { return true; }, never, owed, censusLost));
        ASSERT_TRUE(BatchWorkerPool::treeGone(censusLost, !owed.isEmpty(), false, QVector<void*>(), never));
    }
}

/* r10, adversary cb701453 A1 (the class): nothing the census records after its read allocates, so an allocation that fails
 * once fails a read that is asked again (before anything is read), never a census that may have dropped a listed pid.
 * Every attempt gives owed (a late read's hand-over), the union and the undecided room for every pid it may hold, before it
 * asks spent() and reads: seen from the read (owed's own room), from each hold (owed is then the union) and after the
 * census (owed is then the undecided). Swept over 0, 1 and 3 pids owed before, Whole reads of 1, 2 and 64 pids and a Short
 * read of 64 of 100 assigned, and holds that decide every pid, none, or every other one. owed ends exactly as the oracle
 * says: the undecided, the owed first, then what was listed, without repeats. */
TEST(BatchWorkerPool, TheCensusRecordsNothingAfterItsReadThatCouldAllocate)
{
    typedef BatchWorkerPool::CensusRead R;
    const auto never = []() { return false; };
    int points = 0;
    for (int before : { 0, 1, 3 })
        for (int n : { 1, 2, 64, 100 })
            for (int decide : { 0, 1, 2 })
            {
                const auto decides = [decide](quint32 pid) { return decide == 0 || (decide == 2 && (pid / 4u) % 2u == 0u); };
                QVector<quint32> owed;
                QVector<quint32> expected;
                for (int i = 0; i < before; ++i)
                {
                    const quint32 pid = quint32(7000 + 4 * i);
                    owed << pid;
                    if (!decides(pid)) expected << pid;
                }
                for (int i = 0; i < n; ++i)
                {
                    const quint32 pid = quint32(9000 + 4 * i);
                    if (!decides(pid) && !expected.contains(pid)) expected << pid;
                }
                qsizetype need = 0;
                int roomless = 0;
                BatchWorkerPool::takeCensus(
                    [&](quint32 capacity, QVector<quint32> &pids, quint32 &assigned) {
                        need = owed.size() + qsizetype(capacity);
                        if (owed.capacity() < need) ++roomless;
                        assigned = quint32(n);
                        const quint32 m = qMin<quint32>(capacity, quint32(n));
                        for (quint32 i = 0; i < m; ++i) pids << quint32(9000 + 4 * i);
                        return m < quint32(n) ? R::Short : R::Whole;
                    },
                    [&](quint32 pid) {
                        if (owed.capacity() < need) ++roomless;
                        return decides(pid);
                    },
                    never, owed);
                if (owed.capacity() < need) ++roomless;
                ASSERT_EQ(0, roomless);
                ASSERT_TRUE(owed == expected);
                ++points;
            }
    ASSERT_EQ(3 * 4 * 3, points);
}

/* r10, adversary 8077d1a0 A1 (the json's input): stopAndWaitAll(3000), one child, nothing owed; the first pids.reserve(64)
 * starts at 2999 ms and returns at 3025 ms. No further setup step starts: spent() is asked before each reserve, so owed's
 * reserve does not run (owed keeps its capacity) and nothing is read. TB-01 sweep over the query at which the deadline is
 * first seen (the 1st to the 60th), nothing or 7000 owed before, reads listing 1 or 2 pids: once spent() has said true, no
 * read, no hold and no reserve of owed starts (owed's capacity is what it was at that query), and owed is what was owed
 * before, that plus what was listed, or the undecided (nothing here: every hold decides). At least five queries (the top,
 * one before each of the three reserves of owed, the union and the undecided, and one after the setup) precede the read. */
TEST(BatchWorkerPool, NoCensusSetupStepStartsOnceTheSharedWaitIsSpent)
{
    typedef BatchWorkerPool::CensusRead R;
    {
        int queries = 0;
        int reads = 0;
        QVector<quint32> owed;
        const qsizetype capacityBefore = owed.capacity();
        ASSERT_TRUE(!BatchWorkerPool::takeCensus(
            [&](quint32, QVector<quint32> &pids, quint32 &assigned) { ++reads; pids << 9000u; assigned = 1; return R::Whole; },
            [](quint32) { return true; },
            [&]() { return ++queries >= 2; /* the wait passed during pids.reserve(64) */ }, owed));
        ASSERT_EQ(0, reads);
        ASSERT_EQ(capacityBefore, owed.capacity());
        ASSERT_TRUE(owed.isEmpty());
    }
    {
        int queries = 0;
        int queriesBeforeRead = -1;
        QVector<quint32> owed;
        ASSERT_TRUE(BatchWorkerPool::takeCensus(
            [&](quint32, QVector<quint32> &pids, quint32 &assigned) {
                if (queriesBeforeRead < 0) queriesBeforeRead = queries;
                pids << 9000u;
                assigned = 1;
                return R::Whole;
            },
            [](quint32) { return true; }, [&]() { ++queries; return false; }, owed));
        ASSERT_TRUE(queriesBeforeRead >= 5);
    }
    int points = 0;
    for (int flipAt = 1; flipAt <= 60; ++flipAt)
        for (bool owedBefore : { false, true })
            for (int n : { 1, 2 })
            {
                QVector<quint32> before;
                if (owedBefore) before << 7000u;
                QVector<quint32> listed;
                for (int i = 0; i < n; ++i) listed << quint32(9000 + 4 * i);
                QVector<quint32> owed = before;
                owed.detach();
                int queries = 0;
                int lateSteps = 0;
                bool flipped = false;
                qsizetype capacityAtFlip = -1;
                const bool whole = BatchWorkerPool::takeCensus(
                    [&](quint32, QVector<quint32> &pids, quint32 &assigned) {
                        if (flipped) ++lateSteps;
                        pids << listed;
                        assigned = quint32(n);
                        return R::Whole;
                    },
                    [&](quint32) {
                        if (flipped) ++lateSteps;
                        return true;
                    },
                    [&]() {
                        if (++queries >= flipAt && !flipped)
                        {
                            flipped = true;
                            capacityAtFlip = owed.capacity();
                        }
                        return flipped;
                    },
                    owed);
                ASSERT_EQ(0, lateSteps);
                if (flipped) ASSERT_EQ(capacityAtFlip, owed.capacity());
                ASSERT_TRUE(owed == before || owed == before + listed || owed.isEmpty());
                ASSERT_EQ(!flipped, whole);
                ++points;
            }
    ASSERT_EQ(60 * 2 * 2, points);
}

/* r10, advisory 8077d1a0 A4 (the json's input): owed = [8000] with room reserved for 65 pids and a live shared copy (the
 * flag Qt keeps for a reserved list makes a later reserve keep sharing); a Whole read of [9000] ends at 3025 ms. Handing
 * 9000 to owed must not allocate, so owed is the census's own (detached) list before the read. */
TEST(BatchWorkerPool, ALateReadsHandOverNeverSharesOwed)
{
    typedef BatchWorkerPool::CensusRead R;
    qint64 now = 2990;
    const auto spent = [&]() { return BatchWorkerPool::treeWaitBudgetMs(3000, now) <= 0; };
    QVector<quint32> owed;
    owed.reserve(65);
    owed << 8000u;
    const QVector<quint32> copy = owed;
    bool detachedAtRead = false;
    ASSERT_TRUE(!BatchWorkerPool::takeCensus(
        [&](quint32, QVector<quint32> &pids, quint32 &assigned) {
            detachedAtRead = owed.isDetached();
            pids << 9000u;
            assigned = 1;
            now = 3025;
            return R::Whole;
        },
        [](quint32) { return true; }, spent, owed));
    ASSERT_TRUE(detachedAtRead);
    ASSERT_TRUE(owed == QVector<quint32>() << 8000u << 9000u);
    ASSERT_TRUE(copy == QVector<quint32>() << 8000u);
}

/* r10, adversary 8077d1a0 A2 (the json's input): the first kill census reads Whole (2 of 64: worker 8000 and encoder
 * 9000, whose open is denied once, so the job is asked again), then Short three times as the tree grows (65 of 64, 131 of
 * 130, 263 of 262; the last leaves out 12000, which already runs). A later Short read proves the list the earlier Whole
 * one gave is no longer whole, so the census is not whole: the first kill census then loses the tree (killCensusLatch)
 * and it is never confirmed gone, though accounting reads zero and every held handle is signaled while 12000 runs. A
 * census is whole only when its last read that listed the job, Whole or Short, was Whole (a Failed read lists nothing). */
TEST(BatchWorkerPool, AShortReadAfterAWholeOneLeavesTheCensusNotWhole)
{
    typedef BatchWorkerPool::CensusRead R;
    const auto never = []() { return false; };
    int reads = 0;
    int opens9000 = 0;
    QVector<quint32> owed;
    bool listed12000 = false;
    const bool whole = BatchWorkerPool::takeCensus(
        [&](quint32 capacity, QVector<quint32> &pids, quint32 &assigned) {
            ++reads;
            if (reads == 1)
            {
                pids << 8000u << 9000u;
                assigned = 2;
                return R::Whole;
            }
            assigned = capacity + 1;
            pids << 8000u << 9000u;
            for (quint32 i = 0; pids.size() < qsizetype(capacity); ++i)
                if (10000u + 4u * i != 12000u) pids << 10000u + 4u * i;
            listed12000 = listed12000 || pids.contains(12000u);
            return R::Short;
        },
        [&](quint32 pid) { return pid != 9000u || ++opens9000 > 1; }, never, owed);
    ASSERT_EQ((int)BatchWorkerPool::censusReads, reads);
    ASSERT_TRUE(!listed12000);
    ASSERT_TRUE(!whole);
    const bool lost = BatchWorkerPool::killCensusLatch(false, false, whole);
    ASSERT_TRUE(lost);
    ASSERT_TRUE(!BatchWorkerPool::treeGone(lost, !owed.isEmpty(), false, QVector<void*>(), never));

    /* the rule, over every sequence of censusReads reads, each Failed, Short (8000), Whole listing 8000 and the never
     * decided 7000, or Whole listing 8000 alone: whole exactly when the last read that listed the job was Whole (a Whole
     * read that leaves nothing owed ends the census; 7000, once listed, stays owed) */
    const int kinds = 4; /* 0 Failed, 1 Short, 2 Whole with 7000 undecided, 3 Whole */
    int total = 1;
    for (int k = 0; k < BatchWorkerPool::censusReads; ++k) total *= kinds;
    int sequences = 0;
    for (int code = 0; code < total; ++code)
    {
        bool oracle = false;
        bool owes7000 = false;
        for (int k = 0, c = code; k < BatchWorkerPool::censusReads; ++k, c /= kinds)
        {
            const int kind = c % kinds;
            if (kind == 1) oracle = false;
            if (kind == 2) oracle = owes7000 = true;
            if (kind == 3)
            {
                oracle = true;
                if (!owes7000) break;
            }
        }
        int attempt = 0;
        QVector<quint32> sequenceOwed;
        const bool sequenceWhole = BatchWorkerPool::takeCensus(
            [&](quint32, QVector<quint32> &pids, quint32 &assigned) {
                int c = code;
                for (int k = 0; k < attempt; ++k) c /= kinds;
                ++attempt;
                const int kind = c % kinds;
                assigned = kind == 2 ? 2 : 1;
                if (kind == 0) return R::Failed;
                pids << 8000u;
                if (kind == 2) pids << 7000u;
                return kind == 1 ? R::Short : R::Whole;
            },
            [](quint32 pid) { return pid != 7000u; }, never, sequenceOwed);
        ASSERT_EQ(oracle, sequenceWhole);
        ++sequences;
    }
    ASSERT_EQ(total, sequences);
}

/* r11, adversary f6ae05a8 A2 (the json's input): stopAndWaitAll(3000), pid 9000 confirmed (Held) at 2998 ms, both member
 * lists empty; the handle's append starts at 2999 ms and returns at 3025 ms. The pid's append does not start: keepMember
 * asks spent() before each append, takes the handle back out and closes it, and holdPid answers not decided, so 9000 stays
 * owed and the census is not whole. The clock is a seam: it reads 3025 ms from the moment the step it names has ended.
 * TB-01 sweep over the step during which the wait passes (before the keep, the handle's append, the pid's append, never)
 * and the members already held (0, 1, 5): no append starts once spent() has said true, a pid is recorded exactly when its
 * handle is, and a handle that is not kept is closed once. */
TEST(BatchWorkerPool, AKeepWhoseHandleAppendEndsAfterTheWaitStartsNoPidAppend)
{
    typedef BatchWorkerPool::CensusRead R;
    void *const handle = reinterpret_cast<void *>(quintptr(0x9000));
    {
        QVector<void *> members;
        QVector<quint32> memberPids;
        bool late = false;
        const auto spent = [&]() {
            if (!members.isEmpty()) late = true; /* the handle's append ended at 3025 ms */
            return BatchWorkerPool::treeWaitBudgetMs(3000, late ? 3025 : 2998) <= 0;
        };
        int closed = 0;
        QVector<quint32> owed;
        const bool whole = BatchWorkerPool::takeCensus(
            [](quint32, QVector<quint32> &pids, quint32 &assigned) { pids << 9000u; assigned = 1; return R::Whole; },
            [&](quint32 pid) {
                return BatchWorkerPool::holdPid(
                    pid, [&](quint32 p) { return memberPids.contains(p); },
                    [&](quint32, unsigned long &error) -> void * { error = 0; return handle; },
                    [](void *, bool &in) { in = true; return true; }, [&](void *) { ++closed; },
                    [&](void *h, quint32 p) {
                        BatchWorkerPool::keepMember(members, memberPids, h, p, [&](void *) { ++closed; }, spent);
                    },
                    spent);
            },
            spent, owed);
        ASSERT_TRUE(memberPids.isEmpty());
        ASSERT_TRUE(members.isEmpty());
        ASSERT_EQ(1, closed);
        ASSERT_TRUE(owed == QVector<quint32>() << 9000u);
        ASSERT_TRUE(!whole);
    }
    int points = 0;
    for (int crossAt = 0; crossAt < 4; ++crossAt) /* 0 before the keep, 1 the handle's append, 2 the pid's append, 3 never */
        for (int pre : { 0, 1, 5 })
        {
            QVector<void *> members;
            QVector<quint32> memberPids;
            for (int i = 0; i < pre; ++i)
            {
                members << reinterpret_cast<void *>(quintptr(0x1000 + 4 * i));
                memberPids << quint32(1000 + 4 * i);
            }
            bool late = crossAt == 0;
            int queries = 0;
            int queriesWhenLate = -1;
            const auto spent = [&]() {
                ++queries;
                if (crossAt == 1 && members.size() > pre) late = true;
                if (crossAt == 2 && memberPids.size() > pre) late = true;
                if (late && queriesWhenLate < 0) queriesWhenLate = queries;
                return late;
            };
            int closed = 0;
            BatchWorkerPool::keepMember(members, memberPids, handle, 9000u, [&](void *h) { ASSERT_TRUE(h == handle); ++closed; },
                                        spent);
            const bool kept = crossAt >= 2; /* the oracle: spent() said false before each append that ran */
            ASSERT_EQ(members.size(), memberPids.size());
            ASSERT_EQ(qsizetype(pre + (kept ? 1 : 0)), members.size());
            ASSERT_EQ(kept ? 0 : 1, closed);
            if (kept) ASSERT_TRUE(members.last() == handle && memberPids.last() == 9000u);
            for (int i = 0; i < pre; ++i) ASSERT_EQ(quint32(1000 + 4 * i), memberPids.at(i));
            if (!kept) ASSERT_EQ(queries, queriesWhenLate); /* nothing was asked, so nothing started, after the first true */
            ++points;
        }
    ASSERT_EQ(4 * 3, points);
}

/* r11, adversary f6ae05a8 A2 sibling (takeCensus's setup, owed.detach() then owed.reserve()): owed = [7000] shared with a
 * live copy; spent() says false before the detach, and the detach (an allocation) returns after the wait. owed's reserve
 * does not start: spent() is asked between the two, so owed keeps the capacity the detach gave it, and nothing is read.
 * TB-01 sweep over the setup step during which the wait passes (the detach, owed's reserve, never), owed before (1 or 3
 * pids) and the read listing 1 or 2: no setup step and no read starts after it, and owed is what it was. */
TEST(BatchWorkerPool, ACensusSetupWhoseDetachEndsAfterTheWaitStartsNoReserve)
{
    typedef BatchWorkerPool::CensusRead R;
    int points = 0;
    for (int crossAt = 0; crossAt < 3; ++crossAt) /* 0 the detach, 1 owed's reserve, 2 never */
        for (int before : { 1, 3 })
            for (int n : { 1, 2 })
            {
                QVector<quint32> owed;
                for (int i = 0; i < before; ++i) owed << quint32(7000 + 4 * i);
                const QVector<quint32> copy = owed; /* shared, so the census's detach allocates */
                const qsizetype most = owed.size() + qsizetype(BatchWorkerPool::censusFirstCapacity);
                ASSERT_TRUE(owed.capacity() < most);
                bool late = false;
                const auto spent = [&]() {
                    if (crossAt == 0 && owed.isDetached()) late = true;
                    if (crossAt == 1 && owed.capacity() >= most) late = true;
                    return late;
                };
                int reads = 0;
                const bool whole = BatchWorkerPool::takeCensus(
                    [&](quint32, QVector<quint32> &pids, quint32 &assigned) {
                        ++reads;
                        for (int i = 0; i < n; ++i) pids << quint32(9000 + 4 * i);
                        assigned = quint32(n);
                        return R::Whole;
                    },
                    [](quint32) { return true; }, spent, owed);
                if (crossAt == 2)
                {
                    ASSERT_EQ(1, reads);
                    ASSERT_TRUE(whole);
                    ASSERT_TRUE(owed.isEmpty());
                }
                else
                {
                    ASSERT_EQ(0, reads);
                    ASSERT_TRUE(!whole);
                    ASSERT_TRUE(owed == copy);
                }
                if (crossAt == 0) ASSERT_TRUE(owed.capacity() < most); /* owed's reserve never started */
                ++points;
            }
    ASSERT_EQ(3 * 2 * 2, points);
}

/* r11, advisory f6ae05a8 A3 (the json's input): holdPid(9000) at 2999 ms, not held; OpenProcess advances to 3025 ms and
 * fails with ERROR_INVALID_PARAMETER (87). That open ended after the wait, so it decides nothing (the pid stays owed), as
 * an open that returns a handle late already did. TB-01 sweep: an open starting at every ms from 2900 to 3100 in 5 ms
 * steps, opens of 0, 1, 10 and 25 ms, failing with 87 (Gone) or 5 (access denied, undecided): the pid is decided exactly
 * when the open returned before the 3000 ms deadline and said Gone; no handle is ever closed (none was opened). */
TEST(BatchWorkerPool, APidCheckWhoseFailedOpenEndsAfterTheWaitIsNotDecided)
{
    qint64 now = 2999;
    const auto spent = [&]() { return BatchWorkerPool::treeWaitBudgetMs(3000, now) <= 0; };
    int closed = 0;
    int kept = 0;
    ASSERT_TRUE(!BatchWorkerPool::holdPid(
        9000u, [](quint32) { return false; },
        [&](quint32, unsigned long &error) -> void * { now = 3025; error = 87; return nullptr; },
        [](void *, bool &in) { in = true; return true; }, [&](void *) { ++closed; }, [&](void *, quint32) { ++kept; },
        spent));
    ASSERT_EQ(0, closed);
    ASSERT_EQ(0, kept);
    int points = 0;
    for (qint64 start = 2900; start <= 3100; start += 5)
        for (int openMs : { 0, 1, 10, 25 })
            for (unsigned long openError : { 87ul, 5ul })
            {
                now = start;
                int opens = 0;
                const bool decided = BatchWorkerPool::holdPid(
                    9000u, [](quint32) { return false; },
                    [&](quint32, unsigned long &error) -> void * {
                        ++opens;
                        now += openMs;
                        error = openError;
                        return nullptr;
                    },
                    [](void *, bool &in) { in = true; return true; }, [&](void *) { ++closed; },
                    [&](void *, quint32) { ++kept; }, spent);
                ASSERT_EQ(start < 3000 ? 1 : 0, opens);
                ASSERT_EQ(start + openMs < 3000 && openError == 87ul, decided);
                ++points;
            }
    ASSERT_EQ(0, closed);
    ASSERT_EQ(0, kept);
    ASSERT_EQ(41 * 4 * 2, points);
}

/* r11, adversary 6a4baf9a A1 sibling (the union, BatchWorkerPool.cpp:291): a Short read of 64 then a Whole read of 4096
 * distinct pids; the last lookup for a repeat ends at 3025 ms. Its append must not start: spent() is asked between each
 * lookup that finds a new pid and its append, as well as before each pid. Lookups are not seams, so this is pinned by the
 * queries: from the end of a read to its first hold, the census asks spent() 3 + u + f times, u the pids it unites (the
 * owed, then the listed) and f the new ones among them (one more query per new pid than per repeat). Scaling pin over
 * listed n = 1, 2, 4, 64, 256, each listed once or twice, nothing or [7000] owed before. */
TEST(BatchWorkerPool, TheUnionAsksTheDeadlineBetweenEachLookupAndItsAppend)
{
    typedef BatchWorkerPool::CensusRead R;
    int points = 0;
    for (int n : { 1, 2, 4, 64, 256 })
        for (bool twice : { false, true })
            for (bool owedBefore : { false, true })
            {
                QVector<quint32> owed;
                if (owedBefore) owed << 7000u;
                int queries = 0;
                int queriesAtRead = -1;
                int queriesAtFirstHold = -1;
                BatchWorkerPool::takeCensus(
                    [&](quint32, QVector<quint32> &pids, quint32 &assigned) {
                        for (int i = 0; i < n; ++i) pids << quint32(9000 + 4 * i);
                        if (twice)
                            for (int i = 0; i < n; ++i) pids << quint32(9000 + 4 * i);
                        assigned = quint32(n);
                        if (queriesAtRead < 0) queriesAtRead = queries;
                        return R::Whole;
                    },
                    [&](quint32) {
                        if (queriesAtFirstHold < 0) queriesAtFirstHold = queries;
                        return true;
                    },
                    [&]() { ++queries; return false; }, owed);
                const int united = (owedBefore ? 1 : 0) + n * (twice ? 2 : 1);
                const int fresh = (owedBefore ? 1 : 0) + n;
                ASSERT_EQ(3 + united + fresh, queriesAtFirstHold - queriesAtRead);
                ++points;
            }
    ASSERT_EQ(5 * 2 * 2, points);
}

/* r12, adversary a3864a6e A1 (the json's input: stopAndWaitAll(3000), the budget sampled at 2990 ms, the thread
 * descheduled until 3005 ms before its wait starts). No code can stop a call its thread starts late, so the bound is on
 * what a late call may cost: each process wait is handed at most waitSliceMs, sampled right before it, so a wait that
 * starts late asks for at most waitSliceMs from then on (these fake waits end when asked). The old one was handed all: a
 * deschedule right after a sample at 0 ms ran it to twice the budget. TB-01 sweep: waitMs 100 and 3000; the clock at the
 * first sample 0, 50, waitMs-10 or waitMs-1; a deschedule of 0, 1, 5, 9, 10, 11, 15, 50, 500, waitMs or waitMs+100 ms
 * before the 1st, 2nd or 5th wait; the process ending never, at 5 ms, at waitMs-1 or at waitMs+5. Every wait asks at most
 * waitSliceMs and starts only after a sample that left budget; the last ends no later than waitSliceMs past the later of
 * the deadline and the thread's last resume; the answer is whether a wait saw the process end. */
TEST(BatchWorkerPool, AProcessWaitStartedLateEndsWithinOneSliceOfItsResume)
{
    int points = 0;
    for (int waitMs : { 100, 3000 })
        for (qint64 start : { qint64(0), qint64(50), qint64(waitMs - 10), qint64(waitMs - 1) })
            for (int desched : { 0, 1, 5, 9, 10, 11, 15, 50, 500, waitMs, waitMs + 100 })
                for (int at : { 1, 2, 5 })
                    for (qint64 endsAt : { qint64(-1), qint64(5), qint64(waitMs - 1), qint64(waitMs + 5) })
                    {
                        qint64 now = start;
                        int calls = 0;
                        qint64 resumed = start;
                        bool sawEnd = false;
                        bool sampledLate = false;
                        int widest = 0;
                        const auto elapsed = [&]() { return now; };
                        const auto waitFor = [&](int ms) {
                            ++calls;
                            if (now >= waitMs) sampledLate = true; /* the sample right before this call left nothing */
                            if (calls == at) now += desched;       /* descheduled between that sample and the call */
                            resumed = now;
                            widest = qMax(widest, ms);
                            if (endsAt >= 0 && now + ms >= endsAt)
                            {
                                if (endsAt > now) now = endsAt;
                                sawEnd = true;
                                return true;
                            }
                            now += ms;
                            return false;
                        };
                        const bool finished = BatchWorkerPool::waitProcess(waitMs, elapsed, waitFor);
                        const int slice = BatchWorkerPool::waitSliceMs;
                        ASSERT_TRUE(widest <= slice);
                        ASSERT_TRUE(!sampledLate);
                        ASSERT_TRUE(now <= qMax(qint64(waitMs), resumed) + slice);
                        ASSERT_EQ(sawEnd, finished);
                        ++points;
                    }
    ASSERT_EQ(2 * 4 * 11 * 3 * 4, points);
}

namespace {

/* One census as settle() takes it (takeCensus over holdPid and keepMember, spent = settleTickSpent on the tick's clock),
 * n pids owed, every native call a seam with a time of its own. The seams only record: takeCensus catches what they throw. */
struct SettleTick
{
    enum Read { WholeEmpty, FailedRead, WholeListingTheOwed };
    enum Member { InJob, InJobSlowKeep, OtherJob, Unread, Throws };
    enum Step { None, Opened, MemberRead, Kept };

    int read = WholeEmpty;
    int readMs = 0;
    int n = 1;
    int openMs = 0;
    unsigned long openError = 0; /* 0: the open gives a handle */
    int member = InJob;
    int memberMs = 0;
    int closeMs = 0;

    QVector<quint32> pids;
    QVector<quint32> owed;
    QVector<void *> members;
    QVector<quint32> memberPids;
    QVector<quint32> cut; /* pids whose check ended after the deadline */
    qint64 now = 0;
    int longest = 0;    /* the longest step that started before the deadline */
    int lateStarts = 0; /* reads, opens, membership reads and keeps that started after it */
    int lateCloses = 0;
    int lateClosesInOneHold = 0;
    int lateCloseAfter = None;
    int opened = 0;
    int closed = 0;

    static int keepMs() { return 2; }
    bool late() const { return BatchWorkerPool::settleTickSpent(now); }
    void step(int ms)
    {
        if (late()) ++lateStarts;
        else longest = qMax(longest, ms);
        now += ms;
    }
    void run()
    {
        typedef BatchWorkerPool::CensusRead R;
        for (int i = 0; i < n; ++i) pids << quint32(9000 + 4 * i);
        owed = pids;
        int last = None;
        int lateClosesHere = 0;
        const std::function<bool()> spent = [&]() { return late(); };
        const std::function<void(void *)> close = [&](void *) {
            ++closed;
            if (late())
            {
                ++lateCloses;
                lateClosesInOneHold = qMax(lateClosesInOneHold, ++lateClosesHere);
                lateCloseAfter = last;
            }
            else longest = qMax(longest, closeMs);
            now += closeMs;
        };
        BatchWorkerPool::takeCensus(
            [&](quint32, QVector<quint32> &listed, quint32 &assigned) {
                step(readMs);
                assigned = 0;
                if (read == FailedRead) return R::Failed;
                if (read == WholeListingTheOwed)
                {
                    listed << pids;
                    assigned = quint32(n);
                }
                return R::Whole;
            },
            [&](quint32 pid) {
                lateClosesHere = 0;
                const auto check = [&]() {
                    return BatchWorkerPool::holdPid(
                        pid, [&](quint32 p) { return memberPids.contains(p); },
                        [&](quint32, unsigned long &error) -> void * {
                            step(openMs);
                            last = Opened;
                            error = openError;
                            if (openError != 0) return nullptr;
                            ++opened;
                            return reinterpret_cast<void *>(quintptr(0x1000 + 4 * opened));
                        },
                        [&](void *, bool &in) {
                            step(memberMs);
                            last = MemberRead;
                            if (member == Throws) throw std::bad_alloc();
                            in = member == InJob || member == InJobSlowKeep;
                            return member != Unread;
                        },
                        close,
                        [&](void *h, quint32 p) {
                            step(member == InJobSlowKeep ? keepMs() : 0);
                            last = Kept;
                            BatchWorkerPool::keepMember(members, memberPids, h, p, close, spent);
                        },
                        spent);
                };
                bool decided = false;
                try
                {
                    decided = check();
                }
                catch (...)
                {
                    if (late()) cut << pid;
                    throw;
                }
                if (late()) cut << pid;
                return decided;
            },
            spent, owed);
    }
    /* the read listed the owed pids, so a hand-over leaves owed longer than its n distinct pids */
    bool handedOver() const { return owed.size() > n; }
    /* the bound settleTickSpent states, and that what was cut short is not lost */
    void check() const
    {
        const int tickMs = BatchWorkerPool::settleTickMs;
        ASSERT_EQ(0, lateStarts);
        ASSERT_TRUE(lateClosesInOneHold <= 1);
        ASSERT_TRUE(lateCloses <= 1);
        ASSERT_TRUE(now < tickMs + longest + (lateCloses > 0 ? closeMs : 0));
        ASSERT_EQ(opened, closed + int(members.size())); /* no handle leaks, none is closed twice */
        for (quint32 p : cut) ASSERT_TRUE(owed.contains(p));
        ASSERT_TRUE(lateCloses == 0 || !handedOver()); /* one or the other, never both */
        if (handedOver()) ASSERT_EQ(2 * n, int(owed.size())); /* one list, handed over once (adversary 0358f282 A3) */
        for (quint32 p : pids)
            ASSERT_TRUE(owed.contains(p) || memberPids.contains(p) || openError == 87ul
                        || (openError == 0ul && member == OtherJob));
    }
};

} // namespace

/* r12, adversary a3864a6e A2 (the json's input: worker 8000 has finished, owedPids [9000], the job counts no active
 * process, each census read is Whole and empty, each OpenProcess(9000) is denied after 25 ms). settle() is a timer on the
 * UI thread; with no deadline its census asked the job censusReads times and opened 9000 each time: 100 ms per tick. A
 * tick now has settleTickMs (settleTickSpent). r17, sol key r16: its sweep gave CloseHandle no time, so it could not see
 * that a handle given or checked late is closed after the deadline. The bound is the one settleTickSpent
 * states. Sol's two inputs are the literal rows. TB-01 sweep and scaling pin: opens of 0, 1, 3,
 * 9, 10, 11, 25 and 100 ms that are denied (5), find the object freed (87) or give a handle; reads that are Whole and
 * empty, Failed, or Whole listing the owed, taking 0, 3 or 25 ms; n = 1, 2, 4, 8, 16 or 64 pids owed; and for an open that
 * gives a handle, membership reads of 0, 3 and 12 ms that say this job (its keep taking 0 or 2 ms), another job, fail or
 * throw, and closes of 0, 1, 4 and 25 ms. No read, open, membership read or keep starts after the deadline; at most one
 * close does, whatever n is; the pid whose check was cut stays owed; every handle is held or closed once; and a tick whose
 * read and checks fit in settleTickMs decides every pid that can be decided. */
TEST(BatchWorkerPool, ASettleTickStartsNoCensusStepPastItsBudget)
{
    typedef SettleTick T;
    const int tickMs = BatchWorkerPool::settleTickMs;
    {
        T tick; /* the open runs from 9 to 11 ms, its close from 11 to 15 ms */
        tick.readMs = 9;
        tick.openMs = 2;
        tick.closeMs = 4;
        tick.run();
        tick.check();
        ASSERT_EQ(qint64(15), tick.now);
        ASSERT_EQ(1, tick.lateCloses);
        ASSERT_EQ(int(T::Opened), tick.lateCloseAfter);
        ASSERT_TRUE(tick.owed == QVector<quint32>() << 9000u);
    }
    {
        T tick; /* the membership read runs from 9 to 12 ms, the close from 12 to 16 ms */
        tick.readMs = 9;
        tick.memberMs = 3;
        tick.closeMs = 4;
        tick.run();
        tick.check();
        ASSERT_EQ(qint64(16), tick.now);
        ASSERT_EQ(1, tick.lateCloses);
        ASSERT_EQ(int(T::MemberRead), tick.lateCloseAfter);
        ASSERT_TRUE(tick.owed == QVector<quint32>() << 9000u);
    }
    int points = 0;
    int lateCloseAfter[4] = { 0, 0, 0, 0 };
    int handOvers = 0;
    const auto sweep = [&](int openMs, unsigned long openError, int read, int readMs, int n, int member, int memberMs,
                           int closeMs) {
        T tick;
        tick.openMs = openMs;
        tick.openError = openError;
        tick.read = read;
        tick.readMs = readMs;
        tick.n = n;
        tick.member = member;
        tick.memberMs = memberMs;
        tick.closeMs = closeMs;
        tick.run();
        tick.check();
        const bool gives = openError == 0ul;
        const bool decidable = openError == 87ul || (gives && member != T::Unread && member != T::Throws);
        const int perPid = openMs + (gives ? memberMs : 0) + (gives && member == T::InJobSlowKeep ? T::keepMs() : 0)
                         + (gives && member != T::InJob && member != T::InJobSlowKeep ? closeMs : 0);
        if (decidable && readMs + n * perPid < tickMs) ASSERT_TRUE(tick.owed.isEmpty());
        ++lateCloseAfter[tick.lateCloseAfter];
        if (tick.handedOver()) ++handOvers;
        ++points;
    };
    for (int openMs : { 0, 1, 3, 9, 10, 11, 25, 100 })
        for (int read : { int(T::WholeEmpty), int(T::FailedRead), int(T::WholeListingTheOwed) })
            for (int readMs : { 0, 3, 25 })
                for (int n : { 1, 2, 4, 8, 16, 64 })
                {
                    for (unsigned long openError : { 5ul, 87ul }) sweep(openMs, openError, read, readMs, n, T::InJob, 0, 0);
                    for (int member : { int(T::InJob), int(T::InJobSlowKeep), int(T::OtherJob), int(T::Unread), int(T::Throws) })
                        for (int memberMs : { 0, 3, 12 })
                            for (int closeMs : { 0, 1, 4, 25 }) sweep(openMs, 0ul, read, readMs, n, member, memberMs, closeMs);
                }
    ASSERT_EQ(8 * 3 * 3 * 6 * (2 + 5 * 3 * 4), points);
    /* each way to a late close is in the sweep: after a late open, a late membership read and a late keep; so is the other
     * cleanup, the hand-over of a late read's list to owed */
    ASSERT_TRUE(lateCloseAfter[T::Opened] > 0 && lateCloseAfter[T::MemberRead] > 0 && lateCloseAfter[T::Kept] > 0);
    ASSERT_TRUE(handOvers > 0);
}

/* r12, adversary ab7a74ac A1 (the json's input: a settle tick whose JobObjectBasicProcessIdList query starts at 8 ms and
 * returns Whole at 12 ms listing [8000, 9000]; the shutdown analogue returns at 3005 of 3000 ms). What the Windows read
 * collects from a returned query goes through listedPids, which asks spent() before each append: a query that ended after
 * the wait collects nothing and answers Failed. TB-01 sweep: the wait passing before the 1st to the (count+2)th query of
 * spent(), lists of 0, 1, 2, 64 and 65 pids with room for 64, the query whole, short (ERROR_MORE_DATA) or failed (5): no
 * append starts once spent() has said true, an answer given after it is Failed, and one given before it is the list. */
TEST(BatchWorkerPool, ACensusReadCollectsNothingOnceTheWaitIsSpent)
{
    typedef BatchWorkerPool::CensusRead R;
    {
        const quintptr ids[] = { 8000u, 9000u };
        qint64 tickMs = 12;
        QVector<quint32> pids;
        pids.reserve(64);
        quint32 assigned = 0;
        ASSERT_TRUE(R::Failed == BatchWorkerPool::listedPids(true, 0, 2, ids, 2, 64, pids, assigned,
                                                             [&]() { return BatchWorkerPool::settleTickSpent(tickMs); }));
        ASSERT_TRUE(pids.isEmpty());
        qint64 now = 3005;
        ASSERT_TRUE(R::Failed == BatchWorkerPool::listedPids(true, 0, 2, ids, 2, 64, pids, assigned,
                                                             [&]() { return BatchWorkerPool::treeWaitBudgetMs(3000, now) <= 0; }));
        ASSERT_TRUE(pids.isEmpty());
    }
    int points = 0;
    for (int count : { 0, 1, 2, 64, 65 })
        for (int flipAt = 1; flipAt <= count + 2; ++flipAt)
            for (int how : { 0, 1, 2 }) /* whole, short (234), failed (5) */
            {
                QVector<quintptr> ids;
                for (int i = 0; i < count; ++i) ids << quintptr(9000 + 4 * i);
                QVector<quint32> pids;
                pids.reserve(64);
                quint32 assigned = 77;
                int queries = 0;
                bool flipped = false;
                qsizetype sizeAtFlip = -1;
                const auto spent = [&]() {
                    if (++queries >= flipAt && !flipped)
                    {
                        flipped = true;
                        sizeAtFlip = pids.size();
                    }
                    return flipped;
                };
                const R answer = BatchWorkerPool::listedPids(how == 0, how == 1 ? 234ul : 5ul, quint32(count), ids.constData(),
                                                             quint32(count), 64, pids, assigned, spent);
                const int listedNow = count < 64 ? count : 64;
                if (how == 2)
                    ASSERT_TRUE(answer == R::Failed);
                else
                {
                    ASSERT_TRUE(queries >= 1); /* asked before any append, also of an empty list */
                    if (flipped)
                    {
                        /* r12, adversary b321b1b4 A2: what was collected before the wait passed is kept (Short), so
                         * takeCensus hands it to owed; only a list cut before its first append answers Failed */
                        ASSERT_TRUE(answer == (sizeAtFlip == 0 ? R::Failed : R::Short));
                        ASSERT_EQ(sizeAtFlip, pids.size());
                    }
                    else
                    {
                        ASSERT_TRUE(answer == (how == 0 ? R::Whole : R::Short));
                        ASSERT_EQ(listedNow, int(pids.size()));
                        ASSERT_EQ(quint32(count), assigned);
                    }
                }
                ++points;
            }
    ASSERT_EQ(3 * (2 + 3 + 4 + 66 + 67), points);
}

/* r12, adversary b321b1b4 A2 (the json's input: a whole kill census held 8004; a settle census queries the job, which
 * lists [9000] (assigned 1); 9000 is appended at 8.8 ms and the next check is at 12 ms). The collected 9000 was dropped
 * (the cut list answered Failed and takeCensus clears a Failed read), so a later tick with accounting at zero and 8004
 * signaled released the slot while 9000 ran. A pid collected before the wait passes now stays owed. Sweep: lists of 1, 2,
 * 3, 64 and 65 pids with room for 64, the wait passing at the 1st to the (count+2)th check inside the collecting, nothing
 * or [7000] owed before: every pid collected is owed afterwards, owed holds at most its distinct pids plus the one list
 * (r13, adversary ba7e2e4d A1: the hand-over makes no lookup), what was owed stays owed, and a tree that owes a pid is not
 * gone. */
TEST(BatchWorkerPool, APidCollectedBeforeTheWaitPassesStaysOwed)
{
    typedef BatchWorkerPool::CensusRead R;
    const auto never = []() { return false; };
    int points = 0;
    for (int count : { 1, 2, 3, 64, 65 })
        for (int flipAt = 1; flipAt <= count + 2; ++flipAt)
            for (bool owedBefore : { false, true })
            {
                QVector<quintptr> ids;
                for (int i = 0; i < count; ++i) ids << quintptr(9000 + 4 * i);
                QVector<quint32> owed;
                if (owedBefore) owed << 7000u;
                bool flipped = false;
                int checks = 0;
                QVector<quint32> collected;
                const auto readSpent = [&]() {
                    if (++checks >= flipAt) flipped = true;
                    return flipped;
                };
                BatchWorkerPool::takeCensus(
                    [&](quint32 capacity, QVector<quint32> &pids, quint32 &assigned) {
                        const R answer = BatchWorkerPool::listedPids(true, 0, quint32(count), ids.constData(), quint32(count),
                                                                     capacity, pids, assigned, readSpent);
                        collected = pids;
                        return answer;
                    },
                    [](quint32) { return false; }, [&]() { return flipped; }, owed);
                for (quint32 p : collected) ASSERT_TRUE(owed.contains(p));
                /* r13 (adversary ba7e2e4d A1): a late hand-over appends with no lookup, so a pid an earlier attempt left
                 * owed may be owed twice until the next census's setup; owed holds at most its distinct pids plus one list */
                QVector<quint32> distinct;
                for (quint32 p : owed)
                    if (!distinct.contains(p)) distinct << p;
                ASSERT_TRUE(owed.size() <= distinct.size() + collected.size());
                if (owedBefore) ASSERT_TRUE(owed.contains(7000u));
                if (!collected.isEmpty())
                    ASSERT_TRUE(!BatchWorkerPool::treeGone(false, !owed.isEmpty(), false, QVector<void*>(), never));
                ++points;
            }
    ASSERT_EQ(2 * (3 + 4 + 5 + 66 + 67), points);
}

/* r12, adversary ab7a74ac A2 (the json's input: owed = [9000]; on each settle tick the only listed pid is 9000, and the
 * Whole read listing it ends after the tick's budget). The late read's pids were handed to owed with no lookup, so after N
 * ticks 9000 was owed N+1 times and every later census sized its room and walked its union on that length. r13 (adversary
 * ba7e2e4d A1): the hand-over still appends with no lookup (nothing searches owed after the deadline), and the next
 * census's setup removes the repeats before its read (dedupOwed), so owed no longer grows: here it is [9000, 9000] after
 * every tick, the one owed pid plus one list. Property sweep over every step a census can be cut at (the wait first seen
 * at the 1st to the 40th query of spent()), on 1 to 4 successive censuses cut at the same step, owed before [], [9000] or
 * [9000, 7000], a read listing [9000], [9000, 9004] or [9000, 9000], every hold undecided: owed holds at most its distinct
 * pids plus one list; it keeps every pid it owed before; and once a read ran it holds every pid that read listed. */
TEST(BatchWorkerPool, ACensusCutAtTheSameStepNeverGrowsOwed)
{
    typedef BatchWorkerPool::CensusRead R;
    {
        QVector<quint32> owed;
        owed << 9000u;
        for (int tick = 1; tick <= 5; ++tick)
        {
            qint64 now = 8;
            ASSERT_TRUE(!BatchWorkerPool::takeCensus(
                [&](quint32, QVector<quint32> &pids, quint32 &assigned) { pids << 9000u; assigned = 1; now = 12; return R::Whole; },
                [](quint32) { return false; }, [&]() { return BatchWorkerPool::settleTickSpent(now); }, owed));
            ASSERT_TRUE(owed == QVector<quint32>() << 9000u << 9000u);
        }
    }
    int points = 0;
    for (int flipAt = 1; flipAt <= 40; ++flipAt)
        for (int censuses = 1; censuses <= 4; ++censuses)
            for (int before : { 0, 1, 2 })
                for (int listing : { 0, 1, 2 })
                {
                    QVector<quint32> owedBefore;
                    if (before >= 1) owedBefore << 9000u;
                    if (before >= 2) owedBefore << 7000u;
                    QVector<quint32> listed;
                    listed << 9000u;
                    if (listing == 1) listed << 9004u;
                    if (listing == 2) listed << 9000u;
                    QVector<quint32> owed = owedBefore;
                    bool readRan = false;
                    for (int c = 0; c < censuses; ++c)
                    {
                        int queries = 0;
                        BatchWorkerPool::takeCensus(
                            [&](quint32, QVector<quint32> &pids, quint32 &assigned) {
                                readRan = true;
                                pids << listed;
                                assigned = quint32(listed.size());
                                return R::Whole;
                            },
                            [](quint32) { return false; }, [&]() { return ++queries >= flipAt; }, owed);
                    }
                    QVector<quint32> distinct;
                    for (quint32 p : owedBefore + listed)
                        if (!distinct.contains(p)) distinct << p;
                    ASSERT_TRUE(owed.size() <= distinct.size() + listed.size());
                    for (quint32 p : owedBefore) ASSERT_TRUE(owed.contains(p));
                    if (readRan)
                        for (quint32 p : listed) ASSERT_TRUE(owed.contains(p));
                    ++points;
                }
    ASSERT_EQ(40 * 4 * 3 * 3, points);
}

/* r12, adversary ab7a74ac A3 (POSIX sibling, BatchWorkerPool.cpp treeSettled): a settle tick whose kill(-pid, 0) answers
 * ESRCH after the tick's budget must not release the slot on that answer; treeSettled ignored spent() off Windows. On every
 * platform, nothing is settled once the wait is spent, also with no handle to wait for; before it, an empty tree with no
 * active process is. treeGone follows. */
TEST(BatchWorkerPool, ATreeIsNeverSettledOnceTheWaitIsSpent)
{
    const auto always = []() { return true; };
    const auto never = []() { return false; };
    ASSERT_TRUE(!BatchWorkerPool::treeSettled(false, QVector<void*>(), always));
    ASSERT_TRUE(BatchWorkerPool::treeSettled(false, QVector<void*>(), never));
    ASSERT_TRUE(!BatchWorkerPool::treeSettled(true, QVector<void*>(), never));
    ASSERT_TRUE(!BatchWorkerPool::treeGone(false, false, false, QVector<void*>(), always));
    ASSERT_TRUE(BatchWorkerPool::treeGone(false, false, false, QVector<void*>(), never));
    qint64 tickMs = 12;
    ASSERT_TRUE(!BatchWorkerPool::treeSettled(false, QVector<void*>(), [&]() { return BatchWorkerPool::settleTickSpent(tickMs); }));
}

/* r13, adversary ba7e2e4d A1 (the json's input: a settle tick, owed = [7000], a query listing [9000] (assigned 1) whose
 * append ends at 8.8 ms, the next check at 12 ms). The read ended after the tick's budget, so its pids are handed to owed.
 * That hand-over looked each pid up in owed first, so disjoint lists cost |pids| x |owed| visits after the cut. It now
 * appends the list as it is: no lookup starts once the wait is spent (the dedup runs before the next read, see
 * ACensusDedupsOwedBeforeItsReadAndStopsAtTheDeadline). Property over every owed and every list of 0 to 3 pids drawn from
 * {7000, 9000, 9004} (repeats and overlaps included): owed afterwards is exactly owed before followed by the list, and
 * with room for the list its room and storage are unchanged (no allocation). Through takeCensus, a late read's list is
 * handed over the same way, also when it repeats a pid already owed. */
TEST(BatchWorkerPool, AHandOverAfterTheWaitMakesNoLookup)
{
    typedef BatchWorkerPool::CensusRead R;
    {
        QVector<quint32> owed;
        owed << 7000u;
        qint64 tickMs = 8;
        const auto late = [&](quint32, QVector<quint32> &pids, quint32 &assigned) {
            pids << 9000u;
            assigned = 1;
            tickMs = 12;
            return R::Whole;
        };
        const auto spent = [&]() { return BatchWorkerPool::settleTickSpent(tickMs); };
        ASSERT_TRUE(!BatchWorkerPool::takeCensus(late, [](quint32) { return false; }, spent, owed));
        ASSERT_TRUE(owed == QVector<quint32>() << 7000u << 9000u);
        owed.clear();
        owed << 9000u;
        tickMs = 8;
        ASSERT_TRUE(!BatchWorkerPool::takeCensus(late, [](quint32) { return false; }, spent, owed));
        ASSERT_TRUE(owed == QVector<quint32>() << 9000u << 9000u); /* appended as it is: no lookup ran */
    }
    const quint32 pool[] = { 7000u, 9000u, 9004u };
    QVector<QVector<quint32>> lists;
    for (int len = 0; len <= 3; ++len)
    {
        int total = 1;
        for (int k = 0; k < len; ++k) total *= 3;
        for (int code = 0; code < total; ++code)
        {
            QVector<quint32> l;
            for (int k = 0, c = code; k < len; ++k, c /= 3) l << pool[c % 3];
            lists << l;
        }
    }
    ASSERT_EQ(40, int(lists.size()));
    int points = 0;
    for (const QVector<quint32> &before : lists)
        for (const QVector<quint32> &pids : lists)
        {
            QVector<quint32> owed = before;
            owed.reserve(before.size() + pids.size());
            const qsizetype room = owed.capacity();
            const quint32 *data = owed.constData();
            BatchWorkerPool::handOver(owed, pids);
            ASSERT_TRUE(owed == before + pids);
            ASSERT_EQ(room, owed.capacity());
            if (room > 0) ASSERT_TRUE(data == owed.constData());
            ++points;
        }
    ASSERT_EQ(40 * 40, points);
}

/* r13, adversary ba7e2e4d A1 (the class: no lookup once the wait is spent). With the hand-over a plain append, a census
 * cut after its read may leave a pid owed twice; the next census's setup (dedupOwed, before its read) leaves owed holding
 * each pid once. It asks spent() before each pid's lookup and between a lookup that finds a new pid and its write, so no
 * step starts once the wait is spent, and it compacts in place: it never allocates, and a cut leaves owed as long as it
 * was, every pid still in it. Property against an oracle (the pids in first-seen order) over every owed of 0 to 5 pids
 * drawn from {7000, 9000, 9004} and the wait passing at the 1st to the (2n+3)th query (that is, never): once spent() has
 * said true it is not asked again; a cut answers false with owed as long as before and holding every pid it held; a run
 * to the end answers true with owed equal to the oracle; owed's room and storage never change. */
TEST(BatchWorkerPool, ACensusDedupsOwedBeforeItsReadAndStopsAtTheDeadline)
{
    {
        QVector<quint32> owed;
        owed << 9000u << 9000u;
        owed.detach();
        ASSERT_TRUE(BatchWorkerPool::dedupOwed(owed, []() { return false; }));
        ASSERT_TRUE(owed == QVector<quint32>() << 9000u);
    }
    const quint32 pool[] = { 7000u, 9000u, 9004u };
    int points = 0;
    int expectedPoints = 0;
    for (int len = 0; len <= 5; ++len)
    {
        int total = 1;
        for (int k = 0; k < len; ++k) total *= 3;
        expectedPoints += total * (2 * len + 3);
        for (int code = 0; code < total; ++code)
            for (int flipAt = 1; flipAt <= 2 * len + 3; ++flipAt)
            {
                QVector<quint32> before;
                for (int k = 0, c = code; k < len; ++k, c /= 3) before << pool[c % 3];
                QVector<quint32> oracle;
                for (quint32 p : before)
                    if (!oracle.contains(p)) oracle << p;
                QVector<quint32> owed = before;
                owed.detach();
                const qsizetype room = owed.capacity();
                const quint32 *data = owed.constData();
                int queries = 0;
                int afterTrue = 0;
                bool flipped = false;
                const bool ran = BatchWorkerPool::dedupOwed(owed, [&]() {
                    if (flipped) ++afterTrue;
                    if (++queries >= flipAt) flipped = true;
                    return flipped;
                });
                ASSERT_EQ(0, afterTrue);
                ASSERT_EQ(!flipped, ran);
                if (ran)
                    ASSERT_TRUE(owed == oracle);
                else
                {
                    ASSERT_EQ(before.size(), owed.size());
                    for (quint32 p : before) ASSERT_TRUE(owed.contains(p));
                }
                ASSERT_EQ(room, owed.capacity());
                if (len > 0) ASSERT_TRUE(data == owed.constData());
                ++points;
            }
    }
    ASSERT_EQ(expectedPoints, points);
}

/* r13, adversary ba7e2e4d A1 (the bound; a control that holds before and after the change): with the hand-over a plain
 * append and the dedup in the setup, censuses cut at the same step any number of times never grow owed past its distinct
 * pids plus one read's list. Scaling pin over 1, 2, 4, 8 and 16 successive censuses, each cut at the 1st to the 40th query
 * of spent(), owed before [], [9000] or [9000, 7000], a read listing [9000], [9000, 9004] or [9000, 9000], every hold
 * undecided: owed's length after every census is at most the distinct pids of owed before and the list plus the list's
 * length (the same bound at 16 censuses as at 1), every pid owed before is still owed, and once a read ran every pid it
 * listed is owed. */
TEST(BatchWorkerPool, ACutCensusNeverGrowsOwedPastItsDistinctPidsPlusOneList)
{
    typedef BatchWorkerPool::CensusRead R;
    int points = 0;
    for (int flipAt = 1; flipAt <= 40; ++flipAt)
        for (int censuses : { 1, 2, 4, 8, 16 })
            for (int before : { 0, 1, 2 })
                for (int listing : { 0, 1, 2 })
                {
                    QVector<quint32> owedBefore;
                    if (before >= 1) owedBefore << 9000u;
                    if (before >= 2) owedBefore << 7000u;
                    QVector<quint32> listed;
                    listed << 9000u;
                    if (listing == 1) listed << 9004u;
                    if (listing == 2) listed << 9000u;
                    QVector<quint32> distinct;
                    for (quint32 p : owedBefore + listed)
                        if (!distinct.contains(p)) distinct << p;
                    const int bound = int(distinct.size() + listed.size());
                    QVector<quint32> owed = owedBefore;
                    bool readRan = false;
                    int longest = 0;
                    for (int c = 0; c < censuses; ++c)
                    {
                        int queries = 0;
                        BatchWorkerPool::takeCensus(
                            [&](quint32, QVector<quint32> &pids, quint32 &assigned) {
                                readRan = true;
                                pids << listed;
                                assigned = quint32(listed.size());
                                return R::Whole;
                            },
                            [](quint32) { return false; }, [&]() { return ++queries >= flipAt; }, owed);
                        longest = qMax(longest, int(owed.size()));
                    }
                    ASSERT_TRUE(longest <= bound);
                    for (quint32 p : owedBefore) ASSERT_TRUE(owed.contains(p));
                    if (readRan)
                        for (quint32 p : listed) ASSERT_TRUE(owed.contains(p));
                    ++points;
                }
    ASSERT_EQ(40 * 5 * 3 * 3, points);
}

namespace {

/* r15 (sol key r14 on PR #1096): one tree's censuses and its release decision, through the functions trackMembers
 * (runCensus), killTree (killCensusLatch), settle() and the shutdown wait (lookAgain) use. The RED commit before this one
 * drove 5b141d83's product code with the same tests; only this rig differs. */
struct CensusRig
{
    /* The job's query: fills ids with at most capacity pids, answers whether the list is whole, else sets error */
    typedef std::function<bool(quint32 capacity, QVector<quintptr> &ids, unsigned long &error, quint32 &assigned)> Query;
    typedef std::function<bool(quint32 pid)> Hold;
    typedef std::function<bool()> Spent;

    BatchWorkerPool::CensusState state;
    bool killWhole = false;

    bool census(const Query &query, const Hold &hold, const Spent &spent)
    {
        const auto ask = [&](quint32 capacity, BatchWorkerPool::CensusState &tree, unsigned long &error, quint32 &assigned) {
            QVector<quintptr> ids;
            const bool whole = query(capacity, ids, error, assigned);
            tree.listed = QVector<quintptr>() << 0u << ids; /* the pids start after a header, as in the job's own list */
            tree.nextUnread = 1;
            tree.unreadEnd = 1 + int(ids.size());
            return whole;
        };
        return BatchWorkerPool::runCensus(state, ask, hold, spent);
    }
    void kill(const Query &query, const Hold &hold)
    {
        const bool whole = census(query, hold, []() { return false; });
        state.lost = BatchWorkerPool::killCensusLatch(state.lost, killWhole, whole);
        if (whole) killWhole = true;
    }
    bool gone(bool active, const Query &query, const Hold &hold, const Spent &spent)
    {
        return BatchWorkerPool::lookAgain(state, active, [&]() { census(query, hold, spent); }, QVector<void*>(), spent);
    }
};

/* A job on a fake clock. running: the processes not yet signaled. jobList: what the job lists now. listed: every pid a
 * query ever returned. A slot is given back when the rig says gone and no held process still runs (the handle waits). */
struct FakeTree
{
    CensusRig rig;
    QVector<quint32> running;
    QVector<quintptr> jobList;
    QVector<quint32> listed;
    QVector<quint32> held;
    int failingQueries = 0;  /* this many queries answer ERROR_ACCESS_DENIED before one succeeds */
    int queryMs = 0;
    int holdMs = 0;
    int cutAfterCopies = -1; /* the wait passes right after this many pids of a list were copied */
    int flipAt = 0;          /* the wait passes at this query of spent() */
    qint64 now = 0;
    qint64 deadline = BatchWorkerPool::settleTickMs;
    int asked = 0;
    int copyChecks = -1;     /* spent() queries since the last job query, -1 before one */
    int queries = 0;
    int lateStarts = 0;

    bool isSpent() const { return (flipAt > 0 && asked >= flipAt) || now >= deadline; }
    bool spent()
    {
        ++asked;
        if (copyChecks >= 0 && ++copyChecks > cutAfterCopies && cutAfterCopies >= 0) now = qMax(now, deadline + 2);
        return isSpent();
    }
    CensusRig::Query query()
    {
        return [this](quint32 capacity, QVector<quintptr> &ids, unsigned long &error, quint32 &assigned) {
            if (isSpent()) ++lateStarts;
            ++queries;
            copyChecks = 0;
            now += queryMs;
            if (failingQueries > 0)
            {
                --failingQueries;
                error = 5;
                return false;
            }
            ids = jobList.mid(0, int(capacity));
            assigned = quint32(jobList.size());
            for (quintptr id : ids)
                if (!listed.contains(quint32(id))) listed << quint32(id);
            error = jobList.size() > int(capacity) ? 234ul : 0ul;
            return error == 0ul;
        };
    }
    CensusRig::Hold hold()
    {
        return [this](quint32 pid) {
            if (isSpent()) ++lateStarts;
            now += holdMs;
            if (!isSpent() && !held.contains(pid)) held << pid;
            return !isSpent();
        };
    }
    bool heldOneRuns() const
    {
        for (quint32 pid : held)
            if (running.contains(pid)) return true;
        return false;
    }
    void kill()
    {
        rig.kill(query(), hold());
        now = 0;
    }
    /* one settle() tick, on a clock of its own; answers whether the slot is given back */
    bool tick(bool active)
    {
        now = 0;
        asked = 0;
        copyChecks = -1;
        return rig.gone(active, query(), hold(), [this]() { return spent(); }) && !heldOneRuns();
    }
};

/* Sol key r14's input: an earlier census holds 8000. A settle tick's query returns [8000, 9000] and the tick's 10 ms pass
 * before any pid is copied (12 ms), or after 8000 was. On the next ticks the job counts no active process and lists none,
 * 8000 is signaled and 9000 is not. The slot stays held until 9000 has ended too. */
void checkAListCutAfter(int copied)
{
    FakeTree tree;
    tree.running << 8000u << 9000u;
    tree.jobList << 8000u;
    tree.kill();
    ASSERT_TRUE(tree.held == QVector<quint32>() << 8000u);

    tree.jobList << 9000u;
    tree.queryMs = copied == 0 ? 12 : 9;
    tree.cutAfterCopies = copied;
    ASSERT_TRUE(!tree.tick(true));
    ASSERT_TRUE(tree.listed.contains(9000u));

    tree.queryMs = 0;
    tree.cutAfterCopies = -1;
    tree.jobList.clear();
    tree.running.removeAll(8000u);
    for (int i = 0; i < 3; ++i) ASSERT_TRUE(!tree.tick(false));
    tree.running.clear();
    ASSERT_TRUE(tree.tick(false));
    ASSERT_EQ(0, tree.lateStarts);
}

} // namespace

/* r15, sol key r14 on PR #1096: no pid of the list was copied before the tick was spent. */
TEST(BatchWorkerPool, AnEncoderInAListTheTickCutShortHoldsTheSlotUntilItEnds)
{
    checkAListCutAfter(0);
}

/* r15, sol key r14 on PR #1096: 8000 was copied, 9000 was not. */
TEST(BatchWorkerPool, AnEncoderAfterTheLastPidTheTickCopiedHoldsTheSlotUntilItEnds)
{
    checkAListCutAfter(1);
}

/* r15: a census that ended incomplete, whoever took it, holds the slot until a later one ends whole; the slot is then
 * given back on that tick. Every process has ended here, so nothing but the census holds it. Incomplete is a query that
 * fails (censusReads times per census) or one that returns after the tick; taken by 1, 2, 3 or 5 ticks in a row, or first
 * by the second kill census (finish(), after stop()'s whole one). */
TEST(BatchWorkerPool, TheSlotIsHeldFromAnIncompleteCensusUntilAWholeOne)
{
    for (bool late : { false, true })
        for (bool secondKill : { false, true })
            for (int ticks : { 1, 2, 3, 5 })
            {
                FakeTree tree;
                tree.jobList << 8000u;
                tree.kill();
                tree.jobList.clear();
                if (secondKill)
                {
                    tree.failingQueries = BatchWorkerPool::censusReads;
                    tree.kill();
                }
                tree.queryMs = late ? 12 : 0;
                int releases = 0;
                for (int i = 0; i < ticks; ++i)
                {
                    tree.failingQueries = late ? 0 : int(BatchWorkerPool::censusReads);
                    if (tree.tick(i == 0 && !secondKill)) ++releases;
                }
                /* the job counts nothing now, and one more census is incomplete */
                tree.failingQueries = late ? 0 : int(BatchWorkerPool::censusReads);
                if (tree.tick(false)) ++releases;
                ASSERT_EQ(0, releases);
                tree.failingQueries = 0;
                tree.queryMs = 0;
                ASSERT_TRUE(tree.tick(false));
                ASSERT_EQ(0, tree.lateStarts);
            }
}

/* r15 (control): nothing incomplete, nothing waited for. A job whose list is empty and a job that has already finished are
 * freed on the first tick after their whole kill census, with no further query; after an incomplete census, an empty job
 * is freed on the first whole one. */
TEST(BatchWorkerPool, AnEmptyOrFinishedJobIsFreedOnItsFirstWholeCensus)
{
    for (bool listsItsWorker : { false, true })
    {
        FakeTree tree;
        if (listsItsWorker) tree.jobList << 8000u;
        tree.kill();
        ASSERT_EQ(1, tree.queries);
        ASSERT_TRUE(tree.tick(false));
        ASSERT_EQ(1, tree.queries);
    }
    FakeTree tree;
    tree.kill();
    tree.failingQueries = BatchWorkerPool::censusReads;
    ASSERT_TRUE(!tree.tick(true));
    ASSERT_TRUE(tree.tick(false));
}

/* r15, TB-01 sweep of the blocker. 1 to 3 settle ticks are cut short, the job then counts and lists nothing, and what the
 * cut queries returned still runs. Cut at every query of spent() (1st to 60th for lists of 1, 2 and 3 pids, to the
 * (4n+60)th for 64, 65 and 130, which a first read of 64 lists whole, and short), and by time: queries of 0 to 100 ms and
 * pid checks of 0 to 25 ms on both sides of the 10 ms tick. The slot is never given back while a pid any query returned
 * runs; it is given back on the first tick after they ended; and no query or pid check starts once the tick is spent. */
TEST(BatchWorkerPool, NoCutOfACensusEverFreesTheSlotOfAProcessItsQueryReturned)
{
    int points = 0;
    int listedPoints = 0;
    const auto run = [&](FakeTree &tree, int n, int cuts) -> bool {
        const int flipAt = tree.flipAt;
        const int queryMs = tree.queryMs;
        const int holdMs = tree.holdMs;
        tree.flipAt = 0;
        tree.queryMs = tree.holdMs = 0;
        tree.running << 8000u;
        tree.jobList << 8000u;
        tree.kill();
        tree.flipAt = flipAt;
        tree.queryMs = queryMs;
        tree.holdMs = holdMs;
        tree.jobList.clear();
        tree.listed.clear();
        for (int i = 0; i < n; ++i)
        {
            tree.jobList << quintptr(9000 + 4 * i);
            tree.running << quint32(9000 + 4 * i);
        }
        for (int c = 0; c < cuts; ++c)
            if (tree.tick(true)) return false;
        tree.flipAt = 0;
        tree.queryMs = tree.holdMs = 0;
        tree.jobList.clear();
        tree.running.removeAll(8000u);
        ++points;
        if (tree.listed.isEmpty()) return tree.tick(false) && tree.lateStarts == 0; /* no query ran: residual r1 */
        ++listedPoints;
        for (int i = 0; i < 2; ++i)
            if (tree.tick(false)) return false;
        /* one at a time: the last listed process alone still holds the slot */
        const quint32 last = tree.listed.last();
        tree.running.clear();
        tree.running << last;
        if (tree.tick(false)) return false;
        tree.running.clear();
        return tree.tick(false) && tree.lateStarts == 0;
    };
    for (int n : { 1, 2, 3, 64, 65, 130 })
        for (int cuts : { 1, 2, 3 })
            for (int flipAt = 1; flipAt <= (n <= 3 ? 60 : 4 * n + 60); ++flipAt)
            {
                FakeTree tree;
                tree.flipAt = flipAt;
                ASSERT_TRUE(run(tree, n, cuts));
            }
    ASSERT_EQ(3 * (3 * 60 + 316 + 320 + 580), points);
    points = 0;
    for (int n : { 1, 2, 5, 65 })
        for (int cuts : { 1, 2, 3 })
            for (int queryMs : { 0, 1, 5, 9, 10, 11, 25, 100 })
                for (int holdMs : { 0, 1, 3, 9, 10, 11, 25 })
                {
                    FakeTree tree;
                    tree.queryMs = queryMs;
                    tree.holdMs = holdMs;
                    ASSERT_TRUE(run(tree, n, cuts));
                }
    ASSERT_EQ(4 * 3 * 8 * 7, points);
    ASSERT_TRUE(listedPoints > 4 * 3 * 8 * 7); /* most points returned a list: the sweep is not vacuous */
}

/* r15: the shutdown wait (waitForTree over the same decision) with an incomplete census. TB-01 sweep: the tree wait starts
 * at 2800 to 3050 ms of 3000 in 10 ms steps, queries take 0, 3, 10, 25 or 60 ms, and the first 0, 1 or 2 censuses fail, or
 * all of them. The tree is confirmed only by a census that ended whole before the deadline, never by one after it; a tree
 * whose censuses all fail is reported not exited; and the wait ends within its limit plus the one call it had started (no
 * check here opens a handle, so no close follows it; ASettleTickStartsNoCensusStepPastItsBudget has that case). */
TEST(BatchWorkerPool, TheShutdownWaitConfirmsNoTreeWhoseCensusStayedIncomplete)
{
    int points = 0;
    for (int start = 2800; start <= 3050; start += 10)
        for (int queryMs : { 0, 3, 10, 25, 60 })
            for (int failing : { 0, 1, 2, 1000 })
            {
                FakeTree tree;
                tree.jobList << 8000u;
                tree.kill();
                tree.jobList.clear();
                tree.queryMs = queryMs;
                tree.failingQueries = failing * BatchWorkerPool::censusReads;
                const int failingAtStart = tree.failingQueries;
                const int queriesBefore = tree.queries;
                tree.deadline = 3000;
                tree.now = start;
                int probes = 0;
                const bool gone = BatchWorkerPool::waitForTree(
                    3000, [&]() { return tree.now; },
                    [&](const std::function<bool()> &spent) {
                        return tree.rig.gone(probes++ == 0, tree.query(), tree.hold(), spent) && !tree.heldOneRuns();
                    },
                    [&](int ms) { tree.now += ms; });
                if (gone)
                {
                    ASSERT_TRUE(tree.now < 3000);
                    ASSERT_TRUE(tree.queries - queriesBefore > failingAtStart);
                }
                if (failing == 1000) ASSERT_TRUE(!gone);
                /* the failing censuses, the whole one and three 10 ms sleeps fit with room to spare */
                if (failing < 1000 && start + (failingAtStart + 1) * queryMs + 40 < 3000) ASSERT_TRUE(gone);
                ASSERT_TRUE(tree.now <= qMax(3000, start) + qMax(queryMs, int(BatchWorkerPool::waitSliceMs)));
                ASSERT_EQ(0, tree.lateStarts);
                ++points;
            }
    ASSERT_EQ(26 * 5 * 4, points);
}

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
