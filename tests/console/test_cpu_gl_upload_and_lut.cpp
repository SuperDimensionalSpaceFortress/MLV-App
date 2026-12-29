#include "../common/minitest.h"
#include "../common/repo_paths.h"
#include "../../platform/qt/GpuImageUploadPolicy.h"

extern "C" {
#include "../../src/processing/cube_lut.h"
}

#include <QFile>
#include <QString>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <vector>

namespace
{
QString readPlatformFile(const QString &relPath)
{
    QFile f(repo_file_path(relPath));
    if (!f.open(QIODevice::ReadOnly | QIODevice::Text))
    {
        return QString();
    }
    return QString::fromUtf8(f.readAll());
}

lut_t makeIdentity3dLut(uint32_t dim, uint8_t intensity)
{
    lut_t lut;
    std::memset(&lut, 0, sizeof(lut));
    lut.is3d = 1;
    lut.dimension = dim;
    lut.intensity = intensity;
    for (int c = 0; c < 3; ++c)
    {
        lut.domain_min[c] = 0.0f;
        lut.domain_max[c] = 1.0f;
    }
    lut.cube = static_cast<float *>(std::calloc(static_cast<size_t>(dim) * dim * dim * 3u, sizeof(float)));
    const float denom = static_cast<float>(dim - 1u);
    for (uint32_t b = 0; b < dim; ++b)
    {
        for (uint32_t g = 0; g < dim; ++g)
        {
            for (uint32_t r = 0; r < dim; ++r)
            {
                const size_t idx = (static_cast<size_t>(r) + g * dim + b * dim * dim) * 3u;
                lut.cube[idx + 0] = static_cast<float>(r) / denom;
                lut.cube[idx + 1] = static_cast<float>(g) / denom;
                lut.cube[idx + 2] = static_cast<float>(b) / denom;
            }
        }
    }
    return lut;
}
} // namespace

TEST(GpuImageUploadPolicy, DirectRgb888AlignmentHandlesPackedAndFourByteAlignedStrides)
{
    // Tightly packed: width * 3 -> GL_UNPACK_ALIGNMENT = 1
    ASSERT_EQ(1, gpu_image_upload::directRgb888UnpackAlignment(1920, 1920 * 3));
    ASSERT_EQ(1, gpu_image_upload::directRgb888UnpackAlignment(1001, 1001 * 3));
    ASSERT_EQ(1, gpu_image_upload::directRgb888UnpackAlignment(1002, 1002 * 3));
    ASSERT_EQ(1, gpu_image_upload::directRgb888UnpackAlignment(1003, 1003 * 3));
    ASSERT_EQ(1, gpu_image_upload::directRgb888UnpackAlignment(1, 3));

    // Qt standard 4-byte aligned scanlines when width % 4 != 0 -> GL_UNPACK_ALIGNMENT = 4
    ASSERT_EQ(4, gpu_image_upload::directRgb888UnpackAlignment(1001, 3004));
    ASSERT_EQ(4, gpu_image_upload::directRgb888UnpackAlignment(1002, 3008));
    ASSERT_EQ(4, gpu_image_upload::directRgb888UnpackAlignment(1003, 3012));
    ASSERT_EQ(4, gpu_image_upload::directRgb888UnpackAlignment(1, 4));

    // Arbitrary sub-rect stride or invalid dimensions -> 0 (fallback)
    ASSERT_EQ(0, gpu_image_upload::directRgb888UnpackAlignment(1001, 4000));
    ASSERT_EQ(0, gpu_image_upload::directRgb888UnpackAlignment(0, 0));
    ASSERT_EQ(0, gpu_image_upload::directRgb888UnpackAlignment(-10, 30));
    ASSERT_EQ(0, gpu_image_upload::directRgb888UnpackAlignment(10, 0));
}

TEST(GpuDisplayWindowWiring, UsesDirectRgb888AndPboUploadWithCleanup)
{
    const QString cpp = readPlatformFile(QStringLiteral("platform/qt/GpuDisplayWindow.cpp"));
    ASSERT_TRUE(!cpp.isEmpty());
    ASSERT_TRUE(cpp.contains(QStringLiteral("gpu_image_upload::directRgb888UnpackAlignment")));
    ASSERT_TRUE(cpp.contains(QStringLiteral("uploadTextureViaPbo")));
    ASSERT_TRUE(cpp.contains(QStringLiteral("GL_PIXEL_UNPACK_BUFFER")));
    ASSERT_TRUE(cpp.contains(QStringLiteral("GL_UNPACK_ALIGNMENT")));
    ASSERT_TRUE(cpp.contains(QStringLiteral("glDeleteBuffers(1, &m_uploadPbos[i])")));
}

TEST(CubeLutOptimization, Identity3dLutCoversAllSixTetrahedra)
{
    lut_t lut = makeIdentity3dLut(17u, 100u);
    ASSERT_TRUE(lut.cube != nullptr);

    // Six pixels hitting each of T1..T6 inside a non-boundary cube cell.
    // Cell [0, 1] has step 65535 / 16 = 4095.9375; pick fractional coordinates
    // within [0, 4095] with all 6 strict orderings of (dr, dg, db).
    std::vector<uint16_t> pixels = {
        1000, 3000, 2000, // T1: dg >= db >= dr
        2000, 1000, 3000, // T2: db > dr > dg
        1000, 2000, 3000, // T3: db > dg >= dr
        3000, 2000, 1000, // T4: dr >= dg > db
        2000, 3000, 1000, // T5: dg > dr >= db
        3000, 1000, 2000, // T6: dr > db >= dg
        0,    0,    0,    // Lower corner
        65535, 65535, 65535 // Upper corner
    };
    const std::vector<uint16_t> expected = pixels;

    apply_lut(&lut, 8, 1, pixels.data());

    for (size_t i = 0; i < pixels.size(); ++i)
    {
        const int diff = std::abs(static_cast<int>(pixels[i]) - static_cast<int>(expected[i]));
        ASSERT_TRUE(diff <= 2);
    }
    unload_lut(&lut);
}

TEST(CubeLutOptimization, PartialIntensityAndZeroIntensityBehaveCorrectly)
{
    lut_t lut = makeIdentity3dLut(2u, 50u);
    ASSERT_TRUE(lut.cube != nullptr);
    // Overwrite all 8 entries to output pure white (1, 1, 1).
    for (int i = 0; i < 2 * 2 * 2 * 3; ++i)
    {
        lut.cube[i] = 1.0f;
    }

    uint16_t px50[3] = { 0, 20000, 65535 };
    apply_lut(&lut, 1, 1, px50);
    ASSERT_TRUE(px50[0] >= 32766 && px50[0] <= 32769);
    ASSERT_TRUE(px50[1] >= 42766 && px50[1] <= 42769);
    ASSERT_EQ(65535, static_cast<int>(px50[2]));

    lut.intensity = 0;
    uint16_t px0[3] = { 123, 4567, 54321 };
    apply_lut(&lut, 1, 1, px0);
    ASSERT_EQ(123, static_cast<int>(px0[0]));
    ASSERT_EQ(4567, static_cast<int>(px0[1]));
    ASSERT_EQ(54321, static_cast<int>(px0[2]));

    unload_lut(&lut);
}

TEST(CubeLutOptimization, WideDomain1dLutInterpolatesWithoutOverflow)
{
    lut_t lut;
    std::memset(&lut, 0, sizeof(lut));
    lut.is3d = 0;
    lut.dimension = 8u;
    lut.intensity = 100u;
    lut.domain_min[0] = -2e38f;
    lut.domain_min[1] = 0.0f;
    lut.domain_min[2] = 0.0f;
    lut.domain_max[0] = 2e38f;
    lut.domain_max[1] = 1.0f;
    lut.domain_max[2] = 1.0f;
    lut.cube = static_cast<float *>(std::calloc(8u * 3u, sizeof(float)));
    const float vals[8] = { 0.0f, 0.1f, 0.2f, 0.4f, 0.6f, 0.7f, 0.8f, 1.0f };
    for (int i = 0; i < 8; ++i)
    {
        lut.cube[i * 3 + 0] = vals[i];
        lut.cube[i * 3 + 1] = vals[i];
        lut.cube[i * 3 + 2] = vals[i];
    }

    uint16_t px[3] = { 0, 65535, 0 };
    apply_lut(&lut, 1, 1, px);
    ASSERT_TRUE(px[0] >= 32760 && px[0] <= 32775);
    ASSERT_EQ(65535, static_cast<int>(px[1]));
    ASSERT_EQ(0, static_cast<int>(px[2]));

    unload_lut(&lut);
}
