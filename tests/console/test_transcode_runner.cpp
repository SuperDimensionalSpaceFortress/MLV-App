// ASYNC-TRANSCODE-RUNNER-SPLIT-1: TranscodeJobRunner (platform/qt/TranscodeJobRunner.h) and its wiring in TranscodeDialog.
// The child of every task is this executable again (--transcode-child, see run_transcode_runner_child). It says that it runs
// with a <name>.ready file and, when asked to, waits for a <name>.gate file, so no test depends on how long anything takes.
// Every time limit here is a hang guard. No clip is read or written: an output path is only a label to the runner.
#include "../common/minitest.h"
#include "../common/repo_paths.h"
#include "../../platform/qt/TranscodeJobRunner.h"

#include <QCoreApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QFile>
#include <QRegularExpression>
#include <QTemporaryDir>
#include <QThread>
#include <QTimer>

#include <functional>

#ifdef Q_OS_WIN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <signal.h>
#include <sys/types.h>
#endif

namespace {

const int kHangGuardMs = 120000;
const int kChildGuardMs = 60000; // a child whose gate never opens gives up, so a failed test leaves nothing behind
const int kChildGaveUp = 97;

bool writeFile(const QString &path, const QByteArray &bytes)
{
    // written under another name first: a reader that sees the file sees all of it
    const QString partial = path + QStringLiteral(".partial");
    {
        QFile file(partial);
        if (!file.open(QIODevice::WriteOnly) || file.write(bytes) != bytes.size()) return false;
    }
    return QFile::rename(partial, path);
}

QByteArray readFile(const QString &path)
{
    QFile file(path);
    return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray();
}

bool appendLine(const QString &path, const QString &line)
{
    QFile file(path);
    return file.open(QIODevice::WriteOnly | QIODevice::Append) && file.write(line.toUtf8() + '\n') > 0;
}

// Runs the event loop until the condition holds.
bool pumpUntil(const std::function<bool()> &condition)
{
    QElapsedTimer clock;
    clock.start();
    bool met = false;
    QEventLoop loop;
    QTimer poll;
    QObject::connect(&poll, &QTimer::timeout, &loop, [&]() {
        met = condition();
        if (met || clock.elapsed() > kHangGuardMs) {
            poll.stop();
            loop.quit();
        }
    });
    poll.start(5);
    loop.exec();
    return met;
}

// Gives a signal that must not come the chance to come.
void pumpTurns(int turns)
{
    int seen = 0;
    pumpUntil([&]() { return ++seen > turns; });
}

// Waits WITHOUT the event loop, so the runner is told nothing.
bool blockUntil(const std::function<bool()> &condition)
{
    QElapsedTimer clock;
    clock.start();
    while (!condition()) {
        if (clock.elapsed() > kHangGuardMs) return false;
        QThread::msleep(5);
    }
    return true;
}

// True while the process runs. A child that has ended and was not collected yet counts as ended.
bool processRuns(qint64 pid)
{
#ifdef Q_OS_WIN
    HANDLE process = OpenProcess(SYNCHRONIZE, FALSE, static_cast<DWORD>(pid));
    if (!process) return false;
    const bool runs = WaitForSingleObject(process, 0) == WAIT_TIMEOUT;
    CloseHandle(process);
    return runs;
#else
    if (::kill(static_cast<pid_t>(pid), 0) != 0) return false;
    QProcess ps;
    ps.start(QStringLiteral("ps"), {QStringLiteral("-o"), QStringLiteral("stat="), QStringLiteral("-p"), QString::number(pid)});
    ps.waitForFinished(kHangGuardMs);
    const QByteArray state = ps.readAllStandardOutput().trimmed();
    return !state.isEmpty() && !state.startsWith('Z');
#endif
}

class Bench
{
public:
    Bench() { ASSERT_TRUE(m_dir.isValid()); }

    QString path(const QString &name) const { return m_dir.filePath(name); }

    TranscodeTask task(const QString &name, int exitCode, const QStringList &options = QStringList()) const
    {
        return TranscodeTask{QCoreApplication::applicationFilePath(),
                             QStringList{QStringLiteral("--transcode-child"), m_dir.path(), name, QString::number(exitCode)} + options,
                             output(name)};
    }
    TranscodeTask heldTask(const QString &name, int exitCode) const
    {
        return task(name, exitCode, {QStringLiteral("gate"), QStringLiteral("ignore-term")});
    }

    QString output(const QString &name) const { return path(name + QStringLiteral(".out")); }
    bool ready(const QString &name) const { return QFile::exists(path(name + QStringLiteral(".ready"))); }
    bool done(const QString &name) const { return QFile::exists(path(name + QStringLiteral(".done"))); }
    qint64 pid(const QString &name) const { return readFile(path(name + QStringLiteral(".ready"))).toLongLong(); }
    void openGate(const QString &name) const { ASSERT_TRUE(writeFile(path(name + QStringLiteral(".gate")), "open")); }
    QString log() const { return QString::fromUtf8(readFile(path(QStringLiteral("log")))).simplified(); }

    // The child ends by itself; the runner has not been told.
    void endUnnoticed(const QString &name) const
    {
        const qint64 child = pid(name);
        openGate(name);
        ASSERT_TRUE(blockUntil([&]() { return done(name) && !processRuns(child); }));
    }

private:
    QTemporaryDir m_dir;
};

// The same task with another output path. Two tasks of one batch need names of their own for their marker files.
TranscodeTask into(const QString &outputPath, TranscodeTask task)
{
    task.outputPath = outputPath;
    return task;
}

// Whether the runner takes A and a for two paths
#if defined(Q_OS_WIN) || defined(Q_OS_MACOS)
const bool kLetterCaseCounts = false;
#else
const bool kLetterCaseCounts = true;
#endif

struct Heard
{
    explicit Heard(TranscodeJobRunner &runner)
    {
        QObject::connect(&runner, &TranscodeJobRunner::taskCompleted, &context, [this](bool success) {
            completed.append(success ? QLatin1Char('+') : QLatin1Char('-'));
        });
        QObject::connect(&runner, &TranscodeJobRunner::progress, &context, [this](int done, int total) {
            progress.append(QStringLiteral("%1/%2 ").arg(done).arg(total));
        });
        QObject::connect(&runner, &TranscodeJobRunner::finished, &context, [this](const QStringList &o, const QStringList &e) {
            ++finished;
            outputs = o;
            errors = e;
        });
    }

    QString completed; // one character per taskCompleted: + or -
    QString progress;
    int finished = 0;
    QStringList outputs;
    QStringList errors;
    QObject context; // last member, so it goes first and nothing is heard after that
};

} // namespace

// --transcode-child <dir> <name> <exit code> [gate] [ignore-term]
int run_transcode_runner_child(const QStringList &arguments)
{
    if (arguments.size() < 3) return 90;
    const QDir dir(arguments.at(0));
    const QString name = arguments.at(1);
#ifndef Q_OS_WIN
    // On Windows no console child reacts to QProcess::terminate().
    if (arguments.contains(QStringLiteral("ignore-term"))) ::signal(SIGTERM, SIG_IGN);
#endif
    if (!appendLine(dir.filePath(QStringLiteral("log")), QStringLiteral("start-%1").arg(name))) return 91;
    if (!writeFile(dir.filePath(name + QStringLiteral(".ready")), QByteArray::number(QCoreApplication::applicationPid()))) return 92;
    if (arguments.contains(QStringLiteral("gate"))) {
        QElapsedTimer clock;
        clock.start();
        while (!QFile::exists(dir.filePath(name + QStringLiteral(".gate")))) {
            if (clock.elapsed() > kChildGuardMs || !dir.exists()) return kChildGaveUp;
            QThread::msleep(5);
        }
    }
    if (!appendLine(dir.filePath(QStringLiteral("log")), QStringLiteral("end-%1").arg(name))) return 93;
    if (!writeFile(dir.filePath(name + QStringLiteral(".done")), "done")) return 94;
    return arguments.at(2).toInt();
}

TEST(TranscodeRunner, R1_EventLoopRunsWhileAChildIsHeld)
{
    Bench bench;
    TranscodeJobRunner runner;
    Heard heard(runner);
    ASSERT_TRUE(runner.start({bench.heldTask(QStringLiteral("a"), 0)}));

    ASSERT_TRUE(pumpUntil([&]() { return bench.ready(QStringLiteral("a")); }));
    int ticks = 0;
    ASSERT_TRUE(pumpUntil([&]() { return ++ticks > 20; }));
    ASSERT_FALSE(bench.done(QStringLiteral("a"))); // all of that happened while the child was held
    ASSERT_TRUE(processRuns(bench.pid(QStringLiteral("a"))));
    ASSERT_TRUE(runner.isRunning());
    ASSERT_EQ(0, heard.finished);

    bench.openGate(QStringLiteral("a"));
    ASSERT_TRUE(pumpUntil([&]() { return heard.finished > 0; }));
    ASSERT_TRUE(heard.outputs == QStringList{bench.output(QStringLiteral("a"))});
    ASSERT_FALSE(runner.isRunning());
}

TEST(TranscodeRunner, R2_TasksRunInOrderAndAFailedOneIsNotAnOutput)
{
    Bench bench;
    TranscodeJobRunner runner;
    Heard heard(runner);
    ASSERT_TRUE(runner.start({bench.task(QStringLiteral("a"), 0), bench.heldTask(QStringLiteral("b"), 3), bench.task(QStringLiteral("c"), 0)}));

    ASSERT_TRUE(pumpUntil([&]() { return bench.ready(QStringLiteral("b")); }));
    pumpTurns(20);
    ASSERT_TRUE(bench.log() == QStringLiteral("start-a end-a start-b")); // c waits for b
    bench.openGate(QStringLiteral("b"));
    ASSERT_TRUE(pumpUntil([&]() { return heard.finished > 0; }));

    ASSERT_TRUE(bench.log() == QStringLiteral("start-a end-a start-b end-b start-c end-c"));
    ASSERT_TRUE((heard.outputs == QStringList{bench.output(QStringLiteral("a")), bench.output(QStringLiteral("c"))}));
    ASSERT_TRUE(runner.outputs() == heard.outputs);
    ASSERT_EQ(1, heard.errors.size());
    ASSERT_TRUE(heard.errors.at(0).contains(bench.output(QStringLiteral("b"))));
    ASSERT_TRUE(heard.completed == QStringLiteral("+-+"));
    ASSERT_TRUE(heard.progress == QStringLiteral("1/3 2/3 3/3 "));
    pumpTurns(20);
    ASSERT_EQ(1, heard.finished);
}

TEST(TranscodeRunner, R3_CancelEndsTheRunningTaskAndStartsNoOther)
{
    Bench bench;
    TranscodeJobRunner runner;
    Heard heard(runner);
    ASSERT_TRUE(runner.start({bench.task(QStringLiteral("a"), 0), bench.task(QStringLiteral("b"), 0, {QStringLiteral("gate")}),
                              bench.task(QStringLiteral("c"), 0)}));
    ASSERT_TRUE(pumpUntil([&]() { return bench.ready(QStringLiteral("b")); }));
    const qint64 child = bench.pid(QStringLiteral("b"));

    runner.cancel();
    runner.cancel(); // a second click changes nothing
    ASSERT_TRUE(pumpUntil([&]() { return heard.finished > 0; }));
    ASSERT_FALSE(processRuns(child));
    ASSERT_FALSE(bench.done(QStringLiteral("b")));
    ASSERT_TRUE(heard.outputs == QStringList{bench.output(QStringLiteral("a"))});
    ASSERT_TRUE(heard.completed == QStringLiteral("+-"));
    pumpTurns(20);
    ASSERT_EQ(1, heard.finished);
    ASSERT_FALSE(bench.ready(QStringLiteral("c")));
}

TEST(TranscodeRunner, R4_TheTimerKillsAChildThatIgnoresTerminate)
{
    Bench bench;
    TranscodeJobRunner runner;
    Heard heard(runner);
    ASSERT_TRUE(runner.start({bench.heldTask(QStringLiteral("a"), 0)}));
    ASSERT_TRUE(pumpUntil([&]() { return bench.ready(QStringLiteral("a")); }));
    const qint64 child = bench.pid(QStringLiteral("a"));

    runner.cancel();
    ASSERT_TRUE(processRuns(child)); // terminate alone did not end it
    ASSERT_TRUE(runner.isRunning()); // and the batch is not over before it ends
    ASSERT_TRUE(pumpUntil([&]() { return heard.finished > 0; }));
    ASSERT_FALSE(processRuns(child));
    ASSERT_FALSE(bench.done(QStringLiteral("a")));
    ASSERT_TRUE(heard.outputs.isEmpty());
    ASSERT_TRUE(heard.completed == QStringLiteral("-"));
}

TEST(TranscodeRunner, R4_CancelAndWaitEndsAChildThatIgnoresTerminate)
{
    Bench bench;
    TranscodeJobRunner runner;
    Heard heard(runner);
    ASSERT_TRUE(runner.start({bench.heldTask(QStringLiteral("a"), 0), bench.task(QStringLiteral("b"), 0)}));
    ASSERT_TRUE(pumpUntil([&]() { return bench.ready(QStringLiteral("a")); }));
    const qint64 child = bench.pid(QStringLiteral("a"));

    ASSERT_TRUE(runner.cancelAndWait(20000)); // no event loop runs here, so no timer can fire
    ASSERT_FALSE(processRuns(child));
    ASSERT_FALSE(bench.done(QStringLiteral("a")));
    ASSERT_FALSE(runner.isRunning());
    ASSERT_EQ(1, heard.finished);
    ASSERT_TRUE(heard.outputs.isEmpty());
    ASSERT_TRUE(heard.completed == QStringLiteral("-"));
    pumpTurns(20);
    ASSERT_EQ(1, heard.finished);
    ASSERT_FALSE(bench.ready(QStringLiteral("b")));
}

// Adversary ab3e38b2 A1: whatever cancel() itself used up comes off the bound. The first wait (the collecting one, 0 ms) uses
// up most or all of it here; the test reads how long the waits after it are asked to be, so it does not time anything.
TEST(TranscodeRunner, R4_EveryWaitFitsInWhatIsLeftOfTheBound)
{
    class SlowCancel : public TranscodeJobRunner
    {
    public:
        int useUpMs = 0;
        QList<int> asked;

    protected:
        void waitForChild(int timeoutMs) override
        {
            asked.append(timeoutMs);
            if (asked.size() == 1) {
                const QDeadlineTimer until(useUpMs);
                blockUntil([&]() { return until.hasExpired(); });
            }
            TranscodeJobRunner::waitForChild(timeoutMs);
        }
    };

    const int boundMs = 2000;
    for (const int useUpMs : {1800, 2100}) {
        Bench bench;
        SlowCancel runner;
        Heard heard(runner);
        ASSERT_TRUE(runner.start({bench.heldTask(QStringLiteral("a"), 0)}));
        ASSERT_TRUE(pumpUntil([&]() { return bench.ready(QStringLiteral("a")); }));
        runner.useUpMs = useUpMs;
        runner.cancelAndWait(boundMs);
        ASSERT_TRUE(runner.asked.size() >= 2);
        ASSERT_EQ(0, runner.asked.at(0));
        for (const int askedMs : runner.asked) ASSERT_TRUE(askedMs <= qMax(0, boundMs - useUpMs));

        ASSERT_TRUE(pumpUntil([&]() { return heard.finished > 0; })); // the kill timer covers what the bound did not
        ASSERT_FALSE(processRuns(bench.pid(QStringLiteral("a"))));
        ASSERT_TRUE(heard.completed == QStringLiteral("-"));
    }
}

// A task that was still running when it was cancelled is not an output, whatever it returns afterwards.
TEST(TranscodeRunner, R5_AChildThatEndsAfterTheCancelIsNotAnOutput)
{
    Bench bench;
    TranscodeJobRunner runner;
    Heard heard(runner);
    ASSERT_TRUE(runner.start({bench.heldTask(QStringLiteral("a"), 0)}));
    ASSERT_TRUE(pumpUntil([&]() { return bench.ready(QStringLiteral("a")); }));

    ASSERT_FALSE(runner.cancelAndWait(0));
    ASSERT_TRUE(runner.isRunning());
    ASSERT_TRUE(heard.completed.isEmpty()); // nothing is said about a task that still runs
    ASSERT_EQ(0, heard.finished);

    bench.endUnnoticed(QStringLiteral("a")); // exit code 0
    ASSERT_TRUE(runner.cancelAndWait(2000));
    ASSERT_TRUE(heard.completed == QStringLiteral("-"));
    ASSERT_EQ(1, heard.finished);
    ASSERT_TRUE(heard.outputs.isEmpty());
    ASSERT_EQ(1, heard.errors.size());
    ASSERT_TRUE(runner.outputs().isEmpty());
    pumpTurns(20);
    ASSERT_EQ(1, heard.finished);
}

// The other side of R5: the child had ended before the cancel, only nobody had looked yet.
TEST(TranscodeRunner, R5_AChildThatEndedBeforeTheCancelKeepsItsRealResult)
{
    for (const int exitCode : {0, 4}) {
        for (const bool wait : {false, true}) {
            Bench bench;
            TranscodeJobRunner runner;
            Heard heard(runner);
            ASSERT_TRUE(runner.start({bench.heldTask(QStringLiteral("a"), exitCode), bench.task(QStringLiteral("b"), 0)}));
            ASSERT_TRUE(pumpUntil([&]() { return bench.ready(QStringLiteral("a")); }));
            bench.endUnnoticed(QStringLiteral("a"));

            if (wait) {
                ASSERT_TRUE(runner.cancelAndWait(0));
            } else {
                runner.cancel();
                ASSERT_TRUE(pumpUntil([&]() { return heard.finished > 0; }));
            }
            ASSERT_TRUE(heard.completed == (exitCode == 0 ? QStringLiteral("+") : QStringLiteral("-")));
            ASSERT_TRUE(heard.outputs == (exitCode == 0 ? QStringList{bench.output(QStringLiteral("a"))} : QStringList()));
            ASSERT_EQ(1, heard.finished);
            pumpTurns(20);
            ASSERT_EQ(1, heard.finished);
            ASSERT_FALSE(bench.ready(QStringLiteral("b")));
        }
    }
}

TEST(TranscodeRunner, R6_APathGivenTwiceIsListedOnce)
{
    Bench bench;
    TranscodeJobRunner runner;
    Heard heard(runner);
    TranscodeTask second = bench.task(QStringLiteral("b"), 0);
    second.outputPath = bench.output(QStringLiteral("a"));
    ASSERT_TRUE(runner.start({bench.task(QStringLiteral("a"), 0), second}));
    ASSERT_TRUE(pumpUntil([&]() { return heard.finished > 0; }));
    ASSERT_TRUE(bench.log() == QStringLiteral("start-a end-a start-b end-b"));
    ASSERT_TRUE(heard.outputs == QStringList{bench.output(QStringLiteral("a"))});
    ASSERT_TRUE(heard.completed == QStringLiteral("++"));
}

// Adversary 3f46d3ef A1: two clips with the same target name. The second process writes over the file of the first, so when it
// does not end well the path is no output any more, and it is none while that process still runs.
TEST(TranscodeRunner, R6_AProcessThatFailsOnAnEarlierOutputTakesItBack)
{
    const auto samePath = [](const Bench &bench, TranscodeTask task) {
        task.outputPath = bench.output(QStringLiteral("a"));
        return task;
    };
    const auto startPair = [&](const Bench &bench, TranscodeJobRunner &runner, int secondExit) {
        ASSERT_TRUE(runner.start({bench.task(QStringLiteral("a"), 0), bench.task(QStringLiteral("k"), 0),
                                  samePath(bench, bench.heldTask(QStringLiteral("b"), secondExit))}));
        ASSERT_TRUE(pumpUntil([&]() { return bench.ready(QStringLiteral("b")); }));
        ASSERT_TRUE(runner.outputs() == QStringList{bench.output(QStringLiteral("k"))}); // what a close that times out imports
    };
    {
        Bench bench;
        TranscodeJobRunner runner;
        Heard heard(runner);
        startPair(bench, runner, 0);
        ASSERT_TRUE(runner.cancelAndWait(20000));
        ASSERT_TRUE(heard.outputs == QStringList{bench.output(QStringLiteral("k"))});
        ASSERT_TRUE(heard.completed == QStringLiteral("++-"));
    }
    {
        Bench bench;
        TranscodeJobRunner runner;
        Heard heard(runner);
        startPair(bench, runner, 3);
        bench.openGate(QStringLiteral("b"));
        ASSERT_TRUE(pumpUntil([&]() { return heard.finished > 0; }));
        ASSERT_TRUE(heard.outputs == QStringList{bench.output(QStringLiteral("k"))});
    }
    {
        // written again by a process that ends well, and a program that never ran wrote nothing
        Bench bench;
        TranscodeJobRunner runner;
        Heard heard(runner);
        ASSERT_TRUE(runner.start({bench.task(QStringLiteral("a"), 0), samePath(bench, bench.task(QStringLiteral("b"), 3)),
                                  samePath(bench, bench.task(QStringLiteral("c"), 0)),
                                  TranscodeTask{bench.path(QStringLiteral("no-such-program")), {}, bench.output(QStringLiteral("a"))}}));
        ASSERT_TRUE(pumpUntil([&]() { return heard.finished > 0; }));
        ASSERT_TRUE(heard.outputs == QStringList{bench.output(QStringLiteral("a"))});
        ASSERT_TRUE(heard.completed == QStringLiteral("+-+-"));
    }
}

// Adversary 48b4bdce A3: a path that succeeds again keeps the place of its first success.
TEST(TranscodeRunner, R6_ASecondSuccessKeepsThePlaceInTheOrder)
{
    Bench bench;
    TranscodeJobRunner runner;
    Heard heard(runner);
    ASSERT_TRUE(runner.start({bench.task(QStringLiteral("one"), 0), bench.task(QStringLiteral("two"), 0),
                              into(bench.output(QStringLiteral("one")), bench.task(QStringLiteral("again"), 0))}));
    ASSERT_TRUE(pumpUntil([&]() { return heard.finished > 0; }));
    ASSERT_TRUE(heard.completed == QStringLiteral("+++"));
    ASSERT_TRUE((heard.outputs == QStringList{bench.output(QStringLiteral("one")), bench.output(QStringLiteral("two"))}));
}

TEST(TranscodeRunner, R6_ALaterFailureTakesThePathOffTheList)
{
    Bench bench;
    TranscodeJobRunner runner;
    Heard heard(runner);
    ASSERT_TRUE(runner.start({bench.task(QStringLiteral("one"), 0), bench.task(QStringLiteral("two"), 0),
                              into(bench.output(QStringLiteral("one")), bench.task(QStringLiteral("again"), 1))}));
    ASSERT_TRUE(pumpUntil([&]() { return heard.finished > 0; }));
    ASSERT_TRUE(heard.completed == QStringLiteral("++-"));
    ASSERT_TRUE(heard.outputs == QStringList{bench.output(QStringLiteral("two"))});
}

// A path that left the list has no place to keep: its next success goes to the end.
TEST(TranscodeRunner, R6_ASuccessAfterAFailureGoesToTheEnd)
{
    Bench bench;
    TranscodeJobRunner runner;
    Heard heard(runner);
    ASSERT_TRUE(runner.start({bench.task(QStringLiteral("one"), 0), bench.task(QStringLiteral("two"), 0),
                              into(bench.output(QStringLiteral("one")), bench.task(QStringLiteral("again"), 1)),
                              into(bench.output(QStringLiteral("one")), bench.task(QStringLiteral("third"), 0))}));
    ASSERT_TRUE(pumpUntil([&]() { return heard.finished > 0; }));
    ASSERT_TRUE(heard.completed == QStringLiteral("++-+"));
    ASSERT_TRUE((heard.outputs == QStringList{bench.output(QStringLiteral("two")), bench.output(QStringLiteral("one"))}));
}

// Adversary 48b4bdce A2: A and a are one file on Windows, so what the second process leaves there is what the first path names.
TEST(TranscodeRunner, R6_ACancelledTaskTakesBackTheOtherSpellingOfItsPath)
{
    Bench bench;
    TranscodeJobRunner runner;
    Heard heard(runner);
    const QString upper = bench.output(QStringLiteral("A"));
    const QString lower = bench.output(QStringLiteral("a"));
    const QStringList expected = kLetterCaseCounts ? QStringList{upper} : QStringList();
    ASSERT_TRUE(runner.start({into(upper, bench.task(QStringLiteral("first"), 0)), into(lower, bench.heldTask(QStringLiteral("second"), 0))}));
    ASSERT_TRUE(pumpUntil([&]() { return bench.ready(QStringLiteral("second")); }));
    const QStringList whileItRuns = runner.outputs(); // what a close that times out imports
    ASSERT_TRUE(runner.cancelAndWait(20000));
    ASSERT_TRUE(heard.completed == QStringLiteral("+-"));
    ASSERT_TRUE(heard.outputs == expected);
    ASSERT_TRUE(whileItRuns == expected);
}

TEST(TranscodeRunner, R6_TwoSpellingsOfOnePathAreListedOnceWithTheFirst)
{
    Bench bench;
    TranscodeJobRunner runner;
    Heard heard(runner);
    const QString upper = bench.output(QStringLiteral("A"));
    const QString lower = bench.output(QStringLiteral("a"));
    ASSERT_TRUE(runner.start({into(upper, bench.task(QStringLiteral("first"), 0)), into(lower, bench.task(QStringLiteral("second"), 0))}));
    ASSERT_TRUE(pumpUntil([&]() { return heard.finished > 0; }));
    ASSERT_TRUE(heard.completed == QStringLiteral("++"));
    ASSERT_TRUE(heard.outputs == (kLetterCaseCounts ? QStringList{upper, lower} : QStringList{upper}));
}

TEST(TranscodeRunner, R6_AProgramThatNeverRanTakesNothingBack)
{
    Bench bench;
    TranscodeJobRunner runner;
    Heard heard(runner);
    const QString upper = bench.output(QStringLiteral("A"));
    const TranscodeTask missing{bench.path(QStringLiteral("no-such-program")), {}, bench.output(QStringLiteral("a"))};
    ASSERT_TRUE(runner.start({into(upper, bench.task(QStringLiteral("first"), 0)), missing}));
    ASSERT_TRUE(pumpUntil([&]() { return heard.finished > 0; }));
    ASSERT_TRUE(heard.completed == QStringLiteral("+-"));
    ASSERT_TRUE(heard.outputs == QStringList{upper});
}

TEST(TranscodeRunner, R7_AMissingProgramIsOneErrorAndTheNextTaskRuns)
{
    Bench bench;
    TranscodeJobRunner runner;
    Heard heard(runner);
    const TranscodeTask missing{bench.path(QStringLiteral("no-such-program")), {}, bench.output(QStringLiteral("missing"))};
    ASSERT_TRUE(runner.start({missing, bench.task(QStringLiteral("b"), 0)}));
    ASSERT_TRUE(pumpUntil([&]() { return heard.finished > 0; }));
    ASSERT_EQ(1, heard.errors.size());
    ASSERT_TRUE(heard.errors.at(0).contains(bench.output(QStringLiteral("missing"))));
    ASSERT_TRUE(heard.outputs == QStringList{bench.output(QStringLiteral("b"))});
    ASSERT_TRUE(heard.completed == QStringLiteral("-+"));
    pumpTurns(20);
    ASSERT_EQ(1, heard.finished);
}

TEST(TranscodeRunner, R8_DestroyedWhileAChildRunsLeavesNoChildAndNoSignal)
{
    Bench bench;
    TranscodeJobRunner *runner = new TranscodeJobRunner;
    Heard heard(*runner);
    const bool started = runner->start({bench.heldTask(QStringLiteral("a"), 0), bench.task(QStringLiteral("b"), 0)});
    const bool ready = pumpUntil([&]() { return bench.ready(QStringLiteral("a")); });
    const bool ranAtDestruction = ready && processRuns(bench.pid(QStringLiteral("a")));
    delete runner;
    ASSERT_TRUE(started);
    ASSERT_TRUE(ranAtDestruction);
    ASSERT_FALSE(processRuns(bench.pid(QStringLiteral("a"))));
    ASSERT_FALSE(bench.done(QStringLiteral("a")));
    pumpTurns(20);
    ASSERT_TRUE(heard.completed.isEmpty());
    ASSERT_EQ(0, heard.finished);
    ASSERT_FALSE(bench.ready(QStringLiteral("b")));
}

// Adversary 3f46d3ef A4: closing the dialog waits, then the dialog is destroyed. A child that was killed and is still there
// after the first wait is not waited for a second time.
TEST(TranscodeRunner, R8_TheDestructorDoesNotWaitAgainForAKilledChild)
{
    class StuckChild : public TranscodeJobRunner
    {
    public:
        using TranscodeJobRunner::destructorWaits;

    protected:
        void waitForChild(int) override {} // as if the system did not let go of it
    };

    Bench bench;
    StuckChild *runner = new StuckChild;
    Heard heard(*runner);
    ASSERT_TRUE(runner->start({bench.heldTask(QStringLiteral("a"), 0)}));
    ASSERT_TRUE(pumpUntil([&]() { return bench.ready(QStringLiteral("a")); }));
    const qint64 child = bench.pid(QStringLiteral("a"));
    ASSERT_TRUE(runner->destructorWaits());
    ASSERT_FALSE(runner->cancelAndWait(2000));
    const bool waitsAgain = runner->destructorWaits();
    delete runner;
    ASSERT_FALSE(waitsAgain);
    ASSERT_TRUE(pumpUntil([&]() { return !processRuns(child); }));
    pumpTurns(20);
    ASSERT_TRUE(heard.completed.isEmpty());
    ASSERT_EQ(0, heard.finished);
}

TEST(TranscodeRunner, R8_AListenerMayDestroyTheRunner)
{
    for (const bool onFinished : {false, true}) {
        for (const bool insideCancelAndWait : {false, true}) {
            Bench bench;
            TranscodeJobRunner *runner = new TranscodeJobRunner;
            QObject context;
            int calls = 0;
            const auto destroy = [&]() {
                ++calls;
                delete runner;
                runner = nullptr;
            };
            if (onFinished) QObject::connect(runner, &TranscodeJobRunner::finished, &context, destroy);
            else QObject::connect(runner, &TranscodeJobRunner::taskCompleted, &context, destroy);
            ASSERT_TRUE(runner->start({bench.heldTask(QStringLiteral("a"), 0)}));
            ASSERT_TRUE(pumpUntil([&]() { return bench.ready(QStringLiteral("a")); }));
            const qint64 child = bench.pid(QStringLiteral("a"));
            if (insideCancelAndWait) {
                ASSERT_TRUE(runner->cancelAndWait(20000));
            } else {
                bench.openGate(QStringLiteral("a"));
                ASSERT_TRUE(pumpUntil([&]() { return calls > 0; }));
            }
            pumpTurns(20);
            ASSERT_EQ(1, calls);
            ASSERT_TRUE(runner == nullptr);
            ASSERT_FALSE(processRuns(child));
        }
    }
}

TEST(TranscodeRunner, R9_AListenerOfFinishedStartsTheNextBatch)
{
    for (const bool insideCancelAndWait : {false, true}) {
        Bench bench;
        TranscodeJobRunner runner;
        bool restarted = false;
        int calls = 0;
        QList<QStringList> payloads; // heard by a listener that comes after the one that restarts
        QObject context;
        QObject::connect(&runner, &TranscodeJobRunner::finished, &context, [&]() {
            if (++calls == 1) restarted = runner.start({bench.task(QStringLiteral("c"), 0)});
        });
        QObject::connect(&runner, &TranscodeJobRunner::finished, &context, [&](const QStringList &outputs, const QStringList &errors) {
            payloads.append(outputs + QStringList{QString::number(errors.size())});
        });

        ASSERT_TRUE(runner.start({bench.task(QStringLiteral("a"), 0), bench.heldTask(QStringLiteral("b"), 5)}));
        ASSERT_TRUE(pumpUntil([&]() { return bench.ready(QStringLiteral("b")); }));
        ASSERT_FALSE(runner.start({bench.task(QStringLiteral("x"), 0)})); // refused: a batch runs
        if (insideCancelAndWait) {
            ASSERT_TRUE(runner.cancelAndWait(20000));
            ASSERT_TRUE(runner.isRunning()); // the new batch, untouched by the cancel of the old one
        } else {
            bench.openGate(QStringLiteral("b"));
        }
        ASSERT_TRUE(pumpUntil([&]() { return payloads.size() > 1; }));
        pumpTurns(20);
        ASSERT_TRUE(restarted);
        ASSERT_EQ(2, payloads.size());
        ASSERT_TRUE((payloads.at(0) == QStringList{bench.output(QStringLiteral("a")), QStringLiteral("1")}));
        ASSERT_TRUE((payloads.at(1) == QStringList{bench.output(QStringLiteral("c")), QStringLiteral("0")}));
        ASSERT_FALSE(bench.ready(QStringLiteral("x")));
    }
}

TEST(TranscodeRunner, CancelBeforeTheFirstChildFinishesOnceWithoutAChild)
{
    for (const bool wait : {false, true}) {
        Bench bench;
        TranscodeJobRunner runner;
        Heard heard(runner);
        ASSERT_TRUE(runner.start({bench.task(QStringLiteral("a"), 0)}));
        ASSERT_EQ(0, heard.finished); // start() itself emits nothing
        if (wait) {
            ASSERT_TRUE(runner.cancelAndWait(0));
        } else {
            runner.cancel();
        }
        ASSERT_TRUE(pumpUntil([&]() { return heard.finished > 0; }));
        pumpTurns(20);
        ASSERT_EQ(1, heard.finished);
        ASSERT_TRUE(heard.completed.isEmpty());
        ASSERT_FALSE(bench.ready(QStringLiteral("a")));
    }
}

TEST(TranscodeRunner, R10_TheDialogUsesTheRunnerAndNoBlockingCall)
{
    const auto source = [](const QString &relativePath) {
        QFile file(repo_file_path(relativePath));
        ASSERT_TRUE(file.open(QIODevice::ReadOnly | QIODevice::Text));
        return QString::fromUtf8(file.readAll());
    };
    const QString dialog = source(QStringLiteral("platform/qt/TranscodeDialog.cpp"));
    const QString header = source(QStringLiteral("platform/qt/TranscodeDialog.h"));

    ASSERT_FALSE(dialog.contains(QRegularExpression(QStringLiteral("waitForFinished\\s*\\("))));
    ASSERT_FALSE(dialog.contains(QRegularExpression(QStringLiteral("\\bexecute\\s*\\("))));
    ASSERT_FALSE(dialog.contains(QStringLiteral("QProcess")));

    ASSERT_TRUE(header.contains(QStringLiteral("TranscodeJobRunner m_runner;")));
    ASSERT_TRUE(dialog.contains(QStringLiteral("m_runner.start( tasks );")));
    ASSERT_TRUE(dialog.contains(QStringLiteral("connect( &m_runner, &TranscodeJobRunner::finished,")));
    // closing the dialog is the user's Cancel
    const int reject = dialog.indexOf(QStringLiteral("void TranscodeDialog::reject()"));
    ASSERT_TRUE(reject >= 0);
    const int cancel = dialog.indexOf(QStringLiteral("m_runner.cancelAndWait("), reject);
    ASSERT_TRUE(cancel > reject);
    ASSERT_TRUE(dialog.indexOf(QStringLiteral("QDialog::reject();"), cancel) > cancel);
}
