/*!
 * \file GpuDisplayViewport.h
 * \author Codex
 * \copyright 2026
 * \brief Optional OpenGL-backed viewport for the existing QGraphicsView preview.
 */

#ifndef GPUDISPLAYVIEWPORT_H
#define GPUDISPLAYVIEWPORT_H

#include "GpuDebayer.h"
#include "ZebraThresholds.h"
#include "GpuPreviewProcessing.h"
#include "PlaybackSourceAdvanceTracker.h"
#include "../../src/mlv/llrawproc/llrawproc.h"
#include <QImage>
#include <QOpenGLFunctions>
#include <QOpenGLShaderProgram>
#include <QOpenGLTexture>
#include <QOpenGLWidget>

class QGraphicsPixmapItem;
class QGraphicsView;

class GpuDisplayViewport : public QOpenGLWidget, protected QOpenGLFunctions
{
    Q_OBJECT
public:
    enum SamplingMode
    {
        SamplingNearest = 0,
        SamplingLinear = 1,
        SamplingBicubic = 2
    };

    struct PresentationOptions
    {
        SamplingMode samplingMode;
        bool showZebras;
        float zebraUnderThreshold;
        float zebraOverThreshold;
        GpuPreviewProcessingConfig previewProcessing;
        // Identity of the frame being presented (e.g. RenderFrameThread's requestSerial),
        // forwarded to GpuDisplayWindow so it can record which frame it actually swapped
        // in (see GpuDisplayWindow::grabPresentedFramebufferIfActive's presentedSerial).
        quint64 presentationSerial;

        PresentationOptions()
            : samplingMode(SamplingLinear)
            , showZebras(false)
            , zebraUnderThreshold(preview_zebra::kUnderThresholdNormalized)
            , zebraOverThreshold(preview_zebra::kOverThresholdNormalized)
            , previewProcessing()
            , presentationSerial(0)
        {
        }
    };

    explicit GpuDisplayViewport(QWidget *parent = nullptr);
    ~GpuDisplayViewport() override;

    static bool isRequestedByEnvironment(void);
    static const char *environmentVariableName(void);
    static bool installOn(QGraphicsView *view);
    static bool isInstalledOn(const QGraphicsView *view);
    static bool hasPresentedImage(const QGraphicsView *view);
    static bool hasPresentedGpuReconTexture(const QGraphicsView *view);
    static bool isTexturePresentationActive(const QGraphicsView *view);
    /* PLAYBACK-CPU-VISUAL-CAPTURE-TIMING-1: the presentationSerial of the frame the last paintGL() actually drew
     * (a cheap read, no readback). False when no viewport is installed, the last paint drew no frame, or the
     * route did not supply a serial. */
    static bool paintedSerialFor(const QGraphicsView *view, quint64 *serial);
    /* HFR-NATIVE-60FPS-FULLRES-1 r28 (adversary A1 on e052947c): whether this viewport was handed a frame with
     * presentationSerial >= serial that its paintGL() has not drawn yet (a deferred paint still to come). False when no
     * viewport is installed, serial is 0, or the viewport was never handed that frame. */
    static bool paintPendingForSerial(const QGraphicsView *view, quint64 serial);
    /* EVERY-FRAME-PREP-PENDING-OVERWRITE-1 r2 fix iteration 2: mlv_stage_timing_now() at which the viewport handed \a serial off for
     * paint -- r3 (adversary A2 on 94c04722): where it posts its update for that serial, after the completed-texture hand-off
     * (postPresentedSerialUpdate), never where the options are stored; 0 when it holds another serial, has not posted that serial's
     * update yet, or there is no viewport. GUI-thread only. */
    static double pendingSerialSubmitStageTime(const QGraphicsView *view, quint64 serial);
    static SamplingMode samplingModeFor(const QGraphicsView *view);
    static QString rendererDescriptionFor(const QGraphicsView *view);
    static bool readPresentedBayer16Texture(QGraphicsView *view,
                                            QByteArray *textureBytes,
                                            int *width,
                                            int *height,
                                            QString *reason = nullptr);
    static bool readGpuReconSourceBayer16Texture(QGraphicsView *view,
                                                 QByteArray *textureBytes,
                                                 int *width,
                                                 int *height,
                                                 QString *reason = nullptr);
    static bool presentImage(QGraphicsView *view,
                             QGraphicsPixmapItem *fallbackItem,
                             const QImage &image,
                             const PresentationOptions &options = PresentationOptions(),
                             const QSize &displaySize = QSize());
    static bool presentRgb16(QGraphicsView *view,
                             QGraphicsPixmapItem *fallbackItem,
                             const uint16_t *imageData,
                             int width,
                             int height,
                             const PresentationOptions &options = PresentationOptions(),
                             bool allowGlWindowRouting = false,
                             const QSize &displaySize = QSize());
    static bool presentBayer16(QGraphicsView *view,
                               QGraphicsPixmapItem *fallbackItem,
                               const uint16_t *imageData,
                               int width,
                               int height,
                               const PresentationOptions &options = PresentationOptions());
    static bool presentGpuPlaybackReconTexture(QGraphicsView *view,
                                               QGraphicsPixmapItem *fallbackItem,
                                               const uint16_t *rawInputBayer14,
                                               size_t rawInputBayer14Words,
                                               const llrpGpuPlaybackReconState_t *state,
                                               const PresentationOptions &options,
                                               QString *reason = nullptr,
                                               llrpGpuPlaybackReconTiming_t *timing = nullptr);
    static bool presentGpuPlaybackReconAmazePostWbTexture(QGraphicsView *view,
                                                          QGraphicsPixmapItem *fallbackItem,
                                                          const uint16_t *rawInputBayer14,
                                                          size_t rawInputBayer14Words,
                                                          const llrpGpuPlaybackReconState_t *state,
                                                          int blackLevel,
                                                          const double wbMultipliers[3],
                                                          const PresentationOptions &options,
                                                          QString *reason = nullptr,
                                                          llrpGpuPlaybackReconTiming_t *timing = nullptr,
                                                          QString *handoffMode = nullptr,
                                                          bool validationProbeTexture = false,
                                                          const uint16_t *retainedDeviceBayer16 = nullptr,
                                                          int retainedDeviceWidth = 0,
                                                          int retainedDeviceHeight = 0);
    static bool presentAmazePostWbTexture(QGraphicsView *view,
                                          QGraphicsPixmapItem *fallbackItem,
                                          const float *rawFrame,
                                          int width,
                                          int height,
                                          int blackLevel,
                                          const double wbMultipliers[3],
                                          const PresentationOptions &options,
                                          QString *reason = nullptr,
                                          QString *rendererDescription = nullptr,
                                          GpuAmazeDebayerBackendTiming *timing = nullptr);
    static void clearPresentedImage(QGraphicsView *view,
                                    QGraphicsPixmapItem *fallbackItem = nullptr);
    /* PLAYBACK-GL-PRESENT-SETUP-STALL-1: the viewport's lastPresentSetupTiming() (a default
     * value when none is installed). Read it right after a presentGpuPlaybackRecon* call. */
    static GpuPresentSetupTiming lastPresentSetupTimingFor(const QGraphicsView *view);
    /* Where the last GPU-recon texture-present call's setup block spent its time (reset at
     * the start of every such call). */
    const GpuPresentSetupTiming &lastPresentSetupTiming(void) const { return m_lastPresentSetupTiming; }

protected:
    bool eventFilter(QObject *watched, QEvent *event) override;
    void initializeGL() override;
    void paintGL() override;
    void resizeGL(int w, int h) override;

private:
    friend class GuiSmokeTest; // Exercise display geometry without requiring GL.
    static GpuDisplayViewport *from(QGraphicsView *view);
    static const GpuDisplayViewport *from(const QGraphicsView *view);

    void cleanupGLResources(void);
    void setFallbackItem(QGraphicsPixmapItem *item);
    void setPresentedImage(const QImage &image, const PresentationOptions &options);
    void setPresentedRgb16(const uint16_t *imageData, int width, int height, const PresentationOptions &options);
    void setPresentedBayer16(const uint16_t *imageData, int width, int height, const PresentationOptions &options);
    bool setPresentedGpuPlaybackReconTexture(const uint16_t *rawInputBayer14,
                                             size_t rawInputBayer14Words,
                                             const llrpGpuPlaybackReconState_t *state,
                                             const PresentationOptions &options,
                                             QString *reason,
                                             llrpGpuPlaybackReconTiming_t *timing);
    bool setPresentedGpuPlaybackReconAmazePostWbTexture(const uint16_t *rawInputBayer14,
                                                        size_t rawInputBayer14Words,
                                                        const llrpGpuPlaybackReconState_t *state,
                                                        int blackLevel,
                                                        const double wbMultipliers[3],
                                                        const PresentationOptions &options,
                                                        QString *reason,
                                                        llrpGpuPlaybackReconTiming_t *timing,
                                                        QString *handoffMode,
                                                        bool validationProbeTexture,
                                                        const uint16_t *retainedDeviceBayer16,
                                                        int retainedDeviceWidth,
                                                        int retainedDeviceHeight);
    bool setPresentedAmazePostWbTexture(const float *rawFrame,
                                        int width,
                                        int height,
                                        int blackLevel,
                                        const double wbMultipliers[3],
                                        const PresentationOptions &options,
                                        QString *reason,
                                        QString *rendererDescription,
                                        GpuAmazeDebayerBackendTiming *timing);
    void clearPresentedImage(void);
    void updateTextureIfNeeded(void);
    void updateProcessingTexturesIfNeeded(GpuPresentSetupTiming *setupTiming = nullptr);
    void ensureProgram(void);
    void destroyTexture(void);
    void destroyProcessingTextures(void);
    void applySamplingMode(void);
    void setPresentationOptions(const PresentationOptions &options);
    void postPresentedSerialUpdate(void);   // r3: stamps the hand-off of the stored serial, then posts its update
    QRectF targetRectInViewport(void) const;
    int pendingWidth(void) const;
    int pendingHeight(void) const;
    bool hasPendingFrame(void) const;

    bool m_loggedContext;
    bool m_loggedTexturePath;
    bool m_textureDirty;
    bool m_texturePresentationActive;
    bool m_samplingModeDirty;
    bool m_processingTexturesDirty;
    bool m_pendingTextureIs16Bit;
    bool m_pendingTextureIsBayer16;
    bool m_pendingTextureFromGpuAmaze;
    bool m_pendingTextureFromGpuRecon;
    bool m_textureIs16Bit;
    bool m_textureIsBayer16;
    bool m_gpuReconSourceTextureCurrent;
    bool m_abPrimed;
    QGraphicsView *m_view;
    QGraphicsPixmapItem *m_fallbackItem;
    QImage m_pendingImage;
    QByteArray m_pendingTextureBytes;
    int m_pendingTextureWidth;
    int m_pendingTextureHeight;
    PresentationOptions m_presentationOptions;
    double m_presentationSerialStageTime = 0.0;   // EVERY-FRAME-PREP-PENDING-OVERWRITE-1 r3: when the stored serial's update was posted
    QString m_rendererDescription;
    QOpenGLShaderProgram *m_program;
    QOpenGLTexture *m_texture;
    QOpenGLTexture *m_gpuReconSourceTexture;
    // Shared with GpuDisplayWindow (GpuPreviewProcessing.h) so both routes draw
    // through the identical display shader and LUT upload/bind path.
    GpuPreviewProcessingLutTextureSet m_lutSet;
    GpuPresentSetupTiming m_lastPresentSetupTiming;
    quint64 m_paintedSerial;
    bool m_paintedSerialValid;
    // HFR-NATIVE-60FPS-FULLRES-1 r30 (adversary A1 on 71104385): the serial last painted ON SCREEN (never by an offscreen grab);
    // paintPendingForSerial reads it
    playback_paint_credit::ComposedPaintSerial m_composedPaint;
};

#endif // GPUDISPLAYVIEWPORT_H
