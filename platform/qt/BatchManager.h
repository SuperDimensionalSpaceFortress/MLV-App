#ifndef BATCHMANAGER_H
#define BATCHMANAGER_H

/* IN-APP-BATCH-QUEUE-1: the GUI's batch conductor (Phase 1).
 *
 * Owns the persistent queue (BatchJobStore) and the children (BatchWorkerPool), lives on the UI thread and
 * never blocks: every state change comes from a user command or a QProcess signal. The window stays fully
 * usable while the queue runs, and the existing modal export path is untouched (it does not go through
 * here).
 *
 *   job:   pause (stop the child, keep the frames on disk), resume (restart it with --resume), cancel, retry
 *   queue: start (dispatch Queued jobs into free slots), pause (dispatch nothing new; running jobs pause),
 *          cancel all
 *
 * Rendered-video jobs are refused until the receipt parity check (`MLVApp --receipt-parity`) has passed on
 * a real venue and someone turns them on (setting "batchQueue/renderedJobsAllowed"); CDNG jobs run now.
 *
 * GPU CDNG export (IN-APP-BATCH-GPU-EXPORT-GATE-1) is locked until this machine has proved it: Verify GPU
 * export runs a queued CDNG job once on the CPU and once on the GPU and compares every output file byte for
 * byte (GpuExportProof). Only a passing proof for this exact build, CUDA backend, GPU and driver unlocks
 * it; a job that asked for the GPU while no valid proof exists runs on the CPU and says so. */

#include "BatchCpuSampler.h"
#include "BatchCpuScheduler.h"
#include "BatchFileRouter.h"
#include "BatchJobStore.h"
#include "BatchReviewRules.h"
#include "BatchRunReport.h"
#include "BatchWorkerPool.h"
#include "GpuExportProof.h"

#include <QElapsedTimer>
#include <QJsonObject>
#include <QObject>
#include <QSet>
#include <QString>
#include <QTimer>

class BatchManager : public QObject
{
    Q_OBJECT
public:
    explicit BatchManager( const QString &storeDirectory, QObject *parent = nullptr );

    /* The default store directory: <app data>/batch-queue. */
    static QString defaultStoreDirectory();

    static bool renderedJobsAllowed();
    static void setRenderedJobsAllowed( bool allowed );

    BatchJobStore &store() { return m_store; }
    const BatchJobStore &store() const { return m_store; }
    BatchWorkerPool &pool() { return m_pool; }

    /* Read the persisted queue (call once at start-up). Interrupted jobs come back Paused. */
    bool loadQueue( QString *error );

    QString newJobId() { return m_store.newJobId(); }
    /* Validate, write the job file and queue the job. */
    bool addJob( const BatchJob &job, qint64 estimatedFrames, QString *error, bool gpuExport = false );
    void removeJob( const QString &id );
    void moveJob( const QString &id, int delta );

    void pauseJob( const QString &id );
    void resumeJob( const QString &id );
    void cancelJob( const QString &id );
    void retryJob( const QString &id );

    void startQueue();
    void pauseQueue();
    void cancelAll();
    void clearFinished();

    bool queueRunning() const { return m_queueRunning; }

    /* Parallel jobs (IN-APP-BATCH-ORCHESTRATOR-PARITY-1): how many run at once follows CPU load and heat
     * (BatchCpuScheduler). Settings batchQueue/maxWorkers and batchQueue/cpuTargetPercent. */
    const BatchCpuScheduler &scheduler() const { return m_scheduler; }
    void setMaxWorkers( int n );
    void setCpuTargetPercent( int percent );
    double lastCpuPercent() const { return m_lastCpu; }
    double lastPerformancePercent() const { return m_lastPerformance; }
    QString lastLogLine( const QString &id ) const { return m_lastLog.value( id ); }

    /* Orchestrator parity: a failed job is retried (batchQueue/maxRetries, default 1) on retryable exit codes
     * and resumes from the frames on disk; a child silent for batchQueue/watchdogMinutes (default 10) is
     * stopped and retried; raw black/white levels outside the expected range flag a clip for review; when the
     * queue runs dry a run report (JSON, CSV, Markdown, events) goes into the queue store reports folder. */
    int maxRetries() const { return m_maxRetries; }
    void setMaxRetries( int n );
    QString lastReportPath() const { return m_lastReportPath; }
    /* What the start-up repair of interrupted source moves did; empty when nothing was unfinished. */
    QString routeRepairSummary() const { return m_routeRepairSummary; }

    /* GPU export gate. */
    QString gpuProofPath() const;
    /* This machine's build/backend/GPU/driver, computed once per app run. */
    const GpuExportIdentity &gpuIdentity();
    /* True only while the latest proof passed for exactly gpuIdentity(); *why says what is missing. */
    bool gpuExportAllowed( QString *why = nullptr );
    /* The latest proof (passed or not), if one was recorded. */
    bool latestGpuProof( GpuExportProof *out );
    /* Export the job once on the CPU and once on the GPU into a scratch folder, compare, record the proof.
     * Needs the queue idle. */
    bool verifyGpuExport( const QString &jobId, QString *error );
    void cancelGpuVerification();
    bool gpuVerificationRunning() const { return m_proofRun.active; }

    static constexpr const char *kProofCpuId = "gpu-proof-cpu";
    static constexpr const char *kProofGpuId = "gpu-proof-gpu";

signals:
    void queueChanged();                 /* rows added, removed, moved, or queue state changed */
    void jobChanged( const QString &id ); /* one job's state or progress changed */
    void jobLog( const QString &id, const QString &line );
    void gpuProofChanged();              /* a verification started, finished or was cancelled */
    void gpuProofStatus( const QString &text );
    void resourcesChanged();             /* a CPU sample: utilization, performance, heat cap */
    void runReportWritten( const QString &markdownPath );

private slots:
    void onJobEvent( const QString &id, const QJsonObject &event );
    void onJobFinished( const QString &id, int exitCode, bool stopped );

private:
    enum class StopIntent { None, Pause, Cancel };

    struct ProofRun
    {
        bool active = false;
        bool comparing = false;
        QString root;
        QueuedJob cpuJob;
        QueuedJob gpuJob;
        GpuExportProof proof;
    };

    void schedule();
    void onResourceTick();
    bool runsOnGpu( const QueuedJob &job );
    bool launch( QueuedJob *job );
    void persist();
    void recordEvent( const BatchRunEvent &event );
    void routeSources( QueuedJob *q, BatchRouteOutcome outcome );
    QString moveJournalDirectory() const;
    void checkWatchdogs();
    void writeRunReport();
    void onProofStageFinished( const QString &id, int exitCode, bool stopped );
    void compareProof();
    void finishProof( bool record );

    BatchJobStore m_store;
    BatchWorkerPool m_pool;
    bool m_queueRunning = false;
    QHash<QString, StopIntent> m_stopIntent;
    QHash<QString, QString> m_lastLog;
    GpuExportIdentity m_identity;
    bool m_identityKnown = false;
    ProofRun m_proofRun;
    BatchCpuScheduler m_scheduler;
    BatchCpuSampler m_sampler;
    QTimer m_resourceTimer;
    QElapsedTimer m_clock;
    double m_lastCpu = -1.0;
    double m_lastPerformance = -1.0;
    QSet<QString> m_gpuRunning;
    int m_maxRetries = 1;
    qint64 m_watchdogMs = 10LL * 60LL * 1000LL;
    QHash<QString, int> m_attempts;
    QHash<QString, qint64> m_lastActivityMs;
    QSet<QString> m_watchdogHit;
    QHash<QString, BatchFingerprintTracker> m_fingerprints;
    QHash<QString, QStringList> m_reviewReasons;
    QList<BatchRunEvent> m_timeline;
    qint64 m_runStartedMs = 0;
    QString m_lastReportPath;
    QString m_routeRepairSummary;
};

#endif // BATCHMANAGER_H
