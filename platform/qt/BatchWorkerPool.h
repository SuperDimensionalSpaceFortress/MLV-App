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
    /* The child's environment. gpuExport sets MLVAPP_GPU_EXPORT=1 and MLVAPP_GPU_EXPORT_TRUSTED=1; without
     * it both are removed, so a CPU job (and a GPU proof's CPU reference) never inherits them from the
     * shell that started the app. */
    static QProcessEnvironment childEnvironment( const QProcessEnvironment &base, bool gpuExport );

    bool start( const QString &jobId, const QString &jobFile, bool gpuExport, QString *error );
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
};

#endif // BATCHWORKERPOOL_H
