// DUALISO-DIM-STRETCH-FROZEN-ROW-PHASE-1: the row-pattern law itself (dualiso_phase_model_t) and the resolver's hint and
// answer fields. The behaviour of a clip is in test_dual_iso_phase_law.cpp.
#include "../common/minitest.h"

#include "../../src/mlv/llrawproc/dualiso.h"

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <vector>

namespace {

int lawPattern(uint32_t offset, uint32_t step, uint32_t n) { return static_cast<int>((offset + step * n) & 3u); }

struct raw_info rawInfo()
{
    struct raw_info raw = {};
    raw.width = 128;
    raw.height = 128;
    raw.pitch = 256;
    raw.frame_size = raw.pitch * raw.height;
    raw.bits_per_pixel = 14;
    raw.black_level = 1024;
    raw.white_level = 15000;
    raw.active_area.x2 = raw.width;
    raw.active_area.y2 = raw.height;
    raw.cfa_pattern = 0x02010100;
    return raw;
}

// Rows 0 and 1 bright (pattern index 0), `bright` and `dark` over black under a textured scene: the full detector needs
// a spread of levels.
std::vector<uint16_t> texturedFrame(int bright, int dark)
{
    std::vector<uint16_t> frame(128 * 128);
    for (int y = 0; y < 128; ++y)
        for (int x = 0; x < 128; ++x)
        {
            double scene = 0.1 + 1.8 * static_cast<double>((x / 8 + y / 8) % 16) / 15.0;
            if (((x * 7 + y * 13) % 97) == 0) scene *= 12.0;
            frame[static_cast<size_t>(y) * 128 + x] = static_cast<uint16_t>(
                1024 + static_cast<int>(((y & 3) < 2 ? bright : dark) * scene) + ((x * 3 + y * 5) & 7) - 4);
        }
    return frame;
}

struct Resolved { int isoPattern; int source; int answer; int hint; int bright[4]; };

Resolved prepare(int cached, int hint, int bright, int dark)
{
    dualiso_full20bit_scratch_t scratch = {};
    scratch.phase_hint = hint;
    scratch.phase_answer = 3;  // left over from another frame
    std::vector<uint16_t> frame = texturedFrame(bright, dark);
    int isoPattern = cached, autoCorrection = -1, blackDelta = -1;
    double evCorrection = 1.0;
    dualiso_gpu_recon_state_t state = {};
    (void)diso_prepare_gpu_recon_state(rawInfo(), frame.data(), 0, 100, 1600, &isoPattern, &autoCorrection,
                                       &evCorrection, &blackDelta, 1, 0, 1, 0, 0, 1, &scratch, &state);
    dualiso_full20bit_timing_t timing;
    dualiso_debug_get_full20bit_timing(&timing);
    Resolved r = {isoPattern, timing.pattern_source, scratch.phase_answer, scratch.phase_hint, {0, 0, 0, 0}};
    for (int i = 0; i < 4; ++i) r.bright[i] = state.is_bright[i];
    free_dualiso_full20bit_scratch(&scratch);
    return r;
}

} // namespace

TEST(DualIsoPhaseModel, EveryLawIsLearnedAndPredictedAtAnyFrameNumber)
{
    for (uint32_t step = 0; step < 4; ++step)
        for (uint32_t offset = 0; offset < 4; ++offset)
        {
            dualiso_phase_model_t model = {};
            ASSERT_EQ(0, dualiso_phase_model_predict(&model, 7));
            for (uint32_t n = 0; n < 16; ++n) dualiso_phase_model_vote(&model, n, lawPattern(offset, step, n));
            ASSERT_EQ(16, static_cast<int>(model.run[step]));
            for (const uint32_t n : {0u, 1u, 2u, 3u, 943u, 0x7fffffffu, 0x80000001u, 0xffffffffu})
                ASSERT_EQ(lawPattern(offset, step, n) + 1, dualiso_phase_model_predict(&model, n));
        }
}

TEST(DualIsoPhaseModel, EightAgreeingVotesAreNeededAndTheRunStopsAtSixteen)
{
    dualiso_phase_model_t model = {};
    for (uint32_t n = 0; n < 7; ++n) dualiso_phase_model_vote(&model, n, lawPattern(1, 3, n));
    ASSERT_EQ(0, dualiso_phase_model_predict(&model, 7));
    dualiso_phase_model_vote(&model, 7, lawPattern(1, 3, 7));
    ASSERT_EQ(lawPattern(1, 3, 8) + 1, dualiso_phase_model_predict(&model, 8));
    for (uint32_t n = 8; n < 100; ++n) dualiso_phase_model_vote(&model, n, lawPattern(1, 3, n));
    ASSERT_EQ(16, static_cast<int>(model.run[3]));

    dualiso_phase_model_vote(&model, 100, lawPattern(2, 3, 100));  // one wrong vote
    ASSERT_EQ(8, static_cast<int>(model.run[3]));
    ASSERT_EQ(lawPattern(1, 3, 101) + 1, dualiso_phase_model_predict(&model, 101));
    dualiso_phase_model_vote(&model, 101, lawPattern(2, 3, 101));  // a second one: not trusted any more
    ASSERT_EQ(0, dualiso_phase_model_predict(&model, 102));
}

TEST(DualIsoPhaseModel, EvenFramesAloneLeaveTheOddFramesOpen)
{
    dualiso_phase_model_t model = {};
    for (uint32_t n = 0; n < 40; n += 2) dualiso_phase_model_vote(&model, n, lawPattern(2, 3, n));
    ASSERT_EQ(static_cast<int>(model.run[1]), static_cast<int>(model.run[3]));
    ASSERT_EQ(0, dualiso_phase_model_predict(&model, 41));
    ASSERT_EQ(lawPattern(2, 3, 42) + 1, dualiso_phase_model_predict(&model, 42));
}

TEST(DualIsoPhaseModel, OutOfRangeVotesAndNullModelsAreIgnored)
{
    dualiso_phase_model_t model = {};
    dualiso_phase_model_vote(&model, 1, -1);
    dualiso_phase_model_vote(&model, 1, 4);
    dualiso_phase_model_vote(nullptr, 1, 0);
    for (int s = 0; s < 4; ++s) ASSERT_EQ(0, static_cast<int>(model.run[s]));
    ASSERT_EQ(0, dualiso_phase_model_predict(nullptr, 1));
}

TEST(DualIsoPhaseModel, ResolverUsesTheHintOnlyWhereItMeasuredNothing)
{
    // Undecided frame: the hint replaces the cache; the frame reports no answer, and the hint is kept for a fallback.
    const Resolved predicted = prepare(-1, 3, 12, 2);
    ASSERT_EQ(-3, predicted.isoPattern);
    ASSERT_EQ(static_cast<int>(DUALISO_FULL20_PATTERN_SOURCE_CACHED_NEGATIVE_PREDICTED), predicted.source);
    ASSERT_EQ(0, predicted.answer);
    ASSERT_EQ(3, predicted.hint);
    const int third[4] = {0, 0, 1, 1};
    for (int i = 0; i < 4; ++i) ASSERT_EQ(third[i], predicted.bright[i]);

    const Resolved kept = prepare(-2, 0, 12, 2);
    ASSERT_EQ(-2, kept.isoPattern);
    ASSERT_EQ(static_cast<int>(DUALISO_FULL20_PATTERN_SOURCE_CACHED_NEGATIVE), kept.source);
    ASSERT_EQ(0, kept.answer);

    // Decided frame (rows 0 and 1 bright): the measurement wins over the hint, from a right and from a wrong cache.
    const Resolved confirmed = prepare(-1, 3, 150, 9);
    ASSERT_EQ(-1, confirmed.isoPattern);
    ASSERT_EQ(static_cast<int>(DUALISO_FULL20_PATTERN_SOURCE_CACHED_NEGATIVE), confirmed.source);
    ASSERT_EQ(1, confirmed.answer);
    const Resolved redetected = prepare(-4, 3, 150, 9);
    ASSERT_EQ(-1, redetected.isoPattern);
    ASSERT_EQ(static_cast<int>(DUALISO_FULL20_PATTERN_SOURCE_CACHED_NEGATIVE_REDETECTED), redetected.source);
    ASSERT_EQ(1, redetected.answer);

    // The other branches neither read the hint nor answer.
    const Resolved fresh = prepare(0, 3, 150, 9);
    ASSERT_EQ(-1, fresh.isoPattern);
    ASSERT_EQ(0, fresh.answer);
    const Resolved explicitPattern = prepare(4, 3, 12, 2);
    ASSERT_EQ(4, explicitPattern.isoPattern);
    ASSERT_EQ(0, explicitPattern.answer);
}

// Prints the cost of one frame's model work (two predictions and one vote). No bound is asserted: a wall clock proves
// nothing on a shared runner.
TEST(DualIsoPhaseModel, ReportsTheCostPerFrame)
{
    dualiso_phase_model_t model = {};
    const uint32_t frames = 2000000;
    int64_t checksum = 0;
    const auto start = std::chrono::steady_clock::now();
    for (uint32_t n = 0; n < frames; ++n)
    {
        checksum += dualiso_phase_model_predict(&model, n);
        checksum += dualiso_phase_model_predict(&model, n + 1);
        dualiso_phase_model_vote(&model, n, lawPattern(2, 3, n));
    }
    const std::chrono::duration<double, std::nano> took = std::chrono::steady_clock::now() - start;
    std::printf("[phase-model] %.1f ns per frame (checksum %lld)\n", took.count() / frames,
                static_cast<long long>(checksum));
    ASSERT_EQ(lawPattern(2, 3, frames) + 1, dualiso_phase_model_predict(&model, frames));
}
