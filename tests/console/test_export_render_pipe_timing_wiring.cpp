// Wiring test: EXPORT-RENDER-PIPE-TIMING-1. The rendered (ProRes) batch export emits llrawproc_dual_iso per frame (right
// after every llrawproc note in src/mlv/video_mlv.c, the same thread and frame, the value llrpGetLastDualIsoMilliseconds()
// holds for the llrawproc run that just finished) and export_scale / export_pipe_write per frame plus export_pipe_drain /
// export_verify once per clip (src/batch/BatchRunner.cpp), ONLY when MLVAPP_STAGE_TIMING is on.
// mlv_stage_timing_note / _note_elapsed (src/debug/StageTiming.h) write the thread-local snapshot BEFORE they check the
// enabled flag, so a new note outside the guard would cost a snapshot write (and a getter call / clock read) on every
// export frame with timing off. video_mlv.c and BatchRunner.cpp are not linked into console_tests, so this test reads
// the sources as text (mirrors test_llrawproc_residual_telemetry_wiring.cpp); the behaviour of the batch helper is
// tested natively in tests/pipeline/test_batch_render_stage_timing.cpp.
#include "../common/minitest.h"
#include "../common/repo_paths.h"

#include <QFile>
#include <QRegularExpression>
#include <QString>
#include <QStringList>
#include <QTextStream>

namespace
{

QString readRepoFile(const QString & relativePath)
{
    const QString path = repo_file_path(relativePath);
    ASSERT_FALSE(path.isEmpty());
    QFile file(path);
    ASSERT_TRUE(file.open(QIODevice::ReadOnly | QIODevice::Text));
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

// The body of the first function whose text starts with `signature`, braces matched (the sources hold no brace in a
// string or comment inside these small bodies).
QString functionBody(const QString & source, const QString & signature)
{
    const int at = source.indexOf(signature);
    ASSERT_TRUE(at >= 0);
    const int open = source.indexOf(QLatin1Char('{'), at);
    ASSERT_TRUE(open > at);
    int depth = 0;
    for (int i = open; i < source.size(); ++i) {
        if (source.at(i) == QLatin1Char('{')) ++depth;
        else if (source.at(i) == QLatin1Char('}') && --depth == 0) return source.mid(open + 1, i - open - 1);
    }
    ASSERT_TRUE(false);
    return QString();
}

QString firstStatement(const QString & body)
{
    QString text = body;
    // drop leading comment lines and blank space
    text = text.trimmed();
    while (text.startsWith(QStringLiteral("/*"))) {
        const int end = text.indexOf(QStringLiteral("*/"));
        ASSERT_TRUE(end > 0);
        text = text.mid(end + 2).trimmed();
    }
    const int semi = text.indexOf(QLatin1Char(';'));
    ASSERT_TRUE(semi > 0);
    return text.left(semi + 1).simplified();
}

} // namespace

TEST(ExportRenderPipeTimingWiring, EveryLlrawprocNoteIsFollowedByTheGuardedDualIsoNote)
{
    const QString source = readRepoFile(QStringLiteral("src/mlv/video_mlv.c"));
    // r12 (adversary b6751c6b A1): every llrawproc site notes its run through the one group helper, which writes
    // llrawproc, llrawproc_dual_iso, the outcome marker and the render mark in ONE write; no site writes a llrawproc
    // record on its own, so no record of another thread can land between a run's records.
    const QString groupCall = QStringLiteral("mlv_note_llrawproc_stage_group(frameIndex, ");
    ASSERT_TRUE(countOccurrences(source, groupCall) >= 11);   // 11 sites on 2b79619832444c0a63a8573d04f6cd02a4a113dc
    ASSERT_EQ(0, countOccurrences(source, QStringLiteral("mlv_stage_timing_note_elapsed(\"llrawproc\",")));
    ASSERT_EQ(0, countOccurrences(source, QStringLiteral("mlv_note_llrawproc_dual_iso(")));

    // the helper writes the llrawproc snapshot (as the llrawproc note always did, timing on or off), then the guard:
    // with timing off it reads no getter and writes no dual-ISO snapshot
    const QString body = functionBody(source, QStringLiteral("static inline void mlv_note_llrawproc_stage_group(uint64_t frameIndex, double llrawproc_ms)"));
    ASSERT_TRUE(firstStatement(body) == QStringLiteral("mlv_stage_timing_note_snapshot(\"llrawproc\", frameIndex, llrawproc_ms);"));
    const int guardAt = body.indexOf(QStringLiteral("if (!mlv_stage_timing_enabled()) return;"));
    ASSERT_TRUE(guardAt > 0);
    ASSERT_EQ(1, countOccurrences(source, QStringLiteral("llrpGetLastDualIsoMilliseconds()")));
    ASSERT_EQ(1, countOccurrences(source, QStringLiteral("llrpGetLastDualIsoOutcome()")));
    ASSERT_TRUE(body.indexOf(QStringLiteral("llrpGetLastDualIsoMilliseconds()")) > guardAt);
    ASSERT_TRUE(body.indexOf(QStringLiteral("llrpGetLastDualIsoOutcome()")) > guardAt);

    // EXPORT-RENDER-DUALISO-APPLIED-SIGNAL-1: the group names one 0.000 marker for each of the three recorded outcomes
    // (none for UNKNOWN), after the two timing records, and is written by the one group write of StageTiming.h.
    const QString emitter = functionBody(source, QStringLiteral("static void mlv_emit_llrawproc_stage_group("));
    for (const char * name : { "LLRP_DUAL_ISO_OUTCOME_APPLIED) ? MLV_STAGE_LLRAWPROC_DUAL_ISO_APPLIED",
                               "LLRP_DUAL_ISO_OUTCOME_NOT_APPLIED) ? MLV_STAGE_LLRAWPROC_DUAL_ISO_NOT_APPLIED",
                               "LLRP_DUAL_ISO_OUTCOME_NOT_ATTEMPTED) ? MLV_STAGE_LLRAWPROC_DUAL_ISO_NOT_ATTEMPTED" }) {
        ASSERT_EQ(1, countOccurrences(emitter, QString::fromLatin1(name)));
    }
    const int llrawprocAt = emitter.indexOf(QStringLiteral("{ \"llrawproc\", llrawproc_ms },"));
    const int dualAt = emitter.indexOf(QStringLiteral("{ MLV_STAGE_LLRAWPROC_DUAL_ISO, dual_iso_ms },"));
    const int markerAt = emitter.indexOf(QStringLiteral("{ marker, 0.0 },"));
    const int markAt = emitter.indexOf(QStringLiteral("{ MLV_STAGE_LLRAWPROC_DUAL_ISO_RENDER, 0.0 },"));
    ASSERT_TRUE(llrawprocAt > 0);
    ASSERT_TRUE(dualAt > llrawprocAt);
    ASSERT_TRUE(markerAt > dualAt);
    ASSERT_TRUE(markAt > markerAt);
    ASSERT_TRUE(emitter.contains(QStringLiteral("const int count = !marker ? 2 : (render ? 4 : 3);")));
    ASSERT_EQ(1, countOccurrences(emitter, QStringLiteral("mlv_stage_timing_note_group(frameIndex, group, count);")));
    ASSERT_EQ(0, countOccurrences(emitter, QStringLiteral("mlv_stage_timing_note_elapsed(")));
    const QString header = readRepoFile(QStringLiteral("src/debug/StageTiming.h"));
    const QString groupWrite = functionBody(header, QStringLiteral("static inline void mlv_stage_timing_note_group("));
    ASSERT_EQ(1, countOccurrences(groupWrite, QStringLiteral("fwrite(text, 1, used, stream);")));
    ASSERT_EQ(0, countOccurrences(groupWrite, QStringLiteral("fprintf(")));

    // r5 (adversary 22d1a0a7 A1): the render-decode mark follows the outcome marker, only while the render entry is on
    // the thread; the one entry that raises the depth is the public getMlvProcessedFrame16, which restores it.
    ASSERT_TRUE(body.contains(QStringLiteral("g_mlv_render_decode_depth > 0")));
    ASSERT_EQ(1, countOccurrences(source, QStringLiteral("MLV_STAGE_LLRAWPROC_DUAL_ISO_RENDER")));
    ASSERT_EQ(1, countOccurrences(source, QStringLiteral("++g_mlv_render_decode_depth;")));
    ASSERT_EQ(1, countOccurrences(source, QStringLiteral("--g_mlv_render_decode_depth;")));
    const QString entry = functionBody(source, QStringLiteral("void getMlvProcessedFrame16(mlvObject_t * video, uint64_t frameIndex, uint16_t * outputFrame, int threads)"));
    ASSERT_TRUE(entry.contains(QStringLiteral("++g_mlv_render_decode_depth;")));
    ASSERT_TRUE(entry.contains(QStringLiteral("--g_mlv_render_decode_depth;")));
}

TEST(ExportRenderPipeTimingWiring, StageNamesAreTheJudgesNames)
{
    const QString header = readRepoFile(QStringLiteral("src/debug/StageTiming.h"));
    const char * const pairs[][2] = {
        { "MLV_STAGE_LLRAWPROC_DUAL_ISO", "\"llrawproc_dual_iso\"" },
        { "MLV_STAGE_LLRAWPROC_DUAL_ISO_APPLIED", "\"llrawproc_dual_iso_applied\"" },
        { "MLV_STAGE_LLRAWPROC_DUAL_ISO_NOT_APPLIED", "\"llrawproc_dual_iso_not_applied\"" },
        { "MLV_STAGE_LLRAWPROC_DUAL_ISO_NOT_ATTEMPTED", "\"llrawproc_dual_iso_not_attempted\"" },
        { "MLV_STAGE_LLRAWPROC_DUAL_ISO_RENDER", "\"llrawproc_dual_iso_render\"" },
        { "MLV_STAGE_EXPORT_SCALE", "\"export_scale\"" },
        { "MLV_STAGE_EXPORT_PIPE_WRITE", "\"export_pipe_write\"" },
        { "MLV_STAGE_EXPORT_PIPE_DRAIN", "\"export_pipe_drain\"" },
        { "MLV_STAGE_EXPORT_VERIFY", "\"export_verify\"" },
    };
    for (const auto & pair : pairs) {
        const QRegularExpression define(QStringLiteral("#define\\s+%1\\s+%2").arg(QLatin1String(pair[0]), QRegularExpression::escape(QLatin1String(pair[1]))));
        ASSERT_TRUE(define.match(header).hasMatch());
    }
}

TEST(ExportRenderPipeTimingWiring, EveryBatchExportNoteGoesThroughTheGuardedHelper)
{
    const QString runner = readRepoFile(QStringLiteral("src/batch/BatchRunner.cpp"));
    ASSERT_TRUE(runner.contains(QStringLiteral("#include \"BatchRenderStageTiming.h\"")));
    // no direct note: every export stage is noted by the helper, whose note is inside `if( !on ) return;`
    ASSERT_EQ(0, countOccurrences(runner, QStringLiteral("mlv_stage_timing_note(")));
    // (a source needle, not a duration: the name of StageTiming.h's precomputed-value note)
    const QString precomputedNote = QStringLiteral("mlv_stage_timing_note_elapsed(");
    ASSERT_EQ(0, countOccurrences(runner, precomputedNote));
    ASSERT_EQ(0, countOccurrences(runner, QStringLiteral("mlv_stage_timing_now(")));
    const QStringList stages = { QStringLiteral("MLV_STAGE_EXPORT_SCALE"), QStringLiteral("MLV_STAGE_EXPORT_PIPE_WRITE"),
                                 QStringLiteral("MLV_STAGE_EXPORT_PIPE_DRAIN"), QStringLiteral("MLV_STAGE_EXPORT_VERIFY") };
    for (const QString & stage : stages) {
        ASSERT_EQ(1, countOccurrences(runner, stage));
        ASSERT_EQ(1, countOccurrences(runner, QStringLiteral("stageTiming.note( %1,").arg(stage)));
    }
    // the stage-timing flag is read once, before the frame loop
    const int declared = runner.indexOf(QStringLiteral("const BatchRenderStageTiming stageTiming;"));
    const int loop = runner.indexOf(QStringLiteral("for( uint32_t frameIndex = cutIn - 1; frameIndex < cutOut; frameIndex++ )"));
    ASSERT_TRUE(declared > 0);
    ASSERT_TRUE(loop > declared);

    const QString helper = readRepoFile(QStringLiteral("src/batch/BatchRenderStageTiming.h"));
    ASSERT_TRUE(firstStatement(functionBody(helper, QStringLiteral("void note("))) == QStringLiteral("if( !on ) return;"));
    ASSERT_TRUE(firstStatement(functionBody(helper, QStringLiteral("double start() const"))) == QStringLiteral("return on ? mlv_stage_timing_now() : 0.0;"));
}

// BATCH-SCALE-POOL-HOIST-1 r2: the old rule here (EXPORT-RENDER-PIPE-TIMING-1 r5, sol r4 B5) wanted the avir worker pool in
// a block of its own between the clock start and the export_scale note, so that the join in the pool's destructor
// (platform/qt/avir/ThreadPool.h) was timed. That rule is gone because its reason is gone: the runner no longer makes and
// joins a pool on every frame. One pool, one vars object and one resizer serve the whole clip, so there is no join inside
// the loop to time. The rule is now: exactly one of each, declared at the function's own depth after the guard object
// `stageTiming` and before the frame loop, none made or replaced inside the loop; and in the loop the clock starts before
// the only resizeImage call and the note follows that call.
namespace
{

// The source with every comment and the content of every string and character literal blanked, same length, so a rule never
// reads a name out of a comment and every index still holds.
QString codeOnly(const QString & source)
{
    QString code = source;
    const auto blank = [&code](int i) { if (code.at(i) != QLatin1Char('\n')) code[i] = QLatin1Char(' '); };
    int i = 0;
    while (i < source.size()) {
        const QChar c = source.at(i);
        const QChar next = i + 1 < source.size() ? source.at(i + 1) : QChar();
        if (c == QLatin1Char('/') && next == QLatin1Char('/')) {
            while (i < source.size() && source.at(i) != QLatin1Char('\n')) blank(i++);
        } else if (c == QLatin1Char('/') && next == QLatin1Char('*')) {
            const int close = source.indexOf(QStringLiteral("*/"), i + 2);
            const int end = close < 0 ? static_cast<int>(source.size()) : close + 2;
            while (i < end) blank(i++);
        } else if (c == QLatin1Char('"') || c == QLatin1Char('\'')) {
            ++i;
            while (i < source.size() && source.at(i) != c) {
                if (source.at(i) == QLatin1Char('\\') && i + 1 < source.size()) blank(i++);
                blank(i++);
            }
            ++i;
        } else {
            ++i;
        }
    }
    return code;
}

int matchCount(const QString & text, const QString & pattern)
{
    int count = 0;
    QRegularExpressionMatchIterator it = QRegularExpression(pattern).globalMatch(text);
    while (it.hasNext()) { it.next(); ++count; }
    return count;
}

int braceDepth(const QString & text, int from, int to)
{
    int depth = 0;
    for (int i = from; i < to; ++i) {
        if (text.at(i) == QLatin1Char('{')) ++depth;
        else if (text.at(i) == QLatin1Char('}')) --depth;
    }
    return depth;
}

// The first rule of the contract that `source` (the text of BatchRunner.cpp) breaks, or "" when it keeps all of them.
std::string brokenScaleRule(const QString & source)
{
    const QString code = codeOnly(source);

    // exactly one of each in the whole file: one holder and one construction (the vars object is its own holder)
    if (matchCount(code, QStringLiteral("\\bavir_scale_thread_pool\\b")) != 2
        || matchCount(code, QStringLiteral("\\bmake_unique\\s*<\\s*avir_scale_thread_pool\\s*>")) != 1) return "one-pool";
    if (matchCount(code, QStringLiteral("\\bCImageResizerVars\\b")) != 1) return "one-vars";
    if (matchCount(code, QStringLiteral("\\bCImageResizer\\s*<")) != 2
        || matchCount(code, QStringLiteral("\\bmake_unique\\s*<\\s*avir\\s*::\\s*CImageResizer\\s*<")) != 1) return "one-resizer";
    if (matchCount(code, QStringLiteral("\\bresizeImage\\s*\\(")) != 1) return "one-resize-call";

    const int guard = code.indexOf(QStringLiteral("const BatchRenderStageTiming stageTiming;"));
    const int loop = code.indexOf(QStringLiteral("for( uint32_t frameIndex = cutIn - 1; frameIndex < cutOut; frameIndex++ )"));
    if (guard < 0 || loop < guard) return "guard-before-loop";
    const int loopOpen = code.indexOf(QLatin1Char('{'), loop);
    if (loopOpen < 0) return "loop-body";
    int loopClose = loopOpen;
    for (int depth = 0; loopClose < code.size(); ++loopClose) {
        if (code.at(loopClose) == QLatin1Char('{')) ++depth;
        else if (code.at(loopClose) == QLatin1Char('}') && --depth == 0) break;
    }
    if (loopClose >= code.size()) return "loop-body";

    // the three holders: after the guard, before the loop, at the guard's own depth (so they live until the function returns)
    const int pool = code.indexOf(QStringLiteral("std::unique_ptr<avir_scale_thread_pool> scalingPool;"));
    const int vars = code.indexOf(QStringLiteral("avir::CImageResizerVars scalingVars;"));
    const int resizer = code.indexOf(QStringLiteral("std::unique_ptr<avir::CImageResizer<>> scalingResizer;"));
    for (const int at : { pool, vars, resizer }) {
        if (at < guard || at > loop) return "holders-between-guard-and-loop";
        if (braceDepth(code, guard, at) != 0) return "holders-at-function-depth";
    }
    // destroyed in reverse: the resizer and the vars go before the pool they point at
    if (!(pool < vars && vars < resizer)) return "pool-declared-first";

    // the constructions and the hand-over, once each, before the loop
    for (const QString & text : { QStringLiteral("scalingPool = std::make_unique<avir_scale_thread_pool>();"),
                                  QStringLiteral("scalingVars.ThreadPool = scalingPool.get();"),
                                  QStringLiteral("scalingResizer = std::make_unique<avir::CImageResizer<>>( 16, 0, roptions );") }) {
        const int at = code.indexOf(text);
        if (countOccurrences(code, text) != 1 || at < resizer || at > loop) return "made-between-guard-and-loop";
    }

    // the loop only uses them: no reset, no assignment, one call
    const QString body = code.mid(loopOpen, loopClose - loopOpen);
    if (matchCount(body, QStringLiteral("\\bscalingPool\\b")) != 0
        || matchCount(body, QStringLiteral("\\bscalingVars\\b")) != 1
        || matchCount(body, QStringLiteral("\\bscalingResizer\\b")) != 1
        || !QRegularExpression(QStringLiteral("scalingResizer->resizeImage\\(")).match(body).hasMatch()
        || !QRegularExpression(QStringLiteral(",\\s*&scalingVars\\s*\\);")).match(body).hasMatch()) return "loop-only-uses-them";

    // the clock around the only call, in one block of the loop
    const QString startText = QStringLiteral("const double scaleStart = stageTiming.start();");
    const QString noteText = QStringLiteral("stageTiming.note( MLV_STAGE_EXPORT_SCALE, frameIndex, scaleStart );");
    if (countOccurrences(code, startText) != 1 || countOccurrences(code, noteText) != 1) return "one-stamp";
    const int start = body.indexOf(startText);
    const int call = body.indexOf(QStringLiteral("resizeImage("));
    const int note = body.indexOf(noteText);
    if (start < 0 || call < 0 || note < 0) return "stamp-in-loop";
    if (start > call) return "clock-before-call";
    if (note < call) return "note-after-call";
    if (braceDepth(body, start, call) != 0 || braceDepth(body, call, note) != 0) return "stamp-in-one-block";
    return std::string();
}

} // namespace

TEST(ExportRenderPipeTimingWiring, OnePoolServesTheClipAndTheScaleStampTimesTheResizeCall)
{
    const QString runner = readRepoFile(QStringLiteral("src/batch/BatchRunner.cpp"));
    ASSERT_EQ(std::string(), brokenScaleRule(runner));
}

// Every clause of the contract above goes RED on a source text that breaks it (a mutant of the live file, edited in memory).
TEST(ExportRenderPipeTimingWiring, EveryClauseOfThePoolContractIsRedOnItsMutant)
{
    const QString runner = readRepoFile(QStringLiteral("src/batch/BatchRunner.cpp"));
    ASSERT_EQ(std::string(), brokenScaleRule(runner));

    const QString guard = QStringLiteral("    const BatchRenderStageTiming stageTiming;\n");
    const QString poolHolder = QStringLiteral("    std::unique_ptr<avir_scale_thread_pool> scalingPool;\n");
    const QString varsHolder = QStringLiteral("    avir::CImageResizerVars scalingVars;\n");
    const QString resizerHolder = QStringLiteral("    std::unique_ptr<avir::CImageResizer<>> scalingResizer;\n");
    const QString poolMake = QStringLiteral("        scalingPool = std::make_unique<avir_scale_thread_pool>();\n");
    const QString handOver = QStringLiteral("        scalingVars.ThreadPool = scalingPool.get();\n");
    const QString resizerMake = QStringLiteral("        scalingResizer = std::make_unique<avir::CImageResizer<>>( 16, 0, roptions );\n");
    const QString loopHead = QStringLiteral("    for( uint32_t frameIndex = cutIn - 1; frameIndex < cutOut; frameIndex++ )\n    {\n");
    const QString clock = QStringLiteral("            const double scaleStart = stageTiming.start();\n");
    const QString note = QStringLiteral("            stageTiming.note( MLV_STAGE_EXPORT_SCALE, frameIndex, scaleStart );\n");
    const int callAt = runner.indexOf(QStringLiteral("            scalingResizer->resizeImage("));
    ASSERT_TRUE(callAt > 0);
    const QString call = runner.mid(callAt, runner.indexOf(QStringLiteral(";\n"), callAt) + 2 - callAt);
    for (const QString & text : { guard, poolHolder, varsHolder, resizerHolder, poolMake, handOver, resizerMake, loopHead, clock, note, call }) {
        ASSERT_EQ(1, countOccurrences(runner, text));
    }

    struct Edit { QString from; QString to; };
    struct Mutant { const char * name; const char * rule; QList<Edit> edits; };
    const QString oldBlock = QStringLiteral(
        "            {\n"
        "                avir_scale_thread_pool scaling_pool;\n"
        "                avir::CImageResizerVars vars; vars.ThreadPool = &scaling_pool;\n"
        "                avir::CImageResizerParamsUltra roptions;\n"
        "                avir::CImageResizer<> image_resizer( 16, 0, roptions );\n"
        "                image_resizer.resizeImage( frameBuffer, srcWidth, srcHeight, 0, scaledBuffer, outWidth, outHeight, 3, 0, &vars );\n"
        "            }\n");
    const QList<Mutant> mutants = {
        { "a pool, vars and resizer per frame, as before the hoist", "one-pool",
          { { poolHolder, QString() }, { varsHolder, QString() }, { resizerHolder, QString() }, { poolMake, QString() },
            { handOver, QString() }, { resizerMake, QString() }, { call, oldBlock } } },
        { "a second pool in the loop", "one-pool", { { clock, clock + QStringLiteral("            avir_scale_thread_pool second;\n") } } },
        { "a second pool before the loop", "one-pool", { { poolHolder, poolHolder + QStringLiteral("    avir_scale_thread_pool second;\n") } } },
        { "a second vars object in the loop", "one-vars", { { clock, clock + QStringLiteral("            avir::CImageResizerVars second;\n") } } },
        { "a second resizer in the loop", "one-resizer", { { clock, clock + QStringLiteral("            avir::CImageResizer<> second( 16, 0 );\n") } } },
        { "a second resize call", "one-resize-call", { { call, call + call } } },
        { "the guard object after the loop head", "guard-before-loop", { { guard, QString() }, { loopHead, loopHead + guard } } },
        { "the pool's holder before the guard", "holders-between-guard-and-loop", { { poolHolder, QString() }, { guard, poolHolder + guard } } },
        { "the vars before the guard", "holders-between-guard-and-loop", { { varsHolder, QString() }, { guard, varsHolder + guard } } },
        { "the resizer's holder before the guard", "holders-between-guard-and-loop", { { resizerHolder, QString() }, { guard, resizerHolder + guard } } },
        { "the pool's holder in the loop", "holders-between-guard-and-loop", { { poolHolder, QString() }, { loopHead, loopHead + poolHolder } } },
        { "the vars in the loop", "holders-between-guard-and-loop", { { varsHolder, QString() }, { loopHead, loopHead + varsHolder } } },
        { "the resizer's holder in the loop", "holders-between-guard-and-loop", { { resizerHolder, QString() }, { loopHead, loopHead + resizerHolder } } },
        { "a holder in a block of its own", "holders-at-function-depth", { { varsHolder, QStringLiteral("    {\n") + varsHolder + QStringLiteral("    }\n") } } },
        { "the pool declared last, so destroyed first", "pool-declared-first", { { poolHolder, QString() }, { resizerHolder, resizerHolder + poolHolder } } },
        { "the pool made in the loop", "made-between-guard-and-loop", { { poolMake, QString() }, { clock, clock + poolMake } } },
        { "the resizer made in the loop", "made-between-guard-and-loop", { { resizerMake, QString() }, { clock, clock + resizerMake } } },
        { "the pool never handed to the vars", "made-between-guard-and-loop", { { handOver, QString() } } },
        { "the hand-over only in a comment", "made-between-guard-and-loop", { { handOver, QStringLiteral("        // scalingVars.ThreadPool = scalingPool.get();\n") } } },
        { "the pool reset in the loop", "loop-only-uses-them", { { note, note + QStringLiteral("            scalingPool.reset();\n") } } },
        { "the call without the shared vars", "loop-only-uses-them", { { QStringLiteral("3, 0, &scalingVars );"), QStringLiteral("3, 0 );") } } },
        { "no clock", "one-stamp", { { clock, QStringLiteral("            const double scaleStart = 0.0;\n") } } },
        { "a second note", "one-stamp", { { note, note + note } } },
        { "the clock before the loop", "stamp-in-loop", { { clock, QString() }, { loopHead, clock + loopHead } } },
        { "the clock after the call", "clock-before-call", { { clock, QString() }, { call, call + clock } } },
        { "the note before the call", "note-after-call", { { note, QString() }, { call, note + call } } },
        { "the note in another block than the call", "stamp-in-one-block",
          { { note, QStringLiteral("            {\n") + note + QStringLiteral("            }\n") } } },
    };
    for (const Mutant & mutant : mutants) {
        QString text = runner;
        for (const Edit & edit : mutant.edits) {
            ASSERT_EQ(1, countOccurrences(text, edit.from));   // the edit lands, exactly once
            text.replace(edit.from, edit.to);
        }
        const std::string broken = brokenScaleRule(text);
        if (broken != mutant.rule) std::cerr << "mutant: " << mutant.name << "\n";
        ASSERT_EQ(std::string(mutant.rule), broken);
    }
}
