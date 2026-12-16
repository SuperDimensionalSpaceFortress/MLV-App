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

#include <atomic>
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
#ifndef GL_TEXTURE_UPDATE_BARRIER_BIT
#define GL_TEXTURE_UPDATE_BARRIER_BIT 0x00000100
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
// v2 (r1 A8): the record carries the identity it was saved for; a v1 record is refused.
constexpr quint32 kProgramBinaryCacheVersion = 2u;

// r1b A25: the raw UTF-16 code units, so lone surrogates (which UTF-8 conversion replaces)
// still hash distinctly.
QByteArray utf16Bytes(const QString &text)
{
    // r2b A33: plain int lengths (the Qt 5.10 size typedef is newer than the documented Qt 5.6
    // macOS/Linux minimum; Qt 6 widens int implicitly).
    return QByteArray(reinterpret_cast<const char *>(text.utf16()),
                      static_cast<int>(text.size()) * static_cast<int>(sizeof(char16_t)));
}

void addLengthPrefixedField(QCryptographicHash &hash, const QByteArray &field)
{
    hash.addData(QByteArray::number(static_cast<qlonglong>(field.size())));
    hash.addData(QByteArrayLiteral(":"));
    hash.addData(field);
    hash.addData(QByteArrayLiteral(";"));
}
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
    if (!context || !context->isValid() || context != QOpenGLContext::currentContext())
    {
        if (reason) *reason = QStringLiteral("OpenGL context is invalid or not current");
        return false;
    }
    // Reinitialization of the same live native context must not orphan its
    // objects. The destruction signal resets the token even on QObject reuse.
    const quint64 liveGeneration = context == m_context && isReady() ? m_generation : 0;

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

    reset();
    m_context = context;
    m_gl = extra;
    m_rendererDescription = rendererDescription;
    m_glMajorVersion = major;
    m_glMinorVersion = minor;
    {
        const GLubyte *version = m_gl->glGetString(GL_VERSION);
        m_driverVersion = version ? QString::fromLatin1(reinterpret_cast<const char *>(version)) : QString();
    }

    GLint numFormats = 0;
    m_gl->glGetIntegerv(GL_NUM_PROGRAM_BINARY_FORMATS, &numFormats);
    m_supportsProgramBinary = kProgramBinaryCacheEnabled
        && (numFormats > 0) && context->hasExtension(QByteArrayLiteral("GL_ARB_get_program_binary"));

    static std::atomic<quint64> s_generation{ 0 };
    m_generation = liveGeneration ? liveGeneration : ++s_generation;
    watchNativeContext(context);
    m_ready = true;
    if (reason) reason->clear();
    return true;
}

GpuGlComputeContext::~GpuGlComputeContext()
{
    QObject::disconnect(m_nativeContextWatch);
}

void GpuGlComputeContext::watchNativeContext(QOpenGLContext *context)
{
    if (m_ready && context != m_context) reset();
    QObject::disconnect(m_nativeContextWatch);
    m_nativeContextWatch = QMetaObject::Connection();
    if (!context) return;
    m_nativeContextWatch = QObject::connect(context, &QOpenGLContext::aboutToBeDestroyed, [this]()
    {
        ++m_nativeContextDestroyedCount;
        reset();
    });
}

void GpuGlComputeContext::reset()
{
    QObject::disconnect(m_nativeContextWatch);
    m_nativeContextWatch = QMetaObject::Connection();
    m_context = nullptr;
    m_gl = nullptr;
    m_rendererDescription.clear();
    m_driverVersion.clear();
    m_generation = 0;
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
                                              const char *glslSource,
                                              const QString &driverVersion)
{
    QCryptographicHash hash(QCryptographicHash::Sha256);
    addLengthPrefixedField(hash, utf16Bytes(rendererDescription));
    addLengthPrefixedField(hash, utf16Bytes(driverVersion));
    addLengthPrefixedField(hash, QByteArray::number(glMajor));
    addLengthPrefixedField(hash, QByteArray::number(glMinor));
    addLengthPrefixedField(hash, utf16Bytes(cacheKey));
    addLengthPrefixedField(
        hash,
        glslSource ? QByteArray(glslSource, static_cast<int>(std::strlen(glslSource))) : QByteArray());
    return QString::fromLatin1(hash.result().toHex());
}

QByteArray GpuGlComputeContext::encodeProgramBinaryCacheRecord(const QString &identity,
                                                               quint32 binaryFormat,
                                                               const QByteArray &binary)
{
    const QByteArray utf8Identity = identity.toUtf8();
    if (QString::fromUtf8(utf8Identity) != identity) return {};
    QByteArray record;
    QDataStream stream(&record, QIODevice::WriteOnly);
    stream.setVersion(QDataStream::Qt_5_6); // r2 A31/A33: exists from the documented Qt 5.6 minimum
    stream << kProgramBinaryCacheMagic << kProgramBinaryCacheVersion << utf8Identity << binaryFormat << binary;
    return record;
}

bool GpuGlComputeContext::decodeProgramBinaryCacheRecord(const QByteArray &record,
                                                         const QString &expectedIdentity,
                                                         quint32 *binaryFormat,
                                                         QByteArray *binary)
{
    if (expectedIdentity.isEmpty()) return false;
    const QByteArray utf8Identity = expectedIdentity.toUtf8();
    if (QString::fromUtf8(utf8Identity) != expectedIdentity) return false;
    QDataStream stream(record);
    stream.setVersion(QDataStream::Qt_5_6); // r2 A31/A33: same format as the encoder
    quint32 magic = 0;
    quint32 version = 0;
    QByteArray identity;
    quint32 format = 0;
    QByteArray data;
    stream >> magic >> version;
    if (stream.status() != QDataStream::Ok || magic != kProgramBinaryCacheMagic
        || version != kProgramBinaryCacheVersion)
    {
        return false;
    }
    stream >> identity >> format >> data;
    if (stream.status() != QDataStream::Ok || !stream.atEnd() || data.isEmpty()
        || identity != utf8Identity)
    {
        return false;
    }
    if (binaryFormat) *binaryFormat = format;
    if (binary) *binary = data;
    return true;
}

bool GpuGlComputeContext::tryLoadProgramBinary(GLuint program,
                                               const QString &cacheFilePath,
                                               const QString &expectedIdentity)
{
    if (!m_supportsProgramBinary || !m_gl || program == 0) return false;
    QFile file(cacheFilePath);
    if (!file.open(QIODevice::ReadOnly)) return false;
    if (file.size() > 33 * 1024 * 1024) return false;

    quint32 binaryFormat = 0;
    QByteArray binaryData;
    if (!decodeProgramBinaryCacheRecord(file.readAll(), expectedIdentity, &binaryFormat, &binaryData))
    {
        return false;
    }
    if (!workOk()) return false;

    m_gl->glProgramBinary(program,
                          static_cast<GLenum>(binaryFormat),
                          binaryData.constData(),
                          static_cast<GLsizei>(binaryData.size()));
    GLint linkStatus = GL_FALSE;
    m_gl->glGetProgramiv(program, GL_LINK_STATUS, &linkStatus);
    // r1c A29: a rejected binary (e.g. GL_INVALID_ENUM for an unsupported format) must not leave
    // an error pending for a later, unrelated check to consume.
    const bool clean = drainGlErrors();
    return clean && linkStatus == GL_TRUE;
}

void GpuGlComputeContext::saveProgramBinary(GLuint program,
                                            const QString &cacheFilePath,
                                            const QString &identity)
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
    file.write(encodeProgramBinaryCacheRecord(identity, static_cast<quint32>(binaryFormat), binaryData));
    file.commit();
}

GLuint GpuGlComputeContext::compileComputeProgram(const QString &cacheKey,
                                                  const char *glslSource,
                                                  QString *logOut)
{
    if (!glslSource || glslSource[0] == '\0')
    {
        if (logOut) *logOut = QStringLiteral("Empty compute shader source");
        return 0;
    }
    const auto refuseProgram = [this, logOut](GLuint program, GLuint shader = 0)
    {
        if (shader && isCurrent()) m_gl->glDeleteShader(shader);
        deleteProgram(program);
        if (logOut) *logOut = QStringLiteral("Compute shader compilation interrupted by context failure or suppression");
        return GLuint(0);
    };
    if (!workOk()) return refuseProgram(0);

    const GLuint program = m_gl->glCreateProgram();
    if (program == 0)
    {
        if (logOut) *logOut = QStringLiteral("glCreateProgram failed");
        return 0;
    }

    const QString cacheHash = computeCacheHash(
        m_rendererDescription, m_glMajorVersion, m_glMinorVersion, cacheKey, glslSource, m_driverVersion);
    const QString cachePath =
        QDir(binaryCacheDirectory()).filePath(cacheHash + QStringLiteral(".bin"));

    if (m_supportsProgramBinary && tryLoadProgramBinary(program, cachePath, cacheHash))
    {
        if (!workOk()) return refuseProgram(program);
        if (logOut) logOut->clear();
        return program;
    }
    if (!workOk()) return refuseProgram(program);

    const GLuint shader = m_gl->glCreateShader(GL_COMPUTE_SHADER);
    if (shader == 0)
    {
        m_gl->glDeleteProgram(program);
        if (logOut) *logOut = QStringLiteral("glCreateShader(GL_COMPUTE_SHADER) failed");
        return 0;
    }

    const GLchar *srcPtr = glslSource;
    m_gl->glShaderSource(shader, 1, &srcPtr, nullptr);
    if (!workOk()) return refuseProgram(program, shader);
    m_gl->glCompileShader(shader);
    if (!workOk()) return refuseProgram(program, shader);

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
    if (!workOk()) return refuseProgram(program, shader);
    m_gl->glLinkProgram(program);
    if (!workOk()) return refuseProgram(program, shader);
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
        saveProgramBinary(program, cachePath, cacheHash);
    }
    if (!workOk()) return refuseProgram(program);
    if (logOut) logOut->clear();
    return program;
}

void GpuGlComputeContext::deleteProgram(GLuint &program)
{
    if (!isCurrent()) return;
    if (program != 0 && m_gl)
    {
        m_gl->glDeleteProgram(program);
    }
    program = 0;
}

bool GpuGlComputeContext::beginWork()
{
    m_failedWork = false;
    return workOk();
}

bool GpuGlComputeContext::workOk()
{
    // A skipped kernel invalidates the whole output, even if the session state
    // changes again before the final texture handoff.
    if (!isReady() || !isCurrent() || !drainGlErrors() || (m_suppressed && m_suppressed()))
        m_failedWork = true;
    return !m_failedWork;
}

void GpuGlComputeContext::useProgram(GLuint program)
{
    if (m_gl && isCurrent()) m_gl->glUseProgram(program);
}

GLuint GpuGlComputeContext::dispatchGroupCount(int count, int localSize)
{
    if (count <= 0 || localSize <= 0) return 0;
    const unsigned int c = static_cast<unsigned int>(count);
    const unsigned int l = static_cast<unsigned int>(localSize);
    return static_cast<GLuint>(c / l + ((c % l) != 0u ? 1u : 0u));
}

bool GpuGlComputeContext::drainGlErrors()
{
    if (!m_gl || !isCurrent()) return false;
    bool clean = true;
    // Bounded: a lost context may report GL_CONTEXT_LOST on every call.
    for (int i = 0; i < 32; ++i)
    {
        if (m_gl->glGetError() == GL_NO_ERROR) return clean;
        clean = false;
    }
    return false;
}

void GpuGlComputeContext::dispatch2D(int width, int height, int localSizeX, int localSizeY)
{
    const GLuint gx = dispatchGroupCount(width, localSizeX);
    const GLuint gy = dispatchGroupCount(height, localSizeY);
    dispatchGroups(gx, gy, 1);
}

void GpuGlComputeContext::dispatch1D(int count, int localSizeX)
{
    const GLuint gx = dispatchGroupCount(count, localSizeX);
    dispatchGroups(gx, 1, 1);
}

void GpuGlComputeContext::dispatchGroups(GLuint groupsX, GLuint groupsY, GLuint groupsZ)
{
    if (!groupsX || !groupsY || !groupsZ || !workOk())
    {
        m_failedWork = true;
        return;
    }
    m_gl->glDispatchCompute(groupsX, groupsY, groupsZ);
    ++m_dispatchCount;
    // A concurrent fault cannot cancel a driver call already in progress.
    // Poison its result immediately and refuse all subsequent dispatches.
    if (m_suppressed && m_suppressed()) m_failedWork = true;
}

void GpuGlComputeContext::memoryBarrier(GLbitfield barriers)
{
    if (m_gl && isCurrent()) m_gl->glMemoryBarrier(barriers);
}

void GpuGlComputeContext::memoryBarrierSsbo()
{
    memoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT);
}

void GpuGlComputeContext::memoryBarrierImage()
{
    // glGetTexImage in the sampled validation path is a texture update access.
    memoryBarrier(GL_SHADER_IMAGE_ACCESS_BARRIER_BIT | GL_TEXTURE_FETCH_BARRIER_BIT
                  | GL_TEXTURE_UPDATE_BARRIER_BIT);
}

bool GpuGlComputeContext::Ssbo::ensureAllocated(GpuGlComputeContext &ctx,
                                              size_t bytes,
                                              const void *initialData,
                                              GLenum usage)
{
    if (!ctx.isReady() || !ctx.isCurrent() || bytes == 0 || bytes > size_t(PTRDIFF_MAX)) return false;
    if (id && ownerGeneration != ctx.generation()) return false;
    QOpenGLExtraFunctions *gl = ctx.gl();
    if (id == 0)
    {
        gl->glGenBuffers(1, &id);
        if (id == 0) return false;
        ownerGeneration = ctx.generation();
    }
    if (byteSize < bytes || initialData != nullptr)
    {
        if (!ctx.workOk()) return false;
        gl->glBindBuffer(GL_SHADER_STORAGE_BUFFER, id);
        gl->glBufferData(GL_SHADER_STORAGE_BUFFER,
                         static_cast<GLsizeiptr>(bytes),
                         initialData,
                         usage);
        gl->glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
        // r1 A4: a failed store (GL_OUT_OF_MEMORY) leaves no usable capacity; record none, so the
        // next call retries the allocation instead of skipping it.
        if (!ctx.drainGlErrors())
        {
            byteSize = 0;
            return false;
        }
        byteSize = bytes;
    }
    return true;
}

bool GpuGlComputeContext::Ssbo::upload(GpuGlComputeContext &ctx,
                                     size_t bytes,
                                     const void *data,
                                     size_t offset)
{
    if (!ctx.isReady() || !data || !uploadFits(byteSize, offset, bytes)) return false;
    if (!ensureAllocated(ctx, offset + bytes)) return false;
    QOpenGLExtraFunctions *gl = ctx.gl();
    if (!ctx.workOk()) return false;
    gl->glBindBuffer(GL_SHADER_STORAGE_BUFFER, id);
    gl->glBufferSubData(GL_SHADER_STORAGE_BUFFER,
                        static_cast<GLintptr>(offset),
                        static_cast<GLsizeiptr>(bytes),
                        data);
    gl->glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
    return ctx.drainGlErrors();
}

void GpuGlComputeContext::Ssbo::bindBase(GpuGlComputeContext &ctx, GLuint bindingIndex) const
{
    if (ctx.isReady() && ctx.isCurrent() && ownerGeneration == ctx.generation() && id != 0)
    {
        ctx.gl()->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, bindingIndex, id);
    }
}

void GpuGlComputeContext::Ssbo::destroy(GpuGlComputeContext &ctx)
{
    if (!ctx.isCurrent() || ownerGeneration != ctx.generation()) return;
    if (id != 0 && ctx.gl())
    {
        ctx.gl()->glDeleteBuffers(1, &id);
    }
    id = 0;
    byteSize = 0;
    ownerGeneration = 0;
}
