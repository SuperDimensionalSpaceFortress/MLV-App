// DUALISO-DIM-STRETCH-READER-MEASURE-1: what the two readers of the Dual ISO row pattern see on ONE frame, without memory of
// other frames. Used by tests/console/diso_phase_harness.cpp (one CSV row per frame of a clip) and by
// tests/pipeline/test_dual_iso_row_pattern_guard.cpp, whose Reader* rows compare it with the product.
//
// The product keeps both sets of levels to itself, so they are computed again here, in the same steps:
//   interquartile row means  dualiso_phase_probe             (src/mlv/llrawproc/dualiso.c), the dim path of the cheap probe
//   detector spreads         identify_bright_and_dark_fields (same file), 99.8 % level minus 5 % level per row group
// The pattern itself is asked from the product.
#ifndef MLV_APP_DUAL_ISO_ROW_READERS_H
#define MLV_APP_DUAL_ISO_ROW_READERS_H

#include "../../src/mlv_include.h"
#include "../../src/mlv/llrawproc/dualiso.h"
#include "../../src/mlv/llrawproc/llrawproc.h"
#include "../../src/mlv/llrawproc/llrawproc_object.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

extern "C" int llrawprocScaleRestrictedRangeForTesting(struct raw_info * raw_info, uint16_t * image_data,
                                                       size_t pixel_count, int low_iso, int high_iso);

namespace dual_iso_row_readers {

// The frame and the levels as the pattern resolver gets them in applyLLRawProcObjectWorker.
struct ResolverInput
{
    struct raw_info info;
    std::vector<uint16_t> image;
};

// decoded: xRes * yRes samples of getMlvRawFrameUint16. Runs the product's raw corrections, then its range scaling for
// lossless clips with a restricted range. false = the product would not reconstruct this frame either.
inline bool resolverInput(mlvObject_t * video, const uint16_t * decoded, ResolverInput * input)
{
    const int width = video->RAWI.xRes;
    const int height = video->RAWI.yRes;
    const size_t pixels = static_cast<size_t>(width) * static_cast<size_t>(height);
    input->image.assign(decoded, decoded + pixels);
    applyLLRawProcObjectPreDualIsoFixes(video, input->image.data(), pixels * sizeof(uint16_t));

    struct raw_info & info = input->info;
    info = video->RAWI.raw_info;
    if (info.bits_per_pixel < 14)  // the corrections leave 14 bit samples behind
    {
        const int scale = 1 << (14 - info.bits_per_pixel);
        info.black_level *= scale;
        info.white_level *= scale;
        info.bits_per_pixel = 14;
    }
    info.width = width;
    info.height = height;
    info.pitch = width;
    info.active_area.x1 = 0;
    info.active_area.y1 = 0;
    info.active_area.x2 = width;
    info.active_area.y2 = height;
    if (!(video->MLVI.videoClass & MLV_VIDEO_CLASS_FLAG_LJ92) || info.white_level >= 15000) return true;
    const int iso1 = video->llrawproc->diso1;
    const int iso2 = video->llrawproc->diso2;
    return llrawprocScaleRestrictedRangeForTesting(&info, input->image.data(), pixels, std::min(iso1, iso2),
                                                   std::max(iso1, iso2)) != 0;
}

// Interquartile means of the probe's green samples per y % 4, black subtracted. false = too few samples, as in the probe.
inline bool interquartileRowMeans(const ResolverInput & input, double mean[4])
{
    const int width = input.info.width;
    const int first = (input.info.active_area.y1 + 3) & ~3;
    const int end = input.info.height / 4 * 4;
    if (end - first < 16 || width < 16) return false;
    std::vector<int> samples[4];
    for (int y = first; y < end; ++y)
    {
        if (((y - first) >> 2) & 3) continue;
        const uint16_t * row = input.image.data() + static_cast<size_t>(y) * static_cast<size_t>(width);
        for (int x = (y % 2) ? 0 : 1; x < width; x += 8) samples[y % 4].push_back(row[x] & 16383);
    }
    for (int g = 0; g < 4; ++g)
    {
        const size_t count = samples[g].size();
        if (count < 64) return false;
        std::sort(samples[g].begin(), samples[g].end());
        double total = 0.0;
        for (size_t i = count / 4; i < count - count / 4; ++i) total += samples[g][i];
        mean[g] = total / static_cast<double>(count - 2 * (count / 4)) - input.info.black_level;
    }
    return true;
}

// The levels the full detector compares: per y % 4 the 99.8 % level of all green samples minus their 5 % level.
inline void detectorSpreads(const ResolverInput & input, int spread[4])
{
    const int white = 10000;  // the detector's own guess
    const int black = input.info.black_level;
    const int width = input.info.width;
    std::vector<int> histogram[4];
    for (int g = 0; g < 4; ++g) histogram[g].assign(16384, 0);
    for (int y = (input.info.active_area.y1 + 3) & ~3; y < input.info.height / 4 * 4; ++y)
    {
        const uint16_t * row = input.image.data() + static_cast<size_t>(y) * static_cast<size_t>(width);
        for (int x = (y % 2) ? 0 : 1; x < width; x += 2) ++histogram[y % 4][row[x] & 16383];
    }
    int total = 0;
    for (const int count : histogram[0]) total += count;
    int seen[4] = {0, 0, 0, 0};
    int level[4] = {0, 0, 0, 0};
    int offset[4] = {0, 0, 0, 0};
    const int last = static_cast<int>(total * 0.998);
    const int offsetEnd = static_cast<int>(total * 0.05);
    for (int rank = 0; rank < last; ++rank)
    {
        for (int g = 0; g < 4; ++g)
            while (seen[g] < rank) seen[g] += histogram[g][level[g]++];
        const int highest = *std::max_element(level, level + 4);
        if (rank < offsetEnd && highest < black + (white - black) / 4) std::copy(level, level + 4, offset);
        if (highest >= white) break;
    }
    for (int g = 0; g < 4; ++g) spread[g] = level[g] - offset[g];
}

// The product's resolver on this frame, with the pattern a worker would have cached (0 = none: the full detector decides).
inline dualiso_full20bit_timing_t askResolver(const ResolverInput & input, int cachedPattern)
{
    std::vector<uint16_t> image = input.image;
    dualiso_full20bit_scratch_t scratch = {};
    dualiso_gpu_recon_state_t state = {};
    int autoCorrection = -1;
    double evCorrection = 1.0;
    int blackDelta = -1;
    diso_prepare_gpu_recon_state(input.info, image.data(), 0, 100, 1600, &cachedPattern, &autoCorrection, &evCorrection,
                                 &blackDelta, 1, 0, 1, 0, 1, 1, &scratch, &state);
    dualiso_full20bit_timing_t timing;
    dualiso_debug_get_full20bit_timing(&timing);
    free_dualiso_full20bit_scratch(&scratch);
    return timing;
}

// Index of the pattern in iso_patterns order, -1 = the detector names none, -2 = it was not asked (not a frame for it).
inline int detectorPattern(const ResolverInput & input)
{
    const dualiso_full20bit_timing_t timing = askResolver(input, 0);
    if (timing.pattern_source != DUALISO_FULL20_PATTERN_SOURCE_FRESH_AUTO) return -2;
    return timing.pattern_resolved < 0 ? -timing.pattern_resolved - 1 : -1;
}

struct Readings
{
    double mean[4] = {NAN, NAN, NAN, NAN};
    int spread[4] = {-1, -1, -1, -1};
    int detector = -2;
};

inline Readings read(const ResolverInput & input)
{
    Readings readings;
    interquartileRowMeans(input, readings.mean);
    detectorSpreads(input, readings.spread);
    readings.detector = detectorPattern(input);
    return readings;
}

inline std::string csvHeader() { return "iq0,iq1,iq2,iq3,spread0,spread1,spread2,spread3,detector"; }

inline std::string csvValues(const Readings & r)
{
    char text[256];
    std::snprintf(text, sizeof(text), "%.3f,%.3f,%.3f,%.3f,%d,%d,%d,%d,%d", r.mean[0], r.mean[1], r.mean[2], r.mean[3],
                  r.spread[0], r.spread[1], r.spread[2], r.spread[3], r.detector);
    return text;
}

}  // namespace dual_iso_row_readers

#endif
