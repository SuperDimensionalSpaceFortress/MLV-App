/*!
 * \file GpuGlComputeRecon.h
 * \brief OpenGL 4.3+ Compute Shader Dual-ISO reconstruction pipeline.
 *
 * Phase 2 of the OpenGL 4.3+ Compute Shader GPU pipeline:
 * Ports tools/gpu/backend/igpu_recon_cuda.cu to GLSL #version 430 compute
 * shaders using GpuGlComputeContext, writing a GL_R16 Bayer16 texture directly
 * for zero-readback handoff into GpuGlComputeAmaze.
 */
#ifndef GPUGLCOMPUTERECON_H
#define GPUGLCOMPUTERECON_H

#include "GpuGlComputeContext.h"
#include "../../src/mlv/llrawproc/llrawproc.h"

#include <QString>

#include <cstddef>
#include <cstdint>
#include <vector>

class GpuGlComputeRecon
{
public:
    struct ShaderSpec
    {
        const char *name;
        const char *source;
    };

    GpuGlComputeRecon() = default;
    ~GpuGlComputeRecon() = default;

    GpuGlComputeRecon(const GpuGlComputeRecon &) = delete;
    GpuGlComputeRecon &operator=(const GpuGlComputeRecon &) = delete;

    /* Compile all Dual-ISO recon compute shaders against ctx. Fails closed
     * (returns false and sets shaderFailed()) if any shader fails. */
    bool ensurePrograms(GpuGlComputeContext &ctx, QString *reason = nullptr);
    void cleanup(GpuGlComputeContext &ctx);

    bool isReady() const { return m_programsReady && !m_shaderFailed; }
    // The final blend shader statically uses SSBO bindings 0 through 10.
    static constexpr bool storageSupported(int computeBlocks, int bindings)
    {
        return computeBlocks >= 11 && bindings >= 11;
    }
    bool shaderFailed() const { return m_shaderFailed; }
    const QString &lastError() const { return m_lastError; }

    /* Run Dual-ISO reconstruction from host 14-bit Bayer input into an
     * existing GL_R16 output texture (zero readback). */
    bool runToR16GlTexture(GpuGlComputeContext &ctx,
                           const uint16_t *rawInputBayer14,
                           size_t rawInputBayer14Words,
                           const llrpGpuPlaybackReconState_t *state,
                           unsigned int outR16GlTexture,
                           llrpGpuPlaybackReconTiming_t *timing = nullptr,
                           QString *reason = nullptr);

#ifdef MLVAPP_GL_RECON_PARITY_PROBE
    // The hardware probe exercises the driver's actual compile-error path.
    void injectInvalidKernelForTest() { m_invalidKernelForTest = true; }
private:
    bool m_invalidKernelForTest = false;
public:
#endif
    /* Introspection for unit tests. */
    static const std::vector<ShaderSpec> &shaderSpecs();

private:
    enum KernelId
    {
        kPromoteMatch = 0,
        kMean23,
        kBorderTopRows,
        kBorderBotRows,
        kBorderCols,
        kChromaSmooth2x2,
        kFullres,
        kFullresPhaseBalance,
        kMixHalfres,
        kAliasInit,
        kAliasRank,
        kAliasGauss,
        kAliasGray,
        kOverMark,
        kOverBorderCopy,
        kOverBlur,
        kFinalBlend,
        kConvert16,
        kReducedIsoPeriodNotch,
        kKernelCount
    };

    bool ensureClipBuffers(GpuGlComputeContext &ctx, int width, int height);
    bool ensureLutsUploaded(GpuGlComputeContext &ctx, const llrpGpuPlaybackReconState_t *state);

    quint64 m_ownerGeneration = 0;
    GLuint m_programs[kKernelCount] = {};
    bool m_programsReady = false;
    bool m_shaderFailed = false;
    QString m_lastError;

    int m_allocatedWidth = 0;
    int m_allocatedHeight = 0;

    /* Per-clip device SSBOs */
    GpuGlComputeContext::Ssbo m_bufIn;
    GpuGlComputeContext::Ssbo m_bufRaw32;
    GpuGlComputeContext::Ssbo m_bufDark;
    GpuGlComputeContext::Ssbo m_bufBright;
    GpuGlComputeContext::Ssbo m_bufFullres;
    GpuGlComputeContext::Ssbo m_bufHalfres;
    GpuGlComputeContext::Ssbo m_bufFullresSmooth;
    GpuGlComputeContext::Ssbo m_bufHalfresSmooth;
    GpuGlComputeContext::Ssbo m_bufChromaTmp;
    GpuGlComputeContext::Ssbo m_bufAlias;
    GpuGlComputeContext::Ssbo m_bufAliasAux;
    GpuGlComputeContext::Ssbo m_bufOver;
    GpuGlComputeContext::Ssbo m_bufOverAux;
    GpuGlComputeContext::Ssbo m_bufOut16;

    /* Cached LUT SSBOs */
    GpuGlComputeContext::Ssbo m_lutRaw2ev;
    GpuGlComputeContext::Ssbo m_lutEv2raw;
    GpuGlComputeContext::Ssbo m_lutMixCurve;
    GpuGlComputeContext::Ssbo m_lutFullresCurve;
    GpuGlComputeContext::Ssbo m_lutRandn05;

    uint64_t m_cachedLutGeneration = 0;
    const int *m_cachedRaw2evPtr = nullptr;
    const int *m_cachedEv2rawPtr = nullptr;
    const double *m_cachedMixCurvePtr = nullptr;
    const double *m_cachedFullresCurvePtr = nullptr;
    const float *m_cachedRandn05Ptr = nullptr;
    bool m_lutsUploaded = false;

    /* Reusable host scratch for double->float curve conversion */
    std::vector<float> m_curveScratch;
    std::vector<uint32_t> m_packedInScratch;
};

#endif // GPUGLCOMPUTERECON_H
