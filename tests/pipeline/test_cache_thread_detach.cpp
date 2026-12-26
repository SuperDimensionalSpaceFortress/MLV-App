// CLIP-OPEN-CACHE-THREAD-HANG-1: opening a clip could hang or crash. add_mlv_cache_thread started a cache thread and then called
// pthread_detach on it. When that thread's function had already ended, winpthreads put its thread record back in the pool while the
// thread was still leaving, so the next thread got the same record and two live threads shared it.
//
// The seam is in this program only: pipeline_tests.pro links with --wrap=pthread_create (and two attribute calls), so
// add_mlv_cache_thread's own create call comes through here. The wrap keeps the starter inside that call until the new thread is in
// its fiber-local-storage callback, which Windows runs at the start of thread exit. Events hold both threads there, never a delay.
//
// Every row that can block runs its body in a child process (ChildRow): the pool of thread records is small there, a broken record
// harms no other row, and a body that stalls is ended with its process.
#include "../common/minitest.h"
#include "../../src/mlv_include.h"

#include <QtGlobal>

#ifdef Q_OS_WIN

#include <QByteArray>
#include <QCoreApplication>
#include <QDir>
#include <QProcessEnvironment>
#include <QRandomGenerator>
#include <QTemporaryDir>

#include <pthread.h>
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <memory>
#include <string>
#include <vector>

extern "C" int __real_pthread_create(pthread_t *, const pthread_attr_t *, void * (*)(void *), void *);
extern "C" int __real_pthread_attr_init(pthread_attr_t *);
extern "C" int __real_pthread_attr_setdetachstate(pthread_attr_t *, int);

namespace
{
constexpr DWORD kWaitMs = 5000;       // upper limit of one wait; only a failing row reaches it
constexpr DWORD kWaitSliceMs = 50;    // longest single wait of a row for its child
constexpr std::chrono::nanoseconds kRowLimit = std::chrono::seconds(30);   // a row and its child, from before the child is started
constexpr int kMaxNextThreads = 64;   // the record comes back within the pool of a fresh process
const char kChildVariable[] = "MLVAPP_CACHE_THREAD_DETACH_CHILD";

const char kRecordRow[] = "CacheThreadDetach.ALeavingCacheThreadNeverSharesItsRecordWithTheNextThread";
const char kControlRow[] = "CacheThreadDetach.ControlAPlainThreadDetachedAfterItsStartSharesItsRecord";
const char kFailedStartRow[] = "CacheThreadDetach.AFailedThreadStartLowersTheCountAndDisableReturns";
const char kAttributeRow[] = "CacheThreadDetach.AThreadThatCannotBeCreatedDetachedIsNotStarted";

// What a child reports, and its exit code.
enum Verdict { Shared = 40, Separate, SeamFailed, Kept, NotKept };

// What a test of ChildRow itself makes go wrong. The rows about the cache thread use NoFault.
enum Fault
{
    NoFault, NoChannel,
    HoldBeforeStart, HoldInStart, HoldBeforeResume,   // the launcher thread stops there
    StallInSetup, LifecyclePauseLeftOn,               // the body of a failed-start row stops there
    NoResult, CutOffResult, ForeignResult, TwoResults
};

struct Token
{
    unsigned long long a, b;
    bool operator==(const Token & other) const { return a == other.a && b == other.b; }
};

// Memory without a name that a row shares with its child and with no other process.
struct Channel
{
    Token token;              // random; the setting of the child carries it too
    DWORD process;            // the child, known before it runs
    char row[128];
    int fault;
    volatile LONG at_fault;   // the fault has been reached
    volatile LONG entered;    // the child runs the body of the row
    volatile LONG results;    // results begun; exactly one counts
    int verdict;
    char text[256];
    Token whole;              // the token again, written last
};

Channel * g_channel = nullptr;   // set in a child only

QByteArray settingOf(unsigned long long section, const Token & token)
{
    char text[64];
    std::snprintf(text, sizeof text, "%llx.%llx.%llx", section, token.a, token.b);
    return text;
}

// The channel when this process is the child that a ChildRow started for this row, else null. A stale, foreign or made-up setting
// names no memory of this process that holds the same token and this process id, and the test program then runs its rows as usual.
Channel * openChannel(const char * row)
{
    const QByteArray setting = qgetenv(kChildVariable);
    unsigned long long section = 0;
    Token token = {};
    if (std::sscanf(setting.constData(), "%llx.%llx.%llx", &section, &token.a, &token.b) != 3 || setting != settingOf(section, token)) return nullptr;
    void * const view = MapViewOfFile(reinterpret_cast<HANDLE>(section), FILE_MAP_ALL_ACCESS, 0, 0, sizeof(Channel));
    if (!view) return nullptr;
    Channel seen = {};
    if (ReadProcessMemory(GetCurrentProcess(), view, &seen, sizeof seen, nullptr) && seen.token == token
        && seen.process == GetCurrentProcessId() && std::strncmp(seen.row, row, sizeof seen.row) == 0)
    {
        return static_cast<Channel *>(view);
    }
    UnmapViewOfFile(view);
    return nullptr;
}

bool isChildOf(const char * row)
{
    g_channel = openChannel(row);
    if (g_channel) InterlockedExchange(&g_channel->entered, 1);
    return g_channel != nullptr;
}

void writeResult(int verdict, const std::string & text)
{
    InterlockedIncrement(&g_channel->results);
    g_channel->verdict = verdict;
    std::snprintf(g_channel->text, sizeof g_channel->text, "%s", text.c_str());
    if (g_channel->fault == CutOffResult) return;
    MemoryBarrier();
    g_channel->whole = g_channel->token;
    if (g_channel->fault == ForeignResult) ++g_channel->whole.b;
}

// An exit code counts only with the one whole result that the child wrote for it.
int verdictOf(DWORD exit_code, const Channel & channel, const Token & token)
{
    const bool counts = channel.results == 1 && channel.whole == token && exit_code >= Shared && exit_code <= NotKept
                        && static_cast<DWORD>(channel.verdict) == exit_code;
    return counts ? channel.verdict : static_cast<int>(SeamFailed);
}

[[noreturn]] void endProcess(Verdict verdict, const std::string & text)
{
    if (g_channel->fault == TwoResults) writeResult(verdict == Separate ? Shared : Separate, "another result");
    if (g_channel->fault != NoResult) writeResult(verdict, text);
    TerminateProcess(GetCurrentProcess(), static_cast<UINT>(verdict));   // the shared record is broken: nothing else may run
    Sleep(INFINITE);
    std::abort();
}

// Length of the next wait: never longer than a slice, whatever the clock says, and rounded up so that the last one is not empty.
DWORD nextWaitMs(std::chrono::nanoseconds limit, std::chrono::nanoseconds elapsed)
{
    const std::chrono::nanoseconds left = limit - std::clamp(elapsed, std::chrono::nanoseconds(0), limit);
    return static_cast<DWORD>(std::min<long long>(kWaitSliceMs, std::chrono::ceil<std::chrono::milliseconds>(left).count()));
}

// True when wait() reports the end and the limit has not passed by then. The clock is read before every slice, so a pause of this
// thread is not added to the limit; a pause that crosses the limit makes the row that much late, and at most one slice more.
template <typename Elapsed, typename Wait>
bool endsWithin(std::chrono::nanoseconds limit, Elapsed elapsed, Wait wait)
{
    for (std::chrono::nanoseconds now = elapsed(); now < limit; now = elapsed())
    {
        const DWORD status = wait(nextWaitMs(limit, now));
        if (status != WAIT_TIMEOUT) return status == WAIT_OBJECT_0 && elapsed() <= limit;
    }
    return false;
}

// Runs the body of the named row in a child process and gives its verdict; SeamFailed when there is none within the limit.
//
// Windows gives the start of a process no limit, so a launcher thread does it. The child is created suspended and already inside a
// job that ends it when the last handle of the job closes, at the latest with this process. It is resumed only while the row still
// waits: the row and the launcher settle that on one atomic state, so a child that is started late never runs.
struct ChildRow : std::enable_shared_from_this<ChildRow>
{
    using Clock = std::chrono::steady_clock;
    enum State { Waiting, Starting, Running, GivenUp };

    const Clock::time_point begin = Clock::now();   // the one begin of the limit
    std::chrono::nanoseconds limit = kRowLimit;
    DWORD cleanup_ms = kWaitMs;       // limit of each of the two waits after the row has given up
    Fault fault;
    Token token = {};
    HANDLE section = nullptr;
    Channel * channel = nullptr;
    HANDLE job = nullptr;
    HANDLE launcher = nullptr;
    HANDLE created = CreateEventW(nullptr, TRUE, FALSE, nullptr);   // the start of the process has returned
    HANDLE let_go = CreateEventW(nullptr, TRUE, FALSE, nullptr);    // ends a hold of the launcher
    std::atomic<HANDLE> process{ nullptr };
    std::atomic<int> state{ Waiting };
    std::wstring command, environment;
    DWORD exit_code = 0;
    bool gone = false;                // proven: the child has ended, or none was and none will be started
    std::string text;

    explicit ChildRow(const char * row, Fault with = NoFault) : fault(with)
    {
        token = { QRandomGenerator::system()->generate64(), QRandomGenerator::system()->generate64() };
        SECURITY_ATTRIBUTES inherited = { sizeof inherited, nullptr, TRUE };
        if (fault != NoChannel) section = CreateFileMappingW(INVALID_HANDLE_VALUE, &inherited, PAGE_READWRITE, 0, sizeof(Channel), nullptr);
        if (section) channel = static_cast<Channel *>(MapViewOfFile(section, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(Channel)));
        if (!channel) return;
        channel->token = token;
        channel->fault = fault;
        std::snprintf(channel->row, sizeof channel->row, "%s", row);

        job = CreateJobObjectW(nullptr, nullptr);
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION ends_with_us = {};
        ends_with_us.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        if (job && !SetInformationJobObject(job, JobObjectExtendedLimitInformation, &ends_with_us, sizeof ends_with_us))
        {
            CloseHandle(job);
            job = nullptr;
        }

        command = L"\"" + QDir::toNativeSeparators(QCoreApplication::applicationFilePath()).toStdWString() + L"\" --gtest_filter="
                  + QString::fromLatin1(row).toStdWString();
        QProcessEnvironment variables = QProcessEnvironment::systemEnvironment();
        variables.insert(QString::fromLatin1(kChildVariable), QString::fromLatin1(setting()));
        variables.insert(QStringLiteral("MLVAPP_CRASH_FORENSICS_AUTOINSTALL"), QStringLiteral("0"));   // the child writes no file
        variables.remove(QStringLiteral("MLVAPP_CRASH_FORENSICS_LOG_DIR"));
        for (const QString & variable : variables.toStringList()) environment.append(variable.toStdWString()).push_back(L'\0');
        environment.push_back(L'\0');
    }

    ~ChildRow()
    {
        if (channel) UnmapViewOfFile(channel);
        for (const HANDLE handle : { section, job, launcher, created, let_go, process.load() }) if (handle) CloseHandle(handle);
    }

    QByteArray setting() const { return settingOf(reinterpret_cast<UINT_PTR>(section), token); }

    // A fault that has been reached puts the clock past the limit, so its test does not wait for the real one.
    std::chrono::nanoseconds elapsed() const
    {
        return Clock::now() - begin + (channel->at_fault ? limit : std::chrono::nanoseconds(0));
    }

    int run()
    {
        gone = true;
        text = "the channel or the job of the child was not created";
        if (!channel || !job) return SeamFailed;
        std::unique_ptr<std::shared_ptr<ChildRow>> argument(new std::shared_ptr<ChildRow>(shared_from_this()));
        launcher = CreateThread(nullptr, 0, launcherBody, argument.get(), 0, nullptr);
        if (launcher) argument.release();   // the launcher owns it, and keeps this object alive when the row gives up first
        const auto ends = [this](HANDLE what) {
            return endsWithin(limit, [this]() { return elapsed(); }, [what](DWORD ms) { return WaitForSingleObject(what, ms); });
        };
        if (launcher && ends(created) && process && ends(process) && GetExitCodeProcess(process, &exit_code))
        {
            const int verdict = verdictOf(exit_code, *channel, token);
            text = "child exit=" + std::to_string(exit_code) + " results=" + std::to_string(channel->results) + " "
                   + std::string(channel->text, strnlen(channel->text, sizeof channel->text));
            return verdict;
        }
        gone = giveUp();
        text = std::string("the child did not start or did not end within the limit; proven gone: ") + (gone ? "yes" : "no");
        return SeamFailed;
    }

private:
    bool giveUp()
    {
        const int before = state.exchange(GivenUp);
        if (!launcher || before == Waiting) return true;   // the launcher will start nothing
        TerminateJobObject(job, SeamFailed);
        if (WaitForSingleObject(created, cleanup_ms) != WAIT_OBJECT_0) return false;   // the launcher ends that child when its start returns
        return !process || WaitForSingleObject(process, cleanup_ms) == WAIT_OBJECT_0;
    }

    static DWORD WINAPI launcherBody(void * opaque)
    {
        const std::unique_ptr<std::shared_ptr<ChildRow>> self(static_cast<std::shared_ptr<ChildRow> *>(opaque));
        (*self)->launch();
        return 0;
    }

    void hold(Fault here)
    {
        if (fault != here) return;
        InterlockedExchange(&channel->at_fault, 1);
        WaitForSingleObject(let_go, 2 * kWaitMs);
    }

    void launch()
    {
        hold(HoldBeforeStart);
        int expected = Waiting;
        if (!state.compare_exchange_strong(expected, Starting)) return;
        hold(HoldInStart);
        PROCESS_INFORMATION child = {};
        if (createSuspended(&child))
        {
            channel->process = child.dwProcessId;
            process = child.hProcess;
        }
        SetEvent(created);
        if (!child.hProcess) return;
        hold(HoldBeforeResume);
        expected = Starting;
        if (!state.compare_exchange_strong(expected, Running) || ResumeThread(child.hThread) == static_cast<DWORD>(-1))
        {
            TerminateProcess(child.hProcess, SeamFailed);
        }
        CloseHandle(child.hThread);
    }

    // The child gets two handles, the channel and the null device: it cannot keep an output pipe of this process open.
    bool createSuspended(PROCESS_INFORMATION * child)
    {
        SECURITY_ATTRIBUTES inherited = { sizeof inherited, nullptr, TRUE };
        const HANDLE nothing = CreateFileW(L"NUL", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &inherited, OPEN_EXISTING, 0, nullptr);
        if (nothing == INVALID_HANDLE_VALUE) return false;
        constexpr DWORD_PTR kInsideJobs = ProcThreadAttributeValue(13, FALSE, TRUE, FALSE);   // PROC_THREAD_ATTRIBUTE_JOB_LIST, not in this toolchain
        HANDLE handles[] = { section, nothing };
        STARTUPINFOEXW with = {};
        with.StartupInfo.cb = sizeof with;
        with.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
        with.StartupInfo.hStdInput = with.StartupInfo.hStdOutput = with.StartupInfo.hStdError = nothing;
        SIZE_T size = 0;
        InitializeProcThreadAttributeList(nullptr, 2, 0, &size);
        std::vector<char> storage(size);
        with.lpAttributeList = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(storage.data());
        bool started = false;
        if (InitializeProcThreadAttributeList(with.lpAttributeList, 2, 0, &size))
        {
            started = UpdateProcThreadAttribute(with.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, handles, sizeof handles, nullptr, nullptr)
                      && UpdateProcThreadAttribute(with.lpAttributeList, 0, kInsideJobs, &job, sizeof job, nullptr, nullptr)
                      && CreateProcessW(nullptr, &command[0], nullptr, nullptr, TRUE,
                                        CREATE_SUSPENDED | DETACHED_PROCESS | CREATE_UNICODE_ENVIRONMENT | EXTENDED_STARTUPINFO_PRESENT,
                                        &environment[0], nullptr, &with.StartupInfo, child);
            DeleteProcThreadAttributeList(with.lpAttributeList);
        }
        CloseHandle(nothing);
        return started;
    }
};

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
thread_local FailingCall t_failing_call = NoCall;
thread_local int t_started = 0;        // threads that this thread started while a call was set to fail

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

mlvObject_t * activeObjectWithoutFrames()
{
    mlvObject_t * video = initMlvObject();
    video->is_active = 1;   // a frame size of 0: a cache thread finds no work and ends at once
    return video;
}

DWORD WINAPI tellWhenPaused(void *)
{
    while (!mlvCacheLifecyclePausedForTesting()) Sleep(1);
    InterlockedExchange(&g_channel->at_fault, 1);
    return 0;
}

// Lets each of the calls fail once inside add_mlv_cache_thread. No wait here has a limit of its own: the row ends this process.
[[noreturn]] void reportFailedStarts(std::initializer_list<FailingCall> calls)
{
    if (g_channel->fault == StallInSetup)
    {
        InterlockedExchange(&g_channel->at_fault, 1);
        Sleep(INFINITE);
    }
    if (g_channel->fault == LifecyclePauseLeftOn)
    {
        mlvCacheSetLifecyclePauseForTesting(1);
        CreateThread(nullptr, 0, tellWhenPaused, nullptr, 0, nullptr);
    }
    for (const FailingCall call : calls)
    {
        mlvObject_t * video = activeObjectWithoutFrames();
        t_started = 0;
        t_failing_call = call;
        add_mlv_cache_thread(video);
        t_failing_call = NoCall;
        const int count = mlvCacheWorkerCount(video);
        if (t_started != 0 || count != 0)
        {
            endProcess(NotKept, "failing_call=" + std::to_string(call) + " started=" + std::to_string(t_started) + " count=" + std::to_string(count));
        }
        disableMlvCaching(video);
        freeMlvObject(video);
    }
    endProcess(Kept, "");
}
} // namespace

extern "C" int __wrap_pthread_create(pthread_t * thread, const pthread_attr_t * attr, void * (*body)(void *), void * argument)
{
    if (t_failing_call == Create) return EAGAIN;
    if (t_failing_call != NoCall) ++t_started;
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
    return t_failing_call == AttrInit ? ENOMEM : __real_pthread_attr_init(attr);
}

extern "C" int __wrap_pthread_attr_setdetachstate(pthread_attr_t * attr, int state)
{
    return t_failing_call == AttrSetDetached ? EINVAL : __real_pthread_attr_setdetachstate(attr, state);
}

#define FAIL_WITH(EXPRESSION, DETAILS) ::minitest::fail(__FILE__, __LINE__, (EXPRESSION), (DETAILS))

TEST(CacheThreadDetach, ALeavingCacheThreadNeverSharesItsRecordWithTheNextThread)
{
    if (isChildOf(kRecordRow)) reportSharedRecord([]() { add_mlv_cache_thread(activeObjectWithoutFrames()); });
    const auto child = std::make_shared<ChildRow>(kRecordRow);
    const int verdict = child->run();
    minitest::note_assertion();
    if (verdict == Shared) FAIL_WITH("two live threads share one thread record", child->text);
    if (verdict != Separate) FAIL_WITH("the seam did not work", child->text);
}

// Control: the same check must show the shared record on a plain thread that is started and then detached. If it does not, the row
// above proves nothing on this toolchain.
TEST(CacheThreadDetach, ControlAPlainThreadDetachedAfterItsStartSharesItsRecord)
{
    if (isChildOf(kControlRow))
    {
        reportSharedRecord([]() {
            pthread_t thread;
            if (pthread_create(&thread, nullptr, [](void *) -> void * { return nullptr; }, nullptr) == 0) pthread_detach(thread);
        });
    }
    const auto child = std::make_shared<ChildRow>(kControlRow);
    minitest::note_assertion();
    if (child->run() != Shared) FAIL_WITH("the control does not show the shared record: the seam proves nothing on this toolchain", child->text);
}

TEST(CacheThreadDetach, AFailedThreadStartLowersTheCountAndDisableReturns)
{
    if (isChildOf(kFailedStartRow)) reportFailedStarts({ Create });
    const auto child = std::make_shared<ChildRow>(kFailedStartRow);
    minitest::note_assertion();
    if (child->run() != Kept) FAIL_WITH("a failed thread start leaves the count raised, or disable or free does not return", child->text);
}

// A thread that cannot be created detached is not started at all: detaching it later is the defect.
TEST(CacheThreadDetach, AThreadThatCannotBeCreatedDetachedIsNotStarted)
{
    if (isChildOf(kAttributeRow)) reportFailedStarts({ AttrInit, AttrSetDetached });
    const auto child = std::make_shared<ChildRow>(kAttributeRow);
    minitest::note_assertion();
    if (child->run() != Kept) FAIL_WITH("a thread was started without the detached attribute, or the count stays raised", child->text);
}

// The rest checks ChildRow itself: the limit of a row, the end of its child, and who may be a child and give a result.

// Every end of the child from 0 to twice the limit, against a pause of the row's thread between each reading of the clock and the
// wait after it. The clock and the wait are simulated.
TEST(CacheThreadDetach, ARowKeepsItsLimitForEveryEndAndEveryPause)
{
    using std::chrono::milliseconds;
    using std::chrono::nanoseconds;
    const nanoseconds slice = milliseconds(kWaitSliceMs);
    for (const nanoseconds pause : { milliseconds(0), milliseconds(1), milliseconds(49), milliseconds(2000), milliseconds(31000) })
    {
        for (nanoseconds step(0); step <= 2 * kRowLimit; step += milliseconds(25))
        {
            for (const int offset_us : { -250, 0, 250 })
            {
                const nanoseconds end = step + std::chrono::microseconds(offset_us);
                nanoseconds now(0), resumed(0);   // resumed: the end of the last pause
                const bool ended = endsWithin(
                    kRowLimit, [&]() { return now; },
                    [&](DWORD ms) -> DWORD {
                        now = resumed = now + pause;
                        const bool in_wait = end <= now + milliseconds(ms);
                        now = in_wait ? (std::max)(now, end) : now + milliseconds(ms);
                        return in_wait ? WAIT_OBJECT_0 : WAIT_TIMEOUT;
                    });
                ASSERT_TRUE(now <= (std::max)(kRowLimit, resumed) + slice);
                ASSERT_TRUE(ended ? end <= kRowLimit && now <= kRowLimit : now >= kRowLimit);
                if (pause == nanoseconds(0)) ASSERT_EQ(end <= kRowLimit, ended);
            }
        }
    }
    for (const nanoseconds elapsed : { (nanoseconds::min)(), nanoseconds(milliseconds(-4294937295LL)), nanoseconds(-1), nanoseconds(0) })
    {
        ASSERT_EQ(kWaitSliceMs, nextWaitMs(kRowLimit, elapsed));
    }
    for (const nanoseconds elapsed : { kRowLimit, (nanoseconds::max)() })   // no wait begins once the limit has passed
    {
        bool waited = false;
        ASSERT_FALSE(endsWithin(kRowLimit, [&]() { return elapsed; }, [&](DWORD) -> DWORD { waited = true; return WAIT_OBJECT_0; }));
        ASSERT_FALSE(waited);
    }
}

namespace
{
// True when the launcher thread has ended and no process of the row is left. let_go is set first: a held launcher goes on, late.
bool leavesNothing(ChildRow & child)
{
    SetEvent(child.let_go);
    if (WaitForSingleObject(child.launcher, kWaitMs) != WAIT_OBJECT_0) return false;
    return !child.process || WaitForSingleObject(child.process, kWaitMs) == WAIT_OBJECT_0;
}

struct Setting   // of this process, until the end of the scope
{
    const char * name;
    const bool was_set;
    const QByteArray before;
    Setting(const char * variable, const QByteArray & value) : name(variable), was_set(qEnvironmentVariableIsSet(variable)), before(qgetenv(variable)) { qputenv(name, value); }
    ~Setting() { if (was_set) qputenv(name, before); else qunsetenv(name); }
};
} // namespace

TEST(CacheThreadDetach, AChildThatStartsLateOrStallsNeverOutlivesItsRow)
{
    for (const Fault fault : { HoldBeforeStart, HoldInStart, HoldBeforeResume, StallInSetup, LifecyclePauseLeftOn })
    {
        const auto child = std::make_shared<ChildRow>(kFailedStartRow, fault);
        if (fault == HoldInStart) child->cleanup_ms = 100;   // the one place where the row cannot prove the end: the start has not returned
        const int verdict = child->run();
        ASSERT_EQ(static_cast<int>(SeamFailed), verdict);
        ASSERT_EQ(1, child->channel->at_fault);
        ASSERT_EQ(fault != HoldInStart, child->gone);
        ASSERT_TRUE(leavesNothing(*child));
        ASSERT_EQ(fault == HoldBeforeStart, child->process == nullptr);
        ASSERT_EQ(fault == StallInSetup || fault == LifecyclePauseLeftOn, child->channel->entered == 1);
    }
    // Without a fault: a limit that passes at any point of the start or of the body.
    for (const int limit_ms : { 0, 5, 20, 80, 320 })
    {
        const auto child = std::make_shared<ChildRow>(kFailedStartRow);
        child->limit = std::chrono::milliseconds(limit_ms);
        const int verdict = child->run();
        ASSERT_TRUE(verdict == Kept || verdict == SeamFailed);
        ASSERT_TRUE(leavesNothing(*child));
    }
}

TEST(CacheThreadDetach, OnlyTheChildOfARowEntersChildMode)
{
    ChildRow child(kRecordRow);
    ASSERT_TRUE(child.channel != nullptr);
    child.channel->process = GetCurrentProcessId();
    {
        const Setting own(kChildVariable, child.setting());   // control: this is what a child sees
        Channel * const seen = openChannel(kRecordRow);
        ASSERT_TRUE(seen != nullptr);
        UnmapViewOfFile(seen);
        ASSERT_TRUE(openChannel(kControlRow) == nullptr);
        child.channel->process = GetCurrentProcessId() + 1;   // the setting of another process
        ASSERT_TRUE(openChannel(kRecordRow) == nullptr);
        child.channel->process = GetCurrentProcessId();
    }
    const QByteArray old_name = QByteArray(kRecordRow) + ".foreign";   // the name of a live event was enough before
    const HANDLE foreign = CreateEventA(nullptr, TRUE, FALSE, old_name.constData());
    const Token other = { child.token.a, child.token.b + 1 };
    const unsigned long long section = reinterpret_cast<UINT_PTR>(child.section);
    for (const QByteArray & value : { QByteArray("1"), QByteArray(kRecordRow), old_name, QByteArray("0.0.0"), settingOf(section, other), settingOf(~0ull, child.token),
                                      settingOf(reinterpret_cast<UINT_PTR>(foreign), child.token), child.setting() + " ", child.setting() + ".1" })
    {
        const Setting made_up(kChildVariable, value);
        ASSERT_TRUE(openChannel(kRecordRow) == nullptr);
    }
    if (foreign) CloseHandle(foreign);

    const auto without_channel = std::make_shared<ChildRow>(kRecordRow, NoChannel);
    ASSERT_EQ(static_cast<int>(SeamFailed), without_channel->run());
    ASSERT_TRUE(without_channel->launcher == nullptr && without_channel->process == nullptr);
}

TEST(CacheThreadDetach, OnlyOneWholeResultOfTheChildCounts)
{
    for (const Fault fault : { NoResult, CutOffResult, ForeignResult, TwoResults })
    {
        const auto child = std::make_shared<ChildRow>(kRecordRow, fault);
        ASSERT_EQ(static_cast<int>(SeamFailed), child->run());
        ASSERT_TRUE(child->gone && (child->exit_code == Shared || child->exit_code == Separate));   // refused for its result only
    }
}

TEST(CacheThreadDetach, AChildWritesNoCrashForensicsFile)
{
    QTemporaryDir folder;
    ASSERT_TRUE(folder.isValid());
    const Setting install("MLVAPP_CRASH_FORENSICS_AUTOINSTALL", "1");
    const Setting into("MLVAPP_CRASH_FORENSICS_LOG_DIR", folder.path().toLocal8Bit());
    const auto child = std::make_shared<ChildRow>(kControlRow);
    ASSERT_EQ(static_cast<int>(Shared), child->run());
    ASSERT_TRUE(QDir(folder.path()).isEmpty());
}

#else

TEST(CacheThreadDetach, ALeavingCacheThreadNeverSharesItsRecordWithTheNextThread) { SKIP_TEST("winpthreads only"); }
TEST(CacheThreadDetach, ControlAPlainThreadDetachedAfterItsStartSharesItsRecord) { SKIP_TEST("winpthreads only"); }
TEST(CacheThreadDetach, AFailedThreadStartLowersTheCountAndDisableReturns) { SKIP_TEST("winpthreads only"); }
TEST(CacheThreadDetach, AThreadThatCannotBeCreatedDetachedIsNotStarted) { SKIP_TEST("winpthreads only"); }
TEST(CacheThreadDetach, ARowKeepsItsLimitForEveryEndAndEveryPause) { SKIP_TEST("winpthreads only"); }
TEST(CacheThreadDetach, AChildThatStartsLateOrStallsNeverOutlivesItsRow) { SKIP_TEST("winpthreads only"); }
TEST(CacheThreadDetach, OnlyTheChildOfARowEntersChildMode) { SKIP_TEST("winpthreads only"); }
TEST(CacheThreadDetach, OnlyOneWholeResultOfTheChildCounts) { SKIP_TEST("winpthreads only"); }
TEST(CacheThreadDetach, AChildWritesNoCrashForensicsFile) { SKIP_TEST("winpthreads only"); }

#endif
