#include "../common/minitest.h"
#include "../../platform/qt/SingleFrameExportRunner.h"

#include <QEventLoop>
#include <QThread>
#include <QTimer>
#include <atomic>
#include <stdexcept>

namespace {

static bool pumpUntilDone(int timeoutMs, const std::function<bool()> &pred)
{
    if (pred()) {
        return true;
    }
    QEventLoop loop;
    QTimer timeout;
    timeout.setSingleShot(true);
    QObject::connect(&timeout, &QTimer::timeout, &loop, &QEventLoop::quit);
    timeout.start(timeoutMs);

    QTimer poll;
    QObject::connect(&poll, &QTimer::timeout, &loop, [&]() {
        if (pred()) {
            loop.quit();
        }
    });
    poll.start(5);
    loop.exec();
    return pred();
}

} // namespace

TEST(SingleFrameExportRunner, RunsOffGuiThreadAndKeepsEventLoopResponsive)
{
    SingleFrameExportRunner runner;
    QThread *guiThread = QThread::currentThread();
    QThread *workerThread = nullptr;
    bool finishedFired = false;
    SingleFrameExportResult got;
    std::atomic<int> timerTicks{0};

    QObject::connect(&runner, &SingleFrameExportRunner::finished, &runner,
                     [&](const SingleFrameExportResult &res) {
                         finishedFired = true;
                         got = res;
                     });

    QTimer heartbeat;
    QObject::connect(&heartbeat, &QTimer::timeout, &runner, [&]() {
        timerTicks.fetch_add(1);
    });
    heartbeat.start(10);

    const bool started = runner.start([&]() -> SingleFrameExportResult {
        workerThread = QThread::currentThread();
        QThread::msleep(60);
        SingleFrameExportResult res;
        res.ok = true;
        return res;
    });
    ASSERT_TRUE(started);
    ASSERT_TRUE(runner.isRunning());
    ASSERT_FALSE(runner.start([]() { return SingleFrameExportResult{}; }));

    ASSERT_TRUE(pumpUntilDone(3000, [&]() { return finishedFired; }));
    heartbeat.stop();

    ASSERT_FALSE(runner.isRunning());
    ASSERT_TRUE(workerThread != nullptr);
    ASSERT_TRUE(workerThread != guiThread);
    ASSERT_TRUE(got.ok);
    ASSERT_TRUE(timerTicks.load() >= 1);
}

TEST(SingleFrameExportRunner, PropagatesErrorAndWarningPayloads)
{
    SingleFrameExportRunner runner;
    bool finishedFired = false;
    SingleFrameExportResult got;

    QObject::connect(&runner, &SingleFrameExportRunner::finished, &runner,
                     [&](const SingleFrameExportResult &res) {
                         finishedFired = true;
                         got = res;
                     });

    ASSERT_TRUE(runner.start([]() -> SingleFrameExportResult {
        SingleFrameExportResult res;
        res.ok = false;
        res.isWarning = true;
        res.title = QStringLiteral("Busy");
        res.message = QStringLiteral("Another export holds folder.");
        return res;
    }));
    ASSERT_TRUE(pumpUntilDone(3000, [&]() { return finishedFired; }));
    ASSERT_FALSE(got.ok);
    ASSERT_TRUE(got.isWarning);
    ASSERT_EQ(got.title.toStdString(), std::string("Busy"));
    ASSERT_EQ(got.message.toStdString(), std::string("Another export holds folder."));
}

TEST(SingleFrameExportRunner, ReusesSingleWorkerThreadAcrossRunnerInstances)
{
    QThread *guiThread = QThread::currentThread();
    QThread *firstWorker = nullptr;
    QThread *lastWorker = nullptr;
    std::atomic<int> tlsInitCount{0};

    for (int i = 0; i < 5; ++i) {
        SingleFrameExportRunner runner;
        bool finishedFired = false;
        QThread *seen = nullptr;
        QObject::connect(&runner, &SingleFrameExportRunner::finished, &runner,
                         [&](const SingleFrameExportResult &res) {
                             ASSERT_TRUE(res.ok);
                             finishedFired = true;
                         });
        ASSERT_TRUE(runner.start([&]() -> SingleFrameExportResult {
            thread_local bool tlsInitialized = false;
            if (!tlsInitialized) {
                tlsInitialized = true;
                tlsInitCount.fetch_add(1);
            }
            seen = QThread::currentThread();
            SingleFrameExportResult res;
            res.ok = true;
            return res;
        }));
        ASSERT_TRUE(pumpUntilDone(3000, [&]() { return finishedFired; }));
        ASSERT_TRUE(seen != nullptr);
        ASSERT_TRUE(seen != guiThread);
        if (!firstWorker) {
            firstWorker = seen;
        } else {
            ASSERT_EQ(seen, firstWorker);
        }
        lastWorker = seen;
    }

    ASSERT_EQ(lastWorker, firstWorker);
    ASSERT_EQ(tlsInitCount.load(), 1);
}

TEST(SingleFrameExportRunner, WaitBlocksWithoutStoppingSharedWorker)
{
    QThread *worker1 = nullptr;
    QThread *worker2 = nullptr;
    std::atomic<bool> ran1{false};
    {
        SingleFrameExportRunner runner;
        ASSERT_TRUE(runner.start([&]() -> SingleFrameExportResult {
            worker1 = QThread::currentThread();
            QThread::msleep(40);
            ran1.store(true);
            SingleFrameExportResult res;
            res.ok = true;
            return res;
        }));
        // Destroy runner while work is in flight; destructor waits without killing shared worker.
    }
    ASSERT_TRUE(ran1.load());

    SingleFrameExportRunner next;
    bool done2 = false;
    QObject::connect(&next, &SingleFrameExportRunner::finished, &next,
                     [&](const SingleFrameExportResult &res) {
                         ASSERT_TRUE(res.ok);
                         done2 = true;
                     });
    ASSERT_TRUE(next.start([&]() -> SingleFrameExportResult {
        worker2 = QThread::currentThread();
        SingleFrameExportResult res;
        res.ok = true;
        return res;
    }));
    ASSERT_TRUE(pumpUntilDone(3000, [&]() { return done2; }));
    ASSERT_EQ(worker2, worker1);
}

TEST(SingleFrameExportRunner, ConvertsThrownExceptionToErrorResultAndReusesWorker)
{
    SingleFrameExportRunner runner;
    QThread *worker1 = nullptr;
    QThread *worker2 = nullptr;
    bool finishedFired = false;
    SingleFrameExportResult got;

    QObject::connect(&runner, &SingleFrameExportRunner::finished, &runner,
                     [&](const SingleFrameExportResult &res) {
                         finishedFired = true;
                         got = res;
                     });

    ASSERT_TRUE(runner.start([&]() -> SingleFrameExportResult {
        worker1 = QThread::currentThread();
        throw std::runtime_error("simulated AVIR thread failure");
    }));
    ASSERT_TRUE(pumpUntilDone(3000, [&]() { return finishedFired; }));
    ASSERT_FALSE(runner.isRunning());
    ASSERT_FALSE(got.ok);
    ASSERT_FALSE(got.isWarning);
    ASSERT_TRUE(got.message.contains(QStringLiteral("simulated AVIR thread failure")));

    finishedFired = false;
    got = SingleFrameExportResult{};
    ASSERT_TRUE(runner.start([&]() -> SingleFrameExportResult {
        worker2 = QThread::currentThread();
        SingleFrameExportResult res;
        res.ok = true;
        return res;
    }));
    ASSERT_TRUE(pumpUntilDone(3000, [&]() { return finishedFired; }));
    ASSERT_TRUE(got.ok);
    ASSERT_EQ(worker2, worker1);
}

TEST(SingleFrameExportRunner, HandlesBadAllocAndUnknownThrowWithoutStrandingWorker)
{
    SingleFrameExportRunner runner;
    QThread *worker1 = nullptr;
    QThread *worker2 = nullptr;
    bool finishedFired = false;
    SingleFrameExportResult got;

    QObject::connect(&runner, &SingleFrameExportRunner::finished, &runner,
                     [&](const SingleFrameExportResult &res) {
                         finishedFired = true;
                         got = res;
                     });

    ASSERT_TRUE(runner.start([&]() -> SingleFrameExportResult {
        worker1 = QThread::currentThread();
        throw std::bad_alloc();
    }));
    ASSERT_TRUE(pumpUntilDone(3000, [&]() { return finishedFired; }));
    ASSERT_FALSE(runner.isRunning());
    ASSERT_FALSE(got.ok);
    ASSERT_FALSE(got.isWarning);
    ASSERT_TRUE(got.message.contains(QStringLiteral("out of memory")));

    finishedFired = false;
    got = SingleFrameExportResult{};
    ASSERT_TRUE(runner.start([&]() -> SingleFrameExportResult {
        throw 7;
    }));
    ASSERT_TRUE(pumpUntilDone(3000, [&]() { return finishedFired; }));
    ASSERT_FALSE(runner.isRunning());
    ASSERT_FALSE(got.ok);
    ASSERT_FALSE(got.isWarning);
    ASSERT_TRUE(got.message.contains(QStringLiteral("unexpected error")));

    finishedFired = false;
    got = SingleFrameExportResult{};
    ASSERT_TRUE(runner.start([&]() -> SingleFrameExportResult {
        worker2 = QThread::currentThread();
        SingleFrameExportResult res;
        res.ok = true;
        return res;
    }));
    ASSERT_TRUE(pumpUntilDone(3000, [&]() { return finishedFired; }));
    ASSERT_TRUE(got.ok);
    ASSERT_EQ(worker2, worker1);
}
