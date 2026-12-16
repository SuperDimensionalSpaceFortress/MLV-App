#include "../common/minitest.h"
#include "../common/repo_paths.h"

#include "../../platform/qt/GpuGlComputeContext.h"
#include "../../platform/qt/GpuGlComputeRecon.h"
#include "../../platform/qt/GpuGlComputeAmaze.h"
#include "../../platform/qt/PlaybackBackend.h"

#include <QFile>
#include <QRegularExpression>
#include <QString>

#include <cstring>
#include <set>
#include <string>

TEST(GlComputeRecon, TileBatchFitsTheShaderStorageBlock)
{
    ASSERT_FALSE(GpuGlComputeRecon::storageSupported(10, 16));
    ASSERT_FALSE(GpuGlComputeRecon::storageSupported(16, 10));
    ASSERT_TRUE(GpuGlComputeRecon::storageSupported(11, 11));
    constexpr qint64 tileBytes = 13 * 1024 * 1024;
    ASSERT_EQ(0, GpuGlComputeAmaze::blockLimitedTiles(-1));
    ASSERT_EQ(0, GpuGlComputeAmaze::blockLimitedTiles(tileBytes - 1));
    ASSERT_EQ(1, GpuGlComputeAmaze::blockLimitedTiles(tileBytes));
    ASSERT_EQ(9, GpuGlComputeAmaze::blockLimitedTiles(128 * 1024 * 1024));
    ASSERT_EQ(23, GpuGlComputeAmaze::blockLimitedTiles(24 * tileBytes - 1));
    ASSERT_EQ(24, GpuGlComputeAmaze::blockLimitedTiles(1LL << 36));
}

namespace
{
QString readRepoText(const char *relativePath)
{
    QFile file(repo_file_path(QString::fromLatin1(relativePath)));
    if (!file.open(QIODevice::ReadOnly | QIODevice::Text))
    {
        return QString();
    }
    return QString::fromUtf8(file.readAll());
}
} // namespace

TEST(GlComputeRecon, AllShadersHaveValidGlsl430ComputeStructure)
{
    const auto &specs = GpuGlComputeRecon::shaderSpecs();
    ASSERT_EQ(specs.size(), static_cast<size_t>(19));

    std::set<std::string> names;
    bool checkedConvert16 = false;
    bool checkedNotch = false;

    for (const auto &spec : specs)
    {
        ASSERT_TRUE(spec.name != nullptr && spec.name[0] != '\0');
        ASSERT_TRUE(spec.source != nullptr && spec.source[0] != '\0');
        names.insert(std::string(spec.name));

        const QString src = QString::fromUtf8(spec.source).trimmed();
        ASSERT_TRUE(src.startsWith(QStringLiteral("#version 430")));
        ASSERT_TRUE(src.contains(QStringLiteral("layout(local_size_x = 16, local_size_y = 16")));
        ASSERT_TRUE(src.contains(QStringLiteral("void main()")));

        // GLSL 4.30 section 3.6. A reserved identifier such as "packed" can
        // otherwise pass the C++ suite and fail only on the first GPU frame.
        static const QRegularExpression comments(QStringLiteral(R"(//[^\n]*|/\*[\s\S]*?\*/)"));
        static const QRegularExpression reserved(QStringLiteral(
            R"(\b(common|partition|active|asm|class|union|enum|typedef|template|this|packed|resource|goto|inline|noinline|public|static|extern|external|interface|long|short|half|fixed|unsigned|superp|input|output|hvec[234]|fvec[234]|sampler3DRect|filter|sizeof|cast|namespace|using)\b)"));
        ASSERT_TRUE(reserved.isValid() && comments.isValid());
        ASSERT_FALSE(reserved.match(QString(src).replace(comments, " ")).hasMatch());

        // Ensure no untranslated CUDA keywords remain.
        ASSERT_FALSE(src.contains(QStringLiteral("__global__")));
        ASSERT_FALSE(src.contains(QStringLiteral("__device__")));
        ASSERT_FALSE(src.contains(QStringLiteral("__shared__")));
        ASSERT_FALSE(src.contains(QStringLiteral("__syncthreads")));
        ASSERT_FALSE(src.contains(QStringLiteral("blockIdx")));
        ASSERT_FALSE(src.contains(QStringLiteral("threadIdx")));
        ASSERT_FALSE(src.contains(QStringLiteral("fabsf")));
        ASSERT_FALSE(src.contains(QStringLiteral("fminf")));

        if (std::strcmp(spec.name, "k_convert16") == 0)
        {
            ASSERT_TRUE(src.contains(QStringLiteral("r16")));
            ASSERT_TRUE(src.contains(QStringLiteral("imageStore")));
            checkedConvert16 = true;
        }
        else if (std::strcmp(spec.name, "k_reduced_iso_period_notch") == 0)
        {
            ASSERT_TRUE(src.contains(QStringLiteral("r16")));
            ASSERT_TRUE(src.contains(QStringLiteral("imageStore")));
            checkedNotch = true;
        }
    }

    ASSERT_EQ(names.size(), specs.size());
    ASSERT_TRUE(names.count("k_promote_match") == 1);
    ASSERT_TRUE(names.count("k_mean23") == 1);
    ASSERT_TRUE(names.count("k_border_toprows") == 1);
    ASSERT_TRUE(names.count("k_border_botrows") == 1);
    ASSERT_TRUE(names.count("k_border_cols") == 1);
    ASSERT_TRUE(names.count("k_chroma_smooth_2x2") == 1);
    ASSERT_TRUE(names.count("k_fullres") == 1);
    ASSERT_TRUE(names.count("k_fullres_phase_balance") == 1);
    ASSERT_TRUE(names.count("k_mix_halfres") == 1);
    ASSERT_TRUE(names.count("k_alias_init") == 1);
    ASSERT_TRUE(names.count("k_alias_rank") == 1);
    ASSERT_TRUE(names.count("k_alias_gauss") == 1);
    ASSERT_TRUE(names.count("k_alias_gray") == 1);
    ASSERT_TRUE(names.count("k_over_mark") == 1);
    ASSERT_TRUE(names.count("k_over_bordercopy") == 1);
    ASSERT_TRUE(names.count("k_over_blur") == 1);
    ASSERT_TRUE(names.count("k_final_blend") == 1);
    ASSERT_TRUE(checkedConvert16);
    ASSERT_TRUE(checkedNotch);
}

TEST(GlComputeRecon, RunFailsClosedOnNullInputOrUnreadyContext)
{
    GpuGlComputeContext ctx;
    GpuGlComputeRecon recon;
    QString reason;
    ASSERT_FALSE(recon.ensurePrograms(ctx, &reason));
    ASSERT_FALSE(reason.isEmpty());

    llrpGpuPlaybackReconState_t state;
    std::memset(&state, 0, sizeof(state));
    ASSERT_FALSE(recon.runToR16GlTexture(ctx, nullptr, 0, &state, 0, nullptr, &reason));
    ASSERT_FALSE(reason.isEmpty());
}

TEST(GlComputeRecon, ProjectAndPipelineWiringPresent)
{
    const QString mlvPro = readRepoText("platform/qt/MLVApp.pro");
    ASSERT_FALSE(mlvPro.isEmpty());
    ASSERT_TRUE(mlvPro.contains(QStringLiteral("GpuGlComputeRecon.cpp")));
    ASSERT_TRUE(mlvPro.contains(QStringLiteral("GpuGlComputeRecon.h")));

    const QString winH = readRepoText("platform/qt/GpuDisplayWindow.h");
    ASSERT_FALSE(winH.isEmpty());
    ASSERT_TRUE(winH.contains(QStringLiteral("GpuGlComputeRecon.h")));
    ASSERT_TRUE(winH.contains(QStringLiteral("m_glComputeRecon")));

    const QString winCpp = readRepoText("platform/qt/GpuDisplayWindow.cpp");
    ASSERT_FALSE(winCpp.isEmpty());
    ASSERT_TRUE(winCpp.contains(QStringLiteral("m_glComputeRecon.runToR16GlTexture(")));
    ASSERT_TRUE(winCpp.contains(QStringLiteral("m_glComputeRecon.ensurePrograms(")));
    ASSERT_TRUE(winCpp.contains(QStringLiteral("m_glComputeRecon.cleanup(m_glComputeContext)")));
    ASSERT_TRUE(winCpp.contains(QStringLiteral("gl_compute_r16_zero_readback")));
    // Both the prewarmed pair and the fresh reconstruction source have
    // one level. They cannot use the default mipmap minification filter.
    for (const char *texture : { "warmInput", "warmOutput", "m_gpuReconSourceTexture" })
    {
        const QString setup = QString::fromLatin1(texture)
            + QStringLiteral("->setMinMagFilters(QOpenGLTexture::Nearest, QOpenGLTexture::Nearest)");
        ASSERT_TRUE(winCpp.contains(setup));
    }

    ASSERT_EQ(5, int(winCpp.count(QStringLiteral("playback_backend::useOpenGlCompute("))));
    ASSERT_FALSE(winCpp.contains(QStringLiteral("|| llrpGpuCudaSuppressed() != 0")));
    ASSERT_TRUE(winCpp.contains(QStringLiteral("playback_backend::openGlComputeReconEligible(")));

    const QString mwCpp = readRepoText("platform/qt/MainWindow.cpp");
    ASSERT_FALSE(mwCpp.isEmpty());
    const int retry = mwCpp.indexOf(QStringLiteral("GpuDisplayWindow::refuseComputeAfterFailedPresent()"));
    ASSERT_TRUE(retry >= 0);
    const auto retryBody = mwCpp.mid(retry).section(QLatin1Char('}'), 0, 0);
    ASSERT_TRUE(retryBody.contains(QStringLiteral("m_playbackRedrawAfterResize = true;")));
    ASSERT_TRUE(retryBody.contains(QStringLiteral("m_frameChanged = true;")));
    ASSERT_TRUE(winCpp.contains(QStringLiteral("!ok || (useGl43Compute && llrpGpuCudaSuppressed())")));
    ASSERT_TRUE(winCpp.contains(QStringLiteral("|| computeSuppressed;")));
    const int submit = winCpp.indexOf(QStringLiteral("if (useGl43ComputeRecon) timing->total_ms"));
    ASSERT_TRUE(submit >= 0);
    ASSERT_TRUE(winCpp.mid(submit, 210).contains(QStringLiteral("timing->host_gap_ms = timing->wall_ms - timing->total_ms;")));
    ASSERT_TRUE(mwCpp.contains(QStringLiteral("GpuDisplayWindow::supportsGl43ComputeIfActive()")));

    const QString rftCpp = readRepoText("platform/qt/RenderFrameThread.cpp");
    ASSERT_FALSE(rftCpp.isEmpty());
    ASSERT_TRUE(rftCpp.contains(QStringLiteral("gl_compute_r16_pending")));
}

TEST(PlaybackBackendPolicy, OpenGlComputeReconGatingRejectsBelow43SoftwareCoreSuppressedAndShaderFailure)
{
    ASSERT_TRUE(playback_backend::openGlComputeReconEligible(4, 3, false, false, true, false));
    ASSERT_TRUE(playback_backend::openGlComputeReconEligible(4, 6, false, false, true, false));
    ASSERT_EQ(std::string(playback_backend::openGlComputeReconRefusalReason(4, 3, false, false, true, false)),
              std::string(""));

    ASSERT_FALSE(playback_backend::openGlComputeReconEligible(4, 2, false, false, true, false));
    ASSERT_EQ(std::string(playback_backend::openGlComputeReconRefusalReason(4, 2, false, false, true, false)),
              std::string("opengl_below_4_3"));

    ASSERT_FALSE(playback_backend::openGlComputeReconEligible(4, 6, true, false, true, false));
    ASSERT_EQ(std::string(playback_backend::openGlComputeReconRefusalReason(4, 6, true, false, true, false)),
              std::string("software_renderer"));

    ASSERT_FALSE(playback_backend::openGlComputeReconEligible(4, 6, false, true, true, false));
    ASSERT_EQ(std::string(playback_backend::openGlComputeReconRefusalReason(4, 6, false, true, true, false)),
              std::string("gpu_suppressed"));

    ASSERT_FALSE(playback_backend::openGlComputeReconEligible(4, 6, false, false, false, false));
    ASSERT_EQ(std::string(playback_backend::openGlComputeReconRefusalReason(4, 6, false, false, false, false)),
              std::string("shader_compile_failed"));

    ASSERT_FALSE(playback_backend::openGlComputeReconEligible(4, 6, false, false, true, true));
    ASSERT_EQ(std::string(playback_backend::openGlComputeReconRefusalReason(4, 6, false, false, true, true)),
              std::string("core_profile_unsupported"));
}

TEST(GlComputeRecon, ReadbackAndSwapObserveCompletedWork)
{
    const auto ctx = readRepoText("platform/qt/GpuGlComputeContext.cpp");
    ASSERT_TRUE(ctx.section("void GpuGlComputeContext::memoryBarrierImage()", 1, 1)
                      .section("}", 0, 0).contains("GL_TEXTURE_UPDATE_BARRIER_BIT"));
    const auto win = readRepoText("platform/qt/GpuDisplayWindow.cpp");
    const int swap = win.indexOf("glContext->swapBuffers(win);");
    const int check = win.indexOf("win->manualPaintReadyForSwap()", swap);
    ASSERT_TRUE(swap > 0 && check > swap && check < win.indexOf("win->noteRealSwap(win->m_lastPresentTailTiming.swap_return_stage_time)", swap));
    const int draw = win.indexOf("glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);", win.indexOf("void GpuDisplayWindow::paintGL()"));
    const int error = win.indexOf("glGetError()", draw);
    ASSERT_TRUE(draw > 0 && error > draw && error < win.indexOf("m_texturePresentationActive = true;", draw));
}

TEST(GlComputeRecon, ExplicitEmptyAndFalseAreOffInAllStages)
{
    ASSERT_FALSE(llrpPlaybackValidationRequested(nullptr));
    ASSERT_TRUE(llrpPlaybackRouteRequested("true"));
    ASSERT_TRUE(llrpPlaybackRouteRequested("on"));
    ASSERT_FALSE(llrpPlaybackRouteRequested(" Off "));
    ASSERT_FALSE(llrpPlaybackRouteRequested("FALSE"));
    for (const char *flag : {"", " ", "0", "False", "false", "FALSE", " FaLsE ", "OFF", " off "})
        ASSERT_FALSE(llrpPlaybackValidationRequested(flag));
    for (const char *flag : {"1", " 1 ", "\t1\r\n", "\v1\f"})
        ASSERT_TRUE(llrpPlaybackValidationRequested(flag));
    for (const char *flag : {"trueish", "no", "01", "1x", "+1", "2", "1 1", "true", "on"})
        ASSERT_FALSE(llrpPlaybackValidationRequested(flag));
    const auto main = readRepoText("platform/qt/MainWindow.cpp");
    const auto worker = readRepoText("platform/qt/RenderFrameThread.cpp");
    ASSERT_TRUE(main.contains("!qEnvironmentVariableIsSet(\"MLVAPP_GPU_PLAYBACK_RECON\")"));
    ASSERT_TRUE(main.contains("!qEnvironmentVariableIsSet(\"MLVAPP_EXPERIMENTAL_GPU_PLAYBACK_RECON_TEXTURE_PRESENT\")"));
    for (const auto &source : {main, worker, readRepoText("src/mlv/llrawproc/llrawproc.c")})
        ASSERT_TRUE(source.contains("llrpPlaybackValidationRequested("));
}

TEST(GlComputeRecon, NoTimerIsNotAZeroDuration)
{
    const auto win = readRepoText("platform/qt/GpuDisplayWindow.cpp");
    ASSERT_TRUE(win.contains("setupTiming.amaze_kernel_ms = -1.0;"));
    ASSERT_TRUE(win.contains("setupTiming.amaze_download_ms = -1.0;"));
}

TEST(GlComputeRecon, RefuseInvalidLinePhasesAndSoftwareProbe)
{
    ASSERT_TRUE(readRepoText("platform/qt/GpuGlComputeRecon.cpp").contains("state->is_bright[i + 2]"));
    ASSERT_FALSE(readRepoText("tools/gpu/gl-recon-parity/main.cpp").contains("ctx.initialize(&context, renderer, false"));
}

TEST(GlComputeRecon, ManualSwapsDeferCreditUntilAfterSuppressionChecks)
{
    const auto src = readRepoText("platform/qt/GpuDisplayWindow.cpp");
    ASSERT_EQ(4, int(src.count("OffscreenPaintScope offscreen;")));
    ASSERT_EQ(2, int(src.count("if ( !manualPaintReadyForSwap() )")));
    ASSERT_EQ(2, int(src.count("if ( !win->manualPaintReadyForSwap() )")));
    ASSERT_EQ(2, int(src.count("const bool credited = creditManualSwap(m_lastPresentTailTiming.swap_return_stage_time);")));
    ASSERT_TRUE(src.contains("if ( playback_paint_credit::paintIsComposed() )"));
}

TEST(GlComputeRecon, ValidationKeepsIndependentFullSizeInputs)
{
    const auto worker = readRepoText("platform/qt/RenderFrameThread.cpp");
    ASSERT_TRUE(worker.contains("validateGlRecon && !slot.reducedReconOnGpu"));
    ASSERT_TRUE(worker.contains("allowGpuPlaybackReconTexturePrepareOnly || validateGlRecon"));
    ASSERT_TRUE(readRepoText("src/mlv/llrawproc/llrawproc.c").contains(
        "|| llrawproc_gpu_playback_recon_output_validation_enabled())"));
}

TEST(GlComputeRecon, QtPaintCreditsComputeOnlyAfterTheNativeSwap)
{
    const auto win = readRepoText("platform/qt/GpuDisplayWindow.cpp");
    ASSERT_TRUE(win.contains("&GpuDisplayWindow::recordQtFrameSwap"));
    const auto callback = win.section("void GpuDisplayWindow::recordQtFrameSwap()", 1, 1)
        .section("GpuDisplayWindow::~GpuDisplayWindow()", 0, 0);
    const int timestamp = callback.indexOf("mlv_stage_timing_now()");
    const int creditAt = callback.indexOf("finishQtComputeSwap(swapReturnStageTime)");
    ASSERT_TRUE(timestamp >= 0);
    ASSERT_TRUE(creditAt > timestamp);
    ASSERT_TRUE(callback.indexOf("noteRealSwap(swapReturnStageTime)") > creditAt);
    ASSERT_TRUE(win.contains("if (!m_qtComputePaintPending)"));
    const auto credit = win.section("bool GpuDisplayWindow::creditManualSwap(double swapReturnStageTime)", 1, 1)
        .section("void GpuDisplayWindow::finishQtComputeSwap(double swapReturnStageTime)", 0, 0);
    ASSERT_TRUE(credit.contains("m_textureFromGpuRecon && m_textureFromOpenGlRecon"));
    ASSERT_TRUE(credit.contains("GpuWindowSwapTelemetryPolicy::isNewFrameSwap("));
    ASSERT_TRUE(credit.contains("notePainted(m_presentedSerial, swapReturnStageTime)"));
    ASSERT_TRUE(win.contains("m_qtComputePaintPending = (playback_backend::openGlComputeRequested() || m_textureFromOpenGlRecon)"));
    ASSERT_TRUE(win.contains("if (g_swapTelemetrySessionActive && presentingReconTexture) g_openGlPresentFailed = true;"));
    ASSERT_TRUE(win.contains("g_openGlPresentFailed = false;"));
    const auto draw = win.section("void GpuDisplayWindow::paintGL()", 1, 1);
    const int error = draw.indexOf("if (playback_backend::openGlComputeRequested()\n        && (glGetError() != GL_NO_ERROR");
    const int submit = draw.indexOf("glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);");
    ASSERT_TRUE(submit >= 0 && error > submit);
    ASSERT_TRUE(draw.mid(error).startsWith(
        "if (playback_backend::openGlComputeRequested()\n        && (glGetError() != GL_NO_ERROR || (presentingReconTexture && llrpGpuCudaSuppressed())))\n    {"));
    ASSERT_TRUE(draw.indexOf("const GLenum error = glGetError();") >= 0);
    const int targetCheck = draw.indexOf("ready = glGetError() == GL_NO_ERROR && drawn != GL_NONE\n"
                                         "                && static_cast<GLuint>(bound) == defaultFramebufferObject();");
    ASSERT_TRUE(targetCheck >= 0 && targetCheck < submit);
    const int drop = draw.indexOf("scheduleFailClosedToCpuView();", error);
    const int stop = draw.indexOf("return;", drop);
    ASSERT_TRUE(drop > error && stop > drop && stop < draw.indexOf("m_texturePresentationActive = true;"));
    const int ready = credit.indexOf("if (!manualPaintReadyForSwap()) return false;");
    ASSERT_TRUE(ready >= 0);
    ASSERT_TRUE(credit.indexOf("++g_openGlReconSwaps") > ready);
    ASSERT_TRUE(win.contains("if (computeSuppressed)\n    {\n        clearPresented();\n        scheduleFailClosedToCpuView();"));
}

TEST(GlComputeRecon, AudioFenceRequiresTheSwappedSerial)
{
    const auto main = readRepoText("platform/qt/MainWindow.cpp");
    ASSERT_TRUE(main.contains("GpuDisplayWindow::paintPendingForSerialIfActive(m_lastDisplayedPlaybackSerial)"));
    ASSERT_TRUE(main.contains("m_deferredGlAudioSerial = m_lastDisplayedPlaybackSerial"));
    const auto fence = main.section("void MainWindow::noteAvSyncPainted(", 1, 1).section("double paintReportMs", 0, 0);
    ASSERT_TRUE(fence.contains("swapStageTime > 0.0"));
    ASSERT_TRUE(fence.contains("m_lastPlaybackPresentEndStageTime = swapStageTime;"));
    ASSERT_TRUE(fence.contains("serial == m_deferredGlAudioSerial"));
    ASSERT_TRUE(fence.contains("serial == m_lastDisplayedPlaybackSerial"));
    ASSERT_TRUE(fence.contains("m_deferredGlAudioFrame == m_lastDisplayedPlaybackFrame"));
    ASSERT_TRUE(fence.contains("syncAudioAtPresentation(m_deferredGlAudioFrame, false)"));
    ASSERT_FALSE(main.contains("completeOpenGlPaintForAudio("));
    const auto win = readRepoText("platform/qt/GpuDisplayWindow.cpp");
    ASSERT_EQ(2, int(win.count("framebuffer.bindWindow(*this)")));
    ASSERT_TRUE(win.contains("GpuPixelPackScope pack"));
    ASSERT_EQ(6, int(main.count("effectivePreviewRequest(m_gpuPreviewProcessingBackendRequest)")));
}

TEST(GlComputeRecon, PromotionKeepsTheMatchingFactorAtCpuPrecision)
{
    const auto recon = readRepoText("platform/qt/GpuGlComputeRecon.cpp");
    ASSERT_TRUE(recon.contains("packDouble2x32(uFactorBits)"));
    ASSERT_TRUE(recon.contains("precise double matched"));
    ASSERT_FALSE(recon.contains("uniform float uFactor;"));
}

TEST(GlComputeRecon, DiagnosticBackendIsOnlyUsedForTheGlProbe)
{
    const auto main = readRepoText("platform/qt/MainWindow.cpp");
    ASSERT_EQ(2, int(main.count("playbackReconDiagnosticBackend()")));
    const auto eligibility = main.section("if( playback_recon_eligibility_diag_requested_by_environment() )", 1, 1);
    ASSERT_TRUE(eligibility.contains("if (!playback_backend::openGlComputeRequested())\n            llrpGpuPlaybackReconGetBackendInfo(&backendInfo);"));
    ASSERT_TRUE(eligibility.contains("cuda_backend_available=%22"));
}

TEST(GlComputeRecon, ReusableSlotsDoNotExposeStaleHostPixelsOnComputeOnlyFrames)
{
    const auto worker = readRepoText("platform/qt/RenderFrameThread.cpp");
    ASSERT_TRUE(worker.contains("frame->rawImage16Words = glOnly ? 0"));
    ASSERT_TRUE(worker.contains("frame->rawImage8Bytes = glOnly ? 0"));
    ASSERT_TRUE(worker.contains("const playback_backend::OpenGlReconScope glReconScope(false);"));
    const auto window = readRepoText("platform/qt/GpuDisplayWindow.cpp");
    ASSERT_TRUE(window.contains("m_supportsGl43Compute = GpuGlComputeRecon::storageSupported(blocks, bindings)"));
    const auto main = readRepoText("platform/qt/MainWindow.cpp");
    const int restore = main.indexOf("&GpuDisplayWindow::cpuViewRestored");
    ASSERT_TRUE(restore > 0 && main.mid(restore, 1100).contains("m_playbackRedrawAfterResize = true;"));
}

TEST(GlComputeRecon, ExplicitOffIsNeverReplacedByOpenGlDefaults)
{
    const auto src = readRepoText("platform/qt/MainWindow.cpp");
    ASSERT_FALSE(src.contains("RequestedByEnvironment() || openGlComputePlaybackActive()"));
    ASSERT_FALSE(src.contains("? openGlComputePlaybackActive() : gpuAmaze"));
    for (const auto name : {"gpuPreviewProcessing", "gpuAmazeDebayer", "gpuAmazeTexturePresent"})
        ASSERT_TRUE(src.contains(QString("playbackFeatureRequested(%1EnvironmentVariableName()").arg(name)));
}

TEST(GlComputeRecon, BoundsCheckedBeforeNoiseConversion)
{
    const auto src = readRepoText("platform/qt/GpuGlComputeRecon.cpp");
    const int guard = src.indexOf("state->white_level >= lutSize");
    ASSERT_TRUE(guard >= 0);
    ASSERT_TRUE(src.indexOf("static_cast<int>(state->dark_noise)") > guard);
}

TEST(GlComputeRecon, LateSuppressionCountsSubmittedKernels)
{
    const auto src = readRepoText("platform/qt/GpuGlComputeContext.cpp");
    const int dispatch = src.indexOf("m_gl->glDispatchCompute(");
    ASSERT_TRUE(dispatch >= 0);
    ASSERT_TRUE(src.indexOf("++m_dispatchCount;", dispatch) > dispatch);
}

TEST(GlComputeRecon, TileReflectionRequiresMoreThanTwoHalos)
{
    for (int w = -2; w <= 70; ++w)
        for (int h = -2; h <= 70; ++h)
            ASSERT_EQ(w > 32 && h > 32, GpuGlComputeAmaze::inputGeometryAccepted(w, h));
}

TEST(GlComputeRecon, ExplicitOverrideRequiredAndSuppressionAlwaysWins)
{
    using namespace playback_backend;
    ASSERT_FALSE(openGlComputeRequested(QByteArray(), false));
    ASSERT_FALSE(openGlComputeRequested("cuda", false));
    ASSERT_FALSE(openGlComputeRequested("opengl", true));
    ASSERT_TRUE(openGlComputeRequested(" OpenGL ", false));
    for (unsigned flags = 0; flags < 16; ++flags)
    {
        const bool request = flags & 1;
        const bool support = flags & 2;
        const bool failure = flags & 4;
        const bool suppression = flags & 8;
        ASSERT_EQ(flags == 3, useOpenGlCompute(request, support, failure, suppression));
    }
}
