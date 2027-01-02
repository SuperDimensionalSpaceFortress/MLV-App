// CLIP-OPEN-CACHE-THREAD-HANG-1: opening a clip could hang or crash. add_mlv_cache_thread started a cache thread and then called
// pthread_detach on it. When that thread's function had already ended, winpthreads put its thread record back in the pool while the
// thread was still leaving, so the next thread got the same record and two live threads shared it.
//
// The seam is in this program only: pipeline_tests.pro links with --wrap=pthread_create (and two attribute calls), so
// add_mlv_cache_thread's own create call comes through here. The wrap keeps the starter inside that call until the new thread is in
// its fiber-local-storage callback, which Windows runs at the start of thread exit. Events hold both threads there, never a delay.
//
// THREAD-DETACH-AND-UNBOUNDED-WAITS-1188-1: the two threads that the app starts before its window exists (the CUDA probe and the
// card read) had the same defect. The probe row holds them through the two test hooks of PlaybackBackend, not through the wrap.
//
// Every row that can block runs its body in a child process (ChildRow): the pool of thread records is small there, a broken record
// harms no other row, and a body that stalls is ended with its process.
#include "../common/minitest.h"
#include "../../platform/qt/GpuCardIdentity.h"
#include "../../platform/qt/PlaybackBackend.h"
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
#include <functional>
#include <initializer_list>
#include <memory>
#include <new>
#include <string>
#include <thread>
#include <vector>

extern "C" int __real_pthread_create(pthread_t *, const pthread_attr_t *, void * (*)(void *), void *);
extern "C" int __real_pthread_attr_init(pthread_attr_t *);
extern "C" int __real_pthread_attr_setdetachstate(pthread_attr_t *, int);
bool sliceThreadStartIsRefused(pthread_t * thread);   // test_slice_thread_start.cpp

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
const char kProbeRow[] = "CacheThreadDetach.ALeavingProbeThreadNeverSharesItsRecordWithTheNextThread";
const char kCardReadRow[] = "CacheThreadDetach.ALeavingCardReadThreadNeverSharesItsRecordWithTheNextThread";
const char kRefusedStartRow[] = "CacheThreadDetach.AStartupReadWhoseThreadCannotStartDetachedStartsNone";

using Clock = std::chrono::steady_clock;   // reads the performance counter, which all processes of the machine share

// What a child reports, and its exit code. After the last two it has run no body, and its row reads them as SeamFailed.
enum Verdict { Shared = 40, Separate, SeamFailed, Kept, NotKept, LateStart, NoEndTime };

// What a test of ChildRow itself makes go wrong. The rows about the cache thread use NoFault.
enum Fault
{
    NoFault, NoChannel,
    HoldBeforeStart, HoldInStart, HoldBeforeResume,   // the launcher stops: right before the creation, before it says that this returned, before the resume
    HoldInCreation, HoldInResume,                     // the launcher stops between its check and the call that this permits
    HoldAfterQuestion,                                // the child stops between its question to the clock and its body
    EndTimeMissing, EndTimeDamaged,                   // what the child finds in the channel
    NoMemoryInSetup, NoMemoryInLauncher,              // an allocation fails there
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
    long long ends, ends_check;   // when the limit of the row passes, in nanoseconds of Clock; the second is mixed with the token
    int fault;
    volatile LONG at_fault;   // the fault has been reached
    volatile LONG entered;    // the child runs the body of the row
    volatile LONG results;    // results begun; exactly one counts
    int verdict;
    char text[256];
    Token whole;              // the token again, written last
};

Channel * g_channel = nullptr;   // set in a child only
thread_local int t_injected_throws = 0;   // allocations that ChildRow::allocate failed on this thread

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

[[noreturn]] void endProcess(Verdict verdict, const std::string & text);

// Why a child that reads the clock at now may not run its body; 0 when it may.
int refusalOf(const Channel & channel, long long now)
{
    if (channel.ends_check != (channel.ends ^ static_cast<long long>(channel.token.a))) return NoEndTime;
    return now < channel.ends ? 0 : LateStart;
}

// The child asks the clock once, directly before it enters the body: when the limit has passed at that question, no body runs. A child
// that was in time and is paused after it may enter, or still be in, its body after the limit. Such a run never counts: the row refuses
// every result it observes after the limit, reports SeamFailed and ends the child through the job.
bool isChildOf(const char * row)
{
    g_channel = openChannel(row);
    if (!g_channel) return false;
    const int refusal = refusalOf(*g_channel, Clock::now().time_since_epoch().count());
    if (refusal) endProcess(static_cast<Verdict>(refusal), refusal == LateStart ? "late start" : "no readable end time");
    if (g_channel->fault == HoldAfterQuestion)
        for (InterlockedExchange(&g_channel->at_fault, 1); g_channel->at_fault != 2;) Sleep(1);   // until its row lets it go on
    InterlockedExchange(&g_channel->entered, 1);
    return true;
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

// Each native handle and the view have one of these owners from the moment they exist, so an exception leaks none.
struct Handle
{
    HANDLE raw;
    Handle(HANDLE handle = nullptr) : raw(handle == INVALID_HANDLE_VALUE ? nullptr : handle) {}
    Handle(const Handle &) = delete;
    ~Handle() { if (raw) CloseHandle(raw); }
    Handle & operator=(HANDLE handle) { if (raw) CloseHandle(raw); raw = handle; return *this; }
    operator HANDLE() const { return raw; }
};
struct Unmap { void operator()(Channel * view) const { UnmapViewOfFile(view); } };

// Runs the body of the named row in a child process and gives its verdict; SeamFailed when there is none within the limit.
//
// Windows gives the start of a process no limit, so a launcher thread does it. The child is created suspended and already inside a
// job that ends it when the last handle of the job closes, at the latest with this process. The launcher reads the clock and the state
// right before it creates and right before it resumes the child, and does neither when that reading says no. It can be held after a
// reading, so a child can still be started late; such a child gets its own no from the clock (isChildOf), runs no body and is ended.
struct ChildRow : std::enable_shared_from_this<ChildRow>
{
    enum State { Waiting, Starting, Running, GivenUp };

    const Clock::time_point begin = Clock::now();   // the one begin of the limit
    std::chrono::nanoseconds limit = kRowLimit;
    DWORD cleanup_ms = kWaitMs;       // limit of each of the two waits after the row has given up
    Fault fault;
    Token token = {};
    Handle section;
    std::unique_ptr<Channel, Unmap> channel;
    Handle job, launcher;
    Handle created = CreateEventW(nullptr, TRUE, FALSE, nullptr);   // the start of the process has returned, or there is none
    Handle let_go = CreateEventW(nullptr, TRUE, FALSE, nullptr);    // ends a hold of the launcher
    Handle process;                   // the launcher sets it before created
    std::atomic<int> state{ Waiting };
    int creations = 0, resumes = 0, questions = 0;   // calls that the launcher made, and its questions to the clock (may)
    std::function<std::chrono::nanoseconds()> clock;   // of a test, instead of the real one
    std::wstring command, environment;
    DWORD exit_code = 0;
    bool gone = false;                // proven: the child has ended, or none was and none will be started
    std::string text;

    explicit ChildRow(const char * row, Fault with = NoFault) : fault(with)
    {
        token = { QRandomGenerator::system()->generate64(), QRandomGenerator::system()->generate64() };
        SECURITY_ATTRIBUTES inherited = { sizeof inherited, nullptr, TRUE };
        if (fault != NoChannel) section = CreateFileMappingW(INVALID_HANDLE_VALUE, &inherited, PAGE_READWRITE, 0, sizeof(Channel), nullptr);
        if (section) channel.reset(static_cast<Channel *>(MapViewOfFile(section, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(Channel))));
        if (!channel) return;
        channel->token = token;
        channel->fault = fault;
        std::snprintf(channel->row, sizeof channel->row, "%s", row);

        job = CreateJobObjectW(nullptr, nullptr);
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION ends_with_us = {};
        ends_with_us.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        if (job && !SetInformationJobObject(job, JobObjectExtendedLimitInformation, &ends_with_us, sizeof ends_with_us)) job = nullptr;

        if (job) allocate(NoMemoryInSetup);   // there is a view, a section and a job to release
        command = L"\"" + QDir::toNativeSeparators(QCoreApplication::applicationFilePath()).toStdWString() + L"\" --gtest_filter="
                  + QString::fromLatin1(row).toStdWString();
        QProcessEnvironment variables = QProcessEnvironment::systemEnvironment();
        variables.insert(QString::fromLatin1(kChildVariable), QString::fromLatin1(setting()));
        variables.insert(QStringLiteral("MLVAPP_CRASH_FORENSICS_AUTOINSTALL"), QStringLiteral("0"));   // the child writes no file
        variables.remove(QStringLiteral("MLVAPP_CRASH_FORENSICS_LOG_DIR"));
        for (const QString & variable : variables.toStringList()) environment.append(variable.toStdWString()).push_back(L'\0');
        environment.push_back(L'\0');
    }

    QByteArray setting() const { return settingOf(reinterpret_cast<UINT_PTR>(section.raw), token); }

    // A fault that has been reached puts the clock past the limit, so its test does not wait for the real one.
    std::chrono::nanoseconds elapsed() const
    {
        if (clock) return clock();
        return Clock::now() - begin + (channel->at_fault ? limit : std::chrono::nanoseconds(0));
    }

    int run()
    {
        gone = true;
        text = "the channel, the job or an event of the child was not created";
        if (!channel || !job || !created || !let_go) return SeamFailed;
        if (fault != EndTimeMissing) channel->ends_check = (channel->ends = (begin + limit).time_since_epoch().count()) ^ static_cast<long long>(token.a);
        if (fault == EndTimeDamaged) channel->ends += kRowLimit.count();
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
        try { (*self)->launch(); }
        catch (...) { SetEvent((*self)->created); }   // before any creation: the row finds no process and gives SeamFailed
        return 0;
    }

    void hold(Fault here)
    {
        if (fault != here) return;
        InterlockedExchange(&channel->at_fault, 1);
        WaitForSingleObject(let_go, 2 * kWaitMs);
    }

    void allocate(Fault here) const   // the next allocation fails
    {
        if (fault != here) return;
        InterlockedExchange(&channel->at_fault, 1);
        ++t_injected_throws;   // outlives a construction that fails here, which the channel does not
        throw std::bad_alloc();
    }
    // Asked right before a call: whether, at this question, the limit had not passed and the row had not given up.
    bool may(int from, int to) { ++questions; return elapsed() < limit && state.compare_exchange_strong(from, to); }
    bool held(Fault here) { hold(here); return true; }

    void launch()
    {
        PROCESS_INFORMATION child = {};
        if (createSuspended(&child))
        {
            channel->process = child.dwProcessId;
            process = child.hProcess;
        }
        const Handle thread = child.hThread;
        hold(HoldInStart);
        SetEvent(created);
        if (!process) return;
        hold(HoldBeforeResume);
        if (may(Starting, Running) && held(HoldInResume) && ++resumes && ResumeThread(thread) != static_cast<DWORD>(-1)) return;
        TerminateProcess(process, SeamFailed);
        WaitForSingleObject(process, kWaitMs);
    }

    // The child gets two handles, the channel and the null device: it cannot keep an output pipe of this process open.
    bool createSuspended(PROCESS_INFORMATION * child)
    {
        SECURITY_ATTRIBUTES inherited = { sizeof inherited, nullptr, TRUE };
        const Handle nothing = CreateFileW(L"NUL", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &inherited, OPEN_EXISTING, 0, nullptr);
        if (!nothing) return false;
        constexpr DWORD_PTR kInsideJobs = ProcThreadAttributeValue(13, FALSE, TRUE, FALSE);   // PROC_THREAD_ATTRIBUTE_JOB_LIST, not in this toolchain
        HANDLE handles[] = { section, nothing };
        STARTUPINFOEXW with = {};
        with.StartupInfo.cb = sizeof with;
        with.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
        with.StartupInfo.hStdInput = with.StartupInfo.hStdOutput = with.StartupInfo.hStdError = nothing;
        SIZE_T size = 0;
        InitializeProcThreadAttributeList(nullptr, 2, 0, &size);
        allocate(NoMemoryInLauncher);
        std::vector<char> storage(size);
        with.lpAttributeList = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(storage.data());
        bool started = false;
        hold(HoldBeforeStart);
        if (InitializeProcThreadAttributeList(with.lpAttributeList, 2, 0, &size))
        {
            started = UpdateProcThreadAttribute(with.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, handles, sizeof handles, nullptr, nullptr)
                      && UpdateProcThreadAttribute(with.lpAttributeList, 0, kInsideJobs, &job.raw, sizeof job.raw, nullptr, nullptr)
                      && may(Waiting, Starting) && held(HoldInCreation) && ++creations
                      && CreateProcessW(nullptr, &command[0], nullptr, nullptr, TRUE,
                                        CREATE_SUSPENDED | DETACHED_PROCESS | CREATE_UNICODE_ENVIRONMENT | EXTENDED_STARTUPINFO_PRESENT,
                                        &environment[0], nullptr, &with.StartupInfo, child);
            DeleteProcThreadAttributeList(with.lpAttributeList);
        }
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
std::atomic<void (*)()> g_after_next_create{ nullptr };   // runs on the starter, inside the next create call that succeeds
thread_local FailingCall t_failing_call = NoCall;
thread_local int t_started = 0;        // threads that this thread started while a call was set to fail
thread_local int t_refused = 0;        // calls of this thread that a wrap let fail

// True when this is the call that is set to fail on this thread; the refusal is counted.
bool refuses(FailingCall call)
{
    if (t_failing_call != call) return false;
    ++t_refused;
    return true;
}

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

void prepareLeaving(LeavingThread & leaving)
{
    leaving.fls = FlsAlloc(onLeave);
    if (leaving.fls == FLS_OUT_OF_INDEXES) endProcess(SeamFailed, "no fiber-local-storage slot");
    // Without look the leaving thread would not wait for the next one, and the answer would read as not shared.
    if (!leaving.leaving || !leaving.look || !leaving.looked) endProcess(SeamFailed, "an event of the leaving thread was not created");
}

// The thread is held at its exit and its starter is done with it: reports whether it still used its record after the next thread got it.
[[noreturn]] void reportHeldThread(LeavingThread & leaving)
{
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

// Runs start(), which must create one thread, and reports whether that thread still used its record after the next thread got it.
template <typename Start>
[[noreturn]] void reportSharedRecord(Start start)
{
    LeavingThread leaving;
    prepareLeaving(leaving);
    g_hold_next = &leaving;
    start();
    if (g_hold_next.exchange(nullptr)) endProcess(SeamFailed, "no thread was created through the wrap");
    reportHeldThread(leaving);
}

LeavingThread * g_probe_thread = nullptr;   // set before the probe thread is started
std::atomic<int> g_install_checks{ 0 };

int installCheckThatIsCounted()   // on the probe thread; 0: not installed, so this check is all that the thread does
{
    ++g_install_checks;
    return 0;
}

int installCheckOfTheLeavingThread()
{
    g_probe_thread->record = pthread_getclean();
    FlsSetValue(g_probe_thread->fls, g_probe_thread);
    return installCheckThatIsCounted();
}

void waitUntilTheProbeThreadLeaves()   // on the starter, right after the start
{
    g_probe_thread->held = WaitForSingleObject(g_probe_thread->leaving, kWaitMs) == WAIT_OBJECT_0;
}

bool g_probe_missed_the_create = false;

// Without this result a slow probe thread could reach its exit between the two holds: a detach right after the create would then have
// come before the exit, and the row would read as separate although it never tried the fault.
void waitInsideTheCreate()
{
    g_probe_missed_the_create = WaitForSingleObject(g_probe_thread->leaving, kWaitMs) != WAIT_OBJECT_0;
}

// The preset turned on in a fresh process observes CUDA once and reads neither the settings nor the display adapters. The starter is held
// twice: by the hook, and before that inside the create call when it comes through the wrap. A std::thread does not. The second hold
// shows a detach that follows the create at once, before the hook runs.
[[noreturn]] void reportProbeThread()
{
    LeavingThread leaving;
    prepareLeaving(leaving);
    g_probe_thread = &leaving;
    playback_backend::setInstalledCheckForTesting(installCheckOfTheLeavingThread);
    playback_backend::setBeforeDetachForTesting(waitUntilTheProbeThreadLeaves);
    g_after_next_create = waitInsideTheCreate;
    playback_backend::profilingPresetChanged(true);
    g_after_next_create = nullptr;
    if (g_install_checks != 1) endProcess(SeamFailed, "the install check did not run once: " + std::to_string(g_install_checks));
    if (g_probe_missed_the_create) endProcess(SeamFailed, "the probe thread did not reach its exit while the create call was held");
    if (!leaving.held) endProcess(SeamFailed, "the hook after the start did not run, or the probe thread did not reach its exit within the limit");
    if (!leaving.record) endProcess(SeamFailed, "the probe thread stored no record");
    const int installed = playback_backend::sessionProbe().installed;
    if (installed != 0) endProcess(SeamFailed, "the session did not take the answer of the probe thread: installed=" + std::to_string(installed));
    reportHeldThread(leaving);
}

int g_card_hook_runs = 0;

// A limit of 0 ms: the thread ends without a read. The hook of the card read is checked here because no other row uses it.
void readCardsAndCheckTheHook()
{
    GpuCardIdentity::setBeforeDetachForTesting([]() { ++g_card_hook_runs; });
    (void)GpuCardIdentity::readNvidiaCards(0);
    if (g_card_hook_runs != 1) endProcess(SeamFailed, "the hook after the start did not run once: " + std::to_string(g_card_hook_runs));
}

// Runs read() on a thread that cannot be started detached because of call. The install check is looked at first: it runs only on a
// started probe thread, and it also sees a thread that did not come through the wrap.
template <typename Read>
void refuseStart(FailingCall call, Read read)
{
    t_started = t_refused = 0;
    t_failing_call = call;
    read();
    t_failing_call = NoCall;
    const std::string at = "failing_call=" + std::to_string(call);
    if (g_install_checks != 0 || t_started != 0)
        endProcess(NotKept, at + " install_checks=" + std::to_string(g_install_checks) + " started=" + std::to_string(t_started));
    if (t_refused != 1) endProcess(SeamFailed, at + " was not made once: refused=" + std::to_string(t_refused));
}

[[noreturn]] void reportRefusedStartupReads()
{
    playback_backend::setInstalledCheckForTesting(installCheckThatIsCounted);
    for (const FailingCall call : { AttrInit, AttrSetDetached, Create })
    {
        refuseStart(call, []() { playback_backend::profilingPresetChanged(true); });
        const QString reason = playback_backend::sessionProbe().reason;
        if (reason != QStringLiteral("probe thread not started")) endProcess(SeamFailed, "the reason of the probe is: " + reason.toStdString());
        bool complete = true;
        refuseStart(call, [&complete]() { complete = GpuCardIdentity::readNvidiaCardInventory(2000).complete; });
        if (complete) endProcess(SeamFailed, "a card read without a thread reads complete");
    }
    endProcess(Kept, "");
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
        t_started = t_refused = 0;
        t_failing_call = call;
        add_mlv_cache_thread(video);
        t_failing_call = NoCall;
        const int count = mlvCacheWorkerCount(video);
        if (t_started != 0 || count != 0)
        {
            endProcess(NotKept, "failing_call=" + std::to_string(call) + " started=" + std::to_string(t_started) + " count=" + std::to_string(count));
        }
        // A start that never made the call (a clip that takes no thread, a wrap that is not linked) can leave 0 and 0 as well.
        if (t_refused != 1) endProcess(SeamFailed, "failing_call=" + std::to_string(call) + " was not made once: refused=" + std::to_string(t_refused));
        disableMlvCaching(video);
        freeMlvObject(video);
    }
    endProcess(Kept, "");
}
} // namespace

extern "C" int __wrap_pthread_create(pthread_t * thread, const pthread_attr_t * attr, void * (*body)(void *), void * argument)
{
    if (sliceThreadStartIsRefused(thread)) return EAGAIN;
    if (refuses(Create)) return EAGAIN;
    if (t_failing_call != NoCall) ++t_started;
    LeavingThread * leaving = g_hold_next.exchange(nullptr);
    if (!leaving)
    {
        const int created = __real_pthread_create(thread, attr, body, argument);
        void (*const after)() = created == 0 ? g_after_next_create.exchange(nullptr) : nullptr;
        if (after) after();
        return created;
    }
    leaving->body = body;
    leaving->argument = argument;
    const int result = __real_pthread_create(thread, attr, leavingBody, leaving);
    if (result == 0) leaving->held = WaitForSingleObject(leaving->leaving, kWaitMs) == WAIT_OBJECT_0;
    return result;
}

extern "C" int __wrap_pthread_attr_init(pthread_attr_t * attr)
{
    return refuses(AttrInit) ? ENOMEM : __real_pthread_attr_init(attr);
}

extern "C" int __wrap_pthread_attr_setdetachstate(pthread_attr_t * attr, int state)
{
    return refuses(AttrSetDetached) ? EINVAL : __real_pthread_attr_setdetachstate(attr, state);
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

// THREAD-DETACH-AND-UNBOUNDED-WAITS-1188-1: the CUDA probe thread can be a file check only and end before its starter goes on.
TEST(CacheThreadDetach, ALeavingProbeThreadNeverSharesItsRecordWithTheNextThread)
{
    if (isChildOf(kProbeRow)) reportProbeThread();
    const auto child = std::make_shared<ChildRow>(kProbeRow);
    const int verdict = child->run();
    minitest::note_assertion();
    if (verdict == Shared) FAIL_WITH("two live threads share one thread record", child->text);
    if (verdict != Separate) FAIL_WITH("the seam did not work", child->text);
}

// This row holds the thread through the wrap, so it says nothing about a std::thread, which is created inside libstdc++ and never
// comes through the wrap ("the seam did not work").
TEST(CacheThreadDetach, ALeavingCardReadThreadNeverSharesItsRecordWithTheNextThread)
{
    if (isChildOf(kCardReadRow)) reportSharedRecord(readCardsAndCheckTheHook);
    const auto child = std::make_shared<ChildRow>(kCardReadRow);
    const int verdict = child->run();
    minitest::note_assertion();
    if (verdict == Shared) FAIL_WITH("two live threads share one thread record", child->text);
    if (verdict != Separate) FAIL_WITH("the seam did not work", child->text);
}

TEST(CacheThreadDetach, AStartupReadWhoseThreadCannotStartDetachedStartsNone)
{
    if (isChildOf(kRefusedStartRow)) reportRefusedStartupReads();
    const auto child = std::make_shared<ChildRow>(kRefusedStartRow);
    const int verdict = child->run();
    minitest::note_assertion();
    if (verdict == NotKept) FAIL_WITH("a thread was started although it could not be created detached", child->text);
    if (verdict != Kept) FAIL_WITH("a start that was refused does not read as one, or the seam did not work", child->text);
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
    for (const nanoseconds elapsed : { kRowLimit, (nanoseconds::max)() })   // no wait begins once a reading shows that the limit has passed
    {
        bool waited = false;
        ASSERT_FALSE(endsWithin(kRowLimit, [&]() { return elapsed; }, [&](DWORD) -> DWORD { waited = true; return WAIT_OBJECT_0; }));
        ASSERT_FALSE(waited);
    }
}

namespace
{
// A test reads the channel of a row through this: a row whose channel was not created or mapped has none, and its test fails by name.
const Channel & channelOf(const ChildRow & child)
{
    if (!child.channel) FAIL_WITH("the channel of the row was not created", child.text);
    return *child.channel;
}

// True when the launcher thread has ended and no process of the row is left. let_go is set first: a held launcher goes on, late.
bool leavesNothing(ChildRow & child, DWORD wait_ms = kWaitMs)
{
    SetEvent(child.let_go);
    if (WaitForSingleObject(child.launcher, wait_ms) != WAIT_OBJECT_0) return false;
    return !child.process || WaitForSingleObject(child.process, wait_ms) == WAIT_OBJECT_0;
}

struct Setting   // of this process, until the end of the scope
{
    const char * name;
    const bool was_set;
    const QByteArray before;
    // A value that did not take would give the empty result that a test expects of it.
    Setting(const char * variable, const QByteArray & value) : name(variable), was_set(qEnvironmentVariableIsSet(variable)), before(qgetenv(variable)) { ASSERT_TRUE(qputenv(name, value) && qgetenv(name) == value); }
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
        ASSERT_EQ(1, channelOf(*child).at_fault);
        ASSERT_EQ(fault != HoldInStart, child->gone);
        ASSERT_TRUE(leavesNothing(*child));
        ASSERT_EQ(fault == HoldBeforeStart ? 1 : 2, child->questions);   // 2: its creation gave a process
        ASSERT_EQ(fault == HoldBeforeStart ? 0 : 1, child->creations);
        ASSERT_EQ(fault == StallInSetup || fault == LifecyclePauseLeftOn ? 1 : 0, child->resumes);
        ASSERT_EQ(fault == StallInSetup || fault == LifecyclePauseLeftOn, channelOf(*child).entered == 1);
    }
    // Without a fault: a limit that passes at any point of the start or of the body.
    for (const int limit_ms : { 0, 5, 20, 80, 320 })
    {
        const auto child = std::make_shared<ChildRow>(kFailedStartRow);
        child->limit = std::chrono::milliseconds(limit_ms);
        const int verdict = child->run();
        ASSERT_TRUE(verdict == Kept || verdict == SeamFailed);
        ASSERT_TRUE(leavesNothing(*child));
        ASSERT_TRUE(child->questions >= 1);   // the launcher got as far as its check
    }
}

// Here the launcher runs first: run() waits for its end before it reads the clock. The launcher reads at_creation, then at_resume, and
// the row gives up at the reading with the number gives_up_at. The launcher is never paused between a reading and its call here.
void checkLauncherFirst(std::chrono::nanoseconds limit, std::chrono::nanoseconds at_creation, std::chrono::nanoseconds at_resume, int gives_up_at = 0)
{
    const auto child = std::make_shared<ChildRow>(kFailedStartRow);
    child->limit = limit;
    bool slow = false;   // the wait for the launcher gave up, so it did not run first
    child->clock = [=, &slow, row = child.get(), row_thread = GetCurrentThreadId(), readings = 0]() mutable {
        if (GetCurrentThreadId() == row_thread) return slow |= WaitForSingleObject(row->launcher, 6 * kWaitMs) != WAIT_OBJECT_0, (std::max)(limit, at_resume) + std::chrono::milliseconds(100);
        if (++readings == gives_up_at) row->state = ChildRow::GivenUp;
        return readings == 1 ? at_creation : at_resume;
    };
    ASSERT_EQ(static_cast<int>(SeamFailed), child->run());
    const Channel & channel = channelOf(*child);
    if (slow) FAIL_WITH("the launcher had not ended: it did not run first", child->text);
    const int creations = at_creation < limit && gives_up_at != 1, resumes = creations && at_resume < limit && gives_up_at != 2;
    // One question before the creation, and one before the resume of a process that it gave. Else the zeros below prove nothing.
    if (child->questions != 1 + creations) FAIL_WITH("the launcher did not run, or did not ask its clock before each of its calls", child->text);
    ASSERT_EQ(creations, child->creations);
    ASSERT_EQ(resumes, child->resumes);
    ASSERT_TRUE(child->gone && channel.entered <= resumes);
}

TEST(CacheThreadDetach, NothingIsCreatedOrResumedPastTheLimitWhoeverRunsFirst)
{
    using std::chrono::nanoseconds;
    std::vector<nanoseconds> times = { nanoseconds(0), kRowLimit - nanoseconds(1), kRowLimit + nanoseconds(1) };
    for (int ms = -1000; ms <= 1000; ms += 250) times.push_back(kRowLimit + std::chrono::milliseconds(ms));
    for (const nanoseconds at_creation : times)
        for (const nanoseconds at_resume : times) if (at_resume >= at_creation) checkLauncherFirst(kRowLimit, at_creation, at_resume);
    checkLauncherFirst(nanoseconds(0), nanoseconds(0), nanoseconds(0));
    for (const int gives_up_at : { 1, 2 }) checkLauncherFirst(kRowLimit, nanoseconds(0), nanoseconds(0), gives_up_at);
}

// The launcher is held after its first or second yes until the limit has really passed. The clock of the row's own thread stands still,
// so only the child can notice. A creation that is late is caught by the second check of the launcher.
TEST(CacheThreadDetach, ALateChildRunsNoBodyWhereverItsLauncherWasHeld)
{
    using std::chrono::nanoseconds;
    for (const int yes : { 1, 2 })
        for (const int limit_ms : { 1, 20, 200 })
            for (const int past_ms : { 0, 1, 50 })
            {
                const auto child = std::make_shared<ChildRow>(kFailedStartRow, yes == 1 ? HoldInCreation : HoldInResume);
                child->limit = std::chrono::milliseconds(limit_ms);
                child->clock = [=, row = child.get(), row_thread = GetCurrentThreadId(), readings = 0]() mutable -> nanoseconds {
                    if (GetCurrentThreadId() != row_thread) return readings++ < yes ? nanoseconds(0) : Clock::now() - row->begin;
                    for (const auto until = row->begin + std::chrono::milliseconds(limit_ms + past_ms); Clock::now() < until;) std::this_thread::sleep_until(until);   // it can wake early
                    return leavesNothing(*row, 6 * kWaitMs) ? nanoseconds(0) : row->limit;   // a late child may be slow to start
                };
                ASSERT_EQ(static_cast<int>(SeamFailed), child->run());
                ASSERT_TRUE(channelOf(*child).at_fault == 1 && child->creations == 1 && child->resumes == yes - 1);
                ASSERT_EQ(0, channelOf(*child).entered);
                ASSERT_EQ(static_cast<DWORD>(yes == 1 ? SeamFailed : LateStart), child->exit_code);
            }
}

// The child asks in time and is then held at its pause; the row fails unless it got there. The first arm lets it go at the look before
// the wait for it, and that look, made after its end, is past the limit. The second lets it go there too, but that look still reads 0:
// only the look that observes the end is late. The third never lets it go: the look is past the limit and the job ends the child.
TEST(CacheThreadDetach, AChildPausedAfterItsQuestionNeverCounts)
{
    using std::chrono::nanoseconds;
    enum { EndsBeforeTheLook, EndsAtTheLook, HeldThroughTheLook };
    for (const int when : { EndsBeforeTheLook, EndsAtTheLook, HeldThroughTheLook })
    {
        const auto child = std::make_shared<ChildRow>(kFailedStartRow, HoldAfterQuestion);
        bool paused = false, slow = false;   // seen at the first look, before any release; the released child outlasted its wait
        child->clock = [=, &paused, &slow, row = child.get(), row_thread = GetCurrentThreadId(), looks = 0]() mutable -> nanoseconds {
            if (GetCurrentThreadId() != row_thread) return nanoseconds(0);
            if (++looks == 1) for (const auto until = Clock::now() + kRowLimit; row->channel->at_fault != 1 && Clock::now() < until;) Sleep(1);
            if (looks == 1) paused = row->channel->at_fault == 1;
            if (looks == 3 && when != HeldThroughTheLook)   // the look before the wait for the child
            {
                InterlockedExchange(&row->channel->at_fault, 2);   // it goes on, and has ended when this look returns
                slow = WaitForSingleObject(row->process, 6 * kWaitMs) != WAIT_OBJECT_0;
            }
            return looks > (when == EndsAtTheLook ? 3 : 2) ? row->limit + nanoseconds(1) : nanoseconds(0);
        };
        ASSERT_EQ(static_cast<int>(SeamFailed), child->run());
        if (!paused) FAIL_WITH("the pause was never reached", child->text);
        if (slow) FAIL_WITH("the released child was slow: it had not ended within its wait", child->text);
        ASSERT_TRUE(child->gone && leavesNothing(*child));
        const int ran = when != HeldThroughTheLook;
        ASSERT_TRUE(child->channel->entered == ran && child->channel->results == ran);
        DWORD code = 0;   // a result that ran is whole and matches its exit code
        ASSERT_TRUE(GetExitCodeProcess(child->process, &code) && verdictOf(code, *child->channel, child->token) == (ran ? Kept : SeamFailed));
        ASSERT_TRUE(ran || code == static_cast<DWORD>(SeamFailed));   // a held child was ended by the job, not by itself
    }
}

TEST(CacheThreadDetach, AChildNeedsAReadableEndTimeThatIsStillAhead)
{
    const long long ends = 3600000000000;
    const Channel channel = { { 1, 2 }, 0, "", ends, ends ^ 1, NoFault, 0, 0, 0, 0, "", {} };
    for (int step = 0; step <= 40; ++step)   // 25 ms each: the clock 1 ns to 1 s before the end time, and from the end time to 1 s after it
    {
        ASSERT_EQ(0, refusalOf(channel, ends - 1 - step * 25000000LL));
        ASSERT_EQ(static_cast<int>(LateStart), refusalOf(channel, ends + step * 25000000LL));
    }
    for (const Fault fault : { EndTimeMissing, EndTimeDamaged })
    {
        const auto child = std::make_shared<ChildRow>(kFailedStartRow, fault);
        ASSERT_EQ(static_cast<int>(SeamFailed), child->run());
        ASSERT_TRUE(child->gone && channelOf(*child).entered == 0 && child->exit_code == NoEndTime);
    }
}

// A leak shows in every try. A try in which another thread of this process opens or closes a handle is repeated.
TEST(CacheThreadDetach, AFailedAllocationLeaksNoHandleAndEndsNothing)
{
    for (const Fault fault : { NoMemoryInSetup, NoMemoryInLauncher })
    {
        DWORD before = 0, after = 1;
        for (int i = 0; i < 10 && before != after; ++i)
        {
            ASSERT_TRUE(GetProcessHandleCount(GetCurrentProcess(), &before));
            const int throws_before = t_injected_throws;
            try
            {
                const auto child = std::make_shared<ChildRow>(kFailedStartRow, fault);
                ASSERT_TRUE(fault == NoMemoryInLauncher && child->run() == SeamFailed && child->gone && child->creations == 0 && leavesNothing(*child));
                if (channelOf(*child).at_fault != 1) FAIL_WITH("the launcher did not reach the allocation that has to fail", child->text);
            }
            catch (const std::bad_alloc &)
            {
                ASSERT_TRUE(fault == NoMemoryInSetup);
                // Another allocation can fail first, and then the row never held what this test is about.
                if (t_injected_throws != throws_before + 1) FAIL_WITH("the setup did not reach the allocation that has to fail", "");
            }
            ASSERT_TRUE(GetProcessHandleCount(GetCurrentProcess(), &after));
        }
        ASSERT_EQ(before, after);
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
    const Handle foreign = CreateEventA(nullptr, TRUE, FALSE, old_name.constData());
    ASSERT_TRUE(foreign != nullptr);   // else the setting that names its handle names nothing
    const Token other = { child.token.a, child.token.b + 1 };
    const unsigned long long section = reinterpret_cast<UINT_PTR>(child.section.raw);
    for (const QByteArray & value : { QByteArray("1"), QByteArray(kRecordRow), old_name, QByteArray("0.0.0"), settingOf(section, other), settingOf(~0ull, child.token),
                                      settingOf(reinterpret_cast<UINT_PTR>(foreign.raw), child.token), child.setting() + " ", child.setting() + ".1" })
    {
        const Setting made_up(kChildVariable, value);
        ASSERT_TRUE(openChannel(kRecordRow) == nullptr);
    }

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

TEST(CacheThreadDetach, AWholeResultCountsOnlyWithItsOwnExitCode)
{
    const Token token = { 1, 2 };
    for (const int verdict : { Shared - 1, static_cast<int>(Shared), static_cast<int>(Separate), static_cast<int>(LateStart), static_cast<int>(NoEndTime) })
    {
        const Channel channel = { token, 0, "", 0, 0, NoFault, 0, 1, 1, verdict, "", token };   // one whole result
        const bool known = verdict == Shared || verdict == Separate;                       // control: these two count
        ASSERT_EQ(known ? verdict : static_cast<int>(SeamFailed), verdictOf(static_cast<DWORD>(verdict), channel, token));
        ASSERT_EQ(static_cast<int>(SeamFailed), verdictOf(verdict == Separate ? Shared : Separate, channel, token));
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
    ASSERT_TRUE(child->environment.find(std::wstring(L"MLVAPP_CRASH_FORENSICS_AUTOINSTALL=0") + L'\0') != std::wstring::npos);   // else into the standard folder
}

#else

TEST(CacheThreadDetach, ALeavingCacheThreadNeverSharesItsRecordWithTheNextThread) { SKIP_TEST("winpthreads only"); }
TEST(CacheThreadDetach, ControlAPlainThreadDetachedAfterItsStartSharesItsRecord) { SKIP_TEST("winpthreads only"); }
TEST(CacheThreadDetach, AFailedThreadStartLowersTheCountAndDisableReturns) { SKIP_TEST("winpthreads only"); }
TEST(CacheThreadDetach, AThreadThatCannotBeCreatedDetachedIsNotStarted) { SKIP_TEST("winpthreads only"); }
TEST(CacheThreadDetach, ALeavingProbeThreadNeverSharesItsRecordWithTheNextThread) { SKIP_TEST("winpthreads only"); }
TEST(CacheThreadDetach, ALeavingCardReadThreadNeverSharesItsRecordWithTheNextThread) { SKIP_TEST("winpthreads only"); }
TEST(CacheThreadDetach, AStartupReadWhoseThreadCannotStartDetachedStartsNone) { SKIP_TEST("winpthreads only"); }
TEST(CacheThreadDetach, ARowKeepsItsLimitForEveryEndAndEveryPause) { SKIP_TEST("winpthreads only"); }
TEST(CacheThreadDetach, AChildThatStartsLateOrStallsNeverOutlivesItsRow) { SKIP_TEST("winpthreads only"); }
TEST(CacheThreadDetach, NothingIsCreatedOrResumedPastTheLimitWhoeverRunsFirst) { SKIP_TEST("winpthreads only"); }
TEST(CacheThreadDetach, ALateChildRunsNoBodyWhereverItsLauncherWasHeld) { SKIP_TEST("winpthreads only"); }
TEST(CacheThreadDetach, AChildPausedAfterItsQuestionNeverCounts) { SKIP_TEST("winpthreads only"); }
TEST(CacheThreadDetach, AChildNeedsAReadableEndTimeThatIsStillAhead) { SKIP_TEST("winpthreads only"); }
TEST(CacheThreadDetach, AFailedAllocationLeaksNoHandleAndEndsNothing) { SKIP_TEST("winpthreads only"); }
TEST(CacheThreadDetach, OnlyTheChildOfARowEntersChildMode) { SKIP_TEST("winpthreads only"); }
TEST(CacheThreadDetach, OnlyOneWholeResultOfTheChildCounts) { SKIP_TEST("winpthreads only"); }
TEST(CacheThreadDetach, AWholeResultCountsOnlyWithItsOwnExitCode) { SKIP_TEST("winpthreads only"); }
TEST(CacheThreadDetach, AChildWritesNoCrashForensicsFile) { SKIP_TEST("winpthreads only"); }

#endif
