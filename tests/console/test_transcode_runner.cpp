#include "../common/minitest.h"
#include "../common/repo_paths.h"
#include "../../platform/qt/TranscodeJobRunner.h"
#include "../../platform/qt/TranscodeOutputNames.h"

#include <QCoreApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QFile>
#include <QFileInfo>
#include <QProcess>
#include <QTemporaryDir>
#include <QThread>
#include <QTimer>
#include <QVector>
#include <functional>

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

static QStringList termIgnoringArgs(int seconds, const QString &readyFile)
{
#ifdef Q_OS_WIN
    Q_UNUSED(readyFile);
    return {QStringLiteral("/c"), QStringLiteral("ping -n %1 127.0.0.1 >nul").arg(seconds)};
#else
    return {QStringLiteral("-c"),
            QStringLiteral("trap '' TERM; printf ready > '%1'; sleep %2").arg(readyFile).arg(seconds)};
#endif
}

static bool pumpUntilDone(int timeoutMs, const std::function<bool()> &pred)
{
    QElapsedTimer deadline;
    deadline.start();
    if (pred()) {
        return deadline.elapsed() < timeoutMs;
    }
    QEventLoop loop;
    QTimer timeout;
    timeout.setSingleShot(true);
    timeout.setTimerType(Qt::PreciseTimer);
    QObject::connect(&timeout, &QTimer::timeout, &loop, [&]() {
        const qint64 remaining = timeoutMs - deadline.elapsed();
        if (remaining <= 0) {
            loop.quit();
            return;
        }
        if (pred()) {
            loop.quit();
            return;
        }
        timeout.start(static_cast<int>(remaining));
    });
    timeout.start(qMax(0, timeoutMs));

    QTimer poll;
    poll.setTimerType(Qt::PreciseTimer);
    QObject::connect(&poll, &QTimer::timeout, &loop, [&]() {
        if (deadline.elapsed() >= timeoutMs || pred()) {
            loop.quit();
        }
    });
    poll.start(5);
    loop.exec();
    if (deadline.elapsed() >= timeoutMs) {
        return false;
    }
    return pred() && deadline.elapsed() < timeoutMs;
}

static bool waitForChildReady(const QString &readyFile)
{
#ifdef Q_OS_WIN
    Q_UNUSED(readyFile);
    return true;
#else
    return pumpUntilDone(5000, [&]() { return QFile::exists(readyFile); });
#endif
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

TEST(TranscodeRunner, MissingBinaryBatchDoesNotRecurseSynchronously)
{
    TranscodeJobRunner runner;
    int depth = 0;
    int maxDepth = 0;
    int completedCount = 0;
    bool finishedFired = false;
    QStringList errorsOut;

    QObject::connect(&runner, &TranscodeJobRunner::taskStarted, &runner, [&](int, int, const QString &) {
        ++depth;
        if (depth > maxDepth) {
            maxDepth = depth;
        }
    });
    QObject::connect(&runner, &TranscodeJobRunner::taskCompleted, &runner, [&](int, bool, const QString &, const QString &) {
        ++completedCount;
        --depth;
    });
    QObject::connect(&runner, &TranscodeJobRunner::finished, &runner, [&](const QStringList &, const QStringList &e, bool c) {
        ASSERT_FALSE(c);
        errorsOut = e;
        finishedFired = true;
    });

    QList<TranscodeTask> tasks;
    for (int i = 0; i < 40; ++i) {
        tasks.append({QStringLiteral("mlvapp_nonexistent_raw2mlv_binary_12345"), {}, QStringLiteral("clip_%1.mlv").arg(i)});
    }
    ASSERT_TRUE(runner.start(tasks));
    // First start() must have returned with at most 1 nested taskStarted and at most 1 completion before queued advancement runs.
    ASSERT_EQ(maxDepth, 1);
    ASSERT_TRUE(completedCount <= 1);
    ASSERT_TRUE(pumpUntilDone(10000, [&]() { return finishedFired; }));
    ASSERT_EQ(maxDepth, 1);
    ASSERT_EQ(completedCount, 40);
    ASSERT_EQ(errorsOut.size(), 40);
}

TEST(TranscodeRunner, CancelInDirectTaskStartedPreventsChildLaunch)
{
    // 1. Direct taskStarted -> cancel()
    {
        TranscodeJobRunner runner;
        int finishedCount = 0;
        bool cancelledOut = false;
        const QString marker = QDir::temp().filePath(QStringLiteral("mlv_transcode_r3_cancel_%1.tmp").arg(QCoreApplication::applicationPid()));
        QFile::remove(marker);

        QObject::connect(&runner, &TranscodeJobRunner::taskStarted, &runner, [&]() {
            runner.cancel();
        }, Qt::DirectConnection);
        QObject::connect(&runner, &TranscodeJobRunner::finished, &runner, [&](const QStringList &, const QStringList &, bool c) {
            ++finishedCount;
            cancelledOut = c;
        });

#ifdef Q_OS_WIN
        const QStringList mkArgs = {QStringLiteral("/c"), QStringLiteral("echo x>\"%1\"").arg(QDir::toNativeSeparators(marker))};
#else
        const QStringList mkArgs = {QStringLiteral("-c"), QStringLiteral("touch \"$1\""), QStringLiteral("--"), marker};
#endif
        ASSERT_TRUE(runner.start({{shellExe(), mkArgs, QStringLiteral("never_run.mlv")}}));
        ASSERT_TRUE(pumpUntilDone(3000, [&]() { return finishedCount > 0; }));
        QThread::msleep(100);
        ASSERT_EQ(finishedCount, 1);
        ASSERT_TRUE(cancelledOut);
        ASSERT_FALSE(runner.isRunning());
        ASSERT_FALSE(QFile::exists(marker));
    }

    // 2. Direct taskStarted -> cancelAndWait(2000)
    {
        TranscodeJobRunner runner;
        int finishedCount = 0;
        const QString marker = QDir::temp().filePath(QStringLiteral("mlv_transcode_r3_caw_%1.tmp").arg(QCoreApplication::applicationPid()));
        QFile::remove(marker);

        QObject::connect(&runner, &TranscodeJobRunner::taskStarted, &runner, [&]() {
            runner.cancelAndWait(2000);
        }, Qt::DirectConnection);
        QObject::connect(&runner, &TranscodeJobRunner::finished, &runner, [&](const QStringList &, const QStringList &, bool) {
            ++finishedCount;
        });

#ifdef Q_OS_WIN
        const QStringList mkArgs = {QStringLiteral("/c"), QStringLiteral("echo x>\"%1\"").arg(QDir::toNativeSeparators(marker))};
#else
        const QStringList mkArgs = {QStringLiteral("-c"), QStringLiteral("touch \"$1\""), QStringLiteral("--"), marker};
#endif
        ASSERT_TRUE(runner.start({{shellExe(), mkArgs, QStringLiteral("never_run2.mlv")}}));
        QThread::msleep(100);
        ASSERT_EQ(finishedCount, 0);
        ASSERT_FALSE(runner.isRunning());
        ASSERT_FALSE(QFile::exists(marker));
    }
}

TEST(TranscodeRunner, KillTimerUsesPreciseTimerTypeAndRepeatedCancelKeepsDeadline)
{
    TranscodeJobRunner runner;
    ASSERT_EQ(static_cast<int>(runner.killTimerType()), static_cast<int>(Qt::PreciseTimer));

    bool finishedFired = false;
    bool cancelledOut = false;
    QObject::connect(&runner, &TranscodeJobRunner::finished, &runner, [&](const QStringList &, const QStringList &, bool c) {
        finishedFired = true;
        cancelledOut = c;
    });

    const QString readyFile = QDir::temp().filePath(QStringLiteral("mlv_tc_ready_sweep_%1").arg(QCoreApplication::applicationPid()));
    QFile::remove(readyFile);
    const QStringList longArgs = termIgnoringArgs(6, readyFile);
    ASSERT_TRUE(runner.start({{shellExe(), longArgs, QStringLiteral("long_cancel.mlv")}}));
    ASSERT_TRUE(waitForChildReady(readyFile));
    QFile::remove(readyFile);
    QElapsedTimer timer;
    timer.start();
    runner.cancel();
    ASSERT_TRUE(runner.isKillTimerActive());
    // Sweep repeated cancel() calls across the 1500 ms deadline (0, 1, 200, 600, 1000, 1200 ms)
    // and assert every single row executes while the kill timer stays active without extending.
    int repeatChecks = 0;
    {
        const int beforeRem = runner.killTimerRemainingMs();
        runner.cancel();
        ASSERT_TRUE(runner.isKillTimerActive());
        const int afterRem = runner.killTimerRemainingMs();
        ASSERT_TRUE(afterRem <= beforeRem);
        ++repeatChecks;
    }
    const int repeatOffsets[] = {1, 200, 600, 1000, 1200};
    for (int offset : repeatOffsets) {
        const qint64 waitUntilOffset = offset - timer.elapsed();
        if (waitUntilOffset >= 1) {
            pumpUntilDone(static_cast<int>(waitUntilOffset), [&]() { return finishedFired; });
        }
        ASSERT_FALSE(finishedFired);
        ASSERT_TRUE(runner.isKillTimerActive());
        const int beforeRem = runner.killTimerRemainingMs();
        runner.cancel();
        ASSERT_TRUE(runner.isKillTimerActive());
        const int afterRem = runner.killTimerRemainingMs();
        ASSERT_TRUE(afterRem <= beforeRem);
        if (beforeRem < 1000) {
            ASSERT_TRUE(afterRem < 1200);
        }
        ++repeatChecks;
    }
    ASSERT_EQ(repeatChecks, 6);
    ASSERT_TRUE(pumpUntilDone(10000, [&]() { return finishedFired; }));
    const qint64 elapsed = timer.elapsed();
    ASSERT_TRUE(cancelledOut);
    // Windows cmd.exe ignores WM_CLOSE and Unix traps SIGTERM so force-kill timing exercises 1500 ms.
    // Avoid a brittle 2000 ms ceiling since Qt may deliver a non-extended 1500 ms timer late under load.
    ASSERT_TRUE(elapsed >= 1450);
    ASSERT_TRUE(elapsed <= 5000);
}

TEST(TranscodeRunner, StaleCallbacksDoNotReleaseReplacementBatch)
{
    // 1. Direct taskStarted(A) -> cancelAndWait(2000) -> start([B1, B2])
    {
        TranscodeJobRunner runner;
        bool swapped = false;
        int finishedCount = 0;
        QStringList succeededOut;
        QStringList errorsOut;
        bool cancelledOut = true;

        QObject::connect(&runner, &TranscodeJobRunner::taskStarted, &runner, [&](int, int, const QString &out) {
            if (!swapped && out == QStringLiteral("a.mlv")) {
                swapped = true;
                runner.cancelAndWait(2000);
                ASSERT_TRUE(runner.start({
                    {shellExe(), exitArgs(0), QStringLiteral("b1.mlv")},
                    {shellExe(), exitArgs(0), QStringLiteral("b2.mlv")},
                }));
            }
        }, Qt::DirectConnection);
        QObject::connect(&runner, &TranscodeJobRunner::finished, &runner, [&](const QStringList &s, const QStringList &e, bool c) {
            ++finishedCount;
            succeededOut = s;
            errorsOut = e;
            cancelledOut = c;
        });

        ASSERT_TRUE(runner.start({{shellExe(), exitArgs(0), QStringLiteral("a.mlv")}}));
        ASSERT_TRUE(pumpUntilDone(10000, [&]() { return finishedCount > 0; }));
        ASSERT_EQ(finishedCount, 1);
        ASSERT_FALSE(cancelledOut);
        ASSERT_TRUE(errorsOut.isEmpty());
        ASSERT_EQ(succeededOut.size(), 2);
        ASSERT_TRUE(succeededOut[0] == QStringLiteral("b1.mlv"));
        ASSERT_TRUE(succeededOut[1] == QStringLiteral("b2.mlv"));
    }

    // 2. Direct taskCompleted(A exit 0) -> cancelAndWait(2000) -> start([B1])
    {
        TranscodeJobRunner runner;
        bool swapped = false;
        int finishedCount = 0;
        QStringList succeededOut;
        bool cancelledOut = true;

        QObject::connect(&runner, &TranscodeJobRunner::taskCompleted, &runner, [&](int, bool, const QString &out, const QString &) {
            if (!swapped && out == QStringLiteral("a_ok.mlv")) {
                swapped = true;
                runner.cancelAndWait(2000);
                ASSERT_TRUE(runner.start({{shellExe(), exitArgs(0), QStringLiteral("b_single.mlv")}}));
            }
        }, Qt::DirectConnection);
        QObject::connect(&runner, &TranscodeJobRunner::finished, &runner, [&](const QStringList &s, const QStringList &, bool c) {
            ++finishedCount;
            succeededOut = s;
            cancelledOut = c;
        });

        ASSERT_TRUE(runner.start({{shellExe(), exitArgs(0), QStringLiteral("a_ok.mlv")}}));
        ASSERT_TRUE(pumpUntilDone(10000, [&]() { return finishedCount > 0; }));
        ASSERT_EQ(finishedCount, 1);
        ASSERT_FALSE(cancelledOut);
        ASSERT_EQ(succeededOut.size(), 1);
        ASSERT_TRUE(succeededOut[0] == QStringLiteral("b_single.mlv"));
    }

    // 3. Direct taskCompleted(A FailedToStart) -> cancelAndWait(2000) -> start([B1])
    {
        TranscodeJobRunner runner;
        bool swapped = false;
        int finishedCount = 0;
        QStringList succeededOut;
        bool cancelledOut = true;

        QObject::connect(&runner, &TranscodeJobRunner::taskCompleted, &runner, [&](int, bool, const QString &out, const QString &) {
            if (!swapped && out == QStringLiteral("a_fail.mlv")) {
                swapped = true;
                runner.cancelAndWait(2000);
                ASSERT_TRUE(runner.start({{shellExe(), exitArgs(0), QStringLiteral("b_after_fail.mlv")}}));
            }
        }, Qt::DirectConnection);
        QObject::connect(&runner, &TranscodeJobRunner::finished, &runner, [&](const QStringList &s, const QStringList &, bool c) {
            ++finishedCount;
            succeededOut = s;
            cancelledOut = c;
        });

        ASSERT_TRUE(runner.start({{QStringLiteral("mlvapp_nonexistent_raw2mlv_binary_12345"), {}, QStringLiteral("a_fail.mlv")}}));
        ASSERT_TRUE(pumpUntilDone(10000, [&]() { return finishedCount > 0; }));
        ASSERT_EQ(finishedCount, 1);
        ASSERT_FALSE(cancelledOut);
        ASSERT_EQ(succeededOut.size(), 1);
        ASSERT_TRUE(succeededOut[0] == QStringLiteral("b_after_fail.mlv"));
    }
}

TEST(TranscodeRunner, SecondFinishedListenerReceivesOriginalPayloadWhenFirstRestartsBatch)
{
    // 1. A exits 0; listener 1 starts [B]; listener 2 must still see A's output.
    {
        TranscodeJobRunner runner;
        bool restarted = false;
        int listener2Calls = 0;
        QStringList firstSeenOk;
        QStringList firstSeenErr;
        bool firstSeenCancelled = true;

        QObject::connect(&runner, &TranscodeJobRunner::finished, &runner, [&](const QStringList &, const QStringList &, bool) {
            if (!restarted) {
                restarted = true;
                ASSERT_TRUE(runner.start({{shellExe(), exitArgs(0), QStringLiteral("b.mlv")}}));
            }
        }, Qt::DirectConnection);
        QObject::connect(&runner, &TranscodeJobRunner::finished, &runner, [&](const QStringList &s, const QStringList &e, bool c) {
            if (listener2Calls == 0) {
                firstSeenOk = s;
                firstSeenErr = e;
                firstSeenCancelled = c;
            }
            ++listener2Calls;
        }, Qt::DirectConnection);

        ASSERT_TRUE(runner.start({{shellExe(), exitArgs(0), QStringLiteral("a.mlv")}}));
        ASSERT_TRUE(pumpUntilDone(10000, [&]() { return listener2Calls == 2; }));
        ASSERT_EQ(firstSeenOk.size(), 1);
        ASSERT_TRUE(firstSeenOk[0] == QStringLiteral("a.mlv"));
        ASSERT_TRUE(firstSeenErr.isEmpty());
        ASSERT_FALSE(firstSeenCancelled);
    }

    // 2. A fails to start; listener 1 starts [B]; listener 2 must still see A's error.
    {
        TranscodeJobRunner runner;
        bool restarted = false;
        int listener2Calls = 0;
        QStringList firstSeenOk;
        QStringList firstSeenErr;
        bool firstSeenCancelled = true;

        QObject::connect(&runner, &TranscodeJobRunner::finished, &runner, [&](const QStringList &, const QStringList &, bool) {
            if (!restarted) {
                restarted = true;
                ASSERT_TRUE(runner.start({{shellExe(), exitArgs(0), QStringLiteral("b_after_err.mlv")}}));
            }
        }, Qt::DirectConnection);
        QObject::connect(&runner, &TranscodeJobRunner::finished, &runner, [&](const QStringList &s, const QStringList &e, bool c) {
            if (listener2Calls == 0) {
                firstSeenOk = s;
                firstSeenErr = e;
                firstSeenCancelled = c;
            }
            ++listener2Calls;
        }, Qt::DirectConnection);

        ASSERT_TRUE(runner.start({{QStringLiteral("mlvapp_nonexistent_raw2mlv_binary_12345"), {}, QStringLiteral("a_missing.mlv")}}));
        ASSERT_TRUE(pumpUntilDone(10000, [&]() { return listener2Calls == 2; }));
        ASSERT_TRUE(firstSeenOk.isEmpty());
        ASSERT_EQ(firstSeenErr.size(), 1);
        ASSERT_FALSE(firstSeenCancelled);
    }

    // 3. A succeeds then cancel() fires in taskCompleted before B; listener 1 starts [C];
    // listener 2 must still see a.mlv with cancelled=true.
    {
        TranscodeJobRunner runner;
        bool cancelledOnce = false;
        bool restarted = false;
        int listener2Calls = 0;
        QStringList firstSeenOk;
        QStringList firstSeenErr;
        bool firstSeenCancelled = false;

        QObject::connect(&runner, &TranscodeJobRunner::taskCompleted, &runner, [&](int, bool, const QString &out, const QString &) {
            if (!cancelledOnce && out == QStringLiteral("a_done.mlv")) {
                cancelledOnce = true;
                runner.cancel();
            }
        }, Qt::DirectConnection);
        QObject::connect(&runner, &TranscodeJobRunner::finished, &runner, [&](const QStringList &, const QStringList &, bool) {
            if (!restarted) {
                restarted = true;
                ASSERT_TRUE(runner.start({{shellExe(), exitArgs(0), QStringLiteral("c.mlv")}}));
            }
        }, Qt::DirectConnection);
        QObject::connect(&runner, &TranscodeJobRunner::finished, &runner, [&](const QStringList &s, const QStringList &e, bool c) {
            if (listener2Calls == 0) {
                firstSeenOk = s;
                firstSeenErr = e;
                firstSeenCancelled = c;
            }
            ++listener2Calls;
        }, Qt::DirectConnection);

        ASSERT_TRUE(runner.start({
            {shellExe(), exitArgs(0), QStringLiteral("a_done.mlv")},
            {shellExe(), exitArgs(0), QStringLiteral("b_skipped.mlv")},
        }));
        ASSERT_TRUE(pumpUntilDone(10000, [&]() { return listener2Calls == 2; }));
        ASSERT_EQ(firstSeenOk.size(), 1);
        ASSERT_TRUE(firstSeenOk[0] == QStringLiteral("a_done.mlv"));
        ASSERT_TRUE(firstSeenErr.isEmpty());
        ASSERT_TRUE(firstSeenCancelled);
    }
}

TEST(TranscodeRunner, SecondTaskStartedListenerReceivesValidPathWhenFirstRestartsBatch)
{
    TranscodeJobRunner runner;
    bool restarted = false;
    QStringList seenByListener2;
    int finishedCount = 0;
    QStringList finalOk;

    QObject::connect(&runner, &TranscodeJobRunner::taskStarted, &runner, [&](int, int, const QString &path) {
        if (!restarted && path == QStringLiteral("a2.mlv")) {
            restarted = true;
            runner.cancelAndWait(2000);
            ASSERT_TRUE(runner.start({{shellExe(), exitArgs(0), QStringLiteral("b_after_start.mlv")}}));
        }
    }, Qt::DirectConnection);
    QObject::connect(&runner, &TranscodeJobRunner::taskStarted, &runner, [&](int, int, const QString &path) {
        if (restarted) {
            seenByListener2.append(path);
        }
    }, Qt::DirectConnection);
    QObject::connect(&runner, &TranscodeJobRunner::finished, &runner, [&](const QStringList &s, const QStringList &, bool) {
        ++finishedCount;
        finalOk = s;
    });

    ASSERT_TRUE(runner.start({
        {shellExe(), exitArgs(0), QStringLiteral("a1.mlv")},
        {shellExe(), exitArgs(0), QStringLiteral("a2.mlv")},
    }));
    ASSERT_TRUE(pumpUntilDone(10000, [&]() { return finishedCount > 0; }));
    ASSERT_TRUE(restarted);
    // Nested start([B]) delivers b_after_start.mlv first, then outer listener 2 still receives valid a2.mlv.
    ASSERT_EQ(seenByListener2.size(), 2);
    ASSERT_TRUE(seenByListener2[0] == QStringLiteral("b_after_start.mlv"));
    ASSERT_TRUE(seenByListener2[1] == QStringLiteral("a2.mlv"));
    ASSERT_EQ(finalOk.size(), 1);
    ASSERT_TRUE(finalOk[0] == QStringLiteral("b_after_start.mlv"));
}

TEST(TranscodeRunner, CancelAndWaitNegativeTimeoutStillKillsUnresponsiveChild)
{
    TranscodeJobRunner runner;
    const QString readyFile = QDir::temp().filePath(QStringLiteral("mlv_tc_ready_neg_%1").arg(QCoreApplication::applicationPid()));
    QFile::remove(readyFile);
    const QStringList longArgs = termIgnoringArgs(10, readyFile);
    ASSERT_TRUE(runner.start({{shellExe(), longArgs, QStringLiteral("unresp.mlv")}}));
    ASSERT_TRUE(waitForChildReady(readyFile));
    QFile::remove(readyFile);
    QElapsedTimer timer;
    timer.start();
    // With qMax(0, -3)==0, cancelAndWait arms the 1500 ms async kill timer without hanging on -1 or waitForFinished(0).
    runner.cancelAndWait(-3);
    ASSERT_TRUE(pumpUntilDone(5000, [&]() { return !runner.isRunning(); }));
    ASSERT_TRUE(timer.elapsed() <= 5000);
}

TEST(TranscodeRunner, SynchronousFinishedRestartKeepsReplacementBatchRunning)
{
    TranscodeJobRunner runner;
    bool restarted = false;
    int finishedCount = 0;
    QStringList succeededOut;
    QStringList errorsOut;
    bool cancelledOut = true;

    const QString readyFile = QDir::temp().filePath(QStringLiteral("mlv_tc_ready_sync_%1").arg(QCoreApplication::applicationPid()));
    QFile::remove(readyFile);
    const QStringList longArgs = termIgnoringArgs(10, readyFile);

    QObject::connect(&runner, &TranscodeJobRunner::finished, &runner, [&](const QStringList &s, const QStringList &e, bool c) {
        if (!restarted) {
            restarted = true;
            ASSERT_TRUE(runner.start({
                {QStringLiteral("mlvapp_nonexistent_raw2mlv_binary_12345"), {}, QStringLiteral("b_missing.mlv")},
                {shellExe(), exitArgs(0), QStringLiteral("b_ok.mlv")},
            }));
            return;
        }
        ++finishedCount;
        succeededOut = s;
        errorsOut = e;
        cancelledOut = c;
    }, Qt::DirectConnection);

    ASSERT_TRUE(runner.start({{shellExe(), longArgs, QStringLiteral("a_long.mlv")}}));
    ASSERT_TRUE(waitForChildReady(readyFile));
    QFile::remove(readyFile);
    runner.cancelAndWait(2000);
    ASSERT_TRUE(restarted);
    ASSERT_TRUE(pumpUntilDone(10000, [&]() { return finishedCount > 0; }));
    ASSERT_EQ(finishedCount, 1);
    ASSERT_FALSE(cancelledOut);
    ASSERT_EQ(succeededOut.size(), 1);
    ASSERT_TRUE(succeededOut[0] == QStringLiteral("b_ok.mlv"));
    ASSERT_EQ(errorsOut.size(), 1);
}

TEST(TranscodeRunner, DestructorDoesNotRewaitOrEmitAfterExhaustedCancelBudget)
{
    int finishedAfterDisconnect = 0;
    QObject receiver;
    const QString readyFile = QDir::temp().filePath(QStringLiteral("mlv_tc_ready_dtor_%1").arg(QCoreApplication::applicationPid()));
    QFile::remove(readyFile);
    {
        TranscodeJobRunner runner;
        QObject::connect(&runner, &TranscodeJobRunner::finished, &receiver, [&](const QStringList &, const QStringList &, bool) {
            ++finishedAfterDisconnect;
        });
        ASSERT_TRUE(runner.start({{shellExe(), termIgnoringArgs(10, readyFile), QStringLiteral("stuck.mlv")}}));
        ASSERT_TRUE(waitForChildReady(readyFile));
        QFile::remove(readyFile);
        QElapsedTimer dtorTimer;
        runner.cancelAndWait(0);
        // Simulate TranscodeDialog::~TranscodeDialog disconnecting before deleting ui / destroying member runner.
        QObject::disconnect(&runner, nullptr, &receiver, nullptr);
        dtorTimer.start();
        // ~TranscodeJobRunner must not re-run a blocking wait or emit back to receiver.
    }
    QCoreApplication::processEvents();
    ASSERT_EQ(finishedAfterDisconnect, 0);
}

TEST(TranscodeRunner, ZeroWaitCancelRetainsExitedZeroChild)
{
    TranscodeJobRunner runner;
    int started = 0;
    QObject::connect(&runner, &TranscodeJobRunner::taskStarted, &runner, [&](int, int, const QString &) {
        ++started;
    });
    const QString out = QStringLiteral("/tmp/EXITED_ZERO_UNDELIVERED.MLV");
    ASSERT_TRUE(runner.start({{shellExe(), exitArgs(0), out}}));
    ASSERT_TRUE(pumpUntilDone(5000, [&]() { return started >= 1; }));
    // Give the child time to exit 0 without pumping Qt's event loop so finished is undelivered.
    QThread::msleep(500);
    runner.cancelAndWait(0);
    ASSERT_EQ(runner.succeededOutputs().size(), 1);
    ASSERT_TRUE(runner.succeededOutputs().at(0) == out);
    ASSERT_TRUE(pumpUntilDone(5000, [&]() { return !runner.isRunning(); }));
}

TEST(TranscodeRunner, ExactPathRuleKeepsFirstSuccessAndSeparatesCaseVariants)
{
    // Plain split rule: a task counts as an output when its process ends with exit 0
    // before cancel, recorded by the exact path string it was given (no alias/case folding,
    // no retroactive removal on a later failure).
    {
        TranscodeJobRunner runner;
        bool done = false;
        QStringList ok;
        QObject::connect(&runner, &TranscodeJobRunner::finished, &runner, [&](const QStringList &s, const QStringList &, bool) {
            done = true;
            ok = s;
        });
        const QString p = QStringLiteral("DUP.MLV");
        ASSERT_TRUE(runner.start({
            {shellExe(), exitArgs(0), p},
            {shellExe(), exitArgs(7), p},
        }));
        ASSERT_TRUE(pumpUntilDone(10000, [&]() { return done; }));
        ASSERT_EQ(ok.size(), 1);
        ASSERT_TRUE(ok.at(0) == p);
    }
    {
        TranscodeJobRunner runner;
        bool done = false;
        QStringList ok;
        QObject::connect(&runner, &TranscodeJobRunner::finished, &runner, [&](const QStringList &s, const QStringList &, bool) {
            done = true;
            ok = s;
        });
        const QString upper = QStringLiteral("CASE.MLV");
        const QString lower = QStringLiteral("case.MLV");
        ASSERT_TRUE(runner.start({
            {shellExe(), exitArgs(0), upper},
            {shellExe(), exitArgs(0), upper},
            {shellExe(), exitArgs(0), lower},
        }));
        ASSERT_TRUE(pumpUntilDone(10000, [&]() { return done; }));
        ASSERT_EQ(ok.size(), 2);
        ASSERT_TRUE(ok.at(0) == upper);
        ASSERT_TRUE(ok.at(1) == lower);
    }
}

namespace {

static bool makeWaitThenExitZeroTask(const QTemporaryDir &dir,
                                     const QString &name,
                                     const QString &readyFile,
                                     const QString &goFile,
                                     const QString &outputPath,
                                     TranscodeTask *outTask)
{
#ifdef Q_OS_WIN
    const QString scriptPath = QDir::toNativeSeparators(dir.filePath(name + QStringLiteral(".cmd")));
    QFile f(scriptPath);
    if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate | QIODevice::Text)) {
        return false;
    }
    const QByteArray body =
        "@echo off\r\n"
        "echo ready>\"%~1\"\r\n"
        ":wait\r\n"
        "if exist \"%~2\" exit /b 0\r\n"
        "ping -n 1 127.0.0.1 >nul\r\n"
        "goto wait\r\n";
    if (f.write(body) != body.size()) {
        return false;
    }
    f.close();
    outTask->command = shellExe();
    outTask->args = {QStringLiteral("/c"), scriptPath, QDir::toNativeSeparators(readyFile), QDir::toNativeSeparators(goFile)};
    outTask->outputPath = outputPath;
    return true;
#else
    Q_UNUSED(dir);
    Q_UNUSED(name);
    outTask->command = shellExe();
    outTask->args = {QStringLiteral("-c"),
                     QStringLiteral("trap '' TERM; printf ready > \"$1\"; while [ ! -f \"$2\" ]; do sleep 0.02; done; exit 0"),
                     QStringLiteral("sh"),
                     readyFile,
                     goFile};
    outTask->outputPath = outputPath;
    return true;
#endif
}

} // namespace

TEST(TranscodeRunner, ChildExitingZeroAfterCancelIsNotImported)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString readyFile = dir.filePath(QStringLiteral("cancel_after.ready"));
    const QString goFile = dir.filePath(QStringLiteral("cancel_after.go"));
    QFile::remove(readyFile);
    QFile::remove(goFile);
    TranscodeTask task;
    ASSERT_TRUE(makeWaitThenExitZeroTask(dir, QStringLiteral("wait_exit0"), readyFile, goFile, QStringLiteral("late_ok.mlv"), &task));

    TranscodeJobRunner runner;
    bool finishedFired = false;
    bool cancelledOut = false;
    bool taskOk = true;
    QStringList succeededOut;
    QObject::connect(&runner, &TranscodeJobRunner::taskCompleted, &runner, [&](int, bool ok, const QString &, const QString &) {
        taskOk = ok;
    });
    QObject::connect(&runner, &TranscodeJobRunner::finished, &runner, [&](const QStringList &s, const QStringList &, bool c) {
        finishedFired = true;
        succeededOut = s;
        cancelledOut = c;
    });

    ASSERT_TRUE(runner.start({task}));
    ASSERT_TRUE(pumpUntilDone(5000, [&]() { return QFile::exists(readyFile); }));
    runner.cancel();
    QFile go(goFile);
    ASSERT_TRUE(go.open(QIODevice::WriteOnly));
    go.write("go");
    go.close();
    ASSERT_TRUE(pumpUntilDone(5000, [&]() { return finishedFired; }));
    ASSERT_TRUE(cancelledOut);
    ASSERT_FALSE(taskOk);
    ASSERT_TRUE(succeededOut.isEmpty());
    ASSERT_TRUE(runner.succeededOutputs().isEmpty());
}

TEST(TranscodeRunner, CancelMidSamePathRewriteRemovesExactEarlierSuccess)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString readyFile = dir.filePath(QStringLiteral("rewrite_cancel.ready"));
    const QString goFile = dir.filePath(QStringLiteral("rewrite_cancel.go"));
    QFile::remove(readyFile);
    QFile::remove(goFile);
    const QString out = QStringLiteral("out.mlv");
    TranscodeTask task2;
    ASSERT_TRUE(makeWaitThenExitZeroTask(dir, QStringLiteral("rewrite_wait"), readyFile, goFile, out, &task2));

    TranscodeJobRunner runner;
    bool finishedFired = false;
    QStringList succeededOut;
    QObject::connect(&runner, &TranscodeJobRunner::finished, &runner, [&](const QStringList &s, const QStringList &, bool) {
        finishedFired = true;
        succeededOut = s;
    });

    ASSERT_TRUE(runner.start({
        {shellExe(), exitArgs(0), out},
        task2,
    }));
    ASSERT_TRUE(pumpUntilDone(5000, [&]() { return QFile::exists(readyFile); }));
    runner.cancelAndWait(0);
    ASSERT_TRUE(runner.succeededOutputs().isEmpty());
    QFile go(goFile);
    ASSERT_TRUE(go.open(QIODevice::WriteOnly));
    go.write("go");
    go.close();
    ASSERT_TRUE(pumpUntilDone(5000, [&]() { return finishedFired && !runner.isRunning(); }));
    ASSERT_TRUE(succeededOut.isEmpty());
    ASSERT_TRUE(runner.succeededOutputs().isEmpty());
}

TEST(TranscodeRunner, CancelRetainsExitedZeroChild)
{
    TranscodeJobRunner runner;
    int started = 0;
    bool finishedFired = false;
    bool cancelledOut = false;
    QStringList succeededOut;
    QObject::connect(&runner, &TranscodeJobRunner::taskStarted, &runner, [&](int, int, const QString &) {
        ++started;
    });
    QObject::connect(&runner, &TranscodeJobRunner::finished, &runner, [&](const QStringList &s, const QStringList &, bool c) {
        finishedFired = true;
        succeededOut = s;
        cancelledOut = c;
    });
    const QString out = QStringLiteral("DONE_CANCEL.MLV");
    ASSERT_TRUE(runner.start({{shellExe(), exitArgs(0), out}}));
    ASSERT_TRUE(pumpUntilDone(5000, [&]() { return started >= 1; }));
    // Give the child time to exit 0 without pumping Qt's event loop so finished is undelivered.
    QThread::msleep(500);
    runner.cancel();
    ASSERT_TRUE(pumpUntilDone(5000, [&]() { return finishedFired && !runner.isRunning(); }));
    ASSERT_TRUE(cancelledOut);
    ASSERT_EQ(succeededOut.size(), 1);
    ASSERT_TRUE(succeededOut.at(0) == out);
    ASSERT_EQ(runner.succeededOutputs().size(), 1);
    ASSERT_TRUE(runner.succeededOutputs().at(0) == out);
}

TEST(TranscodeRunner, CancelAndWaitPositiveTimeoutRetainsExitedZeroChild)
{
    TranscodeJobRunner runner;
    int started = 0;
    bool finishedFired = false;
    bool cancelledOut = false;
    QStringList succeededOut;
    QObject::connect(&runner, &TranscodeJobRunner::taskStarted, &runner, [&](int, int, const QString &) {
        ++started;
    });
    QObject::connect(&runner, &TranscodeJobRunner::finished, &runner, [&](const QStringList &s, const QStringList &, bool c) {
        finishedFired = true;
        succeededOut = s;
        cancelledOut = c;
    });
    const QString out = QStringLiteral("DONE_CANCEL_WAIT.MLV");
    ASSERT_TRUE(runner.start({{shellExe(), exitArgs(0), out}}));
    ASSERT_TRUE(pumpUntilDone(5000, [&]() { return started >= 1; }));
    // Give the child time to exit 0 without pumping Qt's event loop so finished is undelivered.
    QThread::msleep(500);
    runner.cancelAndWait(2000);
    ASSERT_EQ(runner.succeededOutputs().size(), 1);
    ASSERT_TRUE(runner.succeededOutputs().at(0) == out);
    ASSERT_TRUE(pumpUntilDone(5000, [&]() { return finishedFired && !runner.isRunning(); }));
    ASSERT_TRUE(cancelledOut);
    ASSERT_EQ(succeededOut.size(), 1);
    ASSERT_TRUE(succeededOut.at(0) == out);
}

TEST(TranscodeRunner, CancelWithContinuousOutputDoesNotBlock)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const auto makeSpamTask = [&](const QString &name, const QString &readyFile, const QString &outPath, TranscodeTask *outTask) -> bool {
#ifdef Q_OS_WIN
        const QString scriptPath = QDir::toNativeSeparators(dir.filePath(name + QStringLiteral(".cmd")));
        QFile f(scriptPath);
        if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate | QIODevice::Text)) {
            return false;
        }
        const QByteArray body =
            "@echo off\r\n"
            "echo ready>\"%~1\"\r\n"
            ":loop\r\n"
            "echo SPAM_OUT\r\n"
            "echo SPAM_ERR 1>&2\r\n"
            "goto loop\r\n";
        if (f.write(body) != body.size()) {
            return false;
        }
        f.close();
        outTask->command = shellExe();
        outTask->args = {QStringLiteral("/c"), scriptPath, QDir::toNativeSeparators(readyFile)};
        outTask->outputPath = outPath;
        return true;
#else
        Q_UNUSED(name);
        outTask->command = shellExe();
        outTask->args = {QStringLiteral("-c"),
                         QStringLiteral("trap '' TERM; printf ready > \"$1\"; while :; do echo SPAM_OUT; echo SPAM_ERR >&2; done"),
                         QStringLiteral("sh"),
                         readyFile};
        outTask->outputPath = outPath;
        return true;
#endif
    };

    // Measure each cancel arm from BEFORE the cancel call through completion using one
    // shared 5000 ms deadline budget (and an independent remaining-budget watchdog for
    // the event-loop wait), covering cancelAndWait(0), cancel(), and positive-budget
    // cancelAndWait(2) (halfWait == 1).
    const auto runCancelArm = [&](const QString &name, int mode) {
        const QString readyFile = dir.filePath(name + QStringLiteral(".ready"));
        QFile::remove(readyFile);
        TranscodeTask task;
        ASSERT_TRUE(makeSpamTask(name, readyFile, name + QStringLiteral(".mlv"), &task));
        TranscodeJobRunner runner;
        bool finishedFired = false;
        bool cancelledOut = false;
        QStringList succeededOut;
        QObject::connect(&runner, &TranscodeJobRunner::finished, &runner, [&](const QStringList &s, const QStringList &, bool c) {
            finishedFired = true;
            succeededOut = s;
            cancelledOut = c;
        });
        ASSERT_TRUE(runner.start({task}));
        ASSERT_TRUE(pumpUntilDone(5000, [&]() { return QFile::exists(readyFile); }));

        constexpr int kBudgetMs = 5000;
        QElapsedTimer timer;
        timer.start();
        if (mode == 0) {
            runner.cancelAndWait(0);
            ASSERT_TRUE(runner.succeededOutputs().isEmpty());
        } else if (mode == 1) {
            runner.cancel();
        } else {
            runner.cancelAndWait(2);
            ASSERT_TRUE(runner.succeededOutputs().isEmpty());
        }
        const qint64 afterCancelMs = timer.elapsed();
        ASSERT_TRUE(afterCancelMs < kBudgetMs);
        const int remainingMs = qMax(0, kBudgetMs - static_cast<int>(afterCancelMs));
        ASSERT_TRUE(pumpUntilDone(remainingMs, [&]() { return finishedFired && !runner.isRunning(); }));
        ASSERT_TRUE(timer.elapsed() < kBudgetMs);
        ASSERT_TRUE(cancelledOut);
        ASSERT_TRUE(succeededOut.isEmpty());
    };

    runCancelArm(QStringLiteral("spam_cw0"), 0);
    runCancelArm(QStringLiteral("spam_c"), 1);
    runCancelArm(QStringLiteral("spam_cw2"), 2);
}

TEST(TranscodeRunner, DeleteRunnerInsidePositiveCancelWaitDoesNotCrash)
{
    // Deleting the runner inside a direct taskCompleted listener fired synchronously from
    // proc->waitForFinished(halfWait) during cancelAndWait(2000) must not crash or touch
    // freed runner/QProcess memory.
    TranscodeJobRunner *runner = new TranscodeJobRunner();
    QPointer<TranscodeJobRunner> guard(runner);
    bool deletedInCallback = false;
    bool okInCallback = true;

    QObject::connect(runner, &TranscodeJobRunner::taskCompleted, runner, [&](int, bool ok, const QString &, const QString &) {
        if (!deletedInCallback) {
            deletedInCallback = true;
            okInCallback = ok;
            delete runner;
        }
    }, Qt::DirectConnection);

    const QString readyFile = QDir::temp().filePath(QStringLiteral("mlv_tc_ready_del_%1").arg(QCoreApplication::applicationPid()));
    QFile::remove(readyFile);
    ASSERT_TRUE(runner->start({{shellExe(), termIgnoringArgs(10, readyFile), QStringLiteral("del_during_cancel.mlv")}}));
    ASSERT_TRUE(waitForChildReady(readyFile));
    QFile::remove(readyFile);

    runner->cancelAndWait(2000);
    QCoreApplication::processEvents();
    ASSERT_TRUE(deletedInCallback);
    ASSERT_FALSE(okInCallback);
    ASSERT_TRUE(guard.isNull());
}

TEST(TranscodeRunner, Exit7BeforeCancelRetainsExactEarlierSuccess)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString out = QStringLiteral("DUP_EX7.MLV");
    const auto makeDoneFlagExit7 = [&](const QString &name, const QString &doneFlag, TranscodeTask *outTask) -> bool {
#ifdef Q_OS_WIN
        const QString scriptPath = QDir::toNativeSeparators(dir.filePath(name + QStringLiteral(".cmd")));
        QFile f(scriptPath);
        if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate | QIODevice::Text)) {
            return false;
        }
        const QByteArray body = "@echo off\r\necho done>\"%~1\"\r\nexit /b 7\r\n";
        if (f.write(body) != body.size()) {
            return false;
        }
        f.close();
        outTask->command = shellExe();
        outTask->args = {QStringLiteral("/c"), scriptPath, QDir::toNativeSeparators(doneFlag)};
        outTask->outputPath = out;
        return true;
#else
        Q_UNUSED(name);
        outTask->command = shellExe();
        outTask->args = {QStringLiteral("-c"),
                         QStringLiteral("printf done > \"$1\"; exit 7"),
                         QStringLiteral("sh"),
                         doneFlag};
        outTask->outputPath = out;
        return true;
#endif
    };

    // Task 1 exits 0 for DUP_EX7.MLV; task 2 exits 7 before Qt delivers finished.
    // Closing via cancelAndWait(0) or cancel() must retain the exact earlier success.
    for (int mode = 0; mode < 2; ++mode) {
        const QString doneFlag = dir.filePath(QStringLiteral("done7_%1.flag").arg(mode));
        QFile::remove(doneFlag);
        TranscodeTask task2;
        ASSERT_TRUE(makeDoneFlagExit7(QStringLiteral("exit7_%1").arg(mode), doneFlag, &task2));
        TranscodeJobRunner runner;
        int started = 0;
        bool finishedFired = false;
        QStringList succeededOut;
        QStringList errorsOut;
        bool cancelledOut = false;
        QObject::connect(&runner, &TranscodeJobRunner::taskStarted, &runner, [&](int, int, const QString &) {
            ++started;
        });
        QObject::connect(&runner, &TranscodeJobRunner::finished, &runner, [&](const QStringList &s, const QStringList &e, bool c) {
            finishedFired = true;
            succeededOut = s;
            errorsOut = e;
            cancelledOut = c;
        });
        ASSERT_TRUE(runner.start({{shellExe(), exitArgs(0), out}, task2}));
        ASSERT_TRUE(pumpUntilDone(5000, [&]() { return started >= 2; }));
        // Wait without pumping Qt's event loop so task 2 exits 7 before finished is delivered.
        QThread::msleep(600);
        ASSERT_TRUE(QFile::exists(doneFlag));
        if (mode == 0) {
            runner.cancelAndWait(0);
            ASSERT_EQ(runner.succeededOutputs().size(), 1);
            ASSERT_TRUE(runner.succeededOutputs().at(0) == out);
        } else {
            runner.cancel();
        }
        ASSERT_TRUE(pumpUntilDone(5000, [&]() { return finishedFired && !runner.isRunning(); }));
        ASSERT_TRUE(cancelledOut);
        ASSERT_EQ(succeededOut.size(), 1);
        ASSERT_TRUE(succeededOut.at(0) == out);
        // Task 2 exited 7 before cancel: its failure error must be recorded, not "Cancelled".
        ASSERT_EQ(errorsOut.size(), 1);
        ASSERT_TRUE(errorsOut.at(0).contains(QStringLiteral("Exit code 7")));
    }
}

TEST(TranscodeRunner, MixedCancelDoesNotPostponeKillDeadline)
{
    const int offsets[] = {0, 700, 1300};
    for (int offset : offsets) {
        TranscodeJobRunner runner;
        const QString readyFile = QDir::temp().filePath(QStringLiteral("mlv_tc_ready_mixed_%1_%2").arg(QCoreApplication::applicationPid()).arg(offset));
        QFile::remove(readyFile);
        ASSERT_TRUE(runner.start({{shellExe(), termIgnoringArgs(10, readyFile), QStringLiteral("mixed.mlv")}}));
        ASSERT_TRUE(waitForChildReady(readyFile));
        QFile::remove(readyFile);

        QElapsedTimer timer;
        timer.start();
        runner.cancel();
        if (offset > 0) {
            QThread::msleep(offset);
        }
        runner.cancelAndWait(2000);
        const qint64 elapsedAfterMixed = timer.elapsed();
        ASSERT_TRUE(elapsedAfterMixed < 1900);
        ASSERT_TRUE(pumpUntilDone(5000, [&]() { return !runner.isRunning(); }));
    }
}

TEST(TranscodeRunner, PumpUntilDoneRejectsLatePredicateAfterDeadline)
{
    QElapsedTimer timer;
    timer.start();
    QTimer::singleShot(0, Qt::PreciseTimer, []() {
        QThread::msleep(50);
    });
    const bool ok = pumpUntilDone(10, [&]() {
        return timer.elapsed() >= 20;
    });
    ASSERT_FALSE(ok);
}

TEST(TranscodeRunner, DestructorPreservesArmedKillDeadline)
{
    const int offsets[] = {0, 700, 1300};
    for (int offset : offsets) {
        const QString readyFile = QDir::temp().filePath(QStringLiteral("mlv_tc_ready_dtor_cap_%1_%2").arg(QCoreApplication::applicationPid()).arg(offset));
        QFile::remove(readyFile);
        QElapsedTimer timer;
        {
            TranscodeJobRunner runner;
            ASSERT_TRUE(runner.start({{shellExe(), termIgnoringArgs(10, readyFile), QStringLiteral("dtor_cap.mlv")}}));
            ASSERT_TRUE(waitForChildReady(readyFile));
            QFile::remove(readyFile);
            timer.start();
            runner.cancel();
            if (offset > 0) {
                QThread::msleep(offset);
            }
        }
        ASSERT_TRUE(timer.elapsed() < 1900);
    }
}

TEST(TranscodeRunner, PumpUntilDoneRejectsSlowInitialPredicate)
{
    ASSERT_FALSE(pumpUntilDone(10, []() {
        QThread::msleep(50);
        return true;
    }));
}

TEST(TranscodeRunner, ExpiredKillDeadlineKillsImmediatelyInCancelAndWait)
{
    // Both cancelAndWait(0) and cancelAndWait(2000) must stop an expired armed kill timer
    // and kill immediately rather than retagging the timer for a later event-loop turn.
    const int timeouts[] = {0, 2000};
    for (int timeout : timeouts) {
        TranscodeJobRunner runner;
        const QString readyFile = QDir::temp().filePath(
            QStringLiteral("mlv_tc_ready_exp_%1_%2").arg(QCoreApplication::applicationPid()).arg(timeout));
        QFile::remove(readyFile);
        ASSERT_TRUE(runner.start({{shellExe(), termIgnoringArgs(10, readyFile), QStringLiteral("expired.mlv")}}));
        ASSERT_TRUE(waitForChildReady(readyFile));
        QFile::remove(readyFile);

        runner.cancel();
        // Advance past the 1500 ms kill deadline without pumping Qt's event loop so
        // m_killTimer is still active with remaining budget == 0.
        QThread::msleep(1600);
        ASSERT_TRUE(runner.isKillTimerActive());
        runner.cancelAndWait(timeout);
        ASSERT_FALSE(runner.isKillTimerActive());
        ASSERT_TRUE(pumpUntilDone(5000, [&]() { return !runner.isRunning(); }));
    }

    // Live-side arm: while the armed 1500 ms kill deadline has not yet expired,
    // cancelAndWait(0) must keep the active timer armed rather than killing immediately.
    {
        TranscodeJobRunner runner;
        const QString readyFile = QDir::temp().filePath(
            QStringLiteral("mlv_tc_ready_live_%1").arg(QCoreApplication::applicationPid()));
        QFile::remove(readyFile);
        ASSERT_TRUE(runner.start({{shellExe(), termIgnoringArgs(10, readyFile), QStringLiteral("live_timer.mlv")}}));
        ASSERT_TRUE(waitForChildReady(readyFile));
        QFile::remove(readyFile);

        runner.cancel();
        QThread::msleep(200);
        ASSERT_TRUE(runner.isKillTimerActive());
        runner.cancelAndWait(0);
        ASSERT_TRUE(runner.isKillTimerActive());
        ASSERT_TRUE(pumpUntilDone(5000, [&]() { return !runner.isRunning(); }));
    }
}

TEST(TranscodeRunner, DestroyActiveRunnerWithDirectDeletingListenerDoesNotCrash)
{
    // Direct deletion of an active runner must disconnect all signals and suppress
    // emissions/reentrant starts during teardown so a deleting listener cannot double-delete.
    TranscodeJobRunner *runner = new TranscodeJobRunner();
    QPointer<TranscodeJobRunner> guard(runner);
    int callbackCount = 0;
    int destroyedCount = 0;
    bool attemptedDeleteInTeardown = false;
    bool reentrantStartSucceeded = false;

    QObject::connect(runner, &QObject::destroyed, [&]() {
        ++destroyedCount;
    });
    QObject::connect(runner, &TranscodeJobRunner::taskCompleted, runner, [&](int, bool, const QString &, const QString &) {
        ++callbackCount;
        reentrantStartSucceeded = runner->start({{shellExe(), exitArgs(0), QStringLiteral("reentrant.mlv")}});
        if (!attemptedDeleteInTeardown) {
            attemptedDeleteInTeardown = true;
            delete runner;
        }
    }, Qt::DirectConnection);
    QObject::connect(runner, &TranscodeJobRunner::finished, runner, [&](const QStringList &, const QStringList &, bool) {
        ++callbackCount;
    }, Qt::DirectConnection);

    const QString readyFile = QDir::temp().filePath(QStringLiteral("mlv_tc_ready_dtor_del_%1").arg(QCoreApplication::applicationPid()));
    QFile::remove(readyFile);
    ASSERT_TRUE(runner->start({{shellExe(), termIgnoringArgs(10, readyFile), QStringLiteral("dtor_del.mlv")}}));
    ASSERT_TRUE(waitForChildReady(readyFile));
    QFile::remove(readyFile);

    delete runner;
    QCoreApplication::processEvents();
    ASSERT_TRUE(guard.isNull());
    ASSERT_EQ(destroyedCount, 1);
    ASSERT_EQ(callbackCount, 0);
    ASSERT_FALSE(attemptedDeleteInTeardown);
    ASSERT_FALSE(reentrantStartSucceeded);
}

// ASYNC-TRANSCODE-OUTPUT-IDENTITY-1: every task of a batch gets an output of its own, settled before the first task starts.
namespace {

static bool writeBytes(const QString &path, const QByteArray &bytes)
{
    QFile file(path);
    return file.open(QIODevice::WriteOnly | QIODevice::Truncate) && file.write(bytes) == bytes.size();
}

static QByteArray readBytes(const QString &path)
{
    QFile file(path);
    return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray();
}

// A child that writes the text to its output and exits with the code. The script takes all three as arguments. With "call"
// in front cmd keeps the quotes of both paths, so the folder may have a space in its name.
static TranscodeTask writeThenExitTask(const QString &scriptPath, const QString &output, const QString &text, int code)
{
#ifdef Q_OS_WIN
    return {shellExe(),
            {QStringLiteral("/c"), QStringLiteral("call"), QDir::toNativeSeparators(scriptPath),
             QDir::toNativeSeparators(output), text, QString::number(code)},
            output};
#else
    return {shellExe(), {scriptPath, output, text, QString::number(code)}, output};
#endif
}

static QByteArray writeThenExitScript()
{
#ifdef Q_OS_WIN
    return "@echo off\r\n>\"%~1\" echo %~2\r\nexit /b %~3\r\n";
#else
    return "printf '%s\\n' \"$2\" > \"$1\"\nexit \"$3\"\n";
#endif
}

static QStringList listedOutputPaths(const QString &folder, const QStringList &wantedNames)
{
    return transcodeOutputPaths(folder, listTranscodeFolder(folder), wantedNames);
}

} // namespace

TEST(TranscodeOutputNames, SameNameTwiceGivesTwoPaths)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QStringList paths = listedOutputPaths(dir.path(), {QStringLiteral("a.out"), QStringLiteral("a.out")});
    ASSERT_EQ(paths.size(), 2);
    ASSERT_TRUE(paths.at(0) != paths.at(1));
}

TEST(TranscodeOutputNames, NamesThatDifferOnlyByCaseGivePathsThatDifferAfterFolding)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QStringList paths = listedOutputPaths(dir.path(), {QStringLiteral("Clip.out"), QStringLiteral("cLIP.out")});
    ASSERT_EQ(paths.size(), 2);
    ASSERT_TRUE(paths.at(0).toCaseFolded() != paths.at(1).toCaseFolded());
}

TEST(TranscodeOutputNames, FileAlreadyInTheFolderIsNotTheOutputAndKeepsItsBytes)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString existing = dir.path() + "/" + QStringLiteral("a.out");
    const QByteArray known("known bytes of an earlier clip");
    ASSERT_TRUE(writeBytes(existing, known));

    const QStringList paths = listedOutputPaths(dir.path(), {QStringLiteral("a.out")});
    ASSERT_EQ(paths.size(), 1);
    ASSERT_TRUE(paths.at(0) != existing);
    // A task writes to the path it was given.
    ASSERT_TRUE(writeBytes(paths.at(0), QByteArray("new clip")));
    ASSERT_TRUE(readBytes(existing) == known);
}

TEST(TranscodeOutputNames, FailedSecondTaskLeavesTheFirstTasksOutputWhole)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString folder = dir.filePath(QStringLiteral("with space"));
    ASSERT_TRUE(QDir().mkpath(folder));
#ifdef Q_OS_WIN
    const QString script = folder + "/" + QStringLiteral("write_then_exit.cmd");
#else
    const QString script = folder + "/" + QStringLiteral("write_then_exit.sh");
#endif
    ASSERT_TRUE(writeBytes(script, writeThenExitScript()));

    const QStringList paths = listedOutputPaths(folder, {QStringLiteral("a.out"), QStringLiteral("a.out")});
    ASSERT_EQ(paths.size(), 2);

    TranscodeJobRunner runner;
    QEventLoop loop;
    bool finishedFired = false;
    bool guardFired = false;
    QStringList succeededOut;
    QStringList errorsOut;
    QObject::connect(&runner, &TranscodeJobRunner::finished, &loop, [&](const QStringList &s, const QStringList &e, bool) {
        finishedFired = true;
        succeededOut = s;
        errorsOut = e;
        loop.quit();
    });
    // Only a guard against a child that never ends; the finished signal ends the wait.
    QTimer guard;
    guard.setSingleShot(true);
    QObject::connect(&guard, &QTimer::timeout, &loop, [&]() {
        guardFired = true;
        loop.quit();
    });
    guard.start(60000);

    ASSERT_TRUE(runner.start({
        writeThenExitTask(script, paths.at(0), QStringLiteral("full"), 0),
        writeThenExitTask(script, paths.at(1), QStringLiteral("partial"), 7),
    }));
    if (!finishedFired) {
        loop.exec();
    }
    if (guardFired) {
        ::minitest::fail(__FILE__, __LINE__, "the runner did not finish both tasks", "the 60 s guard fired");
    }

    ASSERT_EQ(errorsOut.size(), 1);
    ASSERT_TRUE(errorsOut.at(0).contains(QStringLiteral("Exit code 7")));
    ASSERT_EQ(succeededOut.size(), 1);
    ASSERT_EQ(std::string("full"), readBytes(succeededOut.at(0)).trimmed().toStdString());
    // The second child did write before it failed.
    ASSERT_EQ(std::string("partial"), readBytes(paths.at(1)).trimmed().toStdString());
}

TEST(TranscodeOutputNames, NewNameNeverTakesTheNameOfAnotherClip)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QStringList paths = listedOutputPaths(
        dir.path(), {QStringLiteral("a.out"), QStringLiteral("a.out"), QStringLiteral("a-2.out")});
    ASSERT_EQ(paths.size(), 3);
    ASSERT_TRUE(paths.at(0) != paths.at(1));
    ASSERT_TRUE(paths.at(0) != paths.at(2));
    ASSERT_TRUE(paths.at(1) != paths.at(2));
    ASSERT_TRUE(paths.at(2) == dir.path() + "/" + QStringLiteral("a-2.out"));
}

TEST(TranscodeOutputNames, NewNameDoesNotTakeTheSideFilesOfAnotherClip)
{
    // The import reads a clip's further parts and its map file from the same stem.
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    ASSERT_TRUE(writeBytes(dir.filePath(QStringLiteral("a.out")), QByteArray("clip")));
    ASSERT_TRUE(writeBytes(dir.filePath(QStringLiteral("A-2.M00")), QByteArray()));
    ASSERT_TRUE(writeBytes(dir.filePath(QStringLiteral("a-3.MAPP")), QByteArray("map")));
    const QStringList paths = listedOutputPaths(dir.path(), {QStringLiteral("a.out")});
    ASSERT_EQ(paths.size(), 1);
    ASSERT_EQ(std::string("a-4.out"), QFileInfo(paths.at(0)).fileName().toStdString());
}

TEST(TranscodeOutputNames, FreeNameDoesNotTakeAPartOrMapFileInTheFolder)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    ASSERT_TRUE(writeBytes(dir.filePath(QStringLiteral("a.M00")), QByteArray()));
    ASSERT_TRUE(writeBytes(dir.filePath(QStringLiteral("B.MAPP")), QByteArray("map")));
    // The import does not read these, so the names stay: often the pictures themselves are in the folder.
    ASSERT_TRUE(writeBytes(dir.filePath(QStringLiteral("c.dng")), QByteArray("picture")));
    ASSERT_TRUE(writeBytes(dir.filePath(QStringLiteral("d.M0")), QByteArray("other")));
    const QStringList paths = listedOutputPaths(
        dir.path(), {QStringLiteral("a.out"), QStringLiteral("b.out"), QStringLiteral("c.out"), QStringLiteral("d.out")});
    ASSERT_EQ(paths.size(), 4);
    ASSERT_EQ(std::string("a-2.out"), QFileInfo(paths.at(0)).fileName().toStdString());
    ASSERT_EQ(std::string("b-2.out"), QFileInfo(paths.at(1)).fileName().toStdString());
    ASSERT_EQ(std::string("c.out"), QFileInfo(paths.at(2)).fileName().toStdString());
    ASSERT_EQ(std::string("d.out"), QFileInfo(paths.at(3)).fileName().toStdString());
}

TEST(TranscodeOutputNames, NameInTheFormOfAShortNameAlwaysGetsANumber)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    ASSERT_TRUE(writeBytes(dir.filePath(QStringLiteral("ABCDEFGH.out")), QByteArray("clip")));
    // Windows can give the first new file the short name ABCDEF~1.OUT.
    const QStringList paths = listedOutputPaths(dir.path(), {QStringLiteral("ABCDEFGH.out"), QStringLiteral("abcdef~1.out")});
    ASSERT_EQ(paths.size(), 2);
    ASSERT_EQ(std::string("ABCDEFGH-2.out"), QFileInfo(paths.at(0)).fileName().toStdString());
    ASSERT_EQ(std::string("abcdef~1-2.out"), QFileInfo(paths.at(1)).fileName().toStdString());
    ASSERT_TRUE(writeBytes(paths.at(0), QByteArray("first")));
    ASSERT_TRUE(writeBytes(paths.at(1), QByteArray("second")));
    ASSERT_TRUE(readBytes(paths.at(0)) == QByteArray("first"));

    // Not of that form: no digit at the end, no tilde, a stem of nine characters, an extension of four.
    const QStringList kept = {QStringLiteral("a~b.out"), QStringLiteral("x1234567.out"), QStringLiteral("ABCDEFG~1.out"),
                              QStringLiteral("AB~1.outs")};
    const QStringList keptPaths = listedOutputPaths(dir.path(), kept);
    ASSERT_EQ(keptPaths.size(), kept.size());
    for (int i = 0; i < kept.size(); ++i) {
        ASSERT_TRUE(keptPaths.at(i) == dir.path() + "/" + kept.at(i));
    }
}

namespace {

// Takes from everybody the right to list the folder, until the end of the scope. Its files can still be opened by name.
class UnlistedFolder
{
public:
    explicit UnlistedFolder(const QString &folder) : m_folder(folder)
    {
#ifdef Q_OS_WIN
        m_closed = icacls({QStringLiteral("/deny"), QStringLiteral("*S-1-1-0:(RD)")});
#else
        m_closed = QFile::setPermissions(m_folder, QFile::WriteOwner | QFile::ExeOwner);
#endif
    }
    ~UnlistedFolder()
    {
#ifdef Q_OS_WIN
        icacls({QStringLiteral("/remove:d"), QStringLiteral("*S-1-1-0")});
#else
        QFile::setPermissions(m_folder, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
#endif
    }
    bool closed() const { return m_closed; }
    // An account that may list every folder cannot run the row.
    bool listedAllTheSame() const { return !QDir(m_folder).entryList(QDir::Files).isEmpty(); }

private:
#ifdef Q_OS_WIN
    bool icacls(const QStringList &rule) const
    {
        QProcess process;
        process.setStandardOutputFile(QProcess::nullDevice());
        process.start(QStringLiteral("icacls.exe"), QStringList{QDir::toNativeSeparators(m_folder)} + rule);
        return process.waitForFinished(30000) && process.exitCode() == 0;
    }
#endif
    QString m_folder;
    bool m_closed = false;
};

} // namespace

TEST(TranscodeOutputNames, FolderThatCannotBeListedIsToldFromAnEmptyOne)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString folder = dir.filePath(QStringLiteral("drop"));
    const QStringList wanted = {QStringLiteral("a.out")};
    ASSERT_TRUE(QDir().mkpath(folder));
    ASSERT_TRUE(listTranscodeFolder(folder).listed);
    ASSERT_TRUE(listTranscodeFolder(folder).names.isEmpty());
    ASSERT_EQ(listedOutputPaths(folder, wanted).size(), 1);
    ASSERT_TRUE(listTranscodeFolder(QDir::rootPath()).listed);

    ASSERT_TRUE(writeBytes(folder + "/" + QStringLiteral("a.out"), QByteArray("clip")));
    ASSERT_TRUE(listTranscodeFolder(folder).names == wanted);
    {
        const UnlistedFolder unlisted(folder);
        ASSERT_TRUE(unlisted.closed());
        if (unlisted.listedAllTheSame()) {
            SKIP_TEST("this account lists the folder all the same");
        }
        ASSERT_FALSE(listTranscodeFolder(folder).listed);
        ASSERT_TRUE(listedOutputPaths(folder, wanted).isEmpty());
    }
    ASSERT_TRUE(listTranscodeFolder(folder).listed);
}

TEST(TranscodeOutputNames, FolderThatIsGoneBeforeTheListingGivesNoPaths)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString folder = dir.filePath(QStringLiteral("drop"));
    ASSERT_TRUE(QDir().mkpath(folder));
    ASSERT_TRUE(QDir().rmdir(folder));
    const TranscodeFolderListing listing = listTranscodeFolder(folder);
    ASSERT_FALSE(listing.listed);
    ASSERT_TRUE(transcodeOutputPaths(folder, listing, {QStringLiteral("a.out")}).isEmpty());
}

#ifdef Q_OS_WIN
TEST(TranscodeOutputNames, ShortNameOfAFileInTheFolderIsTaken)
{
    // To give a file any other short name needs an administrator, so the row uses the one that Windows gives.
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString existing = dir.filePath(QStringLiteral("Older Recording.out"));
    ASSERT_TRUE(writeBytes(existing, QByteArray("clip")));
    wchar_t buffer[MAX_PATH] = {};
    const DWORD length = GetShortPathNameW(reinterpret_cast<const wchar_t *>(QDir::toNativeSeparators(existing).utf16()),
                                           buffer, MAX_PATH);
    ASSERT_TRUE(length > 0 && length < MAX_PATH);
    const QString shortName = QFileInfo(QDir::fromNativeSeparators(QString::fromWCharArray(buffer))).fileName();
    if (shortName == QFileInfo(existing).fileName()) {
        SKIP_TEST("this volume gives no short names");
    }
    ASSERT_TRUE(listTranscodeFolder(dir.path()).names.contains(shortName));
}
#endif

TEST(TranscodeOutputNames, NewNameIsNotAFileThatTheListingDoesNotShow)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const TranscodeFolderListing listing = listTranscodeFolder(dir.path());
    ASSERT_TRUE(listing.listed);
    const QString later = dir.path() + "/" + QStringLiteral("a-2.out");
    ASSERT_TRUE(writeBytes(later, QByteArray("made after the listing")));
    const QStringList paths =
        transcodeOutputPaths(dir.path(), listing, {QStringLiteral("a.out"), QStringLiteral("a.out")});
    ASSERT_EQ(paths.size(), 2);
    ASSERT_TRUE(paths.at(1) != later);
}

TEST(TranscodeOutputNames, UniqueNamesInAnEmptyFolderAreKeptInOrder)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QStringList names = {QStringLiteral("b.out"), QStringLiteral("a.out"), QStringLiteral("a-2.out"),
                               QStringLiteral("no_extension")};
    const QStringList paths = listedOutputPaths(dir.path(), names);
    ASSERT_EQ(paths.size(), names.size());
    for (int i = 0; i < names.size(); ++i) {
        ASSERT_TRUE(paths.at(i) == dir.path() + "/" + names.at(i));
    }
}

TEST(TranscodeOutputNames, DialogSettlesTheOutputPathsBeforeItStartsTheRunner)
{
    QFile file(repo_file_path(QStringLiteral("platform/qt/TranscodeDialog.cpp")));
    ASSERT_TRUE(file.open(QIODevice::ReadOnly | QIODevice::Text));
    const QString source = QString::fromUtf8(file.readAll());
    const int begin = source.indexOf(QStringLiteral("void TranscodeDialog::on_pushButtonTranscode_clicked()"));
    ASSERT_TRUE(begin >= 0);
    const int end = source.indexOf(QStringLiteral("\n}\n"), begin);
    ASSERT_TRUE(end > begin);
    const QString body = source.mid(begin, end - begin);
    // Each step is there and comes after the one before: the folder is refused before anything changes, the paths are settled
    // before the loop, and a task gets its settled path as argument and as output.
    const QStringList steps = {
        QStringLiteral("const TranscodeFolderListing listing = listTranscodeFolder( folderName );"),
        QStringLiteral("if( !listing.listed )\n    {"),
        QStringLiteral("return;"),
        QStringLiteral("m_lastTargetPath = folderName;"),
        QStringLiteral("const QStringList outPaths = transcodeOutputPaths( folderName, listing, wantedNames );"),
        QStringLiteral("QList<TranscodeTask> tasks;"),
        QStringLiteral("const QString outPath = outPaths.at( i );"),
        QStringLiteral("args << \"-o\" << outPath;"),
        QStringLiteral("tasks.append(TranscodeTask{command, args, outPath});"),
        QStringLiteral("m_runner.start(tasks);")};
    int before = -1;
    for (const QString &step : steps) {
        const int at = body.indexOf(step, before + 1);
        if (at < 0) {
            ::minitest::fail(__FILE__, __LINE__, "the step is missing or out of order", step.toStdString());
        }
        before = at;
    }
    // Nothing leaves the function between the settled paths and the start.
    ASSERT_FALSE(body.mid(body.indexOf(QStringLiteral("const QStringList outPaths"))).contains(QStringLiteral("return")));
}
