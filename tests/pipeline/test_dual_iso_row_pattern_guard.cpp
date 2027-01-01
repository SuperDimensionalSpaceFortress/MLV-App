// DUALISO-DIM-STRETCH-READER-MEASURE-1: guard rows for the Dual ISO row pattern of frames that the cheap probe can not read.
//
// Some Dual ISO clips move their bright/dark row pattern by one sensor row per camera frame. On a dim frame the probe decides
// nothing and the resolver keeps the cached pattern. An earlier repair predicted the pattern instead and drew the sequences
// below WORSE than this code does. The Guard* rows hold today's answer. They pass on the code they were written for BY
// CONSTRUCTION and find no fault in it: they are here to fail when a later change draws one of these frames differently.
//   - Two rows hold an answer of today that is WRONG, and say so: Guard2, and NothingLearnedKeepsTheCachedPattern on three of
//     every four frames. A repair changes these two rows.
//   - Guard8 is here without its second half. There an older run of the same frame is still under way while the last frame is
//     drawn; holding a run open needs a pause hook in the product that this code does not have.
//   - Guard9 has a frame of its own. It is the one of DualIsoDimPhaseProbeKeepsCachedPatternAgainstSparseProbeSiteHighlights in
//     test_dual_iso_pipeline.cpp with darker bright rows. It is made again here because that file has a recorded digest.
// The Reader* rows check tests/common/dual_iso_row_readers.h, which the phase harness prints, against the product.
#include "../common/dual_iso_row_readers.h"
#include "../common/minitest.h"
#include "curve_engine_faults.h"

#include "../../src/mlv/pipeline_stage_capture.h"
#include "../../src/processing/playback_downsample.h"

#include <QByteArray>
#include <QDir>
#include <QFile>
#include <QString>
#include <QTemporaryDir>
#include <QtGlobal>

#include <algorithm>
#include <clocale>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <iomanip>
#include <memory>
#include <sstream>
#include <string>
#include <vector>

namespace {

namespace readers = dual_iso_row_readers;

const int kPatterns[4][4] = {{1, 1, 0, 0}, {1, 0, 0, 1}, {0, 0, 1, 1}, {0, 1, 1, 0}};
constexpr int kSize = 128;
constexpr int kBlack = 1024;
constexpr uint32_t kFrames = 1024;

// A clip that moves by one row per camera frame: the pattern index falls by one (iso_patterns order).
int movingPattern(uint32_t cameraFrame) { return static_cast<int>((2u - cameraFrame) & 3u); }

enum class Light { Decided, Undecided, Black };

// A textured frame with a few highlights. Decided: bright rows 150 and dark rows 9 over black. Undecided: 12 and 2.
std::vector<uint16_t> makeFrame(int pattern, Light light, int width = kSize, int height = kSize)
{
    std::vector<uint16_t> frame(static_cast<size_t>(width) * static_cast<size_t>(height), kBlack);
    if (light == Light::Black) return frame;
    for (int y = 0; y < height; ++y)
    {
        const int signal = kPatterns[pattern][y & 3] ? (light == Light::Decided ? 150 : 12)
                                                     : (light == Light::Decided ? 9 : 2);
        for (int x = 0; x < width; ++x)
        {
            double scene = 0.1 + 1.8 * static_cast<double>((x / 8 + y / 8) % 16) / 15.0;
            if (((x * 7 + y * 13) % 97) == 0) scene *= 12.0;
            const int noise = ((x * 3 + y * 5) & 7) - 4;
            frame[static_cast<size_t>(y) * static_cast<size_t>(width) + static_cast<size_t>(x)] =
                static_cast<uint16_t>(kBlack + static_cast<int>(signal * scene) + noise);
        }
    }
    return frame;
}

// Every bright row and every dark row has one level.
std::vector<uint16_t> flatFrame(int pattern, int bright, int dark, int black = kBlack)
{
    std::vector<uint16_t> frame(static_cast<size_t>(kSize) * kSize);
    for (int y = 0; y < kSize; ++y)
        std::fill_n(frame.begin() + static_cast<ptrdiff_t>(y) * kSize, kSize,
                    static_cast<uint16_t>(black + (kPatterns[pattern][y & 3] ? bright : dark)));
    return frame;
}

// Both levels on every row group, so that the full detector sees a spread: bright rows 400 and dark rows 200 over black.
std::vector<uint16_t> flatTextured(int pattern)
{
    std::vector<uint16_t> frame = flatFrame(pattern, 400, 200);
    for (int y = 0; y < kSize; ++y) std::fill_n(frame.begin() + static_cast<ptrdiff_t>(y) * kSize, 16, static_cast<uint16_t>(kBlack));
    return frame;
}

// Clear stripes that no reader can name: the gap of 40 is under the probe's floor, the ratio is under 2, and the full detector
// subtracts the one level of each row group from itself.
std::vector<uint16_t> flat(int pattern) { return flatFrame(pattern, 100, 60); }

// A bright frame with pattern 3 whose pixels at the places of the cheap probe show nothing. Bright rows 5000, dark rows 1250, 1500
// on the probe's pixels.
std::vector<uint16_t> frameTheProbeMisses()
{
    std::vector<uint16_t> frame(static_cast<size_t>(kSize) * kSize);
    for (int y = 0; y < kSize; ++y)
        for (int x = 0; x < kSize; ++x)
            frame[static_cast<size_t>(y) * kSize + x] = static_cast<uint16_t>(
                y % 16 < 4 && x % 8 == (y % 2 ? 0 : 1) ? 1500 : kPatterns[3][y & 3] ? 5000 : 1250);
    return frame;
}

// An environment variable for one row. The phase switch is read once, so it is read again on both edges.
struct ScopedEnv
{
    ScopedEnv(const char * envName, const char * value)
        : name(envName), had(qEnvironmentVariableIsSet(envName)), old(qgetenv(envName))
    {
        if (value) qputenv(name, value); else qunsetenv(name);
        dualiso_debug_reset_phase_verify_env_cache();
    }
    ~ScopedEnv()
    {
        if (had) qputenv(name, old); else qunsetenv(name);
        dualiso_debug_reset_phase_verify_env_cache();
    }
    const char * name;
    bool had;
    QByteArray old;
};

dualiso_full20bit_timing_t lastTiming()
{
    dualiso_full20bit_timing_t timing;
    dualiso_debug_get_full20bit_timing(&timing);
    return timing;
}

// The pattern index the resolver settled on in the last run on this thread, -1 = none.
int resolvedPattern()
{
    const int resolved = lastTiming().pattern_resolved;
    return (resolved <= -1 && resolved >= -4) ? -resolved - 1 : -1;
}

// One in-memory clip. An mlvObject takes half a second to make (it owns a processing object), so the rows share it; each row
// starts from a fresh llrawproc object (as a newly opened clip does) and a fresh frame index.
struct Clip
{
    mlvObject_t * video;
    ScopedEnv phase{"MLVAPP_DISO_PER_FRAME_PHASE", nullptr};
    ScopedEnv gpuPlayback{"MLVAPP_GPU_PLAYBACK_RECON", nullptr};
    ScopedEnv gpuExport{"MLVAPP_GPU_EXPORT", "0"};

    Clip()
    {
        static mlvObject_t * const shared = initMlvObject();  // kept until the process ends
        video = shared;
        ASSERT_TRUE(video != nullptr);
        // Both new parts exist before one of the last row is replaced.
        llrawprocObject_t * const fresh = initLLRawProcObject();
        ASSERT_TRUE(fresh != nullptr);
        frame_index_t * const index = static_cast<frame_index_t *>(calloc(kFrames, sizeof(frame_index_t)));
        ASSERT_TRUE(index != nullptr);
        freeLLRawProcObject(video);
        video->llrawproc = fresh;
        // The workers outlive a row, and their map copies are known by a version that starts again here. 0 is never one.
        for (uint32_t i = 0; video->llrawproc_workers && i < video->llrawproc_worker_capacity; ++i)
            video->llrawproc_workers[i].focus_pixel_map_version = video->llrawproc_workers[i].bad_pixel_map_version = 0;
        std::memset(&video->RAWI, 0, sizeof(video->RAWI));
        video->RAWI.xRes = kSize;
        video->RAWI.yRes = kSize;
        struct raw_info & raw = video->RAWI.raw_info;
        raw.width = kSize;
        raw.height = kSize;
        raw.pitch = kSize * 14 / 8;
        raw.frame_size = raw.pitch * raw.height;
        raw.bits_per_pixel = 14;
        raw.black_level = kBlack;
        raw.white_level = 15000;
        raw.active_area.x2 = kSize;
        raw.active_area.y2 = kSize;
        raw.cfa_pattern = 0x02010100;
        video->MLVI.videoClass = MLV_VIDEO_CLASS_RAW;
        setMlvCpuCores(video, 1);

        for (uint32_t i = 0; i < kFrames; ++i) index[i].frame_number = i;
        free(video->video_index);
        video->video_index = index;
        video->frames = kFrames;

        llrawprocObject_t * l = video->llrawproc;
        l->fix_raw = 1;
        l->vertical_stripes = 0;
        l->bad_pixels = 0;
        l->diso_validity = 2;
        l->dual_iso = 1;
        l->diso1 = 100;
        l->diso2 = 1600;
        l->diso_averaging = 1;
        l->diso_alias_map = 1;
        l->diso_frblending = 1;
        l->diso_auto_correction = -1;
        l->diso_ev_correction = 1.0;
        l->diso_black_delta = -1;
        mlv_pipeline_capture_set_current_frame(0);
    }

    uint32_t camera(uint64_t index) const { return video->video_index[index].frame_number; }

    // A full-resolution frame through the worker entry; returns the resolved pattern index.
    int run(uint64_t index, int pattern, Light light) { return runPixels(index, makeFrame(pattern, light)); }
    int runPixels(uint64_t index, std::vector<uint16_t> frame)
    {
        mlv_pipeline_capture_set_current_frame(index);
        applyLLRawProcObjectWorker(video, frame.data(), frame.size() * sizeof(uint16_t), nullptr, 0);
        return resolvedPattern();
    }
    int runMoving(uint64_t index, Light light) { return run(index, movingPattern(camera(index)), light); }

    int cached() const { return video->llrawproc->diso_pattern; }
    void setCached(int patternIndex) { video->llrawproc->diso_pattern = -(patternIndex + 1); }

    // What the two match buttons of the application set.
    void matchBy(int autoCorrection)
    {
        video->llrawproc->diso_auto_correction = autoCorrection;
        video->llrawproc->diso_ev_correction = 1.0;
        video->llrawproc->diso_black_delta = -1;
    }
    void histogramMode() { matchBy(-2); }
    void isoMode() { matchBy(-1); }

    // Frames first..last, decided, each with its own pattern.
    void showMoving(uint64_t first, uint64_t last)
    {
        for (uint64_t i = first; i <= last; ++i) ASSERT_EQ(movingPattern(camera(i)), runMoving(i, Light::Decided));
    }
    // Frames 0..15: the clip has shown how it moves, and pattern 3 is cached.
    void learnMoving()
    {
        showMoving(0, 15);
        ASSERT_EQ(-4, cached());
    }
};

std::string row(uint32_t cameraFrame, int pattern)
{
    std::ostringstream text;
    text << "camera frame " << cameraFrame << " row pattern " << pattern;
    return text.str();
}

// Draws the last frame of a sequence. The cheap probe can not read it, so it is drawn with the cached pattern, which must be
// `drawn`, and the cache stays as it is.
void expectDrawnFromCache(Clip & clip, uint64_t index, const std::vector<uint16_t> & frame, int drawn)
{
    const int resolved = clip.runPixels(index, frame);
    const dualiso_full20bit_timing_t timing = lastTiming();
    ASSERT_EQ(row(clip.camera(index), drawn), row(clip.camera(index), resolved));
    ASSERT_EQ(1, timing.phase_probe_attempted);
    ASSERT_EQ(0, timing.phase_probe_succeeded);
    ASSERT_EQ(static_cast<int>(DUALISO_FULL20_PATTERN_SOURCE_CACHED_NEGATIVE), timing.pattern_source);
    ASSERT_EQ(LLRP_DUAL_ISO_OUTCOME_APPLIED, llrpGetLastDualIsoOutcome());
    ASSERT_EQ(-(drawn + 1), clip.cached());
}

}  // namespace

TEST(DualIsoRowPattern, Guard1AFlatFrameThatStoppedMovingKeepsTheCachedPattern)
{
    Clip clip;
    clip.learnMoving();
    ASSERT_NE(3, movingPattern(16));
    expectDrawnFromCache(clip, 16, flat(3), 3);
}

// TODAY'S ANSWER IS WRONG HERE. The frame has pattern 2, and it is drawn with the cached pattern 3. A repair changes the first
// constant to 2. A repair of the probe also changes the assertion that the probe failed.
TEST(DualIsoRowPattern, Guard2ADimTexturedFrameIsDrawnWithTheWrongCachedPattern)
{
    const int drawnToday = 3;
    const int right = 2;
    Clip clip;
    clip.learnMoving();
    ASSERT_EQ(right, movingPattern(16));
    ASSERT_EQ(row(16, drawnToday), row(16, clip.run(16, right, Light::Undecided)));
    ASSERT_EQ(0, lastTiming().phase_probe_succeeded);
}

// While the one-time histogram match is asked for, a bright frame with pattern 3 passes that the probe can not read.
TEST(DualIsoRowPattern, Guard3aAndbAFramePassedInHistogramModeDoesNotChangeTheNextFlatFrame)
{
    for (const uint64_t last : {17u, 18u})
    {
        Clip clip;
        clip.learnMoving();
        clip.histogramMode();
        ASSERT_EQ(3, clip.runPixels(16, frameTheProbeMisses()));
        ASSERT_EQ(0, lastTiming().phase_probe_succeeded);
        clip.isoMode();
        ASSERT_NE(3, movingPattern(static_cast<uint32_t>(last)));
        expectDrawnFromCache(clip, last, flat(3), 3);
    }
}

TEST(DualIsoRowPattern, Guard3cAFramePassedInHistogramModeDoesNotChangeTheNextBlackFrame)
{
    Clip clip;
    clip.learnMoving();
    ASSERT_EQ(2, clip.runMoving(20, Light::Decided));
    clip.histogramMode();
    ASSERT_EQ(2, clip.runPixels(16, frameTheProbeMisses()));
    ASSERT_EQ(0, lastTiming().phase_probe_succeeded);
    clip.isoMode();
    ASSERT_NE(2, movingPattern(17));
    expectDrawnFromCache(clip, 17, makeFrame(2, Light::Black), 2);
}

// A clip that has shown only one pattern when the unread frame passes; frame 5 is drawn on a second pass over the clip.
TEST(DualIsoRowPattern, Guard4AnUnreadFrameBeforeTheClipMovesDoesNotChangeAReplay)
{
    Clip clip;
    ASSERT_EQ(3, clip.run(3, 3, Light::Decided));
    ASSERT_EQ(3, clip.runPixels(4, frameTheProbeMisses()));
    ASSERT_EQ(0, lastTiming().phase_probe_succeeded);
    clip.showMoving(6, 19);
    ASSERT_NE(3, movingPattern(5));
    expectDrawnFromCache(clip, 5, flat(3), 3);
}

// The probe reads pattern 3 on frame 16, and then the histogram match refuses it: one level per row group gives it no highlights
// to fit. The cached pattern stays, the one the frame has as well as another one.
TEST(DualIsoRowPattern, Guard5AFrameWhoseReconstructionIsRefusedKeepsTheCachedPattern)
{
    for (const int cached : {3, 0})
    {
        Clip clip;
        clip.learnMoving();
        clip.setCached(cached);
        clip.histogramMode();
        (void)clip.runPixels(16, flatFrame(3, 5000 - kBlack, 1250 - kBlack));
        ASSERT_EQ(1, lastTiming().phase_probe_succeeded);
        ASSERT_EQ(4, lastTiming().phase_implied_pattern);  // pattern 3; the field counts from 1
        ASSERT_EQ(LLRP_DUAL_ISO_OUTCOME_NOT_APPLIED, llrpGetLastDualIsoOutcome());
        ASSERT_EQ(-(cached + 1), clip.cached());
        clip.isoMode();
        expectDrawnFromCache(clip, 17, flat(cached), cached);
    }
}

// A reduced frame reads pattern 0 and then fails in its last step, for want of memory. It publishes nothing.
TEST(DualIsoRowPattern, Guard6AReducedFrameThatFailsInItsLastStepChangesNothing)
{
    struct NotchFails
    {
        NotchFails() { llrpFailReducedIsoNotchScratchForTesting(1); }
        ~NotchFails() { llrpFailReducedIsoNotchScratchForTesting(0); }
    };
    for (const std::vector<uint16_t> & last : {flat(3), makeFrame(3, Light::Black)})
    {
        Clip clip;
        clip.learnMoving();
        {
            const NotchFails fails;
            std::vector<uint16_t> reduced = makeFrame(0, Light::Decided);
            mlv_pipeline_capture_set_current_frame(16);
            ASSERT_EQ(0, applyLLRawProcObjectWorker_with_dims(
                             clip.video, reduced.data(), reduced.size() * sizeof(uint16_t), kSize, kSize, nullptr,
                             LLRP_WITH_DIMS_FULLRES_FIXES_APPLIED | LLRP_WITH_DIMS_NO_PUBLISH | LLRP_WITH_DIMS_REDUCED_ISO_NOTCH));
            ASSERT_EQ(0, resolvedPattern());  // it did read the frame
        }
        ASSERT_EQ(-4, clip.cached());
        expectDrawnFromCache(clip, 17, last, 3);
    }
}

// Positions 100 and 102 carry one camera number, and position 101 is damaged, so the player shows the picture of position 100 for
// it. The row hands the worker that picture itself; which picture is shown for a damaged frame is not checked here.
TEST(DualIsoRowPattern, Guard7ARepeatedCameraNumberAroundADamagedFrameDoesNotChangeALaterFrame)
{
    Clip clip;
    clip.video->video_index[102].frame_number = clip.camera(100);
    ASSERT_EQ(0, mlvFrameHealthInit(clip.video));
    struct Health { mlvObject_t * v; ~Health() { mlvFrameHealthFree(v); } } health{clip.video};
    clip.learnMoving();
    ASSERT_EQ(1, mlvMarkFrameBad(clip.video, 101));
    ASSERT_EQ(2, clip.run(101, 2, Light::Decided));
    clip.showMoving(120, 139);
    ASSERT_EQ(3, clip.run(102, 3, Light::Decided));
    ASSERT_EQ(3, clip.run(143, 3, Light::Decided));
    ASSERT_NE(3, movingPattern(200));
    expectDrawnFromCache(clip, 200, flat(3), 3);
}

// Without the older run of frame 17 that is still under way; see the head of this file.
TEST(DualIsoRowPattern, Guard8AFrameMeasuredAfterASeededPatternDecidesTheNextFlatFrame)
{
    Clip clip;
    clip.learnMoving();
    ASSERT_EQ(1, clip.run(17, 1, Light::Decided));
    clip.setCached(0);
    ASSERT_EQ(1, clip.run(17, 1, Light::Decided));
    ASSERT_NE(1, movingPattern(18));
    expectDrawnFromCache(clip, 18, flat(1), 1);
}

// Pattern 0, bright rows at 10 and dark rows at 2 over black, and highlights in the dark rows only, most of them on the pixels of
// the probe. The probe is silent, and the full detector follows the highlights to pattern 2. The cached pattern is right and stays.
TEST(DualIsoRowPattern, Guard9AFrameWhereOnlyHighlightsSpeakKeepsTheCachedPattern)
{
    const ScopedEnv phase{"MLVAPP_DISO_PER_FRAME_PHASE", nullptr};
    readers::ResolverInput input;
    struct raw_info & raw = input.info;
    std::memset(&raw, 0, sizeof(raw));
    raw.width = 1920;
    raw.height = 804;
    raw.pitch = raw.width;
    raw.bits_per_pixel = 14;
    raw.black_level = 2047;
    raw.white_level = 16200;
    raw.active_area.x2 = raw.width;
    raw.active_area.y2 = raw.height;
    raw.cfa_pattern = 0x02010100;
    input.image.resize(static_cast<size_t>(raw.width) * static_cast<size_t>(raw.height));
    const auto at = [&](int x, int y) -> uint16_t & {
        return input.image[static_cast<size_t>(y) * static_cast<size_t>(raw.width) + static_cast<size_t>(x)];
    };
    for (int y = 0; y < raw.height; ++y)
        for (int x = 0; x < raw.width; ++x)
            at(x, y) = static_cast<uint16_t>(raw.black_level + ((y & 3) < 2 ? 10 + x % 8 : 2 + x % 4));
    for (int y = 2; y <= 3; ++y)
    {
        const int green = y == 2 ? 1 : 0;
        for (int k = 0; k <= 93; ++k) at(green + 8 * k, y) = 10000;
        for (int k = 0; k <= 293; ++k) at(green + 2 * k, y + 4) = 10000;
    }

    readers::Scratch scratch;
    const dualiso_full20bit_timing_t kept = readers::askResolver(input, -1, scratch);
    ASSERT_EQ(1, kept.phase_probe_attempted);
    ASSERT_EQ(0, kept.phase_probe_succeeded);
    ASSERT_EQ(static_cast<int>(DUALISO_FULL20_PATTERN_SOURCE_CACHED_NEGATIVE), kept.pattern_source);
    ASSERT_EQ(-1, kept.pattern_resolved);
    ASSERT_EQ(2, readers::detectorPattern(input, scratch));  // the detector alone would be wrong
}

TEST(DualIsoRowPattern, FixedPatternClipKeepsItsPatternWithoutARedetect)
{
    Clip clip;
    for (uint64_t i = 0; i < 28; ++i)
    {
        ASSERT_EQ(1, clip.run(i, 1, i < 16 ? Light::Decided : Light::Undecided));
        const dualiso_full20bit_timing_t timing = lastTiming();
        ASSERT_EQ(0, timing.phase_probe_decisive);  // set when the probe names another pattern than the cached one
        ASSERT_EQ(0, timing.phase_probe_redetected);
        ASSERT_EQ(-2, clip.cached());
    }
}

// TODAY'S ANSWER IS WRONG HERE on every frame but 0 and 4: the clip moves, and all eight frames are drawn with the cached pattern 2.
// A repair that reads the frames themselves changes the pattern and may change its source.
TEST(DualIsoRowPattern, NothingLearnedKeepsTheCachedPattern)
{
    Clip clip;
    clip.setCached(2);
    for (uint64_t i = 0; i < 8; ++i)
    {
        ASSERT_EQ(i % 4 == 0, movingPattern(clip.camera(i)) == 2);
        ASSERT_EQ(2, clip.runMoving(i, Light::Undecided));
        ASSERT_EQ(static_cast<int>(DUALISO_FULL20_PATTERN_SOURCE_CACHED_NEGATIVE), lastTiming().pattern_source);
    }
}

// The shrink maps output row y to source rows of the same y % 4, so a reduced frame has the full frame's pattern index.
TEST(DualIsoRowPattern, EveryShrinkKeepsTheRowPatternIndex)
{
    const int width = 512, height = 512;
    typedef std::function<int(const uint16_t *, uint16_t *, int *, int *)> Shrink;
    const struct { const char * name; Shrink run; } shrinks[] = {
        {"tent x2", [=](const uint16_t * in, uint16_t * o, int * w, int * h)
            { return pl_downsample_bayer_to_bayer_phase_tent(in, width, height, o, 2, w, h, 1); }},
        {"tent x4", [=](const uint16_t * in, uint16_t * o, int * w, int * h)
            { return pl_downsample_bayer_to_bayer_phase_tent(in, width, height, o, 4, w, h, 1); }},
        {"x2", [=](const uint16_t * in, uint16_t * o, int * w, int * h)
            { return pl_downsample_bayer_to_bayer_2x(in, width, height, o, w, h, 1); }},
        {"x4", [=](const uint16_t * in, uint16_t * o, int * w, int * h)
            { return pl_downsample_bayer_to_bayer_4x(in, width, height, o, w, h, 1); }},
        {"x4 columns only", [=](const uint16_t * in, uint16_t * o, int * w, int * h)
            { return pl_downsample_bayer_to_bayer_4x_x_only(in, width, height, o, w, h, 1); }},
        {"x8", [=](const uint16_t * in, uint16_t * o, int * w, int * h)
            { return pl_downsample_bayer_to_bayer_8x(in, width, height, o, w, h, 1); }},
    };
    for (const auto & shrink : shrinks)
        for (int pattern = 0; pattern < 4; ++pattern)
        {
            const std::vector<uint16_t> full = makeFrame(pattern, Light::Decided, width, height);
            std::vector<uint16_t> reduced(full.size());
            int w = 0, h = 0;
            ASSERT_EQ(0, shrink.run(full.data(), reduced.data(), &w, &h));
            double sum[4] = {0, 0, 0, 0};
            for (int y = 0; y < h; ++y)
                for (int x = 0; x < w; ++x) sum[y & 3] += reduced[static_cast<size_t>(y) * w + x] - kBlack;
            double darkest = 1e30, brightest = 0.0;
            for (int g = 0; g < 4; ++g)
            {
                if (kPatterns[pattern][g]) darkest = std::min(darkest, sum[g]);
                else brightest = std::max(brightest, sum[g]);
            }
            if (!(darkest > 4.0 * brightest)) std::printf("[row-pattern] %s loses pattern %d\n", shrink.name, pattern);
            ASSERT_TRUE(darkest > 4.0 * brightest);
        }
}

namespace {

readers::ResolverInput inputOf(const Clip & clip, const std::vector<uint16_t> & frame)
{
    readers::ResolverInput input;
    ASSERT_TRUE(readers::resolverInput(clip.video, frame.data(), &input));
    ASSERT_TRUE(frame == input.image);  // nothing to correct on this clip
    return input;
}

// The rule of the probe's dim path for a frame whose bright rows are 0 and 1.
bool dimRuleReads(const double mean[4])
{
    const double bright = std::min(mean[0], mean[1]);
    const double dark = std::max(mean[2], mean[3]);
    return bright - dark >= 16.0 && bright >= 2.0 * std::max(dark, 1.0);
}

// The rule of the full detector: the two groups above the middle of the four levels, when they are neighbours.
int patternOfSpreads(const int spread[4])
{
    int sorted[4];
    std::copy(spread, spread + 4, sorted);
    std::sort(sorted, sorted + 4);
    const int middle = (sorted[1] + sorted[2]) / 2;
    for (int p = 0; p < 4; ++p)
    {
        bool same = true;
        for (int g = 0; g < 4; ++g) same = same && (spread[g] > middle) == (kPatterns[p][g] != 0);
        if (same) return p;
    }
    return -1;
}

// Four row groups for the detector, each with its own black offset: spread[g] over it on 7/8 of the columns, and `highlights`
// pixels per group far over that (2048 green samples per group).
const int kOffset[4] = {5, 90, 40, 0};
std::vector<uint16_t> spreadFrame(const int spread[4], const int highlights[4])
{
    std::vector<uint16_t> frame(static_cast<size_t>(kSize) * kSize);
    for (int y = 0; y < kSize; ++y)
        for (int x = 0; x < kSize; ++x)
            frame[static_cast<size_t>(y) * kSize + x] = static_cast<uint16_t>(
                (x % 2) == (y % 2) ? 9999 : kBlack + kOffset[y & 3] + (x < 16 ? 0 : spread[y & 3]));
    for (int g = 0; g < 4; ++g)
        for (int k = 0; k < highlights[g]; ++k)
            frame[static_cast<size_t>(g + 4 * k) * kSize + ((g % 2) ? 64 : 65)] = 9000;
    return frame;
}

}  // namespace

// The product does not give its interquartile means away, but it decides by them. Here one step of the smallest size, 1/64 of a
// unit, turns the decision, and the means of the harness must name the same step. Of the 128 samples per row group 16 are far
// under and 16 far over the rest, and the pixels the probe does not read say the opposite: a plain mean, or a mean over other
// pixels, names another step.
TEST(DualIsoRowPattern, ReaderInterquartileMeansTurnWithTheProductsDecision)
{
    const Clip clip;
    readers::Scratch scratch;
    int read = 0, unread = 0;
    const struct { int bright, dark; } cases[] = {{20, 4}, {40, 20}};  // on the edge of the gap; on the edge of the ratio
    for (const auto & c : cases)
        for (int brightStep = 0; brightStep <= 8; ++brightStep)
            for (int darkStep = 0; darkStep <= 4; ++darkStep)
            {
                std::vector<uint16_t> frame = flatFrame(2, 60, 0);
                for (int y = 0; y < kSize; ++y)
                    for (int x = (y % 2) ? 0 : 1; x < kSize && y % 16 < 4; x += 8)
                    {
                        const int n = y / 16 * 16 + x / 8;  // 0..127 in this row group
                        const bool bright = y % 4 < 2;
                        const int step = bright ? brightStep : darkStep;
                        frame[static_cast<size_t>(y) * kSize + x] = static_cast<uint16_t>(
                            kBlack + (n < 16 ? -200 : n < 32 ? 200 : (bright ? c.bright : c.dark) + (n < 48 + step ? 1 : 0)));
                    }
                const readers::ResolverInput input = inputOf(clip, frame);
                double mean[4];
                ASSERT_TRUE(readers::interquartileRowMeans(input, mean));
                // 16 samples of the upper quarter are the far ones, 16 are raised: the next raised ones count.
                for (int g = 0; g < 4; ++g)
                    ASSERT_NEAR((g < 2 ? c.bright + brightStep / 64.0 : c.dark + darkStep / 64.0), mean[g], 1e-9);
                const dualiso_full20bit_timing_t timing = readers::askResolver(input, -1, scratch);
                ASSERT_EQ(1, timing.phase_probe_attempted);
                ASSERT_EQ(dimRuleReads(mean) ? 1 : 0, timing.phase_probe_succeeded);
                ASSERT_EQ(dimRuleReads(mean) ? 1 : 0, timing.phase_implied_pattern);
                ++(timing.phase_probe_succeeded ? read : unread);
            }
    ASSERT_TRUE(read > 10 && unread > 10);
}

// The fewest samples per row group are 64 in both: four rows of a frame with 64 rows, every eighth column.
TEST(DualIsoRowPattern, ReaderNeedsAsManySamplesAsTheProbe)
{
    const ScopedEnv phase{"MLVAPP_DISO_PER_FRAME_PHASE", nullptr};
    readers::Scratch scratch;
    for (const int width : {112, 120, 128, 136})
    {
        const int height = 64;
        readers::ResolverInput input;
        struct raw_info & raw = input.info;
        std::memset(&raw, 0, sizeof(raw));
        raw.width = raw.pitch = width;
        raw.height = height;
        raw.bits_per_pixel = 14;
        raw.black_level = kBlack;
        raw.white_level = 15000;
        raw.active_area.x2 = width;
        raw.active_area.y2 = height;
        raw.cfa_pattern = 0x02010100;
        for (int y = 0; y < height; ++y)
            input.image.insert(input.image.end(), static_cast<size_t>(width), static_cast<uint16_t>(kBlack + (y % 4 < 2 ? 60 : 20)));

        double mean[4];
        const bool taken = readers::interquartileRowMeans(input, mean);
        ASSERT_EQ(width >= 128, taken);
        const dualiso_full20bit_timing_t timing = readers::askResolver(input, -1, scratch);
        ASSERT_EQ(1, timing.phase_probe_attempted);
        ASSERT_EQ(taken ? 1 : 0, timing.phase_probe_succeeded);
        for (int g = 0; taken && g < 4; ++g) ASSERT_NEAR(g < 2 ? 60.0 : 20.0, mean[g], 1e-9);
    }
}

// As above for the detector: a spread that is one unit off names another pattern or none. Each row group has its own black offset.
TEST(DualIsoRowPattern, ReaderSpreadsNameThePatternOfTheFullDetector)
{
    const Clip clip;
    readers::Scratch scratch;
    const auto compare = [&](const std::vector<uint16_t> & frame) {
        const readers::Readings r = readers::read(inputOf(clip, frame), scratch);
        ASSERT_EQ(patternOfSpreads(r.spread), r.detector);
        return r;
    };

    const int none[4] = {0, 0, 0, 0};
    int named[5] = {0, 0, 0, 0, 0};
    for (int code = 0; code < 81; ++code)
    {
        const int spread[4] = {10 + code % 3, 10 + code / 3 % 3, 10 + code / 9 % 3, 10 + code / 27};
        const readers::Readings r = compare(spreadFrame(spread, none));
        for (int g = 0; g < 4; ++g) ASSERT_EQ(spread[g], r.spread[g]);
        ++named[r.detector + 1];
    }
    for (const int count : named) ASSERT_TRUE(count > 0);  // no pattern, and each of the four

    const int stripes[4] = {30, 30, 10, 10};
    const int few[4] = {0, 0, 4, 4};
    const int many[4] = {0, 0, 9, 9};
    ASSERT_EQ(0, compare(spreadFrame(stripes, few)).detector);
    const readers::Readings pulled = compare(spreadFrame(stripes, many));  // highlights in the dark rows take the detector over
    ASSERT_EQ(2, pulled.detector);
    ASSERT_EQ(9000 - kBlack - kOffset[2], pulled.spread[2]);
    const int bright[4] = {400, 12000, 12000, 400};  // over the level at which the detector stops looking
    ASSERT_EQ(3, compare(spreadFrame(bright, none)).detector);
    ASSERT_EQ(-1, compare(flat(3)).detector);
    ASSERT_EQ(-1, compare(makeFrame(0, Light::Black)).detector);
    ASSERT_EQ(3, compare(frameTheProbeMisses()).detector);
    for (int pattern = 0; pattern < 4; ++pattern)
        ASSERT_EQ(pattern, compare(makeFrame(pattern, Light::Undecided)).detector);
}

// The detector takes the level under the top 0.2 % of 2048 samples: 6 highlights in a dark group are left out, 7 are not.
TEST(DualIsoRowPattern, ReaderTakesTheSameTopLevelAsTheDetector)
{
    const Clip clip;
    readers::Scratch scratch;
    const int stripes[4] = {30, 30, 10, 10};
    for (int n = 4; n <= 9; ++n)
    {
        const int highlights[4] = {0, 0, n, n};
        const readers::Readings r = readers::read(inputOf(clip, spreadFrame(stripes, highlights)), scratch);
        ASSERT_EQ(n < 7 ? 0 : 2, patternOfSpreads(r.spread));
        ASSERT_EQ(n < 7 ? 0 : 2, r.detector);
    }
}

// The detector takes the black offset under 5 % of 2048 samples. A bright group has n samples at 0, 300 at 40 and the rest at 50, so
// its spread is 50 from n = 101 on, and 10 before; a dark group has a spread of 30.
TEST(DualIsoRowPattern, ReaderTakesTheSameBlackOffsetAsTheDetector)
{
    const Clip clip;
    readers::Scratch scratch;
    for (const int n : {100, 101, 112, 120})
    {
        std::vector<uint16_t> frame(static_cast<size_t>(kSize) * kSize, 9999);
        for (int y = 0; y < kSize; ++y)
            for (int x = (y % 2) ? 0 : 1; x < kSize; x += 2)
            {
                const int sample = y / 4 * (kSize / 2) + x / 2;  // 0..2047 in this row group
                const int level = (y % 4) < 2 ? (sample < n ? 0 : sample < n + 300 ? 40 : 50) : (sample < 300 ? 0 : 30);
                frame[static_cast<size_t>(y) * kSize + x] = static_cast<uint16_t>(kBlack + level);
            }
        const readers::Readings r = readers::read(inputOf(clip, frame), scratch);
        ASSERT_EQ(n < 101 ? 10 : 50, r.spread[0]);
        ASSERT_EQ(30, r.spread[2]);
        ASSERT_EQ(n < 101 ? 2 : 0, patternOfSpreads(r.spread));
        ASSERT_EQ(n < 101 ? 2 : 0, r.detector);
    }
}

// The readers must get the samples and levels that the resolver got. A 12 bit clip and a lossless clip with a restricted range
// are scaled first: the frame below is read there, and is not read on a 14 bit clip with the same samples.
TEST(DualIsoRowPattern, ReaderInputIsTheOneOfTheResolver)
{
    const struct { int bits, black, white; uint16_t flag; bool read; } clips[] = {
        {14, 1024, 15000, 0, false},
        {12, 256, 3750, 0, true},
        {14, 1024, 3000, MLV_VIDEO_CLASS_FLAG_LJ92, true},
        {14, 1024, 15000, MLV_VIDEO_CLASS_FLAG_LJ92, false},
    };
    readers::Scratch scratch;
    for (const auto & c : clips)
    {
        Clip clip;
        clip.video->RAWI.raw_info.bits_per_pixel = c.bits;
        clip.video->RAWI.raw_info.black_level = c.black;
        clip.video->RAWI.raw_info.white_level = c.white;
        clip.video->MLVI.videoClass = static_cast<uint16_t>(MLV_VIDEO_CLASS_RAW | c.flag);
        clip.setCached(1);
        const std::vector<uint16_t> frame = flatFrame(1, 6, 1, c.black);
        (void)clip.runPixels(0, frame);
        const dualiso_full20bit_timing_t drawn = lastTiming();
        ASSERT_EQ(1, drawn.phase_probe_attempted);
        ASSERT_EQ(c.read ? 1 : 0, drawn.phase_probe_succeeded);

        const readers::FrameReading reading = readers::readFrame(clip.video, 0, frame.data(), drawn, scratch);
        ASSERT_TRUE(reading.taken);
        ASSERT_TRUE(reading.agrees);
        ASSERT_EQ(c.read, reading.readings.mean[0] - reading.readings.mean[1] >= 16.0);
        ASSERT_EQ(-2, clip.cached());
    }
}

// The resolver drops the first row of a GBRG frame, so what it calls row 0 is row 1 of the clip.
TEST(DualIsoRowPattern, ReaderDropsTheFirstRowOfAGbrgFrameAsTheResolverDoes)
{
    Clip clip;
    readers::Scratch scratch;
    clip.video->RAWI.raw_info.cfa_pattern = 0x01000201;
    const int signal[4] = {20, 300, 300, 20};
    std::vector<uint16_t> frame(static_cast<size_t>(kSize) * kSize, kBlack);
    for (int y = 0; y < kSize; ++y)
        std::fill_n(frame.begin() + static_cast<ptrdiff_t>(y) * kSize + 16, kSize - 16,
                    static_cast<uint16_t>(kBlack + signal[y & 3]));
    ASSERT_EQ(0, clip.runPixels(0, frame));  // rows 1 and 2 of the clip
    const readers::FrameReading reading = readers::readFrame(clip.video, 0, frame.data(), lastTiming(), scratch);
    ASSERT_TRUE(reading.taken);
    ASSERT_TRUE(reading.agrees);
    ASSERT_EQ(0, reading.readings.detector);
    const int spread[4] = {300, 300, 20, 20};
    for (int g = 0; g < 4; ++g)
    {
        ASSERT_EQ(spread[g], reading.readings.spread[g]);
        ASSERT_NEAR(static_cast<double>(spread[g]), reading.readings.mean[g], 1e-9);
    }
}

// The probe reads every fourth group of four rows. On a GBRG frame it starts at the second group that is left after the first row is
// dropped. Here every second group has pattern 0 and the others pattern 2, so a start one group off reads pattern 2.
TEST(DualIsoRowPattern, ReaderStartsAGbrgFrameInTheSameRowsAsTheProbe)
{
    Clip clip;
    readers::Scratch scratch;
    clip.video->RAWI.raw_info.cfa_pattern = 0x01000201;
    clip.setCached(0);
    std::vector<uint16_t> frame(static_cast<size_t>(kSize) * kSize, kBlack);
    for (int y = 1; y < kSize; ++y)
    {
        const int left = y - 1;  // the row after the first one is dropped
        const bool bright = kPatterns[(left / 4) % 2 ? 0 : 2][left & 3] != 0;
        std::fill_n(frame.begin() + static_cast<ptrdiff_t>(y) * kSize, kSize, static_cast<uint16_t>(kBlack + (bright ? 300 : 20)));
    }
    (void)clip.runPixels(0, frame);
    const dualiso_full20bit_timing_t drawn = lastTiming();
    ASSERT_EQ(1, drawn.phase_probe_succeeded);
    ASSERT_EQ(1, drawn.phase_implied_pattern);  // pattern 0; the field counts from 1
    const readers::FrameReading reading = readers::readFrame(clip.video, 0, frame.data(), drawn, scratch);
    ASSERT_TRUE(reading.taken);
    ASSERT_TRUE(reading.agrees);
    for (int g = 0; g < 4; ++g) ASSERT_NEAR(g < 2 ? 300.0 : 20.0, reading.readings.mean[g], 1e-9);
}

namespace {

// Goes to another working directory, and back.
struct WorkingDirectory
{
    explicit WorkingDirectory(const QString & path) { ASSERT_TRUE(QDir::setCurrent(path)); }
    ~WorkingDirectory() { QDir::setCurrent(old); }
    WorkingDirectory(const WorkingDirectory &) = delete;
    WorkingDirectory & operator=(const WorkingDirectory &) = delete;
    const QString old = QDir::currentPath();
};

QString mapFileName(const mlvObject_t * video)
{
    return QString::asprintf("%x_%ix%i.bpm", static_cast<unsigned>(video->IDNT.cameraModel), kSize, kSize);
}

void writeFile(const QString & path, const QByteArray & text)
{
    QFile file(path);
    ASSERT_TRUE(file.open(QIODevice::WriteOnly));
    ASSERT_EQ(text.size(), file.write(text));
}

// Map mode reads its pixels from a file in the working directory, named after the camera and the raw size. While this object lives, the
// working directory is a new folder of its own, so no other map file is read, overwritten or removed.
struct BadPixelMapFile
{
    BadPixelMapFile(const mlvObject_t * video, const QByteArray & pixels)
    {
        ASSERT_TRUE(folder.isValid());
        writeFile(folder.filePath(mapFileName(video)), pixels);
        inFolder.reset(new WorkingDirectory(folder.path()));
    }
    QTemporaryDir folder;
    std::unique_ptr<WorkingDirectory> inFolder;  // left before the folder is removed
};

}  // namespace

// The next row writes a map file. One that is there already belongs to somebody else and stays as it is.
TEST(DualIsoRowPattern, MapFileOfARowLeavesAnotherMapFileAlone)
{
    const Clip clip;
    const QTemporaryDir other;
    ASSERT_TRUE(other.isValid());
    const WorkingDirectory inOther(other.path());
    writeFile(mapFileName(clip.video), "12 34\n");
    {
        const BadPixelMapFile map(clip.video, "40 40\n");
        ASSERT_TRUE(QDir::current() != QDir(other.path()));
    }
    ASSERT_TRUE(QDir::current() == QDir(other.path()));
    QFile file(mapFileName(clip.video));
    ASSERT_TRUE(file.open(QIODevice::ReadOnly));
    ASSERT_EQ(std::string("12 34\n"), file.readAll().toStdString());
}

// The reader runs the raw corrections and the resolver once more on the open clip. Two frames in a row are drawn with and without
// that pass between them, for the four ways to correct bad pixels: off, one search per clip, one search per frame, a map from a
// file. The frames have their cold pixel in different places, so a map that is left over from the first frame corrects the wrong
// pixel of the second one. Compared: the second frame's samples and what `answers` below names. The other corrections are off.
TEST(DualIsoRowPattern, ReaderPassBetweenTwoFramesChangesNothingInTheSecond)
{
    const auto withPixel = [](std::vector<uint16_t> frame, int x, int y, int level) {
        frame[static_cast<size_t>(y) * kSize + x] = static_cast<uint16_t>(kBlack + level);
        return frame;
    };
    // The search per frame goes on only if the finished picture has a bad pixel as well. The one at 8, 40 is too weak for the raw frame
    // and stands out in the picture.
    const std::vector<uint16_t> first = withPixel(withPixel(flatTextured(3), 40, 40, -324), 8, 40, 90);
    const std::vector<uint16_t> second = withPixel(flat(3), 80, 81, -324);  // the probe can not read it
    const auto draw = [](Clip & clip, uint64_t index, std::vector<uint16_t> frame) {
        mlv_pipeline_capture_set_current_frame(index);
        applyLLRawProcObjectWorker(clip.video, frame.data(), frame.size() * sizeof(uint16_t), nullptr, 0);
        return frame;
    };
    const auto answers = [](const Clip & clip) {
        const dualiso_full20bit_timing_t t = lastTiming();
        const llrawprocObject_t * const l = clip.video->llrawproc;
        std::ostringstream text;
        text << std::setprecision(17);
        text << "initial " << t.pattern_initial << " resolved " << t.pattern_resolved << " source " << t.pattern_source << " result "
             << t.pattern_result << " probe " << t.phase_probe_attempted << t.phase_probe_succeeded << t.phase_probe_decisive
             << t.phase_probe_redetected << " cached " << t.phase_cached_pattern << " implied " << t.phase_implied_pattern
             << " outcome " << llrpGetLastDualIsoOutcome() << " stored " << l->diso_pattern << " match " << l->diso_auto_correction
             << " " << l->diso_ev_correction << " " << l->diso_black_delta << " map " << l->bpm_status << " "
             << l->bad_pixel_map.count;
        return text.str();
    };
    {   // a small step of a match value shows in the text
        const Clip clip;
        clip.video->llrawproc->diso_ev_correction = -1.0000001;
        const std::string before = answers(clip);
        clip.video->llrawproc->diso_ev_correction = -1.0000002;
        ASSERT_TRUE(before != answers(clip));
    }

    std::vector<uint16_t> uncorrected, uncorrectedSecond;
    for (const int mode : {0, 1, 2, 3})
    {
        std::vector<uint16_t> pixels[2];
        std::string told[2];
        for (const int withReader : {0, 1})
        {
            Clip clip;
            clip.video->llrawproc->bad_pixels = mode;
            const BadPixelMapFile map(clip.video, "40 40\n80 81\n");  // read in mode 3 only
            const std::vector<uint16_t> drawnFirst = draw(clip, 0, first);
            if (mode == 0) uncorrected = drawnFirst;
            ASSERT_EQ(mode == 0, drawnFirst == uncorrected);  // modes 1, 2 and 3 did correct a pixel
            if (mode == 3) ASSERT_EQ(2, static_cast<int>(clip.video->llrawproc->bad_pixel_map.count));  // the file was read
            if (withReader)
            {
                readers::Scratch scratch;
                const readers::FrameReading reading = readers::readFrame(clip.video, 0, first.data(), lastTiming(), scratch);
                ASSERT_TRUE(reading.taken);
                ASSERT_TRUE(reading.agrees);
            }
            pixels[withReader] = draw(clip, 1, second);
            told[withReader] = answers(clip);
            if (mode == 2)
            {
                // The finished picture of the second frame had no bad pixel, so the product has ended its search. A reader that comes
                // now gets the cold pixel, which the render did correct (below).
                ASSERT_EQ(3, clip.video->llrawproc->bpm_status);
                readers::ResolverInput input;
                ASSERT_TRUE(readers::resolverInput(clip.video, second.data(), &input));
                ASSERT_EQ(kBlack - 324, static_cast<int>(input.image[81 * kSize + 80]));
            }
        }
        if (mode == 0) uncorrectedSecond = pixels[0];
        ASSERT_EQ(mode >= 2, pixels[0] != uncorrectedSecond);  // mode 1 keeps the map of the first frame
        ASSERT_EQ(told[0], told[1]);
        ASSERT_TRUE(pixels[0] == pixels[1]);
    }
}

// The reader pass is not free of effects: it runs the product's corrections, which replace what the product keeps of its last run.
// Two of those things are pinned here. The render leaves 16 bit levels on the worker and "applied"; the pass leaves the levels of
// the raw samples and "not attempted".
TEST(DualIsoRowPattern, ReaderPassReplacesWhatTheProductKeepsOfTheRender)
{
    Clip clip;
    ASSERT_EQ(3, clip.run(0, 3, Light::Decided));
    const dualiso_full20bit_timing_t drawn = lastTiming();
    const llrawprocWorkerState_t * worker = nullptr;
    for (uint32_t i = 0; i < clip.video->llrawproc_worker_capacity; ++i)
    {
        const llrawprocWorkerState_t & slot = clip.video->llrawproc_workers[i];
        if (slot.in_use && pthread_equal(slot.thread_id, pthread_self())) worker = &slot;
    }
    ASSERT_TRUE(worker != nullptr);
    ASSERT_EQ(LLRP_DUAL_ISO_OUTCOME_APPLIED, llrpGetLastDualIsoOutcome());
    ASSERT_EQ(16, worker->dng_bit_depth);
    ASSERT_EQ(kBlack * 4, worker->dng_black_level);
    ASSERT_EQ(60000, worker->dng_white_level);

    readers::Scratch scratch;
    ASSERT_TRUE(readers::readFrame(clip.video, 0, makeFrame(3, Light::Decided).data(), drawn, scratch).taken);
    ASSERT_EQ(LLRP_DUAL_ISO_OUTCOME_NOT_ATTEMPTED, llrpGetLastDualIsoOutcome());
    ASSERT_EQ(14, worker->dng_bit_depth);
    ASSERT_EQ(kBlack, worker->dng_black_level);
    ASSERT_EQ(15000, worker->dng_white_level);
}

// A detector that got no memory for its histograms has read nothing. The product's timing shows it as it shows a frame without a
// pattern; the reader must not.
TEST(DualIsoRowPattern, ReaderDetectorWithoutItsBufferIsNotAFrameWithoutAPattern)
{
#ifdef _WIN32   // the seam of curve_engine_faults.cpp
    const Clip clip;
    const readers::ResolverInput input = inputOf(clip, flatTextured(3));
    for (const bool tooSmall : {false, true})  // no buffer yet; one that has to grow, which the product keeps when it can not
    {
        readers::Scratch scratch;
        if (tooSmall)
        {
            scratch.own.identify_histograms = static_cast<int *>(std::malloc(sizeof(int)));
            ASSERT_TRUE(scratch.own.identify_histograms != nullptr);
            scratch.own.identify_histogram_capacity = 1;
        }
        const curve_engine_faults::MemoryRefusal refusal(curve_engine_faults::MemoryRefusal::ScratchBuffer, 1,
                                                         4 * 16384 * sizeof(int));
        ASSERT_EQ(-2, readers::detectorPattern(input, scratch));
        ASSERT_TRUE(refusal.refused());
    }
    readers::Scratch scratch;
    ASSERT_EQ(3, readers::detectorPattern(input, scratch));
    ASSERT_EQ(-1, readers::detectorPattern(inputOf(clip, flat(3)), scratch));  // read, and no pattern
#else
    SKIP_TEST("the allocation seam is linked on Windows only");
#endif
}

// With a stored pattern of 5 the resolver detects the rows anew on every frame and the stored value stays 5. Only the rows it took
// tell two frames apart.
TEST(DualIsoRowPattern, ReaderAgreesOnlyWhenTheSameRowsWereTakenAsBright)
{
    Clip clip;
    readers::Scratch scratch;
    clip.video->llrawproc->diso_pattern = 5;
    const std::vector<uint16_t> shown = flatTextured(2);
    (void)clip.runPixels(0, shown);
    const dualiso_full20bit_timing_t drawn = lastTiming();
    ASSERT_EQ(5, drawn.pattern_resolved);
    ASSERT_EQ(3, drawn.pattern_result);  // pattern 2; the field counts from 1
    const readers::FrameReading same = readers::readFrame(clip.video, 0, shown.data(), drawn, scratch);
    ASSERT_TRUE(same.taken);
    ASSERT_TRUE(same.agrees);
    ASSERT_EQ(2, same.readings.detector);
    const readers::FrameReading other = readers::readFrame(clip.video, 0, flatTextured(0).data(), drawn, scratch);
    ASSERT_TRUE(other.taken);
    ASSERT_EQ(0, other.readings.detector);
    ASSERT_FALSE(other.agrees);
}

// Three frames without anything to read. None of them counts as a frame on which the readers agree with the render.
TEST(DualIsoRowPattern, ReaderTakesNothingFromAFrameThatNoResolverSaw)
{
    readers::Scratch scratch;
    const auto expectNothing = [](const readers::FrameReading & reading) {
        ASSERT_FALSE(reading.taken);
        ASSERT_FALSE(reading.agrees);
        ASSERT_EQ(std::string("nan,nan,nan,nan,-1,-1,-1,-1,-2"), readers::csvValues(reading.readings));
    };
    {   // a frame known to be damaged is not decoded again: the buffer stays as it was, with the frame before it
        Clip clip;
        ASSERT_EQ(0, mlvFrameHealthInit(clip.video));
        struct Health { mlvObject_t * v; ~Health() { mlvFrameHealthFree(v); } } health{clip.video};
        ASSERT_EQ(1, mlvMarkFrameBad(clip.video, 1));
        std::vector<uint16_t> buffer = makeFrame(3, Light::Decided);
        const std::vector<uint16_t> before = buffer;
        ASSERT_EQ(3, clip.runPixels(0, before));
        const dualiso_full20bit_timing_t drawn = lastTiming();
        ASSERT_TRUE(readers::readFrame(clip.video, 0, buffer.data(), drawn, scratch).taken);
        const int status = getMlvRawFrameUint16(clip.video, 1, buffer.data());
        ASSERT_NE(0, status);
        ASSERT_TRUE(before == buffer);
        expectNothing(readers::readFrame(clip.video, status, buffer.data(), drawn, scratch));
    }
    {   // a 12 bit clip with the raw corrections off: nothing scales its samples to the 14 bit levels
        Clip clip;
        clip.video->RAWI.raw_info.bits_per_pixel = 12;
        clip.video->RAWI.raw_info.black_level = 256;
        clip.video->RAWI.raw_info.white_level = 3750;
        const std::vector<uint16_t> frame = flatFrame(3, 100, 60, 256);
        (void)clip.runPixels(0, frame);
        const dualiso_full20bit_timing_t corrected = lastTiming();
        ASSERT_TRUE(readers::readFrame(clip.video, 0, frame.data(), corrected, scratch).taken);
        clip.video->llrawproc->fix_raw = 0;
        expectNothing(readers::readFrame(clip.video, 0, frame.data(), corrected, scratch));
    }
    {   // Dual ISO off: the frame is drawn without the resolver
        Clip clip;
        clip.video->llrawproc->dual_iso = 0;
        const std::vector<uint16_t> frame = makeFrame(3, Light::Decided);
        dualiso_debug_reset_full20bit_timing();
        (void)clip.runPixels(0, frame);
        expectNothing(readers::readFrame(clip.video, 0, frame.data(), lastTiming(), scratch));
    }
}

TEST(DualIsoRowPattern, ReaderCsvHasOneValuePerColumn)
{
    const std::string header = readers::csvHeader();
    const Clip clip;
    readers::Scratch scratch;
    const std::string values = readers::csvValues(readers::read(inputOf(clip, flat(3)), scratch));
    ASSERT_EQ(std::string("iq0,iq1,iq2,iq3,spread0,spread1,spread2,spread3,detector"), header);
    ASSERT_EQ(std::string("60,100,100,60,0,0,0,0,-1"), values);
    readers::Readings longest;  // no value is cut off
    for (double & mean : longest.mean) mean = -1e300;
    const std::string text = readers::csvValues(longest);
    ASSERT_EQ(static_cast<ptrdiff_t>(8), std::count(text.begin(), text.end(), ','));

    // 6120 samples of 20, one of them 19: under the probe's limit of 16 over 4, and it must not read as 20.
    readers::Readings under;
    for (double & mean : under.mean) mean = 122399.0 / 6120.0;
    ASSERT_EQ(under.mean[0], std::strtod(readers::csvValues(under).c_str(), nullptr));
    ASSERT_TRUE(std::strtod(readers::csvValues(under).c_str(), nullptr) < 20.0);

    readers::ResolverInput cut = inputOf(clip, flat(3));  // not a whole frame: nothing is read past its end
    cut.image.resize(1);
    ASSERT_EQ(std::string("nan,nan,nan,nan,-1,-1,-1,-1,-2"), readers::csvValues(readers::read(cut, scratch)));
}

// Skips on a host without a locale that writes a decimal comma.
TEST(DualIsoRowPattern, ReaderCsvHasADecimalPointInEveryLocale)
{
    struct NumericLocale
    {
        const std::string old = std::setlocale(LC_NUMERIC, nullptr);
        ~NumericLocale() { std::setlocale(LC_NUMERIC, old.c_str()); }
    } restore;
    const auto older = [] {  // as the harness prints its older columns
        char text[16];
        std::snprintf(text, sizeof(text), "%.1f", 40.5);
        return std::string(text);
    };
    bool comma = false;
    for (const char * name : {"de_DE.UTF-8", "de_DE.utf8", "de_DE", "German_Germany.1252", "German"})
        if (!comma && std::setlocale(LC_NUMERIC, name)) comma = older() == "40,5";
    if (!comma) SKIP_TEST("this host has no locale with a decimal comma");

    readers::useDecimalPoint();
    readers::Readings r;
    for (int g = 0; g < 4; ++g) r.mean[g] = g < 2 ? 40.5 : 20.5;
    ASSERT_EQ(std::string("40.5,40.5,20.5,20.5,-1,-1,-1,-1,-2"), readers::csvValues(r));
    ASSERT_EQ(std::string("40.5"), older());
}
