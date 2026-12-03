#include "BatchWorkerPool.h"

#include <QCoreApplication>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonParseError>

#ifdef Q_OS_WIN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <vector>
#ifndef PROC_THREAD_ATTRIBUTE_JOB_LIST
#define PROC_THREAD_ATTRIBUTE_JOB_LIST 0x0002000D /* ProcThreadAttributeValue( 13, FALSE, TRUE, FALSE ), Windows 10 */
#endif
#elif defined(Q_OS_LINUX)
#include <signal.h>
#include <sys/prctl.h>
#include <unistd.h>
#endif

#ifdef Q_OS_WIN
namespace {

/* r5 A2 (adversary 09c50a6c A2): a job object that kills every process in it when its last handle closes. This
 * process holds the only handle (it is not inheritable), so the handle closes when this process ends in any way,
 * a crash or a TerminateProcess included, and Windows then kills every batch child (and anything a child started). */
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
{
}

BatchWorkerPool::~BatchWorkerPool()
{
    /* The window is closing: no child may outlive it holding a half-written frame. */
    for( auto it = m_children.begin(); it != m_children.end(); ++it )
    {
        QProcess *process = it.value().process;
        if( !process ) continue;
        process->disconnect( this );
        process->kill();
        process->waitForFinished( 3000 );
        delete process;
    }
    m_children.clear();
#ifdef Q_OS_WIN
    /* r5 A2: the job's last handle; anything still in it dies here too */
    if( m_killOnCloseJob ) CloseHandle( static_cast<HANDLE>( m_killOnCloseJob ) );
    m_killOnCloseJob = nullptr;
#endif
}

QStringList BatchWorkerPool::childArguments( const QString &jobFile )
{
    return QStringList() << QStringLiteral("--batch") << QStringLiteral("--job") << jobFile
                         << QStringLiteral("--progress-json");
}

QProcessEnvironment BatchWorkerPool::childEnvironment()
{
    return QProcessEnvironment::systemEnvironment();
}

bool BatchWorkerPool::start( const QString &jobId, const QString &jobFile, QString *error )
{
    if( m_children.contains( jobId ) )
    {
        if( error ) *error = QStringLiteral("job is already running");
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
    if( !m_killOnCloseJob ) m_killOnCloseJob = createKillOnCloseJob();
    HANDLE job = static_cast<HANDLE>( m_killOnCloseJob );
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
        if( error ) *error = QStringLiteral("could not tie the export to this window (Windows job object, error %1); "
                                            "not started").arg( code );
        return false;
    }
    STARTUPINFOEXW startupEx;
    ZeroMemory( &startupEx, sizeof( startupEx ) );
#endif

    QProcess *process = new QProcess( this );
    process->setProgram( m_program );
    process->setArguments( childArguments( jobFile ) );
    QProcessEnvironment environment = childEnvironment(); /* the GPU export switches included, as the CLI reads them */
#ifndef Q_OS_WIN
    /* r5 A3 (adversary f8b017a7 A3): no job object here, so the child watches this process itself (main.cpp
     * exitWithBatchParent) and exits once it is gone, on macOS as on Linux. */
    environment.insert( QStringLiteral("MLVAPP_BATCH_PARENT_PID"), QString::number( QCoreApplication::applicationPid() ) );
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
    /* r5 A2 sibling: on Linux the kernel kills the child when the thread that started it (the UI thread) ends. */
    const pid_t parentPid = ::getpid();
    process->setChildProcessModifier( [parentPid]() {
        /* r5 A3 sibling: a PDEATHSIG that did not take, or a window that ended before it did, ends the child here */
        if( ::prctl( PR_SET_PDEATHSIG, SIGKILL ) != 0 || ::getppid() != parentPid ) ::_exit( 127 );
    } );
#endif

    Child child;
    child.process = process;
    m_children.insert( jobId, child );

    connect( process, &QProcess::readyReadStandardOutput, this, [this, jobId]() { drainStdout( jobId, false ); } );
    connect( process, &QProcess::readyReadStandardError, this, [this, jobId]() { drainStderr( jobId, false ); } );
    connect( process, &QProcess::finished, this,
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
        m_children.remove( jobId );
        process->disconnect( this );
        process->deleteLater();
        return false;
    }
    return true;
}

void BatchWorkerPool::stop( const QString &jobId )
{
    auto it = m_children.find( jobId );
    if( it == m_children.end() || !it.value().process ) return;
    it.value().stopping = true;
    /* A console child ignores WM_CLOSE on Windows; kill is the only stop that always lands. A CDNG job
     * resumes from the frames already on disk (--resume), so nothing finished is lost. */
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
    if( it == m_children.end() ) return;
    drainStdout( jobId, true );
    drainStderr( jobId, true );
    it = m_children.find( jobId );
    if( it == m_children.end() ) return;
    const bool stopped = it.value().stopping;
    QProcess *process = it.value().process;
    m_children.erase( it );
    if( process )
    {
        process->disconnect( this );
        process->deleteLater();
    }
    emit jobFinished( jobId, status == QProcess::NormalExit ? exitCode : -1, stopped );
}
