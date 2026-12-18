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
// runInterleavedPass's staleSetupMs when the head's first call finds no stale cache (a fixture sentinel, not a duration).
constexpr double kNoStaleSetup = -1.0;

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

// A model of m_dynamicGpuConfigCache (MainWindow::dynamicOverrideCacheEntry): capacity 256, one entry per tuple with a lastUse
// stamp from one counter, the smallest stamp replaced on a miss at capacity (adversary r3 pass on 5c750690, A2). It applies the
// production stamp rules through the same dynamic_prewarm helpers MainWindow calls (adversary r5 pass on 5494a06f, A1): a render
// lookup (walkStampOrZero == 0) stamps ++counter on a hit or a build; a prewarm lookup stamps its walk stamp, keeps the larger
// stamp on a hit, and does not build when the cache is full and every stamp is above its walk stamp. lookup returns true when
// it builds (a miss that was admitted).
struct ResidencyModel
{
    static constexpr size_t kCapacity = 256u; // kDynamicGpuConfigCacheCapacity
    struct Entry
    {
        uint64_t key;
        uint64_t lastUse;
    };
    std::vector<Entry> entries;
    uint64_t counter = 0; // m_dynamicGpuConfigCacheUseCounter
    int evictions = 0;
    bool lookup( const Tuple &t, uint64_t walkStampOrZero = 0 )
    {
        const uint64_t k = dynamic_prewarm::tupleKey( t );
        for( Entry &e : entries )
        {
            if( e.key == k )
            {
                e.lastUse = dynamic_prewarm::stampOnHit( e.lastUse, walkStampOrZero, counter );
                return false;
            }
        }
        if( entries.size() >= kCapacity )
        {
            const auto smallest = std::min_element( entries.begin(), entries.end(),
                                                    []( const Entry &a, const Entry &b ) { return a.lastUse < b.lastUse; } );
            if( !dynamic_prewarm::admitsBuild( entries.size(), kCapacity, smallest->lastUse, walkStampOrZero ) ) return false;
            *smallest = Entry{ k, walkStampOrZero != 0 ? walkStampOrZero : ++counter };
            ++evictions;
            return true;
        }
        entries.push_back( Entry{ k, walkStampOrZero != 0 ? walkStampOrZero : ++counter } );
        return true;
    }
    bool resident( const Tuple &t ) const
    {
        const uint64_t k = dynamic_prewarm::tupleKey( t );
        return std::any_of( entries.begin(), entries.end(), [k]( const Entry &e ) { return e.key == k; } );
    }
    std::vector<uint64_t> keys( void ) const
    {
        std::vector<uint64_t> out;
        for( const Entry &e : entries ) out.push_back( e.key );
        std::sort( out.begin(), out.end() );
        return out;
    }
};

// One sliced pass interleaved with render lookups, as MainWindow runs it while playing, against the one-shot base. Head: the
// sampler completion runs the first slice, then each draw does its render lookup and one slice until the pass completes (draws
// after that only look up). A call that starts the pass reserves the walk stamps (stampWalk=true, the fix) or, as on 5494a06f,
// stamps walk builds from the counter (stampWalk=false). Base: the whole walk in one call, then the same draws. preDraws are
// render lookups made before the sampler completed (both arms). evalMs / missMs: cost of one frame evaluation / one build.
// staleSetupMs != kNoStaleSetup (adversary r5 pass on afae30e5, A2): the head's first call finds the cache keyed on another base and its setup
// took staleSetupMs; dynamic_prewarm::staleBaseAction decides. Drop: that call drops and slices with the setup counted against
// the budget. Defer: it returns before keying the pass, reserving the walk stamps (reserveAtDeferral=true, the fix) or not
// (false, the afae30e5 rule), and the next call keys it. The stale entries are modeled as already gone (the head's drop or first
// render lookup and the base's first walk lookup drop them), so preDraws stay empty there. The stamps go through
// dynamic_prewarm::WalkStampReservation, as in MainWindow.
void runInterleavedPass( Slicer::TupleAt curve, int frames, const std::vector<int> &preDraws, const std::vector<int> &draws,
                         double evalMs, double missMs, bool stampWalk, ResidencyModel &head, ResidencyModel &base,
                         double staleSetupMs = kNoStaleSetup, bool reserveAtDeferral = true )
{
    for( const int f : preDraws ) head.lookup( curve( f ) );
    for( const int f : preDraws ) base.lookup( curve( f ) );
    {
        Slicer s;
        dynamic_prewarm::WalkStampReservation start;
        double now = 0.0;
        const auto slice = [&]( double setupMs ) {
            const double callStart = now;
            now += setupMs;
            if( stampWalk && !s.continues( 1u, 1u ) ) start.begin( 1u, head.counter, kMaxTuples );
            return s.stepFrom( callStart, 1u, 1u, Site::Draw, true, frames, kMaxTuples, kBudgetMs,
                               [&]( int f ) { now += evalMs; return curve( f ); },
                               [&]( const Tuple &t ) {
                                   const bool built = head.lookup( t, stampWalk ? dynamic_prewarm::walkStamp( start.stamps(), s.visitedTuples() ) : 0 );
                                   if( built ) now += missMs;
                                   return built;
                               },
                               [&now]() { return now; } ).passComplete;
        };
        bool complete = false;
        const bool staleFirstCall = staleSetupMs != kNoStaleSetup;
        if( staleFirstCall
         && dynamic_prewarm::staleBaseAction( true, true, true, staleSetupMs, kBudgetMs, false ) == dynamic_prewarm::StaleBaseAction::Defer )
        {
            now += staleSetupMs;
            ASSERT_TRUE( s.deferStart( 1u, Site::SampleComplete, true ).empty() );
            s.chargeDeferredCall( staleSetupMs );
            if( stampWalk && reserveAtDeferral ) start.reserveAhead( 1u, head.counter, kMaxTuples );
        }
        else
        {
            complete = slice( staleFirstCall ? staleSetupMs : 0.0 );
        }
        for( const int f : draws )
        {
            head.lookup( curve( f ) );
            if( !complete ) complete = slice( 0.0 );
        }
        int guard = 0;
        while( !complete && guard++ < 100000 ) complete = slice( 0.0 );
        ASSERT_TRUE( complete );
    }
    {
        Slicer s;
        double now = 0.0;
        ASSERT_TRUE( s.step( 1u, 1u, Site::SampleComplete, false, frames, kMaxTuples, kBudgetMs, curve,
                             [&]( const Tuple &t ) { const bool built = base.lookup( t ); if( built ) now += missMs; return built; },
                             [&now]() { return now; } ).passComplete );
        for( const int f : draws ) base.lookup( curve( f ) );
    }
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
        // Every slice makes progress: at least one entry, or the completion of a walk that ended past the previous call's
        // deadline (a unit too; adversary r7 pass on 675a9352, A2).
        ASSERT_TRUE( env.built.size() > builtBefore || ( r.passComplete && r.endedPasses.back().slices == calls + 1 ) );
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
    //     max(1, ceil((budget - setup) / cost)), plus one completing call when the last slice reached the deadline (248 a
    //     multiple of entriesPerSlice; r7), which pins the scaling of calls against budget, setup and cost;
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
                        // Completing the pass is a unit (adversary r7 pass on 675a9352, A2): when the last slice builds a full
                        // entriesPerSlice (248 is a multiple of it) its walk ends at or past the deadline and ONE more call
                        // completes the pass; otherwise the last slice ends before the deadline and completes it (adversary r7
                        // pass on 4e735d78, A1: budget 0.5, build 0.25, setup 0 -> 124 build slices + 1).
                        const int completionCall = ( static_cast<int>( kMaxTuples ) % entriesPerSlice == 0 ) ? 1 : 0;
                        ASSERT_EQ( expectedCalls + completionCall + starvedCalls, calls );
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
    // These curves stay under capacity. With render lookups past the walk the cache does evict, and only the walk stamps keep the
    // residency of the one-shot pass: PrewarmWalkStampsKeepTheOnePassResidencyWhenRenderLookupsEvict (adversary r5 pass, A1).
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
            ASSERT_TRUE( base.keys() == cache.keys() );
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
            std::vector<uint64_t> expected;
            for( const Oracle::Entry &e : oracle.entries ) expected.push_back( e.key );
            std::sort( expected.begin(), expected.end() );
            ASSERT_TRUE( expected == model.keys() );
        }
    }
}

TEST(LookAssistDynamic, PrewarmWalkStampsKeepTheOnePassResidencyWhenRenderLookupsEvict)
{
    // Adversary r5 pass on 5494a06f, A1, its literal input: 600 frames, keyframes i:0:(2000+25*i):0 for i=0..253 then
    // 254:0:9000:0 and 256:20:9000:0 (a distinct tuple per frame up to 253, then three more); empty cache, 7 ms misses. The
    // sampler completes (first slice), frame 0 is drawn, playback seeks to 248 and draws successive frames; then frame 0 again.
    // The walk prewarms T[0]..T[247]; the draws add 9 keys past it: 257 > 256, so one entry goes. The one-shot base drew frame 0
    // after the whole walk, so T[0] outranks T[1] and T[1] goes. Sliced with walk builds stamped from the counter (5494a06f),
    // T[1]..T[247] are stamped after the frame-0 refresh and T[0] goes: the control arm below shows it.
    const auto curve = []( int frame ) {
        Tuple t;
        t.exposure = frame <= 254 ? 0 : ( frame == 255 ? 10 : 20 );
        t.temperature = frame <= 253 ? 2000 + 25 * frame : 9000;
        t.tint = 0;
        return t;
    };
    std::vector<int> draws = { 0 };
    for( int f = 248; f < 600; ++f ) draws.push_back( f );
    for( int arm = 0; arm < 2; ++arm )
    {
        const bool stampWalk = arm == 1;
        ResidencyModel head;
        ResidencyModel base;
        runInterleavedPass( curve, 600, {}, draws, 0.01, 7.0, stampWalk, head, base );
        ASSERT_EQ( 1, base.evictions );
        ASSERT_TRUE( base.resident( curve( 0 ) ) );
        ASSERT_FALSE( base.resident( curve( 1 ) ) );
        ASSERT_FALSE( base.lookup( curve( 0 ) ) ); // the next frame-0 lookup hits in the base
        if( !stampWalk )
        {
            // 5494a06f (control): T[0] evicted, the next frame-0 lookup misses.
            ASSERT_FALSE( head.resident( curve( 0 ) ) );
            ASSERT_TRUE( head.lookup( curve( 0 ) ) );
        }
        else
        {
            ASSERT_TRUE( base.keys() == head.keys() );
            ASSERT_FALSE( head.lookup( curve( 0 ) ) );
            ASSERT_TRUE( base.keys() == head.keys() );
        }
    }

    // Adversary r5 pass on afae30e5, A2, its literal input: 400 frames, keyframes f:0:(2000+25*f):0 for f=0..254 plus
    // 256:20:8350:0 (frame 255 interpolates to exposure 10), Fast Processing and normal Play, a populated stale base after a
    // contrast edit; the stale check reads 6.000 ms at frame 248, then cheap slices (0.01 ms evaluations, 0.5 ms misses) and
    // normal draws through frame 256. The walk prewarms T[0]..T[247]; the draws add 9 keys past it: one entry goes. The base
    // walked inside the frame-248 call, before frame 248's render lookup: T[0] goes and frame 248's key stays. With the start
    // reserved only by the call that keys the pass (afae30e5, control arm), frame 248's lookup ranks below the walk and its key
    // goes instead. Reserved by the deferring call (the fix), the head holds the base's set.
    const auto curveA2 = []( int frame ) {
        Tuple t;
        t.exposure = frame <= 254 ? 0 : ( frame == 255 ? 10 : 20 );
        t.temperature = frame <= 254 ? 2000 + 25 * frame : 8350;
        t.tint = 0;
        return t;
    };
    std::vector<int> drawsA2;
    for( int f = 248; f <= 256; ++f ) drawsA2.push_back( f );
    for( int arm = 0; arm < 2; ++arm )
    {
        const bool reserveAtDeferral = arm == 1;
        ResidencyModel head;
        ResidencyModel base;
        runInterleavedPass( curveA2, 400, {}, drawsA2, 0.01, 0.5, true, head, base, 6.0, reserveAtDeferral );
        ASSERT_EQ( 1, base.evictions );
        ASSERT_FALSE( base.resident( curveA2( 0 ) ) );
        ASSERT_TRUE( base.resident( curveA2( 248 ) ) );
        if( !reserveAtDeferral )
        {
            // afae30e5 (control): frame 248's key evicted, T[0] kept.
            ASSERT_TRUE( head.resident( curveA2( 0 ) ) );
            ASSERT_FALSE( head.resident( curveA2( 248 ) ) );
        }
        else
        {
            ASSERT_TRUE( base.keys() == head.keys() );
        }
    }

    // TIMING-BOUND-SWEEP-TEST-BEFORE-LEGS-1: the stale check's setup time swept from 0 to 12 ms in 0.25 ms steps (49 points, both
    // sides of the 6 ms budget) against evaluation costs 0.01/1/5.9/6.5 ms and miss costs 0.5/5/7/12 ms, on the A2 input. Below
    // the budget the call drops and slices (Drop), at or past it the call defers (Defer). With the start reserved by the
    // deferring call the head holds the base's set at every point; the afae30e5 rule loses frame 248's key at exactly the
    // points that defer.
    const double sweepEval[] = { 0.01, 1.0, 5.9, 6.5 };
    const double sweepMiss[] = { 0.5, 5.0, 7.0, 12.0 };
    int sweepPoints = 0;
    int controlDiverged = 0;
    for( int step = 0; step <= 48; ++step )
    {
        const double setupMs = 0.25 * step;
        const bool defers = dynamic_prewarm::staleBaseAction( true, true, true, setupMs, kBudgetMs, false ) == dynamic_prewarm::StaleBaseAction::Defer;
        ASSERT_EQ( setupMs >= kBudgetMs, defers );
        for( const double evalMs : sweepEval )
        {
            for( const double missMs : sweepMiss )
            {
                ResidencyModel head;
                ResidencyModel base;
                runInterleavedPass( curveA2, 400, {}, drawsA2, evalMs, missMs, true, head, base, setupMs, true );
                ASSERT_TRUE( base.keys() == head.keys() );
                ResidencyModel control;
                ResidencyModel controlBase;
                runInterleavedPass( curveA2, 400, {}, drawsA2, evalMs, missMs, true, control, controlBase, setupMs, false );
                const bool diverged = !( controlBase.keys() == control.keys() );
                ASSERT_EQ( defers, diverged );
                if( diverged ) ++controlDiverged;
                ++sweepPoints;
            }
        }
    }
    ASSERT_EQ( 49 * 16, sweepPoints );
    ASSERT_EQ( 25 * 16, controlDiverged ); // 6.00 .. 12.00 ms

    // Differential (FIX-ROUND-CLASS-SWEEP-1 item 4): generated curves (150..700 distinct walk tuples over 300..900 frames, so the
    // walk stops at the 248 cap or below it), pre-pass render lookups, a draw sequence with seeks and repeats over a pool of
    // tuples both inside and outside the walk, and evaluation / miss costs on both sides of the 6 ms budget. Once the pass has
    // completed the sliced head with walk stamps holds exactly the base's resident set, and keeps holding it over 200 further
    // render lookups. The oracle is the one-shot base run on the same model.
    uint32_t state = 0x9E3779B9u;
    const auto rnd = [&state]( uint32_t m ) {
        state = state * 1664525u + 1013904223u;
        return ( state >> 8 ) % m;
    };
    const double evalCosts[] = { 0.01, 1.0, 5.9, 6.5 };
    const double missCosts[] = { 0.5, 5.0, 7.0, 12.0 };
    int evictingCases = 0;
    int deferringCases = 0;
    for( int c = 0; c < 160; ++c )
    {
        const int frames = 300 + static_cast<int>( rnd( 601 ) );
        const int distinct = 150 + static_cast<int>( rnd( 551 ) );
        const int salt = static_cast<int>( rnd( 1000 ) );
        const auto gen = [frames, distinct, salt]( int frame ) {
            Tuple t;
            const int step = static_cast<int>( ( static_cast<long long>( frame ) * distinct ) / frames );
            t.exposure = ( step * 7 + salt ) % 401 - 200;
            t.temperature = 3000 + step * 13;
            t.tint = ( step % 11 ) - 5;
            return t;
        };
        // Render-only tuples outside the walk: a disjoint temperature range.
        const auto extra = [salt]( int i ) {
            Tuple t;
            t.exposure = salt % 50;
            t.temperature = 60000 + i;
            t.tint = 0;
            return t;
        };
        const int extraCount = static_cast<int>( rnd( 120 ) );
        const auto pooled = [&]( int code ) { return code < 0 ? extra( -code - 1 ) : gen( code ); };
        // Adversary r5 pass on afae30e5, A2: in a third of the cases the first call finds a stale base whose setup took 0..12 ms
        // (so about half of those defer before the first slice); those start from the dropped cache, with no pre-pass lookups.
        const bool staleCase = rnd( 3 ) == 0;
        const double staleSetupMs = staleCase ? 0.25 * static_cast<double>( rnd( 49 ) ) : kNoStaleSetup;
        std::vector<int> preDraws;
        const int preCount = staleCase ? 0 : static_cast<int>( rnd( 40 ) );
        for( int i = 0; i < preCount; ++i ) preDraws.push_back( rnd( 2 ) == 0 && extraCount > 0 ? -1 - static_cast<int>( rnd( static_cast<uint32_t>( extraCount ) ) ) : static_cast<int>( rnd( static_cast<uint32_t>( frames ) ) ) );
        std::vector<int> draws;
        int at = static_cast<int>( rnd( static_cast<uint32_t>( frames ) ) );
        const int drawCount = 50 + static_cast<int>( rnd( 600 ) );
        for( int i = 0; i < drawCount; ++i )
        {
            const uint32_t kind = rnd( 10 );
            if( kind == 0 ) at = static_cast<int>( rnd( static_cast<uint32_t>( frames ) ) ); // seek
            if( kind == 1 && extraCount > 0 ) draws.push_back( -1 - static_cast<int>( rnd( static_cast<uint32_t>( extraCount ) ) ) );
            else draws.push_back( at );
            at = ( at + 1 ) % frames;
        }
        const double evalMs = evalCosts[rnd( 4 )];
        const double missMs = missCosts[rnd( 4 )];
        ResidencyModel head;
        ResidencyModel base;
        runInterleavedPass( pooled, frames, preDraws, draws, evalMs, missMs, true, head, base, staleSetupMs );
        if( base.evictions > 0 ) ++evictingCases;
        if( staleSetupMs >= kBudgetMs ) ++deferringCases;
        ASSERT_TRUE( base.keys() == head.keys() );
        for( int i = 0; i < 200; ++i )
        {
            const int code = rnd( 3 ) == 0 && extraCount > 0 ? -1 - static_cast<int>( rnd( static_cast<uint32_t>( extraCount ) ) )
                                                            : static_cast<int>( rnd( static_cast<uint32_t>( frames ) ) );
            ASSERT_EQ( base.lookup( pooled( code ) ), head.lookup( pooled( code ) ) );
            ASSERT_TRUE( base.keys() == head.keys() );
        }
    }
    ASSERT_TRUE( evictingCases >= 40 ); // the sweep exercises eviction, not only the under-capacity case
    ASSERT_TRUE( deferringCases >= 10 ); // and a deferred first call
}

TEST(LookAssistDynamic, PrewarmStartReservationKeepsTheFirstDeferringCall)
{
    // Adversary r5 pass on afae30e5, A2: the logical start of a pass is the first call that wanted to start it.
    const auto u = []( unsigned long long v ) { return static_cast<uint64_t>( v ); };
    uint64_t counter = 10;
    dynamic_prewarm::WalkStampReservation r;
    r.begin( 7u, counter, kMaxTuples ); // no deferral: reserved by the keying call
    ASSERT_EQ( u( 10 ), r.stamps() );
    ASSERT_EQ( u( 10 + 248 ), counter );
    ASSERT_FALSE( r.pending() );
    r.reserveAhead( 8u, counter, kMaxTuples ); // the first deferring call of identity 8
    ASSERT_EQ( u( 258 ), r.stamps() );
    ASSERT_EQ( u( 506 ), counter );
    ASSERT_TRUE( r.pending() );
    ++counter;                                 // a render lookup in between
    r.reserveAhead( 8u, counter, kMaxTuples ); // a later deferral of the same identity keeps the first reservation
    ASSERT_EQ( u( 258 ), r.stamps() );
    ASSERT_EQ( u( 507 ), counter );
    r.begin( 8u, counter, kMaxTuples );        // the keying call takes it: the render lookup ranks above the walk
    ASSERT_EQ( u( 258 ), r.stamps() );
    ASSERT_EQ( u( 507 ), counter );
    ASSERT_FALSE( r.pending() );
    ASSERT_TRUE( dynamic_prewarm::walkStamp( r.stamps(), kMaxTuples ) < u( 507 ) );
    r.reserveAhead( 9u, counter, kMaxTuples );  // another identity replaces a pending one
    r.reserveAhead( 10u, counter, kMaxTuples );
    ASSERT_EQ( u( 755 ), r.stamps() );
    ASSERT_EQ( u( 1003 ), counter );
    r.begin( 9u, counter, kMaxTuples );         // pending for 10, not 9: reserved afresh
    ASSERT_EQ( u( 1003 ), r.stamps() );
    ASSERT_EQ( u( 1251 ), counter );
    r.reserveAhead( 11u, counter, kMaxTuples ); // an abandon drops a pending start: the next start reserves afresh
    r.drop();
    ASSERT_FALSE( r.pending() );
    r.begin( 11u, counter, kMaxTuples );
    ASSERT_EQ( u( 1499 ), r.stamps() );
    ASSERT_EQ( u( 1747 ), counter );

    // staleBaseAction over its whole input space, the elapsed setup swept from 0 to 12 ms in 0.25 ms steps across the 6 ms
    // budget: a current cache needs nothing; not playing a stale cache is always dropped and the whole pass runs (adversary r6
    // pass on 56c638c9, A1); while playing a disabled base whose generation moved defers (adversary r5 pass on afae30e5, A1)
    // and an enabled one drops unless the setup spent the budget (adversary r2 pass 3, A1). A disabled base whose generation
    // HELD since a deferral of this identity drops and walks like an enabled one (adversary r7 pass on 675a9352, A4).
    for( int step = 0; step <= 48; ++step )
    {
        const double elapsedMs = 0.25 * step;
        for( int bits = 0; bits < 16; ++bits )
        {
            const bool stale = ( bits & 1 ) != 0;
            const bool enabled = ( bits & 2 ) != 0;
            const bool playing = ( bits & 4 ) != 0;
            const bool held = ( bits & 8 ) != 0;
            dynamic_prewarm::StaleBaseAction expected = dynamic_prewarm::StaleBaseAction::None;
            if( stale )
            {
                expected = ( playing && ( ( !enabled && !held ) || elapsedMs >= kBudgetMs ) )
                               ? dynamic_prewarm::StaleBaseAction::Defer
                               : dynamic_prewarm::StaleBaseAction::Drop;
            }
            ASSERT_TRUE( expected == dynamic_prewarm::staleBaseAction( stale, enabled, playing, elapsedMs, kBudgetMs, held ) );
        }
    }
}

TEST(LookAssistDynamic, PrewarmDisabledBaseWalksWhileItsGenerationHoldsAndDefersWhenItMoves)
{
    // Adversary r5 pass on afae30e5, A1 and r2 pass 4, A1. A base that is not enabled keys the cache on the preview-invalidation
    // generation: a frame-changed draw (the sampler's refresh, a seek, the Stop redraw) moves it, an internal playback advance
    // does not. A model of MainWindow's prewarm call and render lookup with that key: gen stands for
    // computeDynamicBaseConfigDigest (the curve is fixed, so gen is the pass identity), and both lookups first drop a cache keyed
    // on another gen, as dynamicOverrideCacheEntry does. prewarm() follows prewarmDynamicGpuConfigCacheForActiveCurve: the
    // continue-only test, the completed-digest skip, dynamic_prewarm::staleBaseAction, the start reservation, one stepFrom.
    // gateDisabledBase=true is the afae30e5 rule (a disabled base never walks). baseCall() is the one-shot base. setupMs is the
    // setup time of every prewarm call (the stale decision reads it). resumeDeferredOnContinue=false is the ddc974af rule (a
    // continue-only call never keys a deferred start; adversary r6 pass on ddc974af, A1).
    struct GenModel
    {
        ResidencyModel cache;
        uint64_t cacheGen = 0;
        uint64_t epoch = 1;
        uint64_t prewarmedGen = 0;
        Slicer slicer;
        dynamic_prewarm::WalkStampReservation start;
        double setupMs = 0.0;
        Site site = Site::Draw; // the site of the next prewarm call
        bool resumeDeferredOnContinue = true;
        bool deferDisabledWhenPaused = false; // the 56c638c9 rule (adversary r6 pass on 56c638c9, A1; control arm)
        bool heldWalks = true; // false: the 675a9352 rule (a held generation still defers; adversary r7 pass on 675a9352, A4)
        bool renderSkipsCurve = false; // MLVAPP_NO_LOOK_ASSIST: render() neither drops nor looks up (dynamicLookOverrideForFrame)
        double prewarmMs = 0.0; // GUI time of the prewarm units (setup excluded)
        int prewarmBuilt = 0;
        int renderBuilt = 0;
        std::vector<PassStats> records;

        void dropIfStale( uint64_t gen )
        {
            if( !cache.entries.empty() && cacheGen != gen )
            {
                cache.entries.clear();
                ++epoch;
                prewarmedGen = 0;
            }
            cacheGen = gen;
        }
        void render( const Tuple &t, uint64_t gen )
        {
            if( renderSkipsCurve ) return;
            dropIfStale( gen );
            if( cache.lookup( t ) ) ++renderBuilt;
        }
        void prewarm( const Slicer::TupleAt &curve, int frames, uint64_t gen, bool enabled, bool mayStart, bool playing,
                      bool gateDisabledBase, double evalMs, double missMs )
        {
            const auto abandon = [this]() {
                for( const PassStats &p : slicer.reset() ) records.push_back( p );
                start.drop();
            };
            if( gateDisabledBase && !enabled )
            {
                abandon();
                return;
            }
            const bool stale = !cache.entries.empty() && cacheGen != gen;
            const bool keysDeferredStart = resumeDeferredOnContinue && slicer.deferredFor( gen );
            if( ( !mayStart && !keysDeferredStart && ( stale || !slicer.continues( gen, epoch ) ) )
             || ( prewarmedGen == gen && !cache.entries.empty() ) )
            {
                abandon();
                return;
            }
            dynamic_prewarm::StaleBaseAction action = dynamic_prewarm::staleBaseAction(
                stale, enabled, playing, setupMs, kBudgetMs, heldWalks && slicer.deferredFor( gen ) );
            if( deferDisabledWhenPaused && stale && !enabled ) action = dynamic_prewarm::StaleBaseAction::Defer;
            if( action == dynamic_prewarm::StaleBaseAction::Defer )
            {
                for( const PassStats &p : slicer.deferStart( gen, site, playing ) )
                    records.push_back( p );
                start.reserveAhead( gen, cache.counter, kMaxTuples );
                slicer.chargeDeferredCall( setupMs );
                return;
            }
            if( action == dynamic_prewarm::StaleBaseAction::Drop )
            {
                cache.entries.clear();
                ++epoch;
                prewarmedGen = 0;
            }
            if( !slicer.continues( gen, epoch ) ) start.begin( gen, cache.counter, kMaxTuples );
            double now = setupMs;
            const StepResult r = slicer.stepFrom( 0.0, gen, epoch, site, playing, frames, kMaxTuples, kBudgetMs,
                [&]( int f ) { now += evalMs; return curve( f ); },
                [&]( const Tuple &t ) {
                    dropIfStale( gen );
                    const bool built = cache.lookup( t, dynamic_prewarm::walkStamp( start.stamps(), slicer.visitedTuples() ) );
                    if( built )
                    {
                        ++prewarmBuilt;
                        now += missMs;
                    }
                    return built;
                },
                [&now]() { return now; } );
            prewarmMs += now - setupMs;
            for( const PassStats &p : r.endedPasses ) records.push_back( p );
            if( r.passComplete ) prewarmedGen = gen;
        }
        void baseCall( const Slicer::TupleAt &curve, int frames, uint64_t gen )
        {
            if( prewarmedGen == gen && !cache.entries.empty() ) return;
            Slicer s;
            double now = 0.0;
            s.step( gen, 1u, Site::Draw, false, frames, kMaxTuples, kBudgetMs, curve,
                    [&]( const Tuple &t ) { dropIfStale( gen ); return cache.lookup( t ); },
                    [&now]() { return now; } );
            prewarmedGen = gen;
        }
    };
    Tuple staticGrade;
    staticGrade.exposure = -50;
    staticGrade.temperature = 5000;
    staticGrade.tint = 0;

    // A1's literal input: 120-frame clip without Dual ISO, curve 0:0:5000:0;40:200:5000:0 (41 quantized tuples), median 20/6
    // with Fast Processing (a disabled base on the draw-site route), normal Play without edits or seeks. Before sampling, a draw
    // cached the static grade under generation 100. The sampler completion moves the generation (invalidate) and calls the
    // prewarm while playing; its refresh draw moves it again; then internal advances keep it over two laps of the clip. The base
    // walks at the refresh draw and every later draw hits. The afae30e5 gate never walks and builds each of the 41 keys inside
    // a render lookup (control arm, RED). The fix defers while the generation moves, walks once it holds, and from the second
    // lap on every render lookup hits, with the base's resident set.
    const auto curveA1 = []( int frame ) {
        Tuple t;
        t.exposure = 5 * std::min( frame, 40 );
        t.temperature = 5000;
        t.tint = 0;
        return t;
    };
    for( int arm = 0; arm < 2; ++arm )
    {
        const bool gate = arm == 0;
        GenModel head;
        GenModel base;
        head.render( staticGrade, 100 );
        base.render( staticGrade, 100 );
        head.prewarm( curveA1, 120, 101, false, true, true, gate, 0.01, 7.0 );
        base.baseCall( curveA1, 120, 101 );
        int headLap0 = 0;
        int baseLap0 = 0;
        for( int lap = 0; lap < 2; ++lap )
        {
            const int headBefore = head.renderBuilt;
            const int baseBefore = base.renderBuilt;
            for( int f = 0; f < 120; ++f )
            {
                head.prewarm( curveA1, 120, 102, false, true, true, gate, 0.01, 7.0 );
                base.baseCall( curveA1, 120, 102 );
                head.render( curveA1( f ), 102 );
                base.render( curveA1( f ), 102 );
            }
            if( lap == 0 )
            {
                headLap0 = head.renderBuilt - headBefore;
                baseLap0 = base.renderBuilt - baseBefore;
            }
            else
            {
                ASSERT_EQ( 0, head.renderBuilt - headBefore );
                ASSERT_EQ( 0, base.renderBuilt - baseBefore );
            }
        }
        ASSERT_EQ( 0, baseLap0 );
        ASSERT_EQ( 41, static_cast<int>( base.cache.entries.size() ) );
        if( gate )
        {
            ASSERT_EQ( 0, head.prewarmBuilt );
            ASSERT_EQ( static_cast<uint64_t>( 0 ), head.prewarmedGen );
            ASSERT_EQ( 41, headLap0 );
        }
        else
        {
            ASSERT_EQ( static_cast<uint64_t>( 102 ), head.prewarmedGen );
            ASSERT_TRUE( base.cache.keys() == head.cache.keys() );
            ASSERT_EQ( 1, headLap0 ); // frame 0 of the refresh draw, which deferred; the walk stays ahead of the playhead after it
            ASSERT_EQ( 40, head.prewarmBuilt );
        }
    }

    // r2 pass 4, A1's input as the counter-test (why a disabled base must not walk while its generation moves): 120 frames,
    // curve 0:0:5000:0;119:100:5000:0, Filter on, Play; every draw is frame-changed, so the generation moves before each one.
    // Routes: classic (only the sampler completion may start; draws only continue a pass in progress), with and without
    // render lookups through the cache, and the draw-site route (every draw may start, and looks up). Cache empty or holding a
    // stale entry at the completion; cheap and costly misses. Over two laps the prewarm spends at most ONE slice of work (the
    // completion's, none when the cache was stale then): no walk is started for a generation that the next draw moves. Without
    // the deferral (a disabled base walked like an enabled one) every draw-site draw would spend a slice for nothing.
    const auto curveR2 = []( int frame ) {
        Tuple t;
        const int e = static_cast<int>( std::lround( 100.0 * frame / 119.0 ) );
        t.exposure = ( ( e + 2 ) / 5 ) * 5;
        t.temperature = 5000;
        t.tint = 0;
        return t;
    };
    const double r2Miss[] = { 0.5, 7.0 };
    for( int route = 0; route < 3; ++route )
    {
        const bool drawSiteStarts = route == 2;
        const bool renderLookups = route != 0;
        for( int initialStale = 0; initialStale < 2; ++initialStale )
        {
            for( const double missMs : r2Miss )
            {
                GenModel head;
                uint64_t gen = 200;
                if( initialStale ) head.render( staticGrade, gen );
                ++gen;
                head.prewarm( curveR2, 120, gen, false, true, true, false, 0.01, missMs );
                for( int lap = 0; lap < 2; ++lap )
                {
                    for( int f = 0; f < 120; ++f )
                    {
                        ++gen;
                        if( drawSiteStarts ) head.prewarm( curveR2, 120, gen, false, true, true, false, 0.01, missMs );
                        else if( head.slicer.active() || head.slicer.deferred() ) head.prewarm( curveR2, 120, gen, false, false, true, false, 0.01, missMs );
                        if( renderLookups ) head.render( curveR2( f ), gen );
                    }
                }
                ASSERT_TRUE( head.prewarmMs <= kBudgetMs + std::max( 0.01, missMs ) + 1e-9 );
                if( initialStale ) ASSERT_EQ( 0, head.prewarmBuilt );
                else ASSERT_TRUE( head.prewarmBuilt >= 1 );
                ASSERT_EQ( static_cast<uint64_t>( 0 ), head.prewarmedGen );
                ASSERT_FALSE( head.slicer.active() );
                // Classic route: the first draw's generation is not the deferred start's, so the continuation ends it.
                if( !drawSiteStarts ) ASSERT_FALSE( head.slicer.deferred() );
            }
        }
    }

    // Adversary r6 pass on ddc974af, A1, its literal input: 120 frames, curve 0:0:5000:0;40:200:5000:0, classic CPU route (Fast
    // Processing off: draws only continue), an ENABLED base (its key is the config digest, which internal advances and the
    // sampler's refresh do not move), Play checked, a stale entry left by Contrast 0 -> 20, and the sampler's prewarm setup at
    // 6.001 ms: the call defers. The base walked inside that call and every draw hit. With the ddc974af rule (a continue-only
    // draw never keys a deferred start; control arm, RED) no classic draw ever walks and each of the 41 keys, frame 40's
    // included, is built inside a render lookup. With the fix the next draw keys the deferred start, the walk stays ahead of the
    // playhead, and every render lookup hits, with the base's resident set.
    for( int arm = 0; arm < 2; ++arm )
    {
        const bool resume = arm == 1;
        GenModel head;
        GenModel base;
        head.resumeDeferredOnContinue = resume;
        head.render( staticGrade, 499 ); // the entry of the base before Contrast 0 -> 20
        base.render( staticGrade, 499 );
        const int headBefore = head.renderBuilt;
        const int baseBefore = base.renderBuilt;
        head.setupMs = 6.001;
        head.site = Site::SampleComplete;
        head.prewarm( curveA1, 120, 500, true, true, true, false, 0.01, 7.0 );
        base.baseCall( curveA1, 120, 500 );
        ASSERT_TRUE( head.slicer.deferredFor( 500 ) );
        ASSERT_EQ( 0, head.prewarmBuilt );
        head.setupMs = 0.0;
        head.site = Site::Draw;
        bool frame40Hit = false;
        for( int f = 0; f < 120; ++f )
        {
            if( head.slicer.active() || ( resume && head.slicer.deferred() ) )
                head.prewarm( curveA1, 120, 500, true, false, true, false, 0.01, 7.0 );
            const int before = head.renderBuilt;
            head.render( curveA1( f ), 500 );
            base.render( curveA1( f ), 500 );
            if( f == 40 ) frame40Hit = head.renderBuilt == before;
        }
        ASSERT_EQ( 0, base.renderBuilt - baseBefore );
        if( !resume )
        {
            ASSERT_EQ( 0, head.prewarmBuilt );
            ASSERT_EQ( 41, head.renderBuilt - headBefore );
            ASSERT_FALSE( frame40Hit );
        }
        else
        {
            ASSERT_EQ( 0, head.renderBuilt - headBefore );
            ASSERT_TRUE( frame40Hit );
            ASSERT_EQ( static_cast<uint64_t>( 500 ), head.prewarmedGen );
            ASSERT_TRUE( base.cache.keys() == head.cache.keys() );
            // Adversary r6 pass on ddc974af, A2: the record of that pass names the call that started it (the sampler
            // completion) and counts its 6.001 ms as a slice.
            ASSERT_EQ( static_cast<size_t>( 1 ), head.records.size() );
            ASSERT_TRUE( head.records[0].done );
            ASSERT_TRUE( head.records[0].site == Site::SampleComplete );
            ASSERT_TRUE( head.records[0].totalMs >= 6.001 );
            ASSERT_TRUE( head.records[0].maxSliceMs >= 6.001 );
            ASSERT_EQ( 41, head.records[0].tuples );
            ASSERT_EQ( 41, head.records[0].built );
        }
    }

    // Adversary r6 pass on 56c638c9, A1, its literal input: PAUSED, classic route, Filter on (a disabled base), Fast Processing
    // off, an old dynamic entry present (Dynamic toggled off and on), the sampler lands 0:0:5000:0;40:200:5000:0 over 120 frames:
    // the stale decision gets (true, false, false, 1.0, 6.0). The base walked all 41 tuples inside that call; not playing, so
    // does the fix (Drop, one full pass, as before). The 56c638c9 rule deferred it (control arm, RED): no walk, and the sampler
    // refresh moves the generation so the classic draw ends the deferred start.
    ASSERT_TRUE( dynamic_prewarm::staleBaseAction( true, false, false, 1.0, 6.0, false ) == dynamic_prewarm::StaleBaseAction::Drop );
    for( int arm = 0; arm < 2; ++arm )
    {
        const bool fixed = arm == 1;
        GenModel head;
        GenModel base;
        head.deferDisabledWhenPaused = !fixed;
        head.render( staticGrade, 700 ); // the old dynamic entry
        base.render( staticGrade, 700 );
        head.setupMs = 1.0;
        head.site = Site::SampleComplete;
        head.prewarm( curveA1, 120, 701, false, true, false, false, 0.01, 7.0 );
        base.baseCall( curveA1, 120, 701 );
        if( fixed )
        {
            ASSERT_EQ( 41, head.prewarmBuilt );
            ASSERT_EQ( static_cast<uint64_t>( 701 ), head.prewarmedGen );
            ASSERT_TRUE( base.cache.keys() == head.cache.keys() );
            ASSERT_FALSE( head.slicer.active() );
            ASSERT_FALSE( head.slicer.deferred() );
            ASSERT_EQ( static_cast<size_t>( 1 ), head.records.size() );
            ASSERT_TRUE( head.records[0].done );
            ASSERT_FALSE( head.records[0].playing );
            ASSERT_EQ( 1, head.records[0].slices );
        }
        else
        {
            ASSERT_EQ( 0, head.prewarmBuilt );
            ASSERT_TRUE( head.slicer.deferredFor( 701 ) );
            head.setupMs = 0.0;
            head.site = Site::Draw;
            head.prewarm( curveA1, 120, 702, false, false, false, false, 0.01, 7.0 ); // the refresh draw: continue-only
            ASSERT_FALSE( head.slicer.deferred() );
            ASSERT_EQ( 0, head.prewarmBuilt );
        }
    }

    // Adversary r7 pass on 675a9352, A4, its literal input: MLVAPP_NO_LOOK_ASSIST=1 (the render path never looks the curve up,
    // so it never drops a stale entry), Fast Processing on, Filter on (a disabled base), a saved dynamic receipt with curve
    // 0:0:5000:0;40:200:5000:0 over 120 frames. A prewarm inserted entries at generation 800, one seek moved it to 801, then
    // Play with no further edits: every draw-site call sees generation 801 and the cache keyed on 800. The base's first prewarm
    // lookup dropped the stale entries and walked all 41 tuples. The 675a9352 rule deferred on every call for the same stable
    // generation (control arm, RED): no walk ever. With the fix the first call defers (the generation might still be moving),
    // the next one at the same generation drops and walks, sliced, to the base's resident set.
    for( int arm = 0; arm < 2; ++arm )
    {
        const bool fixed = arm == 1;
        GenModel head;
        GenModel base;
        head.heldWalks = fixed;
        head.prewarm( curveA1, 120, 800, false, true, false, false, 0.01, 7.0 ); // the earlier paused prewarm at 800
        base.baseCall( curveA1, 120, 800 );
        ASSERT_EQ( 41, static_cast<int>( head.cache.entries.size() ) );
        head.renderSkipsCurve = true;
        base.renderSkipsCurve = true;
        head.records.clear();
        const int builtBefore = head.prewarmBuilt;
        int deferringCalls = 0;
        for( int lap = 0; lap < 2; ++lap )
        {
            for( int f = 0; f < 120; ++f )
            {
                if( head.slicer.deferred() && !head.slicer.active() ) ++deferringCalls;
                head.prewarm( curveA1, 120, 801, false, true, true, false, 0.01, 7.0 );
                base.baseCall( curveA1, 120, 801 );
                head.render( curveA1( f ), 801 );
                base.render( curveA1( f ), 801 );
            }
        }
        ASSERT_EQ( static_cast<uint64_t>( 801 ), base.prewarmedGen );
        if( fixed )
        {
            ASSERT_EQ( static_cast<uint64_t>( 801 ), head.prewarmedGen );
            ASSERT_EQ( 41, head.prewarmBuilt - builtBefore );
            ASSERT_TRUE( base.cache.keys() == head.cache.keys() );
            ASSERT_EQ( 1, deferringCalls ); // only the second call found a deferred start (and keyed it)
            ASSERT_FALSE( head.slicer.deferred() );
            ASSERT_EQ( static_cast<size_t>( 1 ), head.records.size() );
            ASSERT_TRUE( head.records[0].done );
            ASSERT_EQ( 41, head.records[0].built );
        }
        else
        {
            ASSERT_EQ( static_cast<uint64_t>( 800 ), head.prewarmedGen ); // never re-prewarmed for 801: the stale walk stays
            ASSERT_EQ( 0, head.prewarmBuilt - builtBefore );
            ASSERT_TRUE( head.slicer.deferredFor( 801 ) );
            ASSERT_EQ( 41, static_cast<int>( head.cache.entries.size() ) ); // still the stale generation-800 entries
        }
    }
}

TEST(LookAssistDynamic, PrewarmDeferredStartIsTheRecordedStartOfItsPass)
{
    // Adversary r6 pass on ddc974af, A2, its literal input: a supported dynamic clip with a stale entry, Fast Processing on, the
    // SampleComplete call's setup takes 30.000 ms (it defers), a later Draw completes the walk in 0.500 ms. The pass record names
    // the sampler completion and its total includes the 30 ms; before the fix it said draw and 0.500 ms (control arm below).
    const auto walk = []( int frame ) {
        Tuple t;
        t.exposure = 5 * frame;
        t.temperature = 5000;
        t.tint = 0;
        return t;
    };
    double now = 0.0;
    const Slicer::Clock clock = [&now]() { return now; };
    const Slicer::Build build = [&now]( const Tuple & ) { now += 0.25; return true; };
    // One deferring call as MainWindow makes it: deferStart, then its whole GUI time charged just before it returns.
    const auto deferCall = []( Slicer &s, uint64_t digest, Site site, bool playing, double callMs ) {
        dynamic_prewarm::EndedPasses ended = s.deferStart( digest, site, playing );
        s.chargeDeferredCall( callMs );
        return ended;
    };
    for( int arm = 0; arm < 2; ++arm )
    {
        const bool fixed = arm == 1;
        Slicer s;
        if( fixed ) ASSERT_TRUE( deferCall( s, 0xA2u, Site::SampleComplete, true, 30.0 ).empty() );
        else ASSERT_TRUE( s.reset().empty() ); // ddc974af: the deferring call only reset the slicer
        ASSERT_FALSE( s.active() );
        ASSERT_EQ( fixed, s.deferredFor( 0xA2u ) );
        ASSERT_FALSE( s.deferredFor( 0xA3u ) );
        now = 100.0;
        const StepResult r = s.stepFrom( now, 0xA2u, 2u, Site::Draw, true, 2, kMaxTuples, kBudgetMs, walk, build, clock );
        ASSERT_TRUE( r.passComplete );
        ASSERT_FALSE( s.deferred() );
        ASSERT_EQ( static_cast<size_t>( 1 ), r.endedPasses.size() );
        const PassStats &p = r.endedPasses[0];
        ASSERT_TRUE( p.done );
        ASSERT_EQ( 2, p.tuples );
        ASSERT_EQ( 2, p.built );
        if( fixed )
        {
            ASSERT_TRUE( p.site == Site::SampleComplete );
            ASSERT_EQ( 2, p.slices );
            ASSERT_TRUE( std::fabs( p.totalMs - 30.5 ) < 1e-9 );
            ASSERT_TRUE( std::fabs( p.maxSliceMs - 30.0 ) < 1e-9 );
            ASSERT_TRUE( p.playing );
        }
        else
        {
            ASSERT_TRUE( p.site == Site::Draw );
            ASSERT_TRUE( std::fabs( p.totalMs - 0.5 ) < 1e-9 );
        }
    }

    // Later deferrals of the same identity add their calls; the first one's site stays.
    {
        Slicer s;
        ASSERT_TRUE( deferCall( s, 7u, Site::SampleComplete, true, 30.0 ).empty() );
        ASSERT_TRUE( deferCall( s, 7u, Site::Draw, true, 7.0 ).empty() );
        now = 0.0;
        const StepResult r = s.stepFrom( now, 7u, 1u, Site::Draw, false, 1, kMaxTuples, kBudgetMs, walk, build, clock );
        ASSERT_TRUE( r.passComplete );
        ASSERT_TRUE( r.endedPasses[0].site == Site::SampleComplete );
        ASSERT_EQ( 3, r.endedPasses[0].slices );
        ASSERT_TRUE( std::fabs( r.endedPasses[0].totalMs - 37.25 ) < 1e-9 );
        ASSERT_TRUE( std::fabs( r.endedPasses[0].maxSliceMs - 30.0 ) < 1e-9 );
    }
    // A deferred start that never keys is not lost: another identity's deferral, a step keying another identity, or a reset
    // ends it with a done=0 record carrying its calls; deferring ends a pass in progress too.
    {
        Slicer s;
        ASSERT_TRUE( deferCall( s, 1u, Site::SampleComplete, true, 30.0 ).empty() );
        dynamic_prewarm::EndedPasses ended = deferCall( s, 2u, Site::Draw, true, 1.0 );
        ASSERT_EQ( static_cast<size_t>( 1 ), ended.size() );
        ASSERT_FALSE( ended[0].done );
        ASSERT_TRUE( ended[0].site == Site::SampleComplete );
        ASSERT_EQ( 1, ended[0].slices );
        ASSERT_TRUE( std::fabs( ended[0].totalMs - 30.0 ) < 1e-9 );
        now = 0.0;
        const StepResult r = s.stepFrom( now, 3u, 1u, Site::Draw, true, 600, kMaxTuples, kBudgetMs, walk, build, clock );
        ASSERT_FALSE( r.passComplete );
        ASSERT_EQ( static_cast<size_t>( 1 ), r.endedPasses.size() );
        ASSERT_FALSE( r.endedPasses[0].done );
        ASSERT_TRUE( std::fabs( r.endedPasses[0].totalMs - 1.0 ) < 1e-9 );
        ASSERT_TRUE( s.active() );
        ended = deferCall( s, 4u, Site::Draw, true, 2.0 ); // ends the pass in progress (3)
        ASSERT_EQ( static_cast<size_t>( 1 ), ended.size() );
        ASSERT_FALSE( ended[0].done );
        ASSERT_FALSE( s.active() );
        ended = s.reset();
        ASSERT_EQ( static_cast<size_t>( 1 ), ended.size() );
        ASSERT_FALSE( ended[0].done );
        ASSERT_TRUE( std::fabs( ended[0].totalMs - 2.0 ) < 1e-9 );
        ASSERT_FALSE( s.deferred() );
        ASSERT_TRUE( s.reset().empty() );
        s.chargeDeferredCall( 5.0 ); // no deferred start: nothing to charge
        ASSERT_TRUE( s.reset().empty() );
    }
    // Adversary r6 pass on 56c638c9, A3, its literal input: playing, a stale enabled base, an old cursor active; the call's
    // elapsed sample (the stale decision) reads 6.001 ms, ending the cursor and reserving take 2.000 ms more, then a 0.500 ms
    // finishing slice. The record must report total_ms=8.501 and max_slice_ms=8.001. Charging at the sample (56c638c9, control
    // arm) reports 6.501 and 6.001.
    for( int arm = 0; arm < 2; ++arm )
    {
        const bool fixed = arm == 1;
        Slicer s;
        now = 0.0;
        ASSERT_FALSE( s.stepFrom( now, 9u, 1u, Site::Draw, true, 600, kMaxTuples, kBudgetMs, walk, build, clock ).passComplete );
        ASSERT_TRUE( s.active() );
        const double callStart = 1000.0;
        now = callStart + 6.001;                        // the stale decision's sample
        const double sampled = now - callStart;
        ASSERT_EQ( static_cast<size_t>( 1 ), s.deferStart( 10u, Site::Draw, true ).size() ); // ends the old cursor
        now += 2.0;                                     // ending the cursor, logging, reserving
        s.chargeDeferredCall( fixed ? now - callStart : sampled );
        now = 2000.0;
        const StepResult r = s.stepFrom( now, 10u, 2u, Site::Draw, true, 2, kMaxTuples, kBudgetMs, walk, build, clock );
        ASSERT_TRUE( r.passComplete );
        ASSERT_EQ( static_cast<size_t>( 1 ), r.endedPasses.size() );
        const double expectTotal = fixed ? 8.501 : 6.501;
        const double expectMax = fixed ? 8.001 : 6.001;
        ASSERT_TRUE( std::fabs( r.endedPasses[0].totalMs - expectTotal ) < 1e-6 );
        ASSERT_TRUE( std::fabs( r.endedPasses[0].maxSliceMs - expectMax ) < 1e-6 );
    }
}

TEST(LookAssistDynamic, PrewarmRecordsPastTheBoundAreFoldedNotLost)
{
    // Adversary r5 pass on 5494a06f, A3, its literal shape: 65 passes end while Play is checked (each draw can end one). On
    // 5494a06f the 65th was dropped with only a count. The first 64 stay individual records; every later pass is folded into
    // the overflow aggregate: count, completed count, sums of tuples / built / slices / total_ms, largest max_slice_ms, playing.
    const auto pass = []( int i ) {
        PassStats p;
        p.site = ( i % 3 ) == 0 ? Site::SampleComplete : Site::Draw;
        p.playing = ( i % 5 ) != 0;
        p.tuples = 1 + i % 248;
        p.built = i % 17;
        p.slices = 1 + i % 9;
        p.totalMs = 0.25 * ( i % 40 );     // multiples of 0.25: exact sums
        p.maxSliceMs = 0.125 * ( i % 61 );
        p.done = ( i % 4 ) == 0;
        return p;
    };
    {
        dynamic_prewarm::DeferredRecords d;
        ASSERT_TRUE( d.empty() );
        for( int i = 0; i < 65; ++i ) d.add( pass( i ) );
        ASSERT_FALSE( d.empty() );
        ASSERT_EQ( static_cast<size_t>( 64 ), d.records.size() );
        ASSERT_EQ( 1, d.overflowCount );
        ASSERT_EQ( pass( 64 ).tuples, d.overflow.tuples );
        ASSERT_EQ( pass( 64 ).built, d.overflow.built );
        ASSERT_EQ( pass( 64 ).slices, d.overflow.slices );
        ASSERT_TRUE( pass( 64 ).totalMs == d.overflow.totalMs );
        ASSERT_TRUE( pass( 64 ).maxSliceMs == d.overflow.maxSliceMs );
        ASSERT_EQ( pass( 64 ).done ? 1 : 0, d.overflowDone );
    }
    // Property over 0..400 passes against an exact oracle (sums of exactly representable values).
    for( int n = 0; n <= 400; ++n )
    {
        dynamic_prewarm::DeferredRecords d;
        for( int i = 0; i < n; ++i ) d.add( pass( i ) );
        const int kept = std::min( n, 64 );
        ASSERT_EQ( static_cast<size_t>( kept ), d.records.size() );
        for( int i = 0; i < kept; ++i )
        {
            ASSERT_EQ( pass( i ).tuples, d.records[static_cast<size_t>( i )].tuples );
            ASSERT_EQ( pass( i ).built, d.records[static_cast<size_t>( i )].built );
            ASSERT_TRUE( pass( i ).totalMs == d.records[static_cast<size_t>( i )].totalMs );
        }
        int tuples = 0, built = 0, slices = 0, done = 0;
        double totalMs = 0.0, maxSliceMs = 0.0;
        bool playing = false;
        for( int i = kept; i < n; ++i )
        {
            tuples += pass( i ).tuples;
            built += pass( i ).built;
            slices += pass( i ).slices;
            done += pass( i ).done ? 1 : 0;
            totalMs += pass( i ).totalMs;
            maxSliceMs = std::max( maxSliceMs, pass( i ).maxSliceMs );
            playing = playing || pass( i ).playing;
        }
        ASSERT_EQ( n - kept, d.overflowCount );
        ASSERT_EQ( done, d.overflowDone );
        if( n > kept )
        {
            ASSERT_EQ( tuples, d.overflow.tuples );
            ASSERT_EQ( built, d.overflow.built );
            ASSERT_EQ( slices, d.overflow.slices );
            ASSERT_TRUE( totalMs == d.overflow.totalMs );
            ASSERT_TRUE( maxSliceMs == d.overflow.maxSliceMs );
            ASSERT_EQ( playing, d.overflow.playing );
        }
        ASSERT_EQ( n == 0, d.empty() );
    }
}

TEST(LookAssistDynamic, PrewarmRecordFlushMakesAndFreesNoList)
{
    // Adversary r8 pass on d9bc76b5, A1, its literal input reduced to the lists: Play unchecked, the pending list empty, a pass
    // completes and MainWindow logs it (flush, add, flush). d9bc76b5 made a fresh DeferredRecords in each flush (reserving its
    // bound) and freed the outgoing one. Through DeferredRecordWriter the two buffers made at construction are the only ones,
    // over any sequence of paused logs, playing waits with overflow, and flushes; every record is written once, in order.
    dynamic_prewarm::DeferredRecords pending;
    dynamic_prewarm::DeferredRecordWriter writer;
    const PassStats *bufferA = pending.records.data();
    const PassStats *bufferB = writer.spare.records.data();
    ASSERT_TRUE( bufferA != nullptr && bufferB != nullptr && bufferA != bufferB );
    const auto buffersKept = [&]() {
        const PassStats *p = pending.records.data();
        const PassStats *s = writer.spare.records.data();
        return ( ( p == bufferA && s == bufferB ) || ( p == bufferB && s == bufferA ) )
            && pending.records.capacity() >= dynamic_prewarm::DeferredRecords::kMaxRecords
            && writer.spare.records.capacity() >= dynamic_prewarm::DeferredRecords::kMaxRecords;
    };
    std::vector<int> written;      // the tuples field carries a sequence number
    std::vector<int> overflowCounts;
    // CPU-S1-FS-PLAY-FREEZE-940MS-2 r1: the callbacks report the sink took the line (sol r9 A1; the failure paths are pinned in
    // test_look_assist_dynamic_prewarm_completion.cpp).
    const auto writeRecord = [&written]( const PassStats &p ) { written.push_back( p.tuples ); return true; };
    const auto writeOverflow = [&overflowCounts]( const dynamic_prewarm::DeferredRecords &w ) {
        overflowCounts.push_back( w.overflowCount );
        return true;
    };
    const auto record = []( int seq ) {
        PassStats p;
        p.tuples = seq;
        p.done = true;
        return p;
    };
    // The literal case: paused completion.
    writer.flush( pending, writeRecord, writeOverflow );
    pending.add( record( 0 ) );
    writer.flush( pending, writeRecord, writeOverflow );
    ASSERT_TRUE( written == std::vector<int>{ 0 } );
    ASSERT_TRUE( pending.empty() );
    ASSERT_TRUE( writer.spare.empty() );
    ASSERT_TRUE( buffersKept() );
    // A sequence of playing waits (0..80 records, past the bound folds) each followed by a paused flush.
    int seq = 1;
    for( int round = 0; round < 40; ++round )
    {
        const int n = ( round * 37 ) % 81;
        written.clear();
        overflowCounts.clear();
        const int first = seq;
        for( int i = 0; i < n; ++i ) pending.add( record( seq++ ) );
        writer.flush( pending, writeRecord, writeOverflow );
        const int kept = std::min( n, static_cast<int>( dynamic_prewarm::DeferredRecords::kMaxRecords ) );
        ASSERT_EQ( static_cast<size_t>( kept ), written.size() );
        for( int i = 0; i < kept; ++i ) ASSERT_EQ( first + i, written[static_cast<size_t>( i )] );
        ASSERT_EQ( n > kept ? static_cast<size_t>( 1 ) : static_cast<size_t>( 0 ), overflowCounts.size() );
        if( n > kept ) ASSERT_EQ( n - kept, overflowCounts[0] );
        ASSERT_TRUE( pending.empty() );
        ASSERT_TRUE( writer.spare.empty() );
        ASSERT_TRUE( buffersKept() );
    }
    // A record that ends while the records are written waits for the next flush; a flush started meanwhile does nothing.
    written.clear();
    pending.add( record( 1000 ) );
    bool reentered = false;
    writer.flush( pending,
                  [&]( const PassStats &p ) {
                      written.push_back( p.tuples );
                      if( !reentered )
                      {
                          reentered = true;
                          pending.add( record( 1001 ) );
                          writer.flush( pending, writeRecord, writeOverflow );
                      }
                      return true;
                  },
                  writeOverflow );
    ASSERT_TRUE( written == std::vector<int>{ 1000 } );
    ASSERT_FALSE( pending.empty() );
    writer.flush( pending, writeRecord, writeOverflow );
    ASSERT_TRUE( ( written == std::vector<int>{ 1000, 1001 } ) );
    ASSERT_TRUE( pending.empty() );
    ASSERT_TRUE( buffersKept() );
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
