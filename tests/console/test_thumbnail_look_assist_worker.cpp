#include "../common/minitest.h"
#include <QCoreApplication>
#include <QEventLoop>
#include <QSemaphore>
#include <QTimer>
#include <algorithm>
#include <chrono>
#include <new>

#define MLV_THUMBNAIL_JOB_TEST
#include "../../platform/qt/SessionThumbnailLookAssistWorker.h"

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

// LOOK-ASSIST-WORKER-THROW-GUARDS-1: an exception out of a job ended the app. Each thread loses its job and takes the next one: two jobs
// that are held at the same time can only be held by both threads.
TEST(ThumbnailLookAssist, AThrowingJobIsOverAndBothThreadsTakeTheNextOne)
{
    QObject receiver;
    QSemaphore entered, goThrow, go;
    std::vector<int> delivered;
    QEventLoop loop;
    Pool pool;
    pool.setCallback(&receiver, [&](const Pool::Result &result)
    {
        delivered.push_back(int(result.clipPtrKey));
        if (delivered.size() == 2) loop.quit();
    });
    pool.runJob = [&](const Pool::Job &task, const std::function<bool()> &)
    {
        entered.release();
        (task.clipPtrKey <= 2 ? goThrow : go).tryAcquire(1, 10000);
        if (task.clipPtrKey <= 2) throw std::bad_alloc();
        Pool::Result result;
        result.clipPtrKey = task.clipPtrKey;
        result.success = true;
        return result;
    };
    for (int i = 1; i <= 4; ++i) pool.enqueue(job(i));
    const bool bothThrow = entered.tryAcquire(2, 5000);
    goThrow.release(2);
    const bool bothLive = entered.tryAcquire(2, 5000);
    go.release(2);
    QTimer::singleShot(10000, &loop, &QEventLoop::quit);
    if (delivered.size() < 2) loop.exec();
    pool.shutdown();
    std::sort(delivered.begin(), delivered.end());
    ASSERT_TRUE(bothThrow && bothLive);
    ASSERT_TRUE((delivered == std::vector<int>{3, 4}));
}

// The catch of the thread ends where the result is queued. What the window then does with it takes memory as well, and an exception out
// of that goes up through the event loop. The events are given out directly here, so that it would arrive in this row.
TEST(ThumbnailLookAssist, AResultThatTheWindowCannotTakeDoesNotEndTheEventLoop)
{
    QObject receiver;
    std::vector<int> taken;
    int throws = 0;
    bool escaped = false;
    Pool pool;
    pool.setCallback(&receiver, [&](const Pool::Result &result)
    {
        if (result.clipPtrKey == 1)
        {
            ++throws;
            throw std::bad_alloc();
        }
        taken.push_back(int(result.clipPtrKey));
    });
    pool.runJob = [&](const Pool::Job &task, const std::function<bool()> &)
    {
        Pool::Result result;
        result.clipPtrKey = task.clipPtrKey;
        result.success = true;
        return result;
    };
    for (int i = 1; i <= 3; ++i) pool.enqueue(job(i));
    const auto limit = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while ((throws < 1 || taken.size() < 2) && !escaped && std::chrono::steady_clock::now() < limit)
    {
        try { QCoreApplication::sendPostedEvents(&receiver, QEvent::MetaCall); }
        catch (...) { escaped = true; }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    pool.shutdown();
    std::sort(taken.begin(), taken.end());
    ASSERT_FALSE(escaped);
    ASSERT_EQ(1, throws);
    ASSERT_TRUE((taken == std::vector<int>{2, 3}));
}

// The C caller of the raw decoder catches what the decoder throws, so the job ends as if nothing was wrong. It is over all the same.
extern "C" void stubDecoderThrew(void);
TEST(ThumbnailLookAssist, AJobInWhichTheDecoderThrewHasNoResult)
{
    QObject receiver;
    QSemaphore entered, go;
    std::vector<int> delivered;
    int later = 0;
    QEventLoop loop;
    Pool pool;
    pool.setCallback(&receiver, [&](const Pool::Result &result)
    {
        delivered.push_back(int(result.clipPtrKey));
        if (result.clipPtrKey > 1 && ++later == 2) loop.quit();
    });
    pool.runJob = [&](const Pool::Job &task, const std::function<bool()> &)
    {
        if (task.clipPtrKey == 1) stubDecoderThrew();
        entered.release();
        go.tryAcquire(1, 10000);
        Pool::Result result;
        result.clipPtrKey = task.clipPtrKey;
        result.success = true;
        return result;
    };
    pool.enqueue(job(1));
    const bool started = entered.tryAcquire(1, 5000);
    pool.enqueue(job(2));
    pool.enqueue(job(3));
    go.release();
    // Both threads hold one of the later jobs, so what the first one gave is in the queue of the receiver already.
    const bool bothLater = entered.tryAcquire(2, 5000);
    go.release(2);
    QTimer::singleShot(10000, &loop, &QEventLoop::quit);
    if (later < 2) loop.exec();
    pool.shutdown();
    std::sort(delivered.begin(), delivered.end());
    ASSERT_TRUE(started && bothLater);
    ASSERT_TRUE((delivered == std::vector<int>{2, 3}));
}

// The job asks this before each of its renders, so it ends at the next one.
TEST(ThumbnailLookAssist, TheCancelQuestionOfAJobIsTrueAfterAThrowOfTheDecoder)
{
    QSemaphore asked;
    std::atomic<int> before{-1}, after{-1};
    Pool pool;
    pool.runJob = [&](const Pool::Job &, const std::function<bool()> &cancel)
    {
        before = cancel();
        stubDecoderThrew();
        after = cancel();
        asked.release();
        return Pool::Result{};
    };
    pool.enqueue(job(1));
    const bool ran = asked.tryAcquire(1, 5000);
    pool.shutdown();
    ASSERT_TRUE(ran);
    ASSERT_EQ(0, before.load());
    ASSERT_EQ(1, after.load());
}

// A job that a pause ends goes back to the front of the queue. One that threw does not, whatever the pause says.
TEST(ThumbnailLookAssist, AJobThatThrowsDuringAPauseIsNotRunAgainAfterIt)
{
    QSemaphore entered, go, asked;
    std::atomic<int> throwing{0}, sawPause{0};
    Pool pool;
    pool.runJob = [&](const Pool::Job &task, const std::function<bool()> &cancel)
    {
        if (task.clipPtrKey == 1) ++throwing;
        entered.release();
        go.tryAcquire(1, 10000);
        if (task.clipPtrKey == 1)
        {
            if (cancel()) ++sawPause;
            asked.release();
            throw std::bad_alloc();
        }
        return Pool::Result{};
    };
    pool.enqueue(job(1));
    const bool started = entered.tryAcquire(1, 5000);
    pool.setPaused(true);
    go.release();
    const bool askedInPause = asked.tryAcquire(1, 5000);
    pool.enqueue(job(2));
    pool.enqueue(job(3));
    pool.setPaused(false);
    // Both threads hold one of the later jobs, so the thread of job 1 is done with it, and a second run of it would have come first.
    const bool bothLater = entered.tryAcquire(2, 5000);
    go.release(2);
    pool.shutdown();
    ASSERT_TRUE(started && askedInPause && bothLater);
    ASSERT_EQ(1, throwing.load());
    ASSERT_EQ(1, sawPause.load());
}
