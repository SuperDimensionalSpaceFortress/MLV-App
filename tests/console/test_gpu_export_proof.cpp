/* IN-APP-BATCH-GPU-EXPORT-GATE-1: the proof that unlocks GPU CDNG export in the batch queue.
 *
 *  - two identical trees pass; one differing byte, or a file on one side only, fails;
 *  - a run where the GPU produced no frames proves nothing and fails;
 *  - a proof is valid only for the identity that produced it (app, backend, GPU, driver);
 *  - a proof file without its counters reads back as failed, never clean;
 *  - nvidia-smi output parses, including names with commas;
 *  - the CPU reference child never inherits the GPU switches; the GPU child gets both;
 *  - the engine's GPU_EXPORT line becomes a "gpu" event. */

#include "../common/minitest.h"

#include "../../platform/qt/BatchWorkerPool.h"
#include "../../platform/qt/GpuExportProof.h"
#include "../../src/batch/BatchProgressJson.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonObject>
#include <QProcessEnvironment>
#include <QTemporaryDir>

#include <string>

namespace {

void writeFile(const QString &path, const QByteArray &bytes)
{
    QDir().mkpath(QFileInfo(path).absolutePath());
    QFile f(path);
    if( f.open(QIODevice::WriteOnly) ) f.write(bytes);
}

GpuExportIdentity identity()
{
    GpuExportIdentity id;
    id.appSha256 = QStringLiteral("aa");
    id.reconDllPath = QStringLiteral("C:/MLVApp/igpu_recon_cuda.dll");
    id.reconDllSha256 = QStringLiteral("bb");
    id.gpuName = QStringLiteral("NVIDIA GeForce RTX 4090");
    id.driverVersion = QStringLiteral("566.36");
    return id;
}

GpuExportProof passingProof()
{
    GpuExportProof p;
    p.identity = identity();
    p.cpuExitCode = 0;
    p.gpuExitCode = 0;
    p.filesCompared = 24;
    p.mismatchedCount = 0;
    p.missingCount = 0;
    GpuExportProofClip c;
    c.clip = QStringLiteral("M16-1327");
    c.frames = 24;
    c.gpuFrames = 24;
    p.clips << c;
    return p;
}

QJsonObject gpuEvent(qint64 gpuFrames, qint64 frames)
{
    QJsonObject o;
    o.insert(QStringLiteral("event"), QStringLiteral("gpu"));
    o.insert(QStringLiteral("clip"), QStringLiteral("A"));
    o.insert(QStringLiteral("gpuFrames"), static_cast<double>(gpuFrames));
    o.insert(QStringLiteral("frames"), static_cast<double>(frames));
    return o;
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
    p.addGpuEvent(gpuEvent(2, 2));
    QString error;
    ASSERT_TRUE(p.compareTrees(cpu, gpu, &error));
    ASSERT_EQ(2, static_cast<int>(p.filesCompared));
    ASSERT_EQ(1, static_cast<int>(p.mismatchedCount));
    ASSERT_EQ(std::string("A/A_000002.dng"), p.mismatched.value(0).toStdString());
    ASSERT_TRUE(!p.passed());

    writeFile(gpu + QStringLiteral("/A/A_000002.dng"), QByteArray(5000, 'y'));
    GpuExportProof again;
    again.cpuExitCode = 0;
    again.gpuExitCode = 0;
    again.addGpuEvent(gpuEvent(2, 2));
    ASSERT_TRUE(again.compareTrees(cpu, gpu, &error));
    ASSERT_EQ(0, static_cast<int>(again.mismatchedCount));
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
    p.addGpuEvent(gpuEvent(2, 2));
    QString error;
    ASSERT_TRUE(p.compareTrees(cpu, gpu, &error));
    ASSERT_EQ(1, static_cast<int>(p.missingCount));
    ASSERT_TRUE(!p.passed());
}

TEST(GpuExportProof, NoGpuFramesOrAFailedRunProvesNothing)
{
    GpuExportProof p = passingProof();
    ASSERT_TRUE(p.passed());
    p.clips.first().gpuFrames = 0;
    QString why;
    ASSERT_TRUE(!p.passed(&why));
    ASSERT_TRUE(why.contains(QStringLiteral("no frames")));

    GpuExportProof failedGpu = passingProof();
    failedGpu.gpuExitCode = 4;
    ASSERT_TRUE(!failedGpu.passed());
    GpuExportProof failedCpu = passingProof();
    failedCpu.cpuExitCode = -1;
    ASSERT_TRUE(!failedCpu.passed());
    GpuExportProof empty = passingProof();
    empty.filesCompared = 0;
    ASSERT_TRUE(!empty.passed());
}

TEST(GpuExportProof, ValidOnlyForTheIdentityThatProducedIt)
{
    const GpuExportProof p = passingProof();
    QString why;
    ASSERT_TRUE(p.validFor(identity(), &why));

    GpuExportIdentity newApp = identity();
    newApp.appSha256 = QStringLiteral("cc");
    ASSERT_TRUE(!p.validFor(newApp, &why));
    ASSERT_TRUE(why.contains(QStringLiteral("updated")));

    GpuExportIdentity newDriver = identity();
    newDriver.driverVersion = QStringLiteral("572.16");
    ASSERT_TRUE(!p.validFor(newDriver, &why));
    ASSERT_TRUE(why.contains(QStringLiteral("driver")));

    GpuExportIdentity newGpu = identity();
    newGpu.gpuName = QStringLiteral("NVIDIA GeForce RTX 5090");
    ASSERT_TRUE(!p.validFor(newGpu, &why));

    GpuExportIdentity newDll = identity();
    newDll.reconDllSha256 = QStringLiteral("dd");
    ASSERT_TRUE(!p.validFor(newDll, &why));

    GpuExportIdentity noGpu = identity();
    noGpu.gpuName.clear();
    ASSERT_TRUE(!p.validFor(noGpu, &why));

    GpuExportIdentity movedDll = identity();
    movedDll.reconDllPath = QStringLiteral("D:/elsewhere/igpu_recon_cuda.dll");
    ASSERT_TRUE(p.validFor(movedDll, &why));
}

TEST(GpuExportProof, RoundTripsAndAProofWithoutCountersIsFailed)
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

    QJsonObject stripped = passingProof().toJson();
    stripped.remove(QStringLiteral("mismatchedCount"));
    GpuExportProof partial;
    ASSERT_TRUE(GpuExportProof::fromJson(stripped, &partial, &error));
    ASSERT_TRUE(!partial.passed());

    QJsonObject wrongSchema = passingProof().toJson();
    wrongSchema.insert(QStringLiteral("schema"), QStringLiteral("something-else/1"));
    ASSERT_TRUE(!GpuExportProof::fromJson(wrongSchema, &partial, &error));
}

TEST(GpuExportProof, ParsesNvidiaSmi)
{
    QString name, driver;
    ASSERT_TRUE(gpu_export_proof::parseNvidiaSmi("NVIDIA GeForce RTX 4090, 566.36\r\nNVIDIA RTX A2000, 566.36\r\n", &name, &driver));
    ASSERT_EQ(std::string("NVIDIA GeForce RTX 4090"), name.toStdString());
    ASSERT_EQ(std::string("566.36"), driver.toStdString());
    ASSERT_TRUE(gpu_export_proof::parseNvidiaSmi("Quadro RTX 4000, Mobile, 551.78\n", &name, &driver));
    ASSERT_EQ(std::string("Quadro RTX 4000, Mobile"), name.toStdString());
    ASSERT_TRUE(!gpu_export_proof::parseNvidiaSmi("", &name, &driver));
    ASSERT_TRUE(!gpu_export_proof::parseNvidiaSmi("NVIDIA-SMI has failed\n", &name, &driver));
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
    const QJsonObject o = BatchProgressJson::translate(QStringLiteral("[BATCH] GPU_EXPORT My Clip gpuFrames=96 frames=96\n"));
    ASSERT_EQ(std::string("gpu"), o.value(QStringLiteral("event")).toString().toStdString());
    ASSERT_EQ(std::string("My Clip"), o.value(QStringLiteral("clip")).toString().toStdString());
    ASSERT_EQ(96, o.value(QStringLiteral("gpuFrames")).toInt());
    ASSERT_EQ(96, o.value(QStringLiteral("frames")).toInt());

    GpuExportProof p;
    p.addGpuEvent(o);
    p.addGpuEvent(QJsonObject{ { QStringLiteral("event"), QStringLiteral("done") } });
    ASSERT_EQ(1, p.clips.size());
    ASSERT_EQ(96, static_cast<int>(p.gpuFramesTotal()));
}
