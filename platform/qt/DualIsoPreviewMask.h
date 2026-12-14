#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>

namespace dual_iso_preview {

// Prepare-only texture playback retains alternating 14-bit ISO rows. The
// S/H levels table expects the reconstructed 16-bit domain. Match the GPU
// exposure step (GpuGlComputeRecon kSrcPromoteMatch) before filtering, without
// modifying the input that the presenter may still borrow.
inline void matchMaskRows(const uint16_t *src, uint16_t *dst, int width, int height,
                          const std::array<int, 4> &isBright, int black20,
                          int delta20, double correctionEv, bool averagePairs,
                          int threads)
{
    const float factor = static_cast<float>(std::exp2(-std::abs(correctionEv)));
    const float black = static_cast<float>(black20);
    const float delta = static_cast<float>(delta20);
    // Build each exposure curve once per frame, not once per pixel.
    uint16_t lut[2][16384];
    lut[0][0] = lut[1][0] = 0;
    auto to16 = [](float value) {
        return static_cast<uint16_t>(std::clamp(value, 0.f, 1048575.f) * (1.f / 16.f));
    };
    for (unsigned i = 1; i < 16384; ++i)
    {
        const float p = static_cast<float>(i * 64U);
        lut[0][i] = to16((p - delta) + delta * factor);
        lut[1][i] = to16((p - black + delta) * factor + black);
    }
    #pragma omp parallel for if(threads > 1) num_threads(threads) schedule(static)
    for (int y = 0; y < height; ++y)
    {
        const size_t offset = static_cast<size_t>(y) * width;
        const auto &row = lut[isBright[y & 3] != 0];
        for (int x = 0; x < width; ++x)
            dst[offset + x] = row[src[offset + x] & 0x3fffU];
    }

    // The x1 box filter already spans both exposures. Reduced playback
    // needs the same-colour pair two rows apart to suppress row striping.
    if (!averagePairs) return;
    for (int y = 0; y + 2 < height; ++y)
    {
        if (y & 2) continue;
        uint16_t *a = dst + static_cast<size_t>(y) * width;
        uint16_t *b = a + 2 * width;
        for (int x = 0; x < width; ++x)
            a[x] = b[x] = static_cast<uint16_t>((a[x] + b[x] + 1u) >> 1);
    }
}

} // namespace dual_iso_preview
