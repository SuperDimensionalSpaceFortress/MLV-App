#include "../common/minitest.h"
#include "../common/repo_paths.h"
#include "../../platform/qt/PlaybackScaling.h"

#include <QFile>
#include <QString>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <vector>
#ifdef _OPENMP
#include <omp.h>
#endif

extern "C" {
#include "../../src/processing/cube_lut.h"
}

namespace
{
QString readSourceFile(const char * relativePath)
{
    const QString fullPath = repo_file_path(QString::fromUtf8(relativePath));
    QFile file(fullPath);
    if ( !file.open(QIODevice::ReadOnly | QIODevice::Text) )
    {
        return QString();
    }
    return QString::fromUtf8(file.readAll());
}

void buildSample3dLut(lut_t &lut, std::vector<float> &cubeStorage, int dim)
{
    std::memset(&lut, 0, sizeof(lut));
    lut.dimension = static_cast<uint16_t>(dim);
    lut.domain_min[0] = 0.0f;
    lut.domain_min[1] = 0.0f;
    lut.domain_min[2] = 0.0f;
    lut.domain_max[0] = 1.0f;
    lut.domain_max[1] = 1.0f;
    lut.domain_max[2] = 1.0f;
    lut.is3d = 1;
    lut.intensity = 100;

    cubeStorage.resize(static_cast<size_t>(dim) * dim * dim * 3u);
    for ( int b = 0; b < dim; ++b )
    {
        for ( int g = 0; g < dim; ++g )
        {
            for ( int r = 0; r < dim; ++r )
            {
                const size_t idx = (static_cast<size_t>(r)
                                    + static_cast<size_t>(g) * dim
                                    + static_cast<size_t>(b) * dim * dim) * 3u;
                const float rf = static_cast<float>(r) / static_cast<float>(dim - 1);
                const float gf = static_cast<float>(g) / static_cast<float>(dim - 1);
                const float bf = static_cast<float>(b) / static_cast<float>(dim - 1);
                cubeStorage[idx + 0] = std::min(1.0f, rf * 0.85f + gf * 0.15f);
                cubeStorage[idx + 1] = std::min(1.0f, gf * 0.90f + bf * 0.10f);
                cubeStorage[idx + 2] = std::min(1.0f, bf * 0.80f + rf * 0.20f);
            }
        }
    }
    lut.cube = cubeStorage.data();
}
} // namespace

TEST(CpuLutAndGlRgbFastPath, ApplyLut3dParallelMatchesSmallImageAcrossAllTetrahedra)
{
    lut_t lut;
    std::vector<float> cube;
    buildSample3dLut(lut, cube, 9);

    // 6 pixels covering all 6 tetrahedral regions (T1..T6)
    const std::vector<uint16_t> samplePixels = {
        10000, 50000, 30000, // g >= b >= r (T1)
        30000, 10000, 50000, // b > r > g (T2)
        10000, 30000, 50000, // b > g >= r (T3)
        50000, 30000, 10000, // r >= g > b (T4)
        30000, 50000, 10000, // g > r >= b (T5)
        50000, 10000, 30000, // r >= b > g (T6)
    };

    std::vector<uint16_t> smallImg = samplePixels;
    apply_lut(&lut, 6, 1, smallImg.data());

    // Large image (> 16384 pixels) triggers OpenMP parallel loop
    const int largeW = 200;
    const int largeH = 100;
    const int largePixels = largeW * largeH;
    std::vector<uint16_t> largeImg(static_cast<size_t>(largePixels) * 3u);
    for ( int p = 0; p < largePixels; ++p )
    {
        const size_t srcIdx = static_cast<size_t>(p % 6) * 3u;
        largeImg[static_cast<size_t>(p) * 3u + 0u] = samplePixels[srcIdx + 0u];
        largeImg[static_cast<size_t>(p) * 3u + 1u] = samplePixels[srcIdx + 1u];
        largeImg[static_cast<size_t>(p) * 3u + 2u] = samplePixels[srcIdx + 2u];
    }
    apply_lut(&lut, largeW, largeH, largeImg.data());

    for ( int p = 0; p < largePixels; ++p )
    {
        const size_t refIdx = static_cast<size_t>(p % 6) * 3u;
        const size_t dstIdx = static_cast<size_t>(p) * 3u;
        ASSERT_EQ(largeImg[dstIdx + 0u], smallImg[refIdx + 0u]);
        ASSERT_EQ(largeImg[dstIdx + 1u], smallImg[refIdx + 1u]);
        ASSERT_EQ(largeImg[dstIdx + 2u], smallImg[refIdx + 2u]);
    }

    // Also verify partial intensity (intensity = 50)
    lut.intensity = 50;
    std::vector<uint16_t> halfImg = samplePixels;
    apply_lut(&lut, 6, 1, halfImg.data());
    ASSERT_TRUE(halfImg != smallImg);
    ASSERT_TRUE(halfImg != samplePixels);
}

TEST(CpuLutAndGlRgbFastPath, ApplyLut1dParallelMatchesSmallImage)
{
    lut_t lut;
    std::memset(&lut, 0, sizeof(lut));
    lut.dimension = 5;
    lut.domain_min[0] = 0.0f;
    lut.domain_min[1] = 0.0f;
    lut.domain_min[2] = 0.0f;
    lut.domain_max[0] = 1.0f;
    lut.domain_max[1] = 1.0f;
    lut.domain_max[2] = 1.0f;
    lut.is3d = 0;
    lut.intensity = 100;
    float cube[5 * 3] = {
        0.00f, 0.05f, 0.10f,
        0.25f, 0.30f, 0.35f,
        0.50f, 0.55f, 0.60f,
        0.75f, 0.80f, 0.85f,
        1.00f, 0.95f, 0.90f,
    };
    lut.cube = cube;

    std::vector<uint16_t> smallImg = { 12345, 23456, 34567, 50000, 1000, 65000 };
    std::vector<uint16_t> refImg = smallImg;
    apply_lut(&lut, 2, 1, refImg.data());

    const int largePixels = 20000;
    std::vector<uint16_t> largeImg(static_cast<size_t>(largePixels) * 3u);
    for ( int p = 0; p < largePixels; ++p )
    {
        const size_t srcIdx = static_cast<size_t>(p % 2) * 3u;
        largeImg[static_cast<size_t>(p) * 3u + 0u] = smallImg[srcIdx + 0u];
        largeImg[static_cast<size_t>(p) * 3u + 1u] = smallImg[srcIdx + 1u];
        largeImg[static_cast<size_t>(p) * 3u + 2u] = smallImg[srcIdx + 2u];
    }
    apply_lut(&lut, 200, 100, largeImg.data());
    for ( int p = 0; p < largePixels; ++p )
    {
        const size_t refIdx = static_cast<size_t>(p % 2) * 3u;
        const size_t dstIdx = static_cast<size_t>(p) * 3u;
        ASSERT_EQ(largeImg[dstIdx + 0u], refImg[refIdx + 0u]);
        ASSERT_EQ(largeImg[dstIdx + 1u], refImg[refIdx + 1u]);
        ASSERT_EQ(largeImg[dstIdx + 2u], refImg[refIdx + 2u]);
    }
}

TEST(CpuLutAndGlRgbFastPath, PlaybackScalingWrapRgb8PreservesTightUnalignedStride)
{
    std::vector<uint8_t> src(33u * 17u * 3u, 0x42u);
    QImage wrapped = playbackWrapRgb8Image(src.data(), 33, 17);
    ASSERT_EQ(wrapped.format(), QImage::Format_RGB888);
    ASSERT_EQ(wrapped.bytesPerLine(), 33 * 3);
}

TEST(CpuLutAndGlRgbFastPath, OpenMpRuntimeEnabledForParallelLut)
{
#ifndef _OPENMP
#ifdef __APPLE__
    SKIP_TEST("OpenMP is optional on macOS console_tests builds");
#else
    ASSERT_TRUE(false && "OpenMP must be enabled on Windows/Linux console_tests builds");
#endif
#else
    if ( omp_get_num_procs() < 2 || omp_get_max_threads() < 2 )
    {
        SKIP_TEST("Single-thread OpenMP environment cannot verify multi-thread LUT team");
    }
    lut_t lut3d;
    std::vector<float> storage3d;
    buildSample3dLut(lut3d, storage3d, 5);
    std::vector<uint16_t> smallImg(100u * 3u, 32768u);
    apply_lut(&lut3d, 10, 10, smallImg.data());
    ASSERT_EQ(cube_lut_last_omp_thread_count(), 1);

    std::vector<uint16_t> large3d(128u * 128u * 3u, 32768u);
    apply_lut(&lut3d, 128, 128, large3d.data());
    ASSERT_TRUE(cube_lut_last_omp_thread_count() >= 2);

    lut_t lut1d;
    std::memset(&lut1d, 0, sizeof(lut1d));
    lut1d.dimension = 17;
    lut1d.domain_max[0] = lut1d.domain_max[1] = lut1d.domain_max[2] = 1.0f;
    lut1d.is3d = 0;
    lut1d.intensity = 100;
    std::vector<float> storage1d(17u * 3u, 0.5f);
    lut1d.cube = storage1d.data();
    std::vector<uint16_t> large1d(128u * 128u * 3u, 32768u);
    apply_lut(&lut1d, 128, 128, large1d.data());
    ASSERT_TRUE(cube_lut_last_omp_thread_count() >= 2);
#endif
}

TEST(CpuLutAndGlRgbFastPath, GpuDisplayWindowWiringPreservesRgb888AndPboUpload)
{
    const QString cpp = readSourceFile("platform/qt/GpuDisplayWindow.cpp");
    ASSERT_TRUE(!cpp.isEmpty());
    ASSERT_TRUE(cpp.contains(QStringLiteral("QImage::Format_RGB888")));
    ASSERT_TRUE(cpp.contains(QStringLiteral("QOpenGLTexture::RGB8_UNorm")));
    ASSERT_TRUE(cpp.contains(QStringLiteral("GL_PIXEL_UNPACK_BUFFER")));
    ASSERT_TRUE(cpp.contains(QStringLiteral("GL_UNPACK_ALIGNMENT")));
    ASSERT_TRUE(cpp.contains(QStringLiteral("uploadTextureViaPbo")));
    // Ensure GPU Tex NR / RGBA8888 paths remain intact
    ASSERT_TRUE(cpp.contains(QStringLiteral("QOpenGLTexture::RGBA16_UNorm")));
    ASSERT_TRUE(cpp.contains(QStringLiteral("QOpenGLTexture::RGBA8_UNorm")));
}
