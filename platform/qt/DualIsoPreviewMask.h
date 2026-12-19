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
                          const std::array<int, 4> &isBright, int black20, int white20,
                          int delta20, double correctionEv, bool averagePairs,
                          int threads)
{
    const float factor = static_cast<float>(std::exp2(-std::abs(correctionEv)));
    const float black = static_cast<float>(black20);
    const float delta = static_cast<float>(delta20);
    // Build each exposure curve once per frame, not once per pixel.
    // Preserve 0 samples as 0, matching kSrcPromoteMatch's `if (p != 0)` guard.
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
    // Use physical sensor white, not the lower reconstruction blend threshold.
    // Only a clipped high gain site has lost its signal above this point.
    const unsigned clip = white20 > black20 && white20 <= 16383 * 64
        ? static_cast<unsigned>((white20 + 63) / 64) : 16384u;
    #pragma omp parallel for if(threads > 1) num_threads(threads) schedule(static)
    for (int y = 0; y < height; ++y)
    {
        const size_t offset = static_cast<size_t>(y) * width;
        const bool high = isBright[y & 3] != 0;
        const auto &row = lut[high];
        // The same CFA colour recurs two rows away at the opposite gain.
        // Read only the immutable input so row workers remain independent.
        const bool useLow = high && !isBright[(y + 2) & 3];
        const auto *above = useLow && y >= 2 ? src + offset - 2 * width : nullptr;
        const auto *below = useLow && y + 2 < height ? src + offset + 2 * width : nullptr;
        for (int x = 0; x < width; ++x)
        {
            const unsigned sample = src[offset + x] & 0x3fffU;
            uint16_t value = row[sample];
            if (useLow && sample >= clip)
            {
                const unsigned a = above ? above[x] & 0x3fffU : 0;
                const unsigned b = below ? below[x] & 0x3fffU : 0;
                // Use pointer presence rather than sample value: zero is a valid dark sample.
                const uint16_t low = above && below
                    ? static_cast<uint16_t>((lut[0][a] + lut[0][b] + 1u) >> 1)
                    : (above ? lut[0][a] : (below ? lut[0][b] : 0));
                value = std::max(value, low);
            }
            dst[offset + x] = value;
        }
    }

    // The x1 box filter already spans both exposures. Reduced playback
    // needs the same-colour pair two rows apart to suppress row striping.
    if (!averagePairs) return;
    for (int y = 0; y < height; ++y)
    {
        if (y & 2) continue;
        uint16_t *a = dst + static_cast<size_t>(y) * width;
        if (y + 2 < height)
        {
            uint16_t *b = a + 2 * width;
            for (int x = 0; x < width; ++x)
                a[x] = b[x] = static_cast<uint16_t>((a[x] + b[x] + 1u) >> 1);
        }
        else if (y >= 2)
        {
            const uint16_t *prev = a - 2 * width;
            for (int x = 0; x < width; ++x)
                a[x] = static_cast<uint16_t>((a[x] + prev[x] + 1u) >> 1);
        }
    }
}

} // namespace dual_iso_preview
