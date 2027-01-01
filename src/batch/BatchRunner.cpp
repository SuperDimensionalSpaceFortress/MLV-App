#include "BatchRunner.h"
#include "CdngSequenceExport.h"
#include "../dng/dng.h"
#include "BatchContext.h"
#include "BatchLogger.h"
#include "BatchJob.h"
#include "BatchProgressJson.h"
#include "BatchResume.h"
#include "ReceiptLoader.h"
#include "ReceiptApplier.h"
#include "ReceiptSafety.h"
#include "RawLevelsValidator.h"
#include "ReceiptGradeApplier.h"
#include "DebayerAdvisorClip.h"
#include "WorkerThreadCount.h"
#include "BatchRenderStageTiming.h"

#include <QAtomicInt>
#include <QUuid>
#include <QCommandLineOption>
#include <QCommandLineParser>
#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QThread>
#include <QElapsedTimer>
#include <QSettings>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QProcess>
#include <QRegularExpression>
#include <QSaveFile>
#include <QStorageInfo>
#include <QList>
#include <QCryptographicHash>
#include <QLockFile>
#include <QStandardPaths>

#include <memory>
#include <set>
#include <vector>

#include <csignal>
#include <cstdlib>
#include <climits>
#include <cstdint>

#include <cstdio>
#include <cwchar>
#include <string>
#ifdef Q_OS_UNIX
#include <unistd.h> /* r4 B2: pathconf */
#endif
#ifdef Q_OS_WIN
/* adversary 86382f40 A4: the one kernel32 call publishRenderedOutput needs, declared exactly as <windows.h> does
 * (BOOL, LPCWSTR, DWORD) so this file does not take in that header's macros */
extern "C" __declspec(dllimport) int __stdcall MoveFileExW( const wchar_t *from, const wchar_t *to, unsigned long flags );
/* adversary 6689da93 A1: and the one the resume sweep asks whether a drive is a network drive (UINT GetDriveTypeW(LPCWSTR)) */
extern "C" __declspec(dllimport) unsigned int __stdcall GetDriveTypeW( const wchar_t *root );
/* r16 (adversary dcdaa39e A5): and the three the clip folder lock resolves a junction / symlink with (HANDLE CreateFileW,
 * DWORD GetFinalPathNameByHandleW, BOOL CloseHandle), declared as <windows.h> declares them (a TU that also includes it,
 * as the pipeline tests do, sees the same declaration: LPSECURITY_ATTRIBUTES is struct _SECURITY_ATTRIBUTES *) */
struct _SECURITY_ATTRIBUTES;
extern "C" __declspec(dllimport) void * __stdcall CreateFileW( const wchar_t *name, unsigned long access, unsigned long share,
                                                               struct _SECURITY_ATTRIBUTES *security, unsigned long disposition,
                                                               unsigned long flags, void *templateFile );
extern "C" __declspec(dllimport) unsigned long __stdcall GetFinalPathNameByHandleW( void *file, wchar_t *path,
                                                                                    unsigned long size, unsigned long flags );
extern "C" __declspec(dllimport) int __stdcall CloseHandle( void *object );
#endif

#include "../../platform/qt/ExportCodecIds.h"
#include "../../platform/qt/StretchFactors.h"
#include "../../platform/qt/ReceiptSettings.h"
/* Header-only, GUI-free process seam. This is the SAME machinery the GUI drives its
 * rendered exports through (MainWindow::startExportPipe), which is why the headless
 * runner needs no MainWindow helper and forks no ffmpeg-invocation logic. */
#include "../../platform/qt/ExportProcess.h"
#include "avir/avir.h"
#include "avir/avirthreadpool.h"

static QString batchCdngCodecName(int offset)
{
    switch(offset)
    {
        case 1:  return QStringLiteral("lossless");
        case 2:  return QStringLiteral("fast-pass");
        default: return QStringLiteral("uncompressed");
    }
}

static int normalizedBatchCdngCodecOffset(int offset)
{
    return (offset >= 0 && offset <= 2) ? offset : 0;
}

static BatchRenderedVideoSourceAudioPlan renderedVideoSourceAudioPlanFromOpenMlv(
    mlvObject_t *mlvObject,
    const QString &clipPath)
{
    const bool sourceAudioPresent = doesMlvHaveAudio( mlvObject );
    return batchRenderedVideoSourceAudioPlanFromDiscoveredAudio(
        clipPath,
        sourceAudioPresent,
        sourceAudioPresent ? static_cast<int>(getMlvAudioChannels( mlvObject )) : 0,
        sourceAudioPresent ? static_cast<int>(getMlvSampleRate( mlvObject )) : 0,
        sourceAudioPresent ? static_cast<int>(getMlvAudioBitsPerSample( mlvObject )) : 0,
        sourceAudioPresent
            ? static_cast<qulonglong>(getMlvAudioSize( mlvObject ))
            : 0);
}

/* ---------------------------------------------------------------------------
 * Rendered-video (E4-1) support
 * ------------------------------------------------------------------------- */

/* Cancellation. A headless export has no Abort button, so the console signals ARE the
 * cancel channel. The handler does the only thing a signal handler may safely do -- set a
 * flag -- and the frame loop polls it. Combined with the atomic-write temporary this
 * means a cancelled run leaves NO file at the caller's output path, rather than a
 * truncated one that looks finished. */
static volatile std::sig_atomic_t g_batchRenderCancelRequested = 0;

static void batchRenderCancelSignalHandler(int /*signalNumber*/)
{
    g_batchRenderCancelRequested = 1;
}

namespace
{

/* Installs the cancel handlers for the lifetime of one rendered export and restores the
 * previous dispositions afterwards, so a batch run of several clips cannot leave a stale
 * handler behind and CDNG runs in the same process are unaffected. */
class BatchRenderCancelScope
{
public:
    BatchRenderCancelScope()
    {
        g_batchRenderCancelRequested = 0;
        m_previousInt  = std::signal( SIGINT,  batchRenderCancelSignalHandler );
        m_previousTerm = std::signal( SIGTERM, batchRenderCancelSignalHandler );
    }

    ~BatchRenderCancelScope()
    {
        if( m_previousInt  != SIG_ERR ) std::signal( SIGINT,  m_previousInt );
        if( m_previousTerm != SIG_ERR ) std::signal( SIGTERM, m_previousTerm );
    }

    BatchRenderCancelScope(const BatchRenderCancelScope &) = delete;
    BatchRenderCancelScope &operator=(const BatchRenderCancelScope &) = delete;

    static bool cancelled() { return g_batchRenderCancelRequested != 0; }

private:
    void (*m_previousInt)(int)  = SIG_ERR;
    void (*m_previousTerm)(int) = SIG_ERR;
};

qint64 partialRemovalNowMs()
{
    QElapsedTimer timer;
    timer.start();
    return timer.msecsSinceReference();
}

void partialRemovalSleepMs( int ms ) { QThread::msleep( static_cast<unsigned long>( ms ) ); }

const BatchRunner::PartialRemovalClock kPartialRemovalClock = { &partialRemovalNowMs, &partialRemovalSleepMs };
const BatchRunner::PartialRemovalClock *s_partialRemovalClock = &kPartialRemovalClock;
const qint64 kPartialRemovalBoundMs = 2000;
const qint64 kPartialRemovalStepMs = 50;

/* The line of a partial whose removal removeRenderedPartial cannot confirm. It says "may" because no look at the file follows a reading
 * that shows the bound, and none follows a removal that threw: the file can be gone. Every exit that gets here has its result already, so
 * a line that cannot be made is lost and the exit goes on to its code (BATCH-PARTIAL-REMOVE-RETRY-OTHER-EXITS-1, sol r2 1). */
void warnPartialKept( const QString &partialPath )
{
    try
    {
        BatchLogger::err(QStringLiteral("[BATCH] WARNING RENDER_PARTIAL_KEPT path=%1 (removal not confirmed; may still be there)\n")
            .arg(partialPath));
    }
    catch( ... ) {}
}

/* Removes the partial output and answers the path when it is gone, an empty string when it was not removed, so a
 * RENDER_CANCELLED receipt never names a file it left behind (r3, r2 adversary A9 on 40efaff7). A partial that was still there
 * at the last look (held open elsewhere) is named in a WARNING line instead (warnPartialKept). A caller that gives kept gets true
 * there and no line: the exits write their own error or receipt first and that line after it, so a stderr that nobody reads and
 * that has room for their line still takes it (BATCH-PARTIAL-REMOVE-RETRY-OTHER-EXITS-1, sol r1 1, adversary A2 on 4f75bca8).
 * When nothing is left to remove and this run already removed a stale partial before the encoder started (stalePartialRemoved), that removal is the one answered: the
 * encoder created no replacement, so the receipt must not say none (r8 adversary A2 on 9221e0ac). Its answer describes
 * the moment it ran, so it is called right where the receipt line is written, never earlier (r15).
 * RENDER-DEBAYER-FAILURE-BLACK-FRAME-1 (sol r4): on Windows a program that has the file open without delete sharing (a virus
 * scanner) makes the removal fail for as long as it does, usually a moment. So a failed removal is tried again every 50 ms.
 * The first try does not wait and has no condition. The clock is read after every failed try, after every look that still finds the
 * file and after every wait, and once a reading says that 2 s have passed since the first try, neither a removal nor a look is started
 * (sol r5: a wait can end late; BATCH-PARTIAL-REMOVE-RETRY-OTHER-EXITS-1, sol r1 3: a look can take as long as a removal). One that
 * follows an earlier reading may begin later than that: the operating system can hold the thread between the two statements for any
 * time (sol r7). A look that answers "gone" ends the removal without a line, also when that answer comes after the 2 s (sol r2 2).
 * The clock is read in whole milliseconds, rounded down, so the difference of two readings is less than 1 ms off, and the loop
 * stops at the bound itself (sol r6). The last try is aimed at 1 ms before it. Accepted limit: a file that is let go in the last
 * step before the bound can stay behind, and is then named in the RENDER_PARTIAL_KEPT line; so is one that its holder removes
 * after the last look. The 2 s do not bound the whole time: a removal or a look that is already running cannot be interrupted, and
 * the caller waits for it. Accepted limit: a file that another program puts at this path between two tries, after it moved this
 * run's own partial away, is removed like the partial. A step that throws (no memory for a file name) ends the removal, and the file is
 * treated as one that stayed: nobody knows whether it is gone (BATCH-PARTIAL-REMOVE-RETRY-OTHER-EXITS-1, sol r3 1). */
QString removeRenderedPartial(const QString &partialPath, bool stalePartialRemoved = false, bool *kept = nullptr)
{
    if( partialPath.isEmpty() ) return QString();
    try
    {
        const qint64 start = s_partialRemovalClock->nowMs();
        const auto timeLeft = [start]() { return kPartialRemovalBoundMs - ( s_partialRemovalClock->nowMs() - start ); };
        for( ;; )
        {
            if( QFile::remove( partialPath ) ) return partialPath;
            if( timeLeft() <= 0 ) break;
            if( !QFileInfo::exists( partialPath ) ) return stalePartialRemoved ? partialPath : QString();
            const qint64 left = timeLeft();
            if( left <= 0 ) break;
            s_partialRemovalClock->sleepMs( static_cast<int>( qBound( qint64( 1 ), left - 1, kPartialRemovalStepMs ) ) );
            if( timeLeft() <= 0 ) break;
        }
    }
    catch( ... ) {}
    if( kept ) *kept = true;
    else warnPartialKept( partialPath );
    return QString();
}

/* BATCH-SCALE-POOL-HOIST-1 r11 (sol r10 1): one step of a failed clip's exit that needs memory, a line above all. When it throws,
 * the step is lost and the exit goes on to its code. The caller has set the failure state before it. An exit's own line and the warning
 * that names the kept partial are two steps: neither one that is lost takes the other with it, and neither changes the exit code
 * (BATCH-PARTIAL-REMOVE-RETRY-OTHER-EXITS-1, sol r5 1). */
template <typename Step>
void failedExitStep( const Step &step )
{
    try { step(); }
    catch( ... ) {}
}

/* The same answer for an exit whose encoder never started (the cancel before the spawn, a spawn that failed): this run
 * wrote nothing at the partial path after its stale-partial removal, so a file there now is not this run's and is never
 * deleted (r15, adversary A1 on 828afe38: it may be another accepted export's finished output). It is named in the
 * kept-file warning instead; nothing there answers the earlier removal, checked now (r15, adversary A1 on fed5367a). */
QString checkRenderedPartial(const QString &partialPath, bool stalePartialRemoved)
{
    if( partialPath.isEmpty() ) return QString();
    if( QFileInfo::exists( partialPath ) )
    {
        BatchLogger::err(QStringLiteral("[BATCH] WARNING RENDER_PARTIAL_KEPT path=%1 (not written by this run; left in place)\n")
            .arg(partialPath));
        return QString();
    }
    return stalePartialRemoved ? partialPath : QString();
}

/* A cancel seen before the first frame is written (during the Look Assist analysis, or any time up to the
 * frame loop) is the same typed cancellation the frame loop reports, never the failure of a later step
 * such as a plan that is not runnable or an encoder that does not start (EXPORT-PRORES-LOOK-ASSIST-1 r2
 * B3, sol r1 on ed129ee1). The caller has already freed what it holds.
 * The partial is removed HERE, right before the receipt line (r15, adversary A1 on fed5367a and on 8ce2e6ee): a removal
 * result taken earlier (the stale-partial removal, or one taken before a failure line that can block) is a stale read,
 * because another writer may have recreated the partial since. An exit before the stale-partial removal passes no path
 * and removes nothing; an exit whose encoder never ran (encoderRan false) only checks the path (checkRenderedPartial). */
int renderedCancelledBeforeEncode(const QString &baseName, uint32_t framesToExport,
                                  const QString &partialPath, bool stalePartialRemoved = false,
                                  bool encoderRan = false)
{
    bool kept = false;
    const QString partialRemoved = encoderRan ? removeRenderedPartial( partialPath, stalePartialRemoved, &kept )
                                              : checkRenderedPartial( partialPath, stalePartialRemoved );
    failedExitStep( [&]() {
        BatchLogger::err(QStringLiteral("[BATCH] RENDER_CANCELLED %1 frames=0/%2 partial_removed=%3\n")
            .arg(baseName, QString::number(framesToExport),
                 partialRemoved.isEmpty() ? QStringLiteral("none") : partialRemoved));
    } );
    if( kept ) warnPartialKept( partialPath );
    return 4;
}

/* Every failure exit between the analysis and the frame loop (r3, r2 adversary A8 on 40efaff7). The flag is sampled
 * before the failure line and again after it, so a cancel recorded before the line or while it is written (a blocked
 * stderr) is the typed cancellation, exit 4, not the failure. The one window left is between the second sample and the
 * return: the failure's own cleanup (the partial's removal, no pipe and no receipt line) after the job had already
 * failed and stopped; a signal landing there is reported as the failure it raced (DISTINGUISH in the PR), and the
 * partial is still removed or named in the kept-file warning. The caller has already freed what it holds.
 * It takes the partial's path, never a removal result: the cancelled exits remove it as their line is written, and the
 * failure removes it after its line (r15, adversary A1 on 8ce2e6ee: a removal answered before a blocked failure line
 * named a partial recreated during the block as removed). Only an exit whose encoder ran (encoderRan) removes on a
 * failure; one whose encoder never started deletes nothing (r15, adversary A1 on 828afe38). The line is one step: an exit that owns a
 * partial makes it in a step too, and hands over an empty one when there is no memory for it. */
int renderedPreEncodeExit(int failureCode, const QString &failureLine, const QString &baseName,
                          uint32_t framesToExport, const QString &partialPath, bool stalePartialRemoved = false,
                          bool encoderRan = false)
{
    if( BatchRenderCancelScope::cancelled() )
        return renderedCancelledBeforeEncode( baseName, framesToExport, partialPath, stalePartialRemoved, encoderRan );
    failedExitStep( [&]() { BatchLogger::err( failureLine ); } );
    if( BatchRenderCancelScope::cancelled() )
        return renderedCancelledBeforeEncode( baseName, framesToExport, partialPath, stalePartialRemoved, encoderRan );
    if( encoderRan ) removeRenderedPartial( partialPath, stalePartialRemoved );
    return failureCode;
}

/* -------- Output verification --------------------------------------------
 *
 * Verification runs on the ffmpeg binary the export ALREADY REQUIRES, not on ffprobe.
 * That is a deliberate choice, not a shortcut:
 *
 *   - ffprobe is NOT shipped with MLVApp. platform/qt/FFmpeg/ffmpegWin64.zip contains
 *     exactly one entry, ffmpeg.exe. Requiring ffprobe would make rendered export refuse
 *     on a stock install, which is a worse product than one that verifies with what it
 *     already has.
 *   - A full DECODE pass is a stronger playability claim than reading container metadata.
 *     ffprobe reading a plausible header does not prove the bitstream decodes; `-f null`
 *     decodes every packet and fails on a truncated or corrupt file.
 *   - The frame count and duration it reports are read back out of the encoded file, so
 *     they are independent of what the writer believed it wrote.
 *
 * ffprobe is still used when it happens to be resolvable, purely to ADD codec, container
 * and sample-aspect-ratio facts. Its absence downgrades the report, never the gate. */

struct DecodeProbeFacts
{
    bool ran = false;
    bool decoded = false;      /* every packet decoded, exit status 0, empty stderr */
    int frameCount = 0;
    double durationSeconds = 0.0;
    QString diagnostics;
};

/* `-progress pipe:1` emits stable key=value lines regardless of loglevel, which is why
 * this parses that stream rather than ffmpeg's human-readable stderr banner. */
DecodeProbeFacts decodeProbe(const QString &ffmpegExecutable, const QString &path)
{
    DecodeProbeFacts facts;
    QProcess process;
    process.start( ffmpegExecutable,
                   QStringList{ QStringLiteral("-hide_banner"),
                                QStringLiteral("-v"), QStringLiteral("error"),
                                QStringLiteral("-i"), path,
                                QStringLiteral("-progress"), QStringLiteral("pipe:1"),
                                QStringLiteral("-f"), QStringLiteral("null"),
                                QStringLiteral("-") } );
    if( !process.waitForStarted( 10000 ) || !process.waitForFinished( 600000 ) )
    {
        facts.diagnostics = QStringLiteral("decode probe did not run to completion");
        return facts;
    }
    facts.ran = true;

    const QString progress = QString::fromLocal8Bit( process.readAllStandardOutput() );
    const QString stderrText =
        QString::fromLocal8Bit( process.readAllStandardError() ).trimmed();

    const QStringList lines = progress.split( QLatin1Char('\n'), Qt::SkipEmptyParts );
    for( const QString &rawLine : lines )
    {
        const QString line = rawLine.trimmed();
        if( line.startsWith( QStringLiteral("frame=") ) )
        {
            /* progress reports cumulatively; the LAST value is the total. */
            facts.frameCount = line.mid( 6 ).trimmed().toInt();
        }
        else if( line.startsWith( QStringLiteral("out_time_us=") ) )
        {
            const qint64 micros = line.mid( 12 ).trimmed().toLongLong();
            if( micros > 0 )
                facts.durationSeconds = static_cast<double>( micros ) / 1000000.0;
        }
    }

    facts.decoded = process.exitStatus() == QProcess::NormalExit
                 && process.exitCode() == 0
                 && stderrText.isEmpty();
    facts.diagnostics = stderrText;
    return facts;
}

/* Decoded pixel dimensions, read back out of the file: decode exactly one frame to raw
 * rgb24 and count the bytes. Independent of any header field, and of what the writer
 * thought the geometry was. Returns false when the frame could not be decoded. */
bool decodedFrameDimensionsMatch(const QString &ffmpegExecutable,
                                 const QString &path,
                                 int expectedWidth,
                                 int expectedHeight,
                                 qint64 *actualBytes)
{
    QProcess process;
    process.start( ffmpegExecutable,
                   QStringList{ QStringLiteral("-hide_banner"),
                                QStringLiteral("-v"), QStringLiteral("error"),
                                QStringLiteral("-i"), path,
                                QStringLiteral("-frames:v"), QStringLiteral("1"),
                                QStringLiteral("-f"), QStringLiteral("rawvideo"),
                                QStringLiteral("-pix_fmt"), QStringLiteral("rgb24"),
                                QStringLiteral("-") } );
    if( !process.waitForStarted( 10000 ) || !process.waitForFinished( 120000 ) )
    {
        if( actualBytes ) *actualBytes = -1;
        return false;
    }

    const QByteArray raw = process.readAllStandardOutput();
    if( actualBytes ) *actualBytes = raw.size();
    if( process.exitCode() != 0 )
        return false;

    const qint64 expectedBytes = static_cast<qint64>(expectedWidth)
                               * static_cast<qint64>(expectedHeight) * 3;
    return raw.size() == expectedBytes;
}

struct MediaProbeFacts
{
    bool parsed = false;
    QString codecName;
    QString formatNames;   /* ffprobe reports a comma-separated list, e.g. "mov,mp4,..." */
    int width = 0;
    int height = 0;
    QString sampleAspectRatio;
    QString displayAspectRatio;
    /* Which probe produced these facts, so the RENDER_VERIFIED line never leaves an
     * operator guessing whether the aspect check was authoritative or derived. */
    QString source;
};

MediaProbeFacts mediaProbeFactsFromJson(const QByteArray &json)
{
    MediaProbeFacts facts;
    QJsonParseError err{};
    const QJsonDocument doc = QJsonDocument::fromJson( json, &err );
    if( err.error != QJsonParseError::NoError || !doc.isObject() )
        return facts;

    const QJsonObject root = doc.object();
    facts.formatNames = root.value( QStringLiteral("format") ).toObject()
                            .value( QStringLiteral("format_name") ).toString();

    const QJsonArray streams = root.value( QStringLiteral("streams") ).toArray();
    for( const QJsonValue &value : streams )
    {
        const QJsonObject stream = value.toObject();
        if( stream.value( QStringLiteral("codec_type") ).toString()
                != QStringLiteral("video") )
            continue;

        facts.codecName = stream.value( QStringLiteral("codec_name") ).toString();
        facts.width  = stream.value( QStringLiteral("width") ).toInt();
        facts.height = stream.value( QStringLiteral("height") ).toInt();
        facts.sampleAspectRatio =
            stream.value( QStringLiteral("sample_aspect_ratio") ).toString();
        facts.displayAspectRatio =
            stream.value( QStringLiteral("display_aspect_ratio") ).toString();
        break; /* first video stream is the one we wrote */
    }

    facts.parsed = true;
    facts.source = QStringLiteral("ffprobe-json");
    return facts;
}

/* Same facts, read from `ffmpeg -i <file>` instead of ffprobe.
 *
 * The PARSING lives in BatchRenderedVideoPlan.cpp (batchRenderedVideoFfmpegDumpFacts) so the console
 * tests can pin the regexes without linking this GUI-dependent translation unit; this
 * wrapper only adapts the result into MediaProbeFacts and stamps the probe source.
 *
 * `ffmpeg -i <file>` with no output file ALWAYS exits non-zero ("At least one output file
 * must be specified") AFTER printing the stream dump, so the caller must read stderr
 * regardless of exit status -- gating on exitCode()==0 would discard every result. */
MediaProbeFacts mediaProbeFactsFromFfmpegDump(const QByteArray &dump)
{
    const BatchRenderedVideoFfmpegDumpFacts parsed =
        batchRenderedVideoFfmpegDumpFacts( QString::fromUtf8( dump ) );

    MediaProbeFacts facts;
    if( !parsed.parsed )
        return facts;

    facts.parsed             = true;
    facts.codecName          = parsed.codecName;
    facts.formatNames        = parsed.formatNames;
    facts.width              = parsed.width;
    facts.height             = parsed.height;
    facts.sampleAspectRatio  = parsed.sampleAspectRatio;
    facts.displayAspectRatio = parsed.displayAspectRatio;
    facts.source             = QStringLiteral("ffmpeg-dump");
    return facts;
}

/* Optional enrichment only. Uses the probe plan's hit (application directory, then PATH), then
 * looks beside the resolved ffmpeg (the two ship together in every standard distribution); the
 * rule lives in BatchRenderedVideoPlan.cpp (batchRenderedVideoOptionalMediaProbeExecutable) so
 * the console tests pin it. Empty string means "not available", and the caller degrades its
 * REPORT, never its verdict. */
QString resolveOptionalMediaProbe(
    const BatchRenderedVideoMediaProbeBinaryPlan &probePlan,
    const BatchRenderedVideoFfmpegBinaryPlan &ffmpegPlan)
{
    return batchRenderedVideoOptionalMediaProbeExecutable( probePlan, ffmpegPlan );
}

} /* anonymous namespace */

/* INAPP-BATCH-SPLIT-B-RUNNER-1 F5 (fable r1 H1, runner side): every receipt- or path-derived string the runner prints
 * into a record and that holds a line break is given to BatchProgressJson::setKnownStrings BEFORE it is printed, so
 * under --progress-json a break inside it never splits the record or starts a forged one. A string without a line
 * break cannot split a line and is not registered. The set grows over one run; run() clears it. */
static QStringList s_progressKnownStrings;

static void knowProgressStrings( const QStringList &strings )
{
    bool changed = false;
    for( const QString &s : strings )
    {
        if( s.isEmpty() || s_progressKnownStrings.contains( s ) ) continue;
        if( !s.contains( QLatin1Char('\n') ) && !s.contains( QLatin1Char('\r') ) ) continue;
        s_progressKnownStrings << s;
        changed = true;
    }
    if( changed ) BatchProgressJson::setKnownStrings( s_progressKnownStrings );
}

/* The receipt texts the runner, ReceiptLoader::printCdngSettings (darkFrameFileName, ReceiptLoader.cpp:130),
 * ReceiptApplier (the dark-frame warnings, ReceiptApplier.cpp:490-506) and the GRADE fingerprint (transfer) print. */
static void knowReceiptStrings( ReceiptSettings *receipt, const QString &receiptPath )
{
    knowProgressStrings( QStringList() << receiptPath << receipt->darkFrameFileName()
                                       << receipt->transferFunction() << receipt->lutName() );
}

static void resetProgressStrings()
{
    s_progressKnownStrings.clear();
    BatchProgressJson::setKnownStrings( QStringList() );
}

QString BatchRunner::renderedPartialPathFor( const QString &finalPath )
{
    static QAtomicInt s_partialCounter;
    return renderedPartialPathFor( finalPath, QCoreApplication::applicationPid(), s_partialCounter );
}

namespace {
/* sol r6 A3: the length the file system limits a name to: 255 UTF-16 units on NTFS, 255 bytes (NAME_MAX)
 * elsewhere. */
constexpr int kRenderedNameMax = 255;
int renderedLeafUnits( const QString &leaf )
{
#ifdef Q_OS_WIN
    return leaf.length();
#else
    return leaf.toUtf8().size();
#endif
}
}

QString BatchRunner::renderedPartialCandidate( const QString &finalPath, qint64 pid, int n )
{
#ifdef Q_OS_UNIX
    /* r4 B2 (fable B2, opus B2, sol B4, adversary 60271cc7 A3): the folder's own limit (1024 on macOS, 4096 on Linux),
     * never a hard-coded 4095. pathconf answers for the folder the partial is created in; PATH_MAX when it cannot. */
    long limit = -1;
    const QString folder = QFileInfo( finalPath.trimmed() ).absolutePath();
    if( !folder.isEmpty() ) limit = pathconf( QFile::encodeName( folder ).constData(), _PC_PATH_MAX );
    if( limit <= 0 ) limit = PATH_MAX;
    return renderedPartialCandidateWithin( finalPath, pid, n, renderedPartialPathMaxBytes( limit ) );
#else
    return renderedPartialCandidateWithin( finalPath, pid, n, 0 );
#endif
}

int BatchRunner::renderedPartialPathMaxBytes( long platformPathMax )
{
    /* the platform limit counts the NUL; the cap is the path's bytes without it. A limit past int's range is no cap. */
    if( platformPathMax <= 1 || platformPathMax > 0x7fffffffL ) return 0;
    return (int)( platformPathMax - 1 );
}

QString BatchRunner::renderedPartialCandidateWithin( const QString &finalPath, qint64 pid, int n, int pathMaxBytes )
{
    /* <stem>.mlvapp-partial-<pid>-<n>.<ext>: batchRenderedVideoPartialOutputPath's marker with this writer's
     * token, the extension ffmpeg reads kept last. */
    const QString trimmed = finalPath.trimmed();
    if( trimmed.isEmpty() ) return QString();
    const QFileInfo info( trimmed );
    const QString leaf = info.fileName();
    const QString suffix = info.suffix();
    const QString dirPrefix = trimmed.left( trimmed.length() - leaf.length() );
    const QString fullStem = suffix.isEmpty() ? leaf : leaf.left( leaf.length() - suffix.length() - 1 );
    const QString ext = suffix.isEmpty() ? QString() : QStringLiteral(".") + suffix;
    const QString token = QStringLiteral(".mlvapp-partial-%1-%2").arg( QString::number( pid ), QString::number( n ) ) + ext;
    /* sol r6 A3: a final name the file system accepts must not fail because its partial name is longer than
     * the limit; the stem is shortened (never inside a surrogate pair), the token stays whole */
    /* adversary 4c5834af A2: on POSIX the whole path is limited too (PATH_MAX, 4096 bytes with its NUL); the token is
     * longer than the base's marker, so a final that fits must not get a partial that does not */
    auto tooLong = [&]( const QString &candidateStem, const QString &candidateToken ) {
        if( renderedLeafUnits( candidateStem + candidateToken ) > kRenderedNameMax ) return true;
        if( pathMaxBytes > 0 && ( dirPrefix + candidateStem + candidateToken ).toUtf8().size() > pathMaxBytes ) return true;
        return false;
    };
    auto shortenFor = [&]( const QString &candidateToken ) {
        QString stem = fullStem;
        while( !stem.isEmpty() && tooLong( stem, candidateToken ) )
        {
            stem.chop( 1 );
            if( !stem.isEmpty() && stem.at( stem.length() - 1 ).isHighSurrogate() ) stem.chop( 1 );
        }
        return stem;
    };
    const QString stem = shortenFor( token );
    if( !tooLong( stem, token ) ) return dirPrefix + stem + token;
    /* adversary e542ecc0 A2: within 15 bytes of PATH_MAX the long token cannot fit even with the whole stem removed,
     * where the base's 15-byte marker did. The short token .~<pid>-<n> (still this writer's pid and counter, and
     * reserved: batchRenderedVideoOutputPlanFromPaths refuses an output named with it) is used then. */
    const QString shortToken = QStringLiteral(".~%1-%2").arg( QString::number( pid ), QString::number( n ) ) + ext;
    const QString shortStem = shortenFor( shortToken );
    if( !tooLong( shortStem, shortToken ) ) return dirPrefix + shortStem + shortToken;
    return dirPrefix + stem + token; /* nothing fits: reserving it fails, as before */
}

bool BatchRunner::isResumePartialOf( const QString &leaf, const QString &baseName )
{
    if( baseName.isEmpty() ) return false;
    const QString head = baseName + QStringLiteral("_");
    /* <clip>_<frame>.dng.<pid>-<n>.partial, and any older <clip>_*.partial */
    if( leaf.startsWith( head, Qt::CaseInsensitive ) && leaf.endsWith( QStringLiteral(".partial"), Qt::CaseInsensitive ) )
        return true;
    /* sol r6 A3: the same name shortened to 255 before its .<pid>-<n>.partial token: what is left of the frame
     * name is a non-empty prefix of "<clip>_" */
    /* adversary b8c1326a A3: a clip name may hold a line feed (it is a legal POSIX name byte), so '.' matches it */
    static const QRegularExpression token( QStringLiteral("^(.+)\\.[0-9]+-[0-9]+\\.partial$"),
                                           QRegularExpression::CaseInsensitiveOption
                                         | QRegularExpression::DotMatchesEverythingOption );
    const QRegularExpressionMatch m = token.match( leaf );
    if( !m.hasMatch() ) return false;
    const QString kept = m.captured( 1 );
    if( !head.startsWith( kept, Qt::CaseInsensitive ) ) return false;
    /* sol r7b A4: dngPartialFilenameFor shortens a frame leaf only when <leaf><token> is longer than 255 bytes. It
     * keeps 255 - token bytes and backs off over continuation bytes (10xxxxxx), so the kept prefix is exactly that
     * cut of "<clip>_". Anything else (A.4242-1.partial for clip A: a short name is never shortened) is not this
     * clip's partial. Bytes as CdngSequenceExport hands the name to dng.c. */
    auto nameBytes = []( const QString &s ) {
#ifdef Q_OS_UNIX
        return s.toUtf8();
#else
        return s.toLatin1();
#endif
    };
    const QByteArray headBytes = nameBytes( head );
    const QByteArray keptBytes = nameBytes( kept );
    const int tokenBytes = nameBytes( leaf ).size() - keptBytes.size();
    const int limit = 255 - tokenBytes;
    /* a cut at or past the end of "<clip>_" keeps all of it, and such a leaf starts with "<clip>_" (matched above) */
    if( limit <= 0 || limit >= headBytes.size() ) return false;
    int keep = limit;
    while( keep > 0 && ( static_cast<unsigned char>( headBytes.at( keep ) ) & 0xC0 ) == 0x80 ) keep--;
    return keptBytes.size() == keep;
}

bool BatchRunner::resumePartialHasWriterToken( const QString &leaf )
{
    static const QRegularExpression token( QStringLiteral("\\.[0-9]+-[0-9]+\\.partial$"),
                                           QRegularExpression::CaseInsensitiveOption );
    return token.match( leaf ).hasMatch();
}

bool BatchRunner::resumePartialWriterIsAlive( const QString &leaf )
{
    /* adversary b8c1326a A1: dngOpenPartial names a partial <name>.<pid>-<n>.partial. A resume run of the same clip
     * (a second process, or a run started while another still writes) must not delete a partial whose writer is
     * still running: that writer's rename would fail and its frame would be lost. A partial without the token
     * (an older writer's) has no owner to ask and is swept as before. */
    static const QRegularExpression token( QStringLiteral("\\.([0-9]{1,10})-[0-9]+\\.partial$"),
                                           QRegularExpression::CaseInsensitiveOption );
    const QRegularExpressionMatch m = token.match( leaf );
    if( !m.hasMatch() ) return false;
    bool ok = false;
    const qulonglong pid = m.captured( 1 ).toULongLong( &ok );
    if( !ok || pid > 0xFFFFFFFFull ) return false;
    return dngPartialWriterIsAlive( static_cast<unsigned long>( pid ) ) != 0;
}

bool BatchRunner::resumeFolderIsNetworkStorage( const QString &folder, const QByteArray &fileSystemType, bool remoteDrive )
{
    if( remoteDrive ) return true;
    QString p = folder;
    p.replace( QLatin1Char('\\'), QLatin1Char('/') );
    /* \\?\UNC\server\share is a share; \\?\C:\ and \\.\ are local device paths */
    if( p.startsWith( QStringLiteral("//?/UNC/"), Qt::CaseInsensitive ) ) return true;
    if( p.startsWith( QStringLiteral("//") ) && !p.startsWith( QStringLiteral("//?/") ) && !p.startsWith( QStringLiteral("//./") ) )
        return true;
    const QByteArray t = fileSystemType.toLower();
    if( t.startsWith( "nfs" ) || t.startsWith( "smb" ) || t.startsWith( "fuse." ) ) return true;
    static const QList<QByteArray> network = { "cifs", "afpfs", "webdav", "davfs", "ncpfs", "9p", "afs", "ceph",
                                               "glusterfs", "lustre", "gpfs", "beegfs", "ocfs2", "gfs2", "coda",
                                               "orangefs", "pvfs2", "fhgfs", "vboxsf", "prl_fs", "virtiofs" };
    return network.contains( t );
}

/* RAW-LEVELS-AUTO-DETECT-1 r4 (Grok G4): <outputRoot>/<clip>/<clip>.rawlevels names the RAW levels the frames beside
 * it were written with (batch_resume::rawLevelsRecord); --resume credits a prefix only under a matching record. */
static QString cdngLevelsRecordPath( const QString &outputRoot, const QString &baseName )
{
    return QDir( outputRoot + QStringLiteral("/") + baseName ).filePath( baseName + QStringLiteral(".rawlevels") );
}

/* r16 (adversary dcdaa39e A5): the clip folder lock is named after the folder's FINAL path (junctions and symlinks
 * resolved), so every path that reaches one folder (<outA>/<clip> and <outB>/<clip> junctioned to it) takes the one lock
 * beside its target: <final folder>.rawlevels.lock. A folder that does not exist yet is named under the output root's final
 * path. Unresolvable paths fall back to the absolute path. */
static QString finalPathOf( const QString &path )
{
#ifdef Q_OS_WIN
    const std::wstring native = QDir::toNativeSeparators( QFileInfo( path ).absoluteFilePath() ).toStdWString();
    /* FILE_SHARE_READ | WRITE | DELETE, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS (a directory handle) */
    void *handle = CreateFileW( native.c_str(), 0, 0x7, nullptr, 3, 0x02000000, nullptr );
    if( handle == reinterpret_cast<void *>( static_cast<intptr_t>( -1 ) ) ) return QString();
    std::vector<wchar_t> buffer( 32768 );
    const unsigned long n = GetFinalPathNameByHandleW( handle, buffer.data(), static_cast<unsigned long>( buffer.size() ), 0 );
    CloseHandle( handle );
    if( n == 0 || n >= buffer.size() ) return QString();
    QString resolved = QString::fromWCharArray( buffer.data(), static_cast<int>( n ) );
    if( resolved.startsWith( QStringLiteral( "\\\\?\\UNC\\" ) ) ) resolved = QStringLiteral( "\\\\" ) + resolved.mid( 8 );
    else if( resolved.startsWith( QStringLiteral( "\\\\?\\" ) ) ) resolved = resolved.mid( 4 );
    return QDir::fromNativeSeparators( resolved );
#else
    return QFileInfo( path ).canonicalFilePath();
#endif
}

static QString clipFolderFinalPath( const QString &outputRoot, const QString &baseName )
{
    QString folder = finalPathOf( QDir( outputRoot ).filePath( baseName ) );
    if( folder.isEmpty() )
    {
        const QString root = finalPathOf( outputRoot );
        folder = ( root.isEmpty() ? QDir( outputRoot ).absolutePath() : root ) + QStringLiteral( "/" ) + baseName;
    }
    return folder;
}

static QString clipFolderLockPath( const QString &folder )
{
    /* r17b (adversary 9d33bd0c A3): keep the folder lock inside the resolved clip folder (.rawlevels.lock) so a clip
     * named "<other>.rawlevels.lock" never collides with another clip's lock file in the shared output root, and the
     * lock leaf is always 15 bytes. */
    return folder + QStringLiteral("/.rawlevels.lock");
}

QString BatchRunner::clipFolderLockPath( const QString &outputRoot, const QString &baseName )
{
    return ::clipFolderLockPath( clipFolderFinalPath( outputRoot, baseName ) );
}

QString BatchRunner::clipFolderLockPathForFolder( const QString &folder )
{
    const QString resolved = finalPathOf( folder );
    return ::clipFolderLockPath( resolved.isEmpty() ? QFileInfo( folder ).absoluteFilePath() : resolved );
}

/* r8 (adversary b6d19a48 A4): false when the folder, the open, the write or the commit fails (QSaveFile then leaves no
 * record), so the caller can say the next --resume restarts from cut-in. */
static bool writeCdngLevelsRecord( const QString &outputRoot, const QString &baseName, const std::string &record )
{
    if( !QDir().mkpath( outputRoot + QStringLiteral("/") + baseName ) ) return false;
    QSaveFile file( cdngLevelsRecordPath( outputRoot, baseName ) );
    if( !file.open( QIODevice::WriteOnly ) ) return false;
    const QByteArray bytes = QByteArray::fromStdString( record + "\n" );
    if( file.write( bytes ) != bytes.size() )
    {
        file.cancelWriting();
        return false;
    }
    return file.commit();
}

/* r10 (opus key3 r9 blocker, fable r9 B1/B2, sol r9 blocker 3): every frame file of this clip in its own output folder
 * (<clip>_<digits>.dng, the name CdngSequenceExport gives a frame, compared without case as the file system does). When
 * the levels record is absent or names other levels, these frames are not vouched for, so they are removed before the
 * first frame of a new attempt is written: the folder then never holds two RAW level pairs, and the record this attempt
 * publishes up front is true for every frame on disk from that moment on. False (with the name) when one cannot be
 * removed; nothing has been written then, and the caller fails the clip.
 * r15 (sol r14 B1 / B3, batch_resume::planUnvouchedFrameRemoval): only frames of the requested range (inRangeKeys) are
 * removed; a frame outside it is kept (*keptOutside), and so is the folder's state when its listing fails (*listingOk
 * false: a readable folder always lists "."). *publishRecord says whether the record may then vouch for the folder. */
static bool removeUnvouchedCdngFrames( const QString &outputRoot, const QString &baseName,
                                       const std::set<std::string> &inRangeKeys, int *removed, int *keptOutside,
                                       bool *listingOk, bool *publishRecord, QString *failed )
{
    QDir dir( outputRoot + QStringLiteral("/") + baseName );
    if( !dir.exists() ) return true;
    const QString prefix = baseName + QStringLiteral("_");
    const QStringList listing = dir.entryList( QDir::AllEntries | QDir::Hidden | QDir::System );
    QStringList frames;
    std::vector<std::string> frameKeys;
    for( const QString &name : listing )
    {
        if( name.size() <= prefix.size() + 4 || !name.startsWith( prefix, Qt::CaseInsensitive )
         || !name.endsWith( QStringLiteral(".dng"), Qt::CaseInsensitive ) ) continue;
        bool digits = true;
        for( int i = prefix.size(); i < name.size() - 4 && digits; ++i ) digits = name.at( i ).isDigit() && name.at( i ).unicode() < 128;
        if( !digits || !QFileInfo( dir.filePath( name ) ).isFile() ) continue;
        frames << name;
        frameKeys.push_back( name.toLower().toStdString() );
    }
    const bool listed = listing.contains( QStringLiteral(".") );
    const batch_resume::FrameRemovalPlan plan = batch_resume::planUnvouchedFrameRemoval( listed, frameKeys, inRangeKeys );
    if( listingOk ) *listingOk = listed;
    if( keptOutside ) *keptOutside = static_cast<int>( plan.keptOutsideRange );
    if( publishRecord ) *publishRecord = plan.publishRecord;
    for( const size_t i : plan.remove )
    {
        if( !dir.remove( frames.at( static_cast<int>( i ) ) ) )
        {
            if( failed ) *failed = frames.at( static_cast<int>( i ) );
            return false;
        }
        if( removed ) ++*removed;
    }
    return true;
}

/* r15 (sol r14 B2): what the DNG writer reads from its properties file (CdngSequenceExport passes
 * <Documents>/mlv-dng-params.txt to saveDngFrame, whose "BlackLevel" / "WhiteLevel" lines override the levels written):
 * a SHA-256 of its bytes for the levels record, empty when the file is absent or unreadable (the writer then reads none). */
static std::string dngPropertiesDigest()
{
    const QString path = QStandardPaths::writableLocation( QStandardPaths::DocumentsLocation )
                       + QStringLiteral("/mlv-dng-params.txt");
    return BatchRunner::dngPropertiesDigestForPath( path );
}

std::string BatchRunner::dngPropertiesDigestForPath( const QString &path )
{
    QFile file( path );
    if( !file.open( QIODevice::ReadOnly ) )
    {
        /* r17b (adversary 9d33bd0c A1): an existing (or dangling-symlink) file that could not be opened is unreadable,
         * never absent: the writer or another process may still read or unlock it. */
        const QFileInfo info( path );
        return ( info.exists() || info.isSymLink() ) ? std::string( "unreadable" ) : std::string();
    }
    QCryptographicHash hash( QCryptographicHash::Sha256 );
    if( !hash.addData( &file ) ) return std::string( "unreadable" );
    return hash.result().toHex().toStdString();
}

static bool readDngRawLevels( const QString &path, int *black, int *white )
{
    QFile f( path );
    if( !f.open( QIODevice::ReadOnly ) ) return false;
    const QByteArray b = f.read( 1 << 16 );
    if( b.size() < 8 ) return false;
    const bool le = b.at( 0 ) == 'I' && b.at( 1 ) == 'I';
    const bool be = b.at( 0 ) == 'M' && b.at( 1 ) == 'M';
    if( !le && !be ) return false;
    const unsigned char *p = reinterpret_cast<const unsigned char *>( b.constData() );
    auto u16 = [&]( long long o ) -> long long {
        if( o < 0 || o + 2 > b.size() ) return -1;
        return le ? ( p[o] | ( p[o + 1] << 8 ) ) : ( ( p[o] << 8 ) | p[o + 1] );
    };
    auto u32 = [&]( long long o ) -> long long {
        if( o < 0 || o + 4 > b.size() ) return -1;
        const unsigned long long v = le
            ? ( p[o] | ( p[o + 1] << 8 ) | ( p[o + 2] << 16 ) | ( static_cast<unsigned long long>( p[o + 3] ) << 24 ) )
            : ( ( static_cast<unsigned long long>( p[o] ) << 24 ) | ( p[o + 1] << 16 ) | ( p[o + 2] << 8 ) | p[o + 3] );
        return static_cast<long long>( v );
    };
    const long long ifd = u32( 4 );
    const long long n = u16( ifd );
    if( ifd < 8 || n <= 0 ) return false;
    bool gotBlack = false;
    bool gotWhite = false;
    for( long long i = 0; i < n; ++i )
    {
        const long long e = ifd + 2 + 12 * i;
        const long long tag = u16( e );
        if( tag < 0 ) return false;
        if( tag != 50714 && tag != 50717 ) continue;
        const long long type = u16( e + 2 );
        const long long count = u32( e + 4 );
        if( count != 1 ) continue;
        const long long val = ( type == 3 ) ? u16( e + 8 ) : ( type == 4 ? u32( e + 8 ) : -1 );
        if( val < 0 ) continue;
        if( tag == 50714 ) { if( black ) *black = static_cast<int>( val ); gotBlack = true; }
        else { if( white ) *white = static_cast<int>( val ); gotWhite = true; }
    }
    return gotBlack && gotWhite;
}

/* r18 (Codex K6): the exact DNG (BlackLevel, WhiteLevel) pair CdngSequenceExport writes when no properties file
 * overrides it, so --resume and post-export verification check every DNG against the expected pair rather than only
 * checking self-consistency across credited frames. */
static bool expectedDngRawLevels( mlvObject_t *mlvObject,
                                  bool rawFixesEnabled,
                                  bool lookAssistApplied,
                                  int *expectedBlack,
                                  int *expectedWhite )
{
    if( !mlvObject || !mlvObject->llrawproc ) return false;
    if( !lookAssistApplied && llrpGetDualIsoMode( mlvObject ) == 0 )
    {
        if( expectedBlack ) *expectedBlack = static_cast<int>( getMlvBlackLevel( mlvObject ) );
        if( expectedWhite ) *expectedWhite = static_cast<int>( getMlvWhiteLevel( mlvObject ) );
        return true;
    }
    const size_t rawWidth = static_cast<size_t>( getMlvWidth( mlvObject ) );
    const size_t rawHeight = static_cast<size_t>( getMlvHeight( mlvObject ) );
    if( rawWidth == 0 || rawHeight == 0
     || rawWidth > SIZE_MAX / rawHeight
     || rawWidth * rawHeight > SIZE_MAX / 3u
     || rawWidth * rawHeight * 3u > SIZE_MAX / sizeof( uint16_t ) )
        return false;
    uint16_t *imgBuffer = static_cast<uint16_t *>( malloc( rawWidth * rawHeight * 3u * sizeof( uint16_t ) ) );
    if( !imgBuffer ) return false;
    setMlvAlwaysUseAmaze( mlvObject );
    llrpResetFpmStatus( mlvObject );
    llrpResetBpmStatus( mlvObject );
    llrpComputeStripesOn( mlvObject );
    mlvObject->current_cached_frame_active = 0;
    if( rawFixesEnabled || lookAssistApplied ) mlvObject->llrawproc->fix_raw = 1;
    if( !qEnvironmentVariableIsSet( "MLVAPP_EXPORT_BAKE_CHROMA_SMOOTH" ) )
        llrpSetChromaSmoothMode( mlvObject, 0 );
    getMlvProcessedFrame16( mlvObject, 0, imgBuffer, mlvappEffectiveWorkerThreadCount() );
    free( imgBuffer );
    if( mlvObject->llrawproc->dng_white_level <= 0 ) return false;
    if( expectedBlack ) *expectedBlack = mlvObject->llrawproc->dng_black_level;
    if( expectedWhite ) *expectedWhite = mlvObject->llrawproc->dng_white_level;
    return true;
}

int BatchRunner::withdrawStaleLevelsRecord( const QString &clipRoot,
                                            const QString &baseName,
                                            const QString &levelsRecordPath,
                                            const QStringList &rangeFramePaths,
                                            QString *errorOut )
{
    Q_UNUSED( clipRoot );
    Q_UNUSED( baseName );
    QFile::remove( levelsRecordPath );
    const bool recordGone = !QFileInfo::exists( levelsRecordPath );
    bool rangeFramesGone = !rangeFramePaths.isEmpty();
    QString firstHeldFrame;
    if( !recordGone )
    {
        /* r17b (adversary 9d33bd0c A2): when the record stays held, clear EVERY exported frame in the range so no
         * sub-range resume (such as cutIn=2, cutOut=2) can credit a surviving tainted frame. */
        for( const QString &framePath : rangeFramePaths )
        {
            if( QFileInfo::exists( framePath ) )
            {
                QFile::remove( framePath );
                if( QFileInfo::exists( framePath ) )
                {
                    rangeFramesGone = false;
                    if( firstHeldFrame.isEmpty() ) firstHeldFrame = framePath;
                }
            }
        }
    }
    const batch_resume::RecordWithdrawal outcome = batch_resume::levelsRecordWithdrawal( recordGone, rangeFramesGone );
    if( errorOut )
    {
        switch( outcome )
        {
            case batch_resume::RecordWithdrawal::Withdrawn:
                *errorOut = QStringLiteral("DNG properties file changed during the export: frames may carry different levels; "
                                           "the RAW levels record was withdrawn, so a later --resume rewrites the range");
                break;
            case batch_resume::RecordWithdrawal::FirstFrameRemoved:
                *errorOut = QStringLiteral("DNG properties file changed during the export: frames may carry different levels; "
                                           "the RAW levels record could not be removed, so the exported frames of the range "
                                           "were removed and a later --resume rewrites the range");
                break;
            case batch_resume::RecordWithdrawal::Held:
                *errorOut = QStringLiteral("DNG properties file changed during the export: frames may carry different levels, "
                                           "and neither the RAW levels record %1 nor frame %2 could be removed: "
                                           "a later --resume may credit mixed frames until one of them is deleted")
                                .arg( QDir::toNativeSeparators( levelsRecordPath ), QDir::toNativeSeparators( firstHeldFrame ) );
                break;
        }
    }
    return static_cast<int>( outcome );
}

void BatchRunner::setPartialRemovalClockForTests( const PartialRemovalClock *clock )
{
    s_partialRemovalClock = clock ? clock : &kPartialRemovalClock;
}

QString BatchRunner::removeRenderedPartialForTests( const QString &partialPath )
{
    return removeRenderedPartial( partialPath );
}

static BatchRunner::ExportLoopMlvMutatorForTests s_exportLoopMlvMutatorForTests = nullptr;
static bool s_overrideExporterCaptureForTests = false;
static int s_overrideExporterBlackForTests = -1;
static int s_overrideExporterWhiteForTests = -1;

void BatchRunner::setExportLoopMlvMutatorForTests( ExportLoopMlvMutatorForTests fn )
{
    s_exportLoopMlvMutatorForTests = fn;
}

void BatchRunner::setExporterCaptureOverrideForTests( bool enabled, int frozenBlack, int frozenWhite )
{
    s_overrideExporterCaptureForTests = enabled;
    s_overrideExporterBlackForTests = frozenBlack;
    s_overrideExporterWhiteForTests = frozenWhite;
}

bool BatchRunner::postExportDngLevelsOk( const QString &clipRoot,
                                         const QString &baseName,
                                         mlvObject_t *mlvObject,
                                         uint32_t cutIn,
                                         uint32_t cutOut,
                                         bool haveFrozenExpectedLevels,
                                         int expectedBlack,
                                         int expectedWhite,
                                         int maxAllowedMissing )
{
    /* Fail closed whenever a valid frozen expected pair could not be captured: never skip expected-pair
     * checking under an active .rawlevels vouch. */
    if( !haveFrozenExpectedLevels || expectedWhite <= 0 || !mlvObject || cutIn == 0 || cutOut < cutIn || maxAllowedMissing < 0 )
        return false;
    int missingCount = 0;
    int checkedCount = 0;
    bool firstSet = false;
    int firstBlack = -1;
    int firstWhite = -1;
    for( uint32_t fi = cutIn - 1; fi < cutOut; ++fi )
    {
        const QString framePath = QDir( clipRoot + QStringLiteral("/") + baseName ).filePath(
            QStringLiteral("%1_%2.dng").arg( baseName,
                                             QStringLiteral("%1").arg( getMlvFrameNumber( mlvObject, fi ), 6, 10, QChar('0') ) ) );
        if( !QFileInfo( framePath ).isFile() )
        {
            if( ++missingCount > maxAllowedMissing ) return false;
            continue;
        }
        int b = -1, w = -1;
        if( !readDngRawLevels( framePath, &b, &w ) ) return false;
        if( b != expectedBlack || w != expectedWhite ) return false;
        if( !firstSet ) { firstBlack = b; firstWhite = w; firstSet = true; }
        else if( b != firstBlack || w != firstWhite ) return false;
        ++checkedCount;
    }
    return checkedCount > 0;
}

/* adversary 6689da93 A1: whether the folder a resume sweep runs in is on network storage (see the header) */
static bool resumeSweepFolderIsShared( const QString &folder )
{
    bool remoteDrive = false;
#ifdef Q_OS_WIN
    const QString abs = QDir::toNativeSeparators( QFileInfo( folder ).absoluteFilePath() );
    if( abs.length() >= 2 && abs.at( 1 ) == QLatin1Char(':') )
    {
        const std::wstring root = abs.left( 2 ).toStdWString() + L"\\";
        remoteDrive = GetDriveTypeW( root.c_str() ) == 4u; /* DRIVE_REMOTE */
    }
#endif
    return BatchRunner::resumeFolderIsNetworkStorage( QFileInfo( folder ).absoluteFilePath(),
                                                      QStorageInfo( folder ).fileSystemType(), remoteDrive );
}

void BatchRunner::logClipFailure( const QString &clip, const ProcessResult &res )
{
    /* adversary 86382f40 A1: the error text can name a path in a form nobody registered (the absolute clip path the
     * open error prints, an output path built from parts); it is registered whole before it is printed (F5) */
    knowProgressStrings( QStringList() << res.errorMessage );
    BatchLogger::out(QStringLiteral("[BATCH] FAIL %1 error=%2 exported=%3 skipped=%4 elapsed=%5\n")
               .arg( clip,
                     res.errorMessage,
                     QString::number( res.framesExported ),
                     QString::number( res.framesSkipped ),
                     QString::number( res.elapsedSeconds, 'f', 1 ) ));
}

bool BatchRunner::publishRenderedOutput( const QString &partialPath, const QString &finalPath )
{
    /* adversary 86382f40 A4: one replacing rename, never remove-then-rename: a stop between the two, or a rename that
     * fails, lost the good final. MoveFileExW(REPLACE_EXISTING) on Windows (through \\?\ paths, as dngCommitPartial
     * addresses its final), rename(2) elsewhere; both replace the final in one step. */
    if( partialPath.isEmpty() || finalPath.isEmpty() ) return false;
#ifdef Q_OS_WIN
    auto longPath = []( const QString &path ) {
        const std::wstring full = QDir::toNativeSeparators( QFileInfo( path ).absoluteFilePath() ).toStdWString();
        std::wstring out( full.size() + 16, L'\0' );
        if( dngLongPathFromFullPathW( full.c_str(), &out[0], out.size() ) != 0 ) return std::wstring();
        out.resize( wcslen( out.c_str() ) );
        return out;
    };
    const std::wstring from = longPath( partialPath );
    const std::wstring to = longPath( finalPath );
    if( from.empty() || to.empty() ) return false;
    return MoveFileExW( from.c_str(), to.c_str(), 0x1ul /* MOVEFILE_REPLACE_EXISTING */ | 0x8ul /* WRITE_THROUGH */ ) != 0;
#else
    return std::rename( QFile::encodeName( partialPath ).constData(), QFile::encodeName( finalPath ).constData() ) == 0;
#endif
}

QString BatchRunner::renderedPartialPathFor( const QString &finalPath, qint64 pid, QAtomicInt &counter )
{
    /* sol r6 A1: a name is only this writer's once it has created the file. A candidate that already exists
     * (another clip published under that name, or another writer holds it) is skipped, never deleted, so every
     * later removal of the partial deletes this writer's own file only. ffmpeg runs with -y and overwrites the
     * reserved empty file. */
    for( int attempt = 0; attempt < 64; ++attempt )
    {
        const QString candidate = renderedPartialCandidate( finalPath, pid, counter.fetchAndAddRelaxed( 1 ) + 1 );
        if( candidate.isEmpty() ) return candidate;
        QFile reserve( candidate );
        if( reserve.open( QIODevice::WriteOnly | QIODevice::NewOnly ) )
        {
            reserve.close();
            return candidate;
        }
        if( !QFileInfo::exists( candidate ) ) return QString(); /* no folder, or not writable: no name is reservable */
    }
    return QString();
}

int BatchRunner::exportRenderedVideoFile(
    const QString &mlvPath,
    ReceiptSettings *receipt,
    const BatchRenderedVideoJobPlan &preflightPlan,
    const BatchRenderedVideoRenderSettings &renderSettings,
    debayeradvisor::Verdict *adviceOut)
{
    QElapsedTimer clipTimer;
    clipTimer.start();

    const QString baseName = QFileInfo(mlvPath).completeBaseName();

    /* ---- Open the clip ------------------------------------------------- */
    int mlvErr = MLV_ERR_NONE;
    char mlvErrMsg[256] = { 0 };

#ifdef Q_OS_UNIX
    mlvObject_t *mlvObject = initMlvObjectWithClip(
        mlvPath.toUtf8().data(), MLV_OPEN_FULL, &mlvErr, mlvErrMsg );
#else
    mlvObject_t *mlvObject = initMlvObjectWithClip(
        mlvPath.toLatin1().data(), MLV_OPEN_FULL, &mlvErr, mlvErrMsg );
#endif

    if( mlvErr )
    {
        BatchLogger::err(QStringLiteral("[BATCH] ERROR: Cannot open MLV for rendered export: %1. %2\n")
            .arg(mlvPath, QString(mlvErrMsg)));
        if( mlvObject ) freeMlvObject( mlvObject );
        return 3;
    }

    processingObject_t *processingObject = initProcessingObject();
    setMlvProcessing( mlvObject, processingObject );
    disableMlvCaching( mlvObject );
    setMlvCpuCores( mlvObject, mlvappEffectiveWorkerThreadCount() );
    /* r15 (sol r14 B2): once the clip is open, any failure before the advice (invalid cut, Look Assist exception)
     * preserves the clip's CURV domain so a CURV clip always logs confidence=low reason=curv-domain. */
    if( adviceOut )
        *adviceOut = debayerAdvisorNotReachedVerdict(
            receipt->debayer(), BatchContext::debayerAdvisorApply(), mlvObject );

    const uint32_t totalFrames = getMlvFrames( mlvObject );
    BatchProgressJson::setCurrentClip( baseName ); /* sol A8 */
    /* adversary 4c5834af A1: every line that carries a clip name, path or message substitutes all of its
     * values in ONE arg() call. A chained arg() rescans the text the previous one inserted, so a clip named
     * "A%2" printed as "A<frames>": the F5 known string no longer matched and a line feed in the name could
     * forge an event. */
    BatchLogger::out(QStringLiteral("[BATCH] FILE %1 frames=%2\n")
        .arg( baseName, QString::number( totalFrames ) ));

    /* ---- Frame range, identical rules to the CDNG runner ---------------- */
    uint32_t cutIn  = receipt->cutIn();
    uint32_t cutOut = receipt->cutOut();
    if( cutIn == 0 )  cutIn  = 1;
    if( cutOut == 0 || cutOut > totalFrames ) cutOut = totalFrames;

    if( cutIn > totalFrames || cutIn > cutOut )
    {
        BatchLogger::err(QStringLiteral("[BATCH] ERROR: Receipt cut-in %1 is past clip end (frames=%2, cut-out=%3)\n")
            .arg( QString::number( cutIn ), QString::number( totalFrames ), QString::number( cutOut ) ));
        freeMlvObject( mlvObject );
        freeProcessingObject( processingObject );
        return 4;
    }

    const uint32_t unclampedCutOut = cutOut;
    cutOut = CdngSequenceExport::cutOutClampedForMaxFrames(
        cutIn, cutOut, BatchContext::maxFrames() );
    if( cutOut != unclampedCutOut )
    {
        BatchLogger::out(QStringLiteral("[BATCH] MAX_FRAMES %1 max=%2 cutIn=%3 cutOut=%4 originalCutOut=%5\n")
            .arg( baseName, QString::number( BatchContext::maxFrames() ),
                  QString::number( cutIn ), QString::number( cutOut ), QString::number( unclampedCutOut ) ));
    }
    const uint32_t framesToExport = cutOut - cutIn + 1;

    /* ---- Receipt -> pipeline, the same call the CDNG runner makes ------- */
    knowReceiptStrings( receipt, mlvPath ); /* F5: dark-frame warnings and the GRADE transfer text below */
    const rawlevels::Policy rawLevelsPolicy = rawlevels::importPolicy( BatchContext::rawLevelsValidate() );
    const bool requireForcedHq = receipt->dualIso() == DISO_20BIT
                              && receipt->dualIsoForced() == DISO_FORCED
                              && !receiptHasUsableDetectedDualIsoPair( mlvObject );
    if( requireForcedHq && llrpGetDualIsoValidity( mlvObject ) == DISO_VALID )
    {
        /* Equal-ISO DISO blocks report DISO_VALID in llrawproc.c:9538; force
         * validity before applyToMlv so the sanitizer preserves explicit
         * forced-HQ calibration instead of turning reconstruction off. */
        llrpSetDualIsoValidity( mlvObject, 1 );
    }
    ReceiptApplier::applyToMlv( receipt, mlvObject, processingObject, &rawLevelsPolicy );
    if( !ReceiptApplier::matchesDarkFrame( *receipt, mlvObject ) )
    {
        freeMlvObject( mlvObject );
        freeProcessingObject( processingObject );
        BatchLogger::err( QStringLiteral("[BATCH] ERROR: external dark frame changed or unavailable.\n") );
        return 4;
    }
    if( requireForcedHq && !receiptPrepareForcedHqRender( receipt, mlvObject ) )
    {
        BatchLogger::err(QStringLiteral("[BATCH] ERROR: RENDER_DUAL_ISO_INVALID clip=%1 forced HQ requires raw fixes and valid or automatic calibration.\n").arg(baseName));
        freeMlvObject( mlvObject );
        freeProcessingObject( processingObject );
        return 4;
    }

    /* Look Assist, in the same state and on the same clip-wide anchor frame CDNG analyses
     * (exportSingleFile), so both routes reach the same verdict. Look Assist writes its
     * grade into the receipt and pushes only white balance and raw levels; a rendered
     * frame shows only processing-object state, so the rest of the grade is pushed into
     * the processing object too. Off (receipt or MLVAPP_NO_LOOK_ASSIST) or a skipped
     * analysis returns false and nothing more is pushed. The cancel scope is installed
     * first, so Ctrl+C during the analysis is the typed cancellation below, not a kill
     * (adversary A9 on 16d54744). */
    BatchRenderCancelScope cancelScope;
    // One process can render the same input with multiple receipts.
    const bool evidenceMode = mlvLookAssistEvidenceEnabled();
    const QString evidenceId = evidenceMode ? QUuid::createUuid().toString( QUuid::Id128 ) : QString();
    bool lookAssistApplied = false;
    try
    {
        lookAssistApplied = ReceiptApplier::applyHeadlessLookAssist(
            receipt, mlvObject, processingObject,
            CdngSequenceExport::lookAssistAnalysisFrameIndex( cutIn, cutIn ), false, nullptr, evidenceId );
    }
    catch( ... )
    {
        /* An exception out of the analysis (std::bad_alloc in a curve decision) is a failure exit of this job, with
         * its cleanup, never an exception out of the runner (r6 adversary A3 on 624f97d7). */
        freeMlvObject( mlvObject );
        freeProcessingObject( processingObject );
        return renderedPreEncodeExit( 4,
            QStringLiteral("[BATCH] ERROR: Look Assist analysis failed (out of memory or internal error). clip=%1\n").arg(baseName),
            baseName, framesToExport, QString() );
    }
    if( lookAssistApplied )
    {
        if( !ReceiptApplier::applyLookAssistGradeToProcessing( receipt, processingObject ) )
        {
            freeMlvObject( mlvObject );
            freeProcessingObject( processingObject );
            return renderedPreEncodeExit( 4,
                QStringLiteral("[BATCH] ERROR: Look Assist curve installation failed. clip=%1\n").arg(baseName),
                baseName, framesToExport, QString() );
        }
        resetMlvCache( mlvObject );
        resetMlvCachedFrame( mlvObject );
        BatchLogger::out(QStringLiteral("[BATCH] RENDER_LOOK applied=true exposure=%1 contrast=%2\n")
            .arg( QString::number( receipt->exposure() ), QString::number( receipt->contrast() ) ));
    }

    /* DEBAYER-ADVISOR-1: recommend a debayer from the clip's own RAW frames (first, middle and last of the cut), in the
     * state the receipt and Look Assist left. It reads RAW frames only (getMlvRawFrameUint16Uncached: no cache, no
     * processing state), so the export is unchanged unless --debayer-advisor-apply is given AND the verdict is a
     * medium/high-confidence mismatch; then the receipt's debayer is replaced before the shared debayer switch below.
     * Any exception is status=error and the job continues unchanged. */
    debayeradvisor::Verdict verdict;
    try
    {
        verdict = adviseClipDebayer( mlvObject, receipt->debayer(), cutIn, cutOut, BatchContext::debayerAdvisorApply() );
    }
    catch( ... )
    {
        verdict = debayerAdvisorErrorVerdict( receipt->debayer(), BatchContext::debayerAdvisorApply(), mlvObject );
    }
    if( debayeradvisor::debayerAdvisorShouldApply( verdict, BatchContext::debayerAdvisorApply() ) )
        receipt->setDebayer( verdict.recommended );
    /* r13 (sol r7 B1): until the advisor's pick has rendered a frame the encoder took, the caller holds the advice with
     * applied=0 and the receipt's debayer as used, so a render refused before that (grade exit 5, a cancel, a plan,
     * partial, encoder or buffer failure) is never logged or counted as rendered with the advisor's debayer. The frame
     * loop hands back the verdict itself after the first written frame. BatchRunner::run prints the per-clip record
     * (sol r7 B3: also for a clip that never reached this point). */
    if( adviceOut ) *adviceOut = debayeradvisor::debayerAdvisorUnrendered( verdict );

    /* A Ctrl+C during the analysis is the typed cancellation before the plan is checked or the
     * encoder spawned; every exit from here to the frame loop checks the flag first (r2 B3). */
    if( BatchRenderCancelScope::cancelled() )
    {
        freeMlvObject( mlvObject );
        freeProcessingObject( processingObject );
        return renderedCancelledBeforeEncode( baseName, framesToExport, QString() );
    }

    /* BATCH-RECEIPT-ENGINE-UNIFY-1: the grade half of the receipt (contrast, saturation, curves, LUT,
     * filters, sharpening, vignette, CA, ...) through the engine the GUI handlers share; Look Assist above
     * already wrote its grade into the receipt, so this pushes that grade too. A grade stage the headless
     * path cannot honour refuses the job (exit 5) rather than exporting a different picture; a cancel seen
     * around that refusal is the typed cancellation (renderedPreEncodeExit). */
    const ReceiptGradeResult grade = ReceiptGradeApplier::applyGrade( receipt, mlvObject, processingObject );
    for( const QString &warning : grade.warnings )
        BatchLogger::err( QStringLiteral("[BATCH] WARNING %1: %2\n").arg( baseName, warning ) );
    if( !grade.unsupported.isEmpty() )
    {
        const QString unsupportedLine = QStringLiteral("[BATCH] ERROR: RECEIPT_UNSUPPORTED %1 stages=%2. The headless rendered export cannot reproduce these receipt stages; export this clip from the GUI or remove them from the receipt.\n")
            .arg( baseName, grade.unsupported.join( QLatin1Char(',') ) );
        freeMlvObject( mlvObject );
        freeProcessingObject( processingObject );
        return renderedPreEncodeExit( 5, unsupportedLine, baseName, framesToExport, QString() );
    }

    /* Debayer. ReceiptApplier does not set it because CDNG writes Bayer data and never
     * debayers; a rendered export does (the receipt-driven branch of MainWindow::startExportPipe;
     * the GUI's m_exportDebayerMode override has no CLI surface, so the receipt IS the authority). */
    ReceiptGradeApplier::applyDebayer( receipt, mlvObject );

    ReceiptApplier::printFingerprint( mlvObject, processingObject );
    BatchLogger::out( ReceiptGradeApplier::gradeFingerprint( processingObject ) );
    const QString evidenceGrade = evidenceMode ? ReceiptGradeApplier::gradeFingerprint( processingObject ).trimmed() : QString();
    QJsonArray decodedRaw, decodedRgb;
    const QString gradationDigest = evidenceMode ? ReceiptApplier::gradationDigest( processingObject ) : QString();

    /* ---- Complete the plan against the clip's real geometry ------------- */
    double stretchX = STRETCH_H_100;
    double stretchY = STRETCH_V_100;
    CdngSequenceExport::effectiveStretchFactors( receipt->stretchFactorX(),
                                          receipt->stretchFactorY(),
                                          getMlvAspectRatio( mlvObject ),
                                          &stretchX, &stretchY );

    const BatchRenderedVideoSourceMetadata metadata =
        CdngSequenceExport::renderedVideoSourceMetadataFromClipState(
            static_cast<int>(getMlvWidth( mlvObject )),
            static_cast<int>(getMlvHeight( mlvObject )),
            getMlvFramerate( mlvObject ),
            stretchX,
            stretchY,
            static_cast<int>(totalFrames) );

    const BatchRenderedVideoSourceAudioPlan sourceAudioPlan =
        renderedVideoSourceAudioPlanFromOpenMlv( mlvObject, mlvPath );
    const BatchRenderedVideoJobPlan plan =
        batchRenderedVideoJobPlanWithMetadata(
            batchRenderedVideoJobPlanWithSourceAudio( preflightPlan, sourceAudioPlan ),
            metadata,
            renderSettings );

    if( !plan.runnable )
    {
        freeMlvObject( mlvObject );
        freeProcessingObject( processingObject );
        return renderedPreEncodeExit( 2,
            QStringLiteral("[BATCH] ERROR: BatchRunner rendered-video job is not runnable. clip=%1 %2.\n")
                .arg(baseName, batchRenderedVideoJobPlanSummary(plan)),
            baseName, framesToExport, QString() );
    }

    if( !plan.runnerPrerequisites.limitation.isEmpty()
     && sourceAudioPlan.sourceAudioPresent )
    {
        BatchLogger::out(QStringLiteral("[BATCH] RENDER_AUDIO_DROPPED %1 reason=%2\n")
            .arg(baseName, plan.runnerPrerequisites.limitation));
    }

    /* ---- Atomic write target -------------------------------------------- */
    const QString finalPath = plan.outputPlan.outputPath;
    /* sol r5 A1: the partial name carries this process's id and a counter, so it can never be another clip's
     * output (a clip named "take.mlvapp-partial" exports to the plain marker name).
     * sol r6 A1: and it is created here, before ffmpeg starts, skipping any name that already exists, so no
     * file another clip published is ever taken or deleted as this clip's partial. So there is no stale partial to
     * remove (master's stale-partial removal does not apply), and from the reservation on, the file at partialPath is
     * this run's own: every exit after it removes it and names only what it removed (exit helpers, ownFile).
     * A cancel already seen creates nothing; the mkpath can block on a share, so a cancel that landed while it waited
     * creates nothing either (EXPORT-PRORES-LOOK-ASSIST-1 r6 A2 on 624f97d7, r8 A1 on 9221e0ac). */
    if( BatchRenderCancelScope::cancelled() )
    {
        freeMlvObject( mlvObject );
        freeProcessingObject( processingObject );
        return renderedCancelledBeforeEncode( baseName, framesToExport, QString() );
    }
    if( !finalPath.trimmed().isEmpty() ) QDir().mkpath( QFileInfo( finalPath ).absolutePath() );
    if( BatchRenderCancelScope::cancelled() )
    {
        freeMlvObject( mlvObject );
        freeProcessingObject( processingObject );
        return renderedCancelledBeforeEncode( baseName, framesToExport, QString() );
    }
    const QString partialPath = BatchRunner::renderedPartialPathFor( finalPath );
    const bool ownFile = true; /* the reserved partial is this run's file: the exits after here remove it */
    const QString arguments = partialPath.isEmpty() ? QString()
        : batchRenderedVideoFfmpegArgumentsWithOutputPath( plan.ffmpegCommandPlan, partialPath );
    if( partialPath.isEmpty() || arguments.isEmpty() )
    {
        freeMlvObject( mlvObject );
        freeProcessingObject( processingObject );
        /* adversary 86382f40 A2: a partial that cannot be created (a read-only or missing folder, a full disk) is a
         * runtime export failure, exit 4, the class the base's ffmpeg creation failure had; only an invocation that
         * cannot be built is the usage class 2. The reserved file, when there is one, is removed after the line. */
        QString failureLine;
        failedExitStep( [&]() {
            failureLine = QStringLiteral("[BATCH] ERROR: BatchRunner could not reserve a partial file or build the rendered-video ffmpeg invocation. clip=%1 output=%2.\n")
                .arg(baseName, finalPath);
        } );
        return renderedPreEncodeExit( partialPath.isEmpty() ? 4 : 2, failureLine,
            baseName, framesToExport, partialPath, false, ownFile );
    }

    const int srcWidth  = static_cast<int>(getMlvWidth( mlvObject ));
    const int srcHeight = static_cast<int>(getMlvHeight( mlvObject ));
    const int outWidth  = plan.ffmpegFramePlan.outputWidth;
    const int outHeight = plan.ffmpegFramePlan.outputHeight;
    const bool scaled   = plan.ffmpegFramePlan.scaled;

    knowProgressStrings( QStringList() << finalPath << partialPath ); /* F5 */
    const QString startRecord = QStringLiteral("[BATCH] RENDER_START %1 codec=%2 container=%3 source=%4x%5 output=%6x%7 scaled=%8 fps=%9 frames=%10 cutIn=%11 cutOut=%12 out=%13\n")
        .arg(baseName,
             plan.outputVerificationPlan.expectedCodec,
             plan.outputVerificationPlan.expectedContainer,
             QString::number(srcWidth), QString::number(srcHeight),
             QString::number(outWidth), QString::number(outHeight),
             scaled ? QStringLiteral("true") : QStringLiteral("false"),
             plan.ffmpegFramePlan.frameRateArgument,
             QString::number(framesToExport), QString::number(cutIn), QString::number(cutOut),
             evidenceMode ? QFileInfo( finalPath ).absoluteFilePath() : finalPath);
    BatchLogger::out( startRecord );
    if( BatchContext::isVerbose() )
    {
        BatchLogger::out(QStringLiteral("[BATCH] RENDER_COMMAND %1 %2\n")
            .arg(batchRenderedVideoCommandExecutableForDisplay(
                     plan.ffmpegCommandPlan.executable),
                 arguments));
    }

    /* ---- Encode ---------------------------------------------------------- */
    if( BatchRenderCancelScope::cancelled() )
    {
        freeMlvObject( mlvObject );
        freeProcessingObject( processingObject );
        /* The exit removes this run's reserved partial as its line is written and names it only when that removal
         * answered (r15, adversary A1 on fed5367a). */
        return renderedCancelledBeforeEncode( baseName, framesToExport, partialPath, false, ownFile );
    }

    export_process::StreamingPipeline pipeline;
    const export_process::Invocation invocation =
        export_process::invocationFromTemplate( plan.ffmpegCommandPlan.executable,
                                                arguments );

    if( !pipeline.start( QVector<export_process::Invocation>{ invocation } ) )
    {
        freeMlvObject( mlvObject );
        freeProcessingObject( processingObject );
        /* adversary b8c1326a A4: the encoder never started, but the file at partialPath is this writer's own reserved
         * (empty) partial, so the exit removes it after its line (or as its cancelled line is written). */
        QString failureLine;
        failedExitStep( [&]() {
            failureLine = QStringLiteral("[BATCH] ERROR: BatchRunner could not start ffmpeg. clip=%1 executable=%2. %3\n")
                .arg(baseName, plan.ffmpegCommandPlan.executable,
                     pipeline.diagnostics().trimmed());
        } );
        return renderedPreEncodeExit( 4, failureLine,
            baseName, framesToExport, partialPath, false, ownFile );
    }

    const size_t sourcePixels = static_cast<size_t>(srcWidth)
                              * static_cast<size_t>(srcHeight) * 3u;
    const size_t scaledPixels = static_cast<size_t>(outWidth)
                              * static_cast<size_t>(outHeight) * 3u;

    uint16_t *frameBuffer =
        static_cast<uint16_t *>( malloc( sourcePixels * sizeof(uint16_t) ) );
    uint16_t *scaledBuffer = scaled
        ? static_cast<uint16_t *>( malloc( scaledPixels * sizeof(uint16_t) ) )
        : nullptr;

    if( frameBuffer == nullptr || ( scaled && scaledBuffer == nullptr ) )
    {
        pipeline.cancel();
        free( frameBuffer );
        free( scaledBuffer );
        freeMlvObject( mlvObject );
        freeProcessingObject( processingObject );
        /* The encoder ran and is stopped; the exit removes its partial after the failure line, or as the cancelled line
         * is written, never from a removal answered before a line that can block (r15, adversary A1 on 8ce2e6ee). */
        QString failureLine;
        failedExitStep( [&]() {
            failureLine = QStringLiteral("[BATCH] ERROR: BatchRunner could not allocate rendered-video frame buffers. clip=%1 source=%2x%3 output=%4x%5.\n")
                .arg(baseName, QString::number(srcWidth), QString::number(srcHeight),
                     QString::number(outWidth), QString::number(outHeight));
        } );
        return renderedPreEncodeExit( 4, failureLine,
            baseName, framesToExport, partialPath, false, ownFile );
    }

    const int workerThreads = mlvappEffectiveWorkerThreadCount();
    bool writeFailed = false;
    bool scalePoolFailed = false;
    bool reconstructionFailed = false;
    uint32_t framesWritten = 0;
    /* EXPORT-RENDER-PIPE-TIMING-1: under MLVAPP_STAGE_TIMING only (the flag read once, here), export_scale and
     * export_pipe_write per frame on the index processed16_total is noted with, export_pipe_drain and export_verify
     * once on the clip's last frame. Off: no clock read and no note. */
    const BatchRenderStageTiming stageTiming;

    /* Same iteration the GUI runs (MainWindow::startExportPipe): 0-based frame indices
     * over the 1-based receipt cut range. */
    lookassist::LookAssistKeyframeCurve renderedDynamicCurve;
    const bool renderedDynamicActive =
        ReceiptApplier::resolveBatchDynamicLookAssistCurve(
            lookAssistApplied, receipt, &renderedDynamicCurve );
    ReceiptApplier::DynamicLookAssistFrameState renderedDynamicState;

    /* BATCH-SCALE-POOL-HOIST-1: one AVIR worker pool, vars object and resizer serve every scaled frame of the clip. The
     * holders live here, so the pool's threads join once, when this function returns; the first frame that is really
     * scaled fills them (r5), so every exit a frame takes before its scale step is taken with no pool made. */
    std::unique_ptr<avir_scale_thread_pool> scalingPool;
    std::unique_ptr<avir::CImageResizerVars> scalingVars;
    std::unique_ptr<avir::CImageResizer<>> scalingResizer;
    if( s_exportLoopMlvMutatorForTests ) s_exportLoopMlvMutatorForTests( mlvObject, -1 );

    for( uint32_t frameIndex = cutIn - 1; frameIndex < cutOut; frameIndex++ )
    {
        if( BatchRenderCancelScope::cancelled() ) break;

        if( renderedDynamicActive )
        {
            ReceiptApplier::applyDynamicLookAssistForFrame(
                renderedDynamicCurve, processingObject, static_cast<int>( frameIndex ), &renderedDynamicState );
        }

        bool warnUnreadableFrame = false;
        {
            ReceiptApplier::ScopedDynamicExportOverride dynamicExportOverride(
                renderedDynamicActive, processingObject );
            /* A prior Look Assist sample or cached result cannot attest to this frame. */
            if( requireForcedHq ) llrpResetLastRunTimingForCurrentThread();
            getMlvProcessedFrame16( mlvObject, frameIndex, frameBuffer, workerThreads );
            /* Read once and before mlvFrameIsKnownBad (adversary 17af709f A2): a decoder thread may still mark the frame
             * unreadable, and a second read could then contradict the first. */
            const bool renderFailed = mlvLastFrameRenderFailed() != 0;
            if( requireForcedHq )
            {
                const int dualIsoOutcome = llrpGetLastDualIsoOutcome();
                const int frameBad = mlvFrameIsKnownBad( mlvObject, frameIndex );
                const ForcedHqFrameAction action =
                    receiptClassifyForcedHqFrameOutcome( dualIsoOutcome, frameBad );
                if( action == FORCED_HQ_FRAME_WARN_UNREADABLE )
                {
                    warnUnreadableFrame = true;
                }
                else if( action == FORCED_HQ_FRAME_STOP )
                {
                    if( !renderFailed ) /* a failed raw read never got to the merge: named just below */
                    {
                        BatchLogger::err(QStringLiteral("[BATCH] ERROR: RENDER_DUAL_ISO_NOT_APPLIED clip=%1 frame=%2\n")
                            .arg(baseName, QString::number(frameIndex)));
                        reconstructionFailed = true;
                        break;
                    }
                }
            }
            /* RENDER-DEBAYER-FAILURE-BLACK-FRAME-1: a frame whose render failed (no memory for the debayer or a buffer)
             * is black, not a picture: it refuses the clip the way a missing reconstruction does. Asked before the evidence
             * check below, which such a frame fails too: one failure gives one report. */
            if( renderFailed )
            {
                BatchLogger::err(QStringLiteral("[BATCH] ERROR: RENDER_FRAME_FAILED clip=%1 frame=%2\n")
                    .arg(baseName, QString::number(frameIndex)));
                reconstructionFailed = true;
                break;
            }
            if( receiptRejectDecodeEvidence( evidenceMode, mlvLastRenderDecodeFailed(), warnUnreadableFrame ) )
            {
                BatchLogger::err( QStringLiteral("[BATCH] ERROR: Frame decode failed at %1\n").arg( frameIndex ) );
                writeFailed = true;
                break;
            }
        }

        // Recon publishes Dual ISO calibration during the decode. Look Assist may
        // already have warmed the batch pipeline, unlike a fresh GUI receipt.
        if( evidenceMode )
        {
            const QString rawHash = ReceiptApplier::rawFingerprint( mlvObject );
            const QString frameHash = ReceiptApplier::frameDigest( frameBuffer, sourcePixels );
            if( frameHash.size() != 64 || rawHash.isEmpty() )
            {
                BatchLogger::err( QStringLiteral("[BATCH] Missing frame evidence at %1\n").arg( frameIndex ) );
                writeFailed = true;
                break;
            }
            decodedRaw.append( rawHash );
            decodedRgb.append( frameHash );
        }

        if( scaled )
        {
            if( !scalingResizer )
            {
                /* A thread that cannot start or a failed allocation is a failed frame of this clip: the failure state first,
                 * then the typed line if it can be made (r11), then the loop's failure exit (encoder ended, the bounded removal
                 * of the partial, exit 4). */
                try
                {
                    if( s_exportLoopMlvMutatorForTests ) s_exportLoopMlvMutatorForTests( mlvObject, static_cast<int>( framesWritten ) );
                    scalingPool = std::make_unique<avir_scale_thread_pool>();
                    scalingVars = std::make_unique<avir::CImageResizerVars>();
                    scalingVars->ThreadPool = scalingPool.get();
                    avir::CImageResizerParamsUltra roptions;
                    scalingResizer = std::make_unique<avir::CImageResizer<>>( 16, 0, roptions );
                }
                catch( ... )
                {
                    scalePoolFailed = true;
                    writeFailed = true;
                    failedExitStep( [&]() {
                        BatchLogger::err(QStringLiteral("[BATCH] ERROR: BatchRunner could not start the rendered-video scale pool. clip=%1 source=%2x%3 output=%4x%5.\n")
                            .arg(baseName, QString::number(srcWidth), QString::number(srcHeight),
                                 QString::number(outWidth), QString::number(outHeight)));
                    } );
                    break;
                }
            }
            const double scaleStart = stageTiming.start();
            scalingResizer->resizeImage( frameBuffer,
                                         srcWidth, srcHeight, 0,
                                         scaledBuffer,
                                         outWidth, outHeight,
                                         3, 0, scalingVars.get() );
            /* export_scale holds the resize call only. The pool's threads start before the first frame's clock and join when
             * this function returns, so its figures cannot be compared with a build that made a pool per frame. */
            stageTiming.note( MLV_STAGE_EXPORT_SCALE, frameIndex, scaleStart );
        }

        const uint16_t *pixels = scaled ? scaledBuffer : frameBuffer;
        const size_t pixelCount = scaled ? scaledPixels : sourcePixels;
        const double pipeWriteStart = stageTiming.start();
        const bool written = pipeline.writeAll( reinterpret_cast<const char *>( pixels ),
                                                static_cast<qint64>( pixelCount * sizeof(uint16_t) ) );
        stageTiming.note( MLV_STAGE_EXPORT_PIPE_WRITE, frameIndex, pipeWriteStart );
        if( !written )
        {
            writeFailed = true;
            break;
        }
        if( warnUnreadableFrame )
        {
            BatchLogger::err(QStringLiteral("[BATCH] WARNING: RENDER_DUAL_ISO_UNREADABLE_FRAME clip=%1 frame=%2 outcome=UNKNOWN submitted=as-master\n")
                .arg(baseName, QString::number(frameIndex)));
        }

        framesWritten++;
        if( framesWritten == 1 && adviceOut ) *adviceOut = verdict; /* r13 B1: the pick has now rendered a frame */

        /* Progress on a bounded cadence so a long clip stays legible in a log file
         * without emitting one line per frame. */
        if( BatchContext::isVerbose()
         || BatchProgressJson::enabled()
         || framesWritten == 1
         || framesWritten == framesToExport
         || ( framesWritten % 25 ) == 0 )
        {
            BatchLogger::out(QStringLiteral("[BATCH] RENDER_PROGRESS %1 frames=%2/%3 elapsed=%4\n")
                .arg(baseName, QString::number(framesWritten), QString::number(framesToExport),
                     QString::number(clipTimer.elapsed() / 1000.0, 'f', 1)));
        }
    }

    const bool cancelled = BatchRenderCancelScope::cancelled();
    bool encoded = false;
    if( cancelled || writeFailed || reconstructionFailed )
        failedExitStep( [&]() { pipeline.cancel(); } );
    else
    {
        const double drainStart = stageTiming.start();
        encoded = pipeline.finish();
        stageTiming.note( MLV_STAGE_EXPORT_PIPE_DRAIN, cutOut - 1, drainStart );
    }

    QString diagnostics;
    failedExitStep( [&]() { diagnostics = pipeline.diagnostics().trimmed(); } );
    const QString sourceDigest = evidenceMode && !cancelled && !scalePoolFailed ? ReceiptApplier::sourceDigest( mlvObject ) : QString();

    free( frameBuffer );
    free( scaledBuffer );
    freeMlvObject( mlvObject );
    freeProcessingObject( processingObject );

    auto cancelAfterEncode = [&]() {
        bool kept = false;
        const QString partialRemoved = removeRenderedPartial( partialPath, false, &kept );
        failedExitStep( [&]() {
            BatchLogger::err(QStringLiteral("[BATCH] RENDER_CANCELLED %1 frames=%2/%3 partial_removed=%4\n")
                .arg(baseName, QString::number(framesWritten), QString::number(framesToExport),
                     partialRemoved.isEmpty() ? QStringLiteral("none") : partialRemoved));
        } );
        if( kept ) warnPartialKept( partialPath );
        return 4;
    };
    if( cancelled || BatchRenderCancelScope::cancelled() ) return cancelAfterEncode();

    if( reconstructionFailed )
    {
        bool kept = false;
        const QString removed = removeRenderedPartial( partialPath, false, &kept );
        failedExitStep( [&]() {
            BatchLogger::err(QStringLiteral("[BATCH] RENDER_DUAL_ISO_ABORTED clip=%1 frames=%2/%3 partial_removed=%4\n")
                .arg(baseName, QString::number(framesWritten), QString::number(framesToExport),
                     removed.isEmpty() ? QStringLiteral("none") : removed));
        } );
        if( kept ) warnPartialKept( partialPath );
        return 4;
    }

    if( writeFailed || !encoded )
    {
        /* Every failed encode, a pool that could not start too, removes the partial as the cancel and the reconstruction exit do. This
         * exit and the three below write their own error as the first line, as before, and name a partial that stays after it. */
        bool kept = false;
        failedExitStep( [&]() { removeRenderedPartial( partialPath, false, &kept ); } );
        failedExitStep( [&]() {
            BatchLogger::err(QStringLiteral("[BATCH] ERROR: BatchRunner rendered-video encode failed. clip=%1 frames=%2/%3 write_failed=%4 ffmpeg=%5\n")
                .arg(baseName, QString::number(framesWritten), QString::number(framesToExport),
                     writeFailed ? QStringLiteral("true") : QStringLiteral("false"),
                     diagnostics.isEmpty() ? QStringLiteral("(no diagnostics)") : diagnostics));
        } );
        if( kept ) failedExitStep( [&]() { warnPartialKept( partialPath ); } );
        return 4;
    }

    if( framesWritten != framesToExport )
    {
        bool kept = false;
        failedExitStep( [&]() { removeRenderedPartial( partialPath, false, &kept ); } );
        failedExitStep( [&]() {
            BatchLogger::err(QStringLiteral("[BATCH] ERROR: BatchRunner rendered-video wrote %1 of %2 frames. clip=%3\n")
                .arg(QString::number(framesWritten), QString::number(framesToExport), baseName));
        } );
        if( kept ) failedExitStep( [&]() { warnPartialKept( partialPath ); } );
        return 4;
    }

    /* ---- Verify, BEFORE publishing --------------------------------------- */
    /* [B1], LANE-4 review of e9226e1c..51f28e8e: verification used to run AFTER the
     * rename, so a file that FAILED its own checks was left sitting at the path the
     * caller was told to expect -- and because publishing removes any pre-existing
     * output first, a failed RE-RUN destroyed a good file and left the bad one in its
     * place. Five of the six failure paths in this function already removed their
     * artefact; the verification path was the one that did not.
     *
     * Verifying the partial file costs nothing: decodeProbe, decodedFrameDimensionsMatch,
     * the `ffmpeg -i` dump and QFileInfo::size() all take a path, and the partial marker
     * sits BEFORE the extension (`clip.mlvapp-partial.mp4`), so ffmpeg selects the same
     * demuxer it would for the final name. The publish below is then reached only by an
     * output that has passed every check. */
    const QString ffmpegExecutable = plan.ffmpegCommandPlan.executable;
    QStringList failures;

    /* EXPORT-RENDER-PIPE-TIMING-1: export_verify spans checks (a)-(c) below, noted whether or not they failed. */
    const double verifyStart = stageTiming.start();
    const qint64 outputBytes = QFileInfo( partialPath ).size();
    if( outputBytes < static_cast<qint64>( plan.outputVerificationPlan.nonEmptyMinimumBytes ) )
        failures << QStringLiteral("output-bytes=%1").arg(outputBytes);

    bool sizeChanged = false;
    auto verifiedDigest = [&]( const QString &path ) -> QString {
        sizeChanged = false;
        QFile file( path );
        QCryptographicHash digest( QCryptographicHash::Sha256 );
        if( !file.open( QIODevice::ReadOnly ) ) return {};
        const auto differentSize = [&]() {
            const qint64 size = file.size();
            sizeChanged = size >= 0 && size != outputBytes;
            return size != outputBytes;
        };
        if( differentSize() || !digest.addData( &file ) || file.error() != QFileDevice::NoError
            || differentSize() || file.pos() != outputBytes ) return {};
        return QString::fromLatin1( digest.result().toHex() );
    };
    const QString beforeDecodeDigest = evidenceMode && failures.isEmpty() ? verifiedDigest( partialPath ) : QString();

    /* (a) Playability, frame count and duration, read back by decoding the file. */
    const DecodeProbeFacts decoded = decodeProbe( ffmpegExecutable, partialPath );
    if( !decoded.ran )
    {
        failures << QStringLiteral("decode-probe did-not-run (%1)").arg(decoded.diagnostics);
    }
    else
    {
        if( !decoded.decoded )
        {
            failures << QStringLiteral("decode-probe failed: %1")
                .arg(decoded.diagnostics.isEmpty()
                        ? QStringLiteral("(no diagnostics)") : decoded.diagnostics);
        }
        if( decoded.frameCount != static_cast<int>(framesToExport) )
        {
            failures << QStringLiteral("frame-count expected=%1 decoded=%2")
                .arg(QString::number(framesToExport), QString::number(decoded.frameCount));
        }

        const double expectedDuration =
            metadata.frameRate > 0.0
                ? static_cast<double>(framesToExport) / metadata.frameRate
                : 0.0;
        /* One frame of tolerance: container timebases round, and a single-frame
         * difference is a representation artefact, not a lost or duplicated picture --
         * the frame-count check above is what actually guards content. */
        const double durationTolerance =
            metadata.frameRate > 0.0 ? ( 1.0 / metadata.frameRate ) : 0.5;
        if( expectedDuration > 0.0
         && qAbs( decoded.durationSeconds - expectedDuration ) > durationTolerance )
        {
            failures << QStringLiteral("duration expected=%1s decoded=%2s tolerance=%3s")
                .arg(QString::number(expectedDuration, 'f', 3),
                     QString::number(decoded.durationSeconds, 'f', 3),
                     QString::number(durationTolerance, 'f', 3));
        }
    }

    /* (b) Geometry, read back from a decoded frame rather than from a header field.
     * The frame plan bakes the receipt's stretch into the pixel dimensions and emits
     * square pixels, so a correct decoded frame size IS the aspect check. */
    qint64 decodedFrameBytes = 0;
    if( !decodedFrameDimensionsMatch( ffmpegExecutable, partialPath,
                                      outWidth, outHeight, &decodedFrameBytes ) )
    {
        failures << QStringLiteral("decoded-frame-bytes expected=%1 (%2x%3 rgb24) actual=%4")
            .arg(QString::number(static_cast<qint64>(outWidth) * outHeight * 3),
                 QString::number(outWidth), QString::number(outHeight), QString::number(decodedFrameBytes));
    }

    /* (c) Codec / container / aspect. ffprobe is preferred when it is resolvable because
     * its JSON is unambiguous, but it is NOT shipped with MLVApp, so the ffmpeg stream
     * dump is the fallback that makes this check actually run on a stock install rather
     * than degrade to `unchecked`. Either way the facts are advisory about WHICH probe
     * spoke and binding about what it said. */
    QString probeExecutable =
        resolveOptionalMediaProbe( plan.mediaProbeBinaryPlan, plan.ffmpegBinaryPlan );
    MediaProbeFacts facts;
    /* [B2]: the plan bakes the FINAL path into mediaProbeCommandPlan.arguments, so running
     * that string verbatim would probe the previous export on any re-run. Re-aim it at the
     * file actually under verification. An empty result means the probe plan is not ready,
     * in which case this branch is skipped entirely and the ffmpeg-dump fallback below
     * still checks the right file. */
    const QString probeArguments =
        batchRenderedVideoMediaProbeArgumentsWithPath( plan.mediaProbeCommandPlan,
                                                       partialPath );
    if( !probeExecutable.isEmpty() && !probeArguments.isEmpty() )
    {
        QProcess probe;
        probe.start( probeExecutable, QProcess::splitCommand( probeArguments ) );
        if( probe.waitForStarted( 10000 ) && probe.waitForFinished( 60000 )
         && probe.exitCode() == 0 )
        {
            facts = mediaProbeFactsFromJson( probe.readAllStandardOutput() );
        }
    }
    if( !facts.parsed && !ffmpegExecutable.isEmpty() )
    {
        QProcess dump;
        dump.start( ffmpegExecutable,
                    QStringList{ QStringLiteral("-hide_banner"),
                                 QStringLiteral("-i"), partialPath } );
        /* Deliberately NOT gated on exit status: `ffmpeg -i` with no output file always
         * exits non-zero after printing the dump this parses. */
        if( dump.waitForStarted( 10000 ) && dump.waitForFinished( 60000 ) )
        {
            facts = mediaProbeFactsFromFfmpegDump( dump.readAllStandardError() );
            if( facts.parsed )
                probeExecutable = ffmpegExecutable;
        }
    }
    if( facts.parsed )
    {
        if( facts.codecName != plan.outputVerificationPlan.expectedCodec )
        {
            failures << QStringLiteral("codec expected=%1 actual=%2")
                .arg(plan.outputVerificationPlan.expectedCodec, facts.codecName);
        }
        if( !facts.formatNames.split( QLatin1Char(',') )
                 .contains( plan.outputVerificationPlan.expectedContainer ) )
        {
            failures << QStringLiteral("container expected=%1 actual=%2")
                .arg(plan.outputVerificationPlan.expectedContainer, facts.formatNames);
        }
        if( facts.width != outWidth || facts.height != outHeight )
        {
            failures << QStringLiteral("coded-dimensions expected=%1x%2 actual=%3x%4")
                .arg(QString::number(outWidth), QString::number(outHeight),
                     QString::number(facts.width), QString::number(facts.height));
        }
        /* A non-1:1 SAR would silently re-stretch the image on playback, undoing the
         * receipt's stretch. This is exactly the aspect defect the check exists for.
         * The square-pixel spellings live in BatchRenderedVideoPlan.cpp so the product check and the
         * console test share ONE definition and cannot drift apart. */
        if( !batchRenderedVideoSampleAspectIsSquare( facts.sampleAspectRatio ) )
        {
            failures << QStringLiteral("sample-aspect-ratio expected=1:1 actual=%1")
                .arg(facts.sampleAspectRatio);
        }
    }
    // A replacement of the same length after the last probe is still a
    // different output. Match the digest from before decoding as well.
    const QString exportDigest = evidenceMode && failures.isEmpty() ? verifiedDigest( partialPath ) : QString();
    if( evidenceMode && failures.isEmpty() )
    {
        if( exportDigest.isEmpty() || exportDigest != beforeDecodeDigest
            || sourceDigest.isEmpty() || gradationDigest.isEmpty()
            || decodedRgb.size() != framesToExport || decodedRaw.size() != framesToExport )
            failures << QStringLiteral("verification evidence missing or output changed during decode");
    }

    stageTiming.note( MLV_STAGE_EXPORT_VERIFY, cutOut - 1, verifyStart );

    if( !failures.isEmpty() )
    {
        /* [B1]: discard the artefact instead of publishing it. Nothing is written to
         * finalPath on this path, so a pre-existing good output at that path also
         * SURVIVES a failed re-run -- which the previous publish-then-verify order
         * destroyed before it knew whether the replacement was sound. */
        bool kept = false;
        failedExitStep( [&]() { removeRenderedPartial( partialPath, false, &kept ); } );
        failedExitStep( [&]() {
            BatchLogger::err(QStringLiteral("[BATCH] ERROR: BatchRunner rendered-video output verification failed. clip=%1 out=%2 failures=[%3]\n")
                .arg(baseName, finalPath, failures.join( QStringLiteral("; ") )));
        } );
        if( kept ) failedExitStep( [&]() { warnPartialKept( partialPath ); } );
        return 4;
    }

    /* A cancel can arrive during the source digest, decode or container probe. */
    if( BatchRenderCancelScope::cancelled() ) return cancelAfterEncode();
    /* ---- Publish atomically, now that the output has passed every check ---- */
    if( !BatchRunner::publishRenderedOutput( partialPath, finalPath ) )
    {
        bool kept = false;
        failedExitStep( [&]() { removeRenderedPartial( partialPath, false, &kept ); } );
        failedExitStep( [&]() {
            BatchLogger::err(QStringLiteral("[BATCH] ERROR: BatchRunner could not publish the rendered-video output. clip=%1 from=%2 to=%3\n")
                .arg(baseName, partialPath, finalPath));
        } );
        if( kept ) failedExitStep( [&]() { warnPartialKept( partialPath ); } );
        return 4;
    }

    // Only report verified bytes under the published name. If another
    // writer intervened, do not retry publication or remove their file.
    if( evidenceMode )
    {
        const QString publishedDigest = verifiedDigest( finalPath );
        if( publishedDigest.isEmpty() && !sizeChanged )
        {
            BatchLogger::err( QStringLiteral("[BATCH] ERROR: published=true verification=inconclusive. Could not read back the expected output. clip=%1 path=%2\n")
                .arg( baseName, finalPath ) );
            return 4;
        }
        if( publishedDigest != exportDigest )
        {
            BatchLogger::err( QStringLiteral("[BATCH] ERROR: published=true verification=mismatch. Published output differs from verified bytes. clip=%1 path=%2\n")
                .arg( baseName, finalPath ) );
            return 4;
        }
    }

    knowProgressStrings( QStringList() << probeExecutable << finalPath ); /* F5: container_probe */
    const QString verifiedRecord = QStringLiteral("[BATCH] RENDER_VERIFIED %1 decoded_frames=%2 decoded_duration=%3 decoded_frame_bytes=%4 dimensions=%5x%6 bytes=%7 container_probe=%8 probe_source=%13 codec=%9 container=%10 sar=%11 dar=%12\n")
        .arg(baseName,
             QString::number(decoded.frameCount),
             QString::number(decoded.durationSeconds, 'f', 3),
             QString::number(decodedFrameBytes),
             QString::number(outWidth), QString::number(outHeight),
             QString::number(outputBytes),
             facts.parsed ? probeExecutable : QStringLiteral("unavailable"),
             facts.parsed ? facts.codecName : QStringLiteral("unchecked"),
             facts.parsed ? facts.formatNames : QStringLiteral("unchecked"),
             facts.parsed
                ? ( facts.sampleAspectRatio.isEmpty() ? QStringLiteral("unset") : facts.sampleAspectRatio )
                : QStringLiteral("unchecked"),
             facts.parsed
                ? ( facts.displayAspectRatio.isEmpty() ? QStringLiteral("unset") : facts.displayAspectRatio )
                : QStringLiteral("unchecked"),
             facts.parsed ? facts.source : QStringLiteral("none"));
    BatchLogger::out( verifiedRecord );

    if( evidenceMode )
    {
        // Bind the original log lines to this run without changing the
        // grammar consumed by venue scripts and JSON progress readers.
        const QJsonObject evidence{
            { "ffmpeg_executable", preflightPlan.ffmpegBinaryPlan.resolvedExecutable },
            { "stretch_x", metadata.stretchFactorX }, { "stretch_y", metadata.stretchFactorY },
            { "resize_width", renderSettings.resizeEnabled ? renderSettings.resizeWidth : 0 },
            { "resize_height", renderSettings.resizeEnabled && !renderSettings.resizeHeightLocked
                               ? renderSettings.resizeHeight : 0 },
            { "start_record", startRecord.chopped( 1 ) },
            { "verified_record", verifiedRecord.chopped( 1 ) },
            { "source_sha256", sourceDigest },
            { "gradation_sha256", gradationDigest },
            { "grade", evidenceGrade }, { "raw_frames", decodedRaw },
            { "rgb_sha256", decodedRgb },
            { "dynamic_active", renderedDynamicActive },
            { "run_id", evidenceId },
            { "open_path", mlvPath },
            { "working_directory", QDir::currentPath() },
            { "input_clip", QFileInfo( mlvPath ).absoluteFilePath() },
            { "output", QFileInfo( finalPath ).absoluteFilePath() },
            { "sha256", exportDigest },
            { "first_frame", static_cast<qint64>( cutIn - 1 ) },
            { "last_frame", static_cast<qint64>( cutOut - 1 ) },
            { "decoded_frames", static_cast<qint64>( decoded.frameCount ) }
        };
        BatchLogger::out( QStringLiteral("[BATCH] LOOK_ASSIST render ")
            + QString::fromUtf8( QJsonDocument( evidence ).toJson( QJsonDocument::Compact ) ) + QLatin1Char('\n') );
    }

    BatchLogger::out(QStringLiteral("[BATCH] DONE %1 exported=%2 skipped=0 elapsed=%3\n")
        .arg(baseName, QString::number(framesWritten),
             QString::number(clipTimer.elapsed() / 1000.0, 'f', 1)));

    return 0;
}

/* --job: the receipt, cut range and output name clip `index` exports with. The clip's own receipt wins over
 * the job receipt; a job cut range wins over the receipt's. Returns 0, or the exit code to fail the clip with
 * (5 an unreadable clip receipt, 2 an unusable output name).
 * r8 (adversary dea6e562 A4): `jobReceiptError` is why the run's receipt (the job's, as --receipt or --default-receipt)
 * could not be loaded, empty when it was. It fails only a clip without a receipt of its own, with the receipt class 5
 * and the same error line the run printed before r8; a clip with its own receipt never reads the run's. */
static int prepareJobClip( const BatchJob &job,
                           int index,
                           const ReceiptSettings &jobReceipt,
                           const QString &jobReceiptError,
                           ReceiptSettings *clipReceipt,
                           QString *outputName )
{
    *clipReceipt = jobReceipt;
    const BatchJobClip &clip = job.clips.at( index );
    if( clip.receiptPath.isEmpty() && !jobReceiptError.isEmpty() )
    {
        knowProgressStrings( QStringList() << jobReceiptError ); /* F5: the text names the receipt path */
        BatchLogger::err(QStringLiteral("[BATCH] ERROR: %1\n").arg( jobReceiptError ));
        return 5;
    }
    if( !clip.receiptPath.isEmpty() )
    {
        ReceiptSettings own;
        QString errMsg;
        if( !ReceiptLoader::loadFromFile( clip.receiptPath, &own, &errMsg ) )
        {
            BatchLogger::err(QStringLiteral("[BATCH] ERROR: clip %1 receipt: %2\n").arg( QString::number( index + 1 ), errMsg ));
            return 5;
        }
        knowReceiptStrings( &own, clip.receiptPath ); /* F5 */
        BatchLogger::out(QStringLiteral("[BATCH] RECEIPT source=clip path=%1\n").arg( clip.receiptPath ));
        *clipReceipt = own;
    }
    if( job.cutIn > 0 ) clipReceipt->setCutIn( job.cutIn );
    if( job.cutOut > 0 ) clipReceipt->setCutOut( job.cutOut );
    QString nameError;
    *outputName = batch_job::outputNameFor( job, index, &nameError );
    if( outputName->isEmpty() )
    {
        BatchLogger::err(QStringLiteral("[BATCH] ERROR: %1\n").arg( nameError ));
        return 2;
    }
    return 0;
}

QString BatchRunner::renderedPlanningOutput(const QString &outputPath, bool jobMode)
{
    const QString trimmed = outputPath.trimmed();
    if( trimmed.isEmpty() || trimmed.endsWith( QLatin1Char('/') ) || trimmed.endsWith( QLatin1Char('\\') ) )
        return outputPath;
    if( jobMode || QFileInfo( trimmed ).isDir() ) return trimmed + QLatin1Char('/');
    return outputPath;
}

/* r4 B1: the raw-string spelling guard (adversary e542ecc0 A4's isShortInputOrOutputSpelling) is retired: the gate asks
 * the parser whether --input / --output is set, which covers "-o=<path>", "-o<path>", "-hi" and every other spelling. */
void BatchRunner::addBatchOptionShapes(QCommandLineParser *parser)
{
    const QString v = QStringLiteral("value");
    const QString none;
    parser->addOption(QCommandLineOption(QStringList() << QStringLiteral("h") << QStringLiteral("help"), none));
    parser->addOption(QCommandLineOption(QStringLiteral("batch"), none));
    parser->addOption(QCommandLineOption(QStringList() << QStringLiteral("i") << QStringLiteral("input"), none, v));
    parser->addOption(QCommandLineOption(QStringList() << QStringLiteral("o") << QStringLiteral("output"), none, v));
    parser->addOption(QCommandLineOption(QStringLiteral("skip-errors"), none));
    parser->addOption(QCommandLineOption(QStringLiteral("log"), none, v));
    parser->addOption(QCommandLineOption(QStringLiteral("verbose"), none));
    parser->addOption(QCommandLineOption(QStringList() << QStringLiteral("r") << QStringLiteral("receipt"), none, v));
    parser->addOption(QCommandLineOption(QStringLiteral("default-receipt"), none));
    parser->addOption(QCommandLineOption(QStringLiteral("resume"), none));
    parser->addOption(QCommandLineOption(QStringLiteral("max-frames"), none, v));
    parser->addOption(QCommandLineOption(QStringLiteral("export-format"), none, v, QStringLiteral("cdng")));
    parser->addOption(QCommandLineOption(QStringLiteral("rendered-codec"), none, v));
    parser->addOption(QCommandLineOption(QStringLiteral("rendered-container"), none, v));
    parser->addOption(QCommandLineOption(QStringLiteral("rendered-resize-width"), none, v));
    parser->addOption(QCommandLineOption(QStringLiteral("rendered-resize-height"), none, v));
    parser->addOption(QCommandLineOption(QStringLiteral("rendered-resize-height-locked"), none));
    parser->addOption(QCommandLineOption(QStringLiteral("rendered-ffmpeg"), none, v));
    parser->addOption(QCommandLineOption(QStringLiteral("cdng-codec"), none, v));
    parser->addOption(QCommandLineOption(QStringLiteral("job"), none, v));
    parser->addOption(QCommandLineOption(QStringLiteral("progress-json"), none));
    parser->addOption(QCommandLineOption(QStringLiteral("debayer-advisor-apply"), none));
}

bool BatchRunner::progressJsonRequested(const QStringList &args)
{
    QCommandLineParser parser;
    addBatchOptionShapes( &parser );
    return progressJsonRequested( args, &parser );
}

bool BatchRunner::progressJsonRequested(const QStringList &args, QCommandLineParser *parser)
{
    /* r4 B1: the parser's reading, never a raw scan: "--log --progress-json" names a log file. A parse error (an
     * unknown option, a missing value) still records every option it found, and parser.process() then refuses the
     * whole command line, so the reading is the same as the run's. */
    parser->parse( args );
    return parser->isSet( QStringLiteral("progress-json") );
}

namespace {
/* r4 B1: what a parse read, in order: every option as typed with its values, then the positional arguments. Two
 * argument lists are the same command line to the parser iff their readings are equal. */
QStringList batchParseReading(QCommandLineParser *parser, const QStringList &args, const QString &dropOneName)
{
    QStringList reading;
    if( !parser->parse( args ) ) reading << QStringLiteral("\x01error");
    QStringList names = parser->optionNames();
    if( !dropOneName.isEmpty() ) names.removeOne( dropOneName );
    for( const QString &name : names )
    {
        reading << QStringLiteral("\x01option") << name;
        reading << parser->values( name );
    }
    reading << QStringLiteral("\x01positional") << parser->positionalArguments();
    return reading;
}
}

int BatchRunner::expandJobArguments(QStringList *args)
{
    QCommandLineParser parser;
    addBatchOptionShapes( &parser );
    return expandJobArguments( args, &parser );
}

int BatchRunner::expandJobArguments(QStringList *args, QCommandLineParser *parser)
{
    /* r4 B1 (fable B1, opus B1, sol B3, adversary 60271cc7 A1): the gate reads the parse the run's own parser makes,
     * so an option's VALUE shaped like a flag ("--log -out.log", "--log --job=x.json", "--log --") is never read as a
     * flag. A parse error still records the options it found; parser.process() refuses the line afterwards. */
    const bool parsed = parser->parse( *args );
    const QString jobName = QStringLiteral("job");
    if( !parser->isSet( jobName ) ) return 0;
    /* adversary 4c5834af A4: only one --job is loaded, so a second one (either spelling) would be accepted by the
     * parser and never read or validated; it is refused as the usage error it is. */
    if( parser->values( jobName ).size() > 1 )
    {
        BatchLogger::err(QStringLiteral("[BATCH] ERROR: --job may be given only once.\n"));
        return 2;
    }
    /* every spelling the parser takes as --input / --output (adversary e542ecc0 A4: -i, -o, -o=<path>, -o<path>, -hi) */
    if( parser->isSet( QStringLiteral("input") ) || parser->isSet( QStringLiteral("output") ) )
    {
        BatchLogger::err(QStringLiteral("[BATCH] ERROR: --job replaces --input and --output; pass one or the other.\n"));
        return 2;
    }
    if( !parsed || parser->values( jobName ).isEmpty() ) return 0; /* parser.process() reports the error */
    const QString jobPath = parser->values( jobName ).first();
    /* The job token is the one whose removal leaves the same reading less the job option: the candidate "--job <v>"
     * or "--job=<v>" that the parser read as the option, not as another option's value or a positional argument. */
    const QStringList expected = batchParseReading( parser, *args, jobName );
    int jobIndex = -1;
    QStringList remaining;
    for( int i = 1; i < args->size() && jobIndex < 0; ++i )
    {
        const QString &a = args->at( i );
        const bool separate = a == QStringLiteral("--job");
        if( !separate && !a.startsWith( QStringLiteral("--job=") ) ) continue;
        QStringList candidate = *args;
        if( separate )
        {
            if( i + 1 >= candidate.size() ) continue;
            candidate.removeAt( i + 1 );
        }
        candidate.removeAt( i );
        if( batchParseReading( parser, candidate, QString() ) != expected ) continue;
        jobIndex = i;
        remaining = candidate;
    }
    if( jobIndex < 0 )
    {
        /* not reached: the parser reads --job only from "--job <v>" or "--job=<v>". Refused rather than run unexpanded. */
        BatchLogger::err(QStringLiteral("[BATCH] ERROR: --job could not be located on the command line.\n"));
        return 2;
    }
    BatchJob job;
    QString jobError;
    if( !batch_job::loadFile( jobPath, &job, &jobError ) )
    {
        BatchLogger::err(QStringLiteral("[BATCH] ERROR: invalid job file %1: %2\n").arg( jobPath, jobError ));
        return 2;
    }
    /* the job's flags go exactly where --job was typed: the typed-flag equivalent, always before any "--" */
    const QStringList expansion = batch_job::toBatchArguments( job );
    for( int k = 0; k < expansion.size(); ++k ) remaining.insert( jobIndex + k, expansion.at( k ) );
    *args = remaining;
    BatchContext::setJob( job );
    return 0;
}

int BatchRunner::run(const QString &inputPath, const QString &outputPath)
{
    QElapsedTimer totalTimer;
    totalTimer.start();
    resetProgressStrings(); /* F5: the known strings of this run only */
    knowProgressStrings( QStringList() << inputPath << outputPath << BatchContext::receiptPath() );
    if( BatchContext::hasJob() )
    {
        const BatchJob knownJob = BatchContext::job();
        QStringList jobStrings;
        jobStrings << knownJob.receiptPath << knownJob.outputPath << knownJob.name;
        for( const BatchJobClip &clip : knownJob.clips )
            jobStrings << clip.path << clip.receiptPath << clip.outputName;
        knowProgressStrings( jobStrings );
    }

    const BatchExportFormatRequest exportRequest =
        BatchContext::exportFormatRequest();
    const BatchRenderedVideoRenderSettings renderSettings =
        BatchContext::renderedVideoRenderSettings();
    const QString requestedFfmpegExecutable =
        BatchContext::renderedVideoFfmpegExecutable();
    const bool renderedVideoRequested =
        exportRequest.format == BatchExportFormat::RenderedVideo;
    const BatchRenderedVideoFfmpegBinaryPlan ffmpegBinaryPlan =
        renderedVideoRequested
            ? batchRenderedVideoFfmpegBinaryPlanFromCurrentEnvironment(
                requestedFfmpegExecutable)
            : BatchRenderedVideoFfmpegBinaryPlan();
    const BatchRenderedVideoMediaProbeBinaryPlan mediaProbeBinaryPlan =
        renderedVideoRequested
            ? batchRenderedVideoMediaProbeBinaryPlanFromCurrentEnvironment()
            : BatchRenderedVideoMediaProbeBinaryPlan();
    /* adversary e542ecc0 A1: a job's output is a destination folder; its clips are named one by one below */
    const bool jobRun = BatchContext::hasJob();
    if( exportRequest.format == BatchExportFormat::RenderedVideo )
    {
        const BatchRenderedVideoJobPlan renderedPlan =
            batchRenderedVideoJobPlanFromRequest(
                inputPath,
                BatchRunner::renderedPlanningOutput( outputPath, jobRun ),
                exportRequest,
                renderSettings,
                ffmpegBinaryPlan,
                mediaProbeBinaryPlan);
        if( !renderedPlan.requestValid )
        {
            BatchLogger::err(QStringLiteral("[BATCH] ERROR: BatchRunner invalid rendered-video request. %1. %2.\n")
                .arg(batchExportFormatRequestSummary(renderedPlan.request),
                     batchRenderedVideoRequestShapeError(renderedPlan.request)));
            return 2;
        }
        if( !renderedPlan.targetReady )
        {
            BatchLogger::err(QStringLiteral("[BATCH] ERROR: BatchRunner rendered-video target is incomplete. %1. %2. Choose a rendered codec or container before runner work.\n")
                .arg(batchExportFormatRequestSummary(renderedPlan.request),
                     batchRenderedVideoTargetSummary(renderedPlan.target)));
            return 2;
        }
        if( !renderedPlan.encoderReady )
        {
            BatchLogger::err(QStringLiteral("[BATCH] ERROR: BatchRunner rendered-video encoder preset is unavailable. %1. %2. %3.\n")
                .arg(batchExportFormatRequestSummary(renderedPlan.request),
                     batchRenderedVideoTargetSummary(renderedPlan.target),
                     batchRenderedVideoEncoderPresetSummary(renderedPlan.encoderPreset)));
            return 2;
        }
        /* adversary e542ecc0 A1: in a job the run-level plan names its output after the FIRST clip, which may have
         * no usable name of its own (the job names it). Each clip's output is planned and refused for that clip alone
         * (a FAIL record; --skip-errors decides whether the rest export), so only the plain CLI refuses here. */
        if( !renderedPlan.outputReady && !jobRun )
        {
            BatchLogger::err(QStringLiteral("[BATCH] ERROR: BatchRunner rendered-video output path is invalid. %1. %2. %3. Choose an output directory or an explicit rendered file path ending in %4.\n")
                .arg(batchExportFormatRequestSummary(renderedPlan.request),
                     batchRenderedVideoTargetSummary(renderedPlan.target),
                     batchRenderedVideoOutputPlanSummary(renderedPlan.outputPlan),
                     renderedPlan.target.extension));
            return 2;
        }
    }
    if( !renderedVideoRequested && exportRequest.format != BatchExportFormat::Cdng )
    {
        BatchLogger::err(QStringLiteral("[BATCH] ERROR: BatchRunner unsupported export format. %1. Supported now: cdng.\n")
            .arg(batchExportFormatRequestSummary(exportRequest)));
        return 2;
    }

    /* IN-APP-BATCH-GPU-EXPORT-GATE-1: verify pinned CUDA backend DLL SHA-256 before any clip opens
     * or loads llrawproc GPU recon, failing closed to CPU on any missing or swapped DLL. */
    {
        QString gpuDllRefusal;
        if( !BatchRunner::verifyPinnedGpuExportDllBeforeRun( &gpuDllRefusal ) )
        {
            BatchLogger::err( QStringLiteral("[BATCH] WARNING: GPU export disabled (%1); falling back to CPU.\n")
                                  .arg( gpuDllRefusal ) );
            /* Also emit on the structured progress channel so the queue UI retains the CPU fallback reason. */
            BatchLogger::out( QStringLiteral("[BATCH] GPU_FALLBACK reason=%1\n").arg( gpuDllRefusal ) );
        }
    }

    /* --- Receipt resolution (4-way priority) ---
     * 1. --receipt <file>       → explicit, exit 5 on failure
     * 2. --default-receipt      → GUI default, exit 5 if not configured/missing
     * 3. auto-detect            → GUI default if enabled in QSettings, warn on missing
     * 4. none                   → use defaults */
    QString receiptPath = BatchContext::receiptPath();
    bool useDefault     = BatchContext::useDefaultReceipt();
    ReceiptSettings receipt;  /* default-constructed */
    /* r8 (adversary dea6e562 A4): in a job the run's receipt is the JOB receipt, which a clip's own receipt overrides,
     * so a run receipt that cannot be loaded does not end the run here: it fails only the clips that would use it
     * (prepareJobClip). The plain CLI keeps exit 5 here. */
    QString jobReceiptError;

    if( !receiptPath.isEmpty() )
    {
        /* Priority 1: explicit --receipt <file> (wins over --default-receipt) */
        QString errMsg;
        if( !ReceiptLoader::loadFromFile(receiptPath, &receipt, &errMsg) )
        {
            if( jobRun )
            {
                jobReceiptError = errMsg;
                receipt = ReceiptSettings();
            }
            else
            {
                BatchLogger::err(QStringLiteral("[BATCH] ERROR: %1\n").arg(errMsg));
                return 5;
            }
        }
        else
        {
            knowReceiptStrings( &receipt, receiptPath ); /* F5 */
            BatchLogger::out(QStringLiteral("[BATCH] RECEIPT source=explicit path=%1\n").arg(receiptPath));
            ReceiptLoader::printCdngSettings(&receipt);
        }
    }
    else if( useDefault )
    {
        /* Priority 2: --default-receipt flag — read GUI's QSettings */
        QSettings set( QSettings::UserScope,
                       QStringLiteral("magiclantern.MLVApp"),
                       QStringLiteral("MLVApp") );
        QString defaultPath = set.value( QStringLiteral("defaultReceiptFileName"),
                                         QDir::homePath() ).toString();
        bool defaultEnabled = set.value( QStringLiteral("defaultReceiptEnabled"),
                                         false ).toBool();

        QString errMsg;
        bool loaded = false;
        if( !defaultEnabled || defaultPath.isEmpty() || defaultPath == QDir::homePath() )
            errMsg = QStringLiteral("--default-receipt requested but no default receipt configured in GUI");
        else if( ReceiptLoader::loadFromFile(defaultPath, &receipt, &errMsg) )
            loaded = true;
        if( !loaded )
        {
            /* r8 (adversary dea6e562 A4, sibling): a job's clips with receipts of their own still export */
            if( !jobRun )
            {
                BatchLogger::err(QStringLiteral("[BATCH] ERROR: %1\n").arg(errMsg));
                return 5;
            }
            jobReceiptError = errMsg.isEmpty() ? QStringLiteral("default receipt could not be loaded: %1").arg(defaultPath)
                                               : errMsg;
            receipt = ReceiptSettings();
        }
        else
        {
            knowReceiptStrings( &receipt, defaultPath ); /* F5 */
            /* RAW-LEVELS-AUTO-DETECT-1 r2 (adversary a054d98f A9): a default receipt never carries clip-local RAW levels
             * or another clip's provenance (the GUI's resetReceiptWithDefault drops them the same way). */
            rawlevels::clearClipLocalRawLevels( &receipt );
            BatchLogger::out(QStringLiteral("[BATCH] RECEIPT source=default path=%1\n").arg(defaultPath));
            ReceiptLoader::printCdngSettings(&receipt);
        }
    }
    else
    {
        /* Priority 3: auto-detect — check GUI QSettings silently */
        QSettings set( QSettings::UserScope,
                       QStringLiteral("magiclantern.MLVApp"),
                       QStringLiteral("MLVApp") );
        bool defaultEnabled = set.value( QStringLiteral("defaultReceiptEnabled"),
                                         false ).toBool();

        if( defaultEnabled )
        {
            QString defaultPath = set.value( QStringLiteral("defaultReceiptFileName"),
                                             QDir::homePath() ).toString();

            if( !defaultPath.isEmpty() && defaultPath != QDir::homePath()
                && QFileInfo::exists(defaultPath) )
            {
                QString errMsg;
                if( ReceiptLoader::loadFromFile(defaultPath, &receipt, &errMsg) )
                {
                    knowReceiptStrings( &receipt, defaultPath ); /* F5 */
                    rawlevels::clearClipLocalRawLevels( &receipt ); /* r2 A9: as the --default-receipt route above */
                    BatchLogger::out(QStringLiteral("[BATCH] RECEIPT source=auto-default path=%1\n").arg(defaultPath));
                    ReceiptLoader::printCdngSettings(&receipt);
                }
                else
                {
                    /* Fail closed on an existing implicit default receipt that fails
                     * validation, matching explicit --receipt and --default-receipt. */
                    if( !jobRun )
                    {
                        BatchLogger::err(QStringLiteral("[BATCH] ERROR: default receipt failed to parse: %1\n").arg(errMsg));
                        return 5;
                    }
                    jobReceiptError = QStringLiteral("default receipt failed to parse: %1").arg(errMsg);
                    receipt = ReceiptSettings();
                }
            }
            else
            {
                BatchLogger::err(QStringLiteral("[BATCH] WARNING default receipt missing: %1 (using defaults)\n").arg(defaultPath));
                BatchLogger::out(QStringLiteral("[BATCH] RECEIPT source=none (using defaults)\n"));
            }
        }
        else
        {
            /* Priority 4: no receipt at all */
            BatchLogger::out(QStringLiteral("[BATCH] RECEIPT source=none (using defaults)\n"));
        }
    }

    /* Collect list of .mlv files to process */
    QStringList mlvFiles;
    QFileInfo inputInfo(inputPath);
    const bool jobMode = BatchContext::hasJob();
    const BatchJob job = BatchContext::job();
    /* adversary b8c1326a A2: a job clip that is not a readable MLV file fails ALONE, in its place in the clip order,
     * with its own FAIL record; --skip-errors decides whether the rest export (exit 3 as before when it does not). */
    QList<bool> jobClipUnreadable;
    auto refuseUnreadableJobClip = [&]( int clipIndex ) {
        if( clipIndex < 0 || clipIndex >= jobClipUnreadable.size() || !jobClipUnreadable.at( clipIndex ) ) return false;
        BatchLogger::err(QStringLiteral("[BATCH] ERROR: Job clip is not a readable MLV file: %1\n")
                         .arg( job.clips.at( clipIndex ).path ));
        return true;
    };

    if( jobMode )
    {
        /* --job: the clip set is the job's, in its order (the --input the job expanded to is its first clip). */
        for( const BatchJobClip &clip : job.clips )
        {
            const QFileInfo clipInfo( clip.path );
            jobClipUnreadable << ( !clipInfo.isFile()
                                   || clipInfo.suffix().compare( QStringLiteral("mlv"), Qt::CaseInsensitive ) != 0 );
            mlvFiles << clipInfo.absoluteFilePath();
        }
    }
    else if( inputInfo.isFile() )
    {
        if( inputPath.endsWith( QStringLiteral(".mlv"), Qt::CaseInsensitive ) )
            mlvFiles << inputPath;
        else
        {
            BatchLogger::err(QStringLiteral("[BATCH] ERROR: Input is not an MLV file: %1\n").arg(inputPath));
            return 3;
        }
    }
    else if( inputInfo.isDir() )
    {
        QDir dir(inputPath);
        QStringList filters;
        filters << QStringLiteral("*.mlv") << QStringLiteral("*.MLV");
        QFileInfoList entries = dir.entryInfoList( filters, QDir::Files, QDir::Name );
        for( const QFileInfo &fi : entries )
            mlvFiles << fi.absoluteFilePath();

        if( mlvFiles.isEmpty() )
        {
            BatchLogger::err(QStringLiteral("[BATCH] ERROR: No MLV files found in: %1\n").arg(inputPath));
            return 3;
        }
        /* sol r4b A8: two clips that would write one output (names that differ only in case, on a
         * case-sensitive file system) are refused before anything is written, for CDNG and rendered video. */
        const QString clash = batch_job::folderOutputClash( mlvFiles );
        if( !clash.isEmpty() )
        {
            BatchLogger::err(QStringLiteral("[BATCH] ERROR: Two clips in %1 would write the same output: %2. Rename one of them.\n")
                .arg(inputPath, clash));
            return 2;
        }
    }
    else
    {
        BatchLogger::err(QStringLiteral("[BATCH] ERROR: Input path does not exist: %1\n").arg(inputPath));
        return 3;
    }
    /* adversary 86382f40 A1: the clip paths as the run uses them (absolute and clean; a job or a relative --input
     * named them in another form) are registered before any line can carry one (F5) */
    knowProgressStrings( mlvFiles );

    if( renderedVideoRequested )
    {
        /* BATCH-CLI-JOB-FILE-PROGRESS-JSON-1: rendered video for every clip of the run (a folder --input or a
         * job), one output file per clip, each through the same single-clip exporter. A folder needs a
         * directory --output; an explicit output FILE still takes exactly one clip (the output plan refuses
         * more). One clip behaves exactly as before, exit code included. */
        const int clipCount = mlvFiles.size();
        int succeeded = 0;
        int failed = 0;
        int lastFailureExit = 0;
        int singleClipExit = 0;
        int advisorAnalysed = 0;
        int advisorMismatched = 0;
        int advisorApplied = 0;
        int advisorNotAnalysed = 0;
        /* INAPP-BATCH-SPLIT-B-RUNNER-1 (r8b A2): in a folder, a job or under --progress-json every clip ends with a
         * DONE or FAIL record, so a progress consumer never keeps the credit of a clip that published nothing. The
         * plain single-clip CLI keeps master's log and exit codes: no FAIL line, and a preflight refusal exits 2. */
        const bool reportEachClip = clipCount > 1 || jobMode || BatchProgressJson::enabled();

        for( int clipIndex = 0; clipIndex < clipCount; ++clipIndex )
        {
            QElapsedTimer clipTimer;
            clipTimer.start();
            const QString mlvPath = mlvFiles.at( clipIndex );
            const QString baseName = QFileInfo(mlvPath).completeBaseName();
            ReceiptSettings clipReceipt = receipt;
            QString clipOutput = BatchRunner::renderedPlanningOutput( outputPath, jobMode ); /* adversary e542ecc0 A1 */
            int clipExit = 0;
            BatchProgressJson::setCurrentClip( baseName ); /* fable H2: before any line about this clip */

            if( jobMode && refuseUnreadableJobClip( clipIndex ) ) clipExit = 3; /* adversary b8c1326a A2 */
            else if( jobMode )
            {
                QString outputName;
                clipExit = prepareJobClip( job, clipIndex, receipt, jobReceiptError, &clipReceipt, &outputName );
                if( clipExit == 0 )
                {
                    /* The planned target's extension, then the job's name for the clip in its directory. */
                    const BatchRenderedVideoJobPlan namingPlan =
                        batchRenderedVideoJobPlanFromRequest( mlvPath, clipOutput, exportRequest, 1,
                                                              renderSettings, ffmpegBinaryPlan, mediaProbeBinaryPlan );
                    QString extension = namingPlan.target.extension;
                    if( !extension.isEmpty() && !extension.startsWith( QLatin1Char('.') ) )
                        extension.prepend( QLatin1Char('.') );
                    clipOutput = QDir::cleanPath( QDir( outputPath ).filePath( outputName + extension ) );
                }
            }

            BatchRenderedVideoJobPlan basePlan;
            /* r13 (sol r7 B3): a clip that never reaches the advice (job setup, preflight, ffmpeg not found, or an
             * exporter exit before the advice) keeps this verdict, so every clip gets exactly one record. */
            debayeradvisor::Verdict advice =
                debayerAdvisorNotReachedVerdict( clipReceipt.debayer(), BatchContext::debayerAdvisorApply() );
            const auto logAdvice = [&]() {
                BatchProgressJson::setCurrentClip( baseName );
                BatchLogger::out(QStringLiteral("[BATCH] DEBAYER_ADVISOR %1 %2\n")
                    .arg( baseName, debayeradvisor::debayerAdvisorLogFields( advice ) ));
            };
            if( clipExit == 0 )
            {
                basePlan = batchRenderedVideoJobPlanFromRequest(
                    mlvPath,
                    clipOutput,
                    exportRequest,
                    jobMode ? 1 : clipCount,
                    renderSettings,
                    ffmpegBinaryPlan,
                    mediaProbeBinaryPlan);

                if( !basePlan.preflightReady )
                {
                    BatchLogger::err(QStringLiteral("[BATCH] ERROR: BatchRunner rendered-video input/output preflight failed. clip=%1 planned-clips=%2 %3.\n")
                        .arg(baseName, QString::number(clipCount),
                             batchRenderedVideoJobPlanSummary(basePlan)));
                    clipExit = 2;
                }

                /* The binary plan treats a non-empty NAME as command-ready even when nothing was
                 * found, so an --rendered-ffmpeg typo would otherwise survive preflight and only
                 * surface as a failed spawn (exit 4, "export failure"). It is a usage error:
                 * report it as one, name what was searched, and exit 2 before touching the clip. */
                if( clipExit == 0 && !batchRenderedVideoFfmpegBinaryPlanUsableAtPreflight( ffmpegBinaryPlan ) )
                {
                    BatchLogger::err(QStringLiteral("[BATCH] ERROR: rendered-video export cannot find ffmpeg. requested=%1 resolved=%2 searched=%3. Pass --rendered-ffmpeg <path-to-ffmpeg> or put ffmpeg on PATH.\n")
                        .arg(ffmpegBinaryPlan.requestedExecutable,
                             ffmpegBinaryPlan.resolvedExecutable,
                             batchRenderedVideoFfmpegBinaryPlanSearchedLocations(ffmpegBinaryPlan)));
                    clipExit = 2;
                }
            }

            if( clipExit == 0 )
            {
                BatchProgressJson::setCurrentClip( baseName ); /* sol A8 */
                knowProgressStrings( QStringList() << inputPath << mlvPath << basePlan.outputPlan.outputPath
                                                   << ffmpegBinaryPlan.resolvedExecutable ); /* F5 */
                BatchProgressJson::setStartPaths( clipCount == 1 ? inputPath : mlvPath,
                                                  basePlan.outputPlan.outputPath,
                                                  ffmpegBinaryPlan.resolvedExecutable ); /* sol r4b A9 */
                BatchLogger::out(QStringLiteral("[BATCH] START input=%1 output=%2 export-format=%3 rendered-codec=%4 rendered-container=%5 ffmpeg=%6\n")
                           .arg( clipCount == 1 ? inputPath : mlvPath,
                                 basePlan.outputPlan.outputPath,
                                 QString::fromLatin1( batchExportFormatName( exportRequest.format ) ),
                                 QString::fromLatin1( batchRenderedVideoCodecName( exportRequest.renderedCodec ) ),
                                 QString::fromLatin1( batchRenderedVideoContainerName( exportRequest.renderedContainer ) ),
                                 ffmpegBinaryPlan.resolvedExecutable ));

                clipExit = BatchRunner::exportRenderedVideoFile(
                    mlvPath, &clipReceipt, basePlan, renderSettings, &advice );
            }
            /* DEBAYER-ADVISOR-1: one record per clip, after its export (r13: applied=1 only once the pick rendered a
             * frame); a clip that never reached the advice keeps the not-reached verdict (not ok) */
            logAdvice();
            if( advice.status == debayeradvisor::Status::Ok )
            {
                advisorAnalysed++;
                if( advice.mismatch ) advisorMismatched++;
            }
            else
            {
                advisorNotAnalysed++;
            }
            if( advice.applied ) advisorApplied++;

            /* r8b A2: a clip that failed anywhere (job setup, preflight, export) ends with FAIL, the clip set first */
            if( clipExit != 0 && reportEachClip )
            {
                BatchProgressJson::setCurrentClip( baseName );
                BatchLogger::out(QStringLiteral("[BATCH] FAIL %1 error=rendered export exit %2 exported=0 skipped=0 elapsed=%3\n")
                           .arg( baseName, QString::number( clipExit ),
                                 QString::number( clipTimer.elapsed() / 1000.0, 'f', 1 ) ));
            }

            if( clipCount == 1 ) singleClipExit = clipExit;
            if( clipExit == 0 )
            {
                succeeded++;
            }
            else
            {
                failed++;
                lastFailureExit = clipExit;
                if( !BatchContext::skipErrors() ) break;
            }
        }

        const double totalElapsedRendered = totalTimer.elapsed() / 1000.0;
        BatchLogger::out(QStringLiteral("[BATCH] DEBAYER_ADVISOR_SUMMARY analysed=%1 mismatched=%2 applied=%3 not_analysed=%4 rules=%5\n")
                   .arg( QString::number( advisorAnalysed ), QString::number( advisorMismatched ),
                         QString::number( advisorApplied ), QString::number( advisorNotAnalysed ),
                         debayerAdvisorShippedRulesId() ));
        BatchLogger::out(QStringLiteral("[BATCH] COMPLETE files=%1 succeeded=%2 failed=%3 total_elapsed=%4\n")
                   .arg( QString::number( clipCount ), QString::number( succeeded ),
                         QString::number( failed ), QString::number( totalElapsedRendered, 'f', 1 ) ));
        if( clipCount == 1 ) return singleClipExit;
        if( failed == 0 ) return 0;
        if( !BatchContext::skipErrors() ) return lastFailureExit;
        return 1;
    }

    /* Ensure output directory exists */
    QDir outDir(outputPath);
    if( !outDir.exists() )
    {
        if( !outDir.mkpath( QStringLiteral(".") ) )
        {
            BatchLogger::err(QStringLiteral("[BATCH] ERROR: Cannot create output directory: %1\n").arg(outputPath));
            return 3;
        }
    }

    const uint32_t maxFrames = BatchContext::maxFrames();
    const int cdngCodecOffset =
        normalizedBatchCdngCodecOffset( BatchContext::cdngCodecOffset() );
    BatchProgressJson::setStartPaths( inputPath, outputPath, QString() ); /* sol r4b A9 */
    BatchLogger::out(QStringLiteral("[BATCH] START input=%1 output=%2 skip-errors=%3 resume=%4 max-frames=%5 cdng-codec=%6 export-format=%7 rendered-codec=%8 rendered-container=%9\n")
               .arg( inputPath,
                     outputPath,
                     BatchContext::skipErrors() ? QStringLiteral("true")
                                                : QStringLiteral("false"),
                     BatchContext::resumeEnabled() ? QStringLiteral("true")
                                                   : QStringLiteral("false"),
                     maxFrames > 0 ? QString::number( maxFrames )
                                   : QStringLiteral("all"),
                     batchCdngCodecName( cdngCodecOffset ),
                     QString::fromLatin1( batchExportFormatName( exportRequest.format ) ),
                     QString::fromLatin1( batchRenderedVideoCodecName( exportRequest.renderedCodec ) ),
                     QString::fromLatin1( batchRenderedVideoContainerName( exportRequest.renderedContainer ) ) ));

    int succeeded = 0;
    int failed = 0;

    for( int clipIndex = 0; clipIndex < mlvFiles.size(); ++clipIndex )
    {
        const QString &mlvPath = mlvFiles.at( clipIndex );
        /* ReceiptApplier mutates clip-local runtime decisions (Dual ISO state,
         * raw levels, and headless Look Assist). Keep those derivations scoped
         * to the MLV being exported so batch directories get one look per clip. */
        ReceiptSettings clipReceipt = receipt;
        QString baseName = QFileInfo(mlvPath).completeBaseName();
        ProcessResult res;
        int prepExit = 0;
        if( jobMode && refuseUnreadableJobClip( clipIndex ) ) /* adversary b8c1326a A2 */
        {
            prepExit = 3;
            res.errorMessage = QStringLiteral("job clip is not a readable MLV file");
        }
        else if( jobMode )
        {
            QString outputName;
            prepExit = prepareJobClip( job, clipIndex, receipt, jobReceiptError, &clipReceipt, &outputName );
            if( prepExit == 0 ) baseName = outputName;
            else res.errorMessage = QStringLiteral("job clip setup failed (exit %1)").arg( prepExit );
        }
        /* sol A8: the progress-json translator splits "<clip> k=v" lines on the known name, so a clip named
         * "A event=done" is never read as keys. */
        BatchProgressJson::setCurrentClip( baseName );
        if( prepExit == 0 )
            res = exportSingleFile( mlvPath, outputPath, &clipReceipt, baseName );
        if( res.success )
        {
            BatchLogger::out(QStringLiteral("[BATCH] DONE %1 exported=%2 skipped=%3 elapsed=%4\n")
                       .arg( baseName,
                             QString::number( res.framesExported ),
                             QString::number( res.framesSkipped ),
                             QString::number( res.elapsedSeconds, 'f', 1 ) ));
            /* IN-APP-BATCH-GPU-EXPORT-GATE-1: with GPU export requested, say how many frames it produced. */
            if( !qEnvironmentVariableIsEmpty( "MLVAPP_GPU_EXPORT" ) )
                BatchLogger::out(QStringLiteral("[BATCH] GPU_EXPORT %1 gpuFrames=%2 frames=%3\n")
                           .arg( baseName,
                                 QString::number( res.gpuFrames ),
                                 QString::number( res.framesExported ) ));
            succeeded++;
        }
        else
        {
            BatchRunner::logClipFailure( baseName, res );
            failed++;

            /* Without --skip-errors, abort the entire batch on first failure */
            if( !BatchContext::skipErrors() )
            {
                BatchLogger::out(QStringLiteral("[BATCH] COMPLETE files=%1 succeeded=%2 failed=%3 total_elapsed=%4\n")
                           .arg( QString::number( mlvFiles.size() ), QString::number( succeeded ),
                                 QString::number( failed ),
                                 QString::number( totalTimer.elapsed() / 1000.0, 'f', 1 ) ));
                /* A job clip that could not be set up keeps its own class (5 receipt, 2 naming), as the
                 * same receipt given by --receipt would. */
                return prepExit != 0 ? prepExit : 4;
            }
        }
    }

    double totalElapsed = totalTimer.elapsed() / 1000.0;
    BatchLogger::out(QStringLiteral("[BATCH] COMPLETE files=%1 succeeded=%2 failed=%3 total_elapsed=%4\n")
               .arg( QString::number( mlvFiles.size() ), QString::number( succeeded ),
                     QString::number( failed ), QString::number( totalElapsed, 'f', 1 ) ));

    if( failed > 0 ) return 1;
    return 0;
}

ProcessResult BatchRunner::exportSingleFile(const QString &mlvPath,
                                            const QString &outputRoot,
                                            ReceiptSettings *receipt,
                                            const QString &outputName)
{
    ProcessResult result;
    /* The output folder and frame-file stem: the clip's base name unless a job named it. */
    QString baseName = outputName.isEmpty() ? QFileInfo(mlvPath).completeBaseName() : outputName;

    /* Open MLV file using the C API — same as MainWindow::openMlv() */
    int mlvErr = MLV_ERR_NONE;
    char mlvErrMsg[256] = { 0 };

#ifdef Q_OS_UNIX
    mlvObject_t *mlvObject = initMlvObjectWithClip(
        mlvPath.toUtf8().data(), MLV_OPEN_FULL, &mlvErr, mlvErrMsg );
#else
    mlvObject_t *mlvObject = initMlvObjectWithClip(
        mlvPath.toLatin1().data(), MLV_OPEN_FULL, &mlvErr, mlvErrMsg );
#endif

    if( mlvErr )
    {
        result.success = false;
        result.errorMessage = QStringLiteral("Cannot open MLV: %1").arg( QString(mlvErrMsg) );
        if( mlvObject ) freeMlvObject( mlvObject );
        return result;
    }

    /* Create processing object with default settings */
    processingObject_t *processingObject = initProcessingObject();
    setMlvProcessing( mlvObject, processingObject );
    disableMlvCaching( mlvObject );
    setMlvCpuCores( mlvObject, mlvappEffectiveWorkerThreadCount() );

    uint32_t totalFrames = getMlvFrames( mlvObject );
    BatchProgressJson::setCurrentClip( baseName ); /* sol A8 */
    BatchLogger::out(QStringLiteral("[BATCH] FILE %1 frames=%2\n").arg( baseName, QString::number( totalFrames ) )); /* A1 */

    /* ---- Derive export parameters from receipt ----
     * cutIn/cutOut: use receipt values if set, else export all frames.
     * stretchX/Y: use receipt values if set, else no stretch.
     * NOTE: These must be computed BEFORE resume logic (which adjusts cutIn)
     * and BEFORE applyToMlv (which may mutate receipt fields). */
    uint32_t cutIn  = receipt->cutIn();
    uint32_t cutOut = receipt->cutOut();
    if( cutIn == 0 )  cutIn  = 1;
    if( cutOut == 0 || cutOut > totalFrames ) cutOut = totalFrames;

    /* Hardening (audit #1): a receipt cut-in past the clip end (or past cut-out) makes the export
     * loop run zero times yet report success -> the orchestrator would see exit 0 with zero DNGs
     * written. Fail explicitly so run() emits [BATCH] FAIL and returns a non-zero exit code. */
    if( cutIn > totalFrames || cutIn > cutOut )
    {
        result.success = false;
        result.errorMessage = QStringLiteral("Receipt cut-in %1 is past clip end (frames=%2, cut-out=%3)")
                    .arg( QString::number( cutIn ), QString::number( totalFrames ), QString::number( cutOut ) );
        freeMlvObject( mlvObject );
        freeProcessingObject( processingObject );
        return result;
    }

    const uint32_t unclampedCutOut = cutOut;
    cutOut = CdngSequenceExport::cutOutClampedForMaxFrames(
        cutIn, cutOut, BatchContext::maxFrames() );
    if( cutOut != unclampedCutOut )
    {
        BatchLogger::out(QStringLiteral("[BATCH] MAX_FRAMES %1 max=%2 cutIn=%3 cutOut=%4 originalCutOut=%5\n")
                   .arg( baseName,
                         QString::number( BatchContext::maxFrames() ),
                         QString::number( cutIn ),
                         QString::number( cutOut ),
                         QString::number( unclampedCutOut ) ));
    }

    uint32_t effectiveCutIn = cutIn;  /* may be adjusted by resume */

    /* -1 = uninitialized (never loaded). The vertical case mirrors the GUI first-load
     * auto de-squeeze; without it headless exports emit picAR={1,1,1,1} -> manual_ar=1 in
     * the DNG writer -> the writer's own RAWC de-squeeze (dng.c) is skipped -> squeezed
     * CDNGs for binned modes (e.g. 5D3 1080p: binning_x=3/binning_y=1 needs a 3:1
     * stretch). The rendered-video runner needs the identical answer, so both call the
     * one definition in BatchRunner.h rather than each carrying a copy of the bands. */
    double stretchX = STRETCH_H_100;
    double stretchY = STRETCH_V_100;
    CdngSequenceExport::effectiveStretchFactors( receipt->stretchFactorX(),
                                          receipt->stretchFactorY(),
                                          getMlvAspectRatio( mlvObject ),
                                          &stretchX, &stretchY );

    /* r15 (sol r14 B3): one CDNG attempt per clip folder at a time. The levels record is the one gate for every credit,
     * and it is true only while no other attempt writes beside it: A published 6000 and wrote frame 0, B completed a
     * one-frame 5000 rewrite and published 5000, A then wrote frame 1 at 6000, and a later 5000 --resume reported the
     * mixed folder already_complete. <outputRoot>/<clip>.rawlevels.lock is held from the resume scan until the export
     * ends (released when this function returns). A lock held by a live process (this one included: another thread) fails
     * the clip before anything is read or removed; a lock left by a dead process is taken over (QLockFile). Age never makes
     * a lock stale (staleLockTime 0): an export can outlast any fixed age.
     * r16 (adversary dcdaa39e A5): a lock that cannot be taken for ANY reason fails the clip (batch_resume::
     * clipFolderLockAdmits): an output root that denies file creation while the clip folder stays writable let two
     * attempts write one folder. The lock is named after the folder's final path (clipFolderLockPath), so a junctioned
     * or symlinked path to the same folder takes the same lock. */
    QDir().mkpath( QDir( outputRoot ).filePath( baseName ) );
    const QString clipFolderFinal = clipFolderFinalPath( outputRoot, baseName );
    /* r17 (adversary 25011b28 A5): the folder that is scanned, cleaned and written is the folder whose lock is held. Every
     * operation from here on goes through the clip folder's FINAL path (clipRoot/<clip>), resolved once above, so repointing
     * a symlinked or junctioned <outputRoot>/<clip> after the lock was taken cannot send this attempt into another folder.
     * A link whose target folder has another name cannot hold <clip>_<frame>.dng under its own name, so it fails the clip. */
    const int clipFolderCut = clipFolderFinal.lastIndexOf( QLatin1Char( '/' ) );
#ifdef Q_OS_WIN
    const Qt::CaseSensitivity leafCase = Qt::CaseInsensitive;
#else
    const Qt::CaseSensitivity leafCase = Qt::CaseSensitive;
#endif
    if( clipFolderCut < 0 || clipFolderFinal.mid( clipFolderCut + 1 ).compare( baseName, leafCase ) != 0 )
    {
        result.success = false;
        result.errorMessage = QStringLiteral("output folder %1 resolves to %2, a folder of another name")
                                  .arg( QDir::toNativeSeparators( QDir( outputRoot ).filePath( baseName ) ),
                                        QDir::toNativeSeparators( clipFolderFinal ) );
        freeMlvObject( mlvObject );
        freeProcessingObject( processingObject );
        return result;
    }
    const QString clipRoot = clipFolderFinal.left( clipFolderCut );
    QLockFile clipFolderLock( ::clipFolderLockPath( clipFolderFinal ) );
    clipFolderLock.setStaleLockTime( 0 );
    const bool clipFolderLocked = clipFolderLock.tryLock( 0 );
    if( !batch_resume::clipFolderLockAdmits( clipFolderLocked, static_cast<int>( clipFolderLock.error() ) ) )
    {
        result.success = false;
        result.errorMessage = clipFolderLock.error() == QLockFile::LockFailedError
            ? QStringLiteral("output folder busy: another export of %1 holds .rawlevels.lock").arg( baseName )
            : QStringLiteral("output folder lock unavailable: .rawlevels.lock in %1 could not be created (error %2)")
                  .arg( baseName, QString::number( static_cast<int>( clipFolderLock.error() ) ) );
        freeMlvObject( mlvObject );
        freeProcessingObject( processingObject );
        return result;
    }

    /* ---- Resume logic (--resume flag) ----
     * Scan the output subfolder for existing DNG files and restart at the
     * first frame of the range whose file is missing. When every frame file
     * is there the clip is complete: as on master, nothing is written
     * (RESUME already_complete) and the clip ends with DONE exported=0. */
    uint32_t resumeComplete = 0;
    uint32_t resumeFirstMissing = 0;
    int resumePartialsRemoved = 0;
    bool resumeAllPresent = false; /* r10: every frame file of the range exists; complete only under a matching record */
    if( BatchContext::resumeEnabled() )
    {
        QString subFolder = clipRoot + QStringLiteral("/") + baseName;
        QDir subDir(subFolder);

        if( subDir.exists() )
        {
            /* sol r3 A1: a frame file under its final name is whole (dng.c writes <name>.partial and renames it
             * when complete), but a stop can leave ANY frame missing, not only the newest: the async writer's
             * threads finish out of order. Resume from the first frame of the range whose file is missing,
             * named exactly as CdngSequenceExport names it (CODEC_CNDG_DEFAULT: <clip>_<frame number>.dng),
             * and delete the partial files the stop left behind. */
            /* sol r6 A3: a partial of a long frame name is shortened to 255 (dngPartialFilenameFor), so it need
             * not start with "<clip>_"; isResumePartialOf matches those too.
             * sol r6 A8: only a removal that succeeded is counted. */
            int partialsRemoved = 0;
            /* adversary e542ecc0 A3: a clip named ".A" writes hidden partials (.A_<frame>.dng.<pid>-<n>.partial) */
            const QStringList candidates = subDir.entryList( QStringList() << QStringLiteral("*.partial"),
                                                             QDir::Files | QDir::Hidden );
            /* adversary 6689da93 A1: on network storage another host may own a tokened partial; none is removed there */
            const bool sharedFolder = resumeSweepFolderIsShared( subFolder );
            for( const QString &partial : candidates )
                if( BatchRunner::isResumePartialOf( partial, baseName )
                    && !( sharedFolder && BatchRunner::resumePartialHasWriterToken( partial ) )
                    && !BatchRunner::resumePartialWriterIsAlive( partial ) /* adversary b8c1326a A1 */
                    && subDir.remove( partial ) ) partialsRemoved++;

            uint32_t complete = 0;
            uint32_t firstMissing = 0; /* 1-based; 0 = every frame of the range has its file */
            for( uint32_t fi = cutIn - 1; fi < cutOut; fi++ )
            {
                const QString frameName = QStringLiteral("%1_%2.dng")
                    .arg( baseName,
                          QStringLiteral("%1").arg( getMlvFrameNumber( mlvObject, fi ), 6, 10, QChar('0') ) );
                if( !QFileInfo( subDir.filePath( frameName ) ).isFile() )
                {
                    firstMissing = fi + 1;
                    break;
                }
                complete++;
            }
            /* F4: every frame of cutIn..cutOut is on disk under its final name. As master did, the clip is complete
             * (nothing is written, no finished file changes) -- r10 (opus key3 r9, fable r9 B2): but only when the
             * levels record beside the frames names THIS attempt's levels, decided below once the levels resolve. */
            if( firstMissing == 0 )
            {
                resumeAllPresent = true;
                resumeComplete = complete;
                resumePartialsRemoved = partialsRemoved;
            }
            const uint32_t newCutIn = batch_resume::resumeCutIn( firstMissing, cutIn, cutOut );
            if( firstMissing == 0 ) { /* decided below */ }
            else if( newCutIn > cutIn )
            {
                effectiveCutIn = newCutIn;
                /* r4 (Grok G4 / adversary 877fb79e A4): the credit is announced only after the RAW levels of this
                 * attempt are resolved below and match the ones that wrote the credited frames. */
                resumeComplete = complete;
                resumeFirstMissing = firstMissing;
                resumePartialsRemoved = partialsRemoved;
            }
            else
            {
                BatchLogger::out(QStringLiteral("[BATCH] RESUME %1 no_advance firstMissing=%2 cutIn=%3 partialsRemoved=%4\n")
                           .arg( baseName, QString::number( firstMissing ), QString::number( cutIn ),
                                 QString::number( partialsRemoved ) ));
            }
        }
        else
        {
            BatchLogger::out(QStringLiteral("[BATCH] RESUME %1 no_output_folder\n").arg( baseName ));
        }
    }

    /* ---- Apply receipt settings to the MLV pipeline ----
     * This calls the same C API functions the GUI's setSliders() triggers.
     * Works with both default-constructed receipts (no-op for most settings)
     * and receipts loaded from .marxml files.
     * Must happen AFTER resume logic (which needs raw mlvObject state for
     * video_index scanning) but BEFORE the export call. */
    knowReceiptStrings( receipt, mlvPath ); /* F5: the dark-frame warnings ReceiptApplier prints */
    const rawlevels::Policy rawLevelsPolicy = rawlevels::importPolicy( BatchContext::rawLevelsValidate() );
    ReceiptApplier::applyToMlv( receipt, mlvObject, processingObject, &rawLevelsPolicy );

    if( !ReceiptApplier::matchesDarkFrame( *receipt, mlvObject ) )
    {
        result.success = false;
        result.errorMessage = QStringLiteral("External dark frame changed or unavailable.");
        freeMlvObject( mlvObject );
        freeProcessingObject( processingObject );
        return result;
    }

    /* Analyze the ORIGINAL cut-in frame, NOT effectiveCutIn: --resume advances
     * effectiveCutIn past already-exported frames, and Look Assist defaults are
     * clip-wide, so a resumed run must analyze the same anchor as the first run
     * or the remaining DNGs would get different BaselineExposure / AsShotNeutral
     * / raw-level defaults. See CdngSequenceExport::lookAssistAnalysisFrameIndex. */
    const bool lookAssistApplied = ReceiptApplier::applyHeadlessLookAssist(
        receipt,
        mlvObject,
        processingObject,
        CdngSequenceExport::lookAssistAnalysisFrameIndex( cutIn, effectiveCutIn ) );
    lookassist::LookAssistKeyframeCurve cdngDynamicCurve;
    const bool cdngDynamicActive =
        ReceiptApplier::resolveBatchDynamicLookAssistCurve(
            lookAssistApplied, receipt, &cdngDynamicCurve );

    /* RAW-LEVELS-AUTO-DETECT-1 r4 (Grok G4 / adversary 877fb79e A4): the frames --resume credits were written with the
     * RAW levels recorded beside them; when this attempt resolved another pair or provenance (e.g. the validator abstained
     * on its budget this time), or no record exists, the whole range is exported again from the receipt's cut-in, so the
     * sequence never mixes two RAW level pairs. */
    /* r8 (adversary b6d19a48 A3/A4): a stale record that cannot be removed fails the clip before any frame is written.
     * r10 (opus key3 r9 blocker, fable r9 B1/B2, sol r9 blocker 3): the record is the ONE gate for every credit. A full
     * frame set is complete only under a matching record (no already_complete over unvouched frames). Without a matching
     * record, the record AND every frame file of the clip are removed before anything is written (the clip fails closed
     * when one cannot be removed), and this attempt's record is published BEFORE its first frame: from then on every frame
     * on disk was written with the recorded levels, so an attempt stopped part-way (killed, disk full, a failed frame)
     * keeps its --resume credit, as on fork/master. A record file over 4096 bytes is never read as a prefix. */
    const QString levelsRecordPath = cdngLevelsRecordPath( clipRoot, baseName );
    bool levelsRecordCurrent = false;
    std::string levelsRecordText;
    /* r16 (adversary dcdaa39e A6): the properties digest the record names, compared again once the export ends */
    const std::string propertiesAtPublish = dngPropertiesDigest();
    const bool recordMayVouch = batch_resume::levelsRecordMayVouch( propertiesAtPublish );
    int frozenExpectedBlack = -1;
    int frozenExpectedWhite = -1;
    bool haveFrozenExpectedLevels = false;
    const int cdngCodecProfile =
        CODEC_CDNG + normalizedBatchCdngCodecOffset( BatchContext::cdngCodecOffset() );
    {
        /* r15 (sol r14 B2): plus every other input that changes the levels the DNG writer publishes
         * r17 (adversary 25011b28 A3): headless Look Assist included */
        std::string levelsRecord = batch_resume::rawLevelsRecord(
            static_cast<int>( getMlvBlackLevel( mlvObject ) ), static_cast<int>( getMlvWhiteLevel( mlvObject ) ),
            receipt->rawLevelsSource(), receipt->rawFixesEnabled(), llrpGetDualIsoMode( mlvObject ), cdngCodecProfile,
            propertiesAtPublish, lookAssistApplied );
        if( lookAssistApplied )
        {
            levelsRecord += CdngSequenceExport::lookAssistResumeGrade(
                receipt->exposure(), mlvObject->processing->wb_multipliers ).toStdString();
        }
        if( cdngDynamicActive )
        {
            levelsRecord += " dyn=" + lookassist::lookAssistDynamicCurveDigest( cdngDynamicCurve ).toStdString();
        }
        std::string priorRecord;
        {
            QFile prior( levelsRecordPath );
            if( prior.open( QIODevice::ReadOnly ) )
            {
                const QByteArray bytes = prior.read( 4097 );
                priorRecord = bytes.size() > 4096 ? std::string( "oversize" ) : bytes.trimmed().toStdString();
            }
        }
        /* r17 (adversary 25011b28 A1): with a DNG properties file present no record vouches for anything (the writer
         * re-reads it per frame), so a record already there (an older build's) credits nothing either: it is treated as
         * another attempt's record, removed below with the frames of the range, and none is published. */
        if( !recordMayVouch && !priorRecord.empty() ) priorRecord = "properties-present";
        /* r17b (adversary 9d33bd0c A1) + r18 (Codex K6): before crediting any existing DNGs under a matching record,
         * confirm every credited frame carries the expected IFD0 BlackLevel/WhiteLevel pair (catches 1-frame wrong
         * DNGs, uniformly wrong prefixes, and mixed frames). */
        if( !priorRecord.empty() && priorRecord == levelsRecord && ( resumeAllPresent || effectiveCutIn > cutIn ) )
        {
            if( !expectedDngRawLevels( mlvObject, receipt->rawFixesEnabled(), lookAssistApplied,
                                       &frozenExpectedBlack, &frozenExpectedWhite ) )
            {
                priorRecord = "levels-unreadable";
            }
            else
            {
                haveFrozenExpectedLevels = true;
                const uint32_t creditEnd = resumeAllPresent ? cutOut : ( effectiveCutIn - 1 );
                for( uint32_t fi = cutIn - 1; fi < creditEnd; ++fi )
                {
                    const QString framePath = QDir( clipRoot + QStringLiteral("/") + baseName ).filePath(
                        QStringLiteral("%1_%2.dng").arg( baseName,
                                                         QStringLiteral("%1").arg( getMlvFrameNumber( mlvObject, fi ), 6, 10, QChar('0') ) ) );
                    int b = -1, w = -1;
                    if( !readDngRawLevels( framePath, &b, &w ) || b != frozenExpectedBlack || w != frozenExpectedWhite )
                    {
                        priorRecord = "levels-mismatch";
                        break;
                    }
                }
            }
        }
        if( resumeAllPresent )
        {
            if( !priorRecord.empty() && priorRecord == levelsRecord )
            {
                BatchLogger::out(QStringLiteral("[BATCH] RESUME %1 already_complete existing=%2 highestSuffix=%3\n")
                           .arg( baseName, QString::number( resumeComplete ),
                                 QString::number( getMlvFrameNumber( mlvObject, cutOut - 1 ) ) ));
                result.success = true;
                result.framesExported = 0;
                result.framesSkipped = cutOut - cutIn + 1;
                result.elapsedSeconds = 0.0;
                freeMlvObject( mlvObject );
                freeProcessingObject( processingObject );
                return result;
            }
            BatchLogger::out(QStringLiteral("[BATCH] RESUME %1 no_advance firstMissing=none cutIn=%2 partialsRemoved=%3 levels_changed=%4\n")
                       .arg( baseName, QString::number( cutIn ), QString::number( resumePartialsRemoved ),
                             priorRecord.empty() ? QStringLiteral("no_record") : QStringLiteral("differs") ));
        }
        else if( effectiveCutIn > cutIn )
        {
            const uint32_t creditedCutIn = batch_resume::resumeCutInForLevels( effectiveCutIn, cutIn, priorRecord, levelsRecord );
            if( creditedCutIn == effectiveCutIn )
            {
                /* sol r5 A3: credit = the frames this run does not export again, so the queue's progress counts them */
                BatchLogger::out(QStringLiteral("[BATCH] RESUME %1 advancing cutIn=%2 (was %3) complete=%4 firstMissing=%5 partialsRemoved=%6 credit=%7\n")
                           .arg( baseName, QString::number( effectiveCutIn ), QString::number( cutIn ),
                                 QString::number( resumeComplete ), QString::number( resumeFirstMissing ),
                                 QString::number( resumePartialsRemoved ), QString::number( effectiveCutIn - cutIn ) ));
            }
            else
            {
                BatchLogger::out(QStringLiteral("[BATCH] RESUME %1 no_advance firstMissing=%2 cutIn=%3 partialsRemoved=%4 levels_changed=%5\n")
                           .arg( baseName, QString::number( resumeFirstMissing ), QString::number( cutIn ),
                                 QString::number( resumePartialsRemoved ),
                                 priorRecord.empty() ? QStringLiteral("no_record") : QStringLiteral("differs") ));
                effectiveCutIn = cutIn;
            }
        }
        levelsRecordText = levelsRecord;
        levelsRecordCurrent = !priorRecord.empty() && priorRecord == levelsRecord;
        if( !levelsRecordCurrent && QFileInfo::exists( levelsRecordPath ) )
        {
            /* removed first, so a stop during the frame removal below leaves no record vouching for any frame */
            QFile::remove( levelsRecordPath );
            if( QFileInfo::exists( levelsRecordPath ) )
            {
                result.success = false;
                result.errorMessage = QStringLiteral("levels record stale: the RAW levels record beside the frames could not be removed");
                freeMlvObject( mlvObject );
                freeProcessingObject( processingObject );
                return result;
            }
        }
        if( !levelsRecordCurrent )
        {
            int framesRemoved = 0;
            int framesKeptOutside = 0;
            bool folderListed = true;
            bool publishRecord = true;
            QString heldFrame;
            /* r15 (sol r14 B1): the frames this attempt writes, named as the resume scan and CdngSequenceExport name them */
            std::set<std::string> inRangeKeys;
            for( uint32_t fi = cutIn - 1; fi < cutOut; fi++ )
                inRangeKeys.insert( QStringLiteral("%1_%2.dng")
                                        .arg( baseName,
                                              QStringLiteral("%1").arg( getMlvFrameNumber( mlvObject, fi ), 6, 10, QChar('0') ) )
                                        .toLower().toStdString() );
            if( !removeUnvouchedCdngFrames( clipRoot, baseName, inRangeKeys, &framesRemoved, &framesKeptOutside,
                                            &folderListed, &publishRecord, &heldFrame ) )
            {
                result.success = false;
                result.errorMessage = QStringLiteral("levels record stale: frame %1, written under other or unknown RAW levels, could not be removed")
                                          .arg( heldFrame );
                freeMlvObject( mlvObject );
                freeProcessingObject( processingObject );
                return result;
            }
            if( framesRemoved > 0 )
                BatchLogger::out(QStringLiteral("[BATCH] RAW_LEVELS_RECORD %1 frames_removed=%2 levels_changed=%3\n")
                           .arg( baseName, QString::number( framesRemoved ),
                                 priorRecord.empty() ? QStringLiteral("no_record") : QStringLiteral("differs") ));
            if( !publishRecord )
            {
                /* r15 (sol r14 B1 / B3): frames outside the requested range stay, and they were written under other or
                 * unknown levels (or the folder could not be listed), so no record vouches for this folder: a later
                 * --resume credits nothing here and rewrites its whole range */
                BatchLogger::out(QStringLiteral("[BATCH] RAW_LEVELS_RECORD %1 withheld frames_kept_outside_range=%2 folder_listed=%3\n")
                           .arg( baseName, QString::number( framesKeptOutside ),
                                 folderListed ? QStringLiteral("1") : QStringLiteral("0") ));
            }
            else if( !recordMayVouch )
            {
                /* r17 (adversary 25011b28 A1): the DNG properties file is present, and the writer reads it again for every
                 * frame, so nothing proves one levels pair for the folder: no record, and a later --resume rewrites the range */
                BatchLogger::out(QStringLiteral("[BATCH] RAW_LEVELS_RECORD %1 withheld dng_properties_present=1\n").arg( baseName ));
            }
            else if( !writeCdngLevelsRecord( clipRoot, baseName, levelsRecordText ) )
                BatchLogger::err( QStringLiteral("[BATCH] WARNING %1: the RAW levels record could not be written; a later --resume restarts from cut-in\n")
                                      .arg( baseName ) );
        }
    }

    /* Print runtime FINGERPRINT — proves settings reached the pipeline */
    ReceiptApplier::printFingerprint( mlvObject, processingObject );

    /* r19 (Codex K6 delta): freeze the pre-export expected (BlackLevel, WhiteLevel) from frame 0 BEFORE export
     * runs (matching CdngSequenceExport's frozen frame-0 Look Assist overrides), rather than reading mutable
     * post-export llrawproc levels after later frames may have updated them. */
    if( recordMayVouch && !haveFrozenExpectedLevels )
    {
        haveFrozenExpectedLevels = expectedDngRawLevels(
            mlvObject, receipt->rawFixesEnabled(), lookAssistApplied,
            &frozenExpectedBlack, &frozenExpectedWhite );
    }

    /* Export CDNG sequence */
    bool propertiesObservedChanged = false;
    const bool verboseExport = BatchContext::isVerbose();
    CdngSequenceExport::ProgressCallback exportProgress =
        [&]( int framesDone, int totalFramesInRange ) -> bool
    {
        if( BatchContext::isBatchMode() && ( verboseExport || BatchProgressJson::enabled() ) )
        {
            BatchLogger::out( QStringLiteral("[BATCH] FRAME %1 %2/%3\n")
                                  .arg( baseName,
                                        QString::number( framesDone ),
                                        QString::number( totalFramesInRange ) ) );
        }
        if( recordMayVouch && dngPropertiesDigest() != propertiesAtPublish )
            propertiesObservedChanged = true;
        if( s_exportLoopMlvMutatorForTests )
            s_exportLoopMlvMutatorForTests( mlvObject, framesDone );
        return true;
    };
    int exporterFrozenBlack = -1;
    int exporterFrozenWhite = -1;
    result = CdngSequenceExport::exportCdngSequence(
        mlvObject,
        clipRoot,             /* r17 (adversary 25011b28 A5): the locked folder's final path */
        baseName,
        cdngCodecProfile,     /* selected headless CDNG codec */
        CODEC_CNDG_DEFAULT,   /* standard folder/file naming */
        effectiveCutIn,       /* from receipt, possibly advanced by --resume */
        cutOut,               /* from receipt or totalFrames */
        stretchX,             /* from receipt or STRETCH_H_100 */
        stretchY,             /* from receipt or STRETCH_V_100 */
        ( effectiveCutIn == cutIn ), /* audit #2: export audio only on a full (non-resume) pass.
                                      * On --resume, effectiveCutIn is advanced past already-exported
                                      * frames; writeMlvAudioToWaveCut would fopen("wb")-truncate the
                                      * already-complete <clip>.wav and rewrite it with tail-only audio
                                      * (audio is written before frames, so the run-1 WAV is complete
                                      * whenever resume triggers). Skip it to preserve the full WAV. */
        receipt->rawFixesEnabled(), /* from receipt */
        exportProgress,
        lookAssistApplied,
        receipt->exposure(),
        &exporterFrozenBlack,
        &exporterFrozenWhite,
        cdngDynamicActive ? &cdngDynamicCurve : nullptr
    );
    if( s_exportLoopMlvMutatorForTests )
        s_exportLoopMlvMutatorForTests( mlvObject, -1 );
    /* r16 (adversary dcdaa39e A6): dng_fill_header re-reads the properties file for every frame, so a file that changed
     * during the export left frames written under different levels beneath a record naming one digest (and, once the file
     * was restored, a --resume reported the mixed folder already_complete). Then the record is withdrawn and the clip
     * fails: the next --resume credits nothing and rewrites the range.
     * r17b (adversary 9d33bd0c A1): also catch an ABA properties edit (absent -> present -> absent) via per-frame
     * properties checks and IFD0 BlackLevel/WhiteLevel verification across every written DNG in the exported range. */
    const std::string propertiesAfterExport = dngPropertiesDigest();
    bool dngLevelsChanged = false;
    if( recordMayVouch )
    {
        if( s_overrideExporterCaptureForTests )
        {
            exporterFrozenBlack = s_overrideExporterBlackForTests;
            exporterFrozenWhite = s_overrideExporterWhiteForTests;
        }
        const bool completedExport = result.success;
        const bool exporterCaptured = exporterFrozenWhite > 0;
        if( completedExport && !exporterCaptured )
        {
            /* Fail closed: a completed export must return a valid positive frame-0 pair from CdngSequenceExport. */
            dngLevelsChanged = true;
        }
        else if( exporterCaptured )
        {
            if( haveFrozenExpectedLevels && frozenExpectedWhite > 0
             && ( exporterFrozenBlack != frozenExpectedBlack || exporterFrozenWhite != frozenExpectedWhite ) )
            {
                dngLevelsChanged = true;
            }
            else
            {
                frozenExpectedBlack = exporterFrozenBlack;
                frozenExpectedWhite = exporterFrozenWhite;
                haveFrozenExpectedLevels = true;
            }
        }
        if( !dngLevelsChanged )
        {
            const int maxAllowedMissing = completedExport
                ? std::max( 0, result.framesSkipped )
                : static_cast<int>( cutOut >= cutIn ? ( cutOut - cutIn + 1 ) : 0 );
            if( !BatchRunner::postExportDngLevelsOk( clipRoot, baseName, mlvObject, cutIn, cutOut,
                                                     haveFrozenExpectedLevels, frozenExpectedBlack, frozenExpectedWhite,
                                                     maxAllowedMissing ) )
            {
                dngLevelsChanged = true;
            }
        }
    }
    if( propertiesObservedChanged
     || !batch_resume::propertiesDigestStood( propertiesAtPublish, propertiesAfterExport )
     || dngLevelsChanged )
    {
        /* r17 (adversary 25011b28 A2): a withdrawal is claimed only when it happened. A record another process holds open
         * without delete sharing survives QFile::remove; then every exported frame of the range is removed instead (a
         * later --resume at any sub-range finds frames missing, credits nothing and rewrites), and when that fails too
         * the error says the record still stands. */
        QStringList rangeFrames;
        for( uint32_t fi = cutIn - 1; fi < cutOut; ++fi )
        {
            rangeFrames << QDir( clipRoot + QStringLiteral("/") + baseName ).filePath(
                QStringLiteral("%1_%2.dng").arg( baseName,
                                                 QStringLiteral("%1").arg( getMlvFrameNumber( mlvObject, fi ), 6, 10, QChar('0') ) ) );
        }
        const bool preservePrimaryError = !result.success && !result.errorMessage.isEmpty();
        QString withdrawMsg;
        result.success = false;
        BatchRunner::withdrawStaleLevelsRecord( clipRoot, baseName, levelsRecordPath, rangeFrames, &withdrawMsg );
        if( !preservePrimaryError ) result.errorMessage = withdrawMsg;
        BatchLogger::err( QStringLiteral("[BATCH] WARNING %1: %2\n").arg( baseName, withdrawMsg ) );
    }
    /* Clean up */
    freeMlvObject( mlvObject );
    freeProcessingObject( processingObject );

    return result;
}
