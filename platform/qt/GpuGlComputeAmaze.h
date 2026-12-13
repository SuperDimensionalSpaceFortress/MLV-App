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
#include <cstring>
#include <vector>

struct GpuAmazeDebayerBackendTiming;

class GpuGlComputeAmaze
{
public:
    static constexpr int kTileSize = 512;
    static constexpr int kTileHalf = kTileSize / 2;
    static constexpr int kTileHalo = 16;
    static constexpr bool inputGeometryAccepted(int width, int height)
    {
        return width > 2 * kTileHalo && height > 2 * kTileHalo;
    }
    static constexpr int kTileStep = kTileSize - 2 * kTileHalo;
    static constexpr int kTileSamples = kTileSize * kTileSize;
    static constexpr int kHalfTileSamples = kTileSize * kTileHalf;
    static constexpr int kMaxBatchTiles = 24;

    struct ShaderSpec
    {
        const char *name;
        const char *source;
    };

    GpuGlComputeAmaze() = default;
    ~GpuGlComputeAmaze() = default;

    GpuGlComputeAmaze(const GpuGlComputeAmaze &) = delete;
    GpuGlComputeAmaze &operator=(const GpuGlComputeAmaze &) = delete;

    /* GL-COMPUTE-AMAZE-PHASE1-1 r1 (adversary A1/A3, Grok G1/G5): the GL 4.3 compute present route
     * is NOT admitted in phase 1. Its only producer, the render-thread texture-present candidate
     * (RenderFrameThread.cpp, gpuAmazeTexturePresentCandidate), is set only when the CUDA AMaZE
     * backend is available, and the CUDA-suppressed gates in MainWindow.cpp and
     * MainWindowGpuPreviewPolicy.h drop the AMaZE request, so no non-CUDA frame can reach this
     * route; the old selector only fired in the device-loss race. Admission needs: a candidate
     * that does not require the CUDA backend, a backend tag on the candidate chosen by the
     * producer, the suppressed-session gates taught about GL compute, and a parity proof on a
     * non-NVIDIA GL 4.3 device. Until then the route stays off and the CUDA path is unchanged. */
    static constexpr bool kPresentRouteAdmitted = false;

    /* The one present-route decision. Device-loss suppression always refuses GPU display-shader
     * work (A3): it never selects this route as a fallback. */
    static constexpr bool presentRouteSelected(bool routeAdmitted,
                                               bool contextSupportsGl43Compute,
                                               bool shaderFailed,
                                               bool cudaSuppressed)
    {
        return routeAdmitted && contextSupportsGl43Compute && !shaderFailed && !cudaSuppressed;
    }

    /* The CUDA backend's convention at every GL-texture entry (igpu_amaze_debayer_cuda.cu): a
     * black level below 1000 is treated as -1000 for both the load and the WB undo (A5). */
    static constexpr int effectiveBlackLevel(int blackLevel)
    {
        return blackLevel < 1000 ? -1000 : blackLevel;
    }

    /* The reflected 16-px halo stays inside the image only above 32 px per axis, the same bound
     * the CUDA backend refuses at (A6). */
    static constexpr bool inputGeometryAccepted(int width, int height)
    {
        return width > 2 * kTileHalo && height > 2 * kTileHalo;
    }

    /* r1b A20: a non-positive (or NaN) WB gain is refused, as the CUDA entries refuse it, never
     * silently replaced by 1. */
    static bool wbGainsAccepted(const double wbMultipliers[3])
    {
        return wbMultipliers && wbMultipliers[0] > 0.0 && wbMultipliers[1] > 0.0 && wbMultipliers[2] > 0.0;
    }

    /* r1b A20: the exact bits of a double as two words, low word first (packDouble2x32 order). */
    static void doubleBitsWords(double value, uint32_t *lo, uint32_t *hi)
    {
        uint64_t bits = 0;
        std::memcpy(&bits, &value, sizeof(bits));
        if (lo) *lo = static_cast<uint32_t>(bits & 0xffffffffu);
        if (hi) *hi = static_cast<uint32_t>(bits >> 32);
    }

    /* r1b A17: a render writes (and an R16 render reads) exactly the requested extent, so the
     * texture's level 0 must have that size and the format the image unit binds. */
    static constexpr bool textureExtentMatches(int textureWidth,
                                               int textureHeight,
                                               int textureInternalFormat,
                                               int width,
                                               int height,
                                               int internalFormat)
    {
        return textureWidth == width && textureHeight == height && textureInternalFormat == internalFormat;
    }

    /* r1b A19 / r1c A27: programs and SSBOs belong to the wrapper initialisation (generation) they
     * were created under, and GL calls run in the current context. They are used or deleted only
     * when the wrapper's context is the current one and its generation is the owner's (0 = no
     * resources yet); a re-created native context gets a new generation. */
    static constexpr bool resourcesUsableIn(quint64 ownerGeneration,
                                            quint64 currentGeneration,
                                            bool wrapperContextIsCurrent)
    {
        return wrapperContextIsCurrent && currentGeneration != 0
            && (ownerGeneration == 0 || ownerGeneration == currentGeneration);
    }

    /* r1c A26: image loads and stores on an incomplete texture are ignored or read zero. With only
     * level 0 defined the texture is complete only under a non-mipmap minification filter or a
     * max level of 0 (fails closed on anything else, e.g. a full mip chain). */
    static constexpr bool level0OnlyTextureComplete(int minFilter, int maxLevel)
    {
        return minFilter == 0x2600 /* GL_NEAREST */ || minFilter == 0x2601 /* GL_LINEAR */ || maxLevel == 0;
    }

    /* r2b A34: the image units bind level 0. With GL_TEXTURE_BASE_LEVEL above 0 the stores to
     * level 0 are ignored and its loads read zero, with no GL error, so level 0 must be the base
     * level. A failed query (left at -1) fails closed. */
    static constexpr bool level0IsTheBaseLevel(int baseLevel)
    {
        return baseLevel == 0;
    }

    /* r2c A39: a bordered level 0 (compatibility profile) cannot be bound to an image unit:
     * its stores are discarded and its loads read zero, with no GL error. Only border 0 is
     * accepted; a failed query (left at -1) fails closed. */
    static constexpr bool level0HasNoBorder(int border)
    {
        return border == 0;
    }

    /* Compile all AMaZE compute shaders against ctx. Fails closed (returns false
     * and sets shaderFailed()) if any shader fails to compile or link. */
    bool ensurePrograms(GpuGlComputeContext &ctx, QString *reason = nullptr);
    void cleanup(GpuGlComputeContext &ctx);

    bool isReady() const { return m_programsReady && !m_shaderFailed; }
    bool shaderFailed() const { return m_shaderFailed; }
    const QString &lastError() const { return m_lastError; }

    /* Standalone non-Dual-ISO GPU AMaZE zero-readback presentation from post-WB
     * float raw frame into an existing GL_RGBA16 texture.
     *
     * All three entries require exclusive access to the input and output textures.
     * The presenter owns them on the GL thread. A sharing context must not change
     * their storage, parameters or contents between validation and completion.
     * Precondition (r2c A40): no conditional render is active (no glBeginConditionalRender
     * without its glEndConditionalRender) when any render entry below is called. GL discards
     * compute dispatches inside a conditional render whose query passed no samples, without an
     * error, and GL has no query for an active conditional render, so the entries cannot detect
     * it. No product code begins a conditional render (pinned by the A40 test row). */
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

    bool ensureWorkspaceBuffers(GpuGlComputeContext &ctx, int tileCount);
    bool executeTilePipeline(GpuGlComputeContext &ctx,
                             int loadKernel,
                             int width,
                             int height,
                             int blackLevel,
                             const double wbMultipliers[3],
                             unsigned int outRgba16GlTexture,
                             unsigned int inR16GlTexture);

    /* Validates the output (and R16 input) texture extent and format; sets reason on refusal. */
    bool texturesMatchRequest(GpuGlComputeContext &ctx,
                              unsigned int outRgba16GlTexture,
                              unsigned int inR16GlTexture,
                              int width,
                              int height,
                              QString *reason);

    GLuint m_programs[kKernelCount] = {};
    bool m_programsReady = false;
    bool m_shaderFailed = false;
    QString m_lastError;
    quint64 m_ownerGeneration = 0; // r1b A19 / r1c A27: the wrapper generation the resources live in

    GpuGlComputeContext::Ssbo m_wsFloat0;
    GpuGlComputeContext::Ssbo m_wsFloat1;
    GpuGlComputeContext::Ssbo m_wsUint;
    GpuGlComputeContext::Ssbo m_inputSsbo;
    GpuGlComputeContext::Ssbo m_tileGridSsbo;
    int m_allocatedTileCapacity = 0;
};

#endif // GPUGLCOMPUTEAMAZE_H
