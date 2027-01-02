/*!
 * \file MainWindowGpuPreviewPolicy.h
 * \author Codex
 * \copyright 2026
 * \brief Shared GPU preview policy helpers for MainWindow and GUI tests.
 */

#ifndef MAINWINDOWGPUPREVIEWPOLICY_H
#define MAINWINDOWGPUPREVIEWPOLICY_H

#ifdef QT_WIDGETS_LIB
#include "GpuDisplayViewport.h"
#endif
#include "GpuPlaybackReconScaleEligibilityPolicy.h"
#include "../../src/batch/RawAspectStretchPolicy.h"
#include <QJsonObject>
#include <QSize>
#include <QString>
#include <QStringList>
#include <Qt>
#include <cmath>
#include <cstdint>
#include <limits>

enum class GpuPreviewProcessingBackendRequest
{
    Auto = 0,
    Cpu,
    Gpu
};

enum class GpuBilinearDebayerBackendRequest
{
    Auto = 0,
    Cpu,
    Gpu
};

enum class GpuAmazeDebayerBackendRequest
{
    Auto = 0,
    Cpu,
    Gpu
};

enum class GpuPlaybackPipelineStatus
{
    Cpu = 0,
    GpuPreview,
    GpuReconReadback,
    GpuTextureReadback,
    GpuTextureNoReadback
};

struct MainWindowGpuPreviewPolicyState
{
    bool gpuViewportInstalled = false;
    bool gpuWidgetViewportInstalled = false;
    GpuPreviewProcessingBackendRequest gpuPreviewProcessingBackendRequest =
        GpuPreviewProcessingBackendRequest::Auto;
    bool gpuPreviewProcessingEnvironmentRequested = false;
    bool gpuPreviewProcessingCompatible = false;
    GpuBilinearDebayerBackendRequest gpuBilinearDebayerBackendRequest =
        GpuBilinearDebayerBackendRequest::Auto;
    bool gpuBilinearDebayerEnvironmentRequested = false;
    bool gpuBilinearDebayerCompatible = false;
    GpuAmazeDebayerBackendRequest gpuAmazeDebayerBackendRequest =
        GpuAmazeDebayerBackendRequest::Auto;
    bool gpuAmazeDebayerEnvironmentRequested = false;
    bool gpuAmazeDebayerCompatible = false;
    bool gpuAmazeTexturePresentationEnvironmentRequested = false;
    bool gpuPlaybackReconEnvironmentRequested = false;
    bool gpuPlaybackReconTexturePresentationEnvironmentRequested = false;
    bool gpuPlaybackReconTexturePresentationCompatible = false;
    /* PLAYBACK-SEEK-RENDER-PARITY-1: false when an active stage is one the live
     * display shader does not apply (gpuPreviewProcessingDisplayShaderRefusedStages);
     * the texture-present routes then refuse so the look cannot differ. Defaults
     * to true so states built without a processing object keep their meaning. */
    bool gpuPreviewProcessingDisplayShaderCompatible = true;
    bool histogramEnabled = false;
    bool waveformEnabled = false;
    bool paradeEnabled = false;
    bool vectorScopeEnabled = false;
    bool renderThreadUsing16BitPreview = false;
    bool renderThreadUsingGpuProcessingPreview = false;
    bool renderThreadUsingGpuBilinearDebayer = false;
    bool renderThreadUsingGpuAmazeDebayer = false;
    bool renderThreadUsingGpuAmazeTexturePresentation = false;
    bool renderThreadUsingGpuPlaybackReconTexturePresentation = false;
    int playbackScaleFactorActive = 1;
    bool betterResizerEnabled = false;
    bool zebrasEnabled = false;
    Qt::TransformationMode transformationMode = Qt::FastTransformation;
};

inline bool mainWindowScopeActionConsumesPresentedPixels(
    bool editAreaVisible,
    bool scopeActionChecked)
{
    return editAreaVisible && scopeActionChecked;
}

inline bool mainWindowHasScopeVisualization(
    const MainWindowGpuPreviewPolicyState &state)
{
    return state.histogramEnabled
        || state.waveformEnabled
        || state.paradeEnabled
        || state.vectorScopeEnabled;
}

inline bool mainWindowAllowsGpu16PreviewRender(
    const MainWindowGpuPreviewPolicyState &state)
{
    return state.gpuViewportInstalled && !mainWindowHasScopeVisualization(state);
}

inline bool mainWindowUsesGpu16PreviewPresentation(
    const MainWindowGpuPreviewPolicyState &state)
{
    return mainWindowAllowsGpu16PreviewRender(state)
        && state.renderThreadUsing16BitPreview;
}

// GPU-DEVICE-LOSS-SELF-HEAL-1 r3: a CUDA-suppressed session (a device loss this session, or a safe
// start) takes the plain CPU route. MLVAPP_EXPERIMENTAL_GPU_PROCESSING left GL preview processing on
// after suppression, which presented a third of the CPU route's fps on Bachelor (draw 238 vs 40 ms).
inline bool mainWindowGpuPreviewProcessingRequestedForSession(
    bool environmentRequested,
    bool cudaSuppressed)
{
    return environmentRequested && !cudaSuppressed;
}

inline bool mainWindowAllowsGpuPreviewProcessing(
    const MainWindowGpuPreviewPolicyState &state)
{
    bool gpuPreviewProcessingRequested = false;
    switch (state.gpuPreviewProcessingBackendRequest)
    {
    case GpuPreviewProcessingBackendRequest::Auto:
        gpuPreviewProcessingRequested = state.gpuPreviewProcessingEnvironmentRequested;
        break;
    case GpuPreviewProcessingBackendRequest::Cpu:
        gpuPreviewProcessingRequested = false;
        break;
    case GpuPreviewProcessingBackendRequest::Gpu:
        gpuPreviewProcessingRequested = true;
        break;
    }

    return mainWindowAllowsGpu16PreviewRender(state)
        && gpuPreviewProcessingRequested
        && state.gpuPreviewProcessingCompatible;
}

inline bool mainWindowUsesGpuPreviewProcessing(
    const MainWindowGpuPreviewPolicyState &state)
{
    return mainWindowAllowsGpuPreviewProcessing(state)
        && mainWindowUsesGpu16PreviewPresentation(state)
        && state.renderThreadUsingGpuProcessingPreview;
}

inline bool mainWindowAllowsGpuBilinearDebayer(
    const MainWindowGpuPreviewPolicyState &state)
{
    bool gpuBilinearDebayerRequested = false;
    switch (state.gpuBilinearDebayerBackendRequest)
    {
    case GpuBilinearDebayerBackendRequest::Auto:
        gpuBilinearDebayerRequested = state.gpuBilinearDebayerEnvironmentRequested;
        break;
    case GpuBilinearDebayerBackendRequest::Cpu:
        gpuBilinearDebayerRequested = false;
        break;
    case GpuBilinearDebayerBackendRequest::Gpu:
        gpuBilinearDebayerRequested = true;
        break;
    }

    return mainWindowAllowsGpuPreviewProcessing(state)
        && gpuBilinearDebayerRequested
        && state.gpuBilinearDebayerCompatible;
}

inline bool mainWindowUsesGpuBilinearDebayer(
    const MainWindowGpuPreviewPolicyState &state)
{
    return mainWindowUsesGpuPreviewProcessing(state)
        && mainWindowAllowsGpuBilinearDebayer(state)
        && state.renderThreadUsingGpuBilinearDebayer;
}

inline bool mainWindowAllowsGpuAmazeDebayer(
    const MainWindowGpuPreviewPolicyState &state)
{
    bool gpuAmazeDebayerRequested = false;
    switch (state.gpuAmazeDebayerBackendRequest)
    {
    case GpuAmazeDebayerBackendRequest::Auto:
        gpuAmazeDebayerRequested = state.gpuAmazeDebayerEnvironmentRequested;
        break;
    case GpuAmazeDebayerBackendRequest::Cpu:
        gpuAmazeDebayerRequested = false;
        break;
    case GpuAmazeDebayerBackendRequest::Gpu:
        gpuAmazeDebayerRequested = true;
        break;
    }

    return mainWindowAllowsGpuPreviewProcessing(state)
        && gpuAmazeDebayerRequested
        && state.gpuAmazeDebayerCompatible;
}

inline bool mainWindowUsesGpuAmazeDebayer(
    const MainWindowGpuPreviewPolicyState &state)
{
    return mainWindowUsesGpuPreviewProcessing(state)
        && mainWindowAllowsGpuAmazeDebayer(state)
        && state.renderThreadUsingGpuAmazeDebayer;
}

inline bool mainWindowAllowsGpuAmazeTexturePresentation(
    const MainWindowGpuPreviewPolicyState &state)
{
    // Both GpuDisplayWindow (presentAmazePostWbTextureIfActive) and GpuDisplayViewport
    // (presentAmazePostWbTexture) support standalone GPU AMaZE zero-readback texture
    // presentation through the shared preview-processing display shader.
    return mainWindowUsesGpuAmazeDebayer(state)
        && state.gpuAmazeTexturePresentationEnvironmentRequested
        && state.gpuViewportInstalled
        && state.gpuPreviewProcessingDisplayShaderCompatible;
}

inline bool mainWindowUsesGpuAmazeTexturePresentation(
    const MainWindowGpuPreviewPolicyState &state)
{
    return mainWindowAllowsGpuAmazeTexturePresentation(state)
        && state.renderThreadUsingGpuAmazeTexturePresentation;
}

inline bool mainWindowShouldDefaultPlaybackDebayerToAmaze(
    bool gpuAmazeDebayerEnvironmentRequested,
    bool cudaSuppressed,
    GpuAmazeDebayerBackendRequest backendRequest)
{
    if (backendRequest == GpuAmazeDebayerBackendRequest::Cpu)
    {
        return false;
    }
    if (backendRequest == GpuAmazeDebayerBackendRequest::Gpu)
    {
        return !cudaSuppressed;
    }
    return gpuAmazeDebayerEnvironmentRequested && !cudaSuppressed;
}

inline const char *mainWindowDefaultPlaybackDebayerLabel(
    bool cachingEnabled,
    bool gpuAmazeDebayerEnvironmentRequested,
    bool cudaSuppressed,
    GpuAmazeDebayerBackendRequest backendRequest = GpuAmazeDebayerBackendRequest::Auto)
{
    if (cachingEnabled)
    {
        return "amaze-cached";
    }
    return mainWindowShouldDefaultPlaybackDebayerToAmaze(
               gpuAmazeDebayerEnvironmentRequested,
               cudaSuppressed,
               backendRequest)
        ? "amaze"
        : "bilinear";
}

inline bool mainWindowAllowsGpuPlaybackReconTexturePresentation(
    const MainWindowGpuPreviewPolicyState &state)
{
    return mainWindowAllowsGpu16PreviewRender(state)
        && state.gpuPlaybackReconEnvironmentRequested
        && state.gpuPlaybackReconTexturePresentationEnvironmentRequested
        && state.gpuPlaybackReconTexturePresentationCompatible
        && state.gpuPreviewProcessingDisplayShaderCompatible;
}

inline bool mainWindowUsesGpuPlaybackReconTexturePresentation(
    const MainWindowGpuPreviewPolicyState &state)
{
    return mainWindowAllowsGpuPlaybackReconTexturePresentation(state)
        && state.renderThreadUsingGpuPlaybackReconTexturePresentation;
}

// CUDA-S4-TEXTURE-ROUTE-CLAMP-1: the GPU recon texture-present route is only
// wired for playbackScaleFactor == 1. Rather than gate every '== 1' call site
// individually, the effective playback scale request is clamped to 1 at its
// policy source whenever that route would otherwise be armed. requestedScale
// is returned unchanged for every scale when the route is not eligible at
// scale 1, and for scale 1 itself (a no-op clamp).
inline int mainWindowClampPlaybackScaleForGpuTextureRoute(
    int requestedScale,
    bool gpuPlaybackReconTextureRouteEligibleAtScaleOne)
{
    if (requestedScale != 1 && gpuPlaybackReconTextureRouteEligibleAtScaleOne)
    {
        return 1;
    }
    return requestedScale;
}

// PLAYBACK-CUDA-HONOUR-SCALE-1: the texture route now honours x2/x4 by
// reconstructing a reduced Bayer on the GPU, but only for a play session whose
// scale was latched as honourable (reducedReconHonourable: the GPU reduced-recon
// plan admitted it when the session began). Everything else keeps the clamp
// above: x8, paused/scrubbed frames, and any refused session.
inline int mainWindowGpuTextureRouteEffectivePlaybackScale(
    int requestedScale,
    bool gpuPlaybackReconTextureRouteEligibleAtScaleOne,
    bool playbackActive,
    bool reducedReconHonourable)
{
    if (gpuPlaybackReconTextureRouteEligibleAtScaleOne
        && playbackActive
        && reducedReconHonourable
        && (requestedScale == 2 || requestedScale == 4))
    {
        return requestedScale;
    }
    return mainWindowClampPlaybackScaleForGpuTextureRoute(
        requestedScale, gpuPlaybackReconTextureRouteEligibleAtScaleOne);
}

// PLAYBACK-CUDA-HONOUR-SCALE-1: replaces the policy builders' 'scale == 1'
// texture-route gates. honouredSessionScale is the latched session scale (1 when
// the session was clamped).
inline bool mainWindowGpuTextureRouteAdmitsPlaybackScale(
    int playbackScale,
    int honouredSessionScale)
{
    return playbackScale == 1
        || ((playbackScale == 2 || playbackScale == 4)
            && playbackScale == honouredSessionScale);
}

// CUDA-S4-TEXTURE-ROUTE-CLAMP-1 round 2: pure decision table backing
// MainWindow::gpuPlaybackReconTextureRouteEligibleAtScaleOne(), pulled out so it
// can be unit-tested without a live MainWindow/processing library. libraryReady
// must gate everything else -- before initLib() has run, m_pProcessingObject
// (gpuPreviewProcessingSupported's input) has no default member initializer, so
// evaluating any of the other inputs first would be an indeterminate-pointer
// read, not a null one.
inline bool mainWindowGpuPlaybackReconTextureRouteEligibleAtScaleOne(
    bool libraryReady,
    bool gpuPreviewSurfaceActive,
    bool hasScopeVisualization,
    bool reconRequestedByEnvironment,
    bool texturePresentRequestedByEnvironment,
    bool gpuPreviewProcessingSupported,
    bool backendRequestIsCpu,
    bool requestedPhase3ModeIsDecodeReconProcess,
    bool cachingChecked)
{
    if (!libraryReady) return false;
    if (!gpuPreviewSurfaceActive) return false;
    if (hasScopeVisualization) return false;
    if (!reconRequestedByEnvironment) return false;
    if (!texturePresentRequestedByEnvironment) return false;
    if (!gpuPreviewProcessingSupported) return false;
    if (backendRequestIsCpu) return false;
    if (!requestedPhase3ModeIsDecodeReconProcess) return false;
    if (cachingChecked) return false;
    return true;
}

inline bool mainWindowCudaPlaybackAutoEnablesDecodeReconProcess(
    int playbackQualityModeInt,
    bool reconRequestedByEnvironment)
{
    if (!reconRequestedByEnvironment) return false;
    // PlaybackQualityMode::Fast == 0, HighQuality == 1, Auto == 2:
    // all user-facing modes auto-arm DecodeReconProcess when CUDA recon is active
    // so none of them ever fall back to slow GPU RB readback.
    return playbackQualityModeInt >= 0 && playbackQualityModeInt <= 2;
}

inline bool mainWindowUsesGpuImagePresentation(
    const MainWindowGpuPreviewPolicyState &state)
{
    return state.gpuViewportInstalled
        && !mainWindowUsesGpu16PreviewPresentation(state);
}

inline GpuPlaybackPipelineStatus mainWindowGpuPlaybackPipelineStatus(
    const MainWindowGpuPreviewPolicyState &state,
    bool gpuPlaybackReconUsed,
    bool gpuPlaybackReconTexturePresentActive,
    bool gpuPlaybackReconTexturePresentNoReadbackActive,
    bool gpuAmazeTexturePresentActive = false)
{
    if (gpuPlaybackReconTexturePresentActive)
    {
        return gpuPlaybackReconTexturePresentNoReadbackActive
            ? GpuPlaybackPipelineStatus::GpuTextureNoReadback
            : GpuPlaybackPipelineStatus::GpuTextureReadback;
    }
    if (gpuAmazeTexturePresentActive)
    {
        return GpuPlaybackPipelineStatus::GpuTextureNoReadback;
    }
    if (gpuPlaybackReconUsed)
    {
        return GpuPlaybackPipelineStatus::GpuReconReadback;
    }
    if (mainWindowUsesGpuPreviewProcessing(state)
     || mainWindowUsesGpuBilinearDebayer(state)
     || mainWindowUsesGpuAmazeDebayer(state))
    {
        return GpuPlaybackPipelineStatus::GpuPreview;
    }
    return GpuPlaybackPipelineStatus::Cpu;
}

inline const char *mainWindowGpuPlaybackPipelineStatusToken(
    GpuPlaybackPipelineStatus status)
{
    switch (status)
    {
    case GpuPlaybackPipelineStatus::Cpu:
        return "cpu";
    case GpuPlaybackPipelineStatus::GpuPreview:
        return "gpu_preview";
    case GpuPlaybackPipelineStatus::GpuReconReadback:
        return "gpu_recon_readback";
    case GpuPlaybackPipelineStatus::GpuTextureReadback:
        return "gpu_texture_readback";
    case GpuPlaybackPipelineStatus::GpuTextureNoReadback:
        return "gpu_texture_no_readback";
    }
    return "cpu";
}

inline const char *mainWindowGpuPlaybackPipelineStatusLabel(
    GpuPlaybackPipelineStatus status)
{
    switch (status)
    {
    case GpuPlaybackPipelineStatus::Cpu:
        return "CPU";
    case GpuPlaybackPipelineStatus::GpuPreview:
        return "GPU Preview";
    case GpuPlaybackPipelineStatus::GpuReconReadback:
        return "GPU RB";
    case GpuPlaybackPipelineStatus::GpuTextureReadback:
        return "GPU Tex RB";
    case GpuPlaybackPipelineStatus::GpuTextureNoReadback:
        return "GPU Tex NR";
    }
    return "CPU";
}

inline const char *mainWindowGpuPlaybackPipelineStatusBadgeLabel(
    GpuPlaybackPipelineStatus status,
    const MainWindowGpuPreviewPolicyState &state,
    bool limitedByVisibleScopes)
{
    if (limitedByVisibleScopes && mainWindowHasScopeVisualization(state))
    {
        if (status == GpuPlaybackPipelineStatus::Cpu)
        {
            return "CPU - scopes active";
        }
        if (status == GpuPlaybackPipelineStatus::GpuReconReadback)
        {
            return "GPU RB - scopes active";
        }
    }
    return mainWindowGpuPlaybackPipelineStatusLabel(status);
}

inline const char *mainWindowScopePerformanceHintText()
{
    return "Visible scopes disable zero-readback GPU texture playback. "
           "Hide the edit area with E or enable Playback -> Auto-hide Edit Panel During Playback "
           "for full-speed playback.";
}

inline QString mainWindowFormatGpuFallbackEffectsReason(
    const QStringList &refusedStages,
    const QStringList &extraUnsupportedReasons = QStringList())
{
    QStringList formatted;
    auto appendUnique = [&formatted](const QString &label)
    {
        if (!label.isEmpty() && !formatted.contains(label))
        {
            formatted << label;
        }
    };

    for (int index = 0; index < refusedStages.size(); ++index)
    {
        const QString stage = refusedStages.at(index).trimmed();
        if (stage.isEmpty())
        {
            continue;
        }
        if (stage == QStringLiteral("vignette"))
        {
            appendUnique(QStringLiteral("Vignette"));
        }
        else if (stage == QStringLiteral("highlight_reconstruction"))
        {
            appendUnique(QStringLiteral("Highlight Reconstruction"));
        }
        else if (stage == QStringLiteral("gradient"))
        {
            appendUnique(QStringLiteral("Gradient"));
        }
        else if (stage == QStringLiteral("lut"))
        {
            appendUnique(QStringLiteral("LUT"));
        }
        else if (stage == QStringLiteral("chroma_separation"))
        {
            appendUnique(QStringLiteral("Chroma Separation"));
        }
        else if (stage == QStringLiteral("sharpen"))
        {
            appendUnique(QStringLiteral("Sharpen"));
        }
        else if (stage == QStringLiteral("median_denoise"))
        {
            appendUnique(QStringLiteral("Median Denoiser"));
        }
        else if (stage == QStringLiteral("filter"))
        {
            appendUnique(QStringLiteral("Filter"));
        }
        else if (stage == QStringLiteral("median_denoise_window"))
        {
            appendUnique(QStringLiteral("Median Denoiser (>5)"));
        }
        else if (stage == QStringLiteral("rbf_denoise"))
        {
            appendUnique(QStringLiteral("RBF Denoiser"));
        }
        else if (stage == QStringLiteral("grain"))
        {
            appendUnique(QStringLiteral("Grain"));
        }
        else if (stage == QStringLiteral("ca_correction"))
        {
            appendUnique(QStringLiteral("CA Correction"));
        }
        else if (stage == QStringLiteral("sharpen_edge_mask"))
        {
            appendUnique(QStringLiteral("Sharpen Edge Mask"));
        }
        else if (stage == QStringLiteral("sharpen_with_chroma_separation"))
        {
            appendUnique(QStringLiteral("Sharpen + Chroma Separation"));
        }
        else if (stage == QStringLiteral("clarity"))
        {
            appendUnique(QStringLiteral("Clarity"));
        }
        else if (stage == QStringLiteral("transform"))
        {
            appendUnique(QStringLiteral("Transform (Upside Down)"));
        }
        else
        {
            QString readable = stage;
            readable.replace(QLatin1Char('_'), QLatin1Char(' '));
            appendUnique(readable);
        }
    }

    for (int index = 0; index < extraUnsupportedReasons.size(); ++index)
    {
        const QString trimmedExtra = extraUnsupportedReasons.at(index).trimmed();
        if (!trimmedExtra.isEmpty())
        {
            appendUnique(trimmedExtra);
        }
    }

    return formatted.join(QStringLiteral(", "));
}

inline QString mainWindowFormatDisplayShaderRefusedStagesReason(
    const QStringList &refusedStages)
{
    return mainWindowFormatGpuFallbackEffectsReason(refusedStages);
}

template <typename ProcessingObjectT>
inline QStringList mainWindowCollectExtraGpuProcessingFallbackReasons(
    const ProcessingObjectT *processing)
{
    QStringList extraReasons;
    if (!processing)
    {
        return extraReasons;
    }
    if (processing->gradient_enable && processing->gradient_mask == nullptr)
    {
        extraReasons << QStringLiteral("gradient mask unavailable");
    }
    if (processing->lut_on
        && (!processing->lut
            || !processing->lut->cube
            || processing->lut->dimension <= 1))
    {
        extraReasons << QStringLiteral("LUT enabled but cube unavailable");
    }
    if (processing->cs_zone.use_cs
        && processing->cs_zone.chroma_blur_radius > 127)
    {
        extraReasons << QStringLiteral("chroma blur radius exceeds 127");
    }
    if (processing->vignette_strength != 0
        && processing->vignette_mask == nullptr)
    {
        extraReasons << QStringLiteral("vignette mask unavailable");
    }
    return extraReasons;
}

// CPU-AUTO-SCALE-RECOVERY-ON-MASTER-1 r5: what the stage telemetry of a presented
// frame says about CUDA.
struct MainWindowCudaReconOfFrame
{
    bool playbackRecon = false; // sets the latch of the session, by the rule of master
    bool anyRecon = false;      // CUDA made the reconstruction, by whatever route
};

inline MainWindowCudaReconOfFrame mainWindowCudaReconOfPresentedFrame(const QJsonObject &telemetry)
{
    // The texture route also presents a Bayer that OpenGL compute or the CPU rebuilt. Only
    // the name of the source says CUDA, with "gpu_window_" before it in the separate window.
    // A "_fallback" source took the Bayer from host memory: who rebuilt that, the other two
    // keys say.
    const QString textureSource =
        telemetry.value(QStringLiteral("gpu_playback_recon_texture_present_source")).toString();
    const bool textureShown =
        telemetry.value(QStringLiteral("gpu_playback_recon_texture_present_active")).toBool();
    const bool cudaTexture = textureShown
        && textureSource.contains(QStringLiteral("cuda_"))
        && !textureSource.endsWith(QStringLiteral("_fallback"));
    MainWindowCudaReconOfFrame frame;
    // r14: any texture, also one that the CPU rebuilt. The start scale of the next Play comes
    // from this latch, and the owner of the scale does not read it.
    frame.playbackRecon =
        telemetry.value(QStringLiteral("gpu_playback_recon_used")).toBool() || textureShown;
    // The count of real runs answers for every route and for a cached frame. The flag above
    // is of the last run of the thread and stays set over frames that the CPU rebuilt, so it
    // says nothing here.
    // r13: the saved Bayer of the recon worker can be on the screen while the draw rebuilt a
    // picture of its own. Then the answer is that of the saved one.
    const bool savedBayerShown =
        telemetry.value(QStringLiteral("saved_bayer_presented")).toBool();
    frame.anyRecon = cudaTexture
        || telemetry.value(savedBayerShown ? QStringLiteral("saved_bayer_rebuilt_by_cuda")
                                           : QStringLiteral("picture_rebuilt_by_cuda")).toBool();
    return frame;
}

// r8: the time that the recon worker tells the CPU auto-scale controller. A smaller size that
// was asked for and refused tells 0, because there a coarser scale makes nothing cheaper. At
// x1 the time counts: an interval above 500 ms can pass for a pause, so it alone can hide a
// slow worker.
inline double mainWindowReconWorkerMsForCpuAutoScale(
    int requestedScale, int renderedScale, double elapsedMs)
{
    return requestedScale > 1 && renderedScale <= 1 ? 0.0 : elapsedMs;
}

// r13: the part of the window time of a frame in which nothing worked on it: from the hand-off
// until the prepare worker takes the frame, and from its result until the window takes that. The
// "_queue_ms" values beside these two also hold work, the copy before the hand-off for one. A
// value that is missing or negative takes nothing off.
inline double mainWindowCpuAutoScaleWaitMs(const QJsonObject &telemetry)
{
    const double workerWaitMs =
        telemetry.value(QStringLiteral("playback_prep_worker_wait_ms")).toDouble();
    const double resultWaitMs =
        telemetry.value(QStringLiteral("playback_prep_result_wait_ms")).toDouble();
    return qMax(0.0, workerWaitMs) + qMax(0.0, resultWaitMs);
}

// r7: what a presented frame is to the CPU auto-scale controller.
struct MainWindowCpuAutoScaleSample
{
    double workMs = 0.0;            // 0: no sample, the scale stays
    double presentIntervalMs = 0.0; // 0: not known
    double lastPresentTime = 0.0;   // seconds, for the next frame; 0: its interval is not known
};

// A frame that CUDA rebuilt says nothing about the CPU, also when the device was lost before
// the frame was presented or when it came from a cache. Nor does an interval that starts or
// ends at such a frame. The recon worker runs beside the render thread, so the slower side is
// the work. A wait of the frame in the window is no work; when it makes the picture late, the
// interval says so.
inline MainWindowCpuAutoScaleSample mainWindowCpuAutoScaleSample(
    const QJsonObject &telemetry, double windowMs, double handOffTime, double lastPresentTime)
{
    MainWindowCpuAutoScaleSample sample;
    if (mainWindowCudaReconOfPresentedFrame(telemetry).anyRecon)
    {
        return sample;
    }
    const double renderMs =
        telemetry.value(QStringLiteral("render_thread_work_ms")).toDouble()
        + qMax(0.0, windowMs - mainWindowCpuAutoScaleWaitMs(telemetry));
    // r14: the saved Bayer of the worker has a time of its own. The draw takes the other one out
    // when it made a picture beside it.
    const bool savedBayerShown =
        telemetry.value(QStringLiteral("saved_bayer_presented")).toBool();
    const double workerMs =
        telemetry.value(savedBayerShown ? QStringLiteral("saved_bayer_recon_worker_ms")
                                        : QStringLiteral("cpu_dualiso_recon_worker_ms")).toDouble();
    sample.workMs = qMax(0.0, qMax(renderMs, workerMs));
    if (lastPresentTime > 0.0 && handOffTime >= lastPresentTime)
    {
        sample.presentIntervalMs = (handOffTime - lastPresentTime) * 1000.0;
    }
    sample.lastPresentTime = handOffTime;
    return sample;
}

inline bool mainWindowCudaPlaybackReconBackendUsable(
    bool cudaSuppressed,
    bool sessionDeviceLost,
    bool backendDecisionManaged,
    bool backendDecisionEffectiveCuda,
    bool backendProbeCudaUsable,
    bool observedCudaPlaybackReconInSession,
    bool openGlComputePlaybackActive = false)
{
    if (cudaSuppressed || sessionDeviceLost)
    {
        return false;
    }
    if (openGlComputePlaybackActive)
    {
        return true;
    }
    if (backendDecisionManaged)
    {
        return backendDecisionEffectiveCuda && backendProbeCudaUsable;
    }
    // Unmanaged start (CLI/env GPU flags): rely on lock-free observed CUDA
    // playback recon presentation in this session rather than env flags alone
    // or a blocking backend mutex query on the GUI thread.
    return observedCudaPlaybackReconInSession;
}

enum class R16AmazeTextureAdmissionState
{
    Unknown = 0,
    Admitted,
    Refused
};

struct MainWindowR16AdmissionSeedState
{
    R16AmazeTextureAdmissionState admission = R16AmazeTextureAdmissionState::Unknown;
    bool seedPending = false;
    bool observedCudaRecon = false;
};

struct MainWindowR16AdmissionSeedInputs
{
    bool libraryReady = false;
    bool fileLoaded = false;
    bool playbackActive = false;
    bool automationSession = false;
    bool cudaSuppressed = false;
    bool sessionDeviceLost = false;
    bool reconWedged = false;
    bool backendDecisionManaged = false;
    bool backendDecisionEffectiveCuda = false;
    bool backendProbeCudaUsable = false;
    bool gpuPreviewSurfaceActive = false;
    bool reconRequestedByEnvironment = false;
    bool texturePresentRequestedByEnvironment = false;
    bool openGlComputePlaybackActive = false;
};

inline bool mainWindowCanSeedR16AmazeTextureAdmission(
    const MainWindowR16AdmissionSeedState &state,
    const MainWindowR16AdmissionSeedInputs &in)
{
    if (state.admission != R16AmazeTextureAdmissionState::Unknown)
    {
        return false;
    }
    if (!in.libraryReady
        || !in.fileLoaded
        || in.playbackActive
        || in.automationSession
        || in.cudaSuppressed
        || in.sessionDeviceLost
        || in.reconWedged
        || !in.gpuPreviewSurfaceActive
        || !in.reconRequestedByEnvironment
        || !in.texturePresentRequestedByEnvironment)
    {
        return false;
    }
    if (in.openGlComputePlaybackActive)
    {
        return true;
    }
    if (in.backendDecisionManaged)
    {
        return in.backendDecisionEffectiveCuda && in.backendProbeCudaUsable;
    }
    // Unmanaged launch: allowed to seed even before observedCudaRecon is true.
    return true;
}

inline bool mainWindowScheduleR16AmazeTextureAdmissionSeed(
    MainWindowR16AdmissionSeedState &state,
    const MainWindowR16AdmissionSeedInputs &in)
{
    if (state.seedPending || !mainWindowCanSeedR16AmazeTextureAdmission(state, in))
    {
        return false;
    }
    state.seedPending = true;
    return true;
}

// Runs when the queued GUI-thread seed trigger fires: returns true to launch the
// MainWindow-owned QThread probe worker (keeping seedPending = true until completion),
// or false if preconditions changed (e.g. Play started before callback ran),
// clearing seedPending so the next pause retries cleanly.
inline bool mainWindowBeginR16AmazeTextureAdmissionSeedWorker(
    MainWindowR16AdmissionSeedState &state,
    const MainWindowR16AdmissionSeedInputs &in)
{
    if (!mainWindowCanSeedR16AmazeTextureAdmission(state, in))
    {
        state.seedPending = false;
        return false;
    }
    state.seedPending = true;
    return true;
}

inline void mainWindowCompleteR16AmazeTextureAdmissionSeed(
    MainWindowR16AdmissionSeedState &state,
    bool r16TextureBackendAdmitted)
{
    state.seedPending = false;
    // Never infer observedCudaRecon from recon DLL presence or the R16 AMaZE
    // texture probe on unmanaged launches: observedCudaRecon is set ONLY when
    // a CUDA playback recon frame genuinely presents in this session.
    if (state.admission == R16AmazeTextureAdmissionState::Unknown)
    {
        state.admission = r16TextureBackendAdmitted
            ? R16AmazeTextureAdmissionState::Admitted
            : R16AmazeTextureAdmissionState::Refused;
    }
}

// Records R16 AMaZE texture admission from a presented frame ONLY when that
// frame actually ran the R16 backend probe at queue time. A frame queued while
// the background seed probe was still pending records probeRanForRequest=false
// (with admittedForRequest=false) and must never overwrite a completed Admitted
// seed with Refused when it later presents.
inline void mainWindowRecordPresentedR16AmazeTextureAdmission(
    MainWindowR16AdmissionSeedState &state,
    bool texturePresentRequested,
    bool probeRanForRequest,
    bool admittedForRequest)
{
    if (!texturePresentRequested || !probeRanForRequest)
    {
        return;
    }
    state.admission = admittedForRequest
        ? R16AmazeTextureAdmissionState::Admitted
        : R16AmazeTextureAdmissionState::Refused;
}

// Counterfactual scale eligibility for slowdown attribution: computes the
// playback scale and honoured session scale that
// MainWindow::effectivePlaybackScaleFactorForRequest() WOULD produce once
// visible scopes and CPU-only effects are removed (without mutating live
// session latch state or calling into the recon backend mutex from a const
// GUI-thread query), and checks whether
// mainWindowGpuTextureRouteAdmitsPlaybackScale() admits that scale.
// When unlatched at x2/x4, both outcomes (honouring reduced-recon OR clamping
// to x1) admit the texture route, so no recon-plan query is needed.
inline bool mainWindowGpuTextureRouteWouldAdmitScaleWithoutBlockers(
    int policyRequestedScale,
    bool routeEligibleAtScaleOneWithoutScopesOrEffects,
    bool playbackActive,
    bool reducedReconSessionLatched,
    int reducedReconLatchedSessionScale)
{
    if (policyRequestedScale != 1
        && policyRequestedScale != 2
        && policyRequestedScale != 4
        && policyRequestedScale != 8)
    {
        return false;
    }
    const int counterfactualHonouredScale =
        (routeEligibleAtScaleOneWithoutScopesOrEffects
         && playbackActive
         && reducedReconSessionLatched
         && (reducedReconLatchedSessionScale == 2 || reducedReconLatchedSessionScale == 4))
            ? reducedReconLatchedSessionScale
            : 1;
    const bool counterfactualHonoured = counterfactualHonouredScale > 1;
    const int counterfactualEffectiveScale =
        mainWindowGpuTextureRouteEffectivePlaybackScale(
            counterfactualHonoured ? counterfactualHonouredScale : policyRequestedScale,
            routeEligibleAtScaleOneWithoutScopesOrEffects,
            playbackActive,
            counterfactualHonoured);
    return mainWindowGpuTextureRouteAdmitsPlaybackScale(
        counterfactualEffectiveScale, counterfactualHonouredScale);
}

// Exact clip-level raw-correction gate for zero-readback GPU texture playback,
// mirroring llrawproc.c:
//   1. llrpHQDualIso(video): dual_iso == 1 && diso_validity != 0 && fix_raw != 0.
//   2. llrawproc_gpu_playback_recon_state_matches_validated_config (llrawproc.c:772-787):
//      - effective interp_method == 1 (DISOI_MEAN23)
//      - diso_alias_map == 0 or 1
//      - diso_frblending == 1 (Fullres Blending ON)
//      - chroma_smooth == 0 or 1 (CS_OFF or CS_2x2; CS_3x3 / CS_5x5 rejected)
//   3. Post-recon focus-pixel / bad-pixel interpolation retraction (llrawproc.c:7213-7217, 7668-7672):
//      - retracts when focus_pixels != 0 && fpm_status == 2, when bad_pixels == 2 (Force
//        search, which resets bpm_status back to 1 after correcting), or when
//        bad_pixels != 0 && bpm_status == 2; default bad_pixels=1 (Auto) with 0 bad pixels
//        found (bpm_status == 3) does NOT falsely suppress valid clips.
//   (vertical_stripes and pattern_noise are skipped on Dual ISO; dark_frame is pre-recon.)
inline bool mainWindowClipRawCorrectionsAllowGpuTextureNoReadback(
    bool hqDualIsoActive,
    int dualIsoInterpolationMethod,
    bool dualIsoPlaybackForceMean23,
    bool dualIsoPlaybackMean23OverrideDisabledByEnv,
    int dualIsoAliasMapMode,
    int dualIsoFullResBlendingMode,
    int chromaSmoothMode,
    int focusPixelMode,
    bool focusPixelMapReady,
    int badPixelMode,
    bool badPixelMapReady)
{
    if (!hqDualIsoActive)
    {
        return false;
    }
    const bool effectiveMean23 =
        (dualIsoInterpolationMethod == 1)
        || (dualIsoPlaybackForceMean23 && !dualIsoPlaybackMean23OverrideDisabledByEnv);
    if (!effectiveMean23)
    {
        return false;
    }
    if (dualIsoAliasMapMode != 0 && dualIsoAliasMapMode != 1)
    {
        return false;
    }
    if (dualIsoFullResBlendingMode != 1)
    {
        return false;
    }
    if (chromaSmoothMode != 0 && chromaSmoothMode != 1)
    {
        return false;
    }
    if (focusPixelMode != 0 && focusPixelMapReady)
    {
        return false;
    }
    if (badPixelMode == 2 || (badPixelMode != 0 && badPixelMapReady))
    {
        return false;
    }
    return true;
}

// Resolves the confirmed reduced-scale playback factor for the MLVAPP_GPU_EXPORT
// full-res prepare-only gate: under MLVAPP_GPU_EXPORT=1, an unlatched x2/x4
// request cannot know lock-free whether the reduced planner will honour x2/x4
// (llrawproc.c:8019) or reject it to full-res x1 (llrawproc.c:7222, e.g. when
// MLVAPP_DISABLE_GPU_DUALISO_PREVIEW_SCALE_RECON=1). Fail closed to 1 unless
// the play session has ALREADY confirmed and latched x2/x4.
inline int mainWindowConfirmedReducedGpuTextureScaleForExportGate(
    bool playbackActive,
    bool reducedReconSessionLatched,
    int reducedReconLatchedSessionScale)
{
    if (playbackActive
        && reducedReconSessionLatched
        && (reducedReconLatchedSessionScale == 2 || reducedReconLatchedSessionScale == 4))
    {
        return reducedReconLatchedSessionScale;
    }
    return 1;
}

// True ONLY when confirmed R16 AMaZE texture presentation is admitted AND
// prepare-only zero-readback reconstruction is not disabled by env flags:
// - MLVAPP_GPU_PLAYBACK_RECON_VALIDATE_OUTPUT disables prepare-only on ALL scales
//   (RenderFrameThread.cpp:2653 / llrawproc.c:7221).
// - MLVAPP_GPU_EXPORT disables prepare-only ONLY on the full-res (scale <= 1) path
//   (llrawproc.c:7222); reduced x2/x4 CUDA recon (llrawproc.c:8019) is unaffected.
inline bool mainWindowGpuTextureNoReadbackPresenterAvailable(
    R16AmazeTextureAdmissionState r16AmazeTextureAdmission,
    bool outputValidationEnabled,
    bool gpuExportEnvEnabled,
    int counterfactualPlaybackScale = 1)
{
    const bool gpuExportBlocksFullResPrepareOnly =
        gpuExportEnvEnabled && (counterfactualPlaybackScale <= 1);
    return r16AmazeTextureAdmission == R16AmazeTextureAdmissionState::Admitted
        && !outputValidationEnabled
        && !gpuExportBlocksFullResPrepareOnly;
}

inline bool mainWindowGpuTextureNoReadbackEligibleForSlowdown(
    bool cudaReconBackendUsable,
    R16AmazeTextureAdmissionState r16AmazeTextureAdmission,
    bool outputValidationEnabled,
    bool gpuExportEnvEnabled,
    int counterfactualPlaybackScale,
    bool clipGpuTextureRouteEligible,
    bool routeEligibleAtScaleOneWithoutScopesOrEffects,
    bool counterfactualScaleAdmitted)
{
    return cudaReconBackendUsable
        && mainWindowGpuTextureNoReadbackPresenterAvailable(
               r16AmazeTextureAdmission,
               outputValidationEnabled,
               gpuExportEnvEnabled,
               counterfactualPlaybackScale)
        && clipGpuTextureRouteEligible
        && routeEligibleAtScaleOneWithoutScopesOrEffects
        && counterfactualScaleAdmitted;
}

inline bool mainWindowPresentedFrameBelongsToCurrentPlayRun(
    bool lastPresentedRequestContextValid,
    bool presentedFramePlaybackActive,
    uint64_t presentedPresentationGeneration,
    uint64_t currentPresentationGeneration,
    uint64_t presentedRequestSerial,
    uint64_t playRunRequestSerialFloor)
{
    return lastPresentedRequestContextValid
        && presentedFramePlaybackActive
        && presentedPresentationGeneration != 0
        && presentedPresentationGeneration == currentPresentationGeneration
        && presentedRequestSerial >= playRunRequestSerialFloor;
}

struct MainWindowGpuPlaybackSlowdownInfo
{
    bool showSlowSign = false;
    bool limitedByVisibleScopes = false;
    bool limitedByCpuOnlyEffect = false;
    QString cpuOnlyEffectReason;
    QString slowSignTooltip;
    QString statusBarHint;
};

inline MainWindowGpuPlaybackSlowdownInfo mainWindowEvaluateGpuPlaybackSlowdown(
    GpuPlaybackPipelineStatus status,
    bool playbackActive,
    bool presentedFrameFromCurrentPlayRun,
    bool gpuTextureNoReadbackOtherwiseEligible,
    bool visibleScopesBlocking,
    const QString &cpuOnlyEffectReason)
{
    MainWindowGpuPlaybackSlowdownInfo info;
    const bool downgradedPipeline =
        status == GpuPlaybackPipelineStatus::GpuReconReadback
        || status == GpuPlaybackPipelineStatus::Cpu;
    if (!playbackActive
        || !presentedFrameFromCurrentPlayRun
        || !gpuTextureNoReadbackOtherwiseEligible
        || !downgradedPipeline)
    {
        return info;
    }

    const QString trimmedEffectReason = cpuOnlyEffectReason.trimmed();
    info.limitedByVisibleScopes = visibleScopesBlocking;
    info.limitedByCpuOnlyEffect = !trimmedEffectReason.isEmpty();
    info.cpuOnlyEffectReason = trimmedEffectReason;
    if (!info.limitedByVisibleScopes && !info.limitedByCpuOnlyEffect)
    {
        return info;
    }

    info.showSlowSign = true;
    const QString modePhrase =
        (status == GpuPlaybackPipelineStatus::GpuReconReadback)
            ? QStringLiteral("CPU readback active")
            : QStringLiteral("CPU fallback active");
    const QString scopeDetail = QStringLiteral(
        "Visible scopes disable zero-readback GPU playback. "
        "Press E to hide the Edit panel or enable Playback -> Auto-hide Edit Panel During Playback "
        "for full speed.");
    const bool multipleEffects = trimmedEffectReason.contains(QStringLiteral(", "));
    const QString effectDetail =
        info.limitedByCpuOnlyEffect
            ? (multipleEffects
                   ? QStringLiteral(
                         "%1 require CPU processing instead of the zero-readback GPU shader. "
                         "Disable them during playback for full speed.")
                         .arg(trimmedEffectReason)
                   : QStringLiteral(
                         "%1 requires CPU processing instead of the zero-readback GPU shader. "
                         "Disable it during playback for full speed.")
                         .arg(trimmedEffectReason))
            : QString();

    if (info.limitedByVisibleScopes && info.limitedByCpuOnlyEffect)
    {
        info.slowSignTooltip = QStringLiteral("Playback slowed (%1):\n- %2\n- %3")
            .arg(modePhrase, scopeDetail, effectDetail);
        info.statusBarHint = QStringLiteral(
            "GPU playback slowed (%1): visible scopes active and %2. "
            "Press E (or enable Playback -> Auto-hide Edit Panel During Playback) "
            "and disable %3 for full speed.")
            .arg(modePhrase,
                 trimmedEffectReason,
                 multipleEffects ? QStringLiteral("those effects") : QStringLiteral("the effect"));
    }
    else if (info.limitedByVisibleScopes)
    {
        info.slowSignTooltip = QStringLiteral("Playback slowed (%1): %2")
            .arg(modePhrase, scopeDetail);
        info.statusBarHint = QStringLiteral(
            "GPU playback slowed (%1): visible scopes active. "
            "Press E or enable Playback -> Auto-hide Edit Panel During Playback for full speed.")
            .arg(modePhrase);
    }
    else
    {
        info.slowSignTooltip = QStringLiteral("Playback slowed (%1): %2")
            .arg(modePhrase, effectDetail);
        info.statusBarHint = multipleEffects
            ? QStringLiteral(
                  "GPU playback slowed (%1): %2 require CPU processing. "
                  "Disable them during playback for full speed.")
                  .arg(modePhrase, trimmedEffectReason)
            : QStringLiteral(
                  "GPU playback slowed (%1): %2 requires CPU processing. "
                  "Disable it during playback for full speed.")
                  .arg(modePhrase, trimmedEffectReason);
    }
    return info;
}

inline bool mainWindowShouldShowGpuPlaybackSlowdownStatusHint(
    const MainWindowGpuPlaybackSlowdownInfo &slowdown,
    bool fileLoaded,
    bool playbackActive,
    bool statusBarVisible,
    bool automationMode,
    bool alreadyShownThisSession)
{
    return slowdown.showSlowSign
        && !slowdown.statusBarHint.isEmpty()
        && fileLoaded
        && playbackActive
        && statusBarVisible
        && !automationMode
        && !alreadyShownThisSession;
}

inline const char *mainWindowGpuPlaybackPipelineStatusDescription(
    GpuPlaybackPipelineStatus status)
{
    switch (status)
    {
    case GpuPlaybackPipelineStatus::Cpu:
        return "CPU presentation";
    case GpuPlaybackPipelineStatus::GpuPreview:
        return "GPU preview processing or debayer";
    case GpuPlaybackPipelineStatus::GpuReconReadback:
        return "CUDA reconstruction with CPU readback";
    case GpuPlaybackPipelineStatus::GpuTextureReadback:
        return "GL texture presentation from a CPU-readback Bayer frame";
    case GpuPlaybackPipelineStatus::GpuTextureNoReadback:
        return "CUDA-to-GL texture presentation without per-frame CPU readback";
    }
    return "CPU presentation";
}

inline bool mainWindowUsesGpuShaderZebraProcessing(
    const MainWindowGpuPreviewPolicyState &state)
{
    return state.gpuViewportInstalled && state.zebrasEnabled;
}

#ifdef QT_WIDGETS_LIB
inline GpuDisplayViewport::PresentationOptions mainWindowBuildGpuPresentationOptions(
    const MainWindowGpuPreviewPolicyState &state)
{
    GpuDisplayViewport::PresentationOptions options;
    options.showZebras = state.zebrasEnabled;

    if (!state.gpuViewportInstalled)
    {
        return options;
    }

    if (state.transformationMode == Qt::FastTransformation)
    {
        options.samplingMode =
            (state.playbackScaleFactorActive >= 8)
                ? GpuDisplayViewport::SamplingBicubic
                : GpuDisplayViewport::SamplingNearest;
    }
    else if (state.betterResizerEnabled)
    {
        options.samplingMode = GpuDisplayViewport::SamplingBicubic;
    }
    else
    {
        options.samplingMode = GpuDisplayViewport::SamplingLinear;
    }

    return options;
}
#endif

inline int mainWindowGpuTexturePresentScaledDimension(
    int textureDimension,
    double stretch)
{
    if (textureDimension <= 0) return 0;

    const double safeStretch =
        (std::isfinite(stretch) && stretch > 0.0) ? stretch : 1.0;
    const double scaled = static_cast<double>(textureDimension) * safeStretch;
    if (!std::isfinite(scaled)) return textureDimension;
    if (scaled >= static_cast<double>(std::numeric_limits<int>::max()))
    {
        return std::numeric_limits<int>::max();
    }

    const long rounded = std::lround(scaled);
    return rounded < 1L ? 1 : static_cast<int>(rounded);
}

inline QSize mainWindowGpuTexturePresentDisplaySize(
    int textureWidth,
    int textureHeight,
    double stretchX,
    double stretchY)
{
    return QSize(
        mainWindowGpuTexturePresentScaledDimension(textureWidth, stretchX),
        mainWindowGpuTexturePresentScaledDimension(textureHeight, stretchY));
}

inline int mainWindowVerticalStretchIndexForMlvAspectRatio(double aspectRatio)
{
    if (!std::isfinite(aspectRatio) || aspectRatio <= 0.0) return 0;
    const RawAspectStretchSelection selection =
        rawAspectStretchSelectionForRatio(aspectRatio);
    return selection.valid ? selection.verticalIndex : 3;
}

inline bool mainWindowShouldApplyMlvAspectForNeutralReceiptStretch(
    double receiptStretchX,
    double receiptStretchY,
    double aspectRatio)
{
    const RawAspectStretchSelection selection =
        rawAspectStretchSelectionForRatio(aspectRatio);
    if (selection.valid
        && selection.horizontalIndex == 0 && selection.verticalIndex == 0)
        return false;
    if (!selection.valid
        && (!std::isfinite(aspectRatio) || aspectRatio <= 0.0)) return false;

    constexpr double kNeutralTolerance = 0.0001;
    return std::isfinite(receiptStretchX)
        && std::isfinite(receiptStretchY)
        && std::fabs(receiptStretchX - 1.0) <= kNeutralTolerance
        && std::fabs(receiptStretchY - 1.0) <= kNeutralTolerance;
}

#endif // MAINWINDOWGPUPREVIEWPOLICY_H
