#include "../common/minitest.h"
#include "../../platform/qt/ExportProcess.h"

#include <QCoreApplication>
#include <QFile>
#include <QMutex>
#include <QMutexLocker>
#include <QPointer>
#include <QRegularExpression>
#include <QTemporaryDir>
#include <QThread>

#include <algorithm>
#include <memory>
#include <new>
#include <vector>

#ifdef Q_OS_WIN
#include <qt_windows.h>
#else
#include <cerrno>
#include <csignal>
#include <sys/types.h>
#include <sys/wait.h>
#endif

#ifndef MLV_EXPORT_PROCESS_WAIT_SEAM
#error "console_tests.pro must define MLV_EXPORT_PROCESS_WAIT_SEAM: the cancel rows below make the waits of StreamingPipeline throw"
#endif

namespace
{

// The helpers of one cancel row (test_main.cpp: --pipeline-stubborn-helper, --pipeline-eof-marker-helper). Declare it before the
// pipeline: it goes last, clears the wait hook and ends every helper that is still alive, also when an assertion fails.
// A helper is known by the id it wrote and by a handle opened before the cancel, never by its name.
class PipelineHelpers
{
public:
    PipelineHelpers() = default;
    PipelineHelpers( const PipelineHelpers & ) = delete;
    PipelineHelpers &operator=( const PipelineHelpers & ) = delete;

    ~PipelineHelpers()
    {
        clearHook();
        for( Helper &helper : m_helpers )
        {
#ifdef Q_OS_WIN
            if( !ended( helper, 0 ) )
            {
                TerminateProcess( helper.handle, 99 );
                ended( helper, 5000 );
            }
            CloseHandle( helper.handle );
#else
            // Not ended means waitid() still knows it as a child of this process, so the id is not one of another process.
            if( !ended( helper, 0 ) )
            {
                ::kill( helper.id, SIGKILL );
                ended( helper, 5000 );
            }
#endif
        }
    }

    QString file( const char *name ) const { return m_dir.filePath( QString::fromLatin1( name ) ); }

    static export_process::Invocation invocation( const char *mode, const QString &file )
    {
        return export_process::Invocation{ QCoreApplication::applicationFilePath(), { QString::fromLatin1( mode ), file } };
    }

    // Waits at most 10 s for the id file, which a helper writes once it is ready.
    bool adopt( const QString &idFile )
    {
        QElapsedTimer timer;
        timer.start();
        while( timer.elapsed() < 10000 && !QFile::exists( idFile ) ) QThread::msleep( 20 );
        if( timer.elapsed() >= 10000 ) return false;
        QFile file( idFile );
        if( !file.open( QIODevice::ReadOnly ) ) return false;
        Helper helper;
        const qint64 id = file.readAll().toLongLong();
        if( id <= 0 ) return false;
#ifdef Q_OS_WIN
        helper.handle = OpenProcess( SYNCHRONIZE | PROCESS_TERMINATE, FALSE, static_cast<DWORD>( id ) );
        if( !helper.handle ) return false;
#else
        helper.id = static_cast<pid_t>( id );
#endif
        m_helpers.push_back( helper );
        return true;
    }

    bool ended( size_t index, int timeoutMs = 5000 ) { return ended( m_helpers.at( index ), timeoutMs ); }

    template <typename Hook> void setHook( Hook hook ) { export_process::pipelineWaitHookForTests() = hook; }
    void clearHook()
    {
        export_process::pipelineWaitHookForTests() = nullptr;
        export_process::pipelineCaptureHookForTests() = nullptr;
    }

    int waits = 0; // here and not in the row, because the hook can still run while the pipeline goes

private:
    struct Helper
    {
#ifdef Q_OS_WIN
        HANDLE handle = nullptr;
#else
        pid_t id = 0;
        bool gone = false;
#endif
    };

    static bool ended( Helper &helper, int timeoutMs )
    {
#ifdef Q_OS_WIN
        return WaitForSingleObject( helper.handle, static_cast<DWORD>( timeoutMs ) ) == WAIT_OBJECT_0;
#else
        QElapsedTimer timer;
        timer.start();
        while( !helper.gone )
        {
            // WNOWAIT leaves the child to Qt, which may still signal its id: once reaped, that id can be another process.
            siginfo_t info;
            info.si_pid = 0;
            const int answer = ::waitid( P_PID, static_cast<id_t>( helper.id ), &info, WEXITED | WNOHANG | WNOWAIT );
            helper.gone = answer == 0 ? info.si_pid == helper.id : errno == ECHILD;
            if( helper.gone || timer.elapsed() >= timeoutMs ) break;
            QThread::msleep( 20 );
        }
        return helper.gone;
#endif
    }

    QTemporaryDir m_dir;
    std::vector<Helper> m_helpers;
};

bool exceptionLeavesCancel( export_process::StreamingPipeline &pipeline )
{
    try { pipeline.cancel(); }
    catch( ... ) { return true; }
    return false;
}

// Finds the QProcess that Qt gives a notice to (its senders are children of it) and says whether that QProcess acted on one:
// it took output into its buffer or saw the end of its child.
class NoticeWatch : public QObject
{
public:
    NoticeWatch() { QCoreApplication::instance()->installEventFilter( this ); }

    bool eventFilter( QObject *receiver, QEvent * ) override
    {
        if( auto *process = qobject_cast<QProcess *>( receiver->parent() ) ) m_process = process;
        return false;
    }

    // An event loop of at most 500 ms, as the message box of a failed GUI export runs one.
    bool actedInAnEventLoop()
    {
        QElapsedTimer timer;
        timer.start();
        while( timer.elapsed() < 500 )
        {
            QCoreApplication::processEvents();
            if( m_process && ( m_process->state() != QProcess::Running || !m_process->readAllStandardError().isEmpty() ) ) return true;
            QThread::msleep( 10 );
        }
        return false;
    }

private:
    QPointer<QProcess> m_process;
};

// Collects what Qt prints until it goes.
class MessageCapture
{
public:
    MessageCapture()
    {
        QMutexLocker lock( &mutex() );
        messages().clear();
        m_previous = qInstallMessageHandler( &MessageCapture::take );
    }
    ~MessageCapture() { qInstallMessageHandler( m_previous ); }
    MessageCapture( const MessageCapture & ) = delete;
    MessageCapture &operator=( const MessageCapture & ) = delete;

    QString text() const
    {
        QMutexLocker lock( &mutex() );
        return messages().join( QLatin1Char('\n') );
    }

private:
    static QMutex &mutex() { static QMutex value; return value; }
    static QStringList &messages() { static QStringList value; return value; }
    static void take( QtMsgType, const QMessageLogContext &, const QString &message )
    {
        QMutexLocker lock( &mutex() );
        messages() << message;
    }

    QtMessageHandler m_previous = nullptr;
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

// EXPORT-PIPELINE-CANCEL-KILL-FIRST-1: a wait of cancel() reads the encoder's output into a buffer of Qt and can throw
// std::bad_alloc. The hook throws at the pipeline's own wait, not inside Qt.
TEST( ExportProcess, CancelKillsAnEncoderWhoseWaitThrows )
{
    PipelineHelpers helpers;
    const QString id = helpers.file( "encoder" );
    export_process::StreamingPipeline pipeline;
    ASSERT_TRUE( pipeline.start( { PipelineHelpers::invocation( "--pipeline-stubborn-helper", id ) } ) );
    ASSERT_TRUE( helpers.adopt( id ) );
    helpers.setHook( [&helpers]( int & ) { if( ++helpers.waits == 1 ) throw std::bad_alloc(); } );

    const bool escaped = exceptionLeavesCancel( pipeline );
    const bool dead = helpers.ended( 0 );
    std::cout << "[INFO] waits=" << helpers.waits << " escaped=" << escaped << " dead=" << dead << "\n";
    ASSERT_TRUE( helpers.waits >= 1 );
    ASSERT_FALSE( escaped );
    ASSERT_TRUE( dead );
}

TEST( ExportProcess, CancelKillsEveryStageWhicheverWaitThrows )
{
    int bad = 0;
    for( int k = 1; k <= 4; ++k )
    {
        PipelineHelpers helpers;
        const QString first = helpers.file( "first" );
        const QString second = helpers.file( "second" );
        export_process::StreamingPipeline pipeline;
        ASSERT_TRUE( pipeline.start( { PipelineHelpers::invocation( "--pipeline-stubborn-helper", first ),
                                       PipelineHelpers::invocation( "--pipeline-stubborn-helper", second ) } ) );
        ASSERT_TRUE( helpers.adopt( first ) );
        ASSERT_TRUE( helpers.adopt( second ) );
        helpers.setHook( [&helpers, k]( int &timeoutMs ) {
            timeoutMs = std::min( timeoutMs, 50 );
            if( ++helpers.waits == k ) throw std::bad_alloc();
        } );

        const bool escaped = exceptionLeavesCancel( pipeline );
        helpers.clearHook();
        const bool firstDead = helpers.ended( 0 );
        const bool secondDead = helpers.ended( 1 );
        std::cout << "[INFO] k=" << k << " waits=" << helpers.waits << " escaped=" << escaped
                  << " first_dead=" << firstDead << " second_dead=" << secondDead << "\n";
        if( helpers.waits < k || escaped || !firstDead || !secondDead ) ++bad;
    }
    ASSERT_EQ( 0, bad );
}

// ~QProcess waits for a child that still runs and can throw there, which ends the whole process. It says so with this message.
TEST( ExportProcess, DestroyedPipelineLeavesNoRunningProcessToQt )
{
    PipelineHelpers helpers;
    const QString id = helpers.file( "encoder" );
    MessageCapture messages;
    bool escaped = false;
    {
        export_process::StreamingPipeline pipeline;
        ASSERT_TRUE( pipeline.start( { PipelineHelpers::invocation( "--pipeline-stubborn-helper", id ) } ) );
        ASSERT_TRUE( helpers.adopt( id ) );
        helpers.setHook( [&helpers]( int & ) { ++helpers.waits; throw std::bad_alloc(); } );
        escaped = exceptionLeavesCancel( pipeline );
    }
    helpers.clearHook();
    const bool dead = helpers.ended( 0 );
    const std::string printed = messages.text().toStdString();
    std::cout << "[INFO] waits=" << helpers.waits << " escaped=" << escaped << " dead=" << dead << " qt=[" << printed << "]\n";
    ASSERT_TRUE( helpers.waits >= 1 );
    ASSERT_TRUE( printed.find( "Destroyed while process" ) == std::string::npos );
    ASSERT_TRUE( dead );
}

// Every wait throws and the encoder has output pending. Qt must not go on telling the QProcess about it: the next event loop would
// read it with the same lack of memory and outside of every guard. First after cancel(), then after the pipeline is gone.
TEST( ExportProcess, AStageThatCouldNotBeWaitedForGetsNoMoreNoticesFromQt )
{
    PipelineHelpers helpers;
    const QString first = helpers.file( "first" );
    const QString second = helpers.file( "second" );
    MessageCapture messages;
    const auto throwAlways = [&helpers]( int & ) { ++helpers.waits; throw std::bad_alloc(); };

    auto pipeline = std::make_unique<export_process::StreamingPipeline>();
    ASSERT_TRUE( pipeline->start( { PipelineHelpers::invocation( "--pipeline-stubborn-helper", first ) } ) );
    ASSERT_TRUE( helpers.adopt( first ) );
    helpers.setHook( throwAlways );
    exceptionLeavesCancel( *pipeline );
    const bool actedAfterCancel = NoticeWatch().actedInAnEventLoop();
    // Without the throw the pipeline still ends that stage itself, and at once.
    helpers.clearHook();
    QElapsedTimer timer;
    timer.start();
    pipeline.reset();
    const qint64 endMs = timer.elapsed();

    pipeline = std::make_unique<export_process::StreamingPipeline>();
    ASSERT_TRUE( pipeline->start( { PipelineHelpers::invocation( "--pipeline-stubborn-helper", second ) } ) );
    ASSERT_TRUE( helpers.adopt( second ) );
    helpers.setHook( throwAlways );
    exceptionLeavesCancel( *pipeline );
    pipeline.reset();
    const bool actedAfterRelease = NoticeWatch().actedInAnEventLoop();
    helpers.clearHook();

    const bool dead = helpers.ended( 0 ) && helpers.ended( 1 );
    std::cout << "[INFO] acted_after_cancel=" << actedAfterCancel << " end_ms=" << endMs << " acted_after_release=" << actedAfterRelease
              << " dead=" << dead << " qt=[" << messages.text().toStdString() << "]\n";
    ASSERT_FALSE( actedAfterCancel );
    ASSERT_FALSE( actedAfterRelease );
    ASSERT_TRUE( endMs < 5000 );
    ASSERT_TRUE( dead );
}

// The hook throws where the cut of the tail once needed memory of its own.
TEST( ExportProcess, DiagnosticsStayCappedWhenTheirCaptureThrows )
{
    PipelineHelpers helpers;
    const QString id = helpers.file( "encoder" );
    export_process::StreamingPipeline pipeline;
    ASSERT_TRUE( pipeline.start( { PipelineHelpers::invocation( "--pipeline-stubborn-helper", id ) } ) );
    ASSERT_TRUE( helpers.adopt( id ) );
    export_process::pipelineCaptureHookForTests() = []() { throw std::bad_alloc(); };

    const bool escaped = exceptionLeavesCancel( pipeline );
    const QString kept = pipeline.diagnostics();
    std::cout << "[INFO] escaped=" << escaped << " kept=" << kept.size() << "\n";
    ASSERT_FALSE( escaped );
    ASSERT_EQ( 8192, static_cast<int>( kept.size() ) );
}

// The ordinary way: the first stage is killed when its 2 s are over, and the last stage then reads the end of its input and
// finishes its file inside its own 2 s. A kill of all stages first, or one deadline for all, would lose that file.
TEST( ExportProcess, CancelStillGivesTheLastStageItsOwnTime )
{
    PipelineHelpers helpers;
    const QString id = helpers.file( "stubborn" );
    const QString marker = helpers.file( "marker" );
    export_process::StreamingPipeline pipeline;
    ASSERT_TRUE( pipeline.start( { PipelineHelpers::invocation( "--pipeline-stubborn-helper", id ),
                                   PipelineHelpers::invocation( "--pipeline-eof-marker-helper", marker ) } ) );
    ASSERT_TRUE( helpers.adopt( id ) );
    ASSERT_TRUE( helpers.adopt( marker + QStringLiteral(".pid") ) );
    ASSERT_FALSE( QFile::exists( marker ) );

    QElapsedTimer timer;
    timer.start();
    const bool escaped = exceptionLeavesCancel( pipeline );
    const qint64 elapsedMs = timer.elapsed();
    const bool written = QFile::exists( marker );
    const bool firstDead = helpers.ended( 0 );
    const bool secondDead = helpers.ended( 1 );
    std::cout << "[INFO] elapsed_ms=" << elapsedMs << " escaped=" << escaped << " marker=" << written
              << " first_dead=" << firstDead << " second_dead=" << secondDead << "\n";
    ASSERT_FALSE( escaped );
    ASSERT_TRUE( written );
    ASSERT_TRUE( firstDead );
    ASSERT_TRUE( secondDead );
    ASSERT_TRUE( elapsedMs >= 1500 );
    ASSERT_TRUE( elapsedMs < 10000 );
}
