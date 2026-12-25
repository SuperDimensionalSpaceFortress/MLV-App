// CLIP-OPEN-CACHE-THREAD-HANG-1: opening a clip could hang or crash. add_mlv_cache_thread started a cache thread and then called
// pthread_detach on it. When that thread's function had already ended, winpthreads put its thread record back in the pool while the
// thread was still leaving, so the next thread got the same record and two live threads shared it.
//
// The seam is in this program only: pipeline_tests.pro links with --wrap=pthread_create (and two attribute calls), so
// add_mlv_cache_thread's own create call comes through here. The wrap keeps the starter inside that call until the new thread is in
// its fiber-local-storage callback, which Windows runs at the start of thread exit. Events hold both threads there, never a delay.
#include "../common/minitest.h"
#include "../../src/mlv_include.h"

#include <QtGlobal>

#ifdef Q_OS_WIN

#include <QByteArray>
#include <QCoreApplication>
#include <QElapsedTimer>
#include <QProcess>
#include <QProcessEnvironment>
#include <QStringList>

#include <pthread.h>
#include <windows.h>

#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <string>

extern "C" int __real_pthread_create(pthread_t *, const pthread_attr_t *, void * (*)(void *), void *);
extern "C" int __real_pthread_attr_init(pthread_attr_t *);
extern "C" int __real_pthread_attr_setdetachstate(pthread_attr_t *, int);

namespace
{
constexpr DWORD kWaitMs = 5000;       // upper limit of one wait; only a failing row reaches it
constexpr int kProcessMs = 30000;     // upper limit of a fresh process, counted from before its start; ending it may take kWaitMs more
constexpr int kMaxNextThreads = 64;   // the record comes back within the pool of a fresh process
const char kChildVariable[] = "MLVAPP_CACHE_THREAD_DETACH_CHILD";

// Exit codes of a fresh process.
enum Verdict { Shared = 40, Separate = 41, SeamFailed = 42 };

struct LeavingThread
{
    DWORD fls = FLS_OUT_OF_INDEXES;
    HANDLE leaving = CreateEventW(nullptr, TRUE, FALSE, nullptr);   // its function has ended, the thread has not
    HANDLE look = CreateEventW(nullptr, TRUE, FALSE, nullptr);      // the next thread has the record
    HANDLE looked = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    void * (*body)(void *) = nullptr;
    void * argument = nullptr;
    void * record = nullptr;           // an address inside the thread record it started with
    pthread_t id_while_leaving = 0;    // pthread_self() of this thread once the next thread has the record
    bool held = false;
};

struct NextThread
{
    HANDLE ready = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    void * record = nullptr;
    pthread_t id = 0;
};

enum FailingCall { NoCall, AttrInit, AttrSetDetached, Create };

std::atomic<LeavingThread *> g_hold_next{ nullptr };
std::atomic<int> g_failing_call{ NoCall };
std::atomic<int> g_started{ 0 };       // threads that were started while a call was set to fail

void WINAPI onLeave(void * value)
{
    LeavingThread * thread = static_cast<LeavingThread *>(value);
    if (!thread) return;
    SetEvent(thread->leaving);
    if (WaitForSingleObject(thread->look, kWaitMs) != WAIT_OBJECT_0) return;
    thread->id_while_leaving = pthread_self();
    SetEvent(thread->looked);
    Sleep(INFINITE);   // stays alive until endProcess, which the waits of the main thread always reach
}

void * leavingBody(void * opaque)
{
    LeavingThread * thread = static_cast<LeavingThread *>(opaque);
    thread->record = pthread_getclean();
    FlsSetValue(thread->fls, thread);
    return thread->body(thread->argument);
}

void * nextBody(void * opaque)
{
    NextThread * thread = static_cast<NextThread *>(opaque);
    thread->record = pthread_getclean();
    thread->id = pthread_self();
    SetEvent(thread->ready);
    Sleep(INFINITE);   // stays alive until endProcess
    return nullptr;
}

[[noreturn]] void endProcess(Verdict verdict, const std::string & text)
{
    std::fprintf(stdout, "[CACHE-THREAD-DETACH] %s\n", text.c_str());
    std::fflush(stdout);
    TerminateProcess(GetCurrentProcess(), static_cast<UINT>(verdict));   // the shared record is broken: nothing else may run
    Sleep(INFINITE);
    std::abort();
}

// Runs start(), which must create one thread, and reports whether that thread still used its record after the next thread got it.
template <typename Start>
[[noreturn]] void reportSharedRecord(Start start)
{
    LeavingThread leaving;
    leaving.fls = FlsAlloc(onLeave);
    if (leaving.fls == FLS_OUT_OF_INDEXES) endProcess(SeamFailed, "no fiber-local-storage slot");
    g_hold_next = &leaving;
    start();
    if (g_hold_next.exchange(nullptr)) endProcess(SeamFailed, "no thread was created through the wrap");
    if (!leaving.held) endProcess(SeamFailed, "the thread did not reach its exit within the limit");

    static NextThread next[kMaxNextThreads];
    pthread_attr_t detached;
    pthread_attr_init(&detached);
    pthread_attr_setdetachstate(&detached, PTHREAD_CREATE_DETACHED);
    int last = -1;
    for (int i = 0; i < kMaxNextThreads && last < 0; ++i)
    {
        pthread_t ignored;
        if (pthread_create(&ignored, &detached, nextBody, &next[i]) != 0) endProcess(SeamFailed, "the next thread did not start");
        if (WaitForSingleObject(next[i].ready, kWaitMs) != WAIT_OBJECT_0) endProcess(SeamFailed, "the next thread did not run within the limit");
        if (next[i].record == leaving.record) last = i;
    }
    if (last < 0) endProcess(SeamFailed, "no next thread got the record of the leaving thread");

    SetEvent(leaving.look);
    if (WaitForSingleObject(leaving.looked, kWaitMs) != WAIT_OBJECT_0) endProcess(SeamFailed, "the leaving thread did not answer within the limit");
    // Created detached, the leaving thread has given its record back itself, and pthread_self() gives it a new one.
    if (leaving.id_while_leaving == 0) endProcess(SeamFailed, "the leaving thread has no thread id");
    const bool shared = leaving.id_while_leaving == next[last].id;
    endProcess(shared ? Shared : Separate,
               "next_threads=" + std::to_string(last + 1)
                   + " leaving_thread_id=" + std::to_string(static_cast<unsigned long long>(leaving.id_while_leaving))
                   + " next_thread_id=" + std::to_string(static_cast<unsigned long long>(next[last].id))
                   + " shared=" + (shared ? "1" : "0"));
}

const char kRecordRow[] = "CacheThreadDetach.ALeavingCacheThreadNeverSharesItsRecordWithTheNextThread";
const char kControlRow[] = "CacheThreadDetach.ControlAPlainThreadDetachedAfterItsStartSharesItsRecord";

// The variable names the row, so an inherited value of another kind does not turn the test program itself into a fresh process.
bool isFreshProcess(const char * row) { return qgetenv(kChildVariable) == row; }

// What is left of the limit of a fresh process, elapsed ms after the moment before its start.
int leftOfProcessLimit(qint64 elapsed) { return elapsed < kProcessMs ? static_cast<int>(kProcessMs - elapsed) : 0; }

// An exit code counts only with the line that endProcess prints for it: a process that something else ended has no such line.
int verdictOf(int exit_code, const std::string & output)
{
    if (exit_code == Shared && output.find(" shared=1") != std::string::npos) return Shared;
    if (exit_code == Separate && output.find(" shared=0") != std::string::npos) return Separate;
    return SeamFailed;
}

// Runs the named row in a process of its own: the pool of thread records is small there, and a broken record harms no other row.
int runInFreshProcess(const char * row, std::string * output)
{
    QElapsedTimer clock;
    clock.start();
    QProcessEnvironment environment = QProcessEnvironment::systemEnvironment();
    environment.insert(QString::fromLatin1(kChildVariable), QString::fromLatin1(row));
    QProcess * child = new QProcess;
    child->setProcessEnvironment(environment);
    child->setProcessChannelMode(QProcess::MergedChannels);
    child->start(QCoreApplication::applicationFilePath(), { QStringLiteral("--gtest_filter=") + QString::fromLatin1(row) });
    const bool finished = child->waitForFinished(leftOfProcessLimit(clock.elapsed()));
    if (!finished || clock.elapsed() > kProcessMs)
    {
        *output = "the fresh process did not start or did not end within the limit";
        child->kill();
        // A process that cannot be ended keeps its QProcess: the destructor would wait for it again.
        if (child->state() == QProcess::NotRunning || child->waitForFinished(static_cast<int>(kWaitMs))) delete child;
        return SeamFailed;
    }
    *output = child->readAll().trimmed().toStdString();
    const int exit_code = child->exitCode();
    delete child;
    return verdictOf(exit_code, *output);
}

mlvObject_t * activeObjectWithoutFrames()
{
    mlvObject_t * video = initMlvObject();
    video->is_active = 1;   // a frame size of 0: a cache thread finds no work and ends at once
    return video;
}

DWORD WINAPI disableBody(void * video)
{
    disableMlvCaching(static_cast<mlvObject_t *>(video));
    return 0;
}

struct FailedStart { int count; int started; bool disable_returned; };

FailedStart addThreadWhileFailing(FailingCall call)
{
    mlvObject_t * video = activeObjectWithoutFrames();
    g_started = 0;
    g_failing_call = call;
    add_mlv_cache_thread(video);
    g_failing_call = NoCall;
    FailedStart result = { mlvCacheWorkerCount(video), g_started.load(), false };

    HANDLE disable = CreateThread(nullptr, 0, disableBody, video, 0, nullptr);
    result.disable_returned = disable && WaitForSingleObject(disable, kWaitMs) == WAIT_OBJECT_0;
    if (disable) CloseHandle(disable);
    if (disable && !result.disable_returned) return result;   // the row has failed: the object is left to the call that still waits
    freeMlvObject(video);
    return result;
}
} // namespace

extern "C" int __wrap_pthread_create(pthread_t * thread, const pthread_attr_t * attr, void * (*body)(void *), void * argument)
{
    if (g_failing_call == Create) return EAGAIN;
    if (g_failing_call != NoCall) ++g_started;
    LeavingThread * leaving = g_hold_next.exchange(nullptr);
    if (!leaving) return __real_pthread_create(thread, attr, body, argument);
    leaving->body = body;
    leaving->argument = argument;
    const int result = __real_pthread_create(thread, attr, leavingBody, leaving);
    if (result == 0) leaving->held = WaitForSingleObject(leaving->leaving, kWaitMs) == WAIT_OBJECT_0;
    return result;
}

extern "C" int __wrap_pthread_attr_init(pthread_attr_t * attr)
{
    return g_failing_call == AttrInit ? ENOMEM : __real_pthread_attr_init(attr);
}

extern "C" int __wrap_pthread_attr_setdetachstate(pthread_attr_t * attr, int state)
{
    return g_failing_call == AttrSetDetached ? EINVAL : __real_pthread_attr_setdetachstate(attr, state);
}

#define FAIL_WITH(EXPRESSION, DETAILS) ::minitest::fail(__FILE__, __LINE__, (EXPRESSION), (DETAILS))

TEST(CacheThreadDetach, ALeavingCacheThreadNeverSharesItsRecordWithTheNextThread)
{
    if (isFreshProcess(kRecordRow)) reportSharedRecord([]() { add_mlv_cache_thread(activeObjectWithoutFrames()); });
    std::string output;
    const int verdict = runInFreshProcess(kRecordRow, &output);
    minitest::note_assertion();
    if (verdict == Shared) FAIL_WITH("two live threads share one thread record", output);
    if (verdict != Separate) FAIL_WITH("the seam did not work", output);
}

// Control: the same check must show the shared record on a plain thread that is started and then detached. If it does not, the row
// above proves nothing on this toolchain.
TEST(CacheThreadDetach, ControlAPlainThreadDetachedAfterItsStartSharesItsRecord)
{
    if (isFreshProcess(kControlRow))
    {
        reportSharedRecord([]() {
            pthread_t thread;
            if (pthread_create(&thread, nullptr, [](void *) -> void * { return nullptr; }, nullptr) == 0) pthread_detach(thread);
        });
    }
    std::string output;
    const int verdict = runInFreshProcess(kControlRow, &output);
    minitest::note_assertion();
    if (verdict != Shared) FAIL_WITH("the control does not show the shared record: the seam proves nothing on this toolchain", output);
}

TEST(CacheThreadDetach, AFailedThreadStartLowersTheCountAndDisableReturns)
{
    const FailedStart result = addThreadWhileFailing(Create);
    ASSERT_EQ(0, result.count);
    ASSERT_TRUE(result.disable_returned);
}

// A thread that cannot be created detached is not started at all: detaching it later is the defect.
TEST(CacheThreadDetach, AThreadThatCannotBeCreatedDetachedIsNotStarted)
{
    for (const FailingCall call : { AttrInit, AttrSetDetached })
    {
        const FailedStart result = addThreadWhileFailing(call);
        ASSERT_EQ(0, result.started);
        ASSERT_EQ(0, result.count);
        ASSERT_TRUE(result.disable_returned);
    }
}

// The two rules the record rows rest on, checked without a process: the limit holds however late the wait begins, and an exit code
// without the line of endProcess is no verdict.
TEST(CacheThreadDetach, AFreshProcessKeepsItsLimitAndNeedsItsOwnVerdictLine)
{
    for (qint64 begun = 0; begun <= 2 * kProcessMs; begun += 25)
    {
        const qint64 end = begun + leftOfProcessLimit(begun);
        ASSERT_TRUE(end == (begun < kProcessMs ? kProcessMs : begun));
    }
    ASSERT_EQ(static_cast<int>(Shared), verdictOf(Shared, "x shared=1"));
    ASSERT_EQ(static_cast<int>(Separate), verdictOf(Separate, "x shared=0"));
    ASSERT_EQ(static_cast<int>(SeamFailed), verdictOf(Shared, ""));
    ASSERT_EQ(static_cast<int>(SeamFailed), verdictOf(Separate, ""));
    ASSERT_EQ(static_cast<int>(SeamFailed), verdictOf(Separate, "x shared=1"));
    ASSERT_EQ(static_cast<int>(SeamFailed), verdictOf(0, "x shared=1"));
}

#else

TEST(CacheThreadDetach, ALeavingCacheThreadNeverSharesItsRecordWithTheNextThread) { SKIP_TEST("winpthreads only"); }
TEST(CacheThreadDetach, ControlAPlainThreadDetachedAfterItsStartSharesItsRecord) { SKIP_TEST("winpthreads only"); }
TEST(CacheThreadDetach, AFailedThreadStartLowersTheCountAndDisableReturns) { SKIP_TEST("winpthreads only"); }
TEST(CacheThreadDetach, AThreadThatCannotBeCreatedDetachedIsNotStarted) { SKIP_TEST("winpthreads only"); }
TEST(CacheThreadDetach, AFreshProcessKeepsItsLimitAndNeedsItsOwnVerdictLine) { SKIP_TEST("winpthreads only"); }

#endif
