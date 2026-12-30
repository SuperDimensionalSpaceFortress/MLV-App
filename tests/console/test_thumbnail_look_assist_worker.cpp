#include "../common/minitest.h"
#include <QCoreApplication>
#include <QSemaphore>
#include <chrono>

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

TEST(ThumbnailLookAssist, AResultCarriesTheReceiptItsJobWasStartedWith)
{
    QObject receiver;
    std::vector<std::pair<int, int>> delivered;   // Dual ISO of the job's receipt and of the one the picture was made with
    Pool pool;
    pool.setCallback(&receiver, [&](const Pool::Result &result)
    {
        ReceiptSettings started = result.initialReceipt;
        ReceiptSettings made = result.gradedReceipt;
        delivered.emplace_back(started.dualIso(), made.dualIso());
    });
    pool.runJob = [](const Pool::Job &task, const std::function<bool()> &)
    {
        Pool::Result result;
        result.gradedReceipt = task.initialReceipt;
        result.gradedReceipt.setDualIso(1);
        result.success = true;
        return result;
    };
    Pool::Job task = job(1);
    task.initialReceipt.setDualIso(2);
    pool.enqueue(task);
    const auto limit = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (delivered.empty() && std::chrono::steady_clock::now() < limit)
    {
        QCoreApplication::processEvents();
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    pool.shutdown();
    ASSERT_EQ(1, static_cast<int>(delivered.size()));
    ASSERT_EQ(2, delivered[0].first);
    ASSERT_EQ(1, delivered[0].second);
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
