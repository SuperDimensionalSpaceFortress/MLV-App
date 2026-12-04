// PLAYBACK-BACKEND-SETTING-UI-1: playback_backend::applyAtStartup and profilingPresetChanged (PlaybackBackend.cpp) through
// the real CrashForensics environment code and the real llrawproc loader: the in-process fake backend stands in for a usable
// CUDA device; without it the loader really attempts igpu_recon_cuda.dll (unavailable on the board VM and CI).
#include "../common/minitest.h"

#include "../../platform/qt/AutomationSettings.h"
#include "../../platform/qt/CrashForensics.h"
#include "../../platform/qt/GpuCardIdentity.h"
#include "../../platform/qt/GpuDeviceLossBreaker.h"
#include "../../platform/qt/GpuDeviceLossBreakerCore.h"
#include "../../platform/qt/GpuFieldTelemetry.h"
#include "../../platform/qt/PlaybackBackend.h"
#include "../../src/mlv/llrawproc/llrawproc.h"

#include <QByteArray>
#include <QCoreApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QList>
#include <QSettings>
#include <QString>
#include <QStringList>
#include <QUuid>

#include <cstring>
#include <memory>
#include <string>
#include <vector>

extern "C" int llrpInstallFakeGpuPlaybackReconBackendForTesting(int install);
extern "C" int llrpResetGpuExportBackendForTesting(void);
extern "C" int llrpGpuExportBackendAttemptedForTesting(void);
extern "C" int llrpSetGpuReconCreateForTesting(void *(*create)(const char *backend_name));
extern "C" int llrpNoteReleasedCudaErrorForTesting(int channel, int code);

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

// A loss with the application already there is queued by onFault itself; a later delivery adds nothing.
TEST(PlaybackBackendApply, ALossWithTheApplicationPresentIsQueuedByOnFaultOnce)
{
    Scope scope;
    GpuDeviceLossBreaker::resetForTesting();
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
    }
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
