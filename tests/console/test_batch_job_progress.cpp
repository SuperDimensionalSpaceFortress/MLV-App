/* BATCH-CLI-JOB-FILE-PROGRESS-JSON-1: the job file reader/writer and the --progress-json translator.
 *
 *  - a job document round-trips through toJson/fromJson unchanged;
 *  - malformed jobs (no clips, no output, wrong schema) are refused with a reason;
 *  - naming rules expand {clip} {index} {index:N} {job}, and a name that would leave the destination is refused;
 *  - toBatchArguments produces the typed flags the runner then validates as if they had been typed;
 *  - every [BATCH] text line the runner emits translates to the documented event with numeric fields typed.
 *
 * Clip paths here carry no extension: the job reader does not look at it (the runner checks it). */

#include "../common/minitest.h"

#include "../../src/batch/BatchJob.h"
#include "../../src/batch/BatchProgressJson.h"
#include "../../src/batch/BatchResume.h"

#include <QJsonObject>
#include <QList>
#include <QString>
#include <QStringList>
#include <QVector>

#include <cstdio>
#include <string>
#include <vector>

#ifdef _WIN32
#include <io.h>
#define TEST_DUP _dup
#define TEST_CLOSE _close
#define TEST_FILENO _fileno
#else
#include <unistd.h>
#define TEST_DUP dup
#define TEST_CLOSE close
#define TEST_FILENO fileno
#endif

namespace {

BatchJob sampleJob()
{
    BatchJob job;
    job.id = QStringLiteral("job-1");
    job.name = QStringLiteral("Day 2");
    BatchJobClip a; a.path = QStringLiteral("C:/clips/A001"); a.receiptPath = QStringLiteral("C:/r/A001.marxml");
    BatchJobClip b; b.path = QStringLiteral("C:/clips/A002"); b.outputName = QStringLiteral("hero");
    job.clips << a << b;
    job.outputPath = QStringLiteral("D:/out");
    job.exportFormat = QStringLiteral("rendered");
    job.renderedCodec = QStringLiteral("prores");
    job.renderedContainer = QStringLiteral("mov");
    job.renderedResizeWidth = 1920;
    job.renderedResizeHeight = 1080;
    job.cutIn = 3;
    job.cutOut = 40;
    job.namingRule = QStringLiteral("{job}_{index:3}_{clip}");
    job.skipErrors = true;
    job.maxFrames = 12;
    return job;
}

std::string s(const QString &q) { return q.toStdString(); }

} // namespace

TEST(BatchJob, RoundTripsThroughJson)
{
    const BatchJob job = sampleJob();
    BatchJob back;
    QString error;
    ASSERT_TRUE(batch_job::fromJson(batch_job::toJson(job), &back, &error));
    ASSERT_EQ(2, back.clips.size());
    ASSERT_EQ(s(job.clips.at(0).path), s(back.clips.at(0).path));
    ASSERT_EQ(s(job.clips.at(0).receiptPath), s(back.clips.at(0).receiptPath));
    ASSERT_EQ(std::string("hero"), s(back.clips.at(1).outputName));
    ASSERT_EQ(s(job.outputPath), s(back.outputPath));
    ASSERT_EQ(std::string("rendered"), s(back.exportFormat));
    ASSERT_EQ(1920, back.renderedResizeWidth);
    ASSERT_EQ(3, (int)back.cutIn);
    ASSERT_EQ(40, (int)back.cutOut);
    ASSERT_TRUE(back.skipErrors);
    ASSERT_EQ(12, (int)back.maxFrames);
    ASSERT_EQ(s(job.namingRule), s(back.namingRule));
    /* Re-serialising the parsed job gives the same document. */
    ASSERT_EQ(batch_job::toJson(job).toStdString(), batch_job::toJson(back).toStdString());
}

TEST(BatchJob, AcceptsPlainStringClips)
{
    BatchJob job;
    QString error;
    ASSERT_TRUE(batch_job::fromJson(
        QByteArray("{\"schema\":\"mlvapp.batch-job/1\",\"clips\":[\"C:/c/A\"],\"output\":\"D:/o\"}"), &job, &error));
    ASSERT_EQ(1, job.clips.size());
    ASSERT_EQ(std::string("cdng"), s(job.exportFormat));
    ASSERT_EQ(std::string("{clip}"), s(job.namingRule));
}

TEST(BatchJob, RefusesIncompleteJobs)
{
    const char *bad[] = {
        "not json",
        "{\"schema\":\"mlvapp.batch-job/1\",\"clips\":[],\"output\":\"D:/o\"}",
        "{\"schema\":\"mlvapp.batch-job/1\",\"clips\":[\"C:/c/A\"]}",
        "{\"schema\":\"other/9\",\"clips\":[\"C:/c/A\"],\"output\":\"D:/o\"}",
    };
    for( const char *doc : bad )
    {
        BatchJob job;
        QString error;
        ASSERT_TRUE(!batch_job::fromJson(QByteArray(doc), &job, &error));
        ASSERT_TRUE(!error.isEmpty());
    }
}

TEST(BatchJob, ExpandsNamingRules)
{
    ASSERT_EQ(std::string("Day 2_007_A001"),
              s(batch_job::expandNamingRule(QStringLiteral("{job}_{index:3}_{clip}"), QStringLiteral("A001"), 7,
                                            QStringLiteral("Day 2"))));
    ASSERT_EQ(std::string("A001-2-{odd}"),
              s(batch_job::expandNamingRule(QStringLiteral("{clip}-{index}-{odd}"), QStringLiteral("A001"), 2,
                                            QString())));

    const BatchJob job = sampleJob();
    QString error;
    ASSERT_EQ(std::string("Day 2_001_A001"), s(batch_job::outputNameFor(job, 0, &error)));
    ASSERT_EQ(std::string("hero"), s(batch_job::outputNameFor(job, 1, &error)));

    BatchJob escape = sampleJob();
    for( const char *bad : { "../x", "a/b", "a\\b", "..", "C:x" } )
    {
        escape.clips[1].outputName = QString::fromLatin1(bad);
        error.clear();
        ASSERT_TRUE(batch_job::outputNameFor(escape, 1, &error).isEmpty());
        ASSERT_TRUE(!error.isEmpty());
    }
}

/* fable key3 B2: a field of the wrong type or out of range refuses the job naming the field, as the typed flag
 * would (exit 2), instead of defaulting and exporting with exit 0. */
TEST(BatchJob, RefusesFieldsOfTheWrongTypeOrRange)
{
    const QByteArray head("{\"schema\":\"mlvapp.batch-job/1\",\"clips\":[\"C:/c/A\"],\"output\":\"D:/o\",");
    const struct { const char *field; const char *named; } bad[] = {
        { "\"maxFrames\":\"abc\"", "maxFrames" },
        { "\"maxFrames\":-5", "maxFrames" },
        { "\"maxFrames\":2.9", "maxFrames" },
        { "\"maxFrames\":0.5", "maxFrames" }, /* sol A3: never truncated to 0 (no cap) */
        { "\"cutIn\":\"10\"", "cutIn" },
        { "\"cutOut\":1e20", "cutOut" },
        { "\"skipErrors\":\"true\"", "skipErrors" },
        { "\"resume\":\"true\"", "resume" },
        { "\"format\":7", "format" },
        { "\"naming\":3", "naming" },
        { "\"rendered\":{\"codec\":\"prores\",\"container\":\"mov\",\"resizeWidth\":\"1920\"}", "rendered.resizeWidth" },
        { "\"rendered\":{\"resizeHeight\":70000}", "rendered.resizeHeight" },
        { "\"rendered\":\"prores\"", "rendered" },
    };
    for( const auto &b : bad )
    {
        BatchJob job;
        QString error;
        QByteArray doc = head + QByteArray(b.field) + "}";
        ASSERT_TRUE(!batch_job::fromJson(doc, &job, &error));
        ASSERT_TRUE(error.contains(QLatin1String(b.named)));
    }

    /* sol r3 A4: a schema of the wrong type is refused like any other field, never read as absent. */
    const char *badSchemas[] = { "17", "true", "[]", "{}" };
    for( const char *schema : badSchemas )
    {
        BatchJob job;
        QString error;
        const QByteArray doc = QByteArray("{\"schema\":") + schema + ",\"clips\":[\"C:/c/A\"],\"output\":\"D:/o\"}";
        ASSERT_TRUE(!batch_job::fromJson(doc, &job, &error));
        ASSERT_TRUE(error.contains(QLatin1String("schema")));
    }
    {
        BatchJob job;
        QString error;
        ASSERT_TRUE(batch_job::fromJson(QByteArray("{\"clips\":[\"C:/c/A\"],\"output\":\"D:/o\"}"), &job, &error));
    }

    BatchJob ok;
    QString error;
    ASSERT_TRUE(batch_job::fromJson(head + QByteArray("\"maxFrames\":12,\"cutIn\":0,\"skipErrors\":true}"), &ok, &error));
    ASSERT_EQ(12, (int)ok.maxFrames);
    ASSERT_TRUE(ok.skipErrors);
}

/* INAPP-BATCH-SPLIT-A-ENGINE-1 r5, adversary pass r4b A1 (BatchJob.cpp:43; siblings :30 :59 and the 'rendered' check;
 * fable r4 hardening BATCH-JOB-NULL-FIELD-REFUSE-1): a JSON null in a job field used to read as absent and take the
 * default, so "skipErrors":null exported with skip-errors off and exit 0. A null is a value of the wrong type, refused
 * naming the field like any other (toJson never writes one; a field left out still takes its default). */
TEST(BatchJob, ANullFieldIsRefusedNotReadAsAbsent)
{
    const QByteArray head("{\"schema\":\"mlvapp.batch-job/1\",\"clips\":[\"C:/c/A\"],\"output\":\"D:/o\",");
    const struct { const char *doc; const char *named; } bad[] = {
        /* the adversary's literal input */
        { "{\"schema\":\"mlvapp.batch-job/1\",\"clips\":[\"C:/c/A\"],\"output\":\"D:/o\",\"skipErrors\":null}", "skipErrors" },
        { "{\"schema\":null,\"clips\":[\"C:/c/A\"],\"output\":\"D:/o\"}", "schema" },
        { "{\"schema\":\"mlvapp.batch-job/1\",\"clips\":[\"C:/c/A\"],\"output\":null}", "output" },
        { "{\"schema\":\"mlvapp.batch-job/1\",\"clips\":[{\"path\":\"C:/c/A\",\"receipt\":null}],\"output\":\"D:/o\"}", "clips[].receipt" },
        { "{\"schema\":\"mlvapp.batch-job/1\",\"clips\":[{\"path\":null}],\"output\":\"D:/o\"}", "clips[].path" },
    };
    for( const auto &b : bad )
    {
        BatchJob job;
        QString error;
        ASSERT_TRUE(!batch_job::fromJson(QByteArray(b.doc), &job, &error));
        ASSERT_TRUE(error.contains(QLatin1String(b.named)));
        ASSERT_TRUE(error.contains(QLatin1String("null")));
    }
    const char *fields[] = { "id", "name", "receipt", "format", "cdngCodec", "cutIn", "cutOut", "naming", "skipErrors",
                             "resume", "maxFrames", "rendered" };
    for( const char *field : fields )
    {
        BatchJob job;
        QString error;
        const QByteArray doc = head + "\"" + field + "\":null}";
        ASSERT_TRUE(!batch_job::fromJson(doc, &job, &error));
        ASSERT_TRUE(error.contains(QLatin1String(field)));
        ASSERT_TRUE(error.contains(QLatin1String("null")));
    }
    const char *renderedFields[] = { "codec", "container", "resizeWidth", "resizeHeight", "resizeHeightLocked", "ffmpeg" };
    for( const char *field : renderedFields )
    {
        BatchJob job;
        QString error;
        const QByteArray doc = head + "\"rendered\":{\"" + field + "\":null}}";
        ASSERT_TRUE(!batch_job::fromJson(doc, &job, &error));
        ASSERT_TRUE(error.contains(QLatin1String("rendered.") + QLatin1String(field)));
        ASSERT_TRUE(error.contains(QLatin1String("null")));
    }
    /* a field left out still takes its default */
    BatchJob ok;
    QString error;
    ASSERT_TRUE(batch_job::fromJson(head + QByteArray("\"rendered\":{}}"), &ok, &error));
    ASSERT_TRUE(!ok.skipErrors);
    ASSERT_EQ(std::string("cdng"), s(ok.exportFormat));
}

/* fable key3 B1: two clips that would export to the same name are refused before any export, naming both. */
TEST(BatchJob, RefusesClipsThatExportToTheSameName)
{
    const char *bad[] = {
        "{\"schema\":\"mlvapp.batch-job/1\",\"clips\":[\"C:/cardA/M01-1234\",\"C:/cardB/M01-1234\"],\"output\":\"D:/o\"}",
        "{\"schema\":\"mlvapp.batch-job/1\",\"naming\":\"{job}\",\"name\":\"day\",\"clips\":[\"C:/c/A\",\"C:/c/B\"],\"output\":\"D:/o\"}",
        "{\"schema\":\"mlvapp.batch-job/1\",\"clips\":[{\"path\":\"C:/c/A\",\"outputName\":\"x\"},{\"path\":\"C:/c/B\",\"outputName\":\"x\"}],\"output\":\"D:/o\"}",
        "{\"schema\":\"mlvapp.batch-job/1\",\"clips\":[\"C:/c/A001\",\"C:/d/a001\"],\"output\":\"D:/o\"}",
    };
    for( const char *doc : bad )
    {
        BatchJob job;
        QString error;
        ASSERT_TRUE(!batch_job::fromJson(QByteArray(doc), &job, &error));
        ASSERT_TRUE(error.contains(QStringLiteral("clips 1")));
        ASSERT_TRUE(error.contains(QStringLiteral("and 2")));
    }
    /* {index} keeps same-named clips apart. */
    BatchJob job;
    QString error;
    ASSERT_TRUE(batch_job::fromJson(QByteArray(
        "{\"schema\":\"mlvapp.batch-job/1\",\"naming\":\"{clip}_{index}\",\"clips\":[\"C:/cardA/M01-1234\",\"C:/cardB/M01-1234\"],\"output\":\"D:/o\"}"),
        &job, &error));
}

TEST(BatchJob, ProducesTheTypedBatchFlags)
{
    const QStringList args = batch_job::toBatchArguments(sampleJob());
    const int input = args.indexOf(QStringLiteral("--input"));
    ASSERT_TRUE(input >= 0);
    ASSERT_EQ(std::string("C:/clips/A001"), s(args.value(input + 1)));
    const int output = args.indexOf(QStringLiteral("--output"));
    ASSERT_TRUE(output >= 0);
    ASSERT_EQ(std::string("D:/out"), s(args.value(output + 1)));
    const int format = args.indexOf(QStringLiteral("--export-format"));
    ASSERT_TRUE(format >= 0);
    ASSERT_EQ(std::string("rendered"), s(args.value(format + 1)));
    ASSERT_TRUE(args.contains(QStringLiteral("--skip-errors")));
    ASSERT_TRUE(!args.contains(QStringLiteral("--resume")));
}

TEST(BatchProgressJson, TranslatesEveryRunnerLine)
{
    QJsonObject o = BatchProgressJson::translate(QStringLiteral("[BATCH] FILE A001 frames=48"));
    ASSERT_EQ(std::string("file"), s(o.value("event").toString()));
    ASSERT_EQ(std::string("A001"), s(o.value("clip").toString()));
    ASSERT_TRUE(o.value("frames").isDouble());
    ASSERT_EQ(48, o.value("frames").toInt());

    o = BatchProgressJson::translate(QStringLiteral("[BATCH] FRAME A001 12/48"));
    ASSERT_EQ(std::string("frame"), s(o.value("event").toString()));
    ASSERT_EQ(12, o.value("frame").toInt());
    ASSERT_EQ(48, o.value("total").toInt());

    o = BatchProgressJson::translate(QStringLiteral("[BATCH] RENDER_PROGRESS A001 frames=5/48"));
    ASSERT_EQ(std::string("frame"), s(o.value("event").toString()));
    ASSERT_EQ(5, o.value("frame").toInt());
    ASSERT_EQ(48, o.value("total").toInt());

    o = BatchProgressJson::translate(QStringLiteral("[BATCH] DONE A001 exported=48 skipped=0 elapsed=3.25"));
    ASSERT_EQ(std::string("done"), s(o.value("event").toString()));
    ASSERT_EQ(48, o.value("exported").toInt());
    ASSERT_NEAR(3.25, o.value("elapsed").toDouble(), 1e-9);

    o = BatchProgressJson::translate(
        QStringLiteral("[BATCH] FAIL A002 error=disk full on D exported=3 skipped=1 elapsed=0.5"));
    ASSERT_EQ(std::string("fail"), s(o.value("event").toString()));
    ASSERT_EQ(std::string("disk full on D"), s(o.value("error").toString()));
    ASSERT_EQ(3, o.value("exported").toInt());
    ASSERT_EQ(1, o.value("skipped").toInt());

    o = BatchProgressJson::translate(QStringLiteral("[BATCH] COMPLETE files=2 succeeded=1 failed=1 total_elapsed=3.75"));
    ASSERT_EQ(std::string("complete"), s(o.value("event").toString()));
    ASSERT_EQ(1, o.value("failed").toInt());

    o = BatchProgressJson::translate(QStringLiteral("[BATCH] GRADE exposure=1.2 transfer=sRGB"));
    ASSERT_EQ(std::string("fingerprint"), s(o.value("event").toString()));
    ASSERT_EQ(std::string("grade"), s(o.value("kind").toString()));

    o = BatchProgressJson::translate(QStringLiteral("[BATCH] ERROR: RECEIPT_UNSUPPORTED A001 stages=vidstab"));
    ASSERT_EQ(std::string("error"), s(o.value("event").toString()));
    ASSERT_TRUE(o.value("message").toString().contains(QStringLiteral("vidstab")));

    /* Paths and output names with spaces stay whole (the smoke run's START input was cut at "C:/!Layi"). */
    o = BatchProgressJson::translate(
        QStringLiteral("[BATCH] START input=C:/My Clips/A output=D:/Out Dir resume=false max-frames=3"));
    ASSERT_EQ(std::string("start"), s(o.value("event").toString()));
    ASSERT_EQ(std::string("C:/My Clips/A"), s(o.value("input").toString()));
    ASSERT_EQ(std::string("D:/Out Dir"), s(o.value("output").toString()));
    ASSERT_EQ(3, o.value("max-frames").toInt());
    o = BatchProgressJson::translate(QStringLiteral("[BATCH] FRAME Day 2_001_A001 7/9"));
    ASSERT_EQ(std::string("Day 2_001_A001"), s(o.value("clip").toString()));
    ASSERT_EQ(7, o.value("frame").toInt());
    o = BatchProgressJson::translate(QStringLiteral("[BATCH] DONE Day 2_001_A001 exported=9 skipped=0 elapsed=1.5"));
    ASSERT_EQ(std::string("Day 2_001_A001"), s(o.value("clip").toString()));
    ASSERT_EQ(9, o.value("exported").toInt());
    o = BatchProgressJson::translate(
        QStringLiteral("[BATCH] FAIL Day 2 error=write failed: x=1 exported=0 skipped=0 elapsed=0.2"));
    ASSERT_EQ(std::string("Day 2"), s(o.value("clip").toString()));
    ASSERT_EQ(std::string("write failed: x=1"), s(o.value("error").toString()));
    o = BatchProgressJson::translate(QStringLiteral("[BATCH] RESUME Day 2 already_complete existing=9 highestSuffix=8"));
    ASSERT_EQ(std::string("resume"), s(o.value("event").toString()));
    ASSERT_EQ(std::string("Day 2"), s(o.value("clip").toString()));
    ASSERT_EQ(std::string("already_complete"), s(o.value("state").toString()));
    ASSERT_EQ(9, o.value("existing").toInt());

    o = BatchProgressJson::translate(QStringLiteral("free text without a prefix"));
    ASSERT_EQ(std::string("log"), s(o.value("event").toString()));
    ASSERT_EQ(std::string("free text without a prefix"), s(o.value("text").toString()));
}

/* sol A8: a clip whose name contains " event=done" or " frames=1/2" keeps its name and its event: the runner
 * names the clip it is exporting, and parsed keys never replace the event's own fields. */
TEST(BatchProgressJson, AClipNameThatLooksLikeKeysStaysOneClip)
{
    BatchProgressJson::setCurrentClip(QStringLiteral("A event=done"));
    QJsonObject o = BatchProgressJson::translate(
        QStringLiteral("[BATCH] RENDER_PROGRESS A event=done frames=1/100 elapsed=0.1"));
    ASSERT_EQ(std::string("frame"), s(o.value("event").toString()));
    ASSERT_EQ(std::string("A event=done"), s(o.value("clip").toString()));
    ASSERT_EQ(1, o.value("frame").toInt());
    ASSERT_EQ(100, o.value("total").toInt());

    o = BatchProgressJson::translate(QStringLiteral("[BATCH] DONE A event=done exported=3 skipped=0 elapsed=1.0"));
    ASSERT_EQ(std::string("done"), s(o.value("event").toString()));
    ASSERT_EQ(std::string("A event=done"), s(o.value("clip").toString()));
    ASSERT_EQ(3, o.value("exported").toInt());

    o = BatchProgressJson::translate(
        QStringLiteral("[BATCH] RESUME A event=done advancing cutIn=5 (was 1) existing=20 highestSuffix=19 redo=16"));
    ASSERT_EQ(std::string("resume"), s(o.value("event").toString()));
    ASSERT_EQ(std::string("A event=done"), s(o.value("clip").toString()));
    ASSERT_EQ(std::string("advancing"), s(o.value("state").toString()));

    o = BatchProgressJson::translate(
        QStringLiteral("[BATCH] FAIL A event=done error=disk gone exported=1 skipped=0 elapsed=0.5"));
    ASSERT_EQ(std::string("fail"), s(o.value("event").toString()));
    ASSERT_EQ(std::string("A event=done"), s(o.value("clip").toString()));
    ASSERT_EQ(std::string("disk gone"), s(o.value("error").toString()));

    /* Without a known clip, a key in the text still cannot replace the event. */
    BatchProgressJson::setCurrentClip(QString());
    o = BatchProgressJson::translate(QStringLiteral("[BATCH] RENDER_PROGRESS B event=done frames=2/9 elapsed=0.2"));
    ASSERT_EQ(std::string("frame"), s(o.value("event").toString()));
    ASSERT_EQ(2, o.value("frame").toInt());
}

/* sol r4b A8: folder clips whose names differ only in case would export to one output on a case-sensitive
 * file system; the runner refuses them before writing. */
TEST(BatchJob, FolderClipsWhoseNamesDifferOnlyInCaseClash)
{
    const QString ext = QStringLiteral("ml") + QLatin1Char('v');
    const QStringList clash = { QStringLiteral("/clips/A.") + ext, QStringLiteral("/clips/B.") + ext,
                                QStringLiteral("/clips/A.") + ext.toUpper() };
    ASSERT_TRUE(!batch_job::folderOutputClash( clash ).isEmpty());
    const QStringList distinct = { QStringLiteral("/clips/A.") + ext, QStringLiteral("/clips/B.") + ext };
    ASSERT_TRUE(batch_job::folderOutputClash( distinct ).isEmpty());
}

/* sol r4b A9: the START line's paths are taken whole as strings: "input=" inside an output path does not
 * replace the input, and an output named 123 stays the string "123". */
TEST(BatchProgressJson, StartPathsStayWholeStrings)
{
    BatchProgressJson::resetForTests();
    BatchProgressJson::setStartPaths( QStringLiteral("C:/clips/A"), QStringLiteral("D:/out input=other"), QString() );
    QJsonObject o = BatchProgressJson::translate( QStringLiteral(
        "[BATCH] START input=C:/clips/A output=D:/out input=other skip-errors=false resume=false max-frames=all "
        "cdng-codec=lossless export-format=cdng rendered-codec=h264 rendered-container=mp4") );
    ASSERT_EQ(std::string("start"), s(o.value("event").toString()));
    ASSERT_EQ(std::string("C:/clips/A"), s(o.value("input").toString()));
    ASSERT_EQ(std::string("D:/out input=other"), s(o.value("output").toString()));
    ASSERT_EQ(std::string("cdng"), s(o.value("export-format").toString()));

    BatchProgressJson::setStartPaths( QStringLiteral("C:/clips/A"), QStringLiteral("123"), QStringLiteral("C:/ff mpeg/ffmpeg") );
    o = BatchProgressJson::translate( QStringLiteral(
        "[BATCH] START input=C:/clips/A output=123 export-format=rendered rendered-codec=h264 rendered-container=mp4 "
        "ffmpeg=C:/ff mpeg/ffmpeg") );
    ASSERT_TRUE(o.value("output").isString());
    ASSERT_EQ(std::string("123"), s(o.value("output").toString()));
    ASSERT_EQ(std::string("C:/ff mpeg/ffmpeg"), s(o.value("ffmpeg").toString()));
    ASSERT_EQ(std::string("mp4"), s(o.value("rendered-container").toString()));

    BatchProgressJson::resetForTests();
    o = BatchProgressJson::translate( QStringLiteral("[BATCH] START input=C:/clips/A output=123 export-format=cdng") );
    ASSERT_TRUE(o.value("output").isString());
}

/* sol r5 A3: the RESUME line's credit reaches the progress JSON as a number */
TEST(BatchProgressJson, ResumeCarriesItsCredit)
{
    BatchProgressJson::resetForTests();
    BatchProgressJson::setCurrentClip( QStringLiteral("A") );
    const QJsonObject o = BatchProgressJson::translate( QStringLiteral(
        "[BATCH] RESUME A advancing cutIn=91 (was 1) complete=90 firstMissing=91 partialsRemoved=0 credit=90") );
    ASSERT_EQ(std::string("resume"), s(o.value("event").toString()));
    ASSERT_EQ(std::string("advancing"), s(o.value("state").toString()));
    ASSERT_EQ(90, o.value("credit").toInt());
    BatchProgressJson::resetForTests();
}

/* INAPP-BATCH-SPLIT-A-ENGINE-1 r1, adversary pass 8f704e5d A1 (BatchProgressJson.cpp:168): a number the runner
 * follows with a parenthetical ("cutIn=5 (was 1)") stays a JSON number; the parenthetical goes beside it as
 * <key>Note. The json's input first, then a property over generated numbers and parentheticals. */
TEST(BatchProgressJson, ANumberWithAParentheticalStaysANumber)
{
    BatchProgressJson::resetForTests();
    BatchProgressJson::setCurrentClip(QStringLiteral("A"));
    QJsonObject o = BatchProgressJson::translate(
        QStringLiteral("[BATCH] RESUME A advancing cutIn=5 (was 1) existing=4 highestSuffix=3"));
    ASSERT_TRUE(o.value("cutIn").isDouble());
    ASSERT_EQ(5, o.value("cutIn").toInt());
    ASSERT_EQ(std::string("was 1"), s(o.value("cutInNote").toString()));
    ASSERT_EQ(4, o.value("existing").toInt());
    ASSERT_EQ(3, o.value("highestSuffix").toInt());

    const QStringList numbers = { QStringLiteral("0"), QStringLiteral("5"), QStringLiteral("-3"),
                                  QStringLiteral("1.5"), QStringLiteral("2147483647") };
    const QStringList notes = { QStringLiteral("was 1"), QString(), QStringLiteral("x"),
                                QStringLiteral("was 1) (and 2"), QStringLiteral("a=b") };
    std::string wrong;
    for( const QString &n : numbers )
        for( const QString &note : notes )
        {
            o = BatchProgressJson::translate(
                QStringLiteral("[BATCH] RESUME A advancing cutIn=%1 (%2) credit=7").arg(n, note));
            if( !o.value("cutIn").isDouble() || o.value("cutIn").toDouble() != n.toDouble() )
                wrong += s(n) + "(" + s(note) + "):cutIn ";
            if( s(o.value("cutInNote").toString()) != s(note) ) wrong += s(n) + "(" + s(note) + "):note ";
            if( !o.value("credit").isDouble() || o.value("credit").toInt() != 7 ) wrong += s(n) + "(" + s(note) + "):credit ";
        }
    ASSERT_EQ(std::string(), wrong);
    BatchProgressJson::resetForTests();
}

/* adversary pass 8f704e5d A2 (BatchProgressJson.cpp:243, :301): the runner's own clip name is the clip of every
 * event, whole: FRAME and FAIL as well as FILE, RENDER_PROGRESS, DONE and RESUME, for names with leading, trailing
 * or inner spaces and names that look like keys or counts. */
TEST(BatchProgressJson, AKnownClipNameIsTheSameInEveryEvent)
{
    const QStringList names = { QStringLiteral(" A"), QStringLiteral("A "), QStringLiteral("  A  B "),
                                QStringLiteral("A event=done"), QStringLiteral("A 1/2"), QStringLiteral("A error=x") };
    std::string wrong;
    for( const QString &name : names )
    {
        BatchProgressJson::resetForTests();
        BatchProgressJson::setCurrentClip(name);
        const QString tag = QStringLiteral("[") + name + QStringLiteral("] ");
        auto check = [&]( const char *what, const QJsonObject &o ) {
            if( o.value("clip").toString() != name ) wrong += s(tag) + what + "=" + s(o.value("clip").toString()) + " "; };
        check("FILE", BatchProgressJson::translate(QStringLiteral("[BATCH] FILE ") + name + QStringLiteral(" frames=2")));
        const QJsonObject frame = BatchProgressJson::translate(QStringLiteral("[BATCH] FRAME ") + name + QStringLiteral(" 1/2"));
        check("FRAME", frame);
        if( frame.value("frame").toInt() != 1 || frame.value("total").toInt() != 2 ) wrong += s(tag) + "FRAME-count ";
        check("RENDER_PROGRESS", BatchProgressJson::translate(
            QStringLiteral("[BATCH] RENDER_PROGRESS ") + name + QStringLiteral(" frames=1/2 elapsed=0.1")));
        check("DONE", BatchProgressJson::translate(
            QStringLiteral("[BATCH] DONE ") + name + QStringLiteral(" exported=2 skipped=0 elapsed=0.1")));
        const QJsonObject fail = BatchProgressJson::translate(
            QStringLiteral("[BATCH] FAIL ") + name + QStringLiteral(" error=disk full exported=1 skipped=0 elapsed=0.1"));
        check("FAIL", fail);
        if( fail.value("error").toString() != QStringLiteral("disk full") || fail.value("exported").toInt() != 1 )
            wrong += s(tag) + "FAIL-fields ";
        check("RESUME", BatchProgressJson::translate(
            QStringLiteral("[BATCH] RESUME ") + name + QStringLiteral(" advancing cutIn=2 credit=1")));
    }
    ASSERT_EQ(std::string(), wrong);
    BatchProgressJson::resetForTests();
}

/* adversary pass 8f704e5d A4 (BatchProgressJson.cpp:48): JSON mode is on only when stdout has been set aside for
 * the event stream. The json's input: no descriptor left for the dup. JSON mode then stays off (setEnabled reports
 * false), so no event ever shares stdout with human text. */
TEST(BatchProgressJson, NoDescriptorForTheJsonStreamLeavesJsonModeOff)
{
    std::vector<int> held;
    bool exhausted = false;
    for( int i = 0; i < 100000; ++i )
    {
        const int fd = TEST_DUP( TEST_FILENO( stdout ) );
        if( fd < 0 ) { exhausted = true; break; }
        held.push_back( fd );
    }
    bool on = false;
    if( exhausted )
    {
        BatchProgressJson::setEnabled( true );
        on = BatchProgressJson::enabled();
    }
    for( int fd : held ) TEST_CLOSE( fd );
    BatchProgressJson::setEnabled( false );
    if( !exhausted ) SKIP_TEST("the descriptor table could not be exhausted");
    ASSERT_FALSE( on );
}

/* adversary pass 11c87cea A3 (BatchProgressJson.cpp:401): the runner's clip name can hold a line break (a legal
 * POSIX file name). The text is split into events only after the known clip is protected, so the name never
 * starts a forged event. The json's input: one FILE notification for a clip whose name ends in a COMPLETE line. */
TEST(BatchProgressJson, AClipNameWithALineBreakNeverForgesAnEvent)
{
    BatchProgressJson::resetForTests();
    const QString clip = QStringLiteral("A\n[BATCH] COMPLETE files=1 succeeded=1 failed=0 total_elapsed=0");
    BatchProgressJson::setCurrentClip(clip);
    const QList<QJsonObject> events = BatchProgressJson::translateText(
        QStringLiteral("[BATCH] FILE ") + clip + QStringLiteral(" frames=2\n"));
    ASSERT_EQ(1, (int)events.size());
    ASSERT_EQ(std::string("file"), s(events.at(0).value("event").toString()));
    ASSERT_EQ(s(clip), s(events.at(0).value("clip").toString()));
    ASSERT_EQ(2, events.at(0).value("frames").toInt());

    /* two real lines still give two events, each with the whole clip name */
    const QList<QJsonObject> two = BatchProgressJson::translateText(
        QStringLiteral("[BATCH] FILE ") + clip + QStringLiteral(" frames=2\n[BATCH] DONE ") + clip
        + QStringLiteral(" exported=2 skipped=0 elapsed=0.1\n"));
    ASSERT_EQ(2, (int)two.size());
    ASSERT_EQ(std::string("done"), s(two.at(1).value("event").toString()));
    ASSERT_EQ(s(clip), s(two.at(1).value("clip").toString()));
    BatchProgressJson::resetForTests();
}

/* adversary pass 11c87cea A5 (BatchProgressJson.cpp:381, minor): RENDER_COMMAND carries the ffmpeg command, not a
 * clip name; its event names the clip being exported and keeps the command whole. */
TEST(BatchProgressJson, RenderCommandNamesTheClipAndKeepsTheCommand)
{
    BatchProgressJson::resetForTests();
    BatchProgressJson::setCurrentClip(QStringLiteral("A"));
    const QJsonObject o = BatchProgressJson::translate(
        QStringLiteral("[BATCH] RENDER_COMMAND C:/Tools/ffmpeg -y -i pipe:0 -metadata title=x D:/out/A.mp4"));
    ASSERT_EQ(std::string("render"), s(o.value("event").toString()));
    ASSERT_EQ(std::string("command"), s(o.value("stage").toString()));
    ASSERT_EQ(std::string("A"), s(o.value("clip").toString()));
    ASSERT_EQ(std::string("C:/Tools/ffmpeg -y -i pipe:0 -metadata title=x D:/out/A.mp4"), s(o.value("command").toString()));
    ASSERT_TRUE(!o.contains("title"));
    BatchProgressJson::resetForTests();
}

/* adversary pass 8f704e5d A6 (BatchJob.cpp:289, minor): a job without clips has no runner arguments (fromJson
 * refuses such a job; a caller that builds one by hand gets an empty list, never an access past the end). */
TEST(BatchJob, AJobWithoutClipsHasNoArguments)
{
    ASSERT_TRUE(batch_job::toBatchArguments(BatchJob{}).isEmpty());
}

namespace {
/* Every string of 1..maxPieces pieces, in order. */
QStringList piecesUpTo(const QStringList &pieces, int maxPieces)
{
    QStringList out;
    QStringList level = { QString() };
    for( int n = 1; n <= maxPieces; ++n )
    {
        QStringList next;
        for( const QString &prefix : level )
            for( const QString &p : pieces ) next << prefix + p;
        out << next;
        level = next;
    }
    return out;
}
} // namespace

/* sol r7b A2, the json's input: a clip whose basename is "{index}" exports under "{index}", not under "1". A
 * clip or job name is a value, never another naming rule: property over every 1-3 piece name built from rule
 * tokens and their fragments, under the rules "{clip}", "{job}" and one that uses every token. */
TEST(BatchJob, ClipAndJobNamesAreNeverReadAsNamingRules)
{
    BatchJob job;
    job.id = QStringLiteral("j");
    job.name = QStringLiteral("J");
    BatchJobClip clip;
    clip.path = QStringLiteral("C:/c/{index}");
    job.clips << clip;
    job.outputPath = QStringLiteral("D:/out");
    job.namingRule = QStringLiteral("{clip}");
    QString error;
    ASSERT_EQ(std::string("{index}"), s(batch_job::outputNameFor(job, 0, &error)));

    const QStringList pieces = { QStringLiteral("{clip}"), QStringLiteral("{job}"), QStringLiteral("{index}"),
                                 QStringLiteral("{index:3}"), QStringLiteral("{index:"), QStringLiteral("}"),
                                 QStringLiteral("{"), QStringLiteral("A"), QStringLiteral(" ") };
    const QStringList names = piecesUpTo(pieces, 3);
    ASSERT_EQ(9 + 81 + 729, names.size());
    for( const QString &name : names )
    {
        ASSERT_EQ(s(name), s(batch_job::expandNamingRule(QStringLiteral("{clip}"), name, 7, QStringLiteral("J"))));
        ASSERT_EQ(s(name), s(batch_job::expandNamingRule(QStringLiteral("{job}"), QStringLiteral("C"), 7, name)));
        ASSERT_EQ(s(name + QStringLiteral("_007_") + name + QStringLiteral("-7")),
                  s(batch_job::expandNamingRule(QStringLiteral("{job}_{index:3}_{clip}-{index}"), name, 7, name)));
    }
}

/* sol r7b A3, the json's input: a rendered export to "C:/renders/cut cutIn=99" keeps its whole out path and its
 * numeric cutIn; the GRADE line's transfer expression "1" stays a string. Property over every 3-piece tail of
 * key-like and number-like fragments after a free-text field that ends its line (RENDER_START out, GRADE
 * transfer, RENDER_AUDIO_DROPPED reason): the field is the whole tail, the fields before it keep their types. */
TEST(BatchProgressJson, FreeTextThatEndsTheLineStaysWhole)
{
    BatchProgressJson::resetForTests();
    BatchProgressJson::setCurrentClip(QStringLiteral("A"));
    const QString start = QStringLiteral(
        "[BATCH] RENDER_START A codec=h264 container=mp4 source=10x10 output=10x10 scaled=false fps=25 frames=3 "
        "cutIn=1 cutOut=3 out=");
    QJsonObject o = BatchProgressJson::translate(start + QStringLiteral("C:/renders/cut cutIn=99/A.mp4"));
    ASSERT_EQ(std::string("C:/renders/cut cutIn=99/A.mp4"), s(o.value("out").toString()));
    ASSERT_TRUE(o.value("cutIn").isDouble());
    ASSERT_EQ(1, o.value("cutIn").toInt());
    o = BatchProgressJson::translate(QStringLiteral("[BATCH] GRADE exposure=1.0000 agx=0 transfer=1"));
    ASSERT_TRUE(o.value("transfer").isString());
    ASSERT_EQ(std::string("1"), s(o.value("transfer").toString()));

    const QStringList pieces = { QStringLiteral(" cutIn=99"), QStringLiteral(" out=x"), QStringLiteral("="),
                                 QStringLiteral("\"q\""), QStringLiteral(" "), QStringLiteral("/A.mp4"),
                                 QStringLiteral(" frames=1/2"), QStringLiteral("'"), QStringLiteral("1") };
    int checked = 0;
    for( const QString &tail : piecesUpTo(pieces, 3) )
    {
        /* the tail follows the free-text field directly, as a path or an expression would continue */
        o = BatchProgressJson::translate(start + QStringLiteral("C:/r/cut") + tail);
        ASSERT_EQ(std::string("render"), s(o.value("event").toString()));
        ASSERT_EQ(std::string("start"), s(o.value("stage").toString()));
        ASSERT_EQ(std::string("A"), s(o.value("clip").toString()));
        ASSERT_EQ(s(QStringLiteral("C:/r/cut") + tail), s(o.value("out").toString()));
        ASSERT_TRUE(o.value("cutIn").isDouble());
        ASSERT_EQ(1, o.value("cutIn").toInt());
        ASSERT_EQ(3, o.value("cutOut").toInt());
        ASSERT_EQ(3, o.value("frames").toInt());
        ASSERT_TRUE(o.value("codec").isString());
        ASSERT_EQ(std::string("h264"), s(o.value("codec").toString()));

        o = BatchProgressJson::translate(QStringLiteral("[BATCH] GRADE exposure=1.0000 agx=0 transfer=1") + tail);
        ASSERT_TRUE(o.value("transfer").isString());
        ASSERT_EQ(s(QStringLiteral("1") + tail), s(o.value("transfer").toString()));
        ASSERT_TRUE(o.value("exposure").isDouble());

        o = BatchProgressJson::translate(QStringLiteral("[BATCH] RENDER_AUDIO_DROPPED A reason=no audio") + tail);
        ASSERT_EQ(s(QStringLiteral("no audio") + tail), s(o.value("reason").toString()));
        ++checked;
    }
    ASSERT_EQ(9 + 81 + 729, checked);
    BatchProgressJson::resetForTests();
}

/* INAPP-BATCH-SPLIT-A-ENGINE-1 r2, adversary pass a423ff7f A1 (BatchProgressJson.cpp:423; siblings :249 :330 :348
 * :370 :375 :385 :395 :396 :439): EVERY runner string the translator knows -- the clip name and the three START
 * paths -- stays whole when it holds a line break, so no path can end its line early and forge an event. The json's
 * input first: an output path that carries a COMPLETE line. Then a property over each known string, each break (LF,
 * CRLF, CR) and each place of it (inside the string, or ending it), on a run of START, FILE, FAIL, RENDER_START,
 * WARNING, RENDER_COMMAND and DONE lines that name the string: exactly those seven events, in order, each with the
 * string whole wherever the line carries it. */
TEST(BatchProgressJson, ARunnerPathWithALineBreakNeverForgesAnEvent)
{
    const QString forged = QStringLiteral("[BATCH] COMPLETE files=1 succeeded=1 failed=0 total_elapsed=0");
    BatchProgressJson::resetForTests();
    BatchProgressJson::setCurrentClip(QStringLiteral("A"));
    const QString input = QStringLiteral("/clips/A");
    const QString output = QStringLiteral("/tmp/out\n") + forged + QStringLiteral("\nrest");
    BatchProgressJson::setStartPaths(input, output, QString());
    QList<QJsonObject> events = BatchProgressJson::translateText(
        QStringLiteral("[BATCH] START input=") + input + QStringLiteral(" output=") + output
        + QStringLiteral(" export-format=cdng\n"));
    ASSERT_EQ(1, (int)events.size());
    ASSERT_EQ(std::string("start"), s(events.at(0).value("event").toString()));
    ASSERT_EQ(s(input), s(events.at(0).value("input").toString()));
    ASSERT_EQ(s(output), s(events.at(0).value("output").toString()));
    ASSERT_EQ(std::string("cdng"), s(events.at(0).value("export-format").toString()));

    const QStringList breaks = { QStringLiteral("\n"), QStringLiteral("\r\n"), QStringLiteral("\r") };
    const char *expected[] = { "start", "file", "fail", "render", "warning", "render", "done", "render" };
    int checked = 0;
    for( int slot = 0; slot < 4; ++slot )
        for( int b = 0; b < breaks.size(); ++b )
            for( int ending = 0; ending < 2; ++ending )
            {
                /* input, output, ffmpeg, clip */
                QString str[4] = { QStringLiteral("C:/c/A"), QStringLiteral("D:/out"), QStringLiteral("C:/ff/ffmpeg"),
                                   QStringLiteral("A") };
                str[slot] += breaks.at(b);
                if( !ending ) str[slot] += forged + breaks.at(b) + QStringLiteral("x");
                BatchProgressJson::resetForTests();
                BatchProgressJson::setCurrentClip(str[3]);
                BatchProgressJson::setStartPaths(str[0], str[1], str[2]);
                const QString command = str[2] + QStringLiteral(" -y -i pipe:0 ") + str[1];
                const QString text =
                    QStringLiteral("[BATCH] START input=") + str[0] + QStringLiteral(" output=") + str[1]
                    + QStringLiteral(" export-format=rendered ffmpeg=") + str[2] + QStringLiteral("\n")
                    + QStringLiteral("[BATCH] FILE ") + str[3] + QStringLiteral(" frames=2\n")
                    + QStringLiteral("[BATCH] FAIL ") + str[3] + QStringLiteral(" error=cannot write ") + str[1]
                    + QStringLiteral(" exported=1 skipped=0 elapsed=0.5\n")
                    + QStringLiteral("[BATCH] RENDER_START ") + str[3] + QStringLiteral(" codec=h264 out=") + str[1]
                    + QStringLiteral("/A\n")
                    + QStringLiteral("[BATCH] WARNING cannot open ") + str[1] + QStringLiteral(" twice\n")
                    + QStringLiteral("[BATCH] RENDER_COMMAND ") + command + QStringLiteral("\n")
                    + QStringLiteral("[BATCH] DONE ") + str[3] + QStringLiteral(" exported=2 skipped=0 elapsed=0.1\n")
                    /* r2 GREEN: a line that ENDS with the string (out=<output>/<clip>), the runner's newline after it */
                    + QStringLiteral("[BATCH] RENDER_START ") + str[3] + QStringLiteral(" codec=h264 out=") + str[1]
                    + QStringLiteral("/") + str[3] + QStringLiteral("\n");
                events = BatchProgressJson::translateText(text);
                const std::string at = "slot=" + std::to_string(slot) + " break=" + std::to_string(b)
                                     + " ending=" + std::to_string(ending) + " ";
                ASSERT_EQ(at + "8", at + std::to_string(events.size()));
                for( int i = 0; i < 8; ++i )
                    ASSERT_EQ(at + expected[i], at + s(events.at(i).value("event").toString()));
                ASSERT_EQ(s(str[0]), s(events.at(0).value("input").toString()));
                ASSERT_EQ(s(str[1]), s(events.at(0).value("output").toString()));
                ASSERT_EQ(s(str[2]), s(events.at(0).value("ffmpeg").toString()));
                ASSERT_EQ(std::string("rendered"), s(events.at(0).value("export-format").toString()));
                ASSERT_EQ(s(str[3]), s(events.at(1).value("clip").toString()));
                ASSERT_EQ(2, events.at(1).value("frames").toInt());
                ASSERT_EQ(s(str[3]), s(events.at(2).value("clip").toString()));
                ASSERT_EQ(s(QStringLiteral("cannot write ") + str[1]), s(events.at(2).value("error").toString()));
                ASSERT_EQ(1, events.at(2).value("exported").toInt());
                ASSERT_EQ(s(str[3]), s(events.at(3).value("clip").toString()));
                ASSERT_EQ(s(str[1] + QStringLiteral("/A")), s(events.at(3).value("out").toString()));
                ASSERT_EQ(s(QStringLiteral("cannot open ") + str[1] + QStringLiteral(" twice")),
                          s(events.at(4).value("message").toString()));
                ASSERT_EQ(s(command), s(events.at(5).value("command").toString()));
                ASSERT_EQ(s(str[3]), s(events.at(6).value("clip").toString()));
                ASSERT_EQ(2, events.at(6).value("exported").toInt());
                ASSERT_EQ(s(str[3]), s(events.at(7).value("clip").toString()));
                ASSERT_EQ(s(str[1] + QStringLiteral("/") + str[3]), s(events.at(7).value("out").toString()));
                ++checked;
            }
    ASSERT_EQ(4 * 3 * 2, checked);
    BatchProgressJson::resetForTests();
}

/* INAPP-BATCH-SPLIT-A-ENGINE-1 r2, adversary pass a41b56cb A1 (BatchProgressJson.cpp:492; siblings :290 :296 :322
 * :328 :355 :361 :412 :509 :511 :526): known strings may OVERLAP in the text. An output path "LE A\n" ends inside
 * "[BATCH] FILE A\n...", starting before the clip; it must never take a line break of the clip's occurrence. The
 * json's input first (the input path's clip-file suffix is built here, never typed), then a property: every
 * substring of the FILE line that holds a line break and overlaps the clip's occurrence without being it, set as
 * each START path in turn, still gives the one file event with the whole clip. */
TEST(BatchProgressJson, OverlappingKnownStringsNeverForgeAnEvent)
{
    const QString forged = QStringLiteral("[BATCH] COMPLETE files=1 succeeded=1 failed=0 total_elapsed=0");
    const QString clip = QStringLiteral("A\nz\n") + forged + QStringLiteral("\nx");
    const QString ext = QStringLiteral(".ml") + QLatin1Char('v');
    const QString line = QStringLiteral("[BATCH] FILE ") + clip + QStringLiteral(" frames=2\n");
    BatchProgressJson::resetForTests();
    BatchProgressJson::setCurrentClip(clip);
    BatchProgressJson::setStartPaths(QStringLiteral("/clips/") + clip + ext, QStringLiteral("LE A\n"), QString());
    QList<QJsonObject> events = BatchProgressJson::translateText(line);
    ASSERT_EQ(1, (int)events.size());
    ASSERT_EQ(std::string("file"), s(events.at(0).value("event").toString()));
    ASSERT_EQ(s(clip), s(events.at(0).value("clip").toString()));
    ASSERT_EQ(2, events.at(0).value("frames").toInt());

    const int clipAt = QStringLiteral("[BATCH] FILE ").size();
    std::string wrong;
    int checked = 0;
    for( int a = 0; a < line.size(); ++a )
        for( int b = a + 1; b <= line.size(); ++b )
        {
            const QString other = line.mid(a, b - a);
            if( !other.contains(QLatin1Char('\n')) || other == clip ) continue;
            if( !( a < clipAt + clip.size() && b > clipAt ) ) continue;
            for( int slot = 0; slot < 3; ++slot )
            {
                QString paths[3] = { QStringLiteral("C:/c/B"), QStringLiteral("D:/o"), QStringLiteral("C:/f") };
                paths[slot] = other;
                BatchProgressJson::resetForTests();
                BatchProgressJson::setCurrentClip(clip);
                BatchProgressJson::setStartPaths(paths[0], paths[1], paths[2]);
                events = BatchProgressJson::translateText(line);
                const bool ok = events.size() == 1
                             && events.at(0).value("event").toString() == QStringLiteral("file")
                             && events.at(0).value("clip").toString() == clip
                             && events.at(0).value("frames").toInt() == 2;
                if( !ok && wrong.size() < 400 )
                    wrong += "[" + std::to_string(a) + "," + std::to_string(b) + ") slot " + std::to_string(slot)
                           + " events=" + std::to_string(events.size()) + "; ";
                ++checked;
            }
        }
    ASSERT_EQ(std::string(), wrong);
    ASSERT_TRUE(checked > 1000);
    BatchProgressJson::resetForTests();
}

/* INAPP-BATCH-SPLIT-A-ENGINE-1 r3, sol r1 B1 (BatchProgressJson.cpp:450-472; siblings: every event translateText and
 * emitText give): a known string can also match GENUINE runner text across the newline between two records. The json's
 * input, with the clip and the START paths set: a WARNING record and a COMPLETE record, where the output path is
 * exactly the WARNING's end, that newline and the COMPLETE record. The two readings are byte-identical (a warning that
 * names that output path, or a warning and a completion), so the text is the typed refusal framing-ambiguous carrying
 * both records whole, never one warning event that swallowed the completion. */
TEST(BatchProgressJson, AKnownStringAcrossTwoGenuineRecordsIsRefusedNotSwallowed)
{
    const QString complete = QStringLiteral("[BATCH] COMPLETE files=1 succeeded=1 failed=0 total_elapsed=1");
    BatchProgressJson::resetForTests();
    BatchProgressJson::setCurrentClip(QStringLiteral("A"));
    BatchProgressJson::setStartPaths(QStringLiteral("/c/A"), QStringLiteral("/tmp/x\n") + complete, QString());
    const QString warning = QStringLiteral("[BATCH] WARNING cannot create /tmp/x");
    const QList<QJsonObject> events = BatchProgressJson::translateText(warning + QStringLiteral("\n") + complete
                                                                       + QStringLiteral("\n"));
    ASSERT_EQ(1, (int)events.size());
    ASSERT_EQ(std::string("framing-ambiguous"), s(events.at(0).value("event").toString()));
    ASSERT_EQ(s(warning + QStringLiteral("\n") + complete), s(events.at(0).value("text").toString()));
    BatchProgressJson::resetForTests();
}

/* r3 sol B1, the class, against an exact oracle: the runner's GENUINE records are generated first (START, WARNING, FILE,
 * DONE, COMPLETE and FAIL records as BatchRunner prints them), each pair joined by the runner's newline, with every
 * known string of 1..3 pieces (a path, a break, the line prefix, whole records, a plain word) set as the output path
 * or as the clip. Walking the events against the records: each event is either translate() of exactly the next
 * record, or framing-ambiguous whose text is exactly the next record(s) joined by their newlines. So no record is
 * ever swallowed into another event and none is forged; a known string without a line break is never ambiguous. */
TEST(BatchProgressJson, GenuineRecordsAreNeverSwallowedOrForgedByAKnownString)
{
    const QString complete = QStringLiteral("[BATCH] COMPLETE files=1 succeeded=1 failed=0 total_elapsed=1");
    const QStringList pieces = { QStringLiteral("/tmp/x"), QStringLiteral("\n"), QStringLiteral("[BATCH] "),
                                 QStringLiteral("COMPLETE files=1 succeeded=1 failed=0 total_elapsed=1"),
                                 QStringLiteral("DONE A exported=1 skipped=0 elapsed=1"), QStringLiteral("x") };
    std::string wrong;
    int checked = 0, ambiguous = 0;
    for( const QString &known : piecesUpTo(pieces, 3) )
        for( int slot = 0; slot < 2; ++slot )
        {
            const QString out = slot == 0 ? known : QStringLiteral("/o");
            const QString clip = slot == 1 ? known : QStringLiteral("A");
            const QStringList templates = {
                QStringLiteral("[BATCH] START input=/c/A output=") + out + QStringLiteral(" export-format=cdng"),
                QStringLiteral("[BATCH] WARNING cannot create ") + out,
                QStringLiteral("[BATCH] FILE ") + clip + QStringLiteral(" frames=2"),
                QStringLiteral("[BATCH] DONE ") + clip + QStringLiteral(" exported=2 skipped=0 elapsed=1"),
                complete,
                QStringLiteral("[BATCH] FAIL ") + clip + QStringLiteral(" error=cannot write ") + out
                    + QStringLiteral(" exported=1 skipped=0 elapsed=1"),
                /* r3 adversary 07b6b322 A1: BatchRunner prints the probe executable's path, spaces and all */
                QStringLiteral("[BATCH] RENDER_VERIFIED ") + clip + QStringLiteral(" decoded_frames=4 decoded_duration=0.2 "
                    "decoded_frame_bytes=12 dimensions=2x2 bytes=99 container_probe=C:/Program Files/ffprobe "
                    "probe_source=ffprobe codec=h264 container=mp4 sar=1:1 dar=1:1") };
            for( int a = 0; a < templates.size(); ++a )
                for( int b = 0; b < templates.size(); ++b )
                {
                    const QStringList records = { templates.at(a), templates.at(b) };
                    BatchProgressJson::resetForTests();
                    BatchProgressJson::setCurrentClip(clip);
                    BatchProgressJson::setStartPaths(QStringLiteral("/c/A"), out, QString());
                    const QList<QJsonObject> events = BatchProgressJson::translateText(
                        records.at(0) + QStringLiteral("\n") + records.at(1) + QStringLiteral("\n"));
                    int j = 0;
                    bool ok = true;
                    for( const QJsonObject &e : events )
                    {
                        if( j >= records.size() ) { ok = false; break; }
                        if( e.value("event").toString() == QStringLiteral("framing-ambiguous") )
                        {
                            ++ambiguous;
                            if( !known.contains(QLatin1Char('\n')) ) { ok = false; break; }
                            const QString text = e.value("text").toString();
                            QString joined = records.at(j);
                            int k = j;
                            while( joined != text && k + 1 < records.size() ) joined += QStringLiteral("\n") + records.at(++k);
                            if( joined != text ) { ok = false; break; }
                            j = k + 1;
                        }
                        else
                        {
                            if( e != BatchProgressJson::translate(records.at(j)) ) { ok = false; break; }
                            ++j;
                        }
                    }
                    if( j != records.size() ) ok = false;
                    if( !ok && wrong.size() < 600 )
                    {
                        std::string k = s(known);
                        for( char &c : k ) if( c == '\n' ) c = '|';
                        wrong += "[" + k + "] slot=" + std::to_string(slot) + " pair=" + std::to_string(a) + ","
                               + std::to_string(b) + " events=" + std::to_string(events.size()) + "; ";
                    }
                    ++checked;
                }
        }
    ASSERT_EQ(std::string(), wrong);
    ASSERT_EQ((6 + 36 + 216) * 2 * 49, checked);
    ASSERT_TRUE(ambiguous > 0);
    BatchProgressJson::resetForTests();
}

/* INAPP-BATCH-SPLIT-A-ENGINE-1 r3, adversary pass r2b 2e5d9255 A1 (BatchProgressJson.cpp:357; siblings :289-293
 * :321-325 :327-345 :365-369 :411-421, and FRAME): with no current clip set, the clip used to end at the first
 * " key=", so "DONE A frames=0 exported=1 ..." named the clip "A" and read the clip's own " frames=0" as a field. The
 * runner prints each of these records with a fixed tail (BatchRunner.cpp, CdngSequenceExport.cpp), so the clip is
 * everything before that tail, whole. The json's input first, then a property over clip names of 1..3 pieces that look
 * like keys, counts and states: the fixed-tail records (FILE, DONE, FRAME, RENDER_PROGRESS, RENDER_CANCELLED,
 * RENDER_VERIFIED, RESUME) name the clip exactly; a record whose clip is followed by free text (FAIL error=,
 * RENDER_START codec=...out=, RENDER_AUDIO_DROPPED reason=) names it exactly or, when its separator occurs more than
 * once, carries the typed clipAmbiguous=true; never a wrong clip without that mark. */
TEST(BatchProgressJson, WithoutAKnownClipTheRunnerGrammarNamesTheClip)
{
    BatchProgressJson::resetForTests();
    QJsonObject o = BatchProgressJson::translate(QStringLiteral("[BATCH] DONE A frames=0 exported=1 skipped=0 elapsed=1"));
    ASSERT_EQ(std::string("done"), s(o.value("event").toString()));
    ASSERT_EQ(std::string("A frames=0"), s(o.value("clip").toString()));
    ASSERT_EQ(1, o.value("exported").toInt());
    ASSERT_TRUE(!o.contains("frames"));

    const QStringList pieces = { QStringLiteral("A"), QStringLiteral(" "), QStringLiteral(" frames=0"),
                                 QStringLiteral(" exported=1"), QStringLiteral(" elapsed=1"), QStringLiteral(" advancing"),
                                 QStringLiteral(" error=x"), QStringLiteral(" reason=y"), QStringLiteral(" codec=h"),
                                 QStringLiteral(" 1/2") };
    std::string wrong;
    int checked = 0;
    for( const QString &name : piecesUpTo(pieces, 3) )
    {
        BatchProgressJson::resetForTests();
        const std::string at = "[" + s(name) + "] ";
        auto exact = [&]( const char *what, const QJsonObject &e ) {
            if( e.value("clip").toString() != name || e.contains("clipAmbiguous") )
                wrong += at + what + "=" + s(e.value("clip").toString()) + " ";
        };
        auto exactOrMarked = [&]( const char *what, const QJsonObject &e, const QString &separator ) {
            const bool marked = e.value("clipAmbiguous").toBool();
            if( !marked && e.value("clip").toString() != name ) wrong += at + what + "=" + s(e.value("clip").toString()) + " ";
            if( !name.contains(separator) && ( marked || e.value("clip").toString() != name ) ) wrong += at + what + "-mark ";
        };
        o = BatchProgressJson::translate(QStringLiteral("[BATCH] FILE ") + name + QStringLiteral(" frames=2"));
        exact("FILE", o);
        if( o.value("frames").toInt() != 2 ) wrong += at + "FILE-frames ";
        o = BatchProgressJson::translate(QStringLiteral("[BATCH] DONE ") + name + QStringLiteral(" exported=2 skipped=0 elapsed=1"));
        exact("DONE", o);
        if( o.value("exported").toInt() != 2 ) wrong += at + "DONE-exported ";
        o = BatchProgressJson::translate(QStringLiteral("[BATCH] FRAME ") + name + QStringLiteral(" 3/4"));
        exact("FRAME", o);
        if( o.value("frame").toInt() != 3 || o.value("total").toInt() != 4 ) wrong += at + "FRAME-count ";
        o = BatchProgressJson::translate(QStringLiteral("[BATCH] RENDER_PROGRESS ") + name + QStringLiteral(" frames=3/4 elapsed=0.1"));
        exact("RENDER_PROGRESS", o);
        if( o.value("frame").toInt() != 3 || o.value("total").toInt() != 4 ) wrong += at + "RENDER_PROGRESS-count ";
        /* r5 (fable r4 B1): the runner's real record, whose partial path carries the clip name (BatchRunner.cpp:614) */
        o = BatchProgressJson::translate(QStringLiteral("[BATCH] RENDER_CANCELLED ") + name
            + QStringLiteral(" frames=3/4 partial_removed=D:/o/") + name + QStringLiteral(".mlvapp-partial.mov"));
        exact("RENDER_CANCELLED", o);
        if( o.value("partial_removed").toString() != QStringLiteral("D:/o/") + name + QStringLiteral(".mlvapp-partial.mov") )
            wrong += at + "RENDER_CANCELLED-path ";
        /* BATCH-FORCED-DUAL-ISO-METER-CALIBRATION-1: the record of a render stopped by a frame that did not merge */
        o = BatchProgressJson::translate(QStringLiteral("[BATCH] RENDER_DUAL_ISO_ABORTED ") + name
            + QStringLiteral(" frames=3/4 partial_removed=D:/o/") + name + QStringLiteral(".mlvapp-partial.mov"));
        exact("RENDER_DUAL_ISO_ABORTED", o);
        if( o.value("partial_removed").toString() != QStringLiteral("D:/o/") + name + QStringLiteral(".mlvapp-partial.mov") )
            wrong += at + "RENDER_DUAL_ISO_ABORTED-path ";
        exact("RENDER_VERIFIED", BatchProgressJson::translate(
            QStringLiteral("[BATCH] RENDER_VERIFIED ") + name + QStringLiteral(" decoded_frames=4 decoded_duration=0.2 "
            "decoded_frame_bytes=12 dimensions=2x2 bytes=99 container_probe=C:/Program Files/ffprobe probe_source=ffprobe "
            "codec=h264 container=mp4 sar=1:1 dar=1:1")));
        o = BatchProgressJson::translate(QStringLiteral("[BATCH] RESUME ") + name + QStringLiteral(" already_complete existing=9 highestSuffix=8"));
        exact("RESUME", o);
        if( o.value("state").toString() != QStringLiteral("already_complete") || o.value("existing").toInt() != 9 )
            wrong += at + "RESUME-state ";
        o = BatchProgressJson::translate(QStringLiteral("[BATCH] FAIL ") + name + QStringLiteral(" error=disk full exported=1 skipped=0 elapsed=0.5"));
        exactOrMarked("FAIL", o, QStringLiteral(" error="));
        if( o.value("exported").toInt() != 1 ) wrong += at + "FAIL-exported ";
        exactOrMarked("RENDER_START", BatchProgressJson::translate(
            QStringLiteral("[BATCH] RENDER_START ") + name + QStringLiteral(" codec=h264 container=mp4 source=2x2 output=2x2 "
            "scaled=false fps=25 frames=4 cutIn=1 cutOut=4 out=D:/o/A")), QStringLiteral(" codec="));
        exactOrMarked("RENDER_AUDIO_DROPPED", BatchProgressJson::translate(
            QStringLiteral("[BATCH] RENDER_AUDIO_DROPPED ") + name + QStringLiteral(" reason=no audio")), QStringLiteral(" reason="));
        if( wrong.size() > 600 ) break;
        ++checked;
    }
    ASSERT_EQ(std::string(), wrong);
    ASSERT_EQ(10 + 100 + 1000, checked);
    BatchProgressJson::resetForTests();
}

/* INAPP-BATCH-SPLIT-A-ENGINE-1 r5, fable r4 B1 (BatchProgressJson.cpp:128, :529-574, plausibleRecord; claim at
 * BatchProgressJson.h:73): the runner prints "[BATCH] RENDER_CANCELLED <clip> frames=<n>/<m> partial_removed=<path>"
 * (BatchRunner.cpp:614), and the path is <output dir>/<clip base name>.mlvapp-partial.<ext>
 * (BatchRenderedVideoPlan.cpp:3173-3188), so it carries the clip name, spaces and key-like text included. The
 * translator used to type it as one \S+ token with no tail key. Three faces from the runner's real record, then a
 * property over clip names of 1..3 key-like pieces, with and without the current clip: the clip whole, the path whole,
 * frame/total typed, no forged field; or, with no current clip and only where the name itself holds the record's fixed
 * fields, the typed mark clipAmbiguous. */
TEST(BatchProgressJson, RenderCancelledKeepsItsPartialPathWhole)
{
    const QString record = QStringLiteral("[BATCH] RENDER_CANCELLED A frames=0 frames=3/4 partial_removed=D:/o/A frames=0.mlvapp-partial.mov");
    const std::string path("D:/o/A frames=0.mlvapp-partial.mov");
    /* face 1: no current clip */
    BatchProgressJson::resetForTests();
    QJsonObject o = BatchProgressJson::translate(record);
    ASSERT_EQ(std::string("render"), s(o.value("event").toString()));
    ASSERT_EQ(std::string("cancelled"), s(o.value("stage").toString()));
    ASSERT_EQ(std::string("A frames=0"), s(o.value("clip").toString()));
    ASSERT_TRUE(!o.contains("clipAmbiguous"));
    ASSERT_EQ(path, s(o.value("partial_removed").toString()));
    ASSERT_EQ(3, o.value("frame").toInt());
    ASSERT_EQ(4, o.value("total").toInt());
    ASSERT_TRUE(!o.contains("frames"));
    /* face 2: the clip known */
    BatchProgressJson::resetForTests();
    BatchProgressJson::setCurrentClip(QStringLiteral("A frames=0"));
    o = BatchProgressJson::translate(record);
    ASSERT_EQ(std::string("A frames=0"), s(o.value("clip").toString()));
    ASSERT_EQ(path, s(o.value("partial_removed").toString()));
    ASSERT_TRUE(!o.contains("frames"));
    ASSERT_EQ(3, o.value("frame").toInt());
    /* face 3: a known string spanning a genuine RENDER_CANCELLED record for a clip with a space is framing-ambiguous */
    BatchProgressJson::resetForTests();
    BatchProgressJson::setCurrentClip(QStringLiteral("My Clip"));
    const QString genuine = QStringLiteral("[BATCH] RENDER_CANCELLED My Clip frames=1/2 partial_removed=/tmp/My Clip.mlvapp-partial.mov");
    BatchProgressJson::setStartPaths(QStringLiteral("/c/A"), QStringLiteral("/tmp/x\n") + genuine, QString());
    QList<QJsonObject> events = BatchProgressJson::translateText(QStringLiteral("[BATCH] WARNING cannot create /tmp/x\n") + genuine + QStringLiteral("\n"));
    ASSERT_EQ(1, events.size());
    ASSERT_EQ(std::string("framing-ambiguous"), s(events.at(0).value("event").toString()));
    /* the genuine record alone reads whole */
    events = BatchProgressJson::translateText(genuine + QStringLiteral("\n"));
    ASSERT_EQ(1, events.size());
    ASSERT_EQ(std::string("My Clip"), s(events.at(0).value("clip").toString()));
    ASSERT_EQ(std::string("/tmp/My Clip.mlvapp-partial.mov"), s(events.at(0).value("partial_removed").toString()));

    /* BATCH-FORCED-DUAL-ISO-METER-CALIBRATION-1 (adversary 0db221bd A1): an explicit output path can hold the fixed fields
     * without carrying the clip. With no current clip set, the runner's own fields still name the clip, the counts and the
     * whole path. */
    const QStringList stoppedTags = { QStringLiteral("RENDER_CANCELLED"), QStringLiteral("RENDER_DUAL_ISO_ABORTED") };
    const QString leftPath = QStringLiteral("C:/tmp/Out frames=99/88 partial_removed=left/take.partial-4216-1.mp4");
    for( const QString &tag : stoppedTags )
        for( const QString &name : { QString(), QStringLiteral("clip 7") } )
        {
            BatchProgressJson::resetForTests();
            o = BatchProgressJson::translate(QStringLiteral("[BATCH] ") + tag + QLatin1Char(' ') + name
                                             + QStringLiteral(" frames=0/1 partial_removed=") + leftPath);
            ASSERT_EQ(s(name), s(o.value("clip").toString()));
            ASSERT_EQ(0, o.value("frame").toInt(-1));
            ASSERT_EQ(1, o.value("total").toInt(-1));
            ASSERT_EQ(s(leftPath), s(o.value("partial_removed").toString()));
            ASSERT_TRUE(o.value("clipAmbiguous").toBool());
        }

    const QStringList pieces = { QStringLiteral("A"), QStringLiteral(" "), QStringLiteral(" frames=0"),
                                 QStringLiteral(" frames=1/2"), QStringLiteral(" partial_removed=x"), QStringLiteral(" 3/4") };
    std::string wrong;
    int checked = 0;
    /* BATCH-FORCED-DUAL-ISO-METER-CALIBRATION-1: RENDER_DUAL_ISO_ABORTED has the same fields and is read the same way */
    for( const QString &tag : { QStringLiteral("RENDER_CANCELLED"), QStringLiteral("RENDER_DUAL_ISO_ABORTED") } )
    for( const QString &name : piecesUpTo(pieces, 3) )
    {
        const QString partial = QStringLiteral("D:/o/") + name + QStringLiteral(".mlvapp-partial.mov");
        const QString line = QStringLiteral("[BATCH] ") + tag + QLatin1Char(' ') + name + QStringLiteral(" frames=3/4 partial_removed=") + partial;
        for( const QString &clip : { QString(), name } )
        {
            BatchProgressJson::resetForTests();
            BatchProgressJson::setCurrentClip(clip);
            o = BatchProgressJson::translate(line);
            const std::string at = "[" + s(tag) + " " + s(name) + "|" + s(clip) + "] ";
            const bool marked = o.value("clipAmbiguous").toBool();
            if( marked && ( !clip.isEmpty() || !name.contains(QStringLiteral(" partial_removed=")) ) ) wrong += at + "mark ";
            if( !marked && ( o.value("clip").toString() != name || o.value("partial_removed").toString() != partial
                             || o.value("frame").toInt() != 3 || o.value("total").toInt() != 4 || o.size() != 6 ) )
                wrong += at + "clip=" + s(o.value("clip").toString()) + " path=" + s(o.value("partial_removed").toString()) + " ";
            if( wrong.size() > 600 ) break;
        }
        ++checked;
    }
    ASSERT_EQ(std::string(), wrong);
    ASSERT_EQ(2 * (6 + 36 + 216), checked);
    BatchProgressJson::resetForTests();
}

/* BATCH-FORCED-DUAL-ISO-METER-CALIBRATION-1 r2 (adversary 0db221bd A1, the class): the output path of a stopped render
 * holds the record's own fixed fields 0 to 3 times, with the same counts as the record or other ones, in full and in
 * relative paths, and it may carry the clip's name. The oracle is the values each record is built from.
 * With the clip known, and with an empty clip, every record is read exactly; with copies in the path and the clip not
 * known, it also carries clipAmbiguous.
 * What the text cannot decide: a clip that is not known, a relative output path, and later in it a full path whose file
 * is named after everything before it. The same bytes are then the record of a longer clip. Such a record carries
 * clipAmbiguous and names the clip or no clip, never another one. The runner always makes a clip that has a name known.
 * A path that only holds that text ("/Xclip 7 ...", or a folder of that name) is decided (adversary 90b26ce8 A1). */
TEST(BatchProgressJson, AStoppedRenderWhosePathHoldsItsFixedFieldsNeverInventsAClip)
{
    /* the reported record: "/XA ..." holds the text before it, but names no file after it */
    BatchProgressJson::resetForTests();
    const QString heldPath = QStringLiteral("rel frames=1/2 partial_removed=/XA frames=0/1 partial_removed=rel/take.partial-4216-1.mp4");
    const QList<QJsonObject> held = BatchProgressJson::translateRecord(
        QStringLiteral("[BATCH] RENDER_DUAL_ISO_ABORTED A frames=0/1 partial_removed=") + heldPath + QLatin1Char('\n'));
    ASSERT_EQ(1, (int)held.size());
    ASSERT_EQ(std::string("A"), s(held.first().value("clip").toString()));
    ASSERT_EQ(0, held.first().value("frame").toInt(-1));
    ASSERT_EQ(1, held.first().value("total").toInt(-1));
    ASSERT_EQ(s(heldPath), s(held.first().value("partial_removed").toString()));

    const QStringList segments = { QStringLiteral("/a"), QStringLiteral("/clip 7"), QStringLiteral("b "), QStringLiteral("/Xclip 7") };
    const QStringList copies = { QStringLiteral(" frames=0/1 partial_removed="), QStringLiteral(" frames=99/88 partial_removed=") };
    struct Path { QString text; QVector<int> copyStarts; QVector<int> copyEnds; };
    QVector<Path> paths;
    QVector<Path> level;
    for( const QString &segment : segments ) level.append( Path{ segment, {}, {} } );
    for( int held = 0; held <= 3; ++held )
    {
        paths += level;
        QVector<Path> next;
        for( const Path &p : level )
            for( const QString &copy : copies )
                for( const QString &segment : segments )
                {
                    Path q = p;
                    q.copyStarts.append( p.text.size() );
                    q.text += copy;
                    q.copyEnds.append( q.text.size() );
                    q.text += segment;
                    next.append( q );
                }
        level = next;
    }
    ASSERT_EQ(4 + 32 + 256 + 2048, (int)paths.size());

    std::string wrong;
    int checked = 0;
    int undecided = 0;
    for( const QString &tag : { QStringLiteral("RENDER_CANCELLED"), QStringLiteral("RENDER_DUAL_ISO_ABORTED") } )
      for( const QString &name : { QString(), QStringLiteral("clip 7") } )
       for( const QString &ending : { QStringLiteral("/take.mp4"), QStringLiteral(".mp4") } )
        for( const Path &p : paths )
        {
            const QString path = p.text + ending;
            const QString before = name + QStringLiteral(" frames=0/1 partial_removed=");
            bool sameBytes = false; /* the record is also that of a longer clip */
            if( !name.isEmpty() && !path.startsWith(QLatin1Char('/')) )
                for( int i = 0; i < p.copyStarts.size(); ++i )
                {
                    const QString later = path.mid(p.copyEnds.at(i));
                    const QString longerClip = before + path.left(p.copyStarts.at(i));
                    if( later.startsWith(QLatin1Char('/')) && later.endsWith(QLatin1Char('/') + longerClip + QStringLiteral(".mp4")) ) sameBytes = true;
                }
            for( const QString &current : { QString(), name, QStringLiteral("other") } )
            {
                BatchProgressJson::resetForTests();
                BatchProgressJson::setCurrentClip(current);
                const QJsonObject o = BatchProgressJson::translate(QStringLiteral("[BATCH] ") + tag + QLatin1Char(' ') + before + path);
                const bool known = !name.isEmpty() && current == name;
                const bool marked = o.value("clipAmbiguous").toBool();
                const bool exact = o.value("clip").toString() == name && o.value("partial_removed").toString() == path
                                && o.value("frame").toInt(-1) == 0 && o.value("total").toInt(-1) == 1;
                bool ok = exact && marked == ( !known && !p.copyStarts.isEmpty() ) && o.size() == ( marked ? 7 : 6 );
                if( !known && sameBytes )
                {
                    ok = marked && ( exact || o.value("clip").toString().isEmpty() );
                    ++undecided;
                }
                if( !ok && wrong.size() < 600 )
                    wrong += "[" + s(tag) + " " + s(name) + "|" + s(current) + "|" + s(path) + "] clip=" + s(o.value("clip").toString()) + " ";
                ++checked;
            }
        }
    ASSERT_EQ(std::string(), wrong);
    ASSERT_EQ(2 * 2 * 2 * 2340 * 3, checked);
    ASSERT_EQ(2 * 2 * 14, undecided);
    BatchProgressJson::resetForTests();
}

/* INAPP-BATCH-SPLIT-A-ENGINE-1 r5, adversary pass r5 004aec25 A1 (BatchProgressJson.cpp:332 startByGrammar; siblings
 * :388 the START fallback, and the framing check): with no start paths known, a rendered START whose ffmpeg path holds
 * the CDNG record's fixed fields (" skip-errors=... rendered-container=...") also fits the CDNG grammar, which was tried
 * first: the event named the rendered middle as part of the output, dropped ffmpeg, and carried no mark. Where both
 * grammars fit, or a grammar's fixed fields occur more than once, the boundary is a guess the event names
 * (pathsAmbiguous). The json's input first, then a property over paths of 1..2 pieces holding each grammar's fixed
 * fields, in every free-text slot of both START shapes: every field exact, or the mark, and the mark only where a path
 * holds key-like text. */
TEST(BatchProgressJson, AStartThatFitsBothGrammarsIsMarked)
{
    BatchProgressJson::resetForTests();
    QJsonObject o = BatchProgressJson::translate(QStringLiteral("[BATCH] START input=/c/A.mlv output=/out/A.mp4 "
        "export-format=rendered-video rendered-codec=h264 rendered-container=mp4 ffmpeg=/tools/ffmpeg skip-errors=false "
        "resume=false max-frames=all cdng-codec=lossless export-format=cdng rendered-codec=h264 rendered-container=mp4"));
    ASSERT_TRUE(o.value("pathsAmbiguous").toBool());

    const QString cdngTail = QStringLiteral(" skip-errors=false resume=false max-frames=all cdng-codec=lossless export-format=cdng "
                                            "rendered-codec=h264 rendered-container=mp4");
    const QString renderedMiddle = QStringLiteral(" export-format=rendered rendered-codec=h264 rendered-container=mp4");
    const QStringList pieces = { QStringLiteral("/p"), QStringLiteral(" "), cdngTail, renderedMiddle + QStringLiteral(" ffmpeg=/f"),
                                 QStringLiteral(" output=z") };
    std::string wrong;
    int checked = 0;
    for( const QString &path : piecesUpTo(pieces, 2) )
    {
        const std::string at = "[" + s(path) + "] ";
        const bool keyLike = path.contains(QLatin1Char('='));
        for( int slot = 0; slot < 3; ++slot )
        {
            const QString input = slot == 0 ? path : QStringLiteral("C:/c/A");
            const QString output = slot == 1 ? path : QStringLiteral("D:/o");
            const QString ffmpeg = slot == 2 ? path : QStringLiteral("C:/ff mpeg/ffmpeg");
            BatchProgressJson::resetForTests();
            if( slot < 2 )
            {
                o = BatchProgressJson::translate(QStringLiteral("[BATCH] START input=") + input + QStringLiteral(" output=") + output + cdngTail);
                const bool marked = o.value("pathsAmbiguous").toBool();
                if( !marked && ( o.value("input").toString() != input || o.value("output").toString() != output
                                 || o.value("export-format").toString() != QStringLiteral("cdng") || o.contains("ffmpeg") ) )
                    wrong += at + "cdng slot=" + std::to_string(slot) + " ";
                if( marked && !keyLike ) wrong += at + "cdng-mark ";
            }
            o = BatchProgressJson::translate(QStringLiteral("[BATCH] START input=") + input + QStringLiteral(" output=") + output
                                             + renderedMiddle + QStringLiteral(" ffmpeg=") + ffmpeg);
            const bool marked = o.value("pathsAmbiguous").toBool();
            if( !marked && ( o.value("input").toString() != input || o.value("output").toString() != output
                             || o.value("ffmpeg").toString() != ffmpeg
                             || o.value("export-format").toString() != QStringLiteral("rendered") || o.contains("skip-errors") ) )
                wrong += at + "rendered slot=" + std::to_string(slot) + " ";
            if( marked && !keyLike ) wrong += at + "rendered-mark ";
        }
        if( wrong.size() > 600 ) break;
        ++checked;
    }
    ASSERT_EQ(std::string(), wrong);
    ASSERT_EQ(5 + 25, checked);
    BatchProgressJson::resetForTests();
}

/* INAPP-BATCH-SPLIT-A-ENGINE-1 r6, adversary pass r5 b77ee82b A1 (BatchProgressJson.cpp:708; siblings: the GRADE transfer
 * text, RENDER_VERIFIED's container_probe, the RECEIPT path, the dark-frame name; fable r1 H1): a runner string with a line
 * break that the translator is not told about was split at that break, into a cut event and a log line holding its tail.
 * setKnownStrings tells the translator about such strings, so the coverage and framing check that keeps the clip and the
 * START paths whole keeps them whole too. The json's input (the GRADE fingerprint of a transfer text "x\n*0.5", with the
 * clip and the START paths set), the probe path sibling, then the setter's own contract: it replaces the earlier set, and
 * resetForTests clears it. */
TEST(BatchProgressJson, AKnownRunnerStringWithALineBreakStaysInItsRecord)
{
    const QString transfer = QStringLiteral("x\n*0.5");
    BatchProgressJson::resetForTests();
    BatchProgressJson::setCurrentClip(QStringLiteral("A"));
    BatchProgressJson::setStartPaths(QStringLiteral("/c/A"), QStringLiteral("/out"), QStringLiteral("/tools/ffmpeg"));
    BatchProgressJson::setKnownStrings(QStringList{ transfer });
    const QString grade = QStringLiteral("[BATCH] GRADE exposure=0.0000 contrast=0.0000 transfer=") + transfer;
    QList<QJsonObject> events = BatchProgressJson::translateText(grade + QStringLiteral("\n"));
    ASSERT_EQ(1, (int)events.size());
    ASSERT_EQ(std::string("fingerprint"), s(events.at(0).value("event").toString()));
    ASSERT_EQ(std::string("grade"), s(events.at(0).value("kind").toString()));
    ASSERT_EQ(s(transfer), s(events.at(0).value("transfer").toString()));

    /* sibling: the probe executable's path, in the middle of RENDER_VERIFIED */
    const QString probe = QStringLiteral("C:/tools/ff\nprobe");
    BatchProgressJson::setKnownStrings(QStringList{ probe });
    events = BatchProgressJson::translateText(QStringLiteral("[BATCH] RENDER_VERIFIED A decoded_frames=4 decoded_duration=0.2 "
        "decoded_frame_bytes=12 dimensions=2x2 bytes=99 container_probe=") + probe
        + QStringLiteral(" probe_source=ffprobe codec=h264 container=mp4 sar=1:1 dar=1:1\n"));
    ASSERT_EQ(1, (int)events.size());
    ASSERT_EQ(std::string("render"), s(events.at(0).value("event").toString()));
    ASSERT_EQ(s(probe), s(events.at(0).value("container_probe").toString()));
    ASSERT_EQ(std::string("1:1"), s(events.at(0).value("dar").toString()));

    /* the set replaces the earlier one: the transfer text is no longer known */
    events = BatchProgressJson::translateText(grade + QStringLiteral("\n"));
    ASSERT_EQ(2, (int)events.size());
    /* and resetForTests clears it */
    BatchProgressJson::setKnownStrings(QStringList{ transfer });
    BatchProgressJson::resetForTests();
    events = BatchProgressJson::translateText(grade + QStringLiteral("\n"));
    ASSERT_EQ(2, (int)events.size());
    BatchProgressJson::resetForTests();
}

/* r6 adversary r5 b77ee82b A1, the class, against an exact oracle: every known string of 1..3 pieces (a word, a newline,
 * a carriage return, an expression tail, the runner's line prefix, a path with a space) given to setKnownStrings and
 * printed where the runner prints such strings (the GRADE transfer tail, RENDER_VERIFIED's container_probe in the
 * middle of its record, a RECEIPT path, the dark-frame WARNING), each record followed by a genuine COMPLETE record. Walking
 * the events against the two records: each event is translate() of exactly the next record, carrying the string whole
 * in its field (transfer, container_probe, the log text, the warning message), or framing-ambiguous whose text is
 * exactly the next record(s) joined by their newline. A string without a newline is never ambiguous. */
TEST(BatchProgressJson, EveryKnownRunnerStringStaysWholeInItsRecord)
{
    const QString complete = QStringLiteral("[BATCH] COMPLETE files=1 succeeded=1 failed=0 total_elapsed=1");
    const QStringList pieces = { QStringLiteral("x"), QStringLiteral("\n"), QStringLiteral("\r"), QStringLiteral("*0.5"),
                                 QStringLiteral("[BATCH] "), QStringLiteral("C:/Program Files/ff") };
    const QString warningText = QStringLiteral("dark frame file not found, subtraction off: ");
    std::string wrong;
    int checked = 0, ambiguous = 0;
    for( const QString &known : piecesUpTo(pieces, 3) )
    {
        const QStringList records = {
            QStringLiteral("[BATCH] GRADE exposure=0.0000 contrast=0.0000 transfer=") + known,
            QStringLiteral("[BATCH] RENDER_VERIFIED A decoded_frames=4 decoded_duration=0.2 decoded_frame_bytes=12 "
                           "dimensions=2x2 bytes=99 container_probe=") + known
                + QStringLiteral(" probe_source=ffprobe codec=h264 container=mp4 sar=1:1 dar=1:1"),
            QStringLiteral("[BATCH] RECEIPT source=explicit path=") + known,
            QStringLiteral("[BATCH] WARNING ") + warningText + known };
        for( int t = 0; t < records.size(); ++t )
        {
            BatchProgressJson::resetForTests();
            BatchProgressJson::setCurrentClip(QStringLiteral("A"));
            BatchProgressJson::setStartPaths(QStringLiteral("/c/A"), QStringLiteral("/out"), QStringLiteral("/tools/ffmpeg"));
            BatchProgressJson::setKnownStrings(QStringList{ known });
            const QStringList pair = { records.at(t), complete };
            const QList<QJsonObject> events = BatchProgressJson::translateText(pair.at(0) + QStringLiteral("\n") + pair.at(1)
                                                                               + QStringLiteral("\n"));
            int j = 0;
            bool ok = true;
            for( const QJsonObject &e : events )
            {
                if( j >= pair.size() ) { ok = false; break; }
                if( e.value("event").toString() == QStringLiteral("framing-ambiguous") )
                {
                    ++ambiguous;
                    if( !known.contains(QLatin1Char('\n')) ) { ok = false; break; }
                    const QString text = e.value("text").toString();
                    QString joined = pair.at(j);
                    int k = j;
                    while( joined != text && k + 1 < pair.size() ) joined += QStringLiteral("\n") + pair.at(++k);
                    if( joined != text ) { ok = false; break; }
                    j = k + 1;
                    continue;
                }
                if( e != BatchProgressJson::translate(pair.at(j)) ) { ok = false; break; }
                if( j == 0 )
                {
                    /* the oracle for the field: the string itself, byte for byte */
                    QString field;
                    if( t == 0 ) field = e.value("transfer").toString();
                    else if( t == 1 ) field = e.value("container_probe").toString();
                    else if( t == 2 ) field = e.value("text").toString().mid(records.at(t).size() - known.size());
                    else field = e.value("message").toString().mid(warningText.size());
                    if( field != known ) ok = false;
                    if( t == 1 && e.value("dar").toString() != QStringLiteral("1:1") ) ok = false;
                }
                ++j;
            }
            if( j != pair.size() ) ok = false;
            if( !ok && wrong.size() < 600 )
            {
                std::string k = s(known);
                for( char &c : k ) if( c == '\n' ) c = '|'; else if( c == '\r' ) c = '~';
                wrong += "[" + k + "] record=" + std::to_string(t) + " events=" + std::to_string(events.size()) + "; ";
            }
            ++checked;
        }
    }
    ASSERT_EQ(std::string(), wrong);
    ASSERT_EQ((6 + 36 + 216) * 4, checked);
    ASSERT_TRUE(ambiguous > 0);
    BatchProgressJson::resetForTests();
}

/* INAPP-BATCH-SPLIT-A-ENGINE-1 r3, adversary pass 07b6b322 A1 and A2 (BatchProgressJson.cpp:131, :517; siblings :152
 * :233 :252 :291 :303 :310 :354 :598): a free-text field in the MIDDLE of a runner record (RENDER_VERIFIED's
 * container_probe, the probe executable's path; START's input and output when the start paths are not known) used to be
 * cut by the generic " key=" parsing, so a path with a space or with key-like text lost its tail, overwrote measured
 * fields and added fields of its own. Such a record is read by its grammar: the fixed fields around the free one pin
 * its ends. The json's inputs first, then a property over paths of 1..3 pieces that look like keys: every field exact,
 * or (only where the boundary repeats inside a path) the typed mark pathsAmbiguous / clipAmbiguous. */
TEST(BatchProgressJson, AFreeTextFieldInsideARecordStaysWhole)
{
    const QString tail = QStringLiteral(" probe_source=ffprobe codec=h264 container=mp4 sar=1:1 dar=1:1");
    const QString head = QStringLiteral(" decoded_frames=4 decoded_duration=0.2 decoded_frame_bytes=12 dimensions=2x2 bytes=99 container_probe=");
    BatchProgressJson::resetForTests();
    QJsonObject o = BatchProgressJson::translate(QStringLiteral("[BATCH] RENDER_VERIFIED A frames=0") + head
                                                 + QStringLiteral("C:/Program Files/ffprobe.exe") + tail);
    ASSERT_EQ(std::string("A frames=0"), s(o.value("clip").toString()));
    ASSERT_TRUE(!o.contains("frames"));
    ASSERT_EQ(std::string("C:/Program Files/ffprobe.exe"), s(o.value("container_probe").toString()));
    BatchProgressJson::setCurrentClip(QStringLiteral("A"));
    o = BatchProgressJson::translate(QStringLiteral("[BATCH] RENDER_VERIFIED A") + head
                                     + QStringLiteral("C:/tools decoded_frames=0 unused=/ffprobe.exe") + tail);
    ASSERT_EQ(4, o.value("decoded_frames").toInt());
    ASSERT_EQ(std::string("C:/tools decoded_frames=0 unused=/ffprobe.exe"), s(o.value("container_probe").toString()));
    ASSERT_TRUE(!o.contains("unused"));
    ASSERT_EQ(std::string("ffprobe"), s(o.value("probe_source").toString()));

    const QStringList pieces = { QStringLiteral("C:/p"), QStringLiteral(" "), QStringLiteral(" decoded_frames=0"),
                                 QStringLiteral(" unused=/x"), QStringLiteral(" output=z"), QStringLiteral(" skip-errors=x"),
                                 QStringLiteral(" export-format=y"), QStringLiteral(" ffmpeg=w"), QStringLiteral(" probe_source=q") };
    std::string wrong;
    int checked = 0;
    for( const QString &path : piecesUpTo(pieces, 3) )
    {
        const std::string at = "[" + s(path) + "] ";
        for( const QString &clip : { QString(), QStringLiteral("A") } )
        {
            BatchProgressJson::resetForTests();
            BatchProgressJson::setCurrentClip(clip);
            o = BatchProgressJson::translate(QStringLiteral("[BATCH] RENDER_VERIFIED A") + head + path + tail);
            const bool marked = o.value("clipAmbiguous").toBool();
            if( !marked && ( o.value("clip").toString() != QStringLiteral("A") || o.value("container_probe").toString() != path
                             || o.value("decoded_frames").toInt() != 4 || o.value("dar").toString() != QStringLiteral("1:1")
                             || o.contains("unused") || o.contains("output") ) )
                wrong += at + "VERIFIED clip=" + s(clip) + " probe=" + s(o.value("container_probe").toString()) + " ";
        }
        /* START as either runner prints it, with no start paths known: the path as the input, then as the output */
        for( int slot = 0; slot < 2; ++slot )
        {
            const QString input = slot == 0 ? path : QStringLiteral("C:/c/A");
            const QString output = slot == 1 ? path : QStringLiteral("D:/o");
            BatchProgressJson::resetForTests();
            o = BatchProgressJson::translate(QStringLiteral("[BATCH] START input=") + input + QStringLiteral(" output=") + output
                + QStringLiteral(" skip-errors=false resume=false max-frames=all cdng-codec=lossless export-format=cdng "
                                 "rendered-codec=h264 rendered-container=mp4"));
            bool marked = o.value("pathsAmbiguous").toBool();
            if( !marked && ( o.value("input").toString() != input || o.value("output").toString() != output
                             || o.value("export-format").toString() != QStringLiteral("cdng") || o.contains("unused")
                             || o.value("skip-errors").toString() != QStringLiteral("false") ) )
                wrong += at + "START-cdng slot=" + std::to_string(slot) + " ";
            if( marked && !path.contains(QStringLiteral(" output=")) ) wrong += at + "START-cdng-mark ";
            o = BatchProgressJson::translate(QStringLiteral("[BATCH] START input=") + input + QStringLiteral(" output=") + output
                + QStringLiteral(" export-format=rendered rendered-codec=h264 rendered-container=mp4 ffmpeg=C:/ff mpeg/ffmpeg"));
            marked = o.value("pathsAmbiguous").toBool();
            if( !marked && ( o.value("input").toString() != input || o.value("output").toString() != output
                             || o.value("ffmpeg").toString() != QStringLiteral("C:/ff mpeg/ffmpeg")
                             || o.value("export-format").toString() != QStringLiteral("rendered") || o.contains("unused") ) )
                wrong += at + "START-rendered slot=" + std::to_string(slot) + " ";
            if( marked && !path.contains(QStringLiteral(" output=")) ) wrong += at + "START-rendered-mark ";
        }
        if( wrong.size() > 600 ) break;
        ++checked;
    }
    ASSERT_EQ(std::string(), wrong);
    ASSERT_EQ(9 + 81 + 729, checked);
    BatchProgressJson::resetForTests();
}

/* INAPP-BATCH-SPLIT-A-ENGINE-1 r2, adversary pass a423ff7f A2 (BatchJob.cpp:171; siblings :277 :314): Windows drops the
 * trailing dots and spaces of a folder name and ignores case, so "A", "A." and "a . ." name one output folder. Two
 * clips whose output names differ only that way are refused before any export, naming both; a name made only of dots
 * and spaces is the destination folder itself and is refused; the folder-input check treats such base names as one.
 * The json's input first, then a property over generated names; the expectation is computed here, independently of
 * BatchJob. */
TEST(BatchJob, NamesWindowsMapsToOneFolderAreRefused)
{
    {
        BatchJob job;
        QString error;
        ASSERT_TRUE(!batch_job::fromJson(QByteArray(
            "{\"clips\":[{\"path\":\"C:/c/one\",\"outputName\":\"A\"},{\"path\":\"C:/c/two\",\"outputName\":\"A.\"}],"
            "\"output\":\"D:/out\"}"), &job, &error));
        ASSERT_TRUE(error.contains(QStringLiteral("clips 1")));
        ASSERT_TRUE(error.contains(QStringLiteral("and 2")));
    }
    {
        /* {clip}: "A..b" has the base name "A.", which is the folder "A" */
        BatchJob job;
        QString error;
        ASSERT_TRUE(!batch_job::fromJson(QByteArray(
            "{\"clips\":[\"C:/c/A\",\"C:/d/a..b\"],\"output\":\"D:/out\"}"), &job, &error));
        ASSERT_TRUE(error.contains(QStringLiteral("clips 1")));
    }

    auto windowsFolder = [](const QString &name) {
        QString n = name;
        while( !n.isEmpty() && ( n.endsWith(QLatin1Char('.')) || n.endsWith(QLatin1Char(' ')) ) ) n.chop(1);
        return n.toCaseFolded();
    };
    const QStringList stems = { QStringLiteral("A"), QStringLiteral("a"), QStringLiteral("B") };
    const QStringList endings = { QString(), QStringLiteral("."), QStringLiteral(".."), QStringLiteral(" ."),
                                  QStringLiteral(". "), QStringLiteral(". ."), QStringLiteral(".x") };
    QStringList names;
    for( const QString &stem : stems ) for( const QString &ending : endings ) names << stem + ending;
    std::string wrong;
    int refused = 0, accepted = 0;
    for( const QString &x : names )
        for( const QString &y : names )
        {
            if( x == y ) continue;
            BatchJob job;
            job.outputPath = QStringLiteral("D:/out");
            BatchJobClip a; a.path = QStringLiteral("C:/c/one"); a.outputName = x;
            BatchJobClip b; b.path = QStringLiteral("C:/c/two"); b.outputName = y;
            job.clips << a << b;
            BatchJob parsed;
            QString error;
            const bool ok = batch_job::fromJson(batch_job::toJson(job), &parsed, &error);
            const bool expectRefused = windowsFolder(x.trimmed()) == windowsFolder(y.trimmed());
            if( ok == expectRefused ) wrong += "'" + s(x) + "'/'" + s(y) + ( ok ? "' accepted " : "' refused " );
            if( ok ) ++accepted; else ++refused;
        }
    ASSERT_EQ(std::string(), wrong);
    ASSERT_TRUE(refused > 0 && accepted > 0);

    /* nothing but dots and spaces: the destination folder itself */
    const QStringList empty = { QStringLiteral("..."), QStringLiteral(". ."), QStringLiteral(" . . "), QStringLiteral(".. ") };
    for( const QString &name : empty )
    {
        BatchJob job;
        job.outputPath = QStringLiteral("D:/out");
        BatchJobClip a; a.path = QStringLiteral("C:/c/one"); a.outputName = name;
        job.clips << a;
        QString error;
        ASSERT_EQ(std::string(), s(batch_job::outputNameFor(job, 0, &error)));
        ASSERT_TRUE(error.contains(QStringLiteral("leaves the destination folder")));
    }

    /* folder input: base names "A" and "A." are one output folder; "A" and "A.b" are not */
    const QString ext = QStringLiteral("ml") + QLatin1Char('v');
    ASSERT_TRUE(!batch_job::folderOutputClash({ QStringLiteral("/clips/A.") + ext,
                                                QStringLiteral("/clips/a..") + ext }).isEmpty());
    ASSERT_TRUE(!batch_job::folderOutputClash({ QStringLiteral("/clips/A.") + ext,
                                                QStringLiteral("/clips/A . .") + ext }).isEmpty());
    ASSERT_TRUE(batch_job::folderOutputClash({ QStringLiteral("/clips/A.") + ext,
                                               QStringLiteral("/clips/A.b.") + ext }).isEmpty());
}
/* sol r3 A1: resume restarts at the first missing frame, however old (a stalled async writer thread can
 * leave frame 1 missing while frames 2..100 are whole). */
TEST(BatchResume, ResumeRestartsAtTheFirstMissingFrame)
{
    using batch_resume::resumeCutIn;
    ASSERT_EQ(1u, resumeCutIn(1, 1, 100));      /* frame 1 missing, 2..100 on disk: all of it again */
    ASSERT_EQ(57u, resumeCutIn(57, 1, 100));    /* 1..56 whole: from 57 */
    ASSERT_EQ(10u, resumeCutIn(3, 10, 50));     /* never below the receipt's cut-in */
    ASSERT_EQ(50u, resumeCutIn(400, 10, 50));   /* never past its cut-out */
    ASSERT_EQ(0u, resumeCutIn(0, 1, 100));      /* F4: every frame on disk: complete, nothing to restart at */
}
