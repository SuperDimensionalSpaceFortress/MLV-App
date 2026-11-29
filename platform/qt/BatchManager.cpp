#include "BatchManager.h"

#include "AutomationSettings.h"
#include "BatchRetryPolicy.h"
#include "BatchWatchFolder.h"
#include "../../src/batch/BatchRenderedVideoPlan.h"

#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QSettings>
#include <QStandardPaths>
#include <QSysInfo>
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
    , m_scheduler( QThread::idealThreadCount() )
{
    {
        auto settings = automation_settings::openAppSettings();
        m_scheduler.maxWorkers = qMax( 1, settings->value( QStringLiteral("batchQueue/maxWorkers"), m_scheduler.maxWorkers ).toInt() );
        m_scheduler.targetPercent = qBound( 20, settings->value( QStringLiteral("batchQueue/cpuTargetPercent"), m_scheduler.targetPercent ).toInt(), 100 );
        m_maxRetries = qBound( 0, settings->value( QStringLiteral("batchQueue/maxRetries"), m_maxRetries ).toInt(), 10 );
        /* 0 turns the watchdog off. */
        m_watchdogMs = qMax( 0, settings->value( QStringLiteral("batchQueue/watchdogMinutes"), 10 ).toInt() ) * 60LL * 1000LL;
    }
    m_pool.setMaxConcurrent( m_scheduler.effectiveMax() ); /* the scheduler decides; the pool only caps */
    m_clock.start();
    m_resourceTimer.setInterval( 5000 ); /* the orchestrator's sampling tick */
    connect( &m_resourceTimer, &QTimer::timeout, this, &BatchManager::onResourceTick );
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
    if( QDir( moveJournalDirectory() ).exists() )
        m_routeRepairSummary = BatchFileRouter( moveJournalDirectory() ).repairOnStart().summary;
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
    m_attempts.remove( id ); /* a manual retry gets the automatic retries again */
    BatchJobStore::resetRun( q );
    q->state = QueuedJobState::Queued;
    persist();
    emit jobChanged( id );
    schedule();
}

void BatchManager::setMaxWorkers( int n )
{
    m_scheduler.maxWorkers = qMax( 1, n );
    m_pool.setMaxConcurrent( m_scheduler.effectiveMax() );
    automation_settings::openAppSettings()->setValue( QStringLiteral("batchQueue/maxWorkers"), m_scheduler.maxWorkers );
    schedule();
}

void BatchManager::setCpuTargetPercent( int percent )
{
    m_scheduler.targetPercent = qBound( 20, percent, 100 );
    automation_settings::openAppSettings()->setValue( QStringLiteral("batchQueue/cpuTargetPercent"), m_scheduler.targetPercent );
    schedule();
}

void BatchManager::setMaxRetries( int n )
{
    m_maxRetries = qBound( 0, n, 10 );
    automation_settings::openAppSettings()->setValue( QStringLiteral("batchQueue/maxRetries"), m_maxRetries );
}

void BatchManager::onResourceTick()
{
    checkWatchdogs();
    m_lastCpu = m_sampler.utilization();
    m_lastPerformance = m_sampler.performance();
    m_scheduler.recordSample( m_lastCpu );
    m_scheduler.recordPerformance( m_lastPerformance, m_lastCpu, m_pool.runningCount(), m_clock.elapsed() );
    emit resourcesChanged();
    schedule();
    if( !m_queueRunning && m_pool.runningCount() == 0 ) m_resourceTimer.stop();
}

void BatchManager::startQueue()
{
    m_queueRunning = true;
    m_scheduler.reset();
    if( m_runStartedMs == 0 )
    {
        m_runStartedMs = QDateTime::currentMSecsSinceEpoch();
        m_timeline.clear();
        BatchRunEvent started;
        started.type = QStringLiteral("session_started");
        recordEvent( started );
    }
    if( !m_resourceTimer.isActive() )
    {
        m_sampler.utilization(); /* prime the first delta */
        m_resourceTimer.start();
    }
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
    for( ;; )
    {
        int queued = 0;
        for( const QueuedJob &q : m_store.jobs() )
            if( q.state == QueuedJobState::Queued ) ++queued;
        if( !m_pool.hasFreeSlot() || !m_scheduler.shouldSpawn( m_pool.runningCount(), queued, m_clock.elapsed() ) ) break;
        const QString id = m_store.nextQueued();
        if( id.isEmpty() ) break;
        QueuedJob *q = m_store.find( id );
        /* One GPU export at a time: two would share one card's memory. The next GPU job waits its turn. */
        if( runsOnGpu( *q ) && !m_gpuRunning.isEmpty() ) break;
        if( !launch( q ) ) continue; /* launch marked it Failed; try the next one */
        m_scheduler.recordSpawn( m_clock.elapsed() );
    }
    bool anyActive = false;
    for( const QueuedJob &q : m_store.jobs() )
        if( q.state == QueuedJobState::Queued || q.state == QueuedJobState::Running ) anyActive = true;
    if( !anyActive && m_pool.runningCount() == 0 )
    {
        m_queueRunning = false; /* the queue ran dry */
        writeRunReport();
        emit queueChanged();
    }
}

bool BatchManager::runsOnGpu( const QueuedJob &job )
{
    return job.gpuExport && gpuExportAllowed();
}

bool BatchManager::launch( QueuedJob *job )
{
    BatchJobStore::resetRun( job );
    QString error;
    /* The gate is re-checked at every launch: a driver or app update since the job was queued locks it. */
    QString why;
    const bool gpu = job->gpuExport && gpuExportAllowed( &why );
    if( job->gpuExport && !gpu ) job->message = tr( "GPU export is not verified (%1); running on the CPU" ).arg( why );
    if( gpu ) m_gpuRunning.insert( job->job.id );
    if( !m_store.writeJobFile( *job, &error )
     || !m_pool.start( job->job.id, m_store.jobFilePath( job->job.id ), gpu, &error ) )
    {
        m_gpuRunning.remove( job->job.id );
        job->state = QueuedJobState::Failed;
        job->message = error;
        persist();
        emit jobChanged( job->job.id );
        return false;
    }
    job->state = QueuedJobState::Running;
    const QString id = job->job.id;
    m_lastActivityMs.insert( id, m_clock.elapsed() );
    m_fingerprints[id].clear();
    m_reviewReasons.remove( id );
    BatchRunEvent started;
    started.type = QStringLiteral("job_started");
    started.jobId = id;
    started.attempt = m_attempts.value( id );
    recordEvent( started );
    if( !m_resourceTimer.isActive() ) m_resourceTimer.start(); /* the watchdog rides the sampling tick */
    persist();
    emit jobChanged( id );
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
    m_lastActivityMs.insert( id, m_clock.elapsed() ); /* any output counts as activity, as in the orchestrator */
    BatchFingerprintTracker &tracker = m_fingerprints[id];
    tracker.observe( event );
    BatchRunEvent runEvent;
    if( BatchRunEvent::fromChildEvent( id, QDateTime::currentMSecsSinceEpoch(), event, &runEvent ) ) recordEvent( runEvent );
    if( event.value( QStringLiteral("event") ).toString() == QLatin1String("done") )
    {
        const BatchReviewResult review = BatchReviewRules::evaluate( tracker.fingerprints( tracker.currentClip() ) );
        for( const QString &reason : review.reasons )
        {
            m_reviewReasons[id] << QStringLiteral("%1: %2").arg( tracker.currentClip(), reason );
            BatchRunEvent flagged;
            flagged.type = QStringLiteral("review_flagged");
            flagged.jobId = id;
            flagged.clip = tracker.currentClip();
            flagged.message = reason;
            recordEvent( flagged );
        }
    }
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
    m_gpuRunning.remove( id );
    m_scheduler.notifyWorkerExited();
    const bool watchdog = m_watchdogHit.remove( id );
    m_lastActivityMs.remove( id );
    QueuedJob *q = m_store.find( id );
    if( q )
    {
        q->exitCode = exitCode;
        q->fps = 0.0;
        q->etaMs = -1;
        const QString childError = q->message.isEmpty() ? m_lastLog.value( id ) : q->message;
        const BatchRetryDecision decision = BatchRetryPolicy::decide( exitCode, m_attempts.value( id ),
                                                                      stopped && !watchdog, watchdog,
                                                                      m_maxRetries, childError );
        const QStringList review = m_reviewReasons.value( id );
        switch( decision.outcome )
        {
        case BatchExitOutcome::Stopped:
            q->state = intent == StopIntent::Pause ? QueuedJobState::Paused : QueuedJobState::Cancelled;
            break;
        case BatchExitOutcome::Done:
        case BatchExitOutcome::Partial:
            q->state = QueuedJobState::Done;
            q->framesTotal = qMax( q->framesTotal, q->framesDone );
            q->framesDone = q->framesTotal;
            q->message.clear();
            if( decision.needsReview ) q->message = decision.reason;
            if( !review.isEmpty() )
                q->message = ( q->message.isEmpty() ? QString() : q->message + QStringLiteral("; ") )
                             + tr( "needs review: %1" ).arg( review.join( QStringLiteral("; ") ) );
            m_attempts.remove( id );
            break;
        case BatchExitOutcome::Retry:
        {
            m_attempts.insert( id, decision.attempt );
            const bool resume = !isRenderedFormat( q->job.exportFormat ) && BatchResumeDetector::jobHasPartialExport( q->job );
            BatchJobStore::resetRun( q );
            q->job.resume = resume;
            QString error;
            m_store.writeJobFile( *q, &error );
            q->state = QueuedJobState::Queued;
            q->message = tr( "retry %1 of %2: %3" ).arg( decision.attempt ).arg( decision.maxRetries ).arg( decision.reason );
            BatchRunEvent retry;
            retry.type = QStringLiteral("retry_scheduled");
            retry.jobId = id;
            retry.exitCode = exitCode;
            retry.attempt = decision.attempt;
            retry.message = decision.reason;
            recordEvent( retry );
            break;
        }
        case BatchExitOutcome::Final:
            q->state = QueuedJobState::Failed;
            q->message = exitCode < 0 ? tr( "crashed: %1" ).arg( childError ) : decision.reason;
            m_attempts.remove( id );
            /* Setup failures (bad arguments, missing DLLs) fail every job the same way: start no more. */
            if( decision.pausesQueue ) m_queueRunning = false;
            break;
        }
        if( decision.outcome == BatchExitOutcome::Done || decision.outcome == BatchExitOutcome::Partial )
            routeSources( q, ( decision.needsReview || !review.isEmpty() ) ? BatchRouteOutcome::Review : BatchRouteOutcome::Processed );
        else if( decision.outcome == BatchExitOutcome::Final )
            routeSources( q, BatchRouteOutcome::Failed );
        BatchRunEvent finished;
        finished.type = QStringLiteral("job_finished");
        finished.jobId = id;
        finished.exitCode = exitCode;
        finished.message = q->message;
        recordEvent( finished );
        persist();
        emit jobChanged( id );
        if( decision.pausesQueue ) emit queueChanged();
    }
    schedule();
}

/* Outcome routing (the orchestrator's Processed / Review / Failed folders), off unless
 * batchQueue/routeSources is on. Only clips sitting directly in the watch folder move, into its Processed,
 * Review or Failed subfolder, through the journaled router: a move never overwrites, and one interrupted by a
 * crash is finished or rolled back at the next start (loadQueue). */
void BatchManager::routeSources( QueuedJob *q, BatchRouteOutcome outcome )
{
    auto settings = automation_settings::openAppSettings();
    if( !settings->value( QStringLiteral("batchQueue/routeSources"), false ).toBool() ) return;
    const QString watch = settings->value( QStringLiteral("batchQueue/watchFolder") ).toString();
    if( watch.isEmpty() ) return;
    const QDir root( watch );
    BatchRouteRoots roots;
    roots.processed = root.filePath( QStringLiteral("Processed") );
    roots.review = root.filePath( QStringLiteral("Review") );
    roots.failed = root.filePath( QStringLiteral("Failed") );
    BatchFileRouter router( moveJournalDirectory() );
    QStringList notes;
    for( const BatchJobClip &clip : q->job.clips )
    {
        if( QFileInfo( clip.path ).absoluteDir() != QDir( root.absolutePath() ) ) continue;
        BatchClipFileSet set = BatchWatchRules::buildClipFileSet( clip.path );
        const BatchRouteResult result = router.route( set, outcome, roots, q->job.id );
        if( !result.ok() ) notes << result.summary;
    }
    if( !notes.isEmpty() )
        q->message = ( q->message.isEmpty() ? QString() : q->message + QStringLiteral("; ") )
                     + tr( "source not moved: %1" ).arg( notes.join( QStringLiteral("; ") ) );
}

QString BatchManager::moveJournalDirectory() const
{
    return QDir( m_store.directory() ).filePath( QStringLiteral("move-journals") );
}

void BatchManager::recordEvent( const BatchRunEvent &event )
{
    BatchRunEvent e = event;
    if( e.atMs == 0 ) e.atMs = QDateTime::currentMSecsSinceEpoch();
    m_timeline.append( e );
}

void BatchManager::checkWatchdogs()
{
    if( m_watchdogMs <= 0 ) return; /* watchdog turned off in settings */
    const qint64 now = m_clock.elapsed();
    for( const QueuedJob &q : m_store.jobs() )
    {
        const QString &id = q.job.id;
        if( q.state != QueuedJobState::Running || m_watchdogHit.contains( id ) || !m_lastActivityMs.contains( id ) ) continue;
        if( !BatchWatchdog::shouldFire( m_lastActivityMs.value( id ), now, m_watchdogMs ) ) continue;
        m_watchdogHit.insert( id );
        BatchRunEvent fired;
        fired.type = QStringLiteral("watchdog_fired");
        fired.jobId = id;
        fired.message = BatchWatchdog::reason( m_lastActivityMs.value( id ), now );
        recordEvent( fired );
        m_pool.stop( id ); /* onJobFinished retries it */
    }
}

void BatchManager::writeRunReport()
{
    if( m_runStartedMs == 0 ) return;
    const qint64 completed = QDateTime::currentMSecsSinceEpoch();
    BatchRunEvent done;
    done.type = QStringLiteral("session_completed");
    done.atMs = completed;
    recordEvent( done );
    const BatchRunReport report = batch_run_report::build( m_store.jobs(), m_timeline, m_runStartedMs, completed,
                                                           QSysInfo::machineHostName() );
    BatchRunReportPaths paths;
    QString error;
    if( batch_run_report::write( report, QDir( m_store.directory() ).filePath( QStringLiteral("reports") ), &paths, &error ) )
    {
        m_lastReportPath = paths.markdown;
        emit runReportWritten( paths.markdown );
    }
    m_runStartedMs = 0;
    m_timeline.clear();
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
