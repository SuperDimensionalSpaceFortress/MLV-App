/* IN-APP-BATCH-GPU-EXPORT-GATE-1: GPU CDNG export in the batch queue.
 *
 * Owner ruling 2026-11-29: one dev proof recorded in the repo (docs/receipts/gpu-export-dev-proof.json) ungates GPU
 * export for every machine with a usable CUDA backend; there is no per-machine proof and nothing re-locks. The
 * Batch panel's Compare GPU and CPU export is an opt-in tool: a delta writes a defect report and never locks.
 *
 *  - the gate is devProofRecorded() && backendUsable(); a leftover gpu-export-proof.json / .revoked is never read;
 *  - an app, DLL or driver change never re-locks; no backend or no dev proof runs on the CPU with a reason;
 *  - a compare delta writes gpu-compare-reports/<stamp>.json + .txt (clip, frames, GPU, driver, app, DLL);
 *  - two identical DNG trees pass; one differing byte, or a file on one side only, fails;
 *  - symlinks / NTFS junctions / reparse points in cpuDir, gpuDir, or ANY ancestor of scratch/root are refused;
 *  - pre-existing siblings inside .mlvapp-gpu-proof are never deleted (only our own exclusive run dir is removed);
 *  - all three receipts per expected clip (CPU done, GPU done, GPU telemetry) are required with exact frame & DNG
 *    reconciliation, and receipt errors are preserved across compareTrees();
 *  - GPU workers pin CUDA_VISIBLE_DEVICES=<gpuUuid> and MLVAPP_GPU_EXPORT_DLL, re-resolved at every launch;
 *  - malformed/incomplete JSON proofs, contradictory diagnostic arrays/counters, and overflowing sums are rejected;
 *  - compareTrees is promptly interruptible via cancelFlag;
 *  - a compare report that cannot be saved is a status message only; the gate never changes;
 *  - BatchManager schedules at most 1 GPU job at a time (while non-GPU jobs can use other free slots);
 *  - cancelGpuVerification() latches across RunningCpu, settling, RunningGpu, and Comparing. */

#include "../common/minitest.h"
#include "../common/repo_paths.h"

#include "../../platform/qt/AutomationSettings.h"
#include "../../platform/qt/BatchManager.h"
#include "../../platform/qt/BatchWorkerPool.h"
#include "../../platform/qt/GpuExportProof.h"
#include "../../src/batch/BatchProgressJson.h"
#include "../../src/batch/BatchRunner.h"

#include <QCoreApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QProcess>
#include <QDateTime>
#include <QProcessEnvironment>
#include <QSettings>
#include <QTemporaryDir>
#include <QThread>
#include <QTimer>
#include <QUuid>

#include <atomic>
#include <cmath>
#include <functional>
#include <limits>
#include <string>
#include <vector>

#ifdef Q_OS_WIN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <sys/stat.h>
#endif

namespace {

void writeFile(const QString &path, const QByteArray &bytes)
{
    QDir().mkpath(QFileInfo(path).absolutePath());
    QFile f(path);
    if( f.open(QIODevice::WriteOnly) ) f.write(bytes);
}

QString hex64(char ch)
{
    return QString(64, QLatin1Char(ch));
}

QByteArray readAllBytes(const QString &path);

/* adversary 14b07074 A6 / ad126a4c A5: backendUsable() refuses a DLL path Windows cannot map as an image. A loadable image
 * with distinct bytes: this test binary (a real x64 PE) with the payload appended (overlay data the loader ignores). */
QByteArray fakePeImage(const QByteArray &payload)
{
    return readAllBytes(QCoreApplication::applicationFilePath()) + payload;
}

/* The adversary's 88-byte header-only file (ad126a4c A5): "MZ", e_lfanew 0x40, "PE\0\0" at 0x40, every other byte 0. */
QByteArray headerOnlyPe()
{
    QByteArray b(88, '\0');
    b[0] = 'M';
    b[1] = 'Z';
    b[0x3C] = 0x40;
    b[0x40] = 'P';
    b[0x41] = 'E';
    return b;
}

GpuExportIdentity identity()
{
    GpuExportIdentity id;
    id.appSha256 = hex64('a');
    /* backendUsable() needs the DLL file to exist; this test binary stands in for it. */
    id.reconDllPath = QCoreApplication::applicationFilePath();
    id.reconDllSha256 = hex64('b');
    id.gpuUuid = QStringLiteral("GPU-11111111-2222-3333-4444-555555555555");
    id.gpuName = QStringLiteral("NVIDIA GeForce RTX 4090");
    id.driverVersion = QStringLiteral("566.36");
    return id;
}

GpuExportProof passingProof()
{
    GpuExportProof p;
    p.identity = identity();
    p.expectedClips << QStringLiteral("M16-1327");
    p.cpuExitCode = 0;
    p.gpuExitCode = 0;
    p.filesCompared = 24;
    p.dngFilesCompared = 24;
    p.mismatchedCount = 0;
    p.missingInGpuCount = 0;
    p.extraInGpuCount = 0;
    GpuExportProofClip c;
    c.clip = QStringLiteral("M16-1327");
    c.cpuFrames = 24;
    c.frames = 24;
    c.gpuTelemetryFrames = 24;
    c.gpuFrames = 24;
    c.dngFiles = 24;
    c.hasCpuDone = true;
    c.hasGpuDone = true;
    c.hasGpuTelemetry = true;
    p.clips << c;
    return p;
}

QJsonObject doneEvent(qint64 exported, qint64 skipped = 0, const QString &clip = QStringLiteral("A"))
{
    QJsonObject o;
    o.insert(QStringLiteral("event"), QStringLiteral("done"));
    o.insert(QStringLiteral("clip"), clip);
    o.insert(QStringLiteral("exported"), static_cast<double>(exported));
    o.insert(QStringLiteral("skipped"), static_cast<double>(skipped));
    return o;
}

QJsonObject gpuEvent(qint64 gpuFrames, qint64 frames, const QString &clip = QStringLiteral("A"))
{
    QJsonObject o;
    o.insert(QStringLiteral("event"), QStringLiteral("gpu"));
    o.insert(QStringLiteral("clip"), clip);
    o.insert(QStringLiteral("gpuFrames"), static_cast<double>(gpuFrames));
    o.insert(QStringLiteral("frames"), static_cast<double>(frames));
    return o;
}

void addMatchingClipReceipts(GpuExportProof *p, qint64 frames, qint64 gpuFrames,
                             const QString &clip = QStringLiteral("A"))
{
    p->expectedClips << clip;
    p->addCpuEvent(doneEvent(frames, 0, clip));
    p->addGpuEvent(doneEvent(frames, 0, clip));
    p->addGpuEvent(gpuEvent(gpuFrames, frames, clip));
}

struct ScopedEnvVar
{
    QByteArray name;
    bool had = false;
    QByteArray prev;

    ScopedEnvVar(const char *varName, const QByteArray &value)
        : name(varName)
        , had(qEnvironmentVariableIsSet(varName))
        , prev(qgetenv(varName))
    {
        qputenv(name.constData(), value);
    }

    ~ScopedEnvVar()
    {
        if( had ) qputenv(name.constData(), prev);
        else qunsetenv(name.constData());
    }
};

struct ScopedUnsetEnvVar
{
    QByteArray name;
    bool had = false;
    QByteArray prev;

    explicit ScopedUnsetEnvVar(const char *varName)
        : name(varName)
        , had(qEnvironmentVariableIsSet(varName))
        , prev(qgetenv(varName))
    {
        qunsetenv(name.constData());
    }

    ~ScopedUnsetEnvVar()
    {
        if( had ) qputenv(name.constData(), prev);
        else qunsetenv(name.constData());
    }
};

struct ScopedSettings
{
    QTemporaryDir dir;
    ScopedSettings() { automation_settings::isolate(dir.path()); }
    ~ScopedSettings() { automation_settings::releaseForTest(); }
};

BatchJob cdngTestJob(const QString &id, const QString &outputDir)
{
    BatchJob job;
    job.id = id;
    job.name = id;
    job.exportFormat = QStringLiteral("cdng");
    job.outputPath = outputDir;
    BatchJobClip clip;
    clip.path = QStringLiteral("C:/clips/%1.MLV").arg(id);
    clip.outputName = id;
    job.clips << clip;
    return job;
}

const QueuedJob *findQueuedJob(const BatchManager &m, const QString &id)
{
    for( const QueuedJob &q : m.store().jobs() )
        if( q.job.id == id ) return &q;
    return nullptr;
}

template <typename Predicate>
bool waitUntil(Predicate pred, int timeoutMs = 15000)
{
    QElapsedTimer timer;
    timer.start();
    while( !pred() && timer.elapsed() < timeoutMs )
        QCoreApplication::processEvents(QEventLoop::AllEvents, 50);
    return pred();
}

bool createDirectoryLink(const QString &linkPath, const QString &targetPath)
{
#ifdef Q_OS_WIN
    QProcess p;
    p.start(QStringLiteral("cmd.exe"),
            QStringList() << QStringLiteral("/c") << QStringLiteral("mklink") << QStringLiteral("/J")
                          << QDir::toNativeSeparators(linkPath) << QDir::toNativeSeparators(targetPath));
    return p.waitForFinished(10000) && p.exitStatus() == QProcess::NormalExit && p.exitCode() == 0;
#else
    return QFile::link(targetPath, linkPath);
#endif
}

QByteArray readAllBytes(const QString &path)
{
    QFile f(path);
    return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray();
}

/* The GPU stage's output file <scratch>/.mlvapp-gpu-proof/run-<stamp>/gpu/<clip>/<name>, or empty. */
QString gpuStageOutputFile(const QString &scratchParent, const QString &clip, const QString &name)
{
    const QDir base(QDir(scratchParent).filePath(QStringLiteral(".mlvapp-gpu-proof")));
    for( const QString &run : base.entryList(QStringList() << QStringLiteral("run-*"), QDir::Dirs | QDir::NoDotAndDotDot) )
    {
        const QString path = QDir(base.filePath(run)).filePath(QStringLiteral("gpu/%1/%2").arg(clip, name));
        if( QFileInfo::exists(path) ) return path;
    }
    return QString();
}

/* Runs the env_exit fake child for one GPU-requesting job and returns "<gpuExport>|<gpuTrusted>" it saw; *running
 * gets the job's message while Running, *cudaVisible the CUDA_VISIBLE_DEVICES it saw. */
QString runOneGpuJob(BatchManager &m, const QString &id, const QString &outDir, QString *running = nullptr,
                     QString *done = nullptr, QString *cudaVisible = nullptr)
{
    QString env;
    QString cvd;
    QString runningMessage;
    QMetaObject::Connection c1 = QObject::connect(&m.pool(), &BatchWorkerPool::jobEvent,
        [&](const QString &jid, const QJsonObject &ev) {
            if( jid == id && ev.value(QStringLiteral("event")).toString() == QStringLiteral("test_env") )
            {
                env = ev.value(QStringLiteral("gpuExport")).toString() + QStringLiteral("|")
                    + ev.value(QStringLiteral("gpuTrusted")).toString();
                cvd = ev.value(QStringLiteral("cudaVisible")).toString();
            }
        });
    QMetaObject::Connection c2 = QObject::connect(&m, &BatchManager::jobChanged, [&](const QString &jid) {
        if( jid != id ) return;
        if( const QueuedJob *q = findQueuedJob(m, jid) )
            if( q->state == QueuedJobState::Running && runningMessage.isEmpty() ) runningMessage = q->message;
    });
    QString error;
    if( !m.addJob(cdngTestJob(id, outDir), 10, &error, true) ) return QStringLiteral("addJob failed: ") + error;
    m.startQueue();
    waitUntil([&]() {
        const QueuedJob *q = findQueuedJob(m, id);
        return q && BatchJobStore::isFinished(q->state);
    });
    QObject::disconnect(c1);
    QObject::disconnect(c2);
    if( running ) *running = runningMessage;
    if( done )
        if( const QueuedJob *q = findQueuedJob(m, id) ) *done = q->message;
    if( cudaVisible ) *cudaVisible = cvd;
    return env;
}

} // namespace

TEST(GpuExportProof, IdenticalTreesPassAndOneByteFails)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString cpu = QDir(dir.path()).filePath(QStringLiteral("cpu"));
    const QString gpu = QDir(dir.path()).filePath(QStringLiteral("gpu"));
    writeFile(cpu + QStringLiteral("/A/A_000001.dng"), QByteArray(5000, 'x'));
    writeFile(gpu + QStringLiteral("/A/A_000001.dng"), QByteArray(5000, 'x'));
    writeFile(cpu + QStringLiteral("/A/A_000002.dng"), QByteArray(5000, 'y'));
    QByteArray changed(5000, 'y');
    changed[4321] = 'z';
    writeFile(gpu + QStringLiteral("/A/A_000002.dng"), changed);

    GpuExportProof p;
    p.cpuExitCode = 0;
    p.gpuExitCode = 0;
    addMatchingClipReceipts(&p, 2, 2);
    QString error;
    ASSERT_TRUE(p.compareTrees(cpu, gpu, &error));
    ASSERT_EQ(2, static_cast<int>(p.filesCompared));
    ASSERT_EQ(2, static_cast<int>(p.dngFilesCompared));
    ASSERT_EQ(1, static_cast<int>(p.mismatchedCount));
    ASSERT_EQ(std::string("A/A_000002.dng"), p.mismatched.value(0).toStdString());
    ASSERT_TRUE(!p.passed());

    writeFile(gpu + QStringLiteral("/A/A_000002.dng"), QByteArray(5000, 'y'));
    GpuExportProof again;
    again.cpuExitCode = 0;
    again.gpuExitCode = 0;
    addMatchingClipReceipts(&again, 2, 2);
    ASSERT_TRUE(again.compareTrees(cpu, gpu, &error));
    ASSERT_EQ(0, static_cast<int>(again.mismatchedCount));
    ASSERT_EQ(2, static_cast<int>(again.dngFilesCompared));
    QString why;
    ASSERT_TRUE(again.passed(&why));
}

TEST(GpuExportProof, AFileOnOneSideOnlyFails)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString cpu = QDir(dir.path()).filePath(QStringLiteral("cpu"));
    const QString gpu = QDir(dir.path()).filePath(QStringLiteral("gpu"));
    writeFile(cpu + QStringLiteral("/A/A_000001.dng"), QByteArray(10, 'x'));
    writeFile(gpu + QStringLiteral("/A/A_000001.dng"), QByteArray(10, 'x'));
    writeFile(gpu + QStringLiteral("/A/A_000002.dng"), QByteArray(10, 'x'));
    GpuExportProof p;
    p.cpuExitCode = 0;
    p.gpuExitCode = 0;
    addMatchingClipReceipts(&p, 1, 1);
    QString error;
    ASSERT_TRUE(p.compareTrees(cpu, gpu, &error));
    ASSERT_EQ(0, static_cast<int>(p.missingInGpuCount));
    ASSERT_EQ(1, static_cast<int>(p.extraInGpuCount));
    ASSERT_EQ(1, static_cast<int>(p.missingTotal()));
    ASSERT_TRUE(!p.passed());

    writeFile(cpu + QStringLiteral("/A/A_000003.dng"), QByteArray(10, 'x'));
    GpuExportProof p2;
    p2.cpuExitCode = 0;
    p2.gpuExitCode = 0;
    addMatchingClipReceipts(&p2, 1, 1);
    ASSERT_TRUE(p2.compareTrees(cpu, gpu, &error));
    ASSERT_EQ(1, static_cast<int>(p2.missingInGpuCount));
    ASSERT_EQ(1, static_cast<int>(p2.extraInGpuCount));
    ASSERT_TRUE(!p2.passed());
}

TEST(GpuExportProof, RefusesSymlinksAndJunctionsInExportTreesAndAncestors)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString cpu = QDir(dir.path()).filePath(QStringLiteral("cpu"));
    const QString gpu = QDir(dir.path()).filePath(QStringLiteral("gpu"));
    const QString outside = QDir(dir.path()).filePath(QStringLiteral("outside"));
    writeFile(cpu + QStringLiteral("/A/A_000001.dng"), QByteArray(16, 'x'));
    writeFile(gpu + QStringLiteral("/A/A_000001.dng"), QByteArray(16, 'x'));
    writeFile(outside + QStringLiteral("/secret.dng"), QByteArray(16, 's'));

    const QString linkInGpu = QDir(gpu).filePath(QStringLiteral("linked_dir"));
    ASSERT_TRUE(createDirectoryLink(linkInGpu, outside));
    ASSERT_TRUE(gpu_export_proof::isLinkOrReparsePoint(linkInGpu));

    GpuExportProof p;
    p.cpuExitCode = 0;
    p.gpuExitCode = 0;
    addMatchingClipReceipts(&p, 1, 1);
    QString error;
    bool cancelledOut = true;
    ASSERT_TRUE(!p.compareTrees(cpu, gpu, &error, nullptr, &cancelledOut));
    ASSERT_TRUE(!cancelledOut);
    ASSERT_TRUE(error.contains(QStringLiteral("symlink")) || error.contains(QStringLiteral("reparse")));
    QString why;
    ASSERT_TRUE(!p.passed(&why));
    ASSERT_TRUE(!why.isEmpty());
    QDir().rmdir(linkInGpu);

    const QString aliasRoot = QDir(dir.path()).filePath(QStringLiteral("alias_parent"));
    ASSERT_TRUE(createDirectoryLink(aliasRoot, dir.path()));
    const QString aliasedCpu = QDir(aliasRoot).filePath(QStringLiteral("cpu"));
    const QString aliasedGpu = QDir(aliasRoot).filePath(QStringLiteral("gpu"));
    ASSERT_TRUE(gpu_export_proof::hasLinkedAncestorOrSelf(aliasedCpu));
    ASSERT_TRUE(gpu_export_proof::hasLinkedAncestorOrSelf(aliasedCpu + QStringLiteral("/A/A_000001.dng")));

    GpuExportProof pAncestor;
    pAncestor.cpuExitCode = 0;
    pAncestor.gpuExitCode = 0;
    addMatchingClipReceipts(&pAncestor, 1, 1);
    error.clear();
    ASSERT_TRUE(!pAncestor.compareTrees(aliasedCpu, aliasedGpu, &error));
    ASSERT_TRUE(error.contains(QStringLiteral("ancestor")) || error.contains(QStringLiteral("reparse")));
    QDir().rmdir(aliasRoot);
}

TEST(GpuExportProof, RequiresAllThreeReceiptsAndPreservesReceiptErrorsAcrossCompareTrees)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString cpu = QDir(dir.path()).filePath(QStringLiteral("cpu"));
    const QString gpu = QDir(dir.path()).filePath(QStringLiteral("gpu"));
    writeFile(cpu + QStringLiteral("/A/A_000001.dng"), QByteArray(128, 'd'));
    writeFile(gpu + QStringLiteral("/A/A_000001.dng"), QByteArray(128, 'd'));
    writeFile(cpu + QStringLiteral("/A/A_000002.dng"), QByteArray(128, 'e'));
    writeFile(gpu + QStringLiteral("/A/A_000002.dng"), QByteArray(128, 'e'));

    /* 1) Missing GPU done receipt (only CPU done + GPU telemetry): MUST fail! */
    {
        GpuExportProof p;
        p.cpuExitCode = 0;
        p.gpuExitCode = 0;
        p.expectedClips << QStringLiteral("A");
        p.addCpuEvent(doneEvent(2, 0, QStringLiteral("A")));
        p.addGpuEvent(gpuEvent(2, 2, QStringLiteral("A")));
        QString error, why;
        ASSERT_TRUE(p.compareTrees(cpu, gpu, &error));
        ASSERT_TRUE(!p.passed(&why));
        ASSERT_TRUE(why.contains(QStringLiteral("missing GPU done")));
    }

    /* 2) Missing CPU done receipt: MUST fail! */
    {
        GpuExportProof p;
        p.cpuExitCode = 0;
        p.gpuExitCode = 0;
        p.expectedClips << QStringLiteral("A");
        p.addGpuEvent(doneEvent(2, 0, QStringLiteral("A")));
        p.addGpuEvent(gpuEvent(2, 2, QStringLiteral("A")));
        QString error, why;
        ASSERT_TRUE(p.compareTrees(cpu, gpu, &error));
        ASSERT_TRUE(!p.passed(&why));
        ASSERT_TRUE(why.contains(QStringLiteral("missing CPU done")));
    }

    /* 3) Missing GPU telemetry receipt: MUST fail! */
    {
        GpuExportProof p;
        p.cpuExitCode = 0;
        p.gpuExitCode = 0;
        p.expectedClips << QStringLiteral("A");
        p.addCpuEvent(doneEvent(2, 0, QStringLiteral("A")));
        p.addGpuEvent(doneEvent(2, 0, QStringLiteral("A")));
        QString error, why;
        ASSERT_TRUE(p.compareTrees(cpu, gpu, &error));
        ASSERT_TRUE(!p.passed(&why));
        ASSERT_TRUE(why.contains(QStringLiteral("missing GPU telemetry")));
    }

    /* 4) Receipt error recorded BEFORE compareTrees (duplicate receipt or contradictory count)
     *    MUST NOT be cleared by a clean compareTrees()! */
    {
        GpuExportProof p;
        p.cpuExitCode = 0;
        p.gpuExitCode = 0;
        addMatchingClipReceipts(&p, 2, 2, QStringLiteral("A"));
        /* Duplicate GPU telemetry receipt records an error in comparisonError. */
        p.addGpuEvent(gpuEvent(2, 2, QStringLiteral("A")));
        ASSERT_TRUE(!p.comparisonError.isEmpty());
        QString error, why;
        ASSERT_TRUE(p.compareTrees(cpu, gpu, &error));
        ASSERT_TRUE(p.comparisonError.contains(QStringLiteral("duplicate")));
        ASSERT_TRUE(!p.passed(&why));
        ASSERT_TRUE(why.contains(QStringLiteral("duplicate")));
    }
}

TEST(GpuExportProof, ExactClipCpuGpuAndDngReconciliationIsEnforced)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString cpu = QDir(dir.path()).filePath(QStringLiteral("cpu"));
    const QString gpu = QDir(dir.path()).filePath(QStringLiteral("gpu"));

    /* 1) Identical sidecars only (0 .dng files): must fail even if filesCompared > 0. */
    writeFile(cpu + QStringLiteral("/A/A.wav"), QByteArray(128, 'w'));
    writeFile(gpu + QStringLiteral("/A/A.wav"), QByteArray(128, 'w'));
    writeFile(cpu + QStringLiteral("/A/sidecar.txt"), QByteArray("ok"));
    writeFile(gpu + QStringLiteral("/A/sidecar.txt"), QByteArray("ok"));

    GpuExportProof sidecarOnly;
    sidecarOnly.cpuExitCode = 0;
    sidecarOnly.gpuExitCode = 0;
    addMatchingClipReceipts(&sidecarOnly, 2, 2);
    QString error;
    ASSERT_TRUE(sidecarOnly.compareTrees(cpu, gpu, &error));
    ASSERT_EQ(2, static_cast<int>(sidecarOnly.filesCompared));
    ASSERT_EQ(0, static_cast<int>(sidecarOnly.dngFilesCompared));
    QString why;
    ASSERT_TRUE(!sidecarOnly.passed(&why));
    ASSERT_TRUE(why.contains(QStringLiteral(".dng")));

    /* 2) 1 DNG compared when clip reported 2 frames: must fail reconciliation. */
    writeFile(cpu + QStringLiteral("/A/A_000001.dng"), QByteArray(128, 'd'));
    writeFile(gpu + QStringLiteral("/A/A_000001.dng"), QByteArray(128, 'd'));
    GpuExportProof shortDngs;
    shortDngs.cpuExitCode = 0;
    shortDngs.gpuExitCode = 0;
    addMatchingClipReceipts(&shortDngs, 2, 2);
    ASSERT_TRUE(shortDngs.compareTrees(cpu, gpu, &error));
    ASSERT_EQ(1, static_cast<int>(shortDngs.dngFilesCompared));
    ASSERT_TRUE(!shortDngs.passed(&why));

    /* 3) Exact 2 DNGs + 2 sidecars compared for 2 frames: passes. */
    writeFile(cpu + QStringLiteral("/A/A_000002.DNG"), QByteArray(128, 'e'));
    writeFile(gpu + QStringLiteral("/A/A_000002.DNG"), QByteArray(128, 'e'));
    GpuExportProof reconciled;
    reconciled.cpuExitCode = 0;
    reconciled.gpuExitCode = 0;
    addMatchingClipReceipts(&reconciled, 2, 2);
    ASSERT_TRUE(reconciled.compareTrees(cpu, gpu, &error));
    ASSERT_EQ(4, static_cast<int>(reconciled.filesCompared));
    ASSERT_EQ(2, static_cast<int>(reconciled.dngFilesCompared));
    ASSERT_TRUE(reconciled.passed(&why));

    /* 4) Extra 3rd DNG (dngFilesCompared=3 != sumFrames=2): rejected (exact equality required!). */
    writeFile(cpu + QStringLiteral("/A/A_000003.dng"), QByteArray(128, 'f'));
    writeFile(gpu + QStringLiteral("/A/A_000003.dng"), QByteArray(128, 'f'));
    GpuExportProof extraDng;
    extraDng.cpuExitCode = 0;
    extraDng.gpuExitCode = 0;
    addMatchingClipReceipts(&extraDng, 2, 2);
    ASSERT_TRUE(extraDng.compareTrees(cpu, gpu, &error));
    ASSERT_EQ(3, static_cast<int>(extraDng.dngFilesCompared));
    ASSERT_TRUE(!extraDng.passed(&why));

    /* 5) CPU frames != GPU frames: rejected. */
    GpuExportProof cpuGpuMismatch = passingProof();
    cpuGpuMismatch.clips.first().cpuFrames = 23;
    ASSERT_TRUE(!cpuGpuMismatch.passed(&why));
    ASSERT_TRUE(why.contains(QStringLiteral("CPU frames")));

    /* 6) Missing expected clip or unexpected extra clip: rejected. */
    GpuExportProof missingClip = passingProof();
    missingClip.expectedClips << QStringLiteral("M16-9999");
    ASSERT_TRUE(!missingClip.passed(&why));

    GpuExportProof wrongClip = passingProof();
    wrongClip.clips.first().clip = QStringLiteral("OTHER");
    ASSERT_TRUE(!wrongClip.passed(&why));
}

TEST(GpuExportProof, NoGpuFramesOrAFailedRunProvesNothing)
{
    GpuExportProof p = passingProof();
    ASSERT_TRUE(p.passed());
    p.clips.first().gpuFrames = 0;
    QString why;
    ASSERT_TRUE(!p.passed(&why));
    ASSERT_TRUE(why.contains(QStringLiteral("no frames")));

    GpuExportProof moreGpuThanFrames = passingProof();
    moreGpuThanFrames.clips.first().gpuFrames = 25;
    ASSERT_TRUE(!moreGpuThanFrames.passed());

    GpuExportProof emptyClipName = passingProof();
    emptyClipName.clips.first().clip.clear();
    ASSERT_TRUE(!emptyClipName.passed());

    GpuExportProof zeroFrames = passingProof();
    zeroFrames.clips.first().frames = 0;
    ASSERT_TRUE(!zeroFrames.passed());

    GpuExportProof noClips = passingProof();
    noClips.clips.clear();
    ASSERT_TRUE(!noClips.passed());

    GpuExportProof failedGpu = passingProof();
    failedGpu.gpuExitCode = 4;
    ASSERT_TRUE(!failedGpu.passed());
    GpuExportProof failedCpu = passingProof();
    failedCpu.cpuExitCode = -1;
    ASSERT_TRUE(!failedCpu.passed());
    GpuExportProof empty = passingProof();
    empty.filesCompared = 0;
    empty.dngFilesCompared = 0;
    ASSERT_TRUE(!empty.passed());
    GpuExportProof inconsistentCounts = passingProof();
    inconsistentCounts.filesCompared = 10;
    inconsistentCounts.dngFilesCompared = 24;
    ASSERT_TRUE(!inconsistentCounts.passed());
}

TEST(GpuExportProof, BackendUsableNeedsDllFileGpuUuidNameAndDriverButNotTheAppHash)
{
    QString why;
    ASSERT_TRUE(identity().backendUsable(&why));
    ASSERT_TRUE(why.isEmpty());

    /* The app's own hash is not part of the gate: an updated or unhashable app keeps GPU export. */
    GpuExportIdentity noAppHash = identity();
    noAppHash.appSha256.clear();
    ASSERT_TRUE(noAppHash.backendUsable(&why));
    GpuExportIdentity newDriver = identity();
    newDriver.driverVersion = QStringLiteral("572.16");
    ASSERT_TRUE(newDriver.backendUsable(&why));

    GpuExportIdentity missingDll = identity();
    missingDll.reconDllPath = QStringLiteral("Z:/no/such/dir/igpu_recon_cuda.dll");
    ASSERT_TRUE(!missingDll.backendUsable(&why));
    ASSERT_TRUE(why.contains(QStringLiteral("igpu_recon_cuda.dll not found")));

    GpuExportIdentity noDllPath = identity();
    noDllPath.reconDllPath.clear();
    ASSERT_TRUE(!noDllPath.backendUsable(&why));
    ASSERT_TRUE(why.contains(QStringLiteral("not found")));

    GpuExportIdentity badDllSha = identity();
    badDllSha.reconDllSha256 = QStringLiteral("aa");
    ASSERT_TRUE(!badDllSha.backendUsable(&why));
    ASSERT_TRUE(why.contains(QStringLiteral("CUDA backend")));

    GpuExportIdentity noGpu = identity();
    noGpu.gpuUuid.clear();
    noGpu.gpuName.clear();
    noGpu.driverVersion.clear();
    ASSERT_TRUE(!noGpu.backendUsable(&why));
    ASSERT_TRUE(why.contains(QStringLiteral("no NVIDIA GPU found")));

    /* The reason the probe gave (selectGpuIdentityFromDevices) is reused when it is known. */
    GpuExportIdentity ambiguous = identity();
    ambiguous.gpuUuid.clear();
    ambiguous.gpuError = QStringLiteral("Multiple GPUs detected with ambiguous CUDA ordering; set CUDA_VISIBLE_DEVICES=<GPU-UUID> "
                                        "or CUDA_DEVICE_ORDER=PCI_BUS_ID to verify GPU export.");
    ASSERT_TRUE(!ambiguous.backendUsable(&why));
    ASSERT_TRUE(why.contains(QStringLiteral("CUDA_DEVICE_ORDER=PCI_BUS_ID")));

    GpuExportIdentity badUuid = identity();
    badUuid.gpuUuid = QStringLiteral("not-a-uuid");
    ASSERT_TRUE(!badUuid.complete());
    ASSERT_TRUE(!badUuid.backendUsable(&why));

    GpuExportIdentity noName = identity();
    noName.gpuName.clear();
    ASSERT_TRUE(!noName.backendUsable(&why));
    GpuExportIdentity noDriver = identity();
    noDriver.driverVersion = QStringLiteral("  ");
    ASSERT_TRUE(!noDriver.backendUsable(&why));
    ASSERT_TRUE(why.contains(QStringLiteral("driver")));

    ASSERT_EQ(std::string("docs/receipts/gpu-export-dev-proof.json"), std::string(gpu_export_dev_proof::receiptPath()));
}

TEST(GpuExportProof, ParsesAndValidatesCudaVisibleDevices)
{
    QString first, norm;
    ASSERT_TRUE(gpu_export_proof::resolveCudaVisibleDevice(false, QString(), &first, &norm));
    ASSERT_TRUE(first.isEmpty() && norm.isEmpty());

    ASSERT_TRUE(gpu_export_proof::resolveCudaVisibleDevice(true, QStringLiteral("1,0"), &first, &norm));
    ASSERT_EQ(std::string("1"), first.toStdString());
    ASSERT_EQ(std::string("1,0"), norm.toStdString());

    ASSERT_TRUE(gpu_export_proof::resolveCudaVisibleDevice(true, QStringLiteral("GPU-1234abcd-5678"), &first, &norm));
    ASSERT_EQ(std::string("GPU-1234abcd-5678"), first.toStdString());

    ASSERT_TRUE(!gpu_export_proof::resolveCudaVisibleDevice(true, QStringLiteral(""), &first, &norm));
    ASSERT_TRUE(!gpu_export_proof::resolveCudaVisibleDevice(true, QStringLiteral("   "), &first, &norm));
    ASSERT_TRUE(!gpu_export_proof::resolveCudaVisibleDevice(true, QStringLiteral("-1"), &first, &norm));
    ASSERT_TRUE(!gpu_export_proof::resolveCudaVisibleDevice(true, QStringLiteral("NoDevFiles"), &first, &norm));
    ASSERT_TRUE(!gpu_export_proof::resolveCudaVisibleDevice(true, QStringLiteral("0;whoami"), &first, &norm));
}

TEST(GpuExportProof, RoundTripsAndRejectsContradictoryDiagnosticsAndOverflow)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString path = QDir(dir.path()).filePath(QStringLiteral("gpu-export-proof.json"));
    QString error;
    ASSERT_TRUE(passingProof().save(path, &error));
    GpuExportProof back;
    ASSERT_TRUE(GpuExportProof::load(path, &back, &error));
    ASSERT_TRUE(back.passed() && back.identity == identity());
    ASSERT_EQ(24, static_cast<int>(back.gpuFramesTotal()));
    ASSERT_EQ(24, static_cast<int>(back.dngFilesCompared));

    for( const char *key : { "cpuExitCode", "gpuExitCode", "filesCompared", "dngFilesCompared",
                             "mismatchedCount", "missingInGpuCount", "extraInGpuCount",
                             "mismatched", "missingInGpu", "extraInGpu",
                             "expectedClips", "clips", "identity" } )
    {
        QJsonObject stripped = passingProof().toJson();
        stripped.remove(QString::fromLatin1(key));
        GpuExportProof partial;
        ASSERT_TRUE(!GpuExportProof::fromJson(stripped, &partial, &error));
    }

    {
        QJsonObject contra1 = passingProof().toJson();
        contra1.insert(QStringLiteral("mismatchedCount"), 0);
        contra1.insert(QStringLiteral("mismatched"), QJsonArray{ QStringLiteral("A/A_000001.dng") });
        GpuExportProof out;
        ASSERT_TRUE(!GpuExportProof::fromJson(contra1, &out, &error));

        GpuExportProof mem = passingProof();
        mem.mismatched << QStringLiteral("A/A_000001.dng");
        ASSERT_TRUE(!mem.passed());
    }
    {
        QJsonObject contra2 = passingProof().toJson();
        contra2.insert(QStringLiteral("mismatchedCount"), 1);
        contra2.insert(QStringLiteral("mismatched"), QJsonArray());
        GpuExportProof out;
        ASSERT_TRUE(!GpuExportProof::fromJson(contra2, &out, &error));
    }
    {
        QJsonObject contra3 = passingProof().toJson();
        contra3.insert(QStringLiteral("missingInGpuCount"), 0);
        contra3.insert(QStringLiteral("missingInGpu"), QJsonArray{ QStringLiteral("A/x.dng") });
        GpuExportProof out;
        ASSERT_TRUE(!GpuExportProof::fromJson(contra3, &out, &error));
    }
    {
        QJsonObject contra4 = passingProof().toJson();
        contra4.insert(QStringLiteral("extraInGpuCount"), 0);
        contra4.insert(QStringLiteral("extraInGpu"), QJsonArray{ QStringLiteral("A/y.dng") });
        GpuExportProof out;
        ASSERT_TRUE(!GpuExportProof::fromJson(contra4, &out, &error));
    }

    /* Overflow-checked clip frame accumulation refuses signed overflow cleanly. */
    {
        GpuExportProof ov = passingProof();
        ov.expectedClips = QStringList() << QStringLiteral("C1") << QStringLiteral("C2");
        ov.clips.clear();
        GpuExportProofClip c1, c2;
        c1.clip = QStringLiteral("C1");
        c1.hasCpuDone = c1.hasGpuDone = c1.hasGpuTelemetry = true;
        c1.cpuFrames = c1.frames = c1.gpuTelemetryFrames = c1.gpuFrames = c1.dngFiles = std::numeric_limits<qint64>::max() - 1;
        c2.clip = QStringLiteral("C2");
        c2.hasCpuDone = c2.hasGpuDone = c2.hasGpuTelemetry = true;
        c2.cpuFrames = c2.frames = c2.gpuTelemetryFrames = c2.gpuFrames = c2.dngFiles = 10;
        ov.clips << c1 << c2;
        QString why;
        ASSERT_TRUE(!ov.passed(&why));
        ASSERT_TRUE(why.contains(QStringLiteral("overflow")));
    }

    {
        QJsonObject badType = passingProof().toJson();
        badType.insert(QStringLiteral("dngFilesCompared"), QStringLiteral("24"));
        GpuExportProof partial;
        ASSERT_TRUE(!GpuExportProof::fromJson(badType, &partial, &error));
    }
    {
        QJsonObject frac = passingProof().toJson();
        frac.insert(QStringLiteral("filesCompared"), 24.5);
        GpuExportProof partial;
        ASSERT_TRUE(!GpuExportProof::fromJson(frac, &partial, &error));
    }
    {
        QJsonObject negative = passingProof().toJson();
        negative.insert(QStringLiteral("mismatchedCount"), -1);
        GpuExportProof tampered;
        ASSERT_TRUE(!GpuExportProof::fromJson(negative, &tampered, &error));
    }
    QJsonObject wrongSchema = passingProof().toJson();
    wrongSchema.insert(QStringLiteral("schema"), QStringLiteral("something-else/1"));
    GpuExportProof partial;
    ASSERT_TRUE(!GpuExportProof::fromJson(wrongSchema, &partial, &error));
}

TEST(GpuExportProof, CompareTreesIsInterruptibleViaCancelFlag)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString cpu = QDir(dir.path()).filePath(QStringLiteral("cpu"));
    const QString gpu = QDir(dir.path()).filePath(QStringLiteral("gpu"));
    writeFile(cpu + QStringLiteral("/A/A_000001.dng"), QByteArray(4 * 1024 * 1024, 'x'));
    writeFile(gpu + QStringLiteral("/A/A_000001.dng"), QByteArray(4 * 1024 * 1024, 'x'));

    std::atomic<bool> cancel{ true };
    GpuExportProof p;
    p.cpuExitCode = 0;
    p.gpuExitCode = 0;
    addMatchingClipReceipts(&p, 1, 1);
    QString error;
    bool compareCancelled = false;
    ASSERT_TRUE(!p.compareTrees(cpu, gpu, &error, &cancel, &compareCancelled));
    ASSERT_TRUE(compareCancelled);
    ASSERT_TRUE(error.contains(QStringLiteral("cancelled")));
    ASSERT_EQ(0, static_cast<int>(p.filesCompared));

    for( int i = 2; i <= 12; ++i )
    {
        const QString name = QStringLiteral("/A/A_%1.dng").arg(i, 6, 10, QLatin1Char('0'));
        writeFile(cpu + name, QByteArray(4 * 1024 * 1024, static_cast<char>('a' + i)));
        writeFile(gpu + name, QByteArray(4 * 1024 * 1024, static_cast<char>('a' + i)));
    }
    std::atomic<bool> liveCancel{ false };
    bool compareResult = true;
    bool liveCancelled = false;
    QString liveError;
    GpuExportProof p2;
    QThread *t = QThread::create([&]() {
        compareResult = p2.compareTrees(cpu, gpu, &liveError, &liveCancel, &liveCancelled);
    });
    QElapsedTimer timer;
    timer.start();
    t->start();
    liveCancel.store(true, std::memory_order_release);
    ASSERT_TRUE(t->wait(5000));
    delete t;
    ASSERT_TRUE(!compareResult);
    ASSERT_TRUE(liveCancelled);
    ASSERT_TRUE(liveError.contains(QStringLiteral("cancelled")));
    ASSERT_TRUE(timer.elapsed() < 5000);

    /* Explicit link/symlink refusal must reset cancelledOut to false even if previously true. */
    const QString outside = QDir(dir.path()).filePath(QStringLiteral("outside_cancel_check"));
    writeFile(outside + QStringLiteral("/x.dng"), QByteArray(16, 'z'));
    const QString linkInGpu = QDir(gpu).filePath(QStringLiteral("linked_dir_cancel_check"));
    ASSERT_TRUE(createDirectoryLink(linkInGpu, outside));
    std::atomic<bool> notCancelled{ false };
    bool linkCancelled = true;
    QString linkErr;
    GpuExportProof p3;
    ASSERT_TRUE(!p3.compareTrees(cpu, gpu, &linkErr, &notCancelled, &linkCancelled));
    ASSERT_TRUE(!linkCancelled);
    ASSERT_TRUE(linkErr.contains(QStringLiteral("symlink")) || linkErr.contains(QStringLiteral("reparse")));
    QDir().rmdir(linkInGpu);
}

TEST(GpuExportProof, RelativeDllOverrideResolvesAgainstExeDirAndPinsChildDllAndGpuUuid)
{
    QTemporaryDir appDir;
    QTemporaryDir otherCwd;
    ASSERT_TRUE(appDir.isValid() && otherCwd.isValid());
    const QString fakeApp = QDir(appDir.path()).filePath(QStringLiteral("MLVApp.exe"));
    const QString relDll = QStringLiteral("cuda/igpu_recon_cuda.dll");
    const QString expectedDll = QDir(appDir.path()).filePath(relDll);
    writeFile(fakeApp, QByteArray("app"));
    writeFile(expectedDll, QByteArray("dll-next-to-exe"));
    writeFile(QDir(otherCwd.path()).filePath(relDll), QByteArray("decoy-in-cwd"));

    const QString savedCwd = QDir::currentPath();
    ASSERT_TRUE(QDir::setCurrent(otherCwd.path()));
    ScopedUnsetEnvVar unsetRecon("MLVAPP_GPU_RECON_DLL");
    ScopedEnvVar relOverride("MLVAPP_GPU_EXPORT_DLL", relDll.toUtf8());

    const QString resolved = gpu_export_proof::reconDllPath(fakeApp);
    const QString dllSha = gpu_export_proof::fileSha256(resolved);
    const QString uuid = QStringLiteral("GPU-aaaaaaaa-bbbb-cccc-dddd-eeeeeeeeeeee");
    const QProcessEnvironment base = QProcessEnvironment::systemEnvironment();
    const QProcessEnvironment childEnv = BatchWorkerPool::childEnvironment(base, true, fakeApp);
    const QProcessEnvironment pinnedEnv = BatchWorkerPool::childEnvironment(QProcessEnvironment(), true, fakeApp, resolved, uuid, dllSha);
    const QProcessEnvironment cpuEnv = BatchWorkerPool::childEnvironment(pinnedEnv, false, fakeApp);

    QDir::setCurrent(savedCwd);

    const std::string canonical = QFileInfo(expectedDll).canonicalFilePath().toStdString();
    ASSERT_EQ(canonical, resolved.toStdString());
    ASSERT_EQ(canonical, childEnv.value(QStringLiteral("MLVAPP_GPU_EXPORT_DLL")).toStdString());
    ASSERT_EQ(canonical, pinnedEnv.value(QStringLiteral("MLVAPP_GPU_EXPORT_DLL")).toStdString());
    ASSERT_EQ(uuid.toStdString(), pinnedEnv.value(QStringLiteral("CUDA_VISIBLE_DEVICES")).toStdString());
    ASSERT_EQ(dllSha.toStdString(), pinnedEnv.value(QStringLiteral("MLVAPP_GPU_EXPORT_EXPECTED_DLL_SHA256")).toStdString());
    ASSERT_TRUE(!cpuEnv.contains(QStringLiteral("MLVAPP_GPU_EXPORT_EXPECTED_DLL_SHA256")));

    /* BatchRunner::verifyPinnedGpuExportDllBeforeRun(): matching DLL stays enabled; swapped, missing,
     * or malformed expected SHA-256 fails closed by unsetting MLVAPP_GPU_EXPORT & MLVAPP_GPU_EXPORT_TRUSTED! */
    {
        ScopedEnvVar gpuOn("MLVAPP_GPU_EXPORT", QByteArrayLiteral("1"));
        ScopedEnvVar trustedOn("MLVAPP_GPU_EXPORT_TRUSTED", QByteArrayLiteral("1"));
        ScopedEnvVar pinnedPath("MLVAPP_GPU_EXPORT_DLL", resolved.toUtf8());
        ScopedEnvVar pinnedHash("MLVAPP_GPU_EXPORT_EXPECTED_DLL_SHA256", dllSha.toUtf8());
        QString reason;
        ASSERT_TRUE(BatchRunner::verifyPinnedGpuExportDllBeforeRun(&reason));
        ASSERT_EQ(std::string("1"), qEnvironmentVariable("MLVAPP_GPU_EXPORT").toStdString());
#ifdef Q_OS_WIN
        /* While pinned with FILE_SHARE_READ only, nothing can overwrite or delete the DLL before LoadLibraryW! */
        {
            QFile tryOverwrite(expectedDll);
            ASSERT_TRUE(!tryOverwrite.open(QIODevice::WriteOnly));
            ASSERT_TRUE(!QFile::remove(expectedDll));
        }
#endif
        batch_job::releasePinnedGpuExportDllForTests();

        /* Swap DLL bytes on disk -> mismatch must refuse and unset GPU switches! */
        writeFile(expectedDll, QByteArray("swapped-unverified-dll"));
        ASSERT_TRUE(!BatchRunner::verifyPinnedGpuExportDllBeforeRun(&reason));
        ASSERT_TRUE(reason.contains(QStringLiteral("mismatch")));
        ASSERT_TRUE(qEnvironmentVariableIsEmpty("MLVAPP_GPU_EXPORT"));
        ASSERT_TRUE(qEnvironmentVariableIsEmpty("MLVAPP_GPU_EXPORT_TRUSTED"));
    }
    {
        ScopedEnvVar gpuOn("MLVAPP_GPU_EXPORT", QByteArrayLiteral("1"));
        ScopedEnvVar trustedOn("MLVAPP_GPU_EXPORT_TRUSTED", QByteArrayLiteral("1"));
        ScopedEnvVar missingPath("MLVAPP_GPU_EXPORT_DLL", QDir(appDir.path()).filePath(QStringLiteral("missing.dll")).toUtf8());
        ScopedEnvVar pinnedHash("MLVAPP_GPU_EXPORT_EXPECTED_DLL_SHA256", dllSha.toUtf8());
        QString reason;
        ASSERT_TRUE(!BatchRunner::verifyPinnedGpuExportDllBeforeRun(&reason));
        ASSERT_TRUE(qEnvironmentVariableIsEmpty("MLVAPP_GPU_EXPORT"));
        ASSERT_TRUE(qEnvironmentVariableIsEmpty("MLVAPP_GPU_EXPORT_TRUSTED"));
    }
    {
        ScopedEnvVar gpuOn("MLVAPP_GPU_EXPORT", QByteArrayLiteral("1"));
        ScopedEnvVar trustedOn("MLVAPP_GPU_EXPORT_TRUSTED", QByteArrayLiteral("1"));
        ScopedEnvVar pinnedPath("MLVAPP_GPU_EXPORT_DLL", resolved.toUtf8());
        ScopedEnvVar badHash("MLVAPP_GPU_EXPORT_EXPECTED_DLL_SHA256", QByteArrayLiteral("not-a-sha256"));
        QString reason;
        ASSERT_TRUE(!BatchRunner::verifyPinnedGpuExportDllBeforeRun(&reason));
        ASSERT_TRUE(reason.contains(QStringLiteral("malformed")));
        ASSERT_TRUE(qEnvironmentVariableIsEmpty("MLVAPP_GPU_EXPORT"));
        ASSERT_TRUE(qEnvironmentVariableIsEmpty("MLVAPP_GPU_EXPORT_TRUSTED"));
    }
}

TEST(GpuExportProof, ParsesNvidiaSmiDevicesAndResolvesSingleAndMultiGpuFidelity)
{
    /* Single-GPU output (with comma in GPU name). */
    QList<GpuSmiDevice> single;
    ASSERT_TRUE(gpu_export_proof::parseNvidiaSmiDevices(
        "0, 00000000:01:00.0, GPU-abcdef01-2345-6789-abcd-ef0123456789, Quadro RTX 4000, Mobile, 551.78\r\n",
        &single));
    ASSERT_EQ(1, single.size());
    ASSERT_EQ(std::string("GPU-abcdef01-2345-6789-abcd-ef0123456789"), single.first().uuid.toStdString());
    ASSERT_EQ(std::string("Quadro RTX 4000, Mobile"), single.first().name.toStdString());
    ASSERT_EQ(std::string("551.78"), single.first().driverVersion.toStdString());

    GpuExportIdentity id1;
    id1.appSha256 = hex64('a');
    id1.reconDllSha256 = hex64('b');
    ASSERT_TRUE(gpu_export_proof::selectGpuIdentityFromDevices(single, false, QString(), QString(), &id1));
    ASSERT_TRUE(id1.complete());
    ASSERT_EQ(std::string("GPU-abcdef01-2345-6789-abcd-ef0123456789"), id1.singlePinnedGpuUuid().toStdString());

    /* Multi-GPU output with PCI bus IDs out of index order. */
    QList<GpuSmiDevice> multi;
    ASSERT_TRUE(gpu_export_proof::parseNvidiaSmiDevices(
        "0, 00000000:08:00.0, GPU-22222222-2222-2222-2222-222222222222, NVIDIA GeForce RTX 4090, 566.36\n"
        "1, 00000000:01:00.0, GPU-11111111-1111-1111-1111-111111111111, NVIDIA RTX A2000, 566.36\n",
        &multi));
    ASSERT_EQ(2, multi.size());

    /* Multi-GPU + explicit UUID -> unambiguous single pinned UUID. */
    GpuExportIdentity idExplicit;
    idExplicit.appSha256 = hex64('a');
    idExplicit.reconDllSha256 = hex64('b');
    ASSERT_TRUE(gpu_export_proof::selectGpuIdentityFromDevices(
        multi, true, QStringLiteral("GPU-22222222-2222-2222-2222-222222222222"), QString(), &idExplicit));
    ASSERT_EQ(std::string("GPU-22222222-2222-2222-2222-222222222222"), idExplicit.singlePinnedGpuUuid().toStdString());
    ASSERT_EQ(std::string("NVIDIA GeForce RTX 4090"), idExplicit.gpuName.toStdString());

    /* Multi-GPU + CUDA_DEVICE_ORDER=PCI_BUS_ID + index 0 -> picks lowest PCI bus ID (01:00.0 = RTX A2000) and pins it. */
    GpuExportIdentity idPci;
    idPci.appSha256 = hex64('a');
    idPci.reconDllSha256 = hex64('b');
    ASSERT_TRUE(gpu_export_proof::selectGpuIdentityFromDevices(
        multi, true, QStringLiteral("0"), QStringLiteral("PCI_BUS_ID"), &idPci));
    ASSERT_EQ(std::string("GPU-11111111-1111-1111-1111-111111111111"), idPci.singlePinnedGpuUuid().toStdString());
    ASSERT_EQ(std::string("NVIDIA RTX A2000"), idPci.gpuName.toStdString());

    /* Multi-GPU + default FASTEST_FIRST + unset/numeric CUDA_VISIBLE_DEVICES MUST fail closed
     * with a clear actionable error (requiring explicit GPU-UUID or CUDA_DEVICE_ORDER=PCI_BUS_ID). */
    GpuExportIdentity idFastest;
    idFastest.appSha256 = hex64('a');
    idFastest.reconDllSha256 = hex64('b');
    QString multiErr;
    ASSERT_TRUE(!gpu_export_proof::selectGpuIdentityFromDevices(
        multi, true, QStringLiteral("0"), QString(), &idFastest, &multiErr));
    ASSERT_TRUE(!idFastest.complete());
    ASSERT_TRUE(idFastest.singlePinnedGpuUuid().isEmpty());
    ASSERT_TRUE(multiErr.contains(QStringLiteral("CUDA_VISIBLE_DEVICES")));
    ASSERT_TRUE(multiErr.contains(QStringLiteral("PCI_BUS_ID")));

    multiErr.clear();
    ASSERT_TRUE(!gpu_export_proof::selectGpuIdentityFromDevices(
        multi, false, QString(), QString(), &idFastest, &multiErr));
    ASSERT_TRUE(multiErr.contains(QStringLiteral("Multiple GPUs")));

    /* A comma-joined multi-UUID string is rejected by complete() and singlePinnedGpuUuid(). */
    GpuExportIdentity multiUuid = identity();
    multiUuid.gpuUuid = QStringLiteral("GPU-11111111,GPU-22222222");
    ASSERT_TRUE(!multiUuid.complete());
    ASSERT_TRUE(multiUuid.singlePinnedGpuUuid().isEmpty());

    /* Out-of-range index, unknown UUID, or malformed nvidia-smi output fails closed. */
    GpuExportIdentity bad;
    ASSERT_TRUE(!gpu_export_proof::selectGpuIdentityFromDevices(multi, true, QStringLiteral("5"), QStringLiteral("PCI_BUS_ID"), &bad));
    ASSERT_TRUE(!gpu_export_proof::selectGpuIdentityFromDevices(multi, true, QStringLiteral("GPU-99999999"), QString(), &bad));
    ASSERT_TRUE(!gpu_export_proof::parseNvidiaSmiDevices("", &single));
    ASSERT_TRUE(!gpu_export_proof::parseNvidiaSmiDevices("NVIDIA-SMI has failed\n", &single));
    ASSERT_TRUE(!gpu_export_proof::parseNvidiaSmiDevices("0, 0000:01:00.0, BADUUID, RTX 4090, 566.36\n", &single));
}

TEST(GpuExportProof, RoundTripFilenameBytesAndLocalNonNetworkPathChecks)
{
    /* Valid UTF-8/ASCII filenames round-trip losslessly; traversal, separators, and invalid UTF-8 bytes fail closed. */
    QString decoded;
    ASSERT_TRUE(gpu_export_proof::roundTripFilenameBytes(QByteArrayLiteral("M16-1234_000001.dng"), &decoded));
    ASSERT_EQ(std::string("M16-1234_000001.dng"), decoded.toStdString());
    ASSERT_TRUE(!gpu_export_proof::roundTripFilenameBytes(QByteArray()));
    ASSERT_TRUE(!gpu_export_proof::roundTripFilenameBytes(QByteArrayLiteral(".")));
    ASSERT_TRUE(!gpu_export_proof::roundTripFilenameBytes(QByteArrayLiteral("..")));
    ASSERT_TRUE(!gpu_export_proof::roundTripFilenameBytes(QByteArrayLiteral("sub/file.dng")));
    ASSERT_TRUE(!gpu_export_proof::roundTripFilenameBytes(QByteArray("a\0b", 3)));
    const QByteArray invalidUtf8("\x80\xff\xfe", 3);
    if( QFile::encodeName(QFile::decodeName(invalidUtf8)) != invalidUtf8 )
        ASSERT_TRUE(!gpu_export_proof::roundTripFilenameBytes(invalidUtf8));
#ifndef Q_OS_WIN
    ASSERT_TRUE(!gpu_export_proof::roundTripFilenameBytes(invalidUtf8));
#endif

    /* Deterministic Windows drive-type classification (works on all platforms). */
    ASSERT_TRUE(BatchManager::isLocalWindowsDriveType(3u));  /* DRIVE_FIXED */
    ASSERT_TRUE(BatchManager::isLocalWindowsDriveType(2u));  /* DRIVE_REMOVABLE */
    ASSERT_TRUE(BatchManager::isLocalWindowsDriveType(6u));  /* DRIVE_RAMDISK */
    ASSERT_TRUE(!BatchManager::isLocalWindowsDriveType(4u)); /* DRIVE_REMOTE (mapped network drive) */
    ASSERT_TRUE(!BatchManager::isLocalWindowsDriveType(0u)); /* DRIVE_UNKNOWN */
    ASSERT_TRUE(!BatchManager::isLocalWindowsDriveType(1u)); /* DRIVE_NO_ROOT_DIR */
    ASSERT_TRUE(!BatchManager::isLocalWindowsDriveType(5u)); /* DRIVE_CDROM */

    /* Deterministic POSIX local-filesystem ALLOWLIST (works on all platforms). */
    for( const char *localFs : { "ext2", "ext3", "ext4", "xfs", "btrfs", "apfs", "hfs", "hfs+",
                                 "tmpfs", "ramfs", "zfs", "overlay", "overlayfs", "vfat", "exfat" } )
        ASSERT_TRUE(BatchManager::isLocalPosixFilesystemType(QByteArray(localFs)));
    for( const char *netFs : { "", "nfs", "nfs4", "NFS4", "cifs", "smbfs", "smb", "afpfs",
                               "webdav", "davfs", "fuse.sshfs", "fuse.rclone", "fuse.s3fs",
                               "fuse.gcsfuse", "glusterfs", "ceph", "9p", "autofs", "unknownfs" } )
        ASSERT_TRUE(!BatchManager::isLocalPosixFilesystemType(QByteArray(netFs)));

    /* Local temp dir is accepted; UNC paths (// and \\ on all platforms) and unmounted drives are rejected. */
    QTemporaryDir localDir;
    ASSERT_TRUE(localDir.isValid());
    ASSERT_TRUE(BatchManager::isLocalNonNetworkPath(localDir.path()));
    ASSERT_TRUE(!BatchManager::isLocalNonNetworkPath(QString()));
    ASSERT_TRUE(!BatchManager::isLocalNonNetworkPath(QStringLiteral("//fileserver/share/scratch")));
    ASSERT_TRUE(!BatchManager::isLocalNonNetworkPath(QStringLiteral("\\\\fileserver\\share\\scratch")));
    ASSERT_TRUE(!BatchManager::isLocalNonNetworkPath(QStringLiteral("//?/UNC/fileserver/share/scratch")));
    ASSERT_TRUE(!BatchManager::isLocalNonNetworkPath(QStringLiteral("\\\\?\\UNC\\fileserver\\share\\scratch")));
#ifdef Q_OS_WIN
    for( char letter = 'Z'; letter >= 'D'; --letter )
    {
        const QString root = QStringLiteral("%1:\\").arg(QLatin1Char(letter));
        const UINT dt = GetDriveTypeW(root.toStdWString().c_str());
        if( dt == DRIVE_NO_ROOT_DIR )
        {
            ASSERT_TRUE(!BatchManager::isLocalNonNetworkPath(root + QStringLiteral("Temp")));
            break;
        }
    }
#endif
}

TEST(GpuExportProof, TheCpuChildNeverInheritsTheGpuSwitches)
{
    QProcessEnvironment shell;
    shell.insert(QStringLiteral("MLVAPP_GPU_EXPORT"), QStringLiteral("1"));
    shell.insert(QStringLiteral("MLVAPP_GPU_EXPORT_TRUSTED"), QStringLiteral("1"));
    shell.insert(QStringLiteral("PATH"), QStringLiteral("C:/bin"));
    const QProcessEnvironment cpu = BatchWorkerPool::childEnvironment(shell, false);
    ASSERT_TRUE(!cpu.contains(QStringLiteral("MLVAPP_GPU_EXPORT")));
    ASSERT_TRUE(!cpu.contains(QStringLiteral("MLVAPP_GPU_EXPORT_TRUSTED")));
    ASSERT_EQ(std::string("C:/bin"), cpu.value(QStringLiteral("PATH")).toStdString());

    const QProcessEnvironment gpu = BatchWorkerPool::childEnvironment(QProcessEnvironment(), true);
    ASSERT_EQ(std::string("1"), gpu.value(QStringLiteral("MLVAPP_GPU_EXPORT")).toStdString());
    ASSERT_EQ(std::string("1"), gpu.value(QStringLiteral("MLVAPP_GPU_EXPORT_TRUSTED")).toStdString());
}

TEST(GpuExportProof, TheEngineGpuLineBecomesAGpuEvent)
{
    BatchProgressJson::resetForTests();
    const QJsonObject o = BatchProgressJson::translate(QStringLiteral("[BATCH] GPU_EXPORT My Clip gpuFrames=96 frames=96\n"));
    ASSERT_EQ(std::string("gpu"), o.value(QStringLiteral("event")).toString().toStdString());
    ASSERT_EQ(std::string("My Clip"), o.value(QStringLiteral("clip")).toString().toStdString());
    ASSERT_EQ(96, o.value(QStringLiteral("gpuFrames")).toInt());
    ASSERT_EQ(96, o.value(QStringLiteral("frames")).toInt());

    GpuExportProof p;
    p.addGpuEvent(o);
    p.addGpuEvent(QJsonObject{ { QStringLiteral("event"), QStringLiteral("done") },
                               { QStringLiteral("clip"), QStringLiteral("My Clip") },
                               { QStringLiteral("exported"), 96.0 },
                               { QStringLiteral("skipped"), 0.0 } });
    ASSERT_EQ(1, p.clips.size());
    ASSERT_EQ(96, static_cast<int>(p.gpuFramesTotal()));

    /* Structured GPU_FALLBACK progress line preserves worker DLL-hash refusal reason in BatchJobStore. */
    const QJsonObject fb = BatchProgressJson::translate(
        QStringLiteral("[BATCH] GPU_FALLBACK reason=CUDA backend DLL SHA-256 mismatch\n"));
    ASSERT_EQ(std::string("gpu_fallback"), fb.value(QStringLiteral("event")).toString().toStdString());
    ASSERT_EQ(std::string("CUDA backend DLL SHA-256 mismatch"), fb.value(QStringLiteral("reason")).toString().toStdString());
    QueuedJob q;
    ASSERT_TRUE(BatchJobStore::applyEvent(&q, fb));
    ASSERT_EQ(std::string("CUDA backend DLL SHA-256 mismatch"), q.gpuFallbackReason.toStdString());
    ASSERT_TRUE(q.message.contains(QStringLiteral("running on the CPU")));

    /* trustedNvidiaSmiPath() never resolves a decoy nvidia-smi from the current working directory. */
    QTemporaryDir decoyDir;
    ASSERT_TRUE(decoyDir.isValid());
    writeFile(QDir(decoyDir.path()).filePath(QStringLiteral("nvidia-smi.exe")), QByteArray("decoy"));
    writeFile(QDir(decoyDir.path()).filePath(QStringLiteral("nvidia-smi")), QByteArray("decoy"));
    const QString prevCwd = QDir::currentPath();
    ASSERT_TRUE(QDir::setCurrent(decoyDir.path()));
    const QString trustedSmi = gpu_export_proof::trustedNvidiaSmiPath();
    QDir::setCurrent(prevCwd);
    ASSERT_TRUE(trustedSmi.isEmpty()
             || !QDir::fromNativeSeparators(trustedSmi).startsWith(
                    QDir::fromNativeSeparators(QFileInfo(decoyDir.path()).canonicalFilePath()),
                    Qt::CaseInsensitive));
}

TEST(GpuExportProof, GateUnlocksForAnyUsableBackendWithoutPerMachineProof)
{
    ScopedSettings settings;
    ScopedEnvVar sleeper("MLVAPP_TEST_BATCH_SLEEPER", QByteArrayLiteral("env_exit"));
    QTemporaryDir store;
    QTemporaryDir outDir;
    ASSERT_TRUE(store.isValid() && outDir.isValid());

    BatchManager m(store.path());
    m.setGpuIdentityForTest(identity());
    m.setDevProofRecordedForTest(true);
    QString error;
    ASSERT_TRUE(m.loadQueue(&error));
    ASSERT_TRUE(!QFileInfo::exists(QDir(store.path()).filePath(QStringLiteral("gpu-export-proof.json"))));

    QString why;
    ASSERT_TRUE(m.gpuExportAllowed(&why));
    QString cvd;
    ASSERT_EQ(std::string("1|1"), runOneGpuJob(m, QStringLiteral("r1"), outDir.path(), nullptr, nullptr, &cvd).toStdString());
    ASSERT_EQ(identity().gpuUuid.toStdString(), cvd.toStdString());
    ASSERT_TRUE(!QFileInfo::exists(QDir(store.path()).filePath(QStringLiteral("gpu-export-proof.json"))));
}

TEST(GpuExportProof, AppDllOrDriverChangeNeverRelocks)
{
    ScopedSettings settings;
    ScopedEnvVar sleeper("MLVAPP_TEST_BATCH_SLEEPER", QByteArrayLiteral("env_exit"));
    QTemporaryDir store;
    QTemporaryDir outDir;
    ASSERT_TRUE(store.isValid() && outDir.isValid());

    BatchManager m(store.path());
    m.setGpuIdentityForTest(identity());
    m.setDevProofRecordedForTest(true);
    QString error;
    ASSERT_TRUE(m.loadQueue(&error));
    ASSERT_TRUE(m.gpuExportAllowed());

    GpuExportIdentity changed = identity();
    changed.appSha256 = hex64('c');
    changed.driverVersion = QStringLiteral("575.00");
    changed.reconDllSha256 = hex64('d');
    m.setGpuIdentityForTest(changed);
    QString why;
    ASSERT_TRUE(m.gpuExportAllowed(&why));
    ASSERT_EQ(std::string("1|1"), runOneGpuJob(m, QStringLiteral("r2"), outDir.path()).toStdString());
}

TEST(GpuExportProof, LegacyProofFileAndRevocationMarkerAreIgnored)
{
    ScopedSettings settings;
    ScopedEnvVar sleeper("MLVAPP_TEST_BATCH_SLEEPER", QByteArrayLiteral("env_exit"));
    QTemporaryDir store;
    QTemporaryDir outDir;
    ASSERT_TRUE(store.isValid() && outDir.isValid());

    /* Files an older build left behind: a failing proof and its revocation marker. */
    const QString legacyProof = QDir(store.path()).filePath(QStringLiteral("gpu-export-proof.json"));
    const QString legacyMarker = legacyProof + QStringLiteral(".revoked");
    GpuExportProof failing = passingProof();
    failing.mismatchedCount = 1;
    failing.mismatched << QStringLiteral("M16-1327/M16-1327_000086.dng");
    QString error;
    ASSERT_TRUE(failing.save(legacyProof, &error));
    writeFile(legacyMarker, QByteArray("{\"revoked\":true,\"reason\":\"older build\"}"));
    const QByteArray proofBytes = readAllBytes(legacyProof);
    const QByteArray markerBytes = readAllBytes(legacyMarker);

    BatchManager m(store.path());
    m.setGpuIdentityForTest(identity());
    m.setDevProofRecordedForTest(true);
    ASSERT_TRUE(m.loadQueue(&error));
    QString why;
    ASSERT_TRUE(m.gpuExportAllowed(&why));

    bool refreshed = false;
    QMetaObject::Connection c = QObject::connect(&m, &BatchManager::gpuProofChanged, [&]() { refreshed = true; });
    m.refreshGpuGateAsync(false);
    ASSERT_TRUE(waitUntil([&]() { return refreshed; }));
    QObject::disconnect(c);
    ASSERT_TRUE(m.cachedGpuGateSnapshot().allowed);

    ASSERT_EQ(std::string("1|1"), runOneGpuJob(m, QStringLiteral("r3"), outDir.path()).toStdString());
    ASSERT_TRUE(readAllBytes(legacyProof) == proofBytes);
    ASSERT_TRUE(readAllBytes(legacyMarker) == markerBytes);
}

TEST(GpuExportProof, NoUsableBackendOrDevProofOffFallsBackToCpuWithReason)
{
    ScopedSettings settings;
    ScopedEnvVar sleeper("MLVAPP_TEST_BATCH_SLEEPER", QByteArrayLiteral("env_exit"));
    ScopedEnvVar shellGpu("MLVAPP_GPU_EXPORT", QByteArrayLiteral("1"));
    ScopedEnvVar shellTrusted("MLVAPP_GPU_EXPORT_TRUSTED", QByteArrayLiteral("1"));
    QTemporaryDir store;
    QTemporaryDir outDir;
    ASSERT_TRUE(store.isValid() && outDir.isValid());

    BatchManager m(store.path());
    m.setDevProofRecordedForTest(true);
    QString error;
    ASSERT_TRUE(m.loadQueue(&error));

    /* (a) no GPU UUID */
    GpuExportIdentity noUuid = identity();
    noUuid.gpuUuid.clear();
    m.setGpuIdentityForTest(noUuid);
    QString why;
    ASSERT_TRUE(!m.gpuExportAllowed(&why));
    QString running, done;
    ASSERT_EQ(std::string("|"), runOneGpuJob(m, QStringLiteral("r4a"), outDir.path(), &running, &done).toStdString());
    ASSERT_TRUE(running.contains(QStringLiteral("unavailable")));
    ASSERT_TRUE(running.contains(QStringLiteral("CPU")));
    ASSERT_TRUE(done.contains(QStringLiteral("Ran on CPU")));
    ASSERT_TRUE(done.contains(QStringLiteral("unavailable")));

    /* (a) missing DLL */
    GpuExportIdentity noDll = identity();
    noDll.reconDllPath = QDir(store.path()).filePath(QStringLiteral("missing/igpu_recon_cuda.dll"));
    m.setGpuIdentityForTest(noDll);
    ASSERT_TRUE(!m.gpuExportAllowed(&why));
    ASSERT_TRUE(why.contains(QStringLiteral("igpu_recon_cuda.dll not found")));
    ASSERT_EQ(std::string("|"), runOneGpuJob(m, QStringLiteral("r4b"), outDir.path(), &running, &done).toStdString());
    ASSERT_TRUE(running.contains(QStringLiteral("unavailable")));
    ASSERT_TRUE(running.contains(QStringLiteral("CPU")));
    ASSERT_TRUE(done.contains(QStringLiteral("not found")));

    /* (b) a usable backend but no dev proof recorded in the repo */
    m.setGpuIdentityForTest(identity());
    m.setDevProofRecordedForTest(false);
    ASSERT_TRUE(!m.gpuExportAllowed(&why));
    ASSERT_TRUE(why.contains(QStringLiteral("dev")));
    ASSERT_EQ(std::string("|"), runOneGpuJob(m, QStringLiteral("r4c"), outDir.path(), &running, &done).toStdString());
    ASSERT_TRUE(running.contains(QStringLiteral("unavailable")));
    ASSERT_TRUE(running.contains(QStringLiteral("CPU")));
    ASSERT_TRUE(done.contains(QStringLiteral("Ran on CPU")));
}

TEST(GpuExportProof, NextLaunchReResolvesDllPathShaAndGpuUuidPinsWithNoProofInvolved)
{
    ScopedSettings settings;
    ScopedEnvVar sleeper("MLVAPP_TEST_BATCH_SLEEPER", QByteArrayLiteral("env_exit"));
    ScopedUnsetEnvVar unsetCvd("CUDA_VISIBLE_DEVICES");
    ScopedUnsetEnvVar unsetOrder("CUDA_DEVICE_ORDER");
    QTemporaryDir dllDir;
    QTemporaryDir store;
    QTemporaryDir outDir;
    ASSERT_TRUE(dllDir.isValid() && store.isValid() && outDir.isValid());

    const QString dllPath = QDir(dllDir.path()).filePath(QStringLiteral("igpu_recon_cuda.dll"));
    writeFile(dllPath, fakePeImage(QByteArray("cuda-backend-v1")));
    ScopedEnvVar dllOverride("MLVAPP_GPU_EXPORT_DLL", dllPath.toUtf8());
    const QString uuid1 = QStringLiteral("GPU-11111111-2222-3333-4444-555555555555");
    const QString uuid2 = QStringLiteral("GPU-99999999-2222-3333-4444-555555555555");

    BatchManager m(store.path());
    m.setDevProofRecordedForTest(true);
    m.setGpuHardwareProbeForTest(QStringLiteral("NVIDIA GeForce RTX 4090"), QStringLiteral("566.36"), uuid1);
    QString error;
    ASSERT_TRUE(m.loadQueue(&error));
    ASSERT_TRUE(m.gpuExportAllowed());

    bool refreshed = false;
    QMetaObject::Connection cPanel = QObject::connect(&m, &BatchManager::gpuProofChanged, [&]() { refreshed = true; });
    m.refreshGpuGateAsync(false);
    ASSERT_TRUE(waitUntil([&]() { return refreshed; }));
    QObject::disconnect(cPanel);
    const BatchManager::GpuGateSnapshot first = m.cachedGpuGateSnapshot();
    ASSERT_TRUE(first.allowed);
    ASSERT_EQ(gpu_export_proof::fileSha256(dllPath).toStdString(), first.pinnedDllSha256.toStdString());
    ASSERT_EQ(uuid1.toStdString(), first.pinnedGpuUuid.toStdString());

    /* Replace the DLL and the GPU: the next launch pins the new DLL hash and GPU UUID, it does not lock. */
    writeFile(dllPath, fakePeImage(QByteArray("cuda-backend-v2-modified")));
    m.setGpuHardwareProbeForTest(QStringLiteral("NVIDIA GeForce RTX 5090"), QStringLiteral("575.00"), uuid2);
    QString cvd;
    ASSERT_EQ(std::string("1|1"), runOneGpuJob(m, QStringLiteral("after_dll_swap"), outDir.path(),
                                              nullptr, nullptr, &cvd).toStdString());
    ASSERT_EQ(uuid2.toStdString(), cvd.toStdString());
    const BatchManager::GpuGateSnapshot second = m.cachedGpuGateSnapshot();
    ASSERT_TRUE(second.allowed);
    ASSERT_EQ(gpu_export_proof::fileSha256(dllPath).toStdString(), second.pinnedDllSha256.toStdString());
    ASSERT_TRUE(second.pinnedDllSha256 != first.pinnedDllSha256);
    ASSERT_TRUE(!QFileInfo::exists(QDir(store.path()).filePath(QStringLiteral("gpu-export-proof.json"))));

    /* CUDA_VISIBLE_DEVICES hiding every GPU is a backend problem, not a lock: unavailable with a reason. */
    {
        ScopedEnvVar cvdBad("CUDA_VISIBLE_DEVICES", QByteArrayLiteral("-1"));
        QString why;
        ASSERT_TRUE(!m.gpuExportAllowed(&why));
        ASSERT_TRUE(!why.isEmpty());
    }
    ASSERT_TRUE(m.gpuExportAllowed());
}

TEST(GpuExportProof, BatchManagerSchedulesAtMostOneGpuJobAtATimeAndPinsGpuUuid)
{
    ScopedSettings settings;
    ScopedEnvVar sleeper("MLVAPP_TEST_BATCH_SLEEPER", QByteArrayLiteral("env_hold"));

    QTemporaryDir store;
    QTemporaryDir outDir;
    ASSERT_TRUE(store.isValid() && outDir.isValid());

    BatchManager m(store.path());
    m.setGpuIdentityForTest(identity());
    m.setDevProofRecordedForTest(true);
    m.pool().setMaxConcurrent(2);
    QString error;
    ASSERT_TRUE(m.loadQueue(&error));
    ASSERT_TRUE(passingProof().save(m.gpuProofPath(), &error));
    ASSERT_TRUE(m.gpuExportAllowed());

    QHash<QString, QString> observedGpuEnv;
    QHash<QString, QString> observedCudaVisible;
    QObject::connect(&m.pool(), &BatchWorkerPool::jobEvent, [&](const QString &id, const QJsonObject &ev) {
        if( ev.value(QStringLiteral("event")).toString() == QStringLiteral("test_env") )
        {
            observedGpuEnv.insert(id, ev.value(QStringLiteral("gpuExport")).toString()
                                      + QStringLiteral("|")
                                      + ev.value(QStringLiteral("gpuTrusted")).toString());
            observedCudaVisible.insert(id, ev.value(QStringLiteral("cudaVisible")).toString());
        }
    });

    ASSERT_TRUE(m.addJob(cdngTestJob(QStringLiteral("g1"), outDir.path()), 10, &error, true));
    ASSERT_TRUE(m.addJob(cdngTestJob(QStringLiteral("g2"), outDir.path()), 10, &error, true));
    ASSERT_TRUE(m.addJob(cdngTestJob(QStringLiteral("c1"), outDir.path()), 10, &error, false));

    m.startQueue();
    ASSERT_TRUE(waitUntil([&]() {
        return observedGpuEnv.contains(QStringLiteral("g1"))
            && observedGpuEnv.contains(QStringLiteral("c1"));
    }));

    ASSERT_EQ(2, m.pool().runningCount());
    ASSERT_EQ(1, m.pool().runningGpuCount());
    ASSERT_TRUE(m.pool().isRunningGpu(QStringLiteral("g1")));
    ASSERT_TRUE(!m.pool().isRunningGpu(QStringLiteral("c1")));
    ASSERT_TRUE(!m.pool().isRunning(QStringLiteral("g2")));
    ASSERT_EQ(std::string("1|1"), observedGpuEnv.value(QStringLiteral("g1")).toStdString());
    ASSERT_EQ(identity().gpuUuid.toStdString(), observedCudaVisible.value(QStringLiteral("g1")).toStdString());
    ASSERT_EQ(std::string("|"), observedGpuEnv.value(QStringLiteral("c1")).toStdString());

    const QueuedJob *g2 = findQueuedJob(m, QStringLiteral("g2"));
    ASSERT_TRUE(g2 != nullptr);
    ASSERT_TRUE(g2->state == QueuedJobState::Queued);

    QString poolError;
    ASSERT_TRUE(!m.pool().start(QStringLiteral("extra_gpu"), m.store().jobFilePath(QStringLiteral("g2")), true, &poolError));
    ASSERT_TRUE(poolError.contains(QStringLiteral("GPU")));

    m.cancelJob(QStringLiteral("g1"));
    ASSERT_TRUE(waitUntil([&]() {
        return observedGpuEnv.contains(QStringLiteral("g2"));
    }));
    ASSERT_EQ(1, m.pool().runningGpuCount());
    ASSERT_TRUE(m.pool().isRunningGpu(QStringLiteral("g2")));
    ASSERT_EQ(std::string("1|1"), observedGpuEnv.value(QStringLiteral("g2")).toStdString());
    ASSERT_EQ(identity().gpuUuid.toStdString(), observedCudaVisible.value(QStringLiteral("g2")).toStdString());

    m.cancelAll();
    ASSERT_TRUE(waitUntil([&]() { return m.pool().runningCount() == 0; }));
}

TEST(GpuExportProof, VerifyGpuExportUsesRunOwnedJobDocsPreservesScratchParentAndRefusesJunctions)
{
    ScopedSettings settings;
    ScopedEnvVar sleeper("MLVAPP_TEST_BATCH_SLEEPER", QByteArrayLiteral("proof_ok"));
    QTemporaryDir store;
    QTemporaryDir scratchParent;
    QTemporaryDir outDir;
    QTemporaryDir victimDir;
    ASSERT_TRUE(store.isValid() && scratchParent.isValid() && outDir.isValid() && victimDir.isValid());
    const QString victimFile = QDir(victimDir.path()).filePath(QStringLiteral("keep.txt"));
    writeFile(victimFile, QByteArray("do-not-delete"));

    /* 1) Direct junction at <scratchParent>/.mlvapp-gpu-proof is refused off-thread; victim untouched. */
    {
        BatchManager m(store.path());
        m.setGpuIdentityForTest(identity());
        m.setGpuProofScratchParentForTest(scratchParent.path());
        QString error;
        ASSERT_TRUE(m.loadQueue(&error));
        ASSERT_TRUE(m.addJob(cdngTestJob(QStringLiteral("j1"), outDir.path()), 2, &error, false));

        const QString scratchBase = QDir(scratchParent.path()).filePath(QStringLiteral(".mlvapp-gpu-proof"));
        ASSERT_TRUE(createDirectoryLink(scratchBase, victimDir.path()));
        ASSERT_TRUE(m.verifyGpuExport(QStringLiteral("j1"), &error));
        ASSERT_TRUE(m.gpuVerificationRunning());
        ASSERT_TRUE(waitUntil([&]() { return !m.gpuVerificationRunning(); }));
        ASSERT_TRUE(m.lastGpuVerificationError().contains(QStringLiteral("link"))
                 || m.lastGpuVerificationError().contains(QStringLiteral("ancestor")));
        ASSERT_TRUE(QFileInfo::exists(victimFile));
        QDir().rmdir(scratchBase);
    }

    /* 2) Ancestor junction above scratchParent and UNC network scratchParent are refused off-thread; victim untouched. */
    {
        const QString aliasRoot = QDir(outDir.path()).filePath(QStringLiteral("scratch_alias"));
        ASSERT_TRUE(createDirectoryLink(aliasRoot, victimDir.path()));
        const QString aliasedScratch = QDir(aliasRoot).filePath(QStringLiteral("sub"));
        BatchManager m(store.path());
        m.setGpuIdentityForTest(identity());
        m.setGpuProofScratchParentForTest(aliasedScratch);
        QString error;
        ASSERT_TRUE(m.loadQueue(&error));
        ASSERT_TRUE(m.addJob(cdngTestJob(QStringLiteral("j_anc"), outDir.path()), 2, &error, false));
        error.clear();
        ASSERT_TRUE(m.verifyGpuExport(QStringLiteral("j_anc"), &error));
        ASSERT_TRUE(waitUntil([&]() { return !m.gpuVerificationRunning(); }));
        ASSERT_TRUE(m.lastGpuVerificationError().contains(QStringLiteral("link"))
                 || m.lastGpuVerificationError().contains(QStringLiteral("network")));
        ASSERT_TRUE(QFileInfo::exists(victimFile));
        QDir().rmdir(aliasRoot);

        m.setGpuProofScratchParentForTest(QStringLiteral("//fileserver/share/scratch"));
        error.clear();
        ASSERT_TRUE(m.verifyGpuExport(QStringLiteral("j_anc"), &error));
        ASSERT_TRUE(waitUntil([&]() { return !m.gpuVerificationRunning(); }));
        ASSERT_TRUE(m.lastGpuVerificationError().contains(QStringLiteral("network")));
    }

    /* 3) Pre-existing sibling inside .mlvapp-gpu-proof AND pre-existing sentinel files in jobs/ MUST NOT
     *    be touched or deleted! Proof job docs live exclusively inside run-<ts>-<uuid>. */
    {
        QTemporaryDir siblingStore;
        QTemporaryDir siblingScratch;
        ASSERT_TRUE(siblingStore.isValid() && siblingScratch.isValid());
        const QString scratchBase = QDir(siblingScratch.path()).filePath(QStringLiteral(".mlvapp-gpu-proof"));
        const QString siblingFile = QDir(scratchBase).filePath(QStringLiteral("preexisting_sibling/keep_me.txt"));
        writeFile(siblingFile, QByteArray("untouched-sibling"));
#ifndef Q_OS_WIN
        ASSERT_EQ(0, ::chmod(QFile::encodeName(scratchBase).constData(), 0700));
#endif

        const QString sentinelCpu = QDir(siblingStore.path()).filePath(QStringLiteral("jobs/gpu-proof-cpu.json"));
        const QString sentinelGpu = QDir(siblingStore.path()).filePath(QStringLiteral("jobs/gpu-proof-gpu.json"));
        writeFile(sentinelCpu, QByteArray("{\"sentinel\":\"cpu\"}"));
        writeFile(sentinelGpu, QByteArray("{\"sentinel\":\"gpu\"}"));

        BatchManager m(siblingStore.path());
        m.setGpuIdentityForTest(identity());
        m.setDevProofRecordedForTest(true);
        m.setGpuProofScratchParentForTest(siblingScratch.path());
        QString error;
        ASSERT_TRUE(m.loadQueue(&error));
        ASSERT_TRUE(m.addJob(cdngTestJob(QStringLiteral("j_sib"), outDir.path()), 2, &error, false));
        ASSERT_TRUE(m.verifyGpuExport(QStringLiteral("j_sib"), &error));
        ASSERT_TRUE(waitUntil([&]() { return !m.gpuVerificationRunning(); }));
        ASSERT_TRUE(m.gpuExportAllowed());

        /* Pre-existing sibling and jobs/ sentinels are completely intact; only our exclusive run-* dir was cleaned! */
        ASSERT_TRUE(QFileInfo::exists(siblingFile));
        const QStringList remaining = QDir(scratchBase).entryList(QDir::Dirs | QDir::NoDotAndDotDot);
        ASSERT_EQ(1, remaining.size());
        ASSERT_EQ(std::string("preexisting_sibling"), remaining.first().toStdString());

        QFile fCpu(sentinelCpu), fGpu(sentinelGpu);
        ASSERT_TRUE(fCpu.open(QIODevice::ReadOnly) && fGpu.open(QIODevice::ReadOnly));
        ASSERT_EQ(std::string("{\"sentinel\":\"cpu\"}"), fCpu.readAll().toStdString());
        ASSERT_EQ(std::string("{\"sentinel\":\"gpu\"}"), fGpu.readAll().toStdString());
    }

    /* 4) Pre-existing EMPTY .mlvapp-gpu-proof directory MUST NOT be removed on cleanup (we didn't create it). */
    {
        QTemporaryDir emptyStore;
        QTemporaryDir emptyScratch;
        ASSERT_TRUE(emptyStore.isValid() && emptyScratch.isValid());
        const QString scratchBase = QDir(emptyScratch.path()).filePath(QStringLiteral(".mlvapp-gpu-proof"));
        ASSERT_TRUE(QDir(emptyScratch.path()).mkdir(QStringLiteral(".mlvapp-gpu-proof")));
#ifndef Q_OS_WIN
        ASSERT_EQ(0, ::chmod(QFile::encodeName(scratchBase).constData(), 0700));
#endif

        BatchManager m(emptyStore.path());
        m.setGpuIdentityForTest(identity());
        m.setDevProofRecordedForTest(true);
        m.setGpuProofScratchParentForTest(emptyScratch.path());
        QString error;
        ASSERT_TRUE(m.loadQueue(&error));
        ASSERT_TRUE(m.addJob(cdngTestJob(QStringLiteral("j_empty"), outDir.path()), 2, &error, false));
        ASSERT_TRUE(m.verifyGpuExport(QStringLiteral("j_empty"), &error));
        ASSERT_TRUE(waitUntil([&]() { return !m.gpuVerificationRunning(); }));
        ASSERT_TRUE(m.gpuExportAllowed());

        ASSERT_TRUE(QFileInfo::exists(scratchBase));
        ASSERT_TRUE(QDir(scratchBase).entryList(QDir::AllEntries | QDir::NoDotAndDotDot).isEmpty());
    }
}

TEST(GpuExportProof, VerifyGpuExportEndToEndCancelLatchesAndReportSaveFailureIsStatusOnly)
{
    ScopedSettings settings;
    ScopedEnvVar sleeper("MLVAPP_TEST_BATCH_SLEEPER", QByteArrayLiteral("proof_ok"));
    QTemporaryDir store;
    QTemporaryDir scratchParent;
    QTemporaryDir outDir;
    ASSERT_TRUE(store.isValid() && scratchParent.isValid() && outDir.isValid());

    BatchManager m(store.path());
    m.setGpuIdentityForTest(identity());
    m.setGpuProofScratchParentForTest(scratchParent.path());
    QString error;
    ASSERT_TRUE(m.loadQueue(&error));
    ASSERT_TRUE(m.addJob(cdngTestJob(QStringLiteral("j1"), outDir.path()), 2, &error, false));
    m.setDevProofRecordedForTest(true);

    /* 1) Cancel during CPU stage: GPU stage must NEVER launch, background cleanup removes run dir & created parent. */
    bool gpuStageStarted = false;
    QString lastStatus;
    QMetaObject::Connection c1 = QObject::connect(&m.pool(), &BatchWorkerPool::jobEvent,
        [&](const QString &id, const QJsonObject &ev) {
            if( id == QLatin1String(BatchManager::kProofCpuId)
             && ev.value(QStringLiteral("event")).toString() == QStringLiteral("done") )
                m.cancelGpuVerification();
            if( id == QLatin1String(BatchManager::kProofGpuId) )
                gpuStageStarted = true;
        });
    QMetaObject::Connection c2 = QObject::connect(&m, &BatchManager::gpuProofStatus,
        [&](const QString &s) {
            lastStatus = s;
            if( s.contains(QStringLiteral("GPU run")) ) gpuStageStarted = true;
        });

    ASSERT_TRUE(m.verifyGpuExport(QStringLiteral("j1"), &error));
    ASSERT_TRUE(waitUntil([&]() { return !m.gpuVerificationRunning(); }));
    QObject::disconnect(c1);
    QObject::disconnect(c2);

    ASSERT_TRUE(!gpuStageStarted);
    ASSERT_TRUE(lastStatus.contains(QStringLiteral("cancelled")));
    ASSERT_TRUE(!QFileInfo::exists(m.gpuProofPath()));
    ASSERT_TRUE(!QFileInfo::exists(QDir(scratchParent.path()).filePath(QStringLiteral(".mlvapp-gpu-proof"))));

    /* 2) Cancel during Comparing (async): no proof saved, background cleanup removes run dir & created parent. */
    {
        ScopedEnvVar bigProof("MLVAPP_TEST_PROOF_BYTES", QByteArrayLiteral("4194304"));
        lastStatus.clear();
        bool queuedCancel = false;
        QMetaObject::Connection c3b = QObject::connect(&m, &BatchManager::gpuProofStatus,
            [&](const QString &s) {
                lastStatus = s;
                if( s.contains(QStringLiteral("comparing every file")) && !queuedCancel )
                {
                    queuedCancel = true;
                    QTimer::singleShot(0, &m, &BatchManager::cancelGpuVerification);
                }
            });
        ASSERT_TRUE(m.verifyGpuExport(QStringLiteral("j1"), &error));
        ASSERT_TRUE(waitUntil([&]() { return !m.gpuVerificationRunning(); }));
        QObject::disconnect(c3b);

        ASSERT_TRUE(queuedCancel);
        ASSERT_TRUE(lastStatus.contains(QStringLiteral("cancelled")));
        ASSERT_TRUE(!QFileInfo::exists(m.gpuProofPath()));
        ASSERT_TRUE(!QFileInfo::exists(QDir(scratchParent.path()).filePath(QStringLiteral(".mlvapp-gpu-proof"))));
    }

    /* 3) A full uncancelled compare reports identical, saves a report, leaves the gate as it was, cleans scratch. */
    lastStatus.clear();
    QMetaObject::Connection cOk = QObject::connect(&m, &BatchManager::gpuProofStatus,
        [&](const QString &s) { lastStatus = s; });
    ASSERT_TRUE(m.verifyGpuExport(QStringLiteral("j1"), &error));
    ASSERT_TRUE(waitUntil([&]() { return !m.gpuVerificationRunning(); }));
    QObject::disconnect(cOk);

    ASSERT_TRUE(lastStatus.contains(QStringLiteral("GPU and CPU exports identical: 2 files (2 GPU frames)")));
    ASSERT_TRUE(m.lastGpuVerificationError().isEmpty());
    ASSERT_TRUE(m.gpuExportAllowed());
    const QString reportPath = m.lastGpuCompareReportPath();
    ASSERT_TRUE(reportPath.startsWith(QDir(store.path()).filePath(QStringLiteral("gpu-compare-reports/"))));
    GpuExportProof saved;
    ASSERT_TRUE(GpuExportProof::load(reportPath, &saved, &error));
    ASSERT_EQ(2, static_cast<int>(saved.dngFilesCompared));
    ASSERT_EQ(2, static_cast<int>(saved.gpuFramesTotal()));
    ASSERT_EQ(1, saved.clips.size());
    ASSERT_EQ(2, static_cast<int>(saved.clips.first().cpuFrames));
    ASSERT_EQ(2, static_cast<int>(saved.clips.first().dngFiles));
    ASSERT_TRUE(QFileInfo::exists(reportPath.left(reportPath.size() - 4) + QStringLiteral("txt")));
    ASSERT_TRUE(!QFileInfo::exists(m.gpuProofPath()));
    ASSERT_TRUE(!QFileInfo::exists(QDir(scratchParent.path()).filePath(QStringLiteral(".mlvapp-gpu-proof"))));

    /* 4) A report that cannot be saved (a file where the reports folder goes) is a status message only: the
     *    compare result still shows, and the gate is unchanged. */
    {
        QDir(QDir(store.path()).filePath(QStringLiteral("gpu-compare-reports"))).removeRecursively();
        writeFile(QDir(store.path()).filePath(QStringLiteral("gpu-compare-reports")), QByteArray("not a folder"));
        lastStatus.clear();
        QStringList statuses;
        QMetaObject::Connection cSave = QObject::connect(&m, &BatchManager::gpuProofStatus,
            [&](const QString &s) { lastStatus = s; statuses << s; });
        ASSERT_TRUE(m.verifyGpuExport(QStringLiteral("j1"), &error));
        ASSERT_TRUE(waitUntil([&]() { return !m.gpuVerificationRunning(); }));
        QObject::disconnect(cSave);

        ASSERT_TRUE(lastStatus.contains(QStringLiteral("identical")));
        ASSERT_TRUE(lastStatus.contains(QStringLiteral("report could not be saved")));
        ASSERT_TRUE(m.lastGpuCompareReportPath().isEmpty());
        QString why;
        ASSERT_TRUE(m.gpuExportAllowed(&why));
        ASSERT_TRUE(m.cachedGpuGateSnapshot().allowed);
        QFile::remove(QDir(store.path()).filePath(QStringLiteral("gpu-compare-reports")));
    }
}

TEST(GpuExportProof, CompareDeltaWritesDefectReportAndNeverLocks)
{
    ScopedSettings settings;
    ScopedEnvVar sleeper("MLVAPP_TEST_BATCH_SLEEPER", QByteArrayLiteral("proof_ok"));
    QTemporaryDir store;
    QTemporaryDir scratchParent;
    QTemporaryDir outDir;
    ASSERT_TRUE(store.isValid() && scratchParent.isValid() && outDir.isValid());

    BatchManager m(store.path());
    m.setGpuIdentityForTest(identity());
    m.setDevProofRecordedForTest(true);
    m.setGpuProofScratchParentForTest(scratchParent.path());
    QString error;
    ASSERT_TRUE(m.loadQueue(&error));
    ASSERT_TRUE(m.gpuExportAllowed());
    ASSERT_TRUE(m.addJob(cdngTestJob(QStringLiteral("M16-1457"), outDir.path()), 2, &error, false));

    /* The fake GPU stage writes its files before it reports done; flip one byte of frame 2 then. */
    bool flipped = false;
    QMetaObject::Connection cFlip = QObject::connect(&m.pool(), &BatchWorkerPool::jobEvent,
        [&](const QString &id, const QJsonObject &ev) {
            if( id != QLatin1String(BatchManager::kProofGpuId)
             || ev.value(QStringLiteral("event")).toString() != QStringLiteral("done") ) return;
            const QString f = gpuStageOutputFile(scratchParent.path(), QStringLiteral("M16-1457"),
                                                 QStringLiteral("M16-1457_000002.dng"));
            QByteArray bytes = readAllBytes(f);
            if( f.isEmpty() || bytes.isEmpty() ) return;
            bytes[10] = static_cast<char>(bytes.at(10) ^ 0x01);
            writeFile(f, bytes);
            flipped = true;
        });
    QString lastStatus;
    QMetaObject::Connection cStatus = QObject::connect(&m, &BatchManager::gpuProofStatus,
        [&](const QString &s) { lastStatus = s; });
    ASSERT_TRUE(m.verifyGpuExport(QStringLiteral("M16-1457"), &error));
    ASSERT_TRUE(waitUntil([&]() { return !m.gpuVerificationRunning(); }));
    QObject::disconnect(cFlip);
    QObject::disconnect(cStatus);

    ASSERT_TRUE(flipped);
    ASSERT_TRUE(lastStatus.startsWith(QStringLiteral("DELTA: 1 file(s) differ")));
    ASSERT_TRUE(lastStatus.contains(QStringLiteral("M16-1457")));
    ASSERT_TRUE(lastStatus.contains(QStringLiteral("frames 2")));
    const QString reportJson = m.lastGpuCompareReportPath();
    ASSERT_TRUE(lastStatus.contains(QDir::toNativeSeparators(reportJson)));
    ASSERT_TRUE(reportJson.startsWith(QDir(store.path()).filePath(QStringLiteral("gpu-compare-reports/"))));
    ASSERT_TRUE(reportJson.endsWith(QStringLiteral(".json")));
    GpuExportProof report;
    ASSERT_TRUE(GpuExportProof::load(reportJson, &report, &error));
    ASSERT_EQ(1, static_cast<int>(report.mismatchedCount));
    const QString reportTxt = reportJson.left(reportJson.size() - 4) + QStringLiteral("txt");
    const QString text = QString::fromUtf8(readAllBytes(reportTxt));
    ASSERT_TRUE(text.contains(QStringLiteral("M16-1457")));
    ASSERT_TRUE(text.contains(QStringLiteral("M16-1457/M16-1457_000002.dng")));
    ASSERT_TRUE(text.contains(QStringLiteral("frames: 2")));
    ASSERT_TRUE(text.contains(identity().gpuName));
    ASSERT_TRUE(text.contains(identity().gpuUuid));
    ASSERT_TRUE(text.contains(identity().driverVersion));
    ASSERT_TRUE(text.contains(identity().reconDllSha256));
    ASSERT_TRUE(text.contains(QStringLiteral("App version:")));

    /* A delta is a defect report, never a lock: the option stays on, now and after a restart. */
    ASSERT_TRUE(m.gpuExportAllowed());
    ASSERT_TRUE(m.cachedGpuGateSnapshot().allowed);
    ASSERT_TRUE(!QFileInfo::exists(m.gpuProofPath()));
    ASSERT_TRUE(!QFileInfo::exists(m.gpuProofPath() + QStringLiteral(".revoked")));
    {
        BatchManager restarted(store.path());
        restarted.setGpuIdentityForTest(identity());
        restarted.setDevProofRecordedForTest(true);
        ASSERT_TRUE(restarted.gpuExportAllowed());
    }
}

TEST(GpuExportProof, DefectReportListsClipsFramesAndVersions)
{
    GpuExportProof p = passingProof();
    p.jobName = QStringLiteral("M16-1327, M16-1457");
    p.createdUtc = QStringLiteral("2026-12-14T16:00:00Z");
    p.identity.cudaVisibleDevices.clear();
    p.mismatchedCount = 3;
    p.mismatched << QStringLiteral("M16-1327/M16-1327_000086.dng") << QStringLiteral("M16-1327/M16-1327_000087.dng")
                 << QStringLiteral("M16-1327/notes.bin");
    p.missingInGpuCount = 1;
    p.missingInGpu << QStringLiteral("M16-1457/M16-1457_000001.dng");
    p.extraInGpuCount = 1;
    p.extraInGpu << QStringLiteral("M16-1457/stray.tmp");

    const QString r = p.defectReport();
    ASSERT_TRUE(r.contains(QStringLiteral("Job: M16-1327, M16-1457")));
    ASSERT_TRUE(r.contains(QStringLiteral("Clip M16-1327")));
    ASSERT_TRUE(r.contains(QStringLiteral("frames: 86, 87")));
    ASSERT_TRUE(r.contains(QStringLiteral("M16-1327/M16-1327_000086.dng")));
    ASSERT_TRUE(r.contains(QStringLiteral("M16-1327/notes.bin")));      /* no frame number: listed by path */
    ASSERT_TRUE(r.contains(QStringLiteral("Clip M16-1457")));
    ASSERT_TRUE(r.contains(QStringLiteral("missing in GPU export: M16-1457/M16-1457_000001.dng")));
    ASSERT_TRUE(r.contains(QStringLiteral("only in GPU export: M16-1457/stray.tmp")));
    ASSERT_TRUE(r.contains(QStringLiteral("Differing files: 3")));
    ASSERT_TRUE(r.contains(QStringLiteral("Missing in GPU export: 1")));
    ASSERT_TRUE(r.contains(QStringLiteral("Only in GPU export: 1")));
    ASSERT_TRUE(r.contains(QStringLiteral("GPU: NVIDIA GeForce RTX 4090 (GPU-11111111-2222-3333-4444-555555555555)")));
    ASSERT_TRUE(r.contains(QStringLiteral("Driver: 566.36")));
    ASSERT_TRUE(r.contains(QStringLiteral("App version:")));
    ASSERT_TRUE(r.contains(QStringLiteral("App SHA-256: ") + hex64('a')));
    ASSERT_TRUE(r.contains(QStringLiteral("CUDA backend: ") + identity().reconDllPath));
    ASSERT_TRUE(r.contains(QStringLiteral("CUDA backend SHA-256: ") + hex64('b')));
    ASSERT_TRUE(r.contains(QStringLiteral("Created: 2026-12-14T16:00:00Z")));

    /* An identical result says so; a list cut at its cap says how many were not listed. */
    ASSERT_TRUE(passingProof().defectReport().contains(QStringLiteral("Differing files: 0")));
    GpuExportProof capped = passingProof();
    capped.mismatchedCount = 25;
    for( int i = 1; i <= 20; ++i )
        capped.mismatched << QStringLiteral("M16-1327/M16-1327_%1.dng").arg(i, 6, 10, QLatin1Char('0'));
    ASSERT_TRUE(capped.defectReport().contains(QStringLiteral("5 more not listed")));
}

TEST(GpuExportProof, DevProofReceiptIsRecordedAndPassing)
{
    const QString path = repo_file_path(QString::fromLatin1(gpu_export_dev_proof::receiptPath()));
    ASSERT_TRUE(QFileInfo::exists(path));
    const QJsonDocument doc = QJsonDocument::fromJson(readAllBytes(path));
    ASSERT_TRUE(doc.isObject());
    const QJsonObject o = doc.object();
    ASSERT_EQ(std::string("mlvapp.gpu-export-dev-proof/1"), o.value(QStringLiteral("schema")).toString().toStdString());
    const QString status = o.value(QStringLiteral("status")).toString();
    ASSERT_TRUE(status == QStringLiteral("passed") || status == QStringLiteral("pending"));
    /* adversary 6e788946 A5: the compile-time switch opens the gate only together with a receipt that passes the
     * strict validator (every measured field present, integral and consistent; no blank or zero identifiers). */
    QString why;
    const bool valid = gpu_export_dev_proof::validateReceipt(o, &why);
    ASSERT_EQ(valid, gpu_export_dev_proof::recorded());
    if( status == QStringLiteral("passed") )
    {
        ASSERT_TRUE(valid);
        /* adversary ad126a4c A4: activation opens the measured evidence. The packet is in the repo beside the receipt and its
         * bytes hash to the SHA-256 the receipt and the build both record. */
        const QString packet = repo_file_path(o.value(QStringLiteral("evidencePacket")).toString());
        ASSERT_TRUE(QFileInfo(packet).isFile());
        ASSERT_EQ(o.value(QStringLiteral("evidencePacketSha256")).toString().toStdString(),
                  gpu_export_proof::fileSha256(packet).toStdString());
        ASSERT_EQ(gpu_export_dev_proof::compiledBinding().evidencePacketSha256.toStdString(),
                  gpu_export_proof::fileSha256(packet).toStdString());
    }
    else
    {
        /* Pending: says why, and claims no measurement. */
        ASSERT_TRUE(!valid);
        ASSERT_TRUE(!o.value(QStringLiteral("reason")).toString().trimmed().isEmpty());
        ASSERT_TRUE(!o.contains(QStringLiteral("filesCompared")));
        ASSERT_TRUE(!o.contains(QStringLiteral("gpuReplacedFrames")));
    }
}

namespace {

QJsonObject goodDevReceipt()
{
    QJsonObject o;
    o.insert(QStringLiteral("schema"), QStringLiteral("mlvapp.gpu-export-dev-proof/1"));
    o.insert(QStringLiteral("status"), QStringLiteral("passed"));
    o.insert(QStringLiteral("host"), QStringLiteral("ULTRA-MAGNUS"));
    o.insert(QStringLiteral("gpuName"), QStringLiteral("NVIDIA GeForce RTX 4090"));
    o.insert(QStringLiteral("driverVersion"), QStringLiteral("566.36"));
    o.insert(QStringLiteral("sourceCommit"), QStringLiteral("9e08bee9a7bdd256974464e5ca98c40ac58872f6"));
    o.insert(QStringLiteral("appSha256"), hex64('a'));
    o.insert(QStringLiteral("reconDllSha256"), hex64('b'));
    /* adversary 14b07074 A4: the named dev tests, each passed, none skipped (they skip without CUDA) or failed. */
    QJsonArray tests;
    for( const char *name : { "DualIsoPipeline.GpuExportCudaBackendIsByteExactForCompressedAndUncompressedDng",
                              "DualIsoPipeline.GpuExportTrustedCudaBackendIsByteExactForCompressedAndUncompressedDng",
                              "DualIsoPipeline.GpuExportParityMatrixIsByteExactAcrossEligibleConfigs",
                              "DualIsoGpuAmazeExport.GpuExportAmazeParityMatrixIsByteExact" } )
    {
        QJsonObject t;
        t.insert(QStringLiteral("name"), QString::fromLatin1(name));
        t.insert(QStringLiteral("passed"), 1.0);
        t.insert(QStringLiteral("skipped"), 0.0);
        t.insert(QStringLiteral("failed"), 0.0);
        tests.append(t);
    }
    o.insert(QStringLiteral("tests"), tests);
    o.insert(QStringLiteral("filesCompared"), 24.0);
    o.insert(QStringLiteral("dngPairsMatched"), 24.0);
    o.insert(QStringLiteral("gpuReplacedFrames"), 24.0);
    o.insert(QStringLiteral("mismatched"), 0.0);
    /* adversary ad126a4c A4: the packet is committed with the receipt, so the activation test can open and hash it. */
    o.insert(QStringLiteral("evidencePacket"), QStringLiteral("docs/receipts/gpu-export-dev-proof-packet.zip"));
    o.insert(QStringLiteral("evidencePacketSha256"), hex64('c'));
    o.insert(QStringLiteral("createdUtc"), QStringLiteral("2026-12-14T16:00:00Z"));
    return o;
}

/* What a build that records goodDevReceipt() would compile in (adversary 14b07074 A4). */
gpu_export_dev_proof::ReceiptBinding goodBinding()
{
    gpu_export_dev_proof::ReceiptBinding b;
    b.sourceCommit = QStringLiteral("9e08bee9a7bdd256974464e5ca98c40ac58872f6");
    b.evidencePacketSha256 = hex64('c');
    b.requiredTests = gpu_export_dev_proof::requiredDevTests();
    return b;
}

} // namespace

TEST(GpuExportProof, DevProofReceiptValidatorRejectsContradictoryBlankOrMissingFields)
{
    QString why;
    ASSERT_TRUE(gpu_export_dev_proof::validateReceiptAgainst(goodDevReceipt(), goodBinding(), &why));

    /* The adversary's receipt: fractional and contradictory counts, a zero DLL hash, blank identifiers, nothing else. */
    QJsonObject bad;
    bad.insert(QStringLiteral("schema"), QStringLiteral("mlvapp.gpu-export-dev-proof/1"));
    bad.insert(QStringLiteral("status"), QStringLiteral("passed"));
    bad.insert(QStringLiteral("mismatched"), 0.0);
    bad.insert(QStringLiteral("filesCompared"), 1.5);
    bad.insert(QStringLiteral("dngPairsMatched"), 2.5);
    bad.insert(QStringLiteral("gpuReplacedFrames"), 999.0);
    bad.insert(QStringLiteral("reconDllSha256"), QString(64, QLatin1Char('0')));
    bad.insert(QStringLiteral("gpuName"), QStringLiteral(" "));
    bad.insert(QStringLiteral("driverVersion"), QStringLiteral(" "));
    bad.insert(QStringLiteral("sourceCommit"), QStringLiteral(" "));
    ASSERT_TRUE(!gpu_export_dev_proof::validateReceiptAgainst(bad, goodBinding(), &why));
    ASSERT_TRUE(!why.isEmpty());

    /* Each defect alone is refused. */
    auto refuses = [&](const char *key, const QJsonValue &value) {
        QJsonObject o = goodDevReceipt();
        if( value.isUndefined() ) o.remove(QString::fromLatin1(key));
        else o.insert(QString::fromLatin1(key), value);
        QString w;
        return !gpu_export_dev_proof::validateReceiptAgainst(o, goodBinding(), &w) && !w.isEmpty();
    };
    ASSERT_TRUE(refuses("status", QStringLiteral("pending")));
    ASSERT_TRUE(refuses("filesCompared", 1.5));
    ASSERT_TRUE(refuses("filesCompared", 0.0));
    ASSERT_TRUE(refuses("dngPairsMatched", 25.0));      /* more DNG pairs than files */
    ASSERT_TRUE(refuses("gpuReplacedFrames", 999.0));   /* more GPU frames than DNG pairs */
    ASSERT_TRUE(refuses("gpuReplacedFrames", 0.0));
    ASSERT_TRUE(refuses("mismatched", 1.0));
    ASSERT_TRUE(refuses("mismatched", QJsonValue()));
    ASSERT_TRUE(refuses("reconDllSha256", QString(64, QLatin1Char('0'))));
    ASSERT_TRUE(refuses("appSha256", QStringLiteral("aa")));
    ASSERT_TRUE(refuses("gpuName", QStringLiteral(" ")));
    ASSERT_TRUE(refuses("driverVersion", QJsonValue()));
    ASSERT_TRUE(refuses("host", QStringLiteral("")));
    ASSERT_TRUE(refuses("sourceCommit", QStringLiteral("9e08bee")));
    ASSERT_TRUE(refuses("evidencePacket", QJsonValue()));
    ASSERT_TRUE(refuses("evidencePacketSha256", QStringLiteral("x")));
    ASSERT_TRUE(refuses("createdUtc", QStringLiteral("yesterday")));
    ASSERT_TRUE(refuses("tests", QJsonArray()));
    QJsonObject failedTest;
    failedTest.insert(QStringLiteral("name"), QStringLiteral("DualIsoPipeline.GpuExport*"));
    failedTest.insert(QStringLiteral("passed"), 3.0);
    failedTest.insert(QStringLiteral("skipped"), 0.0);
    failedTest.insert(QStringLiteral("failed"), 1.0);
    ASSERT_TRUE(refuses("tests", QJsonArray{ failedTest }));
}

TEST(GpuExportProof, ExportBackendSelectorOtherThanCudaMakesGpuUnavailable)
{
    ScopedSettings settings;
    ScopedUnsetEnvVar unsetExport("MLVAPP_GPU_EXPORT_BACKEND");
    ScopedUnsetEnvVar unsetRecon("MLVAPP_GPU_RECON_BACKEND");
    QTemporaryDir store;
    ASSERT_TRUE(store.isValid());
    BatchManager m(store.path());
    m.setGpuIdentityForTest(identity());
    m.setDevProofRecordedForTest(true);
    QString error;
    ASSERT_TRUE(m.loadQueue(&error));
    ASSERT_TRUE(m.gpuExportAllowed());

    QString why;
    {
        /* The CUDA DLL accepts exactly "cuda" (igpu_recon_create strcmp); the child inherits this variable. */
        ScopedEnvVar upper("MLVAPP_GPU_EXPORT_BACKEND", QByteArrayLiteral("CUDA"));
        ASSERT_TRUE(!m.gpuExportAllowed(&why));
        ASSERT_TRUE(why.contains(QStringLiteral("MLVAPP_GPU_EXPORT_BACKEND")));
    }
    {
        ScopedEnvVar recon("MLVAPP_GPU_RECON_BACKEND", QByteArrayLiteral("CUDA"));
        ASSERT_TRUE(!m.gpuExportAllowed(&why));
        ASSERT_TRUE(why.contains(QStringLiteral("MLVAPP_GPU_RECON_BACKEND")));
        /* The export variable is read first, as llrawproc does. */
        ScopedEnvVar exportOk("MLVAPP_GPU_EXPORT_BACKEND", QByteArrayLiteral("cuda"));
        ASSERT_TRUE(m.gpuExportAllowed(&why));
    }
    {
        ScopedEnvVar exact("MLVAPP_GPU_EXPORT_BACKEND", QByteArrayLiteral("cuda"));
        ASSERT_TRUE(m.gpuExportAllowed(&why));
    }
    ASSERT_TRUE(m.gpuExportAllowed());
}

TEST(GpuExportProof, CompareReportPairsNeverOverwriteAndAHalfWrittenPairIsRolledBack)
{
    QTemporaryDir store;
    ASSERT_TRUE(store.isValid());
    const QString dir = QDir(store.path()).filePath(QStringLiteral("gpu-compare-reports"));
    const QString stem = QStringLiteral("20261214T164500000Z");
    GpuExportProof p = passingProof();
    p.mismatchedCount = 1;
    p.mismatched << QStringLiteral("M16-1327/M16-1327_000001.dng");

    /* A4: every candidate name taken -> refuse, never overwrite. */
    writeFile(QDir(dir).filePath(stem + QStringLiteral(".json")), QByteArray("keep"));
    writeFile(QDir(dir).filePath(stem + QStringLiteral(".txt")), QByteArray("keep"));
    for( int n = 1; n <= 99; ++n )
    {
        writeFile(QDir(dir).filePath(QStringLiteral("%1-%2.json").arg(stem).arg(n)), QByteArray("keep"));
        writeFile(QDir(dir).filePath(QStringLiteral("%1-%2.txt").arg(stem).arg(n)), QByteArray("keep"));
    }
    QString error;
    ASSERT_TRUE(BatchManager::saveCompareReport(store.path(), p, &error, stem).isEmpty());
    ASSERT_TRUE(!error.isEmpty());
    ASSERT_TRUE(readAllBytes(QDir(dir).filePath(stem + QStringLiteral("-99.json"))) == QByteArray("keep"));
    ASSERT_TRUE(readAllBytes(QDir(dir).filePath(stem + QStringLiteral("-99.txt"))) == QByteArray("keep"));
    ASSERT_TRUE(readAllBytes(QDir(dir).filePath(stem + QStringLiteral(".json"))) == QByteArray("keep"));

    /* A half-taken name (only the .txt exists) is skipped too. */
    QTemporaryDir store2;
    ASSERT_TRUE(store2.isValid());
    const QString dir2 = QDir(store2.path()).filePath(QStringLiteral("gpu-compare-reports"));
    writeFile(QDir(dir2).filePath(stem + QStringLiteral(".txt")), QByteArray("keep"));
    error.clear();
    const QString saved = BatchManager::saveCompareReport(store2.path(), p, &error, stem);
    ASSERT_EQ(QDir(dir2).filePath(stem + QStringLiteral("-1.json")).toStdString(), saved.toStdString());
    ASSERT_TRUE(readAllBytes(QDir(dir2).filePath(stem + QStringLiteral(".txt"))) == QByteArray("keep"));
    ASSERT_TRUE(QFileInfo::exists(QDir(dir2).filePath(stem + QStringLiteral("-1.txt"))));

    /* A3: the .json commits, the .txt fails -> no half pair is left, and the error says so. */
    QTemporaryDir store3;
    ASSERT_TRUE(store3.isValid());
    error.clear();
    ASSERT_TRUE(BatchManager::saveCompareReport(store3.path(), p, &error, stem, true).isEmpty());
    ASSERT_TRUE(error.contains(QStringLiteral(".txt")));
    const QDir dir3(QDir(store3.path()).filePath(QStringLiteral("gpu-compare-reports")));
    ASSERT_TRUE(dir3.entryList(QDir::Files | QDir::Hidden | QDir::System).isEmpty());
}

TEST(GpuExportProof, ACountedDeltaSurvivesALateCancel)
{
    /* adversary 6e788946 A7: the first pair differed, then the compare was cancelled while reading the second. */
    GpuExportProof work = passingProof();
    work.mismatchedCount = 1;
    work.mismatched << QStringLiteral("M16-1327/M16-1327_000001.dng");
    work.comparisonError = QStringLiteral("verification cancelled");
    BatchManager::CompareSettlement s = BatchManager::settleComparison(&work, false, true);
    ASSERT_TRUE(s.decided);
    ASSERT_TRUE(s.compared);
    ASSERT_TRUE(work.comparisonError.isEmpty());
    ASSERT_TRUE(work.hasDelta());

    /* A cancel before any difference proves nothing. */
    GpuExportProof clean = passingProof();
    clean.comparisonError = QStringLiteral("verification cancelled");
    s = BatchManager::settleComparison(&clean, false, true);
    ASSERT_TRUE(!s.decided);
    ASSERT_TRUE(!s.compared);

    /* A finished compare, and a non-cancelled compare error, both decide. */
    GpuExportProof done = passingProof();
    s = BatchManager::settleComparison(&done, true, false);
    ASSERT_TRUE(s.decided && s.compared);
    GpuExportProof refused = passingProof();
    refused.comparisonError = QStringLiteral("refused symlink in export tree: x");
    s = BatchManager::settleComparison(&refused, false, false);
    ASSERT_TRUE(s.decided && !s.compared);
}

TEST(GpuExportProof, ExportInputChangeBetweenStagesIsInconclusiveNotADelta)
{
    /* adversary 6e788946 A2: an export input (here the clip's receipt; the same fingerprint covers
     * <Documents>/mlv-dng-params.txt, the job receipt and each clip's size and time) changes after the CPU stage. */
    ScopedSettings settings;
    ScopedEnvVar sleeper("MLVAPP_TEST_BATCH_SLEEPER", QByteArrayLiteral("proof_ok"));
    QTemporaryDir store;
    QTemporaryDir scratchParent;
    QTemporaryDir outDir;
    QTemporaryDir inputs;
    ASSERT_TRUE(store.isValid() && scratchParent.isValid() && outDir.isValid() && inputs.isValid());
    const QString receipt = QDir(inputs.path()).filePath(QStringLiteral("grade.marxml"));
    writeFile(receipt, QByteArray("<receipt>UniqueCameraModel: Camera A</receipt>"));

    BatchManager m(store.path());
    m.setGpuIdentityForTest(identity());
    m.setDevProofRecordedForTest(true);
    m.setGpuProofScratchParentForTest(scratchParent.path());
    QString error;
    ASSERT_TRUE(m.loadQueue(&error));
    BatchJob job = cdngTestJob(QStringLiteral("M16-1500"), outDir.path());
    job.clips[0].receiptPath = receipt;
    ASSERT_TRUE(m.addJob(job, 2, &error, false));

    QMetaObject::Connection c = QObject::connect(&m.pool(), &BatchWorkerPool::jobEvent,
        [&](const QString &id, const QJsonObject &ev) {
            const QString kind = ev.value(QStringLiteral("event")).toString();
            if( id == QLatin1String(BatchManager::kProofCpuId) && kind == QStringLiteral("done") )
                writeFile(receipt, QByteArray("<receipt>UniqueCameraModel: Camera B</receipt>"));
            if( id == QLatin1String(BatchManager::kProofGpuId) && kind == QStringLiteral("done") )
            {
                const QString f = gpuStageOutputFile(scratchParent.path(), QStringLiteral("M16-1500"),
                                                     QStringLiteral("M16-1500_000001.dng"));
                QByteArray bytes = readAllBytes(f);
                if( !bytes.isEmpty() ) { bytes[3] = static_cast<char>(bytes.at(3) ^ 0x10); writeFile(f, bytes); }
            }
        });
    QString lastStatus;
    QMetaObject::Connection cs = QObject::connect(&m, &BatchManager::gpuProofStatus, [&](const QString &s) { lastStatus = s; });
    ASSERT_TRUE(m.verifyGpuExport(QStringLiteral("M16-1500"), &error));
    ASSERT_TRUE(waitUntil([&]() { return !m.gpuVerificationRunning(); }));
    QObject::disconnect(c);
    QObject::disconnect(cs);

    ASSERT_TRUE(lastStatus.startsWith(QStringLiteral("Compare inconclusive: ")));
    ASSERT_TRUE(lastStatus.contains(QStringLiteral("export input")));
    ASSERT_TRUE(!lastStatus.contains(QStringLiteral("DELTA")));
    ASSERT_TRUE(m.gpuExportAllowed());
}

TEST(GpuExportProof, CompareResultStaysVisibleAfterTheCompareFinishes)
{
    /* adversary 6e788946 A1: the panel re-reads the manager when the compare ends; the identical result and its
     * report-save warning must still be there to show, not replaced by the availability line. */
    ScopedSettings settings;
    ScopedEnvVar sleeper("MLVAPP_TEST_BATCH_SLEEPER", QByteArrayLiteral("proof_ok"));
    QTemporaryDir store;
    QTemporaryDir scratchParent;
    QTemporaryDir outDir;
    ASSERT_TRUE(store.isValid() && scratchParent.isValid() && outDir.isValid());
    BatchManager m(store.path());
    m.setGpuIdentityForTest(identity());
    m.setDevProofRecordedForTest(true);
    m.setGpuProofScratchParentForTest(scratchParent.path());
    QString error;
    ASSERT_TRUE(m.loadQueue(&error));
    ASSERT_TRUE(m.addJob(cdngTestJob(QStringLiteral("j1"), outDir.path()), 2, &error, false));

    ASSERT_TRUE(m.verifyGpuExport(QStringLiteral("j1"), &error));
    ASSERT_TRUE(waitUntil([&]() { return !m.gpuVerificationRunning(); }));
    ASSERT_TRUE(m.lastGpuCompareStatus().startsWith(QStringLiteral("GPU and CPU exports identical")));

    /* The first compare created the reports folder; put a file where it goes so the next save fails. */
    ASSERT_TRUE(QDir(QDir(store.path()).filePath(QStringLiteral("gpu-compare-reports"))).removeRecursively());
    writeFile(QDir(store.path()).filePath(QStringLiteral("gpu-compare-reports")), QByteArray("not a folder"));
    ASSERT_TRUE(QFileInfo(QDir(store.path()).filePath(QStringLiteral("gpu-compare-reports"))).isFile());
    QString statusAtFinish;
    QMetaObject::Connection c = QObject::connect(&m, &BatchManager::gpuProofChanged, [&]() {
        if( !m.gpuVerificationRunning() ) statusAtFinish = m.lastGpuCompareStatus();
    });
    ASSERT_TRUE(m.verifyGpuExport(QStringLiteral("j1"), &error));
    ASSERT_TRUE(waitUntil([&]() { return !m.gpuVerificationRunning(); }));
    QObject::disconnect(c);
    ASSERT_TRUE(statusAtFinish.contains(QStringLiteral("identical")));
    ASSERT_TRUE(statusAtFinish.contains(QStringLiteral("could not be saved")));
    ASSERT_TRUE(m.lastGpuCompareStatus().contains(QStringLiteral("could not be saved")));
}

TEST(GpuExportProof, VerifyGpuExportEnforcesPreconditionsAndOffThreadSetupExclusionAndShutdownCleanup)
{
    ScopedSettings settings;
    QTemporaryDir store;
    QTemporaryDir scratchParent;
    QTemporaryDir outDir;
    ASSERT_TRUE(store.isValid() && scratchParent.isValid() && outDir.isValid());

    BatchManager m(store.path());
    m.setGpuProofScratchParentForTest(scratchParent.path());
    QString error;
    ASSERT_TRUE(m.loadQueue(&error));
    ASSERT_TRUE(m.addJob(cdngTestJob(QStringLiteral("j1"), outDir.path()), 10, &error, false));

    /* Off-thread identity probe failures report cleanly via lastGpuVerificationError() while active=true during setup. */
    GpuExportIdentity noDll = identity();
    noDll.reconDllSha256.clear();
    m.setGpuIdentityForTest(noDll);
    ASSERT_TRUE(m.verifyGpuExport(QStringLiteral("j1"), &error));
    ASSERT_TRUE(m.gpuVerificationRunning());
    /* Queue exclusion is active immediately during async setup! */
    m.startQueue();
    ASSERT_TRUE(!m.queueRunning());
    ASSERT_TRUE(waitUntil([&]() { return !m.gpuVerificationRunning(); }));
    ASSERT_TRUE(m.lastGpuVerificationError().contains(QStringLiteral("CUDA backend")));

    GpuExportIdentity noGpu = identity();
    noGpu.gpuName.clear();
    m.setGpuIdentityForTest(noGpu);
    ASSERT_TRUE(m.verifyGpuExport(QStringLiteral("j1"), &error));
    ASSERT_TRUE(waitUntil([&]() { return !m.gpuVerificationRunning(); }));
    ASSERT_TRUE(m.lastGpuVerificationError().contains(QStringLiteral("NVIDIA GPU")));

    /* Immediate cancellation during async setup cancels cleanly without launching any child or leaving scratch dirs. */
    m.setGpuIdentityForTest(identity());
    ASSERT_TRUE(m.verifyGpuExport(QStringLiteral("j1"), &error));
    ASSERT_TRUE(m.gpuVerificationRunning());
    m.cancelGpuVerification();
    ASSERT_TRUE(m.gpuVerificationCancelling());
    ASSERT_TRUE(waitUntil([&]() { return !m.gpuVerificationRunning(); }));
    ASSERT_TRUE(!QFileInfo::exists(QDir(scratchParent.path()).filePath(QStringLiteral(".mlvapp-gpu-proof"))));

    /* Synchronous preconditions fail immediately. */
    ASSERT_TRUE(!m.verifyGpuExport(QStringLiteral("missing"), &error));
    ASSERT_TRUE(error.contains(QStringLiteral("CinemaDNG")));

    BatchManager second(store.path());
    ASSERT_TRUE(!second.loadQueue(&error));
    ASSERT_TRUE(second.readOnly());
    error.clear();
    ASSERT_TRUE(!second.verifyGpuExport(QStringLiteral("j1"), &error));
    ASSERT_TRUE(error.contains(QStringLiteral("another MLV App window")));

    /* Destroying BatchManager while a verification child is actively running stops the child first
     * and cleans up our exclusive runDir (and created .mlvapp-gpu-proof) cleanly on shutdown! */
    {
        ScopedEnvVar holdSleeper("MLVAPP_TEST_BATCH_SLEEPER", QByteArrayLiteral("env_hold"));
        QTemporaryDir shutdownStore;
        QTemporaryDir shutdownScratch;
        ASSERT_TRUE(shutdownStore.isValid() && shutdownScratch.isValid());
        const QString scratchBase = QDir(shutdownScratch.path()).filePath(QStringLiteral(".mlvapp-gpu-proof"));
        {
            BatchManager dm(shutdownStore.path());
            dm.setGpuIdentityForTest(identity());
            dm.setGpuProofScratchParentForTest(shutdownScratch.path());
            QString dmErr;
            ASSERT_TRUE(dm.loadQueue(&dmErr));
            ASSERT_TRUE(dm.addJob(cdngTestJob(QStringLiteral("j_hold"), outDir.path()), 2, &dmErr, false));
            bool childStarted = false;
            QObject::connect(&dm.pool(), &BatchWorkerPool::jobEvent, [&](const QString &id, const QJsonObject &ev) {
                if( id == QLatin1String(BatchManager::kProofCpuId)
                 && ev.value(QStringLiteral("event")).toString() == QStringLiteral("test_env") )
                    childStarted = true;
            });
            ASSERT_TRUE(dm.verifyGpuExport(QStringLiteral("j_hold"), &dmErr));
            ASSERT_TRUE(waitUntil([&]() { return childStarted; }));
            ASSERT_TRUE(QFileInfo::exists(scratchBase));
            /* ~BatchManager() runs here while kProofCpuId is actively running! */
        }
        ASSERT_TRUE(!QFileInfo::exists(scratchBase));
    }

    /* Destroying BatchManager AFTER setup worker completes (ok=true, runDirPin held) WITHOUT pumping
     * the event loop guarantees SetupResult is destroyed unclaimed on the GUI thread and offloads
     * cleanup off-thread without orphaning scratch! */
    {
        QTemporaryDir unclaimedStore;
        QTemporaryDir unclaimedScratch;
        ASSERT_TRUE(unclaimedStore.isValid() && unclaimedScratch.isValid());
        const QString scratchBase = QDir(unclaimedScratch.path()).filePath(QStringLiteral(".mlvapp-gpu-proof"));
        std::atomic<bool> setupWorkerDone{ false };
        {
            BatchManager um(unclaimedStore.path());
            um.setGpuIdentityForTest(identity());
            um.setGpuProofScratchParentForTest(unclaimedScratch.path());
            um.setGpuProofSetupDoneHookForTest([&setupWorkerDone]() {
                setupWorkerDone.store(true, std::memory_order_release);
            });
            QString umErr;
            ASSERT_TRUE(um.loadQueue(&umErr));
            ASSERT_TRUE(um.addJob(cdngTestJob(QStringLiteral("j_unclaimed"), outDir.path()), 2, &umErr, false));
            ASSERT_TRUE(um.verifyGpuExport(QStringLiteral("j_unclaimed"), &umErr));
            /* Deterministic barrier: wait for setup worker to set res->ok=true WITHOUT pumping Qt events. */
            QElapsedTimer t;
            t.start();
            while( !setupWorkerDone.load(std::memory_order_acquire) && t.elapsed() < 5000 )
                QThread::yieldCurrentThread();
            ASSERT_TRUE(setupWorkerDone.load(std::memory_order_acquire));
            ASSERT_TRUE(QFileInfo::exists(scratchBase));
            /* ~BatchManager() runs here WITHOUT pumping the event loop -> SetupResult destroyed unclaimed! */
        }
        /* Off-thread cleanup removes runDir and created .mlvapp-gpu-proof cleanly. */
        ASSERT_TRUE(waitUntil([&]() { return !QFileInfo::exists(scratchBase); }));
    }

    /* Async cached gate snapshot refreshes off-thread and never requires GUI-thread hashing or nvidia-smi. */
    {
        QTemporaryDir snapStore;
        ASSERT_TRUE(snapStore.isValid());
        BatchManager sm(snapStore.path());
        sm.setGpuIdentityForTest(identity());
        sm.setDevProofRecordedForTest(true);
        QString smErr;
        ASSERT_TRUE(sm.loadQueue(&smErr));

        const BatchManager::GpuGateSnapshot initial = sm.cachedGpuGateSnapshot();
        ASSERT_TRUE(!initial.ready);
        ASSERT_TRUE(!initial.allowed);

        bool refreshed = false;
        QObject::connect(&sm, &BatchManager::gpuProofChanged, [&]() { refreshed = true; });
        sm.refreshGpuGateAsync();
        ASSERT_TRUE(waitUntil([&]() { return refreshed; }));

        const BatchManager::GpuGateSnapshot after = sm.cachedGpuGateSnapshot();
        ASSERT_TRUE(after.ready);
        ASSERT_TRUE(after.allowed);
        ASSERT_EQ(identity().gpuUuid.toStdString(), after.pinnedGpuUuid.toStdString());

        /* A compare whose setup fails is inconclusive: it says why and changes nothing about the gate. */
        ASSERT_TRUE(sm.addJob(cdngTestJob(QStringLiteral("j_reverify"), outDir.path()), 2, &smErr, false));
        sm.setGpuProofScratchParentForTest(QStringLiteral("//fileserver/share/scratch"));
        QString lastStatus;
        QObject::connect(&sm, &BatchManager::gpuProofStatus, [&](const QString &s) { lastStatus = s; });
        ASSERT_TRUE(sm.verifyGpuExport(QStringLiteral("j_reverify"), &smErr));
        ASSERT_TRUE(waitUntil([&]() { return !sm.gpuVerificationRunning(); }));
        ASSERT_TRUE(lastStatus.startsWith(QStringLiteral("Compare inconclusive: ")));
        ASSERT_TRUE(sm.lastGpuVerificationError().contains(QStringLiteral("network")));
        ASSERT_TRUE(sm.cachedGpuGateSnapshot().allowed);
        ASSERT_TRUE(sm.gpuExportAllowed());
        ASSERT_TRUE(!QFileInfo::exists(sm.gpuProofPath()));
        ASSERT_TRUE(!QFileInfo::exists(sm.gpuProofPath() + QStringLiteral(".revoked")));
    }
}

TEST(GpuExportProof, ZeroGpuFramesTelemetryIsInconclusiveAndNeverLocksEvenIfCancelledBeforeStageExit)
{
    ScopedSettings settings;
    ScopedEnvVar sleeper("MLVAPP_TEST_BATCH_SLEEPER", QByteArrayLiteral("proof_ok"));
    ScopedEnvVar zeroGpu("MLVAPP_TEST_PROOF_ZERO_GPU", QByteArrayLiteral("1"));
    QTemporaryDir store;
    QTemporaryDir scratchParent;
    QTemporaryDir outDir;
    ASSERT_TRUE(store.isValid() && scratchParent.isValid() && outDir.isValid());

    /* Direct unit checks: addCpuEvent / addGpuEvent immediately record definitive receipt errors. */
    {
        GpuExportProof p;
        p.addGpuEvent(gpuEvent(0, 10, QStringLiteral("A")));
        ASSERT_TRUE(!p.comparisonError.isEmpty());
        ASSERT_TRUE(p.comparisonError.contains(QStringLiteral("0 frames")));

        GpuExportProof p2;
        p2.addCpuEvent(doneEvent(0, 0, QStringLiteral("A")));
        ASSERT_TRUE(!p2.comparisonError.isEmpty());

        GpuExportProof p3;
        p3.addCpuEvent(doneEvent(2, 0, QStringLiteral("A")));
        p3.addGpuEvent(doneEvent(3, 0, QStringLiteral("A")));
        ASSERT_TRUE(!p3.comparisonError.isEmpty());
        ASSERT_TRUE(p3.comparisonError.contains(QStringLiteral("disagrees")));

        GpuExportProof p4;
        p4.addGpuEvent(gpuEvent(5, 3, QStringLiteral("A")));
        ASSERT_TRUE(!p4.comparisonError.isEmpty());
    }

    /* End-to-end: the GPU stage reports frames=10, gpuFrames=0 (it ran on the CPU), then the compare is cancelled
     * before the stage exits. The definitive receipt still decides the result: inconclusive, not a delta and not
     * a cancel, and the gate is untouched, now and after a restart. A legacy proof file is left alone. */
    QString error;
    const QString proofPath = QDir(store.path()).filePath(QStringLiteral("gpu-export-proof.json"));
    ASSERT_TRUE(passingProof().save(proofPath, &error));
    const QByteArray legacyBytes = readAllBytes(proofPath);

    BatchManager m(store.path());
    m.setGpuIdentityForTest(identity());
    m.setDevProofRecordedForTest(true);
    m.setGpuProofScratchParentForTest(scratchParent.path());
    ASSERT_TRUE(m.loadQueue(&error));
    ASSERT_TRUE(m.gpuExportAllowed());
    ASSERT_TRUE(m.addJob(cdngTestJob(QStringLiteral("j_zero_gpu"), outDir.path()), 2, &error, false));

    bool sawZeroGpuEvent = false;
    QMetaObject::Connection conn = QObject::connect(&m.pool(), &BatchWorkerPool::jobEvent,
        [&](const QString &id, const QJsonObject &ev) {
            if( id == QLatin1String(BatchManager::kProofGpuId)
             && ev.value(QStringLiteral("event")).toString() == QStringLiteral("gpu") )
            {
                sawZeroGpuEvent = true;
                m.cancelGpuVerification();
            }
        });
    QString lastStatus;
    QMetaObject::Connection cStatus = QObject::connect(&m, &BatchManager::gpuProofStatus,
        [&](const QString &s) { lastStatus = s; });

    ASSERT_TRUE(m.verifyGpuExport(QStringLiteral("j_zero_gpu"), &error));
    ASSERT_TRUE(waitUntil([&]() { return !m.gpuVerificationRunning(); }));
    QObject::disconnect(conn);
    QObject::disconnect(cStatus);

    ASSERT_TRUE(sawZeroGpuEvent);
    ASSERT_TRUE(lastStatus.startsWith(QStringLiteral("Compare inconclusive: ")));
    ASSERT_TRUE(lastStatus.contains(QStringLiteral("0 frames")));
    ASSERT_TRUE(!lastStatus.contains(QStringLiteral("DELTA")));
    ASSERT_TRUE(!m.lastGpuVerificationError().isEmpty());
    ASSERT_TRUE(m.gpuExportAllowed());
    ASSERT_TRUE(m.cachedGpuGateSnapshot().allowed);
    ASSERT_TRUE(readAllBytes(proofPath) == legacyBytes);
    ASSERT_TRUE(!QFileInfo::exists(proofPath + QStringLiteral(".revoked")));

    BatchManager restarted(store.path());
    restarted.setGpuIdentityForTest(identity());
    restarted.setDevProofRecordedForTest(true);
    ASSERT_TRUE(restarted.gpuExportAllowed());
}

TEST(GpuExportProof, CompareReportRollbackChecksEveryRemoveAndNamesWhatWasKept)
{
    /* adversary 14b07074 A2: the .txt is published, then the .json cannot be (its name was taken meanwhile), and the
     * rollback cannot remove the .txt (held open without FILE_SHARE_DELETE on Windows). The error names what was kept;
     * it never says "nothing was kept". A reader never sees a .json without its finished .txt. */
    QTemporaryDir store;
    ASSERT_TRUE(store.isValid());
    const QString dir = QDir(store.path()).filePath(QStringLiteral("gpu-compare-reports"));
    const QString stem = QStringLiteral("20261214T213000000Z");
    GpuExportProof p = passingProof();
    p.mismatchedCount = 1;
    p.mismatched << QStringLiteral("M16-1327/M16-1327_000001.dng");

    /* The plain case: both files, complete, and no temporary file left behind. */
    QString error;
    bool jsonSeenBeforeText = true;
    QByteArray textWhenPublished;
    const QString saved = BatchManager::saveCompareReport(store.path(), p, &error, stem, false,
        [&](const QString &txt, const QString &json) {
            jsonSeenBeforeText = QFileInfo::exists(json);
            textWhenPublished = readAllBytes(txt);
        });
    ASSERT_EQ(QDir(dir).filePath(stem + QStringLiteral(".json")).toStdString(), saved.toStdString());
    ASSERT_TRUE(!jsonSeenBeforeText);
    ASSERT_TRUE(textWhenPublished == p.defectReport().toUtf8());
    ASSERT_TRUE(readAllBytes(QDir(dir).filePath(stem + QStringLiteral(".txt"))) == p.defectReport().toUtf8());
    QStringList entries = QDir(dir).entryList(QDir::Files | QDir::Hidden | QDir::System, QDir::Name);
    ASSERT_EQ(std::string("20261214T213000000Z.json,20261214T213000000Z.txt"),
              entries.join(QLatin1Char(',')).toStdString());

    /* The rollback case. */
    QTemporaryDir store2;
    ASSERT_TRUE(store2.isValid());
    const QString dir2 = QDir(store2.path()).filePath(QStringLiteral("gpu-compare-reports"));
    QString publishedText;
    QString racedJson;
#ifdef Q_OS_WIN
    HANDLE held = INVALID_HANDLE_VALUE;
#endif
    error.clear();
    const QString none = BatchManager::saveCompareReport(store2.path(), p, &error, stem, false,
        [&](const QString &txt, const QString &json) {
            publishedText = txt;
            racedJson = json;
            writeFile(json, QByteArray("raced"));
#ifdef Q_OS_WIN
            held = CreateFileW(reinterpret_cast<LPCWSTR>(QDir::toNativeSeparators(txt).utf16()), GENERIC_READ,
                               FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
#endif
        });
    ASSERT_TRUE(none.isEmpty());
    ASSERT_TRUE(!publishedText.isEmpty());
    ASSERT_TRUE(readAllBytes(racedJson) == QByteArray("raced")); /* never overwritten */
#ifdef Q_OS_WIN
    ASSERT_TRUE(held != INVALID_HANDLE_VALUE);
    CloseHandle(held);
    ASSERT_TRUE(QFileInfo::exists(publishedText));
    ASSERT_TRUE(error.contains(QDir::toNativeSeparators(publishedText)));
    ASSERT_TRUE(error.contains(QStringLiteral("kept")));
    ASSERT_TRUE(!error.contains(QStringLiteral("nothing was kept")));
#else
    ASSERT_TRUE(!QFileInfo::exists(publishedText));
    ASSERT_TRUE(error.contains(QStringLiteral("nothing was kept")));
#endif
    /* No temporary file is left behind: only the raced .json (and on Windows the .txt that could not be removed). */
    for( const QString &name : QDir(dir2).entryList(QDir::Files | QDir::Hidden | QDir::System) )
        ASSERT_TRUE(name.endsWith(QStringLiteral(".json")) || name.endsWith(QStringLiteral(".txt")));

    /* adversary 14b07074 A11 (advisory, one line): a stem is a file name, never a path. */
    QTemporaryDir store3;
    ASSERT_TRUE(store3.isValid());
    error.clear();
    ASSERT_TRUE(BatchManager::saveCompareReport(store3.path(), p, &error, QStringLiteral("../outside")).isEmpty());
    ASSERT_TRUE(!error.isEmpty());
    ASSERT_TRUE(!QFileInfo::exists(QDir(store3.path()).filePath(QStringLiteral("outside.json"))));
    ASSERT_TRUE(!QFileInfo::exists(QDir(store3.path()).filePath(QStringLiteral("outside.txt"))));
}

TEST(GpuExportProof, ADeltaKeptThroughALateCancelIsPublishedAsPartial)
{
    /* adversary 14b07074 A3: frame 1 differed, then Cancel compare arrived while frame 2 was being read. */
    GpuExportProof work = passingProof();
    work.filesCompared = 1;
    work.dngFilesCompared = 1;
    work.mismatchedCount = 1;
    work.mismatched << QStringLiteral("M16-1327/M16-1327_000001.dng");
    work.comparisonError = QStringLiteral("verification cancelled");
    const BatchManager::CompareSettlement s = BatchManager::settleComparison(&work, false, true);
    ASSERT_TRUE(s.decided && s.compared);
    ASSERT_TRUE(work.partial);
    ASSERT_TRUE(work.partialReason.contains(QStringLiteral("cancel")));

    const QJsonObject o = work.toJson();
    ASSERT_TRUE(o.value(QStringLiteral("partial")).toBool());
    ASSERT_TRUE(o.value(QStringLiteral("partialReason")).toString() == work.partialReason);
    GpuExportProof back;
    QString error;
    ASSERT_TRUE(GpuExportProof::fromJson(o, &back, &error));
    ASSERT_TRUE(back.partial);
    ASSERT_TRUE(back.partialReason == work.partialReason);
    ASSERT_TRUE(work.defectReport().contains(QStringLiteral("PARTIAL")));
    ASSERT_TRUE(work.defectReport().contains(work.partialReason));

    const QString status = BatchManager::compareDeltaStatus(work, QStringLiteral("C:/store/r.json"), QString());
    ASSERT_TRUE(status.startsWith(QStringLiteral("PARTIAL DELTA: at least 1 file(s) differ")));
    ASSERT_TRUE(status.contains(QStringLiteral("cancel")));
    ASSERT_TRUE(status.contains(QStringLiteral("r.json")));

    /* A missing file counted first is the same case. */
    GpuExportProof missing = passingProof();
    missing.missingInGpuCount = 1;
    missing.missingInGpu << QStringLiteral("M16-1327/M16-1327_000001.dng");
    missing.comparisonError = QStringLiteral("verification cancelled");
    ASSERT_TRUE(BatchManager::settleComparison(&missing, false, true).compared);
    ASSERT_TRUE(missing.partial);

    /* A compare that ran to the end is not partial. */
    GpuExportProof full = passingProof();
    full.mismatchedCount = 1;
    full.mismatched << QStringLiteral("M16-1327/M16-1327_000001.dng");
    ASSERT_TRUE(BatchManager::settleComparison(&full, true, false).compared);
    ASSERT_TRUE(!full.partial);
    ASSERT_TRUE(!full.toJson().value(QStringLiteral("partial")).toBool());
    ASSERT_TRUE(!full.defectReport().contains(QStringLiteral("PARTIAL")));
    ASSERT_TRUE(BatchManager::compareDeltaStatus(full, QStringLiteral("C:/store/r.json"), QString())
                    .startsWith(QStringLiteral("DELTA: 1 file(s) differ")));
}

TEST(GpuExportProof, DevProofReceiptIsBoundToItsCommitPacketNamedTestsAndAUtcTime)
{
    /* adversary 14b07074 A4: the adversary's receipt, shaped right but measured nowhere. */
    QJsonObject adv;
    adv.insert(QStringLiteral("schema"), QStringLiteral("mlvapp.gpu-export-dev-proof/1"));
    adv.insert(QStringLiteral("status"), QStringLiteral("passed"));
    adv.insert(QStringLiteral("host"), QStringLiteral("OTHER-HOST"));
    adv.insert(QStringLiteral("gpuName"), QStringLiteral("unmeasured GPU"));
    adv.insert(QStringLiteral("driverVersion"), QStringLiteral("1"));
    adv.insert(QStringLiteral("sourceCommit"), QString(40, QLatin1Char('0')));
    adv.insert(QStringLiteral("appSha256"), hex64('a'));
    adv.insert(QStringLiteral("reconDllSha256"), hex64('b'));
    adv.insert(QStringLiteral("evidencePacket"), QStringLiteral("C:/missing/packet.zip"));
    adv.insert(QStringLiteral("evidencePacketSha256"), hex64('c'));
    adv.insert(QStringLiteral("createdUtc"), QStringLiteral("2026-11-01T01:30:00"));
    QJsonObject smoke;
    smoke.insert(QStringLiteral("name"), QStringLiteral("Unrelated.Smoke"));
    smoke.insert(QStringLiteral("passed"), 1.0);
    smoke.insert(QStringLiteral("skipped"), 0.0);
    adv.insert(QStringLiteral("tests"), QJsonArray{ smoke });
    adv.insert(QStringLiteral("filesCompared"), 1.0);
    adv.insert(QStringLiteral("dngPairsMatched"), 1.0);
    adv.insert(QStringLiteral("gpuReplacedFrames"), 1.0);
    adv.insert(QStringLiteral("mismatched"), 0.0);
    QString why;
    ASSERT_TRUE(!gpu_export_dev_proof::validateReceipt(adv, &why));
    ASSERT_TRUE(!why.isEmpty());
    ASSERT_TRUE(!gpu_export_dev_proof::validateReceiptAgainst(adv, goodBinding(), &why));

    /* The build's own binding: none is compiled in while the receipt is pending, so no receipt opens the gate. */
    ASSERT_TRUE(gpu_export_dev_proof::recorded() || !gpu_export_dev_proof::validateReceipt(goodDevReceipt(), &why));
    ASSERT_TRUE(!gpu_export_dev_proof::validateReceiptAgainst(goodDevReceipt(), gpu_export_dev_proof::ReceiptBinding(), &why));

    /* The named dev tests are the GPU byte-exact ones. */
    const QStringList required = gpu_export_dev_proof::requiredDevTests();
    ASSERT_TRUE(required.contains(QStringLiteral("DualIsoGpuAmazeExport.GpuExportAmazeParityMatrixIsByteExact")));
    ASSERT_TRUE(required.contains(QStringLiteral("DualIsoPipeline.GpuExportParityMatrixIsByteExactAcrossEligibleConfigs")));

    auto refusedWith = [&](const std::function<void(QJsonObject *)> &edit) {
        QJsonObject o = goodDevReceipt();
        edit(&o);
        QString w;
        return !gpu_export_dev_proof::validateReceiptAgainst(o, goodBinding(), &w) && !w.isEmpty();
    };
    auto setTests = [](QJsonObject *o, const std::function<void(QJsonObject *, int)> &edit) {
        QJsonArray tests = o->value(QStringLiteral("tests")).toArray();
        for( int i = 0; i < tests.size(); ++i )
        {
            QJsonObject t = tests.at(i).toObject();
            edit(&t, i);
            tests[i] = t;
        }
        o->insert(QStringLiteral("tests"), tests);
    };
    /* adversary ad126a4c A4: the packet is a repo path under docs/receipts/ (the activation test opens and hashes it), never an
     * absolute, parent-relative or out-of-repo path that no check can open. */
    ASSERT_TRUE(refusedWith([](QJsonObject *o) { o->insert(QStringLiteral("evidencePacket"), QStringLiteral("C:/missing/packet.zip")); }));
    ASSERT_TRUE(refusedWith([](QJsonObject *o) { o->insert(QStringLiteral("evidencePacket"), QStringLiteral("docs/receipts/../../x.zip")); }));
    ASSERT_TRUE(refusedWith([](QJsonObject *o) {
        o->insert(QStringLiteral("evidencePacket"), QStringLiteral(".claude-state/profiling/ultramagnus-cdng-export/packet.zip"));
    }));
    /* bound fields */
    ASSERT_TRUE(refusedWith([](QJsonObject *o) { o->insert(QStringLiteral("sourceCommit"), QString(40, QLatin1Char('1'))); }));
    ASSERT_TRUE(refusedWith([](QJsonObject *o) { o->insert(QStringLiteral("evidencePacketSha256"), hex64('d')); }));
    /* a time without a zone */
    ASSERT_TRUE(refusedWith([](QJsonObject *o) { o->insert(QStringLiteral("createdUtc"), QStringLiteral("2026-11-01T01:30:00")); }));
    ASSERT_TRUE(!refusedWith([](QJsonObject *o) { o->insert(QStringLiteral("createdUtc"), QStringLiteral("2026-12-14T17:00:00+01:00")); }));
    /* the failed counter is required */
    ASSERT_TRUE(refusedWith([&](QJsonObject *o) {
        setTests(o, [](QJsonObject *t, int i) { if( i == 0 ) t->remove(QStringLiteral("failed")); });
    }));
    /* a named test missing, skipped, or with nothing passed */
    ASSERT_TRUE(refusedWith([](QJsonObject *o) {
        QJsonArray tests = o->value(QStringLiteral("tests")).toArray();
        tests.removeAt(tests.size() - 1);
        o->insert(QStringLiteral("tests"), tests);
    }));
    ASSERT_TRUE(refusedWith([&](QJsonObject *o) {
        setTests(o, [](QJsonObject *t, int i) { if( i == 1 ) t->insert(QStringLiteral("skipped"), 1.0); });
    }));
    ASSERT_TRUE(refusedWith([&](QJsonObject *o) {
        setTests(o, [](QJsonObject *t, int i) { if( i == 2 ) t->insert(QStringLiteral("passed"), 0.0); });
    }));
    /* an extra unrelated test does not hurt */
    ASSERT_TRUE(!refusedWith([](QJsonObject *o) {
        QJsonArray tests = o->value(QStringLiteral("tests")).toArray();
        QJsonObject t;
        t.insert(QStringLiteral("name"), QStringLiteral("Unrelated.Smoke"));
        t.insert(QStringLiteral("passed"), 1.0);
        t.insert(QStringLiteral("skipped"), 0.0);
        t.insert(QStringLiteral("failed"), 0.0);
        tests.append(t);
        o->insert(QStringLiteral("tests"), tests);
    }));
}

TEST(GpuExportProof, AGateRefreshDroppedDuringACompareIsRedoneWhenTheCompareEnds)
{
    /* adversary 14b07074 A5: the panel's first refresh is still probing when Compare starts; its result is dropped. */
    ScopedSettings settings;
    ScopedEnvVar sleeper("MLVAPP_TEST_BATCH_SLEEPER", QByteArrayLiteral("proof_ok"));
    ScopedUnsetEnvVar unsetExport("MLVAPP_GPU_EXPORT_BACKEND");
    ScopedUnsetEnvVar unsetRecon("MLVAPP_GPU_RECON_BACKEND");
    QTemporaryDir store;
    QTemporaryDir scratchParent;
    QTemporaryDir outDir;
    ASSERT_TRUE(store.isValid() && scratchParent.isValid() && outDir.isValid());
    BatchManager m(store.path());
    m.setGpuIdentityForTest(identity());
    m.setDevProofRecordedForTest(true);
    m.setGpuProofScratchParentForTest(scratchParent.path());
    QString error;
    ASSERT_TRUE(m.loadQueue(&error));
    ASSERT_TRUE(m.addJob(cdngTestJob(QStringLiteral("a5"), outDir.path()), 2, &error, false));
    ASSERT_TRUE(!m.cachedGpuGateSnapshot().ready);

    m.refreshGpuGateAsync(false);
    ASSERT_TRUE(m.verifyGpuExport(QStringLiteral("a5"), &error));
    m.refreshGpuGateAsync(false); /* the panel's queueChanged refresh while the compare runs */
    ASSERT_TRUE(waitUntil([&]() { return !m.gpuVerificationRunning(); }));
    ASSERT_TRUE(m.lastGpuCompareStatus().startsWith(QStringLiteral("GPU and CPU exports identical")));
    ASSERT_TRUE(waitUntil([&]() { return m.cachedGpuGateSnapshot().ready; }, 5000));
    const BatchManager::GpuGateSnapshot snap = m.cachedGpuGateSnapshot();
    ASSERT_TRUE(snap.allowed);
    ASSERT_EQ(identity().gpuUuid.toStdString(), snap.pinnedGpuUuid.toStdString());
}

TEST(GpuExportProof, ANonPeDllIsNotAUsableBackendAndZeroGpuFramesSetsAQueueFallbackReason)
{
    /* adversary 14b07074 A6: MLVAPP_GPU_EXPORT_DLL names a file holding the ASCII bytes 'not a PE'. */
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    auto usableWith = [&](const QByteArray &bytes, QString *why) {
        const QString path = QDir(dir.path()).filePath(QStringLiteral("igpu_recon_cuda.dll"));
        writeFile(path, bytes);
        GpuExportIdentity id = identity();
        id.reconDllPath = path;
        id.reconDllSha256 = gpu_export_proof::fileSha256(path);
        return id.backendUsable(why);
    };
    QString why;
    ASSERT_TRUE(usableWith(fakePeImage(QByteArray("backend")), &why));
#ifdef Q_OS_WIN
    ASSERT_TRUE(!usableWith(QByteArray("not a PE"), &why));
    ASSERT_TRUE(why.contains(QStringLiteral("not a Windows DLL")));
    QByteArray mzOnly = headerOnlyPe();
    mzOnly[0x40] = 'X'; /* "MZ" but no "PE\0\0" at e_lfanew */
    ASSERT_TRUE(!usableWith(mzOnly, &why));
    QByteArray pastEnd = headerOnlyPe();
    pastEnd[0x3C] = static_cast<char>(0xF0); /* e_lfanew past the end of the file */
    ASSERT_TRUE(!usableWith(pastEnd, &why));
    ASSERT_TRUE(!usableWith(QByteArray("MZ"), &why));
    /* adversary ad126a4c A5: the right signatures and nothing else; Windows cannot map it, so it is no backend. */
    ASSERT_TRUE(!usableWith(headerOnlyPe(), &why));
    ASSERT_TRUE(why.contains(QStringLiteral("not a Windows DLL")));
#endif

    /* The queue side: a GPU job whose child reconstructed no frame on the GPU says so and why. */
    QueuedJob q;
    q.job = cdngTestJob(QStringLiteral("a6"), dir.path());
    q.gpuExport = true;
    ASSERT_TRUE(BatchJobStore::applyEvent(&q, gpuEvent(0, 2, QStringLiteral("a6"))));
    ASSERT_TRUE(!q.gpuFallbackReason.isEmpty());
    ASSERT_TRUE(q.gpuFallbackReason.contains(QStringLiteral("a6")));
    ASSERT_TRUE(q.message.contains(QStringLiteral("CPU")));

    QueuedJob earlier;
    earlier.job = q.job;
    earlier.gpuExport = true;
    earlier.gpuFallbackReason = QStringLiteral("the pinned DLL changed");
    BatchJobStore::applyEvent(&earlier, gpuEvent(0, 2, QStringLiteral("a6")));
    ASSERT_EQ(std::string("the pinned DLL changed"), earlier.gpuFallbackReason.toStdString());

    QueuedJob onGpu;
    onGpu.job = q.job;
    onGpu.gpuExport = true;
    BatchJobStore::applyEvent(&onGpu, gpuEvent(2, 2, QStringLiteral("a6")));
    ASSERT_TRUE(onGpu.gpuFallbackReason.isEmpty());

    QueuedJob cpuJob;
    cpuJob.job = q.job;
    BatchJobStore::applyEvent(&cpuJob, gpuEvent(0, 2, QStringLiteral("a6")));
    ASSERT_TRUE(cpuJob.gpuFallbackReason.isEmpty());
}

namespace {

/* adversary 14b07074 A1 (HUB RULING 20261214T2113Z): the clip bytes come from the committed fixture only. */
QString fixtureClipPath()
{
    return repo_file_path(QStringLiteral("tests/fixtures/clips/tiny_dual_iso.mlv"));
}

/* A copy of the fixture in dir under the fixture's own file name. */
QString copyFixtureClip(const QString &dir)
{
    const QString to = QDir(dir).filePath(QFileInfo(fixtureClipPath()).fileName());
    QFile::copy(fixtureClipPath(), to);
    return to;
}

/* The spanned chunk the MLV reader opens next to a clip: its name with the last two characters replaced by the
 * two-digit chunk number (video_mlv.c load_all_chunks), i.e. completeBaseName + "." + the suffix's first letter + "00". */
QString spannedChunkPath(const QString &clip, int n)
{
    const QFileInfo fi(clip);
    return QDir(fi.absolutePath()).filePath(QStringLiteral("%1.%2%3").arg(fi.completeBaseName(), fi.suffix().left(1))
                                                .arg(n, 2, 10, QLatin1Char('0')));
}

/* Change one byte in the middle of the file, keeping its size and its modification time. */
void flipByteKeepingSizeAndTime(const QString &path)
{
    const QDateTime mtime = QFileInfo(path).lastModified();
    QByteArray bytes = readAllBytes(path);
    if( bytes.isEmpty() ) return;
    bytes[bytes.size() / 2] = static_cast<char>(bytes.at(bytes.size() / 2) ^ 0x5A);
    QFile f(path);
    if( !f.open(QIODevice::ReadWrite) ) return;
    f.write(bytes);
    f.flush();
    f.setFileTime(mtime, QFileDevice::FileModificationTime);
    f.close();
}

/* One compare of a one-clip CDNG job: setup edits the job, changeAfterCpu runs when the CPU stage reports done, and the
 * GPU stage's first DNG gets one different byte (so an input change not caught reads as a DELTA). Returns the final
 * status. */
QString compareWithInputChange(const QString &id, const std::function<void(BatchJob *)> &setup,
                               const std::function<void()> &changeAfterCpu)
{
    ScopedEnvVar sleeper("MLVAPP_TEST_BATCH_SLEEPER", QByteArrayLiteral("proof_ok"));
    ScopedUnsetEnvVar unsetExport("MLVAPP_GPU_EXPORT_BACKEND");
    ScopedUnsetEnvVar unsetRecon("MLVAPP_GPU_RECON_BACKEND");
    QTemporaryDir store;
    QTemporaryDir scratchParent;
    QTemporaryDir outDir;
    if( !store.isValid() || !scratchParent.isValid() || !outDir.isValid() ) return QStringLiteral("no temp dirs");
    BatchManager m(store.path());
    m.setGpuIdentityForTest(identity());
    m.setDevProofRecordedForTest(true);
    m.setGpuProofScratchParentForTest(scratchParent.path());
    QString error;
    if( !m.loadQueue(&error) ) return QStringLiteral("loadQueue: ") + error;
    BatchJob job = cdngTestJob(id, outDir.path());
    setup(&job);
    if( !m.addJob(job, 2, &error, false) ) return QStringLiteral("addJob: ") + error;
    QMetaObject::Connection c = QObject::connect(&m.pool(), &BatchWorkerPool::jobEvent,
        [&](const QString &jid, const QJsonObject &ev) {
            const QString kind = ev.value(QStringLiteral("event")).toString();
            if( jid == QLatin1String(BatchManager::kProofCpuId) && kind == QStringLiteral("done") ) changeAfterCpu();
            if( jid == QLatin1String(BatchManager::kProofGpuId) && kind == QStringLiteral("done") )
            {
                const QString f = gpuStageOutputFile(scratchParent.path(), id, QStringLiteral("%1_000001.dng").arg(id));
                QByteArray bytes = readAllBytes(f);
                if( !bytes.isEmpty() ) { bytes[3] = static_cast<char>(bytes.at(3) ^ 0x10); writeFile(f, bytes); }
            }
        });
    QString lastStatus;
    QMetaObject::Connection cs = QObject::connect(&m, &BatchManager::gpuProofStatus, [&](const QString &s) { lastStatus = s; });
    if( !m.verifyGpuExport(id, &error) ) lastStatus = QStringLiteral("verifyGpuExport: ") + error;
    else waitUntil([&]() { return !m.gpuVerificationRunning(); }, 30000);
    QObject::disconnect(c);
    QObject::disconnect(cs);
    return lastStatus;
}

bool inconclusiveOnInputChange(const QString &status)
{
    return status.startsWith(QStringLiteral("Compare inconclusive: ")) && status.contains(QStringLiteral("export input"))
        && !status.contains(QStringLiteral("DELTA"));
}

} // namespace

TEST(GpuExportProof, ExportInputFingerprintCoversChunksContentDarkFrameDefaultReceiptAndChildWorkingDir)
{
    /* adversary 14b07074 A1: inputs the export reads, changed after the CPU stage, make the compare inconclusive. */
    ScopedSettings settings;
    ASSERT_TRUE(QFileInfo::exists(fixtureClipPath()));

    /* (1) a spanned chunk replaced with a same-size chunk of different bytes */
    {
        QTemporaryDir inputs;
        ASSERT_TRUE(inputs.isValid());
        const QString clip = copyFixtureClip(inputs.path());
        const QString chunk = spannedChunkPath(clip, 0);
        writeFile(chunk, QByteArray(4096, 'a'));
        const QString status = compareWithInputChange(QStringLiteral("a1chunk"),
            [&](BatchJob *job) { job->clips[0].path = clip; },
            [&]() { flipByteKeepingSizeAndTime(chunk); });
        ASSERT_TRUE(inconclusiveOnInputChange(status));
    }
    /* (2) the clip edited in place, its size and modification time restored */
    {
        QTemporaryDir inputs;
        ASSERT_TRUE(inputs.isValid());
        const QString clip = copyFixtureClip(inputs.path());
        const QString status = compareWithInputChange(QStringLiteral("a1clip"),
            [&](BatchJob *job) { job->clips[0].path = clip; },
            [&]() { flipByteKeepingSizeAndTime(clip); });
        ASSERT_TRUE(inconclusiveOnInputChange(status));
    }
    /* (3) the external dark frame a receipt names, swapped at the same path */
    {
        QTemporaryDir inputs;
        ASSERT_TRUE(inputs.isValid());
        const QString clip = copyFixtureClip(inputs.path());
        const QFileInfo fixture(fixtureClipPath());
        const QString dark = QDir(inputs.path()).filePath(fixture.completeBaseName() + QStringLiteral("_dark.") + fixture.suffix());
        ASSERT_TRUE(QFile::copy(fixtureClipPath(), dark));
        const QString receipt = QDir(inputs.path()).filePath(QStringLiteral("dark.marxml"));
        writeFile(receipt, QStringLiteral("<receipt version=\"1\"><darkFrameFileName>%1</darkFrameFileName></receipt>")
                               .arg(dark).toUtf8());
        const QString status = compareWithInputChange(QStringLiteral("a1dark"),
            [&](BatchJob *job) { job->clips[0].path = clip; job->clips[0].receiptPath = receipt; },
            [&]() { flipByteKeepingSizeAndTime(dark); });
        ASSERT_TRUE(inconclusiveOnInputChange(status));
    }
    /* (4) the enabled GUI default receipt, for a job whose job and clip receipts are empty */
    {
        QTemporaryDir inputs;
        ASSERT_TRUE(inputs.isValid());
        const QString clip = copyFixtureClip(inputs.path());
        const QString defaultReceipt = QDir(inputs.path()).filePath(QStringLiteral("default.marxml"));
        writeFile(defaultReceipt, QByteArray("<receipt>UniqueCameraModel: Camera A</receipt>"));
        {
            std::unique_ptr<QSettings> set = automation_settings::openAppSettings();
            set->setValue(QStringLiteral("defaultReceiptEnabled"), true);
            set->setValue(QStringLiteral("defaultReceiptFileName"), defaultReceipt);
            set->sync();
        }
        const QString status = compareWithInputChange(QStringLiteral("a1default"),
            [&](BatchJob *job) { job->clips[0].path = clip; },
            [&]() { writeFile(defaultReceipt, QByteArray("<receipt>UniqueCameraModel: Camera B</receipt>")); });
        {
            std::unique_ptr<QSettings> set = automation_settings::openAppSettings();
            set->remove(QStringLiteral("defaultReceiptEnabled"));
            set->remove(QStringLiteral("defaultReceiptFileName"));
        }
        ASSERT_TRUE(inconclusiveOnInputChange(status));
    }
    /* (5) a relative receipt is the one in the child's working directory (the program's folder), not the parent's CWD */
    {
        QTemporaryDir inputs;
        QTemporaryDir parentCwd;
        ASSERT_TRUE(inputs.isValid() && parentCwd.isValid());
        const QString clip = copyFixtureClip(inputs.path());
        const QString name = QStringLiteral("a1-relative-%1.marxml").arg(QUuid::createUuid().toString(QUuid::WithoutBraces));
        const QString childDir = QFileInfo(QCoreApplication::applicationFilePath()).absolutePath();
        const QString inChildDir = QDir(childDir).filePath(name);
        writeFile(inChildDir, QByteArray("<receipt>UniqueCameraModel: Camera A</receipt>"));
        writeFile(QDir(parentCwd.path()).filePath(name), QByteArray("<receipt>decoy</receipt>"));
        const QString savedCwd = QDir::currentPath();
        QDir::setCurrent(parentCwd.path());
        const QString status = compareWithInputChange(QStringLiteral("a1relative"),
            [&](BatchJob *job) { job->clips[0].path = clip; job->clips[0].receiptPath = name; },
            [&]() { writeFile(inChildDir, QByteArray("<receipt>UniqueCameraModel: Camera B</receipt>")); });
        QDir::setCurrent(savedCwd);
        QFile::remove(inChildDir);
        ASSERT_TRUE(inconclusiveOnInputChange(status));
    }
    /* Control: nothing changes -> the GPU byte flip is a DELTA, so the rows above are not inconclusive by accident. */
    {
        QTemporaryDir inputs;
        ASSERT_TRUE(inputs.isValid());
        const QString clip = copyFixtureClip(inputs.path());
        writeFile(spannedChunkPath(clip, 0), QByteArray(4096, 'a'));
        const QString status = compareWithInputChange(QStringLiteral("a1control"),
            [&](BatchJob *job) { job->clips[0].path = clip; }, []() {});
        ASSERT_TRUE(status.startsWith(QStringLiteral("DELTA: ")));
    }
}

TEST(GpuExportProof, ExportInputFingerprintCoversTheMappIndexAndTheLastDarkFrameTag)
{
    /* adversary ad126a4c A1: the clip's .MAPP index (video_mlv.c load_mapp: its name up to the last '.' + ".MAPP"), which a
     * full open reads instead of walking the clip, changed after the CPU stage. */
    ScopedSettings settings;
    {
        QTemporaryDir inputs;
        ASSERT_TRUE(inputs.isValid());
        const QString clip = copyFixtureClip(inputs.path());
        const QString mapp = QDir(inputs.path()).filePath(QFileInfo(clip).completeBaseName() + QStringLiteral(".MAPP"));
        writeFile(mapp, QByteArray(256, 'm'));
        const QString status = compareWithInputChange(QStringLiteral("a1mapp"),
            [&](BatchJob *job) { job->clips[0].path = clip; },
            [&]() { flipByteKeepingSizeAndTime(mapp); });
        ASSERT_TRUE(inconclusiveOnInputChange(status));
    }
    /* adversary ad126a4c A2: a receipt with two darkFrameFileName tags; the loader keeps the last one. */
    {
        QTemporaryDir inputs;
        ASSERT_TRUE(inputs.isValid());
        const QString clip = copyFixtureClip(inputs.path());
        const QFileInfo fixture(fixtureClipPath());
        const QString decoy = QDir(inputs.path()).filePath(fixture.completeBaseName() + QStringLiteral("_decoy.") + fixture.suffix());
        const QString actual = QDir(inputs.path()).filePath(fixture.completeBaseName() + QStringLiteral("_actual.") + fixture.suffix());
        ASSERT_TRUE(QFile::copy(fixtureClipPath(), decoy));
        ASSERT_TRUE(QFile::copy(fixtureClipPath(), actual));
        const QString receipt = QDir(inputs.path()).filePath(QStringLiteral("two-darks.marxml"));
        writeFile(receipt, QStringLiteral("<receipt version=\"1\"><darkFrameFileName>%1</darkFrameFileName>"
                                          "<darkFrameFileName>%2</darkFrameFileName></receipt>").arg(decoy, actual).toUtf8());
        const QString status = compareWithInputChange(QStringLiteral("a1twodarks"),
            [&](BatchJob *job) { job->clips[0].path = clip; job->clips[0].receiptPath = receipt; },
            [&]() { flipByteKeepingSizeAndTime(actual); });
        ASSERT_TRUE(inconclusiveOnInputChange(status));
    }
}

TEST(GpuExportProof, AReportWhoseTextVanishesBeforeTheJsonIsPublishedIsNotSaved)
{
    /* adversary ad126a4c A8: another process moves the published .txt away before the .json is published. */
    QTemporaryDir store;
    QTemporaryDir elsewhere;
    ASSERT_TRUE(store.isValid() && elsewhere.isValid());
    GpuExportProof p = passingProof();
    p.mismatchedCount = 1;
    p.mismatched << QStringLiteral("M16-1327/M16-1327_000001.dng");
    QString error;
    QString jsonPath;
    const QString saved = BatchManager::saveCompareReport(store.path(), p, &error, QStringLiteral("20261214T230000000Z"), false,
        [&](const QString &txt, const QString &json) {
            jsonPath = json;
            QFile::rename(txt, QDir(elsewhere.path()).filePath(QStringLiteral("moved.txt")));
        });
    ASSERT_TRUE(saved.isEmpty());
    ASSERT_TRUE(!error.isEmpty());
    ASSERT_TRUE(!QFileInfo::exists(jsonPath));
}

TEST(GpuExportProof, TheGateSnapshotIsRefreshedAfterEveryCompare)
{
    /* adversary ad126a4c A6: an allowed refresh finished, then the CUDA DLL is removed and Compare runs; no other refresh
     * event happens. The compare finds the backend unusable; the cached snapshot must not stay "allowed". */
    ScopedSettings settings;
    ScopedEnvVar sleeper("MLVAPP_TEST_BATCH_SLEEPER", QByteArrayLiteral("proof_ok"));
    ScopedUnsetEnvVar unsetCvd("CUDA_VISIBLE_DEVICES");
    ScopedUnsetEnvVar unsetOrder("CUDA_DEVICE_ORDER");
    ScopedUnsetEnvVar unsetExport("MLVAPP_GPU_EXPORT_BACKEND");
    ScopedUnsetEnvVar unsetRecon("MLVAPP_GPU_RECON_BACKEND");
    QTemporaryDir dllDir;
    QTemporaryDir store;
    QTemporaryDir scratchParent;
    QTemporaryDir outDir;
    ASSERT_TRUE(dllDir.isValid() && store.isValid() && scratchParent.isValid() && outDir.isValid());
    const QString dllPath = QDir(dllDir.path()).filePath(QStringLiteral("igpu_recon_cuda.dll"));
    writeFile(dllPath, fakePeImage(QByteArray("a6")));
    ScopedEnvVar dllOverride("MLVAPP_GPU_EXPORT_DLL", dllPath.toUtf8());

    BatchManager m(store.path());
    m.setDevProofRecordedForTest(true);
    m.setGpuHardwareProbeForTest(QStringLiteral("NVIDIA GeForce RTX 4090"), QStringLiteral("566.36"),
                                 QStringLiteral("GPU-11111111-2222-3333-4444-555555555555"));
    m.setGpuProofScratchParentForTest(scratchParent.path());
    QString error;
    ASSERT_TRUE(m.loadQueue(&error));
    ASSERT_TRUE(m.addJob(cdngTestJob(QStringLiteral("a6gate"), outDir.path()), 2, &error, false));
    m.refreshGpuGateAsync(false);
    ASSERT_TRUE(waitUntil([&]() { return m.cachedGpuGateSnapshot().ready; }));
    ASSERT_TRUE(m.cachedGpuGateSnapshot().allowed);

    ASSERT_TRUE(QFile::remove(dllPath));
    ASSERT_TRUE(m.verifyGpuExport(QStringLiteral("a6gate"), &error));
    ASSERT_TRUE(waitUntil([&]() { return !m.gpuVerificationRunning(); }));
    ASSERT_TRUE(m.lastGpuCompareStatus().startsWith(QStringLiteral("Compare inconclusive: ")));
    ASSERT_TRUE(waitUntil([&]() {
        const BatchManager::GpuGateSnapshot s = m.cachedGpuGateSnapshot();
        return s.ready && !s.allowed;
    }, 5000));
    ASSERT_TRUE(m.cachedGpuGateSnapshot().reason.contains(QStringLiteral("not found")));
}

TEST(GpuExportProof, AJobWithClipsOnTheGpuAndOneOnTheCpuSaysItRanPartlyOnTheCpu)
{
    /* adversary ad126a4c A7: clip A reconstructed no frame on the GPU, clip B did, in either order. */
    ScopedSettings settings;
    for( int order = 0; order < 2; ++order )
    {
        QTemporaryDir store;
        QTemporaryDir outDir;
        ASSERT_TRUE(store.isValid() && outDir.isValid());
        BatchManager m(store.path());
        m.setGpuIdentityForTest(identity());
        m.setDevProofRecordedForTest(true);
        QString error;
        ASSERT_TRUE(m.loadQueue(&error));
        const QString id = QStringLiteral("a7-%1").arg(order);
        ASSERT_TRUE(m.addJob(cdngTestJob(id, outDir.path()), 2, &error, true));
        const QJsonObject zero = gpuEvent(0, 1, QStringLiteral("A"));
        const QJsonObject onGpu = gpuEvent(1, 1, QStringLiteral("B"));
        emit m.pool().jobEvent(id, order == 0 ? zero : onGpu);
        emit m.pool().jobEvent(id, order == 0 ? onGpu : zero);
        emit m.pool().jobFinished(id, 0, false);
        const QueuedJob *q = findQueuedJob(m, id);
        ASSERT_TRUE(q != nullptr);
        ASSERT_TRUE(!q->message.startsWith(QStringLiteral("Ran on CPU")));
        ASSERT_TRUE(q->message.contains(QStringLiteral("partly")));
        ASSERT_TRUE(q->message.contains(QStringLiteral("clip A")));
    }
    /* Every clip without GPU frames: the whole job ran on the CPU, and says so. */
    {
        QTemporaryDir store;
        QTemporaryDir outDir;
        ASSERT_TRUE(store.isValid() && outDir.isValid());
        BatchManager m(store.path());
        m.setGpuIdentityForTest(identity());
        m.setDevProofRecordedForTest(true);
        QString error;
        ASSERT_TRUE(m.loadQueue(&error));
        ASSERT_TRUE(m.addJob(cdngTestJob(QStringLiteral("a7-all"), outDir.path()), 2, &error, true));
        emit m.pool().jobEvent(QStringLiteral("a7-all"), gpuEvent(0, 1, QStringLiteral("A")));
        emit m.pool().jobFinished(QStringLiteral("a7-all"), 0, false);
        const QueuedJob *q = findQueuedJob(m, QStringLiteral("a7-all"));
        ASSERT_TRUE(q != nullptr);
        ASSERT_TRUE(q->message.startsWith(QStringLiteral("Ran on CPU")));
    }
    /* adversary ad126a4c A12 (advisory): a fractional or non-numeric gpuFrames is not "zero GPU frames". */
    QueuedJob frac;
    frac.gpuExport = true;
    QJsonObject half = gpuEvent(0, 1, QStringLiteral("A"));
    half.insert(QStringLiteral("gpuFrames"), 0.5);
    BatchJobStore::applyEvent(&frac, half);
    ASSERT_TRUE(frac.gpuFallbackReason.isEmpty());
    /* ad126a4c A12 sibling (BatchManager::onJobEvent): a fractional gpuFrames is no evidence that a clip ran on the GPU
     * either, so it never turns "Ran on CPU" into "partly". */
    {
        QTemporaryDir store;
        QTemporaryDir outDir;
        ASSERT_TRUE(store.isValid() && outDir.isValid());
        BatchManager m(store.path());
        m.setGpuIdentityForTest(identity());
        m.setDevProofRecordedForTest(true);
        QString error;
        ASSERT_TRUE(m.loadQueue(&error));
        ASSERT_TRUE(m.addJob(cdngTestJob(QStringLiteral("a12-frac"), outDir.path()), 2, &error, true));
        QJsonObject fracB = gpuEvent(0, 1, QStringLiteral("B"));
        fracB.insert(QStringLiteral("gpuFrames"), 1.5);
        emit m.pool().jobEvent(QStringLiteral("a12-frac"), gpuEvent(0, 1, QStringLiteral("A")));
        emit m.pool().jobEvent(QStringLiteral("a12-frac"), fracB);
        emit m.pool().jobFinished(QStringLiteral("a12-frac"), 0, false);
        const QueuedJob *q = findQueuedJob(m, QStringLiteral("a12-frac"));
        ASSERT_TRUE(q != nullptr);
        ASSERT_TRUE(q->message.startsWith(QStringLiteral("Ran on CPU")));
    }
}

/* A file the test puts in the child export's working directory (the program's folder, BatchWorkerPool), removed after. */
struct ScopedProgramDirFile
{
    QString path;
    explicit ScopedProgramDirFile(const QString &name) : path(QDir(QCoreApplication::applicationDirPath()).filePath(name)) {}
    ~ScopedProgramDirFile() { QFile::remove(path); }
};

TEST(GpuExportProof, ExportInputFingerprintCoversThePixelMapsInTheChildWorkingDirectory)
{
    /* ad126a4c A1 sibling (pixelproc.c load_pixel_map): the child opens "<camera id>_<w>x<h>.fpm" (focus) and ".bpm" (bad
     * pixel) maps by a bare name, so from its working directory. A map edited, or one that appears, between the stages is
     * an export input change. */
    ScopedSettings settings;
    {
        ScopedProgramDirFile fpm(QStringLiteral("c0ffee01_16x16.fpm"));
        writeFile(fpm.path, QByteArray("0 0\n1 1\n2 2\n3 3\n"));
        const QString status = compareWithInputChange(QStringLiteral("a1fpm"), [](BatchJob *) {},
                                                      [&]() { flipByteKeepingSizeAndTime(fpm.path); });
        ASSERT_TRUE(inconclusiveOnInputChange(status));
    }
    {
        ScopedProgramDirFile bpm(QStringLiteral("c0ffee02_16x16.bpm"));
        QFile::remove(bpm.path);
        const QString status = compareWithInputChange(QStringLiteral("a1bpm"), [](BatchJob *) {},
                                                      [&]() { writeFile(bpm.path, QByteArray("5 5\n")); });
        ASSERT_TRUE(inconclusiveOnInputChange(status));
    }
}

TEST(GpuExportProof, APartialComparisonNeverPasses)
{
    /* adversary ad126a4c A10: a comparison cut short is not a pass, in passed() and in the json's "passed". */
    GpuExportProof p = passingProof();
    ASSERT_TRUE(p.passed());
    p.partial = true;
    p.partialReason = QStringLiteral("the compare was cancelled after 3 file(s) were compared");
    QString why;
    ASSERT_TRUE(!p.passed(&why));
    ASSERT_TRUE(why.contains(QStringLiteral("cancelled after 3")));
    ASSERT_TRUE(!p.toJson().value(QStringLiteral("passed")).toBool(true));
}

/* Exact oracle for "this double is one whole number strictly inside (-2^53, 2^53)", in integer arithmetic only: frexp and
 * ldexp are exact, so d = m * 2^e with m a whole number below 2^53 in magnitude. */
bool oracleExactInteger(double d, qint64 *out)
{
    if( !std::isfinite(d) ) return false;
    if( d == 0.0 ) { *out = 0; return true; }
    int e2 = 0;
    const double frac = std::frexp(d, &e2);
    const qint64 m = static_cast<qint64>(std::ldexp(frac, 53)); /* exact: 2^52 <= |m| < 2^53 */
    const int e = e2 - 53;                                     /* d == m * 2^e exactly */
    if( e > 0 ) return false;                                  /* |d| >= 2^53 */
    if( e == 0 ) { *out = m; return true; }
    if( -e > 62 ) return false;                                /* |d| < 1 and not 0 */
    const qint64 div = qint64(1) << (-e);
    if( m % div != 0 ) return false;
    *out = m / div;
    return true;
}

TEST(GpuExportProof, ExactJsonIntegerMatchesAnExactOracleOnGeneratedNumbers)
{
    /* adversary 14b07074 A9 and ad126a4c A12: every count read from a report or child telemetry (readExactInt64,
     * BatchJobStore::telemetryCount) goes through gpu_export_proof::exactJsonInteger. Generated: whole numbers and
     * eighths around 0, every double from 2^53 - 80 to 2^53 + 80 and their negatives, nextafter steps across 0.5, 1,
     * 2^52 and 2^53, large values, infinities and NaN. */
    std::vector<double> values;
    for( int k = -300; k <= 300; ++k )
        for( int j = 0; j < 8; ++j ) values.push_back(k + j / 8.0);
    const qint64 two53 = qint64(1) << 53;
    for( qint64 k = two53 - 80; k <= two53 + 80; ++k )
    {
        values.push_back(static_cast<double>(k));
        values.push_back(-static_cast<double>(k));
    }
    for( double anchor : {0.5, 1.0, 4503599627370496.0, 9007199254740992.0} )
        for( double sign : {1.0, -1.0} )
        {
            double up = sign * anchor;
            double down = sign * anchor;
            for( int s = 0; s < 40; ++s )
            {
                values.push_back(up);
                values.push_back(down);
                up = std::nextafter(up, std::numeric_limits<double>::infinity());
                down = std::nextafter(down, -std::numeric_limits<double>::infinity());
            }
        }
    for( double v : {1e15, 1e16, 1e300, -1e300, 4.9e-324, -4.9e-324, std::numeric_limits<double>::infinity(),
                     -std::numeric_limits<double>::infinity(), std::numeric_limits<double>::quiet_NaN()} )
        values.push_back(v);

    int checked = 0;
    for( double d : values )
    {
        qint64 want = 0;
        const bool wantOk = oracleExactInteger(d, &want);
        qint64 got = -12345;
        const bool gotOk = gpu_export_proof::exactJsonInteger(QJsonValue(d), &got);
        ASSERT_EQ(wantOk, gotOk);
        if( wantOk ) ASSERT_EQ(want, got);
        ASSERT_EQ(BatchJobStore::telemetryCount(QJsonValue(d)), wantOk && want >= 0 ? want : qint64(-1));
        ++checked;
    }
    ASSERT_TRUE(checked > 5000);
    /* The boundary itself: +-2^53 is refused (2^53 + 1 reads back as 2^53), the largest whole double below it is taken. */
    qint64 out = 0;
    ASSERT_TRUE(!gpu_export_proof::exactJsonInteger(QJsonValue(9007199254740992.0), &out));
    ASSERT_TRUE(!gpu_export_proof::exactJsonInteger(QJsonValue(-9007199254740992.0), &out));
    ASSERT_TRUE(gpu_export_proof::exactJsonInteger(QJsonValue(9007199254740991.0), &out));
    ASSERT_EQ(out, two53 - 1);
    /* Not a number at all. */
    for( const QJsonValue &v : {QJsonValue(QStringLiteral("5")), QJsonValue(true), QJsonValue(), QJsonValue(QJsonArray{1})} )
    {
        ASSERT_TRUE(!gpu_export_proof::exactJsonInteger(v, &out));
        ASSERT_EQ(BatchJobStore::telemetryCount(v), qint64(-1));
    }
}

TEST(GpuExportProof, AReportWhoseTextIsReplacedBeforeTheJsonIsPublishedIsNotSaved)
{
    /* ad126a4c A8 class: the published .txt is replaced by other bytes of the same length before the .json is published;
     * the pair is advertised only over the text this report wrote. */
    QTemporaryDir store;
    ASSERT_TRUE(store.isValid());
    GpuExportProof p = passingProof();
    p.mismatchedCount = 1;
    p.mismatched << QStringLiteral("M16-1327/M16-1327_000001.dng");
    QString error;
    QString jsonPath;
    const QString saved = BatchManager::saveCompareReport(store.path(), p, &error, QStringLiteral("20261215T010000000Z"), false,
        [&](const QString &txt, const QString &json) {
            jsonPath = json;
            const QByteArray original = readAllBytes(txt);
            QFile::remove(txt);
            writeFile(txt, QByteArray(original.size(), 'x'));
        });
    ASSERT_TRUE(saved.isEmpty());
    ASSERT_TRUE(!error.isEmpty());
    ASSERT_TRUE(!QFileInfo::exists(jsonPath));
}
