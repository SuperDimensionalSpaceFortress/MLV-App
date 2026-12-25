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
#include <QProcess>
#include <QProcessEnvironment>
#include <QStringList>

#include <pthread.h>
#include <windows.h>

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <string>

extern "C" int __real_pthread_create(pthread_t *, const pthread_attr_t *, void * (*)(void *), void *);
extern "C" int __real_pthread_attr_init(pthread_attr_t *);
extern "C" int __real_pthread_attr_setdetachstate(pthread_attr_t *, int);

namespace
{
constexpr DWORD kWaitMs = 5000;       // upper limit of one wait; only a failing row reaches it
constexpr std::chrono::nanoseconds kProcessLimit = std::chrono::seconds(30);   // upper limit of a record row, its process start included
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
    WaitForSingleObject(thread->look, INFINITE);   // every wait of the main thread has a limit, and it always ends in endProcess
    thread->id_while_leaving = pthread_self();
    SetEvent(thread->looked);
    Sleep(INFINITE);   // stays alive until endProcess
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

std::string verdictLine(int verdict) { return "\n[CACHE-THREAD-DETACH] verdict=" + std::to_string(verdict) + " "; }

[[noreturn]] void endProcess(Verdict verdict, const std::string & text)
{
    std::fprintf(stdout, "%s%s\n", verdictLine(verdict).c_str(), text.c_str());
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

// The variable holds the name of an event that exists only while the row waits for its process: a value left over from elsewhere names
// no event, and the test program then runs its rows as usual.
bool isFreshProcess(const char * row)
{
    const QByteArray name = qgetenv(kChildVariable);
    if (!name.startsWith(QByteArray(row) + '.')) return false;
    const HANDLE waiting = OpenEventA(SYNCHRONIZE, FALSE, name.constData());
    if (waiting) CloseHandle(waiting);
    return waiting != nullptr;
}

// Whole milliseconds left of the limit, rounded down: a wait of that length never asks for a time past the limit.
DWORD leftOfProcessLimit(std::chrono::nanoseconds elapsed)
{
    if (elapsed >= kProcessLimit) return 0;
    return static_cast<DWORD>(std::chrono::duration_cast<std::chrono::milliseconds>(kProcessLimit - elapsed).count());
}

// An exit code counts only with the line that endProcess prints for it: a process that something else ended has no such line.
int verdictOf(int exit_code, const std::string & output)
{
    if (exit_code != Shared && exit_code != Separate) return SeamFailed;
    return ("\n" + output).find(verdictLine(exit_code)) != std::string::npos ? exit_code : static_cast<int>(SeamFailed);
}

struct FreshProcess
{
    QByteArray row;
    QByteArray name;
    HANDLE waiting = nullptr;   // the event of the variable
    HANDLE done = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    int exit_code = -1;
    std::string output;
    ~FreshProcess() { CloseHandle(done); if (waiting) CloseHandle(waiting); }
};

// On a thread of its own: Windows gives the start of a process no limit, and the row must have one.
DWORD WINAPI freshProcessBody(void * opaque)
{
    const std::unique_ptr<std::shared_ptr<FreshProcess>> owner(static_cast<std::shared_ptr<FreshProcess> *>(opaque));
    FreshProcess & run = **owner;
    QProcessEnvironment environment = QProcessEnvironment::systemEnvironment();
    environment.insert(QString::fromLatin1(kChildVariable), QString::fromLatin1(run.name));
    QProcess child;
    child.setProcessEnvironment(environment);
    child.setProcessChannelMode(QProcess::MergedChannels);
    child.start(QCoreApplication::applicationFilePath(), { QStringLiteral("--gtest_filter=") + QString::fromLatin1(run.row) });
    if (child.waitForFinished(static_cast<int>(leftOfProcessLimit(std::chrono::nanoseconds(0)))))
    {
        run.output = child.readAll().trimmed().toStdString();
        run.exit_code = child.exitCode();
        SetEvent(run.done);
    }
    return 0;   // a process that is still running is ended by ~QProcess, on this thread
}

// Runs the named row in a process of its own: the pool of thread records is small there, and a broken record harms no other row.
int runInFreshProcess(const char * row, std::string * output)
{
    using Clock = std::chrono::steady_clock;
    const Clock::time_point begin = Clock::now();
    const std::shared_ptr<FreshProcess> run = std::make_shared<FreshProcess>();
    run->row = row;
    run->name = run->row + '.' + QByteArray::number(static_cast<qulonglong>(GetCurrentProcessId()));
    run->waiting = CreateEventA(nullptr, TRUE, FALSE, run->name.constData());
    std::unique_ptr<std::shared_ptr<FreshProcess>> argument(new std::shared_ptr<FreshProcess>(run));
    const HANDLE thread = CreateThread(nullptr, 0, freshProcessBody, argument.get(), 0, nullptr);
    if (thread)
    {
        argument.release();   // the thread owns it, and keeps the run alive when this row gives up first
        CloseHandle(thread);
    }
    const bool finished = thread && WaitForSingleObject(run->done, leftOfProcessLimit(Clock::now() - begin)) == WAIT_OBJECT_0;
    if (!finished || Clock::now() - begin > kProcessLimit)
    {
        *output = "the fresh process did not start or did not end within the limit";
        return SeamFailed;
    }
    *output = run->output;
    return verdictOf(run->exit_code, run->output);
}

mlvObject_t * activeObjectWithoutFrames()
{
    mlvObject_t * video = initMlvObject();
    video->is_active = 1;   // a frame size of 0: a cache thread finds no work and ends at once
    return video;
}

typedef std::shared_ptr<mlvObject_t> SharedVideo;   // the last owner frees it: the row, or a disable call that outlives the row

DWORD WINAPI disableBody(void * opaque)
{
    const std::unique_ptr<SharedVideo> video(static_cast<SharedVideo *>(opaque));
    disableMlvCaching(video->get());
    return 0;
}

struct FailedStart { int count; int started; bool disable_returned; };

FailedStart addThreadWhileFailing(FailingCall call)
{
    const SharedVideo video(activeObjectWithoutFrames(), freeMlvObject);
    g_started = 0;
    g_failing_call = call;
    add_mlv_cache_thread(video.get());
    g_failing_call = NoCall;
    FailedStart result = { mlvCacheWorkerCount(video.get()), g_started.load(), false };

    std::unique_ptr<SharedVideo> argument(new SharedVideo(video));
    const HANDLE disable = CreateThread(nullptr, 0, disableBody, argument.get(), 0, nullptr);
    if (disable)
    {
        argument.release();   // the thread owns it
        result.disable_returned = WaitForSingleObject(disable, kWaitMs) == WAIT_OBJECT_0;
        CloseHandle(disable);
    }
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

// The two rules the record rows rest on, checked without a process: no wait asks for a time past the limit, however late it begins,
// and an exit code without the line of endProcess is no verdict.
TEST(CacheThreadDetach, AFreshProcessKeepsItsLimitAndNeedsItsOwnVerdictLine)
{
    const std::chrono::nanoseconds step = std::chrono::milliseconds(25);
    for (std::chrono::nanoseconds begun(0); begun <= 2 * kProcessLimit; begun += step)
    {
        for (const int offset_us : { -250, 0, 250 })
        {
            const std::chrono::nanoseconds at = begun + std::chrono::microseconds(offset_us);
            const std::chrono::nanoseconds end = at + std::chrono::milliseconds(leftOfProcessLimit(at));
            if (at < kProcessLimit) ASSERT_TRUE(end <= kProcessLimit && kProcessLimit - end < std::chrono::milliseconds(1));
            else ASSERT_TRUE(end == at);
        }
    }
    for (const int code : { static_cast<int>(Shared), static_cast<int>(Separate) })
    {
        const int other = code == Shared ? Separate : Shared;
        ASSERT_EQ(code, verdictOf(code, verdictLine(code) + "x"));
        ASSERT_EQ(code, verdictOf(code, "something else" + verdictLine(code) + "x"));
        ASSERT_EQ(static_cast<int>(SeamFailed), verdictOf(code, ""));
        ASSERT_EQ(static_cast<int>(SeamFailed), verdictOf(code, "diagnostic shared=01 shared=10"));
        ASSERT_EQ(static_cast<int>(SeamFailed), verdictOf(code, "quoted: " + verdictLine(code).substr(1) + "x"));
        ASSERT_EQ(static_cast<int>(SeamFailed), verdictOf(code, verdictLine(other) + "x"));
        ASSERT_EQ(static_cast<int>(SeamFailed), verdictOf(0, verdictLine(code) + "x"));
    }
}

#else

TEST(CacheThreadDetach, ALeavingCacheThreadNeverSharesItsRecordWithTheNextThread) { SKIP_TEST("winpthreads only"); }
TEST(CacheThreadDetach, ControlAPlainThreadDetachedAfterItsStartSharesItsRecord) { SKIP_TEST("winpthreads only"); }
TEST(CacheThreadDetach, AFailedThreadStartLowersTheCountAndDisableReturns) { SKIP_TEST("winpthreads only"); }
TEST(CacheThreadDetach, AThreadThatCannotBeCreatedDetachedIsNotStarted) { SKIP_TEST("winpthreads only"); }
TEST(CacheThreadDetach, AFreshProcessKeepsItsLimitAndNeedsItsOwnVerdictLine) { SKIP_TEST("winpthreads only"); }

#endif
