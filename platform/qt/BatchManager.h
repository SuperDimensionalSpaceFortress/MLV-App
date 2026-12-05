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
 * a real venue and someone turns them on (setting "batchQueue/renderedJobsAllowed"); CDNG jobs run now. */

#include "BatchJobStore.h"
#include "BatchWorkerPool.h"

#include <QJsonObject>
#include <QLockFile>
#include <QObject>
#include <QString>

#include <memory>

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
     * hand it a folder that became a link after the caller's own check). r13 (CoS G4 on PR 970): false when a folder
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
    bool addJob( const BatchJob &job, qint64 estimatedFrames, QString *error );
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

signals:
    void queueChanged();                 /* rows added, removed, moved, or queue state changed */
    void jobChanged( const QString &id ); /* one job's state or progress changed */
    void jobLog( const QString &id, const QString &line );
    /* sol A4: queue.json could not be written; the change is live in this window but would not survive a
     * restart. */
    void persistFailed( const QString &error );
    /* r13 (CoS G4 on PR 970): a job's document or folder was left on disk because a delete was refused (a link,
     * not a folder, or held open for writing by another program); message names the path. Also logged. */
    void jobFilesKept( const QString &id, const QString &message );

private slots:
    void onJobEvent( const QString &id, const QJsonObject &event );
    void onJobFinished( const QString &id, int exitCode, bool stopped );

private:
    enum class StopIntent { None, Pause, Cancel };

    void schedule();
    bool launch( QueuedJob *job );
    bool persist( QString *error = nullptr );
    /* r4 B1: save queue.json without emitting persistFailed; *message gets the warning text on failure. A change
     * whose save fails is undone first and only then announced, so no listener sees tentative state. */
    bool trySave( QString *message );
    bool refuseIfReadOnly( QString *error ) const;
    bool addJobChecked( const BatchJob &job, qint64 estimatedFrames, QString *error );
    /* sol A2: the output name of `job` that another queued job already writes into the same destination, or
     * empty; *otherJobName names that job. atLaunch: compare with the jobs queued before it, and with any later
     * job that has already claimed its output (sol r6 A2: queue order is not proof of who wrote first). */
    QString outputCollision( const BatchJob &job, QString *otherJobName, bool atLaunch = false ) const;
    /* sol r6 A2: true when q has started writing its output or will resume into it: Running, Paused or Done, or
     * Failed/Cancelled with exported frames. sol r8b A3: or q.outputClaimed, which keeps that claim through
     * resume, retry and reorder. */
    static bool hasClaimedOutput( const QueuedJob &q );
    /* The absolute destination the child writes into (relative paths resolve against its working directory). */
    QString absoluteDestination( const QString &outputPath ) const;
    /* Delete a job's document and receipt folder. */
    void discardJobFiles( const QString &id );

    /* sol r4b A6: declared first so it is destroyed last. ~BatchWorkerPool kills and waits for the children;
     * only then may another window take the queue and start the same jobs. */
    std::unique_ptr<QLockFile> m_lock;
    /* r13 (adversary bf5cedd3 A1): Linux and macOS: the store folder, held from loadQueue on; job files are deleted
     * relative to it, so a store path swapped for a symlink later is never followed. -1 until then. (On Windows the
     * open queue.lock inside it keeps the folder from being renamed or replaced.) */
    int m_storeFd = -1;
    BatchJobStore m_store;
    BatchWorkerPool m_pool;
    bool m_readOnly = false;
    bool m_loadFailed = false; /* sol r4b A4: queue.json exists but could not be read */
    bool m_queueRunning = false;
    QHash<QString, StopIntent> m_stopIntent;
    QHash<QString, QString> m_lastLog;
};

#endif // BATCHMANAGER_H
