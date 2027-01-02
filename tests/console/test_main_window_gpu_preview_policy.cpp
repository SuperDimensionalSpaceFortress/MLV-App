// Pure unit tests + MainWindow wiring pins for GPU playback scope/CPU-effect
// fallback badge labels, non-modal slowdown alerts, and the amber "SLOW" sign.
#include "../common/minitest.h"
#include "../common/repo_paths.h"

#include "../../platform/qt/MainWindowGpuPreviewPolicy.h"
#include "../../platform/qt/PlaybackBackendPolicy.h"
#include "../../platform/qt/PlaybackQualityPolicy.h"
#include "../../src/processing/processing_object.h"

#include <QFile>
#include <QJsonObject>
#include <QString>
#include <QStringList>
#include <QTextStream>
#include <algorithm>
#include <cstring>
#include <memory>

namespace
{

QString readRepoFile(const QString &relativePath)
{
    const QString path = repo_file_path(relativePath);
    ASSERT_FALSE(path.isEmpty());
    QFile file(path);
    ASSERT_TRUE(file.open(QIODevice::ReadOnly | QIODevice::Text));
    QTextStream stream(&file);
    return stream.readAll();
}

QString functionBodyToBrace(const QString &source, const QString &signature)
{
    const int start = source.indexOf(signature);
    if (start < 0) return QString();
    const int end = source.indexOf(QStringLiteral("\n}\n"), start);
    if (end <= start) return QString();
    return source.mid(start, end - start);
}

} // namespace

#define ASSERT_QSTR_EQ(expected, actual) \
    ASSERT_EQ((expected).toStdString(), (actual).toStdString())

TEST(MainWindowGpuPreviewPolicy, BadgeLabelReportsVisibleScopesForGpuReconReadbackAndCpu)
{
    MainWindowGpuPreviewPolicyState state;
    state.histogramEnabled = true;

    ASSERT_QSTR_EQ(
        QStringLiteral("GPU RB - scopes active"),
        QString::fromLatin1(mainWindowGpuPlaybackPipelineStatusBadgeLabel(
            GpuPlaybackPipelineStatus::GpuReconReadback, state, true)));
    ASSERT_QSTR_EQ(
        QStringLiteral("CPU - scopes active"),
        QString::fromLatin1(mainWindowGpuPlaybackPipelineStatusBadgeLabel(
            GpuPlaybackPipelineStatus::Cpu, state, true)));
    ASSERT_QSTR_EQ(
        QStringLiteral("GPU RB"),
        QString::fromLatin1(mainWindowGpuPlaybackPipelineStatusBadgeLabel(
            GpuPlaybackPipelineStatus::GpuReconReadback, state, false)));
    ASSERT_QSTR_EQ(
        QStringLiteral("CPU"),
        QString::fromLatin1(mainWindowGpuPlaybackPipelineStatusBadgeLabel(
            GpuPlaybackPipelineStatus::Cpu, state, false)));

    // Zero-readback GPU texture playback never appends "- scopes active".
    ASSERT_QSTR_EQ(
        QStringLiteral("GPU Tex NR"),
        QString::fromLatin1(mainWindowGpuPlaybackPipelineStatusBadgeLabel(
            GpuPlaybackPipelineStatus::GpuTextureNoReadback, state, true)));
    ASSERT_QSTR_EQ(
        QStringLiteral("GPU Tex RB"),
        QString::fromLatin1(mainWindowGpuPlaybackPipelineStatusBadgeLabel(
            GpuPlaybackPipelineStatus::GpuTextureReadback, state, true)));
    ASSERT_QSTR_EQ(
        QStringLiteral("GPU Preview"),
        QString::fromLatin1(mainWindowGpuPlaybackPipelineStatusBadgeLabel(
            GpuPlaybackPipelineStatus::GpuPreview, state, true)));

    // Without any active scope visualization, badge stays bare even if limitedByVisibleScopes is passed.
    MainWindowGpuPreviewPolicyState noScopes;
    ASSERT_QSTR_EQ(
        QStringLiteral("GPU RB"),
        QString::fromLatin1(mainWindowGpuPlaybackPipelineStatusBadgeLabel(
            GpuPlaybackPipelineStatus::GpuReconReadback, noScopes, true)));
    ASSERT_QSTR_EQ(
        QStringLiteral("CPU"),
        QString::fromLatin1(mainWindowGpuPlaybackPipelineStatusBadgeLabel(
            GpuPlaybackPipelineStatus::Cpu, noScopes, true)));
}

TEST(MainWindowGpuPreviewPolicy, ScopePerformanceHintMentionsKeyEAndAutoHideMenuAction)
{
    const QString hint = QString::fromLatin1(mainWindowScopePerformanceHintText());
    ASSERT_TRUE(hint.contains(QStringLiteral("Hide the edit area with E")));
    ASSERT_TRUE(hint.contains(QStringLiteral("Playback -> Auto-hide Edit Panel During Playback")));
}

TEST(MainWindowGpuPreviewPolicy, CudaReconBackendUsabilityUsesLockFreeSessionState)
{
    // Managed CUDA start with usable probe -> usable.
    ASSERT_TRUE(mainWindowCudaPlaybackReconBackendUsable(
        /*cudaSuppressed*/ false,
        /*sessionDeviceLost*/ false,
        /*backendDecisionManaged*/ true,
        /*backendDecisionEffectiveCuda*/ true,
        /*backendProbeCudaUsable*/ true,
        /*observedCudaPlaybackReconInSession*/ false));

    // Managed start where user chose CPU backend -> NOT usable.
    ASSERT_FALSE(mainWindowCudaPlaybackReconBackendUsable(
        false, false, true, /*backendDecisionEffectiveCuda*/ false, true, true));

    // Managed start where CUDA probe found no CUDA / DLL missing -> NOT usable.
    ASSERT_FALSE(mainWindowCudaPlaybackReconBackendUsable(
        false, false, true, true, /*backendProbeCudaUsable*/ false, true));

    // Mid-session CUDA suppression or device loss -> NOT usable.
    ASSERT_FALSE(mainWindowCudaPlaybackReconBackendUsable(
        /*cudaSuppressed*/ true, false, true, true, true, true));
    ASSERT_FALSE(mainWindowCudaPlaybackReconBackendUsable(
        false, /*sessionDeviceLost*/ true, true, true, true, true));

    // Unmanaged start (env/CLI flags only): env flags alone without observed CUDA
    // playback recon presentation in this session must NOT count as usable!
    ASSERT_FALSE(mainWindowCudaPlaybackReconBackendUsable(
        false, false, /*backendDecisionManaged*/ false, false, false,
        /*observedCudaPlaybackReconInSession*/ false));

    // Unmanaged start after CUDA playback recon has actually presented -> usable.
    ASSERT_TRUE(mainWindowCudaPlaybackReconBackendUsable(
        false, false, false, false, false, true));

    // Three-state R16 AMaZE texture backend admission + prepare-only env gates +
    // active clip Dual ISO + counterfactual playback scale: fails CLOSED on Unknown,
    // Refused, output-validation mode (MLVAPP_GPU_PLAYBACK_RECON_VALIDATE_OUTPUT=1 on
    // ALL scales), and GPU-export mode (MLVAPP_GPU_EXPORT=1 on full-res scale == 1 only;
    // reduced x2/x4 CUDA recon takes llrawproc.c:8019 and stays eligible!).
    ASSERT_TRUE(mainWindowGpuTextureNoReadbackPresenterAvailable(
        R16AmazeTextureAdmissionState::Admitted,
        /*outputValidationEnabled*/ false,
        /*gpuExportEnvEnabled*/ false,
        /*counterfactualPlaybackScale*/ 1));
    ASSERT_FALSE(mainWindowGpuTextureNoReadbackPresenterAvailable(
        R16AmazeTextureAdmissionState::Unknown, false, false, 1));
    ASSERT_FALSE(mainWindowGpuTextureNoReadbackPresenterAvailable(
        R16AmazeTextureAdmissionState::Refused, false, false, 1));
    ASSERT_FALSE(mainWindowGpuTextureNoReadbackPresenterAvailable(
        R16AmazeTextureAdmissionState::Admitted,
        /*outputValidationEnabled*/ true, false, 1));
    ASSERT_FALSE(mainWindowGpuTextureNoReadbackPresenterAvailable(
        R16AmazeTextureAdmissionState::Admitted,
        /*outputValidationEnabled*/ true, false, 2));
    ASSERT_FALSE(mainWindowGpuTextureNoReadbackPresenterAvailable(
        R16AmazeTextureAdmissionState::Admitted,
        false, /*gpuExportEnvEnabled*/ true, /*counterfactualPlaybackScale*/ 1));
    // MLVAPP_GPU_EXPORT=1 fails closed unless reduced x2/x4 is ALREADY confirmed latched!
    ASSERT_EQ(1, mainWindowConfirmedReducedGpuTextureScaleForExportGate(
        /*playbackActive*/ true, /*reducedReconSessionLatched*/ false, 1));
    ASSERT_EQ(1, mainWindowConfirmedReducedGpuTextureScaleForExportGate(
        true, /*reducedReconSessionLatched*/ false, 2)); // unlatched -> fail closed to 1
    ASSERT_EQ(1, mainWindowConfirmedReducedGpuTextureScaleForExportGate(
        true, /*reducedReconSessionLatched*/ true, 1));
    ASSERT_EQ(2, mainWindowConfirmedReducedGpuTextureScaleForExportGate(
        true, /*reducedReconSessionLatched*/ true, 2));
    ASSERT_EQ(4, mainWindowConfirmedReducedGpuTextureScaleForExportGate(
        true, /*reducedReconSessionLatched*/ true, 4));
    ASSERT_EQ(1, mainWindowConfirmedReducedGpuTextureScaleForExportGate(
        /*playbackActive*/ false, true, 2));
    ASSERT_TRUE(mainWindowGpuTextureNoReadbackPresenterAvailable(
        R16AmazeTextureAdmissionState::Admitted,
        false, /*gpuExportEnvEnabled*/ true,
        mainWindowConfirmedReducedGpuTextureScaleForExportGate(true, true, 2)));
    ASSERT_TRUE(mainWindowGpuTextureNoReadbackPresenterAvailable(
        R16AmazeTextureAdmissionState::Admitted,
        false, /*gpuExportEnvEnabled*/ true,
        mainWindowConfirmedReducedGpuTextureScaleForExportGate(true, true, 4)));
    ASSERT_FALSE(mainWindowGpuTextureNoReadbackPresenterAvailable(
        R16AmazeTextureAdmissionState::Admitted,
        false, /*gpuExportEnvEnabled*/ true,
        mainWindowConfirmedReducedGpuTextureScaleForExportGate(true, false, 2)));
    ASSERT_TRUE(mainWindowGpuTextureNoReadbackEligibleForSlowdown(
        /*cudaReconBackendUsable*/ true,
        R16AmazeTextureAdmissionState::Admitted,
        /*outputValidationEnabled*/ false,
        /*gpuExportEnvEnabled*/ false,
        /*counterfactualPlaybackScale*/ 1,
        /*clipGpuTextureRouteEligible*/ true,
        /*routeEligibleAtScaleOneWithoutScopesOrEffects*/ true,
        /*counterfactualScaleAdmitted*/ true));
    ASSERT_FALSE(mainWindowGpuTextureNoReadbackEligibleForSlowdown(
        true, R16AmazeTextureAdmissionState::Unknown, false, false, 1, true, true, true));
    ASSERT_FALSE(mainWindowGpuTextureNoReadbackEligibleForSlowdown(
        true, R16AmazeTextureAdmissionState::Refused, false, false, 1, true, true, true));
    ASSERT_FALSE(mainWindowGpuTextureNoReadbackEligibleForSlowdown(
        true, R16AmazeTextureAdmissionState::Admitted,
        /*outputValidationEnabled*/ true, false, 1, true, true, true));
    // MLVAPP_GPU_EXPORT=1 hides SLOW at scale == 1 and unlatched x2, but shows SLOW
    // when reduced x2/x4 is already confirmed latched!
    const MainWindowGpuPlaybackSlowdownInfo gpuExportScale1Slowdown =
        mainWindowEvaluateGpuPlaybackSlowdown(
            GpuPlaybackPipelineStatus::GpuReconReadback, true, true,
            mainWindowGpuTextureNoReadbackEligibleForSlowdown(
                true, R16AmazeTextureAdmissionState::Admitted,
                false, /*gpuExportEnvEnabled*/ true,
                mainWindowConfirmedReducedGpuTextureScaleForExportGate(true, false, 2),
                true, true, true),
            /*visibleScopesBlocking*/ true, QString());
    ASSERT_FALSE(gpuExportScale1Slowdown.showSlowSign);
    const MainWindowGpuPlaybackSlowdownInfo gpuExportLatchedScale2Slowdown =
        mainWindowEvaluateGpuPlaybackSlowdown(
            GpuPlaybackPipelineStatus::GpuReconReadback, true, true,
            mainWindowGpuTextureNoReadbackEligibleForSlowdown(
                true, R16AmazeTextureAdmissionState::Admitted,
                false, /*gpuExportEnvEnabled*/ true,
                mainWindowConfirmedReducedGpuTextureScaleForExportGate(true, true, 2),
                true, true, true),
            /*visibleScopesBlocking*/ true, QString());
    ASSERT_TRUE(gpuExportLatchedScale2Slowdown.showSlowSign);
    // Normal GUI playback (gpuExportEnvEnabled == false) with unlatched x2 STILL shows SLOW!
    const MainWindowGpuPlaybackSlowdownInfo normalUnlatchedScale2Slowdown =
        mainWindowEvaluateGpuPlaybackSlowdown(
            GpuPlaybackPipelineStatus::GpuReconReadback, true, true,
            mainWindowGpuTextureNoReadbackEligibleForSlowdown(
                true, R16AmazeTextureAdmissionState::Admitted,
                false, /*gpuExportEnvEnabled*/ false,
                mainWindowConfirmedReducedGpuTextureScaleForExportGate(true, false, 1),
                true, true,
                mainWindowGpuTextureRouteWouldAdmitScaleWithoutBlockers(2, true, true, false, 1)),
            /*visibleScopesBlocking*/ true, QString());
    ASSERT_TRUE(normalUnlatchedScale2Slowdown.showSlowSign);
    const MainWindowGpuPlaybackSlowdownInfo outputValidationSlowdown =
        mainWindowEvaluateGpuPlaybackSlowdown(
            GpuPlaybackPipelineStatus::GpuReconReadback,
            /*playbackActive*/ true,
            /*presentedFrameFromCurrentPlayRun*/ true,
            mainWindowGpuTextureNoReadbackEligibleForSlowdown(
                true, R16AmazeTextureAdmissionState::Admitted,
                /*outputValidationEnabled*/ true, false, 1, true, true, true),
            /*visibleScopesBlocking*/ true,
            QStringLiteral("Clarity"));
    ASSERT_FALSE(outputValidationSlowdown.showSlowSign);
    ASSERT_TRUE(outputValidationSlowdown.slowSignTooltip.isEmpty());
    const MainWindowGpuPlaybackSlowdownInfo refusedR16Slowdown =
        mainWindowEvaluateGpuPlaybackSlowdown(
            GpuPlaybackPipelineStatus::GpuReconReadback,
            /*playbackActive*/ true,
            /*presentedFrameFromCurrentPlayRun*/ true,
            mainWindowGpuTextureNoReadbackEligibleForSlowdown(
                true, R16AmazeTextureAdmissionState::Refused, false, false, 1, true, true, true),
            /*visibleScopesBlocking*/ true,
            QStringLiteral("Clarity"));
    ASSERT_FALSE(refusedR16Slowdown.showSlowSign);
    ASSERT_TRUE(refusedR16Slowdown.slowSignTooltip.isEmpty());

    // Non-Dual-ISO clip (or Dual ISO / Fix RAW disabled): zero-readback CUDA texture
    // reconstruction is never used, so SLOW sign MUST stay hidden even with scopes visible!
    const bool nonDualIsoEligible = mainWindowGpuTextureNoReadbackEligibleForSlowdown(
        true, R16AmazeTextureAdmissionState::Admitted, false, false, 1,
        /*clipGpuTextureRouteEligible*/ false, true, true);
    ASSERT_FALSE(nonDualIsoEligible);
    const MainWindowGpuPlaybackSlowdownInfo nonDualIsoWithScopes =
        mainWindowEvaluateGpuPlaybackSlowdown(
            GpuPlaybackPipelineStatus::Cpu,
            /*playbackActive*/ true,
            /*presentedFrameFromCurrentPlayRun*/ true,
            nonDualIsoEligible,
            /*visibleScopesBlocking*/ true,
            QStringLiteral("Clarity"));
    ASSERT_FALSE(nonDualIsoWithScopes.showSlowSign);
    ASSERT_TRUE(nonDualIsoWithScopes.slowSignTooltip.isEmpty());
    ASSERT_TRUE(nonDualIsoWithScopes.statusBarHint.isEmpty());

    // Clip-level raw-correction gate mirroring llrawproc.c (HQ Dual ISO, validated
    // recon config, and effectiveness-based post-recon focus/bad-pixel retraction):
    // 1. Clean Dual ISO clip with default bad_pixels=1 (Auto) and 0 bad pixels found
    //    (badPixelMapReady=false) MUST stay eligible!
    ASSERT_TRUE(mainWindowClipRawCorrectionsAllowGpuTextureNoReadback(
        /*hqDualIsoActive*/ true,
        /*dualIsoInterpolationMethod*/ 0, // authored AMaZE
        /*dualIsoPlaybackForceMean23*/ true,
        /*dualIsoPlaybackMean23OverrideDisabledByEnv*/ false,
        /*dualIsoAliasMapMode*/ 1,
        /*dualIsoFullResBlendingMode*/ 1,
        /*chromaSmoothMode*/ 1, // CS_2x2
        /*focusPixelMode*/ 1, /*focusPixelMapReady*/ false,
        /*badPixelMode*/ 1, /*badPixelMapReady*/ false));
    // 2. Focus-pixel post-recon fix retraction (focus_pixels != 0 && fpm_status == 2) -> HIDES SLOW!
    const bool focusRetractedClip = mainWindowClipRawCorrectionsAllowGpuTextureNoReadback(
        true, 1, true, false, 1, 1, 0,
        /*focusPixelMode*/ 1, /*focusPixelMapReady*/ true, 1, false);
    ASSERT_FALSE(focusRetractedClip);
    const MainWindowGpuPlaybackSlowdownInfo focusRetractedSlowdown =
        mainWindowEvaluateGpuPlaybackSlowdown(
            GpuPlaybackPipelineStatus::GpuReconReadback, true, true,
            mainWindowGpuTextureNoReadbackEligibleForSlowdown(
                true, R16AmazeTextureAdmissionState::Admitted, false, false, 1, focusRetractedClip, true, true),
            /*visibleScopesBlocking*/ true, QStringLiteral("Grain"));
    ASSERT_FALSE(focusRetractedSlowdown.showSlowSign);
    // 3. Bad-pixel post-recon fix retraction (bad_pixels != 0 && bpm_status == 2) -> HIDES SLOW!
    ASSERT_FALSE(mainWindowClipRawCorrectionsAllowGpuTextureNoReadback(
        true, 1, true, false, 1, 1, 0,
        0, false, /*badPixelMode*/ 1, /*badPixelMapReady*/ true));
    // 3b. Force bad-pixel search (bad_pixels == 2): llrawproc.c resets bpm_status back to 1
    //     after correcting the frame, so badPixelMapReady == false MUST still return false!
    ASSERT_FALSE(mainWindowClipRawCorrectionsAllowGpuTextureNoReadback(
        true, 1, true, false, 1, 1, 0,
        0, false, /*badPixelMode*/ 2, /*badPixelMapReady*/ false));
    // Bad-pixel mode OFF (0) even if a map was previously loaded -> still eligible!
    ASSERT_TRUE(mainWindowClipRawCorrectionsAllowGpuTextureNoReadback(
        true, 1, true, false, 0, 1, 0,
        0, true, /*badPixelMode*/ 0, /*badPixelMapReady*/ true));
    // 4. Unvalidated HQ recon config classes (CS_3x3/CS_5x5, Fullres Blending OFF,
    //    authored AMaZE without active playback mean23 override or override disabled,
    //    non-HQ Dual ISO) -> HIDES SLOW!
    ASSERT_FALSE(mainWindowClipRawCorrectionsAllowGpuTextureNoReadback(
        false, 1, true, false, 1, 1, 0, 0, false, 0, false));
    ASSERT_FALSE(mainWindowClipRawCorrectionsAllowGpuTextureNoReadback(
        true, 1, true, false, 1, /*dualIsoFullResBlendingMode*/ 0, 0, 0, false, 0, false));
    ASSERT_FALSE(mainWindowClipRawCorrectionsAllowGpuTextureNoReadback(
        true, 1, true, false, 1, 1, /*chromaSmoothMode*/ 2, 0, false, 0, false)); // CS_3x3
    ASSERT_FALSE(mainWindowClipRawCorrectionsAllowGpuTextureNoReadback(
        true, 1, true, false, 1, 1, /*chromaSmoothMode*/ 3, 0, false, 0, false)); // CS_5x5
    ASSERT_FALSE(mainWindowClipRawCorrectionsAllowGpuTextureNoReadback(
        true, /*dualIsoInterpolationMethod*/ 0, /*dualIsoPlaybackForceMean23*/ false,
        false, 1, 1, 0, 0, false, 0, false));
    ASSERT_FALSE(mainWindowClipRawCorrectionsAllowGpuTextureNoReadback(
        true, /*dualIsoInterpolationMethod*/ 0, true,
        /*dualIsoPlaybackMean23OverrideDisabledByEnv*/ true, 1, 1, 0, 0, false, 0, false));

    // x2 playback starting with a visible histogram (so live session scale never latched
    // and stayed 1): hiding the histogram WOULD let CUDA texture playback run (either
    // honouring x2 on a Dual-ISO clip OR clamping to x1), so SLOW sign MUST show!
    const bool x2Counterfactual =
        mainWindowGpuTextureRouteWouldAdmitScaleWithoutBlockers(
            /*policyRequestedScale*/ 2,
            /*routeEligibleAtScaleOneWithoutScopesOrEffects*/ true,
            /*playbackActive*/ true,
            /*reducedReconSessionLatched*/ false,
            /*reducedReconLatchedSessionScale*/ 1);
    ASSERT_TRUE(x2Counterfactual);
    const MainWindowGpuPlaybackSlowdownInfo x2WithHistogram =
        mainWindowEvaluateGpuPlaybackSlowdown(
            GpuPlaybackPipelineStatus::GpuReconReadback,
            /*playbackActive*/ true,
            /*presentedFrameFromCurrentPlayRun*/ true,
            mainWindowGpuTextureNoReadbackEligibleForSlowdown(
                true, R16AmazeTextureAdmissionState::Admitted, false, false, 2, true, true, x2Counterfactual),
            /*visibleScopesBlocking*/ true,
            QString());
    ASSERT_TRUE(x2WithHistogram.showSlowSign);
    ASSERT_TRUE(x2WithHistogram.limitedByVisibleScopes);
    ASSERT_TRUE(x2WithHistogram.slowSignTooltip.contains(QStringLiteral("Press E")));

    // x2 / x4 both when latched and unlatched -> admitted lock-free!
    ASSERT_TRUE(mainWindowGpuTextureRouteWouldAdmitScaleWithoutBlockers(
        2, true, true, true, 2));
    ASSERT_TRUE(mainWindowGpuTextureRouteWouldAdmitScaleWithoutBlockers(
        4, true, true, false, 1));
    ASSERT_TRUE(mainWindowGpuTextureRouteWouldAdmitScaleWithoutBlockers(
        4, true, true, true, 4));

    // Genuinely unsupported / unclamped scales (e.g. x8 when route does not clamp,
    // or invalid scale factor, or counterfactualScaleAdmitted == false) MUST hide SLOW!
    ASSERT_FALSE(mainWindowGpuTextureRouteWouldAdmitScaleWithoutBlockers(
        8, /*routeEligibleAtScaleOneWithoutScopesOrEffects*/ false, true, false, 1));
    ASSERT_FALSE(mainWindowGpuTextureRouteWouldAdmitScaleWithoutBlockers(
        3, true, true, false, 1));
    ASSERT_FALSE(mainWindowGpuTextureRouteAdmitsPlaybackScale(8, 1));
    ASSERT_FALSE(mainWindowGpuTextureRouteAdmitsPlaybackScale(8, 8));
    const bool unsupportedScaleEligible = mainWindowGpuTextureNoReadbackEligibleForSlowdown(
        true, R16AmazeTextureAdmissionState::Admitted, false, false, 1, true, true,
        /*counterfactualScaleAdmitted*/ false);
    ASSERT_FALSE(unsupportedScaleEligible);
    const MainWindowGpuPlaybackSlowdownInfo unsupportedScaleSlowdown =
        mainWindowEvaluateGpuPlaybackSlowdown(
            GpuPlaybackPipelineStatus::GpuReconReadback,
            /*playbackActive*/ true,
            /*presentedFrameFromCurrentPlayRun*/ true,
            unsupportedScaleEligible,
            /*visibleScopesBlocking*/ true,
            QStringLiteral("Clarity"));
    ASSERT_FALSE(unsupportedScaleSlowdown.showSlowSign);
    ASSERT_TRUE(unsupportedScaleSlowdown.slowSignTooltip.isEmpty());
    ASSERT_TRUE(unsupportedScaleSlowdown.statusBarHint.isEmpty());

    ASSERT_FALSE(mainWindowGpuTextureNoReadbackEligibleForSlowdown(
        false, R16AmazeTextureAdmissionState::Admitted, false, false, 1, true, true, true));
    ASSERT_FALSE(mainWindowGpuTextureNoReadbackEligibleForSlowdown(
        true, R16AmazeTextureAdmissionState::Admitted, false, false, 1, true, false, true));
}

TEST(MainWindowGpuPreviewPolicy, OpenGlComputeCannotOverrideSuppressionOrLoss)
{
    MainWindowR16AdmissionSeedState state;
    MainWindowR16AdmissionSeedInputs in;
    in.libraryReady = in.fileLoaded = in.gpuPreviewSurfaceActive = true;
    in.reconRequestedByEnvironment = in.texturePresentRequestedByEnvironment = true;
    in.openGlComputePlaybackActive = true;
    in.backendDecisionManaged = true;
    ASSERT_TRUE(mainWindowCanSeedR16AmazeTextureAdmission(state, in));
    ASSERT_TRUE(mainWindowCudaPlaybackReconBackendUsable(false, false, true, false, false, false, true));
    in.cudaSuppressed = true;
    ASSERT_FALSE(mainWindowCanSeedR16AmazeTextureAdmission(state, in));
    ASSERT_FALSE(mainWindowCudaPlaybackReconBackendUsable(true, false, true, false, false, false, true));
    in.cudaSuppressed = false;
    in.sessionDeviceLost = true;
    ASSERT_FALSE(mainWindowCanSeedR16AmazeTextureAdmission(state, in));
    ASSERT_FALSE(mainWindowCudaPlaybackReconBackendUsable(false, true, true, false, false, false, true));
}

/* CPU-AUTO-SCALE-RECOVERY-ON-MASTER-1 r2: an OpenGL 4.3 display without CUDA, with
 * MLVAPP_GPU_PLAYBACK_RECON=0. The shared answer stays "usable" for its other
 * callers; only the owner of the scale asks whether reconstruction is on. */
TEST(MainWindowGpuPreviewPolicy, OpenGlComputeWithReconSwitchedOffLeavesTheScaleToTheCpuController)
{
    const bool usable = mainWindowCudaPlaybackReconBackendUsable(
        /*cudaSuppressed*/ false, /*sessionDeviceLost*/ false, /*backendDecisionManaged*/ false,
        /*backendDecisionEffectiveCuda*/ false, /*backendProbeCudaUsable*/ false,
        /*observedCudaPlaybackReconInSession*/ false, /*openGlComputePlaybackActive*/ true);
    ASSERT_TRUE(usable);
    for (const bool reconRequested : {false, true})
    {
        ASSERT_EQ(!reconRequested, playbackCpuAutoScaleControllerOwnsScale(
            /*playing*/ true, usable, reconRequested, /*cudaReconSeen*/ false, PlaybackQualityMode::Auto,
            /*envScaleOverride*/ 0, /*guiScaleOverride*/ 0,
            /*policyPinsX8*/ false, /*autoDiagnosticActive*/ false));
    }

    // The reader that answers the question in MainWindow.
    const QString reader = functionBodyToBrace(
        readRepoFile(QStringLiteral("platform/qt/MainWindow.cpp")),
        QStringLiteral("static bool playback_recon_requested_by_environment()"));
    ASSERT_TRUE(reader.contains(QStringLiteral(
        "qEnvironmentVariable(\"MLVAPP_GPU_PLAYBACK_RECON\").trimmed();")));
    ASSERT_TRUE(reader.contains(QStringLiteral("return value != QStringLiteral(\"0\")")));
}

/* r4, sol 2: MLVAPP_GPU_PLAYBACK_RECON=' 0' with the space, a hand-started session. The
 * worker reads it as on, the window as off. Once the worker has shown a frame that CUDA
 * reconstructed, the CPU controller stays out. */
TEST(MainWindowGpuPreviewPolicy, ACudaFrameKeepsTheScaleWhateverTheWindowReads)
{
    for (const char *text : {" 0", "0 ", "\t0", " false", "false ", "faLse"})
    {
        const QByteArray raw(text);
        ASSERT_TRUE(playback_backend::llrawprocEnvTruthy(raw));
        const QString trimmed = QString::fromLatin1(raw).trimmed();
        const bool windowReadsOn = trimmed != QStringLiteral("0")
            && trimmed.compare(QStringLiteral("false"), Qt::CaseInsensitive) != 0;
        ASSERT_FALSE(windowReadsOn);
        for (const bool cudaFrameSeen : {false, true})
        {
            const bool usable = mainWindowCudaPlaybackReconBackendUsable(
                /*cudaSuppressed*/ false, /*sessionDeviceLost*/ false, /*backendDecisionManaged*/ false,
                /*backendDecisionEffectiveCuda*/ false, /*backendProbeCudaUsable*/ false,
                /*observedCudaPlaybackReconInSession*/ cudaFrameSeen);
            ASSERT_EQ(!cudaFrameSeen, playbackCpuAutoScaleControllerOwnsScale(
                /*playing*/ true, usable, windowReadsOn, cudaFrameSeen, PlaybackQualityMode::Auto,
                /*envScaleOverride*/ 0, /*guiScaleOverride*/ 0,
                /*policyPinsX8*/ false, /*autoDiagnosticActive*/ false));
        }
    }
}

namespace
{

/* r13: which note the owner of the scale asks for in MainWindow: that of this Play, or the
 * latch of the session. */
bool ownerAsksForTheNoteOfThisPlay()
{
    const QString mw = readRepoFile(QStringLiteral("platform/qt/MainWindow.cpp"));
    const QString owner = functionBodyToBrace(
        mw, QStringLiteral("bool MainWindow::cpuAutoScaleControllerOwnsScale(")).simplified();
    const QString usable = functionBodyToBrace(
        mw, QStringLiteral("bool MainWindow::cudaPlaybackReconBackendUsable(")).simplified();
    return owner.contains(QStringLiteral(
               "backendUsable = cudaPlaybackReconBackendUsable( /*forScaleOwner*/ true );"))
        && usable.contains(QStringLiteral(
               "const bool observedCudaRecon = ( forScaleOwner ? m_cudaReconSeenInThisPlay "
               ": m_r16AdmissionSeedState.observedCudaRecon ) || "
               "m_playbackQualityAutoCapabilityTracker.validatedNoReadbackObserved();"));
}

/* r5: one presented frame of a Play in Auto, in the order of MainWindow: the telemetry of
 * the frame, what it says about CUDA, the owner of the scale, then the CPU controller. A
 * session without a managed backend decision, as with hand-set environment variables. */
struct UnmanagedPlay
{
    PlaybackQualityCpuAutoScaleController ctrl;
    int scale = 1;
    bool observed = false;
    bool seen = false;
    bool reconRequested = true;
    bool cudaSuppressed = false;
    bool deviceLost = false;
    double handOffTime = 100.0;
    double lastPresentTime = 0.0;

    explicit UnmanagedPlay(int startScale = 1) : scale(startScale) { ctrl.reset(startScale); }

    /* The frame is handed off presentMs after the one before. */
    void present(QJsonObject telemetry, double renderMs, double presentMs, double windowMs = 0.0)
    {
        handOffTime += presentMs / 1000.0;
        telemetry.insert(QStringLiteral("render_thread_work_ms"), renderMs);
        const MainWindowCudaReconOfFrame cuda = mainWindowCudaReconOfPresentedFrame(telemetry);
        observed = observed || cuda.playbackRecon;
        seen = seen || cuda.anyRecon;
        static const bool asksForThisPlay = ownerAsksForTheNoteOfThisPlay();
        const bool backendUsable = mainWindowCudaPlaybackReconBackendUsable(
            cudaSuppressed, deviceLost, /*backendDecisionManaged*/ false,
            /*backendDecisionEffectiveCuda*/ false, /*backendProbeCudaUsable*/ false,
            asksForThisPlay ? seen : observed);
        if (playbackCpuAutoScaleControllerOwnsScale(
                /*playing*/ true,
                playbackCudaReconUsableForScaleOwner(backendUsable, seen, cudaSuppressed, deviceLost),
                reconRequested, seen, PlaybackQualityMode::Auto, /*envScaleOverride*/ 0,
                /*guiScaleOverride*/ 0, /*policyPinsX8*/ false, /*autoDiagnosticActive*/ false))
        {
            const MainWindowCpuAutoScaleSample sample =
                mainWindowCpuAutoScaleSample(telemetry, windowMs, handOffTime, lastPresentTime);
            lastPresentTime = sample.lastPresentTime;
            scale = ctrl.recordFrameAndDecide(scale, sample.workMs, sample.presentIntervalMs,
                                              playbackCpuAutoScaleBudgetMs(24.0));
        }
        else
        {
            lastPresentTime = 0.0;
        }
    }
};

QJsonObject frameTelemetry(bool playbackReconUsed, bool rebuiltByCuda)
{
    QJsonObject telemetry;
    telemetry.insert(QStringLiteral("gpu_playback_recon_used"), playbackReconUsed);
    telemetry.insert(QStringLiteral("gpu_playback_recon_texture_present_active"), false);
    telemetry.insert(QStringLiteral("picture_rebuilt_by_cuda"), rebuiltByCuda);
    return telemetry;
}

QJsonObject textureTelemetry(const char *handoffMode, const char *source)
{
    QJsonObject telemetry = frameTelemetry(false, false);
    telemetry.insert(QStringLiteral("gpu_playback_recon_texture_present_active"), true);
    telemetry.insert(QStringLiteral("gpu_playback_recon_texture_present_handoff_mode"),
                     QString::fromLatin1(handoffMode));
    telemetry.insert(QStringLiteral("gpu_playback_recon_texture_present_source"),
                     QString::fromLatin1(source));
    return telemetry;
}

} // namespace

/* r5, sol on b610a91a0, blocker 1: the trusted export route rebuilds the picture with CUDA
 * and says so in neither of the two playback keys. 14 samples of 60, 60 ms from x1 took the
 * scale to x2. Not covered here: the route itself, which the pipeline rows run on a fake
 * backend, and a real CUDA device. */
TEST(MainWindowGpuPreviewPolicy, AFrameOfTheTrustedExportRouteKeepsTheCpuControllerOut)
{
    for (const bool reconRequested : {false, true})
    {
        UnmanagedPlay play;
        play.reconRequested = reconRequested;
        for (int i = 0; i < 14; ++i) play.present(frameTelemetry(false, true), 60.0, 60.0);
        ASSERT_EQ(1, play.scale);

        // One such frame is enough for the whole Play.
        for (int i = 0; i < 200; ++i) play.present(frameTelemetry(false, false), 60.0, 60.0);
        ASSERT_EQ(1, play.scale);

        // Without the device the CPU makes every further picture: its controller takes over.
        play.deviceLost = true;
        for (int i = 0; i < 14; ++i) play.present(frameTelemetry(false, false), 60.0, 60.0);
        ASSERT_EQ(2, play.scale);
    }
}

/* r6, adversary c22a937a A3: CUDA finished the frame, and the device is lost or suppressed
 * before the window asks who owns the scale. The controller owns it then, but this frame is
 * no sample: not of the warmup, not of the wait and not of the work. The same holds for a
 * frame from a cache that CUDA filled. */
TEST(MainWindowGpuPreviewPolicy, AFrameThatCudaRebuiltIsNoSampleOfTheCpuController)
{
    for (const bool lost : {false, true})
    {
        for (const QJsonObject &rebuilt : {frameTelemetry(false, true), frameTelemetry(true, true)})
        {
            UnmanagedPlay play;
            play.deviceLost = lost;
            play.cudaSuppressed = !lost;
            for (int i = 0; i < 100; ++i) play.present(rebuilt, 60.0, 60.0);
            ASSERT_EQ(1, play.scale);

            // The first 13 frames of the CPU meet a controller that has counted nothing yet.
            for (int i = 0; i < 13; ++i)
            {
                play.present(frameTelemetry(false, false), 60.0, 60.0);
                play.present(rebuilt, 60.0, 60.0);
                ASSERT_EQ(1, play.scale);
            }
            play.present(frameTelemetry(false, false), 60.0, 60.0);
            ASSERT_EQ(2, play.scale);
        }
    }
}

/* r7, adversary 892a2360 A2: the CPU frames are on time. One frame of CUDA is between the
 * thirteenth and the fourteenth of them, and the fourteenth comes `gap` ms after it. No
 * interval of the CPU has that gap in it, neither from the CUDA frame nor from the CPU frame
 * before it. Without the CUDA frame the same gap is a late frame of the CPU. */
TEST(MainWindowGpuPreviewPolicy, NoIntervalStartsAtACudaFrame)
{
    const double period = 1000.0 / 24.0;
    for (int gap = 0; gap <= 475; gap += 25)
    {
        UnmanagedPlay mixed;
        UnmanagedPlay cpuOnly;
        mixed.deviceLost = cpuOnly.deviceLost = true;
        for (int i = 0; i < 13; ++i)
        {
            mixed.present(frameTelemetry(false, false), 10.0, period);
            cpuOnly.present(frameTelemetry(false, false), 10.0, period);
        }
        mixed.present(frameTelemetry(false, true), 10.0, period);
        mixed.present(frameTelemetry(false, false), 10.0, gap);
        cpuOnly.present(frameTelemetry(false, false), 10.0, gap);
        ASSERT_EQ(1, mixed.scale);
        ASSERT_EQ(gap > 2.0 * period ? 2 : 1, cpuOnly.scale);

        // The next interval between two CPU frames counts again.
        for (int i = 0; i < 40; ++i) mixed.present(frameTelemetry(false, false), 10.0, period);
        ASSERT_EQ(1, mixed.scale);
        for (int i = 0; i < 14; ++i) mixed.present(frameTelemetry(false, false), 10.0, 2.0 * period);
        ASSERT_EQ(2, mixed.scale);
    }
}

/* r7, adversary 892a2360 A3: the flag of the last run stays set after the CUDA run of an
 * earlier frame of the same thread. The CPU rebuilt this picture, so the frame is a sample
 * and does not close the Play for the controller. */
TEST(MainWindowGpuPreviewPolicy, ACpuPictureIsASampleAfterACudaRunOfItsThread)
{
    const MainWindowCudaReconOfFrame cuda =
        mainWindowCudaReconOfPresentedFrame(frameTelemetry(true, false));
    ASSERT_TRUE(cuda.playbackRecon);
    ASSERT_FALSE(cuda.anyRecon);

    UnmanagedPlay play;
    play.deviceLost = true;
    for (int i = 0; i < 14; ++i) play.present(frameTelemetry(true, false), 60.0, 60.0);
    ASSERT_FALSE(play.seen);
    ASSERT_EQ(2, play.scale);
}

/* r13, sol on 02690156c, blocker 1: the same frames with the device alive. The flag of the last
 * run sets the latch of the session, but no picture of this Play was rebuilt by CUDA, so the CPU
 * controller owns the scale. One picture that CUDA did rebuild takes it away again. */
TEST(MainWindowGpuPreviewPolicy, TheLatchOfTheSessionTakesNoScaleFromACpuPlay)
{
    UnmanagedPlay play;
    for (int i = 0; i < 13; ++i) play.present(frameTelemetry(true, false), 60.0, 60.0);
    ASSERT_EQ(1, play.scale);
    play.present(frameTelemetry(true, false), 60.0, 60.0);
    ASSERT_TRUE(play.observed);
    ASSERT_FALSE(play.seen);
    ASSERT_EQ(2, play.scale);

    play.present(frameTelemetry(true, true), 60.0, 60.0);
    ASSERT_TRUE(play.seen);
    for (int i = 0; i < 100; ++i) play.present(frameTelemetry(true, false), 60.0, 60.0);
    ASSERT_EQ(2, play.scale);
}

namespace
{

/* What a frame says about its waits when it is presented. The two "_queue_ms" values hold the
 * wait and work beside it: the copy before the hand-off, and handlingMs in each place for what
 * the window and the prepare worker do around the hand-off and around the result. */
QJsonObject waitTelemetry(double copyMs, double workerWaitMs, double resultWaitMs,
                          double handlingMs = 0.0)
{
    QJsonObject telemetry = frameTelemetry(false, false);
    telemetry.insert(QStringLiteral("playback_prep_handoff_ms"), copyMs);
    telemetry.insert(QStringLiteral("playback_prep_worker_queue_ms"),
                     copyMs + workerWaitMs + handlingMs);
    telemetry.insert(QStringLiteral("playback_prep_result_queue_ms"), resultWaitMs + handlingMs);
    telemetry.insert(QStringLiteral("playback_prep_worker_wait_ms"), workerWaitMs);
    telemetry.insert(QStringLiteral("playback_prep_result_wait_ms"), resultWaitMs);
    return telemetry;
}

} // namespace

/* r13, sol on 02690156c, blocker 2: 10 ms of render and 5 ms of window work, every frame on time.
 * The frame also waits, for the prepare worker, for the window or for both. The wait is in the
 * time of the window but is no work: a coarser scale makes it no shorter. */
TEST(MainWindowGpuPreviewPolicy, AWaitOfTheFrameInTheWindowIsNoWork)
{
    const double period = 1000.0 / 24.0;
    for (const double waitMs : {0.0, 10.0, 20.0, 30.0, 45.0})
    {
        for (const double workerShare : {0.0, 0.5, 1.0})
        {
            UnmanagedPlay play;
            const QJsonObject frame =
                waitTelemetry(1.0, workerShare * waitMs, (1.0 - workerShare) * waitMs);
            for (int i = 0; i < 100; ++i)
            {
                play.present(frame, 10.0, period, 5.0 + waitMs);
                ASSERT_EQ(1, play.scale);
            }
        }
    }
    // One single wait of 520 ms, wherever it falls in the first 30 frames.
    for (int longOne = 1; longOne <= 30; ++longOne)
    {
        for (const double workerShare : {0.0, 1.0})
        {
            UnmanagedPlay play;
            for (int i = 1; i <= 60; ++i)
            {
                const double waitMs = i == longOne ? 520.0 : 0.0;
                play.present(waitTelemetry(1.0, workerShare * waitMs, (1.0 - workerShare) * waitMs),
                             10.0, period, 5.0 + waitMs);
                ASSERT_EQ(1, play.scale);
            }
        }
    }
}

/* r13: the scale goes by the work, whatever the frame waits: 0 to 600 ms, in either place. At
 * 24 fps the limits are 39.6 ms for a step down and 17.5 ms for a step up. */
TEST(MainWindowGpuPreviewPolicy, TheScaleGoesByTheWorkWhateverTheWait)
{
    const double period = 1000.0 / 24.0;
    for (int workerWaitMs = 0; workerWaitMs <= 600; workerWaitMs += 20)
    {
        for (int resultWaitMs = 0; resultWaitMs <= 600; resultWaitMs += 20)
        {
            const QJsonObject frame = waitTelemetry(2.0, workerWaitMs, resultWaitMs);
            const double waitMs = workerWaitMs + resultWaitMs;

            UnmanagedPlay light;
            for (int i = 0; i < 28; ++i) light.present(frame, 10.0, period, 29.0 + waitMs);
            ASSERT_EQ(1, light.scale);

            UnmanagedPlay heavy;
            for (int i = 0; i < 13; ++i) heavy.present(frame, 10.0, period, 31.0 + waitMs);
            ASSERT_EQ(1, heavy.scale);
            heavy.present(frame, 10.0, period, 31.0 + waitMs);
            ASSERT_EQ(2, heavy.scale);

            UnmanagedPlay back(2);
            for (int i = 0; i < 28; ++i) back.present(frame, 10.0, period, 7.0 + waitMs);
            ASSERT_EQ(1, back.scale);

            UnmanagedPlay stays(2);
            for (int i = 0; i < 28; ++i) stays.present(frame, 10.0, period, 8.0 + waitMs);
            ASSERT_EQ(2, stays.scale);
        }
    }
}

/* r13, the other side: what is an overload stays one. Late pictures step down by their
 * interval, also when the frames spend the time in a wait. */
TEST(MainWindowGpuPreviewPolicy, AnOverloadStepsDownAlsoWithWaits)
{
    const double period = 1000.0 / 24.0;
    struct Load { double copyMs, workerWaitMs, renderMs, presentMs, windowMs; };
    const Load loads[] = {
        {1.0, 0.0, 10.0, period, 35.0},         // the window itself is slow
        {1.0, 0.0, 45.0, period, 5.0},          // the render is slow
        {1.0, 30.0, 10.0, 2.0 * period, 35.0},  // every picture is late
        {40.0, 5.0, 10.0, period, 50.0},        // the copy before the hand-off is slow
    };
    for (const Load &load : loads)
    {
        UnmanagedPlay play;
        const QJsonObject frame = waitTelemetry(load.copyMs, load.workerWaitMs, 0.0);
        for (int i = 0; i < 13; ++i)
            play.present(frame, load.renderMs, load.presentMs, load.windowMs);
        ASSERT_EQ(1, play.scale);
        play.present(frame, load.renderMs, load.presentMs, load.windowMs);
        ASSERT_EQ(2, play.scale);
    }
}

/* r13, adversary 66a9d906 A1 and A2: what is done beside a wait is work. 40 ms of work with 8 ms
 * of wait are an overload, and 19 ms with 3 ms of wait are too much for x1, although the two
 * "_queue_ms" values are 2 ms longer than the waits. */
TEST(MainWindowGpuPreviewPolicy, TheHandlingBesideAWaitIsWork)
{
    const double period = 1000.0 / 24.0;
    UnmanagedPlay heavy;
    const QJsonObject heavyFrame = waitTelemetry(5.0, 5.0, 3.0, 2.0);
    for (int i = 0; i < 13; ++i) heavy.present(heavyFrame, 12.0, period, 36.0);
    ASSERT_EQ(1, heavy.scale);
    heavy.present(heavyFrame, 12.0, period, 36.0);
    ASSERT_EQ(2, heavy.scale);

    UnmanagedPlay stays(2);
    for (int i = 0; i < 100; ++i)
    {
        stays.present(waitTelemetry(0.0, 0.0, 3.0, 2.0), 10.0, period, 12.0);
        ASSERT_EQ(2, stays.scale);
    }
}

/* r13: 10 ms of render and 50 ms of window. A value that is missing or negative takes nothing
 * off, and more wait than window leaves the render alone. */
TEST(MainWindowGpuPreviewPolicy, OnlyAKnownWaitIsTakenOffTheWork)
{
    const double none = -1000.0; // the key is missing
    struct Case { double workerWaitMs, resultWaitMs, workMs; };
    const Case cases[] = {
        {none, none, 60.0},
        {-5.0, none, 60.0},
        {none, -5.0, 60.0},
        {-5.0, -5.0, 60.0},
        {20.0, none, 40.0},
        {none, 15.0, 45.0},
        {20.0, 15.0, 25.0},
        {20.0, -5.0, 40.0},
        {-5.0, 15.0, 45.0},
        {0.0, 0.0, 60.0},
        {500.0, 500.0, 10.0},
    };
    for (const Case &c : cases)
    {
        QJsonObject telemetry = frameTelemetry(false, false);
        telemetry.insert(QStringLiteral("render_thread_work_ms"), 10.0);
        // The times that also hold work say nothing here.
        telemetry.insert(QStringLiteral("playback_prep_handoff_ms"), 1.0);
        telemetry.insert(QStringLiteral("playback_prep_worker_queue_ms"), 33.0);
        telemetry.insert(QStringLiteral("playback_prep_result_queue_ms"), 17.0);
        if (c.workerWaitMs != none)
            telemetry.insert(QStringLiteral("playback_prep_worker_wait_ms"), c.workerWaitMs);
        if (c.resultWaitMs != none)
            telemetry.insert(QStringLiteral("playback_prep_result_wait_ms"), c.resultWaitMs);
        ASSERT_NEAR(c.workMs, mainWindowCpuAutoScaleSample(telemetry, 50.0, 100.0, 99.0).workMs, 1e-9);
    }

    // Adversary 66a9d906 A3: no input makes the work negative.
    QJsonObject negative = waitTelemetry(0.0, 5.0, 0.0);
    negative.insert(QStringLiteral("render_thread_work_ms"), -1.0);
    negative.insert(QStringLiteral("cpu_dualiso_recon_worker_ms"), -1.0);
    ASSERT_NEAR(0.0, mainWindowCpuAutoScaleSample(negative, 1.0, 100.0, 99.0).workMs, 1e-9);
}

/* Where the two waits come from: each has a stamp as the last thing before the other thread can
 * have the frame, and one as the first thing when that thread has it. The two direct ways to the
 * presenter wait for nobody and write neither value. */
TEST(MainWindowGpuPreviewPolicy, AWaitIsMeasuredFromTheHandOverToTheTake)
{
    const QString mw = readRepoFile(QStringLiteral("platform/qt/MainWindow.cpp")).simplified();
    const char *pieces[] = {
        // The window stores the frame for the prepare worker; the copy is over.
        "m_playbackPrepPending.pendingSinceTime = mlv_stage_timing_now(); } "
        "m_playbackPrepCv.notify_one();",
        // The worker has it, before it moves anything.
        "|| m_playbackPrepPendingValid; } ); "
        "if( m_playbackPrepStop.load( std::memory_order_acquire ) ) return; "
        "const double takenTime = mlv_stage_timing_now();",
        "QStringLiteral(\"playback_prep_worker_wait_ms\"), "
        "( takenTime - task.pendingSinceTime ) * 1000.0 );",
        // The worker's result is in the queue, the stale ones are gone.
        "m_playbackPrepInFlight.endLocked(); "
        "m_playbackPrepResults.back().queuedSinceTime = mlv_stage_timing_now(); } "
        "emit playbackPrepResultReady();",
        // The window has it, before it moves anything.
        "if( m_playbackPrepResults.empty() ) return; "
        "const double takenTime = mlv_stage_timing_now(); "
        "result = std::move( m_playbackPrepResults.front() );",
        "QStringLiteral(\"playback_prep_result_wait_ms\"), "
        "( takenTime - result.queuedSinceTime ) * 1000.0 );",
    };
    int at = -1;
    for (const char *piece : pieces)
    {
        const QString text = QString::fromLatin1(piece);
        ASSERT_EQ(1, static_cast<int>(mw.count(text)));
        ASSERT_TRUE(mw.indexOf(text) > at);
        at = mw.indexOf(text);
    }
    ASSERT_EQ(1, static_cast<int>(mw.count(QStringLiteral("\"playback_prep_worker_wait_ms\""))));
    ASSERT_EQ(1, static_cast<int>(mw.count(QStringLiteral("\"playback_prep_result_wait_ms\""))));
}

/* r13, sol on 02690156c, blocker 3: the window shows the Bayer that the recon worker saved,
 * while the draw refused the worker's reconstruction and rebuilt a picture of its own. Who
 * rebuilt the shown picture decides, not who rebuilt that of the draw. */
TEST(MainWindowGpuPreviewPolicy, TheSavedPictureOnTheScreenAnswersForItself)
{
    const char *sources[] = {"cpu16_reconstructed_bayer_fallback", "cuda_amaze_readback_rgb16_fallback"};
    for (const char *source : sources)
    {
        for (const bool savedShown : {false, true})
        {
            for (const bool savedByCuda : {false, true})
            {
                for (const bool drawnByCuda : {false, true})
                {
                    QJsonObject telemetry = textureTelemetry("none", source);
                    telemetry.insert(QStringLiteral("picture_rebuilt_by_cuda"), drawnByCuda);
                    telemetry.insert(QStringLiteral("saved_bayer_rebuilt_by_cuda"), savedByCuda);
                    telemetry.insert(QStringLiteral("saved_bayer_presented"), savedShown);
                    const bool shownByCuda = savedShown ? savedByCuda : drawnByCuda;

                    UnmanagedPlay play;
                    for (int i = 0; i < 14; ++i) play.present(telemetry, 60.0, 60.0);
                    ASSERT_EQ(shownByCuda, play.seen);
                    ASSERT_EQ(shownByCuda ? 1 : 2, play.scale);

                    // Without the device the controller owns the scale, and the frame is no
                    // sample and no end of an interval when CUDA rebuilt what is shown.
                    UnmanagedPlay lost;
                    lost.deviceLost = true;
                    for (int i = 0; i < 14; ++i) lost.present(telemetry, 60.0, 60.0);
                    ASSERT_EQ(shownByCuda ? 1 : 2, lost.scale);
                    ASSERT_EQ(!shownByCuda, lost.lastPresentTime > 0.0);
                }
            }
        }
    }
}

/* The way of that answer: the draw writes the worker's one under a key of its own, and both
 * places of the presenter that can show the saved picture say when they did. One of them can
 * also have taken the worker's own buffer, where the draw made no picture. */
TEST(MainWindowGpuPreviewPolicy, ThePresenterSaysWhenItShowsTheSavedPicture)
{
    const QString draw = functionBodyToBrace(
        readRepoFile(QStringLiteral("platform/qt/RenderFrameThread.cpp")),
        QStringLiteral("void RenderFrameThread::drawFrame(")).simplified();
    ASSERT_EQ(1, static_cast<int>(draw.count(QStringLiteral(
        "slot.stageTimingTelemetry.insert( QStringLiteral(\"saved_bayer_rebuilt_by_cuda\"), "
        "workerRebuiltByCuda );"))));

    const QString present = functionBodyToBrace(
        readRepoFile(QStringLiteral("platform/qt/MainWindow.cpp")),
        QStringLiteral("void MainWindow::presentPlaybackPreparedFrame(")).simplified();
    const int readback = present.indexOf(QStringLiteral(
        "if( framePresentedByViewport ) { readyFrame.stageTimingTelemetry.insert( "
        "QStringLiteral(\"saved_bayer_presented\"), "
        "fallbackBayer16 == task.gpuPlaybackReconTextureBayerFrame ); "
        "texturePresentSource = QStringLiteral(\"cuda_amaze_readback_rgb16_fallback\");"));
    const int saved = present.indexOf(QStringLiteral(
        "task.gpuPlaybackReconTextureBayerFrame, sourceWidth, sourceHeight, "
        "task.gpuPresentationOptions ) ); "
        "const double texturePresentMs = (mlv_stage_timing_now() - texturePresentStart) * 1000.0; "
        "if( framePresentedByViewport ) { readyFrame.stageTimingTelemetry.insert( "
        "QStringLiteral(\"saved_bayer_presented\"), true );"));
    ASSERT_TRUE(readback >= 0);
    ASSERT_TRUE(saved > readback);
    ASSERT_TRUE(present.lastIndexOf(QStringLiteral("finishPresentedFrame(")) > saved);
    ASSERT_EQ(2, static_cast<int>(present.count(QStringLiteral("\"saved_bayer_presented\""))));
}

/* r14, sol on c7a52abac, blocker 1: the recon worker needs workerMs for its Bayer, the draw takes
 * 10 ms for an RGB picture from a cache, and the window shows the Bayer. The draw has taken out
 * the time of the worker, so the saved one has to say it: above 500 ms the interval counts as a
 * pause. Without the saved picture on the screen the worker's time is no work of the frame. */
TEST(MainWindowGpuPreviewPolicy, TheSavedPictureOnTheScreenBringsTheTimeOfItsWorker)
{
    const double period = 1000.0 / 24.0;
    const auto scaleAfter = [period](const QJsonObject &last, double intervalMs)
    {
        UnmanagedPlay play;
        for (int i = 0; i < 13; ++i) play.present(frameTelemetry(false, false), 10.0, period);
        play.present(last, 10.0, intervalMs);
        return play.scale;
    };
    const auto saved = [](double workerMs, bool shown, bool byCuda)
    {
        QJsonObject telemetry = textureTelemetry("none", "cpu16_reconstructed_bayer_fallback");
        telemetry.insert(QStringLiteral("saved_bayer_rebuilt_by_cuda"), byCuda);
        telemetry.insert(QStringLiteral("saved_bayer_recon_worker_ms"), workerMs);
        telemetry.insert(QStringLiteral("saved_bayer_presented"), shown);
        return telemetry;
    };
    // The frame of the key: 9 samples of 10 ms and one of 600 are a mean of 69.
    ASSERT_EQ(2, scaleAfter(saved(600.0, true, false), 600.0));
    ASSERT_NEAR(600.0, mainWindowCpuAutoScaleSample(saved(600.0, true, false), 0.0, 100.0, 99.4).workMs, 1e-9);

    // The same on both sides of the limit for a late frame and of the limit for a pause.
    for (int workerMs = 0; workerMs <= 1500; workerMs += 25)
    {
        const double intervalMs = std::max(static_cast<double>(workerMs), period);
        ASSERT_EQ(workerMs > 2.0 * period ? 2 : 1, scaleAfter(saved(workerMs, true, false), intervalMs));
        ASSERT_EQ(1, scaleAfter(saved(workerMs, false, false), period));
        ASSERT_EQ(1, scaleAfter(saved(workerMs, true, true), intervalMs));
    }

    // The draw was skipped: its frame keeps the worker's time, whichever buffer is shown.
    for (const bool shown : {false, true})
    {
        QJsonObject skipped = saved(600.0, shown, false);
        skipped.insert(QStringLiteral("gpu_playback_recon_texture_present_source"),
                       QStringLiteral("cuda_amaze_readback_rgb16_fallback"));
        skipped.insert(QStringLiteral("cpu_dualiso_recon_worker_ms"), 600.0);
        ASSERT_EQ(2, scaleAfter(skipped, 600.0));
    }
}

/* The way of that time: the draw reads it before it clears the slot, and writes it under a key of
 * its own whatever it takes out. A draw that was skipped counts as one that used the worker's
 * reconstruction, and only after such a draw the AMaZE fallback reads the worker's buffer. */
TEST(MainWindowGpuPreviewPolicy, TheDrawHandsOnTheTimeOfTheSavedPicture)
{
    const QString draw = functionBodyToBrace(
        readRepoFile(QStringLiteral("platform/qt/RenderFrameThread.cpp")),
        QStringLiteral("void RenderFrameThread::drawFrame(")).simplified();
    const int read = draw.indexOf(QStringLiteral(
        "const double workerReconMs = slot.stageTimingTelemetry .value( "
        "QStringLiteral(\"cpu_dualiso_recon_worker_ms\") ).toDouble();"));
    const int written = draw.indexOf(QStringLiteral(
        "slot.stageTimingTelemetry.insert( QStringLiteral(\"saved_bayer_recon_worker_ms\"), "
        "workerReconMs );"));
    ASSERT_TRUE(read >= 0);
    ASSERT_TRUE(draw.indexOf(QStringLiteral("slot.resetMetadata();")) > read);
    ASSERT_TRUE(written > draw.lastIndexOf(QStringLiteral("goto bad_frame_redraw;")));
    ASSERT_TRUE(draw.contains(QStringLiteral(
        "if( skipCpuDebayerForGpuTextureNoReadback ) { "
        "renderConsumedWorkerRecon = decodedRawFrameAlreadyReconned;")));
    ASSERT_TRUE(draw.contains(QStringLiteral(
        "slot.stageTimingTelemetry.insert( "
        "QStringLiteral(\"render_thread_cpu_amaze_debayer_skipped_for_gpu_tex_nr\"), true );")));

    const QString present = functionBodyToBrace(
        readRepoFile(QStringLiteral("platform/qt/MainWindow.cpp")),
        QStringLiteral("void MainWindow::presentPlaybackPreparedFrame(")).simplified();
    ASSERT_TRUE(present.contains(QStringLiteral(
        "const bool cpuAmazeSkippedForGpuTextureNoReadback = telemetryBoolValue( "
        "readyFrame.stageTimingTelemetry, \"render_thread_cpu_amaze_debayer_skipped_for_gpu_tex_nr\" );")));
    ASSERT_TRUE(present.contains(QStringLiteral(
        "&& cpuAmazeSkippedForGpuTextureNoReadback && gpuReconTextureFullResolution ) { "
        "const uint16_t *fallbackBayer16 = nullptr;")));
}

/* r14, sol on c7a52abac, blocker 2: what a session started by environment variables takes as the
 * proof that it has CUDA, and the scale that the next HQ Play of a 3840x2160 clip starts with. On
 * master the flag of the last run sets that latch, and so does every texture of the playback route,
 * also one that the CPU rebuilt. The owner of the scale does not read it. */
TEST(MainWindowGpuPreviewPolicy, TheNextPlayStartsAtTheScaleOfMaster)
{
    const auto startScale = [](PlaybackQualityMode mode, bool latch, int width, int height)
    {
        return playbackQualityScaleFactorForMode(
            mode, /*dualIsoActive*/ true,
            mainWindowCudaPlaybackReconBackendUsable(
                /*cudaSuppressed*/ false, /*sessionDeviceLost*/ false, /*backendDecisionManaged*/ false,
                /*backendDecisionEffectiveCuda*/ false, /*backendProbeCudaUsable*/ false, latch),
            width, height);
    };
    // The frame of the key: a host upload, no CUDA run of the last frame, no validated texture.
    const QJsonObject hostUpload = textureTelemetry("none", "cpu16_reconstructed_bayer_fallback");
    ASSERT_EQ(4, startScale(PlaybackQualityMode::HighQuality,
                            mainWindowCudaReconOfPresentedFrame(hostUpload).playbackRecon, 3840, 2160));

    const char *sources[] = {
        "", "cpu16_reconstructed_bayer_fallback", "cpu16_readback_reconstructed_bayer",
        "cuda_amaze_readback_rgb16_fallback", "cuda_gl_r16_texture", "cuda_gl_r16_texture_failed",
        "gl_compute_rgba16_amaze_texture", "gpu_window_cuda_device_bayer16_rgba16_amaze_texture"};
    for (const char *source : sources)
    {
        for (int bits = 0; bits < 4; ++bits)
        {
            const bool used = (bits & 1) != 0;
            const bool shown = (bits & 2) != 0;
            QJsonObject telemetry = textureTelemetry("none", source);
            telemetry.insert(QStringLiteral("gpu_playback_recon_used"), used);
            telemetry.insert(QStringLiteral("gpu_playback_recon_texture_present_active"), shown);
            const bool latchOfMaster = used || shown;
            const bool latch = mainWindowCudaReconOfPresentedFrame(telemetry).playbackRecon;
            for (const PlaybackQualityMode mode : {PlaybackQualityMode::HighQuality, PlaybackQualityMode::Auto})
            {
                ASSERT_EQ(latchOfMaster ? 4 : 2, startScale(mode, latch, 3840, 2160));
                ASSERT_EQ(latchOfMaster ? 4 : 1, startScale(mode, latch, 1920, 1080));
            }
        }
    }

    // The three callers of before, the start scale among them, ask without the owner's word.
    const QString mw = readRepoFile(QStringLiteral("platform/qt/MainWindow.cpp"));
    ASSERT_EQ(3, static_cast<int>(mw.count(QStringLiteral("cudaPlaybackReconBackendUsable()"))));
    ASSERT_TRUE(functionBodyToBrace(
        mw, QStringLiteral("void MainWindow::seedPlaybackQualityActiveStateForCurrentContext(")).simplified()
            .contains(QStringLiteral("pqMode, dualIsoActive, cudaPlaybackReconBackendUsable(), clipWidth, clipHeight );")));
}

/* r7, adversary 892a2360 A4: the recon worker and the render thread work at the same time.
 * All frames are on time. From x2 the scale goes back to x1 after 28 samples only when the
 * slower side has less than 42 percent of the budget, 17.5 ms. */
TEST(MainWindowGpuPreviewPolicy, TheSlowerSideOfThePipelineIsTheWork)
{
    const double period = 1000.0 / 24.0;
    const auto frame = [](double workerMs)
    {
        QJsonObject telemetry = frameTelemetry(false, false);
        telemetry.insert(QStringLiteral("cpu_dualiso_recon_worker_ms"), workerMs);
        return telemetry;
    };
    for (int workerMs = 0; workerMs <= 35; ++workerMs)
    {
        UnmanagedPlay play(2);
        for (int i = 0; i < 28; ++i) play.present(frame(workerMs), 5.0, period, 5.0);
        ASSERT_EQ(workerMs < 17.5 ? 1 : 2, play.scale);
    }
    // The render thread and the window are one side: 5 and 15 ms are 20.
    UnmanagedPlay slowWindow(2);
    for (int i = 0; i < 28; ++i) slowWindow.present(frame(10.0), 5.0, period, 15.0);
    ASSERT_EQ(2, slowWindow.scale);
    // A worker over the budget is an overload, also while the render is idle.
    UnmanagedPlay slowWorker(2);
    for (int i = 0; i < 14; ++i) slowWorker.present(frame(45.0), 5.0, period, 5.0);
    ASSERT_EQ(4, slowWorker.scale);

    // The worker tells its whole time, and the slot carries it to the window.
    const QString source = readRepoFile(QStringLiteral("platform/qt/RenderFrameThread.cpp"));
    const QString worker = functionBodyToBrace(
        source, QStringLiteral("void RenderFrameThread::reconFrameForWorker(")).simplified();
    const int start = worker.indexOf(QStringLiteral(
        "const double reconStartStageTime = mlv_stage_timing_now();"));
    const int told = worker.indexOf(QStringLiteral(
        "if( !gpuReducedReconRequested ) { slot.stageTimingTelemetry.insert( "
        "QStringLiteral(\"cpu_dualiso_recon_worker_ms\"), mainWindowReconWorkerMsForCpuAutoScale( "
        "reconRequestScale, slot.reducedReconScale, "
        "( mlv_stage_timing_now() - reconStartStageTime ) * 1000.0 ) ); }"));
    ASSERT_TRUE(start >= 0);
    ASSERT_TRUE(worker.indexOf(QStringLiteral("applyLLRawProcObjectWorker(")) > start);
    ASSERT_TRUE(told > worker.lastIndexOf(QStringLiteral("applyLLRawProcObjectWorker(")));
    ASSERT_TRUE(source.contains(QStringLiteral(
        "key.startsWith( QStringLiteral(\"cpu_dualiso_recon_\") )")));
    // r7, adversary 2e221bba A1: a worker frame that the render refused is no work of the
    // picture. The draw takes its time out where it answers who rebuilt the picture.
    const QString draw = functionBodyToBrace(
        source, QStringLiteral("void RenderFrameThread::drawFrame(")).simplified();
    ASSERT_TRUE(draw.contains(QStringLiteral(
        "( renderConsumedWorkerRecon && workerRebuiltByCuda ) || "
        "llrpGetCudaRebuiltPictureCountForCurrentThread() != cudaRebuiltBeforeDraw ); "
        "if( !renderConsumedWorkerRecon ) { slot.stageTimingTelemetry.remove( "
        "QStringLiteral(\"cpu_dualiso_recon_worker_ms\") ); }")));
}

/* r8, adversary 40603556 A4: what the recon worker tells about its time. 0 only where a
 * smaller size was asked for and the full size was rendered: there a coarser scale makes
 * nothing cheaper. */
TEST(MainWindowGpuPreviewPolicy, TheWorkerTellsItsTimeUnlessASmallerSizeWasRefused)
{
    for (const int asked : {1, 2, 4, 8})
    {
        for (const int rendered : {1, 2, 4, 8})
        {
            const double told = asked > 1 && rendered == 1 ? 0.0 : 600.0;
            ASSERT_EQ(told, mainWindowReconWorkerMsForCpuAutoScale(asked, rendered, 600.0));
        }
    }
}

namespace
{

/* One frame of a Dual ISO clip on the CPU: the worker needs workerMs for the full size, and
 * a frame reaches the screen when the slower side is ready. The worker of a clip that is
 * never rendered at a reduced size needs the full time at every scale. */
void presentWorkerFrame(UnmanagedPlay &play, double workerMs, bool reducible)
{
    const int asked = play.scale;
    const int rendered = reducible ? asked : 1;
    const double elapsedMs = workerMs / (rendered * rendered);
    QJsonObject telemetry = frameTelemetry(false, false);
    telemetry.insert(QStringLiteral("cpu_dualiso_recon_worker_ms"),
                     mainWindowReconWorkerMsForCpuAutoScale(asked, rendered, elapsedMs));
    play.present(telemetry, 5.0, std::max(elapsedMs, 1000.0 / 24.0), 5.0);
}

} // namespace

/* r8, adversary 40603556 A4: at x1 the worker needs 600 ms for each frame, and render plus
 * window need 10. The interval of 600 ms is longer than 500 ms and than four frames, so it
 * counts as a pause and says nothing. The same on both sides of that limit. */
TEST(MainWindowGpuPreviewPolicy, ASlowReconWorkerAtFullSizeStepsDown)
{
    for (int workerMs = 100; workerMs <= 1500; workerMs += 50)
    {
        UnmanagedPlay play;
        for (int i = 0; i < 13; ++i) presentWorkerFrame(play, workerMs, /*reducible*/ true);
        ASSERT_EQ(1, play.scale);
        presentWorkerFrame(play, workerMs, /*reducible*/ true);
        ASSERT_EQ(2, play.scale);
    }
}

/* r8: a clip that is never rendered at a reduced size tells its time at x1 only. The scale
 * must come to rest: at most one step up in 3000 frames, and no change after frame 200. */
TEST(MainWindowGpuPreviewPolicy, AClipThatIsNeverReducedComesToRest)
{
    for (int workerMs = 5; workerMs <= 1500; workerMs += workerMs < 100 ? 5 : 50)
    {
        UnmanagedPlay play;
        int stepsUp = 0;
        int lastChange = 0;
        for (int i = 1; i <= 3000; ++i)
        {
            const int before = play.scale;
            presentWorkerFrame(play, workerMs, /*reducible*/ false);
            if (play.scale != before) lastChange = i;
            if (play.scale < before) ++stepsUp;
        }
        ASSERT_TRUE(stepsUp <= 1);
        ASSERT_TRUE(lastChange <= 200);
        // Below 95 percent of the budget nothing moves. An interval that the controller
        // reads misses the budget at every scale. One that it takes for a pause does not.
        const int rest = workerMs < 40 ? 1 : workerMs <= 45 || workerMs > 500 ? 2 : 8;
        ASSERT_EQ(rest, play.scale);
    }
}

/* The other side: a Play that CUDA has no part in keeps its controller, whatever way its
 * pictures reach the screen. The last frame is debayered on the GPU, but the CPU rebuilt its
 * Bayer (r6, adversary c22a937a A1). r14: a texture sets the latch of the session, as on
 * master, and that takes no scale from the controller. */
TEST(MainWindowGpuPreviewPolicy, FramesWithoutCudaLeaveTheScaleToTheCpuController)
{
    const QJsonObject frames[] = {
        QJsonObject(),
        frameTelemetry(false, false),
        textureTelemetry("none", "cpu16_reconstructed_bayer_fallback"),
        textureTelemetry("gl_compute_r16_zero_readback", "gl_compute_rgba16_amaze_texture"),
        textureTelemetry("gl_compute_r16_zero_readback", "gpu_window_gl_compute_rgba16_amaze_texture"),
        textureTelemetry("", ""),
        textureTelemetry("none", "cuda_amaze_readback_rgb16_fallback"),
    };
    for (const QJsonObject &telemetry : frames)
    {
        UnmanagedPlay play;
        for (int i = 0; i < 14; ++i) play.present(telemetry, 60.0, 60.0);
        ASSERT_EQ(telemetry.value(QStringLiteral("gpu_playback_recon_texture_present_active")).toBool(),
                  play.observed);
        ASSERT_FALSE(play.seen);
        ASSERT_EQ(2, play.scale);
    }
}

TEST(MainWindowGpuPreviewPolicy, EveryCudaPlaybackRouteIsSeen)
{
    const QJsonObject frames[] = {
        frameTelemetry(true, true),
        textureTelemetry("retained_device_bayer16", "cuda_retained_device_bayer16_rgba16_amaze_texture"),
        textureTelemetry("direct_device_bayer16", "gpu_window_cuda_device_bayer16_rgba16_amaze_texture"),
        textureTelemetry("gl_r16_bilinear_shader", "cuda_gl_r16_texture"),
    };
    for (const QJsonObject &telemetry : frames)
    {
        UnmanagedPlay play;
        for (int i = 0; i < 14; ++i) play.present(telemetry, 60.0, 60.0);
        ASSERT_TRUE(play.observed);
        ASSERT_TRUE(play.seen);
        ASSERT_EQ(1, play.scale);
    }
    // The export route is not a playback route: it opens nothing but the latch.
    const MainWindowCudaReconOfFrame trusted =
        mainWindowCudaReconOfPresentedFrame(frameTelemetry(false, true));
    ASSERT_FALSE(trusted.playbackRecon);
    ASSERT_TRUE(trusted.anyRecon);
    // The readback fallback presents a Bayer from host memory. Where CUDA rebuilt that Bayer,
    // the frame says so itself.
    QJsonObject fallback = textureTelemetry("none", "cuda_amaze_readback_rgb16_fallback");
    fallback.insert(QStringLiteral("picture_rebuilt_by_cuda"), true);
    ASSERT_TRUE(mainWindowCudaReconOfPresentedFrame(fallback).anyRecon);
    fallback.insert(QStringLiteral("gpu_playback_recon_used"), true);
    ASSERT_TRUE(mainWindowCudaReconOfPresentedFrame(fallback).playbackRecon);
}

TEST(MainWindowGpuPreviewPolicy, ASeenCudaFrameCountsAsUsableWhileTheDeviceLives)
{
    for (int bits = 0; bits < 16; ++bits)
    {
        const bool backendUsable = (bits & 1) != 0;
        const bool seen = (bits & 2) != 0;
        const bool suppressed = (bits & 4) != 0;
        const bool lost = (bits & 8) != 0;
        // Suppressed or lost wins, also over a backendUsable that was read a moment before.
        ASSERT_EQ((backendUsable || seen) && !suppressed && !lost,
                  playbackCudaReconUsableForScaleOwner(backendUsable, seen, suppressed, lost));
    }
}

/* The way of the value: the worker and the render thread each compare the count of their own
 * thread across their own part of the frame, and the worker's answer outlives the reset of
 * the slot. It counts only where the render used the worker's reconstruction. A render that
 * starts over starts its own count. */
TEST(MainWindowGpuPreviewPolicy, ThePictureCarriesThatCudaRebuiltItFromTheWorkerToTheWindow)
{
    const QString source = readRepoFile(QStringLiteral("platform/qt/RenderFrameThread.cpp"));
    const QString worker = functionBodyToBrace(
        source, QStringLiteral("void RenderFrameThread::reconFrameForWorker(")).simplified();
    const int workerBefore = worker.indexOf(QStringLiteral(
        "const uint64_t cudaRebuiltBeforeRecon = llrpGetCudaRebuiltPictureCountForCurrentThread();"));
    const int workerRuns = worker.indexOf(QStringLiteral("applyLLRawProcObjectWorker("));
    const int workerGpuRuns = worker.indexOf(QStringLiteral("mlvDualIsoGpuPreviewScaleReconRun("));
    const int workerNotes = worker.indexOf(QStringLiteral(
        "slot.stageTimingTelemetry.insert( QStringLiteral(\"picture_rebuilt_by_cuda\"), "
        "llrpGetCudaRebuiltPictureCountForCurrentThread() != cudaRebuiltBeforeRecon );"));
    ASSERT_TRUE(workerBefore >= 0);
    ASSERT_TRUE(workerGpuRuns > workerBefore);
    ASSERT_TRUE(workerRuns > workerGpuRuns);
    ASSERT_TRUE(workerNotes > workerRuns);

    const QString draw = functionBodyToBrace(
        source, QStringLiteral("void RenderFrameThread::drawFrame(")).simplified();
    const int drawBefore = draw.indexOf(QStringLiteral(
        " uint64_t cudaRebuiltBeforeDraw = llrpGetCudaRebuiltPictureCountForCurrentThread();"));
    const int workerAnswer = draw.indexOf(QStringLiteral(
        "const bool workerRebuiltByCuda = slot.stageTimingTelemetry .value( "
        "QStringLiteral(\"picture_rebuilt_by_cuda\") ).toBool();"));
    const int reset = draw.indexOf(QStringLiteral("slot.resetMetadata();"));
    const int drawNotes = draw.indexOf(QStringLiteral(
        "slot.stageTimingTelemetry.insert( QStringLiteral(\"picture_rebuilt_by_cuda\"), "
        "( renderConsumedWorkerRecon && workerRebuiltByCuda ) || "
        "llrpGetCudaRebuiltPictureCountForCurrentThread() != cudaRebuiltBeforeDraw );"));
    const int handed = draw.indexOf(QStringLiteral(
        "mlvSetHandedReconRebuiltByCudaForCurrentThread( workerRebuiltByCuda ? 1 : 0 );"));
    ASSERT_TRUE(handed > reset);
    ASSERT_TRUE(draw.indexOf(QStringLiteral("getMlvProcessedFrame8ScaledFromReducedReconnedRaw16(")) > handed);
    ASSERT_TRUE(draw.lastIndexOf(QStringLiteral("getMlvProcessedFrame8ScaledFromReconnedRaw16(")) > handed);
    ASSERT_TRUE(draw.contains(QStringLiteral(
        "cudaRebuiltBeforeDraw = llrpGetCudaRebuiltPictureCountForCurrentThread(); goto bad_frame_redraw;")));
    // r8, adversary 40603556 A2: the same at the two other places where the draw drops what it
    // has and makes the picture again. The GPU debayer that was refused has read a frame of
    // its own, and so has the 8-bit render of the worker's raw frame.
    const QString again = QStringLiteral(
        "cudaRebuiltBeforeDraw = llrpGetCudaRebuiltPictureCountForCurrentThread(); ");
    const int debayerAgain = draw.indexOf(
        QStringLiteral("if ( !renderedDebayeredFrame ) { ") + again);
    ASSERT_TRUE(debayerAgain > draw.lastIndexOf(QStringLiteral("getMlvRawFrameFloat(")));
    ASSERT_TRUE(draw.indexOf(QStringLiteral("debayered16RunInlineReducedRecon(")) > debayerAgain);
    ASSERT_TRUE(draw.indexOf(QStringLiteral("renderDebayered16FromSlot(")) > debayerAgain);
    ASSERT_TRUE(draw.contains(QStringLiteral("if( !renderedFromPhase3Raw ) { ") + again
                              + QStringLiteral("getMlvProcessedFrame8Scaled(")));
    ASSERT_EQ(4, static_cast<int>(draw.count(again)));
    ASSERT_TRUE(drawBefore >= 0);
    ASSERT_TRUE(workerAnswer > drawBefore);
    ASSERT_TRUE(reset > workerAnswer);
    ASSERT_TRUE(drawNotes > draw.lastIndexOf(QStringLiteral("getMlvProcessedFrame8Scaled(")));
    ASSERT_TRUE(drawNotes > draw.lastIndexOf(QStringLiteral("renderDebayered16FromSlot(")));
    ASSERT_EQ(3, static_cast<int>(source.count(QStringLiteral("\"picture_rebuilt_by_cuda\""))));
}

TEST(MainWindowGpuPreviewPolicy, R16AdmissionSeedStateMachineRetriesAfterPlayAndHandlesUnmanagedLaunch)
{
    MainWindowR16AdmissionSeedInputs in;
    in.libraryReady = true;
    in.fileLoaded = true;
    in.playbackActive = false;
    in.automationSession = false;
    in.backendDecisionManaged = false; // Unmanaged CUDA launch (CLI/env flags)
    in.gpuPreviewSurfaceActive = true;
    in.reconRequestedByEnvironment = true;
    in.texturePresentRequestedByEnvironment = true;

    MainWindowR16AdmissionSeedState state;
    ASSERT_EQ(static_cast<int>(R16AmazeTextureAdmissionState::Unknown),
              static_cast<int>(state.admission));
    ASSERT_FALSE(state.seedPending);
    ASSERT_FALSE(state.observedCudaRecon);

    // 1. Paused clip open schedules the seed even on an unmanaged launch before any CUDA frame.
    ASSERT_TRUE(mainWindowScheduleR16AmazeTextureAdmissionSeed(state, in));
    ASSERT_TRUE(state.seedPending);
    // Duplicate schedule while already pending is coalesced.
    ASSERT_FALSE(mainWindowScheduleR16AmazeTextureAdmissionSeed(state, in));

    // 2. Play starts BEFORE the queued callback fires -> callback aborts without burning seed,
    //    clears seedPending, and leaves admission Unknown (failing closed!).
    in.playbackActive = true;
    ASSERT_FALSE(mainWindowBeginR16AmazeTextureAdmissionSeedWorker(state, in));
    ASSERT_FALSE(state.seedPending);
    ASSERT_EQ(static_cast<int>(R16AmazeTextureAdmissionState::Unknown),
              static_cast<int>(state.admission));

    // 3. User pauses -> next pause re-schedules and begins the background R16 probe worker.
    in.playbackActive = false;
    ASSERT_TRUE(mainWindowScheduleR16AmazeTextureAdmissionSeed(state, in));
    ASSERT_TRUE(state.seedPending);
    ASSERT_TRUE(mainWindowBeginR16AmazeTextureAdmissionSeedWorker(state, in));
    ASSERT_TRUE(state.seedPending); // stays pending while background worker runs

    // 4. Worker posts R16 admission back to GUI thread -> transitions to Admitted,
    //    but MUST fail closed on observedCudaRecon for an unmanaged launch!
    //    R16 probe alone (or DLL presence) never proves CUDA playback recon succeeded.
    mainWindowCompleteR16AmazeTextureAdmissionSeed(
        state, /*r16TextureBackendAdmitted*/ true);
    ASSERT_FALSE(state.seedPending);
    ASSERT_FALSE(state.observedCudaRecon);
    ASSERT_EQ(static_cast<int>(R16AmazeTextureAdmissionState::Admitted),
              static_cast<int>(state.admission));
    ASSERT_FALSE(mainWindowCudaPlaybackReconBackendUsable(
        false, false, /*backendDecisionManaged*/ false, false, false,
        state.observedCudaRecon));
    // Once a genuine CUDA playback recon frame is observed in the session -> usable!
    state.observedCudaRecon = true;
    ASSERT_TRUE(mainWindowCudaPlaybackReconBackendUsable(
        false, false, /*backendDecisionManaged*/ false, false, false,
        state.observedCudaRecon));
    // Already resolved -> never re-schedules.
    ASSERT_FALSE(mainWindowScheduleR16AmazeTextureAdmissionSeed(state, in));

    // 5. Managed CUDA launch uses startup probe.cuda == Usable even before any frame,
    //    and records R16 admission (Admitted/Refused) cleanly from the seed worker.
    MainWindowR16AdmissionSeedState managedState;
    MainWindowR16AdmissionSeedInputs managedIn = in;
    managedIn.backendDecisionManaged = true;
    managedIn.backendDecisionEffectiveCuda = true;
    managedIn.backendProbeCudaUsable = true;
    ASSERT_TRUE(mainWindowScheduleR16AmazeTextureAdmissionSeed(managedState, managedIn));
    ASSERT_TRUE(mainWindowBeginR16AmazeTextureAdmissionSeedWorker(managedState, managedIn));
    mainWindowCompleteR16AmazeTextureAdmissionSeed(managedState, false);
    ASSERT_EQ(static_cast<int>(R16AmazeTextureAdmissionState::Refused),
              static_cast<int>(managedState.admission));
    ASSERT_FALSE(managedState.seedPending);
    ASSERT_FALSE(managedState.observedCudaRecon);

    // 6. Managed CPU backend or automation session never schedules seeding.
    MainWindowR16AdmissionSeedState blockedState;
    MainWindowR16AdmissionSeedInputs cpuIn = managedIn;
    cpuIn.backendDecisionEffectiveCuda = false;
    ASSERT_FALSE(mainWindowScheduleR16AmazeTextureAdmissionSeed(blockedState, cpuIn));
    MainWindowR16AdmissionSeedInputs autoIn = managedIn;
    autoIn.automationSession = true;
    ASSERT_FALSE(mainWindowScheduleR16AmazeTextureAdmissionSeed(blockedState, autoIn));

    // 7. Completion preserves a newer live-frame admission that already resolved
    //    while the background seed worker was in flight.
    MainWindowR16AdmissionSeedState liveResolved;
    liveResolved.seedPending = true;
    liveResolved.admission = R16AmazeTextureAdmissionState::Admitted;
    mainWindowCompleteR16AmazeTextureAdmissionSeed(
        liveResolved, /*r16TextureBackendAdmitted*/ false);
    ASSERT_FALSE(liveResolved.seedPending);
    ASSERT_FALSE(liveResolved.observedCudaRecon);
    ASSERT_EQ(static_cast<int>(R16AmazeTextureAdmissionState::Admitted),
              static_cast<int>(liveResolved.admission));

    MainWindowR16AdmissionSeedState liveRefused;
    liveRefused.seedPending = true;
    liveRefused.admission = R16AmazeTextureAdmissionState::Refused;
    mainWindowCompleteR16AmazeTextureAdmissionSeed(liveRefused, true);
    ASSERT_FALSE(liveRefused.seedPending);
    ASSERT_FALSE(liveRefused.observedCudaRecon);
    ASSERT_EQ(static_cast<int>(R16AmazeTextureAdmissionState::Refused),
              static_cast<int>(liveRefused.admission));

    // 8. In-flight frame queued while seedPending == true (so probeRanForRequest == false
    //    and admittedForRequest == false) must NEVER overwrite a completed Admitted seed
    //    with Refused when that frame later presents!
    MainWindowR16AdmissionSeedState raceState;
    ASSERT_TRUE(mainWindowScheduleR16AmazeTextureAdmissionSeed(raceState, managedIn));
    ASSERT_TRUE(mainWindowBeginR16AmazeTextureAdmissionSeedWorker(raceState, managedIn));
    ASSERT_TRUE(raceState.seedPending);
    // Frame queued now records probeRanForRequest=false, admittedForRequest=false.
    const bool inflightProbeRan = false;
    const bool inflightAdmitted = false;
    // Background seed probe completes as Admitted before the in-flight frame presents.
    mainWindowCompleteR16AmazeTextureAdmissionSeed(raceState, /*r16TextureBackendAdmitted*/ true);
    ASSERT_FALSE(raceState.seedPending);
    ASSERT_EQ(static_cast<int>(R16AmazeTextureAdmissionState::Admitted),
              static_cast<int>(raceState.admission));
    // Now the earlier in-flight frame presents: admission MUST stay Admitted!
    mainWindowRecordPresentedR16AmazeTextureAdmission(
        raceState, /*texturePresentRequested*/ true, inflightProbeRan, inflightAdmitted);
    ASSERT_EQ(static_cast<int>(R16AmazeTextureAdmissionState::Admitted),
              static_cast<int>(raceState.admission));
    // A subsequent frame that actually ran the probe and got refused DOES record Refused.
    mainWindowRecordPresentedR16AmazeTextureAdmission(
        raceState, /*texturePresentRequested*/ true, /*probeRanForRequest*/ true,
        /*admittedForRequest*/ false);
    ASSERT_EQ(static_cast<int>(R16AmazeTextureAdmissionState::Refused),
              static_cast<int>(raceState.admission));
    // A frame that did not request texture presentation never modifies admission.
    mainWindowRecordPresentedR16AmazeTextureAdmission(
        raceState, /*texturePresentRequested*/ false, true, true);
    ASSERT_EQ(static_cast<int>(R16AmazeTextureAdmissionState::Refused),
              static_cast<int>(raceState.admission));
}

TEST(MainWindowGpuPreviewPolicy, StalePrePlayOrOlderGenerationFrameNeverTriggersSlowdown)
{
    // Pre-Play retained paused frame (playbackActive == false, serial < floor, older generation):
    // must NOT match current play run, must NOT show SLOW sign, must NOT consume status hint.
    ASSERT_FALSE(mainWindowPresentedFrameBelongsToCurrentPlayRun(
        /*lastPresentedRequestContextValid*/ true,
        /*presentedFramePlaybackActive*/ false,
        /*presentedPresentationGeneration*/ 2,
        /*currentPresentationGeneration*/ 3,
        /*presentedRequestSerial*/ 10,
        /*playRunRequestSerialFloor*/ 11));

    // Frame from an earlier Play run whose serial is below the new Play run's floor -> rejected.
    ASSERT_FALSE(mainWindowPresentedFrameBelongsToCurrentPlayRun(
        true, true, 3, 3, /*presentedRequestSerial*/ 10, /*playRunRequestSerialFloor*/ 11));

    // Frame from an older presentation generation (e.g., before scale/scope toggle) -> rejected.
    ASSERT_FALSE(mainWindowPresentedFrameBelongsToCurrentPlayRun(
        true, true, /*presentedPresentationGeneration*/ 2, /*currentPresentationGeneration*/ 3, 12, 11));

    // Uninitialized generation (0) or invalid context -> rejected.
    ASSERT_FALSE(mainWindowPresentedFrameBelongsToCurrentPlayRun(
        false, true, 3, 3, 11, 11));
    ASSERT_FALSE(mainWindowPresentedFrameBelongsToCurrentPlayRun(
        true, true, 0, 0, 11, 11));

    // Frame 1 of the current Play run in the current presentation generation -> accepted!
    ASSERT_TRUE(mainWindowPresentedFrameBelongsToCurrentPlayRun(
        true, true, 3, 3, 11, 11));

    // Evaluating slowdown with a stale pre-Play frame must stay hidden and leave hint unconsumed.
    const MainWindowGpuPlaybackSlowdownInfo stale = mainWindowEvaluateGpuPlaybackSlowdown(
        GpuPlaybackPipelineStatus::Cpu,
        /*playbackActive*/ true,
        /*presentedFrameFromCurrentPlayRun*/ false,
        /*gpuTextureNoReadbackOtherwiseEligible*/ true,
        /*visibleScopesBlocking*/ true,
        QStringLiteral("Clarity"));
    ASSERT_FALSE(stale.showSlowSign);
    ASSERT_TRUE(stale.slowSignTooltip.isEmpty());
    ASSERT_TRUE(stale.statusBarHint.isEmpty());
    ASSERT_FALSE(mainWindowShouldShowGpuPlaybackSlowdownStatusHint(
        stale, true, true, true, false, false));
}

TEST(MainWindowGpuPreviewPolicy, SlowSignHiddenWhenPausedFullSpeedOrIneligible)
{
    // Paused/stopped frame NEVER shows the SLOW sign, even if GPU RB + scopes/effects.
    const MainWindowGpuPlaybackSlowdownInfo paused = mainWindowEvaluateGpuPlaybackSlowdown(
        GpuPlaybackPipelineStatus::GpuReconReadback,
        /*playbackActive*/ false,
        /*presentedFrameFromCurrentPlayRun*/ true,
        /*gpuTextureNoReadbackOtherwiseEligible*/ true,
        /*visibleScopesBlocking*/ true,
        QStringLiteral("Clarity"));
    ASSERT_FALSE(paused.showSlowSign);
    ASSERT_TRUE(paused.slowSignTooltip.isEmpty());
    ASSERT_TRUE(paused.statusBarHint.isEmpty());

    // Full-speed GPU Tex NR: always hidden even if playing and reason/scope flag supplied.
    const MainWindowGpuPlaybackSlowdownInfo fast = mainWindowEvaluateGpuPlaybackSlowdown(
        GpuPlaybackPipelineStatus::GpuTextureNoReadback,
        /*playbackActive*/ true,
        /*presentedFrameFromCurrentPlayRun*/ true,
        /*gpuTextureNoReadbackOtherwiseEligible*/ true,
        /*visibleScopesBlocking*/ true,
        QStringLiteral("Clarity"));
    ASSERT_FALSE(fast.showSlowSign);
    ASSERT_TRUE(fast.slowSignTooltip.isEmpty());
    ASSERT_TRUE(fast.statusBarHint.isEmpty());

    // Machine/mode not eligible for GPU Tex NR (e.g., CPU backend / no CUDA): never show.
    const MainWindowGpuPlaybackSlowdownInfo ineligible = mainWindowEvaluateGpuPlaybackSlowdown(
        GpuPlaybackPipelineStatus::GpuReconReadback,
        true,
        true,
        /*gpuTextureNoReadbackOtherwiseEligible*/ false,
        true,
        QStringLiteral("Clarity"));
    ASSERT_FALSE(ineligible.showSlowSign);
    ASSERT_TRUE(ineligible.slowSignTooltip.isEmpty());

    // GPU RB with neither scopes nor CPU-only effect blocking: hidden.
    const MainWindowGpuPlaybackSlowdownInfo noReason = mainWindowEvaluateGpuPlaybackSlowdown(
        GpuPlaybackPipelineStatus::GpuReconReadback,
        true,
        true,
        true,
        false,
        QString());
    ASSERT_FALSE(noReason.showSlowSign);
    ASSERT_TRUE(noReason.slowSignTooltip.isEmpty());

    // GPU Preview / GPU Tex RB are not CPU-readback recon or CPU fallback.
    const MainWindowGpuPlaybackSlowdownInfo gpuPreview = mainWindowEvaluateGpuPlaybackSlowdown(
        GpuPlaybackPipelineStatus::GpuPreview,
        true,
        true,
        true,
        true,
        QStringLiteral("Grain"));
    ASSERT_FALSE(gpuPreview.showSlowSign);
}

TEST(MainWindowGpuPreviewPolicy, SlowSignExplainsVisibleScopesForGpuRbAndCpu)
{
    const MainWindowGpuPlaybackSlowdownInfo gpuRb = mainWindowEvaluateGpuPlaybackSlowdown(
        GpuPlaybackPipelineStatus::GpuReconReadback,
        /*playbackActive*/ true,
        /*presentedFrameFromCurrentPlayRun*/ true,
        /*gpuTextureNoReadbackOtherwiseEligible*/ true,
        /*visibleScopesBlocking*/ true,
        QString());
    ASSERT_TRUE(gpuRb.showSlowSign);
    ASSERT_TRUE(gpuRb.limitedByVisibleScopes);
    ASSERT_FALSE(gpuRb.limitedByCpuOnlyEffect);
    ASSERT_TRUE(gpuRb.slowSignTooltip.contains(QStringLiteral("CPU readback active")));
    ASSERT_TRUE(gpuRb.slowSignTooltip.contains(QStringLiteral("Press E")));
    ASSERT_TRUE(gpuRb.slowSignTooltip.contains(QStringLiteral("Playback -> Auto-hide Edit Panel During Playback")));
    ASSERT_TRUE(gpuRb.statusBarHint.contains(QStringLiteral("visible scopes")));
    ASSERT_TRUE(gpuRb.statusBarHint.contains(QStringLiteral("Press E")));
    ASSERT_TRUE(gpuRb.statusBarHint.contains(QStringLiteral("Auto-hide Edit Panel During Playback")));

    const MainWindowGpuPlaybackSlowdownInfo cpu = mainWindowEvaluateGpuPlaybackSlowdown(
        GpuPlaybackPipelineStatus::Cpu,
        /*playbackActive*/ true,
        /*presentedFrameFromCurrentPlayRun*/ true,
        /*gpuTextureNoReadbackOtherwiseEligible*/ true,
        /*visibleScopesBlocking*/ true,
        QString());
    ASSERT_TRUE(cpu.showSlowSign);
    ASSERT_TRUE(cpu.limitedByVisibleScopes);
    ASSERT_FALSE(cpu.limitedByCpuOnlyEffect);
    ASSERT_TRUE(cpu.slowSignTooltip.contains(QStringLiteral("CPU fallback active")));
    ASSERT_TRUE(cpu.slowSignTooltip.contains(QStringLiteral("Press E")));
    ASSERT_TRUE(cpu.slowSignTooltip.contains(QStringLiteral("Playback -> Auto-hide Edit Panel During Playback")));
}

TEST(MainWindowGpuPreviewPolicy, SlowSignNamesSingleAndMultipleSimultaneousEffectsAndScopes)
{
    const char *effects[] = {
        "Clarity",
        "Grain",
        "CA Correction",
        "RBF Denoiser",
        "Filter"
    };
    for (const char *effect : effects)
    {
        const QString reason = QString::fromLatin1(effect);
        const MainWindowGpuPlaybackSlowdownInfo info = mainWindowEvaluateGpuPlaybackSlowdown(
            GpuPlaybackPipelineStatus::GpuReconReadback,
            true,
            true,
            true,
            false,
            reason);
        ASSERT_TRUE(info.showSlowSign);
        ASSERT_FALSE(info.limitedByVisibleScopes);
        ASSERT_TRUE(info.limitedByCpuOnlyEffect);
        ASSERT_QSTR_EQ(reason, info.cpuOnlyEffectReason);
        ASSERT_TRUE(info.slowSignTooltip.contains(QStringLiteral("CPU readback active")));
        ASSERT_TRUE(info.slowSignTooltip.contains(reason + QStringLiteral(" requires CPU processing")));
        ASSERT_TRUE(info.statusBarHint.contains(reason));
    }

    // Multiple simultaneous CPU-only effects: Grain + Clarity both listed together!
    const QString multiReason = mainWindowFormatGpuFallbackEffectsReason(
        QStringList() << QStringLiteral("grain") << QStringLiteral("clarity"));
    ASSERT_QSTR_EQ(QStringLiteral("Grain, Clarity"), multiReason);

    const MainWindowGpuPlaybackSlowdownInfo multiOnly = mainWindowEvaluateGpuPlaybackSlowdown(
        GpuPlaybackPipelineStatus::GpuReconReadback,
        true,
        true,
        true,
        false,
        multiReason);
    ASSERT_TRUE(multiOnly.showSlowSign);
    ASSERT_FALSE(multiOnly.limitedByVisibleScopes);
    ASSERT_TRUE(multiOnly.limitedByCpuOnlyEffect);
    ASSERT_TRUE(multiOnly.slowSignTooltip.contains(QStringLiteral("Grain, Clarity require CPU processing")));
    ASSERT_TRUE(multiOnly.slowSignTooltip.contains(QStringLiteral("Disable them during playback")));
    ASSERT_TRUE(multiOnly.statusBarHint.contains(QStringLiteral("Grain, Clarity")));

    // Scopes + Grain + Clarity all active together: list ALL blockers cleanly!
    const MainWindowGpuPlaybackSlowdownInfo scopesAndMulti = mainWindowEvaluateGpuPlaybackSlowdown(
        GpuPlaybackPipelineStatus::GpuReconReadback,
        true,
        true,
        true,
        true,
        multiReason);
    ASSERT_TRUE(scopesAndMulti.showSlowSign);
    ASSERT_TRUE(scopesAndMulti.limitedByVisibleScopes);
    ASSERT_TRUE(scopesAndMulti.limitedByCpuOnlyEffect);
    ASSERT_TRUE(scopesAndMulti.slowSignTooltip.contains(QStringLiteral("Visible scopes")));
    ASSERT_TRUE(scopesAndMulti.slowSignTooltip.contains(QStringLiteral("Press E")));
    ASSERT_TRUE(scopesAndMulti.slowSignTooltip.contains(QStringLiteral("Playback -> Auto-hide Edit Panel During Playback")));
    ASSERT_TRUE(scopesAndMulti.slowSignTooltip.contains(QStringLiteral("Grain, Clarity")));
    ASSERT_TRUE(scopesAndMulti.statusBarHint.contains(QStringLiteral("visible scopes")));
    ASSERT_TRUE(scopesAndMulti.statusBarHint.contains(QStringLiteral("Grain, Clarity")));
    ASSERT_TRUE(scopesAndMulti.statusBarHint.contains(QStringLiteral("those effects")));
}

TEST(MainWindowGpuPreviewPolicy, FallbackEffectsFormatterCollectsAllStagesAndSimultaneousEdgeRejections)
{
    ASSERT_TRUE(mainWindowFormatGpuFallbackEffectsReason(QStringList()).isEmpty());
    ASSERT_QSTR_EQ(
        QStringLiteral("LUT"),
        mainWindowFormatGpuFallbackEffectsReason(
            QStringList() << QStringLiteral("lut")));
    ASSERT_QSTR_EQ(
        QStringLiteral("Vignette, Highlight Reconstruction, Sharpen"),
        mainWindowFormatGpuFallbackEffectsReason(
            QStringList() << QStringLiteral("vignette")
                          << QStringLiteral("highlight_reconstruction")
                          << QStringLiteral("sharpen")));
    ASSERT_QSTR_EQ(
        QStringLiteral("RBF Denoiser, Grain, CA Correction, Clarity"),
        mainWindowFormatGpuFallbackEffectsReason(
            QStringList() << QStringLiteral("rbf_denoise")
                          << QStringLiteral("grain")
                          << QStringLiteral("ca_correction")
                          << QStringLiteral("clarity")
                          << QStringLiteral("grain")));
    // Simultaneous gradient-mask-missing AND invalid-LUT-cube AND Grain: ALL three preserved!
    ASSERT_QSTR_EQ(
        QStringLiteral("Grain, gradient mask unavailable, LUT enabled but cube unavailable"),
        mainWindowFormatGpuFallbackEffectsReason(
            QStringList() << QStringLiteral("grain"),
            QStringList() << QStringLiteral("gradient mask unavailable")
                          << QStringLiteral("LUT enabled but cube unavailable")));
    // Simultaneous unavailable-mask + invalid-LUT-cube with no refused stages: BOTH preserved!
    ASSERT_QSTR_EQ(
        QStringLiteral("gradient mask unavailable, LUT enabled but cube unavailable"),
        mainWindowFormatGpuFallbackEffectsReason(
            QStringList(),
            QStringList() << QStringLiteral("gradient mask unavailable")
                          << QStringLiteral("LUT enabled but cube unavailable")));

    // Real processingObject_t fixture (heap-allocated: embeds large LUT arrays)
    // activating ALL 4 edge rejections simultaneously alongside a refused shader
    // stage (Grain): ALL 5 must appear in the formatted reason.
    std::unique_ptr<processingObject_t> processing(new processingObject_t());
    std::memset(processing.get(), 0, sizeof(processingObject_t));
    lut_t invalidLut;
    std::memset(&invalidLut, 0, sizeof(invalidLut));
    processing->grainStrength = 10;
    processing->gradient_enable = 1;
    processing->gradient_mask = nullptr;
    processing->lut_on = 1;
    processing->lut = &invalidLut;
    processing->cs_zone.use_cs = 1;
    processing->cs_zone.chroma_blur_radius = 128;
    processing->vignette_strength = 25;
    processing->vignette_mask = nullptr;

    const QStringList collectedExtra =
        mainWindowCollectExtraGpuProcessingFallbackReasons(processing.get());
    ASSERT_EQ(4, static_cast<int>(collectedExtra.size()));
    const QString combined = mainWindowFormatGpuFallbackEffectsReason(
        QStringList() << QStringLiteral("grain"),
        collectedExtra);
    ASSERT_QSTR_EQ(
        QStringLiteral(
            "Grain, gradient mask unavailable, LUT enabled but cube unavailable, "
            "chroma blur radius exceeds 127, vignette mask unavailable"),
        combined);
}

TEST(MainWindowGpuPreviewPolicy, StatusHintIsOncePerSessionDeferredInFullscreenAndSuppressedInAutomation)
{
    const MainWindowGpuPlaybackSlowdownInfo activeSlowdown = mainWindowEvaluateGpuPlaybackSlowdown(
        GpuPlaybackPipelineStatus::GpuReconReadback,
        true,
        true,
        true,
        true,
        QString());
    ASSERT_TRUE(activeSlowdown.showSlowSign);

    // Fullscreen / hidden statusBar: must NOT fire (caller defers without consuming latch).
    ASSERT_FALSE(mainWindowShouldShowGpuPlaybackSlowdownStatusHint(
        activeSlowdown, /*fileLoaded*/ true, /*playbackActive*/ true,
        /*statusBarVisible*/ false, /*automationMode*/ false, /*alreadyShownThisSession*/ false));

    // Once back in windowed mode with statusBar visible -> fires once!
    ASSERT_TRUE(mainWindowShouldShowGpuPlaybackSlowdownStatusHint(
        activeSlowdown, true, true, /*statusBarVisible*/ true, false, false));

    // Once-per-session suppression: never fires a second time.
    ASSERT_FALSE(mainWindowShouldShowGpuPlaybackSlowdownStatusHint(
        activeSlowdown, true, true, true, false, /*alreadyShownThisSession*/ true));

    // Automation suppression (--gui-smoke-playback, --profile-playback, MLVAPP_AUTOPLAY_*).
    ASSERT_FALSE(mainWindowShouldShowGpuPlaybackSlowdownStatusHint(
        activeSlowdown, true, true, true, /*automationMode*/ true, false));

    // Never fires when paused or no clip is loaded.
    ASSERT_FALSE(mainWindowShouldShowGpuPlaybackSlowdownStatusHint(
        activeSlowdown, true, /*playbackActive*/ false, true, false, false));
    ASSERT_FALSE(mainWindowShouldShowGpuPlaybackSlowdownStatusHint(
        activeSlowdown, /*fileLoaded*/ false, true, true, false, false));

    // Never fires when no slowdown applies.
    const MainWindowGpuPlaybackSlowdownInfo fast = mainWindowEvaluateGpuPlaybackSlowdown(
        GpuPlaybackPipelineStatus::GpuTextureNoReadback, true, true, true, false, QString());
    ASSERT_FALSE(mainWindowShouldShowGpuPlaybackSlowdownStatusHint(
        fast, true, true, true, false, false));
}

TEST(MainWindowGpuPreviewPolicy, MainWindowWiringIsLockFreeGenerationSafeAccessibleAndNonModal)
{
    const QString mw = readRepoFile(QStringLiteral("platform/qt/MainWindow.cpp"));

    const QString statusFn = functionBodyToBrace(
        mw,
        QStringLiteral("void MainWindow::presentedGpuPlaybackPipelineStatus("));
    ASSERT_FALSE(statusFn.isEmpty());
    ASSERT_TRUE(statusFn.contains(QStringLiteral("GpuPlaybackPipelineStatus::Cpu")));
    ASSERT_TRUE(statusFn.contains(QStringLiteral("GpuPlaybackPipelineStatus::GpuReconReadback")));

    const QString scopePolicyFn = functionBodyToBrace(
        mw,
        QStringLiteral("MainWindowGpuPreviewPolicyState MainWindow::gpuPreviewPolicyForCurrentScopeState("));
    ASSERT_FALSE(scopePolicyFn.isEmpty());
    ASSERT_TRUE(scopePolicyFn.contains(QStringLiteral("playbackScaleFactorPolicyDecision()")));
    ASSERT_TRUE(scopePolicyFn.contains(QStringLiteral("mainWindowGpuTextureRouteWouldAdmitScaleWithoutBlockers(")));
    ASSERT_FALSE(scopePolicyFn.contains(QStringLiteral("effectivePlaybackScaleFactorForRequest()")));
    ASSERT_FALSE(scopePolicyFn.contains(QStringLiteral("mlvDualIsoGpuPreviewScaleReconPlan")));

    const QString scopeBlockFn = functionBodyToBrace(
        mw,
        QStringLiteral("bool MainWindow::visibleScopesBlockGpuTexturePlayback("));
    ASSERT_FALSE(scopeBlockFn.isEmpty());
    ASSERT_TRUE(scopeBlockFn.contains(QStringLiteral("clipRawCorrectionsAllowGpuTextureNoReadback()")));
    ASSERT_TRUE(scopeBlockFn.contains(QStringLiteral("cudaPlaybackReconBackendUsable()")));
    ASSERT_TRUE(scopeBlockFn.contains(QStringLiteral("mainWindowGpuTextureNoReadbackPresenterAvailable(")));
    ASSERT_TRUE(scopeBlockFn.contains(QStringLiteral("playbackGpuNoReadbackOutputValidationEnabled()")));
    ASSERT_TRUE(scopeBlockFn.contains(QStringLiteral("anyScopeActionChecked")));
    ASSERT_FALSE(scopeBlockFn.contains(QStringLiteral("effectivePlaybackScaleFactorForRequest()")));

    const QString clipRawFn = functionBodyToBrace(
        mw,
        QStringLiteral("bool MainWindow::clipRawCorrectionsAllowGpuTextureNoReadback("));
    ASSERT_FALSE(clipRawFn.isEmpty());
    ASSERT_TRUE(clipRawFn.contains(QStringLiteral("mainWindowClipRawCorrectionsAllowGpuTextureNoReadback(")));
    ASSERT_TRUE(clipRawFn.contains(QStringLiteral("dualIsoPlaybackMean23OverrideDisabledViaEnv()")));
    ASSERT_TRUE(clipRawFn.contains(QStringLiteral("llrpHQDualIso( m_pMlvObject )")));
    ASSERT_TRUE(clipRawFn.contains(QStringLiteral("llrpGetChromaSmoothMode( m_pMlvObject )")));
    ASSERT_TRUE(clipRawFn.contains(QStringLiteral("llrpGetFocusPixelMode( m_pMlvObject )")));
    ASSERT_TRUE(clipRawFn.contains(QStringLiteral("llrpGetBadPixelMode( m_pMlvObject )")));
    ASSERT_FALSE(clipRawFn.contains(QStringLiteral("pthread_mutex_lock")));

    const QString infraFn = functionBodyToBrace(
        mw,
        QStringLiteral("bool MainWindow::gpuTextureNoReadbackInfrastructureEligible("));
    ASSERT_FALSE(infraFn.isEmpty());
    ASSERT_TRUE(infraFn.contains(QStringLiteral("clipRawCorrectionsAllowGpuTextureNoReadback()")));
    ASSERT_TRUE(infraFn.contains(QStringLiteral("playbackGpuNoReadbackOutputValidationEnabled()")));
    ASSERT_TRUE(infraFn.contains(QStringLiteral("mainWindowGpuTextureNoReadbackEligibleForSlowdown(")));

    const QString rft = readRepoFile(QStringLiteral("platform/qt/RenderFrameThread.cpp"));
    ASSERT_TRUE(rft.contains(QStringLiteral("gpu_playback_recon_post_recon_focus_map_ready")));
    ASSERT_TRUE(rft.contains(QStringLiteral("gpu_playback_recon_post_recon_bad_pixel_map_ready")));
    ASSERT_TRUE(infraFn.contains(QStringLiteral("m_r16AdmissionSeedState.admission")));
    ASSERT_TRUE(infraFn.contains(QStringLiteral("playbackScaleFactorPolicyDecision()")));
    ASSERT_TRUE(infraFn.contains(QStringLiteral("mainWindowGpuTextureRouteWouldAdmitScaleWithoutBlockers(")));
    ASSERT_FALSE(infraFn.contains(QStringLiteral("effectivePlaybackScaleFactorForRequest()")));
    ASSERT_FALSE(infraFn.contains(QStringLiteral("mlvDualIsoGpuPreviewScaleReconPlan")));

    const QString schedFn = functionBodyToBrace(
        mw,
        QStringLiteral("void MainWindow::scheduleR16AmazeTextureAdmissionSeedIfNeeded("));
    ASSERT_FALSE(schedFn.isEmpty());
    ASSERT_TRUE(schedFn.contains(QStringLiteral("mainWindowScheduleR16AmazeTextureAdmissionSeed(")));

    // MainWindow-owned QThread worker (never detached std::thread, never touches recon mutex
    // or infers observedCudaRecon from recon DLL presence!)
    // with alive guard + bounded wait(1500) in shutdownR16AdmissionSeedWorker.
    const QString seedFn = functionBodyToBrace(
        mw,
        QStringLiteral("void MainWindow::seedR16AmazeTextureAdmissionIfNeeded("));
    ASSERT_FALSE(seedFn.isEmpty());
    ASSERT_TRUE(seedFn.contains(QStringLiteral("mainWindowBeginR16AmazeTextureAdmissionSeedWorker(")));
    ASSERT_TRUE(seedFn.contains(QStringLiteral("QThread::create(")));
    ASSERT_FALSE(seedFn.contains(QStringLiteral(".detach()")));
    ASSERT_FALSE(seedFn.contains(QStringLiteral("llrpGpuPlaybackReconPreloadBackend")));
    ASSERT_FALSE(seedFn.contains(QStringLiteral("llrpGpuPlaybackReconBackendInstalled")));
    ASSERT_TRUE(seedFn.contains(QStringLiteral("QPointer<MainWindow>")));
    ASSERT_TRUE(seedFn.contains(QStringLiteral("guard->alive")));
    ASSERT_TRUE(seedFn.contains(QStringLiteral("QMetaObject::invokeMethod(")));
    ASSERT_TRUE(seedFn.contains(QStringLiteral("Qt::QueuedConnection")));
    ASSERT_TRUE(seedFn.contains(QStringLiteral("mainWindowCompleteR16AmazeTextureAdmissionSeed(")));
    ASSERT_TRUE(seedFn.contains(QStringLiteral("gpuAmazeDebayerProbeR16TextureBackend(")));

    const QString shutdownFn = functionBodyToBrace(
        mw,
        QStringLiteral("void MainWindow::shutdownR16AdmissionSeedWorker("));
    ASSERT_FALSE(shutdownFn.isEmpty());
    ASSERT_TRUE(shutdownFn.contains(QStringLiteral("m_r16SeedGuard->alive = false;")));
    ASSERT_TRUE(shutdownFn.contains(QStringLiteral("m_r16SeedThread->wait( 1500 )")));
    ASSERT_TRUE(shutdownFn.contains(QStringLiteral("gpuAmazeDebayerSkipRuntimeDestructionOnExit();")));
    const QString dtorFn = functionBodyToBrace(
        mw,
        QStringLiteral("MainWindow::~MainWindow()"));
    ASSERT_FALSE(dtorFn.isEmpty());
    ASSERT_TRUE(dtorFn.contains(QStringLiteral("shutdownR16AdmissionSeedWorker();")));
    ASSERT_TRUE(mw.contains(QStringLiteral("&QCoreApplication::aboutToQuit")));

    // drawFrame and beginPlaybackGpuClockKick skip synchronous R16 mutex waits while seed is in flight,
    // and stamp gpuPlaybackReconAmazeTextureProbeRan so an in-flight unprobed frame cannot overwrite Admitted!
    const QString drawFn = functionBodyToBrace(
        mw,
        QStringLiteral("void MainWindow::drawFrame( bool updateTimecodeLabel )"));
    ASSERT_FALSE(drawFn.isEmpty());
    ASSERT_TRUE(drawFn.contains(QStringLiteral("m_r16AdmissionSeedState.seedPending")));
    ASSERT_TRUE(drawFn.contains(QStringLiteral("requestContext.gpuPlaybackReconAmazeTextureProbeRan = false;")));
    ASSERT_TRUE(drawFn.contains(QStringLiteral("requestContext.gpuPlaybackReconAmazeTextureProbeRan = true;")));
    ASSERT_TRUE(mw.contains(QStringLiteral("mainWindowRecordPresentedR16AmazeTextureAdmission(")));

    const QString kickFn = functionBodyToBrace(
        mw,
        QStringLiteral("void MainWindow::beginPlaybackGpuClockKick()"));
    ASSERT_FALSE(kickFn.isEmpty());
    ASSERT_TRUE(kickFn.contains(QStringLiteral("if( !m_r16AdmissionSeedState.seedPending )")));
    ASSERT_TRUE(kickFn.contains(QStringLiteral("!m_r16AdmissionSeedState.seedPending && gpuAmazeDebayerLiveBackendLoaded()")));

    // liveAmazeTextureRuntime() destroys normally on clean exit (preserving AMaZE summary)
    // and stays immortal ONLY when a background probe timed out or CUDA wedged, while
    // clockKickEnd / resetR16 short-circuit atomically before live.mutex.
    const QString debayer = readRepoFile(QStringLiteral("platform/qt/GpuDebayer.cpp"));
    ASSERT_TRUE(debayer.contains(QStringLiteral("struct LiveAmazeTextureRuntimeHolder")));
    ASSERT_TRUE(debayer.contains(QStringLiteral("g_skipLiveAmazeRuntimeDestruction.load(std::memory_order_acquire)")));
    ASSERT_TRUE(debayer.contains(QStringLiteral("void gpuAmazeDebayerSkipRuntimeDestructionOnExit(void)")));
    const QString kickEndFn = functionBodyToBrace(
        debayer,
        QStringLiteral("GpuAmazeClockKickReport gpuAmazeDebayerClockKickEnd(void)"));
    ASSERT_FALSE(kickEndFn.isEmpty());
    const int kickGuardAt = kickEndFn.indexOf(QStringLiteral("if ( !live.clockKickRunning.load(std::memory_order_acquire) ) return report;"));
    const int kickLockAt = kickEndFn.indexOf(QStringLiteral("QMutexLocker locker(&live.mutex);"));
    ASSERT_TRUE(kickGuardAt >= 0);
    ASSERT_TRUE(kickLockAt > kickGuardAt);
    const QString resetR16Fn = functionBodyToBrace(
        debayer,
        QStringLiteral("void gpuAmazeDebayerResetR16TextureBackendResources(void)"));
    ASSERT_FALSE(resetR16Fn.isEmpty());
    const int resetGuardAt = resetR16Fn.indexOf(QStringLiteral("if ( !live.hasLiveBackend.load(std::memory_order_acquire)"));
    const int resetLockAt = resetR16Fn.indexOf(QStringLiteral("QMutexLocker locker(&live.mutex);"));
    ASSERT_TRUE(resetGuardAt >= 0);
    ASSERT_TRUE(resetLockAt > resetGuardAt);

    // Every teardown/reset/status helper in GpuDebayer.cpp short-circuits before live.mutex.
    const char *guardedLiveFns[] = {
        "void gpuAmazeDebayerResetOffloadRing(void)",
        "bool gpuAmazeDebayerLiveBackendLoaded(void)",
        "GpuAmazeProbeSessionRecord gpuAmazeDebayerProbeSessionRecord(void)",
        "void gpuAmazeDebayerReleaseInputCapture(void)",
        "bool gpuAmazeDebayerWaitDeviceSlot(int slot, quint64 launchSeq)"
    };
    for (const char *sig : guardedLiveFns)
    {
        const QString fn = functionBodyToBrace(debayer, QString::fromLatin1(sig));
        ASSERT_FALSE(fn.isEmpty());
        const int gAt = fn.indexOf(QStringLiteral("if ( !live.hasLiveBackend.load(std::memory_order_acquire) )"));
        const int lAt = fn.indexOf(QStringLiteral("QMutexLocker locker(&live.mutex);"));
        ASSERT_TRUE(gAt >= 0);
        ASSERT_TRUE(lAt > gAt);
    }

    // Lock-free GUI-thread CUDA usability: ZERO llrpGpuPlaybackReconGetBackendInfo* calls!
    const QString usableFn = functionBodyToBrace(
        mw,
        QStringLiteral("bool MainWindow::cudaPlaybackReconBackendUsable("));
    ASSERT_FALSE(usableFn.isEmpty());
    ASSERT_FALSE(usableFn.contains(QStringLiteral("llrpGpuPlaybackReconGetBackendInfo")));
    ASSERT_TRUE(usableFn.contains(QStringLiteral("playback_backend::sessionDecision()")));
    ASSERT_TRUE(usableFn.contains(QStringLiteral("playback_backend::sessionProbe()")));
    ASSERT_TRUE(usableFn.contains(QStringLiteral("m_r16AdmissionSeedState.observedCudaRecon")));
    ASSERT_TRUE(usableFn.contains(QStringLiteral("mainWindowCudaPlaybackReconBackendUsable(")));

    // Stale pre-Play frame protection: checks generation + playbackActive + play-run serial floor!
    const QString evalFn = functionBodyToBrace(
        mw,
        QStringLiteral("MainWindowGpuPlaybackSlowdownInfo MainWindow::evaluateCurrentGpuPlaybackSlowdown("));
    ASSERT_FALSE(evalFn.isEmpty());
    ASSERT_TRUE(evalFn.contains(QStringLiteral("ui->actionPlay->isChecked()")));
    ASSERT_TRUE(evalFn.contains(QStringLiteral("mainWindowPresentedFrameBelongsToCurrentPlayRun(")));
    ASSERT_TRUE(evalFn.contains(QStringLiteral("m_playbackPresentationGeneration.load(")));
    ASSERT_TRUE(evalFn.contains(QStringLiteral("m_currentPlayRunSerialFloor")));

    // Delegates to production collector for all 4 edge rejections alongside refused stages.
    const QString effectFn = functionBodyToBrace(
        mw,
        QStringLiteral("QString MainWindow::activeGpuPreviewProcessingFallbackReason("));
    ASSERT_FALSE(effectFn.isEmpty());
    ASSERT_TRUE(effectFn.contains(QStringLiteral("gpuPreviewProcessingDisplayShaderRefusedStages(")));
    ASSERT_TRUE(effectFn.contains(QStringLiteral("mainWindowCollectExtraGpuProcessingFallbackReasons(")));
    ASSERT_TRUE(effectFn.contains(QStringLiteral("mainWindowFormatGpuFallbackEffectsReason(")));

    const QString scopeWarnFn = functionBodyToBrace(
        mw,
        QStringLiteral("void MainWindow::maybeShowScopePerformanceWarning("));
    ASSERT_FALSE(scopeWarnFn.isEmpty());
    ASSERT_FALSE(scopeWarnFn.contains(QStringLiteral("QMessageBox")));
    ASSERT_TRUE(scopeWarnFn.contains(QStringLiteral("maybeShowGpuPlaybackSlowdownStatusHint")));

    const QString hintFn = functionBodyToBrace(
        mw,
        QStringLiteral("void MainWindow::maybeShowGpuPlaybackSlowdownStatusHint("));
    ASSERT_FALSE(hintFn.isEmpty());
    ASSERT_FALSE(hintFn.contains(QStringLiteral("QMessageBox")));
    ASSERT_TRUE(hintFn.contains(QStringLiteral("statusBar()->isVisible()")));
    ASSERT_TRUE(hintFn.contains(QStringLiteral("!isFullScreen()")));
    ASSERT_TRUE(hintFn.contains(QStringLiteral("mainWindowShouldShowGpuPlaybackSlowdownStatusHint")));
    ASSERT_TRUE(hintFn.contains(QStringLiteral("isAutomationPlaybackSession()")));
    ASSERT_TRUE(hintFn.contains(QStringLiteral("statusBar()->showMessage(")));

    const QString playToggleFn = functionBodyToBrace(
        mw,
        QStringLiteral("void MainWindow::on_actionPlay_toggled(bool checked)"));
    ASSERT_FALSE(playToggleFn.isEmpty());
    ASSERT_TRUE(playToggleFn.contains(QStringLiteral("m_currentPlayRunSerialFloor = m_nextRenderRequestSerial;")));
    ASSERT_TRUE(playToggleFn.contains(QStringLiteral("scheduleR16AmazeTextureAdmissionSeedIfNeeded();")));
    ASSERT_TRUE(playToggleFn.contains(QStringLiteral("updatePlaybackQualityIndicator();")));

    const QString fullscreenFn = functionBodyToBrace(
        mw,
        QStringLiteral("void MainWindow::on_actionFullscreen_triggered( bool checked )"));
    ASSERT_FALSE(fullscreenFn.isEmpty());
    ASSERT_TRUE(fullscreenFn.contains(QStringLiteral("updatePlaybackQualityIndicator();")));

    // Accessibility on m_pPlaybackSlowSignButton: TabFocus + accessibleName.
    ASSERT_TRUE(mw.contains(QStringLiteral("m_pPlaybackSlowSignButton->setFocusPolicy( Qt::TabFocus );")));
    ASSERT_TRUE(mw.contains(QStringLiteral("m_pPlaybackSlowSignButton->setAccessibleName( tr( \"GPU playback slowdown warning\" ) );")));

    const QString indicatorFn = functionBodyToBrace(
        mw,
        QStringLiteral("void MainWindow::updatePlaybackQualityIndicator("));
    ASSERT_FALSE(indicatorFn.isEmpty());
    ASSERT_TRUE(indicatorFn.contains(QStringLiteral("evaluateCurrentGpuPlaybackSlowdown(")));
    ASSERT_TRUE(indicatorFn.contains(QStringLiteral("maybeShowGpuPlaybackSlowdownStatusHint(")));
    ASSERT_TRUE(indicatorFn.contains(QStringLiteral("m_pPlaybackSlowSignButton")));
    ASSERT_TRUE(indicatorFn.contains(QStringLiteral("m_pPlaybackSlowSignAction->setVisible(")));
}

TEST(MainWindowGpuPreviewPolicy, CudaPlaybackAutoEnablesDecodeReconProcessForDefaultQualityModes)
{
    // Fast (0), HighQuality (1), and Auto (2) all auto-arm DecodeReconProcess when CUDA recon
    // is active, so GPU Tex NR works across every user-facing mode without GPU RB fallback.
    ASSERT_TRUE(mainWindowCudaPlaybackAutoEnablesDecodeReconProcess(0, true));
    ASSERT_TRUE(mainWindowCudaPlaybackAutoEnablesDecodeReconProcess(1, true));
    ASSERT_TRUE(mainWindowCudaPlaybackAutoEnablesDecodeReconProcess(2, true));
    ASSERT_FALSE(mainWindowCudaPlaybackAutoEnablesDecodeReconProcess(0, false));
    ASSERT_FALSE(mainWindowCudaPlaybackAutoEnablesDecodeReconProcess(1, false));
    ASSERT_FALSE(mainWindowCudaPlaybackAutoEnablesDecodeReconProcess(2, false));

    const QString mw = readRepoFile(QStringLiteral("platform/qt/MainWindow.cpp"));
    ASSERT_FALSE(mw.contains(QStringLiteral("phase3ModeFor( playbackQualityModeFromInt( m_playbackQualityMode ) )")));
    ASSERT_TRUE(mw.contains(QStringLiteral("effectivePhase3ModeForPlayback( playbackQualityModeFromInt( m_playbackQualityMode ) )")));
    ASSERT_TRUE(mw.contains(QStringLiteral("QToolButton:checked")));
    ASSERT_TRUE(mw.contains(QStringLiteral("actionAutoPlayNext")));
}

TEST(MainWindowGpuPreviewPolicy, StandaloneGpuAmazeTexturePresentReportsGpuTexNr)
{
    MainWindowGpuPreviewPolicyState state;
    state.gpuViewportInstalled = true;
    state.gpuPreviewProcessingEnvironmentRequested = true;
    state.gpuPreviewProcessingCompatible = true;
    state.gpuAmazeDebayerEnvironmentRequested = true;
    state.gpuAmazeDebayerCompatible = true;
    state.gpuAmazeTexturePresentationEnvironmentRequested = true;
    state.renderThreadUsing16BitPreview = true;
    state.renderThreadUsingGpuProcessingPreview = true;
    state.renderThreadUsingGpuAmazeDebayer = true;
    state.renderThreadUsingGpuAmazeTexturePresentation = true;

    // Without standalone AMaZE texture presentation active, falls back to GPU Preview.
    ASSERT_EQ(
        static_cast<int>(GpuPlaybackPipelineStatus::GpuPreview),
        static_cast<int>(mainWindowGpuPlaybackPipelineStatus(state, false, false, false, false)));

    // With standalone AMaZE texture presentation active (non-Dual-ISO zero-readback),
    // status is GpuTextureNoReadback ("GPU Tex NR" / "gpu_texture_no_readback").
    const GpuPlaybackPipelineStatus status =
        mainWindowGpuPlaybackPipelineStatus(state, false, false, false, true);
    ASSERT_EQ(static_cast<int>(GpuPlaybackPipelineStatus::GpuTextureNoReadback),
              static_cast<int>(status));
    ASSERT_QSTR_EQ(QStringLiteral("gpu_texture_no_readback"),
                   QString::fromLatin1(mainWindowGpuPlaybackPipelineStatusToken(status)));
    ASSERT_QSTR_EQ(QStringLiteral("GPU Tex NR"),
                   QString::fromLatin1(mainWindowGpuPlaybackPipelineStatusLabel(status)));
    ASSERT_QSTR_EQ(QStringLiteral("GPU Tex NR"),
                   QString::fromLatin1(mainWindowGpuPlaybackPipelineStatusBadgeLabel(status, state, false)));

    // Dual-ISO recon readback/no-readback precedence remains unchanged when active.
    ASSERT_EQ(
        static_cast<int>(GpuPlaybackPipelineStatus::GpuTextureReadback),
        static_cast<int>(mainWindowGpuPlaybackPipelineStatus(state, true, true, false, true)));
    ASSERT_EQ(
        static_cast<int>(GpuPlaybackPipelineStatus::GpuTextureNoReadback),
        static_cast<int>(mainWindowGpuPlaybackPipelineStatus(state, true, true, true, false)));
}

TEST(MainWindowGpuPreviewPolicy, DefaultPlaybackDebayerUsesAmazeWhenGpuAmazeActiveAndBilinearOnCpu)
{
    // GPU AMaZE active via environment (Auto, not suppressed) -> AMaZE defaults ON.
    ASSERT_TRUE(mainWindowShouldDefaultPlaybackDebayerToAmaze(
        /*gpuAmazeDebayerEnvironmentRequested*/ true,
        /*cudaSuppressed*/ false,
        GpuAmazeDebayerBackendRequest::Auto));
    ASSERT_QSTR_EQ(
        QStringLiteral("amaze"),
        QString::fromLatin1(mainWindowDefaultPlaybackDebayerLabel(
            /*cachingEnabled*/ false, true, false, GpuAmazeDebayerBackendRequest::Auto)));

    // Pure CPU (no GPU AMaZE env) -> Bilinear safe fallback.
    ASSERT_FALSE(mainWindowShouldDefaultPlaybackDebayerToAmaze(
        /*gpuAmazeDebayerEnvironmentRequested*/ false,
        /*cudaSuppressed*/ false,
        GpuAmazeDebayerBackendRequest::Auto));
    ASSERT_QSTR_EQ(
        QStringLiteral("bilinear"),
        QString::fromLatin1(mainWindowDefaultPlaybackDebayerLabel(
            false, false, false, GpuAmazeDebayerBackendRequest::Auto)));

    // CUDA suppressed (safe start / device loss) -> Bilinear safe fallback even if env/Gpu set.
    ASSERT_FALSE(mainWindowShouldDefaultPlaybackDebayerToAmaze(
        true, /*cudaSuppressed*/ true, GpuAmazeDebayerBackendRequest::Auto));
    ASSERT_FALSE(mainWindowShouldDefaultPlaybackDebayerToAmaze(
        true, /*cudaSuppressed*/ true, GpuAmazeDebayerBackendRequest::Gpu));
    ASSERT_QSTR_EQ(
        QStringLiteral("bilinear"),
        QString::fromLatin1(mainWindowDefaultPlaybackDebayerLabel(
            false, true, true, GpuAmazeDebayerBackendRequest::Auto)));

    // Explicit Cpu backend request -> Bilinear even when GPU AMaZE env is set.
    ASSERT_FALSE(mainWindowShouldDefaultPlaybackDebayerToAmaze(
        true, false, GpuAmazeDebayerBackendRequest::Cpu));
    ASSERT_QSTR_EQ(
        QStringLiteral("bilinear"),
        QString::fromLatin1(mainWindowDefaultPlaybackDebayerLabel(
            false, true, false, GpuAmazeDebayerBackendRequest::Cpu)));

    // Explicit Gpu backend request (not suppressed) -> AMaZE.
    ASSERT_TRUE(mainWindowShouldDefaultPlaybackDebayerToAmaze(
        false, false, GpuAmazeDebayerBackendRequest::Gpu));

    // Caching enabled -> always amaze-cached.
    ASSERT_QSTR_EQ(
        QStringLiteral("amaze-cached"),
        QString::fromLatin1(mainWindowDefaultPlaybackDebayerLabel(
            /*cachingEnabled*/ true, false, false, GpuAmazeDebayerBackendRequest::Auto)));
}

TEST(MainWindowGpuPreviewPolicy, StandaloneGpuAmazeZeroReadbackWiringPinned)
{
    const QString mw = readRepoFile(QStringLiteral("platform/qt/MainWindow.cpp"));
    const QString win = readRepoFile(QStringLiteral("platform/qt/GpuDisplayWindow.cpp"));

    // MainWindow::presentedGpuPlaybackPipelineStatus passes gpu_amaze_texture_present_active.
    const QString statusFn = functionBodyToBrace(
        mw,
        QStringLiteral("void MainWindow::presentedGpuPlaybackPipelineStatus("));
    ASSERT_FALSE(statusFn.isEmpty());
    ASSERT_TRUE(statusFn.contains(QStringLiteral("\"gpu_amaze_texture_present_active\"")));

    // MainWindow default debayer uses mainWindowDefaultPlaybackDebayerLabel in both readSettings and profile setup.
    ASSERT_TRUE(mw.contains(QStringLiteral("mainWindowDefaultPlaybackDebayerLabel(")));

    // MainWindow standalone AMaZE texture present updates tail timing / A-V handoff when GpuDisplayWindow is active.
    ASSERT_TRUE(mw.contains(QStringLiteral("GpuDisplayWindow::presentAmazePostWbTextureIfActive(")));
    ASSERT_TRUE(mw.contains(QStringLiteral("m_lastPresentTailTiming = GpuDisplayWindow::lastPresentTailTimingIfActive();")));

    // GpuDisplayWindow::setPresentedAmazePostWbTexture records tail timing and swap telemetry matching recon.
    const QString setAmazeFn = functionBodyToBrace(
        win,
        QStringLiteral("bool GpuDisplayWindow::setPresentedAmazePostWbTexture("));
    ASSERT_FALSE(setAmazeFn.isEmpty());
    ASSERT_TRUE(setAmazeFn.contains(QStringLiteral("m_tailWindow.open(")));
    ASSERT_TRUE(setAmazeFn.contains(QStringLiteral("noteSwapCall(swapCallMs);")));
    ASSERT_TRUE(setAmazeFn.contains(QStringLiteral("m_lastPresentTailTiming.painted = true;")));
}
