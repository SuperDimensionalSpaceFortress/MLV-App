// DUALISO-DIM-STRETCH-READER-MEASURE-1: what the two readers of the Dual ISO row pattern see on ONE frame, without memory of
// other frames. Used by tests/console/diso_phase_harness.cpp (one CSV row per frame of a clip) and by
// tests/pipeline/test_dual_iso_row_pattern_guard.cpp, whose Reader* rows compare it with the product.
//
// The product keeps both sets of levels to itself, so they are computed again here, in the same steps:
//   interquartile row means  dualiso_phase_probe             (src/mlv/llrawproc/dualiso.c), the dim path of the cheap probe
//   detector spreads         identify_bright_and_dark_fields (same file), the four scores the full detector compares
// The pattern itself is asked from the product.
#ifndef MLV_APP_DUAL_ISO_ROW_READERS_H
#define MLV_APP_DUAL_ISO_ROW_READERS_H

#include "../../src/mlv_include.h"
#include "../../src/mlv/llrawproc/dualiso.h"
#include "../../src/mlv/llrawproc/llrawproc.h"
#include "../../src/mlv/llrawproc/llrawproc_object.h"

#include <algorithm>
#include <clocale>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

extern "C" int llrawprocScaleRestrictedRangeForTesting(struct raw_info * raw_info, uint16_t * image_data,
                                                       size_t pixel_count, int low_iso, int high_iso);

namespace dual_iso_row_readers {

// The frame and the levels as the pattern resolver gets them in the CPU reconstruction (diso_get_full20bit).
struct ResolverInput
{
    struct raw_info info;
    std::vector<uint16_t> image;
};

// The product's buffers for the calls below; one per caller, because filling them anew costs more than a frame.
struct Scratch
{
    Scratch() = default;
    Scratch(const Scratch &) = delete;
    Scratch & operator=(const Scratch &) = delete;
    ~Scratch() { free_dualiso_full20bit_scratch(&own); }
    dualiso_full20bit_scratch_t own = {};
};

// decoded: xRes * yRes samples of getMlvRawFrameUint16. Runs the product's raw corrections, then its range scaling for
// lossless clips with a restricted range, then drops the first row of a GBRG frame. false = no resolver sees this frame: the
// raw fixes are off or failed, the range can not be scaled, or the colour order is not a known one.
// One frame differs from the render: with the bad-pixel search on every frame, the product ends the search after a frame whose
// finished picture has no bad pixel. Called after that render, this leaves the bad pixels of that one frame as they are.
inline bool resolverInput(mlvObject_t * video, const uint16_t * decoded, ResolverInput * input)
{
    const int width = video->RAWI.xRes;
    const int height = video->RAWI.yRes;
    const size_t pixels = static_cast<size_t>(width) * static_cast<size_t>(height);
    input->image.assign(decoded, decoded + pixels);
    llrpResetLastPreDualIsoFixTelemetry();
    applyLLRawProcObjectPreDualIsoFixes(video, input->image.data(), pixels * sizeof(uint16_t));
    if (!llrpGetLastPreDualIsoFixCompleted()) return false;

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
    if ((video->MLVI.videoClass & MLV_VIDEO_CLASS_FLAG_LJ92) && info.white_level < 15000)
    {
        const int iso1 = video->llrawproc->diso1;
        const int iso2 = video->llrawproc->diso2;
        if (!llrawprocScaleRestrictedRangeForTesting(&info, input->image.data(), pixels, std::min(iso1, iso2),
                                                     std::max(iso1, iso2))) return false;
    }
    if (info.cfa_pattern == 0x01000201 && height > 1)
    {
        input->image.erase(input->image.begin(), input->image.begin() + width);
        info.active_area.y1++;
        info.active_area.y2--;
        info.height--;
        info.cfa_pattern = 0x02010100;
    }
    return info.cfa_pattern == 0 || info.cfa_pattern == 0x02010100;
}

inline bool holdsWholeFrame(const ResolverInput & input)
{
    return input.info.width > 0 && input.info.height > 0
        && input.image.size() >= static_cast<size_t>(input.info.width) * static_cast<size_t>(input.info.height);
}

// Interquartile means of the probe's green samples per y % 4, black subtracted. false = too few samples, as in the probe.
inline bool interquartileRowMeans(const ResolverInput & input, double mean[4])
{
    const int width = input.info.width;
    const int first = (input.info.active_area.y1 + 3) & ~3;
    const int end = input.info.height / 4 * 4;
    if (end - first < 16 || width < 16 || !holdsWholeFrame(input)) return false;
    std::vector<int> samples[4];
    for (int y = first; y < end; ++y)
    {
        if (((y - first) >> 2) & 3) continue;
        const uint16_t * row = input.image.data() + static_cast<size_t>(y) * static_cast<size_t>(width);
        for (int x = (y % 2) ? 0 : 1; x < width; x += 8) samples[y % 4].push_back(row[x] & 16383);
    }
    for (int g = 0; g < 4; ++g)
        if (samples[g].size() < 64) return false;
    for (int g = 0; g < 4; ++g)
    {
        const size_t count = samples[g].size();
        std::sort(samples[g].begin(), samples[g].end());
        double total = 0.0;
        for (size_t i = count / 4; i < count - count / 4; ++i) total += samples[g][i];
        mean[g] = total / static_cast<double>(count - 2 * (count / 4)) - input.info.black_level;
    }
    return true;
}

// The scores the full detector compares: per y % 4 the 99.8 % level of all green samples minus their 5 % level. As in the
// detector, the 5 % level is followed only while all four levels are in the lower quarter of its range, and the search stops at the
// first level over its limit. So a frame with rows near white has spreads that are not these two percentiles.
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
inline dualiso_full20bit_timing_t askResolver(const ResolverInput & input, int cachedPattern, Scratch & scratch)
{
    std::vector<uint16_t> image = input.image;
    dualiso_gpu_recon_state_t state = {};
    int autoCorrection = -1;
    double evCorrection = 1.0;
    int blackDelta = -1;
    diso_prepare_gpu_recon_state(input.info, image.data(), 0, 100, 1600, &cachedPattern, &autoCorrection, &evCorrection,
                                 &blackDelta, 1, 0, 1, 0, 1, 1, &scratch.own, &state);
    dualiso_full20bit_timing_t timing;
    dualiso_debug_get_full20bit_timing(&timing);
    return timing;
}

// A question of its own, with no cached pattern: what the full detector names for this frame. It need not be the pattern the frame
// was drawn with. Index in iso_patterns order, -1 = the detector names none, -2 = no reading (not a frame for it, or it got no
// memory for its histograms).
inline int detectorPattern(const ResolverInput & input, Scratch & scratch)
{
    if (!holdsWholeFrame(input)) return -2;
    const dualiso_full20bit_timing_t timing = askResolver(input, 0, scratch);
    if (timing.pattern_source != DUALISO_FULL20_PATTERN_SOURCE_FRESH_AUTO) return -2;
    // The timing of a detector that could not run is that of one that names no pattern. The size of the buffer it asks for first tells
    // them apart: a buffer that could not be made or could not grow is smaller than the four histograms.
    if (scratch.own.identify_histogram_capacity < size_t{4} * 16384) return -2;
    return timing.pattern_resolved < 0 ? -timing.pattern_resolved - 1 : -1;
}

struct Readings
{
    double mean[4] = {NAN, NAN, NAN, NAN};
    int spread[4] = {-1, -1, -1, -1};
    int detector = -2;
};

inline Readings read(const ResolverInput & input, Scratch & scratch)
{
    Readings readings;
    if (!holdsWholeFrame(input)) return readings;
    interquartileRowMeans(input, readings.mean);
    detectorSpreads(input, readings.spread);
    readings.detector = detectorPattern(input, scratch);
    return readings;
}

// The readings of a frame that was drawn. taken = false: there is nothing to read, and the readings stay empty.
// agrees: on this input the resolver gives the answers it gave while the frame was drawn: the probe's, the stored pattern, where it
// came from, and the rows taken as bright (a stored pattern of 5, detect on every frame, does not tell them). The same answers do
// not prove the same samples.
struct FrameReading
{
    Readings readings;
    bool taken = false;
    bool agrees = false;
};

// decodeStatus: what getMlvRawFrameUint16 returned; when it fails the buffer does not hold this frame, or not all of it.
// drawn: the timing of the render of this frame, reset before it: without a resolver in it, no pattern was asked for.
//
// This runs the product's raw corrections and its resolver a second time, on a copy of the samples but on the same open clip.
// Like any run of these it replaces what the product keeps of its last run, among it: the Dual ISO outcome of the thread
// ("applied" becomes "not attempted"), the levels the worker holds for its output (16 bit after the render, those of the raw
// samples after this), the timings, the run counters, the records of the GPU paths, the state and version of the bad-pixel map
// and the mix-curve cache of the process. That list is not complete: take what is wanted of the render BEFORE this call.
// The picture and the columns of a later frame must not change. What is checked of that, by the row
// ReaderPassBetweenTwoFramesChangesNothingInTheSecond: for bad pixels off, auto, force and map, with the other corrections off,
// the second frame's samples, the resolver's and probe's answers, the outcome, the stored pattern and match values, and the
// bad-pixel map's state and count. Nothing else is compared.
inline FrameReading readFrame(mlvObject_t * video, int decodeStatus, const uint16_t * decoded,
                              const dualiso_full20bit_timing_t & drawn, Scratch & scratch)
{
    FrameReading frame;
    ResolverInput input;
    if (decodeStatus != 0 || drawn.pattern_source == DUALISO_FULL20_PATTERN_SOURCE_NONE) return frame;
    if (!resolverInput(video, decoded, &input)) return frame;
    frame.taken = true;
    frame.readings = read(input, scratch);
    const dualiso_full20bit_timing_t again = askResolver(input, drawn.pattern_initial, scratch);
    frame.agrees = again.phase_probe_succeeded == drawn.phase_probe_succeeded
                && again.phase_implied_pattern == drawn.phase_implied_pattern
                && again.pattern_resolved == drawn.pattern_resolved
                && again.pattern_source == drawn.pattern_source
                && again.pattern_result == drawn.pattern_result;
    return frame;
}

// printf writes the decimal sign of the C locale, and on Unix a Qt application object takes that locale from the environment. A
// comma would split a CSV value in two. To be called once, after that object is made.
inline void useDecimalPoint() { std::setlocale(LC_NUMERIC, "C"); }

inline std::string csvHeader() { return "iq0,iq1,iq2,iq3,spread0,spread1,spread2,spread3,detector"; }

// The means have all their digits: the product decides on steps that three decimals do not show.
inline std::string csvValues(const Readings & r)
{
    std::string text;
    char value[40];
    for (const double mean : r.mean)
    {
        std::snprintf(value, sizeof(value), "%.17g,", mean);
        text += value;
    }
    for (const int spread : r.spread) text += std::to_string(spread) + ",";
    return text + std::to_string(r.detector);
}

}  // namespace dual_iso_row_readers

#endif
