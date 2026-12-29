/*!
 * \file GpuImageUploadPolicy.h
 * \brief Pure-policy helpers for direct RGB888 OpenGL texture upload without CPU RGBA8888 conversion.
 */
#ifndef GPUIMAGEUPLOADPOLICY_H
#define GPUIMAGEUPLOADPOLICY_H

#include <QtGlobal>

namespace gpu_image_upload
{
/* Returns the GL_UNPACK_ALIGNMENT (1 or 4) when an RGB888 scanline stride can be
 * uploaded directly via GL_RGB / GL_UNSIGNED_BYTE without CPU RGB888 -> RGBA8888
 * conversion or row repacking, or 0 when a fallback conversion is required. */
inline int directRgb888UnpackAlignment(int width, int bytesPerLine)
{
    if ( width <= 0 || bytesPerLine <= 0 ) return 0;
    const qint64 packedBytes = static_cast<qint64>(width) * 3;
    if ( static_cast<qint64>(bytesPerLine) == packedBytes ) return 1;
    const qint64 aligned4Bytes = (packedBytes + 3) & ~qint64(3);
    if ( static_cast<qint64>(bytesPerLine) == aligned4Bytes ) return 4;
    return 0;
}
} // namespace gpu_image_upload

#endif // GPUIMAGEUPLOADPOLICY_H
