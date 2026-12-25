/*!
 * \file test_batch_render_stage_timing.cpp
 * \brief EXPORT-RENDER-PIPE-TIMING-1: the rendered batch export's stage notes (src/batch/BatchRenderStageTiming.h, the
 *        helper BatchRunner.cpp times export_scale, export_pipe_write, export_pipe_drain and export_verify through).
 *        With MLVAPP_STAGE_TIMING unset the helper reads no clock, writes no thread-local snapshot record and opens no
 *        stage-timing file; with MLVAPP_STAGE_TIMING=1 it writes the exact `[mlv-stage-timing] frame=N stage=NAME ms=X`
 *        line the dual-venue judge parses. mlv_stage_timing_enabled() caches the flag for the life of the process, so
 *        each setting runs in a re-exec of this binary (filtered to the child test) with its own environment.
 */

#include "../common/minitest.h"

#include "../../src/batch/BatchRenderStageTiming.h"

#include <QByteArray>
#include <QCoreApplication>
#include <QFile>
#include <QProcess>
#include <QProcessEnvironment>
#include <QRegularExpression>
#include <QSet>
#include <QString>
#include <QStringList>
#include <QTemporaryDir>

#include <cstring>
#include <iostream>
#include <vector>

#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#else
#include <fcntl.h>
#include <unistd.h>
#endif

namespace
{

const char * const kChildModeVar = "MLVAPP_TEST_BATCH_RENDER_STAGE_TIMING_CHILD";
const uint64_t kChildFrame = 41;

const char * const kExportStages[] = {
    MLV_STAGE_EXPORT_SCALE,
    MLV_STAGE_EXPORT_PIPE_WRITE,
    MLV_STAGE_EXPORT_PIPE_DRAIN,
    MLV_STAGE_EXPORT_VERIFY,
};

bool snapshotHasStage(const char * stage)
{
    const mlv_stage_timing_snapshot_t * snapshot = mlv_stage_timing_get_snapshot();
    for (int i = 0; i < MLV_STAGE_TIMING_SNAPSHOT_CAPACITY; ++i) {
        if (snapshot->entries[i].used && std::strcmp(snapshot->entries[i].stage, stage) == 0) return true;
    }
    return false;
}

struct ChildRun
{
    int exitCode = -1;
    bool finished = false;
    QString output;
};

// the field names of export_process::QueueCounters (platform/qt/ExportProcess.h); every value is a different one
struct SampleQueueCounters
{
    uint64_t frames = 120;
    uint64_t framesWaited = 37;
    double waitedMs = 1234.5678;
    uint64_t pipeEmptyFrames = 5;
    int64_t peakQueuedBytes = 5000000001;   // past 32 bits
    int64_t limitBytes = 6000000002;
};

ChildRun runChild(const QString & mode, const QString & timingFile, bool timingOn,
                  const QString & childTest = QStringLiteral("BatchRenderStageTiming.ChildRunUnderTheReExec"),
                  int finishMs = 120000)
{
    QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
    env.remove(QStringLiteral("MLVAPP_STAGE_TIMING"));
    env.remove(QStringLiteral("MLVAPP_STAGE_TIMING_FILE"));
    env.insert(QString::fromLatin1(kChildModeVar), mode);
    env.insert(QStringLiteral("MLVAPP_STAGE_TIMING_FILE"), timingFile);
    if (timingOn) env.insert(QStringLiteral("MLVAPP_STAGE_TIMING"), QStringLiteral("1"));

    QProcess child;
    child.setProcessEnvironment(env);
    child.setProcessChannelMode(QProcess::MergedChannels);
    child.start(QCoreApplication::applicationFilePath(),
                { QStringLiteral("--gtest_filter=") + childTest });
    ChildRun run;
    if (!child.waitForStarted(30000)) return run;
    run.finished = child.waitForFinished(finishMs);
    if (!run.finished) child.kill();
    run.output = QString::fromLocal8Bit(child.readAll());
    run.exitCode = child.exitCode();
    return run;
}

// Puts a pipe that nobody reads in the place of stderr, with less room left in it than the summary line needs, and answers
// the old stderr (-1 on a failure).
int replaceStderrByAFullPipe()
{
    int ends[2] = { -1, -1 };
#ifdef _WIN32
    const int saved = _dup(2);
    if (_pipe(ends, 4096, _O_BINARY) != 0 || _dup2(ends[1], 2) != 0) return -1;
    const std::vector<char> filler(4096 - 80, 'x');
    return _write(2, filler.data(), static_cast<unsigned>(filler.size())) == static_cast<int>(filler.size()) ? saved : -1;
#else
    const int saved = dup(2);
    if (pipe(ends) != 0 || dup2(ends[1], 2) != 2) return -1;
    const int flags = fcntl(2, F_GETFL);
    if (fcntl(2, F_SETFL, flags | O_NONBLOCK) != 0) return -1;
    const std::vector<char> filler(4096, 'x');
    while (write(2, filler.data(), filler.size()) > 0) {}
    return fcntl(2, F_SETFL, flags) == 0 ? saved : -1;
#endif
}

void restoreStderr(int saved)
{
#ifdef _WIN32
    _dup2(saved, 2);
#else
    dup2(saved, 2);
#endif
}

} // namespace

// Runs only under the re-exec below (the mode variable unset is a no-op pass, so the hosted shards may run it directly).
TEST(BatchRenderStageTiming, ChildRunUnderTheReExec)
{
    const QByteArray mode = qgetenv(kChildModeVar);
    if (mode.isEmpty()) return;

    mlv_stage_timing_reset_snapshot();
    const BatchRenderStageTiming stageTiming;
    const double start = stageTiming.start();
    for (const char * stage : kExportStages) stageTiming.note(stage, kChildFrame, start);

    const mlv_stage_timing_snapshot_t * snapshot = mlv_stage_timing_get_snapshot();
    if (mode == "off") {
        ASSERT_FALSE(stageTiming.on);
        ASSERT_TRUE(start == 0.0);   // no clock read
        ASSERT_FALSE(snapshot->has_frame_index);
        for (int i = 0; i < MLV_STAGE_TIMING_SNAPSHOT_CAPACITY; ++i) ASSERT_FALSE(snapshot->entries[i].used);
    } else {
        ASSERT_TRUE(mode == "on");
        ASSERT_TRUE(stageTiming.on);
        ASSERT_TRUE(start > 0.0);
        ASSERT_TRUE(snapshot->has_frame_index);
        ASSERT_EQ(kChildFrame, snapshot->frame_index);
        for (const char * stage : kExportStages) ASSERT_TRUE(snapshotHasStage(stage));
    }
}

TEST(BatchRenderStageTiming, NotesNothingWhenTimingIsOffAndTheExactRecordWhenOn)
{
    if (!qgetenv(kChildModeVar).isEmpty()) return;   // a child never re-executes itself

    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString offFile = dir.filePath(QStringLiteral("stage-timing-off.log"));
    const QString onFile = dir.filePath(QStringLiteral("stage-timing-on.log"));
    const QString childPass = QStringLiteral("[PASS] BatchRenderStageTiming.ChildRunUnderTheReExec");

    const ChildRun off = runChild(QStringLiteral("off"), offFile, false);
    if (off.exitCode != 0) std::cerr << off.output.toStdString() << "\n";
    ASSERT_TRUE(off.finished);
    ASSERT_EQ(0, off.exitCode);
    ASSERT_TRUE(off.output.contains(childPass));
    ASSERT_FALSE(QFile::exists(offFile));   // timing off: the stage-timing file is never opened

    const ChildRun on = runChild(QStringLiteral("on"), onFile, true);
    if (on.exitCode != 0) std::cerr << on.output.toStdString() << "\n";
    ASSERT_TRUE(on.finished);
    ASSERT_EQ(0, on.exitCode);
    ASSERT_TRUE(on.output.contains(childPass));

    QFile log(onFile);
    ASSERT_TRUE(log.open(QIODevice::ReadOnly | QIODevice::Text));
    const QStringList lines = QString::fromUtf8(log.readAll()).split(QLatin1Char('\n'), Qt::SkipEmptyParts);
    // the judge's record grammar (tools/profiling/dual-venue/DualVenueRunner.psm1 $script:ExportStageLogRecord)
    const QRegularExpression record(QStringLiteral(
        "^\\[mlv-stage-timing\\] frame=(?<f>[0-9]{1,12}) stage=(?<s>[a-z0-9_]{1,64}) ms=(?<ms>[0-9]{1,12}(?:\\.[0-9]{1,9})?)$"));
    QSet<QString> seen;
    for (const QString & line : lines) {
        const QRegularExpressionMatch hit = record.match(line);
        if (!hit.hasMatch()) std::cerr << "not a stage record: " << line.toStdString() << "\n";
        ASSERT_TRUE(hit.hasMatch());
        ASSERT_TRUE(hit.captured(QStringLiteral("f")) == QStringLiteral("41"));
        ASSERT_FALSE(seen.contains(hit.captured(QStringLiteral("s"))));
        seen.insert(hit.captured(QStringLiteral("s")));
    }
    ASSERT_EQ(4, lines.size());
    for (const char * stage : kExportStages) ASSERT_TRUE(seen.contains(QString::fromLatin1(stage)));
}

// EXPORT-PIPELINE-OVERLAP-PROFILE-1: runs only under the re-exec below, like the child test above.
TEST(BatchRenderStageTiming, PipeSummaryChildRunUnderTheReExec)
{
    const QByteArray mode = qgetenv(kChildModeVar);
    if (mode.isEmpty()) return;

    mlv_stage_timing_reset_snapshot();
    const BatchRenderStageTiming stageTiming;
    ASSERT_TRUE(stageTiming.on == (mode != "pipe-summary-off"));
    const int savedStderr = mode == "pipe-summary-full-pipe" ? replaceStderrByAFullPipe() : -1;
    ASSERT_TRUE(savedStderr >= 0 || mode != "pipe-summary-full-pipe");
    stageTiming.pipeSummary(SampleQueueCounters());
    if (savedStderr >= 0) restoreStderr(savedStderr);
    ASSERT_FALSE(mlv_stage_timing_get_snapshot()->has_frame_index);   // it is not a stage
}

TEST(BatchRenderStageTiming, PipeSummaryIsOneUntaggedLineAndNothingWhenTimingIsOff)
{
    if (!qgetenv(kChildModeVar).isEmpty()) return;   // a child never re-executes itself

    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString offFile = dir.filePath(QStringLiteral("pipe-summary-off.log"));
    const QString onFile = dir.filePath(QStringLiteral("pipe-summary-on.log"));
    const QString childTest = QStringLiteral("BatchRenderStageTiming.PipeSummaryChildRunUnderTheReExec");

    const ChildRun off = runChild(QStringLiteral("pipe-summary-off"), offFile, false, childTest);
    if (off.exitCode != 0) std::cerr << off.output.toStdString() << "\n";
    ASSERT_TRUE(off.finished);
    ASSERT_EQ(0, off.exitCode);
    ASSERT_TRUE(off.output.contains(QStringLiteral("[PASS] ") + childTest));
    ASSERT_FALSE(QFile::exists(offFile));   // timing off: the stage-timing file is never opened

    const ChildRun on = runChild(QStringLiteral("pipe-summary-on"), onFile, true, childTest);
    if (on.exitCode != 0) std::cerr << on.output.toStdString() << "\n";
    ASSERT_TRUE(on.finished);
    ASSERT_EQ(0, on.exitCode);
    ASSERT_TRUE(on.output.contains(QStringLiteral("[PASS] ") + childTest));

    QFile log(onFile);
    ASSERT_TRUE(log.open(QIODevice::ReadOnly | QIODevice::Text));
    const QString text = QString::fromUtf8(log.readAll());
    ASSERT_FALSE(text.contains(QStringLiteral("[mlv-stage-timing]")));   // the evidence reader reads every line with that tag
    ASSERT_EQ(std::string("[mlv-export-pipe] frames=120 frames_waited=37 waited_ms=1234.568 pipe_empty_frames=5"
                          " peak_queued_bytes=5000000001 limit_bytes=6000000002\n"),
              text.toStdString());
}

// Adversary e7082ba5 A1: the log is a pipe with 80 bytes of room that nobody reads. The finished export must not wait for it.
TEST(BatchRenderStageTiming, PipeSummaryNeverWaitsForALogThatIsAPipe)
{
    if (!qgetenv(kChildModeVar).isEmpty()) return;   // a child never re-executes itself

    const QString childTest = QStringLiteral("BatchRenderStageTiming.PipeSummaryChildRunUnderTheReExec");
    const ChildRun run = runChild(QStringLiteral("pipe-summary-full-pipe"), QString(), true, childTest, 60000);   // no file: stderr
    if (!run.finished) std::cerr << "the summary line blocked on the full pipe\n";
    if (run.exitCode != 0) std::cerr << run.output.toStdString() << "\n";
    ASSERT_TRUE(run.finished);
    ASSERT_EQ(0, run.exitCode);
    ASSERT_TRUE(run.output.contains(QStringLiteral("[PASS] ") + childTest));
}
