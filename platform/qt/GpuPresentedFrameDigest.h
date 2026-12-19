/*!
 * \file GpuPresentedFrameDigest.h
 * \brief GPU-PREVIEW-PRESENTATION-RUNTIME-1 (D2): digest of the presented video pixels, computed on the GPU.
 *
 * The presenter draws the frame it just put on screen a second time, with the same program, uniforms, textures and
 * LUTs, into an RGBA8 target of exactly the clip's display size (no letterbox, no look label, no control bar). Two
 * GLSL 4.30 compute passes then hash that target (definition `mlvapp.presented-digest.v1`, CPU reference
 * preview_evidence::referencePresentedDigest): one invocation per image row computes SHA-256 of the row, one
 * invocation combines the row digests. Only the 32-byte digest is mapped back to the host; no frame is read back.
 * Off unless the opt-in evidence session is open (preview_evidence::enabled()).
 */
#ifndef GPUPRESENTEDFRAMEDIGEST_H
#define GPUPRESENTEDFRAMEDIGEST_H

#include <QString>
#include <functional>
#include <vector>

class QOpenGLContext;
class QOpenGLFramebufferObject;

class GpuPresentedFrameDigest
{
public:
    GpuPresentedFrameDigest() = default;
    ~GpuPresentedFrameDigest();
    GpuPresentedFrameDigest(const GpuPresentedFrameDigest &) = delete;
    GpuPresentedFrameDigest &operator=(const GpuPresentedFrameDigest &) = delete;

    /* Draw into the display-size target. `draw` issues the presenter's own draw call with full-target vertices;
     * the caller's framebuffer binding and viewport are restored (restoreFbo, restoreWidth x restoreHeight).
     * Returns false (with *failure) when the context cannot digest or the target cannot be made. */
    bool drawToTarget(QOpenGLContext *ctx, int width, int height, const std::function<void()> &draw,
                      unsigned int restoreFbo, int restoreWidth, int restoreHeight, QString *failure);

    /* Hash the target drawn by drawToTarget on the GPU; *sha256Hex gets 64 lowercase hex. */
    bool digestTarget(QOpenGLContext *ctx, QString *sha256Hex, QString *failure);

    /* The self-check only (preview_evidence::Writer::wantsDigestSelfCheck, a cold phase, once per session): reads the
     * target back as RGBA top row first, so the caller can recompute the CPU reference. This IS a frame readback;
     * the caller counts it as a capture readback. */
    bool readTargetTopDown(QOpenGLContext *ctx, unsigned int restoreFbo, std::vector<unsigned char> *rgba,
                           QString *failure);

    int targetWidth() const { return m_width; }
    int targetHeight() const { return m_height; }

    /* Context must be current (or about to be destroyed with this object's GL names). */
    void cleanup(QOpenGLContext *ctx);

private:
    bool ensurePrograms(QOpenGLContext *ctx, QString *failure);

    QOpenGLFramebufferObject *m_target = nullptr;
    int m_width = 0;
    int m_height = 0;
    bool m_targetDrawn = false;
    unsigned int m_rowProgram = 0;
    unsigned int m_combineProgram = 0;
    unsigned int m_rowBuffer = 0;
    unsigned int m_outBuffer = 0;
    long long m_rowBufferBytes = 0;
    bool m_programFailed = false;
};

#endif // GPUPRESENTEDFRAMEDIGEST_H
