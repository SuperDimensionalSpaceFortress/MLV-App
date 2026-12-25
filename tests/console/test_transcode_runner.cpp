#include "../common/minitest.h"
#include "../../platform/qt/TranscodeJobRunner.h"

#include <QCoreApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QFile>
#include <QFileInfo>
#include <QTemporaryDir>
#include <QThread>
#include <QTimer>
#include <QVector>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <stdexcept>

#ifdef Q_OS_LINUX
#include <cerrno>
#include <fcntl.h>
#include <unistd.h>
#elif defined(Q_OS_MACOS)
#include <cerrno>
#include <sys/sysctl.h>
#include <unistd.h>
#elif !defined(Q_OS_WIN)
#include <unistd.h>
#endif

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
            QStringLiteral("trap '' TERM; printf ready > \"$1\"; sleep \"$2\""),
            QStringLiteral("sh"),
            readyFile,
            QString::number(seconds)};
#endif
}

static bool writeHelperFile(const QString &path, const QByteArray &bytes)
{
    QFile f(path);
    if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        return false;
    }
    return f.write(bytes) == bytes.size() && f.flush();
}

static bool makeWriteTask(const QTemporaryDir &dir,
                          const QString &tag,
                          const QString &outPath,
                          const QByteArray &payload,
                          int exitCode,
                          TranscodeTask *outTask)
{
#ifdef Q_OS_WIN
    const QString scriptPath = dir.filePath(tag + QStringLiteral(".cmd"));
    const QByteArray script = "@echo off\r\n"
                              "<nul set /p=\"" + payload + "\" > \"%~1\"\r\n"
                              "exit /b " + QByteArray::number(exitCode) + "\r\n";
    if (!writeHelperFile(scriptPath, script)) {
        return false;
    }
    *outTask = TranscodeTask{shellExe(), {QStringLiteral("/c"), scriptPath, outPath}, outPath};
    return true;
#else
    const QString scriptPath = dir.filePath(tag + QStringLiteral(".sh"));
    const QByteArray script = "#!/bin/sh\n"
                              "printf '%s' \"$1\" > \"$2\"\n"
                              "exit " + QByteArray::number(exitCode) + "\n";
    if (!writeHelperFile(scriptPath, script)) {
        return false;
    }
    QFile::setPermissions(scriptPath,
                          QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner);
    *outTask = TranscodeTask{shellExe(), {scriptPath, QString::fromUtf8(payload), outPath}, outPath};
    return true;
#endif
}

static bool makeTruncateAndHangTask(const QTemporaryDir &dir,
                                    const QString &tag,
                                    const QString &outPath,
                                    const QString &readyFile,
                                    TranscodeTask *outTask)
{
#ifdef Q_OS_WIN
    const QString scriptPath = dir.filePath(tag + QStringLiteral(".cmd"));
    const QByteArray script = "@echo off\r\n"
                              "type nul > \"%~1\"\r\n"
                              "echo ready> \"%~2\"\r\n"
                              "ping -n 15 127.0.0.1 >nul\r\n";
    if (!writeHelperFile(scriptPath, script)) {
        return false;
    }
    *outTask = TranscodeTask{shellExe(), {QStringLiteral("/c"), scriptPath, outPath, readyFile}, outPath};
    return true;
#else
    const QString scriptPath = dir.filePath(tag + QStringLiteral(".sh"));
    const QByteArray script = "#!/bin/sh\n"
                              "trap '' TERM\n"
                              ": > \"$1\"\n"
                              "printf ready > \"$2\"\n"
                              "sleep 15\n";
    if (!writeHelperFile(scriptPath, script)) {
        return false;
    }
    QFile::setPermissions(scriptPath,
                          QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner);
    *outTask = TranscodeTask{shellExe(), {scriptPath, outPath, readyFile}, outPath};
    return true;
#endif
}

static bool waitForChildExitWithoutQtEvents(qint64 pid, int timeoutMs)
{
    if (pid <= 0) {
        return false;
    }
#ifdef Q_OS_WIN
    HANDLE hProc = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION,
                               FALSE,
                               static_cast<DWORD>(pid));
    if (!hProc) {
        return false;
    }
    const DWORD waitResult = WaitForSingleObject(hProc, static_cast<DWORD>(timeoutMs));
    DWORD code = STILL_ACTIVE;
    const BOOL gotCode = (waitResult == WAIT_OBJECT_0) && GetExitCodeProcess(hProc, &code);
    CloseHandle(hProc);
    return gotCode && code == 0;
#elif defined(Q_OS_LINUX)
    QElapsedTimer timer;
    timer.start();
    const QByteArray statPath = QFile::encodeName(QStringLiteral("/proc/%1/stat").arg(pid));
    while (timer.elapsed() < timeoutMs) {
        const int fd = ::open(statPath.constData(), O_RDONLY);
        if (fd < 0) {
            return (errno == ENOENT || errno == ESRCH) && timer.elapsed() < timeoutMs;
        }
        char buf[1024]{};
        const ssize_t n = ::read(fd, buf, sizeof(buf) - 1);
        const int readErr = errno;
        ::close(fd);
        if (n < 0) {
            return (readErr == ENOENT || readErr == ESRCH) && timer.elapsed() < timeoutMs;
        }
        const QByteArray line(buf, static_cast<int>(n));
        const int closeParen = line.lastIndexOf(')');
        if (closeParen >= 0 && closeParen + 2 < line.size() && line.at(closeParen + 2) == 'Z') {
            return timer.elapsed() < timeoutMs;
        }
        QThread::msleep(5);
    }
    return false;
#elif defined(Q_OS_MACOS)
    QElapsedTimer timer;
    timer.start();
    while (timer.elapsed() < timeoutMs) {
        int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PID, static_cast<int>(pid)};
        struct kinfo_proc kp{};
        size_t len = sizeof(kp);
        if (::sysctl(mib, 4, &kp, &len, nullptr, 0) != 0) {
            return (errno == ENOENT || errno == ESRCH) && timer.elapsed() < timeoutMs;
        }
        if (len == 0 || kp.kp_proc.p_stat == SZOMB) {
            return timer.elapsed() < timeoutMs;
        }
        QThread::msleep(5);
    }
    return false;
#else
    Q_UNUSED(timeoutMs);
    QThread::msleep(500);
    return true;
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

static bool waitForChildReady(const QString &readyFile)
{
#ifdef Q_OS_WIN
    Q_UNUSED(readyFile);
    return true;
#else
    return pumpUntilDone(5000, [&]() { return QFile::exists(readyFile); });
#endif
}

static bool waitForReadyFileAlways(const QString &readyFile, int timeoutMs = 10000)
{
    return pumpUntilDone(timeoutMs, [&]() { return QFile::exists(readyFile); });
}

static bool waitForChildStarted(TranscodeJobRunner &runner, int timeoutMs = 5000)
{
    QProcess *proc = runner.findChild<QProcess *>();
    if (!proc) {
        return false;
    }
    if (proc->state() != QProcess::NotRunning && proc->processId() > 0) {
        return true;
    }
    bool started = false;
    QEventLoop loop;
    QTimer timeout;
    timeout.setSingleShot(true);
    QObject::connect(&timeout, &QTimer::timeout, &loop, &QEventLoop::quit);
    const QMetaObject::Connection conn = QObject::connect(
        proc, &QProcess::started, &loop, [&]() {
            started = true;
            loop.quit();
        }, Qt::DirectConnection);
    timeout.start(timeoutMs);
    loop.exec();
    QObject::disconnect(conn);
    return started || (proc->state() != QProcess::NotRunning && proc->processId() > 0);
}

struct ChildStartLatch
{
    std::atomic<int> startedCount{0};
    QProcess *connectedProc = nullptr;
    QMetaObject::Connection procConn;
    std::function<void(int)> onStarted;

    void attach(TranscodeJobRunner &runner)
    {
        QObject::connect(&runner, &TranscodeJobRunner::taskStarted, &runner, [this, &runner]() {
            QProcess *proc = runner.findChild<QProcess *>();
            if (proc && proc != connectedProc) {
                if (procConn) {
                    QObject::disconnect(procConn);
                }
                connectedProc = proc;
                procConn = QObject::connect(proc, &QProcess::started, &runner, [this]() {
                    const int count = startedCount.fetch_add(1) + 1;
                    if (onStarted) {
                        onStarted(count);
                    }
                }, Qt::DirectConnection);
            }
        }, Qt::DirectConnection);
    }

    bool waitForCount(int target, int timeoutMs = 5000) const
    {
        return pumpUntilDone(timeoutMs, [&]() {
            return startedCount.load() >= target;
        });
    }
};

static qint64 waitForChildStartedPid(TranscodeJobRunner &runner, int timeoutMs = 5000)
{
    QProcess *proc = runner.findChild<QProcess *>();
    if (!proc) {
        return 0;
    }
    if (proc->state() != QProcess::NotRunning && proc->processId() > 0) {
        return proc->processId();
    }
    qint64 pid = 0;
    QEventLoop loop;
    QTimer timeout;
    timeout.setSingleShot(true);
    QObject::connect(&timeout, &QTimer::timeout, &loop, &QEventLoop::quit);
    const QMetaObject::Connection conn = QObject::connect(
        proc, &QProcess::started, &loop, [&]() {
            pid = proc->processId();
            loop.quit();
        }, Qt::DirectConnection);
    timeout.start(timeoutMs);
    loop.exec();
    QObject::disconnect(conn);
    return pid;
}

struct BlockingProbeGate
{
    std::mutex mutex;
    std::condition_variable cv;
    std::atomic<bool> blockNext{false};
    std::atomic<bool> released{false};
    std::atomic<int> enteredCount{0};
    std::atomic<int> activeCount{0};

    void releaseAll()
    {
        {
            std::lock_guard<std::mutex> lock(mutex);
            released.store(true);
        }
        cv.notify_all();
    }

    bool waitForAllExited(int timeoutMs = 5000)
    {
        std::unique_lock<std::mutex> lock(mutex);
        return cv.wait_for(lock, std::chrono::milliseconds(timeoutMs), [&]() {
            return activeCount.load() == 0;
        });
    }

    TranscodeJobRunner::OutputFileId run(quint64 volume, quint64 index)
    {
        if (blockNext.load()) {
            activeCount.fetch_add(1);
            enteredCount.fetch_add(1);
            {
                std::unique_lock<std::mutex> lock(mutex);
                cv.notify_all();
                cv.wait_for(lock, std::chrono::milliseconds(2000), [&]() {
                    return released.load();
                });
            }
            activeCount.fetch_sub(1);
            cv.notify_all();
        }
        return TranscodeJobRunner::OutputFileId::fromRawIds(
            true, volume, index, false, 0, 0, 0);
    }
};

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
    ASSERT_TRUE(waitForChildStarted(runner));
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
    ASSERT_TRUE(waitForChildStarted(runner));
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
    ASSERT_TRUE(waitForChildStarted(runner));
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
    ASSERT_TRUE(waitForChildStarted(runner));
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
    ASSERT_TRUE(waitForChildStarted(runner));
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
        ASSERT_TRUE(waitForChildStarted(runner));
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

TEST(TranscodeRunner, CollidingOutputPathRemovedOnLaterFailure)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString probeUpper = dir.filePath(QStringLiteral("COL_CASE_PROBE.tmp"));
    const QString probeLower = dir.filePath(QStringLiteral("col_case_probe.tmp"));
    ASSERT_TRUE(writeHelperFile(probeUpper, QByteArrayLiteral("p")));
    const bool caseSensitiveVolume = !QFileInfo::exists(probeLower);
    QFile::remove(probeUpper);

    TranscodeJobRunner runner;
    int finishedCount = 0;
    QStringList succeeded;
    QObject::connect(&runner, &TranscodeJobRunner::finished, &runner, [&](const QStringList &s, const QStringList &, bool) {
        ++finishedCount;
        succeeded = s;
    });
    const QString path1 = dir.filePath(QStringLiteral("COLLIDE.MLV"));
    const QString path2 = dir.filePath(caseSensitiveVolume ? QStringLiteral("COLLIDE.MLV") : QStringLiteral("collide.MLV"));
    ASSERT_TRUE(runner.start({
        {shellExe(), exitArgs(0), path1},
        {shellExe(), exitArgs(7), path2},
    }));
    ASSERT_TRUE(pumpUntilDone(10000, [&]() { return finishedCount > 0; }));
    ASSERT_EQ(finishedCount, 1);
    ASSERT_TRUE(succeeded.isEmpty());
}

TEST(TranscodeRunner, CollidingOutputPathRemovedOnZeroWaitCancel)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString probeUpper = dir.filePath(QStringLiteral("COL2_CASE_PROBE.tmp"));
    const QString probeLower = dir.filePath(QStringLiteral("col2_case_probe.tmp"));
    ASSERT_TRUE(writeHelperFile(probeUpper, QByteArrayLiteral("p")));
    const bool caseSensitiveVolume = !QFileInfo::exists(probeLower);
    QFile::remove(probeUpper);

    TranscodeJobRunner runner;
    int taskStartedCount = 0;
    const QString readyFile = QDir::temp().filePath(QStringLiteral("mlv_tc_ready_col_%1").arg(QCoreApplication::applicationPid()));
    QFile::remove(readyFile);
    QObject::connect(&runner, &TranscodeJobRunner::taskStarted, &runner, [&](int, int, const QString &) {
        ++taskStartedCount;
    });
    const QString path1 = dir.filePath(QStringLiteral("CANCEL_COL.MLV"));
    const QString path2 = dir.filePath(caseSensitiveVolume ? QStringLiteral("CANCEL_COL.MLV") : QStringLiteral("cancel_col.MLV"));
    ASSERT_TRUE(runner.start({
        {shellExe(), exitArgs(0), path1},
        {shellExe(), termIgnoringArgs(10, readyFile), path2},
    }));
    ASSERT_TRUE(pumpUntilDone(10000, [&]() { return taskStartedCount >= 2; }));
    ASSERT_TRUE(waitForChildStarted(runner));
    ASSERT_TRUE(waitForChildReady(readyFile));
    QFile::remove(readyFile);
    runner.cancelAndWait(0);
    ASSERT_TRUE(runner.succeededOutputs().isEmpty());
    ASSERT_TRUE(pumpUntilDone(5000, [&]() { return !runner.isRunning(); }));
}

TEST(TranscodeRunner, ZeroWaitCancelRetainsExitedZeroChild)
{
    TranscodeJobRunner runner;
    const QString out = QStringLiteral("/tmp/EXITED_ZERO_UNDELIVERED.MLV");
    ASSERT_TRUE(runner.start({{shellExe(), exitArgs(0), out}}));
    const qint64 pid = waitForChildStartedPid(runner);
    ASSERT_TRUE(pid > 0);
    // Synchronize directly with OS child exit without pumping Qt's event loop so
    // QProcess::finished remains undelivered when cancelAndWait(0) runs.
    ASSERT_TRUE(waitForChildExitWithoutQtEvents(pid, 10000));
    runner.cancelAndWait(0);
    ASSERT_EQ(runner.succeededOutputs().size(), 1);
    ASSERT_TRUE(runner.succeededOutputs().at(0) == out);
    ASSERT_TRUE(pumpUntilDone(5000, [&]() { return !runner.isRunning(); }));
}

TEST(TranscodeRunner, CancelThenZeroWaitCancelKeepsDeadline)
{
    TranscodeJobRunner runner;
    bool finishedFired = false;
    bool cancelledOut = false;
    QObject::connect(&runner, &TranscodeJobRunner::finished, &runner, [&](const QStringList &, const QStringList &, bool c) {
        finishedFired = true;
        cancelledOut = c;
    });

    const QString readyFile = QDir::temp().filePath(QStringLiteral("mlv_tc_ready_mix_%1").arg(QCoreApplication::applicationPid()));
    QFile::remove(readyFile);
    ASSERT_TRUE(runner.start({{shellExe(), termIgnoringArgs(6, readyFile), QStringLiteral("mix_cancel.mlv")}}));
    ASSERT_TRUE(waitForChildStarted(runner));
    ASSERT_TRUE(waitForChildReady(readyFile));
    QFile::remove(readyFile);

    QElapsedTimer timer;
    timer.start();
    runner.cancel();
    ASSERT_TRUE(runner.isKillTimerActive());
    pumpUntilDone(500, [&]() { return finishedFired; });
    ASSERT_FALSE(finishedFired);
    ASSERT_TRUE(runner.isKillTimerActive());
    const int beforeRem = runner.killTimerRemainingMs();
    runner.cancelAndWait(0);
    ASSERT_TRUE(runner.isKillTimerActive());
    ASSERT_TRUE(runner.killTimerRemainingMs() <= beforeRem);
    ASSERT_TRUE(pumpUntilDone(10000, [&]() { return finishedFired; }));
    const qint64 elapsed = timer.elapsed();
    ASSERT_TRUE(cancelledOut);
    ASSERT_TRUE(elapsed >= 1450);
    ASSERT_TRUE(elapsed <= 5000);
}

TEST(TranscodeRunner, FilesystemCaseTwinBehaviorMatchesVolumeSemantics)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString probeUpper = dir.filePath(QStringLiteral("CASE_PROBE_MLV.tmp"));
    const QString probeLower = dir.filePath(QStringLiteral("case_probe_mlv.tmp"));
    ASSERT_TRUE(writeHelperFile(probeUpper, QByteArrayLiteral("p")));
    const bool caseSensitiveVolume = !QFileInfo::exists(probeLower);
    QFile::remove(probeUpper);

    // 1. First succeeds creating TAKE.MLV; later case twin fails with exit 7.
    {
        const QString upper = dir.filePath(QStringLiteral("TAKE.MLV"));
        const QString lower = dir.filePath(QStringLiteral("take.MLV"));
        TranscodeTask t0, t1;
        ASSERT_TRUE(makeWriteTask(dir, QStringLiteral("ct_ok"), upper, QByteArrayLiteral("GOOD"), 0, &t0));
        ASSERT_TRUE(makeWriteTask(dir, QStringLiteral("ct_bad"), lower, QByteArrayLiteral("PART"), 7, &t1));
        TranscodeJobRunner runner;
        bool finishedFired = false;
        QStringList succeeded;
        QObject::connect(&runner, &TranscodeJobRunner::finished, &runner, [&](const QStringList &s, const QStringList &, bool) {
            finishedFired = true;
            succeeded = s;
        });
        ASSERT_TRUE(runner.start({t0, t1}));
        ASSERT_TRUE(pumpUntilDone(10000, [&]() { return finishedFired; }));
        if (caseSensitiveVolume) {
            ASSERT_EQ(succeeded.size(), 1);
            ASSERT_TRUE(succeeded.at(0) == upper);
        } else {
            ASSERT_TRUE(succeeded.isEmpty());
        }
    }

    // 2. First succeeds creating TAKE2.MLV; later case twin truncates and hangs -> cancelAndWait(0).
    {
        const QString upper = dir.filePath(QStringLiteral("TAKE2.MLV"));
        const QString lower = dir.filePath(QStringLiteral("take2.MLV"));
        const QString readyFile = dir.filePath(QStringLiteral("ct_ready.flag"));
        QFile::remove(readyFile);
        TranscodeTask t0, t1;
        ASSERT_TRUE(makeWriteTask(dir, QStringLiteral("ct2_ok"), upper, QByteArrayLiteral("GOOD"), 0, &t0));
        ASSERT_TRUE(makeTruncateAndHangTask(dir, QStringLiteral("ct2_hang"), lower, readyFile, &t1));
        TranscodeJobRunner runner;
        int started = 0;
        QObject::connect(&runner, &TranscodeJobRunner::taskStarted, &runner, [&](int, int, const QString &) {
            ++started;
        });
        ASSERT_TRUE(runner.start({t0, t1}));
        ASSERT_TRUE(pumpUntilDone(10000, [&]() { return started >= 2; }));
        ASSERT_TRUE(waitForReadyFileAlways(readyFile));
        QFile::remove(readyFile);
        runner.cancelAndWait(0);
        if (caseSensitiveVolume) {
            ASSERT_EQ(runner.succeededOutputs().size(), 1);
            ASSERT_TRUE(runner.succeededOutputs().at(0) == upper);
        } else {
            ASSERT_TRUE(runner.succeededOutputs().isEmpty());
        }
        ASSERT_TRUE(pumpUntilDone(10000, [&]() { return !runner.isRunning(); }));
    }
}

#ifdef Q_OS_WIN
TEST(TranscodeRunner, WindowsShortNameAliasRemovedOnFailureAndCancel)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString longPath = QDir::toNativeSeparators(dir.filePath(QStringLiteral("LONGCLIPNAME.MLV")));
    ASSERT_TRUE(writeHelperFile(longPath, QByteArrayLiteral("SEED")));
    std::wstring longW = longPath.toStdWString();
    wchar_t shortBuf[MAX_PATH * 2]{};
    const DWORD shortLen = GetShortPathNameW(longW.c_str(), shortBuf, static_cast<DWORD>(sizeof(shortBuf) / sizeof(shortBuf[0])));
    ASSERT_TRUE(shortLen > 0 && shortLen < (sizeof(shortBuf) / sizeof(shortBuf[0])));
    const QString shortPath = QString::fromWCharArray(shortBuf, static_cast<int>(shortLen));
    QFile::remove(longPath);

    if (shortPath.compare(longPath, Qt::CaseInsensitive) == 0) {
        // Volume has 8.3 short-name generation disabled; skip filesystem alias assertions.
        return;
    }

    // 1. Overwrite via 8.3 short name and exit 7 -> long name removed.
    {
        TranscodeTask t0, t1;
        ASSERT_TRUE(makeWriteTask(dir, QStringLiteral("sn_ok"), longPath, QByteArrayLiteral("GOOD"), 0, &t0));
        ASSERT_TRUE(makeWriteTask(dir, QStringLiteral("sn_bad"), shortPath, QByteArrayLiteral("PART"), 7, &t1));
        TranscodeJobRunner runner;
        bool finishedFired = false;
        QStringList succeeded;
        QObject::connect(&runner, &TranscodeJobRunner::finished, &runner, [&](const QStringList &s, const QStringList &, bool) {
            finishedFired = true;
            succeeded = s;
        });
        ASSERT_TRUE(runner.start({t0, t1}));
        ASSERT_TRUE(pumpUntilDone(10000, [&]() { return finishedFired; }));
        ASSERT_TRUE(succeeded.isEmpty());
    }

    // 2. Truncate via 8.3 short name and hang -> cancelAndWait(0) drops long name.
    {
        const QString readyFile = QDir::toNativeSeparators(dir.filePath(QStringLiteral("sn_ready.flag")));
        QFile::remove(readyFile);
        TranscodeTask t0, t1;
        ASSERT_TRUE(makeWriteTask(dir, QStringLiteral("sn2_ok"), longPath, QByteArrayLiteral("GOOD"), 0, &t0));
        ASSERT_TRUE(makeTruncateAndHangTask(dir, QStringLiteral("sn2_hang"), shortPath, readyFile, &t1));
        TranscodeJobRunner runner;
        int started = 0;
        QObject::connect(&runner, &TranscodeJobRunner::taskStarted, &runner, [&](int, int, const QString &) {
            ++started;
        });
        ASSERT_TRUE(runner.start({t0, t1}));
        ASSERT_TRUE(pumpUntilDone(10000, [&]() { return started >= 2; }));
        ASSERT_TRUE(waitForReadyFileAlways(readyFile));
        QFile::remove(readyFile);
        runner.cancelAndWait(0);
        ASSERT_TRUE(runner.succeededOutputs().isEmpty());
        ASSERT_TRUE(pumpUntilDone(10000, [&]() { return !runner.isRunning(); }));
    }

    // 3. Succeed twice via long and short alias -> deduplicated; subsequent failure drops it.
    {
        TranscodeTask t0, t1, t2;
        ASSERT_TRUE(makeWriteTask(dir, QStringLiteral("sn3_ok0"), longPath, QByteArrayLiteral("GOOD1"), 0, &t0));
        ASSERT_TRUE(makeWriteTask(dir, QStringLiteral("sn3_ok1"), shortPath, QByteArrayLiteral("GOOD2"), 0, &t1));
        ASSERT_TRUE(makeWriteTask(dir, QStringLiteral("sn3_bad"), shortPath, QByteArrayLiteral("PART"), 7, &t2));
        TranscodeJobRunner runner;
        bool finishedFired = false;
        QStringList succeeded;
        QObject::connect(&runner, &TranscodeJobRunner::finished, &runner, [&](const QStringList &s, const QStringList &, bool) {
            finishedFired = true;
            succeeded = s;
        });
        ASSERT_TRUE(runner.start({t0, t1}));
        ASSERT_TRUE(pumpUntilDone(10000, [&]() { return finishedFired; }));
        ASSERT_EQ(succeeded.size(), 1);
        ASSERT_TRUE(succeeded.at(0) == longPath);

        finishedFired = false;
        succeeded.clear();
        ASSERT_TRUE(runner.start({t0, t1, t2}));
        ASSERT_TRUE(pumpUntilDone(10000, [&]() { return finishedFired; }));
        ASSERT_TRUE(succeeded.isEmpty());
    }
}

TEST(TranscodeRunner, HardlinkSplitByRenameRetainsBothAndProtectsSurvivor)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString aPath = QDir::toNativeSeparators(dir.filePath(QStringLiteral("HARDLINK_A.MLV")));
    const QString bPath = QDir::toNativeSeparators(dir.filePath(QStringLiteral("HARDLINK_B.MLV")));
    const QString tmpPath = QDir::toNativeSeparators(dir.filePath(QStringLiteral("HARDLINK_TMP.MLV")));
    ASSERT_TRUE(writeHelperFile(aPath, QByteArrayLiteral("SEED")));
    if (!CreateHardLinkW(bPath.toStdWString().c_str(), aPath.toStdWString().c_str(), nullptr)) {
        // Skip only if the filesystem forbids hard links.
        return;
    }

    const QString replaceScript = dir.filePath(QStringLiteral("hl_replace.cmd"));
    const QByteArray replaceBody = "@echo off\r\n"
                                   "<nul set /p=\"NEW_B\" > \"%~1\"\r\n"
                                   "move /y \"%~1\" \"%~2\" >nul\r\n"
                                   "exit /b %ERRORLEVEL%\r\n";
    ASSERT_TRUE(writeHelperFile(replaceScript, replaceBody));

    TranscodeTask t0, t1, t2;
    ASSERT_TRUE(makeWriteTask(dir, QStringLiteral("hl_a_ok"), aPath, QByteArrayLiteral("GOOD_A"), 0, &t0));
    t1 = TranscodeTask{shellExe(), {QStringLiteral("/c"), replaceScript, tmpPath, bPath}, bPath};
    ASSERT_TRUE(makeWriteTask(dir, QStringLiteral("hl_a_bad"), aPath, QByteArrayLiteral("PART_A"), 7, &t2));

    // 1. Write A in place (exit 0), then replace hard-linked B via rename (exit 0):
    // both paths must be retained and hold distinct contents.
    {
        TranscodeJobRunner runner;
        bool finishedFired = false;
        QStringList succeeded;
        QObject::connect(&runner, &TranscodeJobRunner::finished, &runner, [&](const QStringList &s, const QStringList &, bool) {
            finishedFired = true;
            succeeded = s;
        });
        ASSERT_TRUE(runner.start({t0, t1}));
        ASSERT_TRUE(pumpUntilDone(10000, [&]() { return finishedFired; }));
        ASSERT_EQ(succeeded.size(), 2);
        ASSERT_TRUE(succeeded.contains(aPath));
        ASSERT_TRUE(succeeded.contains(bPath));
        QFile fa(aPath), fb(bPath);
        ASSERT_TRUE(fa.open(QIODevice::ReadOnly));
        ASSERT_TRUE(fb.open(QIODevice::ReadOnly));
        ASSERT_TRUE(fa.readAll() == QByteArrayLiteral("GOOD_A"));
        ASSERT_TRUE(fb.readAll() == QByteArrayLiteral("NEW_B"));
    }

    // 2. Follow-on failure writing A in place must drop A while preserving replaced B.
    ASSERT_TRUE(QFile::remove(bPath));
    ASSERT_TRUE(writeHelperFile(aPath, QByteArrayLiteral("SEED2")));
    ASSERT_TRUE(CreateHardLinkW(bPath.toStdWString().c_str(), aPath.toStdWString().c_str(), nullptr));
    {
        TranscodeJobRunner runner;
        bool finishedFired = false;
        QStringList succeeded;
        QObject::connect(&runner, &TranscodeJobRunner::finished, &runner, [&](const QStringList &s, const QStringList &, bool) {
            finishedFired = true;
            succeeded = s;
        });
        ASSERT_TRUE(runner.start({t0, t1, t2}));
        ASSERT_TRUE(pumpUntilDone(10000, [&]() { return finishedFired; }));
        ASSERT_EQ(succeeded.size(), 1);
        ASSERT_TRUE(succeeded.at(0) == bPath);
        QFile fb(bPath);
        ASSERT_TRUE(fb.open(QIODevice::ReadOnly));
        ASSERT_TRUE(fb.readAll() == QByteArrayLiteral("NEW_B"));
    }
}
#endif

TEST(TranscodeRunner, UnsupportedFileIdsFallBackToPathText)
{
    using Id = TranscodeJobRunner::OutputFileId;
    const quint64 allOnes = ~quint64(0);

    // Direct sentinel validation (ID-01).
    ASSERT_FALSE(Id::fromRawIds(true, 0x1234, 0, false, 0, 0, 0).valid);
    ASSERT_FALSE(Id::fromRawIds(true, 0x1234, allOnes, false, 0, 0, 0).valid);
    ASSERT_FALSE(Id::fromRawIds(false, 0, 0, true, 0x1234, 0, 0).valid);
    ASSERT_FALSE(Id::fromRawIds(false, 0, 0, true, 0x1234, allOnes, allOnes).valid);
    ASSERT_FALSE(Id::fromRawIds(true, 0x1234, 0, true, 0x1234, allOnes, allOnes).valid);

    const Id wideOnly = Id::fromRawIds(true, 0x1234, 0, true, 0x1234, 7, 0);
    const Id legacyOnly = Id::fromRawIds(true, 0x1234, 42, true, 0x1234, allOnes, allOnes);
    ASSERT_TRUE(wideOnly.valid && wideOnly.hasWideId && !wideOnly.hasLegacyId);
    ASSERT_TRUE(legacyOnly.valid && !legacyOnly.hasWideId && legacyOnly.hasLegacyId);
    ASSERT_FALSE(wideOnly.sameFileAs(legacyOnly));
    ASSERT_FALSE(legacyOnly.sameFileAs(wideOnly));

    // End-to-end runner behavior when the volume reports unsupported IDs for distinct files.
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString aPath = dir.filePath(QStringLiteral("ID01_A.MLV"));
    const QString bPath = dir.filePath(QStringLiteral("ID01_B.MLV"));
    const QString cPath = dir.filePath(QStringLiteral("ID01_C.MLV"));
    TranscodeTask tA, tB, tCFail, tAFail;
    ASSERT_TRUE(makeWriteTask(dir, QStringLiteral("id01_a"), aPath, QByteArrayLiteral("A"), 0, &tA));
    ASSERT_TRUE(makeWriteTask(dir, QStringLiteral("id01_b"), bPath, QByteArrayLiteral("B"), 0, &tB));
    ASSERT_TRUE(makeWriteTask(dir, QStringLiteral("id01_c_fail"), cPath, QByteArrayLiteral("C"), 7, &tCFail));
    ASSERT_TRUE(makeWriteTask(dir, QStringLiteral("id01_a_fail"), aPath, QByteArrayLiteral("A2"), 7, &tAFail));

    const Id sentinelCases[] = {
        Id::fromRawIds(true, 0x1234, 0, false, 0, 0, 0),
        Id::fromRawIds(true, 0x1234, allOnes, false, 0, 0, 0),
        Id::fromRawIds(false, 0, 0, true, 0x1234, 0, 0),
        Id::fromRawIds(false, 0, 0, true, 0x1234, allOnes, allOnes),
    };
    for (const Id &stubId : sentinelCases) {
        QFile::remove(aPath);
        QFile::remove(bPath);
        QFile::remove(cPath);
        TranscodeJobRunner runner;
        runner.setOutputFileIdProbeForTest([stubId](const QString &p) {
            if (!QFileInfo::exists(p)) {
                Id missing;
                missing.notFound = true;
                return missing;
            }
            return stubId;
        });
        bool finishedFired = false;
        QStringList succeeded;
        QObject::connect(&runner, &TranscodeJobRunner::finished, &runner, [&](const QStringList &s, const QStringList &, bool) {
            finishedFired = true;
            succeeded = s;
        });
        ASSERT_TRUE(runner.start({tA, tB, tCFail}));
        ASSERT_TRUE(pumpUntilDone(10000, [&]() { return finishedFired; }));
        ASSERT_EQ(succeeded.size(), 2);
        ASSERT_TRUE(succeeded.contains(aPath));
        ASSERT_TRUE(succeeded.contains(bPath));

        finishedFired = false;
        succeeded.clear();
        ASSERT_TRUE(runner.start({tA, tAFail}));
        ASSERT_TRUE(pumpUntilDone(10000, [&]() { return finishedFired; }));
        ASSERT_TRUE(succeeded.isEmpty());
    }
}

TEST(TranscodeRunner, StalledLaunchProbeDoesNotBlockStartOrZeroWaitCancel)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString marker = dir.filePath(QStringLiteral("should_not_run.flag"));
    const QString outPath = dir.filePath(QStringLiteral("STALLED_LAUNCH.MLV"));
    QFile::remove(marker);

    auto gate = std::make_shared<BlockingProbeGate>();
    gate->blockNext.store(true);

    TranscodeJobRunner runner;
    int taskCompletedCount = 0;
    QObject::connect(&runner, &TranscodeJobRunner::taskCompleted, &runner, [&]() {
        ++taskCompletedCount;
    });
    runner.setOutputFileIdProbeForTest([gate](const QString &) {
        return gate->run(0x77, 100);
    });

#ifdef Q_OS_WIN
    const QStringList mkArgs = {QStringLiteral("/c"), QStringLiteral("echo x>\"%1\"").arg(QDir::toNativeSeparators(marker))};
#else
    const QStringList mkArgs = {QStringLiteral("-c"), QStringLiteral("touch \"$1\""), QStringLiteral("--"), marker};
#endif

    QElapsedTimer startTimer;
    startTimer.start();
    const bool started = runner.start({{shellExe(), mkArgs, outPath}});
    const qint64 startElapsed = startTimer.elapsed();
    ASSERT_TRUE(started);
    ASSERT_TRUE(startElapsed < 100);

    ASSERT_TRUE(pumpUntilDone(1000, [&]() { return gate->enteredCount.load() >= 1; }));
    bool timerFiredWhileBlocked = false;
    QTimer::singleShot(10, &runner, [&]() { timerFiredWhileBlocked = true; });
    ASSERT_TRUE(pumpUntilDone(500, [&]() { return timerFiredWhileBlocked; }));
    ASSERT_TRUE(gate->activeCount.load() == 1);

    QElapsedTimer cancelTimer;
    cancelTimer.start();
    runner.cancelAndWait(0);
    const qint64 cancelElapsed = cancelTimer.elapsed();
    ASSERT_TRUE(cancelElapsed < 100);
    ASSERT_FALSE(runner.isRunning());

    gate->releaseAll();
    ASSERT_TRUE(gate->waitForAllExited(5000));
    QCoreApplication::processEvents();
    QThread::msleep(100);
    QCoreApplication::processEvents();
    ASSERT_EQ(taskCompletedCount, 0);
    ASSERT_FALSE(QFile::exists(marker));
    ASSERT_TRUE(runner.succeededOutputs().isEmpty());
}

TEST(TranscodeRunner, StalledCancelOrCompletionProbeDoesNotBlockGuiThread)
{
    // 1. Stalled probe when cancelAndWait(0) runs on an active hanging child.
    {
        QTemporaryDir dir;
        ASSERT_TRUE(dir.isValid());
        const QString outPath = dir.filePath(QStringLiteral("STALLED_CANCEL.MLV"));
        const QString readyFile = dir.filePath(QStringLiteral("stalled_cancel.ready"));
        QFile::remove(readyFile);
        TranscodeTask hangTask;
        ASSERT_TRUE(makeTruncateAndHangTask(dir, QStringLiteral("sc_hang"), outPath, readyFile, &hangTask));

        auto gate = std::make_shared<BlockingProbeGate>();
        TranscodeJobRunner runner;
        runner.setOutputFileIdProbeForTest([gate](const QString &) {
            return gate->run(0x88, 200);
        });

        ASSERT_TRUE(runner.start({hangTask}));
        ASSERT_TRUE(waitForChildStarted(runner));
        ASSERT_TRUE(waitForReadyFileAlways(readyFile));
        QFile::remove(readyFile);

        gate->blockNext.store(true);
        QElapsedTimer cancelTimer;
        cancelTimer.start();
        runner.cancelAndWait(0);
        const qint64 cancelElapsed = cancelTimer.elapsed();
        gate->releaseAll();
        ASSERT_TRUE(gate->waitForAllExited(5000));
        ASSERT_EQ(0, gate->enteredCount.load());
        ASSERT_TRUE(cancelElapsed < 100);
        ASSERT_TRUE(pumpUntilDone(5000, [&]() { return !runner.isRunning(); }));
    }

    // 2. Stalled probe during post-exit completion keeps the event loop live and Close non-blocking.
    {
        QTemporaryDir dir;
        ASSERT_TRUE(dir.isValid());
        const QString outPath = dir.filePath(QStringLiteral("STALLED_DONE.MLV"));
        TranscodeTask okTask;
        ASSERT_TRUE(makeWriteTask(dir, QStringLiteral("sd_ok"), outPath, QByteArrayLiteral("OK"), 0, &okTask));

        auto gate = std::make_shared<BlockingProbeGate>();
        TranscodeJobRunner runner;
        ChildStartLatch startLatch;
        startLatch.onStarted = [gate](int) {
            gate->blockNext.store(true);
        };
        startLatch.attach(runner);
        runner.setOutputFileIdProbeForTest([gate](const QString &) {
            return gate->run(0x88, 201);
        });

        ASSERT_TRUE(runner.start({okTask}));
        ASSERT_TRUE(startLatch.waitForCount(1));

        ASSERT_TRUE(pumpUntilDone(5000, [&]() { return gate->enteredCount.load() >= 1; }));
        bool timerFiredWhileBlocked = false;
        QTimer::singleShot(10, &runner, [&]() { timerFiredWhileBlocked = true; });
        ASSERT_TRUE(pumpUntilDone(500, [&]() { return timerFiredWhileBlocked; }));
        ASSERT_TRUE(gate->activeCount.load() == 1);

        QElapsedTimer cancelTimer;
        cancelTimer.start();
        runner.cancelAndWait(0);
        const qint64 cancelElapsed = cancelTimer.elapsed();
        ASSERT_TRUE(cancelElapsed < 100);
        ASSERT_FALSE(runner.isRunning());
        ASSERT_EQ(runner.succeededOutputs().size(), 1);
        ASSERT_TRUE(runner.succeededOutputs().at(0) == outPath);

        gate->releaseAll();
        ASSERT_TRUE(gate->waitForAllExited(5000));
    }
}

TEST(TranscodeRunner, HardlinkBothWrittenThenPrimaryReplacedRetainsAliasAndProtectsSurvivor)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString aPath = QDir::toNativeSeparators(dir.filePath(QStringLiteral("HL2_A.MLV")));
    const QString bPath = QDir::toNativeSeparators(dir.filePath(QStringLiteral("HL2_B.MLV")));
    const QString tmpPath = QDir::toNativeSeparators(dir.filePath(QStringLiteral("HL2_TMP.MLV")));
    auto makeHardLink = [](const QString &existing, const QString &linkPath) -> bool {
#ifdef Q_OS_WIN
        return CreateHardLinkW(linkPath.toStdWString().c_str(), existing.toStdWString().c_str(), nullptr) != FALSE;
#else
        return ::link(QFile::encodeName(existing).constData(), QFile::encodeName(linkPath).constData()) == 0;
#endif
    };
    ASSERT_TRUE(writeHelperFile(aPath, QByteArrayLiteral("SEED")));
    if (!makeHardLink(aPath, bPath)) {
        SKIP_TEST("Filesystem forbids hard links");
    }

#ifdef Q_OS_WIN
    const QString replaceScript = dir.filePath(QStringLiteral("hl2_replace.cmd"));
    const QByteArray replaceBody = "@echo off\r\n"
                                   "<nul set /p=\"NEW_A\" > \"%~1\"\r\n"
                                   "move /y \"%~1\" \"%~2\" >nul\r\n"
                                   "exit /b %ERRORLEVEL%\r\n";
    ASSERT_TRUE(writeHelperFile(replaceScript, replaceBody));
    const TranscodeTask tReplace = {shellExe(), {QStringLiteral("/c"), replaceScript, tmpPath, aPath}, aPath};
#else
    const QString replaceScript = dir.filePath(QStringLiteral("hl2_replace.sh"));
    const QByteArray replaceBody = "#!/bin/sh\n"
                                   "printf '%s' 'NEW_A' > \"$1\"\n"
                                   "mv -f \"$1\" \"$2\"\n";
    ASSERT_TRUE(writeHelperFile(replaceScript, replaceBody));
    QFile::setPermissions(replaceScript,
                          QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner);
    const TranscodeTask tReplace = {shellExe(), {replaceScript, tmpPath, aPath}, aPath};
#endif

    TranscodeTask tAOk, tBOk, tABad;
    ASSERT_TRUE(makeWriteTask(dir, QStringLiteral("hl2_a_ok"), aPath, QByteArrayLiteral("GOOD_A"), 0, &tAOk));
    ASSERT_TRUE(makeWriteTask(dir, QStringLiteral("hl2_b_ok"), bPath, QByteArrayLiteral("GOOD_B"), 0, &tBOk));
    ASSERT_TRUE(makeWriteTask(dir, QStringLiteral("hl2_a_bad"), aPath, QByteArrayLiteral("PART_A"), 7, &tABad));

    // 1. A(7) ok, B(7) ok -> deduplicated to [A].
    {
        TranscodeJobRunner runner;
        bool finishedFired = false;
        QStringList succeeded;
        QObject::connect(&runner, &TranscodeJobRunner::finished, &runner, [&](const QStringList &s, const QStringList &, bool) {
            finishedFired = true;
            succeeded = s;
        });
        ASSERT_TRUE(runner.start({tAOk, tBOk}));
        ASSERT_TRUE(pumpUntilDone(10000, [&]() { return finishedFired; }));
        ASSERT_EQ(1, succeeded.size());
        ASSERT_TRUE(succeeded.at(0) == aPath);
    }

    // 2. A(7) ok, B(7) ok, rename tmp->A(8) ok -> [B, A].
    {
        TranscodeJobRunner runner;
        bool finishedFired = false;
        QStringList succeeded;
        QObject::connect(&runner, &TranscodeJobRunner::finished, &runner, [&](const QStringList &s, const QStringList &, bool) {
            finishedFired = true;
            succeeded = s;
        });
        ASSERT_TRUE(runner.start({tAOk, tBOk, tReplace}));
        ASSERT_TRUE(pumpUntilDone(10000, [&]() { return finishedFired; }));
        ASSERT_EQ(2, succeeded.size());
        ASSERT_TRUE(succeeded.contains(bPath));
        ASSERT_TRUE(succeeded.contains(aPath));
        QFile fa(aPath), fb(bPath);
        ASSERT_TRUE(fa.open(QIODevice::ReadOnly));
        ASSERT_TRUE(fb.open(QIODevice::ReadOnly));
        ASSERT_TRUE(fa.readAll() == QByteArrayLiteral("NEW_A"));
        ASSERT_TRUE(fb.readAll() == QByteArrayLiteral("GOOD_B"));
    }

    // 3. Reset hard link, then A(7) ok, B(7) ok, rename tmp->A(8) ok, A(8) exit 7 -> [B].
    ASSERT_TRUE(QFile::remove(aPath));
    ASSERT_TRUE(QFile::remove(bPath));
    ASSERT_TRUE(writeHelperFile(aPath, QByteArrayLiteral("SEED2")));
    ASSERT_TRUE(makeHardLink(aPath, bPath));
    {
        TranscodeJobRunner runner;
        bool finishedFired = false;
        QStringList succeeded;
        QObject::connect(&runner, &TranscodeJobRunner::finished, &runner, [&](const QStringList &s, const QStringList &, bool) {
            finishedFired = true;
            succeeded = s;
        });
        ASSERT_TRUE(runner.start({tAOk, tBOk, tReplace, tABad}));
        ASSERT_TRUE(pumpUntilDone(10000, [&]() { return finishedFired; }));
        ASSERT_EQ(1, succeeded.size());
        ASSERT_TRUE(succeeded.at(0) == bPath);
        QFile fb(bPath);
        ASSERT_TRUE(fb.open(QIODevice::ReadOnly));
        ASSERT_TRUE(fb.readAll() == QByteArrayLiteral("GOOD_B"));
    }
}

TEST(TranscodeRunner, HardlinkPrimaryReplacedExternallyThenAliasWrittenPromotesAlias)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString aPath = QDir::toNativeSeparators(dir.filePath(QStringLiteral("HL3_A.MLV")));
    const QString bPath = QDir::toNativeSeparators(dir.filePath(QStringLiteral("HL3_B.MLV")));
    const QString tmpPath = QDir::toNativeSeparators(dir.filePath(QStringLiteral("HL3_TMP.MLV")));
    auto makeHardLink = [](const QString &existing, const QString &linkPath) -> bool {
#ifdef Q_OS_WIN
        return CreateHardLinkW(linkPath.toStdWString().c_str(), existing.toStdWString().c_str(), nullptr) != FALSE;
#else
        return ::link(QFile::encodeName(existing).constData(), QFile::encodeName(linkPath).constData()) == 0;
#endif
    };
    auto replaceFileAtomically = [](const QString &src, const QString &dst) -> bool {
#ifdef Q_OS_WIN
        return MoveFileExW(src.toStdWString().c_str(),
                           dst.toStdWString().c_str(),
                           MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != FALSE;
#else
        return ::rename(QFile::encodeName(src).constData(), QFile::encodeName(dst).constData()) == 0;
#endif
    };

    ASSERT_TRUE(writeHelperFile(aPath, QByteArrayLiteral("SEED")));
    if (!makeHardLink(aPath, bPath)) {
        SKIP_TEST("Filesystem forbids hard links");
    }

    TranscodeTask tAOk, tBOk, tABad;
    ASSERT_TRUE(makeWriteTask(dir, QStringLiteral("hl3_a_ok"), aPath, QByteArrayLiteral("GOOD_A"), 0, &tAOk));
    ASSERT_TRUE(makeWriteTask(dir, QStringLiteral("hl3_b_ok"), bPath, QByteArrayLiteral("GOOD_B"), 0, &tBOk));
    ASSERT_TRUE(makeWriteTask(dir, QStringLiteral("hl3_a_bad"), aPath, QByteArrayLiteral("PART_A"), 7, &tABad));

    // 1. Task 1 writes A in place (ok). Before task 2 starts, an external writer atomically
    //    replaces A with a different file while B remains linked to task 1's file.
    //    Task 2 writes B in place (ok): succeededOutputs() must contain B and NOT overwritten A.
    {
        TranscodeJobRunner runner;
        bool replaced = false;
        bool finishedFired = false;
        QStringList succeeded;
        QObject::connect(&runner, &TranscodeJobRunner::taskStarted, &runner, [&](int idx, int, const QString &) {
            if (idx == 1 && !replaced) {
                replaced = true;
                ASSERT_TRUE(writeHelperFile(tmpPath, QByteArrayLiteral("EXT_A")));
                ASSERT_TRUE(replaceFileAtomically(tmpPath, aPath));
            }
        }, Qt::DirectConnection);
        QObject::connect(&runner, &TranscodeJobRunner::finished, &runner, [&](const QStringList &s, const QStringList &, bool) {
            finishedFired = true;
            succeeded = s;
        });
        ASSERT_TRUE(runner.start({tAOk, tBOk}));
        ASSERT_TRUE(pumpUntilDone(10000, [&]() { return finishedFired; }));
        ASSERT_TRUE(replaced);
        ASSERT_EQ(1, succeeded.size());
        ASSERT_TRUE(succeeded.at(0) == bPath);
        ASSERT_FALSE(succeeded.contains(aPath));
        QFile fa(aPath), fb(bPath);
        ASSERT_TRUE(fa.open(QIODevice::ReadOnly));
        ASSERT_TRUE(fb.open(QIODevice::ReadOnly));
        ASSERT_TRUE(fa.readAll() == QByteArrayLiteral("EXT_A"));
        ASSERT_TRUE(fb.readAll() == QByteArrayLiteral("GOOD_B"));
    }

    // 2. Subsequent failure writing the replacement A must NOT remove intact B.
    ASSERT_TRUE(QFile::remove(aPath));
    ASSERT_TRUE(QFile::remove(bPath));
    ASSERT_TRUE(writeHelperFile(aPath, QByteArrayLiteral("SEED2")));
    ASSERT_TRUE(makeHardLink(aPath, bPath));
    {
        TranscodeJobRunner runner;
        bool replaced = false;
        bool finishedFired = false;
        QStringList succeeded;
        QObject::connect(&runner, &TranscodeJobRunner::taskStarted, &runner, [&](int idx, int, const QString &) {
            if (idx == 1 && !replaced) {
                replaced = true;
                ASSERT_TRUE(writeHelperFile(tmpPath, QByteArrayLiteral("EXT_A2")));
                ASSERT_TRUE(replaceFileAtomically(tmpPath, aPath));
            }
        }, Qt::DirectConnection);
        QObject::connect(&runner, &TranscodeJobRunner::finished, &runner, [&](const QStringList &s, const QStringList &, bool) {
            finishedFired = true;
            succeeded = s;
        });
        ASSERT_TRUE(runner.start({tAOk, tBOk, tABad}));
        ASSERT_TRUE(pumpUntilDone(10000, [&]() { return finishedFired; }));
        ASSERT_TRUE(replaced);
        ASSERT_EQ(1, succeeded.size());
        ASSERT_TRUE(succeeded.at(0) == bPath);
        QFile fb(bPath);
        ASSERT_TRUE(fb.open(QIODevice::ReadOnly));
        ASSERT_TRUE(fb.readAll() == QByteArrayLiteral("GOOD_B"));
    }
}

TEST(TranscodeRunner, ZeroWaitCancelDropsExternallyReplacedSamePath)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString aPath = QDir::toNativeSeparators(dir.filePath(QStringLiteral("ZWC_REPL_A.MLV")));
    const QString tmpPath = QDir::toNativeSeparators(dir.filePath(QStringLiteral("ZWC_REPL_TMP.MLV")));
    const QString readyFile = QDir::toNativeSeparators(dir.filePath(QStringLiteral("zwc_repl.ready")));
    auto replaceFileAtomically = [](const QString &src, const QString &dst) -> bool {
#ifdef Q_OS_WIN
        return MoveFileExW(src.toStdWString().c_str(),
                           dst.toStdWString().c_str(),
                           MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != FALSE;
#else
        return ::rename(QFile::encodeName(src).constData(), QFile::encodeName(dst).constData()) == 0;
#endif
    };

    TranscodeTask tAOk, tAHang;
    ASSERT_TRUE(makeWriteTask(dir, QStringLiteral("zwcr_ok"), aPath, QByteArrayLiteral("GOOD_A"), 0, &tAOk));
    ASSERT_TRUE(makeTruncateAndHangTask(dir, QStringLiteral("zwcr_hang"), aPath, readyFile, &tAHang));

    // 1. Live-child cancelAndWait(0) after external replacement (ID 7 -> 8) drops A.
    {
        QFile::remove(readyFile);
        QFile::remove(aPath);
        TranscodeJobRunner runner;
        bool replaced = false;
        int started = 0;
        QObject::connect(&runner, &TranscodeJobRunner::taskStarted, &runner, [&](int idx, int, const QString &) {
            ++started;
            if (idx == 1 && !replaced) {
                replaced = true;
                ASSERT_TRUE(writeHelperFile(tmpPath, QByteArrayLiteral("EXT_A")));
                ASSERT_TRUE(replaceFileAtomically(tmpPath, aPath));
            }
        }, Qt::DirectConnection);
        ASSERT_TRUE(runner.start({tAOk, tAHang}));
        ASSERT_TRUE(pumpUntilDone(10000, [&]() { return started >= 2; }));
        ASSERT_TRUE(waitForReadyFileAlways(readyFile));
        QFile::remove(readyFile);
        runner.cancelAndWait(0);
        ASSERT_TRUE(replaced);
        ASSERT_TRUE(runner.succeededOutputs().isEmpty());
        ASSERT_TRUE(pumpUntilDone(10000, [&]() { return !runner.isRunning(); }));
        ASSERT_TRUE(runner.succeededOutputs().isEmpty());
    }

    // 2. Synchronous finished inside cancelAndWait(2000) after external replacement also drops A.
    {
        QFile::remove(readyFile);
        QFile::remove(aPath);
        TranscodeJobRunner runner;
        bool replaced = false;
        int started = 0;
        QObject::connect(&runner, &TranscodeJobRunner::taskStarted, &runner, [&](int idx, int, const QString &) {
            ++started;
            if (idx == 1 && !replaced) {
                replaced = true;
                ASSERT_TRUE(writeHelperFile(tmpPath, QByteArrayLiteral("EXT_A2")));
                ASSERT_TRUE(replaceFileAtomically(tmpPath, aPath));
            }
        }, Qt::DirectConnection);
        ASSERT_TRUE(runner.start({tAOk, tAHang}));
        ASSERT_TRUE(pumpUntilDone(10000, [&]() { return started >= 2; }));
        ASSERT_TRUE(waitForReadyFileAlways(readyFile));
        QFile::remove(readyFile);
        runner.cancelAndWait(2000);
        ASSERT_TRUE(replaced);
        ASSERT_TRUE(runner.succeededOutputs().isEmpty());
    }
}

TEST(TranscodeRunner, ZeroWaitCancelOnReplacedHardlinkPrimaryPreservesIntactAlias)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString aPath = QDir::toNativeSeparators(dir.filePath(QStringLiteral("ZWC_HL_A.MLV")));
    const QString bPath = QDir::toNativeSeparators(dir.filePath(QStringLiteral("ZWC_HL_B.MLV")));
    const QString tmpPath = QDir::toNativeSeparators(dir.filePath(QStringLiteral("ZWC_HL_TMP.MLV")));
    const QString readyFile = QDir::toNativeSeparators(dir.filePath(QStringLiteral("zwc_hl.ready")));
    auto makeHardLink = [](const QString &existing, const QString &linkPath) -> bool {
#ifdef Q_OS_WIN
        return CreateHardLinkW(linkPath.toStdWString().c_str(), existing.toStdWString().c_str(), nullptr) != FALSE;
#else
        return ::link(QFile::encodeName(existing).constData(), QFile::encodeName(linkPath).constData()) == 0;
#endif
    };
    auto replaceFileAtomically = [](const QString &src, const QString &dst) -> bool {
#ifdef Q_OS_WIN
        return MoveFileExW(src.toStdWString().c_str(),
                           dst.toStdWString().c_str(),
                           MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != FALSE;
#else
        return ::rename(QFile::encodeName(src).constData(), QFile::encodeName(dst).constData()) == 0;
#endif
    };

    ASSERT_TRUE(writeHelperFile(aPath, QByteArrayLiteral("SEED")));
    if (!makeHardLink(aPath, bPath)) {
        SKIP_TEST("Filesystem forbids hard links");
    }

    TranscodeTask tAOk, tBOk, tAHang;
    ASSERT_TRUE(makeWriteTask(dir, QStringLiteral("zwchl_a_ok"), aPath, QByteArrayLiteral("GOOD_A"), 0, &tAOk));
    ASSERT_TRUE(makeWriteTask(dir, QStringLiteral("zwchl_b_ok"), bPath, QByteArrayLiteral("GOOD_B"), 0, &tBOk));
    ASSERT_TRUE(makeTruncateAndHangTask(dir, QStringLiteral("zwchl_a_hang"), aPath, readyFile, &tAHang));

    // 1. Live-child cancelAndWait(0): {A, [B], 7}, A replaced with 8, task 3 truncates A and hangs -> [B], zero sync probes.
    {
        QFile::remove(readyFile);
        auto gate = std::make_shared<BlockingProbeGate>();
        std::atomic<bool> aReplaced{false};
        TranscodeJobRunner runner;
        runner.setOutputFileIdProbeForTest([gate, aPath, bPath, &aReplaced](const QString &p) {
            if (gate->blockNext.load()) {
                return gate->run(0x55, 999);
            }
            if (p == aPath) {
                QFileInfo fi(aPath);
                if (!fi.exists()) {
                    TranscodeJobRunner::OutputFileId m;
                    m.notFound = true;
                    return m;
                }
                return TranscodeJobRunner::OutputFileId::fromRawIds(
                    true, 0x55, aReplaced.load() ? 8 : 7, false, 0, 0, 0);
            }
            if (p == bPath) {
                return TranscodeJobRunner::OutputFileId::fromRawIds(
                    true, 0x55, 7, false, 0, 0, 0);
            }
            TranscodeJobRunner::OutputFileId missing;
            missing.notFound = true;
            return missing;
        });

        bool replaced = false;
        int started = 0;
        QObject::connect(&runner, &TranscodeJobRunner::taskStarted, &runner, [&](int idx, int, const QString &) {
            ++started;
            if (idx == 2 && !replaced) {
                replaced = true;
                ASSERT_TRUE(writeHelperFile(tmpPath, QByteArrayLiteral("EXT_A")));
                ASSERT_TRUE(replaceFileAtomically(tmpPath, aPath));
                aReplaced.store(true);
            }
        }, Qt::DirectConnection);

        ASSERT_TRUE(runner.start({tAOk, tBOk, tAHang}));
        ASSERT_TRUE(pumpUntilDone(10000, [&]() { return started >= 3; }));
        ASSERT_TRUE(waitForReadyFileAlways(readyFile));
        QFile::remove(readyFile);

        gate->blockNext.store(true);
        QElapsedTimer cancelTimer;
        cancelTimer.start();
        runner.cancelAndWait(0);
        const qint64 cancelElapsed = cancelTimer.elapsed();
        gate->releaseAll();
        gate->blockNext.store(false);
        ASSERT_TRUE(gate->waitForAllExited(5000));
        ASSERT_EQ(0, gate->enteredCount.load());
        ASSERT_TRUE(cancelElapsed < 100);
        ASSERT_TRUE(replaced);
        ASSERT_EQ(1, runner.succeededOutputs().size());
        ASSERT_TRUE(runner.succeededOutputs().at(0) == bPath);
        ASSERT_FALSE(runner.succeededOutputs().contains(aPath));
        ASSERT_TRUE(pumpUntilDone(10000, [&]() { return !runner.isRunning(); }));
        ASSERT_EQ(1, runner.succeededOutputs().size());
        ASSERT_TRUE(runner.succeededOutputs().at(0) == bPath);
        QFile fb(bPath);
        ASSERT_TRUE(fb.open(QIODevice::ReadOnly));
        ASSERT_TRUE(fb.readAll() == QByteArrayLiteral("GOOD_B"));
    }

    // 2. Cancel during pending post-exit probe for a successful write on replaced primary A (ID 8 != 7) -> [B, A].
    ASSERT_TRUE(QFile::remove(aPath));
    ASSERT_TRUE(QFile::remove(bPath));
    ASSERT_TRUE(writeHelperFile(aPath, QByteArrayLiteral("SEED2")));
    ASSERT_TRUE(makeHardLink(aPath, bPath));
    {
        TranscodeTask tAReplaceOk;
        ASSERT_TRUE(makeWriteTask(dir, QStringLiteral("zwchl_a_newok"), aPath, QByteArrayLiteral("NEW_A"), 0, &tAReplaceOk));
        auto gate = std::make_shared<BlockingProbeGate>();
        TranscodeJobRunner runner;
        std::atomic<bool> isTask3Replaced{false};
        runner.setOutputFileIdProbeForTest([gate, aPath, bPath, &isTask3Replaced](const QString &p) {
            if (gate->blockNext.load()) {
                return gate->run(0x55, 8);
            }
            if (p == aPath) {
                return TranscodeJobRunner::OutputFileId::fromRawIds(
                    true, 0x55, isTask3Replaced.load() ? 8 : 7, false, 0, 0, 0);
            }
            return TranscodeJobRunner::OutputFileId::fromRawIds(
                true, 0x55, 7, false, 0, 0, 0);
        });

        int started = 0;
        ChildStartLatch startLatch;
        startLatch.onStarted = [gate](int count) {
            if (count == 3) {
                gate->blockNext.store(true);
            }
        };
        startLatch.attach(runner);
        QObject::connect(&runner, &TranscodeJobRunner::taskStarted, &runner, [&](int idx, int, const QString &) {
            ++started;
            if (idx == 2) {
                isTask3Replaced.store(true);
            }
        }, Qt::DirectConnection);

        ASSERT_TRUE(runner.start({tAOk, tBOk, tAReplaceOk}));
        ASSERT_TRUE(startLatch.waitForCount(3));
        ASSERT_TRUE(pumpUntilDone(5000, [&]() { return gate->enteredCount.load() >= 1; }));
        QElapsedTimer cancelTimer;
        cancelTimer.start();
        runner.cancelAndWait(0);
        const qint64 cancelElapsed = cancelTimer.elapsed();
        gate->releaseAll();
        ASSERT_TRUE(gate->waitForAllExited(5000));
        ASSERT_TRUE(cancelElapsed < 100);
        ASSERT_EQ(2, runner.succeededOutputs().size());
        ASSERT_TRUE(runner.succeededOutputs().contains(bPath));
        ASSERT_TRUE(runner.succeededOutputs().contains(aPath));
    }

    // 3. Externally deleted alias B fails with exit 7 while primary A stays intact -> [A] survives.
    ASSERT_TRUE(QFile::remove(aPath));
    ASSERT_TRUE(QFile::remove(bPath));
    ASSERT_TRUE(writeHelperFile(aPath, QByteArrayLiteral("SEED3")));
    ASSERT_TRUE(makeHardLink(aPath, bPath));
    {
        TranscodeTask tBBad;
        ASSERT_TRUE(makeWriteTask(dir, QStringLiteral("zwchl_b_bad"), bPath, QByteArrayLiteral("PART_B"), 7, &tBBad));
        TranscodeJobRunner runner;
        bool deletedAlias = false;
        bool finishedFired = false;
        QStringList succeeded;
        QObject::connect(&runner, &TranscodeJobRunner::taskStarted, &runner, [&](int idx, int, const QString &) {
            if (idx == 2 && !deletedAlias) {
                deletedAlias = true;
                ASSERT_TRUE(QFile::remove(bPath));
            }
        }, Qt::DirectConnection);
        QObject::connect(&runner, &TranscodeJobRunner::finished, &runner, [&](const QStringList &s, const QStringList &, bool) {
            finishedFired = true;
            succeeded = s;
        });
        ASSERT_TRUE(runner.start({tAOk, tBOk, tBBad}));
        ASSERT_TRUE(pumpUntilDone(10000, [&]() { return finishedFired; }));
        ASSERT_TRUE(deletedAlias);
        ASSERT_EQ(1, succeeded.size());
        ASSERT_TRUE(succeeded.at(0) == aPath);
    }
}

TEST(TranscodeRunner, ZeroWaitCancelDoesNotPromoteSymlinkOrDeletedCaseTwinAlias)
{
    using Id = TranscodeJobRunner::OutputFileId;

    // 1. Symlink B -> A: A(7) ok, B(7) ok, A replaced with ID 8 (so B now also resolves to ID 8),
    //    task 3 truncates A and hangs -> cancelAndWait(0) must yield [] (never promote B).
    {
        QTemporaryDir dir;
        ASSERT_TRUE(dir.isValid());
        const QString aPath = QDir::toNativeSeparators(dir.filePath(QStringLiteral("SYM_A.MLV")));
        const QString bPath = QDir::toNativeSeparators(dir.filePath(QStringLiteral("SYM_B.MLV")));
        const QString readyFile = QDir::toNativeSeparators(dir.filePath(QStringLiteral("sym_cancel.ready")));
        QFile::remove(readyFile);
        TranscodeTask tAOk, tBOk, tAHang;
        ASSERT_TRUE(makeWriteTask(dir, QStringLiteral("sym_a_ok"), aPath, QByteArrayLiteral("GOOD_A"), 0, &tAOk));
        ASSERT_TRUE(makeWriteTask(dir, QStringLiteral("sym_b_ok"), bPath, QByteArrayLiteral("GOOD_B"), 0, &tBOk));
        ASSERT_TRUE(makeTruncateAndHangTask(dir, QStringLiteral("sym_a_hang"), aPath, readyFile, &tAHang));

        std::atomic<bool> replaced{false};
        TranscodeJobRunner runner;
        runner.setOutputFileIdProbeForTest([&replaced](const QString &) {
            // Both A and symlink B follow to the same file: ID 7 before replacement, ID 8 after.
            return Id::fromRawIds(true, 0x66, replaced.load() ? 8 : 7, false, 0, 0, 0);
        });
        int started = 0;
        QObject::connect(&runner, &TranscodeJobRunner::taskStarted, &runner, [&](int idx, int, const QString &) {
            ++started;
            if (idx == 2) {
                replaced.store(true);
            }
        }, Qt::DirectConnection);

        ASSERT_TRUE(runner.start({tAOk, tBOk, tAHang}));
        ASSERT_TRUE(pumpUntilDone(10000, [&]() { return started >= 3; }));
        ASSERT_TRUE(waitForReadyFileAlways(readyFile));
        QFile::remove(readyFile);
        runner.cancelAndWait(0);
        ASSERT_TRUE(runner.succeededOutputs().isEmpty());
        ASSERT_TRUE(pumpUntilDone(10000, [&]() { return !runner.isRunning(); }));
        ASSERT_TRUE(runner.succeededOutputs().isEmpty());
    }

    // 2. Cached success sibling: A(7) ok, symlink B -> A(7) ok, A replaced with ID 8 (B also ID 8),
    //    task 3 succeeds writing A while post-exit probe stalls -> cancelAndWait(0) yields 1 entry (not [B, A]).
    {
        QTemporaryDir dir;
        ASSERT_TRUE(dir.isValid());
        const QString aPath = QDir::toNativeSeparators(dir.filePath(QStringLiteral("SYM2_A.MLV")));
        const QString bPath = QDir::toNativeSeparators(dir.filePath(QStringLiteral("SYM2_B.MLV")));
        TranscodeTask tAOk, tBOk, tAReplaceOk;
        ASSERT_TRUE(makeWriteTask(dir, QStringLiteral("sym2_a_ok"), aPath, QByteArrayLiteral("GOOD_A"), 0, &tAOk));
        ASSERT_TRUE(makeWriteTask(dir, QStringLiteral("sym2_b_ok"), bPath, QByteArrayLiteral("GOOD_B"), 0, &tBOk));
        ASSERT_TRUE(makeWriteTask(dir, QStringLiteral("sym2_a_new"), aPath, QByteArrayLiteral("NEW_A"), 0, &tAReplaceOk));

        auto gate = std::make_shared<BlockingProbeGate>();
        std::atomic<bool> replaced{false};
        TranscodeJobRunner runner;
        ChildStartLatch startLatch;
        startLatch.onStarted = [gate](int count) {
            if (count == 3) {
                gate->blockNext.store(true);
            }
        };
        startLatch.attach(runner);
        runner.setOutputFileIdProbeForTest([gate, &replaced](const QString &) {
            if (gate->blockNext.load()) {
                return gate->run(0x66, 8);
            }
            return Id::fromRawIds(true, 0x66, replaced.load() ? 8 : 7, false, 0, 0, 0);
        });
        QObject::connect(&runner, &TranscodeJobRunner::taskStarted, &runner, [&](int idx, int, const QString &) {
            if (idx == 2) {
                replaced.store(true);
            }
        }, Qt::DirectConnection);

        ASSERT_TRUE(runner.start({tAOk, tBOk, tAReplaceOk}));
        ASSERT_TRUE(startLatch.waitForCount(3));
        ASSERT_TRUE(pumpUntilDone(5000, [&]() { return gate->enteredCount.load() >= 1; }));
        runner.cancelAndWait(0);
        gate->releaseAll();
        ASSERT_TRUE(gate->waitForAllExited(5000));
        ASSERT_EQ(1, runner.succeededOutputs().size());
        ASSERT_TRUE(runner.succeededOutputs().at(0) == aPath);
    }

    // 3. Case-insensitive destination: TAKE.MLV(7) ok, deleted externally, take.MLV truncates & hangs
    //    with preLaunchId.notFound -> cancelAndWait(0) must drop TAKE.MLV ([]).
    {
        QTemporaryDir dir;
        ASSERT_TRUE(dir.isValid());
        const QString upper = dir.filePath(QStringLiteral("CT_DEL_TAKE.MLV"));
        const QString lower = dir.filePath(QStringLiteral("ct_del_take.MLV"));
        const QString readyFile = dir.filePath(QStringLiteral("ct_del.ready"));
        QFile::remove(readyFile);
        TranscodeTask tUpperOk, tLowerHang;
        ASSERT_TRUE(makeWriteTask(dir, QStringLiteral("ctdel_ok"), upper, QByteArrayLiteral("GOOD"), 0, &tUpperOk));
        ASSERT_TRUE(makeTruncateAndHangTask(dir, QStringLiteral("ctdel_hang"), lower, readyFile, &tLowerHang));

        std::atomic<bool> deleted{false};
        TranscodeJobRunner runner;
        runner.setFallbackCaseSensitivityProbeForTest([](const QString &) {
            return Qt::CaseInsensitive;
        });
        runner.setOutputFileIdProbeForTest([&deleted](const QString &) {
            if (deleted.load()) {
                Id missing;
                missing.notFound = true;
                return missing;
            }
            return Id::fromRawIds(true, 0x67, 7, false, 0, 0, 0);
        });
        int started = 0;
        QObject::connect(&runner, &TranscodeJobRunner::taskStarted, &runner, [&](int idx, int, const QString &) {
            ++started;
            if (idx == 1) {
                deleted.store(true);
            }
        }, Qt::DirectConnection);

        ASSERT_TRUE(runner.start({tUpperOk, tLowerHang}));
        ASSERT_TRUE(pumpUntilDone(10000, [&]() { return started >= 2; }));
        ASSERT_TRUE(waitForReadyFileAlways(readyFile));
        QFile::remove(readyFile);
        runner.cancelAndWait(0);
        ASSERT_TRUE(runner.succeededOutputs().isEmpty());
        ASSERT_TRUE(pumpUntilDone(10000, [&]() { return !runner.isRunning(); }));
        ASSERT_TRUE(runner.succeededOutputs().isEmpty());
    }
}

TEST(TranscodeRunner, CancelledStalledPreLaunchAllowsImmediateReplacementBatch)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString stalledPath = QStringLiteral("//stalled-share/TAKE.MLV");
    const QString localPath = dir.filePath(QStringLiteral("LOCAL_OK.MLV"));
    TranscodeTask localTask;
    ASSERT_TRUE(makeWriteTask(dir, QStringLiteral("local_ok"), localPath, QByteArrayLiteral("LOCAL"), 0, &localTask));

    auto gate = std::make_shared<BlockingProbeGate>();
    gate->blockNext.store(true);

    TranscodeJobRunner runner;
    bool finishedFired = false;
    bool cancelledOut = true;
    QStringList succeededOut;
    QObject::connect(&runner, &TranscodeJobRunner::finished, &runner, [&](const QStringList &s, const QStringList &, bool c) {
        finishedFired = true;
        succeededOut = s;
        cancelledOut = c;
    });
    runner.setOutputFileIdProbeForTest([gate, stalledPath](const QString &p) {
        if (p == stalledPath) {
            return gate->run(0x99, 1);
        }
        return TranscodeJobRunner::OutputFileId::fromRawIds(true, 0x99, 2, false, 0, 0, 0);
    });

    ASSERT_TRUE(runner.start({{shellExe(), exitArgs(0), stalledPath}}));
    ASSERT_TRUE(pumpUntilDone(2000, [&]() { return gate->enteredCount.load() >= 1; }));
    ASSERT_EQ(1, gate->activeCount.load());

    QElapsedTimer cancelTimer;
    cancelTimer.start();
    runner.cancelAndWait(0);
    ASSERT_TRUE(cancelTimer.elapsed() < 100);
    ASSERT_FALSE(runner.isRunning());

    // Replacement local batch must complete immediately while the old stalled probe is still blocked.
    ASSERT_TRUE(runner.start({localTask}));
    ASSERT_TRUE(pumpUntilDone(1500, [&]() { return finishedFired; }));
    ASSERT_EQ(1, gate->activeCount.load());
    ASSERT_FALSE(cancelledOut);
    ASSERT_EQ(1, succeededOut.size());
    ASSERT_TRUE(succeededOut.at(0) == localPath);

    gate->releaseAll();
    ASSERT_TRUE(gate->waitForAllExited(5000));
}

TEST(TranscodeRunner, NoPostExitCachedSuccessPromotesIntactAliasWhenPrimaryReplacedOrDeleted)
{
    using Id = TranscodeJobRunner::OutputFileId;

    // Primary replaced (ID 8) AND deleted (notFound), alias B intact (ID 7):
    // B exits 0, cancelAndWait(0) during post-exit probe -> [B] (never stale/deleted [A]).
    for (int mode = 0; mode < 2; ++mode) {
        const bool deletePrimary = (mode == 1);
        QTemporaryDir dir;
        ASSERT_TRUE(dir.isValid());
        const QString aPath = QDir::toNativeSeparators(dir.filePath(QStringLiteral("R28_C1_A.MLV")));
        const QString bPath = QDir::toNativeSeparators(dir.filePath(QStringLiteral("R28_C1_B.MLV")));
        TranscodeTask tAOk, tBOk, tBWriteAgain;
        ASSERT_TRUE(makeWriteTask(dir, QStringLiteral("r28_c1_a"), aPath, QByteArrayLiteral("A1"), 0, &tAOk));
        ASSERT_TRUE(makeWriteTask(dir, QStringLiteral("r28_c1_b"), bPath, QByteArrayLiteral("B1"), 0, &tBOk));
        ASSERT_TRUE(makeWriteTask(dir, QStringLiteral("r28_c1_b2"), bPath, QByteArrayLiteral("B2"), 0, &tBWriteAgain));

        auto gate = std::make_shared<BlockingProbeGate>();
        std::atomic<bool> primaryAltered{false};
        TranscodeJobRunner runner;
        ChildStartLatch startLatch;
        startLatch.onStarted = [gate](int count) {
            if (count == 3) {
                gate->blockNext.store(true);
            }
        };
        startLatch.attach(runner);
        runner.setOutputFileIdProbeForTest([gate, aPath, deletePrimary, &primaryAltered](const QString &p) {
            if (gate->blockNext.load()) {
                return gate->run(0x71, 7);
            }
            if (p == aPath && primaryAltered.load()) {
                if (deletePrimary) {
                    Id missing;
                    missing.notFound = true;
                    return missing;
                }
                return Id::fromRawIds(true, 0x71, 8, false, 0, 0, 0);
            }
            return Id::fromRawIds(true, 0x71, 7, false, 0, 0, 0);
        });
        QObject::connect(&runner, &TranscodeJobRunner::taskStarted, &runner, [&](int idx, int, const QString &) {
            if (idx == 2) {
                primaryAltered.store(true);
            }
        }, Qt::DirectConnection);

        ASSERT_TRUE(runner.start({tAOk, tBOk, tBWriteAgain}));
        ASSERT_TRUE(startLatch.waitForCount(3));
        ASSERT_TRUE(pumpUntilDone(5000, [&]() { return gate->enteredCount.load() >= 1; }));
        runner.cancelAndWait(0);
        gate->releaseAll();
        ASSERT_TRUE(gate->waitForAllExited(5000));
        ASSERT_EQ(1, runner.succeededOutputs().size());
        ASSERT_TRUE(runner.succeededOutputs().at(0) == bPath);
    }
}

TEST(TranscodeRunner, NoPostExitCachedSuccessDropsDeletedAliasAndAppendsReplacement)
{
    using Id = TranscodeJobRunner::OutputFileId;

    // Primary A intact (ID 7), alias B deleted pre-launch (notFound):
    // distinct new B exits 0, cancelAndWait(0) during post-exit probe -> [A, B].
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString aPath = QDir::toNativeSeparators(dir.filePath(QStringLiteral("R28_C2_A.MLV")));
    const QString bPath = QDir::toNativeSeparators(dir.filePath(QStringLiteral("R28_C2_B.MLV")));
    TranscodeTask tAOk, tBOk, tBNew;
    ASSERT_TRUE(makeWriteTask(dir, QStringLiteral("r28_c2_a"), aPath, QByteArrayLiteral("A1"), 0, &tAOk));
    ASSERT_TRUE(makeWriteTask(dir, QStringLiteral("r28_c2_b"), bPath, QByteArrayLiteral("B1"), 0, &tBOk));
    ASSERT_TRUE(makeWriteTask(dir, QStringLiteral("r28_c2_b2"), bPath, QByteArrayLiteral("B_NEW"), 0, &tBNew));

    auto gate = std::make_shared<BlockingProbeGate>();
    std::atomic<bool> aliasDeleted{false};
    TranscodeJobRunner runner;
    ChildStartLatch startLatch;
    startLatch.onStarted = [gate](int count) {
        if (count == 3) {
            gate->blockNext.store(true);
        }
    };
    startLatch.attach(runner);
    runner.setOutputFileIdProbeForTest([gate, bPath, &aliasDeleted](const QString &p) {
        if (gate->blockNext.load()) {
            return gate->run(0x72, 9);
        }
        if (p == bPath && aliasDeleted.load()) {
            Id missing;
            missing.notFound = true;
            return missing;
        }
        return Id::fromRawIds(true, 0x72, 7, false, 0, 0, 0);
    });
    QObject::connect(&runner, &TranscodeJobRunner::taskStarted, &runner, [&](int idx, int, const QString &) {
        if (idx == 2) {
            aliasDeleted.store(true);
        }
    }, Qt::DirectConnection);

    ASSERT_TRUE(runner.start({tAOk, tBOk, tBNew}));
    ASSERT_TRUE(startLatch.waitForCount(3));
    ASSERT_TRUE(pumpUntilDone(5000, [&]() { return gate->enteredCount.load() >= 1; }));
    runner.cancelAndWait(0);
    gate->releaseAll();
    ASSERT_TRUE(gate->waitForAllExited(5000));
    ASSERT_EQ(2, runner.succeededOutputs().size());
    ASSERT_TRUE(runner.succeededOutputs().contains(aPath));
    ASSERT_TRUE(runner.succeededOutputs().contains(bPath));
}

TEST(TranscodeRunner, NoPostExitFailureDropsDeletedPrimaryWithDanglingAlias)
{
    using Id = TranscodeJobRunner::OutputFileId;

    // Primary A deleted pre-launch (notFound), dangling symlink B -> A (notFound)
    // written and hung (both recorded-alias 3-task and unrecorded-alias 2-task variants) -> [].
    for (int recordedAlias = 0; recordedAlias < 2; ++recordedAlias) {
        QTemporaryDir dir;
        ASSERT_TRUE(dir.isValid());
        const QString aPath = QDir::toNativeSeparators(dir.filePath(QStringLiteral("R28_C3_A.MLV")));
        const QString bPath = QDir::toNativeSeparators(dir.filePath(QStringLiteral("R28_C3_B.MLV")));
        const QString readyFile = QDir::toNativeSeparators(dir.filePath(QStringLiteral("r28_c3.ready")));
        QFile::remove(readyFile);
        TranscodeTask tAOk, tBOk, tBHang;
        ASSERT_TRUE(makeWriteTask(dir, QStringLiteral("r28_c3_a"), aPath, QByteArrayLiteral("A1"), 0, &tAOk));
        ASSERT_TRUE(makeWriteTask(dir, QStringLiteral("r28_c3_b"), bPath, QByteArrayLiteral("B1"), 0, &tBOk));
        ASSERT_TRUE(makeTruncateAndHangTask(dir, QStringLiteral("r28_c3_bh"), bPath, readyFile, &tBHang));

        std::atomic<bool> primaryDeleted{false};
        TranscodeJobRunner runner;
        runner.setOutputFileIdProbeForTest([&primaryDeleted](const QString &) {
            if (primaryDeleted.load()) {
                Id missing;
                missing.notFound = true;
                return missing;
            }
            return Id::fromRawIds(true, 0x73, 7, false, 0, 0, 0);
        });
        const int targetHangIdx = recordedAlias ? 2 : 1;
        int started = 0;
        QObject::connect(&runner, &TranscodeJobRunner::taskStarted, &runner, [&](int idx, int, const QString &) {
            ++started;
            if (idx == targetHangIdx) {
                primaryDeleted.store(true);
            }
        }, Qt::DirectConnection);

        const QList<TranscodeTask> batch = recordedAlias
            ? QList<TranscodeTask>{tAOk, tBOk, tBHang}
            : QList<TranscodeTask>{tAOk, tBHang};
        ASSERT_TRUE(runner.start(batch));
        ASSERT_TRUE(pumpUntilDone(10000, [&]() { return started >= targetHangIdx + 1; }));
        ASSERT_TRUE(waitForReadyFileAlways(readyFile));
        QFile::remove(readyFile);
        runner.cancelAndWait(0);
        ASSERT_TRUE(runner.succeededOutputs().isEmpty());
        ASSERT_TRUE(pumpUntilDone(10000, [&]() { return !runner.isRunning(); }));
        ASSERT_TRUE(runner.succeededOutputs().isEmpty());
    }
}

TEST(TranscodeRunner, RepeatedZeroWaitCancelKeepsSnapshotIndicesAligned)
{
    using Id = TranscodeJobRunner::OutputFileId;

    // [IMG_1 ok, IMG_2 ok, IMG_1 live]: repeated cancelAndWait(0) AND cancelAndWait(0)+cancelAndWait(2000)
    // must keep IMG_2 intact (never shift snapshot indices onto IMG_2).
    for (int followWithWait = 0; followWithWait < 2; ++followWithWait) {
        QTemporaryDir dir;
        ASSERT_TRUE(dir.isValid());
        const QString img1 = QDir::toNativeSeparators(dir.filePath(QStringLiteral("IMG_1.MLV")));
        const QString img2 = QDir::toNativeSeparators(dir.filePath(QStringLiteral("IMG_2.MLV")));
        const QString readyFile = QDir::toNativeSeparators(dir.filePath(QStringLiteral("r28_c4.ready")));
        QFile::remove(readyFile);
        TranscodeTask t1Ok, t2Ok, t1Hang;
        ASSERT_TRUE(makeWriteTask(dir, QStringLiteral("r28_c4_1"), img1, QByteArrayLiteral("ONE"), 0, &t1Ok));
        ASSERT_TRUE(makeWriteTask(dir, QStringLiteral("r28_c4_2"), img2, QByteArrayLiteral("TWO"), 0, &t2Ok));
        ASSERT_TRUE(makeTruncateAndHangTask(dir, QStringLiteral("r28_c4_1h"), img1, readyFile, &t1Hang));

        TranscodeJobRunner runner;
        runner.setOutputFileIdProbeForTest([img1](const QString &p) {
            return Id::fromRawIds(true, 0x74, p == img1 ? 101 : 102, false, 0, 0, 0);
        });
        int started = 0;
        QObject::connect(&runner, &TranscodeJobRunner::taskStarted, &runner, [&](int, int, const QString &) {
            ++started;
        }, Qt::DirectConnection);

        ASSERT_TRUE(runner.start({t1Ok, t2Ok, t1Hang}));
        ASSERT_TRUE(pumpUntilDone(10000, [&]() { return started >= 3; }));
        ASSERT_TRUE(waitForReadyFileAlways(readyFile));
        QFile::remove(readyFile);
        runner.cancelAndWait(0);
        ASSERT_EQ(1, runner.succeededOutputs().size());
        ASSERT_TRUE(runner.succeededOutputs().at(0) == img2);
        if (followWithWait) {
            runner.cancelAndWait(2000);
        } else {
            runner.cancelAndWait(0);
        }
        ASSERT_EQ(1, runner.succeededOutputs().size());
        ASSERT_TRUE(runner.succeededOutputs().at(0) == img2);
        ASSERT_TRUE(pumpUntilDone(10000, [&]() { return !runner.isRunning(); }));
        ASSERT_EQ(1, runner.succeededOutputs().size());
        ASSERT_TRUE(runner.succeededOutputs().at(0) == img2);
    }
}

TEST(TranscodeRunner, StalePrimaryDroppedOnCachedSuccessAndPostExitCompletion)
{
    using Id = TranscodeJobRunner::OutputFileId;

    // 1. Cached success (cancelAndWait(0) during B's post-exit probe): A replaced (ID 8) AND deleted (notFound)
    //    must be dropped so only fresh B is imported ([B], never [A, B]).
    for (int mode = 0; mode < 2; ++mode) {
        const bool deletePrimary = (mode == 1);
        QTemporaryDir dir;
        ASSERT_TRUE(dir.isValid());
        const QString aPath = QDir::toNativeSeparators(dir.filePath(QStringLiteral("R29_B1_A.MLV")));
        const QString bPath = QDir::toNativeSeparators(dir.filePath(QStringLiteral("R29_B1_B.MLV")));
        TranscodeTask tAOk, tBOk;
        ASSERT_TRUE(makeWriteTask(dir, QStringLiteral("r29_b1_a"), aPath, QByteArrayLiteral("A1"), 0, &tAOk));
        ASSERT_TRUE(makeWriteTask(dir, QStringLiteral("r29_b1_b"), bPath, QByteArrayLiteral("B1"), 0, &tBOk));

        auto gate = std::make_shared<BlockingProbeGate>();
        std::atomic<bool> primaryAltered{false};
        TranscodeJobRunner runner;
        ChildStartLatch startLatch;
        startLatch.onStarted = [gate](int count) {
            if (count == 2) {
                gate->blockNext.store(true);
            }
        };
        startLatch.attach(runner);
        runner.setOutputFileIdProbeForTest([gate, aPath, deletePrimary, &primaryAltered](const QString &p) {
            if (gate->blockNext.load()) {
                return gate->run(0x81, 9);
            }
            if (p == aPath) {
                if (primaryAltered.load()) {
                    if (deletePrimary) {
                        Id missing;
                        missing.notFound = true;
                        return missing;
                    }
                    return Id::fromRawIds(true, 0x81, 8, false, 0, 0, 0);
                }
                return Id::fromRawIds(true, 0x81, 7, false, 0, 0, 0);
            }
            return Id::fromRawIds(true, 0x81, 9, false, 0, 0, 0);
        });
        QObject::connect(&runner, &TranscodeJobRunner::taskStarted, &runner, [&](int idx, int, const QString &) {
            if (idx == 1) {
                primaryAltered.store(true);
            }
        }, Qt::DirectConnection);

        ASSERT_TRUE(runner.start({tAOk, tBOk}));
        ASSERT_TRUE(startLatch.waitForCount(2));
        ASSERT_TRUE(pumpUntilDone(5000, [&]() { return gate->enteredCount.load() >= 1; }));
        runner.cancelAndWait(0);
        gate->releaseAll();
        ASSERT_TRUE(gate->waitForAllExited(5000));
        ASSERT_EQ(1, runner.succeededOutputs().size());
        ASSERT_TRUE(runner.succeededOutputs().at(0) == bPath);
    }

    // 2. Normal post-exit completion: A replaced (ID 8) AND deleted (notFound) while fresh B exits 0 -> [B].
    for (int mode = 0; mode < 2; ++mode) {
        const bool deletePrimary = (mode == 1);
        QTemporaryDir dir;
        ASSERT_TRUE(dir.isValid());
        const QString aPath = QDir::toNativeSeparators(dir.filePath(QStringLiteral("R29_B1P_A.MLV")));
        const QString bPath = QDir::toNativeSeparators(dir.filePath(QStringLiteral("R29_B1P_B.MLV")));
        TranscodeTask tAOk, tBOk;
        ASSERT_TRUE(makeWriteTask(dir, QStringLiteral("r29_b1p_a"), aPath, QByteArrayLiteral("A1"), 0, &tAOk));
        ASSERT_TRUE(makeWriteTask(dir, QStringLiteral("r29_b1p_b"), bPath, QByteArrayLiteral("B1"), 0, &tBOk));

        std::atomic<bool> primaryAltered{false};
        bool finishedFired = false;
        QStringList succeeded;
        TranscodeJobRunner runner;
        runner.setOutputFileIdProbeForTest([aPath, deletePrimary, &primaryAltered](const QString &p) {
            if (p == aPath) {
                if (primaryAltered.load()) {
                    if (deletePrimary) {
                        Id missing;
                        missing.notFound = true;
                        return missing;
                    }
                    return Id::fromRawIds(true, 0x82, 8, false, 0, 0, 0);
                }
                return Id::fromRawIds(true, 0x82, 7, false, 0, 0, 0);
            }
            return Id::fromRawIds(true, 0x82, 9, false, 0, 0, 0);
        });
        QObject::connect(&runner, &TranscodeJobRunner::taskStarted, &runner, [&](int idx, int, const QString &) {
            if (idx == 1) {
                primaryAltered.store(true);
            }
        }, Qt::DirectConnection);
        QObject::connect(&runner, &TranscodeJobRunner::finished, &runner, [&](const QStringList &s, const QStringList &, bool) {
            finishedFired = true;
            succeeded = s;
        });

        ASSERT_TRUE(runner.start({tAOk, tBOk}));
        ASSERT_TRUE(pumpUntilDone(10000, [&]() { return finishedFired; }));
        ASSERT_EQ(1, succeeded.size());
        ASSERT_TRUE(succeeded.at(0) == bPath);
    }
}

TEST(TranscodeRunner, ReplacedPrimaryDroppedOnFreshUnrelatedFailure)
{
    using Id = TranscodeJobRunner::OutputFileId;

    // Failure sibling (cached cancelAndWait(0) AND normal post-exit failure):
    // A replaced (ID 8) with no intact alias, fresh unrelated C (preLaunchId.notFound) fails/hangs -> [].
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString aPath = QDir::toNativeSeparators(dir.filePath(QStringLiteral("R29_B1F_A.MLV")));
    const QString cPath = QDir::toNativeSeparators(dir.filePath(QStringLiteral("R29_B1F_C.MLV")));
    const QString readyFile = QDir::toNativeSeparators(dir.filePath(QStringLiteral("r29_b1f.ready")));
    QFile::remove(readyFile);
    TranscodeTask tAOk, tCHang, tCFail;
    ASSERT_TRUE(makeWriteTask(dir, QStringLiteral("r29_b1f_a"), aPath, QByteArrayLiteral("A1"), 0, &tAOk));
    ASSERT_TRUE(makeTruncateAndHangTask(dir, QStringLiteral("r29_b1f_c"), cPath, readyFile, &tCHang));
    ASSERT_TRUE(makeWriteTask(dir, QStringLiteral("r29_b1f_cfail"), cPath, QByteArrayLiteral("PART"), 7, &tCFail));

    // 1. Cached cancelAndWait(0) failure with fresh C (preLaunchId.notFound).
    {
        std::atomic<bool> primaryReplaced{false};
        TranscodeJobRunner runner;
        runner.setOutputFileIdProbeForTest([aPath, &primaryReplaced](const QString &p) {
            if (p == aPath) {
                return Id::fromRawIds(true, 0x83, primaryReplaced.load() ? 8 : 7, false, 0, 0, 0);
            }
            Id missing;
            missing.notFound = true;
            return missing;
        });
        int started = 0;
        QObject::connect(&runner, &TranscodeJobRunner::taskStarted, &runner, [&](int idx, int, const QString &) {
            ++started;
            if (idx == 1) {
                primaryReplaced.store(true);
            }
        }, Qt::DirectConnection);

        ASSERT_TRUE(runner.start({tAOk, tCHang}));
        ASSERT_TRUE(pumpUntilDone(10000, [&]() { return started >= 2; }));
        ASSERT_TRUE(waitForReadyFileAlways(readyFile));
        QFile::remove(readyFile);
        runner.cancelAndWait(0);
        ASSERT_TRUE(runner.succeededOutputs().isEmpty());
        ASSERT_TRUE(pumpUntilDone(10000, [&]() { return !runner.isRunning(); }));
        ASSERT_TRUE(runner.succeededOutputs().isEmpty());
    }

    // 2. Normal post-exit failure with fresh C (preLaunchId.notFound).
    {
        std::atomic<bool> primaryReplaced{false};
        bool finishedFired = false;
        QStringList succeeded;
        TranscodeJobRunner runner;
        runner.setOutputFileIdProbeForTest([aPath, &primaryReplaced](const QString &p) {
            if (p == aPath) {
                return Id::fromRawIds(true, 0x83, primaryReplaced.load() ? 8 : 7, false, 0, 0, 0);
            }
            Id missing;
            missing.notFound = true;
            return missing;
        });
        QObject::connect(&runner, &TranscodeJobRunner::taskStarted, &runner, [&](int idx, int, const QString &) {
            if (idx == 1) {
                primaryReplaced.store(true);
            }
        }, Qt::DirectConnection);
        QObject::connect(&runner, &TranscodeJobRunner::finished, &runner, [&](const QStringList &s, const QStringList &, bool) {
            finishedFired = true;
            succeeded = s;
        });

        ASSERT_TRUE(runner.start({tAOk, tCFail}));
        ASSERT_TRUE(pumpUntilDone(10000, [&]() { return finishedFired; }));
        ASSERT_TRUE(succeeded.isEmpty());
    }
}

TEST(TranscodeRunner, EarlierRecordMatchDoesNotBypassLaterStalePrimaryDrop)
{
    using Id = TranscodeJobRunner::OutputFileId;

    // Matching earlier record must not bypass stale-primary drop for later records:
    // [B(7) ok, A(8) ok], A replaced externally with 9 (no intact alias), B(7) succeeds -> [B]
    // (both cached cancelAndWait(0) during post-exit probe and normal post-exit completion).
    for (int cachedCancel = 0; cachedCancel < 2; ++cachedCancel) {
        QTemporaryDir dir;
        ASSERT_TRUE(dir.isValid());
        const QString bPath = QDir::toNativeSeparators(dir.filePath(QStringLiteral("R30_EARLIER_B.MLV")));
        const QString aPath = QDir::toNativeSeparators(dir.filePath(QStringLiteral("R30_LATER_A.MLV")));
        TranscodeTask tBOk, tAOk, tBOkAgain;
        ASSERT_TRUE(makeWriteTask(dir, QStringLiteral("r30_b1"), bPath, QByteArrayLiteral("B1"), 0, &tBOk));
        ASSERT_TRUE(makeWriteTask(dir, QStringLiteral("r30_a1"), aPath, QByteArrayLiteral("A1"), 0, &tAOk));
        ASSERT_TRUE(makeWriteTask(dir, QStringLiteral("r30_b2"), bPath, QByteArrayLiteral("B2"), 0, &tBOkAgain));

        auto gate = std::make_shared<BlockingProbeGate>();
        std::atomic<bool> aReplaced{false};
        bool finishedFired = false;
        QStringList succeeded;
        TranscodeJobRunner runner;
        ChildStartLatch startLatch;
        if (cachedCancel) {
            startLatch.onStarted = [gate](int count) {
                if (count == 3) {
                    gate->blockNext.store(true);
                }
            };
            startLatch.attach(runner);
        }
        runner.setOutputFileIdProbeForTest([gate, aPath, &aReplaced](const QString &p) {
            if (gate->blockNext.load()) {
                return gate->run(0x85, 7);
            }
            if (p == aPath) {
                return Id::fromRawIds(true, 0x85, aReplaced.load() ? 9 : 8, false, 0, 0, 0);
            }
            return Id::fromRawIds(true, 0x85, 7, false, 0, 0, 0);
        });
        QObject::connect(&runner, &TranscodeJobRunner::taskStarted, &runner, [&](int idx, int, const QString &) {
            if (idx == 2) {
                aReplaced.store(true);
            }
        }, Qt::DirectConnection);
        QObject::connect(&runner, &TranscodeJobRunner::finished, &runner, [&](const QStringList &s, const QStringList &, bool) {
            finishedFired = true;
            succeeded = s;
        });

        ASSERT_TRUE(runner.start({tBOk, tAOk, tBOkAgain}));
        if (cachedCancel) {
            ASSERT_TRUE(startLatch.waitForCount(3));
            ASSERT_TRUE(pumpUntilDone(5000, [&]() { return gate->enteredCount.load() >= 1; }));
            runner.cancelAndWait(0);
            gate->releaseAll();
            ASSERT_TRUE(gate->waitForAllExited(5000));
            ASSERT_EQ(1, runner.succeededOutputs().size());
            ASSERT_TRUE(runner.succeededOutputs().at(0) == bPath);
        } else {
            ASSERT_TRUE(pumpUntilDone(10000, [&]() { return finishedFired; }));
            ASSERT_EQ(1, succeeded.size());
            ASSERT_TRUE(succeeded.at(0) == bPath);
        }
    }
}

TEST(TranscodeRunner, ProvisionalCancelFailureUpgradesToConfirmedZeroExit)
{
    auto makeWaitForFlagExitZeroTask = [](const QTemporaryDir &dir,
                                          const QString &tag,
                                          const QString &outPath,
                                          const QString &readyFile,
                                          const QString &releaseFile,
                                          TranscodeTask *outTask) -> bool {
#ifdef Q_OS_WIN
        const QString scriptPath = dir.filePath(tag + QStringLiteral(".cmd"));
        const QByteArray script = "@echo off\r\n"
                                  "<nul set /p=\"GOOD_B\" > \"%~1\"\r\n"
                                  "echo ready> \"%~2\"\r\n"
                                  ":waitloop\r\n"
                                  "if exist \"%~3\" exit /b 0\r\n"
                                  "ping -n 1 -w 50 192.0.2.1 >nul\r\n"
                                  "goto waitloop\r\n";
        if (!writeHelperFile(scriptPath, script)) {
            return false;
        }
        *outTask = TranscodeTask{shellExe(), {QStringLiteral("/c"), scriptPath, outPath, readyFile, releaseFile}, outPath};
        return true;
#else
        const QString scriptPath = dir.filePath(tag + QStringLiteral(".sh"));
        const QByteArray script = "#!/bin/sh\n"
                                  "trap '' TERM\n"
                                  "printf 'GOOD_B' > \"$1\"\n"
                                  "printf 'ready' > \"$2\"\n"
                                  "while [ ! -e \"$3\" ]; do sleep 0.02; done\n"
                                  "exit 0\n";
        if (!writeHelperFile(scriptPath, script)) {
            return false;
        }
        QFile::setPermissions(scriptPath,
                              QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner);
        *outTask = TranscodeTask{shellExe(), {scriptPath, outPath, readyFile, releaseFile}, outPath};
        return true;
#endif
    };

    // 1. Live child writing fresh B: cancelAndWait(0) records provisional failure, then
    //    cancelAndWait(2000) lets B exit 0 -> taskCompleted(true) AND finished([B]).
    {
        QTemporaryDir dir;
        ASSERT_TRUE(dir.isValid());
        const QString bPath = QDir::toNativeSeparators(dir.filePath(QStringLiteral("R29_B2_B.MLV")));
        const QString readyFile = QDir::toNativeSeparators(dir.filePath(QStringLiteral("r29_b2.ready")));
        const QString releaseFile = QDir::toNativeSeparators(dir.filePath(QStringLiteral("r29_b2.go")));
        QFile::remove(readyFile);
        QFile::remove(releaseFile);
        TranscodeTask task;
        ASSERT_TRUE(makeWaitForFlagExitZeroTask(dir, QStringLiteral("r29_b2_wait"), bPath, readyFile, releaseFile, &task));

        bool completedFired = false;
        bool completedOk = false;
        bool finishedFired = false;
        QStringList finishedSucceeded;
        TranscodeJobRunner runner;
        QObject::connect(&runner, &TranscodeJobRunner::taskCompleted, &runner, [&](int, bool ok, const QString &, const QString &) {
            completedFired = true;
            completedOk = ok;
        }, Qt::DirectConnection);
        QObject::connect(&runner, &TranscodeJobRunner::finished, &runner, [&](const QStringList &s, const QStringList &, bool) {
            finishedFired = true;
            finishedSucceeded = s;
        }, Qt::DirectConnection);

        ASSERT_TRUE(runner.start({task}));
        ASSERT_TRUE(waitForReadyFileAlways(readyFile));
        runner.cancelAndWait(0);
        ASSERT_TRUE(runner.succeededOutputs().isEmpty());
        ASSERT_TRUE(writeHelperFile(releaseFile, QByteArrayLiteral("go")));
        runner.cancelAndWait(5000);
        ASSERT_TRUE(completedFired);
        ASSERT_TRUE(completedOk);
        ASSERT_TRUE(finishedFired);
        ASSERT_EQ(1, finishedSucceeded.size());
        ASSERT_TRUE(finishedSucceeded.at(0) == bPath);
    }

    // 2. Pending post-exit probe variant: cancelAndWait(0) while live, child exits 0,
    //    post-exit probe stalls, cancel() runs -> finished([B]).
    {
        QTemporaryDir dir;
        ASSERT_TRUE(dir.isValid());
        const QString bPath = QDir::toNativeSeparators(dir.filePath(QStringLiteral("R29_B2P_B.MLV")));
        const QString readyFile = QDir::toNativeSeparators(dir.filePath(QStringLiteral("r29_b2p.ready")));
        const QString releaseFile = QDir::toNativeSeparators(dir.filePath(QStringLiteral("r29_b2p.go")));
        QFile::remove(readyFile);
        QFile::remove(releaseFile);
        TranscodeTask task;
        ASSERT_TRUE(makeWaitForFlagExitZeroTask(dir, QStringLiteral("r29_b2p_wait"), bPath, readyFile, releaseFile, &task));

        auto gate = std::make_shared<BlockingProbeGate>();
        bool finishedFired = false;
        QStringList finishedSucceeded;
        TranscodeJobRunner runner;
        ChildStartLatch startLatch;
        startLatch.onStarted = [gate](int) {
            gate->blockNext.store(true);
        };
        startLatch.attach(runner);
        runner.setOutputFileIdProbeForTest([gate](const QString &) {
            return gate->run(0x84, 55);
        });
        QObject::connect(&runner, &TranscodeJobRunner::finished, &runner, [&](const QStringList &s, const QStringList &, bool) {
            finishedFired = true;
            finishedSucceeded = s;
        });

        ASSERT_TRUE(runner.start({task}));
        ASSERT_TRUE(startLatch.waitForCount(1));
        ASSERT_TRUE(waitForReadyFileAlways(readyFile));
        runner.cancelAndWait(0);
        ASSERT_TRUE(runner.succeededOutputs().isEmpty());
        ASSERT_TRUE(writeHelperFile(releaseFile, QByteArrayLiteral("go")));
        ASSERT_TRUE(pumpUntilDone(5000, [&]() { return gate->enteredCount.load() >= 1; }));
        runner.cancel();
        gate->releaseAll();
        ASSERT_TRUE(gate->waitForAllExited(5000));
        ASSERT_TRUE(pumpUntilDone(5000, [&]() { return finishedFired; }));
        ASSERT_EQ(1, finishedSucceeded.size());
        ASSERT_TRUE(finishedSucceeded.at(0) == bPath);
    }
}

TEST(TranscodeRunner, ProbeWorkerSpawnFailureCompletesBatchCleanly)
{
    // 1. Pre-launch worker spawn failure reports errors and frees the slot without terminating.
    {
        TranscodeJobRunner runner;
        int completedCount = 0;
        bool finishedFired = false;
        bool cancelledOut = true;
        QStringList succeededOut;
        QStringList errorsOut;
        bool expectOk = false;
        runner.setProbeThreadSpawnerForTest([](std::function<void()>) {
            throw std::runtime_error("simulated thread spawn failure");
        });
        QObject::connect(&runner, &TranscodeJobRunner::taskCompleted, &runner, [&](int, bool ok, const QString &, const QString &) {
            ASSERT_EQ(expectOk, ok);
            ++completedCount;
        });
        QObject::connect(&runner, &TranscodeJobRunner::finished, &runner, [&](const QStringList &s, const QStringList &e, bool c) {
            finishedFired = true;
            succeededOut = s;
            errorsOut = e;
            cancelledOut = c;
        });

        ASSERT_TRUE(runner.start({
            {shellExe(), exitArgs(0), QStringLiteral("spawn_fail_0.mlv")},
            {shellExe(), exitArgs(0), QStringLiteral("spawn_fail_1.mlv")},
        }));
        ASSERT_TRUE(pumpUntilDone(5000, [&]() { return finishedFired; }));
        ASSERT_FALSE(runner.isRunning());
        ASSERT_FALSE(cancelledOut);
        ASSERT_EQ(2, completedCount);
        ASSERT_EQ(2, errorsOut.size());
        ASSERT_TRUE(succeededOut.isEmpty());

        // Slot is reusable once thread spawning recovers.
        expectOk = true;
        finishedFired = false;
        errorsOut.clear();
        runner.setProbeThreadSpawnerForTest({});
        ASSERT_TRUE(runner.start({{shellExe(), exitArgs(0), QStringLiteral("after_recover.mlv")}}));
        ASSERT_TRUE(pumpUntilDone(10000, [&]() { return finishedFired; }));
        ASSERT_EQ(3, completedCount);
        ASSERT_FALSE(runner.isRunning());
        ASSERT_TRUE(errorsOut.isEmpty());
        ASSERT_EQ(1, runner.succeededOutputs().size());
        ASSERT_TRUE(runner.succeededOutputs().at(0) == QStringLiteral("after_recover.mlv"));
    }

    // 2. Worker spawn failure immediately after retiring a stalled worker completes cleanly.
    {
        QTemporaryDir dir;
        ASSERT_TRUE(dir.isValid());
        const QString stalledPath = QStringLiteral("//stalled-share/R30_STALL.MLV");
        const QString localPath = dir.filePath(QStringLiteral("R30_LOCAL_OK.MLV"));
        TranscodeTask localTask;
        ASSERT_TRUE(makeWriteTask(dir, QStringLiteral("r30_local_ok"), localPath, QByteArrayLiteral("OK"), 0, &localTask));

        auto gate = std::make_shared<BlockingProbeGate>();
        gate->blockNext.store(true);
        std::atomic<int> spawnCount{0};
        TranscodeJobRunner runner;
        bool finishedFired = false;
        QStringList succeededOut;
        QStringList errorsOut;
        runner.setOutputFileIdProbeForTest([gate, stalledPath](const QString &p) {
            if (p == stalledPath) {
                return gate->run(0x91, 1);
            }
            return TranscodeJobRunner::OutputFileId::fromRawIds(true, 0x91, 2, false, 0, 0, 0);
        });
        QObject::connect(&runner, &TranscodeJobRunner::finished, &runner, [&](const QStringList &s, const QStringList &e, bool) {
            finishedFired = true;
            succeededOut = s;
            errorsOut = e;
        });

        ASSERT_TRUE(runner.start({{shellExe(), exitArgs(0), stalledPath}}));
        ASSERT_TRUE(pumpUntilDone(2000, [&]() { return gate->enteredCount.load() >= 1; }));
        runner.cancelAndWait(0);
        gate->releaseAll();
        ASSERT_TRUE(gate->waitForAllExited(5000));

        // Now m_probeState is retired/null; fail spawning the fresh worker cleanly.
        runner.setProbeThreadSpawnerForTest([&spawnCount](std::function<void()>) {
            spawnCount.fetch_add(1);
            throw std::runtime_error("simulated post-retire spawn failure");
        });
        ASSERT_TRUE(runner.start({localTask}));
        ASSERT_TRUE(pumpUntilDone(5000, [&]() { return finishedFired; }));
        ASSERT_EQ(1, spawnCount.load());
        ASSERT_FALSE(runner.isRunning());
        ASSERT_EQ(1, errorsOut.size());
        ASSERT_TRUE(succeededOut.isEmpty());
    }
}

TEST(TranscodeRunner, InvalidNonNotFoundPreLaunchIdFailureDropsReplacedOrDeletedPrimary)
{
    using Id = TranscodeJobRunner::OutputFileId;

    // Candidate C has an invalid non-notFound pre-launch ID (e.g. transient EACCES),
    // yet the pre-launch snapshot proved recorded primary A moved (ID 8) or disappeared (notFound).
    for (int mode = 0; mode < 2; ++mode) {
        const bool deletePrimary = (mode == 1);
        QTemporaryDir dir;
        ASSERT_TRUE(dir.isValid());
        const QString aPath = QDir::toNativeSeparators(dir.filePath(QStringLiteral("R31_B2_A.MLV")));
        const QString cPath = QDir::toNativeSeparators(dir.filePath(QStringLiteral("R31_B2_C.MLV")));
        const QString readyFile = QDir::toNativeSeparators(dir.filePath(QStringLiteral("r31_b2.ready")));
        QFile::remove(readyFile);
        TranscodeTask tAOk, tCHang;
        ASSERT_TRUE(makeWriteTask(dir, QStringLiteral("r31_b2_a"), aPath, QByteArrayLiteral("A1"), 0, &tAOk));
        ASSERT_TRUE(makeTruncateAndHangTask(dir, QStringLiteral("r31_b2_c"), cPath, readyFile, &tCHang));

        std::atomic<bool> primaryAltered{false};
        TranscodeJobRunner runner;
        runner.setOutputFileIdProbeForTest([aPath, deletePrimary, &primaryAltered](const QString &p) {
            if (p == aPath) {
                if (primaryAltered.load()) {
                    if (deletePrimary) {
                        Id missing;
                        missing.notFound = true;
                        return missing;
                    }
                    return Id::fromRawIds(true, 0xA1, 8, false, 0, 0, 0);
                }
                return Id::fromRawIds(true, 0xA1, 7, false, 0, 0, 0);
            }
            // Invalid and NOT notFound.
            return Id{};
        });
        int started = 0;
        QObject::connect(&runner, &TranscodeJobRunner::taskStarted, &runner, [&](int idx, int, const QString &) {
            ++started;
            if (idx == 1) {
                primaryAltered.store(true);
            }
        }, Qt::DirectConnection);

        ASSERT_TRUE(runner.start({tAOk, tCHang}));
        ASSERT_TRUE(pumpUntilDone(10000, [&]() { return started >= 2; }));
        ASSERT_TRUE(waitForReadyFileAlways(readyFile));
        QFile::remove(readyFile);
        runner.cancelAndWait(0);
        ASSERT_TRUE(runner.succeededOutputs().isEmpty());
        ASSERT_TRUE(pumpUntilDone(10000, [&]() { return !runner.isRunning(); }));
        ASSERT_TRUE(runner.succeededOutputs().isEmpty());
    }

    // With intact verified alias B (ID 7), replaced primary A promotes B instead of dropping it.
    {
        QTemporaryDir dir;
        ASSERT_TRUE(dir.isValid());
        const QString aPath = QDir::toNativeSeparators(dir.filePath(QStringLiteral("R31_B2H_A.MLV")));
        const QString bPath = QDir::toNativeSeparators(dir.filePath(QStringLiteral("R31_B2H_B.MLV")));
        const QString cPath = QDir::toNativeSeparators(dir.filePath(QStringLiteral("R31_B2H_C.MLV")));
        const QString readyFile = QDir::toNativeSeparators(dir.filePath(QStringLiteral("r31_b2h.ready")));
        QFile::remove(readyFile);
        TranscodeTask tAOk, tBOk, tCHang;
        ASSERT_TRUE(makeWriteTask(dir, QStringLiteral("r31_b2h_a"), aPath, QByteArrayLiteral("A1"), 0, &tAOk));
        ASSERT_TRUE(makeWriteTask(dir, QStringLiteral("r31_b2h_b"), bPath, QByteArrayLiteral("B1"), 0, &tBOk));
        ASSERT_TRUE(makeTruncateAndHangTask(dir, QStringLiteral("r31_b2h_c"), cPath, readyFile, &tCHang));

        std::atomic<bool> primaryReplaced{false};
        TranscodeJobRunner runner;
        runner.setOutputFileIdProbeForTest([aPath, bPath, &primaryReplaced](const QString &p) {
            if (p == aPath) {
                return Id::fromRawIds(true, 0xA2, primaryReplaced.load() ? 8 : 7, false, 0, 0, 0);
            }
            if (p == bPath) {
                return Id::fromRawIds(true, 0xA2, 7, false, 0, 0, 0);
            }
            return Id{};
        });
        int started = 0;
        QObject::connect(&runner, &TranscodeJobRunner::taskStarted, &runner, [&](int idx, int, const QString &) {
            ++started;
            if (idx == 2) {
                primaryReplaced.store(true);
            }
        }, Qt::DirectConnection);

        ASSERT_TRUE(runner.start({tAOk, tBOk, tCHang}));
        ASSERT_TRUE(pumpUntilDone(10000, [&]() { return started >= 3; }));
        ASSERT_TRUE(waitForReadyFileAlways(readyFile));
        QFile::remove(readyFile);
        runner.cancelAndWait(0);
        ASSERT_EQ(1, runner.succeededOutputs().size());
        ASSERT_TRUE(runner.succeededOutputs().at(0) == bPath);
        ASSERT_TRUE(pumpUntilDone(10000, [&]() { return !runner.isRunning(); }));
        ASSERT_EQ(1, runner.succeededOutputs().size());
        ASSERT_TRUE(runner.succeededOutputs().at(0) == bPath);
    }
}

TEST(TranscodeRunner, IncomparableFileIdsDoNotTreatPrimaryAsMovedOrMissing)
{
    using Id = TranscodeJobRunner::OutputFileId;
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString aPath = QDir::toNativeSeparators(dir.filePath(QStringLiteral("R31_INC_A.MLV")));
    const QString bPath = QDir::toNativeSeparators(dir.filePath(QStringLiteral("R31_INC_B.MLV")));
    TranscodeTask tAOk, tBOk;
    ASSERT_TRUE(makeWriteTask(dir, QStringLiteral("r31_inc_a"), aPath, QByteArrayLiteral("A1"), 0, &tAOk));
    ASSERT_TRUE(makeWriteTask(dir, QStringLiteral("r31_inc_b"), bPath, QByteArrayLiteral("B1"), 0, &tBOk));

    std::atomic<bool> switchToLegacyOnly{false};
    bool finishedFired = false;
    QStringList succeeded;
    TranscodeJobRunner runner;
    runner.setOutputFileIdProbeForTest([aPath, &switchToLegacyOnly](const QString &p) {
        if (p == aPath) {
            if (switchToLegacyOnly.load()) {
                return Id::fromRawIds(true, 0x1234, 42, false, 0, 0, 0);
            }
            return Id::fromRawIds(false, 0, 0, true, 0x1234, 7, 0);
        }
        return Id::fromRawIds(false, 0, 0, true, 0x1234, 9, 0);
    });
    QObject::connect(&runner, &TranscodeJobRunner::taskStarted, &runner, [&](int idx, int, const QString &) {
        if (idx == 1) {
            switchToLegacyOnly.store(true);
        }
    }, Qt::DirectConnection);
    QObject::connect(&runner, &TranscodeJobRunner::finished, &runner, [&](const QStringList &s, const QStringList &, bool) {
        finishedFired = true;
        succeeded = s;
    });

    ASSERT_TRUE(runner.start({tAOk, tBOk}));
    ASSERT_TRUE(pumpUntilDone(10000, [&]() { return finishedFired; }));
    ASSERT_EQ(2, succeeded.size());
    ASSERT_TRUE(succeeded.contains(aPath));
    ASSERT_TRUE(succeeded.contains(bPath));
}

TEST(TranscodeRunner, IncomparableIdsFallBackToPathSpellingForRewriteAndFailure)
{
    using Id = TranscodeJobRunner::OutputFileId;
    using CsState = TranscodeJobRunner::FallbackCaseSensitivityState;

    // 1. Successful same-path rewrite transitioning wide-only -> legacy-only ID must stay deduplicated ([A]).
    {
        QTemporaryDir dir;
        ASSERT_TRUE(dir.isValid());
        const QString aPath = QDir::toNativeSeparators(dir.filePath(QStringLiteral("R32_B1_A.MLV")));
        TranscodeTask tA1, tA2;
        ASSERT_TRUE(makeWriteTask(dir, QStringLiteral("r32_b1_a1"), aPath, QByteArrayLiteral("A1"), 0, &tA1));
        ASSERT_TRUE(makeWriteTask(dir, QStringLiteral("r32_b1_a2"), aPath, QByteArrayLiteral("A2"), 0, &tA2));

        std::atomic<bool> switchToLegacy{false};
        bool finishedFired = false;
        QStringList succeeded;
        TranscodeJobRunner runner;
        runner.setOutputFileIdProbeForTest([&switchToLegacy](const QString &) {
            if (switchToLegacy.load()) {
                return Id::fromRawIds(true, 0x1234, 42, false, 0, 0, 0);
            }
            return Id::fromRawIds(false, 0, 0, true, 0x1234, 7, 0);
        });
        QObject::connect(&runner, &TranscodeJobRunner::taskStarted, &runner, [&](int idx, int, const QString &) {
            if (idx == 1) {
                switchToLegacy.store(true);
            }
        }, Qt::DirectConnection);
        QObject::connect(&runner, &TranscodeJobRunner::finished, &runner, [&](const QStringList &s, const QStringList &, bool) {
            finishedFired = true;
            succeeded = s;
        });

        ASSERT_TRUE(runner.start({tA1, tA2}));
        ASSERT_TRUE(pumpUntilDone(10000, [&]() { return finishedFired; }));
        ASSERT_EQ(1, succeeded.size());
        ASSERT_TRUE(succeeded.at(0) == aPath);
    }

    // 2. Failed same-path overwrite transitioning wide-only -> legacy-only ID must remove A ([]).
    {
        QTemporaryDir dir;
        ASSERT_TRUE(dir.isValid());
        const QString aPath = QDir::toNativeSeparators(dir.filePath(QStringLiteral("R32_B1F_A.MLV")));
        TranscodeTask tAOk, tAFail;
        ASSERT_TRUE(makeWriteTask(dir, QStringLiteral("r32_b1f_a1"), aPath, QByteArrayLiteral("A1"), 0, &tAOk));
        ASSERT_TRUE(makeWriteTask(dir, QStringLiteral("r32_b1f_a2"), aPath, QByteArrayLiteral("PART"), 7, &tAFail));

        std::atomic<bool> switchToLegacy{false};
        bool finishedFired = false;
        QStringList succeeded;
        TranscodeJobRunner runner;
        runner.setOutputFileIdProbeForTest([&switchToLegacy](const QString &) {
            if (switchToLegacy.load()) {
                return Id::fromRawIds(true, 0x1234, 42, false, 0, 0, 0);
            }
            return Id::fromRawIds(false, 0, 0, true, 0x1234, 7, 0);
        });
        QObject::connect(&runner, &TranscodeJobRunner::taskStarted, &runner, [&](int idx, int, const QString &) {
            if (idx == 1) {
                switchToLegacy.store(true);
            }
        }, Qt::DirectConnection);
        QObject::connect(&runner, &TranscodeJobRunner::finished, &runner, [&](const QStringList &s, const QStringList &, bool) {
            finishedFired = true;
            succeeded = s;
        });

        ASSERT_TRUE(runner.start({tAOk, tAFail}));
        ASSERT_TRUE(pumpUntilDone(10000, [&]() { return finishedFired; }));
        ASSERT_TRUE(succeeded.isEmpty());
    }

    // 3. Normal post-exit failure on a case-variant overwrite with incomparable legacy post-exit ID
    //    (and preLaunchId.notFound) on a confirmed CaseInsensitive volume must still drop A ([]).
    {
        QTemporaryDir dir;
        ASSERT_TRUE(dir.isValid());
        const QString upper = QDir::toNativeSeparators(dir.filePath(QStringLiteral("R32_B2_TAKE.MLV")));
        const QString lower = QDir::toNativeSeparators(dir.filePath(QStringLiteral("r32_b2_take.MLV")));
        TranscodeTask tUpperOk, tLowerFail;
        ASSERT_TRUE(makeWriteTask(dir, QStringLiteral("r32_b2_ok"), upper, QByteArrayLiteral("A1"), 0, &tUpperOk));
        ASSERT_TRUE(makeWriteTask(dir, QStringLiteral("r32_b2_bad"), lower, QByteArrayLiteral("PART"), 7, &tLowerFail));

        std::atomic<bool> onTask2{false};
        std::atomic<int> task2LowerCalls{0};
        bool finishedFired = false;
        QStringList succeeded;
        TranscodeJobRunner runner;
        runner.setFallbackCaseSensitivityStateProbeForTest([](const QString &) {
            return CsState::CaseInsensitive;
        });
        runner.setOutputFileIdProbeForTest([lower, &onTask2, &task2LowerCalls](const QString &p) {
            if (!onTask2.load()) {
                return Id::fromRawIds(false, 0, 0, true, 0x1234, 7, 0);
            }
            if (p == lower && task2LowerCalls.fetch_add(1) == 0) {
                Id missing;
                missing.notFound = true;
                return missing;
            }
            return Id::fromRawIds(true, 0x1234, 42, false, 0, 0, 0);
        });
        QObject::connect(&runner, &TranscodeJobRunner::taskStarted, &runner, [&](int idx, int, const QString &) {
            if (idx == 1) {
                onTask2.store(true);
            }
        }, Qt::DirectConnection);
        QObject::connect(&runner, &TranscodeJobRunner::finished, &runner, [&](const QStringList &s, const QStringList &, bool) {
            finishedFired = true;
            succeeded = s;
        });

        ASSERT_TRUE(runner.start({tUpperOk, tLowerFail}));
        ASSERT_TRUE(pumpUntilDone(10000, [&]() { return finishedFired; }));
        ASSERT_TRUE(succeeded.isEmpty());
    }
}

TEST(TranscodeRunner, IncomparableAliasReplacedDoesNotMergeOrOverwritePrimary)
{
    using Id = TranscodeJobRunner::OutputFileId;
    using CsState = TranscodeJobRunner::FallbackCaseSensitivityState;

    // A (wide-only 7) ok, hard-linked alias B (wide-only 7) ok -> {A, [B], wide-only 7}.
    // B is replaced by a new file reporting legacy-only 42 while A stays wide-only 7:
    // - Task 3 succeeds writing B (legacy-only 42) -> [A, B] (must NOT merge into A or overwrite A's ID).
    // - Task 3 fails writing B (legacy-only 42) -> [A] (must NOT drop intact A).
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString aPath = QDir::toNativeSeparators(dir.filePath(QStringLiteral("R33_B1_A.MLV")));
    const QString bPath = QDir::toNativeSeparators(dir.filePath(QStringLiteral("R33_B1_B.MLV")));
    TranscodeTask tAOk, tBOk, tBNewOk, tBNewFail, tAFail;
    ASSERT_TRUE(makeWriteTask(dir, QStringLiteral("r33_b1_a"), aPath, QByteArrayLiteral("A1"), 0, &tAOk));
    ASSERT_TRUE(makeWriteTask(dir, QStringLiteral("r33_b1_b"), bPath, QByteArrayLiteral("B1"), 0, &tBOk));
    ASSERT_TRUE(makeWriteTask(dir, QStringLiteral("r33_b1_bnew"), bPath, QByteArrayLiteral("B_NEW"), 0, &tBNewOk));
    ASSERT_TRUE(makeWriteTask(dir, QStringLiteral("r33_b1_bfail"), bPath, QByteArrayLiteral("PART_B"), 7, &tBNewFail));
    ASSERT_TRUE(makeWriteTask(dir, QStringLiteral("r33_b1_afail"), aPath, QByteArrayLiteral("PART_A"), 7, &tAFail));

    // 1. Success on replaced B (legacy-only 42) keeps both [A, B] and preserves A's wide-only ID.
    {
        std::atomic<bool> bReplaced{false};
        bool finishedFired = false;
        QStringList succeeded;
        TranscodeJobRunner runner;
        runner.setFallbackCaseSensitivityStateProbeForTest([](const QString &) {
            return CsState::CaseInsensitive;
        });
        runner.setOutputFileIdProbeForTest([bPath, &bReplaced](const QString &p) {
            if (p == bPath && bReplaced.load()) {
                return Id::fromRawIds(true, 0x1234, 42, false, 0, 0, 0);
            }
            return Id::fromRawIds(false, 0, 0, true, 0x1234, 7, 0);
        });
        QObject::connect(&runner, &TranscodeJobRunner::taskStarted, &runner, [&](int idx, int, const QString &) {
            if (idx == 2) {
                bReplaced.store(true);
            }
        }, Qt::DirectConnection);
        QObject::connect(&runner, &TranscodeJobRunner::finished, &runner, [&](const QStringList &s, const QStringList &, bool) {
            finishedFired = true;
            succeeded = s;
        });

        ASSERT_TRUE(runner.start({tAOk, tBOk, tBNewOk}));
        ASSERT_TRUE(pumpUntilDone(10000, [&]() { return finishedFired; }));
        ASSERT_EQ(2, succeeded.size());
        ASSERT_TRUE(succeeded.contains(aPath));
        ASSERT_TRUE(succeeded.contains(bPath));

        // Verify A still kept wide-only 7 (failing A must remove A while leaving replaced B intact).
        bReplaced.store(false);
        finishedFired = false;
        succeeded.clear();
        ASSERT_TRUE(runner.start({tAOk, tBOk, tBNewOk, tAFail}));
        ASSERT_TRUE(pumpUntilDone(10000, [&]() { return finishedFired; }));
        ASSERT_EQ(1, succeeded.size());
        ASSERT_TRUE(succeeded.at(0) == bPath);
    }

    // 2. Failure on replaced B (legacy-only 42) must NOT drop intact A.
    {
        std::atomic<bool> bReplaced{false};
        bool finishedFired = false;
        QStringList succeeded;
        TranscodeJobRunner runner;
        runner.setFallbackCaseSensitivityStateProbeForTest([](const QString &) {
            return CsState::CaseInsensitive;
        });
        runner.setOutputFileIdProbeForTest([bPath, &bReplaced](const QString &p) {
            if (p == bPath && bReplaced.load()) {
                return Id::fromRawIds(true, 0x1234, 42, false, 0, 0, 0);
            }
            return Id::fromRawIds(false, 0, 0, true, 0x1234, 7, 0);
        });
        QObject::connect(&runner, &TranscodeJobRunner::taskStarted, &runner, [&](int idx, int, const QString &) {
            if (idx == 2) {
                bReplaced.store(true);
            }
        }, Qt::DirectConnection);
        QObject::connect(&runner, &TranscodeJobRunner::finished, &runner, [&](const QStringList &s, const QStringList &, bool) {
            finishedFired = true;
            succeeded = s;
        });

        ASSERT_TRUE(runner.start({tAOk, tBOk, tBNewFail}));
        ASSERT_TRUE(pumpUntilDone(10000, [&]() { return finishedFired; }));
        ASSERT_EQ(1, succeeded.size());
        ASSERT_TRUE(succeeded.at(0) == aPath);
    }

    // 3. Deleted alias B (preLaunchId.notFound) rewritten on failure with incomparable legacy-only 42
    //    while intact primary A remains wide-only 7 must keep [A].
    {
        std::atomic<bool> onTask3{false};
        std::atomic<int> task3BCalls{0};
        bool finishedFired = false;
        QStringList succeeded;
        TranscodeJobRunner runner;
        runner.setFallbackCaseSensitivityStateProbeForTest([](const QString &) {
            return CsState::CaseInsensitive;
        });
        runner.setOutputFileIdProbeForTest([bPath, &onTask3, &task3BCalls](const QString &p) {
            if (p == bPath && onTask3.load()) {
                if (task3BCalls.fetch_add(1) == 0) {
                    Id missing;
                    missing.notFound = true;
                    return missing;
                }
                return Id::fromRawIds(true, 0x1234, 42, false, 0, 0, 0);
            }
            return Id::fromRawIds(false, 0, 0, true, 0x1234, 7, 0);
        });
        QObject::connect(&runner, &TranscodeJobRunner::taskStarted, &runner, [&](int idx, int, const QString &) {
            if (idx == 2) {
                onTask3.store(true);
            }
        }, Qt::DirectConnection);
        QObject::connect(&runner, &TranscodeJobRunner::finished, &runner, [&](const QStringList &s, const QStringList &, bool) {
            finishedFired = true;
            succeeded = s;
        });

        ASSERT_TRUE(runner.start({tAOk, tBOk, tBNewFail}));
        ASSERT_TRUE(pumpUntilDone(10000, [&]() { return finishedFired; }));
        ASSERT_EQ(1, succeeded.size());
        ASSERT_TRUE(succeeded.at(0) == aPath);
    }

    // 4. Replaced alias B (legacy-only 42 or wide-only 42 before launch) whose failed write
    //    leaves no file (postExitId.notFound) while intact primary A remains wide-only 7
    //    must keep [A] and only prune stale alias B.
    for (int variant = 0; variant < 2; ++variant) {
        std::atomic<bool> onTask3{false};
        std::atomic<int> task3BCalls{0};
        bool finishedFired = false;
        QStringList succeeded;
        TranscodeJobRunner runner;
        runner.setFallbackCaseSensitivityStateProbeForTest([](const QString &) {
            return CsState::CaseInsensitive;
        });
        runner.setOutputFileIdProbeForTest([bPath, &onTask3, &task3BCalls, variant](const QString &p) {
            if (p == bPath && onTask3.load()) {
                if (task3BCalls.fetch_add(1) == 0) {
                    return variant == 0
                        ? Id::fromRawIds(true, 0x1234, 42, false, 0, 0, 0)
                        : Id::fromRawIds(false, 0, 0, true, 0x1234, 42, 0);
                }
                Id missing;
                missing.notFound = true;
                return missing;
            }
            return Id::fromRawIds(false, 0, 0, true, 0x1234, 7, 0);
        });
        QObject::connect(&runner, &TranscodeJobRunner::taskStarted, &runner, [&](int idx, int, const QString &) {
            if (idx == 2) {
                onTask3.store(true);
            }
        }, Qt::DirectConnection);
        QObject::connect(&runner, &TranscodeJobRunner::finished, &runner, [&](const QStringList &s, const QStringList &, bool) {
            finishedFired = true;
            succeeded = s;
        });

        ASSERT_TRUE(runner.start({tAOk, tBOk, tBNewFail}));
        ASSERT_TRUE(pumpUntilDone(10000, [&]() { return finishedFired; }));
        ASSERT_EQ(1, succeeded.size());
        ASSERT_TRUE(succeeded.at(0) == aPath);
    }
}

TEST(TranscodeRunner, VolatileInodePreventsMovedPrimaryDropAndFallsBackToSpelling)
{
    using Id = TranscodeJobRunner::OutputFileId;
    using CsState = TranscodeJobRunner::FallbackCaseSensitivityState;

    // Direct OutputFileId contract: volatileInode IDs are incomparable and never match by inode.
    Id v1 = Id::fromRawIds(true, 0x22, 100, false, 0, 0, 0);
    Id v2 = Id::fromRawIds(true, 0x22, 200, false, 0, 0, 0);
    v1.volatileInode = true;
    v2.volatileInode = true;
    ASSERT_FALSE(v1.hasComparableIdWith(v2));
    ASSERT_FALSE(v1.sameFileAs(v2));
    ASSERT_FALSE(v1.hasComparableIdWith(Id::fromRawIds(true, 0x22, 100, false, 0, 0, 0)));

    // 1. Inode churn on a volatile-inode filesystem (e.g. Linux vfat/exFAT) must NOT drop A
    //    when an unrelated B succeeds ([A, B]).
    {
        QTemporaryDir dir;
        ASSERT_TRUE(dir.isValid());
        const QString aPath = QDir::toNativeSeparators(dir.filePath(QStringLiteral("R32_FAT_A.MLV")));
        const QString bPath = QDir::toNativeSeparators(dir.filePath(QStringLiteral("R32_FAT_B.MLV")));
        TranscodeTask tAOk, tBOk;
        ASSERT_TRUE(makeWriteTask(dir, QStringLiteral("r32_fat_a"), aPath, QByteArrayLiteral("A1"), 0, &tAOk));
        ASSERT_TRUE(makeWriteTask(dir, QStringLiteral("r32_fat_b"), bPath, QByteArrayLiteral("B1"), 0, &tBOk));

        std::atomic<bool> inodeChurned{false};
        bool finishedFired = false;
        QStringList succeeded;
        TranscodeJobRunner runner;
        runner.setFallbackCaseSensitivityStateProbeForTest([](const QString &) {
            return CsState::CaseInsensitive;
        });
        runner.setOutputFileIdProbeForTest([aPath, &inodeChurned](const QString &p) {
            quint64 ino = 300;
            if (p == aPath) {
                ino = inodeChurned.load() ? 200 : 100;
            }
            Id id = Id::fromRawIds(true, 0x22, ino, false, 0, 0, 0);
            id.volatileInode = true;
            return id;
        });
        QObject::connect(&runner, &TranscodeJobRunner::taskStarted, &runner, [&](int idx, int, const QString &) {
            if (idx == 1) {
                inodeChurned.store(true);
            }
        }, Qt::DirectConnection);
        QObject::connect(&runner, &TranscodeJobRunner::finished, &runner, [&](const QStringList &s, const QStringList &, bool) {
            finishedFired = true;
            succeeded = s;
        });

        ASSERT_TRUE(runner.start({tAOk, tBOk}));
        ASSERT_TRUE(pumpUntilDone(10000, [&]() { return finishedFired; }));
        ASSERT_EQ(2, succeeded.size());
        ASSERT_TRUE(succeeded.contains(aPath));
        ASSERT_TRUE(succeeded.contains(bPath));
    }

    // 2. Failed case-twin overwrite with churned volatile inode still drops A via spelling ([]).
    {
        QTemporaryDir dir;
        ASSERT_TRUE(dir.isValid());
        const QString upper = QDir::toNativeSeparators(dir.filePath(QStringLiteral("R32_FAT_TAKE.MLV")));
        const QString lower = QDir::toNativeSeparators(dir.filePath(QStringLiteral("r32_fat_take.MLV")));
        TranscodeTask tUpperOk, tLowerFail;
        ASSERT_TRUE(makeWriteTask(dir, QStringLiteral("r32_fat_ok"), upper, QByteArrayLiteral("A1"), 0, &tUpperOk));
        ASSERT_TRUE(makeWriteTask(dir, QStringLiteral("r32_fat_bad"), lower, QByteArrayLiteral("PART"), 7, &tLowerFail));

        std::atomic<quint64> nextIno{500};
        bool finishedFired = false;
        QStringList succeeded;
        TranscodeJobRunner runner;
        runner.setFallbackCaseSensitivityStateProbeForTest([](const QString &) {
            return CsState::CaseInsensitive;
        });
        runner.setOutputFileIdProbeForTest([&nextIno](const QString &) {
            Id id = Id::fromRawIds(true, 0x22, nextIno.fetch_add(1), false, 0, 0, 0);
            id.volatileInode = true;
            return id;
        });
        QObject::connect(&runner, &TranscodeJobRunner::finished, &runner, [&](const QStringList &s, const QStringList &, bool) {
            finishedFired = true;
            succeeded = s;
        });

        ASSERT_TRUE(runner.start({tUpperOk, tLowerFail}));
        ASSERT_TRUE(pumpUntilDone(10000, [&]() { return finishedFired; }));
        ASSERT_TRUE(succeeded.isEmpty());
    }

    // 3. Case-twin rewrite deduplicates to [upper] and cancelled case-twin overwrite drops to []
    //    when volatileInode is paired with CaseInsensitive (Linux vfat/exFAT semantics).
    {
        QTemporaryDir dir;
        ASSERT_TRUE(dir.isValid());
        const QString upper = QDir::toNativeSeparators(dir.filePath(QStringLiteral("R33_FAT_CT.MLV")));
        const QString lower = QDir::toNativeSeparators(dir.filePath(QStringLiteral("r33_fat_ct.MLV")));
        const QString readyFile = QDir::toNativeSeparators(dir.filePath(QStringLiteral("r33_fat_ct.ready")));
        QFile::remove(readyFile);
        TranscodeTask tUpperOk, tLowerOk, tLowerHang;
        ASSERT_TRUE(makeWriteTask(dir, QStringLiteral("r33_fat_uok"), upper, QByteArrayLiteral("A1"), 0, &tUpperOk));
        ASSERT_TRUE(makeWriteTask(dir, QStringLiteral("r33_fat_lok"), lower, QByteArrayLiteral("A2"), 0, &tLowerOk));
        ASSERT_TRUE(makeTruncateAndHangTask(dir, QStringLiteral("r33_fat_lh"), lower, readyFile, &tLowerHang));

        std::atomic<quint64> nextIno{700};
        bool finishedFired = false;
        QStringList succeeded;
        TranscodeJobRunner runner;
        runner.setFallbackCaseSensitivityStateProbeForTest([](const QString &) {
            return CsState::CaseInsensitive;
        });
        runner.setOutputFileIdProbeForTest([&nextIno](const QString &) {
            Id id = Id::fromRawIds(true, 0x22, nextIno.fetch_add(1), false, 0, 0, 0);
            id.volatileInode = true;
            return id;
        });
        QObject::connect(&runner, &TranscodeJobRunner::finished, &runner, [&](const QStringList &s, const QStringList &, bool) {
            finishedFired = true;
            succeeded = s;
        });

        ASSERT_TRUE(runner.start({tUpperOk, tLowerOk}));
        ASSERT_TRUE(pumpUntilDone(10000, [&]() { return finishedFired; }));
        ASSERT_EQ(1, succeeded.size());
        ASSERT_TRUE(succeeded.at(0) == upper);

        int started = 0;
        QObject::connect(&runner, &TranscodeJobRunner::taskStarted, &runner, [&](int, int, const QString &) {
            ++started;
        }, Qt::DirectConnection);
        ASSERT_TRUE(runner.start({tUpperOk, tLowerHang}));
        ASSERT_TRUE(pumpUntilDone(10000, [&]() { return started >= 2; }));
        ASSERT_TRUE(waitForReadyFileAlways(readyFile));
        QFile::remove(readyFile);
        runner.cancelAndWait(0);
        ASSERT_TRUE(runner.succeededOutputs().isEmpty());
        ASSERT_TRUE(pumpUntilDone(10000, [&]() { return !runner.isRunning(); }));
        ASSERT_TRUE(runner.succeededOutputs().isEmpty());
    }
}

TEST(TranscodeRunner, LinuxMountCaseSensitivityHandlesVfatCheckOptionsAndUnknown)
{
    using Id = TranscodeJobRunner::OutputFileId;
    using CsState = TranscodeJobRunner::FallbackCaseSensitivityState;

    const QByteArray sampleMountInfo =
        "1 1 8:1 / / rw,relatime shared:1 - ext4 /dev/sda1 rw\n"
        "2 1 8:16 / /mnt/sd rw,relatime - vfat /dev/sdb1 rw,fmask=0022,check=s\n"
        "3 1 8:32 / /mnt/sd_default rw,relatime - vfat /dev/sdc1 rw,fmask=0022\n"
        "4 1 8:48 / /mnt/sd_relaxed rw,relatime - vfat /dev/sdd1 rw,check=r\n"
        "5 1 8:64 / /mnt/sd_override rw,relatime - vfat /dev/sde1 rw,check=s,check=n\n"
        "6 1 8:80 / /mnt/sd_strict_last rw,relatime - vfat /dev/sdf1 rw,check=n,check=strict\n"
        "7 1 8:96 / /mnt/sd_bogus rw,relatime - vfat /dev/sdg1 rw,check=weird\n"
        "8 1 8:112 / /mnt/My\\040Card rw,relatime - exfat /dev/sdh1 rw\n"
        "9 3 8:128 / /mnt/sd_default/sub rw,relatime - ext4 /dev/sdi1 rw\n"
        "10 1 8:144 / /mnt/stacked rw,relatime - vfat /dev/sdj1 rw,check=n\n"
        "11 10 8:160 / /mnt/stacked rw,relatime - vfat /dev/sdk1 rw,check=s\n"
        "12 1 8:176 / /mnt/same_parent rw,relatime - vfat /dev/sdl1 rw,check=n\n"
        "13 1 8:192 / /mnt/same_parent rw,relatime - vfat /dev/sdm1 rw,check=s\n"
        "14 1 8:208 / /mnt/obscured rw,relatime - vfat /dev/sdn1 rw,check=n\n"
        "15 14 8:224 / /mnt/obscured/sub rw,relatime - exfat /dev/sdo1 rw\n"
        "16 14 8:240 / /mnt/obscured rw,relatime - vfat /dev/sdp1 rw,check=s\n";

    ASSERT_TRUE(TranscodeJobRunner::classifyLinuxMountCaseSensitivity(QStringLiteral("/mnt/sd/clip.mlv"), sampleMountInfo)
                == CsState::CaseSensitive);
    ASSERT_TRUE(TranscodeJobRunner::classifyLinuxMountCaseSensitivity(QStringLiteral("/mnt/sd_default/clip.mlv"), sampleMountInfo)
                == CsState::CaseInsensitive);
    ASSERT_TRUE(TranscodeJobRunner::classifyLinuxMountCaseSensitivity(QStringLiteral("/mnt/sd_relaxed/clip.mlv"), sampleMountInfo)
                == CsState::CaseInsensitive);
    ASSERT_TRUE(TranscodeJobRunner::classifyLinuxMountCaseSensitivity(QStringLiteral("/mnt/sd_override/clip.mlv"), sampleMountInfo)
                == CsState::CaseInsensitive);
    ASSERT_TRUE(TranscodeJobRunner::classifyLinuxMountCaseSensitivity(QStringLiteral("/mnt/sd_strict_last/clip.mlv"), sampleMountInfo)
                == CsState::CaseSensitive);
    ASSERT_TRUE(TranscodeJobRunner::classifyLinuxMountCaseSensitivity(QStringLiteral("/mnt/sd_bogus/clip.mlv"), sampleMountInfo)
                == CsState::Unknown);
    ASSERT_TRUE(TranscodeJobRunner::classifyLinuxMountCaseSensitivity(QStringLiteral("/mnt/My Card/DCIM/clip.mlv"), sampleMountInfo)
                == CsState::CaseInsensitive);
    // Prefix boundary (/mnt/sd must NOT match /mnt/sd_default) and nested non-FAT submount.
    ASSERT_TRUE(TranscodeJobRunner::classifyLinuxMountCaseSensitivity(QStringLiteral("/mnt/sd_default/sub/clip.mlv"), sampleMountInfo)
                == CsState::Unknown);
    // Kernel stacked overmount (child with identical mount_point) hides lower mount.
    ASSERT_TRUE(TranscodeJobRunner::classifyLinuxMountCaseSensitivity(QStringLiteral("/mnt/stacked/clip.mlv"), sampleMountInfo)
                == CsState::CaseSensitive);
    // Same (parent_id, mount_point) keeps the latest entry in file order.
    ASSERT_TRUE(TranscodeJobRunner::classifyLinuxMountCaseSensitivity(QStringLiteral("/mnt/same_parent/clip.mlv"), sampleMountInfo)
                == CsState::CaseSensitive);
    // Child mount attached to an obscured lower mount must NOT be chosen over the visible overmount.
    ASSERT_TRUE(TranscodeJobRunner::classifyLinuxMountCaseSensitivity(QStringLiteral("/mnt/obscured/sub/clip.mlv"), sampleMountInfo)
                == CsState::CaseSensitive);
    // Later parent overmount hides an earlier longer-prefix exfat child mount.
    const QByteArray coveredChildMounts =
        "1 1 8:1 / / rw,relatime - ext4 /dev/sda1 rw\n"
        "2 1 8:16 / /mnt/parent/child rw,relatime - exfat /dev/sdb1 rw\n"
        "3 1 8:32 / /mnt/parent rw,relatime - vfat /dev/sdc1 rw,check=s\n";
    ASSERT_TRUE(TranscodeJobRunner::classifyLinuxMountCaseSensitivity(QStringLiteral("/mnt/parent/child/clip.mlv"), coveredChildMounts)
                == CsState::CaseSensitive);
    // Older strict vfat check=s child moved beneath a newer exfat parent (child appears earlier
    // in mountinfo, but its parent_id points to the visible exfat parent).
    const QByteArray movedStrictChild =
        "1 1 8:1 / / rw,relatime - ext4 /dev/sda1 rw\n"
        "2 3 8:16 / /mnt/moved/child rw,relatime - vfat /dev/sdb1 rw,check=s\n"
        "3 1 8:32 / /mnt/moved rw,relatime - exfat /dev/sdc1 rw\n";
    ASSERT_TRUE(TranscodeJobRunner::classifyLinuxMountCaseSensitivity(QStringLiteral("/mnt/moved/child/clip.mlv"), movedStrictChild)
                == CsState::CaseSensitive);
    // Relative path, empty, malformed, duplicate mount_id, and cycle return Unknown.
    ASSERT_TRUE(TranscodeJobRunner::classifyLinuxMountCaseSensitivity(QStringLiteral("mnt/sd/clip.mlv"), sampleMountInfo)
                == CsState::Unknown);
    ASSERT_TRUE(TranscodeJobRunner::classifyLinuxMountCaseSensitivity(QStringLiteral("/other/clip.mlv"), sampleMountInfo)
                == CsState::Unknown);
    ASSERT_TRUE(TranscodeJobRunner::classifyLinuxMountCaseSensitivity(QStringLiteral("/mnt/sd_default/clip.mlv"), QByteArray())
                == CsState::Unknown);
    ASSERT_TRUE(TranscodeJobRunner::classifyLinuxMountCaseSensitivity(QStringLiteral("/mnt/sd/clip.mlv"),
                "bad line without separator\n")
                == CsState::Unknown);
    ASSERT_TRUE(TranscodeJobRunner::classifyLinuxMountCaseSensitivity(QStringLiteral("/mnt/sd/clip.mlv"),
                "1 1 8:1 / / rw - ext4 /dev/sda1 rw\n"
                "1 1 8:2 / /mnt/sd rw - exfat /dev/sdb1 rw\n")
                == CsState::Unknown);
    ASSERT_TRUE(TranscodeJobRunner::classifyLinuxMountCaseSensitivity(QStringLiteral("/mnt/sd/clip.mlv"),
                "1 1 8:1 / / rw - ext4 /dev/sda1 rw\n"
                "2 3 8:2 / /mnt/sd rw - exfat /dev/sdb1 rw\n"
                "3 2 8:3 / /mnt/sd rw - vfat /dev/sdc1 rw,check=s\n")
                == CsState::Unknown);
    // Omitted process "/" root row (e.g. chroot/mount namespace): visible exfat mount with
    // missing parent classifies as CaseInsensitive while still honoring overmounts, moved
    // children, and failing closed on differing missing parents or detached cycles.
    const QByteArray omittedRootExfat =
        "25 1 8:16 / /mnt/sd rw,relatime - exfat /dev/sdb1 rw\n";
    ASSERT_TRUE(TranscodeJobRunner::classifyLinuxMountCaseSensitivity(QStringLiteral("/mnt/sd/clip.mlv"), omittedRootExfat)
                == CsState::CaseInsensitive);
    ASSERT_TRUE(TranscodeJobRunner::classifyLinuxMountCaseSensitivity(QStringLiteral("/other/clip.mlv"), omittedRootExfat)
                == CsState::Unknown);
    const QByteArray omittedRootOvermount =
        "25 1 8:16 / /mnt/sd rw,relatime - exfat /dev/sdb1 rw\n"
        "26 25 8:32 / /mnt/sd rw,relatime - vfat /dev/sdc1 rw,check=s\n";
    ASSERT_TRUE(TranscodeJobRunner::classifyLinuxMountCaseSensitivity(QStringLiteral("/mnt/sd/clip.mlv"), omittedRootOvermount)
                == CsState::CaseSensitive);
    const QByteArray omittedRootMovedChild =
        "25 1 8:16 / /mnt/sd rw,relatime - exfat /dev/sdb1 rw\n"
        "26 25 8:32 / /mnt/sd/child rw,relatime - vfat /dev/sdc1 rw,check=s\n";
    ASSERT_TRUE(TranscodeJobRunner::classifyLinuxMountCaseSensitivity(QStringLiteral("/mnt/sd/child/clip.mlv"), omittedRootMovedChild)
                == CsState::CaseSensitive);
    // Differing root parent IDs (at "/" and without "/") and detached cycle with no "/" fail closed.
    ASSERT_TRUE(TranscodeJobRunner::classifyLinuxMountCaseSensitivity(QStringLiteral("/mnt/sd/clip.mlv"),
                "1 0 8:1 / / rw - ext4 /dev/sda1 rw\n"
                "2 99 8:2 / / rw - exfat /dev/sdb1 rw\n")
                == CsState::Unknown);
    ASSERT_TRUE(TranscodeJobRunner::classifyLinuxMountCaseSensitivity(QStringLiteral("/mnt/sd/clip.mlv"),
                "25 1 8:16 / /mnt/sd rw - exfat /dev/sdb1 rw\n"
                "26 2 8:32 / /mnt/sd rw - vfat /dev/sdc1 rw,check=s\n")
                == CsState::Unknown);
    ASSERT_TRUE(TranscodeJobRunner::classifyLinuxMountCaseSensitivity(QStringLiteral("/mnt/sd/clip.mlv"),
                "2 3 8:2 / /mnt/sd rw - exfat /dev/sdb1 rw\n"
                "3 2 8:3 / /mnt/sd rw - vfat /dev/sdc1 rw,check=s\n")
                == CsState::Unknown);
    // Case alias on a case-insensitive parent (exFAT) must still find a strict vfat check=s
    // child mount; ambiguous distinct-spelling case-folded children fail closed to Unknown.
    const QByteArray exfatParentStrictChild =
        "1 1 8:1 / / rw - ext4 /dev/sda1 rw\n"
        "2 1 8:16 / /mnt/exfat rw - exfat /dev/sdb1 rw\n"
        "3 2 8:32 / /mnt/exfat/Strict rw - vfat /dev/sdc1 rw,check=s\n";
    ASSERT_TRUE(TranscodeJobRunner::classifyLinuxMountCaseSensitivity(QStringLiteral("/mnt/exfat/strict/clip.mlv"), exfatParentStrictChild)
                == CsState::CaseSensitive);
    ASSERT_TRUE(TranscodeJobRunner::classifyLinuxMountCaseSensitivity(QStringLiteral("/mnt/exfat/strict"), exfatParentStrictChild)
                == CsState::CaseSensitive);
    ASSERT_TRUE(TranscodeJobRunner::classifyLinuxMountCaseSensitivity(QStringLiteral("/mnt/exfat/strict2/clip.mlv"), exfatParentStrictChild)
                == CsState::CaseInsensitive);
    // Under the strict vfat child, case-mismatched grandchild must NOT match.
    const QByteArray exfatStrictGrandchild =
        "1 1 8:1 / / rw - ext4 /dev/sda1 rw\n"
        "2 1 8:16 / /mnt/exfat rw - exfat /dev/sdb1 rw\n"
        "3 2 8:32 / /mnt/exfat/Strict rw - vfat /dev/sdc1 rw,check=s\n"
        "4 3 8:48 / /mnt/exfat/Strict/Lower rw - exfat /dev/sdd1 rw\n";
    ASSERT_TRUE(TranscodeJobRunner::classifyLinuxMountCaseSensitivity(QStringLiteral("/mnt/exfat/strict/lower/clip.mlv"), exfatStrictGrandchild)
                == CsState::CaseSensitive);
    // Distinct-spelling case collision among children of a CaseInsensitive parent -> Unknown.
    const QByteArray exfatCaseCollision =
        "1 1 8:1 / / rw - ext4 /dev/sda1 rw\n"
        "2 1 8:16 / /mnt/exfat rw - exfat /dev/sdb1 rw\n"
        "3 2 8:32 / /mnt/exfat/Strict rw - vfat /dev/sdc1 rw,check=s\n"
        "4 2 8:48 / /mnt/exfat/strict rw - exfat /dev/sdd1 rw\n";
    ASSERT_TRUE(TranscodeJobRunner::classifyLinuxMountCaseSensitivity(QStringLiteral("/mnt/exfat/strict/clip.mlv"), exfatCaseCollision)
                == CsState::Unknown);
    // Trailing-dot/space alias on a CaseInsensitive parent with child mounts fails closed to
    // Unknown (never returning the parent's CaseInsensitive), and vfat iocharset=utf8 without
    // an explicit check= option fails closed to Unknown.
    const QByteArray fatTrailingDotChild =
        "1 1 8:1 / / rw - ext4 /dev/sda1 rw\n"
        "2 1 8:16 / /mnt/fat rw - vfat /dev/sdb1 rw,fmask=0022\n"
        "3 2 8:32 / /mnt/fat/strict rw - vfat /dev/sdc1 rw,check=s\n";
    ASSERT_TRUE(TranscodeJobRunner::classifyLinuxMountCaseSensitivity(QStringLiteral("/mnt/fat/strict./clip.mlv"), fatTrailingDotChild)
                == CsState::Unknown);
    ASSERT_TRUE(TranscodeJobRunner::classifyLinuxMountCaseSensitivity(QStringLiteral("/mnt/exfat/strict./clip.mlv"), exfatParentStrictChild)
                == CsState::Unknown);
    ASSERT_TRUE(TranscodeJobRunner::classifyLinuxMountCaseSensitivity(QStringLiteral("/mnt/fat/strict /clip.mlv"), fatTrailingDotChild)
                == CsState::Unknown);
    const QByteArray vfatUtf8NoCheck =
        "1 1 8:1 / / rw - ext4 /dev/sda1 rw\n"
        "2 1 8:16 / /mnt/utf8 rw - vfat /dev/sdb1 rw,iocharset=utf8\n"
        "3 1 8:32 / /mnt/utf8_strict rw - vfat /dev/sdc1 rw,iocharset=utf8,check=s\n"
        "4 1 8:48 / /mnt/utf8_normal rw - vfat /dev/sdd1 rw,iocharset=utf8,check=n\n";
    ASSERT_TRUE(TranscodeJobRunner::classifyLinuxMountCaseSensitivity(QStringLiteral("/mnt/utf8/clip.mlv"), vfatUtf8NoCheck)
                == CsState::Unknown);
    ASSERT_TRUE(TranscodeJobRunner::classifyLinuxMountCaseSensitivity(QStringLiteral("/mnt/utf8_strict/clip.mlv"), vfatUtf8NoCheck)
                == CsState::CaseSensitive);
    ASSERT_TRUE(TranscodeJobRunner::classifyLinuxMountCaseSensitivity(QStringLiteral("/mnt/utf8_normal/clip.mlv"), vfatUtf8NoCheck)
                == CsState::CaseInsensitive);

    // Runner-level confirmation: volatileInode + Unknown (unverified VFAT/check=s) treats
    // case twins conservatively as CaseSensitive and keeps the intact twin when the other fails.
    const QString upper = QStringLiteral("/mnt/sd/TAKE.MLV");
    const QString lower = QStringLiteral("/mnt/sd/take.MLV");
    TranscodeTask tUpperOk{QStringLiteral("cmd"), {}, upper};
    TranscodeTask tLowerFail{QStringLiteral("cmd"), {}, lower};
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    ASSERT_TRUE(makeWriteTask(dir, QStringLiteral("r34_vfat_uok"), QDir::toNativeSeparators(dir.filePath(QStringLiteral("R34_VFAT_U.MLV"))), QByteArrayLiteral("U"), 0, &tUpperOk));
    ASSERT_TRUE(makeWriteTask(dir, QStringLiteral("r34_vfat_lfail"), QDir::toNativeSeparators(dir.filePath(QStringLiteral("R34_VFAT_L.MLV"))), QByteArrayLiteral("L"), 7, &tLowerFail));
    tUpperOk.outputPath = upper;
    tLowerFail.outputPath = lower;

    std::atomic<quint64> nextIno{900};
    bool finishedFired = false;
    QStringList succeeded;
    TranscodeJobRunner runner;
    runner.setFallbackCaseSensitivityStateProbeForTest([](const QString &) {
        return CsState::Unknown;
    });
    runner.setOutputFileIdProbeForTest([&nextIno](const QString &) {
        Id id = Id::fromRawIds(true, 0x22, nextIno.fetch_add(1), false, 0, 0, 0);
        id.volatileInode = true;
        return id;
    });
    QObject::connect(&runner, &TranscodeJobRunner::finished, &runner, [&](const QStringList &s, const QStringList &, bool) {
        finishedFired = true;
        succeeded = s;
    });

    ASSERT_TRUE(runner.start({tUpperOk, tLowerFail}));
    ASSERT_TRUE(pumpUntilDone(10000, [&]() { return finishedFired; }));
    ASSERT_EQ(1, succeeded.size());
    ASSERT_TRUE(succeeded.at(0) == upper);
}

TEST(TranscodeRunner, UnknownCaseSensitivityPreservesCaseTwinsWhenIdsUnavailable)
{
    using Id = TranscodeJobRunner::OutputFileId;
    using CsState = TranscodeJobRunner::FallbackCaseSensitivityState;
    const Id invalidId{};
    const QString upper = QStringLiteral("/uncertain_share/TAKE.MLV");
    const QString lower = QStringLiteral("/uncertain_share/take.MLV");

    // 1. Both IDs invalid and both case-sensitivity queries Unknown -> conservative CaseSensitive.
    {
        TranscodeJobRunner runner;
        runner.setOutputFileIdProbeForTest([invalidId](const QString &) { return invalidId; });
        runner.setFallbackCaseSensitivityStateProbeForTest([](const QString &) { return CsState::Unknown; });
        bool finishedFired = false;
        QStringList succeeded;
        QObject::connect(&runner, &TranscodeJobRunner::finished, &runner, [&](const QStringList &s, const QStringList &, bool) {
            finishedFired = true;
            succeeded = s;
        });
        ASSERT_TRUE(runner.start({
            {shellExe(), exitArgs(0), upper},
            {shellExe(), exitArgs(0), lower},
        }));
        ASSERT_TRUE(pumpUntilDone(10000, [&]() { return finishedFired; }));
        ASSERT_EQ(2, succeeded.size());
        ASSERT_TRUE(succeeded.contains(upper));
        ASSERT_TRUE(succeeded.contains(lower));

        finishedFired = false;
        succeeded.clear();
        ASSERT_TRUE(runner.start({
            {shellExe(), exitArgs(0), upper},
            {shellExe(), exitArgs(7), lower},
        }));
        ASSERT_TRUE(pumpUntilDone(10000, [&]() { return finishedFired; }));
        ASSERT_EQ(1, succeeded.size());
        ASSERT_TRUE(succeeded.at(0) == upper);
    }

    // 2. Confirmed CaseInsensitive on both still collapses twins.
    {
        TranscodeJobRunner runner;
        runner.setOutputFileIdProbeForTest([invalidId](const QString &) { return invalidId; });
        runner.setFallbackCaseSensitivityStateProbeForTest([](const QString &) { return CsState::CaseInsensitive; });
        bool finishedFired = false;
        QStringList succeeded;
        QObject::connect(&runner, &TranscodeJobRunner::finished, &runner, [&](const QStringList &s, const QStringList &, bool) {
            finishedFired = true;
            succeeded = s;
        });
        ASSERT_TRUE(runner.start({
            {shellExe(), exitArgs(0), upper},
            {shellExe(), exitArgs(0), lower},
        }));
        ASSERT_TRUE(pumpUntilDone(10000, [&]() { return finishedFired; }));
        ASSERT_EQ(1, succeeded.size());
        ASSERT_TRUE(succeeded.at(0) == upper);
    }
}

TEST(TranscodeRunner, UnavailableIdsPreserveCaseTwinsWhenFallbackIsCaseSensitive)
{
    using Id = TranscodeJobRunner::OutputFileId;
    const Id invalidId = Id::fromRawIds(true, 0x1234, 0, false, 0, 0, 0);
    const QString upper = QStringLiteral("/case_vol/TAKE.MLV");
    const QString lower = QStringLiteral("/case_vol/take.MLV");

    // 1. Case-sensitive destination with st_ino=0: two successes stay distinct; failure on lower preserves upper.
    {
        TranscodeJobRunner runner;
        runner.setOutputFileIdProbeForTest([invalidId](const QString &) { return invalidId; });
        runner.setFallbackCaseSensitivityProbeForTest([](const QString &) { return Qt::CaseSensitive; });
        bool finishedFired = false;
        QStringList succeeded;
        QObject::connect(&runner, &TranscodeJobRunner::finished, &runner, [&](const QStringList &s, const QStringList &, bool) {
            finishedFired = true;
            succeeded = s;
        });
        ASSERT_TRUE(runner.start({
            {shellExe(), exitArgs(0), upper},
            {shellExe(), exitArgs(0), lower},
        }));
        ASSERT_TRUE(pumpUntilDone(10000, [&]() { return finishedFired; }));
        ASSERT_EQ(2, succeeded.size());
        ASSERT_TRUE(succeeded.contains(upper));
        ASSERT_TRUE(succeeded.contains(lower));

        finishedFired = false;
        succeeded.clear();
        ASSERT_TRUE(runner.start({
            {shellExe(), exitArgs(0), upper},
            {shellExe(), exitArgs(7), lower},
        }));
        ASSERT_TRUE(pumpUntilDone(10000, [&]() { return finishedFired; }));
        ASSERT_EQ(1, succeeded.size());
        ASSERT_TRUE(succeeded.at(0) == upper);
    }

    // 2. Case-insensitive destination with st_ino=0: twins still collapse and fail together.
    {
        TranscodeJobRunner runner;
        runner.setOutputFileIdProbeForTest([invalidId](const QString &) { return invalidId; });
        runner.setFallbackCaseSensitivityProbeForTest([](const QString &) { return Qt::CaseInsensitive; });
        bool finishedFired = false;
        QStringList succeeded;
        QObject::connect(&runner, &TranscodeJobRunner::finished, &runner, [&](const QStringList &s, const QStringList &, bool) {
            finishedFired = true;
            succeeded = s;
        });
        ASSERT_TRUE(runner.start({
            {shellExe(), exitArgs(0), upper},
            {shellExe(), exitArgs(0), lower},
        }));
        ASSERT_TRUE(pumpUntilDone(10000, [&]() { return finishedFired; }));
        ASSERT_EQ(1, succeeded.size());
        ASSERT_TRUE(succeeded.at(0) == upper);

        finishedFired = false;
        succeeded.clear();
        ASSERT_TRUE(runner.start({
            {shellExe(), exitArgs(0), upper},
            {shellExe(), exitArgs(7), lower},
        }));
        ASSERT_TRUE(pumpUntilDone(10000, [&]() { return finishedFired; }));
        ASSERT_TRUE(succeeded.isEmpty());
    }

    // 3. Mixed/uncertain case sensitivity stays conservative (distinct twins preserved).
    {
        TranscodeJobRunner runner;
        runner.setOutputFileIdProbeForTest([invalidId](const QString &) { return invalidId; });
        runner.setFallbackCaseSensitivityProbeForTest([upper](const QString &p) {
            return p == upper ? Qt::CaseSensitive : Qt::CaseInsensitive;
        });
        bool finishedFired = false;
        QStringList succeeded;
        QObject::connect(&runner, &TranscodeJobRunner::finished, &runner, [&](const QStringList &s, const QStringList &, bool) {
            finishedFired = true;
            succeeded = s;
        });
        ASSERT_TRUE(runner.start({
            {shellExe(), exitArgs(0), upper},
            {shellExe(), exitArgs(0), lower},
        }));
        ASSERT_TRUE(pumpUntilDone(10000, [&]() { return finishedFired; }));
        ASSERT_EQ(2, succeeded.size());
        ASSERT_TRUE(succeeded.contains(upper));
        ASSERT_TRUE(succeeded.contains(lower));
    }
}
