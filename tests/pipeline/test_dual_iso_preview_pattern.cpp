/*!
 * \file test_dual_iso_preview_pattern.cpp
 * \brief DUALISO-PREVIEW-PATTERN-NEVER-RECHECKED-1: Dual ISO preview mode (dual_iso == 2) uses the bright/dark row pattern of
 *        the frame it renders. On some clips that pattern moves by one sensor row per camera frame; preview detected it on the
 *        first frame and kept it. All frames are synthetic, on a video object with no file. The tests stay out of
 *        test_dual_iso_pipeline.cpp because that file is a pinned generator source of
 *        tests/fixtures/golden/pipeline_hashes.provenance.json, and these tests add no golden.
 */

#include "../common/minitest.h"

#include "../../src/mlv_include.h"
#include "../../src/mlv/llrawproc/dualiso.h"
#include "../../src/mlv/llrawproc/llrawproc.h"
#include "../../src/mlv/llrawproc/llrawproc_object.h"

#include <QByteArray>
#include <QtGlobal>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <thread>
#include <vector>

namespace
{

constexpr int kRggb = 0x02010100;
constexpr int kGbrg = 0x01000201;
constexpr int kBggr = 0x00010102;
constexpr int kGrbg = 0x01020001;

// Bright rows by pattern 1..4 (dualiso.c dualiso_resolve_iso_pattern).
const int kBrightRows[4][4] = { { 1, 1, 0, 0 }, { 1, 0, 0, 1 }, { 0, 0, 1, 1 }, { 0, 1, 1, 0 } };

// The pattern of a clip that moves by one sensor row per frame: bright rows {0,1}, {1,2}, {2,3}, {3,0}.
int movingPattern(int frame)
{
    static const int patterns[4] = { 1, 4, 3, 2 };
    return patterns[frame & 3];
}

struct PhaseSwitch
{
    PhaseSwitch() : had(qEnvironmentVariableIsSet(name())), old(qgetenv(name())) { on(); }
    ~PhaseSwitch()
    {
        if (had) qputenv(name(), old);
        else qunsetenv(name());
        dualiso_debug_reset_phase_verify_env_cache();
    }
    void on() { qunsetenv(name()); dualiso_debug_reset_phase_verify_env_cache(); }
    void off() { qputenv(name(), "0"); dualiso_debug_reset_phase_verify_env_cache(); }
    static const char * name() { return "MLVAPP_DISO_PER_FRAME_PHASE"; }
    bool had;
    QByteArray old;
};

struct Worker
{
    Worker() { llrpInitWorkerState(&state); }
    ~Worker() { llrpFreeWorkerState(&state); }
    Worker(const Worker &) = delete;
    Worker & operator=(const Worker &) = delete;
    llrawprocWorkerState_t state;
};

// A Dual ISO clip with no file: the llrawproc worker reads only the RAWI block and the llrawproc object. Every correction
// except Dual ISO is off.
struct Clip
{
    explicit Clip(int mode = 2, int width_in = 640, int height_in = 512) : width(width_in), height(height_in)
    {
        video->RAWI.xRes = static_cast<uint16_t>(width);
        video->RAWI.yRes = static_cast<uint16_t>(height);
        video->RAWI.raw_info.width = width;
        video->RAWI.raw_info.height = height;
        video->RAWI.raw_info.pitch = width;
        video->RAWI.raw_info.bits_per_pixel = 14;
        video->RAWI.raw_info.black_level = 2048;
        video->RAWI.raw_info.white_level = 15000;
        video->RAWI.raw_info.cfa_pattern = kRggb;
        llrawprocObject_t * raw = video->llrawproc;
        raw->fix_raw = 1;
        raw->vertical_stripes = 0;
        raw->bad_pixels = 0;
        raw->diso_validity = 2;
        raw->dual_iso = mode;
        raw->diso1 = 100;
        raw->diso2 = 400;
        raw->diso_averaging = 1;   // mean23, for the full merge
        raw->diso_auto_correction = -1;
        raw->diso_ev_correction = 1.0;
        raw->diso_black_delta = -1;
    }
    ~Clip() { freeMlvObject(video); }
    Clip(const Clip &) = delete;
    Clip & operator=(const Clip &) = delete;

    // One llrawproc run of `frame`; returns the picture. The worker keeps the pattern the run used.
    std::vector<uint16_t> run(const std::vector<uint16_t> & frame, Worker & worker, int * outcome = nullptr)
    {
        std::vector<uint16_t> out = frame;
        applyLLRawProcObjectWorker(video, out.data(), out.size() * sizeof(out[0]), &worker.state, 0);
        if (outcome) *outcome = llrpGetLastDualIsoOutcome();
        return out;
    }

    mlvObject_t * video = initMlvObject();
    const int width;
    const int height;
};

struct Scene
{
    double brightSignal = 0.5;   // of the range over black, at the brightest place of a bright row
    double ratio = 4.0;          // bright rows over dark rows
    double red = 1.0;            // against green
    double blue = 1.0;
};

// A smooth textured scene that differs per `seed`, with the rows of `pattern` (1..4) bright. The MCRAW reader moves every
// sensor layout to RGGB and keeps the clip's cfa_pattern (video_mlv.c).
std::vector<uint16_t> makeFrame(const Clip & clip, int pattern, int seed, const Scene & scene = Scene())
{
    const int black = clip.video->RAWI.raw_info.black_level;
    const int span = clip.video->RAWI.raw_info.white_level - black;
    const bool mcraw = (clip.video->MLVI.videoClass & MLV_VIDEO_CLASS_FLAG_MCRAW) != 0;
    const int cfa = mcraw ? kRggb : clip.video->RAWI.raw_info.cfa_pattern;
    const bool greenFirst = cfa == kGbrg || cfa == kGrbg;
    const bool redRowOdd = cfa == kGbrg || cfa == kBggr;
    std::vector<uint16_t> frame(static_cast<std::size_t>(clip.width) * static_cast<std::size_t>(clip.height));
    for (int y = 0; y < clip.height; ++y) {
        const double gain = scene.brightSignal * span / (kBrightRows[pattern - 1][y & 3] ? 1.0 : scene.ratio);
        for (int x = 0; x < clip.width; ++x) {
            const int place = (x / 4 + y / 8 + seed * 5) % 64;
            const double light = 0.1 + 0.9 * (place < 32 ? place : 63 - place) / 31.0;
            const bool green = greenFirst ? ((x ^ y) & 1) == 0 : ((x ^ y) & 1) != 0;
            const bool redRow = ((y & 1) != 0) == redRowOdd;
            const double colour = green ? 1.0 : (redRow ? scene.red : scene.blue);
            const int noise = ((x * 7 + y * 13 + seed * 11) & 7) - 4;
            frame[static_cast<std::size_t>(y) * static_cast<std::size_t>(clip.width) + static_cast<std::size_t>(x)] =
                static_cast<uint16_t>(black + static_cast<int>(gain * light * colour) + noise);
        }
    }
    return frame;
}

// Two flat halves: bright rows 6048 | 8048, dark rows 3048 | 3548.
std::vector<uint16_t> makeSplitFrame(const Clip & clip, int pattern)
{
    std::vector<uint16_t> frame(static_cast<std::size_t>(clip.width) * static_cast<std::size_t>(clip.height));
    for (std::size_t i = 0; i < frame.size(); ++i) {
        const std::size_t y = i / static_cast<std::size_t>(clip.width);
        const bool right = i % static_cast<std::size_t>(clip.width) >= static_cast<std::size_t>(clip.width / 2);
        frame[i] = kBrightRows[pattern - 1][y & 3] ? (right ? 8048 : 6048) : (right ? 3548 : 3048);
    }
    return frame;
}

// Sets the pixels that the resolver's probe reads (dualiso_phase_probe) in the rows `rows` (y & 3).
void setProbeSites(const Clip & clip, std::vector<uint16_t> & frame, const int (&rows)[4], uint16_t value)
{
    for (int y = 0; y < clip.height; ++y) {
        if (y % 16 >= 4 || !rows[y & 3]) continue;
        for (int x = 1 - y % 2; x < clip.width; x += 8) {
            frame[static_cast<std::size_t>(y) * static_cast<std::size_t>(clip.width) + static_cast<std::size_t>(x)] = value;
        }
    }
}

// `frame` rendered in preview mode with the pattern set by hand (1..4), on the levels of `like`.
std::vector<uint16_t> renderWithExplicitPattern(const Clip & like, const std::vector<uint16_t> & frame, int pattern)
{
    Clip clip(2, like.width, like.height);
    clip.video->RAWI.raw_info = like.video->RAWI.raw_info;
    clip.video->MLVI.videoClass = like.video->MLVI.videoClass;
    clip.video->llrawproc->diso_pattern = pattern;
    Worker worker;
    int outcome = -1;
    const std::vector<uint16_t> out = clip.run(frame, worker, &outcome);
    ASSERT_EQ(static_cast<int>(LLRP_DUAL_ISO_OUTCOME_APPLIED), outcome);
    ASSERT_EQ(pattern, worker.state.diso_pattern);
    return out;
}

// What the last pattern work of this worker left in the histogram that the probe and the full detector share: nothing (a
// bright frame's probe does not use it), a sample (a dim frame's probe), or every green pixel (the full detector).
long long patternHistogramCount(const Worker & worker)
{
    const int * bins = worker.state.diso_full20bit_scratch.identify_histograms;
    long long count = 0;
    for (int i = 0; bins && i < 4 * 16384; ++i) count += bins[i];
    return count;
}

unsigned long long pictureHash(const std::vector<uint16_t> & picture)
{
    unsigned long long hash = 1469598103934665603ULL;
    for (const uint16_t value : picture) hash = (hash ^ value) * 1099511628211ULL;
    return hash;
}

void useRestrictedRange(Clip & clip)
{
    clip.video->MLVI.videoClass |= MLV_VIDEO_CLASS_FLAG_LJ92;   // with white < 15000: llrawproc.c scale_restricted_range
    clip.video->RAWI.raw_info.white_level = 6000;
}

// A moving clip of another sensor layout. The red rows stay brighter than the blue ones whatever their ISO, so a check that
// reads the red and blue pixels for the green ones sees no pattern, or a wrong one.
void movingClipOfLayoutUsesItsOwnPatterns(int cfa, bool mcraw)
{
    PhaseSwitch phase;
    Clip clip;
    clip.video->RAWI.raw_info.cfa_pattern = cfa;
    if (mcraw) clip.video->MLVI.videoClass |= MLV_VIDEO_CLASS_FLAG_MCRAW;
    Scene coloured;
    coloured.red = 0.9;
    coloured.blue = 0.15;
    clip.video->llrawproc->diso_pattern = -movingPattern(0);
    Worker worker;
    for (int frame = 0; frame < 11; ++frame) {
        const int pattern = frame < 8 ? movingPattern(frame) : (frame == 9 ? 3 : 1);
        const std::vector<uint16_t> source =
            frame < 8 ? makeFrame(clip, pattern, frame, coloured) : makeSplitFrame(clip, pattern);
        int outcome = -1;
        const std::vector<uint16_t> out = clip.run(source, worker, &outcome);
        if (worker.state.diso_pattern != -pattern) std::fprintf(stderr, "cfa=%08x mcraw=%d frame=%d\n", cfa, mcraw ? 1 : 0, frame);
        ASSERT_EQ(-pattern, worker.state.diso_pattern);
        ASSERT_TRUE(out == renderWithExplicitPattern(clip, source, pattern));
        ASSERT_EQ(static_cast<int>(LLRP_DUAL_ISO_OUTCOME_APPLIED), outcome);
    }
}

} // namespace

TEST(DualIsoPreviewPattern, EachFrameOfAMovingClipUsesItsOwnPattern)
{
    PhaseSwitch phase;
    for (const bool restrictedRange : { false, true }) {
        Clip clip;
        if (restrictedRange) useRestrictedRange(clip);
        Worker worker;
        for (int frame = 0; frame < 12; ++frame) {
            int outcome = -1;
            clip.run(makeFrame(clip, movingPattern(frame), frame), worker, &outcome);
            if (worker.state.diso_pattern != -movingPattern(frame)) {
                std::fprintf(stderr, "restrictedRange=%d frame=%d\n", restrictedRange ? 1 : 0, frame);
            }
            ASSERT_EQ(-movingPattern(frame), worker.state.diso_pattern);
            ASSERT_EQ(-movingPattern(frame), clip.video->llrawproc->diso_pattern);
            ASSERT_EQ(static_cast<int>(LLRP_DUAL_ISO_OUTCOME_APPLIED), outcome);
        }
        // The full detector ran, and its trace is visible (SteadyClipKeepsItsPictureAndNeverRunsTheFullDetector reads it).
        ASSERT_EQ(static_cast<long long>(clip.width) * clip.height / 2, patternHistogramCount(worker));
    }
}

TEST(DualIsoPreviewPattern, MovingClipPictureEqualsTheOneOfItsRightExplicitPattern)
{
    PhaseSwitch phase;
    Clip clip;
    Worker worker;
    for (int frame = 0; frame < 12; ++frame) {
        const std::vector<uint16_t> source = makeFrame(clip, movingPattern(frame), frame);
        const std::vector<uint16_t> right = renderWithExplicitPattern(clip, source, movingPattern(frame));
        int outcome = -1;
        const std::vector<uint16_t> out = clip.run(source, worker, &outcome);
        if (out != right) std::fprintf(stderr, "frame=%d pattern=%d\n", frame, worker.state.diso_pattern);
        ASSERT_TRUE(out == right);
        ASSERT_EQ(static_cast<int>(LLRP_DUAL_ISO_OUTCOME_APPLIED), outcome);
        // The comparison can fail: each other pattern gives another picture.
        for (int other = 1; frame < 4 && other <= 4; ++other) {
            if (other == movingPattern(frame)) continue;
            Clip wrong;
            wrong.video->llrawproc->diso_pattern = other;
            Worker wrongWorker;
            ASSERT_TRUE(wrong.run(source, wrongWorker) != right);
        }
    }
}

TEST(DualIsoPreviewPattern, SwitchFromTheFullMergeFollowsTheMovingClip)
{
    PhaseSwitch phase;
    Clip clip(1);
    Worker worker;
    for (int frame = 0; frame < 12; ++frame) {
        if (frame == 5) llrpSetDualIsoMode(clip.video, 2);
        const std::vector<uint16_t> source = makeFrame(clip, movingPattern(frame), frame);
        int outcome = -1;
        const std::vector<uint16_t> out = clip.run(source, worker, &outcome);
        if (worker.state.diso_pattern != -movingPattern(frame)) {
            std::fprintf(stderr, "mode=%d frame=%d\n", llrpGetDualIsoMode(clip.video), frame);
        }
        ASSERT_EQ(-movingPattern(frame), worker.state.diso_pattern);
        if (frame >= 5) ASSERT_TRUE(out == renderWithExplicitPattern(clip, source, movingPattern(frame)));
        ASSERT_EQ(static_cast<int>(LLRP_DUAL_ISO_OUTCOME_APPLIED), outcome);
    }
}

TEST(DualIsoPreviewPattern, TwoWorkersOutOfOrderEachUseThePatternOfTheirOwnFrame)
{
    PhaseSwitch phase;
    // In a fixed order on one thread.
    {
        Clip clip;
        Worker workers[2];
        const int order[] = { 3, 0, 6, 1, 1, 9, 2, 4, 11, 5, 8, 7 };
        int turn = 0;
        for (const int frame : order) {
            Worker & worker = workers[turn++ & 1];
            int outcome = -1;
            clip.run(makeFrame(clip, movingPattern(frame), frame), worker, &outcome);
            if (worker.state.diso_pattern != -movingPattern(frame)) std::fprintf(stderr, "turn=%d frame=%d\n", turn, frame);
            ASSERT_EQ(-movingPattern(frame), worker.state.diso_pattern);
            ASSERT_EQ(static_cast<int>(LLRP_DUAL_ISO_OUTCOME_APPLIED), outcome);
        }
    }
    // On two threads that share the clip, in whatever order they come.
    {
        Clip clip;
        std::vector<uint16_t> frames[4];
        for (int frame = 0; frame < 4; ++frame) frames[frame] = makeFrame(clip, movingPattern(frame), frame);
        const int runs = 16;
        std::vector<int> patterns[2] = { std::vector<int>(runs), std::vector<int>(runs) };
        std::vector<int> outcomes[2] = { std::vector<int>(runs), std::vector<int>(runs) };
        const auto frameOf = [](int who, int i) { return who == 0 ? i & 3 : (2 * 16 - i) & 3; };
        const auto render = [&](int who) {
            Worker worker;
            for (int i = 0; i < runs; ++i) {
                clip.run(frames[frameOf(who, i)], worker, &outcomes[who][i]);
                patterns[who][i] = worker.state.diso_pattern;
            }
        };
        std::thread other(render, 1);
        render(0);
        other.join();
        for (int who = 0; who < 2; ++who) {
            for (int i = 0; i < runs; ++i) {
                ASSERT_EQ(-movingPattern(frameOf(who, i)), patterns[who][i]);
                ASSERT_EQ(static_cast<int>(LLRP_DUAL_ISO_OUTCOME_APPLIED), outcomes[who][i]);
            }
        }
    }
}

// A GBRG or GRBG frame has its green pixels where an RGGB frame has red and blue. diso_get_full20bit starts a GBRG frame one
// row down.
TEST(DualIsoPreviewPattern, MovingClipWithAGbrgSensorUsesTheRowsOfThePreview)
{
    movingClipOfLayoutUsesItsOwnPatterns(kGbrg, false);
}

// The full merge refuses the two layouts below, the preview renders them.
TEST(DualIsoPreviewPattern, MovingClipWithAGrbgSensorUsesTheRowsOfThePreview)
{
    movingClipOfLayoutUsesItsOwnPatterns(kGrbg, false);
}

TEST(DualIsoPreviewPattern, MovingClipWithABggrSensorUsesItsOwnPatterns)
{
    movingClipOfLayoutUsesItsOwnPatterns(kBggr, false);
}

TEST(DualIsoPreviewPattern, MovingClipFromTheMcrawReaderUsesItsOwnPatterns)
{
    for (const int cfa : { kRggb, kGbrg, kBggr, kGrbg }) movingClipOfLayoutUsesItsOwnPatterns(cfa, true);
}

// The preview takes the resolver's word, also where bright spots on its probe sites make it name the wrong rows (here 3 for 1).
TEST(DualIsoPreviewPattern, FrameTheResolverMisreadsGetsThePatternOfTheFullMerge)
{
    PhaseSwitch phase;
    Clip preview;
    Clip merge(1);
    Worker previewWorker;
    Worker mergeWorker;
    const std::vector<uint16_t> seed = makeSplitFrame(preview, 1);
    std::vector<uint16_t> spots = seed;
    setProbeSites(preview, spots, kBrightRows[2], 9500);
    for (const std::vector<uint16_t> & source : { seed, spots, seed }) {
        preview.run(source, previewWorker);
        merge.run(source, mergeWorker);
        dualiso_full20bit_timing_t timing = {};
        dualiso_debug_get_full20bit_timing(&timing);
        std::printf("[diso-preview-pattern] spots=%d preview=%d merge=%d\n", source == spots ? 1 : 0,
                    previewWorker.state.diso_pattern, timing.pattern_resolved);
        ASSERT_EQ(timing.pattern_resolved, previewWorker.state.diso_pattern);
    }
}

// A refused frame leaves the cached pattern as it found it, so an undecided frame after it is still read with the pattern of
// the last frame that was rendered.
TEST(DualIsoPreviewPattern, RefusedPreviewDoesNotChangeThePatternOfTheNextFrame)
{
    PhaseSwitch phase;
    Clip clip(2, 640, 504);
    Worker worker;
    clip.run(makeSplitFrame(clip, 1), worker);
    ASSERT_EQ(-1, worker.state.diso_pattern);

    std::vector<uint16_t> flat(static_cast<std::size_t>(clip.width) * static_cast<std::size_t>(clip.height));
    for (std::size_t i = 0; i < flat.size(); ++i) {
        flat[i] = kBrightRows[3][(i / static_cast<std::size_t>(clip.width)) & 3] ? 7200 : 4600;
    }
    int outcome = -1;
    clip.run(flat, worker, &outcome);
    ASSERT_EQ(static_cast<int>(LLRP_DUAL_ISO_OUTCOME_NOT_APPLIED), outcome);
    ASSERT_EQ(-1, worker.state.diso_pattern);
    ASSERT_EQ(-1, clip.video->llrawproc->diso_pattern);

    std::vector<uint16_t> undecided = makeSplitFrame(clip, 1);
    const int allRows[4] = { 1, 1, 1, 1 };
    setProbeSites(clip, undecided, allRows, 4200);
    const std::vector<uint16_t> out = clip.run(undecided, worker, &outcome);
    ASSERT_EQ(-1, worker.state.diso_pattern);
    ASSERT_TRUE(out == renderWithExplicitPattern(clip, undecided, 1));
    ASSERT_EQ(static_cast<int>(LLRP_DUAL_ISO_OUTCOME_APPLIED), outcome);
}

// MLVAPP_DISO_PER_FRAME_PHASE=0 is the preview as it was before the check (SwitchedOffKeepsTheFirstPattern).
TEST(DualIsoPreviewPattern, SteadyClipKeepsItsPictureAndNeverRunsTheFullDetector)
{
    PhaseSwitch phase;
    for (const bool dim : { false, true }) {
        Scene scene;
        if (dim) {   // under the probe's absolute floor, so it decides by its histogram
            scene.brightSignal = 0.012;
            scene.ratio = 8.0;
        }
        for (int pattern = 1; pattern <= 4; ++pattern) {
            Clip checked;
            Clip unchecked;
            Worker checkedWorker;
            Worker uncheckedWorker;
            for (int frame = 0; frame < 4; ++frame) {
                const std::vector<uint16_t> source = makeFrame(checked, pattern, frame, scene);
                int outcome = -1;
                phase.on();
                const std::vector<uint16_t> out = checked.run(source, checkedWorker, &outcome);
                phase.off();
                const std::vector<uint16_t> before = unchecked.run(source, uncheckedWorker);
                ASSERT_TRUE(out == before);
                ASSERT_EQ(-pattern, checkedWorker.state.diso_pattern);
                ASSERT_EQ(static_cast<int>(LLRP_DUAL_ISO_OUTCOME_APPLIED), outcome);
                const long long count = patternHistogramCount(checkedWorker);
                ASSERT_TRUE(count < static_cast<long long>(checked.width) * checked.height / 8);
                if (!dim) ASSERT_EQ(0LL, count);
                std::printf("[diso-preview-pattern] steady dim=%d pattern=%d frame=%d picture=%016llx\n",
                            dim ? 1 : 0, pattern, frame, pictureHash(out));
            }
        }
    }
}

TEST(DualIsoPreviewPattern, FrameThatShowsNoPatternKeepsTheCachedOne)
{
    PhaseSwitch phase;
    for (const int level : { 0, 3000 }) {   // over black: a black frame, a flat grey one
        Clip checked;
        Clip unchecked;
        Worker checkedWorker;
        Worker uncheckedWorker;
        const std::vector<uint16_t> decided = makeFrame(checked, 3, 0);
        std::vector<uint16_t> undecided(decided.size());
        for (std::size_t i = 0; i < undecided.size(); ++i) {
            undecided[i] = static_cast<uint16_t>(2048 + level + static_cast<int>((i / 7) % 5) - 2);
        }
        for (int frame = 0; frame < 3; ++frame) {
            const std::vector<uint16_t> & source = frame == 0 ? decided : undecided;
            int outcome = -1;
            int outcomeBefore = -1;
            phase.on();
            const std::vector<uint16_t> out = checked.run(source, checkedWorker, &outcome);
            phase.off();
            const std::vector<uint16_t> before = unchecked.run(source, uncheckedWorker, &outcomeBefore);
            ASSERT_EQ(-3, checkedWorker.state.diso_pattern);
            ASSERT_EQ(-3, checked.video->llrawproc->diso_pattern);
            ASSERT_TRUE(out == before);
            ASSERT_EQ(outcomeBefore, outcome);
        }
    }
}

// An explicit pattern is the user's choice: the preview keeps it as before, and the full merge keeps it too.
TEST(DualIsoPreviewPattern, ExplicitPatternIsNeverReplaced)
{
    PhaseSwitch phase;
    for (const int mode : { 2, 1 }) {
        for (int pattern = 1; pattern <= 4; ++pattern) {
            Clip checked(mode);
            Clip unchecked(mode);
            checked.video->llrawproc->diso_pattern = pattern;
            unchecked.video->llrawproc->diso_pattern = pattern;
            Worker checkedWorker;
            Worker uncheckedWorker;
            for (int frame = 0; frame < 4; ++frame) {
                const std::vector<uint16_t> source = makeFrame(checked, movingPattern(frame), frame);
                phase.on();
                const std::vector<uint16_t> out = checked.run(source, checkedWorker);
                phase.off();
                const std::vector<uint16_t> before = unchecked.run(source, uncheckedWorker);
                ASSERT_EQ(pattern, checkedWorker.state.diso_pattern);
                ASSERT_EQ(pattern, checked.video->llrawproc->diso_pattern);
                if (mode == 2) ASSERT_TRUE(out == before);
            }
        }
    }
}

TEST(DualIsoPreviewPattern, SwitchedOffKeepsTheFirstPattern)
{
    PhaseSwitch phase;
    phase.off();
    Clip clip;
    Clip first;   // the first frame's pattern set by hand
    first.video->llrawproc->diso_pattern = movingPattern(0);
    Worker worker;
    Worker firstWorker;
    for (int frame = 0; frame < 8; ++frame) {
        const std::vector<uint16_t> source = makeFrame(clip, movingPattern(frame), frame);
        int outcome = -1;
        int firstOutcome = -1;
        const std::vector<uint16_t> out = clip.run(source, worker, &outcome);
        ASSERT_EQ(-movingPattern(0), worker.state.diso_pattern);
        ASSERT_TRUE(out == first.run(source, firstWorker, &firstOutcome));
        ASSERT_EQ(firstOutcome, outcome);
        std::printf("[diso-preview-pattern] off frame=%d picture=%016llx\n", frame, pictureHash(out));
    }
}

// Two constant levels give the preview no point to fit, whatever the pattern. This needs a height that puts as many sampled
// rows (every fifth) in each of the four row phases: 504 has 25 in each. 512 has one more in phase 0, and then the one step
// of the bright histogram passes the outlier filter for patterns 3 and 4.
TEST(DualIsoPreviewPattern, RefusedPreviewStaysNotAppliedAndLeavesTheFrame)
{
    PhaseSwitch phase;
    Clip clip(2, 640, 504);
    Worker worker;
    clip.run(makeFrame(clip, movingPattern(0), 0), worker);
    ASSERT_EQ(-movingPattern(0), worker.state.diso_pattern);
    for (int frame = 1; frame < 5; ++frame) {
        std::vector<uint16_t> rows(static_cast<std::size_t>(clip.width) * static_cast<std::size_t>(clip.height));
        for (std::size_t i = 0; i < rows.size(); ++i) {
            const std::size_t y = i / static_cast<std::size_t>(clip.width);
            rows[i] = kBrightRows[movingPattern(frame) - 1][y & 3] ? 7200 : 4600;
        }
        int outcome = -1;
        for (int pattern = 1; pattern <= 4; ++pattern) {   // the frame itself is refused under each pattern
            Clip byHand(2, clip.width, clip.height);
            byHand.video->llrawproc->diso_pattern = pattern;
            Worker byHandWorker;
            byHand.run(rows, byHandWorker, &outcome);
            ASSERT_EQ(static_cast<int>(LLRP_DUAL_ISO_OUTCOME_NOT_APPLIED), outcome);
        }
        outcome = -1;
        const std::vector<uint16_t> out = clip.run(rows, worker, &outcome);
        ASSERT_EQ(static_cast<int>(LLRP_DUAL_ISO_OUTCOME_NOT_APPLIED), outcome);
        ASSERT_TRUE(out == rows);
    }
}

// The resolver writes its work into the timing record of the thread's last full merge. A preview is no full merge: the record
// stays that merge's, and the per-run copy that the telemetry reads stays unmeasured.
TEST(DualIsoPreviewPattern, PreviewLeavesTheFullMergeTimingRecordAlone)
{
    PhaseSwitch phase;
    Clip clip(1);
    Worker worker;
    clip.run(makeFrame(clip, movingPattern(0), 0), worker);
    clip.run(makeFrame(clip, movingPattern(1), 1), worker);
    dualiso_full20bit_timing_t merge = {};
    dualiso_debug_get_full20bit_timing(&merge);
    ASSERT_EQ(1, merge.phase_probe_redetected);
    ASSERT_EQ(-movingPattern(1), merge.pattern_resolved);

    llrpSetDualIsoMode(clip.video, 2);
    for (int frame = 2; frame < 6; ++frame) {
        clip.run(makeFrame(clip, movingPattern(frame == 5 ? 4 : frame), frame), worker);
        dualiso_full20bit_timing_t now = {};
        dualiso_debug_get_full20bit_timing(&now);
        ASSERT_EQ(merge.pattern_initial, now.pattern_initial);
        ASSERT_EQ(merge.pattern_resolved, now.pattern_resolved);
        ASSERT_EQ(merge.pattern_source, now.pattern_source);
        ASSERT_EQ(merge.pattern_result, now.pattern_result);
        ASSERT_EQ(merge.phase_verify_enabled, now.phase_verify_enabled);
        ASSERT_EQ(merge.phase_probe_attempted, now.phase_probe_attempted);
        ASSERT_EQ(merge.phase_probe_succeeded, now.phase_probe_succeeded);
        ASSERT_EQ(merge.phase_probe_decisive, now.phase_probe_decisive);
        ASSERT_EQ(merge.phase_probe_redetected, now.phase_probe_redetected);
        ASSERT_EQ(merge.phase_cached_pattern, now.phase_cached_pattern);
        ASSERT_EQ(merge.phase_implied_pattern, now.phase_implied_pattern);
        dualiso_full20bit_timing_t run = {};
        llrpGetLastDualIsoFull20bitTiming(&run);
        ASSERT_EQ(static_cast<int>(DUALISO_FULL20_PATTERN_SOURCE_NONE), run.pattern_source);
        ASSERT_EQ(0, run.phase_probe_attempted);
        ASSERT_EQ(0, run.valid);
    }
}

// Opt-in (MLVAPP_DISO_PREVIEW_PATTERN_BENCH=<frames per case>): the time of one preview frame. It prints and asserts nothing
// about time.
TEST(DualIsoPreviewPattern, PreviewFrameTimeBench)
{
    const int runs = std::min(qgetenv("MLVAPP_DISO_PREVIEW_PATTERN_BENCH").toInt(), 10000);
    if (runs <= 0) SKIP_TEST("Set MLVAPP_DISO_PREVIEW_PATTERN_BENCH=<frames per case> to run the preview time bench.");

    PhaseSwitch phase;
    const int sizes[2][2] = { { 1920, 804 }, { 5760, 2160 } };
    for (const auto & size : sizes) {
        for (const char * const name : { "steady", "moving", "dim_steady", "dim_moving" }) {
            const QByteArray kind(name);
            Clip clip(2, size[0], size[1]);
            Scene scene;
            if (kind.startsWith("dim")) {
                scene.brightSignal = 0.012;
                scene.ratio = 8.0;
            }
            std::vector<uint16_t> frames[4];
            for (int frame = 0; frame < 4; ++frame) {
                frames[frame] = makeFrame(clip, kind.endsWith("moving") ? movingPattern(frame) : 1, frame, scene);
            }
            Worker worker;
            std::vector<double> dualIsoMs;
            std::vector<double> runMs;
            for (int i = -8; i < runs; ++i) {   // 8 frames of warm-up
                std::vector<uint16_t> out = frames[(i + 8) & 3];
                const auto start = std::chrono::steady_clock::now();
                applyLLRawProcObjectWorker(clip.video, out.data(), out.size() * sizeof(out[0]), &worker.state, 0);
                const std::chrono::duration<double, std::milli> elapsed = std::chrono::steady_clock::now() - start;
                if (i < 0) continue;
                dualIsoMs.push_back(llrpGetLastDualIsoMilliseconds());
                runMs.push_back(elapsed.count());
            }
            std::sort(dualIsoMs.begin(), dualIsoMs.end());
            std::sort(runMs.begin(), runMs.end());
            const std::size_t p95 = (dualIsoMs.size() * 95) / 100;
            std::printf("[diso-preview-pattern] bench %dx%d %s frames=%d dual_iso_ms median=%.3f p95=%.3f min=%.3f "
                        "llrawproc_ms median=%.3f p95=%.3f min=%.3f\n",
                        size[0], size[1], name, runs, dualIsoMs[dualIsoMs.size() / 2], dualIsoMs[p95], dualIsoMs[0],
                        runMs[runMs.size() / 2], runMs[p95], runMs[0]);
        }
    }
}
