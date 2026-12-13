/*!
 * \file GpuGlComputeContext.cpp
 * \brief OpenGL 4.3+ Compute Shader context, program cache, and SSBO helpers.
 */
#include "GpuGlComputeContext.h"

#include <QByteArray>
#include <QCryptographicHash>
#include <QDataStream>
#include <QDir>
#include <QFile>
#include <QIODevice>
#include <QSaveFile>
#include <QStandardPaths>
#include <QSurfaceFormat>

#include <cstring>

#ifndef GL_COMPUTE_SHADER
#define GL_COMPUTE_SHADER 0x91B9
#endif
#ifndef GL_SHADER_STORAGE_BUFFER
#define GL_SHADER_STORAGE_BUFFER 0x90D2
#endif
#ifndef GL_SHADER_STORAGE_BARRIER_BIT
#define GL_SHADER_STORAGE_BARRIER_BIT 0x00002000
#endif
#ifndef GL_SHADER_IMAGE_ACCESS_BARRIER_BIT
#define GL_SHADER_IMAGE_ACCESS_BARRIER_BIT 0x00000020
#endif
#ifndef GL_TEXTURE_FETCH_BARRIER_BIT
#define GL_TEXTURE_FETCH_BARRIER_BIT 0x00000008
#endif
#ifndef GL_PROGRAM_BINARY_LENGTH
#define GL_PROGRAM_BINARY_LENGTH 0x8741
#endif
#ifndef GL_NUM_PROGRAM_BINARY_FORMATS
#define GL_NUM_PROGRAM_BINARY_FORMATS 0x87FE
#endif
#ifndef GL_PROGRAM_BINARY_RETRIEVABLE_HINT
#define GL_PROGRAM_BINARY_RETRIEVABLE_HINT 0x8257
#endif
#ifndef GL_DYNAMIC_COPY
#define GL_DYNAMIC_COPY 0x88EA
#endif

namespace
{
constexpr quint32 kProgramBinaryCacheMagic = 0x4D4C5643u; // 'MLVC'
constexpr quint32 kProgramBinaryCacheVersion = 1u;
}

const char *GpuGlComputeContext::computeRefusalReason(int glMajorVersion,
                                                      int glMinorVersion,
                                                      bool isSoftwareRenderer,
                                                      bool isCoreProfile)
{
    if (isSoftwareRenderer) return "software_renderer";
    if (isCoreProfile) return "core_profile_unsupported";
    if (glMajorVersion < 4 || (glMajorVersion == 4 && glMinorVersion < 3))
        return "opengl_below_4_3";
    return "";
}

bool GpuGlComputeContext::isEligible(int glMajorVersion,
                                     int glMinorVersion,
                                     bool isSoftwareRenderer,
                                     bool isCoreProfile)
{
    return computeRefusalReason(
        glMajorVersion, glMinorVersion, isSoftwareRenderer, isCoreProfile)[0] == '\0';
}

bool GpuGlComputeContext::initialize(QOpenGLContext *context,
                                     const QString &rendererDescription,
                                     bool isSoftwareRenderer,
                                     QString *reason)
{
    reset();
    if (!context || !context->isValid())
    {
        if (reason) *reason = QStringLiteral("OpenGL context is invalid");
        return false;
    }

    const QSurfaceFormat fmt = context->format();
    const int major = fmt.majorVersion();
    const int minor = fmt.minorVersion();
    const bool isCore = (fmt.profile() == QSurfaceFormat::CoreProfile);

    const char *refusal = computeRefusalReason(major, minor, isSoftwareRenderer, isCore);
    if (refusal[0] != '\0')
    {
        if (reason)
        {
            *reason = QStringLiteral("GL 4.3 compute ineligible (%1, GL %2.%3, renderer=%4)")
                          .arg(QString::fromLatin1(refusal))
                          .arg(major)
                          .arg(minor)
                          .arg(rendererDescription);
        }
        return false;
    }

    QOpenGLExtraFunctions *extra = context->extraFunctions();
    if (!extra)
    {
        if (reason) *reason = QStringLiteral("QOpenGLExtraFunctions unavailable");
        return false;
    }

    m_context = context;
    m_gl = extra;
    m_rendererDescription = rendererDescription;
    m_glMajorVersion = major;
    m_glMinorVersion = minor;

    GLint numFormats = 0;
    m_gl->glGetIntegerv(GL_NUM_PROGRAM_BINARY_FORMATS, &numFormats);
    m_supportsProgramBinary =
        (numFormats > 0) && context->hasExtension(QByteArrayLiteral("GL_ARB_get_program_binary"));

    m_ready = true;
    if (reason) reason->clear();
    return true;
}

void GpuGlComputeContext::reset()
{
    m_context = nullptr;
    m_gl = nullptr;
    m_rendererDescription.clear();
    m_glMajorVersion = 0;
    m_glMinorVersion = 0;
    m_supportsProgramBinary = false;
    m_ready = false;
}

QString GpuGlComputeContext::binaryCacheDirectory()
{
    QString base = QStandardPaths::writableLocation(QStandardPaths::CacheLocation);
    if (base.isEmpty()) base = QDir::tempPath();
    return QDir(base).filePath(QStringLiteral("gl_compute_cache"));
}

QString GpuGlComputeContext::computeCacheHash(const QString &rendererDescription,
                                              int glMajor,
                                              int glMinor,
                                              const QString &cacheKey,
                                              const char *glslSource)
{
    QCryptographicHash hash(QCryptographicHash::Sha256);
    hash.addData(rendererDescription.toUtf8());
    hash.addData(QByteArrayLiteral("|"));
    hash.addData(QByteArray::number(glMajor));
    hash.addData(QByteArrayLiteral("."));
    hash.addData(QByteArray::number(glMinor));
    hash.addData(QByteArrayLiteral("|"));
    hash.addData(cacheKey.toUtf8());
    hash.addData(QByteArrayLiteral("|"));
    if (glslSource)
    {
        hash.addData(QByteArray(glslSource, static_cast<qsizetype>(std::strlen(glslSource))));
    }
    return QString::fromLatin1(hash.result().toHex());
}

bool GpuGlComputeContext::tryLoadProgramBinary(GLuint program, const QString &cacheFilePath)
{
    if (!m_supportsProgramBinary || !m_gl || program == 0) return false;
    QFile file(cacheFilePath);
    if (!file.open(QIODevice::ReadOnly)) return false;

    QDataStream stream(&file);
    stream.setVersion(QDataStream::Qt_5_15);
    quint32 magic = 0;
    quint32 version = 0;
    quint32 binaryFormat = 0;
    QByteArray binaryData;
    stream >> magic >> version >> binaryFormat >> binaryData;
    if (stream.status() != QDataStream::Ok
        || magic != kProgramBinaryCacheMagic
        || version != kProgramBinaryCacheVersion
        || binaryData.isEmpty())
    {
        return false;
    }

    m_gl->glProgramBinary(program,
                          static_cast<GLenum>(binaryFormat),
                          binaryData.constData(),
                          static_cast<GLsizei>(binaryData.size()));
    GLint linkStatus = GL_FALSE;
    m_gl->glGetProgramiv(program, GL_LINK_STATUS, &linkStatus);
    return linkStatus == GL_TRUE;
}

void GpuGlComputeContext::saveProgramBinary(GLuint program, const QString &cacheFilePath)
{
    if (!m_supportsProgramBinary || !m_gl || program == 0) return;

    GLint binaryLength = 0;
    m_gl->glGetProgramiv(program, GL_PROGRAM_BINARY_LENGTH, &binaryLength);
    if (binaryLength <= 0 || binaryLength > 32 * 1024 * 1024) return;

    QByteArray binaryData(binaryLength, Qt::Uninitialized);
    GLsizei writtenLength = 0;
    GLenum binaryFormat = 0;
    m_gl->glGetProgramBinary(program,
                             binaryLength,
                             &writtenLength,
                             &binaryFormat,
                             binaryData.data());
    if (writtenLength <= 0 || writtenLength > binaryLength) return;
    binaryData.resize(writtenLength);

    QDir().mkpath(QFileInfo(cacheFilePath).absolutePath());
    QSaveFile file(cacheFilePath);
    if (!file.open(QIODevice::WriteOnly)) return;
    QDataStream stream(&file);
    stream.setVersion(QDataStream::Qt_5_15);
    stream << kProgramBinaryCacheMagic
           << kProgramBinaryCacheVersion
           << static_cast<quint32>(binaryFormat)
           << binaryData;
    file.commit();
}

GLuint GpuGlComputeContext::compileComputeProgram(const QString &cacheKey,
                                                  const char *glslSource,
                                                  QString *logOut)
{
    if (!isReady() || !glslSource || glslSource[0] == '\0')
    {
        if (logOut) *logOut = QStringLiteral("Compute context not ready or empty shader source");
        return 0;
    }

    const GLuint program = m_gl->glCreateProgram();
    if (program == 0)
    {
        if (logOut) *logOut = QStringLiteral("glCreateProgram failed");
        return 0;
    }

    const QString cacheHash = computeCacheHash(
        m_rendererDescription, m_glMajorVersion, m_glMinorVersion, cacheKey, glslSource);
    const QString cachePath =
        QDir(binaryCacheDirectory()).filePath(cacheHash + QStringLiteral(".bin"));

    if (m_supportsProgramBinary && tryLoadProgramBinary(program, cachePath))
    {
        if (logOut) logOut->clear();
        return program;
    }

    const GLuint shader = m_gl->glCreateShader(GL_COMPUTE_SHADER);
    if (shader == 0)
    {
        m_gl->glDeleteProgram(program);
        if (logOut) *logOut = QStringLiteral("glCreateShader(GL_COMPUTE_SHADER) failed");
        return 0;
    }

    const GLchar *srcPtr = glslSource;
    m_gl->glShaderSource(shader, 1, &srcPtr, nullptr);
    m_gl->glCompileShader(shader);

    GLint compileStatus = GL_FALSE;
    m_gl->glGetShaderiv(shader, GL_COMPILE_STATUS, &compileStatus);
    if (compileStatus != GL_TRUE)
    {
        GLint logLen = 0;
        m_gl->glGetShaderiv(shader, GL_INFO_LOG_LENGTH, &logLen);
        QByteArray logBuf(logLen > 1 ? logLen : 1, '\0');
        if (logLen > 1)
        {
            m_gl->glGetShaderInfoLog(shader, logLen, nullptr, logBuf.data());
        }
        if (logOut)
        {
            *logOut = QStringLiteral("Compute shader '%1' compile failed: %2")
                          .arg(cacheKey, QString::fromUtf8(logBuf.constData()));
        }
        m_gl->glDeleteShader(shader);
        m_gl->glDeleteProgram(program);
        return 0;
    }

    if (m_supportsProgramBinary)
    {
        m_gl->glProgramParameteri(program, GL_PROGRAM_BINARY_RETRIEVABLE_HINT, GL_TRUE);
    }
    m_gl->glAttachShader(program, shader);
    m_gl->glLinkProgram(program);
    m_gl->glDetachShader(program, shader);
    m_gl->glDeleteShader(shader);

    GLint linkStatus = GL_FALSE;
    m_gl->glGetProgramiv(program, GL_LINK_STATUS, &linkStatus);
    if (linkStatus != GL_TRUE)
    {
        GLint logLen = 0;
        m_gl->glGetProgramiv(program, GL_INFO_LOG_LENGTH, &logLen);
        QByteArray logBuf(logLen > 1 ? logLen : 1, '\0');
        if (logLen > 1)
        {
            m_gl->glGetProgramInfoLog(program, logLen, nullptr, logBuf.data());
        }
        if (logOut)
        {
            *logOut = QStringLiteral("Compute program '%1' link failed: %2")
                          .arg(cacheKey, QString::fromUtf8(logBuf.constData()));
        }
        m_gl->glDeleteProgram(program);
        return 0;
    }

    if (m_supportsProgramBinary)
    {
        saveProgramBinary(program, cachePath);
    }
    if (logOut) logOut->clear();
    return program;
}

void GpuGlComputeContext::deleteProgram(GLuint &program)
{
    if (program != 0 && m_gl)
    {
        m_gl->glDeleteProgram(program);
    }
    program = 0;
}

void GpuGlComputeContext::useProgram(GLuint program)
{
    if (m_gl) m_gl->glUseProgram(program);
}

void GpuGlComputeContext::dispatch2D(int width, int height, int localSizeX, int localSizeY)
{
    if (!m_gl || width <= 0 || height <= 0 || localSizeX <= 0 || localSizeY <= 0) return;
    const GLuint gx = static_cast<GLuint>((width + localSizeX - 1) / localSizeX);
    const GLuint gy = static_cast<GLuint>((height + localSizeY - 1) / localSizeY);
    m_gl->glDispatchCompute(gx, gy, 1);
}

void GpuGlComputeContext::dispatch1D(int count, int localSizeX)
{
    if (!m_gl || count <= 0 || localSizeX <= 0) return;
    const GLuint gx = static_cast<GLuint>((count + localSizeX - 1) / localSizeX);
    m_gl->glDispatchCompute(gx, 1, 1);
}

void GpuGlComputeContext::dispatchGroups(GLuint groupsX, GLuint groupsY, GLuint groupsZ)
{
    if (!m_gl || groupsX == 0 || groupsY == 0 || groupsZ == 0) return;
    m_gl->glDispatchCompute(groupsX, groupsY, groupsZ);
}

void GpuGlComputeContext::memoryBarrier(GLbitfield barriers)
{
    if (m_gl) m_gl->glMemoryBarrier(barriers);
}

void GpuGlComputeContext::memoryBarrierSsbo()
{
    memoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT);
}

void GpuGlComputeContext::memoryBarrierImage()
{
    memoryBarrier(GL_SHADER_IMAGE_ACCESS_BARRIER_BIT | GL_TEXTURE_FETCH_BARRIER_BIT);
}

bool GpuGlComputeContext::Ssbo::ensureAllocated(GpuGlComputeContext &ctx,
                                              size_t bytes,
                                              const void *initialData,
                                              GLenum usage)
{
    if (!ctx.isReady() || bytes == 0) return false;
    QOpenGLExtraFunctions *gl = ctx.gl();
    if (id == 0)
    {
        gl->glGenBuffers(1, &id);
        if (id == 0) return false;
    }
    if (byteSize < bytes || initialData != nullptr)
    {
        gl->glBindBuffer(GL_SHADER_STORAGE_BUFFER, id);
        gl->glBufferData(GL_SHADER_STORAGE_BUFFER,
                         static_cast<GLsizeiptr>(bytes),
                         initialData,
                         usage);
        gl->glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
        byteSize = bytes;
    }
    return true;
}

bool GpuGlComputeContext::Ssbo::upload(GpuGlComputeContext &ctx,
                                     size_t bytes,
                                     const void *data,
                                     size_t offset)
{
    if (!ctx.isReady() || !data || bytes == 0) return false;
    if (!ensureAllocated(ctx, offset + bytes)) return false;
    QOpenGLExtraFunctions *gl = ctx.gl();
    gl->glBindBuffer(GL_SHADER_STORAGE_BUFFER, id);
    gl->glBufferSubData(GL_SHADER_STORAGE_BUFFER,
                        static_cast<GLintptr>(offset),
                        static_cast<GLsizeiptr>(bytes),
                        data);
    gl->glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
    return true;
}

void GpuGlComputeContext::Ssbo::bindBase(GpuGlComputeContext &ctx, GLuint bindingIndex) const
{
    if (ctx.isReady() && id != 0)
    {
        ctx.gl()->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, bindingIndex, id);
    }
}

void GpuGlComputeContext::Ssbo::destroy(GpuGlComputeContext &ctx)
{
    if (id != 0 && ctx.gl())
    {
        ctx.gl()->glDeleteBuffers(1, &id);
    }
    id = 0;
    byteSize = 0;
}
