// PLAYBACK-BACKEND-SETTING-UI-1: playback_backend::applyAtStartup and profilingPresetChanged (PlaybackBackend.cpp) through
// the real CrashForensics environment code and the real llrawproc loader: the in-process fake backend stands in for a usable
// CUDA device; without it the loader really attempts igpu_recon_cuda.dll (unavailable on the board VM and CI).
#include "../common/minitest.h"

#include "../../platform/qt/AutomationSettings.h"
#include "../../platform/qt/CrashForensics.h"
#include "../../platform/qt/GpuDeviceLossBreaker.h"
#include "../../platform/qt/GpuFieldTelemetry.h"
#include "../../platform/qt/PlaybackBackend.h"
#include "../../src/mlv/llrawproc/llrawproc.h"

#include <QByteArray>
#include <QCoreApplication>
#include <QDir>
#include <QList>
#include <QString>
#include <QUuid>

#include <string>

extern "C" int llrpInstallFakeGpuPlaybackReconBackendForTesting(int install);
extern "C" int llrpResetGpuExportBackendForTesting(void);
extern "C" int llrpGpuExportBackendAttemptedForTesting(void);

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
    return names;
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
        dir = QDir::tempPath() + QStringLiteral("/mlvapp-playback-backend-apply-") + QUuid::createUuid().toString(QUuid::WithoutBraces);
        automation_settings::isolate(dir);
    }
    ~Scope()
    {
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
    ASSERT_EQ(0, llrpGpuExportBackendAttemptedForTesting());   // the preset never probes, as on the base
    assertBackendRows(true);
    assertPresetOnly(true);
    ASSERT_QSTR_EQ(QStringLiteral("CUDA (profiling preset)"), labelNow());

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
    ASSERT_QSTR_EQ(QStringLiteral("CPU (GPU safe start)"), labelNow(false));
    ASSERT_QSTR_EQ(QStringLiteral("CPU (CUDA lost this session)"), labelNow(true));
}

TEST(PlaybackBackendApply, AnAutomationRunNeverReadsAppliesOrProbes)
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