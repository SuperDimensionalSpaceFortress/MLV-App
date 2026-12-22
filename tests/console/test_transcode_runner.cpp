#include "../common/minitest.h"
#include "../../platform/qt/TranscodeJobRunner.h"

#include <QEventLoop>
#include <QTimer>
#include <QVector>

namespace {

static QString shellExe()
{
#ifdef Q_OS_WIN
    return QStringLiteral("cmd.exe");
#else
    return QStringLiteral("/bin/sh");
#endif
}

static QStringList exitArgs(int code)
{
#ifdef Q_OS_WIN
    return {QStringLiteral("/c"), QStringLiteral("exit %1").arg(code)};
#else
    return {QStringLiteral("-c"), QStringLiteral("exit %1").arg(code)};
#endif
}

static QStringList sleepArgs()
{
#ifdef Q_OS_WIN
    return {QStringLiteral("/c"), QStringLiteral("ping -n 30 127.0.0.1 >nul")};
#else
    return {QStringLiteral("-c"), QStringLiteral("sleep 30")};
#endif
}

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

TEST(TranscodeRunner, SequentialOrderAndEventLoopResponsive)
{
    TranscodeJobRunner runner;
    QVector<int> startedOrder;
    QVector<int> completedOrder;
    bool finishedFired = false;
    bool cancelledOut = true;
    QStringList succeededOut;
    QStringList errorsOut;

    QObject::connect(&runner, &TranscodeJobRunner::taskStarted, &runner, [&](int idx, int, const QString &) {
        startedOrder.append(idx);
    });
    QObject::connect(&runner, &TranscodeJobRunner::taskCompleted, &runner, [&](int idx, bool, const QString &, const QString &) {
        completedOrder.append(idx);
    });
    QObject::connect(&runner, &TranscodeJobRunner::finished, &runner, [&](const QStringList &s, const QStringList &e, bool c) {
        finishedFired = true;
        succeededOut = s;
        errorsOut = e;
        cancelledOut = c;
    });

    const QList<TranscodeTask> tasks = {
        {shellExe(), exitArgs(0), QStringLiteral("out0.mlv")},
        {shellExe(), exitArgs(0), QStringLiteral("out1.mlv")},
        {shellExe(), exitArgs(0), QStringLiteral("out2.mlv")},
    };

    ASSERT_TRUE(runner.start(tasks));
    ASSERT_TRUE(runner.isRunning());
    // Busy slot refuses concurrent start.
    ASSERT_FALSE(runner.start(tasks));

    bool tickFired = false;
    QTimer::singleShot(1, &runner, [&]() { tickFired = true; });
    ASSERT_TRUE(pumpUntilDone(10000, [&]() { return finishedFired && tickFired; }));

    ASSERT_FALSE(runner.isRunning());
    ASSERT_FALSE(cancelledOut);
    ASSERT_TRUE(errorsOut.isEmpty());
    ASSERT_EQ(startedOrder.size(), 3);
    ASSERT_EQ(completedOrder.size(), 3);
    for (int i = 0; i < 3; ++i) {
        ASSERT_EQ(startedOrder[i], i);
        ASSERT_EQ(completedOrder[i], i);
    }
    ASSERT_EQ(succeededOut.size(), 3);
    ASSERT_TRUE(succeededOut[0] == QStringLiteral("out0.mlv"));
    ASSERT_TRUE(succeededOut[1] == QStringLiteral("out1.mlv"));
    ASSERT_TRUE(succeededOut[2] == QStringLiteral("out2.mlv"));
}

TEST(TranscodeRunner, RecordsNonZeroExitAndFailedToStartWithoutDroppingNext)
{
    TranscodeJobRunner runner;
    bool finishedFired = false;
    QStringList succeededOut;
    QStringList errorsOut;

    QObject::connect(&runner, &TranscodeJobRunner::finished, &runner, [&](const QStringList &s, const QStringList &e, bool) {
        finishedFired = true;
        succeededOut = s;
        errorsOut = e;
    });

    const QList<TranscodeTask> tasks = {
        {shellExe(), exitArgs(0), QStringLiteral("ok0.mlv")},
        {shellExe(), exitArgs(7), QStringLiteral("bad1.mlv")},
        {QStringLiteral("mlvapp_nonexistent_raw2mlv_binary_12345"), {}, QStringLiteral("bad2.mlv")},
        {shellExe(), exitArgs(0), QStringLiteral("ok3.mlv")},
    };

    ASSERT_TRUE(runner.start(tasks));
    ASSERT_TRUE(pumpUntilDone(10000, [&]() { return finishedFired; }));
    ASSERT_FALSE(runner.isRunning());
    ASSERT_EQ(succeededOut.size(), 2);
    ASSERT_TRUE(succeededOut[0] == QStringLiteral("ok0.mlv"));
    ASSERT_TRUE(succeededOut[1] == QStringLiteral("ok3.mlv"));
    ASSERT_EQ(errorsOut.size(), 2);
}

TEST(TranscodeRunner, CancelWaitsForChildExitBeforeFreeingSlot)
{
    TranscodeJobRunner runner;
    bool finishedFired = false;
    bool cancelledOut = false;
    QStringList succeededOut;

    QObject::connect(&runner, &TranscodeJobRunner::finished, &runner, [&](const QStringList &s, const QStringList &, bool c) {
        finishedFired = true;
        succeededOut = s;
        cancelledOut = c;
    });

    const QList<TranscodeTask> tasks = {
        {shellExe(), sleepArgs(), QStringLiteral("slow0.mlv")},
        {shellExe(), exitArgs(0), QStringLiteral("never1.mlv")},
    };

    ASSERT_TRUE(runner.start(tasks));
    ASSERT_TRUE(runner.isRunning());
    runner.cancel();
    ASSERT_TRUE(pumpUntilDone(10000, [&]() { return finishedFired; }));
    ASSERT_TRUE(cancelledOut);
    ASSERT_FALSE(runner.isRunning());
    ASSERT_TRUE(succeededOut.isEmpty());

    // Slot is now free and reusable.
    finishedFired = false;
    ASSERT_TRUE(runner.start({{shellExe(), exitArgs(0), QStringLiteral("after.mlv")}}));
    ASSERT_TRUE(pumpUntilDone(10000, [&]() { return finishedFired; }));
    ASSERT_EQ(runner.succeededOutputs().size(), 1);
}

TEST(TranscodeRunner, CancelledRunTimerDoesNotKillReusedSecondRun)
{
    TranscodeJobRunner runner;
    bool finishedFired = false;
    bool cancelledOut = false;
    QStringList succeededOut;
    QStringList errorsOut;

    QObject::connect(&runner, &TranscodeJobRunner::finished, &runner, [&](const QStringList &s, const QStringList &e, bool c) {
        finishedFired = true;
        succeededOut = s;
        errorsOut = e;
        cancelledOut = c;
    });

    // 1. Start a task that exits well before the 1500 ms kill timer, call cancel() while running,
    //    and wait for it to finish (reproduces luna r1 A1 deterministically on Windows console apps too).
#ifdef Q_OS_WIN
    const QStringList fastExitArgs = {QStringLiteral("/c"), QStringLiteral("ping -n 2 127.0.0.1 >nul")};
#else
    const QStringList fastExitArgs = {QStringLiteral("-c"), QStringLiteral("sleep 0.2")};
#endif
    ASSERT_TRUE(runner.start({{shellExe(), fastExitArgs, QStringLiteral("cancel_me.mlv")}}));
    runner.cancel();
    ASSERT_TRUE(pumpUntilDone(10000, [&]() { return finishedFired; }));
    ASSERT_TRUE(cancelledOut);

    // 2. Immediately reuse the runner for a task lasting > 1500 ms (~3.0 s) and exiting 0.
    //    luna r1 A1: an uncancelled/ungenerated singleShot timer from run 1 kills run 2 at 1500 ms.
    finishedFired = false;
    cancelledOut = true;
    succeededOut.clear();
    errorsOut.clear();
#ifdef Q_OS_WIN
    const QStringList waitArgs = {QStringLiteral("/c"), QStringLiteral("ping -n 4 127.0.0.1 >nul")};
#else
    const QStringList waitArgs = {QStringLiteral("-c"), QStringLiteral("sleep 2.2")};
#endif
    ASSERT_TRUE(runner.start({{shellExe(), waitArgs, QStringLiteral("second_long.mlv")}}));
    ASSERT_TRUE(pumpUntilDone(15000, [&]() { return finishedFired; }));
    ASSERT_FALSE(cancelledOut);
    ASSERT_TRUE(errorsOut.isEmpty());
    ASSERT_EQ(succeededOut.size(), 1);
    ASSERT_TRUE(succeededOut[0] == QStringLiteral("second_long.mlv"));
}
