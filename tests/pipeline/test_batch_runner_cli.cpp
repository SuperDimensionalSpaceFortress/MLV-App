/* INAPP-BATCH-SPLIT-B-RUNNER-1: the batch CLI run in-process through BatchRunner::run (MLVApp is never launched).
 * Each test drives BatchContext exactly as main.cpp's runBatch does after parsing, captures the human log through
 * BatchLogger::init and, where the run is in job or progress mode, the event stream through BatchLogger's progress
 * sink (the translation BatchProgressJson::emitText performs, without setting the test process's stdout aside). */
#include "../../src/batch/BatchRunner.h"
#include "../../src/batch/BatchContext.h"
#include "../../src/batch/BatchLogger.h"
#include "../../src/batch/BatchProgressJson.h"
#include "../../src/batch/BatchTypes.h"
#include "../../src/batch/LookAssistAnalysis.h"
#include "../../src/batch/RawLevelsValidator.h"
#include "../../src/batch/ReceiptApplier.h"
#include "../../src/batch/ReceiptLoader.h"
#include "../../src/batch/WorkerThreadCount.h"
#include "../../platform/qt/ExportProcess.h"
#include "../../platform/qt/ReceiptSettings.h"
#include "../../src/dng/dng.h"
extern "C" {
#include "../../src/mlv/video_mlv.h"
}
#include "../common/minitest.h"
#include "../common/repo_paths.h"
#include "corrupt_clip_fixture.h"
#include "mlv_pipeline_fixture.h"
#include "../../src/batch/ReceiptSafety.h"

#include <QByteArray>
#include <QCommandLineParser>
#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDir>
#include <QDirIterator>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QList>
#include <QLockFile>
#include <QProcess>
#include <QStringList>
#include <QTemporaryDir>

#include <atomic>
#include <chrono>
#include <climits>
#include <cmath>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <future>
#include <initializer_list>
#include <memory>
#include <new>
#include <random>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

#ifdef Q_OS_WIN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <tlhelp32.h>
#include <fcntl.h>
#include <io.h>
#else
#include <cerrno>
#include <sys/stat.h>
#include <unistd.h>
#endif

#ifdef QT_WIDGETS_LIB
#error The pipeline test target must remain buildable without QtWidgets.
#endif

namespace {

QList<QJsonObject> s_events;

void captureEvents(const QString &line)
{
    for( const QJsonObject &o : BatchProgressJson::translateText(line) ) s_events << o;
}

/* r9 (adversary 646e6838 A2): err()'s records, one at a time (the translation BatchProgressJson::emitRecord performs) */
void captureRecord(const QString &record)
{
    for( const QJsonObject &o : BatchProgressJson::translateRecord(record) ) s_events << o;
}

/* Every BatchContext flag a test changes, restored on exit, with the logger and translator reset. */
struct BatchCliScope
{
    const bool batchMode = BatchContext::isBatchMode();
    const bool skipErrors = BatchContext::skipErrors();
    const bool resume = BatchContext::resumeEnabled();
    const bool verbose = BatchContext::isVerbose();
    const bool useDefault = BatchContext::useDefaultReceipt();
    const bool debayerAdvisorApply = BatchContext::debayerAdvisorApply();
    const uint32_t maxFrames = BatchContext::maxFrames();
    const int cdngCodecOffset = BatchContext::cdngCodecOffset();
    const QString receipt = BatchContext::receiptPath();
    const QString ffmpeg = BatchContext::renderedVideoFfmpegExecutable();
    const BatchRenderedVideoRenderSettings renderSettings = BatchContext::renderedVideoRenderSettings();
    const BatchExportFormatRequest request = BatchContext::exportFormatRequest();

    explicit BatchCliScope(const QString &logPath)
    {
        s_events.clear();
        BatchProgressJson::resetForTests();
        BatchContext::setJob(BatchJob());
        BatchContext::setBatchMode(true);
        BatchContext::setSkipErrors(false);
        BatchContext::setResumeEnabled(false);
        BatchContext::setVerbose(false);
        BatchContext::setUseDefaultReceipt(false);
        BatchContext::setDebayerAdvisorApply(false);
        BatchContext::setMaxFrames(0);
        BatchContext::setReceiptPath(QString());
        BatchContext::setRenderedVideoRenderSettings(BatchRenderedVideoRenderSettings());
        BatchContext::setExportFormatRequest(BatchExportFormatRequest());
        if( !logPath.isEmpty() ) BatchLogger::init(logPath);
    }
    ~BatchCliScope()
    {
        BatchLogger::setProgressSink(nullptr, nullptr);
        BatchLogger::shutdown();
        BatchContext::setJob(BatchJob());
        BatchContext::setBatchMode(batchMode);
        BatchContext::setSkipErrors(skipErrors);
        BatchContext::setResumeEnabled(resume);
        BatchContext::setVerbose(verbose);
        BatchContext::setUseDefaultReceipt(useDefault);
        BatchContext::setDebayerAdvisorApply(debayerAdvisorApply);
        BatchContext::setMaxFrames(maxFrames);
        BatchContext::setCdngCodecOffset(cdngCodecOffset);
        BatchContext::setReceiptPath(receipt);
        BatchContext::setRenderedVideoFfmpegExecutable(ffmpeg);
        BatchContext::setRenderedVideoRenderSettings(renderSettings);
        BatchContext::setExportFormatRequest(request);
        BatchProgressJson::resetForTests();
    }
};

QString readText(const QString &path)
{
    QFile f(path);
    if( !f.open(QIODevice::ReadOnly) ) return QString();
    return QString::fromUtf8(f.readAll());
}

QStringList linesStartingWith(const QString &text, const QString &prefix)
{
    QStringList hits;
    for( const QString &line : text.split(QLatin1Char('\n')) )
        if( line.startsWith(prefix) ) hits << line;
    return hits;
}

int partialFilesUnder(const QString &root)
{
    int n = 0;
    QDirIterator it(root, QStringList() << QStringLiteral("*.partial"), QDir::Files | QDir::Hidden, QDirIterator::Subdirectories);
    while( it.hasNext() ) { it.next(); ++n; }
    return n;
}

QString writeGarbageClip(const QTemporaryDir &dir, const QString &name)
{
    const QString path = QDir(dir.path()).filePath(name);
    QFile f(path);
    if( !f.open(QIODevice::WriteOnly) ) return QString();
    for( int i = 0; i < 64; ++i ) f.write("this is not an MLV clip, only its suffix says so\n");
    return path;
}

void useRenderedH264(const QString &anyExistingFile)
{
    BatchExportFormatRequest request;
    request.format = BatchExportFormat::RenderedVideo;
    request.renderedCodec = BatchRenderedVideoCodec::H264;
    request.renderedContainer = BatchRenderedVideoContainer::Mp4;
    BatchContext::setExportFormatRequest(request);
    /* the ffmpeg plan has to pass preflight; the clip fails to open before ffmpeg would ever start */
    BatchContext::setRenderedVideoFfmpegExecutable(anyExistingFile);
}

QString tinyClip() { return repo_file_path(QStringLiteral("tests/fixtures/clips/tiny_dual_iso.mlv")); }
QString tinyReceipt() { return repo_file_path(QStringLiteral("tests/fixtures/receipts/tiny_dual_iso_preview.marxml")); }

QByteArray writeSyntheticIdentityCurvClipBytes()
{
    const uint16_t w = 8;
    const uint16_t h = 8;
    const int32_t bpp = 14;
    const int packedBytes = (w * h * bpp) / 8;

    mlv_file_hdr_t mlvi;
    std::memset(&mlvi, 0, sizeof mlvi);
    std::memcpy(mlvi.fileMagic, "MLVI", 4);
    mlvi.blockSize = static_cast<uint32_t>(sizeof mlvi);
    std::memcpy(mlvi.versionString, "v2.0", 4);
    mlvi.fileCount = 1;
    mlvi.videoClass = MLV_VIDEO_CLASS_RAW;
    mlvi.videoFrameCount = 2;
    mlvi.sourceFpsNom = 25000;
    mlvi.sourceFpsDenom = 1000;

    mlv_rawi_hdr_t rawi;
    std::memset(&rawi, 0, sizeof rawi);
    std::memcpy(rawi.blockType, "RAWI", 4);
    rawi.blockSize = static_cast<uint32_t>(sizeof rawi);
    rawi.timestamp = 1000;
    rawi.xRes = w;
    rawi.yRes = h;
    rawi.raw_info.api_version = 1;
    rawi.raw_info.width = w;
    rawi.raw_info.height = h;
    rawi.raw_info.pitch = (w * bpp) / 8;
    rawi.raw_info.frame_size = static_cast<int32_t>(packedBytes);
    rawi.raw_info.bits_per_pixel = bpp;
    rawi.raw_info.black_level = 512;
    rawi.raw_info.white_level = 15000;
    rawi.raw_info.active_area.y2 = h;
    rawi.raw_info.active_area.x2 = w;
    rawi.raw_info.cfa_pattern = 0x02010100;
    rawi.raw_info.calibration_illuminant1 = 21;

    mlv_curv_hdr_t curv;
    std::memset(&curv, 0, sizeof curv);
    std::memcpy(curv.blockType, "CURV", 4);
    curv.blockSize = static_cast<uint32_t>(sizeof curv + MLV_LINEARISE_LUT_ENTRIES * sizeof(uint16_t));
    curv.timestamp = 1500;
    std::vector<uint16_t> lut(MLV_LINEARISE_LUT_ENTRIES);
    for( uint32_t i = 0; i < MLV_LINEARISE_LUT_ENTRIES; ++i ) lut[i] = static_cast<uint16_t>(i);

    QByteArray bytes;
    bytes.append(reinterpret_cast<const char *>(&mlvi), sizeof mlvi);
    bytes.append(reinterpret_cast<const char *>(&rawi), sizeof rawi);
    bytes.append(reinterpret_cast<const char *>(&curv), sizeof curv);
    bytes.append(reinterpret_cast<const char *>(lut.data()), static_cast<int>(lut.size() * sizeof(uint16_t)));

    for( uint32_t frame = 0; frame < 2; ++frame )
    {
        mlv_vidf_hdr_t vidf;
        std::memset(&vidf, 0, sizeof vidf);
        std::memcpy(vidf.blockType, "VIDF", 4);
        vidf.blockSize = static_cast<uint32_t>(sizeof vidf + packedBytes);
        vidf.timestamp = 2000 + frame * 1000u;
        vidf.frameNumber = frame;
        bytes.append(reinterpret_cast<const char *>(&vidf), sizeof vidf);
        bytes.append(QByteArray(packedBytes, '\x00'));
    }
    return bytes;
}

} // namespace

/* r8b A2 (F1): a single-clip rendered JOB whose clip cannot be exported says FAIL for it, exactly once, with
 * exported=0, so a progress consumer drops the credit of a clip that published nothing. */
TEST(BatchRunnerCli, ARenderedJobClipThatFailsAloneReportsFail)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString clip = writeGarbageClip(dir, QStringLiteral("bad.mlv"));
    ASSERT_TRUE(!clip.isEmpty());
    const QString out = QDir(dir.path()).filePath(QStringLiteral("out"));
    ASSERT_TRUE(QDir().mkpath(out));
    const QString logPath = QDir(dir.path()).filePath(QStringLiteral("run.log"));
    int exitCode = 0;
    {
        BatchCliScope scope(logPath);
        BatchLogger::setProgressSink(&captureEvents, &captureRecord);
        useRenderedH264(clip);
        BatchJob job;
        BatchJobClip jobClip;
        jobClip.path = clip;
        job.clips << jobClip;
        job.outputPath = out;
        job.exportFormat = QStringLiteral("h264");
        job.loaded = true;
        BatchContext::setJob(job);
        exitCode = BatchRunner::run(clip, out);
    }
    ASSERT_TRUE(exitCode != 0);
    const QStringList fails = linesStartingWith(readText(logPath), QStringLiteral("[BATCH] FAIL "));
    ASSERT_EQ(1, fails.size());
    ASSERT_TRUE(fails.first().startsWith(QStringLiteral("[BATCH] FAIL bad error=")));
    ASSERT_TRUE(fails.first().contains(QStringLiteral(" exported=0 ")));
    int failEvents = 0;
    for( const QJsonObject &o : s_events )
    {
        if( o.value(QStringLiteral("event")).toString() != QStringLiteral("fail") ) continue;
        ++failEvents;
        ASSERT_EQ(std::string("bad"), o.value(QStringLiteral("clip")).toString().toStdString());
        ASSERT_EQ(0, o.value(QStringLiteral("exported")).toInt(-1));
    }
    ASSERT_EQ(1, failEvents);
}

/* r8b A2 (F1), behaviour that must not change: the plain CLI single-clip rendered run (no job, no --progress-json)
 * prints no FAIL line, ends with master's COMPLETE line and keeps master's exit code (3, the clip is unreadable). */
TEST(BatchRunnerCli, APlainSingleClipRenderedFailureKeepsItsLog)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString clip = writeGarbageClip(dir, QStringLiteral("bad.mlv"));
    ASSERT_TRUE(!clip.isEmpty());
    const QString out = QDir(dir.path()).filePath(QStringLiteral("out"));
    ASSERT_TRUE(QDir().mkpath(out));
    const QString logPath = QDir(dir.path()).filePath(QStringLiteral("run.log"));
    int exitCode = 0;
    {
        BatchCliScope scope(logPath);
        useRenderedH264(clip);
        exitCode = BatchRunner::run(clip, out);
    }
    ASSERT_EQ(3, exitCode);
    const QString text = readText(logPath);
    ASSERT_EQ(0, linesStartingWith(text, QStringLiteral("[BATCH] FAIL ")).size());
    const QStringList complete = linesStartingWith(text, QStringLiteral("[BATCH] COMPLETE "));
    ASSERT_EQ(1, complete.size());
    ASSERT_TRUE(complete.first().startsWith(QStringLiteral("[BATCH] COMPLETE files=1 succeeded=0 failed=1 total_elapsed=")));
}

/* DEBAYER-ADVISOR-1 r13 (sol r7 B3): every rendered clip gets exactly one [BATCH] DEBAYER_ADVISOR record, also when it
 * fails before the advice runs: status=not-reached, nothing recommended, nothing applied, the receipt's debayer named as
 * used. Two early exits: (1) a job clip the runner refuses before the exporter (an extensionless synthetic file, so it is
 * not a readable clip: exit 3), and (2) a receipt cut-in past the clip's end, refused inside the exporter before the
 * advice (exit 4). Both were counted as not_analysed=1 in the summary with no record naming the clip. */
TEST(BatchRunnerCli, ARenderedClipThatFailsBeforeTheAdviceStillGetsItsAdvisorRecord)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString notAClip = QDir(dir.path()).filePath(QStringLiteral("notaclip"));
    {
        QFile f(notAClip);
        ASSERT_TRUE(f.open(QIODevice::WriteOnly));
        f.write("not a clip\n");
    }
    QString receiptText = readText(tinyReceipt());
    ASSERT_EQ(1, receiptText.count(QStringLiteral("<cutIn>1</cutIn>")));
    receiptText.replace(QStringLiteral("<cutIn>1</cutIn>"), QStringLiteral("<cutIn>9</cutIn>"));
    const QString pastEnd = QDir(dir.path()).filePath(QStringLiteral("past-end.marxml"));
    {
        QFile f(pastEnd);
        ASSERT_TRUE(f.open(QIODevice::WriteOnly));
        f.write(receiptText.toUtf8());
    }
    const QString out = QDir(dir.path()).filePath(QStringLiteral("out"));
    ASSERT_TRUE(QDir().mkpath(out));
    const QString jobLog = QDir(dir.path()).filePath(QStringLiteral("job.log"));
    const QString cutLog = QDir(dir.path()).filePath(QStringLiteral("cut.log"));
    int jobExit = 0;
    int cutExit = 0;
    {
        BatchCliScope scope(jobLog);
        useRenderedH264(tinyClip());
        BatchJob job;
        BatchJobClip jobClip;
        jobClip.path = notAClip;
        job.clips << jobClip;
        job.outputPath = out;
        job.exportFormat = QStringLiteral("h264");
        job.loaded = true;
        BatchContext::setJob(job);
        jobExit = BatchRunner::run(notAClip, out);
    }
    {
        BatchCliScope scope(cutLog);
        useRenderedH264(tinyClip());
        BatchContext::setReceiptPath(pastEnd);
        cutExit = BatchRunner::run(tinyClip(), out);
    }
    ASSERT_EQ(3, jobExit);
    ASSERT_EQ(4, cutExit);
    struct Case { QString log; QString clip; };
    const Case cases[] = { { jobLog, QStringLiteral("notaclip") }, { cutLog, QFileInfo(tinyClip()).completeBaseName() } };
    for( const Case &c : cases )
    {
        const QString text = readText(c.log);
        const QStringList records = linesStartingWith(text, QStringLiteral("[BATCH] DEBAYER_ADVISOR "));
        ASSERT_EQ(1, records.size());
        ASSERT_TRUE(records.first().startsWith(QStringLiteral("[BATCH] DEBAYER_ADVISOR ") + c.clip
                                               + QStringLiteral(" status=not-reached ")));
        ASSERT_TRUE(records.first().contains(QStringLiteral(" recommended=none confidence=none reason=none mismatch=0 ")));
        ASSERT_TRUE(records.first().contains(QStringLiteral(" frames=0 ")));
        ASSERT_TRUE(records.first().contains(QStringLiteral(" applied=0 used=")));
        ASSERT_TRUE(records.first().trimmed().endsWith(QStringLiteral(" used_source=receipt"))); /* the log may end lines with CRLF */
        const QStringList summary = linesStartingWith(text, QStringLiteral("[BATCH] DEBAYER_ADVISOR_SUMMARY "));
        ASSERT_EQ(1, summary.size());
        ASSERT_TRUE(summary.first().startsWith(
            QStringLiteral("[BATCH] DEBAYER_ADVISOR_SUMMARY analysed=0 mismatched=0 applied=0 not_analysed=1 ")));
    }
}

/* DEBAYER-ADVISOR-1 r15 (sol r14 B1): a plain single-clip rendered export refused at preflight or missing ffmpeg
 * still counts not_analysed=1 and emits the batch advisor summary while keeping exit 2 and no FAIL line. */
TEST(BatchRunnerCli, APlainSingleClipRenderedPreflightRefusalStillEmitsAdvisorSummary)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString out = QDir(dir.path()).filePath(QStringLiteral("out"));
    ASSERT_TRUE(QDir().mkpath(out));
    const QString missingFfmpeg = QDir(dir.path()).filePath(QStringLiteral("missing/ffmpeg.exe"));

    const QString ffmpegLog = QDir(dir.path()).filePath(QStringLiteral("missing-ffmpeg.log"));
    const QString preflightLog = QDir(dir.path()).filePath(QStringLiteral("preflight.log"));
    int ffmpegExit = 0;
    int preflightExit = 0;
    {
        BatchCliScope scope(ffmpegLog);
        useRenderedH264(missingFfmpeg);
        ffmpegExit = BatchRunner::run(tinyClip(), out);
    }
    {
        BatchCliScope scope(preflightLog);
        useRenderedH264(tinyClip());
        /* Invalid explicit resize passes the run-level plan (BatchRunner.cpp:1550) and fails basePlan.preflightReady. */
        BatchContext::setRenderedVideoRenderSettings(
            batchRenderedVideoRenderSettingsFromExplicitResize(true, -1, 0, false));
        preflightExit = BatchRunner::run(tinyClip(), out);
    }
    ASSERT_EQ(2, ffmpegExit);
    ASSERT_EQ(2, preflightExit);
    const QString clipName = QFileInfo(tinyClip()).completeBaseName();
    for( const QString &logPath : { ffmpegLog, preflightLog } )
    {
        const QString text = readText(logPath);
        ASSERT_EQ(0, linesStartingWith(text, QStringLiteral("[BATCH] FAIL ")).size());
        const QStringList records = linesStartingWith(text, QStringLiteral("[BATCH] DEBAYER_ADVISOR "));
        ASSERT_EQ(1, records.size());
        ASSERT_TRUE(records.first().startsWith(QStringLiteral("[BATCH] DEBAYER_ADVISOR ") + clipName
                                               + QStringLiteral(" status=not-reached ")));
        const QStringList summary = linesStartingWith(text, QStringLiteral("[BATCH] DEBAYER_ADVISOR_SUMMARY "));
        ASSERT_EQ(1, summary.size());
        ASSERT_TRUE(summary.first().startsWith(
            QStringLiteral("[BATCH] DEBAYER_ADVISOR_SUMMARY analysed=0 mismatched=0 applied=0 not_analysed=1 ")));
        const QStringList complete = linesStartingWith(text, QStringLiteral("[BATCH] COMPLETE "));
        ASSERT_EQ(1, complete.size());
        ASSERT_TRUE(complete.first().startsWith(QStringLiteral("[BATCH] COMPLETE files=1 succeeded=0 failed=1 ")));
    }
}

/* DEBAYER-ADVISOR-1 r15 (sol r14 B2): an opened two-frame clip with an identity CURV table and an invalid cut-in
 * still logs confidence=low reason=curv-domain applied=0 on its status=not-reached record. */
TEST(BatchRunnerCli, AnOpenedCurvClipWithInvalidCutKeepsLowCurvDomainVerdict)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString curvClip = QDir(dir.path()).filePath(QStringLiteral("curv_two_frame.mlv"));
    {
        QFile f(curvClip);
        ASSERT_TRUE(f.open(QIODevice::WriteOnly));
        const QByteArray bytes = writeSyntheticIdentityCurvClipBytes();
        ASSERT_EQ(bytes.size(), f.write(bytes));
    }
    QString receiptText = readText(tinyReceipt());
    ASSERT_EQ(1, receiptText.count(QStringLiteral("<cutIn>1</cutIn>")));
    receiptText.replace(QStringLiteral("<cutIn>1</cutIn>"), QStringLiteral("<cutIn>9</cutIn>"));
    const QString pastEnd = QDir(dir.path()).filePath(QStringLiteral("past-end.marxml"));
    {
        QFile f(pastEnd);
        ASSERT_TRUE(f.open(QIODevice::WriteOnly));
        f.write(receiptText.toUtf8());
    }
    const QString out = QDir(dir.path()).filePath(QStringLiteral("out"));
    ASSERT_TRUE(QDir().mkpath(out));
    const QString logPath = QDir(dir.path()).filePath(QStringLiteral("curv-cut.log"));
    int exitCode = 0;
    {
        BatchCliScope scope(logPath);
        useRenderedH264(tinyClip());
        BatchContext::setReceiptPath(pastEnd);
        BatchContext::setDebayerAdvisorApply(true);
        exitCode = BatchRunner::run(curvClip, out);
    }
    ASSERT_EQ(4, exitCode);
    const QString text = readText(logPath);
    const QStringList records = linesStartingWith(text, QStringLiteral("[BATCH] DEBAYER_ADVISOR "));
    ASSERT_EQ(1, records.size());
    ASSERT_TRUE(records.first().startsWith(QStringLiteral("[BATCH] DEBAYER_ADVISOR curv_two_frame status=not-reached ")));
    ASSERT_TRUE(records.first().contains(QStringLiteral(" recommended=none confidence=low reason=curv-domain ")));
    ASSERT_TRUE(records.first().contains(QStringLiteral(" applied=0 ")));
    const QStringList summary = linesStartingWith(text, QStringLiteral("[BATCH] DEBAYER_ADVISOR_SUMMARY "));
    ASSERT_EQ(1, summary.size());
    ASSERT_TRUE(summary.first().startsWith(
        QStringLiteral("[BATCH] DEBAYER_ADVISOR_SUMMARY analysed=0 mismatched=0 applied=0 not_analysed=1 ")));
}

/* adversary 86382f40 A2: a partial that cannot be reserved (an I/O failure; here the output's folder is a regular file,
 * on POSIX a read-only folder does the same) is a runtime export failure: exit 4, the class the base's ffmpeg failure
 * had, never the usage class 2. */
TEST(BatchRunnerCli, APartialThatCannotBeReservedIsAnExportFailure)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString blocker = QDir(dir.path()).filePath(QStringLiteral("blocker"));
    {
        QFile f(blocker);
        ASSERT_TRUE(f.open(QIODevice::WriteOnly));
    }
    const QString out = QDir(blocker).filePath(QStringLiteral("out.mp4"));
    int exitCode = 0;
    {
        BatchCliScope scope{QString()};
        BatchContext::setMaxFrames(1);
        useRenderedH264(tinyClip());
        exitCode = BatchRunner::run(tinyClip(), out);
    }
    ASSERT_EQ(4, exitCode);
    ASSERT_TRUE(QFileInfo(blocker).isFile());
}

/* adversary 86382f40 A1: a CDNG clip's FAIL error text can carry a path in a form nobody registered (the open error
 * names the ABSOLUTE clip path; a job may give the clip relatively). A line break in that text never splits the FAIL
 * record or forges another: every generated placement of a forged COMPLETE record (start, middle, end; LF or CRLF)
 * yields exactly one event, a fail (or the typed framing-ambiguous refusal), and never a complete event. */
TEST(BatchRunnerCli, AFailErrorWithALineBreakNeverForgesARecord)
{
    const QString forged = QStringLiteral("[BATCH] COMPLETE files=9 succeeded=9 failed=0 total_elapsed=0");
    const QStringList breaks = { QStringLiteral("\n"), QStringLiteral("\r\n") };
    int variant = 0;
    for( const QString &br : breaks )
    {
        const QStringList errors = {
            QStringLiteral("Cannot open MLV:  /tmp/review/bad%1%2%1z%3").arg(br, forged).arg(variant),
            QStringLiteral("Cannot open MLV:  /tmp/review/bad%1%2 %3").arg(br, forged).arg(variant),
            QStringLiteral("%1%2Cannot open MLV:  /tmp/review/bad%3").arg(forged, br).arg(variant),
            QStringLiteral("x%1%2%1%2%1y%3").arg(br, forged).arg(variant),
        };
        for( const QString &error : errors )
        {
            ++variant;
            BatchCliScope scope{QString()};
            BatchLogger::setProgressSink(&captureEvents, &captureRecord);
            BatchProgressJson::setCurrentClip(QStringLiteral("safe"));
            ProcessResult res;
            res.success = false;
            res.errorMessage = error;
            BatchRunner::logClipFailure(QStringLiteral("safe"), res);
            int complete = 0;
            int fail = 0;
            for( const QJsonObject &o : s_events )
            {
                const QString event = o.value(QStringLiteral("event")).toString();
                if( event == QStringLiteral("complete") ) ++complete;
                if( event == QStringLiteral("fail") || event == QStringLiteral("framing-ambiguous") ) ++fail;
            }
            ASSERT_EQ(0, complete);
            ASSERT_EQ(1, fail);
            ASSERT_EQ(1, (int)s_events.size());
        }
    }
}

#ifdef Q_OS_UNIX
/* adversary 86382f40 A1, the json's input end to end: a job clip named with line feeds and given by a path that is not
 * clean (QFileInfo makes it absolute and clean, a form the job never named) fails to open; its FAIL record names that
 * absolute path and must not forge a COMPLETE files=9. The name's suffix comes from tinyClip(). */
TEST(BatchRunnerCli, AJobClipGivenByAnUncleanPathNeverForgesARecord)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString name = QStringLiteral("bad\n[BATCH] COMPLETE files=9 succeeded=9 failed=0 total_elapsed=0\nz.")
                       + QFileInfo(tinyClip()).suffix();
    ASSERT_TRUE(!writeGarbageClip(dir, name).isEmpty());
    ASSERT_TRUE(QDir().mkpath(QDir(dir.path()).filePath(QStringLiteral("sub"))));
    const QString unclean = dir.path() + QStringLiteral("/sub/../") + name;
    const QString out = QDir(dir.path()).filePath(QStringLiteral("out"));
    {
        BatchCliScope scope{QString()};
        BatchLogger::setProgressSink(&captureEvents, &captureRecord);
        BatchContext::setMaxFrames(1);
        BatchContext::setReceiptPath(tinyReceipt());
        BatchJob job;
        BatchJobClip jobClip;
        jobClip.path = unclean;
        jobClip.outputName = QStringLiteral("safe");
        job.clips << jobClip;
        job.outputPath = out;
        job.receiptPath = tinyReceipt();
        job.loaded = true;
        BatchContext::setJob(job);
        ASSERT_TRUE(BatchRunner::run(unclean, out) != 0);
    }
    int complete = 0;
    for( const QJsonObject &o : s_events )
        if( o.value(QStringLiteral("event")).toString() == QStringLiteral("complete") )
        {
            ++complete;
            ASSERT_EQ(1, o.value(QStringLiteral("files")).toInt(-1));
        }
    ASSERT_EQ(1, complete);
}
#endif

/* adversary 86382f40 A4: publishing a rendered output never removes the existing final first. A publish that cannot
 * happen (its partial is gone) leaves the old final whole; one that can replaces it in one step. */
TEST(BatchRunnerCli, APublishThatFailsKeepsTheExistingFinal)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString finalPath = QDir(dir.path()).filePath(QStringLiteral("a.mp4"));
    const QString partialPath = QDir(dir.path()).filePath(QStringLiteral("a.mlvapp-partial-4242-1.mp4"));
    {
        QFile f(finalPath);
        ASSERT_TRUE(f.open(QIODevice::WriteOnly));
        f.write("good");
    }
    ASSERT_TRUE(!BatchRunner::publishRenderedOutput(partialPath, finalPath));
    ASSERT_EQ(std::string("good"), readText(finalPath).toStdString());
    {
        QFile f(partialPath);
        ASSERT_TRUE(f.open(QIODevice::WriteOnly));
        f.write("newer");
    }
    ASSERT_TRUE(BatchRunner::publishRenderedOutput(partialPath, finalPath));
    ASSERT_EQ(std::string("newer"), readText(finalPath).toStdString());
    ASSERT_TRUE(!QFileInfo::exists(partialPath));
}

/* Behaviour that must not change: the plain CDNG CLI keeps exit codes 0 (exported), 3 (missing input), 5 (missing
 * --receipt) and 2 (invalid --job file, through the same expansion main.cpp runs), and leaves no *.partial. */
TEST(BatchRunnerCli, APlainCdngRunKeepsItsExitCodesAndLeavesNoPartial)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString out = QDir(dir.path()).filePath(QStringLiteral("out"));
    {
        BatchCliScope scope{QString()};
        BatchContext::setMaxFrames(2);
        BatchContext::setReceiptPath(tinyReceipt());
        ASSERT_EQ(0, BatchRunner::run(tinyClip(), out));
        ASSERT_EQ(3, BatchRunner::run(QDir(dir.path()).filePath(QStringLiteral("missing.mlv")), out));
        BatchContext::setReceiptPath(QDir(dir.path()).filePath(QStringLiteral("missing.marxml")));
        ASSERT_EQ(5, BatchRunner::run(tinyClip(), out));

        const QString jobPath = QDir(dir.path()).filePath(QStringLiteral("job.json"));
        QFile job(jobPath);
        ASSERT_TRUE(job.open(QIODevice::WriteOnly));
        job.write("{ \"schema\": \"mlvapp.batch-job/1\", \"clips\": ");
        job.close();
        QStringList args = { QStringLiteral("MLVApp"), QStringLiteral("--batch"), QStringLiteral("--job"), jobPath };
        ASSERT_EQ(2, BatchRunner::expandJobArguments(&args));
        ASSERT_TRUE(!BatchContext::hasJob());
        QStringList noJob = { QStringLiteral("MLVApp"), QStringLiteral("--batch"), QStringLiteral("--input"), tinyClip() };
        ASSERT_EQ(0, BatchRunner::expandJobArguments(&noJob));
        ASSERT_EQ(4, noJob.size());
    }
    const QStringList dngs = QDir(QDir(out).filePath(QStringLiteral("tiny_dual_iso")))
        .entryList(QStringList() << QStringLiteral("*.dng"), QDir::Files);
    ASSERT_TRUE(dngs.size() >= 1 && dngs.size() <= 2);
    ASSERT_EQ(0, partialFilesUnder(dir.path()));
}

/* Behaviour that must not change: partial-then-rename writes the same DNG bytes run after run. */
TEST(BatchRunnerCli, TwoRunsWriteIdenticalDngBytes)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString a = QDir(dir.path()).filePath(QStringLiteral("a"));
    const QString b = QDir(dir.path()).filePath(QStringLiteral("b"));
    {
        BatchCliScope scope{QString()};
        BatchContext::setMaxFrames(3);
        BatchContext::setReceiptPath(tinyReceipt());
        ASSERT_EQ(0, BatchRunner::run(tinyClip(), a));
        ASSERT_EQ(0, BatchRunner::run(tinyClip(), b));
    }
    const QDir da(QDir(a).filePath(QStringLiteral("tiny_dual_iso")));
    const QDir db(QDir(b).filePath(QStringLiteral("tiny_dual_iso")));
    const QStringList names = da.entryList(QStringList() << QStringLiteral("*.dng"), QDir::Files, QDir::Name);
    ASSERT_TRUE(names.size() >= 1 && names.size() <= 3);
    ASSERT_TRUE(names == db.entryList(QStringList() << QStringLiteral("*.dng"), QDir::Files, QDir::Name));
    for( const QString &name : names )
    {
        QFile fa(da.filePath(name));
        QFile fb(db.filePath(name));
        ASSERT_TRUE(fa.open(QIODevice::ReadOnly) && fb.open(QIODevice::ReadOnly));
        const QByteArray ba = fa.readAll();
        ASSERT_TRUE(ba.size() > 0);
        ASSERT_TRUE(ba == fb.readAll());
    }
    ASSERT_EQ(0, partialFilesUnder(dir.path()));
}

namespace {
/* The fixture receipt with one text field replaced; false when the field is not in the fixture. */
bool writeReceiptWith(const QString &path, const QString &element, const QString &value)
{
    QString xml = readText(tinyReceipt());
    const QString open = QStringLiteral("<%1>").arg(element);
    const QString close = QStringLiteral("</%1>").arg(element);
    const int from = xml.indexOf(open);
    const int to = xml.indexOf(close, from);
    if( from < 0 || to < 0 ) return false;
    xml.replace(from + open.size(), to - from - open.size(), value);
    QFile f(path);
    if( !f.open(QIODevice::WriteOnly) ) return false;
    f.write(xml.toUtf8());
    return true;
}

int forgedCompleteEvents(int *completeEvents)
{
    int forged = 0;
    *completeEvents = 0;
    for( const QJsonObject &o : s_events )
    {
        if( o.value(QStringLiteral("event")).toString() != QStringLiteral("complete") ) continue;
        ++*completeEvents;
        if( o.value(QStringLiteral("files")).toInt() == 9 ) ++forged;
    }
    return forged;
}
}

/* Fable r1 H1, runner side (F5): a receipt- or path-derived string the runner prints can hold a line break. Every
 * such string is registered with BatchProgressJson::setKnownStrings before it is printed, so "\n[BATCH] COMPLETE
 * files=9" inside it never becomes an event of its own. On Windows the text comes from the receipt (its dark-frame
 * file name, printed by the receipt summary); on POSIX the clip receipt's PATH carries it too. */
TEST(BatchRunnerCli, AReceiptPathWithALineBreakNeverForgesAnEvent)
{
    const QString forgery = QStringLiteral("\n[BATCH] COMPLETE files=9");
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString receiptPath = QDir(dir.path()).filePath(QStringLiteral("forged.marxml"));
    ASSERT_TRUE(writeReceiptWith(receiptPath, QStringLiteral("darkFrameFileName"),
                                 QStringLiteral("No file selected") + forgery));
    const QString out = QDir(dir.path()).filePath(QStringLiteral("out"));
    {
        BatchCliScope scope{QString()};
        BatchLogger::setProgressSink(&captureEvents, &captureRecord);
        BatchContext::setMaxFrames(1);
        BatchContext::setReceiptPath(receiptPath);
        BatchJob job;
        BatchJobClip jobClip;
        jobClip.path = tinyClip();
        job.clips << jobClip;
        job.outputPath = out;
        job.receiptPath = receiptPath;
        job.loaded = true;
        BatchContext::setJob(job);
        ASSERT_EQ(0, BatchRunner::run(tinyClip(), out));
    }
    int completeEvents = 0;
    ASSERT_EQ(0, forgedCompleteEvents(&completeEvents));
    ASSERT_EQ(1, completeEvents);

#ifdef Q_OS_UNIX
    /* the clip receipt's own path holds the forgery (a legal POSIX file name) */
    const QString clipReceipt = QDir(dir.path()).filePath(QStringLiteral("r") + forgery + QStringLiteral(".marxml"));
    ASSERT_TRUE(QFile::copy(tinyReceipt(), clipReceipt));
    const QString out2 = QDir(dir.path()).filePath(QStringLiteral("out2"));
    {
        BatchCliScope scope{QString()};
        BatchLogger::setProgressSink(&captureEvents, &captureRecord);
        BatchContext::setMaxFrames(1);
        BatchJob job;
        BatchJobClip jobClip;
        jobClip.path = tinyClip();
        jobClip.receiptPath = clipReceipt;
        job.clips << jobClip;
        job.outputPath = out2;
        job.loaded = true;
        BatchContext::setJob(job);
        ASSERT_EQ(0, BatchRunner::run(tinyClip(), out2));
    }
    ASSERT_EQ(0, forgedCompleteEvents(&completeEvents));
    ASSERT_EQ(1, completeEvents);
#endif
}

namespace {
BatchJob jobOf(const QStringList &clips, const QString &out, const QString &receipt)
{
    BatchJob job;
    for( const QString &path : clips )
    {
        BatchJobClip clip;
        clip.path = path;
        job.clips << clip;
    }
    job.outputPath = out;
    job.receiptPath = receipt;
    job.loaded = true;
    return job;
}

int partialMarkersUnder(const QString &root)
{
    int n = 0;
    QDirIterator it(root, QDir::Files | QDir::Hidden, QDirIterator::Subdirectories);
    while( it.hasNext() )
    {
        it.next();
        if( it.fileName().contains(QStringLiteral("mlvapp-partial")) || it.fileName().endsWith(QStringLiteral(".partial")) ) ++n;
    }
    return n;
}

/* A job clip that is not a readable MLV file: it does not exist (run() refuses a missing clip and a clip without
 * the MLV suffix through the same test). */
QString absentJobClip(const QTemporaryDir &dir) { return QDir(dir.path()).filePath(QStringLiteral("missing.clip")); }
}

/* adversary b8c1326a A2 (CDNG job): a job clip that is missing fails ALONE, in its place, with its own FAIL record;
 * with --skip-errors the other clips export and the run ends COMPLETE files=2 succeeded=1 failed=1, exit 1. Without
 * --skip-errors the run stops at the missing clip with exit 3, as before. */
TEST(BatchRunnerCli, AMissingCdngJobClipFailsAloneAndTheRestExport)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString missing = absentJobClip(dir);
    const QString out = QDir(dir.path()).filePath(QStringLiteral("out"));
    const QString logPath = QDir(dir.path()).filePath(QStringLiteral("run.log"));
    int exitCode = 0;
    {
        BatchCliScope scope(logPath);
        BatchLogger::setProgressSink(&captureEvents, &captureRecord);
        BatchContext::setSkipErrors(true);
        BatchContext::setMaxFrames(1);
        BatchContext::setReceiptPath(tinyReceipt());
        BatchContext::setJob(jobOf(QStringList() << tinyClip() << missing, out, tinyReceipt()));
        exitCode = BatchRunner::run(tinyClip(), out);
    }
    ASSERT_EQ(1, exitCode);
    const QString text = readText(logPath);
    ASSERT_EQ(1, linesStartingWith(text, QStringLiteral("[BATCH] DONE tiny_dual_iso ")).size());
    ASSERT_EQ(1, linesStartingWith(text, QStringLiteral("[BATCH] FAIL missing ")).size());
    const QStringList complete = linesStartingWith(text, QStringLiteral("[BATCH] COMPLETE "));
    ASSERT_EQ(1, complete.size());
    ASSERT_TRUE(complete.first().startsWith(QStringLiteral("[BATCH] COMPLETE files=2 succeeded=1 failed=1 ")));
    int failEvents = 0;
    for( const QJsonObject &o : s_events )
        if( o.value(QStringLiteral("event")).toString() == QStringLiteral("fail")
            && o.value(QStringLiteral("clip")).toString() == QStringLiteral("missing") ) ++failEvents;
    ASSERT_EQ(1, failEvents);
    ASSERT_TRUE(QDir(QDir(out).filePath(QStringLiteral("tiny_dual_iso"))).entryList(
                    QStringList() << QStringLiteral("*.dng"), QDir::Files).size() >= 1);

    const QString out2 = QDir(dir.path()).filePath(QStringLiteral("out2"));
    const QString log2 = QDir(dir.path()).filePath(QStringLiteral("run2.log"));
    {
        BatchCliScope scope(log2);
        BatchContext::setMaxFrames(1);
        BatchContext::setReceiptPath(tinyReceipt());
        BatchContext::setJob(jobOf(QStringList() << missing << tinyClip(), out2, tinyReceipt()));
        exitCode = BatchRunner::run(missing, out2);
    }
    ASSERT_EQ(3, exitCode);
    const QString text2 = readText(log2);
    ASSERT_EQ(1, linesStartingWith(text2, QStringLiteral("[BATCH] FAIL missing ")).size());
    ASSERT_EQ(0, linesStartingWith(text2, QStringLiteral("[BATCH] DONE ")).size());
    ASSERT_TRUE(!QFileInfo(QDir(out2).filePath(QStringLiteral("tiny_dual_iso"))).exists());
}

namespace {
BatchJob jobWithClipReceipts(const QStringList &clips, const QStringList &clipReceipts, const QStringList &names,
                             const QString &out, const QString &jobReceipt)
{
    BatchJob job = jobOf(clips, out, jobReceipt);
    for( int i = 0; i < job.clips.size(); ++i )
    {
        job.clips[i].receiptPath = clipReceipts.value(i);
        job.clips[i].outputName = names.value(i);
    }
    return job;
}
}

/* INAPP-BATCH-SPLIT-B-RUNNER-1 r8 (adversary dea6e562 A4): a clip's own receipt wins over the job receipt, so a job
 * receipt that cannot be loaded (the --receipt the job expands to) fails only the clips that would use it. A clip with a
 * readable receipt of its own exports; a clip without one fails alone with the receipt class (5), and --skip-errors
 * decides whether the rest export. Before r8 the job receipt was loaded first and the whole run ended 5, nothing
 * exported. */
TEST(BatchRunnerCli, AClipsOwnReceiptWinsOverAJobReceiptThatCannotBeLoaded)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString missingReceipt = QDir(dir.path()).filePath(QStringLiteral("missing.marxml"));
    const QString out = QDir(dir.path()).filePath(QStringLiteral("out"));
    const QString logPath = QDir(dir.path()).filePath(QStringLiteral("run.log"));
    int exitCode = -1;
    {
        BatchCliScope scope(logPath);
        BatchContext::setMaxFrames(1);
        BatchContext::setReceiptPath(missingReceipt); /* what toBatchArguments expands the job receipt to */
        BatchContext::setJob(jobWithClipReceipts(QStringList() << tinyClip(), QStringList() << tinyReceipt(),
                                                 QStringList() << QStringLiteral("own"), out, missingReceipt));
        exitCode = BatchRunner::run(tinyClip(), out);
    }
    ASSERT_EQ(0, exitCode);
    const QString text = readText(logPath);
    ASSERT_EQ(1, linesStartingWith(text, QStringLiteral("[BATCH] RECEIPT source=clip path=")).size());
    ASSERT_EQ(1, linesStartingWith(text, QStringLiteral("[BATCH] DONE own ")).size());
    ASSERT_TRUE(QDir(QDir(out).filePath(QStringLiteral("own"))).entryList(
                    QStringList() << QStringLiteral("*.dng"), QDir::Files).size() >= 1);

    /* --skip-errors: the clip with its own receipt exports, the one that needs the missing job receipt fails alone */
    const QString out2 = QDir(dir.path()).filePath(QStringLiteral("out2"));
    const QString log2 = QDir(dir.path()).filePath(QStringLiteral("run2.log"));
    {
        BatchCliScope scope(log2);
        BatchContext::setSkipErrors(true);
        BatchContext::setMaxFrames(1);
        BatchContext::setReceiptPath(missingReceipt);
        BatchContext::setJob(jobWithClipReceipts(QStringList() << tinyClip() << tinyClip(),
                                                 QStringList() << QString() << tinyReceipt(),
                                                 QStringList() << QStringLiteral("needsjob") << QStringLiteral("own"),
                                                 out2, missingReceipt));
        exitCode = BatchRunner::run(tinyClip(), out2);
    }
    ASSERT_EQ(1, exitCode);
    const QString text2 = readText(log2);
    /* a clip whose job setup failed is reported by its file's base name (its job name is only taken once set up) */
    ASSERT_EQ(1, linesStartingWith(text2, QStringLiteral("[BATCH] FAIL tiny_dual_iso ")).size());
    ASSERT_EQ(1, linesStartingWith(text2, QStringLiteral("[BATCH] ERROR: Receipt file not found: ")).size());
    ASSERT_EQ(1, linesStartingWith(text2, QStringLiteral("[BATCH] DONE own ")).size());
    ASSERT_TRUE(!QFileInfo(QDir(out2).filePath(QStringLiteral("needsjob"))).exists());

    /* without --skip-errors the run stops at the clip that needs the missing job receipt, with the receipt class 5 */
    const QString out3 = QDir(dir.path()).filePath(QStringLiteral("out3"));
    {
        BatchCliScope scope{QString()};
        BatchContext::setMaxFrames(1);
        BatchContext::setReceiptPath(missingReceipt);
        BatchContext::setJob(jobWithClipReceipts(QStringList() << tinyClip() << tinyClip(),
                                                 QStringList() << QString() << tinyReceipt(),
                                                 QStringList() << QStringLiteral("needsjob") << QStringLiteral("own"),
                                                 out3, missingReceipt));
        exitCode = BatchRunner::run(tinyClip(), out3);
    }
    ASSERT_EQ(5, exitCode);
    ASSERT_TRUE(!QFileInfo(QDir(out3).filePath(QStringLiteral("own"))).exists());
}

namespace {
QStringList s_sinkLines;
void captureSinkLine(const QString &line) { s_sinkLines << line; }
}

/* INAPP-BATCH-SPLIT-B-RUNNER-1 r8 (adversary 1b65e7a6 A4): under --progress-json a rendered clip's cancellation record
 * (written to stderr) is an event, as typed errors and warnings are; other stderr prose is not. The warning that the log
 * file cannot be opened is printed by init, before main sets the sink, and reaches it once the sink is set. */
TEST(BatchRunnerCli, ACancellationRecordAndALogWarningReachTheProgressSink)
{
    s_sinkLines.clear();
    BatchLogger::setProgressSink(&captureSinkLine, &captureSinkLine);
    BatchLogger::err(QStringLiteral("[BATCH] RENDER_CANCELLED A frames=1/2 partial_removed=none\n"));
    BatchLogger::err(QStringLiteral("usage prose on stderr\n"));
    BatchLogger::setProgressSink(nullptr, nullptr);
    ASSERT_EQ(1, (int)s_sinkLines.size());
    ASSERT_TRUE(s_sinkLines.first().startsWith(QStringLiteral("[BATCH] RENDER_CANCELLED A frames=1/2 ")));

    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    s_sinkLines.clear();
    BatchLogger::init(dir.path()); /* a folder cannot be opened as the log file */
    BatchLogger::setProgressSink(&captureSinkLine, &captureSinkLine);
    BatchLogger::setProgressSink(nullptr, nullptr);
    BatchLogger::shutdown();
    ASSERT_EQ(1, (int)s_sinkLines.size());
    ASSERT_TRUE(s_sinkLines.first().startsWith(QStringLiteral("[BATCH] WARNING: Cannot open log file: ")));
}

namespace {
/* r9: one RENDER_CANCELLED record through err() and the progress sink; the oracle is the values it was printed from. */
QJsonObject cancellationEventOf(const QString &clip, bool knownClip, int frame, int total, const QString &partial)
{
    BatchCliScope scope{QString()};
    BatchLogger::setProgressSink(&captureEvents, &captureRecord);
    if( knownClip ) BatchProgressJson::setCurrentClip(clip);
    BatchLogger::err(QStringLiteral("[BATCH] RENDER_CANCELLED %1 frames=%2/%3 partial_removed=%4\n")
        .arg(clip, QString::number(frame), QString::number(total), partial));
    if( s_events.size() != 1 ) return QJsonObject{ { QStringLiteral("eventCount"), (double)s_events.size() } };
    return s_events.first();
}
}

/* INAPP-BATCH-SPLIT-B-RUNNER-1 r9 (adversary 646e6838 A2, card BATCHLOG-CONTROL-CHAR-1): a rendered clip's cancellation
 * record reaches the progress sink whole. A POSIX clip name may hold a line feed or a carriage return; the event names
 * that clip, whole, with its frame, total and partial_removed, whether or not the translator knows the clip, and a
 * forged record inside the name never becomes an event of its own. */
TEST(BatchRunnerCli, ACancellationRecordWithALineBreakInTheClipReachesTheSinkWhole)
{
    const QStringList clips = {
        QStringLiteral("A\nB"), QStringLiteral("A\rB"), QStringLiteral("A\r\nB"), QStringLiteral("A\n"),
        QStringLiteral("A\n[BATCH] COMPLETE files=9 succeeded=9 failed=0 total_elapsed=0\nz"),
        /* r10 (adversary 7a8cdc46 A1): an empty clip, the record of a job clip whose source base name is empty */
        QString(),
        /* r10 (adversary 30130349 A2): a clip that is, or ends with, a line break, so the record ends with the clip's
         * own text plus the logger's terminator; only the terminator goes */
        QStringLiteral("\n"), QStringLiteral("none\n") };
    for( const QString &clip : clips )
        for( const bool known : { true, false } )
            for( const QString &partial : { QStringLiteral("none"), QStringLiteral("/out/%1.mlvapp-partial.mp4").arg(clip) } )
            {
                const QJsonObject o = cancellationEventOf(clip, known, 1, 2, partial);
                ASSERT_EQ(std::string("render"), o.value(QStringLiteral("event")).toString().toStdString());
                ASSERT_EQ(std::string("cancelled"), o.value(QStringLiteral("stage")).toString().toStdString());
                ASSERT_EQ(clip.toStdString(), o.value(QStringLiteral("clip")).toString().toStdString());
                ASSERT_EQ(1, o.value(QStringLiteral("frame")).toInt(-1));
                ASSERT_EQ(2, o.value(QStringLiteral("total")).toInt(-1));
                ASSERT_EQ(partial.toStdString(), o.value(QStringLiteral("partial_removed")).toString().toStdString());
                ASSERT_TRUE(!o.contains(QStringLiteral("clipAmbiguous")));
            }
}

/* r9 (A2, FIX-ROUND-CLASS-SWEEP-1 item 4): generated clip names built from line breaks, spaces, the record's own field
 * text and the runner prefix, checked against the oracle they were printed from. Exactly one cancellation event comes
 * out; its counts are always exact; with the clip known it is exact; without it, the event is exact or says the
 * boundary is a guess (clipAmbiguous), never a different clip silently. */
TEST(BatchRunnerCli, AGeneratedCancellationRecordMatchesItsOracle)
{
    const QStringList pieces = {
        QStringLiteral("A"), QStringLiteral("b"), QStringLiteral(" "), QStringLiteral("\n"), QStringLiteral("\r"),
        QStringLiteral("\r\n"), QStringLiteral(" frames=1/2"), QStringLiteral(" partial_removed="), QStringLiteral("[BATCH] "),
        QStringLiteral("%1"), QStringLiteral("="), QStringLiteral("/"), QString::fromUtf8("\xc3\xa9"),
        QStringLiteral("none") /* r10 (adversary 30130349 A2): the partial_removed sentinel inside the clip */ };
    std::mt19937 rng(965009u);
    for( int round = 0; round < 400; ++round )
    {
        QString clip;
        const int n = 1 + (int)(rng() % 6u);
        for( int i = 0; i < n; ++i ) clip += pieces.at((int)(rng() % (unsigned)pieces.size()));
        const int total = (int)(rng() % 5000u);
        const int frame = total == 0 ? 0 : (int)(rng() % (unsigned)(total + 1));
        const QString partial = rng() % 2u ? QStringLiteral("none") : QStringLiteral("/out/%1.mlvapp-partial.mov").arg(clip);
        const bool known = rng() % 2u;
        const QJsonObject o = cancellationEventOf(clip, known, frame, total, partial);
        ASSERT_EQ(std::string("render"), o.value(QStringLiteral("event")).toString().toStdString());
        ASSERT_EQ(std::string("cancelled"), o.value(QStringLiteral("stage")).toString().toStdString());
        ASSERT_EQ(frame, o.value(QStringLiteral("frame")).toInt(-1));
        ASSERT_EQ(total, o.value(QStringLiteral("total")).toInt(-1));
        const bool exact = o.value(QStringLiteral("clip")).toString() == clip
                        && o.value(QStringLiteral("partial_removed")).toString() == partial;
        if( known ) ASSERT_TRUE(exact && !o.contains(QStringLiteral("clipAmbiguous")));
        else ASSERT_TRUE(exact || o.value(QStringLiteral("clipAmbiguous")).toBool());
    }
}

/* INAPP-BATCH-SPLIT-B-RUNNER-1 r10 (adversary 30130349 A2, sibling): a warning record whose last text ends with a line
 * break (a log path ending in one) keeps it; only the logger's own terminator goes, whether or not the path is known. */
TEST(BatchRunnerCli, AWarningRecordKeepsATrailingLineBreakOfItsOwnText)
{
    for( const bool known : { false, true } )
    {
        BatchCliScope scope{QString()};
        const QString logPath = QStringLiteral("/logs/run\n");
        if( known ) BatchProgressJson::setKnownStrings(QStringList{ logPath });
        const QList<QJsonObject> events = BatchProgressJson::translateRecord(
            QStringLiteral("[BATCH] WARNING: Cannot open log file: %1\n").arg(logPath));
        ASSERT_EQ(1, (int)events.size());
        ASSERT_EQ(std::string("warning"), events.first().value(QStringLiteral("event")).toString().toStdString());
        ASSERT_EQ(QStringLiteral("Cannot open log file: %1").arg(logPath).toStdString(),
                  events.first().value(QStringLiteral("message")).toString().toStdString());
    }
}

/* adversary b8c1326a A2 (rendered job) and A4: the missing clip fails alone after the readable one was tried. The
 * readable clip's ffmpeg is a file that is not a program, so it fails to start: that clip ends FAIL too, and the
 * partial file it reserved before ffmpeg was started is removed. */
TEST(BatchRunnerCli, AMissingRenderedJobClipFailsAlone)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString missing = absentJobClip(dir);
    const QString out = QDir(dir.path()).filePath(QStringLiteral("out"));
    ASSERT_TRUE(QDir().mkpath(out));
    const QString logPath = QDir(dir.path()).filePath(QStringLiteral("run.log"));
    int exitCode = 0;
    {
        BatchCliScope scope(logPath);
        BatchLogger::setProgressSink(&captureEvents, &captureRecord);
        useRenderedH264(tinyReceipt());
        BatchContext::setSkipErrors(true);
        BatchContext::setMaxFrames(1);
        BatchContext::setReceiptPath(tinyReceipt());
        BatchJob job = jobOf(QStringList() << tinyClip() << missing, out, tinyReceipt());
        job.exportFormat = QStringLiteral("h264");
        BatchContext::setJob(job);
        exitCode = BatchRunner::run(tinyClip(), out);
    }
    ASSERT_EQ(1, exitCode);
    const QString text = readText(logPath);
    ASSERT_EQ(1, linesStartingWith(text, QStringLiteral("[BATCH] FAIL tiny_dual_iso ")).size());
    ASSERT_EQ(1, linesStartingWith(text, QStringLiteral("[BATCH] FAIL missing ")).size());
    const QStringList complete = linesStartingWith(text, QStringLiteral("[BATCH] COMPLETE "));
    ASSERT_EQ(1, complete.size());
    ASSERT_TRUE(complete.first().startsWith(QStringLiteral("[BATCH] COMPLETE files=2 succeeded=0 failed=2 ")));
    ASSERT_TRUE(text.contains(QStringLiteral("could not start ffmpeg."))); /* A4's branch ran */
    ASSERT_EQ(0, partialMarkersUnder(out));
}

namespace {
/* A copy of the fixture clip under another base name (same suffix), so the clip's NAME is the input under test. */
QString fixtureCopyNamed(const QTemporaryDir &dir, const QString &baseName)
{
    const QString path = QDir(dir.path()).filePath(baseName + QStringLiteral(".") + QFileInfo(tinyClip()).suffix());
    return QFile::copy(tinyClip(), path) ? path : QString();
}

bool writeJsonFile(const QString &path, const QJsonObject &o)
{
    QFile f(path);
    if( !f.open(QIODevice::WriteOnly) ) return false;
    f.write(QJsonDocument(o).toJson());
    return true;
}
}

/* adversary 4c5834af A1: a clip name holding "%2" is printed, named and announced as itself. A chained arg() after
 * the name rescanned it, so "A%2_x" became "A<frames>_x" in the FILE and DONE lines (no known string matched, and
 * on POSIX a line feed in the name then forged an event) and in its DNG file names. */
TEST(BatchRunnerCli, AClipNameHoldingAPlaceholderIsPrintedAsItself)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString name = QStringLiteral("A%2_x");
    const QString clip = fixtureCopyNamed(dir, name);
    ASSERT_TRUE(!clip.isEmpty());
    const QString out = QDir(dir.path()).filePath(QStringLiteral("out"));
    const QString logPath = QDir(dir.path()).filePath(QStringLiteral("run.log"));
    {
        BatchCliScope scope(logPath);
        BatchLogger::setProgressSink(&captureEvents, &captureRecord);
        BatchContext::setMaxFrames(1);
        BatchContext::setReceiptPath(tinyReceipt());
        ASSERT_EQ(0, BatchRunner::run(clip, out));
    }
    const QString text = readText(logPath);
    ASSERT_EQ(1, linesStartingWith(text, QStringLiteral("[BATCH] FILE A%2_x frames=")).size());
    ASSERT_EQ(1, linesStartingWith(text, QStringLiteral("[BATCH] DONE A%2_x exported=")).size());
    const QStringList dngs = QDir(QDir(out).filePath(name))
        .entryList(QStringList() << QStringLiteral("*.dng"), QDir::Files);
    ASSERT_EQ(1, dngs.size());
    ASSERT_TRUE(dngs.first().startsWith(QStringLiteral("A%2_x_")));
    int doneEvents = 0;
    for( const QJsonObject &o : s_events )
        if( o.value(QStringLiteral("event")).toString() == QStringLiteral("done") )
        {
            ++doneEvents;
            ASSERT_EQ(name.toStdString(), o.value(QStringLiteral("clip")).toString().toStdString());
        }
    ASSERT_EQ(1, doneEvents);

#ifdef Q_OS_UNIX
    /* the json's input: the name also holds a line feed and a whole COMPLETE record */
    const QString forged = QStringLiteral("B%2\n[BATCH] COMPLETE files=9 succeeded=9 failed=0 total_elapsed=0");
    const QString clip2 = fixtureCopyNamed(dir, forged);
    ASSERT_TRUE(!clip2.isEmpty());
    {
        BatchCliScope scope{QString()};
        BatchLogger::setProgressSink(&captureEvents, &captureRecord);
        BatchContext::setMaxFrames(1);
        BatchContext::setReceiptPath(tinyReceipt());
        ASSERT_EQ(0, BatchRunner::run(clip2, QDir(dir.path()).filePath(QStringLiteral("out2"))));
    }
    int completeEvents = 0;
    ASSERT_EQ(0, forgedCompleteEvents(&completeEvents));
    ASSERT_EQ(1, completeEvents);
#endif
}

/* adversary 4c5834af A4: only the first --job is loaded, so a second one (either spelling) is refused with exit 2
 * instead of being accepted and never read. One --job still expands. */
TEST(BatchRunnerCli, ASecondJobIsRefused)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString good = QDir(dir.path()).filePath(QStringLiteral("good.json"));
    QJsonObject o;
    o.insert(QStringLiteral("schema"), QStringLiteral("mlvapp.batch-job/1"));
    o.insert(QStringLiteral("clips"), QJsonArray{ tinyClip() });
    o.insert(QStringLiteral("output"), QDir(dir.path()).filePath(QStringLiteral("out")));
    o.insert(QStringLiteral("maxFrames"), 1);
    ASSERT_TRUE(writeJsonFile(good, o));
    const QString missing = QDir(dir.path()).filePath(QStringLiteral("missing.json"));
    BatchCliScope scope{QString()};
    QStringList twoJobs = { QStringLiteral("MLVApp"), QStringLiteral("--batch"), QStringLiteral("--job"), good,
                            QStringLiteral("--job"), missing };
    ASSERT_EQ(2, BatchRunner::expandJobArguments(&twoJobs));
    BatchContext::setJob(BatchJob());
    QStringList twoJobsEq = { QStringLiteral("MLVApp"), QStringLiteral("--batch"), QStringLiteral("--job=") + good,
                              QStringLiteral("--job=") + missing };
    ASSERT_EQ(2, BatchRunner::expandJobArguments(&twoJobsEq));
    BatchContext::setJob(BatchJob());
    QStringList oneJob = { QStringLiteral("MLVApp"), QStringLiteral("--batch"), QStringLiteral("--job"), good };
    ASSERT_EQ(0, BatchRunner::expandJobArguments(&oneJob));
    ASSERT_TRUE(BatchContext::hasJob());
    ASSERT_TRUE(!oneJob.contains(QStringLiteral("--job")));
}

/* adversary 4c5834af A3: <stem>.mlvapp-partial-<pid>-<n>.<ext> is a writer's reserved partial name. An output planned
 * under such a name (an explicit output file, or a clip with such a name exported to a folder) is refused, so no
 * published output can be another writer's reserved partial. Ordinary names still plan. */
TEST(BatchRunnerCli, AnOutputNamedLikeAReservedPartialIsRefused)
{
    const BatchRenderedVideoTarget target =
        batchRenderedVideoTargetFromRequest(batchExportFormatRequestFromString(QStringLiteral("h264")));
    const QString suffix = QFileInfo(tinyClip()).suffix();
    const QString in = QStringLiteral("C:/in/take.") + suffix;
    const QString reservedIn = QStringLiteral("C:/in/take.mlvapp-partial-4242-1.") + suffix;
    ASSERT_TRUE(batchRenderedVideoOutputPlanFromPaths(in, QStringLiteral("C:/out/take.mp4"), target, 1).ready);
    ASSERT_TRUE(batchRenderedVideoOutputPlanFromPaths(in, QStringLiteral("C:/out/"), target, 1).ready);
    ASSERT_TRUE(!batchRenderedVideoOutputPlanFromPaths(
        in, QStringLiteral("C:/out/take.mlvapp-partial-4242-1.mp4"), target, 1).ready);
    ASSERT_TRUE(!batchRenderedVideoOutputPlanFromPaths(
        in, QStringLiteral("C:/out/TAKE.MLVAPP-PARTIAL-7-12.mp4"), target, 1).ready);
    ASSERT_TRUE(!batchRenderedVideoOutputPlanFromPaths(reservedIn, QStringLiteral("C:/out/"), target, 1).ready);
}

#ifdef Q_OS_UNIX
/* adversary 4c5834af A2: a DNG final path that fits PATH_MAX (4096 with its NUL) is still written although its
 * partial's path, longer by the .<pid>-<n>.partial token, does not; and a rendered partial's whole path fits. */
TEST(BatchRunnerCli, AFinalPathThatFitsPathMaxIsWrittenThroughItsPartial)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    /* adversary 86382f40 A5: the fixture builds 4075-byte folders, which only a 4096-byte PATH_MAX holds (macOS has
     * 1024; ARenderedPartialFitsAMacOsPathMax covers that cap) */
    if( pathconf(QFile::encodeName(dir.path()).constData(), _PC_PATH_MAX) != 4096 )
        SKIP_TEST("the fixture needs a 4096-byte PATH_MAX");
    QString deep = dir.path();
    while( deep.toUtf8().size() + 251 < 4075 )
        deep += QStringLiteral("/") + QString(250, QLatin1Char('d'));
    deep += QStringLiteral("/") + QString(4075 - deep.toUtf8().size() - 1, QLatin1Char('e'));
    ASSERT_EQ(4075, (int)deep.toUtf8().size());
    ASSERT_TRUE(QDir().mkpath(deep));
    const QByteArray finalName = (deep + QStringLiteral("/A_000000.dng")).toUtf8();
    ASSERT_TRUE(finalName.size() < 4096);
    char *partial = nullptr;
    FILE *f = dngOpenPartial(finalName.constData(), &partial);
    ASSERT_TRUE(f != nullptr);
    ASSERT_TRUE(strlen(partial) >= 4096); /* the partial's own path is past PATH_MAX */
    fputs("frame", f);
    ASSERT_EQ(0, dngCommitPartial(f, partial, finalName.constData(), 0));
    ASSERT_TRUE(QFileInfo(QString::fromUtf8(finalName)).isFile());
    ASSERT_EQ(5, (int)QFileInfo(QString::fromUtf8(finalName)).size());

    /* the json's rendered input: a 4080-byte final, whose partial fit with the base's 15-byte marker */
    const QString renderedFinal = deep.left(4060) + QStringLiteral("/") + QString(15, QLatin1Char('c'))
                                + QStringLiteral(".mp4");
    ASSERT_EQ(4080, (int)renderedFinal.toUtf8().size());
    const QString renderedPartial = BatchRunner::renderedPartialCandidate(renderedFinal, 4242, 1);
    ASSERT_TRUE(renderedPartial.toUtf8().size() <= 4095);
    ASSERT_TRUE(renderedPartial.endsWith(QStringLiteral(".mp4")));
}
#endif

/* adversary e542ecc0 A1: a job's output is a destination FOLDER (the job declares it so). A folder whose name holds a
 * dot ("out.v1") was planned as an explicit output file with the extension "v1", and the whole job exited 2 before
 * any clip was named. Each clip is now planned into the folder and fails or exports on its own. */
TEST(BatchRunnerCli, ARenderedJobIntoADottedFolderPlansEveryClip)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString out = QDir(dir.path()).filePath(QStringLiteral("out.v1"));
    const QString logPath = QDir(dir.path()).filePath(QStringLiteral("run.log"));
    int exitCode = 0;
    {
        BatchCliScope scope(logPath);
        BatchLogger::setProgressSink(&captureEvents, &captureRecord);
        useRenderedH264(tinyReceipt()); /* not a program: the clip's ffmpeg fails to start */
        BatchContext::setMaxFrames(1);
        BatchContext::setReceiptPath(tinyReceipt());
        BatchJob job = jobOf(QStringList() << tinyClip(), out, tinyReceipt());
        job.exportFormat = QStringLiteral("h264");
        BatchContext::setJob(job);
        exitCode = BatchRunner::run(tinyClip(), out);
    }
    const QString text = readText(logPath);
    ASSERT_TRUE(!text.contains(QStringLiteral("rendered-video output path is invalid")));
    ASSERT_TRUE(exitCode != 2);
    ASSERT_EQ(1, linesStartingWith(text, QStringLiteral("[BATCH] FAIL tiny_dual_iso ")).size());
    ASSERT_TRUE(text.contains(QStringLiteral("could not start ffmpeg.")));
    ASSERT_EQ(0, partialMarkersUnder(dir.path()));
}

/* adversary e542ecc0 A1 (second input): the first clip's own name cannot name an output (a clip file named only
 * ".<suffix>" has an empty base name) but the job names it "A". The run-level check planned the job's output from
 * that first clip and aborted the whole job with exit 2 despite skipErrors; each clip now ends DONE or FAIL. */
TEST(BatchRunnerCli, ARenderedJobWhoseFirstClipHasNoBaseNameStillRunsEveryClip)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString nameless = QDir(dir.path()).filePath(QStringLiteral(".") + QFileInfo(tinyClip()).suffix());
    ASSERT_TRUE(QFile::copy(tinyClip(), nameless));
    ASSERT_TRUE(QFileInfo(nameless).completeBaseName().isEmpty());
    const QString out = QDir(dir.path()).filePath(QStringLiteral("out"));
    const QString logPath = QDir(dir.path()).filePath(QStringLiteral("run.log"));
    int exitCode = 0;
    {
        BatchCliScope scope(logPath);
        BatchLogger::setProgressSink(&captureEvents, &captureRecord);
        useRenderedH264(tinyReceipt());
        BatchContext::setSkipErrors(true);
        BatchContext::setMaxFrames(1);
        BatchContext::setReceiptPath(tinyReceipt());
        BatchJob job = jobOf(QStringList() << nameless << tinyClip(), out, tinyReceipt());
        job.clips[0].outputName = QStringLiteral("A");
        job.exportFormat = QStringLiteral("h264");
        BatchContext::setJob(job);
        exitCode = BatchRunner::run(nameless, out);
    }
    const QString text = readText(logPath);
    ASSERT_TRUE(!text.contains(QStringLiteral("rendered-video output path is invalid")));
    ASSERT_EQ(1, exitCode);
    const QStringList complete = linesStartingWith(text, QStringLiteral("[BATCH] COMPLETE "));
    ASSERT_EQ(1, complete.size());
    ASSERT_TRUE(complete.first().startsWith(QStringLiteral("[BATCH] COMPLETE files=2 succeeded=0 failed=2 ")));
    ASSERT_EQ(1, linesStartingWith(text, QStringLiteral("[BATCH] FAIL tiny_dual_iso ")).size());
}

/* adversary e9783b1e A1: a clip the job names ("A") needs no base name of its own. Its output is the explicit file
 * <output>/A.<ext>, so the planner must not refuse it for the source's empty base name: the clip reaches its export
 * (here ffmpeg, which is not a program, fails to start for BOTH clips) instead of failing preflight. */
TEST(BatchRunnerCli, AJobClipNamedByTheJobNeedsNoBaseNameOfItsOwn)
{
    const BatchRenderedVideoTarget target =
        batchRenderedVideoTargetFromRequest(batchExportFormatRequestFromString(QStringLiteral("h264")));
    const QString suffix = QFileInfo(tinyClip()).suffix();
    ASSERT_TRUE(batchRenderedVideoOutputPlanFromPaths(QStringLiteral("C:/clips/.") + suffix,
                                                      QStringLiteral("C:/out/A.mp4"), target, 1).ready);
    /* a folder output still needs the clip's own name */
    ASSERT_TRUE(!batchRenderedVideoOutputPlanFromPaths(QStringLiteral("C:/clips/.") + suffix,
                                                       QStringLiteral("C:/out/"), target, 1).ready);

    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString nameless = QDir(dir.path()).filePath(QStringLiteral(".") + suffix);
    ASSERT_TRUE(QFile::copy(tinyClip(), nameless));
    const QString out = QDir(dir.path()).filePath(QStringLiteral("out"));
    const QString logPath = QDir(dir.path()).filePath(QStringLiteral("run.log"));
    int exitCode = 0;
    {
        BatchCliScope scope(logPath);
        useRenderedH264(tinyReceipt());
        BatchContext::setSkipErrors(true);
        BatchContext::setMaxFrames(1);
        BatchContext::setReceiptPath(tinyReceipt());
        BatchJob job = jobOf(QStringList() << nameless << tinyClip(), out, tinyReceipt());
        job.clips[0].outputName = QStringLiteral("A");
        job.exportFormat = QStringLiteral("h264");
        BatchContext::setJob(job);
        exitCode = BatchRunner::run(nameless, out);
    }
    const QString text = readText(logPath);
    ASSERT_EQ(1, exitCode);
    ASSERT_TRUE(!text.contains(QStringLiteral("input/output preflight failed")));
    ASSERT_EQ(2, (int)text.count(QStringLiteral("could not start ffmpeg.")));
    ASSERT_EQ(0, partialMarkersUnder(dir.path()));
}

/* adversary e542ecc0 A2: the json's input. A rendered final of 4080 bytes fitted PATH_MAX with the base's 15-byte
 * marker (4095); the .mlvapp-partial-<pid>-<n> token cannot fit even with the whole stem removed (4101). A shorter
 * token is used then, still this writer's (pid and counter) and still refused as an output name. */
TEST(BatchRunnerCli, ARenderedPartialFitsPathMaxWhereTheBaseMarkerDid)
{
    QString d = QStringLiteral("/");
    for( int i = 0; i < 16; ++i ) d += QString(250, QLatin1Char('d')) + QStringLiteral("/");
    d += QString(57, QLatin1Char('e'));
    const QString finalPath = d + QStringLiteral("/a.mp4");
    ASSERT_EQ(4080, (int)finalPath.toUtf8().size());
    const QString partial = BatchRunner::renderedPartialCandidateWithin(finalPath, 4242, 1, 4095);
    ASSERT_TRUE(partial.toUtf8().size() <= 4095);
    ASSERT_TRUE(partial.startsWith(d + QStringLiteral("/")));
    ASSERT_TRUE(partial.endsWith(QStringLiteral(".mp4")));
    const QString leaf = partial.mid(d.size() + 1);
    ASSERT_TRUE(leaf.contains(QStringLiteral("4242-1")));
    ASSERT_TRUE(leaf != QStringLiteral("a.mp4"));
    /* the shorter token is a reserved partial name too: no output is ever planned under it */
    const BatchRenderedVideoTarget target =
        batchRenderedVideoTargetFromRequest(batchExportFormatRequestFromString(QStringLiteral("h264")));
    const QString in = QStringLiteral("C:/in/take.") + QFileInfo(tinyClip()).suffix();
    ASSERT_TRUE(!batchRenderedVideoOutputPlanFromPaths(in, QStringLiteral("C:/out/") + leaf, target, 1).ready);
    /* an ordinary final keeps the long token */
    ASSERT_TRUE(BatchRunner::renderedPartialCandidateWithin(QStringLiteral("/out/a.mp4"), 4242, 1, 4095)
                == QStringLiteral("/out/a.mlvapp-partial-4242-1.mp4"));
}

namespace {
#ifdef Q_OS_WIN
/* Windows has no dot-hidden files: QDir::Hidden means FILE_ATTRIBUTE_HIDDEN, so the same skip is shown by that. */
bool hideFile(const QString &path)
{
    return SetFileAttributesW(reinterpret_cast<const wchar_t *>(QDir::toNativeSeparators(path).utf16()),
                              FILE_ATTRIBUTE_HIDDEN) != 0;
}
#else
bool hideFile(const QString &) { return true; } /* the leading dot hides it */
#endif
}

/* adversary e542ecc0 A3: a clip named ".A" writes .A_<frame>.dng and its partials .A_<frame>.dng.<pid>-<n>.partial,
 * which are hidden files. The resume sweep listed QDir::Files only, so a dead writer's hidden partial was never swept. */
TEST(BatchRunnerCli, ResumeSweepsAHiddenDeadPartial)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString clip = fixtureCopyNamed(dir, QStringLiteral(".A"));
    ASSERT_TRUE(!clip.isEmpty());
    const QString out = QDir(dir.path()).filePath(QStringLiteral("out"));
    const QString folder = QDir(out).filePath(QStringLiteral(".A"));
    ASSERT_TRUE(QDir().mkpath(folder));
    const QString dead = QDir(folder).filePath(QStringLiteral(".A_000001.dng.999999999-1.partial"));
    {
        QFile f(dead);
        ASSERT_TRUE(f.open(QIODevice::WriteOnly));
        f.write("interrupted frame bytes");
    }
    ASSERT_TRUE(hideFile(dead));
    const QString logPath = QDir(dir.path()).filePath(QStringLiteral("run.log"));
    {
        BatchCliScope scope(logPath);
        BatchContext::setResumeEnabled(true);
        BatchContext::setMaxFrames(1);
        BatchContext::setReceiptPath(tinyReceipt());
        ASSERT_EQ(0, BatchRunner::run(clip, out));
    }
    ASSERT_TRUE(!QFileInfo::exists(dead));
    ASSERT_TRUE(readText(logPath).contains(QStringLiteral(" partialsRemoved=1")));
}

namespace {
/* An IFD0 tag value (50714 BlackLevel, 50717 WhiteLevel) where dng.c writes it; -1 when absent or unreadable. */
long long dngIfdTagValue(const QString &path, long long targetTag)
{
    QFile f(path);
    if( !f.open(QIODevice::ReadOnly) ) return -1;
    const QByteArray b = f.read(1 << 16);
    if( b.size() < 8 ) return -1;
    const bool le = b.at(0) == 'I';
    const unsigned char *p = reinterpret_cast<const unsigned char *>(b.constData());
    auto u16 = [&](long long o) -> long long {
        if( o < 0 || o + 2 > b.size() ) return -1;
        return le ? (p[o] | (p[o + 1] << 8)) : ((p[o] << 8) | p[o + 1]);
    };
    auto u32 = [&](long long o) -> long long {
        if( o < 0 || o + 4 > b.size() ) return -1;
        const unsigned long long v = le
            ? (p[o] | (p[o + 1] << 8) | (p[o + 2] << 16) | (static_cast<unsigned long long>(p[o + 3]) << 24))
            : ((static_cast<unsigned long long>(p[o]) << 24) | (p[o + 1] << 16) | (p[o + 2] << 8) | p[o + 3]);
        return static_cast<long long>(v);
    };
    const long long ifd = u32(4);
    const long long n = u16(ifd);
    for( long long i = 0; i < n; ++i )
    {
        const long long e = ifd + 2 + 12 * i;
        if( u16(e) != targetTag ) continue;
        return u16(e + 2) == 3 ? u16(e + 8) : u32(e + 8);
    }
    return -1;
}

long long dngBlackLevel(const QString &path) { return dngIfdTagValue(path, 50714); }
long long dngWhiteLevel(const QString &path) { return dngIfdTagValue(path, 50717); }

/* The fixture receipt with hand-set RAW levels (source 2 = User): black 2048 (in tenths) and the given white. */
bool writeLevelsReceipt(const QString &path, int white)
{
    QByteArray text;
    {
        QFile base(tinyReceipt());
        if( !base.open(QIODevice::ReadOnly) ) return false;
        text = base.readAll();
    }
    if( !text.contains("<rawBlack>20470</rawBlack>") || !text.contains("<rawWhite>2840</rawWhite>") ) return false;
    text.replace("<rawBlack>20470</rawBlack>", "<rawBlack>20480</rawBlack>");
    text.replace("<rawWhite>2840</rawWhite>", "<rawWhite>" + QByteArray::number(white) + "</rawWhite>");
    text.replace("</receipt>", "    <rawLevelsSource>2</rawLevelsSource>\n</receipt>");
    QFile f(path);
    if( !f.open(QIODevice::WriteOnly) ) return false;
    return f.write(text) == text.size();
}
}

/* RAW-LEVELS-AUTO-DETECT-1 r5 (Grok G4 / adversary 877fb79e A4): a --resume attempt whose RAW levels differ from the
 * attempt that wrote the existing frames exports the whole range again, so the sequence never mixes two white levels:
 * every DNG carries the same WhiteLevel, and it is the second attempt's. */
TEST(BatchRunnerCli, R5G4_AResumeUnderOtherLevelsNeverMixesTwoWhiteLevels)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString clip = fixtureCopyNamed(dir, QStringLiteral("levels"));
    ASSERT_TRUE(!clip.isEmpty());
    const QString out = QDir(dir.path()).filePath(QStringLiteral("out"));
    const QString folder = QDir(out).filePath(QStringLiteral("levels"));
    const QString first = QDir(dir.path()).filePath(QStringLiteral("first.marxml"));
    const QString second = QDir(dir.path()).filePath(QStringLiteral("second.marxml"));
    ASSERT_TRUE(writeLevelsReceipt(first, 6000));
    ASSERT_TRUE(writeLevelsReceipt(second, 5000));

    {
        BatchCliScope scope(QDir(dir.path()).filePath(QStringLiteral("first.log")));
        BatchContext::setResumeEnabled(true);
        BatchContext::setMaxFrames(3);
        BatchContext::setReceiptPath(first);
        ASSERT_EQ(0, BatchRunner::run(clip, out));
    }
    QStringList names = QDir(folder).entryList(QStringList() << QStringLiteral("*.dng"), QDir::Files, QDir::Name);
    ASSERT_TRUE(names.size() >= 2);
    const long long firstWhite = dngWhiteLevel(QDir(folder).filePath(names.first()));
    ASSERT_TRUE(firstWhite > 0);
    /* an interrupted attempt: the last frame is missing, so --resume would credit the frames before it */
    ASSERT_TRUE(QFile::remove(QDir(folder).filePath(names.last())));

    const QString secondLog = QDir(dir.path()).filePath(QStringLiteral("second.log"));
    {
        BatchCliScope scope(secondLog);
        BatchContext::setResumeEnabled(true);
        BatchContext::setMaxFrames(3);
        BatchContext::setReceiptPath(second);
        ASSERT_EQ(0, BatchRunner::run(clip, out));
    }
    names = QDir(folder).entryList(QStringList() << QStringLiteral("*.dng"), QDir::Files, QDir::Name);
    ASSERT_TRUE(names.size() >= 2);
    QList<long long> whites;
    for( const QString &name : names )
    {
        const long long w = dngWhiteLevel(QDir(folder).filePath(name));
        std::printf("[raw-levels] R5G4 %s white=%lld (first attempt %lld)\n", name.toUtf8().constData(), w, firstWhite);
        if( !whites.contains(w) ) whites << w;
    }
    ASSERT_EQ(1, whites.size());
    ASSERT_TRUE(whites.first() != firstWhite);
    ASSERT_TRUE(readText(secondLog).contains(QStringLiteral(" levels_changed=differs")));
}

namespace {
/* The WhiteLevel of every DNG in the folder, in name order. */
QList<long long> folderWhites(const QString &folder, const char *tag)
{
    QList<long long> whites;
    for( const QString &name : QDir(folder).entryList(QStringList() << QStringLiteral("*.dng"), QDir::Files, QDir::Name) )
    {
        const long long w = dngWhiteLevel(QDir(folder).filePath(name));
        std::printf("[raw-levels] %s %s white=%lld\n", tag, name.toUtf8().constData(), w);
        whites << w;
    }
    return whites;
}

int runLevelsAttempt(const QString &clip, const QString &out, const QString &receipt, const QString &log)
{
    BatchCliScope scope(log);
    BatchContext::setResumeEnabled(true);
    BatchContext::setMaxFrames(3);
    BatchContext::setReceiptPath(receipt);
    return BatchRunner::run(clip, out);
}

#ifdef Q_OS_WIN
/* A handle that shares read only (no write, no delete): a replace or remove of the file fails while it is open. */
HANDLE holdReadOnlyShare(const QString &path)
{
    return CreateFileW(reinterpret_cast<const wchar_t *>(QDir::toNativeSeparators(path).utf16()), GENERIC_READ,
                       FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
}
#endif
}

/* RAW-LEVELS-AUTO-DETECT-1 r8 (adversary b6d19a48 A3): the levels record is published only after the export it describes
 * succeeded. The fixture has two frames. Run 2 (5000) finds frame 0 missing, so it has no prefix to credit and rewrites
 * from cut-in; it fails at frame 1 (held open), which keeps the first attempt's white. Before r8 the 5000 record was
 * written before the export, so it named frame 1 falsely and a later --resume would credit that frame. After the failed
 * run, either no record exists or the record's white is the white of every frame on disk. */
TEST(BatchRunnerCli, R8P7A3_AFailedRewriteNeverPublishesItsLevelsRecord)
{
#ifndef Q_OS_WIN
    SKIP_TEST("holds a frame open with Windows share modes");
#else
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString clip = fixtureCopyNamed(dir, QStringLiteral("levels"));
    ASSERT_TRUE(!clip.isEmpty());
    const QString out = QDir(dir.path()).filePath(QStringLiteral("out"));
    const QString folder = QDir(out).filePath(QStringLiteral("levels"));
    const QString record = QDir(folder).filePath(QStringLiteral("levels.rawlevels"));
    const QString first = QDir(dir.path()).filePath(QStringLiteral("first.marxml"));
    const QString second = QDir(dir.path()).filePath(QStringLiteral("second.marxml"));
    ASSERT_TRUE(writeLevelsReceipt(first, 6000));
    ASSERT_TRUE(writeLevelsReceipt(second, 5000));
    ASSERT_EQ(0, runLevelsAttempt(clip, out, first, QDir(dir.path()).filePath(QStringLiteral("first.log"))));
    const QStringList names = QDir(folder).entryList(QStringList() << QStringLiteral("*.dng"), QDir::Files, QDir::Name);
    ASSERT_EQ(2, names.size());
    const long long firstWhite = dngWhiteLevel(QDir(folder).filePath(names.at(1)));
    ASSERT_TRUE(firstWhite > 0);
    ASSERT_TRUE(QFile::remove(QDir(folder).filePath(names.at(0))));

    const HANDLE held = holdReadOnlyShare(QDir(folder).filePath(names.at(1)));
    ASSERT_TRUE(held != INVALID_HANDLE_VALUE);
    const QString secondLog = QDir(dir.path()).filePath(QStringLiteral("second.log"));
    const int secondExit = runLevelsAttempt(clip, out, second, secondLog);
    CloseHandle(held);
    const QString recordText = readText(record).trimmed();
    std::printf("[raw-levels] R8P7A3 second exit=%d record='%s'\n", secondExit, recordText.toUtf8().constData());
    ASSERT_TRUE(secondExit != 0);
    ASSERT_TRUE(readText(secondLog).contains(QStringLiteral(" no_advance firstMissing=1")));
    const QList<long long> whites = folderWhites(folder, "R8P7A3");
    ASSERT_EQ(firstWhite, whites.last()); // frame 1 kept the first attempt's white
    if( QFileInfo::exists(record) )
        for( const long long w : whites )
            ASSERT_TRUE(recordText.contains(QStringLiteral(" white=%1 ").arg(w)));
#endif
}

/* r8 (adversary b6d19a48 A4): a stale record that cannot be removed fails the clip before any frame is rewritten. Before
 * r8 the failed remove was ignored and the frames were rewritten at 5000 under a record still saying 6000. */
TEST(BatchRunnerCli, R8P7A4_AStaleRecordThatCannotBeRemovedFailsClosed)
{
#ifndef Q_OS_WIN
    SKIP_TEST("holds the record open with Windows share modes");
#else
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString clip = fixtureCopyNamed(dir, QStringLiteral("levels"));
    ASSERT_TRUE(!clip.isEmpty());
    const QString out = QDir(dir.path()).filePath(QStringLiteral("out"));
    const QString folder = QDir(out).filePath(QStringLiteral("levels"));
    const QString record = QDir(folder).filePath(QStringLiteral("levels.rawlevels"));
    const QString first = QDir(dir.path()).filePath(QStringLiteral("first.marxml"));
    const QString second = QDir(dir.path()).filePath(QStringLiteral("second.marxml"));
    ASSERT_TRUE(writeLevelsReceipt(first, 6000));
    ASSERT_TRUE(writeLevelsReceipt(second, 5000));
    ASSERT_EQ(0, runLevelsAttempt(clip, out, first, QDir(dir.path()).filePath(QStringLiteral("first.log"))));
    const QStringList names = QDir(folder).entryList(QStringList() << QStringLiteral("*.dng"), QDir::Files, QDir::Name);
    ASSERT_EQ(2, names.size());
    const long long firstWhite = dngWhiteLevel(QDir(folder).filePath(names.at(0)));
    ASSERT_TRUE(firstWhite > 0);
    ASSERT_TRUE(QFileInfo::exists(record));
    ASSERT_TRUE(QFile::remove(QDir(folder).filePath(names.at(1))));

    const HANDLE held = holdReadOnlyShare(record);
    ASSERT_TRUE(held != INVALID_HANDLE_VALUE);
    const QString secondLog = QDir(dir.path()).filePath(QStringLiteral("second.log"));
    const int secondExit = runLevelsAttempt(clip, out, second, secondLog);
    CloseHandle(held);
    std::printf("[raw-levels] R8P7A4 second exit=%d record='%s'\n", secondExit, readText(record).trimmed().toUtf8().constData());
    ASSERT_TRUE(readText(secondLog).contains(QStringLiteral(" levels_changed=differs")));
    ASSERT_TRUE(secondExit != 0);
    const QList<long long> whites = folderWhites(folder, "R8P7A4");
    ASSERT_EQ(1, whites.size()); // frame 0 only: nothing was rewritten
    for( const long long w : whites ) ASSERT_EQ(firstWhite, w);
#endif
}

namespace {
int runLevelsAttemptWith(const QString &clip, const QString &out, const QString &receipt, const QString &log,
                         bool resume, int maxFrames)
{
    BatchCliScope scope(log);
    BatchContext::setResumeEnabled(resume);
    BatchContext::setMaxFrames(maxFrames);
    BatchContext::setReceiptPath(receipt);
    return BatchRunner::run(clip, out);
}

/* every DNG in the folder carries one WhiteLevel (and at least one DNG exists) */
bool folderHasOneWhite(const QString &folder, const char *tag, long long *white)
{
    const QList<long long> whites = folderWhites(folder, tag);
    if( whites.isEmpty() ) return false;
    for( const long long w : whites ) if( w != whites.first() ) return false;
    if( white ) *white = whites.first();
    return true;
}
}

/* RAW-LEVELS-AUTO-DETECT-1 r10 (opus key3 r9 blocker, fable r9 B2): --resume over a folder where every frame file is
 * present must not report the clip complete unless the levels record names this attempt's levels. The R8P7A3 end state
 * (a failed 5000 rewrite over a 6000 export) followed by one more --resume at 5000 must leave ONE white level on disk.
 * On 2c0434e8 the third run logged "RESUME levels already_complete", exited 0 and left whites 5000-ish and 6000-ish. */
TEST(BatchRunnerCli, R10K1_AlreadyCompleteNeedsAMatchingLevelsRecord)
{
#ifndef Q_OS_WIN
    SKIP_TEST("holds a frame open with Windows share modes");
#else
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString clip = fixtureCopyNamed(dir, QStringLiteral("levels"));
    ASSERT_TRUE(!clip.isEmpty());
    const QString out = QDir(dir.path()).filePath(QStringLiteral("out"));
    const QString folder = QDir(out).filePath(QStringLiteral("levels"));
    const QString first = QDir(dir.path()).filePath(QStringLiteral("first.marxml"));
    const QString second = QDir(dir.path()).filePath(QStringLiteral("second.marxml"));
    ASSERT_TRUE(writeLevelsReceipt(first, 6000));
    ASSERT_TRUE(writeLevelsReceipt(second, 5000));
    ASSERT_EQ(0, runLevelsAttempt(clip, out, first, QDir(dir.path()).filePath(QStringLiteral("first.log"))));
    const QStringList names = QDir(folder).entryList(QStringList() << QStringLiteral("*.dng"), QDir::Files, QDir::Name);
    ASSERT_EQ(2, names.size());
    const long long firstWhite = dngWhiteLevel(QDir(folder).filePath(names.at(1)));
    ASSERT_TRUE(firstWhite > 0);
    ASSERT_TRUE(QFile::remove(QDir(folder).filePath(names.at(0))));
    const HANDLE held = holdReadOnlyShare(QDir(folder).filePath(names.at(1)));
    ASSERT_TRUE(held != INVALID_HANDLE_VALUE);
    const int secondExit = runLevelsAttempt(clip, out, second, QDir(dir.path()).filePath(QStringLiteral("second.log")));
    CloseHandle(held);
    ASSERT_TRUE(secondExit != 0);
    /* the field shape: frames may now be present under two levels; the next --resume runs with the corrected receipt */
    const QString thirdLog = QDir(dir.path()).filePath(QStringLiteral("third.log"));
    const int thirdExit = runLevelsAttempt(clip, out, second, thirdLog);
    std::printf("[raw-levels] R10K1 third exit=%d\n", thirdExit);
    ASSERT_EQ(0, thirdExit);
    ASSERT_TRUE(!readText(thirdLog).contains(QStringLiteral(" already_complete ")));
    long long white = -1;
    ASSERT_TRUE(folderHasOneWhite(folder, "R10K1", &white));
    ASSERT_EQ(2, QDir(folder).entryList(QStringList() << QStringLiteral("*.dng"), QDir::Files).size());
    ASSERT_TRUE(white != firstWhite);
#endif
}

/* r10 (sol r9 blocker 3, limited range): a range-limited export under other levels must not leave older frames outside its
 * range beside a record that vouches for them. Export both frames at 6000, re-export only frame 1 at 5000 (--max-frames 1,
 * no --resume), then --resume the whole range at 5000: every DNG carries one white. On 2c0434e8 the 5000 run published a
 * folder-wide record, so the --resume credited the old 6000 frame 2 (already_complete) and the folder mixed two whites. */
TEST(BatchRunnerCli, R10K2_ARangeLimitedExportNeverVouchesForOlderFrames)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString clip = fixtureCopyNamed(dir, QStringLiteral("levels"));
    ASSERT_TRUE(!clip.isEmpty());
    const QString out = QDir(dir.path()).filePath(QStringLiteral("out"));
    const QString folder = QDir(out).filePath(QStringLiteral("levels"));
    const QString first = QDir(dir.path()).filePath(QStringLiteral("first.marxml"));
    const QString second = QDir(dir.path()).filePath(QStringLiteral("second.marxml"));
    ASSERT_TRUE(writeLevelsReceipt(first, 6000));
    ASSERT_TRUE(writeLevelsReceipt(second, 5000));
    ASSERT_EQ(0, runLevelsAttemptWith(clip, out, first, QDir(dir.path()).filePath(QStringLiteral("first.log")), false, 3));
    ASSERT_EQ(2, QDir(folder).entryList(QStringList() << QStringLiteral("*.dng"), QDir::Files).size());
    long long firstWhite = -1;
    ASSERT_TRUE(folderHasOneWhite(folder, "R10K2 first", &firstWhite));
    ASSERT_EQ(0, runLevelsAttemptWith(clip, out, second, QDir(dir.path()).filePath(QStringLiteral("second.log")), false, 1));
    ASSERT_EQ(0, runLevelsAttemptWith(clip, out, second, QDir(dir.path()).filePath(QStringLiteral("third.log")), true, 3));
    long long white = -1;
    ASSERT_TRUE(folderHasOneWhite(folder, "R10K2 third", &white));
    ASSERT_EQ(2, QDir(folder).entryList(QStringList() << QStringLiteral("*.dng"), QDir::Files).size());
    ASSERT_TRUE(white != firstWhite);
}

/* r10 (fable r9 B1): a real first export stopped part-way keeps --resume credit for the frames it finished, as on
 * fork/master ("restart at the first frame of the range whose file is missing"). A directory under frame 2's final name
 * makes the writer's rename of that frame fail, so the first attempt fails after writing frame 1. The --resume after the
 * obstacle is gone must advance to frame 2. On 2c0434e8 no record existed after the failure, so the --resume logged
 * "no_advance ... levels_changed=no_record" and exported frame 1 again. */
TEST(BatchRunnerCli, R10K3_AnInterruptedFirstExportKeepsResumeCredit)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString clip = fixtureCopyNamed(dir, QStringLiteral("levels"));
    ASSERT_TRUE(!clip.isEmpty());
    const QString out = QDir(dir.path()).filePath(QStringLiteral("out"));
    const QString folder = QDir(out).filePath(QStringLiteral("levels"));
    const QString first = QDir(dir.path()).filePath(QStringLiteral("first.marxml"));
    ASSERT_TRUE(writeLevelsReceipt(first, 6000));
    /* learn the frame names from a scratch export in another output root */
    const QString probeOut = QDir(dir.path()).filePath(QStringLiteral("probe"));
    ASSERT_EQ(0, runLevelsAttemptWith(clip, probeOut, first, QDir(dir.path()).filePath(QStringLiteral("probe.log")), false, 3));
    const QStringList names = QDir(QDir(probeOut).filePath(QStringLiteral("levels")))
                                  .entryList(QStringList() << QStringLiteral("*.dng"), QDir::Files, QDir::Name);
    ASSERT_EQ(2, names.size());
    ASSERT_TRUE(QDir().mkpath(QDir(folder).filePath(names.at(1))));   // the obstacle: frame 2 cannot be committed
    const int firstExit = runLevelsAttemptWith(clip, out, first, QDir(dir.path()).filePath(QStringLiteral("first.log")), false, 3);
    std::printf("[raw-levels] R10K3 first exit=%d frame1=%d\n", firstExit,
                QFileInfo(QDir(folder).filePath(names.at(0))).isFile() ? 1 : 0);
    ASSERT_TRUE(firstExit != 0);
    ASSERT_TRUE(QFileInfo(QDir(folder).filePath(names.at(0))).isFile());
    ASSERT_TRUE(QDir(QDir(folder).filePath(names.at(1))).removeRecursively());
    const QString resumeLog = QDir(dir.path()).filePath(QStringLiteral("resume.log"));
    ASSERT_EQ(0, runLevelsAttemptWith(clip, out, first, resumeLog, true, 3));
    const QString text = readText(resumeLog);
    std::printf("[raw-levels] R10K3 resume log has advancing=%d\n", text.contains(QStringLiteral(" advancing cutIn=2 ")) ? 1 : 0);
    ASSERT_TRUE(text.contains(QStringLiteral(" advancing cutIn=2 (was 1)")));
    ASSERT_TRUE(text.contains(QStringLiteral(" credit=1")));
    long long white = -1;
    ASSERT_TRUE(folderHasOneWhite(folder, "R10K3", &white));
    ASSERT_EQ(2, QDir(folder).entryList(QStringList() << QStringLiteral("*.dng"), QDir::Files).size());
}

/* r10 (sol r9 blocker 3, sidecar prefix): a record whose first 4096 bytes are this attempt's record followed by padding,
 * with a conflicting line after byte 4096, is not a match. On 2c0434e8 the bounded read and trim produced an exact match,
 * so the --resume credited a 6000 frame beside new 5000 frames. */
TEST(BatchRunnerCli, R10K4_ARecordLongerThanTheReadBoundNeverMatches)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString clip = fixtureCopyNamed(dir, QStringLiteral("levels"));
    ASSERT_TRUE(!clip.isEmpty());
    const QString out = QDir(dir.path()).filePath(QStringLiteral("out"));
    const QString folder = QDir(out).filePath(QStringLiteral("levels"));
    const QString record = QDir(folder).filePath(QStringLiteral("levels.rawlevels"));
    const QString first = QDir(dir.path()).filePath(QStringLiteral("first.marxml"));
    const QString second = QDir(dir.path()).filePath(QStringLiteral("second.marxml"));
    ASSERT_TRUE(writeLevelsReceipt(first, 6000));
    ASSERT_TRUE(writeLevelsReceipt(second, 5000));
    ASSERT_EQ(0, runLevelsAttemptWith(clip, out, second, QDir(dir.path()).filePath(QStringLiteral("a.log")), false, 3));
    const QByteArray record5000 = readText(record).trimmed().toUtf8();
    ASSERT_TRUE(record5000.startsWith("raw-levels v1 "));
    ASSERT_EQ(0, runLevelsAttemptWith(clip, out, first, QDir(dir.path()).filePath(QStringLiteral("b.log")), false, 3));
    long long firstWhite = -1;
    ASSERT_TRUE(folderHasOneWhite(folder, "R10K4 first", &firstWhite));
    const QStringList names = QDir(folder).entryList(QStringList() << QStringLiteral("*.dng"), QDir::Files, QDir::Name);
    ASSERT_EQ(2, names.size());
    ASSERT_TRUE(QFile::remove(QDir(folder).filePath(names.at(1))));
    QByteArray forged = record5000;
    forged.append(QByteArray(4096 - forged.size(), ' '));
    forged.append("\nraw-levels v1 black=1 white=6000 source=2 rawfix=1\n");
    {
        QFile f(record);
        ASSERT_TRUE(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
        ASSERT_EQ(forged.size(), f.write(forged));
    }
    ASSERT_EQ(0, runLevelsAttemptWith(clip, out, second, QDir(dir.path()).filePath(QStringLiteral("c.log")), true, 3));
    long long white = -1;
    ASSERT_TRUE(folderHasOneWhite(folder, "R10K4 resume", &white));
    ASSERT_TRUE(white != firstWhite);
}

/* RAW-LEVELS-AUTO-DETECT-1 r15 (sol r14 B1): an ordinary range-limited export never removes a frame outside its range.
 * Export both frames at 6000, then an ordinary export at 5000 with --max-frames 1. On bda35c09 the second run logged
 * frames_removed=2 and left ONE frame (the user's frame 2 was gone). Now frame 2 stays with its 6000 white, no record
 * vouches for the folder, and a later --resume of the whole range at 5000 rewrites both frames (one white). */
TEST(BatchRunnerCli, R15B1_ARangeLimitedExportKeepsFramesOutsideItsRange)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString clip = fixtureCopyNamed(dir, QStringLiteral("levels"));
    ASSERT_TRUE(!clip.isEmpty());
    const QString out = QDir(dir.path()).filePath(QStringLiteral("out"));
    const QString folder = QDir(out).filePath(QStringLiteral("levels"));
    const QString record = QDir(folder).filePath(QStringLiteral("levels.rawlevels"));
    const QString first = QDir(dir.path()).filePath(QStringLiteral("first.marxml"));
    const QString second = QDir(dir.path()).filePath(QStringLiteral("second.marxml"));
    ASSERT_TRUE(writeLevelsReceipt(first, 6000));
    ASSERT_TRUE(writeLevelsReceipt(second, 5000));
    ASSERT_EQ(0, runLevelsAttemptWith(clip, out, first, QDir(dir.path()).filePath(QStringLiteral("first.log")), false, 3));
    const QStringList names = QDir(folder).entryList(QStringList() << QStringLiteral("*.dng"), QDir::Files, QDir::Name);
    ASSERT_EQ(2, names.size());
    const long long firstWhite = dngWhiteLevel(QDir(folder).filePath(names.at(1)));
    ASSERT_TRUE(firstWhite > 0);
    const QString secondLog = QDir(dir.path()).filePath(QStringLiteral("second.log"));
    ASSERT_EQ(0, runLevelsAttemptWith(clip, out, second, secondLog, false, 1));
    const QStringList after = QDir(folder).entryList(QStringList() << QStringLiteral("*.dng"), QDir::Files, QDir::Name);
    std::printf("[raw-levels] R15B1 frames after the one-frame export=%d record=%d\n", static_cast<int>(after.size()),
                QFileInfo::exists(record) ? 1 : 0);
    ASSERT_EQ(2, after.size());
    ASSERT_EQ(firstWhite, dngWhiteLevel(QDir(folder).filePath(names.at(1)))); // the unrequested frame is untouched
    ASSERT_TRUE(!readText(secondLog).contains(QStringLiteral("frames_removed=2")));
    ASSERT_TRUE(readText(secondLog).contains(QStringLiteral(" withheld frames_kept_outside_range=1 ")));
    ASSERT_TRUE(!QFileInfo::exists(record));
    const QString thirdLog = QDir(dir.path()).filePath(QStringLiteral("third.log"));
    ASSERT_EQ(0, runLevelsAttemptWith(clip, out, second, thirdLog, true, 3));
    ASSERT_TRUE(!readText(thirdLog).contains(QStringLiteral(" already_complete ")));
    long long white = -1;
    ASSERT_TRUE(folderHasOneWhite(folder, "R15B1 resume", &white));
    ASSERT_EQ(2, QDir(folder).entryList(QStringList() << QStringLiteral("*.dng"), QDir::Files).size());
    ASSERT_TRUE(white != firstWhite);
}

namespace {
/* the levels receipt with another dual ISO mode (the fixture receipt carries <dualIso>2</dualIso>, preview) */
bool writeLevelsReceiptDualIso(const QString &path, int white, int dualIso)
{
    if( !writeLevelsReceipt(path, white) ) return false;
    QByteArray text;
    {
        QFile f(path);
        if( !f.open(QIODevice::ReadOnly) ) return false;
        text = f.readAll();
    }
    if( !text.contains("<dualIso>2</dualIso>") ) return false;
    text.replace("<dualIso>2</dualIso>", "<dualIso>" + QByteArray::number(dualIso) + "</dualIso>");
    QFile f(path);
    if( !f.open(QIODevice::WriteOnly | QIODevice::Truncate) ) return false;
    return f.write(text) == text.size();
}
}

/* r15 (sol r14 B2): the levels record names the dual ISO mode, which changes the levels the DNG writer publishes
 * (llrawproc rescales the range and sets dng_black_level / dng_white_level). Export both frames with dual ISO preview at
 * RAW 2048/6000, then --resume the same RAW pair with dual ISO off. On bda35c09 the record was identical and the resume
 * reported already_complete over frames written with the other mode. */
TEST(BatchRunnerCli, R15B2_AResumeAfterTheDualIsoModeChangesCreditsNothing)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString clip = fixtureCopyNamed(dir, QStringLiteral("levels"));
    ASSERT_TRUE(!clip.isEmpty());
    const QString out = QDir(dir.path()).filePath(QStringLiteral("out"));
    const QString folder = QDir(out).filePath(QStringLiteral("levels"));
    const QString first = QDir(dir.path()).filePath(QStringLiteral("first.marxml"));
    const QString second = QDir(dir.path()).filePath(QStringLiteral("second.marxml"));
    ASSERT_TRUE(writeLevelsReceipt(first, 6000));
    ASSERT_TRUE(writeLevelsReceiptDualIso(second, 6000, 0));
    ASSERT_EQ(0, runLevelsAttempt(clip, out, first, QDir(dir.path()).filePath(QStringLiteral("first.log"))));
    ASSERT_EQ(2, QDir(folder).entryList(QStringList() << QStringLiteral("*.dng"), QDir::Files).size());
    // control: the same receipt again is complete
    const QString againLog = QDir(dir.path()).filePath(QStringLiteral("again.log"));
    ASSERT_EQ(0, runLevelsAttempt(clip, out, first, againLog));
    ASSERT_TRUE(readText(againLog).contains(QStringLiteral(" already_complete ")));
    const QString secondLog = QDir(dir.path()).filePath(QStringLiteral("second.log"));
    ASSERT_EQ(0, runLevelsAttempt(clip, out, second, secondLog));
    const QString text = readText(secondLog);
    std::printf("[raw-levels] R15B2 already_complete=%d\n", text.contains(QStringLiteral(" already_complete ")) ? 1 : 0);
    ASSERT_TRUE(!text.contains(QStringLiteral(" already_complete ")));
    ASSERT_TRUE(text.contains(QStringLiteral(" levels_changed=differs")));
    long long white = -1;
    ASSERT_TRUE(folderHasOneWhite(folder, "R15B2", &white));
}

/* r15 (sol r14 B3): one CDNG attempt per clip folder. While another attempt holds <out>/<clip>.rawlevels.lock (here this
 * test process, standing in for a concurrent export), an attempt fails the clip before it reads, removes or writes
 * anything. On bda35c09 the second attempt removed the 6000 frames and record and rewrote the folder at 5000 under the
 * first attempt's feet. After the lock is released the same attempt runs. */
TEST(BatchRunnerCli, R15B3_AnAttemptNeverWritesBesideAnotherLiveAttempt)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString clip = fixtureCopyNamed(dir, QStringLiteral("levels"));
    ASSERT_TRUE(!clip.isEmpty());
    const QString out = QDir(dir.path()).filePath(QStringLiteral("out"));
    const QString folder = QDir(out).filePath(QStringLiteral("levels"));
    const QString record = QDir(folder).filePath(QStringLiteral("levels.rawlevels"));
    const QString first = QDir(dir.path()).filePath(QStringLiteral("first.marxml"));
    const QString second = QDir(dir.path()).filePath(QStringLiteral("second.marxml"));
    ASSERT_TRUE(writeLevelsReceipt(first, 6000));
    ASSERT_TRUE(writeLevelsReceipt(second, 5000));
    ASSERT_EQ(0, runLevelsAttempt(clip, out, first, QDir(dir.path()).filePath(QStringLiteral("first.log"))));
    long long firstWhite = -1;
    ASSERT_TRUE(folderHasOneWhite(folder, "R15B3 first", &firstWhite));
    const QString recordBefore = readText(record);
    ASSERT_TRUE(!recordBefore.isEmpty());
    const QString busyLog = QDir(dir.path()).filePath(QStringLiteral("busy.log"));
    int busyExit = 0;
    {
        QLockFile held(BatchRunner::clipFolderLockPath(out, QStringLiteral("levels")));
        held.setStaleLockTime(0);
        ASSERT_TRUE(held.tryLock(0));
        busyExit = runLevelsAttemptWith(clip, out, second, busyLog, false, 3);
    }
    std::printf("[raw-levels] R15B3 busy exit=%d\n", busyExit);
    ASSERT_TRUE(busyExit != 0);
    ASSERT_TRUE(readText(busyLog).contains(QStringLiteral("output folder busy")));
    long long white = -1;
    ASSERT_TRUE(folderHasOneWhite(folder, "R15B3 busy", &white));
    ASSERT_EQ(firstWhite, white);
    ASSERT_EQ(2, QDir(folder).entryList(QStringList() << QStringLiteral("*.dng"), QDir::Files).size());
    ASSERT_TRUE(readText(record) == recordBefore);
    // released: the same attempt runs, and leaves no lock file behind
    ASSERT_EQ(0, runLevelsAttemptWith(clip, out, second, QDir(dir.path()).filePath(QStringLiteral("free.log")), false, 3));
    ASSERT_TRUE(folderHasOneWhite(folder, "R15B3 free", &white));
    ASSERT_TRUE(white != firstWhite);
    ASSERT_TRUE(!QFileInfo::exists(BatchRunner::clipFolderLockPath(out, QStringLiteral("levels"))));
}

/* r16 (adversary dcdaa39e A5): one clip folder, one lock, whatever path reaches it. <outB>/levels is a junction to
 * <real>/levels; an export to <real> holds <real>/levels.rawlevels.lock (here this test process). On dcdaa39e an export
 * to <outB> took its own <outB>/levels.rawlevels.lock and rewrote the shared folder at 5000 under the holder's feet. */
TEST(BatchRunnerCli, R16A5_AJunctionedClipFolderSharesTheLockOfItsTarget)
{
#ifdef _WIN32
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString clip = fixtureCopyNamed(dir, QStringLiteral("levels"));
    ASSERT_TRUE(!clip.isEmpty());
    const QString real = QDir(dir.path()).filePath(QStringLiteral("real"));
    const QString outB = QDir(dir.path()).filePath(QStringLiteral("outB"));
    const QString folder = QDir(real).filePath(QStringLiteral("levels"));
    const QString junction = QDir(outB).filePath(QStringLiteral("levels"));
    const QString first = QDir(dir.path()).filePath(QStringLiteral("first.marxml"));
    const QString second = QDir(dir.path()).filePath(QStringLiteral("second.marxml"));
    ASSERT_TRUE(writeLevelsReceipt(first, 6000));
    ASSERT_TRUE(writeLevelsReceipt(second, 5000));
    ASSERT_EQ(0, runLevelsAttempt(clip, real, first, QDir(dir.path()).filePath(QStringLiteral("first.log"))));
    long long firstWhite = -1;
    ASSERT_TRUE(folderHasOneWhite(folder, "R16A5 first", &firstWhite));
    ASSERT_TRUE(QDir().mkpath(outB));
    QProcess mklink;
    mklink.start(QStringLiteral("cmd.exe"), QStringList() << QStringLiteral("/c") << QStringLiteral("mklink")
                 << QStringLiteral("/J") << QDir::toNativeSeparators(junction) << QDir::toNativeSeparators(folder));
    ASSERT_TRUE(mklink.waitForFinished(30000));
    ASSERT_EQ(0, mklink.exitCode());
    ASSERT_TRUE(QFileInfo::exists(QDir(junction).filePath(QStringLiteral("levels.rawlevels"))));
    const QString busyLog = QDir(dir.path()).filePath(QStringLiteral("busy.log"));
    int busyExit = 0;
    {
        QLockFile held(BatchRunner::clipFolderLockPath(real, QStringLiteral("levels")));
        held.setStaleLockTime(0);
        ASSERT_TRUE(held.tryLock(0));
        busyExit = runLevelsAttemptWith(clip, outB, second, busyLog, false, 3);
    }
    long long white = -1;
    const bool oneWhite = folderHasOneWhite(folder, "R16A5 busy", &white);
    std::printf("[raw-levels] R16A5 junction busy exit=%d white=%lld first=%lld\n", busyExit, white, firstWhite);
    QDir().rmdir(junction); // the link only; the target folder stays
    ASSERT_TRUE(busyExit != 0);
    ASSERT_TRUE(readText(busyLog).contains(QStringLiteral("output folder busy")));
    ASSERT_TRUE(oneWhite);
    ASSERT_EQ(firstWhite, white);
#endif
}

/* adversary e542ecc0 A4: QCommandLineParser takes "-o=<path>", "-o<path>" and "-i=<path>" as --output / --input, so
 * the --job guard refuses those spellings too (exit 2); a short option that is not -i/-o (-r=) is left to the parser. */
TEST(BatchRunnerCli, AJobWithAShortInputOrOutputSpellingIsRefused)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString good = QDir(dir.path()).filePath(QStringLiteral("good.json"));
    QJsonObject o;
    o.insert(QStringLiteral("schema"), QStringLiteral("mlvapp.batch-job/1"));
    o.insert(QStringLiteral("clips"), QJsonArray{ tinyClip() });
    o.insert(QStringLiteral("output"), QDir(dir.path()).filePath(QStringLiteral("out")));
    o.insert(QStringLiteral("maxFrames"), 1);
    ASSERT_TRUE(writeJsonFile(good, o));
    BatchCliScope scope{QString()};
    const QStringList refused = { QStringLiteral("-o=C:/ignored"), QStringLiteral("-i=C:/other"),
                                  QStringLiteral("-oC:/ignored"), QStringLiteral("-hi"), QStringLiteral("-ho=C:/x") };
    for( const QString &spelling : refused )
    {
        QStringList args = { QStringLiteral("MLVApp"), QStringLiteral("--batch"), QStringLiteral("--job"), good, spelling };
        ASSERT_EQ(2, BatchRunner::expandJobArguments(&args));
        BatchContext::setJob(BatchJob());
    }
    QStringList receiptShort = { QStringLiteral("MLVApp"), QStringLiteral("--batch"), QStringLiteral("--job"), good,
                                 QStringLiteral("-r=") + tinyReceipt() };
    ASSERT_EQ(0, BatchRunner::expandJobArguments(&receiptShort));
    ASSERT_TRUE(BatchContext::hasJob());
}

namespace {
QString writeOneClipJob(const QTemporaryDir &dir, const QString &leaf)
{
    const QString path = QDir(dir.path()).filePath(leaf);
    QJsonObject o;
    o.insert(QStringLiteral("schema"), QStringLiteral("mlvapp.batch-job/1"));
    o.insert(QStringLiteral("clips"), QJsonArray{ tinyClip() });
    o.insert(QStringLiteral("output"), QDir(dir.path()).filePath(QStringLiteral("out")));
    o.insert(QStringLiteral("maxFrames"), 1);
    return writeJsonFile(path, o) ? path : QString();
}

/* The expanded arguments as main.cpp's parser reads them: exactly one --input and one --output. */
bool expandedHasOneInputAndOutput(const QStringList &expanded)
{
    QCommandLineParser p;
    BatchRunner::addBatchOptionShapes(&p);
    if( !p.parse(expanded) ) return false;
    return p.values(QStringLiteral("input")).size() == 1 && p.values(QStringLiteral("output")).size() == 1;
}
}

/* fable B1, opus B1, sol B3, adversary 60271cc7 A1: the --job gate scanned raw strings, so an option's VALUE shaped
 * like a flag (--log -out.log, --log --progress-json) was read as a flag: a valid job was refused, or JSON mode was
 * switched on for a log file name. The gate now reads the parse main.cpp's parser makes. A real --input / --output /
 * second --job / -o is still refused, and the expansion goes in before any "--". */
TEST(BatchRunnerCli, AJobGateNeverReadsAnOptionValueAsAnOption)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString good = writeOneClipJob(dir, QStringLiteral("good.json"));
    ASSERT_TRUE(!good.isEmpty());
    BatchCliScope scope{QString()};
    const QStringList head = { QStringLiteral("MLVApp"), QStringLiteral("--batch"), QStringLiteral("--job"), good };
    const QList<QStringList> valueRows = {
        { QStringLiteral("--log"), QStringLiteral("-out.log") },
        { QStringLiteral("--receipt"), QStringLiteral("-old.marxml") },
        { QStringLiteral("--log"), QStringLiteral("--job=other.json") },
        { QStringLiteral("--log"), QStringLiteral("--progress-json") },
        { QStringLiteral("--log"), QStringLiteral("--input") },
        { QStringLiteral("--log"), QStringLiteral("--") },
        { QStringLiteral("--log=--output") },
    };
    for( const QStringList &row : valueRows )
    {
        QStringList args = head + row;
        ASSERT_TRUE(!BatchRunner::progressJsonRequested(args));
        ASSERT_EQ(0, BatchRunner::expandJobArguments(&args));
        ASSERT_TRUE(BatchContext::hasJob());
        ASSERT_TRUE(expandedHasOneInputAndOutput(args));
        BatchContext::setJob(BatchJob());
    }
    const QList<QStringList> refusedRows = {
        { QStringLiteral("--input"), tinyClip() },
        { QStringLiteral("--output=") + QDir(dir.path()).filePath(QStringLiteral("other")) },
        { QStringLiteral("--job=") + good },
        { QStringLiteral("-o"), dir.path() },
    };
    for( const QStringList &row : refusedRows )
    {
        QStringList args = head + row;
        ASSERT_EQ(2, BatchRunner::expandJobArguments(&args));
        BatchContext::setJob(BatchJob());
    }
    ASSERT_TRUE(BatchRunner::progressJsonRequested(head + QStringList{ QStringLiteral("--progress-json") }));
    /* everything after "--" is positional: the job's flags go in where --job was, before it */
    QStringList dashed = head + QStringList{ QStringLiteral("--"), QStringLiteral("positional") };
    ASSERT_EQ(0, BatchRunner::expandJobArguments(&dashed));
    ASSERT_TRUE(dashed.indexOf(QStringLiteral("--input")) >= 0);
    ASSERT_TRUE(dashed.indexOf(QStringLiteral("--input")) < dashed.indexOf(QStringLiteral("--")));
    ASSERT_TRUE(expandedHasOneInputAndOutput(dashed));
    BatchContext::setJob(BatchJob());
}

/* FIX-ROUND-CLASS-SWEEP-1 item 4: the gate against an exact oracle on generated argument lists. Each item is a
 * value option with a flag-shaped value, a flag, or a real input / output / second job; the job token is put at a
 * random item boundary. Oracle: refused (2) iff a real item is present; JSON mode iff a --progress-json FLAG is. */
TEST(BatchRunnerCli, AJobGateMatchesAnExactOracleOnGeneratedArguments)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString good = writeOneClipJob(dir, QStringLiteral("good.json"));
    ASSERT_TRUE(!good.isEmpty());
    BatchCliScope scope{QString()};
    const QStringList valueOptions = { QStringLiteral("--log"), QStringLiteral("--receipt"), QStringLiteral("-r"),
                                       QStringLiteral("--max-frames"), QStringLiteral("--rendered-ffmpeg"),
                                       QStringLiteral("--cdng-codec") };
    const QStringList flagShapedValues = { QStringLiteral("--input"), QStringLiteral("--output"), QStringLiteral("-o"),
                                           QStringLiteral("-i"), QStringLiteral("--job"), QStringLiteral("--job=x.json"),
                                           QStringLiteral("--progress-json"), QStringLiteral("--"), QStringLiteral("-hi"),
                                           QStringLiteral("-o=C:/x"), QStringLiteral("--input=y"), QStringLiteral("-") };
    const QStringList flags = { QStringLiteral("--verbose"), QStringLiteral("--skip-errors"), QStringLiteral("--resume"),
                                QStringLiteral("--progress-json") };
    const QList<QStringList> realItems = {
        { QStringLiteral("--input"), tinyClip() },
        { QStringLiteral("--output"), dir.path() },
        { QStringLiteral("--job=") + good },
        { QStringLiteral("-o"), dir.path() },
        { QStringLiteral("-i=") + tinyClip() },
    };
    std::mt19937 rng(965);
    auto pick = [&rng](int n) { return (int)(rng() % (unsigned)n); };
    int refusedSeen = 0, acceptedSeen = 0, jsonSeen = 0;
    for( int iter = 0; iter < 400; ++iter )
    {
        QList<QStringList> items;
        bool expectRefused = false, expectJson = false;
        const int count = pick(5);
        for( int k = 0; k < count; ++k )
        {
            const int kind = pick(10);
            if( kind < 6 )
                items << QStringList{ valueOptions.at(pick(valueOptions.size())),
                                      flagShapedValues.at(pick(flagShapedValues.size())) };
            else if( kind < 9 )
            {
                const QString f = flags.at(pick(flags.size()));
                if( f == QStringLiteral("--progress-json") ) expectJson = true;
                items << QStringList{ f };
            }
            else
            {
                items << realItems.at(pick(realItems.size()));
                expectRefused = true;
            }
        }
        items.insert(pick(items.size() + 1), QStringList{ QStringLiteral("--job"), good });
        QStringList args = { QStringLiteral("MLVApp"), QStringLiteral("--batch") };
        for( const QStringList &item : items ) args += item;
        ASSERT_EQ(expectJson, BatchRunner::progressJsonRequested(args));
        const QStringList original = args;
        const int got = BatchRunner::expandJobArguments(&args);
        if( got != (expectRefused ? 2 : 0) )
            fprintf(stderr, "oracle mismatch at %d: %s\n", iter, qPrintable(original.join(QLatin1Char(' '))));
        ASSERT_EQ(expectRefused ? 2 : 0, got);
        if( !expectRefused ) ASSERT_TRUE(expandedHasOneInputAndOutput(args));
        BatchContext::setJob(BatchJob());
        expectRefused ? ++refusedSeen : ++acceptedSeen;
        if( expectJson ) ++jsonSeen;
    }
    ASSERT_TRUE(refusedSeen > 20 && acceptedSeen > 20 && jsonSeen > 20); /* the generator covers every class */
}

/* fable B2, opus B2, sol B4, adversary 60271cc7 A3: the rendered partial's whole-path cap was 4095 on every POSIX
 * system; macOS limits a path to 1024 bytes with its NUL. The cap is the platform limit less one. */
TEST(BatchRunnerCli, ARenderedPartialFitsAMacOsPathMax)
{
    ASSERT_EQ(1023, BatchRunner::renderedPartialPathMaxBytes(1024));
    ASSERT_EQ(4095, BatchRunner::renderedPartialPathMaxBytes(4096));
    QString d = QStringLiteral("/");
    for( int i = 0; i < 3; ++i ) d += QString(250, QLatin1Char('d')) + QStringLiteral("/");
    d += QString(248, QLatin1Char('e'));
    const QString finalPath = d + QStringLiteral("/a.mp4");
    ASSERT_EQ(1008, (int)finalPath.toUtf8().size());
    const QString partial =
        BatchRunner::renderedPartialCandidateWithin(finalPath, 4242, 1, BatchRunner::renderedPartialPathMaxBytes(1024));
    ASSERT_TRUE(partial.toUtf8().size() <= 1023);
    ASSERT_TRUE(partial.startsWith(d + QStringLiteral("/")));
    ASSERT_TRUE(partial.endsWith(QStringLiteral(".~4242-1.mp4")));
}

#ifdef Q_OS_UNIX
/* sol B1: a re-export replaced a 0600 final with a 0644 one (the partial was created 0666 under the umask), so a
 * private frame became world-readable. An existing final's mode is kept; a new final still gets the umask's mode. */
TEST(BatchRunnerCli, AReExportKeepsAnExistingFinalsMode)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const mode_t oldMask = umask(022);
    auto exportOver = [&](const QByteArray &finalName) {
        char *partial = nullptr;
        FILE *f = dngOpenPartial(finalName.constData(), &partial);
        if( !f ) return false;
        fputs("frame", f);
        return dngCommitPartial(f, partial, finalName.constData(), 0) == 0;
    };
    auto modeOf = [](const QByteArray &name) {
        struct stat st;
        return stat(name.constData(), &st) == 0 ? (int)(st.st_mode & 07777) : -1;
    };
    const mode_t modes[] = { 0600, 0640 };
    for( mode_t mode : modes )
    {
        const QByteArray finalName = QDir(dir.path()).filePath(QStringLiteral("A_%1.dng").arg((int)mode)).toUtf8();
        {
            QFile f(QString::fromUtf8(finalName));
            ASSERT_TRUE(f.open(QIODevice::WriteOnly));
            f.write("old");
        }
        ASSERT_EQ(0, chmod(finalName.constData(), mode));
        ASSERT_TRUE(exportOver(finalName));
        ASSERT_EQ((int)mode, modeOf(finalName));
        ASSERT_EQ(5, (int)QFileInfo(QString::fromUtf8(finalName)).size());
    }
    const QByteArray fresh = QDir(dir.path()).filePath(QStringLiteral("A_new.dng")).toUtf8();
    ASSERT_TRUE(exportOver(fresh));
    ASSERT_EQ(0644, modeOf(fresh));
    umask(oldMask);
}
#endif

#ifdef Q_OS_UNIX
/* adversary e542ecc0 A5: the json's input. A folder the exporter may write and search but not read (0300) holds a
 * final that fits PATH_MAX; its partial does not, so the partial is addressed relative to the folder. Opening the
 * folder O_RDONLY failed with EACCES and was reported as ENAMETOOLONG: the frame was lost. A folder that may not be
 * written (0500) still fails, with its real errno. */
TEST(BatchRunnerCli, AFinalPathThatFitsPathMaxIsWrittenIntoAWriteSearchOnlyFolder)
{
    if( geteuid() == 0 ) return; /* root reads every folder: there is no EACCES to show */
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    if( pathconf(QFile::encodeName(dir.path()).constData(), _PC_PATH_MAX) != 4096 ) /* adversary 86382f40 A5 */
        SKIP_TEST("the fixture needs a 4096-byte PATH_MAX");
    QString deep = dir.path();
    while( deep.toUtf8().size() + 251 < 4075 )
        deep += QStringLiteral("/") + QString(250, QLatin1Char('d'));
    deep += QStringLiteral("/") + QString(4075 - deep.toUtf8().size() - 1, QLatin1Char('e'));
    ASSERT_TRUE(QDir().mkpath(deep));
    const QByteArray deepBytes = deep.toUtf8();
    const QByteArray finalName = (deep + QStringLiteral("/A_000000.dng")).toUtf8();
    ASSERT_TRUE(finalName.size() < 4096);
    ASSERT_EQ(0, chmod(deepBytes.constData(), 0300));
    char *partial = nullptr;
    FILE *f = dngOpenPartial(finalName.constData(), &partial);
    if( f == nullptr ) chmod(deepBytes.constData(), 0700);
    ASSERT_TRUE(f != nullptr);
    fputs("frame", f);
    ASSERT_EQ(0, dngCommitPartial(f, partial, finalName.constData(), 0));
    struct stat st;
    ASSERT_EQ(0, stat(finalName.constData(), &st));
    ASSERT_EQ(5, (int)st.st_size);

    ASSERT_EQ(0, unlink(finalName.constData()));
    ASSERT_EQ(0, chmod(deepBytes.constData(), 0500));
    partial = nullptr;
    errno = 0;
    FILE *g = dngOpenPartial(finalName.constData(), &partial);
    const int deniedErrno = errno;
    chmod(deepBytes.constData(), 0700);
    ASSERT_TRUE(g == nullptr);
    ASSERT_EQ(EACCES, deniedErrno);
}
#endif

/* ---- r17b: adversary pass 9d33bd0c (r17) A1-A3 pipeline RED rows ----------------------------------------------------- */

/* r17b A1: an existing properties file that cannot be opened is unreadable (not absent, so no record may vouch), and a
 * folder whose DNG frames carry mixed WhiteLevels (ABA properties change) is never credited as already_complete. */
TEST(BatchRunnerCli, R17bA1_AnUnreadablePropertiesFileAndMixedDngLevelsVoidCredit)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString props = QDir(dir.path()).filePath(QStringLiteral("mlv-dng-params.txt"));
    {
        QFile f(props);
        ASSERT_TRUE(f.open(QIODevice::WriteOnly));
        f.write("BlackLevel = 2048\nWhiteLevel = 5000\n");
    }
    std::string lockedDigest;
#ifdef Q_OS_WIN
    const HANDLE locked = CreateFileW(reinterpret_cast<const wchar_t *>(QDir::toNativeSeparators(props).utf16()),
                                      GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    ASSERT_TRUE(locked != INVALID_HANDLE_VALUE);
    lockedDigest = BatchRunner::dngPropertiesDigestForPath(props);
    CloseHandle(locked);
#else
    if( geteuid() != 0 )
    {
        ASSERT_EQ(0, chmod(QFile::encodeName(props).constData(), 0000));
        lockedDigest = BatchRunner::dngPropertiesDigestForPath(props);
        chmod(QFile::encodeName(props).constData(), 0644);
    }
    else
    {
        lockedDigest = "unreadable";
    }
#endif
    std::printf("[R17bA1] unreadable props digest=\"%s\"\n", lockedDigest.c_str());
    ASSERT_EQ(std::string("unreadable"), lockedDigest);

    /* Mixed DNG levels under a 6000 record (simulating an ABA properties override on frame 1): --resume must not
     * credit the mixed folder as already_complete. */
    const QString clip = fixtureCopyNamed(dir, QStringLiteral("levels"));
    ASSERT_TRUE(!clip.isEmpty());
    const QString out = QDir(dir.path()).filePath(QStringLiteral("out"));
    const QString otherOut = QDir(dir.path()).filePath(QStringLiteral("otherOut"));
    const QString folder = QDir(out).filePath(QStringLiteral("levels"));
    const QString otherFolder = QDir(otherOut).filePath(QStringLiteral("levels"));
    const QString r6000 = QDir(dir.path()).filePath(QStringLiteral("r6000.marxml"));
    const QString r5000 = QDir(dir.path()).filePath(QStringLiteral("r5000.marxml"));
    ASSERT_TRUE(writeLevelsReceipt(r6000, 6000));
    ASSERT_TRUE(writeLevelsReceipt(r5000, 5000));
    ASSERT_EQ(0, runLevelsAttempt(clip, out, r6000, QDir(dir.path()).filePath(QStringLiteral("run1.log"))));
    ASSERT_EQ(0, runLevelsAttempt(clip, otherOut, r5000, QDir(dir.path()).filePath(QStringLiteral("run2.log"))));
    const QStringList names = QDir(folder).entryList(QStringList() << QStringLiteral("*.dng"), QDir::Files, QDir::Name);
    ASSERT_EQ(2, names.size());
    const QString frame1 = QDir(folder).filePath(names.at(1));
    ASSERT_TRUE(QFile::remove(frame1));
    ASSERT_TRUE(QFile::copy(QDir(otherFolder).filePath(names.at(1)), frame1));

    const QString resumeLog = QDir(dir.path()).filePath(QStringLiteral("resume.log"));
    ASSERT_EQ(0, runLevelsAttempt(clip, out, r6000, resumeLog));
    const QString text = readText(resumeLog);
    std::printf("[R17bA1] resume already_complete=%d\n", text.contains(QStringLiteral(" already_complete ")) ? 1 : 0);
    ASSERT_TRUE(!text.contains(QStringLiteral(" already_complete ")));
    long long white = -1;
    ASSERT_TRUE(folderHasOneWhite(folder, "R17bA1", &white));
}

/* r17b A2: when the stale record cannot be removed, withdrawing only frame 0 still let a subsequent --resume with
 * cutIn=2, cutOut=2 credit frame 1 (exported=0, already_complete). The withdrawal must clear every exported frame in
 * the range so no sub-range resume credits tainted frames. */
TEST(BatchRunnerCli, R17bA2_HeldRecordWithdrawalClearsEveryExportedFrame)
{
#ifndef Q_OS_WIN
    SKIP_TEST("holds the record open with Windows share modes");
#else
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString clip = fixtureCopyNamed(dir, QStringLiteral("levels"));
    ASSERT_TRUE(!clip.isEmpty());
    const QString out = QDir(dir.path()).filePath(QStringLiteral("out"));
    const QString folder = QDir(out).filePath(QStringLiteral("levels"));
    const QString record = QDir(folder).filePath(QStringLiteral("levels.rawlevels"));
    const QString r6000 = QDir(dir.path()).filePath(QStringLiteral("r6000.marxml"));
    ASSERT_TRUE(writeLevelsReceipt(r6000, 6000));
    ASSERT_EQ(0, runLevelsAttempt(clip, out, r6000, QDir(dir.path()).filePath(QStringLiteral("first.log"))));
    const QStringList names = QDir(folder).entryList(QStringList() << QStringLiteral("*.dng"), QDir::Files, QDir::Name);
    ASSERT_EQ(2, names.size());
    QStringList framePaths;
    for( const QString &name : names ) framePaths << QDir(folder).filePath(name);

    const HANDLE held = holdReadOnlyShare(record);
    ASSERT_TRUE(held != INVALID_HANDLE_VALUE);
    QString withdrawError;
    const int outcome = BatchRunner::withdrawStaleLevelsRecord(out, QStringLiteral("levels"), record, framePaths, &withdrawError);
    CloseHandle(held);
    std::printf("[R17bA2] outcome=%d frame1Exists=%d\n", outcome, QFileInfo::exists(framePaths.at(1)) ? 1 : 0);
    ASSERT_EQ(1, outcome); // FirstFrameRemoved / range cleared

    /* Write receipt with cutIn=2, cutOut=2 and resume: must NOT report already_complete over frame 1. */
    const QString cut2 = QDir(dir.path()).filePath(QStringLiteral("cut2.marxml"));
    {
        QByteArray xml = readText(r6000).toUtf8();
        xml.replace("</receipt>", "    <cutIn>2</cutIn>\n    <cutOut>2</cutOut>\n</receipt>");
        QFile f(cut2);
        ASSERT_TRUE(f.open(QIODevice::WriteOnly));
        ASSERT_EQ(xml.size(), f.write(xml));
    }
    const QString resumeLog = QDir(dir.path()).filePath(QStringLiteral("resume_cut2.log"));
    ASSERT_EQ(0, runLevelsAttempt(clip, out, cut2, resumeLog));
    const QString text = readText(resumeLog);
    std::printf("[R17bA2] cut2 resume already_complete=%d\n", text.contains(QStringLiteral(" already_complete ")) ? 1 : 0);
    ASSERT_TRUE(!text.contains(QStringLiteral(" already_complete ")));
    ASSERT_TRUE(text.contains(QStringLiteral("DONE levels exported=1")));
#endif
}

/* r17b A3: exporting levels.rawlevels.lock.MLV and levels.MLV to the same output root must not collide between the
 * first clip's output folder and the second clip's folder lock. */
TEST(BatchRunnerCli, R17bA3_ClipNamedLikeALockFileNeverCollidesWithAnotherClip)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString lockNamedClip = fixtureCopyNamed(dir, QStringLiteral("levels.rawlevels.lock"));
    const QString normalClip = fixtureCopyNamed(dir, QStringLiteral("levels"));
    ASSERT_TRUE(!lockNamedClip.isEmpty() && !normalClip.isEmpty());
    const QString out = QDir(dir.path()).filePath(QStringLiteral("out"));
    const int firstExit = runLevelsAttemptWith(lockNamedClip, out, tinyReceipt(),
                                               QDir(dir.path()).filePath(QStringLiteral("first.log")), false, 1);
    const int secondExit = runLevelsAttemptWith(normalClip, out, tinyReceipt(),
                                                QDir(dir.path()).filePath(QStringLiteral("second.log")), false, 1);
    std::printf("[R17bA3] lockNamedExit=%d normalExit=%d\n", firstExit, secondExit);
    ASSERT_EQ(0, firstExit);
    ASSERT_EQ(0, secondExit);
}

/* ---- r18: Codex K6 blocker 1 (--resume must verify DNG levels against the expected pair) ---------------------------- */

/* r18 K1: self-consistency across credited frames lets a single wrong DNG (1-frame --resume) or a uniformly wrong
 * prefix (partial --resume) pass under a matching .rawlevels record. Verify against the expected (black, white) pair. */
TEST(BatchRunnerCli, R18K1_SingleFrameAndUniformlyWrongPrefixRejectedOnResume)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString clip = fixtureCopyNamed(dir, QStringLiteral("levels"));
    ASSERT_TRUE(!clip.isEmpty());
    const QString r6000 = QDir(dir.path()).filePath(QStringLiteral("r6000.marxml"));
    const QString r5000 = QDir(dir.path()).filePath(QStringLiteral("r5000.marxml"));
    ASSERT_TRUE(writeLevelsReceipt(r6000, 6000));
    ASSERT_TRUE(writeLevelsReceipt(r5000, 5000));

    /* Case 1: 1-frame --resume where frame 0 on disk was overwritten with a 5000 DNG under a 6000 record. */
    const QString out1 = QDir(dir.path()).filePath(QStringLiteral("out1"));
    const QString other1 = QDir(dir.path()).filePath(QStringLiteral("other1"));
    const QString folder1 = QDir(out1).filePath(QStringLiteral("levels"));
    const QString otherFolder1 = QDir(other1).filePath(QStringLiteral("levels"));
    ASSERT_EQ(0, runLevelsAttemptWith(clip, out1, r6000, QDir(dir.path()).filePath(QStringLiteral("out1_first.log")), true, 1));
    ASSERT_EQ(0, runLevelsAttemptWith(clip, other1, r5000, QDir(dir.path()).filePath(QStringLiteral("other1_first.log")), false, 1));
    const QString frame0Name = QDir(folder1).entryList(QStringList() << QStringLiteral("*.dng"), QDir::Files, QDir::Name).first();
    const long long expectedWhite = dngWhiteLevel(QDir(folder1).filePath(frame0Name));
    const long long wrongWhite = dngWhiteLevel(QDir(otherFolder1).filePath(frame0Name));
    ASSERT_TRUE(expectedWhite > 0 && wrongWhite > 0 && expectedWhite != wrongWhite);
    ASSERT_TRUE(QFile::remove(QDir(folder1).filePath(frame0Name)));
    ASSERT_TRUE(QFile::copy(QDir(otherFolder1).filePath(frame0Name), QDir(folder1).filePath(frame0Name)));

    const QString resume1Log = QDir(dir.path()).filePath(QStringLiteral("resume1.log"));
    ASSERT_EQ(0, runLevelsAttemptWith(clip, out1, r6000, resume1Log, true, 1));
    const QString text1 = readText(resume1Log);
    std::printf("[R18K1] 1-frame resume already_complete=%d white=%lld (expect=%lld)\n",
                text1.contains(QStringLiteral(" already_complete ")) ? 1 : 0,
                dngWhiteLevel(QDir(folder1).filePath(frame0Name)), expectedWhite);
    ASSERT_TRUE(!text1.contains(QStringLiteral(" already_complete ")));
    ASSERT_EQ(expectedWhite, dngWhiteLevel(QDir(folder1).filePath(frame0Name)));

    /* Case 2: partial --resume where frame 0 is uniformly wrong (5000) and frame 1 is missing under a 6000 record. */
    const QString out2 = QDir(dir.path()).filePath(QStringLiteral("out2"));
    const QString folder2 = QDir(out2).filePath(QStringLiteral("levels"));
    ASSERT_EQ(0, runLevelsAttemptWith(clip, out2, r6000, QDir(dir.path()).filePath(QStringLiteral("out2_first.log")), true, 3));
    const QStringList names2 = QDir(folder2).entryList(QStringList() << QStringLiteral("*.dng"), QDir::Files, QDir::Name);
    ASSERT_EQ(2, names2.size());
    ASSERT_TRUE(QFile::remove(QDir(folder2).filePath(names2.at(0))));
    ASSERT_TRUE(QFile::remove(QDir(folder2).filePath(names2.at(1))));
    ASSERT_TRUE(QFile::copy(QDir(otherFolder1).filePath(frame0Name), QDir(folder2).filePath(names2.at(0))));

    const QString resume2Log = QDir(dir.path()).filePath(QStringLiteral("resume2.log"));
    ASSERT_EQ(0, runLevelsAttemptWith(clip, out2, r6000, resume2Log, true, 3));
    const QString text2 = readText(resume2Log);
    std::printf("[R18K1] partial resume advancing=%d\n", text2.contains(QStringLiteral(" advancing ")) ? 1 : 0);
    ASSERT_TRUE(!text2.contains(QStringLiteral(" advancing ")));
    long long actualWhite2 = -1;
    ASSERT_TRUE(folderHasOneWhite(folder2, "R18K1 partial", &actualWhite2));
    ASSERT_EQ(expectedWhite, actualWhite2);
}

/* ---- r19: Codex K6 delta (post-export Look Assist verification uses frozen pre-export levels) ------------------------ */

/* r19: headless Look Assist freezes frame-0 DNG overrides across the exported sequence; if mutable llrawproc levels
 * change during the export loop (simulated deterministically via the export-loop hook), post-export verification must
 * validate written DNGs against the frozen frame-0 pair (NOT the mutated post-export live levels), AND fail closed when
 * no frozen expected pair is available. */
namespace {
int s_r19MutatorCalls = 0;
int s_r19MutatedBlack = -1;
int s_r19MutatedWhite = -1;
QString s_r19DeleteFrameOnDone;
QString s_r19DeleteFolderDngsOnDone;

void mutateLiveRawLevelsAfterFrame0(mlvObject_t *mlvObject, int framesDone)
{
    if( !mlvObject || !mlvObject->llrawproc || framesDone < 1 ) return;
    ++s_r19MutatorCalls;
    mlvObject->llrawproc->dng_black_level += 111;
    mlvObject->llrawproc->dng_white_level += 2222;
    s_r19MutatedBlack = mlvObject->llrawproc->dng_black_level;
    s_r19MutatedWhite = mlvObject->llrawproc->dng_white_level;
}

void removeFrameOnPostExport(mlvObject_t * /*mlvObject*/, int framesDone)
{
    if( framesDone != -1 ) return;
    if( !s_r19DeleteFrameOnDone.isEmpty() )
        QFile::remove(s_r19DeleteFrameOnDone);
    if( !s_r19DeleteFolderDngsOnDone.isEmpty() )
    {
        for( const QString &name : QDir(s_r19DeleteFolderDngsOnDone).entryList(QStringList() << QStringLiteral("*.dng"), QDir::Files) )
            QFile::remove(QDir(s_r19DeleteFolderDngsOnDone).filePath(name));
    }
}

struct ExportLoopMutatorScope
{
    explicit ExportLoopMutatorScope(BatchRunner::ExportLoopMlvMutatorForTests fn)
    {
        s_r19MutatorCalls = 0;
        s_r19MutatedBlack = -1;
        s_r19MutatedWhite = -1;
        BatchRunner::setExportLoopMlvMutatorForTests(fn);
    }
    ~ExportLoopMutatorScope()
    {
        s_r19DeleteFrameOnDone.clear();
        s_r19DeleteFolderDngsOnDone.clear();
        BatchRunner::setExportLoopMlvMutatorForTests(nullptr);
    }
};

struct ExporterCaptureOverrideScope
{
    ExporterCaptureOverrideScope(int b, int w) { BatchRunner::setExporterCaptureOverrideForTests(true, b, w); }
    ~ExporterCaptureOverrideScope() { BatchRunner::setExporterCaptureOverrideForTests(false); }
};

bool computeIndependentLookAssistFrame0Oracle(const QString &clipPath,
                                              const QString &receiptPath,
                                              int *oracleBlack,
                                              int *oracleWhite)
{
    int err = 0;
    char errMsg[256] = { 0 };
    QByteArray clipBytes = clipPath.toLocal8Bit();
    mlvObject_t *mlvObj = initMlvObjectWithClip(clipBytes.data(), MLV_OPEN_FULL, &err, errMsg);
    if( !mlvObj || err != MLV_ERR_NONE ) { if( mlvObj ) freeMlvObject(mlvObj); return false; }
    processingObject_t *procObj = initProcessingObject();
    setMlvProcessing(mlvObj, procObj);
    disableMlvCaching(mlvObj);
    setMlvCpuCores(mlvObj, mlvappEffectiveWorkerThreadCount());
    ReceiptSettings receipt;
    QString loadErr;
    const rawlevels::Policy policy = rawlevels::importPolicy(true);
    if( !ReceiptLoader::loadFromFile(receiptPath, &receipt, &loadErr) )
    {
        freeMlvObject(mlvObj);
        freeProcessingObject(procObj);
        return false;
    }
    ReceiptApplier::applyToMlv(&receipt, mlvObj, procObj, &policy);
    const bool laApplied = ReceiptApplier::applyHeadlessLookAssist(&receipt, mlvObj, procObj, 0);
    const size_t w = static_cast<size_t>(getMlvWidth(mlvObj));
    const size_t h = static_cast<size_t>(getMlvHeight(mlvObj));
    uint16_t *buf = static_cast<uint16_t *>(std::malloc(w * h * 3u * sizeof(uint16_t)));
    setMlvAlwaysUseAmaze(mlvObj);
    llrpResetFpmStatus(mlvObj);
    llrpResetBpmStatus(mlvObj);
    llrpComputeStripesOn(mlvObj);
    mlvObj->current_cached_frame_active = 0;
    if( receipt.rawFixesEnabled() || laApplied ) mlvObj->llrawproc->fix_raw = 1;
    llrpSetChromaSmoothMode(mlvObj, 0);
    getMlvProcessedFrame16(mlvObj, 0, buf, mlvappEffectiveWorkerThreadCount());
    std::free(buf);
    const bool ok = laApplied && mlvObj->llrawproc && mlvObj->llrawproc->dng_white_level > 0;
    if( ok )
    {
        *oracleBlack = mlvObj->llrawproc->dng_black_level;
        *oracleWhite = mlvObj->llrawproc->dng_white_level;
    }
    freeMlvObject(mlvObj);
    freeProcessingObject(procObj);
    return ok;
}
}

TEST(BatchRunnerCli, R19_LookAssistExportAndResumePreserveFrozenLevels)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString clip = fixtureCopyNamed(dir, QStringLiteral("levels"));
    ASSERT_TRUE(!clip.isEmpty());
    const QString laReceipt = QDir(dir.path()).filePath(QStringLiteral("la.marxml"));
    {
        ASSERT_TRUE(writeLevelsReceipt(laReceipt, 6000));
        QByteArray xml = readText(laReceipt).toUtf8();
        xml.replace("</receipt>", "    <lookAssistEnabled>1</lookAssistEnabled>\n</receipt>");
        QFile f(laReceipt);
        ASSERT_TRUE(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
        ASSERT_EQ(xml.size(), f.write(xml));
    }

    /* Independent pre-export frame-0 oracle computed BEFORE running BatchRunner / any mutation. */
    int oracleBlack = -1;
    int oracleWhite = -1;
    ASSERT_TRUE(computeIndependentLookAssistFrame0Oracle(clip, laReceipt, &oracleBlack, &oracleWhite));
    ASSERT_TRUE(oracleWhite > 0);

    const QString out = QDir(dir.path()).filePath(QStringLiteral("out"));
    const QString folder = QDir(out).filePath(QStringLiteral("levels"));
    const QString firstLog = QDir(dir.path()).filePath(QStringLiteral("first.log"));
    {
        ExportLoopMutatorScope mutator(&mutateLiveRawLevelsAfterFrame0);
        ASSERT_EQ(0, runLevelsAttempt(clip, out, laReceipt, firstLog));
    }
    const QString firstText = readText(firstLog);
    ASSERT_TRUE(firstText.contains(QStringLiteral("[BATCH] LOOK_ASSIST applied")));
    ASSERT_TRUE(s_r19MutatorCalls >= 1);
    ASSERT_TRUE(oracleBlack != s_r19MutatedBlack);
    ASSERT_TRUE(oracleWhite != s_r19MutatedWhite);

    const QStringList names = QDir(folder).entryList(QStringList() << QStringLiteral("*.dng"), QDir::Files, QDir::Name);
    ASSERT_EQ(2, names.size());
    for( const QString &name : names )
    {
        const QString p = QDir(folder).filePath(name);
        ASSERT_EQ(static_cast<long long>(oracleBlack), dngBlackLevel(p));
        ASSERT_EQ(static_cast<long long>(oracleWhite), dngWhiteLevel(p));
    }

    const QString resumeLog = QDir(dir.path()).filePath(QStringLiteral("resume.log"));
    ASSERT_EQ(0, runLevelsAttemptWith(clip, out, laReceipt, resumeLog, true, 3));
    const QString resumeText = readText(resumeLog);
    std::printf("[R19] lookAssist resume already_complete=%d oracle=%d/%d mutated=%d/%d mutatorCalls=%d\n",
                resumeText.contains(QStringLiteral(" already_complete ")) ? 1 : 0,
                oracleBlack, oracleWhite, s_r19MutatedBlack, s_r19MutatedWhite, s_r19MutatorCalls);
    ASSERT_TRUE(resumeText.contains(QStringLiteral(" already_complete ")));

    /* End-to-end negative 1: completed export with invalid exporter capture (white <= 0) fails & withdraws .rawlevels. */
    {
        const QString badOut1 = QDir(dir.path()).filePath(QStringLiteral("badOut1"));
        const QString badLog1 = QDir(dir.path()).filePath(QStringLiteral("bad1.log"));
        ExporterCaptureOverrideScope badCap(-1, -1);
        const int badExit1 = runLevelsAttempt(clip, badOut1, laReceipt, badLog1);
        std::printf("[R19] end-to-end invalid exporter capture exit=%d recordExists=%d\n",
                    badExit1, QFileInfo::exists(QDir(badOut1).filePath(QStringLiteral("levels/levels.rawlevels"))) ? 1 : 0);
        ASSERT_NE(0, badExit1);
        ASSERT_FALSE(QFileInfo::exists(QDir(badOut1).filePath(QStringLiteral("levels/levels.rawlevels"))));
    }

    /* End-to-end negative 2: conflicting exporter capture vs preflight fails & withdraws .rawlevels. */
    {
        const QString badOut2 = QDir(dir.path()).filePath(QStringLiteral("badOut2"));
        const QString badLog2 = QDir(dir.path()).filePath(QStringLiteral("bad2.log"));
        ExporterCaptureOverrideScope conflictCap(oracleBlack, oracleWhite + 500);
        const int badExit2 = runLevelsAttempt(clip, badOut2, laReceipt, badLog2);
        std::printf("[R19] end-to-end conflicting exporter capture exit=%d recordExists=%d\n",
                    badExit2, QFileInfo::exists(QDir(badOut2).filePath(QStringLiteral("levels/levels.rawlevels"))) ? 1 : 0);
        ASSERT_NE(0, badExit2);
        ASSERT_FALSE(QFileInfo::exists(QDir(badOut2).filePath(QStringLiteral("levels/levels.rawlevels"))));
    }

    /* End-to-end negative 3: disappearing exported frame before post-export verification fails & withdraws .rawlevels. */
    {
        const QString badOut3 = QDir(dir.path()).filePath(QStringLiteral("badOut3"));
        const QString badLog3 = QDir(dir.path()).filePath(QStringLiteral("bad3.log"));
        ExportLoopMutatorScope removeFrame(&removeFrameOnPostExport);
        s_r19DeleteFrameOnDone = QDir(badOut3).filePath(QStringLiteral("levels/levels_000001.dng"));
        const int badExit3 = runLevelsAttempt(clip, badOut3, laReceipt, badLog3);
        std::printf("[R19] end-to-end missing exported frame exit=%d recordExists=%d\n",
                    badExit3, QFileInfo::exists(QDir(badOut3).filePath(QStringLiteral("levels/levels.rawlevels"))) ? 1 : 0);
        ASSERT_NE(0, badExit3);
        ASSERT_FALSE(QFileInfo::exists(QDir(badOut3).filePath(QStringLiteral("levels/levels.rawlevels"))));
    }

    /* End-to-end negative 4: 0 DNGs left on disk post-export withdraws .rawlevels even when maxAllowedMissing permits missing frames. */
    {
        const QString badOut4 = QDir(dir.path()).filePath(QStringLiteral("badOut4"));
        const QString badLog4 = QDir(dir.path()).filePath(QStringLiteral("bad4.log"));
        ExportLoopMutatorScope removeAllFrames(&removeFrameOnPostExport);
        s_r19DeleteFolderDngsOnDone = QDir(badOut4).filePath(QStringLiteral("levels"));
        const int badExit4 = runLevelsAttempt(clip, badOut4, laReceipt, badLog4);
        std::printf("[R19] end-to-end zero written DNGs exit=%d recordExists=%d\n",
                    badExit4, QFileInfo::exists(QDir(badOut4).filePath(QStringLiteral("levels/levels.rawlevels"))) ? 1 : 0);
        ASSERT_NE(0, badExit4);
        ASSERT_FALSE(QFileInfo::exists(QDir(badOut4).filePath(QStringLiteral("levels/levels.rawlevels"))));
    }

    /* End-to-end negative 5: failed export with 0 DNGs written (levels_000000.dng obstructed by a subdirectory)
     * exercises !completedExport && framesExported == 0: must withdraw .rawlevels while preserving primary error. */
    {
        const QString badOut5 = QDir(dir.path()).filePath(QStringLiteral("badOut5"));
        const QString badFolder5 = QDir(badOut5).filePath(QStringLiteral("levels"));
        const QString badLog5 = QDir(dir.path()).filePath(QStringLiteral("bad5.log"));
        ASSERT_TRUE(QDir().mkpath(QDir(badFolder5).filePath(QStringLiteral("levels_000000.dng"))));
        const int badExit5 = runLevelsAttempt(clip, badOut5, laReceipt, badLog5);
        const QString badText5 = readText(badLog5);
        std::printf("[R19] end-to-end frame-0 save fail exit=%d recordExists=%d\n",
                    badExit5, QFileInfo::exists(QDir(badFolder5).filePath(QStringLiteral("levels.rawlevels"))) ? 1 : 0);
        ASSERT_NE(0, badExit5);
        ASSERT_FALSE(QFileInfo::exists(QDir(badFolder5).filePath(QStringLiteral("levels.rawlevels"))));
        ASSERT_TRUE(badText5.contains(QStringLiteral("[BATCH] FAIL levels error=")));
        ASSERT_TRUE(badText5.contains(QStringLiteral("saveDngFrame failed for frame 0")));
        ASSERT_TRUE(badText5.contains(QStringLiteral("exported=0")));
        ASSERT_FALSE(badText5.contains(QStringLiteral("[BATCH] FAIL levels error=DNG properties file changed")));
    }

    /* Unit boundary checks on postExportDngLevelsOk (0 checked frames, missing frozen levels, 0 white). */
    int err = 0;
    char errMsg[256] = { 0 };
    QByteArray clipBytes = clip.toLocal8Bit();
    mlvObject_t *mlvObj = initMlvObjectWithClip(clipBytes.data(), MLV_OPEN_FULL, &err, errMsg);
    ASSERT_TRUE(mlvObj != nullptr && err == MLV_ERR_NONE);
    ASSERT_FALSE(BatchRunner::postExportDngLevelsOk(out, QStringLiteral("levels"), mlvObj, 1, 2, false, -1, -1));
    ASSERT_FALSE(BatchRunner::postExportDngLevelsOk(out, QStringLiteral("levels"), mlvObj, 1, 2, true, oracleBlack, 0));
    ASSERT_FALSE(BatchRunner::postExportDngLevelsOk(QDir(dir.path()).filePath(QStringLiteral("empty_out")),
                                                    QStringLiteral("levels"), mlvObj, 1, 2, true, oracleBlack, oracleWhite, 2));
    ASSERT_TRUE(BatchRunner::postExportDngLevelsOk(out, QStringLiteral("levels"), mlvObj, 1, 2, true, oracleBlack, oracleWhite));
    freeMlvObject(mlvObj);
}

/* BATCH-SCALE-POOL-HOIST-1 r5 (sol r2 2, fable r2 B1): the rendered export makes a scaled clip's worker pool, vars and
 * resizer at the first frame it really scales. r2 made them before the frame loop with no handler, so a worker thread that
 * could not start ended the batch with an uncaught exception, also where the clip was already cancelled or its first frame
 * was refused. The hook stands for that failure. The encoder is a stand-in that reads its input, writes no file and
 * reports a failure, so a run whose frames were all written ends there and never starts the stand-in as a decode probe
 * (which leaves its input open, so it would read for ever). */
namespace {

enum class BeforeLoop { Nothing, Cancel, FirstFrameBad, CancelAtTheStart /* of the pool, not of the loop */ };
BeforeLoop s_scaleBeforeLoop = BeforeLoop::Nothing;
bool s_scaleMakeThrows = false;
int s_scaleLoops = 0;
int s_scaleMakes = 0;

struct FakeRemoval; /* below: another program that holds the partial, and the clock of the partial's removal */
void holdThePartialIn(const QString &folder, FakeRemoval &removal);
void endTheHold(FakeRemoval &removal);
FakeRemoval *s_scaleHold = nullptr;
QString s_scaleOut;

/* r11 (sol r10 1): the problem lines that cannot be made once the pool's start has failed. The logger's record sink stands for the
 * failed allocation: it throws inside the same call that makes and writes the line, before the line reaches the log. */
enum class LinesLost { None, StartLine, LaterLines, EveryLine };
LinesLost s_scaleLinesLost = LinesLost::None;
int s_scaleLostCount = 0;
void loseTheLine(const QString &record);

void scalePoolHook(mlvObject_t *mlvObject, int framesWritten)
{
    if( framesWritten < 0 ) /* the encoder runs, the frame loop has not started */
    {
        ++s_scaleLoops;
        if( s_scaleBeforeLoop == BeforeLoop::Cancel ) std::raise(SIGINT);
        if( s_scaleBeforeLoop == BeforeLoop::FirstFrameBad ) mlvMarkFrameBad(mlvObject, 0);
        return;
    }
    ++s_scaleMakes;
    if( s_scaleBeforeLoop == BeforeLoop::CancelAtTheStart ) std::raise(SIGINT);
    if( s_scaleHold ) holdThePartialIn(s_scaleOut, *s_scaleHold);
    if( s_scaleMakeThrows )
        throw std::system_error(std::make_error_code(std::errc::resource_unavailable_try_again), "a scale worker thread cannot start");
}

/* MLVAPP_PROFILE_LOOK_ASSIST_RECEIPT=1 (evidence mode: a frame that does not decode fails the export), restored on exit */
struct EvidenceModeScope
{
    const bool wasSet = qEnvironmentVariableIsSet("MLVAPP_PROFILE_LOOK_ASSIST_RECEIPT");
    const QByteArray before = qgetenv("MLVAPP_PROFILE_LOOK_ASSIST_RECEIPT");
    explicit EvidenceModeScope(bool on) { if( on ) qputenv("MLVAPP_PROFILE_LOOK_ASSIST_RECEIPT", "1"); }
    ~EvidenceModeScope()
    {
        if( wasSet ) qputenv("MLVAPP_PROFILE_LOOK_ASSIST_RECEIPT", before);
        else qunsetenv("MLVAPP_PROFILE_LOOK_ASSIST_RECEIPT");
    }
};

QString writeStandInEncoder(const QTemporaryDir &dir)
{
#ifdef Q_OS_WIN
    const QString path = QDir(dir.path()).filePath(QStringLiteral("encoder.cmd"));
    const QByteArray text = "@findstr.exe /c:mlvapp-no-such-line\r\n@exit /b 1\r\n";
#else
    const QString path = QDir(dir.path()).filePath(QStringLiteral("encoder.sh"));
    const QByteArray text = "#!/bin/sh\ncat >/dev/null\nexit 1\n";
#endif
    QFile f(path);
    if( !f.open(QIODevice::WriteOnly) || f.write(text) != text.size() ) return QString();
    f.close();
    return f.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner) ? path : QString();
}

struct ScalePoolRun
{
    int exitCode = -1;
    QString log;
    int filesLeft = -1; /* under the output folder, the reserved partial included */
};

/* One H.264 job of the two-frame fixture clip; width 0 is an unscaled export. The fixture's pixels are 3:1, so its export is
 * always stretched; the unscaled job reads a copy whose sensor block says square pixels (binning and skipping 1, 0, 1, 0).
 * hold: another program opens the partial right before the pool is made. */
ScalePoolRun runWithScalePoolHook(int width, BeforeLoop beforeLoop, bool makeThrows, bool evidence = false, FakeRemoval *hold = nullptr,
                                  LinesLost linesLost = LinesLost::None)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    QString clip = tinyClip();
    if( width == 0 )
    {
        QFile source(clip);
        ASSERT_TRUE(source.open(QIODevice::ReadOnly));
        QByteArray bytes = source.readAll();
        const qsizetype rawc = bytes.indexOf("RAWC");
        ASSERT_TRUE(rawc > 0 && bytes.mid(rawc + 4, 4) == QByteArray("\x20\0\0\0", 4)); /* mlv_rawc_hdr_t: 32 bytes */
        bytes.replace(rawc + 24, 4, QByteArray("\x01\0\x01\0", 4));
        clip = QDir(dir.path()).filePath(QFileInfo(clip).fileName());
        QFile copy(clip);
        ASSERT_TRUE(copy.open(QIODevice::WriteOnly) && copy.write(bytes) == bytes.size());
    }
    const QString encoder = writeStandInEncoder(dir);
    ASSERT_TRUE(!encoder.isEmpty());
    const QString out = QDir(dir.path()).filePath(QStringLiteral("out"));
    ASSERT_TRUE(QDir().mkpath(out));
    const QString logPath = QDir(dir.path()).filePath(QStringLiteral("run.log"));
    s_scaleBeforeLoop = beforeLoop;
    s_scaleMakeThrows = makeThrows;
    s_scaleLoops = 0;
    s_scaleMakes = 0;
    s_scaleHold = hold;
    s_scaleOut = out;
    s_scaleLinesLost = linesLost;
    s_scaleLostCount = 0;
    ScalePoolRun run;
    {
        EvidenceModeScope evidenceMode(evidence);
        BatchCliScope scope(logPath);
        ExportLoopMutatorScope hook(&scalePoolHook);
        if( linesLost != LinesLost::None ) BatchLogger::setProgressSink(nullptr, &loseTheLine); /* the scope takes it off */
        useRenderedH264(encoder);
        BatchContext::setReceiptPath(tinyReceipt());
        if( width > 0 )
            BatchContext::setRenderedVideoRenderSettings(batchRenderedVideoRenderSettingsFromExplicitResize(true, width, 0, true));
        run.exitCode = BatchRunner::run(clip, out);
    }
    run.log = readText(logPath);
    run.filesLeft = 0;
    QDirIterator it(out, QDir::Files | QDir::Hidden, QDirIterator::Subdirectories);
    while( it.hasNext() ) { it.next(); ++run.filesLeft; }
    s_scaleHold = nullptr;
    if( hold ) endTheHold(*hold); /* so the folder can be removed */
    ASSERT_EQ(1, s_scaleLoops); /* the encoder started and the run reached its frame loop */
    ASSERT_EQ(1, run.log.count(width > 0 ? QStringLiteral(" scaled=true ") : QStringLiteral(" scaled=false ")));
    return run;
}

const QString kScalePoolError = QStringLiteral("[BATCH] ERROR: BatchRunner could not start the rendered-video scale pool. ");

void loseTheLine(const QString &record)
{
    if( s_scaleMakes == 0 ) return; /* a line from before the failed start */
    const bool startLine = record.startsWith(kScalePoolError);
    if( s_scaleLinesLost == LinesLost::StartLine && !startLine ) return;
    if( s_scaleLinesLost == LinesLost::LaterLines && startLine ) return;
    ++s_scaleLostCount;
    throw std::bad_alloc();
}

QString tinyClipName() { return QFileInfo(tinyClip()).completeBaseName(); }

}

TEST(BatchRunnerCli, ScalePoolStart_ACancelBeforeTheFirstFrameKeepsItsTypedExit)
{
    const ScalePoolRun run = runWithScalePoolHook(64, BeforeLoop::Cancel, true);
    ASSERT_EQ(4, run.exitCode);
    ASSERT_EQ(0, s_scaleMakes);
    const QStringList cancelled = linesStartingWith(run.log, QStringLiteral("[BATCH] RENDER_CANCELLED ") + tinyClipName()
                                                             + QStringLiteral(" frames=0/2 partial_removed="));
    ASSERT_EQ(1, cancelled.size());
    ASSERT_TRUE(cancelled.first().contains(QStringLiteral("mlvapp-partial"))); /* the partial is named as removed */
    ASSERT_EQ(0, linesStartingWith(run.log, kScalePoolError).size());
    ASSERT_EQ(0, run.filesLeft);
}

TEST(BatchRunnerCli, ScalePoolStart_AFirstFrameThatDoesNotDecodeKeepsItsTypedExit)
{
    const ScalePoolRun run = runWithScalePoolHook(64, BeforeLoop::FirstFrameBad, true, true);
    ASSERT_EQ(4, run.exitCode);
    ASSERT_EQ(0, s_scaleMakes);
    ASSERT_EQ(1, linesStartingWith(run.log, QStringLiteral("[BATCH] ERROR: Frame decode failed at 0")).size());
    ASSERT_EQ(0, linesStartingWith(run.log, kScalePoolError).size());
    ASSERT_EQ(0, run.filesLeft);
}

TEST(BatchRunnerCli, ScalePoolStart_AFailedStartIsAFailedClipNotAnException)
{
    const ScalePoolRun run = runWithScalePoolHook(64, BeforeLoop::Nothing, true);
    ASSERT_EQ(4, run.exitCode);
    ASSERT_EQ(1, s_scaleMakes); /* no second try on the next frame */
    const QStringList typed = linesStartingWith(run.log, kScalePoolError);
    ASSERT_EQ(1, typed.size());
    ASSERT_TRUE(typed.first().startsWith(kScalePoolError + QStringLiteral("clip=") + tinyClipName() + QStringLiteral(" source=")));
    ASSERT_TRUE(typed.first().contains(QStringLiteral(" output=64x")));
    ASSERT_EQ(1, linesStartingWith(run.log, QStringLiteral("[BATCH] ERROR: BatchRunner rendered-video encode failed. clip=") + tinyClipName()
                                            + QStringLiteral(" frames=0/2 write_failed=true ")).size());
    ASSERT_EQ(1, linesStartingWith(run.log, QStringLiteral("[BATCH] COMPLETE files=1 succeeded=0 failed=1 ")).size());
    ASSERT_EQ(0, run.filesLeft);
}

/* r11 (sol r10 1): the handler made its line before it set the failure state, so a second failed allocation left the runner as an
 * exception: no exit 4, the encoder not ended by the exit, the partial left. Only the line may be missing. */
TEST(BatchRunnerCli, ScalePoolStart_AFailedStartWhoseLineCannotBeMadeIsStillAFailedClip)
{
    const ScalePoolRun run = runWithScalePoolHook(64, BeforeLoop::Nothing, true, false, nullptr, LinesLost::StartLine);
    ASSERT_EQ(4, run.exitCode);
    ASSERT_EQ(1, s_scaleMakes);
    ASSERT_EQ(1, s_scaleLostCount);
    ASSERT_EQ(0, linesStartingWith(run.log, kScalePoolError).size());
    ASSERT_EQ(1, linesStartingWith(run.log, QStringLiteral("[BATCH] ERROR: BatchRunner rendered-video encode failed. clip=") + tinyClipName()
                                            + QStringLiteral(" frames=0/2 write_failed=true ")).size());
    ASSERT_EQ(1, linesStartingWith(run.log, QStringLiteral("[BATCH] COMPLETE files=1 succeeded=0 failed=1 ")).size());
    ASSERT_EQ(0, run.filesLeft);
}

TEST(BatchRunnerCli, ScalePoolStart_AnUnscaledExportMakesNoPool)
{
    const ScalePoolRun run = runWithScalePoolHook(0, BeforeLoop::Nothing, true);
    ASSERT_EQ(0, s_scaleMakes);
    ASSERT_EQ(1, linesStartingWith(run.log, QStringLiteral("[BATCH] RENDER_PROGRESS ") + tinyClipName() + QStringLiteral(" frames=2/2 ")).size());
    ASSERT_EQ(0, linesStartingWith(run.log, kScalePoolError).size());
}

TEST(BatchRunnerCli, ScalePoolStart_TwoScaledFramesShareOnePool)
{
    const ScalePoolRun run = runWithScalePoolHook(64, BeforeLoop::Nothing, false);
    ASSERT_EQ(1, s_scaleMakes);
    ASSERT_EQ(1, linesStartingWith(run.log, QStringLiteral("[BATCH] RENDER_PROGRESS ") + tinyClipName() + QStringLiteral(" frames=2/2 ")).size());
    ASSERT_EQ(0, linesStartingWith(run.log, kScalePoolError).size());
}

/* ---- RENDER-DEBAYER-FAILURE-BLACK-FRAME-1: a frame whose render failed is reported, never cached, never exported ------
 * The clip's bytes are written here: plain 14-bit RAW, no DISO block, 48x40, 3 frames, varied non-zero pixels. Under 66
 * rows AMaZE is called once per rendered frame, so amazeDemosaicSetAllocationFailureForTesting(k + 1) fails the k-th
 * rendered frame and no other (RenderFailureRefusesTheFrameThatFailed proves the count). The encoder is this executable
 * started again (renderFailureEncoderStandIn): it keeps the raw frames it is sent, so a test can read what was published. */

/* The mark: "<width>x<height>@<fps>:<pid of the test run>", and after it, if the test run says what a child may run, "/<filter>". */
static const char kEncoderStandInVar[] = "MLVAPP_TEST_ENCODER_STANDIN";

/* The process that started this one; -1 when the system does not say. */
static long long parentProcessId()
{
#ifdef Q_OS_WIN
    long long parent = -1;
    const HANDLE all = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if( all == INVALID_HANDLE_VALUE ) return -1;
    PROCESSENTRY32W entry;
    entry.dwSize = sizeof entry;
    for( BOOL more = Process32FirstW(all, &entry); more && parent < 0; more = Process32NextW(all, &entry) )
        if( entry.th32ProcessID == GetCurrentProcessId() ) parent = static_cast<long long>(entry.th32ParentProcessID);
    CloseHandle(all);
    return parent;
#else
    return static_cast<long long>(getppid());
#endif
}

struct EncoderMark
{
    int width = 0;
    int height = 0;
    int fps = 0;
    long long startedBy = 0;
    std::string filter;
};

/* Reads the variable. False when it is not set or not such a mark: a size over 8192, or after the process id anything but a filter. */
static bool readEncoderMark(EncoderMark *mark)
{
    const char *spec = std::getenv(kEncoderStandInVar);
    int end = 0;
    if( !spec || std::sscanf(spec, "%5dx%5d@%5d:%lld%n", &mark->width, &mark->height, &mark->fps, &mark->startedBy, &end) != 4 ) return false;
    const char *rest = spec + end;
    if( rest[0] == '/' && rest[1] != 0 ) mark->filter = rest + 1;
    else if( rest[0] != 0 ) return false;
    return mark->width > 0 && mark->width <= 8192 && mark->height > 0 && mark->height <= 8192 && mark->fps > 0 && mark->startedBy > 0;
}

/* The exit code of a run that a mark narrowed when its tests pass: it never ends with 0, so only the parent test takes it for a pass
 * and a CI shard whose mark names its parent by chance is red (sol r7 blocker 2). Nothing else in this program ends with 90. */
extern const int renderFailureNarrowedRunPassed;
const int renderFailureNarrowedRunPassed = 90;

/* Called in test_main.cpp's main(): the only tests this run may execute when the test that started it said so in its mark, else "".
 * Nothing else in the environment narrows a test run: a GTEST_FILTER left in a shell or a CI job is not read (sol r6 blocker 4). */
std::string renderFailureFilterFromTheParentTest()
{
    EncoderMark mark;
    return readEncoderMark(&mark) && !mark.filter.empty() && mark.startedBy == parentProcessId() ? mark.filter : std::string();
}

/* The arguments BatchRunner starts its encoder with for an H.264 export of this size and rate, built by the product's own functions.
 * The output path is the last one. */
static QStringList encodeArguments(int width, int height, int fps, const QString &output)
{
    BatchExportFormatRequest request;
    request.format = BatchExportFormat::RenderedVideo;
    request.renderedCodec = BatchRenderedVideoCodec::H264;
    request.renderedContainer = BatchRenderedVideoContainer::Mp4;
    BatchRenderedVideoOutputPlan outputPlan;
    outputPlan.outputPath = QStringLiteral("out.mp4"); /* one word; the caller's takes its place below */
    outputPlan.ready = true;
    const BatchRenderedVideoFfmpegCommandPlan plan = batchRenderedVideoFfmpegCommandPlanFromParts(
        batchRenderedVideoFfmpegFramePlanFromMetadata(
            batchRenderedVideoSourceMetadata(width, height, fps, STRETCH_H_100, STRETCH_V_100),
            batchRenderedVideoDefaultRenderSettings(), batchRenderedVideoEncoderPresetFromRequest(request).profile),
        batchRenderedVideoFfmpegFilterPlanForCurrentBuild(), batchRenderedVideoFfmpegVideoPlanFromRequest(request), outputPlan);
    QStringList words = export_process::invocationFromTemplate(
        plan.executable, batchRenderedVideoFfmpegArgumentsWithOutputPath(plan, outputPlan.outputPath)).arguments;
    if( !words.isEmpty() ) words.last() = output;
    return words;
}

/* Everything BatchRunner starts its encoder with, whole: the encode, the decode probe, the one-frame probe, the stream dump. */
static QList<QStringList> encoderCalls(int width, int height, int fps, const QString &input, const QString &output)
{
    const auto words = [](const char *text) { return QString::fromLatin1(text).split(QLatin1Char(' ')); };
    return { encodeArguments(width, height, fps, output),
             words("-hide_banner -v error -i") << input << words("-progress pipe:1 -f null -"),
             words("-hide_banner -v error -i") << input << words("-frames:v 1 -f rawvideo -pix_fmt rgb24 -"),
             words("-hide_banner -i") << input };
}

/* Called first in test_main.cpp's main(): plays ffmpeg for BatchRunner when this process was started as the encoder, else
 * returns -1 and the test run goes on. The variable alone proves nothing, a test run can inherit it (sol r4 blocker 2): it
 * has to name the process that started this one, and the arguments have to be, from the first to the last, one of the calls
 * BatchRunner starts its encoder with for this mark (sol r5 and r6 blocker 3). Everything else is a test run, and so is every
 * call with an argument that starts with --gtest. A probe that BatchRunner changes has to be changed in encoderCalls as well: until
 * then the child runs no test (EncoderStandInScope), writes no output, and the exports of these tests fail. */
int renderFailureEncoderStandIn(int argc, char **argv)
{
    EncoderMark mark;
    if( !readEncoderMark(&mark) ) return -1;
    QStringList given;
    for( int i = 1; i < argc; ++i )
    {
        if( std::strncmp(argv[i], "--gtest", 7) == 0 ) return -1;
        given << QString::fromLocal8Bit(argv[i]);
    }
    const QString path; /* null stands for any path; a word that starts with a dash is none */
    const QList<QStringList> calls = encoderCalls(mark.width, mark.height, mark.fps, path, path);
    const auto is = [&](const QStringList &words) {
        if( words.isEmpty() || given.size() != words.size() ) return false;
        for( int i = 0; i < words.size(); ++i )
            if( words.at(i).isNull() ? given.at(i).startsWith(QLatin1Char('-')) : given.at(i) != words.at(i) ) return false;
        return true;
    };
    const bool encode = is(calls.at(0));
    const bool decodeProbe = is(calls.at(1));
    const bool frameProbe = is(calls.at(2));
    const bool streamDump = is(calls.at(3));
    if( !encode && !decodeProbe && !frameProbe && !streamDump ) return -1;
    const long long parent = parentProcessId();
    if( parent < 0 ) return 98;
    if( parent != mark.startedBy ) return -1;
#ifdef Q_OS_WIN
    _setmode(_fileno(stdin), _O_BINARY);
    _setmode(_fileno(stdout), _O_BINARY);
#endif
    const int width = mark.width;
    const int height = mark.height;
    const int fps = mark.fps;
    std::vector<char> block(1 << 16);
    if( encode )
    {
        FILE *out = std::fopen(argv[argc - 1], "wb");
        if( !out ) return 96;
        size_t got = 0;
        while( (got = std::fread(block.data(), 1, block.size(), stdin)) > 0 ) std::fwrite(block.data(), 1, got, out);
        return std::fclose(out) == 0 ? 0 : 95;
    }
    const char *input = argv[streamDump ? 3 : 5];
    FILE *in = std::fopen(input, "rb");
    if( !in ) return 94;
    long long bytes = 0;
    for( size_t got = 0; (got = std::fread(block.data(), 1, block.size(), in)) > 0; ) bytes += static_cast<long long>(got);
    std::fclose(in);
    const long long frames = bytes / (static_cast<long long>(width) * height * 6);
    if( decodeProbe )
    {
        std::printf("frame=%lld\nout_time_us=%lld\nprogress=end\n", frames, frames * 1000000 / fps);
        return 0;
    }
    if( frameProbe )
    {
        if( frames < 1 ) return 93;
        const std::vector<char> rgb24(static_cast<size_t>(width) * height * 3, 1);
        std::fwrite(rgb24.data(), 1, rgb24.size(), stdout);
        return 0;
    }
    std::fprintf(stderr, "Input #0, mov,mp4,m4a,3gp,3g2,mj2, from '%s':\n"
                         "  Stream #0:0: Video: h264 (High), yuv420p, %dx%d [SAR 1:1 DAR 6:5], %d fps\n",
                 input, width, height, fps);
    return 1; /* as ffmpeg -i without an output does */
}

namespace {

const int kPlainWidth = 48;
const int kPlainHeight = 40;
const int kPlainFrames = 3;
const int kPlainFrameBytes = kPlainWidth * kPlainHeight * 3 * 2; /* one rgb48 frame as the encoder gets it */

/* What a WBAL block says; mode -1: the clip has none. */
struct CameraBalance
{
    int mode = -1;
    int kelvin = 0;
};

/* Black: every sample 0. NeutralPatch: a dark frame with one grey square in the middle, 24 x 24. DimPatch: the same, less bright. */
enum class PlainPicture { Pattern, Black, NeutralPatch, DimPatch };

/* A frame of the last three, in the 14-bit packing of the format: most significant bit first, in 16-bit little-endian words. */
QByteArray packedPlainPicture(PlainPicture picture)
{
    QByteArray out;
    uint32_t held = 0;
    int bits = 0;
    for( int y = 0; y < kPlainHeight; ++y )
        for( int x = 0; x < kPlainWidth; ++x )
        {
            const bool grey = x >= 12 && x < 36 && y >= 6 && y < 30;
            const uint32_t bright = picture == PlainPicture::DimPatch ? 8000u : 11520u;
            const uint32_t sample = picture == PlainPicture::Black ? 0u : grey ? bright : 256u;
            held = (held << 14) | sample;
            bits += 14;
            if( bits < 16 ) continue;
            const uint32_t word = (held >> (bits - 16)) & 0xffffu;
            out.append(static_cast<char>(word & 0xffu));
            out.append(static_cast<char>(word >> 8));
            bits -= 16;
            held &= (1u << bits) - 1u;
        }
    return out;
}

/* emptyFrame: that frame's VIDF has no payload, which the open marks known bad (mlvFrameIsKnownBad). */
bool writePlainClip(const QString &path, int emptyFrame = -1, const CameraBalance &camera = CameraBalance(),
                    PlainPicture picture = PlainPicture::Pattern)
{
    mlv_file_hdr_t mlvi;
    std::memset(&mlvi, 0, sizeof mlvi);
    std::memcpy(mlvi.fileMagic, "MLVI", 4);
    mlvi.blockSize = static_cast<uint32_t>(sizeof mlvi);
    std::memcpy(mlvi.versionString, "v2.0", 4);
    mlvi.fileCount = 1;
    mlvi.videoClass = MLV_VIDEO_CLASS_RAW;
    mlvi.videoFrameCount = kPlainFrames;
    mlvi.sourceFpsNom = 25000;
    mlvi.sourceFpsDenom = 1000;

    const int packedBytes = kPlainWidth * kPlainHeight * 14 / 8;
    mlv_rawi_hdr_t rawi;
    std::memset(&rawi, 0, sizeof rawi);
    std::memcpy(rawi.blockType, "RAWI", 4);
    rawi.blockSize = static_cast<uint32_t>(sizeof rawi);
    rawi.timestamp = 1000;
    rawi.xRes = kPlainWidth;
    rawi.yRes = kPlainHeight;
    rawi.raw_info.api_version = 1;
    rawi.raw_info.width = kPlainWidth;
    rawi.raw_info.height = kPlainHeight;
    rawi.raw_info.pitch = kPlainWidth * 14 / 8;
    rawi.raw_info.frame_size = packedBytes;
    rawi.raw_info.bits_per_pixel = 14;
    rawi.raw_info.black_level = 512;
    rawi.raw_info.white_level = 15000;
    rawi.raw_info.active_area.y2 = kPlainHeight;
    rawi.raw_info.active_area.x2 = kPlainWidth;
    rawi.raw_info.cfa_pattern = 0x02010100;
    rawi.raw_info.calibration_illuminant1 = 21;

    /* a known camera: without its colour matrix every render is one flat colour */
    mlv_idnt_hdr_t idnt;
    std::memset(&idnt, 0, sizeof idnt);
    std::memcpy(idnt.blockType, "IDNT", 4);
    idnt.blockSize = static_cast<uint32_t>(sizeof idnt);
    idnt.timestamp = 1100;
    std::memcpy(idnt.cameraName, "Canon EOS 5D Mark III", 21);
    idnt.cameraModel = 0x80000285;

    QByteArray bytes;
    bytes.append(reinterpret_cast<const char *>(&mlvi), sizeof mlvi);
    bytes.append(reinterpret_cast<const char *>(&rawi), sizeof rawi);
    bytes.append(reinterpret_cast<const char *>(&idnt), sizeof idnt);
    if( camera.mode >= 0 )
    {
        mlv_wbal_hdr_t wbal;
        std::memset(&wbal, 0, sizeof wbal);
        std::memcpy(wbal.blockType, "WBAL", 4);
        wbal.blockSize = static_cast<uint32_t>(sizeof wbal);
        wbal.timestamp = 1200;
        wbal.wb_mode = static_cast<uint32_t>(camera.mode);
        wbal.kelvin = static_cast<uint32_t>(camera.kelvin);
        bytes.append(reinterpret_cast<const char *>(&wbal), sizeof wbal);
    }
    for( int frame = 0; frame < kPlainFrames; ++frame )
    {
        QByteArray payload;
        if( frame != emptyFrame && picture != PlainPicture::Pattern ) payload = packedPlainPicture(picture);
        else if( frame != emptyFrame )
            for( int i = 0; i < packedBytes; ++i )
                payload.append(static_cast<char>(0x20 + (i * 37 + (i / 84) * 11 + frame * 29) % 0x50));
        mlv_vidf_hdr_t vidf;
        std::memset(&vidf, 0, sizeof vidf);
        std::memcpy(vidf.blockType, "VIDF", 4);
        vidf.blockSize = static_cast<uint32_t>(sizeof vidf + payload.size());
        vidf.timestamp = 2000 + frame * 1000u;
        vidf.frameNumber = static_cast<uint32_t>(frame);
        bytes.append(reinterpret_cast<const char *>(&vidf), sizeof vidf);
        bytes.append(payload);
    }
    QFile f(path);
    return f.open(QIODevice::WriteOnly) && f.write(bytes) == bytes.size();
}

/* The fixture receipt for that clip: all three frames, AMaZE, Look Assist off, no dual ISO, no focus pixel map, the
 * clip's own levels. forcedHq: dual ISO HQ, forced by the user. */
bool writePlainReceipt(const QString &path, bool forcedHq = false)
{
    QString text = readText(tinyReceipt());
    const QString amaze = QString::number(static_cast<int>(ReceiptSettings::AMaZE));
    const QStringList edits = {
        QStringLiteral("<cutOut>2</cutOut>"), QStringLiteral("<cutOut>3</cutOut>"),
        QStringLiteral("<debayer>2</debayer>"), QStringLiteral("<debayer>") + amaze + QStringLiteral("</debayer>"),
        QStringLiteral("<dualIso>2</dualIso>"), forcedHq ? QStringLiteral("<dualIso>1</dualIso>") : QStringLiteral("<dualIso>0</dualIso>"),
        QStringLiteral("<dualIsoForced>0<"), forcedHq ? QStringLiteral("<dualIsoForced>1<") : QStringLiteral("<dualIsoForced>0<"),
        QStringLiteral("<focusPixels>1</focusPixels>"), QStringLiteral("<focusPixels>0</focusPixels>"),
        QStringLiteral("<rawBlack>20470</rawBlack>"), QStringLiteral("<rawBlack>-1</rawBlack>"),
        QStringLiteral("<rawWhite>2840</rawWhite>"),
        QStringLiteral("<rawWhite>-1</rawWhite><lookAssistEnabled>0</lookAssistEnabled>") };
    for( int i = 0; i < edits.size(); i += 2 )
    {
        if( text.count(edits.at(i)) != 1 ) return false;
        text.replace(edits.at(i), edits.at(i + 1));
    }
    QFile f(path);
    return f.open(QIODevice::WriteOnly) && f.write(text.toUtf8()) > 0;
}

/* Every failure seam these tests use, off again on every way out. */
struct RenderFailureScope
{
    ~RenderFailureScope() { off(); }
    static void off()
    {
        amazeDemosaicSetAllocationFailureForTesting(0);
        debayerAmazeSetAllocationFailureForTesting(0);
        mlvCacheSetRawAcquisitionFailureForTesting(0);
    }
};

const char kNoSuchTest[] = "BatchRunnerCli.NoTestHasThisName";

struct EncoderMarkScope
{
    explicit EncoderMarkScope(const QString &value) { qputenv(kEncoderStandInVar, value.toLatin1()); }
    ~EncoderMarkScope() { qunsetenv(kEncoderStandInVar); }
};

/* The mark this process gives its children. */
QString ownMark() { return QStringLiteral("%1x%2@25:%3").arg(QString::number(kPlainWidth), QString::number(kPlainHeight),
                                                             QString::number(QCoreApplication::applicationPid())); }

/* The mark names no test: an encoder call the stand-in does not know is a test run, and it must not run this suite again. */
struct EncoderStandInScope : EncoderMarkScope
{
    EncoderStandInScope() : EncoderMarkScope(ownMark() + QLatin1Char('/') + QString::fromLatin1(kNoSuchTest)) {}
};

QList<QStringList> encoderCalls(const QString &input, const QString &output)
{
    return ::encoderCalls(kPlainWidth, kPlainHeight, 25, input, output);
}

/* What this process would answer in main() if it had been started with these arguments. */
int standInAnswerTo(const QStringList &arguments)
{
    std::vector<QByteArray> words{ QByteArrayLiteral("pipeline_tests") };
    for( const QString &argument : arguments ) words.push_back(QFile::encodeName(argument));
    std::vector<char *> argv;
    for( QByteArray &word : words ) argv.push_back(word.data());
    argv.push_back(nullptr);
    return renderFailureEncoderStandIn(static_cast<int>(words.size()), argv.data());
}

/* This executable started again, in an empty folder and with nothing to read. mark: the stand-in's variable, not set when null.
 * noTemp: its folder for temporary files does not exist, so every test that needs one fails. */
struct ChildRun
{
    int exitCode = -1;
    QByteArray output;
    QStringList passed; /* the tests it ran, each has to pass */
    int files = 0;      /* in its folder, afterwards */
};

ChildRun runChild(const QString &mark, const QString &gtestFilter, const QStringList &arguments, bool noTemp = false)
{
    ChildRun run;
    QTemporaryDir cwd;
    ASSERT_TRUE(cwd.isValid());
    QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
    env.remove(QString::fromLatin1(kEncoderStandInVar));
    env.remove(QStringLiteral("GTEST_FILTER"));
    if( !mark.isNull() ) env.insert(QString::fromLatin1(kEncoderStandInVar), mark);
    if( !gtestFilter.isNull() ) env.insert(QStringLiteral("GTEST_FILTER"), gtestFilter);
    if( noTemp )
        for( const char *name : { "TMP", "TEMP", "TMPDIR" } )
            env.insert(QString::fromLatin1(name), QDir::toNativeSeparators(QDir(cwd.path()).filePath(QStringLiteral("none"))));
    QProcess child;
    child.setProcessEnvironment(env);
    child.setWorkingDirectory(cwd.path());
    child.setProcessChannelMode(QProcess::MergedChannels);
    child.setStandardInputFile(QProcess::nullDevice());
    child.start(QCoreApplication::applicationFilePath(), arguments);
    ASSERT_TRUE(child.waitForFinished(120000));
    run.exitCode = child.exitStatus() == QProcess::NormalExit ? child.exitCode() : -1;
    run.output = child.readAll();
    for( const QByteArray &line : run.output.split('\n') )
        if( line.startsWith("[PASS] ") ) run.passed << QString::fromLatin1(line.mid(7).trimmed());
    run.files = static_cast<int>(QDir(cwd.path()).entryList(QDir::Files | QDir::Hidden).size());
    return run;
}

/* Two quick tests, for a child to run. */
const char kQuickTest[] = "BatchRunnerCli.AnOutputNamedLikeAReservedPartialIsRefused";
const char kOtherQuickTest[] = "BatchRunnerCli.AStandInMarkHasABoundedSize";

/* The playback entry at scale 1 renders at full resolution, not through the half-size proxy. */
struct FullPlaybackResolutionScope
{
    const int level = mlvPlaybackProxyLevel();
    FullPlaybackResolutionScope() { mlvSetPlaybackProxyLevel(0); }
    ~FullPlaybackResolutionScope() { mlvSetPlaybackProxyLevel(level); }
};

/* Another program that keeps a file from being removed, as a virus scanner does: on Windows an open without delete sharing.
 * Elsewhere an open file can be removed, so its folder loses the write permission instead (root ignores that). */
class RemovalBlock
{
public:
    ~RemovalBlock() { release(); }
    RemovalBlock() = default;
    RemovalBlock(const RemovalBlock &) = delete;
    RemovalBlock &operator=(const RemovalBlock &) = delete;
#ifdef Q_OS_WIN
    static bool possible() { return true; }
    bool hold(const QString &path)
    {
        m_file = CreateFileW(reinterpret_cast<const wchar_t *>(QDir::toNativeSeparators(path).utf16()), GENERIC_READ,
                             FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        return m_file != INVALID_HANDLE_VALUE;
    }
    void release()
    {
        if( m_file != INVALID_HANDLE_VALUE ) CloseHandle(m_file);
        m_file = INVALID_HANDLE_VALUE;
    }
private:
    HANDLE m_file = INVALID_HANDLE_VALUE;
#else
    static bool possible() { return geteuid() != 0; }
    bool hold(const QString &path)
    {
        m_folder = QFile::encodeName(QFileInfo(path).absolutePath());
        return chmod(m_folder.constData(), 0555) == 0;
    }
    void release()
    {
        if( !m_folder.isEmpty() ) chmod(m_folder.constData(), 0755);
        m_folder.clear();
    }
private:
    QByteArray m_folder;
#endif
};

/* The clock of the partial's removal, faked: a failed try takes tryMs, a wait takes what was asked for plus overshootMs (it ends
 * late), and the program that holds the file lets go at releaseAt (0: it never held it, -1: it never lets go). The read after a
 * wait costs nothing, every other read but the first follows a failed try. No real time passes. */
struct FakeRemoval
{
    qint64 tryMs = 0;
    qint64 overshootMs = 0;
    qint64 releaseAt = 0;
    bool cancelToo = false; /* exportPlainClip: the user cancels while the frame fails */
    qint64 now = 0;
    int clockReads = 0;
    bool waited = false; /* since the last read */
    int waits = 0;
    RemovalBlock block;
    QString heldPath;
    qint64 deletedAt = -1; /* the program that holds deletedPath removes it itself then, -1: never */
    QString deletedPath;
    void advance(qint64 ms)
    {
        now += ms;
        const bool deletes = deletedAt >= 0 && now >= deletedAt;
        if( deletes || (releaseAt >= 0 && now >= releaseAt) ) block.release();
        if( deletes ) QFile::remove(deletedPath);
    }
};
FakeRemoval *s_fakeRemoval = nullptr;

/* The same clock in tenths of a millisecond; the product reads whole ones, rounded down, as QElapsedTimer gives them. A try takes no
 * time, but starts gap after the reading before it. The first wait ends at wakeAt, every later one on time, and the file is let go at
 * releaseAt. */
struct FakeRemovalInTenths
{
    qint64 now = 0;
    qint64 wakeAt = 0;
    qint64 releaseAt = 0;
    qint64 gap = 0;
    qint64 firstReading = 0; /* as the product got it, and so is guardReading */
    qint64 guardReading = 0; /* the first one, or one after a wait: the loop tries next, or stops */
    qint64 guardAt = 0;      /* the true time of that reading */
    qint64 triedAfter = 0;   /* guardAt of the last try */
    int triesAfterBound = 0; /* tries that follow a reading of 2000 ms or more */
    int clockReads = 0;
    int waits = 0;
    bool waited = false; /* since the last read */
    RemovalBlock block;
    void advanceTo(qint64 at)
    {
        now = at;
        if( now >= releaseAt ) block.release();
    }
    void tried()
    {
        triedAfter = guardAt;
        if( guardReading - firstReading >= 2000 ) ++triesAfterBound;
    }
};
FakeRemovalInTenths *s_fakeTenths = nullptr;

struct FakeRemovalScope
{
    BatchRunner::PartialRemovalClock clock;
    explicit FakeRemovalScope(FakeRemoval *removal)
    {
        s_fakeRemoval = removal;
        clock.nowMs = []() -> qint64 {
            if( s_fakeRemoval->clockReads++ > 0 && !s_fakeRemoval->waited ) s_fakeRemoval->advance(s_fakeRemoval->tryMs);
            s_fakeRemoval->waited = false;
            return s_fakeRemoval->now;
        };
        clock.sleepMs = [](int ms) {
            ++s_fakeRemoval->waits;
            s_fakeRemoval->waited = true;
            s_fakeRemoval->advance(ms + s_fakeRemoval->overshootMs);
        };
        BatchRunner::setPartialRemovalClockForTests(&clock);
    }
    ~FakeRemovalScope() { BatchRunner::setPartialRemovalClockForTests(nullptr); }
};

void holdThePartialIn(const QString &folder, FakeRemoval &removal)
{
    if( removal.releaseAt == 0 ) return; /* it never held it */
    const QFileInfoList partials = QDir(folder).entryInfoList(QStringList() << QStringLiteral("*mlvapp-partial*"), QDir::Files);
    if( partials.size() == 1 && removal.block.hold(partials.first().absoluteFilePath()) )
        removal.heldPath = partials.first().absoluteFilePath();
}

void endTheHold(FakeRemoval &removal) { removal.block.release(); }

/* A scaled export whose pool cannot start while another program has the partial open. What holds for every such run: the typed
 * line, exit 4, and a partial that stays is named as kept, once, and one that is gone never. */
ScalePoolRun failedScalePoolStartWith(FakeRemoval &removal)
{
    ScalePoolRun run;
    {
        FakeRemovalScope clock(&removal);
        run = runWithScalePoolHook(64, BeforeLoop::Nothing, true, false, &removal);
    }
    const QStringList kept = linesStartingWith(run.log, QStringLiteral("[BATCH] WARNING RENDER_PARTIAL_KEPT path="));
    std::printf("[SCALE-POOL] failed start: let go at %lld ms, one try %lld ms, waits end %lld ms late: held=%d exit=%d files_left=%d "
                "kept_lines=%d waits=%d fake_ms=%lld\n", static_cast<long long>(removal.releaseAt), static_cast<long long>(removal.tryMs),
                static_cast<long long>(removal.overshootMs), removal.heldPath.isEmpty() ? 0 : 1, run.exitCode, run.filesLeft,
                static_cast<int>(kept.size()), removal.waits, static_cast<long long>(removal.now));
    ASSERT_EQ(removal.releaseAt == 0, removal.heldPath.isEmpty());
    ASSERT_EQ(4, run.exitCode);
    ASSERT_EQ(1, static_cast<int>(linesStartingWith(run.log, kScalePoolError).size()));
    ASSERT_EQ(1, static_cast<int>(linesStartingWith(run.log, QStringLiteral("[BATCH] COMPLETE files=1 succeeded=0 failed=1 ")).size()));
    ASSERT_EQ(run.filesLeft, static_cast<int>(kept.size()));
    ASSERT_TRUE(kept.isEmpty() || kept.first().contains(QFileInfo(removal.heldPath).fileName()));
    return run;
}

struct PlainExport
{
    int exitCode = -1;
    QString log;
    int finals = 0;
    int partials = 0;
    QByteArray bytes; /* what the encoder received, read back from the published file */
};

QByteArray frameOf(const QByteArray &bytes, int frame) { return bytes.mid(frame * kPlainFrameBytes, kPlainFrameBytes); }

/* One value in every sample: a frame without a picture. */
bool isFlat(const QByteArray &rgb48)
{
    for( int i = 2; i + 1 < rgb48.size(); i += 2 )
        if( rgb48.at(i) != rgb48.at(0) || rgb48.at(i + 1) != rgb48.at(1) ) return false;
    return rgb48.size() >= 2;
}

bool isFlat(const std::vector<uint16_t> &samples)
{
    for( const uint16_t v : samples ) if( v != samples.front() ) return false;
    return !samples.empty();
}

std::string sha1Of(const void *data, size_t size)
{
    return QCryptographicHash::hash(QByteArray(static_cast<const char *>(data), static_cast<qsizetype>(size)),
                                    QCryptographicHash::Sha1).toHex().toStdString();
}

/* failedCall: 1-based AMaZE call that fails, 0 for none. forcedHqRawFailure: forced dual ISO HQ and every raw read fails.
 * removal: another program opens the partial while the frame fails (the hook runs on the rendering thread), as it says. */
PlainExport exportPlainClip(int failedCall, int emptyFrame = -1, bool forcedHqRawFailure = false, FakeRemoval *removal = nullptr)
{
    struct Holder { QString folder; FakeRemoval *removal; } holder{ QString(), removal };
    struct HookOff { ~HookOff() { mlvSetFrameRenderFailedHookForTest(nullptr, nullptr); } } hookOff;
    PlainExport r;
    QTemporaryDir dir;
    const QString clip = fixtureCopyNamed(dir, QStringLiteral("plain")); /* a named copy; its bytes are replaced below */
    const QString receipt = QDir(dir.path()).filePath(QStringLiteral("plain.marxml"));
    const QString out = QDir(dir.path()).filePath(QStringLiteral("out"));
    const QString log = QDir(dir.path()).filePath(QStringLiteral("run.log"));
    ASSERT_TRUE(!clip.isEmpty() && QDir().mkpath(out));
    ASSERT_TRUE(writePlainClip(clip, emptyFrame) && writePlainReceipt(receipt, forcedHqRawFailure));
    {
        BatchCliScope scope(log);
        EncoderStandInScope standIn;
        RenderFailureScope failure;
        useRenderedH264(QCoreApplication::applicationFilePath());
        BatchContext::setReceiptPath(receipt);
        if( failedCall > 0 ) amazeDemosaicSetAllocationFailureForTesting(failedCall + 1);
        if( forcedHqRawFailure ) mlvCacheSetRawAcquisitionFailureForTesting(1);
        std::unique_ptr<FakeRemovalScope> clock;
        if( removal )
        {
            holder.folder = out;
            clock.reset(new FakeRemovalScope(removal));
            mlvSetFrameRenderFailedHookForTest([](void *context) {
                Holder *h = static_cast<Holder *>(context);
                const QFileInfoList partials = QDir(h->folder).entryInfoList(QStringList() << QStringLiteral("*mlvapp-partial*"), QDir::Files);
                if( partials.size() == 1 && h->removal->block.hold(partials.first().absoluteFilePath()) )
                    h->removal->heldPath = partials.first().absoluteFilePath();
                if( h->removal->cancelToo ) std::raise(SIGINT);
            }, &holder);
        }
        r.exitCode = BatchRunner::run(clip, out);
    }
    r.log = readText(log);
    r.partials = partialMarkersUnder(out);
    if( removal ) removal->block.release(); /* so the folder can be removed */
    const QFileInfoList finals = QDir(out).entryInfoList(QStringList() << QStringLiteral("plain.mp4"), QDir::Files);
    r.finals = static_cast<int>(finals.size());
    if( r.finals == 1 )
    {
        QFile f(finals.first().absoluteFilePath());
        if( f.open(QIODevice::ReadOnly) ) r.bytes = f.readAll();
    }
    std::printf("[RENDER-FAILURE] export failedCall=%d emptyFrame=%d exit=%d finals=%d partials=%d bytes=%d flat=%d%d%d sha1=%s\n",
                failedCall, emptyFrame, r.exitCode, r.finals, r.partials, static_cast<int>(r.bytes.size()),
                isFlat(frameOf(r.bytes, 0)) ? 1 : 0, isFlat(frameOf(r.bytes, 1)) ? 1 : 0, isFlat(frameOf(r.bytes, 2)) ? 1 : 0,
                sha1Of(r.bytes.constData(), static_cast<size_t>(r.bytes.size())).c_str());
    if( r.exitCode != 0 )
        for( const QString &line : r.log.split(QLatin1Char('\n')) )
            if( line.contains(QStringLiteral("ERROR")) || line.contains(QStringLiteral("ABORTED")) )
                std::printf("[RENDER-FAILURE]   %s\n", line.trimmed().toUtf8().constData());
    return r;
}

void assertRefusedAt(const PlainExport &r, int frameIndex)
{
    ASSERT_EQ(4, r.exitCode);
    ASSERT_EQ(0, r.finals);
    ASSERT_EQ(0, r.partials);
    ASSERT_EQ(1, static_cast<int>(r.log.count(QStringLiteral("RENDER_FRAME_FAILED"))));
    ASSERT_TRUE(r.log.contains(QStringLiteral("[BATCH] ERROR: RENDER_FRAME_FAILED clip=plain frame=%1").arg(frameIndex)));
    ASSERT_TRUE(r.log.contains(QStringLiteral("[BATCH] RENDER_DUAL_ISO_ABORTED clip=plain frames=%1/3 ").arg(frameIndex)));
}

enum class RenderEntry { Frame16, Frame8, Frame8Scaled1 };
enum class FailingStep { AmazeOnce, RawRead };

std::vector<uint16_t> renderBy(MlvPipelineFixture &fixture, RenderEntry entry, uint64_t frame)
{
    if( entry == RenderEntry::Frame16 ) return fixture.renderFrame16(frame, 1);
    const std::vector<uint8_t> frame8 = entry == RenderEntry::Frame8 ? fixture.renderFrame8(frame, 1)
                                                                     : fixture.renderFrame8Scaled(frame, 1, 1);
    return std::vector<uint16_t>(frame8.begin(), frame8.end());
}

/* direct8 false: sharpening on, which the direct 8-bit route does not take. The clip has a neutral extension, as
 * corrupt_clip_fixture.h's generated clips do (the open does not look at it). */
void openPlainFixture(MlvPipelineFixture &fixture, const QTemporaryDir &dir, bool direct8)
{
    const QString clip = QDir(dir.path()).filePath(QStringLiteral("engine.plainbin"));
    const QString receipt = QDir(dir.path()).filePath(QStringLiteral("engine.marxml"));
    QString error;
    ASSERT_TRUE(writePlainClip(clip) && writePlainReceipt(receipt));
    ASSERT_TRUE(fixture.openClipFile(clip, &error));
    ASSERT_TRUE(ReceiptLoader::loadFromFile(receipt, &fixture.receipt(), &error));
    ASSERT_TRUE(fixture.applyReceipt(&error));
    ASSERT_EQ(1, static_cast<int>(doesMlvAlwaysUseAmaze(fixture.video())));
    ASSERT_EQ(kPlainWidth, fixture.width());
    ASSERT_EQ(kPlainHeight, fixture.height());
    if( !direct8 ) processingSetSharpening(fixture.processing(), 0.5);
    ASSERT_EQ(direct8 ? 1 : 0, processingCanUseDirect8BitOutput(fixture.processing()) != 0 ? 1 : 0);
}

/* Fails frame 1 once, renders it again, and compares that with a clip object that never saw a failure. The picture is
 * checked before the flag, so on a tree without the flag the black frame out of the cache is what fails the row. */
void assertAFailedFrameIsRenderedAgain(const char *row, RenderEntry entry, bool direct8, FailingStep step)
{
    QTemporaryDir controlDir;
    QTemporaryDir dir;
    ASSERT_TRUE(controlDir.isValid() && dir.isValid());
    FullPlaybackResolutionScope fullResolution;
    MlvPipelineFixture untouched;
    openPlainFixture(untouched, controlDir, direct8);
    const std::vector<uint16_t> control = renderBy(untouched, entry, 1);
    const int controlFlag = mlvLastFrameRenderFailed();
    const int controlDirect = getMlvLastProcessed8DirectPathActive();

    MlvPipelineFixture fixture;
    openPlainFixture(fixture, dir, direct8);
    RenderFailureScope failure;
    if( step == FailingStep::AmazeOnce ) amazeDemosaicSetAllocationFailureForTesting(2);
    else mlvCacheSetRawAcquisitionFailureForTesting(1);
    const std::vector<uint16_t> first = renderBy(fixture, entry, 1);
    const int firstFlag = mlvLastFrameRenderFailed();
    RenderFailureScope::off();
    const std::vector<uint16_t> second = renderBy(fixture, entry, 1);
    const int secondFlag = mlvLastFrameRenderFailed();
    const int secondHit = getMlvLastProcessed8CacheHit();
    const int secondDirect = getMlvLastProcessed8DirectPathActive();
    std::printf("[RENDER-FAILURE] %s first flat=%d flag=%d; second flat=%d flag=%d equalsControl=%d cacheHit8=%d direct8=%d; "
                "control first=%u last=%u flat=%d flag=%d direct8=%d sha1=%s\n",
                row, isFlat(first) ? 1 : 0, firstFlag, isFlat(second) ? 1 : 0, secondFlag, second == control ? 1 : 0, secondHit,
                secondDirect, static_cast<unsigned>(control.front()), static_cast<unsigned>(control.back()),
                isFlat(control) ? 1 : 0, controlFlag, controlDirect,
                sha1Of(control.data(), control.size() * sizeof(uint16_t)).c_str());

    ASSERT_FALSE(isFlat(control));
    ASSERT_TRUE(isFlat(first));
    if( entry != RenderEntry::Frame16 ) ASSERT_EQ(direct8 ? 1 : 0, controlDirect);
    ASSERT_EQ(0, mlvFrameIsKnownBad(fixture.video(), 1));
    ASSERT_TRUE(second == control);
    ASSERT_EQ(1, firstFlag);
    ASSERT_EQ(0, secondFlag);
    ASSERT_EQ(0, controlFlag);
    if( entry != RenderEntry::Frame16 ) ASSERT_EQ(direct8 ? 1 : 0, secondDirect);
}

} // namespace

/* R1: the second of three frames runs out of memory once. The export used to publish it black with exit 0. */
TEST(BatchRunnerCli, RenderFailureRefusesTheExport)
{
    assertRefusedAt(exportPlainClip(2), 1);
}

/* The count the other rows stand on: call k is frame k, and three frames make exactly three calls. */
TEST(BatchRunnerCli, RenderFailureRefusesTheFrameThatFailed)
{
    const PlainExport fourth = exportPlainClip(4); /* there is no fourth call */
    ASSERT_EQ(0, fourth.exitCode);
    ASSERT_EQ(1, fourth.finals);
    assertRefusedAt(exportPlainClip(1), 0);
    assertRefusedAt(exportPlainClip(3), 2);
}

/* r9, the join with PR 1167: its evidence run refuses a failed decode too, with a line of its own. A failed render fails both
 * checks and gives one report, this one; a frame known to be unreadable is no failed render and gets the evidence line. */
TEST(BatchRunnerCli, RenderFailureInAnEvidenceRunIsReportedOnce)
{
    struct EvidenceScope
    {
        const QByteArray before = qgetenv("MLVAPP_PROFILE_LOOK_ASSIST_RECEIPT");
        EvidenceScope() { qputenv("MLVAPP_PROFILE_LOOK_ASSIST_RECEIPT", "1"); }
        ~EvidenceScope()
        {
            if( before.isNull() ) qunsetenv("MLVAPP_PROFILE_LOOK_ASSIST_RECEIPT");
            else qputenv("MLVAPP_PROFILE_LOOK_ASSIST_RECEIPT", before);
        }
    } evidence;
    ASSERT_EQ(1, mlvLookAssistEvidenceEnabled());
    const QString decodeLine = QStringLiteral("[BATCH] ERROR: Frame decode failed at");
    const QString encodeLine = QStringLiteral("rendered-video encode failed");

    const PlainExport clean = exportPlainClip(0);
    ASSERT_EQ(0, clean.exitCode);
    ASSERT_EQ(1, clean.finals);
    ASSERT_TRUE(clean.log.contains(QStringLiteral("[BATCH] LOOK_ASSIST render "))); /* the evidence run was on */

    const PlainExport failed = exportPlainClip(2);
    assertRefusedAt(failed, 1);
    ASSERT_FALSE(failed.log.contains(decodeLine));
    ASSERT_FALSE(failed.log.contains(encodeLine));

    const PlainExport unreadable = exportPlainClip(0, 1);
    ASSERT_EQ(4, unreadable.exitCode);
    ASSERT_EQ(0, unreadable.finals);
    ASSERT_EQ(0, unreadable.partials);
    ASSERT_EQ(1, static_cast<int>(unreadable.log.count(decodeLine)));
    ASSERT_FALSE(unreadable.log.contains(QStringLiteral("RENDER_FRAME_FAILED")));
}

/* sol r4 blocker 1: another program has the partial open when the failed export removes it, and lets go 300 ms later. The one
 * removal attempt left the file behind; both exits that name the removal (the failure's and the cancel's) try again. */
TEST(BatchRunnerCli, RenderFailureRemovesAPartialThatIsHeldForAMoment)
{
    if( !RemovalBlock::possible() ) SKIP_TEST("root removes the file whatever the folder's permissions are");
    for( const bool cancelToo : { false, true } )
    {
        FakeRemoval removal;
        removal.releaseAt = 300;
        removal.cancelToo = cancelToo;
        const PlainExport r = exportPlainClip(2, -1, false, &removal);
        std::printf("[RENDER-FAILURE] held 300 ms cancel=%d: held=%d exit=%d finals=%d partials=%d waits=%d fake_ms=%lld\n",
                    cancelToo ? 1 : 0, removal.heldPath.isEmpty() ? 0 : 1, r.exitCode, r.finals, r.partials, removal.waits,
                    static_cast<long long>(removal.now));
        ASSERT_FALSE(removal.heldPath.isEmpty());
        ASSERT_EQ(4, r.exitCode);
        ASSERT_EQ(0, r.finals);
        ASSERT_EQ(0, r.partials);
        ASSERT_FALSE(r.log.contains(QStringLiteral("RENDER_PARTIAL_KEPT")));
        const QStringList receipt = linesStartingWith(r.log, cancelToo ? QStringLiteral("[BATCH] RENDER_CANCELLED plain ")
                                                                       : QStringLiteral("[BATCH] RENDER_DUAL_ISO_ABORTED clip=plain "));
        ASSERT_EQ(1, static_cast<int>(receipt.size()));
        ASSERT_TRUE(QDir::cleanPath(receipt.first().section(QStringLiteral("partial_removed="), 1).trimmed()) == QDir::cleanPath(removal.heldPath));
        ASSERT_TRUE(removal.now >= 300 && removal.now <= 350);
    }
}

/* A file held longer than the bound stays: the export is refused all the same, publishes nothing, names the file as kept (not
 * as removed), and stops trying. */
TEST(BatchRunnerCli, RenderFailureNamesAPartialThatStaysHeld)
{
    if( !RemovalBlock::possible() ) SKIP_TEST("root removes the file whatever the folder's permissions are");
    FakeRemoval removal;
    removal.releaseAt = -1;
    const PlainExport r = exportPlainClip(2, -1, false, &removal);
    std::printf("[RENDER-FAILURE] held for good: exit=%d finals=%d partials=%d waits=%d fake_ms=%lld\n", r.exitCode, r.finals,
                r.partials, removal.waits, static_cast<long long>(removal.now));
    ASSERT_FALSE(removal.heldPath.isEmpty());
    ASSERT_EQ(4, r.exitCode);
    ASSERT_EQ(0, r.finals);
    ASSERT_EQ(1, r.partials);
    const QStringList kept = linesStartingWith(r.log, QStringLiteral("[BATCH] WARNING RENDER_PARTIAL_KEPT path="));
    ASSERT_EQ(1, static_cast<int>(kept.size()));
    ASSERT_TRUE(kept.first().contains(QFileInfo(removal.heldPath).fileName()));
    ASSERT_EQ(1, static_cast<int>(r.log.count(QStringLiteral("[BATCH] RENDER_DUAL_ISO_ABORTED clip=plain frames=1/3 partial_removed=none"))));
    ASSERT_EQ(0, static_cast<int>(r.log.count(QStringLiteral("RENDER_VERIFIED"))));
    ASSERT_TRUE(r.log.contains(QStringLiteral("[BATCH] COMPLETE files=1 succeeded=0 failed=1 ")));
    ASSERT_EQ(2000, static_cast<int>(removal.now)); /* it tried up to the bound, and no longer */
}

/* BATCH-SCALE-POOL-HOIST-1 r7 (sol r6 2): the exit of a scale pool that cannot start tried to remove the partial once and ignored
 * the answer. It takes the same bounded removal now; without another program at the file nothing waits, as before. */
TEST(BatchRunnerCli, ScalePoolStart_AFailedStartRemovesAPartialThatIsHeldForAMoment)
{
    if( !RemovalBlock::possible() ) SKIP_TEST("root removes the file whatever the folder's permissions are");
    FakeRemoval notHeld;
    ASSERT_EQ(0, failedScalePoolStartWith(notHeld).filesLeft);
    ASSERT_EQ(0, notHeld.waits);
    FakeRemoval removal;
    removal.releaseAt = 300;
    ASSERT_EQ(0, failedScalePoolStartWith(removal).filesLeft);
    ASSERT_TRUE(removal.now >= 300 && removal.now <= 350);
}

TEST(BatchRunnerCli, ScalePoolStart_AFailedStartNamesAPartialThatStaysHeld)
{
    if( !RemovalBlock::possible() ) SKIP_TEST("root removes the file whatever the folder's permissions are");
    FakeRemoval removal;
    removal.releaseAt = -1;
    ASSERT_EQ(1, failedScalePoolStartWith(removal).filesLeft); /* and named once, see there */
    ASSERT_EQ(2000, static_cast<int>(removal.now)); /* it tried up to the bound, and no longer */
}

/* r11 (sol r10 1, the same fault in the exits a failed start can take): problem lines that cannot be made, without and with another
 * program at the partial. The clip still ends with exit 4 and the partial is removed when it can be. lost, lostHeld: how many lines. */
static void failedStartThatLosesLines(BeforeLoop cancel, LinesLost linesLost, int lost, int lostHeld)
{
    for( const bool held : { false, true } )
    {
        FakeRemoval removal;
        removal.releaseAt = held ? -1 : 0;
        ScalePoolRun run;
        {
            FakeRemovalScope clock(&removal);
            run = runWithScalePoolHook(64, cancel, true, false, &removal, linesLost);
        }
        ASSERT_EQ(held, !removal.heldPath.isEmpty());
        ASSERT_EQ(4, run.exitCode);
        ASSERT_EQ(held ? lostHeld : lost, s_scaleLostCount);
        ASSERT_EQ(linesLost == LinesLost::LaterLines ? 1 : 0, static_cast<int>(linesStartingWith(run.log, kScalePoolError).size()));
        ASSERT_EQ(1, static_cast<int>(linesStartingWith(run.log, QStringLiteral("[BATCH] COMPLETE files=1 succeeded=0 failed=1 ")).size()));
        ASSERT_EQ(held ? 1 : 0, run.filesLeft);
    }
}

TEST(BatchRunnerCli, ScalePoolStart_AFailedStartWithNoLineAtAllIsStillAFailedClip)
{
    if( !RemovalBlock::possible() ) SKIP_TEST("root removes the file whatever the folder's permissions are");
    failedStartThatLosesLines(BeforeLoop::Nothing, LinesLost::EveryLine, 2, 3); /* the start's, the kept-file warning, the exit's */
}

TEST(BatchRunnerCli, ScalePoolStart_AFailedStartWhoseExitLineCannotBeMadeIsStillAFailedClip)
{
    if( !RemovalBlock::possible() ) SKIP_TEST("root removes the file whatever the folder's permissions are");
    failedStartThatLosesLines(BeforeLoop::Nothing, LinesLost::LaterLines, 1, 2);
}

/* A2 of the pass on 3f21c018: a cancel during the failed start takes the cancel exit. Its removal and its line are one step, so a
 * kept-file warning that cannot be made takes the line with it. */
TEST(BatchRunnerCli, ScalePoolStart_ACancelledFailedStartWhoseLineCannotBeMadeKeepsItsExit)
{
    if( !RemovalBlock::possible() ) SKIP_TEST("root removes the file whatever the folder's permissions are");
    failedStartThatLosesLines(BeforeLoop::CancelAtTheStart, LinesLost::LaterLines, 1, 1);
}

/* TIMING_SWEEP of that exit, on both sides of the bound, with quick tries and with a slow one whose wait ends late. The third point
 * (r8): quick tries, and the last wait ends at 2014 ms, after the file was let go at 2001 ms; only the look at the clock after the
 * wait keeps that file. Few points, because each is a whole export: the removal alone is swept on a fine grid in
 * PartialRemovalKeepsItsBound. */
TEST(BatchRunnerCli, ScalePoolStart_AFailedStartKeepsTheRemovalsBound)
{
    if( !RemovalBlock::possible() ) SKIP_TEST("root removes the file whatever the folder's permissions are");
    struct Point { qint64 tryMs; qint64 overshootMs; qint64 releaseAt; int left; };
    for( const Point &p : { Point{ 0, 0, 1999, 0 }, Point{ 0, 0, 2001, 1 }, Point{ 0, 15, 2001, 1 }, Point{ 680, 15, 1255, 0 },
                            Point{ 680, 15, 2001, 1 } } )
    {
        FakeRemoval removal;
        removal.tryMs = p.tryMs;
        removal.overshootMs = p.overshootMs;
        removal.releaseAt = p.releaseAt;
        ASSERT_EQ(p.left, failedScalePoolStartWith(removal).filesLeft);
        ASSERT_TRUE(removal.now <= 2000 + qMax(p.tryMs, p.overshootMs));
    }
}

/* TIMING_SWEEP: the removal alone, over how long the file is held (0 to 2500 ms and for good), how long one try takes, and how
 * late a wait ends (sol r5: asked for 1 ms at 1999 ms, awake at 2015 ms). Here a try starts at the reading before it, so none starts
 * later than 2000 ms after the first: the loop does not know when the file is let go, so a try after the bound would remove the file
 * that is let go at 2001 ms. */
TEST(BatchRunnerCli, PartialRemovalKeepsItsBound)
{
    if( !RemovalBlock::possible() ) SKIP_TEST("root removes the file whatever the folder's permissions are");
    const qint64 bound = 2000;
    const qint64 step = 50;
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString folder = QDir(dir.path()).filePath(QStringLiteral("out"));
    ASSERT_TRUE(QDir().mkpath(folder));
    const QString path = QDir(folder).filePath(QStringLiteral("held.mlvapp-partial-1-1.mp4"));
    BatchCliScope log(QDir(dir.path()).filePath(QStringLiteral("sweep.log")));
    QList<qint64> releases = { -1, 1, 1999, 2001 };
    for( qint64 at = 0; at <= 2500; at += 25 ) releases << at;
    int points = 0, removedPoints = 0, wrong = 0, afterBound = 0;
    /* overshoot: how late every wait ends. lost: how much earlier than the bound that can put the last try: 1 ms, because the clock is
     * read in whole ms and 2000 may already be later; with late waits a wait and its end. */
    struct LateWait { qint64 overshoot; qint64 lost; };
    for( const LateWait &late : { LateWait{ 0, 1 }, LateWait{ 1, step + 1 }, LateWait{ 15, step + 15 }, LateWait{ 100, step + 100 } } )
    for( const qint64 tryMs : { 0, 7, 170, 340, 680 } ) /* 170, 340, 680: the overrun may grow with one try, never faster */
    {
        qint64 longest = 0;
        for( const qint64 releaseAt : releases )
        {
            QFile f(path);
            ASSERT_TRUE(f.open(QIODevice::WriteOnly));
            f.close();
            FakeRemoval removal;
            removal.tryMs = tryMs;
            removal.overshootMs = late.overshoot;
            removal.releaseAt = releaseAt;
            if( releaseAt != 0 ) ASSERT_TRUE(removal.block.hold(path));
            QString answer;
            {
                FakeRemovalScope clock(&removal);
                answer = BatchRunner::removeRenderedPartialForTests(path);
            }
            const bool gone = !QFileInfo::exists(path);
            bool right = gone ? answer == path : answer.isEmpty(); /* a kept file is never answered as removed */
            if( releaseAt == 0 ) right = right && gone && removal.waits == 0 && removal.now == 0; /* the normal case: no wait */
            if( releaseAt > 0 && releaseAt <= bound - tryMs - late.lost ) right = right && gone;
            if( releaseAt < 0 || releaseAt > bound ) right = right && !gone;
            if( gone && releaseAt > 0 )
                right = right && removal.now >= releaseAt && removal.now <= releaseAt + tryMs + step + late.overshoot;
            if( gone && removal.now > bound ) { right = false; ++afterBound; } /* this try started after the bound */
            if( !gone ) right = right && removal.now >= bound;
            right = right && removal.now <= bound + qMax(tryMs, late.overshoot);
            if( removal.now > longest ) longest = removal.now;
            if( !right ) ++wrong;
            if( gone ) ++removedPoints;
            ++points;
            removal.block.release();
            ASSERT_TRUE(gone || QFile::remove(path));
        }
        std::printf("[RENDER-FAILURE] removal sweep: waits end %lld ms late, one try %lld ms, longest removal %lld ms\n",
                    static_cast<long long>(late.overshoot), static_cast<long long>(tryMs), static_cast<long long>(longest));
    }
    std::printf("[RENDER-FAILURE] removal sweep: points=%d removed=%d wrong=%d removed_after_bound=%d\n", points, removedPoints,
                wrong, afterBound);
    ASSERT_EQ(0, wrong);
}

/* TIMING_SWEEP, sol r6 blocker 1: started at 100000.1 ms and awake at 102000.8 ms, the clock reads 100000 and 102000, and a removal
 * started 0.7 ms after the bound. Here in 0.1 ms steps: where in its millisecond the first try starts, when the file is let go, and
 * when the wait ends. And, on a coarser grid of the first two, the time between a reading and the try after it, 0 to 5 ms (sol r7): no
 * program can close that gap, so a try may start later than the bound by it. The promise is about the readings: no try follows one of
 * 2000 ms or more, a wait that ends 1 ms or more before the bound is followed by one, and a kept file is named, once. */
TEST(BatchRunnerCli, PartialRemovalKeepsItsBoundBetweenTwoMilliseconds)
{
    if( !RemovalBlock::possible() ) SKIP_TEST("root removes the file whatever the folder's permissions are");
    const qint64 bound = 20000;
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString folder = QDir(dir.path()).filePath(QStringLiteral("out"));
    ASSERT_TRUE(QDir().mkpath(folder));
    const QString logPath = QDir(dir.path()).filePath(QStringLiteral("tenths.log"));
    struct ClockScope
    {
        BatchRunner::PartialRemovalClock clock;
        ClockScope()
        {
            clock.nowMs = []() -> qint64 {
                FakeRemovalInTenths &f = *s_fakeTenths;
                const qint64 reading = f.now / 10;
                const bool first = f.clockReads++ == 0;
                if( first ) f.firstReading = reading;
                if( first || f.waited )
                {
                    f.guardReading = reading;
                    f.guardAt = f.now;
                    f.advanceTo(f.now + f.gap);
                }
                else f.tried(); /* this reading follows a try that failed */
                f.waited = false;
                return reading;
            };
            clock.sleepMs = [](int ms) {
                s_fakeTenths->waited = true;
                s_fakeTenths->advanceTo(s_fakeTenths->waits++ == 0 ? s_fakeTenths->wakeAt : s_fakeTenths->now + ms * 10);
            };
            BatchRunner::setPartialRemovalClockForTests(&clock);
        }
        ~ClockScope() { BatchRunner::setPartialRemovalClockForTests(nullptr); }
    };
    QStringList keptNames, goneNames;
    int points = 0, wrong = 0, afterBound = 0, gaveUpEarly = 0, beganLater = 0;
    {
        BatchCliScope log(logPath);
        for( qint64 gap = 0; gap <= 50; gap += 10 )
        for( qint64 start = 1000000; start < 1000010; start += gap == 0 ? 1 : 3 )
        for( qint64 release = bound - 10; release <= bound + gap + 10; release += gap == 0 ? 1 : 10 )
        for( qint64 wake = bound - 20; wake <= bound + 10; ++wake )
        {
            const QString name = QStringLiteral("held-%1.mlvapp-partial-1-1.mp4").arg(points);
            const QString path = QDir(folder).filePath(name);
            QFile f(path);
            ASSERT_TRUE(f.open(QIODevice::WriteOnly));
            f.close();
            FakeRemovalInTenths removal;
            removal.now = start;
            removal.wakeAt = start + wake;
            removal.releaseAt = start + release;
            removal.gap = gap;
            ASSERT_TRUE(removal.block.hold(path));
            s_fakeTenths = &removal;
            QString answer;
            {
                ClockScope clock;
                answer = BatchRunner::removeRenderedPartialForTests(path);
            }
            s_fakeTenths = nullptr;
            const bool gone = !QFileInfo::exists(path);
            if( gone ) removal.tried(); /* the try that removed it; the clock is not read after it */
            const bool late = removal.triesAfterBound > 0;
            const bool early = wake <= bound - 10 && removal.triedAfter - start < wake;
            if( late ) ++afterBound;
            if( early ) ++gaveUpEarly;
            if( !late && removal.triedAfter + gap - start > bound ) ++beganLater; /* what the gap allows */
            if( late || early || (gone ? answer != path : !answer.isEmpty()) ) ++wrong;
            (gone ? goneNames : keptNames) << name;
            ++points;
            removal.block.release();
            ASSERT_TRUE(gone || QFile::remove(path));
        }
    }
    QStringList named;
    for( const QString &line : linesStartingWith(readText(logPath), QStringLiteral("[BATCH] WARNING RENDER_PARTIAL_KEPT path=")) )
        named << line.section(QLatin1Char('/'), -1).section(QLatin1Char(' '), 0, 0);
    const bool namedOnce = named == keptNames; /* every kept file, once, in this order, and no other */
    std::printf("[RENDER-FAILURE] removal sweep in 0.1 ms: points=%d removed=%d wrong=%d tries_after_bound=%d gave_up_early=%d "
                "began_later_by_the_gap=%d kept=%d kept_lines=%d named_once=%d\n", points, static_cast<int>(goneNames.size()), wrong,
                afterBound, gaveUpEarly, beganLater, static_cast<int>(keptNames.size()), static_cast<int>(named.size()), namedOnce ? 1 : 0);
    ASSERT_EQ(10230, points);
    ASSERT_TRUE(!goneNames.isEmpty() && !keptNames.isEmpty() && beganLater > 0);
    ASSERT_EQ(0, wrong);
    ASSERT_TRUE(namedOnce);
}

/* sol r6 blocker 2: seen at 1999 ms, removed by its holder at 2001 ms, awake at 2015 ms, and the log said the file was kept. What the
 * line says has to be true after the last wait: one line for a file that is still there, none for one that is gone. */
TEST(BatchRunnerCli, APartialThatIsGoneIsNotNamedAsKept)
{
    if( !RemovalBlock::possible() ) SKIP_TEST("root removes the file whatever the folder's permissions are");
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString folder = QDir(dir.path()).filePath(QStringLiteral("out"));
    const QString logPath = QDir(dir.path()).filePath(QStringLiteral("gone.log"));
    ASSERT_TRUE(QDir().mkpath(folder));
    struct Point { qint64 tryTakes; qint64 late; qint64 deletedAt; QString name; bool there; bool named; };
    QList<Point> points;
    {
        BatchCliScope log(logPath);
        for( const qint64 tryTakes : { 0, 1999 } ) /* 1999: the first try fails at 1999 ms, as in sol's input */
        for( const qint64 late : { 0, 15 } )
        for( const qint64 deletedAt : { -1, 1, 1000, 1998, 1999, 2000, 2001, 2014, 2015, 2016, 3000 } )
        {
            Point p{ tryTakes, late, deletedAt, QStringLiteral("held-%1.mlvapp-partial-1-1.mp4").arg(points.size()), false, false };
            const QString path = QDir(folder).filePath(p.name);
            QFile f(path);
            ASSERT_TRUE(f.open(QIODevice::WriteOnly));
            f.close();
            FakeRemoval removal;
            removal.tryMs = tryTakes;
            removal.overshootMs = late;
            removal.releaseAt = -1;
            removal.deletedAt = deletedAt;
            removal.deletedPath = path;
            ASSERT_TRUE(removal.block.hold(path));
            {
                FakeRemovalScope clock(&removal);
                p.named = !BatchRunner::removeRenderedPartialForTests(path).isEmpty();
            }
            p.there = QFileInfo::exists(path);
            points << p;
            removal.block.release();
            ASSERT_TRUE(!p.there || QFile::remove(path));
        }
    }
    const QStringList kept = linesStartingWith(readText(logPath), QStringLiteral("[BATCH] WARNING RENDER_PARTIAL_KEPT path="));
    int wrong = 0, falseLines = 0, there = 0;
    for( const Point &p : points )
    {
        const int lines = static_cast<int>(kept.filter(p.name).size());
        if( p.there ) ++there;
        if( !p.there && lines > 0 ) ++falseLines;
        if( lines != (p.there ? 1 : 0) || p.named ) ++wrong; /* another program removed it, so it is never answered as removed */
        if( p.tryTakes == 1999 && p.late == 15 )
            std::printf("[RENDER-FAILURE] seen at 1999 ms, deleted at %lld, awake at 2015: there=%d kept_lines=%d\n",
                        static_cast<long long>(p.deletedAt), p.there ? 1 : 0, lines);
    }
    std::printf("[RENDER-FAILURE] kept lines: points=%d still_there=%d false_lines=%d wrong=%d\n", static_cast<int>(points.size()), there,
                falseLines, wrong);
    ASSERT_TRUE(there > 0 && there < points.size());
    ASSERT_EQ(0, wrong);
}

/* The same with the real clock, once: the waits are real and they end. The file is let go after 10 s, so a loop that does not
 * stop removes it and fails here instead of running for ever. 10 s is five times the bound: after the 2 s only one late wake-up
 * and one failed try can follow, and a busy host has 8 s for them. */
TEST(BatchRunnerCli, PartialRemovalEndsOnTheRealClock)
{
    if( !RemovalBlock::possible() ) SKIP_TEST("root removes the file whatever the folder's permissions are");
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString folder = QDir(dir.path()).filePath(QStringLiteral("out"));
    const QString path = QDir(folder).filePath(QStringLiteral("held.mlvapp-partial-1-1.mp4"));
    ASSERT_TRUE(QDir().mkpath(folder));
    BatchCliScope log(QDir(dir.path()).filePath(QStringLiteral("real.log")));
    QFile f(path);
    ASSERT_TRUE(f.open(QIODevice::WriteOnly));
    f.close();
    RemovalBlock block;
    ASSERT_TRUE(block.hold(path));
    const qint64 limitMs = 10000;
    std::promise<void> removalEnded;
    std::thread holder([&block, limitMs, ended = removalEnded.get_future()]() {
        if( ended.wait_for(std::chrono::milliseconds(limitMs)) == std::future_status::timeout ) block.release();
    });
    QElapsedTimer timer;
    timer.start();
    const QString answer = BatchRunner::removeRenderedPartialForTests(path);
    const qint64 took = timer.elapsed();
    removalEnded.set_value();
    holder.join();
    std::printf("[RENDER-FAILURE] removal on the real clock: answer empty=%d took=%lld ms\n", answer.isEmpty() ? 1 : 0,
                static_cast<long long>(took));
    ASSERT_TRUE(answer.isEmpty() && QFileInfo::exists(path));
    ASSERT_TRUE(took >= 1900 && took < limitMs);
}

/* sol r4 blocker 2: a test run that inherits the stand-in's variable is still a test run. Row 1 is sol's command: the file -y
 * is then the hash output the caller asked for, never the stand-in's copy of its stdin. Row 2: nobody asked for a file -y.
 * Row 3: the variable is exactly what this process gives its encoders, and the options still say test run. */
TEST(BatchRunnerCli, AnInheritedStandInVariableDoesNotReplaceATestRun)
{
    const QString filter = QStringLiteral("--gtest_filter=BatchRunnerCli.RenderFailureRefusesTheExport");
    const QString hashOutput = QStringLiteral("--hash-output");
    struct Row { QString value; QStringList arguments; bool hashFile; };
    const QList<Row> rows = {
        { QStringLiteral("48x40@25"), QStringList{ filter, hashOutput, QStringLiteral("-y") }, true },
        { QStringLiteral("48x40@25"), QStringList{ filter, QStringLiteral("-y") }, false },
        { ownMark(), QStringList{ filter, QStringLiteral("-y") }, false } };
    int wrong = 0;
    for( const Row &row : rows )
    {
        QTemporaryDir cwd;
        ASSERT_TRUE(cwd.isValid());
        QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
        env.insert(QString::fromLatin1(kEncoderStandInVar), row.value);
        QProcess child;
        child.setProcessEnvironment(env);
        child.setWorkingDirectory(cwd.path());
        child.setProcessChannelMode(QProcess::MergedChannels);
        child.setStandardInputFile(QProcess::nullDevice());
        child.start(QCoreApplication::applicationFilePath(), row.arguments);
        ASSERT_TRUE(child.waitForFinished(120000));
        const bool ran = child.readAll().contains("[PASS] BatchRunnerCli.RenderFailureRefusesTheExport");
        const QString stray = QDir(cwd.path()).filePath(QStringLiteral("-y"));
        const bool exists = QFileInfo::exists(stray);
        const bool fileRight = row.hashFile ? readText(stray).startsWith(QLatin1Char('{')) : !exists;
        std::printf("[RENDER-FAILURE] inherited %s=%s args=%s: exit=%d ran=%d fileExists=%d fileRight=%d\n", kEncoderStandInVar,
                    row.value.toUtf8().constData(), row.arguments.join(QLatin1Char(' ')).toUtf8().constData(), child.exitCode(),
                    ran ? 1 : 0, exists ? 1 : 0, fileRight ? 1 : 0);
        if( child.exitCode() != 0 || !ran || !fileRight ) ++wrong;
    }
    ASSERT_EQ(0, wrong);

    /* The batch's own encode call, but the variable names this process, which is not the one that started this process. */
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString target = QDir(dir.path()).filePath(QStringLiteral("target.bin"));
    EncoderStandInScope standIn;
    ASSERT_EQ(-1, standInAnswerTo(encoderCalls(target, target).first()));
    ASSERT_FALSE(QFileInfo::exists(target));
}

/* sol r5 blocker 3: the mark names the real parent in every row, and only the arguments say what the process is. They have to be
 * one of the batch's encoder calls; anything else is a test run (the mark keeps it to one quick test). */
TEST(BatchRunnerCli, OnlyAnEncoderCallMakesTheStandIn)
{
    const QString quick = QStringLiteral("BatchRunnerCli.AnOutputNamedLikeAReservedPartialIsRefused");
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString input = QDir(dir.path()).filePath(QStringLiteral("input.bin"));
    QFile f(input);
    ASSERT_TRUE(f.open(QIODevice::WriteOnly) && f.write("frame") == 5);
    f.close();
    struct Row { const char *size; QStringList arguments; bool testRun; };
    const QList<Row> rows = {
        { "48x40", QStringList{ QStringLiteral("-platform"), QStringLiteral("offscreen") }, true },
        { "48x40", QStringList{ QStringLiteral("-qwindowtitle"), QStringLiteral("-y") }, true },
        { "48x40", QStringList(), true },
        { "48x40", QStringList{ QStringLiteral("-y"), QStringLiteral("out.bin") }, true },
        { "8192x8192", QStringList{ QStringLiteral("-hide_banner"), QStringLiteral("-i"), input }, false } };
    int wrong = 0;
    for( const Row &row : rows )
    {
        QTemporaryDir cwd;
        ASSERT_TRUE(cwd.isValid());
        QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
        env.insert(QString::fromLatin1(kEncoderStandInVar), QStringLiteral("%1@25:%2/%3").arg(QString::fromLatin1(row.size),
                                                                QString::number(QCoreApplication::applicationPid()), quick));
        QProcess child;
        child.setProcessEnvironment(env);
        child.setWorkingDirectory(cwd.path());
        child.setProcessChannelMode(QProcess::MergedChannels);
        child.setStandardInputFile(QProcess::nullDevice());
        child.start(QCoreApplication::applicationFilePath(), row.arguments);
        ASSERT_TRUE(child.waitForFinished(120000));
        const QByteArray output = child.readAll();
        const bool ran = output.contains("[PASS] " + quick.toUtf8()) && output.count("[PASS] ") == 1;
        const int files = static_cast<int>(QDir(cwd.path()).entryList(QDir::Files | QDir::Hidden).size());
        const bool right = row.testRun ? ran && child.exitCode() == renderFailureNarrowedRunPassed && files == 0
                                       : !ran && child.exitCode() == 1 && output.contains(QByteArray(row.size) + " [SAR 1:1");
        std::printf("[RENDER-FAILURE] own mark %s args=[%s]: exit=%d ran=%d files=%d right=%d\n", row.size,
                    row.arguments.join(QLatin1Char(' ')).toUtf8().constData(), child.exitCode(), ran ? 1 : 0, files, right ? 1 : 0);
        if( !right ) ++wrong;
    }
    ASSERT_EQ(0, wrong);

    /* Every encoder call with one word missing, one word changed, or a word more in front, behind, or before the output. The output's
     * folder does not exist, so an accepted encode answers 96 before it reads anything. */
    const QString noOutput = QDir(dir.path()).filePath(QStringLiteral("nofolder/out.mp4"));
    EncoderMarkScope mark(QStringLiteral("48x40@25:%1").arg(parentProcessId()));
    int calls = 0, accepted = 0;
    const auto refuse = [&](const QStringList &arguments) {
        ++calls;
        if( standInAnswerTo(arguments) == -1 ) return;
        ++accepted;
        std::printf("[RENDER-FAILURE] accepted as the encoder: %s\n", arguments.join(QLatin1Char(' ')).toUtf8().constData());
    };
    for( const QStringList &call : encoderCalls(input, noOutput) )
    {
        for( int i = 0; i < call.size(); ++i )
        {
            QStringList changed = call;
            changed.removeAt(i);
            refuse(changed);
            if( call.at(i) == input || call.at(i) == noOutput ) continue; /* any path is one */
            changed = call;
            changed[i] = QStringLiteral("x");
            refuse(changed);
        }
        refuse(QStringList(QStringLiteral("x")) + call);
        refuse(call + QStringList(QStringLiteral("x")));
    }
    const QStringList encode = encoderCalls(input, noOutput).first();
    ASSERT_TRUE(encode.size() > 12 && encode.last() == noOutput);
    refuse(encode.mid(0, encode.size() - 1) << QStringLiteral("x") << noOutput);
    refuse(encode.mid(0, encode.size() - 1) << QStringLiteral("-an"));
    std::printf("[RENDER-FAILURE] near misses of the encoder calls: calls=%d accepted=%d\n", calls, accepted);
    ASSERT_TRUE(calls > 80);
    ASSERT_EQ(0, accepted);
    ASSERT_EQ(96, standInAnswerTo(encode)); /* and the call itself is one */
}

/* sol r6 blocker 3: an argument that starts with --gtest means a test run, wherever it stands in an encoder call; the first row is
 * sol's command. The last row is the whole call without such an argument: the encoder, which writes its output and runs no test. */
TEST(BatchRunnerCli, AGtestArgumentAlwaysMeansATestRun)
{
    const QString output = QStringLiteral("out.bin");
    const QString filter = QStringLiteral("--gtest_filter=") + QString::fromLatin1(kQuickTest);
    const QStringList encode = encodeArguments(kPlainWidth, kPlainHeight, 25, output);
    ASSERT_TRUE(encode.size() > 12);
    const QStringList words = encode.mid(0, encode.size() - 1);
    const QList<QStringList> calls = {
        words.mid(0, 11) << QStringLiteral("-c:v") << QStringLiteral("invalid_encoder") << filter << output,
        words + QStringList{ filter, output },
        words + QStringList{ filter },
        words + QStringList{ QStringLiteral("--gtest_filter"), QString::fromLatin1(kQuickTest), output },
        QStringList{ QStringLiteral("-hide_banner"), QStringLiteral("-i"), filter },
        QStringList{ QStringLiteral("-hide_banner"), QStringLiteral("-v"), QStringLiteral("error"), QStringLiteral("-i"), filter,
                     QStringLiteral("-progress"), QStringLiteral("pipe:1"), QStringLiteral("-f"), QStringLiteral("null"), QStringLiteral("-") },
        encode };
    const QString mark = QStringLiteral("48x40@25:%1").arg(QCoreApplication::applicationPid());
    int wrong = 0;
    for( const QStringList &call : calls )
    {
        const bool testRun = call != encode;
        const ChildRun run = runChild(mark, QString(), call);
        const bool right = testRun ? run.exitCode == 0 && run.files == 0 && run.passed == QStringList(QString::fromLatin1(kQuickTest))
                                   : run.exitCode == 0 && run.files == 1 && run.passed.isEmpty();
        std::printf("[RENDER-FAILURE] own mark args=[%s]: exit=%d ran=%d files=%d right=%d\n",
                    call.join(QLatin1Char(' ')).toUtf8().constData(), run.exitCode, static_cast<int>(run.passed.size()), run.files, right ? 1 : 0);
        if( !right ) ++wrong;
    }
    ASSERT_EQ(0, wrong);
}

/* sol r6 blocker 4 and fable r6: what a child may run stands in the mark of the test that started it, and nowhere else. GTEST_FILTER
 * names no test in every row and changes nothing. A run that the mark narrowed says so, never ends with 0 (sol r7 blocker 2: a mark
 * that names the parent by chance left a CI shard green with a test missing), and fails when it leaves no test. */
TEST(BatchRunnerCli, OnlyTheMarkOfTheParentNarrowsATestRun)
{
    const QString quick = QString::fromLatin1(kQuickTest);
    const QString other = QString::fromLatin1(kOtherQuickTest);
    const QString own = QStringLiteral("48x40@25:%1").arg(QCoreApplication::applicationPid());
    struct Row { const char *what; QString mark; bool narrows; QStringList allowed; };
    const QList<Row> rows = {
        { "no mark", QString(), false, {} },
        { "malformed, no process id", QStringLiteral("48x40@25/") + quick, false, {} },
        { "malformed, a letter after the process id", own + QStringLiteral("x/") + quick, false, {} },
        { "malformed, size", QStringLiteral("9000x40@25:%1/").arg(QCoreApplication::applicationPid()) + quick, false, {} },
        { "malformed, empty filter", own + QStringLiteral("/"), false, {} },
        { "foreign parent, process 1", QStringLiteral("48x40@25:1/") + quick, false, {} },
        { "foreign parent, one further up", QStringLiteral("48x40@25:%1/").arg(parentProcessId()) + quick, false, {} },
        { "right parent, no filter", own, false, {} },
        { "sol r7: right parent, all but one test", own + QStringLiteral("/*-") + other, true, { quick } },
        { "the same, no process id", QStringLiteral("48x40@25/*-") + other, false, {} },
        { "the same, foreign parent", QStringLiteral("48x40@25:1/*-") + other, false, {} },
        { "right parent, one test", own + QStringLiteral("/") + quick, true, { quick } },
        { "right parent, both tests", own + QStringLiteral("/") + quick + QStringLiteral(":") + other, true, { quick, other } },
        { "right parent, no such test", own + QStringLiteral("/") + QString::fromLatin1(kNoSuchTest), true, {} },
        { "right parent, a test the selector leaves out", own + QStringLiteral("/BatchRunnerCli.RenderFailureRefusesTheExport"), true, {} } };
    int wrong = 0;
    for( const QStringList &selected : { QStringList{ quick, other }, QStringList{ quick } } )
    {
        for( const Row &row : rows )
        {
            QStringList expected;
            for( const QString &test : selected )
                if( !row.narrows || row.allowed.contains(test) ) expected << test;
            const ChildRun run = runChild(row.mark, QString::fromLatin1(kNoSuchTest),
                                          QStringList(QStringLiteral("--gtest_filter=") + selected.join(QLatin1Char(':'))));
            QStringList ran = run.passed;
            ran.sort();
            expected.sort();
            const bool saysSo = run.output.count("[NARROWED] ") == 1;
            const int passed = row.narrows ? renderFailureNarrowedRunPassed : 0;
            const bool right = ran == expected && saysSo == row.narrows && run.exitCode == (expected.isEmpty() ? 6 : passed) && run.files == 0;
            std::printf("[RENDER-FAILURE] selector of %d, %s: exit=%d ran=%d of %d says_so=%d right=%d\n", static_cast<int>(selected.size()),
                        row.what, run.exitCode, static_cast<int>(ran.size()), static_cast<int>(expected.size()), saysSo ? 1 : 0, right ? 1 : 0);
            if( !right ) ++wrong;
        }
    }
    ASSERT_EQ(0, wrong);

    /* A failed test keeps 1, narrowed or not, alone or beside one that passes: other needs a temporary folder, quick does not. */
    for( const QString &filter : { QString(), QStringLiteral("/") + other, QStringLiteral("/") + quick + QStringLiteral(":") + other } )
    {
        const ChildRun run = runChild(own + filter, QString(), QStringList(QStringLiteral("--gtest_filter=") + quick + QLatin1Char(':') + other), true);
        const bool quickRuns = filter != QStringLiteral("/") + other;
        const bool right = run.exitCode == 1 && run.output.contains("[FAIL] " + other.toLatin1()) &&
                           run.passed == (quickRuns ? QStringList(quick) : QStringList());
        std::printf("[RENDER-FAILURE] one test fails, mark filter [%s]: exit=%d passed=%d right=%d\n", filter.toUtf8().constData(),
                    run.exitCode, static_cast<int>(run.passed.size()), right ? 1 : 0);
        if( !right ) ++wrong;
    }
    ASSERT_EQ(0, wrong);
}

/* sol r5, TEST-ENCODER-STANDIN-DIMENSION-BOUNDS-1: a size over 8192 is no mark, so the frame size never overflows. */
TEST(BatchRunnerCli, AStandInMarkHasABoundedSize)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString input = QDir(dir.path()).filePath(QStringLiteral("input.bin"));
    QFile f(input);
    ASSERT_TRUE(f.open(QIODevice::WriteOnly) && f.write("frame") == 5);
    f.close();
    int wrong = 0;
    for( const char *size : { "2147483647x2147483647", "8193x40", "48x8193", "0x40", "48x-1" } )
    {
        EncoderMarkScope mark(QStringLiteral("%1@25:%2").arg(QString::fromLatin1(size), QString::number(parentProcessId())));
        const int answer = standInAnswerTo(encoderCalls(input, input).last());
        std::printf("[RENDER-FAILURE] mark %s: answer=%d\n", size, answer);
        if( answer != -1 ) ++wrong;
    }
    ASSERT_EQ(0, wrong);
}

/* adversary b09d8b4f A4: under forced HQ a raw read that failed never reached the merge; the error names the failed render,
 * not the merge. */
TEST(BatchRunnerCli, RenderFailureUnderForcedHqNamesTheRender)
{
    const PlainExport r = exportPlainClip(0, -1, true);
    assertRefusedAt(r, 0);
    ASSERT_FALSE(r.log.contains(QStringLiteral("RENDER_DUAL_ISO_NOT_APPLIED")));
}

/* adversary b09d8b4f A2: a failed render writes no processed-stage capture. The capture reads its variables once per
 * process, so the test runs itself again with them set. */
TEST(BatchRunnerCli, RenderFailureIsNotCaptured)
{
    static const char kDirVar[] = "MLVAPP_PIPELINE_CAPTURE_DIR";
    static const char kChildVar[] = "MLVAPP_TEST_RENDER_FAILURE_CAPTURE_CHILD";
    if( !qEnvironmentVariableIsSet(kChildVar) )
    {
        QTemporaryDir shots;
        ASSERT_TRUE(shots.isValid());
        QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
        env.insert(QString::fromLatin1(kDirVar), shots.path());
        env.insert(QStringLiteral("MLVAPP_PIPELINE_CAPTURE_LABEL"), QStringLiteral("run"));
        env.insert(QStringLiteral("MLVAPP_PIPELINE_CAPTURE_FRAMES"), QStringLiteral("1"));
        env.insert(QString::fromLatin1(kChildVar), QStringLiteral("1"));
        QProcess child;
        child.setProcessEnvironment(env);
        child.setProcessChannelMode(QProcess::MergedChannels);
        child.start(QCoreApplication::applicationFilePath(),
                    QStringList{ QStringLiteral("--gtest_filter=BatchRunnerCli.RenderFailureIsNotCaptured") });
        ASSERT_TRUE(child.waitForFinished(120000));
        std::printf("%s", child.readAll().constData());
        ASSERT_EQ(0, child.exitCode());
        return;
    }
    const QDir shots(qEnvironmentVariable(kDirVar));
    const auto processedShots = [&]() {
        return static_cast<int>(shots.entryList(QStringList() << QStringLiteral("run_S4_*") << QStringLiteral("run_S5_*"),
                                                QDir::Files).size());
    };
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    MlvPipelineFixture fixture;
    openPlainFixture(fixture, dir, false);
    RenderFailureScope failure;
    debayerAmazeSetAllocationFailureForTesting(1);
    renderBy(fixture, RenderEntry::Frame16, 1);
    const int after16 = processedShots();
    renderBy(fixture, RenderEntry::Frame8, 1);
    const int after8 = processedShots();
    RenderFailureScope::off();
    renderBy(fixture, RenderEntry::Frame8, 1);
    std::printf("[RENDER-FAILURE] capture files after a failed 16-bit render=%d, 8-bit=%d, after a good render=%d\n",
                after16, after8, processedShots());
    ASSERT_EQ(0, after16);
    ASSERT_EQ(0, after8);
    ASSERT_TRUE(processedShots() > 0); /* the capture was on */
}

/* G1: without a failure the encoder gets three pictures, the same ones each time. */
TEST(BatchRunnerCli, RenderWithoutAFailureExportsEveryFrame)
{
    const PlainExport one = exportPlainClip(0);
    const PlainExport two = exportPlainClip(0);
    ASSERT_EQ(0, one.exitCode);
    ASSERT_EQ(1, one.finals);
    ASSERT_EQ(kPlainFrames * kPlainFrameBytes, static_cast<int>(one.bytes.size()));
    for( int frame = 0; frame < kPlainFrames; ++frame ) ASSERT_FALSE(isFlat(frameOf(one.bytes, frame)));
    ASSERT_TRUE(one.bytes == two.bytes);
    ASSERT_FALSE(one.log.contains(QStringLiteral("RENDER_FRAME_FAILED")));
    ASSERT_FALSE(one.log.contains(QStringLiteral("RENDER_LOOK applied=true"))); /* Look Assist renders no extra frame */
}

/* G2: a frame already known to be unreadable is still exported black, as before; it is not a failed render. */
TEST(BatchRunnerCli, AKnownBadFrameIsNotARenderFailure)
{
    const PlainExport clean = exportPlainClip(0);
    const PlainExport bad = exportPlainClip(0, 1);
    ASSERT_EQ(0, bad.exitCode);
    ASSERT_EQ(kPlainFrames * kPlainFrameBytes, static_cast<int>(bad.bytes.size()));
    ASSERT_TRUE(isFlat(frameOf(bad.bytes, 1)));
    ASSERT_TRUE(frameOf(bad.bytes, 0) == frameOf(clean.bytes, 0));
    ASSERT_TRUE(frameOf(bad.bytes, 2) == frameOf(clean.bytes, 2));

    FullPlaybackResolutionScope fullResolution;
    for( const bool direct8 : { true, false } )
    {
        QTemporaryDir dir;
        ASSERT_TRUE(dir.isValid());
        MlvPipelineFixture fixture;
        openPlainFixture(fixture, dir, direct8);
        ASSERT_EQ(1, mlvMarkFrameBad(fixture.video(), 1));
        for( const RenderEntry entry : { RenderEntry::Frame16, RenderEntry::Frame8, RenderEntry::Frame8Scaled1 } )
        {
            ASSERT_TRUE(isFlat(renderBy(fixture, entry, 1)));
            ASSERT_EQ(0, mlvLastFrameRenderFailed());
        }
    }
}

/* G2 (adversary b09d8b4f A1): so is a frame whose payload this very render finds damaged: no flag, and it is kept, as
 * before (RENDER-UNREADABLE-FRAME-SILENT-BLACK-1 is the card that reports it). */
TEST(BatchRunnerCli, AFrameFoundUnreadableIsNotARenderFailure)
{
    corrupt_clip::Workspace workspace;
    ASSERT_TRUE(workspace.ready());
    const std::string clip = workspace.build(corrupt_clip::Damage::C1_SoiOverwritten, 7);
    ASSERT_FALSE(clip.empty());
    MlvPipelineFixture fixture;
    QString error;
    ASSERT_TRUE(fixture.openClipFile(QString::fromStdString(clip), &error));
    ASSERT_TRUE(fixture.loadReceipt(QStringLiteral("tests/fixtures/receipts/tiny_dual_iso_preview.marxml"), &error));
    ASSERT_TRUE(fixture.applyReceipt(&error));
    setMlvAlwaysUseAmaze(fixture.video());
    /* the open's cache workers may have met frame 7 before the fixture stopped them: forget what they found */
    ASSERT_EQ(0, mlvFrameHealthInit(fixture.video()));
    ASSERT_EQ(0, mlvFrameIsKnownBad(fixture.video(), 7));
    const std::vector<uint16_t> first = renderBy(fixture, RenderEntry::Frame16, 7);
    ASSERT_EQ(0, mlvLastFrameRenderFailed());
    ASSERT_EQ(1, mlvFrameIsKnownBad(fixture.video(), 7));
    ASSERT_EQ(1, fixture.video()->current_processed_frame_active);
    std::printf("[RENDER-FAILURE] G2 damaged payload flat=%d sha1=%s\n", isFlat(first) ? 1 : 0,
                sha1Of(first.data(), first.size() * sizeof(uint16_t)).c_str());
}

/* adversary 8ce50938 A1, e9c861a1 A1 and A2: another thread finds the frame unreadable after the failure was noted, before
 * the call returns (frame 1, the hook stands in for that thread) or after it (frame 2). The registry then reports the
 * frame, so the status is 0 on every entry, and what the failed render left is in no cache. */
TEST(BatchRunnerCli, AFrameFoundUnreadableAroundAFailedRenderIsNotARenderFailure)
{
    struct Marking { mlvObject_t *video; int calls; };
    struct HookOff { ~HookOff() { mlvSetFrameRenderFailedHookForTest(nullptr, nullptr); } } hookOff;
    FullPlaybackResolutionScope fullResolution;
    int wrongDuring = 0;
    int wrongKept = 0;
    int wrongAfter = 0;
    for( const bool direct8 : { true, false } )
    {
        for( const RenderEntry entry : { RenderEntry::Frame16, RenderEntry::Frame8, RenderEntry::Frame8Scaled1 } )
        {
            QTemporaryDir dir;
            ASSERT_TRUE(dir.isValid());
            MlvPipelineFixture fixture;
            openPlainFixture(fixture, dir, direct8);
            Marking marking{ fixture.video(), 0 };
            mlvSetFrameRenderFailedHookForTest([](void *context) {
                Marking *m = static_cast<Marking *>(context);
                ++m->calls;
                mlvMarkFrameBad(m->video, 1);
            }, &marking);
            RenderFailureScope failure;
            debayerAmazeSetAllocationFailureForTesting(1);
            const std::vector<uint16_t> frame = renderBy(fixture, entry, 1);
            const int flag = mlvLastFrameRenderFailed();
            mlvSetFrameRenderFailedHookForTest(nullptr, nullptr);
            const int slotKept = fixture.video()->current_processed_frame_active;
            renderBy(fixture, RenderEntry::Frame8, 1);
            const int cacheHit = getMlvLastProcessed8CacheHit();

            renderBy(fixture, entry, 2);
            const int before = mlvLastFrameRenderFailed();
            ASSERT_EQ(1, mlvMarkFrameBad(fixture.video(), 2));
            const int after = mlvLastFrameRenderFailed();
            std::printf("[RENDER-FAILURE] found unreadable: direct8=%d entry=%d noted=%d flag=%d flat=%d slotKept=%d cacheHit8=%d; "
                        "after the return: flag %d then %d\n", direct8 ? 1 : 0, static_cast<int>(entry), marking.calls, flag,
                        isFlat(frame) ? 1 : 0, slotKept, cacheHit, before, after);
            ASSERT_TRUE(marking.calls > 0 && isFlat(frame));
            ASSERT_EQ(1, mlvFrameIsKnownBad(fixture.video(), 1));
            ASSERT_EQ(1, before);
            if( flag != 0 ) ++wrongDuring;
            if( slotKept != 0 || cacheHit != 0 ) ++wrongKept;
            if( after != 0 ) ++wrongAfter;
        }
    }
    std::printf("[RENDER-FAILURE] found unreadable: of 6 rows wrong during=%d kept=%d after=%d\n", wrongDuring, wrongKept, wrongAfter);
    ASSERT_EQ(0, wrongDuring);
    ASSERT_EQ(0, wrongKept);
    ASSERT_EQ(0, wrongAfter);
}

/* R2 */
TEST(BatchRunnerCli, RenderFailureIsNotCached16Bit)
{
    assertAFailedFrameIsRenderedAgain("R2 16-bit", RenderEntry::Frame16, true, FailingStep::AmazeOnce);
}

/* R3 */
TEST(BatchRunnerCli, RenderFailureIsNotCachedDirect8Bit)
{
    assertAFailedFrameIsRenderedAgain("R3 8-bit direct", RenderEntry::Frame8, true, FailingStep::AmazeOnce);
}

/* R4 */
TEST(BatchRunnerCli, RenderFailureIsNotCachedIndirect8Bit)
{
    assertAFailedFrameIsRenderedAgain("R4 8-bit indirect", RenderEntry::Frame8, false, FailingStep::AmazeOnce);
}

/* R5 */
TEST(BatchRunnerCli, RenderFailureIsNotCachedPlaybackEntry)
{
    assertAFailedFrameIsRenderedAgain("R5 8-bit scaled entry at 1", RenderEntry::Frame8Scaled1, true, FailingStep::AmazeOnce);
}

/* R6: the raw read fails and the frame is not known bad. */
TEST(BatchRunnerCli, RenderFailureRawReadIsNotCached16Bit)
{
    assertAFailedFrameIsRenderedAgain("R6 raw 16-bit", RenderEntry::Frame16, true, FailingStep::RawRead);
}

TEST(BatchRunnerCli, RenderFailureRawReadIsNotCachedDirect8Bit)
{
    assertAFailedFrameIsRenderedAgain("R6 raw 8-bit direct", RenderEntry::Frame8, true, FailingStep::RawRead);
}

TEST(BatchRunnerCli, RenderFailureRawReadIsNotCachedIndirect8Bit)
{
    assertAFailedFrameIsRenderedAgain("R6 raw 8-bit indirect", RenderEntry::Frame8, false, FailingStep::RawRead);
}

/* R7: a forced-HQ frame whose merge was applied and whose debayer then failed. The merge outcome alone accepts it. */
TEST(BatchRunnerCli, RenderFailureAfterAnAppliedForcedHqMerge)
{
    MlvPipelineFixture fixture;
    QString error;
    ASSERT_TRUE(fixture.openTinyDualIso(&error));
    ASSERT_TRUE(fixture.loadReceipt(QStringLiteral("tests/fixtures/receipts/tiny_dual_iso_hq.marxml"), &error));
    fixture.receipt().setDualIsoForced(DISO_FORCED);
    llrpSetDualIsoValidity(fixture.video(), 1);
    ASSERT_TRUE(fixture.applyReceipt(&error));
    ASSERT_TRUE(receiptPrepareForcedHqRender(&fixture.receipt(), fixture.video()));
    setMlvAlwaysUseAmaze(fixture.video());

    RenderFailureScope failure;
    debayerAmazeSetAllocationFailureForTesting(1);
    llrpResetLastRunTimingForCurrentThread();
    const std::vector<uint16_t> first = fixture.renderFrame16(0, 1);
    const int firstFlag = mlvLastFrameRenderFailed();
    const int firstOutcome = llrpGetLastDualIsoOutcome();
    const int firstBad = mlvFrameIsKnownBad(fixture.video(), 0);
    RenderFailureScope::off();
    llrpResetLastRunTimingForCurrentThread();
    const std::vector<uint16_t> second = fixture.renderFrame16(0, 1);
    const int secondFlag = mlvLastFrameRenderFailed();
    std::printf("[RENDER-FAILURE] R7 forced HQ first flat=%d flag=%d outcome=%d; second flat=%d flag=%d outcome=%d\n",
                isFlat(first) ? 1 : 0, firstFlag, firstOutcome, isFlat(second) ? 1 : 0, secondFlag, llrpGetLastDualIsoOutcome());

    ASSERT_TRUE(isFlat(first));
    ASSERT_EQ(static_cast<int>(LLRP_DUAL_ISO_OUTCOME_APPLIED), firstOutcome);
    ASSERT_EQ(static_cast<int>(FORCED_HQ_FRAME_OK), static_cast<int>(receiptClassifyForcedHqFrameOutcome(firstOutcome, firstBad)));
    ASSERT_FALSE(isFlat(second)); /* the black frame did not come back out of the cache */
    ASSERT_EQ(1, firstFlag);
    ASSERT_EQ(0, secondFlag);
}

/* ---- BATCH-LOOK-ASSIST-AS-SHOT-BALANCE-1: receipt temperature -1 is the camera's balance, in both batch routes ---- */

namespace {

/* The receipt asks for the camera's balance, with a tint that is not the camera's, and for Look Assist. */
bool askForTheCameraBalance(const QString &receiptPath)
{
    QString text = readText(receiptPath);
    if( text.count(QStringLiteral("<temperature>5000<")) != 1 || text.count(QStringLiteral("<tint>0<")) != 1 ) return false;
    text.replace(QStringLiteral("<temperature>5000<"), QStringLiteral("<temperature>-1<"));
    text.replace(QStringLiteral("<tint>0<"), QStringLiteral("<tint>42<"));
    text.remove(QStringLiteral("<lookAssistEnabled>0</lookAssistEnabled>"));
    text.replace(QStringLiteral("</receipt>"), QStringLiteral("    <lookAssistEnabled>1</lookAssistEnabled>\n</receipt>"));
    const QByteArray bytes = text.toUtf8();
    QFile f(receiptPath);
    return f.open(QIODevice::WriteOnly | QIODevice::Truncate) && f.write(bytes) == bytes.size() && f.flush();
}

/* Every meter record of a log, in order, one per line. */
QString meterLine(const QString &log)
{
    QStringList lines = linesStartingWith(log, QStringLiteral("[BATCH] LOOK_ASSIST display_meter "));
    for( QString &line : lines ) line = line.trimmed();
    return lines.join(QLatin1Char('\n'));
}

QString appliedLine(const QString &log)
{
    const QStringList lines = linesStartingWith(log, QStringLiteral("[BATCH] LOOK_ASSIST applied "));
    return lines.isEmpty() ? QString() : lines.last().trimmed();
}

/* The log of a solve of the clip's first frame as the viewer starts it on a normal open: the camera's balance in the receipt and
 * in the processing object. A Kelvin outside 2000..10000 is limited in the receipt only: the viewer restores its baseline before
 * the solve (MainWindow: prepareBaselineBeforeApply), but its slider stands at the limit already, so the processing object keeps
 * the recorded value that setSliders put there. Its own clip object, nothing from BatchRunner. */
QString viewerSolveLog(const QString &clip, const QString &receiptPath, int cameraTemperature, const QString &logPath)
{
    int code = 0;
    char message[256] = { 0 };
    QByteArray name = clip.toLocal8Bit();
    mlvObject_t *video = initMlvObjectWithClip(name.data(), MLV_OPEN_FULL, &code, message);
    ASSERT_TRUE(video != nullptr && code == MLV_ERR_NONE);
    processingObject_t *processing = initProcessingObject();
    setMlvProcessing(video, processing);
    disableMlvCaching(video);
    setMlvCpuCores(video, mlvappEffectiveWorkerThreadCount());
    ReceiptSettings receipt;
    QString error;
    ASSERT_TRUE(ReceiptLoader::loadFromFile(receiptPath, &receipt, &error));
    ASSERT_EQ(-1, receipt.temperature());
    const rawlevels::Policy policy = rawlevels::importPolicy(BatchContext::rawLevelsValidate());
    ReceiptApplier::applyToMlv(&receipt, video, processing, &policy);
    int temperature = 0;
    int tint = -1;
    ASSERT_FALSE(ReceiptApplier::useManualDualIsoAnchor(video));
    ASSERT_TRUE(ReceiptApplier::asShotWhiteBalanceControls(video, &temperature, &tint));
    ASSERT_EQ(cameraTemperature, temperature);
    ASSERT_EQ(0, tint);
    receipt.setTemperature(qBound(2000, cameraTemperature, 10000));
    receipt.setTint(0);
    processingSetWhiteBalance(processing, cameraTemperature, 0.0);
    BatchLogger::init(logPath);
    const bool applied = ReceiptApplier::applyHeadlessLookAssist(&receipt, video, processing, 0);
    BatchLogger::shutdown();
    freeMlvObject(video);
    freeProcessingObject(processing);
    ASSERT_TRUE(applied);
    return readText(logPath);
}

void assertRouteSolvedLikeTheViewer(const char *route, const QString &routeLog, const QString &viewerLog)
{
    std::printf("[AS-SHOT] %s viewer: %s\n[AS-SHOT] %s batch:  %s\n[AS-SHOT] %s viewer: %s\n[AS-SHOT] %s batch:  %s\n",
                route, meterLine(viewerLog).toUtf8().constData(), route, meterLine(routeLog).toUtf8().constData(),
                route, appliedLine(viewerLog).toUtf8().constData(), route, appliedLine(routeLog).toUtf8().constData());
    ASSERT_FALSE(meterLine(viewerLog).isEmpty() || appliedLine(viewerLog).isEmpty());
    ASSERT_TRUE(meterLine(routeLog) == meterLine(viewerLog));
    ASSERT_TRUE(appliedLine(routeLog) == appliedLine(viewerLog));
}

/* One export of the generated clip through BatchRunner. *viewer gets the viewer's log for the same clip. */
QString exportLogOf(bool rendered, const CameraBalance &camera, int cameraTemperature, PlainPicture picture, QString *viewer)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString clip = fixtureCopyNamed(dir, QStringLiteral("camera")); /* a named copy; its bytes are replaced below */
    const QString receipt = QDir(dir.path()).filePath(QStringLiteral("camera.marxml"));
    const QString out = QDir(dir.path()).filePath(QStringLiteral("out"));
    const QString log = QDir(dir.path()).filePath(QStringLiteral("run.log"));
    ASSERT_TRUE(!clip.isEmpty() && writePlainClip(clip, -1, camera, picture));
    ASSERT_TRUE(writePlainReceipt(receipt) && askForTheCameraBalance(receipt));
    *viewer = viewerSolveLog(clip, receipt, cameraTemperature, QDir(dir.path()).filePath(QStringLiteral("viewer.log")));
    if( !rendered )
    {
        ASSERT_EQ(0, runLevelsAttemptWith(clip, out, receipt, log, false, 1));
        return readText(log);
    }
    ASSERT_TRUE(QDir().mkpath(out));
    int exitCode = -1;
    {
        BatchCliScope scope(log);
        EncoderStandInScope standIn;
        useRenderedH264(QCoreApplication::applicationFilePath());
        BatchContext::setReceiptPath(receipt);
        exitCode = BatchRunner::run(clip, out);
    }
    const QString text = readText(log);
    ASSERT_EQ(0, exitCode);
    ASSERT_TRUE(text.contains(QStringLiteral("[BATCH] RENDER_LOOK applied=true ")));
    return text;
}

QString fieldOf(const QString &line, const char *name)
{
    const QString key = QLatin1Char(' ') + QLatin1String(name) + QLatin1Char('=');
    const int at = static_cast<int>(line.indexOf(key));
    return at < 0 ? QString() : line.mid(at + key.size()).section(QLatin1Char(' '), 0, 0);
}

/* With a camera Kelvin outside 2000..10000 the solve starts at the limit (see viewerSolveLog). At these balances the clip shows no neutral
 * patch, so the solve ends on the limit too: that is no shift, and the look is kept. From the recorded value it would be a shift
 * of 800 K or more, which has to be verified; the dark clip cannot be verified, so the solve would be given up. */
void assertRouteStartsAtTheLimitedKelvin(bool rendered, int recorded, int start, PlainPicture picture)
{
    using namespace lookassist;
    QString viewer;
    const QString log = exportLogOf(rendered, { 9, recorded }, recorded, picture, &viewer);
    assertRouteSolvedLikeTheViewer(rendered ? "rendered" : "cdng", log, viewer);
    const QString line = appliedLine(log);
    ASSERT_TRUE(fieldOf(line, "scene") == QStringLiteral("night") && fieldOf(line, "patchValid") == QStringLiteral("false"));

    const QString noPatch = QStringLiteral("none");
    ASSERT_TRUE(lookAssistNeedsPostBalanceVerification(recorded, start, noPatch, false));
    ASSERT_FALSE(lookAssistNeedsPostBalanceVerification(start, start, noPatch, false));
    ASSERT_FALSE(log.contains(QStringLiteral("LOOK_ASSIST safety_fallback ")));
    ASSERT_EQ(start, fieldOf(line, "temperature").toInt());
    ASSERT_TRUE(fieldOf(line, "tint") == QStringLiteral("0"));
}

/* The generated clip in an open fixture, Look Assist on, no baseline, the receipt at the camera's balance with tint 42. */
void openPlainForLookAssist(MlvPipelineFixture &fixture, const QTemporaryDir &dir, const CameraBalance &camera,
                            PlainPicture picture = PlainPicture::Pattern)
{
    const QString clip = QDir(dir.path()).filePath(QStringLiteral("balance.plainbin"));
    const QString receipt = QDir(dir.path()).filePath(QStringLiteral("balance.marxml"));
    QString error;
    ASSERT_TRUE(writePlainClip(clip, -1, camera, picture) && writePlainReceipt(receipt) && askForTheCameraBalance(receipt));
    ASSERT_TRUE(fixture.openClipFile(clip, &error));
    ASSERT_TRUE(ReceiptLoader::loadFromFile(receipt, &fixture.receipt(), &error));
    ASSERT_TRUE(fixture.applyReceipt(&error));
    ASSERT_FALSE(ReceiptApplier::useManualDualIsoAnchor(fixture.video()));
    ASSERT_TRUE(fixture.receipt().lookAssistEnabled());
    ASSERT_FALSE(fixture.receipt().lookAssistBaselineValid());
    ASSERT_EQ(-1, fixture.receipt().temperature());
    ASSERT_EQ(42, fixture.receipt().tint());
}

QString solveLog(MlvPipelineFixture &fixture, const QTemporaryDir &dir, bool *applied, ReceiptApplier::AnalysisResult *result = nullptr,
                 const std::function<bool()> &expired = {}, processingObject_t *notTheClipsOwn = nullptr)
{
    const QString path = QDir(dir.path()).filePath(QStringLiteral("solve.log"));
    BatchLogger::init(path);
    *applied = ReceiptApplier::applyHeadlessLookAssist(&fixture.receipt(), fixture.video(),
                                                       notTheClipsOwn ? notTheClipsOwn : fixture.processing(), 0, false, result, QString(),
                                                       expired);
    BatchLogger::shutdown();
    return readText(path);
}

const int kNoSavedBaseline = 0;

struct SolveStart
{
    int recorded;         /* the camera's Kelvin, WBAL mode 9 */
    int temperature;      /* the receipt's */
    int savedTemperature; /* of a saved baseline */
    int start;            /* expected: what the solve starts from */
    int baseline;         /* expected: what the receipt keeps as its baseline */
};

/* One solve of the generated clip. What it writes stays inside 2000..10000 too. */
void assertSolveStart(const SolveStart &c)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    MlvPipelineFixture fixture;
    openPlainForLookAssist(fixture, dir, { 9, c.recorded });
    ReceiptSettings &receipt = fixture.receipt();
    receipt.setTemperature(c.temperature);
    if( c.savedTemperature != kNoSavedBaseline )
    {
        receipt.setLookAssistBaselineRawBlack(receipt.rawBlack());
        receipt.setLookAssistBaselineRawWhite(receipt.rawWhite());
        receipt.setLookAssistBaselineTemperature(c.savedTemperature);
        receipt.setLookAssistBaselineTint(0);
        receipt.setLookAssistBaselineValid(true);
    }
    /* A first solve asks its deadline once more after it has set its balance and before its first picture: the live Kelvin then
     * is the one that picture is rendered at. */
    std::atomic<bool> asked{ false };
    double firstPicture = -1.0;
    const auto atTheFirstPicture = [&]() {
        if( receipt.lookAssistBaselineValid() && !asked.exchange(true) ) firstPicture = fixture.processing()->kelvin;
        return false;
    };
    bool applied = false;
    ReceiptApplier::AnalysisResult result;
    const QString log = solveLog(fixture, dir, &applied, &result, atTheFirstPicture);
    std::printf("[AS-SHOT] start recorded=%d receipt=%d saved=%d first_picture=%.0f start=%d baseline=%d written=%d live=%.3f | %s\n",
                c.recorded, c.temperature, c.savedTemperature, firstPicture, result.baseTemperature,
                receipt.lookAssistBaselineTemperature(), receipt.temperature(), fixture.processing()->kelvin,
                appliedLine(log).toUtf8().constData());
    ASSERT_TRUE(applied);
    /* The first picture is rendered at the recorded Kelvin, as in the viewer. 0 or less is damage: the limited one. */
    const int picture = c.recorded > 0 ? c.recorded : c.start;
    if( c.temperature == -1 && c.savedTemperature == kNoSavedBaseline ) ASSERT_EQ(static_cast<double>(picture), firstPicture);
    ASSERT_EQ(c.start, result.baseTemperature);
    ASSERT_EQ(c.baseline, receipt.lookAssistBaselineTemperature());
    ASSERT_TRUE(receipt.temperature() >= 2000 && receipt.temperature() <= 10000);
    ASSERT_TRUE(fixture.processing()->kelvin == static_cast<double>(receipt.temperature()));
}

std::vector<uint16_t> freshPlainFrame(MlvPipelineFixture &fixture)
{
    resetMlvCache(fixture.video());
    resetMlvCachedFrame(fixture.video());
    return fixture.renderFrame16(0, 1);
}

/* The receipt's balance and everything a solve writes next to it, the live balance and the live chroma smoothing. Not the raw
 * levels: a solve that runs into its deadline leaves them as it set them. */
QString balanceAndLook(MlvPipelineFixture &fixture)
{
    ReceiptSettings &r = fixture.receipt();
    const processingObject_t *p = fixture.processing();
    return QStringLiteral("balance=%1/%2 baseline=%3 look=%4/%5/%6/%7/%8/%9 chroma=%10/%11 live=%12/%13 multipliers=%14/%15/%16 flavor=%17 keys=%18 curve=%19")
        .arg(r.temperature()).arg(r.tint()).arg(r.lookAssistBaselineValid() ? 1 : 0)
        .arg(r.exposure()).arg(r.contrast()).arg(r.pivot()).arg(r.vibrance()).arg(r.shadows()).arg(r.highlights())
        .arg(r.chromaSmooth()).arg(llrpGetChromaSmoothMode(fixture.video())).arg(p->kelvin, 0, 'g', 17).arg(p->wb_tint, 0, 'g', 17)
        .arg(p->wb_multipliers[0], 0, 'g', 17).arg(p->wb_multipliers[1], 0, 'g', 17).arg(p->wb_multipliers[2], 0, 'g', 17)
        .arg(r.lookAssistFlavor(), r.lookAssistKeyframes(), r.gradationCurve());
}

/* A solve asks its deadline between its steps and at every read. The time runs out here at the first question, at steps of a
 * third from there on, at each of the last four, and at the first question after the whole look was written. The clock is the
 * number of the question. Every solve that ran out of time gives back what it was handed. A solve with time enough then starts
 * from the user's look, not from the look of the solve that failed.
 * This clip's analysis picture is 8x6. The shadows/highlights blur of a picture that small is not written unless the thread's
 * filter served a larger one before (CRBFilterPlain reserves no side below 10). The solve then verifies its balance on what the
 * memory held: it keeps its look, or it gives it up and asks another number of questions. A numbered point that a solve does not reach is no deadline, and is left out. The last point
 * knows the looks a complete solve has ended on; one that ends on a new look is no deadline either, adds it, and is repeated. */
void assertADeadlineGivesBackTheEntry(const CameraBalance &camera, PlainPicture picture, int chromaSmooth, const char *keyframes)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    MlvPipelineFixture fixture;
    openPlainForLookAssist(fixture, dir, camera, picture);
    ReceiptSettings &receipt = fixture.receipt();
    processingObject_t *processing = fixture.processing();
    receipt.setGradationCurve(ReceiptSettings().gradationCurve());
    receipt.setLookAssistFlavor(lookassist::lookAssistFlavorName(lookassist::LookAssistFlavor::Film));
    receipt.setLookAssistKeyframes(QString::fromLatin1(keyframes));
    receipt.setChromaSmooth(chromaSmooth);
    llrpSetChromaSmoothMode(fixture.video(), chromaSmooth);
    processingSetWhiteBalance(processing, 5600, -3.0);
    const ReceiptSettings entryReceipt = receipt;
    const double kelvin = processing->kelvin;
    const double tint = processing->wb_tint;
    const QString entry = balanceAndLook(fixture);

    std::atomic<int> asked{ 0 };
    std::atomic<bool> ranOut{ false };
    QStringList wholeLooks; /* what complete solves left */
    const int whenTheLookIsWritten = 0;
    const auto solve = [&](int deadline) {
        resetMlvCache(fixture.video());
        resetMlvCachedFrame(fixture.video());
        asked = 0;
        ranOut = false;
        const auto outOfTime = [&]() {
            const int question = ++asked;
            if( deadline == whenTheLookIsWritten ? wholeLooks.contains(balanceAndLook(fixture)) : question >= deadline ) ranOut = true;
            return ranOut.load();
        };
        ReceiptApplier::AnalysisResult result;
        BatchLogger::init(QDir(dir.path()).filePath(QStringLiteral("deadline.log")));
        const bool applied = ReceiptApplier::applyHeadlessLookAssist(&receipt, fixture.video(), processing, 0, false, &result, QString(),
                                                                     outOfTime);
        BatchLogger::shutdown();
        return applied;
    };
    const auto solveFromTheEntry = [&](int deadline) {
        receipt = entryReceipt;
        /* a solve that is cut short leaves its corrected raw levels live */
        ReceiptApplier::applyRawLevelsToRuntime(&receipt, fixture.video(), processing, true);
        llrpSetChromaSmoothMode(fixture.video(), chromaSmooth);
        processing->wb_tint = tint; /* the setter keeps the stored tint when it gets the same one */
        processingSetWhiteBalance(processing, kelvin, tint);
        return solve(deadline);
    };
    /* twice: what the clip sets up only once is not counted */
    ASSERT_TRUE(solveFromTheEntry(INT_MAX));
    ASSERT_TRUE(solveFromTheEntry(INT_MAX));
    wholeLooks << balanceAndLook(fixture);
    ASSERT_TRUE(wholeLooks.first() != entry);
    const int questions = asked;
    ASSERT_TRUE(questions > 8);
    std::vector<int> deadlines;
    for( int next = 1; next < questions - 3; next += 1 + next / 3 ) deadlines.push_back(next);
    for( int next = questions - 3; next <= questions; ++next ) deadlines.push_back(next);
    deadlines.push_back(whenTheLookIsWritten); /* the last point */

    int points = 0, finished = 0, kept = 0, firstKept = 0;
    int failedInTime = 0;
    bool cutAtTheLook = false;
    QString firstLeft, lastLeft;
    for( const int deadline : deadlines )
    {
        bool applied = solveFromTheEntry(deadline);
        while( deadline == whenTheLookIsWritten && !ranOut && applied && wholeLooks.size() < 4 )
        {
            wholeLooks << balanceAndLook(fixture);
            ASSERT_TRUE(wholeLooks.last() != entry);
            applied = solveFromTheEntry(deadline);
        }
        if( !ranOut )
        {
            if( !applied ) ++failedInTime;
            continue;
        }
        ++points;
        if( deadline == whenTheLookIsWritten ) cutAtTheLook = true;
        if( applied ) ++finished;
        lastLeft = balanceAndLook(fixture);
        if( lastLeft == entry ) continue;
        if( ++kept == 1 ) { firstKept = deadline; firstLeft = lastLeft; }
    }
    std::printf("[AS-SHOT] deadline camera=%d/%d questions=%d points=%d of %d finished=%d kept=%d first=%d failed_in_time=%d at_the_look=%d looks=%d\n"
                "[AS-SHOT]   entry %s\n[AS-SHOT]   first %s\n[AS-SHOT]   last  %s\n", camera.mode, camera.kelvin, questions, points,
                static_cast<int>(deadlines.size()), finished, kept, firstKept, failedInTime, cutAtTheLook ? 1 : 0,
                static_cast<int>(wholeLooks.size()), entry.toUtf8().constData(), firstLeft.toUtf8().constData(), lastLeft.toUtf8().constData());
    ASSERT_TRUE(points > 8);
    ASSERT_EQ(0, kept);
    ASSERT_EQ(0, finished);
    ASSERT_EQ(0, failedInTime);
    ASSERT_TRUE(cutAtTheLook);

    ASSERT_TRUE(solve(INT_MAX));
    ReceiptSettings user = entryReceipt;
    ASSERT_EQ(user.exposure(), receipt.lookAssistBaselineExposure());
    ASSERT_EQ(user.contrast(), receipt.lookAssistBaselineContrast());
    ASSERT_EQ(user.shadows(), receipt.lookAssistBaselineShadows());
}

}

TEST(BatchRunnerCli, ACdngExportSolvesTheCameraBalanceLikeTheViewer)
{
    QString viewer;
    const QString log = exportLogOf(false, { 9, 4300 }, 4300, PlainPicture::Pattern, &viewer);
    assertRouteSolvedLikeTheViewer("cdng", log, viewer);
}

TEST(BatchRunnerCli, ARenderedExportSolvesTheCameraBalanceLikeTheViewer)
{
    QString viewer;
    const QString log = exportLogOf(true, { 3, 0 }, 3200, PlainPicture::Pattern, &viewer);
    assertRouteSolvedLikeTheViewer("rendered", log, viewer);
}

TEST(BatchRunnerCli, ACdngExportLimitsACameraKelvinAboveTheRange)
{
    assertRouteStartsAtTheLimitedKelvin(false, 12000, 10000, PlainPicture::NeutralPatch);
}

TEST(BatchRunnerCli, ARenderedExportLimitsACameraKelvinAboveTheRange)
{
    assertRouteStartsAtTheLimitedKelvin(true, 12000, 10000, PlainPicture::NeutralPatch);
}

TEST(BatchRunnerCli, ACdngExportLimitsACameraKelvinBelowTheRange)
{
    assertRouteStartsAtTheLimitedKelvin(false, 1200, 2000, PlainPicture::DimPatch);
}

TEST(BatchRunnerCli, ARenderedExportLimitsACameraKelvinBelowTheRange)
{
    assertRouteStartsAtTheLimitedKelvin(true, 1200, 2000, PlainPicture::DimPatch);
}

/* The start value itself, and the live Kelvin of the first picture, which is not limited. */
TEST(BatchRunnerCli, AFirstSolveStartsAtTheLimitOfTheRange)
{
    const SolveStart cases[] = { { 12000, -1, kNoSavedBaseline, 10000, 10000 }, { 10001, -1, kNoSavedBaseline, 10000, 10000 },
                                 { 1999, -1, kNoSavedBaseline, 2000, 2000 },    { 1200, -1, kNoSavedBaseline, 2000, 2000 } };
    for( const SolveStart &c : cases ) assertSolveStart(c);
}

/* A damaged clip can record any 32 bits as its Kelvin; the first of these reads as INT_MIN. The solve subtracts its start from
 * temperatures in int, and the same limit keeps that from overflowing. No camera records such a value. */
TEST(BatchRunnerCli, ADamagedCameraKelvinStartsWhereTheSolveCannotOverflow)
{
    const SolveStart cases[] = { { INT_MIN, -1, kNoSavedBaseline, 2000, 2000 }, { INT_MAX, -1, kNoSavedBaseline, 10000, 10000 } };
    for( const SolveStart &c : cases ) assertSolveStart(c);
}

/* The other cases: inside the range, a recorded -1 (the viewer's slider then stands at 2000), an explicit temperature, a saved
 * baseline. */
TEST(BatchRunnerCli, ASolveStartsInsideTheRangeInEveryOtherCase)
{
    const SolveStart cases[] = {
        { 10000, -1, kNoSavedBaseline, 10000, 10000 }, { 2000, -1, kNoSavedBaseline, 2000, 2000 },
        { -1, -1, kNoSavedBaseline, 2000, 2000 },      { 12000, 5000, kNoSavedBaseline, 5000, 5000 },
        { 12000, 4700, -1, 10000, 10000 },             { 1200, 4700, -1, 2000, 2000 },
        { 12000, -1, 5200, 5200, 5200 } };
    for( const SolveStart &c : cases ) assertSolveStart(c);
}

/* The neutral of a custom balance, in 1024ths. A DNG sequence is fitted to it, and only there has a camera's balance a tint. */
const int kCustomNeutral[3] = { 491, 1024, 638 };
const int kCustomBalance = 6;

struct FirstSolve
{
    double kelvin = -1.0, tint = 0.0; /* live, when the first picture is rendered */
    QString meter, line, look;
};

/* One solve without a saved baseline, from a live object at this Kelvin and this stored tint. */
FirstSolve firstSolveFrom(const CameraBalance &camera, int temperature, double liveKelvin, double liveTint)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    MlvPipelineFixture fixture;
    openPlainForLookAssist(fixture, dir, camera);
    ReceiptSettings &receipt = fixture.receipt();
    mlvObject_t *video = fixture.video();
    processingObject_t *processing = fixture.processing();
    const auto videoClass = video->MLVI.videoClass;
    if( camera.mode == kCustomBalance )
    {
        video->MLVI.videoClass |= MLV_VIDEO_CLASS_FLAG_DNGSEQ;
        video->WBAL.wbgain_r = kCustomNeutral[0];
        video->WBAL.wbgain_g = kCustomNeutral[1];
        video->WBAL.wbgain_b = kCustomNeutral[2];
    }
    if( temperature != -1 )
    {
        receipt.setTemperature(temperature);
        receipt.setTint(0);
    }
    ASSERT_TRUE(processing->kelvin == 6000.0 && processing->wb_tint == 0.0);
    processing->wb_tint = liveTint; /* the setter keeps the stored tint when it gets the same one */
    processingSetWhiteBalance(processing, liveKelvin, liveTint);

    FirstSolve out;
    std::atomic<bool> asked{ false };
    bool applied = false;
    const QString log = solveLog(fixture, dir, &applied, nullptr, [&]() {
        if( receipt.lookAssistBaselineValid() && !asked.exchange(true) )
        {
            out.kelvin = processing->kelvin;
            out.tint = processing->wb_tint;
            video->MLVI.videoClass = videoClass; /* the frames are read from the MLV file */
        }
        return false;
    });
    ASSERT_TRUE(applied && asked);
    out.meter = meterLine(log);
    out.line = appliedLine(log);
    out.look = balanceAndLook(fixture);
    ASSERT_FALSE(out.meter.isEmpty() || out.line.isEmpty());
    return out;
}

/* The public solve takes any live object. With temperature -1 and no saved baseline its first picture is at the camera's balance,
 * whatever balance the caller's object stands at, and the look is the one from an object that stands at 6000 K / 0. The last case: the
 * object's stored tint has the number of the camera's tint, which the setter would take for a tint that is stored already. */
TEST(BatchRunnerCli, AFirstPictureNeverKeepsTheBalanceOfTheCaller)
{
    const double neutral[3] = { kCustomNeutral[0] / 1024.0, kCustomNeutral[1] / 1024.0, kCustomNeutral[2] / 1024.0 };
    int customKelvin = 0, customTint = 0;
    ASSERT_TRUE(processingWhiteBalanceControlsForAsShotNeutral(neutral, &customKelvin, &customTint));
    ASSERT_TRUE(customTint != 0 && customTint > -100 && customTint < 100);

    struct Case { CameraBalance camera; int cameraKelvin; double liveKelvin, liveTint; };
    const Case cases[] = { { { 2, 0 }, 6000, 4300.0, 0.0 }, { { 9, 6000 }, 6000, 5200.0, 0.0 },
                           { { kCustomBalance, 0 }, customKelvin, 6000.0, customTint / 10.0 } };
    int kept = 0;
    for( const Case &c : cases )
    {
        const FirstSolve opened = firstSolveFrom(c.camera, -1, 6000.0, 0.0);
        const FirstSolve moved = firstSolveFrom(c.camera, -1, c.liveKelvin, c.liveTint);
        const bool same = moved.kelvin == opened.kelvin && moved.tint == opened.tint && moved.meter == opened.meter
                       && moved.line == opened.line && moved.look == opened.look;
        std::printf("[AS-SHOT] caller at %.0f/%.3f, camera mode=%d %d K: first picture %.0f/%.9f, from 6000/0 %.0f/%.9f same=%d\n"
                    "[AS-SHOT]   moved  %s\n[AS-SHOT]   opened %s\n", c.liveKelvin, c.liveTint, c.camera.mode, c.cameraKelvin, moved.kelvin,
                    moved.tint, opened.kelvin, opened.tint, same ? 1 : 0, moved.meter.toUtf8().constData(), opened.meter.toUtf8().constData());
        ASSERT_EQ(static_cast<double>(c.cameraKelvin), opened.kelvin);
        if( c.camera.mode != kCustomBalance )
        {
            ASSERT_TRUE(opened.tint == 0.0);
            /* control: an explicit 6000 K / 0 keeps the caller's balance for its pictures, and the meter shows it */
            const FirstSolve explicitly = firstSolveFrom(c.camera, 6000, c.liveKelvin, c.liveTint);
            ASSERT_EQ(c.liveKelvin, explicitly.kelvin);
            ASSERT_TRUE(explicitly.meter != opened.meter);
        }
        else
        {
            /* Both arms run the solve, so a tint that it loses in both is equal in both. The camera's tint is worked out here:
             * the neutral above fits the slider's -27, -2.7 to the setter, which stores -(2.7 / 10)^1.75 * 10. */
            ASSERT_EQ(-27, customTint);
            ASSERT_NEAR(-std::pow(0.27, 1.75) * 10.0, opened.tint, 1e-9);
        }
        if( !same ) ++kept;
    }
    ASSERT_EQ(0, kept);
}

/* An object that stands at the camera's balance already is written once more with it. That changes no value and no picture. */
TEST(BatchRunnerCli, WritingTheSameBalanceAgainChangesNothing)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    MlvPipelineFixture fixture;
    openPlainForLookAssist(fixture, dir, { 2, 0 });
    processingObject_t *processing = fixture.processing();
    const auto state = [&]() {
        QByteArray bytes;
        const auto add = [&bytes](const void *data, size_t size) { bytes.append(static_cast<const char *>(data), static_cast<int>(size)); };
        add(&processing->kelvin, sizeof processing->kelvin);
        add(&processing->wb_tint, sizeof processing->wb_tint);
        add(processing->wb_multipliers, sizeof processing->wb_multipliers);
        add(processing->proper_wb_matrix, sizeof processing->proper_wb_matrix);
        add(processing->final_matrix, sizeof processing->final_matrix);
        for( const int32_t *table : processing->pre_calc_matrix ) add(table, 65536 * sizeof *table);
        return bytes;
    };
    const auto write = [&](double kelvin, double tint) {
        processing->wb_tint = std::nan("");
        processingSetWhiteBalance(processing, kelvin, tint);
    };
    ASSERT_TRUE(processing->kelvin == 6000.0 && processing->wb_tint == 0.0); /* as opened, not written by this test yet */
    const double balances[][2] = { { 6000.0, 0.0 }, { 4300.0, 0.0 }, { 5300.0, -2.7 } };
    for( const auto &b : balances )
    {
        if( b[0] != 6000.0 ) write(b[0], b[1]);
        const QByteArray once = state();
        const std::vector<uint16_t> frame = freshPlainFrame(fixture);
        write(b[0], b[1]);
        ASSERT_TRUE(state() == once);
        ASSERT_TRUE(freshPlainFrame(fixture) == frame);
    }
}

/* The dark clip has no picture to verify a balance on, so the solve is given up. That ends on the balance the clip was shot at. */
TEST(BatchRunnerCli, ARejectedSolveEndsOnTheCameraBalance)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    MlvPipelineFixture fixture;
    openPlainForLookAssist(fixture, dir, { 3, 0 }, PlainPicture::NeutralPatch);
    bool applied = false;
    const QString log = solveLog(fixture, dir, &applied);
    std::printf("[AS-SHOT] rejected: receipt=%d/%d live=%.3f/%.9f %s\n", fixture.receipt().temperature(), fixture.receipt().tint(),
                fixture.processing()->kelvin, fixture.processing()->wb_tint, appliedLine(log).toUtf8().constData());
    ASSERT_TRUE(applied);
    ASSERT_EQ(3200, fixture.receipt().temperature());
    ASSERT_EQ(0, fixture.receipt().tint());
    ASSERT_TRUE(fixture.processing()->kelvin == 3200.0);
    ASSERT_TRUE(fixture.processing()->wb_tint == 0.0);
    ASSERT_TRUE(log.contains(QStringLiteral("LOOK_ASSIST safety_fallback ")));
}

/* The three ways the analysis is skipped. Each gives back the receipt's balance and the live one, to the last bit of the stored
 * tint, and the frame is the one from before the call. In the last case the object stands at the camera's balance already, but its
 * stored tint is -0.0, which == takes for 0.0 and the frame cache does not. */
TEST(BatchRunnerCli, ASkippedAnalysisGivesBackTheEntryBalance)
{
    struct Case { CameraBalance camera; PlainPicture picture; int rawWidth; const char *reason; double liveKelvin = 5600, liveTint = -3.0; };
    const Case cases[] = {
        { { 9, 4300 }, PlainPicture::Pattern, 0, "invalid raw size" },
        { { 9, 4300 }, PlainPicture::Pattern, 3, "invalid thumbnail size" },
        { { 9, 4300 }, PlainPicture::Black, kPlainWidth, "empty analysis stats" },
        { { 2, 0 }, PlainPicture::Pattern, 0, "invalid raw size" }, /* the camera's balance is 6000 K / 0 */
        { { 2, 0 }, PlainPicture::Pattern, 0, "invalid raw size", 6000, -1e-200 } };
    for( const Case &c : cases )
    {
        QTemporaryDir dir;
        ASSERT_TRUE(dir.isValid());
        MlvPipelineFixture fixture;
        openPlainForLookAssist(fixture, dir, c.camera, c.picture);
        processingObject_t *processing = fixture.processing();
        processingSetWhiteBalance(processing, c.liveKelvin, c.liveTint);
        const std::vector<uint16_t> frame = freshPlainFrame(fixture);
        const double kelvin = processing->kelvin;
        const double tint = processing->wb_tint;
        const std::vector<double> multipliers(processing->wb_multipliers, processing->wb_multipliers + 3);
        ASSERT_TRUE(std::signbit(tint));
        ASSERT_TRUE((tint == 0.0) == (c.liveKelvin == 6000)); /* the last case stores -0.0 */

        bool applied = true;
        const int rawWidth = fixture.video()->RAWI.xRes;
        fixture.video()->RAWI.xRes = static_cast<uint16_t>(c.rawWidth);
        const QString log = solveLog(fixture, dir, &applied);
        fixture.video()->RAWI.xRes = static_cast<uint16_t>(rawWidth);

        ASSERT_FALSE(applied);
        ASSERT_TRUE(log.contains(QStringLiteral("LOOK_ASSIST skipped: ") + QString::fromLatin1(c.reason)));
        ASSERT_EQ(-1, fixture.receipt().temperature());
        ASSERT_EQ(42, fixture.receipt().tint());
        ASSERT_FALSE(fixture.receipt().lookAssistBaselineValid());
        ASSERT_TRUE(processing->kelvin == kelvin);
        /* the bytes: after x == y, GCC 13.1 at -O3 takes signbit(x) for the known signbit(y) */
        ASSERT_TRUE(std::memcmp(&processing->wb_tint, &tint, sizeof tint) == 0);
        ASSERT_TRUE(std::vector<double>(processing->wb_multipliers, processing->wb_multipliers + 3) == multipliers);
        ASSERT_TRUE(freshPlainFrame(fixture) == frame);
    }
    /* Not skipped but cut short. 6000 K / 0: the solve lays Film's curve. Tungsten on the dark clip: the solve is given up, which
     * makes the look Classic, clears a saved dynamic curve and limits a chroma smoothing outside 0 to 3. The receipt is static, so
     * neither case samples a dynamic curve; the next row does. */
    assertADeadlineGivesBackTheEntry({ 2, 0 }, PlainPicture::Pattern, 0, "");
    assertADeadlineGivesBackTheEntry({ 3, 0 }, PlainPicture::NeutralPatch, 4, "0:380:7200:10;30:370:6900:8");
}

/* Dynamic Look Assist without saved keys: the solve samples a curve from the cut's three frames and stores its keys. The time runs
 * out at every question from the first one after the grade was written to the last, and at the first question after the keys were
 * stored. Each time the entry comes back, without keys: the next solve would take sampled keys that stayed behind for saved ones.
 * At 4300 K this clip's solve keeps the camera's balance and has nothing to verify, so it does not depend on the blur of its very
 * small picture (see assertADeadlineGivesBackTheEntry). The caller may or may not ask for a result: the last question is the same. */
void assertADeadlineAfterTheSampledKeysGivesBackTheEntryKeys(bool withResult)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    MlvPipelineFixture fixture;
    openPlainForLookAssist(fixture, dir, { 9, 4300 });
    ReceiptSettings &receipt = fixture.receipt();
    processingObject_t *processing = fixture.processing();
    receipt.setLookAssistDynamic(true);
    ASSERT_TRUE(receipt.lookAssistKeyframes().isEmpty());
    processingSetWhiteBalance(processing, 5600, -3.0);
    const ReceiptSettings entryReceipt = receipt;
    const int entryExposure = receipt.exposure();
    const double kelvin = processing->kelvin;
    const double tint = processing->wb_tint;
    const QString entry = balanceAndLook(fixture);
    const QString sampled = QStringLiteral("LOOK_ASSIST dynamic_curve source=sampled ");

    const int whenTheKeysAreStored = 0;
    std::atomic<int> asked{ 0 }, askedAtTheGrade{ 0 };
    std::atomic<bool> ranOut{ false }, keysWereStored{ false };
    bool applied = false;
    ReceiptApplier::AnalysisResult result;
    const auto solve = [&](int deadline) {
        resetMlvCache(fixture.video());
        resetMlvCachedFrame(fixture.video());
        asked = 0;
        askedAtTheGrade = 0;
        ranOut = false;
        keysWereStored = false;
        return solveLog(fixture, dir, &applied, withResult ? &result : nullptr, [&]() {
            const int question = ++asked;
            const bool stored = !receipt.lookAssistKeyframes().isEmpty();
            if( askedAtTheGrade == 0 && receipt.exposure() != entryExposure ) askedAtTheGrade = question;
            if( !ranOut && (deadline == whenTheKeysAreStored ? stored : question >= deadline) )
            {
                keysWereStored = stored;
                ranOut = true;
            }
            return ranOut.load();
        });
    };
    const auto solveFromTheEntry = [&](int deadline) {
        receipt = entryReceipt;
        /* a solve that is cut short leaves its corrected raw levels live */
        ReceiptApplier::applyRawLevelsToRuntime(&receipt, fixture.video(), processing, true);
        processing->wb_tint = tint; /* the setter keeps the stored tint when it gets the same one */
        processingSetWhiteBalance(processing, kelvin, tint);
        return solve(deadline);
    };

    /* twice: what the clip sets up only once is not counted */
    solveFromTheEntry(INT_MAX);
    const QString whole = solveFromTheEntry(INT_MAX);
    const int first = askedAtTheGrade, last = asked;
    std::printf("[AS-SHOT] sampled keys: with_result=%d applied=%d measured=%d..%d questions=%d from=%d keys=%s | %s\n",
                withResult ? 1 : 0, applied ? 1 : 0, result.measuredFirst, result.measuredLast, last, first, receipt.lookAssistKeyframes().toUtf8().constData(),
                appliedLine(whole).toUtf8().constData());
    ASSERT_TRUE(applied);
    ASSERT_TRUE(whole.contains(sampled));
    ASSERT_FALSE(receipt.lookAssistKeyframes().isEmpty());
    ASSERT_EQ(withResult ? 0 : -1, result.measuredFirst);
    ASSERT_EQ(withResult ? kPlainFrames - 1 : -1, result.measuredLast);
    ASSERT_TRUE(first > 0 && last - first > 3);

    std::vector<int> deadlines;
    for( int next = first; next <= last; ++next ) deadlines.push_back(next);
    deadlines.push_back(whenTheKeysAreStored); /* the last point */
    int points = 0, finished = 0, kept = 0, afterTheKeys = 0;
    QString firstLeft;
    for( const int deadline : deadlines )
    {
        const QString log = solveFromTheEntry(deadline);
        if( ranOut ) ++points;
        if( applied ) ++finished;
        if( keysWereStored && log.contains(sampled) ) ++afterTheKeys;
        const QString left = balanceAndLook(fixture);
        if( left != entry && ++kept == 1 ) firstLeft = left;
    }
    std::printf("[AS-SHOT] sampled keys: points=%d of %d after_the_keys=%d finished=%d kept=%d\n[AS-SHOT]   entry %s\n[AS-SHOT]   first %s\n",
                points, static_cast<int>(deadlines.size()), afterTheKeys, finished, kept, entry.toUtf8().constData(),
                firstLeft.toUtf8().constData());
    ASSERT_EQ(0, finished);
    ASSERT_EQ(0, kept);
    ASSERT_EQ(static_cast<int>(deadlines.size()), points);
    ASSERT_TRUE(ranOut && keysWereStored); /* of the last point */
    ASSERT_TRUE(receipt.lookAssistKeyframes().isEmpty());

    ASSERT_TRUE(solve(INT_MAX).contains(sampled));
    ASSERT_TRUE(applied);
}

TEST(BatchRunnerCli, ADeadlineAfterTheSampledKeysGivesBackTheEntryKeys)
{
    assertADeadlineAfterTheSampledKeysGivesBackTheEntryKeys(true);
}

TEST(BatchRunnerCli, ADeadlineAfterTheSampledKeysIsAskedWithoutAResultToo)
{
    assertADeadlineAfterTheSampledKeysGivesBackTheEntryKeys(false);
}

/* The solve writes the balance to the object it is given and renders its first pictures from the clip's own. Any other object is
 * refused before anything is changed, on a first solve and with a saved baseline. The clip's own object is taken: every other row. */
TEST(BatchRunnerCli, AProcessingObjectThatIsNotTheClipsOwnIsRefused)
{
    for( const bool saved : { false, true } )
    {
        QTemporaryDir dir;
        ASSERT_TRUE(dir.isValid());
        MlvPipelineFixture fixture;
        openPlainForLookAssist(fixture, dir, { 2, 0 }); /* Cloudy: 6000 K / 0 */
        ReceiptSettings &receipt = fixture.receipt();
        mlvObject_t *video = fixture.video();
        processingObject_t *own = fixture.processing();
        processingSetWhiteBalance(own, 4300, 0.0);
        const std::unique_ptr<processingObject_t, void (*)(processingObject_t *)> other(initProcessingObject(), freeProcessingObject);
        ASSERT_TRUE(other != nullptr);
        processingSetWhiteBalance(other.get(), 6000, 0.0);
        receipt.setLookAssistBaselineTemperature(5200);
        receipt.setLookAssistBaselineTint(5);
        receipt.setLookAssistBaselineExposure(17);
        receipt.setLookAssistBaselineRawBlack(receipt.rawBlack());
        receipt.setLookAssistBaselineRawWhite(receipt.rawWhite());
        receipt.setLookAssistBaselineValid(saved);

        const auto state = [&]() {
            return balanceAndLook(fixture) + QStringLiteral(" raw=%1/%2 live_raw=%3/%4 saved=%5/%6/%7")
                .arg(receipt.rawBlack()).arg(receipt.rawWhite()).arg(getMlvBlackLevel(video)).arg(getMlvWhiteLevel(video))
                .arg(receipt.lookAssistBaselineTemperature()).arg(receipt.lookAssistBaselineTint()).arg(receipt.lookAssistBaselineExposure());
        };
        const auto bytesOf = [](const processingObject_t *object) {
            return QByteArray(reinterpret_cast<const char *>(object), static_cast<int>(sizeof *object));
        };
        const QString entry = state();
        const QByteArray ownBytes = bytesOf(own), otherBytes = bytesOf(other.get());

        bool applied = true;
        const QString log = solveLog(fixture, dir, &applied, nullptr, {}, other.get());
        const QString left = state();
        const bool ownKept = bytesOf(own) == ownBytes, otherKept = bytesOf(other.get()) == otherBytes;
        std::printf("[AS-SHOT] foreign object: saved=%d applied=%d own_kept=%d other_kept=%d other=%.0f/%.9f\n[AS-SHOT]   entry %s\n"
                    "[AS-SHOT]   left  %s\n", saved ? 1 : 0, applied ? 1 : 0, ownKept ? 1 : 0, otherKept ? 1 : 0, other->kelvin, other->wb_tint,
                    entry.toUtf8().constData(), left.toUtf8().constData());
        ASSERT_FALSE(applied);
        ASSERT_TRUE(left == entry);
        ASSERT_TRUE(ownKept && otherKept);
        ASSERT_EQ(1, static_cast<int>(linesStartingWith(log, QStringLiteral("[BATCH] ")).size()));
        ASSERT_EQ(1, static_cast<int>(linesStartingWith(log, QStringLiteral("[BATCH] WARNING LOOK_ASSIST skipped: ")).size()));
    }
}

/* What is not the new case is still analysed at the balance the processing object holds when the call starts. */
TEST(BatchRunnerCli, AnExplicitTemperatureASavedBaselineAndA6000KCameraKeepTheirAnalysisPicture)
{
    struct Case { CameraBalance camera; int temperature; int tint; int savedTemperature; int savedTint; double liveKelvin; int baselineTemperature; int baselineTint; };
    const int none = 0; /* savedTemperature: no baseline is saved */
    const Case cases[] = {
        { { 2, 0 }, -1, 0, none, 0, 6000.0, 6000, 0 },       /* the reference: as opened, the camera at 6000 K / 0 */
        { { 9, 4300 }, 5000, -7, none, 0, 6000.0, 5000, -7 },
        { { 9, 4300 }, 4700, 3, 5200, 5, 6000.0, 5200, 5 },
        { { 9, 4300 }, 4700, 3, -1, 60, 6000.0, 4300, 0 },
        { { 9, 4300 }, 5000, -7, none, 0, 4300.0, 5000, -7 } }; /* control: another live balance is another picture */
    QString reference;
    for( const Case &c : cases )
    {
        QTemporaryDir dir;
        ASSERT_TRUE(dir.isValid());
        MlvPipelineFixture fixture;
        openPlainForLookAssist(fixture, dir, c.camera);
        ReceiptSettings &receipt = fixture.receipt();
        receipt.setTemperature(c.temperature);
        receipt.setTint(c.tint);
        if( c.savedTemperature != none )
        {
            receipt.setLookAssistBaselineRawBlack(receipt.rawBlack());
            receipt.setLookAssistBaselineRawWhite(receipt.rawWhite());
            receipt.setLookAssistBaselineTemperature(c.savedTemperature);
            receipt.setLookAssistBaselineTint(c.savedTint);
            receipt.setLookAssistBaselineValid(true);
        }
        ASSERT_TRUE(fixture.processing()->kelvin == 6000.0 && fixture.processing()->wb_tint == 0.0);
        if( c.liveKelvin != 6000.0 ) processingSetWhiteBalance(fixture.processing(), c.liveKelvin, 0.0);
        bool applied = false;
        const QString meter = meterLine(solveLog(fixture, dir, &applied));
        ASSERT_TRUE(applied);
        ASSERT_FALSE(meter.isEmpty());
        ASSERT_EQ(c.baselineTemperature, receipt.lookAssistBaselineTemperature());
        ASSERT_EQ(c.baselineTint, receipt.lookAssistBaselineTint());
        if( reference.isEmpty() ) reference = meter;
        ASSERT_TRUE((meter == reference) == (c.liveKelvin == 6000.0));
    }
}
