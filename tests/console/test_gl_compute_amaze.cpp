#include "../common/minitest.h"
#include "../common/repo_paths.h"

#include "../../platform/qt/GpuGlComputeAmaze.h"
#include "../../platform/qt/GpuGlComputeContext.h"

#include <QFile>
#include <QString>

#include <cstring>
#include <set>
#include <string>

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

TEST(GlComputeContext, EligibilityRequiresGl43NonSoftwareNonCore)
{
    ASSERT_TRUE(GpuGlComputeContext::isEligible(4, 3, false, false));
    ASSERT_TRUE(GpuGlComputeContext::isEligible(4, 5, false, false));
    ASSERT_TRUE(GpuGlComputeContext::isEligible(4, 6, false, false));
    ASSERT_TRUE(GpuGlComputeContext::isEligible(5, 0, false, false));
    ASSERT_EQ(std::string(GpuGlComputeContext::computeRefusalReason(4, 3, false, false)),
              std::string(""));

    ASSERT_FALSE(GpuGlComputeContext::isEligible(4, 2, false, false));
    ASSERT_EQ(std::string(GpuGlComputeContext::computeRefusalReason(4, 2, false, false)),
              std::string("opengl_below_4_3"));

    ASSERT_FALSE(GpuGlComputeContext::isEligible(3, 3, false, false));
    ASSERT_EQ(std::string(GpuGlComputeContext::computeRefusalReason(3, 3, false, false)),
              std::string("opengl_below_4_3"));

    ASSERT_FALSE(GpuGlComputeContext::isEligible(4, 6, true, false));
    ASSERT_EQ(std::string(GpuGlComputeContext::computeRefusalReason(4, 6, true, false)),
              std::string("software_renderer"));

    ASSERT_FALSE(GpuGlComputeContext::isEligible(4, 6, false, true));
    ASSERT_EQ(std::string(GpuGlComputeContext::computeRefusalReason(4, 6, false, true)),
              std::string("core_profile_unsupported"));

    // Software renderer takes precedence over core profile and version.
    ASSERT_EQ(std::string(GpuGlComputeContext::computeRefusalReason(3, 2, true, true)),
              std::string("software_renderer"));
    // Core profile takes precedence over version.
    ASSERT_EQ(std::string(GpuGlComputeContext::computeRefusalReason(3, 2, false, true)),
              std::string("core_profile_unsupported"));
}

TEST(GlComputeContext, InitializeFailsClosedOnNullContext)
{
    GpuGlComputeContext ctx;
    QString reason;
    ASSERT_FALSE(ctx.initialize(nullptr, QStringLiteral("Test GPU"), false, &reason));
    ASSERT_FALSE(ctx.isReady());
    ASSERT_FALSE(reason.isEmpty());
}

TEST(GlComputeContext, CacheHashChangesWithInputs)
{
    const char *srcA = "#version 430\nlayout(local_size_x = 16) in; void main() {}\n";
    const char *srcB = "#version 430\nlayout(local_size_x = 32) in; void main() {}\n";

    const QString h1 = GpuGlComputeContext::computeCacheHash(
        QStringLiteral("AMD Radeon"), 4, 6, QStringLiteral("k_test"), srcA);
    const QString h2 = GpuGlComputeContext::computeCacheHash(
        QStringLiteral("Intel Arc"), 4, 6, QStringLiteral("k_test"), srcA);
    const QString h3 = GpuGlComputeContext::computeCacheHash(
        QStringLiteral("AMD Radeon"), 4, 5, QStringLiteral("k_test"), srcA);
    const QString h4 = GpuGlComputeContext::computeCacheHash(
        QStringLiteral("AMD Radeon"), 4, 6, QStringLiteral("k_other"), srcA);
    const QString h5 = GpuGlComputeContext::computeCacheHash(
        QStringLiteral("AMD Radeon"), 4, 6, QStringLiteral("k_test"), srcB);

    ASSERT_EQ(h1.size(), 64);
    ASSERT_NE(h1.toStdString(), h2.toStdString());
    ASSERT_NE(h1.toStdString(), h3.toStdString());
    ASSERT_NE(h1.toStdString(), h4.toStdString());
    ASSERT_NE(h1.toStdString(), h5.toStdString());
}

TEST(GlComputeAmaze, TileConstantsMatchPipelineContract)
{
    ASSERT_EQ(GpuGlComputeAmaze::kTileSize, 512);
    ASSERT_EQ(GpuGlComputeAmaze::kTileHalf, 256);
    ASSERT_EQ(GpuGlComputeAmaze::kTileHalo, 16);
    ASSERT_EQ(GpuGlComputeAmaze::kTileStep, 480);
    ASSERT_EQ(GpuGlComputeAmaze::kTileSamples, 512 * 512);
    ASSERT_EQ(GpuGlComputeAmaze::kHalfTileSamples, 512 * 256);
}

TEST(GlComputeAmaze, AllShadersHaveValidGlsl430ComputeStructure)
{
    const auto &specs = GpuGlComputeAmaze::shaderSpecs();
    ASSERT_EQ(specs.size(), static_cast<size_t>(28));

    std::set<std::string> names;
    for (const auto &spec : specs)
    {
        ASSERT_TRUE(spec.name != nullptr && spec.name[0] != '\0');
        ASSERT_TRUE(spec.source != nullptr && spec.source[0] != '\0');
        names.insert(std::string(spec.name));

        const QString src = QString::fromUtf8(spec.source).trimmed();
        ASSERT_TRUE(src.startsWith(QStringLiteral("#version 430")));
        ASSERT_TRUE(src.contains(QStringLiteral("layout(local_size_x =")));
        ASSERT_TRUE(src.contains(QStringLiteral("void main()")));

        // Ensure no untranslated CUDA keywords remain.
        ASSERT_FALSE(src.contains(QStringLiteral("__global__")));
        ASSERT_FALSE(src.contains(QStringLiteral("__device__")));
        ASSERT_FALSE(src.contains(QStringLiteral("__shared__")));
        ASSERT_FALSE(src.contains(QStringLiteral("__syncthreads")));
        ASSERT_FALSE(src.contains(QStringLiteral("blockIdx")));
        ASSERT_FALSE(src.contains(QStringLiteral("threadIdx")));
        ASSERT_FALSE(src.contains(QStringLiteral("fabsf")));
        ASSERT_FALSE(src.contains(QStringLiteral("fminf")));
    }

    ASSERT_EQ(names.size(), specs.size());
    ASSERT_TRUE(names.count("k_tile_load_float") == 1);
    ASSERT_TRUE(names.count("k_tile_load_bayer16_post_wb") == 1);
    ASSERT_TRUE(names.count("k_tile_load_bayer16_ssbo_post_wb") == 1);
    ASSERT_TRUE(names.count("k_store_tile_rgba16_post_wb_undo") == 1);

    bool checkedStore = false;
    bool checkedLoadR16 = false;
    bool checkedLoadSsbo = false;
    for (const auto &spec : specs)
    {
        const QString src = QString::fromUtf8(spec.source);
        if (std::strcmp(spec.name, "k_store_tile_rgba16_post_wb_undo") == 0)
        {
            ASSERT_TRUE(src.contains(QStringLiteral("rgba16")));
            ASSERT_TRUE(src.contains(QStringLiteral("imageStore")));
            checkedStore = true;
        }
        else if (std::strcmp(spec.name, "k_tile_load_bayer16_post_wb") == 0)
        {
            ASSERT_TRUE(src.contains(QStringLiteral("r16")));
            ASSERT_TRUE(src.contains(QStringLiteral("imageLoad")));
            checkedLoadR16 = true;
        }
        else if (std::strcmp(spec.name, "k_tile_load_bayer16_ssbo_post_wb") == 0)
        {
            ASSERT_TRUE(src.contains(QStringLiteral("inBayer16")));
            checkedLoadSsbo = true;
        }
    }
    ASSERT_TRUE(checkedStore);
    ASSERT_TRUE(checkedLoadR16);
    ASSERT_TRUE(checkedLoadSsbo);
}

TEST(GlComputeAmaze, ProjectAndDisplayWindowWiringPresent)
{
    const QString mlvPro = readRepoText("platform/qt/MLVApp.pro");
    ASSERT_FALSE(mlvPro.isEmpty());
    ASSERT_TRUE(mlvPro.contains(QStringLiteral("GpuGlComputeContext.cpp")));
    ASSERT_TRUE(mlvPro.contains(QStringLiteral("GpuGlComputeAmaze.cpp")));
    ASSERT_TRUE(mlvPro.contains(QStringLiteral("GpuGlComputeContext.h")));
    ASSERT_TRUE(mlvPro.contains(QStringLiteral("GpuGlComputeAmaze.h")));

    const QString winH = readRepoText("platform/qt/GpuDisplayWindow.h");
    ASSERT_FALSE(winH.isEmpty());
    ASSERT_TRUE(winH.contains(QStringLiteral("m_supportsGl43Compute")));
    ASSERT_TRUE(winH.contains(QStringLiteral("m_gl43ComputeShaderFailed")));
    ASSERT_TRUE(winH.contains(QStringLiteral("supportsGl43ComputeIfActive")));

    const QString winCpp = readRepoText("platform/qt/GpuDisplayWindow.cpp");
    ASSERT_FALSE(winCpp.isEmpty());
    ASSERT_TRUE(winCpp.contains(QStringLiteral("m_glComputeContext.initialize(")));
    ASSERT_TRUE(winCpp.contains(QStringLiteral("m_glComputeAmaze.renderPostWbGlTexture(")));
    ASSERT_TRUE(winCpp.contains(QStringLiteral("m_glComputeAmaze.cleanup(m_glComputeContext)")));
    ASSERT_TRUE(winCpp.contains(QStringLiteral("m_gl43ComputeShaderFailed = true")));
}
