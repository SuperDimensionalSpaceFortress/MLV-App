#pragma once

#include <QByteArray>
#include <QElapsedTimer>
#include <QProcess>
#include <QString>
#include <QStringList>
#include <QThread>
#include <QVector>
#include <algorithm>
#include <deque>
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
    quint64 frames = 0;          // frames taken into the queue; not a proof that the encoder read them
    quint64 framesWaited = 0;    // frames that had to wait for the encoder
    double waitedMs = 0.0;       // the time they waited
    quint64 pipeEmptyFrames = 0; // frames after the first that found the queue empty
    qint64 peakQueuedBytes = 0;
    qint64 limitBytes = 0;

    static constexpr double kRealWaitMs = 1.0;

    // For a frame that found bytes in the queue, and that did not fit when it came or whose first look at the pipe took
    // kRealWaitMs or more: the time until it could go, and whether it still did not fit after that look. A short look that
    // only notes a write that was already complete is not a wait.
    void noteWait( double ms, bool stillFull )
    {
        if( !stillFull && ms < kRealWaitMs ) return;
        ++framesWaited;
        waitedMs += ms;
    }
};

class StreamingPipeline
{
public:
    StreamingPipeline() = default;
    StreamingPipeline( const StreamingPipeline & ) = delete; // the signal handlers of start() hold `this`
    StreamingPipeline &operator=( const StreamingPipeline & ) = delete;

    // QProcess::write takes a whole frame into a buffer that grows without a limit. With a limit set, writeAll first
    // waits until its frame fits (a frame larger than the limit: until the queue is empty), and answers false when
    // shouldStop says so during that wait, when the front process ended or lost its input, and when it took no frame for the
    // stall limit. The last one holds for a frame that fits too: writeAll looks at the pipe once for every frame, output
    // that never pauses holds that look, and only ending the encoder ends it. An encoder that takes nothing for that long
    // counts as stuck, whatever it prints. 0, the default, sets no limit. The limit is on the bytes queued in this process:
    // the caller's buffer holds the frame that waits, and the system's pipe (1 MiB on Windows) holds more.
    // On Windows Qt reports a write only when all of it is taken (QWindowsPipeWriter), so a frame that a slow encoder is still
    // reading looks like no progress. On Unix it reports parts, and a part counts as no progress either. The stall limit is
    // therefore stallTimeoutMs plus the time that the largest write still queued takes at lowestBytesPerSecond: 380 s for
    // 3840x2160 RGB48, 8 s for 1 MiB. A speed of 0 adds nothing.
    static constexpr qint64 kLowestBytesPerSecond = 128 * 1024;
    void setQueueLimit( qint64 maxQueuedBytes, std::function<bool()> shouldStop = {}, int stallTimeoutMs = 120000,
                        qint64 lowestBytesPerSecond = kLowestBytesPerSecond )
    {
        m_counters = QueueCounters();
        m_counters.limitBytes = maxQueuedBytes;
        m_shouldStop = std::move( shouldStop );
        m_stallTimeoutMs = stallTimeoutMs;
        m_lowestBytesPerSecond = lowestBytesPerSecond;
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
        m_writes.clear();
        m_takenOfOldest = 0;
        m_inputLost = false;
        m_stallNote.clear();
        m_clock.start();
        QProcess *front = m_processes.front().get();
        QObject::connect( front, &QProcess::bytesWritten, [this]( qint64 bytes ) {
            m_unsentBytes -= bytes;
            m_takenOfOldest += bytes;
            bool onlyAPart = true;
            while( !m_writes.empty() && m_takenOfOldest >= m_writes.front() )
            {
                m_takenOfOldest -= m_writes.front();
                m_writes.pop_front();
                onlyAPart = false;
            }
            if( m_writes.empty() ) m_takenOfOldest = 0;
            if( onlyAPart && m_takenOfOldest > 0 ) return; // Unix reports parts; the stall time runs on until a write is complete
            m_writeTaken = true;
            m_stalledMs = 0;
            m_sliceStartMs = nowMs(); // the slice is measured, so the time before this data must not count either
        } );
        QObject::connect( front, &QProcess::errorOccurred, [this]( QProcess::ProcessError error ) {
            if( error == QProcess::WriteError ) m_inputLost = true;
        } );
        QObject::connect( front, &QProcess::readyReadStandardError, [this]() { checkWaitOnOutput(); } );
        QObject::connect( front, &QProcess::readyReadStandardOutput, [this]() { checkWaitOnOutput(); } );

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
            if( accepted > 0 ) m_writes.push_back( accepted );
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

    // The stall line is kept apart from the tail, so output that arrives later cannot push it out.
    QString diagnostics() const { return QString::fromUtf8( m_diagnosticTail + m_stallNote ); }

private:
    friend struct StreamingPipelineTestAccess; // defined in tests/console/test_export_process.cpp only

    static double elapsedMs( const QElapsedTimer &timer ) { return static_cast<double>( timer.nsecsElapsed() ) / 1.0e6; }

    qint64 nowMs() const { return m_testClock ? m_testClock() : m_clock.elapsed(); }
    double exactNowMs() const { return m_testClock ? static_cast<double>( m_testClock() ) : elapsedMs( m_clock ); }

    qint64 stallLimitMs() const
    {
        if( m_lowestBytesPerSecond <= 0 || m_writes.empty() ) return m_stallTimeoutMs;
        const qint64 largest = *std::max_element( m_writes.begin(), m_writes.end() );
        return m_stallTimeoutMs + ( largest * 1000 + m_lowestBytesPerSecond - 1 ) / m_lowestBytesPerSecond;
    }

    bool waitForQueueRoom( qint64 size )
    {
        QProcess &front = *m_processes.front();
        m_waitRefused = false;
        m_stalledMs = 0;
        m_outputsPastLimit = 0;
        const double startMs = exactNowMs();
        m_sliceStartMs = static_cast<qint64>( startMs );
        m_waiting = true;
        qint64 queued = queuedBytes();
        const auto full = [&]() { return queued > 0 && queued + size > m_counters.limitBytes; };
        const bool fullAtFirst = full();
        const bool encoderHadData = queued > 0;
        QElapsedTimer waited;
        waited.start();
        front.waitForBytesWritten( 0 ); // until a completed write is noted here, bytesToWrite() still counts it
        const double testLookMs = m_firstLookClock ? m_firstLookClock( waited ) : 0.0;
        // One reading ends the look and starts the loop, so a pause of this process cannot fall between the two. It comes
        // before the queue is read: a pause after the wait of Qt has ended with room is not the encoder's.
        const double lookEndMs = exactNowMs();
        const double lookMs = m_firstLookClock ? testLookMs : lookEndMs - startMs;
        queued = queuedBytes();
        if( queued == 0 && m_counters.frames > 0 ) ++m_counters.pipeEmptyFrames;

        // The look goes on for as long as the encoder has output to read, so it can be a wait of a frame that fits too.
        if( fullAtFirst || lookMs >= QueueCounters::kRealWaitMs )
        {
            double waitedMs = lookMs;
            const bool stillFull = full();
            // The question comes first, so it is asked after every look that made room: a cancel wins over room.
            while( !waitIsRefused() && full() )
            {
                const int sliceMs = static_cast<int>( qMin<qint64>( stallLimitMs() - m_stalledMs, kSliceMs ) );
                m_sliceStartMs = nowMs();
                m_writeTaken = false;
                const bool noted = front.waitForBytesWritten( sliceMs ); // a part of a write is noted too
                // It can answer false at once (a broken pipe, a poll error); the sleep keeps that from spinning.
                if( !noted && nowMs() - m_sliceStartMs < sliceMs )
                    QThread::msleep( static_cast<unsigned long>( qMin( sliceMs, 10 ) ) );
                waitedMs = lookMs + exactNowMs() - lookEndMs; // read before the next question: with room, that is not a wait
                queued = queuedBytes();
                // Counted in slices, never by the clock alone: a host that slept is not an encoder that stalled.
                m_stalledMs = m_writeTaken ? 0 : m_stalledMs + qBound( qint64( noted ? 0 : 1 ), nowMs() - m_sliceStartMs, kMaxSliceMs );
            }
            // With nothing queued the encoder held nothing up, however long the look took.
            if( encoderHadData ) m_counters.noteWait( waitedMs, stillFull );
        }
        m_waiting = false;
        captureDiagnostics();
        // After a failed write (the encoder closed its input) QProcess would still accept the next frame. On Windows
        // the queue is then empty without a bytesWritten; on Unix it keeps its bytes and only the error tells. All of it as
        // far as Qt has noticed: the first frame to an encoder that has just ended still goes into the queue, as it does
        // without a limit, and a later write, the drain or the check of the output reports the failure.
        return !m_waitRefused && !m_inputLost && front.state() != QProcess::NotRunning && m_unsentBytes <= queuedBytes();
    }

    bool waitIsRefused( bool stallCounts = true )
    {
        captureDiagnostics();
        if( m_waitRefused ) return true;
        if( ( m_shouldStop && m_shouldStop() ) || m_inputLost || m_processes.front()->state() == QProcess::NotRunning )
        {
            m_waitRefused = true;
        }
        else if( stallCounts && m_stalledMs >= stallLimitMs() )
        {
            m_waitRefused = true;
            m_stallNote = "\nno frame was taken completely for " + QByteArray::number( m_stalledMs ) + " ms\n";
        }
        return m_waitRefused;
    }

    // A wait of QProcess goes on past its time for as long as the process has output to read, so diagnostics that never
    // pause would hide a cancel and a stall. This runs inside that wait, on the output; killing the process, which the
    // caller is about to stop anyway, is what ends it.
    void checkWaitOnOutput()
    {
        if( !m_waiting ) return;
        // In each poll Qt looks at its writer first and then hands out at most one output of each of the two channels. So the
        // third output from the one that reached the limit on comes after a new look, and data that the encoder took before
        // that look has started the stall time again. Only that output ends the encoder for a stall.
        m_outputsPastLimit = m_stalledMs >= stallLimitMs() ? m_outputsPastLimit + 1 : 0;
        const qint64 now = nowMs();
        const qint64 sliceMs = now - m_sliceStartMs;
        if( sliceMs < kSliceMs ) return;
        m_sliceStartMs = now;
        // Asked before this slice is added. A stall ends the wait up to three slices past the limit, which is at most
        // 3 * kMaxSliceMs; the part of a slice over kMaxSliceMs is not counted and comes on top.
        if( waitIsRefused( m_outputsPastLimit >= 2 ) ) m_processes.front()->kill();
        if( queuedBytes() > 0 ) m_stalledMs += qMin( sliceMs, kMaxSliceMs );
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

    QByteArray m_diagnosticTail;
    static constexpr int kSliceMs = 100;
    // The most that one slice adds to the stall time. A slice that output cuts ends at the first output from kSliceMs on,
    // and QProcess waits at most kSliceMs for the next output, so on a host that is awake it lasts less than two of them.
    // A longer one is a host that slept, and that is not an encoder that stalled.
    static constexpr qint64 kMaxSliceMs = 2 * kSliceMs;
    QueueCounters m_counters;
    std::function<bool()> m_shouldStop;
    int m_stallTimeoutMs = 120000;
    qint64 m_lowestBytesPerSecond = kLowestBytesPerSecond;
    qint64 m_unsentBytes = 0; // accepted by QProcess::write and not yet reported by bytesWritten
    std::deque<qint64> m_writes; // the full sizes of the writes that are not taken completely, oldest first
    qint64 m_takenOfOldest = 0;  // the part of the first of them that is taken
    bool m_inputLost = false;
    // of the wait in waitForQueueRoom
    bool m_waiting = false;
    bool m_waitRefused = false;
    bool m_writeTaken = false; // completely, in this slice
    qint64 m_stalledMs = 0;
    int m_outputsPastLimit = 0;
    QElapsedTimer m_clock; // runs from start() on
    qint64 m_sliceStartMs = 0;
    QByteArray m_stallNote;
    // Test seams, never set in the product. The first runs as the end of the first look and answers how long that look
    // took, in ms; the second answers for m_clock.
    std::function<double( const QElapsedTimer & )> m_firstLookClock;
    std::function<qint64()> m_testClock;
    // The last member, so it is destroyed first: ending a process that still runs can call the handlers of start().
    std::vector<std::unique_ptr<QProcess>> m_processes;
};

} // namespace export_process
