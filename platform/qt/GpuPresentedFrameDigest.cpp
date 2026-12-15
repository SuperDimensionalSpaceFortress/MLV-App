/*!
 * \file GpuPresentedFrameDigest.cpp
 * \brief GPU-PREVIEW-PRESENTATION-RUNTIME-1 (D2): see GpuPresentedFrameDigest.h.
 */
#include "GpuPresentedFrameDigest.h"

#include <QByteArray>
#include <QOpenGLContext>
#include <QOpenGLExtraFunctions>
#include <QOpenGLFramebufferObject>

#include <algorithm>
#include <cstddef>

#ifndef GL_SHADER_STORAGE_BUFFER
#define GL_SHADER_STORAGE_BUFFER 0x90D2
#endif
#ifndef GL_SHADER_STORAGE_BARRIER_BIT
#define GL_SHADER_STORAGE_BARRIER_BIT 0x00002000
#endif
#ifndef GL_BUFFER_UPDATE_BARRIER_BIT
#define GL_BUFFER_UPDATE_BARRIER_BIT 0x00000200
#endif
#ifndef GL_COMPUTE_SHADER
#define GL_COMPUTE_SHADER 0x91B9
#endif
#ifndef GL_MAP_READ_BIT
#define GL_MAP_READ_BIT 0x0001
#endif
#ifndef GL_DYNAMIC_COPY
#define GL_DYNAMIC_COPY 0x88EA
#endif
#ifndef GL_RGBA8
#define GL_RGBA8 0x8058
#endif

namespace
{

/* SHA-256 (FIPS 180-4) over big-endian message words; msgWord(i) supplies word i of the PADDED message. */
const char *kShaCore = R"GLSL(
const uint K[64] = uint[64](
    0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
    0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
    0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
    0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
    0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
    0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
    0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
    0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u);
uint rotr(uint x, uint n) { return (x >> n) | (x << (32u - n)); }
uint paddedWord(uint idx, uint messageWords, uint lastIdx)
{
    if ( idx < messageWords ) return messageWord(idx);
    if ( idx == messageWords ) return 0x80000000u;
    if ( idx == lastIdx - 1u ) return messageWords >> 27;   // high half of the bit length (words * 32)
    if ( idx == lastIdx ) return messageWords << 5;          // low half
    return 0u;
}
void sha256(uint messageWords, out uint h[8])
{
    h[0] = 0x6a09e667u; h[1] = 0xbb67ae85u; h[2] = 0x3c6ef372u; h[3] = 0xa54ff53au;
    h[4] = 0x510e527fu; h[5] = 0x9b05688cu; h[6] = 0x1f83d9abu; h[7] = 0x5be0cd19u;
    uint blocks = (messageWords + 1u + 2u + 15u) / 16u;
    uint lastIdx = blocks * 16u - 1u;
    for ( uint b = 0u; b < blocks; ++b )
    {
        uint w[16];
        for ( uint i = 0u; i < 16u; ++i ) w[i] = paddedWord(b * 16u + i, messageWords, lastIdx);
        uint a = h[0], bb = h[1], c = h[2], d = h[3], e = h[4], f = h[5], g = h[6], hh = h[7];
        for ( uint t = 0u; t < 64u; ++t )
        {
            uint wt;
            if ( t < 16u ) wt = w[t];
            else
            {
                uint w15 = w[(t + 1u) & 15u];
                uint w2 = w[(t + 14u) & 15u];
                uint s0 = rotr(w15, 7u) ^ rotr(w15, 18u) ^ (w15 >> 3);
                uint s1 = rotr(w2, 17u) ^ rotr(w2, 19u) ^ (w2 >> 10);
                wt = w[t & 15u] + s0 + w[(t + 9u) & 15u] + s1;
                w[t & 15u] = wt;
            }
            uint S1 = rotr(e, 6u) ^ rotr(e, 11u) ^ rotr(e, 25u);
            uint ch = (e & f) ^ (~e & g);
            uint t1 = hh + S1 + ch + K[t] + wt;
            uint S0 = rotr(a, 2u) ^ rotr(a, 13u) ^ rotr(a, 22u);
            uint mj = (a & bb) ^ (a & c) ^ (bb & c);
            uint t2 = S0 + mj;
            hh = g; g = f; f = e; e = d + t1; d = c; c = bb; bb = a; a = t1 + t2;
        }
        h[0] += a; h[1] += bb; h[2] += c; h[3] += d; h[4] += e; h[5] += f; h[6] += g; h[7] += hh;
    }
}
)GLSL";

/* One invocation per IMAGE row (top row first): the target's GL row height-1-r holds image row r. */
const char *kRowHeader = R"GLSL(#version 430
layout(local_size_x = 64) in;
layout(binding = 0) uniform sampler2D presentedTarget;
layout(std430, binding = 1) writeonly buffer RowDigests { uint rowWords[]; };
uniform int targetWidth;
uniform int targetHeight;
int g_row;
uint messageWord(uint idx)
{
    vec4 c = texelFetch(presentedTarget, ivec2(int(idx), targetHeight - 1 - g_row), 0);
    uvec3 b = uvec3(round(clamp(c.rgb, 0.0, 1.0) * 255.0));
    return (b.r << 24) | (b.g << 16) | (b.b << 8) | 0xFFu;
}
)GLSL";

const char *kRowMain = R"GLSL(
void main()
{
    g_row = int(gl_GlobalInvocationID.x);
    if ( g_row >= targetHeight ) return;
    uint h[8];
    sha256(uint(targetWidth), h);
    for ( int i = 0; i < 8; ++i ) rowWords[g_row * 8 + i] = h[i];
}
)GLSL";

/* One invocation: SHA-256( be32(width) || be32(height) || row digests ). */
const char *kCombineHeader = R"GLSL(#version 430
layout(local_size_x = 1) in;
layout(std430, binding = 1) readonly buffer RowDigests { uint rowWords[]; };
layout(std430, binding = 2) writeonly buffer Digest { uint digestWords[8]; };
uniform int targetWidth;
uniform int targetHeight;
uint messageWord(uint idx)
{
    if ( idx == 0u ) return uint(targetWidth);
    if ( idx == 1u ) return uint(targetHeight);
    return rowWords[idx - 2u];
}
)GLSL";

const char *kCombineMain = R"GLSL(
void main()
{
    uint h[8];
    sha256(2u + 8u * uint(targetHeight), h);
    for ( int i = 0; i < 8; ++i ) digestWords[i] = h[i];
}
)GLSL";

unsigned int buildComputeProgram(QOpenGLExtraFunctions *gl, const QByteArray &source, QString *failure)
{
    const GLuint shader = gl->glCreateShader(GL_COMPUTE_SHADER);
    if ( !shader )
    {
        if ( failure ) *failure = QStringLiteral("gpu_digest_shader_create_failed");
        return 0;
    }
    const char *src = source.constData();
    gl->glShaderSource(shader, 1, &src, nullptr);
    gl->glCompileShader(shader);
    GLint ok = 0;
    gl->glGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
    if ( !ok )
    {
        char log[512] = { 0 };
        gl->glGetShaderInfoLog(shader, sizeof(log) - 1, nullptr, log);
        gl->glDeleteShader(shader);
        if ( failure ) *failure = QStringLiteral("gpu_digest_shader_compile_failed:") + QString::fromLatin1(log).simplified().left(160);
        return 0;
    }
    const GLuint program = gl->glCreateProgram();
    gl->glAttachShader(program, shader);
    gl->glLinkProgram(program);
    gl->glDeleteShader(shader);
    gl->glGetProgramiv(program, GL_LINK_STATUS, &ok);
    if ( !ok )
    {
        gl->glDeleteProgram(program);
        if ( failure ) *failure = QStringLiteral("gpu_digest_program_link_failed");
        return 0;
    }
    return program;
}

bool contextCanDigest(QOpenGLContext *ctx, QString *failure)
{
    if ( !ctx || !ctx->extraFunctions() )
    {
        if ( failure ) *failure = QStringLiteral("gpu_digest_no_context");
        return false;
    }
    const bool gl43 = !ctx->isOpenGLES() && ctx->format().version() >= qMakePair(4, 3);
    const bool ext = ctx->hasExtension(QByteArrayLiteral("GL_ARB_compute_shader"))
                  && ctx->hasExtension(QByteArrayLiteral("GL_ARB_shader_storage_buffer_object"));
    if ( !gl43 && !ext )
    {
        if ( failure ) *failure = QStringLiteral("gpu_digest_no_compute_shader");
        return false;
    }
    return true;
}

} // namespace

GpuPresentedFrameDigest::~GpuPresentedFrameDigest()
{
    // GL names are released by cleanup() with the context current; a context that is already gone took them along.
    delete m_target;
}

bool GpuPresentedFrameDigest::ensurePrograms(QOpenGLContext *ctx, QString *failure)
{
    if ( m_rowProgram && m_combineProgram ) return true;
    if ( m_programFailed )
    {
        if ( failure ) *failure = QStringLiteral("gpu_digest_program_unavailable");
        return false;
    }
    QOpenGLExtraFunctions *gl = ctx->extraFunctions();
    m_rowProgram = buildComputeProgram(gl, QByteArray(kRowHeader) + kShaCore + kRowMain, failure);
    if ( m_rowProgram )
        m_combineProgram = buildComputeProgram(gl, QByteArray(kCombineHeader) + kShaCore + kCombineMain, failure);
    if ( !m_rowProgram || !m_combineProgram )
    {
        m_programFailed = true;
        return false;
    }
    return true;
}

bool GpuPresentedFrameDigest::drawToTarget(QOpenGLContext *ctx, int width, int height,
                                           const std::function<void()> &draw, unsigned int restoreFbo,
                                           int restoreWidth, int restoreHeight, QString *failure)
{
    m_targetDrawn = false;
    if ( width <= 1 || height <= 1 )
    {
        if ( failure ) *failure = QStringLiteral("gpu_digest_bad_display_size");
        return false;
    }
    if ( !contextCanDigest(ctx, failure) ) return false;
    QOpenGLExtraFunctions *gl = ctx->extraFunctions();
    if ( !m_target || m_width != width || m_height != height )
    {
        // r2 continuation (adversary e5edc7ad A1): the FBO constructor allocates its texture on the ACTIVE unit and leaves
        // texture 0 bound there, which unbinds the screen draw's video texture or LUT on that unit before the redraw
        // below samples it. That unit's binding is restored, so the redraw samples exactly what the screen draw did.
        GLint activeUnit = GL_TEXTURE0;
        GLint boundTexture = 0;
        gl->glGetIntegerv(GL_ACTIVE_TEXTURE, &activeUnit);
        gl->glGetIntegerv(GL_TEXTURE_BINDING_2D, &boundTexture);
        delete m_target;
        m_target = new QOpenGLFramebufferObject(width, height, QOpenGLFramebufferObject::NoAttachment,
                                                GL_TEXTURE_2D, GL_RGBA8);
        m_width = width;
        m_height = height;
        gl->glActiveTexture(static_cast<GLenum>(activeUnit));
        gl->glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(boundTexture));
    }
    if ( !m_target->isValid() )
    {
        if ( failure ) *failure = QStringLiteral("gpu_digest_target_invalid");
        return false;
    }
    // an error left by an earlier call is not this pass's error (bounded: a lost context repeats one forever)
    for ( int i = 0; i < 8 && gl->glGetError() != GL_NO_ERROR; ++i ) {}
    const GLboolean dither = gl->glIsEnabled(GL_DITHER);
    gl->glBindFramebuffer(GL_FRAMEBUFFER, m_target->handle());
    gl->glViewport(0, 0, width, height);
    gl->glDisable(GL_DITHER);
    gl->glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
    gl->glClear(GL_COLOR_BUFFER_BIT);
    draw();
    if ( dither ) gl->glEnable(GL_DITHER);
    gl->glBindFramebuffer(GL_FRAMEBUFFER, restoreFbo);
    gl->glViewport(0, 0, restoreWidth > 0 ? restoreWidth : 1, restoreHeight > 0 ? restoreHeight : 1);
    const GLenum error = gl->glGetError();
    if ( error != GL_NO_ERROR )
    {
        if ( failure ) *failure = QStringLiteral("gpu_digest_draw_gl_error_0x%1").arg(error, 0, 16);
        return false;
    }
    m_targetDrawn = true;
    return true;
}

bool GpuPresentedFrameDigest::digestTarget(QOpenGLContext *ctx, QString *sha256Hex, QString *failure)
{
    if ( !m_targetDrawn || !m_target )
    {
        if ( failure ) *failure = QStringLiteral("gpu_digest_target_not_drawn");
        return false;
    }
    m_targetDrawn = false;   // one digest per drawn target: a stale target is never digested twice
    if ( !contextCanDigest(ctx, failure) || !ensurePrograms(ctx, failure) ) return false;
    QOpenGLExtraFunctions *gl = ctx->extraFunctions();
    for ( int i = 0; i < 8 && gl->glGetError() != GL_NO_ERROR; ++i ) {}

    const long long rowBytes = static_cast<long long>(m_height) * 32;
    if ( !m_rowBuffer ) gl->glGenBuffers(1, &m_rowBuffer);
    if ( !m_outBuffer )
    {
        gl->glGenBuffers(1, &m_outBuffer);
        gl->glBindBuffer(GL_SHADER_STORAGE_BUFFER, m_outBuffer);
        gl->glBufferData(GL_SHADER_STORAGE_BUFFER, 32, nullptr, GL_DYNAMIC_COPY);
    }
    if ( m_rowBufferBytes != rowBytes )
    {
        gl->glBindBuffer(GL_SHADER_STORAGE_BUFFER, m_rowBuffer);
        gl->glBufferData(GL_SHADER_STORAGE_BUFFER, rowBytes, nullptr, GL_DYNAMIC_COPY);
        m_rowBufferBytes = rowBytes;
    }

    gl->glActiveTexture(GL_TEXTURE0);
    gl->glBindTexture(GL_TEXTURE_2D, m_target->texture());
    gl->glUseProgram(m_rowProgram);
    gl->glUniform1i(gl->glGetUniformLocation(m_rowProgram, "presentedTarget"), 0);
    gl->glUniform1i(gl->glGetUniformLocation(m_rowProgram, "targetWidth"), m_width);
    gl->glUniform1i(gl->glGetUniformLocation(m_rowProgram, "targetHeight"), m_height);
    gl->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 1, m_rowBuffer);
    gl->glDispatchCompute(static_cast<GLuint>((m_height + 63) / 64), 1, 1);
    gl->glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT);

    gl->glUseProgram(m_combineProgram);
    gl->glUniform1i(gl->glGetUniformLocation(m_combineProgram, "targetWidth"), m_width);
    gl->glUniform1i(gl->glGetUniformLocation(m_combineProgram, "targetHeight"), m_height);
    gl->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 2, m_outBuffer);
    gl->glDispatchCompute(1, 1, 1);
    gl->glMemoryBarrier(GL_BUFFER_UPDATE_BARRIER_BIT);

    // The only transfer: 32 bytes of digest.
    gl->glBindBuffer(GL_SHADER_STORAGE_BUFFER, m_outBuffer);
    QString hex;
    bool unmapped = false;
    if ( const void *mapped = gl->glMapBufferRange(GL_SHADER_STORAGE_BUFFER, 0, 32, GL_MAP_READ_BIT) )
    {
        const unsigned int *words = static_cast<const unsigned int *>(mapped);
        for ( int i = 0; i < 8; ++i ) hex += QStringLiteral("%1").arg(words[i], 8, 16, QLatin1Char('0'));
        // r2 (adversary A18 on 58c1e858): GL_FALSE means the store was corrupted while mapped: the words are not the digest
        unmapped = gl->glUnmapBuffer(GL_SHADER_STORAGE_BUFFER) == GL_TRUE;
    }
    if ( !unmapped ) hex.clear();
    gl->glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
    gl->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 1, 0);
    gl->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 2, 0);
    gl->glUseProgram(0);
    gl->glBindTexture(GL_TEXTURE_2D, 0);
    const GLenum error = gl->glGetError();
    if ( hex.size() != 64 || error != GL_NO_ERROR )
    {
        if ( failure )
            *failure = hex.size() != 64 ? QStringLiteral("gpu_digest_map_or_unmap_failed")
                                        : QStringLiteral("gpu_digest_gl_error_0x%1").arg(error, 0, 16);
        return false;
    }
    if ( sha256Hex ) *sha256Hex = hex.toLower();
    return true;
}

bool GpuPresentedFrameDigest::readTargetTopDown(QOpenGLContext *ctx, unsigned int restoreFbo,
                                                std::vector<unsigned char> *rgba, QString *failure)
{
    if ( !ctx || !ctx->extraFunctions() || !m_target || !m_target->isValid() || m_width <= 0 || m_height <= 0 || !rgba )
    {
        if ( failure ) *failure = QStringLiteral("readback_no_target");
        return false;
    }
    QOpenGLExtraFunctions *gl = ctx->extraFunctions();
    for ( int i = 0; i < 8 && gl->glGetError() != GL_NO_ERROR; ++i ) {}
    std::vector<unsigned char> bottomUp(static_cast<size_t>(m_width) * static_cast<size_t>(m_height) * 4u);
    gl->glBindFramebuffer(GL_FRAMEBUFFER, m_target->handle());
    gl->glPixelStorei(GL_PACK_ALIGNMENT, 1);
    gl->glReadPixels(0, 0, m_width, m_height, GL_RGBA, GL_UNSIGNED_BYTE, bottomUp.data());
    gl->glBindFramebuffer(GL_FRAMEBUFFER, restoreFbo);
    if ( gl->glGetError() != GL_NO_ERROR )
    {
        if ( failure ) *failure = QStringLiteral("readback_gl_error");
        return false;
    }
    const size_t row = static_cast<size_t>(m_width) * 4u;
    rgba->resize(bottomUp.size());
    for ( int y = 0; y < m_height; ++y )   // GL row height-1-y holds image row y (the digest's own convention)
        std::copy(bottomUp.begin() + static_cast<std::ptrdiff_t>(row * (m_height - 1 - y)),
                  bottomUp.begin() + static_cast<std::ptrdiff_t>(row * (m_height - y)),
                  rgba->begin() + static_cast<std::ptrdiff_t>(row * y));
    return true;
}

void GpuPresentedFrameDigest::cleanup(QOpenGLContext *ctx)
{
    if ( ctx && QOpenGLContext::currentContext() == ctx )
    {
        if ( QOpenGLExtraFunctions *gl = ctx->extraFunctions() )
        {
            if ( m_rowProgram ) gl->glDeleteProgram(m_rowProgram);
            if ( m_combineProgram ) gl->glDeleteProgram(m_combineProgram);
            if ( m_rowBuffer ) gl->glDeleteBuffers(1, &m_rowBuffer);
            if ( m_outBuffer ) gl->glDeleteBuffers(1, &m_outBuffer);
        }
        delete m_target;
        m_target = nullptr;
    }
    else
    {
        // not current: the GL names die with their context; the wrapper must not touch GL
        m_target = nullptr;
    }
    m_rowProgram = m_combineProgram = m_rowBuffer = m_outBuffer = 0;
    m_rowBufferBytes = 0;
    m_width = m_height = 0;
    m_targetDrawn = false;
    m_programFailed = false;
}
