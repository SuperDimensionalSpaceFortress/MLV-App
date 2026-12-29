#include "../common/minitest.h"
#include "../common/repo_paths.h"
#include <QCoreApplication>
#include <QEventLoop>
#include <QFile>
#include <QRegularExpression>
#include <QSemaphore>
#include <QTimer>
#include <chrono>
#include <limits>

#define MLV_THUMBNAIL_JOB_TEST
#include "../../platform/qt/SessionThumbnailLookAssistWorker.h"
#include "../../platform/qt/LookAssistLifecyclePolicy.h"

namespace
{
using Pool = SessionThumbnailLookAssistWorker;
Pool::Job job(int key)
{
    Pool::Job task;
    task.clipPtrKey = key;
    task.clipPath = QStringLiteral("synthetic.mlv");
    return task;
}
}

TEST(ThumbnailLookAssist, StopRestoresPriorityAndCancelsBothWorkersBeforeJoin)
{
    QObject receiver;
    QSemaphore entered, release;
    std::atomic<int> extraProbes{0}, drained{0}, wrongPriority{0};
    int deliveries = 0;
    Pool pool;
    pool.setCallback(&receiver, [&](const Pool::Result &) { ++deliveries; });
    pool.runJob = [&](const Pool::Job &, const std::function<bool()> &cancel)
    {
        entered.release();
        release.tryAcquire(1, 10000);
        if (!cancel()) ++extraProbes;
#ifdef _WIN32
        if (GetThreadPriority(GetCurrentThread()) != THREAD_PRIORITY_NORMAL) ++wrongPriority;
#endif
        ++drained;
        Pool::Result result;
        result.success = true;
        return result;
    };
    for (int i = 1; i <= 3; ++i) pool.enqueue(job(i));
    const bool busy = entered.tryAcquire(2, 5000);
    pool.requestStop();
    release.release(3);
    pool.shutdown();
    pool.enqueue(job(4));
    pool.shutdown();
    QCoreApplication::processEvents();
    ASSERT_TRUE(busy);
    ASSERT_EQ(2, drained.load());
    ASSERT_EQ(0, extraProbes.load());
    ASSERT_EQ(0, wrongPriority.load());
    ASSERT_EQ(0, deliveries);
}

TEST(ThumbnailLookAssist, ShutdownSignalsAnActiveWorkerBeforeJoining)
{
    QSemaphore entered;
    std::atomic<int> cancelled{0}, started{0};
    Pool pool;
    pool.runJob = [&](const Pool::Job &, const std::function<bool()> &stop)
    {
        ++started;
        entered.release();
        // Deliberately hold both workers inside their jobs until shutdown itself
        // requests cancellation. Bound a broken join-before-stop implementation.
        const auto limit = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        while (!stop() && std::chrono::steady_clock::now() < limit)
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        if (stop()) ++cancelled;
        return Pool::Result{};
    };
    for (int i = 1; i <= 3; ++i) pool.enqueue(job(i));
    const bool active = entered.tryAcquire(2, 5000);
    pool.shutdown();
    ASSERT_TRUE(active);
    ASSERT_EQ(2, started.load());
    ASSERT_EQ(2, cancelled.load());
}

TEST(ThumbnailLookAssist, BriefPauseRequeuesOnceAndShutdownDiscardsWaitingWork)
{
    QSemaphore entered, probe, observed, finish, retried;
    std::atomic<int> attempts{0};
    Pool pool;
    pool.runJob = [&](const Pool::Job &, const std::function<bool()> &cancel)
    {
        Pool::Result result;
        if (++attempts == 1)
        {
            entered.release();
            probe.tryAcquire(1, 10000);
            if (cancel()) observed.release();
            finish.tryAcquire(1, 10000);
        }
        else
        {
            result.success = true;
            retried.release();
        }
        return result;
    };
    pool.enqueue(job(1));
    const bool started = entered.tryAcquire(1, 5000);
    pool.setPaused(true);
    probe.release();
    const bool sawPause = observed.tryAcquire(1, 5000);
    pool.setPaused(false);
    finish.release();
    const bool resumed = retried.tryAcquire(1, 5000);
    pool.setPaused(true);
    pool.enqueue(job(2));
    pool.shutdown();
    ASSERT_TRUE(started && sawPause && resumed);
    ASSERT_EQ(2, attempts.load());
}

// A finished job may paint the clip's icon only while the look it was made from is still the one that is wanted.
namespace
{
using look_assist_lifecycle::keepThumbnailResult;

struct IconClip
{
    ReceiptSettings receipt;
    int icon = 0;   // the job whose result was painted last, 0 = none
};

// The part of the window that a result meets: the clips by key, and the decision before anything is written.
struct IconSession
{
    std::vector<std::unique_ptr<IconClip>> clips;
    int delivered = 0, found = 0, painted = 0;
    std::function<void()> onDelivered;

    IconSession()
    {
        clips.push_back(std::make_unique<IconClip>());
        clips.push_back(std::make_unique<IconClip>());
    }
    void deliver(const Pool::Result &result)
    {
        ++delivered;
        for (auto &clip : clips)
        {
            if (reinterpret_cast<quintptr>(clip.get()) != result.clipPtrKey) continue;
            ++found;
            if (keepThumbnailResult(result.gradedReceipt, clip->receipt))
            {
                ++painted;
                clip->icon = result.analysisFrame;
            }
        }
        if (onDelivered) onDelivered();
    }
    // Runs the event loop until that many results have arrived. The timer only ends a run that would never end.
    bool waitForDelivered(int count)
    {
        QEventLoop loop;
        onDelivered = [&]() { if (delivered >= count) loop.quit(); };
        QTimer::singleShot(10000, &loop, &QEventLoop::quit);
        if (delivered < count) loop.exec();
        onDelivered = nullptr;
        return delivered >= count;
    }
};

// The job as the window makes it: the clip's address, and a copy of its receipt.
Pool::Job iconJob(const IconClip &clip, int number)
{
    Pool::Job task;
    task.clipPtrKey = reinterpret_cast<quintptr>(&clip);
    task.clipPath = QString::number(number);
    task.initialReceipt = clip.receipt;
    return task;
}

// What the real job does with that copy (pinned below), without a decode.
Pool::Result iconResult(const Pool::Job &task)
{
    Pool::Result result;
    result.clipPtrKey = task.clipPtrKey;
    result.gradedReceipt = task.initialReceipt;
    result.analysisFrame = task.clipPath.toInt();
    result.success = true;
    return result;
}

// Look Assist off and on again after a grade has landed, as the check box does it.
void landThenToggleOffAndOn(ReceiptSettings &receipt)
{
    receipt.setLookAssistGradeLanded(true);
    receipt.setLookAssistEnabled(false);
    receipt.setLookAssistGradeLanded(false);
    receipt.setLookAssistEnabled(true);
}

// The code of a source file from one text up to another: no line comments, every run of white space one blank.
QString codeBetween(const char *path, const QString &from, const QString &to)
{
    QFile file(repo_file_path(QString::fromLatin1(path)));
    if (!file.open(QIODevice::ReadOnly | QIODevice::Text)) return QString();
    const QString source = QString::fromUtf8(file.readAll());
    const int begin = source.indexOf(from);
    const int end = begin < 0 ? -1 : source.indexOf(to, begin);
    if (end < 0) return QString();
    return source.mid(begin, end - begin).remove(QRegularExpression(QStringLiteral("//[^\n]*"))).simplified();
}
}

TEST(ThumbnailStaleResult, GradeThatLandedAndWasClearedRetiresTheOlderJob)
{
    ReceiptSettings toggled;
    const ReceiptSettings madeBeforeToggle = toggled;
    ASSERT_TRUE(keepThumbnailResult(madeBeforeToggle, toggled));
    landThenToggleOffAndOn(toggled);
    ASSERT_TRUE(toggled.lookAssistEnabled() && !toggled.lookAssistGradeLanded());
    ASSERT_FALSE(keepThumbnailResult(madeBeforeToggle, toggled));

    // A second job is retired by the second landing just the same.
    const ReceiptSettings madeAfterToggle = toggled;
    ASSERT_TRUE(keepThumbnailResult(madeAfterToggle, toggled));
    landThenToggleOffAndOn(toggled);
    ASSERT_FALSE(keepThumbnailResult(madeAfterToggle, toggled));
}

TEST(ThumbnailStaleResult, ResetAfterALandedGradeRetiresTheOlderJob)
{
    ReceiptSettings receipt;
    const ReceiptSettings madeBefore = receipt;
    receipt.setLookAssistGradeLanded(true);
    receipt.setLookAssistGradeLanded(false);
    ASSERT_FALSE(keepThumbnailResult(madeBefore, receipt));

    // The next job starts from the receipt as it is now. Clearing a flag that is not set retires nothing.
    const ReceiptSettings madeAfter = receipt;
    receipt.setLookAssistGradeLanded(false);
    ASSERT_TRUE(keepThumbnailResult(madeAfter, receipt));
}

TEST(ThumbnailStaleResult, LookAssistOffBeforeAnyGradeDropsTheResult)
{
    ReceiptSettings receipt;
    const ReceiptSettings made = receipt;
    receipt.setLookAssistEnabled(false);
    ASSERT_FALSE(receipt.lookAssistGradeLanded());
    ASSERT_FALSE(keepThumbnailResult(made, receipt));
}

TEST(ThumbnailStaleResult, RetiredJobIsDroppedAndTheNextOneIsKept)
{
    ReceiptSettings receipt;
    const ReceiptSettings older = receipt;
    receipt.retireLookThumbnails();
    const ReceiptSettings newer = receipt;
    ASSERT_TRUE(keepThumbnailResult(newer, receipt));
    ASSERT_FALSE(keepThumbnailResult(older, receipt));
}

TEST(ThumbnailStaleResult, WhatAClipSwitchRewritesKeepsTheResult)
{
    ReceiptSettings receipt;
    const ReceiptSettings made = receipt;
    receipt.setLoaded();
    receipt.setTemperature(5400);
    receipt.setExposure(31);
    receipt.setFocusPixels(1);
    receipt.setStretchFactorX(1.0);
    receipt.setStretchFactorY(1.67);
    receipt.setRawBlack(20480);
    receipt.setRawWhite(15000);
    ASSERT_TRUE(keepThumbnailResult(made, receipt));
}

TEST(ThumbnailStaleResult, LandedGradeDropsTheResult)
{
    ReceiptSettings receipt;
    receipt.setLookAssistGradeLanded(true);
    const ReceiptSettings madeNow = receipt;
    ASSERT_FALSE(keepThumbnailResult(madeNow, receipt));
}

TEST(ThumbnailStaleResult, HeldJobWritesNoIconAfterALandedAndClearedGrade)
{
    QObject receiver;
    QSemaphore entered, release;
    IconSession session;
    IconClip &clip = *session.clips.front();
    Pool pool;
    pool.setCallback(&receiver, [&](const Pool::Result &result) { session.deliver(result); });
    pool.runJob = [&](const Pool::Job &task, const std::function<bool()> &)
    {
        entered.release();
        release.tryAcquire(1, 10000);
        return iconResult(task);
    };
    pool.enqueue(iconJob(clip, 1));
    const bool started = entered.tryAcquire(1, 5000);
    landThenToggleOffAndOn(clip.receipt);
    release.release();
    const bool arrived = session.waitForDelivered(1);
    pool.shutdown();
    ASSERT_TRUE(started && arrived);
    ASSERT_EQ(1, session.found);
    ASSERT_EQ(0, session.painted);
    ASSERT_EQ(0, clip.icon);
}

TEST(ThumbnailStaleResult, RetiredJobThatEndsLastLeavesTheNewerIcon)
{
    QObject receiver;
    QSemaphore firstEntered, releaseFirst;
    IconSession session;
    IconClip &clip = *session.clips.front();
    Pool pool;
    pool.setCallback(&receiver, [&](const Pool::Result &result) { session.deliver(result); });
    pool.runJob = [&](const Pool::Job &task, const std::function<bool()> &)
    {
        if (task.clipPath == QLatin1String("1"))
        {
            firstEntered.release();
            releaseFirst.tryAcquire(1, 10000);
        }
        return iconResult(task);
    };
    pool.enqueue(iconJob(clip, 1));
    const bool started = firstEntered.tryAcquire(1, 5000);
    clip.receipt.retireLookThumbnails();
    pool.enqueue(iconJob(clip, 2));
    const bool newerArrived = session.waitForDelivered(1);
    const int iconOfNewer = clip.icon;
    releaseFirst.release();
    const bool olderArrived = session.waitForDelivered(2);
    pool.shutdown();
    ASSERT_TRUE(started && newerArrived && olderArrived);
    ASSERT_EQ(2, session.found);
    ASSERT_EQ(2, iconOfNewer);
    ASSERT_EQ(2, clip.icon);
    ASSERT_EQ(1, session.painted);
}

TEST(ThumbnailStaleResult, ResultOfARemovedClipIsDeliveredAndTouchesNothing)
{
    QObject receiver;
    QSemaphore entered, release;
    IconSession session;
    Pool pool;
    pool.setCallback(&receiver, [&](const Pool::Result &result) { session.deliver(result); });
    pool.runJob = [&](const Pool::Job &task, const std::function<bool()> &)
    {
        entered.release();
        release.tryAcquire(1, 10000);
        return iconResult(task);
    };
    pool.enqueue(iconJob(*session.clips.front(), 1));
    const bool started = entered.tryAcquire(1, 5000);
    session.clips.erase(session.clips.begin());   // frees it: only its address is left, in the job
    release.release();
    const bool arrived = session.waitForDelivered(1);
    pool.shutdown();
    ASSERT_TRUE(started && arrived);
    ASSERT_EQ(0, session.found);   // the only branch that reads or writes a clip was not taken
    ASSERT_EQ(0, session.painted);
    ASSERT_EQ(0, session.clips.front()->icon);
}

// The window cannot be built headless, so its source is read.
TEST(ThumbnailStaleResult, WindowDecidesBeforeItMarksOrPaintsTheClip)
{
    const QString code = codeBetween("platform/qt/MainWindow.cpp",
        QStringLiteral("void MainWindow::enqueueSessionThumbnailLookAssist( ClipInformation *clip )"),
        QStringLiteral("void MainWindow::setPreviewMode( void )"));
    // One unbroken run of statements, so that nothing can stand around the decision.
    const int decide = code.indexOf(QStringLiteral(
        "if( !targetClip || !targetClip->getReceipt() || targetRow < 0 ) return; "
        "ReceiptSettings *targetReceipt = targetClip->getReceipt(); "
        "if( !look_assist_lifecycle::keepThumbnailResult( result.gradedReceipt, *targetReceipt ) ) return; "
        "m_preGradedThumbnailClips.insert( result.clipPtrKey ); "
        "const double hStretch = "));
    const int paint = code.indexOf(QStringLiteral("m_pModel->setData("));
    ASSERT_TRUE(paint >= 0);
    ASSERT_TRUE(decide >= 0);
    ASSERT_TRUE(decide < paint);
    ASSERT_EQ(1, code.count(QStringLiteral("m_preGradedThumbnailClips.insert(")));
    ASSERT_EQ(1, code.count(QStringLiteral("setData(")));
    ASSERT_TRUE(code.contains(QStringLiteral("job.initialReceipt = *clipReceipt;")));
}

TEST(ThumbnailStaleResult, PasteOntoAnUngradedInactiveClipRetiresThenQueues)
{
    const QString code = codeBetween("platform/qt/MainWindow.cpp",
        QStringLiteral("void MainWindow::pasteReceiptFromClipboardTo(int row)"),
        QStringLiteral("void MainWindow::setSliders(ReceiptSettings *receipt, bool paste)"));
    ASSERT_FALSE(code.isEmpty());
    // From the first statement on: the flag is read, the paste replaces it, the old job is retired, the new one is queued.
    ASSERT_TRUE(code.startsWith(QStringLiteral(
        "void MainWindow::pasteReceiptFromClipboardTo(int row) { "
        "if( row == SESSION_ACTIVE_CLIP_ROW ) { setReceipt( GET_RECEIPT(row) ); } "
        "const bool hadGrade = GET_RECEIPT(row)->lookAssistGradeLanded(); "
        "replaceReceipt( GET_RECEIPT(row), m_pReceiptClipboard, true ); "
        "if( row != SESSION_ACTIVE_CLIP_ROW && !hadGrade ) { GET_RECEIPT(row)->retireLookThumbnails(); "
        "enqueueSessionThumbnailLookAssist( GET_CLIP( row ) ); } ")));
}

TEST(ThumbnailStaleResult, StretchFactorOfAReceiptNeverGivesAnUnusableIconSide)
{
    using look_assist_lifecycle::iconSide;
    ASSERT_EQ(320, iconSide(320, 1e100));
    ASSERT_EQ(180, iconSide(180, std::numeric_limits<double>::infinity()));
    ASSERT_EQ(320, iconSide(320, std::numeric_limits<double>::quiet_NaN()));
    ASSERT_EQ(320, iconSide(320, -1e100));
    ASSERT_EQ(320, iconSide(320, 1e6));
    // Every factor that the stretch controls offer gives the side it gave before.
    for (const double factor : {1.0, 1.25, 1.3333, 1.5, 1.6667, 1.75, 1.8, 2.0, 3.0, 0.3333})
        for (const int side : {1, 180, 320, 1137})
        {
            const int before = qMax(1, qRound(side * factor));
            ASSERT_EQ(before, iconSide(side, factor));
        }

    // Both places that stretch a session icon use it.
    const QString code = codeBetween("platform/qt/MainWindow.cpp",
        QStringLiteral("void MainWindow::previewPicture("),
        QStringLiteral("void MainWindow::setPreviewMode( void )"));
    ASSERT_TRUE(code.contains(QStringLiteral(
        "img.scaled( look_assist_lifecycle::iconSide( width, hStretch ), "
        "look_assist_lifecycle::iconSide( height, vStretch ),")));
    ASSERT_TRUE(code.contains(QStringLiteral(
        "result.thumbnailImage.scaled( look_assist_lifecycle::iconSide( result.thumbnailImage.width(), hStretch ), "
        "look_assist_lifecycle::iconSide( result.thumbnailImage.height(), vStretch ),")));
    ASSERT_EQ(2, code.count(QStringLiteral(".scaled(")));
}

TEST(ThumbnailStaleResult, JobHandsBackTheReceiptItWasGiven)
{
    const QString code = codeBetween("platform/qt/SessionThumbnailLookAssistWorker.h",
        QStringLiteral("static Result runJob("), QStringLiteral("#endif"));
    ASSERT_EQ(1, code.count(QStringLiteral("result.gradedReceipt = ")));
    ASSERT_TRUE(code.contains(QStringLiteral(
        "{ Result result; result.clipPtrKey = job.clipPtrKey; result.sessionGeneration = job.sessionGeneration; "
        "result.gradedReceipt = job.initialReceipt; ")));
    ASSERT_FALSE(code.contains(QStringLiteral("setLookAssistGradeLanded")));
    ASSERT_FALSE(code.contains(QStringLiteral("retireLookThumbnails")));
}
