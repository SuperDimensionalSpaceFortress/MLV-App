// PLAYBACK-BACKEND-SETTING-UI-1: playback_backend::applyAtStartup and profilingPresetChanged (PlaybackBackend.cpp) through
// the real CrashForensics environment code and the real llrawproc loader: the in-process fake backend stands in for a usable
// CUDA device; without it the loader really attempts igpu_recon_cuda.dll (unavailable on the board VM and CI).
#include "../common/minitest.h"

#include "../../platform/qt/AutomationSettings.h"
#include "../../platform/qt/CrashForensics.h"
#include "../../platform/qt/DetachedThread.h"
#include "../../platform/qt/GpuCardIdentity.h"
#include "../../platform/qt/GpuDebayer.h"
#include "../../platform/qt/GpuDeviceLossBreaker.h"
#include "../../platform/qt/GpuDeviceLossBreakerCore.h"
#include "../../platform/qt/GpuFieldTelemetry.h"
#include "../../platform/qt/PlaybackBackend.h"
#include "../../src/mlv/llrawproc/llrawproc.h"

#include <QByteArray>
#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QElapsedTimer>
#include <QList>
#include <QSettings>
#include <QString>
#include <QStringList>
#include <QUuid>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <future>
#include <limits>
#include <thread>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

extern "C" int llrpInstallFakeGpuPlaybackReconBackendForTesting(int install);
extern "C" int llrpResetGpuExportBackendForTesting(void);
extern "C" int llrpGpuExportBackendAttemptedForTesting(void);
extern "C" int llrpSetGpuReconCreateForTesting(void *(*create)(const char *backend_name));
extern "C" int llrpNoteReleasedCudaErrorForTesting(int channel, int code);
extern "C" void llrpHoldGpuReconBackendMutexForTesting(int hold);
extern "C" void llrpSetGpuReconLockSliceForTesting(int (*slice)(unsigned slice));
extern "C" void llrpSetGpuReconLockWaitForTesting(void (*wait)(unsigned slice));   // r21 (Grok CoS G8)
extern "C" void llrpSetGpuReconLockBackstopMsForTesting(unsigned long ms);
extern "C" long llrpGpuReconLockBusySlicesForTesting(void);
extern "C" unsigned long llrpGpuReconLockLastTimeoutMsForTesting(void);   // r21 (adversary 48141834:A1)
extern "C" int llrpGpuExportBackendReleasesForTesting(void);              // r22 (adversary 25cc9c1e:A1)
extern "C" int llrpGpuExportBackendUnavailableForTesting(void);
extern "C" int llrpSetGpuReconDestroyForTesting(void (*destroy)(void *backend));   // PLAYBACK-BACKEND-STARTUP-LOSS-CLIP-KEY-1 r5
extern "C" void llrpFakeGpuBackendNoteCudaErrorForTesting(int channel, int cuda_code, const char *name, const char *site);
extern "C" long llrpFakeGpuBackendCudaErrorsPendingForTesting(int channel, unsigned long long *dropped_total);
extern "C" int llrpSetGpuReconCreateForTestingFakeErrors(int mode);   // r5 pass 1 (c32d2535:A3), pass 2 (69460492:A2)
extern "C" int llrpNoteReleasedCudaDropsForTesting(int channel, unsigned long long dropped);    // r5 pass 1 (c32d2535:A2)
extern "C" long llrpFakeGpuBackendLockedErrorCallsForTesting(int reset);                       // r7 (4b0306a5:A1)
extern "C" void llrpSetGpuExportLookupHookForTesting(void (*hook)(const char *name));          // r8 (301908d5:A1)
extern "C" long llrpGpuExportLookupsMadeForTesting(int reset);                                  // r8 (301908d5:A1)

#define ASSERT_QSTR_EQ(EXPECTED, ACTUAL) \
    ASSERT_EQ(std::string(QString(EXPECTED).toStdString()), std::string(QString(ACTUAL).toStdString()))

namespace
{

const char *const kBackendRows[][3] = {
    { "MLVAPP_EXPERIMENTAL_GL_WINDOW_VIEWPORT", "MLVAPP_EXPERIMENTAL_GL_WINDOW_VIEWPORT_GUI_MANAGED", "1" },
    { "MLVAPP_EXPERIMENTAL_GPU_PROCESSING", "MLVAPP_EXPERIMENTAL_GPU_PROCESSING_GUI_MANAGED", "1" },
    { "MLVAPP_GPU_PLAYBACK_RECON", "MLVAPP_GPU_PLAYBACK_RECON_GUI_MANAGED", "1" },
    { "MLVAPP_GPU_PLAYBACK_RECON_BACKEND", "MLVAPP_GPU_PLAYBACK_RECON_BACKEND_GUI_MANAGED", "cuda" },
    { "MLVAPP_EXPERIMENTAL_GPU_PLAYBACK_RECON_TEXTURE_PRESENT", "MLVAPP_EXPERIMENTAL_GPU_PLAYBACK_RECON_TEXTURE_PRESENT_GUI_MANAGED", "1" },
    { "MLVAPP_EXPERIMENTAL_GPU_AMAZE_DEBAYER", "MLVAPP_EXPERIMENTAL_GPU_AMAZE_DEBAYER_GUI_MANAGED", "1" },
    { "MLVAPP_EXPERIMENTAL_GPU_AMAZE_TEXTURE_PRESENT", "MLVAPP_EXPERIMENTAL_GPU_AMAZE_TEXTURE_PRESENT_GUI_MANAGED", "1" },
};

const char *const kPresetOnly[] = {
    "MLVAPP_PLAYBACK_PHASE3_UNATTENDED", "MLVAPP_PLAYBACK_QUALITY_MODE", "MLVAPP_PLAYBACK_SCALE_FACTOR", "GOMP_SPINCOUNT",
};

QList<QByteArray> allNames()
{
    QList<QByteArray> names;
    for (const auto &row : kBackendRows) names << row[0] << row[1];
    for (const char *name : kPresetOnly) names << name << QByteArray(name) + "_GUI_MANAGED";
    names << "MLVAPP_EXPERIMENTAL_GL_VIEWPORT" << "MLVAPP_EXPERIMENTAL_GL_VIEWPORT_GUI_MANAGED" << "MLVAPP_EXPERIMENTAL_GPU_DEBAYER";
    // r2: the loader's other backend-name and DLL-path sources (llrawproc_gpu_recon_backend_name / _dll_path)
    names << "MLVAPP_GPU_RECON_BACKEND" << "MLVAPP_GPU_EXPORT_BACKEND" << "MLVAPP_GPU_PLAYBACK_RECON_DLL"
          << "MLVAPP_GPU_RECON_DLL" << "MLVAPP_GPU_EXPORT_DLL";
    // r18 (adversary 383db220:A4): the raw worker's own CUDA switch is an explicit request now; an earlier test's value must not
    // turn these starts unmanaged
    names << "MLVAPP_GPU_EXPORT" << "MLVAPP_GPU_EXPORT_TRUSTED";
    return names;
}

// r2 (adversary A1 on d1312e56, key3 H6): igpu_recon_cuda.cu igpu_recon_create's own name rule (NULL or exactly "cuda",
// else NULL before any device call), then a device answer in place of cudaGetDeviceCount. Only the DLL load and the device
// detection are seamed: the name is whatever llrawproc's real resolution hands to create.
std::vector<std::string> g_createdNames;
bool g_cudaDevicePresent = true;
char g_cudaBackendSentinel;

void *createLikeTheCudaDll(const char *backendName)
{
    g_createdNames.push_back(backendName ? std::string(backendName) : std::string("<null>"));
    if (backendName && std::strcmp(backendName, "cuda") != 0) return nullptr;   // igpu_recon_cuda.cu:1537
    return g_cudaDevicePresent ? &g_cudaBackendSentinel : nullptr;
}

// Declared after Scope, so it is torn down first: the loader drops the seamed backend before the seam goes.
struct CudaDllScope
{
    explicit CudaDllScope(bool devicePresent)
    {
        g_createdNames.clear();
        g_cudaDevicePresent = devicePresent;
        llrpSetGpuReconCreateForTesting(createLikeTheCudaDll);
    }
    ~CudaDllScope()
    {
        llrpResetGpuExportBackendForTesting();
        llrpSetGpuReconCreateForTesting(nullptr);
        g_createdNames.clear();
        g_cudaDevicePresent = true;
    }
};

std::string createdNames()
{
    std::string out;
    for (const std::string &name : g_createdNames) out += "[" + name + "]";
    return out;
}

// Clears every variable the backend can touch for the test and restores the process environment afterwards; isolates the
// settings store; resets the loader, the fake and the suppression flag both ways.
struct Scope
{
    struct Entry { QByteArray name; bool wasSet; QByteArray value; };
    QList<Entry> saved;
    QString dir;

    Scope()
    {
        for (const QByteArray &name : allNames())
        {
            saved.append({name, qEnvironmentVariableIsSet(name.constData()), qgetenv(name.constData())});
            qunsetenv(name.constData());
        }
        llrpSetGpuCudaSuppressed(0);
        llrpResetGpuExportBackendForTesting();
        // Default to deterministic "no hardware OpenGL GPU" inside Scope so existing CUDA-miss -> CPU
        // tests behave identically across dev hosts (with GPUs) and headless CI; OpenGL tests explicitly
        // override this probe to test Auto -> OpenGL and OpenGL -> CPU paths.
        playback_backend::setOpenGlProbeForTesting([](QString *reason) {
            if (reason) *reason = QString::fromLatin1(playback_backend::kReasonNoHardwareOpenGl);
            return playback_backend::Probe::OpenGl::Unavailable;
        });
        dir = QDir::tempPath() + QStringLiteral("/mlvapp-playback-backend-apply-") + QUuid::createUuid().toString(QUuid::WithoutBraces);
        automation_settings::isolate(dir);
    }
    ~Scope()
    {
        playback_backend::setOpenGlProbeForTesting(nullptr);
        automation_settings::releaseForTest();
        QDir(dir).removeRecursively();
        llrpInstallFakeGpuPlaybackReconBackendForTesting(0);
        llrpResetGpuExportBackendForTesting();
        llrpSetGpuCudaSuppressed(0);
        for (const Entry &e : saved)
        {
            if (e.wasSet) qputenv(e.name.constData(), e.value);
            else qunsetenv(e.name.constData());
        }
    }
};

void setAllBackendRowsMarked()
{
    for (const auto &row : kBackendRows)
    {
        qputenv(row[0], QByteArray(row[2]));
        qputenv(row[1], QByteArrayLiteral("1"));
    }
}

void assertBackendRows(bool set)
{
    for (const auto &row : kBackendRows)
    {
        if (set)
        {
            ASSERT_EQ(std::string(row[2]), qgetenv(row[0]).toStdString());
            ASSERT_EQ(std::string("1"), qgetenv(row[1]).toStdString());
        }
        else
        {
            ASSERT_FALSE(qEnvironmentVariableIsSet(row[0]));
            ASSERT_FALSE(qEnvironmentVariableIsSet(row[1]));
        }
    }
}

void assertPresetOnly(bool set)
{
    for (const char *name : kPresetOnly) ASSERT_EQ(set, qEnvironmentVariableIsSet(name));
}

// lostThisSession: what GpuDeviceLossBreaker::sessionLost() would say (these tests set the suppression flag directly)
QString labelNow(bool lostThisSession = true)
{
    return playback_backend::sessionLabel(playback_backend::sessionDecision(), llrpGpuCudaSuppressed() != 0, lostThisSession);
}

} // namespace

// adversary A3 (e901c6bf): CPU with GUI-marked CUDA values inherited from a parent environment used to leave them set (the
// GPU window, GPU processing and recon all still requested) while the label said CPU.
TEST(PlaybackBackendApply, ACpuSettingClearsInheritedGuiMarkedBackendValuesAndMakesNoCudaCall)
{
    Scope scope;
    playback_backend::writeSetting(playback_backend::Backend::Cpu);
    setAllBackendRowsMarked();
    qputenv("MLVAPP_EXPERIMENTAL_GL_VIEWPORT", QByteArrayLiteral("1"));
    qputenv("MLVAPP_EXPERIMENTAL_GL_VIEWPORT_GUI_MANAGED", QByteArrayLiteral("1"));
    playback_backend::applyAtStartup(false, false);
    assertBackendRows(false);
    ASSERT_FALSE(qEnvironmentVariableIsSet("MLVAPP_EXPERIMENTAL_GL_VIEWPORT"));
    ASSERT_EQ(0, llrpGpuExportBackendAttemptedForTesting());
    ASSERT_TRUE(playback_backend::sessionDecision().managed);
    ASSERT_QSTR_EQ(QStringLiteral("CPU"), labelNow());
    ASSERT_TRUE(playback_backend::sessionProbe().cuda == playback_backend::Probe::Cuda::NotProbed);
}

TEST(PlaybackBackendApply, AnAutoFallbackClearsInheritedGuiMarkedValuesToo)
{
    Scope scope;
    playback_backend::writeSetting(playback_backend::Backend::Auto);
    setAllBackendRowsMarked();
    llrpSetGpuCudaSuppressed(1);
    playback_backend::applyAtStartup(false, false);
    assertBackendRows(false);
    ASSERT_EQ(0, llrpGpuExportBackendAttemptedForTesting());   // suppressed: no CUDA call at all
    ASSERT_QSTR_EQ(QStringLiteral("CPU (Auto: GPU safe start)"), labelNow());
}

TEST(PlaybackBackendApply, TheUsersOwnValueIsAnExplicitRequestAndIsNeverTouched)
{
    Scope scope;
    playback_backend::writeSetting(playback_backend::Backend::Cpu);
    qputenv("MLVAPP_GPU_PLAYBACK_RECON", QByteArrayLiteral("1"));   // no marker: the user's
    playback_backend::applyAtStartup(false, false);
    ASSERT_EQ(std::string("1"), qgetenv("MLVAPP_GPU_PLAYBACK_RECON").toStdString());
    ASSERT_FALSE(playback_backend::sessionDecision().managed);
    ASSERT_QSTR_EQ(QStringLiteral("Environment"), labelNow());
}

TEST(PlaybackBackendApply, ASuppressedCudaSettingMakesNoCudaCallAndAppliesNothing)
{
    Scope scope;
    playback_backend::writeSetting(playback_backend::Backend::Cuda);
    llrpInstallFakeGpuPlaybackReconBackendForTesting(1);
    llrpSetGpuCudaSuppressed(1);
    playback_backend::applyAtStartup(false, false);
    assertBackendRows(false);
    assertPresetOnly(false);
    ASSERT_TRUE(playback_backend::sessionProbe().cuda == playback_backend::Probe::Cuda::Suppressed);
    ASSERT_QSTR_EQ(QStringLiteral("CPU (CUDA unavailable: GPU safe start)"), labelNow());
}

TEST(PlaybackBackendApply, AUsableAutoAppliesTheBackendRowsOnly)
{
    Scope scope;
    playback_backend::writeSetting(playback_backend::Backend::Auto);
    ASSERT_EQ(1, llrpInstallFakeGpuPlaybackReconBackendForTesting(1));
    playback_backend::applyAtStartup(false, false);
    ASSERT_TRUE(playback_backend::sessionProbe().cuda == playback_backend::Probe::Cuda::Usable);
    assertBackendRows(true);
    assertPresetOnly(false);
    ASSERT_QSTR_EQ(QStringLiteral("CUDA (Auto)"), labelNow());
    // a device loss during the session
    llrpSetGpuCudaSuppressed(1);
    ASSERT_QSTR_EQ(QStringLiteral("CPU (CUDA lost this session)"), labelNow());
}

// adversary A1 (e901c6bf): Performance Profiling accepted with the preset unchecked stripped the backend rows the setting
// applied at this start (shared markers), and the label kept reading CUDA.
TEST(PlaybackBackendApply, TurningThePresetOffKeepsTheBackendRowsThisStartApplied)
{
    Scope scope;
    playback_backend::writeSetting(playback_backend::Backend::Cuda);
    llrpInstallFakeGpuPlaybackReconBackendForTesting(1);
    playback_backend::applyAtStartup(false, false);
    assertBackendRows(true);

    playback_backend::profilingPresetChanged(false);   // the dialog accepted, preset still unchecked
    assertBackendRows(true);
    assertPresetOnly(false);
    ASSERT_QSTR_EQ(QStringLiteral("CUDA"), labelNow());

    playback_backend::profilingPresetChanged(true);    // turned on mid-session: the preset's full set, as on the base
    assertBackendRows(true);
    assertPresetOnly(true);
    ASSERT_QSTR_EQ(QStringLiteral("CUDA (profiling preset)"), labelNow());

    playback_backend::profilingPresetChanged(false);   // and off again: back to this start's backend
    assertBackendRows(true);
    assertPresetOnly(false);
    ASSERT_QSTR_EQ(QStringLiteral("CUDA"), labelNow());
}

TEST(PlaybackBackendApply, APresetTurnedOffMidSessionWithNoBackendRowsReadsCpu)
{
    Scope scope;
    CrashForensics::setCudaPlaybackProfilingSettingsEnabled(true);
    playback_backend::applyAtStartup(false, false);
    // r10 (sol S4): the preset start observes CUDA; no backend DLL beside the test binary is "not installed", which loads nothing
    ASSERT_EQ(0, llrpGpuExportBackendAttemptedForTesting());
    assertBackendRows(true);
    assertPresetOnly(true);
    ASSERT_QSTR_EQ(QStringLiteral("CPU recon (profiling preset: not installed)"), labelNow());

    CrashForensics::setCudaPlaybackProfilingSettingsEnabled(false);
    playback_backend::profilingPresetChanged(false);
    assertBackendRows(false);
    assertPresetOnly(false);
    ASSERT_QSTR_EQ(QStringLiteral("CPU (profiling preset turned off)"), labelNow());

    // a CPU start that never had the preset: the dialog accepted unchanged moves nothing
    playback_backend::writeSetting(playback_backend::Backend::Cpu);
    playback_backend::applyAtStartup(false, false);
    playback_backend::profilingPresetChanged(false);
    assertBackendRows(false);
    ASSERT_QSTR_EQ(QStringLiteral("CPU"), labelNow());
}

// advisory A5 (e901c6bf): a safe start inherited from an earlier session reads as such, not as a loss in this one.
TEST(PlaybackBackendApply, ASafeStartWithThePresetOnReadsGpuSafeStart)
{
    Scope scope;
    CrashForensics::setCudaPlaybackProfilingSettingsEnabled(true);
    llrpSetGpuCudaSuppressed(1);
    playback_backend::applyAtStartup(false, false);
    // r10 (sol S4): the observed suppression is the preset's label (CPU from the start), never a loss in this session
    ASSERT_QSTR_EQ(QStringLiteral("CPU recon (profiling preset: GPU safe start)"), labelNow(false));
    ASSERT_QSTR_EQ(QStringLiteral("CPU recon (profiling preset: GPU safe start)"), labelNow(true));
    ASSERT_EQ(0, llrpGpuExportBackendAttemptedForTesting());
}

// r10 (sol S4 on da7f8727, trace 1): the preset on at startup on a CPU-only host reported "CUDA (profiling preset)" with nothing
// probed. The preset start now probes, and the label is the probe's: CPU with the reason when no usable device answers, CUDA
// only when one does. The preset's environment is applied as on the base either way.
TEST(PlaybackBackendApply, ThePresetAtStartupLabelsTheBackendTheProbeObserved)
{
    {
        Scope scope;
        CrashForensics::setCudaPlaybackProfilingSettingsEnabled(true);
        CudaDllScope dll(false);   // the DLL loads, no CUDA device
        playback_backend::applyAtStartup(false, false);
        ASSERT_EQ(std::string("[cuda]"), createdNames());
        assertPresetOnly(true);
        ASSERT_TRUE(playback_backend::sessionProbe().cuda == playback_backend::Probe::Cuda::Unavailable);
        ASSERT_TRUE(playback_backend::sessionDecision().effective == playback_backend::Backend::Cpu);
        ASSERT_QSTR_EQ(QStringLiteral("CPU recon (profiling preset: backend load or create failed)"), labelNow());
        ASSERT_FALSE(labelNow().contains(QStringLiteral("CUDA")));
    }
    {
        Scope scope;
        CrashForensics::setCudaPlaybackProfilingSettingsEnabled(true);
        CudaDllScope dll(true);
        playback_backend::applyAtStartup(false, false);
        assertPresetOnly(true);
        ASSERT_TRUE(playback_backend::sessionProbe().cuda == playback_backend::Probe::Cuda::Usable);
        ASSERT_QSTR_EQ(QStringLiteral("CUDA (profiling preset)"), labelNow());
        llrpSetGpuCudaSuppressed(1);   // and a loss later in the session
        ASSERT_QSTR_EQ(QStringLiteral("CPU (CUDA lost this session)"), labelNow());
    }
    {
        Scope scope;
        CrashForensics::setCudaPlaybackProfilingSettingsEnabled(true);
        playback_backend::applyAtStartup(false, false);   // no DLL beside the binary
        ASSERT_QSTR_EQ(QStringLiteral("CPU recon (profiling preset: not installed)"), labelNow());
        ASSERT_FALSE(labelNow().contains(QStringLiteral("CUDA")));
    }
}

// r10 (sol S4 on da7f8727, trace 2): the preset turned on mid-session without the DLL (PlaybackBackend.cpp profilingPresetChanged)
// recorded CUDA unconditionally, and the menu and the pipeline label both read it.
TEST(PlaybackBackendApply, ThePresetTurnedOnMidSessionLabelsTheBackendTheProbeObserved)
{
    {
        Scope scope;
        playback_backend::writeSetting(playback_backend::Backend::Cpu);
        playback_backend::applyAtStartup(false, false);   // CPU: nothing probed at the start
        ASSERT_TRUE(playback_backend::sessionProbe().cuda == playback_backend::Probe::Cuda::NotProbed);
        playback_backend::profilingPresetChanged(true);
        assertPresetOnly(true);
        ASSERT_EQ(0, llrpGpuExportBackendAttemptedForTesting());   // not installed: nothing loaded
        ASSERT_TRUE(playback_backend::sessionDecision().effective == playback_backend::Backend::Cpu);
        ASSERT_QSTR_EQ(QStringLiteral("CPU recon (profiling preset: not installed)"), labelNow());
        ASSERT_FALSE(labelNow().contains(QStringLiteral("CUDA")));
        // the menu reads the same observation
        const playback_backend::Row &cuda = playback_backend::rowFor(playback_backend::Backend::Cuda);
        ASSERT_FALSE(playback_backend::rowEnabled(cuda, playback_backend::Backend::Cpu, playback_backend::sessionProbe()));
    }
    {
        Scope scope;
        playback_backend::writeSetting(playback_backend::Backend::Cpu);
        CudaDllScope dll(false);   // installed, no device
        playback_backend::applyAtStartup(false, false);
        playback_backend::profilingPresetChanged(true);
        ASSERT_EQ(std::string("[cuda]"), createdNames());
        ASSERT_QSTR_EQ(QStringLiteral("CPU recon (profiling preset: backend load or create failed)"), labelNow());
    }
    {
        Scope scope;
        playback_backend::writeSetting(playback_backend::Backend::Cpu);
        CudaDllScope dll(true);    // installed, usable
        playback_backend::applyAtStartup(false, false);
        playback_backend::profilingPresetChanged(true);
        ASSERT_EQ(std::string("[cuda]"), createdNames());
        ASSERT_QSTR_EQ(QStringLiteral("CUDA (profiling preset)"), labelNow());
        playback_backend::profilingPresetChanged(true);   // accepted again: the observation is reused, not repeated
        ASSERT_EQ(std::string("[cuda]"), createdNames());
    }
}

// PLAYBACK-BACKEND-SETTING-UI-1 r17 (adversary f117acbd:A7): an Auto start with no DLL beside the binary observed "not installed".
// A compatible DLL added during the session, then the preset turned on, reused that absence: the label said "CPU recon
// (profiling preset: not installed)" while the live loader could start CUDA recon from the new DLL. The absence is observed again.
TEST(PlaybackBackendApply, ThePresetTurnedOnAfterTheDllWasAddedMidSessionObservesItAgain)
{
    Scope scope;
    playback_backend::writeSetting(playback_backend::Backend::Auto);
    playback_backend::applyAtStartup(false, false);   // no DLL beside the binary
    ASSERT_TRUE(playback_backend::sessionProbe().cuda == playback_backend::Probe::Cuda::Unavailable);
    ASSERT_EQ(0, playback_backend::sessionProbe().installed);
    {
        CudaDllScope dll(true);   // the DLL is there now, and usable
        playback_backend::profilingPresetChanged(true);
        ASSERT_EQ(std::string("[cuda]"), createdNames());
        ASSERT_QSTR_EQ(QStringLiteral("CUDA (profiling preset)"), labelNow());
        ASSERT_EQ(1, playback_backend::sessionProbe().installed);
        playback_backend::profilingPresetChanged(true);   // accepted again: a usable observation is reused, not repeated
        ASSERT_EQ(std::string("[cuda]"), createdNames());
    }
}

// r10 (sol S1 on da7f8727, deferred packaging): with no backend DLL in the application directory the CUDA row is disabled and
// says "not installed", whether or not the probe ran, the stored CUDA choice included; Auto resolves to CPU and says why.
TEST(PlaybackBackendApply, WithoutTheDllTheCudaRowIsDisabledNotInstalledAndAutoSaysWhy)
{
    const playback_backend::Row &cuda = playback_backend::rowFor(playback_backend::Backend::Cuda);
    for (playback_backend::Backend stored : {playback_backend::Backend::Auto, playback_backend::Backend::Cuda, playback_backend::Backend::Cpu})
    {
        Scope scope;
        playback_backend::writeSetting(stored);
        playback_backend::applyAtStartup(false, false);
        ASSERT_EQ(0, llrpGpuExportBackendAttemptedForTesting());
        const playback_backend::Probe &probe = playback_backend::sessionProbe();
        ASSERT_EQ(0, probe.installed);
        ASSERT_FALSE(playback_backend::rowEnabled(cuda, stored, probe));
        ASSERT_QSTR_EQ(QStringLiteral("CUDA (not installed)"),
                       playback_backend::menuText(cuda, stored, playback_backend::sessionDecision(), probe));
        assertBackendRows(false);
        if (stored == playback_backend::Backend::Auto) ASSERT_QSTR_EQ(QStringLiteral("CPU (Auto: not installed)"), labelNow());
        if (stored == playback_backend::Backend::Cuda) ASSERT_QSTR_EQ(QStringLiteral("CPU (CUDA unavailable: not installed)"), labelNow());
        if (stored == playback_backend::Backend::Cpu) ASSERT_QSTR_EQ(QStringLiteral("CPU"), labelNow());
    }
    // the stand-in DLL (installed) keeps the row enabled
    Scope scope;
    CudaDllScope dll(true);
    playback_backend::applyAtStartup(false, false);
    ASSERT_EQ(1, playback_backend::sessionProbe().installed);
    ASSERT_TRUE(playback_backend::rowEnabled(cuda, playback_backend::Backend::Auto, playback_backend::sessionProbe()));
}

namespace
{
// r10 (sol S3): a stand-in for igpu_recon_create that does not answer until the test releases it (a driver stuck in
// cudaGetDeviceCount). It runs inside the loader's locked section, exactly where the real create runs.
std::mutex g_stuckMutex;
std::condition_variable g_stuckCv;
bool g_stuckRelease = false;
std::atomic<int> g_stuckCalls{0};
std::atomic<bool> g_stuckReturned{false};

void *createThatDoesNotAnswer(const char *)
{
    g_stuckCalls.fetch_add(1);
    std::unique_lock<std::mutex> lock(g_stuckMutex);
    g_stuckCv.wait(lock, []() { return g_stuckRelease; });
    g_stuckReturned.store(true);
    return nullptr;
}

// Declared after Scope, so it is torn down first: releases the stand-in, waits until the probe thread has left the loader's
// lock, and puts the seam, the wait and the latch back.
struct StuckProbeScope
{
    StuckProbeScope()
    {
        {
            std::lock_guard<std::mutex> lock(g_stuckMutex);
            g_stuckRelease = false;
        }
        g_stuckCalls.store(0);
        g_stuckReturned.store(false);
        playback_backend::resetProbeLatchForTesting();
        llrpSetGpuReconCreateForTesting(createThatDoesNotAnswer);
    }
    ~StuckProbeScope()
    {
        {
            std::lock_guard<std::mutex> lock(g_stuckMutex);
            g_stuckRelease = true;
        }
        g_stuckCv.notify_all();
        llrpGpuPlaybackReconBackendInfo_t info;
        llrpGpuPlaybackReconGetBackendInfoWithin(&info, 10000);   // the probe thread has unlocked
        for (int i = 0; i < 1000 && llrpGpuPlaybackReconWedged(); ++i) std::this_thread::yield();   // it clears the wedge itself
        llrpGpuPlaybackReconSetWedged(0);
        llrpResetGpuExportBackendForTesting();
        llrpSetGpuReconCreateForTesting(nullptr);
        playback_backend::setProbeWaitMsForTesting(0);
        playback_backend::resetProbeLatchForTesting();
    }
};
} // namespace

// r10 (sol S3 on da7f8727): the startup probe ran on the window's thread with no bound, so a CUDA driver stuck in
// initialisation kept the app from ever opening. It now runs on its own thread; the start waits at most the bound, then reads
// "probe timed out" for the session, starts on CPU, and never probes again from the window's thread.
TEST(PlaybackBackendApply, AProbeThatNeverAnswersIsBoundedLatchedAndTheStartGoesOnWithCpu)
{
    Scope scope;
    StuckProbeScope stuck;
    const int waitMs = 300;
    playback_backend::setProbeWaitMsForTesting(waitMs);
    QElapsedTimer timer;
    timer.start();
    playback_backend::applyAtStartup(false, false);   // Auto (the missing key)
    const qint64 elapsed = timer.elapsed();
    ASSERT_TRUE(elapsed < waitMs + 5000);
    ASSERT_TRUE(elapsed >= waitMs - 50);
    ASSERT_EQ(1, g_stuckCalls.load());
    ASSERT_FALSE(g_stuckReturned.load());   // still stuck: the start did not wait for it
    ASSERT_TRUE(playback_backend::sessionProbe().cuda == playback_backend::Probe::Cuda::Unavailable);
    ASSERT_QSTR_EQ(QStringLiteral("probe timed out"), playback_backend::sessionProbe().reason);
    ASSERT_TRUE(playback_backend::sessionDecision().effective == playback_backend::Backend::Cpu);
    ASSERT_QSTR_EQ(QStringLiteral("CPU (Auto: probe timed out)"), labelNow());
    assertBackendRows(false);

    // latched for the session: neither another start nor the preset turned on probes again, and neither waits
    timer.restart();
    playback_backend::applyAtStartup(false, false);
    playback_backend::profilingPresetChanged(true);
    ASSERT_TRUE(timer.elapsed() < waitMs);
    ASSERT_EQ(1, g_stuckCalls.load());
    ASSERT_QSTR_EQ(QStringLiteral("CPU recon (profiling preset: probe timed out)"), labelNow());
    // the product bound itself: 10 s
    ASSERT_EQ(10000, playback_backend::kProbeWaitMs);

    // r10 adversary A1 on 71e67f52: the stuck probe still holds the backend mutex. What the window's thread reaches in a CPU
    // session (the field log's describe, the playback summary's info read, the preload, the GPU window's GL reset) answers at
    // once instead of waiting on it. Each call runs on a thread of its own, so a regression fails here instead of hanging.
    ASSERT_EQ(1, llrpGpuPlaybackReconWedged());
    // r11 (Grok G4 on ac39795e): calls 3 and 4 are the playback session summary's two counts, which every Stop reads on the
    // window's thread (finishPlaybackSmokeTelemetry), CPU sessions included.
    for (int call = 0; call < 5; ++call)
    {
        struct Done { std::mutex m; std::condition_variable cv; bool done = false; };
        const std::shared_ptr<Done> done = std::make_shared<Done>();
        (void)detachOrKeep(new std::thread([done, call]() {
            if (call == 0)
            {
                llrpGpuPlaybackReconBackendInfo_t info;
                llrpGpuPlaybackReconGetBackendInfo(&info);
            }
            else if (call == 1)
            {
                double ms = 0.0;
                llrpGpuPlaybackReconPreloadBackend(&ms);
            }
            else if (call == 3)
            {
                (void)playback_backend::reconRetainedOutstandingText();
            }
            else if (call == 4)
            {
                (void)playback_backend::reconClipDimsBusyRefusalsText();
            }
            else
            {
                llrpGpuPlaybackReconResetGlTextureResources();
            }
            std::lock_guard<std::mutex> lock(done->m);
            done->done = true;
            done->cv.notify_all();
        }));   // r14 (pass 25 A1 class): a failed detach keeps the handle, never std::terminate
        std::unique_lock<std::mutex> lock(done->m);
        ASSERT_TRUE(done->cv.wait_for(lock, std::chrono::seconds(3), [&done]() { return done->done; }));
    }
    ASSERT_EQ(1, g_stuckCalls.load());   // and none of them probed again
    ASSERT_QSTR_EQ(QStringLiteral("unknown"), playback_backend::reconRetainedOutstandingText());
    ASSERT_QSTR_EQ(QStringLiteral("unknown"), playback_backend::reconClipDimsBusyRefusalsText());
}

// r11 (adversary A1 on 115f56f4): a probe that answers after the wait used to clear the wedge, so a backend a late create made
// was used by the GPU route while the session's label stayed "CPU (Auto: probe timed out)". The wedge is now latched with the
// timeout: after the late return the session still has no backend, and its reads still answer at once.
TEST(PlaybackBackendApply, AProbeThatAnswersAfterTheWaitLeavesTheSessionWedgedUnderItsCpuLabel)
{
    Scope scope;
    StuckProbeScope stuck;
    playback_backend::setProbeWaitMsForTesting(300);
    playback_backend::applyAtStartup(false, false);   // Auto
    ASSERT_EQ(1, llrpGpuPlaybackReconWedged());
    ASSERT_QSTR_EQ(QStringLiteral("CPU (Auto: probe timed out)"), labelNow());

    // the stuck create answers now: the probe thread returns and leaves the loader's lock
    {
        std::lock_guard<std::mutex> lock(g_stuckMutex);
        g_stuckRelease = true;
    }
    g_stuckCv.notify_all();
    for (int i = 0; i < 2000 && !g_stuckReturned.load(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    ASSERT_TRUE(g_stuckReturned.load());
    llrpGpuPlaybackReconBackendInfo_t info;
    ASSERT_EQ(1, llrpGpuPlaybackReconGetBackendInfoWithin(&info, 10000));   // the mutex is free again
    for (int i = 0; i < 100 && llrpGpuPlaybackReconWedged(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(5));
    ASSERT_EQ(1, llrpGpuPlaybackReconWedged());   // still wedged after the late return
    double ms = 0.0;
    ASSERT_EQ(0, llrpGpuPlaybackReconPreloadBackend(&ms));   // no backend for the session
    ASSERT_QSTR_EQ(QStringLiteral("unknown"), playback_backend::reconRetainedOutstandingText());
    ASSERT_QSTR_EQ(QStringLiteral("CPU (Auto: probe timed out)"), labelNow());
    ASSERT_EQ(1, g_stuckCalls.load());   // and nothing probed again
}

namespace
{
// r13 (adversary pass 22 A1 on 864085d3): a DLL install check stuck on a slow share, as a CPU start's menu read meets it. It
// answers "installed" once released; the scope releases it and waits for it to return before the seam goes.
std::atomic<bool> g_menuCheckRelease{false};
std::atomic<int> g_menuCheckCalls{0};
std::atomic<int> g_menuCheckReturned{0};

int installedCheckThatStalls()
{
    g_menuCheckCalls.fetch_add(1);
    while (!g_menuCheckRelease.load()) std::this_thread::sleep_for(std::chrono::milliseconds(2));
    g_menuCheckReturned.fetch_add(1);
    return 1;
}

struct StalledMenuCheckScope
{
    StalledMenuCheckScope()
    {
        g_menuCheckRelease.store(false);
        g_menuCheckCalls.store(0);
        g_menuCheckReturned.store(0);
        playback_backend::resetProbeLatchForTesting();
        playback_backend::setInstalledCheckForTesting(installedCheckThatStalls);
    }
    ~StalledMenuCheckScope()
    {
        g_menuCheckRelease.store(true);
        for (int i = 0; i < 5000 && g_menuCheckReturned.load() < g_menuCheckCalls.load(); ++i)
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        playback_backend::setInstalledCheckForTesting(nullptr);
        playback_backend::setProbeWaitMsForTesting(0);
        playback_backend::resetProbeLatchForTesting();   // clears the wedge with the latch
    }
};
} // namespace

// r13 (adversary pass 22 A1 on 864085d3): a CPU start whose menu read (a file check) timed out latched the timeout but, holding
// no lock, wedged nothing. Turning the preset on then set the CUDA flags and reused the latched timeout, so nothing stopped the
// GUI prewarm from calling the stuck driver's recon create under the label "CPU recon (profiling preset: probe timed out)". The
// preset's CUDA request now wedges the session: the preload refuses at once, here even with a (fake) backend loaded.
TEST(PlaybackBackendApply, APresetTurnedOnAfterAMenuReadTimedOutWedgesTheCudaRoute)
{
    Scope scope;
    StalledMenuCheckScope stalled;
    playback_backend::writeSetting(playback_backend::Backend::Cpu);
    playback_backend::setProbeWaitMsForTesting(300);
    playback_backend::applyAtStartup(false, false);   // CPU: only the menu's install check runs, and it stalls
    ASSERT_EQ(1, g_menuCheckCalls.load());
    ASSERT_QSTR_EQ(QStringLiteral("probe timed out"), playback_backend::sessionProbe().reason);
    ASSERT_EQ(0, llrpGpuPlaybackReconWedged());       // a file check holds no lock: the CPU start itself wedges nothing

    ASSERT_EQ(1, llrpInstallFakeGpuPlaybackReconBackendForTesting(1));   // what a create that did answer would leave cached
    playback_backend::profilingPresetChanged(true);   // the preset asks for CUDA: the GPU flags go on
    assertBackendRows(true);
    ASSERT_QSTR_EQ(QStringLiteral("CPU recon (profiling preset: probe timed out)"), labelNow());
    ASSERT_EQ(1, llrpGpuPlaybackReconWedged());       // RED before r13: 0, and the prewarm below reached the backend
    double ms = 0.0;
    ASSERT_EQ(0, llrpGpuPlaybackReconPreloadBackend(&ms));
    ASSERT_EQ(1, g_menuCheckCalls.load());            // and nothing was checked or probed again
}

namespace
{
// r14 (adversary pass 25 A1 on 471437e3): stands for std::thread::detach throwing after the worker started.
// r15 (Grok G9 on 457da1a1): each call is counted, so a test proves its seam fired: a worker that detached normally
// passes every other assert, and a call site that stopped passing the seam must read RED, not GREEN.
std::atomic<int> g_detachThatFailsCalls{0};

void detachThatFails()
{
    g_detachThatFailsCalls.fetch_add(1);
    throw std::system_error(std::make_error_code(std::errc::invalid_argument), "detach failed (test)");
}

std::atomic<int> g_keptWorkerRan{0};

struct FailedDetachScope
{
    FailedDetachScope() { playback_backend::setBeforeDetachForTesting(detachThatFails); }
    ~FailedDetachScope() { playback_backend::setBeforeDetachForTesting(nullptr); }
};
} // namespace

// r14 (adversary pass 25 A1 on 471437e3): `std::thread(...).detach()` on a temporary called std::terminate when detach threw,
// because the still-joinable temporary was destroyed in the unwind before the catch. detachOrKeep keeps that handle instead: no
// terminate (this process would end here), and the started worker still runs to the end.
TEST(PlaybackBackendApply, AFailedDetachKeepsTheStartedWorkerAndNeverTerminates)
{
    g_keptWorkerRan.store(0);
    std::thread *worker = new std::thread([]() { g_keptWorkerRan.fetch_add(1); });
    ASSERT_FALSE(detachOrKeep(worker, detachThatFails));   // kept, still joinable, not destroyed
    ASSERT_TRUE(worker->joinable());
    worker->join();                                        // the test may still join the handle it was handed back
    delete worker;
    ASSERT_EQ(1, g_keptWorkerRan.load());
    // ...and a detach that works deletes the handle and reads true
    ASSERT_TRUE(detachOrKeep(new std::thread([]() {})));
}

// ...and the probe's own thread: a CPU start whose probe-thread detach fails still answers from that worker within the wait (not
// installed here), instead of terminating the app or reading "probe thread not started" / "probe timed out".
TEST(PlaybackBackendApply, AProbeThreadWhoseDetachFailsStillAnswersTheStart)
{
    Scope scope;
    FailedDetachScope failedDetach;
    playback_backend::writeSetting(playback_backend::Backend::Cpu);
    g_detachThatFailsCalls.store(0);
    playback_backend::applyAtStartup(false, false);
    // r15 (Grok G9): the failed-detach path ran, once: RED when PlaybackBackend.cpp stops passing g_beforeDetachForTesting
    ASSERT_EQ(1, g_detachThatFailsCalls.load());
    const playback_backend::Probe &probe = playback_backend::sessionProbe();
    ASSERT_EQ(0, probe.installed);
    ASSERT_TRUE(probe.reason != QStringLiteral("probe thread not started"));
    ASSERT_TRUE(probe.reason != QStringLiteral("probe timed out"));
    ASSERT_QSTR_EQ(QStringLiteral("CPU"), labelNow());
}

namespace
{
// r16 (adversary pass 28 A1 on 62bcf2f0): a fake world for steady_poll::waitSteadyPolled, in nanoseconds (the steady clock's own
// unit). The steady clock and the wall clock both advance only by the waiter's sleeps; the wall clock steps back by
// g_fakeWallStepNs once the steady clock reaches g_fakeWallStepAtNs (negative: no step). The worker finishes at steady
// g_fakeFinishAtNs (negative: never).
const long long kNsPerMs = 1000000LL;
long long g_fakeSteadyNs = 0;
long long g_fakeWallNs = 0;
long long g_fakeWallStepAtNs = -1;
long long g_fakeWallStepNs = 0;
bool g_fakeWallStepped = false;
long long g_fakeFinishAtNs = -1;
long long g_fakeSleeps = 0;
long long g_fakeLongestSleepNs = 0;
long long g_fakeOversleepNs = 0;   // r18 (adversary 383db220:A1): the OS wakes the waiter this long after each requested sleep
long long g_fakeStampAtNs = 0;     // r18 (adversary a3ad0e1d:A2): the time the fake worker's PublishStamp reads
const std::chrono::steady_clock::time_point kFakeEpoch{};

std::chrono::steady_clock::time_point fakeSteadyNow()
{
    return kFakeEpoch + std::chrono::duration_cast<steady_poll::Duration>(std::chrono::nanoseconds(g_fakeSteadyNs));
}
void fakeSleep(steady_poll::Duration span)
{
    const long long ns = std::chrono::duration_cast<std::chrono::nanoseconds>(span).count();
    g_fakeSteadyNs += ns + g_fakeOversleepNs;
    g_fakeWallNs += ns + g_fakeOversleepNs;
    ++g_fakeSleeps;
    if (ns > g_fakeLongestSleepNs) g_fakeLongestSleepNs = ns;
    if (!g_fakeWallStepped && g_fakeWallStepAtNs != -1 && g_fakeSteadyNs >= g_fakeWallStepAtNs)
    {
        g_fakeWallNs -= g_fakeWallStepNs;
        g_fakeWallStepped = true;
    }
}
bool fakeFinished()
{
    return g_fakeFinishAtNs != -1 && g_fakeSteadyNs >= g_fakeFinishAtNs;
}
void resetFakeWorld(long long finishAtNs, long long stepAtNs, long long stepNs)
{
    g_fakeSteadyNs = 0;
    g_fakeWallNs = 1700000000000LL * kNsPerMs;
    g_fakeWallStepAtNs = stepAtNs;
    g_fakeWallStepNs = stepNs;
    g_fakeWallStepped = false;
    g_fakeFinishAtNs = finishAtNs;
    g_fakeSleeps = 0;
    g_fakeLongestSleepNs = 0;
    g_fakeOversleepNs = 0;
}
std::chrono::steady_clock::time_point fakeAt(long long ns)
{
    return kFakeEpoch + std::chrono::duration_cast<steady_poll::Duration>(std::chrono::nanoseconds(ns));
}
// The r15 wait, as MinGW libstdc++ ran it: the steady deadline turned into a wall-clock one once, at entry, and the wait ends
// when the wall clock reaches it. The sweep's oracle must call this one late under a step, or it proves nothing.
bool wallConvertedWait(long long deadlineNs)
{
    const long long wallDeadline = g_fakeWallNs + (deadlineNs - g_fakeSteadyNs);
    for (;;)
    {
        if (fakeFinished()) return true;
        if (g_fakeWallNs >= wallDeadline) return fakeFinished();
        fakeSleep(std::chrono::duration_cast<steady_poll::Duration>(std::chrono::milliseconds(1)));
    }
}
// The 818f15a6 helper's sleep request, kept as the oracle's second defect: what was left rounded UP to whole ms, capped at the
// slice. The sweep must see it ask past a fractional deadline, or the fractional rows prove nothing.
long long roundedUpRequestNs(long long leftNs, int sliceMs)
{
    long long ms = leftNs / kNsPerMs;
    if (ms * kNsPerMs < leftNs) ++ms;
    if (ms > sliceMs) ms = sliceMs;
    if (ms < 1) ms = 1;
    return ms * kNsPerMs;
}
} // namespace

// r16 (adversary pass 28 A1 on 62bcf2f0, TIMING_SWEEP; adversary pass on 818f15a6 A1): every timing input of the bounded wait,
// on a fake clock in nanoseconds. The deadline is swept 0..1000 ms in 25 ms steps, each also 1 ns, 0.5 ms and 999999 ns past
// the whole ms (fractional deadlines), against a worker that finishes at once, at 500, 680 or 750 ms, or never, for slices of 1,
// 2 and 10 ms, with and without a 60 s wall clock step back 1 ms after entry. The wait answers exactly when the worker finished
// by the deadline, returns within one slice of the finish and never after the deadline (no requested sleep ends past it), sleeps
// at most one slice at a time, and its sleep count on a worker that never finishes is ceil(deadline / slice) (the scaling pin:
// n, 2n, 4n). The wall step changes nothing. The oracle sees both earlier defects: the r15 wall-converted wait returns 60 s
// late, and the 818f15a6 round-up request asks past every fractional deadline (the finding's input: 1.5 ms, slice 2 ms).
TEST(PlaybackBackendApply, TheBoundedWaitFollowsTheSteadyClockAcrossEveryDeadlineFinishSliceAndWallStep)
{
    const long long finishesMs[] = {0, 500, 680, 750, -1};
    const long long fractionsNs[] = {0, 1, 500000, 999999};
    const int slices[] = {1, 2, 10};
    const long long stepNs = 60000LL * kNsPerMs;
    int points = 0;
    for (long long deadlineMs = 0; deadlineMs <= 1000; deadlineMs += 25)
    {
        for (const long long fractionNs : fractionsNs)
        {
            const long long deadline = deadlineMs * kNsPerMs + fractionNs;
            for (const long long finishMs : finishesMs)
            {
                const long long finishAt = finishMs == -1 ? -1 : finishMs * kNsPerMs;
                for (const int slice : slices)
                {
                    const long long sliceNs = slice * kNsPerMs;
                    for (int stepped = 0; stepped <= 1; ++stepped)
                    {
                        resetFakeWorld(finishAt, stepped ? kNsPerMs : -1, stepNs);
                        const bool answered = steady_poll::waitSteadyPolled(fakeFinished, fakeAt(deadline), slice, fakeSteadyNow,
                                                                            fakeSleep);
                        const bool inTime = finishAt != -1 && finishAt <= deadline;
                        ASSERT_EQ(inTime, answered);
                        ASSERT_TRUE(g_fakeSteadyNs <= deadline);                       // never past the deadline
                        if (inTime) ASSERT_TRUE(g_fakeSteadyNs < finishAt + sliceNs);   // within one slice of the finish
                        else ASSERT_EQ(deadline, g_fakeSteadyNs);                       // a miss returns at the deadline
                        ASSERT_TRUE(g_fakeLongestSleepNs <= sliceNs);
                        if (!inTime) ASSERT_EQ((deadline + sliceNs - 1) / sliceNs, g_fakeSleeps);
                        ++points;
                    }
                }
            }
        }
    }
    ASSERT_EQ(41 * 4 * 5 * 3 * 2, points);
    // the finding's own input: deadline 1.5 ms, slice 2 ms, a worker that never finishes: one sleep of exactly 1.5 ms
    resetFakeWorld(-1, -1, 0);
    ASSERT_FALSE(steady_poll::waitSteadyPolled(fakeFinished, fakeAt(1500000), 2, fakeSteadyNow, fakeSleep));
    ASSERT_EQ(1500000LL, g_fakeSteadyNs);
    ASSERT_EQ(1LL, g_fakeSleeps);
    // the scaling pin, as ratios: a worker that never finishes costs ceil(D / slice) sleeps at D = n, 2n and 4n
    for (const int slice : slices)
    {
        long long sleepsAt[3] = {0, 0, 0};
        for (int k = 0; k < 3; ++k)
        {
            resetFakeWorld(-1, -1, 0);
            (void)steady_poll::waitSteadyPolled(fakeFinished, fakeAt((200LL << k) * kNsPerMs), slice, fakeSteadyNow, fakeSleep);
            sleepsAt[k] = g_fakeSleeps;
        }
        ASSERT_EQ(2 * sleepsAt[0], sleepsAt[1]);
        ASSERT_EQ(2 * sleepsAt[1], sleepsAt[2]);
    }
    // the oracle sees the r15 defect: the wall-converted wait, a never-finishing worker and the 60 s step, returns 60 s late
    for (long long deadlineMs = 25; deadlineMs <= 1000; deadlineMs += 25)
    {
        resetFakeWorld(-1, kNsPerMs, stepNs);
        ASSERT_FALSE(wallConvertedWait(deadlineMs * kNsPerMs));
        ASSERT_EQ(deadlineMs * kNsPerMs + stepNs, g_fakeSteadyNs);
        resetFakeWorld(-1, kNsPerMs, stepNs);
        ASSERT_FALSE(steady_poll::waitSteadyPolled(fakeFinished, fakeAt(deadlineMs * kNsPerMs), 1, fakeSteadyNow, fakeSleep));
        ASSERT_EQ(deadlineMs * kNsPerMs, g_fakeSteadyNs);
    }
    // ...and the 818f15a6 defect: the round-up request ends past every fractional deadline at its last sleep
    for (const long long fractionNs : fractionsNs)
    {
        if (fractionNs == 0) continue;
        for (const int slice : slices)
        {
            const long long leftNs = fractionNs;   // what is left at the last read before a deadline fractionNs past a whole ms
            ASSERT_TRUE(roundedUpRequestNs(leftNs, slice) > leftNs);
        }
    }
}

// r18 (adversary 383db220:A1 = 43ca31af:A2, card PLAYBACK-BACKEND-PROBE-WAIT-WALL-CLOCK-1, TIMING_SWEEP): the probe and the card
// read compared a time their worker stamped BEFORE its release store with the deadline, so a result stamped at 9999 ms,
// published at 10005 ms and seen at 10012 ms (deadline 10000 ms) passed; and the poll, waking past the deadline, returned true
// on any answer it then saw. The poll now alone decides "published by the deadline": an answer is accepted only when seen at a
// steady read at or before it. Swept on the fake clock: the deadline 0..1000 ms in 25 ms steps (whole and +0.5 ms), the
// publication from 30 ms before to 30 ms after the deadline (14 offsets, 1 ns and 0.5 ms either side of it included), slices of
// 1, 2 and 10 ms, and an OS oversleep of every sleep by 0, 1 ns, 0.5 ms, 1 ms, 5 ms or 12 ms. Never an answer published after
// the deadline; always one published a slice plus an oversleep before it; exact with no oversleep; the wait ends at most one
// oversleep past the deadline. The hazard rows (published after the deadline, within the oversleep: what the old poll
// accepted) are counted, so the sweep proves it covers them. Then the finding's own inputs, probe and DXGI.
TEST(PlaybackBackendApply, TheBoundedWaitAcceptsOnlyAnAnswerPublishedByTheDeadlineAcrossEveryPublishOffsetSliceAndOversleep)
{
    const long long offsetsNs[] = {-30 * kNsPerMs, -10 * kNsPerMs, -2 * kNsPerMs, -kNsPerMs, -500000, -1, 0,
                                   1, 500000, kNsPerMs, 2 * kNsPerMs, 5 * kNsPerMs, 10 * kNsPerMs, 30 * kNsPerMs};
    const long long oversleepsNs[] = {0, 1, 500000, kNsPerMs, 5 * kNsPerMs, 12 * kNsPerMs};
    const long long fractionsNs[] = {0, 500000};
    const int slices[] = {1, 2, 10};
    int points = 0;
    int hazardPoints = 0;
    for (long long deadlineMs = 0; deadlineMs <= 1000; deadlineMs += 25)
    {
        for (const long long fractionNs : fractionsNs)
        {
            const long long deadline = deadlineMs * kNsPerMs + fractionNs;
            for (const long long offsetNs : offsetsNs)
            {
                const long long finishAt = deadline + offsetNs < 0 ? 0 : deadline + offsetNs;
                for (const long long overNs : oversleepsNs)
                {
                    for (const int slice : slices)
                    {
                        const long long sliceNs = slice * kNsPerMs;
                        resetFakeWorld(finishAt, -1, 0);
                        g_fakeOversleepNs = overNs;
                        const bool answered = steady_poll::waitSteadyPolled(fakeFinished, fakeAt(deadline), slice, fakeSteadyNow,
                                                                            fakeSleep);
                        if (answered) ASSERT_TRUE(finishAt <= deadline);                       // never a late publication
                        if (finishAt + sliceNs + overNs <= deadline) ASSERT_TRUE(answered);   // never a timely one missed
                        if (overNs == 0) ASSERT_EQ(finishAt <= deadline, answered);           // exact with no oversleep
                        ASSERT_TRUE(g_fakeSteadyNs <= deadline + overNs);                       // one oversleep past, at most
                        if (finishAt > deadline && finishAt <= g_fakeSteadyNs) ++hazardPoints;
                        ++points;
                    }
                }
            }
        }
    }
    ASSERT_EQ(41 * 2 * 14 * 6 * 3, points);
    ASSERT_TRUE(hazardPoints > 0);
    // the finding's inputs: published at 10005 ms (deadline 10000 ms), the window's thread waking late; the DXGI read's 2005 ms
    // publication against its 2000 ms deadline. Each 2 ms poll here oversleeps by 7 ms, so the last one wakes at 10007 ms
    // (2007 ms), past the publication and the deadline.
    const long long cases[][2] = {{10000, 10005}, {2000, 2005}};
    for (const auto &c : cases)
    {
        resetFakeWorld(c[1] * kNsPerMs, -1, 0);
        g_fakeOversleepNs = 7 * kNsPerMs;
        ASSERT_FALSE(steady_poll::waitSteadyPolled(fakeFinished, fakeAt(c[0] * kNsPerMs), 2, fakeSteadyNow, fakeSleep));
        ASSERT_TRUE(g_fakeSteadyNs > c[1] * kNsPerMs);   // it did see the answer, after the deadline
    }
}

namespace
{
// r18 (adversary a3ad0e1d:A2): one bounded wait as both callers now run it, in the fake world: the poll, then (not seen by the
// deadline) the worker's PublishStamp, which it writes stampDelayNs after its release at finishAt and which this waiter can see
// only once its own steady clock has reached it. withStamp false is the a3ad0e1d caller (the poll alone).
bool fakeCallerWait(long long deadline, long long finishAt, long long stampDelayNs, int slice, bool withStamp)
{
    const bool seen = steady_poll::waitSteadyPolled(fakeFinished, fakeAt(deadline), slice, fakeSteadyNow, fakeSleep);
    if (seen || !withStamp) return seen;
    steady_poll::PublishStamp stamp;
    if (finishAt + stampDelayNs <= g_fakeSteadyNs)
    {
        const long long at = finishAt + stampDelayNs;
        g_fakeStampAtNs = at;
        stamp.stampAfterPublishing([]() { return fakeAt(g_fakeStampAtNs); });
    }
    return stamp.publishedBy(fakeAt(deadline));
}
} // namespace

// r18 (adversary a3ad0e1d:A2, card PLAYBACK-BACKEND-PROBE-WAIT-WALL-CLOCK-1, TIMING_SWEEP): the poll alone refused an answer
// released at 9999 ms that a waiter oversleeping to 10012 ms saw after its 10000 ms deadline (the DXGI read: 1999 ms against
// 2000 ms), so a timely probe wedged the session and a timely card list was dropped. Both callers now also read a stamp the
// worker takes AFTER its release store. Swept: the deadline 0..1000 ms in 25 ms steps (whole and +0.5 ms), the release 30 ms
// before to 30 ms after it (14 offsets), the stamp 0, 1 ns, 0.5 ms or 3 ms after the release, slices of 1, 2 and 10 ms and an
// oversleep of 0, 1 ns, 0.5 ms, 1 ms, 5 ms or 12 ms. Never a late release accepted; every release whose stamp is at or before
// the deadline accepted (the poll alone misses some of those: counted, so the sweep proves it covers the finding).
TEST(PlaybackBackendApply, ABoundedWaitKeepsAnAnswerReleasedInTimeButSeenLateAcrossEveryStampDelayOffsetSliceAndOversleep)
{
    const long long offsetsNs[] = {-30 * kNsPerMs, -10 * kNsPerMs, -2 * kNsPerMs, -kNsPerMs, -500000, -1, 0,
                                   1, 500000, kNsPerMs, 2 * kNsPerMs, 5 * kNsPerMs, 10 * kNsPerMs, 30 * kNsPerMs};
    const long long stampDelaysNs[] = {0, 1, 500000, 3 * kNsPerMs};
    const long long oversleepsNs[] = {0, 1, 500000, kNsPerMs, 5 * kNsPerMs, 12 * kNsPerMs};
    const long long fractionsNs[] = {0, 500000};
    const int slices[] = {1, 2, 10};
    int points = 0, pollAloneMissed = 0;
    for (long long deadlineMs = 0; deadlineMs <= 1000; deadlineMs += 25)
        for (const long long fractionNs : fractionsNs)
        {
            const long long deadline = deadlineMs * kNsPerMs + fractionNs;
            for (const long long offsetNs : offsetsNs)
            {
                const long long finishAt = deadline + offsetNs < 0 ? 0 : deadline + offsetNs;
                for (const long long delayNs : stampDelaysNs)
                    for (const long long overNs : oversleepsNs)
                        for (const int slice : slices)
                        {
                            resetFakeWorld(finishAt, -1, 0);
                            g_fakeOversleepNs = overNs;
                            const bool answered = fakeCallerWait(deadline, finishAt, delayNs, slice, true);
                            if (answered) ASSERT_TRUE(finishAt <= deadline);                     // never a late release
                            if (finishAt + delayNs <= deadline) ASSERT_TRUE(answered);           // a timely stamp is kept
                            ASSERT_TRUE(g_fakeSteadyNs <= deadline + overNs);
                            resetFakeWorld(finishAt, -1, 0);
                            g_fakeOversleepNs = overNs;
                            if (finishAt + delayNs <= deadline && !fakeCallerWait(deadline, finishAt, delayNs, slice, false))
                                ++pollAloneMissed;
                            ++points;
                        }
            }
        }
    ASSERT_EQ(41 * 2 * 14 * 4 * 6 * 3, points);
    ASSERT_TRUE(pollAloneMissed > 0);
    // the finding's inputs: released at 9999 ms (1999 ms), each 2 ms poll oversleeping by 12 ms, stamped at once
    const long long cases[][2] = {{10000, 9999}, {2000, 1999}};
    for (const auto &c : cases)
    {
        resetFakeWorld(c[1] * kNsPerMs, -1, 0);
        g_fakeOversleepNs = 12 * kNsPerMs;
        ASSERT_TRUE(fakeCallerWait(c[0] * kNsPerMs, c[1] * kNsPerMs, 0, 2, true));
        resetFakeWorld(c[1] * kNsPerMs, -1, 0);
        g_fakeOversleepNs = 12 * kNsPerMs;
        ASSERT_FALSE(fakeCallerWait(c[0] * kNsPerMs, c[1] * kNsPerMs, 0, 2, false));   // the a3ad0e1d caller refused it
    }
}

namespace
{
// r18 (adversary 383db220:A6): an install check that answers "installed" at 80 ms, and a window's thread paused for 200 ms
// right after it started the worker (the detach seam), so no wedge is set when the check answers past a 40 ms deadline.
std::atomic<int> g_lateCheckReturned{0};
int installedCheckThatAnswersAt80Ms()
{
    std::this_thread::sleep_for(std::chrono::milliseconds(80));
    g_lateCheckReturned.fetch_add(1);
    return 1;
}
void waiterPausedFor200Ms()
{
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
}
struct LateStageSeamsScope
{
    LateStageSeamsScope()
    {
        g_lateCheckReturned.store(0);
        playback_backend::setInstalledCheckForTesting(installedCheckThatAnswersAt80Ms);
        playback_backend::setBeforeDetachForTesting(waiterPausedFor200Ms);
    }
    ~LateStageSeamsScope()
    {
        playback_backend::setBeforeDetachForTesting(nullptr);
        playback_backend::setInstalledCheckForTesting(nullptr);
        playback_backend::setProbeWaitMsForTesting(0);
    }
};
} // namespace

// r18 (adversary 383db220:A2, card PLAYBACK-BACKEND-DLL-CACHE-KEY-SOURCE-1): a frame (or probe) with no DLL beside the exe
// cached the loader's default/cuda miss, and after the DLL was installed the preset's re-observation (r17 f117acbd:A7) read
// "installed" from the file check but the probe returned the cached miss without loading anything, so the label said the load
// failed. An install check that sees the DLL now re-opens that one cached default miss for the next attempt; with no install
// check the miss stays cached (no per-frame file check).
TEST(PlaybackBackendApply, AnInstallCheckThatSeesTheDllAfterACachedDefaultMissLetsTheNextProbeLoadIt)
{
    Scope scope;   // (the probe's load time is not read: nullptr)
    ASSERT_EQ(0, llrpGpuPlaybackReconBackendInstalled());   // none beside the test binary
    ASSERT_EQ(0, llrpGpuPlaybackReconProbeBackend(CrashForensics::kCudaPlaybackReconBackendName, nullptr));   // the miss is cached
    CudaDllScope dll(true);   // the DLL is installed now (the seam stands in for its load and create)
    ASSERT_EQ(0, llrpGpuPlaybackReconProbeBackend(CrashForensics::kCudaPlaybackReconBackendName, nullptr));   // no check: cached
    ASSERT_QSTR_EQ(QStringLiteral(""), QString::fromStdString(createdNames()));
    ASSERT_EQ(1, llrpGpuPlaybackReconBackendInstalled());   // the check sees it...
    ASSERT_EQ(1, llrpGpuPlaybackReconProbeBackend(CrashForensics::kCudaPlaybackReconBackendName, nullptr));   // ...the probe loads it
    ASSERT_QSTR_EQ(QStringLiteral("[cuda]"), QString::fromStdString(createdNames()));
}

// r18 (adversary 383db220:A2): the same through the backend's own route: the preset turned on after the DLL was added reads
// CUDA usable, not "load or create failed", when a probe had already cached the miss.
TEST(PlaybackBackendApply, ThePresetTurnedOnAfterTheDllWasAddedLoadsItEvenAfterACachedMiss)
{
    Scope scope;
    playback_backend::resetProbeLatchForTesting();
    ASSERT_EQ(0, llrpGpuPlaybackReconProbeBackend(CrashForensics::kCudaPlaybackReconBackendName, nullptr));   // a frame's miss
    playback_backend::writeSetting(playback_backend::Backend::Cpu);
    playback_backend::applyAtStartup(false, false);   // CPU start: the menu's file check reads "not installed"
    ASSERT_EQ(0, playback_backend::sessionProbe().installed);
    CudaDllScope dll(true);
    playback_backend::profilingPresetChanged(true);
    ASSERT_TRUE(playback_backend::sessionProbe().cuda == playback_backend::Probe::Cuda::Usable);
    playback_backend::profilingPresetChanged(false);
}

// PLAYBACK-BACKEND-SETTING-UI-1 r19 (adversary 4dd9315f:A1, card PLAYBACK-BACKEND-PRESET-LABEL-AMAZE-ROUTE-1): the preset on at
// startup with no DLL beside the binary applies its full CUDA environment and labels "CPU recon (profiling preset: not
// installed)". A DLL added before the first clip was loaded by the playback route's preload, and CUDA recon ran under that
// label. The absence is pinned in the loader: the preload loads nothing until the preset accepted again re-observes the DLL,
// and then the label says CUDA.
TEST(PlaybackBackendApply, ADllAddedAfterAPresetStartReadNotInstalledRunsNoCudaReconUnderThatLabel)
{
    Scope scope;
    playback_backend::resetProbeLatchForTesting();
    CrashForensics::setCudaPlaybackProfilingSettingsEnabled(true);
    playback_backend::applyAtStartup(false, false);   // no DLL beside the binary
    ASSERT_QSTR_EQ(QStringLiteral("CPU recon (profiling preset: not installed)"), labelNow());
    assertPresetOnly(true);
    {
        CudaDllScope dll(true);   // the DLL is added now, before any clip
        ASSERT_EQ(0, llrpGpuPlaybackReconPreloadBackend(nullptr));   // the playback route's preload (MainWindow) loads nothing
        ASSERT_EQ(0, llrpGpuPlaybackReconProbeBackend(CrashForensics::kCudaPlaybackReconBackendName, nullptr));
        ASSERT_EQ(std::string(), createdNames());
        ASSERT_QSTR_EQ(QStringLiteral("CPU recon (profiling preset: not installed)"), labelNow());
        playback_backend::profilingPresetChanged(true);   // accepted again: the install check sees the DLL, the probe loads it
        ASSERT_EQ(std::string("[cuda]"), createdNames());
        ASSERT_QSTR_EQ(QStringLiteral("CUDA (profiling preset)"), labelNow());
        ASSERT_EQ(1, llrpGpuPlaybackReconPreloadBackend(nullptr));
    }
    CrashForensics::setCudaPlaybackProfilingSettingsEnabled(false);
    playback_backend::profilingPresetChanged(false);
}

namespace
{
int installedCheckThatReadsTheDll()
{
    return 1;
}
} // namespace

// r19 (adversary 6a14e44d:A7 = a3ad0e1d:A4 reverse case, card PLAYBACK-BACKEND-DLL-CACHE-KEY-SOURCE-1): the first file check
// read the DLL (installed=1), the loader's own read found it gone and cached the default miss, and the session kept
// Unavailable with installed=1. With the DLL restored, the preset turned on skipped the re-check (it re-checked only
// installed=0), and the cached miss refused the restored DLL: "load or create failed" under a usable DLL. Any unavailable
// answer is observed again now.
TEST(PlaybackBackendApply, ThePresetTurnedOnReobservesAnyUnavailableAnswerAndLoadsARestoredDll)
{
    Scope scope;
    playback_backend::resetProbeLatchForTesting();
    playback_backend::writeSetting(playback_backend::Backend::Auto);
    playback_backend::setInstalledCheckForTesting(installedCheckThatReadsTheDll);   // the first read sees the DLL...
    playback_backend::applyAtStartup(false, false);   // ...the loader's read finds none beside the binary: a cached miss
    playback_backend::setInstalledCheckForTesting(nullptr);
    ASSERT_TRUE(playback_backend::sessionProbe().cuda == playback_backend::Probe::Cuda::Unavailable);
    ASSERT_EQ(1, playback_backend::sessionProbe().installed);
    {
        CudaDllScope dll(true);   // restored
        playback_backend::profilingPresetChanged(true);
        ASSERT_EQ(std::string("[cuda]"), createdNames());
        ASSERT_TRUE(playback_backend::sessionProbe().cuda == playback_backend::Probe::Cuda::Usable);
        ASSERT_QSTR_EQ(QStringLiteral("CUDA (profiling preset)"), labelNow());
    }
    playback_backend::profilingPresetChanged(false);
}

// PLAYBACK-BACKEND-SETTING-UI-1 r22 (adversary a60c26df:A5 = 48141834:A7): only the default key's cached miss could be
// re-opened, so an explicit MLVAPP_GPU_PLAYBACK_RECON_DLL whose file was absent at the first load kept its cached miss for
// the whole session: the install check answers -1 for an explicit path (it cannot read the user's search), and the loader
// returned the miss without loading the restored DLL. An install check now re-opens the cached miss of either key once.
TEST(PlaybackBackendApply, AnInstallCheckReopensTheCachedMissOfAnExplicitDllPath)
{
    Scope scope;
    qputenv("MLVAPP_GPU_PLAYBACK_RECON_DLL", QByteArrayLiteral("C:\\no-such-dir-r22\\igpu_recon_cuda.dll"));
    // (the probe's load time is not read: nullptr)
    ASSERT_EQ(0, llrpGpuPlaybackReconProbeBackend("cuda", nullptr));   // the explicit file is absent: the miss is cached
    ASSERT_EQ(-1, llrpGpuPlaybackReconBackendInstalled());              // the real check of an explicit path (no seam yet)
    CudaDllScope dll(true);                                              // the DLL is restored at that path (the seam's load)
    ASSERT_EQ(1, llrpGpuPlaybackReconProbeBackend("cuda", nullptr));    // the check re-opened the miss: the probe loads it
    ASSERT_EQ(std::string("[cuda]"), createdNames());
    ASSERT_EQ(1, llrpGpuPlaybackReconProbeBackend("cuda", nullptr));    // the loaded backend is reused, no second create
    ASSERT_EQ(std::string("[cuda]"), createdNames());
}

// r22 (a60c26df:A5 input): with no install check the explicit miss stays cached (no per-frame load attempt), and one install
// check re-opens it for one attempt only.
TEST(PlaybackBackendApply, AnExplicitDllPathsCachedMissIsReopenedOncePerInstallCheck)
{
    Scope scope;
    qputenv("MLVAPP_GPU_PLAYBACK_RECON_DLL", QByteArrayLiteral("C:\\no-such-dir-r22\\igpu_recon_cuda.dll"));
    ASSERT_EQ(0, llrpGpuPlaybackReconProbeBackend("cuda", nullptr));
    {
        CudaDllScope dll(false);   // restored, but the device is absent: the create fails
        ASSERT_EQ(0, llrpGpuPlaybackReconProbeBackend("cuda", nullptr));   // no check: the cached miss, nothing created
        ASSERT_EQ(std::string(), createdNames());
        ASSERT_EQ(1, llrpGpuPlaybackReconBackendInstalled());            // a check (the seam stands in for the file)
        ASSERT_EQ(0, llrpGpuPlaybackReconProbeBackend("cuda", nullptr));   // one attempt: create runs and fails
        ASSERT_EQ(std::string("[cuda]"), createdNames());
        ASSERT_EQ(0, llrpGpuPlaybackReconProbeBackend("cuda", nullptr));   // cached again: no second create
        ASSERT_EQ(std::string("[cuda]"), createdNames());
    }
}

// r22 (a60c26df:A5 = 48141834:A7, through the backend's route): Playback/Backend=auto with an explicit DLL path absent at
// startup, the DLL then put at that exact path and the CUDA profiling preset accepted: the preset's re-observation loads it.
TEST(PlaybackBackendApply, ThePresetAcceptedAfterAnExplicitDllWasRestoredLoadsIt)
{
    Scope scope;
    playback_backend::resetProbeLatchForTesting();
    playback_backend::writeSetting(playback_backend::Backend::Auto);
    qputenv("MLVAPP_GPU_PLAYBACK_RECON_DLL", QByteArrayLiteral("C:\\no-such-dir-r22\\igpu_recon_cuda.dll"));
    playback_backend::applyAtStartup(false, false);   // the explicit file is absent: the loader caches the miss
    ASSERT_TRUE(playback_backend::sessionProbe().cuda != playback_backend::Probe::Cuda::Usable);
    {
        CudaDllScope dll(true);   // restored at that exact path; the environment is unchanged
        playback_backend::profilingPresetChanged(true);
        ASSERT_EQ(std::string("[cuda]"), createdNames());
        ASSERT_TRUE(playback_backend::sessionProbe().cuda == playback_backend::Probe::Cuda::Usable);
    }
    playback_backend::profilingPresetChanged(false);
}

namespace
{
// r22 (adversary a60c26df:A6): what a render worker would see the moment the preset change's pins hold their final value.
struct PinMoment { int calls = 0; int absencePinned = -1; int pinnedOff = -1; QString label; };
PinMoment g_pinMoment;
void recordPinMoment()
{
    ++g_pinMoment.calls;
    g_pinMoment.absencePinned = llrpGpuPlaybackReconDefaultAbsencePinned();
    g_pinMoment.pinnedOff = llrpGpuPlaybackReconPinnedOff();
    g_pinMoment.label = playback_backend::sessionLabel(playback_backend::sessionDecision(), llrpGpuCudaSuppressed() != 0, false);
}
struct PinMomentScope
{
    PinMomentScope() { g_pinMoment = PinMoment(); playback_backend::setAfterPresetPinsForTesting(recordPinMoment); }
    ~PinMomentScope() { playback_backend::setAfterPresetPinsForTesting(nullptr); }
};
bool isPinnedLabel(const QString &label)
{
    return label.contains(QStringLiteral("not installed")) || label.contains(QStringLiteral("GPU safe start"));
}
// The invariant: a lifted pin never stands beside the label that pinned it (a render worker passes the pin check then).
std::string pinMomentDefect()
{
    if (g_pinMoment.calls != 1) return "the seam ran " + std::to_string(g_pinMoment.calls) + " times";
    if (g_pinMoment.absencePinned == 0 && g_pinMoment.pinnedOff == 0 && isPinnedLabel(g_pinMoment.label))
        return "pins lifted under the label " + g_pinMoment.label.toStdString();
    return std::string();
}
} // namespace

// PLAYBACK-BACKEND-SETTING-UI-1 r22 (adversary a60c26df:A6, not-installed variant): the preset already on with no default DLL,
// the DLL installed, the preset accepted again. The pin was lifted at :297 before the CUDA label was published at :303, so a
// render worker between them passed the pin check and ran CUDA recon while the session still read "not installed". The pins
// are lifted only after the new label is published now.
TEST(PlaybackBackendApply, ThePresetAcceptedAgainLiftsTheAbsencePinOnlyAfterTheCudaLabelIsPublished)
{
    Scope scope;
    playback_backend::resetProbeLatchForTesting();
    CrashForensics::setCudaPlaybackProfilingSettingsEnabled(true);
    playback_backend::applyAtStartup(false, false);   // no DLL beside the binary
    ASSERT_QSTR_EQ(QStringLiteral("CPU recon (profiling preset: not installed)"), labelNow());
    ASSERT_EQ(1, llrpGpuPlaybackReconDefaultAbsencePinned());
    {
        CudaDllScope dll(true);
        PinMomentScope moment;
        playback_backend::profilingPresetChanged(true);
        ASSERT_EQ(std::string(), pinMomentDefect());
        ASSERT_QSTR_EQ(QStringLiteral("CUDA (profiling preset)"), g_pinMoment.label);
        ASSERT_EQ(0, llrpGpuPlaybackReconDefaultAbsencePinned());
    }
    CrashForensics::setCudaPlaybackProfilingSettingsEnabled(false);
    playback_backend::profilingPresetChanged(false);
}

extern "C" int llrpGpuExportTryTrustedProbeForTesting(const llrpGpuPlaybackReconState_t *state, const uint16_t *raw_input_bayer14,
                                                      size_t raw_image_size, uint16_t *output_bayer16);

// PLAYBACK-BACKEND-SETTING-UI-1 r24 (adversary d7d4c8d1:A2): the "not installed" absence pin held only the default DLL's key.
// Under "CPU recon (profiling preset: not installed)" the raw worker's export lookup took an explicit MLVAPP_GPU_EXPORT_DLL
// (and a playback lookup an explicit MLVAPP_GPU_PLAYBACK_RECON_DLL set after the label), passed the pin and created a CUDA
// backend for the displayed frame. The pin refuses every key now, as the safe-start pin does. Each lookup is driven through
// its real entry: the trusted export run (prefer_playback_dll=0) and the playback preload (prefer_playback_dll=1).
TEST(PlaybackBackendApply, TheNotInstalledPinRefusesAnExplicitExportOrPlaybackDllPathAsWellAsTheDefault)
{
    static int raw2ev[4] = {0, 0, 0, 0}, ev2raw[4] = {0, 0, 0, 0};
    static double mix[4] = {0.0, 0.0, 0.0, 0.0}, fullres[4] = {0.0, 0.0, 0.0, 0.0};
    static float randn[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    for (int lookup = 0; lookup < 2; ++lookup)
    {
        Scope scope;
        playback_backend::resetProbeLatchForTesting();
        CrashForensics::setCudaPlaybackProfilingSettingsEnabled(true);
        playback_backend::applyAtStartup(false, false);   // no DLL beside the binary
        ASSERT_QSTR_EQ(QStringLiteral("CPU recon (profiling preset: not installed)"), labelNow());
        ASSERT_EQ(1, llrpGpuPlaybackReconDefaultAbsencePinned());
        ASSERT_EQ(0, llrpGpuPlaybackReconPinnedOff());
        {
            CudaDllScope dll(false);   // a create that answers NULL: the call itself is the defect, and no backend is used
            if (lookup == 0)
            {
                // the adversary's input: the playback key names the default, the export key an explicit DLL, trusted mode on
                qputenv("MLVAPP_GPU_PLAYBACK_RECON_DLL", QByteArrayLiteral("<application directory>\\igpu_recon_cuda.dll"));
                qputenv("MLVAPP_GPU_EXPORT_DLL", QByteArrayLiteral("C:\\GPU Kits\\!release\\igpu_recon_cuda.dll"));
                qputenv("MLVAPP_GPU_EXPORT", QByteArrayLiteral("1"));
                qputenv("MLVAPP_GPU_EXPORT_TRUSTED", QByteArrayLiteral("1"));
                llrpGpuPlaybackReconState_t state = {};
                state.valid = 1;
                state.width = 4;
                state.height = 4;
                state.black_level = 100;
                state.white_level = 65535;
                state.white_darkened = 65535;
                state.interp_method = 1;
                state.is_bright[0] = 1;
                state.is_bright[1] = 1;
                state.raw2ev = raw2ev;
                state.ev2raw = ev2raw;
                state.mix_curve = mix;
                state.fullres_curve = fullres;
                state.randn05 = randn;
                std::vector<uint16_t> input(16, 100), output(16, 0);
                ASSERT_EQ(0, llrpGpuExportTryTrustedProbeForTesting(&state, input.data(), input.size() * sizeof(uint16_t),
                                                                   output.data()));
            }
            else
            {
                qputenv("MLVAPP_GPU_PLAYBACK_RECON_DLL", QByteArrayLiteral("C:\\GPU Kits\\!release\\igpu_recon_cuda.dll"));
                ASSERT_EQ(0, llrpGpuPlaybackReconPreloadBackend(nullptr));   // the answer and the create count, never a duration
            }
            ASSERT_EQ(std::string(), createdNames());
            ASSERT_EQ(1, llrpGpuPlaybackReconDefaultAbsencePinned());
        }
        CrashForensics::setCudaPlaybackProfilingSettingsEnabled(false);
        playback_backend::profilingPresetChanged(false);
    }
}

// r22 (a60c26df:A6, safe-start variant): the preset on under a saved GPU safe start, the safe start lifted at clip open, the
// preset accepted again: the recon-off pin is lifted only after the CUDA label replaces "GPU safe start".
TEST(PlaybackBackendApply, ThePresetAcceptedAgainLiftsTheSafeStartPinOnlyAfterTheCudaLabelIsPublished)
{
    Scope scope;
    playback_backend::resetProbeLatchForTesting();
    CrashForensics::setCudaPlaybackProfilingSettingsEnabled(true);
    llrpSetGpuCudaSuppressed(1);
    {
        CudaDllScope dll(true);
        playback_backend::applyAtStartup(false, false);
        ASSERT_QSTR_EQ(QStringLiteral("CPU recon (profiling preset: GPU safe start)"), labelNow(false));
        ASSERT_EQ(1, llrpGpuPlaybackReconPinnedOff());
        llrpSetGpuCudaSuppressed(0);   // clip open lifts the safe start
        PinMomentScope moment;
        playback_backend::profilingPresetChanged(true);
        ASSERT_EQ(std::string(), pinMomentDefect());
        ASSERT_QSTR_EQ(QStringLiteral("CUDA (profiling preset)"), g_pinMoment.label);
    }
    CrashForensics::setCudaPlaybackProfilingSettingsEnabled(false);
    playback_backend::profilingPresetChanged(false);
}

// r22 (a60c26df:A6 sibling, the preset turned off): the pins were lifted at :312 before the "turned off" label replaced the
// pinned one; the user's own GPU request left in the environment then ran CUDA recon under "not installed". Same order now.
TEST(PlaybackBackendApply, ThePresetTurnedOffLiftsItsPinsOnlyAfterItsLabelIsReplaced)
{
    Scope scope;
    playback_backend::resetProbeLatchForTesting();
    CrashForensics::setCudaPlaybackProfilingSettingsEnabled(true);
    playback_backend::applyAtStartup(false, false);   // no DLL beside the binary
    ASSERT_QSTR_EQ(QStringLiteral("CPU recon (profiling preset: not installed)"), labelNow());
    CrashForensics::setCudaPlaybackProfilingSettingsEnabled(false);
    PinMomentScope moment;
    playback_backend::profilingPresetChanged(false);
    ASSERT_EQ(std::string(), pinMomentDefect());
    ASSERT_FALSE(isPinnedLabel(g_pinMoment.label));
    ASSERT_EQ(0, llrpGpuPlaybackReconDefaultAbsencePinned());
}

namespace
{
// r22 (adversary 25cc9c1e:A1): a create that the probe deadline overtakes (the wedge is set while it runs), returning NULL or
// a backend.
void *createThatReturnsNullAfterTheWedge(const char *)
{
    llrpGpuPlaybackReconSetWedged(1);
    return nullptr;
}
void *createThatReturnsABackendAfterTheWedge(const char *)
{
    llrpGpuPlaybackReconSetWedged(1);
    return &g_cudaBackendSentinel;
}
} // namespace

// PLAYBACK-BACKEND-SETTING-UI-1 r22 (adversary 25cc9c1e:A1): r19 (6a14e44d:A3) left a create that returned a backend after the
// deadline untouched, but one that returned NULL skipped that check, and create_failed -> mark_unavailable -> release ran the
// DLL's error drain and FreeLibrary (its process-detach code) after the deadline. Either answer now gets no teardown: the
// loader is marked unavailable and nothing of the DLL is called.
TEST(PlaybackBackendApply, ACreateThatReturnsAfterTheDeadlineRunsNoTeardownWhateverItReturns)
{
    Scope scope;
    std::string defects;
    for (void *(*create)(const char *) : {createThatReturnsNullAfterTheWedge, createThatReturnsABackendAfterTheWedge})
    {
        playback_backend::resetProbeLatchForTesting();
        llrpResetGpuExportBackendForTesting();
        llrpSetGpuReconCreateForTesting(create);
        const int before = llrpGpuExportBackendReleasesForTesting();
        const int answer = llrpGpuPlaybackReconProbeBackend("cuda", nullptr);
        const int teardowns = llrpGpuExportBackendReleasesForTesting() - before;
        const char *which = create == createThatReturnsNullAfterTheWedge ? "null" : "backend";
        if (answer != 0) defects += std::string("[") + which + " answered " + std::to_string(answer) + "]";
        if (teardowns != 0) defects += std::string("[") + which + " ran " + std::to_string(teardowns) + " teardown(s)]";
        if (llrpGpuExportBackendUnavailableForTesting() != 1) defects += std::string("[") + which + " not marked unavailable]";
        llrpSetGpuReconCreateForTesting(nullptr);
    }
    playback_backend::resetProbeLatchForTesting();
    ASSERT_EQ(std::string(), defects);
}

// PLAYBACK-BACKEND-SETTING-UI-1 r22 (adversary 25cc9c1e:A2): a preset start whose observation failed (the probe thread could not
// start: Unavailable with installed=-1, no refusal latch) labelled "CPU recon (profiling preset: ...)" while neither pin held,
// and the preset's CUDA rows let a later preload create and run CUDA recon under that label. Property over every observation
// the preset can label: a CPU-recon label always comes with a pin, and a CUDA label never does.
TEST(PlaybackBackendApply, EveryPresetCpuReconLabelComesWithALoaderPin)
{
    using Cuda = playback_backend::Probe::Cuda;
    std::string defects;
    int points = 0;
    for (Cuda cuda : {Cuda::NotProbed, Cuda::Usable, Cuda::Unavailable, Cuda::Suppressed})
        for (int installed : {-1, 0, 1})
            for (const char *reason : {"", "not installed", "probe timed out", "backend load or create failed", "probe thread could not start"})
            {
                playback_backend::Probe probe;
                probe.cuda = cuda;
                probe.installed = installed;
                probe.reason = QString::fromLatin1(reason);
                playback_backend::Decision d;
                playback_backend::presetDecision(d, probe, QStringLiteral("profiling preset turned on"));
                const bool cpuRecon = d.label.startsWith(QStringLiteral("CPU recon"));
                const bool pinned = playback_backend::pinsDefaultAbsence(d, probe) || playback_backend::pinsReconOff(d, probe);
                ++points;
                if (cpuRecon != pinned)
                    defects += "[cuda=" + std::to_string(static_cast<int>(cuda)) + " installed=" + std::to_string(installed)
                               + " reason=" + reason + " label=" + d.label.toStdString() + (pinned ? " pinned]" : " unpinned]");
            }
    ASSERT_EQ(std::string(), defects);
    ASSERT_EQ(4 * 3 * 5, points);
}

// r22 (25cc9c1e:A2, through applyAtStartup): the preset on, a usable DLL, and an observation that fails without a refusal
// latch (here the install check answers -1 and the probe reads Unavailable): recon is pinned off under the CPU-recon label, so
// the playback route's preload creates nothing; the preset accepted again observes CUDA and lifts it.
TEST(PlaybackBackendApply, APresetStartWhoseObservationFailedRunsNoCudaReconUnderItsCpuLabel)
{
    Scope scope;
    playback_backend::resetProbeLatchForTesting();
    CrashForensics::setCudaPlaybackProfilingSettingsEnabled(true);
    // r23: the install check reads the DLL (installed=1), so the failed observation is not "not installed" (whose absence pin
    // already held); without this seam the host's empty application directory answered 0 and the row tested the other pin.
    // Restored by a guard: an assertion that returns early must not leave it set for the rows after this one.
    struct InstalledCheckReadsTheDll
    {
        InstalledCheckReadsTheDll() { playback_backend::setInstalledCheckForTesting(installedCheckThatReadsTheDll); }
        ~InstalledCheckReadsTheDll() { playback_backend::setInstalledCheckForTesting(nullptr); }
    } installedSeam;
    {
        // the pins are read inside this scope: CudaDllScope's reset (llrpResetGpuExportBackendForTesting) clears them
        CudaDllScope dll(false);   // the observation fails: the create finds no device
        playback_backend::applyAtStartup(false, false);
        ASSERT_TRUE(labelNow().startsWith(QStringLiteral("CPU recon (profiling preset: ")));
        ASSERT_EQ(1, playback_backend::sessionProbe().installed);
        ASSERT_EQ(0, llrpGpuPlaybackReconDefaultAbsencePinned());
        ASSERT_EQ(1, llrpGpuPlaybackReconPinnedOff());
        ASSERT_EQ(std::string("[cuda]"), createdNames());   // the startup probe's own create, which found no device
        g_createdNames.clear();
        g_cudaDevicePresent = true;   // resources recover before the first clip
        ASSERT_EQ(0, llrpGpuPlaybackReconPreloadBackend(nullptr));   // the playback route's preload creates nothing
        ASSERT_EQ(std::string(), createdNames());
        ASSERT_TRUE(labelNow().startsWith(QStringLiteral("CPU recon (profiling preset: ")));
    }
    {
        CudaDllScope dll(true);
        playback_backend::profilingPresetChanged(true);   // accepted again: observed usable, the label says CUDA, no pin
        ASSERT_QSTR_EQ(QStringLiteral("CUDA (profiling preset)"), labelNow());
        ASSERT_EQ(0, llrpGpuPlaybackReconPinnedOff());
        ASSERT_EQ(1, llrpGpuPlaybackReconPreloadBackend(nullptr));
    }
    CrashForensics::setCudaPlaybackProfilingSettingsEnabled(false);
    playback_backend::profilingPresetChanged(false);
}

namespace
{
// r19 (adversary 6a14e44d:A3): the probe thread's deadline as it stands when create returns: create samples the loader's clock
// and moves this thread's deadline to that sample plus g_deadlineOffsetUs (negative or 0: create returned at or after it).
std::atomic<long long> g_deadlineOffsetUs{0};
std::atomic<int> g_lateCreates{0};
void *createThatReturnsAgainstTheDeadline(const char *backendName)
{
    g_lateCreates.fetch_add(1);
    const long long offset = g_deadlineOffsetUs.load();
    const long long now = llrpGpuPlaybackReconProbeClockNow();
    // the setter takes microseconds left from the sample; a past deadline is the sample itself less the lateness in ticks
    if (offset >= 0) llrpGpuPlaybackReconSetProbeDeadlineForThisThread(now, offset);
    else llrpGpuPlaybackReconSetProbeDeadlineForThisThread(now + offset * 10, 0);   // QPC ticks >= 10 MHz: at least |offset| us
    (void)backendName;
    return &g_cudaBackendSentinel;
}
} // namespace

// r19 (adversary 6a14e44d:A3, card PLAYBACK-BACKEND-PROBE-WAIT-WALL-CLOCK-1): the loader read the probe thread's deadline before
// the create, but a create that returned after it went on to the backend's ABI call (DLL code) and was cached and used. Sweep
// (TIMING-BOUND-SWEEP): the deadline as it stands when create returns, from 1000 us before the return to the return itself in
// 25 us steps (late: refused, nothing cached as usable, no second create on the next attempt), and 250 ms to 10 s after it
// (timely: used). The clock is the loader's own (QPC); the timely side keeps a 250 ms margin so a descheduled test thread cannot
// move a point across the bound, and the late side is late by construction (the deadline is at or before the sample).
TEST(PlaybackBackendApply, ACreateThatReturnsAfterTheProbeDeadlineIsNeverUsedAcrossEveryLatenessAndMargin)
{
    int points = 0, lateUsed = 0, timelyRefused = 0, secondCreates = 0;
    std::string firstMiss;
    std::vector<long long> offsets;
    for (int k = 0; k <= 40; ++k) offsets.push_back(-1000LL + 25LL * k);   // -1000 .. 0
    for (const long long margin : {250000LL, 500000LL, 1000000LL, 10000000LL}) offsets.push_back(margin);
    for (const long long offset : offsets)
    {
        Scope scope;
        llrpSetGpuReconCreateForTesting(createThatReturnsAgainstTheDeadline);
        g_deadlineOffsetUs.store(offset);
        g_lateCreates.store(0);
        const int usable = llrpGpuPlaybackReconProbeBackend(CrashForensics::kCudaPlaybackReconBackendName, nullptr);
        llrpGpuPlaybackReconSetProbeDeadlineForThisThread(0, 0);   // this thread's deadline: none again
        const bool late = offset <= 0;
        ++points;
        if (late && usable != 0 && lateUsed++ == 0) firstMiss = "late used at " + std::to_string(offset);
        if (!late && usable != 1 && timelyRefused++ == 0) firstMiss = "timely refused at " + std::to_string(offset);
        if (late)
        {
            // the late backend stays unusable: the next attempt neither uses it nor creates again
            if (llrpGpuPlaybackReconProbeBackend(CrashForensics::kCudaPlaybackReconBackendName, nullptr) != 0 && lateUsed++ == 0)
                firstMiss = "late backend used on the next attempt at " + std::to_string(offset);
            if (g_lateCreates.load() != 1) ++secondCreates;
        }
        llrpSetGpuReconCreateForTesting(nullptr);
    }
    ASSERT_EQ(std::string(), firstMiss);
    ASSERT_EQ(0, lateUsed);
    ASSERT_EQ(0, timelyRefused);
    ASSERT_EQ(0, secondCreates);
    ASSERT_EQ(41 + 4, points);
}

namespace
{
// r23 (adversary 25cc9c1e:A1): the r19 create against the deadline, answering NULL (a create that failed) when asked to
std::atomic<int> g_createAnswersNull{0};
void *createThatAnswersNullOrABackendAgainstTheDeadline(const char *backendName)
{
    void *const backend = createThatReturnsAgainstTheDeadline(backendName);
    return g_createAnswersNull.load() ? nullptr : backend;
}
} // namespace

// PLAYBACK-BACKEND-SETTING-UI-1 r23 (adversary 25cc9c1e:A1): the r19 sweep above covered a late create that returned a backend.
// One that returned NULL skipped the post-create wedge read and went to create_failed, whose release ran the DLL's error drain
// and FreeLibrary after the deadline. Sweep (TIMING-BOUND-SWEEP) over the same deadline offsets (1000 us before the return to
// the return itself in 25 us steps, then 250 ms to 10 s after it) x both answers (NULL, a backend), teardowns counted by the
// release counter: late = no teardown, refused, marked unavailable, whatever it answered; timely NULL = one teardown (the
// failed create is unloaded before the deadline); timely backend = used, no teardown.
TEST(PlaybackBackendApply, ALateCreateRunsNoTeardownAcrossEveryLatenessAndEitherAnswer)
{
    int points = 0;
    std::string defects;
    std::vector<long long> offsets;
    for (int k = 0; k <= 40; ++k) offsets.push_back(-1000LL + 25LL * k);   // -1000 .. 0
    for (const long long margin : {250000LL, 500000LL, 1000000LL, 10000000LL}) offsets.push_back(margin);
    for (const int answersNull : {1, 0})
        for (const long long offset : offsets)
        {
            Scope scope;
            llrpSetGpuReconCreateForTesting(createThatAnswersNullOrABackendAgainstTheDeadline);
            g_createAnswersNull.store(answersNull);
            g_deadlineOffsetUs.store(offset);
            const int before = llrpGpuExportBackendReleasesForTesting();
            const int usable = llrpGpuPlaybackReconProbeBackend(CrashForensics::kCudaPlaybackReconBackendName, nullptr);
            const int teardowns = llrpGpuExportBackendReleasesForTesting() - before;
            llrpGpuPlaybackReconSetProbeDeadlineForThisThread(0, 0);   // this thread's deadline: none again
            const bool late = offset <= 0;
            const int wantUsable = (!late && !answersNull) ? 1 : 0;
            const int wantTeardowns = (!late && answersNull) ? 1 : 0;
            const std::string at = std::string(answersNull ? "[null" : "[backend") + " at " + std::to_string(offset) + "us: ";
            if (usable != wantUsable) defects += at + "usable " + std::to_string(usable) + "]";
            if (teardowns != wantTeardowns) defects += at + std::to_string(teardowns) + " teardown(s)]";
            if (late && llrpGpuExportBackendUnavailableForTesting() != 1) defects += at + "not marked unavailable]";
            ++points;
            llrpSetGpuReconCreateForTesting(nullptr);
        }
    g_createAnswersNull.store(0);
    ASSERT_EQ(std::string(), defects);
    ASSERT_EQ(2 * (41 + 4), points);
}

// r19 (adversary 6a14e44d:A6, card PLAYBACK-BACKEND-PRESET-LABEL-AMAZE-ROUTE-1): the preset on at startup under a saved GPU
// safe start labels "CPU recon (profiling preset: GPU safe start)" and applies its CUDA environment. A clip open that lifts the
// safe start (the GL surface shows another driver) let the playback preload start CUDA recon under that label. Recon is pinned
// off now until the session observes CUDA again (the preset accepted again), and then the label says CUDA.
TEST(PlaybackBackendApply, ASafeStartLiftedAtClipOpenRunsNoCudaReconUnderTheSafeStartLabel)
{
    Scope scope;
    playback_backend::resetProbeLatchForTesting();
    CrashForensics::setCudaPlaybackProfilingSettingsEnabled(true);
    llrpSetGpuCudaSuppressed(1);   // a saved GPU safe start
    {
        CudaDllScope dll(true);   // a usable DLL beside the binary
        playback_backend::applyAtStartup(false, false);
        ASSERT_QSTR_EQ(QStringLiteral("CPU recon (profiling preset: GPU safe start)"), labelNow(false));
        ASSERT_EQ(std::string(), createdNames());
        llrpSetGpuCudaSuppressed(0);   // clip open lifts the safe start
        ASSERT_EQ(0, llrpGpuPlaybackReconPreloadBackend(nullptr));   // the playback route's preload loads nothing
        ASSERT_EQ(std::string(), createdNames());
        ASSERT_QSTR_EQ(QStringLiteral("CPU recon (profiling preset: GPU safe start)"), labelNow(false));
        playback_backend::profilingPresetChanged(true);   // accepted again: CUDA is observed now
        ASSERT_EQ(std::string("[cuda]"), createdNames());
        ASSERT_QSTR_EQ(QStringLiteral("CUDA (profiling preset)"), labelNow(false));
        ASSERT_EQ(1, llrpGpuPlaybackReconPreloadBackend(nullptr));
    }
    CrashForensics::setCudaPlaybackProfilingSettingsEnabled(false);
    playback_backend::profilingPresetChanged(false);
}

namespace
{
// r19 (self-review of e9f76751): the loader's pins as the session's own probe finds them when it creates the backend
std::atomic<int> g_pinsSeenAtCreate{-1};
int pinsNow()
{
    return (llrpGpuPlaybackReconDefaultAbsencePinned() ? 1 : 0) + (llrpGpuPlaybackReconPinnedOff() ? 2 : 0);
}
void *createThatRecordsThePins(const char *backendName)
{
    g_pinsSeenAtCreate.store(pinsNow());
    (void)backendName;
    return &g_cudaBackendSentinel;
}
} // namespace

// r19 (incomplete-fix sweep of 4dd9315f:A1 and 6a14e44d:A6 in e9f76751): the session lifted its pins BEFORE its re-observation
// (observeCuda lifted the safe-start pin before starting the probe, the install check lifted the absence pin before the probe
// ran), so for the whole probe a render worker could load the DLL under the old "not installed" / "GPU safe start" label. The
// pins stand while the probe runs (its own thread alone loads past them) and are set again from its answer.
TEST(PlaybackBackendApply, TheLoadersPinsStandWhileTheSessionReobservesAndLiftOnlyFromItsAnswer)
{
    for (int safeStart = 0; safeStart < 2; ++safeStart)
    {
        Scope scope;
        playback_backend::resetProbeLatchForTesting();
        CrashForensics::setCudaPlaybackProfilingSettingsEnabled(true);
        if (safeStart) llrpSetGpuCudaSuppressed(1);
        playback_backend::applyAtStartup(false, false);   // no DLL beside the binary, or a saved safe start
        const int pinned = safeStart ? 2 : 1;
        ASSERT_EQ(pinned, pinsNow());
        llrpSetGpuCudaSuppressed(0);   // the safe start lifted at clip open
        g_pinsSeenAtCreate.store(-1);
        llrpSetGpuReconCreateForTesting(createThatRecordsThePins);   // a usable DLL now
        playback_backend::profilingPresetChanged(true);              // accepted again: observed now
        ASSERT_EQ(pinned, g_pinsSeenAtCreate.load());                // the pin stood while the probe ran
        ASSERT_EQ(0, pinsNow());                                     // and was lifted from its answer
        ASSERT_QSTR_EQ(QStringLiteral("CUDA (profiling preset)"), labelNow(false));
        llrpResetGpuExportBackendForTesting();
        llrpSetGpuReconCreateForTesting(nullptr);
        CrashForensics::setCudaPlaybackProfilingSettingsEnabled(false);
        playback_backend::profilingPresetChanged(false);
    }
}

// r18 (adversary 383db220:A4, card PLAYBACK-BACKEND-PRESET-LABEL-AMAZE-ROUTE-1): Playback/Backend=cpu with MLVAPP_GPU_EXPORT=1
// and _TRUSTED=1 labelled the session "CPU" while the raw worker ran CUDA recon into the displayed HQ Dual ISO frame. The start
// is unmanaged ("Environment") now, and so is the preset turned off while that switch is on.
TEST(PlaybackBackendApply, TheRawWorkersGpuExportSwitchMakesTheStartAndThePresetOffUnmanaged)
{
    {
        Scope scope;   // restores MLVAPP_GPU_EXPORT and _TRUSTED
        qputenv("MLVAPP_GPU_EXPORT", "1");
        qputenv("MLVAPP_GPU_EXPORT_TRUSTED", "1");
        playback_backend::writeSetting(playback_backend::Backend::Cpu);
        playback_backend::applyAtStartup(false, false);
        ASSERT_FALSE(playback_backend::sessionDecision().managed);
        ASSERT_QSTR_EQ(QStringLiteral("Environment"), labelNow());
    }
    {
        Scope scope;
        playback_backend::resetProbeLatchForTesting();
        CudaDllScope dll(true);
        playback_backend::writeSetting(playback_backend::Backend::Cpu);
        playback_backend::applyAtStartup(false, false);
        ASSERT_QSTR_EQ(QStringLiteral("CPU"), labelNow());
        playback_backend::profilingPresetChanged(true);
        ASSERT_TRUE(playback_backend::sessionDecision().managed);
        qputenv("MLVAPP_GPU_EXPORT", "1");
        playback_backend::profilingPresetChanged(false);
        ASSERT_FALSE(playback_backend::sessionDecision().managed);
        ASSERT_QSTR_EQ(QStringLiteral("Environment"), labelNow());
        qunsetenv("MLVAPP_GPU_EXPORT");
    }
}

// r18 (adversary 383db220:A6, card PLAYBACK-BACKEND-PROBE-WAIT-WALL-CLOCK-1): the worker started the probe (DLL load, backend
// create) when the file check answered after the deadline, before the window's thread woke and wedged the session, so the
// create ran unwedged after the wait had given up on it. The worker reads the deadline before each stage and stops.
TEST(PlaybackBackendApply, AProbeWorkerStartsNoProbeAfterTheDeadlineEvenBeforeTheWaiterWedges)
{
    Scope scope;
    StuckProbeScope stuck;   // counts every backend create (g_stuckCalls)
    LateStageSeamsScope seams;
    playback_backend::setProbeWaitMsForTesting(40);
    playback_backend::applyAtStartup(false, false);   // Auto: a probe is needed
    ASSERT_EQ(1, g_lateCheckReturned.load());          // the check answered (80 ms) while the waiter was still paused
    for (int i = 0; i < 100 && g_stuckCalls.load() == 0; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(2));
    ASSERT_EQ(0, g_stuckCalls.load());                 // and no create started after the deadline
    ASSERT_EQ(1, llrpGpuPlaybackReconWedged());
    ASSERT_QSTR_EQ(QStringLiteral("CPU (Auto: probe timed out)"), labelNow());
}

namespace
{
// r11 (Grok G4): holds the backend mutex on a thread of its own, as a probe stuck in create holds it, and marks the session
// wedged, as PlaybackBackend does when that probe times out. Torn down (a failed assert included): the wedge is cleared and the
// mutex let go, so a read a regression left waiting returns and the later tests run.
struct HeldBackendMutexScope
{
    std::mutex m;
    std::condition_variable cv;
    bool held = false;
    bool release = false;
    std::thread holder;

    HeldBackendMutexScope()
    {
        holder = std::thread([this]() {
            llrpHoldGpuReconBackendMutexForTesting(1);
            std::unique_lock<std::mutex> lock(m);
            held = true;
            cv.notify_all();
            cv.wait(lock, [this]() { return release; });
            llrpHoldGpuReconBackendMutexForTesting(0);   // the thread that took it lets it go
        });
        std::unique_lock<std::mutex> lock(m);
        cv.wait(lock, [this]() { return held; });
        llrpGpuPlaybackReconSetWedged(1);
    }
    ~HeldBackendMutexScope()
    {
        llrpGpuPlaybackReconSetWedged(0);
        {
            std::lock_guard<std::mutex> lock(m);
            release = true;
        }
        cv.notify_all();
        holder.join();
    }
};

// What one read answered, and whether it answered at all (shared with the thread that runs it, which may outlive the test).
struct ReadResult
{
    std::mutex m;
    std::condition_variable cv;
    std::atomic<bool> done{false};   // r17 (f117acbd:A1 sibling): peeked with no lock, stored after the fields
    long long value = 0;
    std::string text;
};

// Runs read on a thread of its own and waits at most boundMs for it: a read that waits on the held mutex fails the test instead
// of hanging the suite (it returns once the scope lets the mutex go).
std::shared_ptr<ReadResult> readWithin(int which, int boundMs, bool *answered)
{
    const std::shared_ptr<ReadResult> result = std::make_shared<ReadResult>();
    (void)detachOrKeep(new std::thread([result, which]() {
        long long value = 0;
        std::string text;
        int rc = 0;
        switch (which)
        {
        case 0: text = playback_backend::reconRetainedOutstandingText().toStdString(); break;
        case 1: text = playback_backend::reconClipDimsBusyRefusalsText().toStdString(); break;
        case 2: value = llrpGpuPlaybackReconRetainedOutstandingCount(); break;
        case 3: value = static_cast<long long>(llrpGpuPlaybackReconClipDimsChangeRefusals() == LLRP_GPU_PLAYBACK_RECON_REFUSALS_UNKNOWN); break;
        case 4: value = llrpGpuPlaybackReconReducedIsoNotchAvailable(); break;
        case 5: value = llrpGpuPlaybackReconCopyLastDeviceBayer16ToGlTexture(1u, &rc) * 1000 + rc; break;
        default: value = llrpGpuPlaybackReconReleaseRetainedDeviceBayer16(0x5157ULL); break;
        }
        {
            std::lock_guard<std::mutex> lock(result->m);
            result->value = value;
            result->text = text;
        }
        result->done.store(true, std::memory_order_release);   // r17 (f117acbd:A1 sibling): after the mutex is let go
        result->cv.notify_all();
    }));   // r14 (pass 25 A1 class): a failed detach keeps the handle, never std::terminate
    // r16 (adversary pass 28 A1 sibling on 62bcf2f0): the bound is a steady poll, so a wall clock step neither cuts nor stretches it.
    // r17 (adversary f117acbd:A1 sibling): the peek takes no lock, so a thread paused inside its publication cannot stretch it
    *answered = steady_poll::waitSteadyPolled([&result]() {
        return result->done.load(std::memory_order_acquire);
    }, std::chrono::steady_clock::now() + std::chrono::milliseconds(boundMs));
    return result;
}
} // namespace

// r11 (Grok G4 on ac39795e): r10's A1 fix left the playback session summary's two counts waiting on the backend mutex, and every
// Play then Stop reaches them on the window's thread (beginPlaybackSmokeTelemetry reads no backend count; finish reads both),
// so a wedged CPU session froze at its first Stop. With the mutex held as a stuck probe holds it, every read a wedged session
// can reach answers within the bound: the summary's texts read "unknown", the raw counts their UNKNOWN values, the notch read
// "no backend", the copy to GL -3, and a release is queued for the next holder instead of waiting.
TEST(PlaybackBackendApply, AWedgedSessionsStopSummaryAndEveryBackendReadAnswerWithoutWaitingOnTheHeldMutex)
{
    Scope scope;
    ASSERT_EQ(1, llrpInstallFakeGpuPlaybackReconBackendForTesting(1));   // a loaded backend: the reads have a real answer
    const int boundMs = 2000;
    {
        HeldBackendMutexScope held;
        ASSERT_EQ(1, llrpGpuPlaybackReconWedged());
        for (int which = 0; which <= 6; ++which)
        {
            bool answered = false;
            const std::shared_ptr<ReadResult> r = readWithin(which, boundMs, &answered);
            ASSERT_TRUE(answered);
            if (which <= 1) ASSERT_EQ(std::string("unknown"), r->text);
            if (which == 2) ASSERT_EQ((long long)LLRP_GPU_PLAYBACK_RECON_COUNT_UNKNOWN, r->value);
            if (which == 3) ASSERT_EQ(1LL, r->value);
            if (which == 4) ASSERT_EQ(-1LL, r->value);
            if (which == 5) ASSERT_EQ(-3LL, r->value);   // returned 0, rc -3: no backend
            if (which == 6) ASSERT_EQ(1LL, r->value);    // queued
        }
    }
    // not wedged, the mutex free: the same reads answer from the backend again (the queued release ran; it was no token of it)
    ASSERT_EQ(0, llrpGpuPlaybackReconWedged());
    ASSERT_QSTR_EQ(QStringLiteral("0"), playback_backend::reconRetainedOutstandingText());
    ASSERT_QSTR_EQ(QStringLiteral("0"), playback_backend::reconClipDimsBusyRefusalsText());
    ASSERT_EQ(1, llrpGpuPlaybackReconReducedIsoNotchAvailable());
}

// r11 (adversary A2 on 73f48105): a caller that passed its wedge check before the lock and waited there while the probe held
// the mutex used to take the backend once it got the lock. The under-lock availability check reads the latched wedge again, so
// that caller refuses: the preload a waiting caller makes answers 0 although a (here: fake) backend is loaded.
TEST(PlaybackBackendApply, ACallerThatWaitedOnTheLockThroughTheWedgeRefusesOnceItGetsIt)
{
    Scope scope;
    ASSERT_EQ(1, llrpInstallFakeGpuPlaybackReconBackendForTesting(1));
    llrpGpuPlaybackReconSetWedged(0);
    // the holder stands in for the probe stuck in create: it takes the mutex, and lets it go when told (the probe returning)
    std::mutex m;
    std::condition_variable cv;
    bool held = false;
    bool release = false;
    std::thread holder([&]() {
        llrpHoldGpuReconBackendMutexForTesting(1);
        std::unique_lock<std::mutex> lock(m);
        held = true;
        cv.notify_all();
        cv.wait(lock, [&]() { return release; });
        llrpHoldGpuReconBackendMutexForTesting(0);
    });
    {
        std::unique_lock<std::mutex> lock(m);
        cv.wait(lock, [&]() { return held; });
    }
    std::atomic<int> preload{-1};
    std::thread waiter([&preload]() {
        double ms = 0.0;
        preload.store(llrpGpuPlaybackReconPreloadBackend(&ms));   // not wedged yet: passes the check, waits on the mutex
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    const int whileHeld = preload.load();
    llrpGpuPlaybackReconSetWedged(1);   // the probe times out while the waiter waits
    {
        std::lock_guard<std::mutex> lock(m);
        release = true;                 // then the probe returns late and lets the mutex go
    }
    cv.notify_all();
    holder.join();
    waiter.join();
    llrpGpuPlaybackReconSetWedged(0);
    ASSERT_EQ(-1, whileHeld);           // it was waiting on the lock
    ASSERT_EQ(0, preload.load());       // and refused once it got it
}

// r13 (adversary pass 22 A2 on 864085d3): the render worker that passed its wedge check and then waited on the mutex a probe
// stuck in create holds used to wait for good (setting the wedge could not wake pthread_mutex_lock), and the dialog waited for
// that worker with no deadline. It now leaves once the wedge is set, while the mutex is STILL held. RED before r13: the waiter
// answered only after the holder let go.
TEST(PlaybackBackendApply, ACallerWaitingOnAStuckHolderLeavesWhenTheWedgeIsSetWithoutTheMutexBeingFreed)
{
    Scope scope;
    ASSERT_EQ(1, llrpInstallFakeGpuPlaybackReconBackendForTesting(1));
    llrpGpuPlaybackReconSetWedged(0);
    struct Shared { std::mutex m; std::condition_variable cv; bool held = false; bool release = false; bool done = false; int preload = -1; };
    const std::shared_ptr<Shared> s = std::make_shared<Shared>();
    std::thread holder([s]() {
        llrpHoldGpuReconBackendMutexForTesting(1);
        std::unique_lock<std::mutex> lock(s->m);
        s->held = true;
        s->cv.notify_all();
        s->cv.wait(lock, [s]() { return s->release; });
        llrpHoldGpuReconBackendMutexForTesting(0);
    });
    {
        std::unique_lock<std::mutex> lock(s->m);
        s->cv.wait(lock, [s]() { return s->held; });
    }
    std::thread waiter([s]() {
        double ms = 0.0;
        const int rc = llrpGpuPlaybackReconPreloadBackend(&ms);   // not wedged yet: passes the check, waits on the mutex
        std::lock_guard<std::mutex> lock(s->m);
        s->preload = rc;
        s->done = true;
        s->cv.notify_all();
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    bool doneWhileHeld = false;
    {
        std::lock_guard<std::mutex> lock(s->m);
        doneWhileHeld = s->done;
    }
    llrpGpuPlaybackReconSetWedged(1);   // the probe times out; the holder keeps the mutex
    bool leftWhileStillHeld = false;
    int preload = -1;
    {
        std::unique_lock<std::mutex> lock(s->m);
        leftWhileStillHeld = s->cv.wait_for(lock, std::chrono::milliseconds(2000), [s]() { return s->done; });
        preload = s->preload;
        s->release = true;              // now let go (a regression's waiter returns here instead of hanging the suite)
    }
    s->cv.notify_all();
    holder.join();
    waiter.join();
    llrpGpuPlaybackReconSetWedged(0);
    ASSERT_FALSE(doneWhileHeld);        // it was waiting on the lock
    ASSERT_TRUE(leftWhileStillHeld);    // RED before r13: false
    ASSERT_EQ(0, preload);              // and it refused: no backend for a wedged session
}

namespace
{
// The slice seam for the sweep below: slice wedgeAt sets the wedge and times out; slice acquireAt takes the (free) mutex for
// real and reports it held; every other slice times out. A safety wedge at slice 4000 keeps a regression from spinning forever.
std::atomic<int> g_sliceCalls{0};
int g_sliceWedgeAt = -1;
int g_sliceAcquireAt = -1;
int g_sliceSafety = 4000;

int sliceForSweep(unsigned slice)
{
    g_sliceCalls.fetch_add(1);
    if ((int)slice == g_sliceAcquireAt)
    {
        // r16 (adversary pass 28 A2 on 62bcf2f0): the wedge set in the same slice the mutex comes free (the GUI thread latches
        // it while this waiter pauses, then the probe returns and unlocks before the next trylock): set before the take
        if ((int)slice == g_sliceWedgeAt) llrpGpuPlaybackReconSetWedged(1);
        llrpHoldGpuReconBackendMutexForTesting(1);
        return 0;
    }
    if ((int)slice == g_sliceWedgeAt || (int)slice >= g_sliceSafety) llrpGpuPlaybackReconSetWedged(1);
    return 1;   // timed out
}
} // namespace

// r13 (adversary pass 22 A2), TIMING-BOUND-SWEEP: the wait loop's two timing inputs are the slice the wedge is set in and the
// slice the holder lets go in. Swept with the slice seam (no real time): wedge slice 0..40 against a holder that lets go in
// slice 0, 1, 5, 20, 40 or never. A waiter leaves in the slice the wedge is set (exactly wedgeAt + 1 slices, nothing taken, the
// UNKNOWN answer) unless the mutex was free first (exactly acquireAt + 1 slices, a real answer, the mutex let go after).
TEST(PlaybackBackendApply, TheBackendLockWaitLeavesInTheSliceTheWedgeIsSetSweptAcrossBothTimingInputs)
{
    Scope scope;
    llrpGpuPlaybackReconSetWedged(0);
    const int acquireCases[] = {0, 1, 5, 20, 40, -1};
    int points = 0;
    struct SeamScope
    {
        SeamScope() { llrpSetGpuReconLockSliceForTesting(sliceForSweep); }
        ~SeamScope() { llrpSetGpuReconLockSliceForTesting(nullptr); llrpGpuPlaybackReconSetWedged(0); }
    } seam;
    for (int wedgeAt = 0; wedgeAt <= 40; ++wedgeAt)
    {
        for (int acquireAt : acquireCases)
        {
            llrpGpuPlaybackReconSetWedged(0);
            g_sliceCalls.store(0);
            g_sliceWedgeAt = wedgeAt;
            g_sliceAcquireAt = acquireAt;
            const int count = llrpGpuPlaybackReconRetainedOutstandingCount();
            const int calls = g_sliceCalls.load();
            llrpGpuPlaybackReconSetWedged(0);
            // r16 (pass 28 A2): a take in the wedge's own slice reads the wedge again, lets the mutex go and answers UNKNOWN
            const bool acquiredFirst = acquireAt >= 0 && acquireAt < wedgeAt;
            llrpGpuPlaybackReconBackendInfo_t info;
            if (acquiredFirst)
            {
                ASSERT_EQ(acquireAt + 1, calls);
                ASSERT_TRUE(count != LLRP_GPU_PLAYBACK_RECON_COUNT_UNKNOWN);
                ASSERT_EQ(1, llrpGpuPlaybackReconGetBackendInfoWithin(&info, 0));   // it let the mutex go
            }
            else
            {
                ASSERT_EQ(wedgeAt + 1, calls);
                ASSERT_EQ((int)LLRP_GPU_PLAYBACK_RECON_COUNT_UNKNOWN, count);
                ASSERT_EQ(1, llrpGpuPlaybackReconGetBackendInfoWithin(&info, 0));   // nothing kept: the refusing take let it go
            }
            ++points;
        }
    }
    ASSERT_EQ(41 * 6, points);
}

namespace
{
// r21 (Grok CoS G8): the slices the wait seam was called in, where the real helper waits for a release
std::vector<unsigned> g_waitSlices;
void waitForSweep(unsigned slice) { g_waitSlices.push_back(slice); }
} // namespace

// r21 (Grok CoS G8 on 471437e3, option b), TIMING-BOUND-SWEEP: the wait loop's timing inputs are the slice the wedge is set
// in, the slice the holder lets go in, and the boundary where the yield slices end (64). Swept with the slice seam (no real
// time) across that boundary: wedge slice 0..80 against a holder that lets go in slice 0, 1, 63, 64, 65, 70, 80 or never.
// The waiter still leaves in the slice the wedge is set or takes the mutex in the slice it comes free (as r13 pinned), and
// every busy slice from 64 on, and only those, is a wait for the release (not a Sleep(1) poll): one wait per busy unwedged
// slice past the yields, in order, and none in the slice that reads the wedge.
TEST(PlaybackBackendApply, PastTheYieldSlicesEachBusySliceWaitsForTheReleaseSweptAcrossTheBoundary)
{
    Scope scope;
    llrpGpuPlaybackReconSetWedged(0);
    const int acquireCases[] = {0, 1, 63, 64, 65, 70, 80, -1};
    int points = 0;
    struct SeamScope
    {
        SeamScope() { llrpSetGpuReconLockSliceForTesting(sliceForSweep); llrpSetGpuReconLockWaitForTesting(waitForSweep); }
        ~SeamScope()
        {
            llrpSetGpuReconLockSliceForTesting(nullptr);
            llrpSetGpuReconLockWaitForTesting(nullptr);
            llrpGpuPlaybackReconSetWedged(0);
        }
    } seam;
    for (int wedgeAt = 0; wedgeAt <= 80; ++wedgeAt)
    {
        for (int acquireAt : acquireCases)
        {
            llrpGpuPlaybackReconSetWedged(0);
            g_sliceCalls.store(0);
            g_waitSlices.clear();
            g_sliceWedgeAt = wedgeAt;
            g_sliceAcquireAt = acquireAt;
            const long busyBefore = llrpGpuReconLockBusySlicesForTesting();
            const int count = llrpGpuPlaybackReconRetainedOutstandingCount();
            const int calls = g_sliceCalls.load();
            const long busy = llrpGpuReconLockBusySlicesForTesting() - busyBefore;
            llrpGpuPlaybackReconSetWedged(0);
            const bool acquiredFirst = acquireAt >= 0 && acquireAt < wedgeAt;
            const int endSlice = acquiredFirst ? acquireAt : wedgeAt;   // the slice that takes the mutex or reads the wedge
            llrpGpuPlaybackReconBackendInfo_t info;
            ASSERT_EQ(endSlice + 1, calls);
            // the slice that takes the mutex is not busy (a take in the wedge's own slice included); a busy slice that
            // reads the wedge is
            const bool tookInEndSlice = acquireAt >= 0 && acquireAt <= wedgeAt;
            ASSERT_EQ(tookInEndSlice ? (long)endSlice : (long)endSlice + 1, busy);
            if (acquiredFirst) ASSERT_TRUE(count != LLRP_GPU_PLAYBACK_RECON_COUNT_UNKNOWN);
            else ASSERT_EQ((int)LLRP_GPU_PLAYBACK_RECON_COUNT_UNKNOWN, count);
            ASSERT_EQ(1, llrpGpuPlaybackReconGetBackendInfoWithin(&info, 0));   // nothing kept
            const int expectedWaits = endSlice > 64 ? endSlice - 64 : 0;
            ASSERT_EQ(expectedWaits, (int)g_waitSlices.size());
            for (int i = 0; i < expectedWaits; ++i) ASSERT_EQ((unsigned)(64 + i), g_waitSlices[(size_t)i]);
            ++points;
        }
    }
    ASSERT_EQ(81 * 8, points);
}

// r21 (Grok CoS G8 on 471437e3, option b): two real threads, no slice seam. The main thread holds the backend mutex (as a
// stuck or long backend call does); one waiter, then two, ask for the outstanding count. Past its 64 yield slices each waiter
// sleeps in the release wait: across a 100 ms hold its busy slices stay at 65 (the 64 yields and the one slice that entered
// the wait; a Sleep(1) poller would add one per timer tick), and the release (or, in the second half, the wedge) wakes it at
// once. The backstop is set to 2000 ms so a missed wake shows as a waiter still asleep at the 1 s check, not as a hang.
TEST(PlaybackBackendApply, AWaiterPastTheYieldSlicesSleepsUntilTheReleaseOrTheWedgeWakesIt)
{
    Scope scope;
    llrpGpuPlaybackReconSetWedged(0);
    struct BackstopScope
    {
        BackstopScope() { llrpSetGpuReconLockBackstopMsForTesting(2000); }
        ~BackstopScope() { llrpSetGpuReconLockBackstopMsForTesting(0); llrpGpuPlaybackReconSetWedged(0); }
    } backstop;
    using Clock = std::chrono::steady_clock;
    for (int wedgeInstead = 0; wedgeInstead <= 1; ++wedgeInstead)
    {
        for (int waiters = 1; waiters <= 2; ++waiters)
        {
            llrpHoldGpuReconBackendMutexForTesting(1);
            const long before = llrpGpuReconLockBusySlicesForTesting();
            std::atomic<int> done{0};
            std::vector<int> counts((size_t)waiters, 0);
            std::vector<std::thread> threads;
            for (int w = 0; w < waiters; ++w)
                threads.emplace_back([&counts, &done, w]() {
                    counts[(size_t)w] = llrpGpuPlaybackReconRetainedOutstandingCount();
                    done.fetch_add(1);
                });
            const long entered = 65L * waiters;
            const Clock::time_point enterBy = Clock::now() + std::chrono::seconds(10);
            while (llrpGpuReconLockBusySlicesForTesting() - before < entered && Clock::now() < enterBy) std::this_thread::yield();
            const long atEntry = llrpGpuReconLockBusySlicesForTesting() - before;
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
            const long held = llrpGpuReconLockBusySlicesForTesting() - before;
            const int doneWhileHeld = done.load();
            if (wedgeInstead) llrpGpuPlaybackReconSetWedged(1);
            else llrpHoldGpuReconBackendMutexForTesting(0);
            const Clock::time_point leaveBy = Clock::now() + std::chrono::seconds(1);
            while (done.load() < waiters && Clock::now() < leaveBy) std::this_thread::yield();
            const int leftInTime = done.load();
            if (wedgeInstead) llrpHoldGpuReconBackendMutexForTesting(0);
            for (std::thread &t : threads) t.join();
            llrpGpuPlaybackReconSetWedged(0);
            fprintf(stderr, "    wedge=%d waiters=%d atEntry=%ld held=%ld left=%d\n", wedgeInstead, waiters, atEntry, held, leftInTime);
            ASSERT_TRUE(atEntry >= entered && atEntry <= entered + waiters);
            ASSERT_EQ(0, doneWhileHeld);
            ASSERT_TRUE(held <= entered + waiters);   // asleep across the hold: at most one spurious wake per waiter
            ASSERT_EQ(waiters, leftInTime);           // woken by the release or the wedge, not by the 2000 ms backstop
            for (int c : counts)
            {
                if (wedgeInstead) ASSERT_EQ((int)LLRP_GPU_PLAYBACK_RECON_COUNT_UNKNOWN, c);
                else ASSERT_TRUE(c != LLRP_GPU_PLAYBACK_RECON_COUNT_UNKNOWN);
            }
            // r21 (adversary 48141834:A1): an ordinary waiter (no probe deadline) asked for no timeout; the cap is the test's
            ASSERT_EQ(0xFFFFFFFFul, llrpGpuReconLockLastTimeoutMsForTesting());
        }
    }
}

// r21 (adversary 48141834:A1 and A3): a probe thread's own deadline is a wedge that nothing sets and that wedges only that
// thread. Behind a held mutex, with no release and no wedge set, a probe thread with 30 ms left leaves on its own by its
// deadline (UNKNOWN, asking for at most 30 ms), while an ordinary waiter beside it stays asleep; the release then wakes the
// ordinary waiter. No test cap is set, so a waiter that slept past its wake would hang this row, not pass it.
TEST(PlaybackBackendApply, AProbeThreadLeavesTheBackendLockWaitAtItsOwnDeadlineWhileAnOrdinaryWaiterSleeps)
{
    Scope scope;
    llrpGpuPlaybackReconSetWedged(0);
    llrpSetGpuReconLockBackstopMsForTesting(0);
    using Clock = std::chrono::steady_clock;
    llrpHoldGpuReconBackendMutexForTesting(1);
    const long before = llrpGpuReconLockBusySlicesForTesting();
    std::atomic<int> probeDone{0};
    std::atomic<int> ordinaryDone{0};
    int probeCount = 0;
    int ordinaryCount = 0;
    unsigned long probeTimeout = 0;
    std::thread ordinary([&]() { ordinaryCount = llrpGpuPlaybackReconRetainedOutstandingCount(); ordinaryDone = 1; });
    const Clock::time_point enterBy = Clock::now() + std::chrono::seconds(10);
    while (llrpGpuReconLockBusySlicesForTesting() - before < 65 && Clock::now() < enterBy) std::this_thread::yield();
    const Clock::time_point probeStart = Clock::now();
    std::thread probe([&]() {
        llrpGpuPlaybackReconSetProbeDeadlineForThisThread(llrpGpuPlaybackReconProbeClockNow(), 30000);
        probeCount = llrpGpuPlaybackReconRetainedOutstandingCount();
        probeTimeout = llrpGpuReconLockLastTimeoutMsForTesting();
        probeDone = 1;
    });
    const Clock::time_point probeBy = Clock::now() + std::chrono::seconds(2);
    while (!probeDone.load() && Clock::now() < probeBy) std::this_thread::yield();
    const long long probeMs = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - probeStart).count();
    const int probeLeft = probeDone.load();
    const int ordinaryWhileHeld = ordinaryDone.load();
    llrpHoldGpuReconBackendMutexForTesting(0);
    probe.join();
    ordinary.join();
    fprintf(stderr, "    probeLeft=%d probeMs=%lld probeTimeout=%lu ordinaryWhileHeld=%d\n", probeLeft, probeMs, probeTimeout, ordinaryWhileHeld);
    ASSERT_EQ(1, probeLeft);
    ASSERT_EQ((int)LLRP_GPU_PLAYBACK_RECON_COUNT_UNKNOWN, probeCount);
    ASSERT_TRUE(probeTimeout <= 30ul);
    ASSERT_EQ(0, ordinaryWhileHeld);
    ASSERT_TRUE(ordinaryCount != LLRP_GPU_PLAYBACK_RECON_COUNT_UNKNOWN);
}

// r11 (adversary A4 on 73f48105): a preset start whose recon probe timed out still requests GPU AMaZE, whose create (on the
// window's thread for the texture present) would stall on the same stuck driver. Every AMaZE entry that can create refuses
// while the session is wedged, before it loads the DLL.
TEST(PlaybackBackendApply, AWedgedSessionsAmazeProbeRefusesBeforeItLoads)
{
    Scope scope;
    llrpGpuPlaybackReconSetWedged(1);
    const GpuAmazeDebayerBackendAvailability wedged = gpuAmazeDebayerProbeBackend();
    std::vector<uint16_t> out(64 * 64 * 3);
    std::vector<float> in(64 * 64);
    QString offscreenReason;
    const bool offscreen = gpuAmazeDebayerApplyGpuOffscreen(in.data(), out.data(), 64, 64, &offscreenReason);
    llrpGpuPlaybackReconSetWedged(0);
    ASSERT_FALSE(wedged.available);
    ASSERT_QSTR_EQ(QStringLiteral("CUDA probe timed out at startup"), wedged.reason);
    ASSERT_FALSE(offscreen);
    ASSERT_QSTR_EQ(QStringLiteral("CUDA probe timed out at startup"), offscreenReason);
    // not wedged, the same probe reaches the loader (and names what it found there instead)
    ASSERT_TRUE(gpuAmazeDebayerProbeBackend().reason != QStringLiteral("CUDA probe timed out at startup"));
}

// r10 adversary A10 on 71e67f52: the start still READS the setting (its one log line names it); it applies and probes nothing.
TEST(PlaybackBackendApply, AnAutomationRunReadsTheSettingButNeverAppliesOrProbes)
{
    Scope scope;
    playback_backend::writeSetting(playback_backend::Backend::Cuda);
    // no fake installed: installing it marks the loader attempted, and a probe here would mark it so too
    playback_backend::applyAtStartup(true, false);
    ASSERT_EQ(0, llrpGpuExportBackendAttemptedForTesting());
    assertBackendRows(false);
    assertPresetOnly(false);
    ASSERT_QSTR_EQ(QString(), labelNow());

    playback_backend::applyAtStartup(false, true);   // a --gpu-* flag: the explicit request wins
    ASSERT_EQ(0, llrpGpuExportBackendAttemptedForTesting());
    assertBackendRows(false);
    ASSERT_QSTR_EQ(QStringLiteral("Command line"), labelNow());
}

// pass-2 A1 (10a55068): the policy's "managed" and CrashForensics' unset agree for every marker value, so a CPU start never
// logs applied=cleared while the bundle stays on: a marker of "0" / "false" / "off" / "no" makes the values the user's own
// (an explicit request: unmanaged, untouched), any other non-empty marker makes them GUI-set (cleared).
TEST(PlaybackBackendApply, TheManagedTestAndTheUnsetAgreeForEveryMarkerValue)
{
    for (const char *marker : {"1", "yes", "2", "0", "false", "off", "no", " "})
    {
        Scope scope;
        playback_backend::writeSetting(playback_backend::Backend::Cpu);
        for (const auto &row : kBackendRows)
        {
            qputenv(row[0], QByteArray(row[2]));
            qputenv(row[1], QByteArray(marker));
        }
        const bool managed = playback_backend::managedGpuEnvPresent([](const char *name) { return qgetenv(name); });
        ASSERT_EQ(!managed, playback_backend::externalGpuEnvPresent([](const char *name) { return qgetenv(name); }));
        playback_backend::applyAtStartup(false, false);
        for (const auto &row : kBackendRows) ASSERT_EQ(!managed, qEnvironmentVariableIsSet(row[0]));
        ASSERT_EQ(managed, playback_backend::sessionDecision().managed);
        ASSERT_QSTR_EQ(managed ? QStringLiteral("CPU") : QStringLiteral("Environment"), labelNow());
    }
}

// pass-2 A2 (10a55068): the breaker's own record of a loss in this process.
TEST(PlaybackBackendApply, TheBreakerReportsALossInThisSessionOnly)
{
    Scope scope;   // the queued loss handler writes its record into this run's own settings store
    GpuDeviceLossBreaker::resetForTesting();
    ASSERT_FALSE(GpuDeviceLossBreaker::sessionLost());
    GpuFieldTelemetry::CudaFault notLoss;
    notLoss.rc = -1;
    notLoss.cudaCode = 2;   // out of memory: not a device loss
    GpuDeviceLossBreaker::onFault(notLoss);
    ASSERT_FALSE(GpuDeviceLossBreaker::sessionLost());
    GpuFieldTelemetry::CudaFault loss;
    loss.dll = "recon";
    loss.stage = "recon:run";
    loss.rc = -1;
    loss.cudaCode = 702;
    loss.cudaName = "cudaErrorLaunchTimeout";
    loss.site = "playback backend test";
    GpuDeviceLossBreaker::onFault(loss);
    ASSERT_TRUE(GpuDeviceLossBreaker::sessionLost());
    if (QCoreApplication::instance()) QCoreApplication::processEvents();   // drain the queued handler while isolated
    GpuDeviceLossBreaker::resetForTesting();
    ASSERT_FALSE(GpuDeviceLossBreaker::sessionLost());
}

// r4, adversary A1 (d68fe402): the startup probe runs before main() constructs the application (main.cpp applyAtStartup,
// then MyApplication). A loss it delivers then used to set the session flag with nothing queued: no notice, no RecentLosses
// entry, and two such starts never set the persisted safe start. The loss now waits for deliverPendingSessionLoss, which
// main() calls right after the application exists, and is handled there exactly once.
namespace
{
QStringList storedRecentLosses()
{
    const std::unique_ptr<QSettings> s = automation_settings::openAppSettings();
    return s->value(QString::fromLatin1(GpuDeviceLossBreakerCore::kKeyRecentLosses)).toStringList();
}

bool storedSafeStart()
{
    const std::unique_ptr<QSettings> s = automation_settings::openAppSettings();
    return s->value(QString::fromLatin1(GpuDeviceLossBreakerCore::kKeySafeStartEnabled), false).toBool();
}

// PLAYBACK-BACKEND-R5-A1-CARRY-1 r2 (adversary 99c885e3:A8): the session-loss handler's clock in the tests that assert on what
// it counts. On the real wall clock, a step back between a stored stamp and the handler's reading drops the stored row (it is
// later than the present), and an assertion that it counts would fail on a correct handler.
constexpr long long kPinnedClockMs = 1760000000000LL;

void pinTheHandlerClock(long long utcMs = kPinnedClockMs)
{
    GpuDeviceLossBreaker::setClockForTesting([utcMs]() { return utcMs; });
}
} // namespace

TEST(PlaybackBackendApply, AStartupLossBeforeTheApplicationExistsIsHandledOnceTheApplicationExists)
{
    Scope scope;
    GpuFieldTelemetry::CudaFault loss;
    loss.dll = "recon";
    loss.stage = "create:device_count";
    loss.rc = -1;
    loss.cudaCode = 702;
    loss.cudaName = "cudaErrorLaunchTimeout";
    loss.site = "startup probe test";
    for (int start = 1; start <= 2; ++start)   // two starts that each lose the device in the probe
    {
        GpuDeviceLossBreaker::resetForTesting();   // a new process: the settings store (RecentLosses) is kept
        pinTheHandlerClock();
        QStringList notices;
        GpuDeviceLossBreaker::setNoticeSink([&notices](const QString &text) { notices << text; });
        GpuDeviceLossBreaker::setApplicationAbsentForTesting(true);   // before MyApplication
        GpuDeviceLossBreaker::onFault(loss);
        ASSERT_TRUE(GpuDeviceLossBreaker::sessionLost());
        ASSERT_EQ(1, llrpGpuCudaSuppressed());
        GpuDeviceLossBreaker::deliverPendingSessionLoss();   // a call before the app exists claims nothing
        QCoreApplication::processEvents();
        ASSERT_EQ(0, (int)notices.size());
        ASSERT_EQ(start - 1, (int)storedRecentLosses().size());

        GpuDeviceLossBreaker::setApplicationAbsentForTesting(false);   // MyApplication constructed
        GpuDeviceLossBreaker::deliverPendingSessionLoss();
        GpuDeviceLossBreaker::deliverPendingSessionLoss();   // a second call queues nothing more
        QCoreApplication::processEvents();
        ASSERT_EQ(1, (int)notices.size());
        ASSERT_FALSE(notices.at(0).isEmpty());
        ASSERT_EQ(start, (int)storedRecentLosses().size());
        ASSERT_EQ(start == 2, storedSafeStart());   // two losses on one profile within ten minutes set the safe start

        GpuDeviceLossBreaker::onFault(loss);   // a later fault in the same session is not a second loss
        GpuDeviceLossBreaker::deliverPendingSessionLoss();
        QCoreApplication::processEvents();
        ASSERT_EQ(1, (int)notices.size());
        ASSERT_EQ(start, (int)storedRecentLosses().size());
    }
    GpuDeviceLossBreaker::resetForTesting();
}

// r5 (key3, sol and fable B1 / B2 on 612be3b6): a safe start across real starts. Each start is install() (with the card read
// and the GL identity seamed), applyAtStartup and a clip open, over one kept settings store.
namespace
{
using Card = GpuDeviceLossBreakerCore::GpuIdentity;

const char *const kStoredRenderer = "NVIDIA GeForce RTX 3060|PCIe|SSE2";   // as noteGlIdentity stores GL_RENDERER
const char *const kCardName = "NVIDIA GeForce RTX 3060";                   // as the display adapter names it

// Declared after Scope: the queued handlers run and the breaker is reset while the store is still isolated.
struct BreakerScope
{
    QStringList notices;
    int cardReads = 0;
    bool glSurface = false;   // no GL surface exists yet at install(), so the GL identity is blank there

    ~BreakerScope() { stop(); }
    void stop()
    {
        QCoreApplication::processEvents();
        GpuFieldTelemetry::setFaultListener(nullptr);
        GpuDeviceLossBreaker::resetForTesting();
    }
    void newProcess(const std::vector<Card> &cards, const Card &gl)
    {
        stop();
        llrpResetGpuExportBackendForTesting();
        g_createdNames.clear();
        for (const auto &row : kBackendRows)
        {
            if (qEnvironmentVariableIsSet(row[1])) qunsetenv(row[0]);
            qunsetenv(row[1]);
        }
        notices.clear();
        cardReads = 0;
        glSurface = false;
        GpuDeviceLossBreaker::installForTesting(
            [this, cards]() { ++cardReads; return cards; },
            [this, gl]() {
                GpuFieldTelemetry::GlIdentity id;
                if (!glSurface) return id;
                id.renderer = QString::fromStdString(gl.renderer);
                id.driver = QString::fromStdString(gl.driver);
                return id;
            });
        GpuDeviceLossBreaker::setNoticeSink([this](const QString &text) { notices << text; });
    }
    void startAndOpenAClip(const std::vector<Card> &cards, const Card &gl = Card())
    {
        newProcess(cards, gl);
        playback_backend::applyAtStartup(false, false);
        glSurface = true;
        GpuDeviceLossBreaker::noteClipOpened(1920, 1080, 14, false);
    }
};

void storeSafeStart(const char *renderer, const char *driver)
{
    const std::unique_ptr<QSettings> s = automation_settings::openAppSettings();
    s->setValue(QString::fromLatin1(GpuDeviceLossBreakerCore::kKeySafeStartEnabled), true);
    s->setValue(QString::fromLatin1(GpuDeviceLossBreakerCore::kKeySafeStartGlRenderer), QString::fromUtf8(renderer));
    s->setValue(QString::fromLatin1(GpuDeviceLossBreakerCore::kKeySafeStartDriver), QString::fromLatin1(driver));
    s->sync();
}

std::string storedIdentity()
{
    const std::unique_ptr<QSettings> s = automation_settings::openAppSettings();
    return (s->value(QString::fromLatin1(GpuDeviceLossBreakerCore::kKeySafeStartGlRenderer)).toString() + QStringLiteral(" @ ")
            + s->value(QString::fromLatin1(GpuDeviceLossBreakerCore::kKeySafeStartDriver)).toString()).toStdString();
}

void assertStillSafe(const BreakerScope &breaker)
{
    ASSERT_TRUE(storedSafeStart());
    ASSERT_EQ(1, llrpGpuCudaSuppressed());
    ASSERT_EQ(std::string(), createdNames());   // no CUDA work on a suppressed start, not even to read an identity
    ASSERT_EQ(0, llrpGpuExportBackendAttemptedForTesting());
    ASSERT_TRUE(GpuDeviceLossBreaker::startedSafe());
    ASSERT_EQ(1, (int)breaker.notices.size());
    ASSERT_EQ(std::string(GpuDeviceLossBreakerCore::kNoticeStartup), breaker.notices.at(0).toStdString());
}

void loseTheDeviceInTheStartupProbe(BreakerScope &breaker)
{
    breaker.newProcess({}, Card());
    pinTheHandlerClock();
    GpuFieldTelemetry::CudaFault loss;
    loss.dll = "recon";
    loss.stage = "create:device_count";
    loss.rc = -1;
    loss.cudaCode = 702;
    loss.cudaName = "cudaErrorLaunchTimeout";
    loss.site = "startup probe test";
    GpuDeviceLossBreaker::setApplicationAbsentForTesting(true);
    GpuDeviceLossBreaker::onFault(loss);
    GpuDeviceLossBreaker::setApplicationAbsentForTesting(false);
    GpuDeviceLossBreaker::deliverPendingSessionLoss();
    QCoreApplication::processEvents();
}
} // namespace

// B1: a plain start in a safe start makes no GL surface, so the GL identity stays blank; the card read brings the GPU back.
TEST(PlaybackBackendApply, ADriverOrGpuChangeClearsASafeStartAtAPlainStart)
{
    for (const playback_backend::Backend setting : {playback_backend::Backend::Auto, playback_backend::Backend::Cuda})
    {
        for (const Card &now : {Card{kCardName, "611.02"}, Card{"NVIDIA GeForce RTX 4090", "610.74"}})
        {
            Scope scope;
            CudaDllScope dll(true);
            BreakerScope breaker;
            playback_backend::writeSetting(setting);
            storeSafeStart(kStoredRenderer, "610.74");
            breaker.startAndOpenAClip({now});
            ASSERT_FALSE(storedSafeStart());
            ASSERT_EQ(1, breaker.cardReads);
            ASSERT_EQ(0, llrpGpuCudaSuppressed());
            ASSERT_FALSE(GpuDeviceLossBreaker::startedSafe());
            ASSERT_EQ(0, (int)breaker.notices.size());
            ASSERT_EQ(std::string("[cuda]"), createdNames());   // this very start uses the GPU again
            assertBackendRows(true);
            ASSERT_QSTR_EQ(setting == playback_backend::Backend::Cuda ? QStringLiteral("CUDA") : QStringLiteral("CUDA (Auto)"),
                           labelNow(GpuDeviceLossBreaker::sessionLost()));
        }
    }
}

// The controls: the same card and driver, a second card beside it, and nothing readable each keep the flag and its record.
TEST(PlaybackBackendApply, ASafeStartStaysOnTheSameCardAndDriverAndOnAnUnreadableIdentity)
{
    for (const playback_backend::Backend setting : {playback_backend::Backend::Auto, playback_backend::Backend::Cuda})
    {
        const std::vector<std::vector<Card>> reads = {
            {Card{kCardName, "610.74"}},
            {Card{"NVIDIA GeForce RTX 4090", "610.74"}, Card{kCardName, "610.74"}},
            {Card{kCardName, ""}},
            {},
        };
        for (const std::vector<Card> &cards : reads)
        {
            Scope scope;
            CudaDllScope dll(true);
            BreakerScope breaker;
            playback_backend::writeSetting(setting);
            storeSafeStart(kStoredRenderer, "610.74");
            for (int start = 0; start < 2; ++start)
            {
                breaker.startAndOpenAClip(cards);
                assertStillSafe(breaker);
                assertBackendRows(false);
                ASSERT_EQ(std::string(kStoredRenderer) + " @ 610.74", storedIdentity());
            }
        }
    }
}

// r7 (r6 pass-3 adversary A1 on f2de3792): two cards, the RTX 3060 the flag was set on and an RTX 4090, both still in the
// machine at 610.74. The card read fails (an empty read), and the user's own GL variables put the GL surface on the 4090.
// GL names one card of maybe several, so it cannot say the 3060 is gone: the flag and its record stay. A card read that
// worked and does not hold the 3060 is the control: that start clears.
TEST(PlaybackBackendApply, AnEmptyCardReadNeverLetsTheGlCardStandForEveryCard)
{
    const Card other = {"NVIDIA GeForce RTX 4090|PCIe|SSE2", "610.74"};
    for (const playback_backend::Backend setting : {playback_backend::Backend::Auto, playback_backend::Backend::Cuda})
    {
        Scope scope;
        CudaDllScope dll(true);
        BreakerScope breaker;
        playback_backend::writeSetting(setting);
        storeSafeStart(kStoredRenderer, "610.74");
        qputenv("MLVAPP_EXPERIMENTAL_GL_WINDOW_VIEWPORT", QByteArrayLiteral("1"));
        for (int start = 0; start < 2; ++start)
        {
            breaker.startAndOpenAClip({}, other);
            assertStillSafe(breaker);
            ASSERT_EQ(std::string(kStoredRenderer) + " @ 610.74", storedIdentity());
        }
        breaker.startAndOpenAClip({Card{"NVIDIA GeForce RTX 4090", "610.74"}}, other);
        ASSERT_FALSE(storedSafeStart());
        ASSERT_EQ(0, llrpGpuCudaSuppressed());
    }
}

// r7b (adversary A2 on 5762235b): the startup card read holds the RTX 3060 at 610.74, the flag's own card and driver, and
// the GL surface at the first clip names the same card at 611.02. The driver changed between the two reads, so the flag
// clears at that clip. Both at 610.74 is the control: that start stays safe.
TEST(PlaybackBackendApply, TheStoredCardAtAnotherDriverInEitherReadClearsTheSafeStart)
{
    for (const playback_backend::Backend setting : {playback_backend::Backend::Auto, playback_backend::Backend::Cuda})
    {
        Scope scope;
        CudaDllScope dll(true);
        BreakerScope breaker;
        playback_backend::writeSetting(setting);
        storeSafeStart(kStoredRenderer, "610.74");
        qputenv("MLVAPP_EXPERIMENTAL_GL_WINDOW_VIEWPORT", QByteArrayLiteral("1"));
        breaker.startAndOpenAClip({Card{kCardName, "610.74"}}, Card{kStoredRenderer, "610.74"});
        assertStillSafe(breaker);
        breaker.startAndOpenAClip({Card{kCardName, "610.74"}}, Card{kStoredRenderer, "611.02"});
        ASSERT_FALSE(storedSafeStart());
        ASSERT_EQ(0, llrpGpuCudaSuppressed());
    }
}

// r7b (adversary A3 on 5762235b): a stored name that is only the vendor's or only a number names no card. The card read
// finds the RTX 3060 at 610.74: that is recorded and the flag stays, never lifted as if the stored card were gone.
TEST(PlaybackBackendApply, AStoredNameOfOnlyTheVendorOrANumberNeverLiftsTheSafeStart)
{
    for (const char *name : {"NVIDIA", "NVIDIA|PCIe|SSE2", "1", "nvidia nvidia"})
    {
        Scope scope;
        CudaDllScope dll(true);
        BreakerScope breaker;
        playback_backend::writeSetting(playback_backend::Backend::Auto);
        storeSafeStart(name, "610.74");
        breaker.startAndOpenAClip({Card{kCardName, "610.74"}});
        assertStillSafe(breaker);
        ASSERT_EQ(std::string(kCardName) + " @ 610.74", storedIdentity());
    }
}

// r8 (adversary A1 on e8b135b5): the adversary's stored names, through the settings store as UTF-8: the vendor's words, a
// trademark sign or a combining mark after the vendor's name, a number in exponent form. Each is unknown, so the card read is
// recorded and the flag stays.
TEST(PlaybackBackendApply, AStoredNameOfVendorWordsANumberOrNonAsciiNeverLiftsTheSafeStart)
{
    for (const char *name : {"NVIDIA Corporation", "NVIDIA\xC2\xAE", "NVIDIA\xCD\x8F", "1e3", "NVIDIA(R)"})
    {
        Scope scope;
        CudaDllScope dll(true);
        BreakerScope breaker;
        playback_backend::writeSetting(playback_backend::Backend::Auto);
        storeSafeStart(name, "610.74");
        breaker.startAndOpenAClip({Card{kCardName, "610.74"}});
        assertStillSafe(breaker);
        ASSERT_EQ(std::string(kCardName) + " @ 610.74", storedIdentity());
    }
}

// B2: two startup-probe losses store a safe start with no identity. The first real identity is recorded with the flag kept,
// whether the GL surface of a start with the user's own GPU variables gives it or the card read does; a later driver clears.
TEST(PlaybackBackendApply, ASafeStartSetByStartupProbeLossesSurvivesTheFirstRealIdentity)
{
    for (const bool fromGl : {true, false})
    {
        Scope scope;
        CudaDllScope dll(true);
        BreakerScope breaker;
        playback_backend::writeSetting(playback_backend::Backend::Auto);
        loseTheDeviceInTheStartupProbe(breaker);
        ASSERT_FALSE(storedSafeStart());
        loseTheDeviceInTheStartupProbe(breaker);
        ASSERT_TRUE(storedSafeStart());
        ASSERT_EQ(std::string(" @ "), storedIdentity());

        const auto start = [&breaker, fromGl](const char *driver) {
            if (fromGl)
            {
                qputenv("MLVAPP_EXPERIMENTAL_GL_WINDOW_VIEWPORT", QByteArrayLiteral("1"));
                qputenv("MLVAPP_GPU_PLAYBACK_RECON", QByteArrayLiteral("1"));
                breaker.startAndOpenAClip({}, Card{kStoredRenderer, driver});
            }
            else
            {
                breaker.startAndOpenAClip({Card{kCardName, driver}});
            }
        };
        const std::string recorded = std::string(fromGl ? kStoredRenderer : kCardName) + " @ 610.74";
        for (int i = 0; i < 2; ++i)   // recorded at the first start, the same card and driver at the second
        {
            start("610.74");
            assertStillSafe(breaker);
            ASSERT_EQ(recorded, storedIdentity());
        }
        start("611.02");
        ASSERT_FALSE(storedSafeStart());
        ASSERT_EQ(0, llrpGpuCudaSuppressed());
        ASSERT_EQ(std::string(" @ "), storedIdentity());   // the whole record went with the flag
    }
}

// The card read and the GL surface name one card differently; switching between them is not a change. On a laptop whose GL
// surface runs on the other vendor's GPU the record moves to the NVIDIA card, and that card's driver clears the flag.
TEST(PlaybackBackendApply, ARecordFromOneSourceIsTheSameCardInTheOther)
{
    Scope scope;
    CudaDllScope dll(true);
    BreakerScope breaker;
    const Card intel = {"Intel(R) Iris(R) Xe Graphics", "4.6.0 - Build 31.0.101.4502"};
    playback_backend::writeSetting(playback_backend::Backend::Auto);
    storeSafeStart(kCardName, "610.74");
    breaker.startAndOpenAClip({}, Card{kStoredRenderer, "610.74"});
    assertStillSafe(breaker);
    breaker.startAndOpenAClip({Card{kCardName, "610.74"}}, intel);
    assertStillSafe(breaker);
    breaker.startAndOpenAClip({}, intel);
    assertStillSafe(breaker);

    storeSafeStart(intel.renderer.c_str(), intel.driver.c_str());
    breaker.startAndOpenAClip({Card{kCardName, "610.74"}}, intel);
    assertStillSafe(breaker);
    ASSERT_EQ(std::string(kCardName) + " @ 610.74", storedIdentity());
    breaker.startAndOpenAClip({Card{kCardName, "611.02"}}, intel);
    ASSERT_FALSE(storedSafeStart());
}

// The cards are read only when a safe start is stored and not being cleared by hand.
TEST(PlaybackBackendApply, TheCardsAreReadOnlyForAStoredSafeStart)
{
    Scope scope;
    BreakerScope breaker;
    breaker.newProcess({Card{kCardName, "610.74"}}, Card());
    ASSERT_EQ(0, breaker.cardReads);
    ASSERT_EQ(0, llrpGpuCudaSuppressed());
    storeSafeStart(kStoredRenderer, "610.74");
    qputenv("MLVAPP_GPU_SAFE_START", QByteArrayLiteral("clear"));
    breaker.newProcess({Card{kCardName, "610.74"}}, Card());
    qunsetenv("MLVAPP_GPU_SAFE_START");
    ASSERT_EQ(0, breaker.cardReads);
    ASSERT_FALSE(storedSafeStart());
}

// The real read: bounded, and whatever it returns is a complete NVIDIA identity (none on a machine without such a card).
TEST(PlaybackBackendApply, TheRealCardReadIsBoundedAndReturnsOnlyKnownIdentities)
{
    QElapsedTimer timer;
    timer.start();
    GpuCardIdentity::readNvidiaCards(0);
    const std::vector<Card> cards = GpuCardIdentity::readNvidiaCards(2000);
    ASSERT_TRUE(timer.elapsed() < 10000);
    for (const Card &card : cards) ASSERT_TRUE(GpuDeviceLossBreakerCore::identityKnown(card));
}

// r15 (Grok G9 on 457da1a1): the card read's own failed-detach path, which had no behavioral test. A read whose detach
// throws neither terminates nor loses its answer: the kept worker still publishes the same list a detached one does, and
// the seam fired exactly once (RED when GpuCardIdentity.cpp stops passing it). The non-Windows read starts no thread.
TEST(PlaybackBackendApply, ACardReadWhoseDetachFailsStillAnswersAndItsSeamFired)
{
    const std::vector<Card> detached = GpuCardIdentity::readNvidiaCards(5000);
    g_detachThatFailsCalls.store(0);
    GpuCardIdentity::setBeforeDetachForTesting(detachThatFails);
    const std::vector<Card> kept = GpuCardIdentity::readNvidiaCards(5000);
    GpuCardIdentity::setBeforeDetachForTesting(nullptr);
#ifdef Q_OS_WIN
    ASSERT_EQ(1, g_detachThatFailsCalls.load());
#else
    ASSERT_EQ(0, g_detachThatFailsCalls.load());
#endif
    for (const Card &card : kept) ASSERT_TRUE(GpuDeviceLossBreakerCore::identityKnown(card));
    // r15 (adversary pass 27 A10 on aa73021f): compared only when the detached read answered. An empty first read may be
    // a timeout, not "no card", and must not fail a correct kept read. On a machine with no NVIDIA card both reads are
    // empty, so the census pin test_a_dropped_or_commented_detach_seam_is_reported ("returns on a kept worker") is what
    // catches a caller that drops the kept worker's answer there.
    if (!detached.empty())
    {
        ASSERT_EQ(detached.size(), kept.size());
        for (size_t i = 0; i < kept.size(); ++i)
        {
            ASSERT_TRUE(kept[i].renderer == detached[i].renderer);
            ASSERT_TRUE(kept[i].driver == detached[i].driver);
        }
    }
}

// A loss with the application already there is queued by onFault itself; a later delivery adds nothing.
// PLAYBACK-BACKEND-STARTUP-LOSS-CLIP-KEY-1 r16 (sol r14 B1): the loss is captured on a known GL identity. With none and no clip it
// formed the startup key and this row counted it there; such a loss now books no key
// (AnOrdinaryLossWithABlankSteadyCaptureNeverCountsAsAStartupRepeat), so the one-row check needs a capture that names a key.
TEST(PlaybackBackendApply, ALossWithTheApplicationPresentIsQueuedByOnFaultOnce)
{
    Scope scope;
    GpuDeviceLossBreaker::resetForTesting();
    GpuDeviceLossBreaker::installForTesting([]() { return std::vector<GpuDeviceLossBreakerCore::GpuIdentity>(); }, []() {
        GpuFieldTelemetry::GlIdentity id;
        id.renderer = QStringLiteral("NVIDIA GeForce RTX 3060|PCIe|SSE2");
        id.driver = QStringLiteral("610.74");
        return id;
    });
    QStringList notices;
    GpuDeviceLossBreaker::setNoticeSink([&notices](const QString &text) { notices << text; });
    GpuFieldTelemetry::CudaFault loss;
    loss.dll = "recon";
    loss.stage = "recon:run";
    loss.rc = -1;
    loss.cudaCode = 700;
    loss.cudaName = "cudaErrorIllegalAddress";
    loss.site = "playback backend test";
    GpuDeviceLossBreaker::onFault(loss);
    GpuDeviceLossBreaker::deliverPendingSessionLoss();
    QCoreApplication::processEvents();
    ASSERT_EQ(1, (int)notices.size());
    ASSERT_EQ(1, (int)storedRecentLosses().size());
    GpuFieldTelemetry::setFaultListener(nullptr);
    GpuDeviceLossBreaker::resetForTesting();
}

// r2, adversary A1 (d1312e56): a GUI-marked MLVAPP_GPU_PLAYBACK_RECON_BACKEND a parent process left ("cpu", "CUDA",
// "cuda " or garbage) used to reach the probe's create (llrawproc.c name resolution), which the CUDA DLL refuses before
// device detection: a working device read Unavailable, the start fell back to CPU and never retried with cuda. Through
// the real name resolution; only the DLL load and the device detection are seamed.
TEST(PlaybackBackendApply, AnInheritedGuiManagedBackendNameNeverReachesTheStartupProbe)
{
    for (const playback_backend::Backend setting : {playback_backend::Backend::Cuda, playback_backend::Backend::Auto})
    {
        for (const char *inherited : {"cpu", "CUDA", "cuda ", "garbage", "cuda"})
        {
            Scope scope;
            CudaDllScope dll(true);
            playback_backend::writeSetting(setting);
            qputenv("MLVAPP_GPU_PLAYBACK_RECON_BACKEND", QByteArray(inherited));
            qputenv("MLVAPP_GPU_PLAYBACK_RECON_BACKEND_GUI_MANAGED", QByteArrayLiteral("1"));
            playback_backend::applyAtStartup(false, false);
            ASSERT_EQ(std::string("[cuda]"), createdNames());   // the probe examined the backend the setting selects
            ASSERT_TRUE(playback_backend::sessionProbe().cuda == playback_backend::Probe::Cuda::Usable);
            assertBackendRows(true);                             // and pinned that same backend for playback
            ASSERT_QSTR_EQ(setting == playback_backend::Backend::Cuda ? QStringLiteral("CUDA") : QStringLiteral("CUDA (Auto)"),
                           labelNow());
            // the playback route's own preload resolves cuda from the applied bundle: a hit, no second create
            ASSERT_EQ(1, llrpGpuPlaybackReconPreloadBackend(nullptr));
            ASSERT_EQ(std::string("[cuda]"), createdNames());
        }
    }
}

// r2, key3 H6 (d1312e56): the probe used to take its name from MLVAPP_GPU_RECON_BACKEND / MLVAPP_GPU_EXPORT_BACKEND (not
// requests: they never make a start unmanaged), while the bundle pins MLVAPP_GPU_PLAYBACK_RECON_BACKEND=cuda, so "usable"
// described a backend playback never loads.
TEST(PlaybackBackendApply, TheProbeAndTheAppliedBundleNameTheSameBackend)
{
    for (const char *source : {"MLVAPP_GPU_RECON_BACKEND", "MLVAPP_GPU_EXPORT_BACKEND"})
    {
        Scope scope;
        CudaDllScope dll(true);
        playback_backend::writeSetting(playback_backend::Backend::Auto);
        qputenv(source, QByteArrayLiteral("xyz"));
        playback_backend::applyAtStartup(false, false);
        ASSERT_EQ(std::string("[cuda]"), createdNames());
        ASSERT_TRUE(playback_backend::sessionProbe().cuda == playback_backend::Probe::Cuda::Usable);
        assertBackendRows(true);
        ASSERT_EQ(std::string("xyz"), qgetenv(source).toStdString());   // the export path's own choice is not touched
        ASSERT_EQ(1, llrpGpuPlaybackReconPreloadBackend(nullptr));
        ASSERT_EQ(std::string("[cuda]"), createdNames());
    }
}

// r2: with no device the probe still asks for cuda (and only once), falls back to CPU and clears the inherited marked value.
TEST(PlaybackBackendApply, WithNoDeviceTheProbeStillExaminesCudaAndClearsTheInheritedValue)
{
    Scope scope;
    CudaDllScope dll(false);
    playback_backend::writeSetting(playback_backend::Backend::Cuda);
    qputenv("MLVAPP_GPU_PLAYBACK_RECON_BACKEND", QByteArrayLiteral("cpu"));
    qputenv("MLVAPP_GPU_PLAYBACK_RECON_BACKEND_GUI_MANAGED", QByteArrayLiteral("1"));
    playback_backend::applyAtStartup(false, false);
    ASSERT_EQ(std::string("[cuda]"), createdNames());
    ASSERT_TRUE(playback_backend::sessionProbe().cuda == playback_backend::Probe::Cuda::Unavailable);
    assertBackendRows(false);
    ASSERT_TRUE(playback_backend::sessionDecision().fellBack);
}

// r3, adversary A1 (f867c3a9): the startup probe's create fails on a device loss (cudaGetDeviceCount 702). The DLL's note
// reaches the released notes (llrawproc_gpu_export_backend_release keeps it); the guarded check must classify it before
// its unlock, so the flag is set and no later availability check (the export's, the preload) calls into CUDA again.
// A code that is not a device loss (2, out of memory) leaves the flag clear. Only the DLL load and its create are seamed.
int g_createNotesCode = 0;

void *createThatNotesACodeAndFails(const char *backendName)
{
    g_createdNames.push_back(backendName ? std::string(backendName) : std::string("<null>"));
    llrpNoteReleasedCudaErrorForTesting(0, g_createNotesCode);   // what igpu_recon_create's create:device_count noted
    return nullptr;
}

// (adversary pass 2 on 037b5cba: the note must also reach the stage-telemetry sink before the probe returns, so the breaker
// records a loss in this session; a scan alone left it for the next terminal drain and the label read "GPU safe start".)
std::vector<int> g_sinkCodes;

void recordingSink(const char *, int, double, int cudaCode, const char *, const char *, const char *, unsigned long long, double)
{
    g_sinkCodes.push_back(cudaCode);
}

TEST(PlaybackBackendApply, ADeviceLossInTheStartupProbesCreateSuppressesBeforeTheUnlock)
{
    for (const int code : {702, 2})
    {
        Scope scope;
        const llrpGpuStageTelemetrySink_t previousSink = llrpGetGpuStageTelemetrySinkForTesting();
        llrpNoteReleasedCudaErrorForTesting(-1, 0);
        llrpSetGpuDeviceLossClassifier(&GpuDeviceLossBreaker::classifyDeviceLossCodeForBackend);
        g_sinkCodes.clear();
        llrpSetGpuStageTelemetrySink(&recordingSink);
        g_createdNames.clear();
        g_createNotesCode = code;
        llrpSetGpuReconCreateForTesting(createThatNotesACodeAndFails);
        playback_backend::writeSetting(playback_backend::Backend::Auto);
        playback_backend::applyAtStartup(false, false);
        const std::string created = createdNames();
        const int suppressed = llrpGpuCudaSuppressed();
        const std::vector<int> delivered = g_sinkCodes;
        // r10 adversary A8 on 71e67f52: the label names the probe's own device loss, not a generic failure
        const QString label = playback_backend::sessionDecision().label;
        const QString reason = playback_backend::sessionProbe().reason;
        llrpResetGpuExportBackendForTesting();
        llrpSetGpuReconCreateForTesting(nullptr);
        llrpSetGpuStageTelemetrySink(previousSink);
        llrpSetGpuDeviceLossClassifier(nullptr);
        llrpNoteReleasedCudaErrorForTesting(-1, 0);
        g_createdNames.clear();
        g_sinkCodes.clear();
        ASSERT_EQ(std::string("[cuda]"), created);
        ASSERT_EQ(code == 702 ? 1 : 0, suppressed);
        ASSERT_EQ(1, (int)delivered.size());   // delivered once, before the probe returned
        ASSERT_EQ(code, delivered.at(0));
        ASSERT_QSTR_EQ(code == 702 ? QStringLiteral("CPU (Auto: device lost during the probe)") : QStringLiteral("CPU (Auto: no usable CUDA device)"), label);
        ASSERT_QSTR_EQ(code == 702 ? QStringLiteral("device lost during the probe") : QStringLiteral("backend load or create failed"), reason);
    }
}

// r10 adversary A2 on 71e67f52: an explicit MLVAPP_GPU_PLAYBACK_RECON_DLL=igpu_recon_cuda.dll (searched as Windows searches
// it) and the default (the application directory only) had the same cache key, so either reused the other's backend or the
// other's cached miss. The default now has its own key.
TEST(PlaybackBackendApply, AnExplicitBareNameAndTheDefaultDllNeverShareTheLoadersCache)
{
    Scope scope;
    {
        CudaDllScope dll(true);
        qputenv("MLVAPP_GPU_PLAYBACK_RECON_DLL", QByteArrayLiteral("igpu_recon_cuda.dll"));
        double ms = 0.0;
        ASSERT_EQ(1, llrpGpuPlaybackReconProbeBackend("cuda", &ms));   // the explicit choice (the stand-in for the DLL)
        llrpSetGpuReconCreateForTesting(nullptr);
        qunsetenv("MLVAPP_GPU_PLAYBACK_RECON_DLL");
        ASSERT_EQ(0, llrpGpuPlaybackReconBackendInstalled());          // none beside the test binary
        ASSERT_EQ(0, llrpGpuPlaybackReconProbeBackend("cuda", &ms));   // the default never reuses the explicit instance
    }
    {
        double ms = 0.0;
        ASSERT_EQ(0, llrpGpuPlaybackReconProbeBackend("cuda", &ms));   // the default's miss, cached
        CudaDllScope dll(true);
        qputenv("MLVAPP_GPU_PLAYBACK_RECON_DLL", QByteArrayLiteral("igpu_recon_cuda.dll"));
        ASSERT_EQ(1, llrpGpuPlaybackReconProbeBackend("cuda", &ms));   // and never stands for the explicit choice
        qunsetenv("MLVAPP_GPU_PLAYBACK_RECON_DLL");
    }
}

// PLAYBACK-BACKEND-SETTING-UI-1 r17 (adversary 62bcf2f0:A3 = aa73021f:A4): MLVAPP_GPU_PLAYBACK_RECON_DLL set to the default's own
// key text, "<application directory>\igpu_recon_cuda.dll", was read as an explicit path: the probe's explicit loader refused it
// and cached that miss under the default's key, which export (it ignores the playback-only override) then reused before the
// genuine DLL beside the executable could load. That text now names the default: the install check is the application
// directory's (0 beside the test binary), not an explicit path's -1.
TEST(PlaybackBackendApply, AnExplicitDllSpelledAsTheDefaultsKeyIsTheDefault)
{
    Scope scope;
    qputenv("MLVAPP_GPU_PLAYBACK_RECON_DLL", QByteArrayLiteral("<application directory>\\igpu_recon_cuda.dll"));
    ASSERT_EQ(0, llrpGpuPlaybackReconBackendInstalled());
    qputenv("MLVAPP_GPU_PLAYBACK_RECON_DLL", QByteArrayLiteral("C:\\no-such-dir\\igpu_recon_cuda.dll"));
    ASSERT_EQ(-1, llrpGpuPlaybackReconBackendInstalled());   // a real explicit path is still the user's choice
    qunsetenv("MLVAPP_GPU_PLAYBACK_RECON_DLL");
    ASSERT_EQ(0, llrpGpuPlaybackReconBackendInstalled());
}

// r2: a real external override (no GUI-managed marker) is still the user's request: unmanaged, untouched, never probed.
TEST(PlaybackBackendApply, AnUnmarkedBackendNameIsStillAnExternalOverride)
{
    for (const char *value : {"cpu", "cuda", "garbage"})
    {
        Scope scope;
        CudaDllScope dll(true);
        playback_backend::writeSetting(playback_backend::Backend::Cuda);
        qputenv("MLVAPP_GPU_PLAYBACK_RECON_BACKEND", QByteArray(value));
        playback_backend::applyAtStartup(false, false);
        ASSERT_EQ(std::string(), createdNames());
        ASSERT_EQ(0, llrpGpuExportBackendAttemptedForTesting());
        ASSERT_EQ(std::string(value), qgetenv("MLVAPP_GPU_PLAYBACK_RECON_BACKEND").toStdString());
        ASSERT_FALSE(qEnvironmentVariableIsSet("MLVAPP_GPU_PLAYBACK_RECON_BACKEND_GUI_MANAGED"));
        ASSERT_FALSE(playback_backend::sessionDecision().managed);
        ASSERT_QSTR_EQ(QStringLiteral("Environment"), labelNow());
    }
}

// PLAYBACK-BACKEND-SETTING-UI-1 r20 (adversary a3ad0e1d:A8): a startup loss waits for the application before it is handled, and
// the handler used to stamp it with the time it ran and the GL surface and clip open by then. The loss now counts at its own
// fault time, and one that came before the application existed keeps that moment's profile (no surface, no clip). Swept over
// the ten-minute window: the earlier loss d = window - 1000 .. window + 1000 ms (25 ms steps) before the fault, the fault
// `lag` before the handler, and a GL surface and clip opened between the fault and its handling. A fault time ahead of the
// clock (lag -5000), or from before the window (lag window + 1, and a fault in 2001: a wrong clock that would otherwise keep
// every stored entry in the window), counts as the handler's now.
TEST(PlaybackBackendApply, AStartupLossCountsAtItsOwnFaultTimeAndProfileAcrossTheWindow)
{
    namespace core = GpuDeviceLossBreakerCore;
    Scope scope;
    BreakerScope breaker;
    const std::string unknownKey = core::kStartupLossKey;   // r19 (sol r18 B1): the key a startup-probe loss books
    const long long kFaultIn2001 = -1;   // a lag meaning "the fault says 1000000000000 ms"
    int points = 0, set = 0, unset = 0;
    for (const long long lag : {-5000LL, 1LL, 100000LL, 599000LL, core::kWindowMs + 1, kFaultIn2001})
    {
        for (const bool openedBetween : {false, true})
        {
            if (openedBetween && lag != 1) continue;
            for (long long d = core::kWindowMs - 1000; d <= core::kWindowMs + 1000; d += 25)
            {
                {
                    const std::unique_ptr<QSettings> s = automation_settings::openAppSettings();
                    for (const char *key : core::kSafeStartKeys) s->remove(QString::fromLatin1(key));
                    s->remove(QString::fromLatin1(core::kKeyRecentLosses));
                    s->sync();
                }
                breaker.newProcess({}, Card{kStoredRenderer, "610.74"});
                const long long now = kPinnedClockMs;
                pinTheHandlerClock(now);
                const long long fault = lag == kFaultIn2001 ? 1000000000000LL : now - lag;
                const long long seed = fault - d;
                const bool faultTimeUsed = fault <= now && fault > now - core::kWindowMs;
                {
                    core::Loss first;
                    first.utcMs = seed;
                    first.key = unknownKey;
                    const std::unique_ptr<QSettings> s = automation_settings::openAppSettings();
                    s->setValue(QString::fromLatin1(core::kKeyRecentLosses),
                                QStringList{QString::fromStdString(core::serialize(first))});
                    s->sync();
                }
                GpuFieldTelemetry::CudaFault loss;
                loss.dll = "recon";
                loss.stage = "create:device_count";
                loss.rc = -1;
                loss.cudaCode = 719;
                loss.cudaName = "cudaErrorLaunchFailure";
                loss.site = "startup probe test";
                loss.utcMs = static_cast<double>(fault);
                GpuDeviceLossBreaker::setApplicationAbsentForTesting(true);
                GpuDeviceLossBreaker::onFault(loss);
                GpuDeviceLossBreaker::setApplicationAbsentForTesting(false);
                if (openedBetween)
                {
                    breaker.glSurface = true;   // a GL surface and a clip came before the queued loss ran
                    GpuDeviceLossBreaker::noteClipOpened(1920, 1080, 14, false);
                }
                GpuDeviceLossBreaker::deliverPendingSessionLoss();
                QCoreApplication::processEvents();
                const long long counted = faultTimeUsed ? fault : now;
                const bool want = counted - seed <= core::kWindowMs;
                const std::string tag = "lag=" + std::to_string(lag) + " d=" + std::to_string(d)
                    + (openedBetween ? " opened" : "");
                ASSERT_EQ(tag + (want ? " set" : " unset"), tag + (storedSafeStart() ? " set" : " unset"));
                const QStringList recent = storedRecentLosses();
                ASSERT_EQ(want ? 2 : 1, (int)recent.size());
                core::Loss last;
                ASSERT_TRUE(core::parse(recent.last().toStdString(), &last));
                ASSERT_EQ(unknownKey, last.key);
                if (faultTimeUsed) ASSERT_EQ(fault, last.utcMs);
                else ASSERT_EQ(now, last.utcMs);
                ++(want ? set : unset);
                ++points;
            }
        }
    }
    ASSERT_EQ(7 * 81, points);
    ASSERT_TRUE(set > 150);
    ASSERT_TRUE(unset > 100);
}

// PLAYBACK-BACKEND-R5-A1-CARRY-1 (#962 adversary a25d662a:A9 = 115f56f4:A8 = 73f48105:A11): a stored entry stamped later than the
// present has a negative age; it used to be kept and counted, so one real loss set the persisted safe start. It is now dropped.
// The present is the handler's now, not the loss's fault time: a startup loss is handled up to kWindowMs after its fault, and a
// real loss another instance stored in between still counts.
namespace
{
void deliverAStartupLossOverAStoredEntry(BreakerScope &breaker, const std::string &key, long long fault, long long storedUtcMs,
                                         const std::function<void()> &afterNewProcess = std::function<void()>())
{
    namespace core = GpuDeviceLossBreakerCore;
    {
        const std::unique_ptr<QSettings> s = automation_settings::openAppSettings();
        for (const char *k : core::kSafeStartKeys) s->remove(QString::fromLatin1(k));
        core::Loss stored;
        stored.utcMs = storedUtcMs;
        stored.key = key;
        s->setValue(QString::fromLatin1(core::kKeyRecentLosses), QStringList{QString::fromStdString(core::serialize(stored))});
        s->sync();
    }
    breaker.newProcess({}, Card{kStoredRenderer, "610.74"});
    if (afterNewProcess) afterNewProcess();
    GpuFieldTelemetry::CudaFault loss;
    loss.dll = "recon";
    loss.stage = "create:device_count";
    loss.rc = -1;
    loss.cudaCode = 719;
    loss.cudaName = "cudaErrorLaunchFailure";
    loss.site = "startup probe test";
    loss.utcMs = static_cast<double>(fault);
    GpuDeviceLossBreaker::setApplicationAbsentForTesting(true);
    GpuDeviceLossBreaker::onFault(loss);
    GpuDeviceLossBreaker::setApplicationAbsentForTesting(false);
    GpuDeviceLossBreaker::deliverPendingSessionLoss();
    QCoreApplication::processEvents();
}
} // namespace

TEST(PlaybackBackendApply, AStoredLossFromAfterTheClockStepsBackSetsNoSafeStart)
{
    namespace core = GpuDeviceLossBreakerCore;
    Scope scope;
    BreakerScope breaker;
    const std::string unknownKey = core::kStartupLossKey;   // r19 (sol r18 B1): the key a startup-probe loss books
    const long long fault = kPinnedClockMs - 1;
    deliverAStartupLossOverAStoredEntry(breaker, unknownKey, fault, fault + 900000, []() { pinTheHandlerClock(); });
    ASSERT_FALSE(storedSafeStart());
    const QStringList recent = storedRecentLosses();
    ASSERT_EQ(1, (int)recent.size());
    core::Loss only;
    ASSERT_TRUE(core::parse(recent.at(0).toStdString(), &only));
    ASSERT_EQ(fault, only.utcMs);
    ASSERT_EQ(unknownKey, only.key);
}

TEST(PlaybackBackendApply, ADeferredStartupLossStillCountsAStoredLossFromBeforeItsHandling)
{
    namespace core = GpuDeviceLossBreakerCore;
    Scope scope;
    BreakerScope breaker;
    const std::string unknownKey = core::kStartupLossKey;   // r19 (sol r18 B1): the key a startup-probe loss books
    const long long fault = kPinnedClockMs - 300000;
    deliverAStartupLossOverAStoredEntry(breaker, unknownKey, fault, fault + 60000,   // after the fault, before its handling
                                        []() { pinTheHandlerClock(); });
    ASSERT_TRUE(storedSafeStart());
    ASSERT_EQ(2, (int)storedRecentLosses().size());
}

// Adversary 37b4ee7a:A1: the present is read after the store. Another instance can store a real loss after the handler reads
// its clock and before it reads the store; that loss is stamped later than the handler's first clock reading, and it counts.
// r2 (adversary 99c885e3:A8): on the handler's clock, never the wall clock. The clock reads T before the store; the other
// instance stamps its loss T+50, and the clock reads T+50 after the store, so the row is not later than the present and counts.
// The A8 input, the clock reading T+49 after the store (a step back between the stamp and the reading), makes the row later than
// the present: it is dropped and no safe start is set, which the test now states instead of failing on.
TEST(PlaybackBackendApply, ALossAnotherInstanceStoresWhileTheHandlerRunsStillCounts)
{
    namespace core = GpuDeviceLossBreakerCore;
    Scope scope;
    BreakerScope breaker;
    const std::string unknownKey = core::kStartupLossKey;   // r19 (sol r18 B1): the key a startup-probe loss books
    const long long T = kPinnedClockMs;
    for (const long long afterStore : {T + 50, T + 49})
    {
        {
            const std::unique_ptr<QSettings> s = automation_settings::openAppSettings();
            for (const char *k : core::kSafeStartKeys) s->remove(QString::fromLatin1(k));
            s->remove(QString::fromLatin1(core::kKeyRecentLosses));
            s->sync();
        }
        breaker.newProcess({}, Card{kStoredRenderer, "610.74"});
        long long clock = T;
        bool hookRan = false;
        GpuDeviceLossBreaker::setClockForTesting([&clock]() { return clock; });
        GpuDeviceLossBreaker::setBeforeRecentReadForTesting([&clock, &hookRan, &unknownKey, T, afterStore]() {
            core::Loss other;
            other.utcMs = T + 50;
            other.key = unknownKey;
            const std::unique_ptr<QSettings> s = automation_settings::openAppSettings();
            s->setValue(QString::fromLatin1(core::kKeyRecentLosses), QStringList{QString::fromStdString(core::serialize(other))});
            s->sync();
            clock = afterStore;
            hookRan = true;
        });
        GpuFieldTelemetry::CudaFault loss;
        loss.dll = "recon";
        loss.stage = "create:device_count";
        loss.rc = -1;
        loss.cudaCode = 719;
        loss.cudaName = "cudaErrorLaunchFailure";
        loss.site = "startup probe test";
        loss.utcMs = static_cast<double>(T - 1000);
        GpuDeviceLossBreaker::setApplicationAbsentForTesting(true);
        GpuDeviceLossBreaker::onFault(loss);
        GpuDeviceLossBreaker::setApplicationAbsentForTesting(false);
        GpuDeviceLossBreaker::deliverPendingSessionLoss();
        QCoreApplication::processEvents();
        const bool counts = afterStore >= T + 50;
        const std::string tag = "after store T+" + std::to_string(afterStore - T);
        ASSERT_TRUE(hookRan);
        ASSERT_EQ(tag + (counts ? " set" : " unset"), tag + (storedSafeStart() ? " set" : " unset"));
        ASSERT_EQ(counts ? 2 : 1, (int)storedRecentLosses().size());
    }
}

// r4 (sol r3c H1, fable r3c hardening 1) TIMING_SWEEP: the second clock reading is pinned to the END of the store read. Another
// instance stores a loss at T+50 before the read (the before-read hook), and the hook leaves the clock at `before`; the clock then
// reads `end` at the end of the store read. `before` is T+40, T+49, T+50 or T+60 and `end` is swept T+40 .. T+60 in 1 ms steps,
// so each side of the stored row's time is crossed in both directions (a clock that moves on, and one that steps back). The row
// counts, and the safe start is set, exactly when `end` is not before T+50: `before` never decides it. A reading taken right
// after the before-read hook (sol's mutation) reads `before` and fails 42 of the 84 points (11 each at T+40 and T+49, 10 each at
// T+50 and T+60; adversary d0b15269:A7).
TEST(PlaybackBackendApply, TheSecondClockReadingIsTakenAtTheEndOfTheStoreRead)
{
    namespace core = GpuDeviceLossBreakerCore;
    Scope scope;
    BreakerScope breaker;
    const std::string unknownKey = core::kStartupLossKey;   // r19 (sol r18 B1): the key a startup-probe loss books
    const long long T = kPinnedClockMs;
    int points = 0, set = 0, endRan = 0;
    for (const long long before : {T + 40, T + 49, T + 50, T + 60})
    {
        for (long long end = T + 40; end <= T + 60; ++end)
        {
            {
                const std::unique_ptr<QSettings> s = automation_settings::openAppSettings();
                for (const char *k : core::kSafeStartKeys) s->remove(QString::fromLatin1(k));
                s->remove(QString::fromLatin1(core::kKeyRecentLosses));
                s->sync();
            }
            breaker.newProcess({}, Card{kStoredRenderer, "610.74"});
            long long clock = T;
            GpuDeviceLossBreaker::setClockForTesting([&clock]() { return clock; });
            GpuDeviceLossBreaker::setBeforeRecentReadForTesting([&clock, &unknownKey, T, before]() {
                core::Loss other;
                other.utcMs = T + 50;
                other.key = unknownKey;
                const std::unique_ptr<QSettings> s = automation_settings::openAppSettings();
                s->setValue(QString::fromLatin1(core::kKeyRecentLosses), QStringList{QString::fromStdString(core::serialize(other))});
                s->sync();
                clock = before;
            });
            GpuDeviceLossBreaker::setEndOfRecentReadForTesting([&clock, &endRan, end]() {
                clock = end;
                ++endRan;
            });
            GpuFieldTelemetry::CudaFault loss;
            loss.dll = "recon";
            loss.stage = "create:device_count";
            loss.rc = -1;
            loss.cudaCode = 719;
            loss.cudaName = "cudaErrorLaunchFailure";
            loss.site = "end of store read test";
            loss.utcMs = static_cast<double>(T - 1000);
            GpuDeviceLossBreaker::setApplicationAbsentForTesting(true);
            GpuDeviceLossBreaker::onFault(loss);
            GpuDeviceLossBreaker::setApplicationAbsentForTesting(false);
            GpuDeviceLossBreaker::deliverPendingSessionLoss();
            QCoreApplication::processEvents();
            const bool want = end >= T + 50;
            const std::string tag = "before=T+" + std::to_string(before - T) + " end=T+" + std::to_string(end - T);
            ASSERT_EQ(tag + (want ? " set" : " unset"), tag + (storedSafeStart() ? " set" : " unset"));
            ASSERT_EQ(want ? 2 : 1, (int)storedRecentLosses().size());
            set += want ? 1 : 0;
            ++points;
        }
    }
    ASSERT_EQ(4 * 21, points);
    ASSERT_EQ(4 * 21, endRan);
    ASSERT_EQ(4 * 11, set);
}

// Adversary 4ba63ef8:A1: the clock steps back while the handler runs (5000 -> 2000 ms past a base, before the store is read). The
// fault time is checked against the first reading, 5000, and kept (1000); the present is the reading after the store, 2000, never
// the later of the two, so a stored row at 4000 is later than the present and is dropped.
TEST(PlaybackBackendApply, AClockStepBackWhileTheHandlerRunsStillDropsALaterStoredLoss)
{
    namespace core = GpuDeviceLossBreakerCore;
    Scope scope;
    BreakerScope breaker;
    const std::string unknownKey = core::kStartupLossKey;   // r19 (sol r18 B1): the key a startup-probe loss books
    const long long base = QDateTime::currentMSecsSinceEpoch() - 10000;
    long long clock = base + 5000;
    deliverAStartupLossOverAStoredEntry(breaker, unknownKey, base + 1000, base + 4000, [&clock, base]() {
        GpuDeviceLossBreaker::setClockForTesting([&clock]() { return clock; });
        GpuDeviceLossBreaker::setBeforeRecentReadForTesting([&clock, base]() { clock = base + 2000; });
    });
    ASSERT_FALSE(storedSafeStart());
    const QStringList recent = storedRecentLosses();
    ASSERT_EQ(1, (int)recent.size());
    core::Loss only;
    ASSERT_TRUE(core::parse(recent.at(0).toStdString(), &only));
    ASSERT_EQ(base + 1000, only.utcMs);
}

// Adversary 4ba63ef8:A7: the handler bounds stored losses by its own clock exactly. A deferred loss (fault 300 s before the
// clock) counts a row stamped at the clock and drops one stamped a millisecond after it.
TEST(PlaybackBackendApply, TheHandlerBoundsStoredLossesByItsOwnClockExactly)
{
    namespace core = GpuDeviceLossBreakerCore;
    Scope scope;
    BreakerScope breaker;
    const std::string unknownKey = core::kStartupLossKey;   // r19 (sol r18 B1): the key a startup-probe loss books
    const long long clock = QDateTime::currentMSecsSinceEpoch();
    const auto fixClock = [clock]() { GpuDeviceLossBreaker::setClockForTesting([clock]() { return clock; }); };
    deliverAStartupLossOverAStoredEntry(breaker, unknownKey, clock - 300000, clock + 1, fixClock);
    ASSERT_FALSE(storedSafeStart());
    ASSERT_EQ(1, (int)storedRecentLosses().size());
    deliverAStartupLossOverAStoredEntry(breaker, unknownKey, clock - 300000, clock, fixClock);
    ASSERT_TRUE(storedSafeStart());
    ASSERT_EQ(2, (int)storedRecentLosses().size());
}

// r2 (adversary 99c885e3:A1): the fault time is checked against the clock reading taken BEFORE the store, and only the reading
// taken after it bounds the stored losses. A store read that ends past the window (T+599999 before it, T+600001 after it) used
// to restamp the fault to the later reading, prune its T-1000 repeat as 601001 ms old and leave safe start unset.
TEST(PlaybackBackendApply, ASlowStoreReadAcrossTheWindowKeepsTheFaultTime)
{
    namespace core = GpuDeviceLossBreakerCore;
    Scope scope;
    BreakerScope breaker;
    const std::string unknownKey = core::kStartupLossKey;   // r19 (sol r18 B1): the key a startup-probe loss books
    const long long T = kPinnedClockMs;
    long long clock = T + 599999;
    deliverAStartupLossOverAStoredEntry(breaker, unknownKey, T, T - 1000, [&clock, T]() {
        GpuDeviceLossBreaker::setClockForTesting([&clock]() { return clock; });
        GpuDeviceLossBreaker::setBeforeRecentReadForTesting([&clock, T]() { clock = T + 600001; });
    });
    ASSERT_TRUE(storedSafeStart());
    const QStringList recent = storedRecentLosses();
    ASSERT_EQ(2, (int)recent.size());
    core::Loss last;
    ASSERT_TRUE(core::parse(recent.last().toStdString(), &last));
    ASSERT_EQ(T, last.utcMs);
}

// r2 TIMING_SWEEP (adversary 99c885e3:A1): the reading before the store swept across the window bound, T+599000 .. T+601000 in
// 50 ms steps, against a reading after the store 3000 ms earlier (a clock step back), equal, and 1, 2 and 1000 ms later. The
// fault time T is kept, and its T-1000 repeat counts, exactly when the first reading is within kWindowMs of the fault;
// otherwise the loss counts at the first reading and the repeat is pruned. The reading after the store never decides it.
TEST(PlaybackBackendApply, TheFaultTimeIsCheckedAgainstTheReadingBeforeTheStoreAcrossTheWindow)
{
    namespace core = GpuDeviceLossBreakerCore;
    Scope scope;
    BreakerScope breaker;
    const std::string unknownKey = core::kStartupLossKey;   // r19 (sol r18 B1): the key a startup-probe loss books
    const long long T = kPinnedClockMs;
    int points = 0, set = 0, unset = 0;
    for (long long before = T + core::kWindowMs - 1000; before <= T + core::kWindowMs + 1000; before += 50)
    {
        for (const long long storeRead : {-3000LL, 0LL, 1LL, 2LL, 1000LL})
        {
            long long clock = before;
            const long long after = before + storeRead;
            deliverAStartupLossOverAStoredEntry(breaker, unknownKey, T, T - 1000, [&clock, after]() {
                GpuDeviceLossBreaker::setClockForTesting([&clock]() { return clock; });
                GpuDeviceLossBreaker::setBeforeRecentReadForTesting([&clock, after]() { clock = after; });
            });
            const bool want = before - T <= core::kWindowMs;
            const std::string tag = "before=T+" + std::to_string(before - T) + " after=T+" + std::to_string(after - T);
            ASSERT_EQ(tag + (want ? " set" : " unset"), tag + (storedSafeStart() ? " set" : " unset"));
            const QStringList recent = storedRecentLosses();
            ASSERT_EQ(want ? 2 : 1, (int)recent.size());
            core::Loss last;
            ASSERT_TRUE(core::parse(recent.last().toStdString(), &last));
            ASSERT_EQ(tag + " loss=T+" + std::to_string((want ? T : before) - T),
                      tag + " loss=T+" + std::to_string(last.utcMs - T));
            ++(want ? set : unset);
            ++points;
        }
    }
    ASSERT_EQ(41 * 5, points);
    ASSERT_EQ(21 * 5, set);
    ASSERT_EQ(20 * 5, unset);
}

// r2 (adversary 99c885e3:A7): a clock at the bottom of the range checks the fault time with no signed overflow
// (core::lossTimeFor). The loss counts at that clock, and the stored repeat, later than it, is dropped.
TEST(PlaybackBackendApply, AClockAtTheBottomOfTheRangeIsHandledWithoutOverflow)
{
    namespace core = GpuDeviceLossBreakerCore;
    Scope scope;
    BreakerScope breaker;
    const std::string unknownKey = core::kStartupLossKey;   // r19 (sol r18 B1): the key a startup-probe loss books
    const long long T = kPinnedClockMs;
    deliverAStartupLossOverAStoredEntry(breaker, unknownKey, T, T - 1000,
                                        []() { pinTheHandlerClock(std::numeric_limits<long long>::min()); });
    ASSERT_FALSE(storedSafeStart());
    ASSERT_EQ(1, (int)storedRecentLosses().size());
}

// r2 (adversary d6aac082:A1): the clock steps back while the handler runs (T+5000 before the store, T+2000 after it) and the
// fault time, T+4500, is within the window before the first reading, so the loss keeps it. A stored row at T+4000 is later than
// the reading after the store and is dropped: the loss's own time never lifts the bound. The second shape, a fault at T+6000
// (ahead of the first reading), counts at T+5000 and drops the row the same way.
TEST(PlaybackBackendApply, ALossTimeLaterThanTheClockAfterAStepBackNeverKeepsALaterStoredLoss)
{
    namespace core = GpuDeviceLossBreakerCore;
    Scope scope;
    BreakerScope breaker;
    const std::string unknownKey = core::kStartupLossKey;   // r19 (sol r18 B1): the key a startup-probe loss books
    const long long T = kPinnedClockMs;
    for (const long long fault : {T + 4500, T + 6000})
    {
        long long clock = T + 5000;
        deliverAStartupLossOverAStoredEntry(breaker, unknownKey, fault, T + 4000, [&clock, T]() {
            GpuDeviceLossBreaker::setClockForTesting([&clock]() { return clock; });
            GpuDeviceLossBreaker::setBeforeRecentReadForTesting([&clock, T]() { clock = T + 2000; });
        });
        const std::string tag = "fault=T+" + std::to_string(fault - T);
        ASSERT_EQ(tag + " unset", tag + (storedSafeStart() ? " set" : " unset"));
        const QStringList recent = storedRecentLosses();
        ASSERT_EQ(1, (int)recent.size());
        core::Loss only;
        ASSERT_TRUE(core::parse(recent.at(0).toStdString(), &only));
        ASSERT_EQ(fault < T + 5000 ? fault : T + 5000, only.utcMs);
    }
}

// r2 TIMING_SWEEP (adversary d6aac082:A1): a clock step back swept. The first reading is T+5000; the reading after the store is
// swept T+1000 .. T+6000 in 250 ms steps; the fault is T+1000 (before both), T+4500 (between them) or T+6000 (ahead of both,
// counted at T+5000); a row is stored at T+4000. The row counts exactly when it is not later than the reading after the store.
TEST(PlaybackBackendApply, AStoredLossCountsExactlyWhenItIsNotLaterThanTheClockAfterTheStore)
{
    namespace core = GpuDeviceLossBreakerCore;
    Scope scope;
    BreakerScope breaker;
    const std::string unknownKey = core::kStartupLossKey;   // r19 (sol r18 B1): the key a startup-probe loss books
    const long long T = kPinnedClockMs;
    int points = 0, set = 0, unset = 0;
    for (long long after = T + 1000; after <= T + 6000; after += 250)
    {
        for (const long long fault : {T + 1000, T + 4500, T + 6000})
        {
            long long clock = T + 5000;
            deliverAStartupLossOverAStoredEntry(breaker, unknownKey, fault, T + 4000, [&clock, after]() {
                GpuDeviceLossBreaker::setClockForTesting([&clock]() { return clock; });
                GpuDeviceLossBreaker::setBeforeRecentReadForTesting([&clock, after]() { clock = after; });
            });
            const bool want = T + 4000 <= after;
            const std::string tag = "after=T+" + std::to_string(after - T) + " fault=T+" + std::to_string(fault - T);
            ASSERT_EQ(tag + (want ? " set" : " unset"), tag + (storedSafeStart() ? " set" : " unset"));
            const QStringList recent = storedRecentLosses();
            ASSERT_EQ(want ? 2 : 1, (int)recent.size());
            core::Loss last;
            ASSERT_TRUE(core::parse(recent.last().toStdString(), &last));
            ASSERT_EQ(fault < T + 5000 ? fault : T + 5000, last.utcMs);
            ++(want ? set : unset);
            ++points;
        }
    }
    ASSERT_EQ(21 * 3, points);
    ASSERT_EQ(9 * 3, set);
    ASSERT_EQ(12 * 3, unset);
}

// r3 (adversary 27c55f81:A1): a session loss handled after the application exists, as a new process over the kept store. The
// handler's clock reads `entry` until its GL identity read sets it to `postGl`; nothing moves it after that. `clock` and
// `glReads` belong to the caller and outlive the queued handler.
namespace
{
void seedRecentLosses(const std::vector<GpuDeviceLossBreakerCore::Loss> &rows)
{
    namespace core = GpuDeviceLossBreakerCore;
    const std::unique_ptr<QSettings> s = automation_settings::openAppSettings();
    for (const char *k : core::kSafeStartKeys) s->remove(QString::fromLatin1(k));
    QStringList list;
    for (const core::Loss &row : rows) list << QString::fromStdString(core::serialize(row));
    if (list.isEmpty())
        s->remove(QString::fromLatin1(core::kKeyRecentLosses));
    else
        s->setValue(QString::fromLatin1(core::kKeyRecentLosses), list);
    s->sync();
}

void deliverASessionLossWithAGlRead(BreakerScope &breaker, long long &clock, int &glReads, long long fault, long long entry,
                                    long long postGl)
{
    breaker.newProcess({}, Card{kStoredRenderer, "610.74"});
    // r17 (adversary f01eafe4:A1): the GL read names a card. An ordinary loss with no GL identity and no clip is on the
    // startup key and books nothing (sol r14 B1), so a blank read would leave these clock rows with no history to check.
    GpuDeviceLossBreaker::installForTesting([]() { return std::vector<Card>(); }, [&clock, &glReads, postGl]() {
        clock = postGl;
        ++glReads;
        GpuFieldTelemetry::GlIdentity id;
        id.renderer = QString::fromLatin1(kStoredRenderer);
        id.driver = QStringLiteral("610.74");
        return id;
    });
    clock = entry;
    glReads = 0;
    GpuDeviceLossBreaker::setClockForTesting([&clock]() { return clock; });
    GpuFieldTelemetry::CudaFault loss;
    loss.dll = "recon";
    loss.stage = "recon:run";
    loss.rc = -1;
    loss.cudaCode = 719;
    loss.cudaName = "cudaErrorLaunchFailure";
    loss.site = "first clock reading test";
    loss.utcMs = static_cast<double>(fault);
    GpuDeviceLossBreaker::onFault(loss);
    QCoreApplication::processEvents();
}
} // namespace

// r3 (adversary 27c55f81:A1, which replaces r2's d6aac082:A2 row): the first clock reading is taken where the base took it,
// after the handler's GL identity read and its clip snapshot. The 27c55f81:A1 input: launch 1 faults at T+4500, is handled at
// T+5000, and the clock steps back to T+2000 during the GL identity read; the fault is ahead of that reading, so the loss counts
// at T+2000. Launch 2 faults at T+2500 and reads T+2600: the T+2000 loss is not later than its clock and the two set the safe
// start. With the reading taken before the GL read, launch 1 stored T+4500, launch 2 dropped it as later than its clock and
// counted one. RED on 27c55f81.
TEST(PlaybackBackendApply, TheFirstClockReadingIsTakenAfterTheGlIdentityRead)
{
    namespace core = GpuDeviceLossBreakerCore;
    Scope scope;
    long long clock = 0;
    int glReads = 0;
    BreakerScope breaker;
    const long long T = kPinnedClockMs;
    seedRecentLosses({});
    deliverASessionLossWithAGlRead(breaker, clock, glReads, T + 4500, T + 5000, T + 2000);
    ASSERT_TRUE(glReads > 0);
    ASSERT_FALSE(storedSafeStart());
    QStringList recent = storedRecentLosses();
    ASSERT_EQ(1, (int)recent.size());
    core::Loss first;
    ASSERT_TRUE(core::parse(recent.at(0).toStdString(), &first));
    ASSERT_EQ(std::string("launch 1 loss=T+2000"), "launch 1 loss=T+" + std::to_string(first.utcMs - T));

    deliverASessionLossWithAGlRead(breaker, clock, glReads, T + 2500, T + 2600, T + 2600);
    ASSERT_TRUE(glReads > 0);
    ASSERT_TRUE(storedSafeStart());
    recent = storedRecentLosses();
    ASSERT_EQ(2, (int)recent.size());
    core::Loss last;
    ASSERT_TRUE(core::parse(recent.last().toStdString(), &last));
    ASSERT_EQ(T + 2500, last.utcMs);
}

// r3 TIMING_SWEEP (adversary 27c55f81:A1, d6aac082:A2): the fault time is checked against the reading taken after the GL identity
// read, swept across each bound against a handler-entry reading on either side that never decides it.
// Family 1, the window bound: fault T over a stored T-1000 repeat; entry T+599000 (inside) or T+601000 (outside); the post-GL
// reading swept T+599000 .. T+601000 in 50 ms steps. The fault keeps its time, and the repeat counts, exactly when the post-GL
// reading is within kWindowMs of the fault; otherwise the loss counts at that reading and the repeat is pruned.
// Family 2, the fault-ahead bound: no stored row; fault T+4500; entry T+1000 or T+5000 (before or after the fault); the post-GL
// reading swept T+1000 .. T+6000 in 250 ms steps. The loss counts at its fault time exactly when the fault is before the post-GL
// reading, else at that reading. RED on 27c55f81 (the entry reading decided both families).
TEST(PlaybackBackendApply, TheFaultTimeIsCheckedAgainstTheReadingAfterTheGlReadAcrossEachBound)
{
    namespace core = GpuDeviceLossBreakerCore;
    Scope scope;
    long long clock = 0;
    int glReads = 0;
    BreakerScope breaker;
    // r17 (adversary f01eafe4:A1): the stored repeat is on the card deliverASessionLossWithAGlRead's GL read names.
    const std::string cardKey = core::profileKey(kStoredRenderer, "610.74", 0, 0, 0, false);
    const long long T = kPinnedClockMs;
    int points = 0, set = 0, faultTime = 0;
    for (const long long entry : {T + core::kWindowMs - 1000, T + core::kWindowMs + 1000})
    {
        for (long long postGl = T + core::kWindowMs - 1000; postGl <= T + core::kWindowMs + 1000; postGl += 50)
        {
            seedRecentLosses({core::Loss{T - 1000, cardKey}});
            deliverASessionLossWithAGlRead(breaker, clock, glReads, T, entry, postGl);
            const bool want = postGl - T <= core::kWindowMs;
            const std::string tag = "entry=T+" + std::to_string(entry - T) + " postGl=T+" + std::to_string(postGl - T);
            ASSERT_TRUE(glReads > 0);
            ASSERT_EQ(tag + (want ? " set" : " unset"), tag + (storedSafeStart() ? " set" : " unset"));
            const QStringList recent = storedRecentLosses();
            ASSERT_EQ(want ? 2 : 1, (int)recent.size());
            core::Loss last;
            ASSERT_TRUE(core::parse(recent.last().toStdString(), &last));
            ASSERT_EQ(tag + " loss=T+" + std::to_string((want ? T : postGl) - T), tag + " loss=T+" + std::to_string(last.utcMs - T));
            set += want ? 1 : 0;
            ++points;
        }
    }
    ASSERT_EQ(2 * 41, points);
    ASSERT_EQ(2 * 21, set);
    for (const long long entry : {T + 1000, T + 5000})
    {
        for (long long postGl = T + 1000; postGl <= T + 6000; postGl += 250)
        {
            const long long fault = T + 4500;
            seedRecentLosses({});
            deliverASessionLossWithAGlRead(breaker, clock, glReads, fault, entry, postGl);
            const long long want = fault < postGl && postGl - fault <= core::kWindowMs ? fault : postGl;
            const std::string tag = "entry=T+" + std::to_string(entry - T) + " postGl=T+" + std::to_string(postGl - T);
            ASSERT_TRUE(glReads > 0);
            ASSERT_FALSE(storedSafeStart());
            const QStringList recent = storedRecentLosses();
            ASSERT_EQ(1, (int)recent.size());
            core::Loss only;
            ASSERT_TRUE(core::parse(recent.at(0).toStdString(), &only));
            ASSERT_EQ(tag + " loss=T+" + std::to_string(want - T), tag + " loss=T+" + std::to_string(only.utcMs - T));
            // The fault branch, not value equality: at postGl == fault the reading is taken, and it equals the fault time
            // (adversary 4480d948:A1).
            faultTime += fault < postGl ? 1 : 0;
            ++points;
        }
    }
    ASSERT_EQ(2 * 41 + 2 * 21, points);
    ASSERT_EQ(2 * 6, faultTime);
}

// r4 (sol r3c B1): the handler's form takes the loss by reference and prunes the history before recordLoss reads it. The sol
// input: the loss supplied is recent[0] (K at T) over a P at T-1, handled at T-1. The prune drops K, and the in-place remove_if
// moved P into the slot the reference names, so the loss read as P: two P rows were stored and the safe start was set. The loss
// is now copied before anything is pruned: P then K are stored, the K loss counts once and no safe start is set. RED on 3ed06090.
TEST(PlaybackBackendApply, TheHandlersFormRecordsALossThatIsARowOfTheHistoryItPrunes)
{
    namespace core = GpuDeviceLossBreakerCore;
    const long long T = kPinnedClockMs;
    std::vector<core::Loss> recent = {{T, "K"}, {T - 1, "P"}};
    const core::RecordResult r = core::recordHandledLoss(recent, recent[0], T - 1);
    ASSERT_EQ(2, (int)recent.size());
    ASSERT_EQ(std::string("P,K"), recent[0].key + "," + recent[1].key);
    ASSERT_EQ(T - 1, recent[0].utcMs);
    ASSERT_EQ(T, recent[1].utcMs);
    ASSERT_EQ(1, r.sameProfileInWindow);
    ASSERT_FALSE(r.setSafeStart);
}

// r4 (sol r3c B1, reversed rows): the loss supplied is recent[1], the row the prune erases. Read after the erase it was a
// dangling reference (undefined behaviour); copied first, the result is the same as for the rows in the other order.
TEST(PlaybackBackendApply, TheHandlersFormRecordsALossThatIsTheHistoryRowItErases)
{
    namespace core = GpuDeviceLossBreakerCore;
    const long long T = kPinnedClockMs;
    std::vector<core::Loss> recent = {{T - 1, "P"}, {T, "K"}};
    const core::RecordResult r = core::recordHandledLoss(recent, recent[1], T - 1);
    ASSERT_EQ(2, (int)recent.size());
    ASSERT_EQ(std::string("P,K"), recent[0].key + "," + recent[1].key);
    ASSERT_EQ(T - 1, recent[0].utcMs);
    ASSERT_EQ(T, recent[1].utcMs);
    ASSERT_EQ(1, r.sameProfileInWindow);
    ASSERT_FALSE(r.setSafeStart);
}

// r4 (adversary d0b15269:A4): a row passed as an rvalue (std::move(recent[0])) is copied as well, never moved out of the history.
// With the loss taken by value, the parameter was move-constructed from the row, which stayed in the history empty: [empty,K]
// was stored and the count was 1, where an lvalue or a copy stores [K,K] and counts 2. RED on d0b15269.
TEST(PlaybackBackendApply, TheHandlersFormNeverMovesALossOutOfTheHistory)
{
    namespace core = GpuDeviceLossBreakerCore;
    const long long T = kPinnedClockMs;
    std::vector<core::Loss> recent = {{T, "K"}};
    const core::RecordResult r = core::recordHandledLoss(recent, std::move(recent[0]), T);
    ASSERT_EQ(2, (int)recent.size());
    ASSERT_EQ(std::string("K,K"), recent[0].key + "," + recent[1].key);
    ASSERT_EQ(2, r.sameProfileInWindow);
    ASSERT_TRUE(r.setSafeStart);
}

// r4 (adversary d0b15269:A1, DISTINGUISH): a loss handled more than kWindowMs after its fault counts at the handler's clock (the
// base's rule, base GpuDeviceLossBreaker.cpp:164, kept by core::lossTimeFor: a fault time that old is read as a wrong clock), and
// a stored loss within kWindowMs of that clock is its repeat. The A1 input: fault T handled at T+609000, a stored loss at
// T+601000 on the same profile. The base set the safe start for it with that row alone; with seven other profiles stored after
// it (eight rows) the base's cap evicted the row before its count and missed the repeat, which r2 ruled a defect (adversary
// 30ef1b44:A1: the count comes before the cap). The decision is now the same for one row and for eight.
TEST(PlaybackBackendApply, ALateHandledLossCountsAtItsClockWhateverTheHistoryLength)
{
    namespace core = GpuDeviceLossBreakerCore;
    const long long T = kPinnedClockMs;
    const std::string k = core::kStartupLossKey;   // r19 (sol r18 B1): a startup-probe loss's key; a blank-key row is no repeat
    const long long lossMs = core::lossTimeFor(T, T + 609000);
    ASSERT_EQ(T + 609000, lossMs);
    for (const int others : {0, 7})
    {
        std::vector<core::Loss> recent = {{T + 601000, k}};
        for (int i = 0; i < others; ++i) recent.push_back({T + 602000 + 1000 * i, "p" + std::to_string(i)});
        const core::RecordResult r = core::recordHandledLoss(recent, {lossMs, k}, T + 609000);
        const std::string tag = "rows=" + std::to_string(1 + others);
        ASSERT_EQ(tag + " count=2", tag + " count=" + std::to_string(r.sameProfileInWindow));
        ASSERT_TRUE(r.setSafeStart);
        ASSERT_EQ((int)std::min<std::size_t>(2 + others, core::kMaxRecent), (int)recent.size());
        ASSERT_EQ(lossMs, recent.back().utcMs);
    }
}

// r20 (adversary 6a14e44d:A9): a start flagged at 610.74 reads the card at 610.74; GL at clip open shows 611.02, so that flag
// clears. A loss on 611.02 then sets a fresh flag in the same process. The next clip open used to check it against the start's
// card read, which predates it: 610.74 read as "another driver" and the fresh flag was removed, so the next launch lost it.
TEST(PlaybackBackendApply, AFlagThisSessionSetSurvivesTheNextClipOpenAgainstTheStartsOlderCardRead)
{
    namespace core = GpuDeviceLossBreakerCore;
    Scope scope;
    CudaDllScope dll(true);
    BreakerScope breaker;
    playback_backend::writeSetting(playback_backend::Backend::Auto);
    storeSafeStart(kStoredRenderer, "610.74");
    breaker.startAndOpenAClip({Card{kCardName, "610.74"}}, Card{kStoredRenderer, "611.02"});
    ASSERT_FALSE(storedSafeStart());
    ASSERT_EQ(1, breaker.cardReads);
    pinTheHandlerClock();
    {
        core::Loss earlier;
        earlier.utcMs = kPinnedClockMs - 60000;
        earlier.key = core::profileKey(kStoredRenderer, "611.02", 1920, 1080, 14, false);
        const std::unique_ptr<QSettings> s = automation_settings::openAppSettings();
        s->setValue(QString::fromLatin1(core::kKeyRecentLosses), QStringList{QString::fromStdString(core::serialize(earlier))});
        s->sync();
    }
    GpuFieldTelemetry::CudaFault loss;
    loss.dll = "recon";
    loss.stage = "recon:run";
    loss.rc = -1;
    loss.cudaCode = 719;
    loss.cudaName = "cudaErrorLaunchFailure";
    loss.site = "clip-open identity test";
    GpuDeviceLossBreaker::onFault(loss);
    QCoreApplication::processEvents();
    ASSERT_TRUE(storedSafeStart());
    ASSERT_EQ(std::string(kStoredRenderer) + " @ 611.02", storedIdentity());
    for (int clip = 0; clip < 2; ++clip)
    {
        GpuDeviceLossBreaker::noteClipOpened(1920, 1080, 14, false);   // GL still on 611.02
        ASSERT_TRUE(storedSafeStart());
        ASSERT_EQ(std::string(kStoredRenderer) + " @ 611.02", storedIdentity());
        ASSERT_EQ(1, llrpGpuCudaSuppressed());
    }
}

// PLAYBACK-BACKEND-STARTUP-LOSS-CLIP-KEY-1 (#962 adversary a25d662a:A6, Grok G6): a loss carries what was known when it was
// captured. The queued handler used to read the GL identity and the open clip when it ran, so a CUDA probe's loss (the preset
// turned on mid-session, or a start whose application already exists) was booked against the clip open then, and a clip opened
// or a GL surface made between a fault and its handling took that fault. A probe processes no clip: its loss books the startup
// key (no GL identity, no clip). Any other loss books the GL identity and clip onFault saw.
namespace
{
// The stage sink as GpuFieldTelemetry::install sets it, minus the telemetry: the probe's noted code reaches onFault on the
// thread that drained it (the probe thread).
void forwardTheNoteToTheBreaker(const char *stage, int rc, double, int cudaCode, const char *cudaName, const char *site,
                                const char *role, unsigned long long dropped, double notedUtcMs)
{
    GpuFieldTelemetry::CudaFault fault;
    fault.dll = "recon";
    fault.stage = stage;
    fault.rc = rc;
    fault.cudaCode = cudaCode;
    fault.cudaName = cudaName;
    fault.site = site;
    fault.role = role;
    fault.dropped = dropped;
    fault.utcMs = notedUtcMs;
    GpuDeviceLossBreaker::onFault(fault);
}

// Declared after BreakerScope, so it is torn down first: the seamed create and the sink go before the breaker is reset.
struct ProbeLossScope
{
    llrpGpuStageTelemetrySink_t previousSink = nullptr;
    ProbeLossScope()
    {
        previousSink = llrpGetGpuStageTelemetrySinkForTesting();
        llrpNoteReleasedCudaErrorForTesting(-1, 0);
        llrpSetGpuStageTelemetrySink(&forwardTheNoteToTheBreaker);
        g_createdNames.clear();
        g_createNotesCode = 700;   // cudaErrorIllegalAddress, a device loss, noted by the probe's create
        llrpSetGpuReconCreateForTesting(createThatNotesACodeAndFails);
    }
    ~ProbeLossScope()
    {
        llrpResetGpuExportBackendForTesting();
        llrpSetGpuReconCreateForTesting(nullptr);
        llrpSetGpuStageTelemetrySink(previousSink);
        llrpNoteReleasedCudaErrorForTesting(-1, 0);
        g_createdNames.clear();
        g_createNotesCode = 0;
    }
};

// r19 (sol r18 B1): the key a startup-probe loss books, one no build before r19 wrote.
std::string startupLossKey()
{
    return GpuDeviceLossBreakerCore::kStartupLossKey;
}

std::string clipLossKey(int width, int height, int bitsPerPixel, bool compressed)
{
    return GpuDeviceLossBreakerCore::profileKey(kStoredRenderer, "610.74", width, height, bitsPerPixel, compressed);
}

// A fresh store (no safe start) holding one earlier loss per key, each a minute before the pinned handler clock.
void seedEarlierLosses(const std::vector<std::string> &keys)
{
    namespace core = GpuDeviceLossBreakerCore;
    QStringList rows;
    for (const std::string &key : keys)
    {
        core::Loss earlier;
        earlier.utcMs = kPinnedClockMs - 60000;
        earlier.key = key;
        rows << QString::fromStdString(core::serialize(earlier));
    }
    const std::unique_ptr<QSettings> s = automation_settings::openAppSettings();
    for (const char *k : core::kSafeStartKeys) s->remove(QString::fromLatin1(k));
    s->setValue(QString::fromLatin1(core::kKeyRecentLosses), rows);
    s->sync();
}

std::vector<std::string> storedLossKeys()
{
    std::vector<std::string> keys;
    for (const QString &row : storedRecentLosses())
    {
        GpuDeviceLossBreakerCore::Loss loss;
        if (GpuDeviceLossBreakerCore::parse(row.toStdString(), &loss)) keys.push_back(loss.key);
        else keys.push_back("<unparsed>");
    }
    return keys;
}

int countOf(const std::vector<std::string> &keys, const std::string &key)
{
    int n = 0;
    for (const std::string &k : keys) n += k == key ? 1 : 0;
    return n;
}

std::string storedSafeStartClipProfile()
{
    const std::unique_ptr<QSettings> s = automation_settings::openAppSettings();
    return s->value(QString::fromLatin1(GpuDeviceLossBreakerCore::kKeySafeStartClipProfile)).toString().toStdString();
}

// A recon:run loss noted on a render worker (no probe mark): onFault runs there, and the queued handler later on this thread.
void loseTheDeviceOnARenderWorker()
{
    std::thread worker([]() {
        GpuFieldTelemetry::CudaFault loss;
        loss.dll = "recon";
        loss.stage = "recon:run";
        loss.rc = -1;
        loss.cudaCode = 719;
        loss.cudaName = "cudaErrorLaunchFailure";
        loss.site = "render worker test";
        GpuDeviceLossBreaker::onFault(loss);
    });
    worker.join();
}
} // namespace

TEST(PlaybackBackendApply, AProbeLossWithAClipOpenBooksTheStartupKeyNotTheClip)
{
    Scope scope;
    BreakerScope breaker;
    ProbeLossScope probeLoss;
    playback_backend::writeSetting(playback_backend::Backend::Cpu);
    breaker.newProcess({}, Card{kStoredRenderer, "610.74"});
    pinTheHandlerClock();
    seedEarlierLosses({clipLossKey(1920, 1080, 14, true)});
    playback_backend::applyAtStartup(false, false);   // CPU: nothing probed at the start
    breaker.glSurface = true;
    GpuDeviceLossBreaker::noteClipOpened(1920, 1080, 14, true);
    playback_backend::profilingPresetChanged(true);   // the probe runs now, with the clip open, and loses the device
    ASSERT_EQ(std::string("[cuda]"), createdNames());
    ASSERT_TRUE(GpuDeviceLossBreaker::sessionLost());
    QCoreApplication::processEvents();
    playback_backend::profilingPresetChanged(false);
    ASSERT_EQ(std::string(), storedSafeStartClipProfile());
    ASSERT_FALSE(storedSafeStart());
    const std::vector<std::string> keys = storedLossKeys();
    ASSERT_EQ(2, (int)keys.size());
    ASSERT_EQ(startupLossKey(), keys.back());
    ASSERT_EQ(1, countOf(keys, clipLossKey(1920, 1080, 14, true)));
}

// PLAYBACK-BACKEND-STARTUP-LOSS-CLIP-KEY-1 r19 (sol r18 B1): one stored row, then the probe's own create loses the device
// (recon:probe_create 719) at the handler's clock 1760000000000, with clip 1920x1080x14u open on RTX 3060 / 610.74. Returns what
// the session and the store show after the queued handler ran.
namespace
{
// r19 (adversary ea70fe00:A4, 70a02243:A2): the row count, then each stored row as <length>:<row>, so no other split of the same
// text (one row holding two joined, or a row boundary moved) reads the same.
std::string lengthPrefixedRows(const QStringList &rows)
{
    std::string out = std::to_string(rows.size());
    for (const QString &row : rows) out += " " + std::to_string(row.toStdString().size()) + ":" + row.toStdString();
    return out;
}

std::string aProbeLossOverOneStoredRow(const QString &storedRow)
{
    namespace core = GpuDeviceLossBreakerCore;
    Scope scope;
    BreakerScope breaker;
    ProbeLossScope probeLoss;
    g_createNotesCode = 719;   // cudaErrorLaunchFailure, noted by the probe's own create
    playback_backend::writeSetting(playback_backend::Backend::Cpu);
    breaker.newProcess({}, Card{kStoredRenderer, "610.74"});
    pinTheHandlerClock();   // 1760000000000
    {
        const std::unique_ptr<QSettings> s = automation_settings::openAppSettings();
        for (const char *k : core::kSafeStartKeys) s->remove(QString::fromLatin1(k));
        s->setValue(QString::fromLatin1(core::kKeyRecentLosses), QStringList{storedRow});
        s->sync();
    }
    playback_backend::applyAtStartup(false, false);   // CPU: nothing probed at the start
    breaker.glSurface = true;
    GpuDeviceLossBreaker::noteClipOpened(1920, 1080, 14, false);
    playback_backend::profilingPresetChanged(true);   // the probe runs now and its create loses the device
    const bool lost = GpuDeviceLossBreaker::sessionLost();
    const int suppressed = llrpGpuCudaSuppressed();
    QCoreApplication::processEvents();
    playback_backend::profilingPresetChanged(false);
    return "names=" + createdNames() + " lost=" + std::to_string(lost ? 1 : 0) + " suppressed=" + std::to_string(suppressed)
        + " safe start=" + std::to_string(storedSafeStart() ? 1 : 0)
        + " rows=" + lengthPrefixedRows(storedRecentLosses())
        + " notice=" + (breaker.notices.isEmpty() ? std::string("<none>") : breaker.notices.last().toStdString());
}
} // namespace

// r19 (sol r18 B1), literally first: a build before r19 handled an ordinary loss whose capture read no GL identity and no clip
// (recon:run 719 with the application present, GL and clip blank) and stored 1759999940000|unknown;unknown;unknown, the key it
// also stored a startup-probe loss on. After the upgrade the probe loss suppresses CUDA for the session, but that legacy row is
// no proof of an earlier startup-probe loss: no safe start, the session notice, the legacy row kept as it was, and the probe
// loss stored on "startup/unknown;unknown;unknown", a key no build before r19 wrote (nor any profile key: a sanitized part
// holds no '/'). 90c79ac1 counted the legacy row as a second startup loss and set safe start. Swept across the window: the
// stored row 1 ms, 60 s (sol's input), kWindowMs - 1, kWindowMs and kWindowMs + 1 before the clock; a row past the window is
// pruned. The control: a startup row as r19 stores it still counts within the window, and not past it.
TEST(PlaybackBackendApply, ALegacyUnknownKeyRowIsNoPriorStartupLossAfterAnUpgrade)
{
    namespace core = GpuDeviceLossBreakerCore;
    const std::string session = core::noticeText(core::kNoticeSession, core::cudaNameForCode(719));
    const std::string flagSet = core::noticeText(core::kNoticeFlagSet, core::cudaNameForCode(719));
    const std::string probeRow = "1760000000000|startup/unknown;unknown;unknown";
    int points = 0;
    for (const char *storedKey : {"unknown;unknown;unknown", "startup/unknown;unknown;unknown"})
    for (const long long before : {60000LL, 1LL, core::kWindowMs - 1, core::kWindowMs, core::kWindowMs + 1})
    {
        const bool legacy = std::string(storedKey) == "unknown;unknown;unknown";
        const bool inWindow = before <= core::kWindowMs;
        const std::string row = std::to_string(1760000000000LL - before) + "|" + storedKey;
        const std::string tag = std::string("stored=") + storedKey + " before=" + std::to_string(before) + " ";
        const bool repeat = !legacy && inWindow;
        QStringList wantRows;
        if (inWindow) wantRows << QString::fromStdString(row);
        wantRows << QString::fromStdString(probeRow);
        const std::string want = "names=[cuda] lost=1 suppressed=1 safe start=" + std::string(repeat ? "1" : "0")
            + " rows=" + lengthPrefixedRows(wantRows) + " notice=" + (repeat ? flagSet : session);
        ASSERT_EQ(tag + want, tag + aProbeLossOverOneStoredRow(QString::fromStdString(row)));
        ++points;
    }
    ASSERT_EQ(10, points);
}

TEST(PlaybackBackendApply, AClipOpenedBetweenAFaultAndItsHandlingNeverTakesTheLoss)
{
    Scope scope;
    BreakerScope breaker;
    breaker.newProcess({}, Card{kStoredRenderer, "610.74"});
    pinTheHandlerClock();
    seedEarlierLosses({clipLossKey(1920, 1080, 14, false)});
    breaker.glSurface = true;
    GpuDeviceLossBreaker::noteClipOpened(1920, 1080, 14, false);   // clip A
    loseTheDeviceOnARenderWorker();                                 // queued, not yet handled
    GpuDeviceLossBreaker::noteClipOpened(3840, 2160, 12, true);    // clip B, opened on the GUI thread before the handler runs
    QCoreApplication::processEvents();
    ASSERT_EQ(std::string("1920x1080x14u"), storedSafeStartClipProfile());
    ASSERT_TRUE(storedSafeStart());
    const std::vector<std::string> keys = storedLossKeys();
    ASSERT_EQ(2, (int)keys.size());
    ASSERT_EQ(clipLossKey(1920, 1080, 14, false), keys.back());
    ASSERT_EQ(0, countOf(keys, clipLossKey(3840, 2160, 12, true)));
}

TEST(PlaybackBackendApply, AGlSurfaceMadeBetweenAFaultAndItsHandlingIsNotTheFaultsIdentity)
{
    Scope scope;
    BreakerScope breaker;
    breaker.newProcess({}, Card{kStoredRenderer, "610.74"});
    pinTheHandlerClock();
    seedEarlierLosses({});
    breaker.glSurface = false;                                       // no GL surface yet
    GpuDeviceLossBreaker::noteClipOpened(1920, 1080, 14, false);   // clip A
    loseTheDeviceOnARenderWorker();
    breaker.glSurface = true;                                        // made before the handler runs
    QCoreApplication::processEvents();
    const std::vector<std::string> keys = storedLossKeys();
    ASSERT_EQ(1, (int)keys.size());
    ASSERT_EQ(GpuDeviceLossBreakerCore::profileKey("", "", 1920, 1080, 14, false), keys.back());
    ASSERT_FALSE(storedSafeStart());
}

// Every fault thread (a probe through the preset turned on mid-session, a probe at a start whose application exists, a probe
// before the application exists, a render worker) against every clip order (none, opened before the fault, opened between the
// fault and its handling, one before and another between). The store holds one earlier loss on the key the loss must book, so
// a loss booked on that key sets the safe start and any other key does not. A probe books the startup key ("unknown" clip); a
// render worker books the clip open at its fault and the GL identity then. The window rule is not an axis (the r20 sweep and
// #1075's tests own it).
TEST(PlaybackBackendApply, ALossIsBookedOnWhatWasKnownAtItsCaptureAcrossEveryOrder)
{
    enum class Fault { PresetProbe, StartProbe, StartProbeBeforeApplication, RenderWorker };
    enum class Clips { None, Before, Between, BeforeAndBetween };
    Scope scope;
    BreakerScope breaker;
    ProbeLossScope probeLoss;
    int points = 0;
    for (const Fault fault : {Fault::PresetProbe, Fault::StartProbe, Fault::StartProbeBeforeApplication, Fault::RenderWorker})
    {
        for (const Clips clips : {Clips::None, Clips::Before, Clips::Between, Clips::BeforeAndBetween})
        {
            const bool probe = fault != Fault::RenderWorker;
            const bool before = clips == Clips::Before || clips == Clips::BeforeAndBetween;
            const bool between = clips == Clips::Between || clips == Clips::BeforeAndBetween;
            const std::string tag = "fault=" + std::to_string(static_cast<int>(fault)) + " clips="
                + std::to_string(static_cast<int>(clips));
            std::string wantKey;
            std::string wantProfile;
            if (probe)
            {
                wantKey = startupLossKey();
                wantProfile = "unknown";
            }
            else if (before)
            {
                wantKey = clipLossKey(1920, 1080, 14, false);
                wantProfile = "1920x1080x14u";
            }
            else
            {
                wantKey = clipLossKey(0, 0, 0, false);
                wantProfile = "unknown";
            }

            playback_backend::writeSetting(fault == Fault::PresetProbe ? playback_backend::Backend::Cpu
                                                                       : playback_backend::Backend::Auto);
            llrpNoteReleasedCudaErrorForTesting(-1, 0);
            g_createdNames.clear();
            breaker.stop();                // the last point's handler has run; its flag must not make this start a safe one
            seedEarlierLosses({wantKey});
            breaker.newProcess({}, Card{kStoredRenderer, "610.74"});
            pinTheHandlerClock();
            breaker.glSurface = true;
            if (before) GpuDeviceLossBreaker::noteClipOpened(1920, 1080, 14, false);
            switch (fault)
            {
            case Fault::PresetProbe:
                playback_backend::applyAtStartup(false, false);   // CPU: nothing probed at the start
                playback_backend::profilingPresetChanged(true);
                break;
            case Fault::StartProbe:
                playback_backend::applyAtStartup(false, false);
                break;
            case Fault::StartProbeBeforeApplication:
                GpuDeviceLossBreaker::setApplicationAbsentForTesting(true);
                playback_backend::applyAtStartup(false, false);
                break;
            case Fault::RenderWorker:
                loseTheDeviceOnARenderWorker();
                break;
            }
            ASSERT_EQ(tag + " lost", tag + (GpuDeviceLossBreaker::sessionLost() ? " lost" : " not lost"));
            ASSERT_EQ(tag + (probe ? " [cuda]" : " "), tag + " " + createdNames());
            if (between) GpuDeviceLossBreaker::noteClipOpened(3840, 2160, 12, true);
            if (fault == Fault::StartProbeBeforeApplication)
            {
                GpuDeviceLossBreaker::setApplicationAbsentForTesting(false);   // MyApplication constructed
                GpuDeviceLossBreaker::deliverPendingSessionLoss();
            }
            QCoreApplication::processEvents();
            if (fault == Fault::PresetProbe) playback_backend::profilingPresetChanged(false);

            const std::vector<std::string> keys = storedLossKeys();
            ASSERT_EQ(tag + " rows=2", tag + " rows=" + std::to_string(keys.size()));
            ASSERT_EQ(tag + " key=" + wantKey, tag + " key=" + keys.back());
            ASSERT_EQ(tag + " set", tag + (storedSafeStart() ? " set" : " unset"));
            ASSERT_EQ(tag + " profile=" + wantProfile, tag + " profile=" + storedSafeStartClipProfile());
            ++points;
        }
    }
    ASSERT_EQ(16, points);
}

// Two probe losses within the window still set the safe start, with a clip open at the second: both are startup-key losses, and
// the flag names no clip and no GL identity (the first known one is recorded later, ASafeStartSetByStartupProbeLossesSurvives...).
TEST(PlaybackBackendApply, TwoProbeLossesStillSetSafeStartWithAClipOpen)
{
    Scope scope;
    BreakerScope breaker;
    ProbeLossScope probeLoss;
    playback_backend::writeSetting(playback_backend::Backend::Cpu);
    breaker.newProcess({}, Card{kStoredRenderer, "610.74"});
    pinTheHandlerClock();
    seedEarlierLosses({startupLossKey()});
    playback_backend::applyAtStartup(false, false);
    breaker.glSurface = true;
    GpuDeviceLossBreaker::noteClipOpened(1920, 1080, 14, true);
    playback_backend::profilingPresetChanged(true);
    ASSERT_TRUE(GpuDeviceLossBreaker::sessionLost());
    QCoreApplication::processEvents();
    playback_backend::profilingPresetChanged(false);
    ASSERT_TRUE(storedSafeStart());
    ASSERT_EQ(std::string("unknown"), storedSafeStartClipProfile());
    ASSERT_EQ(std::string(" @ "), storedIdentity());
}

// r4 (adversary 02665260:A1, bd22b3c0:A2): the startup key follows the operation that noted the loss, not the thread that
// delivers it and not a note time. A failed probe used to hand the sink every released note on its channel as one batch, an
// older clip-render note a backend replacement kept included (llrawproc take_refused). The probe's check now takes what was
// noted before it first and emits it as "recon:uncaptured"; its own refused check's codes follow as LLRP_GPU_STAGE_PROBE_CREATE,
// and only those book the startup key.
namespace
{
// The time the DLL stamped on one note (igpu_cuda_error_t.utc_ms), by its code; every other note carries none (0), as
// llrpNoteReleasedCudaErrorForTesting leaves it.
int g_timedNoteCode = 0;
double g_timedNoteUtcMs = 0.0;

void forwardTheNoteWithItsNoteTime(const char *stage, int rc, double ms, int cudaCode, const char *cudaName, const char *site,
                                   const char *role, unsigned long long dropped, double notedUtcMs)
{
    forwardTheNoteToTheBreaker(stage, rc, ms, cudaCode, cudaName, site, role, dropped,
                               cudaCode == g_timedNoteCode ? g_timedNoteUtcMs : notedUtcMs);
}

// A device loss (719) as an orphan record of `stage`, noted at noteUtcMs (0 = no note time), delivered on a fresh thread.
void deliverALossOnAThread(const char *stage, double noteUtcMs)
{
    std::thread worker([stage, noteUtcMs]() {
        GpuFieldTelemetry::CudaFault loss;
        loss.dll = "recon";
        loss.stage = stage;
        loss.cudaCode = 719;
        loss.cudaName = "cudaErrorLaunchFailure";
        loss.site = "gl_cache:unregister";
        loss.role = "orphan";
        loss.utcMs = noteUtcMs;
        GpuDeviceLossBreaker::onFault(loss);
    });
    worker.join();
}
} // namespace

// The adversary's input, literally: clip A 1920x1080x14u under an RTX 3060 on driver 610.74, with an A loss at 1759999940000. A
// successful backend replacement kept gl_cache:unregister code 719 noted at 1760000000000. A failed preset probe notes code 100
// and drains both while A stays open. The base counts two A losses and sets the flag; r3 booked the 719 on the startup key.
// bd22b3c0:A2: so did r4's clock rule for a kept note in the probe's own millisecond (1760000000000.125), and for one a clock
// step put after the probe began (now + 1000 ms). The note time is swept over all three and none decides it.
TEST(PlaybackBackendApply, AnOlderClipNoteAFailedProbeDrainsKeepsTheClipKey)
{
    const double noteTimes[] = {static_cast<double>(kPinnedClockMs), static_cast<double>(kPinnedClockMs) + 0.125,
                                static_cast<double>(QDateTime::currentMSecsSinceEpoch() + 1000)};
    for (const double noteUtcMs : noteTimes)
    {
        const std::string tag = "note=" + std::to_string(noteUtcMs);
        Scope scope;
        BreakerScope breaker;
        ProbeLossScope probeLoss;
        llrpSetGpuStageTelemetrySink(&forwardTheNoteWithItsNoteTime);
        g_timedNoteCode = 719;
        g_timedNoteUtcMs = noteUtcMs;
        g_createNotesCode = 100;   // cudaErrorNoDevice: the probe's own create fails, and it is not a device loss
        playback_backend::writeSetting(playback_backend::Backend::Cpu);
        breaker.newProcess({}, Card{kStoredRenderer, "610.74"});
        pinTheHandlerClock();
        seedEarlierLosses({clipLossKey(1920, 1080, 14, false)});   // the A loss at kPinnedClockMs - 60000 = 1759999940000
        playback_backend::applyAtStartup(false, false);              // CPU: nothing probed at the start
        breaker.glSurface = true;
        GpuDeviceLossBreaker::noteClipOpened(1920, 1080, 14, false);   // clip A, open throughout
        llrpNoteReleasedCudaErrorForTesting(0, 719);                   // kept by the backend replacement, ahead of the probe's own
        playback_backend::profilingPresetChanged(true);                // the probe's create notes 100; both reach the sink
        const bool lost = GpuDeviceLossBreaker::sessionLost();
        QCoreApplication::processEvents();
        playback_backend::profilingPresetChanged(false);
        g_timedNoteCode = 0;
        g_timedNoteUtcMs = 0.0;
        ASSERT_EQ(tag + " [cuda]", tag + " " + createdNames());
        ASSERT_TRUE(lost);
        const std::vector<std::string> keys = storedLossKeys();
        ASSERT_EQ(tag + " rows=2", tag + " rows=" + std::to_string(keys.size()));
        ASSERT_EQ(tag + " key=" + clipLossKey(1920, 1080, 14, false), tag + " key=" + keys.back());
        ASSERT_EQ(0, countOf(keys, startupLossKey()));
        ASSERT_TRUE(storedSafeStart());
        ASSERT_EQ(tag + " profile=1920x1080x14u", tag + " profile=" + storedSafeStartClipProfile());
    }
}

// bd22b3c0:A2 inverse: the probe's own create notes 719, with a note time 99 ms before any probe start (a clock stepped back
// 100 ms), at the pinned clock, or none, while one earlier startup-key loss is stored at 1759999940000 and clip A is open. The
// loss is the probe's: it books the startup key and the second startup loss sets the safe start, whatever its note time says.
TEST(PlaybackBackendApply, TheProbesOwnCodeBooksTheStartupKeyWhateverItsNoteTime)
{
    const double noteTimes[] = {static_cast<double>(kPinnedClockMs) - 99.0, static_cast<double>(kPinnedClockMs), 0.0};
    for (const double noteUtcMs : noteTimes)
    {
        const std::string tag = "note=" + std::to_string(noteUtcMs);
        Scope scope;
        BreakerScope breaker;
        ProbeLossScope probeLoss;
        llrpSetGpuStageTelemetrySink(&forwardTheNoteWithItsNoteTime);
        g_timedNoteCode = 719;
        g_timedNoteUtcMs = noteUtcMs;
        g_createNotesCode = 719;   // the probe's own create notes the loss
        playback_backend::writeSetting(playback_backend::Backend::Cpu);
        breaker.newProcess({}, Card{kStoredRenderer, "610.74"});
        pinTheHandlerClock();
        seedEarlierLosses({startupLossKey()});
        playback_backend::applyAtStartup(false, false);
        breaker.glSurface = true;
        GpuDeviceLossBreaker::noteClipOpened(1920, 1080, 14, false);
        playback_backend::profilingPresetChanged(true);
        const bool lost = GpuDeviceLossBreaker::sessionLost();
        QCoreApplication::processEvents();
        playback_backend::profilingPresetChanged(false);
        g_timedNoteCode = 0;
        g_timedNoteUtcMs = 0.0;
        ASSERT_TRUE(lost);
        const std::vector<std::string> keys = storedLossKeys();
        ASSERT_EQ(tag + " rows=2", tag + " rows=" + std::to_string(keys.size()));
        ASSERT_EQ(tag + " key=" + startupLossKey(), tag + " key=" + keys.back());
        ASSERT_EQ(tag + " set", tag + (storedSafeStart() ? " set" : " unset"));
        ASSERT_EQ(tag + " profile=unknown", tag + " profile=" + storedSafeStartClipProfile());
    }
}

// The record decides, never its note time or its thread: swept over note times from 1000 ms before the pinned clock to 1000 ms
// after it in 25 ms steps, plus 1 ms and 0.125 ms on each side of it and a note with no time, a probe's own code
// (LLRP_GPU_STAGE_PROBE_CREATE) books the startup key and an older one ("recon:uncaptured") the clip, both delivered on a
// fresh thread. Each point is a new session with clip A open and a GL surface.
TEST(PlaybackBackendApply, TheRecordNotItsNoteTimeOrThreadDecidesTheStartupKey)
{
    Scope scope;
    BreakerScope breaker;
    std::vector<double> noteTimes;
    for (long long ms = -1000; ms <= 1000; ms += 25) noteTimes.push_back(static_cast<double>(kPinnedClockMs + ms));
    for (const double d : {-1.0, 1.0, -0.125, 0.125}) noteTimes.push_back(static_cast<double>(kPinnedClockMs) + d);
    noteTimes.push_back(0.0);
    int points = 0;
    for (const bool own : {true, false})
    {
        for (const double noteUtcMs : noteTimes)
        {
            const std::string tag = std::string(own ? "own" : "older") + " note=" + std::to_string(noteUtcMs);
            breaker.stop();
            seedEarlierLosses({});
            breaker.newProcess({}, Card{kStoredRenderer, "610.74"});
            pinTheHandlerClock();
            breaker.glSurface = true;
            GpuDeviceLossBreaker::noteClipOpened(1920, 1080, 14, false);
            deliverALossOnAThread(own ? LLRP_GPU_STAGE_PROBE_CREATE : "recon:uncaptured", noteUtcMs);
            QCoreApplication::processEvents();
            const std::string want = own ? startupLossKey() : clipLossKey(1920, 1080, 14, false);
            const std::vector<std::string> keys = storedLossKeys();
            ASSERT_EQ(tag + " rows=1", tag + " rows=" + std::to_string(keys.size()));
            ASSERT_EQ(tag + " key=" + want, tag + " key=" + keys.back());
            ++points;
        }
    }
    ASSERT_EQ(2 * (int)noteTimes.size(), points);
}

// r5 (adversary faf16828:A1): the probe's own codes start at its own create, not at its check. A probe for a backend other than
// the loaded one releases that backend inside the check, before its create, and the release keeps what the old backend's destroy
// noted. r4 took the codes noted before the check first, so the replaced backend's destroy code landed in the probe's own share
// and booked the startup key. The loader now marks each channel's released notes right before the probe's create; what lies
// before the mark is older ("recon:uncaptured") and only what follows it is the probe's (LLRP_GPU_STAGE_PROBE_CREATE).
namespace
{
char g_replacedBackendSentinel;
int g_destroyNotesCode = 0;

// Backend A ("replaced-a") is created; the probe's own create (any other name) notes g_createNotesCode and fails.
void *createAThenFailTheProbe(const char *backendName)
{
    g_createdNames.push_back(backendName ? std::string(backendName) : std::string("<null>"));
    if (backendName && std::strcmp(backendName, "replaced-a") == 0) return &g_replacedBackendSentinel;
    llrpNoteReleasedCudaErrorForTesting(0, g_createNotesCode);   // what the probe's create:device_count noted
    return nullptr;
}

// As igpu_recon_destroy's GL cache reset on a backend that holds a cached GL resource: it notes gl_cache:unregister, which the
// release keeps (llrawproc keep_released) before the DLL is freed.
void destroyThatNotesAGlCacheLoss(void *)
{
    if (g_destroyNotesCode != 0) llrpNoteReleasedCudaErrorForTesting(0, g_destroyNotesCode);
}

// Declared after ProbeLossScope, so it is torn down first: the loader reset there destroys nothing through the seam.
struct DestroySeamScope
{
    DestroySeamScope() { llrpSetGpuReconDestroyForTesting(destroyThatNotesAGlCacheLoss); }
    ~DestroySeamScope()
    {
        llrpSetGpuReconDestroyForTesting(nullptr);
        g_destroyNotesCode = 0;
    }
};
} // namespace

// The adversary's input, literally: the application and a GL surface exist (RTX 3060, driver 610.74), clip A 1920x1080x14u is
// open, backend A is loaded with a cached GL resource and empty pending queues, and the probe for cuda replaces it. A's destroy
// notes 719 (gl_cache:unregister) and cuda's create fails with 100. The store holds one clip-A loss at 1759999940000 and the
// handler's clock reads 1760000000000. The 719 is A's, not the probe's: it books clip A, and the second A loss sets the flag.
TEST(PlaybackBackendApply, AReplacedBackendsDestroyCodeKeepsTheClipKeyWhenTheProbeFails)
{
    Scope scope;
    BreakerScope breaker;
    ProbeLossScope probeLoss;
    DestroySeamScope destroySeam;
    llrpSetGpuReconCreateForTesting(createAThenFailTheProbe);
    g_createNotesCode = 100;    // cudaErrorNoDevice: the probe's own create fails, and it is not a device loss
    g_destroyNotesCode = 719;   // cudaErrorLaunchFailure from A's destroy
    playback_backend::writeSetting(playback_backend::Backend::Cpu);
    breaker.newProcess({}, Card{kStoredRenderer, "610.74"});
    pinTheHandlerClock();                                        // 1760000000000
    seedEarlierLosses({clipLossKey(1920, 1080, 14, false)});    // the A loss at 1759999940000
    playback_backend::applyAtStartup(false, false);             // CPU: nothing probed at the start
    breaker.glSurface = true;
    GpuDeviceLossBreaker::noteClipOpened(1920, 1080, 14, false);   // clip A, open throughout
    double ms = 0.0;
    ASSERT_EQ(1, llrpGpuPlaybackReconProbeBackend("replaced-a", &ms));   // backend A, loaded
    ASSERT_FALSE(GpuDeviceLossBreaker::sessionLost());
    playback_backend::profilingPresetChanged(true);   // the probe for cuda replaces A (A's destroy notes 719), then fails (100)
    const bool lost = GpuDeviceLossBreaker::sessionLost();
    QCoreApplication::processEvents();
    playback_backend::profilingPresetChanged(false);
    ASSERT_EQ(std::string("[replaced-a][cuda]"), createdNames());
    ASSERT_TRUE(lost);
    const std::vector<std::string> keys = storedLossKeys();
    ASSERT_EQ(2, (int)keys.size());
    ASSERT_EQ(clipLossKey(1920, 1080, 14, false), keys.back());
    ASSERT_EQ(0, countOf(keys, startupLossKey()));
    ASSERT_TRUE(storedSafeStart());
    ASSERT_EQ(std::string("1920x1080x14u"), storedSafeStartClipProfile());
}

// The inverse on the same replacement: A's destroy notes nothing and the probe's own create notes the 719. It is the probe's:
// it books the startup key, and with one earlier startup-key loss stored the second sets the flag (no clip named).
TEST(PlaybackBackendApply, AProbesOwnCodeAfterAReplacementStillBooksTheStartupKey)
{
    Scope scope;
    BreakerScope breaker;
    ProbeLossScope probeLoss;
    DestroySeamScope destroySeam;
    llrpSetGpuReconCreateForTesting(createAThenFailTheProbe);
    g_createNotesCode = 719;
    g_destroyNotesCode = 0;
    playback_backend::writeSetting(playback_backend::Backend::Cpu);
    breaker.newProcess({}, Card{kStoredRenderer, "610.74"});
    pinTheHandlerClock();
    seedEarlierLosses({startupLossKey()});
    playback_backend::applyAtStartup(false, false);
    breaker.glSurface = true;
    GpuDeviceLossBreaker::noteClipOpened(1920, 1080, 14, false);
    double ms = 0.0;
    ASSERT_EQ(1, llrpGpuPlaybackReconProbeBackend("replaced-a", &ms));
    playback_backend::profilingPresetChanged(true);
    const bool lost = GpuDeviceLossBreaker::sessionLost();
    QCoreApplication::processEvents();
    playback_backend::profilingPresetChanged(false);
    ASSERT_EQ(std::string("[replaced-a][cuda]"), createdNames());
    ASSERT_TRUE(lost);
    const std::vector<std::string> keys = storedLossKeys();
    ASSERT_EQ(2, (int)keys.size());
    ASSERT_EQ(startupLossKey(), keys.back());
    ASSERT_TRUE(storedSafeStart());
    ASSERT_EQ(std::string("unknown"), storedSafeStartClipProfile());
}

// r5 (adversary faf16828:A2, siblings llrawproc.c drain :3211 and :3216): the probe's check adds no DLL drain call of its own.
// r4's pre-take drained both channels of the loaded backend on the probe path with no read of the probe's deadline, so a fresh
// blocking DLL call could start after it. The only drain left on that path is the release's (keep_released, base behaviour).
// The in-process fake resolves both drain exports; one code is pending on each channel and a sink is installed. A probe through
// the guarded check leaves both pending and hands the sink nothing; the teardown drain takes them, as session end does.
TEST(PlaybackBackendApply, TheProbesCheckMakesNoDrainCallOfItsOwn)
{
    Scope scope;
    const llrpGpuStageTelemetrySink_t previousSink = llrpGetGpuStageTelemetrySinkForTesting();
    g_sinkCodes.clear();
    llrpSetGpuStageTelemetrySink(&recordingSink);
    llrpInstallFakeGpuPlaybackReconBackendForTesting(1);
    llrpFakeGpuBackendNoteCudaErrorForTesting(0, 2, "cudaErrorMemoryAllocation", "test:render");
    llrpFakeGpuBackendNoteCudaErrorForTesting(1, 2, "cudaErrorMemoryAllocation", "test:preupload");
    double ms = 0.0;
    const int available = llrpGpuPlaybackReconProbeBackend("cuda", &ms);
    const long renderPending = llrpFakeGpuBackendCudaErrorsPendingForTesting(0, nullptr);
    const long preuploadPending = llrpFakeGpuBackendCudaErrorsPendingForTesting(1, nullptr);
    const std::vector<int> deliveredByTheProbe = g_sinkCodes;
    const int teardownEmitted = llrpGpuPlaybackReconDrainCudaErrorsAtTeardown(1000);
    llrpInstallFakeGpuPlaybackReconBackendForTesting(0);
    llrpSetGpuStageTelemetrySink(previousSink);
    g_sinkCodes.clear();
    ASSERT_EQ(1, available);
    ASSERT_EQ(1, renderPending);
    ASSERT_EQ(1, preuploadPending);
    ASSERT_TRUE(deliveredByTheProbe.empty());
    ASSERT_EQ(2, teardownEmitted);
}

// r5 pass 1 (adversary c32d2535:A1, A2, A3): the split at the probe's mark loses nothing, keeps every drop, and counts the
// DLL's notes pending before the create as older. Each test drives the probe's guarded check directly with a recording sink.
namespace
{
struct StageRecord
{
    std::string stage;
    int code;
    unsigned long long dropped;
};
std::vector<StageRecord> g_stageRecords;

void recordingStageSink(const char *stage, int, double, int cudaCode, const char *, const char *, const char *,
                        unsigned long long dropped, double)
{
    g_stageRecords.push_back(StageRecord{stage ? std::string(stage) : std::string("<null>"), cudaCode, dropped});
}

std::string stageRecords()
{
    std::string out;
    for (const StageRecord &r : g_stageRecords)
        out += "[" + r.stage + " " + std::to_string(r.code) + " dropped=" + std::to_string(r.dropped) + "]";
    return out;
}

int g_dllCreateNotesCode = 0;
unsigned long long g_createDrops = 0;
// r14 (adversary 09272715:A1): the site the DLL's create notes g_dllCreateNotesCode at. A DLL built before r11 notes its
// create failures at the stringized call ("stream_rc", "cudaSetDevice(dev)", ...), not at a "create:" site.
const char *g_dllCreateNotesSite = "create:device_count";

// The probe's create fails. It notes g_dllCreateNotesCode in the DLL's own ring (the fake's, wired by
// llrpSetGpuReconCreateForTestingFakeErrors) at g_dllCreateNotesSite, or g_createNotesCode straight into the released
// notes, or reports g_createDrops lost notes; each only when non-zero.
void *createThatNotesInTheDllAndFails(const char *backendName)
{
    g_createdNames.push_back(backendName ? std::string(backendName) : std::string("<null>"));
    if (g_dllCreateNotesCode != 0)
        llrpFakeGpuBackendNoteCudaErrorForTesting(0, g_dllCreateNotesCode, "cudaErrorFromCreate", g_dllCreateNotesSite);
    if (g_createNotesCode != 0) llrpNoteReleasedCudaErrorForTesting(0, g_createNotesCode);
    if (g_createDrops != 0) llrpNoteReleasedCudaDropsForTesting(0, g_createDrops);
    return nullptr;
}

// Declared after Scope, so it is torn down first.
struct SplitScope
{
    llrpGpuStageTelemetrySink_t previousSink = nullptr;
    SplitScope()
    {
        previousSink = llrpGetGpuStageTelemetrySinkForTesting();
        llrpInstallFakeGpuPlaybackReconBackendForTesting(0);   // an empty fake ring, and no backend loaded
        llrpNoteReleasedCudaErrorForTesting(-1, 0);
        llrpSetGpuDeviceLossClassifier(&GpuDeviceLossBreaker::classifyDeviceLossCodeForBackend);
        llrpSetGpuStageTelemetrySink(&recordingStageSink);
        g_stageRecords.clear();
        g_createdNames.clear();
        g_createNotesCode = 0;
        g_dllCreateNotesCode = 0;
        g_dllCreateNotesSite = "create:device_count";
        g_createDrops = 0;
        llrpSetGpuReconCreateForTesting(createThatNotesInTheDllAndFails);
    }
    ~SplitScope()
    {
        llrpResetGpuExportBackendForTesting();
        llrpSetGpuReconCreateForTesting(nullptr);
        llrpSetGpuReconCreateForTestingFakeErrors(0);
        llrpSetGpuStageTelemetrySink(previousSink);
        llrpSetGpuDeviceLossClassifier(nullptr);
        llrpNoteReleasedCudaErrorForTesting(-1, 0);
        llrpInstallFakeGpuPlaybackReconBackendForTesting(0);
        llrpSetGpuCudaSuppressed(0);
        g_stageRecords.clear();
        g_createdNames.clear();
        g_createNotesCode = 0;
        g_dllCreateNotesCode = 0;
        g_dllCreateNotesSite = "create:device_count";
        g_createDrops = 0;
    }
};
} // namespace

// c32d2535:A1, 69460492:A3: the split keeps one buffer per channel and an index, so it allocates nothing: the probe's own 719
// is scanned before the unlock (CUDA suppressed) and delivered after it as the probe's, with no older note beside it.
TEST(PlaybackBackendApply, AProbeSplitLosesNothingAndKeepsTheProbesOwnStage)
{
    Scope scope;
    SplitScope split;
    g_createNotesCode = 719;
    double ms = 0.0;
    const int available = llrpGpuPlaybackReconProbeBackend("cuda", &ms);
    const int suppressed = llrpGpuCudaSuppressed();
    const std::string records = stageRecords();
    ASSERT_EQ(0, available);
    ASSERT_EQ(std::string("[cuda]"), createdNames());
    ASSERT_EQ(1, suppressed);
    ASSERT_EQ(std::string("[" LLRP_GPU_STAGE_PROBE_CREATE " 719 dropped=0]"), records);
}

// 69460492:A1: the DLL's render ring is full (eight code-2 notes) at the probe's create, which notes 719: the ring evicts its
// oldest note to make room. The release's drain returns seven old notes and the 719 with one drop. The drop bounds the
// eviction, so the seven survivors are older and the 719 stays the probe's; the drop rides on the channel's first note.
TEST(PlaybackBackendApply, ARingEvictionDuringTheProbesCreateKeepsTheProbesOwnCode)
{
    Scope scope;
    SplitScope split;
    llrpSetGpuReconCreateForTestingFakeErrors(1);
    for (int i = 0; i < 8; ++i) llrpFakeGpuBackendNoteCudaErrorForTesting(0, 2, "cudaErrorMemoryAllocation", "render:old");
    g_dllCreateNotesCode = 719;
    double ms = 0.0;
    const int available = llrpGpuPlaybackReconProbeBackend("cuda", &ms);
    std::string want = "[recon:uncaptured 2 dropped=1]";
    for (int i = 0; i < 6; ++i) want += "[recon:uncaptured 2 dropped=0]";
    want += "[" LLRP_GPU_STAGE_PROBE_CREATE " 719 dropped=0]";
    ASSERT_EQ(0, available);
    ASSERT_EQ(want, stageRecords());
}

// 69460492:A2: a DLL with the drain and take exports but no note count at the mark cannot show which of its notes the create
// made: its 719 kept from before the create and the create's own 100 both go out as older, never the 719 on the startup key.
// The base emitted both as ordinary orphans too. r6 (11788aac:A1): the split reads each note's sequence number against the
// one the mark read, so the DLL this stands for gives the mark no note count (fake mode 3: r7, no sequence word, as every
// DLL built before r7). r11 (sol r10 B2 sibling): "older" there meant "recon:uncaptured", which charges the open clip, so the
// create's own 100 (or a 719) was charged to a clip it never touched. Neither is proven anyone's: both go out unattributed.
TEST(PlaybackBackendApply, ADllWithNoNoteCountAtTheMarkBooksNoNoteAsTheProbes)
{
    Scope scope;
    SplitScope split;
    llrpSetGpuReconCreateForTestingFakeErrors(3);
    llrpFakeGpuBackendNoteCudaErrorForTesting(0, 719, "cudaErrorLaunchFailure", "gl_cache:unregister");
    g_dllCreateNotesCode = 100;
    double ms = 0.0;
    const int available = llrpGpuPlaybackReconProbeBackend("cuda", &ms);
    ASSERT_EQ(0, available);
    ASSERT_EQ(1, llrpGpuCudaSuppressed());
    ASSERT_EQ(std::string("[recon:probe_unattributed 719 dropped=0][recon:probe_unattributed 100 dropped=0]"), stageRecords());
}

// A2: an older render note (code 2, no drops) is kept before the probe; the probe's create keeps no note but reports one lost
// note. The drop rides on the channel's first emitted note, as the base reported it, never lost with an empty share. The
// mirror (the older share holds only drops, the probe's own a note) carries them on the probe's note.
TEST(PlaybackBackendApply, AProbeSplitKeepsEveryDropOnTheChannelsFirstNote)
{
    for (const bool olderHasTheNote : {true, false})
    {
        Scope scope;
        SplitScope split;
        if (olderHasTheNote)
        {
            llrpNoteReleasedCudaErrorForTesting(0, 2);   // kept before the probe: cudaErrorMemoryAllocation, not a loss
            g_createDrops = 1;
        }
        else
        {
            llrpNoteReleasedCudaDropsForTesting(0, 1);   // kept before the probe: one lost note
            g_createNotesCode = 2;
        }
        double ms = 0.0;
        const int available = llrpGpuPlaybackReconProbeBackend("cuda", &ms);
        ASSERT_EQ(0, available);
        ASSERT_EQ(std::string(olderHasTheNote ? "[recon:uncaptured 2 dropped=1]" : "[" LLRP_GPU_STAGE_PROBE_CREATE " 2 dropped=1]"),
                  stageRecords());
    }
}

// A3: a freshly loaded DLL already holds a 719 on its render channel before the probe's create (its pending word reads 1);
// the create fails and notes nothing. The release drains that 719 after the mark, but it is older than the create: it goes
// out as "recon:uncaptured", never as the probe's own. The control: the create itself notes the 719 in the DLL's ring, and
// that one is the probe's.
TEST(PlaybackBackendApply, ADllNotePendingBeforeTheProbesCreateIsNotTheProbes)
{
    for (const bool pendingBeforeCreate : {true, false})
    {
        Scope scope;
        SplitScope split;
        llrpSetGpuReconCreateForTestingFakeErrors(1);
        if (pendingBeforeCreate)
            llrpFakeGpuBackendNoteCudaErrorForTesting(0, 719, "cudaErrorLaunchFailure", "bootstrap:probe");
        else
            g_dllCreateNotesCode = 719;
        double ms = 0.0;
        const int available = llrpGpuPlaybackReconProbeBackend("cuda", &ms);
        const std::string records = stageRecords();
        const long leftInTheRing = llrpFakeGpuBackendCudaErrorsPendingForTesting(0, nullptr);
        ASSERT_EQ(0, available);
        ASSERT_EQ(1, llrpGpuCudaSuppressed());
        ASSERT_EQ(0, leftInTheRing);   // the release drained the DLL's ring
        ASSERT_EQ(std::string(pendingBeforeCreate ? "[recon:uncaptured 719 dropped=0]"
                                                  : "[" LLRP_GPU_STAGE_PROBE_CREATE " 719 dropped=0]"),
                  records);
    }
}

// r6 (adversary 11788aac:A1): the split no longer counts the older notes from the pending word less the drops. Every note the
// DLL queues carries its sequence number, and the mark reads the newest one (r7: the DLL's sequence word), so a note is the
// probe's exactly when its number is past the mark's, whatever the ring evicted or had already dropped.
namespace
{
int g_dllCreateOwnNotes = 0;   // how many code-3 notes the probe's create queues in the DLL's render ring

void *createThatQueuesItsOwnNotesAndFails(const char *backendName)
{
    g_createdNames.push_back(backendName ? std::string(backendName) : std::string("<null>"));
    for (int i = 0; i < g_dllCreateOwnNotes; ++i)
        llrpFakeGpuBackendNoteCudaErrorForTesting(0, 3, "cudaErrorInitializationError", "create:own");
    return nullptr;
}

// Declared after SplitScope, so it is torn down first.
struct OwnNotesScope
{
    OwnNotesScope()
    {
        g_dllCreateOwnNotes = 0;
        llrpSetGpuReconCreateForTesting(createThatQueuesItsOwnNotesAndFails);
    }
    ~OwnNotesScope() { g_dllCreateOwnNotes = 0; }
};
} // namespace

// The adversary's input on the split: eight code-2 render notes and then a 719 are queued before the mark, so the ring holds
// seven 2s and the 719 (pending 8) with one drop not yet reported. The create queues its 100 and fails. The drain returns six
// 2s, the 719 and the 100 with two drops. r5 read 8 - 2 = 6 older notes and sent the 719 out as the probe's; it is older.
TEST(PlaybackBackendApply, AnOlderNoteInARingThatHadAlreadyDroppedIsNotTheProbes)
{
    Scope scope;
    SplitScope split;
    llrpSetGpuReconCreateForTestingFakeErrors(1);
    for (int i = 0; i < 8; ++i) llrpFakeGpuBackendNoteCudaErrorForTesting(0, 2, "cudaErrorMemoryAllocation", "render:old");
    llrpFakeGpuBackendNoteCudaErrorForTesting(0, 719, "cudaErrorLaunchFailure", "render:old");
    unsigned long long droppedBefore = 0;
    const long pendingBefore = llrpFakeGpuBackendCudaErrorsPendingForTesting(0, &droppedBefore);
    g_dllCreateNotesCode = 100;
    double ms = 0.0;
    const int available = llrpGpuPlaybackReconProbeBackend("cuda", &ms);
    std::string want = "[recon:uncaptured 2 dropped=2]";
    for (int i = 0; i < 5; ++i) want += "[recon:uncaptured 2 dropped=0]";
    want += "[recon:uncaptured 719 dropped=0][" LLRP_GPU_STAGE_PROBE_CREATE " 100 dropped=0]";
    ASSERT_EQ(8, (int)pendingBefore);
    ASSERT_EQ(1, (int)droppedBefore);
    ASSERT_EQ(0, available);
    ASSERT_EQ(want, stageRecords());
}

// The same input through the breaker, literally: clip 1920x1080x14u is open, the store holds one startup-key loss at
// 1759999940000 and the handler's clock reads 1760000000000. The 719 is older than the probe: it books the clip, so it never
// meets the startup-key loss and sets no safe start. r5 booked it on the startup key and set the flag.
TEST(PlaybackBackendApply, AnOlderLossInARingThatHadAlreadyDroppedBooksTheClipKey)
{
    Scope scope;
    BreakerScope breaker;
    ProbeLossScope probeLoss;
    llrpInstallFakeGpuPlaybackReconBackendForTesting(0);   // an empty fake ring, and no backend loaded
    llrpSetGpuReconCreateForTestingFakeErrors(1);
    playback_backend::writeSetting(playback_backend::Backend::Cpu);
    breaker.newProcess({}, Card{kStoredRenderer, "610.74"});
    pinTheHandlerClock();                                        // 1760000000000
    seedEarlierLosses({startupLossKey()});                       // startup/unknown;unknown;unknown at 1759999940000
    playback_backend::applyAtStartup(false, false);             // CPU: nothing probed at the start
    breaker.glSurface = true;
    GpuDeviceLossBreaker::noteClipOpened(1920, 1080, 14, false);
    for (int i = 0; i < 8; ++i) llrpFakeGpuBackendNoteCudaErrorForTesting(0, 2, "cudaErrorMemoryAllocation", "render:old");
    llrpFakeGpuBackendNoteCudaErrorForTesting(0, 719, "cudaErrorLaunchFailure", "render:old");
    g_createNotesCode = 0;
    llrpSetGpuReconCreateForTesting(createThatNotesInTheDllAndFails);
    g_dllCreateNotesCode = 100;                                  // the probe's own create queues 100 and fails
    playback_backend::profilingPresetChanged(true);
    const bool lost = GpuDeviceLossBreaker::sessionLost();
    QCoreApplication::processEvents();
    playback_backend::profilingPresetChanged(false);
    llrpSetGpuReconCreateForTestingFakeErrors(0);
    g_dllCreateNotesCode = 0;
    ASSERT_EQ(std::string("[cuda]"), createdNames());
    ASSERT_TRUE(lost);
    const std::vector<std::string> keys = storedLossKeys();
    ASSERT_EQ(2, (int)keys.size());
    ASSERT_EQ(clipLossKey(1920, 1080, 14, false), keys.back());
    ASSERT_EQ(1, countOf(keys, startupLossKey()));
    ASSERT_FALSE(storedSafeStart());
}

// The split against an exact oracle, over every ring state the render channel can be in: `older` code-2 notes queued before
// the mark (0..12: an empty ring up to one that already dropped four) and `own` code-3 notes the create queues (0..10: none
// up to more than the ring holds). The drain returns the newest min(8, older + own) and reports max(0, older + own - 8)
// drops; every surviving 2 goes out as "recon:uncaptured", every surviving 3 as the probe's, and the drops ride on the
// channel's first emitted note. r5 got the 32 points with older > 8 and own < 8 wrong: the ring had dropped before the mark,
// and those drops were read as evictions the create made.
TEST(PlaybackBackendApply, TheProbeSplitMatchesTheSequenceOracleOverEveryRingState)
{
    int points = 0;
    for (int older = 0; older <= 12; ++older)
    {
        for (int own = 0; own <= 10; ++own)
        {
            const std::string tag = "older=" + std::to_string(older) + " own=" + std::to_string(own) + " ";
            Scope scope;
            SplitScope split;
            OwnNotesScope ownNotes;
            llrpSetGpuReconCreateForTestingFakeErrors(1);
            for (int i = 0; i < older; ++i)
                llrpFakeGpuBackendNoteCudaErrorForTesting(0, 2, "cudaErrorMemoryAllocation", "render:old");
            g_dllCreateOwnNotes = own;
            double ms = 0.0;
            const int available = llrpGpuPlaybackReconProbeBackend("cuda", &ms);
            const int held = older + own < 8 ? older + own : 8;
            const int ownHeld = own < 8 ? own : 8;
            const unsigned long long drops = older + own > 8 ? (unsigned long long)(older + own - 8) : 0ULL;
            std::string want;
            for (int i = 0; i < held; ++i)
            {
                const bool isOwn = i >= held - ownHeld;
                want += std::string("[") + (isOwn ? LLRP_GPU_STAGE_PROBE_CREATE : "recon:uncaptured") + (isOwn ? " 3" : " 2")
                      + " dropped=" + std::to_string(i == 0 ? drops : 0ULL) + "]";
            }
            ASSERT_EQ(tag + "available=0", tag + "available=" + std::to_string(available));
            ASSERT_EQ(tag + want, tag + stageRecords());
            ++points;
        }
    }
    ASSERT_EQ(143, points);
}

// The mark's note count, not the pending word, makes the split: a DLL with take, drain and the sequence word but no
// pending word (fake mode 2, as an r4 DLL) splits the same way. Its 719 queued before the create is older and the create's
// own 100 is the probe's. Before r6 a DLL with no pending word sent both out as older.
TEST(PlaybackBackendApply, ADllWithNoPendingWordStillSplitsByTheNoteCount)
{
    Scope scope;
    SplitScope split;
    llrpSetGpuReconCreateForTestingFakeErrors(2);
    llrpFakeGpuBackendNoteCudaErrorForTesting(0, 719, "cudaErrorLaunchFailure", "gl_cache:unregister");
    g_dllCreateNotesCode = 100;
    double ms = 0.0;
    const int available = llrpGpuPlaybackReconProbeBackend("cuda", &ms);
    ASSERT_EQ(0, available);
    ASSERT_EQ(1, llrpGpuCudaSuppressed());
    ASSERT_EQ(std::string("[recon:uncaptured 719 dropped=0][" LLRP_GPU_STAGE_PROBE_CREATE " 100 dropped=0]"), stageRecords());
}

// r7 (adversary 4b0306a5:A1): the mark reads the DLL's newest note number with one atomic load of its sequence word. r6 read
// it with igpu_recon_last_cuda_error, a call the DLL serves under its error slot's mutex (untimed), made between the loader's
// last deadline read and the probe's create: a slot held by a note in progress, or a pause there, ran the probe past its
// deadline before the create, and the loader then abandoned the create. The fake counts its locked error-export calls (take,
// drain, and r6's last-error); the create records the count it finds. None is made before the create, with or without the
// pending word (modes 1 and 2), and the split still sends the older 719 out as older and the create's own 100 as the probe's.
// The control: the release after the failed create drains the DLL's ring, a locked call the count does see.
namespace
{
long g_lockedErrorCallsAtCreate = -1;

void *createThatCountsLockedErrorCallsAndFails(const char *backendName)
{
    g_lockedErrorCallsAtCreate = llrpFakeGpuBackendLockedErrorCallsForTesting(0);
    return createThatNotesInTheDllAndFails(backendName);
}
} // namespace

TEST(PlaybackBackendApply, TheProbesMarkMakesNoLockedDllCallBeforeItsCreate)
{
    for (const int mode : {1, 2, 4})   // r8 (301908d5:A2): 4, the pending words only, as an r5 or r6 DLL
    {
        const std::string tag = "mode=" + std::to_string(mode) + " ";
        Scope scope;
        SplitScope split;
        llrpSetGpuReconCreateForTestingFakeErrors(mode);
        llrpSetGpuReconCreateForTesting(createThatCountsLockedErrorCallsAndFails);
        llrpFakeGpuBackendNoteCudaErrorForTesting(0, 719, "cudaErrorLaunchFailure", "gl_cache:unregister");
        g_dllCreateNotesCode = 100;
        g_lockedErrorCallsAtCreate = -1;
        llrpFakeGpuBackendLockedErrorCallsForTesting(1);
        double ms = 0.0;
        const int available = llrpGpuPlaybackReconProbeBackend("cuda", &ms);
        const long lockedAfter = llrpFakeGpuBackendLockedErrorCallsForTesting(1);
        ASSERT_EQ(tag + "locked calls before the create=0",
                  tag + "locked calls before the create=" + std::to_string(g_lockedErrorCallsAtCreate));
        ASSERT_EQ(0, available);
        ASSERT_EQ(std::string("[cuda]"), createdNames());
        ASSERT_EQ(tag + "[recon:uncaptured 719 dropped=0][" LLRP_GPU_STAGE_PROBE_CREATE " 100 dropped=0]",
                  tag + stageRecords());
        ASSERT_TRUE(lockedAfter > 0);
    }
}

// r8 (adversary 301908d5:A2): a DLL with its pending words but no sequence word (an r5 or r6 DLL, fake mode 4). r7 gave its
// mark no note count (LLRAWPROC_GPU_PROBE_OLDER_ALL), so the probe's own 719 went out as "recon:uncaptured" and booked the
// clip key; r6 had split it exactly with a locked call before the create. The mark now reads each channel's pending count
// with one atomic load: an empty ring at the mark makes the create's 719 the probe's, and a 719 pending at the mark stays
// older while the create's own 100 is the probe's.
TEST(PlaybackBackendApply, ADllWithOnlyThePendingWordsSplitsAtThePendingCount)
{
    for (const bool pendingBeforeCreate : {false, true})
    {
        const std::string tag = pendingBeforeCreate ? "pending=1 " : "pending=0 ";
        Scope scope;
        SplitScope split;
        llrpSetGpuReconCreateForTestingFakeErrors(4);
        if (pendingBeforeCreate)
            llrpFakeGpuBackendNoteCudaErrorForTesting(0, 719, "cudaErrorLaunchFailure", "gl_cache:unregister");
        g_dllCreateNotesCode = pendingBeforeCreate ? 100 : 719;
        double ms = 0.0;
        const int available = llrpGpuPlaybackReconProbeBackend("cuda", &ms);
        ASSERT_EQ(0, available);
        ASSERT_EQ(1, llrpGpuCudaSuppressed());
        ASSERT_EQ(tag + (pendingBeforeCreate ? "[recon:uncaptured 719 dropped=0][" LLRP_GPU_STAGE_PROBE_CREATE " 100 dropped=0]"
                                             : "[" LLRP_GPU_STAGE_PROBE_CREATE " 719 dropped=0]"),
                  tag + stageRecords());
    }
}

// The adversary's input through the breaker, literally: clip 1920x1080x14u is open, the store holds one startup-key loss at
// 1759999940000, the handler's clock reads 1760000000000, the DLL's ring is empty and the probe's create notes its sole 719 in
// it (no sequence word). The 719 is the probe's own: it books the startup key, meets the earlier startup-key loss and sets the
// safe start. r7 booked it on the clip key and set none.
TEST(PlaybackBackendApply, APendingWordOnlyDllsProbeLossBooksTheStartupKey)
{
    Scope scope;
    BreakerScope breaker;
    ProbeLossScope probeLoss;
    llrpInstallFakeGpuPlaybackReconBackendForTesting(0);   // an empty fake ring, and no backend loaded
    llrpSetGpuReconCreateForTestingFakeErrors(4);
    playback_backend::writeSetting(playback_backend::Backend::Cpu);
    breaker.newProcess({}, Card{kStoredRenderer, "610.74"});
    pinTheHandlerClock();                                        // 1760000000000
    seedEarlierLosses({startupLossKey()});                       // startup/unknown;unknown;unknown at 1759999940000
    playback_backend::applyAtStartup(false, false);             // CPU: nothing probed at the start
    breaker.glSurface = true;
    GpuDeviceLossBreaker::noteClipOpened(1920, 1080, 14, false);
    g_createNotesCode = 0;
    llrpSetGpuReconCreateForTesting(createThatNotesInTheDllAndFails);
    g_dllCreateNotesCode = 719;                                  // the probe's own create queues 719 in the DLL and fails
    playback_backend::profilingPresetChanged(true);
    const bool lost = GpuDeviceLossBreaker::sessionLost();
    QCoreApplication::processEvents();
    playback_backend::profilingPresetChanged(false);
    llrpSetGpuReconCreateForTestingFakeErrors(0);
    g_dllCreateNotesCode = 0;
    ASSERT_EQ(std::string("[cuda]"), createdNames());
    ASSERT_TRUE(lost);
    const std::vector<std::string> keys = storedLossKeys();
    ASSERT_EQ(2, (int)keys.size());
    ASSERT_EQ(2, countOf(keys, startupLossKey()));
    ASSERT_TRUE(storedSafeStart());
    ASSERT_EQ(std::string("unknown"), storedSafeStartClipProfile());
}

// r14 (adversary 09272715:A1): a DLL built before r11 notes its create failures at the stringized call, because its CKN
// took no site: "cudaSetDevice(dev)", "cudaGetDeviceProperties(&prop, dev)" and "stream_rc" (and "const_rc" in one older
// version). The loader still serves such a DLL (the pending-word split exists for it), so a create loss it notes provably
// after the mark is the probe's own and books the startup key. r11 required a "create:" prefix and sent it out unattributed.
// Every create site any fork/master igpu_recon_cuda.cu ever noted (create-sites-history-1.py over all 40 versions; none is
// noted outside igpu_recon_create in any version), on each DLL shape that has a count at the mark: pending words only (fake
// mode 4), sequence word and pending words (1), sequence word only (2). A render-path call site (cudaSetDevice(b->device),
// what a render's CK notes) is another operation's: it stays unattributed on every shape.
TEST(PlaybackBackendApply, ALegacyDllsCreateSiteIsTheProbesOwnOnEveryShape)
{
    const char *const createSites[] = {"create:device_count", "create:set_device", "create:device_properties",
                                       "create:event_create", "create:stream_create", "cudaSetDevice(dev)",
                                       "cudaGetDeviceProperties(&prop, dev)", "stream_rc", "const_rc"};
    const char *const otherSites[] = {"cudaSetDevice(b->device)", "render:old", "stream_rc ", "xstream_rc",
                                      "cudaSetDevice(dev", "create"};
    int points = 0;
    for (const int mode : {4, 1, 2})
    {
        for (const bool own : {true, false})
        {
            const char *const *sites = own ? createSites : otherSites;
            const int n = own ? (int)(sizeof(createSites) / sizeof(createSites[0]))
                              : (int)(sizeof(otherSites) / sizeof(otherSites[0]));
            for (int s = 0; s < n; ++s)
            {
                const std::string tag = "mode=" + std::to_string(mode) + " site=" + sites[s] + " ";
                Scope scope;
                SplitScope split;
                llrpSetGpuReconCreateForTestingFakeErrors(mode);
                g_dllCreateNotesCode = 719;
                g_dllCreateNotesSite = sites[s];
                double ms = 0.0;
                const int available = llrpGpuPlaybackReconProbeBackend("cuda", &ms);
                ASSERT_EQ(0, available);
                ASSERT_EQ(tag + "[" + (own ? LLRP_GPU_STAGE_PROBE_CREATE : LLRP_GPU_STAGE_PROBE_UNATTRIBUTED) +
                              " 719 dropped=0]",
                          tag + stageRecords());
                ++points;
            }
        }
    }
    ASSERT_EQ(3 * (9 + 6), points);
}

// 09272715:A1 through the breaker, literally: as APendingWordOnlyDllsProbeLossBooksTheStartupKey, but the DLL is a base
// (pre-r11) build whose final stream creation fails with 719 at its "stream_rc" site. It is the probe's own loss: it books
// the startup key, meets the earlier startup-key loss at 1759999940000 and sets the safe start. r11 sent it out unattributed:
// CUDA suppressed, one stored row, and no safe start.
TEST(PlaybackBackendApply, ABaseDllsStreamCreateLossBooksTheStartupKey)
{
    Scope scope;
    BreakerScope breaker;
    ProbeLossScope probeLoss;
    llrpInstallFakeGpuPlaybackReconBackendForTesting(0);   // an empty fake ring, and no backend loaded
    llrpSetGpuReconCreateForTestingFakeErrors(4);
    playback_backend::writeSetting(playback_backend::Backend::Cpu);
    breaker.newProcess({}, Card{kStoredRenderer, "610.74"});
    pinTheHandlerClock();                                        // 1760000000000
    seedEarlierLosses({startupLossKey()});                       // startup/unknown;unknown;unknown at 1759999940000
    playback_backend::applyAtStartup(false, false);             // CPU: nothing probed at the start
    breaker.glSurface = true;
    GpuDeviceLossBreaker::noteClipOpened(1920, 1080, 14, false);
    g_createNotesCode = 0;
    llrpSetGpuReconCreateForTesting(createThatNotesInTheDllAndFails);
    g_dllCreateNotesCode = 719;                                  // the base DLL's create: stream creation fails
    g_dllCreateNotesSite = "stream_rc";
    playback_backend::profilingPresetChanged(true);
    const bool lost = GpuDeviceLossBreaker::sessionLost();
    QCoreApplication::processEvents();
    playback_backend::profilingPresetChanged(false);
    llrpSetGpuReconCreateForTestingFakeErrors(0);
    g_dllCreateNotesCode = 0;
    g_dllCreateNotesSite = "create:device_count";
    ASSERT_EQ(std::string("[cuda]"), createdNames());
    ASSERT_TRUE(lost);
    const std::vector<std::string> keys = storedLossKeys();
    ASSERT_EQ(2, (int)keys.size());
    ASSERT_EQ(2, countOf(keys, startupLossKey()));
    ASSERT_TRUE(storedSafeStart());
    ASSERT_EQ(std::string("unknown"), storedSafeStartClipProfile());
}

// The pending-count split against the exact sequence oracle, over every ring state (fake mode 4, as
// TheProbeSplitMatchesTheSequenceOracleOverEveryRingState runs mode 1): `older` code-2 notes before the mark (0..12) and
// `own` code-3 notes the create queues (0..10). On each point the split (1) never sends an older note out as the probe's,
// (2) equals the oracle exactly whenever the drain reports no drop, (3) sends out as older ("recon:uncaptured") only the
// first pending - drops survivors, which no eviction can have reached, as unattributed the rest of the first `pending`
// (their owner is unknowable: r10 sent them out as older, and a probe's own 3 among them charged the open clip, sol r10 B2),
// and as the probe's what follows, and (4) never sends a probe's own note out as older.
TEST(PlaybackBackendApply, ThePendingCountSplitNeverBooksAnOlderNoteOverEveryRingState)
{
    int points = 0;
    int exactPoints = 0;
    for (int older = 0; older <= 12; ++older)
    {
        for (int own = 0; own <= 10; ++own)
        {
            const std::string tag = "older=" + std::to_string(older) + " own=" + std::to_string(own) + " ";
            Scope scope;
            SplitScope split;
            OwnNotesScope ownNotes;
            llrpSetGpuReconCreateForTestingFakeErrors(4);
            for (int i = 0; i < older; ++i)
                llrpFakeGpuBackendNoteCudaErrorForTesting(0, 2, "cudaErrorMemoryAllocation", "render:old");
            g_dllCreateOwnNotes = own;
            double ms = 0.0;
            const int available = llrpGpuPlaybackReconProbeBackend("cuda", &ms);
            const int pendingAtMark = older < 8 ? older : 8;
            const int held = older + own < 8 ? older + own : 8;
            const int ownHeld = own < 8 ? own : 8;
            const unsigned long long drops = older + own > 8 ? (unsigned long long)(older + own - 8) : 0ULL;
            const int surelyOlder = pendingAtMark - (int)drops > 0 ? pendingAtMark - (int)drops : 0;
            const int labelledOlder = surelyOlder < held ? surelyOlder : held;
            const int blurredEnd = pendingAtMark < held ? pendingAtMark : held;
            std::string want;
            std::string oracle;
            for (int i = 0; i < held; ++i)
            {
                const bool isOwn = i >= held - ownHeld;
                const std::string dropped = " dropped=" + std::to_string(i == 0 ? drops : 0ULL) + "]";
                want += std::string("[")
                      + (i < labelledOlder ? "recon:uncaptured" : (i < blurredEnd ? "recon:probe_unattributed" : LLRP_GPU_STAGE_PROBE_CREATE))
                      + (isOwn ? " 3" : " 2") + dropped;
                oracle += std::string("[") + (isOwn ? LLRP_GPU_STAGE_PROBE_CREATE : "recon:uncaptured") + (isOwn ? " 3" : " 2")
                        + dropped;
            }
            const std::string records = stageRecords();
            ASSERT_EQ(tag + "available=0", tag + "available=" + std::to_string(available));
            int olderBookedAsTheProbes = 0;
            int ownBookedAsOlder = 0;
            for (const StageRecord &r : g_stageRecords)
            {
                if (r.code == 2 && r.stage == LLRP_GPU_STAGE_PROBE_CREATE) ++olderBookedAsTheProbes;
                if (r.code == 3 && r.stage == "recon:uncaptured") ++ownBookedAsOlder;
            }
            ASSERT_EQ(tag + "older booked as the probe's=0", tag + "older booked as the probe's=" + std::to_string(olderBookedAsTheProbes));   // (1)
            ASSERT_EQ(tag + "own booked as older=0", tag + "own booked as older=" + std::to_string(ownBookedAsOlder));   // (4)
            if (drops == 0)
            {
                ASSERT_EQ(tag + oracle, tag + records);   // (2)
                ++exactPoints;
            }
            ASSERT_EQ(tag + want, tag + records);         // (3)
            ++points;
        }
    }
    ASSERT_EQ(143, points);
    ASSERT_EQ(45, exactPoints);   // older 0..8 with own <= 8 - older: the drain reports no drop
}

// r11 (sol r10 B1; prior 4b0306a5:A2, b6832e0f:A2): a note is the probe's by its identity, never by its place after the mark.
// Another operation queues its 719 (site run:launch) after the probe's mark; then the probe's create queues its own 100 at
// create:device_count and fails. r10 sent both out as the probe's on the sequence rule (modes 1, 2) and the pending rule
// (mode 4), so the foreign 719 booked the startup key; mode 3 (no count at the mark) sent both out as older and charged the
// clip. Now the 719 goes out unattributed (proven after the mark, not proven the create's), and the 100 stays the probe's
// wherever the mark proves it after the mark.
namespace
{
void *createAfterAForeignNoteThenFail(const char *backendName)
{
    g_createdNames.push_back(backendName ? std::string(backendName) : std::string("<null>"));
    llrpFakeGpuBackendNoteCudaErrorForTesting(0, 719, "cudaErrorLaunchFailure", "run:launch");      // another operation's
    llrpFakeGpuBackendNoteCudaErrorForTesting(0, 100, "cudaErrorNoDevice", "create:device_count");  // the probe's own
    return nullptr;
}
} // namespace

TEST(PlaybackBackendApply, AForeignNoteAfterTheProbesMarkIsNeverTheProbes)
{
    for (const int mode : {1, 2, 3, 4})
    {
        const std::string tag = "mode=" + std::to_string(mode) + " ";
        Scope scope;
        SplitScope split;
        llrpSetGpuReconCreateForTestingFakeErrors(mode);
        llrpSetGpuReconCreateForTesting(createAfterAForeignNoteThenFail);
        double ms = 0.0;
        const int available = llrpGpuPlaybackReconProbeBackend("cuda", &ms);
        ASSERT_EQ(0, available);
        ASSERT_EQ(std::string("[cuda]"), createdNames());
        ASSERT_EQ(tag + (mode == 3 ? "[recon:probe_unattributed 719 dropped=0][recon:probe_unattributed 100 dropped=0]"
                                   : "[recon:probe_unattributed 719 dropped=0][" LLRP_GPU_STAGE_PROBE_CREATE " 100 dropped=0]"),
                  tag + stageRecords());
    }
}

// The sol r10 B1 repro through the breaker, literally: clip 1920x1080x14u is open on RTX 3060 / 610.74, the store holds one
// startup-key loss 60 s before the handler's clock, the mark reads the sequence word (mode 1) or a pending count of 0 (mode 4),
// another operation queues 719 after it, and the probe's create queues 100 and returns NULL. The 719 suppresses CUDA for the
// session but books no key and sets no safe start; r10 booked it on the startup key and set the flag.
namespace
{
void runAForeignLossAfterTheMarkThroughTheBreaker(int mode)
{
    const std::string tag = "mode=" + std::to_string(mode) + " ";
    Scope scope;
    BreakerScope breaker;
    ProbeLossScope probeLoss;
    llrpInstallFakeGpuPlaybackReconBackendForTesting(0);   // an empty fake ring, and no backend loaded
    llrpSetGpuReconCreateForTestingFakeErrors(mode);
    playback_backend::writeSetting(playback_backend::Backend::Cpu);
    breaker.newProcess({}, Card{kStoredRenderer, "610.74"});
    pinTheHandlerClock();                                        // 1760000000000
    seedEarlierLosses({startupLossKey()});                       // startup/unknown;unknown;unknown at 1759999940000
    playback_backend::applyAtStartup(false, false);             // CPU: nothing probed at the start
    breaker.glSurface = true;
    GpuDeviceLossBreaker::noteClipOpened(1920, 1080, 14, false);
    llrpSetGpuReconCreateForTesting(createAfterAForeignNoteThenFail);
    playback_backend::profilingPresetChanged(true);
    const bool lost = GpuDeviceLossBreaker::sessionLost();
    const int suppressed = llrpGpuCudaSuppressed();
    QCoreApplication::processEvents();
    playback_backend::profilingPresetChanged(false);
    llrpSetGpuReconCreateForTestingFakeErrors(0);
    ASSERT_EQ(std::string("[cuda]"), createdNames());
    ASSERT_TRUE(lost);
    ASSERT_EQ(tag + "suppressed=1", tag + "suppressed=" + std::to_string(suppressed));
    const std::vector<std::string> keys = storedLossKeys();
    ASSERT_EQ(tag + "keys=1", tag + "keys=" + std::to_string(keys.size()));   // the seeded loss only
    ASSERT_EQ(1, countOf(keys, startupLossKey()));
    // r19 (sol r18 H1): the exact seeded row, its time and its key. A handler that rewrote the seeded row's time and kept its key
    // and the row count passed the two checks above, on every mode (the countless mark of mode 3 included).
    ASSERT_EQ(tag + "rows=1759999940000|" + startupLossKey(),
              tag + "rows=" + storedRecentLosses().join(QStringLiteral("|")).toStdString());
    ASSERT_EQ(tag + "safe start=0", tag + "safe start=" + std::to_string(storedSafeStart() ? 1 : 0));
}
} // namespace

TEST(PlaybackBackendApply, AForeignLossAfterTheSequenceMarkSetsNoSafeStart)
{
    runAForeignLossAfterTheMarkThroughTheBreaker(1);
}

TEST(PlaybackBackendApply, AForeignLossAfterThePendingMarkSetsNoSafeStart)
{
    runAForeignLossAfterTheMarkThroughTheBreaker(4);
}

// PLAYBACK-BACKEND-STARTUP-LOSS-CLIP-KEY-1 r16 (sol r14 H1, Dot H1): the same repro on a DLL with no count at the mark (fake mode
// 3). Both the foreign 719 and the probe's 100 go out unattributed (AForeignNoteAfterTheProbesMarkIsNeverTheProbes); through the
// breaker the session is suppressed, the store keeps only the seeded startup-key row, and no safe start is set.
TEST(PlaybackBackendApply, AForeignLossAfterACountlessMarkSetsNoSafeStart)
{
    runAForeignLossAfterTheMarkThroughTheBreaker(3);
}

// r11 (sol r10 B2, catalogue row): a pending-only DLL (fake mode 4) whose render ring holds eight older code-2 notes at the
// mark; the probe's failed create queues 719 and evicts one. The drain returns seven 2s and the 719 with one drop. The
// pending count (8) cannot tell whether the eighth survivor is older or the create's: r10 sent it out as older
// ("recon:uncaptured"), which charges the open clip. It goes out unattributed; the seven no eviction reached stay older.
TEST(PlaybackBackendApply, AnEvictionThatBlursThePendingSplitLeavesTheLossUnattributed)
{
    Scope scope;
    SplitScope split;
    llrpSetGpuReconCreateForTestingFakeErrors(4);
    for (int i = 0; i < 8; ++i) llrpFakeGpuBackendNoteCudaErrorForTesting(0, 2, "cudaErrorMemoryAllocation", "render:old");
    g_dllCreateNotesCode = 719;
    double ms = 0.0;
    const int available = llrpGpuPlaybackReconProbeBackend("cuda", &ms);
    std::string want = "[recon:uncaptured 2 dropped=1]";
    for (int i = 0; i < 6; ++i) want += "[recon:uncaptured 2 dropped=0]";
    want += "[recon:probe_unattributed 719 dropped=0]";
    ASSERT_EQ(0, available);
    ASSERT_EQ(1, llrpGpuCudaSuppressed());
    ASSERT_EQ(want, stageRecords());
}

// The same catalogue row through the breaker: clip 1920x1080x14u is open, the store holds one loss 60 s before the handler's
// clock on the clip key (r10 charged the 719 to the clip and set the flag) or on the startup key (r10 missed the repeat and
// booked the clip). The unattributed 719 suppresses the session, books no key and sets no safe start either way.
namespace
{
void runABlurredEvictionThroughTheBreaker(const std::string &seededKey)
{
    Scope scope;
    BreakerScope breaker;
    ProbeLossScope probeLoss;
    llrpInstallFakeGpuPlaybackReconBackendForTesting(0);
    llrpSetGpuReconCreateForTestingFakeErrors(4);
    playback_backend::writeSetting(playback_backend::Backend::Cpu);
    breaker.newProcess({}, Card{kStoredRenderer, "610.74"});
    pinTheHandlerClock();
    seedEarlierLosses({seededKey});
    playback_backend::applyAtStartup(false, false);
    breaker.glSurface = true;
    GpuDeviceLossBreaker::noteClipOpened(1920, 1080, 14, false);
    for (int i = 0; i < 8; ++i) llrpFakeGpuBackendNoteCudaErrorForTesting(0, 2, "cudaErrorMemoryAllocation", "render:old");
    g_createNotesCode = 0;
    llrpSetGpuReconCreateForTesting(createThatNotesInTheDllAndFails);
    g_dllCreateNotesCode = 719;
    playback_backend::profilingPresetChanged(true);
    const bool lost = GpuDeviceLossBreaker::sessionLost();
    QCoreApplication::processEvents();
    playback_backend::profilingPresetChanged(false);
    llrpSetGpuReconCreateForTestingFakeErrors(0);
    g_dllCreateNotesCode = 0;
    ASSERT_EQ(std::string("[cuda]"), createdNames());
    ASSERT_TRUE(lost);
    const std::vector<std::string> keys = storedLossKeys();
    ASSERT_EQ("keys=1", "keys=" + std::to_string(keys.size()));
    ASSERT_EQ(seededKey, keys.back());
    ASSERT_EQ("safe start=0", "safe start=" + std::to_string(storedSafeStart() ? 1 : 0));
}
} // namespace

TEST(PlaybackBackendApply, ABlurredEvictionChargesNoClip)
{
    runABlurredEvictionThroughTheBreaker(clipLossKey(1920, 1080, 14, false));
}

TEST(PlaybackBackendApply, ABlurredEvictionBooksNoStartupRepeat)
{
    runABlurredEvictionThroughTheBreaker(startupLossKey());
}

// r8 (adversary b6832e0f:A3): GpuDeviceLossBreaker::onFault reads the GL identity on the faulting thread at capture
// (GpuFieldTelemetry::glIdentity, through currentGlIdentity). It took the telemetry state mutex, so the capture waited behind
// whatever held it, a flush's snapshot included; a try-lock would have blanked the identity instead (b6832e0f:A9). It now
// reads a snapshot published once. The input: another thread holds the state mutex (the seam stands for the flush) while a
// reader thread reads the identity. The read completes while the lock is still held. The wait below is only the RED's bound:
// the old read could not finish until the holder let go, so it is not a timing claim.
TEST(PlaybackBackendApply, TheGlIdentityReadWaitsOnNoTelemetryLock)
{
    std::promise<void> read;
    std::future<void> readDone = read.get_future();
    std::thread reader;
    bool readWhileHeld = false;
    GpuFieldTelemetry::withStateLockHeldForTesting([&]() {
        reader = std::thread([&read]() {
            const GpuFieldTelemetry::GlIdentity id = GpuFieldTelemetry::glIdentity();
            (void)id;
            read.set_value();
        });
        readWhileHeld = readDone.wait_for(std::chrono::seconds(10)) == std::future_status::ready;
    });
    reader.join();
    ASSERT_EQ(std::string("read while the telemetry lock was held=1"),
              std::string("read while the telemetry lock was held=") + (readWhileHeld ? "1" : "0"));
}

// r8 (adversary 301908d5:A1) TIMING_SWEEP: the loader's export lookups against the probe deadline, swept over every lookup
// position with a fake clock. The DLL is a real one on the explicit-path route (kernel32.dll: it loads, and it has none of the
// recon exports, so every lookup runs and nothing is called). The loader's test hook runs just before each lookup's deadline
// read; at lookup `at` it sets this thread's probe deadline to now, so the clock is past the deadline from that read on. Each
// point: exactly `at` GetProcAddress calls were made (none after the deadline: r7's sequence lookup and every other one ran
// with no read of its own), the hook saw every lookup, the probe is refused, the module is abandoned (marked unavailable, never
// released) and the deadline is cleared again. The control (no deadline) makes all 24 lookups.
namespace
{
int g_lookupDeadlineAt = -1;
std::vector<std::string> g_lookupNames;

void passTheProbeDeadlineAtOneLookup(const char *name)
{
    if ((int)g_lookupNames.size() == g_lookupDeadlineAt)
        llrpGpuPlaybackReconSetProbeDeadlineForThisThread(llrpGpuPlaybackReconProbeClockNow(), 0);   // the deadline is now
    g_lookupNames.push_back(name ? std::string(name) : std::string("<null>"));
}

struct LookupSweepPoint
{
    int available = -1;
    long made = -1;
    int unavailable = -1;
    int releases = -1;
    std::vector<std::string> names;
};

LookupSweepPoint probeKernel32WithTheDeadlineAt(int at)
{
    Scope scope;
    llrpInstallFakeGpuPlaybackReconBackendForTesting(0);
    llrpSetGpuReconCreateForTesting(nullptr);
    const QByteArray systemRoot = qgetenv("SystemRoot");
    qputenv("MLVAPP_GPU_PLAYBACK_RECON_DLL", (systemRoot.isEmpty() ? QByteArray("C:\\Windows") : systemRoot) + "\\System32\\kernel32.dll");
    g_lookupDeadlineAt = at;
    g_lookupNames.clear();
    llrpGpuExportLookupsMadeForTesting(1);
    const int releasesBefore = llrpGpuExportBackendReleasesForTesting();
    llrpSetGpuExportLookupHookForTesting(passTheProbeDeadlineAtOneLookup);
    double ms = 0.0;
    LookupSweepPoint p;
    p.available = llrpGpuPlaybackReconProbeBackend("cuda", &ms);
    llrpSetGpuExportLookupHookForTesting(nullptr);
    llrpGpuPlaybackReconSetProbeDeadlineForThisThread(0, 0);   // this thread's deadline: none again
    p.made = llrpGpuExportLookupsMadeForTesting(1);
    p.unavailable = llrpGpuExportBackendUnavailableForTesting();
    p.releases = llrpGpuExportBackendReleasesForTesting() - releasesBefore;
    p.names = g_lookupNames;
    g_lookupDeadlineAt = -1;
    g_lookupNames.clear();
    llrpResetGpuExportBackendForTesting();
    return p;
}
} // namespace

TEST(PlaybackBackendApply, EveryLoaderLookupStartsBeforeTheDeadlineAcrossEveryLookupPosition)
{
    const LookupSweepPoint control = probeKernel32WithTheDeadlineAt(-1);
    ASSERT_EQ(0, control.available);
    ASSERT_EQ(24, (int)control.names.size());
    ASSERT_EQ(24L, control.made);
    ASSERT_EQ(std::string("igpu_recon_create"), control.names.front());
    ASSERT_EQ(std::string("igpu_recon_cuda_error_sequence_word"), control.names.back());
    int points = 0;
    for (int at = 0; at < (int)control.names.size(); ++at)
    {
        const LookupSweepPoint p = probeKernel32WithTheDeadlineAt(at);
        const std::string tag = "deadline at lookup " + std::to_string(at) + " (" + control.names[at] + ") ";
        ASSERT_EQ(tag + "lookups made=" + std::to_string(at), tag + "lookups made=" + std::to_string(p.made));
        ASSERT_EQ(tag + "lookups seen=24", tag + "lookups seen=" + std::to_string(p.names.size()));
        ASSERT_EQ(tag + "available=0 unavailable=1 releases=0",
                  tag + "available=" + std::to_string(p.available) + " unavailable=" + std::to_string(p.unavailable)
                      + " releases=" + std::to_string(p.releases));
        ++points;
    }
    ASSERT_EQ(24, points);
}

// r6 (adversary 91a3d27e:A2): a channel whose released notes hold drops and no note (one lost note kept before the probe, and
// a create that notes nothing) keeps its drops: one code-0 "recon:uncaptured" record carries them. r5's split and the base
// emitter ran their per-note loops zero times and freed the buffer, so the sink heard of no loss of any note.
TEST(PlaybackBackendApply, ADropOnlyChannelInTheProbeSplitStillReportsItsDrops)
{
    Scope scope;
    SplitScope split;
    llrpNoteReleasedCudaDropsForTesting(0, 1);
    double ms = 0.0;
    const int available = llrpGpuPlaybackReconProbeBackend("cuda", &ms);
    ASSERT_EQ(0, available);
    ASSERT_EQ(std::string("[recon:uncaptured 0 dropped=1]"), stageRecords());
}

// The base emitter's sibling (91a3d27e:A2 siblings): the teardown drain of released notes that hold only drops emits one
// code-0 record with them and counts it.
TEST(PlaybackBackendApply, ADropOnlyChannelAtTheTeardownDrainStillReportsItsDrops)
{
    Scope scope;
    const llrpGpuStageTelemetrySink_t previousSink = llrpGetGpuStageTelemetrySinkForTesting();
    llrpNoteReleasedCudaErrorForTesting(-1, 0);
    g_stageRecords.clear();
    llrpSetGpuStageTelemetrySink(&recordingStageSink);
    llrpNoteReleasedCudaDropsForTesting(0, 2);
    const int emitted = llrpGpuPlaybackReconDrainCudaErrorsAtTeardown(1000);
    const std::string records = stageRecords();
    llrpSetGpuStageTelemetrySink(previousSink);
    llrpNoteReleasedCudaErrorForTesting(-1, 0);
    g_stageRecords.clear();
    ASSERT_EQ(1, emitted);
    ASSERT_EQ(std::string("[recon:uncaptured 0 dropped=2]"), records);
}

// r5 pass 1 (adversary c32d2535:A4): the capture's GL identity and clip are a pair the process held at one instant. Clip A is
// open with no GL surface; while the render worker's capture reads the (absent) GL identity, the GUI opens clip B. The loss
// keeps no clip (unknown), never B with a GL identity B was never open under; before r5 it stored ";;3840x2160x12c".
// 69460492:A4: also when 64 opens run during the read and the last reopens A, so the clip word reads the same at both ends
// (r5 pass 1's 6-bit open count wrapped there and kept A).
// PLAYBACK-BACKEND-STARTUP-LOSS-CLIP-KEY-1 r11 (adversary pass 15 A2 on beac2610): with no GL identity, that unknown clip made the
// key "unknown;unknown;unknown", the startup key, so with one startup-key loss stored 60 s earlier the ordinary loss counted as a
// second startup-probe loss and set safe start. Such a loss now books no key: the store keeps exactly what it held (rows=0 with
// an empty history, the seeded startup row alone otherwise) and no safe start is set.
TEST(PlaybackBackendApply, AClipOpenedDuringTheCapturesGlReadLeavesTheClipUnknown)
{
    static std::atomic<int> opensDuringTheRead{0};
    for (const int opens : {1, 64})
    for (const bool seededStartup : {false, true})
    {
        const std::string tag = "opens=" + std::to_string(opens) + " seededStartup=" + std::to_string(seededStartup ? 1 : 0);
        Scope scope;
        BreakerScope breaker;
        breaker.stop();
        GpuDeviceLossBreaker::installForTesting([]() { return std::vector<Card>(); }, []() {
            const int n = opensDuringTheRead.exchange(0);
            for (int i = 1; i <= n; ++i)
            {
                if (i == n && n > 1) GpuDeviceLossBreaker::noteClipOpened(1920, 1080, 14, false);   // A again, last
                else GpuDeviceLossBreaker::noteClipOpened(3840, 2160, 12, true);                    // B
            }
            return GpuFieldTelemetry::GlIdentity();   // no GL surface when the worker reads it
        });
        pinTheHandlerClock();
        if (seededStartup) seedEarlierLosses({startupLossKey()});
        else seedEarlierLosses({});
        GpuDeviceLossBreaker::noteClipOpened(1920, 1080, 14, false);   // clip A
        opensDuringTheRead.store(opens);
        loseTheDeviceOnARenderWorker();
        opensDuringTheRead.store(0);
        QCoreApplication::processEvents();
        const std::vector<std::string> keys = storedLossKeys();
        ASSERT_TRUE(GpuDeviceLossBreaker::sessionLost());
        ASSERT_EQ(tag + " rows=" + std::to_string(seededStartup ? 1 : 0), tag + " rows=" + std::to_string(keys.size()));
        ASSERT_EQ(tag + " safe start=0", tag + " safe start=" + std::to_string(storedSafeStart() ? 1 : 0));
    }
}

// PLAYBACK-BACKEND-STARTUP-LOSS-CLIP-KEY-1 r16 (sol r14 B1, catalogue row): the application exists, no clip was ever opened (clip
// token 0, the open count steady) and no GL surface exists when an ordinary loss is captured: "recon:uncaptured" (an older note
// a probe drained, or a call's orphan) or "recon:run", code 719. The store holds one startup-key loss; RTX 3060 / 610.74 is
// published before the queued handler runs. r14 keyed that capture "unknown;unknown;unknown", the startup key, counted it as a
// repeat of the startup-probe loss and set safe start (only a capture that raced a clip open took the no-charge exit). A loss
// that is no startup-probe loss never counts as one: it suppresses the session, the store keeps exactly the seeded row, and no
// safe start is set. Swept across the window: the seeded loss 1 ms, 60 s, kWindowMs - 1, kWindowMs and kWindowMs + 1 before
// the handler's clock (r14 set safe start at the first four), on both stages.
TEST(PlaybackBackendApply, AnOrdinaryLossWithABlankSteadyCaptureNeverCountsAsAStartupRepeat)
{
    namespace core = GpuDeviceLossBreakerCore;
    Scope scope;
    BreakerScope breaker;
    int points = 0;
    for (const char *stage : {"recon:uncaptured", "recon:run"})
    for (const long long before : {1LL, 60000LL, core::kWindowMs - 1, core::kWindowMs, core::kWindowMs + 1})
    {
        const std::string tag = std::string("stage=") + stage + " before=" + std::to_string(before);
        breaker.newProcess({}, Card{kStoredRenderer, "610.74"});   // glSurface false: no GL identity at the capture
        pinTheHandlerClock();
        core::Loss seeded;
        seeded.utcMs = kPinnedClockMs - before;
        seeded.key = startupLossKey();
        const QString seededRow = QString::fromStdString(core::serialize(seeded));
        {
            const std::unique_ptr<QSettings> s = automation_settings::openAppSettings();
            for (const char *k : core::kSafeStartKeys) s->remove(QString::fromLatin1(k));
            s->setValue(QString::fromLatin1(core::kKeyRecentLosses), QStringList{seededRow});
            s->sync();
        }
        std::thread worker([stage]() {
            GpuFieldTelemetry::CudaFault loss;
            loss.dll = "recon";
            loss.stage = stage;
            loss.rc = 0;
            loss.cudaCode = 719;
            loss.cudaName = "cudaErrorLaunchFailure";
            loss.site = "run:launch";
            GpuDeviceLossBreaker::onFault(loss);
        });
        worker.join();
        const bool lost = GpuDeviceLossBreaker::sessionLost();
        const int suppressed = llrpGpuCudaSuppressed();
        breaker.glSurface = true;   // RTX 3060 / 610.74 published before the queued handler runs
        QCoreApplication::processEvents();
        const QStringList rows = storedRecentLosses();
        ASSERT_EQ(tag + " lost=1 suppressed=1",
                  tag + " lost=" + std::to_string(lost ? 1 : 0) + " suppressed=" + std::to_string(suppressed));
        ASSERT_EQ(tag + " rows=" + seededRow.toStdString(), tag + " rows=" + rows.join(QStringLiteral("|")).toStdString());
        ASSERT_EQ(tag + " safe start=0", tag + " safe start=" + std::to_string(storedSafeStart() ? 1 : 0));
        ASSERT_EQ(tag + " notice=" + core::noticeText(core::kNoticeSession, core::cudaNameForCode(719)),
                  tag + " notice=" + (breaker.notices.isEmpty() ? std::string("<none>") : breaker.notices.last().toStdString()));
        ++points;
    }
    ASSERT_EQ(10, points);
}

// r4 (adversary 02665260:A5, siblings installForTesting and installWithCardInventoryForTesting): a reset and a reinstall start a
// new simulated session. r4 removed the per-thread probe mark A5 named, so no thread carries probe state into a session: a
// render loss delivered on the thread that reset and reinstalled (through either install seam) books its clip.
TEST(PlaybackBackendApply, AResetOrAReinstallCarriesNoProbeStateIntoTheNextSession)
{
    Scope scope;
    BreakerScope breaker;
    const auto knownGl = []() {
        GpuFieldTelemetry::GlIdentity id;
        id.renderer = QString::fromLatin1(kStoredRenderer);
        id.driver = QStringLiteral("610.74");
        return id;
    };
    for (int variant = 1; variant <= 2; ++variant)
    {
        const std::string tag = "variant=" + std::to_string(variant);
        breaker.stop();
        seedEarlierLosses({});
        std::thread worker([variant, &knownGl]() {
            GpuDeviceLossBreaker::resetForTesting();
            if (variant == 2)
                GpuDeviceLossBreaker::installWithCardInventoryForTesting(
                    []() { return GpuDeviceLossBreakerCore::CardRead(); }, knownGl);
            else
                GpuDeviceLossBreaker::installForTesting([]() { return std::vector<Card>(); }, knownGl);
            pinTheHandlerClock();
            GpuDeviceLossBreaker::noteClipOpened(1920, 1080, 14, false);
            GpuFieldTelemetry::CudaFault loss;
            loss.dll = "recon";
            loss.stage = "recon:run";
            loss.rc = -1;
            loss.cudaCode = 719;
            loss.cudaName = "cudaErrorLaunchFailure";
            loss.site = "render worker test";
            GpuDeviceLossBreaker::onFault(loss);
        });
        worker.join();
        QCoreApplication::processEvents();
        const std::vector<std::string> keys = storedLossKeys();
        ASSERT_EQ(tag + " rows=1", tag + " rows=" + std::to_string(keys.size()));
        ASSERT_EQ(tag + " key=" + clipLossKey(1920, 1080, 14, false), tag + " key=" + keys.back());
    }
}

// r20 (adversary a3ad0e1d:A7): the card read keeps its completion through install(). A complete read with no NVIDIA card (the
// stored RTX 3060 replaced by another vendor's card) clears the stored flag at start; the same empty list from a read that did
// not complete keeps it.
TEST(PlaybackBackendApply, ACompleteCardReadWithNoNvidiaCardClearsTheStoredSafeStartAtStart)
{
    Scope scope;
    CudaDllScope dll(true);
    BreakerScope breaker;
    playback_backend::writeSetting(playback_backend::Backend::Auto);
    for (const bool complete : {false, true})
    {
        storeSafeStart(kStoredRenderer, "610.74");
        breaker.stop();
        int reads = 0;
        GpuDeviceLossBreaker::installWithCardInventoryForTesting(
            [complete, &reads]() {
                ++reads;
                GpuDeviceLossBreakerCore::CardRead read;
                read.complete = complete;
                return read;
            },
            []() { return GpuFieldTelemetry::GlIdentity(); });
        ASSERT_EQ(1, reads);
        ASSERT_EQ(!complete, storedSafeStart());
        ASSERT_EQ(complete ? 0 : 1, llrpGpuCudaSuppressed());
        ASSERT_EQ(!complete, GpuDeviceLossBreaker::startedSafe());
    }
}

TEST(PlaybackBackendApply, OpenGlSettingAppliesOnlyGlDisplayFlagsMakesNoCudaCallAndSurvivesPresetToggle)
{
    Scope scope;
    struct OpenGlProbeGuard
    {
        ~OpenGlProbeGuard() { playback_backend::setOpenGlProbeForTesting(nullptr); }
    } guard;

    playback_backend::writeSetting(playback_backend::Backend::OpenGl);
    setAllBackendRowsMarked();   // inherited GUI-marked CUDA rows must be stripped
    playback_backend::setOpenGlProbeForTesting([](QString *reason) {
        if (reason) reason->clear();
        return playback_backend::Probe::OpenGl::Usable;
    });
    playback_backend::applyAtStartup(false, false);

    ASSERT_EQ(0, llrpGpuExportBackendAttemptedForTesting());   // zero CUDA calls
    ASSERT_TRUE(playback_backend::sessionDecision().managed);
    ASSERT_EQ(static_cast<int>(playback_backend::Backend::OpenGl),
              static_cast<int>(playback_backend::sessionDecision().effective));
    ASSERT_QSTR_EQ(QStringLiteral("OpenGL"), labelNow());
    // Only the two OpenGL display-shader rows are set; every CUDA-only row is cleared
    ASSERT_EQ(std::string("1"), qgetenv("MLVAPP_EXPERIMENTAL_GL_WINDOW_VIEWPORT").toStdString());
    ASSERT_EQ(std::string("1"), qgetenv("MLVAPP_EXPERIMENTAL_GL_WINDOW_VIEWPORT_GUI_MANAGED").toStdString());
    ASSERT_EQ(std::string("1"), qgetenv("MLVAPP_EXPERIMENTAL_GPU_PROCESSING").toStdString());
    ASSERT_EQ(std::string("1"), qgetenv("MLVAPP_EXPERIMENTAL_GPU_PROCESSING_GUI_MANAGED").toStdString());
    ASSERT_FALSE(qEnvironmentVariableIsSet("MLVAPP_GPU_PLAYBACK_RECON"));
    ASSERT_FALSE(qEnvironmentVariableIsSet("MLVAPP_GPU_PLAYBACK_RECON_BACKEND"));
    ASSERT_FALSE(qEnvironmentVariableIsSet("MLVAPP_EXPERIMENTAL_GPU_PLAYBACK_RECON_TEXTURE_PRESENT"));
    ASSERT_FALSE(qEnvironmentVariableIsSet("MLVAPP_EXPERIMENTAL_GPU_AMAZE_DEBAYER"));
    ASSERT_FALSE(qEnvironmentVariableIsSet("MLVAPP_EXPERIMENTAL_GPU_AMAZE_TEXTURE_PRESENT"));

    // Turning Performance Profiling preset ON then OFF restores OpenGL cleanly
    playback_backend::profilingPresetChanged(true);
    playback_backend::profilingPresetChanged(false);
    ASSERT_EQ(std::string("1"), qgetenv("MLVAPP_EXPERIMENTAL_GL_WINDOW_VIEWPORT").toStdString());
    ASSERT_EQ(std::string("1"), qgetenv("MLVAPP_EXPERIMENTAL_GPU_PROCESSING").toStdString());
    ASSERT_FALSE(qEnvironmentVariableIsSet("MLVAPP_GPU_PLAYBACK_RECON"));
    ASSERT_QSTR_EQ(QStringLiteral("OpenGL"), labelNow());
}

TEST(PlaybackBackendApply, OpenGlSettingFailsClosedToCpuWhenHardwareGlUnavailableOrSuppressed)
{
    Scope scope;
    struct OpenGlProbeGuard
    {
        ~OpenGlProbeGuard() { playback_backend::setOpenGlProbeForTesting(nullptr); }
    } guard;

    playback_backend::writeSetting(playback_backend::Backend::OpenGl);
    setAllBackendRowsMarked();
    playback_backend::setOpenGlProbeForTesting([](QString *reason) {
        if (reason) *reason = QString::fromLatin1(playback_backend::kReasonNoHardwareOpenGl);
        return playback_backend::Probe::OpenGl::Unavailable;
    });
    playback_backend::applyAtStartup(false, false);
    assertBackendRows(false);
    ASSERT_EQ(0, llrpGpuExportBackendAttemptedForTesting());
    ASSERT_EQ(static_cast<int>(playback_backend::Backend::Cpu),
              static_cast<int>(playback_backend::sessionDecision().effective));
    ASSERT_TRUE(playback_backend::sessionDecision().fellBack);
    ASSERT_QSTR_EQ(QStringLiteral("CPU (OpenGL unavailable: no hardware OpenGL GPU)"), labelNow());

    // GPU safe start suppresses OpenGL too
    setAllBackendRowsMarked();
    llrpSetGpuCudaSuppressed(1);
    playback_backend::setOpenGlProbeForTesting([](QString *reason) {
        if (reason) reason->clear();
        return playback_backend::Probe::OpenGl::Usable;
    });
    playback_backend::applyAtStartup(false, false);
    assertBackendRows(false);
    ASSERT_QSTR_EQ(QStringLiteral("CPU (OpenGL unavailable: GPU safe start)"), labelNow());
}

TEST(PlaybackBackendApply, AutoSelectsOpenGlWhenCudaIsUnavailableAndHardwareOpenGlIsUsable)
{
    // Non-NVIDIA laptop/desktop: Auto + CUDA DLL absent + hardware OpenGL GPU present -> OpenGL (Auto)
    {
        Scope scope;
        playback_backend::writeSetting(playback_backend::Backend::Auto);
        setAllBackendRowsMarked();
        playback_backend::setOpenGlProbeForTesting([](QString *reason) {
            if (reason) reason->clear();
            return playback_backend::Probe::OpenGl::Usable;
        });
        playback_backend::applyAtStartup(false, false);
        ASSERT_EQ(0, llrpGpuExportBackendAttemptedForTesting());
        ASSERT_TRUE(playback_backend::sessionDecision().managed);
        ASSERT_EQ(static_cast<int>(playback_backend::Backend::OpenGl),
                  static_cast<int>(playback_backend::sessionDecision().effective));
        ASSERT_QSTR_EQ(QStringLiteral("OpenGL (Auto)"), labelNow());
        ASSERT_EQ(std::string("1"), qgetenv("MLVAPP_EXPERIMENTAL_GL_WINDOW_VIEWPORT").toStdString());
        ASSERT_EQ(std::string("1"), qgetenv("MLVAPP_EXPERIMENTAL_GPU_PROCESSING").toStdString());
        ASSERT_FALSE(qEnvironmentVariableIsSet("MLVAPP_GPU_PLAYBACK_RECON"));
        ASSERT_FALSE(qEnvironmentVariableIsSet("MLVAPP_EXPERIMENTAL_GPU_AMAZE_DEBAYER"));
        // Preset toggle ON -> OFF restores OpenGL (Auto)
        playback_backend::profilingPresetChanged(true);
        playback_backend::profilingPresetChanged(false);
        ASSERT_EQ(std::string("1"), qgetenv("MLVAPP_EXPERIMENTAL_GL_WINDOW_VIEWPORT").toStdString());
        ASSERT_EQ(std::string("1"), qgetenv("MLVAPP_EXPERIMENTAL_GPU_PROCESSING").toStdString());
        ASSERT_FALSE(qEnvironmentVariableIsSet("MLVAPP_GPU_PLAYBACK_RECON"));
        ASSERT_QSTR_EQ(QStringLiteral("OpenGL (Auto)"), labelNow());
    }
    // Zero regression on NVIDIA CUDA hosts: Auto + CUDA usable + hardware OpenGL usable -> CUDA (Auto)
    {
        Scope scope;
        CudaDllScope dll(true);
        playback_backend::writeSetting(playback_backend::Backend::Auto);
        playback_backend::setOpenGlProbeForTesting([](QString *reason) {
            if (reason) reason->clear();
            return playback_backend::Probe::OpenGl::Usable;
        });
        playback_backend::applyAtStartup(false, false);
        ASSERT_EQ(static_cast<int>(playback_backend::Backend::Cuda),
                  static_cast<int>(playback_backend::sessionDecision().effective));
        ASSERT_QSTR_EQ(QStringLiteral("CUDA (Auto)"), labelNow());
        assertBackendRows(true);
    }
}

TEST(PlaybackBackendApply, NoteOpenGlDisplayFallbackToCpuUpdatesSessionDecisionAndLabel)
{
    Scope scope;
    playback_backend::writeSetting(playback_backend::Backend::Auto);
    playback_backend::setOpenGlProbeForTesting([](QString *reason) {
        if (reason) reason->clear();
        return playback_backend::Probe::OpenGl::Usable;
    });
    playback_backend::applyAtStartup(false, false);
    ASSERT_EQ(static_cast<int>(playback_backend::Backend::OpenGl),
              static_cast<int>(playback_backend::sessionDecision().effective));
    ASSERT_QSTR_EQ(QStringLiteral("OpenGL (Auto)"), labelNow());

    playback_backend::noteOpenGlDisplayFallbackToCpu(QStringLiteral("OpenGL context unavailable"));
    ASSERT_EQ(static_cast<int>(playback_backend::Backend::Cpu),
              static_cast<int>(playback_backend::sessionDecision().effective));
    ASSERT_TRUE(playback_backend::sessionDecision().fellBack);
    ASSERT_FALSE(playback_backend::sessionDecision().applyOpenGlBackendEnv);
    ASSERT_QSTR_EQ(QStringLiteral("CPU (OpenGL: OpenGL context unavailable)"), labelNow());

    // Calling again after already fallen back to CPU is a no-op.
    playback_backend::noteOpenGlDisplayFallbackToCpu(QStringLiteral("ignored"));
    ASSERT_QSTR_EQ(QStringLiteral("CPU (OpenGL: OpenGL context unavailable)"), labelNow());
}

TEST(PlaybackBackendApply, OpenGlFallbackRecordedWhileProfilingPresetIsOnPersistsAfterPresetTurnsOff)
{
    Scope scope;
    playback_backend::writeSetting(playback_backend::Backend::Auto);
    playback_backend::setOpenGlProbeForTesting([](QString *reason) {
        if (reason) reason->clear();
        return playback_backend::Probe::OpenGl::Usable;
    });
    playback_backend::applyAtStartup(false, false);
    ASSERT_QSTR_EQ(QStringLiteral("OpenGL (Auto)"), labelNow());

    // Turn profiling preset ON mid-session, then OpenGL display fails closed while preset is active.
    playback_backend::profilingPresetChanged(true);
    playback_backend::noteOpenGlDisplayFallbackToCpu(QStringLiteral("software OpenGL renderer"));
    ASSERT_TRUE(playback_backend::sessionProbe().opengl == playback_backend::Probe::OpenGl::Unavailable);

    // Turning the profiling preset OFF must stay on CPU fallback and NEVER re-enable OpenGL.
    playback_backend::profilingPresetChanged(false);
    ASSERT_EQ(static_cast<int>(playback_backend::Backend::Cpu),
              static_cast<int>(playback_backend::sessionDecision().effective));
    ASSERT_FALSE(playback_backend::sessionDecision().applyOpenGlBackendEnv);
    ASSERT_FALSE(qEnvironmentVariableIsSet("MLVAPP_EXPERIMENTAL_GL_WINDOW_VIEWPORT"));
    ASSERT_FALSE(qEnvironmentVariableIsSet("MLVAPP_EXPERIMENTAL_GPU_PROCESSING"));
    ASSERT_QSTR_EQ(QStringLiteral("CPU (OpenGL: software OpenGL renderer)"), labelNow());

    // Re-enabling the profiling preset later (which reprobes CUDA) must preserve the earlier OpenGL failure state.
    playback_backend::profilingPresetChanged(true);
    ASSERT_TRUE(playback_backend::sessionProbe().opengl == playback_backend::Probe::OpenGl::Unavailable);
    ASSERT_QSTR_EQ(QStringLiteral("software OpenGL renderer"), playback_backend::sessionProbe().openglReason);
    playback_backend::profilingPresetChanged(false);
    ASSERT_QSTR_EQ(QStringLiteral("CPU (OpenGL: software OpenGL renderer)"), labelNow());
}
