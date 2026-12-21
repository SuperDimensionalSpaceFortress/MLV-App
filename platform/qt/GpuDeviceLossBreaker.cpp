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
#include <utility>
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
/* r20 (adversary a3ad0e1d:A8): the loss's own time (the fault's utc ms; 0 = none given). PLAYBACK-BACKEND-STARTUP-LOSS-CLIP-KEY-1
 * (#962 adversary a25d662a:A6): and whether it is booked against the startup key (no GL identity, no clip): a loss that came
 * before the application existed, or one noted on a CUDA probe thread (a probe processes no clip, at the start or mid-session).
 * Stored by onFault before it publishes g_sessionLossUnqueued, read by handleSessionLoss. */
std::atomic<long long> g_sessionLossUtcMs{0};
std::atomic<bool> g_sessionLossStartupKey{false};
/* PLAYBACK-BACKEND-STARTUP-LOSS-CLIP-KEY-1 r11 (sol r10 B1, B2): the loss came on a record whose owner llrawproc could not prove
 * (LLRP_GPU_STAGE_PROBE_UNATTRIBUTED): it suppresses the session and books no key, so it never sets safe start. Stored with the
 * two above. */
std::atomic<bool> g_sessionLossUnattributed{false};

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
/* PLAYBACK-BACKEND-STARTUP-LOSS-CLIP-KEY-1: the open clip's profile, packed so onFault can read it on any thread (packClip).
 * Stored by noteClipOpened on the GUI thread. 0 = no clip. r5: g_clipOpenSeq is its seqlock count (odd while a store runs). */
std::atomic<unsigned long long> g_clipPacked{0}; std::atomic<unsigned long long> g_clipOpenSeq{0};

/* bit 63 valid, bits 56 compressed, 32-55 width, 8-31 height, 0-7 bits per pixel. 0 (no clip) for a profile that does not
 * fit, which keys as "unknown" as no clip does. */
unsigned long long packClip(int width, int height, int bitsPerPixel, bool compressed)
{
    if (width <= 0 || height <= 0 || width > 0xFFFFFF || height > 0xFFFFFF || bitsPerPixel < 0 || bitsPerPixel > 0xFF) return 0;
    return (1ULL << 63) | (static_cast<unsigned long long>(compressed ? 1 : 0) << 56)
        | (static_cast<unsigned long long>(width) << 32) | (static_cast<unsigned long long>(height) << 8)
        | static_cast<unsigned long long>(bitsPerPixel);
}

ClipProfile unpackClip(unsigned long long packed)
{
    ClipProfile clip;
    if (!(packed >> 63)) return clip;
    clip.width = static_cast<int>((packed >> 32) & 0xFFFFFFULL);
    clip.height = static_cast<int>((packed >> 8) & 0xFFFFFFULL);
    clip.bitsPerPixel = static_cast<int>(packed & 0xFFULL);
    clip.compressed = ((packed >> 56) & 1ULL) != 0;
    return clip;
}

/* PLAYBACK-BACKEND-STARTUP-LOSS-CLIP-KEY-1: what was known when the session loss was captured. Written ONLY by onFault, once
 * per session (after its g_sessionLoss exchange wins) and before its seq_cst store of g_sessionLossUnqueued; read only by
 * handleSessionLoss. Happens-before: this write -> the store of g_sessionLossUnqueued -> the claimer's exchange(false) that
 * reads it (queuePendingSessionLoss, on onFault's thread or the GUI thread) -> the posted event -> handleSessionLoss. Empty for
 * a startup-key loss. */
struct LossCapture
{
    GpuFieldTelemetry::GlIdentity gl;
    unsigned long long clip = 0;
};
LossCapture g_lossCapture;
/* PLAYBACK-BACKEND-SETTING-UI-1 r5: the NVIDIA cards install() read because a safe start is stored; empty = not read.
 * r20 (adversary a3ad0e1d:A7): with its completion (core::CardRead). */
core::CardRead g_cards;
std::function<std::vector<core::GpuIdentity>()> g_cardReaderForTesting;
std::function<core::CardRead()> g_cardInventoryReaderForTesting;
std::function<GpuFieldTelemetry::GlIdentity()> g_glIdentityForTesting;
std::function<void()> g_beforeRecentReadForTesting;
std::function<void()> g_endOfRecentReadForTesting;
std::function<long long()> g_clockForTesting;
constexpr int kCardReadTimeoutMs = 2000;

long long currentUtcMs()
{
    return g_clockForTesting ? g_clockForTesting() : QDateTime::currentMSecsSinceEpoch();
}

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
    if (g_endOfRecentReadForTesting) g_endOfRecentReadForTesting();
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
    const core::IdentityCheck check = core::checkIdentity(stored, g_cards.cards, g_cards.complete,
                                                         core::GpuIdentity{gl.renderer.toStdString(), gl.driver.toStdString()});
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
    // PLAYBACK-BACKEND-STARTUP-LOSS-CLIP-KEY-1 r11 (sol r10 B1, B2): a loss no record proves to be the probe's or older than it
    // is charged to nothing: not the open clip, not the startup key. The session stays suppressed (onFault) and is told so;
    // RecentLosses is not touched, so this loss can neither set safe start nor count toward a later repeat.
    // Blank for a startup-probe loss (no GL surface yet): stored as it is, read back as UNKNOWN (core::checkIdentity).
    // r20 (adversary a3ad0e1d:A8): a loss that came before the application existed is recorded as it was then (no GL surface,
    // no clip), whatever this process has opened since; and every loss at its own fault time, never later than now.
    // PLAYBACK-BACKEND-STARTUP-LOSS-CLIP-KEY-1 (#962 adversary a25d662a:A6): so is a CUDA probe thread's loss, and any other loss
    // keeps the GL identity and clip onFault captured, never what was open by the time this ran.
    const bool startupKey = g_sessionLossStartupKey.load();
    const GpuFieldTelemetry::GlIdentity id = startupKey ? GpuFieldTelemetry::GlIdentity() : g_lossCapture.gl;
    const ClipProfile clip = startupKey ? ClipProfile() : unpackClip(g_lossCapture.clip);
    const auto chargeToNothing = [&codeName]() {
        GpuFieldTelemetry::noteRecovery("device_loss", "cuda_suppressed_session");
        showNotice(QString::fromStdString(core::noticeText(core::kNoticeSession, codeName)));
        if (g_refresh) g_refresh();
    };
    if (g_sessionLossUnattributed.load())
    {
        chargeToNothing();
        return;
    }
    // PLAYBACK-BACKEND-R5-A1-CARRY-1 r3 (adversary 27c55f81:A1, d6aac082:A2): the first clock reading is taken where the base
    // took it, after the captured GL identity and clip are taken and before the profile key. Taken earlier, a clock step back
    // during the GL read kept a fault time later than the clock, and the next launch dropped that stored loss as from the future.
    const long long beforeStore = currentUtcMs();
    core::Loss loss;
    // r19 (sol r18 B1): a startup-probe loss books core::kStartupLossKey, a key no build before r19 wrote, so a stored row on the
    // blank profile key (an older build's ordinary blank-capture loss) never counts as an earlier startup-probe loss.
    loss.key = core::handledLossKey(startupKey, id.renderer.toStdString(), id.driver.toStdString(), clip.width, clip.height,
                                    clip.bitsPerPixel, clip.compressed);
    // r11 (adversary pass 15 A2 on beac2610), r17 (sol r14 B1): an ordinary loss whose capture read no GL identity and no clip
    // (a clip open raced the read, or the clip and GL surface were blank and steady) books no key (handledLossKey returns ""): it
    // is no repeat of anything. It is charged to nothing, whether or not the capture raced. r17 (adversary f01eafe4:A2): the key
    // is formed after the first clock reading, so no key is formatted between the capture and that reading.
    if (loss.key.empty())
    {
        chargeToNothing();
        return;
    }

    // PLAYBACK-BACKEND-R5-A1-CARRY-1 r2: two clock readings, each with one job. The fault time is checked against the reading
    // taken first (adversary 99c885e3:A1: a slow store read must not push the fault out of its window), and only the reading
    // taken after the store bounds the stored losses (adversary 37b4ee7a:A1: a loss another instance stored while this ran is
    // not later than it; 4ba63ef8:A1 and d6aac082:A1: never the later of the two, nor the loss's own time, so after a clock
    // step back a stored loss later than the clock still drops).
    loss.utcMs = core::lossTimeFor(g_sessionLossUtcMs.load(), beforeStore);
    if (g_beforeRecentReadForTesting) g_beforeRecentReadForTesting();
    std::unique_ptr<QSettings> settings = automation_settings::openAppSettings();
    std::vector<core::Loss> recent = readRecent(*settings);
    // r4 (sol r3c H1): the second reading is taken at the END of the store read, so the clock movement during the read counts.
    const long long afterStore = currentUtcMs();
    // A stored entry later than afterStore (a clock step back, a restored store) is dropped. The bound is not the fault time:
    // a startup loss is handled up to kWindowMs after it, and a loss stored in between still counts.
    const core::RecordResult result = core::recordHandledLoss(recent, loss, afterStore);
    writeRecent(*settings, recent);
    GpuFieldTelemetry::noteRecovery("device_loss", "cuda_suppressed_session");

    std::string text;
    if (result.setSafeStart)
    {
        settings->setValue(QString::fromLatin1(core::kKeySafeStartEnabled), true);
        settings->setValue(QString::fromLatin1(core::kKeySafeStartGlRenderer), id.renderer);
        settings->setValue(QString::fromLatin1(core::kKeySafeStartDriver), id.driver);
        settings->setValue(QString::fromLatin1(core::kKeySafeStartClipProfile),
                           QString::fromStdString(core::clipProfile(clip.width, clip.height,
                                                                    clip.bitsPerPixel, clip.compressed)));
        settings->setValue(QString::fromLatin1(core::kKeySafeStartSetUtc),
                           QDateTime::currentDateTimeUtc().toString(Qt::ISODateWithMs));
        GpuFieldTelemetry::noteRecovery("safe_start_flag", "set");
        // r20 (adversary 6a14e44d:A9): the card read install() took predates this flag. The flag names what this session saw
        // at its own loss, so a later clip open checks it against the GL identity only, never against the older read.
        g_cards = core::CardRead();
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

/* PLAYBACK-BACKEND-STARTUP-LOSS-CLIP-KEY-1 r4 (adversary 02665260:A1, bd22b3c0:A2): a code the CUDA probe's own check noted.
 * The record says so: llrawproc emits what was kept before the probe's own create first, as "recon:uncaptured" (r5, faf16828:A1:
 * a backend its check replaced included), then what was noted from that create on, as LLRP_GPU_STAGE_PROBE_CREATE. Neither the
 * delivering thread nor a note time (a clock can step, and a millisecond holds both) decides it. */
bool isTheProbesOwnCode(const GpuFieldTelemetry::CudaFault & fault)
{
    return fault.stage && std::strcmp(fault.stage, LLRP_GPU_STAGE_PROBE_CREATE) == 0;
}

/* r11 (sol r10 B1, B2): a code from a refused probe's check whose owner the record cannot prove (another operation's note after
 * the probe's mark, one an eviction blurred, or any appended note of a DLL with no count at the mark). */
bool isAnUnattributedCode(const GpuFieldTelemetry::CudaFault & fault)
{
    return fault.stage && std::strcmp(fault.stage, LLRP_GPU_STAGE_PROBE_UNATTRIBUTED) == 0;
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
        // r20 (a3ad0e1d:A7): the read keeps its completion. The older list-only test seam reads a list that holds a card as read.
        if (g_cardInventoryReaderForTesting) g_cards = g_cardInventoryReaderForTesting();
        else if (g_cardReaderForTesting) g_cards.cards = g_cardReaderForTesting();
        else g_cards = GpuCardIdentity::readNvidiaCardInventory(kCardReadTimeoutMs);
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
    // r20 (adversary a3ad0e1d:A8): the fault's own time and whether the application existed yet, for handleSessionLoss
    g_sessionLossUtcMs.store(fault.utcMs > 0.0 && fault.utcMs < 9.0e15 ? static_cast<long long>(fault.utcMs) : 0LL);
    // PLAYBACK-BACKEND-STARTUP-LOSS-CLIP-KEY-1: a CUDA probe's own loss is a startup-key loss too (a probe processes no clip).
    // r4 (adversary 02665260:A1): decided by the record, not by the thread that delivers it: an older code the probe drained
    // keeps the clip key and the capture below.
    // r11 (sol r10 B1, B2): a record whose owner llrawproc could not prove books no key, whatever thread delivers it and
    // whether or not the application exists yet (handleSessionLoss).
    const bool unattributed = isAnUnattributedCode(fault);
    g_sessionLossUnattributed.store(unattributed);
    const bool startupKey = !unattributed && (application() == nullptr || isTheProbesOwnCode(fault));
    g_sessionLossStartupKey.store(startupKey);
    llrpSetGpuCudaSuppressed(1);
    // PLAYBACK-BACKEND-STARTUP-LOSS-CLIP-KEY-1 (#962 adversary a25d662a:A6): the GL identity and clip known now, at capture, not
    // when the queued handler runs (a clip opened or a GL surface made in between is not this fault's). Written before the
    // g_sessionLossUnqueued store below publishes it (see g_lossCapture). A startup-key loss reads no GL identity.
    LossCapture capture;
    if (!startupKey)
    {
        // r5 pass 1/2 (adversary c32d2535:A4, 69460492:A4): a pair the process held at one instant. The clip is read inside a
        // seqlock read around the GL read: the open count (64-bit, never wraps; odd while noteClipOpened stores) unchanged and
        // even means no open ran during the GL read, so the clip and that GL identity were current together. Otherwise (an
        // open ran, even of the same profile) the clip is unknown, never one that opened after a GL identity it never had.
        const unsigned long long seqBefore = g_clipOpenSeq.load();
        const unsigned long long clip = g_clipPacked.load();
        capture.gl = currentGlIdentity();
        const unsigned long long seqAfter = g_clipOpenSeq.load();
        const bool steady = seqBefore == seqAfter && (seqBefore & 1ULL) == 0;
        // r11 (adversary pass 15 A2 on beac2610): an open during the read blanks the clip; with no GL identity either, the key is
        // the startup key, and handleSessionLoss books such a loss on no key (r17: as it does a steady blank capture)
        capture.clip = steady ? clip : 0ULL;
    }
    g_lossCapture = capture;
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
    // r5 pass 1/2 (adversary c32d2535:A4, 69460492:A4): the seqlock write onFault's capture reads around its GL read. Every
    // open counts, the same profile again included, and a 64-bit count does not wrap.
    g_clipOpenSeq.fetch_add(1);   // odd: a store is running
    g_clipPacked.store(packClip(width, height, bitsPerPixel, compressed));
    g_clipOpenSeq.fetch_add(1);   // even again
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
    g_clipPacked.store(0);
    g_lossCapture = LossCapture();
    g_cards = core::CardRead();
    g_cardReaderForTesting = nullptr;
    g_cardInventoryReaderForTesting = nullptr;
    g_glIdentityForTesting = nullptr;
    g_beforeRecentReadForTesting = nullptr;
    g_endOfRecentReadForTesting = nullptr;
    g_clockForTesting = nullptr;
    g_sessionLossUtcMs.store(0);
    g_sessionLossStartupKey.store(false);
    g_sessionLossUnattributed.store(false);
}

void installForTesting(std::function<std::vector<core::GpuIdentity>()> cardReader,
                       std::function<GpuFieldTelemetry::GlIdentity()> glIdentity)
{
    g_cardReaderForTesting = std::move(cardReader);
    g_glIdentityForTesting = std::move(glIdentity);
    installEnabled();
}

void installWithCardInventoryForTesting(std::function<core::CardRead()> cardReader,
                                        std::function<GpuFieldTelemetry::GlIdentity()> glIdentity)
{
    g_cardInventoryReaderForTesting = std::move(cardReader);
    g_glIdentityForTesting = std::move(glIdentity);
    installEnabled();
}

void setApplicationAbsentForTesting(bool absent)
{
    g_applicationAbsentForTesting.store(absent);
}

void setBeforeRecentReadForTesting(std::function<void()> hook)
{
    g_beforeRecentReadForTesting = std::move(hook);
}

void setEndOfRecentReadForTesting(std::function<void()> hook)
{
    g_endOfRecentReadForTesting = std::move(hook);
}

void setClockForTesting(std::function<long long()> clock)
{
    g_clockForTesting = std::move(clock);
}

} // namespace GpuDeviceLossBreaker
