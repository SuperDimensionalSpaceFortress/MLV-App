/*!
 * \file TranscodeJobRunner.h
 * \brief Runs a list of external transcode commands one after the other without blocking the event loop
 *
 * ASYNC-TRANSCODE-RUNNER-SPLIT-1. The rules:
 *  - One result rule: a task's path is an output when its process ended normally with exit code 0. The path is the one
 *    the task was given, and a path given twice is listed once. The result is read from the process after it has ended.
 *    For a path given twice the last process that ran for it decides, because it writes over the file of the one before:
 *    the path is not listed while that process runs, nor after it failed. When it ends well too, the path keeps the place
 *    and the spelling of its first success. Paths are compared as text only (see listedAt).
 *  - A task that was still running when the batch was cancelled is not an output, whatever its process returns after
 *    that: a program that was told to stop can leave half a file behind and still return 0. cancel() first looks whether
 *    the process has already ended by itself. If so, nothing told it to stop and it keeps its real result.
 *  - Every task whose process was started, or could not be started, gives one taskCompleted. A task that a cancel kept
 *    from starting gives none.
 *  - Every batch gives one finished, after its last process has ended. start() and cancel() emit nothing themselves:
 *    the signals come from the event loop, or from cancelAndWait() when that sees the batch end.
 *  - No signal is emitted while QProcess code is on the stack, so a listener may start the next batch (from finished),
 *    cancel, or destroy the runner.
 *
 * It looks at no file. In particular it does not notice when another program replaces an output during the batch.
 */

#ifndef TRANSCODEJOBRUNNER_H
#define TRANSCODEJOBRUNNER_H

#include <QDeadlineTimer>
#include <QList>
#include <QMetaObject>
#include <QObject>
#include <QPointer>
#include <QProcess>
#include <QString>
#include <QStringList>
#include <QTimer>

struct TranscodeTask
{
    QString program;
    QStringList arguments;
    QString outputPath;
};

class TranscodeJobRunner : public QObject
{
    Q_OBJECT

public:
    explicit TranscodeJobRunner( QObject *parent = nullptr )
        : QObject( parent )
    {
        m_killTimer.setSingleShot( true );
        connect( &m_killTimer, &QTimer::timeout, this, [this]() { if( m_process ) killChild(); } );
    }

    //Ends a running child (bounded) and emits nothing
    ~TranscodeJobRunner() override
    {
        blockSignals( true );
        if( cancelAndWait( destructorWaits() ? kDestructorWaitMs : 0 ) || !m_process ) return;

        //Killed, but the system has not let go of it yet. ~QProcess would wait up to 30 s more, so it deletes itself later.
        QProcess *process = m_process;
        m_process = nullptr;
        process->disconnect( this );
        process->setParent( nullptr );
        connect( process, QOverload<int, QProcess::ExitStatus>::of( &QProcess::finished ), process, &QObject::deleteLater );
        process->kill();
    }

    bool isRunning() const { return m_running; }

    //The outputs so far. The path that the running child writes to is not one of them.
    QStringList outputs() const
    {
        QStringList outputs = m_outputs;
        const int written = m_process ? listedAt( m_tasks.at( m_next ).outputPath ) : -1;
        if( written >= 0 ) outputs.removeAt( written );
        return outputs;
    }

    //Refused (false) while a batch is running
    bool start( const QList<TranscodeTask> &tasks )
    {
        if( m_running ) return false;
        m_tasks = tasks;
        m_next = 0;
        m_outputs.clear();
        m_errors.clear();
        m_cancelled = false;
        m_running = true;
        ++m_batch;
        queueAdvance();
        return true;
    }

    //Asks the running child to end and kills it when it has not ended after kKillAfterMs. No other task starts.
    void cancel()
    {
        if( !m_running ) return;
        //It may have ended by itself already. This collects its real result without waiting.
        if( m_process && !m_stopping ) waitForChild( 0 );

        m_cancelled = true;
        if( !m_process || m_stopping ) return;

        m_stopping = true;
        m_killTimer.start( kKillAfterMs );
        m_process->terminate();
    }

    //Cancels and waits at most timeoutMs for the child to end, without the event loop. True: the batch is over and
    //finished was emitted. False: the child still runs; the kill timer stays armed and finished follows when it has ended.
    bool cancelAndWait( int timeoutMs )
    {
        if( !m_running ) return true;
        const QDeadlineTimer deadline( qMax( 0, timeoutMs ) );
        cancel();
        //cancel() can have used up some of the bound, so every wait is measured against what is left
        if( m_process ) waitForChild( qMin( int( kTerminateGraceMs ), int( deadline.remainingTime() ) / 2 ) );
        if( m_process && !deadline.hasExpired() )
        {
            killChild();
            waitForChild( int( deadline.remainingTime() ) );
        }
        if( m_process ) return false;
        advance();
        return true;
    }

signals:
    void progress( int completed, int total );
    void taskCompleted( bool success );
    void finished( const QStringList &outputs, const QStringList &errors );

protected:
    //Every wait for the running child goes through here (a test reads how long it is asked to be)
    virtual void waitForChild( int timeoutMs ) { m_process->waitForFinished( timeoutMs ); }
    //A child that was killed and is still there is not waited for a second time
    bool destructorWaits() const { return !m_killed; }

private:
    static constexpr int kKillAfterMs = 1500;
    static constexpr int kTerminateGraceMs = 500;
    static constexpr int kDestructorWaitMs = 2000;

    //The place of a path in m_outputs, or -1. Letter case does not count on Windows and macOS, where a volume normally
    //ignores it. On a volume that does not, a finished clip can then be left out of the list; its file is still there.
    int listedAt( const QString &path ) const
    {
#if defined( Q_OS_WIN ) || defined( Q_OS_MACOS )
        const Qt::CaseSensitivity letterCase = Qt::CaseInsensitive;
#else
        const Qt::CaseSensitivity letterCase = Qt::CaseSensitive;
#endif
        for( int i = 0; i < m_outputs.size(); ++i )
        {
            if( m_outputs.at( i ).compare( path, letterCase ) == 0 ) return i;
        }
        return -1;
    }

    void killChild()
    {
        m_killed = true;
        m_process->kill();
    }

    void queueAdvance()
    {
        const quint64 batch = m_batch;
        QMetaObject::invokeMethod( this, [this, batch]()
        {
            //cancelAndWait() can have done this step, and a listener can have started another batch since
            if( m_running && m_batch == batch && !m_process ) advance();
        }, Qt::QueuedConnection );
    }

    //Between two processes: reports the one that ended, then starts the next one or ends the batch
    void advance()
    {
        const quint64 batch = m_batch;
        const QPointer<TranscodeJobRunner> self( this );
        const auto overtaken = [&]() { return !self || !m_running || m_batch != batch; };

        if( m_ended )
        {
            m_ended = false;
            const int completed = m_next;
            const int total = int( m_tasks.size() );
            emit taskCompleted( m_endedOk );
            if( overtaken() ) return;
            emit progress( completed, total );
            if( overtaken() ) return;
        }

        if( !m_cancelled && m_next < m_tasks.size() )
        {
            launch( m_tasks.at( m_next ) );
            return;
        }

        m_running = false;
        //copies: a listener that starts the next batch must not change what the listeners after it get
        const QStringList outputs = m_outputs;
        const QStringList errors = m_errors;
        emit finished( outputs, errors );
    }

    void launch( const TranscodeTask &task )
    {
        QProcess *process = new QProcess( this );
        m_process = process;
        m_stopping = false;
        m_killed = false;
        process->setProcessChannelMode( QProcess::ForwardedChannels ); //as QProcess::execute
        connect( process, QOverload<int, QProcess::ExitStatus>::of( &QProcess::finished ), this,
                 [this, process]( int exitCode, QProcess::ExitStatus status )
        {
            if( process != m_process ) return;
            const bool exitedZero = status == QProcess::NormalExit && exitCode == 0;
            //it ran and did not end well, so it can have left half a file over what an earlier task had finished there
            const int listed = listedAt( m_tasks.at( m_next ).outputPath );
            if( listed >= 0 && ( !exitedZero || m_stopping ) ) m_outputs.removeAt( listed );
            processEnded( process, exitedZero, status != QProcess::NormalExit ? QStringLiteral( "crashed or was killed" )
                                                                              : QStringLiteral( "exit code %1" ).arg( exitCode ) );
        } );
        connect( process, &QProcess::errorOccurred, this, [this, process]( QProcess::ProcessError error )
        {
            //every other error is followed by finished, or is not the end of the process
            if( error == QProcess::FailedToStart ) processEnded( process, false, process->errorString() );
        } );
        process->start( task.program, task.arguments );
    }

    //Called by QProcess: only records the result
    void processEnded( QProcess *process, bool exitedZero, const QString &reason )
    {
        if( process != m_process ) return;
        m_killTimer.stop();
        m_process = nullptr;
        process->deleteLater();

        const QString path = m_tasks.at( m_next ).outputPath;
        ++m_next;
        m_ended = true;
        m_endedOk = exitedZero && !m_stopping;
        if( !m_endedOk ) m_errors.append( QStringLiteral( "%1: %2" ).arg( path, m_stopping ? QStringLiteral( "cancelled" ) : reason ) );
        else if( listedAt( path ) < 0 ) m_outputs.append( path );
        queueAdvance();
    }

    QList<TranscodeTask> m_tasks;
    QStringList m_outputs;
    QStringList m_errors;
    QProcess *m_process = nullptr; //the child that runs now
    QTimer m_killTimer;
    quint64 m_batch = 0;
    int m_next = 0;           //index of the running task, or of the next one between two tasks
    bool m_running = false;
    bool m_cancelled = false;
    bool m_stopping = false;  //the running child was told to end
    bool m_killed = false;    //the running child was killed
    bool m_ended = false;     //a child has ended and its taskCompleted is still owed
    bool m_endedOk = false;
};

#endif // TRANSCODEJOBRUNNER_H
