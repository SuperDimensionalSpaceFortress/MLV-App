#include "BatchWorkerPool.h"
#include "AppToggleSettings.h"

#include <QCoreApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonParseError>
#include <QThread>
#include <QTimer>
#include <QUuid>

#ifdef Q_OS_WIN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <vector>
#ifndef PROC_THREAD_ATTRIBUTE_JOB_LIST
#define PROC_THREAD_ATTRIBUTE_JOB_LIST 0x0002000D /* ProcThreadAttributeValue( 13, FALSE, TRUE, FALSE ), Windows 10 */
#endif
#else
#include <cerrno>
#include <signal.h>
#include <sys/types.h>
#include <unistd.h>
#ifdef Q_OS_LINUX
#include <sys/prctl.h>
#endif
#endif

#if defined(Q_OS_LINUX) && QT_VERSION < QT_VERSION_CHECK(6, 0, 0)
namespace {

/* r15 (adversary c169d8ed A1): Qt 5 (a documented kit) has no QProcess::setChildProcessModifier. Its hook is the virtual
 * setupChildProcess, which runs in the child between fork and exec exactly as the Qt 6 modifier below does. */
class DeathSignalProcess : public QProcess
{
public:
    DeathSignalProcess( pid_t parentPid, QObject *parent ) : QProcess( parent ), m_parentPid( parentPid ) {}

protected:
    void setupChildProcess() override
    {
        if( ::prctl( PR_SET_PDEATHSIG, SIGKILL ) != 0 || ::getppid() != m_parentPid ) ::_exit( 127 );
    }

private:
    pid_t m_parentPid;
};

} // namespace
#endif

#ifdef Q_OS_WIN
namespace {

/* r5 A2 (adversary 09c50a6c A2): a job object that kills every process in it when its last handle closes. This
 * process holds the only handle (it is not inheritable), so the handle closes when this process ends in any way,
 * a crash or a TerminateProcess included, and Windows then kills every batch child (and anything a child started).
 * r6 (adversary b5b3d699 A3): one per child, so stopping a job ends that job's whole tree and no other's. */
HANDLE createKillOnCloseJob()
{
    HANDLE job = CreateJobObjectW( nullptr, nullptr );
    if( !job ) return nullptr;
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION info;
    ZeroMemory( &info, sizeof( info ) );
    info.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    if( !SetInformationJobObject( job, JobObjectExtendedLimitInformation, &info, sizeof( info ) ) )
    {
        CloseHandle( job );
        return nullptr;
    }
    return job;
}

/* Adversary b18048d4 A1: a completion port on which the job names every process it takes in (JOB_OBJECT_MSG_NEW_PROCESS,
 * the pid in the overlapped field). Tied to the job before the child is created, so no member goes unnamed. */
HANDLE createJobPort( HANDLE job )
{
    HANDLE port = CreateIoCompletionPort( INVALID_HANDLE_VALUE, nullptr, 0, 1 );
    if( !port ) return nullptr;
    JOBOBJECT_ASSOCIATE_COMPLETION_PORT association;
    association.CompletionKey = job;
    association.CompletionPort = port;
    if( !SetInformationJobObject( job, JobObjectAssociateCompletionPortInformation, &association, sizeof( association ) ) )
    {
        CloseHandle( port );
        return nullptr;
    }
    return port;
}

} // namespace
#endif

BatchWorkerPool::BatchWorkerPool( QObject *parent )
    : QObject( parent )
    , m_program( QCoreApplication::applicationFilePath() )
    , m_workerLockName( QStringLiteral("workers-%1.lock").arg( QUuid::createUuid().toString( QUuid::WithoutBraces ) ) )
{
}

BatchWorkerPool::~BatchWorkerPool()
{
    /* The window is closing: no child may outlive it holding a half-written frame. r6 (adversary b5b3d699 A3): nor may
     * its encoder, so the wait is for the whole tree. */
    stopAndWaitAll( 3000 );
}

bool BatchWorkerPool::stopAndWaitAll( int timeoutMs )
{
    bool allExited = true;
    const int waitMs = timeoutMs < 100 ? 100 : timeoutMs;
    for( auto it = m_children.begin(); it != m_children.end(); ++it )
    {
        Child &child = it.value();
        QProcess *process = child.process;
        if( !process ) continue;
        process->disconnect( this );
        QElapsedTimer clock; /* adversary b18048d4 A2: one waitMs per child, for its process and its tree together */
        clock.start();
        killTree( child );
        process->kill();
        const bool procFinished = process->state() == QProcess::NotRunning
                               || process->waitForFinished( treeWaitBudgetMs( waitMs, clock.elapsed() ) );
        /* CI-FLAKE-BATCH-WORKER-POOL-STOP-ENCODER-WAIT-1: gone means every process the tree ever held is signaled, not only
         * that the job counts none (BatchManager cleans scratch folders after this returns). As in settle(), the job's
         * news is read before its count. */
        const auto settledNow = [&child]() {
            trackMembers( child );
            return treeSettled( treeAlive( child ), child.members );
        };
        bool treeGone = settledNow();
        for( int left = treeWaitBudgetMs( waitMs, clock.elapsed() ); !treeGone && left > 0;
             left = treeWaitBudgetMs( waitMs, clock.elapsed() ) )
        {
            QThread::msleep( static_cast<unsigned long>( qMin( 10, left ) ) );
            treeGone = settledNow();
        }
        closeTree( child );
        if( !procFinished || !treeGone )
        {
            allExited = false;
            if( !procFinished && process->state() != QProcess::NotRunning )
            {
                /* ~QProcess() calls kill()+waitForFinished(-1), which would hang shutdown unboundedly
                 * on a wedged child. Detach it so it self-deletes if it exits later. */
                process->setParent( nullptr );
                connect( process, QOverload<int, QProcess::ExitStatus>::of( &QProcess::finished ),
                         process, &QObject::deleteLater );
                continue;
            }
        }
        delete process;
    }
    m_children.clear();
    return allExited;
}

void BatchWorkerPool::killTree( Child &child )
{
#ifdef Q_OS_WIN
    /* CI-FLAKE-BATCH-WORKER-POOL-STOP-ENCODER-WAIT-1: a handle to every process the job has named so far is taken while
     * each still runs, so the slot can wait for each to be signaled (settle, stopAndWaitAll). One that joins later is
     * named later, and the job stays pending until it is. */
    trackMembers( child );
    /* 0xf291 is the exit code QProcess::kill uses, which QProcess reports as a crash exit */
    if( child.job ) TerminateJobObject( static_cast<HANDLE>( child.job ), 0xf291 );
#else
    /* The child leads its own group (main.cpp exitWithBatchParent). Before it does, it has started nothing. */
    if( child.pid > 1 ) ::kill( -child.pid, SIGKILL );
#endif
}

bool BatchWorkerPool::treeAlive( const Child &child )
{
#ifdef Q_OS_WIN
    if( !child.job ) return false;
    JOBOBJECT_BASIC_ACCOUNTING_INFORMATION info;
    ZeroMemory( &info, sizeof( info ) );
    if( !QueryInformationJobObject( static_cast<HANDLE>( child.job ), JobObjectBasicAccountingInformation,
                                    &info, sizeof( info ), nullptr ) )
        return true; /* fail closed: cannot confirm process tree exited */
    /* adversary b18048d4 A1: also while a process the job ever held has not been named to trackMembers (call it first) */
    return jobPending( info.ActiveProcesses, info.TotalProcesses, child.membersSeen );
#else
    if( child.pid <= 1 ) return false;
    if( ::kill( -child.pid, 0 ) == 0 ) return true;
    /* Only ESRCH confirms the process group is gone; EPERM or other errors fail closed as still alive. */
    return errno != ESRCH;
#endif
}

void BatchWorkerPool::trackMembers( Child &child )
{
#ifdef Q_OS_WIN
    /* Adversary b18048d4 A1: a census of the job's live processes misses one that joins after it or has already left the
     * active count. The job instead names every process it takes in (JOB_OBJECT_MSG_NEW_PROCESS on its completion port,
     * posted as it takes the process in), so every one is accounted for: held until signaled, or proven gone. treeAlive
     * keeps the job pending until membersSeen reaches the job's TotalProcesses, so a message not read yet (or lost)
     * keeps the slot (fail closed). A3: nothing here throws into a kill or a shutdown. */
    if( !child.job || !child.port ) return;
    HANDLE job = static_cast<HANDLE>( child.job );
    HANDLE port = static_cast<HANDLE>( child.port );
    DWORD message = 0;
    ULONG_PTR key = 0;
    LPOVERLAPPED overlapped = nullptr;
    try
    {
        while( GetQueuedCompletionStatus( port, &message, &key, &overlapped, 0 ) )
        {
            if( message != JOB_OBJECT_MSG_NEW_PROCESS ) continue;
            const quint32 pid = static_cast<quint32>( reinterpret_cast<ULONG_PTR>( overlapped ) );
            if( !child.memberPids.contains( pid ) ) /* a held handle keeps its pid from being reused */
            {
                /* A3: the only allocation, made before a handle is open, so the appends below cannot throw */
                child.members.reserve( child.members.size() + 1 );
                child.memberPids.reserve( child.memberPids.size() + 1 );
                HANDLE h = OpenProcess( SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid );
                BOOL in = FALSE;
                const bool decided = h ? IsProcessInJob( h, job, &in ) != FALSE
                                       : GetLastError() == ERROR_INVALID_PARAMETER; /* no object: gone for good */
                if( !decided )
                {
                    if( h ) CloseHandle( h );
                    /* asked again on the next call; if it cannot be put back, the job never counts as settled */
                    PostQueuedCompletionStatus( port, message, key, overlapped );
                    break;
                }
                if( h && in )
                {
                    child.members.append( h );
                    child.memberPids.append( pid );
                }
                else if( h ) CloseHandle( h ); /* the pid now names a process outside this job: the one named is gone */
            }
            ++child.membersSeen;
        }
    }
    catch( ... )
    {
        /* A3: out of memory before a handle was opened. The message is put back; if it cannot be, the job never counts
         * as settled and keeps its slot. */
        if( message == JOB_OBJECT_MSG_NEW_PROCESS ) PostQueuedCompletionStatus( port, message, key, overlapped );
    }
#else
    Q_UNUSED( child );
#endif
}

bool BatchWorkerPool::jobPending( quint32 activeProcesses, quint32 totalProcesses, quint32 membersSeen )
{
    return activeProcesses > 0 || membersSeen < totalProcesses;
}

int BatchWorkerPool::treeWaitBudgetMs( int waitMs, qint64 elapsedMs )
{
    if( elapsedMs <= 0 ) return waitMs;
    return elapsedMs >= waitMs ? 0 : static_cast<int>( waitMs - elapsedMs );
}

bool BatchWorkerPool::waitForTree( int waitMs, const std::function<qint64()> &elapsedMs, const std::function<bool()> &probe,
                                   const std::function<void( int )> &sleepMs )
{
    bool gone = probe();
    for( int left = treeWaitBudgetMs( waitMs, elapsedMs() ); !gone && left > 0; left = treeWaitBudgetMs( waitMs, elapsedMs() ) )
    {
        sleepMs( qMin( 10, left ) );
        gone = probe();
    }
    return gone;
}

bool BatchWorkerPool::treeSettled( bool jobHasActiveProcesses, const QVector<void*> &memberHandles )
{
#ifdef Q_OS_WIN
    if( jobHasActiveProcesses ) return false;
    for( void *h : memberHandles )
        if( WaitForSingleObject( static_cast<HANDLE>( h ), 0 ) != WAIT_OBJECT_0 ) return false; /* fail closed */
    return true;
#else
    Q_UNUSED( memberHandles );
    return !jobHasActiveProcesses;
#endif
}

void BatchWorkerPool::closeTree( Child &child )
{
#ifdef Q_OS_WIN
    for( void *h : child.members ) CloseHandle( static_cast<HANDLE>( h ) );
    if( child.job ) CloseHandle( static_cast<HANDLE>( child.job ) ); /* kill-on-close: anything left dies here */
    if( child.port ) CloseHandle( static_cast<HANDLE>( child.port ) );
#endif
    child.members.clear();
    child.memberPids.clear();
    child.port = nullptr;
    child.membersSeen = 0;
    child.job = nullptr;
    child.pid = 0;
}

int BatchWorkerPool::runningGpuCount() const
{
    int n = 0;
    for( auto it = m_children.constBegin(); it != m_children.constEnd(); ++it )
        if( it.value().gpuExport ) ++n;
    return n;
}

bool BatchWorkerPool::isRunningGpu( const QString &jobId ) const
{
    const auto it = m_children.constFind( jobId );
    return it != m_children.constEnd() && it.value().gpuExport;
}

QStringList BatchWorkerPool::childArguments( const QString &jobFile )
{
    return QStringList() << QStringLiteral("--batch") << QStringLiteral("--job") << jobFile
                         << QStringLiteral("--progress-json");
}

QProcessEnvironment BatchWorkerPool::childEnvironment( const QProcessEnvironment &base, bool gpuExport,
                                                       const QString &appPath,
                                                       const QString &pinnedReconDllPath,
                                                       const QString &pinnedGpuUuid,
                                                       const QString &pinnedReconDllSha256 )
{
    QProcessEnvironment env = base;
    app_toggle_settings::stripGuiManagedEnvVars( env );
    env.remove( QStringLiteral("MLVAPP_GPU_EXPORT") );
    env.remove( QStringLiteral("MLVAPP_GPU_EXPORT_TRUSTED") );
    env.remove( QStringLiteral("MLVAPP_GPU_EXPORT_EXPECTED_DLL_SHA256") );
    if( gpuExport )
    {
        env.insert( QStringLiteral("MLVAPP_GPU_EXPORT"), QStringLiteral("1") );
        env.insert( QStringLiteral("MLVAPP_GPU_EXPORT_TRUSTED"), QStringLiteral("1") );
        if( !pinnedGpuUuid.isEmpty() )
            env.insert( QStringLiteral("CUDA_VISIBLE_DEVICES"), pinnedGpuUuid );
        if( !pinnedReconDllPath.isEmpty() )
        {
            const QFileInfo fi( pinnedReconDllPath );
            const QString canonical = fi.canonicalFilePath();
            const QString normalized = canonical.isEmpty() ? QDir::cleanPath( fi.absoluteFilePath() ) : canonical;
            env.insert( QStringLiteral("MLVAPP_GPU_EXPORT_DLL"), normalized );
            env.remove( QStringLiteral("MLVAPP_GPU_RECON_DLL") );
        }
        else if( !appPath.isEmpty() )
        {
            const QString appDir = QFileInfo( appPath ).absolutePath();
            for( const QString &key : { QStringLiteral("MLVAPP_GPU_EXPORT_DLL"), QStringLiteral("MLVAPP_GPU_RECON_DLL") } )
            {
                const QString raw = env.value( key ).trimmed();
                if( raw.isEmpty() ) continue;
                const QString resolved = QFileInfo( raw ).isRelative() ? QDir( appDir ).absoluteFilePath( raw ) : raw;
                const QFileInfo fi( resolved );
                const QString canonical = fi.canonicalFilePath();
                env.insert( key, canonical.isEmpty() ? QDir::cleanPath( fi.absoluteFilePath() ) : canonical );
            }
        }
        if( !pinnedReconDllSha256.isEmpty() )
            env.insert( QStringLiteral("MLVAPP_GPU_EXPORT_EXPECTED_DLL_SHA256"), pinnedReconDllSha256 );
    }
    return env;
}

bool BatchWorkerPool::start( const QString &jobId, const QString &jobFile, bool gpuExport,
                             const QString &pinnedReconDllPath, const QString &pinnedGpuUuid,
                             const QString &pinnedReconDllSha256, QString *error )
{
    if( m_children.contains( jobId ) )
    {
        if( error ) *error = QStringLiteral("job is already running");
        return false;
    }
    if( gpuExport && hasRunningGpuJob() )
    {
        if( error ) *error = QStringLiteral("a GPU export job is already running");
        return false;
    }
    if( !QFileInfo( jobFile ).isFile() )
    {
        if( error ) *error = QStringLiteral("job file is missing: %1").arg( jobFile );
        return false;
    }

#ifdef Q_OS_WIN
    /* r5 A2 (adversary 09c50a6c A2): the child is created inside the kill-on-close job (PROC_THREAD_ATTRIBUTE_JOB_LIST),
     * so there is no moment in which it runs outside it. If the job cannot be set up, the child is not started: a
     * child that could outlive an abruptly ended window could be started a second time on the same output by the
     * next window that takes the queue. */
    HANDLE job = createKillOnCloseJob();
    HANDLE port = job ? createJobPort( job ) : nullptr;
    SIZE_T attributeBytes = 0;
    InitializeProcThreadAttributeList( nullptr, 1, 0, &attributeBytes );
    std::vector<char> attributeStorage( attributeBytes ? attributeBytes : 1 );
    auto attributes = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>( attributeStorage.data() );
    const bool listReady = job && port && attributeBytes > 0
                        && InitializeProcThreadAttributeList( attributes, 1, 0, &attributeBytes );
    const bool jobListed = listReady
        && UpdateProcThreadAttribute( attributes, 0, PROC_THREAD_ATTRIBUTE_JOB_LIST, &job, sizeof( job ), nullptr, nullptr );
    if( !jobListed )
    {
        const DWORD code = GetLastError();
        if( listReady ) DeleteProcThreadAttributeList( attributes );
        if( port ) CloseHandle( port );
        if( job ) CloseHandle( job );
        if( error ) *error = QStringLiteral("could not tie the export to this window (Windows job object, error %1); "
                                            "not started").arg( code );
        return false;
    }
    STARTUPINFOEXW startupEx;
    ZeroMemory( &startupEx, sizeof( startupEx ) );
#endif

#if defined(Q_OS_LINUX) && QT_VERSION < QT_VERSION_CHECK(6, 0, 0)
    QProcess *process = new DeathSignalProcess( ::getpid(), this );
#else
    QProcess *process = new QProcess( this );
#endif
    process->setProgram( m_program );
    process->setArguments( childArguments( jobFile ) );
    QProcessEnvironment environment = childEnvironment( QProcessEnvironment::systemEnvironment(), gpuExport,
                                                        m_program, pinnedReconDllPath, pinnedGpuUuid, pinnedReconDllSha256 );
#ifndef Q_OS_WIN
    /* r5 A3 (adversary f8b017a7 A3): no job object here, so the child watches this process itself (main.cpp
     * exitWithBatchParent) and exits once it is gone, on macOS as on Linux. */
    environment.insert( QStringLiteral("MLVAPP_BATCH_PARENT_PID"), QString::number( QCoreApplication::applicationPid() ) );
    /* r6 (adversary b5b3d699 A2): beside the job documents, so every window of this queue sees every window's lock */
    environment.insert( QStringLiteral("MLVAPP_BATCH_WORKER_LOCK"),
                        QFileInfo( jobFile ).absolutePath() + QLatin1Char('/') + m_workerLockName );
#endif
    process->setProcessEnvironment( environment );
    process->setProcessChannelMode( QProcess::SeparateChannels );
    process->setWorkingDirectory( QFileInfo( m_program ).absolutePath() );
#ifdef Q_OS_WIN
    /* MLV-LANE-CONSOLE-HIDDEN-1 doctrine: a spawned child never opens a window of its own. r5 A2: Qt's own startup info
     * (its pipe handles) is copied into an extended one that carries the job list. Both live until start() returns. */
    process->setCreateProcessArgumentsModifier( [&startupEx, attributes]( QProcess::CreateProcessArguments *args ) {
        args->flags |= 0x08000000; /* CREATE_NO_WINDOW */
        startupEx.StartupInfo = *args->startupInfo;
        startupEx.StartupInfo.cb = sizeof( STARTUPINFOEXW );
        startupEx.lpAttributeList = attributes;
        args->startupInfo = &startupEx.StartupInfo;
        args->flags |= EXTENDED_STARTUPINFO_PRESENT;
    } );
#elif defined(Q_OS_LINUX)
    /* r5 A2 sibling: on Linux the kernel kills the child when the thread that started it (the UI thread) ends.
     * A Qt 5 build does the same in DeathSignalProcess::setupChildProcess (r15, adversary c169d8ed A1). */
#if QT_VERSION >= QT_VERSION_CHECK(6, 0, 0)
    const pid_t parentPid = ::getpid();
    process->setChildProcessModifier( [parentPid]() {
        /* r5 A3 sibling: a PDEATHSIG that did not take, or a window that ended before it did, ends the child here */
        if( ::prctl( PR_SET_PDEATHSIG, SIGKILL ) != 0 || ::getppid() != parentPid ) ::_exit( 127 );
    } );
#endif
#endif

    Child child;
    child.process = process;
    child.gpuExport = gpuExport;
#ifdef Q_OS_WIN
    child.job = job;
    child.port = port;
#endif
    m_children.insert( jobId, child );

    connect( process, &QProcess::readyReadStandardOutput, this, [this, jobId]() { drainStdout( jobId, false ); } );
    connect( process, &QProcess::readyReadStandardError, this, [this, jobId]() { drainStderr( jobId, false ); } );
    connect( process, QOverload<int, QProcess::ExitStatus>::of( &QProcess::finished ), this, /* Qt 5 overloads finished */
             [this, jobId]( int exitCode, QProcess::ExitStatus status ) { finish( jobId, exitCode, status ); } );
    /* fable key3 B3: on Windows QProcess emits FailedToStart from inside start(). Finishing the job there would
     * report it Failed before the caller marks it Running, and the caller would then overwrite Failed with
     * Running for a child that does not exist. A failure inside start() is returned to the caller instead; a
     * later (asynchronous) FailedToStart still finishes the job through the signal. */
    connect( process, &QProcess::errorOccurred, this, [this, jobId]( QProcess::ProcessError e ) {
        if( e != QProcess::FailedToStart ) return;
        if( m_startingJobId == jobId ) { m_startFailed = true; return; }
        finish( jobId, -1, QProcess::CrashExit );
    } );

    m_startingJobId = jobId;
    m_startFailed = false;
    process->start();
    m_startingJobId.clear();
#ifdef Q_OS_WIN
    /* r5 A2: CreateProcess has run; the modifier refers to locals of this call, so it must never run again */
    process->setCreateProcessArgumentsModifier( QProcess::CreateProcessArgumentModifier() );
    DeleteProcThreadAttributeList( attributes );
#endif
    if( m_startFailed )
    {
        m_startFailed = false;
        if( error ) *error = QStringLiteral("could not start %1: %2").arg( m_program, process->errorString() );
        Child failed = m_children.take( jobId );
        closeTree( failed );
        process->disconnect( this );
        process->deleteLater();
        return false;
    }
    /* r6 A3: kept here because QProcess forgets the pid when the child ends, while its group may still hold an encoder */
    auto started = m_children.find( jobId );
    if( started != m_children.end() ) started.value().pid = static_cast<int>( process->processId() );
    return true;
}

void BatchWorkerPool::stop( const QString &jobId )
{
    auto it = m_children.find( jobId );
    if( it == m_children.end() || !it.value().process ) return;
    if( it.value().exited ) return; /* r6 A3: it ended on its own and its tree is already being ended */
    it.value().stopping = true;
    /* A console child ignores WM_CLOSE on Windows; kill is the only stop that always lands. A CDNG job
     * resumes from the frames already on disk (--resume), so nothing finished is lost. r6 (adversary b5b3d699 A3): the
     * whole tree, so a rendered export's encoder stops with it. */
    killTree( it.value() );
    it.value().process->kill();
}

void BatchWorkerPool::stopAll()
{
    const QStringList ids = m_children.keys();
    for( const QString &id : ids ) stop( id );
}

void BatchWorkerPool::drainStdout( const QString &jobId, bool flush )
{
    auto it = m_children.find( jobId );
    if( it == m_children.end() ) return;
    Child &child = it.value();
    child.stdoutBuffer += child.process->readAllStandardOutput();
    for( ;; )
    {
        int nl = child.stdoutBuffer.indexOf( '\n' );
        if( nl < 0 )
        {
            if( !flush || child.stdoutBuffer.trimmed().isEmpty() ) break;
            nl = child.stdoutBuffer.size();
        }
        const QByteArray line = child.stdoutBuffer.left( nl ).trimmed();
        child.stdoutBuffer.remove( 0, qMin( nl + 1, child.stdoutBuffer.size() ) );
        if( line.isEmpty() ) continue;
        QJsonParseError parseError;
        const QJsonDocument doc = QJsonDocument::fromJson( line, &parseError );
        if( doc.isObject() ) emit jobEvent( jobId, doc.object() );
        else emit jobLog( jobId, QString::fromUtf8( line ) );
        /* An emitted signal may have stopped the job; re-find before touching the buffer again. */
        it = m_children.find( jobId );
        if( it == m_children.end() ) return;
    }
}

void BatchWorkerPool::drainStderr( const QString &jobId, bool flush )
{
    auto it = m_children.find( jobId );
    if( it == m_children.end() ) return;
    Child &child = it.value();
    child.stderrBuffer += child.process->readAllStandardError();
    for( ;; )
    {
        int nl = child.stderrBuffer.indexOf( '\n' );
        if( nl < 0 )
        {
            if( !flush || child.stderrBuffer.trimmed().isEmpty() ) break;
            nl = child.stderrBuffer.size();
        }
        const QByteArray line = child.stderrBuffer.left( nl ).trimmed();
        child.stderrBuffer.remove( 0, qMin( nl + 1, child.stderrBuffer.size() ) );
        if( !line.isEmpty() ) emit jobLog( jobId, QString::fromUtf8( line ) );
        it = m_children.find( jobId );
        if( it == m_children.end() ) return;
    }
}

void BatchWorkerPool::finish( const QString &jobId, int exitCode, QProcess::ExitStatus status )
{
    auto it = m_children.find( jobId );
    if( it == m_children.end() || it.value().exited ) return;
    it.value().exited = true;
    it.value().exitCode = exitCode;
    it.value().exitStatus = status;
    killTree( it.value() ); /* r6 A3: a crashed child's encoder too; nothing it started outlives the job */
    drainStdout( jobId, true );
    drainStderr( jobId, true );
    settle( jobId );
}

void BatchWorkerPool::settle( const QString &jobId )
{
    auto it = m_children.find( jobId );
    if( it == m_children.end() ) return;
    /* r6 (adversary b5b3d699 A3): the slot and the job's output are given back only once nothing of its tree runs. A
     * timer, not a wait: the UI thread never blocks here, and the job cannot restart while it is listed.
     * CI-FLAKE-BATCH-WORKER-POOL-STOP-ENCODER-WAIT-1: "nothing runs" is every tracked process object signaled, not only
     * the job's ActiveProcesses at 0 (the kernel lowers that first). No deadline, as before: the slot is held until then. */
    trackMembers( it.value() ); /* first: the job's news, then its count (a process named after the count is missed) */
    if( !treeSettled( treeAlive( it.value() ), it.value().members ) )
    {
        QTimer::singleShot( 20, this, [this, jobId]() { settle( jobId ); } );
        return;
    }
    Child child = it.value();
    m_children.erase( it );
    closeTree( child );
    if( child.process )
    {
        child.process->disconnect( this );
        child.process->deleteLater();
    }
    emit jobFinished( jobId, child.exitStatus == QProcess::NormalExit ? child.exitCode : -1, child.stopping );
}
