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

// EXPORT-PIPELINE-OVERLAP-PROFILE-1: the rendered export sets the encoder queue limit once, 4 frames of the size it pipes,
// after the frame buffers are checked and before the frame loop, with the cancel check as shouldStop; and it writes the
// pipe summary once, as the last thing before it answers success: a write that blocks must not hold the output back, so it
// comes after the publication and after the lines that report it. A failed or cancelled export has returned before.
TEST(ExportRenderPipeTimingWiring, TheRenderedExportBoundsTheEncoderQueueAndSummarisesItOnce)
{
    const QString runner = readRepoFile(QStringLiteral("src/batch/BatchRunner.cpp"));
    const int function = runner.indexOf(QStringLiteral("int BatchRunner::exportRenderedVideoFile("));
    ASSERT_TRUE(function > 0);

    ASSERT_EQ(1, countOccurrences(runner, QStringLiteral("setQueueLimit(")));
    const int limitAt = runner.indexOf(QStringLiteral("pipeline.setQueueLimit("));
    ASSERT_TRUE(limitAt > function);
    const QString limitCall = runner.mid(limitAt, runner.indexOf(QLatin1Char(';'), limitAt) + 1 - limitAt).simplified();
    ASSERT_TRUE(limitCall == QStringLiteral("pipeline.setQueueLimit( 4 * static_cast<qint64>( ( scaled ? scaledPixels : sourcePixels ) * sizeof(uint16_t) ), &BatchRenderCancelScope::cancelled );"));
    const int bufferCheck = runner.indexOf(QStringLiteral("could not allocate rendered-video frame buffers."), function);
    const int loop = runner.indexOf(QStringLiteral("for( uint32_t frameIndex = cutIn - 1; frameIndex < cutOut; frameIndex++ )"), function);
    ASSERT_TRUE(bufferCheck > function);
    ASSERT_TRUE(limitAt > bufferCheck);
    ASSERT_TRUE(loop > limitAt);

    ASSERT_EQ(1, countOccurrences(runner, QStringLiteral("pipeSummary(")));
    const int drainNote = runner.indexOf(QStringLiteral("stageTiming.note( MLV_STAGE_EXPORT_PIPE_DRAIN, cutOut - 1, drainStart );"), loop);
    ASSERT_TRUE(drainNote > loop);
    ASSERT_TRUE(runner.mid(runner.indexOf(QLatin1Char(';'), drainNote) + 1, 200).simplified().startsWith(QStringLiteral("} const QString diagnostics =")));
    const int published = runner.indexOf(QStringLiteral("if( !BatchRunner::publishRenderedOutput( partialPath, finalPath ) )"), drainNote);
    const int done = runner.indexOf(QStringLiteral("[BATCH] DONE %1 exported="), published);
    const QString summary = QStringLiteral("stageTiming.pipeSummary( pipeline.queueCounters() );");
    const int summaryAt = runner.indexOf(summary, function);
    ASSERT_TRUE(published > drainNote);
    ASSERT_TRUE(done > published);
    if (summaryAt < done) std::cerr << "the pipe summary is written before the output is published and reported (BatchRunner.cpp)\n";
    ASSERT_TRUE(summaryAt > done);
    ASSERT_TRUE(runner.mid(summaryAt + summary.length(), 100).simplified().startsWith(QStringLiteral("return 0; }")));

    const QString helper = readRepoFile(QStringLiteral("src/batch/BatchRenderStageTiming.h"));
    ASSERT_TRUE(firstStatement(functionBody(helper, QStringLiteral("void pipeSummary("))) == QStringLiteral("if( !on ) return;"));
}

// r5 (sol r4 B5): the avir worker pool joins its threads in its destructor (platform/qt/avir/ThreadPool.h), so a note
// written inside the pool's scope stops the clock before that join and leaves it in the untimed residual. The pool, the
// resizer and its vars live in a block that closes BEFORE the export_scale note, and the clock starts before that block.
TEST(ExportRenderPipeTimingWiring, TheScaleStampTimesTheWorkerPoolTeardown)
{
    const QString runner = readRepoFile(QStringLiteral("src/batch/BatchRunner.cpp"));
    const int start = runner.indexOf(QStringLiteral("const double scaleStart = stageTiming.start();"));
    const int pool = runner.indexOf(QStringLiteral("avir_scale_thread_pool scaling_pool;"));
    const int note = runner.indexOf(QStringLiteral("stageTiming.note( MLV_STAGE_EXPORT_SCALE, frameIndex, scaleStart );"));
    ASSERT_TRUE(start > 0);
    ASSERT_TRUE(pool > start);
    ASSERT_TRUE(note > pool);
    ASSERT_EQ(1, countOccurrences(runner, QStringLiteral("avir_scale_thread_pool scaling_pool;")));
    // the pool's enclosing block opens between the clock start and the pool, and closes between the pool and the note
    int depth = 0;
    for (int i = start; i < pool; ++i) {
        if (runner.at(i) == QLatin1Char('{')) ++depth;
        else if (runner.at(i) == QLatin1Char('}')) --depth;
    }
    if (depth < 1) std::cerr << "the worker pool is not in a block of its own after the clock start (BatchRunner.cpp)\n";
    ASSERT_TRUE(depth >= 1);
    const int poolDepth = depth;
    for (int i = pool; i < note; ++i) {
        if (runner.at(i) == QLatin1Char('{')) ++depth;
        else if (runner.at(i) == QLatin1Char('}')) --depth;
    }
    if (depth >= poolDepth) std::cerr << "the export_scale note is inside the worker pool's scope (BatchRunner.cpp)\n";
    ASSERT_TRUE(depth < poolDepth);
}
