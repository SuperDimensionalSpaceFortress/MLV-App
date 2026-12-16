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
#include "../../platform/qt/BatchManager.h"

#include <QCoreApplication>
#include <QDir>
#include <QEventLoop>
#include <QThread>
#include <QFile>
#include <QJsonObject>
#include <QTemporaryDir>

#include <functional>
#include <string>
#include <type_traits>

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

    ASSERT_TRUE(!BatchWorkerPool::treeSettled(false, QVector<void*>() << sleeper.handle));
    ASSERT_TRUE(!BatchWorkerPool::treeSettled(true, QVector<void*>()));

    sleeper.process.kill();
    ASSERT_TRUE(sleeper.process.waitForFinished(30000));
    ASSERT_TRUE(BatchWorkerPool::treeSettled(false, QVector<void*>() << sleeper.handle));
    CloseHandle(sleeper.handle);
    sleeper.handle = nullptr;
}

/* Adversary b44b6d63 A1 (the json's input is worker 4100 and encoder 4104, whose NEW_PROCESS is lost): the kill census
 * lists the job's live processes, and a process that joined between the census and TerminateJobObject would be named only
 * on the port. killTree freezes the job first, so none can join: here a job with one live member (sleeper a) is frozen,
 * and a second process (sleeper b) is then refused. The freeze keeps kill-on-close. A member already past the active
 * count when the census runs is the residual the PR body names (DISTINGUISH A1). */
TEST(BatchWorkerPool, AFrozenJobAdmitsNoNewMemberBeforeItsKillCensus)
{
    struct Fixture
    {
        QProcess a;
        QProcess b;
        HANDLE job = nullptr;
        ~Fixture()
        {
            for (QProcess *p : { &a, &b })
                if (p->state() != QProcess::NotRunning)
                {
                    p->kill();
                    p->waitForFinished(30000);
                }
            if (job) CloseHandle(job);
        }
    } f;
    f.job = CreateJobObjectW(nullptr, nullptr);
    ASSERT_TRUE(f.job != nullptr);
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION info;
    ZeroMemory(&info, sizeof(info));
    info.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    ASSERT_TRUE(SetInformationJobObject(f.job, JobObjectExtendedLimitInformation, &info, sizeof(info)) != FALSE);
    QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
    env.insert(QStringLiteral("MLVAPP_TEST_BATCH_SLEEPER"), QStringLiteral("1"));
    for (QProcess *p : { &f.a, &f.b })
    {
        p->setProcessEnvironment(env);
        p->setProgram(QCoreApplication::applicationFilePath());
        p->setArguments(QStringList() << QStringLiteral("--batch"));
        p->start();
        ASSERT_TRUE(p->waitForStarted(30000));
    }
    HANDLE a = OpenProcess(PROCESS_SET_QUOTA | PROCESS_TERMINATE, FALSE, static_cast<DWORD>(f.a.processId()));
    ASSERT_TRUE(a != nullptr);
    const BOOL aJoined = AssignProcessToJobObject(f.job, a);
    CloseHandle(a);
    ASSERT_TRUE(aJoined != FALSE);

    ASSERT_TRUE(BatchWorkerPool::freezeJob(f.job));

    HANDLE b = OpenProcess(PROCESS_SET_QUOTA | PROCESS_TERMINATE, FALSE, static_cast<DWORD>(f.b.processId()));
    ASSERT_TRUE(b != nullptr);
    const BOOL bJoined = AssignProcessToJobObject(f.job, b);
    CloseHandle(b);
    ASSERT_TRUE(bJoined == FALSE);
    ZeroMemory(&info, sizeof(info));
    ASSERT_TRUE(QueryInformationJobObject(f.job, JobObjectExtendedLimitInformation, &info, sizeof(info), nullptr) != FALSE);
    ASSERT_TRUE((info.BasicLimitInformation.LimitFlags & JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE) != 0);
}
#endif

namespace {
/* A stand-in for addMember: counts the asks and gives one fixed answer. */
struct MemberAsks
{
    int asks = 0;
    BatchWorkerPool::MemberCheck answer = BatchWorkerPool::MemberCheck::Undecided;
};
BatchWorkerPool::MemberCheck askMember(void *context, quint32)
{
    MemberAsks *m = static_cast<MemberAsks *>(context);
    ++m->asks;
    return m->answer;
}
bool neverSpent() { return false; }
bool alwaysSpent() { return true; }
}

/* Adversary b44b6d63 A2 (the json's input): encoder 4104 is gone and its pid is reused by a long-lived process outside the
 * job that denies OpenProcess (ERROR_ACCESS_DENIED, 5), while the job's census lists no 4104. r4 (adversary 73240874 A1):
 * our own terminating encoder can look the same, so a denial is undecided whatever the census says (the name is asked
 * again, then dropped, which leaves the tree unproven and its slot on the bounded unconfirmed hold);
 * ERROR_INVALID_PARAMETER (87) is gone as before. And an undecided name is never asked forever: it holds the slot for at
 * most maxAttempts probes, then it is dropped. Scaling pin: n names cost n * maxAttempts asks and are dropped on the same
 * probe, for n = 1, 2, 4. */
TEST(BatchWorkerPool, AStaleNameHoldsTheSlotForABoundedNumberOfProbes)
{
    typedef BatchWorkerPool::MemberCheck M;
    ASSERT_TRUE(BatchWorkerPool::openFailure(5, true, false) == M::Undecided);
    ASSERT_TRUE(BatchWorkerPool::openFailure(5, true, true) == M::Undecided);
    ASSERT_TRUE(BatchWorkerPool::openFailure(5, false, false) == M::Undecided);
    ASSERT_TRUE(BatchWorkerPool::openFailure(87, false, false) == M::Gone);
    ASSERT_TRUE(BatchWorkerPool::openFailure(6, true, false) == M::Undecided);

    const int maxAttempts = BatchWorkerPool::PendingNames::maxAttempts;
    for (int n : { 1, 2, 4 })
    {
        BatchWorkerPool::PendingNames pending;
        for (int i = 0; i < n; ++i) ASSERT_TRUE(BatchWorkerPool::pendingAdd(pending, 4104 + 4 * i));
        ASSERT_TRUE(BatchWorkerPool::pendingAdd(pending, 4104)); /* a name read twice is kept once */
        ASSERT_EQ(n, pending.count);
        MemberAsks m;
        int probes = 0;
        bool empty = false;
        while (!empty && probes < 10 * maxAttempts)
        {
            ++probes;
            empty = BatchWorkerPool::pendingRetry(pending, &askMember, &m, neverSpent);
        }
        ASSERT_TRUE(empty);
        ASSERT_EQ(maxAttempts, probes);
        ASSERT_EQ(n * maxAttempts, m.asks);
        ASSERT_EQ(0, pending.count);
    }

    for (M answer : { M::Gone, M::Held })
    {
        BatchWorkerPool::PendingNames pending;
        ASSERT_TRUE(BatchWorkerPool::pendingAdd(pending, 4104));
        MemberAsks m;
        m.answer = answer;
        ASSERT_TRUE(BatchWorkerPool::pendingRetry(pending, &askMember, &m, neverSpent)); /* decided: it leaves at once */
        ASSERT_EQ(1, m.asks);
    }
}

/* Adversary b44b6d63 A4 (the json's input): NEW_PROCESS(4104) is read, and the member list cannot grow (bad_alloc), so the
 * check is undecided. The name is kept in fixed storage that needs no allocation and is asked again on the next probe; it
 * is never put back on the port (a repost that fails loses the only name). A full list refuses a new name, so the caller
 * leaves it on the port instead of reading it. */
TEST(BatchWorkerPool, AnUndecidedNameIsKeptWithoutAllocatingOrReposting)
{
    static_assert(std::is_trivially_copyable<BatchWorkerPool::PendingNames>::value, "fixed storage, no heap");
    BatchWorkerPool::PendingNames pending;
    ASSERT_TRUE(BatchWorkerPool::pendingAdd(pending, 4104));
    MemberAsks m; /* undecided, as addMember answers when reserve throws */
    ASSERT_TRUE(!BatchWorkerPool::pendingRetry(pending, &askMember, &m, neverSpent));
    ASSERT_EQ(1, pending.count);
    ASSERT_EQ(4104, (int)pending.pid[0]);
    ASSERT_EQ(1, pending.attempts[0]);

    ASSERT_TRUE(!BatchWorkerPool::pendingRetry(pending, &askMember, &m, alwaysSpent)); /* a spent wait asks nothing */
    ASSERT_EQ(1, m.asks);
    ASSERT_EQ(1, pending.count);

    BatchWorkerPool::PendingNames full;
    for (int i = 0; i < BatchWorkerPool::PendingNames::capacity; ++i)
        ASSERT_TRUE(BatchWorkerPool::pendingAdd(full, 8000 + 4 * i));
    ASSERT_TRUE(!BatchWorkerPool::pendingAdd(full, 4104));
    ASSERT_EQ((int)BatchWorkerPool::PendingNames::capacity, full.count);
    ASSERT_EQ(8000, (int)full.pid[0]);
}

/* Adversary b44b6d63 A3 (the json's input): stopAndWaitAll(3000), the child's own process confirmed at 2900 ms, a tree
 * probe starts at 2999 ms and its accounting query returns at 3025 ms. The probe is told the wait is spent and starts no
 * further step (no port read, no member check). TB-01 sweep: a three-step probe, started at every ms from 2900 to 3100 in
 * 5 ms steps, with step durations 0, 1, 10, 25, 50 and 100 ms: no step ever starts at or after the 3000 ms deadline, and
 * the tree counts as gone exactly when all three steps end before it. */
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

/* r3, adversary bd5845f5 A1 (the json's input): worker 4100 finished, encoder 4104's name stays undecided for all 50
 * probes, ActiveProcesses=0, the port is empty and every held handle is signaled. Dropping the name ends the asks (the
 * bound b44b6d63 A2 asked for) but it is no evidence that 4104 is gone, so the drop leaves the tree unproven, and an
 * unproven tree is never confirmed (settledNow). A decided name leaves nothing unproven. A2 sibling: an ask that ends
 * after the wait is spent counts no attempt. */
static bool g_spendOnAsk = false;
static BatchWorkerPool::MemberCheck askThenSpend(void *context, quint32)
{
    ++static_cast<MemberAsks *>(context)->asks;
    g_spendOnAsk = true;
    return BatchWorkerPool::MemberCheck::Undecided;
}

TEST(BatchWorkerPool, AnExhaustedNameLeavesTheTreeUnproven)
{
    typedef BatchWorkerPool::MemberCheck M;
    const int maxAttempts = BatchWorkerPool::PendingNames::maxAttempts;
    BatchWorkerPool::PendingNames pending;
    ASSERT_TRUE(BatchWorkerPool::pendingAdd(pending, 4104));
    MemberAsks m;
    bool unproven = false;
    for (int probe = 1; probe < maxAttempts; ++probe)
    {
        ASSERT_TRUE(!BatchWorkerPool::pendingRetry(pending, &askMember, &m, neverSpent, &unproven));
        ASSERT_TRUE(!unproven);
    }
    ASSERT_TRUE(BatchWorkerPool::pendingRetry(pending, &askMember, &m, neverSpent, &unproven));
    ASSERT_EQ(maxAttempts, m.asks);
    ASSERT_TRUE(unproven);

    for (M answer : { M::Gone, M::Held })
    {
        BatchWorkerPool::PendingNames decided;
        ASSERT_TRUE(BatchWorkerPool::pendingAdd(decided, 4104));
        MemberAsks d;
        d.answer = answer;
        bool decidedUnproven = false;
        ASSERT_TRUE(BatchWorkerPool::pendingRetry(decided, &askMember, &d, neverSpent, &decidedUnproven));
        ASSERT_TRUE(!decidedUnproven);
    }

    BatchWorkerPool::PendingNames late;
    ASSERT_TRUE(BatchWorkerPool::pendingAdd(late, 4104));
    MemberAsks l;
    g_spendOnAsk = false;
    bool lateUnproven = false;
    ASSERT_TRUE(!BatchWorkerPool::pendingRetry(late, &askThenSpend, &l, []() { return g_spendOnAsk; }, &lateUnproven));
    ASSERT_EQ(1, l.asks);
    ASSERT_EQ(1, late.count);
    ASSERT_EQ(0, late.attempts[0]);
    ASSERT_TRUE(!lateUnproven);
}

/* r3, adversary bd5845f5 A3 (the json's input): the freeze's limit update returns FALSE, so encoder 4104 can join after
 * the census that saw only worker 4100. A4 (the json's input): the census lists worker 4100 and 33 undecidable
 * descendants 8000..8128, and the 33rd finds the pending list full. A2 sibling: the kill census inside stopAndWaitAll is
 * cut short by the spent wait. In each case the census does not cover the tree, so it backs no settlement. */
TEST(BatchWorkerPool, AKillCensusThatIsNotFrozenOrNotWholeProvesNothing)
{
    ASSERT_TRUE(BatchWorkerPool::killCensusHolds(true, true));
    ASSERT_TRUE(!BatchWorkerPool::killCensusHolds(false, true));
    ASSERT_TRUE(!BatchWorkerPool::killCensusHolds(true, false));
    ASSERT_TRUE(!BatchWorkerPool::killCensusHolds(false, false));

    BatchWorkerPool::PendingNames full;
    for (int i = 0; i < BatchWorkerPool::PendingNames::capacity; ++i)
        ASSERT_TRUE(BatchWorkerPool::pendingAdd(full, 8000 + 4 * i));
    ASSERT_TRUE(!BatchWorkerPool::pendingAdd(full, 8128)); /* refused: the caller marks the census incomplete */
}

/* r3, adversary bd5845f5 A5 (the json's input): a kill census fills all 32 pending entries including 4104, and
 * NEW_PROCESS(4104) heads the unread port. A kept name is asked by pendingRetry once per probe and never again by the
 * port or the census in the same probe, so a duplicate cannot re-enter it at attempt 0; once the tree is unproven (an
 * exhausted name), no name is asked or kept again. */
TEST(BatchWorkerPool, AKeptOrUnprovenNameIsNotAskedAgainInTheSameProbe)
{
    BatchWorkerPool::PendingNames pending;
    for (int i = 0; i < BatchWorkerPool::PendingNames::capacity - 1; ++i)
        ASSERT_TRUE(BatchWorkerPool::pendingAdd(pending, 8000 + 4 * i));
    ASSERT_TRUE(BatchWorkerPool::pendingAdd(pending, 4104));
    ASSERT_TRUE(!BatchWorkerPool::shouldAskName(pending, 4104, false));
    ASSERT_TRUE(!BatchWorkerPool::shouldAskName(pending, 8000, false));
    ASSERT_TRUE(BatchWorkerPool::shouldAskName(pending, 9999, false));
    ASSERT_TRUE(!BatchWorkerPool::shouldAskName(BatchWorkerPool::PendingNames(), 4104, true));
}

/* r3, adversary bd5845f5 A2 (the json's input names the first of two handle waits): no handle poll starts once the
 * wait is spent. TB-01 sweep over the spend point: with n handles (n = 1, 2, 4, all signaled, Windows events) and the
 * wait spent from the k-th spent() check on (k = 0..5), at most one check sees it spent and the tree is settled exactly
 * when the wait outlasts all n polls (k >= n). Elsewhere the handles are not polled and only k = 0 refuses. */
TEST(BatchWorkerPool, NoHandlePollStartsOnceTheWaitIsSpent)
{
    ASSERT_TRUE(!BatchWorkerPool::treeSettled(false, QVector<void*>(), alwaysSpent));
    ASSERT_TRUE(BatchWorkerPool::treeSettled(false, QVector<void*>(), neverSpent));
    ASSERT_TRUE(!BatchWorkerPool::treeSettled(true, QVector<void*>(), neverSpent));
#ifdef Q_OS_WIN
    int points = 0;
    for (int n : { 1, 2, 4 })
    {
        QVector<void*> handles;
        for (int i = 0; i < n; ++i)
        {
            HANDLE e = CreateEventW(nullptr, TRUE, TRUE, nullptr);
            ASSERT_TRUE(e != nullptr);
            handles.append(e);
        }
        for (int k = 0; k <= 5; ++k)
        {
            int checks = 0;
            int spentSeen = 0;
            const bool settled = BatchWorkerPool::treeSettled(false, handles, [&]() {
                const bool s = checks++ >= k;
                if (s) ++spentSeen;
                return s;
            });
            ASSERT_TRUE(spentSeen <= 1);
            ASSERT_EQ(k >= n, settled);
            ++points;
        }
        for (void *h : handles) CloseHandle(static_cast<HANDLE>(h));
    }
    ASSERT_EQ(18, points);
#endif
}

/* r3, adversary 247cfe7d A5 (the json's input): pending [4104, 4108] with attempts [49, 0], both undecided. 4104's
 * 50th ask drops it and leaves the tree unproven; 4108 is then neither asked nor charged in the same probe. Second
 * input: pending [4104], a queued duplicate NEW_PROCESS(4104), and OpenProcess answers 87 (gone) both times: once
 * pendingRetry has decided 4104 in a probe, the port does not ask it again in that probe. */
TEST(BatchWorkerPool, AnUnprovenTreeAsksNoFurtherNameAndADecidedNameIsNotAskedTwice)
{
    BatchWorkerPool::PendingNames pending;
    ASSERT_TRUE(BatchWorkerPool::pendingAdd(pending, 4104));
    ASSERT_TRUE(BatchWorkerPool::pendingAdd(pending, 4108));
    pending.attempts[0] = BatchWorkerPool::PendingNames::maxAttempts - 1;
    MemberAsks m;
    bool unproven = false;
    ASSERT_TRUE(!BatchWorkerPool::pendingRetry(pending, &askMember, &m, neverSpent, &unproven));
    ASSERT_TRUE(unproven);
    ASSERT_EQ(1, m.asks);
    ASSERT_EQ(1, pending.count);
    ASSERT_EQ(4108, (int)pending.pid[0]);
    ASSERT_EQ(0, pending.attempts[0]);

    BatchWorkerPool::PendingNames gone;
    ASSERT_TRUE(BatchWorkerPool::pendingAdd(gone, 4104));
    MemberAsks g;
    g.answer = BatchWorkerPool::MemberCheck::Gone;
    ASSERT_TRUE(BatchWorkerPool::pendingRetry(gone, &askMember, &g, neverSpent));
    ASSERT_TRUE(!BatchWorkerPool::shouldAskName(gone, 4104, false));
    ASSERT_TRUE(BatchWorkerPool::shouldAskName(gone, 4108, false));
    ASSERT_TRUE(BatchWorkerPool::pendingRetry(gone, &askMember, &g, neverSpent));
    ASSERT_TRUE(!BatchWorkerPool::shouldAskName(gone, 4104, false)); /* r5 (adversary d1a4e189 A1): the record lasts */
}

/* r3, adversary 247cfe7d A3 (the json's input): job J is paused (stop). Its first kill census, after a successful freeze,
 * holds 4100 and 4104. Both handles signal; the repeat census in finish() then fails (bad_alloc). The frozen job could
 * take in no process after the first census, so the failed repeat does not unprove the tree and the slot can settle.
 * A first census that does not hold still leaves the tree unproven, and a later one cannot undo that. */
TEST(BatchWorkerPool, AFailedRepeatKillCensusDoesNotUnproveAFrozenWholeOne)
{
    bool held = false;
    bool unproven = false;
    BatchWorkerPool::noteKillCensus(held, unproven, true, true);
    ASSERT_TRUE(held);
    ASSERT_TRUE(!unproven);
    BatchWorkerPool::noteKillCensus(held, unproven, true, false);
    ASSERT_TRUE(!unproven);
    BatchWorkerPool::noteKillCensus(held, unproven, false, false);
    ASSERT_TRUE(!unproven);

    bool held2 = false;
    bool unproven2 = false;
    BatchWorkerPool::noteKillCensus(held2, unproven2, false, true);
    ASSERT_TRUE(unproven2);
    ASSERT_TRUE(!held2);
    BatchWorkerPool::noteKillCensus(held2, unproven2, true, true);
    ASSERT_TRUE(unproven2);
}

#ifdef Q_OS_WIN
/* r3, adversary 247cfe7d A2 (the json's input): stopAndWaitAll(3000), and the wait is spent when the freeze would start
 * (its query returned at 3025 ms). The freeze starts neither its query nor its update: the job keeps admitting processes
 * (no active-process limit is set) and the freeze reports failure, which leaves the tree unproven. */
TEST(BatchWorkerPool, NoFreezeStepStartsOnceTheWaitIsSpent)
{
    HANDLE job = CreateJobObjectW(nullptr, nullptr);
    ASSERT_TRUE(job != nullptr);
    struct JobGuard { HANDLE h; ~JobGuard() { CloseHandle(h); } } guard = { job };
    ASSERT_TRUE(!BatchWorkerPool::freezeJob(job, alwaysSpent));
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION info;
    ZeroMemory(&info, sizeof(info));
    ASSERT_TRUE(QueryInformationJobObject(job, JobObjectExtendedLimitInformation, &info, sizeof(info), nullptr) != FALSE);
    ASSERT_TRUE((info.BasicLimitInformation.LimitFlags & JOB_OBJECT_LIMIT_ACTIVE_PROCESS) == 0);
    ASSERT_TRUE(BatchWorkerPool::freezeJob(job, neverSpent));
}
#endif

/* r4, adversary 73240874 A1 (the json's input): worker 4100 and encoder 4104. The encoder denies the pool's OpenProcess
 * (ERROR_ACCESS_DENIED), is listed before the kill and absent from the census after it (ActiveProcesses=0), and its
 * handle stays unsignaled for 100 ms. Absence from the census does not prove it is someone else's process: it is
 * undecided, never gone, for every census answer. ERROR_INVALID_PARAMETER (87, no process object) is still gone. */
TEST(BatchWorkerPool, AnAccessDeniedNameIsNeverGone)
{
    typedef BatchWorkerPool::MemberCheck M;
    for (bool censusKnown : { false, true })
        for (bool listed : { false, true })
            ASSERT_TRUE(BatchWorkerPool::openFailure(5, censusKnown, listed) == M::Undecided);
    ASSERT_TRUE(BatchWorkerPool::openFailure(87, false, false) == M::Gone);
    ASSERT_TRUE(BatchWorkerPool::openFailure(87, true, true) == M::Gone);
}

/* r4, adversary 73240874 A2 (the json's input): a one-slot pool, a CPU worker that exits 0 with no descendants, a second
 * queued job, and one bad_alloc at the first finish-time census. The kill census is tried again before the kill, so one
 * transient failure no longer unproves the tree for good. TB-01 sweep: the freeze failing its first f = 0..5 tries, the
 * census failing its first c = 0..5, and the wait spent from the s-th spent() check on (s = 0..8, or never): no freeze or
 * census starts after spent() said true, and when never spent the census holds exactly when f + c < killCensusTries,
 * with min(f + 1, tries) freezes and the census tried only once frozen. */
TEST(BatchWorkerPool, AFailedKillCensusIsTriedAgainBeforeTheKill)
{
    const int tries = BatchWorkerPool::killCensusTries;
    ASSERT_EQ(3, tries);
    int points = 0;
    for (int f = 0; f <= 5; ++f)
        for (int c = 0; c <= 5; ++c)
            for (int s = 0; s <= 9; ++s) /* 9: never spent */
            {
                int freezes = 0, censuses = 0, checks = 0, lateStarts = 0;
                bool saidSpent = false;
                const std::function<bool()> spent = [&]() {
                    if (s < 9 && checks >= s) saidSpent = true;
                    ++checks;
                    return saidSpent;
                };
                const std::function<bool()> freeze = [&]() {
                    if (saidSpent) ++lateStarts;
                    return freezes++ >= f;
                };
                const std::function<bool()> census = [&]() {
                    if (saidSpent) ++lateStarts;
                    return censuses++ >= c;
                };
                bool frozen = false, complete = false;
                BatchWorkerPool::takeKillCensus(freeze, census, spent, &frozen, &complete);
                ASSERT_EQ(0, lateStarts);
                ASSERT_TRUE(!complete || frozen);
                ASSERT_TRUE(freezes <= tries && censuses <= tries);
                if (s == 9)
                {
                    ASSERT_EQ(f < tries, frozen);
                    ASSERT_EQ(f + c < tries, complete);
                    ASSERT_EQ(f + 1 < tries ? f + 1 : tries, freezes);
                    ASSERT_EQ(frozen ? (c + 1 < tries - f ? c + 1 : tries - f) : 0, censuses);
                }
                if (s == 0)
                {
                    ASSERT_EQ(0, freezes + censuses);
                    ASSERT_TRUE(!complete);
                }
                ++points;
            }
    ASSERT_EQ(6 * 6 * 10, points);
}

/* r4, adversary 73240874 A2 (sticky unproven made settle() re-arm forever) and the r3 hub question: an unproven tree holds
 * its slot for unprovenHoldMs after the child's own process ended, then gives it back UNCONFIRMED (the pool records a
 * lost tree and logs it); a settled tree is given back at once; any other tree is held until it settles, as before.
 * TB-01 sweep: held time 0..2 * unprovenHoldMs in 25 ms steps for each settled/unproven pair, plus both sides of the
 * bound at 1 ms. */
TEST(BatchWorkerPool, AnUnprovenTreeHoldsItsSlotForABoundedTimeThenGivesItBackUnconfirmed)
{
    typedef BatchWorkerPool::SettleStep S;
    const int hold = BatchWorkerPool::unprovenHoldMs;
    ASSERT_EQ(5000, hold);
    int points = 0;
    for (qint64 held = 0; held <= 2 * hold; held += 25)
        for (bool settled : { false, true })
            for (bool unproven : { false, true })
            {
                const S step = BatchWorkerPool::settleStep(settled, unproven, held);
                if (settled) ASSERT_TRUE(step == S::Release);
                else if (unproven && held >= hold) ASSERT_TRUE(step == S::ReleaseUnconfirmed);
                else ASSERT_TRUE(step == S::Wait);
                ++points;
            }
    ASSERT_EQ((2 * hold / 25 + 1) * 4, points);
    ASSERT_TRUE(BatchWorkerPool::settleStep(false, true, hold - 1) == S::Wait);
    ASSERT_TRUE(BatchWorkerPool::settleStep(false, true, hold) == S::ReleaseUnconfirmed);
    ASSERT_TRUE(BatchWorkerPool::settleStep(false, false, 1000000) == S::Wait);
}

/* r4, adversary 247cfe7d A4 (the json's input): encoder 4104 exhausts its 50 asks and stays unsignaled, and
 * stopAndWaitAll(100) is called twice. The first returns false and its record goes (the job handle closes: kill-on-close),
 * so the second has nothing left to observe. It still returns false: a tree once lost is never confirmed later. */
TEST(BatchWorkerPool, ATreeLostAtShutdownStaysLost)
{
    bool lost = false;
    ASSERT_TRUE(BatchWorkerPool::shutdownResult(true, lost));
    ASSERT_TRUE(!lost);
    ASSERT_TRUE(!BatchWorkerPool::shutdownResult(false, lost));
    ASSERT_TRUE(lost);
    ASSERT_TRUE(!BatchWorkerPool::shutdownResult(true, lost));
    ASSERT_TRUE(lost);
    BatchWorkerPool pool;
    ASSERT_TRUE(!pool.treeLost());
    ASSERT_TRUE(pool.stopAndWaitAll(100)); /* nothing was ever lost: an empty pool is confirmed */
}

/* r4, adversary 6d317a6a A1 (the json's input): a paused rendered job, worker 4100; encoder 4104 stays unsignaled past
 * 5100 ms with ActiveProcesses=0, and all 50 OpenProcess calls are denied. The slot goes back unconfirmed after 5000 ms,
 * but jobFinished reports a crash (-1, not stopped), never Paused, Cancelled or Done, so the job is not resumed as if it
 * had stopped cleanly and a verification run that consumes it fails; and the pool refuses to start that job id again.
 * Every (step, exit code, exit kind, stop) input is checked. */
TEST(BatchWorkerPool, AnUnconfirmedReleaseIsReportedAsACrashAndIsNotStartedAgain)
{
    typedef BatchWorkerPool::SettleStep S;
    int points = 0;
    for (S step : { S::Release, S::ReleaseUnconfirmed })
        for (int code : { 0, 1 })
            for (bool normal : { false, true })
                for (bool stopping : { false, true })
                {
                    int exitCode = 7;
                    bool stopped = !stopping;
                    BatchWorkerPool::finishedReport(step, code, normal, stopping, &exitCode, &stopped);
                    if (step == S::Release)
                    {
                        ASSERT_EQ(normal ? code : -1, exitCode);
                        ASSERT_EQ(stopping, stopped);
                    }
                    else
                    {
                        ASSERT_EQ(-1, exitCode);
                        ASSERT_TRUE(!stopped);
                    }
                    ++points;
                }
    ASSERT_EQ(16, points);
    QStringList lost;
    ASSERT_TRUE(BatchWorkerPool::mayStartAgain(lost, false, QStringLiteral("paused")));
    lost << QStringLiteral("paused");
    ASSERT_TRUE(!BatchWorkerPool::mayStartAgain(lost, false, QStringLiteral("paused")));
    ASSERT_TRUE(BatchWorkerPool::mayStartAgain(lost, false, QStringLiteral("other")));
}

/* r5, adversary 9ed5ad9f A1 (the json's input; it reverses r4's 6d317a6a A2 rule): a frozen job whose census 1 lists
 * 8000..8124 (undecided, filling all 32 pending entries) and 8128, which the full list refuses. Before census 2, 8128 leaves
 * the active list while its process object is still unsignaled, and the port never names it; census 2 lists the 32 kept
 * names only and is whole. A retry that does not list a refused pid says nothing of it, so the refusal latches the tree
 * unproven at once: it is never confirmed, and its slot goes back only on the bounded unconfirmed hold (settleStep), which
 * is what now bounds 6d317a6a A2's liveness. A pid already kept is not refused and latches nothing. */
TEST(BatchWorkerPool, ACensusPidTheFullListRefusedLeavesTheTreeUnprovenEvenIfARetryIsWhole)
{
    BatchWorkerPool::PendingNames pending;
    for (int i = 0; i < BatchWorkerPool::PendingNames::capacity; ++i)
        ASSERT_TRUE(BatchWorkerPool::pendingAdd(pending, 8000 + 4 * i));
    bool unproven = false;
    ASSERT_TRUE(BatchWorkerPool::keepCensusName(pending, 8000, unproven)); /* already kept: no refusal */
    ASSERT_TRUE(!unproven);
    ASSERT_TRUE(!BatchWorkerPool::keepCensusName(pending, 8128, unproven));
    ASSERT_TRUE(unproven);
    int censusTries = 0;
    bool frozen = false, complete = false;
    BatchWorkerPool::takeKillCensus([]() { return true; }, [&]() { return ++censusTries >= 2; }, neverSpent, &frozen,
                                    &complete);
    ASSERT_EQ(2, censusTries);
    ASSERT_TRUE(complete);
    bool held = false;
    BatchWorkerPool::noteKillCensus(held, unproven, frozen, complete);
    ASSERT_TRUE(held);
    ASSERT_TRUE(unproven); /* the whole retry does not clear it */
    typedef BatchWorkerPool::SettleStep S;
    ASSERT_TRUE(BatchWorkerPool::settleStep(false, unproven, BatchWorkerPool::unprovenHoldMs - 1) == S::Wait);
    ASSERT_TRUE(BatchWorkerPool::settleStep(false, unproven, BatchWorkerPool::unprovenHoldMs) == S::ReleaseUnconfirmed);
}

/* r5, adversary 9ed5ad9f A2 (the json's input): stopAndWaitAll(100); at 95 ms the worker has finished, accounting is zero,
 * pending is empty and every retained handle is signaled. The port holds NEW_PROCESS(4104) twice, then WAIT_TIMEOUT; the
 * first is decided Gone (87) and recorded. The duplicate is not asked again, and it must not hold the probe either: a
 * single packet would confirm at 95 ms. Sibling: 4104 kept in pending and decided by pendingRetry, one duplicate queued.
 * Only a name still kept in pending holds the probe. */
TEST(BatchWorkerPool, ADuplicateOfADecidedNameNeitherHoldsNorFreesTheTree)
{
    BatchWorkerPool::PendingNames pending;
    ASSERT_TRUE(BatchWorkerPool::noteDecided(pending, 4104));
    ASSERT_TRUE(!BatchWorkerPool::shouldAskName(pending, 4104, false));
    ASSERT_TRUE(!BatchWorkerPool::skippedNameHoldsProbe(pending, 4104));

    BatchWorkerPool::PendingNames retried;
    ASSERT_TRUE(BatchWorkerPool::pendingAdd(retried, 4104));
    MemberAsks gone;
    gone.answer = BatchWorkerPool::MemberCheck::Gone;
    ASSERT_TRUE(BatchWorkerPool::pendingRetry(retried, &askMember, &gone, neverSpent)); /* decided and recorded */
    ASSERT_TRUE(!BatchWorkerPool::shouldAskName(retried, 4104, false));
    ASSERT_TRUE(!BatchWorkerPool::skippedNameHoldsProbe(retried, 4104));

    BatchWorkerPool::PendingNames kept;
    ASSERT_TRUE(BatchWorkerPool::pendingAdd(kept, 4104));
    ASSERT_TRUE(!BatchWorkerPool::shouldAskName(kept, 4104, false));
    ASSERT_TRUE(BatchWorkerPool::skippedNameHoldsProbe(kept, 4104)); /* still undecided: it holds the probe */
}

/* r5, adversary 9ed5ad9f A2 timing sweep: stopAndWaitAll's tree wait (waitMs=100, probes every 10 ms on a fake clock) while
 * the worker finishes at arriveMs (0..120 in 5 ms steps) and the port then holds NEW_PROCESS(4104) 1 + dups times (dups 0..3).
 * Mode port: the first packet is decided Gone from the port. Mode retry: 4104 was kept and pendingRetry decides it Gone.
 * Mode kept (control): 4104 stays undecided and is kept. The tree is confirmed exactly when the first probe at or after
 * arriveMs starts before the budget is spent, whatever the number of duplicates; a kept name is never confirmed. */
TEST(BatchWorkerPool, ADuplicatePacketNeverMovesTheConfirmationAcrossTheBudget)
{
    const int waitMs = 100;
    int points = 0;
    for (int arriveMs = 0; arriveMs <= 120; arriveMs += 5)
        for (int dups = 0; dups <= 3; ++dups)
            for (int mode = 0; mode < 3; ++mode)
            {
                qint64 now = 0;
                const auto clock = [&]() { return now; };
                const auto probe = [&](const std::function<bool()> &) {
                    if (now < arriveMs) return false; /* the worker still runs */
                    BatchWorkerPool::PendingNames p;
                    bool clear = true;
                    if (mode == 0)
                        ASSERT_TRUE(BatchWorkerPool::noteDecided(p, 4104));
                    else
                    {
                        ASSERT_TRUE(BatchWorkerPool::pendingAdd(p, 4104));
                        MemberAsks m;
                        m.answer = mode == 1 ? BatchWorkerPool::MemberCheck::Gone : BatchWorkerPool::MemberCheck::Undecided;
                        clear = BatchWorkerPool::pendingRetry(p, &askMember, &m, neverSpent);
                    }
                    for (int d = 0; d < dups + (mode == 0 ? 0 : 1); ++d)
                        if (!BatchWorkerPool::shouldAskName(p, 4104, false) && BatchWorkerPool::skippedNameHoldsProbe(p, 4104))
                            clear = false;
                    return clear;
                };
                const bool gone = BatchWorkerPool::waitForTree(waitMs, clock, probe, [&](int ms) { now += ms; });
                const int firstProbe = (arriveMs + 9) / 10 * 10;
                const bool expected = mode != 2 && firstProbe < waitMs;
                ASSERT_EQ(expected, gone);
                ++points;
            }
    ASSERT_EQ(25 * 4 * 3, points);
}

namespace {
void throwingAppend(QStringList &, const QString &) { throw std::bad_alloc(); }
int g_closed = 0;
int g_deleted = 0;
void countClose(void *) { ++g_closed; }
void countDelete(void *) { ++g_deleted; }
}

/* r5, adversary 9ed5ad9f A6 (the json's input): the first pool loss runs in stopAndWaitAll(3000) (the destructor's path) and
 * the allocation of the first lostJobIds element throws bad_alloc; the same on the async release. Nothing escapes: the
 * loss is marked unrecorded, and the pool then refuses every job, since the lost one can no longer be told apart. A5's
 * alias route: the store treats Shot-1 and shot-1 as one job (BatchJobStore::sameJobId), so the guard does too. */
TEST(BatchWorkerPool, ALostJobRecordThatCannotBeMadeNeverThrowsAndRefusesEveryJob)
{
    QStringList lost;
    bool unrecorded = false;
    bool threw = false;
    bool recorded = true;
    try { recorded = BatchWorkerPool::recordLostJob(lost, unrecorded, QStringLiteral("Shot-1"), &throwingAppend); }
    catch (...) { threw = true; }
    ASSERT_TRUE(!threw);
    ASSERT_TRUE(!recorded);
    ASSERT_TRUE(unrecorded);
    ASSERT_TRUE(!BatchWorkerPool::mayStartAgain(lost, unrecorded, QStringLiteral("other")));

    QStringList ok;
    bool okUnrecorded = false;
    ASSERT_TRUE(BatchWorkerPool::recordLostJob(ok, okUnrecorded, QStringLiteral("Shot-1"), &BatchWorkerPool::appendLostJob));
    ASSERT_TRUE(!okUnrecorded);
    ASSERT_TRUE(!BatchWorkerPool::mayStartAgain(ok, false, QStringLiteral("Shot-1")));
    ASSERT_TRUE(BatchWorkerPool::mayStartAgain(ok, false, QStringLiteral("shot-2")));
}

/* r5, adversary d1a4e189 A3 (the json's input): the accepted queue job GPU-PROOF-CPU loses its tree; a later verification
 * of a different job needs the fixed proof stage gpu-proof-cpu. The id guard compares exactly, so the unrelated proof
 * stage is not refused (the alias and fresh-id routes of 9ed5ad9f A5 are owed a guard keyed by output). */
TEST(BatchWorkerPool, ALostUserJobNeverRefusesAProofStageThatDiffersInCase)
{
    QStringList lost;
    lost << QStringLiteral("GPU-PROOF-CPU") << QStringLiteral("GPU-PROOF-GPU");
    ASSERT_TRUE(BatchWorkerPool::mayStartAgain(lost, false, QStringLiteral("gpu-proof-cpu")));
    ASSERT_TRUE(BatchWorkerPool::mayStartAgain(lost, false, QStringLiteral("gpu-proof-gpu")));
    ASSERT_TRUE(!BatchWorkerPool::mayStartAgain(lost, false, QStringLiteral("GPU-PROOF-CPU")));
}

namespace {
struct GuardedStep
{
    int ran = 0;
    bool doThrow = false;
};
void guardedStep(void *context)
{
    GuardedStep *s = static_cast<GuardedStep *>(context);
    ++s->ran;
    if (s->doThrow) throw std::bad_alloc();
}
}

/* r5, adversary d1a4e189 A2 (the json's input): the first unconfirmed release of Shot-1; the loss append and the line's
 * formatting succeed, and the directly connected BatchManager slot throws bad_alloc on its first QHash allocation. The
 * step is run guarded, so nothing leaves it and jobFinished still follows. */
TEST(BatchWorkerPool, AThrowingLossLogStepNeverSkipsWhatFollows)
{
    GuardedStep ok;
    ASSERT_TRUE(BatchWorkerPool::runGuarded(&guardedStep, &ok));
    ASSERT_EQ(1, ok.ran);
    GuardedStep bad;
    bad.doThrow = true;
    bool threw = false;
    bool completed = true;
    try { completed = BatchWorkerPool::runGuarded(&guardedStep, &bad); }
    catch (...) { threw = true; }
    ASSERT_TRUE(!threw);
    ASSERT_TRUE(!completed);
    ASSERT_EQ(1, bad.ran);
}

/* r5, adversary d1a4e189 A1 (the json's input): the port gives NEW_PROCESS(4104), 31 distinct names 4108..4228, then a
 * second NEW_PROCESS(4104). The first 4104 is decided gone (87); before the next probe an unrelated process reuses 4104
 * and denies every open. The decision record lasts for the tree, and a full record defers no name past the probe, so the
 * duplicate is never asked in any later probe and nothing is lost. Boundary sibling: the 256th packet is a duplicate at
 * 95 ms of 100: only asks count toward the batch, so it does not end it. */
TEST(BatchWorkerPool, ADecidedNameStaysDecidedAcrossProbesAndAFullRecordDefersNoName)
{
    BatchWorkerPool::PendingNames p;
    ASSERT_TRUE(BatchWorkerPool::noteDecided(p, 4104));
    for (int i = 1; i < BatchWorkerPool::PendingNames::capacity; ++i)
        ASSERT_TRUE(BatchWorkerPool::noteDecided(p, 4104 + 4 * i));
    ASSERT_EQ((int)BatchWorkerPool::PendingNames::capacity, p.decidedCount);
    ASSERT_TRUE(BatchWorkerPool::mayReadName(p)); /* 32 decisions leave nothing on the port */
    MemberAsks m;
    ASSERT_TRUE(BatchWorkerPool::pendingRetry(p, &askMember, &m, neverSpent)); /* the next probe */
    ASSERT_EQ(0, m.asks);
    ASSERT_TRUE(!BatchWorkerPool::shouldAskName(p, 4104, false));
    ASSERT_TRUE(!BatchWorkerPool::skippedNameHoldsProbe(p, 4104));
    ASSERT_TRUE(BatchWorkerPool::shouldAskName(p, 9000, false));
    ASSERT_TRUE(BatchWorkerPool::noteDecided(p, 9000)); /* fb56930b A3: the 33rd decision is recorded too */
    ASSERT_TRUE(!BatchWorkerPool::shouldAskName(p, 9000, false));

    BatchWorkerPool::PendingNames full;
    for (int i = 0; i < BatchWorkerPool::PendingNames::capacity; ++i)
        ASSERT_TRUE(BatchWorkerPool::pendingAdd(full, 8000 + 4 * i));
    ASSERT_TRUE(!BatchWorkerPool::mayReadName(full)); /* an undecided name could not be kept: left on the port */

    const int asksCap = BatchWorkerPool::maxAsksPerCall, readsCap = BatchWorkerPool::maxReadsPerCall;
    int points = 0;
    for (int asks : { 0, 1, asksCap - 1, asksCap })
        for (int reads : { 0, 255, 256, 257, readsCap - 1, readsCap })
        {
            if (asks > reads) continue;
            ASSERT_EQ(asks >= asksCap || reads >= readsCap, BatchWorkerPool::batchOver(asks, reads));
            ++points;
        }
    ASSERT_TRUE(!BatchWorkerPool::batchOver(0, 256)); /* the 256th packet a duplicate: the batch goes on */
    ASSERT_TRUE(points > 0);
}

/* r5, adversary fb56930b A3 (the json's input): 32 recorded decisions 8000..8124, then NEW_PROCESS(9000) decided gone (87),
 * then a duplicate after 9000 is reused (open error 5). The record has room for every decision of the tree
 * (decidedCapacity); one it cannot hold leaves the tree unproven rather than asked again as new. A4 sibling: a pid the
 * tree holds already is no news on the port (nameIsHeld): no ask, no record, no hold. */
TEST(BatchWorkerPool, AGoneDecisionTheRecordCannotHoldUnprovesTheTreeAndAHeldPidIsNoNews)
{
    const int dcap = BatchWorkerPool::PendingNames::decidedCapacity;
    ASSERT_TRUE(dcap >= 1024);
    BatchWorkerPool::PendingNames p;
    for (int i = 0; i < 32; ++i)
        ASSERT_TRUE(BatchWorkerPool::noteDecided(p, 8000 + 4 * i));
    ASSERT_TRUE(BatchWorkerPool::noteDecided(p, 9000));
    ASSERT_TRUE(!BatchWorkerPool::shouldAskName(p, 9000, false)); /* the duplicate is not asked */
    ASSERT_TRUE(!BatchWorkerPool::skippedNameHoldsProbe(p, 9000));

    BatchWorkerPool::PendingNames full;
    for (int i = 0; i < dcap; ++i)
        ASSERT_TRUE(BatchWorkerPool::noteDecided(full, 20000 + 4 * i));
    ASSERT_TRUE(BatchWorkerPool::pendingAdd(full, 4104));
    MemberAsks gone;
    gone.answer = BatchWorkerPool::MemberCheck::Gone;
    bool unproven = false;
    ASSERT_TRUE(BatchWorkerPool::pendingRetry(full, &askMember, &gone, neverSpent, &unproven));
    ASSERT_EQ(1, gone.asks);
    ASSERT_TRUE(unproven); /* decided gone, but unrecordable */

    BatchWorkerPool::PendingNames room;
    ASSERT_TRUE(BatchWorkerPool::pendingAdd(room, 4104));
    MemberAsks gone2;
    gone2.answer = BatchWorkerPool::MemberCheck::Gone;
    bool unproven2 = false;
    ASSERT_TRUE(BatchWorkerPool::pendingRetry(room, &askMember, &gone2, neverSpent, &unproven2));
    ASSERT_TRUE(!unproven2);

    QVector<quint32> held;
    held << 4100 << 4104;
    ASSERT_TRUE(BatchWorkerPool::nameIsHeld(held, 4104));
    ASSERT_TRUE(!BatchWorkerPool::nameIsHeld(held, 4108));
}

/* r5, adversary fb56930b A2 (the json's input; 9ed5ad9f A3, d1a4e189 A5): a CPU or GPU proof with a valid scratch pin, three
 * failed freeze updates, then the 5000 ms unconfirmed release. The pool reports a crash, which finishProof reads as a
 * confirmed failure; once the pool has lost a tree, the scratch folder is kept, never deleted. */
TEST(BatchWorkerPool, AProofScratchFolderIsKeptOnceAPoolTreeWasLost)
{
    ASSERT_TRUE(BatchManager::mayCleanProofScratch(false));
    ASSERT_TRUE(!BatchManager::mayCleanProofScratch(true));
}

/* r5, adversary 9ed5ad9f A6 start() sibling (the json's input): the job and the port are created, then the attribute
 * storage throws bad_alloc. Whatever start() still holds when it leaves early, by a return or an exception, is closed;
 * what it handed to the child is not, and the attribute list is always deleted. */
TEST(BatchWorkerPool, StartReleasesWhatItHoldsWhenItLeavesEarly)
{
    int marker[3] = {};
    g_closed = 0;
    g_deleted = 0;
    bool threw = false;
    try
    {
        BatchWorkerPool::StartupHandles held(&countClose, &countDelete);
        held.job = &marker[0];
        held.port = &marker[1];
        throw std::bad_alloc();
    }
    catch (const std::bad_alloc &) { threw = true; }
    ASSERT_TRUE(threw);
    ASSERT_EQ(2, g_closed);
    ASSERT_EQ(0, g_deleted);

    g_closed = 0;
    {
        BatchWorkerPool::StartupHandles held(&countClose, &countDelete);
        held.job = &marker[0];
        held.port = &marker[1];
        held.attributes = &marker[2];
    }
    ASSERT_EQ(2, g_closed);
    ASSERT_EQ(1, g_deleted);

    g_closed = 0;
    g_deleted = 0;
    {
        BatchWorkerPool::StartupHandles held(&countClose, &countDelete);
        held.job = &marker[0];
        held.port = &marker[1];
        held.attributes = &marker[2];
        held.handOver();
    }
    ASSERT_EQ(0, g_closed);
    ASSERT_EQ(1, g_deleted);
}

/* r5, adversary 9ed5ad9f A7 (advisory; the json's input): at the public seam, count = -1, count = 33, decidedCount = -1 or
 * decidedCount = 33. Each helper refuses a record whose counters are outside the fixed arrays and indexes nothing. */
TEST(BatchWorkerPool, PendingNamesCountersOutsideTheirArraysAreRefused)
{
    const int cap = BatchWorkerPool::PendingNames::capacity;
    const int dcap = BatchWorkerPool::PendingNames::decidedCapacity;
    int points = 0;
    for (int count : { -1, 0, cap, cap + 1 })
        for (int decided : { -1, 0, dcap, dcap + 1 })
        {
            BatchWorkerPool::PendingNames p;
            p.count = count;
            p.decidedCount = decided;
            const bool valid = count >= 0 && count <= cap && decided >= 0 && decided <= dcap;
            ASSERT_EQ(valid, BatchWorkerPool::countsValid(p));
            ++points;
            if (valid) continue;
            ASSERT_TRUE(!BatchWorkerPool::pendingAdd(p, 4104));
            ASSERT_TRUE(!BatchWorkerPool::shouldAskName(p, 4104, false));
            ASSERT_TRUE(!BatchWorkerPool::noteDecided(p, 4104));
            bool unproven = false;
            MemberAsks m;
            ASSERT_TRUE(!BatchWorkerPool::pendingRetry(p, &askMember, &m, neverSpent, &unproven));
            ASSERT_EQ(0, m.asks);
            ASSERT_TRUE(unproven);
            ASSERT_TRUE(BatchWorkerPool::skippedNameHoldsProbe(p, 4104)); /* fails closed */
        }
    ASSERT_EQ(16, points);
}

/* r4, adversary 6d317a6a A3 (the json's input): two NEW_PROCESS(4104) packets in one probe; the first open answers 87
 * (gone), and 4104 is then reused outside the job, so a second open would be denied. The port's direct decision is
 * recorded, so the duplicate is not asked again in that probe. A full record refuses a name, and the caller then leaves
 * the rest of the port for the next probe. */
TEST(BatchWorkerPool, ANameDecidedFromThePortIsNotAskedAgainInTheSameProbe)
{
    BatchWorkerPool::PendingNames pending;
    ASSERT_TRUE(BatchWorkerPool::shouldAskName(pending, 4104, false));
    ASSERT_TRUE(BatchWorkerPool::noteDecided(pending, 4104));
    ASSERT_TRUE(!BatchWorkerPool::shouldAskName(pending, 4104, false));
    ASSERT_TRUE(BatchWorkerPool::shouldAskName(pending, 4108, false));
    BatchWorkerPool::PendingNames full;
    for (int i = 0; i < BatchWorkerPool::PendingNames::decidedCapacity; ++i)
        ASSERT_TRUE(BatchWorkerPool::noteDecided(full, 9000 + 4 * i));
    ASSERT_TRUE(!BatchWorkerPool::noteDecided(full, 4104));
    ASSERT_EQ((int)BatchWorkerPool::PendingNames::decidedCapacity, full.decidedCount);
}

/* Adversary e242d87f A1 (the json's input): NEW_PROCESS(4100) was read, NEW_PROCESS(4104) never arrived (Windows does not
 * promise a job's port messages), and both processes have since exited: ActiveProcesses=0, TotalProcesses=2, one name
 * seen. A2 (the json's input): a nested job names 4104 twice and its encoder 4108 never, so three names are seen for
 * three processes while 4108 is unaccounted. Counting names proves nothing either way: a job that counts no active
 * process is not held by its count of names (the b18048d4 A1 rule is withdrawn), and one still active always is. */
TEST(BatchWorkerPool, AJobsCountOfNamesNeitherHoldsNorFreesItsSlot)
{
    ASSERT_TRUE(!BatchWorkerPool::jobPending(0, 2, 1));
    ASSERT_TRUE(!BatchWorkerPool::jobPending(0, 3, 3));
    ASSERT_TRUE(BatchWorkerPool::jobPending(1, 2, 2));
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
