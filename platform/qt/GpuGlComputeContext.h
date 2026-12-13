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

#include <QByteArray>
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
        quint64 ownerGeneration = 0;

        // Only a full upload may replace the store. Never discard a prefix
        // during an offset update, or add untrusted sizes before checking.
        static constexpr bool uploadFits(size_t capacity, size_t offset, size_t bytes)
        {
            return bytes && (offset == 0 || (offset < capacity && bytes <= capacity - offset));
        }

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
    ~GpuGlComputeContext();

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

    /* r2b A35: QOpenGLContext::create() on an already-created context destroys the native
     * context first (emitting aboutToBeDestroyed) and keeps the same QObject address, so the
     * pointer alone cannot tell the old native context from its replacement. initialize() calls
     * this; on that signal the wrapper resets (generation() becomes 0, isReady() false), so no
     * program or buffer made under the destroyed native context is accepted again. reset() and
     * the destructor disconnect it. */
    void watchNativeContext(QOpenGLContext *context);
    /* Times the watched native context was destroyed while this wrapper watched it. */
    quint64 nativeContextDestroyedCount() const { return m_nativeContextDestroyedCount; }

    /* r1c A21/A30: a cache record is self-labelled, so a record written into the cache directory
     * with the right label and another program's binary would link in its place. Until a loaded
     * program can be verified against its source, the binary cache is neither read nor written. */
    static constexpr bool kProgramBinaryCacheEnabled = false;

    bool isReady() const { return m_ready && m_gl != nullptr; }
    /* r1c A27: a fresh token per native context lifetime, so resources made before a native
     * context was re-created (same QOpenGLContext object) are never taken for the new one. */
    quint64 generation() const { return m_generation; }
    /* GL calls run in the current context; true only when that is this wrapper's context. */
    bool isCurrent() const { return m_context != nullptr && QOpenGLContext::currentContext() == m_context; }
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

    using SuppressionProbe = bool (*)();
    void setSuppressionProbe(SuppressionProbe probe) { m_suppressed = probe; }
    quint64 submittedDispatches() const { return m_dispatchCount; }
    bool beginWork();
    bool workOk();
    void useProgram(GLuint program);
    void dispatch2D(int width, int height, int localSizeX = 16, int localSizeY = 16);
    void dispatch1D(int count, int localSizeX = 256);
    void dispatchGroups(GLuint groupsX, GLuint groupsY = 1, GLuint groupsZ = 1);
    void memoryBarrier(GLbitfield barriers);
    void memoryBarrierSsbo();
    void memoryBarrierImage();

    /* Drains every pending GL error. Returns true when none was pending (r1 A4: a failed
     * allocation, upload or dispatch must refuse the frame, never be cached or presented). */
    bool drainGlErrors();

    /* ceil(count / localSize) without a signed overflow (r1 A16); 0 for a non-positive input. */
    static GLuint dispatchGroupCount(int count, int localSize);

    static QString binaryCacheDirectory();
    /* Every field is length-prefixed, so distinct tuples never encode to the same bytes (r1 A13);
     * driverVersion is GL_VERSION, so a driver update misses the stale binary (Grok G7). */
    static QString computeCacheHash(const QString &rendererDescription,
                                    int glMajor,
                                    int glMinor,
                                    const QString &cacheKey,
                                    const char *glslSource,
                                    const QString &driverVersion = QString());

    /* Program-binary cache record (r1 A8). The record names the identity (the cache hash) it was
     * saved for; decode refuses a record whose identity is not the requested one, so a file that
     * holds another program's binary is never linked in its place. */
    static QByteArray encodeProgramBinaryCacheRecord(const QString &identity,
                                                     quint32 binaryFormat,
                                                     const QByteArray &binary);
    static bool decodeProgramBinaryCacheRecord(const QByteArray &record,
                                               const QString &expectedIdentity,
                                               quint32 *binaryFormat,
                                               QByteArray *binary);

private:
    bool tryLoadProgramBinary(GLuint program, const QString &cacheFilePath, const QString &expectedIdentity);
    void saveProgramBinary(GLuint program, const QString &cacheFilePath, const QString &identity);

    SuppressionProbe m_suppressed = nullptr;
    quint64 m_dispatchCount = 0;
    bool m_failedWork = false;
    QOpenGLContext *m_context = nullptr;
    QOpenGLExtraFunctions *m_gl = nullptr;
    QMetaObject::Connection m_nativeContextWatch;
    quint64 m_nativeContextDestroyedCount = 0;
    QString m_rendererDescription;
    QString m_driverVersion;
    quint64 m_generation = 0;
    int m_glMajorVersion = 0;
    int m_glMinorVersion = 0;
    bool m_supportsProgramBinary = false;
    bool m_ready = false;
};

#endif // GPUGLCOMPUTECONTEXT_H
