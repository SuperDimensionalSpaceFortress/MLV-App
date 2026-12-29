/*!
 * \file GpuPlaybackReconScaleEligibilityPolicy.h
 * \brief Pure scale-eligibility policy for GPU playback recon no-readback
 *        texture presentation (header-only, no Qt Widgets/OpenGL dependency).
 */

#ifndef GPUPLAYBACKRECONSCALEELIGIBILITYPOLICY_H
#define GPUPLAYBACKRECONSCALEELIGIBILITYPOLICY_H

// CUDA-REDUCED-RECON-FALLBACK-TEX-NR-1 (Part B): when a play session latched
// x2/x4 for CUDA reduced recon, a frame whose reduced recon fell back to full
// resolution (!reducedReconOnGpu && reducedReconScale <= 1) may still have
// produced a valid full-resolution CUDA no-readback texture. Admit it for
// GPU Tex NR presentation at full resolution rather than discarding it to
// CPU AMaZE.
inline bool mainWindowGpuPlaybackReconTextureNoReadbackScaleEligible(
    int playbackScaleFactor,
    bool reducedReconOnGpu,
    int reducedReconScale,
    bool gpuReducedReconSlot,
    bool hasValidFullResNoReadbackTexture)
{
    if (gpuReducedReconSlot)
    {
        return true;
    }
    if (reducedReconOnGpu || reducedReconScale > 1)
    {
        return false;
    }
    if (playbackScaleFactor == 1)
    {
        return true;
    }
    return (playbackScaleFactor == 2 || playbackScaleFactor == 4)
        && hasValidFullResNoReadbackTexture;
}

#endif
