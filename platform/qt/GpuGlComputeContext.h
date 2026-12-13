/*!
 * \file GpuGlComputeContext.h
 * \brief OpenGL 4.3+ Compute Shader context, program cache, and SSBO helpers.
 *
 * Phase 1 of the OpenGL 4.3+ Compute Shader GPU Debayering backend:
 *  - Capability check (GL >= 4.3, non-software renderer, non-core profile)
 *  - #version 430 compute shader compile/link with GL_ARB_get_program_binary disk cache
 *  - dispatch2D / memoryBarrier / persistent SSBO helpers
 */
#ifndef GPUGLCOMPUTECONTEXT_H
#define GPUGLCOMPUTECONTEXT_H

#include <QOpenGLContext>
#include <QOpenGLExtraFunctions>
#include <QString>

#include <cstddef>
#include <cstdint>

class GpuGlComputeContext
{
public:
    struct Ssbo
    {
        GLuint id = 0;
        size_t byteSize = 0;

        bool ensureAllocated(GpuGlComputeContext &ctx,
                             size_t bytes,
                             const void *initialData = nullptr,
                             GLenum usage = 0x88EA /* GL_DYNAMIC_COPY */);
        bool upload(GpuGlComputeContext &ctx,
                    size_t bytes,
                    const void *data,
                    size_t offset = 0);
        void bindBase(GpuGlComputeContext &ctx, GLuint bindingIndex) const;
        void destroy(GpuGlComputeContext &ctx);
    };

    GpuGlComputeContext() = default;
    ~GpuGlComputeContext() = default;

    GpuGlComputeContext(const GpuGlComputeContext &) = delete;
    GpuGlComputeContext &operator=(const GpuGlComputeContext &) = delete;

    /* Pure capability gate (unit-testable without a live GL context). */
    static const char *computeRefusalReason(int glMajorVersion,
                                            int glMinorVersion,
                                            bool isSoftwareRenderer,
                                            bool isCoreProfile);
    static bool isEligible(int glMajorVersion,
                           int glMinorVersion,
                           bool isSoftwareRenderer,
                           bool isCoreProfile);

    /* Initialize against a current QOpenGLContext. Fails closed if GL < 4.3,
     * software renderer, core profile, or QOpenGLExtraFunctions is unavailable. */
    bool initialize(QOpenGLContext *context,
                    const QString &rendererDescription,
                    bool isSoftwareRenderer,
                    QString *reason = nullptr);
    void reset();

    bool isReady() const { return m_ready && m_gl != nullptr; }
    QOpenGLContext *glContext() const { return m_context; }
    QOpenGLExtraFunctions *gl() const { return m_gl; }
    bool supportsProgramBinary() const { return m_supportsProgramBinary; }
    const QString &rendererDescription() const { return m_rendererDescription; }
    int glMajorVersion() const { return m_glMajorVersion; }
    int glMinorVersion() const { return m_glMinorVersion; }

    /* Compile & link a GLSL #version 430 compute shader program, using the disk
     * program-binary cache when GL_ARB_get_program_binary is supported.
     * Returns 0 on failure and populates logOut if non-null. */
    GLuint compileComputeProgram(const QString &cacheKey,
                                 const char *glslSource,
                                 QString *logOut = nullptr);
    void deleteProgram(GLuint &program);

    void useProgram(GLuint program);
    void dispatch2D(int width, int height, int localSizeX = 16, int localSizeY = 16);
    void dispatch1D(int count, int localSizeX = 256);
    void dispatchGroups(GLuint groupsX, GLuint groupsY = 1, GLuint groupsZ = 1);
    void memoryBarrier(GLbitfield barriers);
    void memoryBarrierSsbo();
    void memoryBarrierImage();

    static QString binaryCacheDirectory();
    static QString computeCacheHash(const QString &rendererDescription,
                                    int glMajor,
                                    int glMinor,
                                    const QString &cacheKey,
                                    const char *glslSource);

private:
    bool tryLoadProgramBinary(GLuint program, const QString &cacheFilePath);
    void saveProgramBinary(GLuint program, const QString &cacheFilePath);

    QOpenGLContext *m_context = nullptr;
    QOpenGLExtraFunctions *m_gl = nullptr;
    QString m_rendererDescription;
    int m_glMajorVersion = 0;
    int m_glMinorVersion = 0;
    bool m_supportsProgramBinary = false;
    bool m_ready = false;
};

#endif // GPUGLCOMPUTECONTEXT_H
