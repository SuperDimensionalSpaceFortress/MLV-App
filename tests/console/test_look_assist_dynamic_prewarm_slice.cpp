// CPU-S1-FS-PLAY-FREEZE-940MS-1: the Dynamic Look Assist GPU-config prewarm must not stall the GUI thread while playing.
// On M16-1243 the one-shot prewarm in the sampler completion lambda cost ~900 ms on the GUI thread mid-play (a ~940 ms present
// interval in every leg). dynamic_prewarm::Slicer walks the same frames in budgeted slices while playing and in one pass when
// not. Driven here with a fake clock where every build costs 4 ms. Qt-free on purpose: the same file compiles standalone against
// a stub with the pre-card single-pass semantics (the RED in the card's run dir).
#include "../common/minitest.h"

#include "DynamicGpuConfigPrewarmSlicer.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <vector>

using dynamic_prewarm::PassStats;
using dynamic_prewarm::Site;
using dynamic_prewarm::Slicer;
using dynamic_prewarm::StepResult;
using dynamic_prewarm::Tuple;

namespace
{

constexpr double kBuildCostMs = 4.0;
constexpr double kBudgetMs = 6.0;
constexpr int kTotalFrames = 600;
constexpr size_t kMaxTuples = 256 - 8; // kDynamicGpuConfigCacheCapacity - 8

// Two frames per tuple, plus a repeat of earlier tuples late in the clip: 250 distinct tuples over 600 frames (> the cap of 248).
Tuple tupleForFrame( int frame )
{
    const int step = ( frame < 500 ) ? frame / 2 : ( frame - 500 );
    Tuple t;
    t.exposure = step - 100;
    t.temperature = 5000 + step * 10;
    t.tint = ( step % 7 ) - 3;
    return t;
}

Tuple tupleForFrameAlt( int frame )
{
    Tuple t = tupleForFrame( frame );
    t.exposure += 1000;
    return t;
}

struct FakeEnv
{
    double nowMs = 0.0;
    std::vector<Tuple> built;

    Slicer::Clock clock()
    {
        return [this]() { return nowMs; };
    }
    Slicer::Build build()
    {
        return [this]( const Tuple &t ) {
            nowMs += kBuildCostMs;
            built.push_back( t );
            return true;
        };
    }
};

StepResult stepOnce( Slicer &slicer, FakeEnv &env, uint64_t digest, uint64_t epoch, bool playing,
                     Slicer::TupleAt tupleAt = &tupleForFrame, Site site = Site::Draw )
{
    return slicer.step( digest, epoch, site, playing, kTotalFrames, kMaxTuples, kBudgetMs, tupleAt, env.build(), env.clock() );
}

std::vector<Tuple> singlePassReference( Slicer::TupleAt tupleAt )
{
    Slicer slicer;
    FakeEnv env;
    const StepResult r = slicer.step( 0x1234u, 1u, Site::SampleComplete, false, kTotalFrames, kMaxTuples, kBudgetMs,
                                      tupleAt, env.build(), env.clock() );
    ASSERT_TRUE( r.passComplete );
    return env.built;
}

// A model of m_dynamicGpuConfigCache (MainWindow::dynamicGpuConfigForTuple): capacity 256, one entry per tuple, least recently
// USED evicted. keys is kept in use order (oldest first): a hit moves its key to the back, as production re-stamps lastUse on a
// hit, and a miss at capacity drops the front, the smallest lastUse (adversary r3 pass on 5c750690, A2). lookup returns true when
// it builds (a miss).
struct ResidencyModel
{
    static constexpr size_t kCapacity = 256u; // kDynamicGpuConfigCacheCapacity
    std::vector<uint64_t> keys;
    int evictions = 0;
    bool lookup( const Tuple &t )
    {
        const uint64_t k = dynamic_prewarm::tupleKey( t );
        const auto hit = std::find( keys.begin(), keys.end(), k );
        if( hit != keys.end() )
        {
            keys.erase( hit );
            keys.push_back( k );
            return false;
        }
        if( keys.size() >= kCapacity )
        {
            keys.erase( keys.begin() );
            ++evictions;
        }
        keys.push_back( k );
        return true;
    }
    bool resident( const Tuple &t ) const
    {
        return std::find( keys.begin(), keys.end(), dynamic_prewarm::tupleKey( t ) ) != keys.end();
    }
};

} // namespace

TEST(LookAssistDynamic, PrewarmWhilePlayingIsTimeSlicedAndResumesToTheSameTuplesAsOnePass)
{
    // (e) not playing: one call does the whole pass, capped at kMaxTuples distinct tuples.
    const std::vector<Tuple> reference = singlePassReference( &tupleForFrame );
    ASSERT_EQ( kMaxTuples, reference.size() );

    // (a)+(b) playing: every call stays within budget + one build, and the calls resume until the pass completes.
    Slicer slicer;
    FakeEnv env;
    int calls = 0;
    bool complete = false;
    std::vector<PassStats> ended;
    while( !complete && calls < 10000 )
    {
        const double before = env.nowMs;
        const size_t builtBefore = env.built.size();
        const StepResult r = stepOnce( slicer, env, 0xABCDu, 1u, true, &tupleForFrame,
                                       calls == 0 ? Site::SampleComplete : Site::Draw );
        const double callMs = env.nowMs - before;
        ASSERT_TRUE( callMs <= kBudgetMs + kBuildCostMs );
        ASSERT_TRUE( env.built.size() > builtBefore ); // every slice makes progress (at least one entry)
        complete = r.passComplete;
        ended.insert( ended.end(), r.endedPasses.begin(), r.endedPasses.end() );
        ++calls;
    }
    ASSERT_TRUE( complete );
    ASSERT_TRUE( calls > 1 ); // it really was sliced: 248 builds * 4 ms cannot fit one 6 ms slice

    // (c) same set and order of built tuples as the not-playing single pass.
    ASSERT_EQ( reference.size(), env.built.size() );
    for( size_t i = 0; i < reference.size(); ++i )
    {
        ASSERT_TRUE( reference[i] == env.built[i] );
    }

    // Telemetry: exactly one record for the pass, completed, started by the sample_complete call.
    ASSERT_EQ( static_cast<size_t>( 1 ), ended.size() );
    ASSERT_TRUE( ended[0].done );
    ASSERT_TRUE( ended[0].playing );
    ASSERT_TRUE( ended[0].site == Site::SampleComplete );
    ASSERT_EQ( static_cast<int>( kMaxTuples ), ended[0].tuples );
    ASSERT_EQ( static_cast<int>( kMaxTuples ), ended[0].built );
    ASSERT_EQ( calls, ended[0].slices );
    ASSERT_TRUE( ended[0].maxSliceMs <= kBudgetMs + kBuildCostMs );
    ASSERT_NEAR( kMaxTuples * kBuildCostMs, ended[0].totalMs, 1e-9 );
    ASSERT_FALSE( slicer.active() );
}

TEST(LookAssistDynamic, PrewarmDigestOrEpochChangeMidPassRestartsTheCursor)
{
    // (d) a digest change mid-pass abandons the pass (one done=0 record) and restarts from frame 0 for the new curve.
    Slicer slicer;
    FakeEnv env;
    for( int i = 0; i < 5; ++i )
    {
        const StepResult r = stepOnce( slicer, env, 0x1111u, 1u, true );
        ASSERT_FALSE( r.passComplete );
    }
    ASSERT_TRUE( slicer.active() );
    ASSERT_TRUE( slicer.nextFrame() > 0 );

    env.built.clear();
    const StepResult switched = stepOnce( slicer, env, 0x2222u, 1u, true, &tupleForFrameAlt );
    ASSERT_EQ( static_cast<size_t>( 1 ), switched.endedPasses.size() );
    ASSERT_FALSE( switched.endedPasses[0].done );
    ASSERT_EQ( 5, switched.endedPasses[0].slices );
    ASSERT_FALSE( switched.passComplete );

    // Finish the new pass not playing: the whole run equals a fresh single pass of the new curve from frame 0.
    const StepResult finished = stepOnce( slicer, env, 0x2222u, 1u, false, &tupleForFrameAlt );
    ASSERT_TRUE( finished.passComplete );
    const std::vector<Tuple> reference = singlePassReference( &tupleForFrameAlt );
    ASSERT_EQ( reference.size(), env.built.size() );
    for( size_t i = 0; i < reference.size(); ++i )
    {
        ASSERT_TRUE( reference[i] == env.built[i] );
    }

    // A cache-epoch change (the cache was cleared under the cursor) restarts too, with the same digest.
    Slicer epochSlicer;
    FakeEnv epochEnv;
    ASSERT_FALSE( stepOnce( epochSlicer, epochEnv, 0x3333u, 1u, true ).passComplete );
    const int advanced = epochSlicer.nextFrame();
    ASSERT_TRUE( advanced > 0 );
    epochEnv.built.clear();
    const StepResult epochSwitched = stepOnce( epochSlicer, epochEnv, 0x3333u, 2u, true );
    ASSERT_EQ( static_cast<size_t>( 1 ), epochSwitched.endedPasses.size() );
    ASSERT_FALSE( epochEnv.built.empty() );
    ASSERT_TRUE( epochEnv.built.front() == tupleForFrame( 0 ) );

    // reset() reports an in-progress pass as abandoned and nothing when idle.
    ASSERT_EQ( static_cast<size_t>( 1 ), epochSlicer.reset().size() );
    ASSERT_TRUE( epochSlicer.reset().empty() );
}

TEST(LookAssistDynamic, PrewarmPlaybackStopMidPassFinishesInOneCall)
{
    // Play stops mid-pass: the next (not playing) call finishes the walk in full without repeating a tuple.
    Slicer slicer;
    FakeEnv env;
    ASSERT_FALSE( stepOnce( slicer, env, 0x4444u, 1u, true ).passComplete );
    ASSERT_FALSE( stepOnce( slicer, env, 0x4444u, 1u, true ).passComplete );
    const StepResult r = stepOnce( slicer, env, 0x4444u, 1u, false );
    ASSERT_TRUE( r.passComplete );
    ASSERT_EQ( static_cast<size_t>( 1 ), r.endedPasses.size() );
    ASSERT_EQ( 3, r.endedPasses[0].slices );
    const std::vector<Tuple> reference = singlePassReference( &tupleForFrame );
    ASSERT_EQ( reference.size(), env.built.size() );
    for( size_t i = 0; i < reference.size(); ++i )
    {
        ASSERT_TRUE( reference[i] == env.built[i] );
    }

    // Cache hits (build returns false) are walked but not counted as built.
    Slicer hitSlicer;
    FakeEnv hitEnv;
    const StepResult hits = hitSlicer.step( 0x5555u, 1u, Site::Draw, false, kTotalFrames, kMaxTuples, kBudgetMs,
                                            &tupleForFrame, []( const Tuple & ) { return false; }, hitEnv.clock() );
    ASSERT_TRUE( hits.passComplete );
    ASSERT_EQ( static_cast<int>( kMaxTuples ), hits.endedPasses[0].tuples );
    ASSERT_EQ( 0, hits.endedPasses[0].built );
}

TEST(LookAssistDynamic, PrewarmSliceBoundHoldsAcrossTheBudgetBuildAndEvaluationCostSweep)
{
    // TIMING-BOUND sweep (fake clock, no real sleeps). Inputs: every slice budget from 0.5 to 20 ms in 0.5 ms steps; a build that
    // is fast (0.25 ms), the 4 ms premise of the card, or the costs measured on Bachelor (~68 ms mean, 85 ms max slice); a frame
    // evaluation (curve evaluate + quantize) that is free, 0.01 ms, 1 ms or 7 ms (more than the whole budget); and the CALLER's
    // setup before the step (base-config lookup, stale-base drop: adversary r2 pass 3, A1), at 0, half the budget, just under
    // it, exactly it, 2 ms past it and 30 ms. The deadline runs from the caller's entry (stepFrom's callStartMs). For each point,
    // while playing:
    //   - no unit of work (frame evaluation or entry build) starts once budget ms have elapsed since the caller's entry, the
    //     first unit of a call included;
    //   - so a call lasts at most budget + one unit (max of the evaluation and build cost) when setup is under budget, and
    //     exactly its setup when setup spent the budget (no unit at all; the pass stays keyed at its cursor);
    //   - a call whose setup is under budget makes progress (a frame or a build), and every call but the last runs at least to
    //     the budget;
    //   - with free evaluations the call count is exactly ceil(248 / entriesPerSlice), entriesPerSlice =
    //     max(1, ceil((budget - setup) / cost)), which pins the scaling of calls against budget, setup and cost;
    //   - setup >= budget: three such calls do nothing, then calls with no setup finish the pass;
    //   - the built tuples equal the single not-playing pass, in order.
    const double buildCosts[] = { 0.25, 4.0, 68.0, 85.0 };
    const double evalCosts[] = { 0.0, 0.01, 1.0, 7.0 };
    const std::vector<Tuple> reference = singlePassReference( &tupleForFrame );
    int points = 0;
    for( int evalIdx = 0; evalIdx < 4; ++evalIdx )
    {
        const double evalCostMs = evalCosts[evalIdx];
        for( const double costMs : buildCosts )
        {
            const double unitMs = std::max( evalCostMs, costMs );
            for( int budgetHalfSteps = 1; budgetHalfSteps <= 40; ++budgetHalfSteps )
            {
                const double budgetMs = 0.5 * budgetHalfSteps;
                const double setups[] = { 0.0, 0.5 * budgetMs, budgetMs - 0.01, budgetMs, budgetMs + 2.0, 30.0 };
                for( int setupIdx = 0; setupIdx < 6; ++setupIdx )
                {
                    const double setupMs = setups[setupIdx];
                    const bool setupSpendsBudget = setupMs >= budgetMs;
                    Slicer slicer;
                    double nowMs = 0.0;
                    double callStart = 0.0;
                    bool unitStartedLate = false;
                    std::vector<Tuple> built;
                    const Slicer::Clock clock = [&nowMs]() { return nowMs; };
                    const Slicer::TupleAt tupleAt = [&]( int frame ) {
                        if( ( nowMs - callStart ) >= budgetMs ) unitStartedLate = true;
                        nowMs += evalCostMs;
                        return tupleForFrame( frame );
                    };
                    const Slicer::Build build = [&]( const Tuple &t ) {
                        if( ( nowMs - callStart ) >= budgetMs ) unitStartedLate = true;
                        nowMs += costMs;
                        built.push_back( t );
                        return true;
                    };
                    int calls = 0;
                    int starvedCalls = 0;
                    bool complete = false;
                    while( !complete && calls < 100000 )
                    {
                        // setup >= budget: the first three calls pay it (cold lookups); later calls are warm (no setup).
                        const double thisSetup = ( setupSpendsBudget && starvedCalls >= 3 ) ? 0.0 : setupMs;
                        callStart = nowMs;
                        nowMs += thisSetup;
                        const size_t builtBefore = built.size();
                        const int frameBefore = slicer.nextFrame();
                        const StepResult r = slicer.stepFrom( callStart, 0x7777u, 1u, Site::Draw, true, kTotalFrames, kMaxTuples,
                                                              budgetMs, tupleAt, build, clock );
                        const double callMs = nowMs - callStart;
                        complete = r.passComplete;
                        ++calls;
                        ASSERT_FALSE( unitStartedLate );
                        if( thisSetup >= budgetMs )
                        {
                            ++starvedCalls;
                            ASSERT_FALSE( complete );
                            ASSERT_TRUE( slicer.active() );
                            ASSERT_EQ( builtBefore, built.size() );
                            ASSERT_EQ( frameBefore, slicer.nextFrame() );
                            ASSERT_NEAR( thisSetup, callMs, 1e-9 );
                            continue;
                        }
                        ASSERT_TRUE( callMs <= budgetMs + unitMs + 1e-9 );
                        ASSERT_TRUE( built.size() > builtBefore || slicer.nextFrame() > frameBefore || complete );
                        if( !complete )
                        {
                            ASSERT_TRUE( callMs >= budgetMs );
                        }
                    }
                    ASSERT_TRUE( complete );
                    ASSERT_EQ( setupSpendsBudget ? 3 : 0, starvedCalls );
                    if( evalIdx == 0 )
                    {
                        const double room = budgetMs - ( setupSpendsBudget ? 0.0 : setupMs );
                        const double perSliceRaw = std::ceil( room / costMs );
                        const int entriesPerSlice = std::max( 1, static_cast<int>( perSliceRaw ) );
                        const int expectedCalls = static_cast<int>( ( kMaxTuples + entriesPerSlice - 1 ) / entriesPerSlice );
                        ASSERT_EQ( expectedCalls + starvedCalls, calls );
                    }
                    ASSERT_EQ( reference.size(), built.size() );
                    for( size_t i = 0; i < reference.size(); ++i )
                    {
                        ASSERT_TRUE( reference[i] == built[i] );
                    }
                    ++points;
                }
            }
        }
    }
    ASSERT_EQ( 4 * 4 * 40 * 6, points );
}

TEST(LookAssistDynamic, PrewarmSetupThatSpendsTheBudgetStartsNoUnit)
{
    // Adversary r2 pass 3, A1, its literal input: Play checked, the cold base lookup returns at 8 ms, budget 6 ms. With an empty
    // cursor no frame evaluation starts; with a pending tuple it is not built. The pass is keyed (active) either way, and the
    // next call with a warm lookup continues it in walk order. (The stale-cache clear is a unit of the caller, gated by the same
    // entry-relative deadline in MainWindow: tests/console/test_look_assist_dynamic_prewarm_wiring.cpp.)
    Slicer slicer;
    double nowMs = 0.0;
    int evals = 0;
    std::vector<Tuple> built;
    const Slicer::Clock clock = [&nowMs]() { return nowMs; };
    const Slicer::TupleAt tupleAt = [&nowMs, &evals]( int frame ) {
        ++evals;
        nowMs += 0.01;
        return tupleForFrame( frame );
    };
    const Slicer::Build build = [&nowMs, &built]( const Tuple &t ) {
        nowMs += 4.0;
        built.push_back( t );
        return true;
    };
    double callStart = nowMs;
    nowMs += 8.0; // cold base lookup
    ASSERT_FALSE( slicer.stepFrom( callStart, 0xB0B0u, 1u, Site::SampleComplete, true, kTotalFrames, kMaxTuples, 6.0, tupleAt,
                                   build, clock ).passComplete );
    ASSERT_EQ( 0, evals );
    ASSERT_TRUE( built.empty() );
    ASSERT_TRUE( slicer.active() );
    ASSERT_EQ( 0, slicer.nextFrame() );
    ASSERT_TRUE( slicer.continues( 0xB0B0u, 1u ) );

    // Pending tuple: evaluated past the budget by a warm call (7 ms evaluation), then an 8 ms setup: still not built.
    Slicer pend;
    double pnow = 0.0;
    int pevals = 0;
    std::vector<Tuple> pbuilt;
    const Slicer::Clock pclock = [&pnow]() { return pnow; };
    const Slicer::TupleAt slowFirst = [&pnow, &pevals]( int frame ) {
        pnow += ( pevals++ == 0 ) ? 7.0 : 0.0;
        return tupleForFrame( frame );
    };
    const Slicer::Build pbuild = [&pnow, &pbuilt]( const Tuple &t ) {
        pnow += 1.0;
        pbuilt.push_back( t );
        return true;
    };
    ASSERT_FALSE( pend.step( 0xB1B1u, 1u, Site::Draw, true, kTotalFrames, kMaxTuples, 6.0, slowFirst, pbuild, pclock ).passComplete );
    ASSERT_TRUE( pbuilt.empty() );
    callStart = pnow;
    pnow += 8.0;
    ASSERT_FALSE( pend.stepFrom( callStart, 0xB1B1u, 1u, Site::Draw, true, kTotalFrames, kMaxTuples, 6.0, slowFirst, pbuild, pclock )
                      .passComplete );
    ASSERT_TRUE( pbuilt.empty() );
    // Warm call: the pending tuple is built first, then the walk goes on in order.
    callStart = pnow;
    ASSERT_FALSE( pend.stepFrom( callStart, 0xB1B1u, 1u, Site::Draw, true, kTotalFrames, kMaxTuples, 6.0, slowFirst, pbuild, pclock )
                      .passComplete );
    ASSERT_FALSE( pbuilt.empty() );
    ASSERT_TRUE( pbuilt.front() == tupleForFrame( 0 ) );
    for( size_t i = 1; i < pbuilt.size(); ++i )
    {
        ASSERT_TRUE( pbuilt[i] == tupleForFrame( static_cast<int>( 2 * i ) ) );
    }
}

TEST(LookAssistDynamic, PrewarmContinuationNeverStartsOrRekeysAPass)
{
    // Adversary r2 pass 3, A3: the any-draw continuation may only continue the pass that is in progress under the SAME identity.
    // continues() is the test MainWindow applies before it touches the cache on that site: false when idle, and false when the
    // curve+base digest (a position-only invalidation moves the classic-route fallback digest) or the cache epoch moved, so the
    // site ends the pass instead of clearing the cache and restarting at frame 0 on every seek.
    Slicer slicer;
    FakeEnv env;
    ASSERT_FALSE( slicer.continues( 0xC0C0u, 1u ) );
    ASSERT_FALSE( stepOnce( slicer, env, 0xC0C0u, 1u, true ).passComplete );
    ASSERT_TRUE( slicer.continues( 0xC0C0u, 1u ) );
    ASSERT_FALSE( slicer.continues( 0xC0C1u, 1u ) );
    ASSERT_FALSE( slicer.continues( 0xC0C0u, 2u ) );
    const int cursor = slicer.nextFrame();
    ASSERT_TRUE( cursor > 0 );
    // The seek input: three position-only digest moves, each seen by a continuation (checked, then ended, never stepped).
    int abandoned = 0;
    for( uint64_t moved = 0xD000u; moved < 0xD003u; ++moved )
    {
        if( !slicer.continues( moved, 1u ) )
        {
            abandoned += static_cast<int>( slicer.reset().size() );
        }
    }
    ASSERT_EQ( 1, abandoned ); // one done=0 record for the pass in progress, none for the idle cursor afterwards
    ASSERT_FALSE( slicer.active() );
    ASSERT_FALSE( slicer.continues( 0xD002u, 1u ) );
}

TEST(LookAssistDynamic, PrewarmPendingTupleHonoursTheFrameAndTupleBounds)
{
    // Adversary r2 pass 3, A5: a pending tuple (evaluated past the budget) is not built when the next call's bounds exclude it.
    for( int variant = 0; variant < 2; ++variant )
    {
        Slicer slicer;
        double nowMs = 0.0;
        int evals = 0;
        int builds = 0;
        const Slicer::Clock clock = [&nowMs]() { return nowMs; };
        const Slicer::TupleAt slowFirst = [&nowMs, &evals]( int frame ) {
            nowMs += ( evals++ == 0 ) ? 7.0 : 0.0;
            return tupleForFrame( frame );
        };
        const Slicer::Build build = [&nowMs, &builds]( const Tuple & ) {
            nowMs += 1.0;
            ++builds;
            return true;
        };
        ASSERT_FALSE( slicer.step( 0xE0E0u, 1u, Site::Draw, true, 2, 1, 6.0, slowFirst, build, clock ).passComplete );
        ASSERT_EQ( 0, builds );
        const int frames = variant == 0 ? 2 : 0;
        const size_t cap = variant == 0 ? 0u : 1u;
        const StepResult r = slicer.step( 0xE0E0u, 1u, Site::Draw, true, frames, cap, 6.0, slowFirst, build, clock );
        ASSERT_EQ( 0, builds );
        ASSERT_TRUE( r.passComplete );
        ASSERT_EQ( 0, r.endedPasses[0].built );
        ASSERT_EQ( 0, r.endedPasses[0].tuples );
    }
    // Adversary r2 pass 4, A6, its literal input: cap 2, budget 6; the first call (2 frames) builds frame 0 for free and evaluates
    // a distinct frame 1 in 7 ms (pending, cursor at 2). The next call has totalFrames=1: frame 1 is outside it, so its tuple is
    // not built although the tuple count is below the cap.
    {
        Slicer slicer;
        double nowMs = 0.0;
        std::vector<int> builtFrames;
        const Slicer::Clock clock = [&nowMs]() { return nowMs; };
        const Slicer::TupleAt tupleAt = [&nowMs]( int frame ) {
            if( frame == 1 ) nowMs += 7.0;
            Tuple t;
            t.exposure = frame * 10;
            t.temperature = 5000;
            t.tint = 0;
            return t;
        };
        const Slicer::Build build = [&builtFrames]( const Tuple &t ) {
            builtFrames.push_back( t.exposure / 10 );
            return true;
        };
        ASSERT_FALSE( slicer.step( 0xE1E1u, 1u, Site::Draw, true, 2, 2, 6.0, tupleAt, build, clock ).passComplete );
        ASSERT_EQ( static_cast<size_t>( 1 ), builtFrames.size() );
        const StepResult r = slicer.step( 0xE1E1u, 1u, Site::Draw, true, 1, 2, 6.0, tupleAt, build, clock );
        ASSERT_TRUE( r.passComplete );
        ASSERT_EQ( static_cast<size_t>( 1 ), builtFrames.size() );
        ASSERT_EQ( 0, builtFrames[0] );
        ASSERT_EQ( 1, r.endedPasses[0].tuples );
        ASSERT_EQ( 1, r.endedPasses[0].built );
    }
}

TEST(LookAssistDynamic, PrewarmSlicesInterleavedWithRenderLookupsKeepTheOnePassResidency)
{
    // Adversary r2 pass 3, A4 (DISTINGUISH evidence): render-path lookups between slices build some walk tuples before the
    // prewarm reaches them, so the BUILD ORDER differs from the one-shot pass. What the cache holds does not: a model of
    // m_dynamicGpuConfigCache (capacity 256, LRU, same entry per tuple; the render path quantizes while Play is checked, so it
    // asks for walk tuples) ends every interleaving with the same resident set as the one-shot pass and never evicts, because the
    // prewarm stops at capacity - 8. The adversary's input: 4 frames, curve 0:0;2:20, the first draw requests frame 2.
    using ModelCache = ResidencyModel;
    const auto smallCurve = []( int frame ) {
        Tuple t;
        t.exposure = std::min( frame, 2 ) * 10; // curve 0:0;2:20 over 4 frames: the walk visits 0, 10, 20
        t.temperature = 5000;
        t.tint = 0;
        return t;
    };
    const Slicer::TupleAt curves[] = { smallCurve, &tupleForFrame };
    const int frameCounts[] = { 4, kTotalFrames };
    const int firstDrawFrames[] = { 2, kTotalFrames - 101 }; // frame 499: a tuple past the 248-tuple prewarm cap
    for( int c = 0; c < 2; ++c )
    {
        for( int renderStride = 1; renderStride <= 7; ++renderStride )
        {
            // Head: one render lookup per draw (on demand, outside the prewarm), then one prewarm slice, until the pass completes.
            ModelCache cache;
            std::vector<int> renderedFrames;
            {
                Slicer s;
                double now = 0.0;
                int drawFrame = firstDrawFrames[c];
                bool complete = false;
                int calls = 0;
                while( !complete && calls < 100000 )
                {
                    cache.lookup( curves[c]( drawFrame ) );
                    renderedFrames.push_back( drawFrame );
                    drawFrame = ( drawFrame + renderStride ) % frameCounts[c];
                    complete = s.step( 1u, 1u, Site::Draw, true, frameCounts[c], kMaxTuples, kBudgetMs, curves[c],
                                       [&cache, &now]( const Tuple &t ) { now += 7.0; return cache.lookup( t ); },
                                       [&now]() { return now; } ).passComplete;
                    ++calls;
                }
                ASSERT_TRUE( complete );
            }
            // Base: the one-shot pass in the completion lambda, then the same draws.
            ModelCache base;
            {
                Slicer s;
                double now = 0.0;
                ASSERT_TRUE( s.step( 1u, 1u, Site::Draw, false, frameCounts[c], kMaxTuples, kBudgetMs, curves[c],
                                     [&base, &now]( const Tuple &t ) { now += 7.0; return base.lookup( t ); },
                                     [&now]() { return now; } ).passComplete );
                for( const int f : renderedFrames ) base.lookup( curves[c]( f ) );
            }
            std::vector<uint64_t> got = cache.keys;
            std::vector<uint64_t> expected = base.keys;
            std::sort( got.begin(), got.end() );
            std::sort( expected.begin(), expected.end() );
            ASSERT_TRUE( expected == got );
            ASSERT_EQ( 0, cache.evictions );
            ASSERT_EQ( 0, base.evictions );
        }
    }
}

TEST(LookAssistDynamic, PrewarmResidencyModelEvictsLikeTheProductionLru)
{
    // Adversary r3 pass on 5c750690, A2, its literal input: T[i] = {0, 2000+25*i, 0}; look up T[0]..T[255], then T[0] (a hit),
    // then T[256] = {0, 8400, 0}. Production stamps lastUse on a hit (MainWindow.cpp dynamicGpuConfigForTuple) and replaces the
    // entry with the smallest lastUse, so T[1] goes and T[0] stays.
    const auto T = []( int i ) {
        Tuple t;
        t.exposure = 0;
        t.temperature = 2000 + 25 * i;
        t.tint = 0;
        return t;
    };
    {
        ResidencyModel model;
        for( int i = 0; i < 256; ++i ) ASSERT_TRUE( model.lookup( T( i ) ) );
        ASSERT_FALSE( model.lookup( T( 0 ) ) );
        ASSERT_TRUE( model.lookup( T( 256 ) ) );
        ASSERT_EQ( 8400, T( 256 ).temperature );
        ASSERT_TRUE( model.resident( T( 0 ) ) );
        ASSERT_FALSE( model.resident( T( 1 ) ) );
        ASSERT_TRUE( model.resident( T( 256 ) ) );
        ASSERT_EQ( 1, model.evictions );
    }

    // Differential over generated lookup streams (FIX-ROUND-CLASS-SWEEP-1 item 4): an independent oracle written in the
    // production shape (an entry per tuple with a lastUse stamp from one counter, a hit re-stamps, a miss at capacity replaces
    // the smallest stamp) must agree with the model on every lookup's hit/miss and on the resident set after it. Streams draw
    // from 200 to 600 distinct tuples so both sides of the capacity are covered, with a bias toward recently used tuples.
    struct Oracle
    {
        struct Entry
        {
            uint64_t key;
            uint64_t lastUse;
        };
        std::vector<Entry> entries;
        uint64_t counter = 0;
        bool lookup( uint64_t key )
        {
            for( Entry &e : entries )
            {
                if( e.key == key )
                {
                    e.lastUse = ++counter;
                    return false;
                }
            }
            const Entry fresh{ key, ++counter };
            if( entries.size() < ResidencyModel::kCapacity )
            {
                entries.push_back( fresh );
                return true;
            }
            auto oldest = std::min_element( entries.begin(), entries.end(),
                                            []( const Entry &a, const Entry &b ) { return a.lastUse < b.lastUse; } );
            *oldest = fresh;
            return true;
        }
    };
    uint32_t state = 0x2545F491u;
    const auto rnd = [&state]( uint32_t m ) {
        state = state * 1664525u + 1013904223u;
        return ( state >> 8 ) % m;
    };
    for( int stream = 0; stream < 40; ++stream )
    {
        const int distinct = 200 + static_cast<int>( rnd( 401 ) );
        ResidencyModel model;
        Oracle oracle;
        std::vector<int> recent;
        for( int n = 0; n < 1500; ++n )
        {
            int i = static_cast<int>( rnd( static_cast<uint32_t>( distinct ) ) );
            if( !recent.empty() && rnd( 3 ) == 0 ) i = recent[recent.size() - 1 - rnd( static_cast<uint32_t>( std::min<size_t>( recent.size(), 16 ) ) )];
            recent.push_back( i );
            const bool modelBuilt = model.lookup( T( i ) );
            const bool oracleBuilt = oracle.lookup( dynamic_prewarm::tupleKey( T( i ) ) );
            ASSERT_EQ( oracleBuilt, modelBuilt );
            std::vector<uint64_t> got = model.keys;
            std::vector<uint64_t> expected;
            for( const Oracle::Entry &e : oracle.entries ) expected.push_back( e.key );
            std::sort( got.begin(), got.end() );
            std::sort( expected.begin(), expected.end() );
            ASSERT_TRUE( expected == got );
        }
    }
}

TEST(LookAssistDynamic, PrewarmCacheHitFramesAndASlowFirstEvaluationStayInsideTheBudget)
{
    // Adversary A1 (r2 pass on 6049b8fe), its two literal inputs.
    // Case 1: 1001 frames that all evaluate to the same tuple, 0.01 ms per evaluation, 1 ms per build, budget 6 ms: the walk over
    // cache-hit frames must stop at the budget too (6049b8fe returned at 11.01 ms).
    {
        Slicer slicer;
        double nowMs = 0.0;
        int builds = 0;
        const Slicer::Clock clock = [&nowMs]() { return nowMs; };
        const Slicer::TupleAt same = [&nowMs]( int ) {
            nowMs += 0.01;
            Tuple t;
            t.exposure = 0;
            t.temperature = 6000;
            t.tint = 0;
            return t;
        };
        const Slicer::Build build = [&nowMs, &builds]( const Tuple & ) {
            nowMs += 1.0;
            ++builds;
            return true;
        };
        int calls = 0;
        bool complete = false;
        while( !complete && calls < 10000 )
        {
            const double before = nowMs;
            const StepResult r = slicer.step( 1u, 1u, Site::Draw, true, 1001, kMaxTuples, 6.0, same, build, clock );
            const double callMs = nowMs - before;
            ASSERT_TRUE( callMs <= 6.0 + 1.0 + 1e-9 );
            complete = r.passComplete;
            ++calls;
        }
        ASSERT_TRUE( complete );
        ASSERT_EQ( 1, builds );
        ASSERT_TRUE( calls > 1 );
    }
    // Case 2: two distinct tuples, the first evaluation takes 7 ms (past the 6 ms budget), builds take 1 ms. No build may start
    // past the budget: the first call stops after that evaluation and the next call builds that tuple first, in walk order.
    {
        Slicer slicer;
        double nowMs = 0.0;
        double callStart = 0.0;
        int evals = 0;
        std::vector<double> buildStartOffsets;
        std::vector<Tuple> built;
        const Slicer::Clock clock = [&nowMs]() { return nowMs; };
        const Slicer::TupleAt slowFirst = [&nowMs, &evals]( int frame ) {
            nowMs += ( evals++ == 0 ) ? 7.0 : 0.0;
            Tuple t;
            t.exposure = frame;
            t.temperature = 6000;
            t.tint = 0;
            return t;
        };
        const Slicer::Build build = [&]( const Tuple &t ) {
            buildStartOffsets.push_back( nowMs - callStart );
            nowMs += 1.0;
            built.push_back( t );
            return true;
        };
        const StepResult first = slicer.step( 2u, 1u, Site::Draw, true, 2, kMaxTuples, 6.0, slowFirst, build, clock );
        ASSERT_FALSE( first.passComplete );
        ASSERT_TRUE( built.empty() );
        callStart = nowMs;
        const StepResult second = slicer.step( 2u, 1u, Site::Draw, true, 2, kMaxTuples, 6.0, slowFirst, build, clock );
        ASSERT_TRUE( second.passComplete );
        ASSERT_EQ( static_cast<size_t>( 2 ), built.size() );
        ASSERT_EQ( 0, built[0].exposure );
        ASSERT_EQ( 1, built[1].exposure );
        for( const double offset : buildStartOffsets )
        {
            ASSERT_TRUE( offset < 6.0 );
        }
        ASSERT_EQ( 2, second.endedPasses[0].slices );
        ASSERT_EQ( 2, second.endedPasses[0].tuples );
    }
}

TEST(LookAssistDynamic, PrewarmPriorWorkOfTheCallCountsAgainstTheBudget)
{
    // Adversary r2 pass 2, A2: the caller dropped a stale-base cache (12 ms) before the step. That time counts against the 6 ms
    // budget (the deadline runs from callStartMs, the caller's entry): no build starts, the pass is keyed and active, and the
    // next call continues it from frame 0.
    Slicer slicer;
    FakeEnv env;
    env.nowMs = 12.0; // the clock started at 0 when the caller started its work
    const StepResult spent = slicer.stepFrom( 0.0, 0x8888u, 1u, Site::Draw, true, kTotalFrames, kMaxTuples, kBudgetMs,
                                              &tupleForFrame, env.build(), env.clock() );
    ASSERT_FALSE( spent.passComplete );
    ASSERT_TRUE( env.built.empty() );
    ASSERT_TRUE( slicer.active() );
    ASSERT_EQ( 0, slicer.nextFrame() );
    // Prior work inside the budget leaves the rest of it: 2 ms spent, 4 ms builds -> one build starts (at 2 ms; the next would
    // start at 6 ms, which is the budget).
    Slicer partial;
    FakeEnv penv;
    penv.nowMs = 2.0;
    ASSERT_FALSE( partial.stepFrom( 0.0, 0x9999u, 1u, Site::Draw, true, kTotalFrames, kMaxTuples, kBudgetMs,
                                    &tupleForFrame, penv.build(), penv.clock() ).passComplete );
    ASSERT_EQ( static_cast<size_t>( 1 ), penv.built.size() );
    // The first call keyed the pass; continuing it (prior work none) builds from frame 0 and the full run equals one pass.
    bool complete = false;
    int calls = 1;
    std::vector<PassStats> ended;
    while( !complete && calls < 10000 )
    {
        const StepResult r = stepOnce( slicer, env, 0x8888u, 1u, true );
        complete = r.passComplete;
        ended.insert( ended.end(), r.endedPasses.begin(), r.endedPasses.end() );
        ++calls;
    }
    ASSERT_TRUE( complete );
    const std::vector<Tuple> reference = singlePassReference( &tupleForFrame );
    ASSERT_EQ( reference.size(), env.built.size() );
    for( size_t i = 0; i < reference.size(); ++i )
    {
        ASSERT_TRUE( reference[i] == env.built[i] );
    }
    ASSERT_EQ( static_cast<size_t>( 1 ), ended.size() );
    ASSERT_EQ( calls, ended[0].slices );
    ASSERT_TRUE( ended[0].maxSliceMs >= 12.0 );
    // A pending tuple (evaluated past the budget) is not built when prior work already spent the next call's budget.
    Slicer pend;
    double nowMs = 0.0;
    int evals = 0;
    std::vector<Tuple> built;
    const Slicer::Clock clock = [&nowMs]() { return nowMs; };
    const Slicer::TupleAt slowFirst = [&nowMs, &evals]( int frame ) {
        nowMs += ( evals++ < 1 ) ? 7.0 : 0.0;
        return tupleForFrame( frame );
    };
    const Slicer::Build build = [&nowMs, &built]( const Tuple &t ) {
        nowMs += 4.0;
        built.push_back( t );
        return true;
    };
    ASSERT_FALSE( pend.step( 0xAAAAu, 1u, Site::Draw, true, kTotalFrames, kMaxTuples, kBudgetMs, slowFirst, build, clock )
                      .passComplete );
    ASSERT_TRUE( built.empty() );
    const double callStart = nowMs;
    nowMs += 10.0;
    ASSERT_FALSE( pend.stepFrom( callStart, 0xAAAAu, 1u, Site::Draw, true, kTotalFrames, kMaxTuples, kBudgetMs, slowFirst,
                                 build, clock ).passComplete );
    ASSERT_TRUE( built.empty() );
    ASSERT_FALSE( pend.step( 0xAAAAu, 1u, Site::Draw, true, kTotalFrames, kMaxTuples, kBudgetMs, slowFirst, build, clock )
                      .passComplete );
    ASSERT_FALSE( built.empty() );
    ASSERT_TRUE( built.front() == tupleForFrame( 0 ) );
}

TEST(LookAssistDynamic, PrewarmCallThatDoesNoWorkCountsNoSlice)
{
    // Adversary A7: a call whose walk has nothing to do records no slice and does not mark the pass as played.
    Slicer slicer;
    FakeEnv env;
    const StepResult noFrames = slicer.step( 1u, 1u, Site::Draw, true, 0, kMaxTuples, kBudgetMs, &tupleForFrame, env.build(),
                                             env.clock() );
    ASSERT_TRUE( noFrames.passComplete );
    ASSERT_EQ( static_cast<size_t>( 1 ), noFrames.endedPasses.size() );
    ASSERT_EQ( 0, noFrames.endedPasses[0].slices );
    ASSERT_FALSE( noFrames.endedPasses[0].playing );
    const StepResult noCap = slicer.step( 2u, 1u, Site::Draw, true, 1, 0, kBudgetMs, &tupleForFrame, env.build(), env.clock() );
    ASSERT_TRUE( noCap.passComplete );
    ASSERT_EQ( 0, noCap.endedPasses[0].slices );
    ASSERT_FALSE( noCap.endedPasses[0].playing );
    ASSERT_TRUE( env.built.empty() );
}
