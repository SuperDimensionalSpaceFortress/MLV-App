#include "BatchWorkerPool.h"

#include <QCoreApplication>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonParseError>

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
}

QStringList BatchWorkerPool::childArguments( const QString &jobFile )
{
    return QStringList() << QStringLiteral("--batch") << QStringLiteral("--job") << jobFile
                         << QStringLiteral("--progress-json");
}

QProcessEnvironment BatchWorkerPool::childEnvironment( const QProcessEnvironment &base, bool gpuExport )
{
    QProcessEnvironment env = base;
    env.remove( QStringLiteral("MLVAPP_GPU_EXPORT") );
    env.remove( QStringLiteral("MLVAPP_GPU_EXPORT_TRUSTED") );
    if( gpuExport )
    {
        env.insert( QStringLiteral("MLVAPP_GPU_EXPORT"), QStringLiteral("1") );
        env.insert( QStringLiteral("MLVAPP_GPU_EXPORT_TRUSTED"), QStringLiteral("1") );
    }
    return env;
}

bool BatchWorkerPool::start( const QString &jobId, const QString &jobFile, bool gpuExport, QString *error )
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

    QProcess *process = new QProcess( this );
    process->setProgram( m_program );
    process->setArguments( childArguments( jobFile ) );
    process->setProcessChannelMode( QProcess::SeparateChannels );
    process->setWorkingDirectory( QFileInfo( m_program ).absolutePath() );
    process->setProcessEnvironment( childEnvironment( QProcessEnvironment::systemEnvironment(), gpuExport ) );
#ifdef Q_OS_WIN
    /* MLV-LANE-CONSOLE-HIDDEN-1 doctrine: a spawned child never opens a window of its own.
     * IN-APP-BATCH-ORCHESTRATOR-PARITY-1: and it runs below normal priority, so the queue can use every core
     * while the window (and anything else the user does) still comes first. */
    process->setCreateProcessArgumentsModifier( []( QProcess::CreateProcessArguments *args ) {
        args->flags |= 0x08000000; /* CREATE_NO_WINDOW */
        args->flags |= 0x00004000; /* BELOW_NORMAL_PRIORITY_CLASS */
    } );
#endif

    Child child;
    child.process = process;
    m_children.insert( jobId, child );

    connect( process, &QProcess::readyReadStandardOutput, this, [this, jobId]() { drainStdout( jobId, false ); } );
    connect( process, &QProcess::readyReadStandardError, this, [this, jobId]() { drainStderr( jobId, false ); } );
    connect( process, &QProcess::finished, this,
             [this, jobId]( int exitCode, QProcess::ExitStatus status ) { finish( jobId, exitCode, status ); } );
    connect( process, &QProcess::errorOccurred, this, [this, jobId]( QProcess::ProcessError e ) {
        if( e == QProcess::FailedToStart ) finish( jobId, -1, QProcess::CrashExit );
    } );

    process->start();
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
