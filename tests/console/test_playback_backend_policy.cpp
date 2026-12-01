// PLAYBACK-BACKEND-SETTING-UI-1: the user-facing playback backend setting (Playback > Playback Backend).
// Owner, 2026-12-01 (hub chat 684faa43): "CUDA vs CPU playback needs to be a setting in the UI and enabled if a CUDA card is
// detected. Eventually we will have an OpenGL playback option as well."
// PlaybackBackendPolicy.h is pure (QtCore only): the row table, the persisted token, the start-time precedence, the menu
// texts and the label. The probe and the environment are applied by PlaybackBackend.cpp (app only), pinned as source text.
#include "../common/minitest.h"
#include "../common/repo_paths.h"

#include "../../platform/qt/AutomationSettings.h"
#include "../../platform/qt/PlaybackBackendPolicy.h"

#include <QByteArray>
#include <QDir>
#include <QFile>
#include <QMap>
#include <QSet>
#include <QSettings>
#include <QString>
#include <QStringList>
#include <QTextStream>
#include <QUuid>
#include <QVariant>

#include <string>

#define ASSERT_QSTR_EQ(EXPECTED, ACTUAL) \
    ASSERT_EQ(std::string(QString(EXPECTED).toStdString()), std::string(QString(ACTUAL).toStdString()))

namespace
{

using playback_backend::Backend;
using playback_backend::Decision;
using playback_backend::Overrides;
using playback_backend::Probe;

int id(Backend b) { return static_cast<int>(b); }

QString freshDir()
{
    return QDir::tempPath() + QStringLiteral("/mlvapp-playback-backend-test-") + QUuid::createUuid().toString(QUuid::WithoutBraces);
}

struct ReleaseGuard
{
    ~ReleaseGuard() { automation_settings::releaseForTest(); }
};

QString readRepoFile(const QString &relativePath)
{
    const QString path = repo_file_path(relativePath);
    ASSERT_FALSE(path.isEmpty());
    QFile file(path);
    ASSERT_TRUE(file.open(QIODevice::ReadOnly | QIODevice::Text));
    QTextStream stream(&file);
    return stream.readAll();
}

Probe probeOf(Probe::Cuda cuda)
{
    Probe p;
    p.cuda = cuda;
    if (cuda == Probe::Cuda::Unavailable) p.reason = QStringLiteral("backend load or create failed");
    return p;
}

enum class Ov { None, GpuFlag, ExternalEnv, Preset, Automation };

Overrides overridesOf(Ov ov)
{
    Overrides o;
    o.automationRun = ov == Ov::Automation;
    o.gpuFlagOnCommandLine = ov == Ov::GpuFlag;
    o.externalGpuEnv = ov == Ov::ExternalEnv;
    o.profilingPresetOn = ov == Ov::Preset;
    return o;
}

// The expected decision, written out from the card's precedence table (not from the header).
struct Expected
{
    Backend effective;
    bool managed;
    bool applyBackend;
    bool applyPreset;
    bool fellBack;
    QString label;
};

Expected expectedFor(Backend setting, Probe::Cuda cuda, Ov ov)
{
    // a. an automation run never applies the setting; the preset keeps its base behaviour (off here).
    if (ov == Ov::Automation) return { Backend::Auto, false, false, false, false, QString() };
    // b (deviation, see PlaybackBackendPolicy.h): the profiling preset, applied exactly as on the base.
    if (ov == Ov::Preset) return { Backend::Cuda, true, false, true, false, QStringLiteral("CUDA (profiling preset)") };
    // c. the explicit request wins.
    if (ov == Ov::GpuFlag) return { Backend::Auto, false, false, false, false, QStringLiteral("Command line") };
    if (ov == Ov::ExternalEnv) return { Backend::Auto, false, false, false, false, QStringLiteral("Environment") };
    if (setting == Backend::Cpu) return { Backend::Cpu, true, false, false, false, QStringLiteral("CPU") };
    const bool usable = cuda == Probe::Cuda::Usable;
    if (setting == Backend::Cuda)
    {
        if (usable) return { Backend::Cuda, true, true, false, false, QStringLiteral("CUDA") };
        QString why = QStringLiteral("not probed");
        if (cuda == Probe::Cuda::Suppressed) why = QStringLiteral("GPU safe start");
        if (cuda == Probe::Cuda::Unavailable) why = QStringLiteral("backend load or create failed");
        return { Backend::Cpu, true, false, false, true, QStringLiteral("CPU (CUDA unavailable: ") + why + QStringLiteral(")") };
    }
    if (usable) return { Backend::Cuda, true, true, false, false, QStringLiteral("CUDA (Auto)") };
    if (cuda == Probe::Cuda::Suppressed) return { Backend::Cpu, true, false, false, false, QStringLiteral("CPU (Auto: GPU safe start)") };
    return { Backend::Cpu, true, false, false, false, QStringLiteral("CPU (Auto: no usable CUDA device)") };
}

} // namespace

TEST(PlaybackBackendPolicy, TheRowTableIsTheOnlyListAutoFirstWithStableUniqueTokens)
{
    ASSERT_EQ(3, playback_backend::kRowCount);
    QSet<QString> tokens;
    QSet<int> ids;
    for (int i = 0; i < playback_backend::kRowCount; ++i)
    {
        const playback_backend::Row &row = playback_backend::kRows[i];
        tokens.insert(QString::fromLatin1(row.token));
        ids.insert(id(row.id));
        ASSERT_TRUE(QString::fromLatin1(row.token) == QString::fromLatin1(row.token).toLower());
        ASSERT_FALSE(QString::fromLatin1(row.menuText).isEmpty());
        ASSERT_EQ(id(row.id), id(playback_backend::rowFor(row.id).id));
    }
    ASSERT_EQ(3, tokens.size());
    ASSERT_EQ(3, ids.size());
    // the persisted tokens never change: a stored value from any build stays meaningful
    ASSERT_EQ(id(Backend::Auto), id(playback_backend::kRows[0].id));
    ASSERT_EQ(std::string("auto"), std::string(playback_backend::kRows[0].token));
    ASSERT_EQ(std::string("cuda"), std::string(playback_backend::rowFor(Backend::Cuda).token));
    ASSERT_EQ(std::string("cpu"), std::string(playback_backend::rowFor(Backend::Cpu).token));
    ASSERT_EQ(std::string("CUDA"), std::string(playback_backend::rowFor(Backend::Cuda).menuText));
    ASSERT_EQ(std::string("CPU"), std::string(playback_backend::rowFor(Backend::Cpu).menuText));
    ASSERT_EQ(std::string("Auto"), std::string(playback_backend::rowFor(Backend::Auto).menuText));
    ASSERT_FALSE(playback_backend::rowFor(Backend::Auto).needsCudaDevice);
    ASSERT_TRUE(playback_backend::rowFor(Backend::Cuda).needsCudaDevice);
    ASSERT_FALSE(playback_backend::rowFor(Backend::Cpu).needsCudaDevice);
    ASSERT_EQ(std::string("Playback/Backend"), std::string(playback_backend::kSettingsKey));
}

TEST(PlaybackBackendPolicy, ParseSettingAcceptsEveryTokenAnyCaseAndWhitespace)
{
    for (int i = 0; i < playback_backend::kRowCount; ++i)
    {
        const playback_backend::Row &row = playback_backend::kRows[i];
        const QString token = QString::fromLatin1(row.token);
        for (const QString &raw : {token, token.toUpper(), QStringLiteral("  ") + token + QStringLiteral("\t\n"),
                                   token.left(1).toUpper() + token.mid(1)})
        {
            bool stale = true;
            ASSERT_EQ(id(row.id), id(playback_backend::parseSetting(raw, &stale)));
            ASSERT_FALSE(stale);
        }
    }
}

TEST(PlaybackBackendPolicy, ParseSettingReadsEmptyUnknownOrGarbageAsAutoAndStale)
{
    const QStringList bad = {QString(), QStringLiteral(""), QStringLiteral("   "), QStringLiteral("opengl"), QStringLiteral("2"),
                             QStringLiteral("0"), QStringLiteral("cuda cpu"), QStringLiteral("cu da"), QStringLiteral("auto,cuda"),
                             QStringLiteral("CUDA!"), QStringLiteral("gpu")};
    for (const QString &raw : bad)
    {
        bool stale = false;
        ASSERT_EQ(id(Backend::Auto), id(playback_backend::parseSetting(raw, &stale)));
        ASSERT_TRUE(stale);
    }
    // a null stale pointer is allowed
    ASSERT_EQ(id(Backend::Cpu), id(playback_backend::parseSetting(QStringLiteral("cpu"), nullptr)));
    ASSERT_EQ(id(Backend::Auto), id(playback_backend::parseSetting(QStringLiteral("x"), nullptr)));
}

TEST(PlaybackBackendPolicy, ParseSettingValueReadsANonStringAsAutoAndStaleAndAMissingValueAsAuto)
{
    bool stale = false;
    ASSERT_EQ(id(Backend::Auto), id(playback_backend::parseSettingValue(QVariant(2), &stale)));
    ASSERT_TRUE(stale);
    stale = false;
    ASSERT_EQ(id(Backend::Auto), id(playback_backend::parseSettingValue(QVariant(true), &stale)));
    ASSERT_TRUE(stale);
    stale = false;
    ASSERT_EQ(id(Backend::Auto), id(playback_backend::parseSettingValue(QVariant(QStringList{QStringLiteral("cuda"), QStringLiteral("cpu")}), &stale)));
    ASSERT_TRUE(stale);
    stale = true;
    ASSERT_EQ(id(Backend::Auto), id(playback_backend::parseSettingValue(QVariant(), &stale)));   // missing key: the default
    ASSERT_FALSE(stale);
    stale = true;
    ASSERT_EQ(id(Backend::Cuda), id(playback_backend::parseSettingValue(QVariant(QStringLiteral("cuda")), &stale)));
    ASSERT_FALSE(stale);
    stale = true;
    ASSERT_EQ(id(Backend::Cpu), id(playback_backend::parseSettingValue(QVariant(QByteArray("CPU")), &stale)));
    ASSERT_FALSE(stale);
}

TEST(PlaybackBackendPolicy, ProbeNeededOnlyWhenTheSettingCanSelectCudaAndNothingOverridesIt)
{
    for (Backend s : {Backend::Auto, Backend::Cuda, Backend::Cpu})
    {
        for (Ov ov : {Ov::None, Ov::GpuFlag, Ov::ExternalEnv, Ov::Preset, Ov::Automation})
        {
            const bool expected = ov == Ov::None && s != Backend::Cpu;
            ASSERT_EQ(expected, playback_backend::probeNeeded(s, overridesOf(ov)));
        }
    }
    // every override field on its own suppresses the probe, alone and combined
    Overrides all;
    all.automationRun = all.gpuFlagOnCommandLine = all.externalGpuEnv = all.profilingPresetOn = true;
    ASSERT_FALSE(playback_backend::probeNeeded(Backend::Cuda, all));
}

TEST(PlaybackBackendPolicy, ResolveFullMatrixSettingByProbeByOverride)
{
    int cells = 0;
    for (Backend s : {Backend::Auto, Backend::Cuda, Backend::Cpu})
    {
        for (Probe::Cuda c : {Probe::Cuda::NotProbed, Probe::Cuda::Usable, Probe::Cuda::Unavailable, Probe::Cuda::Suppressed})
        {
            for (Ov ov : {Ov::None, Ov::GpuFlag, Ov::ExternalEnv, Ov::Preset, Ov::Automation})
            {
                const Expected e = expectedFor(s, c, ov);
                const Decision d = playback_backend::resolve(s, probeOf(c), overridesOf(ov));
                ASSERT_EQ(id(s), id(d.setting));
                ASSERT_EQ(id(e.effective), id(d.effective));
                ASSERT_EQ(e.managed, d.managed);
                ASSERT_EQ(e.applyBackend, d.applyCudaBackendEnv);
                ASSERT_EQ(e.applyPreset, d.applyProfilingPreset);
                ASSERT_EQ(e.fellBack, d.fellBack);
                ASSERT_QSTR_EQ(e.label, d.label);
                // adversary A3 (e901c6bf): a managed decision that applies nothing clears GUI-marked values it inherited
                ASSERT_EQ(e.managed && !e.applyBackend && !e.applyPreset, d.clearManagedBackendEnv);
                ASSERT_FALSE(d.reason.trimmed().isEmpty());
                // the backend env and the preset are never both applied
                ASSERT_FALSE(d.applyCudaBackendEnv && d.applyProfilingPreset);
                // nothing that is not CUDA ever applies a CUDA environment
                if (d.applyCudaBackendEnv) ASSERT_EQ(id(Backend::Cuda), id(d.effective));
                ++cells;
            }
        }
    }
    ASSERT_EQ(60, cells);
}

TEST(PlaybackBackendPolicy, AnExplicitGpuFlagOverridesAUsableCudaSetting)
{
    Overrides o;
    o.gpuFlagOnCommandLine = true;
    const Decision d = playback_backend::resolve(Backend::Cuda, probeOf(Probe::Cuda::Usable), o);
    ASSERT_FALSE(d.managed);
    ASSERT_FALSE(d.applyCudaBackendEnv);
    ASSERT_FALSE(d.applyProfilingPreset);
    ASSERT_QSTR_EQ(QStringLiteral("Command line"), d.label);
}

TEST(PlaybackBackendPolicy, TheProfilingPresetKeepsItsBaseBehaviourUnderEveryOtherOverride)
{
    // On the base the preset was applied in every normal-GUI start: with a --gpu-* flag, an external GPU env and an
    // MLVAPP_AUTOPLAY_SECONDS run alike. Its apply bit therefore equals "preset on" whatever else is set.
    for (int mask = 0; mask < 8; ++mask)
    {
        Overrides o;
        o.profilingPresetOn = true;
        o.automationRun = (mask & 1) != 0;
        o.gpuFlagOnCommandLine = (mask & 2) != 0;
        o.externalGpuEnv = (mask & 4) != 0;
        for (Backend s : {Backend::Auto, Backend::Cuda, Backend::Cpu})
        {
            const Decision d = playback_backend::resolve(s, probeOf(Probe::Cuda::NotProbed), o);
            ASSERT_TRUE(d.applyProfilingPreset);
            ASSERT_FALSE(d.applyCudaBackendEnv);
            if (o.automationRun)
            {
                ASSERT_QSTR_EQ(QString(), d.label);   // an automation run's label is unchanged
                ASSERT_FALSE(d.managed);
            }
            else
            {
                ASSERT_QSTR_EQ(QStringLiteral("CUDA (profiling preset)"), d.label);
                ASSERT_EQ(id(Backend::Cuda), id(d.effective));
            }
        }
    }
    // automation wins over the flag and the env for the label
    Overrides o;
    o.automationRun = o.gpuFlagOnCommandLine = o.externalGpuEnv = true;
    ASSERT_QSTR_EQ(QString(), playback_backend::resolve(Backend::Cuda, probeOf(Probe::Cuda::Usable), o).label);
    // the flag wins over the env for the label
    Overrides f;
    f.gpuFlagOnCommandLine = f.externalGpuEnv = true;
    ASSERT_QSTR_EQ(QStringLiteral("Command line"), playback_backend::resolve(Backend::Auto, probeOf(Probe::Cuda::Usable), f).label);
}

TEST(PlaybackBackendPolicy, AnUnavailableProbeNamesItsOwnReasonAndAnEmptyReasonStillReads)
{
    Probe p;
    p.cuda = Probe::Cuda::Unavailable;
    p.reason = QStringLiteral("igpu_recon_cuda.dll missing");
    ASSERT_QSTR_EQ(QStringLiteral("CPU (CUDA unavailable: igpu_recon_cuda.dll missing)"),
                   playback_backend::resolve(Backend::Cuda, p, Overrides()).label);
    p.reason = QStringLiteral("  ");
    ASSERT_QSTR_EQ(QStringLiteral("CPU (CUDA unavailable: unknown)"), playback_backend::resolve(Backend::Cuda, p, Overrides()).label);
    // a suppressed probe always reads as a GPU safe start, whatever reason it carries
    p.cuda = Probe::Cuda::Suppressed;
    p.reason = QStringLiteral("anything");
    ASSERT_QSTR_EQ(QStringLiteral("CPU (CUDA unavailable: GPU safe start)"), playback_backend::resolve(Backend::Cuda, p, Overrides()).label);
    ASSERT_QSTR_EQ(QStringLiteral("CPU (Auto: GPU safe start)"), playback_backend::resolve(Backend::Auto, p, Overrides()).label);
}

TEST(PlaybackBackendPolicy, ExternalGpuEnvIsAnyBackendVariableSetWithoutItsGuiManagedMarker)
{
    QMap<QByteArray, QByteArray> env;
    auto get = [&env](const char *name) { return env.value(QByteArray(name)); };
    ASSERT_FALSE(playback_backend::externalGpuEnvPresent(get));

    const QList<QByteArray> names = {"MLVAPP_EXPERIMENTAL_GL_WINDOW_VIEWPORT", "MLVAPP_EXPERIMENTAL_GPU_PROCESSING",
                                     "MLVAPP_GPU_PLAYBACK_RECON", "MLVAPP_GPU_PLAYBACK_RECON_BACKEND",
                                     "MLVAPP_EXPERIMENTAL_GPU_PLAYBACK_RECON_TEXTURE_PRESENT",
                                     "MLVAPP_EXPERIMENTAL_GPU_AMAZE_DEBAYER", "MLVAPP_EXPERIMENTAL_GPU_AMAZE_TEXTURE_PRESENT"};
    for (const QByteArray &name : names)
    {
        env.clear();
        env.insert(name, "1");
        ASSERT_TRUE(playback_backend::externalGpuEnvPresent(get));
        env.insert(name + "_GUI_MANAGED", "1");   // set by an earlier GUI apply: not the user's request
        ASSERT_FALSE(playback_backend::externalGpuEnvPresent(get));
        env.clear();
        env.insert(name, "");                     // set but empty: not a request
        ASSERT_FALSE(playback_backend::externalGpuEnvPresent(get));
    }
    // an unrelated variable is not a GPU request
    env.clear();
    env.insert("MLVAPP_PLAYBACK_QUALITY_MODE", "phase3_hq");
    env.insert("GOMP_SPINCOUNT", "0");
    ASSERT_FALSE(playback_backend::externalGpuEnvPresent(get));
    // a marker alone is nothing
    env.clear();
    env.insert("MLVAPP_GPU_PLAYBACK_RECON_GUI_MANAGED", "1");
    ASSERT_FALSE(playback_backend::externalGpuEnvPresent(get));
}

// adversary A4 (e901c6bf): every GPU request main.cpp honours (shouldPreferDesktopOpenGl / shouldShareOpenGlContexts) is an
// explicit request, the legacy widget viewport and the GPU bilinear debayer included. Auto with a usable CUDA device used to
// apply the CUDA bundle over MLVAPP_EXPERIMENTAL_GL_VIEWPORT=1 and swap the requested widget viewport for the GPU window.
TEST(PlaybackBackendPolicy, TheLegacyViewportAndTheGpuBilinearDebayerAreExplicitRequestsToo)
{
    QMap<QByteArray, QByteArray> env;
    auto get = [&env](const char *name) { return env.value(QByteArray(name)); };
    for (const QByteArray &name : {QByteArray("MLVAPP_EXPERIMENTAL_GL_VIEWPORT"), QByteArray("MLVAPP_EXPERIMENTAL_GPU_DEBAYER")})
    {
        env.clear();
        env.insert(name, "1");
        ASSERT_TRUE(playback_backend::externalGpuEnvPresent(get));
        Overrides o;
        o.externalGpuEnv = playback_backend::externalGpuEnvPresent(get);
        ASSERT_FALSE(playback_backend::probeNeeded(Backend::Auto, o));
        const Decision d = playback_backend::resolve(Backend::Auto, probeOf(Probe::Cuda::Usable), o);
        ASSERT_FALSE(d.applyCudaBackendEnv);
        ASSERT_QSTR_EQ(QStringLiteral("Environment"), d.label);
    }
    // the legacy viewport set by an earlier GUI apply (its marker present) is not the user's request
    env.clear();
    env.insert("MLVAPP_EXPERIMENTAL_GL_VIEWPORT", "1");
    env.insert("MLVAPP_EXPERIMENTAL_GL_VIEWPORT_GUI_MANAGED", "1");
    ASSERT_FALSE(playback_backend::externalGpuEnvPresent(get));
    // the detector covers every GPU variable main.cpp reads for the GL decisions
    const QString main = readRepoFile(QStringLiteral("platform/qt/main.cpp"));
    const int fn = main.indexOf(QStringLiteral("static bool shouldShareOpenGlContexts("));
    ASSERT_TRUE(fn > 0);
    const QString body = main.mid(fn, main.indexOf(QStringLiteral("\n}\n"), fn) - fn);
    int seen = 0;
    for (int at = body.indexOf(QStringLiteral("qEnvironmentVariableIsSet(\"")); at >= 0;
         at = body.indexOf(QStringLiteral("qEnvironmentVariableIsSet(\""), at + 1))
    {
        const int start = at + static_cast<int>(QStringLiteral("qEnvironmentVariableIsSet(\"").size());
        const QByteArray name = body.mid(start, body.indexOf(QLatin1Char('"'), start) - start).toLatin1();
        env.clear();
        env.insert(name, "1");
        ASSERT_TRUE(playback_backend::externalGpuEnvPresent(get));
        ++seen;
    }
    ASSERT_TRUE(seen >= 7);
}

TEST(PlaybackBackendPolicy, ManagedGpuEnvPresentSeesOnlyGuiMarkedValues)
{
    QMap<QByteArray, QByteArray> env;
    auto get = [&env](const char *name) { return env.value(QByteArray(name)); };
    ASSERT_FALSE(playback_backend::managedGpuEnvPresent(get));
    env.insert("MLVAPP_GPU_PLAYBACK_RECON", "1");
    ASSERT_FALSE(playback_backend::managedGpuEnvPresent(get));   // the user's own value
    env.insert("MLVAPP_GPU_PLAYBACK_RECON_GUI_MANAGED", "1");
    ASSERT_TRUE(playback_backend::managedGpuEnvPresent(get));
    env.clear();
    env.insert("MLVAPP_EXPERIMENTAL_GL_VIEWPORT_GUI_MANAGED", "1");
    ASSERT_TRUE(playback_backend::managedGpuEnvPresent(get));
}

// adversary A2 (e901c6bf): the macOS Intel workflow builds MLVApp.pro with Qt 5 and C++14 (MLVApp.pro: Qt 5 -> c++14). The
// header is included by the app, so it may use neither QVariant::metaType() (Qt 6) nor inline variables (C++17).
TEST(PlaybackBackendPolicy, ThePolicyHeaderStaysQt5AndCpp14Compatible)
{
    const QString header = readRepoFile(QStringLiteral("platform/qt/PlaybackBackendPolicy.h"));
    ASSERT_FALSE(header.contains(QStringLiteral("metaType()")));
    ASSERT_FALSE(header.contains(QStringLiteral("inline constexpr")));
    ASSERT_FALSE(header.contains(QStringLiteral("if constexpr")));
    ASSERT_FALSE(header.contains(QStringLiteral("std::optional")));
    ASSERT_FALSE(header.contains(QStringLiteral("std::string_view")));
    const QString backend = readRepoFile(QStringLiteral("platform/qt/PlaybackBackend.cpp"));
    ASSERT_FALSE(backend.contains(QStringLiteral("metaType()")));
    ASSERT_FALSE(backend.contains(QStringLiteral("inline constexpr")));
}

// advisory A5 (e901c6bf): a GPU safe start inherited from an earlier session is not a loss in this one.
TEST(PlaybackBackendPolicy, ASafeStartAtLaunchIsNotReadAsCudaLostThisSession)
{
    Overrides preset;
    preset.profilingPresetOn = true;
    Decision d = playback_backend::resolve(Backend::Auto, Probe(), preset);
    d.cudaSuppressedAtStart = true;
    ASSERT_QSTR_EQ(QStringLiteral("CPU (GPU safe start)"), playback_backend::sessionLabel(d, true));
    d.cudaSuppressedAtStart = false;
    ASSERT_QSTR_EQ(QStringLiteral("CPU (CUDA lost this session)"), playback_backend::sessionLabel(d, true));
    ASSERT_QSTR_EQ(QStringLiteral("CUDA (profiling preset)"), playback_backend::sessionLabel(d, false));
}

TEST(PlaybackBackendPolicy, SessionLabelReadsCudaLostOnlyForACudaDecisionWhoseCudaWasSuppressedThisSession)
{
    const Decision cudaAuto = playback_backend::resolve(Backend::Auto, probeOf(Probe::Cuda::Usable), Overrides());
    ASSERT_QSTR_EQ(QStringLiteral("CUDA (Auto)"), playback_backend::sessionLabel(cudaAuto, false));
    ASSERT_QSTR_EQ(QStringLiteral("CPU (CUDA lost this session)"), playback_backend::sessionLabel(cudaAuto, true));
    const Decision cuda = playback_backend::resolve(Backend::Cuda, probeOf(Probe::Cuda::Usable), Overrides());
    ASSERT_QSTR_EQ(QStringLiteral("CPU (CUDA lost this session)"), playback_backend::sessionLabel(cuda, true));
    Overrides preset;
    preset.profilingPresetOn = true;
    const Decision presetD = playback_backend::resolve(Backend::Cpu, probeOf(Probe::Cuda::NotProbed), preset);
    ASSERT_QSTR_EQ(QStringLiteral("CPU (CUDA lost this session)"), playback_backend::sessionLabel(presetD, true));
    // a CPU decision is unchanged by a suppression; an unmanaged one too
    const Decision cpu = playback_backend::resolve(Backend::Cpu, probeOf(Probe::Cuda::NotProbed), Overrides());
    ASSERT_QSTR_EQ(QStringLiteral("CPU"), playback_backend::sessionLabel(cpu, true));
    const Decision fell = playback_backend::resolve(Backend::Auto, probeOf(Probe::Cuda::Suppressed), Overrides());
    ASSERT_QSTR_EQ(QStringLiteral("CPU (Auto: GPU safe start)"), playback_backend::sessionLabel(fell, true));
    Overrides env;
    env.externalGpuEnv = true;
    ASSERT_QSTR_EQ(QStringLiteral("Environment"),
                   playback_backend::sessionLabel(playback_backend::resolve(Backend::Cuda, Probe(), env), true));
    // the default decision (no applyAtStartup ran: smoke, profile, batch) labels nothing
    ASSERT_QSTR_EQ(QString(), playback_backend::sessionLabel(Decision(), false));
    ASSERT_QSTR_EQ(QString(), playback_backend::sessionLabel(Decision(), true));
}

TEST(PlaybackBackendPolicy, MenuTextNamesWhatEachRowWouldDoThisMachine)
{
    using playback_backend::menuText;
    using playback_backend::rowFor;
    const Probe usable = probeOf(Probe::Cuda::Usable);
    const Probe unavailable = probeOf(Probe::Cuda::Unavailable);
    const Probe suppressed = probeOf(Probe::Cuda::Suppressed);
    const Probe notProbed = probeOf(Probe::Cuda::NotProbed);
    const Decision autoCuda = playback_backend::resolve(Backend::Auto, usable, Overrides());
    const Decision autoCpu = playback_backend::resolve(Backend::Auto, unavailable, Overrides());
    const Decision cudaFell = playback_backend::resolve(Backend::Cuda, unavailable, Overrides());
    const Decision cudaOk = playback_backend::resolve(Backend::Cuda, usable, Overrides());
    const Decision cpu = playback_backend::resolve(Backend::Cpu, notProbed, Overrides());

    ASSERT_QSTR_EQ(QStringLiteral("Auto (CUDA)"), menuText(rowFor(Backend::Auto), Backend::Auto, autoCuda, usable));
    ASSERT_QSTR_EQ(QStringLiteral("Auto (CPU)"), menuText(rowFor(Backend::Auto), Backend::Auto, autoCpu, unavailable));
    ASSERT_QSTR_EQ(QStringLiteral("Auto (CPU)"), menuText(rowFor(Backend::Auto), Backend::Cuda, cudaFell, suppressed));
    ASSERT_QSTR_EQ(QStringLiteral("Auto (checked at next start)"), menuText(rowFor(Backend::Auto), Backend::Cpu, cpu, notProbed));

    ASSERT_QSTR_EQ(QStringLiteral("CUDA"), menuText(rowFor(Backend::Cuda), Backend::Cuda, cudaOk, usable));
    ASSERT_QSTR_EQ(QStringLiteral("CUDA"), menuText(rowFor(Backend::Cuda), Backend::Auto, autoCuda, usable));
    ASSERT_QSTR_EQ(QStringLiteral("CUDA (no usable device: CPU in use)"), menuText(rowFor(Backend::Cuda), Backend::Cuda, cudaFell, unavailable));
    ASSERT_QSTR_EQ(QStringLiteral("CUDA"), menuText(rowFor(Backend::Cuda), Backend::Auto, autoCpu, unavailable));
    ASSERT_QSTR_EQ(QStringLiteral("CUDA (checked at next start)"), menuText(rowFor(Backend::Cuda), Backend::Cpu, cpu, notProbed));

    ASSERT_QSTR_EQ(QStringLiteral("CPU"), menuText(rowFor(Backend::Cpu), Backend::Cpu, cpu, notProbed));
    ASSERT_QSTR_EQ(QStringLiteral("CPU"), menuText(rowFor(Backend::Cpu), Backend::Auto, autoCuda, usable));
}

TEST(PlaybackBackendPolicy, TheCudaRowIsEnabledIffUsableNotProbedOrTheStoredChoice)
{
    using playback_backend::rowEnabled;
    using playback_backend::rowFor;
    for (Probe::Cuda c : {Probe::Cuda::NotProbed, Probe::Cuda::Usable, Probe::Cuda::Unavailable, Probe::Cuda::Suppressed})
    {
        for (Backend stored : {Backend::Auto, Backend::Cuda, Backend::Cpu})
        {
            const bool expected = c == Probe::Cuda::Usable || c == Probe::Cuda::NotProbed || stored == Backend::Cuda;
            ASSERT_EQ(expected, rowEnabled(rowFor(Backend::Cuda), stored, probeOf(c)));
            ASSERT_TRUE(rowEnabled(rowFor(Backend::Auto), stored, probeOf(c)));
            ASSERT_TRUE(rowEnabled(rowFor(Backend::Cpu), stored, probeOf(c)));
        }
    }
}

TEST(PlaybackBackendPolicy, TheSettingRoundTripsAsItsTokenAndAStaleValueReadsAutoAndStale)
{
    ReleaseGuard guard;
    const QString dir = freshDir();
    ASSERT_FALSE(automation_settings::isolate(dir).isEmpty());

    bool stale = true;
    ASSERT_EQ(id(Backend::Auto), id(playback_backend::readSetting(&stale)));   // missing key
    ASSERT_FALSE(stale);

    for (int i = 0; i < playback_backend::kRowCount; ++i)
    {
        const playback_backend::Row &row = playback_backend::kRows[i];
        playback_backend::writeSetting(row.id);
        {
            const std::unique_ptr<QSettings> raw = automation_settings::openAppSettings();
            ASSERT_QSTR_EQ(QString::fromLatin1(row.token), raw->value(QString::fromLatin1(playback_backend::kSettingsKey)).toString());
            // writeSetting writes only this key
            ASSERT_QSTR_EQ(QString::fromLatin1(playback_backend::kSettingsKey), raw->allKeys().join(QLatin1Char(',')));
        }
        stale = true;
        ASSERT_EQ(id(row.id), id(playback_backend::readSetting(&stale)));
        ASSERT_FALSE(stale);
    }

    for (const QVariant &bad : {QVariant(QStringLiteral("garbage")), QVariant(QStringLiteral("opengl")), QVariant(2), QVariant(QStringLiteral(""))})
    {
        {
            const std::unique_ptr<QSettings> raw = automation_settings::openAppSettings();
            raw->setValue(QString::fromLatin1(playback_backend::kSettingsKey), bad);
            raw->sync();
        }
        stale = false;
        ASSERT_EQ(id(Backend::Auto), id(playback_backend::readSetting(&stale)));
        ASSERT_TRUE(stale);
    }
    automation_settings::releaseForTest();
    ASSERT_TRUE(QDir(dir).removeRecursively());
}

// PlaybackBackend.cpp and main.cpp are app-only (not linked here): their wiring is pinned as source text.
TEST(PlaybackBackendWiring, MainAppliesTheBackendAfterTheDeviceLossBreakerAndBeforeTheGlDecisions)
{
    const QString main = readRepoFile(QStringLiteral("platform/qt/main.cpp"));
    const int breaker = main.indexOf(QStringLiteral("if (!batch && !trim_mlv) GpuDeviceLossBreaker::install();"));
    const int apply = main.indexOf(QStringLiteral("if (normal_gui) playback_backend::applyAtStartup(automationRun, hasGpuRelatedFlag(argc, argv));"));
    const int gl = main.indexOf(QStringLiteral("else if (shouldPreferDesktopOpenGl(argc, argv, batch, trim_mlv, profile_playback))"));
    const int share = main.indexOf(QStringLiteral("shouldShareOpenGlContexts(argc, argv, batch, trim_mlv);"));
    ASSERT_TRUE(breaker > 0);
    ASSERT_TRUE(apply > breaker);
    ASSERT_TRUE(gl > apply);
    ASSERT_TRUE(share > apply);
    ASSERT_EQ(1, static_cast<int>(main.count(QStringLiteral("playback_backend::applyAtStartup("))));
    // the preset is applied only through the backend decision now
    ASSERT_FALSE(main.contains(QStringLiteral("CrashForensics::applyCudaPlaybackProfilingEnvironment(true)")));
}

TEST(PlaybackBackendWiring, ApplyAtStartupMakesNoCudaCallWhenSuppressedAndLogsOneLine)
{
    const QString src = readRepoFile(QStringLiteral("platform/qt/PlaybackBackend.cpp"));
    const int suppressed = src.indexOf(QStringLiteral("llrpGpuCudaSuppressed()"));
    const int preload = src.indexOf(QStringLiteral("llrpGpuPlaybackReconPreloadBackend("));
    const int needed = src.indexOf(QStringLiteral("probeNeeded("));
    ASSERT_TRUE(needed > 0);
    ASSERT_TRUE(suppressed > needed);
    ASSERT_TRUE(preload > suppressed);
    ASSERT_EQ(1, static_cast<int>(src.count(QStringLiteral("llrpGpuPlaybackReconPreloadBackend("))));
    ASSERT_TRUE(src.contains(QStringLiteral("CrashForensics::applyCudaPlaybackProfilingEnvironment(true)")));
    ASSERT_TRUE(src.contains(QStringLiteral("CrashForensics::applyCudaPlaybackBackendEnvironment(true)")));
    ASSERT_EQ(1, static_cast<int>(src.count(QStringLiteral("\"playback_backend setting="))));
}

// adversary A1 (e901c6bf): accepting Performance Profiling with the preset unchecked called
// applyCudaPlaybackProfilingEnvironment(false), which stripped the backend rows this start's setting applied (the markers
// are shared), while the label still read CUDA. The dialog now goes through playback_backend::profilingPresetChanged, which
// restores them (pinned behaviourally in tests/pipeline/test_playback_backend_apply.cpp).
TEST(PlaybackBackendWiring, ThePerformanceProfilingDialogChangesThePresetThroughTheBackend)
{
    const QString mw = readRepoFile(QStringLiteral("platform/qt/MainWindow.cpp"));
    const int fn = mw.indexOf(QStringLiteral("void MainWindow::showPerformanceProfilingDialog"));
    ASSERT_TRUE(fn > 0);
    const QString body = mw.mid(fn, mw.indexOf(QStringLiteral("\n}\n"), fn) - fn);
    ASSERT_TRUE(body.contains(QStringLiteral("playback_backend::profilingPresetChanged( cudaEnabled );")));
    ASSERT_FALSE(body.contains(QStringLiteral("applyCudaPlaybackProfilingEnvironment")));
    // the user's "try the GPU again" still follows the preset change
    ASSERT_TRUE(body.indexOf(QStringLiteral("GpuDeviceLossBreaker::userReenableGpu();"))
                > body.indexOf(QStringLiteral("playback_backend::profilingPresetChanged( cudaEnabled );")));
    // no other caller in the app sets the preset environment outside the backend
    ASSERT_EQ(0, static_cast<int>(mw.count(QStringLiteral("applyCudaPlaybackProfilingEnvironment"))));
}

TEST(PlaybackBackendWiring, TheMenuIsBuiltFromTheRowTableAndOnlyPersists)
{
    const QString mw = readRepoFile(QStringLiteral("platform/qt/MainWindow.cpp"));
    const int menu = mw.indexOf(QStringLiteral("setObjectName( QStringLiteral( \"menuPlaybackBackend\" ) )"));
    ASSERT_TRUE(menu > 0);
    const int end = mw.indexOf(QStringLiteral("// PLAYBACK-BACKEND-SETTING-UI-1: end of the Playback Backend menu"), menu);
    ASSERT_TRUE(end > menu);
    const QString block = mw.mid(menu, end - menu);
    ASSERT_TRUE(block.contains(QStringLiteral("playback_backend::kRows")));
    ASSERT_TRUE(block.contains(QStringLiteral("playback_backend::writeSetting(")));
    ASSERT_TRUE(block.contains(QStringLiteral("takes effect at next start")));
    ASSERT_TRUE(block.contains(QStringLiteral("Active now: ")));
    // a mid-session change persists only: no environment, route or surface change
    ASSERT_FALSE(block.contains(QStringLiteral("qputenv")));
    ASSERT_FALSE(block.contains(QStringLiteral("applyCudaPlayback")));
    ASSERT_FALSE(block.contains(QStringLiteral("Backend::Cuda")));   // no row is named: the table is the only list
}
