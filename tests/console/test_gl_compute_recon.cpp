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
