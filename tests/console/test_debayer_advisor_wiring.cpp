// DEBAYER-ADVISOR-1: wiring test. BatchRunner.cpp and main.cpp need the GUI build (not linked into console_tests), so this
// reads the sources as text with comments stripped, as test_export_receipt_debayer_wiring.cpp does, and pins:
//   (1) inside BatchRunner::exportRenderedVideoFile the advisor runs once, in a try/catch(...), after the Look Assist grade
//       push and before the first cancel check, the grade and the debayer switch; receipt->setDebayer( appears there only
//       as the body of the debayerAdvisorShouldApply guard; the caller gets the unrendered verdict until the first frame
//       is written (r13, sol r7 B1); the shared debayer switch call is textually unchanged;
//   (2) BatchRunner::run prints the one DEBAYER_ADVISOR record per clip (one arg() call; not-reached for a clip that
//       failed before the advice, r13 sol r7 B3) and DEBAYER_ADVISOR_SUMMARY immediately before the rendered COMPLETE line;
//   (3) exportSingleFile (CDNG writes Bayer data and never debayers) does not reference the advisor;
//   (4) no platform/qt source other than main.cpp and MLVApp.pro names DebayerAdvisor (no GUI caller in this slice);
//       files in qmake's output folders (release, debug, obj, moc, ui, rcc, the dotted forms, and any top folder holding a
//       .qmake.stash, i.e. a shadow build) are not sources; a folder is never skipped for its name starting with "build";
//       a source file the scan cannot read is reported as unreadable:<path>, never skipped;
//   (5) main.cpp registers --debayer-advisor-apply, keeps it out of renderedOptionSet, refuses it for CDNG (exit 2) and
//       stores it in BatchContext; addBatchOptionShapes knows its shape;
//   (6) ReceiptSettings' default debayer is still AMaZE, and BatchContext's apply default is false.
#include "../common/minitest.h"
#include "../common/repo_paths.h"

#include "../../src/batch/BatchContext.h"

#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QFileInfo>
#include <QRegularExpression>
#include <QString>
#include <QStringList>
#include <QTemporaryDir>
#include <QTextStream>

namespace
{

QString readRepoFile(const QString & relativePath)
{
    const QString path = repo_file_path(relativePath);
    if (path.isEmpty()) return QString();
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly | QIODevice::Text)) return QString();
    QTextStream stream(&file);
    return stream.readAll();
}

// Backslash-continued lines are spliced first, as the preprocessor does, so a "// ... \" comment swallows its next line.
QString stripComments(QString text)
{
    text.remove(QRegularExpression(QStringLiteral("\\\\[ \\t]*\\n")));
    text.remove(QRegularExpression(QStringLiteral("/\\*.*?\\*/"), QRegularExpression::DotMatchesEverythingOption));
    text.remove(QRegularExpression(QStringLiteral("//[^\\n]*")));
    return text;
}

QString collapseSpaces(QString text)
{
    return text.remove(QRegularExpression(QStringLiteral("\\s+")));
}

int countOccurrences(const QString & haystack, const QString & needle)
{
    int count = 0;
    for (int at = haystack.indexOf(needle); at >= 0; at = haystack.indexOf(needle, at + needle.length())) ++count;
    return count;
}

QString batchRunnerSource()
{
    return stripComments(readRepoFile(QStringLiteral("src/batch/BatchRunner.cpp")));
}

// From signature to the next closing brace at column 0.
QString functionAt(const QString & source, const QString & signature)
{
    const int at = source.indexOf(signature);
    if (at < 0) return QString();
    const int end = source.indexOf(QStringLiteral("\n}"), at);
    return end < 0 ? QString() : source.mid(at, end - at + 2);
}

QString renderedBody() { return functionAt(batchRunnerSource(), QStringLiteral("int BatchRunner::exportRenderedVideoFile(")); }
QString runBody() { return functionAt(batchRunnerSource(), QStringLiteral("int BatchRunner::run(const QString &inputPath, const QString &outputPath)")); }
QString cdngBody() { return functionAt(batchRunnerSource(), QStringLiteral("ProcessResult BatchRunner::exportSingleFile(")); }

const QString kGuard = QStringLiteral(
    "if(debayeradvisor::debayerAdvisorShouldApply(verdict,BatchContext::debayerAdvisorApply()))"
    "receipt->setDebayer(verdict.recommended);");

// The rendered body's advisor wiring, collapsed: the advice in a try, an error verdict in its catch, the guarded
// setter, then the one-arg() log line.
bool advisorIsWired(const QString & body)
{
    const QString c = collapseSpaces(body);
    const QString openCurv = QStringLiteral(
        "if(adviceOut)*adviceOut=debayerAdvisorNotReachedVerdict("
        "receipt->debayer(),BatchContext::debayerAdvisorApply(),mlvObject);");
    const int openAt = c.indexOf(openCurv);
    const int cutAt = c.indexOf(QStringLiteral("uint32_tcutIn=receipt->cutIn();"));
    if (countOccurrences(c, openCurv) != 1 || openAt < 0 || cutAt < openAt) return false;
    const QString block = QStringLiteral(
        "debayeradvisor::Verdictverdict;"
        "try{verdict=adviseClipDebayer(mlvObject,receipt->debayer(),cutIn,cutOut,BatchContext::debayerAdvisorApply());}"
        "catch(...){verdict=debayerAdvisorErrorVerdict(receipt->debayer(),BatchContext::debayerAdvisorApply(),mlvObject);}")
        + kGuard
        + QStringLiteral("if(adviceOut)*adviceOut=debayeradvisor::debayerAdvisorUnrendered(verdict);");
    if (countOccurrences(c, block) != 1) return false;
    // r13 (sol r7 B1): the verdict itself (applied=1 when the pick was applied) is handed back only once the first frame
    // was written to the encoder, inside the frame loop, after the write check.
    const QString commit = QStringLiteral("framesWritten++;if(framesWritten==1&&adviceOut)*adviceOut=verdict;");
    if (countOccurrences(c, commit) != 1) return false;
    if (countOccurrences(c, QStringLiteral("*adviceOut=")) != 3) return false;
    const int loop = c.indexOf(QStringLiteral("for(uint32_tframeIndex=cutIn-1;frameIndex<cutOut;frameIndex++)"));
    const int written = c.indexOf(QStringLiteral("if(!written){writeFailed=true;break;}"), loop);
    if (loop < 0 || written < loop || c.indexOf(commit) < written) return false;
    // The export prints no per-clip record itself: BatchRunner::run does, once per clip.
    if (c.contains(QStringLiteral("[BATCH]DEBAYER_ADVISOR%1"))) return false;
    const int at = c.indexOf(block);
    const int push = c.indexOf(QStringLiteral("ReceiptApplier::applyLookAssistGradeToProcessing("));
    const int cancel = c.indexOf(QStringLiteral("BatchRenderCancelScope::cancelled()"), push);
    const int grade = c.indexOf(QStringLiteral("ReceiptGradeApplier::applyGrade("));
    const int debayer = c.indexOf(QStringLiteral("ReceiptGradeApplier::applyDebayer(receipt,mlvObject);"));
    // The block follows the closing brace of the verdict-guarded grade push, at the body's top level.
    const QString before = c.mid(push, at - push);
    return push >= 0 && at > push && cancel > at && grade > cancel && debayer > grade
        && before.endsWith(QStringLiteral("));}"))
        && countOccurrences(before, QStringLiteral("{")) + 1 == countOccurrences(before, QStringLiteral("}"));
}

} // namespace

// ---- (1) the rendered export --------------------------------------------------------------------------------------

TEST(DebayerAdvisorWiring, TheRenderedExportRunsTheAdvisorOnceBeforeTheGradeAndTheSwitch)
{
    const QString body = renderedBody();
    ASSERT_FALSE(body.isEmpty());
    ASSERT_TRUE(advisorIsWired(body));
    ASSERT_EQ(1, countOccurrences(body, QStringLiteral("adviseClipDebayer(")));
    // The shared switch call is textually unchanged (test_export_receipt_debayer_wiring.cpp reads the switch through it).
    ASSERT_EQ(1, countOccurrences(body, QStringLiteral("ReceiptGradeApplier::applyDebayer( receipt, mlvObject );")));
    // Mutations: an unguarded setter, a guard on another flag, a dropped catch, a chained arg().
    QString unguarded = body;
    unguarded.replace(QStringLiteral("receipt->setDebayer( verdict.recommended );"),
                      QStringLiteral("; receipt->setDebayer( verdict.recommended );"));
    ASSERT_FALSE(advisorIsWired(unguarded));
    QString otherFlag = body;
    otherFlag.replace(QStringLiteral("debayerAdvisorShouldApply( verdict, BatchContext::debayerAdvisorApply() )"),
                      QStringLiteral("debayerAdvisorShouldApply( verdict, true )"));
    ASSERT_FALSE(advisorIsWired(otherFlag));
    // r13 (sol r7 B1) mutations: the applied verdict handed back before any frame is rendered (the r7 shape), and the
    // commit point dropped from the frame loop.
    QString early = body;
    early.replace(QStringLiteral("*adviceOut = debayeradvisor::debayerAdvisorUnrendered( verdict );"),
                  QStringLiteral("*adviceOut = verdict;"));
    ASSERT_FALSE(early == body);
    ASSERT_FALSE(advisorIsWired(early));
    QString noCommit = body;
    noCommit.replace(QStringLiteral("if( framesWritten == 1 && adviceOut ) *adviceOut = verdict;"), QString());
    ASSERT_FALSE(noCommit == body);
    ASSERT_FALSE(advisorIsWired(noCommit));
    // r15 (sol r14 B2) mutations: dropping mlvObject from the opened-clip not-reached or outer error catch loses CURV.
    QString noOpenCurv = body;
    noOpenCurv.replace(QStringLiteral("debayerAdvisorNotReachedVerdict(\n            receipt->debayer(), BatchContext::debayerAdvisorApply(), mlvObject )"),
                       QStringLiteral("debayerAdvisorNotReachedVerdict( receipt->debayer(), BatchContext::debayerAdvisorApply() )"));
    ASSERT_FALSE(noOpenCurv == body);
    ASSERT_FALSE(advisorIsWired(noOpenCurv));
    QString noCatchCurv = body;
    noCatchCurv.replace(QStringLiteral("debayerAdvisorErrorVerdict( receipt->debayer(), BatchContext::debayerAdvisorApply(), mlvObject )"),
                        QStringLiteral("debayerAdvisorErrorVerdict( receipt->debayer(), BatchContext::debayerAdvisorApply() )"));
    ASSERT_FALSE(noCatchCurv == body);
    ASSERT_FALSE(advisorIsWired(noCatchCurv));
}

// r13 (sol r7 B3): BatchRunner::run prints the one per-clip record, from a verdict that starts as not-reached, so a clip
// that fails before the advice (job setup, preflight, ffmpeg not found, an exporter exit before the advice) gets it too.
// The record fills its values in ONE arg() call (adversary 4c5834af A1); it is printed after the export returns and before
// the counts, and before each plain single-clip return 2.
TEST(DebayerAdvisorWiring, RunPrintsOneRecordPerClipIncludingEarlyFailures)
{
    const QString c = collapseSpaces(runBody());
    ASSERT_FALSE(c.isEmpty());
    const QString init = QStringLiteral(
        "debayeradvisor::Verdictadvice=debayerAdvisorNotReachedVerdict(clipReceipt.debayer(),BatchContext::debayerAdvisorApply());");
    const QString record = QStringLiteral(
        "constautologAdvice=[&](){BatchProgressJson::setCurrentClip(baseName);"
        "BatchLogger::out(QStringLiteral(\"[BATCH]DEBAYER_ADVISOR%1%2\\n\")"
        ".arg(baseName,debayeradvisor::debayerAdvisorLogFields(advice)));};");
    ASSERT_EQ(1, countOccurrences(c, init));
    ASSERT_EQ(1, countOccurrences(c, record));
    ASSERT_EQ(1, countOccurrences(c, QStringLiteral("[BATCH]DEBAYER_ADVISOR%1")));
    ASSERT_TRUE(c.indexOf(init) < c.indexOf(record));
    // r15 (sol r14 B1): plain single-clip preflight and missing-ffmpeg refusals set clipExit = 2 without returning
    // early, so they flow through logAdvice(), advisorNotAnalysed++, and DEBAYER_ADVISOR_SUMMARY (still no FAIL line).
    ASSERT_EQ(0, countOccurrences(c, QStringLiteral("if(!reportEachClip)")));
    const int renderedStart = c.indexOf(QStringLiteral("if(renderedVideoRequested){"));
    const int summaryStart = c.indexOf(QStringLiteral("[BATCH]DEBAYER_ADVISOR_SUMMARY"));
    ASSERT_TRUE(renderedStart >= 0 && summaryStart > renderedStart);
    const QString renderedLoop = c.mid(renderedStart, summaryStart - renderedStart);
    ASSERT_EQ(0, countOccurrences(renderedLoop, QStringLiteral("return2;")));
    // After the export, before the counts.
    const int exportAt = c.indexOf(QStringLiteral("clipExit=BatchRunner::exportRenderedVideoFile("));
    const int logAt = c.indexOf(QStringLiteral("logAdvice();if(advice.status==debayeradvisor::Status::Ok)"));
    ASSERT_TRUE(exportAt >= 0 && logAt > exportAt);
    // Mutation: a chained arg() is not the pinned record.
    QString chained = runBody();
    chained.replace(QStringLiteral(".arg( baseName, debayeradvisor::debayerAdvisorLogFields( advice ) )"),
                    QStringLiteral(".arg( baseName ).arg( debayeradvisor::debayerAdvisorLogFields( advice ) )"));
    ASSERT_FALSE(chained == runBody());
    ASSERT_EQ(0, countOccurrences(collapseSpaces(chained), record));
}

TEST(DebayerAdvisorWiring, ReceiptSetDebayerIsOnlyTheGuardedApply)
{
    const QString body = collapseSpaces(renderedBody());
    ASSERT_FALSE(body.isEmpty());
    ASSERT_EQ(1, countOccurrences(body, QStringLiteral("receipt->setDebayer(")));
    ASSERT_EQ(1, countOccurrences(body, kGuard));
    ASSERT_EQ(0, countOccurrences(body, QStringLiteral("setDebayer(verdict.recommended);}")));
}

// ---- (2) the summary ----------------------------------------------------------------------------------------------

TEST(DebayerAdvisorWiring, TheSummaryPrecedesTheRenderedCompleteLine)
{
    const QString c = collapseSpaces(runBody());
    ASSERT_FALSE(c.isEmpty());
    const QString summary = QStringLiteral(
        "BatchLogger::out(QStringLiteral(\"[BATCH]DEBAYER_ADVISOR_SUMMARYanalysed=%1mismatched=%2applied=%3"
        "not_analysed=%4rules=%5\\n\").arg(QString::number(advisorAnalysed),QString::number(advisorMismatched),"
        "QString::number(advisorApplied),QString::number(advisorNotAnalysed),debayerAdvisorShippedRulesId()));");
    ASSERT_EQ(1, countOccurrences(c, summary));
    const QString complete = QStringLiteral("BatchLogger::out(QStringLiteral(\"[BATCH]COMPLETEfiles=");
    const int summaryAt = c.indexOf(summary);
    const int firstComplete = c.indexOf(complete);
    ASSERT_TRUE(summaryAt >= 0 && firstComplete > summaryAt);
    // Immediately before: nothing sits between them.
    const QString between = c.mid(summaryAt + summary.size(), firstComplete - summaryAt - summary.size());
    ASSERT_EQ(std::string(""), between.toStdString());
    // The export hands its verdict back to the count.
    ASSERT_TRUE(c.contains(QStringLiteral("clipExit=BatchRunner::exportRenderedVideoFile(mlvPath,&clipReceipt,basePlan,renderSettings,&advice);")));
}

// ---- (3) CDNG ----------------------------------------------------------------------------------------------------

TEST(DebayerAdvisorWiring, TheCdngExportDoesNotReferenceTheAdvisor)
{
    const QString body = cdngBody();
    ASSERT_FALSE(body.isEmpty());
    ASSERT_FALSE(body.contains(QStringLiteral("debayeradvisor"), Qt::CaseInsensitive));
    ASSERT_FALSE(body.contains(QStringLiteral("DebayerAdvisor")));
    ASSERT_FALSE(body.contains(QStringLiteral("adviseClipDebayer")));
    ASSERT_FALSE(body.contains(QStringLiteral("setDebayer(")));
}

// ---- (4) no GUI caller ----------------------------------------------------------------------------------------------

// True for a path (relative to root) inside a folder that holds build output, not sources.
static bool isBuildOutputPath(const QString & root, const QString & rel)
{
    if (!rel.contains(QLatin1Char('/'))) return false;
    const QString topName = rel.section(QLatin1Char('/'), 0, 0);
    // Build output holds generated files, not sources: qmake's release / debug folders and the OBJECTS_DIR / MOC_DIR /
    // UI_DIR / RCC_DIR folders MLVApp.pro sets (obj, moc, ui, rcc on Windows; .obj, .moc, .ui, .rcc elsewhere).
    // .gitignore lists the same folders, and no tracked file lives in any of them.
    static const QStringList outputFolders{ QStringLiteral("release"), QStringLiteral("debug"), QStringLiteral("obj"),
                                            QStringLiteral("moc"),     QStringLiteral("ui"),    QStringLiteral("rcc"),
                                            QStringLiteral(".obj"),    QStringLiteral(".moc"),  QStringLiteral(".ui"),
                                            QStringLiteral(".rcc") };
    if (outputFolders.contains(topName.toLower())) return true;
    // A shadow build (build-*) is known by the .qmake.stash qmake writes at its top, never by its name: a source folder
    // whose name starts with "build" is still read. No tracked .qmake.stash exists under platform/qt.
    return QFileInfo::exists(root + QLatin1Char('/') + topName + QStringLiteral("/.qmake.stash"));
}

// Reads a whole source file; false when it cannot be opened. The scan below takes it as a seam so a test can make one
// file unreadable without an OS-specific file lock.
using SourceReader = bool (*)(const QString & path, QByteArray * text);
static bool readWholeSource(const QString & path, QByteArray * text)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) return false;
    *text = file.readAll();
    return true;
}

// The sorted paths (relative to root) of the source files under root that name DebayerAdvisor, plus unreadable:<path>
// for each source file that could not be read; *scanned counts the source files tried.
static QStringList sourcesNamingTheAdvisor(const QString & root, int * scanned, SourceReader read = readWholeSource)
{
    const QStringList suffixes{ QStringLiteral("cpp"), QStringLiteral("h"), QStringLiteral("hpp"), QStringLiteral("c"),
                                QStringLiteral("mm"), QStringLiteral("ui"), QStringLiteral("pro"), QStringLiteral("pri"),
                                QStringLiteral("qrc") };
    QStringList naming;
    QDirIterator it(root, QDir::Files, QDirIterator::Subdirectories);
    while (it.hasNext()) {
        const QString path = it.next();
        const QString rel = QDir(root).relativeFilePath(path);
        if (isBuildOutputPath(root, rel)) continue;
        if (!suffixes.contains(QFileInfo(path).suffix().toLower())) continue;
        ++*scanned;
        QByteArray text;
        if (!read(path, &text)) {
            // Never a silent skip: a caller in a file the scan could not read would go unreported.
            naming << QStringLiteral("unreadable:") + rel;
            continue;
        }
        if (QString::fromUtf8(text).contains(QStringLiteral("DebayerAdvisor"), Qt::CaseInsensitive))
            naming << rel;
    }
    naming.sort();
    return naming;
}

TEST(DebayerAdvisorWiring, NoPlatformQtSourceButMainAndTheProjectNamesTheAdvisor)
{
    const QString root = repo_file_path(QStringLiteral("platform/qt"));
    ASSERT_FALSE(root.isEmpty());
    int scanned = 0;
    const QStringList naming = sourcesNamingTheAdvisor(root, &scanned);
    ASSERT_TRUE(scanned > 50);
    ASSERT_EQ(std::string("MLVApp.pro,main.cpp"), naming.join(QLatin1Char(',')).toStdString());
}

// r5: a local MLVApp build leaves rcc/qrc_DebayerAdvisor.cpp under platform/qt (RCC_DIR), and the scan above reported it
// as a GUI caller, so the wiring test failed on any tree where MLVApp had been built. A generated file in any qmake
// output folder MLVApp.pro sets (OBJECTS_DIR / MOC_DIR / UI_DIR / RCC_DIR: obj, moc, ui, rcc on Windows and .obj, .moc,
// .ui, .rcc elsewhere; .gitignore lists the same folders) is never a caller. Control: a real caller in a source
// subfolder is still reported.
TEST(DebayerAdvisorWiring, TheGuiCallerScanSkipsEveryQmakeOutputFolder)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString root = dir.path();
    const QByteArray names("// DebayerAdvisor\n");
    const auto plant = [&root](const QString & rel, const QByteArray & text) -> bool {
        const QString path = root + QLatin1Char('/') + rel;
        if (!QDir().mkpath(QFileInfo(path).absolutePath())) return false;
        QFile file(path);
        if (!file.open(QIODevice::WriteOnly)) return false;
        return file.write(text) == text.size();
    };
    ASSERT_TRUE(plant(QStringLiteral("main.cpp"), names));
    ASSERT_TRUE(plant(QStringLiteral("MLVApp.pro"), names));
    ASSERT_TRUE(plant(QStringLiteral("dialogs/Caller.cpp"), names));
    ASSERT_TRUE(plant(QStringLiteral("MainWindow.cpp"), QByteArray("int unrelated;\n")));
    const QStringList generated{
        QStringLiteral("rcc/qrc_DebayerAdvisor.cpp"), QStringLiteral("moc/moc_Caller.cpp"),
        QStringLiteral("ui/ui_Caller.h"),             QStringLiteral("obj/DebayerAdvisor.c"),
        QStringLiteral(".rcc/qrc_DebayerAdvisor.cpp"), QStringLiteral(".moc/moc_Caller.cpp"),
        QStringLiteral(".ui/ui_Caller.h"),             QStringLiteral(".obj/DebayerAdvisor.c"),
        QStringLiteral("release/qrc_DebayerAdvisor.cpp"), QStringLiteral("debug/moc_Caller.cpp"),
        QStringLiteral("build-x/qrc_DebayerAdvisor.cpp") };
    for (const QString & rel : generated) ASSERT_TRUE(plant(rel, names));
    // build-x is a qmake shadow build: qmake writes .qmake.stash at the top of every build folder it configures.
    ASSERT_TRUE(plant(QStringLiteral("build-x/.qmake.stash"), QByteArray("QMAKE_CXX.COMPILER_MACROS =\n")));
    int scanned = 0;
    const QStringList naming = sourcesNamingTheAdvisor(root, &scanned);
    ASSERT_EQ(std::string("MLVApp.pro,dialogs/Caller.cpp,main.cpp"), naming.join(QLatin1Char(',')).toStdString());
}

// r6 (adversary A1, pass 2 on eed6e634): every top-level folder whose name started with "build" was skipped as build
// output, so a source folder such as buildExtras/ (or build-tools/), listed in MLVApp.pro SOURCES, could hold a caller
// the scan never read. A shadow build is known by the .qmake.stash qmake writes at its top, not by its name. Control:
// a build-* folder that does hold a .qmake.stash is still skipped.
TEST(DebayerAdvisorWiring, TheGuiCallerScanReadsASourceFolderWhoseNameStartsWithBuild)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString root = dir.path();
    const QByteArray names("// DebayerAdvisor\n");
    const auto plant = [&root](const QString & rel, const QByteArray & text) -> bool {
        const QString path = root + QLatin1Char('/') + rel;
        if (!QDir().mkpath(QFileInfo(path).absolutePath())) return false;
        QFile file(path);
        if (!file.open(QIODevice::WriteOnly)) return false;
        return file.write(text) == text.size();
    };
    ASSERT_TRUE(plant(QStringLiteral("main.cpp"), names));
    ASSERT_TRUE(plant(QStringLiteral("MLVApp.pro"), names));
    ASSERT_TRUE(plant(QStringLiteral("buildExtras/Caller.cpp"), names));
    ASSERT_TRUE(plant(QStringLiteral("build-tools/Helper.cpp"), names));
    ASSERT_TRUE(plant(QStringLiteral("build-x/.qmake.stash"), QByteArray("QMAKE_CXX.COMPILER_MACROS =\n")));
    ASSERT_TRUE(plant(QStringLiteral("build-x/release/qrc_DebayerAdvisor.cpp"), names));
    int scanned = 0;
    const QStringList naming = sourcesNamingTheAdvisor(root, &scanned);
    ASSERT_EQ(std::string("MLVApp.pro,build-tools/Helper.cpp,buildExtras/Caller.cpp,main.cpp"),
              naming.join(QLatin1Char(',')).toStdString());
}

// r6 (adversary A2): a source file the scan cannot open (another process holding it with a sharing mode that denies
// reads) was counted as scanned and then skipped, so a real caller in it went unreported and the no-caller test could
// pass. An unreadable source is reported as unreadable:<path>, which no expected list contains. Control: the readable
// files around it are still reported as before.
static bool readAllButTheDialogCaller(const QString & path, QByteArray * text)
{
    if (path.endsWith(QStringLiteral("/dialogs/Caller.cpp"))) return false;
    return readWholeSource(path, text);
}

TEST(DebayerAdvisorWiring, TheGuiCallerScanReportsASourceItCannotRead)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString root = dir.path();
    const QByteArray names("// DebayerAdvisor\n");
    const auto plant = [&root](const QString & rel, const QByteArray & text) -> bool {
        const QString path = root + QLatin1Char('/') + rel;
        if (!QDir().mkpath(QFileInfo(path).absolutePath())) return false;
        QFile file(path);
        if (!file.open(QIODevice::WriteOnly)) return false;
        return file.write(text) == text.size();
    };
    ASSERT_TRUE(plant(QStringLiteral("main.cpp"), names));
    ASSERT_TRUE(plant(QStringLiteral("MLVApp.pro"), names));
    ASSERT_TRUE(plant(QStringLiteral("dialogs/Caller.cpp"), names));
    ASSERT_TRUE(plant(QStringLiteral("MainWindow.cpp"), QByteArray("int unrelated;\n")));
    int scanned = 0;
    const QStringList naming = sourcesNamingTheAdvisor(root, &scanned, readAllButTheDialogCaller);
    ASSERT_EQ(4, scanned);
    ASSERT_EQ(std::string("MLVApp.pro,main.cpp,unreadable:dialogs/Caller.cpp"), naming.join(QLatin1Char(',')).toStdString());
}

// ---- (5) the CLI ----------------------------------------------------------------------------------------------------

TEST(DebayerAdvisorWiring, TheApplyFlagIsRegisteredRefusedForCdngAndStored)
{
    const QString main = stripComments(readRepoFile(QStringLiteral("platform/qt/main.cpp")));
    ASSERT_FALSE(main.isEmpty());
    const QString run = functionAt(main, QStringLiteral("static int runBatch("));
    ASSERT_FALSE(run.isEmpty());
    ASSERT_TRUE(run.contains(QStringLiteral(
        "QCommandLineOption debayerAdvisorApplyOpt(\n"
        "        QStringLiteral(\"debayer-advisor-apply\"),\n"
        "        QStringLiteral(\"Rendered export only: render with the debayer advisor's recommendation when it is medium "
        "or high confidence and differs from the receipt's debayer. Default: the receipt's debayer.\"));\n"
        "    parser.addOption(debayerAdvisorApplyOpt);")));
    // Not a rendered option: it must not switch a cdng run to rendered.
    const int setAt = run.indexOf(QStringLiteral("const bool renderedOptionSet ="));
    ASSERT_TRUE(setAt >= 0);
    const QString renderedSet = run.mid(setAt, run.indexOf(QLatin1Char(';'), setAt) - setAt);
    ASSERT_FALSE(renderedSet.contains(QStringLiteral("debayerAdvisor"), Qt::CaseInsensitive));
    // A CDNG run refuses it with a usage error (exit 2), after the format is resolved.
    const QString c = collapseSpaces(run);
    const QString refusal = QStringLiteral(
        "if(debayerAdvisorApply&&exportFormat==BatchExportFormat::Cdng){BatchLogger::err(QStringLiteral(\"[BATCH]ERROR:");
    ASSERT_EQ(1, countOccurrences(c, refusal));
    const int refusalAt = c.indexOf(refusal);
    const QString refusalBody = c.mid(refusalAt, c.indexOf(QStringLiteral("return2;}"), refusalAt) - refusalAt);
    ASSERT_TRUE(refusalBody.contains(QStringLiteral("BatchLogger::err(parser.helpText()+QStringLiteral(\"\\n\"));BatchLogger::shutdown();")));
    ASSERT_TRUE(c.indexOf(QStringLiteral("constBatchExportFormatexportFormat=")) < refusalAt);
    ASSERT_TRUE(c.contains(QStringLiteral("constbooldebayerAdvisorApply=parser.isSet(debayerAdvisorApplyOpt);")));
    // Stored beside the other setters, before the run.
    const int setter = c.indexOf(QStringLiteral("BatchContext::setDebayerAdvisorApply(debayerAdvisorApply);"));
    const int lastSetter = c.indexOf(QStringLiteral("BatchContext::setRenderedVideoFfmpegExecutable(renderedFfmpegExecutable);"));
    const int runAt = c.indexOf(QStringLiteral("BatchRunner::run(inputPath,outputPath);"));
    ASSERT_TRUE(refusalAt < lastSetter && lastSetter < setter && setter < runAt);
    // The option-shape list the job expansion and --progress-json detection parse with knows it (no value).
    const QString shapes = collapseSpaces(functionAt(batchRunnerSource(), QStringLiteral("void BatchRunner::addBatchOptionShapes(")));
    ASSERT_TRUE(shapes.contains(QStringLiteral("parser->addOption(QCommandLineOption(QStringLiteral(\"debayer-advisor-apply\"),none));")));
}

// ---- (5b) the CURV domain (r4 G1) -----------------------------------------------------------------------------------

// The adapter marks a CURV clip (a non-null linearise_lut, video_mlv.c: every sample is mapped through it after the unpack)
// so the core caps the verdict at Low (reason=curv-domain) and never applies it. Pinned as text because the adapter needs
// the mlv object; the pipeline fixture test drives the same line on a real object.
TEST(DebayerAdvisorWiring, TheAdapterMarksACurvClipFromItsLineariseTable)
{
    const QString clip = collapseSpaces(stripComments(readRepoFile(QStringLiteral("src/batch/DebayerAdvisorClip.cpp"))));
    ASSERT_FALSE(clip.isEmpty());
    const QString facts = clip.mid(clip.indexOf(QStringLiteral("ClipFactsclipFacts(")));
    ASSERT_EQ(1, countOccurrences(clip, QStringLiteral("facts.curvDomain=mlvObject->linearise_lut!=nullptr;")));
    // Set after the null-object return, so it reads a live object.
    ASSERT_TRUE(facts.indexOf(QStringLiteral("if(!mlvObject)returnfacts;"))
                < facts.indexOf(QStringLiteral("facts.curvDomain=mlvObject->linearise_lut!=nullptr;")));
    // r13 (sol r7 B2 sibling): any throw out of the core is an error verdict built from the clip's facts (so a CURV clip
    // keeps reason=curv-domain), never the runner's fact-less catch.
    ASSERT_EQ(1, countOccurrences(clip, QStringLiteral(
        "try{returnadviseDebayer(facts,provider,shipped.rules,applyRequested);}"
        "catch(...){returndebayerAdvisorStatusVerdict(Status::Error,facts,shipped.rules.id,applyRequested);}")));
}

// ---- (6) defaults ---------------------------------------------------------------------------------------------------

TEST(DebayerAdvisorWiring, TheDefaultsAreUnchanged)
{
    const QString receipt = stripComments(readRepoFile(QStringLiteral("platform/qt/ReceiptSettings.cpp")));
    ASSERT_EQ(1, countOccurrences(receipt, QStringLiteral("m_debayer = AMaZE;")));
    const QString context = stripComments(readRepoFile(QStringLiteral("src/batch/BatchContext.cpp")));
    ASSERT_EQ(1, countOccurrences(context, QStringLiteral("bool BatchContext::s_debayerAdvisorApply = false;")));
    ASSERT_FALSE(BatchContext::debayerAdvisorApply());
    BatchContext::setDebayerAdvisorApply(true);
    ASSERT_TRUE(BatchContext::debayerAdvisorApply());
    BatchContext::setDebayerAdvisorApply(false);
    ASSERT_FALSE(BatchContext::debayerAdvisorApply());
}
