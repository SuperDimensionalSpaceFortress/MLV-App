/*!
 * \file GpuDisplayWindow.cpp
 * \author Claude
 * \copyright 2026
 * \brief QOpenGLWindow-based GPU preview for NVIDIA Optimus hybrid laptops (see header).
 */

#include "GpuDisplayWindow.h"
#include "GpuCleanupContext.h"
#include "GpuImageUploadPolicy.h"
#include "GpuDebayer.h"
#include "GpuFieldTelemetry.h"
#include "LookLabelOverlay.h"
#include "LookLabelPolicy.h"
#include "FullscreenControlBar.h"
#include "PlaybackBackend.h"
#include "PlaybackBackendPolicy.h"
#include "PlaybackEnvFlags.h"
#include "PlaybackRouteStagedSlotPolicy.h"
#include "PreviewPaintTiming.h"
#include "PlaybackScaling.h"
#include "PlaybackSourceAdvanceTracker.h"
#include "PlaybackStartupSplit.h"
#include "PlaybackSwapInterval.h"
#include "debug/StageTiming.h"
#include "../../src/mlv_include.h"

#include <QAbstractEventDispatcher>
#include <QOpenGLExtraFunctions>
#include <QOpenGLPixelTransferOptions>
#include <QGraphicsView>
#include <QWidget>
#include <QGridLayout>
#include <QLayout>
#include <QThread>
#include <QByteArray>
#include <QDateTime>
#include <QSurfaceFormat>
#include <QOpenGLContext>
#include <QElapsedTimer>
#include <QMutex>
#include <QDir>
#include <QFile>
#include <QtDebug>
#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <vector>

namespace
{
/* The active window handle is read on the render thread (present/clear) and
 * written on the GUI thread (install / destructor). std::atomic closes the data
 * race; g_activeMutex serializes the render-thread read+post against the GUI-thread
 * destructor clear so the receiver cannot be freed between the load and the post. */
std::atomic<GpuDisplayWindow *> g_activeWindow{nullptr};
QPointer<GpuDisplayWindow> g_installedWindow;
QMutex g_activeMutex;

// Swap-telemetry session identity: file scope, not a GpuDisplayWindow member, so it
// survives the window being inactive when a session begins or being destroyed and
// recreated mid-session -- resetSwapTelemetry()/swapTelemetrySnapshot() must agree with
// MainWindow's playback_smoke.gate session id regardless of window lifetime. GUI-thread
// only, like the swaps themselves, so no synchronization is needed.
quint64 g_swapTelemetrySessionId = 0;
bool g_swapTelemetrySessionActive = false;
double g_swapTelemetrySessionBeginQpcMs = 0.0;
quint64 g_openGlReconSwaps = 0;
// Session latch. A refused draw and its recovery can report the same fault.
bool g_openGlPresentFailed = false;
quint64 g_lastOpenGlReconSwapSerial = 0;

// GL reads rows bottom-up; QImage rows are top-down. QImage::flipped() is Qt 6.9+; on an older
// Qt (the macOS Intel release kit is Qt 5) mirrored( false, true ) gives the same pixels.
QImage verticallyFlipped( const QImage &image )
{
#if QT_VERSION >= QT_VERSION_CHECK( 6, 9, 0 )
    return image.flipped( Qt::Vertical );
#else
    return image.mirrored( false, true );
#endif
}

bool windowEnvFlagEnabled(const QByteArray &value)
{
    if ( value.isEmpty() ) return false;
    const QByteArray normalized = value.trimmed().toLower();
    return normalized == "1" || normalized == "true" || normalized == "yes" || normalized == "on";
}

// Protect the framebuffer of a caller that already owns this context. Its
// surface is restored first, then its draw and read targets.
class WindowFramebufferScope final
{
public:
    explicit WindowFramebufferScope(QOpenGLContext *context)
        : owner(context)
    {
        if (QOpenGLContext::currentContext() != owner) return;
        gl = owner->functions();
        separateTargets = owner->format().majorVersion() >= 3
            || owner->hasExtension("GL_ARB_framebuffer_object")
            || owner->hasExtension("GL_EXT_framebuffer_blit")
            || owner->hasExtension("GL_ANGLE_framebuffer_blit")
            || owner->hasExtension("GL_NV_framebuffer_blit")
            || owner->hasExtension("GL_APPLE_framebuffer_multisample");
        gl->glGetIntegerv(GL_FRAMEBUFFER_BINDING, &draw);
        if (separateTargets) gl->glGetIntegerv(readBinding, &read);
        saved = true;
    }

    void bindWindow(const QOpenGLWindow &window)
    {
        owner->functions()->glBindFramebuffer(GL_FRAMEBUFFER, window.defaultFramebufferObject());
    }

    ~WindowFramebufferScope()
    {
        if (!saved || QOpenGLContext::currentContext() != owner) return;
        if (separateTargets)
        {
            gl->glBindFramebuffer(drawTarget, static_cast<GLuint>(draw));
            gl->glBindFramebuffer(readTarget, static_cast<GLuint>(read));
        }
        else
        {
            gl->glBindFramebuffer(GL_FRAMEBUFFER, static_cast<GLuint>(draw));
        }
    }

private:
    QOpenGLContext *owner;
    QOpenGLFunctions *gl = nullptr;
    bool separateTargets = false;
    bool saved = false;
    GLint draw = 0;
    GLint read = 0;
    static constexpr GLenum drawTarget = 0x8CA9; // GL_DRAW_FRAMEBUFFER
    static constexpr GLenum readTarget = 0x8CA8; // GL_READ_FRAMEBUFFER
    static constexpr GLenum readBinding = 0x8CAA; // GL_READ_FRAMEBUFFER_BINDING
};

static GLenum readWindowPixels(QImage &image)
{
    GpuPixelPackScope pack;
    if (!pack.ready() || image.isNull()) return GL_INVALID_OPERATION;
    auto *ctx = QOpenGLContext::currentContext();
    auto *gl = ctx->extraFunctions();
    // The caller may have selected the previous front buffer for reads.
    // Capture from the same buffer that received the draw, then restore it.
    const bool selectable = !ctx->isOpenGLES() || ctx->format().majorVersion() >= 3;
    GLint previous = 0, drawn = 0;
    if (selectable)
    {
        gl->glGetIntegerv(0x0C02, &previous); // GL_READ_BUFFER
        gl->glGetIntegerv(ctx->isOpenGLES() ? 0x8825 : 0x0C01, &drawn); // DRAW_BUFFER0 / DRAW_BUFFER
        if (gl->glGetError() != GL_NO_ERROR || drawn == GL_NONE) return GL_INVALID_OPERATION;
        if (previous != drawn)
        {
            gl->glReadBuffer(static_cast<GLenum>(drawn));
            if (gl->glGetError() != GL_NO_ERROR) return GL_INVALID_OPERATION;
        }
    }
    gl->glReadPixels(0, 0, image.width(), image.height(), GL_RGBA, GL_UNSIGNED_BYTE, image.bits());
    const GLenum error = gl->glGetError();
    if (previous != drawn) gl->glReadBuffer(static_cast<GLenum>(previous));
    return error != GL_NO_ERROR ? error : gl->glGetError();
}

// Same env var and the same "set and not literally 0" semantics as MainWindow's
// playbackSmokeFrameTelemetryEnabled() -- deliberately reused rather than a new flag, so
// one env var opts into both the frame-submission and the real-swap telemetry together.
bool swapTelemetryEnabled()
{
    static const bool enabled =
        qEnvironmentVariableIsSet( "MLVAPP_PLAYBACK_SMOKE_TELEMETRY" )
        && qEnvironmentVariable( "MLVAPP_PLAYBACK_SMOKE_TELEMETRY" ) != QStringLiteral("0");
    return enabled;
}

// CUDA-PLAYBACK-PRESENT-CADENCE-1 round 2: counters-only mode. swapTelemetryEnabled()
// still gates all counting (m_swapTelemetryCounters updates, session tracking) -- this
// flag only suppresses the per-swap/per-superseded-frame qInfo() calls below, which are
// synchronous GUI-thread log I/O and were shown (hub forensics) to run at several lines
// per frame during CUDA playback. Opt-out, not opt-in (mirrors MLVAPP_F3_DISABLE_CUT_RANGE_REPAIR
// in MainWindow.cpp): unset/false means the legacy fully-verbose behavior is unchanged, so
// existing HEAVY-arm callers and round 1's tests need no update. The one-shot
// playback_smoke.gpu_window_swaps summary line (MainWindow::finishPlaybackSmokeTelemetry)
// is unaffected either way -- it always reflects the counters this flag never touches.
bool swapTelemetryPerEventLogEnabled()
{
    static const bool disabled =
        windowEnvFlagEnabled( qgetenv( "MLVAPP_PLAYBACK_SMOKE_TELEMETRY_DISABLE_FRAME_LOG" ) );
    return !disabled;
}

// CUDA-PLAYBACK-PRESENT-CADENCE-2: opt-out, not opt-in (mirrors
// swapTelemetryPerEventLogEnabled() above and MLVAPP_F3_DISABLE_CUT_RANGE_REPAIR in
// MainWindow.cpp) -- unset, or set to anything but a literal "0", leaves the new
// paint-per-submit path (see setPresentedGpuPlaybackReconAmazePostWbTexture) active.
// MLVAPP_GPU_WINDOW_PAINT_PER_SUBMIT=0 restores the pre-round-2 update()-only path
// unconditionally, so one build can run a same-build A/B leg and there is a kill switch.
bool paintPerSubmitEnabled()
{
    static const bool enabled =
        !qEnvironmentVariableIsSet( "MLVAPP_GPU_WINDOW_PAINT_PER_SUBMIT" )
        || qEnvironmentVariable( "MLVAPP_GPU_WINDOW_PAINT_PER_SUBMIT" ) != QStringLiteral("0");
    return enabled;
}

// PLAYBACK-STARTUP-WAIT-S1-FIRST-PRESENT-SETUP-1 Row A, read once, with the same exact values as its parent switch
// MLVAPP_PLAYBACK_ROUTE_PREWARM (PlaybackEnvFlags.h: 0/false/off/no turns it off; unset or anything else keeps the
// default, on). On keeps the prewarm's warmed pair as the staged slot the first recon present adopts; off restores
// the #450 warm-then-free path exactly.
bool playbackRoutePrewarmStageEnabled()
{
    static const bool enabled = playback_env_flag::resolve(
        playback_env_flag::parse( qgetenv( "MLVAPP_PLAYBACK_ROUTE_PREWARM_STAGE" ).constData() ), true );
    return enabled;
}

// PLAYBACK-STARTUP-WAIT-S1-FIRST-PRESENT-WARM-OUTPUT-REUSE-1 R2 switch, read once, same values as above
// (PlaybackWarmOutputReusePolicy.h). PLAYBACK-STARTUP-WAIT-S1-WARM-RECON-DETERMINISM-1: default OFF (opt-in with
// 1/true/on/yes) until a venue shows the reuse hitting at s1 on both fullscreen and windowed, so a miss never pays the
// compare; off, Play's first recon present always runs AMaZE again.
bool playbackWarmOutputReuseEnabled()
{
    static const bool enabled = playback_env_flag::resolve(
        playback_env_flag::parse( qgetenv( "MLVAPP_PLAYBACK_WARM_OUTPUT_REUSE" ).constData() ), false );
    return enabled;
}

// R4: the smoke's first-present identity capture (identity legs only), read once like MainWindow's
// smokeFirstPresentCaptureRequested().
bool warmOutputReuseVerifyRequested()
{
    static const bool requested = windowEnvFlagEnabled( qgetenv( "MLVAPP_SMOKE_FIRST_PRESENT_CAPTURE" ) );
    return requested;
}

// PLAYBACK-STARTUP-WAIT-S1-WARM-RECON-DETERMINISM-1 F-diag, read once: the directory a warm-reuse content miss is
// dumped into. Unset or empty (the default): off, and nothing under it runs.
QString warmOutputReuseMissDumpDir()
{
    static const QString dir =
        QString::fromLocal8Bit( qgetenv( "MLVAPP_PLAYBACK_WARM_REUSE_MISS_DUMP_DIR" ) ).trimmed();
    return dir;
}

/* GLSL 1.20 passthrough -- works in the NVIDIA compatibility context a QOpenGLWindow
 * gets by default, no LUT/Bayer uniforms. Milestone 1 displays the already-final CPU
 * RGBA frame; the shared GpuPreviewProcessing shader (zebras/LUTs/Bayer) comes with the
 * shared-renderer milestone. */
const char *kVertexShader =
    "attribute vec2 position;\n"
    "attribute vec2 texCoord;\n"
    "varying vec2 vTexCoord;\n"
    "void main() {\n"
    "    vTexCoord = texCoord;\n"
    "    gl_Position = vec4(position, 0.0, 1.0);\n"
    "}\n";

const char *kFragmentShader =
    "varying vec2 vTexCoord;\n"
    "uniform sampler2D frameTexture;\n"
    "void main() {\n"
    "    gl_FragColor = texture2D(frameTexture, vTexCoord);\n"
    "}\n";
}

const char *GpuDisplayWindow::environmentVariableName()
{
    return "MLVAPP_EXPERIMENTAL_GL_WINDOW_VIEWPORT";
}

bool GpuDisplayWindow::isRequestedByEnvironment()
{
    const QByteArray flag = qgetenv(environmentVariableName());
    return flag.isNull() ? playback_backend::openGlComputeRequested() : windowEnvFlagEnabled(flag);
}

bool GpuDisplayWindow::isActive()
{
    return g_activeWindow.load(std::memory_order_acquire) != nullptr;
}

QWindow *GpuDisplayWindow::activeWindow()
{
    return g_activeWindow.load(std::memory_order_acquire);
}

QString GpuDisplayWindow::rendererDescription()
{
    GpuDisplayWindow *win = g_activeWindow.load(std::memory_order_acquire);
    return win ? win->m_rendererDescription : QString();
}

QSize GpuDisplayWindow::effectiveDisplaySizeForImage(const QSize &imageSize,
                                                     const QSize &requestedDisplaySize)
{
    if ( requestedDisplaySize.width() > 0 && requestedDisplaySize.height() > 0 )
    {
        return requestedDisplaySize;
    }
    return imageSize;
}

QSize GpuDisplayWindow::displaySize()
{
    GpuDisplayWindow *win = g_activeWindow.load(std::memory_order_acquire);
    return win ? win->size() : QSize();
}

bool GpuDisplayWindow::setLookLabelIfActive(const QString &text, bool repaintNow)
{
    GpuDisplayWindow *win = g_activeWindow.load(std::memory_order_acquire);
    if ( !win || QThread::currentThread() != win->thread() ) return false;
    if ( win->m_lookLabelText == text )
    {
        // LOOK-LABEL-PLAYBACK-INFO-1 r3: a text stored for the next frame's paint that never came (frames stalled) is painted now.
        if ( repaintNow && win->m_lookLabelDrawnText != text ) win->update();
        return true;
    }
    win->m_lookLabelText = text;
    if ( repaintNow ) win->update();
    return true;
}

void GpuDisplayWindow::requestLookLabelRepaintIfActive()
{
    GpuDisplayWindow *win = g_activeWindow.load(std::memory_order_acquire);
    if ( !win || QThread::currentThread() != win->thread() ) return;
    if ( win->m_lookLabelText.isEmpty() ) return;
    win->update();
}

QString GpuDisplayWindow::lookLabelDrawnTextIfActive()
{
    GpuDisplayWindow *win = g_activeWindow.load(std::memory_order_acquire);
    return win ? win->m_lookLabelDrawnText : QString();
}

GpuDisplayWindow::PaintedPicture GpuDisplayWindow::lastPaintedPicture() const
{
    // A picture only while the last paintGL drew one and nothing has been handed over since: every
    // hand-over, clear and no-frame paint drops m_texturePresentationActive, and only a paint that
    // drew sets it again, so a pre-clear picture never comes back (adversary r2 pass 1 A2). No
    // texture (cleared or torn down): the next paint draws black, so none either.
    if ( !m_texture || !m_texturePresentationActive ) return PaintedPicture();
    return m_lastPaintedPicture;
}

namespace
{
// PLAYBACK-CUDA-HONOUR-SCALE-1 r3: the play-stop reduced H-Nyquist summary's session
// and its counter baselines (GpuDebayer's counters are process-wide).
quint64 g_reducedHnyquistSessionId = 0;
quint64 g_reducedHnyquistFramesAtBegin = 0;
quint64 g_reducedHnyquistRefusalsAtBegin = 0;
// r4: the phase-tent shrink's counters (video_mlv.c, process-wide) at session begin.
quint64 g_phaseTentFramesAtBegin = 0;
quint64 g_phaseTentMicrosAtBegin = 0;
}

void GpuDisplayWindow::resetSwapTelemetry(quint64 sessionId)
{
    g_reducedHnyquistSessionId = sessionId;
    g_reducedHnyquistFramesAtBegin = gpuAmazeDebayerReducedHnyquistFrames();
    g_reducedHnyquistRefusalsAtBegin = gpuAmazeDebayerReducedHnyquistRefusals();
    g_phaseTentFramesAtBegin = mlvDualIsoPhaseTentShrinkFrames();
    g_phaseTentMicrosAtBegin = mlvDualIsoPhaseTentShrinkMicros();
    // Telemetry off: no clock sample, no state change -- the instrument does no work at all
    // (CUDA-PERF-DISPLAY-IDENTITY-3, sol on #161).
    if ( !swapTelemetryEnabled() ) return;
    // Session identity is set unconditionally, before any window lookup, so it is
    // correct even when no window is active yet at session begin (hardening: the
    // summary must never print a different session than playback_smoke.gate's).
    g_swapTelemetrySessionId = sessionId;
    g_swapTelemetrySessionActive = true;
    g_swapTelemetrySessionBeginQpcMs = mlv_stage_timing_now() * 1000.0;
    g_openGlReconSwaps = 0;
    g_openGlPresentFailed = false;
    g_lastOpenGlReconSwapSerial = 0;

    GpuDisplayWindow *win = g_activeWindow.load(std::memory_order_acquire);
    if ( !win ) return;
    if ( win->m_pendingPresentationSerialValid )
        g_lastOpenGlReconSwapSerial = win->m_pendingPresentationSerial;
    win->m_swapTelemetryCounters = GpuWindowSwapTelemetryCounters();
    // GPU-WINDOW-FATE-TELEMETRY-FAIL-PATH-1: a frame accepted before this session and still
    // open gets its fate inside it; carrying it in keeps the session's fate balance exact.
    win->m_swapTelemetryCounters.fateCarriedInOpen = win->m_presentFateSlot.open ? 1 : 0;
    win->m_tailWindow.dropQtPaintStamp();   // PLAYBACK-PRESENT-TAIL-TIMING-1 r4 (G2)
}

GpuWindowSwapTelemetrySnapshot GpuDisplayWindow::swapTelemetrySnapshot()
{
    // PLAYBACK-CUDA-HONOUR-SCALE-1 r3: called once at play stop by the smoke summary,
    // for the window and the viewport routes alike, whatever the swap telemetry does.
    qInfo().noquote()
        << QStringLiteral(
               "playback_smoke.reduced_hnyquist_summary session=%1 "
               "reduced_hnyquist_frames=%2 reduced_hnyquist_refusals=%3" )
               .arg( g_reducedHnyquistSessionId )
               .arg( gpuAmazeDebayerReducedHnyquistFrames() - g_reducedHnyquistFramesAtBegin )
               .arg( gpuAmazeDebayerReducedHnyquistRefusals() - g_reducedHnyquistRefusalsAtBegin );
    // r4: a new line, so no parsed format string changes.
    const quint64 tentFrames = mlvDualIsoPhaseTentShrinkFrames() - g_phaseTentFramesAtBegin;
    const quint64 tentMicros = mlvDualIsoPhaseTentShrinkMicros() - g_phaseTentMicrosAtBegin;
    qInfo().noquote()
        << QStringLiteral(
               "playback_smoke.reduced_phase_tent_summary session=%1 "
               "reduced_phase_tent_frames=%2 reduced_shrink_ms=%3 hnyquist_on=%4" )
               .arg( g_reducedHnyquistSessionId )
               .arg( tentFrames )
               .arg( tentFrames ? double(tentMicros) / 1000.0 / double(tentFrames) : 0.0, 0, 'f', 3 )
               .arg( kReducedHnyquistOnReducedPresents );
    // Telemetry off: return the default (telemetryEnabled=false) snapshot before any clock sample
    // or state change; no session was ever opened by resetSwapTelemetry either.
    if ( !swapTelemetryEnabled() ) return GpuWindowSwapTelemetrySnapshot();
    // Closes the session: called once, at playback-smoke session end. Deactivating
    // before returning means any swap that happens later in this same synchronous
    // call stack -- e.g. a queued or screenshot-capture swap after the gate -- is not
    // recorded under this (now-finished) session, so this summary and every
    // already-emitted per-swap gpu_window.swap line always agree.
    const double gateQpcMs = mlv_stage_timing_now() * 1000.0;

    GpuWindowSwapTelemetrySnapshot snapshot;
    snapshot.telemetryEnabled = swapTelemetryEnabled();
    snapshot.sessionId = g_swapTelemetrySessionId;
    g_swapTelemetrySessionActive = false;

    GpuDisplayWindow *win = g_activeWindow.load(std::memory_order_acquire);
    if ( !win ) return snapshot;
    win->m_tailWindow.dropQtPaintStamp();   // PLAYBACK-PRESENT-TAIL-TIMING-1 r4 (G2)
    snapshot.windowActive = true;
    snapshot.summary = GpuWindowSwapTelemetryPolicy::summarize(
        win->m_swapTelemetryCounters, g_swapTelemetrySessionBeginQpcMs, gateQpcMs, &win->m_presentFateSlot );
    return snapshot;
}

bool GpuDisplayWindow::openGlPresentFailed(quint64 sessionId)
{
    return g_swapTelemetrySessionActive && sessionId == g_swapTelemetrySessionId && g_openGlPresentFailed;
}

quint64 GpuDisplayWindow::confirmedOpenGlReconSwaps(quint64 sessionId)
{
    return g_swapTelemetrySessionActive && sessionId == g_swapTelemetrySessionId
        ? g_openGlReconSwaps : 0;
}

void GpuDisplayWindow::noteRealSwap(double swapReturnStageTime)
{
    if ( !swapTelemetryEnabled() ) return;
    // Closed session (past the gate, or no session begun yet): a queued or
    // screenshot-capture swap must not be attributed to a finished session.
    if ( !g_swapTelemetrySessionActive ) return;

    const double qpcMs = swapReturnStageTime * 1000.0;
    const quint64 swapSerial = ++m_swapTelemetryCounters.swapCount;
    const QString utc = QDateTime::currentDateTimeUtc().toString( Qt::ISODateWithMs );

    SwapTelemetryRecord record;
    record.swapSerial = swapSerial;
    record.qpcMs = qpcMs;
    record.presentedSerial = m_presentedSerial;
    record.presentedSerialValid = m_presentedSerialValid;
    m_swapTelemetryRing[ static_cast<std::size_t>( ( swapSerial - 1 ) % kSwapTelemetryRingCapacity ) ] = record;

    if ( swapSerial == 1 )
    {
        m_swapTelemetryCounters.firstSwapQpcMs = qpcMs;
        m_swapTelemetryCounters.firstSwapUtc = utc;
    }
    else
    {
        const double gapMs = qpcMs - m_swapTelemetryCounters.lastSwapQpcMs;
        if ( gapMs > m_swapTelemetryCounters.maxGapMs )
        {
            m_swapTelemetryCounters.maxGapMs = gapMs;
            m_swapTelemetryCounters.maxGapBeforeSerial = swapSerial - 1;
            m_swapTelemetryCounters.maxGapAfterSerial = swapSerial;
        }
    }
    m_swapTelemetryCounters.lastSwapQpcMs = qpcMs;
    m_swapTelemetryCounters.lastSwapUtc = utc;

    // CUDA-PLAYBACK-PRESENT-CADENCE-2 round 1: new-frame counting, gated on the same
    // predicate the behaviour test exercises without a live GL window (see
    // GpuWindowSwapTelemetryPolicy::isNewFrameSwap). Uses this swap's own record, not
    // m_presentedSerial/m_presentedSerialValid directly, so it always agrees with the
    // presented_serial/presented_serial_valid fields the per-swap log line above (or its
    // suppressed LIGHT-arm equivalent) would have printed for this exact swap.
    if ( GpuWindowSwapTelemetryPolicy::isNewFrameSwap(
             record.presentedSerialValid, record.presentedSerial,
             m_swapTelemetryCounters.lastCountedNewFramePresentedSerial ) )
    {
        const bool isFirstNewFrame = m_swapTelemetryCounters.newFrameSwapCount == 0;
        ++m_swapTelemetryCounters.newFrameSwapCount;
        if ( isFirstNewFrame )
        {
            m_swapTelemetryCounters.newFrameFirstSwapQpcMs = qpcMs;
        }
        else
        {
            const double newFrameGapMs = qpcMs - m_swapTelemetryCounters.newFrameLastSwapQpcMs;
            m_swapTelemetryCounters.newFrameGapSamplesMs.push_back( newFrameGapMs );
            if ( newFrameGapMs > m_swapTelemetryCounters.newFrameMaxGapMs )
            {
                m_swapTelemetryCounters.newFrameMaxGapMs = newFrameGapMs;
                m_swapTelemetryCounters.newFrameMaxGapBeforePresentedSerial =
                    m_swapTelemetryCounters.lastCountedNewFramePresentedSerial;
                m_swapTelemetryCounters.newFrameMaxGapAfterPresentedSerial = record.presentedSerial;
            }
        }
        m_swapTelemetryCounters.newFrameLastSwapQpcMs = qpcMs;
        m_swapTelemetryCounters.lastCountedNewFramePresentedSerial = record.presentedSerial;
    }

    if ( swapTelemetryPerEventLogEnabled() )
    {
        qInfo().noquote()
            << QStringLiteral(
                   "gpu_window.swap session=%1 serial=%2 qpc_ms=%3 utc=%4 "
                   "presented_serial=%5 presented_serial_valid=%6" )
                   .arg( static_cast<qulonglong>( g_swapTelemetrySessionId ) )
                   .arg( static_cast<qulonglong>( record.swapSerial ) )
                   .arg( record.qpcMs, 0, 'f', 3 )
                   .arg( utc )
                   .arg( static_cast<qulonglong>( record.presentedSerial ) )
                   .arg( record.presentedSerialValid ? 1 : 0 );
    }
}

void GpuDisplayWindow::noteSwapCall(double swapCallMs)
{
    if ( !swapTelemetryEnabled() ) return;
    if ( !g_swapTelemetrySessionActive ) return;
    if ( m_swapTelemetryCounters.swapCallSamplesMs.empty() )
    {
        m_swapTelemetryCounters.wglSwapIntervalAtFirstTimedSwap =
            wglSwapIntervalActual(m_wglGetSwapIntervalExt);
    }
    m_swapTelemetryCounters.swapCallSamplesMs.push_back(swapCallMs);
}

void GpuDisplayWindow::noteSupersededBeforePaint(quint64 supersedingSerial)
{
    if ( !swapTelemetryEnabled() ) return;
    // GPU-WINDOW-FATE-TELEMETRY-FAIL-PATH-1: the window holds exactly one pending frame, not a
    // queue. Its fate lives in m_presentFateSlot, which only the fate hooks write: a frame
    // still open there was accepted and never seen by a paint, so this submission supersedes
    // it. (The old test, the texture-presentation flag paintGL sets, is also dropped by refusals,
    // clears, staged-slot adoption and texture loss, so a painted frame read as superseded.) The slot
    // moves even outside a session, so a frame accepted and painted (or cleared) between sessions
    // is closed and cannot be counted as superseded in the next one; a frame still open at the next
    // session begin is carried in (fateCarriedInOpen) and its fate counts there. Only the counting
    // is session-gated (counters == nullptr).
    GpuWindowSwapTelemetryCounters *counters =
        g_swapTelemetrySessionActive ? &m_swapTelemetryCounters : nullptr;
    const quint64 supersededSerial = m_presentFateSlot.serial;
    const GpuWindowPresentFate closed =
        GpuWindowSwapTelemetryPolicy::noteSubmitAccepted( m_presentFateSlot, counters, supersedingSerial );

    if ( counters && closed == GpuWindowPresentFate::SupersededBeforePaint && swapTelemetryPerEventLogEnabled() )
    {
        qInfo().noquote()
            << QStringLiteral(
                   "gpu_window.present_fate session=%1 fate=superseded_before_paint "
                   "superseded_serial=%2 superseded_by_serial=%3" )
                   .arg( static_cast<qulonglong>( g_swapTelemetrySessionId ) )
                   .arg( static_cast<qulonglong>( supersededSerial ) )
                   .arg( static_cast<qulonglong>( supersedingSerial ) );
    }
}

void GpuDisplayWindow::noteRefusedAtSubmit(quint64 serial)
{
    if ( !swapTelemetryEnabled() ) return;
    // A refused submit never reaches the pending slot: whatever frame it holds keeps its own
    // fate. The free-text refusal reason stays out of this line.
    if ( !g_swapTelemetrySessionActive ) return;
    GpuWindowSwapTelemetryPolicy::noteSubmitRefused( &m_swapTelemetryCounters, serial );
    if ( swapTelemetryPerEventLogEnabled() )
    {
        qInfo().noquote()
            << QStringLiteral( "gpu_window.present_fate session=%1 fate=refused_at_submit serial=%2" )
                   .arg( static_cast<qulonglong>( g_swapTelemetrySessionId ) )
                   .arg( static_cast<qulonglong>( serial ) );
    }
}

void GpuDisplayWindow::notePaintFate(bool drew)
{
    if ( !swapTelemetryEnabled() ) return;
    GpuWindowSwapTelemetryCounters *counters =
        g_swapTelemetrySessionActive ? &m_swapTelemetryCounters : nullptr;
    const quint64 serial = m_presentFateSlot.serial;
    const GpuWindowPresentFate closed =
        GpuWindowSwapTelemetryPolicy::notePaint( m_presentFateSlot, counters, drew );
    if ( counters && closed == GpuWindowPresentFate::RefusedAtPaint && swapTelemetryPerEventLogEnabled() )
    {
        qInfo().noquote()
            << QStringLiteral( "gpu_window.present_fate session=%1 fate=refused_at_paint serial=%2" )
                   .arg( static_cast<qulonglong>( g_swapTelemetrySessionId ) )
                   .arg( static_cast<qulonglong>( serial ) );
    }
}

void GpuDisplayWindow::noteClearFate()
{
    if ( !swapTelemetryEnabled() ) return;
    GpuWindowSwapTelemetryCounters *counters =
        g_swapTelemetrySessionActive ? &m_swapTelemetryCounters : nullptr;
    const quint64 serial = m_presentFateSlot.serial;
    const GpuWindowPresentFate closed = GpuWindowSwapTelemetryPolicy::noteClear( m_presentFateSlot, counters );
    if ( counters && closed == GpuWindowPresentFate::ClearedBeforePaint && swapTelemetryPerEventLogEnabled() )
    {
        qInfo().noquote()
            << QStringLiteral( "gpu_window.present_fate session=%1 fate=cleared_before_paint serial=%2" )
                   .arg( static_cast<qulonglong>( g_swapTelemetrySessionId ) )
                   .arg( static_cast<qulonglong>( serial ) );
    }
}

bool GpuDisplayWindow::installInPreview(QGraphicsView *view)
{
    if ( !view || !isRequestedByEnvironment() ) return false;
    if ( g_activeWindow ) return true;

    GpuDisplayWindow *win = new GpuDisplayWindow();
    QWidget *container = QWidget::createWindowContainer(win);
    container->setObjectName(QStringLiteral("gpuDisplayWindowContainer"));
    container->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);
    container->setFocusPolicy(Qt::NoFocus);

    QWidget *host = view->parentWidget();
    win->m_replacedView = view;
    win->m_containerWidget = container;
    win->m_hostWidget = host;
    bool placed = false;
    if ( host && host->layout() )
    {
        if ( QGridLayout *grid = qobject_cast<QGridLayout *>(host->layout()) )
        {
            const int idx = grid->indexOf(view);
            if ( idx >= 0 )
            {
                int r = 0, c = 0, rs = 1, cs = 1;
                grid->getItemPosition(idx, &r, &c, &rs, &cs);
                grid->removeWidget(view);   // clean swap: don't leave two items in the cell
                container->setParent(host);
                grid->addWidget(container, r, c, rs, cs);
                win->m_placedInGrid = true;
                win->m_gridRow = r;
                win->m_gridCol = c;
                win->m_gridRowSpan = rs;
                win->m_gridColSpan = cs;
                placed = true;
            }
        }
        if ( !placed )
        {
            host->layout()->replaceWidget(view, container);
            win->m_placedInLayout = true;
            placed = true;
        }
    }
    if ( !placed )
    {
        container->setParent(host ? host : view);
        container->setGeometry(view->geometry());
        container->raise();
    }
    view->hide();
    container->show();

    g_installedWindow = win;
    g_activeWindow.store(win, std::memory_order_release);
    qInfo() << "Experimental GPU window viewport enabled via"
            << environmentVariableName()
            << "- preview renders through a QOpenGLWindow (createWindowContainer).";
    return true;
}

bool GpuDisplayWindow::presentImageIfActive(const QImage &image,
                                            const QSize &displaySize,
                                            quint64 presentationSerial)
{
    QMutexLocker lock(&g_activeMutex);
    GpuDisplayWindow *win = g_activeWindow.load(std::memory_order_acquire);
    if ( !win ) return false;

    if ( QThread::currentThread() == win->thread() )
    {
        if ( win->shouldFailClosedToCpuView() )
        {
            g_activeWindow.store(nullptr, std::memory_order_release);
            lock.unlock();
            win->restoreReplacedView();
            return false;
        }
        // Same (GUI) thread: setPresentedImage deep-copies synchronously, and the
        // destructor runs on this same thread, so there is no race here.
        win->setPresentedImage(image, displaySize, presentationSerial);
    }
    else
    {
        // Render thread: the source QImage is often a NON-owning view over a frame
        // buffer the prefetch pipeline frees right after this returns. Deep-copy NOW
        // (while it is alive) so the deferred GUI-thread upload reads owned memory --
        // the copy() inside setPresentedImage would run too late. The mutex keeps the
        // destructor from freeing `win` between this load and the queued post.
        const QImage owned = image.copy();
        QMetaObject::invokeMethod(win, [win, owned, displaySize, presentationSerial]() {
                                      win->setPresentedImageInternal(owned, displaySize, presentationSerial, true);
                                  },
                                  Qt::QueuedConnection);
    }
    return true;
}

bool GpuDisplayWindow::presentRgb16IfActive(const uint16_t *imageData,
                                            int width,
                                            int height,
                                            const GpuDisplayViewport::PresentationOptions &options,
                                            const QSize &displaySize)
{
    QMutexLocker lock(&g_activeMutex);
    GpuDisplayWindow *win = g_activeWindow.load(std::memory_order_acquire);
    if ( !win || QThread::currentThread() != win->thread() ) return false;
    if ( win->shouldFailClosedToCpuView() )
    {
        g_activeWindow.store(nullptr, std::memory_order_release);
        lock.unlock();
        win->restoreReplacedView();
        return false;
    }
    const bool ok = win->setPresentedRgb16(imageData, width, height, options, displaySize);
    if ( !ok && win->shouldFailClosedToCpuView() )
    {
        g_activeWindow.store(nullptr, std::memory_order_release);
        lock.unlock();
        win->restoreReplacedView();
        return false;
    }
    return ok;
}

void GpuDisplayWindow::setRequireHardwareGlIfActive(bool required)
{
    QMutexLocker lock(&g_activeMutex);
    GpuDisplayWindow *win = g_activeWindow.load(std::memory_order_acquire);
    if ( !win || QThread::currentThread() != win->thread() ) return;
    win->m_requireHardwareGl = required;
}

void GpuDisplayWindow::setSuspendedForZoom(bool suspended)
{
    GpuDisplayWindow *win = g_installedWindow.data();
    if ( !win || QThread::currentThread() != win->thread() ) return;
    if ( win->m_restoredToCpuView ) return;
    const bool wantSuspend = playback_backend::gpuWindowShouldSuspendForZoom(!suspended, win->m_restoredToCpuView);
    if ( wantSuspend == win->m_suspendedForZoom ) return;
    if ( wantSuspend )
    {
        win->m_suspendedForZoom = true;
        {
            QMutexLocker lock(&g_activeMutex);
            if ( g_activeWindow.load(std::memory_order_acquire) == win )
                g_activeWindow.store(nullptr, std::memory_order_release);
        }
        win->swapToReplacedView();
    }
    else
    {
        win->m_suspendedForZoom = false;
        win->swapToGlContainer();
        {
            QMutexLocker lock(&g_activeMutex);
            g_activeWindow.store(win, std::memory_order_release);
        }
    }
}

bool GpuDisplayWindow::shouldFailClosedToCpuView() const
{
    const QOpenGLContext *glContext = context();
    return playback_backend::gpuWindowMustRestoreCpuView(
        isExposed(),
        glContext != nullptr && glContext->isValid(),
        m_glInitialized,
        m_glVersionMajor,
        m_glVersionMinor,
        m_isSoftwareRenderer,
        m_programLinkFailed,
        m_requireHardwareGl,
        m_isCoreProfile);
}

QString GpuDisplayWindow::failClosedReason() const
{
    const QOpenGLContext *glContext = context();
    if ( !glContext || !glContext->isValid() ) return QStringLiteral("OpenGL context unavailable");
    if ( m_programLinkFailed ) return QStringLiteral("OpenGL shader failed");
    if ( m_glInitialized && m_isCoreProfile ) return QStringLiteral("OpenGL Core Profile unsupported");
    if ( m_glInitialized && m_isSoftwareRenderer ) return QStringLiteral("software OpenGL renderer");
    if ( m_glInitialized && (m_glVersionMajor < 3 || (m_glVersionMajor == 3 && m_glVersionMinor < 3)) )
        return QStringLiteral("OpenGL < 3.3");
    return QStringLiteral("OpenGL unavailable");
}

void GpuDisplayWindow::scheduleFailClosedToCpuView()
{
    if (g_swapTelemetrySessionActive) g_openGlPresentFailed = true;
    if ( m_restoreScheduled || m_restoredToCpuView ) return;
    m_restoreScheduled = true;
    // Lock-free clear: scheduleFailClosedToCpuView() can run inside paintGL() -> ensureProgram(),
    // which may already be invoked while g_activeMutex is held (grabPresentedFramebufferIfActive /
    // paintPendingNowIfActive). Using compare_exchange_strong avoids any re-entrant mutex deadlock.
    GpuDisplayWindow *expected = this;
    g_activeWindow.compare_exchange_strong(expected, nullptr, std::memory_order_acq_rel, std::memory_order_acquire);
    QMetaObject::invokeMethod(this, [this]() {
        restoreReplacedView();
    }, Qt::QueuedConnection);
}

void GpuDisplayWindow::swapToReplacedView()
{
    if ( m_hostWidget && m_hostWidget->layout() && m_containerWidget && m_replacedView )
    {
        if ( m_placedInGrid )
        {
            if ( QGridLayout *grid = qobject_cast<QGridLayout *>(m_hostWidget->layout()) )
            {
                grid->removeWidget(m_containerWidget);
                grid->addWidget(m_replacedView, m_gridRow, m_gridCol, m_gridRowSpan, m_gridColSpan);
            }
        }
        else if ( m_placedInLayout )
        {
            QLayoutItem *oldItem = m_hostWidget->layout()->replaceWidget(m_containerWidget, m_replacedView);
            delete oldItem;
        }
    }
    if ( m_containerWidget ) m_containerWidget->hide();
    if ( m_replacedView )
    {
        m_replacedView->show();
        if ( !m_placedInGrid && !m_placedInLayout ) m_replacedView->raise();
    }
}

void GpuDisplayWindow::swapToGlContainer()
{
    if ( m_hostWidget && m_hostWidget->layout() && m_containerWidget && m_replacedView )
    {
        if ( m_placedInGrid )
        {
            if ( QGridLayout *grid = qobject_cast<QGridLayout *>(m_hostWidget->layout()) )
            {
                grid->removeWidget(m_replacedView);
                grid->addWidget(m_containerWidget, m_gridRow, m_gridCol, m_gridRowSpan, m_gridColSpan);
            }
        }
        else if ( m_placedInLayout )
        {
            QLayoutItem *oldItem = m_hostWidget->layout()->replaceWidget(m_replacedView, m_containerWidget);
            delete oldItem;
        }
    }
    if ( m_replacedView ) m_replacedView->hide();
    if ( m_containerWidget )
    {
        m_containerWidget->show();
        if ( !m_placedInGrid && !m_placedInLayout ) m_containerWidget->raise();
    }
}

void GpuDisplayWindow::restoreReplacedView()
{
    if ( m_restoredToCpuView ) return;
    m_restoredToCpuView = true;
    m_suspendedForZoom = false;
    GpuDisplayWindow *expected = this;
    g_activeWindow.compare_exchange_strong(expected, nullptr, std::memory_order_acq_rel, std::memory_order_acquire);
    const QString reason = failClosedReason();
    qWarning().nospace()
        << "gpu_window failing closed to CPU QGraphicsView (reason=\"" << reason << "\""
        << ", exposed=" << isExposed()
        << ", context_valid=" << (context() != nullptr && context()->isValid())
        << ", gl_initialized=" << m_glInitialized
        << ", gl=" << m_glVersionMajor << "." << m_glVersionMinor
        << ", software_renderer=" << m_isSoftwareRenderer
        << ", renderer=" << m_rendererDescription
        << ", program_link_failed=" << m_programLinkFailed
        << ", require_hardware_gl=" << m_requireHardwareGl << ").";

    swapToReplacedView();
    emit cpuViewRestored(reason);
}

bool GpuDisplayWindow::supportsPreviewProcessingShaderIfActive()
{
    QMutexLocker lock(&g_activeMutex);
    GpuDisplayWindow *win = g_activeWindow.load(std::memory_order_acquire);
    if ( !win || QThread::currentThread() != win->thread() || !win->m_glInitialized ) return false;
    return !win->m_previewProcessingShaderRefused
        && playback_backend::openGlDisplayShaderEligible(
            win->m_glVersionMajor,
            win->m_glVersionMinor,
            win->m_isSoftwareRenderer,
            llrpGpuCudaSuppressed() != 0,
            true,
            win->m_isCoreProfile);
}

bool GpuDisplayWindow::previewProcessingShaderRefusedIfActive()
{
    QMutexLocker lock(&g_activeMutex);
    GpuDisplayWindow *win = g_activeWindow.load(std::memory_order_acquire);
    if ( !win || QThread::currentThread() != win->thread() || !win->m_glInitialized ) return false;
    return win->m_previewProcessingShaderRefused
        || !playback_backend::openGlDisplayShaderEligible(
            win->m_glVersionMajor,
            win->m_glVersionMinor,
            win->m_isSoftwareRenderer,
            llrpGpuCudaSuppressed() != 0,
            true);
}

bool GpuDisplayWindow::refuseComputeAfterFailedPresent()
{
    QMutexLocker lock(&g_activeMutex);
    GpuDisplayWindow *win = g_activeWindow.load(std::memory_order_acquire);
    if (!win || QThread::currentThread() != win->thread() || win->m_glComputeRedrawRequested) return false;
    win->m_glComputeRedrawRequested = true;
    win->m_supportsGl43Compute = false;
    return true;
}

bool GpuDisplayWindow::supportsGl43ComputeIfActive()
{
    if (!playback_backend::openGlComputeRequested()) return false;
    QMutexLocker lock(&g_activeMutex);
    GpuDisplayWindow *win = g_activeWindow.load(std::memory_order_acquire);
    if ( !win || QThread::currentThread() != win->thread() || !win->m_glInitialized.load(std::memory_order_acquire) ) return false;
    return playback_backend::useOpenGlCompute(
        playback_backend::openGlComputeRequested(), win->m_supportsGl43Compute.load(std::memory_order_acquire),
        win->m_gl43ComputeShaderFailed.load(std::memory_order_acquire), llrpGpuCudaSuppressed() != 0 );
}

bool GpuDisplayWindow::gl43ComputeAvailableIfActiveAnyThread()
{
    if (!playback_backend::openGlComputeRequested()) return false;
    QMutexLocker lock(&g_activeMutex);
    GpuDisplayWindow *win = g_activeWindow.load(std::memory_order_acquire);
    if ( !win || !win->m_glInitialized.load(std::memory_order_acquire) ) return false;
    return playback_backend::useOpenGlCompute(
        playback_backend::openGlComputeRequested(), win->m_supportsGl43Compute.load(std::memory_order_acquire),
        win->m_gl43ComputeShaderFailed.load(std::memory_order_acquire), llrpGpuCudaSuppressed() != 0 );
}

bool GpuDisplayWindow::clearIfActive()
{
    QMutexLocker lock(&g_activeMutex);
    GpuDisplayWindow *win = g_activeWindow.load(std::memory_order_acquire);
    if ( !win ) return false;

    if ( QThread::currentThread() == win->thread() )
        win->clearPresented();
    else
        QMetaObject::invokeMethod(win, [win]() { win->clearPresented(); }, Qt::QueuedConnection);
    return true;
}

bool GpuDisplayWindow::presentAmazePostWbTextureIfActive(
    const float *rawFrame,
    int width,
    int height,
    int blackLevel,
    const double wbMultipliers[3],
    const GpuDisplayViewport::PresentationOptions &options,
    const QSize &displaySize,
    QString *reason,
    QString *rendererDescription,
    GpuAmazeDebayerBackendTiming *timing)
{
    QMutexLocker lock(&g_activeMutex);
    GpuDisplayWindow *win = g_activeWindow.load(std::memory_order_acquire);
    if ( !win )
    {
        if ( reason ) *reason = QStringLiteral("GPU window AMaZE texture-present requires an active GPU display window");
        return false;
    }
    if ( QThread::currentThread() != win->thread() )
    {
        if ( reason ) *reason = QStringLiteral("GPU window AMaZE texture-present must run on the GUI thread");
        return false;
    }
    return win->setPresentedAmazePostWbTexture(
        rawFrame,
        width,
        height,
        blackLevel,
        wbMultipliers,
        options,
        displaySize,
        reason,
        rendererDescription,
        timing);
}

bool GpuDisplayWindow::presentGpuPlaybackReconAmazePostWbTextureIfActive(
    const uint16_t *rawInputBayer14,
    size_t rawInputBayer14Words,
    const llrpGpuPlaybackReconState_t *state,
    int blackLevel,
    const double wbMultipliers[3],
    const GpuDisplayViewport::PresentationOptions &options,
    QString *reason,
    llrpGpuPlaybackReconTiming_t *timing,
    QString *handoffMode,
    bool validationProbeTexture,
    const uint16_t *retainedDeviceBayer16,
    int retainedDeviceWidth,
    int retainedDeviceHeight,
    int displayWidth,
    int displayHeight,
    quint64 presentationSerial)
{
    QMutexLocker lock(&g_activeMutex);
    GpuDisplayWindow *win = g_activeWindow.load(std::memory_order_acquire);
    if ( !win )
    {
        if ( reason ) *reason = QStringLiteral("GPU window texture-present requires an active GPU display window");
        return false;
    }
    if ( QThread::currentThread() != win->thread() )
    {
        if ( reason ) *reason = QStringLiteral("GPU window texture-present must run on the GUI thread");
        return false;
    }
    return win->setPresentedGpuPlaybackReconAmazePostWbTexture(
        rawInputBayer14,
        rawInputBayer14Words,
        state,
        blackLevel,
        wbMultipliers,
        options,
        reason,
        timing,
        handoffMode,
        validationProbeTexture,
        retainedDeviceBayer16,
        retainedDeviceWidth,
        retainedDeviceHeight,
        displayWidth,
        displayHeight,
        presentationSerial);
}

bool GpuDisplayWindow::prewarmPlaybackReconRouteIfActive(int texWidth, int texHeight, QString *summary)
{
    GpuDisplayWindow *win = nullptr;
    {
        QMutexLocker lock(&g_activeMutex);
        win = g_activeWindow.load(std::memory_order_acquire);
        if ( !win )
        {
            if ( summary ) *summary = QStringLiteral("ok=0 reason=no_active_window");
            return false;
        }
        if ( QThread::currentThread() != win->thread() )
        {
            if ( summary ) *summary = QStringLiteral("ok=0 reason=not_gui_thread");
            return false;
        }
    }
    // r2: the warm runs WITHOUT g_activeMutex (r1 held it 133-470 ms, blocking every render-thread present that posts
    // through it). The window is only destroyed on this (GUI) thread, and the warm never runs the event loop, so it
    // stays alive for the whole warm.
    return win->prewarmPlaybackReconRoute(texWidth, texHeight, summary);
}

void GpuDisplayWindow::releaseStagedPlaybackReconSlotIfActive()
{
    GpuDisplayWindow *win = nullptr;
    {
        QMutexLocker lock(&g_activeMutex);
        win = g_activeWindow.load(std::memory_order_acquire);
        if ( !win || QThread::currentThread() != win->thread() ) return;
    }
    // like the prewarm: GUI thread, no g_activeMutex (the window is only destroyed on this thread)
    win->releaseStagedReconSlot();
}

bool GpuDisplayWindow::warmStagedReconSlotFromDeviceBayer16IfActive(const uint16_t *deviceBayer16,
                                                                    int width,
                                                                    int height,
                                                                    int blackLevel,
                                                                    const double wbMultipliers[3],
                                                                    bool reducedHnyquist,
                                                                    double *kernelMs,
                                                                    QString *reason,
                                                                    GpuAmazeDebayerBackendTiming *amazeTiming,
                                                                    uint64_t frame,
                                                                    uint64_t setClipCountAfter,
                                                                    uint64_t setLutsCountAfter,
                                                                    uint64_t setPatternCountAfter,
                                                                    uint64_t configureGenerationAfter,
                                                                    QString *reuseCapture,
                                                                    const playback_warm_output_reuse::PreparedState *warmState)
{
    if ( kernelMs ) *kernelMs = 0.0;
    if ( amazeTiming ) *amazeTiming = GpuAmazeDebayerBackendTiming();
    if ( reuseCapture ) *reuseCapture = QStringLiteral("none");
    GpuDisplayWindow *win = nullptr;
    {
        QMutexLocker lock(&g_activeMutex);
        win = g_activeWindow.load(std::memory_order_acquire);
        if ( !win )
        {
            if ( reason ) *reason = QStringLiteral("no_active_window");
            return false;
        }
        if ( QThread::currentThread() != win->thread() )
        {
            if ( reason ) *reason = QStringLiteral("not_gui_thread");
            return false;
        }
    }
    // like the prewarm: GUI thread, no g_activeMutex (the window is only destroyed on this thread)
    return win->warmStagedReconSlotFromDeviceBayer16(deviceBayer16, width, height, blackLevel, wbMultipliers,
                                                     reducedHnyquist, kernelMs, reason, amazeTiming,
                                                     frame, setClipCountAfter, setLutsCountAfter, setPatternCountAfter,
                                                     configureGenerationAfter, reuseCapture, warmState);
}

/* PLAYBACK-STARTUP-WAIT-S1-RECON-WARM-RUN-1 Row W: the first recon present's AMaZE call (device Bayer16 -> RGBA16, the
 * retained-device branch of setPresentedGpuPlaybackReconAmazePostWbTexture), run while paused into the staged output
 * the first Play-present adopts. The staged pair stays staged; m_texture, m_gpuReconSourceTexture and the pending
 * frame are untouched and nothing is painted, so what the window shows is unchanged. */
bool GpuDisplayWindow::warmStagedReconSlotFromDeviceBayer16(const uint16_t *deviceBayer16,
                                                            int width,
                                                            int height,
                                                            int blackLevel,
                                                            const double wbMultipliers[3],
                                                            bool reducedHnyquist,
                                                            double *kernelMs,
                                                            QString *reason,
                                                            GpuAmazeDebayerBackendTiming *amazeTiming,
                                                            uint64_t frame,
                                                            uint64_t setClipCountAfter,
                                                            uint64_t setLutsCountAfter,
                                                            uint64_t setPatternCountAfter,
                                                            uint64_t configureGenerationAfter,
                                                            QString *reuseCapture,
                                                            const playback_warm_output_reuse::PreparedState *warmState)
{
    if ( reuseCapture ) *reuseCapture = QStringLiteral("none");
    // PLAYBACK-STARTUP-WAIT-S1-FIRST-PRESENT-WARM-OUTPUT-REUSE-1 R2: whatever this warm does, an older key no longer
    // describes the staged output
    clearStagedReconWarmKey();
    if ( !deviceBayer16 || width <= 0 || height <= 0 )
    {
        if ( reason ) *reason = QStringLiteral("no_device_output");
        return false;
    }
    // a window/fullscreen toggle or context loss freed the staged pair (cleanupGLResources): nothing to warm into
    if ( !m_stagedReconOutput || !m_stagedReconSource )
    {
        if ( reason ) *reason = QStringLiteral("no_staged_slot");
        return false;
    }
    if ( m_stagedReconWidth != width || m_stagedReconHeight != height )
    {
        if ( reason ) *reason = QStringLiteral("staged_slot_size_mismatch");
        return false;
    }
    QOpenGLContext *glContext = context();
    if ( !glContext || !isValid() )
    {
        if ( reason ) *reason = QStringLiteral("no_gl_context");
        return false;
    }
    // the present would refuse this too (playbackReducedHnyquistPresentRefused)
    if ( reducedHnyquist && !gpuAmazeDebayerReducedHnyquistAvailable() )
    {
        if ( reason ) *reason = gpuAmazeDebayerReducedHnyquistMissingReason();
        return false;
    }
    const bool needsCurrent = QOpenGLContext::currentContext() != glContext;
    if ( needsCurrent ) makeCurrent();
    if ( !glContext->isValid() || QOpenGLContext::currentContext() != glContext ) return false;
    GpuAmazeDebayerBackendTiming timing;
    QString amazeReason;
    // PLAYBACK-STARTUP-WAIT-S1-FIRST-AMAZE-AT-PLAY-1 Row 0: this AMaZE run is probed (SM MHz, device time)
    gpuAmazeDebayerArmProbe(1);
    const bool amazeOk =
        gpuAmazeDebayerRenderPostWbGlTextureFromDeviceBayer16(deviceBayer16,
                                                              m_stagedReconOutput->textureId(),
                                                              width,
                                                              height,
                                                              blackLevel,
                                                              wbMultipliers,
                                                              &amazeReason,
                                                              nullptr,
                                                              &timing,
                                                              reducedHnyquist);
    gpuAmazeDebayerArmProbe(0);
    // R2: ONLY after the warm's AMaZE succeeded is the staged output what Play frame 0's AMaZE would write: capture
    // its exact input, then key it. A failed capture leaves the key invalid (Play runs AMaZE).
    // WARM-RECON-DETERMINISM-1 r2 (sol r1 B1): with the reuse off (the default) nothing is captured -- no device or
    // pinned allocation, copy, sync or retained storage -- and the line says reuse_capture=none
    if ( amazeOk && playbackWarmOutputReuseEnabled() )
    {
        quint64 captureId = 0;
        QString captureWhy;
        if ( gpuAmazeDebayerCaptureInputBayer16(deviceBayer16, width, height, &captureId, &captureWhy) )
        {
            playback_warm_output_reuse::Key key;
            key.valid = true;
            key.frame = frame;
            key.width = width;
            key.height = height;
            key.blackLevel = blackLevel;
            key.wb[0] = wbMultipliers[0];
            key.wb[1] = wbMultipliers[1];
            key.wb[2] = wbMultipliers[2];
            key.reducedHnyquist = reducedHnyquist;
            key.setClipCountAfterWarm = setClipCountAfter;
            key.setLutsCountAfterWarm = setLutsCountAfter;
            key.setPatternCountAfterWarm = setPatternCountAfter;
            key.configureGenerationAfterWarm = configureGenerationAfter;
            key.captureId = captureId;
            // WARM-RECON-DETERMINISM-1 F-key: the recon constants of this input (unknown without them: never reused)
            if ( warmState ) key.state = *warmState;
            m_stagedReconWarmKey = key;
            if ( reuseCapture ) *reuseCapture = QStringLiteral("ok");
        }
        else if ( reuseCapture )
        {
            *reuseCapture = captureWhy == QLatin1String("failed") ? QStringLiteral("failed") : captureWhy;
        }
    }
    if ( needsCurrent ) doneCurrent();
    if ( kernelMs && amazeOk && timing.available ) *kernelMs = timing.kernelMs;
    if ( amazeTiming && amazeOk ) *amazeTiming = timing;
    if ( reason ) *reason = amazeReason;
    return amazeOk;
}

/* PLAYBACK-STARTUP-WAIT-PREWARM-1 Row B: pay the texture route's one-time setup while paused. Compiles the
 * preview-processing program the route draws with, and runs AMaZE once at the playback size from a temporary R16
 * texture into a temporary RGBA16 texture -- loading its kernels and sizing its live device buffers (which stay
 * allocated) -- then unregisters both from CUDA and frees them. Never touches m_texture or the pending frame, and
 * never paints: what the window shows is unchanged.
 * PLAYBACK-STARTUP-WAIT-S1-FIRST-PRESENT-SETUP-1 Row A: when staging is on and the warm succeeds, the pair is kept
 * (still registered) as m_stagedReconOutput / m_stagedReconSource instead, for the first recon present to adopt. */
bool GpuDisplayWindow::prewarmPlaybackReconRoute(int texWidth, int texHeight, QString *summary)
{
    // PLAYBACK-STARTUP-WAIT-S1-FIRST-PRESENT-WARM-OUTPUT-REUSE-1 R2: a re-run prewarm stages an unfilled output (unity
    // WB, an unwritten R16 input): no warm key survives it
    clearStagedReconWarmKey();
    QOpenGLContext *glContext = context();
    if ( !glContext || !isValid() )
    {
        if ( summary ) *summary = QStringLiteral("ok=0 reason=no_gl_context");
        return false;
    }
    if ( texWidth <= 32 || texHeight <= 32 )
    {
        if ( summary ) *summary = QStringLiteral("ok=0 reason=invalid_size");
        return false;
    }
    const bool useGl43Compute = playback_backend::useOpenGlCompute(
        playback_backend::openGlComputeRequested(), m_supportsGl43Compute,
        m_gl43ComputeShaderFailed, llrpGpuCudaSuppressed() != 0 );
    if ( playback_backend::openGlComputeRequested() && !useGl43Compute )
    {
        if ( summary ) *summary = QStringLiteral("ok=0 reason=gl_compute_unavailable");
        return false;
    }
    // r2 row d: the warm's last step unregisters the CUDA-GL cache, which holds ONE input/output pair: the live slot.
    // A window already presenting the recon route at this size is warm, and its slot is kept: no warm at all. Any
    // other slot (another size, or none) is dropped by the first Play-present's texture re-allocation anyway
    // (destroyTexture() resets both runtimes' registrations), so clearing it here costs that present nothing.
    const bool liveSlotHeld = m_texture && m_textureFromGpuRecon && m_gpuReconSourceTexture;
    if ( liveSlotHeld
      && m_texture->width() == texWidth && m_texture->height() == texHeight
      && m_gpuReconSourceTexture->width() == texWidth && m_gpuReconSourceTexture->height() == texHeight )
    {
        if ( summary )
            *summary = QStringLiteral("ok=1 width=%1 height=%2 skipped=live_slot_warm live_slot_held=1 live_slot_evicted=0 total_ms=0.000")
                .arg(texWidth)
                .arg(texHeight);
        return true;
    }
    QElapsedTimer clock;
    clock.start();
    auto nowMs = [&clock]() { return static_cast<double>(clock.nsecsElapsed()) / 1000000.0; };
    const bool needsCurrent = QOpenGLContext::currentContext() != glContext;
    if ( needsCurrent ) makeCurrent();
    if ( !glContext->isValid() || QOpenGLContext::currentContext() != glContext ) return false;
    if ( !m_glInitialized ) initializeGL();

    // PLAYBACK-STARTUP-WAIT-S1-FIRST-PRESENT-SETUP-1 Row A: a pair staged by an earlier warm goes first (CUDA reset,
    // then delete), so at most one staged pair is ever held.
    releaseStagedReconSlot();

    const double programStartMs = nowMs();
    ensurePreviewProcessingProgram();
    const double programMs = nowMs() - programStartMs;

    const double allocStartMs = nowMs();
    QOpenGLTexture *warmInput = new QOpenGLTexture(QOpenGLTexture::Target2D);
    warmInput->setFormat(QOpenGLTexture::R16_UNorm);
    warmInput->setSize(texWidth, texHeight);
    warmInput->setMipLevels(1);
    warmInput->allocateStorage(QOpenGLTexture::Red, QOpenGLTexture::UInt16);
    if (useGl43Compute)
        warmInput->setMinMagFilters(QOpenGLTexture::Nearest, QOpenGLTexture::Nearest);
    QOpenGLTexture *warmOutput = new QOpenGLTexture(QOpenGLTexture::Target2D);
    warmOutput->setFormat(QOpenGLTexture::RGBA16_UNorm);
    warmOutput->setSize(texWidth, texHeight);
    warmOutput->setMipLevels(1);
    warmOutput->allocateStorage(QOpenGLTexture::RGBA, QOpenGLTexture::UInt16);
    if (useGl43Compute)
        warmOutput->setMinMagFilters(QOpenGLTexture::Nearest, QOpenGLTexture::Nearest);
    const double allocMs = nowMs() - allocStartMs;

    const double amazeStartMs = nowMs();
    const double unityWb[3] = { 1.0, 1.0, 1.0 };
    QString amazeReason;
    GpuAmazeDebayerBackendTiming amazeTiming;
    bool amazeOk = false;
    if ( useGl43Compute )
    {
        QString reconWarmReason;
        const bool reconProgramsOk = !llrpGpuCudaSuppressed()
            && m_glComputeRecon.ensurePrograms(m_glComputeContext, &reconWarmReason);
        if ( !reconProgramsOk && m_glComputeRecon.shaderFailed() )
        {
            m_gl43ComputeShaderFailed = true;
            m_supportsGl43Compute = false;

            amazeReason = reconWarmReason;
        }
        else if ( reconProgramsOk )
        {
            amazeOk = m_glComputeAmaze.renderPostWbGlTextureFromR16GlTexture(
                m_glComputeContext,
                warmInput->textureId(),
                warmOutput->textureId(),
                texWidth,
                texHeight,
                0,
                unityWb,
                &amazeReason,
                nullptr,
                &amazeTiming);
            if ( !amazeOk && m_glComputeAmaze.shaderFailed() )
            {
                m_gl43ComputeShaderFailed = true;
                m_supportsGl43Compute = false;

            }
        }
    }
    else
    {
        // PLAYBACK-STARTUP-WAIT-S1-FIRST-AMAZE-AT-PLAY-1 Row 0: this AMaZE run is probed (SM MHz, device time)
        gpuAmazeDebayerArmProbe(1);
        amazeOk =
            gpuAmazeDebayerRenderPostWbGlTextureFromR16GlTexture(warmInput->textureId(),
                                                                 warmOutput->textureId(),
                                                                 texWidth,
                                                                 texHeight,
                                                                 0,
                                                                 unityWb,
                                                                 &amazeReason,
                                                                 nullptr,
                                                                 &amazeTiming);
        gpuAmazeDebayerArmProbe(0);
    }
    const double amazeMs = nowMs() - amazeStartMs;

    const bool staged = amazeOk && playbackRoutePrewarmStageEnabled();
    if ( staged )
    {
        // Row A: keep the warmed pair as the staged slot (PlaybackRouteStagedSlotPolicy.h). No CUDA reset here: the
        // AMaZE live cache keeps the staged output's registration, so the first recon present that adopts it neither
        // allocates nor registers again. Same sampling-edge state the realloc branch gives a new pair.
        warmInput->setWrapMode(QOpenGLTexture::ClampToEdge);
        warmOutput->setWrapMode(QOpenGLTexture::ClampToEdge);
        m_stagedReconOutput = warmOutput;
        m_stagedReconSource = warmInput;
        m_stagedReconWidth = texWidth;
        m_stagedReconHeight = texHeight;
    }
    else
    {
        if ( !gpuAmazeDebayerInlineDrainBroken() )
        {
            // unregister the temporaries from CUDA before their GL names are freed
            gpuAmazeDebayerResetR16TextureBackendResources();
            delete warmInput;
            delete warmOutput;
        }
    }
    if ( needsCurrent ) doneCurrent();

    if ( summary )
    {
        *summary = QStringLiteral("ok=%1 width=%2 height=%3 program_ms=%4 alloc_ms=%5 amaze_ms=%6 total_ms=%7 "
                                  "live_slot_held=%8 live_slot_evicted=%9 staged=%10 reason=\"%11\"")
            .arg(amazeOk ? 1 : 0)
            .arg(texWidth)
            .arg(texHeight)
            .arg(programMs, 0, 'f', 3)
            .arg(allocMs, 0, 'f', 3)
            .arg(amazeMs, 0, 'f', 3)
            .arg(nowMs(), 0, 'f', 3)
            .arg(liveSlotHeld ? 1 : 0)
            .arg(liveSlotHeld ? 1 : 0)
            .arg(staged ? 1 : 0)
            .arg(amazeReason);
        // Row 0: appended, never .arg()-substituted (the reason above is free text)
        *summary += playback_startup_split::amazeProbeFields(amazeTiming.probeAvailable, amazeTiming.probeValid,
                                                             amazeTiming.smMhzBefore, amazeTiming.smMhzAfter,
                                                             amazeTiming.deviceMs);
    }
    return amazeOk;
}

GpuPresentSetupTiming GpuDisplayWindow::lastPresentSetupTimingIfActive()
{
    QMutexLocker lock(&g_activeMutex);
    GpuDisplayWindow *win = g_activeWindow.load(std::memory_order_acquire);
    return win ? win->lastPresentSetupTiming() : GpuPresentSetupTiming();
}

GpuPresentTailTiming GpuDisplayWindow::lastPresentTailTimingIfActive()
{
    QMutexLocker lock(&g_activeMutex);
    GpuDisplayWindow *win = g_activeWindow.load(std::memory_order_acquire);
    return win ? win->m_lastPresentTailTiming : GpuPresentTailTiming();
}

void GpuDisplayWindow::noteSmokeRunnerSleepIfActive(qint64 sleptNs)
{
    if ( !swapTelemetryEnabled() ) return;
    QMutexLocker lock(&g_activeMutex);
    GpuDisplayWindow *win = g_activeWindow.load(std::memory_order_acquire);
    if ( win ) win->m_tailWindow.runnerSlept(sleptNs);
}

bool GpuDisplayWindow::readGpuReconSourceBayer16TextureIfActive(
    QByteArray *textureBytes,
    int *width,
    int *height,
    QString *reason)
{
    QMutexLocker lock(&g_activeMutex);
    GpuDisplayWindow *win = g_activeWindow.load(std::memory_order_acquire);
    if ( !win )
    {
        if ( reason ) *reason = QStringLiteral("GPU window recon-source texture readback requires an active GPU display window");
        return false;
    }
    if ( QThread::currentThread() != win->thread() )
    {
        if ( reason ) *reason = QStringLiteral("GPU window recon-source texture readback must run on the GUI thread");
        return false;
    }
    return win->readGpuReconSourceBayer16Texture(textureBytes, width, height, reason);
}

GpuDisplayWindow::GpuDisplayWindow(QWindow *parent)
    : QOpenGLWindow(QOpenGLWindow::NoPartialUpdate, parent)
    , m_program(nullptr)
    , m_previewProcessingProgram(nullptr)
    , m_texture(nullptr)
    , m_gpuReconSourceTexture(nullptr)
    , m_pendingTextureWidth(0)
    , m_pendingTextureHeight(0)
    , m_pendingDisplayWidth(0)
    , m_pendingDisplayHeight(0)
    , m_gpuReconSourceTextureCurrent(false)
    , m_pendingTextureFromGpuRecon(false)
    , m_textureFromGpuRecon(false)
    , m_texturePresentationActive(false)
    , m_textureDirty(false)
    , m_pendingPresentationSerial(0)
    , m_pendingPresentationSerialValid(false)
    , m_presentedSerial(0)
    , m_presentedSerialValid(false)
    , m_captureReadbackRequested(false)
    , m_captureReadbackSucceeded(false)
    , m_loggedContext(false)
    , m_loggedPaint(false)
    , m_loggedPresented(false)
    , m_loggedSetImage(false)
    , m_loggedSetGpuTexture(false)
{
    QSurfaceFormat fmt = format();
#ifndef Q_OS_MACOS
    if (playback_backend::openGlComputeRequested())
        fmt.setVersion(4, 3);
    else
        fmt.setVersion(3, 3);
    fmt.setProfile(QSurfaceFormat::CompatibilityProfile);
#endif
    fmt.setSwapInterval(playbackSwapInterval());
    setFormat(fmt);
    m_tailClock.start();

    // PLAYBACK-PRESENT-TAIL-TIMING-1: path-1 paint+swap pairs and event-loop idle inside the tail window (from a
    // path-3 swap return to the next recon setup start), gated like the recorder below. The Qt callback closes the
    // paint+swap pair before logging. Same idle arithmetic as
    // MainWindow's present-gap probe, but only on QEventDispatcherWin32, whose awake follows the wait before anything
    // dispatches: the Glib and Unix dispatchers run a wake's events before their next awake, so their idle would hold
    // GUI work. No probe on those: the idle stays not known and the present buckets unknown. r3 (B1): a smoke runner's
    // non-blocking processEvents never blocks, so its own sleep (noteSmokeRunnerSleepIfActive) is counted as well.
    if ( swapTelemetryEnabled() )
    {
        QAbstractEventDispatcher *dispatcher = QAbstractEventDispatcher::instance(thread());
        if ( dispatcher && dispatcher->inherits("QEventDispatcherWin32") )
        {
            connect(dispatcher, &QAbstractEventDispatcher::aboutToBlock, this, [this]()
            {
                if ( m_tailWindow.isOpen() ) m_tailWindow.blocked(m_tailClock.nsecsElapsed());
            });
            connect(dispatcher, &QAbstractEventDispatcher::awake, this, [this]()
            {
                if ( m_tailWindow.blockStartNs >= 0 ) m_tailWindow.awake(m_tailClock.nsecsElapsed());
            });
            m_tailIdleProbe = true;
        }
    }

    // Real swap path 1 of 3: Qt's own automatic swap after paintGL() returns, in its
    // normal paint-event cycle (frameSwapped() fires only for THIS swap, not for the
    // explicit manual ones in grabPresentedFramebufferIfActive (path 2) or
    // setPresentedGpuPlaybackReconAmazePostWbTexture's paint-per-submit (path 3)).
    // The explicit OpenGL route also needs this signal without smoke telemetry.
    if (swapTelemetryEnabled() || playback_backend::openGlComputeRequested())
        connect(this, &QOpenGLWindow::frameSwapped, this, &GpuDisplayWindow::recordQtFrameSwap);
}

void GpuDisplayWindow::paintUnderGL()
{
    if ( swapTelemetryEnabled() ) m_tailWindow.qtPaintStarted(m_tailClock.nsecsElapsed());
}

void GpuDisplayWindow::noteQtPaintSwap()
{
    // r4 (G2): the stamp lives in m_tailWindow, so the path-3 open() and the session start/stop drop an unswapped one
    if ( m_tailWindow.qtPaintStartNs < 0 ) return;
    m_tailWindow.qtPaintSwapped(m_tailClock.nsecsElapsed());
}

void GpuDisplayWindow::recordQtFrameSwap()
{
    const bool sampling = g_swapTelemetrySessionActive;
    const double swapReturnStageTime = (sampling || m_qtComputePaintPending) ? mlv_stage_timing_now() : 0.0;
    if (swapTelemetryEnabled()) noteQtPaintSwap();
    finishQtComputeSwap(swapReturnStageTime);
    if (sampling) noteRealSwap(swapReturnStageTime);
}

GpuDisplayWindow::~GpuDisplayWindow()
{
    if (context())
        disconnect(context(), &QOpenGLContext::aboutToBeDestroyed, this, &GpuDisplayWindow::cleanupGLResources);
    {
        // Clear the active handle under the same lock the present path uses, so a
        // render-thread present cannot post to this window after it is cleared/freed.
        QMutexLocker lock(&g_activeMutex);
        if ( g_activeWindow.load(std::memory_order_acquire) == this )
            g_activeWindow.store(nullptr, std::memory_order_release);
        if ( g_installedWindow.data() == this )
            g_installedWindow.clear();
    }
    // PLAYBACK-STARTUP-WAIT-S1-FIRST-AMAZE-AT-PLAY-1 Row K: a Play-start clock kick ends with the window it was
    // started for (it holds no GL resource; this only raises its stop flag, with no CUDA call)
    gpuAmazeDebayerClockKickEnd();
    // Tear down GL objects only while the context is valid (makeCurrent() is void on
    // QOpenGLWindow); anything missed here is reclaimed when the context is destroyed.
    if ( context() ) cleanupGLResources();
}

bool GpuDisplayWindow::supportsDirectRgb8Upload(const QImage &image)
{
    return !image.isNull()
        && image.format() == QImage::Format_RGB888
        && image.width() > 0
        && image.height() > 0
        && gpu_image_upload::directRgb888UnpackAlignment(image.width(), image.bytesPerLine()) != 0;
}

void GpuDisplayWindow::setPresentedImage(const QImage &image,
                                         const QSize &displaySize,
                                         quint64 presentationSerial)
{
    setPresentedImageInternal(image, displaySize, presentationSerial, false);
}

void GpuDisplayWindow::setPresentedImageInternal(const QImage &image,
                                                 const QSize &displaySize,
                                                 quint64 presentationSerial,
                                                 bool alreadyOwned)
{
    if ( swapTelemetryEnabled() ) noteSupersededBeforePaint(presentationSerial);
    m_retainedRgb16Size = QSize();
    const QSize previousDisplaySize(m_pendingDisplayWidth,
                                    m_pendingDisplayHeight);
    const QSize previousImageSize = m_pendingImage.size();
    const QSize previousTextureSize(m_pendingTextureWidth,
                                    m_pendingTextureHeight);
    const int rgbAlignment = supportsDirectRgb8Upload(image)
        ? gpu_image_upload::directRgb888UnpackAlignment(image.width(), image.bytesPerLine())
        : 0;
    const bool keepFormat = ( image.format() == QImage::Format_RGBA8888 ) || ( rgbAlignment != 0 );
    if ( keepFormat )
    {
        m_pendingImage = alreadyOwned ? image : image.copy();
    }
    else
    {
        m_pendingImage = image.convertToFormat(QImage::Format_RGBA8888);
    }
    const bool explicitDisplaySize = displaySize.width() > 0 && displaySize.height() > 0;
    QSize effectiveDisplaySize =
        effectiveDisplaySizeForImage(m_pendingImage.size(), displaySize);
    if ( !explicitDisplaySize
      && effectiveDisplaySize == m_pendingImage.size()
      && previousDisplaySize.width() > 0
      && previousDisplaySize.height() > 0
      && previousDisplaySize != effectiveDisplaySize
      && ( previousImageSize == m_pendingImage.size()
        || previousTextureSize == m_pendingImage.size() ) )
    {
        effectiveDisplaySize = previousDisplaySize;
    }
    m_pendingTextureFromGpuRecon = false;
    m_gpuReconSourceTextureCurrent = false;
    m_texturePresentationActive = false;
    m_pendingDisplayWidth = effectiveDisplaySize.width();
    m_pendingDisplayHeight = effectiveDisplaySize.height();
    m_textureDirty = true;
    m_pendingPresentationSerial = presentationSerial;
    m_pendingPresentationSerialValid = presentationSerial != 0;
    m_replayRetryPending = false;
    if ( !m_loggedSetImage )
    {
        qInfo().nospace() << "gpu_window setPresentedImage: first frame received ("
                          << m_pendingImage.width() << "x" << m_pendingImage.height()
                          << ", display=" << m_pendingDisplayWidth
                          << "x" << m_pendingDisplayHeight << ").";
        m_loggedSetImage = true;
    }
    update();
}

void GpuDisplayWindow::clearPresented()
{
    // GPU-WINDOW-FATE-TELEMETRY-FAIL-PATH-1: a frame still open is dropped unpainted
    if ( swapTelemetryEnabled() ) noteClearFate();
    m_retainedRgb16Size = QSize();
    m_pendingImage = QImage();
    m_pendingTextureWidth = 0;
    m_pendingTextureHeight = 0;
    m_pendingDisplayWidth = 0;
    m_pendingDisplayHeight = 0;
    m_gpuReconSourceTextureCurrent = false;
    m_pendingTextureFromGpuRecon = false;
    m_textureUsesPreviewProcessingShader = false;
    m_texturePresentationActive = false;
    m_textureDirty = true;
    m_pendingPresentationSerial = 0;
    m_pendingPresentationSerialValid = false;
    invalidatePresentedSerial();
    update();
}

void GpuDisplayWindow::invalidatePresentedSerial()
{
    m_qtComputePaintPending = false;
    m_presentedSerial = 0;
    m_presentedSerialValid = false;
    m_composedPaint.reset();   // r30
}

bool GpuDisplayWindow::setPresentedRgb16(const uint16_t *imageData,
                                         int width,
                                         int height,
                                         const GpuDisplayViewport::PresentationOptions &options,
                                         const QSize &displaySize,
                                         bool replayPackedFrame)
{
    if ( width <= 0 || height <= 0 ) return false;
    if ( replayPackedFrame )
    {
        if ( m_retainedRgb16Size != QSize(width, height)
          || m_rgb16UploadScratch.size() != size_t(width) * size_t(height) * 4u )
            return false;
    }
    else if ( !imageData ) return false;
    QOpenGLContext *glContext = context();
    if ( !glContext || !isValid() || !isExposed() ) return false;

    const bool needsCurrent = QOpenGLContext::currentContext() != glContext;
    if ( needsCurrent )
    {
        makeCurrent();
        if ( QOpenGLContext::currentContext() != glContext )
        {
            return false;
        }
    }
    const bool madeCurrent = needsCurrent;

    // A hybrid submit can arrive before the first paint in a replacement context.
    if ( !m_glInitialized ) initializeGL();

    ensurePreviewProcessingProgram();
    const char *shaderRefusal = playback_backend::openGlDisplayShaderRefusalReason(
        m_glVersionMajor,
        m_glVersionMinor,
        m_isSoftwareRenderer,
        llrpGpuCudaSuppressed() != 0,
        m_previewProcessingProgram != nullptr,
        m_isCoreProfile);
    if ( shaderRefusal[0] != '\0' )
    {
        m_previewProcessingShaderRefused = true;
        if ( !m_loggedPreviewProcessingRefusal )
        {
            qWarning().nospace()
                << "gpu_window OpenGL display shader refused (reason=" << shaderRefusal
                << ", renderer=" << m_rendererDescription
                << ", gl=" << m_glVersionMajor << "." << m_glVersionMinor
                << ") - falling back to CPU presentation.";
            m_loggedPreviewProcessingRefusal = true;
        }
        if ( madeCurrent ) doneCurrent();
        return false;
    }
    m_previewProcessingShaderRefused = false;

    if ( !options.previewProcessing.enabled )
    {
        gpuPreviewProcessingMarkShadowsHighlightsBlurStale(&m_lutSet);
        if ( madeCurrent ) doneCurrent();
        return false;
    }
    if ( !gpuPreviewProcessingDisplayShaderRefusedStages(options.previewProcessing).isEmpty() )
    {
        if ( madeCurrent ) doneCurrent();
        return false;
    }
    GpuPixelUnpackScope unpack;
    const auto releaseUploadContext = [&]() {
        unpack.restore();
        if (madeCurrent) doneCurrent();
    };
    if (!unpack.ready())
    {
        releaseUploadContext();
        return false;
    }
    gpuPreviewProcessingUpdateLutTextureSet(m_lutSet, options.previewProcessing);
    if ( !gpuPreviewProcessingLutTextureSetReady(m_lutSet, options.previewProcessing) )
    {
        releaseUploadContext();
        return false;
    }
    if ( options.previewProcessing.applyShadowsHighlights )
    {
        if ( !options.previewProcessing.shadowsHighlightsFrameStateReady
          || !gpuPreviewProcessingUpdateShadowsHighlightsBlurTexture(
                 m_lutSet, options.previewProcessing, width, height) )
        {
            gpuPreviewProcessingMarkShadowsHighlightsBlurStale(&m_lutSet);
            releaseUploadContext();
            return false;
        }
    }
    else
    {
        gpuPreviewProcessingMarkShadowsHighlightsBlurStale(&m_lutSet);
    }

    const size_t pixelCount = static_cast<size_t>(width) * static_cast<size_t>(height);
    if ( !replayPackedFrame )
    {
        m_retainedRgb16Size = QSize();
        m_rgb16UploadScratch.resize(pixelCount * 4u);
        uint16_t *rgba = m_rgb16UploadScratch.data();
        const ptrdiff_t nPixels = static_cast<ptrdiff_t>(pixelCount);
        #pragma omp parallel for if(nPixels >= 65536)
        for ( ptrdiff_t i = 0; i < nPixels; ++i )
        {
            rgba[i * 4 + 0] = imageData[i * 3 + 0];
            rgba[i * 4 + 1] = imageData[i * 3 + 1];
            rgba[i * 4 + 2] = imageData[i * 3 + 2];
            rgba[i * 4 + 3] = 65535u;
        }
    }
    const uint16_t *rgba = m_rgb16UploadScratch.data();

    if ( m_textureFromGpuRecon
      || !m_texture
      || m_texture->width() != width
      || m_texture->height() != height
      || m_texture->format() != QOpenGLTexture::RGBA16_UNorm )
    {
        destroyTexture();
        m_texture = new QOpenGLTexture(QOpenGLTexture::Target2D);
        m_texture->setFormat(QOpenGLTexture::RGBA16_UNorm);
        m_texture->setSize(width, height);
        m_texture->setMipLevels(1);
        m_texture->allocateStorage(QOpenGLTexture::RGBA, QOpenGLTexture::UInt16);
        m_texture->setWrapMode(QOpenGLTexture::ClampToEdge);
    }
    if ( !m_texture || !m_texture->isCreated() || m_texture->textureId() == 0 )
    {
        destroyTexture();
        m_previewProcessingShaderRefused = true;
        if ( !m_loggedPreviewProcessingRefusal )
        {
            qWarning() << "gpu_window OpenGL RGB16 texture allocation failed - falling back to CPU presentation.";
            m_loggedPreviewProcessingRefusal = true;
        }
        unpack.restore();
        if ( madeCurrent ) doneCurrent();
        return false;
    }
    m_texture->setData(QOpenGLTexture::RGBA, QOpenGLTexture::UInt16, rgba);
    applySamplingMode(options.samplingMode);
    const GLenum uploadError = glGetError();
    unpack.restore();
    if ( uploadError != GL_NO_ERROR )
    {
        destroyTexture();
        m_previewProcessingShaderRefused = true;
        if ( !m_loggedPreviewProcessingRefusal )
        {
            qWarning().nospace()
                << "gpu_window OpenGL RGB16 texture upload failed (glError=0x"
                << QString::number(static_cast<unsigned int>(uploadError), 16)
                << ") - falling back to CPU presentation.";
            m_loggedPreviewProcessingRefusal = true;
        }
        if ( madeCurrent ) doneCurrent();
        return false;
    }

    if ( !replayPackedFrame && swapTelemetryEnabled() ) noteSupersededBeforePaint(options.presentationSerial);
    m_retainedRgb16Size = QSize(width, height);
    m_replayRetryPending = false;
    m_pendingImage = QImage();
    m_pendingTextureWidth = width;
    m_pendingTextureHeight = height;
    const QSize effectiveDisplaySize =
        effectiveDisplaySizeForImage(QSize(width, height), displaySize);
    m_pendingDisplayWidth = effectiveDisplaySize.width();
    m_pendingDisplayHeight = effectiveDisplaySize.height();
    m_gpuReconSourceTextureCurrent = false;
    m_pendingTextureFromGpuRecon = false;
    m_textureFromGpuRecon = false;
    m_textureUsesPreviewProcessingShader = true;
    m_textureDirty = false;
    m_texturePresentationActive = false;
    m_reconPresentationOptions = options;
    m_pendingPresentationSerial = options.presentationSerial;
    m_pendingPresentationSerialValid = options.presentationSerial != 0;

    if ( madeCurrent ) doneCurrent();
    if ( !replayPackedFrame ) update();
    return true;
}

bool GpuDisplayWindow::setPresentedAmazePostWbTexture(
    const float *rawFrame,
    int width,
    int height,
    int blackLevel,
    const double wbMultipliers[3],
    const GpuDisplayViewport::PresentationOptions &options,
    const QSize &displaySize,
    QString *reason,
    QString *rendererDescription,
    GpuAmazeDebayerBackendTiming *timing)
{
    QElapsedTimer wallTimer;
    wallTimer.start();
    auto elapsedMs = [&wallTimer]() -> double
    {
        return static_cast<double>(wallTimer.nsecsElapsed()) / 1000000.0;
    };
    m_lastPresentTailTiming = GpuPresentTailTiming();
    auto fail = [&](const QString &why) -> bool
    {
        if ( reason ) *reason = why;
        m_gpuReconSourceTextureCurrent = false;
        m_pendingTextureFromGpuRecon = false;
        m_texturePresentationActive = false;
        if ( swapTelemetryEnabled() ) noteRefusedAtSubmit(options.presentationSerial);
        return false;
    };

    if ( !rawFrame || width <= 0 || height <= 0 || !wbMultipliers )
    {
        return fail(QStringLiteral("GPU window AMaZE texture-present input is invalid"));
    }

    const GpuPreviewProcessingConfig &previewProcessing = options.previewProcessing;
    const bool previewProcessingOptionsUsable =
        previewProcessing.enabled
        && previewProcessing.levelsLut.size() >= static_cast<int>(65536u * sizeof(uint16_t))
        && previewProcessing.matrixLutR.size() >= static_cast<int>(65536u * sizeof(uint16_t))
        && previewProcessing.matrixLutG.size() >= static_cast<int>(65536u * sizeof(uint16_t))
        && previewProcessing.matrixLutB.size() >= static_cast<int>(65536u * sizeof(uint16_t))
        && previewProcessing.gammaLut.size() >= static_cast<int>(65536u * sizeof(uint16_t));
    if ( !previewProcessingOptionsUsable )
    {
        return fail(QStringLiteral(
            "GPU window AMaZE texture-present refused: preview-processing options/LUTs "
            "are not ready for a linear post-WB-undo texture"));
    }

    QOpenGLContext *glContext = context();
    if ( !glContext )
    {
        return fail(QStringLiteral("GPU window AMaZE texture-present requires an initialized OpenGL context"));
    }

    const bool useGl43Compute = playback_backend::useOpenGlCompute(
        playback_backend::openGlComputeRequested(), m_supportsGl43Compute,
        m_gl43ComputeShaderFailed, llrpGpuCudaSuppressed() != 0 );
    if ( playback_backend::openGlComputeRequested() && !useGl43Compute )
        return fail(QStringLiteral("OpenGL compute AMaZE unavailable"));
    const bool needsCurrent = QOpenGLContext::currentContext() != glContext;
    if ( needsCurrent ) makeCurrent();
    if ( !glContext->isValid() || QOpenGLContext::currentContext() != glContext )
        return fail(QStringLiteral("Could not acquire the presentation OpenGL context"));
    const bool madeCurrent = needsCurrent;

    ensurePreviewProcessingProgram();
    if ( !m_previewProcessingProgram )
    {
        if ( madeCurrent ) doneCurrent();
        return fail(QStringLiteral("GPU window AMaZE texture-present shader setup failed"));
    }

    gpuPreviewProcessingUpdateLutTextureSet(m_lutSet, previewProcessing);
    if ( !gpuPreviewProcessingLutTextureSetReady(m_lutSet, previewProcessing) )
    {
        if ( madeCurrent ) doneCurrent();
        return fail(QStringLiteral(
            "GPU window AMaZE texture-present refused: LUT texture upload failed"));
    }
    gpuPreviewProcessingUpdateShadowsHighlightsBlurTexture(
        m_lutSet, previewProcessing, width, height);

    if ( m_textureFromGpuRecon
      || !m_texture
      || m_texture->width() != width
      || m_texture->height() != height
      || m_texture->format() != QOpenGLTexture::RGBA16_UNorm )
    {
        destroyTexture();
        m_texture = new QOpenGLTexture(QOpenGLTexture::Target2D);
        m_texture->setFormat(QOpenGLTexture::RGBA16_UNorm);
        m_texture->setSize(width, height);
        m_texture->setMipLevels(1);
        m_texture->allocateStorage(QOpenGLTexture::RGBA, QOpenGLTexture::UInt16);
        m_texture->setWrapMode(QOpenGLTexture::ClampToEdge);
    }
    if ( !m_texture || !m_texture->isCreated() || m_texture->textureId() == 0 )
    {
        destroyTexture();
        if ( madeCurrent ) doneCurrent();
        return fail(QStringLiteral("GPU window AMaZE RGBA16 texture allocation failed"));
    }
    applySamplingMode(options.samplingMode);

    bool ok = false;
    if ( useGl43Compute )
    {
        ok = m_glComputeAmaze.renderPostWbGlTexture(
            m_glComputeContext,
            rawFrame,
            m_texture->textureId(),
            width,
            height,
            blackLevel,
            wbMultipliers,
            reason,
            rendererDescription,
            timing);
        if ( !ok && m_glComputeAmaze.shaderFailed() )
        {
            m_gl43ComputeShaderFailed = true;
            m_supportsGl43Compute = false;

            qWarning() << "GL 4.3 compute AMaZE shader compilation failed; failing closed to CPU:"
                       << (reason ? *reason : m_glComputeAmaze.lastError());
        }
    }
    else
    {
        ok = gpuAmazeDebayerRenderPostWbGlTexture(
            rawFrame,
            m_texture->textureId(),
            width,
            height,
            blackLevel,
            wbMultipliers,
            reason,
            rendererDescription,
            timing);
    }
    if ( !ok || (useGl43Compute && llrpGpuCudaSuppressed()) )
    {
        destroyTexture();
        if ( madeCurrent ) doneCurrent();
        m_gpuReconSourceTextureCurrent = false;
        m_pendingTextureFromGpuRecon = false;
        m_texturePresentationActive = false;
        if ( swapTelemetryEnabled() ) noteRefusedAtSubmit(options.presentationSerial);
        return false;
    }

    if ( swapTelemetryEnabled() ) noteSupersededBeforePaint(options.presentationSerial);
    m_retainedRgb16Size = QSize();
    m_pendingImage = QImage();
    m_pendingTextureWidth = width;
    m_pendingTextureHeight = height;
    const QSize effectiveDisplaySize =
        effectiveDisplaySizeForImage(QSize(width, height), displaySize);
    m_pendingDisplayWidth = effectiveDisplaySize.width();
    m_pendingDisplayHeight = effectiveDisplaySize.height();
    m_gpuReconSourceTextureCurrent = false;
    m_pendingTextureFromGpuRecon = false;
    m_textureFromGpuRecon = false;
    m_textureUsesPreviewProcessingShader = true;
    m_textureDirty = false;
    m_texturePresentationActive = false;
    m_reconPresentationOptions = options;
    m_pendingPresentationSerial = options.presentationSerial;
    m_pendingPresentationSerialValid = options.presentationSerial != 0;

    bool paintedSynchronously = false;
    if ( paintPerSubmitEnabled() && isExposed() && isValid() && glContext->surface() == this )
    {
        const double postPaintStartMs = elapsedMs();
        {
            WindowFramebufferScope framebuffer(glContext);
            framebuffer.bindWindow(*this);
            const playback_paint_credit::OffscreenPaintScope offscreen;
            paintGL();
        }
        if ( !manualPaintReadyForSwap() )
        {
            if (madeCurrent) doneCurrent();
            return false;
        }
        const double swapCallStartMs = elapsedMs();
        glContext->swapBuffers(this);
        m_lastPresentTailTiming.swap_return_stage_time = mlv_stage_timing_now();
        const double swapCallMs = elapsedMs() - swapCallStartMs;
        const qint64 tailSwapReturnNs = m_tailClock.nsecsElapsed();
        const bool credited = creditManualSwap(m_lastPresentTailTiming.swap_return_stage_time);
        if ( swapTelemetryEnabled() )
        {
            noteSwapCall(swapCallMs);
            noteRealSwap(m_lastPresentTailTiming.swap_return_stage_time);
        }
        if ( !credited )
        {
            if (madeCurrent) doneCurrent();
            return false;
        }
        m_tailWindow.open(tailSwapReturnNs, swapCallStartMs - postPaintStartMs, swapCallMs);
        m_lastPresentTailTiming.painted = true;
        m_lastPresentTailTiming.post_paint_ms = m_tailWindow.prevPaintMs;
        m_lastPresentTailTiming.post_swap_ms = swapCallMs;
        paintedSynchronously = true;
    }
    if ( madeCurrent ) doneCurrent();
    if ( !paintedSynchronously ) update();
    return true;
}

bool GpuDisplayWindow::setPresentedGpuPlaybackReconAmazePostWbTexture(
    const uint16_t *rawInputBayer14,
    size_t rawInputBayer14Words,
    const llrpGpuPlaybackReconState_t *state,
    int blackLevel,
    const double wbMultipliers[3],
    const GpuDisplayViewport::PresentationOptions &options,
    QString *reason,
    llrpGpuPlaybackReconTiming_t *timing,
    QString *handoffMode,
    bool validationProbeTexture,
    const uint16_t *retainedDeviceBayer16,
    int retainedDeviceWidth,
    int retainedDeviceHeight,
    int displayWidth,
    int displayHeight,
    quint64 presentationSerial)
{
    auto fail = [&](const QString &why) -> bool
    {
        if ( reason ) *reason = why;
        if ( handoffMode ) handoffMode->clear();
        m_gpuReconSourceTextureCurrent = false;
        m_pendingTextureFromGpuRecon = false;
        m_texturePresentationActive = false;
        // PLAYBACK-PRESENT-TAIL-TIMING-1 r3 (G1): a window still open here would span this refused call
        m_tailWindow.abandon();
        // GPU-WINDOW-FATE-TELEMETRY-FAIL-PATH-1: this frame's fate; the pending slot is untouched
        if ( swapTelemetryEnabled() ) noteRefusedAtSubmit(presentationSerial);
        return false;
    };
    // PLAYBACK-GL-PRESENT-SETUP-STALL-1: this call's setup split; never a previous call's.
    m_lastPresentSetupTiming = GpuPresentSetupTiming();
    m_lastPresentTailTiming = GpuPresentTailTiming();   // PLAYBACK-PRESENT-TAIL-TIMING-1: likewise this call's tail

    if ( !state || !state->valid || state->width <= 0 || state->height <= 0 || !wbMultipliers )
    {
        return fail(QStringLiteral("GPU window playback recon texture-present input is invalid"));
    }

    // FAIL CLOSED (GPU-TEXNR-S1-DARK-GREEN-1): this texture is the post-WB-undo linear
    // camera RGB output of AMaZE -- it is NOT display-referred, and drawing it straight
    // through a passthrough shader (or through the processing shader with the LUTs
    // missing/disabled) is exactly the dark grey-green regression this fix exists to
    // close. Refuse the present up front, before any GL work, rather than ever showing
    // that linear content on screen; the caller's existing fallback (CPU/readback route,
    // or simply not presenting this frame via the no-readback texture route) takes over.
    const GpuPreviewProcessingConfig &previewProcessing = options.previewProcessing;
    const bool previewProcessingOptionsUsable =
        previewProcessing.enabled
        && previewProcessing.levelsLut.size() >= static_cast<int>(65536u * sizeof(uint16_t))
        && previewProcessing.matrixLutR.size() >= static_cast<int>(65536u * sizeof(uint16_t))
        && previewProcessing.matrixLutG.size() >= static_cast<int>(65536u * sizeof(uint16_t))
        && previewProcessing.matrixLutB.size() >= static_cast<int>(65536u * sizeof(uint16_t))
        && previewProcessing.gammaLut.size() >= static_cast<int>(65536u * sizeof(uint16_t));
    if ( !previewProcessingOptionsUsable )
    {
        return fail(QStringLiteral(
            "GPU window playback recon texture-present refused: preview-processing options/LUTs "
            "are not ready for a linear post-WB-undo texture "
            "(trace=gpu_window_recon_missing_processing_options)"));
    }

    const int texWidth = state->width;
    const int texHeight = state->height;
    /* PLAYBACK-CUDA-HONOUR-SCALE-1 r3: a reduced (x2/x4) recon texture gets AMaZE's
     * horizontal Nyquist zero while kReducedHnyquistOnReducedPresents is 1 (r4: 0, the
     * phase-tent shrink fixes the comb at its source). MainWindow hands this window the
     * clip's display size, so the reduced test is the display-size form of
     * playbackReconTextureIsReduced. A present that wants the filter without the AMaZE
     * symbol is refused before any GL work, so the caller's fallback takes over. */
    const bool reducedTexture =
        playbackReconTextureIsReducedForDisplaySize(texWidth, texHeight, displayWidth, displayHeight);
    const bool reducedHnyquist = playbackReducedHnyquistWanted(reducedTexture);
    if ( reducedHnyquist && playback_backend::openGlComputeRequested() )
        return fail(QStringLiteral("OpenGL compute does not support reduced horizontal Nyquist"));
    if ( playbackReducedHnyquistPresentRefused(
             reducedTexture, !reducedHnyquist || gpuAmazeDebayerReducedHnyquistAvailable()) )
    {
        gpuAmazeDebayerNoteReducedHnyquistRefusal();
        return fail(gpuAmazeDebayerReducedHnyquistMissingReason());
    }
    /* Shared with GpuDisplayViewport's equivalent gate and unit-tested
     * without a GUI harness -- see llrpGpuPlaybackReconRetainedDeviceBufferValid()
     * (llrawproc.h). Rejects the retained device buffer on a frame-id
     * mismatch too -- MainWindow's compare-and-reject leaves state->frame_id
     * unarmed (UINT64_MAX) for a mismatched frame, and this shortcut bypasses
     * run_backend()'s own token gate entirely. */
    const bool retainedDeviceValid =
        llrpGpuPlaybackReconRetainedDeviceBufferValid(
            retainedDeviceBayer16,
            retainedDeviceWidth,
            retainedDeviceHeight,
            texWidth,
            texHeight,
            validationProbeTexture,
            state->frame_id );
    const size_t expectedWords =
        static_cast<size_t>(texWidth) * static_cast<size_t>(texHeight);
    const bool useGl43ComputeRecon = !retainedDeviceValid && playback_backend::useOpenGlCompute(
        playback_backend::openGlComputeRequested(), m_supportsGl43Compute,
        m_gl43ComputeShaderFailed, llrpGpuCudaSuppressed() != 0 );
    if ( playback_backend::openGlComputeRequested() && !useGl43ComputeRecon )
        return fail(QStringLiteral("OpenGL compute reconstruction unavailable for this input"));
    if ( !rawInputBayer14 && !retainedDeviceValid )
    {
        return fail(QStringLiteral("GPU window playback recon texture-present input is invalid"));
    }
    if ( !retainedDeviceValid && rawInputBayer14Words < expectedWords )
    {
        return fail(QStringLiteral("GPU window playback recon texture-present Bayer input is incomplete"));
    }
    if ( handoffMode ) handoffMode->clear();
    if ( gpuAmazeDebayerInlineDrainBroken() )
    {
        return fail(QStringLiteral("GPU window playback recon AMaZE inline drain quarantine active; falling back to CPU"));
    }

    QElapsedTimer wallTimer;
    wallTimer.start();
    auto elapsedMs = [&wallTimer]() -> double
    {
        return static_cast<double>(wallTimer.nsecsElapsed()) / 1000000.0;
    };
    double contextMs = 0.0;
    double setupMs = 0.0;
    double reconWallMs = 0.0;
    double amazeWallMs = 0.0;
    double postMs = 0.0;

    QOpenGLContext *glContext = context();
    if ( !glContext )
    {
        return fail(QStringLiteral("GPU window texture-present requires an initialized OpenGL context"));
    }

    const double contextStartMs = elapsedMs();
    const bool needsCurrent = QOpenGLContext::currentContext() != glContext;
    if ( needsCurrent ) makeCurrent();
    if ( !glContext->isValid() || QOpenGLContext::currentContext() != glContext )
        return fail(QStringLiteral("Could not acquire the presentation OpenGL context"));
    const bool madeCurrent = needsCurrent;
    contextMs = elapsedMs() - contextStartMs;

    // PLAYBACK-GL-PRESENT-SETUP-STALL-1: the setupMs block split into parts (wall time
    // only, no GL query or fence); MainWindow reads it via lastPresentSetupTiming().
    GpuPresentSetupTiming &setupTiming = m_lastPresentSetupTiming;
    const double setupStartMs = elapsedMs();
    // PLAYBACK-PRESENT-TAIL-TIMING-1: close the window the previous path-3 swap opened (POD stores only). One clock
    // read here and one at the path-3 swap return run on every present, telemetry on or off (two QPC reads).
    const qint64 tailSetupStartNs = m_tailClock.nsecsElapsed();
    m_tailWindow.close(tailSetupStartNs, m_tailIdleProbe, m_lastPresentTailTiming);
    ensurePreviewProcessingProgram();
    double partStartMs = elapsedMs();
    setupTiming.program_ms = partStartMs - setupStartMs;
    if ( !m_previewProcessingProgram )
    {
        if ( madeCurrent ) doneCurrent();
        return fail(QStringLiteral("GPU window texture-present shader setup failed"));
    }
    gpuPreviewProcessingUpdateLutTextureSet(m_lutSet, previewProcessing, &setupTiming);
    if ( !gpuPreviewProcessingLutTextureSetReady(m_lutSet, previewProcessing) )
    {
        setupTiming.lut_ms = elapsedMs() - partStartMs;
        if ( madeCurrent ) doneCurrent();
        return fail(QStringLiteral(
            "GPU window playback recon texture-present refused: LUT texture upload failed "
            "for a linear post-WB-undo texture (trace=gpu_window_recon_lut_upload_failed)"));
    }
    setupTiming.lut_ms = elapsedMs() - partStartMs;
    // CUDA-PLAYBACK-LOOK-PARITY-1: refresh the per-frame shadows/highlights blur
    // texture every present call (its content changes every frame, unlike the
    // signature-cached LUTs above). A miss here (frame-state not ready, or the
    // upload itself failing) is a soft degrade -- previewApplyShadowsHighlights
    // is bound false for this frame by gpuPreviewProcessingBindDisplayUniformsAndTextures
    // rather than refusing the whole recon presentation.
    gpuPreviewProcessingUpdateShadowsHighlightsBlurTexture(
        m_lutSet, previewProcessing, texWidth, texHeight, &setupTiming );

    partStartMs = elapsedMs();
    // PLAYBACK-STARTUP-WAIT-S1-FIRST-PRESENT-SETUP-1 Row A: the paused prewarm's staged pair, if any, is adopted or
    // discarded here, decided BEFORE destroyTexture() can reset the CUDA-GL caches that still hold its registration.
    const playback_route_staged_slot::Decision stagedSlot = playback_route_staged_slot::decide(
        playbackRoutePrewarmStageEnabled(),
        m_stagedReconOutput && m_stagedReconSource,
        m_stagedReconWidth,
        m_stagedReconHeight,
        texWidth,
        texHeight,
        m_textureFromGpuRecon,
        m_gpuReconSourceTexture != nullptr);
    setupTiming.slot = "kept";
    // PLAYBACK-STARTUP-WAIT-S1-FIRST-PRESENT-WARM-OUTPUT-REUSE-1 R2: the warm key of an adopted pair, moved out below
    playback_warm_output_reuse::Key warmKey;
    bool stagedAdopted = false;
    if ( !m_texture
      || m_texture->width() != texWidth
      || m_texture->height() != texHeight
      || !m_textureFromGpuRecon )
    {
        if ( stagedSlot == playback_route_staged_slot::Decision::Adopt )
        {
            // The old texture is the paused QImage one (never CUDA-registered) and no recon source exists, so it is
            // freed with neither CUDA reset: the AMaZE live cache keeps the staged output's registration. The state
            // is the one destroyTexture() leaves; the source stays not current until a present writes it.
            delete m_texture;
            // R2: the key goes with the output it describes (consumed: the member is cleared, the capture stays until
            // the compare below)
            warmKey = m_stagedReconWarmKey;
            m_stagedReconWarmKey = playback_warm_output_reuse::Key();
            stagedAdopted = true;
            m_texture = m_stagedReconOutput;
            m_gpuReconSourceTexture = m_stagedReconSource;
            m_stagedReconOutput = nullptr;
            m_stagedReconSource = nullptr;
            m_stagedReconWidth = 0;
            m_stagedReconHeight = 0;
            m_pendingTextureFromGpuRecon = false;
            m_gpuReconSourceTextureCurrent = false;
            m_texturePresentationActive = false;
            m_pendingTextureWidth = 0;
            m_pendingTextureHeight = 0;
            if (m_pendingImage.isNull() && m_retainedRgb16Size.isEmpty())
            {
                m_pendingDisplayWidth = 0;
                m_pendingDisplayHeight = 0;
            }
            gpuPresentEventNoteTextureRealloc("window_recon_slot_adopted", texWidth, texHeight);
            setupTiming.slot = playback_route_staged_slot::decisionName(stagedSlot);
        }
        else
        {
            if ( stagedSlot == playback_route_staged_slot::Decision::Discard ) releaseStagedReconSlot();
            setupTiming.slot = stagedSlot == playback_route_staged_slot::Decision::Discard
                ? playback_route_staged_slot::decisionName(stagedSlot)
                : "realloc";
            destroyTexture();
            m_texture = new QOpenGLTexture(QOpenGLTexture::Target2D);
            m_texture->setFormat(QOpenGLTexture::RGBA16_UNorm);
            m_texture->setSize(texWidth, texHeight);
            m_texture->setMipLevels(1);
            m_texture->allocateStorage(QOpenGLTexture::RGBA, QOpenGLTexture::UInt16);
            m_texture->setWrapMode(QOpenGLTexture::ClampToEdge);
            gpuPresentEventNoteTextureRealloc("window_rgba16_texture_realloc", texWidth, texHeight);
            // PLAYBACK-WINDOWED-S2-BLUR-UPLOAD-STALL-1 r5: a fresh allocation (never startup; an adopted pair is not one).
            // r5 iteration 1 (r5 adversary pass 11 A1): a GL name plus Qt's storage request (GpuPreviewProcessing.h).
            if ( m_texture->isCreated() && m_texture->isStorageAllocated() ) setupTiming.texture_allocated = true;
        }
    }
    else if ( stagedSlot == playback_route_staged_slot::Decision::Discard )
    {
        // a live recon slot is kept; a pair staged beside it is never adopted
        releaseStagedReconSlot();
    }
    // R2: a key not moved out above is never used (consumed by this present whatever its slot outcome)
    if ( !stagedAdopted && m_stagedReconWarmKey.valid ) clearStagedReconWarmKey();
    m_textureFromGpuRecon = true;
    if ( !m_gpuReconSourceTexture
      || m_gpuReconSourceTexture->width() != texWidth
      || m_gpuReconSourceTexture->height() != texHeight )
    {
        delete m_gpuReconSourceTexture;
        m_gpuReconSourceTexture = new QOpenGLTexture(QOpenGLTexture::Target2D);
        m_gpuReconSourceTexture->setFormat(QOpenGLTexture::R16_UNorm);
        m_gpuReconSourceTexture->setSize(texWidth, texHeight);
        m_gpuReconSourceTexture->setMipLevels(1);
        m_gpuReconSourceTexture->allocateStorage(QOpenGLTexture::Red, QOpenGLTexture::UInt16);
        // This single-level image is never sampled by the display shader. Its
        // default mipmapped minifier fails the compute input completeness check.
        if (useGl43ComputeRecon)
            m_gpuReconSourceTexture->setMinMagFilters(QOpenGLTexture::Nearest, QOpenGLTexture::Nearest);
        m_gpuReconSourceTexture->setWrapMode(QOpenGLTexture::ClampToEdge);
        gpuPresentEventNoteTextureRealloc("window_r16_texture_realloc", texWidth, texHeight);
        // r5: a fresh R16 source allocation (iteration 1, pass 11 A1: a GL name plus Qt's storage request)
        if ( m_gpuReconSourceTexture->isCreated() && m_gpuReconSourceTexture->isStorageAllocated() )
            setupTiming.texture_allocated = true;
    }
    m_gpuReconSourceTextureCurrent = false;
    const double samplingStartMs = elapsedMs();
    setupTiming.realloc_ms += samplingStartMs - partStartMs;
    applySamplingMode(options.samplingMode);
    setupMs = elapsedMs() - setupStartMs;
    setupTiming.sampling_ms = setupStartMs + setupMs - samplingStartMs;

    int rc = -1;
    llrpGpuPlaybackReconTiming_t reconTiming;
    memset(&reconTiming, 0, sizeof(reconTiming));
    GpuAmazeDebayerBackendTiming amazeTiming;
    QString amazeReason;
    QString amazeRenderer;
    QString handoffModeValue;
    QString directFailureReason;
    bool reconOk = false;
    bool amazeOk = false;
    bool sourceTextureCurrent = false;
    bool directAmazeDrainBroken = false;
    // R2: until the direct device branch decides, no reuse (the r16 bridge and a failed direct recon never reuse)
    setupTiming.warm_output_reuse = "skip";
    setupTiming.reuse_reason = !stagedAdopted ? "not_adopted" : ( warmKey.valid ? "no_device_input" : "no_warm_key" );
    // R4: the device input of a reused frame, for the identity check after the swap (identity legs only)
    const uint16_t *reusedDeviceBayer16 = nullptr;

    if ( useGl43ComputeRecon )
    {
        setupTiming.amaze_route = "gl_compute";
        QString glReconReason;
        const double reconStartMs = elapsedMs();
        reconOk = m_glComputeRecon.runToR16GlTexture(
            m_glComputeContext,
            rawInputBayer14,
            expectedWords,
            state,
            m_gpuReconSourceTexture->textureId(),
            &reconTiming,
            &glReconReason);
        reconWallMs = elapsedMs() - reconStartMs;
        if ( !reconOk && m_glComputeRecon.shaderFailed() )
        {
            m_gl43ComputeShaderFailed = true;
            m_supportsGl43Compute = false;

            qWarning() << "GL 4.3 compute Dual-ISO recon shader compilation failed; failing closed to CPU:"
                       << glReconReason;
        }
        if ( reconOk )
        {
            rc = 0;
            const double amazeStartMs = elapsedMs();
            amazeOk = m_glComputeAmaze.renderPostWbGlTextureFromR16GlTexture(
                m_glComputeContext,
                m_gpuReconSourceTexture->textureId(),
                m_texture->textureId(),
                texWidth,
                texHeight,
                blackLevel,
                wbMultipliers,
                &amazeReason,
                &amazeRenderer,
                &amazeTiming);
            amazeWallMs = elapsedMs() - amazeStartMs;
            if ( !amazeOk && m_glComputeAmaze.shaderFailed() )
            {
                m_gl43ComputeShaderFailed = true;
                m_supportsGl43Compute = false;

                qWarning() << "GL 4.3 compute AMaZE shader compilation failed; failing closed to CPU:"
                           << amazeReason;
            }
            if ( amazeOk )
            {
                handoffModeValue = QStringLiteral("gl_compute_r16_zero_readback");
                sourceTextureCurrent = true;
            }
        }
        else
        {
            directFailureReason = glReconReason;
        }
    }
    else
    {
        llrpGpuPlaybackReconTiming_t directReconTiming;
        memset(&directReconTiming, 0, sizeof(directReconTiming));
        GpuAmazeDebayerBackendTiming directAmazeTiming;
        QString directAmazeReason;
        QString directAmazeRenderer;
        const uint16_t *deviceBayer16 = nullptr;
        int deviceWidth = 0;
        int deviceHeight = 0;
        int directRc = -1;
        const double directReconStartMs = elapsedMs();
        bool directReconOk = false;
        if ( retainedDeviceValid )
        {
            deviceBayer16 = retainedDeviceBayer16;
            deviceWidth = retainedDeviceWidth;
            deviceHeight = retainedDeviceHeight;
            directRc = 0;
            directReconOk = true;
        }
        else
        {
            directReconOk =
                llrpGpuPlaybackReconRunDeviceBayer16(state,
                                                     rawInputBayer14,
                                                     expectedWords * sizeof(uint16_t),
                                                     &deviceBayer16,
                                                     &deviceWidth,
                                                     &deviceHeight,
                                                     &directRc,
                                                     &directReconTiming) != 0;
        }
        const double directReconWallMs = elapsedMs() - directReconStartMs;
        if ( directReconOk
          && deviceBayer16
          && deviceWidth == texWidth
          && deviceHeight == texHeight )
        {
            // PLAYBACK-STARTUP-WAIT-S1-FIRST-PRESENT-WARM-OUTPUT-REUSE-1 R2 (PlaybackWarmOutputReusePolicy.h): the adopted
            // output already holds this AMaZE when the warm ran on exactly this input; every other outcome runs it.
            playback_warm_output_reuse::Key presentKey;
            presentKey.frame = state->frame_id;
            presentKey.width = texWidth;
            presentKey.height = texHeight;
            presentKey.blackLevel = blackLevel;
            presentKey.wb[0] = wbMultipliers[0];
            presentKey.wb[1] = wbMultipliers[1];
            presentKey.wb[2] = wbMultipliers[2];
            presentKey.reducedHnyquist = reducedHnyquist;
            // WARM-RECON-DETERMINISM-1 F-key: this present's recon constants (the state its recon ran with)
            presentKey.state = playback_warm_output_reuse::preparedStateFrom( *state );
            // sol r17 #2: the recon worker configures (a lookahead frame's set_iso_pattern) while this GUI thread
            // presents, so decide() reads the live counts for the gate AND twice after the compare (adversary r18 A1)
            const auto readLiveConfigureCounts = []()
            {
                playback_warm_output_reuse::LiveCounts now;
                now.setClip = llrpGpuPlaybackReconSetClipCount();
                now.setLuts = llrpGpuPlaybackReconSetLutsCount();
                now.setPattern = llrpGpuPlaybackReconSetIsoPatternCount();
                // r22 adversary A1: LAST, so that no configure can store between the final load and the decision
                now.generation = llrpGpuPlaybackReconConfigureGeneration();
                return now;
            };
            bool reuseCompareAttempted = false;
            playback_warm_output_reuse::Reason reuseReason = playback_warm_output_reuse::decide(
                playbackWarmOutputReuseEnabled(),
                stagedAdopted,
                warmKey,
                presentKey,
                llrpGpuCudaSuppressed() != 0,
                validationProbeTexture,
                readLiveConfigureCounts,
                [&](bool *sameInput, QString *compareWhy)
                {
                    const double compareStartMs = elapsedMs();
                    const bool compared = gpuAmazeDebayerInputBayer16MatchesCapture(
                        deviceBayer16, texWidth, texHeight, warmKey.captureId, sameInput, compareWhy);
                    setupTiming.reuse_compare_ms = elapsedMs() - compareStartMs;
                    return compared;
                },
                &reuseCompareAttempted);
            // WARM-RECON-DETERMINISM-1: both states on a state or content miss; the opt-in dump reads the capture, so
            // before its release
            setupTiming.reuse_states = playback_warm_output_reuse::stateFields( reuseReason, warmKey, presentKey );
            if ( reuseReason == playback_warm_output_reuse::Reason::ContentMismatch )
                dumpWarmOutputReuseMiss( deviceBayer16, texWidth, texHeight, warmKey, presentKey );
            // the capture is consumed by this present on every path (no CUDA call)
            if ( warmKey.valid ) gpuAmazeDebayerReleaseInputCapture();
            const bool warmOutputReused = playback_warm_output_reuse::reuse(reuseReason);
            setupTiming.warm_output_reuse = playback_warm_output_reuse::outcomeName(reuseReason, reuseCompareAttempted);
            setupTiming.reuse_reason = playback_warm_output_reuse::reasonName(reuseReason);
            GpuAmazePresentRoute directAmazeRoute = GpuAmazePresentRoute::Inline;
            const double directAmazeStartMs = elapsedMs();
            const bool directAmazeOk =
                gpuAmazeDebayerPresentPostWbGlTextureFromDeviceBayer16(
                    presentationSerial,
                    deviceBayer16,
                    m_texture->textureId(),
                    texWidth,
                    texHeight,
                    blackLevel,
                    wbMultipliers,
                    validationProbeTexture,
                    warmOutputReused,
                    &directAmazeReason,
                    &directAmazeRenderer,
                    &directAmazeTiming,
                    reducedHnyquist,
                    &directAmazeRoute,
                    &directAmazeDrainBroken);
            const double directAmazeWallMs = elapsedMs() - directAmazeStartMs;
            if ( warmOutputReused ) reusedDeviceBayer16 = deviceBayer16;
            if ( directAmazeOk )
            {
                int validationProofRc = 0;
                llrpGpuPlaybackReconTiming_t validationProofTiming;
                memset(&validationProofTiming, 0, sizeof(validationProofTiming));
                const bool validationProofOk =
                    !validationProbeTexture
                    || llrpGpuPlaybackReconRunGlTexture(
                        state,
                        rawInputBayer14,
                        expectedWords * sizeof(uint16_t),
                        m_gpuReconSourceTexture->textureId(),
                        &validationProofRc,
                        &validationProofTiming) != 0;
                if ( validationProofOk )
                {
                    rc = directRc;
                    reconTiming = directReconTiming;
                    amazeTiming = directAmazeTiming;
                    amazeReason = directAmazeReason;
                    amazeRenderer = directAmazeRenderer;
                    Q_UNUSED(amazeReason);
                    Q_UNUSED(amazeRenderer);
                    reconWallMs = directReconWallMs;
                    amazeWallMs = directAmazeWallMs;
                    reconOk = true;
                    amazeOk = true;
                    handoffModeValue = retainedDeviceValid
                        ? QStringLiteral("retained_device_bayer16")
                        : QStringLiteral("direct_device_bayer16");
                    setupTiming.amaze_route = gpuAmazePresentRouteName(directAmazeRoute);
                    sourceTextureCurrent = validationProbeTexture;
                }
                else
                {
                    directFailureReason =
                        QStringLiteral(
                            "GPU window direct device proof texture render failed (rc=%1)")
                            .arg(validationProofRc);
                }
            }
            else
            {
                directFailureReason = directAmazeReason.isEmpty()
                    ? QStringLiteral("GPU window AMaZE direct device texture-present failed")
                    : directAmazeReason;
            }
        }
        else
        {
            directFailureReason =
                QStringLiteral("GPU window playback recon direct device handoff failed (recon_rc=%1)")
                    .arg(directRc);
        }
    }
    // R2: the capture is consumed on the paths that never reached the compare too (no CUDA call; idempotent)
    if ( warmKey.valid ) gpuAmazeDebayerReleaseInputCapture();

    const bool drainBroken = directAmazeDrainBroken || gpuAmazeDebayerInlineDrainBroken();
    if ( useGl43ComputeRecon )
    {
        if ( !reconOk || !amazeOk )
        {
            setupTiming.amaze_route = "none";
            if ( amazeReason.isEmpty() ) amazeReason = directFailureReason;
        }
    }
    else if ( !drainBroken && ( !reconOk || !amazeOk ) )
    {
        setupTiming.amaze_route = "none";
        const double reconStartMs = elapsedMs();
        reconOk =
            llrpGpuPlaybackReconRunGlTexture(state,
                                             rawInputBayer14,
                                             expectedWords * sizeof(uint16_t),
                                             m_gpuReconSourceTexture->textureId(),
                                             &rc,
                                             &reconTiming) != 0;
        reconWallMs = elapsedMs() - reconStartMs;
        const double amazeStartMs = elapsedMs();
        amazeOk =
            reconOk
            && gpuAmazeDebayerRenderPostWbGlTextureFromR16GlTexture(
                m_gpuReconSourceTexture->textureId(),
                m_texture->textureId(),
                texWidth,
                texHeight,
                blackLevel,
                wbMultipliers,
                &amazeReason,
                &amazeRenderer,
                &amazeTiming,
                reducedHnyquist);
        amazeWallMs = elapsedMs() - amazeStartMs;
        if ( reconOk && amazeOk )
        {
            setupTiming.amaze_route = "bridge";
            handoffModeValue = QStringLiteral("gl_r16_bridge");
            sourceTextureCurrent = true;
        }
        else if ( !directFailureReason.isEmpty() && amazeReason.isEmpty() )
        {
            amazeReason = directFailureReason;
        }
    }
    else if ( drainBroken && ( !reconOk || !amazeOk ) )
    {
        setupTiming.amaze_route = "none";
        if ( !directFailureReason.isEmpty() && amazeReason.isEmpty() )
        {
            amazeReason = directFailureReason;
        }
    }

    const bool ok = reconOk && amazeOk && ( !useGl43ComputeRecon || !llrpGpuCudaSuppressed() );
    const bool anyDrainBroken = drainBroken || gpuAmazeDebayerInlineDrainBroken();
    if ( amazeTiming.available )
    {
        setupTiming.amaze_kernel_ms = amazeTiming.kernelMs;
        setupTiming.amaze_download_ms = amazeTiming.downloadMs;
    }
    else if ( useGl43ComputeRecon )
    {
        setupTiming.amaze_kernel_ms = -1.0;
        setupTiming.amaze_download_ms = -1.0;
    }
    if ( timing )
    {
        *timing = llrpGpuPlaybackReconCombineTiming(
            &reconTiming, amazeTiming.available, amazeTiming.uploadMs,
            amazeTiming.kernelMs, amazeTiming.downloadMs, amazeTiming.totalMs);
    }
    if ( !ok && anyDrainBroken )
    {
        if ( madeCurrent ) doneCurrent();
        return fail(amazeReason.isEmpty()
            ? QStringLiteral("GPU window playback recon AMaZE inline drain quarantine active; falling back to CPU")
            : amazeReason);
    }
    if ( !ok )
    {
        destroyTexture();
        if ( madeCurrent ) doneCurrent();
        if ( rc == LLRP_GPU_PLAYBACK_RECON_RC_UNSUPPORTED_STATE )
        {
            return fail(QStringLiteral(
                "GPU window playback recon AMaZE texture handoff skipped for unsupported live Dual ISO state (rc=%1)").arg(rc));
        }
        if ( (reconOk || useGl43ComputeRecon) && !amazeReason.isEmpty() )
        {
            return fail(amazeReason);
        }
        return fail(QStringLiteral(
            "GPU window playback recon AMaZE texture handoff failed (recon_rc=%1)").arg(rc));
    }

    if ( reducedHnyquist ) gpuAmazeDebayerNoteReducedHnyquistFrame();
    const double postStartMs = elapsedMs();
    if ( swapTelemetryEnabled() ) noteSupersededBeforePaint(presentationSerial);
    m_retainedRgb16Size = QSize();
    m_pendingImage = QImage();
    m_pendingTextureWidth = texWidth;
    m_pendingTextureHeight = texHeight;
    m_pendingDisplayWidth = displayWidth > 0 ? displayWidth : texWidth;
    m_pendingDisplayHeight = displayHeight > 0 ? displayHeight : texHeight;
    m_gpuReconSourceTextureCurrent = sourceTextureCurrent;
    m_pendingTextureFromGpuRecon = true;
    m_textureFromGpuRecon = true;
    m_textureFromOpenGlRecon = useGl43ComputeRecon;
    m_textureDirty = false;
    m_texturePresentationActive = false;
    // Captured for paintGL(), which draws this texture through the shared preview-
    // processing shader (see the fail-closed gate above) and runs later than this call.
    m_reconPresentationOptions = options;
    // This texture is already fully written (the AMaZE render above drew straight into
    // it), unlike the QImage route where the upload is deferred to updateTextureIfNeeded().
    // The presentation serial is still only promoted to m_presentedSerial by paintGL()
    // (see paintGL()), so a submit that never reaches a real paint cannot be mistaken for
    // a presented frame.
    m_pendingPresentationSerial = presentationSerial;
    m_pendingPresentationSerialValid = presentationSerial != 0;
    if ( !m_loggedSetGpuTexture )
    {
        qInfo().nospace()
            << "gpu_window setPresentedGpuPlaybackReconAmazePostWbTexture: first texture received ("
            << texWidth << "x" << texHeight
            << ", display=" << m_pendingDisplayWidth
            << "x" << m_pendingDisplayHeight << ").";
        m_loggedSetGpuTexture = true;
    }
    // CUDA-PLAYBACK-PRESENT-CADENCE-2: paint-per-submit. The recon+AMaZE render above
    // already paid the per-frame GPU cost of a real paint on THIS thread; routing through
    // Qt's own update()-driven paint-event cycle instead risked paying that cost for
    // nothing whenever a newer submission arrived before Qt got around to painting this
    // one -- the window holds exactly one pending slot (see noteSupersededBeforePaint), so
    // a submission Qt never painted was silently dropped either way. Painting
    // synchronously, right here, means every render that reaches this point is the one
    // that gets shown. Reuses the grab idiom's own guard (grabPresentedFramebufferIfActive,
    // isExposed()/isValid()) so this never swaps a non-exposed or mid-transition window --
    // Qt reports a window as not exposed during a fullscreen enter/exit, so this also
    // covers #171's "no swap during a fullscreen transition" invariant. The GL context is
    // still current from the render above (see madeCurrent), so paintGL() and the manual
    // swap below run against it directly, with no further makeCurrent().
    bool paintedSynchronously = false;
    if ( paintPerSubmitEnabled() && isExposed() && isValid() && glContext->surface() == this )
    {
        const double postPaintStartMs = elapsedMs();   // PLAYBACK-PRESENT-TAIL-TIMING-1
        {
            WindowFramebufferScope framebuffer(glContext);
            framebuffer.bindWindow(*this);
            const playback_paint_credit::OffscreenPaintScope offscreen;
            paintGL();
        }
        if ( !manualPaintReadyForSwap() )
        {
            if (madeCurrent) doneCurrent();
            return false;
        }
        const double swapCallStartMs = elapsedMs();
        glContext->swapBuffers(this);
        m_lastPresentTailTiming.swap_return_stage_time = mlv_stage_timing_now();   // PLAYBACK-AV-SYNC-CONTINUOUS-1 r11: the A/V hand-off
        const double swapCallMs = elapsedMs() - swapCallStartMs;
        const qint64 tailSwapReturnNs = m_tailClock.nsecsElapsed();
        const bool credited = creditManualSwap(m_lastPresentTailTiming.swap_return_stage_time);
        if ( swapTelemetryEnabled() )
        {
            noteSwapCall(swapCallMs);
            noteRealSwap(m_lastPresentTailTiming.swap_return_stage_time);
        }
        if ( !credited )
        {
            if (madeCurrent) doneCurrent();
            return false;
        }
        // PLAYBACK-PRESENT-TAIL-TIMING-1: this call's tail; the swap return opens the window the next setup closes
        m_tailWindow.open(tailSwapReturnNs, swapCallStartMs - postPaintStartMs, swapCallMs);
        m_lastPresentTailTiming.painted = true;
        m_lastPresentTailTiming.post_paint_ms = m_tailWindow.prevPaintMs;
        m_lastPresentTailTiming.post_swap_ms = swapCallMs;
        // Real swap path 3 of 3: like grabPresentedFramebufferIfActive's manual swap (path 2),
        // this runs outside Qt's own paint-event cycle, so frameSwapped() (path 1) does
        // NOT fire for it -- record it explicitly so swap telemetry covers every real swap.
        paintedSynchronously = true;
    }
    // PLAYBACK-STARTUP-WAIT-S1-FIRST-PRESENT-WARM-OUTPUT-REUSE-1 R4: identity legs prove the kept output equals a fresh
    // AMaZE of the same input (never on a timing leg; its time is kept out of post_ms)
    double verifyMs = 0.0;
    if ( reusedDeviceBayer16 && warmOutputReuseVerifyRequested() )
    {
        verifyMs = verifyWarmOutputReuse(reusedDeviceBayer16, texWidth, texHeight, blackLevel, wbMultipliers,
                                         reducedHnyquist, state->frame_id);
        setupTiming.reuse_verify_ran = true;
    }
    if ( madeCurrent ) doneCurrent();
    // Only fall back to Qt's paint-event cycle when this submit did NOT already paint --
    // otherwise Qt would paint the SAME serial a second time (m_presentedSerial is only
    // promoted inside paintGL(), so a second call here would re-promote an already-shown
    // serial and pay a second vsync-blocked swap for content already on screen).
    if ( !paintedSynchronously ) update();
    postMs = elapsedMs() - postStartMs - verifyMs;
    if ( handoffMode ) *handoffMode = handoffModeValue;
    if ( timing )
    {
        timing->wall_ms = elapsedMs();
        timing->context_ms = contextMs;
        timing->setup_ms = setupMs;
        // GL measures command submission only. Leave device timing unavailable.
        if (useGl43ComputeRecon) timing->total_ms = reconWallMs + amazeWallMs;
        timing->host_gap_ms = timing->wall_ms - timing->total_ms;
        timing->recon_wall_ms = reconWallMs;
        timing->amaze_wall_ms = amazeWallMs;
        timing->post_ms = postMs;
    }
    return true;
}

double GpuDisplayWindow::verifyWarmOutputReuse(const uint16_t *deviceBayer16,
                                               int width,
                                               int height,
                                               int blackLevel,
                                               const double wbMultipliers[3],
                                               bool reducedHnyquist,
                                               uint64_t frame)
{
    QElapsedTimer clock;
    clock.start();
    auto line = [&](int identical, qint64 differing, int maxAbs, const QString &why)
    {
        qInfo().noquote() << QStringLiteral("playback_warm_output_reuse_verify frame=%1 identical=%2 differing_texels=%3 "
                                            "max_abs_diff=%4 verify_ms=%5")
                                 .arg(static_cast<qulonglong>(frame))
                                 .arg(identical)
                                 .arg(differing)
                                 .arg(maxAbs)
                                 .arg(static_cast<double>(clock.nsecsElapsed()) / 1000000.0, 0, 'f', 3)
                             + ( why.isEmpty() ? QString() : QStringLiteral(" reason=\"") + why + QStringLiteral("\"") );
    };
#if defined(QT_OPENGL_ES_2)
    Q_UNUSED(deviceBayer16); Q_UNUSED(width); Q_UNUSED(height); Q_UNUSED(blackLevel); Q_UNUSED(wbMultipliers);
    Q_UNUSED(reducedHnyquist);
    line(0, -1, -1, QStringLiteral("glGetTexImage unavailable on OpenGL ES"));
    return static_cast<double>(clock.nsecsElapsed()) / 1000000.0;
#else
    QOpenGLContext *glContext = context();
    QOpenGLFunctions *gl = glContext ? glContext->functions() : nullptr;
    using GlGetTexImageFn = void (*)(GLenum, GLint, GLenum, GLenum, void *);
    GlGetTexImageFn glGetTexImageProc =
        glContext ? reinterpret_cast<GlGetTexImageFn>(glContext->getProcAddress("glGetTexImage")) : nullptr;
    if ( !gl || !glGetTexImageProc || !m_texture || width <= 0 || height <= 0 )
    {
        line(0, -1, -1, QStringLiteral("no_gl_readback"));
        return static_cast<double>(clock.nsecsElapsed()) / 1000000.0;
    }
    QOpenGLTexture *scratch = new QOpenGLTexture(QOpenGLTexture::Target2D);
    scratch->setFormat(QOpenGLTexture::RGBA16_UNorm);
    scratch->setSize(width, height);
    scratch->setMipLevels(1);
    scratch->allocateStorage(QOpenGLTexture::RGBA, QOpenGLTexture::UInt16);
    QString amazeReason;
    bool freshDrainBroken = false;
    const bool fresh = gpuAmazeDebayerRenderPostWbGlTextureFromDeviceBayer16(deviceBayer16,
                                                                             scratch->textureId(),
                                                                             width,
                                                                             height,
                                                                             blackLevel,
                                                                             wbMultipliers,
                                                                             &amazeReason,
                                                                             nullptr,
                                                                             nullptr,
                                                                             reducedHnyquist,
                                                                             &freshDrainBroken);
    if ( freshDrainBroken || gpuAmazeDebayerInlineDrainBroken() )
    {
        line(0, -1, -1, amazeReason.isEmpty()
            ? QStringLiteral("GPU AMaZE inline drain quarantine active")
            : amazeReason);
        return static_cast<double>(clock.nsecsElapsed()) / 1000000.0;
    }
    const size_t words = static_cast<size_t>(width) * static_cast<size_t>(height) * 4u;
    std::vector<uint16_t> kept(words, 0);
    std::vector<uint16_t> again(words, 0);
    GpuPixelPackScope pack;
    if (!pack.ready())
    {
        gpuAmazeDebayerResetR16TextureBackendResources();
        delete scratch;
        line(0, -1, -1, QStringLiteral("could not prepare texture readback"));
        return static_cast<double>(clock.nsecsElapsed()) / 1000000.0;
    }
    m_texture->bind(0);
    glGetTexImageProc(GL_TEXTURE_2D, 0, GL_RGBA, GL_UNSIGNED_SHORT, kept.data());
    m_texture->release();
    scratch->bind(0);
    glGetTexImageProc(GL_TEXTURE_2D, 0, GL_RGBA, GL_UNSIGNED_SHORT, again.data());
    scratch->release();
    const GLenum error = gl->glGetError();
    // unregister the scratch texture from the AMaZE CUDA-GL cache before its GL name is freed (the next present
    // registers m_texture again)
    gpuAmazeDebayerResetR16TextureBackendResources();
    delete scratch;
    if ( !fresh || error != GL_NO_ERROR )
    {
        line(0, -1, -1, !fresh ? amazeReason : QStringLiteral("gl_error=%1").arg(static_cast<int>(error)));
        return static_cast<double>(clock.nsecsElapsed()) / 1000000.0;
    }
    qint64 differing = 0;
    int maxAbs = 0;
    for ( size_t t = 0; t < words; t += 4 )
    {
        bool texelDiffers = false;
        for ( size_t c = 0; c < 4; ++c )
        {
            const int d = std::abs(static_cast<int>(kept[t + c]) - static_cast<int>(again[t + c]));
            if ( d != 0 ) texelDiffers = true;
            if ( d > maxAbs ) maxAbs = d;
        }
        if ( texelDiffers ) ++differing;
    }
    line(differing == 0 ? 1 : 0, differing, maxAbs, QString());
    return static_cast<double>(clock.nsecsElapsed()) / 1000000.0;
#endif
}

bool GpuDisplayWindow::readGpuReconSourceBayer16Texture(QByteArray *textureBytes,
                                                       int *width,
                                                       int *height,
                                                       QString *reason)
{
    auto fail = [reason](const QString &why) -> bool
    {
        if ( reason ) *reason = why;
        return false;
    };

    if ( textureBytes ) textureBytes->clear();
    if ( width ) *width = 0;
    if ( height ) *height = 0;
    if ( !textureBytes )
    {
        return fail(QStringLiteral("GPU window recon-source texture readback requires output storage"));
    }
    if ( !m_gpuReconSourceTexture
      || !m_gpuReconSourceTextureCurrent
      || !m_pendingTextureFromGpuRecon
      || m_pendingTextureWidth <= 0
      || m_pendingTextureHeight <= 0 )
    {
        return fail(QStringLiteral("GPU window recon-source texture readback requires an active GPU recon source texture"));
    }

#if defined(QT_OPENGL_ES_2)
    return fail(QStringLiteral("GL texture readback via glGetTexImage is unavailable on OpenGL ES"));
#else
    QOpenGLContext *glContext = context();
    if ( !glContext )
    {
        return fail(QStringLiteral("GPU window recon-source texture readback requires an initialized OpenGL context"));
    }
    const bool needsCurrent = QOpenGLContext::currentContext() != glContext;
    if ( needsCurrent ) makeCurrent();
    if ( !glContext->isValid() || QOpenGLContext::currentContext() != glContext )
        return fail(QStringLiteral("Could not acquire the presentation OpenGL context"));
    const bool madeCurrent = needsCurrent;
    QOpenGLFunctions *gl = glContext->functions();
    if ( !gl )
    {
        if ( madeCurrent ) doneCurrent();
        return fail(QStringLiteral("GPU window recon-source texture readback requires OpenGL functions"));
    }
    using GlGetTexImageFn = void (*)(GLenum, GLint, GLenum, GLenum, void *);
    GlGetTexImageFn glGetTexImageProc =
        reinterpret_cast<GlGetTexImageFn>(glContext->getProcAddress("glGetTexImage"));
    if ( !glGetTexImageProc )
    {
        if ( madeCurrent ) doneCurrent();
        return fail(QStringLiteral("GL texture readback function glGetTexImage is unavailable"));
    }

    const size_t byteCount =
        static_cast<size_t>(m_pendingTextureWidth)
        * static_cast<size_t>(m_pendingTextureHeight)
        * sizeof(uint16_t);
    if ( byteCount > static_cast<size_t>(std::numeric_limits<int>::max()) )
    {
        if ( madeCurrent ) doneCurrent();
        return fail(QStringLiteral("GPU window recon-source texture is too large to read back"));
    }
    textureBytes->resize(static_cast<int>(byteCount));
    GpuPixelPackScope pack;
    if (!pack.ready())
    {
        pack.restore();
        textureBytes->clear();
        if (madeCurrent) doneCurrent();
        return fail(QStringLiteral("Cannot prepare GPU window readback"));
    }
    m_gpuReconSourceTexture->bind(0);
    glGetTexImageProc(GL_TEXTURE_2D,
                      0,
                      GL_RED,
                      GL_UNSIGNED_SHORT,
                      textureBytes->data());
    const GLenum error = gl->glGetError();
    pack.restore();
    m_gpuReconSourceTexture->release();
    if ( madeCurrent ) doneCurrent();
    if ( error != GL_NO_ERROR )
    {
        textureBytes->clear();
        return fail(QStringLiteral("glGetTexImage failed for GPU window recon-source texture with GL error 0x%1")
                    .arg(static_cast<unsigned int>(error), 0, 16));
    }
    if ( width ) *width = m_pendingTextureWidth;
    if ( height ) *height = m_pendingTextureHeight;
    if ( reason ) reason->clear();
    return true;
#endif
}

void GpuDisplayWindow::dumpWarmOutputReuseMiss(const uint16_t *deviceBayer16,
                                               int width,
                                               int height,
                                               const playback_warm_output_reuse::Key &warmKey,
                                               const playback_warm_output_reuse::Key &presentKey)
{
    const QString dir = warmOutputReuseMissDumpDir();
    if ( dir.isEmpty() ) return;
    QElapsedTimer clock;
    clock.start();
    const size_t words = width > 0 && height > 0 ? static_cast<size_t>(width) * static_cast<size_t>(height) : 0;
    std::vector<uint16_t> warm(words, 0);
    std::vector<uint16_t> play(words, 0);
    QString warmWhy = QStringLiteral("no_dims");
    QString playWhy = QStringLiteral("no_dims");
    // the warm's capture (by its id) and Play's own device input, copied to the host on the backend's capture stream
    const bool warmOk = words != 0
        && gpuAmazeDebayerDownloadBayer16ForDiagnostics(nullptr, warmKey.captureId, warm.data(), width, height, &warmWhy);
    const bool playOk = words != 0
        && gpuAmazeDebayerDownloadBayer16ForDiagnostics(deviceBayer16, 0, play.data(), width, height, &playWhy);
    qint64 differing = -1;
    qint64 first = -1;
    qint64 last = -1;
    qint64 rowsWithDiff = -1;
    int maxAbs = -1;
    if ( warmOk && playOk )
    {
        differing = 0;
        rowsWithDiff = 0;
        maxAbs = 0;
        for ( int y = 0; y < height; ++y )
        {
            bool rowDiffers = false;
            for ( int x = 0; x < width; ++x )
            {
                const size_t i = static_cast<size_t>(y) * static_cast<size_t>(width) + static_cast<size_t>(x);
                const int d = std::abs(static_cast<int>(warm[i]) - static_cast<int>(play[i]));
                if ( d == 0 ) continue;
                if ( first < 0 ) first = static_cast<qint64>(i);
                last = static_cast<qint64>(i);
                ++differing;
                rowDiffers = true;
                if ( d > maxAbs ) maxAbs = d;
            }
            if ( rowDiffers ) ++rowsWithDiff;
        }
    }
    const QString fields =
        QStringLiteral("frame=%1 width=%2 height=%3 warm_download=%4 play_download=%5 differing_words=%6 first_index=%7 "
                       "first_row=%8 last_index=%9 rows_with_diff=%10 max_abs_diff=%11")
            .arg(static_cast<qulonglong>(presentKey.frame))
            .arg(width)
            .arg(height)
            .arg(warmOk ? QStringLiteral("ok") : warmWhy)
            .arg(playOk ? QStringLiteral("ok") : playWhy)
            .arg(differing)
            .arg(first)
            .arg(first >= 0 && width > 0 ? first / width : -1)
            .arg(last)
            .arg(rowsWithDiff)
            .arg(maxAbs);
    const QString states = playback_warm_output_reuse::stateFields(
        playback_warm_output_reuse::Reason::ContentMismatch, warmKey, presentKey);
    QDir().mkpath(dir);
    const auto writeFile = [&dir](const QString &name, const char *data, qint64 bytes)
    {
        QFile file(QDir(dir).filePath(name));
        if ( !file.open(QIODevice::WriteOnly | QIODevice::Truncate) ) return false;
        const bool ok = file.write(data, bytes) == bytes;
        file.close();
        return ok;
    };
    const qint64 rawBytes = static_cast<qint64>(words * sizeof(uint16_t));
    if ( warmOk ) writeFile(QStringLiteral("warm.u16"), reinterpret_cast<const char *>(warm.data()), rawBytes);
    if ( playOk ) writeFile(QStringLiteral("play.u16"), reinterpret_cast<const char *>(play.data()), rawBytes);
    const QByteArray text = (fields.split(QLatin1Char(' ')).join(QLatin1Char('\n'))
                             + states.split(QLatin1Char(' ')).join(QLatin1Char('\n')) + QLatin1Char('\n')).toUtf8();
    writeFile(QStringLiteral("diff.txt"), text.constData(), text.size());
    qInfo().noquote() << QStringLiteral("playback_warm_output_reuse_miss_dump ") + fields + states
                             + QStringLiteral(" dump_ms=")
                             + QString::number(static_cast<double>(clock.nsecsElapsed()) / 1000000.0, 'f', 3)
                             + QStringLiteral(" dir=\"") + dir + QStringLiteral("\"");
}

bool GpuDisplayWindow::manualPaintReadyForSwap()
{
    if (m_texturePresentationActive && context() && context()->isValid()
        && !((m_textureFromGpuRecon || m_textureUsesPreviewProcessingShader)
             && playback_backend::openGlComputeRequested() && llrpGpuCudaSuppressed()))
        return true;
    if (g_swapTelemetrySessionActive) g_openGlPresentFailed = true;
    clearPresented();
    return false;
}

bool GpuDisplayWindow::creditManualSwap(double swapReturnStageTime)
{
    // A fault during the driver call cannot undo the swap. Do not export
    // the serial, give paint credit or let a capture reuse the frame.
    if (!manualPaintReadyForSwap()) return false;
    if (g_swapTelemetrySessionActive && m_textureFromGpuRecon && m_textureFromOpenGlRecon
        && GpuWindowSwapTelemetryPolicy::isNewFrameSwap(
            m_presentedSerialValid, m_presentedSerial, g_lastOpenGlReconSwapSerial))
    {
        g_lastOpenGlReconSwapSerial = m_presentedSerial;
        ++g_openGlReconSwaps;
    }
    if (m_presentedSerialValid) playback_paint_credit::notePainted(m_presentedSerial, swapReturnStageTime);
    m_composedPaint.notePaint(m_presentedSerialValid ? m_presentedSerial : 0);
    if (swapTelemetryEnabled() && playback_paint_credit::paintIsComposed()) notePaintFate(true);
    return true;
}

void GpuDisplayWindow::finishQtComputeSwap(double swapReturnStageTime)
{
    if (!m_qtComputePaintPending) return;
    m_qtComputePaintPending = false;
    if (!creditManualSwap(swapReturnStageTime))
        scheduleFailClosedToCpuView();
}

void GpuDisplayWindow::swapOutsidePaintEventAndRecord(GpuDisplayWindow *win, QOpenGLContext *glContext)
{
    glContext->swapBuffers(win);
    win->m_lastPresentTailTiming.swap_return_stage_time = mlv_stage_timing_now();
    // A fault during the swap must invalidate the serial before telemetry
    // copies it. The caller also checks before publishing a capture.
    win->manualPaintReadyForSwap();
    // Real swap path 2 of 3: this manual swap runs outside Qt's own paint-event cycle, so
    // QOpenGLWindow's frameSwapped() signal (path 1, connected in the constructor) does
    // NOT fire for it -- record it explicitly so swap telemetry covers every real swap.
    // PLAYBACK-CPU-VISUAL-CAPTURE-TIMING-2 r2: the screenshot grab and the visual-capture
    // forced paint both swap HERE, once per frame they paint, never inline.
    if ( swapTelemetryEnabled() ) win->noteRealSwap(win->m_lastPresentTailTiming.swap_return_stage_time);
    // PLAYBACK-PRESENT-TAIL-TIMING-1: a path-2 swap inside the tail window (gated like the recorder above)
    if ( swapTelemetryEnabled() ) win->m_tailWindow.grabSwap();
}

bool GpuDisplayWindow::grabPresentedFramebufferIfActive(QImage *outImage,
                                                        QString *reason,
                                                        quint64 *presentedSerial,
                                                        bool *presentedSerialValid)
{
    if ( presentedSerial ) *presentedSerial = 0;
    if ( presentedSerialValid ) *presentedSerialValid = false;

    QMutexLocker lock(&g_activeMutex);
    GpuDisplayWindow *win = g_activeWindow.load(std::memory_order_acquire);
    if ( !win )
    {
        if ( reason ) *reason = QStringLiteral("GPU window framebuffer readback requires an active GPU display window");
        return false;
    }
    if ( QThread::currentThread() != win->thread() )
    {
        if ( reason ) *reason = QStringLiteral("GPU window framebuffer readback must run on the GUI thread");
        return false;
    }
    if ( !win->isExposed() || !win->isValid() )
    {
        if ( reason ) *reason = QStringLiteral("GPU window framebuffer readback requires an exposed, valid window");
        return false;
    }

    QOpenGLContext *glContext = win->context();
    if ( !glContext )
    {
        if ( reason ) *reason = QStringLiteral("GPU window framebuffer readback requires an initialized OpenGL context");
        return false;
    }
    WindowFramebufferScope framebuffer(glContext);
    const GpuCurrentContextRestorer restore;
    const bool needsCurrent = QOpenGLContext::currentContext() != glContext || glContext->surface() != win;
    if ( !glContext->isValid() || (needsCurrent && !glContext->makeCurrent(win))
         || QOpenGLContext::currentContext() != glContext || glContext->surface() != win )
    {
        if ( reason ) *reason = QStringLiteral("GPU window readback failed to acquire its OpenGL context");
        return false;
    }
    const bool madeCurrent = needsCurrent;
    framebuffer.bindWindow(*win);

    // Call this window's real paintGL() SYNCHRONOUSLY, on the GUI thread, exactly as Qt's
    // own paint-event cycle would -- it is not suppressed or isolated in any way, so it
    // promotes whatever frame is currently pending (QImage upload or GPU-recon texture,
    // whichever route is pending) exactly as a real paint would. Reading naively via
    // QOpenGLWindow::grabFramebuffer() instead would see the BACK buffer left over from a
    // PRIOR frame once a swap has already happened (as it always has by the time a
    // screenshot is requested) -- content the GL spec leaves undefined post-swap, measured
    // here as a solid black readback despite a successful present -- so paintGL() draws
    // fresh into that framebuffer, reads it back from the END OF THAT SAME paintGL() call
    // (see m_captureReadbackRequested there), and only then is it swapped, below. Because
    // the draw and the readback are literally the same call, there is no capture/paint race
    // to isolate: whatever paintGL() just drew is unconditionally what gets read back and
    // then swapped, and the presentation serial promoted inside that same call (also see
    // paintGL()) identifies exactly that content. Owner-visible effect: a capture can
    // present a pending frame one paint earlier than Qt's own event loop otherwise would.
    win->m_captureReadbackRequested = true;
    win->m_captureReadbackSucceeded = false;
    win->m_captureReadbackImage = QImage();
    win->m_captureReadbackError.clear();
    // HFR-NATIVE-60FPS-FULLRES-1 r29 fix iteration 2 (adversary A1 on 07226bc0): drawn here, on screen only once swapped below
    {
        const playback_paint_credit::OffscreenPaintScope offscreen;   // the swap below presents it; credited after it
        win->paintGL();
    }
    win->m_captureReadbackRequested = false;

    if ( !win->m_captureReadbackSucceeded )
    {
        if ( madeCurrent ) win->doneCurrent();
        if ( reason ) *reason = win->m_captureReadbackError.isEmpty()
            ? QStringLiteral("GPU window framebuffer readback failed")
            : win->m_captureReadbackError;
        return false;
    }

    // The capture-triggered paintGL() call above genuinely drew and read back a frame --
    // swap now so the window's own swapchain reflects exactly what was just captured,
    // making this a real present rather than a side-channel readback.
    if ( !win->manualPaintReadyForSwap() )
    {
        if ( madeCurrent ) win->doneCurrent();
        if ( reason ) *reason = QStringLiteral("GPU window capture refused before swap");
        return false;
    }
    swapOutsidePaintEventAndRecord(win, glContext);
    if (!win->creditManualSwap(win->m_lastPresentTailTiming.swap_return_stage_time))
    {
        if ( madeCurrent ) win->doneCurrent();
        if ( reason ) *reason = QStringLiteral("GPU window capture invalidated during swap");
        return false;
    }
    if ( presentedSerial ) *presentedSerial = win->m_presentedSerial;
    if ( presentedSerialValid ) *presentedSerialValid = win->m_presentedSerialValid;
    if ( madeCurrent ) win->doneCurrent();

    if ( outImage ) *outImage = win->m_captureReadbackImage;
    if ( reason ) reason->clear();
    return true;
}

bool GpuDisplayWindow::presentedSerialIfActive(quint64 *presentedSerial)
{
    if ( presentedSerial ) *presentedSerial = 0;
    QMutexLocker lock(&g_activeMutex);
    GpuDisplayWindow *win = g_activeWindow.load(std::memory_order_acquire);
    if ( !win ) return false;
    if ( presentedSerial ) *presentedSerial = win->m_presentedSerial;
    return win->m_presentedSerialValid;
}

bool GpuDisplayWindow::lastUploadTelemetryIfActive(bool *directRgb, bool *usedPbo, int *textureFormat, bool *pboSupported, bool *pboEvaluated)
{
    QMutexLocker lock(&g_activeMutex);
    GpuDisplayWindow *win = g_activeWindow.load(std::memory_order_acquire);
    if ( !win ) return false;
    if ( directRgb ) *directRgb = win->m_lastUploadDirectRgb;
    if ( usedPbo ) *usedPbo = win->m_lastUploadUsedPbo;
    if ( textureFormat ) *textureFormat = win->m_lastUploadTextureFormat;
    if ( pboSupported ) *pboSupported = win->m_lastUploadPboSupported;
    if ( pboEvaluated ) *pboEvaluated = win->m_lastUploadPboEvaluated;
    return true;
}

bool GpuDisplayWindow::paintPendingForSerialIfActive(quint64 serial)
{
    if ( serial == 0 ) return false;
    QMutexLocker lock(&g_activeMutex);
    GpuDisplayWindow *win = g_activeWindow.load(std::memory_order_acquire);
    if ( !win || !win->m_pendingPresentationSerialValid ) return false;
    // HFR-NATIVE-60FPS-FULLRES-1 r30 (adversary A1 on 71104385): a composed present, never the raw presented serial (the capture's paintGL
    // promotes it before its readback, and a failed readback never swaps)
    return win->m_composedPaint.pendingFor( win->m_pendingPresentationSerial, serial );
}

bool GpuDisplayWindow::paintPendingNowIfActive(quint64 *presentedSerial)
{
    {
        QMutexLocker lock(&g_activeMutex);
        GpuDisplayWindow *win = g_activeWindow.load(std::memory_order_acquire);
        // An offscreen readback may have drawn without a successful swap.
        const bool pending = win
            && ( win->m_pendingPresentationSerialValid
                 ? win->m_composedPaint.pendingFor(win->m_pendingPresentationSerial, win->m_pendingPresentationSerial)
                 : win->m_presentedSerialValid || win->m_pendingPresentationSerial != win->m_presentedSerial );
        QOpenGLContext *glContext = win ? win->context() : nullptr;
        if ( pending && glContext && QThread::currentThread() == win->thread()
          && win->isExposed() && win->isValid() )
        {
            WindowFramebufferScope framebuffer(glContext);
            const GpuCurrentContextRestorer restore;
            const bool needsCurrent = QOpenGLContext::currentContext() != glContext || glContext->surface() != win;
            if ( !glContext->isValid() || (needsCurrent && !glContext->makeCurrent(win))
                 || QOpenGLContext::currentContext() != glContext || glContext->surface() != win )
            {
                if ( presentedSerial ) *presentedSerial = 0;
                return false;
            }
            const bool madeCurrent = needsCurrent;
            framebuffer.bindWindow(*win);
            const double paintStart = mlv_stage_timing_now();
            {
                const playback_paint_credit::OffscreenPaintScope offscreen;
                win->paintGL();
            }
            if ( !win->manualPaintReadyForSwap() )
            {
                if ( madeCurrent ) win->doneCurrent();
                if ( presentedSerial ) *presentedSerial = 0;
                return false;
            }
            // One swap for the one frame just painted, through the grab's own site (path 2).
            const double swapStart = mlv_stage_timing_now();
            swapOutsidePaintEventAndRecord(win, glContext);
            const double swapEnd = win->m_lastPresentTailTiming.swap_return_stage_time;
            const bool credited = win->creditManualSwap(win->m_lastPresentTailTiming.swap_return_stage_time);
            if ( madeCurrent ) win->doneCurrent();
            if (!credited)
            {
                if ( presentedSerial ) *presentedSerial = 0;
                return false;
            }
            win->m_lastPresentTailTiming.painted = true;
            win->m_lastPresentTailTiming.swap_return_stage_time = swapEnd;
            win->m_lastPresentTailTiming.post_paint_ms = (swapStart - paintStart) * 1000.0;
            win->m_lastPresentTailTiming.post_swap_ms = (swapEnd - swapStart) * 1000.0;
        }
    }
    return presentedSerialIfActive(presentedSerial);
}

void GpuDisplayWindow::exposeEvent(QExposeEvent *event)
{
    QOpenGLWindow::exposeEvent(event);
    if ( shouldFailClosedToCpuView() )
    {
        scheduleFailClosedToCpuView();
    }
}

void GpuDisplayWindow::initializeGL()
{
    initializeOpenGLFunctions();

    // FAIL CLOSED (GPU-TEXNR-S1-DARK-GREEN-1 round 2): mirrors
    // GpuDisplayViewport::initializeGL's connection. Without this, a context recreation
    // (not just window teardown) left m_program/m_previewProcessingProgram/m_lutSet
    // non-null pointing at objects the destroyed context owned, so ensureProgram() and
    // ensurePreviewProcessingProgram()'s "already built, return" fast path would trust
    // them instead of rebuilding against the new context.
    if ( context() )
    {
        // Qt rejects UniqueConnection for lambdas. Use the member directly.
        connect(context(), &QOpenGLContext::aboutToBeDestroyed, this,
                &GpuDisplayWindow::cleanupGLResources, Qt::UniqueConnection);
    }
    // PLAYBACK-VSYNC-DEFAULT-1: refreshed on every (re)initialization, read with the context current.
    m_wglGetSwapIntervalExt = context() ? context()->getProcAddress("wglGetSwapIntervalEXT") : nullptr;
    // LOOK-LABEL-PLAYBACK-INFO-2 r6 (adversary pass-8 A9): rendererDescription() feeds presented-frame renderer telemetry, so it
    // follows every (re)initialized context; only the log line below is once per window.
    if ( context() )
    {
        const GLubyte *currentRenderer = glGetString(GL_RENDERER);
        m_rendererDescription = currentRenderer
            ? QString::fromLatin1(reinterpret_cast<const char *>(currentRenderer))
            : QStringLiteral("unknown");
        const QSurfaceFormat currentFormat = context()->format();
        m_glVersionMajor = currentFormat.majorVersion();
        m_glVersionMinor = currentFormat.minorVersion();
        m_isSoftwareRenderer = gpuPreviewProcessingRendererIsSoftware(m_rendererDescription);
        m_isCoreProfile = (currentFormat.profile() == QSurfaceFormat::CoreProfile);
        m_glInitialized = true;
        m_previewProcessingShaderRefused = !playback_backend::openGlDisplayShaderEligible(
            m_glVersionMajor, m_glVersionMinor, m_isSoftwareRenderer, llrpGpuCudaSuppressed() != 0, true, m_isCoreProfile);
        m_glComputeRedrawRequested = false;
        m_glComputeContext.setSuppressionProbe([] { return llrpGpuCudaSuppressed() != 0; });
        QString glComputeReason;
        // Cache hardware capability only. Safe start can be cleared on this
        // same context. All five admission sites and each dispatch still
        // check the live suppression flag before starting any compute work.
        m_supportsGl43Compute =
            playback_backend::openGlComputeRequested()
            && playback_backend::openGlComputeReconEligible(
                m_glVersionMajor, m_glVersionMinor, m_isSoftwareRenderer, false,
                !m_gl43ComputeShaderFailed, m_isCoreProfile )
            && m_glComputeContext.initialize(context(), m_rendererDescription, m_isSoftwareRenderer, &glComputeReason);
        if (m_supportsGl43Compute)
        {
            GLint blocks = 0;
            GLint bindings = 0;
            m_glComputeContext.gl()->glGetIntegerv(0x90DB /* GL_MAX_COMPUTE_SHADER_STORAGE_BLOCKS */, &blocks);
            m_glComputeContext.gl()->glGetIntegerv(0x90DD /* GL_MAX_SHADER_STORAGE_BUFFER_BINDINGS */, &bindings);
            m_supportsGl43Compute = GpuGlComputeRecon::storageSupported(blocks, bindings);
            if (!m_supportsGl43Compute)
                glComputeReason = QStringLiteral("GL reconstruction requires 11 compute storage blocks and bindings");
        }

        if ( playback_backend::openGlComputeRequested() && !m_supportsGl43Compute )
        {
            if ( glComputeReason.isEmpty() )
                glComputeReason = QString::fromLatin1(playback_backend::openGlComputeReconRefusalReason(
                    m_glVersionMajor, m_glVersionMinor, m_isSoftwareRenderer, llrpGpuCudaSuppressed() != 0,
                    !m_gl43ComputeShaderFailed, m_isCoreProfile ));
            qWarning() << "GL compute unavailable:" << glComputeReason;
        }
        if ( shouldFailClosedToCpuView() )
        {
            scheduleFailClosedToCpuView();
        }
    }

    if ( m_loggedContext ) return;

    const GLubyte *renderer = glGetString(GL_RENDERER);
    const GLubyte *vendor = glGetString(GL_VENDOR);
    const GLubyte *version = glGetString(GL_VERSION);
    QOpenGLContext *glContext = context();
    const int requestedSwapInterval = format().swapInterval();
    const QSurfaceFormat realizedFormat = glContext ? glContext->format() : format();
    m_rendererDescription = renderer
        ? QString::fromLatin1(reinterpret_cast<const char *>(renderer))
        : QStringLiteral("unknown");
    qInfo().nospace()
        << "Experimental GPU window viewport initialized (renderer=" << m_rendererDescription
        << ", vendor=" << (vendor ? reinterpret_cast<const char *>(vendor) : "unknown")
        << ", version=" << (version ? reinterpret_cast<const char *>(version) : "unknown")
        << ", requested_swap_interval=" << requestedSwapInterval
        << ", realized_swap_interval=" << realizedFormat.swapInterval()
        << ", wgl_swap_interval_actual=" << wglSwapIntervalActual(m_wglGetSwapIntervalExt)
        << ").";
    // GPU-FIELD-TELEMETRY-1: the GL identity for the field log (once per process; reads only).
    if ( GpuFieldTelemetry::enabled() ) GpuFieldTelemetry::noteGlContext(glContext);
    m_loggedContext = true;
}

void GpuDisplayWindow::ensureProgram()
{
    if ( m_program ) return;
    m_program = new QOpenGLShaderProgram(this);
    m_program->bindAttributeLocation(QStringLiteral("position"), 0);
    m_program->bindAttributeLocation(QStringLiteral("texCoord"), 1);
    if ( !m_program->addShaderFromSourceCode(QOpenGLShader::Vertex, kVertexShader)
      || !m_program->addShaderFromSourceCode(QOpenGLShader::Fragment, kFragmentShader)
      || !m_program->link() )
    {
        qWarning() << "Experimental GPU window viewport shader setup failed:" << m_program->log();
        delete m_program;
        m_program = nullptr;
        m_programLinkFailed = true;
        if ( shouldFailClosedToCpuView() )
        {
            scheduleFailClosedToCpuView();
        }
    }
    else
    {
        m_programLinkFailed = false;
    }
}

void GpuDisplayWindow::ensurePreviewProcessingProgram()
{
    // Deliberately no bindAttributeLocation() pre-binding here (unlike ensureProgram()
    // above): this links the shared shader (GpuPreviewProcessing.h) exactly as
    // GpuDisplayViewport does, which queries "position"/"texCoord" locations via
    // attributeLocation() AFTER linking (see paintGL()) rather than pre-binding fixed
    // indices -- pre-binding after gpuPreviewProcessingEnsureDisplayProgram() has
    // already linked would be a no-op and silently diverge from the viewport's plan.
    gpuPreviewProcessingEnsureDisplayProgram(m_previewProcessingProgram, this);
}

void GpuDisplayWindow::destroyTexture()
{
    const bool drainQuarantined =
        gpuAmazeDebayerInlineDrainBroken() || llrpGpuPlaybackReconDrainBroken() != 0;
    if ( !drainQuarantined && ( m_texture || m_gpuReconSourceTexture ) )
    {
        gpuAmazeDebayerResetR16TextureBackendResources();
        llrpGpuPlaybackReconResetGlTextureResources();
    }
    const bool textureDeleteQuarantined =
        drainQuarantined || gpuAmazeDebayerInlineDrainBroken() || llrpGpuPlaybackReconDrainBroken() != 0;
    if ( m_texture )
    {
        if ( !textureDeleteQuarantined ) delete m_texture;
        m_texture = nullptr;
    }
    if ( m_gpuReconSourceTexture )
    {
        if ( !textureDeleteQuarantined ) delete m_gpuReconSourceTexture;
        m_gpuReconSourceTexture = nullptr;
    }
    m_pendingTextureFromGpuRecon = false;
    m_gpuReconSourceTextureCurrent = false;
    m_textureFromGpuRecon = false;
    m_textureUsesPreviewProcessingShader = false;
    m_texturePresentationActive = false;
    m_pendingTextureWidth = 0;
    m_pendingTextureHeight = 0;
    // Failed GPU replacement can destroy the texture while the last
    // host-backed frame still owns its display geometry and serial.
    if (m_pendingImage.isNull() && m_retainedRgb16Size.isEmpty())
    {
        m_pendingDisplayWidth = 0;
        m_pendingDisplayHeight = 0;
    }
}

void GpuDisplayWindow::clearStagedReconWarmKey()
{
    const bool held = m_stagedReconWarmKey.valid;
    m_stagedReconWarmKey = playback_warm_output_reuse::Key();
    // no CUDA call (the backend only clears its capture id): safe at any time, after a device loss too
    if ( held ) gpuAmazeDebayerReleaseInputCapture();
}

void GpuDisplayWindow::releaseStagedReconSlot()
{
    // PLAYBACK-STARTUP-WAIT-S1-FIRST-PRESENT-WARM-OUTPUT-REUSE-1 R2: the key describes the staged output; it goes first,
    // with or without a pair
    clearStagedReconWarmKey();
    if ( !m_stagedReconOutput && !m_stagedReconSource ) return;
    const GpuCurrentContextRestorer restore;
    QOpenGLContext *glContext = context();
    const bool needsCurrent = glContext && QOpenGLContext::currentContext() != glContext;
    if ( needsCurrent && glContext->isValid() ) makeCurrent();
    const bool madeCurrent = needsCurrent && QOpenGLContext::currentContext() == glContext;
    const bool drainQuarantined =
        gpuAmazeDebayerInlineDrainBroken() || llrpGpuPlaybackReconDrainBroken() != 0;
    // unregister the staged pair from both runtimes' CUDA-GL caches before its GL names are freed
    if ( !drainQuarantined )
    {
        gpuAmazeDebayerResetR16TextureBackendResources();
        llrpGpuPlaybackReconResetGlTextureResources();
    }
    const bool textureDeleteQuarantined =
        drainQuarantined || gpuAmazeDebayerInlineDrainBroken() || llrpGpuPlaybackReconDrainBroken() != 0;
    if ( !textureDeleteQuarantined )
    {
        delete m_stagedReconOutput;
        delete m_stagedReconSource;
    }
    m_stagedReconOutput = nullptr;
    m_stagedReconSource = nullptr;
    m_stagedReconWidth = 0;
    m_stagedReconHeight = 0;
    if ( madeCurrent ) doneCurrent();
}

void GpuDisplayWindow::cleanupGLResources()
{
    const GpuCurrentContextRestorer restore;
    // FAIL CLOSED (GPU-TEXNR-S1-DARK-GREEN-1 round 3, fable minor 1): mirrors
    // GpuDisplayViewport::cleanupGLResources -- makeCurrent() before deleting GL
    // wrappers (QOpenGLTexture/QOpenGLShaderProgram destructors require a current
    // context to release their GL-side objects; without this, Qt warns and skips the
    // GL-side deletion on a context that is not current, e.g. when this runs from the
    // QOpenGLContext::aboutToBeDestroyed handler with a different context current).
    QOpenGLContext *glContext = context();
    const bool needsCurrent = glContext && QOpenGLContext::currentContext() != glContext;
    if ( needsCurrent && glContext->isValid() ) makeCurrent();
    const bool madeCurrent = needsCurrent && QOpenGLContext::currentContext() == glContext;
    const GpuCleanupContext cleanupContext(glContext);

    // Row A: a staged prewarm pair is context-bound too (a window/fullscreen toggle or context loss frees it)
    m_glComputeRecon.cleanup(m_glComputeContext);
    m_glComputeAmaze.cleanup(m_glComputeContext);
    m_glComputeContext.reset();
    m_supportsGl43Compute = false;

    releaseStagedReconSlot();
    const QSize retainedDisplaySize(m_pendingDisplayWidth, m_pendingDisplayHeight);
    invalidatePresentedSerial();
    destroyTexture();
    // QOpenGLWindow::makeCurrent() returns void. A failed acquisition may
    // leave a different context current, with its own objects at these names.
    auto *current = QOpenGLContext::currentContext();
    const bool sharesBuffers = current && current->isValid() && glContext
        && current->shareGroup() && current->shareGroup() == glContext->shareGroup();
    auto *gl = sharesBuffers ? current->extraFunctions() : nullptr;
    for ( int i = 0; i < kUploadPboRingSize; ++i )
    {
        if ( gl && m_uploadPbos[i] != 0 )
            gl->glDeleteBuffers(1, &m_uploadPbos[i]);
        m_uploadPbos[i] = 0;
        m_uploadPboBytes[i] = 0;
    }
    m_uploadPboNext = 0;
    gpuPreviewProcessingDestroyLutTextureSet(m_lutSet);
    delete m_program;
    m_program = nullptr;
    delete m_previewProcessingProgram;
    m_previewProcessingProgram = nullptr;
    m_textureUsesPreviewProcessingShader = false;
    m_previewProcessingShaderRefused = false;
    m_programLinkFailed = false;
    m_glInitialized = false;
    m_wglGetSwapIntervalExt = nullptr;
    m_replayRetryPending = false;
    m_isCoreProfile = false;
    // The label's image is kept: the next paint re-uploads it into the new context.
    delete m_lookLabelTexture;
    m_lookLabelTexture = nullptr;
    m_lookLabelTextureDirty = true;
    // PLAYER-FULLSCREEN-CONTROL-BAR-1: the bar texture is context-bound too; the next shown paint rasterises it again.
    delete m_controlBarTexture;
    m_controlBarTexture = nullptr;
    m_controlBar.dropRaster();

    if ( madeCurrent && QOpenGLContext::currentContext() == glContext ) doneCurrent();

    // FAIL CLOSED (GPU-TEXNR-S1-DARK-GREEN-1 round 3, sol minor 1): destroyTexture()
    // above just deleted the GL texture holding whatever was last presented, without
    // touching m_pendingImage. If that content was a completed QImage upload,
    // m_textureDirty was already false (cleared by the upload that produced it), so
    // updateTextureIfNeeded()'s "not dirty -> skip" fast path would leave the window
    // blank after context recreation until the next frame happens to be submitted.
    // Re-arm the dirty flag so the next paint re-uploads m_pendingImage. A GPU-recon
    // texture has no such retained source to re-upload from (m_pendingImage is empty
    // for that route -- see setPresentedGpuPlaybackReconAmazePostWbTexture/destroyTexture,
    // which already dropped m_pendingTextureFromGpuRecon/m_textureFromGpuRecon above);
    // that content can only be regenerated by the caller re-submitting it.
    if ( !m_pendingImage.isNull() || !m_retainedRgb16Size.isEmpty() )
    {
        // Preserve the submitted RAWC display aspect independently of the
        // storage dimensions when this frame is uploaded in the new context.
        m_pendingDisplayWidth = retainedDisplaySize.width();
        m_pendingDisplayHeight = retainedDisplaySize.height();
        m_textureDirty = true;
    }
    else
    {
        m_pendingPresentationSerial = 0;
        m_pendingPresentationSerialValid = false;
    }
}

void GpuDisplayWindow::applySamplingMode(GpuDisplayViewport::SamplingMode samplingMode)
{
    if ( !m_texture ) return;
    // Matches GpuDisplayViewport::applySamplingMode's non-Bayer case exactly (the
    // window's recon texture is always already-debayered RGBA16, frameTextureMode=0,
    // so there is no m_textureIsBayer16-equivalent forced-nearest case here): bicubic
    // is done in-shader (GpuPreviewProcessing.cpp's samplingMode==2 branch) against a
    // Nearest-filtered source, so both SamplingNearest and SamplingBicubic select the
    // GL Nearest filter and only SamplingLinear selects Linear
    // (GPU-TEXNR-S1-DARK-GREEN-1 round 2 -- previously this always forced Linear,
    // ignoring PresentationOptions::samplingMode).
    const bool useNearest = samplingMode == GpuDisplayViewport::SamplingNearest;
    const bool useBicubic = samplingMode == GpuDisplayViewport::SamplingBicubic;
    const QOpenGLTexture::Filter filter = (useNearest || useBicubic)
        ? QOpenGLTexture::Nearest
        : QOpenGLTexture::Linear;
    m_texture->setMinMagFilters(filter, filter);
}

static bool contextSupportsPboMapRange(QOpenGLContext *ctx)
{
    if ( !ctx ) return false;
    return ctx->format().version() >= qMakePair(3, 0)
        || ( !ctx->isOpenGLES() && ctx->hasExtension(QByteArrayLiteral("GL_ARB_map_buffer_range")) );
}

bool GpuDisplayWindow::uploadTextureViaPbo(const QImage &uploadImage,
                                           bool directRgb,
                                           int rgbAlignment)
{
#ifndef GL_PIXEL_UNPACK_BUFFER
#define GL_PIXEL_UNPACK_BUFFER 0x88EC
#endif
#ifndef GL_STREAM_DRAW
#define GL_STREAM_DRAW 0x88E0
#endif
#ifndef GL_MAP_WRITE_BIT
#define GL_MAP_WRITE_BIT 0x0002
#endif
#ifndef GL_MAP_INVALIDATE_BUFFER_BIT
#define GL_MAP_INVALIDATE_BUFFER_BIT 0x0008
#endif
    if ( !m_texture || uploadImage.isNull() ) return false;
    QOpenGLContext *ctx = QOpenGLContext::currentContext();
    if ( !ctx || ctx != context() || !ctx->isValid() ) return false;
    if ( !contextSupportsPboMapRange(ctx) ) return false;
    QOpenGLExtraFunctions *gl = ctx->extraFunctions();
    if ( !gl ) return false;

    const GLsizeiptr totalBytes =
        static_cast<GLsizeiptr>(uploadImage.bytesPerLine()) * static_cast<GLsizeiptr>(uploadImage.height());
    if ( totalBytes <= 0 ) return false;

    const int ringSlot = m_uploadPboNext % kUploadPboRingSize;
    m_uploadPboNext = (ringSlot + 1) % kUploadPboRingSize;
    if ( m_uploadPbos[ringSlot] == 0 )
    {
        GLuint pbo = 0;
        gl->glGenBuffers(1, &pbo);
        if ( !pbo ) return false;
        m_uploadPbos[ringSlot] = pbo;
        m_uploadPboBytes[ringSlot] = 0;
    }

    gl->glBindBuffer(GL_PIXEL_UNPACK_BUFFER, m_uploadPbos[ringSlot]);
    // Always orphan before mapping so the driver never stalls on an in-flight DMA transfer.
    gl->glBufferData(GL_PIXEL_UNPACK_BUFFER, totalBytes, nullptr, GL_STREAM_DRAW);
    m_uploadPboBytes[ringSlot] = totalBytes;

    void *mapped = gl->glMapBufferRange(
        GL_PIXEL_UNPACK_BUFFER, 0, totalBytes, GL_MAP_WRITE_BIT | GL_MAP_INVALIDATE_BUFFER_BIT);
    if ( !mapped )
    {
        gl->glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
        GpuPixelUnpackScope::discardPriorErrors(gl);
        return false;
    }
    std::memcpy(mapped, uploadImage.constBits(), static_cast<size_t>(totalBytes));
    if ( gl->glUnmapBuffer(GL_PIXEL_UNPACK_BUFFER) != GL_TRUE )
    {
        gl->glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
        GpuPixelUnpackScope::discardPriorErrors(gl);
        return false;
    }

    const int alignment = directRgb ? rgbAlignment : 4;
    const GLenum glFormat = directRgb ? GL_RGB : GL_RGBA;
    m_texture->bind();
    glPixelStorei(GL_UNPACK_ALIGNMENT, alignment);
    glTexSubImage2D(GL_TEXTURE_2D,
                    0,
                    0,
                    0,
                    uploadImage.width(),
                    uploadImage.height(),
                    glFormat,
                    GL_UNSIGNED_BYTE,
                    nullptr);
    if ( alignment != 4 )
    {
        glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
    }
    m_texture->release();
    gl->glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
    const GLenum uploadError = glGetError();
    if (uploadError != GL_NO_ERROR)
        GpuPixelUnpackScope::discardPriorErrors(gl);
    return uploadError == GL_NO_ERROR;
}

void GpuDisplayWindow::updateTextureIfNeeded()
{
    if ( !m_textureDirty ) return;
    m_textureDirty = false;

    if ( !m_retainedRgb16Size.isEmpty() )
    {
        const QSize display(m_pendingDisplayWidth, m_pendingDisplayHeight);
        if ( !setPresentedRgb16(nullptr, m_retainedRgb16Size.width(), m_retainedRgb16Size.height(),
                                m_reconPresentationOptions, display, true) )
        {
            m_pendingDisplayWidth = display.width();
            m_pendingDisplayHeight = display.height();
            // One asynchronous retry for a transient allocation failure.
            // An unrecoverable failure must not produce an endless repaint loop.
            if ( !m_replayRetryPending )
            {
                m_replayRetryPending = true;
                m_textureDirty = true;
                update();
            }
            else
            {
                m_pendingPresentationSerialValid = false;
                scheduleFailClosedToCpuView();
            }
        }
        return;
    }
    if ( m_pendingImage.isNull() )
    {
        destroyTexture();
        return;
    }
    ensureProgram();
    if ( !m_program ) return;

    const QSize pendingDisplaySize(m_pendingDisplayWidth, m_pendingDisplayHeight);
    GpuPixelUnpackScope unpack;
    const auto retryUpload = [&]() {
        unpack.restore();
        destroyTexture();
        m_pendingDisplayWidth = pendingDisplaySize.width();
        m_pendingDisplayHeight = pendingDisplaySize.height();
        if (!m_replayRetryPending)
        {
            m_replayRetryPending = true;
            m_textureDirty = true;
            update();
        }
        else
        {
            m_pendingPresentationSerialValid = false;
            scheduleFailClosedToCpuView();
        }
    };
    if (!unpack.ready())
    {
        retryUpload();
        return;
    }
    if ( m_textureFromGpuRecon || m_textureUsesPreviewProcessingShader )
    {
        destroyTexture();
    }
    const int rgbAlignment = ( m_pendingImage.format() == QImage::Format_RGB888 )
        ? gpu_image_upload::directRgb888UnpackAlignment(m_pendingImage.width(), m_pendingImage.bytesPerLine())
        : 0;
    const bool directRgb = ( rgbAlignment != 0 );
    const QImage uploadImage =
        ( m_pendingImage.format() == QImage::Format_RGBA8888 || directRgb )
            ? m_pendingImage
            : m_pendingImage.convertToFormat(QImage::Format_RGBA8888);
    const QOpenGLTexture::TextureFormat targetTexFormat = directRgb
        ? QOpenGLTexture::RGB8_UNorm
        : QOpenGLTexture::RGBA8_UNorm;
    const QOpenGLTexture::PixelFormat targetPixelFormat = directRgb
        ? QOpenGLTexture::RGB
        : QOpenGLTexture::RGBA;
    if ( !m_texture
      || m_texture->width() != uploadImage.width()
      || m_texture->height() != uploadImage.height()
      || m_texture->format() != targetTexFormat )
    {
        destroyTexture();
        m_texture = new QOpenGLTexture(QOpenGLTexture::Target2D);
        m_texture->setFormat(targetTexFormat);
        m_texture->setSize(uploadImage.width(), uploadImage.height());
        m_texture->setMipLevels(1);
        m_texture->allocateStorage(targetPixelFormat, QOpenGLTexture::UInt8);
        m_texture->setWrapMode(QOpenGLTexture::ClampToEdge);
        m_texture->setMinMagFilters(QOpenGLTexture::Linear, QOpenGLTexture::Linear);
    }
    if ( pendingDisplaySize.width() > 0 && pendingDisplaySize.height() > 0 )
    {
        m_pendingDisplayWidth = pendingDisplaySize.width();
        m_pendingDisplayHeight = pendingDisplaySize.height();
    }
    m_lastUploadDirectRgb = directRgb;
    m_lastUploadUsedPbo = false;
    m_lastUploadTextureFormat = static_cast<int>(targetTexFormat);
    QOpenGLContext *uploadCtx = QOpenGLContext::currentContext();
    m_lastUploadPboEvaluated = ( uploadCtx != nullptr );
    m_lastUploadPboSupported = contextSupportsPboMapRange(uploadCtx);
    if ( m_lastUploadPboEvaluated && !m_lastUploadPboSupported )
    {
        static bool loggedUnsupportedPbo = false;
        if ( !loggedUnsupportedPbo )
        {
            loggedUnsupportedPbo = true;
            qInfo().noquote() << QStringLiteral("gpu_window: PBO map_buffer_range unsupported on this GL context; using synchronous texture upload fallback.");
        }
    }
    const bool usedPbo = uploadTextureViaPbo(uploadImage, directRgb, rgbAlignment);
    m_lastUploadUsedPbo = usedPbo;
    if ( !usedPbo )
    {
        if ( directRgb )
        {
            QOpenGLPixelTransferOptions uploadOpts;
            uploadOpts.setAlignment(rgbAlignment);
            m_texture->setData(QOpenGLTexture::RGB,
                               QOpenGLTexture::UInt8,
                               uploadImage.constBits(),
                               &uploadOpts);
        }
        else
        {
            m_texture->setData(QOpenGLTexture::RGBA,
                               QOpenGLTexture::UInt8,
                               uploadImage.constBits());
        }
    }
    if (!unpack.succeeded() || !m_texture->isStorageAllocated())
    {
        retryUpload();
        return;
    }
    m_replayRetryPending = false;
    m_pendingTextureFromGpuRecon = false;
    m_gpuReconSourceTextureCurrent = false;
    m_textureFromGpuRecon = false;
    m_pendingTextureWidth = uploadImage.width();
    m_pendingTextureHeight = uploadImage.height();
    m_texturePresentationActive = false;

    // Presentation-serial promotion happens once, uniformly, in paintGL() -- for both
    // this QImage upload and the GPU-recon texture route (which never reaches this
    // function at all, since its texture write happens at submit time) -- so it always
    // reflects whichever route's content m_texture currently holds. See paintGL().
}

void GpuDisplayWindow::drawLookLabel(int fbw, int fbh)
{
    m_lookLabelDrawnText.clear();
    if ( m_lookLabelText.isEmpty() || fbw <= 0 || fbh <= 0 ) return;

    // Rasterise only when the text or the size changes; every other paint reuses the texture.
    const int fontPx = look_label::fontPixels(fbh, look_label::activeSizePreset());
    // PLAYBACK-INFO-LABEL-CPU-WORDING-1 r1b (adversary A1 on 93e5e38c): a raster wider than the framebuffer was squeezed into the
    // clamped quad; it is redrawn smaller to fit, so the quad stays 1:1, and a resize to another width re-fits it.
    const int fitWidth = look_label::fitWidthPixels(fbw, look_label::marginPixels(fontPx));
    if ( m_lookLabelImageText != m_lookLabelText || m_lookLabelImageFontPx != fontPx
         || m_lookLabelImageFitWidth != fitWidth )
    {
        // r2 (adversary A2 on d651eccb): a null raster (allocation failure) never replaces a cached label that differs only in its
        // fit width; the key stays uncommitted, so the next paint retries.
        QImage image = renderLookLabelOverlayImageFitted(m_lookLabelText, fontPx, fitWidth)
                           .convertToFormat(QImage::Format_RGBA8888_Premultiplied);
        const bool onlyFitWidthChanged = m_lookLabelImageText == m_lookLabelText && m_lookLabelImageFontPx == fontPx;
        if ( look_label::commitLabelRaster(image.isNull(), onlyFitWidthChanged) )
        {
            m_lookLabelImage = image;
            m_lookLabelImageText = m_lookLabelText;
            m_lookLabelImageFontPx = fontPx;
            m_lookLabelImageFitWidth = fitWidth;
            m_lookLabelTextureDirty = true;
        }
    }
    if ( m_lookLabelImage.isNull() ) return;
    // r2 (adversary A1 on d651eccb): a raster still wider than the fit width at the floor height is not drawn (never squeezed
    // into the clamped quad), so no text is reported drawn.
    if ( !look_label::labelFitsWidth(m_lookLabelImage.width(), fitWidth) ) return;
    ensureProgram();
    if ( !m_program ) return;
    // LOOK-LABEL-PLAYBACK-INFO-1: the info lines change at up to 4 Hz while playing; a same-size image is uploaded into
    // the existing texture. It is reallocated only on a size change or after a context loss (the texture was deleted).
    if ( m_lookLabelTextureDirty && m_lookLabelTexture
         && m_lookLabelTexture->width() == m_lookLabelImage.width()
         && m_lookLabelTexture->height() == m_lookLabelImage.height() )
    {
        GpuPixelUnpackScope unpack;
        if (!unpack.ready()) return;
        m_lookLabelTexture->setData(QOpenGLTexture::RGBA, QOpenGLTexture::UInt8,
                                    m_lookLabelImage.constBits());
        if (!unpack.succeeded()) return;
        m_lookLabelTextureDirty = false;
    }
    if ( m_lookLabelTextureDirty || !m_lookLabelTexture )
    {
        GpuPixelUnpackScope unpack;
        if (!unpack.ready()) return;
        delete m_lookLabelTexture;
        m_lookLabelTexture = new QOpenGLTexture(QOpenGLTexture::Target2D);
        m_lookLabelTexture->setFormat(QOpenGLTexture::RGBA8_UNorm);
        m_lookLabelTexture->setSize(m_lookLabelImage.width(), m_lookLabelImage.height());
        m_lookLabelTexture->setMipLevels(1);
        m_lookLabelTexture->allocateStorage(QOpenGLTexture::RGBA, QOpenGLTexture::UInt8);
        m_lookLabelTexture->setWrapMode(QOpenGLTexture::ClampToEdge);
        // Drawn 1:1 on whole device pixels, so nearest is exact.
        m_lookLabelTexture->setMinMagFilters(QOpenGLTexture::Nearest, QOpenGLTexture::Nearest);
        m_lookLabelTexture->setData(QOpenGLTexture::RGBA, QOpenGLTexture::UInt8,
                                    m_lookLabelImage.constBits());
        if (!unpack.succeeded() || !m_lookLabelTexture->isStorageAllocated())
        {
            delete m_lookLabelTexture;
            m_lookLabelTexture = nullptr;
            return;
        }
        m_lookLabelTextureDirty = false;
    }

    // PLAYER-FULLSCREEN-CONTROL-BAR-LABEL-LIFT-1: lifted above the shown bar, keyed on the same bool the bar's draw tests.
    const QRect rect = look_label::overlayRectAbove(QSize(fbw, fbh), m_lookLabelImage.size(),
                                                    look_label::marginPixels(fontPx),
                                                    look_label::barInsetPixels(m_controlBar.shown(), fbh));
    if ( rect.isEmpty() ) return;
    const float left = 2.0f * rect.x() / fbw - 1.0f;
    const float right = 2.0f * (rect.x() + rect.width()) / fbw - 1.0f;
    const float top = 1.0f - 2.0f * rect.y() / fbh;
    const float bottom = 1.0f - 2.0f * (rect.y() + rect.height()) / fbh;
    // Same orientation as the frame quad: screen-top is texture v=0 (QImage row 0).
    const float verts[16] = {
        left,  top,    0.0f, 0.0f,
        right, top,    1.0f, 0.0f,
        left,  bottom, 0.0f, 1.0f,
        right, bottom, 1.0f, 1.0f,
    };

    // Premultiplied "over" for colour; destination alpha is left alone (DWM composites it).
    glEnable(GL_BLEND);
    glBlendFuncSeparate(GL_ONE, GL_ONE_MINUS_SRC_ALPHA, GL_ZERO, GL_ONE);
    m_program->bind();
    m_lookLabelTexture->bind(0);
    m_program->setUniformValue("frameTexture", 0);
    const int posLoc = m_program->attributeLocation("position");
    const int texLoc = m_program->attributeLocation("texCoord");
    m_program->enableAttributeArray(posLoc);
    m_program->enableAttributeArray(texLoc);
    m_program->setAttributeArray(posLoc, GL_FLOAT, verts, 2, 4 * sizeof(float));
    m_program->setAttributeArray(texLoc, GL_FLOAT, verts + 2, 2, 4 * sizeof(float));
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    m_program->disableAttributeArray(posLoc);
    m_program->disableAttributeArray(texLoc);
    m_lookLabelTexture->release();
    m_program->release();
    glDisable(GL_BLEND);
    m_lookLabelDrawnText = m_lookLabelText;
}

void GpuDisplayWindow::paintGL()
{
    // Qt can recreate the native context on the existing QObject without
    // invoking initializeGL again. Refresh the renderer and capabilities.
    if ( !m_glInitialized )
    {
        if ( !context() || !context()->isValid() || QOpenGLContext::currentContext() != context() )
            return;
        initializeGL();
    }
    if (playback_backend::openGlComputeRequested())
    {
        // Scope the draw check to this paint. A clean retained image can
        // skip upload entirely, leaving a caller's old error pending.
        bool ready = false;
        for (int n = 0; n < 16; ++n)
        {
            const GLenum error = glGetError();
            if (error == GL_NO_ERROR) { ready = true; break; }
            if (error == GL_OUT_OF_MEMORY || error == 0x0507 /* GL_CONTEXT_LOST */) break;
        }
        // Draining must not conceal a failed manual framebuffer bind.
        // GL_NONE silently discards color writes even on a valid context.
        if (ready)
        {
            GLint bound = -1, drawn = GL_NONE;
            glGetIntegerv(GL_FRAMEBUFFER_BINDING, &bound);
            const bool es = context()->isOpenGLES();
            if (!es || context()->format().majorVersion() >= 3)
                glGetIntegerv(es ? 0x8825 : 0x0C01, &drawn); // DRAW_BUFFER0 / DRAW_BUFFER
            else
                drawn = GL_BACK; // ES 2 has no draw buffer selection
            ready = glGetError() == GL_NO_ERROR && drawn != GL_NONE
                && static_cast<GLuint>(bound) == defaultFramebufferObject();
        }
        if (!ready)
        {
            m_captureReadbackSucceeded = false;
            m_captureReadbackError = QStringLiteral("OpenGL presentation target is unavailable");
            clearPresented();
            scheduleFailClosedToCpuView();
            return;
        }
    }
    // The GL window paints the preview outside the QGraphicsView: same preview paint sink.
    const preview_paint_timing::Scope paintTiming;
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_CULL_FACE);
    glDisable(GL_BLEND);

    const qreal dpr = devicePixelRatio();
    const int fbw = static_cast<int>(width() * dpr);
    const int fbh = static_cast<int>(height() * dpr);
    glViewport(0, 0, std::max(1, fbw), std::max(1, fbh));
    glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);

    // Always runs, whether this paintGL() call came from Qt's own paint-event cycle or
    // synchronously from grabPresentedFramebufferIfActive() -- a capture is a real paint,
    // so it promotes pending state exactly as any other paint would (see the header doc
    // comment on grabPresentedFramebufferIfActive for the owner-visible effect).
    updateTextureIfNeeded();

    // A GPU-recon texture (post-WB-undo linear camera RGB) must ALWAYS draw through the
    // shared preview-processing shader with its LUTs bound -- never the plain passthrough
    // program, which is only correct for already display-referred content (the QImage
    // route). setPresentedGpuPlaybackReconAmazePostWbTexture already refuses to accept a
    // recon texture whose processing options/LUTs are not usable, but that is re-checked
    // here rather than trusted, so a texture that somehow reached this point with its
    // LUTs torn down (e.g. destroyTexture() racing a paint) is refused rather than ever
    // shown through passthrough (GPU-TEXNR-S1-DARK-GREEN-1).
    const bool presentingReconTexture = m_textureFromGpuRecon || m_textureUsesPreviewProcessingShader;
    const bool reconLutsReady = presentingReconTexture
        && gpuPreviewProcessingLutTextureSetReady(m_lutSet, m_reconPresentationOptions.previewProcessing);
    const bool computeSuppressed = presentingReconTexture
        && playback_backend::openGlComputeRequested() && llrpGpuCudaSuppressed();
    const bool reconRefused = gpuPreviewProcessingReconTexturePresentationRefused(
        presentingReconTexture, m_lutSet, m_reconPresentationOptions.previewProcessing) || computeSuppressed;
    QOpenGLShaderProgram *activeProgram = presentingReconTexture ? m_previewProcessingProgram : m_program;

    if (computeSuppressed)
    {
        clearPresented();
        scheduleFailClosedToCpuView();
    }
    if ( !m_texture || !activeProgram || width() <= 0 || height() <= 0 || reconRefused )
    {
        m_texturePresentationActive = false;
        m_presentedSerialValid = false;
        m_composedPaint.noteCleared();   // r30: a composed paint that drew no frame
        if (g_swapTelemetrySessionActive && presentingReconTexture) g_openGlPresentFailed = true;
        m_lookLabelDrawnText.clear();
        if ( m_captureReadbackRequested )
        {
            m_captureReadbackSucceeded = false;
            m_captureReadbackError = QStringLiteral("GPU window framebuffer readback found no presented texture");
        }
        if ( !m_loggedPaint )
        { qInfo() << "gpu_window paintGL: no texture/program yet (clearing)."; m_loggedPaint = true; }
        // GPU-WINDOW-FATE-TELEMETRY-FAIL-PATH-1: the open frame's fate is this refused paint
        if ( swapTelemetryEnabled() ) notePaintFate(false);
        // PLAYER-FULLSCREEN-CONTROL-BAR-1 (adversary r1 A4): the bar's clicks are routed with or without a frame, so
        // it is drawn here too; returns at once while hidden.
        drawControlBar(fbw, fbh);
        return;
    }

    // Fit the frame to the window, preserving aspect ratio (letterbox).
    const float winAspect = static_cast<float>(width()) / static_cast<float>(height());
    const int displayWidth = m_pendingDisplayWidth > 0 ? m_pendingDisplayWidth : m_texture->width();
    const int displayHeight = m_pendingDisplayHeight > 0 ? m_pendingDisplayHeight : m_texture->height();
    const float imgAspect = static_cast<float>(displayWidth) / static_cast<float>(displayHeight);
    float sx = 1.0f;
    float sy = 1.0f;
    if ( imgAspect > winAspect ) sy = winAspect / imgAspect;
    else                         sx = imgAspect / winAspect;
    m_lastPaintedPicture = PaintedPicture{ true, fbw, fbh, dpr, sx, sy };   // PLAYER-GL-WINDOW-INPUT-PARITY-1 r2: read by lastPaintedPicture()

    // Interleaved [x, y, u, v]; screen-top maps to texture v=0 (matches the corrected
    // GpuDisplayViewport quad so QImage row 0 / image top shows at the top -> upright).
    const float verts[16] = {
        -sx,  sy, 0.0f, 0.0f,
         sx,  sy, 1.0f, 0.0f,
        -sx, -sy, 0.0f, 1.0f,
         sx, -sy, 1.0f, 1.0f,
    };

    activeProgram->bind();
    m_texture->bind(0);
    activeProgram->setUniformValue("frameTexture", 0);
    if ( presentingReconTexture )
    {
        GpuPreviewProcessingDisplayUniforms displayUniforms;
        displayUniforms.textureSize = QVector2D(static_cast<float>(m_texture->width()),
                                                static_cast<float>(m_texture->height()));
        displayUniforms.frameTextureMode = 0;   // already-debayered RGBA16 texture
        displayUniforms.samplingMode = static_cast<int>(m_reconPresentationOptions.samplingMode);
        displayUniforms.zebraEnabled = m_reconPresentationOptions.showZebras;
        displayUniforms.zebraUnderThreshold = m_reconPresentationOptions.zebraUnderThreshold;
        displayUniforms.zebraOverThreshold = m_reconPresentationOptions.zebraOverThreshold;
        gpuPreviewProcessingBindDisplayUniformsAndTextures(
            activeProgram, m_reconPresentationOptions.previewProcessing, m_lutSet,
            displayUniforms, reconLutsReady);
    }
    // attributeLocation() (not hardcoded 0/1) works for both programs: the passthrough
    // program's locations were pre-bound to 0/1 before linking (see ensureProgram()), and
    // the shared preview-processing program's were left to driver auto-assignment and are
    // looked up the same way GpuDisplayViewport::paintGL() does.
    const int posLoc = activeProgram->attributeLocation("position");
    const int texLoc = activeProgram->attributeLocation("texCoord");
    activeProgram->enableAttributeArray(posLoc);
    activeProgram->enableAttributeArray(texLoc);
    activeProgram->setAttributeArray(posLoc, GL_FLOAT, verts, 2, 4 * sizeof(float));
    activeProgram->setAttributeArray(texLoc, GL_FLOAT, verts + 2, 2, 4 * sizeof(float));
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    activeProgram->disableAttributeArray(posLoc);
    activeProgram->disableAttributeArray(texLoc);
    m_texture->release();
    if ( presentingReconTexture )
    {
        gpuPreviewProcessingReleaseDisplayTextures(m_lutSet, reconLutsReady);
    }
    // QImage fallback draws under GL can also carry the pending audio serial.
    // A failed draw must never promote that serial or earn swap credit.
    if (playback_backend::openGlComputeRequested()
        && (glGetError() != GL_NO_ERROR || (presentingReconTexture && llrpGpuCudaSuppressed())))
    {
        activeProgram->release();
        m_captureReadbackSucceeded = false;
        m_captureReadbackError = QStringLiteral("OpenGL presentation draw failed or was suppressed");
        clearPresented();
        // This queues recovery without taking the active window lock.
        m_supportsGl43Compute = false;
        scheduleFailClosedToCpuView();
        return;
    }
    activeProgram->release();
    m_texturePresentationActive = true;
    // LOOK-FULLSCREEN-PARITY-1: after the frame, before the capture readback below, so a
    // capture holds exactly what the screen shows.
    drawLookLabel(fbw, fbh);
    drawControlBar(fbw, fbh);   // PLAYER-FULLSCREEN-CONTROL-BAR-1: returns at once while the bar is hidden

    // Promote whichever route (QImage upload or GPU-recon texture) most recently
    // supplied pending state into "presented" -- runs for EVERY real paintGL() draw,
    // including a capture-triggered one (see grabPresentedFramebufferIfActive), so the
    // presented serial always identifies exactly the content m_texture holds right now,
    // for both routes, not only the QImage path. presentedSerialValid is false when the
    // route that produced this content did not supply a presentationSerial.
    m_presentedSerial = m_pendingPresentationSerial;
    m_presentedSerialValid = m_pendingPresentationSerialValid;
    // Audio may be waiting on any GL-window serial, including a QImage fallback.
    m_qtComputePaintPending = (playback_backend::openGlComputeRequested() || m_textureFromOpenGlRecon)
        && playback_paint_credit::paintIsComposed();
    // HFR-NATIVE-60FPS-FULLRES-1 r29 (adversary A1 on cf403dba): this paint drew that serial; the conform tracker credits it now
    if (!m_qtComputePaintPending)
    {
        if ( m_presentedSerialValid ) playback_paint_credit::notePainted( m_presentedSerial );
        m_composedPaint.notePaint( m_presentedSerialValid ? m_presentedSerial : 0 );
        if ( playback_paint_credit::paintIsComposed() )
        {
            if ( swapTelemetryEnabled() ) notePaintFate(true);
        }
    }

    if ( !m_loggedPresented )
    {
        qInfo().nospace() << "gpu_window paintGL: presented a frame texture ("
                          << m_texture->width() << "x" << m_texture->height()
                          << ", display=" << displayWidth
                          << "x" << displayHeight << ").";
        m_loggedPresented = true;
    }

    // Capture readback: grabPresentedFramebufferIfActive() sets m_captureReadbackRequested
    // and calls this paintGL() directly and synchronously, then swaps afterward. Reading
    // back here, at the end of the very call that just drew, means the pixels captured are
    // always exactly what this call presented -- never a stale back buffer, never a frame
    // one step removed from what m_presentedSerial above identifies.
    if ( m_captureReadbackRequested )
    {
        if ( fbw <= 0 || fbh <= 0 )
        {
            m_captureReadbackSucceeded = false;
            m_captureReadbackError = QStringLiteral("GPU window framebuffer readback found a non-positive window size");
        }
        else
        {
            QImage grabbed(fbw, fbh, QImage::Format_RGBA8888);
            const GLenum readbackError = readWindowPixels(grabbed);
            if ( readbackError != GL_NO_ERROR )
            {
                m_captureReadbackSucceeded = false;
                m_captureReadbackError = QStringLiteral(
                    "glReadPixels failed for GPU window framebuffer readback with GL error 0x%1")
                    .arg(static_cast<unsigned int>(readbackError), 0, 16);
            }
            else
            {
                // GL reads bottom-up; QImage rows are top-down.
                m_captureReadbackImage = verticallyFlipped(grabbed);
                m_captureReadbackSucceeded = true;
                m_captureReadbackError.clear();
            }
        }
    }

    // Diagnostic (env-gated MLVAPP_WINDOW_READBACK_DIR): read back the ACTUAL rendered
    // framebuffer so the on-screen output can be compared against the clean input
    // displayImage. Reveals upload/shader corruption (interleaving/banding) -- but NOT
    // DWM alpha compositing, which happens after this readback. Capped; inert by default.
    static const QByteArray rbDir = qgetenv("MLVAPP_WINDOW_READBACK_DIR");
    if ( !rbDir.isEmpty() )
    {
        static int rbCounter = 0;
        if ( rbCounter < 24 && fbw > 0 && fbh > 0 )
        {
            QImage out(fbw, fbh, QImage::Format_RGBA8888);
            if (readWindowPixels(out) != GL_NO_ERROR) return;
            static const bool mk = QDir().mkpath(QString::fromLocal8Bit(rbDir));
            Q_UNUSED(mk);
            const QString p = QString::fromLocal8Bit(rbDir)
                + QStringLiteral("/rb_%1.png").arg(rbCounter, 5, 10, QChar('0'));
            verticallyFlipped(out).save(p, "PNG");   // GL bottom-up -> top-down
            ++rbCounter;
        }
    }
}

// PLAYER-FULLSCREEN-CONTROL-BAR-1: the fullscreen control bar on the GL path. Hidden costs one bool test per paint:
// no raster, no upload, no GL state change. Shown: the whole bar is rasterised and uploaded once per size and play
// state; a changed timecode string re-rasterises only its cell, uploaded into the same texture; the playhead is one
// scissored rectangle fill. Same orientation and 1:1 device-pixel mapping as the look label.
void GpuDisplayWindow::drawControlBar(int fbw, int fbh)
{
    if ( !m_controlBar.shown() ) return;
    if ( fbw <= 0 || fbh <= 0 ) return;
    const fullscreen_bar::Layout layout = fullscreen_bar::layoutFor(QSize(fbw, fbh));
    if ( layout.bar.isEmpty() ) return;
    ensureProgram();
    if ( !m_program ) return;

    const fullscreen_bar::Feed &feed = m_controlBar.feed();
    fullscreen_bar::Raster need = m_controlBar.rasterFor(layout.bar.size());
    if ( need == fullscreen_bar::Raster::Timecode && ( !m_controlBarTexture || m_controlBarImage.isNull() ) )
    {
        need = fullscreen_bar::Raster::Full;
    }
    if ( need == fullscreen_bar::Raster::Full )
    {
        GpuPixelUnpackScope unpack;
        if (!unpack.ready()) return;
        m_controlBarImage = renderFullscreenControlBar(layout, feed);
        m_controlBar.noteRaster(need, layout.bar.size());
        if ( m_controlBarImage.isNull() ) return;
        if ( !m_controlBarTexture
          || m_controlBarTexture->width() != m_controlBarImage.width()
          || m_controlBarTexture->height() != m_controlBarImage.height() )
        {
            delete m_controlBarTexture;
            m_controlBarTexture = new QOpenGLTexture(QOpenGLTexture::Target2D);
            m_controlBarTexture->setFormat(QOpenGLTexture::RGBA8_UNorm);
            m_controlBarTexture->setSize(m_controlBarImage.width(), m_controlBarImage.height());
            m_controlBarTexture->setMipLevels(1);
            m_controlBarTexture->allocateStorage(QOpenGLTexture::RGBA, QOpenGLTexture::UInt8);
            m_controlBarTexture->setWrapMode(QOpenGLTexture::ClampToEdge);
            m_controlBarTexture->setMinMagFilters(QOpenGLTexture::Nearest, QOpenGLTexture::Nearest);
        }
        m_controlBarTexture->setData(QOpenGLTexture::RGBA, QOpenGLTexture::UInt8, m_controlBarImage.constBits());
        if (!unpack.succeeded() || !m_controlBarTexture->isStorageAllocated())
        {
            delete m_controlBarTexture;
            m_controlBarTexture = nullptr;
            m_controlBar.dropRaster();
            return;
        }
        m_controlBar.noteUpload();
    }
    else if ( need == fullscreen_bar::Raster::Timecode )
    {
        GpuPixelUnpackScope unpack;
        if (!unpack.ready()) return;
        const QImage cell = renderFullscreenControlBarTimecode(layout, feed.timecode);
        m_controlBar.noteRaster(need, layout.bar.size());
        if ( !cell.isNull() )
        {
            const QPoint at = layout.timecode.topLeft() - layout.bar.topLeft();
            // Keep the CPU copy whole too, so a later full upload of it is never stale.
            for ( int y = 0; y < cell.height(); ++y )
            {
                std::memcpy(m_controlBarImage.scanLine(at.y() + y) + at.x() * 4, cell.constScanLine(y),
                            static_cast<size_t>(cell.width()) * 4);
            }
            m_controlBarTexture->bind(0);
            glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
            glTexSubImage2D(GL_TEXTURE_2D, 0, at.x(), at.y(), cell.width(), cell.height(),
                            GL_RGBA, GL_UNSIGNED_BYTE, cell.constBits());
            m_controlBarTexture->release();
            if (!unpack.succeeded())
            {
                m_controlBar.dropRaster();
                return;
            }
            m_controlBar.noteUpload();
        }
    }
    if ( !m_controlBarTexture ) return;

    const QRect rect = layout.bar;
    const float left = 2.0f * rect.x() / fbw - 1.0f;
    const float right = 2.0f * (rect.x() + rect.width()) / fbw - 1.0f;
    const float top = 1.0f - 2.0f * rect.y() / fbh;
    const float bottom = 1.0f - 2.0f * (rect.y() + rect.height()) / fbh;
    // Screen-top is texture v=0 (QImage row 0), as for the frame and the look label.
    const float verts[16] = {
        left,  top,    0.0f, 0.0f,
        right, top,    1.0f, 0.0f,
        left,  bottom, 0.0f, 1.0f,
        right, bottom, 1.0f, 1.0f,
    };
    // Opaque: no blending (paintGL leaves GL_BLEND disabled after the label).
    m_program->bind();
    m_controlBarTexture->bind(0);
    m_program->setUniformValue("frameTexture", 0);
    const int posLoc = m_program->attributeLocation("position");
    const int texLoc = m_program->attributeLocation("texCoord");
    m_program->enableAttributeArray(posLoc);
    m_program->enableAttributeArray(texLoc);
    m_program->setAttributeArray(posLoc, GL_FLOAT, verts, 2, 4 * sizeof(float));
    m_program->setAttributeArray(texLoc, GL_FLOAT, verts + 2, 2, 4 * sizeof(float));
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    m_program->disableAttributeArray(posLoc);
    m_program->disableAttributeArray(texLoc);
    m_controlBarTexture->release();
    m_program->release();

    // The playhead: one rectangle (a scissored clear; GL's origin is bottom-left).
    const QRect head = fullscreen_bar::playheadRect(layout, feed.frame, feed.totalFrames);
    if ( !head.isEmpty() )
    {
        const QColor c = fullscreenControlBarPlayheadColor();
        glEnable(GL_SCISSOR_TEST);
        glScissor(head.x(), fbh - (head.y() + head.height()), head.width(), head.height());
        glClearColor(static_cast<float>(c.redF()), static_cast<float>(c.greenF()), static_cast<float>(c.blueF()), 1.0f);
        glClear(GL_COLOR_BUFFER_BIT);
        glDisable(GL_SCISSOR_TEST);
        glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
    }
}

bool GpuDisplayWindow::setControlBarStateIfActive(bool shown, const fullscreen_bar::Feed &feed, qint64 nowMs)
{
    GpuDisplayWindow *win = g_activeWindow.load(std::memory_order_acquire);
    if ( !win || QThread::currentThread() != win->thread() ) return false;
    const bool changedShown = shown ? win->m_controlBar.show(nowMs) : win->m_controlBar.hide(nowMs);
    const bool changedFeed = win->m_controlBar.noteFeed(feed);   // a no-op while hidden
    // A show or hide asks for one paint even while playing (adversary r1 pass 3 A1): the next frame's paint may be far
    // off (a slow decode, a stall), and a show and hide both between two paints would never be seen. A feed-only
    // change (position, timecode, play state) while playing is drawn by the next frame's paint; paused, one paint.
    if ( changedShown || ( changedFeed && !feed.playing ) ) win->update();
    return true;
}

fullscreen_bar::Layout GpuDisplayWindow::controlBarLayoutIfActive()
{
    GpuDisplayWindow *win = g_activeWindow.load(std::memory_order_acquire);
    if ( !win ) return fullscreen_bar::Layout();
    const qreal dpr = win->devicePixelRatio();
    // The same framebuffer size paintGL() computes.
    return fullscreen_bar::layoutFor(QSize(static_cast<int>(win->width() * dpr), static_cast<int>(win->height() * dpr)));
}

void GpuDisplayWindow::controlBarBeginSessionIfActive(qint64 nowMs)
{
    GpuDisplayWindow *win = g_activeWindow.load(std::memory_order_acquire);
    if ( !win || QThread::currentThread() != win->thread() ) return;
    win->m_controlBar.beginSession(nowMs);
}

fullscreen_bar::Counters GpuDisplayWindow::controlBarSessionIfActive(qint64 nowMs)
{
    GpuDisplayWindow *win = g_activeWindow.load(std::memory_order_acquire);
    return win ? win->m_controlBar.session(nowMs) : fullscreen_bar::Counters();
}
