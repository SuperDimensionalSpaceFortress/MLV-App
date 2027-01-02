/*!
 * \file main.cpp
 * \author masc4ii
 * \copyright 2017
 * \brief The main... the start of the horror
 */

#include "MainWindow.h"
#include "MyApplication.h"
#include "CrashForensics.h"
#include "AppToggleSettings.h"
#include "PlaybackBackend.h"
#include "GpuFieldTelemetry.h"
#include "GpuDeviceLossBreaker.h"
#include "Phase3Mode.h"
#include "PlaybackFrameRange.h"
#include "PlaybackSwapInterval.h"
#include "AutomationSettings.h"
#include "HubHostPlaybackGuard.h"
#include "ReceiptParityPaths.h"
#include "../../src/batch/BatchContext.h"
#include "../../src/batch/BatchRunner.h"
#include "../../src/batch/BatchConsoleGuard.h"
#include "../../src/batch/BatchLogger.h"
#include "../../src/batch/BatchProgressJson.h"
#include "../../src/batch/MlvTrim.h"
#include "../../src/batch/EnvFlags.h"
#include "debug/ForceSingleThread.h"
#include "OutputDirIdentity.h"   // last: it pulls in <windows.h>
#include "DynamicLookAssistProcess.h"   // <windows.h> too

#include <QByteArray>
#include <QCommandLineParser>
#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QFileInfo>
#include <QSurfaceFormat>
#include <QTextStream>
#include <cstring>

#ifdef Q_OS_WIN
extern "C" {
__declspec(dllexport) unsigned long NvOptimusEnablement = 0x00000001;
__declspec(dllexport) int AmdPowerXpressRequestHighPerformance = 1;
}
#endif

/* Raw argv scan for "--batch" BEFORE QApplication is constructed.
 * QCommandLineParser needs QApplication, but we need to know the
 * mode early to skip MainWindow creation entirely in batch mode. */
static bool hasBatchFlag(int argc, char *argv[])
{
    for (int i = 1; i < argc; ++i)
    {
        if (std::strcmp(argv[i], "--batch") == 0) return true;
    }
    return false;
}

#ifdef Q_OS_LINUX
/* BATCH-LOGGER-STDERR-READER-GONE-1: the loader runs the executable's .preinit_array before the initialisers of the shared
 * libraries, and one of those may write (BatchConsoleGuard.h, holdEarlyOutput). main() installs the guard before its first return. */
static void holdEarlyBatchOutput(int argc, char **argv, char **)
{
    if (hasBatchFlag(argc, argv)) batch_console_guard::holdEarlyOutput();
}
__attribute__((section(".preinit_array"), used)) static void (*s_holdEarlyBatchOutput)(int, char **, char **) = &holdEarlyBatchOutput;
#endif

static bool hasTrimMlvFlag(int argc, char *argv[])
{
    for (int i = 1; i < argc; ++i)
    {
        if (std::strcmp(argv[i], "--trim-mlv") == 0) return true;
    }
    return false;
}

static bool hasPlaybackProfileFlag(int argc, char *argv[])
{
    for (int i = 1; i < argc; ++i)
    {
        if (std::strcmp(argv[i], "--profile-playback") == 0) return true;
    }
    return false;
}

/* BATCH-RECEIPT-ENGINE-UNIFY-1: --receipt-parity renders one frame through the real GUI receipt path
 * (MainWindow::setSliders) and through the headless engine (ReceiptApplier + ReceiptGradeApplier) and compares
 * the pixels. It constructs a MainWindow, so it is an automation run and the hub-VM guard refuses it there.
 * r10 (adversary 3f4120a7 A2): not in a --batch or --trim-mlv start, where the word is data (receiptParityRequested). */
static bool hasReceiptParityFlag(int argc, char *argv[])
{
    return hub_host_playback_guard::receiptParityRequested(argc, argv);
}

static bool hasGuiPlaybackSmokeFlag(int argc, char *argv[])
{
    for (int i = 1; i < argc; ++i)
    {
        if (std::strcmp(argv[i], "--gui-smoke-playback") == 0) return true;
    }
    return false;
}

/* HUB-VM-NO-LOCAL-PLAYBACK-1 (owner objection 2026-10-11): no MLVApp GUI or playback start on the hub VM (a guest on
 * Ultra-Magnus) -- the ordinary interactive launch included (r3). Typed refusal, non-zero exit, before any window or
 * settings store exists. Only --batch and --trim-mlv skip it. See HubHostPlaybackGuard.h. */
static bool hubHostPlaybackRefused()
{
    const QString host = hub_host_playback_guard::currentHostName(qgetenv("COMPUTERNAME"));
    if (!hub_host_playback_guard::refuses(host, qgetenv(hub_host_playback_guard::kOverrideEnv)))
    {
        return false;
    }
    QTextStream(stderr) << hub_host_playback_guard::refusalMessage(host) << "\n";
    return true;
}

static bool envFlagEnabled(const char *name)
{
    if (!name) return false;
    return mlvappEnvFlagEnabled(qgetenv(name));
}

static bool argvOptionMatches(const char *arg, const char *option)
{
    if (!arg || !option) return false;
    if (std::strcmp(arg, option) == 0) return true;

    const size_t optionLength = std::strlen(option);
    return std::strncmp(arg, option, optionLength) == 0
        && arg[optionLength] == '=';
}

static bool hasGpuRelatedFlag(int argc, char *argv[])
{
    for (int i = 1; i < argc; ++i)
    {
        if (argvOptionMatches(argv[i], "--gpu-viewport")) return true;
        if (argvOptionMatches(argv[i], "--gpu-preview-processing")) return true;
        if (argvOptionMatches(argv[i], "--gpu-bilinear-debayer")) return true;
        if (argvOptionMatches(argv[i], "--gpu-amaze-debayer")) return true;
        if (argvOptionMatches(argv[i], "--gpu-amaze-texture-present")) return true;
        if (argvOptionMatches(argv[i], "--enable-phase3-quality-modes")) return true;
    }
    return false;
}

static bool shouldPreferDesktopOpenGl(int argc,
                                      char *argv[],
                                      bool batch,
                                      bool trim_mlv,
                                      bool profile_playback)
{
#ifdef Q_OS_WIN
    if (!qEnvironmentVariableIsEmpty("QT_OPENGL")) return false;
    if (batch || trim_mlv) return false;
    if (profile_playback) return true;
    if (hasGpuRelatedFlag(argc, argv)) return true;
    if (qEnvironmentVariableIsSet("MLVAPP_EXPERIMENTAL_GL_VIEWPORT")) return true;
    if (qEnvironmentVariableIsSet("MLVAPP_EXPERIMENTAL_GL_WINDOW_VIEWPORT")) return true;
    if (qEnvironmentVariableIsSet("MLVAPP_EXPERIMENTAL_GPU_PROCESSING")) return true;
    if (qEnvironmentVariableIsSet("MLVAPP_EXPERIMENTAL_GPU_DEBAYER")) return true;
    if (qEnvironmentVariableIsSet("MLVAPP_EXPERIMENTAL_GPU_AMAZE_DEBAYER")) return true;
    if (qEnvironmentVariableIsSet("MLVAPP_EXPERIMENTAL_GPU_AMAZE_TEXTURE_PRESENT")) return true;
    if (qEnvironmentVariableIsSet("MLVAPP_EXPERIMENTAL_GPU_PLAYBACK_RECON_TEXTURE_PRESENT")) return true;
#else
    Q_UNUSED(argc)
    Q_UNUSED(argv)
    Q_UNUSED(batch)
    Q_UNUSED(trim_mlv)
    Q_UNUSED(profile_playback)
#endif
    return false;
}

static bool shouldShareOpenGlContexts(int argc,
                                      char *argv[],
                                      bool batch,
                                      bool trim_mlv)
{
    if (batch || trim_mlv) return false;
    if (hasGpuRelatedFlag(argc, argv)) return true;
    if (qEnvironmentVariableIsSet("MLVAPP_EXPERIMENTAL_GL_VIEWPORT")) return true;
    if (qEnvironmentVariableIsSet("MLVAPP_EXPERIMENTAL_GL_WINDOW_VIEWPORT")) return true;
    if (qEnvironmentVariableIsSet("MLVAPP_EXPERIMENTAL_GPU_PROCESSING")) return true;
    if (qEnvironmentVariableIsSet("MLVAPP_EXPERIMENTAL_GPU_DEBAYER")) return true;
    if (qEnvironmentVariableIsSet("MLVAPP_EXPERIMENTAL_GPU_AMAZE_DEBAYER")) return true;
    if (qEnvironmentVariableIsSet("MLVAPP_EXPERIMENTAL_GPU_AMAZE_TEXTURE_PRESENT")) return true;
    if (qEnvironmentVariableIsSet("MLVAPP_EXPERIMENTAL_GPU_PLAYBACK_RECON_TEXTURE_PRESENT")) return true;
    return false;
}

/* Bug A on-screen present A/B: truthy-value env flag (1/true/yes/on). Used to gate
 * the global-level present toggles (skip AA_ShareOpenGLContexts, set a global
 * default QSurfaceFormat) that pair with the per-widget toggles in
 * GpuDisplayViewport.cpp. Inert unless explicitly set. */
static bool viewportAbEnvFlag(const char *name)
{
    if (!qEnvironmentVariableIsSet(name)) return false;
    const QByteArray v = qgetenv(name).trimmed().toLower();
    if (v.isEmpty()) return false;
    return v == "1" || v == "true" || v == "yes" || v == "on";
}

static MainWindow::PlaybackProfileScope parsePlaybackProfileScope(const QString & value, bool * ok)
{
    if (ok) *ok = true;

    const QString normalized = value.trimmed().toLower();
    if (normalized.isEmpty() || normalized == QStringLiteral("none")) return MainWindow::PlaybackProfileScope::None;
    if (normalized == QStringLiteral("histogram")) return MainWindow::PlaybackProfileScope::Histogram;
    if (normalized == QStringLiteral("waveform")) return MainWindow::PlaybackProfileScope::Waveform;
    if (normalized == QStringLiteral("parade")) return MainWindow::PlaybackProfileScope::Parade;
    if (normalized == QStringLiteral("vectorscope")) return MainWindow::PlaybackProfileScope::Vectorscope;

    if (ok) *ok = false;
    return MainWindow::PlaybackProfileScope::None;
}

static MainWindow::PlaybackProfileDebayerRequest parsePlaybackProfileDebayerRequest(
    const QString & value,
    bool * ok)
{
    if (ok) *ok = true;

    const QString normalized = value.trimmed().toLower();
    if (normalized.isEmpty() || normalized == QStringLiteral("auto"))
    {
        return MainWindow::PlaybackProfileDebayerRequest::Auto;
    }
    if (normalized == QStringLiteral("receipt"))
    {
        return MainWindow::PlaybackProfileDebayerRequest::Receipt;
    }
    if (normalized == QStringLiteral("none"))
    {
        return MainWindow::PlaybackProfileDebayerRequest::None;
    }
    if (normalized == QStringLiteral("simple"))
    {
        return MainWindow::PlaybackProfileDebayerRequest::Simple;
    }
    if (normalized == QStringLiteral("bilinear"))
    {
        return MainWindow::PlaybackProfileDebayerRequest::Bilinear;
    }
    if (normalized == QStringLiteral("lmmse"))
    {
        return MainWindow::PlaybackProfileDebayerRequest::LMMSE;
    }
    if (normalized == QStringLiteral("igv"))
    {
        return MainWindow::PlaybackProfileDebayerRequest::IGV;
    }
    if (normalized == QStringLiteral("amaze"))
    {
        return MainWindow::PlaybackProfileDebayerRequest::AMaZE;
    }
    if (normalized == QStringLiteral("ahd"))
    {
        return MainWindow::PlaybackProfileDebayerRequest::AHD;
    }
    if (normalized == QStringLiteral("rcd"))
    {
        return MainWindow::PlaybackProfileDebayerRequest::RCD;
    }
    if (normalized == QStringLiteral("dcb"))
    {
        return MainWindow::PlaybackProfileDebayerRequest::DCB;
    }
    if (normalized == QStringLiteral("amaze-cached"))
    {
        return MainWindow::PlaybackProfileDebayerRequest::AmazeCached;
    }

    if (ok) *ok = false;
    return MainWindow::PlaybackProfileDebayerRequest::Auto;
}

static MainWindow::PlaybackProfileProcessingRequest parsePlaybackProfileProcessingRequest(
    const QString & value,
    bool * ok)
{
    if (ok) *ok = true;

    const QString normalized = value.trimmed().toLower();
    if (normalized.isEmpty() || normalized == QStringLiteral("auto"))
    {
        return MainWindow::PlaybackProfileProcessingRequest::Auto;
    }
    if (normalized == QStringLiteral("receipt"))
    {
        return MainWindow::PlaybackProfileProcessingRequest::Receipt;
    }
    if (normalized == QStringLiteral("subset"))
    {
        return MainWindow::PlaybackProfileProcessingRequest::Subset;
    }

    if (ok) *ok = false;
    return MainWindow::PlaybackProfileProcessingRequest::Auto;
}

static GpuPreviewProcessingBackendRequest parsePlaybackProfileGpuPreviewProcessingBackend(
    const QString & value,
    bool * ok)
{
    if (ok) *ok = true;

    const QString normalized = value.trimmed().toLower();
    if (normalized.isEmpty() || normalized == QStringLiteral("auto"))
    {
        return GpuPreviewProcessingBackendRequest::Auto;
    }
    if (normalized == QStringLiteral("cpu"))
    {
        return GpuPreviewProcessingBackendRequest::Cpu;
    }
    if (normalized == QStringLiteral("gpu"))
    {
        return GpuPreviewProcessingBackendRequest::Gpu;
    }

    if (ok) *ok = false;
    return GpuPreviewProcessingBackendRequest::Auto;
}

static GpuBilinearDebayerBackendRequest parsePlaybackProfileGpuBilinearDebayerBackend(
    const QString & value,
    bool * ok)
{
    if (ok) *ok = true;

    const QString normalized = value.trimmed().toLower();
    if (normalized.isEmpty() || normalized == QStringLiteral("auto"))
    {
        return GpuBilinearDebayerBackendRequest::Auto;
    }
    if (normalized == QStringLiteral("cpu"))
    {
        return GpuBilinearDebayerBackendRequest::Cpu;
    }
    if (normalized == QStringLiteral("gpu"))
    {
        return GpuBilinearDebayerBackendRequest::Gpu;
    }

    if (ok) *ok = false;
    return GpuBilinearDebayerBackendRequest::Auto;
}

static GpuAmazeDebayerBackendRequest parsePlaybackProfileGpuAmazeDebayerBackend(
    const QString & value,
    bool * ok)
{
    if (ok) *ok = true;

    const QString normalized = value.trimmed().toLower();
    if (normalized.isEmpty() || normalized == QStringLiteral("auto"))
    {
        return GpuAmazeDebayerBackendRequest::Auto;
    }
    if (normalized == QStringLiteral("cpu"))
    {
        return GpuAmazeDebayerBackendRequest::Cpu;
    }
    if (normalized == QStringLiteral("gpu"))
    {
        return GpuAmazeDebayerBackendRequest::Gpu;
    }

    if (ok) *ok = false;
    return GpuAmazeDebayerBackendRequest::Auto;
}

static int parseBatchCdngCodecOffset(const QString & value, bool * ok)
{
    if (ok) *ok = true;

    const QString normalized = value.trimmed().toLower();
    if (normalized.isEmpty()
     || normalized == QStringLiteral("uncompressed")
     || normalized == QStringLiteral("default"))
    {
        return 0;
    }
    if (normalized == QStringLiteral("lossless")
     || normalized == QStringLiteral("compressed"))
    {
        return 1;
    }
    if (normalized == QStringLiteral("fast")
     || normalized == QStringLiteral("fast-pass")
     || normalized == QStringLiteral("fastpass"))
    {
        return 2;
    }

    if (ok) *ok = false;
    return 0;
}

static int parsePositiveBatchInteger(const QString & value, bool * ok)
{
    bool parsed = false;
    const int result = value.trimmed().toInt(&parsed);
    if( ok ) *ok = parsed && result > 0;
    return parsed ? result : 0;
}

#ifdef Q_OS_UNIX
#include <fcntl.h>
#include <signal.h>
#include <sys/file.h>
#include <unistd.h>
#include <cerrno>
#include <chrono>
#include <thread>

/* INAPP-BATCH-SPLIT-C-GUI-1 r6 (adversary b5b3d699 A2): the parent watch below polls, so a worker can write for a moment
 * after its window died. Every worker holds a shared lock on its own window's lock file, then takes the lock file of every
 * other window exclusively, which waits until that window's workers are gone. The own lock has no O_CLOEXEC: an encoder
 * inherits it, so an encoder that outlives its worker counts as that worker. Order matters: the parent is checked after
 * the shared lock is held, so a worker whose window died before it locked never goes on. False = not safe to export. */
static bool takeBatchWorkerLock( const QByteArray &path, qint64 parent )
{
    const int own = ::open( path.constData(), O_CREAT | O_RDWR, 0600 );
    if( own < 0 ) return false;
    while( ::flock( own, LOCK_SH ) != 0 ) if( errno != EINTR ) return false;
    if( static_cast<qint64>( ::getppid() ) != parent ) return false;
    const QFileInfo self( QString::fromLocal8Bit( path ) );
    const QStringList locks = self.absoluteDir().entryList( QStringList() << QStringLiteral("workers-*.lock"), QDir::Files );
    for( const QString &name : locks )
    {
        if( name == self.fileName() ) continue;
        const QByteArray other = self.absoluteDir().filePath( name ).toLocal8Bit();
        const int fd = ::open( other.constData(), O_RDWR | O_CLOEXEC );
        if( fd < 0 )
        {
            if( errno == ENOENT ) continue; /* another worker of this window already took it out */
            return false;
        }
        while( ::flock( fd, LOCK_EX | LOCK_NB ) != 0 )
        {
            if( errno != EWOULDBLOCK && errno != EINTR ) { ::close( fd ); return false; }
            std::this_thread::sleep_for( std::chrono::milliseconds( 50 ) ); /* the parent watch ends this wait too */
        }
        ::unlink( other.constData() );
        ::close( fd );
    }
    return true;
}
#endif

/* INAPP-BATCH-SPLIT-C-GUI-1 r5 (adversary f8b017a7 A3): a child the Batch panel started (BatchWorkerPool sets
 * MLVAPP_BATCH_PARENT_PID) ends when its window is gone, however the window ended, so a reopened queue never starts a
 * second worker on an output this one still writes. Windows does this with the pool's kill-on-close job object; macOS
 * has nothing like it, so the child watches its parent. A typed `MLVApp --batch` never has the variable. */
static void exitWithBatchParent()
{
#ifdef Q_OS_UNIX
    bool ok = false;
    const qint64 parent = qEnvironmentVariable("MLVAPP_BATCH_PARENT_PID").toLongLong(&ok);
    const QByteArray lockPath = qgetenv("MLVAPP_BATCH_WORKER_LOCK");
    qunsetenv("MLVAPP_BATCH_PARENT_PID"); /* never handed on to anything this child starts */
    qunsetenv("MLVAPP_BATCH_WORKER_LOCK");
    if( !ok || parent <= 1 ) return;
    /* r6 (adversary b5b3d699 A3): this worker leads its own group, so the pool's stop and the watch below end its encoder
     * with it. A worker that cannot is not started: its encoder could outlive a stop. */
    if( ::setpgid( 0, 0 ) != 0 )
    {
        BatchLogger::finishConsole(); /* _exit runs no exit handler */
        ::_exit( 131 );
    }
    std::thread( [parent]() {
        for( ;; )
        {
            if( static_cast<qint64>( ::getppid() ) != parent )
            {
                ::kill( 0, SIGKILL ); /* the whole group: this worker and its encoder */
                ::_exit( 130 );
            }
            std::this_thread::sleep_for( std::chrono::milliseconds( 250 ) );
        }
    } ).detach();
    if( lockPath.isEmpty() || !takeBatchWorkerLock( lockPath, parent ) )
    {
        QTextStream(stderr) << "batch worker lock unavailable; export not started\n";
        BatchLogger::finishConsole();
        ::_exit( 131 );
    }
#endif
}

static int runBatch(QCoreApplication &app)
{
    exitWithBatchParent();
    QCommandLineParser parser;
    parser.setApplicationDescription(
        QStringLiteral("MLVApp batch mode — headless Cinema DNG export"));

    /* Do NOT call parser.addHelpOption() — on Windows/Qt it triggers a
     * QMessageBox.  We handle -h/--help manually below. */
    QCommandLineOption helpOpt(
        QStringList() << QStringLiteral("h") << QStringLiteral("help"),
        QStringLiteral("Show this help text and exit."));
    parser.addOption(helpOpt);

    /* --batch is already consumed by hasBatchFlag(); add it here so
     * QCommandLineParser doesn't complain about an unknown option. */
    QCommandLineOption batchOpt(
        QStringLiteral("batch"),
        QStringLiteral("Run in headless batch export mode."));
    parser.addOption(batchOpt);

    QCommandLineOption inputOpt(
        QStringList() << QStringLiteral("i") << QStringLiteral("input"),
        QStringLiteral("Input MLV file or folder path."),
        QStringLiteral("path"));
    parser.addOption(inputOpt);

    QCommandLineOption outputOpt(
        QStringList() << QStringLiteral("o") << QStringLiteral("output"),
        QStringLiteral("Output directory for exported DNG sequences."),
        QStringLiteral("path"));
    parser.addOption(outputOpt);

    QCommandLineOption skipErrorsOpt(
        QStringLiteral("skip-errors"),
        QStringLiteral("Skip corrupt frames instead of aborting."));
    parser.addOption(skipErrorsOpt);

    QCommandLineOption logOpt(
        QStringLiteral("log"),
        QStringLiteral("Mirror log output to file."),
        QStringLiteral("file"));
    parser.addOption(logOpt);

    QCommandLineOption verboseOpt(
        QStringLiteral("verbose"),
        QStringLiteral("Enable detailed per-frame logging."));
    parser.addOption(verboseOpt);

    QCommandLineOption receiptOpt(
        QStringList() << QStringLiteral("r") << QStringLiteral("receipt"),
        QStringLiteral("Apply .marxml receipt settings to export."),
        QStringLiteral("file"));
    parser.addOption(receiptOpt);

    QCommandLineOption defaultReceiptOpt(
        QStringLiteral("default-receipt"),
        QStringLiteral("Use the GUI-configured default receipt."));
    parser.addOption(defaultReceiptOpt);

    QCommandLineOption resumeOpt(
        QStringLiteral("resume"),
        QStringLiteral("Skip clips whose DNG output already matches expected frame count."));
    parser.addOption(resumeOpt);

    QCommandLineOption noRawLevelsValidateOpt(
        QStringLiteral("no-raw-levels-validate"),
        QStringLiteral("Do not validate-and-fix RAW black/white levels from the clip data (the receipt's levels and header are used as they are)."));
    parser.addOption(noRawLevelsValidateOpt);

    QCommandLineOption maxFramesOpt(
        QStringLiteral("max-frames"),
        QStringLiteral("Limit each batch export to at most this many frames after receipt cut-in/cut-out resolution."),
        QStringLiteral("count"));
    parser.addOption(maxFramesOpt);

    QCommandLineOption exportFormatOpt(
        QStringLiteral("export-format"),
        QStringLiteral("Batch export format: cdng (Cinema DNG frame sequence) or rendered (encoded video). Both are supported."),
        QStringLiteral("format"),
        QStringLiteral("cdng"));
    parser.addOption(exportFormatOpt);

    QCommandLineOption renderedCodecOpt(
        QStringLiteral("rendered-codec"),
        QStringLiteral("Rendered-video codec: h264, h265/hevc, or prores. Requires --export-format rendered."),
        QStringLiteral("codec"));
    parser.addOption(renderedCodecOpt);

    QCommandLineOption renderedContainerOpt(
        QStringLiteral("rendered-container"),
        QStringLiteral("Rendered-video container: mov, mp4, or mkv. Requires --export-format rendered."),
        QStringLiteral("container"));
    parser.addOption(renderedContainerOpt);

    QCommandLineOption renderedResizeWidthOpt(
        QStringLiteral("rendered-resize-width"),
        QStringLiteral("Rendered-video resize width in pixels. Requires --export-format rendered."),
        QStringLiteral("pixels"));
    parser.addOption(renderedResizeWidthOpt);

    QCommandLineOption renderedResizeHeightOpt(
        QStringLiteral("rendered-resize-height"),
        QStringLiteral("Rendered-video resize height in pixels, unless --rendered-resize-height-locked derives it from source geometry and stretch."),
        QStringLiteral("pixels"));
    parser.addOption(renderedResizeHeightOpt);

    QCommandLineOption renderedResizeHeightLockedOpt(
        QStringLiteral("rendered-resize-height-locked"),
        QStringLiteral("Derive planned rendered-video resize height from source geometry, stretch, and --rendered-resize-width."));
    parser.addOption(renderedResizeHeightLockedOpt);

    QCommandLineOption renderedFfmpegOpt(
        QStringLiteral("rendered-ffmpeg"),
        QStringLiteral("ffmpeg executable path or command name used for rendered export. Without this option, the ffmpeg beside the MLVApp executable is used, then 'ffmpeg' on PATH; a value given here is resolved on PATH or used as a path. Rendered export fails with an actionable error if it cannot be resolved."),
        QStringLiteral("path-or-name"));
    parser.addOption(renderedFfmpegOpt);

    QCommandLineOption cdngCodecOpt(
        QStringLiteral("cdng-codec"),
        QStringLiteral("CDNG codec for batch export: uncompressed, lossless, or fast-pass. Default: uncompressed."),
        QStringLiteral("mode"));
    parser.addOption(cdngCodecOpt);

    QCommandLineOption jobOpt(
        QStringLiteral("job"),
        QStringLiteral("Run a job file (JSON: clips, per-clip receipts, export format and codec, cut range, naming rule, destination). Replaces --input/--output; the job's settings are validated exactly as the equivalent flags."),
        QStringLiteral("file"));
    parser.addOption(jobOpt);

    QCommandLineOption progressJsonOpt(
        QStringLiteral("progress-json"),
        QStringLiteral("Write one JSON event per line to stdout (start, file, resume, fingerprint, frame, done, fail, complete, error); the human log moves to stderr."));
    parser.addOption(progressJsonOpt);

    QCommandLineOption debayerAdvisorApplyOpt(
        QStringLiteral("debayer-advisor-apply"),
        QStringLiteral("Rendered export only: render with the debayer advisor's recommendation when it is medium or high confidence and differs from the receipt's debayer. Default: the receipt's debayer."));
    parser.addOption(debayerAdvisorApplyOpt);

    /* BATCH-CLI-JOB-FILE-PROGRESS-JSON-1: --job expands into the flags it means before parsing, so every
     * existing check (and its exit code) applies to a job exactly as to typed flags. */
    QStringList batchArgs = app.arguments();
    /* r4 B1: read by this parser, never a raw scan, so "--log --progress-json" names a log file */
    if( BatchRunner::progressJsonRequested( batchArgs, &parser ) )
    {
        /* INAPP-BATCH-SPLIT-B-RUNNER-1: stdout is set aside for the events (BatchProgressJson), and BatchLogger
         * hands every runner line to the translator through its progress sink. A stdout that cannot be set aside
         * refuses the flag rather than mixing events and human text on one stream. */
        if( !BatchProgressJson::setEnabled( true ) )
        {
            BatchLogger::err(QStringLiteral("[BATCH] ERROR: --progress-json could not set stdout aside for the event stream.\n"));
            return 2;
        }
        BatchLogger::setProgressSink( &BatchProgressJson::emitText, &BatchProgressJson::emitRecord );
    }
    {
        const int jobExit = BatchRunner::expandJobArguments( &batchArgs, &parser );
        if( jobExit != 0 ) return jobExit;
    }

    parser.process(batchArgs);

    /* Init log file mirror as early as possible so that --help and
     * missing-arg errors are captured in the log file too. */
    QString logPath = parser.value(logOpt);
    BatchLogger::init(logPath);

    /* --help: print to stdout (+ log), exit 0.  No QMessageBox. */
    if( parser.isSet(helpOpt) )
    {
        BatchLogger::out(parser.helpText() + QStringLiteral("\n"));
        BatchLogger::shutdown();
        return 0;
    }

    /* --input and --output are required in batch mode */
    if( !parser.isSet(inputOpt) || !parser.isSet(outputOpt) )
    {
        BatchLogger::err(QStringLiteral("[BATCH] ERROR: --input and --output are required.\n\n"));
        BatchLogger::err(parser.helpText() + QStringLiteral("\n"));
        BatchLogger::shutdown();
        return 2;
    }

    /* adversary e542ecc0 A4: a --job appends exactly one --input and one --output; any other spelling the parser
     * accepted as either (-o=<path>, -o<path>, -hi, ...) is the usage error BatchRunner::expandJobArguments refuses */
    if( BatchContext::hasJob()
        && ( parser.values(inputOpt).size() != 1 || parser.values(outputOpt).size() != 1 ) )
    {
        BatchLogger::err(QStringLiteral("[BATCH] ERROR: --job replaces --input and --output; pass one or the other.\n"));
        BatchLogger::shutdown();
        return 2;
    }

    QString inputPath   = parser.value(inputOpt);
    QString outputPath  = parser.value(outputOpt);
    bool skipErrors     = parser.isSet(skipErrorsOpt);
    bool verbose        = parser.isSet(verboseOpt);
    QString receiptPath     = parser.value(receiptOpt);
    bool useDefaultReceipt  = parser.isSet(defaultReceiptOpt);

    bool resume         = parser.isSet(resumeOpt);
    uint maxFrames      = 0;
    int cdngCodecOffset = 0;
    const QString exportFormatRaw = parser.value(exportFormatOpt);
    BatchExportFormatRequest exportRequest =
        batchExportFormatRequestFromString(exportFormatRaw);
    const bool renderedCodecSet = parser.isSet(renderedCodecOpt);
    const bool renderedContainerSet = parser.isSet(renderedContainerOpt);
    const bool renderedResizeWidthSet = parser.isSet(renderedResizeWidthOpt);
    const bool renderedResizeHeightSet = parser.isSet(renderedResizeHeightOpt);
    const bool renderedResizeHeightLockedSet =
        parser.isSet(renderedResizeHeightLockedOpt);
    const bool renderedFfmpegSet = parser.isSet(renderedFfmpegOpt);
    const bool renderedResizeOptionSet = renderedResizeWidthSet
                                      || renderedResizeHeightSet
                                      || renderedResizeHeightLockedSet;
    const bool renderedOptionSet = renderedCodecSet
                                || renderedContainerSet
                                || renderedResizeOptionSet
                                || renderedFfmpegSet;
    BatchRenderedVideoRenderSettings renderedSettings =
        batchRenderedVideoDefaultRenderSettings();
    QString renderedFfmpegExecutable;
    if( renderedOptionSet
     && parser.isSet(exportFormatOpt)
     && exportRequest.format == BatchExportFormat::Cdng )
    {
        BatchLogger::err(QStringLiteral("[BATCH] ERROR: rendered-video options require --export-format rendered-video or a rendered-video alias; omit them for cdng.\n\n"));
        BatchLogger::err(parser.helpText() + QStringLiteral("\n"));
        BatchLogger::shutdown();
        return 2;
    }
    if( renderedOptionSet && exportRequest.format == BatchExportFormat::Cdng )
        exportRequest.format = BatchExportFormat::RenderedVideo;
    if( renderedCodecSet )
    {
        bool ok = false;
        exportRequest.renderedCodec =
            batchRenderedVideoCodecFromString(parser.value(renderedCodecOpt), &ok);
        if( !ok )
        {
            BatchLogger::err(QStringLiteral("[BATCH] ERROR: --rendered-codec must be one of: h264, h265, hevc, prores.\n\n"));
            BatchLogger::err(parser.helpText() + QStringLiteral("\n"));
            BatchLogger::shutdown();
            return 2;
        }
    }
    if( renderedContainerSet )
    {
        bool ok = false;
        exportRequest.renderedContainer =
            batchRenderedVideoContainerFromString(parser.value(renderedContainerOpt), &ok);
        if( !ok )
        {
            BatchLogger::err(QStringLiteral("[BATCH] ERROR: --rendered-container must be one of: mov, mp4, mkv.\n\n"));
            BatchLogger::err(parser.helpText() + QStringLiteral("\n"));
            BatchLogger::shutdown();
            return 2;
        }
    }
    if( renderedResizeOptionSet )
    {
        if( !renderedResizeWidthSet )
        {
            BatchLogger::err(QStringLiteral("[BATCH] ERROR: --rendered-resize-width is required when using rendered resize options.\n\n"));
            BatchLogger::err(parser.helpText() + QStringLiteral("\n"));
            BatchLogger::shutdown();
            return 2;
        }

        bool ok = false;
        const int resizeWidth =
            parsePositiveBatchInteger(parser.value(renderedResizeWidthOpt), &ok);
        if( !ok )
        {
            BatchLogger::err(QStringLiteral("[BATCH] ERROR: --rendered-resize-width must be a positive integer.\n\n"));
            BatchLogger::err(parser.helpText() + QStringLiteral("\n"));
            BatchLogger::shutdown();
            return 2;
        }

        int resizeHeight = 0;
        if( renderedResizeHeightSet )
        {
            resizeHeight =
                parsePositiveBatchInteger(parser.value(renderedResizeHeightOpt), &ok);
            if( !ok )
            {
                BatchLogger::err(QStringLiteral("[BATCH] ERROR: --rendered-resize-height must be a positive integer.\n\n"));
                BatchLogger::err(parser.helpText() + QStringLiteral("\n"));
                BatchLogger::shutdown();
                return 2;
            }
        }
        else if( !renderedResizeHeightLockedSet )
        {
            BatchLogger::err(QStringLiteral("[BATCH] ERROR: --rendered-resize-height is required unless --rendered-resize-height-locked is set.\n\n"));
            BatchLogger::err(parser.helpText() + QStringLiteral("\n"));
            BatchLogger::shutdown();
            return 2;
        }

        renderedSettings = batchRenderedVideoRenderSettingsFromExplicitResize(
            true,
            resizeWidth,
            resizeHeight,
            renderedResizeHeightLockedSet);
        if( !renderedSettings.ready )
        {
            BatchLogger::err(QStringLiteral("[BATCH] ERROR: rendered-video resize settings are invalid. %1.\n\n")
                .arg(batchRenderedVideoRenderSettingsSummary(renderedSettings)));
            BatchLogger::err(parser.helpText() + QStringLiteral("\n"));
            BatchLogger::shutdown();
            return 2;
        }
    }
    if( renderedFfmpegSet )
    {
        renderedFfmpegExecutable = parser.value(renderedFfmpegOpt).trimmed();
        if( renderedFfmpegExecutable.isEmpty() )
        {
            BatchLogger::err(QStringLiteral("[BATCH] ERROR: --rendered-ffmpeg must not be empty.\n\n"));
            BatchLogger::err(parser.helpText() + QStringLiteral("\n"));
            BatchLogger::shutdown();
            return 2;
        }
    }
    const BatchExportFormat exportFormat =
        exportRequest.format;
    if( exportFormat == BatchExportFormat::Unknown )
    {
        BatchLogger::err(QStringLiteral("[BATCH] ERROR: --export-format must be cdng. Rendered-video E4 is not implemented yet.\n\n"));
        BatchLogger::err(parser.helpText() + QStringLiteral("\n"));
        BatchLogger::shutdown();
        return 2;
    }
    /* DEBAYER-ADVISOR-1: CDNG writes Bayer data and is never debayered, so the flag has nothing to apply there. */
    const bool debayerAdvisorApply = parser.isSet(debayerAdvisorApplyOpt);
    if( debayerAdvisorApply && exportFormat == BatchExportFormat::Cdng )
    {
        BatchLogger::err(QStringLiteral("[BATCH] ERROR: --debayer-advisor-apply requires a rendered export (--export-format rendered or a rendered-video alias); CDNG is never debayered.\n\n"));
        BatchLogger::err(parser.helpText() + QStringLiteral("\n"));
        BatchLogger::shutdown();
        return 2;
    }
    if( exportFormat == BatchExportFormat::RenderedVideo )
    {
        const BatchRenderedVideoFfmpegBinaryPlan ffmpegBinaryPlan =
            batchRenderedVideoFfmpegBinaryPlanFromRequestedName(
                renderedFfmpegExecutable);
        /* adversary e542ecc0 A1: a job's output is a destination folder, whatever its name holds */
        const BatchRenderedVideoJobPlan renderedPlan =
            batchRenderedVideoJobPlanFromRequest(
                inputPath,
                BatchRunner::renderedPlanningOutput(outputPath, BatchContext::hasJob()),
                exportRequest,
                renderedSettings,
                ffmpegBinaryPlan);
        if( !renderedPlan.requestValid )
        {
            BatchLogger::err(QStringLiteral("[BATCH] ERROR: rendered-video request is invalid. %1. %2.\n\n")
                .arg(batchExportFormatRequestSummary(renderedPlan.request))
                .arg(batchRenderedVideoRequestShapeError(renderedPlan.request)));
            BatchLogger::err(parser.helpText() + QStringLiteral("\n"));
            BatchLogger::shutdown();
            return 2;
        }
        if( !renderedPlan.targetReady )
        {
            BatchLogger::err(QStringLiteral("[BATCH] ERROR: rendered-video target is incomplete. %1. %2. Choose a rendered codec or container, for example --export-format h264, --export-format mp4, or --export-format prores.\n\n")
                .arg(batchExportFormatRequestSummary(renderedPlan.request))
                .arg(batchRenderedVideoTargetSummary(renderedPlan.target)));
            BatchLogger::err(parser.helpText() + QStringLiteral("\n"));
            BatchLogger::shutdown();
            return 2;
        }
        if( !renderedPlan.encoderReady )
        {
            BatchLogger::err(QStringLiteral("[BATCH] ERROR: rendered-video encoder preset is unavailable. %1. %2. %3.\n\n")
                .arg(batchExportFormatRequestSummary(renderedPlan.request))
                .arg(batchRenderedVideoTargetSummary(renderedPlan.target))
                .arg(batchRenderedVideoEncoderPresetSummary(renderedPlan.encoderPreset)));
            BatchLogger::err(parser.helpText() + QStringLiteral("\n"));
            BatchLogger::shutdown();
            return 2;
        }
        /* adversary e542ecc0 A1: a job's clips are named and refused one by one by BatchRunner (the run-level plan
         * names the output after the first clip, which the job may rename) */
        if( !renderedPlan.outputReady && !BatchContext::hasJob() )
        {
            BatchLogger::err(QStringLiteral("[BATCH] ERROR: rendered-video output path is invalid. %1. %2. %3. Choose an output directory or an explicit rendered file path ending in %4.\n\n")
                .arg(batchExportFormatRequestSummary(renderedPlan.request))
                .arg(batchRenderedVideoTargetSummary(renderedPlan.target))
                .arg(batchRenderedVideoOutputPlanSummary(renderedPlan.outputPlan))
                .arg(renderedPlan.target.extension));
            BatchLogger::err(parser.helpText() + QStringLiteral("\n"));
            BatchLogger::shutdown();
            return 2;
        }
        /* Statically complete rendered-video requests continue into
         * BatchRunner, which can inspect clip metadata and then fail closed
         * before any rendered frames or output directories are produced. */
    }
    if( parser.isSet(maxFramesOpt) )
    {
        bool ok = false;
        maxFrames = parser.value(maxFramesOpt).toUInt(&ok);
        if( !ok || maxFrames == 0 )
        {
            BatchLogger::err(QStringLiteral("[BATCH] ERROR: --max-frames must be a positive integer.\n\n"));
            BatchLogger::err(parser.helpText() + QStringLiteral("\n"));
            BatchLogger::shutdown();
            return 2;
        }
    }
    if( parser.isSet(cdngCodecOpt) && exportFormat == BatchExportFormat::Cdng )
    {
        bool ok = false;
        cdngCodecOffset = parseBatchCdngCodecOffset(parser.value(cdngCodecOpt), &ok);
        if( !ok )
        {
            BatchLogger::err(QStringLiteral("[BATCH] ERROR: --cdng-codec must be one of: uncompressed, lossless, fast-pass.\n\n"));
            BatchLogger::err(parser.helpText() + QStringLiteral("\n"));
            BatchLogger::shutdown();
            return 2;
        }
    }

    /* Store in BatchContext for global access */
    BatchContext::setBatchMode(true);
    BatchContext::setSkipErrors(skipErrors);
    BatchContext::setVerbose(verbose);
    BatchContext::setLogPath(logPath);
    BatchContext::setReceiptPath(receiptPath);
    BatchContext::setUseDefaultReceipt(useDefaultReceipt);
    BatchContext::setResumeEnabled(resume);
    BatchContext::setRawLevelsValidate(!parser.isSet(noRawLevelsValidateOpt));
    BatchContext::setMaxFrames(static_cast<uint32_t>(maxFrames));
    BatchContext::setCdngCodecOffset(cdngCodecOffset);
    BatchContext::setExportFormatRequest(exportRequest);
    BatchContext::setRenderedVideoRenderSettings(renderedSettings);
    BatchContext::setRenderedVideoFfmpegExecutable(renderedFfmpegExecutable);
    BatchContext::setDebayerAdvisorApply(debayerAdvisorApply);

    int exitCode = BatchRunner::run(inputPath, outputPath);
    BatchLogger::shutdown();
    return exitCode;
}

static int runPlaybackProfile(QApplication &app)
{
    if (hubHostPlaybackRefused()) return hub_host_playback_guard::kRefusalExitCode;
    QCommandLineParser parser;
    parser.setApplicationDescription(
        QStringLiteral("MLVApp headless playback profiler - steps frames through the real Qt playback path and writes JSON timings."));

    QCommandLineOption helpOpt(
        QStringList() << QStringLiteral("h") << QStringLiteral("help"),
        QStringLiteral("Show this help text and exit."));
    parser.addOption(helpOpt);

    parser.addOption(QCommandLineOption(
        QStringLiteral("profile-playback"),
        QStringLiteral("Run in headless playback profiling mode.")));

    const QCommandLineOption inputOpt(
        QStringList() << QStringLiteral("i") << QStringLiteral("input"),
        QStringLiteral("Input MLV file path."),
        QStringLiteral("path"));
    parser.addOption(inputOpt);

    const QCommandLineOption outputOpt(
        QStringList() << QStringLiteral("o") << QStringLiteral("output"),
        QStringLiteral("Output JSON file path."),
        QStringLiteral("path"));
    parser.addOption(outputOpt);

    const QCommandLineOption receiptOpt(
        QStringList() << QStringLiteral("r") << QStringLiteral("receipt"),
        QStringLiteral("Optional .marxml receipt to apply before profiling."),
        QStringLiteral("file"));
    parser.addOption(receiptOpt);

    const QCommandLineOption framesOpt(
        QStringLiteral("frames"),
        QStringLiteral("Number of frames to step through."),
        QStringLiteral("count"),
        QStringLiteral("16"));
    parser.addOption(framesOpt);

    const QCommandLineOption startFrameOpt(
        QStringLiteral("start-frame"),
        QStringLiteral("Zero-based first frame to render."),
        QStringLiteral("frame"),
        QStringLiteral("0"));
    parser.addOption(startFrameOpt);

    const QCommandLineOption frameStepOpt(
        QStringLiteral("frame-step"),
        QStringLiteral("Frame increment between profiled samples."),
        QStringLiteral("count"),
        QStringLiteral("1"));
    parser.addOption(frameStepOpt);

    const QCommandLineOption scopeOpt(
        QStringLiteral("scope"),
        QStringLiteral("Optional live scope during profiling: none, histogram, waveform, parade, vectorscope."),
        QStringLiteral("mode"),
        QStringLiteral("none"));
    parser.addOption(scopeOpt);

    const QCommandLineOption playbackDebayerOpt(
        QStringLiteral("playback-debayer"),
        QStringLiteral("Playback debayer policy for profiling: auto, receipt, none, simple, bilinear, lmmse, igv, amaze, ahd, rcd, dcb, amaze-cached."),
        QStringLiteral("mode"),
        QStringLiteral("auto"));
    parser.addOption(playbackDebayerOpt);

    const QCommandLineOption playbackProcessingOpt(
        QStringLiteral("playback-processing"),
        QStringLiteral("Playback processing policy for profiling: auto, receipt, subset."),
        QStringLiteral("mode"),
        QStringLiteral("auto"));
    parser.addOption(playbackProcessingOpt);

    const QCommandLineOption zebrasOpt(
        QStringLiteral("zebras"),
        QStringLiteral("Enable zebra overlay during profiling."));
    parser.addOption(zebrasOpt);

    const QCommandLineOption rawCacheOpt(
        QStringLiteral("raw-cache-mb"),
        QStringLiteral("Enable raw caching with this many MiB."),
        QStringLiteral("mebibytes"),
        QStringLiteral("0"));
    parser.addOption(rawCacheOpt);

    const QCommandLineOption cacheCpuOpt(
        QStringLiteral("cache-cpu-cores"),
        QStringLiteral("Cache worker cores when raw caching is enabled."),
        QStringLiteral("count"),
        QStringLiteral("1"));
    parser.addOption(cacheCpuOpt);

    const QCommandLineOption threadsOpt(
        QStringLiteral("threads"),
        QStringLiteral("Force MLVApp worker thread count via MLVAPP_FORCE_THREADS, or use auto to leave the worker count unforced."),
        QStringLiteral("count"),
        QStringLiteral("1"));
    parser.addOption(threadsOpt);

    const QCommandLineOption fastOpenOpt(
        QStringLiteral("fast-open"),
        QStringLiteral("Use the preview/open-for-preview path instead of a full open."));
    parser.addOption(fastOpenOpt);

    const QCommandLineOption gpuViewportOpt(
        QStringLiteral("gpu-viewport"),
        QStringLiteral("Enable the experimental OpenGL viewport path while profiling."));
    parser.addOption(gpuViewportOpt);

    const QCommandLineOption gpuPreviewProcessingOpt(
        QStringLiteral("gpu-preview-processing"),
        QStringLiteral("Preview-processing backend selection for the 16-bit GPU viewport path: auto, cpu, gpu. Selecting gpu implies --gpu-viewport."),
        QStringLiteral("backend"),
        QStringLiteral("auto"));
    parser.addOption(gpuPreviewProcessingOpt);

    const QCommandLineOption gpuBilinearDebayerOpt(
        QStringLiteral("gpu-bilinear-debayer"),
        QStringLiteral("Experimental bilinear debayer backend selection for the GPU preview-processing path: auto, cpu, gpu. Selecting gpu implies --gpu-viewport."),
        QStringLiteral("backend"),
        QStringLiteral("auto"));
    parser.addOption(gpuBilinearDebayerOpt);

    const QCommandLineOption gpuAmazeDebayerOpt(
        QStringLiteral("gpu-amaze-debayer"),
        QStringLiteral("Experimental AMaZE debayer backend selection for the GPU preview-processing path: auto, cpu, gpu. Selecting gpu implies --gpu-viewport and --gpu-preview-processing gpu, and falls back to CPU AMaZE if the CUDA backend is unavailable."),
        QStringLiteral("backend"),
        QStringLiteral("auto"));
    parser.addOption(gpuAmazeDebayerOpt);

    const QCommandLineOption showWindowOpt(
        QStringLiteral("show-window"),
        QStringLiteral("Show the main window while profiling instead of keeping it hidden."));
    parser.addOption(showWindowOpt);

    const QCommandLineOption waitForPaintOpt(
        QStringLiteral("wait-for-paint"),
        QStringLiteral("After each frameReady(), wait for the graphics viewport to receive a paint event and record paint latency. Implies --show-window."));
    parser.addOption(waitForPaintOpt);

    const QCommandLineOption exercisePlayActionOpt(
        QStringLiteral("exercise-play-action"),
        QStringLiteral("Toggle the real Play QAction and fail if frameReady/slider advance does not happen."));
    parser.addOption(exercisePlayActionOpt);

    const QCommandLineOption exerciseLookAssistToggleOpt(
        QStringLiteral("exercise-look-assist-toggle"),
        QStringLiteral("When Look Assist is enabled, click it off/on and verify the re-applied look matches the load-time look."));
    parser.addOption(exerciseLookAssistToggleOpt);

    const QCommandLineOption exerciseLookAssistSettleOpt(
        QStringLiteral("exercise-look-assist-settle"),
        QStringLiteral("When Look Assist is enabled, render the start frame and wait for Look Assist diagnostics before writing the profile JSON."));
    parser.addOption(exerciseLookAssistSettleOpt);

    const QCommandLineOption exerciseScaleFactorToggleOpt(
        QStringLiteral("exercise-scale-toggle"),
        QStringLiteral("Render at a reduced playback resolution, switch to Full res (1x) on the loaded clip, and verify the settled frame updates safely."));
    parser.addOption(exerciseScaleFactorToggleOpt);

    const QCommandLineOption exerciseScaleFactorToggleFromOpt(
        QStringLiteral("exercise-scale-toggle-from"),
        QStringLiteral("Starting playback scale factor for --exercise-scale-toggle (2 = Half res, 4 = Quarter res, 8 = 1/8 res). Supported values: 2, 4, or 8."),
        QStringLiteral("scale"),
        QStringLiteral("2"));
    parser.addOption(exerciseScaleFactorToggleFromOpt);

    const QCommandLineOption stageLogOpt(
        QStringLiteral("stage-log"),
        QStringLiteral("Optional stage timing log path. Also enables MLVAPP_STAGE_TIMING."),
        QStringLiteral("file"));
    parser.addOption(stageLogOpt);

    parser.process(app);

    QTextStream out(stdout);
    QTextStream err(stderr);

    if (parser.isSet(helpOpt))
    {
        out << parser.helpText() << "\n";
        return 0;
    }

    if (!parser.isSet(inputOpt) || !parser.isSet(outputOpt))
    {
        err << "[PROFILE] ERROR: --input and --output are required.\n\n";
        err << parser.helpText() << "\n";
        return 2;
    }

    bool ok = false;
    const int frameCount = parser.value(framesOpt).toInt(&ok);
    if (!ok || frameCount <= 0)
    {
        err << "[PROFILE] ERROR: --frames must be greater than 0.\n";
        return 2;
    }

    const int startFrame = parser.value(startFrameOpt).toInt(&ok);
    if (!ok || startFrame < 0)
    {
        err << "[PROFILE] ERROR: --start-frame must be 0 or greater.\n";
        return 2;
    }

    const int frameStep = parser.value(frameStepOpt).toInt(&ok);
    if (!ok || frameStep <= 0)
    {
        err << "[PROFILE] ERROR: --frame-step must be greater than 0.\n";
        return 2;
    }

    const uint64_t rawCacheMB = parser.value(rawCacheOpt).toULongLong(&ok);
    if (!ok)
    {
        err << "[PROFILE] ERROR: invalid --raw-cache-mb value.\n";
        return 2;
    }

    const int cacheCpuCores = parser.value(cacheCpuOpt).toInt(&ok);
    if (!ok || cacheCpuCores <= 0)
    {
        err << "[PROFILE] ERROR: --cache-cpu-cores must be greater than 0.\n";
        return 2;
    }

    const QString threadsValue = parser.value(threadsOpt).trimmed();
    const bool autoThreads = threadsValue.compare(QStringLiteral("auto"), Qt::CaseInsensitive) == 0
        || threadsValue == QStringLiteral("0");
    int forcedThreads = 1;
    if (!autoThreads)
    {
        forcedThreads = threadsValue.toInt(&ok);
        if (!ok || forcedThreads <= 0)
        {
            err << "[PROFILE] ERROR: --threads must be greater than 0 or set to auto.\n";
            return 2;
        }
    }

    bool scopeOk = false;
    const MainWindow::PlaybackProfileScope scope =
        parsePlaybackProfileScope(parser.value(scopeOpt), &scopeOk);
    if (!scopeOk)
    {
        err << "[PROFILE] ERROR: --scope must be one of none, histogram, waveform, parade, vectorscope.\n";
        return 2;
    }

    bool playbackDebayerOk = false;
    const MainWindow::PlaybackProfileDebayerRequest playbackDebayer =
        parsePlaybackProfileDebayerRequest(
            parser.value(playbackDebayerOpt),
            &playbackDebayerOk);
    if (!playbackDebayerOk)
    {
        err << "[PROFILE] ERROR: --playback-debayer must be one of auto, receipt, none, simple, bilinear, lmmse, igv, amaze, ahd, rcd, dcb, amaze-cached.\n";
        return 2;
    }

    bool playbackProcessingOk = false;
    const MainWindow::PlaybackProfileProcessingRequest playbackProcessing =
        parsePlaybackProfileProcessingRequest(
            parser.value(playbackProcessingOpt),
            &playbackProcessingOk);
    if (!playbackProcessingOk)
    {
        err << "[PROFILE] ERROR: --playback-processing must be one of auto, receipt, subset.\n";
        return 2;
    }

    bool gpuPreviewProcessingOk = false;
    GpuPreviewProcessingBackendRequest gpuPreviewProcessingBackend =
        parsePlaybackProfileGpuPreviewProcessingBackend(
            parser.value(gpuPreviewProcessingOpt),
            &gpuPreviewProcessingOk);
    if (!gpuPreviewProcessingOk)
    {
        err << "[PROFILE] ERROR: --gpu-preview-processing must be one of auto, cpu, gpu.\n";
        return 2;
    }

    bool gpuBilinearDebayerOk = false;
    const GpuBilinearDebayerBackendRequest gpuBilinearDebayerBackend =
        parsePlaybackProfileGpuBilinearDebayerBackend(
            parser.value(gpuBilinearDebayerOpt),
            &gpuBilinearDebayerOk);
    if (!gpuBilinearDebayerOk)
    {
        err << "[PROFILE] ERROR: --gpu-bilinear-debayer must be one of auto, cpu, gpu.\n";
        return 2;
    }

    bool gpuAmazeDebayerOk = false;
    const GpuAmazeDebayerBackendRequest gpuAmazeDebayerBackend =
        parsePlaybackProfileGpuAmazeDebayerBackend(
            parser.value(gpuAmazeDebayerOpt),
            &gpuAmazeDebayerOk);
    if (!gpuAmazeDebayerOk)
    {
        err << "[PROFILE] ERROR: --gpu-amaze-debayer must be one of auto, cpu, gpu.\n";
        return 2;
    }
    if (gpuAmazeDebayerBackend == GpuAmazeDebayerBackendRequest::Gpu)
    {
        if (gpuPreviewProcessingBackend == GpuPreviewProcessingBackendRequest::Cpu)
        {
            err << "[PROFILE] ERROR: --gpu-amaze-debayer gpu requires --gpu-preview-processing gpu or auto.\n";
            return 2;
        }
        gpuPreviewProcessingBackend = GpuPreviewProcessingBackendRequest::Gpu;
    }

    if (autoThreads)
    {
        qunsetenv("MLVAPP_FORCE_THREADS");
    }
    else
    {
        qputenv("MLVAPP_FORCE_THREADS", QByteArray::number(forcedThreads));
    }
    if (parser.isSet(gpuViewportOpt)
        || gpuPreviewProcessingBackend == GpuPreviewProcessingBackendRequest::Gpu)
    {
        qputenv("MLVAPP_EXPERIMENTAL_GL_VIEWPORT", QByteArrayLiteral("1"));
    }
    if (gpuBilinearDebayerBackend == GpuBilinearDebayerBackendRequest::Gpu)
    {
        qputenv("MLVAPP_EXPERIMENTAL_GL_VIEWPORT", QByteArrayLiteral("1"));
    }
    if (gpuAmazeDebayerBackend == GpuAmazeDebayerBackendRequest::Gpu)
    {
        qputenv("MLVAPP_EXPERIMENTAL_GL_VIEWPORT", QByteArrayLiteral("1"));
    }

    const int exerciseScaleToggleFrom = parser.value(exerciseScaleFactorToggleFromOpt).toInt(&ok);
    if (!ok || (exerciseScaleToggleFrom != 2 && exerciseScaleToggleFrom != 4 && exerciseScaleToggleFrom != 8))
    {
        err << "[PROFILE] ERROR: --exercise-scale-toggle-from must be 2, 4, or 8.\n";
        return 2;
    }

    const QString inputPath = QFileInfo(parser.value(inputOpt)).absoluteFilePath();
    const QString outputPath = QFileInfo(parser.value(outputOpt)).absoluteFilePath();
    const QString receiptPath = parser.value(receiptOpt).isEmpty()
        ? QString()
        : QFileInfo(parser.value(receiptOpt)).absoluteFilePath();
    const QString stageLogPath = parser.value(stageLogOpt).isEmpty()
        ? QString()
        : QFileInfo(parser.value(stageLogOpt)).absoluteFilePath();

    if (parser.isSet(stageLogOpt))
    {
        qputenv("MLVAPP_STAGE_TIMING", QByteArrayLiteral("1"));
        qputenv("MLVAPP_STAGE_TIMING_FILE", QDir::toNativeSeparators(stageLogPath).toLocal8Bit());
    }

    MainWindow::PlaybackProfileOptions options;
    options.inputPath = inputPath;
    options.receiptPath = receiptPath;
    options.outputPath = outputPath;
    options.startFrame = startFrame;
    options.frameCount = frameCount;
    options.frameStep = frameStep;
    options.workerThreads = forcedThreads;
    options.forceWorkerThreads = !autoThreads;
    options.rawCacheMB = rawCacheMB;
    options.cacheCpuCores = cacheCpuCores;
    options.zebras = parser.isSet(zebrasOpt);
    options.fastOpen = parser.isSet(fastOpenOpt);
    options.showWindow = parser.isSet(showWindowOpt) || parser.isSet(waitForPaintOpt);
    options.waitForPaint = parser.isSet(waitForPaintOpt);
    options.exercisePlayAction = parser.isSet(exercisePlayActionOpt);
    options.exerciseLookAssistSettle = parser.isSet(exerciseLookAssistSettleOpt);
    options.exerciseLookAssistToggle = parser.isSet(exerciseLookAssistToggleOpt);
    options.exerciseScaleFactorToggle = parser.isSet(exerciseScaleFactorToggleOpt);
    options.exerciseScaleFactorToggleFrom = exerciseScaleToggleFrom;
    options.scope = scope;
    options.playbackDebayer = playbackDebayer;
    options.playbackProcessing = playbackProcessing;
    options.gpuPreviewProcessingBackend = gpuPreviewProcessingBackend;
    options.gpuBilinearDebayerBackend = gpuBilinearDebayerBackend;
    options.gpuAmazeDebayerBackend = gpuAmazeDebayerBackend;

    QByteArray appName = QCoreApplication::applicationFilePath().toLocal8Bit();
    char *profileArgv[] = { appName.data(), nullptr };
    int profileArgc = 1;

    MainWindow window(profileArgc, profileArgv);
    window.hide();
    return window.runHeadlessPlaybackProfile(options);
}

static int runReceiptParity(QApplication &app)
{
    if (hubHostPlaybackRefused()) return hub_host_playback_guard::kRefusalExitCode;
    QCommandLineParser parser;
    parser.setApplicationDescription(
        QStringLiteral("MLVApp receipt parity - one frame through the GUI receipt path and through the headless batch engine, compared pixel by pixel."));
    parser.addOption(QCommandLineOption(QStringLiteral("receipt-parity"), QStringLiteral("Run the receipt parity check.")));
    const QCommandLineOption inputOpt(QStringList() << QStringLiteral("i") << QStringLiteral("input"),
                                      QStringLiteral("Input clip."), QStringLiteral("path"));
    const QCommandLineOption receiptOpt(QStringList() << QStringLiteral("r") << QStringLiteral("receipt"),
                                        QStringLiteral("Receipt (.marxml) to apply on both paths."), QStringLiteral("file"));
    const QCommandLineOption frameOpt(QStringLiteral("frame"), QStringLiteral("0-based frame index (default 0)."),
                                      QStringLiteral("index"), QStringLiteral("0"));
    const QCommandLineOption outputOpt(QStringList() << QStringLiteral("o") << QStringLiteral("output"),
                                       QStringLiteral("JSON report path, created as a new file (an existing file is refused, never replaced)."),
                                       QStringLiteral("path"));
    parser.addOption(inputOpt);
    parser.addOption(receiptOpt);
    parser.addOption(frameOpt);
    parser.addOption(outputOpt);
    parser.process(app);
    if( !parser.isSet(inputOpt) || !parser.isSet(receiptOpt) || !parser.isSet(outputOpt) )
    {
        QTextStream(stderr) << "[PARITY] ERROR: --input, --receipt and --output are required.\n";
        return 2;
    }
    /* r24 (hub ruling 2026-12-07 item 1): a file already at --output is never removed or replaced; it is refused before
     * the window is built (runReceiptParity checks again before it reads anything) */
    if( receipt_parity::outputPathTaken(parser.value(outputOpt)) )
    {
        QTextStream(stderr) << "[PARITY] ERROR: --output already exists; name a new report file: "
                            << parser.value(outputOpt) << "\n";
        return 2;
    }

    /* sol r3 A5: --frame abc, 1.5 or 4294967295 is refused (exit 2), never read as frame 0. */
    bool frameOk = false;
    const int frameIndex = parser.value(frameOpt).trimmed().toInt(&frameOk, 10);
    if( !frameOk || frameIndex < 0 )
    {
        QTextStream(stderr) << "[PARITY] ERROR: --frame must be a 0-based frame number, got '"
                            << parser.value(frameOpt) << "'.\n";
        return 2;
    }

    QByteArray appName = QCoreApplication::applicationFilePath().toLocal8Bit();
    char *parityArgv[] = { appName.data(), nullptr };
    int parityArgc = 1;
    MainWindow window(parityArgc, parityArgv);
    window.hide();
    return window.runReceiptParity(parser.value(inputOpt), parser.value(receiptOpt),
                                   frameIndex, parser.value(outputOpt));
}

static int runGuiPlaybackSmoke(QApplication &app)
{
    if (hubHostPlaybackRefused()) return hub_host_playback_guard::kRefusalExitCode;
    QCommandLineParser parser;
    parser.setApplicationDescription(
        QStringLiteral("MLVApp visible GUI playback smoke test - opens a clip, lets the normal GUI settle, then toggles the real Play action."));

    QCommandLineOption helpOpt(
        QStringList() << QStringLiteral("h") << QStringLiteral("help"),
        QStringLiteral("Show this help text and exit."));
    parser.addOption(helpOpt);

    parser.addOption(QCommandLineOption(
        QStringLiteral("gui-smoke-playback"),
        QStringLiteral("Run in visible GUI playback smoke mode.")));

    const QCommandLineOption inputOpt(
        QStringList() << QStringLiteral("i") << QStringLiteral("input"),
        QStringLiteral("Input MLV file path."),
        QStringLiteral("path"));
    parser.addOption(inputOpt);

    const QCommandLineOption receiptOpt(
        QStringList() << QStringLiteral("r") << QStringLiteral("receipt"),
        QStringLiteral("Optional .marxml receipt to apply before playback."),
        QStringLiteral("file"));
    parser.addOption(receiptOpt);

    const QCommandLineOption secondsOpt(
        QStringLiteral("seconds"),
        QStringLiteral("Seconds to play the clip after settling."),
        QStringLiteral("seconds"),
        QStringLiteral("8"));
    parser.addOption(secondsOpt);

    const QCommandLineOption startFrameOpt(
        QStringLiteral("start-frame"),
        QStringLiteral("Zero-based first frame to seek before GUI smoke playback."),
        QStringLiteral("frame"),
        QStringLiteral("0"));
    parser.addOption(startFrameOpt);

    const QCommandLineOption presentedFramesOpt(
        QStringLiteral("presented-frames"),
        QStringLiteral("Stop after exactly this many fresh presented frames; --seconds remains a fail-closed timeout. Zero keeps time-based behavior."),
        QStringLiteral("count"),
        QStringLiteral("0"));
    parser.addOption(presentedFramesOpt);

    const QCommandLineOption dropFrameModeOpt(
        QStringLiteral("drop-frame-mode"),
        QStringLiteral("Force timeline pacing during GUI smoke playback: persisted, on, or off."),
        QStringLiteral("mode"),
        QStringLiteral("persisted"));
    parser.addOption(dropFrameModeOpt);

    const QCommandLineOption settleOpt(
        QStringLiteral("settle-ms"),
        QStringLiteral("Milliseconds to let the GUI settle after opening the clip and before pressing Play."),
        QStringLiteral("milliseconds"),
        QStringLiteral("2500"));
    parser.addOption(settleOpt);

    const QCommandLineOption settleCpuOpt(
        QStringLiteral("settle-cpu-percent"),
        QStringLiteral("After --settle-ms, keep waiting until MLVApp CPU stays at or below this percent of total system CPU. Use a negative value to disable."),
        QStringLiteral("percent"),
        QStringLiteral("10"));
    parser.addOption(settleCpuOpt);

    const QCommandLineOption settleCpuStableOpt(
        QStringLiteral("settle-cpu-stable-ms"),
        QStringLiteral("CPU-settle duration required after --settle-ms."),
        QStringLiteral("milliseconds"),
        QStringLiteral("1000"));
    parser.addOption(settleCpuStableOpt);

    const QCommandLineOption settleCpuMaxOpt(
        QStringLiteral("settle-cpu-max-ms"),
        QStringLiteral("Maximum total settle wait before playback starts."),
        QStringLiteral("milliseconds"),
        QStringLiteral("45000"));
    parser.addOption(settleCpuMaxOpt);

    const QCommandLineOption screenshotOutputOpt(
        QStringLiteral("screenshot-output"),
        QStringLiteral("Optional PNG path for an app-internal presented playback frame screenshot."),
        QStringLiteral("path"));
    parser.addOption(screenshotOutputOpt);

    const QCommandLineOption windowScreenshotOutputOpt(
        QStringLiteral("window-screenshot-output"),
        QStringLiteral("Optional PNG path for a full GUI window screenshot including the status bar."),
        QStringLiteral("path"));
    parser.addOption(windowScreenshotOutputOpt);

    const QCommandLineOption contactSheetDirOpt(
        QStringLiteral("contact-sheet-dir"),
        QStringLiteral("Optional directory for a contact sheet: N presented frames (PNG + JSON sidecar each), grabbed DURING the measured Play as it presents them (evenly spaced in its play window; no replay). Each grab's readback cost is recorded (grab_ms) and the files are written after the Play stops. Sidecars record playback_path=true. Requires --contact-sheet-frames."),
        QStringLiteral("dir"));
    parser.addOption(contactSheetDirOpt);

    const QCommandLineOption contactSheetFramesOpt(
        QStringLiteral("contact-sheet-frames"),
        QStringLiteral("Number of evenly spaced frames to grab for --contact-sheet-dir. Requires --contact-sheet-dir."),
        QStringLiteral("count"),
        QStringLiteral("0"));
    parser.addOption(contactSheetFramesOpt);

    const QCommandLineOption contactSheetSeekModeOpt(
        QStringLiteral("contact-sheet-seek-mode"),
        QStringLiteral("Explicit alternative to the default in-pass contact sheet: grabs frames by pausing/seeking after playback stops. A seeked frame is rendered by a different, non-playback path and can show a different look; sidecars from this mode record playback_path=false."));
    parser.addOption(contactSheetSeekModeOpt);

    const QCommandLineOption contactSheetSeekDirOpt(
        QStringLiteral("contact-sheet-seek-dir"),
        QStringLiteral("Keep the default in-pass contact sheet AND write a paired seek capture of the same presented frames to this directory after playback stops (never plays; its sidecars record playback_path=false). Requires --contact-sheet-dir without --contact-sheet-seek-mode."),
        QStringLiteral("dir"));
    parser.addOption(contactSheetSeekDirOpt);

    const QCommandLineOption contactSheetSeekFramesOpt(
        QStringLiteral("contact-sheet-seek-frames"),
        QStringLiteral("Comma-separated, strictly ascending 0-based display_frame indices (1-60, exactly --contact-sheet-frames of them) for the seek capture (--contact-sheet-seek-dir or --contact-sheet-seek-mode). Each still must show its requested frame or the run fails (exit 14). Never plays."),
        QStringLiteral("list"));
    parser.addOption(contactSheetSeekFramesOpt);

    const QCommandLineOption visualCaptureDirOpt(
        QStringLiteral("visual-capture-dir"),
        QStringLiteral("Optional directory for a post-measurement visual capture: after the measured Play has reached its own stop and its summary is written, Play continues UNTIMED for about 3 s while the window is captured (PrintWindow, PW_RENDERFULLCONTENT) 6 times, then once the instant Play is paused, then once more after the same frame is re-rendered by the paused full-quality path. Writes PNGs and visual.json. Never inside the measured interval."),
        QStringLiteral("dir"));
    parser.addOption(visualCaptureDirOpt);

    const QCommandLineOption scopeOpt(
        QStringLiteral("scope"),
        QStringLiteral("Force a live scope during the smoke: none, histogram, waveform, parade, vectorscope. If omitted, the user's persisted GUI state is used."),
        QStringLiteral("mode"));
    parser.addOption(scopeOpt);

    const QCommandLineOption playbackDebayerOpt(
        QStringLiteral("playback-debayer"),
        QStringLiteral("Force playback debayer during the smoke: auto, receipt, none, simple, bilinear, lmmse, igv, amaze, ahd, rcd, dcb, amaze-cached. If omitted, the user's persisted GUI state is used."),
        QStringLiteral("mode"),
        QStringLiteral("auto"));
    parser.addOption(playbackDebayerOpt);

    const QCommandLineOption playbackProcessingOpt(
        QStringLiteral("playback-processing"),
        QStringLiteral("Force playback processing during the smoke: receipt or subset. Defaults to subset to match the existing GUI smoke lane."),
        QStringLiteral("mode"),
        QStringLiteral("subset"));
    parser.addOption(playbackProcessingOpt);

    const QCommandLineOption gpuViewportOpt(
        QStringLiteral("gpu-viewport"),
        QStringLiteral("Enable the experimental OpenGL viewport path during the smoke."));
    parser.addOption(gpuViewportOpt);

    const QCommandLineOption gpuPreviewProcessingOpt(
        QStringLiteral("gpu-preview-processing"),
        QStringLiteral("Preview-processing backend selection for the 16-bit GPU viewport path: auto, cpu, gpu. Selecting gpu implies --gpu-viewport."),
        QStringLiteral("backend"),
        QStringLiteral("auto"));
    parser.addOption(gpuPreviewProcessingOpt);

    const QCommandLineOption gpuBilinearDebayerOpt(
        QStringLiteral("gpu-bilinear-debayer"),
        QStringLiteral("Experimental bilinear debayer backend selection for the GPU preview-processing path: auto, cpu, gpu. Selecting gpu implies --gpu-viewport."),
        QStringLiteral("backend"),
        QStringLiteral("auto"));
    parser.addOption(gpuBilinearDebayerOpt);

    const QCommandLineOption gpuAmazeDebayerOpt(
        QStringLiteral("gpu-amaze-debayer"),
        QStringLiteral("Experimental AMaZE debayer backend selection for the GPU preview-processing path: auto, cpu, gpu. Selecting gpu implies --gpu-viewport and --gpu-preview-processing gpu."),
        QStringLiteral("backend"),
        QStringLiteral("auto"));
    parser.addOption(gpuAmazeDebayerOpt);

    const QCommandLineOption gpuAmazeTexturePresentOpt(
        QStringLiteral("gpu-amaze-texture-present"),
        QStringLiteral("Request experimental AMaZE CUDA-to-GL texture presentation during the smoke. Requires the GPU AMaZE selector chain to become active."));
    parser.addOption(gpuAmazeTexturePresentOpt);

    const QCommandLineOption noLookAssistOpt(
        QStringLiteral("no-look-assist"),
        QStringLiteral("Disable Look Assist during this GUI smoke run."));
    parser.addOption(noLookAssistOpt);

    const QCommandLineOption loopPlaybackOpt(
        QStringLiteral("loop"),
        QStringLiteral("REFUSED (owner rule 2026-09-30): no venue playback may loop. Kept declared only so the refusal is typed instead of 'unknown option'."));
    parser.addOption(loopPlaybackOpt);

    // PLAYBACK-CLIP-LENGTH-ENFORCE-1 round 2: a probe that proves the app launches and opens the clip
    // WITHOUT ever calling Play (the old launch-only probe still played the whole window).
    const QCommandLineOption launchOnlyOpt(
        QStringLiteral("launch-only"),
        QStringLiteral("Open the clip and exit without ever calling Play (a launch probe: zero presented playback frames)."));
    parser.addOption(launchOnlyOpt);

    const QCommandLineOption windowedOpt(
        QStringLiteral("windowed"),
        QStringLiteral("Place the window on the chosen target display and maximize it there instead of going full screen (default: full screen)."));
    parser.addOption(windowedOpt);

    // UM-DISPLAY-SELECT-AND-LOG-1 round 1c: a per-venue name substring (case-insensitive,
    // matched against QScreen name/model/manufacturer), used ONLY as a tie-break among the
    // displays already tied for the most physical pixels -- real resolution always wins
    // first. Empty (the default) means no preference. See choosePlaybackSmokeDisplayTarget().
    // A value starting with \\.\ is a GDI device name (\\.\DISPLAYn) compared for equality against
    // the device the app DERIVES per screen (DisplayDeviceMapping.h) -- QScreen::name() is the EDID
    // friendly name on a monitor that has one, not the GDI name (UM-DISPLAY-QT-WINDOWS-MAPPING-PROOF-1).
    const QCommandLineOption displayPreferOpt(
        QStringLiteral("display-prefer"),
        QStringLiteral("Case-insensitive substring (matched against name/model/manufacturer), or a Windows GDI device name (\\\\.\\DISPLAYn) compared for equality with the device derived for each screen, that tie-breaks among displays already tied for the most physical pixels. No effect on the pixel comparison itself."),
        QStringLiteral("substring"));
    parser.addOption(displayPreferOpt);

    const QCommandLineOption exerciseClipLifecycleStressOpt(
        QStringLiteral("exercise-clip-lifecycle-stress"),
        QStringLiteral("During GUI smoke playback, seek, switch clips, close/unload, and reopen to validate clip lifecycle handoff."));
    parser.addOption(exerciseClipLifecycleStressOpt);

    const QCommandLineOption stressSwitchInputOpt(
        QStringLiteral("stress-switch-input"),
        QStringLiteral("Second MLV file path used by --exercise-clip-lifecycle-stress. Defaults to --input."),
        QStringLiteral("path"));
    parser.addOption(stressSwitchInputOpt);

    const QCommandLineOption stressSwitchAtMsOpt(
        QStringLiteral("stress-switch-at-ms"),
        QStringLiteral("Elapsed playback milliseconds before the lifecycle stress sequence starts. The switch stops Play, so it must be at least the clip's play floor (20000; 10000 for a clip of 50 fps or more)."),
        QStringLiteral("milliseconds"),
        QStringLiteral("20000"));
    parser.addOption(stressSwitchAtMsOpt);

    const QCommandLineOption stressSeekFrameOpt(
        QStringLiteral("stress-seek-frame"),
        QStringLiteral("Frame requested during each lifecycle stress seek step."),
        QStringLiteral("frame"),
        QStringLiteral("8"));
    parser.addOption(stressSeekFrameOpt);

    const QCommandLineOption enablePhase3QualityModesOpt(
        QStringLiteral("enable-phase3-quality-modes"),
        QStringLiteral("Allow unattended Phase 3 quality-mode selection during this GUI smoke run."));
    parser.addOption(enablePhase3QualityModesOpt);

    const QCommandLineOption zebrasOpt(
        QStringLiteral("zebras"),
        QStringLiteral("Force zebra overlay on during the smoke."));
    parser.addOption(zebrasOpt);

    const QCommandLineOption noZebrasOpt(
        QStringLiteral("no-zebras"),
        QStringLiteral("Force zebra overlay off during the smoke."));
    parser.addOption(noZebrasOpt);

    const QCommandLineOption stageLogOpt(
        QStringLiteral("stage-log"),
        QStringLiteral("Optional stage timing log path. Also enables MLVAPP_STAGE_TIMING."),
        QStringLiteral("file"));
    parser.addOption(stageLogOpt);

    parser.process(app);

    QTextStream out(stdout);
    QTextStream err(stderr);

    if (parser.isSet(helpOpt))
    {
        out << parser.helpText() << "\n";
        return 0;
    }

    // PLAYBACK-CLIP-LENGTH-ENFORCE-1 round 2: looping is refused HERE, in the app, so a launch that never
    // went through run-release-gui-smoke.ps1 (a direct exe launch) cannot loop a short clip either.
    if (parser.isSet(loopPlaybackOpt))
    {
        err << "[GUI-SMOKE] ERROR: --loop is refused: no venue playback may loop a clip (owner rule 2026-09-30).\n";
        return 2;
    }

    if (!parser.isSet(inputOpt))
    {
        err << "[GUI-SMOKE] ERROR: --input is required.\n\n";
        err << parser.helpText() << "\n";
        return 2;
    }

    bool ok = false;
    const double seconds = parser.value(secondsOpt).toDouble(&ok);
    // GUI-SMOKE-ARG-RANGE-OVERFLOW-1 (#881 pass 6 A7): durationMs below is an int; NaN, +-inf and any value whose
    // milliseconds do not fit it are refused here instead of reaching qRound (2147483.648 gave 2147483648).
    // r1 (adversary A1): first, so a decimal overflow (1e309: Qt gives ok=false and an infinity), -inf or
    // -2147483.649 is refused by this typed reason, not as "must be greater than 0".
    if (!playback_frame_range::smokeSecondsFitDurationMs(seconds))
    {
        err << "[GUI-SMOKE] ERROR: SECONDS_OUT_OF_RANGE (--seconds=" << parser.value(secondsOpt).trimmed()
            << ": its milliseconds must be finite and round to an int, at most 2147483647).\n";
        return 2;
    }
    if (!ok || seconds <= 0.0)
    {
        err << "[GUI-SMOKE] ERROR: --seconds must be greater than 0.\n";
        return 2;
    }
    // PLAYBACK-CLIP-LENGTH-ENFORCE-2 round 2 (hub ruling): --seconds IS the play window (the measured Play is
    // stopped after it), so it must itself reach the floor -- refused here, typed and before any window.
    // HFR-10S-1: the clip is not open yet, so this refuses what NO clip could admit (the lowest floor, an HFR
    // clip's); runGuiPlaybackSmoke applies the clip's own floor (minPlayWindowSeconds of its native fps) before Play.
    if (seconds + 1e-9 < playback_frame_range::kLowestMinPlayWindowSeconds)
    {
        err << "[GUI-SMOKE] ERROR: PLAY_DURATION_TOO_SHORT (--seconds=" << seconds
            << " window=" << playback_frame_range::kLowestMinPlayWindowSeconds << ")\n";
        return 14;
    }

    const int settleMs = parser.value(settleOpt).toInt(&ok);
    if (!ok || settleMs < 0)
    {
        err << "[GUI-SMOKE] ERROR: --settle-ms must be 0 or greater.\n";
        return 2;
    }

    const int startFrame = parser.value(startFrameOpt).toInt(&ok);
    if (!ok || startFrame < 0)
    {
        err << "[GUI-SMOKE] ERROR: --start-frame must be 0 or greater.\n";
        return 2;
    }

    const int targetPresentedFrames =
        parser.value(presentedFramesOpt).toInt(&ok);
    if (!ok || targetPresentedFrames < 0)
    {
        err << "[GUI-SMOKE] ERROR: --presented-frames must be 0 or greater.\n";
        return 2;
    }

    const int contactSheetFrames = parser.value(contactSheetFramesOpt).toInt(&ok);
    if (!ok || contactSheetFrames < 0)
    {
        err << "[GUI-SMOKE] ERROR: --contact-sheet-frames must be 0 or greater.\n";
        return 2;
    }
    const bool contactSheetDirSet =
        parser.isSet(contactSheetDirOpt) && !parser.value(contactSheetDirOpt).isEmpty();
    if (contactSheetDirSet != (contactSheetFrames > 0))
    {
        err << "[GUI-SMOKE] ERROR: --contact-sheet-dir and --contact-sheet-frames (> 0) must be set together.\n";
        return 2;
    }

    const QString dropFrameMode =
        parser.value(dropFrameModeOpt).trimmed().toLower();
    if (dropFrameMode != QStringLiteral("persisted")
     && dropFrameMode != QStringLiteral("on")
     && dropFrameMode != QStringLiteral("off"))
    {
        err << "[GUI-SMOKE] ERROR: --drop-frame-mode must be one of persisted, on, off.\n";
        return 2;
    }

    const double settleCpuPercent = parser.value(settleCpuOpt).toDouble(&ok);
    if (!ok)
    {
        err << "[GUI-SMOKE] ERROR: --settle-cpu-percent must be numeric.\n";
        return 2;
    }

    const int settleCpuStableMs = parser.value(settleCpuStableOpt).toInt(&ok);
    if (!ok || settleCpuStableMs < 0)
    {
        err << "[GUI-SMOKE] ERROR: --settle-cpu-stable-ms must be 0 or greater.\n";
        return 2;
    }

    const int settleCpuMaxMs = parser.value(settleCpuMaxOpt).toInt(&ok);
    if (!ok || settleCpuMaxMs < settleMs)
    {
        err << "[GUI-SMOKE] ERROR: --settle-cpu-max-ms must be at least --settle-ms.\n";
        return 2;
    }

    const int stressSwitchAtMs = parser.value(stressSwitchAtMsOpt).toInt(&ok);
    if (!ok || stressSwitchAtMs < 0)
    {
        err << "[GUI-SMOKE] ERROR: --stress-switch-at-ms must be 0 or greater.\n";
        return 2;
    }
    // ENFORCE-2 round 2 (sol B2): the lifecycle stress switch STOPS Play on the first clip; before the floor it
    // would end a Play shorter than the floor. Refused up front when the mode is requested (HFR-10S-1: below the
    // lowest floor any clip has; runGuiPlaybackSmoke applies the clip's own floor once it is open).
    if (parser.isSet(exerciseClipLifecycleStressOpt)
        && !playback_frame_range::stressSwitchReachesFloor(stressSwitchAtMs, playback_frame_range::kLowestMinPlayWindowSeconds))
    {
        err << "[GUI-SMOKE] ERROR: PLAY_DURATION_TOO_SHORT (--stress-switch-at-ms=" << stressSwitchAtMs
            << " must be >= " << playback_frame_range::kLowestMinPlayWindowSeconds * 1000.0 << ")\n";
        return 14;
    }
    if (parser.isSet(exerciseClipLifecycleStressOpt)
        && static_cast<double>(stressSwitchAtMs) > seconds * 1000.0)
    {
        err << "[GUI-SMOKE] ERROR: --stress-switch-at-ms=" << stressSwitchAtMs
            << " is after the end of the --seconds=" << seconds << " play window; the switch would never happen.\n";
        return 2;
    }

    const int stressSeekFrame = parser.value(stressSeekFrameOpt).toInt(&ok);
    if (!ok || stressSeekFrame < 0)
    {
        err << "[GUI-SMOKE] ERROR: --stress-seek-frame must be 0 or greater.\n";
        return 2;
    }

    MainWindow::PlaybackProfileScope scope = MainWindow::PlaybackProfileScope::None;
    bool scopeOk = true;
    if (parser.isSet(scopeOpt))
    {
        scope = parsePlaybackProfileScope(parser.value(scopeOpt), &scopeOk);
    }
    if (!scopeOk)
    {
        err << "[GUI-SMOKE] ERROR: --scope must be one of none, histogram, waveform, parade, vectorscope.\n";
        return 2;
    }

    bool playbackDebayerOk = false;
    const MainWindow::PlaybackProfileDebayerRequest playbackDebayer =
        parsePlaybackProfileDebayerRequest(
            parser.value(playbackDebayerOpt),
            &playbackDebayerOk);
    if (!playbackDebayerOk)
    {
        err << "[GUI-SMOKE] ERROR: --playback-debayer must be one of auto, receipt, none, simple, bilinear, lmmse, igv, amaze, ahd, rcd, dcb, amaze-cached.\n";
        return 2;
    }

    bool playbackProcessingOk = false;
    const MainWindow::PlaybackProfileProcessingRequest playbackProcessing =
        parsePlaybackProfileProcessingRequest(
            parser.value(playbackProcessingOpt),
            &playbackProcessingOk);
    if (!playbackProcessingOk)
    {
        err << "[GUI-SMOKE] ERROR: --playback-processing must be one of auto, receipt, subset.\n";
        return 2;
    }

    bool gpuPreviewProcessingOk = false;
    GpuPreviewProcessingBackendRequest gpuPreviewProcessingBackend =
        parsePlaybackProfileGpuPreviewProcessingBackend(
            parser.value(gpuPreviewProcessingOpt),
            &gpuPreviewProcessingOk);
    if (!gpuPreviewProcessingOk)
    {
        err << "[GUI-SMOKE] ERROR: --gpu-preview-processing must be one of auto, cpu, gpu.\n";
        return 2;
    }

    bool gpuBilinearDebayerOk = false;
    const GpuBilinearDebayerBackendRequest gpuBilinearDebayerBackend =
        parsePlaybackProfileGpuBilinearDebayerBackend(
            parser.value(gpuBilinearDebayerOpt),
            &gpuBilinearDebayerOk);
    if (!gpuBilinearDebayerOk)
    {
        err << "[GUI-SMOKE] ERROR: --gpu-bilinear-debayer must be one of auto, cpu, gpu.\n";
        return 2;
    }

    bool gpuAmazeDebayerOk = false;
    const GpuAmazeDebayerBackendRequest gpuAmazeDebayerBackend =
        parsePlaybackProfileGpuAmazeDebayerBackend(
            parser.value(gpuAmazeDebayerOpt),
            &gpuAmazeDebayerOk);
    if (!gpuAmazeDebayerOk)
    {
        err << "[GUI-SMOKE] ERROR: --gpu-amaze-debayer must be one of auto, cpu, gpu.\n";
        return 2;
    }
    if (gpuAmazeDebayerBackend == GpuAmazeDebayerBackendRequest::Gpu)
    {
        if (gpuPreviewProcessingBackend == GpuPreviewProcessingBackendRequest::Cpu)
        {
            err << "[GUI-SMOKE] ERROR: --gpu-amaze-debayer gpu requires --gpu-preview-processing gpu or auto.\n";
            return 2;
        }
        gpuPreviewProcessingBackend = GpuPreviewProcessingBackendRequest::Gpu;
    }

    if (parser.isSet(gpuViewportOpt)
        || gpuPreviewProcessingBackend == GpuPreviewProcessingBackendRequest::Gpu
        || gpuBilinearDebayerBackend == GpuBilinearDebayerBackendRequest::Gpu
        || gpuAmazeDebayerBackend == GpuAmazeDebayerBackendRequest::Gpu)
    {
        qputenv("MLVAPP_EXPERIMENTAL_GL_VIEWPORT", QByteArrayLiteral("1"));
    }
    if (parser.isSet(gpuAmazeTexturePresentOpt))
    {
        qputenv("MLVAPP_EXPERIMENTAL_GPU_AMAZE_TEXTURE_PRESENT", QByteArrayLiteral("1"));
    }
    if (parser.isSet(enablePhase3QualityModesOpt))
    {
        qputenv("MLVAPP_PLAYBACK_PHASE3_UNATTENDED", QByteArrayLiteral("1"));
    }

    const QString stageLogPath = parser.value(stageLogOpt).isEmpty()
        ? QString()
        : QFileInfo(parser.value(stageLogOpt)).absoluteFilePath();
    if (parser.isSet(stageLogOpt))
    {
        qputenv("MLVAPP_STAGE_TIMING", QByteArrayLiteral("1"));
        qputenv("MLVAPP_STAGE_TIMING_FILE", QDir::toNativeSeparators(stageLogPath).toLocal8Bit());
    }

    if (parser.isSet(zebrasOpt) && parser.isSet(noZebrasOpt))
    {
        err << "[GUI-SMOKE] ERROR: use only one of --zebras or --no-zebras.\n";
        return 2;
    }

    MainWindow::GuiPlaybackSmokeOptions options;
    options.inputPath = QFileInfo(parser.value(inputOpt)).absoluteFilePath();
    options.receiptPath = parser.value(receiptOpt).isEmpty()
        ? QString()
        : QFileInfo(parser.value(receiptOpt)).absoluteFilePath();
    options.startFrame = startFrame;
    options.durationMs = qRound(seconds * 1000.0);
    options.targetPresentedFrames = targetPresentedFrames;
    options.settleMs = settleMs;
    options.settleCpuPercent = settleCpuPercent;
    options.settleCpuStableMs = settleCpuStableMs;
    options.settleCpuMaxMs = settleCpuMaxMs;
    options.screenshotOutputPath = parser.value(screenshotOutputOpt).isEmpty()
        ? QString()
        : QFileInfo(parser.value(screenshotOutputOpt)).absoluteFilePath();
    options.windowScreenshotOutputPath = parser.value(windowScreenshotOutputOpt).isEmpty()
        ? QString()
        : QFileInfo(parser.value(windowScreenshotOutputOpt)).absoluteFilePath();
    options.contactSheetDir = contactSheetDirSet
        ? QFileInfo(parser.value(contactSheetDirOpt)).absoluteFilePath()
        : QString();
    options.contactSheetFrames = contactSheetFrames;
    options.contactSheetSeekMode = parser.isSet(contactSheetSeekModeOpt);
    if (parser.isSet(contactSheetSeekDirOpt))
    {
        if (!contactSheetDirSet || options.contactSheetSeekMode)
        {
            err << "[GUI-SMOKE] ERROR: --contact-sheet-seek-dir pairs a seek capture with the in-pass "
                   "--contact-sheet-dir capture; it needs --contact-sheet-dir and cannot be combined "
                   "with --contact-sheet-seek-mode.\n";
            return 2;
        }
        options.contactSheetSeekDir = QFileInfo(parser.value(contactSheetSeekDirOpt)).absoluteFilePath();
        // r2 (adversary A2): the seek capture writes frame-NN.png/json too, so one directory would overwrite
        // the in-pass sheet while both written counts still pass.
#ifdef Q_OS_WIN
        const Qt::CaseSensitivity seekDirCase = Qt::CaseInsensitive;
#else
        const Qt::CaseSensitivity seekDirCase = Qt::CaseSensitive;
#endif
        if (QDir::cleanPath(options.contactSheetSeekDir).compare(QDir::cleanPath(options.contactSheetDir), seekDirCase) == 0)
        {
            err << "[GUI-SMOKE] ERROR: --contact-sheet-seek-dir must differ from --contact-sheet-dir "
                   "(the seek capture would overwrite the in-pass frames): SEEK_DIR_SAME_AS_CONTACT_SHEET_DIR\n";
            return 2;
        }
    }
    // CONTACT-SHEET-SEEK-FRAME-LIST-APP-1: explicit seek targets. Refused (exit 2) unless a seek capture
    // is asked for and the list parses; the frames are checked against the clip before the measured Play.
    if (parser.isSet(contactSheetSeekFramesOpt))
    {
        std::vector<int> seekFrames;
        std::string errorToken;
        if (options.contactSheetSeekDir.isEmpty() && !options.contactSheetSeekMode)
        {
            err << "[GUI-SMOKE] ERROR: --contact-sheet-seek-frames needs a seek capture "
                   "(--contact-sheet-seek-dir or --contact-sheet-seek-mode): SEEK_FRAMES_NO_SEEK_CAPTURE\n";
            return 2;
        }
        if (!playback_frame_range::parseContactSheetSeekFrameList(
                parser.value(contactSheetSeekFramesOpt).toStdString(), contactSheetFrames, &seekFrames, &errorToken))
        {
            err << "[GUI-SMOKE] ERROR: --contact-sheet-seek-frames is invalid: "
                << QString::fromStdString(errorToken) << "\n";
            return 2;
        }
        for (const int frame : seekFrames)
            options.contactSheetSeekFrames.append(frame);
    }
    // r3 (sol B1): a string is not an identity. A junction, symlink or subst alias of the in-pass directory
    // passes the string check above, so the directories are compared on disk. Only proven distinct, non-nested
    // directories go on; anything unprovable fails closed.
    // r5 (opus key3 r4): this runs after every other argument check, and it removes each directory it created
    // whatever the answer (the capture creates its own), so a refused run leaves no new directory behind.
    if (!options.contactSheetSeekDir.isEmpty())
    {
        const output_dir_identity::DirComparison seekDirIdentity =
            output_dir_identity::prepareSeparateDirectories(options.contactSheetSeekDir, options.contactSheetDir);
        if (seekDirIdentity.relation != output_dir_identity::DirRelation::Distinct)
        {
            const char *seekDirToken =
                seekDirIdentity.relation == output_dir_identity::DirRelation::Same
                    ? "SEEK_DIR_SAME_IDENTITY_AS_CONTACT_SHEET_DIR"
                    : ( seekDirIdentity.relation == output_dir_identity::DirRelation::Unknown
                            ? "SEEK_DIR_IDENTITY_UNKNOWN"
                            : "SEEK_DIR_NESTED_WITH_CONTACT_SHEET_DIR" );
            err << "[GUI-SMOKE] ERROR: --contact-sheet-seek-dir must be a separate directory from "
                   "--contact-sheet-dir on disk: " << seekDirToken
                << " contact_sheet_dir=" << options.contactSheetDir
                << " seek_dir=" << options.contactSheetSeekDir << " " << seekDirIdentity.detail << "\n";
            return 2;
        }
        // r5 (adversary pass 7 A2): an accepted run still names a directory the check made but could not remove.
        if (seekDirIdentity.detail.contains(QStringLiteral("cleanup_left=")))
        {
            err << "[GUI-SMOKE] WARN: SEEK_DIR_CHECK_CLEANUP_LEFT " << seekDirIdentity.detail << "\n";
        }
    }
    options.visualCaptureDir = parser.value(visualCaptureDirOpt).isEmpty()
        ? QString()
        : QFileInfo(parser.value(visualCaptureDirOpt)).absoluteFilePath();
    options.scope = scope;
    options.playbackDebayer = playbackDebayer;
    options.playbackProcessing = playbackProcessing;
    options.gpuPreviewProcessingBackend = gpuPreviewProcessingBackend;
    options.gpuBilinearDebayerBackend = gpuBilinearDebayerBackend;
    options.gpuAmazeDebayerBackend = gpuAmazeDebayerBackend;
    options.forceScope = parser.isSet(scopeOpt);
    options.forcePlaybackDebayer = parser.isSet(playbackDebayerOpt);
    options.disableLookAssist = parser.isSet(noLookAssistOpt);
    options.loopPlayback = false;   // --loop is refused above; nothing sets this
    options.launchOnly = parser.isSet(launchOnlyOpt);
    options.windowed = parser.isSet(windowedOpt);
    options.displayPreferSubstring = parser.value(displayPreferOpt);
    options.zebras = parser.isSet(zebrasOpt);
    options.forceZebras = parser.isSet(zebrasOpt) || parser.isSet(noZebrasOpt);
    options.dropFrame = dropFrameMode == QStringLiteral("on");
    options.forceDropFrame = dropFrameMode != QStringLiteral("persisted");
    options.exerciseClipLifecycleStress =
        parser.isSet(exerciseClipLifecycleStressOpt);
    options.stressSwitchInputPath = parser.value(stressSwitchInputOpt).isEmpty()
        ? options.inputPath
        : QFileInfo(parser.value(stressSwitchInputOpt)).absoluteFilePath();
    options.stressSwitchAtMs = stressSwitchAtMs;
    options.stressSeekFrame = stressSeekFrame;

    QByteArray appName = QCoreApplication::applicationFilePath().toLocal8Bit();
    char *smokeArgv[] = { appName.data(), nullptr };
    int smokeArgc = 1;

    MainWindow window(smokeArgc, smokeArgv);
    return window.runGuiPlaybackSmoke(options);
}

int main(int argc, char *argv[])
{
    /* Crash forensics initialization runs BEFORE QApplication so the
     * qInstallMessageHandler file sink and (on Windows) minidump filter
     * are ready to capture any early failures.  Version/organization
     * names are set here so QStandardPaths::AppDataLocation resolves
     * correctly before CrashForensics::install() queries it. */
    QCoreApplication::setOrganizationName(QStringLiteral("magiclantern"));
    QCoreApplication::setApplicationName(QStringLiteral("MLVApp"));
    QCoreApplication::setApplicationVersion(
        QStringLiteral("%1.%2.%3.%4")
            .arg(VERSION_MAJOR).arg(VERSION_MINOR)
            .arg(VERSION_PATCH).arg(VERSION_BUILD));

    // PLAYBACK-CLIP-LENGTH-ENFORCE-3 round 2 (sol H2 / fable H5): an automation run uses a RUN-SCOPED settings store,
    // so the venue's persisted pacing (fpsOverride / frameRate / dragFrameMode) is never even read and nothing the run
    // saves reaches the owner's interactive settings. Done before the first QSettings anywhere (CrashForensics too).
    // Fail closed: an automation run that cannot get its own store does not start.
    const bool autoSessionSmoke = !qEnvironmentVariable("MLVAPP_AUTO_SESSION_SMOKE_DIR").trimmed().isEmpty();
    const bool automationRun = hasPlaybackProfileFlag(argc, argv) || hasGuiPlaybackSmokeFlag(argc, argv)
        || hasReceiptParityFlag(argc, argv)
        || qEnvironmentVariableIntValue("MLVAPP_AUTOPLAY_SECONDS") > 0;
    // The application removes its options and their values from argv. Kept from before it: see beforeOrdinaryWindow().
    const bool parityWordBeforeQt = hasReceiptParityFlag(argc, argv);
    // BATCH-LOGGER-STDERR-READER-GONE-1: before a batch run's first output, which is the refusal right below or the run metadata
    // Qt's message handler writes to stderr. Batch only: every other start keeps its console as it is.
    if (hasBatchFlag(argc, argv)) BatchLogger::guardConsole(&CrashForensics::appendFileOnly);
    // HUB-VM-NO-LOCAL-PLAYBACK-1: refused before the run-scoped settings store, CrashForensics or any window exists.
    // r3: every start that constructs a MainWindow is guarded, the ordinary GUI launch included; only the headless
    // --batch / --trim-mlv entries (with no automation request) skip the check.
    if (hub_host_playback_guard::startIsGuarded(hasBatchFlag(argc, argv), hasTrimMlvFlag(argc, argv), automationRun)
        && hubHostPlaybackRefused())
    {
        return hub_host_playback_guard::kRefusalExitCode;
    }
#ifdef Q_OS_WIN
    // PLAYBACK-CUDA-BLUR-UPLOAD-STALL-CODE-1: this process is the Keyframed Look Assist sampler of a running player
    // (DynamicLookAssistProcess.h). It is refused on the hub host above, like any start without a batch flag. It has no window,
    // no GPU startup and no crash log, and its settings store is the empty folder the player made for it.
    if (argc > 1 && QString::fromLocal8Bit(argv[1]) == DynamicLookAssistProcess::option())
    {
        if (argc != 3 || !DynamicLookAssistProcess::useChildSettings()) return 14;
        // The process-wide decoder switches the player reads at its start; the environment is the player's.
        phase3InitKillSwitches();
        mlvapp_force_singlethread_init();
        QCoreApplication app(argc, argv);
        return DynamicLookAssistProcess::serve(app, DynamicLookAssistSource::fingerprint,
                                               &MainWindow::lookAssistSamplerReceiptXml) ? 0 : 15;
    }
#endif

    bool automationSettingsDirCreated = false;
    QString automationSettingsDir;
    if (automationRun || autoSessionSmoke)
    {
        automationSettingsDir = automation_settings::isolate(
            QString::fromLocal8Bit(qgetenv("MLVAPP_AUTOMATION_SETTINGS_DIR")), &automationSettingsDirCreated);
        if (automationSettingsDir.isEmpty())
        {
            QTextStream(stderr) << "[GUI-SMOKE] ERROR: SETTINGS_ISOLATION_FAILED "
                                   "(the run-scoped settings store could not be created; an automation run never uses the venue's settings)\n";
            return 14;
        }
    }
    struct AutomationSettingsCleanup
    {
        QString dir;
        bool remove = false;
        ~AutomationSettingsCleanup() { if (remove && !dir.isEmpty()) QDir(dir).removeRecursively(); }
    } automationSettingsCleanup{automationSettingsDir, automationSettingsDirCreated};

    CrashForensics::install(argc, argv);
    CrashForensics::logStartupMetadata();
    phase3InitKillSwitches();
    mlvapp_force_singlethread_init();

    bool batch = hasBatchFlag(argc, argv);
    bool trim_mlv = hasTrimMlvFlag(argc, argv);
    bool profile_playback = hasPlaybackProfileFlag(argc, argv);
    bool gui_playback_smoke = hasGuiPlaybackSmokeFlag(argc, argv);
    const bool normal_gui =
        !batch && !trim_mlv && !profile_playback && !gui_playback_smoke && !hasReceiptParityFlag(argc, argv);
    // SETTINGS-MENU-ENV-TOGGLES-1: apply persisted non-default GUI toggle values to their
    // corresponding MLVAPP_* environment variables (tracked in an in-process registry so
    // child processes strip them and pre-existing external env vars are never overwritten)
    // before any startup consumer (GpuFieldTelemetry, PlaybackBackend, MainWindow, C kernels)
    // reads them.
    if (normal_gui && !automationRun && !autoSessionSmoke) app_toggle_settings::applyStartupEnvironmentFromSettings();
    // GPU-FIELD-TELEMETRY-1: local GPU field log (ON unless MLVAPP_GPU_TELEMETRY=0); never in batch / trim.
    if (!batch && !trim_mlv) GpuFieldTelemetry::install();
    // GPU-DEVICE-LOSS-SELF-HEAL-1: before the CUDA preset below, so a persisted safe-start flag means no CUDA call.
    if (!batch && !trim_mlv) GpuDeviceLossBreaker::install();

    // PLAYBACK-BACKEND-SETTING-UI-1: the user's Playback Backend setting (and the profiling preset, applied exactly as before)
    // is decided here, once: after the safe-start breaker above (a suppressed session makes no CUDA call) and before the
    // QT_OPENGL / AA_ShareOpenGLContexts decisions below, which read the environment it sets.
    if (normal_gui) playback_backend::applyAtStartup(automationRun, hasGpuRelatedFlag(argc, argv));

    // Bug A on-screen present A/B (software-GL diagnostic): AA_UseSoftwareOpenGL loads
    // llvmpipe, removing the dGPU cross-adapter present entirely -- a decisive test of
    // whether that present is the cause (if the panel shows under software GL, the
    // cross-adapter present is the culprit). Mutually exclusive with QT_OPENGL=desktop,
    // so when requested we skip the desktop-GL env. Needs opengl32sw.dll next to exe.
    const bool abSoftwareGl = viewportAbEnvFlag("MLVAPP_VIEWPORT_AB_SOFTWARE");
    if (abSoftwareGl)
    {
        QCoreApplication::setAttribute(Qt::AA_UseSoftwareOpenGL);
        qInfo() << "viewport_ab: AA_UseSoftwareOpenGL (llvmpipe) diagnostic present path"
                << "(QT_OPENGL=desktop skipped).";
    }
    else if (shouldPreferDesktopOpenGl(argc, argv, batch, trim_mlv, profile_playback))
    {
        qputenv("QT_OPENGL", QByteArrayLiteral("desktop"));
    }
    // Bug A on-screen present A/B (V3): probe whether shared GL contexts break the
    // Optimus cross-adapter present by skipping the attribute when requested.
    const bool abNoShareContexts = viewportAbEnvFlag("MLVAPP_VIEWPORT_AB_NOSHARE");
    const bool sharedOpenGlContexts =
        !abNoShareContexts && shouldShareOpenGlContexts(argc, argv, batch, trim_mlv);
    if (sharedOpenGlContexts)
    {
        QCoreApplication::setAttribute(Qt::AA_ShareOpenGLContexts);
    }
    // Bug A on-screen present A/B: set the GLOBAL default surface format BEFORE the
    // QApplication so the GL context AND the AA_ShareOpenGLContexts share context are
    // created from it (per-widget setFormat after pixel-format selection is too late).
    // ALPHA (MLVAPP_VIEWPORT_AB_ALPHA) is the highest-probability fix: Qt requires
    // backing-store alpha or a QOpenGLWidget's content "will not be visible" -- the
    // exact correct-FBO-but-black symptom. DEFAULTFORMAT is the no-alpha control.
    const bool abAlpha = viewportAbEnvFlag("MLVAPP_VIEWPORT_AB_ALPHA");
    if (abAlpha || viewportAbEnvFlag("MLVAPP_VIEWPORT_AB_DEFAULTFORMAT"))
    {
        QSurfaceFormat abFormat = QSurfaceFormat::defaultFormat();
        abFormat.setSwapInterval(playbackSwapInterval());
        const QByteArray swap = qgetenv("MLVAPP_VIEWPORT_AB_SWAP").trimmed().toLower();
        if (swap == "single") abFormat.setSwapBehavior(QSurfaceFormat::SingleBuffer);
        else if (swap == "triple") abFormat.setSwapBehavior(QSurfaceFormat::TripleBuffer);
        else if (swap == "double" || abAlpha) abFormat.setSwapBehavior(QSurfaceFormat::DoubleBuffer);
        if (abAlpha)
        {
            abFormat.setAlphaBufferSize(8);
            abFormat.setDepthBufferSize(24);
            abFormat.setStencilBufferSize(8);
        }
        QSurfaceFormat::setDefaultFormat(abFormat);
        qInfo().nospace() << "viewport_ab: global default QSurfaceFormat set before "
                             "QApplication (alpha=" << (abAlpha ? 1 : 0)
                          << ", swap=" << swap.constData() << ", swapInterval "
                          << playbackSwapInterval() << ").";
    }
    if (abNoShareContexts)
    {
        qInfo() << "viewport_ab: AA_ShareOpenGLContexts skipped by request.";
    }

    // PLAYBACK-CLIP-LENGTH-ENFORCE-2 round 2 (fable PLAY-GATE-ALREADY-PLAYING-1): the MLVAPP_AUTOPLAY_* hook is a
    // normal-GUI feature. The smoke and profile windows are constructed with argv = { appName } only (see
    // runGuiPlaybackSmoke / runPlaybackProfile), so the hook cannot arm there; a launch that nevertheless
    // carries the variable is REFUSED, typed and before any window exists, so an inherited autoplay can never
    // be adopted as an automation mode's own Play.
    if ((profile_playback || gui_playback_smoke)
        && qEnvironmentVariableIntValue("MLVAPP_AUTOPLAY_SECONDS") != 0)
    {
        QTextStream(stderr) << "[GUI-SMOKE] ERROR: AUTOPLAY_REFUSED_IN_AUTOMATION "
                               "(MLVAPP_AUTOPLAY_SECONDS is set; the autoplay hook has no place in a smoke or profile run)\n";
        return 14;
    }

    MyApplication a(argc, argv);
    // PLAYBACK-BACKEND-SETTING-UI-1 r4: a device loss the startup probe above delivered before the application existed is
    // handled now (notice, RecentLosses, safe-start flag), queued to this thread's event loop.
    if (!batch && !trim_mlv) GpuDeviceLossBreaker::deliverPendingSessionLoss();
    if (sharedOpenGlContexts)
    {
        qInfo() << "GPU OpenGL context sharing enabled for opt-in GPU presentation paths.";
    }
#if QT_VERSION < QT_VERSION_CHECK(6, 0, 0)
    a.setAttribute(Qt::AA_UseHighDpiPixmaps);
#endif
#ifdef Q_OS_WIN
    a.setAttribute(Qt::AA_Use96Dpi);
#endif

    if (normal_gui && CrashForensics::dngAsyncCompressionProfilingSettingsEnabled())
    {
        CrashForensics::applyDngAsyncCompressionProfilingEnvironment(
            true,
            CrashForensics::dngAsyncCompressionQueueDepthSettingsValue(),
            CrashForensics::dngAsyncCompressionThreadCountSettingsValue());
    }

    const bool perfFieldLogRequested =
        envFlagEnabled("MLVAPP_PERF_FIELD_LOG")
        || (normal_gui && CrashForensics::performanceFieldLogSettingsEnabled());
    if (perfFieldLogRequested)
    {
        CrashForensics::applyPerformanceFieldLogEnvironment(true);
    }
    if (profile_playback
        || gui_playback_smoke
        || envFlagEnabled("MLVAPP_EXPORT_STAGE_PROFILER")
        || perfFieldLogRequested)
    {
        CrashForensics::publishMachineFingerprintEnvironment();
    }

    if (batch)
    {
        /* Batch mode — no GUI window, but QApplication stays alive
         * because internal export code may touch widgets/fonts. */
        a.setQuitOnLastWindowClosed(false);
        return runBatch(a);
    }

    if (trim_mlv)
    {
        a.setQuitOnLastWindowClosed(false);
        return MlvTrim::run(a);
    }

    if (profile_playback)
    {
        a.setQuitOnLastWindowClosed(false);
        return runPlaybackProfile(a);
    }

    if (gui_playback_smoke)
    {
        a.setQuitOnLastWindowClosed(false);
        return runGuiPlaybackSmoke(a);
    }

    if (hasReceiptParityFlag(argc, argv))
    {
        a.setQuitOnLastWindowClosed(false);
        return runReceiptParity(a);
    }

    /* Normal GUI mode — unchanged */
    // A parity word that Qt took as an option's value ends here: for the update check this is a user's start.
    StartupUpdateCheck::beforeOrdinaryWindow(parityWordBeforeQt,
        autoSessionSmoke || qEnvironmentVariableIntValue("MLVAPP_AUTOPLAY_SECONDS") > 0);
    MainWindow w(argc, argv);
    w.show();

    // ENFORCE-3 r2 (fable H6): the autoplay hook's verdict is the exit code even when the app was left open and
    // closed by hand (MLVAPP_AUTOPLAY_EXIT unset): a short or timed-out autoplay is never exit 0.
    const int guiExitCode = a.exec();
    return guiExitCode != 0 ? guiExitCode : w.automationVerdictExitCode();
}
