#pragma once

#include "../../src/mlv_include.h"
#include <limits>
#include <new>
#include <vector>

namespace amaze_preview {

// getMlvRawFrameFloat already returns reconstructed, 16-bit-scaled samples.
// Reuse the render worker's private RGB scratch. The presentation slot may
// still own the raw input needed by the GPU or by a fallback render.
inline bool refreshMask( processingObject_t *processing, std::vector<float> &bayer,
                         int width, int height, int threads,
                         std::vector<uint16_t> &rgb )
{
    if( !processing || width <= 0 || height <= 0
     || width > std::numeric_limits<int>::max() / 3 / height )
        return false;
    const size_t pixels = static_cast<size_t>(width) * height;
    if( bayer.size() < pixels ) return false;
    try
    {
        rgb.resize( pixels * 3u );
    }
    catch( const std::bad_alloc & )
    {
        return false;
    }
    debayerBasic( rgb.data(), bayer.data(), width, height, threads );
    return processingRefreshShadowsHighlightsBlurFromRgb16(
        processing, rgb.data(), width, height, threads, 0 ) != 0;
}

} // namespace amaze_preview
