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

TEST(LookAssistDynamic, PrewarmSliceBoundHoldsAcrossTheBudgetAndBuildCostSweep)
{
    // TIMING-BOUND sweep (fake clock, no real sleeps): every slice budget from 0 to 20 ms in 0.5 ms steps against a fast build
    // (0.25 ms), the 4 ms premise of the card and the build costs measured on Bachelor (~68 ms mean, 85 ms max slice). For each
    // point, while playing:
    //   - every call stays within budget + one build (the entry in progress is always finished, none is started past budget);
    //   - every call but the last runs at least to the budget and builds at least one entry (no early stop, no stall);
    //   - the call count is exactly ceil(248 / entriesPerSlice), entriesPerSlice = max(1, ceil(budget / cost)), which pins the
    //     scaling: halving the budget or doubling the cost never costs more than the matching ratio of extra calls;
    //   - the built tuples equal the single not-playing pass, in order.
    const double costs[] = { 0.25, 4.0, 68.0, 85.0 };
    const std::vector<Tuple> reference = singlePassReference( &tupleForFrame );
    int points = 0;
    for( const double costMs : costs )
    {
        for( int budgetHalfSteps = 0; budgetHalfSteps <= 40; ++budgetHalfSteps )
        {
            const double budgetMs = 0.5 * budgetHalfSteps;
            Slicer slicer;
            double nowMs = 0.0;
            std::vector<Tuple> built;
            const Slicer::Clock clock = [&nowMs]() { return nowMs; };
            const Slicer::Build build = [&nowMs, &built, costMs]( const Tuple &t ) {
                nowMs += costMs;
                built.push_back( t );
                return true;
            };
            int calls = 0;
            bool complete = false;
            while( !complete && calls < 100000 )
            {
                const double before = nowMs;
                const size_t builtBefore = built.size();
                const StepResult r = slicer.step( 0x7777u, 1u, Site::Draw, true, kTotalFrames, kMaxTuples, budgetMs,
                                                  &tupleForFrame, build, clock );
                const double callMs = nowMs - before;
                complete = r.passComplete;
                ++calls;
                ASSERT_TRUE( callMs <= budgetMs + costMs );
                ASSERT_TRUE( built.size() > builtBefore );
                if( !complete )
                {
                    ASSERT_TRUE( callMs >= budgetMs );
                }
            }
            ASSERT_TRUE( complete );
            const double perSliceRaw = std::ceil( budgetMs / costMs );
            const int entriesPerSlice = budgetHalfSteps == 0 ? 1 : std::max( 1, static_cast<int>( perSliceRaw ) );
            const int expectedCalls = static_cast<int>( ( kMaxTuples + entriesPerSlice - 1 ) / entriesPerSlice );
            ASSERT_EQ( expectedCalls, calls );
            ASSERT_EQ( reference.size(), built.size() );
            for( size_t i = 0; i < reference.size(); ++i )
            {
                ASSERT_TRUE( reference[i] == built[i] );
            }
            ++points;
        }
    }
    ASSERT_EQ( 4 * 41, points );
}
