#include "../common/minitest.h"
#include "../../platform/qt/ExportProcess.h"

#include <QCoreApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QLockFile>
#include <QRegularExpression>
#include <QTemporaryDir>
#include <QThread>

namespace export_process
{

// Qt's first look at the pipe did not linger on Windows, so a test puts the slow look in.
struct StreamingPipelineTestAccess
{
    static void setFirstLookClock( StreamingPipeline &pipeline, std::function<double( const QElapsedTimer & )> clock )
    {
        pipeline.m_firstLookClock = std::move( clock );
    }
    static QProcess &front( StreamingPipeline &pipeline ) { return *pipeline.m_processes.front(); }
    static void setStalledMs( StreamingPipeline &pipeline, qint64 ms ) { pipeline.m_stalledMs = ms; }
    // What Qt's wait does each time the encoder has output to read.
    static void outputCame( StreamingPipeline &pipeline ) { pipeline.checkWaitOnOutput(); }
    // The time in ms that the slices of a wait are measured with.
    static void setClock( StreamingPipeline &pipeline, std::function<qint64()> clock ) { pipeline.m_testClock = std::move( clock ); }
    static bool waitRefused( const StreamingPipeline &pipeline ) { return pipeline.m_waitRefused; }
    // What writeAll asks before it writes, without the write.
    static bool waitForRoom( StreamingPipeline &pipeline, qint64 size ) { return pipeline.waitForQueueRoom( size ); }
};

} // namespace export_process

namespace
{

const qint64 kFrameBytes = 1024 * 1024;
const qint64 kQueueLimit = 2 * kFrameBytes;
const int kFrames = 12;
const int kHangGuardMs = 60000;

// Every frame has its own bytes, and every byte value is in it (a text-mode pipe would change CR LF and 0x1A).
QByteArray numberedFrame( int index )
{
    QByteArray frame( static_cast<int>( kFrameBytes ), Qt::Uninitialized );
    quint32 value = 2654435761u * static_cast<quint32>( index + 1 );
    for( char &byte : frame )
    {
        value = value * 1664525u + 1013904223u;
        byte = static_cast<char>( value >> 24 );
    }
    return frame;
}

// A pipeline into this executable's --pipeline-gated-reader mode (test_main.cpp): an encoder that takes no data until
// the test opens its gate. The pipeline is destroyed before the folder, and that ends a reader that still runs.
struct GatedEncoder
{
    QTemporaryDir dir;
    export_process::StreamingPipeline pipeline;

    QString path( const char *name ) const { return QDir( dir.path() ).filePath( QString::fromLatin1( name ) ); }

    bool start()
    {
        if( !dir.isValid() ) return false;
        const export_process::Invocation reader{ QCoreApplication::applicationFilePath(),
                                                 { QStringLiteral("--pipeline-gated-reader"), dir.path() } };
        if( !pipeline.start( QVector<export_process::Invocation>{ reader } ) ) return false;
        QElapsedTimer timer;
        timer.start();
        while( !QFile::exists( path( "alive.lock" ) ) )
        {
            if( timer.elapsed() > kHangGuardMs ) return false;
            QThread::msleep( 5 );
        }
        return true;
    }

    // For the tests that count the questions: a host that pauses this thread in the first look cannot add one.
    void pinFirstLook( double ms )
    {
        export_process::StreamingPipelineTestAccess::setFirstLookClock( pipeline, [ms]( const QElapsedTimer & ) { return ms; } );
    }

    // Renamed into place, so the reader never sees a gate without its text.
    bool openGate( const QByteArray &order )
    {
        QFile gate( path( "gate.new" ) );
        if( !gate.open( QIODevice::WriteOnly ) || gate.write( order ) != order.size() ) return false;
        gate.close();
        return gate.rename( path( "gate" ) );
    }

    // The reader holds the lock for as long as it runs. One try to take over the lock file of a killed reader can fail (2 of
    // about 3400 did), so a test that expects the end tries for a while. That is less than any reader runs on its own.
    bool readerEnded( int tryForMs = 0 ) const
    {
        QLockFile probe( path( "alive.lock" ) );
        probe.setStaleLockTime( 0 );
        return probe.tryLock( tryForMs );
    }

    // Fills the system's pipe, so that every later write stays queued, and reports that filler as taken: the pipeline then
    // knows only of what the test writes afterwards. For a gate that stays shut.
    bool fillPipe()
    {
        QProcess &front = export_process::StreamingPipelineTestAccess::front( pipeline );
        const QByteArray filler( static_cast<int>( kFrameBytes ), 'x' );
        for( int block = 0; block < 64; ++block )
        {
            if( !pipeline.writeAll( filler.constData(), filler.size() ) ) return false;
            front.waitForBytesWritten( 100 );
            if( pipeline.queuedBytes() == 0 ) continue;
            emit front.bytesWritten( pipeline.queuedBytes() );
            return true;
        }
        return false;
    }

    // Ends the reader at once; cancel() alone first gives it 2 s to end by itself.
    bool stopReader()
    {
        export_process::StreamingPipelineTestAccess::front( pipeline ).kill();
        pipeline.cancel();
        return readerEnded( 5000 );
    }

    // Writes the frames in order and answers the index of the first one that was refused, -1 when none was.
    int firstRefusedFrame()
    {
        for( int index = 0; index < kFrames; ++index )
        {
            const QByteArray frame = numberedFrame( index );
            if( !pipeline.writeAll( frame.constData(), frame.size() ) ) return index;
        }
        return -1;
    }
};

} // namespace

TEST( ExportProcess, RawVideoInvocationPreservesProgramAndArgumentBoundaries )
{
    const QString program = QStringLiteral("C:/Program Files/ffmpeg & tools/ffmpeg.exe");
    const export_process::Invocation invocation =
        export_process::rawVideoInvocation( program, QStringLiteral("23.976"), QStringLiteral("1920x1080") );

    ASSERT_TRUE( program == invocation.program );
    ASSERT_EQ( 11, invocation.arguments.size() );
    ASSERT_TRUE( QStringLiteral("23.976") == invocation.arguments.at( 1 ) );
    ASSERT_TRUE( QStringLiteral("1920x1080") == invocation.arguments.at( 6 ) );
    ASSERT_TRUE( QStringLiteral("-") == invocation.arguments.at( 10 ) );
}

TEST( ExportProcess, UserPathsStaySingleArgumentsWithoutQuotingOrEscaping )
{
    export_process::Invocation invocation =
        export_process::rawVideoInvocation( QStringLiteral("ffmpeg"), QStringLiteral("24"), QStringLiteral("1920x1080") );
    const QString path = QStringLiteral("C:/shots/O'Brien & crew/quote \"test\".mov");
    invocation.arguments << QStringLiteral("-c:v") << QStringLiteral("cfhd") << path;

    ASSERT_TRUE( path == invocation.arguments.constLast() );
    ASSERT_FALSE( invocation.arguments.constLast().startsWith( QLatin1Char('"') ) );
    ASSERT_FALSE( invocation.arguments.constLast().endsWith( QLatin1Char('"') ) );
}

TEST( ExportProcess, TemplateReplacementPreservesSpacesQuotesAndShellMetacharacters )
{
    const QString output = QStringLiteral("C:/shots/O'Brien & crew/quote \"test\".mov");
    const export_process::Invocation invocation = export_process::invocationFromTemplate(
        QStringLiteral("ffmpeg"),
        QStringLiteral("-y -i - -c:v cfhd __MLVAPP_OUTPUT__"),
        { { QStringLiteral("__MLVAPP_OUTPUT__"), output } } );

    ASSERT_EQ( 6, invocation.arguments.size() );
    ASSERT_TRUE( output == invocation.arguments.constLast() );
}

TEST( ExportProcess, TemplateReplacementCanInjectPathInsideFilterArgument )
{
    const QString transform = QStringLiteral("vidstabtransform=input=C:/take with spaces/transforms.trf:smoothing=10");
    const export_process::Invocation invocation = export_process::invocationFromTemplate(
        QStringLiteral("ffmpeg"),
        QStringLiteral("-i - -vf __MLVAPP_FILTER__ __MLVAPP_OUTPUT__"),
        { { QStringLiteral("__MLVAPP_FILTER__"), transform },
          { QStringLiteral("__MLVAPP_OUTPUT__"), QStringLiteral("C:/out clip.mov") } } );

    ASSERT_EQ( 5, invocation.arguments.size() );
    ASSERT_TRUE( transform == invocation.arguments.at( 3 ) );
    ASSERT_TRUE( QStringLiteral("C:/out clip.mov") == invocation.arguments.constLast() );
}

TEST( ExportProcess, MissingExecutableFailsToStartWithDiagnosticsAvailable )
{
    export_process::StreamingProcess process;
    export_process::Invocation invocation;
    invocation.program = QStringLiteral("definitely-missing-mlvapp-ffmpeg-executable");

    ASSERT_FALSE( process.start( invocation, 100 ) );
}

TEST( ExportProcess, NonzeroChildExitCapturesStderrMarker )
{
    export_process::Invocation invocation;
#ifdef Q_OS_WIN
    invocation.program = QStringLiteral("cmd.exe");
    invocation.arguments << QStringLiteral("/D")
                         << QStringLiteral("/S")
                         << QStringLiteral("/C")
                         << QStringLiteral("echo STDERR-DIAG-MARKER 1>&2 & exit /b 7");
#else
    invocation.program = QStringLiteral("/bin/sh");
    invocation.arguments << QStringLiteral("-c")
                         << QStringLiteral("echo STDERR-DIAG-MARKER 1>&2; exit 7");
#endif

    export_process::StreamingProcess process;
    ASSERT_TRUE( process.start( invocation ) );
    ASSERT_FALSE( process.finish() );
    ASSERT_TRUE( process.diagnostics().contains( QStringLiteral("STDERR-DIAG-MARKER") ) );
}

TEST( ExportProcess, PipelineStreamsAcrossTwoProcessesWithoutShellParsing )
{
    QVector<export_process::Invocation> stages;
#ifdef Q_OS_WIN
    stages << export_process::Invocation{ QStringLiteral("more.com"), {} }
           << export_process::Invocation{ QStringLiteral("findstr.exe"),
                                          { QStringLiteral("PIPELINE-MARKER") } };
#else
    stages << export_process::Invocation{ QStringLiteral("/bin/cat"), {} }
           << export_process::Invocation{ QStringLiteral("/bin/grep"),
                                          { QStringLiteral("PIPELINE-MARKER") } };
#endif
    export_process::StreamingPipeline pipeline;
    const QByteArray input = QByteArrayLiteral("PIPELINE-MARKER\n");
    ASSERT_TRUE( pipeline.start( stages ) );
    ASSERT_TRUE( pipeline.writeAll( input.constData(), input.size() ) );
    ASSERT_TRUE( pipeline.finish() );
    ASSERT_TRUE( pipeline.diagnostics().contains( QStringLiteral("PIPELINE-MARKER") ) );
}

TEST( ExportProcess, PipelineDrainsHighVolumeStderrWithoutStalling )
{
    QVector<export_process::Invocation> stages;
    stages << export_process::Invocation{
                  QCoreApplication::applicationFilePath(),
                  { QStringLiteral("--pipeline-noisy-helper") } }
           << export_process::Invocation{
                  QCoreApplication::applicationFilePath(),
                  { QStringLiteral("--pipeline-match-helper") } };
    export_process::StreamingPipeline pipeline;
    const QByteArray input = QByteArrayLiteral("PIPELINE-DATA\n");
    ASSERT_TRUE( pipeline.start( stages ) );
    ASSERT_TRUE( pipeline.writeAll( input.constData(), input.size(), 10000 ) );
    const bool finished = pipeline.finish( 30000 );
    if ( !finished ) {
        std::cerr << "High-volume stderr pipeline failed: "
                  << pipeline.diagnostics().toStdString() << "\n";
    }
    // The matcher returns zero only after receiving the exact line and EOF, so
    // finish() proves transfer. The shared diagnostic tail intentionally makes
    // no cross-process ordering guarantee; assert only its deterministic cap.
    ASSERT_TRUE( finished );
    const QString diagnostic_text = pipeline.diagnostics();
    const QByteArray diagnostic_bytes = diagnostic_text.toUtf8();
    ASSERT_TRUE( diagnostic_bytes.size() <= 8192 );

    bool saw_first_noise = false;
    bool saw_last_noise = false;
    const QStringList diagnostic_lines = diagnostic_text.split(
        QRegularExpression(QStringLiteral("[\\r\\n]+")), Qt::SkipEmptyParts );
    for ( const QString &line : diagnostic_lines ) {
        const QString trimmed = line.trimmed();
        saw_first_noise = saw_first_noise || trimmed == QStringLiteral("NOISY-STDERR-1");
        saw_last_noise = saw_last_noise || trimmed == QStringLiteral("NOISY-STDERR-4000");
    }
    ASSERT_FALSE( saw_first_noise );
    ASSERT_TRUE( saw_last_noise );
}

TEST( ExportProcess, PipelineMidStreamChildDeathIsFailureWithDiagnostics )
{
    QVector<export_process::Invocation> stages;
#ifdef Q_OS_WIN
    stages << export_process::Invocation{
                  QStringLiteral("cmd.exe"),
                  { QStringLiteral("/D"), QStringLiteral("/S"), QStringLiteral("/C"),
                    QStringLiteral("echo MIDSTREAM-CHILD-DIED 1>&2 & exit /b 7") } }
           << export_process::Invocation{ QStringLiteral("more.com"), {} };
#else
    stages << export_process::Invocation{
                  QStringLiteral("/bin/sh"),
                  { QStringLiteral("-c"), QStringLiteral("echo MIDSTREAM-CHILD-DIED >&2; exit 7") } }
           << export_process::Invocation{ QStringLiteral("/bin/cat"), {} };
#endif
    export_process::StreamingPipeline pipeline;
    ASSERT_TRUE( pipeline.start( stages ) );
    const QByteArray input( 1024 * 1024, 'x' );
    const bool writeOk = pipeline.writeAll( input.constData(), input.size(), 5000 );
    const bool finishOk = writeOk && pipeline.finish( 10000 );
    if( !writeOk ) pipeline.cancel();
    ASSERT_FALSE( finishOk );
    ASSERT_TRUE( pipeline.diagnostics().contains( QStringLiteral("MIDSTREAM-CHILD-DIED") ) );
}

TEST( ExportProcess, PipelineCancellationTerminatesAllStagesWithinBound )
{
    QVector<export_process::Invocation> stages;
#ifdef Q_OS_WIN
    stages << export_process::Invocation{
                  QStringLiteral("cmd.exe"),
                  { QStringLiteral("/D"), QStringLiteral("/S"), QStringLiteral("/C"),
                    QStringLiteral("echo CANCEL-MARKER 1>&2 & more") } }
           << export_process::Invocation{ QStringLiteral("more.com"), {} };
#else
    stages << export_process::Invocation{
                  QStringLiteral("/bin/sh"),
                  { QStringLiteral("-c"), QStringLiteral("echo CANCEL-MARKER >&2; cat") } }
           << export_process::Invocation{ QStringLiteral("/bin/cat"), {} };
#endif
    export_process::StreamingPipeline pipeline;
    ASSERT_TRUE( pipeline.start( stages ) );
    const QByteArray input = QByteArrayLiteral("cancel-data\n");
    ASSERT_TRUE( pipeline.writeAll( input.constData(), input.size() ) );
    QElapsedTimer timer;
    timer.start();
    pipeline.cancel();
    ASSERT_TRUE( timer.elapsed() < 6000 );
    ASSERT_TRUE( pipeline.diagnostics().contains( QStringLiteral("CANCEL-MARKER") ) );
}

/* EXPORT-PIPELINE-OVERLAP-PROFILE-1: with a queue limit, writeAll holds a frame back until the encoder has taken
 * enough of the ones before it. The gated reader is the slow encoder; no row depends on how fast the host is. */
TEST( ExportProcess, QueueLimitHoldsFramesBackAndKeepsTheirOrder )
{
    GatedEncoder encoder;
    ASSERT_TRUE( encoder.start() );
    int calls = 0;
    qint64 mostQueued = 0;
    bool gateOpened = false;
    encoder.pipeline.setQueueLimit( kQueueLimit, [&]() {
        mostQueued = qMax( mostQueued, encoder.pipeline.queuedBytes() );
        QThread::msleep( 20 ); // a known part of the wait, for waitedMs below
        if( ++calls == 3 ) gateOpened = encoder.openGate( "read" );
        return false;
    } );

    QByteArray sent;
    for( int index = 0; index < kFrames; ++index )
    {
        const QByteArray frame = numberedFrame( index );
        ASSERT_TRUE( encoder.pipeline.writeAll( frame.constData(), frame.size() ) );
        sent += frame;
    }
    if( calls < 3 )
        std::cerr << "calls=" << calls << " queued=" << encoder.pipeline.queuedBytes() << " of " << sent.size() << "\n";
    ASSERT_TRUE( calls >= 3 ); // a writer that never waits never asks
    ASSERT_TRUE( gateOpened );
    ASSERT_TRUE( mostQueued > 0 );
    ASSERT_TRUE( mostQueued <= kQueueLimit );

    const export_process::QueueCounters counters = encoder.pipeline.queueCounters();
    ASSERT_TRUE( counters.frames == kFrames );
    ASSERT_TRUE( counters.framesWaited >= 1 );
    ASSERT_TRUE( counters.waitedMs >= 40.0 ); // at least three calls of 20 ms, less the timer's grain
    ASSERT_TRUE( counters.peakQueuedBytes > 0 );
    ASSERT_TRUE( counters.peakQueuedBytes <= kQueueLimit );
    ASSERT_TRUE( counters.limitBytes == kQueueLimit );

    ASSERT_TRUE( encoder.pipeline.finish() );
    QFile out( encoder.path( "out" ) );
    ASSERT_TRUE( out.open( QIODevice::ReadOnly ) );
    ASSERT_TRUE( out.readAll() == sent );
}

TEST( ExportProcess, QueueLimitWaitEndsOnACancel )
{
    GatedEncoder encoder;
    ASSERT_TRUE( encoder.start() );
    encoder.pinFirstLook( 0.0 );
    int calls = 0;
    encoder.pipeline.setQueueLimit( kQueueLimit, [&]() { return ++calls >= 2; } );

    ASSERT_TRUE( encoder.firstRefusedFrame() >= 1 );
    ASSERT_EQ( 2, calls );
    ASSERT_TRUE( encoder.pipeline.queuedBytes() <= kQueueLimit );
    ASSERT_TRUE( encoder.pipeline.queuedBytes() + kFrameBytes > kQueueLimit ); // the refused frame did not fit
    ASSERT_FALSE( encoder.readerEnded() );
    encoder.pipeline.cancel();
    ASSERT_TRUE( encoder.readerEnded( 5000 ) );
}

// Adversary 984a939c A2: the cancel arrives during the wait in which the encoder makes room. The first question opens the
// gate and returns only when the reader has taken a whole frame, so that wait ends at once and with room.
TEST( ExportProcess, QueueLimitCancelWinsOverRoomFromTheSameWait )
{
    GatedEncoder encoder;
    ASSERT_TRUE( encoder.start() );
    encoder.pinFirstLook( 0.0 );
    int calls = 0;
    bool frameTaken = false;
    encoder.pipeline.setQueueLimit( kQueueLimit, [&]() {
        if( ++calls > 1 ) return true;
        QElapsedTimer timer;
        timer.start();
        if( encoder.openGate( "read" ) )
        {
            while( !frameTaken && timer.elapsed() < kHangGuardMs )
            {
                QThread::msleep( 5 );
                frameTaken = QFile( encoder.path( "out" ) ).size() >= 2 * kFrameBytes;
            }
        }
        return false;
    } );

    ASSERT_TRUE( encoder.firstRefusedFrame() >= 1 );
    ASSERT_TRUE( frameTaken );
    ASSERT_EQ( 2, calls );
    encoder.pipeline.cancel();
    ASSERT_TRUE( encoder.readerEnded( 5000 ) );
}

// Adversary f89cfd70 A1: the queue is full when the frame comes, and the first look at the pipe finds that the encoder
// has made room since. The cancel that came before it still wins.
TEST( ExportProcess, QueueLimitCancelWinsOverRoomFoundByTheFirstLook )
{
    GatedEncoder encoder;
    ASSERT_TRUE( encoder.start() );
    bool cancelled = false;
    encoder.pipeline.setQueueLimit( kQueueLimit, [&]() { return cancelled; } );
    int sent = 0;
    while( sent < kFrames && encoder.pipeline.queuedBytes() + kFrameBytes <= kQueueLimit )
    {
        const QByteArray frame = numberedFrame( sent );
        ASSERT_TRUE( encoder.pipeline.writeAll( frame.constData(), frame.size() ) );
        ++sent;
    }
    ASSERT_TRUE( sent >= 2 && sent < kFrames );

    ASSERT_TRUE( encoder.openGate( "read" ) );
    const QString out = encoder.path( "out" );
    QElapsedTimer timer;
    timer.start();
    while( QFile( out ).size() < ( sent - 1 ) * kFrameBytes && timer.elapsed() < kHangGuardMs ) QThread::msleep( 5 );
    ASSERT_TRUE( QFile( out ).size() >= ( sent - 1 ) * kFrameBytes );
    QThread::msleep( 50 ); // for the system to report the write as complete; without it the frame waits and asks anyway
    ASSERT_TRUE( encoder.pipeline.queuedBytes() + kFrameBytes > kQueueLimit ); // nothing has looked at the pipe yet

    cancelled = true;
    const QByteArray late = numberedFrame( sent );
    ASSERT_FALSE( encoder.pipeline.writeAll( late.constData(), late.size() ) );
    ASSERT_TRUE( encoder.pipeline.queueCounters().frames == static_cast<quint64>( sent ) );
    encoder.pipeline.cancel();
    ASSERT_TRUE( encoder.readerEnded( 5000 ) );
}

// Adversary f89cfd70 A2: the first look itself can take long (output that keeps coming), and that is a wait too.
TEST( ExportProcess, QueueCountersCountALongFirstLookAsAWait )
{
    export_process::QueueCounters counters;
    counters.noteWait( 0.02, false ); // the write was already complete: no wait
    ASSERT_TRUE( counters.framesWaited == 0 );
    counters.noteWait( 50.0, false );
    ASSERT_TRUE( counters.framesWaited == 1 );
    ASSERT_NEAR( counters.waitedMs, 50.0, 1e-9 );
    counters.noteWait( 0.5, true );
    ASSERT_TRUE( counters.framesWaited == 2 );
    ASSERT_NEAR( counters.waitedMs, 50.5, 1e-9 );
}

// Adversary b82785d5 A1: the frame fits, but the first look at the pipe is held for 80 ms and the cancel comes 20 ms into
// it. The look is a wait: the cancel wins, and without a cancel the frame goes through and its time is counted.
TEST( ExportProcess, QueueLimitCancelWinsOverASlowFirstLookOfAFrameThatFits )
{
    for( const bool cancel : { true, false } )
    {
        GatedEncoder encoder;
        ASSERT_TRUE( encoder.start() );
        encoder.pinFirstLook( 0.0 );
        bool cancelled = false;
        int asked = 0;
        encoder.pipeline.setQueueLimit( kQueueLimit, [&]() { ++asked; return cancelled; } );
        const QByteArray first = numberedFrame( 0 );
        ASSERT_TRUE( encoder.pipeline.writeAll( first.constData(), first.size() ) );
        ASSERT_EQ( 0, asked );
        ASSERT_TRUE( encoder.pipeline.queueCounters().framesWaited == 0 );

        export_process::StreamingPipelineTestAccess::setFirstLookClock( encoder.pipeline, [&]( const QElapsedTimer &look ) {
            QThread::msleep( 20 );
            cancelled = cancel;
            QThread::msleep( 60 );
            return static_cast<double>( look.nsecsElapsed() ) / 1.0e6;
        } );
        ASSERT_TRUE( encoder.pipeline.queuedBytes() + kFrameBytes <= kQueueLimit ); // the second frame fits
        const QByteArray second = numberedFrame( 1 );
        const bool accepted = encoder.pipeline.writeAll( second.constData(), second.size() );
        const export_process::QueueCounters counters = encoder.pipeline.queueCounters();
        if( accepted == cancel || asked != 1 )
            std::cerr << "cancel=" << cancel << " accepted=" << accepted << " asked=" << asked << "\n";
        ASSERT_TRUE( accepted != cancel );
        ASSERT_EQ( 1, asked );
        ASSERT_TRUE( counters.frames == ( cancel ? 1u : 2u ) );
        ASSERT_TRUE( counters.framesWaited == 1 );
        ASSERT_TRUE( counters.waitedMs >= 40.0 ); // a known part of the 80 ms, less the timer's grain
        encoder.pipeline.cancel();
        ASSERT_TRUE( encoder.readerEnded( 5000 ) );
    }
}

// The same rule over every time that goes into the wait, with the first look's time put in (no sleep): the look on both
// sides of 1 ms, of the 100 ms slice and of the stall limit, against stall limits on both sides of the slice.
TEST( ExportProcess, QueueLimitAsksAndCountsForEveryLengthOfTheFirstLook )
{
    GatedEncoder encoder; // its gate stays shut, so the queue never empties
    ASSERT_TRUE( encoder.start() );
    QByteArray big;
    for( int index = 0; index < 3; ++index ) big += numberedFrame( index );
    ASSERT_TRUE( encoder.pipeline.writeAll( big.constData(), big.size() ) );
    ASSERT_TRUE( encoder.pipeline.queuedBytes() > 0 );
    const QByteArray frame = big.left( 4096 );
    const qint64 room = 64 * kFrameBytes;

    int asked = 0;
    bool cancelled = false;
    // One frame: `limit` room makes it fit, 1 byte does not.
    const auto submit = [&]( double lookMs, qint64 limit, int stallMs, bool cancel ) {
        asked = 0;
        cancelled = false;
        encoder.pipeline.setQueueLimit( limit, [&]() { ++asked; return cancelled; }, stallMs, 0 );
        export_process::StreamingPipelineTestAccess::setFirstLookClock( encoder.pipeline, [&, lookMs, cancel]( const QElapsedTimer & ) {
            cancelled = cancel;
            return lookMs;
        } );
        return encoder.pipeline.writeAll( frame.constData(), frame.size() );
    };

    const double looksMs[] = { 0.0, 0.25, 0.5, 0.75, 0.999, 1.0, 1.001, 1.25, 2.0, 10.0, 50.0, 99.0, 100.0, 101.0,
                               999.0, 1000.0, 1001.0, 119999.0, 120000.0, 120001.0 };
    int points = 0;
    int wrong = 0;
    for( const int stallMs : { 1, 99, 100, 101, 1000, 120000 } )
    {
        for( const double lookMs : looksMs )
        {
            for( const bool cancel : { false, true } )
            {
                // A frame that fits: asked and counted once from 1 ms on, untouched below it, never a stall.
                const bool slow = lookMs >= 1.0;
                bool accepted = submit( lookMs, room, stallMs, cancel );
                export_process::QueueCounters counters = encoder.pipeline.queueCounters();
                const bool fits = accepted == !( slow && cancel ) && asked == ( slow ? 1 : 0 )
                                  && counters.framesWaited == ( slow ? 1u : 0u ) && counters.pipeEmptyFrames == 0
                                  && ( !slow || counters.waitedMs >= lookMs );
                // A frame that does not fit: a cancel wins at the first question, however short the look was.
                bool full = true;
                if( cancel )
                {
                    accepted = submit( lookMs, 1, stallMs, true );
                    counters = encoder.pipeline.queueCounters();
                    full = !accepted && asked == 1 && counters.framesWaited == 1 && counters.waitedMs >= lookMs;
                }
                ++points;
                if( fits && full ) continue;
                if( ++wrong <= 5 )
                    std::cerr << "look=" << lookMs << " stall=" << stallMs << " cancel=" << cancel << " fits=" << fits << " full=" << full << "\n";
            }
        }
    }
    std::cerr << "points=" << points << " wrong=" << wrong << "\n";
    ASSERT_EQ( 0, wrong );
    ASSERT_FALSE( encoder.pipeline.diagnostics().contains( QStringLiteral("no frame was taken") ) );

    // Without a cancel the frame that does not fit ends on the stall limit. The stall is counted in slices, not by the clock,
    // so a long look in which no output came adds nothing to it.
    const QRegularExpression stallLine( QStringLiteral("no frame was taken completely for ([0-9]+) ms") );
    for( const int stallMs : { 1, 99, 100, 101, 150 } )
    {
        for( const double lookMs : { 0.0, 50.0, 120001.0 } )
        {
            ASSERT_FALSE( submit( lookMs, 1, stallMs, false ) );
            ASSERT_TRUE( asked >= 2 ); // before the first slice and after the last
            ASSERT_TRUE( encoder.pipeline.queueCounters().framesWaited == 1 );
            const QRegularExpressionMatch match = stallLine.match( encoder.pipeline.diagnostics() );
            ASSERT_TRUE( match.hasMatch() );
            ASSERT_TRUE( match.captured( 1 ).toInt() >= stallMs ); // the measured time, so never less than the limit
        }
    }
    encoder.pipeline.cancel();
    ASSERT_TRUE( encoder.readerEnded( 5000 ) );
}

// Adversary 688c04f5 A1: output that keeps coming holds the first look of a frame that fits, and the encoder takes no data
// all that time. That is a stall as for any other frame: nothing else would ever end that look. Below the limit the frame
// goes through, at the limit it is refused when the look ends, and two outputs past it the encoder is stopped.
TEST( ExportProcess, QueueLimitCountsAFirstLookHeldByOutputAsNoData )
{
    using export_process::StreamingPipelineTestAccess;
    GatedEncoder encoder;
    ASSERT_TRUE( encoder.start() );
    int slices = 0;
    qint64 now = 0;
    StreamingPipelineTestAccess::setClock( encoder.pipeline, [&]() { return now; } );
    StreamingPipelineTestAccess::setFirstLookClock( encoder.pipeline, [&]( const QElapsedTimer & ) {
        for( int slice = 0; slice < slices; ++slice )
        {
            now += 120; // more than the 100 ms slice
            StreamingPipelineTestAccess::outputCame( encoder.pipeline );
        }
        return 120.0 * slices;
    } );
    encoder.pipeline.setQueueLimit( 64 * kFrameBytes, {}, 300, 0 );
    const QByteArray frame = numberedFrame( 0 );
    const QByteArray big = frame + frame + frame; // more than the system's pipe takes, so the queue stays in use
    // The queue is empty, so there is no data that the encoder could have taken.
    slices = 5;
    ASSERT_TRUE( encoder.pipeline.writeAll( big.constData(), big.size() ) );
    ASSERT_TRUE( encoder.pipeline.queuedBytes() > 0 );

    slices = 2;
    ASSERT_TRUE( encoder.pipeline.writeAll( frame.constData(), frame.size() ) );
    ASSERT_FALSE( encoder.pipeline.diagnostics().contains( QStringLiteral("no frame was taken") ) );
    slices = 3;
    ASSERT_FALSE( encoder.pipeline.writeAll( frame.constData(), frame.size() ) );
    ASSERT_TRUE( encoder.pipeline.diagnostics().contains( QStringLiteral("\nno frame was taken completely for 360 ms\n") ) );
    ASSERT_FALSE( encoder.readerEnded() );
    slices = 5;
    ASSERT_FALSE( encoder.pipeline.writeAll( frame.constData(), frame.size() ) );
    QProcess &front = StreamingPipelineTestAccess::front( encoder.pipeline );
    ASSERT_TRUE( front.state() == QProcess::NotRunning || front.waitForFinished( kHangGuardMs ) );
    encoder.pipeline.cancel();
    ASSERT_TRUE( encoder.readerEnded( 5000 ) );
}

// Adversary a42eecac A1: output that keeps coming cuts the wait into slices that last longer than 100 ms, and the stall
// limit holds for the time that passed, not for the number of slices. The clock is the test's own. Time over 200 ms in one
// slice is a host that slept: it does not count. Data taken in the last slice before the refusal starts the time again.
TEST( ExportProcess, QueueLimitCountsTheMeasuredTimeOfEverySliceHeldByOutput )
{
    using export_process::StreamingPipelineTestAccess;
    const qint64 cap = 200;
    const QByteArray frame = numberedFrame( 0 );
    const QByteArray big = frame + frame + frame; // more than the system's pipe takes, so the queue stays in use
    int points = 0;
    int wrong = 0;
    for( const int limit : { 1000, 120000 } )
    {
        for( const qint64 step : { 99, 100, 101, 150, 200, 201, 60000 } ) // the time between two outputs
        {
            for( const bool dataInLastSlice : { false, true } )
            {
                GatedEncoder encoder; // its gate stays shut
                ASSERT_TRUE( encoder.start() );
                encoder.pinFirstLook( 0.0 );
                encoder.pipeline.setQueueLimit( 64 * kFrameBytes, {}, limit, 0 );
                ASSERT_TRUE( encoder.pipeline.writeAll( big.constData(), big.size() ) );

                qint64 now = 0;
                StreamingPipelineTestAccess::setClock( encoder.pipeline, [&]() { return now; } );
                // One slice as it is counted: it ends at the first output from 100 ms on.
                const qint64 slice = qMin( step < 100 ? 2 * step : step, cap );
                qint64 awake = 0; // since the encoder last took data, without the time in which the host slept
                bool dataTaken = false;
                bool refused = false;
                StreamingPipelineTestAccess::setFirstLookClock( encoder.pipeline, [&]( const QElapsedTimer & ) {
                    for( int output = 0; output < 5000 && !refused; ++output )
                    {
                        if( dataInLastSlice && !dataTaken && awake >= limit )
                        {
                            // 1 ms before the output that would end the wait
                            now += step - 1;
                            emit StreamingPipelineTestAccess::front( encoder.pipeline ).bytesWritten( 0 );
                            dataTaken = true;
                            now += 1;
                            awake = 1;
                        }
                        else
                        {
                            now += step;
                            awake += qMin( step, cap );
                        }
                        StreamingPipelineTestAccess::outputCame( encoder.pipeline );
                        refused = StreamingPipelineTestAccess::waitRefused( encoder.pipeline );
                    }
                    return static_cast<double>( now );
                } );
                const bool accepted = encoder.pipeline.writeAll( frame.constData(), frame.size() );
                // Never before the limit, and at most three slices after it.
                const bool right = refused && !accepted && dataTaken == dataInLastSlice && awake >= limit && awake <= limit + 3 * ( slice + 1 )
                                   && encoder.pipeline.diagnostics().contains( QStringLiteral("\nno frame was taken completely for ") );
                ++points;
                if( !right )
                {
                    ++wrong;
                    std::cerr << "limit=" << limit << " step=" << step << " data=" << dataInLastSlice << " taken=" << dataTaken
                              << " refused=" << refused << " accepted=" << accepted << " awake=" << awake << "\n";
                }
                encoder.pipeline.cancel();
                ASSERT_TRUE( encoder.readerEnded( 5000 ) );
            }
        }
    }
    std::cerr << "points=" << points << " wrong=" << wrong << "\n";
    ASSERT_EQ( 0, wrong );
}

// Adversary 56bb482b A3: the same for an encoder that prints nothing. The clock runs `scale` times as fast as the host's, so
// each 100 ms wait takes `scale` times as long. A slice counts for what it lasted, and for 200 ms at most. The number of
// slices is what is checked: a slow host only makes them longer.
TEST( ExportProcess, QueueLimitCountsTheMeasuredTimeOfEveryQuietSlice )
{
    GatedEncoder encoder; // its gate stays shut
    ASSERT_TRUE( encoder.start() );
    encoder.pinFirstLook( 0.0 );
    const QByteArray frame = numberedFrame( 0 );
    const QByteArray big = frame + frame + frame; // more than the system's pipe takes, so the queue never shrinks
    ASSERT_TRUE( encoder.pipeline.writeAll( big.constData(), big.size() ) );
    struct Point { double scale; int mostSlices; };
    for( const Point point : { Point{ 1.0, 13 }, Point{ 1.5, 8 }, Point{ 2.0, 7 }, Point{ 20.0, 5 } } )
    {
        QElapsedTimer real;
        real.start();
        export_process::StreamingPipelineTestAccess::setClock( encoder.pipeline, [&]() { return static_cast<qint64>( real.elapsed() * point.scale ); } );
        int asked = 0;
        encoder.pipeline.setQueueLimit( 1, [&]() { ++asked; return false; }, 1000, 0 );
        ASSERT_FALSE( encoder.pipeline.writeAll( frame.constData(), frame.size() ) );
        ASSERT_TRUE( encoder.pipeline.diagnostics().contains( QStringLiteral("\nno frame was taken completely for 1") ) );
        const int slices = asked - 1; // asked before the first slice and after each one
        if( slices < 5 || slices > point.mostSlices ) std::cerr << "scale=" << point.scale << " slices=" << slices << "\n";
        ASSERT_TRUE( slices >= 5 ); // 1000 ms at 200 ms a slice
        ASSERT_TRUE( slices <= point.mostSlices );
    }
    encoder.pipeline.cancel();
    ASSERT_TRUE( encoder.readerEnded( 5000 ) );
}

// Adversary 56bb482b A4: the first look finds room at once, and the stop question after it takes 5 ms. The encoder did not
// hold that frame up.
TEST( ExportProcess, QueueLimitDoesNotCountTheQuestionAfterRoomAsAWait )
{
    using export_process::StreamingPipelineTestAccess;
    GatedEncoder encoder;
    ASSERT_TRUE( encoder.start() );
    encoder.pinFirstLook( 0.0 );
    int asked = 0;
    encoder.pipeline.setQueueLimit( kQueueLimit, [&]() { ++asked; QThread::msleep( 5 ); return false; } );
    const QByteArray frame = numberedFrame( 0 );
    int sent = 0;
    while( sent < kFrames && encoder.pipeline.queuedBytes() + kFrameBytes <= kQueueLimit )
    {
        ASSERT_TRUE( encoder.pipeline.writeAll( frame.constData(), frame.size() ) );
        ++sent;
    }
    ASSERT_TRUE( sent >= 2 && sent < kFrames );
    ASSERT_EQ( 0, asked );

    bool gateOpened = false;
    StreamingPipelineTestAccess::setFirstLookClock( encoder.pipeline, [&]( const QElapsedTimer & ) {
        gateOpened = encoder.openGate( "read" );
        QElapsedTimer guard;
        guard.start();
        while( encoder.pipeline.queuedBytes() + kFrameBytes > kQueueLimit && guard.elapsed() < kHangGuardMs )
            StreamingPipelineTestAccess::front( encoder.pipeline ).waitForBytesWritten( 100 );
        return 0.25;
    } );
    ASSERT_TRUE( encoder.pipeline.writeAll( frame.constData(), frame.size() ) );
    ASSERT_TRUE( gateOpened );
    ASSERT_EQ( 1, asked );
    const export_process::QueueCounters counters = encoder.pipeline.queueCounters();
    if( counters.framesWaited != 0 ) std::cerr << "framesWaited=" << counters.framesWaited << " waitedMs=" << counters.waitedMs << "\n";
    ASSERT_TRUE( counters.framesWaited == 0 );
    encoder.pipeline.cancel();
    ASSERT_TRUE( encoder.readerEnded( 5000 ) );
}

// Adversary a42eecac A3: with an empty queue there is nothing that the encoder could hold up, so a long first look (this
// process was paused) is no wait for it. The stop question is asked all the same.
TEST( ExportProcess, QueueLimitCountsNoWaitWhileNothingIsQueued )
{
    using export_process::StreamingPipelineTestAccess;
    const QByteArray frame = numberedFrame( 0 );
    for( const bool queued : { false, true } )
    {
        for( const bool cancel : { true, false } )
        {
            GatedEncoder encoder;
            ASSERT_TRUE( encoder.start() );
            encoder.pinFirstLook( 0.0 );
            bool cancelled = false;
            int asked = 0;
            encoder.pipeline.setQueueLimit( kQueueLimit, [&]() { ++asked; return cancelled; } );
            if( queued )
            {
                ASSERT_TRUE( encoder.pipeline.writeAll( frame.constData(), frame.size() ) );
            }
            ASSERT_TRUE( ( encoder.pipeline.queuedBytes() > 0 ) == queued );
            StreamingPipelineTestAccess::setFirstLookClock( encoder.pipeline, [&]( const QElapsedTimer & ) {
                cancelled = cancel;
                return 80.0;
            } );
            const bool accepted = encoder.pipeline.writeAll( frame.constData(), frame.size() );
            const export_process::QueueCounters counters = encoder.pipeline.queueCounters();
            if( counters.framesWaited != ( queued ? 1u : 0u ) )
                std::cerr << "queued=" << queued << " cancel=" << cancel << " framesWaited=" << counters.framesWaited << " waitedMs=" << counters.waitedMs << "\n";
            ASSERT_TRUE( accepted != cancel );
            ASSERT_EQ( 1, asked );
            ASSERT_TRUE( counters.framesWaited == ( queued ? 1u : 0u ) );
            if( queued ) ASSERT_TRUE( counters.waitedMs >= 80.0 );
            encoder.pipeline.cancel();
            ASSERT_TRUE( encoder.readerEnded( 5000 ) );
        }
    }

    // The same with every length of the look; nothing is written, so the queue stays empty.
    GatedEncoder encoder;
    ASSERT_TRUE( encoder.start() );
    int wrong = 0;
    for( const double lookMs : { 0.0, 0.5, 0.999, 1.0, 1.001, 10.0, 99.0, 100.0, 101.0, 1000.0, 119999.0, 120000.0, 120001.0 } )
    {
        for( const bool cancel : { true, false } )
        {
            bool cancelled = false;
            int asked = 0;
            encoder.pipeline.setQueueLimit( kQueueLimit, [&]() { ++asked; return cancelled; } );
            StreamingPipelineTestAccess::setFirstLookClock( encoder.pipeline, [&]( const QElapsedTimer & ) {
                cancelled = cancel;
                return lookMs;
            } );
            const bool slow = lookMs >= 1.0;
            const bool accepted = StreamingPipelineTestAccess::waitForRoom( encoder.pipeline, kFrameBytes );
            const export_process::QueueCounters counters = encoder.pipeline.queueCounters();
            if( accepted == !( slow && cancel ) && asked == ( slow ? 1 : 0 ) && counters.framesWaited == 0 ) continue;
            ++wrong;
            std::cerr << "look=" << lookMs << " cancel=" << cancel << " accepted=" << accepted << " asked=" << asked << " framesWaited=" << counters.framesWaited << "\n";
        }
    }
    ASSERT_EQ( 0, wrong );
    encoder.pipeline.cancel();
    ASSERT_TRUE( encoder.readerEnded( 5000 ) );
}

// Adversary 688c04f5 A2 and 56bb482b A1: the encoder takes a frame in the last slice of the stall limit, and output comes
// before Qt has noted that write: on one channel, or on both in the same poll with a pause of this process between them. The
// encoder did take data: it is not stopped, and the stall time starts again.
TEST( ExportProcess, QueueLimitProgressInTheLastSliceIsNoStall )
{
    using export_process::StreamingPipelineTestAccess;
    for( const int outputs : { 1, 2 } )
    {
        GatedEncoder encoder;
        ASSERT_TRUE( encoder.start() );
        encoder.pinFirstLook( 0.0 );
        encoder.pipeline.setQueueLimit( kQueueLimit, {}, 1000, 0 );
        const QByteArray frame = numberedFrame( 0 );
        int sent = 0;
        while( sent < kFrames && encoder.pipeline.queuedBytes() + kFrameBytes <= kQueueLimit )
        {
            ASSERT_TRUE( encoder.pipeline.writeAll( frame.constData(), frame.size() ) );
            ++sent;
        }
        ASSERT_TRUE( sent >= 2 && sent < kFrames );

        bool gateOpened = false;
        bool dataTaken = false;
        bool noted = false;
        int looks = 0;
        StreamingPipelineTestAccess::setFirstLookClock( encoder.pipeline, [&]( const QElapsedTimer & ) {
            if( ++looks > 1 ) return 0.0;
            QElapsedTimer guard;
            guard.start();
            gateOpened = encoder.openGate( "read" );
            while( !dataTaken && guard.elapsed() < kHangGuardMs )
            {
                QThread::msleep( 120 ); // more than the 100 ms slice
                dataTaken = QFile( encoder.path( "out" ) ).size() > 0;
            }
            StreamingPipelineTestAccess::setStalledMs( encoder.pipeline, 900 );
            for( int output = 0; output < outputs; ++output )
            {
                if( output > 0 ) QThread::msleep( 120 );
                StreamingPipelineTestAccess::outputCame( encoder.pipeline );
            }
            // Qt looks at the writer again before it hands out more output
            while( !noted && guard.elapsed() < kHangGuardMs && StreamingPipelineTestAccess::front( encoder.pipeline ).state() == QProcess::Running )
                noted = StreamingPipelineTestAccess::front( encoder.pipeline ).waitForBytesWritten( 100 );
            return 0.0;
        } );
        const bool accepted = encoder.pipeline.writeAll( frame.constData(), frame.size() );
        if( !accepted ) std::cerr << "outputs=" << outputs << " noted=" << noted << "\n";
        ASSERT_TRUE( gateOpened );
        ASSERT_TRUE( dataTaken );
        ASSERT_TRUE( accepted );
        ASSERT_TRUE( noted );
        ASSERT_FALSE( encoder.pipeline.diagnostics().contains( QStringLiteral("no frame was taken") ) );
        ASSERT_TRUE( encoder.pipeline.finish() );
        ASSERT_TRUE( QFile( encoder.path( "out" ) ).size() == ( sent + 1 ) * kFrameBytes );
    }
}

// The same race over the time already counted and the time before each of the two outputs of one poll: after those two the
// encoder still runs, whatever the times are, because Qt has not looked at its writer in between. The third output comes after
// such a look, so without progress it ends the encoder.
TEST( ExportProcess, QueueLimitTwoOutputsOfOnePollNeverEndTheEncoder )
{
    using export_process::StreamingPipelineTestAccess;
    qint64 now = 0;
    GatedEncoder encoder; // its gate stays shut
    ASSERT_TRUE( encoder.start() );
    ASSERT_TRUE( encoder.fillPipe() );
    const QByteArray frame( 4096, 'x' );
    ASSERT_TRUE( encoder.pipeline.writeAll( frame.constData(), frame.size() ) );
    encoder.pipeline.setQueueLimit( 64 * kFrameBytes, {}, 1000, 0 );
    StreamingPipelineTestAccess::setClock( encoder.pipeline, [&]() { return now; } );

    const qint64 gaps[] = { 0, 1, 99, 100, 101, 199, 200, 201, 60000 };
    int points = 0;
    for( const qint64 counted : { 0, 799, 800, 899, 900, 950, 999 } )
    {
        for( const qint64 firstGap : gaps )
        {
            for( const qint64 secondGap : gaps )
            {
                bool refused = false;
                StreamingPipelineTestAccess::setFirstLookClock( encoder.pipeline, [&]( const QElapsedTimer & ) {
                    StreamingPipelineTestAccess::setStalledMs( encoder.pipeline, counted );
                    now += firstGap;
                    StreamingPipelineTestAccess::outputCame( encoder.pipeline );
                    now += secondGap;
                    StreamingPipelineTestAccess::outputCame( encoder.pipeline );
                    refused = StreamingPipelineTestAccess::waitRefused( encoder.pipeline );
                    emit StreamingPipelineTestAccess::front( encoder.pipeline ).bytesWritten( 0 ); // the write that had completed before
                    return 1.0;
                } );
                const bool accepted = StreamingPipelineTestAccess::waitForRoom( encoder.pipeline, 1 );
                ++points;
                if( refused || !accepted )
                    std::cerr << "point=" << points << " counted=" << counted << " gaps=" << firstGap << "," << secondGap << " refused=" << refused << "\n";
                ASSERT_FALSE( refused );
                ASSERT_TRUE( accepted );
            }
        }
    }
    std::cerr << "points=" << points << "\n";

    bool refusedBySecond = false;
    bool refusedByThird = false;
    StreamingPipelineTestAccess::setFirstLookClock( encoder.pipeline, [&]( const QElapsedTimer & ) {
        StreamingPipelineTestAccess::setStalledMs( encoder.pipeline, 900 );
        for( int output = 1; output <= 3; ++output )
        {
            now += 100;
            StreamingPipelineTestAccess::outputCame( encoder.pipeline );
            ( output < 3 ? refusedBySecond : refusedByThird ) = StreamingPipelineTestAccess::waitRefused( encoder.pipeline );
        }
        return 1.0;
    } );
    ASSERT_FALSE( StreamingPipelineTestAccess::waitForRoom( encoder.pipeline, 1 ) );
    ASSERT_FALSE( refusedBySecond );
    ASSERT_TRUE( refusedByThird );
    QProcess &front = StreamingPipelineTestAccess::front( encoder.pipeline );
    ASSERT_TRUE( front.state() == QProcess::NotRunning || front.waitForFinished( kHangGuardMs ) );
    ASSERT_TRUE( encoder.stopReader() );
}

// Key of PR 1176, B2: 3840x2160 RGB48, one frame every 10 s, and an encoder that takes the first one at 256 KiB/s. Qt tells of
// a write only when all of it is taken, after 189.8 s here, and the fifth frame waits from 40 s on. With the limits that the
// product sets it goes through, and an encoder that takes nothing is still ended.
TEST( ExportProcess, QueueLimitLetsASlowEncoderFinishALargeFrame )
{
    using export_process::StreamingPipelineTestAccess;
    const QByteArray frame( 3840 * 2160 * 6, 'x' );
    const qint64 firstFrameTakenMs = 189844; // 49,766,400 bytes at 256 KiB/s
    const qint64 limitMs = 120000 + 379688;  // and at 128 KiB/s
    for( const bool reads : { true, false } )
    {
        qint64 now = 0;
        GatedEncoder encoder;
        ASSERT_TRUE( encoder.start() );
        encoder.pinFirstLook( 0.0 );
        StreamingPipelineTestAccess::setClock( encoder.pipeline, [&]() { return now; } );
        encoder.pipeline.setQueueLimit( 4 * static_cast<qint64>( frame.size() ) );
        for( int index = 0; index < 4; ++index )
        {
            ASSERT_TRUE( encoder.pipeline.writeAll( frame.constData(), frame.size() ) );
            now += 10000;
        }

        bool refused = false;
        bool taken = false;
        int looks = 0;
        StreamingPipelineTestAccess::setFirstLookClock( encoder.pipeline, [&]( const QElapsedTimer & ) {
            if( ++looks > 1 ) return 0.0;
            while( !refused && now < ( reads ? firstFrameTakenMs : 1000000 ) )
            {
                now += 200;
                StreamingPipelineTestAccess::outputCame( encoder.pipeline );
                refused = StreamingPipelineTestAccess::waitRefused( encoder.pipeline );
            }
            if( !reads || refused || !encoder.openGate( "read" ) ) return 0.0;
            QElapsedTimer guard;
            guard.start();
            while( !taken && guard.elapsed() < kHangGuardMs )
                taken = StreamingPipelineTestAccess::front( encoder.pipeline ).waitForBytesWritten( 100 );
            return 0.0;
        } );
        const bool accepted = encoder.pipeline.writeAll( frame.constData(), frame.size() );
        if( accepted != reads ) std::cerr << "reads=" << reads << " refused at " << now << " ms: " << encoder.pipeline.diagnostics().toStdString() << "\n";
        ASSERT_TRUE( accepted == reads );
        ASSERT_TRUE( taken == reads );
        ASSERT_TRUE( refused != reads );
        const qint64 waitedMs = now - 40000;
        if( !reads && ( waitedMs < limitMs || waitedMs > limitMs + 600 ) ) std::cerr << "ended after " << waitedMs << " ms\n";
        ASSERT_TRUE( reads || ( waitedMs >= limitMs && waitedMs <= limitMs + 600 ) ); // at most three slices late
        ASSERT_TRUE( encoder.pipeline.diagnostics().contains( QStringLiteral("\nno frame was taken completely for ") ) != reads );
        ASSERT_TRUE( encoder.stopReader() );
    }
}

// The limit itself, on both sides of it to the millisecond: the time given to setQueueLimit plus the largest queued write at
// 128 KiB/s, rounded up. The extra times are worked out by hand.
TEST( ExportProcess, QueueLimitStallLimitGrowsWithTheQueuedFrame )
{
    using export_process::StreamingPipelineTestAccess;
    struct Size { qint64 bytes; qint64 extraMs; };
    const qint64 room = qint64( 1 ) << 40;
    const QRegularExpression stallLine( QStringLiteral("\nno frame was taken completely for ([0-9]+) ms\n$") );
    int points = 0;
    int wrong = 0;
    for( const Size size : { Size{ 1, 1 }, Size{ 4096, 32 }, Size{ 65536, 500 }, Size{ 131071, 1000 }, Size{ 131072, 1000 }, Size{ 131073, 1001 },
                             Size{ 1048576, 8000 }, Size{ 12441600, 94922 }, Size{ 49766400, 379688 } } )
    {
        GatedEncoder encoder; // its gate stays shut
        ASSERT_TRUE( encoder.start() );
        ASSERT_TRUE( encoder.fillPipe() );
        ASSERT_TRUE( encoder.pipeline.writeAll( QByteArray( static_cast<int>( size.bytes ), 'x' ).constData(), size.bytes ) );
        qint64 stalled = 0;
        StreamingPipelineTestAccess::setFirstLookClock( encoder.pipeline, [&]( const QElapsedTimer & ) {
            StreamingPipelineTestAccess::setStalledMs( encoder.pipeline, stalled );
            return 1.0;
        } );
        for( const int given : { 1, 1000, 120000 } )
        {
            for( const bool extra : { true, false } )
            {
                const qint64 limit = given + ( extra ? size.extraMs : 0 );
                for( const qint64 counted : { qint64( 0 ), limit / 2, limit - 1, limit, limit + 1, 2 * limit } )
                {
                    stalled = counted;
                    if( extra ) encoder.pipeline.setQueueLimit( room, {}, given );
                    else encoder.pipeline.setQueueLimit( room, {}, given, 0 );
                    const bool accepted = StreamingPipelineTestAccess::waitForRoom( encoder.pipeline, 1 );
                    const QString said = stallLine.match( encoder.pipeline.diagnostics() ).captured( 1 );
                    ++points;
                    if( accepted == ( counted < limit ) && ( accepted || said == QString::number( counted ) ) ) continue;
                    if( ++wrong <= 5 )
                        std::cerr << "bytes=" << size.bytes << " given=" << given << " extra=" << extra << " counted=" << counted << " accepted=" << accepted << "\n";
                }
            }
        }
        // A frame that does not fit, 1 ms before the limit: one short slice, then the refusal.
        stalled = 120000 + size.extraMs - 1;
        encoder.pipeline.setQueueLimit( 1 );
        const bool accepted = StreamingPipelineTestAccess::waitForRoom( encoder.pipeline, 1 );
        const qint64 said = stallLine.match( encoder.pipeline.diagnostics() ).captured( 1 ).toLongLong();
        ++points;
        if( accepted || said <= stalled || said > stalled + 200 )
        {
            ++wrong;
            std::cerr << "bytes=" << size.bytes << " full: accepted=" << accepted << " said=" << said << "\n";
        }
        ASSERT_TRUE( encoder.stopReader() );
    }
    std::cerr << "points=" << points << " wrong=" << wrong << "\n";
    ASSERT_EQ( 0, wrong );
}

// Only writes that are still queued count, each with its full size until all of it is taken (Unix reports parts, and those do
// not start the stall time again, so the time of the whole write is what the encoder gets). Checked after every report against
// the sizes themselves, at 1000 bytes a second: one byte is one ms.
TEST( ExportProcess, QueueLimitStallLimitForgetsWhatTheEncoderTook )
{
    using export_process::StreamingPipelineTestAccess;
    GatedEncoder encoder; // its gate stays shut
    ASSERT_TRUE( encoder.start() );
    ASSERT_TRUE( encoder.fillPipe() );
    qint64 stalled = 0;
    StreamingPipelineTestAccess::setFirstLookClock( encoder.pipeline, [&]( const QElapsedTimer & ) {
        StreamingPipelineTestAccess::setStalledMs( encoder.pipeline, stalled );
        return 1.0;
    } );
    const QByteArray bytes( 1000, 'x' );
    const qint64 sizes[] = { 300, 100, 200, 250 };
    const qint64 total = 850;
    int points = 0;
    int wrong = 0;
    for( const qint64 step : { 1, 50, 100, 299, 301, 400, 850 } )
    {
        encoder.pipeline.setQueueLimit( 0 );
        for( const qint64 size : sizes ) ASSERT_TRUE( encoder.pipeline.writeAll( bytes.constData(), size ) );
        encoder.pipeline.setQueueLimit( 64 * kFrameBytes, {}, 1000, 1000 );
        for( qint64 taken = 0;; )
        {
            qint64 largest = 0;
            qint64 end = 0;
            for( const qint64 size : sizes )
            {
                end += size;
                if( end > taken ) largest = qMax( largest, size );
            }
            for( const bool atLimit : { false, true } )
            {
                stalled = 1000 + largest - ( atLimit ? 0 : 1 );
                ++points;
                if( StreamingPipelineTestAccess::waitForRoom( encoder.pipeline, 1 ) != atLimit ) continue;
                if( ++wrong <= 5 ) std::cerr << "step=" << step << " taken=" << taken << " largest=" << largest << " atLimit=" << atLimit << "\n";
            }
            if( taken == total ) break;
            const qint64 part = qMin( step, total - taken );
            emit StreamingPipelineTestAccess::front( encoder.pipeline ).bytesWritten( part );
            taken += part;
        }
    }
    std::cerr << "points=" << points << " wrong=" << wrong << "\n";
    ASSERT_EQ( 0, wrong );
    ASSERT_TRUE( encoder.stopReader() );
}

// Key of PR 1176, B3: the wait ends when the queue is seen to have room. The stop question that is asked after that look is no
// part of it, however long it takes and at whichever look the room came; a question before it is. The clock is the test's own:
// the first look takes 0.25 ms and the encoder makes room 25 ms later.
TEST( ExportProcess, QueueLimitCountsTheWaitUntilRoomWasSeen )
{
    using export_process::StreamingPipelineTestAccess;
    const QByteArray frame = numberedFrame( 0 );
    int points = 0;
    int wrong = 0;
    for( const int gateAt : { 1, 3 } ) // the question at which the encoder starts to read
    {
        for( const int beforeMs : { 0, 40 } )
        {
            for( const int afterMs : { 0, 1, 25, 10000 } )
            {
                qint64 now = 0;
                int asked = 0;
                bool gateOpened = false;
                bool noted = false;
                GatedEncoder encoder;
                ASSERT_TRUE( encoder.start() );
                encoder.pinFirstLook( 0.25 );
                QProcess &front = StreamingPipelineTestAccess::front( encoder.pipeline );
                const auto hasRoom = [&]() { return encoder.pipeline.queuedBytes() + kFrameBytes <= kQueueLimit; };
                encoder.pipeline.setQueueLimit( kQueueLimit, [&]() {
                    ++asked;
                    now += hasRoom() ? afterMs : beforeMs;
                    if( asked == gateAt ) gateOpened = encoder.openGate( "read" );
                    return false;
                } );
                while( true )
                {
                    while( front.waitForBytesWritten( 100 ) ) {} // until nothing more is taken, so the first look finds no room
                    if( !hasRoom() ) break;
                    ASSERT_TRUE( encoder.pipeline.writeAll( frame.constData(), frame.size() ) );
                }
                ASSERT_EQ( 0, asked );
                StreamingPipelineTestAccess::setClock( encoder.pipeline, [&]() { return now; } );
                QObject::connect( &front, &QProcess::bytesWritten, [&]( qint64 ) {
                    if( !noted ) now += 25;
                    noted = true;
                } );

                ASSERT_TRUE( encoder.pipeline.writeAll( frame.constData(), frame.size() ) );
                ASSERT_TRUE( gateOpened );
                ASSERT_TRUE( noted );
                ASSERT_TRUE( asked > gateAt );
                const export_process::QueueCounters counters = encoder.pipeline.queueCounters();
                const double expected = 0.25 + 25.0 + beforeMs * ( asked - 1 );
                ++points;
                if( counters.framesWaited != 1 || qAbs( counters.waitedMs - expected ) > 1e-6 )
                {
                    ++wrong;
                    std::cerr << "gateAt=" << gateAt << " before=" << beforeMs << " after=" << afterMs << " asked=" << asked
                              << " waitedMs=" << counters.waitedMs << " expected=" << expected << "\n";
                }
                ASSERT_TRUE( encoder.pipeline.finish() );
            }
        }
    }
    std::cerr << "points=" << points << " wrong=" << wrong << "\n";
    ASSERT_EQ( 0, wrong );
}

// Adversary e7082ba5 A2: Unix reports each part of a write that the encoder took. A part is not a frame: only a write that is
// taken completely starts the stall time again. Two writes of 1 MiB are queued (8 s each at 128 KiB/s), output comes every
// 200 ms and a part after every `every` outputs. The refusal is checked against the time since the last complete write.
TEST( ExportProcess, QueueLimitPartsOfAFrameAreNoProgress )
{
    using export_process::StreamingPipelineTestAccess;
    const QByteArray frame = numberedFrame( 0 );
    const qint64 step = 200;
    int points = 0;
    int wrong = 0;
    for( const int given : { 1000, 120000 } )
    {
        for( const qint64 part : { qint64( 1 ), qint64( 4096 ), kFrameBytes - 1, kFrameBytes, kFrameBytes + 1 } )
        {
            for( const int every : { 1, 44, 49, 595 } ) // 45 outputs reach the shorter limit; 595 are the 119 s of the finding
            {
                GatedEncoder encoder; // its gate stays shut
                ASSERT_TRUE( encoder.start() );
                ASSERT_TRUE( encoder.fillPipe() );
                for( int write = 0; write < 2; ++write ) ASSERT_TRUE( encoder.pipeline.writeAll( frame.constData(), frame.size() ) );
                qint64 now = 0;
                qint64 taken = 0;
                qint64 since = 0; // since the last write was taken completely
                bool refused = false;
                StreamingPipelineTestAccess::setClock( encoder.pipeline, [&]() { return now; } );
                StreamingPipelineTestAccess::setFirstLookClock( encoder.pipeline, [&]( const QElapsedTimer & ) {
                    for( int output = 1; output <= 20000 && !refused; ++output )
                    {
                        now += step;
                        since += step;
                        const qint64 bytes = output % every ? 0 : qMin( part, 2 * kFrameBytes - taken );
                        if( bytes > 0 )
                        {
                            emit StreamingPipelineTestAccess::front( encoder.pipeline ).bytesWritten( bytes );
                            if( ( taken + bytes ) / kFrameBytes > taken / kFrameBytes ) since = 0;
                            taken += bytes;
                        }
                        StreamingPipelineTestAccess::outputCame( encoder.pipeline );
                        refused = StreamingPipelineTestAccess::waitRefused( encoder.pipeline );
                    }
                    return 1.0;
                } );
                encoder.pipeline.setQueueLimit( 64 * kFrameBytes, {}, given );
                const bool accepted = StreamingPipelineTestAccess::waitForRoom( encoder.pipeline, 1 );
                const qint64 limit = given + ( taken < 2 * kFrameBytes ? 8000 : 0 );
                ++points;
                if( !refused || accepted || since < limit || since > limit + 3 * step )
                {
                    ++wrong;
                    std::cerr << "given=" << given << " part=" << part << " every=" << every << " taken=" << taken << " refused=" << refused
                              << " since=" << since << " limit=" << limit << "\n";
                }
                ASSERT_TRUE( encoder.stopReader() );
            }
        }
    }
    std::cerr << "points=" << points << " wrong=" << wrong << "\n";
    ASSERT_EQ( 0, wrong );
}

// The same for an encoder that prints nothing: 4096 bytes before every slice of the wait, and the frame does not fit.
TEST( ExportProcess, QueueLimitPartsOfAFrameAreNoProgressInAQuietWait )
{
    using export_process::StreamingPipelineTestAccess;
    GatedEncoder encoder; // its gate stays shut
    ASSERT_TRUE( encoder.start() );
    ASSERT_TRUE( encoder.fillPipe() );
    encoder.pinFirstLook( 0.0 );
    const QByteArray frame = numberedFrame( 0 );
    ASSERT_TRUE( encoder.pipeline.writeAll( frame.constData(), frame.size() ) );
    int asked = 0;
    encoder.pipeline.setQueueLimit( 1, [&]() {
        if( ++asked > 200 ) return true; // no stall was seen
        emit StreamingPipelineTestAccess::front( encoder.pipeline ).bytesWritten( 4096 );
        return false;
    }, 1000, 0 );
    ASSERT_FALSE( encoder.pipeline.writeAll( frame.constData(), frame.size() ) );
    if( asked > 200 ) std::cerr << "asked=" << asked << "\n";
    ASSERT_TRUE( asked <= 200 );
    ASSERT_TRUE( encoder.pipeline.diagnostics().contains( QStringLiteral("\nno frame was taken completely for ") ) );
    ASSERT_TRUE( encoder.stopReader() );
}

// Adversary e7082ba5 A3: this process can be paused between any two statements of the wait. A pause of 250 ms is put in front
// of each reading of the clock in turn, up to the one that sees the room. All of them are a part of the wait, whichever two
// readings they lie between; only the pause before the first reading is in front of the wait.
TEST( ExportProcess, QueueLimitCountsAPauseAnywhereInTheWait )
{
    using export_process::StreamingPipelineTestAccess;
    const QByteArray frame = numberedFrame( 0 );
    int points = 0;
    int wrong = 0;
    for( int pauseAt = 1; pauseAt <= 12; ++pauseAt )
    {
        qint64 now = 0;
        qint64 startedAt = 0;
        int readings = 0;
        int asked = 0;
        bool noted = false;
        GatedEncoder encoder;
        ASSERT_TRUE( encoder.start() );
        QProcess &front = StreamingPipelineTestAccess::front( encoder.pipeline );
        const auto hasRoom = [&]() { return encoder.pipeline.queuedBytes() + kFrameBytes <= kQueueLimit; };
        encoder.pipeline.setQueueLimit( kQueueLimit, [&]() {
            if( ++asked == 4 && !encoder.openGate( "read" ) ) return true;
            return false;
        } );
        encoder.pinFirstLook( 0.0 ); // no question while the queue is filled
        while( true )
        {
            while( front.waitForBytesWritten( 100 ) ) {} // until nothing more is taken, so the first look finds no room
            if( !hasRoom() ) break;
            ASSERT_TRUE( encoder.pipeline.writeAll( frame.constData(), frame.size() ) );
        }
        ASSERT_EQ( 0, asked );
        StreamingPipelineTestAccess::setFirstLookClock( encoder.pipeline, {} );
        QObject::connect( &front, &QProcess::bytesWritten, [&]( qint64 ) { noted = true; } );
        StreamingPipelineTestAccess::setClock( encoder.pipeline, [&]() {
            ++readings;
            if( !noted ) now += readings == pauseAt ? 251 : 1;
            if( readings == 1 ) startedAt = now;
            return now;
        } );
        const double before = encoder.pipeline.queueCounters().waitedMs;
        ASSERT_TRUE( encoder.pipeline.writeAll( frame.constData(), frame.size() ) );
        ASSERT_TRUE( noted );
        ASSERT_TRUE( readings > pauseAt );
        const double waitedMs = encoder.pipeline.queueCounters().waitedMs - before;
        const double expected = static_cast<double>( now - startedAt );
        ++points;
        if( qAbs( waitedMs - expected ) > 1e-6 )
        {
            ++wrong;
            std::cerr << "pauseAt=" << pauseAt << " readings=" << readings << " waitedMs=" << waitedMs << " expected=" << expected << "\n";
        }
        ASSERT_TRUE( encoder.pipeline.finish() );
    }
    std::cerr << "points=" << points << " wrong=" << wrong << "\n";
    ASSERT_EQ( 0, wrong );
}

// Adversary 984a939c A3: the encoder closes its input and goes on running.
TEST( ExportProcess, QueueLimitFailsTheFrameWhoseEncoderClosedItsInput )
{
    GatedEncoder encoder;
    ASSERT_TRUE( encoder.start() );
    bool gateOpened = false;
    encoder.pipeline.setQueueLimit( kQueueLimit, [&]() {
        if( !gateOpened ) gateOpened = encoder.openGate( "close" );
        return false;
    } );

    ASSERT_TRUE( encoder.firstRefusedFrame() >= 1 );
    ASSERT_TRUE( gateOpened );
    ASSERT_FALSE( encoder.readerEnded() );
    ASSERT_FALSE( encoder.pipeline.diagnostics().contains( QStringLiteral("no frame was taken") ) );
    const QByteArray later = numberedFrame( kFrames );
    ASSERT_FALSE( encoder.pipeline.writeAll( later.constData(), later.size() ) );
    encoder.pipeline.cancel();
    ASSERT_TRUE( encoder.readerEnded( 5000 ) );
}

// Adversary 984a939c A4: QProcess goes on waiting past its time for as long as the process has output to read. The
// reader writes without a pause for 10 s and then ends, so a wait that cannot see the stall reports no stall line.
TEST( ExportProcess, QueueLimitSeesAStallBehindEndlessDiagnostics )
{
    GatedEncoder encoder;
    ASSERT_TRUE( encoder.start() );
    bool gateOpened = false;
    encoder.pipeline.setQueueLimit( kQueueLimit, [&]() {
        if( !gateOpened ) gateOpened = encoder.openGate( "noise" );
        return false;
    }, 1000, 0 );

    ASSERT_TRUE( encoder.firstRefusedFrame() >= 1 );
    ASSERT_TRUE( gateOpened );
    encoder.pipeline.cancel();
    ASSERT_TRUE( encoder.pipeline.diagnostics().contains( QStringLiteral("still busy") ) );
    ASSERT_TRUE( encoder.pipeline.diagnostics().contains( QStringLiteral("\nno frame was taken completely for ") ) );
    ASSERT_TRUE( encoder.readerEnded( 5000 ) );
}

TEST( ExportProcess, QueueLimitReportsAnEncoderThatStopsReading )
{
    GatedEncoder encoder;
    ASSERT_TRUE( encoder.start() );
    encoder.pipeline.setQueueLimit( kQueueLimit, {}, 1000, 0 );

    ASSERT_TRUE( encoder.firstRefusedFrame() >= 1 );
    const QRegularExpression stallLine( QStringLiteral("(^|\\n)no frame was taken completely for [0-9]{4,} ms\\n") );
    ASSERT_TRUE( encoder.pipeline.diagnostics().contains( stallLine ) );
    encoder.pipeline.cancel();
    ASSERT_TRUE( encoder.readerEnded( 5000 ) );
}

TEST( ExportProcess, QueueLimitFailsTheFrameWhoseEncoderDied )
{
    GatedEncoder encoder;
    ASSERT_TRUE( encoder.start() );
    int calls = 0;
    bool gateOpened = false;
    encoder.pipeline.setQueueLimit( kQueueLimit, [&]() {
        if( ++calls == 1 ) gateOpened = encoder.openGate( "die" );
        return false;
    } );

    ASSERT_TRUE( encoder.firstRefusedFrame() >= 1 );
    ASSERT_TRUE( gateOpened );
    const QByteArray later = numberedFrame( kFrames );
    for( int index = 0; index < 3; ++index )
        ASSERT_FALSE( encoder.pipeline.writeAll( later.constData(), later.size() ) );
    ASSERT_FALSE( encoder.pipeline.finish() );
    ASSERT_TRUE( encoder.readerEnded( 5000 ) );
}
