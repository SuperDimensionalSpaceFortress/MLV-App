// DUALISO-DIM-STRETCH-FROZEN-ROW-PHASE-1: the row-pattern law itself (dualiso_phase_model_t) and the resolver's hint and
// answer fields. The behaviour of a clip is in test_dual_iso_phase_law.cpp.
#include "../common/minitest.h"

#include "../../src/mlv/llrawproc/dualiso.h"

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <algorithm>
#include <cstddef>
#include <set>
#include <tuple>
#include <utility>
#include <vector>

namespace {

constexpr int kFull = DUALISO_PHASE_SOURCE_FULL;
constexpr int kReduced = DUALISO_PHASE_SOURCE_REDUCED;

// The vote of a run that starts and ends now.
void voteNow(dualiso_phase_model_t * model, int source, uint32_t frame, int pattern)
{
    dualiso_phase_model_vote(model, source, model ? ++model->last_serial : 1, frame, pattern, 0);
}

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
            ASSERT_EQ(0, dualiso_phase_model_predict(&model, kFull, 7));
            for (uint32_t n = 0; n < 16; ++n) voteNow(&model, kFull, n, lawPattern(offset, step, n));
            for (const uint32_t n : {0u, 1u, 2u, 3u, 943u, 0x7fffffffu, 0x80000001u, 0xffffffffu})
                ASSERT_EQ(lawPattern(offset, step, n) + 1, dualiso_phase_model_predict(&model, kFull, n));
        }
}

TEST(DualIsoPhaseModel, EightAgreeingVotesAreNeededAndOneContradictionEndsTheTrust)
{
    dualiso_phase_model_t model = {};
    for (uint32_t n = 0; n < 7; ++n) voteNow(&model, kFull, n, lawPattern(1, 3, n));
    ASSERT_EQ(0, dualiso_phase_model_predict(&model, kFull, 7));
    voteNow(&model, kFull, 7, lawPattern(1, 3, 7));
    ASSERT_EQ(lawPattern(1, 3, 8) + 1, dualiso_phase_model_predict(&model, kFull, 8));
    for (uint32_t n = 8; n < 100; ++n) voteNow(&model, kFull, n, lawPattern(1, 3, n));
    ASSERT_EQ(DUALISO_PHASE_VOTES_KEPT, model.count[kFull]);

    voteNow(&model, kFull, 100, lawPattern(2, 3, 100));  // one wrong vote
    for (uint32_t n = 101; n < 101 + DUALISO_PHASE_VOTES; ++n)
    {
        ASSERT_EQ(0, dualiso_phase_model_predict(&model, kFull, n));
        voteNow(&model, kFull, n, lawPattern(1, 3, n));
    }
    ASSERT_EQ(lawPattern(1, 3, 200) + 1, dualiso_phase_model_predict(&model, kFull, 200));  // it has left the set
}

TEST(DualIsoPhaseModel, EvenFramesAloneLeaveTheOddFramesOpen)
{
    dualiso_phase_model_t model = {};
    for (uint32_t n = 0; n < 40; n += 2) voteNow(&model, kFull, n, lawPattern(2, 3, n));
    ASSERT_EQ(0, dualiso_phase_model_predict(&model, kFull, 41));
    ASSERT_EQ(lawPattern(2, 3, 42) + 1, dualiso_phase_model_predict(&model, kFull, 42));
}

TEST(DualIsoPhaseModel, ARepeatedPairAddsNothing)
{
    dualiso_phase_model_t model = {};
    for (int again = 0; again < 50; ++again)
        for (uint32_t n = 0; n < 7; ++n) voteNow(&model, kFull, n, lawPattern(2, 3, n));
    ASSERT_EQ(7, model.count[kFull]);
    ASSERT_EQ(0, dualiso_phase_model_predict(&model, kFull, 9));
    // The same frame with another pattern is another pair, and it contradicts.
    for (uint32_t n = 7; n < 10; ++n) voteNow(&model, kFull, n, lawPattern(2, 3, n));
    ASSERT_NE(0, dualiso_phase_model_predict(&model, kFull, 10));
    voteNow(&model, kFull, 9, lawPattern(3, 3, 9));
    ASSERT_EQ(0, dualiso_phase_model_predict(&model, kFull, 10));
}

// Measuring a pair again is no new evidence, so it does not make a contradiction older.
TEST(DualIsoPhaseModel, RedAReplayOfPairsInTheSetDoesNotOutlastAContradiction)
{
    // A reduced frame contradicts eight full votes, then the same eight full pairs are measured again.
    dualiso_phase_model_t model = {};
    for (uint32_t n = 0; n < 8; ++n) voteNow(&model, kFull, n, lawPattern(2, 3, n));
    ASSERT_EQ(lawPattern(2, 3, 20) + 1, dualiso_phase_model_predict(&model, kFull, 20));
    voteNow(&model, kReduced, 16, lawPattern(3, 3, 16));
    ASSERT_EQ(0, dualiso_phase_model_predict(&model, kFull, 20));
    for (uint32_t n = 0; n < 8; ++n) voteNow(&model, kFull, n, lawPattern(2, 3, n));
    ASSERT_EQ(0, dualiso_phase_model_predict(&model, kFull, 20));

    // The same inside one source: after a replay of frames 1..15, sixteen new pairs are needed and not one.
    dualiso_phase_model_t one = {};
    for (uint32_t n = 0; n < 16; ++n) voteNow(&one, kFull, n, lawPattern(2, 3, n));
    voteNow(&one, kFull, 17, lawPattern(3, 3, 17));
    for (uint32_t n = 1; n < 16; ++n) voteNow(&one, kFull, n, lawPattern(2, 3, n));
    for (uint32_t n = 18; n < 34; ++n)
    {
        ASSERT_EQ(0, dualiso_phase_model_predict(&one, kFull, 40));
        voteNow(&one, kFull, n, lawPattern(2, 3, n));
    }
    ASSERT_EQ(lawPattern(2, 3, 40) + 1, dualiso_phase_model_predict(&one, kFull, 40));
}

// A vote is as old as the start of its run. Reduced frame 8 starts before the full frames 9..24 and ends after them.
TEST(DualIsoPhaseModel, RedAVoteThatArrivesLateKeepsItsAge)
{
    dualiso_phase_model_t model = {};
    for (uint32_t n = 0; n < 8; ++n) voteNow(&model, kFull, n, lawPattern(2, 3, n));
    const uint64_t early = ++model.last_serial;
    for (uint32_t n = 9; n < 25; ++n) voteNow(&model, kFull, n, lawPattern(2, 3, n));
    dualiso_phase_model_vote(&model, kReduced, early, 8, 3, 0);
    ASSERT_NE(lawPattern(2, 3, 8), 3);
    ASSERT_EQ(lawPattern(2, 3, 26) + 1, dualiso_phase_model_predict(&model, kFull, 26));
    dualiso_phase_model_vote(&model, kFull, early, 8, 3, 0);  // older than the sixteen votes of its own source too
    ASSERT_EQ(lawPattern(2, 3, 26) + 1, dualiso_phase_model_predict(&model, kFull, 26));
}

// Two runs measure the same pair at once. The pair is as old as the run that started first, whichever ends first.
TEST(DualIsoPhaseModel, RedAPairMeasuredByTwoRunsKeepsTheOlderStart)
{
    struct Run { uint64_t serial; int source; uint32_t frame; int pattern; };
    std::vector<Run> runs = {{1, kFull, 0, 0}, {2, kReduced, 8, 1}};
    for (uint32_t n = 1; n < 8; ++n) runs.push_back({n + 2, kFull, n, static_cast<int>(n & 3u)});
    runs.push_back({10, kFull, 0, 0});
    for (const bool olderEndsLast : {false, true})
    {
        if (olderEndsLast) std::swap(runs.front(), runs.back());
        dualiso_phase_model_t model = {};
        for (const Run & r : runs) dualiso_phase_model_vote(&model, r.source, r.serial, r.frame, r.pattern, 0);
        ASSERT_EQ(8, model.count[kFull]);
        // The reduced frame contradicts the law and started after its oldest vote.
        ASSERT_EQ(0, dualiso_phase_model_predict(&model, kFull, 11));
    }
}

// The same runs, started in one order and ended in any other, leave the same votes and so the same answers, also when several
// of them measure one pair. Up to 48 runs are open at a time; the caller remembers which pairs have voted.
TEST(DualIsoPhaseModel, TheOrderInWhichRunsEndDoesNotMatter)
{
    struct Run { uint64_t serial; int source; uint32_t frame; int pattern; };
    struct Voter
    {
        dualiso_phase_model_t model = {};
        std::set<std::tuple<int, uint32_t, int>> voted;
        void end(const Run & r)
        {
            const bool known = !voted.insert(std::make_tuple(r.source, r.frame, r.pattern)).second;
            dualiso_phase_model_vote(&model, r.source, r.serial, r.frame, r.pattern, known);
        }
    };
    uint32_t state = 98765u;
    const auto next = [&state](uint32_t range) { state = state * 1664525u + 1013904223u; return (state >> 16) % range; };
    int answered = 0, refused = 0;
    for (int round = 0; round < 5000; ++round)
    {
        std::vector<Run> runs;
        const uint32_t count = 1 + next(200), open = 1 + next(48), wrongOneIn = next(2) ? 1000 : 20;
        const uint32_t repeatOneIn = next(2) ? 3 : 1000, back = 1 + next(60);
        for (uint32_t k = 0; k < count; ++k)
        {
            Run r = {k + 1, next(4) ? kFull : kReduced, k, next(wrongOneIn) ? lawPattern(2, 3, k) : 0};
            if (k && !next(repeatOneIn))  // a frame some runs back is measured again, by either route
            {
                const Run & earlier = runs[k - 1 - next(std::min(k, back))];
                r.frame = earlier.frame;
                r.pattern = earlier.pattern;
            }
            runs.push_back(r);
        }
        Voter inOrder, anyOrder;
        for (const Run & r : runs) inOrder.end(r);
        std::vector<Run> running;
        for (size_t k = 0; k < runs.size() || !running.empty();)
        {
            if (k < runs.size() && running.size() < open) { running.push_back(runs[k++]); continue; }
            const size_t ending = next(static_cast<uint32_t>(running.size()));
            anyOrder.end(running[ending]);
            running.erase(running.begin() + static_cast<std::ptrdiff_t>(ending));
        }
        for (const int source : {kFull, kReduced})
            for (uint32_t n = 300; n < 304; ++n)
            {
                const int answer = dualiso_phase_model_predict(&inOrder.model, source, n);
                ASSERT_EQ(answer, dualiso_phase_model_predict(&anyOrder.model, source, n));
                (answer ? answered : refused) += 1;
            }
    }
    ASSERT_TRUE(answered > 1000);
    ASSERT_TRUE(refused > 1000);
}

TEST(DualIsoPhaseModel, TheOtherSourceTakesTrustAwayAndNeverGivesAny)
{
    dualiso_phase_model_t model = {};
    for (uint32_t n = 0; n < 16; ++n) voteNow(&model, kReduced, n, lawPattern(2, 3, n));
    ASSERT_EQ(0, dualiso_phase_model_predict(&model, kFull, 16));
    ASSERT_EQ(lawPattern(2, 3, 16) + 1, dualiso_phase_model_predict(&model, kReduced, 16));
    voteNow(&model, kFull, 16, lawPattern(3, 3, 16));
    ASSERT_EQ(0, dualiso_phase_model_predict(&model, kReduced, 17));
    // A contradiction older than every vote of the set no longer counts: the clip was measured since.
    for (uint32_t n = 17; n < 33; ++n) voteNow(&model, kReduced, n, lawPattern(2, 3, n));
    ASSERT_EQ(lawPattern(2, 3, 33) + 1, dualiso_phase_model_predict(&model, kReduced, 33));

    // It settles no open question either: even frames leave steps 1 and 3, an odd vote of the other source does not choose.
    dualiso_phase_model_t open = {};
    for (uint32_t n = 0; n < 32; n += 2) voteNow(&open, kFull, n, lawPattern(2, 3, n));
    voteNow(&open, kReduced, 33, lawPattern(2, 3, 33));
    ASSERT_EQ(0, dualiso_phase_model_predict(&open, kFull, 35));
}

// The exact oracle: a pair counts once, at its first measurement, also when it is measured again after it has left the newest
// 16 pairs. Those 16 decide; every step tried on all.
// Random votes of one source in random order, with repeats, contradictions and frame numbers near the wrap.
TEST(DualIsoPhaseModel, TheAnswerIsAFunctionOfTheSetAndNotOfItsOrder)
{
    uint32_t state = 12345u;
    const auto next = [&state](uint32_t range) { state = state * 1664525u + 1013904223u; return (state >> 16) % range; };
    int trusted = 0, refused = 0, open = 0;
    for (int round = 0; round < 20000; ++round)
    {
        const uint32_t step = next(4), offset = next(4), base = next(2) ? next(100) : 0xfffffff0u;
        const uint32_t stride = 1 + next(3), wrongOneIn = next(3) ? 1000 : 12;
        std::vector<std::pair<uint32_t, int>> votes;
        const int count = 1 + static_cast<int>(next(40));
        for (int k = 0; k < count; ++k)
        {
            const uint32_t n = base + stride * next(24);
            votes.push_back({n, next(wrongOneIn) ? lawPattern(offset, step, n) : static_cast<int>(next(4))});
        }

        dualiso_phase_model_t model = {};
        std::vector<std::pair<uint32_t, int>> set;
        for (const auto & v : votes)
        {
            voteNow(&model, kFull, v.first, v.second);
            if (std::find(set.begin(), set.end(), v) == set.end()) set.push_back(v);
        }
        if (set.size() > 16) set.erase(set.begin(), set.end() - 16);  // at most 40 pairs: the model still keeps them all
        const uint32_t asked = base + next(60);
        int allowed = 0;
        if (set.size() >= 8)
            for (uint32_t s = 0; s < 4; ++s)
                for (uint32_t o = 0; o < 4; ++o)
                {
                    bool fits = true;
                    for (const auto & v : set) fits = fits && lawPattern(o, s, v.first) == v.second;
                    if (fits) allowed |= 1 << lawPattern(o, s, asked);
                }
        const int expected = allowed == 1 ? 1 : allowed == 2 ? 2 : allowed == 4 ? 3 : allowed == 8 ? 4 : 0;
        ASSERT_EQ(allowed, dualiso_phase_model_allowed(&model, kFull, asked));
        ASSERT_EQ(expected, dualiso_phase_model_predict(&model, kFull, asked));
        if (expected) ++trusted; else ++refused;
        if (allowed && !expected) ++open;

        for (int order = 0; order < 3; ++order)
        {
            for (size_t k = set.size(); k > 1; --k) std::swap(set[k - 1], set[next(static_cast<uint32_t>(k))]);
            dualiso_phase_model_t again = {};
            for (const auto & v : set) voteNow(&again, kFull, v.first, v.second);
            ASSERT_EQ(expected, dualiso_phase_model_predict(&again, kFull, asked));
        }
    }
    ASSERT_TRUE(trusted > 1000);
    ASSERT_TRUE(refused > 1000);
    ASSERT_TRUE(open > 100);
}

// While a law fits the votes, a measured pattern is in doubt exactly when, as one more vote, it would change what they say on any
// frame. So a frame that is not put to the full detector takes no contradiction with it, alone or together with others. Votes that
// fit no step put every pattern in doubt, for the time when the one that does not fit has left. At most 15 votes here: none leaves.
TEST(DualIsoPhaseModel, APatternIsInDoubtExactlyWhenItsVoteWouldChangeTheLaw)
{
    uint32_t state = 54321u;
    const auto next = [&state](uint32_t range) { state = state * 1664525u + 1013904223u; return (state >> 16) % range; };
    int implied = 0, contradicts = 0, decides = 0, tooFew = 0, noStep = 0;
    for (int round = 0; round < 20000; ++round)
    {
        const uint32_t step = next(4), offset = next(4), stride = 1 + next(4), wrongOneIn = next(3) ? 1000 : 30;
        dualiso_phase_model_t model = {};
        for (uint32_t k = 6 + next(10); k > 0; --k)
        {
            const uint32_t n = stride * next(24);
            voteNow(&model, kFull, n, next(wrongOneIn) ? lawPattern(offset, step, n) : static_cast<int>(next(4)));
        }
        const uint32_t asked = 200 + next(8);
        const int pattern = static_cast<int>(next(4));
        const bool doubt = (dualiso_phase_model_doubt(&model, kFull, asked) >> pattern) & 1;
        if (!dualiso_phase_model_allowed(&model, kFull, asked))
        {
            const bool enough = model.count[kFull] >= DUALISO_PHASE_VOTES_TRUSTED;
            ASSERT_EQ(enough, doubt);
            (enough ? noStep : tooFew) += 1;
            continue;
        }

        dualiso_phase_model_t after = model;
        voteNow(&after, kFull, asked, pattern);
        bool changes = false;
        for (uint32_t n = 0; n < 4; ++n)
            changes = changes || dualiso_phase_model_allowed(&model, kFull, n) != dualiso_phase_model_allowed(&after, kFull, n);
        ASSERT_EQ(changes, doubt);
        (!changes ? implied : dualiso_phase_model_allowed(&after, kFull, asked) ? decides : contradicts) += 1;

        // A veto of the other source changes nothing about it: the veto can end.
        const int before = dualiso_phase_model_doubt(&model, kFull, asked);
        voteNow(&model, kReduced, 300, lawPattern(offset + 1, step, 300));
        ASSERT_EQ(before, dualiso_phase_model_doubt(&model, kFull, asked));
    }
    ASSERT_TRUE(implied > 1000);
    ASSERT_TRUE(contradicts > 1000);
    ASSERT_TRUE(decides > 100);
    ASSERT_TRUE(tooFew > 1000);
    ASSERT_TRUE(noStep > 1000);
}

TEST(DualIsoPhaseModel, OutOfRangeVotesAndNullModelsAreIgnored)
{
    dualiso_phase_model_t model = {};
    voteNow(&model, kFull, 1, -1);
    voteNow(&model, kFull, 1, 4);
    voteNow(&model, -1, 1, 0);
    voteNow(&model, 2, 1, 0);
    voteNow(nullptr, kFull, 1, 0);
    ASSERT_EQ(0, model.count[kFull]);
    ASSERT_EQ(0, model.count[kReduced]);
    ASSERT_EQ(0, dualiso_phase_model_predict(nullptr, kFull, 1));
    ASSERT_EQ(0, dualiso_phase_model_predict(&model, -1, 1));
    ASSERT_EQ(0, dualiso_phase_model_predict(&model, 2, 1));
}

TEST(DualIsoPhaseModel, ResolverUsesTheHintOnlyWhereItMeasuredNothing)
{
    // Undecided frame: the hint draws the frame and the cached pattern stays the measured one; the frame reports no
    // answer, and the hint is kept for a fallback.
    const Resolved predicted = prepare(-1, 3, 12, 2);
    ASSERT_EQ(-1, predicted.isoPattern);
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

    // A fresh detection does not read the hint and is a measurement; an explicit pattern neither reads it nor answers.
    const Resolved fresh = prepare(0, 3, 150, 9);
    ASSERT_EQ(-1, fresh.isoPattern);
    ASSERT_EQ(1, fresh.answer);
    const Resolved explicitPattern = prepare(4, 3, 12, 2);
    ASSERT_EQ(4, explicitPattern.isoPattern);
    ASSERT_EQ(0, explicitPattern.answer);
}

// Rows 0 and 1 bright, pattern 0 cached. The cheap probe's word keeps the cache in each case; it is proven only when the pattern
// would contradict a law of the clip and the full detector agrees. The flat frames are the ones it refuses.
TEST(DualIsoPhaseModel, OnlyTheFullDetectorProvesAPatternThatIsCachedAlready)
{
    const auto flat = [](int bright, int dark) {
        std::vector<uint16_t> frame(128 * 128);
        for (int y = 0; y < 128; ++y)
            std::fill_n(frame.begin() + y * 128, 128, static_cast<uint16_t>(1024 + ((y & 3) < 2 ? bright : dark)));
        return frame;
    };
    const struct { std::vector<uint16_t> frame; bool detectorAgrees; } inputs[] = {
        {texturedFrame(150, 9), true}, {texturedFrame(600, 40), true}, {flat(32, 16), false}, {flat(400, 20), false}};
    for (const auto & input : inputs)
        for (const int doubt : {0, 1, 14, 15})
        {
            dualiso_full20bit_scratch_t scratch = {};
            scratch.phase_doubt = doubt;
            scratch.phase_unproven = 1;  // left over from another frame
            std::vector<uint16_t> frame = input.frame;
            int isoPattern = -1, autoCorrection = -1, blackDelta = -1;
            double evCorrection = 1.0;
            dualiso_gpu_recon_state_t state = {};
            (void)diso_prepare_gpu_recon_state(rawInfo(), frame.data(), 0, 100, 1600, &isoPattern, &autoCorrection,
                                               &evCorrection, &blackDelta, 1, 0, 1, 0, 0, 1, &scratch, &state);
            dualiso_full20bit_timing_t timing;
            dualiso_debug_get_full20bit_timing(&timing);
            ASSERT_EQ(1, timing.phase_implied_pattern);
            ASSERT_EQ(static_cast<int>(DUALISO_FULL20_PATTERN_SOURCE_CACHED_NEGATIVE), timing.pattern_source);
            ASSERT_EQ(1, scratch.phase_answer);
            ASSERT_EQ(((doubt & 1) && input.detectorAgrees) ? 0 : 1, scratch.phase_unproven);
            free_dualiso_full20bit_scratch(&scratch);
        }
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
        checksum += dualiso_phase_model_predict(&model, kFull, n);
        checksum += dualiso_phase_model_predict(&model, kReduced, n);
        const int source = n % 2 ? kFull : kReduced;
        voteNow(&model, source, n / 2, lawPattern(2, 3, n / 2));
    }
    const std::chrono::duration<double, std::nano> took = std::chrono::steady_clock::now() - start;
    std::printf("[phase-model] %.1f ns per frame (checksum %lld)\n", took.count() / frames,
                static_cast<long long>(checksum));
    ASSERT_EQ(lawPattern(2, 3, frames) + 1, dualiso_phase_model_predict(&model, kFull, frames));
}
