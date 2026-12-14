#include "../common/minitest.h"
#include "../common/repo_paths.h"

#include "../../platform/qt/GpuPlaybackReconScaleEligibilityPolicy.h"

#include <QFile>
#include <QString>

namespace {

QString readRepoText(const QString & relPath)
{
    QFile f(repo_file_path(relPath));
    if (!f.open(QIODevice::ReadOnly | QIODevice::Text))
    {
        return QString();
    }
    return QString::fromUtf8(f.readAll());
}

QString extractFunctionBody(const QString & source, const QString & signatureNeedle)
{
    const int sigPos = source.indexOf(signatureNeedle);
    if (sigPos < 0) return QString();
    const int openBrace = source.indexOf(QLatin1Char('{'), sigPos);
    if (openBrace < 0) return QString();
    int depth = 0;
    for (int i = openBrace; i < source.size(); ++i)
    {
        const QChar c = source.at(i);
        if (c == QLatin1Char('{')) ++depth;
        else if (c == QLatin1Char('}'))
        {
            --depth;
            if (depth == 0)
            {
                return source.mid(openBrace, i - openBrace + 1);
            }
        }
    }
    return QString();
}

} // namespace

// ============================================================================
// Part B: Pure scale-eligibility policy tests
// ============================================================================

TEST(CudaReducedReconFallbackTexNr, ScaleOneFullResRemainsEligible)
{
    ASSERT_TRUE(mainWindowGpuPlaybackReconTextureNoReadbackScaleEligible(
        /*playbackScaleFactor=*/1,
        /*reducedReconOnGpu=*/false,
        /*reducedReconScale=*/1,
        /*gpuReducedReconSlot=*/false,
        /*hasValidFullResNoReadbackTexture=*/true));
    ASSERT_TRUE(mainWindowGpuPlaybackReconTextureNoReadbackScaleEligible(
        /*playbackScaleFactor=*/1,
        /*reducedReconOnGpu=*/false,
        /*reducedReconScale=*/1,
        /*gpuReducedReconSlot=*/false,
        /*hasValidFullResNoReadbackTexture=*/false));
}

TEST(CudaReducedReconFallbackTexNr, ReducedGpuReconSlotRemainsEligibleAtX2AndX4)
{
    ASSERT_TRUE(mainWindowGpuPlaybackReconTextureNoReadbackScaleEligible(
        /*playbackScaleFactor=*/2,
        /*reducedReconOnGpu=*/true,
        /*reducedReconScale=*/2,
        /*gpuReducedReconSlot=*/true,
        /*hasValidFullResNoReadbackTexture=*/false));
    ASSERT_TRUE(mainWindowGpuPlaybackReconTextureNoReadbackScaleEligible(
        /*playbackScaleFactor=*/4,
        /*reducedReconOnGpu=*/true,
        /*reducedReconScale=*/4,
        /*gpuReducedReconSlot=*/true,
        /*hasValidFullResNoReadbackTexture=*/false));
}

TEST(CudaReducedReconFallbackTexNr, FullResFallbackAdmitsGpuTexNrAtLatchedX2AndX4)
{
    // Regression: when MainWindow latched session_scale=4 (or 2) and GPU
    // reduced recon fell back to full-res recon, full-res CUDA prepare_only
    // produced a valid full-res no-readback texture. The old gate required
    // playbackScaleFactor == 1 and discarded it to CPU AMaZE.
    ASSERT_TRUE(mainWindowGpuPlaybackReconTextureNoReadbackScaleEligible(
        /*playbackScaleFactor=*/4,
        /*reducedReconOnGpu=*/false,
        /*reducedReconScale=*/1,
        /*gpuReducedReconSlot=*/false,
        /*hasValidFullResNoReadbackTexture=*/true));
    ASSERT_TRUE(mainWindowGpuPlaybackReconTextureNoReadbackScaleEligible(
        /*playbackScaleFactor=*/2,
        /*reducedReconOnGpu=*/false,
        /*reducedReconScale=*/1,
        /*gpuReducedReconSlot=*/false,
        /*hasValidFullResNoReadbackTexture=*/true));
}

TEST(CudaReducedReconFallbackTexNr, FullResFallbackRefusedWithoutValidFullResTexture)
{
    ASSERT_FALSE(mainWindowGpuPlaybackReconTextureNoReadbackScaleEligible(
        /*playbackScaleFactor=*/4,
        /*reducedReconOnGpu=*/false,
        /*reducedReconScale=*/1,
        /*gpuReducedReconSlot=*/false,
        /*hasValidFullResNoReadbackTexture=*/false));
    ASSERT_FALSE(mainWindowGpuPlaybackReconTextureNoReadbackScaleEligible(
        /*playbackScaleFactor=*/2,
        /*reducedReconOnGpu=*/false,
        /*reducedReconScale=*/1,
        /*gpuReducedReconSlot=*/false,
        /*hasValidFullResNoReadbackTexture=*/false));
}

TEST(CudaReducedReconFallbackTexNr, MismatchedReducedSlotOrCpuReducedReconOrX8Refused)
{
    // Reduced GPU slot whose scale/dims did not match playbackScaleFactor
    ASSERT_FALSE(mainWindowGpuPlaybackReconTextureNoReadbackScaleEligible(
        /*playbackScaleFactor=*/4,
        /*reducedReconOnGpu=*/true,
        /*reducedReconScale=*/2,
        /*gpuReducedReconSlot=*/false,
        /*hasValidFullResNoReadbackTexture=*/true));
    // CPU reduced recon slot (not GPU, scale > 1)
    ASSERT_FALSE(mainWindowGpuPlaybackReconTextureNoReadbackScaleEligible(
        /*playbackScaleFactor=*/4,
        /*reducedReconOnGpu=*/false,
        /*reducedReconScale=*/4,
        /*gpuReducedReconSlot=*/false,
        /*hasValidFullResNoReadbackTexture=*/true));
    // Scale 8 is never admitted on the GPU texture route
    ASSERT_FALSE(mainWindowGpuPlaybackReconTextureNoReadbackScaleEligible(
        /*playbackScaleFactor=*/8,
        /*reducedReconOnGpu=*/false,
        /*reducedReconScale=*/1,
        /*gpuReducedReconSlot=*/false,
        /*hasValidFullResNoReadbackTexture=*/true));
}

// ============================================================================
// Part A & Part B: Production wiring contracts
// ============================================================================

TEST(CudaReducedReconFallbackTexNr, PartALlrawprocSupportsReducedTextureWithoutRetainDeviceEnv)
{
    const QString llrawproc = readRepoText(QStringLiteral("src/mlv/llrawproc/llrawproc.c"));
    ASSERT_FALSE(llrawproc.isEmpty());

    const QString fnBody = extractFunctionBody(
        llrawproc, QStringLiteral("static int llrawproc_with_dims_gpu_playback_texture("));
    ASSERT_FALSE(fnBody.isEmpty());

    // Must NOT hard-fail on !llrawproc_gpu_playback_retain_device_output_enabled()
    ASSERT_FALSE(fnBody.contains(QStringLiteral("!llrawproc_gpu_playback_retain_device_output_enabled()")));
    // Must still support retained path when enabled AND prepare-only path when unset
    ASSERT_TRUE(fnBody.contains(QStringLiteral("if (llrawproc_gpu_playback_retain_device_output_enabled())")));
    ASSERT_TRUE(fnBody.contains(QStringLiteral("gpu_playback_state.reduced_iso_notch = 1;")));
    ASSERT_TRUE(fnBody.contains(QStringLiteral("if (llrpGpuCudaSuppressed())")));
    ASSERT_TRUE(fnBody.contains(QStringLiteral("if (!llrawproc_gpu_recon_backend_available_guarded(1, NULL))")));
    ASSERT_TRUE(fnBody.contains(QStringLiteral("llrpGpuPlaybackReconReducedIsoNotchAvailable()")));
    ASSERT_TRUE(fnBody.contains(QStringLiteral("LLRP_GPU_PLAYBACK_RECON_RC_NO_REDUCED_ISO_NOTCH")));
    // Must NOT publish last_prepared_state until after all fail-closed checks pass
    const int publishPos = fnBody.indexOf(QStringLiteral("g_llrawproc_gpu_playback_last_prepared_state = gpu_playback_state;"));
    const int notchCheckPos = fnBody.indexOf(QStringLiteral("llrpGpuPlaybackReconReducedIsoNotchAvailable()"));
    const int retainRunPos = fnBody.indexOf(QStringLiteral("llrawproc_gpu_playback_run_retained("));
    ASSERT_TRUE(publishPos > notchCheckPos);
    ASSERT_TRUE(publishPos > retainRunPos);

    // Presenter run functions must thread state->reduced_iso_notch
    const QString runDevBody = extractFunctionBody(
        llrawproc, QStringLiteral("int llrpGpuPlaybackReconRunDeviceBayer16(const llrpGpuPlaybackReconState_t * state,\n"
                                  "                                         const uint16_t * raw_input_bayer14,\n"
                                  "                                         size_t raw_image_size,\n"
                                  "                                         const uint16_t ** device_bayer16_out,\n"
                                  "                                         int * width_out,\n"
                                  "                                         int * height_out,\n"
                                  "                                         int * rc_out,\n"
                                  "                                         llrpGpuPlaybackReconTiming_t * timing_out)\n{"));
    ASSERT_FALSE(runDevBody.isEmpty());
    ASSERT_TRUE(runDevBody.contains(QStringLiteral("state->reduced_iso_notch")));

    const QString runGlBody = extractFunctionBody(
        llrawproc, QStringLiteral("int llrpGpuPlaybackReconRunGlTexture(const llrpGpuPlaybackReconState_t * state,\n"
                                  "                                     const uint16_t * raw_input_bayer14,\n"
                                  "                                     size_t raw_image_size,\n"
                                  "                                     unsigned int gl_texture_id,\n"
                                  "                                     int * rc_out,\n"
                                  "                                     llrpGpuPlaybackReconTiming_t * timing_out)\n{"));
    ASSERT_FALSE(runGlBody.isEmpty());
    ASSERT_TRUE(runGlBody.contains(QStringLiteral("state->reduced_iso_notch")));
}

TEST(CudaReducedReconFallbackTexNr, PartAGpuDualIsoReconTelemetryPreservedAndNotchThreaded)
{
    const QString rft = readRepoText(QStringLiteral("platform/qt/RenderFrameThread.cpp"));
    const QString mw = readRepoText(QStringLiteral("platform/qt/MainWindow.cpp"));
    ASSERT_FALSE(rft.isEmpty());
    ASSERT_FALSE(mw.isEmpty());

    // Observability fix: gpu_dualiso_recon_* keys must survive into presented telemetry
    const QString keyFilter = extractFunctionBody(
        rft, QStringLiteral("bool isGpuPlaybackReconTimingTelemetryKey("));
    ASSERT_FALSE(keyFilter.isEmpty());
    ASSERT_TRUE(keyFilter.contains(QStringLiteral("key.startsWith( QStringLiteral(\"gpu_dualiso_recon_\") )")));

    // reducedIsoNotch threaded through RenderFrameThread -> MainWindow
    const QString assignBody = extractFunctionBody(
        rft, QStringLiteral("bool assignGpuPlaybackReconTextureState("));
    ASSERT_FALSE(assignBody.isEmpty());
    ASSERT_TRUE(assignBody.contains(QStringLiteral("destination.reducedIsoNotch = source.reduced_iso_notch != 0;")));
    ASSERT_TRUE(assignBody.contains(QStringLiteral("destination.playbackPreviewScaleFactor = source.playback_preview_scale_factor;")));

    const QString buildBody = extractFunctionBody(
        mw, QStringLiteral("static bool buildGpuPlaybackReconStateForTexturePresent("));
    ASSERT_FALSE(buildBody.isEmpty());
    ASSERT_TRUE(buildBody.contains(QStringLiteral("destination->reduced_iso_notch = source.reducedIsoNotch ? 1 : 0;")));
    ASSERT_TRUE(buildBody.contains(QStringLiteral("destination->playback_preview_scale_factor = source.playbackPreviewScaleFactor;")));
}

TEST(CudaReducedReconFallbackTexNr, PartBRenderFrameThreadWiresFailSafeAndDownstreamScaleConsistency)
{
    const QString rft = readRepoText(QStringLiteral("platform/qt/RenderFrameThread.cpp"));
    ASSERT_FALSE(rft.isEmpty());

    ASSERT_TRUE(rft.contains(QStringLiteral("mainWindowGpuPlaybackReconTextureNoReadbackScaleEligible(")));
    ASSERT_TRUE(rft.contains(QStringLiteral("gpuTexNrHasValidFullResNoReadbackTexture")));
    // Fast quarter S/H lane uses scale 1 on full-res fallback (not latched x2/x4)
    ASSERT_TRUE(rft.contains(QStringLiteral("const int gpuTexNrShScaleFactor =\n            gpuReducedReconSlot ? playbackScaleFactor : 1;")));
    // OutputProcessed8 full-res fallback aligns renderedImageWidth/Height and clamps playbackScaleFactorActive to 1
    ASSERT_TRUE(rft.contains(QStringLiteral("if( skipCpuDebayerForGpuTextureNoReadback\n     && ( renderedImageWidth != gpuReconTextureWidth")));
    ASSERT_TRUE(rft.contains(QStringLiteral("|| ( outputMode == OutputProcessed8 && skipCpuDebayerForGpuTextureNoReadback )")));
    // When OutputProcessed8 does NOT skip CPU debayer (!skipCpuDebayerForGpuTextureNoReadback),
    // borrowed prepare-only rawImage16 is NEVER CPU-reconstructed (at any scale): force full CPU
    // recon path and gate noReadbackCandidate on renderedImageWidth/Height matching gpuReconTextureWidth/Height.
    ASSERT_TRUE(rft.contains(QStringLiteral(
        "if( decodedRawFrame\n"
        "         && ( slot.reducedReconOnGpu\n"
        "           || slot.gpuPlaybackReconTextureInputBorrowedFromRawImage16 ) )")));
    const int noReadbackDecl = rft.indexOf(QStringLiteral("const bool noReadbackCandidate ="));
    ASSERT_TRUE(noReadbackDecl >= 0);
    const int noReadbackSemi = rft.indexOf(QLatin1Char(';'), noReadbackDecl);
    ASSERT_TRUE(noReadbackSemi > noReadbackDecl);
    const QString noReadbackExpr = rft.mid(noReadbackDecl, noReadbackSemi - noReadbackDecl);
    ASSERT_TRUE(noReadbackExpr.contains(QStringLiteral("renderedImageWidth == gpuReconTextureWidth")));
    ASSERT_TRUE(noReadbackExpr.contains(QStringLiteral("renderedImageHeight == gpuReconTextureHeight")));
}
