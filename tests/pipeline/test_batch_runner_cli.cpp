/* INAPP-BATCH-SPLIT-B-RUNNER-1: the batch CLI run in-process through BatchRunner::run (MLVApp is never launched).
 * Each test drives BatchContext exactly as main.cpp's runBatch does after parsing, captures the human log through
 * BatchLogger::init and, where the run is in job or progress mode, the event stream through BatchLogger's progress
 * sink (the translation BatchProgressJson::emitText performs, without setting the test process's stdout aside). */
#include "../../src/batch/BatchRunner.h"
#include "../../src/batch/BatchContext.h"
#include "../../src/batch/BatchLogger.h"
#include "../../src/batch/BatchProgressJson.h"
#include "../../src/batch/BatchTypes.h"
#include "../common/minitest.h"
#include "../common/repo_paths.h"

#include <QByteArray>
#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QFileInfo>
#include <QJsonObject>
#include <QList>
#include <QStringList>
#include <QTemporaryDir>

#include <string>

#ifdef QT_WIDGETS_LIB
#error The pipeline test target must remain buildable without QtWidgets.
#endif

namespace {

QList<QJsonObject> s_events;

void captureEvents(const QString &line)
{
    for( const QJsonObject &o : BatchProgressJson::translateText(line) ) s_events << o;
}

/* Every BatchContext flag a test changes, restored on exit, with the logger and translator reset. */
struct BatchCliScope
{
    const bool batchMode = BatchContext::isBatchMode();
    const bool skipErrors = BatchContext::skipErrors();
    const bool resume = BatchContext::resumeEnabled();
    const bool verbose = BatchContext::isVerbose();
    const bool useDefault = BatchContext::useDefaultReceipt();
    const uint32_t maxFrames = BatchContext::maxFrames();
    const int cdngCodecOffset = BatchContext::cdngCodecOffset();
    const QString receipt = BatchContext::receiptPath();
    const QString ffmpeg = BatchContext::renderedVideoFfmpegExecutable();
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
        BatchContext::setMaxFrames(0);
        BatchContext::setReceiptPath(QString());
        BatchContext::setExportFormatRequest(BatchExportFormatRequest());
        if( !logPath.isEmpty() ) BatchLogger::init(logPath);
    }
    ~BatchCliScope()
    {
        BatchLogger::setProgressSink(nullptr);
        BatchLogger::shutdown();
        BatchContext::setJob(BatchJob());
        BatchContext::setBatchMode(batchMode);
        BatchContext::setSkipErrors(skipErrors);
        BatchContext::setResumeEnabled(resume);
        BatchContext::setVerbose(verbose);
        BatchContext::setUseDefaultReceipt(useDefault);
        BatchContext::setMaxFrames(maxFrames);
        BatchContext::setCdngCodecOffset(cdngCodecOffset);
        BatchContext::setReceiptPath(receipt);
        BatchContext::setRenderedVideoFfmpegExecutable(ffmpeg);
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
    QDirIterator it(root, QStringList() << QStringLiteral("*.partial"), QDir::Files, QDirIterator::Subdirectories);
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
        BatchLogger::setProgressSink(&captureEvents);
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
        BatchLogger::setProgressSink(&captureEvents);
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
        BatchLogger::setProgressSink(&captureEvents);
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
    QDirIterator it(root, QDir::Files, QDirIterator::Subdirectories);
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
        BatchLogger::setProgressSink(&captureEvents);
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
        BatchLogger::setProgressSink(&captureEvents);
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
