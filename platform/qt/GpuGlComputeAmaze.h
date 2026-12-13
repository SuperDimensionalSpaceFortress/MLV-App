/*!
 * \file GpuGlComputeAmaze.h
 * \brief OpenGL 4.3+ Compute Shader AMaZE debayering pipeline.
 *
 * Ports the 512x512 tiled AMaZE debayering pipeline (16-px reflected halo,
 * k_tile_load_float / k_tile_load_bayer16_post_wb -> AMaZE stage kernels ->
 * k_store_tile_rgba16_post_wb_undo writing imageStore to GL_RGBA16) to GLSL
 * #version 430 compute shaders.
 */
#ifndef GPUGLCOMPUTEAMAZE_H
#define GPUGLCOMPUTEAMAZE_H

#include "GpuGlComputeContext.h"

#include <QString>

#include <cstdint>
#include <vector>

struct GpuAmazeDebayerBackendTiming;

class GpuGlComputeAmaze
{
public:
    static constexpr int kTileSize = 512;
    static constexpr int kTileHalf = kTileSize / 2;
    static constexpr int kTileHalo = 16;
    static constexpr int kTileStep = kTileSize - 2 * kTileHalo;
    static constexpr int kTileSamples = kTileSize * kTileSize;
    static constexpr int kHalfTileSamples = kTileSize * kTileHalf;

    struct ShaderSpec
    {
        const char *name;
        const char *source;
    };

    GpuGlComputeAmaze() = default;
    ~GpuGlComputeAmaze() = default;

    GpuGlComputeAmaze(const GpuGlComputeAmaze &) = delete;
    GpuGlComputeAmaze &operator=(const GpuGlComputeAmaze &) = delete;

    /* Compile all AMaZE compute shaders against ctx. Fails closed (returns false
     * and sets shaderFailed()) if any shader fails to compile or link. */
    bool ensurePrograms(GpuGlComputeContext &ctx, QString *reason = nullptr);
    void cleanup(GpuGlComputeContext &ctx);

    bool isReady() const { return m_programsReady && !m_shaderFailed; }
    bool shaderFailed() const { return m_shaderFailed; }
    const QString &lastError() const { return m_lastError; }

    /* Standalone non-Dual-ISO GPU AMaZE zero-readback presentation from post-WB
     * float raw frame into an existing GL_RGBA16 texture. */
    bool renderPostWbGlTexture(GpuGlComputeContext &ctx,
                               const float *rawFrame,
                               unsigned int outRgba16GlTexture,
                               int width,
                               int height,
                               int blackLevel,
                               const double wbMultipliers[3],
                               QString *reason = nullptr,
                               QString *rendererDescription = nullptr,
                               GpuAmazeDebayerBackendTiming *timing = nullptr);

    /* Render from a GL_R16 input texture using k_tile_load_bayer16_post_wb (via
     * r16 imageLoad) into an existing GL_RGBA16 output texture. */
    bool renderPostWbGlTextureFromR16GlTexture(GpuGlComputeContext &ctx,
                                               unsigned int inR16GlTexture,
                                               unsigned int outRgba16GlTexture,
                                               int width,
                                               int height,
                                               int blackLevel,
                                               const double wbMultipliers[3],
                                               QString *reason = nullptr,
                                               QString *rendererDescription = nullptr,
                                               GpuAmazeDebayerBackendTiming *timing = nullptr);

    /* Render from host uint16_t Bayer16 buffer using k_tile_load_bayer16_post_wb
     * (packed uint SSBO) into an existing GL_RGBA16 output texture. */
    bool renderPostWbGlTextureFromBayer16(GpuGlComputeContext &ctx,
                                          const uint16_t *bayer16,
                                          unsigned int outRgba16GlTexture,
                                          int width,
                                          int height,
                                          int blackLevel,
                                          const double wbMultipliers[3],
                                          QString *reason = nullptr,
                                          QString *rendererDescription = nullptr,
                                          GpuAmazeDebayerBackendTiming *timing = nullptr);

    /* Introspection for unit tests. */
    static const std::vector<ShaderSpec> &shaderSpecs();

private:
    enum KernelId
    {
        kClearTile = 0,
        kClearNyquistScratch,
        kTileLoadFloat,
        kTileLoadBayer16SsboPostWb,
        kTileLoadBayer16ImagePostWb,
        kGradients,
        kDiagonalPrecursors,
        kGreenInterpolation,
        kVarianceCandidateFinals,
        kVarianceBuildMaps,
        kVarianceHRowPrefix,
        kVarianceVColumnPrefix,
        kVarianceFinalizePrefix,
        kHvwtAdaptiveWeights,
        kNyquistTest,
        kNyquistRefineRowPrefix,
        kNyquistAreaInterpolation,
        kGreenPlaneHvwtRefinement,
        kGreenPlaneAssemblyGrid,
        kNyquistGreenRefinement,
        kDiagonalRbInterpolation,
        kPmwtRefinement,
        kRbintAssemblyGrid,
        kDiagonalGreenCorrection,
        kChrominanceCosetSplit,
        kFancyChrominanceInterpolation,
        kFinalOutputPlanes,
        kStoreTileRgba16PostWbUndo,
        kKernelCount
    };

    bool ensureWorkspaceBuffers(GpuGlComputeContext &ctx);
    bool executeTilePipeline(GpuGlComputeContext &ctx,
                             int loadKernel,
                             int width,
                             int height,
                             int blackLevel,
                             const double wbMultipliers[3],
                             unsigned int outRgba16GlTexture,
                             unsigned int inR16GlTexture);

    GLuint m_programs[kKernelCount] = {};
    bool m_programsReady = false;
    bool m_shaderFailed = false;
    QString m_lastError;

    GpuGlComputeContext::Ssbo m_wsFloat0;
    GpuGlComputeContext::Ssbo m_wsFloat1;
    GpuGlComputeContext::Ssbo m_wsUint;
    GpuGlComputeContext::Ssbo m_inputSsbo;
};

#endif // GPUGLCOMPUTEAMAZE_H
