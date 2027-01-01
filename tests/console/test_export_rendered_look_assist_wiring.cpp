// EXPORT-PRORES-LOOK-ASSIST-1: wiring test. A rendered (ProRes / ffmpeg) batch export must run headless Look Assist the
// way the CDNG export does, and must then push the grade Look Assist wrote into the receipt into the processing object:
// Look Assist itself pushes only white balance and raw levels, and a rendered frame shows only processing-object state
// (CDNG carries only exposure, levels and white balance, as DNG metadata). BatchRunner.cpp needs
// the GUI build (not linked into console_tests), so this reads the source as text, with comments stripped, as
// test_export_receipt_debayer_wiring.cpp does. One TEST per check, so reverting one piece turns exactly that test red:
//   (1) exportRenderedVideoFile calls ReceiptApplier::applyHeadlessLookAssist( exactly once;
//   (2) after ReceiptApplier::applyToMlv( and before the debayer switch and getMlvProcessedFrame16(;
//   (3) with lookAssistAnalysisFrameIndex( cutIn, cutIn ) in its argument list (the clip-wide anchor CDNG analyses; a
//       constant anchor does not pass, adversary A8 on 76653777);
//   (4) applyLookAssistGradeToProcessing( follows it, before getMlvProcessedFrame16(;
//   (5) exportSingleFile (CDNG) is unchanged: one applyHeadlessLookAssist( with
//       lookAssistAnalysisFrameIndex( cutIn, effectiveCutIn ) and no applyLookAssistGradeToProcessing(.
#include "../common/minitest.h"
#include "../common/repo_paths.h"

#include <QFile>
#include <QRegularExpression>
#include <QString>
#include <QStringList>
#include <QTextStream>

#include <cstdio>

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

int countOccurrences(const QString & haystack, const QString & needle)
{
    int count = 0;
    int from = 0;
    while (true) {
        const int at = haystack.indexOf(needle, from);
        if (at < 0) break;
        ++count;
        from = at + needle.length();
    }
    return count;
}

// The white space the C++ standard allows inside a directive and the compiler drops between a backslash and its line end: space, tab,
// vertical tab, form feed. Not `\v`, which PCRE reads as any line break as well.
const QString kLineSpaces = QStringLiteral("[ \\t\\x0B\\x0C]*");

// Backslash-continued lines are spliced first, as the preprocessor does, so a "// ... \" comment swallows its next line.
QString stripComments(QString text)
{
    text.remove(QRegularExpression(QStringLiteral("\\\\") + kLineSpaces + QStringLiteral("\\n")));
    text.remove(QRegularExpression(QStringLiteral("/\\*.*?\\*/"), QRegularExpression::DotMatchesEverythingOption));
    text.remove(QRegularExpression(QStringLiteral("//[^\\n]*")));
    return text;
}

// From signature up to nextSignature, or to the end of the file when nextSignature is empty. Empty when not found.
QString functionBody(const QString & source, const QString & signature, const QString & nextSignature)
{
    const int at = source.indexOf(signature);
    if (at < 0) return QString();
    if (nextSignature.isEmpty()) return source.mid(at);
    const int next = source.indexOf(nextSignature, at);
    if (next <= at) return QString();
    return source.mid(at, next - at);
}

QString batchRunnerSource()
{
    return stripComments(readRepoFile(QStringLiteral("src/batch/BatchRunner.cpp")));
}

QString renderedBody()
{
    return functionBody(batchRunnerSource(),
        QStringLiteral("int BatchRunner::exportRenderedVideoFile("),
        QStringLiteral("int BatchRunner::run(const QString &inputPath, const QString &outputPath)"));
}

QString cdngBody()
{
    return functionBody(batchRunnerSource(),
        QStringLiteral("ProcessResult BatchRunner::exportSingleFile("),
        QString());
}

const QString kLookAssistCall = QStringLiteral("ReceiptApplier::applyHeadlessLookAssist(");
const QString kGradePush = QStringLiteral("applyLookAssistGradeToProcessing(");

// The argument list of the first call at `callAt` (the text between its opening parenthesis and the matching close).
QString callArguments(const QString & body, int callAt)
{
    const int open = body.indexOf(QLatin1Char('('), callAt);
    if (open < 0) return QString();
    int depth = 0;
    for (int i = open; i < body.length(); ++i) {
        if (body.at(i) == QLatin1Char('(')) ++depth;
        else if (body.at(i) == QLatin1Char(')') && --depth == 0) return body.mid(open + 1, i - open - 1);
    }
    return QString();
}

QString collapseSpaces(QString text)
{
    return text.remove(QRegularExpression(QStringLiteral("\\s+")));
}

} // namespace

TEST(ExportRenderedLookAssistWiring, ForcedHqNeedsFreshReconstructionBeforeEachPipeWrite)
{
    const QString body = collapseSpaces(renderedBody());
    const int request = body.indexOf(QStringLiteral("requireForcedHq=receipt->dualIso()==DISO_20BIT&&receipt->dualIsoForced()==DISO_FORCED&&!receiptHasUsableDetectedDualIsoPair(mlvObject);"));
    const int forceEqual = body.indexOf(QStringLiteral("if(requireForcedHq&&llrpGetDualIsoValidity(mlvObject)==DISO_VALID){llrpSetDualIsoValidity(mlvObject,1);}"));
    const int apply = body.indexOf(QStringLiteral("ReceiptApplier::applyToMlv("));
    const int prepare = body.indexOf(QStringLiteral("if(requireForcedHq&&!receiptPrepareForcedHqRender("));
    const int look = body.indexOf(kLookAssistCall);
    const int loop = body.indexOf(QStringLiteral("for(uint32_tframeIndex=cutIn-1;"));
    const int reset = body.indexOf(QStringLiteral("if(requireForcedHq)llrpResetLastRunTimingForCurrentThread();"));
    const int render = body.indexOf(QStringLiteral("getMlvProcessedFrame16("));
    const int check = body.indexOf(QStringLiteral("constForcedHqFrameActionaction=receiptClassifyForcedHqFrameOutcome(dualIsoOutcome,frameBad);"));
    const int warnFlag = body.indexOf(QStringLiteral("if(action==FORCED_HQ_FRAME_WARN_UNREADABLE){warnUnreadableFrame=true;}"));
    const int stopCheck = body.indexOf(QStringLiteral("elseif(action==FORCED_HQ_FRAME_STOP)"));
    const int stop = body.indexOf(QStringLiteral("reconstructionFailed=true;break;"));
    const int pipe = body.indexOf(QStringLiteral("pipeline.writeAll("));
    const int writeCheck = body.indexOf(QStringLiteral("if(!written){writeFailed=true;break;}"));
    const int warnAfterWrite = body.indexOf(QStringLiteral("if(warnUnreadableFrame){BatchLogger::err(QStringLiteral(\"[BATCH]WARNING:RENDER_DUAL_ISO_UNREADABLE_FRAME"));
    // BATCH-SCALE-POOL-HOIST-1 r11: ending the encoder also collects its last output, which needs memory; that does not end the exit
    const int cancel = body.indexOf(QStringLiteral("if(cancelled||writeFailed||reconstructionFailed)failedExitStep([&](){pipeline.cancel();});"));
    ASSERT_TRUE(request >= 0 && request < forceEqual && forceEqual < apply && apply < prepare && prepare < look);
    ASSERT_TRUE(look < loop && loop < reset && reset < render && render < check);
    ASSERT_TRUE(check < warnFlag && warnFlag < stopCheck && stopCheck < stop && stop < pipe);
    ASSERT_TRUE(pipe < writeCheck && writeCheck < warnAfterWrite && warnAfterWrite < cancel);
    ASSERT_TRUE(body.contains(QStringLiteral("submitted=as-master")));
    ASSERT_FALSE(body.contains(QStringLiteral("written=as-master")));
    ASSERT_TRUE(body.contains(QStringLiteral("constintframeBad=mlvFrameIsKnownBad(mlvObject,frameIndex);")));
    ASSERT_TRUE(body.indexOf(QStringLiteral("if(reconstructionFailed){boolkept=false;constQStringremoved=removeRenderedPartial(partialPath,false,&kept);")) > cancel);
    ASSERT_FALSE(cdngBody().contains(QStringLiteral("receiptPrepareForcedHqRender(")));
}

TEST(ExportRenderedLookAssistWiring, ImplicitDefaultReceiptParseFailureFailsClosed)
{
    const QString runBody = collapseSpaces(functionBody(
        batchRunnerSource(),
        QStringLiteral("int BatchRunner::run(const QString &inputPath, const QString &outputPath)"),
        QStringLiteral("ProcessResult BatchRunner::exportSingleFile(")));
    const int autoDefault = runBody.indexOf(QStringLiteral("RECEIPTsource=auto-defaultpath="));
    ASSERT_TRUE(autoDefault >= 0);
    const QString elseBlock = runBody.mid(autoDefault, 500);
    ASSERT_TRUE(elseBlock.contains(QStringLiteral(
        "else{if(!jobRun){BatchLogger::err(QStringLiteral(\"[BATCH]ERROR:defaultreceiptfailedtoparse:%1\\n\").arg(errMsg));return5;}"
        "jobReceiptError=QStringLiteral(\"defaultreceiptfailedtoparse:%1\").arg(errMsg);receipt=ReceiptSettings();}")));
    ASSERT_FALSE(elseBlock.contains(QStringLiteral("defaultreceiptfailedtoparse:%1(usingdefaults)")));
}

TEST(ExportRenderedLookAssistWiring, StripCommentsDropsACommentedOutCall)
{
    const QString block = QStringLiteral("/* ReceiptApplier::applyHeadlessLookAssist( r, m, p, 0 ); */");
    const QString line = QStringLiteral("// ReceiptApplier::applyHeadlessLookAssist( r, m, p, 0 );\n");
    const QString spliced = QStringLiteral("// off \\\n ReceiptApplier::applyHeadlessLookAssist( r, m, p, 0 );\n");
    ASSERT_EQ(0, countOccurrences(stripComments(block), kLookAssistCall));
    ASSERT_EQ(0, countOccurrences(stripComments(line), kLookAssistCall));
    ASSERT_EQ(0, countOccurrences(stripComments(spliced), kLookAssistCall));
}

TEST(ExportRenderedLookAssistWiring, BothBodiesAreFound)
{
    ASSERT_FALSE(renderedBody().isEmpty());
    ASSERT_FALSE(cdngBody().isEmpty());
}

// (1)
TEST(ExportRenderedLookAssistWiring, RenderedExportCallsHeadlessLookAssistExactlyOnce)
{
    ASSERT_EQ(1, countOccurrences(renderedBody(), kLookAssistCall));
}

// (2)
TEST(ExportRenderedLookAssistWiring, RenderedLookAssistRunsAfterApplyToMlvAndBeforeDebayerAndRender)
{
    const QString body = renderedBody();
    const int lookAssist = body.indexOf(kLookAssistCall);
    const int applyToMlv = body.indexOf(QStringLiteral("ReceiptApplier::applyToMlv("));
    // INAPP-BATCH-SPLIT-B-RUNNER-1 r7: the rendered export picks its debayer through the shared receipt engine
    // (test_export_receipt_debayer_wiring.cpp pins the switch there).
    const int debayer = body.indexOf(QStringLiteral("ReceiptGradeApplier::applyDebayer("));
    const int render = body.indexOf(QStringLiteral("getMlvProcessedFrame16("));
    ASSERT_TRUE(lookAssist >= 0);
    ASSERT_TRUE(applyToMlv >= 0);
    ASSERT_TRUE(debayer >= 0);
    ASSERT_TRUE(render >= 0);
    ASSERT_TRUE(applyToMlv < lookAssist);
    ASSERT_TRUE(lookAssist < debayer);
    ASSERT_TRUE(lookAssist < render);
}

// (3)
TEST(ExportRenderedLookAssistWiring, RenderedLookAssistAnalysesTheClipWideAnchorFrame)
{
    const QString body = renderedBody();
    const int lookAssist = body.indexOf(kLookAssistCall);
    ASSERT_TRUE(lookAssist >= 0);
    ASSERT_TRUE(collapseSpaces(callArguments(body, lookAssist))
                    .contains(QStringLiteral("lookAssistAnalysisFrameIndex(cutIn,cutIn)")));
}

// ---- adversary A10 on 76653777: the curve setters survive a failed allocation ----------------------------------

namespace
{

QString cFunctionBody(const QString & signature)
{
    const QString source = stripComments(readRepoFile(QStringLiteral("src/processing/raw_processing.c")));
    const int at = source.indexOf(signature);
    if (at < 0) return QString();
    const int next = source.indexOf(QStringLiteral("\n}"), at);
    return next < 0 ? QString() : source.mid(at, next - at);
}

// The allocations' null check sits before the first write through either buffer.
bool checksAllocationsBeforeUse(const QString & body)
{
    const int alloc = body.indexOf(QStringLiteral("float *pYout = (float*)malloc("));
    const int check = body.indexOf(QStringLiteral("if( !pXout || !pYout )"));
    const int firstUse = body.indexOf(QStringLiteral("pXout[i] ="));
    return alloc >= 0 && check > alloc && firstUse > check;
}

} // namespace

TEST(ExportRenderedLookAssistWiring, GradationCurveSetterChecksItsAllocations)
{
    ASSERT_TRUE(checksAllocationsBeforeUse(cFunctionBody(QStringLiteral("int processingSetGCurve("))));
}

// Adversary A9 on 16d54744: the cancel scope is installed before the analysis, once.
TEST(ExportRenderedLookAssistWiring, CancelScopeCoversTheAnalysis)
{
    const QString body = renderedBody();
    const int scope = body.indexOf(QStringLiteral("BatchRenderCancelScope cancelScope;"));
    ASSERT_EQ(1, countOccurrences(body, QStringLiteral("BatchRenderCancelScope cancelScope;")));
    ASSERT_TRUE(scope >= 0);
    ASSERT_TRUE(scope < body.indexOf(kLookAssistCall));
}

// Adversary A6 on 16d54744: the spline helper turns an exception into an error return.
TEST(ExportRenderedLookAssistWiring, SplineHelperCatchesExceptions)
{
    const QString helper = stripComments(readRepoFile(QStringLiteral("src/processing/interpolation/spline_helper.cpp")));
    const int body = helper.indexOf(QStringLiteral("int spline1dccc("));
    const int tryAt = helper.indexOf(QStringLiteral("try"), body);
    const int setPoints = helper.indexOf(QStringLiteral("s.set_points("), body);
    const int catchAt = helper.indexOf(QStringLiteral("catch( ... )"), body);
    ASSERT_TRUE(body >= 0 && tryAt > body && setPoints > tryAt && catchAt > setPoints);
}

// Adversary A1 / A3 on 16d54744: the raw analysis thumbnail is zeroed before any allocation can fail, and the debayer
// buffer starts zeroed.
TEST(ExportRenderedLookAssistWiring, RawAnalysisThumbnailStartsBlack)
{
    const QString source = stripComments(readRepoFile(QStringLiteral("src/mlv/video_mlv_misc.c")));
    const int fn = source.indexOf(QStringLiteral("void get_area_average_downscale_raw_thumnail("));
    ASSERT_TRUE(fn >= 0);
    const int end = source.indexOf(QStringLiteral("\n}"), fn);
    const QString body = source.mid(fn, end - fn);
    const int zero = body.indexOf(QStringLiteral("memset(out_buffer, 0,"));
    const int firstAlloc = body.indexOf(QStringLiteral("malloc("));
    ASSERT_TRUE(zero >= 0 && firstAlloc > zero);
    ASSERT_TRUE(body.contains(QStringLiteral("uint16_t *debayered_raw_frame = (uint16_t *) calloc(")));
}

TEST(ExportRenderedLookAssistWiring, HueVsCurveSetterChecksItsAllocations)
{
    ASSERT_TRUE(checksAllocationsBeforeUse(cFunctionBody(QStringLiteral("void processingSetHueVsCurves("))));
}

// (4)
TEST(ExportRenderedLookAssistWiring, RenderedGradeIsPushedToProcessingBeforeTheRender)
{
    const QString body = renderedBody();
    const int lookAssist = body.indexOf(kLookAssistCall);
    const int grade = body.indexOf(kGradePush);
    const int render = body.indexOf(QStringLiteral("getMlvProcessedFrame16("));
    ASSERT_TRUE(lookAssist >= 0);
    ASSERT_TRUE(grade >= 0);
    ASSERT_TRUE(render >= 0);
    ASSERT_TRUE(lookAssist < grade);
    ASSERT_TRUE(grade < render);
}

// ---- r2 hardening (sol r1 / opus key3 r1 on ed129ee1): a dead branch or a zeroed anchor does not pass -------------

namespace
{

// Index just past the ')' closing the call at callAt; -1 when unbalanced.
int callEnd(const QString & body, int callAt)
{
    const int open = body.indexOf(QLatin1Char('('), callAt);
    if (open < 0) return -1;
    int depth = 0;
    for (int i = open; i < body.length(); ++i) {
        if (body.at(i) == QLatin1Char('(')) ++depth;
        else if (body.at(i) == QLatin1Char(')') && --depth == 0) return i + 1;
    }
    return -1;
}

// r3 (r2 advisory A11 on 40efaff7): the statement at `pos` runs whenever the function body runs: it sits at the body's
// own brace depth, and the previous non-space character ends a statement or a block (';', '{', '}'), so neither an
// enclosing block nor an un-braced if (...) / else prefix guards it. The body starts at its first '{'.
bool atTopLevelStatement(const QString & body, int pos)
{
    const int open = body.indexOf(QLatin1Char('{'));
    if (open < 0 || pos <= open) return false;
    int depth = 0;
    for (int i = open; i < pos; ++i) {
        if (body.at(i) == QLatin1Char('{')) ++depth;
        else if (body.at(i) == QLatin1Char('}')) --depth;
    }
    if (depth != 1) return false;
    int i = pos - 1;
    while (i >= 0 && body.at(i).isSpace()) --i;
    return i >= 0 && (body.at(i) == QLatin1Char(';') || body.at(i) == QLatin1Char('{') || body.at(i) == QLatin1Char('}'));
}

// r6 (EXPORT-RENDERED-LOOK-ASSIST-WIRING-GUARD-EARLY-RETURN-1): no statement ahead of `pos` leaves the body on every
// path. A top-level return / throw / goto (or a call that never returns) before it makes it dead code, though it still
// sits at the body's top level; a guarded exit (inside a block, or after an if (...) / else) is not one.
bool noUnconditionalExitBefore(const QString & body, int pos)
{
    static const QRegularExpression exitWord(
        QStringLiteral("\\b(return|throw|goto|exit|_exit|_Exit|quick_exit|abort|std::exit|std::abort|std::terminate)\\b"));
    QRegularExpressionMatchIterator it = exitWord.globalMatch(body.left(pos));
    while (it.hasNext()) {
        const int at = it.next().capturedStart();
        if (atTopLevelStatement(body, at)) return false;
    }
    return true;
}

// The analysis runs unconditionally on exactly the CDNG anchor, and its grade push is guarded by its verdict alone.
bool analysisIsWiredUnconditionally(const QString & body)
{
    const int apply = body.indexOf(QStringLiteral("ReceiptApplier::applyToMlv("));
    const int lookAssist = body.indexOf(kLookAssistCall);
    const int grade = body.indexOf(kGradePush);
    if (apply < 0 || lookAssist <= apply || grade <= lookAssist) return false;
    if (!atTopLevelStatement(body, apply) || !noUnconditionalExitBefore(body, apply)) return false;
    const int applyEnd = callEnd(body, apply);
    const int lookAssistEnd = callEnd(body, lookAssist);
    if (applyEnd < 0 || lookAssistEnd < 0) return false;
    // r6 (adversary A3 on 624f97d7): the analysis runs in a try whose catch frees the clip and is a failure exit, and
    // nothing else sits between the catch and the verdict-guarded push.
    const QString catchHead = QStringLiteral(
        ";}catch(...){freeMlvObject(mlvObject);freeProcessingObject(processingObject);returnrenderedPreEncodeExit(");
    const QString pushHead = QStringLiteral(");}if(lookAssistApplied){if(!ReceiptApplier::");
    const int gradeEnd = callEnd(body, grade);
    if (gradeEnd < 0 || !collapseSpaces(body.mid(gradeEnd)).startsWith(
        QStringLiteral("){freeMlvObject(mlvObject);freeProcessingObject(processingObject);returnrenderedPreEncodeExit(")))
        return false;
    const QString afterAnalysis = collapseSpaces(body.mid(lookAssistEnd, grade - lookAssistEnd));
    if (!afterAnalysis.startsWith(catchHead) || !afterAnalysis.endsWith(pushHead)) return false;
    const QString exitArguments = afterAnalysis.mid(catchHead.size(), afterAnalysis.size() - catchHead.size() - pushHead.size());
    if (exitArguments.contains(QLatin1Char(';')) || exitArguments.contains(QLatin1Char('{')) || exitArguments.contains(QLatin1Char('}')))
        return false;
    return collapseSpaces(body.mid(applyEnd, lookAssist - applyEnd))
               // Pin the two input checks. All admitted clips take the same analysis path.
               == QStringLiteral(";if(!ReceiptApplier::matchesDarkFrame(*receipt,mlvObject)){"
                                 "freeMlvObject(mlvObject);freeProcessingObject(processingObject);"
                                 "BatchLogger::err(QStringLiteral(\"[BATCH]ERROR:externaldarkframechangedorunavailable.\\n\"));return4;}"
                                 "if(requireForcedHq&&!receiptPrepareForcedHqRender(receipt,mlvObject)){"
                                 "BatchLogger::err(QStringLiteral(\"[BATCH]ERROR:RENDER_DUAL_ISO_INVALIDclip=%1"
                                 "forcedHQrequiresrawfixesandvalidorautomaticcalibration.\\n\").arg(baseName));"
                                 "freeMlvObject(mlvObject);freeProcessingObject(processingObject);return4;}"
                                 "BatchRenderCancelScopecancelScope;"
                                 "constboolevidenceMode=mlvLookAssistEvidenceEnabled();"
                                 "constQStringevidenceId=evidenceMode?QUuid::createUuid().toString(QUuid::Id128):QString();"
                                 "boollookAssistApplied=false;try{lookAssistApplied=")
        && collapseSpaces(callArguments(body, lookAssist))
               == QStringLiteral("receipt,mlvObject,processingObject,CdngSequenceExport::lookAssistAnalysisFrameIndex(cutIn,cutIn),false,nullptr,evidenceId");
}

const QString kCancelCheck = QStringLiteral("BatchRenderCancelScope::cancelled()");

// The `if` that tests the cancel flag at `checkAt` (the flag call inside its condition) runs unconditionally.
bool cancelGuardRunsAlways(const QString & body, int checkAt)
{
    const int ifAt = body.lastIndexOf(QStringLiteral("if"), checkAt);
    return ifAt >= 0 && collapseSpaces(body.mid(ifAt, checkAt - ifAt)) == QStringLiteral("if(")
        && atTopLevelStatement(body, ifAt) && noUnconditionalExitBefore(body, ifAt);
}

// r2 B3 (sol r1 on ed129ee1): between the analysis and the frame loop the cancel flag is checked before the plan check
// and before the encoder spawn, and every return there is the typed cancellation behind such a check or a failure exit
// through renderedPreEncodeExit (r3, r2 adversary A8: it samples the flag on both sides of the failure line). Both
// guards run unconditionally (r3, r2 advisory A11).
bool preEncodeExitsReportACancel(const QString & body)
{
    const int lookAssist = body.indexOf(kLookAssistCall);
    const int loop = body.indexOf(QStringLiteral("for( uint32_t frameIndex"));
    if (lookAssist < 0 || loop <= lookAssist) return false;
    const QString window = body.mid(lookAssist, loop - lookAssist);
    const int planCheck = window.indexOf(QStringLiteral("if( !plan.runnable )"));
    const int renderStart = window.indexOf(QStringLiteral("[BATCH] RENDER_START"));
    const int spawn = window.indexOf(QStringLiteral("pipeline.start("));
    if (planCheck < 0 || renderStart < 0 || spawn <= renderStart) return false;
    const int firstCheck = window.indexOf(kCancelCheck);
    if (firstCheck < 0 || firstCheck > planCheck) return false;
    if (!cancelGuardRunsAlways(body, lookAssist + firstCheck)) return false;
    const int spawnCheck = window.indexOf(kCancelCheck, renderStart);
    if (spawnCheck < 0 || spawnCheck > spawn) return false;
    if (!cancelGuardRunsAlways(body, lookAssist + spawnCheck)) return false;
    int returns = 0;
    for (int at = window.indexOf(QStringLiteral("return ")); at >= 0; at = window.indexOf(QStringLiteral("return "), at + 1)) {
        ++returns;
        if (window.mid(at).startsWith(QStringLiteral("return renderedPreEncodeExit("))) continue;
        if (!window.mid(at).startsWith(QStringLiteral("return renderedCancelledBeforeEncode("))) return false;
        // The typed cancellation is the body of an if on the flag: directly, or in the block that if opens.
        const QString ifFlag = QStringLiteral("if(BatchRenderCancelScope::cancelled())");
        const int statement = qMax(window.lastIndexOf(QLatin1Char(';'), at), window.lastIndexOf(QLatin1Char('}'), at));
        if (collapseSpaces(window.mid(statement + 1, at - statement - 1)) == ifFlag) continue;
        const int branch = window.lastIndexOf(QLatin1Char('{'), at);
        if (branch < 0 || window.mid(branch, at - branch).contains(QLatin1Char('}'))) return false;
        const int beforeBranch = qMax(window.lastIndexOf(QLatin1Char(';'), branch), window.lastIndexOf(QLatin1Char('}'), branch));
        if (collapseSpaces(window.mid(beforeBranch + 1, branch - beforeBranch - 1)) != ifFlag) return false;
    }
    return returns > 0;
}

// The body of a free function in BatchRunner.cpp, from its signature to the closing brace at column 0.
QString batchRunnerFunction(const QString & signature)
{
    const QString source = batchRunnerSource();
    const int at = source.indexOf(signature);
    if (at < 0) return QString();
    const int end = source.indexOf(QStringLiteral("\n}"), at);
    return end < 0 ? QString() : source.mid(at, end - at + 2);
}

// r3 (r2 adversary A8 on 40efaff7): the failure exit samples the flag before its line and again after it, and only then
// returns the failure code; both samples run unconditionally. The line is a step that can be lost
// (BATCH-PARTIAL-REMOVE-RETRY-OTHER-EXITS-1 r6, sol r5 1).
const QString kFailureLineStep = QStringLiteral("failedExitStep( [&]() { BatchLogger::err( failureLine ); } );");
bool preEncodeExitSamplesAroundTheLine(const QString & helper)
{
    const int first = helper.indexOf(kCancelCheck);
    const int line = helper.indexOf(kFailureLineStep);
    const int second = helper.indexOf(kCancelCheck, line);
    const int failure = helper.indexOf(QStringLiteral("return failureCode;"));
    return first >= 0 && line > first && second > line && failure > second
        && cancelGuardRunsAlways(helper, first) && cancelGuardRunsAlways(helper, second)
        && atTopLevelStatement(helper, line) && atTopLevelStatement(helper, failure)
        && noUnconditionalExitBefore(helper, failure)
        && helper.indexOf(QStringLiteral("return renderedCancelledBeforeEncode("), first) < line
        && helper.indexOf(QStringLiteral("return renderedCancelledBeforeEncode("), second) < failure
        && helper.indexOf(QStringLiteral("return renderedCancelledBeforeEncode("), second) > second;
}

// BATCH-PARTIAL-REMOVE-RETRY-OTHER-EXITS-1 r2 (sol r1 4): the four failed exits that remove the partial, by the text their `if` starts
// with, in the order of the source.
const QStringList kFailedExits = { QStringLiteral("if( writeFailed || !encoded )"), QStringLiteral("if( framesWritten != framesToExport )"),
                                   QStringLiteral("if( !failures.isEmpty() )"),
                                   QStringLiteral("if( !BatchRunner::publishRenderedOutput( partialPath, finalPath ) )") };

// The exit's `if` and the end of its block, in the whole source (comments stripped); -1 and -1 unless the source has it once.
void findExit(const QString & source, const QString & exit, int * from, int * to)
{
    *from = *to = -1;
    const int at = source.indexOf(exit);
    if (countOccurrences(source, exit) != 1) return;
    int depth = 0;
    for (int i = source.indexOf(QLatin1Char('{'), at); i >= 0 && i < source.length(); ++i) {
        if (source.at(i) == QLatin1Char('{')) ++depth;
        else if (source.at(i) == QLatin1Char('}') && --depth == 0) { *from = at; *to = i + 1; return; }
    }
}

// No #if stands open where the exit starts and none starts inside it, and it is a statement of the function's own level that no
// unconditional return stands before. This reads text: a macro that changes the exit's condition, or a conditional return in front of it,
// is not seen (r4, sol r3 2).
bool exitIsAlwaysCompiled(const QString & source, const QString & exit)
{
    int from = 0, to = 0;
    findExit(source, exit, &from, &to);
    const int function = source.indexOf(QStringLiteral("int BatchRunner::exportRenderedVideoFile("));
    if (from < 0 || function < 0 || from < function) return false;
    static const QRegularExpression conditional(QStringLiteral("^") + kLineSpaces + QStringLiteral("(?:#|%:)") + kLineSpaces
                                                + QStringLiteral("(if|ifdef|ifndef|endif)\\b"), QRegularExpression::MultilineOption);
    int open = 0;
    QRegularExpressionMatchIterator it = conditional.globalMatch(source.left(to));
    while (it.hasNext()) {
        const QRegularExpressionMatch match = it.next();
        if (match.capturedStart() >= from) return false;
        open += match.captured(1) == QStringLiteral("endif") ? -1 : 1;
    }
    const QString body = source.mid(function, to - function);
    return open == 0 && atTopLevelStatement(body, from - function) && noUnconditionalExitBefore(body, from - function);
}

// The removal asks for the time before each look and each try but the first, and looks nowhere else (sol r1 3, adversary A4 on
// 4f75bca8: a look whose answer nobody uses changes nothing that a row can see). The text is the whole function, the lambda that reads the
// clock with it (r3, sol r2 4). It does not read the functions that this one calls: a look put into warnPartialKept is not seen (r4, sol r3 3).
bool removalIsAsPinned(const QString & source)
{
    const QString signature = QStringLiteral("QString removeRenderedPartial(");
    return collapseSpaces(functionBody(source, signature, QStringLiteral("\n}")) + QStringLiteral("\n}")) == QStringLiteral(
        "QStringremoveRenderedPartial(constQString&partialPath,boolstalePartialRemoved=false,bool*kept=nullptr){"
        "if(partialPath.isEmpty())returnQString();try{constqint64start=s_partialRemovalClock->nowMs();"
        "constautotimeLeft=[start](){returnkPartialRemovalBoundMs-(s_partialRemovalClock->nowMs()-start);};"
        "for(;;){if(QFile::remove(partialPath))returnpartialPath;if(timeLeft()<=0)break;"
        "if(!QFileInfo::exists(partialPath))returnstalePartialRemoved?partialPath:QString();constqint64left=timeLeft();if(left<=0)break;"
        "s_partialRemovalClock->sleepMs(static_cast<int>(qBound(qint64(1),left-1,kPartialRemovalStepMs)));if(timeLeft()<=0)break;}}catch(...){}"
        "if(kept)*kept=true;elsewarnPartialKept(partialPath);returnQString();}");
}

} // namespace

TEST(ExportRenderedLookAssistWiring, RenderedAnalysisIsWiredUnconditionally)
{
    const QString body = renderedBody();
    ASSERT_TRUE(analysisIsWiredUnconditionally(body));
    QString unbound = body;
    unbound.replace(QStringLiteral("false, nullptr, evidenceId"), QStringLiteral("false, nullptr, QString()"));
    ASSERT_TRUE(unbound != body);
    ASSERT_FALSE(analysisIsWiredUnconditionally(unbound));
    QString rejectAll = body;
    rejectAll.replace(QStringLiteral("if( requireForcedHq && !receiptPrepareForcedHqRender("),
                      QStringLiteral("if( true || !receiptPrepareForcedHqRender("));
    ASSERT_TRUE(rejectAll != body);
    ASSERT_FALSE(analysisIsWiredUnconditionally(rejectAll));
    // The mutations the r1 reviewers showed passing the older checks now fail.
    QString deadBranch = body;
    deadBranch.replace(QStringLiteral("bool lookAssistApplied = false;"), QStringLiteral("if (false) {} bool lookAssistApplied = false;"));
    ASSERT_TRUE(deadBranch != body);
    ASSERT_FALSE(analysisIsWiredUnconditionally(deadBranch));
    // r6 (adversary A3): a dead analysis inside the try, and a catch that swallows the exception and goes on, fail.
    QString deadTry = body;
    deadTry.replace(QStringLiteral("lookAssistApplied = ReceiptApplier::applyHeadlessLookAssist("),
                    QStringLiteral("if (false) lookAssistApplied = ReceiptApplier::applyHeadlessLookAssist("));
    ASSERT_TRUE(deadTry != body);
    ASSERT_FALSE(analysisIsWiredUnconditionally(deadTry));
    QString swallowed = body;
    swallowed.replace(QStringLiteral("catch( ... )\n    {"), QStringLiteral("catch( ... )\n    { lookAssistApplied = false; }\n    if (false) {"));
    ASSERT_TRUE(swallowed != body);
    ASSERT_FALSE(analysisIsWiredUnconditionally(swallowed));
    QString zeroAnchor = body;
    zeroAnchor.replace(QStringLiteral("lookAssistAnalysisFrameIndex( cutIn, cutIn )"),
                       QStringLiteral("lookAssistAnalysisFrameIndex( cutIn, cutIn ) * 0u"));
    ASSERT_FALSE(analysisIsWiredUnconditionally(zeroAnchor));
    QString ignoredCurveFailure = body;
    ignoredCurveFailure.replace(QStringLiteral("if( !ReceiptApplier::applyLookAssistGradeToProcessing("),
                                QStringLiteral("if( false && !ReceiptApplier::applyLookAssistGradeToProcessing("));
    ASSERT_FALSE(analysisIsWiredUnconditionally(ignoredCurveFailure));
    QString deadPush = body;
    deadPush.replace(QStringLiteral("if( lookAssistApplied )"), QStringLiteral("if( lookAssistApplied && false )"));
    ASSERT_FALSE(analysisIsWiredUnconditionally(deadPush));
    // r3 (r2 advisory A11 on 40efaff7): applyToMlv, the analysis and the grade enclosed together, braced or not.
    QString deadAll = body;
    deadAll.replace(QStringLiteral("ReceiptApplier::applyToMlv("), QStringLiteral("if (false) { ReceiptApplier::applyToMlv("));
    deadAll.replace(QStringLiteral("ReceiptGradeApplier::applyDebayer("), QStringLiteral("} ReceiptGradeApplier::applyDebayer("));
    ASSERT_FALSE(analysisIsWiredUnconditionally(deadAll));
    QString deadPrefix = body;
    deadPrefix.replace(QStringLiteral("ReceiptApplier::applyToMlv("), QStringLiteral("if (false) ReceiptApplier::applyToMlv("));
    ASSERT_FALSE(analysisIsWiredUnconditionally(deadPrefix));
    // r6 (EXPORT-RENDERED-LOOK-ASSIST-WIRING-GUARD-EARLY-RETURN-1, r4 adversary A7 / sol r5): an unconditional exit ahead
    // of the anchor makes the whole chain dead code, though every statement of it still sits at the body's top level.
    QString earlyReturn = body;
    earlyReturn.replace(QStringLiteral("ReceiptApplier::applyToMlv("), QStringLiteral("return 0; ReceiptApplier::applyToMlv("));
    ASSERT_FALSE(analysisIsWiredUnconditionally(earlyReturn));
    QString earlyThrow = body;
    earlyThrow.replace(QStringLiteral("ReceiptApplier::applyToMlv("), QStringLiteral("throw 0; ReceiptApplier::applyToMlv("));
    ASSERT_FALSE(analysisIsWiredUnconditionally(earlyThrow));
}

TEST(ExportRenderedLookAssistWiring, ACancelDuringTheAnalysisIsTheTypedCancellation)
{
    ASSERT_TRUE(preEncodeExitsReportACancel(renderedBody()));
}

TEST(ExportRenderedLookAssistWiring, ACancelCheckMissingFromAPreEncodeExitIsCaught)
{
    const QString plain = QStringLiteral(
        "int f() { ReceiptApplier::applyHeadlessLookAssist( r ); if( BatchRenderCancelScope::cancelled() ) { return renderedCancelledBeforeEncode( b ); }"
        " if( !plan.runnable ) { return renderedPreEncodeExit( 2, l, b ); }"
        " \"[BATCH] RENDER_START\"; if( BatchRenderCancelScope::cancelled() ) { return renderedCancelledBeforeEncode( b ); }"
        " if( !pipeline.start( i ) ) { return renderedPreEncodeExit( 4, l, b ); }"
        " for( uint32_t frameIndex = 0; ; ) {} }");
    ASSERT_TRUE(preEncodeExitsReportACancel(plain));
    QString unchecked = plain;
    unchecked.replace(QStringLiteral("{ return renderedPreEncodeExit( 4, l, b ); }"), QStringLiteral("{ return 4; }"));
    ASSERT_FALSE(preEncodeExitsReportACancel(unchecked));
    QString lateCheck = plain;
    lateCheck.replace(QStringLiteral("ReceiptApplier::applyHeadlessLookAssist( r ); if( BatchRenderCancelScope::cancelled() ) { return renderedCancelledBeforeEncode( b ); }"),
                      QStringLiteral("ReceiptApplier::applyHeadlessLookAssist( r );"));
    ASSERT_FALSE(preEncodeExitsReportACancel(lateCheck));
    // r3 (r2 advisory A11): a guard that never runs does not pass, braced or not.
    QString deadGuard = plain;
    deadGuard.replace(QStringLiteral("( r ); if( BatchRenderCancelScope::cancelled() )"),
                      QStringLiteral("( r ); if (false) if( BatchRenderCancelScope::cancelled() )"));
    ASSERT_FALSE(preEncodeExitsReportACancel(deadGuard));
    QString deadSpawnGuard = plain;
    deadSpawnGuard.replace(QStringLiteral("\"[BATCH] RENDER_START\"; if( BatchRenderCancelScope::cancelled() ) { return renderedCancelledBeforeEncode( b ); }"),
                           QStringLiteral("\"[BATCH] RENDER_START\"; if (false) { if( BatchRenderCancelScope::cancelled() ) { return renderedCancelledBeforeEncode( b ); } }"));
    ASSERT_FALSE(preEncodeExitsReportACancel(deadSpawnGuard));
    // r6 (sibling of EXPORT-RENDERED-LOOK-ASSIST-WIRING-GUARD-EARLY-RETURN-1): an unconditional throw ahead of a guard
    // leaves it dead (the return count above sees only returns).
    QString thrownPast = plain;
    thrownPast.replace(QStringLiteral("\"[BATCH] RENDER_START\";"), QStringLiteral("\"[BATCH] RENDER_START\"; throw 0;"));
    ASSERT_FALSE(preEncodeExitsReportACancel(thrownPast));
}

// r3 (r2 adversary A8 on 40efaff7): a cancel recorded while the failure line is written is still the typed cancellation.
TEST(ExportRenderedLookAssistWiring, APreEncodeFailureSamplesTheFlagAfterItsLine)
{
    const QString helper = batchRunnerFunction(QStringLiteral("int renderedPreEncodeExit("));
    ASSERT_FALSE(helper.isEmpty());
    ASSERT_TRUE(preEncodeExitSamplesAroundTheLine(helper));
    // Every failure exit between the analysis and the frame loop goes through it (seven: a curve failure, an analysis exception (r6
    // adversary A3), an unsupported receipt grade stage (INAPP-BATCH-SPLIT-B-RUNNER-1 r7), plan, partial reservation or
    // invocation, spawn, buffers).
    ASSERT_EQ(7, countOccurrences(renderedBody(), QStringLiteral("return renderedPreEncodeExit(")));
    // The predicate catches the r2 shape (one sample, before the line) and a dead second sample.
    QString oneSample = helper;
    oneSample.replace(kFailureLineStep, kFailureLineStep + QStringLiteral(" return failureCode;"));
    const int tail = oneSample.indexOf(QStringLiteral("return failureCode;")) + QStringLiteral("return failureCode;").size();
    oneSample = oneSample.left(tail) + QStringLiteral("\n}");
    ASSERT_FALSE(preEncodeExitSamplesAroundTheLine(oneSample));
    QString deadSecond = helper;
    const int line = deadSecond.indexOf(kFailureLineStep);
    const int secondIf = deadSecond.indexOf(QStringLiteral("if("), line);
    ASSERT_TRUE(secondIf > line);
    deadSecond.insert(secondIf, QStringLiteral("if (false) "));
    ASSERT_FALSE(preEncodeExitSamplesAroundTheLine(deadSecond));
    // r6 (sibling of the early-return guard): an unconditional exit before the line leaves the line and the second
    // sample dead, though both still sit at the helper's top level.
    QString earlyReturn = helper;
    earlyReturn.replace(kFailureLineStep, QStringLiteral("return 0; ") + kFailureLineStep);
    ASSERT_FALSE(preEncodeExitSamplesAroundTheLine(earlyReturn));
}

// INAPP-BATCH-SPLIT-B-RUNNER-1 r7 (merge with EXPORT-PRORES-LOOK-ASSIST-1): the rendered partial is RESERVED by this run
// (BatchRunner::renderedPartialPathFor creates a name carrying this process's id and a counter, skipping any name that
// already exists), so no stale partial is left to remove and the stale-partial removal is gone. r6 (adversary A2 on
// 624f97d7) and r8 (adversary A1 on 9221e0ac) still hold for the reservation: it never runs after a cancel already seen,
// nor after one that landed while the mkpath blocked on a share (an unconditional flag check sits right before it).
TEST(ExportRenderedLookAssistWiring, TheReservedPartialIsCreatedOnlyAfterTheCancelChecks)
{
    const QString body = renderedBody();
    ASSERT_EQ(0, countOccurrences(body, QStringLiteral("stalePartialRemoved")));
    // No removal before the frame loop: the exits after the reservation remove through the exit helpers.
    const int loopAt = body.indexOf(QStringLiteral("for( uint32_t frameIndex"));
    ASSERT_TRUE(loopAt > 0);
    ASSERT_EQ(0, countOccurrences(body.left(loopAt), QStringLiteral("QFile::remove( partialPath )")));
    const QString reserve = QStringLiteral("const QString partialPath = BatchRunner::renderedPartialPathFor( finalPath );");
    ASSERT_EQ(1, countOccurrences(body, reserve));
    const int reserveAt = body.indexOf(reserve);
    const int planAt = body.indexOf(QStringLiteral("if( !plan.runnable )"));
    const int mkpathAt = body.indexOf(QStringLiteral("QDir().mkpath("));
    const int checkAt = body.lastIndexOf(kCancelCheck, reserveAt);
    const int firstCheck = body.lastIndexOf(kCancelCheck, mkpathAt);
    ASSERT_TRUE(planAt >= 0 && firstCheck > planAt && mkpathAt > firstCheck && checkAt > mkpathAt && reserveAt > checkAt);
    ASSERT_TRUE(cancelGuardRunsAlways(body, firstCheck));
    ASSERT_TRUE(cancelGuardRunsAlways(body, checkAt));
    ASSERT_TRUE(atTopLevelStatement(body, reserveAt));
    const int renderStart = body.indexOf(QStringLiteral("[BATCH] RENDER_START"));
    const int spawnCheck = body.indexOf(kCancelCheck, renderStart);
    const int spawn = body.indexOf(QStringLiteral("pipeline.start("));
    ASSERT_TRUE(renderStart > reserveAt && spawnCheck > renderStart && spawn > spawnCheck);
    const QString branch = collapseSpaces(body.mid(spawnCheck, spawn - spawnCheck));
    // r15 (adversary A1 on fed5367a): the exit removes this run's reserved file as its line is written.
    ASSERT_TRUE(branch.contains(QStringLiteral(
        "returnrenderedCancelledBeforeEncode(baseName,framesToExport,partialPath,false,ownFile);")));
}

// r15 (adversary A1 on fed5367a and on 8ce2e6ee, DEFECT_CLASS stale read): a removal's result is a fact about the moment
// it ran. Another writer can recreate the partial before a later exit (fed5367a) or while a failure line blocks
// (8ce2e6ee), so no exit names the partial from a removal answered earlier. The flag is read ONLY as the last argument
// next to the path: the exit helpers take (partialPath, stalePartialRemoved), never a removal result, and remove the file
// right where the receipt line is written (warning RENDER_PARTIAL_KEPT when it is still there).
TEST(ExportRenderedLookAssistWiring, NoExitNamesThePartialFromTheEarlierRemovalAlone)
{
    const QString collapsed = collapseSpaces(renderedBody());
    const QString flag = QStringLiteral("ownFile");
    const QString pathAndFlag = QStringLiteral("partialPath,false,ownFile");
    // INAPP-BATCH-SPLIT-B-RUNNER-1 r7: the reserved partial is this run's own file from the reservation on, so the flag
    // is a constant true, never a removal result and never a selector (the fed5367a shape).
    ASSERT_EQ(1, countOccurrences(collapsed, QStringLiteral("constboolownFile=true;")));
    ASSERT_EQ(0, countOccurrences(collapsed, QStringLiteral("ownFile?")));
    ASSERT_EQ(0, countOccurrences(collapsed, QStringLiteral("if(ownFile")));
    // Every read after the declaration passes it beside the path: the four exits after the reservation (its own
    // failure, the cancel before the spawn, the spawn failure (b8c1326a A4: the reserved empty file is this writer's),
    // the buffer failure). The frame loop's cancel removes directly.
    ASSERT_EQ(4, countOccurrences(collapsed, pathAndFlag));
    ASSERT_EQ(countOccurrences(collapsed, flag), 1 + countOccurrences(collapsed, pathAndFlag));
    ASSERT_EQ(4, countOccurrences(collapsed, QStringLiteral("baseName,framesToExport,partialPath,false,ownFile);")));
    const int spawnAt = collapsed.indexOf(QStringLiteral("if(!pipeline.start("));
    const int buffersAt = collapsed.indexOf(QStringLiteral("if(frameBuffer==nullptr"));
    ASSERT_TRUE(spawnAt >= 0 && buffersAt > spawnAt);
    ASSERT_TRUE(collapsed.mid(spawnAt, buffersAt - spawnAt).contains(QStringLiteral("baseName,framesToExport,partialPath,false,ownFile);")));
    ASSERT_TRUE(collapsed.mid(buffersAt).contains(QStringLiteral("baseName,framesToExport,partialPath,false,ownFile);")));
    const QString check = collapseSpaces(batchRunnerFunction(QStringLiteral("QString checkRenderedPartial(")));
    ASSERT_FALSE(check.isEmpty());
    ASSERT_FALSE(check.contains(QStringLiteral("remove")));
    ASSERT_TRUE(check.contains(QStringLiteral("RENDER_PARTIAL_KEPT")));
    ASSERT_TRUE(check.contains(QStringLiteral("returnstalePartialRemoved?partialPath:QString();")));
    // No exit helper receives a removal result (8ce2e6ee). Both post-encoder exits that name a removal must
    // sample it immediately before their own receipt line, never before a potentially blocking failure line.
    ASSERT_EQ(0, countOccurrences(collapsed, QStringLiteral("framesToExport,partialRemoved)")));
    // BATCH-PARTIAL-REMOVE-RETRY-OTHER-EXITS-1: six calls and no plain removal. The cancel and the reconstruction exit name the
    // answer in their line. The exits of a failed encode (a scale pool that cannot start is one), of too few frames, of a failed
    // verification and of a failed publish drop it: a file that stays is named by the helper's own warning.
    // BATCH-SCALE-POOL-HOIST-1 r11: the encode exit's removal and line run as steps of a failed exit, so a line that cannot be
    // made does not keep the clip from exit 4. Adversary A1 on a01f1a70: so does the removal of the other three, whose kept-file
    // line is new there. r2 (sol r1 1): the four leave that line to a last step after their own error. No run reaches the exit of too
    // few frames, so its whole text is pinned (A3). All counts are printed first.
    const QString removal = QStringLiteral("boolkept=false;failedExitStep([&](){removeRenderedPartial(partialPath,false,&kept);});");
    const QString warning = QStringLiteral("if(kept)failedExitStep([&](){warnPartialKept(partialPath);});return4;}");
    const int helperCalls = countOccurrences(collapsed, QStringLiteral("removeRenderedPartial("));
    const int plainCalls = countOccurrences(collapsed, QStringLiteral("QFile::remove(partialPath)"));
    const int stepCalls = countOccurrences(collapsed, removal);
    const int lastSteps = countOccurrences(collapsed, warning);
    const int framesExit = countOccurrences(collapsed, QStringLiteral("if(framesWritten!=framesToExport){") + removal + QStringLiteral(
        "failedExitStep([&](){BatchLogger::err(QStringLiteral(\"[BATCH]ERROR:BatchRunnerrendered-videowrote%1of%2frames.clip=%3\\n\")"
        ".arg(QString::number(framesWritten),QString::number(framesToExport),baseName));});") + warning);
    const int encodeExit = countOccurrences(collapsed, removal + QStringLiteral(
        "failedExitStep([&](){BatchLogger::err(QStringLiteral(\"[BATCH]ERROR:BatchRunnerrendered-videoencodefailed."));
    // r6 (sol r5 1): the exit's own line is a step at all four, and the three exits before the frame loop that own a partial make their line
    // in a step. No run reaches the reservation's and the buffers' exit, and no row loses a line while it is made outside BatchLogger::err.
    const int lineSteps = countOccurrences(collapsed, removal + QStringLiteral("failedExitStep([&](){BatchLogger::err(QStringLiteral(\"[BATCH]ERROR:"));
    const int madeInAStep = countOccurrences(collapsed, QStringLiteral("QStringfailureLine;failedExitStep([&](){failureLine=QStringLiteral(\"[BATCH]ERROR:"));
    const int handedOver = countOccurrences(collapsed, QStringLiteral(",failureLine,baseName,framesToExport,partialPath,false,ownFile);"));
    std::printf("[FAILED-EXIT-PINS] helper_calls=%d plain_calls=%d step_calls=%d last_steps=%d encode_exit=%d frames_exit=%d line_steps=%d "
                "made_in_a_step=%d handed_over=%d\n", helperCalls, plainCalls, stepCalls, lastSteps, encodeExit, framesExit, lineSteps, madeInAStep,
                handedOver);
    // sol r1 4: this reads text, so an exit that the preprocessor drops counted like a live one. Each exit is refused in such a region,
    // around it or inside it, and under a condition that is never true.
    const QString source = batchRunnerSource();
    int compiled = 0, refused = 0;
    for (const QString & exit : kFailedExits) {
        if (exitIsAlwaysCompiled(source, exit)) ++compiled;
        int from = 0, to = 0;
        findExit(source, exit, &from, &to);
        if (from < 0) continue;
        const int inside = source.indexOf(QLatin1Char('{'), from) + 1;
        const QString end = QStringLiteral("\n#endif\n");
        struct Dead { int at; QString before; QString after; };
        for (const Dead & dead : { Dead{ from, QStringLiteral("\n#if 0\n"), end }, Dead{ inside, QStringLiteral("\n#if 0\n"), end },
                                   Dead{ from, QStringLiteral("\n  # ifdef MLVAPP_NO_BUILD_SETS_THIS\n"), end },
                                   Dead{ from, QStringLiteral("\n%:if 0\n;"), QStringLiteral("\n%:endif\n") }, // `%:` is another spelling of `#`
                                   Dead{ from, QStringLiteral("\n#if 1\n#else\n"), end }, Dead{ from, QStringLiteral("if( false ) "), QString() },
                                   Dead{ from, QStringLiteral("if( false ) { "), QStringLiteral(" }") } }) {
            QString changed = source;
            changed.insert(dead.at == inside ? to - 1 : to, dead.after).insert(dead.at, dead.before);
            if (!exitIsAlwaysCompiled(changed, exit)) ++refused;
        }
    }
    std::printf("[FAILED-EXIT-PINS] always_compiled=%d dead_variants_refused=%d\n", compiled, refused);
    ASSERT_EQ(6, helperCalls);
    ASSERT_EQ(0, plainCalls);
    ASSERT_EQ(4, stepCalls);
    ASSERT_EQ(4, lastSteps);
    ASSERT_EQ(1, encodeExit);
    ASSERT_EQ(1, framesExit);
    ASSERT_EQ(4, lineSteps);
    ASSERT_EQ(3, madeInAStep);
    ASSERT_EQ(3, handedOver);
    ASSERT_EQ(4, compiled);
    ASSERT_EQ(4 * 7, refused);
    ASSERT_EQ(1, countOccurrences(collapsed, QStringLiteral(
        "if(reconstructionFailed){boolkept=false;constQStringremoved=removeRenderedPartial(partialPath,false,&kept);"
        "failedExitStep([&](){BatchLogger::err(QStringLiteral(\"[BATCH]RENDER_DUAL_ISO_ABORTED")));
    ASSERT_EQ(1, countOccurrences(collapsed, QStringLiteral("removed.isEmpty()?QStringLiteral(\"none\"):removed));});if(kept)warnPartialKept(partialPath);return4;}")));
    ASSERT_EQ(1, countOccurrences(collapsed, QStringLiteral(
        "boolkept=false;constQStringpartialRemoved=removeRenderedPartial(partialPath,false,&kept);"
        "failedExitStep([&](){BatchLogger::err(QStringLiteral(\"[BATCH]RENDER_CANCELLED")));
    ASSERT_EQ(1, countOccurrences(collapsed, QStringLiteral(
        "partialRemoved.isEmpty()?QStringLiteral(\"none\"):partialRemoved));});if(kept)warnPartialKept(partialPath);return4;};")));
    // The cancelled exit removes first, then writes its line, and then the kept-file warning (adversary A2 on 4f75bca8). The line is a step
    // of its own in these three, so the warning is tried without it too (r6, sol r5 1).
    const QString cancelled = collapseSpaces(batchRunnerFunction(QStringLiteral("int renderedCancelledBeforeEncode(")));
    ASSERT_TRUE(cancelled.startsWith(QStringLiteral(
        "intrenderedCancelledBeforeEncode(constQString&baseName,uint32_tframesToExport,"
        "constQString&partialPath,boolstalePartialRemoved=false,boolencoderRan=false){"
        "boolkept=false;constQStringpartialRemoved=encoderRan?removeRenderedPartial(partialPath,stalePartialRemoved,&kept)"
        ":checkRenderedPartial(partialPath,stalePartialRemoved);"
        "failedExitStep([&](){BatchLogger::err(QStringLiteral(\"[BATCH]RENDER_CANCELLED")));
    ASSERT_TRUE(cancelled.endsWith(QStringLiteral(
        "partialRemoved.isEmpty()?QStringLiteral(\"none\"):partialRemoved));});if(kept)warnPartialKept(partialPath);return4;}")));
    ASSERT_TRUE(removalIsAsPinned(source));
    // The failure exit hands the path and flag to both cancelled samples, and removes after its own line on a failure,
    // only when its encoder ran (r15, adversary A1 on 828afe38).
    const QString preEncode = collapseSpaces(batchRunnerFunction(QStringLiteral("int renderedPreEncodeExit(")));
    ASSERT_TRUE(preEncode.contains(QStringLiteral(
        "uint32_tframesToExport,constQString&partialPath,boolstalePartialRemoved=false,boolencoderRan=false)")));
    ASSERT_FALSE(preEncode.contains(QStringLiteral("partialRemoved")));
    ASSERT_EQ(2, countOccurrences(preEncode, QStringLiteral(
        "returnrenderedCancelledBeforeEncode(baseName,framesToExport,partialPath,stalePartialRemoved,encoderRan);")));
    const int line = preEncode.indexOf(collapseSpaces(kFailureLineStep));
    const int cleanup = preEncode.indexOf(QStringLiteral(
        "if(encoderRan)removeRenderedPartial(partialPath,stalePartialRemoved);returnfailureCode;"));
    ASSERT_TRUE(line >= 0 && cleanup > line);
    ASSERT_EQ(1, countOccurrences(preEncode, QStringLiteral("removeRenderedPartial(")));
}

// BATCH-PARTIAL-REMOVE-RETRY-OTHER-EXITS-1 r3 (sol r2 3): the preprocessor takes a directive with any of the standard's white space before
// and after its `#`. A form feed there hid an `#if 0` around the exit of too few frames, which has no row that runs it. One spelling per
// white space, per side of the hash and per form of the hash, with sol's semicolons after both directives; and one per white space that
// stands between a backslash and its line end inside the directive, which the compiler takes as a continued line. All are printed first.
TEST(ExportRenderedLookAssistWiring, NoSpellingOfADirectiveHidesASwitchedOffExit)
{
    const QString source = batchRunnerSource();
    ASSERT_TRUE(stripComments(source) == source); // so a changed source can be stripped again
    struct Space { const char * name; QChar c; };
    struct Spelling { QString name; QString before; }; // before: all of the directive that stands before its word
    QList<Spelling> spellings;
    for (const Space & space : { Space{ "space", QLatin1Char(' ') }, Space{ "tab", QLatin1Char('\t') }, Space{ "vertical tab", QLatin1Char('\v') },
                                 Space{ "form feed", QLatin1Char('\f') } }) {
        const QString name = QString::fromLatin1(space.name);
        for (const QString & hash : { QStringLiteral("#"), QStringLiteral("%:") }) {
            spellings << Spelling{ name + QStringLiteral(" before ") + hash, space.c + hash }
                      << Spelling{ name + QStringLiteral(" after ") + hash, hash + space.c };
        }
        spellings << Spelling{ name + QStringLiteral(" in a continued line"), QStringLiteral("#\\") + space.c + QLatin1Char('\n') };
    }
    int compiled = 0, hidden = 0, balanced = 0;
    for (const QString & exit : kFailedExits) {
        if (exitIsAlwaysCompiled(source, exit)) ++compiled;
        int from = 0, to = 0;
        findExit(source, exit, &from, &to);
        ASSERT_TRUE(from >= 0);
        for (const Spelling & spelling : spellings) {
            const QString open = spelling.before + QStringLiteral("if 0\n;\n");
            const QString close = QStringLiteral("\n") + spelling.before + QStringLiteral("endif\n;\n");
            QString changed = source;
            changed.insert(to, close).insert(from, open);
            const bool refused = !exitIsAlwaysCompiled(stripComments(changed), exit);
            if (!refused) ++hidden;
            if (!refused || exit == kFailedExits.at(1))
                std::printf("[FAILED-EXIT-PINS] #if 0 around %s, %s: refused=%d\n", exit.toUtf8().constData(), spelling.name.toUtf8().constData(),
                            refused ? 1 : 0);
            // a region that ends before the exit leaves it compiled, in every spelling
            QString ahead = source;
            ahead.insert(from, open + close);
            if (exitIsAlwaysCompiled(stripComments(ahead), exit)) ++balanced;
        }
    }
    std::printf("[FAILED-EXIT-PINS] spellings=%d exits_compiled=%d hidden=%d closed_ahead_accepted=%d\n", static_cast<int>(spellings.size()),
                compiled, hidden, balanced);
    ASSERT_EQ(20, static_cast<int>(spellings.size()));
    ASSERT_EQ(4, compiled);
    ASSERT_EQ(4 * 20, balanced);
    ASSERT_EQ(0, hidden);
}

// r3 (sol r2 4): a look whose answer nobody uses, outside the loop of the removal. The first is sol's input, in the lambda that reads the
// clock; no row sees it, because the faked clock and the result stay the same.
TEST(ExportRenderedLookAssistWiring, AnUnusedLookAnywhereInTheRemovalIsSeen)
{
    const QString source = batchRunnerSource();
    const QString lambda = QStringLiteral("[start]() { return kPartialRemovalBoundMs - ( s_partialRemovalClock->nowMs() - start ); };");
    const QString look = QStringLiteral("(void)QFileInfo::exists( partialPath );");
    ASSERT_EQ(1, countOccurrences(source, lambda));
    struct Change { const char * name; QString from; QString to; };
    int seen = 0;
    for (const Change & change : {
             Change{ "in the clock lambda", lambda, QStringLiteral("[start, &partialPath]() { const qint64 left = kPartialRemovalBoundMs - ( s_partialRemovalClock->nowMs() - start ); if( left <= 0 ) ")
                                                        + look + QStringLiteral(" return left; };") },
             Change{ "after the clock lambda", lambda, lambda + QLatin1Char(' ') + look },
             Change{ "before the first reading", QStringLiteral("const qint64 start = s_partialRemovalClock->nowMs();"),
                     look + QStringLiteral(" const qint64 start = s_partialRemovalClock->nowMs();") } }) {
        ASSERT_EQ(1, countOccurrences(source, change.from));
        QString changed = source;
        changed.replace(change.from, change.to);
        const bool refused = !removalIsAsPinned(changed);
        std::printf("[FAILED-EXIT-PINS] an unused look %s: refused=%d\n", change.name, refused ? 1 : 0);
        if (refused) ++seen;
    }
    ASSERT_TRUE(removalIsAsPinned(source));
    ASSERT_EQ(3, seen);
}

// r3 (r2 adversary A9 on 40efaff7): a RENDER_CANCELLED receipt names the partial as removed only when QFile::remove
// removed it.
TEST(ExportRenderedLookAssistWiring, PartialRemovedReflectsTheRemoval)
{
    const QString helper = batchRunnerFunction(QStringLiteral("QString removeRenderedPartial("));
    ASSERT_FALSE(helper.isEmpty());
    ASSERT_TRUE(helper.contains(QStringLiteral("if( QFile::remove( partialPath ) ) return partialPath;")));
    ASSERT_EQ(1, countOccurrences(helper, QStringLiteral("return partialPath;")));
    const QString body = renderedBody();
    // The loop's own cancel names only what its removal answered. r15: the three earlier exits after the stale-partial
    // removal pass the path to the exit helpers, which remove it there (NoExitNamesThePartialFromTheEarlierRemovalAlone).
    ASSERT_EQ(1, countOccurrences(body, QStringLiteral("const QString partialRemoved = removeRenderedPartial( partialPath, false, &kept );")));
    ASSERT_EQ(0, countOccurrences(body, QStringLiteral("renderedCancelledBeforeEncode( baseName, framesToExport, partialPath )")));
    ASSERT_EQ(0, countOccurrences(collapseSpaces(body), QStringLiteral(".arg(framesToExport).arg(partialPath)")));
}

// r8 (adversary A2 on 9221e0ac): the stale partial this run removed is named on EVERY cancelled exit after the removal,
// not only the one before the spawn. The removal helper answers it when nothing is left to remove (the encoder created
// no replacement) and the same flag reaches the three later exits: spawn failure, buffer failure, the frame loop's cancel.
TEST(ExportRenderedLookAssistWiring, TheStalePartialRemovedByThisRunIsNamedOnEveryCancelledExit)
{
    const QString helper = batchRunnerFunction(QStringLiteral("QString removeRenderedPartial("));
    ASSERT_FALSE(helper.isEmpty());
    const QString collapsedHelper = collapseSpaces(helper);
    ASSERT_TRUE(collapsedHelper.startsWith(QStringLiteral("QStringremoveRenderedPartial(constQString&partialPath,boolstalePartialRemoved=false,bool*kept=nullptr)")));
    ASSERT_TRUE(collapsedHelper.contains(QStringLiteral("returnstalePartialRemoved?partialPath:QString();")));
    const QString body = renderedBody();
    const QString collapsed = collapseSpaces(body);
    // r15 (adversary A1 on fed5367a and 8ce2e6ee): the reservation failure, the cancel before the spawn, the spawn
    // failure and the buffer failure pass the path and the flag, never a removal answered before the line.
    // INAPP-BATCH-SPLIT-B-RUNNER-1 r7: the flag a caller passes is always false (no stale partial exists to answer).
    ASSERT_EQ(0, countOccurrences(collapsed, QStringLiteral("baseName,framesToExport,stalePartialRemoved?partialPath:QString());")));
    ASSERT_EQ(4, countOccurrences(collapsed, QStringLiteral("baseName,framesToExport,partialPath,false,ownFile")));
    // No exit after the reservation still names nothing: the only empty partial arguments left sit before it.
    const int reserveAt = collapsed.indexOf(QStringLiteral("constQStringpartialPath=BatchRunner::renderedPartialPathFor(finalPath);"));
    ASSERT_TRUE(reserveAt >= 0);
    ASSERT_EQ(0, countOccurrences(collapsed.mid(reserveAt),
                                  QStringLiteral("baseName,framesToExport,QString());")));
    ASSERT_EQ(0, countOccurrences(collapsed.mid(reserveAt),
                                  QStringLiteral("renderedCancelledBeforeEncode(baseName,framesToExport,QString())")));
}

namespace
{

// The number of .arg( calls that directly follow another .arg( call's closing parenthesis (a chain). String and char
// literals are skipped, so a ')' inside "(no diagnostics)" does not end an argument list.
int chainedArgCalls(const QString & source)
{
    const QString call = QStringLiteral(".arg(");
    int chained = 0;
    for (int at = source.indexOf(call); at >= 0; at = source.indexOf(call, at + call.size())) {
        int depth = 0;
        int i = at + call.size() - 1;   // the '('
        for (; i < source.size(); ++i) {
            const QChar c = source.at(i);
            if (c == QLatin1Char('"') || c == QLatin1Char('\'')) {
                for (++i; i < source.size() && source.at(i) != c; ++i)
                    if (source.at(i) == QLatin1Char('\\')) ++i;
                continue;
            }
            if (c == QLatin1Char('(')) ++depth;
            else if (c == QLatin1Char(')') && --depth == 0) break;
        }
        int next = i + 1;
        while (next < source.size() && source.at(next).isSpace()) ++next;
        if (source.mid(next, call.size()) == call) ++chained;
    }
    return chained;
}

} // namespace

// r5 (r4 adversary A2 on 07462a6a): a chain of .arg( calls substitutes again into what an earlier call inserted, so a
// clip whose base name itself holds a %N placeholder lost its name and its counts in the RENDER_CANCELLED record. Every
// BatchRunner line fills all of its placeholders in one pass, so a name or path is printed as it is.
TEST(ExportRenderedLookAssistWiring, NoBatchLineSubstitutesIntoAnEarlierValue)
{
    // Why: the chain re-substitutes; one multi-arg call does not.
    const QString name = QStringLiteral("take%1_b");
    ASSERT_TRUE(QStringLiteral("%1 frames=0/%2 partial_removed=%3").arg(name).arg(7).arg(QStringLiteral("none"))
                != QStringLiteral("take%1_b frames=0/7 partial_removed=none"));
    ASSERT_TRUE(QStringLiteral("%1 frames=0/%2 partial_removed=%3").arg(name, QString::number(7), QStringLiteral("none"))
                == QStringLiteral("take%1_b frames=0/7 partial_removed=none"));
    // The predicate sees a chain, across lines and past a ')' inside a string, and nothing else.
    ASSERT_EQ(1, chainedArgCalls(QStringLiteral("f(QStringLiteral(\"%1 %2\").arg(a)\n    .arg(b));")));
    ASSERT_EQ(1, chainedArgCalls(QStringLiteral("f(QStringLiteral(\"%1 %2\").arg(x ? QStringLiteral(\"(none)\") : a).arg(b));")));
    ASSERT_EQ(0, chainedArgCalls(QStringLiteral("f(QStringLiteral(\"%1 %2\").arg(a, QString::number(b)));")));
    ASSERT_EQ(0, chainedArgCalls(QStringLiteral("f(QStringLiteral(\"%1\").arg(a)); g(QStringLiteral(\"%1\").arg(b));")));
    // BatchRunner.cpp has none.
    const QString source = batchRunnerSource();
    ASSERT_FALSE(source.isEmpty());
    ASSERT_EQ(0, chainedArgCalls(source));
}

// ---- ReceiptApplier (linked into console_tests, but its curve and level paths need a clip or a fault) -----------------

namespace
{

QString receiptApplierSource()
{
    return stripComments(readRepoFile(QStringLiteral("src/batch/ReceiptApplier.cpp")));
}

} // namespace

// r3 (r2 adversary A6 on 40efaff7): master's pass starts from the levels this pass found on entry, so a skip in it gives
// those back; the re-run stays a tail call (test_look_assist_scene.cpp pins it).
TEST(ExportRenderedLookAssistWiring, MastersPassStartsFromTheEntryLevels)
{
    const QString source = receiptApplierSource();
    const QString tail = QStringLiteral("return applyHeadlessLookAssist( receipt, mlvObject, processingObject, analysisFrame, true, result, evidenceId, expired );");
    ASSERT_EQ(1, countOccurrences(source, tail));
    const int tailAt = source.indexOf(tail);
    const int state = source.lastIndexOf(QStringLiteral("daylight_fallback_state"), tailAt);
    ASSERT_TRUE(state > 0);
    const int stateEnd = source.indexOf(QLatin1Char(';'), state);
    ASSERT_TRUE(collapseSpaces(source.mid(stateEnd + 1, tailAt - stateEnd - 1))
                == QStringLiteral("restoreHeadlessRawLevels(levelsBeforeAutoFix,receipt,mlvObject,processingObject);"));
}

// r3 (r2 adversary A7 on 40efaff7): every C++ allocation of the curve push happens inside one try, closed by a
// std::bad_alloc catch, before the first table moves.
TEST(ExportRenderedLookAssistWiring, TheCurvePushAllocatesBeforeAnyTableMoves)
{
    const QString source = receiptApplierSource();
    const int fn = source.indexOf(QStringLiteral("bool ReceiptApplier::applyLookAssistGradeToProcessing("));
    ASSERT_TRUE(fn >= 0);
    const int end = source.indexOf(QStringLiteral("\n}"), fn);
    const QString body = source.mid(fn, end - fn);
    const int tryAt = body.indexOf(QStringLiteral("try"));
    const int curve = body.indexOf(QStringLiteral("receipt->gradationCurve()"));
    const int parse = body.indexOf(QStringLiteral("lookAssistParseGradationCurve("));
    const int lastPush = body.lastIndexOf(QStringLiteral("push_back("));
    const int catchAt = body.indexOf(QStringLiteral("catch( const std::bad_alloc & )"));
    const int firstSet = body.indexOf(QStringLiteral("processingSetGCurve("));
    ASSERT_TRUE(tryAt >= 0 && curve > tryAt && parse > curve && lastPush > parse && catchAt > lastPush);
    ASSERT_TRUE(firstSet > catchAt);
    ASSERT_TRUE(atTopLevelStatement(body, tryAt));
    // The setter's status restores all four tables (A5; the pipeline test pins the behaviour).
    ASSERT_TRUE(body.indexOf(QStringLiteral("!= 0"), firstSet) > firstSet);
    ASSERT_EQ(-1, body.indexOf(QStringLiteral("BatchLogger::")));   // the warning goes through the noexcept helper
}

// ---- RENDER-DEBAYER-FAILURE-BLACK-FRAME-1: every writer asks mlvLastFrameRenderFailed() after its render and stops
// before its write. The GUI exports are not linked into console_tests (and AVFoundation is macOS only), so this reads
// their source; one TEST per writer branch.

namespace
{

QString mainWindowBody(const QString & signature, const QString & nextSignature)
{
    return collapseSpaces(stripComments(functionBody(
        readRepoFile(QStringLiteral("platform/qt/MainWindow.cpp")), signature, nextSignature)));
}

QString exportPipeBody()
{
    return mainWindowBody(QStringLiteral("void MainWindow::startExportPipe(QString fileName)"),
                          QStringLiteral("void MainWindow::startExportCdng(QString fileName)"));
}

QString exportAvFoundationBody()
{
    return mainWindowBody(QStringLiteral("void MainWindow::startExportAVFoundation(QString fileName)"),
                          QStringLiteral("int MainWindow::askToSaveCurrentSession()"));
}

// The nth (0-based) `render` after `anchor` is followed by `read`, then `stop`, then `write`, all before the next render.
bool writerStopsOnAFailedRender(const QString & body, const QString & anchor, const QString & render, int nth,
                                const QString & read, const QString & stop, const QString & write)
{
    int at = body.indexOf(anchor);
    if (at < 0) return false;
    for (int i = 0; i <= nth; ++i) {
        at = body.indexOf(render, at + 1);
        if (at < 0) return false;
    }
    const int next = body.indexOf(render, at + 1);
    const int readAt = body.indexOf(read, at);
    const int stopAt = body.indexOf(stop, readAt);
    const int writeAt = body.indexOf(write, at);
    return readAt > at && stopAt > readAt && writeAt > stopAt && (next < 0 || writeAt < next);
}

const QString kRender16 = QStringLiteral("getMlvProcessedFrame16(m_pMlvObject,");

bool stabilizationBranchStops(int branch)
{
    return writerStopsOnAFailedRender(exportPipeBody(), QStringLiteral("stabPipeline.start("), kRender16, branch,
        QStringLiteral("if(mlvLastFrameRenderFailed())stabRenderFailedFrame=i;"),
        QStringLiteral("if(stabRenderFailedFrame>=0){stabWriteFailed=true;break;}"),
        QStringLiteral("stabPipeline.writeAll("));
}

bool pipeBranchStops(int branch)
{
    return writerStopsOnAFailedRender(exportPipeBody(), QStringLiteral("exportPipeline.start("), kRender16, branch,
        QStringLiteral("if(mlvLastFrameRenderFailed())streamRenderFailedFrame=i;"),
        QStringLiteral("if(streamRenderFailedFrame>=0){streamWriteFailed=true;break;}"),
        QStringLiteral("writeFrame("));
}

bool avFoundationBranchStops(const QString & render, const QString & write)
{
    return writerStopsOnAFailedRender(exportAvFoundationBody(), QStringLiteral("voidMainWindow::startExportAVFoundation("), render, 0,
        QStringLiteral("if(mlvLastFrameRenderFailed())avfRenderFailedFrame=static_cast<qint64>(frame);"),
        QStringLiteral("if(avfRenderFailedFrame>=0)break;"),
        write);
}

} // namespace

TEST(ExportRenderFailureWiring, BatchStopsBeforeThePipeWrite)
{
    ASSERT_TRUE(writerStopsOnAFailedRender(collapseSpaces(renderedBody()), QStringLiteral("for(uint32_tframeIndex=cutIn-1;"),
        QStringLiteral("getMlvProcessedFrame16("), 0,
        QStringLiteral("if(renderFailed)"),
        QStringLiteral("reconstructionFailed=true;break;"),
        QStringLiteral("pipeline.writeAll(")));
    // adversary 17af709f A2: read once, right after the render and before the registry is asked.
    const QString body = collapseSpaces(stripComments(renderedBody()));
    ASSERT_EQ(1, countOccurrences(body, QStringLiteral("mlvLastFrameRenderFailed(")));
    ASSERT_EQ(1, countOccurrences(body, QStringLiteral("getMlvProcessedFrame16(mlvObject,frameIndex,frameBuffer,workerThreads);"
                                                       "constboolrenderFailed=mlvLastFrameRenderFailed()!=0;")));
}

TEST(ExportRenderFailureWiring, StabilizationScaledBranchStopsBeforeItsWrite)
{
    ASSERT_TRUE(stabilizationBranchStops(0));
}

TEST(ExportRenderFailureWiring, StabilizationUnscaledBranchStopsBeforeItsWrite)
{
    ASSERT_TRUE(stabilizationBranchStops(1));
}

TEST(ExportRenderFailureWiring, PipeScaledBranchStopsBeforeItsWrite)
{
    ASSERT_TRUE(pipeBranchStops(0));
}

TEST(ExportRenderFailureWiring, PipeUnscaledBranchStopsBeforeItsWrite)
{
    ASSERT_TRUE(pipeBranchStops(1));
}

TEST(ExportRenderFailureWiring, AvFoundation8BitBranchStopsBeforeItsWrite)
{
    ASSERT_TRUE(avFoundationBranchStops(QStringLiteral("getMlvProcessedFrame8(m_pMlvObject,"),
                                        QStringLiteral("addFrameToVideoFile8bit(")));
}

TEST(ExportRenderFailureWiring, AvFoundation16BitBranchStopsBeforeItsWrite)
{
    ASSERT_TRUE(avFoundationBranchStops(kRender16, QStringLiteral("addFrameToVideoFile(")));
}

TEST(ExportRenderFailureWiring, SingleFrameExportStopsBeforeItsSave)
{
    const QString body = collapseSpaces(stripComments(functionBody(
        readRepoFile(QStringLiteral("platform/qt/SingleFrameExportDialog.cpp")),
        QStringLiteral("void SingleFrameExportDialog::exportViaQt()"),
        QStringLiteral("void SingleFrameExportDialog::exportDng()"))));
    ASSERT_TRUE(writerStopsOnAFailedRender(body, QStringLiteral("voidSingleFrameExportDialog::exportViaQt()"),
        QStringLiteral("getMlvProcessedFrame8(m_pMlvObject,"), 0,
        QStringLiteral("if(mlvLastFrameRenderFailed()){free(pRawImage);QMessageBox::critical("),
        QStringLiteral("return;}"),
        QStringLiteral(".save(fileName,")));
}

// adversary b09d8b4f A3 / d392e150 A1: a batch in which a render failed runs no post-export script and is not "ready".
TEST(ExportRenderFailureWiring, AFailedRenderEndsTheBatchWithoutTheSuccessActions)
{
    const QString pipe = exportPipeBody();
    ASSERT_TRUE(pipe.contains(QStringLiteral("if(stabRenderFailedFrame>=0)m_exportRenderFailed=true;QMessageBox::critical(")));
    ASSERT_TRUE(pipe.contains(QStringLiteral("if(streamRenderFailedFrame>=0)m_exportRenderFailed=true;QMessageBox::critical(")));
    ASSERT_TRUE(exportAvFoundationBody().contains(
        QStringLiteral("if(avfRenderFailedFrame>=0){m_exportRenderFailed=true;QMessageBox::critical(")));
    const QString handler = mainWindowBody(QStringLiteral("void MainWindow::exportHandler( void )"),
                                           QStringLiteral("//Play button pressed"));
    ASSERT_TRUE(handler.contains(QStringLiteral("m_exportAbortPressed=false;m_exportRenderFailed=false;")));
    const int failed = handler.indexOf(QStringLiteral("if(m_exportRenderFailed&&!m_exportAbortPressed){"));
    const int success = handler.indexOf(QStringLiteral("}elseif(!m_exportAbortPressed){m_pScripting->executePostExportScript();"));
    ASSERT_TRUE(failed >= 0 && success > failed);
    ASSERT_EQ(1, countOccurrences(handler, QStringLiteral("executePostExportScript(")));
}

// adversary 4ee573e9 A1: only the script run cleared the "input is TIFF" marker, so a batch that ran no script left it to
// the next one. A batch now clears it when it starts, before any job can set it.
TEST(ExportRenderFailureWiring, ABatchStartsWithoutTheLastBatchsTiffMarker)
{
    const QString header = collapseSpaces(readRepoFile(QStringLiteral("platform/qt/Scripting.h")));
    ASSERT_TRUE(header.contains(QStringLiteral("voidresetNextScriptInputTiff(void){m_isTiff=false;}")));
    const QString handler = mainWindowBody(QStringLiteral("void MainWindow::exportHandler( void )"),
                                           QStringLiteral("//Play button pressed"));
    const int batchStart = handler.indexOf(QStringLiteral("numberOfJobs=m_exportQueue.size();"));
    const int reset = handler.indexOf(QStringLiteral("m_exportRenderFailed=false;m_pScripting->resetNextScriptInputTiff();"));
    const int firstJob = handler.indexOf(QStringLiteral("exportRunning=true;"));
    ASSERT_TRUE(batchStart >= 0 && reset > batchStart && firstJob > reset);
    ASSERT_EQ(0, countOccurrences(handler, QStringLiteral("->setNextScriptInputTiff(")));
}

// r9, the join with PR 1167: the engine keeps two statuses, and each of the three failures under the 16-bit render sets both.
// The missing buffer and the scaled render have no row that runs them (RENDER-FAILURE-SCALED-ROUTE-ROW-1), so this reads the source.
TEST(ExportRenderFailureWiring, EveryEngineFailureSetsBothStatuses)
{
    const QString engine = collapseSpaces(stripComments(readRepoFile(QStringLiteral("src/mlv/video_mlv.c"))));
    const QString both = QStringLiteral(
        "if(g_mlv_render_decode_depth)g_mlv_render_failed=1;mlv_note_frame_render_failed(video,frameIndex);");
    ASSERT_EQ(3, countOccurrences(engine, both));
    ASSERT_EQ(1, countOccurrences(engine, QStringLiteral("if(!unprocessed_frame){") + both + QStringLiteral("memset(outputFrame,0,")));
    ASSERT_EQ(1, countOccurrences(engine, QStringLiteral(
        "if(!mlv_render_scaled_rgb16(video,frameIndex,unprocessed_frame,normalizedScale,threads)){") + both
        + QStringLiteral("memset(outputFrame,0,")));
    // Each is off again when a render starts, and only there.
    ASSERT_EQ(1, countOccurrences(engine, QStringLiteral("if(!g_mlv_render_decode_depth)g_mlv_render_failed=0;")));
}

// adversary 8ce50938 A4: --receipt-parity compared two failed renders, both black, and reported a pass.
TEST(ExportRenderFailureWiring, ReceiptParityIsNotAPassAfterAFailedRender)
{
    const QString body = mainWindowBody(QStringLiteral("int MainWindow::runReceiptParity("),
                                        QStringLiteral("int MainWindow::runHeadlessPlaybackProfile("));
    ASSERT_EQ(3, countOccurrences(body, QStringLiteral("getMlvProcessedFrame16(")));
    ASSERT_EQ(1, countOccurrences(body, QStringLiteral(
        "getMlvProcessedFrame16(m_pMlvObject,frameIndex,guiFrame.data(),cores);boolrenderFailed=mlvLastFrameRenderFailed()!=0;"
        "constboolguiDecoded=!mlvLastRenderDecodeFailed()&&")));
    ASSERT_EQ(1, countOccurrences(body, QStringLiteral(
        "getMlvProcessedFrame16(video,frameIndex,headlessFrame.data(),cores);"
        "if(sameGeometry&&mlvLastFrameRenderFailed())renderFailed=true;"
        "constboolheadlessDecoded=sameGeometry&&!mlvLastRenderDecodeFailed()&&")));
    // PR 1167 brought a third render, the graded export of the evidence run.
    const QString exportRender = QStringLiteral(
        "getMlvProcessedFrame16(m_pMlvObject,frameIndex,guiFrame.data(),cores);if(mlvLastFrameRenderFailed())renderFailed=true;"
        "exportDecoded=!mlvLastRenderDecodeFailed();");
    ASSERT_EQ(1, countOccurrences(body, exportRender));
    ASSERT_EQ(1, countOccurrences(body, QStringLiteral(
        "&&guiDecoded&&headlessDecoded&&sameGeometry&&hasSignal&&mismatched==0&&grade.unsupported.isEmpty()&&!renderFailed;")));
    for (const char * field : {"hasSignal", "guiDecoded", "headlessDecoded"})
        ASSERT_EQ(1, countOccurrences(body, QStringLiteral("report.insert(QStringLiteral(\"%1\"),%1);").arg(QLatin1String(field))));
    ASSERT_EQ(1, countOccurrences(body, QStringLiteral("pass=pass&&exportDecoded&&!exportDigest.isEmpty()&&!renderFailed;")));
    ASSERT_EQ(0, countOccurrences(body, QStringLiteral("renderFailed=false")));
    // One failure gives one report: the error line and the report field come once each, after the last render.
    const int lastRender = body.indexOf(exportRender);
    ASSERT_EQ(1, countOccurrences(body, QStringLiteral("if(renderFailed)err<<")));
    ASSERT_TRUE(body.indexOf(QStringLiteral("if(renderFailed)err<<")) > lastRender);
    ASSERT_EQ(1, countOccurrences(body, QStringLiteral("report.insert(QStringLiteral(\"renderFailed\"),renderFailed);")));
    ASSERT_TRUE(body.indexOf(QStringLiteral("report.insert(QStringLiteral(\"renderFailed\"),renderFailed);")) > lastRender);
}

// GUI-HDR-PROBE-RENDER-STATUS-1 R9: the pipe export asks the shared HDR probe (test_hdr_clip_probe.cpp runs it) once, only
// with HDR blending on, and renders nothing of its own before the first encoder.
TEST(ExportRenderFailureWiring, ThePipeExportAsksTheHdrProbeOnce)
{
    const QString pipe = exportPipeBody();
    ASSERT_EQ(1, countOccurrences(pipe, QStringLiteral("hdr_clip_probe::clipIsHdr(")));
    ASSERT_EQ(1, countOccurrences(pipe, QStringLiteral("isHdrClip="))); // no second answer beside a disabled call
    ASSERT_EQ(1, countOccurrences(pipe, QStringLiteral(
        "constboolisHdrClip=m_hdrExport&&hdr_clip_probe::clipIsHdr(m_pMlvObject,*m_pRenderThread,QThread::idealThreadCount());")));
    ASSERT_EQ(1, countOccurrences(pipe, QStringLiteral("if(m_hdrExport&&isHdrClip)hdrString=QString(\",tblend=all_mode=average\");")));
    const int firstEncoder = pipe.indexOf(QStringLiteral("stabPipeline.start("));
    ASSERT_TRUE(firstEncoder > pipe.indexOf(QStringLiteral("hdr_clip_probe::clipIsHdr(")));
    ASSERT_EQ(0, countOccurrences(pipe.left(firstEncoder), QStringLiteral("getMlvProcessedFrame16(")));
}

// (5)
TEST(ExportRenderedLookAssistWiring, CdngExportLookAssistIsUnchanged)
{
    const QString body = cdngBody();
    ASSERT_EQ(1, countOccurrences(body, kLookAssistCall));
    const QString args = collapseSpaces(callArguments(body, body.indexOf(kLookAssistCall)));
    ASSERT_TRUE(args.contains(QStringLiteral("lookAssistAnalysisFrameIndex(cutIn,effectiveCutIn)")));
    ASSERT_EQ(0, countOccurrences(body, kGradePush));
}
