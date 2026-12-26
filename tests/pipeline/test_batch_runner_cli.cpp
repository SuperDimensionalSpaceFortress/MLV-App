/* INAPP-BATCH-SPLIT-B-RUNNER-1: the batch CLI run in-process through BatchRunner::run (MLVApp is never launched).
 * Each test drives BatchContext exactly as main.cpp's runBatch does after parsing, captures the human log through
 * BatchLogger::init and, where the run is in job or progress mode, the event stream through BatchLogger's progress
 * sink (the translation BatchProgressJson::emitText performs, without setting the test process's stdout aside). */
#include "../../src/batch/BatchRunner.h"
#include "../../src/batch/BatchContext.h"
#include "../../src/batch/BatchLogger.h"
#include "../../src/batch/BatchProgressJson.h"
#include "../../src/batch/BatchTypes.h"
#include "../../src/batch/RawLevelsValidator.h"
#include "../../src/batch/ReceiptApplier.h"
#include "../../src/batch/ReceiptLoader.h"
#include "../../src/batch/ReceiptSafety.h"
#include "../../src/batch/WorkerThreadCount.h"
#include "../../platform/qt/ReceiptSettings.h"
#include "../../src/dng/dng.h"
extern "C" {
#include "../../src/mlv/video_mlv.h"
}
#include "../common/minitest.h"
#include "../common/repo_paths.h"
#include "live_display_meter.h"

#include <QByteArray>
#include <QCommandLineParser>
#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QList>
#include <QLockFile>
#include <QProcess>
#include <QRegularExpression>
#include <QStringList>
#include <QTemporaryDir>

#include <cmath>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <random>
#include <string>

#ifdef Q_OS_WIN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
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
    /* BATCH-FORCED-DUAL-ISO-METER-CALIBRATION-1: and the record of a render stopped by a frame that did not merge */
    BatchLogger::err(QStringLiteral("[BATCH] RENDER_DUAL_ISO_ABORTED A frames=1/2 partial_removed=none\n"));
    BatchLogger::err(QStringLiteral("usage prose on stderr\n"));
    BatchLogger::setProgressSink(nullptr, nullptr);
    ASSERT_EQ(2, (int)s_sinkLines.size());
    ASSERT_TRUE(s_sinkLines.first().startsWith(QStringLiteral("[BATCH] RENDER_CANCELLED A frames=1/2 ")));
    ASSERT_TRUE(s_sinkLines.last().startsWith(QStringLiteral("[BATCH] RENDER_DUAL_ISO_ABORTED A frames=1/2 ")));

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
/* The two records of a rendered clip that stopped before its end, and the stage each event carries
 * (BATCH-FORCED-DUAL-ISO-METER-CALIBRATION-1 added the second; both have the same fields and are read the same way). */
struct StoppedRender { QString tag; std::string stage; };
const StoppedRender kStoppedRenders[] = { { QStringLiteral("RENDER_CANCELLED"), "cancelled" },
                                          { QStringLiteral("RENDER_DUAL_ISO_ABORTED"), "dual_iso_aborted" } };

/* r9: one such record through err() and the progress sink; the oracle is the values it was printed from. */
QJsonObject stoppedEventOf(const QString &tag, const QString &clip, bool knownClip, int frame, int total, const QString &partial)
{
    BatchCliScope scope{QString()};
    BatchLogger::setProgressSink(&captureEvents, &captureRecord);
    if( knownClip ) BatchProgressJson::setCurrentClip(clip);
    BatchLogger::err(QStringLiteral("[BATCH] %1 %2 frames=%3/%4 partial_removed=%5\n")
        .arg(tag, clip, QString::number(frame), QString::number(total), partial));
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
    for( const StoppedRender &stopped : kStoppedRenders )
      for( const QString &clip : clips )
        for( const bool known : { true, false } )
            for( const QString &partial : { QStringLiteral("none"), QStringLiteral("/out/%1.mlvapp-partial.mp4").arg(clip) } )
            {
                const QJsonObject o = stoppedEventOf(stopped.tag, clip, known, 1, 2, partial);
                ASSERT_EQ(std::string("render"), o.value(QStringLiteral("event")).toString().toStdString());
                ASSERT_EQ(stopped.stage, o.value(QStringLiteral("stage")).toString().toStdString());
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
    for( const StoppedRender &stopped : kStoppedRenders )
    {
    std::mt19937 rng(965009u); /* the same names and counts for both records */
    for( int round = 0; round < 400; ++round )
    {
        QString clip;
        const int n = 1 + (int)(rng() % 6u);
        for( int i = 0; i < n; ++i ) clip += pieces.at((int)(rng() % (unsigned)pieces.size()));
        const int total = (int)(rng() % 5000u);
        const int frame = total == 0 ? 0 : (int)(rng() % (unsigned)(total + 1));
        const QString partial = rng() % 2u ? QStringLiteral("none") : QStringLiteral("/out/%1.mlvapp-partial.mov").arg(clip);
        const bool known = rng() % 2u;
        const QJsonObject o = stoppedEventOf(stopped.tag, clip, known, frame, total, partial);
        ASSERT_EQ(std::string("render"), o.value(QStringLiteral("event")).toString().toStdString());
        ASSERT_EQ(stopped.stage, o.value(QStringLiteral("stage")).toString().toStdString());
        ASSERT_EQ(frame, o.value(QStringLiteral("frame")).toInt(-1));
        ASSERT_EQ(total, o.value(QStringLiteral("total")).toInt(-1));
        const bool exact = o.value(QStringLiteral("clip")).toString() == clip
                        && o.value(QStringLiteral("partial_removed")).toString() == partial;
        if( known ) ASSERT_TRUE(exact && !o.contains(QStringLiteral("clipAmbiguous")));
        else ASSERT_TRUE(exact || o.value(QStringLiteral("clipAmbiguous")).toBool());
    }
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

/* ---- BATCH-FORCED-DUAL-ISO-METER-CALIBRATION-1: forced HQ dual ISO through the rendered runner ---------------------- */

namespace {
bool writeBytes(const QString &path, const QByteArray &bytes)
{
    QFile f(path);
    return f.open(QIODevice::WriteOnly | QIODevice::Truncate) && f.write(bytes) == bytes.size();
}

/* A stand-in for ffmpeg. The encode call starts with "-r <fps>": it reads the frames on stdin to the end and then has a
 * number above 0 in encoder_read.txt beside it (bytes; lines on Windows). Any other call is a probe and ends at once with
 * an error, so a render that is encoded whole ends in the runner's verification failure. Empty when the script cannot be
 * written. */
QString standInEncoder(const QTemporaryDir &dir)
{
#ifdef Q_OS_WIN
    const QString path = QDir(dir.path()).filePath(QStringLiteral("encoder.cmd"));
    const QByteArray script =
        "@echo off\r\n"
        "if not \"%~1\"==\"-r\" exit /b 1\r\n"
        "\"%SystemRoot%\\System32\\find.exe\" /c /v \"\" >\"%~dp0encoder_read.txt\"\r\n"
        "exit /b 0\r\n";
#else
    const QString path = QDir(dir.path()).filePath(QStringLiteral("encoder.sh"));
    const QByteArray script = "#!/bin/sh\n[ \"$1\" = \"-r\" ] || exit 1\nexec wc -c >\"${0%/*}/encoder_read.txt\"\n";
#endif
    if( !writeBytes(path, script) ) return QString();
    return QFile::setPermissions(path, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner) ? path : QString();
}

/* The tracked HQ receipt with some of its elements changed. Empty when an element is not there exactly once. */
QString forcedHqReceipt(const QTemporaryDir &dir, const QString &name, int ev, int black, int rawBlack, int rawWhite,
                        bool lookAssist)
{
    QString xml = readText(repo_file_path(QStringLiteral("tests/fixtures/receipts/tiny_dual_iso_hq.marxml")));
    const QList<QPair<QString, int>> values = {
        { QStringLiteral("dualIsoForced"), 1 }, { QStringLiteral("dualIso"), 1 },
        { QStringLiteral("dualIsoEvCorrection"), ev }, { QStringLiteral("dualIsoBlackDelta"), black },
        { QStringLiteral("rawBlack"), rawBlack * 10 }, { QStringLiteral("rawWhite"), rawWhite },
        { QStringLiteral("focusPixels"), 0 } };
    for( const QPair<QString, int> &value : values )
    {
        const QRegularExpression element(QStringLiteral("<%1>[^<]*</%1>").arg(value.first));
        if( xml.count(element) != 1 ) return QString();
        xml.replace(element, QStringLiteral("<%1>%2</%1>").arg(value.first, QString::number(value.second)));
    }
    /* the tracked receipt has no such element, and Look Assist is on without one */
    xml.replace(QStringLiteral("</receipt>"),
                QStringLiteral("    <lookAssistEnabled>%1</lookAssistEnabled>\n</receipt>").arg(lookAssist ? 1 : 0));
    const QString path = QDir(dir.path()).filePath(name);
    return writeBytes(path, xml.toUtf8()) ? path : QString();
}

/* The tiny dual ISO clip with its DISO block naming the ISO of its EXPO block: a dual ISO picture whose clip does not say
 * so, which only a forced receipt merges. Empty when the clip has no such blocks. */
QString equalIsoClip(const QTemporaryDir &dir)
{
    QFile source(tinyClip());
    if( !source.open(QIODevice::ReadOnly) ) return QString();
    QByteArray bytes = source.readAll();
    uint32_t iso = 0;
    int patched = 0;
    for( const bool patch : { false, true } )
    {
        for( qsizetype at = 0; at + 8 <= bytes.size(); )
        {
            uint32_t size = 0;
            std::memcpy(&size, bytes.constData() + at + 4, sizeof size);
            if( size < 8 || at + static_cast<qsizetype>(size) > bytes.size() ) return QString();
            const char *type = bytes.constData() + at;
            if( !patch && std::memcmp(type, "EXPO", 4) == 0 )
            {
                if( size < sizeof(mlv_expo_hdr_t) ) return QString();
                std::memcpy(&iso, bytes.constData() + at + offsetof(mlv_expo_hdr_t, isoValue), sizeof iso);
            }
            if( patch && std::memcmp(type, "DISO", 4) == 0 )
            {
                if( size < sizeof(mlv_diso_hdr_t) ) return QString();
                std::memcpy(bytes.data() + at + offsetof(mlv_diso_hdr_t, isoValue), &iso, sizeof iso);
                ++patched;
            }
            at += size;
        }
    }
    const QString path = QDir(dir.path()).filePath(QStringLiteral("equal_iso.mlv"));
    return iso > 0 && patched > 0 && writeBytes(path, bytes) ? path : QString();
}

/* One uncompressed 14-bit frame of one value, without a DISO block: no row pair is brighter than the next, so no dual ISO
 * reconstruction can match it. */
QString flatClip(const QTemporaryDir &dir)
{
    const uint16_t w = 256;
    const uint16_t h = 192;
    const int bpp = 14;
    const uint32_t value = 4000;
    const int packedBytes = w * h * bpp / 8;

    mlv_file_hdr_t mlvi;
    std::memset(&mlvi, 0, sizeof mlvi);
    std::memcpy(mlvi.fileMagic, "MLVI", 4);
    mlvi.blockSize = static_cast<uint32_t>(sizeof mlvi);
    std::memcpy(mlvi.versionString, "v2.0", 4);
    mlvi.fileCount = 1;
    mlvi.videoClass = MLV_VIDEO_CLASS_RAW;
    mlvi.videoFrameCount = 1;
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
    rawi.raw_info.pitch = w * bpp / 8;
    rawi.raw_info.frame_size = packedBytes;
    rawi.raw_info.bits_per_pixel = bpp;
    rawi.raw_info.black_level = 2048;
    rawi.raw_info.white_level = 15000;
    rawi.raw_info.active_area.y2 = h;
    rawi.raw_info.active_area.x2 = w;
    rawi.raw_info.cfa_pattern = 0x02010100;
    rawi.raw_info.calibration_illuminant1 = 21;

    mlv_vidf_hdr_t vidf;
    std::memset(&vidf, 0, sizeof vidf);
    std::memcpy(vidf.blockType, "VIDF", 4);
    vidf.blockSize = static_cast<uint32_t>(sizeof vidf + packedBytes);
    vidf.timestamp = 2000;

    /* the raw packing: the samples as one bit stream, high bit first, in little-endian 16-bit words */
    QByteArray packed;
    uint32_t held = 0;
    int bits = 0;
    for( int i = 0; i < w * h; ++i )
    {
        held = (held << bpp) | value;
        bits += bpp;
        while( bits >= 16 )
        {
            const uint32_t word = (held >> (bits - 16)) & 0xffffu;
            packed.append(static_cast<char>(word & 0xffu));
            packed.append(static_cast<char>(word >> 8));
            bits -= 16;
            held &= (1u << bits) - 1u;
        }
    }
    if( packed.size() != packedBytes ) return QString();

    QByteArray bytes;
    bytes.append(reinterpret_cast<const char *>(&mlvi), sizeof mlvi);
    bytes.append(reinterpret_cast<const char *>(&rawi), sizeof rawi);
    bytes.append(reinterpret_cast<const char *>(&vidf), sizeof vidf);
    bytes.append(packed);
    const QString path = QDir(dir.path()).filePath(QStringLiteral("flat.mlv"));
    return writeBytes(path, bytes) ? path : QString();
}

/* encoderRead: what the stand-in encoder wrote about its input; 0 when it wrote nothing. */
struct ForcedRun { int exitCode = -1; QString text; QList<QJsonObject> events; int filesLeft = -1; qlonglong encoderRead = 0; };

/* One frame of `clip` through the rendered H.264 runner. filesLeft counts every file under the output folder after it. */
ForcedRun runForcedRender(const QTemporaryDir &dir, const QString &name, const QString &clip, const QString &receipt)
{
    const QString out = QDir(dir.path()).filePath(name);
    const QString logPath = QDir(dir.path()).filePath(name + QStringLiteral(".log"));
    const QString readPath = QDir(dir.path()).filePath(QStringLiteral("encoder_read.txt"));
    ASSERT_TRUE(QDir().mkpath(out));
    ASSERT_TRUE(!QFileInfo::exists(readPath) || QFile::remove(readPath));
    ForcedRun run;
    {
        BatchCliScope scope(logPath);
        BatchLogger::setProgressSink(&captureEvents, &captureRecord);
        useRenderedH264(standInEncoder(dir));
        /* a small output: find.exe holds a line whole, and a frame of 73 MB with no line break in it takes it minutes */
        BatchContext::setRenderedVideoRenderSettings(
            batchRenderedVideoRenderSettingsFromExplicitResize(true, 320, 240, false));
        BatchContext::setMaxFrames(1);
        BatchContext::setReceiptPath(receipt);
        run.exitCode = BatchRunner::run(clip, out);
    }
    run.text = readText(logPath);
    run.events = s_events;
    run.encoderRead = readText(readPath).trimmed().toLongLong();
    run.filesLeft = 0;
    for( QDirIterator it(out, QDir::Files | QDir::Hidden, QDirIterator::Subdirectories); it.hasNext(); it.next() ) ++run.filesLeft;
    return run;
}

/* The number after `key` in the one line that starts with `prefix`; -1 when there is not exactly one such line. */
double loggedNumber(const QString &text, const QString &prefix, const QString &key)
{
    const QStringList lines = linesStartingWith(text, prefix);
    if( lines.size() != 1 ) return -1.0;
    const QRegularExpressionMatch m = QRegularExpression(key + QStringLiteral("(-?[0-9.]+)")).match(lines.first());
    return m.hasMatch() ? m.captured(1).toDouble() : -1.0;
}

/* The display meter's median of `clip`, opened and prepared as the runner does it, from live renders. */
bool liveMedianOf(const QString &clip, const QString &receiptPath, bool forced, double *median)
{
    int err = MLV_ERR_NONE;
    char message[256] = { 0 };
    QByteArray path = clip.toLocal8Bit();
    mlvObject_t *video = initMlvObjectWithClip(path.data(), MLV_OPEN_FULL, &err, message);
    if( !video || err != MLV_ERR_NONE ) { if( video ) freeMlvObject(video); return false; }
    processingObject_t *processing = initProcessingObject();
    setMlvProcessing(video, processing);
    disableMlvCaching(video);
    setMlvCpuCores(video, mlvappEffectiveWorkerThreadCount());
    ReceiptSettings receipt;
    QString loadError;
    bool ok = ReceiptLoader::loadFromFile(receiptPath, &receipt, &loadError);
    if( ok )
    {
        const rawlevels::Policy policy = rawlevels::importPolicy(BatchContext::rawLevelsValidate());
        if( forced ) llrpSetDualIsoValidity(video, 1);
        ReceiptApplier::applyToMlv(&receipt, video, processing, &policy);
        if( forced ) ok = receiptPrepareForcedHqRender(&receipt, video);
        lookassist::LookAssistStats live;
        ok = ok && liveDisplayMeter(video, 8, true, &live); /* 8: what Look Assist takes for this 1808x2268 clip */
        *median = live.median;
    }
    freeMlvObject(video);
    freeProcessingObject(processing);
    return ok;
}
}

/* The Look Assist meter of a forced clip read an unmerged picture (llrawproc_analysis_seed), so the exposure it gave was
 * for a picture the export never shows. The runner's own meter line is checked against live renders of the same clip. The
 * original clip, which the runner merges from its own ISOs, sets how far the two may differ. */
TEST(BatchRunnerCli, LookAssistMeterOfAForcedHqRenderReadsTheMergedPicture)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString clip = equalIsoClip(dir);
    const QString receipt = forcedHqReceipt(dir, QStringLiteral("forced.marxml"), -800, 0, 2047, 6000, true);
    ASSERT_TRUE(!clip.isEmpty() && !receipt.isEmpty());

    const ForcedRun original = runForcedRender(dir, QStringLiteral("original"), tinyClip(), receipt);
    const ForcedRun forced = runForcedRender(dir, QStringLiteral("forced"), clip, receipt);
    double originalLive = -1.0;
    double forcedLive = -1.0;
    ASSERT_TRUE(liveMedianOf(tinyClip(), receipt, false, &originalLive));
    ASSERT_TRUE(liveMedianOf(clip, receipt, true, &forcedLive));

    const QString meter = QStringLiteral("[BATCH] LOOK_ASSIST display_meter ");
    const QString look = QStringLiteral("[BATCH] RENDER_LOOK ");
    const double originalMedian = loggedNumber(original.text, meter, QStringLiteral(" robust_median="));
    const double forcedMedian = loggedNumber(forced.text, meter, QStringLiteral(" robust_median="));
    std::printf("[FORCED-RUN] original meter=%.1f live=%.3f exposure=%.0f\n", originalMedian, originalLive,
                loggedNumber(original.text, look, QStringLiteral(" exposure=")));
    std::printf("[FORCED-RUN] forced meter=%.1f live=%.3f exposure=%.0f\n", forcedMedian, forcedLive,
                loggedNumber(forced.text, look, QStringLiteral(" exposure=")));
    ASSERT_TRUE(originalMedian > 0.0 && forcedMedian > 0.0);
    ASSERT_TRUE(std::fabs(forcedMedian - forcedLive) <= std::fabs(originalMedian - originalLive) + 0.05); /* one printed decimal */
}

/* A forced render stops at the first frame that did not merge: nothing is encoded or published, and the progress stream
 * says why. The stop itself had only a test of the source text, which a stop that never runs still passes. */
TEST(BatchRunnerCli, AForcedHqRenderStopsAtAFrameThatDoesNotMerge)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString clip = flatClip(dir);
    const QString receipt = forcedHqReceipt(dir, QStringLiteral("flat.marxml"), 1, -1, 2048, 15000, false);
    ASSERT_TRUE(!clip.isEmpty() && !receipt.isEmpty());
    {
        int err = MLV_ERR_NONE;
        char message[256] = { 0 };
        QByteArray path = clip.toLocal8Bit();
        mlvObject_t *video = initMlvObjectWithClip(path.data(), MLV_OPEN_FULL, &err, message);
        ASSERT_TRUE(video != nullptr && err == MLV_ERR_NONE);
        std::vector<uint16_t> raw(static_cast<size_t>(getMlvWidth(video)) * static_cast<size_t>(getMlvHeight(video)));
        ASSERT_EQ(0, getMlvRawFrameUint16(video, 0, raw.data()));
        int other = 0;
        for( const uint16_t v : raw ) other += v != 4000 ? 1 : 0;
        ASSERT_EQ(0, other);
        ASSERT_EQ(0, llrpGetDualIsoValidity(video));
        freeMlvObject(video);
    }

    const ForcedRun run = runForcedRender(dir, QStringLiteral("flat"), clip, receipt);
    const QStringList aborted = linesStartingWith(run.text, QStringLiteral("[BATCH] RENDER_DUAL_ISO_ABORTED "));
    QList<QJsonObject> stops;
    for( const QJsonObject &o : run.events )
        if( o.value(QStringLiteral("stage")).toString() == QStringLiteral("dual_iso_aborted") ) stops << o;
    std::printf("[FORCED-STOP] exit=%d files=%d events=%d %s\n", run.exitCode, run.filesLeft, (int)stops.size(),
                aborted.join(QLatin1Char('|')).trimmed().toLocal8Bit().constData());
    ASSERT_EQ(4, run.exitCode);
    ASSERT_EQ(1, (int)linesStartingWith(run.text, QStringLiteral("[BATCH] RENDER_START flat ")).size());
    ASSERT_EQ(1, (int)linesStartingWith(run.text, QStringLiteral("[BATCH] ERROR: RENDER_DUAL_ISO_NOT_APPLIED clip=flat frame=0")).size());
    ASSERT_EQ(1, (int)aborted.size());
    ASSERT_TRUE(aborted.first().startsWith(QStringLiteral("[BATCH] RENDER_DUAL_ISO_ABORTED flat frames=0/1 partial_removed=")));
    ASSERT_EQ(0, (int)linesStartingWith(run.text, QStringLiteral("[BATCH] RENDER_PROGRESS ")).size());
    ASSERT_EQ(0, run.filesLeft);
    ASSERT_TRUE(run.encoderRead == 0);

    ASSERT_EQ(1, (int)stops.size());
    const QJsonObject stop = stops.first();
    ASSERT_EQ(std::string("render"), stop.value(QStringLiteral("event")).toString().toStdString());
    ASSERT_EQ(std::string("flat"), stop.value(QStringLiteral("clip")).toString().toStdString());
    ASSERT_EQ(0, stop.value(QStringLiteral("frame")).toInt(-1));
    ASSERT_EQ(1, stop.value(QStringLiteral("total")).toInt(-1));
    ASSERT_TRUE(aborted.first().trimmed().endsWith(
        QStringLiteral(" partial_removed=") + stop.value(QStringLiteral("partial_removed")).toString()));
}

/* The control of the test above: with the same encoder, a forced clip that merges is encoded. */
TEST(BatchRunnerCli, AForcedHqRenderThatMergesReachesTheEncoder)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString clip = equalIsoClip(dir);
    const QString receipt = forcedHqReceipt(dir, QStringLiteral("forced.marxml"), -800, 0, 2047, 6000, false);
    ASSERT_TRUE(!clip.isEmpty() && !receipt.isEmpty());
    const ForcedRun run = runForcedRender(dir, QStringLiteral("merged"), clip, receipt);
    const QStringList progress = linesStartingWith(run.text, QStringLiteral("[BATCH] RENDER_PROGRESS "));
    /* the progress line alone proves no encoder: the pipe takes a frame for an encoder that has already ended */
    std::printf("[FORCED-CONTROL] exit=%d encoder_read=%lld %s\n", run.exitCode, run.encoderRead,
                progress.join(QLatin1Char('|')).trimmed().toLocal8Bit().constData());
#ifdef Q_OS_WIN
    ASSERT_TRUE(run.encoderRead > 0); /* lines */
#else
    ASSERT_TRUE(run.encoderRead == 320 * 240 * 6); /* one whole rgb48 frame */
#endif
    ASSERT_EQ(1, (int)progress.size());
    ASSERT_TRUE(progress.first().startsWith(QStringLiteral("[BATCH] RENDER_PROGRESS equal_iso frames=1/1 ")));
    ASSERT_EQ(0, (int)linesStartingWith(run.text, QStringLiteral("[BATCH] ERROR: RENDER_DUAL_ISO_NOT_APPLIED ")).size());
    ASSERT_EQ(0, (int)linesStartingWith(run.text, QStringLiteral("[BATCH] RENDER_DUAL_ISO_ABORTED ")).size());
}
