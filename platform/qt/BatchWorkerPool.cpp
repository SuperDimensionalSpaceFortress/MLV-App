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
#include <cstddef>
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
        /* CI-FLAKE-BATCH-WORKER-POOL-STOP-ENCODER-WAIT-1: one waitMs per child, for its process and its tree together */
        QElapsedTimer clock;
        clock.start();
        const auto elapsedMs = [&clock]() { return ( clock.nsecsElapsed() + 999999 ) / 1000000; }; /* whole ms, rounded up */
        killTree( child );
        process->kill();
        const int processLeftMs = treeWaitBudgetMs( waitMs, elapsedMs() );
        const bool procFinished = process->state() == QProcess::NotRunning
                               || ( processLeftMs > 0 && process->waitForFinished( processLeftMs ) );
        /* Gone means the job counts no active process and every census handle is signaled (BatchManager cleans scratch
         * folders after this returns), inside what is left of the same waitMs. */
        const bool treeGone = waitForTree( waitMs, elapsedMs,
                                           [&child]( const std::function<bool()> &spent ) {
                                               const bool active = treeAlive( child );
                                               if( active && !spent() ) trackMembers( child );
                                               return !spent() && treeSettled( active, child.members );
                                           },
                                           []( int ms ) { QThread::msleep( static_cast<unsigned long>( ms ) ); } );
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
    /* CI-FLAKE-BATCH-WORKER-POOL-STOP-ENCODER-WAIT-1: a handle to every listed process of the tree is taken while each
     * still runs, so the slot can wait for each to be signaled (treeSettled). */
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
    return info.ActiveProcesses > 0;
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
    /* The job's census (nested jobs included). Each pid not yet held is opened and kept only when IsProcessInJob
     * confirms it is still this job's (residual r2 in the header). Holding the handle keeps the pid from being reused.
     * A short read (ERROR_MORE_DATA) still lists the pids that fit: those are held, and the job is asked again with
     * room for all of it. Nothing here throws into a kill or a shutdown; what is held stays held. */
    if( !child.job ) return;
    HANDLE job = static_cast<HANDLE>( child.job );
    try
    {
        DWORD capacity = 64;
        for( int attempt = 0; attempt < 4; ++attempt )
        {
            std::vector<char> buffer( offsetof( JOBOBJECT_BASIC_PROCESS_ID_LIST, ProcessIdList ) + capacity * sizeof( ULONG_PTR ), 0 );
            auto list = reinterpret_cast<JOBOBJECT_BASIC_PROCESS_ID_LIST *>( buffer.data() );
            const bool whole = QueryInformationJobObject( job, JobObjectBasicProcessIdList, list,
                                                          static_cast<DWORD>( buffer.size() ), nullptr ) != FALSE;
            if( !whole && GetLastError() != ERROR_MORE_DATA ) return;
            for( DWORD i = 0; i < list->NumberOfProcessIdsInList && i < capacity; ++i )
            {
                const quint32 pid = static_cast<quint32>( list->ProcessIdList[i] );
                if( child.memberPids.contains( pid ) ) continue;
                HANDLE h = OpenProcess( SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid );
                if( !h ) continue; /* its object is freed (already signaled), or residual r2 */
                BOOL inJob = FALSE;
                if( !IsProcessInJob( h, job, &inJob ) || !inJob )
                {
                    CloseHandle( h ); /* the pid now names another process: residual r2 */
                    continue;
                }
                try
                {
                    child.members.append( h );
                }
                catch( ... )
                {
                    CloseHandle( h );
                    throw;
                }
                child.memberPids.append( pid );
            }
            if( whole ) return;
            const DWORD needed = list->NumberOfAssignedProcesses;
            capacity = needed > capacity ? needed + 16 : capacity * 2;
        }
    }
    catch( ... )
    {
        /* out of memory: the next census (settle() or stopAndWaitAll, while the job counts an active process) asks again */
    }
#else
    Q_UNUSED( child );
#endif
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

int BatchWorkerPool::treeWaitBudgetMs( int waitMs, qint64 elapsedMs )
{
    if( elapsedMs <= 0 ) return waitMs;
    return elapsedMs >= waitMs ? 0 : static_cast<int>( waitMs - elapsedMs );
}

bool BatchWorkerPool::waitForTree( int waitMs, const std::function<qint64()> &elapsedMs,
                                   const std::function<bool( const std::function<bool()> &spent )> &probe,
                                   const std::function<void( int )> &sleepMs )
{
    const std::function<bool()> spent = [&]() { return treeWaitBudgetMs( waitMs, elapsedMs() ) <= 0; };
    for( ;; )
    {
        if( spent() ) return false; /* no probe starts once the wait is spent */
        const bool gone = probe( spent );
        const int left = treeWaitBudgetMs( waitMs, elapsedMs() );
        if( left <= 0 ) return false; /* a probe that ended after the wait does not count */
        if( gone ) return true;
        sleepMs( qMin( 10, left ) );
    }
}

void BatchWorkerPool::closeTree( Child &child )
{
#ifdef Q_OS_WIN
    for( void *h : child.members ) CloseHandle( static_cast<HANDLE>( h ) );
    if( child.job ) CloseHandle( static_cast<HANDLE>( child.job ) ); /* kill-on-close: anything left dies here */
#endif
    child.members.clear();
    child.memberPids.clear();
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
    SIZE_T attributeBytes = 0;
    InitializeProcThreadAttributeList( nullptr, 1, 0, &attributeBytes );
    std::vector<char> attributeStorage( attributeBytes ? attributeBytes : 1 );
    auto attributes = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>( attributeStorage.data() );
    const bool listReady = job && attributeBytes > 0 && InitializeProcThreadAttributeList( attributes, 1, 0, &attributeBytes );
    const bool jobListed = listReady
        && UpdateProcThreadAttribute( attributes, 0, PROC_THREAD_ATTRIBUTE_JOB_LIST, &job, sizeof( job ), nullptr, nullptr );
    if( !jobListed )
    {
        const DWORD code = GetLastError();
        if( listReady ) DeleteProcThreadAttributeList( attributes );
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
     * CI-FLAKE-BATCH-WORKER-POOL-STOP-ENCODER-WAIT-1: "nothing runs" is every census handle signaled, not only the job's
     * ActiveProcesses at 0 (the kernel lowers that first). No deadline, as before: the slot is held until then. */
    const bool active = treeAlive( it.value() );
    if( active ) trackMembers( it.value() );
    if( !treeSettled( active, it.value().members ) )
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
