/*!
 * \file GpuDeviceLossBreaker.cpp
 * \brief GPU device-loss self-healing (GPU-DEVICE-LOSS-SELF-HEAL-1). See
 *        GpuDeviceLossBreaker.h; the rules live in GpuDeviceLossBreakerCore.h.
 */
#include "GpuDeviceLossBreaker.h"
#include "GpuDeviceLossBreakerCore.h"
#include "AutomationSettings.h"
#include "GpuCardIdentity.h"

#include "../../src/mlv/llrawproc/llrawproc.h"

#include <QByteArray>
#include <QCoreApplication>
#include <QDateTime>
#include <QMetaObject>
#include <QSettings>
#include <QStringList>

#include <atomic>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

namespace GpuDeviceLossBreaker {

namespace {

namespace core = GpuDeviceLossBreakerCore;

/* Any thread. */
std::atomic<bool> g_sessionLoss{false};
std::atomic<int> g_sessionLossCode{0};
std::atomic<bool> g_startedSafe{false};
/* PLAYBACK-BACKEND-SETTING-UI-1 r4: the session loss whose GUI-thread handling is not yet queued. Set by onFault, claimed
 * (exchange to false) by whichever of onFault and deliverPendingSessionLoss first sees an application. */
std::atomic<bool> g_sessionLossUnqueued{false};
std::atomic<bool> g_applicationAbsentForTesting{false};

/* GUI thread only. */
bool g_installed = false;
std::function<void(const QString &)> g_noticeSink;
std::function<void()> g_refresh;
QString g_notice;
bool g_noticePending = false;
struct ClipProfile
{
    int width = 0;
    int height = 0;
    int bitsPerPixel = 0;
    bool compressed = false;
};
ClipProfile g_clip;
/* PLAYBACK-BACKEND-SETTING-UI-1 r5: the NVIDIA cards install() read because a safe start is stored; empty = not read. */
std::vector<core::GpuIdentity> g_cards;
std::function<std::vector<core::GpuIdentity>()> g_cardReaderForTesting;
std::function<GpuFieldTelemetry::GlIdentity()> g_glIdentityForTesting;
constexpr int kCardReadTimeoutMs = 2000;

GpuFieldTelemetry::GlIdentity currentGlIdentity()
{
    return g_glIdentityForTesting ? g_glIdentityForTesting() : GpuFieldTelemetry::glIdentity();
}

void showNotice(const QString & text)
{
    g_notice = text;
    g_noticePending = !g_noticeSink;
    if (g_noticeSink) g_noticeSink(text);
}

std::vector<core::Loss> readRecent(QSettings & settings)
{
    std::vector<core::Loss> recent;
    const QStringList stored = settings.value(QString::fromLatin1(core::kKeyRecentLosses)).toStringList();
    for (const QString & entry : stored)
    {
        core::Loss loss;
        if (core::parse(entry.toStdString(), &loss)) recent.push_back(loss);
    }
    return recent;
}

void writeRecent(QSettings & settings, const std::vector<core::Loss> & recent)
{
    QStringList out;
    for (const core::Loss & loss : recent) out << QString::fromStdString(core::serialize(loss));
    settings.setValue(QString::fromLatin1(core::kKeyRecentLosses), out);
}

void clearSafeStartKeys(QSettings & settings)
{
    for (const char * key : core::kSafeStartKeys) settings.remove(QString::fromLatin1(key));
    settings.sync();
}

/* Clears the flag (recording why) and lifts suppression unless this session
 * itself lost the device. */
void clearSafeStart(QSettings & settings, const char * outcome)
{
    clearSafeStartKeys(settings);
    GpuFieldTelemetry::noteRecovery("safe_start_flag", outcome);
    // Invariant (GPU-LOSS-EMIT-BEFORE-UNLOCK-1): the backend's classifier can set suppression before onFault sets
    // g_sessionLoss, but nothing reaches the lift below in that gap within one process: every caller needs the persisted
    // flag, which is set only after this session's own loss (g_sessionLoss already true) or found at a start install()
    // already suppressed (no CUDA call runs to capture a code).
    if (g_sessionLoss.load()) return;
    llrpSetGpuCudaSuppressed(0);
    if (!g_notice.isEmpty()) showNotice(QString());
    if (g_refresh) g_refresh();
}

/* A stored safe start against the GPU and driver this process could read: install()'s cards and, once a surface exists,
 * the GL identity (core::checkIdentity keeps them apart: only the card read can show the stored card is gone). Clears the
 * flag on a real change (true). An unknown stored identity (a startup-probe loss has none) is
 * filled in from the first known one and the flag stays. */
bool clearSafeStartIfIdentityChanged(QSettings & settings)
{
    const core::GpuIdentity stored = {
        settings.value(QString::fromLatin1(core::kKeySafeStartGlRenderer)).toString().toStdString(),
        settings.value(QString::fromLatin1(core::kKeySafeStartDriver)).toString().toStdString()};
    const GpuFieldTelemetry::GlIdentity gl = currentGlIdentity();
    const core::IdentityCheck check =
        core::checkIdentity(stored, g_cards, core::GpuIdentity{gl.renderer.toStdString(), gl.driver.toStdString()});
    if (check.verdict == core::IdentityVerdict::Changed)
    {
        clearSafeStart(settings, "cleared_driver_change");
        return true;
    }
    if (check.verdict == core::IdentityVerdict::Record)
    {
        settings.setValue(QString::fromLatin1(core::kKeySafeStartGlRenderer), QString::fromStdString(check.record.renderer));
        settings.setValue(QString::fromLatin1(core::kKeySafeStartDriver), QString::fromStdString(check.record.driver));
        settings.sync();
        GpuFieldTelemetry::noteRecovery("safe_start_flag", "identity_recorded");
    }
    return false;
}

/* GUI thread, queued by onFault once per session. */
void handleSessionLoss()
{
    const std::string codeName = core::cudaNameForCode(g_sessionLossCode.load());
    // Blank for a startup-probe loss (no GL surface yet): stored as it is, read back as UNKNOWN (core::checkIdentity).
    const GpuFieldTelemetry::GlIdentity id = currentGlIdentity();
    core::Loss loss;
    loss.utcMs = QDateTime::currentMSecsSinceEpoch();
    loss.key = core::profileKey(id.renderer.toStdString(), id.driver.toStdString(), g_clip.width, g_clip.height,
                                g_clip.bitsPerPixel, g_clip.compressed);

    std::unique_ptr<QSettings> settings = automation_settings::openAppSettings();
    std::vector<core::Loss> recent = readRecent(*settings);
    const core::RecordResult result = core::recordLoss(recent, loss);
    writeRecent(*settings, recent);
    GpuFieldTelemetry::noteRecovery("device_loss", "cuda_suppressed_session");

    std::string text;
    if (result.setSafeStart)
    {
        settings->setValue(QString::fromLatin1(core::kKeySafeStartEnabled), true);
        settings->setValue(QString::fromLatin1(core::kKeySafeStartGlRenderer), id.renderer);
        settings->setValue(QString::fromLatin1(core::kKeySafeStartDriver), id.driver);
        settings->setValue(QString::fromLatin1(core::kKeySafeStartClipProfile),
                           QString::fromStdString(core::clipProfile(g_clip.width, g_clip.height,
                                                                    g_clip.bitsPerPixel, g_clip.compressed)));
        settings->setValue(QString::fromLatin1(core::kKeySafeStartSetUtc),
                           QDateTime::currentDateTimeUtc().toString(Qt::ISODateWithMs));
        GpuFieldTelemetry::noteRecovery("safe_start_flag", "set");
        text = core::noticeText(core::kNoticeFlagSet, codeName);
    }
    else
    {
        text = core::noticeText(core::kNoticeSession, codeName);
    }
    settings->sync();
    showNotice(QString::fromStdString(text));
    if (g_refresh) g_refresh();
}

QCoreApplication * application()
{
    return g_applicationAbsentForTesting.load() ? nullptr : QCoreApplication::instance();
}

/* Queues handleSessionLoss once per session loss. onFault sets the pending flag BEFORE it looks for the application, and
 * main() calls deliverPendingSessionLoss after QCoreApplication::instance() is set, so a loss is claimed by one of the two
 * whatever the order, and never by both. */
void queuePendingSessionLoss()
{
    QCoreApplication * app = application();
    if (!app) return;
    if (!g_sessionLossUnqueued.exchange(false)) return;
    QMetaObject::invokeMethod(app, &handleSessionLoss, Qt::QueuedConnection);
}

const core::FaultInject & faultInject()
{
    static const core::FaultInject inject = core::parseFaultInject(std::getenv(core::kEnvFaultInject));
    return inject;
}

void installEnabled()
{
    if (g_installed) return;
    g_installed = true;
    std::unique_ptr<QSettings> settings = automation_settings::openAppSettings();
    if (core::safeStartClearRequested(qgetenv(core::kEnvSafeStart).constData()))
    {
        clearSafeStartKeys(*settings);
        GpuFieldTelemetry::noteRecovery("safe_start_flag", "cleared_env");
    }
    if (settings->value(QString::fromLatin1(core::kKeySafeStartEnabled), false).toBool())
    {
        llrpSetGpuCudaSuppressed(1);
        // r5 (key3 B1 on 612be3b6): this start may never make a GL surface (Playback Backend Auto / CUDA applies nothing
        // in a safe start), so the cards are read here: no GL, no CUDA, bounded, only because a safe start is stored.
        g_cards = g_cardReaderForTesting ? g_cardReaderForTesting() : GpuCardIdentity::readNvidiaCards(kCardReadTimeoutMs);
        if (!clearSafeStartIfIdentityChanged(*settings))
        {
            g_startedSafe.store(true);
            GpuFieldTelemetry::noteRecovery("safe_start", "cpu_route");
            showNotice(QString::fromLatin1(core::kNoticeStartup));
        }
    }
    // Installed once (g_installed above), before any backend caller runs; only resetForTesting clears it.
    // llrawproc writes and reads the slot with Interlocked*Pointer (GPU-LOSS-EMIT-BEFORE-UNLOCK-1 r4).
    llrpSetGpuDeviceLossClassifier(&classifyDeviceLossCodeForBackend);
    GpuFieldTelemetry::setFaultListener(&onFault);
}

} // namespace

void install()
{
    if (!GpuFieldTelemetry::enabled()) return;
    installEnabled();
}

int classifyDeviceLossCodeForBackend(int cudaCode)
{
    return GpuFieldTelemetry::isDeviceLossCode(cudaCode) ? 1 : 0;
}

void onFault(const GpuFieldTelemetry::CudaFault & fault)
{
    if (!GpuFieldTelemetry::isDeviceLossCode(fault.cudaCode)) return;
    if (g_sessionLoss.exchange(true)) return;
    g_sessionLossCode.store(fault.cudaCode);
    llrpSetGpuCudaSuppressed(1);
    // PLAYBACK-BACKEND-SETTING-UI-1 r4: the startup probe runs before main() constructs the application; its loss stays
    // pending (no notice, no RecentLosses entry yet) until deliverPendingSessionLoss.
    g_sessionLossUnqueued.store(true);
    queuePendingSessionLoss();
}

void deliverPendingSessionLoss()
{
    queuePendingSessionLoss();
}

void noteClipOpened(int width, int height, int bitsPerPixel, bool compressed)
{
    if (!g_installed) return;
    g_clip.width = width;
    g_clip.height = height;
    g_clip.bitsPerPixel = bitsPerPixel;
    g_clip.compressed = compressed;
    std::unique_ptr<QSettings> settings = automation_settings::openAppSettings();
    if (!settings->value(QString::fromLatin1(core::kKeySafeStartEnabled), false).toBool()) return;
    clearSafeStartIfIdentityChanged(*settings);
}

bool sessionLost()
{
    return g_sessionLoss.load();
}

void userReenableGpu()
{
    if (!g_installed) return;
    std::unique_ptr<QSettings> settings = automation_settings::openAppSettings();
    if (!settings->value(QString::fromLatin1(core::kKeySafeStartEnabled), false).toBool()) return;
    clearSafeStart(*settings, "cleared_user");
}

void setNoticeSink(std::function<void(const QString &)> sink)
{
    g_noticeSink = std::move(sink);
    if (g_noticeSink && g_noticePending)
    {
        g_noticePending = false;
        g_noticeSink(g_notice);
    }
}

void setRefreshCallback(std::function<void()> callback)
{
    g_refresh = std::move(callback);
}

QString currentNotice()
{
    return g_notice;
}

bool startedSafe()
{
    return g_startedSafe.load();
}

bool faultInjectArmed()
{
    static const bool armed = faultInject().armed;
    return armed;
}

void noteRunStageForInjection(const char * stage)
{
    if (!stage) return;
    if (std::strcmp(stage, "recon:run") != 0 && std::strncmp(stage, "amaze:", 6) != 0) return;
    const core::FaultInject & inject = faultInject();
    if (!inject.armed) return;
    static std::atomic<long long> seen{0};
    static std::atomic<bool> fired{false};
    if (seen.fetch_add(1) + 1 < inject.n) return;
    if (fired.exchange(true)) return;
    GpuFieldTelemetry::CudaFault fault;
    fault.dll = "inject";
    fault.stage = stage;
    fault.rc = -1;
    fault.cudaCode = inject.code;
    fault.cudaName = core::cudaNameForCode(inject.code);
    fault.site = core::kFaultInjectSite;
    GpuFieldTelemetry::noteFault(fault);
}

void resetForTesting()
{
    g_sessionLoss.store(false);
    g_sessionLossCode.store(0);
    g_startedSafe.store(false);
    g_sessionLossUnqueued.store(false);
    g_applicationAbsentForTesting.store(false);
    llrpSetGpuDeviceLossClassifier(nullptr);
    llrpSetGpuCudaSuppressed(0);
    g_installed = false;
    g_noticeSink = nullptr;
    g_refresh = nullptr;
    g_notice.clear();
    g_noticePending = false;
    g_clip = ClipProfile();
    g_cards.clear();
    g_cardReaderForTesting = nullptr;
    g_glIdentityForTesting = nullptr;
}

void installForTesting(std::function<std::vector<core::GpuIdentity>()> cardReader,
                       std::function<GpuFieldTelemetry::GlIdentity()> glIdentity)
{
    g_cardReaderForTesting = std::move(cardReader);
    g_glIdentityForTesting = std::move(glIdentity);
    installEnabled();
}

void setApplicationAbsentForTesting(bool absent)
{
    g_applicationAbsentForTesting.store(absent);
}

} // namespace GpuDeviceLossBreaker
