#include "BatchManager.h"

#include "AutomationSettings.h"
#include "../../src/batch/BatchRenderedVideoPlan.h"

#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QSettings>
#include <QStandardPaths>
#include <QThread>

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

bool BatchManager::addJob( const BatchJob &job, qint64 estimatedFrames, QString *error, bool gpuExport )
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
    q->gpuExport = gpuExport && !isRenderedFormat( job.exportFormat );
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
    if( !m_queueRunning || m_proofRun.active ) return;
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
    /* The gate is re-checked at every launch: a driver or app update since the job was queued locks it. */
    QString why;
    const bool gpu = job->gpuExport && gpuExportAllowed( &why );
    if( job->gpuExport && !gpu ) job->message = tr( "GPU export is not verified (%1); running on the CPU" ).arg( why );
    if( !m_store.writeJobFile( *job, &error )
     || !m_pool.start( job->job.id, m_store.jobFilePath( job->job.id ), gpu, &error ) )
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
    if( m_proofRun.active && ( id == QLatin1String( kProofCpuId ) || id == QLatin1String( kProofGpuId ) ) )
    {
        QueuedJob *run = id == QLatin1String( kProofCpuId ) ? &m_proofRun.cpuJob : &m_proofRun.gpuJob;
        if( id == QLatin1String( kProofGpuId ) ) m_proofRun.proof.addGpuEvent( event );
        if( BatchJobStore::applyEvent( run, event ) )
            emit gpuProofStatus( tr( "Verifying GPU export: %1 run, %2/%3 frames" )
                                 .arg( id == QLatin1String( kProofCpuId ) ? tr( "CPU" ) : tr( "GPU" ) )
                                 .arg( run->framesDone ).arg( qMax( run->framesTotal, run->framesDone ) ) );
        return;
    }
    QueuedJob *q = m_store.find( id );
    if( !q ) return;
    if( BatchJobStore::applyEvent( q, event ) ) emit jobChanged( id );
}

void BatchManager::onJobFinished( const QString &id, int exitCode, bool stopped )
{
    if( m_proofRun.active && ( id == QLatin1String( kProofCpuId ) || id == QLatin1String( kProofGpuId ) ) )
    {
        onProofStageFinished( id, exitCode, stopped );
        return;
    }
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

/* ---- GPU export gate (IN-APP-BATCH-GPU-EXPORT-GATE-1) ---- */

QString BatchManager::gpuProofPath() const
{
    return QDir( m_store.directory() ).filePath( QStringLiteral("gpu-export-proof.json") );
}

const GpuExportIdentity &BatchManager::gpuIdentity()
{
    if( !m_identityKnown )
    {
        m_identity = gpu_export_proof::currentIdentity( m_pool.program() );
        m_identityKnown = true;
    }
    return m_identity;
}

bool BatchManager::latestGpuProof( GpuExportProof *out )
{
    QString error;
    return GpuExportProof::load( gpuProofPath(), out, &error );
}

bool BatchManager::gpuExportAllowed( QString *why )
{
    GpuExportProof proof;
    if( !latestGpuProof( &proof ) )
    {
        if( why ) *why = tr( "GPU export has not been verified on this machine" );
        return false;
    }
    return proof.validFor( gpuIdentity(), why );
}

bool BatchManager::verifyGpuExport( const QString &jobId, QString *error )
{
    if( m_proofRun.active )
    {
        if( error ) *error = tr( "A GPU verification is already running." );
        return false;
    }
    if( m_queueRunning || m_pool.runningCount() > 0 )
    {
        if( error ) *error = tr( "Pause the queue and wait for running jobs to stop before verifying." );
        return false;
    }
    const QueuedJob *q = m_store.find( jobId );
    if( !q || isRenderedFormat( q->job.exportFormat ) )
    {
        if( error ) *error = tr( "Select a CinemaDNG job with a Dual ISO clip to verify with." );
        return false;
    }
    m_identityKnown = false; /* re-read the GPU and driver for every verification */
    const GpuExportIdentity &id = gpuIdentity();
    if( !id.complete() )
    {
        if( error )
            *error = id.reconDllSha256.isEmpty()
                ? tr( "No CUDA backend at %1." ).arg( id.reconDllPath )
                : tr( "No NVIDIA GPU found (nvidia-smi did not answer)." );
        return false;
    }

    /* Two full exports need the space a real export needs, so they go on the job's own destination drive. */
    const QString base = QDir( q->job.outputPath ).filePath( QStringLiteral(".mlvapp-gpu-proof") );
    QDir( base ).removeRecursively(); /* frames of an earlier, interrupted verification */
    m_proofRun = ProofRun();
    m_proofRun.root = QDir( base ).filePath( QDateTime::currentDateTimeUtc().toString( QStringLiteral("yyyyMMddTHHmmssZ") ) );
    m_proofRun.proof.identity = id;
    m_proofRun.proof.createdUtc = QDateTime::currentDateTimeUtc().toString( Qt::ISODate );
    QStringList names;
    for( const BatchJobClip &clip : q->job.clips ) names << QFileInfo( clip.path ).completeBaseName();
    m_proofRun.proof.jobName = names.join( QStringLiteral(", ") );

    for( int side = 0; side < 2; ++side )
    {
        QueuedJob &run = side == 0 ? m_proofRun.cpuJob : m_proofRun.gpuJob;
        run = QueuedJob();
        run.job = q->job;
        run.job.id = QLatin1String( side == 0 ? kProofCpuId : kProofGpuId );
        run.job.outputPath = QDir( m_proofRun.root ).filePath( side == 0 ? QStringLiteral("cpu") : QStringLiteral("gpu") );
        run.job.resume = false;
        run.job.skipErrors = false; /* a skipped frame would hide a failure */
        run.framesTotal = q->estimateTotal > 0 ? q->estimateTotal : q->framesTotal;
        QDir().mkpath( run.job.outputPath );
        if( !m_store.writeJobFile( run, error ) )
        {
            m_proofRun = ProofRun();
            return false;
        }
    }
    m_proofRun.active = true;
    QString startError;
    if( !m_pool.start( QLatin1String( kProofCpuId ), m_store.jobFilePath( QLatin1String( kProofCpuId ) ), false, &startError ) )
    {
        if( error ) *error = startError;
        finishProof( false );
        return false;
    }
    emit gpuProofChanged();
    emit gpuProofStatus( tr( "Verifying GPU export: CPU run" ) );
    return true;
}

void BatchManager::cancelGpuVerification()
{
    if( !m_proofRun.active || m_proofRun.comparing ) return;
    m_pool.stop( QLatin1String( kProofCpuId ) );
    m_pool.stop( QLatin1String( kProofGpuId ) );
}

void BatchManager::onProofStageFinished( const QString &id, int exitCode, bool stopped )
{
    if( stopped )
    {
        /* A cancelled verification proves nothing and must not replace the previous proof. */
        emit gpuProofStatus( tr( "GPU verification cancelled" ) );
        finishProof( false );
        return;
    }
    if( id == QLatin1String( kProofCpuId ) )
    {
        m_proofRun.proof.cpuExitCode = exitCode;
        if( exitCode != 0 )
        {
            finishProof( true );
            return;
        }
        QString error;
        if( !m_pool.start( QLatin1String( kProofGpuId ), m_store.jobFilePath( QLatin1String( kProofGpuId ) ), true, &error ) )
        {
            m_proofRun.proof.gpuExitCode = -1;
            finishProof( true );
            return;
        }
        emit gpuProofStatus( tr( "Verifying GPU export: GPU run" ) );
        return;
    }
    m_proofRun.proof.gpuExitCode = exitCode;
    if( exitCode != 0 )
    {
        finishProof( true );
        return;
    }
    compareProof();
}

void BatchManager::compareProof()
{
    /* Reading two full frame sequences can take minutes: it runs off the UI thread, on a copy. */
    m_proofRun.comparing = true;
    emit gpuProofStatus( tr( "Verifying GPU export: comparing every file byte for byte" ) );
    GpuExportProof *work = new GpuExportProof( m_proofRun.proof );
    const QString cpuRoot = m_proofRun.cpuJob.job.outputPath;
    const QString gpuRoot = m_proofRun.gpuJob.job.outputPath;
    QThread *thread = QThread::create( [work, cpuRoot, gpuRoot]() {
        QString error;
        if( !work->compareTrees( cpuRoot, gpuRoot, &error ) ) work->mismatchedCount = qMax<qint64>( work->mismatchedCount, 1 );
    } );
    connect( thread, &QThread::finished, this, [this, work, thread]() {
        m_proofRun.proof = *work;
        delete work;
        thread->deleteLater();
        m_proofRun.comparing = false;
        finishProof( true );
    } );
    thread->start();
}

void BatchManager::finishProof( bool record )
{
    if( record )
    {
        QString error;
        m_proofRun.proof.save( gpuProofPath(), &error );
        QString why;
        const bool ok = m_proofRun.proof.passed( &why );
        emit gpuProofStatus( ok ? tr( "GPU export verified: %1 files identical to the CPU export, %2 frames from the GPU" )
                                      .arg( m_proofRun.proof.filesCompared ).arg( m_proofRun.proof.gpuFramesTotal() )
                                : tr( "GPU export NOT verified: %1" ).arg( why ) );
    }
    QFile::remove( m_store.jobFilePath( QLatin1String( kProofCpuId ) ) );
    QFile::remove( m_store.jobFilePath( QLatin1String( kProofGpuId ) ) );
    if( !m_proofRun.root.isEmpty() ) QDir( m_proofRun.root ).removeRecursively();
    m_proofRun = ProofRun();
    emit gpuProofChanged();
    schedule();
}
