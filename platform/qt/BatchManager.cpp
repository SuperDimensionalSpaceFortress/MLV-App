#include "BatchManager.h"

#include "AutomationSettings.h"
#include "../../src/batch/BatchRenderedVideoPlan.h"

#include <QDir>
#include <QFile>
#include <QSettings>
#include <QStandardPaths>

namespace {

/* The CLI's own --export-format parser decides, so the queue and the child never disagree. */
bool isRenderedFormat( const QString &format )
{
    return batchExportFormatRequestFromString( format ).format != BatchExportFormat::Cdng;
}

} // namespace

BatchManager::BatchManager( const QString &storeDirectory, QObject *parent )
    : QObject( parent )
    , m_store( storeDirectory )
{
    connect( &m_pool, &BatchWorkerPool::jobEvent, this, &BatchManager::onJobEvent );
    connect( &m_pool, &BatchWorkerPool::jobFinished, this, &BatchManager::onJobFinished );
    connect( &m_pool, &BatchWorkerPool::jobLog, this, [this]( const QString &id, const QString &line ) {
        m_lastLog.insert( id, line );
        emit jobLog( id, line );
    } );
}

QString BatchManager::defaultStoreDirectory()
{
    return QDir( QStandardPaths::writableLocation( QStandardPaths::AppDataLocation ) ).filePath( QStringLiteral("batch-queue") );
}

bool BatchManager::renderedJobsAllowed()
{
    auto store = automation_settings::openAppSettings();
    return store->value( QStringLiteral("batchQueue/renderedJobsAllowed"), false ).toBool();
}

void BatchManager::setRenderedJobsAllowed( bool allowed )
{
    auto store = automation_settings::openAppSettings();
    store->setValue( QStringLiteral("batchQueue/renderedJobsAllowed"), allowed );
}

bool BatchManager::loadQueue( QString *error )
{
    const bool ok = m_store.load( error );
    emit queueChanged();
    return ok;
}

bool BatchManager::addJob( const BatchJob &job, qint64 estimatedFrames, QString *error )
{
    if( isRenderedFormat( job.exportFormat ) && !renderedJobsAllowed() )
    {
        if( error ) *error = tr( "Rendered-video jobs are not enabled in the batch queue yet: they wait for the "
                                 "receipt parity check (MLVApp --receipt-parity) to pass. Use the Export dialog "
                                 "for rendered video, or queue CinemaDNG." );
        return false;
    }
    if( job.outputPath.isEmpty() )
    {
        if( error ) *error = tr( "Choose a destination folder first." );
        return false;
    }
    if( !m_store.add( job, estimatedFrames, error ) ) return false;
    QueuedJob *q = m_store.find( job.id );
    if( !m_store.writeJobFile( *q, error ) )
    {
        m_store.remove( job.id );
        return false;
    }
    persist();
    emit queueChanged();
    schedule();
    return true;
}

void BatchManager::removeJob( const QString &id )
{
    if( m_pool.isRunning( id ) ) return; /* stop it first */
    if( !m_store.remove( id ) ) return;
    QFile::remove( m_store.jobFilePath( id ) );
    QDir( QDir( m_store.directory() ).filePath( QStringLiteral("jobs/%1").arg( id ) ) ).removeRecursively();
    persist();
    emit queueChanged();
}

void BatchManager::moveJob( const QString &id, int delta )
{
    if( !m_store.move( id, delta ) ) return;
    persist();
    emit queueChanged();
}

void BatchManager::pauseJob( const QString &id )
{
    QueuedJob *q = m_store.find( id );
    if( !q ) return;
    if( q->state == QueuedJobState::Running )
    {
        m_stopIntent.insert( id, StopIntent::Pause );
        m_pool.stop( id );
        return; /* onJobFinished settles the state */
    }
    if( q->state == QueuedJobState::Queued )
    {
        q->state = QueuedJobState::Paused;
        persist();
        emit jobChanged( id );
    }
}

void BatchManager::resumeJob( const QString &id )
{
    QueuedJob *q = m_store.find( id );
    if( !q || q->state != QueuedJobState::Paused ) return;
    /* A CDNG job picks up from the frames already written. */
    if( !isRenderedFormat( q->job.exportFormat ) && q->framesDone > 0 && !q->job.resume )
    {
        q->job.resume = true;
        QString error;
        m_store.writeJobFile( *q, &error );
    }
    q->state = QueuedJobState::Queued;
    persist();
    emit jobChanged( id );
    schedule();
}

void BatchManager::cancelJob( const QString &id )
{
    QueuedJob *q = m_store.find( id );
    if( !q || BatchJobStore::isFinished( q->state ) ) return;
    if( q->state == QueuedJobState::Running )
    {
        m_stopIntent.insert( id, StopIntent::Cancel );
        m_pool.stop( id );
        return;
    }
    q->state = QueuedJobState::Cancelled;
    persist();
    emit jobChanged( id );
}

void BatchManager::retryJob( const QString &id )
{
    QueuedJob *q = m_store.find( id );
    if( !q || !( q->state == QueuedJobState::Failed || q->state == QueuedJobState::Cancelled ) ) return;
    BatchJobStore::resetRun( q );
    q->state = QueuedJobState::Queued;
    persist();
    emit jobChanged( id );
    schedule();
}

void BatchManager::startQueue()
{
    m_queueRunning = true;
    emit queueChanged();
    schedule();
}

void BatchManager::pauseQueue()
{
    m_queueRunning = false;
    for( const QueuedJob &q : m_store.jobs() )
        if( q.state == QueuedJobState::Running ) pauseJob( q.job.id );
    emit queueChanged();
}

void BatchManager::cancelAll()
{
    m_queueRunning = false;
    QStringList ids;
    for( const QueuedJob &q : m_store.jobs() ) ids << q.job.id;
    for( const QString &id : ids ) cancelJob( id );
    emit queueChanged();
}

void BatchManager::clearFinished()
{
    QStringList ids;
    for( const QueuedJob &q : m_store.jobs() )
        if( q.state == QueuedJobState::Done || q.state == QueuedJobState::Cancelled ) ids << q.job.id;
    for( const QString &id : ids ) removeJob( id );
}

void BatchManager::schedule()
{
    if( !m_queueRunning ) return;
    while( m_pool.hasFreeSlot() )
    {
        const QString id = m_store.nextQueued();
        if( id.isEmpty() ) break;
        QueuedJob *q = m_store.find( id );
        if( !launch( q ) ) continue; /* launch marked it Failed; try the next one */
    }
    bool anyActive = false;
    for( const QueuedJob &q : m_store.jobs() )
        if( q.state == QueuedJobState::Queued || q.state == QueuedJobState::Running ) anyActive = true;
    if( !anyActive && m_pool.runningCount() == 0 )
    {
        m_queueRunning = false; /* the queue ran dry */
        emit queueChanged();
    }
}

bool BatchManager::launch( QueuedJob *job )
{
    BatchJobStore::resetRun( job );
    QString error;
    if( !m_store.writeJobFile( *job, &error )
     || !m_pool.start( job->job.id, m_store.jobFilePath( job->job.id ), &error ) )
    {
        job->state = QueuedJobState::Failed;
        job->message = error;
        persist();
        emit jobChanged( job->job.id );
        return false;
    }
    /* fable key3 B3: never record Running for a child the pool no longer holds (it already finished). */
    if( !m_pool.isRunning( job->job.id ) ) return false;
    job->state = QueuedJobState::Running;
    persist();
    emit jobChanged( job->job.id );
    return true;
}

void BatchManager::onJobEvent( const QString &id, const QJsonObject &event )
{
    QueuedJob *q = m_store.find( id );
    if( !q ) return;
    if( BatchJobStore::applyEvent( q, event ) ) emit jobChanged( id );
}

void BatchManager::onJobFinished( const QString &id, int exitCode, bool stopped )
{
    const StopIntent intent = m_stopIntent.take( id );
    QueuedJob *q = m_store.find( id );
    if( q )
    {
        q->exitCode = exitCode;
        q->fps = 0.0;
        q->etaMs = -1;
        if( stopped && intent == StopIntent::Pause ) q->state = QueuedJobState::Paused;
        else if( stopped ) q->state = QueuedJobState::Cancelled;
        else if( exitCode == 0 )
        {
            q->state = QueuedJobState::Done;
            q->framesTotal = qMax( q->framesTotal, q->framesDone );
            q->framesDone = q->framesTotal;
            q->message.clear();
        }
        else
        {
            q->state = QueuedJobState::Failed;
            const QString reason = q->message.isEmpty() ? m_lastLog.value( id ) : q->message;
            q->message = exitCode < 0 ? tr( "crashed: %1" ).arg( reason ) : tr( "exit %1: %2" ).arg( exitCode ).arg( reason );
        }
        persist();
        emit jobChanged( id );
    }
    schedule();
}

void BatchManager::persist()
{
    QString error;
    m_store.save( &error );
}
