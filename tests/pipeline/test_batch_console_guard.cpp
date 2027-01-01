/* BATCH-LOGGER-STDERR-READER-GONE-1: a batch run whose console reader is gone, or open and not reading.
 *
 * Each row starts this executable again as the batch process (batchConsoleTestChild) with native pipes made here. The
 * parent keeps the only deadline that counts: a child that passes it is ended with everything it started, and the row is
 * red. A stuck reader is a real pipe filled until it takes no byte more, with its read end open and never read.
 * tools/testing/batch_console_readers.py runs the same two faults against the built app. */
#include "batch_console_test_child.h"

#include "../../platform/qt/CrashForensics.h"
#include "../../src/batch/BatchConsoleGuard.h"
#include "../../src/batch/BatchLogger.h"
#include "../../src/batch/BatchProgressJson.h"
#include "../common/minitest.h"

#include <QCoreApplication>
#include <QDir>
#include <QDirIterator>
#include <QElapsedTimer>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QProcess>
#include <QRegularExpression>
#include <QTemporaryDir>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <future>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

#ifdef Q_OS_WIN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <fcntl.h>
#include <io.h>
#else
#include <cerrno>
#include <csignal>
#include <fcntl.h>
#include <unistd.h>
#endif

namespace {

const char kChildOption[] = "--batch-console-child";
const char kError[] = "[BATCH] ERROR: --input and --output are required.\n\n";
const char kTrace[] = "[BATCH] WARNING STREAM_DISABLED ";

/* ---- pipes ---- */

#ifdef Q_OS_WIN
typedef HANDLE End;
const End kNoEnd = nullptr;
void closeEnd(End e) { if( e ) CloseHandle(e); }
bool makePipe(End *reader, End *writer) { return CreatePipe(reader, writer, nullptr, 4096) != 0; }
QByteArray signalState() { return QByteArray(); }
long readEnd(End e, char *data, int size)
{
    DWORD got = 0;
    return ReadFile(e, data, static_cast<DWORD>(size), &got, nullptr) ? static_cast<long>(got) : -1;
}
/* until it takes no byte more; then a write waits again */
void fill(End writer)
{
    DWORD mode = PIPE_NOWAIT;
    SetNamedPipeHandleState(writer, &mode, nullptr, nullptr);
    const std::string block(512, 'f');
    for( const DWORD size : { 512u, 1u } )
        for( DWORD done = 1; done > 0; )
            if( !WriteFile(writer, block.data(), size, &done, nullptr) ) break;
    mode = PIPE_WAIT;
    SetNamedPipeHandleState(writer, &mode, nullptr, nullptr);
}
int standardErrorFd() { return _fileno(stderr); }
int dupFd(int fd) { return _dup(fd); }
void closeFd(int fd) { _close(fd); }
void putUnderStderr(int fd) { _dup2(fd, standardErrorFd()); }
int fdOf(End e) { return _open_osfhandle(reinterpret_cast<intptr_t>(e), _O_BINARY); }
/* what this process and the pipe under stderr were given by the parent */
QByteArray inheritedState()
{
    DWORD mode = 0;
    GetNamedPipeHandleStateW(reinterpret_cast<HANDLE>(_get_osfhandle(standardErrorFd())), &mode, nullptr, nullptr, nullptr, nullptr, 0);
    return "pipe " + QByteArray::number(static_cast<int>(mode & PIPE_NOWAIT));
}
int openHandles()
{
    DWORD count = 0;
    return GetProcessHandleCount(GetCurrentProcess(), &count) ? static_cast<int>(count) : -1;
}
#else
typedef int End;
const End kNoEnd = -1;
void closeEnd(End e) { if( e >= 0 ) ::close(e); }
bool makePipe(End *reader, End *writer)
{
    int ends[2];
    if( ::pipe(ends) != 0 ) return false;
    for( const int e : ends ) ::fcntl(e, F_SETFD, FD_CLOEXEC);
    *reader = ends[0];
    *writer = ends[1];
    return true;
}
long readEnd(End e, char *data, int size) { return static_cast<long>(::read(e, data, static_cast<size_t>(size))); }
void fill(End writer)
{
    const int flags = ::fcntl(writer, F_GETFL);
    ::fcntl(writer, F_SETFL, flags | O_NONBLOCK);
    const std::string block(4096, 'f');
    for( const size_t size : { size_t(4096), size_t(1) } )
        while( ::write(writer, block.data(), size) > 0 ) {}
    ::fcntl(writer, F_SETFL, flags);
}
int standardErrorFd() { return STDERR_FILENO; }
int dupFd(int fd) { return ::fcntl(fd, F_DUPFD_CLOEXEC, 3); }
void closeFd(int fd) { ::close(fd); }
void putUnderStderr(int fd) { ::dup2(fd, STDERR_FILENO); }
int fdOf(End e) { return e; }
QByteArray inheritedState()
{
    return "flags " + QByteArray::number(::fcntl(STDERR_FILENO, F_GETFL) & ~O_ACCMODE);
}
/* the signal state of the calling thread and of the process */
QByteArray signalState()
{
    sigset_t mask;
    ::pthread_sigmask(SIG_SETMASK, nullptr, &mask);
    struct sigaction now;
    ::sigaction(SIGPIPE, nullptr, &now);
    QByteArray state = now.sa_handler == SIG_DFL ? "default" : now.sa_handler == SIG_IGN ? "ignored" : "handled";
    for( int s = 1; s < 32; ++s ) if( ::sigismember(&mask, s) == 1 ) state += " " + QByteArray::number(s);
    return state;
}
int openHandles() { return static_cast<int>(QDir(QStringLiteral("/dev/fd")).entryList(QDir::AllEntries | QDir::System).size()); }
#endif

QByteArray readAll(End reader)
{
    QByteArray all;
    char data[8192];
    for( long got = 0; (got = readEnd(reader, data, sizeof data)) > 0; ) all.append(data, static_cast<qsizetype>(got));
    return all;
}

QByteArray fileBytes(const QString &path)
{
    QFile f(path);
    return f.open(QIODevice::ReadOnly | QIODevice::Text) ? f.readAll() : QByteArray(); /* \r\n of this platform as \n */
}

QByteArray unixLines(QByteArray bytes) { return bytes.replace("\r\n", "\n"); }

void writeFile(const QString &path, const QByteArray &bytes)
{
    QFile f(path);
    if( f.open(QIODevice::WriteOnly) ) f.write(bytes);
}

QByteArray helpText()
{
    QByteArray text("Usage: MLVApp --batch\n\nOptions:\n");
    for( int i = 0; i < 90; ++i ) text += "  --option-" + QByteArray::number(i) + " <value>  what this option is for\n";
    return text + "\n";
}

/* ---- the child: what a batch process does, in the order main() and runBatch() do it ---- */

std::string s_taken;          /* partial capacity: what the stand-in for a pipe took */
std::size_t s_room = 160;
std::size_t s_mostPerWrite = 4096;
bool s_endsInError = false;

long partialWrite(batch_console_guard::Stream stream, const char *data, std::size_t size)
{
    if( stream == batch_console_guard::Stream::Stdout ) return static_cast<long>(size);
    const std::size_t part = std::min(std::min(size, s_room), s_mostPerWrite);
    if( part == 0 )
    {
        if( s_endsInError ) return -2;
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        return 0;
    }
    s_taken.append(data, part);
    s_room -= part;
    return static_cast<long>(part);
}

/* stderr's reader takes nothing; stdout's takes nothing in the first 78 ms, of the 90 that are left for it then */
std::chrono::steady_clock::time_point s_stdoutOpens;
long lateStdoutWrite(batch_console_guard::Stream stream, const char *data, std::size_t size)
{
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
    if( stream == batch_console_guard::Stream::Stderr ) return 0;
    const std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now();
    if( s_stdoutOpens == std::chrono::steady_clock::time_point() ) s_stdoutOpens = now + std::chrono::milliseconds(78);
    if( now < s_stdoutOpens ) return 0;
    s_taken.append(data, size);
    return static_cast<long>(size);
}

/* stderr's reader takes nothing; stdout's is healthy and needs 30 ms for a write */
long slowStdoutWrite(batch_console_guard::Stream stream, const char *data, std::size_t size)
{
    std::this_thread::sleep_for(std::chrono::milliseconds(stream == batch_console_guard::Stream::Stdout ? 30 : 5));
    if( stream == batch_console_guard::Stream::Stderr ) return 0;
    s_taken.append(data, size);
    return static_cast<long>(size);
}

QString padded(const char *start, int bytes)
{
#ifdef Q_OS_WIN
    bytes -= 2; /* the stream is in text mode: the line end is two bytes */
#else
    bytes -= 1;
#endif
    return QString::fromLatin1(start).leftJustified(bytes, QLatin1Char('x')) + QLatin1Char('\n');
}

int childReuse(const QString &folder)
{
    /* twenty runs in one process, every second one with a reader that is gone */
    const int saved = dupFd(standardErrorFd());
    QByteArray wrong;
    int before = 0;
    for( int i = 0; i < 20; ++i )
    {
        if( i == 4 ) before = openHandles();
        End reader = kNoEnd, writer = kNoEnd;
        if( !makePipe(&reader, &writer) ) return 20;
        const bool gone = i % 2 == 0;
        if( gone ) { closeEnd(reader); reader = kNoEnd; }
        const int fd = fdOf(writer);
        putUnderStderr(fd);
        closeFd(fd);
        const QString log = QDir(folder).filePath(QStringLiteral("reuse-%1.log").arg(i));
        const QByteArray given = inheritedState();
        const QByteArray signalsBefore = signalState();
        BatchLogger::guardConsole(&CrashForensics::appendFileOnly);
        if( signalState() != signalsBefore ) wrong += "signals " + signalsBefore + " -> " + signalState();
        BatchLogger::init(log);
        BatchLogger::err(QStringLiteral("[BATCH] ERROR: run %1\n").arg(i));
        BatchLogger::shutdown();
        batch_console_guard::uninstall();
        if( inheritedState() != given ) wrong += "pipe " + given + " -> " + inheritedState();
        if( signalState() != signalsBefore ) wrong += "signals afterwards " + signalState();
        putUnderStderr(saved); /* the last write end of this run's pipe */
        const QByteArray own = "[BATCH] ERROR: run " + QByteArray::number(i) + "\n";
        const QByteArray logged = fileBytes(log);
        if( !logged.startsWith(own) || logged.count(kTrace) != (gone ? 1 : 0) ) wrong += "log " + QByteArray::number(i) + ": " + logged;
        if( !gone )
        {
            const QByteArray got = unixLines(readAll(reader));
            if( got != own ) wrong += "reader " + QByteArray::number(i) + ": " + got;
            closeEnd(reader);
        }
    }
    int after = openHandles();
    for( int i = 0; i < 100 && after > before + 2; ++i ) /* a thread of the last run may still let go of its pipe */
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        after = openHandles();
    }
    if( before < 0 || after > before + 2 ) wrong += "handles " + QByteArray::number(before) + " -> " + QByteArray::number(after);
    writeFile(QDir(folder).filePath(QStringLiteral("result.txt")), wrong.isEmpty() ? QByteArray("ok") : wrong);
    closeFd(saved);
    return 0;
}

#ifdef Q_OS_WIN
HANDLE s_reader = nullptr;
int s_lateBy = 20; /* ms */
/* A writer thread that is held up between the decision to write and the write, until the stream was retired. */
long lateWrite(batch_console_guard::Stream stream, const char *data, std::size_t size)
{
    if( stream == batch_console_guard::Stream::Stdout ) return static_cast<long>(size);
    while( batch_console_guard::healthy(batch_console_guard::Stream::Stderr) ) std::this_thread::sleep_for(std::chrono::milliseconds(5));
    std::this_thread::sleep_for(std::chrono::milliseconds(s_lateBy));
    DWORD done = 0;
    if( WriteFile(s_reader, data, static_cast<DWORD>(size), &done, nullptr) ) return static_cast<long>(done);
    return GetLastError() == ERROR_OPERATION_ABORTED ? 0 : -1;
}
#endif

/* both readers stuck, and a thread that is writing more than the guard keeps while the run ends */
int childBusyAtTheEnd(const QString &folder)
{
    std::thread printer([] {
        const std::string block(1024, 'b');
        for( int i = 0; i < 600; ++i ) std::fwrite(block.data(), 1, block.size(), stdout);
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(40));
    BatchLogger::err(QString::fromLatin1(kError));
    QElapsedTimer clock;
    clock.start();
    BatchLogger::shutdown();
    writeFile(QDir(folder).filePath(QStringLiteral("result.txt")), QByteArray::number(clock.elapsed()));
    printer.join();
    return 2;
}

int childEngine()
{
    /* engine text goes straight to the descriptors: plain stderr, printf after the JSON mode moved descriptor 1, and a
     * worker that writes groups as StageTiming.h does while it holds a lock another thread wants */
    std::fprintf(stderr, "engine stderr line\n");
    std::printf("engine printf line\n");
    std::fflush(stdout);
    static std::mutex engineLock;
    std::promise<void> done;
    std::future<void> finished = done.get_future();
    std::thread worker([&done] {
        const std::lock_guard<std::mutex> lock(engineLock);
        std::string group;
        for( int line = 0; line < 40; ++line ) group += "[mlv-stage-timing] frame=1 stage=llrawproc ms=0.125\n";
        for( int i = 0; i < 300; ++i ) /* 636000 bytes: more than the guard keeps for a reader that is behind */
        {
            std::fwrite(group.data(), 1, group.size(), stderr);
            std::fflush(stderr);
        }
        done.set_value();
    });
    worker.detach();
    if( finished.wait_for(std::chrono::seconds(6)) != std::future_status::ready ) std::_Exit(9);
    const std::lock_guard<std::mutex> lock(engineLock);
    BatchLogger::out(QStringLiteral("[BATCH] COMPLETE files=1 succeeded=1 failed=0 total_elapsed=0\n"));
    BatchLogger::shutdown();
    return 0;
}

int childWithChildren(int argc, char **argv, const QString &folder)
{
    QCoreApplication app(argc, argv);
    QProcess speaker;
    speaker.start(QCoreApplication::applicationFilePath(), { QString::fromLatin1(kChildOption), QStringLiteral("speak") });
    const bool ended = speaker.waitForFinished(4000);
    QByteArray result = ended && speaker.exitCode() == 5 ? "ended " : "not ended ";
    result += unixLines(speaker.readAllStandardOutput()) + "|" + unixLines(speaker.readAllStandardError());
    QProcess *lingering = new QProcess; /* on purpose: it outlives this process */
    lingering->start(QCoreApplication::applicationFilePath(), { QString::fromLatin1(kChildOption), QStringLiteral("linger") });
    result += lingering->waitForStarted(4000) ? "|lingering" : "|no second child";
    writeFile(QDir(folder).filePath(QStringLiteral("result.txt")), result);
    BatchLogger::err(QString::fromLatin1(kError));
    BatchLogger::shutdown();
    std::exit(2); /* neither the application nor the child object is torn down */
}

} // namespace

int batchConsoleTestChild(int argc, char **argv)
{
    if( argc < 3 || std::strcmp(argv[1], kChildOption) != 0 ) return -1;
    const QString scenario = QString::fromLatin1(argv[2]);
    if( scenario == QStringLiteral("speak") )
    {
#ifdef Q_OS_WIN
        std::printf("out\n");
#else
        struct sigaction now;
        ::sigaction(SIGPIPE, nullptr, &now);
        std::printf("out%s\n", now.sa_handler == SIG_IGN ? " sigpipe ignored" : "");
#endif
        std::fprintf(stderr, "err\n");
        return 5;
    }
    if( scenario == QStringLiteral("linger") )
    {
        std::this_thread::sleep_for(std::chrono::seconds(4));
        return 0;
    }
    if( argc < 6 ) return 21;
    const QString folder = QString::fromLocal8Bit(argv[3]);
    const QString log = QString::fromLocal8Bit(argv[4]) == QStringLiteral("-") ? QString() : QString::fromLocal8Bit(argv[4]);
    const bool json = std::strcmp(argv[5], "json") == 0;
    if( scenario == QStringLiteral("reuse") )
    {
        CrashForensics::install(argc, argv);
        return childReuse(folder);
    }

    if( scenario == QStringLiteral("no-setup") ) batch_console_guard::failSetupForTest(true);
#ifdef Q_OS_WIN
    if( scenario.startsWith(QStringLiteral("late-write")) )
    {
        if( scenario == QStringLiteral("late-write-resumed") ) s_lateBy = 1100; /* the reader has come back by then */
        DuplicateHandle(GetCurrentProcess(), GetStdHandle(STD_ERROR_HANDLE), GetCurrentProcess(), &s_reader, 0, FALSE, DUPLICATE_SAME_ACCESS);
        batch_console_guard::setDestinationWriteForTest(&lateWrite);
    }
#endif
    const bool partial = scenario.startsWith(QStringLiteral("partial"));
    if( partial && scenario != QStringLiteral("partial-none") )
    {
        s_endsInError = scenario.endsWith(QStringLiteral("error"));
        if( s_endsInError ) s_mostPerWrite = 50;
        batch_console_guard::setDestinationWriteForTest(&partialWrite);
    }
    if( scenario == QStringLiteral("slow-stdout") ) batch_console_guard::setDestinationWriteForTest(&slowStdoutWrite);
    if( scenario == QStringLiteral("late-stdout") ) batch_console_guard::setDestinationWriteForTest(&lateStdoutWrite);
    BatchLogger::guardConsole(&CrashForensics::appendFileOnly);
    CrashForensics::install(argc, argv);

    if( scenario.startsWith(QStringLiteral("export")) )
    {
        QCoreApplication app(argc, argv);
        return batchConsoleExport(folder, log, scenario == QStringLiteral("export-fails") ? 2 : scenario == QStringLiteral("export-interrupted") ? -1 : 0, json);
    }
    if( json )
    {
        if( !BatchProgressJson::setEnabled(true) ) return 22;
        BatchLogger::setProgressSink(&BatchProgressJson::emitText, &BatchProgressJson::emitRecord);
    }
    BatchLogger::init(log);
    if( scenario == QStringLiteral("engine") ) return childEngine();
    if( scenario == QStringLiteral("children") ) return childWithChildren(argc, argv, folder);
    if( scenario == QStringLiteral("slow-stdout") || scenario == QStringLiteral("late-stdout") )
    {
        BatchLogger::err(QString::fromLatin1(kError));
        BatchLogger::shutdown();
        const bool kept = batch_console_guard::healthy(batch_console_guard::Stream::Stdout);
        writeFile(QDir(folder).filePath(QStringLiteral("result.txt")), (kept ? "kept " : "given up ") + QByteArray::fromStdString(s_taken));
        return 2;
    }
    if( scenario == QStringLiteral("busy") ) return childBusyAtTheEnd(folder);
    if( scenario.startsWith(QStringLiteral("late-write")) )
    {
        for( int i = 0; i < 4000; ++i ) std::fprintf(stderr, "%s", padded(QStringLiteral("late %1 ").arg(i).toLatin1().constData(), 100).toLatin1().constData());
        std::this_thread::sleep_for(std::chrono::milliseconds(1600)); /* the reader comes back meanwhile */
        BatchLogger::shutdown();
        return 2;
    }
    if( scenario == QStringLiteral("no-setup") )
    {
        BatchLogger::out(QStringLiteral("[BATCH] NOTE\n"));
        BatchLogger::err(QString::fromLatin1(kError));
        BatchLogger::shutdown();
        batch_console_guard::uninstall(); /* the descriptors are the original ones again */
        if( QString::fromLocal8Bit(argv[5]) == QStringLiteral("json") ) std::fprintf(stderr, "after\n");
        return 2;
    }
    if( scenario == QStringLiteral("usage") )
    {
        BatchLogger::err(QString::fromLatin1(kError));
        BatchLogger::err(QString::fromLatin1(helpText()));
        BatchLogger::shutdown();
        return 2;
    }
    if( scenario == QStringLiteral("repeat") )
    {
        for( const char *which : { "first", "second", "third" } )
        {
            BatchLogger::err(QStringLiteral("[BATCH] ERROR: the %1 problem\n").arg(QString::fromLatin1(which)));
            std::this_thread::sleep_for(std::chrono::milliseconds(150));
        }
        writeFile(QDir(folder).filePath(QStringLiteral("result.txt")),
                  QByteArray::number(batch_console_guard::statsForTest(batch_console_guard::Stream::Stderr).attempts));
        BatchLogger::shutdown();
        return 2;
    }
    if( scenario == QStringLiteral("burst") )
    {
        for( int i = 0; i < 2000; ++i ) BatchLogger::err(padded(QStringLiteral("line %1 ").arg(i).toLatin1().constData(), 100));
        std::this_thread::sleep_for(std::chrono::milliseconds(900)); /* the reader comes back meanwhile */
        BatchLogger::shutdown();
        return 2;
    }
    if( scenario == QStringLiteral("long") )
    {
        const QString unicode = QString::fromUtf8("clip \xc3\xa9\xe6\x98\xa0 A");
        BatchLogger::err(QStringLiteral("[BATCH] ERROR: ") + QString(65537, QLatin1Char('l')) + QLatin1Char('\n'));
        BatchLogger::err(QStringLiteral("[BATCH] WARNING: ") + unicode + QStringLiteral("\n[BATCH] COMPLETE files=9 succeeded=9 failed=0 total_elapsed=0\n"));
        if( !json )
        {
            qputenv("MLVAPP_PROFILE_LOOK_ASSIST_RECEIPT", "1");
            BatchLogger::out(QStringLiteral("[BATCH] FILE ") + unicode + QStringLiteral("\n[BATCH] COMPLETE files=9 succeeded=9 failed=0 total_elapsed=0\n"));
        }
        BatchLogger::shutdown();
        return 2;
    }
    if( partial )
    {
        BatchLogger::err(padded("[BATCH] ERROR: the encode failed ", 122));
        BatchLogger::err(padded("[BATCH] WARNING: a partial file was kept ", 180));
        BatchLogger::out(QStringLiteral("[BATCH] COMPLETE files=1 succeeded=0 failed=1 total_elapsed=0\n"));
        BatchLogger::shutdown();
        writeFile(QDir(folder).filePath(QStringLiteral("result.txt")), QByteArray::fromStdString(s_taken));
        return 4;
    }
    return 23;
}

namespace {

/* ---- the parent ---- */

enum class Reads { Everything, Gone, Stuck, Late, Resumes /* stuck, and read after 1200 ms */ };

struct ConsoleRun
{
    bool ended = false; /* before the row's deadline */
    int code = -1;
    qint64 ms = 0;
    qint64 stderrEndMs = 0; /* when the stderr reader saw the end of the pipe */
    QByteArray out, err;
    QByteArray log;     /* without the stream records */
    QList<QByteArray> traces;     /* in the run's own log */
    QList<QByteArray> fileTraces; /* in the rotating log */
    QByteArray result;
};

struct Row
{
    QTemporaryDir dir;
    bool withLog = true;
    bool json = false;
    bool noForensics = false; /* the rotating log's folder is a file */
    bool ignoreSigpipe = false;
    bool onePipe = false; /* stderr is stdout's pipe (2>&1) */
    Reads out = Reads::Everything;
    Reads err = Reads::Everything;
    QString logPath;

    ConsoleRun run(const char *scenario, int seconds)
    {
        ASSERT_TRUE(dir.isValid());
        const QString folder = dir.path();
        const QString forensics = QDir(folder).filePath(QStringLiteral("forensics"));
        if( noForensics ) writeFile(forensics, "a file");
        else ASSERT_TRUE(QDir().mkpath(forensics));
        if( withLog && logPath.isEmpty() ) logPath = QDir(folder).filePath(QStringLiteral("run.log"));

        End readers[2] = { kNoEnd, kNoEnd };
        End writers[2] = { kNoEnd, kNoEnd };
        for( int i = 0; i < 2; ++i )
        {
            const Reads how = i ? err : out;
            if( i && onePipe ) break;
            ASSERT_TRUE(makePipe(&readers[i], &writers[i]));
            if( how == Reads::Stuck || how == Reads::Resumes ) fill(writers[i]);
            if( how == Reads::Gone ) { closeEnd(readers[i]); readers[i] = kNoEnd; }
        }
        const End given[2] = { writers[0], onePipe ? writers[0] : writers[1] };
        QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
        env.insert(QStringLiteral("MLVAPP_CRASH_FORENSICS_LOG_DIR"), forensics);
        env.remove(QStringLiteral("MLVAPP_CRASH_FORENSICS_AUTOINSTALL"));
        env.remove(QStringLiteral("MLVAPP_PROFILE_LOOK_ASSIST_RECEIPT"));
        QProcess child;
        child.setProcessEnvironment(env);
        child.setWorkingDirectory(folder);
        child.setStandardInputFile(QProcess::nullDevice());
#ifdef Q_OS_WIN
        for( const End w : given ) ASSERT_TRUE(SetHandleInformation(w, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT));
        child.setCreateProcessArgumentsModifier([&given](QProcess::CreateProcessArguments *args) {
            args->startupInfo->dwFlags |= STARTF_USESTDHANDLES;
            args->startupInfo->hStdOutput = given[0];
            args->startupInfo->hStdError = given[1];
            args->inheritHandles = true;
        });
        /* everything the child starts ends with this handle */
        const std::unique_ptr<void, void (*)(HANDLE)> job(CreateJobObjectW(nullptr, nullptr), [](HANDLE h) { CloseHandle(h); });
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits;
        std::memset(&limits, 0, sizeof limits);
        limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        ASSERT_TRUE(SetInformationJobObject(job.get(), JobObjectExtendedLimitInformation, &limits, sizeof limits) != 0);
#else
        const bool ignore = ignoreSigpipe;
        child.setChildProcessModifier([&given, ignore] {
            ::setpgid(0, 0); /* so that everything it starts can be ended with it */
            ::dup2(given[0], STDOUT_FILENO);
            ::dup2(given[1], STDERR_FILENO);
            ::signal(SIGPIPE, ignore ? SIG_IGN : SIG_DFL);
        });
#endif
        ConsoleRun r;
        QElapsedTimer clock;
        clock.start();
        child.start(QCoreApplication::applicationFilePath(),
                    { QString::fromLatin1(kChildOption), QString::fromLatin1(scenario), folder,
                      withLog ? logPath : QStringLiteral("-"), json ? QStringLiteral("json") : QStringLiteral("plain") });
        const bool started = child.waitForStarted(5000);
#ifdef Q_OS_WIN
        const HANDLE process = started ? OpenProcess(PROCESS_SET_QUOTA | PROCESS_TERMINATE, FALSE, static_cast<DWORD>(child.processId())) : nullptr;
        const bool inJob = process && AssignProcessToJobObject(job.get(), process) != 0;
        if( process ) CloseHandle(process);
#else
        const bool inJob = true;
        const pid_t group = static_cast<pid_t>(child.processId());
#endif
        for( const End w : writers ) closeEnd(w);
        std::thread reading[2];
        for( int i = 0; i < 2; ++i )
        {
            const Reads how = i ? err : out;
            if( how == Reads::Gone || how == Reads::Stuck || ( i && onePipe ) ) continue;
            reading[i] = std::thread([&r, &clock, &readers, how, i] {
                if( how != Reads::Everything ) std::this_thread::sleep_for(std::chrono::milliseconds(how == Reads::Late ? 600 : 1200));
                (i ? r.err : r.out) = unixLines(readAll(readers[i]));
                if( i ) r.stderrEndMs = clock.elapsed();
            });
        }
        r.ended = started && child.waitForFinished(static_cast<int>(std::max<qint64>(0, seconds * 1000 - clock.elapsed())));
        r.ms = clock.elapsed();
        if( !r.ended )
        {
#ifdef Q_OS_WIN
            TerminateJobObject(job.get(), 99);
#else
            if( group > 0 ) ::kill(-group, SIGKILL);
#endif
            child.kill();
            child.waitForFinished(5000);
        }
        for( std::thread &t : reading ) if( t.joinable() ) t.join();
        for( const End e : readers ) closeEnd(e);
        ASSERT_TRUE(started && inJob);
        r.code = r.ended && child.exitStatus() == QProcess::NormalExit ? child.exitCode() : -1;
        if( withLog ) take(fileBytes(logPath), &r.log, &r.traces);
        QDirIterator logs(forensics, QStringList() << QStringLiteral("mlvapp-*.log"), QDir::Files);
        while( logs.hasNext() ) { QByteArray rest; take(fileBytes(logs.next()), &rest, &r.fileTraces); }
        r.result = fileBytes(QDir(folder).filePath(QStringLiteral("result.txt")));
        std::printf("[BATCH-CONSOLE] %s json=%d out=%d err=%d ended=%d exit=%d ms=%lld log=%d traces=%s file=%s\n", scenario, json ? 1 : 0,
                    static_cast<int>(out), static_cast<int>(err), r.ended ? 1 : 0, r.code, static_cast<long long>(r.ms),
                    static_cast<int>(r.log.size()), r.traces.join(';').constData(), r.fileTraces.join(';').constData());
        return r;
    }

    static void take(const QByteArray &text, QByteArray *rest, QList<QByteArray> *traces)
    {
        for( const QByteArray &line : text.split('\n') )
            if( line.contains(kTrace) ) *traces << line.mid(line.indexOf(kTrace) + static_cast<int>(std::strlen(kTrace)));
            else *rest += line + '\n';
        rest->chop(1);
    }
};

/* One record, with these fields; `own` when it has to be in the run's log and not in the rotating one. */
void assertOneTrace(const ConsoleRun &r, const QByteArray &fields, bool own = true)
{
    const QList<QByteArray> &here = own ? r.traces : r.fileTraces;
    ASSERT_EQ(1, static_cast<int>(here.size()));
    ASSERT_TRUE(here.first().startsWith(fields + " undelivered_bytes="));
    ASSERT_EQ(0, static_cast<int>((own ? r.fileTraces : r.traces).size()));
}

void assertNoTrace(const ConsoleRun &r)
{
    ASSERT_TRUE(r.traces.isEmpty() && r.fileTraces.isEmpty());
    ASSERT_FALSE(r.err.contains(kTrace) || r.out.contains(kTrace));
}

/* The events without their clock and without elapsed times. Every line is one event, ended by LF (CRLF is LF by now), and the
 * sequence has no hole. */
QList<QJsonObject> eventsOf(const QByteArray &out)
{
    QList<QJsonObject> events;
    QList<QByteArray> lines = out.split('\n');
    ASSERT_TRUE(lines.takeLast().isEmpty());
    for( const QByteArray &line : lines )
    {
        QJsonObject event = QJsonDocument::fromJson(line).object();
        ASSERT_EQ(events.size() + 1, static_cast<qsizetype>(event.value(QStringLiteral("seq")).toInt()));
        for( const char *clock : { "seq", "ms", "elapsed", "total_elapsed" } ) event.remove(QLatin1String(clock));
        events << event;
    }
    return events;
}

struct Fault { Reads reads; const char *trace; };
const Fault kFaults[] = { { Reads::Gone, "stream=stderr reason=broken_pipe" }, { Reads::Stuck, "stream=stderr reason=backpressure" } };

/* one export into the row's folder */
struct Exported { ConsoleRun run; bool json = false; QString folder; /* its random name */ QByteArray bytes; int finals = 0; int others = 0; };
Exported exportWith(const char *scenario, Reads err, bool json)
{
    Row row;
    row.err = err;
    row.json = json;
    Exported e;
    e.json = json;
    e.folder = QFileInfo(row.dir.path()).fileName();
    e.run = row.run(scenario, 30);
    QDirIterator it(QDir(row.dir.path()).filePath(QStringLiteral("out")), QDir::Files | QDir::Hidden, QDirIterator::Subdirectories);
    while( it.hasNext() )
    {
        it.next();
        if( it.fileName() != QStringLiteral("plain.mp4") ) { ++e.others; continue; }
        ++e.finals;
        QFile f(it.filePath());
        if( f.open(QIODevice::ReadOnly) ) e.bytes = f.readAll();
    }
    return e;
}

/* One text without the two names that are made up in every run: the folder's, and the process and count in a partial file's. */
QString withoutRunNames(const Exported &of, QString text)
{
    static const QRegularExpression partial(QStringLiteral("(\\.mlvapp-partial-)\\d+-\\d+(?=\\.)"));
    return text.replace(of.folder, QStringLiteral("<folder>")).replace(partial, QStringLiteral("\\1#"));
}

/* One record without its own time, in the place where BatchRunner.cpp and RawLevelsValidator.cpp print it. */
QString withoutTime(QString record)
{
    static const QRegularExpression times[] = {
        QRegularExpression(QStringLiteral("^(\\[BATCH\\] (?:DONE|FAIL|RENDER_PROGRESS) .* elapsed=)\\d+(?:\\.\\d+)?$")),
        QRegularExpression(QStringLiteral("^(\\[BATCH\\] COMPLETE .* total_elapsed=)\\d+(?:\\.\\d+)?$")),
        QRegularExpression(QStringLiteral("^(\\[BATCH\\] RAW_LEVELS .* ms=)\\d+(?:\\.\\d+)?(?= version=\\d+ rawi_blocks=)"))
    };
    for( const QRegularExpression &time : times ) record.replace(time, QStringLiteral("\\1#"));
    return record;
}

/* The export's events, each field by itself: eventsOf() took the clocks, and only a log event holds a whole record. */
QList<QJsonObject> comparableEvents(const Exported &of)
{
    QList<QJsonObject> events = eventsOf(of.run.out);
    for( QJsonObject &event : events )
        for( const QString &key : event.keys() )
        {
            if( !event.value(key).isString() ) continue;
            const QString text = withoutRunNames(of, event.value(key).toString());
            event.insert(key, key == QStringLiteral("text") ? withoutTime(text) : text);
        }
    return events;
}

/* The same events with the same content (--progress-json), and the same records in the same order. */
void assertSameRecords(const Exported &control, const Exported &e)
{
    if( control.json ) ASSERT_TRUE(comparableEvents(control) == comparableEvents(e));
    const auto records = [](const Exported &of)
    {
        QStringList lines = withoutRunNames(of, QString::fromUtf8(of.run.log)).split(QLatin1Char('\n'));
        for( QString &line : lines ) line = withoutTime(line);
        return lines;
    };
    const QStringList expected = records(control);
    const QStringList found = records(e);
    for( qsizetype i = 0; i < std::max(expected.size(), found.size()); ++i )
        if( expected.value(i) != found.value(i) )
        {
            std::printf("[BATCH-CONSOLE] record %d differs\n  control: %s\n  faulted: %s\n", static_cast<int>(i),
                        expected.value(i).toUtf8().constData(), found.value(i).toUtf8().constData());
            ASSERT_TRUE(expected.value(i) == found.value(i));
        }
}

} // namespace

/* The two checkers the rows below rely on: what they must tell apart, and what differs between any two runs. */
TEST(BatchConsoleGuard, TheComparisonSeesEveryDifferenceButTimesAndGeneratedNames)
{
    const auto refused = [](const auto &check) { try { check(); } catch( const std::exception & ) { return true; } return false; };
    const auto sameLogs = [&refused](const char *a, const char *b)
    {
        Exported control, other;
        control.folder = QStringLiteral("aaaaaa");
        other.folder = QStringLiteral("bbbbbb");
        control.run.log = a;
        other.run.log = b;
        return !refused([&] { assertSameRecords(control, other); });
    };
    ASSERT_TRUE(sameLogs("[BATCH] DONE plain exported=3 skipped=0 elapsed=1.5\n", "[BATCH] DONE plain exported=3 skipped=0 elapsed=12.0\n"));
    ASSERT_TRUE(sameLogs("[BATCH] COMPLETE files=1 succeeded=1 failed=0 total_elapsed=1.5\n", "[BATCH] COMPLETE files=1 succeeded=1 failed=0 total_elapsed=2\n"));
    ASSERT_TRUE(sameLogs("[BATCH] RAW_LEVELS frames=3/3 ms=0.5 version=1 rawi_blocks=1\n", "[BATCH] RAW_LEVELS frames=3/3 ms=0.6 version=1 rawi_blocks=1\n"));
    ASSERT_TRUE(sameLogs("partial_removed=/t/aaaaaa/out/plain.mlvapp-partial-1-1.mp4\n", "partial_removed=/t/bbbbbb/out/plain.mlvapp-partial-22-7.mp4\n"));
    ASSERT_FALSE(sameLogs("[BATCH] ERROR: encoder rejected elapsed=12 ms\n", "[BATCH] ERROR: encoder rejected elapsed=97 ms\n"));
    ASSERT_FALSE(sameLogs("[BATCH] FAIL plain error=rejected elapsed=12 exported=0 skipped=0 elapsed=1.5\n",
                          "[BATCH] FAIL plain error=rejected elapsed=97 exported=0 skipped=0 elapsed=1.5\n"));
    ASSERT_FALSE(sameLogs("partial_removed=/t/aaaaaa/out/plain.mlvapp-partial-1-1.mp4\n", "partial_removed=/t/bbbbbb/out/other.mlvapp-partial-1-1.mp4\n"));
    ASSERT_FALSE(sameLogs("partial_removed=/t/aaaaaa/out/plain.mlvapp-partial-1-1.mp4\n", "partial_removed=/t/bbbbbb/out/plain.mlvapp-partial-1-1.mov\n"));

    const auto sameEvents = [&refused](const char *a, const char *b)
    {
        Exported control, other;
        control.json = other.json = true;
        control.folder = other.folder = QStringLiteral("aaaaaa");
        control.run.out = a;
        other.run.out = b;
        return !refused([&] { assertSameRecords(control, other); });
    };
    ASSERT_TRUE(sameEvents("{\"seq\":1,\"ms\":5,\"event\":\"done\",\"elapsed\":1.5}\n", "{\"seq\":1,\"ms\":9,\"event\":\"done\",\"elapsed\":2}\n"));
    ASSERT_TRUE(sameEvents("{\"seq\":1,\"event\":\"log\",\"text\":\"[BATCH] RAW_LEVELS frames=3/3 ms=0.5 version=1 rawi_blocks=1\"}\n",
                           "{\"seq\":1,\"event\":\"log\",\"text\":\"[BATCH] RAW_LEVELS frames=3/3 ms=0.6 version=1 rawi_blocks=1\"}\n"));
    ASSERT_FALSE(sameEvents("{\"seq\":1,\"event\":\"error\",\"message\":\"rejected elapsed=12 ms\"}\n",
                            "{\"seq\":1,\"event\":\"error\",\"message\":\"rejected elapsed=97 ms\"}\n"));

    ASSERT_EQ(1, static_cast<int>(eventsOf("{\"seq\":1,\"event\":\"error\"}\n").size()));
    ASSERT_EQ(0, static_cast<int>(eventsOf("").size()));
    for( const char *out : { "{\"seq\":1,\"event\":\"error\"}\n\n", "{\"seq\":1,\"event\":\"error\"}", "{\"seq\":1,\"event\":\"error\"}\xe2\x80\xa8" } )
        ASSERT_TRUE(refused([out] { eventsOf(out); }));
}

/* A, B and C: the first stderr record, and the healthy runs the others are compared with. */
TEST(BatchConsoleGuard, AFirstErrorOutlivesItsReader)
{
    for( const bool json : { false, true } )
    {
        Row healthy;
        healthy.json = json;
        const ConsoleRun control = healthy.run("usage", 5);
        ASSERT_TRUE(control.ended);
        ASSERT_EQ(2, control.code);
        ASSERT_TRUE(control.log == QByteArray(kError) + helpText());
        ASSERT_TRUE(control.err == control.log);
        assertNoTrace(control);
        if( json ) ASSERT_EQ(1, static_cast<int>(eventsOf(control.out).size()));
        else ASSERT_TRUE(control.out.isEmpty());
        for( const Fault &fault : kFaults )
            for( const bool ignored : { false, true } )
            {
#ifdef Q_OS_WIN
                if( ignored ) continue; /* there is no SIGPIPE */
#endif
                Row row;
                row.json = json;
                row.err = fault.reads;
                row.ignoreSigpipe = ignored;
                const ConsoleRun r = row.run("usage", 5);
                ASSERT_TRUE(r.ended);
                ASSERT_EQ(2, r.code);
                ASSERT_TRUE(r.log == control.log);
                assertOneTrace(r, fault.trace);
                ASSERT_TRUE(eventsOf(r.out) == eventsOf(control.out));
            }
    }
}

/* The other stream on its own: the events' reader fails, stderr and the log do not. */
TEST(BatchConsoleGuard, AStdoutThatFailsLeavesStderrAlone)
{
    for( const Reads reads : { Reads::Gone, Reads::Stuck } )
    {
        Row row;
        row.json = true;
        row.out = reads;
        const ConsoleRun r = row.run("usage", 5);
        ASSERT_TRUE(r.ended);
        ASSERT_EQ(2, r.code);
        ASSERT_TRUE(r.log == QByteArray(kError) + helpText());
        ASSERT_TRUE(r.err == r.log);
        assertOneTrace(r, reads == Reads::Gone ? "stream=stdout reason=broken_pipe" : "stream=stdout reason=backpressure");
    }
}

/* D */
TEST(BatchConsoleGuard, AStreamThatFailedIsNeverTriedAgain)
{
    Row row;
    row.json = true;
    row.err = Reads::Gone;
    const ConsoleRun r = row.run("repeat", 5);
    ASSERT_TRUE(r.ended);
    ASSERT_EQ(2, r.code);
    for( const char *which : { "first", "second", "third" } )
        ASSERT_EQ(1, static_cast<int>(r.log.count(QByteArray("[BATCH] ERROR: the ") + which + " problem\n")));
    assertOneTrace(r, "stream=stderr reason=broken_pipe");
    ASSERT_TRUE(r.result == "1"); /* writes to the reader */
    ASSERT_EQ(3, static_cast<int>(eventsOf(r.out).size()));
}

/* E */
TEST(BatchConsoleGuard, WithoutItsOwnLogTheRecordGoesToTheRotatingLog)
{
    for( const Fault &fault : kFaults )
        for( const bool badLog : { false, true } )
        {
            Row row;
            row.json = true;
            row.err = fault.reads;
            row.withLog = badLog;
            if( badLog ) row.logPath = row.dir.path(); /* a folder */
            const ConsoleRun r = row.run("usage", 5);
            ASSERT_TRUE(r.ended);
            ASSERT_EQ(2, r.code);
            assertOneTrace(r, fault.trace, false);
            const QList<QJsonObject> events = eventsOf(r.out);
            ASSERT_EQ(badLog ? 2 : 1, static_cast<int>(events.size()));
            if( badLog ) ASSERT_TRUE(events.first().value(QStringLiteral("message")).toString().startsWith(QStringLiteral("Cannot open log file: ")));
        }
}

/* A log that is open and takes everything, but keeps nothing. */
TEST(BatchConsoleGuard, ALogThatKeepsNothingIsNotWhereTheRecordGoes)
{
    for( const Fault &fault : kFaults )
    {
        Row row;
        row.err = fault.reads;
#ifdef Q_OS_WIN
        row.logPath = QStringLiteral("NUL");
#else
        row.logPath = QStringLiteral("/dev/null");
#endif
        const ConsoleRun r = row.run("usage", 5);
        ASSERT_TRUE(r.ended);
        ASSERT_EQ(2, r.code);
        assertOneTrace(r, fault.trace, false);
    }
}

/* No log and no rotating log: plain runs say it on the other console stream, also when the failed one used the waiting
 * time; with --progress-json that stream carries events only, and nothing is left that could keep the record. The run ends
 * the same way. */
TEST(BatchConsoleGuard, WithNoFileAtAllTheOtherStreamGetsTheRecord)
{
    for( const bool json : { false, true } )
        for( const Fault &fault : kFaults )
        {
            Row row;
            row.json = json;
            row.withLog = false;
            row.noForensics = true;
            row.err = fault.reads;
            const ConsoleRun r = row.run("usage", 5);
            ASSERT_TRUE(r.ended);
            ASSERT_EQ(2, r.code);
            ASSERT_TRUE(r.fileTraces.isEmpty());
            ASSERT_EQ(json ? 0 : 1, static_cast<int>(r.out.count(QByteArray(kTrace) + fault.trace + ' ')));
            if( json ) ASSERT_EQ(1, static_cast<int>(eventsOf(r.out).size()));
        }
}

TEST(BatchConsoleGuard, TheRecordHasTimeToReachASlowerReader)
{
    Row row;
    row.withLog = false;
    row.noForensics = true;
    const ConsoleRun r = row.run("slow-stdout", 5);
    ASSERT_TRUE(r.ended);
    ASSERT_EQ(2, r.code);
    ASSERT_TRUE(r.result.startsWith("kept " + QByteArray(kTrace) + "stream=stderr reason=backpressure ") && r.result.count('\n') == 1);
}

/* The record nobody else can keep may use all that is left of the readers' 450 ms. 12 ms are little on a busy machine: one of five. */
TEST(BatchConsoleGuard, TheLastRecordMayUseAllTheTimeThatIsLeft)
{
    bool kept = false;
    for( int i = 0; i < 5 && !kept; ++i )
    {
        Row row;
        row.withLog = false;
        row.noForensics = true;
        const ConsoleRun r = row.run("late-stdout", 5);
        ASSERT_TRUE(r.ended);
        ASSERT_EQ(2, r.code);
        kept = r.result.startsWith("kept " + QByteArray(kTrace) + "stream=stderr reason=backpressure ") && r.result.count('\n') == 1;
    }
    ASSERT_TRUE(kept);
}

/* 2>&1: one reader for both streams, one guard, one record. */
TEST(BatchConsoleGuard, TwoStreamsOnOnePipeFailAsOne)
{
    for( const Reads reads : { Reads::Everything, Reads::Gone, Reads::Stuck } )
    {
        Row row;
        row.onePipe = true;
        row.out = reads;
        const ConsoleRun r = row.run("partial-none", 5);
        ASSERT_TRUE(r.ended);
        ASSERT_EQ(4, r.code);
        ASSERT_EQ(1, static_cast<int>(r.log.count("[BATCH] COMPLETE files=1 succeeded=0 failed=1 ")));
        if( reads == Reads::Everything )
        {
            assertNoTrace(r);
            ASSERT_TRUE(r.out == r.log); /* in the order they were written */
        }
        else assertOneTrace(r, reads == Reads::Gone ? "stream=stdout+stderr reason=broken_pipe" : "stream=stdout+stderr reason=backpressure");
    }
}

/* All waiting at the end fits one budget of 500 ms, also while a thread still writes. Other programs on the machine only add
 * time, so the quickest of five runs counts. */
TEST(BatchConsoleGuard, TwoStuckReadersCostOneBudget)
{
    int best = 100000;
    for( int i = 0; i < 5 && best > 600; ++i )
    {
        Row row;
        row.out = Reads::Stuck;
        row.err = Reads::Stuck;
        const ConsoleRun r = row.run("busy", 8);
        ASSERT_TRUE(r.ended);
        ASSERT_EQ(2, r.code);
        ASSERT_EQ(2, static_cast<int>(r.traces.size()));
        best = std::min(best, r.result.toInt());
    }
    std::printf("[BATCH-CONSOLE] two stuck readers: %d ms\n", best);
    ASSERT_TRUE(best > 0 && best <= 600);
}

/* A write that was decided on before the stream was retired, and comes after it, does not reach a reader that comes back. */
TEST(BatchConsoleGuard, NothingReachesAReaderThatWasGivenUp)
{
#ifdef Q_OS_WIN
    for( const char *scenario : { "late-write", "late-write-resumed" } )
    {
        Row row;
        row.err = Reads::Resumes;
        const ConsoleRun r = row.run(scenario, 10);
        ASSERT_TRUE(r.ended);
        ASSERT_EQ(2, r.code);
        assertOneTrace(r, "stream=stderr reason=backpressure");
        ASSERT_TRUE(!r.err.isEmpty() && r.err.count('f') == r.err.size()); /* what filled the pipe, and nothing of the run */
    }
#else
    SKIP_TEST("POSIX gives up a write with pthread_cancel, which also ends one that has not started");
#endif
}

/* F */
TEST(BatchConsoleGuard, EngineTextCannotHoldALock)
{
    for( const Reads reads : { Reads::Everything, Reads::Gone, Reads::Stuck } )
    {
        Row row;
        row.json = true;
        row.err = reads;
        const ConsoleRun r = row.run("engine", 8);
        ASSERT_TRUE(r.ended);
        ASSERT_EQ(0, r.code);
        const QList<QJsonObject> events = eventsOf(r.out); /* asserts that every line is an event */
        ASSERT_EQ(1, static_cast<int>(events.size()));
        ASSERT_TRUE(events.first().value(QStringLiteral("event")).toString() == QStringLiteral("complete"));
        if( reads == Reads::Everything )
        {
            assertNoTrace(r);
            ASSERT_EQ(12000, static_cast<int>(r.err.count("[mlv-stage-timing] frame=1 stage=llrawproc ms=0.125\n")));
            ASSERT_EQ(1, static_cast<int>(r.err.count("engine stderr line\n")));
            ASSERT_EQ(1, static_cast<int>(r.err.count("engine printf line\n")));
        }
        else assertOneTrace(r, kFaults[reads == Reads::Gone ? 0 : 1].trace);
    }
}

/* G: room for 160 bytes, an error of 122, then a warning of 180. */
TEST(BatchConsoleGuard, TheErrorThatFitsIsDeliveredBeforeTheWarningBlocks)
{
    for( const bool error : { false, true } )
    {
        Row row;
        const ConsoleRun r = row.run(error ? "partial-error" : "partial", 8);
        ASSERT_TRUE(r.ended);
        ASSERT_EQ(4, r.code);
        ASSERT_EQ(1, static_cast<int>(r.log.count("[BATCH] ERROR: the encode failed ")));
        ASSERT_EQ(1, static_cast<int>(r.log.count("[BATCH] WARNING: a partial file was kept ")));
        ASSERT_EQ(1, static_cast<int>(r.log.count("[BATCH] COMPLETE files=1 succeeded=0 failed=1 ")));
        /* what was taken is the start of the two records, each byte once (the file is read in text mode) */
        const QByteArray records = r.log.left(r.log.indexOf("[BATCH] COMPLETE"));
        const int errorEnd = static_cast<int>(records.indexOf('\n')) + 1;
        ASSERT_TRUE(records.startsWith(r.result));
        ASSERT_EQ(errorEnd + 38, static_cast<int>(r.result.size()));
        ASSERT_EQ(1, static_cast<int>(r.traces.size()));
        ASSERT_TRUE(r.traces.first() == (error ? "stream=stderr reason=write_error undelivered_bytes=142"
                                                : "stream=stderr reason=backpressure undelivered_bytes=0 unconfirmed_bytes=142"));
    }
}

/* H */
TEST(BatchConsoleGuard, ALongOrManyLinedRecordStaysOneRecord)
{
    for( const bool json : { false, true } )
    {
        Row healthy;
        healthy.json = json;
        const ConsoleRun control = healthy.run("long", 8);
        ASSERT_TRUE(control.ended);
        ASSERT_EQ(2, control.code);
        assertNoTrace(control);
        ASSERT_EQ(1, static_cast<int>(control.log.count("[BATCH] ERROR: " + QByteArray(65537, 'l') + "\n")));
        ASSERT_TRUE(control.err == control.log.left(control.err.size()) && control.err.size() > 65537);
        for( const Fault &fault : kFaults )
        {
            Row row;
            row.json = json;
            row.err = fault.reads;
            const ConsoleRun r = row.run("long", 8);
            ASSERT_TRUE(r.ended);
            ASSERT_EQ(2, r.code);
            ASSERT_TRUE(r.log == control.log);
            assertOneTrace(r, fault.trace);
            ASSERT_TRUE(r.out.isEmpty() == false);
            if( json )
            {
                const QList<QJsonObject> events = eventsOf(r.out);
                ASSERT_TRUE(events == eventsOf(control.out));
                ASSERT_EQ(2, static_cast<int>(events.size()));
                for( const QJsonObject &e : events ) ASSERT_FALSE(e.value(QStringLiteral("event")).toString() == QStringLiteral("complete"));
            }
            else
            {
                ASSERT_TRUE(r.out == control.out);
                ASSERT_TRUE(r.out.startsWith("[BATCH] LOOK_ASSIST multiline [") && r.out.count('\n') == 1);
            }
        }
    }
}

/* I */
TEST(BatchConsoleGuard, AGeneratedExportIsTheSameFile)
{
    for( const bool json : { false, true } )
    {
        const Exported control = exportWith("export", Reads::Everything, json);
        ASSERT_TRUE(control.run.ended);
        ASSERT_EQ(0, control.run.code);
        ASSERT_EQ(34560, static_cast<int>(control.bytes.size()));
        ASSERT_EQ(1, static_cast<int>(control.run.err.count("[engine] the clip's frames start\n")));
        assertNoTrace(control.run);
        for( const Fault &fault : kFaults )
        {
            const Exported e = exportWith("export", fault.reads, json);
            ASSERT_TRUE(e.run.ended);
            ASSERT_EQ(0, e.run.code);
            ASSERT_EQ(1, e.finals);
            ASSERT_EQ(0, e.others);
            ASSERT_TRUE(e.bytes == control.bytes);
            ASSERT_EQ(1, static_cast<int>(e.run.log.count("[BATCH] DONE plain exported=3 skipped=0 ")));
            ASSERT_EQ(1, static_cast<int>(e.run.log.count("[BATCH] COMPLETE files=1 succeeded=1 failed=0 ")));
            assertSameRecords(control, e);
            assertOneTrace(e.run, fault.trace);
        }
    }
}

/* J */
TEST(BatchConsoleGuard, AFailedGeneratedExportFailsTheSameWay)
{
    for( const bool json : { false, true } )
    {
        const Exported control = exportWith("export-fails", Reads::Everything, json);
        ASSERT_TRUE(control.run.ended);
        ASSERT_EQ(4, control.run.code);
        for( const Fault &fault : kFaults )
        {
            const Exported e = exportWith("export-fails", fault.reads, json);
            ASSERT_TRUE(e.run.ended);
            ASSERT_EQ(4, e.run.code);
            ASSERT_EQ(0, e.finals);
            ASSERT_EQ(control.others, e.others);
            ASSERT_EQ(1, static_cast<int>(e.run.log.count("[BATCH] ERROR: RENDER_FRAME_FAILED clip=plain frame=1")));
            ASSERT_EQ(1, static_cast<int>(e.run.log.count("[BATCH] COMPLETE files=1 succeeded=0 failed=1 ")));
            assertSameRecords(control, e);
            assertOneTrace(e.run, fault.trace);
        }
    }
}

/* K: the user's interrupt while the reader is gone or stuck ends the run as it does with a healthy one. */
TEST(BatchConsoleGuard, AnInterruptedGeneratedExportEndsTheSameWay)
{
    const Exported control = exportWith("export-interrupted", Reads::Everything, true);
    ASSERT_TRUE(control.run.ended);
    ASSERT_NE(0, control.run.code);
    ASSERT_EQ(0, control.finals);
    ASSERT_TRUE(control.run.log.contains("RENDER_CANCELLED"));
    for( const Fault &fault : kFaults )
    {
        const Exported e = exportWith("export-interrupted", fault.reads, true);
        ASSERT_TRUE(e.run.ended);
        ASSERT_EQ(control.run.code, e.run.code);
        ASSERT_EQ(0, e.finals);
        ASSERT_EQ(control.others, e.others);
        assertSameRecords(control, e);
        assertOneTrace(e.run, fault.trace);
    }
}

/* K: a second run in one process, a setup that fails, child processes, a reader that only pauses. */
TEST(BatchConsoleGuard, ASecondRunInOneProcessStartsClean)
{
    Row row;
    const ConsoleRun r = row.run("reuse", 10);
    ASSERT_TRUE(r.ended);
    ASSERT_EQ(0, r.code);
    ASSERT_EQ(std::string("ok"), r.result.toStdString());
}

TEST(BatchConsoleGuard, AGuardThatCannotBeSetUpStillLetsTheRunEnd)
{
    for( const Reads reads : { Reads::Gone, Reads::Stuck } )
        for( const bool onePipe : { false, true } )
        {
            Row row;
            row.out = reads;
            row.err = reads;
            row.onePipe = onePipe;
            const ConsoleRun r = row.run("no-setup", 10);
            ASSERT_TRUE(r.ended);
            ASSERT_EQ(2, r.code);
            ASSERT_TRUE(r.log == "[BATCH] NOTE\n" + QByteArray(kError));
            ASSERT_EQ(onePipe ? 1 : 2, static_cast<int>(r.traces.size()));
            for( const QByteArray &trace : r.traces ) ASSERT_TRUE(trace.endsWith(" reason=setup_failed undelivered_bytes=unknown"));
        }
    Row row; /* and uninstall() gives the original stream back */
    row.json = true;
    const ConsoleRun r = row.run("no-setup", 10);
    ASSERT_TRUE(r.ended);
    ASSERT_EQ(std::string("after\n"), r.err.toStdString());
}

TEST(BatchConsoleGuard, AChildProcessGetsNothingOfTheGuard)
{
    for( const Reads reads : { Reads::Everything, Reads::Gone } )
    {
        Row row;
        row.err = reads;
        const ConsoleRun r = row.run("children", 10);
        ASSERT_TRUE(r.ended);
        ASSERT_EQ(2, r.code);
        ASSERT_EQ(std::string("ended out\n|err\n|lingering"), r.result.toStdString());
        /* the second child lives for 4 s: it must not keep the readers' pipe open */
        if( reads == Reads::Everything ) ASSERT_TRUE(r.stderrEndMs < r.ms + 1500);
    }
}

TEST(BatchConsoleGuard, AReaderThatPausesGetsEverything)
{
    Row row;
    row.err = Reads::Late;
    const ConsoleRun r = row.run("burst", 10);
    ASSERT_TRUE(r.ended);
    ASSERT_EQ(2, r.code);
    assertNoTrace(r);
    ASSERT_EQ(2000, static_cast<int>(r.err.count('\n')));
    ASSERT_TRUE(r.err == r.log);
}
