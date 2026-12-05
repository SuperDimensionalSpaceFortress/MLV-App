#ifndef GPUSTORAGECONFIRM_H
#define GPUSTORAGECONFIRM_H

// PLAYBACK-WINDOWED-S2-BLUR-UPLOAD-STALL-1 r9 (r9 adversary pass 16 A1): QOpenGLTexture::isStorageAllocated() is Qt's
// cached bit. Qt sets it after its storage call whether or not the driver accepted the storage, so a request the driver
// rejected (GL_OUT_OF_MEMORY on a texture that has a GL name) still reads as allocated. A presenter allocation therefore
// counts as one (setupTiming.texture_allocated, PlaybackSlipHistogram.h) only when GL confirms it:
//   - the texture has a GL name (isCreated) and Qt made the storage request (isStorageAllocated);
//   - the GL error queue was drained clean just before the request, so a stale error is never charged to it;
//   - glGetError() reads GL_NO_ERROR right after the request.
// The drain uses the same 16-read cap as GpuPreviewProcessing's LUT and blur upload drains, and stops at once on a lost
// context. The reads happen only on an allocation, which already blocks, never on a kept texture.
// This header is GL-free, so the console tests reach it. The presenters pass in their own glGetError.

namespace gpu_storage_confirm
{

constexpr unsigned kGlNoError = 0;            // GL_NO_ERROR
constexpr unsigned kGlContextLost = 0x0507;   // GL_CONTEXT_LOST (KHR_robustness): persistent, never drains
constexpr int kDrainCap = 16;                 // at most this many reads

// Reads errors until one reads GL_NO_ERROR. Returns true when that happens within kDrainCap reads, which means at most
// kDrainCap - 1 stale errors were drained. Returns false on a lost context, or when kDrainCap reads all returned an error.
template <typename ReadError>
bool drainStaleErrors( ReadError readError )
{
    for( int read = 0; read < kDrainCap; ++read )
    {
        const unsigned error = static_cast<unsigned>( readError() );
        if( error == kGlNoError ) return true;
        if( error == kGlContextLost ) return false;
    }
    return false;
}

// The presenter's allocation test. errorAfterRequest is the glGetError() read straight after allocateStorage().
inline bool storageConfirmed( bool created, bool storageRequested, bool drainedClean, unsigned errorAfterRequest )
{
    return created && storageRequested && drainedClean && errorAfterRequest == kGlNoError;
}

} // namespace gpu_storage_confirm

#endif // GPUSTORAGECONFIRM_H
