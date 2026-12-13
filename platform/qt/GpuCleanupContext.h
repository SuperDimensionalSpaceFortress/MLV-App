#pragma once

#include <QGuiApplication>
#include <QOffscreenSurface>
#include <QOpenGLContext>
#include <QOpenGLFunctions>
#include <QSurfaceFormat>
#include <QThread>
#include <memory>

// Capture before a presenter switches to its own context. In particular,
// doneCurrent() does not restore the caller's previous surface.
class GpuCurrentContextRestorer final
{
public:
    ~GpuCurrentContextRestorer()
    {
        if (previous && surface && previous->isValid()
            && (QOpenGLContext::currentContext() != previous || previous->surface() != surface))
            previous->makeCurrent(surface);
    }
private:
    QOpenGLContext *previous = QOpenGLContext::currentContext();
    QSurface *surface = previous ? previous->surface() : nullptr;
};

// Qt and raw PBO uploads share context-global pixel store state. Host pointers
// must not be interpreted as offsets, nor rows as a caller's padded stride.
template<bool Pack>
class GpuPixelTransferScope final
{
public:
    static bool discardPriorErrors(QOpenGLFunctions *gl)
    {
        if (!gl) return false;
        for (int attempt = 0; attempt < 16; ++attempt)
        {
            const auto error = gl->glGetError();
            if (error == GL_NO_ERROR) return true;
            if (error == 0x0507) return false; // GL_CONTEXT_LOST
        }
        return false;
    }

    explicit GpuPixelTransferScope(int alignment = Pack ? 1 : 4)
    {
        if (!discardPriorErrors(gl)) return;
        const auto format = owner->format();
        const bool es = owner->isOpenGLES();
        const int major = format.majorVersion();
        const int minor = format.minorVersion();
        const bool rowState = !es || major >= 3 || (!Pack && owner->hasExtension("GL_EXT_unpack_subimage"));
        const int pboCore = es ? 30 : 21;
        pboSupported = major * 10 + minor >= pboCore
            || owner->hasExtension("GL_ARB_pixel_buffer_object")
            || owner->hasExtension("GL_EXT_pixel_buffer_object");
        if (pboSupported) gl->glGetIntegerv(bufferBinding, &pbo);
        for (int i = 0; i < count; ++i)
        {
            active[i] = i == 0 || (i == count - 1 ? !es : rowState);
            if (active[i]) gl->glGetIntegerv(names[i], &values[i]);
        }
        if (gl->glGetError() != GL_NO_ERROR) return;
        saved = true;
        if (pboSupported) gl->glBindBuffer(bufferTarget, 0);
        for (int i = 0; i < count; ++i)
            if (active[i]) gl->glPixelStorei(names[i], i == 0 ? alignment : 0);
        valid = gl->glGetError() == GL_NO_ERROR;
    }
    bool ready() const { return valid; }
    bool succeeded() const { return valid && gl->glGetError() == GL_NO_ERROR; }
    void restore()
    {
        if (!saved || QOpenGLContext::currentContext() != owner) return;
        for (int i = 0; i < count; ++i)
            if (active[i]) gl->glPixelStorei(names[i], values[i]);
        if (pboSupported) gl->glBindBuffer(bufferTarget, static_cast<GLuint>(pbo));
        saved = false;
    }
    ~GpuPixelTransferScope() { restore(); }
private:
    QOpenGLContext *owner = QOpenGLContext::currentContext();
    QOpenGLFunctions *gl = owner ? owner->functions() : nullptr;
    static constexpr int count = 5;
    // GLES-only headers do not declare all the desktop pixel-store names.
    static constexpr GLenum bufferBinding = Pack ? 0x88ED : 0x88EF;
    static constexpr GLenum bufferTarget = Pack ? 0x88EB : 0x88EC;
    static constexpr GLenum pixelBase = Pack ? 0x0D00 : 0x0CF0;
    const GLenum names[count] = {pixelBase + 5, pixelBase + 2, pixelBase + 3, pixelBase + 4, pixelBase};
    // In order: alignment, row length, skip rows, skip pixels, swap bytes.
    GLint values[count] = {};
    bool active[count] = {};
    GLint pbo = 0;
    bool pboSupported = false;
    bool valid = false;
    bool saved = false;
};

using GpuPixelUnpackScope = GpuPixelTransferScope<false>;
using GpuPixelPackScope = GpuPixelTransferScope<true>;

// A native window surface may already be unusable in aboutToBeDestroyed.
// Try the owner on an independent surface before giving up shared GL names.
// Never issue deletes through a foreign group or move another thread's context.
class GpuCleanupContext final
{
public:
    explicit GpuCleanupContext(QOpenGLContext *owner)
        : previous(QOpenGLContext::currentContext()),
          previousSurface(previous ? previous->surface() : nullptr)
    {
        if (!owner || !owner->shareGroup() || !qGuiApp
            || QThread::currentThread() != qGuiApp->thread()
            || (previous && previous->isValid() && previous->shareGroup() == owner->shareGroup()))
            return;

        surface.reset(new QOffscreenSurface(owner->screen()));
        surface->setFormat(owner->format());
        surface->create();
        if (!surface->isValid()) return;
        if (owner->thread() == QThread::currentThread() && owner->isValid()
            && owner->makeCurrent(surface.get()))
            return;

        // The owner may already be lost, while another context still holds
        // this namespace. Create a short-lived sibling for deletion only.
        for (auto *peer : owner->shareGroup()->shares())
        {
            if (!peer || peer == owner || peer->thread() != QThread::currentThread() || !peer->isValid()) continue;
            sibling.reset(new QOpenGLContext);
            sibling->setScreen(peer->screen());
            sibling->setFormat(peer->format());
            sibling->setShareContext(peer);
            if (sibling->create() && sibling->shareGroup() == owner->shareGroup()
                && sibling->makeCurrent(surface.get())) return;
        }
    }

    ~GpuCleanupContext()
    {
        if (!surface) return;
        auto *current = QOpenGLContext::currentContext();
        if (current && current->surface() == surface.get()) current->doneCurrent();
        if (previous && previousSurface && previous->isValid() && QOpenGLContext::currentContext() != previous)
            previous->makeCurrent(previousSurface);
    }

private:
    QOpenGLContext *previous;
    QSurface *previousSurface;
    std::unique_ptr<QOffscreenSurface> surface;
    std::unique_ptr<QOpenGLContext> sibling;
};
