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

    // Renamed into place, so the reader never sees a gate without its text.
    bool openGate( const QByteArray &order )
    {
        QFile gate( path( "gate.new" ) );
        if( !gate.open( QIODevice::WriteOnly ) || gate.write( order ) != order.size() ) return false;
        gate.close();
        return gate.rename( path( "gate" ) );
    }

    // The reader holds the lock for as long as it runs.
    bool readerEnded() const
    {
        QLockFile probe( path( "alive.lock" ) );
        probe.setStaleLockTime( 0 );
        return probe.tryLock( 0 );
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
    int calls = 0;
    encoder.pipeline.setQueueLimit( kQueueLimit, [&]() { return ++calls >= 2; } );

    ASSERT_TRUE( encoder.firstRefusedFrame() >= 1 );
    ASSERT_EQ( 2, calls );
    ASSERT_TRUE( encoder.pipeline.queuedBytes() <= kQueueLimit );
    ASSERT_TRUE( encoder.pipeline.queuedBytes() + kFrameBytes > kQueueLimit ); // the refused frame did not fit
    ASSERT_FALSE( encoder.readerEnded() );
    encoder.pipeline.cancel();
    ASSERT_TRUE( encoder.readerEnded() );
}

// Adversary 984a939c A2: the cancel arrives during the wait in which the encoder makes room. The first question opens the
// gate and returns only when the reader has taken a whole frame, so that wait ends at once and with room.
TEST( ExportProcess, QueueLimitCancelWinsOverRoomFromTheSameWait )
{
    GatedEncoder encoder;
    ASSERT_TRUE( encoder.start() );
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
    ASSERT_TRUE( encoder.readerEnded() );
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
    ASSERT_TRUE( encoder.readerEnded() );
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
    ASSERT_FALSE( encoder.pipeline.diagnostics().contains( QStringLiteral("took no data") ) );
    const QByteArray later = numberedFrame( kFrames );
    ASSERT_FALSE( encoder.pipeline.writeAll( later.constData(), later.size() ) );
    encoder.pipeline.cancel();
    ASSERT_TRUE( encoder.readerEnded() );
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
    }, 1000 );

    ASSERT_TRUE( encoder.firstRefusedFrame() >= 1 );
    ASSERT_TRUE( gateOpened );
    encoder.pipeline.cancel();
    ASSERT_TRUE( encoder.pipeline.diagnostics().contains( QStringLiteral("still busy") ) );
    ASSERT_TRUE( encoder.pipeline.diagnostics().contains( QStringLiteral("\nthe encoder took no data for ") ) );
    ASSERT_TRUE( encoder.readerEnded() );
}

TEST( ExportProcess, QueueLimitReportsAnEncoderThatStopsReading )
{
    GatedEncoder encoder;
    ASSERT_TRUE( encoder.start() );
    encoder.pipeline.setQueueLimit( kQueueLimit, {}, 1000 );

    ASSERT_TRUE( encoder.firstRefusedFrame() >= 1 );
    const QRegularExpression stallLine( QStringLiteral("(^|\\n)the encoder took no data for [0-9]{4,} ms\\n") );
    ASSERT_TRUE( encoder.pipeline.diagnostics().contains( stallLine ) );
    encoder.pipeline.cancel();
    ASSERT_TRUE( encoder.readerEnded() );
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
    ASSERT_TRUE( encoder.readerEnded() );
}
