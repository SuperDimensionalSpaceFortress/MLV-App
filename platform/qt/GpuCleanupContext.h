#pragma once

#include <QGuiApplication>
#include <QOffscreenSurface>
#include <QOpenGLContext>
#include <QOpenGLFunctions>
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
class GpuPixelUnpackScope final
{
public:
    GpuPixelUnpackScope()
    {
        if (!gl || gl->glGetError() != GL_NO_ERROR) return;
        gl->glGetIntegerv(GL_PIXEL_UNPACK_BUFFER_BINDING, &pbo);
        for (int i = 0; i < count; ++i) gl->glGetIntegerv(names[i], &values[i]);
        if (gl->glGetError() != GL_NO_ERROR) return;
        saved = true;
        gl->glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
        for (int i = 0; i < count; ++i) gl->glPixelStorei(names[i], i == 0 ? 4 : 0);
        valid = gl->glGetError() == GL_NO_ERROR;
    }
    bool ready() const { return valid; }
    bool succeeded() const { return valid && gl->glGetError() == GL_NO_ERROR; }
    void restore()
    {
        if (!saved || QOpenGLContext::currentContext() != owner) return;
        for (int i = 0; i < count; ++i) gl->glPixelStorei(names[i], values[i]);
        gl->glBindBuffer(GL_PIXEL_UNPACK_BUFFER, static_cast<GLuint>(pbo));
        saved = false;
    }
    ~GpuPixelUnpackScope() { restore(); }
private:
    QOpenGLContext *owner = QOpenGLContext::currentContext();
    QOpenGLFunctions *gl = owner ? owner->functions() : nullptr;
    static constexpr int count = 5;
    const GLenum names[count] = {GL_UNPACK_ALIGNMENT, GL_UNPACK_ROW_LENGTH, GL_UNPACK_SKIP_ROWS,
                                 GL_UNPACK_SKIP_PIXELS, GL_UNPACK_SWAP_BYTES};
    GLint values[count] = {};
    GLint pbo = 0;
    bool valid = false;
    bool saved = false;
};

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
