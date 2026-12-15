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
 * GPU CDNG export (IN-APP-BATCH-GPU-EXPORT-GATE-1, owner ruling 2026-11-29): allowed when the developers' one
 * dev proof is recorded in the repo (gpu_export_dev_proof) AND this machine's CUDA backend is usable
 * (GpuExportIdentity::backendUsable). There is no per-machine proof; nothing re-locks it. A job that asked
 * for the GPU while it is unavailable runs on the CPU and says why. At most one GPU export job runs at a time.
 *
 * "Compare GPU and CPU export" (verifyGpuExport) is an opt-in tool: it runs a queued CDNG job once on the
 * CPU and once on the GPU, compares every output file byte for byte (GpuExportProof) and writes a report to
 * <store>/gpu-compare-reports/. A delta is a defect report for the user to raise; it never locks. */

#include "BatchJobStore.h"
#include "BatchWorkerPool.h"
#include "GpuExportProof.h"

#include <QJsonObject>
#include <QLockFile>
#include <QObject>
#include <QString>

#include <atomic>
#include <functional>
#include <memory>

class QThread;

class BatchManager : public QObject
{
    Q_OBJECT
public:
    explicit BatchManager( const QString &storeDirectory, QObject *parent = nullptr );
    ~BatchManager() override;

    /* The default store directory: <app data>/batch-queue. */
    static QString defaultStoreDirectory();

    static bool renderedJobsAllowed();
    static void setRenderedJobsAllowed( bool allowed );

    /* Deletes a job folder and its contents, never through a link (r12, adversary 43d3a7f3 A2: public so a test can
     * hand it a folder that became a link after the caller's own check). Only Windows pins each folder during the walk;
     * Linux and macOS check it once (r14: card=BATCH-POSIX-FOLDER-WALK-BY-FD-1). r13 (CoS G4 on PR 970): false when a folder
     * in it was refused (a link, not a folder, or open for writing in another program); a warning is logged and
     * *refused names the first such folder. A missing folder is nothing to delete and returns true. */
    static bool removeFolderKeepingLinks( const QString &folder, QString *refused = nullptr );

    BatchJobStore &store() { return m_store; }
    const BatchJobStore &store() const { return m_store; }
    BatchWorkerPool &pool() { return m_pool; }

    /* Read the persisted queue (call once at start-up). Interrupted jobs come back Paused.
     * sol A5: one window owns the queue at a time (a lock file in the store directory). A second window loads
     * the queue read-only, returns false with *error saying so, and refuses every change, so two windows
     * never overwrite each other's queue.json. */
    bool loadQueue( QString *error );
    bool readOnly() const { return m_readOnly; }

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
    QString lastLogLine( const QString &id ) const { return m_lastLog.value( id ); }

    /* Pure classifiers for local vs network filesystems (public for deterministic unit tests). */
    static bool isLocalWindowsDriveType( unsigned int driveType );
    static bool isLocalPosixFilesystemType( const QByteArray &fsType );
    /* True when path is on a local non-network filesystem (rejects UNC // and \\ paths on all platforms,
     * Windows DRIVE_REMOTE / DRIVE_UNKNOWN / DRIVE_NO_ROOT_DIR, and POSIX network filesystems via QStorageInfo). */
    static bool isLocalNonNetworkPath( const QString &path );

    /* Cached GPU gate snapshot read by GUI callers (BatchPanel) without touching disk, hashing binaries,
     * or invoking nvidia-smi on the UI thread. */
    struct GpuGateSnapshot
    {
        bool ready = false;
        bool allowed = false;
        QString reason;
        QString pinnedDllPath;
        QString pinnedDllSha256;
        QString pinnedGpuUuid;
    };

    /* GPU export gate (IN-APP-BATCH-GPU-EXPORT-GATE-1). */
    /* Where builds before the owner ruling kept a per-machine proof. Never read, written or deleted now; tests use
     * it to show a leftover file is ignored. */
    QString gpuProofPath() const;
    /* This machine's build/backend/GPU/driver; re-hashes binaries and re-probes GPU/driver as needed. */
    const GpuExportIdentity &gpuIdentity( bool forceHardwareProbe = false );
    /* Test hooks: inject either a full fixed identity or just the nvidia-smi (gpuName, driverVersion)
     * pair while still hashing the real executable and CUDA backend DLL on disk. */
    void setGpuIdentityForTest( const GpuExportIdentity &identity );
    void setGpuHardwareProbeForTest( const QString &gpuName, const QString &driverVersion,
                                     const QString &gpuUuid = QStringLiteral("GPU-00000000-0000-0000-0000-000000000001") );
    /* Stands in for gpu_export_dev_proof::recorded() (the default). */
    void setDevProofRecordedForTest( bool recorded );
    void setGpuProofScratchParentForTest( const QString &dir ) { m_scratchParentForTest = dir; }
    void setGpuProofSetupDoneHookForTest( std::function<void()> hook ) { m_setupDoneHookForTest = std::move( hook ); }
    /* Non-blocking cached gate snapshot for GUI widgets; refresh asynchronously via refreshGpuGateAsync(). */
    GpuGateSnapshot cachedGpuGateSnapshot() const;
    void refreshGpuGateAsync( bool forLaunch = false );
    /* True when the dev proof is recorded and gpuIdentity()'s CUDA backend is usable; *why says what is missing.
     * Never reads a proof file, and no compare result changes it. */
    bool gpuExportAllowed( QString *why = nullptr, bool forceHardwareProbe = false );
    /* The status of the latest compare when it found a delta or was inconclusive; empty after an identical one. */
    QString lastGpuVerificationError() const { return m_lastVerifyError; }
    /* The .json report of the latest completed compare (a .txt defect report sits beside it), or empty. */
    QString lastGpuCompareReportPath() const { return m_lastCompareReportPath; }
    /* adversary 6e788946 A1: the final status of the latest compare (identical, DELTA, inconclusive or cancelled, with
     * any report-save warning), kept so the panel can show it after the compare ends; empty before the first. */
    QString lastGpuCompareStatus() const { return m_lastCompareStatus; }

    /* Writes <storeDir>/gpu-compare-reports/<stem>.json and .txt (stem: the UTC time; -1..-99 when taken; a stem is a
     * file name, never a path). Both are written to temporary files first, then published under their final names
     * without replacing anything (an existing report is never overwritten, adversary 6e788946 A4): the .txt first,
     * then the .json, which marks a complete pair (adversary 14b07074 A2). If the .json cannot be published the .txt is
     * removed again; every removal is checked, and *error names each file that could not be removed ("kept: ...") or
     * says "nothing was kept". Returns the .json path, or empty with *error. failTextForTest makes the .txt write fail;
     * afterTextPublishedForTest( txtPath, jsonPath ) runs between the two publishes. Public for the console tests; runs
     * on the compare worker thread. */
    static QString saveCompareReport( const QString &storeDir, const GpuExportProof &proof, QString *error,
                                      const QString &stem = QString(), bool failTextForTest = false,
                                      const std::function<void( const QString &, const QString & )> &afterTextPublishedForTest = {} );
    /* adversary 14b07074 A3: the status of a compare with a delta: "DELTA: N file(s) differ (...); report saved to ..."
     * or, for a delta kept through a late cancel, "PARTIAL DELTA: at least N file(s) differ (...); <reason>; ...". */
    static QString compareDeltaStatus( const GpuExportProof &proof, const QString &reportPath, const QString &reportError );
    /* How a finished compare worker's result is settled (adversary 6e788946 A7): decided = a late cancel may not
     * discard it; compared = a report is written. A counted delta survives a cancel. Public for the console tests. */
    struct CompareSettlement
    {
        bool decided = false;
        bool compared = false;
    };
    static CompareSettlement settleComparison( GpuExportProof *work, bool compareOk, bool compareCancelled );
    /* Compare GPU and CPU export: export the job once on the CPU and once on the GPU into a local scratch folder,
     * compare every file, and write a report to <store>/gpu-compare-reports/. Needs the queue idle. */
    bool verifyGpuExport( const QString &jobId, QString *error );
    void cancelGpuVerification();
    bool gpuVerificationRunning() const { return m_proofRun.active; }
    bool gpuVerificationCancelling() const
    {
        return m_proofRun.active && m_verifyCancelled && m_verifyCancelled->load( std::memory_order_acquire );
    }

    static constexpr const char *kProofCpuId = "gpu-proof-cpu";
    static constexpr const char *kProofGpuId = "gpu-proof-gpu";

signals:
    void queueChanged();                 /* rows added, removed, moved, or queue state changed */
    void jobChanged( const QString &id ); /* one job's state or progress changed */
    void jobLog( const QString &id, const QString &line );
    void gpuProofChanged();              /* a compare started, finished or was cancelled, or the gate changed */
    void gpuProofStatus( const QString &text );
    /* A compare found differing, missing or extra files: the plain-text defect report and its saved .json path
     * (empty when the report could not be saved). */
    void gpuCompareDelta( const QString &defectReport, const QString &reportPath );
    /* sol A4: queue.json could not be written; the change is live in this window but would not survive a
     * restart. */
    void persistFailed( const QString &error );
    /* r13 (CoS G4 on PR 970): a job's document or folder was left on disk because a delete was refused (a link,
     * not a folder, or held open for writing by another program); message names the path. Also logged. r14
     * (adversary 734e7bc0 A4): also when Remove is refused because the job's files sit behind a link (the job then
     * stays listed). */
    void jobFilesKept( const QString &id, const QString &message );

private slots:
    void onJobEvent( const QString &id, const QJsonObject &event );
    void onJobFinished( const QString &id, int exitCode, bool stopped );

private:
    enum class StopIntent { None, Pause, Cancel };

    struct ProofProbeConfig
    {
        QString programPath;
        bool identityOverridden = false;
        GpuExportIdentity fixedIdentity;
        bool hardwareOverridden = false;
        QString testGpuName;
        QString testDriverVersion;
        QString testGpuUuid;
    };

    struct ProofRunPin;

    struct ProofRun
    {
        ProofRun();
        ~ProofRun();
        ProofRun( ProofRun && ) noexcept;
        ProofRun &operator=( ProofRun && ) noexcept;
        ProofRun( const ProofRun & ) = delete;
        ProofRun &operator=( const ProofRun & ) = delete;

        bool active = false;
        bool settingUp = false;
        bool probingGpu = false;
        bool comparing = false;
        bool cleaning = false;
        bool cleaned = false;
        bool createdScratchParent = false;
        bool confirmedReceiptFailure = false;
        QString base;
        QString root;
        QString cpuJobFile;
        QString gpuJobFile;
        QString cleanupRefused;
        std::unique_ptr<ProofRunPin> runDirPin;
        QueuedJob cpuJob;
        QueuedJob gpuJob;
        GpuExportProof proof;
        QStringList inputFingerprint; /* exportInputsFingerprint at setup */
        QThread *workerThread = nullptr;
    };

    void schedule();
    bool launch( QueuedJob *job, bool allowGpu = false,
                 const QString &gpuFallbackReason = QString(),
                 const QString &pinnedDll = QString(),
                 const QString &pinnedGpuUuid = QString(),
                 const QString &pinnedDllSha256 = QString() );
    void onProofStageFinished( const QString &id, int exitCode, bool stopped );
    void compareProof();
    void finishProof( bool record, bool confirmedFailure = false );
    void finalizeProofCleanupDone();
    /* Says what the finished compare found (identical, DELTA or inconclusive); never touches the gate. */
    void publishCompareResult( const QString &reportPath, const QString &reportError );
    void reportCompareInconclusive( const QString &reason );
    /* Emits a compare's final status and keeps it for lastGpuCompareStatus(). */
    void endCompareStatus( const QString &text );
    /* adversary 6e788946 A2 + 14b07074 A1: what the export reads besides the app, DLL and GPU, each file by size and full
     * SHA-256: <Documents>/mlv-dng-params.txt; each clip and the spanned chunks the MLV reader opens beside it (its name
     * minus the last two characters + 00..98, up to the first missing one) and its .MAPP index; the job and clip receipts,
     * the GUI default receipt when a clip would use it, and every dark frame each receipt names; the focus and bad pixel
     * maps (*.fpm, *.bpm) in childWorkDir (adversary ad126a4c A1, A2). Relative paths resolve against
     * childWorkDir, where the child export runs (BatchWorkerPool: the program's folder), never the parent's CWD. A change
     * between the stages is inconclusive. cancelFlag stops the hashing early (the result is then incomplete). */
    static QStringList exportInputsFingerprint( const BatchJob &job, const QString &childWorkDir,
                                                const std::atomic<bool> *cancelFlag = nullptr );
    static QString describeExportInputChange( const QStringList &before, const QStringList &now );
    ProofProbeConfig currentProbeConfig() const;
    static GpuExportIdentity probeGpuIdentityOffThread( const ProofProbeConfig &cfg, QString *errorOut = nullptr );
    static QString chooseGpuProofScratchParent( const QString &scratchParentForTest,
                                                const QString &storeDir, QString *error );
    static void cleanupExclusiveProofRunDir( const QString &base, const QString &runRoot,
                                             std::unique_ptr<ProofRunPin> pin,
                                             bool createdScratchParent, QString *refusedOut );
    static void cleanupExclusiveProofRunDirAsync( const QString &base, const QString &runRoot,
                                                  std::unique_ptr<ProofRunPin> pin,
                                                  bool createdScratchParent );
    void updateGateSnapshotFromState( const GpuExportIdentity &id );
    bool persist( QString *error = nullptr );
    /* r4 B1: save queue.json without emitting persistFailed; *message gets the warning text on failure. A change
     * whose save fails is undone first and only then announced, so no listener sees tentative state. */
    bool trySave( QString *message );
    bool refuseIfReadOnly( QString *error ) const;
    bool addJobChecked( const BatchJob &job, qint64 estimatedFrames, QString *error, bool gpuExport );
    /* sol A2: the output name of `job` that another queued job already writes into the same destination, or
     * empty; *otherJobName names that job. atLaunch: compare with the jobs queued before it, and with any later
     * job that has already claimed its output (sol r6 A2: queue order is not proof of who wrote first). */
    QString outputCollision( const BatchJob &job, QString *otherJobName, bool atLaunch = false ) const;
    /* sol r6 A2: true when q has started writing its output or will resume into it: Running or Done, or
     * Paused/Failed/Cancelled with exported frames (r17: a job paused while Queued never launched). sol r8b A3: or
     * q.outputClaimed, which keeps that claim through resume, retry and reorder. */
    static bool hasClaimedOutput( const QueuedJob &q );
    /* r17 (opus key3 B1): the first <destination>/<output name> of `job` that already holds something (a folder with any
     * entry, or a file where the folder goes), or empty. launch refuses a CDNG job's first run into one. */
    QString occupiedClipFolder( const BatchJob &job ) const;
    /* The absolute destination the child writes into (relative paths resolve against its working directory). */
    QString absoluteDestination( const QString &outputPath ) const;
    /* Delete a job's document and receipt folder. */
    void discardJobFiles( const QString &id );

    /* sol r4b A6: declared first so it is destroyed last. ~BatchWorkerPool kills and waits for the children;
     * only then may another window take the queue and start the same jobs. */
    std::unique_ptr<QLockFile> m_lock;
    BatchJobStore m_store;
    BatchWorkerPool m_pool;
    bool m_readOnly = false;
    bool m_loadFailed = false; /* sol r4b A4: queue.json exists but could not be read */
    bool m_queueRunning = false;
    QHash<QString, StopIntent> m_stopIntent;
    QHash<QString, QString> m_lastLog;
    GpuExportIdentity m_identity;
    bool m_identityKnown = false;
    bool m_identityOverriddenForTest = false;
    bool m_gpuHardwareOverriddenForTest = false;
    QString m_testGpuName;
    QString m_testDriverVersion;
    QString m_testGpuUuid;
    QString m_scratchParentForTest;
    std::function<void()> m_setupDoneHookForTest;
    std::shared_ptr<std::atomic<bool>> m_verifyCancelled = std::make_shared<std::atomic<bool>>( false );
    QString m_lastVerifyError;
    QString m_lastCompareReportPath;
    QString m_lastCompareStatus;
    bool m_devProofRecorded = gpu_export_dev_proof::recorded();
    GpuGateSnapshot m_gateSnapshot;
    uint64_t m_gpuGateRefreshGen = 0;
    uint64_t m_gpuLaunchRefreshGen = 0;
    bool m_gpuLaunchRefreshPending = false;
    bool m_gateRefreshQueued = false;
    bool m_gateRefreshQueuedForLaunch = false;
    /* adversary 14b07074 A5: a gate refresh was refused or its result dropped while a compare ran; finalizeProofCleanupDone
     * redoes it, so the snapshot never stays unready after a compare. */
    bool m_gateRefreshOwedAfterCompare = false;
    /* adversary ad126a4c A7: queue jobs whose current run reported GPU frames for some clip (cleared at launch). */
    QSet<QString> m_jobsWithGpuFrames;
    QThread *m_gateRefreshThread = nullptr;
    ProofRun m_proofRun;
};

#endif // BATCHMANAGER_H
