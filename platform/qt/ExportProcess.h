#pragma once

#include <QByteArray>
#include <QElapsedTimer>
#include <QProcess>
#include <QString>
#include <QStringList>
#include <QThread>
#include <QVector>
#include <functional>
#include <memory>

namespace export_process
{

struct Invocation
{
    QString program;
    QStringList arguments;
};

struct ArgumentReplacement
{
    QString placeholder;
    QString value;
};

inline Invocation invocationFromTemplate( const QString &program,
                                          const QString &argumentTemplate,
                                          const QVector<ArgumentReplacement> &replacements = {} )
{
    QStringList arguments = QProcess::splitCommand( argumentTemplate );
    for( QString &argument : arguments )
    {
        for( const ArgumentReplacement &replacement : replacements )
        {
            argument.replace( replacement.placeholder, replacement.value );
        }
    }
    return Invocation{ program, arguments };
}

inline Invocation rawVideoInvocation( const QString &program,
                                      const QString &fps,
                                      const QString &resolution )
{
    return Invocation{
        program,
        QStringList{ QStringLiteral("-r"), fps,
                     QStringLiteral("-y"),
                     QStringLiteral("-f"), QStringLiteral("rawvideo"),
                     QStringLiteral("-s"), resolution,
                     QStringLiteral("-pix_fmt"), QStringLiteral("rgb48"),
                     QStringLiteral("-i"), QStringLiteral("-") }
    };
}

class StreamingProcess
{
public:
    bool start( const Invocation &invocation, int timeoutMs = 10000 )
    {
        m_process.setProcessChannelMode( QProcess::SeparateChannels );
        m_process.start( invocation.program, invocation.arguments, QIODevice::ReadWrite );
        if( m_process.waitForStarted( timeoutMs ) ) return true;
        captureDiagnostics();
        return false;
    }

    bool writeAll( const char *data, qint64 size, int timeoutMs = 30000 )
    {
        qint64 written = 0;
        while( written < size )
        {
            captureDiagnostics();
            const qint64 accepted = m_process.write( data + written, size - written );
            if( accepted < 0 )
            {
                captureDiagnostics();
                return false;
            }
            written += accepted;
            if( written < size && !m_process.waitForBytesWritten( timeoutMs ) )
            {
                captureDiagnostics();
                return false;
            }
            captureDiagnostics();
        }
        return true;
    }

    bool finish( int timeoutMs = 120000 )
    {
        m_process.closeWriteChannel();
        QElapsedTimer timer;
        timer.start();
        while( m_process.state() != QProcess::NotRunning )
        {
            captureDiagnostics();
            const qint64 remaining = timeoutMs - timer.elapsed();
            if( remaining <= 0 )
            {
                cancel();
                captureDiagnostics();
                return false;
            }
            m_process.waitForReadyRead( static_cast<int>( qMin<qint64>( remaining, 100 ) ) );
        }
        captureDiagnostics();
        return m_process.exitStatus() == QProcess::NormalExit && m_process.exitCode() == 0;
    }

    void cancel()
    {
        if( m_process.state() != QProcess::NotRunning )
        {
            m_process.terminate();
            if( !m_process.waitForFinished( 2000 ) )
            {
                m_process.kill();
                m_process.waitForFinished( 2000 );
            }
        }
        captureDiagnostics();
    }

    QString diagnostics() const { return QString::fromUtf8( m_diagnosticTail ); }

private:
    void captureDiagnostics()
    {
        m_diagnosticTail.append( m_process.readAllStandardError() );
        m_diagnosticTail.append( m_process.readAllStandardOutput() );
        static const int kMaxDiagnosticBytes = 8192;
        if( m_diagnosticTail.size() > kMaxDiagnosticBytes )
            m_diagnosticTail = m_diagnosticTail.right( kMaxDiagnosticBytes );
    }

    QProcess m_process;
    QByteArray m_diagnosticTail;
};

// What the queue limit of a StreamingPipeline did. All of it stays 0 while no limit is set.
struct QueueCounters
{
    quint64 frames = 0;          // frames accepted
    quint64 framesWaited = 0;    // frames that had to wait for the encoder
    double waitedMs = 0.0;       // the time they waited
    quint64 pipeEmptyFrames = 0; // frames after the first that found the queue empty
    qint64 peakQueuedBytes = 0;
    qint64 limitBytes = 0;
};

class StreamingPipeline
{
public:
    StreamingPipeline() = default;
    StreamingPipeline( const StreamingPipeline & ) = delete; // the bytesWritten handler of start() holds `this`
    StreamingPipeline &operator=( const StreamingPipeline & ) = delete;

    // QProcess::write takes a whole frame into a buffer that grows without a limit. With a limit set, writeAll first
    // waits until its frame fits (a frame larger than the limit: until the queue is empty), and answers false when
    // shouldStop does, when the front process ended or lost data, and when it took no data for stallTimeoutMs.
    // 0, the default, sets no limit. On Windows the queue shrinks by whole frames, so the stall time is per frame.
    void setQueueLimit( qint64 maxQueuedBytes, std::function<bool()> shouldStop = {}, int stallTimeoutMs = 120000 )
    {
        m_counters.limitBytes = maxQueuedBytes;
        m_shouldStop = std::move( shouldStop );
        m_stallTimeoutMs = stallTimeoutMs;
    }

    qint64 queuedBytes() const { return m_processes.empty() ? 0 : m_processes.front()->bytesToWrite(); }

    const QueueCounters &queueCounters() const { return m_counters; }

    bool start( const QVector<Invocation> &invocations, int timeoutMs = 10000 )
    {
        if( invocations.isEmpty() ) return false;
        m_processes.clear();
        m_diagnosticTail.clear();
        for( int i = 0; i < invocations.size(); ++i )
        {
            auto process = std::make_unique<QProcess>();
            process->setProcessChannelMode( QProcess::SeparateChannels );
            m_processes.push_back( std::move( process ) );
        }
        for( size_t i = 0; i + 1 < m_processes.size(); ++i )
            m_processes[i]->setStandardOutputProcess( m_processes[i + 1].get() );
        m_unsentBytes = 0;
        QObject::connect( m_processes.front().get(), &QProcess::bytesWritten,
                          [this]( qint64 bytes ) { m_unsentBytes -= bytes; } );

        for( size_t i = 0; i < m_processes.size(); ++i )
        {
            m_processes[i]->start( invocations[i].program,
                                   invocations[i].arguments,
                                   QIODevice::ReadWrite );
            if( !m_processes[i]->waitForStarted( timeoutMs ) )
            {
                captureDiagnostics();
                cancel();
                return false;
            }
        }
        return true;
    }

    bool writeAll( const char *data, qint64 size, int timeoutMs = 30000 )
    {
        if( m_processes.empty() ) return false;
        const bool limited = m_counters.limitBytes > 0;
        if( limited && !waitForQueueRoom( size ) ) return false;
        qint64 written = 0;
        while( written < size )
        {
            captureDiagnostics();
            const qint64 accepted = m_processes.front()->write( data + written, size - written );
            if( accepted < 0 ) { captureDiagnostics(); return false; }
            written += accepted;
            m_unsentBytes += accepted;
            if( written < size && !m_processes.front()->waitForBytesWritten( timeoutMs ) )
            {
                captureDiagnostics();
                return false;
            }
        }
        captureDiagnostics();
        if( limited )
        {
            ++m_counters.frames;
            m_counters.peakQueuedBytes = qMax( m_counters.peakQueuedBytes, queuedBytes() );
        }
        return true;
    }

    bool finish( int timeoutMs = 120000 )
    {
        if( m_processes.empty() ) return false;
        m_processes.front()->closeWriteChannel();
        QElapsedTimer timer;
        timer.start();
        while( true )
        {
            captureDiagnostics();
            bool running = false;
            for( const auto &process : m_processes )
                running = running || process->state() != QProcess::NotRunning;
            if( !running ) break;
            const qint64 remaining = timeoutMs - timer.elapsed();
            if( remaining <= 0 ) { cancel(); return false; }
            for( const auto &process : m_processes )
                process->waitForReadyRead( static_cast<int>( qMin<qint64>( remaining, 25 ) ) );
        }
        captureDiagnostics();
        for( const auto &process : m_processes )
        {
            if( process->exitStatus() != QProcess::NormalExit || process->exitCode() != 0 )
                return false;
        }
        return true;
    }

    void cancel()
    {
        for( const auto &process : m_processes )
            if( process->state() != QProcess::NotRunning ) process->terminate();
        for( const auto &process : m_processes )
            if( process->state() != QProcess::NotRunning && !process->waitForFinished( 2000 ) ) process->kill();
        for( const auto &process : m_processes )
            if( process->state() != QProcess::NotRunning ) process->waitForFinished( 2000 );
        captureDiagnostics();
    }

    QString diagnostics() const { return QString::fromUtf8( m_diagnosticTail ); }

private:
    bool waitForQueueRoom( qint64 size )
    {
        QProcess &front = *m_processes.front();
        front.waitForBytesWritten( 0 ); // until a completed write is noted here, bytesToWrite() still counts it
        qint64 queued = queuedBytes();
        if( queued == 0 && m_counters.frames > 0 ) ++m_counters.pipeEmptyFrames;

        const auto fits = [&]() { return queued == 0 || queued + size <= m_counters.limitBytes; };
        bool stop = false;
        if( !fits() )
        {
            ++m_counters.framesWaited;
            QElapsedTimer waited;
            waited.start();
            // Counted in slices, never by the clock alone: a host that slept is not an encoder that stalled.
            qint64 stalledMs = 0;
            while( !stop && !fits() )
            {
                captureDiagnostics();
                if( ( m_shouldStop && m_shouldStop() ) || front.state() == QProcess::NotRunning )
                {
                    stop = true;
                }
                else if( stalledMs >= m_stallTimeoutMs )
                {
                    if( !m_diagnosticTail.isEmpty() && !m_diagnosticTail.endsWith( '\n' ) ) m_diagnosticTail.append( '\n' );
                    m_diagnosticTail.append( "the encoder took no data for " + QByteArray::number( stalledMs ) + " ms\n" );
                    stop = true;
                }
                else
                {
                    const int sliceMs = static_cast<int>( qMin<qint64>( m_stallTimeoutMs - stalledMs, 100 ) );
                    QElapsedTimer slice;
                    slice.start();
                    // It can answer false at once (a broken pipe, a poll error); the sleep keeps that from spinning.
                    if( !front.waitForBytesWritten( sliceMs ) && slice.elapsed() < sliceMs )
                        QThread::msleep( static_cast<unsigned long>( qMin( sliceMs, 10 ) ) );
                    const qint64 before = queued;
                    queued = queuedBytes();
                    stalledMs = queued < before ? 0 : stalledMs + qBound( qint64( 1 ), slice.elapsed(), qint64( sliceMs ) );
                }
            }
            m_counters.waitedMs += static_cast<double>( waited.nsecsElapsed() ) / 1.0e6;
        }
        captureDiagnostics();
        // A write that failed (the encoder closed its input) empties the queue without a bytesWritten, and QProcess
        // would still accept the next frame.
        return !stop && front.state() != QProcess::NotRunning && m_unsentBytes <= queuedBytes();
    }

    void captureDiagnostics()
    {
        for( const auto &process : m_processes )
        {
            m_diagnosticTail.append( process->readAllStandardError() );
            m_diagnosticTail.append( process->readAllStandardOutput() );
        }
        static const int kMaxDiagnosticBytes = 8192;
        if( m_diagnosticTail.size() > kMaxDiagnosticBytes )
            m_diagnosticTail = m_diagnosticTail.right( kMaxDiagnosticBytes );
    }

    std::vector<std::unique_ptr<QProcess>> m_processes;
    QByteArray m_diagnosticTail;
    QueueCounters m_counters;
    std::function<bool()> m_shouldStop;
    int m_stallTimeoutMs = 120000;
    qint64 m_unsentBytes = 0; // accepted by QProcess::write and not yet reported by bytesWritten
};

} // namespace export_process
