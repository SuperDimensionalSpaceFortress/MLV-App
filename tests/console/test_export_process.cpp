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
        encoder.pipeline.setQueueLimit( limit, [&]() { ++asked; return cancelled; }, stallMs );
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
    ASSERT_FALSE( encoder.pipeline.diagnostics().contains( QStringLiteral("took no data") ) );

    // Without a cancel the frame that does not fit ends on the stall limit. The stall is counted in slices, not by the clock,
    // so a long look in which no output came adds nothing to it.
    const QRegularExpression stallLine( QStringLiteral("the encoder took no data for ([0-9]+) ms") );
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
// goes through, at the limit it is refused when the look ends, and past it the encoder is stopped.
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
    encoder.pipeline.setQueueLimit( 64 * kFrameBytes, {}, 300 );
    const QByteArray frame = numberedFrame( 0 );
    const QByteArray big = frame + frame + frame; // more than the system's pipe takes, so the queue stays in use
    // The queue is empty, so there is no data that the encoder could have taken.
    slices = 5;
    ASSERT_TRUE( encoder.pipeline.writeAll( big.constData(), big.size() ) );
    ASSERT_TRUE( encoder.pipeline.queuedBytes() > 0 );

    slices = 2;
    ASSERT_TRUE( encoder.pipeline.writeAll( frame.constData(), frame.size() ) );
    ASSERT_FALSE( encoder.pipeline.diagnostics().contains( QStringLiteral("took no data") ) );
    slices = 3;
    ASSERT_FALSE( encoder.pipeline.writeAll( frame.constData(), frame.size() ) );
    ASSERT_TRUE( encoder.pipeline.diagnostics().contains( QStringLiteral("\nthe encoder took no data for 360 ms\n") ) );
    ASSERT_FALSE( encoder.readerEnded() );
    slices = 4;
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
                encoder.pipeline.setQueueLimit( 64 * kFrameBytes, {}, limit );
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
                // Never before the limit, and at most two slices after it.
                const bool right = refused && !accepted && dataTaken == dataInLastSlice && awake >= limit && awake <= limit + 2 * ( slice + 1 )
                                   && encoder.pipeline.diagnostics().contains( QStringLiteral("\nthe encoder took no data for ") );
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
        encoder.pipeline.setQueueLimit( 1, [&]() { ++asked; return false; }, 1000 );
        ASSERT_FALSE( encoder.pipeline.writeAll( frame.constData(), frame.size() ) );
        ASSERT_TRUE( encoder.pipeline.diagnostics().contains( QStringLiteral("\nthe encoder took no data for 1") ) );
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

// Adversary 688c04f5 A2: the encoder takes a frame in the last slice of the stall limit, and output comes before Qt has
// noted that write. The encoder did take data: it is not stopped, and the stall time starts again.
TEST( ExportProcess, QueueLimitProgressInTheLastSliceIsNoStall )
{
    using export_process::StreamingPipelineTestAccess;
    GatedEncoder encoder;
    ASSERT_TRUE( encoder.start() );
    encoder.pinFirstLook( 0.0 );
    encoder.pipeline.setQueueLimit( kQueueLimit, {}, 1000 );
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
        StreamingPipelineTestAccess::outputCame( encoder.pipeline );
        // Qt looks at the writer again before it hands out more output
        while( !noted && guard.elapsed() < kHangGuardMs && StreamingPipelineTestAccess::front( encoder.pipeline ).state() == QProcess::Running )
            noted = StreamingPipelineTestAccess::front( encoder.pipeline ).waitForBytesWritten( 100 );
        return 0.0;
    } );
    const bool accepted = encoder.pipeline.writeAll( frame.constData(), frame.size() );
    ASSERT_TRUE( gateOpened );
    ASSERT_TRUE( dataTaken );
    ASSERT_TRUE( accepted );
    ASSERT_TRUE( noted );
    ASSERT_FALSE( encoder.pipeline.diagnostics().contains( QStringLiteral("took no data") ) );
    ASSERT_TRUE( encoder.pipeline.finish() );
    ASSERT_TRUE( QFile( encoder.path( "out" ) ).size() == ( sent + 1 ) * kFrameBytes );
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
    }, 1000 );

    ASSERT_TRUE( encoder.firstRefusedFrame() >= 1 );
    ASSERT_TRUE( gateOpened );
    encoder.pipeline.cancel();
    ASSERT_TRUE( encoder.pipeline.diagnostics().contains( QStringLiteral("still busy") ) );
    ASSERT_TRUE( encoder.pipeline.diagnostics().contains( QStringLiteral("\nthe encoder took no data for ") ) );
    ASSERT_TRUE( encoder.readerEnded( 5000 ) );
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
