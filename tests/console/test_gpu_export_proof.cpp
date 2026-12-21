/* IN-APP-BATCH-GPU-EXPORT-GATE-1: the proof that unlocks GPU CDNG export in the batch queue.
 *
 *  - two identical DNG trees pass; one differing byte, or a file on one side only, fails;
 *  - symlinks / NTFS junctions / reparse points in cpuDir, gpuDir, or ANY ancestor of scratch/root are refused;
 *  - pre-existing siblings inside .mlvapp-gpu-proof are never deleted (only our own exclusive run dir is removed);
 *  - all three receipts per expected clip (CPU done, GPU done, GPU telemetry) are required with exact frame & DNG
 *    reconciliation, and receipt errors are preserved across compareTrees();
 *  - a proof is valid only for the exact 64-char SHA-256 + GPU UUID + GPU name + driver + CUDA_VISIBLE_DEVICES +
 *    CUDA_DEVICE_ORDER identity; verified GPU workers pin CUDA_VISIBLE_DEVICES=<gpuUuid> and MLVAPP_GPU_EXPORT_DLL;
 *  - malformed/incomplete JSON proofs, contradictory diagnostic arrays/counters, and overflowing sums are rejected;
 *  - compareTrees is promptly interruptible via cancelFlag;
 *  - save() failure in finishProof() keeps error visible and locks gate even when an older valid proof exists on disk;
 *  - BatchManager falls back to CPU with a clear reason when unverified or scope-invalidated;
 *  - BatchManager schedules at most 1 GPU job at a time (while non-GPU jobs can use other free slots);
 *  - cancelGpuVerification() latches across RunningCpu, settling, RunningGpu, and Comparing. */

#include "../common/minitest.h"

#include "../../platform/qt/AutomationSettings.h"
#include "../../platform/qt/BatchManager.h"
#include "../../platform/qt/BatchWorkerPool.h"
#include "../../platform/qt/FpmInstaller.h"   /* r7: fpmMapStateFingerprint */
#include "../../platform/qt/GpuExportProof.h"
#include "../../src/batch/BatchProgressJson.h"
#include "../../src/batch/BatchRunner.h"

#include <QCoreApplication>
#include <QDir>
#include <QDirIterator>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QJsonArray>
#include <QJsonObject>
#include <QProcess>
#include <QProcessEnvironment>
#include <QTemporaryDir>
#include <QThread>
#include <QTimer>

#include <atomic>
#include <cstdio>
#include <limits>
#include <string>
#include <thread>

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

GpuExportIdentity identity()
{
    GpuExportIdentity id;
    id.appSha256 = hex64('a');
    id.reconDllPath = QStringLiteral("C:/MLVApp/igpu_recon_cuda.dll");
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

TEST(GpuExportProof, ValidOnlyForExactIdentityIncludingUuidAndCudaDeviceOrder)
{
    const GpuExportProof p = passingProof();
    QString why;
    ASSERT_TRUE(p.validFor(identity(), &why));

    GpuExportIdentity newApp = identity();
    newApp.appSha256 = hex64('c');
    ASSERT_TRUE(!p.validFor(newApp, &why));
    ASSERT_TRUE(why.contains(QStringLiteral("updated")));

    GpuExportIdentity newDriver = identity();
    newDriver.driverVersion = QStringLiteral("572.16");
    ASSERT_TRUE(!p.validFor(newDriver, &why));
    ASSERT_TRUE(why.contains(QStringLiteral("driver")));

    GpuExportIdentity newGpu = identity();
    newGpu.gpuName = QStringLiteral("NVIDIA GeForce RTX 5090");
    ASSERT_TRUE(!p.validFor(newGpu, &why));
    ASSERT_TRUE(why.contains(QStringLiteral("GPU changed")));

    GpuExportIdentity newUuid = identity();
    newUuid.gpuUuid = QStringLiteral("GPU-99999999-2222-3333-4444-555555555555");
    ASSERT_TRUE(!p.validFor(newUuid, &why));
    ASSERT_TRUE(why.contains(QStringLiteral("GPU changed")));

    GpuExportIdentity newDll = identity();
    newDll.reconDllSha256 = hex64('d');
    ASSERT_TRUE(!p.validFor(newDll, &why));
    ASSERT_TRUE(why.contains(QStringLiteral("CUDA backend")));

    GpuExportIdentity newCvd = identity();
    newCvd.cudaVisibleDevices = QStringLiteral("1");
    ASSERT_TRUE(!p.validFor(newCvd, &why));
    ASSERT_TRUE(why.contains(QStringLiteral("CUDA_VISIBLE_DEVICES")));

    GpuExportIdentity newOrder = identity();
    newOrder.cudaDeviceOrder = QStringLiteral("PCI_BUS_ID");
    ASSERT_TRUE(!p.validFor(newOrder, &why));
    ASSERT_TRUE(why.contains(QStringLiteral("CUDA_DEVICE_ORDER")));

    GpuExportIdentity noGpu = identity();
    noGpu.gpuName.clear();
    ASSERT_TRUE(!p.validFor(noGpu, &why));

    GpuExportIdentity badUuid = identity();
    badUuid.gpuUuid = QStringLiteral("not-a-uuid");
    ASSERT_TRUE(!badUuid.complete());

    GpuExportIdentity shortSha = identity();
    shortSha.appSha256 = QStringLiteral("aa");
    ASSERT_TRUE(!shortSha.complete());
    ASSERT_TRUE(!p.validFor(shortSha, &why));

    GpuExportIdentity movedDll = identity();
    movedDll.reconDllPath = QStringLiteral("D:/elsewhere/igpu_recon_cuda.dll");
    ASSERT_TRUE(p.validFor(movedDll, &why));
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
    ASSERT_TRUE(back.validFor(identity()));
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

TEST(GpuExportProof, BatchManagerFallsBackToCpuWithClearReasonWhenProofMissingOrInvalidated)
{
    ScopedSettings settings;
    ScopedEnvVar sleeper("MLVAPP_TEST_BATCH_SLEEPER", QByteArrayLiteral("env_exit"));
    ScopedEnvVar shellGpu("MLVAPP_GPU_EXPORT", QByteArrayLiteral("1"));
    ScopedEnvVar shellTrusted("MLVAPP_GPU_EXPORT_TRUSTED", QByteArrayLiteral("1"));

    QTemporaryDir store;
    QTemporaryDir outDir;
    ASSERT_TRUE(store.isValid() && outDir.isValid());

    BatchManager m(store.path());
    m.setGpuIdentityForTest(identity());
    QString error;
    ASSERT_TRUE(m.loadQueue(&error));

    QHash<QString, QString> observedGpuEnv;
    QHash<QString, QString> runningMessage;
    QObject::connect(&m.pool(), &BatchWorkerPool::jobEvent, [&](const QString &id, const QJsonObject &ev) {
        if( ev.value(QStringLiteral("event")).toString() == QStringLiteral("test_env") )
            observedGpuEnv.insert(id, ev.value(QStringLiteral("gpuExport")).toString()
                                      + QStringLiteral("|")
                                      + ev.value(QStringLiteral("gpuTrusted")).toString());
    });
    QObject::connect(&m, &BatchManager::jobChanged, [&](const QString &id) {
        if( const QueuedJob *q = findQueuedJob(m, id) )
            if( q->state == QueuedJobState::Running && runningMessage.value(id).isEmpty() )
                runningMessage.insert(id, q->message);
    });

    ASSERT_TRUE(m.addJob(cdngTestJob(QStringLiteral("no_proof"), outDir.path()), 10, &error, true));
    m.startQueue();
    ASSERT_TRUE(waitUntil([&]() {
        const QueuedJob *q = findQueuedJob(m, QStringLiteral("no_proof"));
        return q && q->state == QueuedJobState::Done;
    }));
    ASSERT_EQ(std::string("|"), observedGpuEnv.value(QStringLiteral("no_proof")).toStdString());
    ASSERT_TRUE(runningMessage.value(QStringLiteral("no_proof")).contains(QStringLiteral("not verified")));
    ASSERT_TRUE(runningMessage.value(QStringLiteral("no_proof")).contains(QStringLiteral("CPU")));
    const QueuedJob *doneNoProof = findQueuedJob(m, QStringLiteral("no_proof"));
    ASSERT_TRUE(doneNoProof != nullptr);
    ASSERT_TRUE(doneNoProof->message.contains(QStringLiteral("Ran on CPU")));
    ASSERT_TRUE(doneNoProof->message.contains(QStringLiteral("not been verified")));

    ASSERT_TRUE(passingProof().save(m.gpuProofPath(), &error));
    ASSERT_TRUE(m.gpuExportAllowed());
    GpuExportIdentity updatedDriver = identity();
    updatedDriver.driverVersion = QStringLiteral("575.00");
    m.setGpuIdentityForTest(updatedDriver);
    ASSERT_TRUE(!m.gpuExportAllowed());

    ASSERT_TRUE(m.addJob(cdngTestJob(QStringLiteral("stale_driver"), outDir.path()), 10, &error, true));
    m.startQueue();
    ASSERT_TRUE(waitUntil([&]() {
        const QueuedJob *q = findQueuedJob(m, QStringLiteral("stale_driver"));
        return q && q->state == QueuedJobState::Done;
    }));
    ASSERT_EQ(std::string("|"), observedGpuEnv.value(QStringLiteral("stale_driver")).toStdString());
    ASSERT_TRUE(runningMessage.value(QStringLiteral("stale_driver")).contains(QStringLiteral("driver")));
    const QueuedJob *doneStale = findQueuedJob(m, QStringLiteral("stale_driver"));
    ASSERT_TRUE(doneStale != nullptr);
    ASSERT_TRUE(doneStale->message.contains(QStringLiteral("Ran on CPU")));
    ASSERT_TRUE(doneStale->message.contains(QStringLiteral("driver")));
}

TEST(GpuExportProof, ModifyingDllOrCudaEnvAfterVerificationInvalidatesProofOnNextLaunch)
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
    writeFile(dllPath, QByteArray("cuda-backend-v1"));
    ScopedEnvVar dllOverride("MLVAPP_GPU_EXPORT_DLL", dllPath.toUtf8());

    BatchManager m(store.path());
    m.setGpuHardwareProbeForTest(QStringLiteral("NVIDIA GeForce RTX 4090"), QStringLiteral("566.36"),
                                 QStringLiteral("GPU-11111111-2222-3333-4444-555555555555"));
    QString error;
    ASSERT_TRUE(m.loadQueue(&error));

    GpuExportProof proof = passingProof();
    proof.identity = m.gpuIdentity(true);
    ASSERT_TRUE(proof.identity.complete());
    ASSERT_TRUE(proof.save(m.gpuProofPath(), &error));
    ASSERT_TRUE(m.gpuExportAllowed());

    {
        ScopedEnvVar cvd1("CUDA_VISIBLE_DEVICES", QByteArrayLiteral("1"));
        QString why;
        ASSERT_TRUE(!m.gpuExportAllowed(&why));
        ASSERT_TRUE(why.contains(QStringLiteral("CUDA_VISIBLE_DEVICES")));
    }
    {
        ScopedEnvVar order("CUDA_DEVICE_ORDER", QByteArrayLiteral("PCI_BUS_ID"));
        QString why;
        ASSERT_TRUE(!m.gpuExportAllowed(&why));
        ASSERT_TRUE(why.contains(QStringLiteral("CUDA_DEVICE_ORDER")));
    }
    {
        ScopedEnvVar cvdBad("CUDA_VISIBLE_DEVICES", QByteArrayLiteral("-1"));
        QString why;
        ASSERT_TRUE(!m.gpuExportAllowed(&why));
    }
    ASSERT_TRUE(m.gpuExportAllowed());

    QHash<QString, QString> observedGpuEnv;
    QObject::connect(&m.pool(), &BatchWorkerPool::jobEvent, [&](const QString &id, const QJsonObject &ev) {
        if( ev.value(QStringLiteral("event")).toString() == QStringLiteral("test_env") )
            observedGpuEnv.insert(id, ev.value(QStringLiteral("gpuExport")).toString()
                                      + QStringLiteral("|")
                                      + ev.value(QStringLiteral("gpuTrusted")).toString());
    });

    /* Populate cached gate via a passive panel refresh FIRST, then swap the DLL on disk:
     * startQueue() must NOT reuse the stale panel snapshot — it must run a dedicated launch refresh
     * and fall back to CPU cleanly! */
    bool panelRefreshed = false;
    QMetaObject::Connection cPanel = QObject::connect(&m, &BatchManager::gpuProofChanged, [&]() { panelRefreshed = true; });
    m.refreshGpuGateAsync(false);
    ASSERT_TRUE(waitUntil([&]() { return panelRefreshed; }));
    QObject::disconnect(cPanel);
    ASSERT_TRUE(m.cachedGpuGateSnapshot().allowed);

    writeFile(dllPath, QByteArray("cuda-backend-v2-modified"));

    ASSERT_TRUE(m.addJob(cdngTestJob(QStringLiteral("after_dll_swap"), outDir.path()), 10, &error, true));
    m.startQueue();
    ASSERT_TRUE(waitUntil([&]() {
        const QueuedJob *q = findQueuedJob(m, QStringLiteral("after_dll_swap"));
        return q && q->state == QueuedJobState::Done;
    }));
    ASSERT_EQ(std::string("|"), observedGpuEnv.value(QStringLiteral("after_dll_swap")).toStdString());
    const QueuedJob *q = findQueuedJob(m, QStringLiteral("after_dll_swap"));
    ASSERT_TRUE(q != nullptr);
    ASSERT_TRUE(q->message.contains(QStringLiteral("Ran on CPU")));
    ASSERT_TRUE(q->message.contains(QStringLiteral("CUDA backend")));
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

/* PR1140-FPM-DIALOG-CANCEL-CLEANUP-1 r6 (adversary ce7a9123 A2, 9c383c74 A6): Verify GPU export renders the job's clips
 * as the queue does, so an open focus pixel map decision (the dispatch hold) holds it too: at its entry (refused, nothing
 * set up), at its CPU launch (a decision opened during the setup) and at its GPU launch (one opened during the CPU run).
 * A held launch ends the verification as a cancellation: no proof is recorded. Released, the same job verifies. */
TEST(GpuExportProof, AnOpenFpmDecisionHoldsGpuVerificationAtEntryAndAtEachLaunch)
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
    bool holding = true;
    m.setDispatchHold([&](auto &&...) { return holding; });

    /* 1) Entry: refused while held, nothing is set up. */
    error.clear();
    const bool startedWhileHeld = m.verifyGpuExport(QStringLiteral("j1"), &error);
    if( startedWhileHeld )
    {
        m.cancelGpuVerification();
        waitUntil([&]() { return !m.gpuVerificationRunning(); });
    }
    ASSERT_FALSE(startedWhileHeld);
    ASSERT_TRUE(error.contains(QStringLiteral("focus pixel map")));
    ASSERT_FALSE(m.gpuVerificationRunning());

    bool cpuStarted = false;
    bool gpuStarted = false;
    bool heldStatus = false;
    QMetaObject::Connection status = QObject::connect(&m, &BatchManager::gpuProofStatus, [&](const QString &s) {
        if( s.endsWith(QStringLiteral(": CPU run")) ) cpuStarted = true;
        if( s.endsWith(QStringLiteral(": GPU run")) ) gpuStarted = true;   /* not "re-checking ... before GPU run..." */
        if( s.contains(QStringLiteral("focus pixel map")) ) heldStatus = true;
    });

    /* 2) A decision opens during the setup (off the GUI thread): the CPU run never starts. */
    holding = false;
    ASSERT_TRUE(m.verifyGpuExport(QStringLiteral("j1"), &error));
    holding = true;
    ASSERT_TRUE(waitUntil([&]() { return !m.gpuVerificationRunning(); }));
    ASSERT_FALSE(cpuStarted);
    ASSERT_TRUE(heldStatus);
    ASSERT_FALSE(m.gpuExportAllowed());
    ASSERT_FALSE(QFileInfo::exists(m.gpuProofPath()));

    /* 3) A decision opens during the CPU run: the GPU run never starts. */
    holding = false;
    cpuStarted = gpuStarted = heldStatus = false;
    QMetaObject::Connection cpuDone = QObject::connect(&m.pool(), &BatchWorkerPool::jobEvent,
        [&](const QString &id, const QJsonObject &ev) {
            if( id == QLatin1String(BatchManager::kProofCpuId)
             && ev.value(QStringLiteral("event")).toString() == QStringLiteral("done") )
                holding = true;
        });
    ASSERT_TRUE(m.verifyGpuExport(QStringLiteral("j1"), &error));
    ASSERT_TRUE(waitUntil([&]() { return !m.gpuVerificationRunning(); }));
    QObject::disconnect(cpuDone);
    ASSERT_TRUE(cpuStarted);
    ASSERT_FALSE(gpuStarted);
    ASSERT_TRUE(heldStatus);
    ASSERT_FALSE(m.gpuExportAllowed());
    ASSERT_FALSE(QFileInfo::exists(m.gpuProofPath()));

    /* 4) Released: the same job verifies. */
    holding = false;
    cpuStarted = gpuStarted = heldStatus = false;
    ASSERT_TRUE(m.verifyGpuExport(QStringLiteral("j1"), &error));
    ASSERT_TRUE(waitUntil([&]() { return !m.gpuVerificationRunning(); }));
    QObject::disconnect(status);
    ASSERT_TRUE(cpuStarted);
    ASSERT_TRUE(gpuStarted);
    ASSERT_FALSE(heldStatus);
    ASSERT_TRUE(m.gpuExportAllowed());
}

/* PR1140-FPM-DIALOG-CANCEL-CLEANUP-1 r7 (adversary c918ce8b A3): the hold is looked at only at the two launches, so a
 * decision that opened, installed a map and closed inside one leg (or a manual install, or an update) went unseen and the
 * two renders were compared under two map states. The window now gives the manager the map state (a generation every map
 * writer changes); a change since the verification started cancels it at the CPU launch, at the GPU launch and before the
 * comparison: no proof is recorded and the previous passing proof survives untouched. */
TEST(GpuExportProof, R7AMapStateChangeInsideAVerificationCancelsItAndKeepsThePreviousProof)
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
    m.setDispatchHold([]() { return false; });   // no decision is open at any checkpoint
    unsigned long long generation = 7;
    m.setMapStateGeneration([&]() { return generation; });

    /* 0) A passing proof to keep. */
    ASSERT_TRUE(m.verifyGpuExport(QStringLiteral("j1"), &error));
    ASSERT_TRUE(waitUntil([&]() { return !m.gpuVerificationRunning(); }));
    ASSERT_TRUE(m.gpuExportAllowed());
    QFile proofFile(m.gpuProofPath());
    ASSERT_TRUE(proofFile.open(QIODevice::ReadOnly));
    QByteArray passingProof = proofFile.readAll();
    proofFile.close();
    ASSERT_FALSE(passingProof.isEmpty());

    bool cpuStarted = false;
    bool gpuStarted = false;
    bool changedStatus = false;
    QMetaObject::Connection status = QObject::connect(&m, &BatchManager::gpuProofStatus, [&](const QString &s) {
        if( s.endsWith(QStringLiteral(": CPU run")) ) cpuStarted = true;
        if( s.endsWith(QStringLiteral(": GPU run")) ) gpuStarted = true;
        if( s.contains(QStringLiteral("focus pixel map")) ) changedStatus = true;
    });
    auto proofKept = [&]() {
        QFile kept(m.gpuProofPath());
        if( !kept.open(QIODevice::ReadOnly) ) return false;
        return kept.readAll() == passingProof && m.gpuExportAllowed();
    };

    /* 1) The maps change during the setup: the CPU run never starts. */
    ASSERT_TRUE(m.verifyGpuExport(QStringLiteral("j1"), &error));
    ++generation;
    ASSERT_TRUE(waitUntil([&]() { return !m.gpuVerificationRunning(); }));
    ASSERT_FALSE(cpuStarted);
    ASSERT_TRUE(changedStatus);
    ASSERT_TRUE(proofKept());

    /* 2) and 3) The maps change when the CPU run, then the GPU run, reports done: no later leg or comparison runs. */
    for( const char *leg : { BatchManager::kProofCpuId, BatchManager::kProofGpuId } )
    {
        cpuStarted = gpuStarted = changedStatus = false;
        QMetaObject::Connection legDone = QObject::connect(&m.pool(), &BatchWorkerPool::jobEvent,
            [&](const QString &id, const QJsonObject &ev) {
                if( id == QLatin1String(leg) && ev.value(QStringLiteral("event")).toString() == QStringLiteral("done") )
                    ++generation;
            });
        ASSERT_TRUE(m.verifyGpuExport(QStringLiteral("j1"), &error));
        ASSERT_TRUE(waitUntil([&]() { return !m.gpuVerificationRunning(); }));
        QObject::disconnect(legDone);
        ASSERT_TRUE(cpuStarted);
        ASSERT_EQ(leg == BatchManager::kProofGpuId, gpuStarted);
        ASSERT_TRUE(changedStatus);
        ASSERT_TRUE(proofKept());
    }

    /* 4) Unchanged maps: the same job verifies again. */
    cpuStarted = gpuStarted = changedStatus = false;
    ASSERT_TRUE(m.verifyGpuExport(QStringLiteral("j1"), &error));
    ASSERT_TRUE(waitUntil([&]() { return !m.gpuVerificationRunning(); }));
    ASSERT_TRUE(cpuStarted);
    ASSERT_TRUE(gpuStarted);
    ASSERT_FALSE(changedStatus);
    ASSERT_TRUE(m.gpuExportAllowed());

    /* r7 fix iteration 1 (adversary a4af68d1 A2, A4): the outcome itself is not recorded under changed maps. */
    {
        QFile now(m.gpuProofPath());
        ASSERT_TRUE(now.open(QIODevice::ReadOnly));
        const QByteArray reproved = now.readAll();
        now.close();
        ASSERT_FALSE(reproved.isEmpty());
        passingProof = reproved;   /* the proof to keep from here on */
    }

    /* 5) A2: the maps change once the comparison has started (after the last launch checkpoint): its result, a pass
     * here, is not saved over the previous proof. */
    changedStatus = false;
    QMetaObject::Connection comparing = QObject::connect(&m, &BatchManager::gpuProofStatus, [&](const QString &s) {
        if( s.contains(QStringLiteral("comparing every file byte for byte")) ) ++generation;
    });
    ASSERT_TRUE(m.verifyGpuExport(QStringLiteral("j1"), &error));
    ASSERT_TRUE(waitUntil([&]() { return !m.gpuVerificationRunning(); }));
    QObject::disconnect(comparing);
    ASSERT_TRUE(changedStatus);
    ASSERT_TRUE(proofKept());

    /* 6) A4: the GPU child's receipt contradicts the run (no GPU frames) after the maps changed: the previous proof is
     * not revoked and the run is cancelled. r9: cancelled at that receipt, by the manager itself: the stub child sleeps
     * 120 s after it (test_main.cpp), so a run left to wait for the child would end long after the 15 s wait. */
    {
        ScopedEnvVar zeroGpu("MLVAPP_TEST_PROOF_ZERO_GPU", QByteArrayLiteral("1"));
        changedStatus = false;
        QMetaObject::Connection gpuFile = QObject::connect(&m.pool(), &BatchWorkerPool::jobEvent,
            [&](const QString &id, const QJsonObject &ev) {
                if( id == QLatin1String(BatchManager::kProofGpuId) && ev.value(QStringLiteral("event")).toString() == QStringLiteral("file") )
                    ++generation;
            });
        ASSERT_TRUE(m.verifyGpuExport(QStringLiteral("j1"), &error));
        ASSERT_TRUE(waitUntil([&]() { return !m.gpuVerificationRunning(); }));
        QObject::disconnect(gpuFile);
        ASSERT_TRUE(changedStatus);
        ASSERT_TRUE(proofKept());

        /* 7) Control: the same contradiction under unchanged maps does revoke the proof. r9: the manager keeps that run
         * (a confirmed failure is recorded when the child ends), so the test stops the sleeping child at the receipt, as
         * ZeroGpuFramesTelemetryRevokesOlderProofEvenIfCancelledBeforeStageExit does. */
        changedStatus = false;
        bool revokedAtReceipt = false;
        QMetaObject::Connection gpuReceipt = QObject::connect(&m.pool(), &BatchWorkerPool::jobEvent,
            [&](const QString &id, const QJsonObject &ev) {
                if( id == QLatin1String(BatchManager::kProofGpuId) && ev.value(QStringLiteral("event")).toString() == QStringLiteral("gpu") )
                {
                    revokedAtReceipt = gpu_export_proof::isRevoked(m.gpuProofPath());
                    m.cancelGpuVerification();
                }
            });
        ASSERT_TRUE(m.verifyGpuExport(QStringLiteral("j1"), &error));
        ASSERT_TRUE(waitUntil([&]() { return !m.gpuVerificationRunning(); }));
        QObject::disconnect(gpuReceipt);
        ASSERT_TRUE(revokedAtReceipt);
        ASSERT_FALSE(changedStatus);
        ASSERT_FALSE(m.gpuExportAllowed());
    }
    QObject::disconnect(status);
}

/* r7 fix iteration 1 (adversary a4af68d1 A3): the map state the window gives the batch manager is also the installed maps
 * on disk, so an install by another process (which changes no counter here) changes it: a .fpm file written, rewritten
 * with another size, and removed again (back to the first state). The application folder is the one the batch workers
 * load maps from. */
TEST(GpuExportProof, R7MapStateFingerprintSeesAnInstallByAnotherProcess)
{
    const QString fixture = QDir(QCoreApplication::applicationDirPath())
        .filePath(QStringLiteral("r7-map-state-fixture-%1.fpm").arg(QCoreApplication::applicationPid()));
    QFile::remove(fixture);
    const unsigned long long before = fpmMapStateFingerprint();
    ASSERT_EQ(before, fpmMapStateFingerprint());
    {
        QFile written(fixture);
        ASSERT_TRUE(written.open(QIODevice::WriteOnly));
        written.write("map", 3);
    }
    const unsigned long long installed = fpmMapStateFingerprint();
    {
        QFile rewritten(fixture);
        ASSERT_TRUE(rewritten.open(QIODevice::WriteOnly | QIODevice::Truncate));
        rewritten.write("other map", 9);
    }
    const unsigned long long replaced = fpmMapStateFingerprint();
    /* r9 fix iteration 1 (adversary 17fcbe38 A2): another map of the same size with the modification time put back */
    const QDateTime replacedAt = QFileInfo(fixture).lastModified();
    {
        QFile sameSize(fixture);
        ASSERT_TRUE(sameSize.open(QIODevice::WriteOnly | QIODevice::Truncate));
        sameSize.write("other map", 9);
        sameSize.close();
        ASSERT_TRUE(sameSize.open(QIODevice::ReadWrite));
        sameSize.write("OTHER MAP", 9);
        ASSERT_TRUE(sameSize.setFileTime(replacedAt, QFileDevice::FileModificationTime));
    }
    ASSERT_EQ(replacedAt.toMSecsSinceEpoch(), QFileInfo(fixture).lastModified().toMSecsSinceEpoch());
    ASSERT_EQ(9, static_cast<int>(QFileInfo(fixture).size()));
    const unsigned long long sameSizeSameTime = fpmMapStateFingerprint();
    ASSERT_TRUE(QFile::remove(fixture));
    const unsigned long long removed = fpmMapStateFingerprint();
    ASSERT_TRUE(installed != before);
    ASSERT_TRUE(replaced != installed);
    ASSERT_TRUE(sameSizeSameTime != replaced);
    ASSERT_EQ(before, removed);
}

/* r9 fix iteration 1 (adversary 17fcbe38 A1): a receipt failure that comes after an earlier one (a later clip of the same
 * run) under maps that changed in between ends the run at once, as a cancellation, like the first failure would. */
TEST(GpuExportProof, R9ALaterReceiptFailureUnderChangedMapsEndsTheRun)
{
    ScopedSettings settings;
    ScopedEnvVar sleeper("MLVAPP_TEST_BATCH_SLEEPER", QByteArrayLiteral("proof_ok"));
    ScopedEnvVar zeroGpu("MLVAPP_TEST_PROOF_ZERO_GPU", QByteArrayLiteral("1"));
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
    m.setDispatchHold([]() { return false; });
    std::atomic<unsigned long long> generation{ 7 };
    m.setMapStateGeneration([&]() { return generation.load(); });
    bool changedStatus = false;
    QMetaObject::Connection status = QObject::connect(&m, &BatchManager::gpuProofStatus, [&](const QString &s) {
        if( s.contains(QStringLiteral("focus pixel maps changed")) ) changedStatus = true;
    });
    bool injected = false;
    QMetaObject::Connection firstReceipt = QObject::connect(&m.pool(), &BatchWorkerPool::jobEvent,
        [&](const QString &id, const QJsonObject &ev) {
            if( injected || id != QLatin1String(BatchManager::kProofGpuId) || ev.value(QStringLiteral("event")).toString() != QStringLiteral("gpu") )
                return;
            injected = true;
            ++generation;   /* the maps change after clip A's failing receipt and before clip B's */
            QJsonObject b = ev;
            b.insert(QStringLiteral("clip"), QStringLiteral("B"));
            emit m.pool().jobEvent(QString::fromLatin1(BatchManager::kProofGpuId), b);
        });
    ASSERT_TRUE(m.verifyGpuExport(QStringLiteral("j1"), &error));
    ASSERT_TRUE(waitUntil([&]() { return !m.gpuVerificationRunning(); }));
    QObject::disconnect(firstReceipt);
    QObject::disconnect(status);
    ASSERT_TRUE(injected);
    ASSERT_TRUE(changedStatus);
    ASSERT_FALSE(m.gpuExportAllowed());   /* clip A failed under the start's maps: its revocation stands */
}

/* r9 fix iteration 1 (adversary 17fcbe38 A4): a setup failure after the maps changed is a cancellation: the previous
 * proof is neither removed nor revoked. Control: the same failure under unchanged maps revokes it. */
TEST(GpuExportProof, R9ASetupFailureUnderChangedMapsKeepsThePreviousProof)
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
    m.setDispatchHold([]() { return false; });
    std::atomic<int> calls{ 0 };
    std::atomic<bool> changeAfterStart{ false };
    m.setMapStateGeneration([&]() -> unsigned long long { return ( calls++ > 0 && changeAfterStart.load() ) ? 8 : 7; });

    ASSERT_TRUE(m.verifyGpuExport(QStringLiteral("j1"), &error));
    ASSERT_TRUE(waitUntil([&]() { return !m.gpuVerificationRunning(); }));
    ASSERT_TRUE(m.gpuExportAllowed());
    QFile proofFile(m.gpuProofPath());
    ASSERT_TRUE(proofFile.open(QIODevice::ReadOnly));
    const QByteArray passingProof = proofFile.readAll();
    proofFile.close();

    /* the scratch folder's name is a regular file: the setup fails */
    {
        QFile squat(QDir(scratchParent.path()).filePath(QStringLiteral(".mlvapp-gpu-proof")));
        ASSERT_TRUE(squat.open(QIODevice::WriteOnly));
        squat.write("x", 1);
    }
    bool changedStatus = false;
    QMetaObject::Connection status = QObject::connect(&m, &BatchManager::gpuProofStatus, [&](const QString &s) {
        if( s.contains(QStringLiteral("focus pixel maps changed")) ) changedStatus = true;
    });
    calls = 0;
    changeAfterStart = true;   /* every look after the start sees other maps */
    ASSERT_TRUE(m.verifyGpuExport(QStringLiteral("j1"), &error));
    ASSERT_TRUE(waitUntil([&]() { return !m.gpuVerificationRunning(); }));
    ASSERT_TRUE(changedStatus);
    {
        QFile kept(m.gpuProofPath());
        ASSERT_TRUE(kept.open(QIODevice::ReadOnly));
        ASSERT_TRUE(kept.readAll() == passingProof);
    }
    ASSERT_FALSE(gpu_export_proof::isRevoked(m.gpuProofPath()));
    ASSERT_TRUE(m.gpuExportAllowed());

    /* control: unchanged maps */
    changedStatus = false;
    changeAfterStart = false;
    ASSERT_TRUE(m.verifyGpuExport(QStringLiteral("j1"), &error));
    ASSERT_TRUE(waitUntil([&]() { return !m.gpuVerificationRunning(); }));
    QObject::disconnect(status);
    ASSERT_FALSE(changedStatus);
    ASSERT_FALSE(m.gpuExportAllowed());
}

/* PR1140-FPM-DIALOG-CANCEL-CLEANUP-1 r10 (adversary c2d337df A1): clip A's failing receipt revokes the proof on disk
 * under the start's maps; the maps then change and clip B's failing receipt cancels the run. The revocation stands, and
 * the cached gate the Batch Queue reads (cachedGpuGateSnapshot) shows it: it no longer says GPU verified. */
TEST(GpuExportProof, R10ARevocationBeforeAMapChangeShowsInTheCachedGate)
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
    m.setDispatchHold([]() { return false; });
    std::atomic<unsigned long long> generation{ 7 };
    m.setMapStateGeneration([&]() { return generation.load(); });

    ASSERT_TRUE(m.verifyGpuExport(QStringLiteral("j1"), &error));
    ASSERT_TRUE(waitUntil([&]() { return !m.gpuVerificationRunning(); }));
    ASSERT_TRUE(m.gpuExportAllowed());
    ASSERT_TRUE(m.cachedGpuGateSnapshot().ready);
    ASSERT_TRUE(m.cachedGpuGateSnapshot().allowed);   /* the Batch Queue says GPU verified */

    ScopedEnvVar zeroGpu("MLVAPP_TEST_PROOF_ZERO_GPU", QByteArrayLiteral("1"));
    bool changedStatus = false;
    QMetaObject::Connection status = QObject::connect(&m, &BatchManager::gpuProofStatus, [&](const QString &s) {
        if( s.contains(QStringLiteral("focus pixel maps changed")) ) changedStatus = true;
    });
    bool injected = false;
    bool revokedAtA = false;
    QMetaObject::Connection firstReceipt = QObject::connect(&m.pool(), &BatchWorkerPool::jobEvent,
        [&](const QString &id, const QJsonObject &ev) {
            if( injected || id != QLatin1String(BatchManager::kProofGpuId) || ev.value(QStringLiteral("event")).toString() != QStringLiteral("gpu") )
                return;
            injected = true;
            revokedAtA = gpu_export_proof::isRevoked(m.gpuProofPath());
            ++generation;   /* the maps change after clip A's failing receipt and before clip B's */
            QJsonObject b = ev;
            b.insert(QStringLiteral("clip"), QStringLiteral("B"));
            emit m.pool().jobEvent(QString::fromLatin1(BatchManager::kProofGpuId), b);
        });
    ASSERT_TRUE(m.verifyGpuExport(QStringLiteral("j1"), &error));
    ASSERT_TRUE(waitUntil([&]() { return !m.gpuVerificationRunning(); }));
    QObject::disconnect(firstReceipt);
    QObject::disconnect(status);
    /* the cache is read first: gpuExportAllowed() reloads the proof from disk and rewrites the cached snapshot */
    const BatchManager::GpuGateSnapshot snap = m.cachedGpuGateSnapshot();
    ASSERT_TRUE(injected);
    ASSERT_TRUE(revokedAtA);
    ASSERT_TRUE(changedStatus);
    ASSERT_TRUE(snap.ready);
    ASSERT_FALSE(snap.allowed);
    ASSERT_TRUE(snap.pinnedGpuUuid.isEmpty());
    ASSERT_FALSE(m.gpuExportAllowed());
}

/* PR1140-FPM-DIALOG-CANCEL-CLEANUP-1 r11 (adversary d79713ec A7): clip A's failing receipt cannot remove the passing proof
 * (it is held open without delete sharing), the maps then change and the run ends as a cancellation. The revocation's
 * other writes are then lost too (marker and settings cleared), the file is let go, and a GPU job asks the gate: the old
 * passing proof on disk must not unlock it, because the proof the receipt revoked is still there. */
TEST(GpuExportProof, R11AReceiptRevocationThatLeftTheProofOnDiskKeepsTheGateLocked)
{
#ifdef Q_OS_WIN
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
    m.setDispatchHold([]() { return false; });
    std::atomic<unsigned long long> generation{ 7 };
    m.setMapStateGeneration([&]() { return generation.load(); });
    ASSERT_TRUE(m.verifyGpuExport(QStringLiteral("j1"), &error));
    ASSERT_TRUE(waitUntil([&]() { return !m.gpuVerificationRunning(); }));
    ASSERT_TRUE(m.gpuExportAllowed());

    ScopedEnvVar zeroGpu("MLVAPP_TEST_PROOF_ZERO_GPU", QByteArrayLiteral("1"));
    std::unique_ptr<QFile> held(new QFile(m.gpuProofPath()));
    ASSERT_TRUE(held->open(QIODevice::ReadOnly));   /* Qt opens without FILE_SHARE_DELETE: the proof cannot be removed */
    bool injected = false;
    QMetaObject::Connection firstReceipt = QObject::connect(&m.pool(), &BatchWorkerPool::jobEvent,
        [&](const QString &id, const QJsonObject &ev) {
            if( injected || id != QLatin1String(BatchManager::kProofGpuId) || ev.value(QStringLiteral("event")).toString() != QStringLiteral("gpu") )
                return;
            injected = true;
            ++generation;   /* the maps change after clip A's failing receipt */
            QJsonObject b = ev;
            b.insert(QStringLiteral("clip"), QStringLiteral("B"));
            emit m.pool().jobEvent(QString::fromLatin1(BatchManager::kProofGpuId), b);
        });
    ASSERT_TRUE(m.verifyGpuExport(QStringLiteral("j1"), &error));
    ASSERT_TRUE(waitUntil([&]() { return !m.gpuVerificationRunning(); }));
    QObject::disconnect(firstReceipt);
    const bool proofStayed = QFileInfo::exists(m.gpuProofPath());
    held.reset();
    gpu_export_proof::clearRevocationMarker(m.gpuProofPath());   /* the revocation's marker and settings writes are lost */
    const bool allowed = m.gpuExportAllowed();
    ASSERT_TRUE(injected);
    ASSERT_TRUE(proofStayed);
    ASSERT_FALSE(allowed);
    ASSERT_FALSE(m.cachedGpuGateSnapshot().allowed);
#endif
}

/* r11 fix iteration 1 (adversary c551d834 A4): the setup fails (its scratch folder's name is a file) under the start's
 * maps, and its revocation cannot remove the passing proof (held open without delete sharing); the maps change after that
 * revocation and before the setup's completion. With the revocation's other writes lost (marker and settings cleared) and
 * the file let go, the old passing proof must not unlock GPU export. */
TEST(GpuExportProof, R11BSetupRevocationThatLeftTheProofOnDiskKeepsTheGateLocked)
{
#ifdef Q_OS_WIN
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
    m.setDispatchHold([]() { return false; });
    std::atomic<int> calls{ 0 };
    std::atomic<bool> changeAtCompletion{ false };
    /* look 0: the start; look 1: the setup worker's revocation; look 2 on: the completion and later */
    m.setMapStateGeneration([&]() -> unsigned long long { return ( calls++ >= 2 && changeAtCompletion.load() ) ? 8 : 7; });
    ASSERT_TRUE(m.verifyGpuExport(QStringLiteral("j1"), &error));
    ASSERT_TRUE(waitUntil([&]() { return !m.gpuVerificationRunning(); }));
    ASSERT_TRUE(m.gpuExportAllowed());
    {
        QFile squat(QDir(scratchParent.path()).filePath(QStringLiteral(".mlvapp-gpu-proof")));
        ASSERT_TRUE(squat.open(QIODevice::WriteOnly));
        squat.write("x", 1);
    }
    std::unique_ptr<QFile> held(new QFile(m.gpuProofPath()));
    ASSERT_TRUE(held->open(QIODevice::ReadOnly));
    calls = 0;
    changeAtCompletion = true;
    ASSERT_TRUE(m.verifyGpuExport(QStringLiteral("j1"), &error));
    ASSERT_TRUE(waitUntil([&]() { return !m.gpuVerificationRunning(); }));
    const int looks = calls.load();
    const bool proofStayed = QFileInfo::exists(m.gpuProofPath());
    held.reset();
    gpu_export_proof::clearRevocationMarker(m.gpuProofPath());
    const bool allowed = m.gpuExportAllowed();
    ASSERT_TRUE(looks >= 3);
    ASSERT_TRUE(proofStayed);
    ASSERT_FALSE(allowed);
#endif
}

/* r11 (adversary d79713ec A3): another holder keeps the map state lock (no map changes) when the GPU child's failing
 * receipt arrives, so the receipt ends the run as a cancellation; the child's own exit (code 4, not stopped) is then
 * delivered before the stop, with the lock free again. The run still ends as a cancellation: the previous proof stands. */
TEST(GpuExportProof, R11AReceiptCancellationIsNotOvertakenByTheChildsOwnExit)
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
    m.setDispatchHold([]() { return false; });
    m.setMapStateGeneration([]() { return 7ull; });
    ASSERT_TRUE(m.verifyGpuExport(QStringLiteral("j1"), &error));
    ASSERT_TRUE(waitUntil([&]() { return !m.gpuVerificationRunning(); }));
    ASSERT_TRUE(m.gpuExportAllowed());

    ScopedEnvVar zeroGpu("MLVAPP_TEST_PROOF_ZERO_GPU", QByteArrayLiteral("1"));
    const int defaultTimeout = fpmMapStateLockTimeoutMs().load();
    std::unique_ptr<QLockFile> other;
    bool lockedAtFile = false;
    bool exitInjected = false;
    QMetaObject::Connection hook = QObject::connect(&m.pool(), &BatchWorkerPool::jobEvent,
        [&](const QString &id, const QJsonObject &ev) {
            if( id != QLatin1String(BatchManager::kProofGpuId) ) return;
            const QString kind = ev.value(QStringLiteral("event")).toString();
            if( kind == QStringLiteral("file") && !other )
            {
                other.reset(new QLockFile(fpmMapStateLockPath()));   /* a second holder, as another process is */
                other->setStaleLockTime(0);
                lockedAtFile = other->tryLock(1000);
                fpmMapStateLockTimeoutMs() = 0;
            }
            else if( kind == QStringLiteral("gpu") && !exitInjected && other )
            {
                exitInjected = true;
                other->unlock();
                fpmMapStateLockTimeoutMs() = defaultTimeout;
                emit m.pool().jobFinished(QString::fromLatin1(BatchManager::kProofGpuId), 4, false);
            }
        });
    ASSERT_TRUE(m.verifyGpuExport(QStringLiteral("j1"), &error));
    const bool ended = waitUntil([&]() { return !m.gpuVerificationRunning(); });
    QObject::disconnect(hook);
    if( other ) other->unlock();
    fpmMapStateLockTimeoutMs() = defaultTimeout;
    ASSERT_TRUE(ended);
    ASSERT_TRUE(lockedAtFile);
    ASSERT_TRUE(exitInjected);
    ASSERT_FALSE(gpu_export_proof::isRevoked(m.gpuProofPath()));
    ASSERT_TRUE(m.gpuExportAllowed());
}

/* r10 (adversary c2d337df A4): the maps change after the CPU launch's look (verifyProofHeld) and the CPU child cannot
 * start (its job document is gone): the start failure is a cancellation, the previous proof is neither removed nor
 * revoked. Control: the same start failure under unchanged maps revokes it. */
TEST(GpuExportProof, R10ACpuStartFailureUnderChangedMapsKeepsThePreviousProof)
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
    m.setDispatchHold([]() { return false; });
    /* armed by the setup's end: the first look after it (the CPU launch's) sees the start's maps, every later one others */
    std::atomic<bool> armed{ false };
    std::atomic<bool> changeAfterLaunchLook{ false };
    std::atomic<int> looksAfterSetup{ 0 };
    m.setMapStateGeneration([&]() -> unsigned long long {
        if( !armed.load() || !changeAfterLaunchLook.load() ) return 7;
        return looksAfterSetup++ == 0 ? 7 : 8;
    });

    ASSERT_TRUE(m.verifyGpuExport(QStringLiteral("j1"), &error));
    ASSERT_TRUE(waitUntil([&]() { return !m.gpuVerificationRunning(); }));
    ASSERT_TRUE(m.gpuExportAllowed());
    QFile proofFile(m.gpuProofPath());
    ASSERT_TRUE(proofFile.open(QIODevice::ReadOnly));
    const QByteArray passingProof = proofFile.readAll();
    proofFile.close();

    std::atomic<int> removedJobDocs{ 0 };
    const QString scratch = scratchParent.path();
    m.setGpuProofSetupDoneHookForTest([&]() {
        QDirIterator it(scratch, QStringList() << QStringLiteral("proof-cpu.job.json"), QDir::Files | QDir::Hidden,
                        QDirIterator::Subdirectories);
        while( it.hasNext() ) if( QFile::remove(it.next()) ) ++removedJobDocs;
        armed = true;
    });
    bool changedStatus = false;
    QMetaObject::Connection status = QObject::connect(&m, &BatchManager::gpuProofStatus, [&](const QString &s) {
        if( s.contains(QStringLiteral("focus pixel maps changed")) ) changedStatus = true;
    });
    changeAfterLaunchLook = true;
    ASSERT_TRUE(m.verifyGpuExport(QStringLiteral("j1"), &error));
    ASSERT_TRUE(waitUntil([&]() { return !m.gpuVerificationRunning(); }));
    ASSERT_EQ(1, removedJobDocs.load());
    ASSERT_TRUE(looksAfterSetup.load() >= 2);
    ASSERT_TRUE(changedStatus);
    {
        QFile kept(m.gpuProofPath());
        ASSERT_TRUE(kept.open(QIODevice::ReadOnly));
        ASSERT_TRUE(kept.readAll() == passingProof);
    }
    ASSERT_FALSE(gpu_export_proof::isRevoked(m.gpuProofPath()));
    ASSERT_TRUE(m.gpuExportAllowed());

    /* control: unchanged maps */
    changedStatus = false;
    armed = false;
    changeAfterLaunchLook = false;
    removedJobDocs = 0;
    ASSERT_TRUE(m.verifyGpuExport(QStringLiteral("j1"), &error));
    ASSERT_TRUE(waitUntil([&]() { return !m.gpuVerificationRunning(); }));
    QObject::disconnect(status);
    ASSERT_EQ(1, removedJobDocs.load());
    ASSERT_FALSE(changedStatus);
    ASSERT_FALSE(m.gpuExportAllowed());
}

/* r10 (adversary c2d337df A2, 17fcbe38 A6, advisory c2d337df A7): every install that changes the maps moves the install
 * sequence, so a map swapped in and back again between two looks is seen even though the bytes on disk are the start's;
 * an install that changes nothing (its copy and removal fail) moves nothing; the installed map opened as a manual install
 * stays installed. */
TEST(GpuExportProof, R10AMapSwappedInAndBackIsSeenAndAFailedInstallIsNot)
{
    QTemporaryDir incoming;
    ASSERT_TRUE(incoming.isValid());
    const QString name = QStringLiteral("r10-swap-fixture-%1.fpm").arg(QCoreApplication::applicationPid());
    const QString installed = QDir(QCoreApplication::applicationDirPath()).filePath(name);
    QFile::remove(installed);
    auto writeFile = [](const QString &path, const QByteArray &bytes) {
        QFile f(path);
        if( !f.open(QIODevice::WriteOnly | QIODevice::Truncate) ) return false;
        return f.write(bytes) == bytes.size();
    };
    const QString original = QDir(incoming.path()).filePath(QStringLiteral("original/") + name);
    const QString other = QDir(incoming.path()).filePath(QStringLiteral("other/") + name);
    ASSERT_TRUE(QDir().mkpath(QFileInfo(original).absolutePath()) && QDir().mkpath(QFileInfo(other).absolutePath()));
    ASSERT_TRUE(writeFile(original, QByteArrayLiteral("100 100\n")));
    ASSERT_TRUE(writeFile(other, QByteArrayLiteral("104 100\n")));
    ASSERT_TRUE(FpmInstaller::installFpm(original));
    const QDateTime originalTime = QFileInfo(installed).lastModified();

    const unsigned long long start = fpmMapStateFingerprint();
    ASSERT_EQ(start, fpmMapStateFingerprint());
    ASSERT_TRUE(FpmInstaller::installFpm(other));      /* swapped in ... */
    ASSERT_TRUE(FpmInstaller::installFpm(original));   /* ... and back, before the next look */
    {
        QFile back(installed);
        ASSERT_TRUE(back.open(QIODevice::ReadWrite));
        ASSERT_TRUE(back.readAll() == QByteArrayLiteral("100 100\n"));
        ASSERT_TRUE(back.setFileTime(originalTime, QFileDevice::FileModificationTime));
    }
    const unsigned long long afterSwap = fpmMapStateFingerprint();
    ASSERT_TRUE(afterSwap != start);

    /* a failed install: no source and nothing installed under its name changes nothing */
    const unsigned long long generationBefore = fpmMapStateGeneration();
    const QString missing = QDir(incoming.path()).filePath(QStringLiteral("missing/r10-absent-%1.fpm").arg(QCoreApplication::applicationPid()));
    ASSERT_FALSE(FpmInstaller::installFpm(missing));
    ASSERT_EQ(generationBefore, fpmMapStateGeneration());
    ASSERT_EQ(afterSwap, fpmMapStateFingerprint());

    /* the installed map itself, opened as a manual install, stays installed and changes nothing */
    ASSERT_TRUE(FpmInstaller::installFpm(installed));
    ASSERT_TRUE(QFileInfo::exists(installed));
    ASSERT_EQ(afterSwap, fpmMapStateFingerprint());
    ASSERT_TRUE(QFile::remove(installed));
}

/* r10 (adversary c2d337df A3, 17fcbe38 A3): a verification that holds the map state lock (from its look at the maps to
 * its write) holds every install off until it lets go; the install then lands and is counted. */
TEST(GpuExportProof, R10AnInstallWaitsForAHeldMapStateLook)
{
    QTemporaryDir incoming;
    ASSERT_TRUE(incoming.isValid());
    const QString name = QStringLiteral("r10-lock-fixture-%1.fpm").arg(QCoreApplication::applicationPid());
    const QString installed = QDir(QCoreApplication::applicationDirPath()).filePath(name);
    QFile::remove(installed);
    const QString source = QDir(incoming.path()).filePath(name);
    {
        QFile f(source);
        ASSERT_TRUE(f.open(QIODevice::WriteOnly));
        f.write("100 100\n", 8);
    }
    std::atomic<bool> installDone{ false };
    std::atomic<bool> installOk{ false };
    unsigned long long held = 0;
    std::unique_ptr<std::thread> installer;
    bool doneWhileHeld = true;
    bool writtenWhileHeld = true;
    unsigned long long whileHeld = 0;
    {
        const FpmMapStateLock look;
        held = fpmMapStateFingerprint();
        installer.reset(new std::thread([&]() {
            installOk = FpmInstaller::installFpm(source);
            installDone = true;
        }));
        /* the installer is blocked on the lock (it waits for it, without a deadline, inside this process): nothing it
         * would write is on disk, and the state the look saw is the state now */
        QThread::msleep(300);
        doneWhileHeld = installDone.load();
        writtenWhileHeld = QFileInfo::exists(installed);
        whileHeld = fpmMapStateFingerprint();
    }
    installer->join();   /* joined before any assertion, so a failure never leaves the thread running */
    ASSERT_FALSE(doneWhileHeld);
    ASSERT_FALSE(writtenWhileHeld);
    ASSERT_EQ(held, whileHeld);
    ASSERT_TRUE(installDone.load());
    ASSERT_TRUE(installOk.load());
    ASSERT_TRUE(QFileInfo::exists(installed));
    ASSERT_TRUE(held != fpmMapStateFingerprint());
    ASSERT_TRUE(QFile::remove(installed));
}

/* r10 fix iteration 1 (adversary 3f01d227 A2): another holder keeps the map state lock (a QLockFile on the same path is a
 * second holder, as another process is). Whatever the wait (swept from 0 to 200 ms), the lock is not held when the wait
 * ends, and an install then changes nothing and fails; once the holder lets go the lock is held and the install lands. */
#ifdef MLVAPP_FPM_MAP_STATE_LOCK_FAILS_CLOSED
TEST(GpuExportProof, R10BNoInstallOrLookProceedsWithoutTheLock)
{
    QTemporaryDir incoming;
    ASSERT_TRUE(incoming.isValid());
    const QString name = QStringLiteral("r10b-lock-fixture-%1.fpm").arg(QCoreApplication::applicationPid());
    const QString installed = QDir(QCoreApplication::applicationDirPath()).filePath(name);
    QFile::remove(installed);
    const QString source = QDir(incoming.path()).filePath(name);
    {
        QFile f(source);
        ASSERT_TRUE(f.open(QIODevice::WriteOnly));
        f.write("104 100\n", 8);
    }
    const int defaultTimeout = fpmMapStateLockTimeoutMs().load();
    QLockFile other(fpmMapStateLockPath());
    other.setStaleLockTime(0);
    ASSERT_TRUE(other.tryLock(1000));
    const unsigned long long start = fpmMapStateFingerprint();
    int points = 0;
    bool allRefused = true;
    for( int timeoutMs = 0; timeoutMs <= 200; timeoutMs += 25 )
    {
        fpmMapStateLockTimeoutMs() = timeoutMs;
        bool held = true;
        {
            const FpmMapStateLock look;
            held = look.held();
        }
        const bool installedNow = FpmInstaller::installFpm(source);
        if( held || installedNow || QFileInfo::exists(installed) || fpmMapStateFingerprint() != start ) allRefused = false;
        ++points;
    }
    other.unlock();
    fpmMapStateLockTimeoutMs() = defaultTimeout;
    ASSERT_EQ(9, points);
    ASSERT_TRUE(allRefused);
    {
        const FpmMapStateLock look;
        ASSERT_TRUE(look.held());
    }
    ASSERT_TRUE(FpmInstaller::installFpm(source));
    ASSERT_TRUE(QFileInfo::exists(installed));
    ASSERT_TRUE(QFile::remove(installed));
}
#else
TEST(GpuExportProof, R10BNoInstallOrLookProceedsWithoutTheLock)
{
    ASSERT_TRUE(false);   /* this FpmInstaller.h's map state lock does not fail closed (no held(), no bounded wait) */
}
#endif

/* r10 fix iteration 1 (adversary 3f01d227 A3): the install sequence cannot be written (its name is a directory): the
 * install fails before any map changes, so no map can change without the sequence moving. */
TEST(GpuExportProof, R10BAnInstallThatCannotMoveTheSequenceChangesNoMap)
{
    QTemporaryDir incoming;
    ASSERT_TRUE(incoming.isValid());
    const QString name = QStringLiteral("r10b-seq-fixture-%1.fpm").arg(QCoreApplication::applicationPid());
    const QString installed = QDir(QCoreApplication::applicationDirPath()).filePath(name);
    QFile::remove(installed);
    const QString source = QDir(incoming.path()).filePath(name);
    {
        QFile f(source);
        ASSERT_TRUE(f.open(QIODevice::WriteOnly));
        f.write("104 100\n", 8);
    }
    const QString sequence = fpmInstallSequencePath();
    QFile seqFile(sequence);
    QByteArray seqBefore;
    const bool hadSequence = seqFile.open(QIODevice::ReadOnly);
    if( hadSequence ) seqBefore = seqFile.readAll();
    seqFile.close();
    QFile::remove(sequence);
    ASSERT_TRUE(QDir().mkpath(sequence));   /* the sequence's name is a directory */
    const bool ok = FpmInstaller::installFpm(source);
    const bool landed = QFileInfo::exists(installed);
    ASSERT_TRUE(QDir(sequence).removeRecursively());
    if( hadSequence )
    {
        QFile back(sequence);
        ASSERT_TRUE(back.open(QIODevice::WriteOnly));
        back.write(seqBefore);
    }
    QFile::remove(installed);
    ASSERT_FALSE(ok);
    ASSERT_FALSE(landed);
}

/* r10 fix iteration 1 (adversary 3f01d227 A7): a dropped list holds a file that is not a map and whose name the
 * application folder also holds: the application's file is kept, and the install changes no map state. */
TEST(GpuExportProof, R10BAListInstallLeavesAFileThatIsNotAMap)
{
    QTemporaryDir incoming;
    ASSERT_TRUE(incoming.isValid());
    const QString name = QStringLiteral("r10b-notes-%1.txt").arg(QCoreApplication::applicationPid());
    const QString appFile = QDir(QCoreApplication::applicationDirPath()).filePath(name);
    {
        QFile f(appFile);
        ASSERT_TRUE(f.open(QIODevice::WriteOnly));
        f.write("keep", 4);
    }
    {
        QFile f(QDir(incoming.path()).filePath(name));
        ASSERT_TRUE(f.open(QIODevice::WriteOnly));
        f.write("dropped", 7);
    }
    const unsigned long long start = fpmMapStateFingerprint();
    QStringList list;
    list << QDir(incoming.path()).filePath(name);
    FpmInstaller::installFpm(&list);
    const bool kept = QFileInfo::exists(appFile);
    const unsigned long long after = fpmMapStateFingerprint();
    QFile::remove(appFile);
    ASSERT_TRUE(kept);
    ASSERT_TRUE(list.isEmpty());
    ASSERT_EQ(start, after);
}

/* r10 fix iteration 2 (adversary 8dd66fc2 A4, a base defect in this card's list install): a map after a file that is not
 * a map is installed too, and the returned list names exactly the installed maps. */
TEST(GpuExportProof, R10CAListInstallInstallsTheMapAfterAFileThatIsNotAMap)
{
    QTemporaryDir incoming;
    ASSERT_TRUE(incoming.isValid());
    const QString pid = QString::number(QCoreApplication::applicationPid());
    const QStringList names = { QStringLiteral("r10c-first-%1.fpm").arg(pid), QStringLiteral("r10c-notes-%1.txt").arg(pid),
                                QStringLiteral("r10c-second-%1.fpm").arg(pid) };
    QStringList list;
    for( const QString &n : names )
    {
        QFile f(QDir(incoming.path()).filePath(n));
        ASSERT_TRUE(f.open(QIODevice::WriteOnly));
        f.write("100 100\n", 8);
        list << f.fileName();
        QFile::remove(QDir(QCoreApplication::applicationDirPath()).filePath(n));
    }
    FpmInstaller::installFpm(&list);
    const QDir app(QCoreApplication::applicationDirPath());
    const bool first = QFileInfo::exists(app.filePath(names[0]));
    const bool notes = QFileInfo::exists(app.filePath(names[1]));
    const bool second = QFileInfo::exists(app.filePath(names[2]));
    QFile::remove(app.filePath(names[0]));
    QFile::remove(app.filePath(names[2]));
    ASSERT_TRUE(first);
    ASSERT_FALSE(notes);
    ASSERT_TRUE(second);
    ASSERT_EQ(2, static_cast<int>(list.size()));
    ASSERT_TRUE(list.at(0).endsWith(names[0]));
    ASSERT_TRUE(list.at(1).endsWith(names[2]));
}

/* PR1140-FPM-DIALOG-CANCEL-CLEANUP-1 r11 (adversary d79713ec A1): a proof worker of this process holds the map state lock
 * throughout. A look on the event loop with its own wait (swept from 0 to 200 ms in 25 ms steps) is refused once that
 * wait ends, never after the worker lets go; a wait longer than the worker's hold (the other side of the bound) is held. */
TEST(GpuExportProof, R11AThisProcesssHoldBoundsTheWaitToo)
{
    std::atomic<bool> holding{ false };
    std::atomic<bool> release{ false };
    std::thread worker([&]() {
        const FpmMapStateLock hold;
        holding = true;
        QElapsedTimer held;
        held.start();
        while( !release.load() && held.elapsed() < 3000 ) QThread::msleep(1);
    });
    while( !holding.load() ) QThread::msleep(1);
    int points = 0;
    bool allBounded = true;
    for( int waitMs = 0; waitMs <= 200; waitMs += 25 )
    {
        QElapsedTimer waited;
        waited.start();
        bool held = true;
        {
            const FpmMapStateLock look(waitMs);
            held = look.held();
        }
        if( held || waited.elapsed() > waitMs + 250 ) allBounded = false;
        ++points;
    }
    release = true;
    worker.join();
    ASSERT_EQ(9, points);
    ASSERT_TRUE(allBounded);

    std::atomic<bool> holding2{ false };
    std::thread brief([&]() {
        const FpmMapStateLock hold;
        holding2 = true;
        QThread::msleep(50);
    });
    while( !holding2.load() ) QThread::msleep(1);
    bool heldAfter = false;
    {
        const FpmMapStateLock look(2000);
        heldAfter = look.held();
    }
    brief.join();
    ASSERT_TRUE(heldAfter);
}

/* r11 (adversary d79713ec A2): only a lock taken is held. Every lock error, the permission error of a folder this user
 * cannot write included (another user who can write it can still install), leaves the lock not held. */
#ifdef MLVAPP_FPM_MAP_STATE_LOCK_ONLY_TAKEN_IS_HELD
TEST(GpuExportProof, R11AALockFileThatCannotBeCreatedIsNotHeld)
{
    const QLockFile::LockError errors[] = { QLockFile::NoError, QLockFile::LockFailedError, QLockFile::PermissionError,
                                            QLockFile::UnknownError };
    for( const QLockFile::LockError e : errors ) ASSERT_FALSE(fpmMapStateLockTaken(false, e));
    ASSERT_TRUE(fpmMapStateLockTaken(true, QLockFile::NoError));
}
#else
TEST(GpuExportProof, R11AALockFileThatCannotBeCreatedIsNotHeld)
{
    ASSERT_TRUE(false);   /* this FpmInstaller.h holds a lock it could not create (PermissionError counts as held) */
}
#endif

/* r11 (adversary d79713ec A6): a map whose first 4 MiB are a padded header and whose last coordinate changes, with its
 * size and modification time kept, is a changed map state. */
TEST(GpuExportProof, R11AMapChangedPastTheByteCapIsAChange)
{
    const QString path = QDir(QCoreApplication::applicationDirPath()).filePath(
        QStringLiteral("r11-oversized-%1.fpm").arg(QCoreApplication::applicationPid()));
    QByteArray head("#FPM 80000301");
    head.append(QByteArray(static_cast<int>(kFpmFingerprintByteCap) - head.size(), ' '));
    ASSERT_EQ(kFpmFingerprintByteCap, static_cast<qint64>(head.size()));
    const auto writeMap = [&](const QByteArray &tail) {
        QFile f(path);
        if( !f.open(QIODevice::WriteOnly) ) return false;
        return f.write(head + QByteArrayLiteral("\n") + tail) == head.size() + 1 + tail.size();
    };
    ASSERT_TRUE(writeMap(QByteArrayLiteral("100 100\n")));
    const QDateTime stamp = QFileInfo(path).lastModified();
    const unsigned long long before = fpmMapStateFingerprint();
    const bool rewritten = writeMap(QByteArrayLiteral("104 100\n"));
    bool restamped = false;
    {
        QFile f(path);
        restamped = f.open(QIODevice::ReadWrite) && f.setFileTime(stamp, QFileDevice::FileModificationTime);
    }
    const bool sameStamp = QFileInfo(path).lastModified() == stamp;
    const unsigned long long after = fpmMapStateFingerprint();
    ASSERT_TRUE(QFile::remove(path));
    ASSERT_TRUE(rewritten);
    ASSERT_TRUE(restamped);
    ASSERT_TRUE(sameStamp);
    ASSERT_TRUE(before != after);
}

/* r11 fix iteration 1 (adversary c551d834 A3): this process's proof worker holds the map state lock for H ms and lets go
 * while another holder (a QLockFile on the same path, as another process) keeps the cross-process lock throughout. A look
 * that waits W = 400 ms is refused, whatever H (swept 0 to 350 ms in 50 ms steps), and the cross-process attempt is given
 * only what the in-process wait left of the one deadline, never a fresh W. r13 (r12 R11B-LOAD-FLAKE): the split is read
 * through a seam (how long the look had waited by the attempt, and the wait the attempt is given) and checked exactly:
 * given <= max(0, W - waited). The wall-clock bounds it replaces (600 ms, then 150 ms over a same-iteration baseline) both
 * failed on a loaded host, where two looks of the same kind differed by 255 ms. A fresh W (the defect) gives
 * given = W > W - waited at every point where the look waited at all, and the sweep must include a wait of 100 ms or more.
 * A look refused at the in-process wait itself makes no attempt, which also gives the other holder nothing fresh. */
static std::atomic<long long> g_r13WaitedNs{ -1 };
static std::atomic<long long> g_r13GivenMs{ -1 };
static std::atomic<int> g_r13Attempts{ 0 };
static void r13RecordAttemptBudget(qint64 waitedNs, qint64 givenMs)
{
    g_r13WaitedNs = waitedNs;
    g_r13GivenMs = givenMs;
    ++g_r13Attempts;
}

TEST(GpuExportProof, R11BOneDeadlineBoundsBothWaits)
{
    const int defaultTimeout = fpmMapStateLockTimeoutMs().load();
    QLockFile other(fpmMapStateLockPath());
    other.setStaleLockTime(0);
    ASSERT_TRUE(other.tryLock(1000));
    const int waitMs = 400;
    const long long deadlineNs = static_cast<long long>(waitMs) * 1000000;
    int points = 0;
    int splitHolds = 0;
    long long longestWaitedNs = 0;
    bool allRefused = true;
    int badHoldAt = -1;   /* r14: not named ...Ms, so the duration-as-proof scan does not read the sentinel as a duration */
    long long badWaitedNs = 0;
    long long badGivenMs = 0;
    int badAttempts = 0;
    for( int holdMs = 0; holdMs <= 350; holdMs += 50 )
    {
        std::atomic<bool> holding{ false };
        fpmMapStateLockTimeoutMs() = 0;   /* the worker's own hold does not wait for the other holder */
        std::thread worker([&]() {
            const FpmMapStateLock hold;   /* not held across processes (the other holder), but this process's hold is taken */
            holding = true;
            QThread::msleep(static_cast<unsigned long>(holdMs));
        });
        while( !holding.load() ) QThread::msleep(1);
        g_r13Attempts = 0;
        g_r13WaitedNs = -1;
        g_r13GivenMs = -1;
        fpmMapStateLockAttemptBudgetForTest() = &r13RecordAttemptBudget;   /* after the worker's own attempt: the look's alone */
        bool held = true;
        {
            const FpmMapStateLock look(waitMs);
            held = look.held();
        }
        fpmMapStateLockAttemptBudgetForTest() = nullptr;
        worker.join();
        if( held ) allRefused = false;
        const int attempts = g_r13Attempts.load();
        const long long waitedNs = g_r13WaitedNs.load();
        const long long givenMs = g_r13GivenMs.load();
        const bool split = attempts == 0
                        || ( attempts == 1 && waitedNs >= 0 && givenMs >= 0
                             && givenMs * 1000000 <= qMax<long long>(0, deadlineNs - waitedNs) );
        if( split ) ++splitHolds;
        else if( badHoldAt < 0 )
        {
            badHoldAt = holdMs;
            badWaitedNs = waitedNs;
            badGivenMs = givenMs;
            badAttempts = attempts;
        }
        if( attempts == 1 ) longestWaitedNs = qMax(longestWaitedNs, waitedNs);
        ++points;
    }
    other.unlock();
    fpmMapStateLockTimeoutMs() = defaultTimeout;
    if( splitHolds != points )
        fprintf(stderr, "R11B the attempt got more than the deadline left: H = %d ms, attempts %d, waited %lld ns, given %lld ms\n",
                badHoldAt, badAttempts, badWaitedNs, badGivenMs);
    ASSERT_EQ(8, points);
    ASSERT_TRUE(allRefused);
    ASSERT_EQ(8, splitHolds);
    ASSERT_TRUE(longestWaitedNs >= 100LL * 1000000);   /* the sweep reached a point that discriminates a fresh W */
}

/* r11 fix iteration 1 (adversary c551d834 A5): a map another program holds open without read sharing cannot be read, so
 * its bytes cannot be compared: every look is a change (a verification then ends as a cancellation, never as a proof). */
TEST(GpuExportProof, R11BAMapThatCannotBeReadIsAChangeAtEveryLook)
{
#ifdef Q_OS_WIN
    const QString path = QDir(QCoreApplication::applicationDirPath()).filePath(
        QStringLiteral("r11b-unreadable-%1.fpm").arg(QCoreApplication::applicationPid()));
    {
        QFile f(path);
        ASSERT_TRUE(f.open(QIODevice::WriteOnly));
        f.write("100 100\n", 8);
    }
    const std::wstring pathW = QDir::toNativeSeparators(path).toStdWString();
    HANDLE exclusive = CreateFileW(pathW.c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    const bool opened = exclusive != INVALID_HANDLE_VALUE;
    const unsigned long long first = fpmMapStateFingerprint();
    const unsigned long long second = fpmMapStateFingerprint();
    if( opened ) CloseHandle(exclusive);
    const unsigned long long readable = fpmMapStateFingerprint();
    const unsigned long long readableAgain = fpmMapStateFingerprint();
    QFile::remove(path);
    ASSERT_TRUE(opened);
    ASSERT_TRUE(first != second);
    ASSERT_EQ(readable, readableAgain);   /* control: the same map, readable, is the same state at every look */
#endif
}

/* PR1140-FPM-DIALOG-CANCEL-CLEANUP-1 r13 (adversary 1e3caeb0 A6): a look that cannot observe the maps certifies nothing.
 * (a) A folder that permits traversal, opening known files and the lock but denies listing comes back as an empty
 *     listing (the seam empties it, as such a folder does): every look is then a change, so a map edited while it was
 *     invisible can never yield a proof. Control: the same folder, listed, is the same state at every look.
 * (b) An install sequence that exists but cannot be read (another program holds it open without read sharing, on
 *     Windows) hides every install: every look is a change too. Control: readable again, the same state at every look. */
static void r13EmptyTheListing(QFileInfoList *maps) { maps->clear(); }

TEST(GpuExportProof, R13AAFolderThatCannotBeListedIsAChangeAtEveryLook)
{
    const unsigned long long listed = fpmMapStateFingerprint();
    const unsigned long long listedAgain = fpmMapStateFingerprint();
    fpmMapListingForTest() = &r13EmptyTheListing;
    const unsigned long long first = fpmMapStateFingerprint();
    const unsigned long long second = fpmMapStateFingerprint();
    fpmMapListingForTest() = nullptr;
    ASSERT_EQ(listed, listedAgain);
    ASSERT_TRUE(first != second);
}

TEST(GpuExportProof, R13ABSequenceThatCannotBeReadIsAChangeAtEveryLook)
{
#ifdef Q_OS_WIN
    const QByteArray before = fpmInstallSequenceRead();
    const bool existed = QFileInfo::exists(fpmInstallSequencePath());
    if( !existed ) ASSERT_TRUE(fpmInstallSequenceStore(QByteArrayLiteral("7")));
    const std::wstring pathW = QDir::toNativeSeparators(fpmInstallSequencePath()).toStdWString();
    HANDLE exclusive = CreateFileW(pathW.c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    const bool opened = exclusive != INVALID_HANDLE_VALUE;
    const unsigned long long first = fpmMapStateFingerprint();
    const unsigned long long second = fpmMapStateFingerprint();
    if( opened ) CloseHandle(exclusive);
    const unsigned long long readable = fpmMapStateFingerprint();
    const unsigned long long readableAgain = fpmMapStateFingerprint();
    const bool restored = existed ? fpmInstallSequenceStore(before) : QFile::remove(fpmInstallSequencePath());
    ASSERT_TRUE(opened);
    ASSERT_TRUE(restored);
    ASSERT_TRUE(first != second);
    ASSERT_EQ(readable, readableAgain);
#endif
}

/* PR1140-FPM-DIALOG-CANCEL-CLEANUP-1 r14 (adversary 475c6a5b A2): an install sequence that opens but whose read fails
 * (EIO before any byte, through the seam) is not an empty sequence. (a) Every look is a change, so no proof is certified
 * across it. (b) An install cannot advance it: the advance refuses (nothing may be written) and leaves the file as it was,
 * instead of storing 1 over it. Control: the same sequence, read normally, is the same state at every look and advances. */
static void r14FailSequenceReads(const QString &path, QByteArray *bytes, bool *ok)
{
    if( QFileInfo(path).fileName() != QFileInfo(fpmInstallSequencePath()).fileName() ) return;
    bytes->clear();
    *ok = false;
}

TEST(GpuExportProof, R14ASequenceWhoseReadFailsIsAChangeAtEveryLookAndCannotAdvance)
{
    const bool existed = QFileInfo::exists(fpmInstallSequencePath());
    const QByteArray before = fpmInstallSequenceRead();
    ASSERT_TRUE(fpmInstallSequenceStore(QByteArrayLiteral("7")));
    fpmFileReadForTest() = &r14FailSequenceReads;
    const unsigned long long first = fpmMapStateFingerprint();
    const unsigned long long second = fpmMapStateFingerprint();
    QByteArray advancedFrom("unset");
    const bool advanced = fpmInstallSequenceAdvance(&advancedFrom);
    fpmFileReadForTest() = nullptr;
    const QByteArray afterRefusal = fpmInstallSequenceRead();
    const unsigned long long readable = fpmMapStateFingerprint();
    const unsigned long long readableAgain = fpmMapStateFingerprint();
    QByteArray controlFrom;
    const bool controlAdvanced = fpmInstallSequenceAdvance(&controlFrom);
    const QByteArray afterControl = fpmInstallSequenceRead();
    const bool restored = existed ? fpmInstallSequenceStore(before) : QFile::remove(fpmInstallSequencePath());
    ASSERT_TRUE(restored);
    ASSERT_TRUE(first != second);
    ASSERT_FALSE(advanced);
    ASSERT_TRUE(afterRefusal == QByteArrayLiteral("7"));
    ASSERT_EQ(readable, readableAgain);
    ASSERT_TRUE(controlAdvanced);
    ASSERT_TRUE(controlFrom == QByteArrayLiteral("7"));
    ASSERT_TRUE(afterControl == QByteArrayLiteral("8"));
}

/* PR1140-FPM-DIALOG-CANCEL-CLEANUP-1 r14 (adversary 475c6a5b A3): the look lists the folder and must find the running
 * executable in it. An executable named with wildcard characters (MLVApp[stable].exe, a portable copy) is listed by its
 * literal name: it is found, and a file the wildcard would match (MLVAppa.exe) is neither the executable nor a map. Control:
 * a plain executable name is found too. Either way only the .fpm files are maps. */
TEST(GpuExportProof, R14AAnExecutableNamedWithWildcardCharactersIsListed)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QStringList names = { QStringLiteral("MLVApp[stable].exe"), QStringLiteral("MLVAppa.exe"),
                                QStringLiteral("MLVApp.exe"), QStringLiteral("80000331_1920x1080.fpm"),
                                QStringLiteral("Qt6Core.dll") };
    for( const QString &name : names )
    {
        QFile f(dir.filePath(name));
        ASSERT_TRUE(f.open(QIODevice::WriteOnly));
        f.write("x", 1);
    }
    for( const QString &executable : { QStringLiteral("MLVApp[stable].exe"), QStringLiteral("MLVApp.exe") } )
    {
        bool listed = false;
        const QFileInfoList maps = fpmMapListing(dir.path(), executable, &listed);
        if( !listed || maps.size() != 1 )
            fprintf(stderr, "R14A listing for %s: listed=%d maps=%d first=%s\n", qPrintable(executable), listed ? 1 : 0,
                    static_cast<int>(maps.size()), maps.isEmpty() ? "-" : qPrintable(maps.first().fileName()));
        ASSERT_TRUE(listed);
        ASSERT_EQ(1, static_cast<int>(maps.size()));
        ASSERT_TRUE(maps.first().fileName() == QStringLiteral("80000331_1920x1080.fpm"));
    }
}

/* PR1140-FPM-DIALOG-CANCEL-CLEANUP-1 r14 (adversary 475c6a5b A4): one deadline covers both waits, and it is read again at
 * the cross-process attempt itself, so a caller paused after it first sampled the deadline (the seam advances a test clock
 * by P) makes no attempt once the deadline is spent and is given only what is left of it. Swept with the test clock, no
 * real sleeps: W in {150, 400} ms, a lead L spent before the first sample in {0, 50 ms, W/2, W - 1 ms, W}, and a pause P
 * after it from 0 to 800 ms in 25 ms steps (330 points), the cross-process lock free. At every point: an attempt is made
 * exactly when L + P < W, it sees waited = L + P, and it is given exactly floor((W - waited) / 1 ms); the lock is held
 * exactly when the attempt is made. The defect (the first sample's budget used at the attempt) gives W - L at every P > 0
 * and attempts past the deadline. */
static std::atomic<long long> g_r14NowNs{ 0 };
static std::atomic<long long> g_r14LeadNs{ 0 };
static std::atomic<long long> g_r14PauseNs{ 0 };
static std::atomic<long long> g_r14AttemptWaitedNs{ -2 };
static std::atomic<long long> g_r14AttemptGivenMs{ -2 };
static std::atomic<int> g_r14AttemptLooks{ 0 };
static qint64 r14TestClock() { return g_r14NowNs.load(); }
static void r14SpendLead() { g_r14NowNs += g_r14LeadNs.load(); }
static void r14PauseAfterSampling(qint64, qint64) { g_r14NowNs += g_r14PauseNs.load(); }
static void r14RecordAttempt(qint64 waitedNs, qint64 givenMs)
{
    g_r14AttemptWaitedNs = waitedNs;
    g_r14AttemptGivenMs = givenMs;
    ++g_r14AttemptLooks;
}

TEST(GpuExportProof, R14AOneDeadlineIsReadAgainAtTheAttempt)
{
    int points = 0;
    int good = 0;
    for( const int waitMs : { 150, 400 } )
    {
        const long long deadlineNs = static_cast<long long>(waitMs) * 1000000;
        for( const long long leadNs : { 0LL, 50LL * 1000000, deadlineNs / 2, deadlineNs - 1000000, deadlineNs } )
        {
            for( int pauseStep = 0; pauseStep <= 32; ++pauseStep )
            {
                const long long pauseNs = static_cast<long long>(pauseStep) * 25 * 1000000;
                g_r14NowNs = 1000000000LL;
                g_r14LeadNs = leadNs;
                g_r14PauseNs = pauseNs;
                g_r14AttemptWaitedNs = -2;
                g_r14AttemptGivenMs = -2;
                g_r14AttemptLooks = 0;
                fpmMapStateLockClockForTest() = &r14TestClock;
                fpmMapStateLockBetweenWaitsForTest() = &r14SpendLead;
                fpmMapStateLockAttemptBudgetForTest() = &r14PauseAfterSampling;
                fpmMapStateLockAttemptForTest() = &r14RecordAttempt;
                bool held = false;
                {
                    const FpmMapStateLock look(waitMs);
                    held = look.held();
                }
                fpmMapStateLockAttemptForTest() = nullptr;
                fpmMapStateLockAttemptBudgetForTest() = nullptr;
                fpmMapStateLockBetweenWaitsForTest() = nullptr;
                fpmMapStateLockClockForTest() = nullptr;
                const long long waitedNs = leadNs + pauseNs;
                const bool attemptDue = waitedNs < deadlineNs;
                const long long givenMs = g_r14AttemptGivenMs.load();
                const bool attempted = givenMs >= 0;
                const bool ok = g_r14AttemptLooks.load() == 1
                             && g_r14AttemptWaitedNs.load() == waitedNs
                             && attempted == attemptDue
                             && ( !attempted || givenMs == ( deadlineNs - waitedNs ) / 1000000 )
                             && held == attemptDue;
                if( ok ) ++good;
                else
                    fprintf(stderr, "R14A W = %d ms, lead %lld ns, pause %lld ns: looks %d, waited %lld ns, given %lld ms, held %d\n",
                            waitMs, leadNs, pauseNs, g_r14AttemptLooks.load(), g_r14AttemptWaitedNs.load(), givenMs,
                            held ? 1 : 0);
                ++points;
            }
        }
    }
    ASSERT_EQ(330, points);
    ASSERT_EQ(330, good);
}

/* PR1140-FPM-DIALOG-CANCEL-CLEANUP-1 r12 (adversary 0616f786 A3 = ca447318 A1): a look with a positive deadline W = 150 ms
 * takes this process's hold at once and is then descheduled between the two waits for D ms (swept 0 to 300 ms in 25 ms
 * steps, through the seam), with the cross-process lock free. A lock taken after the deadline has passed does not
 * authorize: every D past W is refused in every trial; every D well inside it (D <= W - 50) is held (fastest of three
 * trials, so one host stall does not decide a point). Control: a 0 ms caller (a probe with no deadline to keep) still
 * takes a free lock after the same pause. */
static std::atomic<int> g_r12BetweenWaitsDelayMs{ 0 };
static void r12DelayBetweenWaits() { QThread::msleep(static_cast<unsigned long>(g_r12BetweenWaitsDelayMs.load())); }

TEST(GpuExportProof, R12AALockTakenAfterThePositiveDeadlineIsRefused)
{
    const int waitMs = 150;
    int points = 0;
    bool earlyHeld = true;
    bool lateRefused = true;
    fpmMapStateLockBetweenWaitsForTest() = &r12DelayBetweenWaits;
    for( int delayMs = 0; delayMs <= 300; delayMs += 25 )
    {
        g_r12BetweenWaitsDelayMs = delayMs;
        bool anyHeld = false;
        bool everyTrialRefused = true;
        for( int trial = 0; trial < 3; ++trial )
        {
            bool held = false;
            {
                const FpmMapStateLock look(waitMs);
                held = look.held();
            }
            if( held ) { anyHeld = true; everyTrialRefused = false; }
        }
        if( delayMs <= waitMs - 50 && !anyHeld ) earlyHeld = false;
        if( delayMs > waitMs && !everyTrialRefused ) lateRefused = false;
        ++points;
    }
    g_r12BetweenWaitsDelayMs = 50;
    bool probeHeld = false;
    {
        const FpmMapStateLock probe(0);
        probeHeld = probe.held();
    }
    fpmMapStateLockBetweenWaitsForTest() = nullptr;
    g_r12BetweenWaitsDelayMs = 0;
    ASSERT_EQ(13, points);
    ASSERT_TRUE(earlyHeld);
    ASSERT_TRUE(lateRefused);
    ASSERT_TRUE(probeHeld);
}

/* r12 fix iteration 1 (adversary 1e3caeb0 A1): the deadline is not rounded to whole milliseconds. A look with W = 20 ms
 * samples its remainder at W - 0.5 ms (a spin between the waits, no sleep, so no timer granularity: a whole-millisecond
 * clock reads 19 and leaves 1 ms, so the attempt is made), takes the free cross-process lock, and is then held up inside
 * the attempt (a spin through the after-attempt seam) until W + d, d swept from 0.1 to 0.9 ms in 0.1 ms steps (9 points,
 * the deadline's own millisecond). The lock was taken after the deadline: it is refused at every point, in every trial (a
 * whole-millisecond check reads W there and lets it through). The other side of the bound: a look whose attempt ends at
 * W - 5 ms is held (fastest of three trials). */
static QElapsedTimer g_r12LookClock;
static std::atomic<long long> g_r12SampleAtNs{ 0 };
static std::atomic<long long> g_r12AttemptEndsAtNs{ 0 };
static void r12SpinToSample()
{
    g_r12LookClock.start();
    while( g_r12LookClock.nsecsElapsed() < g_r12SampleAtNs.load() ) {}
}
static void r12SpinToAttemptEnd()
{
    while( g_r12LookClock.nsecsElapsed() < g_r12AttemptEndsAtNs.load() ) {}
}

TEST(GpuExportProof, R12BALockTakenWithinAMillisecondPastTheDeadlineIsRefused)
{
    const int waitMs = 20;
    const long long msNs = 1000000LL;
    int points = 0;
    bool lateRefused = true;
    g_r12SampleAtNs = waitMs * msNs - msNs / 2;
    fpmMapStateLockBetweenWaitsForTest() = &r12SpinToSample;
    fpmMapStateLockAfterAttemptForTest() = &r12SpinToAttemptEnd;
    for( int tenthMs = 1; tenthMs <= 9; ++tenthMs )
    {
        g_r12AttemptEndsAtNs = waitMs * msNs + tenthMs * ( msNs / 10 );
        for( int trial = 0; trial < 3; ++trial )
        {
            bool held = false;
            {
                const FpmMapStateLock look(waitMs);
                held = look.held();
            }
            if( held ) lateRefused = false;
        }
        ++points;
    }
    g_r12SampleAtNs = 10 * msNs;
    g_r12AttemptEndsAtNs = ( waitMs - 5 ) * msNs;
    bool insideHeld = false;
    for( int trial = 0; trial < 3 && !insideHeld; ++trial )
    {
        const FpmMapStateLock look(waitMs);
        insideHeld = look.held();
    }
    fpmMapStateLockBetweenWaitsForTest() = nullptr;
    fpmMapStateLockAfterAttemptForTest() = nullptr;
    ASSERT_EQ(9, points);
    ASSERT_TRUE(lateRefused);
    ASSERT_TRUE(insideHeld);
}

/* r12 (adversary 0616f786 A7): the proof store is out of reach when clip A's failing receipt arrives (the passing proof is
 * not visible: moved away), and the revocation's marker and settings writes both fail (the seam). The maps then change
 * and the run ends as a cancellation. When the store comes back with the old passing proof, nothing on disk revokes it,
 * so the run itself must keep the gate locked. */
TEST(GpuExportProof, R12AAReceiptRevocationThatPersistedNothingKeepsTheGateLocked)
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
    m.setDispatchHold([]() { return false; });
    std::atomic<unsigned long long> generation{ 7 };
    m.setMapStateGeneration([&]() { return generation.load(); });
    ASSERT_TRUE(m.verifyGpuExport(QStringLiteral("j1"), &error));
    ASSERT_TRUE(waitUntil([&]() { return !m.gpuVerificationRunning(); }));
    ASSERT_TRUE(m.gpuExportAllowed());

    ScopedEnvVar zeroGpu("MLVAPP_TEST_PROOF_ZERO_GPU", QByteArrayLiteral("1"));
    const QString proofPath = m.gpuProofPath();
    const QString away = proofPath + QStringLiteral(".r12-away");
    bool injected = false;
    QMetaObject::Connection firstReceipt = QObject::connect(&m.pool(), &BatchWorkerPool::jobEvent,
        [&](const QString &id, const QJsonObject &ev) {
            if( injected || id != QLatin1String(BatchManager::kProofGpuId) || ev.value(QStringLiteral("event")).toString() != QStringLiteral("gpu") )
                return;
            injected = true;
            ++generation;   /* the maps change after clip A's failing receipt */
            QJsonObject b = ev;
            b.insert(QStringLiteral("clip"), QStringLiteral("B"));
            emit m.pool().jobEvent(QString::fromLatin1(BatchManager::kProofGpuId), b);
        });
    ASSERT_TRUE(m.verifyGpuExport(QStringLiteral("j1"), &error));
    const bool movedAway = QFile::rename(proofPath, away);   /* the store is out of reach: the proof is not visible */
    gpu_export_proof::revocationWriteFailsForTest() = true;   /* neither the marker nor the settings can be written */
    const bool finished = waitUntil([&]() { return !m.gpuVerificationRunning(); });
    gpu_export_proof::revocationWriteFailsForTest() = false;
    QObject::disconnect(firstReceipt);
    const bool movedBack = QFile::rename(away, proofPath);   /* the store is back, with the old passing proof */
    const bool revokedOnDisk = gpu_export_proof::isRevoked(proofPath);
    const bool allowed = m.gpuExportAllowed();
    ASSERT_TRUE(movedAway);
    ASSERT_TRUE(finished);
    ASSERT_TRUE(injected);
    ASSERT_TRUE(movedBack);
    ASSERT_FALSE(revokedOnDisk);   /* control: nothing on disk revokes the old proof */
    ASSERT_FALSE(allowed);
    ASSERT_FALSE(m.cachedGpuGateSnapshot().allowed);
}

/* r12 (adversary 0616f786 A7 siblings BatchManager.cpp:1691, 1977, 1713, 1727): the setup fails (its scratch folder's name
 * is a file) while the proof store is out of reach (the passing proof moved away) and the revocation's writes fail (the
 * seam). Case 1: the maps change before the setup's completion (the persisted-revocation route); case 2: they do not (the
 * completion's own removal and revocation, invalidateGpuProofOnFailure). Either way, when the store comes back with the old
 * passing proof, the gate stays locked. */
TEST(GpuExportProof, R12BSetupRevocationThatPersistedNothingKeepsTheGateLocked)
{
    for( int changeCase = 0; changeCase < 2; ++changeCase )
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
        m.setDispatchHold([]() { return false; });
        std::atomic<int> calls{ 0 };
        std::atomic<bool> changeAtCompletion{ false };
        /* look 0: the start; look 1: the setup worker's revocation; look 2 on: the completion and later */
        m.setMapStateGeneration([&]() -> unsigned long long { return ( calls++ >= 2 && changeAtCompletion.load() ) ? 8 : 7; });
        ASSERT_TRUE(m.verifyGpuExport(QStringLiteral("j1"), &error));
        ASSERT_TRUE(waitUntil([&]() { return !m.gpuVerificationRunning(); }));
        ASSERT_TRUE(m.gpuExportAllowed());
        {
            QFile squat(QDir(scratchParent.path()).filePath(QStringLiteral(".mlvapp-gpu-proof")));
            ASSERT_TRUE(squat.open(QIODevice::WriteOnly));
            squat.write("x", 1);
        }
        const QString proofPath = m.gpuProofPath();
        const QString away = proofPath + QStringLiteral(".r12-away");
        const bool movedAway = QFile::rename(proofPath, away);
        gpu_export_proof::revocationWriteFailsForTest() = true;
        calls = 0;
        changeAtCompletion = changeCase == 0;
        const bool started = m.verifyGpuExport(QStringLiteral("j1"), &error);
        const bool finished = waitUntil([&]() { return !m.gpuVerificationRunning(); });
        gpu_export_proof::revocationWriteFailsForTest() = false;
        const bool movedBack = QFile::rename(away, proofPath);
        const bool revokedOnDisk = gpu_export_proof::isRevoked(proofPath);
        const bool allowed = m.gpuExportAllowed();
        /* the console harness's ASSERT takes no message: a failing case prints its number first */
        if( !movedAway || !started || !finished || !movedBack || revokedOnDisk || allowed )
            std::printf("R12BSetupRevocationThatPersistedNothingKeepsTheGateLocked case %d failed\n", changeCase);
        ASSERT_TRUE(movedAway);
        ASSERT_TRUE(started);
        ASSERT_TRUE(finished);
        ASSERT_TRUE(movedBack);
        ASSERT_FALSE(revokedOnDisk);
        ASSERT_FALSE(allowed);
    }
}

TEST(GpuExportProof, VerifyGpuExportEndToEndCancelLatchesAndSaveFailureKeepsErrorOverOlderProof)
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

    /* 3) Full uncancelled verification succeeds, writes valid proof, unlocks GPU, cleans scratch dir off UI thread. */
    lastStatus.clear();
    QMetaObject::Connection cOk = QObject::connect(&m, &BatchManager::gpuProofStatus,
        [&](const QString &s) { lastStatus = s; });
    ASSERT_TRUE(m.verifyGpuExport(QStringLiteral("j1"), &error));
    ASSERT_TRUE(waitUntil([&]() { return !m.gpuVerificationRunning(); }));
    QObject::disconnect(cOk);

    ASSERT_TRUE(lastStatus.contains(QStringLiteral("GPU export verified")));
    ASSERT_TRUE(m.lastGpuVerificationError().isEmpty());
    ASSERT_TRUE(m.gpuExportAllowed());
    GpuExportProof saved;
    ASSERT_TRUE(m.latestGpuProof(&saved));
    ASSERT_EQ(2, static_cast<int>(saved.dngFilesCompared));
    ASSERT_EQ(2, static_cast<int>(saved.gpuFramesTotal()));
    ASSERT_EQ(1, saved.clips.size());
    ASSERT_EQ(2, static_cast<int>(saved.clips.first().cpuFrames));
    ASSERT_EQ(2, static_cast<int>(saved.clips.first().dngFiles));
    ASSERT_TRUE(!QFileInfo::exists(QDir(scratchParent.path()).filePath(QStringLiteral(".mlvapp-gpu-proof"))));

    /* 4) Save failure WHILE an older valid proof ALREADY exists on disk:
     *    Must keep save-failure error visible in lastGpuVerificationError() and keep gpuExportAllowed() == false
     *    so BatchPanel never overwrites the error with "GPU verified" from the older proof on disk! */
#ifdef Q_OS_WIN
    {
        const std::wstring proofW = QDir::toNativeSeparators(m.gpuProofPath()).toStdWString();
        /* Hold open without FILE_SHARE_DELETE so atomic replace fails while the older valid file still exists. */
        HANDLE lockH = CreateFileW(proofW.c_str(), GENERIC_READ, FILE_SHARE_READ,
                                   nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        ASSERT_TRUE(lockH != INVALID_HANDLE_VALUE);
        lastStatus.clear();
        QMetaObject::Connection cSave = QObject::connect(&m, &BatchManager::gpuProofStatus,
            [&](const QString &s) { lastStatus = s; });
        ASSERT_TRUE(m.verifyGpuExport(QStringLiteral("j1"), &error));
        ASSERT_TRUE(waitUntil([&]() { return !m.gpuVerificationRunning(); }));
        QObject::disconnect(cSave);
        CloseHandle(lockH);

        ASSERT_TRUE(lastStatus.contains(QStringLiteral("NOT verified")));
        ASSERT_TRUE(lastStatus.contains(QStringLiteral("could not save proof")));
        ASSERT_TRUE(m.lastGpuVerificationError().contains(QStringLiteral("could not save proof")));
        QString why;
        ASSERT_TRUE(!m.gpuExportAllowed(&why));
        ASSERT_TRUE(why.contains(QStringLiteral("could not save proof")));

        /* Persistent revocation marker MUST survive restart (fresh BatchManager) even after the OS lock
         * on the older valid gpu-export-proof.json has been released! */
        ASSERT_TRUE(gpu_export_proof::isRevoked(m.gpuProofPath()));
        {
            BatchManager restarted(store.path());
            restarted.setGpuIdentityForTest(identity());
            QString restartWhy;
            ASSERT_TRUE(!restarted.gpuExportAllowed(&restartWhy));
            ASSERT_TRUE(restartWhy.contains(QStringLiteral("revoked")));
        }

        /* A subsequent successful verification clears the revocation marker and unlocks the gate again. */
        ASSERT_TRUE(m.verifyGpuExport(QStringLiteral("j1"), &error));
        ASSERT_TRUE(waitUntil([&]() { return !m.gpuVerificationRunning(); }));
        ASSERT_TRUE(m.lastGpuVerificationError().isEmpty());
        ASSERT_TRUE(!gpu_export_proof::isRevoked(m.gpuProofPath()));
        ASSERT_TRUE(m.gpuExportAllowed());
        {
            BatchManager restarted(store.path());
            restarted.setGpuIdentityForTest(identity());
            ASSERT_TRUE(restarted.gpuExportAllowed());
        }
    }
#else
    {
        QFile::remove(m.gpuProofPath());
        ASSERT_TRUE(QDir(store.path()).mkdir(QStringLiteral("gpu-export-proof.json")));
        lastStatus.clear();
        QMetaObject::Connection cSave = QObject::connect(&m, &BatchManager::gpuProofStatus,
            [&](const QString &s) { lastStatus = s; });
        ASSERT_TRUE(m.verifyGpuExport(QStringLiteral("j1"), &error));
        ASSERT_TRUE(waitUntil([&]() { return !m.gpuVerificationRunning(); }));
        QObject::disconnect(cSave);

        ASSERT_TRUE(lastStatus.contains(QStringLiteral("could not save proof")));
        ASSERT_TRUE(m.lastGpuVerificationError().contains(QStringLiteral("could not save proof")));
        ASSERT_TRUE(gpu_export_proof::isRevoked(m.gpuProofPath()));
        ASSERT_TRUE(!m.gpuExportAllowed());
        ASSERT_TRUE(QDir(store.path()).rmdir(QStringLiteral("gpu-export-proof.json")));
        {
            BatchManager restarted(store.path());
            restarted.setGpuIdentityForTest(identity());
            QString restartWhy;
            ASSERT_TRUE(!restarted.gpuExportAllowed(&restartWhy));
            ASSERT_TRUE(restartWhy.contains(QStringLiteral("revoked")));
        }
    }
#endif
    /* 5) Secondary QSettings revocation fallback: even when the sibling .revoked file cannot be written
     *    (e.g. read-only proof dir or blocked path), QSettings persists the revocation across restart
     *    until a new passing proof successfully saves! */
    {
        QTemporaryDir roStore;
        ASSERT_TRUE(roStore.isValid());
        const QString proofPath = QDir(roStore.path()).filePath(QStringLiteral("gpu-export-proof.json"));
        const QString markerPath = gpu_export_proof::revocationMarkerPath(proofPath);
        ASSERT_TRUE(passingProof().save(proofPath, &error));
        {
            BatchManager before(roStore.path());
            before.setGpuIdentityForTest(identity());
            ASSERT_TRUE(before.gpuExportAllowed());
        }
        /* Block sibling marker path with a directory so file write fails, exercising QSettings fallback. */
        ASSERT_TRUE(QDir().mkdir(markerPath));
        QString revokeErr;
        ASSERT_TRUE(gpu_export_proof::writeRevocationMarker(proofPath, QStringLiteral("proof dir read-only"), &revokeErr));
        ASSERT_TRUE(QDir().rmdir(markerPath));
        ASSERT_TRUE(!QFileInfo::exists(markerPath)); /* NO sibling file on disk — ONLY QSettings! */
        ASSERT_TRUE(gpu_export_proof::isRevoked(proofPath));
        {
            BatchManager restarted(roStore.path());
            restarted.setGpuIdentityForTest(identity());
            QString restartWhy;
            ASSERT_TRUE(!restarted.gpuExportAllowed(&restartWhy));
            ASSERT_TRUE(restartWhy.contains(QStringLiteral("revoked")));
        }
        /* Saving a new passing proof clears QSettings revocation and unlocks the gate again. */
        ASSERT_TRUE(passingProof().save(proofPath, &error));
        ASSERT_TRUE(!gpu_export_proof::isRevoked(proofPath));
        {
            BatchManager unlocked(roStore.path());
            unlocked.setGpuIdentityForTest(identity());
            ASSERT_TRUE(unlocked.gpuExportAllowed());
        }
    }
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
        QString smErr;
        ASSERT_TRUE(sm.loadQueue(&smErr));
        ASSERT_TRUE(passingProof().save(sm.gpuProofPath(), &smErr));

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
        ASSERT_TRUE(after.hasProof);
        ASSERT_EQ(24, static_cast<int>(after.filesCompared));
        ASSERT_EQ(24, static_cast<int>(after.gpuFramesTotal));

        /* Setup failure on re-verification MUST fail closed: remove prior proof on disk and lock out
         * both cachedGpuGateSnapshot() and gpuExportAllowed()! */
        ASSERT_TRUE(sm.addJob(cdngTestJob(QStringLiteral("j_reverify"), outDir.path()), 2, &smErr, false));
        sm.setGpuProofScratchParentForTest(QStringLiteral("//fileserver/share/scratch"));
        ASSERT_TRUE(sm.verifyGpuExport(QStringLiteral("j_reverify"), &smErr));
        ASSERT_TRUE(waitUntil([&]() { return !sm.gpuVerificationRunning(); }));
        ASSERT_TRUE(!QFileInfo::exists(sm.gpuProofPath()));
        ASSERT_TRUE(gpu_export_proof::isRevoked(sm.gpuProofPath()));
        ASSERT_TRUE(!sm.cachedGpuGateSnapshot().allowed);
        ASSERT_TRUE(!sm.gpuExportAllowed());
        ASSERT_TRUE(sm.lastGpuVerificationError().contains(QStringLiteral("network")));

        /* Setup failure when NO proof file existed still writes persistent QSettings revocation
         * (independent of the sibling .revoked file)! */
        QTemporaryDir absentStore;
        ASSERT_TRUE(absentStore.isValid());
        BatchManager am(absentStore.path());
        am.setGpuIdentityForTest(identity());
        am.setGpuProofScratchParentForTest(QStringLiteral("//fileserver/share/scratch"));
        QString amErr;
        ASSERT_TRUE(am.loadQueue(&amErr));
        ASSERT_TRUE(am.addJob(cdngTestJob(QStringLiteral("j_absent"), outDir.path()), 2, &amErr, false));
        ASSERT_TRUE(!QFileInfo::exists(am.gpuProofPath()));
        ASSERT_TRUE(am.verifyGpuExport(QStringLiteral("j_absent"), &amErr));
        ASSERT_TRUE(waitUntil([&]() { return !am.gpuVerificationRunning(); }));
        const QString absentMarker = gpu_export_proof::revocationMarkerPath(am.gpuProofPath());
        QFile::remove(absentMarker);
        ASSERT_TRUE(!QFileInfo::exists(absentMarker));
        ASSERT_TRUE(gpu_export_proof::isRevoked(am.gpuProofPath()));
    }
}

TEST(GpuExportProof, ZeroGpuFramesTelemetryRevokesOlderProofEvenIfCancelledBeforeStageExit)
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

    /* End-to-end: start with an existing passing proof on disk, receive GPU telemetry with
     * frames=10, gpuFrames=0, cancel BEFORE stage completion, and confirm the gate stays closed
     * both immediately and across restart! */
    QString error;
    const QString proofPath = QDir(store.path()).filePath(QStringLiteral("gpu-export-proof.json"));
    ASSERT_TRUE(passingProof().save(proofPath, &error));

    BatchManager m(store.path());
    m.setGpuIdentityForTest(identity());
    m.setGpuProofScratchParentForTest(scratchParent.path());
    ASSERT_TRUE(m.loadQueue(&error));
    ASSERT_TRUE(m.gpuExportAllowed());
    ASSERT_TRUE(m.addJob(cdngTestJob(QStringLiteral("j_zero_gpu"), outDir.path()), 2, &error, false));

    bool sawZeroGpuEvent = false;
    bool revokedBeforeCancel = false;
    bool oldProofRemovedBeforeCancel = false;
    QMetaObject::Connection conn = QObject::connect(&m.pool(), &BatchWorkerPool::jobEvent,
        [&](const QString &id, const QJsonObject &ev) {
            if( id == QLatin1String(BatchManager::kProofGpuId)
             && ev.value(QStringLiteral("event")).toString() == QStringLiteral("gpu") )
            {
                sawZeroGpuEvent = true;
                /* Revocation MUST already be persisted on disk BEFORE cancelGpuVerification() is called. */
                revokedBeforeCancel = gpu_export_proof::isRevoked(m.gpuProofPath())
                                   && QFileInfo::exists(gpu_export_proof::revocationMarkerPath(m.gpuProofPath()));
                oldProofRemovedBeforeCancel = !QFileInfo::exists(m.gpuProofPath());
                m.cancelGpuVerification();
            }
        });

    ASSERT_TRUE(m.verifyGpuExport(QStringLiteral("j_zero_gpu"), &error));
    ASSERT_TRUE(waitUntil([&]() { return !m.gpuVerificationRunning(); }));
    QObject::disconnect(conn);

    ASSERT_TRUE(sawZeroGpuEvent);
    ASSERT_TRUE(revokedBeforeCancel);
    ASSERT_TRUE(oldProofRemovedBeforeCancel);
    ASSERT_TRUE(!m.gpuExportAllowed());
    ASSERT_TRUE(!m.lastGpuVerificationError().isEmpty());

    /* Fresh BatchManager (simulated app restart) MUST stay locked out! */
    BatchManager restarted(store.path());
    restarted.setGpuIdentityForTest(identity());
    ASSERT_TRUE(!restarted.gpuExportAllowed());
}
