// SETTINGS-MENU-ENV-TOGGLES-1: unit tests for AppToggleSettings.h
// Covers:
//  - Owner-facing toggle inventory & exclusion of diagnostic/probe/trace/smoke/test vars
//  - Exact QSettings key reuse (#962 Playback/Backend, VSync, Scopes, AutoHide, Conform)
//  - Shipping defaults untouched & zero startup env mutations on fresh install
//  - Every exposed toggle: stored QSettings reaches the exact same runtime decision/code path as its env var
//  - Strict precedence: external env var ALWAYS wins over stored QSettings, reporting exact var name & raw value
//  - GUI-managed env vars (*_GUI_MANAGED=1) never masquerade as external env overrides
//  - Invalid/empty env vars fall back cleanly matching existing parser behavior
//  - Reset to defaults clears stored overrides and restores shipping defaults (leaving external env overrides intact)
//  - Source wiring pins in main.cpp and MainWindow.cpp

#include "../common/minitest.h"
#include "../common/repo_paths.h"

#include "../../platform/qt/AppToggleSettings.h"
#include "../../platform/qt/AutomationSettings.h"
#include "../../src/batch/WorkerThreadCount.h"

#include <QByteArray>
#include <QDir>
#include <QFile>
#include <QMap>
#include <QSet>
#include <QSettings>
#include <QString>
#include <QTextStream>
#include <QUuid>
#include <QVariant>

#include <string>
#include <vector>

#define ASSERT_QSTR_EQ(EXPECTED, ACTUAL) \
    ASSERT_EQ(std::string(QString(EXPECTED).toStdString()), std::string(QString(ACTUAL).toStdString()))

namespace
{

using namespace app_toggle_settings;

QString freshTempDir()
{
    return QDir::tempPath() + QStringLiteral("/mlvapp-toggle-settings-test-")
        + QUuid::createUuid().toString(QUuid::WithoutBraces);
}

struct ScopedIsolatedSettings
{
    QString dir;
    bool created = false;

    ScopedIsolatedSettings()
    {
        dir = automation_settings::isolate(freshTempDir(), &created);
    }

    ~ScopedIsolatedSettings()
    {
        automation_settings::releaseForTest();
        if (!dir.isEmpty()) QDir(dir).removeRecursively();
    }
};

struct SavedEnvVar
{
    QByteArray name;
    bool wasSet = false;
    QByteArray value;
};

class ScopedEnvSnapshot
{
public:
    explicit ScopedEnvSnapshot(const std::vector<const char *> & names)
    {
        for (const char * name : names)
        {
            save(name);
            save(guiManagedMarkerName(name).constData());
        }
    }

    ~ScopedEnvSnapshot()
    {
        for (const SavedEnvVar & item : m_saved)
        {
            if (item.wasSet) qputenv(item.name.constData(), item.value);
            else qunsetenv(item.name.constData());
        }
    }

    void unsetAll()
    {
        for (const SavedEnvVar & item : m_saved)
        {
            qunsetenv(item.name.constData());
        }
    }

private:
    void save(const char * name)
    {
        if (!name || !*name) return;
        SavedEnvVar entry;
        entry.name = QByteArray(name);
        entry.wasSet = qEnvironmentVariableIsSet(name);
        if (entry.wasSet) entry.value = qgetenv(name);
        m_saved.push_back(entry);
    }

    std::vector<SavedEnvVar> m_saved;
};

std::vector<const char *> allRelevantEnvVars()
{
    std::vector<const char *> names;
    int count = 0;
    const ToggleDescriptor * list = descriptors(&count);
    for (int i = 0; i < count; ++i)
    {
        if (list[i].primaryEnvVar) names.push_back(list[i].primaryEnvVar);
        if (list[i].secondaryEnvVar) names.push_back(list[i].secondaryEnvVar);
    }
    for (const char * name : playback_backend::kExternalGpuRequestEnvNames)
    {
        names.push_back(name);
    }
    names.push_back(playback_backend::kRawWorkerGpuSwitchEnvName);
    names.push_back("MLVAPP_FORCE_SINGLETHREAD");
    names.push_back("MLVAPP_FORCE_THREADS");
    return names;
}

EnvLookup mapEnv(const QMap<QString, QByteArray> & vars, bool automationIsolated = false)
{
    EnvLookup env;
    env.automationIsolated = automationIsolated;
    env.isSet = [vars](const char * name) {
        return name && vars.contains(QString::fromLatin1(name));
    };
    env.get = [vars](const char * name) {
        return name ? vars.value(QString::fromLatin1(name)) : QByteArray();
    };
    return env;
}

QString readRepoFile(const QString & relativePath)
{
    const QString path = repo_file_path(relativePath);
    ASSERT_FALSE(path.isEmpty());
    QFile file(path);
    ASSERT_TRUE(file.open(QIODevice::ReadOnly | QIODevice::Text));
    QTextStream stream(&file);
    return stream.readAll();
}

} // namespace

TEST(AppToggleSettings, InventoryUniqueKeysAndNoDiagnosticVarsExposed)
{
    int count = 0;
    const ToggleDescriptor * list = descriptors(&count);
    ASSERT_EQ(static_cast<int>(ToggleId::Count), count);
    ASSERT_TRUE(count >= 15);

    QSet<QString> stableKeys;
    QSet<QString> settingsKeys;
    const QStringList forbiddenSubstrings = {
        QStringLiteral("_PROBE"),
        QStringLiteral("_TRACE"),
        QStringLiteral("_PROFILE_"),
        QStringLiteral("_CAPTURE_"),
        QStringLiteral("_BENCH"),
        QStringLiteral("_SMOKE"),
        QStringLiteral("_TEST_"),
        QStringLiteral("_LOG"),
        QStringLiteral("_DUMP")
    };

    for (int i = 0; i < count; ++i)
    {
        const ToggleDescriptor & d = list[i];
        ASSERT_EQ(i, static_cast<int>(d.id));
        ASSERT_TRUE(d.stableKey && *d.stableKey);
        ASSERT_TRUE(d.label && *d.label);
        ASSERT_TRUE(d.description && *d.description);
        ASSERT_TRUE(d.settingsKey && *d.settingsKey);
        ASSERT_TRUE(d.primaryEnvVar && *d.primaryEnvVar);

        const QString sk = QString::fromLatin1(d.stableKey);
        const QString qk = QString::fromLatin1(d.settingsKey);
        ASSERT_FALSE(stableKeys.contains(sk));
        ASSERT_FALSE(settingsKeys.contains(qk));
        stableKeys.insert(sk);
        settingsKeys.insert(qk);

        const QString envUpper = QString::fromLatin1(d.primaryEnvVar).toUpper();
        for (const QString & bad : forbiddenSubstrings)
        {
            ASSERT_FALSE(envUpper.contains(bad));
        }
    }
}

TEST(AppToggleSettings, ReusesExactExistingQSettingsKeysWithoutDuplication)
{
    ASSERT_EQ(std::string(playback_backend::kSettingsKey),
              std::string(descriptor(ToggleId::PlaybackBackend).settingsKey));
    ASSERT_EQ(std::string(PlaybackSwapIntervalSettings::kKeyVSync()),
              std::string(descriptor(ToggleId::VSync).settingsKey));
    ASSERT_EQ(std::string(PlaybackScopesSettings::kKeyScopesDuringPlayback()),
              std::string(descriptor(ToggleId::ScopesDuringPlayback).settingsKey));
    ASSERT_EQ(std::string(playback_autohide_edit_panel::kSettingsKey()),
              std::string(descriptor(ToggleId::AutoHideEditPanel).settingsKey));
    ASSERT_EQ(std::string(playback_conform::kKeyEnabled()),
              std::string(descriptor(ToggleId::ConformEnabled).settingsKey));
}

TEST(AppToggleSettings, FreshInstallMatchesShippingDefaultsAndSetsNoEnvVars)
{
    ScopedIsolatedSettings isolated;
    ScopedEnvSnapshot envGuard(allRelevantEnvVars());
    envGuard.unsetAll();

    auto setStore = automation_settings::openAppSettings();
    QSettings & set = *setStore;
    const EnvLookup env = processEnvLookup();

    ASSERT_QSTR_EQ(QStringLiteral("auto"), resolve(ToggleId::PlaybackBackend, set, env).effectiveToken);
    ASSERT_TRUE(resolve(ToggleId::GpuAmazeOffload, set, env).effectiveBool);
    ASSERT_TRUE(resolve(ToggleId::GpuRoutePrewarm, set, env).effectiveBool);
    ASSERT_FALSE(resolve(ToggleId::GpuClockKick, set, env).effectiveBool);
    ASSERT_FALSE(resolve(ToggleId::GpuWarmOutputReuse, set, env).effectiveBool);
    ASSERT_TRUE(resolve(ToggleId::GpuFieldTelemetry, set, env).effectiveBool);
    ASSERT_TRUE(resolve(ToggleId::VSync, set, env).effectiveBool);
    ASSERT_QSTR_EQ(QStringLiteral("hide"), resolve(ToggleId::ScopesDuringPlayback, set, env).effectiveToken);
    ASSERT_TRUE(resolve(ToggleId::AutoHideEditPanel, set, env).effectiveBool);
    ASSERT_TRUE(resolve(ToggleId::GpuWindowPaintPerSubmit, set, env).effectiveBool);
    ASSERT_TRUE(resolve(ToggleId::WindowsFullscreenBorder, set, env).effectiveBool);
    ASSERT_TRUE(resolve(ToggleId::HqPlaybackDownscale, set, env).effectiveBool);
    ASSERT_TRUE(resolve(ToggleId::ConformEnabled, set, env).effectiveBool);
    ASSERT_TRUE(resolve(ToggleId::PlayStartPreroll, set, env).effectiveBool);
    ASSERT_TRUE(resolve(ToggleId::RawUint16Prefetch, set, env).effectiveBool);
    ASSERT_EQ(-1, resolve(ToggleId::RenderLookaheadFrames, set, env).effectiveInt);
    ASSERT_TRUE(resolve(ToggleId::AvSync, set, env).effectiveBool);
    ASSERT_TRUE(resolve(ToggleId::AsyncAudioStart, set, env).effectiveBool);
    ASSERT_TRUE(resolve(ToggleId::Avx2Enabled, set, env).effectiveBool);
    ASSERT_TRUE(resolve(ToggleId::PlaybackThreadCap, set, env).effectiveBool);
    ASSERT_EQ(0, resolve(ToggleId::PlaybackMaxThreads, set, env).effectiveInt);

    // Fresh install must leave the process environment completely untouched.
    applyStartupEnvironmentFromSettings(set);
    int count = 0;
    const ToggleDescriptor * list = descriptors(&count);
    for (int i = 0; i < count; ++i)
    {
        const ResolvedToggle r = resolve(list[i].id, set, env);
        ASSERT_FALSE(r.isOverriddenByEnv);
        if (list[i].managedEnvAtStartup)
        {
            ASSERT_FALSE(qEnvironmentVariableIsSet(list[i].primaryEnvVar));
        }
    }
}

TEST(AppToggleSettings, StoredQSettingsReachesExactRuntimeDecisionPathForEveryToggle)
{
    ScopedIsolatedSettings isolated;
    ScopedEnvSnapshot envGuard(allRelevantEnvVars());
    envGuard.unsetAll();

    auto setStore = automation_settings::openAppSettings();
    QSettings & set = *setStore;

    // 1. PlaybackBackend (#962 bidirectional key sync)
    ASSERT_TRUE(writeTokenSetting(ToggleId::PlaybackBackend, QStringLiteral("cpu"), set));
    bool stale = true;
    ASSERT_EQ(static_cast<int>(playback_backend::Backend::Cpu),
              static_cast<int>(playback_backend::readSetting(&stale)));
    ASSERT_FALSE(stale);
    ASSERT_TRUE(playback_backend::writeSetting(playback_backend::Backend::Cuda));
    set.sync();
    ASSERT_QSTR_EQ(QStringLiteral("cuda"), resolve(ToggleId::PlaybackBackend).effectiveToken);

    // 2. Direct QSettings-backed toggles
    ASSERT_TRUE(writeBoolSetting(ToggleId::VSync, false, set));
    ASSERT_FALSE(playbackVSyncFromSettings());
    ASSERT_EQ(0, playbackSwapIntervalResolve(-1, playbackVSyncFromSettings()));

    ASSERT_TRUE(writeTokenSetting(ToggleId::ScopesDuringPlayback, QStringLiteral("live"), set));
    ASSERT_EQ(static_cast<int>(PlaybackScopesMode::Live),
              static_cast<int>(playbackScopesMode()));

    ASSERT_TRUE(writeBoolSetting(ToggleId::AutoHideEditPanel, false, set));
    ASSERT_FALSE(playback_autohide_edit_panel::readEnabledFromSettings());

    ASSERT_TRUE(writeBoolSetting(ToggleId::ConformEnabled, false, set));
    ASSERT_FALSE(playback_conform::loadSettings(set).enabled);

    // 3. Env-bridged toggles: store non-default values and apply startup + live bridges.
    ASSERT_TRUE(writeBoolSetting(ToggleId::GpuAmazeOffload, false, set));
    ASSERT_TRUE(writeBoolSetting(ToggleId::GpuRoutePrewarm, false, set));
    ASSERT_TRUE(writeBoolSetting(ToggleId::GpuClockKick, true, set));
    ASSERT_TRUE(writeBoolSetting(ToggleId::GpuWarmOutputReuse, true, set));
    ASSERT_TRUE(writeBoolSetting(ToggleId::GpuFieldTelemetry, false, set));
    ASSERT_TRUE(writeBoolSetting(ToggleId::GpuWindowPaintPerSubmit, false, set));
    ASSERT_TRUE(writeBoolSetting(ToggleId::WindowsFullscreenBorder, false, set));
    ASSERT_TRUE(writeBoolSetting(ToggleId::HqPlaybackDownscale, false, set));
    ASSERT_TRUE(writeBoolSetting(ToggleId::PlayStartPreroll, false, set));
    ASSERT_TRUE(writeBoolSetting(ToggleId::RawUint16Prefetch, false, set));
    ASSERT_TRUE(writeTokenSetting(ToggleId::RenderLookaheadFrames, QStringLiteral("0"), set));
    ASSERT_TRUE(writeBoolSetting(ToggleId::AvSync, false, set));
    ASSERT_TRUE(writeBoolSetting(ToggleId::AsyncAudioStart, false, set));
    ASSERT_TRUE(writeBoolSetting(ToggleId::Avx2Enabled, false, set));
    ASSERT_TRUE(writeBoolSetting(ToggleId::PlaybackThreadCap, false, set));
    ASSERT_TRUE(writeIntSetting(ToggleId::PlaybackMaxThreads, 2, set));

    applyStartupEnvironmentFromSettings(set);

    // Verify each runtime consumer's exact parser sees the stored QSettings decision:
    ASSERT_FALSE(playback_amaze_offload::enabledFromEnvValue(
        qgetenv("MLVAPP_PLAYBACK_AMAZE_OFFLOAD").constData()));
    ASSERT_FALSE(playback_env_flag::resolve(
        playback_env_flag::parse(qgetenv("MLVAPP_PLAYBACK_ROUTE_PREWARM").constData()), true));
    ASSERT_TRUE(playback_env_flag::resolve(
        playback_env_flag::parse(qgetenv("MLVAPP_PLAYBACK_GPU_CLOCK_KICK").constData()), false));
    ASSERT_TRUE(playback_env_flag::resolve(
        playback_env_flag::parse(qgetenv("MLVAPP_PLAYBACK_WARM_OUTPUT_REUSE").constData()), false));
    ASSERT_FALSE(GpuFieldTelemetryCore::parseEnabled(
        qgetenv("MLVAPP_GPU_TELEMETRY").constData()));
    ASSERT_QSTR_EQ(QStringLiteral("0"),
                   qEnvironmentVariable("MLVAPP_GPU_WINDOW_PAINT_PER_SUBMIT"));
    ASSERT_FALSE(windows_fullscreen_border::isEnabled(
        qgetenv("MLVAPP_WINDOWS_FULLSCREEN_BORDER").constData()));
    ASSERT_QSTR_EQ(QStringLiteral("1"),
                   qEnvironmentVariable("MLVAPP_DISABLE_PLAYBACK_HQ_DOWNSCALE"));
    ASSERT_QSTR_EQ(QStringLiteral("1"),
                   qEnvironmentVariable("MLVAPP_DISABLE_PLAY_START_PREROLL"));
    ASSERT_QSTR_EQ(QStringLiteral("1"),
                   qEnvironmentVariable("MLVAPP_DISABLE_RAW_UINT16_PREFETCH"));
    ASSERT_EQ(0, playback_overlap::effectiveLookaheadFrames(
        qEnvironmentVariableIntValue("MLVAPP_PLAYBACK_RENDER_LOOKAHEAD_FRAMES"), true));
    ASSERT_FALSE(playback_av_sync::enabledFor(
        qgetenv("MLVAPP_PLAYBACK_AV_SYNC").constData(), false, false));
    ASSERT_TRUE(playback_env_flag::resolve(
        playback_env_flag::parse(qgetenv("MLVAPP_PLAYBACK_AUDIO_SYNC_LEGACY").constData()), false));
    ASSERT_TRUE(mlvappEnvFlagEnabled(qgetenv("MLVAPP_DISABLE_AVX2")));
    ASSERT_TRUE(mlvappEnvFlagEnabled("MLVAPP_DISABLE_PLAYBACK_THREAD_CAP"));
    ASSERT_EQ(mlvappEffectiveWorkerThreadCount(), mlvappEffectivePlaybackWorkerThreadCount());

    // Now re-enable thread cap via live apply and verify PlaybackMaxThreads=2 reaches WorkerThreadCount.h:
    ASSERT_TRUE(writeBoolSetting(ToggleId::PlaybackThreadCap, true, set));
    applyLiveEnvironmentOverridesFromSettings(set);
    ASSERT_FALSE(mlvappEnvFlagEnabled("MLVAPP_DISABLE_PLAYBACK_THREAD_CAP"));
    const int expectedMaxThreads = qMin(2, mlvappEffectiveWorkerThreadCount());
    ASSERT_EQ(expectedMaxThreads, mlvappEffectivePlaybackWorkerThreadCount());

    // Critical: GUI-managed env vars MUST NOT report as external env overrides!
    int count = 0;
    const ToggleDescriptor * list = descriptors(&count);
    for (int i = 0; i < count; ++i)
    {
        const ResolvedToggle r = resolve(list[i].id, set, processEnvLookup());
        ASSERT_FALSE(r.isOverriddenByEnv);
    }
}

TEST(AppToggleSettings, ExternalEnvAlwaysWinsOverStoredQSettingsAndReportsExactVarName)
{
    ScopedIsolatedSettings isolated;
    ScopedEnvSnapshot envGuard(allRelevantEnvVars());
    envGuard.unsetAll();

    auto setStore = automation_settings::openAppSettings();
    QSettings & set = *setStore;

    // 1. PlaybackBackend external GPU env override (and GUI-managed non-override check)
    ASSERT_TRUE(writeTokenSetting(ToggleId::PlaybackBackend, QStringLiteral("cpu"), set));
    {
        QMap<QString, QByteArray> vars;
        vars.insert(QStringLiteral("MLVAPP_GPU_PLAYBACK_RECON"), QByteArrayLiteral("1"));
        const ResolvedToggle r = resolve(ToggleId::PlaybackBackend, set, mapEnv(vars));
        ASSERT_TRUE(r.isOverriddenByEnv);
        ASSERT_QSTR_EQ(QStringLiteral("MLVAPP_GPU_PLAYBACK_RECON"), r.overridingEnvVar);
        ASSERT_QSTR_EQ(QStringLiteral("1"), r.overridingEnvRawValue);
        ASSERT_QSTR_EQ(QStringLiteral("Overridden by environment: MLVAPP_GPU_PLAYBACK_RECON=1"),
                       r.envOverrideDisplayText());
    }
    {
        // With *_GUI_MANAGED=1, PlaybackBackend is NOT externally overridden.
        QMap<QString, QByteArray> vars;
        vars.insert(QStringLiteral("MLVAPP_GPU_PLAYBACK_RECON"), QByteArrayLiteral("1"));
        vars.insert(QStringLiteral("MLVAPP_GPU_PLAYBACK_RECON_GUI_MANAGED"), QByteArrayLiteral("1"));
        const ResolvedToggle r = resolve(ToggleId::PlaybackBackend, set, mapEnv(vars));
        ASSERT_FALSE(r.isOverriddenByEnv);
    }
    {
        // MLVAPP_GPU_EXPORT=1 also overrides PlaybackBackend (matching PlaybackBackendPolicy.h).
        QMap<QString, QByteArray> vars;
        vars.insert(QStringLiteral("MLVAPP_GPU_EXPORT"), QByteArrayLiteral("1"));
        const ResolvedToggle r = resolve(ToggleId::PlaybackBackend, set, mapEnv(vars));
        ASSERT_TRUE(r.isOverriddenByEnv);
        ASSERT_QSTR_EQ(QStringLiteral("MLVAPP_GPU_EXPORT"), r.overridingEnvVar);
    }

    // 2. Every other toggle: store opposite value in QSettings, set external env, verify env wins!
    struct BoolCase {
        ToggleId id;
        bool stored;
        const char * envName;
        const char * envVal;
        bool expectedEffective;
        bool needsAutomationIsolated;
    };
    const BoolCase boolCases[] = {
        { ToggleId::GpuAmazeOffload,         true,  "MLVAPP_PLAYBACK_AMAZE_OFFLOAD",        "0",     false, false },
        { ToggleId::GpuRoutePrewarm,         true,  "MLVAPP_PLAYBACK_ROUTE_PREWARM",        "off",   false, false },
        { ToggleId::GpuClockKick,            false, "MLVAPP_PLAYBACK_GPU_CLOCK_KICK",       "1",     true,  false },
        { ToggleId::GpuWarmOutputReuse,      false, "MLVAPP_PLAYBACK_WARM_OUTPUT_REUSE",    "true",  true,  false },
        { ToggleId::GpuFieldTelemetry,       true,  "MLVAPP_GPU_TELEMETRY",                 "0",     false, false },
        { ToggleId::VSync,                   true,  "MLVAPP_SWAP_INTERVAL",                 "0",     false, false },
        { ToggleId::AutoHideEditPanel,       true,  "MLVAPP_PLAYBACK_AUTOHIDE_EDIT_PANEL",  "0",     false, true  },
        { ToggleId::GpuWindowPaintPerSubmit, true,  "MLVAPP_GPU_WINDOW_PAINT_PER_SUBMIT",   "0",     false, false },
        { ToggleId::WindowsFullscreenBorder, true,  "MLVAPP_WINDOWS_FULLSCREEN_BORDER",     "false", false, false },
        { ToggleId::HqPlaybackDownscale,     true,  "MLVAPP_DISABLE_PLAYBACK_HQ_DOWNSCALE", "1",     false, false },
        { ToggleId::ConformEnabled,          true,  "MLVAPP_PLAYBACK_CONFORM",              "0",     false, false },
        { ToggleId::PlayStartPreroll,        true,  "MLVAPP_DISABLE_PLAY_START_PREROLL",    "1",     false, false },
        { ToggleId::RawUint16Prefetch,       true,  "MLVAPP_DISABLE_RAW_UINT16_PREFETCH",   "1",     false, false },
        { ToggleId::AvSync,                  true,  "MLVAPP_PLAYBACK_AV_SYNC",              "0",     false, false },
        { ToggleId::AsyncAudioStart,         true,  "MLVAPP_PLAYBACK_AUDIO_SYNC_LEGACY",    "1",     false, false },
        { ToggleId::Avx2Enabled,             true,  "MLVAPP_DISABLE_AVX2",                  "1",     false, false },
        { ToggleId::PlaybackThreadCap,       true,  "MLVAPP_DISABLE_PLAYBACK_THREAD_CAP",   "1",     false, false },
    };

    for (const BoolCase & tc : boolCases)
    {
        ASSERT_TRUE(writeBoolSetting(tc.id, tc.stored, set));
        QMap<QString, QByteArray> vars;
        vars.insert(QString::fromLatin1(tc.envName), QByteArray(tc.envVal));
        const ResolvedToggle r = resolve(tc.id, set, mapEnv(vars, tc.needsAutomationIsolated));
        ASSERT_TRUE(r.isOverriddenByEnv);
        ASSERT_EQ(tc.expectedEffective, r.effectiveBool);
        ASSERT_QSTR_EQ(QString::fromLatin1(tc.envName), r.overridingEnvVar);
        ASSERT_QSTR_EQ(QString::fromLatin1(tc.envVal), r.overridingEnvRawValue);
        ASSERT_QSTR_EQ(QStringLiteral("Overridden by environment: %1=%2")
                           .arg(QString::fromLatin1(tc.envName), QString::fromLatin1(tc.envVal)),
                       r.envOverrideDisplayText());
    }

    // ScopesDuringPlayback (automation run override)
    ASSERT_TRUE(writeTokenSetting(ToggleId::ScopesDuringPlayback, QStringLiteral("hide"), set));
    {
        QMap<QString, QByteArray> vars;
        vars.insert(QStringLiteral("MLVAPP_PLAYBACK_SCOPES_DURING_PLAYBACK"), QByteArrayLiteral("live"));
        // Ordinary run ignores it (PSO-01)
        const ResolvedToggle ordinary = resolve(ToggleId::ScopesDuringPlayback, set, mapEnv(vars, false));
        ASSERT_FALSE(ordinary.isOverriddenByEnv);
        ASSERT_QSTR_EQ(QStringLiteral("hide"), ordinary.effectiveToken);
        // Automation run honors it
        const ResolvedToggle autoRun = resolve(ToggleId::ScopesDuringPlayback, set, mapEnv(vars, true));
        ASSERT_TRUE(autoRun.isOverriddenByEnv);
        ASSERT_QSTR_EQ(QStringLiteral("live"), autoRun.effectiveToken);
        ASSERT_QSTR_EQ(QStringLiteral("MLVAPP_PLAYBACK_SCOPES_DURING_PLAYBACK"), autoRun.overridingEnvVar);
    }

    // RenderLookaheadFrames primary + legacy alias
    ASSERT_TRUE(writeTokenSetting(ToggleId::RenderLookaheadFrames, QStringLiteral("1"), set));
    {
        QMap<QString, QByteArray> vars;
        vars.insert(QStringLiteral("MLVAPP_PLAYBACK_RENDER_LOOKAHEAD_FRAMES"), QByteArrayLiteral("3"));
        const ResolvedToggle r = resolve(ToggleId::RenderLookaheadFrames, set, mapEnv(vars));
        ASSERT_TRUE(r.isOverriddenByEnv);
        ASSERT_EQ(3, r.effectiveInt);
        ASSERT_QSTR_EQ(QStringLiteral("MLVAPP_PLAYBACK_RENDER_LOOKAHEAD_FRAMES"), r.overridingEnvVar);
    }
    {
        QMap<QString, QByteArray> vars;
        vars.insert(QStringLiteral("MLVAPP_GPU_TEX_NR_LOOKAHEAD_FRAMES"), QByteArrayLiteral("0"));
        const ResolvedToggle r = resolve(ToggleId::RenderLookaheadFrames, set, mapEnv(vars));
        ASSERT_TRUE(r.isOverriddenByEnv);
        ASSERT_EQ(0, r.effectiveInt);
        ASSERT_QSTR_EQ(QStringLiteral("MLVAPP_GPU_TEX_NR_LOOKAHEAD_FRAMES"), r.overridingEnvVar);
    }

    // PlaybackMaxThreads + higher-precedence MLVAPP_FORCE_THREADS / MLVAPP_FORCE_SINGLETHREAD
    ASSERT_TRUE(writeIntSetting(ToggleId::PlaybackMaxThreads, 8, set));
    {
        QMap<QString, QByteArray> vars;
        vars.insert(QStringLiteral("MLVAPP_PLAYBACK_MAX_THREADS"), QByteArrayLiteral("3"));
        const ResolvedToggle r = resolve(ToggleId::PlaybackMaxThreads, set, mapEnv(vars));
        ASSERT_TRUE(r.isOverriddenByEnv);
        ASSERT_EQ(3, r.effectiveInt);
        ASSERT_QSTR_EQ(QStringLiteral("MLVAPP_PLAYBACK_MAX_THREADS"), r.overridingEnvVar);
    }
    {
        QMap<QString, QByteArray> vars;
        vars.insert(QStringLiteral("MLVAPP_FORCE_THREADS"), QByteArrayLiteral("4"));
        const ResolvedToggle rMax = resolve(ToggleId::PlaybackMaxThreads, set, mapEnv(vars));
        ASSERT_TRUE(rMax.isOverriddenByEnv);
        ASSERT_EQ(4, rMax.effectiveInt);
        ASSERT_QSTR_EQ(QStringLiteral("MLVAPP_FORCE_THREADS"), rMax.overridingEnvVar);
        const ResolvedToggle rCap = resolve(ToggleId::PlaybackThreadCap, set, mapEnv(vars));
        ASSERT_TRUE(rCap.isOverriddenByEnv);
        ASSERT_QSTR_EQ(QStringLiteral("MLVAPP_FORCE_THREADS"), rCap.overridingEnvVar);
    }

    // Verify applyStartupEnvironmentFromSettings NEVER overwrites an external process env var!
    qputenv("MLVAPP_DISABLE_AVX2", QByteArrayLiteral("1"));
    qunsetenv("MLVAPP_DISABLE_AVX2_GUI_MANAGED");
    ASSERT_TRUE(writeBoolSetting(ToggleId::Avx2Enabled, true, set));
    applyStartupEnvironmentFromSettings(set);
    ASSERT_QSTR_EQ(QStringLiteral("1"), qEnvironmentVariable("MLVAPP_DISABLE_AVX2"));
    ASSERT_FALSE(qEnvironmentVariableIsSet("MLVAPP_DISABLE_AVX2_GUI_MANAGED"));
}

TEST(AppToggleSettings, InvalidAndEmptyEnvVarsFallBackCleanly)
{
    ScopedIsolatedSettings isolated;
    auto setStore = automation_settings::openAppSettings();
    QSettings & set = *setStore;

    // Store non-default values, then feed invalid/empty env strings -> stored values win cleanly.
    ASSERT_TRUE(writeBoolSetting(ToggleId::VSync, false, set));
    ASSERT_TRUE(writeBoolSetting(ToggleId::ConformEnabled, false, set));
    ASSERT_TRUE(writeBoolSetting(ToggleId::AvSync, false, set));
    ASSERT_TRUE(writeBoolSetting(ToggleId::GpuRoutePrewarm, false, set));
    ASSERT_TRUE(writeBoolSetting(ToggleId::Avx2Enabled, false, set));
    ASSERT_TRUE(writeTokenSetting(ToggleId::RenderLookaheadFrames, QStringLiteral("2"), set));
    ASSERT_TRUE(writeIntSetting(ToggleId::PlaybackMaxThreads, 6, set));

    QMap<QString, QByteArray> invalidVars;
    invalidVars.insert(QStringLiteral("MLVAPP_SWAP_INTERVAL"), QByteArrayLiteral("2"));
    invalidVars.insert(QStringLiteral("MLVAPP_PLAYBACK_CONFORM"), QByteArrayLiteral("maybe"));
    invalidVars.insert(QStringLiteral("MLVAPP_PLAYBACK_AV_SYNC"), QByteArrayLiteral("yes")); // exact 0/1 only
    invalidVars.insert(QStringLiteral("MLVAPP_PLAYBACK_ROUTE_PREWARM"), QByteArrayLiteral("1garbage"));
    invalidVars.insert(QStringLiteral("MLVAPP_DISABLE_AVX2"), QByteArrayLiteral("   "));
    invalidVars.insert(QStringLiteral("MLVAPP_PLAYBACK_RENDER_LOOKAHEAD_FRAMES"), QByteArrayLiteral("abc"));
    invalidVars.insert(QStringLiteral("MLVAPP_PLAYBACK_MAX_THREADS"), QByteArrayLiteral("0"));

    const EnvLookup env = mapEnv(invalidVars);
    ASSERT_FALSE(resolve(ToggleId::VSync, set, env).isOverriddenByEnv);
    ASSERT_FALSE(resolve(ToggleId::VSync, set, env).effectiveBool);

    ASSERT_FALSE(resolve(ToggleId::ConformEnabled, set, env).isOverriddenByEnv);
    ASSERT_FALSE(resolve(ToggleId::ConformEnabled, set, env).effectiveBool);

    ASSERT_FALSE(resolve(ToggleId::AvSync, set, env).isOverriddenByEnv);
    ASSERT_FALSE(resolve(ToggleId::AvSync, set, env).effectiveBool);

    ASSERT_FALSE(resolve(ToggleId::GpuRoutePrewarm, set, env).isOverriddenByEnv);
    ASSERT_FALSE(resolve(ToggleId::GpuRoutePrewarm, set, env).effectiveBool);

    ASSERT_FALSE(resolve(ToggleId::Avx2Enabled, set, env).isOverriddenByEnv);
    ASSERT_FALSE(resolve(ToggleId::Avx2Enabled, set, env).effectiveBool);

    ASSERT_FALSE(resolve(ToggleId::RenderLookaheadFrames, set, env).isOverriddenByEnv);
    ASSERT_EQ(2, resolve(ToggleId::RenderLookaheadFrames, set, env).effectiveInt);

    ASSERT_FALSE(resolve(ToggleId::PlaybackMaxThreads, set, env).isOverriddenByEnv);
    ASSERT_EQ(6, resolve(ToggleId::PlaybackMaxThreads, set, env).effectiveInt);
}

TEST(AppToggleSettings, ResetToDefaultsClearsStoredOverridesAndPreservesExternalEnv)
{
    ScopedIsolatedSettings isolated;
    ScopedEnvSnapshot envGuard(allRelevantEnvVars());
    envGuard.unsetAll();

    auto setStore = automation_settings::openAppSettings();
    QSettings & set = *setStore;

    // External env override on AVX2, plus stored non-default settings on several toggles.
    qputenv("MLVAPP_DISABLE_AVX2", QByteArrayLiteral("1"));
    ASSERT_TRUE(writeTokenSetting(ToggleId::PlaybackBackend, QStringLiteral("cpu"), set));
    ASSERT_TRUE(writeBoolSetting(ToggleId::VSync, false, set));
    ASSERT_TRUE(writeBoolSetting(ToggleId::PlayStartPreroll, false, set));
    ASSERT_TRUE(writeIntSetting(ToggleId::PlaybackMaxThreads, 4, set));
    applyStartupEnvironmentFromSettings(set);
    ASSERT_QSTR_EQ(QStringLiteral("1"), qEnvironmentVariable("MLVAPP_DISABLE_PLAY_START_PREROLL"));
    ASSERT_QSTR_EQ(QStringLiteral("4"), qEnvironmentVariable("MLVAPP_PLAYBACK_MAX_THREADS"));

    // Reset to defaults + apply live/startup bridges
    ASSERT_TRUE(resetAllToDefaults(set));
    applyStartupEnvironmentFromSettings(set);

    const EnvLookup env = processEnvLookup();
    ASSERT_QSTR_EQ(QStringLiteral("auto"), resolve(ToggleId::PlaybackBackend, set, env).effectiveToken);
    ASSERT_TRUE(resolve(ToggleId::VSync, set, env).effectiveBool);
    ASSERT_TRUE(resolve(ToggleId::PlayStartPreroll, set, env).effectiveBool);
    ASSERT_EQ(0, resolve(ToggleId::PlaybackMaxThreads, set, env).effectiveInt);

    // GUI-managed env vars must be cleaned up on reset.
    ASSERT_FALSE(qEnvironmentVariableIsSet("MLVAPP_DISABLE_PLAY_START_PREROLL"));
    ASSERT_FALSE(qEnvironmentVariableIsSet("MLVAPP_PLAYBACK_MAX_THREADS"));

    // External env var remains intact and continues to override.
    const ResolvedToggle avx = resolve(ToggleId::Avx2Enabled, set, env);
    ASSERT_TRUE(avx.isOverriddenByEnv);
    ASSERT_FALSE(avx.effectiveBool);
    ASSERT_QSTR_EQ(QStringLiteral("MLVAPP_DISABLE_AVX2"), avx.overridingEnvVar);
}

TEST(AppToggleSettings, StartupAndMainWindowWiringPins)
{
    const QString mainCpp = readRepoFile(QStringLiteral("platform/qt/main.cpp"));
    const int isolateAt = mainCpp.indexOf(QStringLiteral("automation_settings::isolate("));
    const int applyAt = mainCpp.indexOf(QStringLiteral("app_toggle_settings::applyStartupEnvironmentFromSettings()"));
    const int telemetryAt = mainCpp.indexOf(QStringLiteral("GpuFieldTelemetry::install()"));
    const int backendAt = mainCpp.indexOf(QStringLiteral("playback_backend::applyAtStartup("));
    ASSERT_TRUE(isolateAt >= 0);
    ASSERT_TRUE(applyAt > isolateAt);
    ASSERT_TRUE(telemetryAt > applyAt);
    ASSERT_TRUE(backendAt > applyAt);

    const QString mainWindowCpp = readRepoFile(QStringLiteral("platform/qt/MainWindow.cpp"));
    ASSERT_TRUE(mainWindowCpp.contains(QStringLiteral("#include \"AppToggleSettings.h\"")));
    ASSERT_TRUE(mainWindowCpp.contains(QStringLiteral("#include \"ToggleSettingsDialog.h\"")));
    ASSERT_TRUE(mainWindowCpp.contains(QStringLiteral("actionPreferencesPlaybackGpuToggles")));
    ASSERT_TRUE(mainWindowCpp.contains(QStringLiteral("actionPlaybackGpuToggles")));
    ASSERT_TRUE(mainWindowCpp.contains(QStringLiteral("&MainWindow::showToggleSettingsDialog")));
}
