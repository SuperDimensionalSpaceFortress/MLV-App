/* IN-APP-BATCH-GPU-EXPORT-GATE-1: the proof that unlocks GPU CDNG export in the batch queue.
 *
 *  - two identical trees pass; one differing byte, or a file on one side only, fails;
 *  - a run where the GPU produced no frames proves nothing and fails;
 *  - a proof is valid only for the identity that produced it (app, backend, GPU, driver);
 *  - a proof file without its counters (or with negative counters) reads back as failed, never clean;
 *  - nvidia-smi output parses, including names with commas;
 *  - the CPU reference child never inherits the GPU switches; the GPU child gets both;
 *  - the engine's GPU_EXPORT line becomes a "gpu" event;
 *  - BatchManager falls back to CPU with a clear reason when no valid proof exists or scope is invalidated;
 *  - BatchManager schedules at most 1 GPU job at a time (while non-GPU jobs can use other free slots)
 *    and BatchWorkerPool refuses a second concurrent GPU child;
 *  - BatchManager::verifyGpuExport enforces idle-queue, CDNG-only, complete-identity and read-only guards. */

#include "../common/minitest.h"

#include "../../platform/qt/AutomationSettings.h"
#include "../../platform/qt/BatchManager.h"
#include "../../platform/qt/BatchWorkerPool.h"
#include "../../platform/qt/GpuExportProof.h"
#include "../../src/batch/BatchProgressJson.h"

#include <QCoreApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QHash>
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
    ASSERT_TRUE(why.contains(QStringLiteral("GPU changed")));

    GpuExportIdentity newDll = identity();
    newDll.reconDllSha256 = QStringLiteral("dd");
    ASSERT_TRUE(!p.validFor(newDll, &why));
    ASSERT_TRUE(why.contains(QStringLiteral("CUDA backend")));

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

    QJsonObject negative = passingProof().toJson();
    negative.insert(QStringLiteral("mismatchedCount"), -1);
    GpuExportProof tampered;
    ASSERT_TRUE(GpuExportProof::fromJson(negative, &tampered, &error));
    ASSERT_TRUE(!tampered.passed());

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
    BatchProgressJson::resetForTests();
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

TEST(GpuExportProof, BatchManagerFallsBackToCpuWithClearReasonWhenProofMissingOrInvalidated)
{
    ScopedSettings settings;
    ScopedEnvVar sleeper("MLVAPP_TEST_BATCH_SLEEPER", QByteArrayLiteral("env_exit"));
    /* Even if the parent shell set GPU env vars, a fallback job must strip them from the child. */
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

    /* Case 1: no proof file on disk -> runs on CPU with clear reason. */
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

    /* Case 2: valid proof saved, then driver version changes -> invalidated, falls back to CPU naming driver. */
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

TEST(GpuExportProof, BatchManagerSchedulesAtMostOneGpuJobAtATime)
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
    QObject::connect(&m.pool(), &BatchWorkerPool::jobEvent, [&](const QString &id, const QJsonObject &ev) {
        if( ev.value(QStringLiteral("event")).toString() == QStringLiteral("test_env") )
            observedGpuEnv.insert(id, ev.value(QStringLiteral("gpuExport")).toString()
                                      + QStringLiteral("|")
                                      + ev.value(QStringLiteral("gpuTrusted")).toString());
    });

    /* Queue two GPU jobs and one CPU job with 2 worker slots. */
    ASSERT_TRUE(m.addJob(cdngTestJob(QStringLiteral("g1"), outDir.path()), 10, &error, true));
    ASSERT_TRUE(m.addJob(cdngTestJob(QStringLiteral("g2"), outDir.path()), 10, &error, true));
    ASSERT_TRUE(m.addJob(cdngTestJob(QStringLiteral("c1"), outDir.path()), 10, &error, false));

    m.startQueue();
    ASSERT_TRUE(waitUntil([&]() {
        return observedGpuEnv.contains(QStringLiteral("g1"))
            && observedGpuEnv.contains(QStringLiteral("c1"));
    }));

    /* g1 runs on GPU, c1 runs concurrently on CPU, and g2 waits Queued (only 1 GPU job at a time). */
    ASSERT_EQ(2, m.pool().runningCount());
    ASSERT_EQ(1, m.pool().runningGpuCount());
    ASSERT_TRUE(m.pool().isRunningGpu(QStringLiteral("g1")));
    ASSERT_TRUE(!m.pool().isRunningGpu(QStringLiteral("c1")));
    ASSERT_TRUE(!m.pool().isRunning(QStringLiteral("g2")));
    ASSERT_EQ(std::string("1|1"), observedGpuEnv.value(QStringLiteral("g1")).toStdString());
    ASSERT_EQ(std::string("|"), observedGpuEnv.value(QStringLiteral("c1")).toStdString());

    const QueuedJob *g2 = findQueuedJob(m, QStringLiteral("g2"));
    ASSERT_TRUE(g2 != nullptr);
    ASSERT_TRUE(g2->state == QueuedJobState::Queued);

    /* Defense-in-depth: BatchWorkerPool::start itself refuses a second concurrent GPU child. */
    QString poolError;
    ASSERT_TRUE(!m.pool().start(QStringLiteral("extra_gpu"), m.store().jobFilePath(QStringLiteral("g2")), true, &poolError));
    ASSERT_TRUE(poolError.contains(QStringLiteral("GPU")));

    /* Once g1 finishes, g2 automatically takes the GPU slot. */
    m.cancelJob(QStringLiteral("g1"));
    ASSERT_TRUE(waitUntil([&]() {
        return observedGpuEnv.contains(QStringLiteral("g2"));
    }));
    ASSERT_EQ(1, m.pool().runningGpuCount());
    ASSERT_TRUE(m.pool().isRunningGpu(QStringLiteral("g2")));
    ASSERT_EQ(std::string("1|1"), observedGpuEnv.value(QStringLiteral("g2")).toStdString());

    m.cancelAll();
    ASSERT_TRUE(waitUntil([&]() { return m.pool().runningCount() == 0; }));
}

TEST(GpuExportProof, VerifyGpuExportEnforcesPreconditions)
{
    ScopedSettings settings;
    QTemporaryDir store;
    QTemporaryDir outDir;
    ASSERT_TRUE(store.isValid() && outDir.isValid());

    BatchManager m(store.path());
    QString error;
    ASSERT_TRUE(m.loadQueue(&error));
    ASSERT_TRUE(m.addJob(cdngTestJob(QStringLiteral("j1"), outDir.path()), 10, &error, false));

    /* Missing/incomplete identity refuses before launching anything. */
    GpuExportIdentity noDll = identity();
    noDll.reconDllSha256.clear();
    m.setGpuIdentityForTest(noDll);
    ASSERT_TRUE(!m.verifyGpuExport(QStringLiteral("j1"), &error));
    ASSERT_TRUE(error.contains(QStringLiteral("CUDA backend")));

    GpuExportIdentity noGpu = identity();
    noGpu.gpuName.clear();
    m.setGpuIdentityForTest(noGpu);
    ASSERT_TRUE(!m.verifyGpuExport(QStringLiteral("j1"), &error));
    ASSERT_TRUE(error.contains(QStringLiteral("NVIDIA GPU")));

    /* Non-existent job id is refused. */
    m.setGpuIdentityForTest(identity());
    ASSERT_TRUE(!m.verifyGpuExport(QStringLiteral("missing"), &error));
    ASSERT_TRUE(error.contains(QStringLiteral("CinemaDNG")));

    /* Read-only second window refuses verification. */
    BatchManager second(store.path());
    ASSERT_TRUE(!second.loadQueue(&error));
    ASSERT_TRUE(second.readOnly());
    error.clear();
    ASSERT_TRUE(!second.verifyGpuExport(QStringLiteral("j1"), &error));
    ASSERT_TRUE(error.contains(QStringLiteral("another MLV App window")));
}
