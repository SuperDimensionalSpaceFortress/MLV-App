#pragma once

#include <QGuiApplication>
#include <QOffscreenSurface>
#include <QOpenGLContext>
#include <QThread>
#include <memory>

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
