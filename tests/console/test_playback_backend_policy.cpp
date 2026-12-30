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
#include <QRegularExpression>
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
    // b (deviation, see PlaybackBackendPolicy.h): the profiling preset, applied exactly as on the base. r10 (sol S4 on
    // da7f8727): its label and effective backend are the probe's observation, CUDA only when usable.
    if (ov == Ov::Preset)
    {
        if (cuda == Probe::Cuda::Usable) return { Backend::Cuda, true, false, true, false, QStringLiteral("CUDA (profiling preset)") };
        QString why = QStringLiteral("not probed");
        if (cuda == Probe::Cuda::Suppressed) why = QStringLiteral("GPU safe start");
        if (cuda == Probe::Cuda::Unavailable) why = QStringLiteral("backend load or create failed");
        return { Backend::Cpu, true, false, true, false, QStringLiteral("CPU recon (profiling preset: ") + why + QStringLiteral(")") };
    }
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
    ASSERT_EQ(4, playback_backend::kRowCount);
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
    ASSERT_EQ(4, tokens.size());
    ASSERT_EQ(4, ids.size());
    // the persisted tokens never change: a stored value from any build stays meaningful
    ASSERT_EQ(id(Backend::Auto), id(playback_backend::kRows[0].id));
    ASSERT_EQ(std::string("auto"), std::string(playback_backend::kRows[0].token));
    ASSERT_EQ(std::string("cuda"), std::string(playback_backend::rowFor(Backend::Cuda).token));
    ASSERT_EQ(std::string("opengl"), std::string(playback_backend::rowFor(Backend::OpenGl).token));
    ASSERT_EQ(std::string("cpu"), std::string(playback_backend::rowFor(Backend::Cpu).token));
    ASSERT_EQ(std::string("CUDA"), std::string(playback_backend::rowFor(Backend::Cuda).menuText));
    ASSERT_EQ(std::string("OpenGL (CPU Decode + GPU Display)"), std::string(playback_backend::rowFor(Backend::OpenGl).menuText));
    ASSERT_EQ(std::string("CPU"), std::string(playback_backend::rowFor(Backend::Cpu).menuText));
    ASSERT_EQ(std::string("Auto"), std::string(playback_backend::rowFor(Backend::Auto).menuText));
    ASSERT_FALSE(playback_backend::rowFor(Backend::Auto).needsCudaDevice);
    ASSERT_TRUE(playback_backend::rowFor(Backend::Cuda).needsCudaDevice);
    ASSERT_FALSE(playback_backend::rowFor(Backend::OpenGl).needsCudaDevice);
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
    const QStringList bad = {QString(), QStringLiteral(""), QStringLiteral("   "), QStringLiteral("vulkan"), QStringLiteral("metal"),
                             QStringLiteral("2"), QStringLiteral("0"), QStringLiteral("cuda cpu"), QStringLiteral("cu da"),
                             QStringLiteral("auto,cuda"), QStringLiteral("CUDA!"), QStringLiteral("gpu")};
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
    for (Backend s : {Backend::Auto, Backend::Cuda, Backend::OpenGl, Backend::Cpu})
    {
        for (Ov ov : {Ov::None, Ov::GpuFlag, Ov::ExternalEnv, Ov::Preset, Ov::Automation})
        {
            // r10 (sol S4): the preset's label names the observed backend, so a preset start probes whatever the setting
            const bool expected = (ov == Ov::None && (s == Backend::Auto || s == Backend::Cuda)) || ov == Ov::Preset;
            ASSERT_EQ(expected, playback_backend::probeNeeded(s, overridesOf(ov)));
            const bool expectedOpenGl = (ov == Ov::None && s == Backend::OpenGl);
            ASSERT_EQ(expectedOpenGl, playback_backend::openGlProbeNeeded(s, overridesOf(ov)));
        }
    }
    // Auto also probes OpenGL after a conclusive, non-suppressed/non-timed-out/non-lost CUDA miss
    ASSERT_TRUE(playback_backend::openGlProbeNeeded(Backend::Auto, Overrides(), probeOf(Probe::Cuda::Unavailable)));
    Probe notInstalled;
    notInstalled.cuda = Probe::Cuda::Unavailable;
    notInstalled.installed = 0;
    notInstalled.reason = QString::fromLatin1(playback_backend::kReasonNotInstalled);
    ASSERT_TRUE(playback_backend::openGlProbeNeeded(Backend::Auto, Overrides(), notInstalled));
    ASSERT_FALSE(playback_backend::openGlProbeNeeded(Backend::Auto, Overrides(), probeOf(Probe::Cuda::Usable)));
    ASSERT_FALSE(playback_backend::openGlProbeNeeded(Backend::Auto, Overrides(), probeOf(Probe::Cuda::Suppressed)));
    Probe timedOutProbe = notInstalled;
    timedOutProbe.reason = QString::fromLatin1(playback_backend::kReasonProbeTimedOut);
    ASSERT_FALSE(playback_backend::openGlProbeNeeded(Backend::Auto, Overrides(), timedOutProbe));
    Probe lostProbe = notInstalled;
    lostProbe.reason = QString::fromLatin1(playback_backend::kReasonLostInProbe);
    ASSERT_FALSE(playback_backend::openGlProbeNeeded(Backend::Auto, Overrides(), lostProbe));
    ASSERT_FALSE(playback_backend::openGlProbeNeeded(Backend::Cuda, Overrides(), notInstalled));
    ASSERT_FALSE(playback_backend::openGlProbeNeeded(Backend::Cpu, Overrides(), notInstalled));
    // an automation run never probes, alone and combined with every other field
    Overrides all;
    all.automationRun = all.gpuFlagOnCommandLine = all.externalGpuEnv = all.profilingPresetOn = true;
    ASSERT_FALSE(playback_backend::probeNeeded(Backend::Cuda, all));
    // the preset probes under a --gpu-* flag and an external GPU env too (it outranks both, as on the base)
    Overrides preset;
    preset.gpuFlagOnCommandLine = preset.externalGpuEnv = preset.profilingPresetOn = true;
    ASSERT_TRUE(playback_backend::probeNeeded(Backend::Cpu, preset));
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
            for (Probe::Cuda c : {Probe::Cuda::NotProbed, Probe::Cuda::Usable, Probe::Cuda::Unavailable, Probe::Cuda::Suppressed})
            {
                const Decision d = playback_backend::resolve(s, probeOf(c), o);
                ASSERT_TRUE(d.applyProfilingPreset);
                ASSERT_FALSE(d.applyCudaBackendEnv);
                if (o.automationRun)
                {
                    ASSERT_QSTR_EQ(QString(), d.label);   // an automation run's label is unchanged
                    ASSERT_FALSE(d.managed);
                }
                else if (c == Probe::Cuda::Usable)
                {
                    ASSERT_QSTR_EQ(QStringLiteral("CUDA (profiling preset)"), d.label);
                    ASSERT_EQ(id(Backend::Cuda), id(d.effective));
                }
                else
                {
                    // r10 (sol S4 on da7f8727): nothing usable observed, so the label never says CUDA
                    ASSERT_TRUE(d.label.startsWith(QStringLiteral("CPU recon (profiling preset: ")));
                    ASSERT_FALSE(d.label.contains(QStringLiteral("CUDA")));
                    ASSERT_EQ(id(Backend::Cpu), id(d.effective));
                }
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

// PLAYBACK-BACKEND-SETTING-UI-1 r18 (adversary 383db220:A4, card PLAYBACK-BACKEND-PRESET-LABEL-AMAZE-ROUTE-1): Playback/Backend=cpu
// with MLVAPP_GPU_EXPORT=1 (and _TRUSTED=1) resolved a managed "CPU" start while the raw worker's own switch ran CUDA recon into
// every displayed HQ Dual ISO frame. That switch, read as llrawproc reads it, is the user's explicit GPU request: the start is
// unmanaged ("Environment") for every setting. The oracle for "on" is llrawproc.c's llrawproc_env_truthy_value, whose four
// refused spellings are read from the source, so the two readers cannot drift apart.
TEST(PlaybackBackendPolicy, TheRawWorkersGpuExportSwitchIsAnExplicitRequestNeverACpuLabel)
{
    const QString lr = readRepoFile(QStringLiteral("src/mlv/llrawproc/llrawproc.c"));
    const int at = lr.indexOf(QStringLiteral("static int llrawproc_env_truthy_value(const char * v)"));
    ASSERT_TRUE(at > 0);
    const QString body = lr.mid(at, lr.indexOf(QStringLiteral("\n}\n"), at) - at);
    QStringList refused;
    QRegularExpressionMatchIterator it = QRegularExpression(QStringLiteral("strcmp\\(v, \"([^\"]*)\"\\) != 0")).globalMatch(body);
    while (it.hasNext()) refused << it.next().captured(1);
    ASSERT_QSTR_EQ(QStringLiteral("0|false|FALSE|False"), refused.join(QLatin1Char('|')));
    ASSERT_TRUE(lr.contains(QStringLiteral("return llrawproc_env_truthy_value(getenv(\"MLVAPP_GPU_EXPORT\"));")));
    const auto oracleOn = [&refused](const QByteArray &v) { return !v.isEmpty() && !refused.contains(QString::fromLatin1(v)); };
    const QList<QByteArray> values = {"", "0", "false", "FALSE", "False", "1", "2", "true", "yes", "on", "off", "no", "fAlSe",
                                      " 0", "0 ", "00", "-1", "x"};
    QMap<QByteArray, QByteArray> env;
    auto get = [&env](const char *name) { return env.value(QByteArray(name)); };
    int on = 0;
    for (const QByteArray &value : values)
    {
        env.clear();
        env.insert("MLVAPP_GPU_EXPORT", value);
        env.insert("MLVAPP_GPU_EXPORT_TRUSTED", "1");
        ASSERT_EQ(oracleOn(value), playback_backend::externalGpuEnvPresent(get));
        ASSERT_EQ(oracleOn(value), playback_backend::llrawprocEnvTruthy(value));
        if (!oracleOn(value)) continue;
        ++on;
        for (const Backend setting : {Backend::Cpu, Backend::Auto, Backend::Cuda})
        {
            Overrides o;
            o.externalGpuEnv = playback_backend::externalGpuEnvPresent(get);
            const Decision d = playback_backend::resolve(setting, probeOf(Probe::Cuda::Usable), o);
            ASSERT_FALSE(d.managed);
            ASSERT_FALSE(d.applyCudaBackendEnv);
            ASSERT_QSTR_EQ(QStringLiteral("Environment"), d.label);
        }
    }
    ASSERT_EQ(13, on);
    // _TRUSTED (or AMAZE) alone switches nothing on
    env.clear();
    env.insert("MLVAPP_GPU_EXPORT_TRUSTED", "1");
    ASSERT_FALSE(playback_backend::externalGpuEnvPresent(get));
    // the preset turned off under the switch reads the environment, not CPU (PlaybackBackend.cpp)
    const QString pb = readRepoFile(QStringLiteral("platform/qt/PlaybackBackend.cpp"));
    const int off = pb.indexOf(QStringLiteral("d.label = QStringLiteral( \"CPU (profiling preset turned off)\" );"));
    const int env2 = pb.indexOf(QStringLiteral("if( externalGpuEnvPresent( []( const char *name ) { return qgetenv( name ); } ) )"), off);
    ASSERT_TRUE(off > 0);
    ASSERT_TRUE(env2 > off);
    ASSERT_TRUE(pb.indexOf(QStringLiteral("d.label = QStringLiteral( \"Environment\" );"), env2) > env2);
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

// r8 (adversary A5 on 6242e41a): a request the override check hides as GUI-marked must be one a managed CPU start removes.
// The GUI never marks MLVAPP_EXPERIMENTAL_GPU_DEBAYER and the cleanup never removes it, so with a forged marker it stayed set
// under a managed CPU start and forced desktop GL and shared contexts. Over every request name, value and marker set: either
// the cleanup sees it (managedGpuEnvPresent) or it is the user's request (externalGpuEnvPresent), never neither. Every name the
// GUI manages is in CrashForensics' cleanup list with its marker.
TEST(PlaybackBackendPolicy, AGuiMarkerHidesOnlyARequestTheCpuStartRemoves)
{
    QMap<QByteArray, QByteArray> env;
    auto get = [&env](const char *name) { return env.value(QByteArray(name)); };
    env.insert("MLVAPP_EXPERIMENTAL_GPU_DEBAYER", "1");
    env.insert("MLVAPP_EXPERIMENTAL_GPU_DEBAYER_GUI_MANAGED", "1");
    ASSERT_TRUE(playback_backend::externalGpuEnvPresent(get));
    Overrides o;
    o.externalGpuEnv = playback_backend::externalGpuEnvPresent(get);
    const Decision d = playback_backend::resolve(Backend::Cpu, Probe(), o);
    ASSERT_FALSE(d.managed);
    ASSERT_QSTR_EQ(QStringLiteral("Environment"), d.label);

    const QString forensics = readRepoFile(QStringLiteral("platform/qt/CrashForensics.cpp"));
    int names = 0;
    for (const char *name : playback_backend::kExternalGpuRequestEnvNames)
    {
        ++names;
        env.clear();
        env.insert(QByteArray(name), "1");
        env.insert(QByteArray(name) + "_GUI_MANAGED", "1");
        const bool external = playback_backend::externalGpuEnvPresent(get);
        const bool managed = playback_backend::managedGpuEnvPresent(get);
        ASSERT_EQ(std::string(name) + (managed ? " cleared" : " request"), std::string(name) + (external ? " request" : " cleared"));
        ASSERT_EQ(std::string(name) + (playback_backend::guiManagesName(name) ? " listed" : " unlisted"),
                  std::string(name) + (forensics.contains(QStringLiteral("\"") + QString::fromLatin1(name) + QStringLiteral("_GUI_MANAGED\""))
                                           ? " listed" : " unlisted"));
    }
    ASSERT_EQ(9, names);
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

// advisory A5 (e901c6bf) and pass-2 A2 (10a55068): whether CUDA was lost IN THIS SESSION is the breaker's own record
// (GpuDeviceLossBreaker::sessionLost), never a flag copied at launch: a safe start lifted mid-session (the preset's "try the
// GPU again", a driver change) and followed by a real loss must read as lost.
TEST(PlaybackBackendPolicy, ASuppressionReadsAsLostOnlyWhenTheBreakerRecordedALossThisSession)
{
    Overrides preset;
    preset.profilingPresetOn = true;
    // r10 (sol S4): a preset session reads CUDA only on a usable probe, so the loss mapping starts from one
    const Decision d = playback_backend::resolve(Backend::Auto, probeOf(Probe::Cuda::Usable), preset);
    ASSERT_QSTR_EQ(QStringLiteral("CPU (GPU safe start)"), playback_backend::sessionLabel(d, true, false));
    ASSERT_QSTR_EQ(QStringLiteral("CPU (CUDA lost this session)"), playback_backend::sessionLabel(d, true, true));
    ASSERT_QSTR_EQ(QStringLiteral("CUDA (profiling preset)"), playback_backend::sessionLabel(d, false, true));
    ASSERT_QSTR_EQ(QStringLiteral("CUDA (profiling preset)"), playback_backend::sessionLabel(d, false, false));
    // the two-argument form is the card's: a suppression reads as a loss
    ASSERT_QSTR_EQ(QStringLiteral("CPU (CUDA lost this session)"), playback_backend::sessionLabel(d, true));
    // no launch-time copy exists to go stale
    ASSERT_FALSE(readRepoFile(QStringLiteral("platform/qt/PlaybackBackendPolicy.h")).contains(QStringLiteral("cudaSuppressedAtStart")));
}

// pass-2 A1 (10a55068): "is this value GUI-managed" must mean exactly what CrashForensics' unset means
// (envFlagEnabled(marker): non-empty after trimming and not 0 / false / off / no), or a marker of "0" read as managed was
// "cleared" by a call that removes nothing, leaving the CUDA bundle on under a CPU label.
TEST(PlaybackBackendPolicy, AGuiManagedMarkerUsesCrashForensicsTruthiness)
{
    for (const char *on : {"1", "yes", "true", "2", " 1 ", "ON"})
        ASSERT_TRUE(playback_backend::guiManagedMarkerSet(QByteArray(on)));
    for (const char *off : {"", " ", "0", "false", "FALSE", "off", " Off ", "no", "NO"})
        ASSERT_FALSE(playback_backend::guiManagedMarkerSet(QByteArray(off)));

    QMap<QByteArray, QByteArray> env;
    auto get = [&env](const char *name) { return env.value(QByteArray(name)); };
    for (const char *off : {"0", "false", "off", "no", " "})
    {
        env.clear();
        env.insert("MLVAPP_GPU_PLAYBACK_RECON", "1");
        env.insert("MLVAPP_GPU_PLAYBACK_RECON_GUI_MANAGED", off);
        ASSERT_TRUE(playback_backend::externalGpuEnvPresent(get));    // not managed, so it is the user's request
        ASSERT_FALSE(playback_backend::managedGpuEnvPresent(get));
    }
}

// pass-2 A4 (10a55068): a write the store refuses is reported, never "set ... takes effect at next start".
TEST(PlaybackBackendPolicy, WriteSettingReportsAStoreThatRefusesTheWrite)
{
    ReleaseGuard guard;
    const QString dir = freshDir();
    ASSERT_FALSE(automation_settings::isolate(dir).isEmpty());
    ASSERT_TRUE(playback_backend::writeSetting(Backend::Cuda));
    const QString ini = QDir(dir).filePath(QStringLiteral("MLVApp.ini"));
    ASSERT_TRUE(QFile::exists(ini));
    ASSERT_TRUE(QFile::setPermissions(ini, QFileDevice::ReadOwner | QFileDevice::ReadUser));   // read-only
    ASSERT_FALSE(playback_backend::writeSetting(Backend::Cpu));
    bool stale = true;
    ASSERT_EQ(id(Backend::Cuda), id(playback_backend::readSetting(&stale)));
    ASSERT_TRUE(QFile::setPermissions(ini, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ReadUser | QFileDevice::WriteUser));
    ASSERT_TRUE(playback_backend::writeSetting(Backend::Cpu));
    ASSERT_EQ(id(Backend::Cpu), id(playback_backend::readSetting(&stale)));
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
    // r2 (adversary A1, key3 H6 on d1312e56): the probe creates the backend the bundle pins, by name; the environment-resolved
    // preload (which an inherited MLVAPP_GPU_PLAYBACK_RECON_BACKEND / _RECON_BACKEND / _EXPORT_BACKEND steers) is not used
    const int preload = src.indexOf(QStringLiteral("llrpGpuPlaybackReconProbeBackend( CrashForensics::kCudaPlaybackReconBackendName, "));
    const int needed = src.indexOf(QStringLiteral("probeNeeded("));
    ASSERT_TRUE(needed > 0);
    // r10 (fable B1, sol S3 on da7f8727; adversary A3/A4 on 71e67f52): observeCuda checks, in order and with no I/O, the
    // session's timed-out latch and the suppression; then, on a thread of its own, the file check and (installed) the probe,
    // waited on until a fixed deadline; a result after the deadline is a timeout; "not installed" is read from the worker.
    // applyAtStartup calls it only when probeNeeded says so (otherwise the bounded file check alone)
    const int observe = src.indexOf(QStringLiteral("Probe observeCuda( bool runProbe )"));
    const int latch = src.indexOf(QStringLiteral("if( g_probeTimedOut.load() )"));
    // r13 (adversary pass 22 A1): the worker also carries the tests-only install check (setInstalledCheckForTesting)
    // r18 (adversary 383db220:A6): ...and the shared deadline, read before each blocking stage
    const int thread = src.indexOf(QStringLiteral("startDetached( [run, runProbe, installedCheck, deadline]() {"));
    const int installed = src.indexOf(
        QStringLiteral("const int installed = installedCheck ? installedCheck() : llrpGpuPlaybackReconBackendInstalled();"));
    // PLAYBACK-BACKEND-SETTING-UI-1 r16 (adversary pass 28 A1): the bound is the steady poll, never a wall-clock wait_until
    const int bounded = src.indexOf(QStringLiteral("const bool answered = steady_poll::waitSteadyPolled( [&run]() {"));
    ASSERT_EQ(0, static_cast<int>(src.count(QStringLiteral("wait_until("))));
    // r18 (adversary 383db220:A1): the poll alone judges lateness; no worker-stamped finishedAt is compared any more
    const int late = src.indexOf(QStringLiteral("if( !answered )"));
    ASSERT_EQ(0, static_cast<int>(src.count(QStringLiteral("finishedAt"))));
    const int notInstalled = src.indexOf(QStringLiteral("if( run->installed == 0 )"));
    ASSERT_TRUE(observe > 0);
    ASSERT_TRUE(latch > observe);
    ASSERT_TRUE(suppressed > latch);
    ASSERT_TRUE(thread > suppressed);
    ASSERT_TRUE(installed > thread);
    ASSERT_TRUE(preload > installed);
    ASSERT_TRUE(bounded > preload);
    ASSERT_TRUE(late > bounded);
    ASSERT_TRUE(notInstalled > late);
    ASSERT_EQ(1, static_cast<int>(src.count(QStringLiteral("llrpGpuPlaybackReconBackendInstalled("))));   // only inside the bound
    ASSERT_TRUE(src.indexOf(QStringLiteral("if( probeNeeded( setting, overrides ) ) probe = observeCuda( true );")) > notInstalled);
    ASSERT_EQ(1, static_cast<int>(src.count(QStringLiteral("llrpGpuPlaybackReconProbeBackend("))));
    ASSERT_EQ(0, static_cast<int>(src.count(QStringLiteral("llrpGpuPlaybackReconPreloadBackend("))));
    const QString cf = readRepoFile(QStringLiteral("platform/qt/CrashForensics.cpp"));
    ASSERT_TRUE(cf.contains(QStringLiteral("\"MLVAPP_GPU_PLAYBACK_RECON_BACKEND_GUI_MANAGED\", kCudaPlaybackReconBackendName }")));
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
    // r10 (adversary A5 on 71e67f52): the user's "try the GPU again" comes BEFORE the preset change, so the preset's
    // observation (its label) sees CUDA with the safe start already cleared
    ASSERT_TRUE(body.indexOf(QStringLiteral("GpuDeviceLossBreaker::userReenableGpu();")) > 0);
    ASSERT_TRUE(body.indexOf(QStringLiteral("GpuDeviceLossBreaker::userReenableGpu();"))
                < body.indexOf(QStringLiteral("playback_backend::profilingPresetChanged( cudaEnabled );")));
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
    ASSERT_TRUE(block.contains(QStringLiteral("if( !playback_backend::writeSetting( ")));   // pass-2 A4: a refused write is reported
    ASSERT_TRUE(block.contains(QStringLiteral("could not be saved")));
    ASSERT_TRUE(block.contains(QStringLiteral("takes effect at next start")));
    ASSERT_TRUE(block.contains(QStringLiteral("Active now: ")));
    // a mid-session change persists only: no environment, route or surface change
    ASSERT_FALSE(block.contains(QStringLiteral("qputenv")));
    ASSERT_FALSE(block.contains(QStringLiteral("applyCudaPlayback")));
    ASSERT_FALSE(block.contains(QStringLiteral("Backend::Cuda")));   // no row is named: the table is the only list
}

// r10 (sol S1 on da7f8727, the deferred packaging card WINDOWS-RELEASE-CUDA-DLL-PACKAGING-1): with no backend DLL in the
// application directory the CUDA row is disabled and reads "CUDA (not installed)" whether or not the probe ran and whatever is
// stored; Auto resolves to CPU and names the reason. sol S3: a probe that timed out is named too. An unknown install state
// (-1: an explicit DLL path, or nothing read) changes nothing.
TEST(PlaybackBackendPolicy, ANotInstalledBackendDisablesTheCudaRowAndAutoNamesTheReason)
{
    const playback_backend::Row &cuda = playback_backend::rowFor(Backend::Cuda);
    const playback_backend::Row &autoRow = playback_backend::rowFor(Backend::Auto);
    const playback_backend::Row &cpu = playback_backend::rowFor(Backend::Cpu);
    for (Probe::Cuda c : {Probe::Cuda::NotProbed, Probe::Cuda::Unavailable})
    {
        for (Backend stored : {Backend::Auto, Backend::Cuda, Backend::Cpu})
        {
            Probe p;
            p.cuda = c;
            p.installed = 0;
            if (c == Probe::Cuda::Unavailable) p.reason = QString::fromLatin1(playback_backend::kReasonNotInstalled);
            const Decision d = playback_backend::resolve(stored, p, Overrides());
            ASSERT_FALSE(playback_backend::rowEnabled(cuda, stored, p));
            ASSERT_QSTR_EQ(QStringLiteral("CUDA (not installed)"), playback_backend::menuText(cuda, stored, d, p));
            ASSERT_TRUE(playback_backend::rowEnabled(autoRow, stored, p));
            ASSERT_TRUE(playback_backend::rowEnabled(cpu, stored, p));
            if (c == Probe::Cuda::Unavailable && stored == Backend::Auto)
                ASSERT_QSTR_EQ(QStringLiteral("CPU (Auto: not installed)"), d.label);
            if (c == Probe::Cuda::Unavailable && stored == Backend::Cuda)
                ASSERT_QSTR_EQ(QStringLiteral("CPU (CUDA unavailable: not installed)"), d.label);
            ASSERT_FALSE(d.applyCudaBackendEnv);
        }
    }
    // the reason alone (an install state never read) is enough
    Probe reasonOnly;
    reasonOnly.cuda = Probe::Cuda::Unavailable;
    reasonOnly.reason = QStringLiteral("not installed");
    ASSERT_TRUE(playback_backend::backendNotInstalled(reasonOnly));
    ASSERT_FALSE(playback_backend::rowEnabled(cuda, Backend::Cuda, reasonOnly));
    // installed or unknown: the r1 rules stand
    for (int installed : {1, -1})
    {
        Probe p;
        p.installed = installed;
        ASSERT_FALSE(playback_backend::backendNotInstalled(p));
        ASSERT_TRUE(playback_backend::rowEnabled(cuda, Backend::Auto, p));   // not probed
        p.cuda = Probe::Cuda::Usable;
        ASSERT_TRUE(playback_backend::rowEnabled(cuda, Backend::Auto, p));
        p.cuda = Probe::Cuda::Unavailable;
        p.reason = QStringLiteral("backend load or create failed");
        ASSERT_FALSE(playback_backend::rowEnabled(cuda, Backend::Auto, p));
        ASSERT_TRUE(playback_backend::rowEnabled(cuda, Backend::Cuda, p));   // the stored choice stays selectable
        ASSERT_QSTR_EQ(QStringLiteral("CPU (Auto: no usable CUDA device)"), playback_backend::resolve(Backend::Auto, p, Overrides()).label);
    }
    // sol S3: a timed-out probe is named in the Auto label and the CUDA fallback label
    Probe timedOut;
    timedOut.cuda = Probe::Cuda::Unavailable;
    timedOut.installed = 1;
    timedOut.reason = QString::fromLatin1(playback_backend::kReasonProbeTimedOut);
    ASSERT_QSTR_EQ(QStringLiteral("CPU (Auto: probe timed out)"), playback_backend::resolve(Backend::Auto, timedOut, Overrides()).label);
    ASSERT_QSTR_EQ(QStringLiteral("CPU (CUDA unavailable: probe timed out)"), playback_backend::resolve(Backend::Cuda, timedOut, Overrides()).label);
}

TEST(PlaybackBackendPolicy, OpenGlBackendSelectsOpenGlWithHardwareGpuAndFailsClosedOtherwise)
{
    const playback_backend::Row &glRow = playback_backend::rowFor(Backend::OpenGl);
    ASSERT_TRUE(playback_backend::rowEnabled(glRow, Backend::Auto, Probe()));

    // Hardware OpenGL GPU usable (non-NVIDIA laptop/desktop: CUDA not installed)
    Probe usable;
    usable.cuda = Probe::Cuda::NotProbed;
    usable.installed = 0;
    usable.opengl = Probe::OpenGl::Usable;
    const Decision ok = playback_backend::resolve(Backend::OpenGl, usable, Overrides());
    ASSERT_TRUE(ok.managed);
    ASSERT_EQ(id(Backend::OpenGl), id(ok.effective));
    ASSERT_TRUE(ok.applyOpenGlBackendEnv);
    ASSERT_FALSE(ok.applyCudaBackendEnv);
    ASSERT_FALSE(ok.applyProfilingPreset);
    ASSERT_FALSE(ok.fellBack);
    ASSERT_FALSE(ok.clearManagedBackendEnv);
    ASSERT_QSTR_EQ(QStringLiteral("OpenGL"), ok.label);
    ASSERT_QSTR_EQ(QStringLiteral("OpenGL (CPU Decode + GPU Display)"),
                   playback_backend::menuText(glRow, Backend::OpenGl, ok, usable));
    // Mid-session GPU loss or safe start suppression turns the session label back to CPU
    ASSERT_QSTR_EQ(QStringLiteral("OpenGL"), playback_backend::sessionLabel(ok, false, false));
    ASSERT_QSTR_EQ(QStringLiteral("CPU (OpenGL lost this session)"), playback_backend::sessionLabel(ok, true, true));
    ASSERT_QSTR_EQ(QStringLiteral("CPU (GPU safe start)"), playback_backend::sessionLabel(ok, true, false));

    // Software renderer or missing hardware GPU -> fail closed to CPU
    Probe noHw;
    noHw.opengl = Probe::OpenGl::Unavailable;
    noHw.openglReason = QString::fromLatin1(playback_backend::kReasonNoHardwareOpenGl);
    const Decision fb = playback_backend::resolve(Backend::OpenGl, noHw, Overrides());
    ASSERT_TRUE(fb.managed);
    ASSERT_EQ(id(Backend::Cpu), id(fb.effective));
    ASSERT_FALSE(fb.applyOpenGlBackendEnv);
    ASSERT_FALSE(fb.applyCudaBackendEnv);
    ASSERT_TRUE(fb.fellBack);
    ASSERT_TRUE(fb.clearManagedBackendEnv);
    ASSERT_QSTR_EQ(QStringLiteral("CPU (OpenGL unavailable: no hardware OpenGL GPU)"), fb.label);
    ASSERT_QSTR_EQ(QStringLiteral("OpenGL (CPU Decode + GPU Display) (unavailable: CPU in use)"),
                   playback_backend::menuText(glRow, Backend::OpenGl, fb, noHw));

    // GPU safe start suppresses OpenGL too
    Probe suppressed;
    suppressed.opengl = Probe::OpenGl::Suppressed;
    const Decision sup = playback_backend::resolve(Backend::OpenGl, suppressed, Overrides());
    ASSERT_EQ(id(Backend::Cpu), id(sup.effective));
    ASSERT_TRUE(sup.fellBack);
    ASSERT_FALSE(sup.applyOpenGlBackendEnv);
    ASSERT_QSTR_EQ(QStringLiteral("CPU (OpenGL unavailable: GPU safe start)"), sup.label);

    Probe cudaSuppressed;
    cudaSuppressed.cuda = Probe::Cuda::Suppressed;
    cudaSuppressed.opengl = Probe::OpenGl::Usable;
    const Decision sup2 = playback_backend::resolve(Backend::OpenGl, cudaSuppressed, Overrides());
    ASSERT_EQ(id(Backend::Cpu), id(sup2.effective));
    ASSERT_TRUE(sup2.fellBack);
    ASSERT_FALSE(sup2.applyOpenGlBackendEnv);
    ASSERT_QSTR_EQ(QStringLiteral("CPU (OpenGL unavailable: GPU safe start)"), sup2.label);
}

TEST(PlaybackBackendPolicy, AutoPrefersCudaWhenUsableAndFallsBackToOpenGlOnlyWhenHardwareGlIsUsable)
{
    const playback_backend::Row &autoRow = playback_backend::rowFor(Backend::Auto);

    // Zero regression on NVIDIA CUDA hosts: CUDA wins over OpenGL
    Probe both;
    both.cuda = Probe::Cuda::Usable;
    both.opengl = Probe::OpenGl::Usable;
    const Decision cudaWin = playback_backend::resolve(Backend::Auto, both, Overrides());
    ASSERT_EQ(id(Backend::Cuda), id(cudaWin.effective));
    ASSERT_TRUE(cudaWin.applyCudaBackendEnv);
    ASSERT_FALSE(cudaWin.applyOpenGlBackendEnv);
    ASSERT_QSTR_EQ(QStringLiteral("CUDA (Auto)"), cudaWin.label);
    ASSERT_QSTR_EQ(QStringLiteral("Auto (CUDA)"), playback_backend::menuText(autoRow, Backend::Auto, cudaWin, both));

    // Non-NVIDIA host (CUDA unavailable / not installed) + hardware OpenGL usable -> OpenGL (Auto)
    Probe nonNvidia;
    nonNvidia.cuda = Probe::Cuda::Unavailable;
    nonNvidia.installed = 0;
    nonNvidia.reason = QString::fromLatin1(playback_backend::kReasonNotInstalled);
    nonNvidia.opengl = Probe::OpenGl::Usable;
    const Decision glFallback = playback_backend::resolve(Backend::Auto, nonNvidia, Overrides());
    ASSERT_EQ(id(Backend::OpenGl), id(glFallback.effective));
    ASSERT_TRUE(glFallback.applyOpenGlBackendEnv);
    ASSERT_FALSE(glFallback.applyCudaBackendEnv);
    ASSERT_FALSE(glFallback.clearManagedBackendEnv);
    ASSERT_QSTR_EQ(QStringLiteral("OpenGL (Auto)"), glFallback.label);
    ASSERT_QSTR_EQ(QStringLiteral("Auto (OpenGL)"), playback_backend::menuText(autoRow, Backend::Auto, glFallback, nonNvidia));

    // GPU safe start, CUDA probe timeout, or device loss during probe never silently routes to OpenGL
    Probe safeStart = nonNvidia;
    safeStart.cuda = Probe::Cuda::Suppressed;
    ASSERT_EQ(id(Backend::Cpu), id(playback_backend::resolve(Backend::Auto, safeStart, Overrides()).effective));
    Probe timedOut = nonNvidia;
    timedOut.reason = QString::fromLatin1(playback_backend::kReasonProbeTimedOut);
    ASSERT_EQ(id(Backend::Cpu), id(playback_backend::resolve(Backend::Auto, timedOut, Overrides()).effective));
    Probe lostInProbe = nonNvidia;
    lostInProbe.reason = QString::fromLatin1(playback_backend::kReasonLostInProbe);
    ASSERT_EQ(id(Backend::Cpu), id(playback_backend::resolve(Backend::Auto, lostInProbe, Overrides()).effective));

    // Platform-specific OpenGL unavailability (e.g. macOS lacks 3.3 Compatibility Profile):
    // Auto stays on CPU and explicit OpenGL fails closed with the platform reason.
    Probe macOsUnsupported = nonNvidia;
    macOsUnsupported.opengl = Probe::OpenGl::Unavailable;
    macOsUnsupported.openglReason = QStringLiteral("OpenGL 3.3 Compatibility unsupported on macOS");
    const Decision autoMac = playback_backend::resolve(Backend::Auto, macOsUnsupported, Overrides());
    ASSERT_EQ(id(Backend::Cpu), id(autoMac.effective));
    ASSERT_FALSE(autoMac.applyOpenGlBackendEnv);
    const Decision explicitMac = playback_backend::resolve(Backend::OpenGl, macOsUnsupported, Overrides());
    ASSERT_EQ(id(Backend::Cpu), id(explicitMac.effective));
    ASSERT_TRUE(explicitMac.fellBack);
    ASSERT_QSTR_EQ(QStringLiteral("CPU (OpenGL unavailable: OpenGL 3.3 Compatibility unsupported on macOS)"),
                   explicitMac.label);
}

TEST(PlaybackBackendPolicy, OpenGlDisplayShaderEligibilityRejectsSoftwareBelow33SuppressedAndCompileFailure)
{
    ASSERT_TRUE(playback_backend::openGlDisplayShaderEligible(3, 3, false, false, true));
    ASSERT_TRUE(playback_backend::openGlDisplayShaderEligible(4, 6, false, false, true));
    ASSERT_EQ(std::string(""), std::string(playback_backend::openGlDisplayShaderRefusalReason(4, 5, false, false, true)));

    ASSERT_FALSE(playback_backend::openGlDisplayShaderEligible(4, 6, true, false, true));
    ASSERT_EQ(std::string("software_renderer"), std::string(playback_backend::openGlDisplayShaderRefusalReason(4, 6, true, false, true)));

    for (const std::pair<int, int> &ver : {std::pair<int, int>{0, 0}, {2, 1}, {3, 0}, {3, 1}, {3, 2}})
    {
        ASSERT_FALSE(playback_backend::openGlDisplayShaderEligible(ver.first, ver.second, false, false, true));
        ASSERT_EQ(std::string("opengl_below_3_3"),
                  std::string(playback_backend::openGlDisplayShaderRefusalReason(ver.first, ver.second, false, false, true)));
    }

    ASSERT_FALSE(playback_backend::openGlDisplayShaderEligible(4, 6, false, true, true));
    ASSERT_EQ(std::string("gpu_suppressed"), std::string(playback_backend::openGlDisplayShaderRefusalReason(4, 6, false, true, true)));

    ASSERT_FALSE(playback_backend::openGlDisplayShaderEligible(4, 6, false, false, false));
    ASSERT_EQ(std::string("shader_compile_failed"), std::string(playback_backend::openGlDisplayShaderRefusalReason(4, 6, false, false, false)));

    // Core Profile contexts (without VAO / GLSL 110 compatibility) are refused even at GL >= 3.3;
    // CompatibilityProfile and NoProfile (isCoreProfile=false) are accepted.
    ASSERT_FALSE(playback_backend::openGlDisplayShaderEligible(3, 3, false, false, true, true));
    ASSERT_FALSE(playback_backend::openGlDisplayShaderEligible(4, 6, false, false, true, true));
    ASSERT_EQ(std::string("core_profile_unsupported"),
              std::string(playback_backend::openGlDisplayShaderRefusalReason(4, 6, false, false, true, true)));
    ASSERT_TRUE(playback_backend::openGlDisplayShaderEligible(3, 3, false, false, true, false));
    ASSERT_TRUE(playback_backend::openGlDisplayShaderEligible(4, 6, false, false, true, false));
}

TEST(PlaybackBackendPolicy, CpuPrepSkipForOpenGlRgb16FailsClosedOnScopesCaptureRefusedStageOrUnreadyWindow)
{
    ASSERT_TRUE(playback_backend::canSkipCpuPrepForOpenGlRgb16Display(true, true, true, true, false, false));
    ASSERT_FALSE(playback_backend::canSkipCpuPrepForOpenGlRgb16Display(false, true, true, true, false, false));
    ASSERT_FALSE(playback_backend::canSkipCpuPrepForOpenGlRgb16Display(true, false, true, true, false, false));
    ASSERT_FALSE(playback_backend::canSkipCpuPrepForOpenGlRgb16Display(true, true, false, true, false, false));
    ASSERT_FALSE(playback_backend::canSkipCpuPrepForOpenGlRgb16Display(true, true, true, false, false, false));
    ASSERT_FALSE(playback_backend::canSkipCpuPrepForOpenGlRgb16Display(true, true, true, true, true, false));
    ASSERT_FALSE(playback_backend::canSkipCpuPrepForOpenGlRgb16Display(true, true, true, true, false, true));
}

TEST(PlaybackBackendPolicy, GpuWindowMustRestoreCpuViewCoversContextValiditySoftwareAndGlVersion)
{
    // Unexposed windows have not created their GL context yet: never prematurely restore.
    ASSERT_FALSE(playback_backend::gpuWindowMustRestoreCpuView(false, false, false, 0, 0, true, true, true));
    ASSERT_FALSE(playback_backend::gpuWindowMustRestoreCpuView(false, false, false, 0, 0, false, false, false));

    // Exposed window with no valid GL context or failed passthrough shader ALWAYS restores CPU view.
    ASSERT_TRUE(playback_backend::gpuWindowMustRestoreCpuView(true, false, false, 0, 0, false, false, false));
    ASSERT_TRUE(playback_backend::gpuWindowMustRestoreCpuView(true, false, false, 4, 6, false, false, true));
    ASSERT_TRUE(playback_backend::gpuWindowMustRestoreCpuView(true, true, true, 4, 6, false, true, false));
    ASSERT_TRUE(playback_backend::gpuWindowMustRestoreCpuView(true, true, true, 4, 6, false, true, true));

    // Hardware OpenGL 3.3+ with valid context and passthrough program stays on GL window.
    ASSERT_FALSE(playback_backend::gpuWindowMustRestoreCpuView(true, true, true, 3, 3, false, false, true));
    ASSERT_FALSE(playback_backend::gpuWindowMustRestoreCpuView(true, true, true, 4, 6, false, false, true));
    // Exposed + valid context before initializeGL runs yet: stay on GL window until initialized.
    ASSERT_FALSE(playback_backend::gpuWindowMustRestoreCpuView(true, true, false, 0, 0, false, false, true));

    // When hardware GL is required (hybrid OpenGL session), software renderer or GL < 3.3 restores CPU view.
    ASSERT_TRUE(playback_backend::gpuWindowMustRestoreCpuView(true, true, true, 4, 6, true, false, true));
    ASSERT_TRUE(playback_backend::gpuWindowMustRestoreCpuView(true, true, true, 3, 2, false, false, true));
    ASSERT_TRUE(playback_backend::gpuWindowMustRestoreCpuView(true, true, true, 2, 1, false, false, true));

    // Non-hybrid explicit GL window sessions keep software GL working when context & passthrough shader are valid.
    ASSERT_FALSE(playback_backend::gpuWindowMustRestoreCpuView(true, true, true, 4, 5, true, false, false));
    ASSERT_FALSE(playback_backend::gpuWindowMustRestoreCpuView(true, true, true, 2, 1, false, false, false));

    // Core Profile contexts ALWAYS restore CPU view once initialized (client vertex arrays fail without VAO).
    ASSERT_TRUE(playback_backend::gpuWindowMustRestoreCpuView(true, true, true, 3, 3, false, false, true, true));
    ASSERT_TRUE(playback_backend::gpuWindowMustRestoreCpuView(true, true, true, 4, 6, false, false, false, true));
    ASSERT_FALSE(playback_backend::gpuWindowMustRestoreCpuView(true, true, true, 3, 3, false, false, true, false));
}

TEST(PlaybackBackendPolicy, CpuFallbackDisplayTargetSizeMatchesZoomFitAnamorphicAndNativeGeometry)
{
    auto assertSize = [](int w, int h, const QSize &actual) {
        ASSERT_EQ(w, actual.width());
        ASSERT_EQ(h, actual.height());
    };
    // Zoom-to-fit scales to sceneWidth x sceneHeight * DPR (truncated to match MainWindow::buildPlaybackPrepResult).
    assertSize(1920, 1080, playback_backend::cpuFallbackDisplayTargetSize(3840, 2160, 1280, 720, true, 1.5, 1.0, 1.0));
    assertSize(1921, 1081, playback_backend::cpuFallbackDisplayTargetSize(3840, 2160, 1281, 721, true, 1.5, 1.0, 1.0));
    assertSize(1280, 720, playback_backend::cpuFallbackDisplayTargetSize(3840, 2160, 1280, 720, true, 1.0, 2.0, 1.0));
    // Non-zoom-fit with anamorphic stretch scales to de-squeezed sceneWidth x sceneHeight.
    assertSize(2880, 1080, playback_backend::cpuFallbackDisplayTargetSize(1440, 1080, 2880, 1080, false, 1.0, 2.0, 1.0));
    assertSize(1920, 1440, playback_backend::cpuFallbackDisplayTargetSize(1920, 1080, 1920, 1440, false, 2.0, 1.0, 1.333));
    // Non-zoom-fit with 1:1 stretch keeps native source dimensions.
    assertSize(1920, 1080, playback_backend::cpuFallbackDisplayTargetSize(1920, 1080, 960, 540, false, 1.0, 1.0, 1.0));
    // Invalid source dimensions return empty size.
    ASSERT_FALSE(playback_backend::cpuFallbackDisplayTargetSize(0, 1080, 1280, 720, true, 1.0, 1.0, 1.0).isValid());
}

TEST(PlaybackBackendPolicy, GpuWindowSuspendsForZoomOnlyWhenZoomFitOffAndNotPermanentlyRestored)
{
    ASSERT_FALSE(playback_backend::gpuWindowShouldSuspendForZoom(true, false));
    ASSERT_TRUE(playback_backend::gpuWindowShouldSuspendForZoom(false, false));
    ASSERT_FALSE(playback_backend::gpuWindowShouldSuspendForZoom(false, true));
    ASSERT_FALSE(playback_backend::gpuWindowShouldSuspendForZoom(true, true));
}

TEST(PlaybackBackendWiring, HybridOpenGlDisplayWiringIsConnectedEndToEnd)
{
    const QString cf = readRepoFile(QStringLiteral("platform/qt/CrashForensics.cpp"));
    ASSERT_TRUE(cf.contains(QStringLiteral("void applyOpenGlPlaybackBackendEnvironment(bool enabled)")));
    ASSERT_TRUE(cf.contains(QStringLiteral("kOpenGlPlaybackDisplayFlags")));

    const QString pb = readRepoFile(QStringLiteral("platform/qt/PlaybackBackend.cpp"));
    ASSERT_TRUE(pb.contains(QStringLiteral("if( openGlProbeNeeded( setting, overrides, probe ) ) observeOpenGl( &probe );")));
    ASSERT_TRUE(pb.contains(QStringLiteral("CrashForensics::applyOpenGlPlaybackBackendEnvironment(true)")));
    ASSERT_TRUE(pb.contains(QStringLiteral("CrashForensics::applyOpenGlPlaybackBackendEnvironment( true )")));
    ASSERT_TRUE(pb.contains(QStringLiteral("void noteOpenGlDisplayFallbackToCpu( const QString &reason )")));
    ASSERT_TRUE(pb.contains(QStringLiteral("if( !hw.unavailableReason.trimmed().isEmpty() )")));

    const QString cardId = readRepoFile(QStringLiteral("platform/qt/GpuCardIdentity.cpp"));
    ASSERT_TRUE(cardId.contains(QStringLiteral("#elif defined(__APPLE__)")));
    ASSERT_TRUE(cardId.contains(QStringLiteral("OpenGL 3.3 Compatibility unsupported on macOS")));

    const QString vp = readRepoFile(QStringLiteral("platform/qt/GpuDisplayViewport.cpp"));
    ASSERT_TRUE(vp.contains(QStringLiteral("if ( allowGlWindowRouting && imageData && width > 0 && height > 0 )")));
    ASSERT_TRUE(vp.contains(QStringLiteral("GpuDisplayWindow::presentRgb16IfActive(imageData, width, height, options, effectiveDisplaySize)")));
    ASSERT_TRUE(vp.contains(QStringLiteral("GpuDisplayWindow::presentImageIfActive(image, effectiveDisplaySize, options.presentationSerial)")));

    const QString win = readRepoFile(QStringLiteral("platform/qt/GpuDisplayWindow.cpp"));
    ASSERT_TRUE(win.contains(QStringLiteral("fmt.setVersion(3, 3);")));
    ASSERT_TRUE(win.contains(QStringLiteral("fmt.setProfile(QSurfaceFormat::CompatibilityProfile);")));
    ASSERT_TRUE(win.contains(QStringLiteral("currentFormat.profile() == QSurfaceFormat::CoreProfile")));
    ASSERT_TRUE(win.contains(QStringLiteral("bool GpuDisplayWindow::presentRgb16IfActive(")));
    ASSERT_TRUE(win.contains(QStringLiteral("void GpuDisplayWindow::setSuspendedForZoom(bool suspended)")));
    ASSERT_TRUE(win.contains(QStringLiteral("const bool explicitDisplaySize = displaySize.width() > 0 && displaySize.height() > 0;")));
    ASSERT_TRUE(win.contains(QStringLiteral("if ( !glContext || !isValid() || !isExposed() ) return false;")));
    ASSERT_TRUE(win.contains(QStringLiteral("if ( QOpenGLContext::currentContext() != glContext )")));
    ASSERT_TRUE(win.contains(QStringLiteral("const GLenum uploadError = glGetError();")));
    ASSERT_TRUE(win.contains(QStringLiteral("playback_backend::openGlDisplayShaderRefusalReason(")));
    ASSERT_TRUE(win.contains(QStringLiteral("gpuPreviewProcessingDisplayShaderRefusedStages(options.previewProcessing)")));
    ASSERT_TRUE(win.contains(QStringLiteral("bool GpuDisplayWindow::shouldFailClosedToCpuView() const")));
    ASSERT_TRUE(win.contains(QStringLiteral("void GpuDisplayWindow::scheduleFailClosedToCpuView()")));
    ASSERT_TRUE(win.contains(QStringLiteral("g_activeWindow.compare_exchange_strong(expected, nullptr")));
    ASSERT_TRUE(win.contains(QStringLiteral("void GpuDisplayWindow::exposeEvent(QExposeEvent *event)")));
    ASSERT_TRUE(win.contains(QStringLiteral("void GpuDisplayWindow::restoreReplacedView()")));
    ASSERT_TRUE(win.contains(QStringLiteral("emit cpuViewRestored(reason);")));
    ASSERT_TRUE(win.contains(QStringLiteral("playback_backend::gpuWindowMustRestoreCpuView(")));
    // Deadlock pin: scheduleFailClosedToCpuView() must NEVER lock g_activeMutex (can be called from paintGL).
    const int schedStart = win.indexOf(QStringLiteral("void GpuDisplayWindow::scheduleFailClosedToCpuView()"));
    const int schedEnd = win.indexOf(QStringLiteral("void GpuDisplayWindow::restoreReplacedView()"), schedStart);
    ASSERT_TRUE(schedStart > 0 && schedEnd > schedStart);
    const QString schedBody = win.mid(schedStart, schedEnd - schedStart);
    ASSERT_FALSE(schedBody.contains(QStringLiteral("QMutexLocker")));
    ASSERT_FALSE(schedBody.contains(QStringLiteral("g_activeMutex.lock")));

    const QString mw = readRepoFile(QStringLiteral("platform/qt/MainWindow.cpp"));
    ASSERT_TRUE(mw.contains(QStringLiteral("playback_backend::canSkipCpuPrepForOpenGlRgb16Display(")));
    ASSERT_TRUE(mw.contains(QStringLiteral("playback_backend::cpuFallbackDisplayTargetSize(")));
    ASSERT_TRUE(mw.contains(QStringLiteral("playback_backend::noteOpenGlDisplayFallbackToCpu( reason );")));
    ASSERT_TRUE(mw.contains(QStringLiteral("&GpuDisplayWindow::cpuViewRestored")));
    ASSERT_TRUE(mw.contains(QStringLiteral("task.openGlRgb16ShaderEligible")));
    ASSERT_TRUE(mw.contains(QStringLiteral("suppressHybridRgb16ForCapture")));
    ASSERT_TRUE(mw.contains(QStringLiteral("captureS6DisplayImageIfRequested();")));
    ASSERT_TRUE(mw.contains(QStringLiteral("bool fallbackZebrasApplied = false;")));
    ASSERT_TRUE(mw.contains(QStringLiteral("GpuDisplayWindow::setRequireHardwareGlIfActive( true );")));
    ASSERT_TRUE(mw.contains(QStringLiteral("!( openGlHybridDisplaySessionActive() && GpuDisplayWindow::previewProcessingShaderRefusedIfActive() )")));
    // Thread-safety pin: buildPlaybackPrepResult (background worker) must NEVER call GpuDisplayWindow directly
    const int prepStart = mw.indexOf(QStringLiteral("MainWindow::PlaybackPrepResult MainWindow::buildPlaybackPrepResult("));
    ASSERT_TRUE(prepStart > 0);
    const int prepEnd = mw.indexOf(QStringLiteral("void MainWindow::playbackPrepThreadLoop("), prepStart);
    ASSERT_TRUE(prepEnd > prepStart);
    ASSERT_FALSE(mw.mid(prepStart, prepEnd - prepStart).contains(QStringLiteral("GpuDisplayWindow::")));
}
