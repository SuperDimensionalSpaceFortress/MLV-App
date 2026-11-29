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
#include <QObject>
#include <QString>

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

private slots:
    void onJobEvent( const QString &id, const QJsonObject &event );
    void onJobFinished( const QString &id, int exitCode, bool stopped );

private:
    enum class StopIntent { None, Pause, Cancel };

    void schedule();
    bool launch( QueuedJob *job );
    void persist();

    BatchJobStore m_store;
    BatchWorkerPool m_pool;
    bool m_queueRunning = false;
    QHash<QString, StopIntent> m_stopIntent;
    QHash<QString, QString> m_lastLog;
};

#endif // BATCHMANAGER_H
