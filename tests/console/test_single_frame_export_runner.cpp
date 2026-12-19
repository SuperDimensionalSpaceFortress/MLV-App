#include "../common/minitest.h"
#include "../../platform/qt/SingleFrameExportRunner.h"

#include <QEventLoop>
#include <QThread>
#include <QTimer>
#include <atomic>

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
