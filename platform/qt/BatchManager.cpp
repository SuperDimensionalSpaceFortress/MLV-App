#include "BatchManager.h"

#include "AutomationSettings.h"
#include "../../src/batch/BatchJob.h"
#include "../../src/batch/BatchRenderedVideoPlan.h"

#include <QDir>
#include <QFile>
#include <QSet>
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
    /* sol A5: queue.json is rewritten whole on every change, so two windows that both loaded it would each save
     * their own stale list and drop the other's jobs. The first window to open the queue owns it; QLockFile
     * clears a lock whose process has died, so a crash does not lock the queue for good. */
    QDir().mkpath( m_store.directory() );
    m_lock = std::make_unique<QLockFile>( QDir( m_store.directory() ).filePath( QStringLiteral("queue.lock") ) );
    m_lock->setStaleLockTime( 0 );
    m_readOnly = !m_lock->tryLock( 0 );
    QString loadError;
    const bool ok = m_store.load( &loadError );
    emit queueChanged();
    if( m_readOnly )
    {
        if( error ) *error = tr( "The batch queue is open in another MLV App window. This window shows it read-only; "
                                 "add, start and change jobs in the other window." );
        return false;
    }
    if( !ok && error ) *error = loadError;
    return ok;
}

bool BatchManager::refuseIfReadOnly( QString *error ) const
{
    if( !m_readOnly ) return false;
    if( error ) *error = tr( "The batch queue is open in another MLV App window; change it there." );
    return true;
}

QString BatchManager::outputCollision( const BatchJob &job, QString *otherJobName ) const
{
    auto destination = []( const QString &path ) {
        return QDir::cleanPath( QDir::fromNativeSeparators( path ) ).toCaseFolded(); };
    const QString dir = destination( job.outputPath );
    QSet<QString> names;
    for( int i = 0; i < job.clips.size(); ++i )
        names.insert( batch_job::outputNameFor( job, i, nullptr ).toCaseFolded() );
    for( const QueuedJob &q : m_store.jobs() )
    {
        if( q.job.id == job.id || destination( q.job.outputPath ) != dir ) continue;
        for( int i = 0; i < q.job.clips.size(); ++i )
        {
            const QString name = batch_job::outputNameFor( q.job, i, nullptr );
            if( !name.isEmpty() && names.contains( name.toCaseFolded() ) )
            {
                if( otherJobName ) *otherJobName = q.job.name.isEmpty() ? q.job.id : q.job.name;
                return name;
            }
        }
    }
    return QString();
}

bool BatchManager::addJob( const BatchJob &job, qint64 estimatedFrames, QString *error )
{
    if( refuseIfReadOnly( error ) ) return false;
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
    /* The child reads the job back through batch_job::fromJson, so refuse here what it would refuse there
     * (two clips with one output name, a bad field) instead of queueing a job that can only fail. */
    {
        BatchJob checked;
        if( !batch_job::fromJson( batch_job::toJson( job ), &checked, error ) ) return false;
    }
    QString otherJob;
    const QString clash = outputCollision( job, &otherJob );
    if( !clash.isEmpty() )
    {
        if( error ) *error = tr( "'%1' is already the output of queued job '%2' in %3; pick another name rule "
                                 "(for example with {index}) or destination." ).arg( clash, otherJob, job.outputPath );
        return false;
    }
    if( !m_store.add( job, estimatedFrames, error ) ) return false;
    QueuedJob *q = m_store.find( job.id );
    if( !m_store.writeJobFile( *q, error ) )
    {
        m_store.remove( job.id );
        return false;
    }
    /* sol A4: an accepted job must survive a restart. If queue.json cannot be written, take the job back out
     * and say so instead of reporting success for a job that disappears on reopen. */
    if( !persist( error ) )
    {
        m_store.remove( job.id );
        QFile::remove( m_store.jobFilePath( job.id ) );
        persist();
        return false;
    }
    emit queueChanged();
    schedule();
    return true;
}

void BatchManager::removeJob( const QString &id )
{
    if( m_readOnly ) return;
    if( m_pool.isRunning( id ) ) return; /* stop it first */
    if( !m_store.remove( id ) ) return;
    QFile::remove( m_store.jobFilePath( id ) );
    QDir( QDir( m_store.directory() ).filePath( QStringLiteral("jobs/%1").arg( id ) ) ).removeRecursively();
    persist();
    emit queueChanged();
}

void BatchManager::moveJob( const QString &id, int delta )
{
    if( m_readOnly ) return;
    if( !m_store.move( id, delta ) ) return;
    persist();
    emit queueChanged();
}

void BatchManager::pauseJob( const QString &id )
{
    if( m_readOnly ) return;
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
    if( m_readOnly ) return;
    QueuedJob *q = m_store.find( id );
    if( !q || q->state != QueuedJobState::Paused ) return;
    /* A CDNG job picks up from the frames already written. sol A9: frame progress is not persisted, so a job
     * that was running when the window closed comes back Paused with framesDone 0; resume regardless, since
     * --resume with nothing on disk simply exports from the start, and it re-exports the frames a stop may
     * have left half-written (BatchRunner's resume tail). */
    if( !isRenderedFormat( q->job.exportFormat ) && !q->job.resume )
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
    if( m_readOnly ) return;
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
    if( m_readOnly ) return;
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
    if( m_readOnly ) return;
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
    /* sol A10: addJob is not the only way in; a queue.json written by hand or by an older build can hold a
     * rendered job. Refuse it at launch too, while rendered jobs are off. */
    if( isRenderedFormat( job->job.exportFormat ) && !renderedJobsAllowed() )
    {
        job->state = QueuedJobState::Failed;
        job->message = tr( "Rendered-video jobs are not enabled in the batch queue yet (receipt parity check)." );
        persist();
        emit jobChanged( job->job.id );
        return false;
    }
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

bool BatchManager::persist( QString *error )
{
    if( m_readOnly ) return false; /* never overwrite the owning window's queue.json */
    QString saveError;
    if( m_store.save( &saveError ) ) return true;
    const QString message = tr( "The batch queue could not be saved (%1); changes will not survive a restart." ).arg( saveError );
    if( error ) *error = message;
    emit persistFailed( message );
    return false;
}
