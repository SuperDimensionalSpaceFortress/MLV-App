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

struct Resolved { int isoPattern; int source; int answer; int seen; int hint; int bright[4]; };

typedef void (*ReadLaw)(dualiso_full20bit_scratch_t * scratch, int again);

Resolved prepare(int cached, int hint, int bright, int dark, ReadLaw read = nullptr, int moves = 0)
{
    dualiso_full20bit_scratch_t scratch = {};
    scratch.phase_moves = moves;
    scratch.phase_hint = hint;
    scratch.phase_read = read;
    scratch.phase_answer = 3;  // both left over from another frame
    scratch.phase_seen = 15;
    std::vector<uint16_t> frame = texturedFrame(bright, dark);
    int isoPattern = cached, autoCorrection = -1, blackDelta = -1;
    double evCorrection = 1.0;
    dualiso_gpu_recon_state_t state = {};
    (void)diso_prepare_gpu_recon_state(rawInfo(), frame.data(), 0, 100, 1600, &isoPattern, &autoCorrection,
                                       &evCorrection, &blackDelta, 1, 0, 1, 0, 0, 1, &scratch, &state);
    dualiso_full20bit_timing_t timing;
    dualiso_debug_get_full20bit_timing(&timing);
    Resolved r = {isoPattern, timing.pattern_source, scratch.phase_answer, scratch.phase_seen, scratch.phase_hint, {0, 0, 0, 0}};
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

// The exact oracle for votes and sights together, in any order: a step is left when all of the newest 16 votes fit it, and every
// sight that counts. A sight counts while it is newer than the oldest of those votes, and always while there are fewer than 16. The
// answer needs 8 votes and one step that is left, and it names what every step says that fits the votes: a sight never picks.
TEST(DualIsoPhaseModel, ASightOnlyTakesTrustAway)
{
    uint32_t state = 54321u;
    const auto next = [&state](uint32_t range) { state = state * 1664525u + 1013904223u; return (state >> 16) % range; };
    int kept = 0, taken = 0, expired = 0;
    for (int round = 0; round < 20000; ++round)
    {
        const uint32_t step = next(4), offset = next(4), stride = 1 + next(3), wrongOneIn = next(2) ? 1000 : 12;
        dualiso_phase_model_t model = {}, votesOnly = {};
        struct Seen { uint64_t serial; uint32_t frame; int pattern; };
        std::vector<Seen> votes, sights;
        for (uint32_t k = 0, count = 6 + next(34); k < count; ++k)
        {
            const uint32_t n = stride * k;
            const bool sight = next(3) == 0;
            const Seen seen = {++model.last_serial, n,
                               sight && !next(wrongOneIn) ? static_cast<int>(next(4)) : lawPattern(offset, step, n)};
            (sight ? sights : votes).push_back(seen);
            if (sight) dualiso_phase_model_sight(&model, seen.serial, n, seen.pattern);
            else
            {
                dualiso_phase_model_vote(&model, kFull, seen.serial, n, seen.pattern, 0);
                dualiso_phase_model_vote(&votesOnly, kFull, seen.serial, n, seen.pattern, 0);
            }
        }
        const uint32_t asked = 200 + next(8);
        const int without = dualiso_phase_model_allowed(&votesOnly, kFull, asked);
        if (votes.size() > 16) votes.erase(votes.begin(), votes.end() - 16);
        const uint64_t since = votes.size() < 16 ? 0 : votes[0].serial;
        bool left = false, old = false;
        for (uint32_t s = 0; s < 4 && votes.size() >= 8; ++s)
            for (uint32_t o = 0; o < 4; ++o)
            {
                bool fits = true;
                for (const Seen & v : votes) fits = fits && lawPattern(o, s, v.frame) == v.pattern;
                for (const Seen & v : sights)
                {
                    const bool against = lawPattern(o, s, v.frame) != v.pattern;
                    old = old || (fits && against && v.serial < since);
                    fits = fits && (!against || v.serial < since);
                }
                left = left || fits;
            }
        ASSERT_EQ(left ? without : 0, dualiso_phase_model_allowed(&model, kFull, asked));
        if (without) (left ? kept : taken) += 1;
        if (without && left && old) ++expired;
    }
    ASSERT_TRUE(kept > 1000);
    ASSERT_TRUE(taken > 1000);
    ASSERT_TRUE(expired > 100);
}

// A frame that is to be drawn asks for more than the votes: the last frame that showed a pattern and the eight nearest measured
// frames on both sides must fit the law. The numbers start at 100 here, and the lowest entry bits are the votes at full resolution.
TEST(DualIsoPhaseModel, AskRefusesALawThatAMeasurementNextToTheFrameContradicts)
{
    dualiso_phase_model_t model = {};
    std::vector<uint16_t> measured(64, 0);
    uint64_t shown[4] = {0, 0, 0, 0};
    const auto law = [](uint32_t n) { return lawPattern(2, 3, n); };
    for (uint32_t n = 120; n < 136; ++n)
    {
        voteNow(&model, kFull, n, law(n));
        measured[n - 100] = static_cast<uint16_t>(1 << law(n));
        shown[law(n)] = n + 1;
    }
    const auto ask = [&](uint32_t n) {
        return dualiso_phase_model_ask(&model, kFull, n, shown, measured.data(), 100, measured.size());
    };
    for (const uint32_t n : {100u, 119u, 125u, 136u, 163u}) ASSERT_EQ(law(n) + 1, ask(n));
    for (const uint32_t n : {99u, 164u, 0u, 0xffffffffu}) ASSERT_EQ(0, ask(n));  // not a number of the clip
    ASSERT_EQ(0, dualiso_phase_model_ask(&model, kFull, 125, shown, nullptr, 100, 0));

    for (const int shift : {0, 4, 8, 12})  // a vote or a sight, at full resolution or reduced
    {
        measured[10] = static_cast<uint16_t>(1 << (((law(110) + 1) & 3) + shift));
        for (const uint32_t n : {100u, 109u, 110u, 111u, 119u, 126u, 127u}) ASSERT_EQ(0, ask(n));
        for (const uint32_t n : {128u, 136u, 163u}) ASSERT_EQ(law(n) + 1, ask(n));  // eight measured frames are nearer
        measured[10] = 0;
    }
    ASSERT_EQ(law(110) + 1, ask(110));
    // The same on the other side: the frames 128 to 135 are eight, 129 to 135 are seven.
    measured[45] = static_cast<uint16_t>(1 << ((law(145) + 1) & 3));
    for (const uint32_t n : {128u, 136u, 145u, 163u}) ASSERT_EQ(0, ask(n));
    for (const uint32_t n : {100u, 127u}) ASSERT_EQ(law(n) + 1, ask(n));
    measured[45] = 0;
    // Two patterns on one frame fit no law, also when one of them is the law's.
    measured[45] = static_cast<uint16_t>((1 << law(145)) | (15 << 8));
    ASSERT_EQ(0, ask(136));
    measured[45] = 0;

    for (int i = 0; i < 4; ++i)
    {
        const uint64_t before = shown[i];
        shown[i]--;  // the pattern was shown last on the frame before, where the law says another one
        ASSERT_EQ(0, ask(140));
        shown[i] = before;
    }
    ASSERT_EQ(law(140) + 1, ask(140));
}

// Even frames leave two steps open, 1 and 3; both give the same pattern on every even frame. What else is known about the clip has
// to fit one and the same of them. A brute force over all steps and offsets is the oracle.
TEST(DualIsoPhaseModel, OneStepHasToExplainAllThatWasMeasured)
{
    uint32_t state = 777u;
    const auto next = [&state](uint32_t range) { state = state * 1664525u + 1013904223u; return (state >> 16) % range; };
    int drawn = 0, split = 0;
    for (int round = 0; round < 20000; ++round)
    {
        const uint32_t offset = next(4);
        dualiso_phase_model_t model = {};
        std::vector<uint16_t> measured(64, 0);
        for (uint32_t n = 32; n < 64; n += 2)
        {
            voteNow(&model, kFull, n, lawPattern(offset, 1, n));
            measured[n] = static_cast<uint16_t>(1 << lawPattern(offset, 1, n));
        }
        uint64_t shown[4] = {0, 0, 0, 0};
        const uint32_t asked = 2 * next(16);
        std::vector<std::pair<uint32_t, int>> seen;
        for (uint32_t k = next(4); k > 0; --k)  // frames around the asked one, each from step 1 or 3, some from none
        {
            const uint32_t n = next(32);
            const int pattern = next(8) ? lawPattern(offset, next(2) ? 1 : 3, n) : static_cast<int>(next(4));
            seen.push_back({n, pattern});
            if (next(2)) shown[pattern] = n + 1;
            measured[n] = static_cast<uint16_t>(measured[n] | 1 << (pattern + 4 * next(4)));
        }
        bool one = false, each = true;
        std::vector<bool> explained(seen.size(), false);
        for (const uint32_t s : {1u, 3u})
        {
            bool all = true;
            for (size_t k = 0; k < seen.size(); ++k)
            {
                const bool fits = lawPattern(offset, s, seen[k].first) == seen[k].second;
                all = all && fits;
                explained[k] = explained[k] || fits;
            }
            one = one || all;
        }
        for (const bool e : explained) each = each && e;
        ASSERT_EQ(one ? lawPattern(offset, 1, asked) + 1 : 0,
                  dualiso_phase_model_ask(&model, kFull, asked, shown, measured.data(), 0, measured.size()));
        drawn += one;
        split += each && !one;
    }
    ASSERT_TRUE(drawn > 1000);
    ASSERT_TRUE(split > 500);
}

TEST(DualIsoPhaseModel, AVoteReportsWhetherTheVotesChanged)
{
    dualiso_phase_model_t model = {};
    ASSERT_EQ(1, dualiso_phase_model_vote(&model, kFull, 5, 7, 2, 0));
    ASSERT_EQ(0, dualiso_phase_model_vote(&model, kFull, 6, 7, 2, 1));  // measured again
    ASSERT_EQ(1, dualiso_phase_model_vote(&model, kFull, 3, 7, 2, 1));  // an older run of it
    ASSERT_EQ(0, dualiso_phase_model_vote(&model, kFull, 9, 8, 1, 1));  // it has left the votes before
    ASSERT_EQ(0, dualiso_phase_model_vote(&model, kFull, 9, 8, 4, 0));
    ASSERT_EQ(0, dualiso_phase_model_vote(nullptr, kFull, 9, 8, 1, 0));
}

TEST(DualIsoPhaseModel, OutOfRangeVotesAndNullModelsAreIgnored)
{
    dualiso_phase_model_t model = {};
    voteNow(&model, kFull, 1, -1);
    voteNow(&model, kFull, 1, 4);
    voteNow(&model, -1, 1, 0);
    voteNow(&model, 2, 1, 0);
    voteNow(nullptr, kFull, 1, 0);
    dualiso_phase_model_sight(&model, 1, 1, -1);
    dualiso_phase_model_sight(&model, 1, 1, 4);
    dualiso_phase_model_sight(nullptr, 1, 1, 0);
    ASSERT_EQ(0, model.count[kFull]);
    ASSERT_EQ(0, model.count[kReduced]);
    for (const auto & step : model.sights)
        for (const uint64_t serial : step) ASSERT_EQ(uint64_t(0), serial);
    ASSERT_EQ(0, dualiso_phase_model_predict(nullptr, kFull, 1));
    ASSERT_EQ(0, dualiso_phase_model_predict(&model, -1, 1));
    ASSERT_EQ(0, dualiso_phase_model_predict(&model, 2, 1));
}

TEST(DualIsoPhaseModel, ResolverUsesTheHintOnlyWhereItMeasuredNothing)
{
    // A frame that nobody can read (noise only): the hint draws the frame and the cached pattern stays the measured one; the
    // frame reports no pattern, and the hint is kept for a fallback.
    const Resolved predicted = prepare(-1, 3, 0, 0);
    ASSERT_EQ(-1, predicted.isoPattern);
    ASSERT_EQ(static_cast<int>(DUALISO_FULL20_PATTERN_SOURCE_CACHED_NEGATIVE_PREDICTED), predicted.source);
    ASSERT_EQ(0, predicted.answer);
    ASSERT_EQ(0, predicted.seen);
    ASSERT_EQ(3, predicted.hint);
    const int third[4] = {0, 0, 1, 1};
    for (int i = 0; i < 4; ++i) ASSERT_EQ(third[i], predicted.bright[i]);

    const Resolved kept = prepare(-2, 0, 12, 2);
    ASSERT_EQ(-2, kept.isoPattern);
    ASSERT_EQ(static_cast<int>(DUALISO_FULL20_PATTERN_SOURCE_CACHED_NEGATIVE), kept.source);
    ASSERT_EQ(0, kept.answer);
    ASSERT_EQ(0, kept.seen);

    // The same dim frame on a clip that moves: the full detector reads it (pattern 0) also without a hint or with the cached pattern
    // as the hint, and the cache is kept.
    for (const int hint : {0, 2})
    {
        const Resolved read = prepare(-2, hint, 12, 2, nullptr, 1);
        ASSERT_EQ(-2, read.isoPattern);
        ASSERT_EQ(static_cast<int>(DUALISO_FULL20_PATTERN_SOURCE_CACHED_NEGATIVE), read.source);
        ASSERT_EQ(0, read.answer);
        ASSERT_EQ(1, read.seen);
    }
    const uint64_t none[4] = {0, 0, 0, 0}, one[4] = {0, 9, 0, 0}, two[4] = {0, 9, 0, 1};
    ASSERT_EQ(0, dualiso_phase_clip_moves(none));
    ASSERT_EQ(0, dualiso_phase_clip_moves(one));
    ASSERT_EQ(1, dualiso_phase_clip_moves(two));

    // A dim frame that the cheap probe can not read and the full detector can (rows 0 and 1 bright): another hint than its
    // pattern leaves the cached one, the same hint draws it. Both report what the detector named.
    const Resolved against = prepare(-2, 3, 12, 2);
    ASSERT_EQ(-2, against.isoPattern);
    ASSERT_EQ(static_cast<int>(DUALISO_FULL20_PATTERN_SOURCE_CACHED_NEGATIVE), against.source);
    ASSERT_EQ(0, against.answer);
    ASSERT_EQ(1, against.seen);
    const Resolved agreed = prepare(-2, 1, 12, 2);
    ASSERT_EQ(-2, agreed.isoPattern);
    ASSERT_EQ(static_cast<int>(DUALISO_FULL20_PATTERN_SOURCE_CACHED_NEGATIVE_PREDICTED), agreed.source);
    ASSERT_EQ(0, agreed.answer);
    ASSERT_EQ(1, agreed.seen);
    const int first[4] = {1, 1, 0, 0};
    for (int i = 0; i < 4; ++i) ASSERT_EQ(first[i], agreed.bright[i]);

    // The law is asked when the frame needs it and again before it is drawn. When it has changed since, the cache is kept.
    const Resolved unchanged = prepare(-1, 0, 0, 0, [](dualiso_full20bit_scratch_t * s, int again) { if (!again) s->phase_hint = 3; });
    ASSERT_EQ(static_cast<int>(DUALISO_FULL20_PATTERN_SOURCE_CACHED_NEGATIVE_PREDICTED), unchanged.source);
    const Resolved changed = prepare(-1, 0, 0, 0, [](dualiso_full20bit_scratch_t * s, int again) { s->phase_hint = again ? 0 : 3; });
    ASSERT_EQ(-1, changed.isoPattern);
    ASSERT_EQ(static_cast<int>(DUALISO_FULL20_PATTERN_SOURCE_CACHED_NEGATIVE), changed.source);

    // A detector without memory has not looked at the frame: the cache is kept, also where its answer would be "can not decide".
    dualiso_debug_set_identify_storage_fails(1);
    const Resolved noMemory = prepare(-1, 3, 0, 0);
    dualiso_debug_set_identify_storage_fails(0);
    ASSERT_EQ(-1, noMemory.isoPattern);
    ASSERT_EQ(static_cast<int>(DUALISO_FULL20_PATTERN_SOURCE_CACHED_NEGATIVE), noMemory.source);

    // Only a frame that would be drawn with the hint comes to place 1 of the test hook.
    static int places[2];
    places[0] = places[1] = 0;
    dualiso_debug_set_phase_test_hook([](int place) { ++places[place]; });
    (void)prepare(-2, 3, 12, 2);  // the detector names another pattern
    ASSERT_EQ(1, places[0]);
    ASSERT_EQ(0, places[1]);
    (void)prepare(-1, 3, 0, 0);
    dualiso_debug_set_phase_test_hook(nullptr);
    ASSERT_EQ(1, places[1]);

    // Decided frame (rows 0 and 1 bright): the measurement wins over the hint, from a right and from a wrong cache.
    const Resolved confirmed = prepare(-1, 3, 150, 9);
    ASSERT_EQ(-1, confirmed.isoPattern);
    ASSERT_EQ(static_cast<int>(DUALISO_FULL20_PATTERN_SOURCE_CACHED_NEGATIVE), confirmed.source);
    ASSERT_EQ(0, confirmed.answer);
    ASSERT_EQ(1, confirmed.seen);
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

// Rows 0 and 1 bright, pattern 0 cached. The cheap probe's word keeps the cache in each case and is reported as seen, never as an
// answer that could vote, whether the full detector would agree (the textured frames) or refuse (the flat ones). The law is not asked.
TEST(DualIsoPhaseModel, TheCheapProbesWordForTheCachedPatternIsNoAnswer)
{
    const auto flat = [](int bright, int dark) {
        std::vector<uint16_t> frame(128 * 128);
        for (int y = 0; y < 128; ++y)
            std::fill_n(frame.begin() + y * 128, 128, static_cast<uint16_t>(1024 + ((y & 3) < 2 ? bright : dark)));
        return frame;
    };
    for (std::vector<uint16_t> frame : {texturedFrame(150, 9), texturedFrame(600, 40), flat(32, 16), flat(400, 20)})
    {
        dualiso_full20bit_scratch_t scratch = {};
        scratch.phase_answer = 3;  // left over from another frame
        scratch.phase_read = [](dualiso_full20bit_scratch_t * s, int) { s->phase_hint = 4; };
        int isoPattern = -1, autoCorrection = -1, blackDelta = -1;
        double evCorrection = 1.0;
        dualiso_gpu_recon_state_t state = {};
        (void)diso_prepare_gpu_recon_state(rawInfo(), frame.data(), 0, 100, 1600, &isoPattern, &autoCorrection,
                                           &evCorrection, &blackDelta, 1, 0, 1, 0, 0, 1, &scratch, &state);
        dualiso_full20bit_timing_t timing;
        dualiso_debug_get_full20bit_timing(&timing);
        ASSERT_EQ(1, timing.phase_implied_pattern);
        ASSERT_EQ(static_cast<int>(DUALISO_FULL20_PATTERN_SOURCE_CACHED_NEGATIVE), timing.pattern_source);
        ASSERT_EQ(0, scratch.phase_answer);
        ASSERT_EQ(1, scratch.phase_seen);
        ASSERT_EQ(0, scratch.phase_hint);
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
