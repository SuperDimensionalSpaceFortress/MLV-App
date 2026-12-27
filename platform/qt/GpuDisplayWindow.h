/*!
 * \file GpuDisplayWindow.h
 * \author Claude
 * \copyright 2026
 * \brief QOpenGLWindow-based GPU preview for NVIDIA Optimus hybrid laptops.
 *
 * A QOpenGLWidget set as a QGraphicsView viewport (GpuDisplayViewport) renders
 * correctly into its offscreen FBO but is NEVER composited to the panel on an NVIDIA
 * Optimus hybrid -> solid black (proven on the Dell RTX 3060 across drivers and even
 * software llvmpipe; it is the QOpenGLWidget-into-backing-store composition that fails,
 * not the GPU). A QOpenGLWindow is a real native window with its OWN swapchain that DWM
 * presents directly, so it DOES display on the hybrid (proven on the Dell: a
 * QOpenGLWindow cycles colors on the panel, both top-level and createWindowContainer-
 * embedded, rendering on the discrete 3060). This is QTBUG-68329's accepted workaround.
 *
 * This hosts the preview frame in a QOpenGLWindow embedded via
 * QWidget::createWindowContainer in place of the QGraphicsView, gated by
 * MLVAPP_EXPERIMENTAL_GL_WINDOW_VIEWPORT. Milestone 1: the CPU presentImage path
 * (passthrough RGBA). Later milestones add the GPU no-readback texture paths and a
 * shared renderer with GpuDisplayViewport.
 */
#ifndef GPUDISPLAYWINDOW_H
#define GPUDISPLAYWINDOW_H

#include <QImage>
#include <QByteArray>
#include <QElapsedTimer>
#include <QPointer>
#include <QSize>
#include <QString>
#include <QOpenGLFunctions>
#include <QOpenGLShaderProgram>
#include <QOpenGLTexture>
#include <QOpenGLWindow>
#include "GpuDisplayViewport.h"
#include "GpuGlComputeAmaze.h"
#include "GpuGlComputeContext.h"
#include "GpuGlComputeRecon.h"
#include "GpuPreviewProcessing.h"
#include "GpuWindowSwapTelemetry.h"
#include "PlaybackWarmOutputReusePolicy.h"
#include "FullscreenControlBarPolicy.h"   // PLAYER-FULLSCREEN-CONTROL-BAR-1: the bar's Presenter member
#include "../../src/mlv/llrawproc/llrawproc.h"
#include <array>
#include <cstddef>
#include <cstdint>
#include <vector>

class QGraphicsView;
struct GpuAmazeDebayerBackendTiming;

class GpuDisplayWindow : public QOpenGLWindow, protected QOpenGLFunctions
{
    Q_OBJECT
public:
    static const char *environmentVariableName(void);
    static bool isRequestedByEnvironment(void);
    static bool isActive(void);
    /* The active window's own QWindow, or nullptr when none is active. Used by
     * --gui-smoke-playback's foreground-forcing (CUDA-PERF-PLAYBACK-FOREGROUND-1) to
     * activate the GPU display window alongside the main window -- it is embedded via
     * createWindowContainer, so it has no OS-level foreground state of its own (that
     * belongs to the top-level MainWindow), but still needs QWindow::requestActivate()
     * so Qt does not consider it backgrounded. */
    static QWindow *activeWindow(void);

    /* Replace the QGraphicsView with a QOpenGLWindow container in the same layout
     * slot and register it as the active preview window. Returns true on success. */
    static bool installInPreview(QGraphicsView *view);

    /* Route a CPU RGBA frame (or a clear) to the active window. Return true when the
     * window handled it (so the QOpenGLWidget/pixmap path can be skipped). Safe to call
     * from any thread; work is marshaled to the window's GUI thread. */
    static QSize effectiveDisplaySizeForImage(const QSize &imageSize,
                                              const QSize &requestedDisplaySize);
    static bool presentImageIfActive(const QImage &image,
                                     const QSize &displaySize = QSize(),
                                     quint64 presentationSerial = 0);
    /* Hybrid CPU-decode + OpenGL display shader (non-NVIDIA / OpenGL 3.3+ GPUs): upload a
     * CPU-debayered 16-bit RGB frame and grade/scale it through the shared preview-processing
     * GLSL display shader. Fails closed (returns false) on software OpenGL renderers, OpenGL
     * < 3.3, shader compile failure, GPU suppression, or unsupported active stages. GUI-thread only. */
    static bool presentRgb16IfActive(const uint16_t *imageData,
                                     int width,
                                     int height,
                                     const GpuDisplayViewport::PresentationOptions &options,
                                     const QSize &displaySize = QSize());
    static bool supportsPreviewProcessingShaderIfActive(void);
    static bool previewProcessingShaderRefusedIfActive(void);
    static bool supportsGl43ComputeIfActive(void);
    static bool refuseComputeAfterFailedPresent();
    static bool gl43ComputeAvailableIfActiveAnyThread(void);
    static void setRequireHardwareGlIfActive(bool required);
    /* Temporarily yield to the replaced QGraphicsView (GraphicsZoomView) while Zoom 100% /
     * interactive pan-zoom is active, and resume the GL window when returning to Zoom Fit.
     * GUI-thread only; no-op if no window is installed or it permanently failed closed. */
    static void setSuspendedForZoom(bool suspended);
    static bool clearIfActive(void);
    static QString rendererDescription(void);
    static bool presentAmazePostWbTextureIfActive(
        const float *rawFrame,
        int width,
        int height,
        int blackLevel,
        const double wbMultipliers[3],
        const GpuDisplayViewport::PresentationOptions &options,
        const QSize &displaySize = QSize(),
        QString *reason = nullptr,
        QString *rendererDescription = nullptr,
        GpuAmazeDebayerBackendTiming *timing = nullptr);
    static bool presentGpuPlaybackReconAmazePostWbTextureIfActive(
        const uint16_t *rawInputBayer14,
        size_t rawInputBayer14Words,
        const llrpGpuPlaybackReconState_t *state,
        int blackLevel,
        const double wbMultipliers[3],
        const GpuDisplayViewport::PresentationOptions &options,
        QString *reason = nullptr,
        llrpGpuPlaybackReconTiming_t *timing = nullptr,
        QString *handoffMode = nullptr,
        bool validationProbeTexture = false,
        const uint16_t *retainedDeviceBayer16 = nullptr,
        int retainedDeviceWidth = 0,
        int retainedDeviceHeight = 0,
        int displayWidth = 0,
        int displayHeight = 0,
        quint64 presentationSerial = 0);
    /* PLAYBACK-GL-PRESENT-SETUP-STALL-1: the active window's lastPresentSetupTiming()
     * (a default value when no window is active). GUI-thread only; read it right after
     * presentGpuPlaybackReconAmazePostWbTextureIfActive. */
    static GpuPresentSetupTiming lastPresentSetupTimingIfActive(void);
    /* PLAYBACK-CUDA-BLUR-UPLOAD-STALL-CODE-1: the blur fields alone, of the active window's last
     * presentAmazePostWbTextureIfActive or presentRgb16IfActive call; read it right after one. */
    static GpuPresentSetupTiming lastBlurUploadTimingIfActive(void);
    /* PLAYBACK-PRESENT-TAIL-TIMING-1: the active window's last recon present tail (default when none is active).
     * GUI-thread only; read it right after presentGpuPlaybackReconAmazePostWbTextureIfActive. */
    static GpuPresentTailTiming lastPresentTailTimingIfActive(void);
    /* PLAYBACK-PRESENT-TAIL-TIMING-1 r3: the smoke runner slept sleptNs on the GUI thread (MainWindow::
     * sleepGuiThreadForSmokeRunner); counted inside the active window's open tail window, never as GUI work. r17 (r16
     * adversary A1): one call per slept segment, made before a dispatch inside the sleep can close that window
     * (MainWindow::chargeSmokeRunnerSleepSegment). */
    static void noteSmokeRunnerSleepIfActive(qint64 sleptNs);
    /* PLAYBACK-STARTUP-WAIT-PREWARM-1 Row B: warm the playback recon texture route while paused (program compile,
     * one AMaZE run at texWidth x texHeight on temporary textures, then freed). Changes nothing on screen. GUI-thread
     * only; summary receives one "ok=... program_ms=... amaze_ms=..." fragment for the log.
     * PLAYBACK-STARTUP-WAIT-S1-FIRST-PRESENT-SETUP-1 Row A: unless MLVAPP_PLAYBACK_ROUTE_PREWARM_STAGE=0, a warm that
     * succeeds keeps its pair as the staged slot (summary "staged=1") instead of freeing it. */
    static bool prewarmPlaybackReconRouteIfActive(int texWidth, int texHeight, QString *summary = nullptr);
    /* PLAYBACK-STARTUP-WAIT-S1-FIRST-PRESENT-SETUP-1 Row A: free the prewarm's staged recon pair (CUDA reset, then
     * delete) when one is held -- on clip close and before a prewarm is re-armed. GUI-thread only; a no-op without an
     * active window or a staged pair. */
    static void releaseStagedPlaybackReconSlotIfActive(void);
    /* PLAYBACK-STARTUP-WAIT-S1-RECON-WARM-RUN-1 Row W: run the first recon present's AMaZE (device Bayer16 -> RGBA16)
     * from the paused warm run's retained output into the staged slot's output texture, so Play's first AMaZE is not
     * the first on the device path. Only when a staged pair exists at exactly width x height; never assigns m_texture
     * or m_gpuReconSourceTexture and never paints. GUI-thread only; the caller still owns (and releases) the token.
     * kernelMs gets the AMaZE kernel time when it ran; false with reason when it did not. */
    /* PLAYBACK-STARTUP-WAIT-S1-FIRST-AMAZE-AT-PLAY-1 Row 0: the AMaZE run is probed; *amazeTiming (optional)
     * receives its timing and probe. */
    static bool warmStagedReconSlotFromDeviceBayer16IfActive(const uint16_t *deviceBayer16,
                                                             int width,
                                                             int height,
                                                             int blackLevel,
                                                             const double wbMultipliers[3],
                                                             bool reducedHnyquist,
                                                             double *kernelMs,
                                                             QString *reason,
                                                             GpuAmazeDebayerBackendTiming *amazeTiming = nullptr,
                                                             uint64_t frame = 0,
                                                             uint64_t setClipCountAfter = 0,
                                                             uint64_t setLutsCountAfter = 0,
                                                             uint64_t setPatternCountAfter = 0,
                                                             // r22 adversary A1: a caller that names none never matches
                                                             uint64_t configureGenerationAfter = UINT64_MAX,
                                                             QString *reuseCapture = nullptr,
                                                             const playback_warm_output_reuse::PreparedState *warmState = nullptr);
    /* PLAYBACK-STARTUP-WAIT-S1-FIRST-PRESENT-WARM-OUTPUT-REUSE-1 R2 (PlaybackWarmOutputReusePolicy.h): after the warm's
     * AMaZE succeeded, its input is captured and the staged slot's warm key is set (frame, dims, black, WB, H-Nyquist,
     * the set_clip / set_luts counts after the warm run, the capture id); *reuseCapture says ok, failed,
     * symbol_missing, cuda_suppressed or backend_not_loaded (none when AMaZE did not succeed).
     * PLAYBACK-STARTUP-WAIT-S1-WARM-RECON-DETERMINISM-1 F-key: *warmState (the recon constants of the warm's output) is
     * keyed too; without it the key's state is unknown and Play never reuses (state_mismatch). */
    static bool readGpuReconSourceBayer16TextureIfActive(QByteArray *textureBytes,
                                                        int *width,
                                                        int *height,
                                                        QString *reason = nullptr);
    /* Read back the frame this window's OWN swapchain is about to present: makes the
     * context current, calls this window's real paintGL() SYNCHRONOUSLY on the GUI
     * thread (the same function Qt's own paint-event cycle calls), reads the resulting
     * default framebuffer with glReadPixels from inside that same paintGL() call --
     * before any further swap can leave it stale -- and only then swaps. Because
     * paintGL() runs normally (it is not suppressed or isolated in any way), it promotes
     * whatever frame is currently pending exactly as a real paint would, for BOTH the
     * QImage and the GPU-recon texture route; the pixels read back are therefore always
     * exactly what THIS call just drew and swapped. Owner-visible effect: a capture
     * presents a pending frame one paint early, rather than waiting for Qt's own next
     * paint event -- there is no "stale-but-valid" gap, because capture and paint are the
     * same synchronous operation and never race. Never a screen-region capture: pixels
     * come only from this window's own default framebuffer. GUI-thread only; call after a
     * completed present. Image size is the window's real device-pixel framebuffer size.
     * presentedSerial, when non-null, receives the presentationSerial (see
     * presentImageIfActive / presentGpuPlaybackReconAmazePostWbTextureIfActive) of the
     * frame this call actually presented, and presentedSerialValid reports whether that
     * route supplied a real serial (false before any frame has ever been presented, after
     * clearIfActive(), or when a route did not supply a presentationSerial). */
    static bool grabPresentedFramebufferIfActive(QImage *outImage,
                                                 QString *reason = nullptr,
                                                 quint64 *presentedSerial = nullptr,
                                                 bool *presentedSerialValid = nullptr);
    /* PLAYBACK-CPU-VISUAL-CAPTURE-TIMING-1 (--visual-capture-dir only): the presentationSerial paintGL() last
     * promoted (m_presentedSerial) -- a cheap read, no paint and no readback. Returns its validity; false when
     * no window is active. */
    static bool presentedSerialIfActive(quint64 *presentedSerial);
    /* Records the most recent updateTextureIfNeeded() upload path (direct RGB888 vs RGBA8888, PBO vs fallback, texture format). */
    static bool lastUploadTelemetryIfActive(bool *directRgb, bool *usedPbo, int *textureFormat, bool *pboSupported = nullptr, bool *pboEvaluated = nullptr);
    /* HFR-NATIVE-60FPS-FULLRES-1 r28 (adversary A1 on e052947c): whether the active window was handed a frame with
     * presentationSerial >= serial that its paintGL() has not drawn yet (a deferred paint still to come). False when no
     * window is active, serial is 0, or this window was never handed that frame. */
    static bool paintPendingForSerialIfActive(quint64 serial);
    /* Same, after first painting a pending frame synchronously (paintGL() + swap, the grab idiom without its
     * readback) when one is waiting on Qt's deferred update(); a frame already painted is not painted again.
     * GUI-thread only. */
    static bool paintPendingNowIfActive(quint64 *presentedSerial);
    /* Logical size of the active preview window (empty if none). Used by the display
     * scene-geometry calc so the playback preview resolution tracks the QOpenGLWindow
     * surface, not the hidden QGraphicsView. GUI-thread only. */
    static QSize displaySize(void);

    /* PLAYER-GL-WINDOW-INPUT-PARITY-1 r2: what the last paintGL() that drew a frame letterboxed it with -- its
     * framebuffer size, the device pixel ratio, and the quad's half-extents sx/sy from the fit block -- so viewer
     * picks map through the picture actually on screen (gpu_window_input::drawnPictureRect), not a guess from the
     * requested route or the live stretch. valid is false before any frame was drawn, while the window holds no
     * texture, and from any hand-over, clear or no-frame paint until a paintGL draws again (a pick then is refused,
     * never mapped through a picture that is no longer, or not yet, on screen). Read-only: paintGL records it with
     * one plain member store; nothing painted or presented changes. GUI-thread only. */
    struct PaintedPicture
    {
        bool valid = false;
        int framebufferWidth = 0;
        int framebufferHeight = 0;
        qreal devicePixelRatio = 1.0;
        float scaleX = 0.0f;
        float scaleY = 0.0f;
    };
    PaintedPicture lastPaintedPicture(void) const;

    /* LOOK-FULLSCREEN-PARITY-1: the "current look" label paintGL() draws in the window's
     * bottom-right corner (empty text = no label). The label is rasterised once per change
     * of text or framebuffer height and kept as a texture; every paint composites that one
     * cached quad over the frame, so captures (grabPresentedFramebufferIfActive) see exactly
     * what the screen shows. GUI-thread only; false when no window is active.
     * LOOK-LABEL-PLAYBACK-INFO-1: `repaintNow` false (MainWindow passes it while playing) only
     * stores the text: the next frame's paintGL() draws it, so the label adds no paint (swap
     * telemetry, playback_paint_credit and the composed-paint count are unaffected). */
    static bool setLookLabelIfActive(const QString &text, bool repaintNow = true);
    /* LOOK-LABEL-FONT-SETTINGS-1: one repaint after the user picks a Fullscreen Label Size (the
     * menu action only, never per frame), and only while a label is set: paintGL() re-rasterises
     * it at the new size (its cache keys on the font size). GUI-thread only. */
    static void requestLookLabelRepaintIfActive(void);
    /* The label text the most recent paintGL() actually drew ("" when it drew none). */
    static QString lookLabelDrawnTextIfActive(void);

    /* Opt-in (MLVAPP_PLAYBACK_SMOKE_TELEMETRY, the same env var that gates MainWindow's
     * playback smoke frame telemetry) swap-cadence telemetry: records every REAL buffer
     * swap this window performs -- Qt's own automatic swap after paintGL() and the
     * explicit swapBuffers() in grabPresentedFramebufferIfActive -- so displayed cadence
     * can be joined against PresentMon and against frames_presented (which counts
     * submissions, not swaps). Call resetSwapTelemetry() at playback-smoke-session start
     * and swapTelemetrySnapshot() at session end; the latter also CLOSES the session (see
     * below), so it must be called exactly once per session, at the end. GUI-thread only,
     * like the swaps themselves.
     *
     * Zero cost and zero output when the env var is unset: the constructor never connects
     * frameSwapped() to the recorder in that case (the env var is cached and cannot change
     * mid-run, so this is decided once, not re-checked per swap), and swapTelemetrySnapshot()
     * never emits a summary.
     *
     * Same gate also covers fate telemetry (CUDA-PLAYBACK-PRESENT-CADENCE-1): the window
     * holds exactly one pending frame, not a queue, so a present call that arrives before
     * paintGL() drew the previous one silently overwrites it. noteSupersededBeforePaint()
     * counts and logs that as "superseded_before_paint", and the count is folded into
     * swapTelemetrySnapshot()'s summary alongside the swap count -- see
     * docs/cuda-playback-present-cadence.md for why this, not GUI-thread work on a named
     * component (overlays/scopes/histogram/slider/look-assist/logging) or swap-chain
     * recreation, accounts for the gap between frames produced and frames shown.
     *
     * The session id and its active/closed state live at file scope in GpuDisplayWindow.cpp,
     * not on this instance: they must survive the window being inactive when a session
     * begins, or being destroyed and recreated mid-session, so the summary swapTelemetrySnapshot()
     * returns never reports a different session than the playback_smoke.gate line it is
     * paired with. Once a session is closed, noteRealSwap() is a no-op for any further swap
     * (queued or screenshot-capture swaps included) until the next resetSwapTelemetry() --
     * so the summary and every already-emitted per-swap gpu_window.swap line always agree. */
    static void resetSwapTelemetry(quint64 sessionId);
    static GpuWindowSwapTelemetrySnapshot swapTelemetrySnapshot(void);

    /* PLAYER-FULLSCREEN-CONTROL-BAR-1: the fullscreen control bar paintGL() draws over the bottom of the frame
     * (drawControlBar). shown/feed as MainWindow's idle clock and feed decide; a feed is ignored while hidden. A show
     * or hide asks for one update() even while playing; a feed-only change asks for one only while paused (playing,
     * the next frame's paint draws it). GUI-thread only; false when no window is active. */
    static bool setControlBarStateIfActive(bool shown, const fullscreen_bar::Feed &feed, qint64 nowMs);
    /* The bar layout on the active window's framebuffer as paintGL() would draw it now (device pixels; empty when
     * no window is active). */
    static fullscreen_bar::Layout controlBarLayoutIfActive(void);
    /* Starts a fullscreen session on the active window's bar counters (Presenter::beginSession). A window created
     * later starts at zero, so all its work is in that session. GUI-thread only; a no-op when no window is active. */
    static void controlBarBeginSessionIfActive(qint64 nowMs);
    /* What the active window's bar did since its last controlBarBeginSessionIfActive (all zero when no window is
     * active). Bound: a window replaced during a session takes its own counts with it. */
    static fullscreen_bar::Counters controlBarSessionIfActive(qint64 nowMs);

    explicit GpuDisplayWindow(QWindow *parent = nullptr);
    ~GpuDisplayWindow() override;

    void setPresentedImage(const QImage &image,
                           const QSize &displaySize = QSize(),
                           quint64 presentationSerial = 0);
    /* Direct GL_RGB8 / PBO upload path for QImage::Format_RGB888 without RGBA8888 conversion. */
    static bool supportsDirectRgb8Upload(const QImage &image);
    bool setPresentedRgb16(const uint16_t *imageData,
                           int width,
                           int height,
                           const GpuDisplayViewport::PresentationOptions &options,
                           const QSize &displaySize = QSize());
    void clearPresented(void);
    bool setPresentedAmazePostWbTexture(
        const float *rawFrame,
        int width,
        int height,
        int blackLevel,
        const double wbMultipliers[3],
        const GpuDisplayViewport::PresentationOptions &options,
        const QSize &displaySize,
        QString *reason,
        QString *rendererDescription,
        GpuAmazeDebayerBackendTiming *timing);
    bool setPresentedGpuPlaybackReconAmazePostWbTexture(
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
        quint64 presentationSerial = 0);
    bool prewarmPlaybackReconRoute(int texWidth, int texHeight, QString *summary);
    /* Where the last setPresentedGpuPlaybackReconAmazePostWbTexture() call's setup block
     * spent its time (reset at the start of every call). */
    const GpuPresentSetupTiming &lastPresentSetupTiming(void) const { return m_lastPresentSetupTiming; }
    bool readGpuReconSourceBayer16Texture(QByteArray *textureBytes,
                                          int *width,
                                          int *height,
                                          QString *reason);

protected:
    void exposeEvent(QExposeEvent *event) override;
    void initializeGL() override;
    void paintGL() override;
    /* PLAYBACK-PRESENT-TAIL-TIMING-1: runs only in Qt's own paint cycle (swap path 1), never for a direct paintGL()
     * call; stamps the path-1 paint start for noteQtPaintSwap(). */
    void paintUnderGL() override;

signals:
    /* Emitted on the GUI thread when this window fails closed and restores the replaced QGraphicsView
     * so MainWindow can update its backend status label and re-present any paused frame immediately. */
    void cpuViewRestored(const QString &reason);

private:
    friend class GuiSmokeTest; // Exercise real context-loss teardown/rebuild without requiring the OS to recreate the platform window.

    /* One recorded real swap: monotonic swap serial (1-based, distinct from the
     * presentationSerial identifying WHICH submitted frame it displayed), the QPC-ms
     * timestamp of the swap (the UTC-ISO timestamp is formatted only for the per-swap log
     * line, not retained here), and that frame's presentationSerial when known. */
    struct SwapTelemetryRecord
    {
        quint64 swapSerial = 0;
        double qpcMs = 0.0;
        quint64 presentedSerial = 0;
        bool presentedSerialValid = false;
        bool atReturn = false; // qpcMs was read when the swap returned, not in the later frameSwapped() slot
    };
    // Bounded, preallocated once at construction -- never grows, never reallocates, so a
    // long playback session costs no more memory than a short one. Oldest entries are
    // overwritten (ring index = swapSerial % capacity); the running aggregates below (not
    // a ring scan) answer the session-summary questions (count/fps/max gap).
    static const int kSwapTelemetryRingCapacity = 2048;
    /* The frameSwapped() slot. Qt gives no time at its swap's return, so this one is read here, after it, and marked so.
     * With the hand-off record off every swap is recorded here, the app's own ones too. */
    void noteRealSwap(void);
    /* The same for the hand-off record, with the swap's return already read on the stage clock (seconds): paint-per-submit
     * reads it right after swapBuffers(), and the tail bookkeeping between must not move the row. */
    void noteRealSwapAt(double stageTime, bool atReturn = true);
    /* The ONE manual swap site (real swap path 2 of 3): swaps a frame painted outside Qt's paint-event cycle
     * (grabPresentedFramebufferIfActive, paintPendingNowIfActive) and records it. Context already current. */
    static void swapOutsidePaintEventAndRecord(GpuDisplayWindow *win, QOpenGLContext *glContext);
    /* Fate telemetry (CUDA-PLAYBACK-PRESENT-CADENCE-1; GPU-WINDOW-FATE-TELEMETRY-FAIL-PATH-1):
     * the ACCEPT hook, called by setPresentedImage() at its top and by
     * setPresentedGpuPlaybackReconAmazePostWbTexture() once it has accepted the frame, before
     * either writes the new frame's pending serial, with the NEW submission's
     * presentationSerial. (The recon route may already have run destroyTexture() to reallocate
     * its texture, which resets pending dimensions and flags but neither the pending serial nor
     * the fate slot, so the frame it replaces still gets its fate here.) It
     * reads m_presentFateSlot, which only the fate hooks write, never
     * m_texturePresentationActive, which refusals, clears, staged-slot adoption and texture
     * loss also drop: a frame still open in the slot (accepted, never seen by a paint) is
     * superseded_before_paint, and the new serial opens the slot. With telemetry disabled it
     * does nothing; outside a session the slot still moves and nothing is counted. */
    void noteSupersededBeforePaint(quint64 supersedingSerial);
    /* The other fate hooks, gated like noteSupersededBeforePaint: a submit refused before
     * it reached the pending slot (the recon route's fail()); a paintGL() that drew the
     * open frame or refused to; a clearPresented() that dropped it unpainted. */
    void noteRefusedAtSubmit(quint64 serial);
    void notePaintFate(bool drew);
    void noteClearFate(void);
    /* PLAYBACK-VSYNC-DEFAULT-1: records one timed paint-per-submit swapBuffers() call (see
     * GpuWindowSwapTelemetryCounters::swapCallSamplesMs), gated like noteRealSwap(). Reads
     * wglGetSwapIntervalEXT once per session, at the first timed swap, context current. */
    void noteSwapCall(double swapCallMs);
    /* PLAYBACK-PRESENT-TAIL-TIMING-1: frameSwapped() after a paintUnderGL() stamp: one path-1 paint+swap pair. */
    void noteQtPaintSwap(void);

    void setPresentedImageInternal(const QImage &image,
                                   const QSize &displaySize,
                                   quint64 presentationSerial,
                                   bool alreadyOwned);
    bool uploadTextureViaPbo(const QImage &uploadImage,
                             bool directRgb,
                             int rgbAlignment);
    void ensureProgram(void);
    void ensurePreviewProcessingProgram(void);
    void updateTextureIfNeeded(void);
    void destroyTexture(void);
    /* Row A: free the staged pair, unregistering both runtimes' CUDA-GL caches first (reset before delete). */
    void releaseStagedReconSlot(void);
    /* Row W: the member half of warmStagedReconSlotFromDeviceBayer16IfActive. */
    bool warmStagedReconSlotFromDeviceBayer16(const uint16_t *deviceBayer16,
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
                                              const playback_warm_output_reuse::PreparedState *warmState);
    /* R2: clears the warm key and the backend's input capture (no CUDA call). */
    void clearStagedReconWarmKey(void);
    /* PLAYBACK-STARTUP-WAIT-S1-WARM-RECON-DETERMINISM-1 F-diag (opt-in: MLVAPP_PLAYBACK_WARM_REUSE_MISS_DUMP_DIR; nothing
     * runs without it). On a content miss, before the capture is released: copies the warm's captured AMaZE input and
     * Play's device input to the host, writes <dir>/warm.u16 and <dir>/play.u16 (raw little-endian words), both recon
     * states and the difference (differing words, first index, max abs diff, the row of the first) to <dir>/diff.txt,
     * and logs one playback_warm_output_reuse_miss_dump line. Diagnostic only: Play's AMaZE runs unchanged. */
    void dumpWarmOutputReuseMiss(const uint16_t *deviceBayer16,
                                 int width,
                                 int height,
                                 const playback_warm_output_reuse::Key &warmKey,
                                 const playback_warm_output_reuse::Key &presentKey);
    /* R4 (identity legs only, MLVAPP_SMOKE_FIRST_PRESENT_CAPTURE=1): after a reused frame was painted and swapped, run
     * its AMaZE fresh from the same device input into a scratch RGBA16 texture, read both textures back and compare
     * them; logs one playback_warm_output_reuse_verify line. Context current. Returns the wall ms it took. */
    double verifyWarmOutputReuse(const uint16_t *deviceBayer16,
                                 int width,
                                 int height,
                                 int blackLevel,
                                 const double wbMultipliers[3],
                                 bool reducedHnyquist,
                                 uint64_t frame);
    void applySamplingMode(GpuDisplayViewport::SamplingMode samplingMode);
    /* Releases every context-bound processing resource (passthrough program, shared
     * preview-processing program, LUT texture set) so the next present rebuilds them
     * from scratch, mirroring GpuDisplayViewport::cleanupGLResources. Called from the
     * destructor and from QOpenGLContext::aboutToBeDestroyed so a context recreation
     * (not just window teardown) cannot leave stale/non-null GL wrappers behind that
     * would otherwise short-circuit ensureProgram()/ensurePreviewProcessingProgram()'s
     * "already built" check and get bound as if still valid (GPU-TEXNR-S1-DARK-GREEN-1
     * round 2). */
    void cleanupGLResources(void);
    bool shouldFailClosedToCpuView(void) const;
    QString failClosedReason(void) const;
    void scheduleFailClosedToCpuView(void);
    void swapToReplacedView(void);
    void swapToGlContainer(void);
    void restoreReplacedView(void);
    /* LOOK-FULLSCREEN-PARITY-1: composites the cached look label over the frame just drawn. */
    void drawLookLabel(int fbw, int fbh);
    /* PLAYER-FULLSCREEN-CONTROL-BAR-1: draws the cached bar quad and the playhead; returns at once when hidden. */
    void drawControlBar(int fbw, int fbh);

    QOpenGLShaderProgram *m_program;
    // Shared with GpuDisplayViewport (GpuPreviewProcessing.h): the display shader +
    // LUT set used to render recon/preview textures (post-WB-undo linear camera RGB)
    // through the SAME processing path the viewport uses, instead of passthrough.
    QOpenGLShaderProgram *m_previewProcessingProgram;
    GpuPreviewProcessingLutTextureSet m_lutSet;
    GpuPresentSetupTiming m_lastPresentSetupTiming;
    GpuPresentSetupTiming m_lastBlurUploadTiming;   // reset at the start of the two calls that fill it
    /* PLAYBACK-PRESENT-TAIL-TIMING-1: the recon present tail and the window from a path-3 swap return to the next
     * setup start (GpuPresentTailWindow.h; open while m_tailWindow.isOpen()). All on m_tailClock; POD only. */
    QElapsedTimer m_tailClock;
    GpuPresentTailWindow m_tailWindow;
    bool m_tailIdleProbe = false;
    GpuPresentTailTiming m_lastPresentTailTiming;
    // Presentation options captured at the most recent recon-texture submit; consumed
    // by paintGL() when it draws that texture (paintGL runs later / can run twice --
    // see grabPresentedFramebufferIfActive -- so the options must outlive the submit
    // call that produced them).
    GpuDisplayViewport::PresentationOptions m_reconPresentationOptions;
    QOpenGLTexture *m_texture;
    static const int kUploadPboRingSize = 3;
    GLuint m_uploadPbos[kUploadPboRingSize] = { 0, 0, 0 };
    GLsizeiptr m_uploadPboBytes[kUploadPboRingSize] = { 0, 0, 0 };
    int m_uploadPboNext = 0;
    QOpenGLTexture *m_gpuReconSourceTexture;
    /* PLAYBACK-STARTUP-WAIT-S1-FIRST-PRESENT-SETUP-1 Row A: the prewarm's warmed RGBA16 output and R16 source, kept
     * registered with the AMaZE CUDA-GL cache while paused. Never drawn or read; the first recon present adopts them
     * as m_texture / m_gpuReconSourceTexture (PlaybackRouteStagedSlotPolicy.h) or frees them. */
    QOpenGLTexture *m_stagedReconOutput = nullptr;
    QOpenGLTexture *m_stagedReconSource = nullptr;
    int m_stagedReconWidth = 0;
    int m_stagedReconHeight = 0;
    /* PLAYBACK-STARTUP-WAIT-S1-FIRST-PRESENT-WARM-OUTPUT-REUSE-1 R2: what the paused warm's AMaZE wrote into
     * m_stagedReconOutput ran on (valid only after that AMaZE succeeded and its input was captured). Moved out by the
     * first recon present that adopts the pair, cleared with the pair. */
    playback_warm_output_reuse::Key m_stagedReconWarmKey;
    QImage m_pendingImage;
    int m_pendingTextureWidth;
    int m_pendingTextureHeight;
    int m_pendingDisplayWidth;
    int m_pendingDisplayHeight;
    bool m_gpuReconSourceTextureCurrent;
    bool m_pendingTextureFromGpuRecon;
    bool m_textureFromGpuRecon;
    bool m_textureUsesPreviewProcessingShader = false;
    bool m_texturePresentationActive;
    bool m_textureDirty;
    int m_glVersionMajor = 0;
    int m_glVersionMinor = 0;
    std::atomic<bool> m_glInitialized{false};
    bool m_isSoftwareRenderer = false;
    bool m_isCoreProfile = false;
    bool m_previewProcessingShaderRefused = false;
    bool m_loggedPreviewProcessingRefusal = false;
    bool m_glComputeRedrawRequested = false;
    std::atomic<bool> m_supportsGl43Compute{false};
    std::atomic<bool> m_gl43ComputeShaderFailed{false};
    GpuGlComputeContext m_glComputeContext;
    GpuGlComputeAmaze m_glComputeAmaze;
    GpuGlComputeRecon m_glComputeRecon;
    bool m_requireHardwareGl = false;
    bool m_programLinkFailed = false;
    bool m_restoreScheduled = false;
    bool m_restoredToCpuView = false;
    bool m_suspendedForZoom = false;
    QPointer<QGraphicsView> m_replacedView;
    QPointer<QWidget> m_containerWidget;
    QPointer<QWidget> m_hostWidget;
    bool m_placedInGrid = false;
    int m_gridRow = 0;
    int m_gridCol = 0;
    int m_gridRowSpan = 1;
    int m_gridColSpan = 1;
    bool m_placedInLayout = false;
    std::vector<uint16_t> m_rgb16UploadScratch;
    quint64 m_pendingPresentationSerial;
    bool m_pendingPresentationSerialValid;
    quint64 m_presentedSerial;
    bool m_presentedSerialValid;
    // HFR-NATIVE-60FPS-FULLRES-1 r30 (adversary A1 on 71104385): the serial last put ON SCREEN -- a paintGL outside an offscreen scope,
    // or the capture's swap after a successful readback; paintPendingForSerialIfActive reads it, never m_presentedSerial
    playback_paint_credit::ComposedPaintSerial m_composedPaint;
    /* Set only for the duration of a synchronous grabPresentedFramebufferIfActive()
     * call: tells paintGL() to glReadPixels into m_captureReadback* right after it
     * finishes drawing, so the readback and the draw it reads back are the same call. */
    bool m_captureReadbackRequested;
    bool m_captureReadbackSucceeded;
    QImage m_captureReadbackImage;
    QString m_captureReadbackError;
    bool m_loggedContext;
    bool m_loggedPaint;
    bool m_loggedPresented;
    bool m_loggedSetImage;
    bool m_loggedSetGpuTexture;
    bool m_lastUploadDirectRgb = false;
    bool m_lastUploadUsedPbo = false;
    bool m_lastUploadPboSupported = false;
    bool m_lastUploadPboEvaluated = false;
    int m_lastUploadTextureFormat = 0;
    QString m_rendererDescription;
    // PLAYBACK-VSYNC-DEFAULT-1: wglGetSwapIntervalEXT, looked up in initializeGL().
    QFunctionPointer m_wglGetSwapIntervalExt = nullptr;

    // LOOK-FULLSCREEN-PARITY-1: the corner label (see setLookLabelIfActive). The image and
    // texture are rebuilt only when the text, the font size (from the framebuffer height) or, since
    // PLAYBACK-INFO-LABEL-CPU-WORDING-1 r1b, the fit width (from the framebuffer width) changes.
    QString m_lookLabelText;
    QString m_lookLabelImageText;
    int m_lookLabelImageFontPx = 0;
    int m_lookLabelImageFitWidth = -1;   // r1b: the framebuffer width the image was fitted to (look_label::fitWidthPixels)
    QImage m_lookLabelImage;
    QOpenGLTexture *m_lookLabelTexture = nullptr;
    bool m_lookLabelTextureDirty = false;
    QString m_lookLabelDrawnText;

    // PLAYER-GL-WINDOW-INPUT-PARITY-1 r2: see lastPaintedPicture(); written only by paintGL().
    PaintedPicture m_lastPaintedPicture;

    // PLAYER-FULLSCREEN-CONTROL-BAR-1: the bar (see setControlBarStateIfActive). The image and texture are rebuilt
    // only as the Presenter says (size or play state: whole bar; timecode string: its cell, into the same texture).
    fullscreen_bar::Presenter m_controlBar;
    QImage m_controlBarImage;
    QOpenGLTexture *m_controlBarTexture = nullptr;

    // Swap telemetry (see resetSwapTelemetry()/swapTelemetrySnapshot()/noteRealSwap()).
    // The session id/active-state live at file scope in the .cpp, not here -- see the
    // resetSwapTelemetry() doc comment above.
    std::array<SwapTelemetryRecord, kSwapTelemetryRingCapacity> m_swapTelemetryRing;
    GpuWindowSwapTelemetryCounters m_swapTelemetryCounters;
    // GPU-WINDOW-FATE-TELEMETRY-FAIL-PATH-1: the pending frame's fate slot. Window state,
    // written only by the fate hooks above (see GpuWindowPresentFateSlot).
    GpuWindowPresentFateSlot m_presentFateSlot;
};

#endif // GPUDISPLAYWINDOW_H
