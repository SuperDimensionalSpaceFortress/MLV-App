// HDR-CLIP-PROBE-ROW-HANGS-AT-PROCESS-END-1: this program ends although a thread is still leaving (see finishProcess in test_main.cpp).
//
// The fault: ExitProcess ends every other thread where it stands and then runs the unload code of the libraries. libgomp's calls
// pthread_key_delete, which waits for two locks of winpthreads. A thread that is leaving holds one of them while its key destructors
// run, so a thread that is ended there never gives it back, and the process stays for ever with one thread and no processor time.
//
// The rows force that order: a child process of this program ends while one of its threads is inside a key destructor that never returns.
#include "../common/minitest.h"

#include <QtGlobal>

#ifdef Q_OS_WIN

#include <QByteArray>
#include <QCoreApplication>
#include <QElapsedTimer>
#include <QProcess>
#include <QProcessEnvironment>

#include <pthread.h>
#include <windows.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace
{

const char kChildOption[] = "--process-end-test-child";   // followed by the mode, and nothing else on the command line
const char kAsMain[] = "as main";         // the child ends as main() does
const char kPlainExit[] = "plain exit";   // the child calls exit(), as main() did before the repair
const int kChildExit = 47;
const int kNoLeavingThread = 48;
const int kStartLimitMs = 60000;          // only a failing row reaches it
const int kPlainExitWaitMs = 2000;        // the control row waits this long for an end that must not come

const char kLeaving[] = "[PROCESS-END] a thread is leaving";
const char kBuffered[] = "[PROCESS-END] last line of main, still in the buffer";
const char kAtExit[] = "[PROCESS-END] atexit function";
const char kStaticObject[] = "[PROCESS-END] static object destroyed";

bool g_isChild = false;

// Past the buffer of stdout, so the parent sees the line even if the process stays.
void writeNow(const char *line)
{
    const HANDLE out = GetStdHandle(STD_OUTPUT_HANDLE);
    DWORD written = 0;
    WriteFile(out, line, static_cast<DWORD>(std::strlen(line)), &written, nullptr);
    WriteFile(out, "\r\n", 2, &written, nullptr);
}

// Built before main(), so the end of the process must still reach its destructor.
struct StaticWitness
{
    ~StaticWitness() { if (g_isChild) writeNow(kStaticObject); }
} g_witness;

HANDLE g_leaving = nullptr;
pthread_key_t g_key;

// Starts a thread that is inside its key destructor when this returns true, and stays there.
bool startLeavingThread()
{
    g_leaving = CreateEventA(nullptr, TRUE, FALSE, nullptr);
    if (!g_leaving) return false;
    if (pthread_key_create(&g_key, [](void *) { SetEvent(g_leaving); Sleep(INFINITE); }) != 0) return false;
    pthread_t thread;
    const auto body = [](void *) -> void * { pthread_setspecific(g_key, &g_key); return nullptr; };
    if (pthread_create(&thread, nullptr, body, nullptr) != 0) return false;
    return WaitForSingleObject(g_leaving, kStartLimitMs) == WAIT_OBJECT_0;
}

struct ChildRun
{
    bool reached = false;   // the child wrote the awaited line within kStartLimitMs
    bool ended = false;     // it ended by itself within the limit after that
    bool removed = true;    // it is gone, by itself or by kill()
    int code = -1;
    QByteArray text;
};

ChildRun runChild(const char *mode, const char *awaited, int limitMs)
{
    QProcess child;
    child.setProcessChannelMode(QProcess::MergedChannels);
    QElapsedTimer clock;
    clock.start();
    child.start(QCoreApplication::applicationFilePath(), { QString::fromLatin1(kChildOption), QString::fromLatin1(mode) });
    ChildRun run;
    bool running = true;
    while (!run.reached && running && clock.elapsed() < kStartLimitMs)
    {
        running = child.state() != QProcess::NotRunning;   // asked before the read: what a child wrote before its end is still read
        child.waitForReadyRead(200);
        run.text += child.readAll();
        run.reached = run.text.contains(awaited) && clock.elapsed() < kStartLimitMs;
    }
    run.ended = child.state() == QProcess::NotRunning || child.waitForFinished(limitMs);
    if (!run.ended)
    {
        child.kill();
        run.removed = child.waitForFinished();
    }
    else if (child.exitStatus() == QProcess::NormalExit) run.code = child.exitCode();
    run.text += child.readAll();
    return run;
}

} // namespace

// The exit code when this process is the child of a row below, else -1. The whole argument list decides and no environment variable does:
// an ordinary run, which selects rows or has no arguments, is never such a child.
int processEndTestChild(int argc, char **argv)
{
    if (argc != 3 || std::strcmp(argv[1], kChildOption) != 0) return -1;
    const bool plainExit = std::strcmp(argv[2], kPlainExit) == 0;
    if (!plainExit && std::strcmp(argv[2], kAsMain) != 0) return -1;
    g_isChild = true;
    std::atexit([] { writeNow(kAtExit); });
    if (!startLeavingThread()) return kNoLeavingThread;
    writeNow(kLeaving);
    std::printf("%s\n", kBuffered);   // the end of the process has to write it
    if (plainExit) std::exit(kChildExit);
    return kChildExit;
}

TEST(ProcessEnd, AThreadThatIsStillLeavingDoesNotHoldTheProcess)
{
    const ChildRun run = runChild(kAsMain, kLeaving, kStartLimitMs);
    std::printf("%s", run.text.constData());
    ASSERT_TRUE(run.removed);
    ASSERT_TRUE(run.reached);
    ASSERT_TRUE(run.ended);
    ASSERT_EQ(kChildExit, run.code);
    // Nothing that a process does at its end is lost: atexit functions run, then static destructors, and the buffer is written last.
    const int atExit = int(run.text.indexOf(kAtExit));
    const int staticObject = int(run.text.indexOf(kStaticObject));
    const int buffered = int(run.text.indexOf(kBuffered));
    ASSERT_TRUE(atExit >= 0);
    ASSERT_TRUE(staticObject > atExit);
    ASSERT_TRUE(buffered > staticObject);
}

// Without the repair the same child stays, after the last code of this program has run. When this row goes red the libraries have
// changed and the repair may not be needed any more.
TEST(ProcessEnd, ControlAPlainExitStaysBehindThatThread)
{
    const ChildRun run = runChild(kPlainExit, kStaticObject, kPlainExitWaitMs);
    ASSERT_TRUE(run.removed);
    ASSERT_TRUE(run.reached);
    ASSERT_FALSE(run.ended);
}

// Adversary 6229ba6a A1: a run that selects rows runs them, whatever it inherited and whatever else is on its command line.
TEST(ProcessEnd, AnOrdinaryRunIsNeverTheChildOfARow)
{
    const QString row = QStringLiteral("HdrClipProbe.Control_OneFrameIsNotHdrAndIsNotRendered");
    const QStringList select{ QStringLiteral("--gtest_filter=") + row };
    const QStringList mixed{ QStringLiteral("--process-end-test-child"), QString::fromLatin1(kPlainExit) };
    const char *const inherited[] = { kAsMain, kPlainExit };
    const QStringList arguments[] = { select, mixed + select };
    for (int i = 0; i < 2; ++i)
    {
        QProcessEnvironment environment = QProcessEnvironment::systemEnvironment();
        environment.insert(QStringLiteral("MLVAPP_PROCESS_END_TEST_CHILD"), QString::fromLatin1(inherited[i]));
        QProcess run;
        run.setProcessEnvironment(environment);
        run.setProcessChannelMode(QProcess::MergedChannels);
        run.start(QCoreApplication::applicationFilePath(), arguments[i]);
        const bool ended = run.waitForFinished(kStartLimitMs);
        if (!ended)
        {
            run.kill();
            run.waitForFinished();
        }
        const QByteArray text = run.readAll();
        if (!ended || run.exitCode() != 0) std::printf("%s", text.constData());
        ASSERT_TRUE(ended);
        ASSERT_EQ(0, run.exitCode());
        ASSERT_TRUE(text.contains("[PASS] " + row.toLatin1()));
    }
}

#else

int processEndTestChild(int, char **) { return -1; }

#endif // Q_OS_WIN
