#ifndef BATCHWORKERPOOL_H
#define BATCHWORKERPOOL_H

/* IN-APP-BATCH-QUEUE-1: one child `MLVApp --batch --job <file> --progress-json` per job.
 *
 * Process isolation is the point: a crash, a hang or an out-of-memory in one export takes down that child,
 * never the window, and the window's own decode/playback state is never shared with an export. The pool
 * only starts, reads and stops children; what a job's events mean is BatchJobStore's business. Everything
 * runs on the UI thread through QProcess signals, so nothing here blocks. */

#include <QHash>
#include <QJsonObject>
#include <QObject>
#include <QProcess>
#include <QString>
#include <QStringList>

class BatchWorkerPool : public QObject
{
    Q_OBJECT
public:
    explicit BatchWorkerPool( QObject *parent = nullptr );
    ~BatchWorkerPool() override;

    /* The program the children run; defaults to this executable. */
    void setProgram( const QString &program ) { m_program = program; }
    QString program() const { return m_program; }

    void setMaxConcurrent( int n ) { m_maxConcurrent = n < 1 ? 1 : n; }
    int maxConcurrent() const { return m_maxConcurrent; }
    int runningCount() const { return m_children.size(); }
    bool hasFreeSlot() const { return m_children.size() < m_maxConcurrent; }
    bool isRunning( const QString &jobId ) const { return m_children.contains( jobId ); }

    /* The child arguments for a job file (public for tests and for the log). */
    static QStringList childArguments( const QString &jobFile );
    /* INAPP-BATCH-SPLIT-C-GUI-1: the child's environment is this process's, whole and unchanged, so the switches the
     * CLI reads from its environment (MLVAPP_GPU_EXPORT, MLVAPP_GPU_EXPORT_TRUSTED, MLVAPP_CDNG_EXPORT_ASYNC_WRITER,
     * ...) reach an in-app job exactly as they reach a typed `MLVApp --batch` run. No eligibility rule of its own. */
    static QProcessEnvironment childEnvironment();

    /* Start the job's child. r5 A2: on Windows the child is created inside a kill-on-close job object, so it never
     * outlives this process (a crash or a killed window included); when that cannot be set up, it is not started. */
    bool start( const QString &jobId, const QString &jobFile, QString *error );
    /* Kill the job's child. jobFinished follows with stopped = true. */
    void stop( const QString &jobId );
    void stopAll();

signals:
    void jobEvent( const QString &jobId, const QJsonObject &event );
    void jobLog( const QString &jobId, const QString &line );
    /* exitCode is the child's exit code (-1 when it crashed or was killed); stopped = stop() asked for it. */
    void jobFinished( const QString &jobId, int exitCode, bool stopped );

private:
    struct Child
    {
        QProcess *process = nullptr;
        QByteArray stdoutBuffer;
        QByteArray stderrBuffer;
        bool stopping = false;
    };

    void drainStdout( const QString &jobId, bool flush );
    void drainStderr( const QString &jobId, bool flush );
    void finish( const QString &jobId, int exitCode, QProcess::ExitStatus status );

    QString m_program;
    int m_maxConcurrent = 1;
    QHash<QString, Child> m_children;
    /* The job whose process->start() is on the stack, and whether it reported FailedToStart from inside it. */
    QString m_startingJobId;
    bool m_startFailed = false;
    /* r5 A2 (adversary 09c50a6c A2): Windows job object (a HANDLE) with JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE. Every child
     * is created inside it, and this process holds its only handle, so the children die with this process however it
     * ends (on Linux: PR_SET_PDEATHSIG). The destructor still kills and reaps them first. */
    void *m_killOnCloseJob = nullptr;
};

#endif // BATCHWORKERPOOL_H
