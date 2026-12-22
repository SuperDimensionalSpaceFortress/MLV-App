// CPU-S1-FS-PLAY-FREEZE-940MS-1 r7 (adversary r7 pass on 675a9352, A2): completing a pass is a unit of the slice. It frees the
// visited set (up to the tuple cap) and hands the record over; while playing it may start only before the deadline, like a frame
// evaluation or an entry build. A walk that ended past the deadline is completed by the next call, which counts as a slice.
// This file uses only the Slicer API the 675a9352 header already had (step, stepFrom, reset, deferStart, active, StepResult,
// PassStats), so it compiles against that header too: there it fails (the RED in the r7 run dir). r8 (adversary r7 pass on
// fb2ba9ed, A1): the ended-pass lists own no heap storage; that test compiles against the a1be4705 header and fails there.
#include "../common/minitest.h"

#include "DynamicGpuConfigPrewarmSlicer.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <functional>
#include <memory>
#include <new>
#include <string>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

using dynamic_prewarm::PassStats;
using dynamic_prewarm::Site;
using dynamic_prewarm::Slicer;
using dynamic_prewarm::StepResult;
using dynamic_prewarm::Tuple;

namespace
{

constexpr double kCompletionBudgetMs = 6.0;

Tuple distinctTuple( int index )
{
    Tuple t;
    t.exposure = index * 5;
    t.temperature = 5000;
    t.tint = 0;
    return t;
}

} // namespace

TEST(LookAssistDynamic, PrewarmCompletionPastTheDeadlineWaitsForTheNextCall)
{
    // A2's literal input: playing, 248 distinct tuples (the cap), the first 247 builds free, the last build admitted at
    // 5.999 ms (the call's setup spent 5.999 ms of the 6 ms budget) and taking 1.000 ms. The walk ends at 6.999 ms. 675a9352
    // completed the pass there anyway (freeing 248 keys and handing over the record after its last sample); the fix leaves the
    // completion to the next call.
    const size_t cap = 248;
    const int frames = 248;
    Slicer slicer;
    double nowMs = 5.999; // the caller's entry was at 0
    int builds = 0;
    const Slicer::Clock clock = [&nowMs]() { return nowMs; };
    const Slicer::TupleAt tupleAt = []( int frame ) { return distinctTuple( frame ); };
    const Slicer::Build build = [&nowMs, &builds]( const Tuple & ) {
        ++builds;
        if( builds == 248 ) nowMs += 1.0;
        return true;
    };
    const StepResult first = slicer.stepFrom( 0.0, 0xA2A2u, 1u, Site::Draw, true, frames, cap, kCompletionBudgetMs, tupleAt,
                                              build, clock );
    ASSERT_EQ( 248, builds );
    ASSERT_FALSE( first.passComplete );
    ASSERT_TRUE( first.endedPasses.empty() );
    ASSERT_TRUE( slicer.active() );
    // The next call (cheap setup) completes the pass first: no build, one more slice, the record whole.
    const double secondStart = nowMs;
    const StepResult second = slicer.stepFrom( secondStart, 0xA2A2u, 1u, Site::Draw, true, frames, cap, kCompletionBudgetMs,
                                               tupleAt, build, clock );
    ASSERT_EQ( 248, builds );
    ASSERT_TRUE( second.passComplete );
    ASSERT_FALSE( slicer.active() );
    ASSERT_EQ( static_cast<size_t>( 1 ), second.endedPasses.size() );
    const PassStats &rec = second.endedPasses[0];
    ASSERT_TRUE( rec.done );
    ASSERT_TRUE( rec.playing );
    ASSERT_EQ( 248, rec.tuples );
    ASSERT_EQ( 248, rec.built );
    ASSERT_EQ( 2, rec.slices );
    ASSERT_NEAR( 6.999, rec.totalMs, 1e-9 );
    ASSERT_NEAR( 6.999, rec.maxSliceMs, 1e-9 );
    // Not playing, the same walk completes in its one call, as before.
    Slicer paused;
    nowMs = 5.999;
    builds = 0;
    const StepResult whole = paused.stepFrom( 0.0, 0xA2A3u, 1u, Site::Draw, false, frames, cap, kCompletionBudgetMs, tupleAt,
                                              build, clock );
    ASSERT_TRUE( whole.passComplete );
    ASSERT_EQ( 1, whole.endedPasses[0].slices );
}

TEST(LookAssistDynamic, PrewarmCompletionStartsBeforeTheDeadlineAcrossTheSetupBuildAndEvaluationSweep)
{
    // TIMING-BOUND sweep (fake clock, no real sleeps). Inputs: the first call's setup from 0 to 8 ms in 0.25 ms steps (33
    // points across the 6 ms deadline; later calls have none), a build of 0.25, 1, 1.75, 4 or 7 ms (7 is past the whole budget),
    // a frame evaluation of 0 or 0.01 ms, 1, 3 or 8 distinct tuples, each on one frame (the walk ends at the last build) or on
    // two (a trailing repeat frame is the last unit). 1980 points. Playing, every call:
    //   - a call that completes the pass ended its walk before the deadline (the completion unit started inside the budget);
    //     the fake clock does not advance during the completion, so that is the clock at return;
    //   - a call returns within max(setup, budget + its largest unit) of its entry;
    //   - every call is a slice of the pass (a completion-only call did a unit), and the built tuples are the walk's, in order.
    // The 675a9352 header completes in the call whose walk ended past the deadline: the first property fails there.
    const double builds[] = { 0.25, 1.0, 1.75, 4.0, 7.0 };
    const double evals[] = { 0.0, 0.01 };
    const int tupleCounts[] = { 1, 3, 8 };
    int points = 0;
    int completionsPastDeadline = 0;
    for( int setupStep = 0; setupStep <= 32; ++setupStep )
    {
        const double setupMs = 0.25 * setupStep;
        for( const double buildMs : builds )
        {
            for( const double evalMs : evals )
            {
                for( int pointIdx = 0; pointIdx < 6; ++pointIdx )
                {
                    const int tuples = tupleCounts[pointIdx % 3];
                    const int framesPerTuple = pointIdx < 3 ? 1 : 2;
                    ++points;
                    const int frames = framesPerTuple * tuples;
                    Slicer slicer;
                    double nowMs = 0.0;
                    std::vector<int> built;
                    const Slicer::Clock clock = [&nowMs]() { return nowMs; };
                    const Slicer::TupleAt tupleAt = [&nowMs, evalMs, framesPerTuple]( int frame ) {
                        nowMs += evalMs;
                        return distinctTuple( frame / framesPerTuple );
                    };
                    const Slicer::Build build = [&nowMs, &built, buildMs]( const Tuple &t ) {
                        nowMs += buildMs;
                        built.push_back( t.exposure / 5 );
                        return true;
                    };
                    int calls = 0;
                    bool complete = false;
                    std::vector<PassStats> ended;
                    while( !complete && calls < 1000 )
                    {
                        const double callStart = nowMs;
                        const double callSetup = calls == 0 ? setupMs : 0.0;
                        nowMs += callSetup;
                        const StepResult r = slicer.stepFrom( callStart, 0xC0DEu, 1u, Site::Draw, true, frames, 256u,
                                                              kCompletionBudgetMs, tupleAt, build, clock );
                        const double callMs = nowMs - callStart;
                        const double largestUnit = buildMs > evalMs ? buildMs : evalMs;
                        const double bound = callSetup >= kCompletionBudgetMs ? callSetup : kCompletionBudgetMs + largestUnit;
                        ASSERT_TRUE( callMs <= bound + 1e-9 );
                        if( r.passComplete && callMs >= kCompletionBudgetMs ) ++completionsPastDeadline;
                        complete = r.passComplete;
                        ended.insert( ended.end(), r.endedPasses.begin(), r.endedPasses.end() );
                        ++calls;
                    }
                    ASSERT_TRUE( complete );
                    ASSERT_EQ( static_cast<size_t>( 1 ), ended.size() );
                    ASSERT_TRUE( ended[0].done );
                    ASSERT_EQ( calls, ended[0].slices );
                    ASSERT_EQ( tuples, ended[0].tuples );
                    ASSERT_EQ( static_cast<size_t>( tuples ), built.size() );
                    for( int i = 0; i < tuples; ++i )
                    {
                        ASSERT_EQ( i, built[static_cast<size_t>( i )] );
                    }
                }
            }
        }
    }
    ASSERT_EQ( 1980, points );
    ASSERT_EQ( 0, completionsPastDeadline );
}

TEST(LookAssistDynamic, PrewarmDeferredRecordAppendNeverAllocates)
{
    // Adversary r7 pass on 4e735d78, A2, its literal input: the first completed pass after a paused flush, Play checked. The
    // flush swapped a NEW list into the member (MainWindow::flushDynamicGpuConfigPrewarmRecords), and 4e735d78 reserved the
    // bound on the first add, after the completing slice's last clock sample. The list must hold its whole bound from the
    // moment it is made, so every add up to the bound is a copy into storage that never moves.
    dynamic_prewarm::DeferredRecords member;
    ASSERT_TRUE( member.records.capacity() >= dynamic_prewarm::DeferredRecords::kMaxRecords );
    PassStats p;
    p.done = true;
    member.add( p );
    {
        dynamic_prewarm::DeferredRecords waiting; // the flush's swap
        std::swap( waiting, member );
        ASSERT_EQ( static_cast<size_t>( 1 ), waiting.records.size() );
    }
    ASSERT_TRUE( member.empty() );
    ASSERT_TRUE( member.records.capacity() >= dynamic_prewarm::DeferredRecords::kMaxRecords );
    member.add( p );
    const PassStats *storage = member.records.data();
    for( size_t i = 1; i < dynamic_prewarm::DeferredRecords::kMaxRecords; ++i )
    {
        member.add( p );
        ASSERT_TRUE( member.records.data() == storage );
    }
    member.add( p ); // past the bound: folded, no growth
    ASSERT_EQ( static_cast<size_t>( dynamic_prewarm::DeferredRecords::kMaxRecords ), member.records.size() );
    ASSERT_TRUE( member.records.data() == storage );
    ASSERT_EQ( 1, member.overflowCount );
}

TEST(LookAssistDynamic, PrewarmEndedPassListsOwnNoHeapStorage)
{
    // Adversary r7 pass on fb2ba9ed, A1, its literal input: playing, 248 distinct tuples, the final build admitted at 5.999 ms
    // and lasting 1.000 ms (the walk ends at 6.999 ms, the call's last clock sample), then the caller destroys the call's
    // result. Also reset() and deferStart() with one active pass that has done work. fb2ba9ed returned heap vectors from all
    // three: the result's free, and the reset/defer allocation and free, ran after the last sample, outside the slice's bound.
    // The ended-pass list of every one of them must own no heap storage: trivially copyable and trivially destructible (making,
    // copying and destroying it allocates and frees nothing), with room for the most records one call can end.
    using ResetList = decltype( std::declval<Slicer &>().reset() );
    using DeferList = decltype( std::declval<Slicer &>().deferStart( 0u, Site::Draw, true ) );
    ASSERT_TRUE( std::is_trivially_destructible<StepResult>::value );
    ASSERT_TRUE( std::is_trivially_copyable<StepResult>::value );
    ASSERT_TRUE( std::is_trivially_destructible<ResetList>::value );
    ASSERT_TRUE( std::is_trivially_copyable<ResetList>::value );
    ASSERT_TRUE( std::is_trivially_destructible<DeferList>::value );
    ASSERT_TRUE( std::is_trivially_copyable<DeferList>::value );

    // The literal walk: the final build at 5.999 ms lasting 1.000 ms. The walk ended past the deadline, so the completion waits
    // (r7 rule); the next call completes it and its result carries the one record.
    const size_t cap = 248;
    const int frames = 248;
    double nowMs = 5.999;
    int builds = 0;
    const Slicer::Clock clock = [&nowMs]() { return nowMs; };
    const Slicer::TupleAt tupleAt = []( int frame ) { return distinctTuple( frame ); };
    const Slicer::Build build = [&nowMs, &builds]( const Tuple & ) {
        ++builds;
        if( builds == 248 ) nowMs += 1.0;
        return true;
    };
    Slicer slicer;
    ASSERT_TRUE( slicer.stepFrom( 0.0, 0xA1A1u, 1u, Site::Draw, true, frames, cap, kCompletionBudgetMs, tupleAt, build,
                                  clock ).endedPasses.empty() );
    const StepResult completing = slicer.stepFrom( nowMs, 0xA1A1u, 1u, Site::Draw, true, frames, cap, kCompletionBudgetMs,
                                                   tupleAt, build, clock );
    ASSERT_TRUE( completing.passComplete );
    ASSERT_EQ( static_cast<size_t>( 1 ), completing.endedPasses.size() );
    ASSERT_TRUE( completing.endedPasses[0].done );

    // reset() and deferStart() with one active pass that has done work: one done=0 record each.
    Slicer resetSlicer;
    nowMs = 0.0;
    builds = 0;
    ASSERT_FALSE( resetSlicer.stepFrom( 0.0, 0xA1A2u, 1u, Site::Draw, true, frames, cap, kCompletionBudgetMs, tupleAt,
                                        [&nowMs]( const Tuple & ) { nowMs += 4.0; return true; }, clock ).passComplete );
    const ResetList resetEnded = resetSlicer.reset();
    ASSERT_EQ( static_cast<size_t>( 1 ), resetEnded.size() );
    ASSERT_FALSE( resetEnded[0].done );
    ASSERT_EQ( 1, resetEnded[0].slices );

    Slicer deferSlicer;
    nowMs = 0.0;
    ASSERT_FALSE( deferSlicer.stepFrom( 0.0, 0xA1A3u, 1u, Site::Draw, true, frames, cap, kCompletionBudgetMs, tupleAt,
                                        [&nowMs]( const Tuple & ) { nowMs += 4.0; return true; }, clock ).passComplete );
    const DeferList deferEnded = deferSlicer.deferStart( 0xA1A4u, Site::Draw, true );
    ASSERT_EQ( static_cast<size_t>( 1 ), deferEnded.size() );
    ASSERT_FALSE( deferEnded[0].done );
    // ... and the deferred start, ended by a call of another identity that completes in the same call (not playing): two
    // records, the deferred start's first, both in the one result.
    const StepResult other = deferSlicer.stepFrom( 0.0, 0xA1A5u, 1u, Site::Draw, false, 3, cap, kCompletionBudgetMs, tupleAt,
                                                   []( const Tuple & ) { return true; }, clock );
    ASSERT_TRUE( other.passComplete );
    ASSERT_EQ( static_cast<size_t>( 2 ), other.endedPasses.size() );
    ASSERT_FALSE( other.endedPasses[0].done );
    ASSERT_TRUE( other.endedPasses[1].done );
}

namespace
{

// True when the std::function holds its callable inside its own bytes (no heap block), so destroying it frees nothing.
template <typename Fn, typename F>
bool callbackStoredInPlace( const Fn &fn, const F & )
{
    const F *target = fn.template target<F>();
    const char *lo = reinterpret_cast<const char *>( &fn );
    const char *at = reinterpret_cast<const char *>( target );
    return target != nullptr && at >= lo && at + sizeof( F ) <= lo + sizeof( Fn );
}

struct PrewarmCallbackOwner
{
    int frames = 0;
};

} // namespace

TEST(LookAssistDynamic, PrewarmStepCallbacksAreStoredInPlace)
{
    // r9 sibling sweep of adversary r8 pass on cb6c68b5, A1 (an object destroyed after the slice's last clock sample frees heap
    // memory): MainWindow::prewarmDynamicGpuConfigCacheForActiveCurve passes its three lambdas to Slicer::stepFrom, which takes
    // them as std::function. Those std::function temporaries are destroyed at the end of the call's full expression, after the
    // last sample. The lambdas capture exactly what MainWindow's capture: one object pointer ([this]) for tupleAt and build,
    // and one reference ([&prewarmElapsedMs]) for the clock (the wiring test pins those capture lists). Each must be held in
    // the std::function's own storage, so making and destroying it allocates and frees nothing.
    PrewarmCallbackOwner owner;
    PrewarmCallbackOwner *self = &owner;
    const auto tupleAtLambda = [self]( int f ) { Tuple t = distinctTuple( f ); t.tint = self->frames; return t; };
    const auto buildLambda = [self]( const Tuple &t ) { return t.exposure >= 0 && self->frames >= 0; };
    double nowMs = 0.0;
    const auto elapsed = [&nowMs]() { return nowMs; };
    const auto clockLambda = [&elapsed]() { return elapsed(); };
    const Slicer::TupleAt tupleAt = tupleAtLambda;
    const Slicer::Build build = buildLambda;
    const Slicer::Clock clock = clockLambda;
    ASSERT_TRUE( callbackStoredInPlace( tupleAt, tupleAtLambda ) );
    ASSERT_TRUE( callbackStoredInPlace( build, buildLambda ) );
    ASSERT_TRUE( callbackStoredInPlace( clock, clockLambda ) );
    // Control: the probe does see a heap-held callable (a capture larger than the in-place buffer).
    struct Wide { double v[8]; };
    const Wide wide{};
    const auto wideLambda = [wide]() { return wide.v[0]; };
    const Slicer::Clock wideClock = wideLambda;
    ASSERT_FALSE( callbackStoredInPlace( wideClock, wideLambda ) );
    // The callbacks still work through the slicer: one not-playing pass of 3 frames completes.
    Slicer slicer;
    const StepResult done = slicer.stepFrom( 0.0, 0xA1B1u, 1u, Site::Draw, false, 3, 248, kCompletionBudgetMs, tupleAt, build,
                                             clock );
    ASSERT_TRUE( done.passComplete );
}

// CPU-S1-FS-PLAY-FREEZE-940MS-2 r1 (sol r9 A1 on 9401fa92): DeferredRecordWriter::flush cleared the only copy of the batch
// whatever the sink did, and the sink (CrashForensics writeLogLine) reported nothing. The callbacks now return whether the sink
// took the line; a failed write keeps the unwritten records (and any that joined meanwhile) for the next flush, in order.
namespace
{

PassStats numberedPass( int n )
{
    PassStats p;
    p.tuples = n;
    p.done = true;
    return p;
}

struct FakePrewarmSink
{
    bool up = true;
    int failAt = -1;          // the write with this index (0-based, all lines counted) fails; -1: none
    int calls = 0;
    std::vector<int> records; // tuples of each record the sink took, in order
    std::vector<int> overflowCounts;

    bool record( const PassStats &p )
    {
        const int index = calls++;
        if( !up || index == failAt ) return false;
        records.push_back( p.tuples );
        return true;
    }
    bool overflow( const dynamic_prewarm::DeferredRecords &w )
    {
        const int index = calls++;
        if( !up || index == failAt ) return false;
        overflowCounts.push_back( w.overflowCount );
        return true;
    }
};

} // namespace

TEST(LookAssistDynamic, PrewarmSinkKeepsBatchWhenSinkFails)
{
    // sol r9 A1's input: two records waiting, the first writeRecord returns false. Both must still wait, in order, and the next
    // flush writes both.
    dynamic_prewarm::DeferredRecordWriter writer;
    dynamic_prewarm::DeferredRecords pending;
    pending.add( numberedPass( 1 ) );
    pending.add( numberedPass( 2 ) );
    FakePrewarmSink sink;
    sink.up = false;
    const auto writeRecord = [&sink]( const PassStats &p ) { return sink.record( p ); };
    const auto writeOverflow = [&sink]( const dynamic_prewarm::DeferredRecords &w ) { return sink.overflow( w ); };
    writer.flush( pending, writeRecord, writeOverflow );
    ASSERT_TRUE( sink.records.empty() );
    ASSERT_EQ( static_cast<size_t>( 2 ), pending.records.size() );
    ASSERT_EQ( 1, pending.records[0].tuples );
    ASSERT_EQ( 2, pending.records[1].tuples );
    sink.up = true;
    writer.flush( pending, writeRecord, writeOverflow );
    ASSERT_EQ( static_cast<size_t>( 2 ), sink.records.size() );
    ASSERT_EQ( 1, sink.records[0] );
    ASSERT_EQ( 2, sink.records[1] );
    ASSERT_TRUE( pending.empty() );
    // The sink fails on the second line: the first is written once, the second waits and is written by the next flush.
    FakePrewarmSink partial;
    partial.failAt = 1;
    const auto writePartial = [&partial]( const PassStats &p ) { return partial.record( p ); };
    const auto overflowPartial = [&partial]( const dynamic_prewarm::DeferredRecords &w ) { return partial.overflow( w ); };
    pending.add( numberedPass( 3 ) );
    pending.add( numberedPass( 4 ) );
    writer.flush( pending, writePartial, overflowPartial );
    ASSERT_EQ( static_cast<size_t>( 1 ), partial.records.size() );
    ASSERT_EQ( 3, partial.records[0] );
    ASSERT_EQ( static_cast<size_t>( 1 ), pending.records.size() );
    ASSERT_EQ( 4, pending.records[0].tuples );
    writer.flush( pending, writePartial, overflowPartial );
    ASSERT_EQ( static_cast<size_t>( 2 ), partial.records.size() );
    ASSERT_EQ( 4, partial.records[1] );
    ASSERT_TRUE( pending.empty() );
}

TEST(LookAssistDynamic, PrewarmSinkRecordsThatJoinDuringAFailedFlushFollowTheKeptOnes)
{
    // Records 1 and 2 wait; while record 1 is written, pass 3 ends and joins pending; the write of record 2 fails. Then 2 waits
    // ahead of 3, and the next flush writes 2 then 3: the sink sees 1, 2, 3.
    dynamic_prewarm::DeferredRecordWriter writer;
    dynamic_prewarm::DeferredRecords pending;
    pending.add( numberedPass( 1 ) );
    pending.add( numberedPass( 2 ) );
    FakePrewarmSink sink;
    sink.failAt = 1;
    bool joined = false;
    const auto writeRecord = [&sink, &pending, &joined]( const PassStats &p ) {
        if( !joined )
        {
            joined = true;
            pending.add( numberedPass( 3 ) );
        }
        return sink.record( p );
    };
    const auto writeOverflow = [&sink]( const dynamic_prewarm::DeferredRecords &w ) { return sink.overflow( w ); };
    writer.flush( pending, writeRecord, writeOverflow );
    ASSERT_EQ( static_cast<size_t>( 1 ), sink.records.size() );
    ASSERT_EQ( static_cast<size_t>( 2 ), pending.records.size() );
    ASSERT_EQ( 2, pending.records[0].tuples );
    ASSERT_EQ( 3, pending.records[1].tuples );
    writer.flush( pending, writeRecord, writeOverflow );
    ASSERT_EQ( static_cast<size_t>( 3 ), sink.records.size() );
    ASSERT_EQ( 1, sink.records[0] );
    ASSERT_EQ( 2, sink.records[1] );
    ASSERT_EQ( 3, sink.records[2] );
    ASSERT_TRUE( pending.empty() );
}

TEST(LookAssistDynamic, PrewarmSinkOverflowAggregateKeptWhenItsWriteFails)
{
    // 65 passes: 64 records and one folded into the overflow aggregate. Every record is written; the aggregate's write fails.
    // The aggregate (count 1, its tuples) waits, and the next flush writes it.
    dynamic_prewarm::DeferredRecordWriter writer;
    dynamic_prewarm::DeferredRecords pending;
    for( int i = 1; i <= 65; ++i ) pending.add( numberedPass( i ) );
    ASSERT_EQ( 1, pending.overflowCount );
    FakePrewarmSink sink;
    sink.failAt = 64;
    const auto writeRecord = [&sink]( const PassStats &p ) { return sink.record( p ); };
    const auto writeOverflow = [&sink]( const dynamic_prewarm::DeferredRecords &w ) { return sink.overflow( w ); };
    writer.flush( pending, writeRecord, writeOverflow );
    ASSERT_EQ( static_cast<size_t>( 64 ), sink.records.size() );
    ASSERT_TRUE( sink.overflowCounts.empty() );
    ASSERT_TRUE( pending.records.empty() );
    ASSERT_EQ( 1, pending.overflowCount );
    ASSERT_EQ( 1, pending.overflowDone );
    ASSERT_EQ( 65, pending.overflow.tuples );
    writer.flush( pending, writeRecord, writeOverflow );
    ASSERT_EQ( static_cast<size_t>( 64 ), sink.records.size() );
    ASSERT_EQ( static_cast<size_t>( 1 ), sink.overflowCounts.size() );
    ASSERT_EQ( 1, sink.overflowCounts[0] );
    ASSERT_TRUE( pending.empty() );
}

TEST(LookAssistDynamic, PrewarmSinkDropsAfterBoundedRetries)
{
    // An always-false sink: the batch waits through kMaxFlushAttempts - 1 failed flushes; the kMaxFlushAttempts-th drops it and
    // reports dropped = n, so memory stays bounded while the sink is down. A flush that writes everything resets the count.
    using dynamic_prewarm::DeferredRecordWriter;
    using dynamic_prewarm::FlushResult;
    ASSERT_EQ( 3, DeferredRecordWriter::kMaxFlushAttempts );
    DeferredRecordWriter writer;
    dynamic_prewarm::DeferredRecords pending;
    for( int i = 1; i <= 66; ++i ) pending.add( numberedPass( i ) ); // 64 records and 2 folded passes
    FakePrewarmSink sink;
    sink.up = false;
    const auto writeRecord = [&sink]( const PassStats &p ) { return sink.record( p ); };
    const auto writeOverflow = [&sink]( const dynamic_prewarm::DeferredRecords &w ) { return sink.overflow( w ); };
    for( int attempt = 1; attempt < DeferredRecordWriter::kMaxFlushAttempts; ++attempt )
    {
        const FlushResult r = writer.flush( pending, writeRecord, writeOverflow );
        ASSERT_EQ( static_cast<size_t>( 0 ), r.written );
        ASSERT_EQ( static_cast<size_t>( 66 ), r.kept );
        ASSERT_EQ( static_cast<size_t>( 0 ), r.dropped );
        ASSERT_EQ( static_cast<size_t>( 66 ), pending.passes() );
    }
    const FlushResult last = writer.flush( pending, writeRecord, writeOverflow );
    ASSERT_EQ( static_cast<size_t>( 0 ), last.kept );
    ASSERT_EQ( static_cast<size_t>( 66 ), last.dropped );
    ASSERT_TRUE( pending.empty() );
    ASSERT_EQ( static_cast<size_t>( 66 ), writer.droppedRecords );

    // A success resets the attempt count: fail once, succeed, then two failures still keep the batch.
    pending.add( numberedPass( 100 ) );
    ASSERT_EQ( static_cast<size_t>( 1 ), writer.flush( pending, writeRecord, writeOverflow ).kept );
    sink.up = true;
    const FlushResult ok = writer.flush( pending, writeRecord, writeOverflow );
    ASSERT_EQ( static_cast<size_t>( 1 ), ok.written );
    ASSERT_EQ( static_cast<size_t>( 0 ), ok.kept );
    sink.up = false;
    pending.add( numberedPass( 101 ) );
    ASSERT_EQ( static_cast<size_t>( 1 ), writer.flush( pending, writeRecord, writeOverflow ).kept );
    ASSERT_EQ( static_cast<size_t>( 1 ), writer.flush( pending, writeRecord, writeOverflow ).kept );
    ASSERT_EQ( static_cast<size_t>( 1 ), pending.passes() );

    // The dropped count is reported once, after a flush that wrote everything, and zeroed only when that line is delivered.
    sink.up = true;
    const FlushResult okAgain = writer.flush( pending, writeRecord, writeOverflow );
    ASSERT_EQ( static_cast<size_t>( 1 ), okAgain.written );
    size_t reported = 0;
    ASSERT_FALSE( writer.reportDropped( okAgain, []( size_t ) { return false; } ) );
    ASSERT_EQ( static_cast<size_t>( 66 ), writer.droppedRecords );
    ASSERT_FALSE( writer.reportDropped( last, [&reported]( size_t n ) { reported = n; return true; } ) ); // a dropping flush: no
    ASSERT_TRUE( writer.reportDropped( okAgain, [&reported]( size_t n ) { reported = n; return true; } ) );
    ASSERT_EQ( static_cast<size_t>( 66 ), reported );
    ASSERT_EQ( static_cast<size_t>( 0 ), writer.droppedRecords );
}

TEST(LookAssistDynamic, PrewarmSinkFailingFlushMakesOrFreesNoList)
{
    // r8 allocation pin (PrewarmEndedPassListsOwnNoHeapStorage style), extended to the failure paths: a flush that fails, keeps,
    // drops or succeeds only swaps the two lists' buffers. The pair of buffers is the same pair before and after, each keeps the
    // whole bound, and records past the bound fold instead of growing a buffer.
    dynamic_prewarm::DeferredRecordWriter writer;
    dynamic_prewarm::DeferredRecords pending;
    const PassStats *a = pending.records.data();
    const PassStats *b = writer.spare.records.data();
    ASSERT_TRUE( a != nullptr && b != nullptr && a != b );
    const auto samePair = [&]() {
        const PassStats *p = pending.records.data();
        const PassStats *s = writer.spare.records.data();
        return ( ( p == a && s == b ) || ( p == b && s == a ) )
            && pending.records.capacity() >= dynamic_prewarm::DeferredRecords::kMaxRecords
            && writer.spare.records.capacity() >= dynamic_prewarm::DeferredRecords::kMaxRecords;
    };
    FakePrewarmSink sink;
    sink.failAt = 3;
    bool joinOnce = true;
    const auto writeRecord = [&]( const PassStats &p ) {
        if( joinOnce )
        {
            joinOnce = false;
            for( int i = 0; i < 70; ++i ) pending.add( numberedPass( 200 + i ) ); // joins past the bound while writing
        }
        return sink.record( p );
    };
    const auto writeOverflow = [&sink]( const dynamic_prewarm::DeferredRecords &w ) { return sink.overflow( w ); };
    for( int i = 1; i <= 64; ++i ) pending.add( numberedPass( i ) );
    ASSERT_TRUE( samePair() );
    const dynamic_prewarm::FlushResult kept = writer.flush( pending, writeRecord, writeOverflow ); // fails on the 4th line
    ASSERT_EQ( static_cast<size_t>( 3 ), kept.written );
    ASSERT_EQ( static_cast<size_t>( 61 + 70 ), kept.kept );
    ASSERT_TRUE( samePair() );
    ASSERT_EQ( static_cast<size_t>( 64 ), pending.records.size() );
    sink.up = false;
    writer.flush( pending, writeRecord, writeOverflow );
    ASSERT_TRUE( samePair() );
    const dynamic_prewarm::FlushResult dropped = writer.flush( pending, writeRecord, writeOverflow );
    ASSERT_EQ( static_cast<size_t>( 131 ), dropped.dropped );
    ASSERT_TRUE( samePair() );
    sink.up = true;
    sink.failAt = -1;
    pending.add( numberedPass( 300 ) );
    ASSERT_EQ( static_cast<size_t>( 1 ), writer.flush( pending, writeRecord, writeOverflow ).written );
    ASSERT_TRUE( samePair() );
}

// CPU-S1-FS-PLAY-FREEZE-940MS-2 r2: the entry build runs on a worker while Play is checked (dynamic_prewarm::AsyncBuildQueue,
// installEntry, InstallWait). r1's head legs met FREEZE but not max_gui_busy_ms < 100: one entry build costs ~68 ms, more than the
// whole budget, so a playing GUI call that builds can never stay under it. The model below is MainWindow's playing prewarm in
// miniature: the Slicer walk, a miss submitted to the queue (walk stamp kept) instead of built, the installs at the start of the
// next GUI call (drain, under installEntry's rules), and the digest recorded only when every build of the pass is installed
// (InstallWait). The GUI and the worker have their own fake clocks; GUI calls start kAsyncFramePeriodMs apart and the worker runs
// in between. The synchronous arm is what 9401fa92 does (the build charged to the GUI clock): it is the control.
namespace
{

struct AsyncFakeEntry
{
    uint64_t baseConfigGen = 0;
    int exposure = 0;
    int temperature = 0;
    int tint = 0;
    uint64_t lastUse = 0;
    int payload = 0;
};

struct AsyncFakeSource
{
    int id = 0;
};

using AsyncFakeQueue = dynamic_prewarm::AsyncBuildQueue<AsyncFakeSource, int>;

constexpr double kAsyncSubmitMs = 0.02;      // one submit on the GUI clock
constexpr double kAsyncInstallMs = 0.05;     // one install on the GUI clock
constexpr double kAsyncEvalMs = 0.001;       // one frame evaluation on the GUI clock
constexpr double kAsyncFramePeriodMs = 16.0; // GUI calls (draws) start this far apart; the worker runs in between

struct AsyncModelResult
{
    double maxGuiCallMs = 0.0;
    int calls = 0;            // GUI calls until the prewarmed digest was recorded
    bool digestSet = false;
    int submits = 0;
    int guiBuilds = 0;        // builds charged to the GUI clock
    std::vector<uint64_t> installOrder;
    std::vector<std::pair<uint64_t, uint64_t>> residency; // (tuple key, lastUse), sorted
};

uint64_t asyncEntryKey( const AsyncFakeEntry &e )
{
    Tuple t;
    t.exposure = e.exposure;
    t.temperature = e.temperature;
    t.tint = e.tint;
    return dynamic_prewarm::tupleKey( t );
}

AsyncModelResult runAsyncPrewarmModel( double buildMs, int tuples, double budgetMs, bool worker, bool playing )
{
    const size_t capacity = 256;
    const size_t maxPrewarm = 248;
    const int frames = tuples * 2; // each tuple holds for two frames
    const uint64_t baseGen = 7;
    const uint64_t epoch = 3;
    const uint64_t digest = 0xD16E57u;
    std::vector<AsyncFakeEntry> cache;
    uint64_t useCounter = 100;
    Slicer slicer;
    dynamic_prewarm::WalkStampReservation start;
    dynamic_prewarm::InstallWait wait;
    AsyncFakeQueue queue;
    const AsyncFakeQueue::SourcePtr source = std::make_shared<const AsyncFakeSource>();
    AsyncModelResult r;
    double gui = 0.0;
    const Slicer::Clock clock = [&gui]() { return gui; };
    const Slicer::TupleAt tupleAt = [&gui]( int frame ) {
        gui += kAsyncEvalMs;
        return distinctTuple( frame / 2 );
    };
    const auto makeEntry = [baseGen]( const Tuple &t, int payload ) {
        AsyncFakeEntry e;
        e.baseConfigGen = baseGen;
        e.exposure = t.exposure;
        e.temperature = t.temperature;
        e.tint = t.tint;
        e.payload = payload;
        return e;
    };
    const auto drain = [&]() {
        queue.drain( baseGen, epoch, [&]( const dynamic_prewarm::BuildJob &job, int &&payload ) {
            gui += kAsyncInstallMs;
            if( dynamic_prewarm::installEntry( cache, capacity, makeEntry( job.tuple, payload ), job.walkStamp, useCounter ) )
                r.installOrder.push_back( dynamic_prewarm::tupleKey( job.tuple ) );
        } );
        if( wait.settle( queue.outstanding( baseGen, epoch ), baseGen, epoch ) ) r.digestSet = true;
    };
    const Slicer::Build build = [&]( const Tuple &t ) {
        const uint64_t ws = dynamic_prewarm::walkStamp( start.stamps(), slicer.visitedTuples() );
        for( AsyncFakeEntry &e : cache )
        {
            if( e.exposure == t.exposure && e.temperature == t.temperature && e.tint == t.tint )
            {
                e.lastUse = dynamic_prewarm::stampOnHit( e.lastUse, ws, useCounter );
                return false;
            }
        }
        if( worker && playing )
        {
            gui += kAsyncSubmitMs;
            dynamic_prewarm::BuildJob job;
            job.tuple = t;
            job.baseGen = baseGen;
            job.epoch = epoch;
            job.walkStamp = ws;
            if( queue.submit( job, source, false ) ) ++r.submits;
            return true;
        }
        gui += buildMs;
        ++r.guiBuilds;
        if( dynamic_prewarm::installEntry( cache, capacity, makeEntry( t, 1 ), ws, useCounter ) )
            r.installOrder.push_back( dynamic_prewarm::tupleKey( t ) );
        return true;
    };

    double workerFree = 0.0;     // worker clock: when the worker is free again
    bool inFlight = false;
    double inFlightUntil = 0.0;
    double lastCallEnd = 0.0;    // jobs submitted by a call are visible to the worker from that call's end
    for( int call = 0; call < 200000 && !r.digestSet; ++call )
    {
        const double callStart = std::max( gui, call * kAsyncFramePeriodMs );
        // The worker ran up to callStart.
        for( ;; )
        {
            if( inFlight )
            {
                if( inFlightUntil > callStart ) break;
                queue.finish( 1, buildMs );
                inFlight = false;
                continue;
            }
            dynamic_prewarm::BuildJob job;
            AsyncFakeQueue::SourcePtr src;
            if( !queue.take( job, src ) ) break;
            inFlight = true;
            inFlightUntil = std::max( workerFree, lastCallEnd ) + buildMs;
            workerFree = inFlightUntil;
        }
        gui = callStart;
        const double t0 = gui;
        drain();
        if( !r.digestSet && !wait.waiting( digest ) )
        {
            if( !slicer.continues( digest, epoch ) ) start.begin( digest, useCounter, maxPrewarm );
            const StepResult s = slicer.stepFrom( t0, digest, epoch, Site::Draw, playing, frames, maxPrewarm, budgetMs, tupleAt,
                                                  build, clock );
            if( s.passComplete )
            {
                if( queue.outstanding( baseGen, epoch ) == 0 ) r.digestSet = true;
                else wait.begin( digest, baseGen, epoch );
            }
        }
        r.maxGuiCallMs = std::max( r.maxGuiCallMs, gui - t0 );
        r.calls = call + 1;
        lastCallEnd = gui;
    }
    for( const AsyncFakeEntry &e : cache ) r.residency.push_back( std::make_pair( asyncEntryKey( e ), e.lastUse ) );
    std::sort( r.residency.begin(), r.residency.end() );
    return r;
}

} // namespace

TEST(LookAssistDynamic, PrewarmWorkerBuildKeepsEveryPlayingGuiCallInsideTheBudgetAcrossTheBuildCostSweep)
{
    // TIMING sweep: build cost {4, 68, 150} ms (both sides of the 6 ms budget) x tuples {13, 248} x budget 6 ms.
    const double costs[] = { 4.0, 68.0, 150.0 };
    const int tupleCounts[] = { 13, 248 };
    int points = 0;
    for( const double cost : costs )
    {
        for( const int tuples : tupleCounts )
        {
            const AsyncModelResult async = runAsyncPrewarmModel( cost, tuples, kCompletionBudgetMs, true, true );
            const AsyncModelResult sync = runAsyncPrewarmModel( cost, tuples, kCompletionBudgetMs, false, false );
            const AsyncModelResult syncPlaying = runAsyncPrewarmModel( cost, tuples, kCompletionBudgetMs, false, true );
            ++points;
            // (a) while playing every GUI call costs at most the budget plus one submit or install: no build on the GUI clock.
            ASSERT_TRUE( async.digestSet );
            ASSERT_EQ( 0, async.guiBuilds );
            ASSERT_TRUE( async.maxGuiCallMs < 10.0 );
            ASSERT_EQ( tuples, async.submits );
            // Control (what 9401fa92 does while playing): each miss is built on the GUI clock, so one call costs a whole build.
            ASSERT_TRUE( syncPlaying.maxGuiCallMs >= cost );
            if( cost > 10.0 ) ASSERT_FALSE( syncPlaying.maxGuiCallMs < 10.0 );
            // (b) the installed set, its order and its LRU stamps equal the synchronous not-playing pass; the digest is recorded
            // only once every walk tuple is installed.
            ASSERT_TRUE( async.installOrder == sync.installOrder );
            ASSERT_TRUE( async.residency == sync.residency );
            ASSERT_EQ( tuples, static_cast<int>( async.installOrder.size() ) );
            // (d) not playing: one synchronous, exact pass in one call.
            ASSERT_TRUE( sync.digestSet );
            ASSERT_EQ( 1, sync.calls );
            ASSERT_EQ( tuples, sync.guiBuilds );
        }
    }
    ASSERT_EQ( 6, points );
}

TEST(LookAssistDynamic, PrewarmWorkerDigestWaitsForEveryInstall)
{
    // (b) the digest is not recorded while any build of the pass is outstanding, even though the walk itself completed.
    AsyncFakeQueue queue;
    const AsyncFakeQueue::SourcePtr source = std::make_shared<const AsyncFakeSource>();
    dynamic_prewarm::InstallWait wait;
    dynamic_prewarm::BuildJob job;
    job.baseGen = 5;
    job.epoch = 2;
    for( int i = 0; i < 3; ++i )
    {
        job.tuple = distinctTuple( i );
        ASSERT_TRUE( queue.submit( job, source, false ) );
    }
    wait.begin( 0xABCu, 5, 2 );
    ASSERT_TRUE( wait.waiting( 0xABCu ) );
    ASSERT_FALSE( wait.settle( queue.outstanding( 5, 2 ), 5, 2 ) );
    dynamic_prewarm::BuildJob taken;
    AsyncFakeQueue::SourcePtr src;
    int installs = 0;
    const auto install = [&installs]( const dynamic_prewarm::BuildJob &, int && ) { ++installs; };
    for( int i = 0; i < 3; ++i )
    {
        ASSERT_TRUE( queue.take( taken, src ) );
        ASSERT_TRUE( taken.tuple == distinctTuple( i ) );
        ASSERT_FALSE( wait.settle( queue.outstanding( 5, 2 ), 5, 2 ) ); // in flight
        queue.finish( i, 68.0 );
        ASSERT_FALSE( wait.settle( queue.outstanding( 5, 2 ), 5, 2 ) ); // finished, not installed
        queue.drain( 5, 2, install );
    }
    ASSERT_EQ( 3, installs );
    ASSERT_TRUE( wait.settle( queue.outstanding( 5, 2 ), 5, 2 ) );
    ASSERT_FALSE( wait.waiting( 0xABCu ) );
    ASSERT_FALSE( wait.settle( 0, 5, 2 ) ); // true once
    // A move of the epoch ends a wait without a digest.
    wait.begin( 0xABDu, 5, 2 );
    ASSERT_FALSE( wait.settle( 0, 5, 3 ) );
    ASSERT_FALSE( wait.waiting( 0xABDu ) );
}

TEST(LookAssistDynamic, PrewarmWorkerDropsAResultWhoseBaseOrEpochMoved)
{
    // (c) a result whose base generation or cache epoch moved since its submit is dropped, never installed; queued jobs of
    // another identity are dropped unbuilt.
    AsyncFakeQueue queue;
    const AsyncFakeQueue::SourcePtr source = std::make_shared<const AsyncFakeSource>();
    dynamic_prewarm::BuildJob job;
    job.baseGen = 5;
    job.epoch = 2;
    job.tuple = distinctTuple( 1 );
    ASSERT_TRUE( queue.submit( job, source, false ) );
    job.tuple = distinctTuple( 2 );
    ASSERT_TRUE( queue.submit( job, source, false ) );
    dynamic_prewarm::BuildJob taken;
    AsyncFakeQueue::SourcePtr src;
    ASSERT_TRUE( queue.take( taken, src ) );
    queue.finish( 11, 68.0 );
    int installs = 0;
    const auto install = [&installs]( const dynamic_prewarm::BuildJob &, int && ) { ++installs; };
    // The cache was cleared (epoch 2 -> 3): the finished result and the queued job both go.
    ASSERT_EQ( static_cast<size_t>( 0 ), queue.drain( 5, 3, install ) );
    ASSERT_EQ( 0, installs );
    ASSERT_EQ( static_cast<size_t>( 0 ), queue.outstanding( 5, 2 ) );
    ASSERT_FALSE( queue.take( taken, src ) );
    // Same for a base generation that moved while the job was in flight.
    job.tuple = distinctTuple( 3 );
    ASSERT_TRUE( queue.submit( job, source, false ) );
    ASSERT_TRUE( queue.take( taken, src ) );
    queue.finish( 12, 68.0 );
    ASSERT_EQ( static_cast<size_t>( 0 ), queue.drain( 6, 2, install ) );
    ASSERT_EQ( 0, installs );
    // A result of the current identity is installed.
    ASSERT_TRUE( queue.submit( job, source, false ) );
    ASSERT_TRUE( queue.take( taken, src ) );
    queue.finish( 13, 68.0 );
    ASSERT_EQ( static_cast<size_t>( 1 ), queue.drain( 5, 2, install ) );
    ASSERT_EQ( 1, installs );
}

TEST(LookAssistDynamic, PrewarmWorkerQueueDedupesPutsRenderMissesFirstAndStops)
{
    AsyncFakeQueue queue;
    const AsyncFakeQueue::SourcePtr source = std::make_shared<const AsyncFakeSource>();
    dynamic_prewarm::BuildJob job;
    job.baseGen = 1;
    job.epoch = 1;
    for( int i = 0; i < 4; ++i )
    {
        job.tuple = distinctTuple( i );
        job.walkStamp = 10 + i;
        ASSERT_TRUE( queue.submit( job, source, false ) );
    }
    job.tuple = distinctTuple( 2 );
    ASSERT_FALSE( queue.submit( job, source, false ) );         // already queued
    job.walkStamp = 0;
    ASSERT_FALSE( queue.submit( job, source, true ) );          // a render miss of a queued tuple moves it first
    job.tuple = distinctTuple( 9 );
    ASSERT_TRUE( queue.submit( job, source, true ) );           // a new render miss goes first
    dynamic_prewarm::BuildJob taken;
    AsyncFakeQueue::SourcePtr src;
    ASSERT_TRUE( queue.take( taken, src ) );
    ASSERT_TRUE( taken.tuple == distinctTuple( 9 ) );
    ASSERT_TRUE( src == source );
    job.tuple = distinctTuple( 9 );
    ASSERT_FALSE( queue.submit( job, source, true ) );          // in flight
    queue.finish( 9, 1.0 );
    ASSERT_FALSE( queue.submit( job, source, true ) );          // finished, not installed yet
    ASSERT_TRUE( queue.take( taken, src ) );
    ASSERT_TRUE( taken.tuple == distinctTuple( 2 ) );
    ASSERT_EQ( static_cast<uint64_t>( 0 ), taken.walkStamp ); // A5: the render miss made the queued walk build a render build
    // (The worker-time telemetry is not asserted here: a duration read is never proof; duration-as-proof inventory.)
    // cancel (a lifecycle end of the cache): queued and finished go, the job in flight finishes, later submits are accepted.
    ASSERT_EQ( static_cast<size_t>( 5 ), queue.outstanding( 1, 1 ) ); // tuples 0, 1, 3 queued, 2 in flight, 9 finished
    queue.cancel();
    ASSERT_EQ( static_cast<size_t>( 1 ), queue.outstanding( 1, 1 ) ); // only the job in flight
    ASSERT_FALSE( queue.take( taken, src ) );
    queue.finish( 2, 1.0 );
    job.tuple = distinctTuple( 0 );
    ASSERT_TRUE( queue.submit( job, source, false ) );
    queue.stop();
    queue.finish( 2, 1.0 );                                     // dropped after stop
    ASSERT_EQ( static_cast<size_t>( 0 ), queue.outstanding( 1, 1 ) );
    ASSERT_FALSE( queue.submit( job, source, false ) );
    ASSERT_FALSE( queue.waitTake( taken, src ) );               // the worker loop ends
}

TEST(LookAssistDynamic, PrewarmWorkerRenderDemandRanksABuildTheWalkQueued)
{
    // Adversary pass on a86c7e0b, A5, its literal input: P=(0,9000,0) queued by the walk with stamp 1001 and requested by a render
    // lookup before it finishes; the cache holds 256 entries stamped 1000 and 1249..1503, useCounter 1503; then Q=(0,9025,0) with
    // walk stamp 1002. A synchronous render build of P would stamp it 1504, keep it, and refuse Q. The worker install must agree.
    for( int stage = 0; stage < 3; ++stage ) // the render miss meets P queued, in flight, or finished
    {
        AsyncFakeQueue queue;
        const AsyncFakeQueue::SourcePtr source = std::make_shared<const AsyncFakeSource>();
        std::vector<AsyncFakeEntry> cache;
        AsyncFakeEntry filler;
        filler.baseConfigGen = 1;
        filler.temperature = 3000;
        filler.lastUse = 1000;
        filler.exposure = -1;
        cache.push_back( filler );
        for( int i = 0; i < 255; ++i )
        {
            filler.exposure = -2 - i;
            filler.lastUse = 1249 + static_cast<uint64_t>( i );
            cache.push_back( filler );
        }
        uint64_t useCounter = 1503;
        dynamic_prewarm::BuildJob p;
        p.tuple.exposure = 0;
        p.tuple.temperature = 9000;
        p.baseGen = 1;
        p.epoch = 1;
        p.walkStamp = 1001;
        dynamic_prewarm::BuildJob q = p;
        q.tuple.temperature = 9025;
        q.walkStamp = 1002;
        ASSERT_TRUE( queue.submit( p, source, false ) );
        ASSERT_TRUE( queue.submit( q, source, false ) );
        dynamic_prewarm::BuildJob render = p;
        render.walkStamp = 0;
        dynamic_prewarm::BuildJob taken;
        AsyncFakeQueue::SourcePtr src;
        if( stage == 0 ) ASSERT_FALSE( queue.submit( render, source, true ) );
        ASSERT_TRUE( queue.take( taken, src ) );
        if( stage == 1 ) ASSERT_FALSE( queue.submit( render, source, true ) );
        queue.finish( 1, 68.0 );
        if( stage == 2 ) ASSERT_FALSE( queue.submit( render, source, true ) );
        ASSERT_TRUE( queue.take( taken, src ) );
        queue.finish( 2, 68.0 );
        std::vector<uint64_t> stamps;
        queue.drain( 1, 1, [&]( const dynamic_prewarm::BuildJob &job, int &&payload ) {
            AsyncFakeEntry e;
            e.baseConfigGen = job.baseGen;
            e.exposure = job.tuple.exposure;
            e.temperature = job.tuple.temperature;
            e.tint = job.tuple.tint;
            e.payload = payload;
            const AsyncFakeEntry *in = dynamic_prewarm::installEntry( cache, 256, std::move( e ), job.walkStamp, useCounter );
            stamps.push_back( in ? in->lastUse : 0 );
        } );
        ASSERT_EQ( static_cast<size_t>( 2 ), stamps.size() );
        ASSERT_EQ( static_cast<uint64_t>( 1504 ), stamps[0] ); // P ranked as a render lookup
        ASSERT_EQ( static_cast<uint64_t>( 0 ), stamps[1] );    // Q refused: every resident stamp is above 1002
        bool pResident = false;
        for( const AsyncFakeEntry &e : cache ) pResident = pResident || ( e.exposure == 0 && e.temperature == 9000 );
        ASSERT_TRUE( pResident );
    }
}

TEST(LookAssistDynamic, PrewarmWorkerDrainAdmitsEachInstallBeforeTheEntryDeadline)
{
    // CPU-S1-FS-PLAY-FREEZE-940MS-2 r4 (adversary pass 3 on 1eba6bf5, A1): a playing call admits an install by its entry deadline,
    // asked BEFORE each install, not by a count: the count of two let a second 5 ms install start at 6 ms (drain entered at 1 ms).
    // TIMING-BOUND-SWEEP on a fake clock: the drain's start offset, the install cost and the number of finished results swept
    // (one stale result in the middle, dropped and free). Every install starts before the deadline, the call overruns it by at
    // most one install, it stops only at the deadline or when the results run out, and the rest wait in finish order.
    const double deadline = dynamic_prewarm::kSliceBudgetMs;
    const double starts[] = { 0.0, 0.5, 1.0, 2.5, 4.0, 5.0, 5.9, 5.999, 6.0, 7.0 };
    int cases = 0;
    for( const double start : starts )
    {
        for( int costStep = 2; costStep <= 20; ++costStep )
        {
            const double cost = 0.5 * costStep; // 1.0 .. 10.0 ms
            for( int results = 2; results <= 4; ++results )
            {
                AsyncFakeQueue queue;
                const AsyncFakeQueue::SourcePtr source = std::make_shared<const AsyncFakeSource>();
                dynamic_prewarm::BuildJob job;
                job.baseGen = 3;
                int payloadId = 0;
                for( int i = 0; i <= results; ++i )
                {
                    job.tuple = distinctTuple( i );
                    job.epoch = ( i == 1 ) ? 2 : 3; // the stale result
                    ASSERT_TRUE( queue.submit( job, source, false ) );
                    dynamic_prewarm::BuildJob taken;
                    AsyncFakeQueue::SourcePtr src;
                    ASSERT_TRUE( queue.take( taken, src ) );
                    queue.finish( job.epoch == 3 ? payloadId++ : -1, 68.0 );
                }
                double now = start;
                std::vector<double> installStarts;
                std::vector<int> installed;
                const auto install = [&]( const dynamic_prewarm::BuildJob &, int &&payload ) {
                    installStarts.push_back( now );
                    installed.push_back( payload );
                    now += cost;
                };
                const auto beforeDeadline = [&now, deadline]() { return now < deadline; };
                const size_t handed = queue.drain( 3, 3, install, beforeDeadline, AsyncFakeQueue::LockMode::Try );
                ASSERT_EQ( installed.size(), handed );
                for( const double s : installStarts ) ASSERT_TRUE( s < deadline );
                if( !installStarts.empty() ) ASSERT_TRUE( now < deadline + cost );
                else ASSERT_TRUE( now == start );
                size_t expected = 0;
                for( double t = start; expected < static_cast<size_t>( results ) && t < deadline; t += cost ) ++expected;
                ASSERT_EQ( expected, handed );
                ASSERT_EQ( static_cast<size_t>( results ) - handed, queue.outstanding( 3, 3 ) );
                // The next call takes the rest, in finish order.
                now = 0.0;
                ASSERT_EQ( static_cast<size_t>( results ) - handed, queue.drain( 3, 3, install ) );
                ASSERT_EQ( static_cast<size_t>( results ), installed.size() );
                for( int i = 0; i < results; ++i ) ASSERT_EQ( i, installed[static_cast<size_t>( i )] );
                ASSERT_EQ( static_cast<size_t>( 0 ), queue.outstanding( 3, 3 ) );
                ++cases;
            }
        }
    }
    ASSERT_EQ( 10 * 19 * 3, cases );
}

namespace
{

// A payload whose move-assignment, or whose destructor, can park its thread until released: it stands for a payload move or
// free that is slow (a big config, a processing clone). Armed one at a time.
std::atomic<bool> g_parkNextMove( false );
std::atomic<bool> g_parkNextDestroy( false );
std::atomic<bool> g_parked( false );
std::atomic<bool> g_release( false );
constexpr int kParkingValue = 4242;

void parkHere( void )
{
    g_parked = true;
    while( !g_release.load() ) std::this_thread::yield();
}

struct ParkingPayload
{
    int value = 0;
    ParkingPayload( void ) = default;
    explicit ParkingPayload( int v ) : value( v ) {}
    ParkingPayload( ParkingPayload &&other ) noexcept : value( other.value ) { other.value = 0; }
    ParkingPayload &operator=( ParkingPayload &&other ) noexcept
    {
        if( other.value == kParkingValue && g_parkNextMove.exchange( false ) ) parkHere();
        value = other.value;
        other.value = 0;
        return *this;
    }
    ~ParkingPayload()
    {
        if( value == kParkingValue && g_parkNextDestroy.exchange( false ) ) parkHere();
    }
};

using ParkingQueue = dynamic_prewarm::AsyncBuildQueue<AsyncFakeSource, ParkingPayload>;

bool waitFor( const std::atomic<bool> &flag, int ms )
{
    for( int i = 0; i < ms && !flag.load(); ++i ) std::this_thread::sleep_for( std::chrono::milliseconds( 1 ) );
    return flag.load();
}

void resetParking( void )
{
    g_parkNextMove = false;
    g_parkNextDestroy = false;
    g_parked = false;
    g_release = false;
}

} // namespace

TEST(LookAssistDynamic, PrewarmWorkerFinishMovesThePayloadOutsideTheQueueMutex)
{
    // CPU-S1-FS-PLAY-FREEZE-940MS-2 r4 (adversary pass 4 on dc4fae50, A2): finish() held the queue mutex across the payload
    // move and the list allocation, so a GUI count (outstanding) sampled after the slice's last clock sample waited for them.
    // The worker parks inside the payload move; the GUI count must return at once (the build is still in flight: 1).
    resetParking();
    ParkingQueue queue;
    const ParkingQueue::SourcePtr source = std::make_shared<const AsyncFakeSource>();
    dynamic_prewarm::BuildJob job;
    job.tuple = distinctTuple( 5 );
    job.baseGen = 3;
    job.epoch = 3;
    ASSERT_TRUE( queue.submit( job, source, false ) );
    dynamic_prewarm::BuildJob taken;
    ParkingQueue::SourcePtr src;
    ASSERT_TRUE( queue.take( taken, src ) );
    g_parkNextMove = true;
    std::thread worker( [&queue]() { queue.finish( ParkingPayload( kParkingValue ), 50.0 ); } );
    ASSERT_TRUE( waitFor( g_parked, 5000 ) );
    std::atomic<bool> counted( false );
    size_t n = 99;
    std::thread gui( [&]() {
        n = queue.outstanding( 3, 3 );
        counted = true;
    } );
    const bool didNotWait = waitFor( counted, 500 );
    g_release = true;
    worker.join();
    gui.join();
    ASSERT_TRUE( didNotWait );
    ASSERT_EQ( static_cast<size_t>( 1 ), n );
    std::vector<int> installed;
    ASSERT_EQ( static_cast<size_t>( 1 ), queue.drain( 3, 3, [&installed]( const dynamic_prewarm::BuildJob &, ParkingPayload &&p ) {
        installed.push_back( p.value );
        p.value = 0;
    } ) );
    ASSERT_EQ( kParkingValue, installed.at( 0 ) );
    resetParking();
}

TEST(LookAssistDynamic, PrewarmWorkerDrainAdmitsAfterItsPruneWithTheUnitAtHand)
{
    // r4 (adversary pass 5 on 0fe1c0da, A2): the admission was asked before the prune of the other identity's queued jobs and
    // the take, so a drain admitted at 5.990 ms installed at 6.190 ms after a 0.200 ms prune. The prune's cost is put on the fake
    // clock by the queued jobs' source deleter (the prune frees the last reference). TIMING-BOUND-SWEEP: start offset, prune
    // cost and install cost swept; every install starts before the deadline.
    const double deadline = dynamic_prewarm::kSliceBudgetMs;
    const double starts[] = { 4.0, 5.0, 5.8, 5.9, 5.99 };
    const double pruneCosts[] = { 0.0, 0.1, 0.2, 1.0 };
    const double installCosts[] = { 0.05, 1.0, 3.0 };
    int cases = 0;
    for( const double start : starts )
    {
        for( const double pruneCost : pruneCosts )
        {
            for( const double installCost : installCosts )
            {
                double now = 0.0;
                AsyncFakeQueue queue;
                dynamic_prewarm::BuildJob job;
                job.baseGen = 3;
                job.epoch = 3;
                for( int i = 0; i < 2; ++i ) // two current results, finished
                {
                    job.tuple = distinctTuple( i );
                    ASSERT_TRUE( queue.submit( job, std::make_shared<const AsyncFakeSource>(), false ) );
                    dynamic_prewarm::BuildJob taken;
                    AsyncFakeQueue::SourcePtr src;
                    ASSERT_TRUE( queue.take( taken, src ) );
                    queue.finish( i, 68.0 );
                }
                {
                    // One queued job of an older epoch; its source is freed by the prune, at pruneCost on the fake clock.
                    dynamic_prewarm::BuildJob old;
                    old.tuple = distinctTuple( 9 );
                    old.baseGen = 3;
                    old.epoch = 2;
                    const AsyncFakeQueue::SourcePtr costly( new AsyncFakeSource(),
                                                            [&now, pruneCost]( const AsyncFakeSource *s ) {
                                                                now += pruneCost;
                                                                delete s;
                                                            } );
                    ASSERT_TRUE( queue.submit( old, costly, false ) );
                }
                now = start;
                std::vector<double> installStarts;
                const auto install = [&]( const dynamic_prewarm::BuildJob &, int && ) {
                    installStarts.push_back( now );
                    now += installCost;
                };
                const auto beforeDeadline = [&now, deadline]() { return now < deadline; };
                const size_t handed = queue.drain( 3, 3, install, beforeDeadline, AsyncFakeQueue::LockMode::Try );
                ASSERT_EQ( installStarts.size(), handed );
                for( const double s : installStarts ) ASSERT_TRUE( s < deadline );
                size_t expected = 0;
                for( double t = start + pruneCost; expected < 2 && t < deadline; t += installCost ) ++expected;
                ASSERT_EQ( expected, handed );
                ASSERT_EQ( static_cast<size_t>( 2 ) - handed, queue.outstanding( 3, 3 ) );
                ++cases;
            }
        }
    }
    ASSERT_EQ( 5 * 4 * 3, cases );
}

TEST(LookAssistDynamic, PrewarmWorkerPlayingSubmitNeverWaitsOnTheQueueMutex)
{
    // r4 (adversary pass 5 on 0fe1c0da, A1): a playing submit locked the queue mutex unconditionally. Another holder parks inside
    // it; a Try submit returns at once with the job STAGED (newly accepted), a staged duplicate is refused, the staged job counts
    // as outstanding, and the next GUI call that gets the mutex publishes it for the worker.
    resetParking();
    ParkingQueue queue;
    const ParkingQueue::SourcePtr source = std::make_shared<const AsyncFakeSource>();
    dynamic_prewarm::BuildJob job;
    job.baseGen = 3;
    job.epoch = 3;
    job.tuple = distinctTuple( 1 );
    ASSERT_TRUE( queue.submit( job, source, false ) );
    dynamic_prewarm::BuildJob taken;
    ParkingQueue::SourcePtr src;
    // r6: cancelAndWaitIdle frees what it drops after the unlock now (Grok CoS G1), so the holder is the worker: its take
    // overwrites the last reference to a source whose free parks, inside the mutex (the r5 lifecycle-cancel test's shape).
    std::thread holder( [&queue]() {
        dynamic_prewarm::BuildJob t;
        ParkingQueue::SourcePtr held( new AsyncFakeSource(), []( const AsyncFakeSource *s ) {
            parkHere();
            delete s;
        } );
        queue.take( t, held );
    } );
    ASSERT_TRUE( waitFor( g_parked, 5000 ) );
    std::atomic<bool> done( false );
    bool first = false;
    bool duplicate = true;
    dynamic_prewarm::BuildJob miss = job;
    miss.tuple = distinctTuple( 2 );
    miss.walkStamp = 0;
    std::thread gui( [&]() {
        first = queue.submit( miss, source, true, ParkingQueue::LockMode::Try );
        duplicate = queue.submit( miss, source, true, ParkingQueue::LockMode::Try );
        done = true;
    } );
    const bool didNotWait = waitFor( done, 500 );
    g_release = true;
    holder.join();
    gui.join();
    ASSERT_TRUE( didNotWait );
    ASSERT_TRUE( first );
    ASSERT_FALSE( duplicate );
    ASSERT_EQ( static_cast<size_t>( 2 ), queue.outstanding( 3, 3 ) ); // the worker's job in flight + the staged miss
    ASSERT_FALSE( queue.take( taken, src ) );                          // not published yet
    queue.finish( ParkingPayload( 5 ), 1.0 );                         // the worker's job
    ASSERT_EQ( static_cast<size_t>( 1 ), queue.drain( 3, 3, []( const dynamic_prewarm::BuildJob &, ParkingPayload && ) {} ) );
    ASSERT_TRUE( queue.take( taken, src ) );                           // the drain published it
    ASSERT_TRUE( sameBuild( taken, miss ) );
    ASSERT_EQ( static_cast<uint64_t>( 0 ), taken.walkStamp );
    queue.finish( ParkingPayload( 7 ), 1.0 );
    ASSERT_EQ( static_cast<size_t>( 1 ), queue.outstanding( 3, 3 ) );
    resetParking();
}

TEST(LookAssistDynamic, PrewarmWorkerPlayingCallsNeverWaitOnTheQueueMutex)
{
    // r4 (pass 4 on dc4fae50, A2): while Play is checked the GUI only tries the mutex. Another holder parks inside it (r6: the
    // worker's take freeing a slow source); tryOutstanding answers false at once, and a Try drain installs nothing and returns at once; the
    // result stays for the next call.
    resetParking();
    ParkingQueue queue;
    const ParkingQueue::SourcePtr source = std::make_shared<const AsyncFakeSource>();
    dynamic_prewarm::BuildJob job;
    job.baseGen = 3;
    job.epoch = 3;
    job.tuple = distinctTuple( 1 );
    ASSERT_TRUE( queue.submit( job, source, false ) );
    dynamic_prewarm::BuildJob taken;
    ParkingQueue::SourcePtr src;
    ASSERT_TRUE( queue.take( taken, src ) );
    queue.finish( ParkingPayload( 6 ), 50.0 ); // a finished result, waiting for drain
    job.tuple = distinctTuple( 2 );
    ASSERT_TRUE( queue.submit( job, source, false ) );
    // r6: cancelAndWaitIdle frees what it drops after the unlock now (Grok CoS G1), so the holder is the worker: its take of the
    // second job overwrites the last reference to a source whose free parks, inside the mutex.
    std::thread holder( [&queue]() {
        dynamic_prewarm::BuildJob t;
        ParkingQueue::SourcePtr held( new AsyncFakeSource(), []( const AsyncFakeSource *s ) {
            parkHere();
            delete s;
        } );
        queue.take( t, held );
    } );
    ASSERT_TRUE( waitFor( g_parked, 5000 ) );
    std::atomic<bool> done( false );
    bool known = true;
    size_t handed = 99;
    std::thread gui( [&]() {
        size_t n = 0;
        known = queue.tryOutstanding( 3, 3, n );
        handed = queue.drain( 3, 3, []( const dynamic_prewarm::BuildJob &, ParkingPayload && ) {},
                              ParkingQueue::AdmitAll(), ParkingQueue::LockMode::Try );
        done = true;
    } );
    const bool didNotWait = waitFor( done, 500 );
    g_release = true;
    holder.join();
    gui.join();
    ASSERT_TRUE( didNotWait );
    ASSERT_FALSE( known );
    ASSERT_EQ( static_cast<size_t>( 0 ), handed );
    size_t n = 99;
    ASSERT_TRUE( queue.tryOutstanding( 3, 3, n ) );
    ASSERT_EQ( static_cast<size_t>( 2 ), n ); // the finished result stayed for the next call, and the second job is in flight
    ASSERT_EQ( static_cast<size_t>( 1 ), queue.drain( 3, 3, []( const dynamic_prewarm::BuildJob &, ParkingPayload && ) {},
                                                      ParkingQueue::AdmitAll(), ParkingQueue::LockMode::Try ) );
    resetParking();
}

TEST(LookAssistDynamic, PrewarmWorkerLifecycleCancelNeverWaitsOnTheQueueMutex)
{
    // CPU-S1-FS-PLAY-FREEZE-940MS-2 r5 (adversary pass on 08afd594, A1): New Session (deleteSession) and the receipt reset call
    // cancel() while Play can still be checked, and cancel locked the queue mutex blocking, so the GUI waited for the worker.
    // The worker parks INSIDE the mutex (its take overwrites the last reference to a source whose free is slow). cancel returns
    // at once, and the cancel still takes effect before anyone uses the queue: the job queued before it is never taken and no
    // longer counts, the job in flight still counts, a job submitted after it is built, and a worker waiting for work does not
    // read a deferred cancel as stop.
    resetParking();
    ParkingQueue queue;
    const ParkingQueue::SourcePtr source = std::make_shared<const AsyncFakeSource>();
    const auto parkingSource = []() {
        return ParkingQueue::SourcePtr( new AsyncFakeSource(), []( const AsyncFakeSource *s ) {
            parkHere();
            delete s;
        } );
    };
    dynamic_prewarm::BuildJob job;
    job.baseGen = 3;
    job.epoch = 3;
    job.tuple = distinctTuple( 1 );
    ASSERT_TRUE( queue.submit( job, source, false ) );   // A: the worker takes it
    dynamic_prewarm::BuildJob before = job;
    before.tuple = distinctTuple( 2 );
    ASSERT_TRUE( queue.submit( before, source, false ) ); // B: queued before the cancel
    bool tookA = false;
    std::thread worker( [&]() {
        dynamic_prewarm::BuildJob t;
        ParkingQueue::SourcePtr held = parkingSource();
        tookA = queue.take( t, held ); // frees held's source under the mutex, and parks there
    } );
    ASSERT_TRUE( waitFor( g_parked, 5000 ) );
    std::atomic<bool> done( false );
    std::thread gui( [&]() {
        queue.cancel();
        done = true;
    } );
    const bool didNotWait = waitFor( done, 500 );
    g_release = true;
    worker.join();
    gui.join();
    ASSERT_TRUE( didNotWait );
    ASSERT_TRUE( tookA );
    ASSERT_EQ( static_cast<size_t>( 1 ), queue.outstanding( 3, 3 ) ); // A in flight; B went with the cancel
    dynamic_prewarm::BuildJob taken;
    ParkingQueue::SourcePtr src;
    ASSERT_FALSE( queue.take( taken, src ) );                           // B is never built
    queue.finish( ParkingPayload( 7 ), 1.0 );
    dynamic_prewarm::BuildJob after = job;
    after.tuple = distinctTuple( 3 );
    ASSERT_TRUE( queue.submit( after, source, false ) );                // later submits are accepted
    ASSERT_TRUE( queue.take( taken, src ) );
    ASSERT_TRUE( sameBuild( taken, after ) );
    queue.finish( ParkingPayload( 8 ), 1.0 );
    ASSERT_EQ( static_cast<size_t>( 2 ), queue.drain( 3, 3, []( const dynamic_prewarm::BuildJob &, ParkingPayload && ) {} ) );

    // A deferred cancel with a job queued, then a worker waiting for work: it keeps waiting (not stop), and takes the next job.
    resetParking();
    dynamic_prewarm::BuildJob d = job;
    d.tuple = distinctTuple( 4 );
    ASSERT_TRUE( queue.submit( d, source, false ) );
    dynamic_prewarm::BuildJob e = job;
    e.tuple = distinctTuple( 5 );
    ASSERT_TRUE( queue.submit( e, source, false ) );
    std::thread worker2( [&]() {
        dynamic_prewarm::BuildJob t;
        ParkingQueue::SourcePtr held = parkingSource();
        queue.take( t, held );
    } );
    ASSERT_TRUE( waitFor( g_parked, 5000 ) );
    std::atomic<bool> done2( false );
    std::thread gui2( [&]() {
        queue.cancel();
        done2 = true;
    } );
    const bool didNotWait2 = waitFor( done2, 500 );
    g_release = true;
    worker2.join();
    gui2.join();
    ASSERT_TRUE( didNotWait2 );
    queue.finish( ParkingPayload( 9 ), 1.0 );
    std::atomic<bool> returned( false );
    bool got = false;
    dynamic_prewarm::BuildJob waited;
    std::thread worker3( [&]() {
        ParkingQueue::SourcePtr s;
        got = queue.waitTake( waited, s );
        returned = true;
    } );
    const bool returnedEarly = waitFor( returned, 200 );
    dynamic_prewarm::BuildJob f = job;
    f.tuple = distinctTuple( 6 );
    ASSERT_TRUE( queue.submit( f, source, false ) );
    const bool returnedLater = waitFor( returned, 5000 );
    if( !returnedLater ) queue.stop();
    worker3.join();
    ASSERT_FALSE( returnedEarly );
    ASSERT_TRUE( returnedLater );
    ASSERT_TRUE( got );
    ASSERT_TRUE( sameBuild( waited, f ) ); // E went with the cancel; F is the next job
    queue.stop();
    resetParking();
}

namespace
{
// A payload whose free costs g_freeCost on the fake clock g_clock, and records when it started (r5, pass on 1cd33c83, A2).
double g_clock = 0.0;
double g_freeCost = 0.0;
std::vector<double> g_freeStarts;
struct CostlyFreePayload
{
    int value = 0;
    CostlyFreePayload( void ) = default;
    explicit CostlyFreePayload( int v ) : value( v ) {}
    CostlyFreePayload( CostlyFreePayload &&other ) noexcept : value( other.value ) { other.value = 0; }
    CostlyFreePayload &operator=( CostlyFreePayload &&other ) noexcept
    {
        value = other.value;
        other.value = 0;
        return *this;
    }
    ~CostlyFreePayload()
    {
        if( value == 0 ) return;
        g_freeStarts.push_back( g_clock );
        g_clock += g_freeCost;
    }
};
using CostlyFreeQueue = dynamic_prewarm::AsyncBuildQueue<AsyncFakeSource, CostlyFreePayload>;
} // namespace

TEST(LookAssistDynamic, PrewarmWorkerPlayingDrainAdmitsEachFreeOfACancelledResult)
{
    // CPU-S1-FS-PLAY-FREEZE-940MS-2 r5 (adversary pass on 1cd33c83, A2): a cancel left pending (the worker held the mutex) was
    // applied inside the next playing drain by freeing every finished result at once, before admit() was asked, so the drain ran
    // past its entry deadline by every free. Each free of a cancelled result is a unit: admitted before the deadline, one at a
    // time; the rest wait for the next call and never count as outstanding or get installed. TIMING-BOUND-SWEEP on a fake clock:
    // start offset x free cost x result count; every free starts before the deadline.
    const double deadline = dynamic_prewarm::kSliceBudgetMs;
    const double starts[] = { 0.0, 4.0, 5.9, 5.99, 6.001 };
    const double freeCosts[] = { 0.05, 1.0, 3.0, 7.0 };
    const int counts[] = { 1, 2, 4 };
    int cases = 0;
    for( const double start : starts )
    {
        for( const double freeCost : freeCosts )
        {
            for( const int count : counts )
            {
                resetParking();
                CostlyFreeQueue queue;
                const CostlyFreeQueue::SourcePtr source = std::make_shared<const AsyncFakeSource>();
                dynamic_prewarm::BuildJob job;
                job.baseGen = 3;
                job.epoch = 3;
                for( int i = 0; i < count; ++i ) // finished results of the cancelled identity
                {
                    job.tuple = distinctTuple( i );
                    ASSERT_TRUE( queue.submit( job, source, false ) );
                    dynamic_prewarm::BuildJob taken;
                    CostlyFreeQueue::SourcePtr src;
                    ASSERT_TRUE( queue.take( taken, src ) );
                    queue.finish( CostlyFreePayload( 100 + i ), 1.0 );
                }
                job.tuple = distinctTuple( 50 ); // the worker takes it while holding the mutex, and parks
                ASSERT_TRUE( queue.submit( job, source, false ) );
                std::thread worker( [&queue]() {
                    dynamic_prewarm::BuildJob t;
                    CostlyFreeQueue::SourcePtr held( new AsyncFakeSource(), []( const AsyncFakeSource *s ) {
                        parkHere();
                        delete s;
                    } );
                    queue.take( t, held );
                } );
                ASSERT_TRUE( waitFor( g_parked, 5000 ) );
                std::atomic<bool> done( false );
                std::thread gui( [&]() {
                    queue.cancel();
                    done = true;
                } );
                const bool didNotWait = waitFor( done, 500 );
                g_release = true;
                worker.join();
                gui.join();
                ASSERT_TRUE( didNotWait );
                g_freeStarts.clear();
                g_freeCost = freeCost;
                g_clock = start;
                const auto beforeDeadline = []() { return g_clock < dynamic_prewarm::kSliceBudgetMs; };
                size_t installed = 0;
                queue.drain( 3, 4, [&installed]( const dynamic_prewarm::BuildJob &, CostlyFreePayload && ) { ++installed; },
                             beforeDeadline, CostlyFreeQueue::LockMode::Try );
                ASSERT_EQ( static_cast<size_t>( 0 ), installed );
                for( const double s : g_freeStarts ) ASSERT_TRUE( s < deadline );
                size_t expected = 0;
                for( double t = start; expected < static_cast<size_t>( count ) && t < deadline; t += freeCost ) ++expected;
                ASSERT_EQ( expected, g_freeStarts.size() );
                ASSERT_EQ( static_cast<size_t>( 1 ), queue.outstanding( 3, 3 ) ); // only the job in flight; cancelled results never count
                // Finish the job in flight, then a not-playing drain frees the rest and installs nothing cancelled.
                g_clock = 0.0;
                g_freeCost = 0.0;
                queue.finish( CostlyFreePayload( 7 ), 1.0 );
                queue.drain( 3, 4, [&installed]( const dynamic_prewarm::BuildJob &, CostlyFreePayload && ) { ++installed; } );
                ASSERT_EQ( static_cast<size_t>( 0 ), installed );
                ASSERT_EQ( static_cast<size_t>( count + 1 ), g_freeStarts.size() );
                g_freeStarts.clear();
                ++cases;
            }
        }
    }
    ASSERT_EQ( 5 * 4 * 3, cases );
    g_clock = 0.0;
    g_freeCost = 0.0;
    resetParking();
}

namespace
{
// A queued job's snapshot whose free (the last reference: a processing clone, processingFreeClone) costs g_freeCost on the fake
// clock g_clock and records when it started (r6, Grok CoS G1 on 312a41f8 / adversary 312a41f8-A8).
AsyncFakeQueue::SourcePtr costlyFreeSource( void )
{
    return AsyncFakeQueue::SourcePtr( new AsyncFakeSource(), []( const AsyncFakeSource *s ) {
        g_freeStarts.push_back( g_clock );
        g_clock += g_freeCost;
        delete s;
    } );
}
} // namespace

TEST(LookAssistDynamic, PrewarmWorkerPlayingDrainAdmitsEachFreeOfADroppedQueuedSnapshot)
{
    // CPU-S1-FS-PLAY-FREEZE-940MS-2 r6 (Grok CoS G1 on 312a41f8; adversary 312a41f8-A8): a queued job holds its snapshot
    // (shared_ptr), and the queue may hold its LAST reference once the snapshot was replaced. The playing drain's prune of the
    // other identity's queued jobs (erase) and a pending cancel it applies (m_queue.clear) destroyed them under the queue mutex
    // BEFORE admit() was asked, so the drain ran past its entry deadline by every snapshot free. Each such free is a unit:
    // admitted before the deadline, one at a time, after the unlock; the rest wait for the next call.
    // TIMING-BOUND-SWEEP on a fake clock: drop route (prune, pending cancel) x start offset x free cost x queued count.
    const double deadline = dynamic_prewarm::kSliceBudgetMs;
    const double starts[] = { 0.0, 4.0, 5.9, 5.99, 6.001 };
    const double freeCosts[] = { 0.05, 1.0, 3.0, 7.0 };
    const int counts[] = { 1, 2, 4 };
    int cases = 0;
    for( int route = 0; route < 2; ++route ) // 0: prune of an older epoch; 1: a cancel left pending, applied by the drain
    {
        for( const double start : starts )
        {
            for( const double freeCost : freeCosts )
            {
                for( const int count : counts )
                {
                    resetParking();
                    g_freeStarts.clear();
                    g_freeCost = 0.0;
                    g_clock = 0.0;
                    AsyncFakeQueue queue;
                    const AsyncFakeQueue::SourcePtr source = std::make_shared<const AsyncFakeSource>();
                    std::thread worker;
                    if( route == 1 )
                    {
                        dynamic_prewarm::BuildJob first;
                        first.baseGen = 3;
                        first.epoch = 3;
                        first.tuple = distinctTuple( 50 ); // the worker takes it while holding the mutex, and parks
                        ASSERT_TRUE( queue.submit( first, source, false ) );
                    }
                    dynamic_prewarm::BuildJob job;
                    job.baseGen = 3;
                    job.epoch = route == 0 ? 2 : 3;
                    for( int i = 0; i < count; ++i )
                    {
                        job.tuple = distinctTuple( i );
                        ASSERT_TRUE( queue.submit( job, costlyFreeSource(), false ) );
                    }
                    if( route == 1 )
                    {
                        worker = std::thread( [&queue]() {
                            dynamic_prewarm::BuildJob t;
                            AsyncFakeQueue::SourcePtr held( new AsyncFakeSource(), []( const AsyncFakeSource *s ) {
                                parkHere();
                                delete s;
                            } );
                            queue.take( t, held );
                        } );
                        ASSERT_TRUE( waitFor( g_parked, 5000 ) );
                        std::atomic<bool> done( false );
                        std::thread gui( [&]() {
                            queue.cancel();
                            done = true;
                        } );
                        const bool didNotWait = waitFor( done, 500 );
                        g_release = true;
                        worker.join();
                        gui.join();
                        ASSERT_TRUE( didNotWait );
                    }
                    ASSERT_EQ( static_cast<size_t>( 0 ), g_freeStarts.size() ); // nothing freed yet
                    g_freeCost = freeCost;
                    g_clock = start;
                    const auto beforeDeadline = []() { return g_clock < dynamic_prewarm::kSliceBudgetMs; };
                    size_t installed = 0;
                    queue.drain( 3, 3, [&installed]( const dynamic_prewarm::BuildJob &, int && ) { ++installed; }, beforeDeadline,
                                 AsyncFakeQueue::LockMode::Try );
                    ASSERT_EQ( static_cast<size_t>( 0 ), installed );
                    for( const double s : g_freeStarts ) ASSERT_TRUE( s < deadline );
                    size_t expected = 0;
                    for( double t = start; expected < static_cast<size_t>( count ) && t < deadline; t += freeCost ) ++expected;
                    ASSERT_EQ( expected, g_freeStarts.size() );
                    // A not-playing drain frees the rest; none is installed.
                    g_clock = 0.0;
                    g_freeCost = 0.0;
                    queue.drain( 3, 3, [&installed]( const dynamic_prewarm::BuildJob &, int && ) { ++installed; } );
                    ASSERT_EQ( static_cast<size_t>( 0 ), installed );
                    ASSERT_EQ( static_cast<size_t>( count ), g_freeStarts.size() );
                    g_freeStarts.clear();
                    ++cases;
                }
            }
        }
    }
    ASSERT_EQ( 2 * 5 * 4 * 3, cases );
    g_clock = 0.0;
    g_freeCost = 0.0;
    resetParking();
}

namespace
{
// Frees a snapshot and asks, from another thread, whether the queue mutexes are free at that moment (outstanding() takes
// both). A free run under either leaves that thread waiting past the bound and is counted (r6, Grok CoS G1 / adversary
// 312a41f8-A8; pass on c818b417, A2: drain's function-wide m_stagedMutex).
struct QueueMutexProbe
{
    AsyncFakeQueue *queue = nullptr;
    int frees = 0;
    int freesUnderMutex = 0;
    std::vector<std::thread> askers;
    void joinAll( void )
    {
        for( std::thread &t : askers ) t.join();
        askers.clear();
    }
};

AsyncFakeQueue::SourcePtr probedSource( QueueMutexProbe &probe )
{
    return AsyncFakeQueue::SourcePtr( new AsyncFakeSource(), [&probe]( const AsyncFakeSource *s ) {
        std::shared_ptr<std::atomic<bool>> got = std::make_shared<std::atomic<bool>>( false );
        AsyncFakeQueue *q = probe.queue;
        probe.askers.emplace_back( [q, got]() {
            q->outstanding( 3, 3 ); // takes BOTH queue mutexes: m_stagedMutex, then m_mutex (pass on c818b417, A2)
            got->store( true );
        } );
        if( !waitFor( *got, 300 ) ) ++probe.freesUnderMutex;
        ++probe.frees;
        delete s;
    } );
}
} // namespace

TEST(LookAssistDynamic, PrewarmWorkerNeverFreesAQueuedSnapshotUnderTheQueueMutex)
{
    // r6 (Grok CoS G1 on 312a41f8; adversary 312a41f8-A8 and its siblings): every route that drops a queued job's snapshot frees
    // it after the queue mutex is released: the drain's prune, a cancel left pending and applied by a submit, by the worker's
    // take or by a drain, cancelAndWaitIdle and stop. A free under the mutex makes every other holder (the worker, a Wait call)
    // wait behind processingFreeClone.
    dynamic_prewarm::BuildJob job;
    job.baseGen = 3;
    job.epoch = 2;
    for( int route = 0; route < 6; ++route )
    {
        QueueMutexProbe probe;
        {
            AsyncFakeQueue queue;
            probe.queue = &queue;
            const AsyncFakeQueue::SourcePtr source = std::make_shared<const AsyncFakeSource>();
            if( route >= 1 && route <= 3 )
            {
                dynamic_prewarm::BuildJob first;
                first.baseGen = 3;
                first.epoch = 3;
                first.tuple = distinctTuple( 50 ); // the worker takes it while holding the mutex, and parks
                ASSERT_TRUE( queue.submit( first, source, false ) );
            }
            for( int i = 0; i < 2; ++i )
            {
                job.tuple = distinctTuple( i );
                ASSERT_TRUE( queue.submit( job, probedSource( probe ), false ) );
            }
            if( route >= 1 && route <= 3 ) // a cancel left pending while the worker holds the mutex
            {
                resetParking();
                std::thread worker( [&queue]() {
                    dynamic_prewarm::BuildJob t;
                    AsyncFakeQueue::SourcePtr held( new AsyncFakeSource(), []( const AsyncFakeSource *s ) {
                        parkHere();
                        delete s;
                    } );
                    queue.take( t, held );
                } );
                ASSERT_TRUE( waitFor( g_parked, 5000 ) );
                queue.cancel();
                g_release = true;
                worker.join();
                resetParking();
            }
            const auto none = []( const dynamic_prewarm::BuildJob &, int && ) {};
            switch( route )
            {
            case 0: // the drain's prune of an older epoch
                queue.drain( 3, 3, none );
                break;
            case 1: // the pending cancel applied by a submit, then a drain
                job.epoch = 3;
                job.tuple = distinctTuple( 60 );
                queue.submit( job, source, false, AsyncFakeQueue::LockMode::Try );
                job.epoch = 2;
                queue.drain( 3, 3, none );
                break;
            case 2: // the pending cancel applied by the worker's take, then a drain
            {
                dynamic_prewarm::BuildJob t;
                AsyncFakeQueue::SourcePtr s;
                queue.take( t, s );
                queue.drain( 3, 3, none );
                break;
            }
            case 3: // the pending cancel applied by a playing drain
                queue.drain( 3, 3, none, AsyncFakeQueue::AdmitAll(), AsyncFakeQueue::LockMode::Try );
                break;
            case 4:
                queue.cancelAndWaitIdle();
                break;
            default:
                queue.stop();
                break;
            }
            probe.joinAll();
            ASSERT_EQ( 2, probe.frees );
        }
        ASSERT_EQ( 0, probe.freesUnderMutex );
    }
    resetParking();
}

namespace
{
// Every operator delete of this test binary is counted while g_countDeletes is set (r6, adversary pass on c818b417, A1: a
// pop_front of the dropped list freed a deque block between admit() and the snapshot free).
std::atomic<bool> g_countDeletes( false );
std::atomic<int> g_deletesCounted( 0 );
std::atomic<int> g_newsCounted( 0 ); // r6 (pass on fc855405, A1): allocations, counted under the same arming
} // namespace

void *operator new( std::size_t n )
{
    if( g_countDeletes.load( std::memory_order_relaxed ) ) g_newsCounted.fetch_add( 1, std::memory_order_relaxed );
    void *p = std::malloc( n == 0 ? 1 : n );
    if( !p ) throw std::bad_alloc();
    return p;
}
void operator delete( void *p ) noexcept
{
    if( p && g_countDeletes.load( std::memory_order_relaxed ) ) g_deletesCounted.fetch_add( 1, std::memory_order_relaxed );
    std::free( p );
}
void operator delete( void *p, std::size_t ) noexcept
{
    ::operator delete( p );
}

TEST(LookAssistDynamic, PrewarmWorkerAdmittedSnapshotFreeHasNoAllocatorWorkBeforeIt)
{
    // r6 (adversary pass on c818b417, A1): admit() at 5.990 ms, then a deque block free under the mutex, and the snapshot free
    // started after the deadline. Twenty-four stale queued jobs (more than one deque block); every admitted unit's snapshot free
    // must be the first deallocation after its admit() returned.
    AsyncFakeQueue queue;
    std::vector<int> seenBefore;
    seenBefore.reserve( 64 );
    dynamic_prewarm::BuildJob job;
    job.baseGen = 3;
    job.epoch = 2;
    const int n = 24;
    for( int i = 0; i < n; ++i )
    {
        job.tuple = distinctTuple( i );
        ASSERT_TRUE( queue.submit( job,
                                   AsyncFakeQueue::SourcePtr( new AsyncFakeSource(),
                                                              [&seenBefore]( const AsyncFakeSource *s ) {
                                                                  const int seen = g_deletesCounted.load();
                                                                  g_countDeletes = false;
                                                                  seenBefore.push_back( seen );
                                                                  delete s;
                                                              } ),
                                   false ) );
    }
    const auto armAtAdmit = []() {
        g_deletesCounted = 0;
        g_countDeletes = true;
        return true;
    };
    queue.drain( 3, 3, []( const dynamic_prewarm::BuildJob &, int && ) {}, armAtAdmit, AsyncFakeQueue::LockMode::Try );
    g_countDeletes = false;
    ASSERT_EQ( static_cast<size_t>( n ), seenBefore.size() );
    for( const int seen : seenBefore ) ASSERT_EQ( 0, seen );
}

TEST(LookAssistDynamic, PrewarmWorkerDrainDoesNoAllocatorWorkAfterItsLastAdmittedUnit)
{
    // r6 (adversary pass on fc855405, A1): one ready result admitted at 5.990 ms, its install returning at 7.100 ms, the queue
    // empty. The next iteration of drain built two std::deque locals (four MinGW allocations) and freed them at the empty exit,
    // all after the deadline and without an admission. From the end of the last admitted unit to drain's return there is no
    // operator new and no operator delete (kind 0, an install, armed when it returns). Kinds 1 and 2 (a dropped payload, a
    // dropped snapshot) check that the one unit is the only admission.
    for( int kind = 0; kind < 3; ++kind )
    {
        AsyncFakeQueue queue;
        const AsyncFakeQueue::SourcePtr source = std::make_shared<const AsyncFakeSource>();
        dynamic_prewarm::BuildJob job;
        job.baseGen = 3;
        job.epoch = kind == 1 ? 2 : 3; // kind 1: a finished result of another identity, dropped by the drain
        job.tuple = distinctTuple( 1 );
        if( kind == 2 )
        {
            job.epoch = 2; // a queued job of another identity: its snapshot is the unit
            ASSERT_TRUE( queue.submit( job, std::make_shared<const AsyncFakeSource>(), false ) );
        }
        else
        {
            ASSERT_TRUE( queue.submit( job, source, false ) );
            dynamic_prewarm::BuildJob taken;
            AsyncFakeQueue::SourcePtr src;
            ASSERT_TRUE( queue.take( taken, src ) );
            queue.finish( 5, 1.0 );
        }
        int admits = 0;
        const auto admit = [&admits]() {
            ++admits;
            g_countDeletes = false; // a later admission would end the window
            return true;
        };
        const auto install = []( const dynamic_prewarm::BuildJob &, int && ) {};
        // Arm at the end of the unit: the install returns, or the dropped unit's free ran (both happen after the unlock, and
        // the only allocator calls after that point are the ones this test forbids).
        g_newsCounted = 0;
        g_deletesCounted = 0;
        queue.drain( 3, 3,
                     [&install]( const dynamic_prewarm::BuildJob &j, int &&p ) {
                         install( j, std::move( p ) );
                         g_newsCounted = 0;
                         g_deletesCounted = 0;
                         g_countDeletes = true;
                     },
                     admit, AsyncFakeQueue::LockMode::Try );
        const bool armedAtEnd = g_countDeletes.load();
        g_countDeletes = false;
        ASSERT_EQ( 1, admits );
        if( kind == 0 )
        {
            ASSERT_TRUE( armedAtEnd );
            ASSERT_EQ( 0, g_newsCounted.load() );
            ASSERT_EQ( 1, g_deletesCounted.load() ); // the installed unit's own result node, and nothing else
        }
    }
}

TEST(LookAssistDynamic, PrewarmWorkerPlayingDrainAllocatesNothingBeforeItsFirstAdmit)
{
    // r7 (adversary pass on 96220c89, A1): drain published the staged jobs (a queue node per accepted one, and a dropped-reference
    // node per staged one) and compacted the stale staged ones (a node each) BEFORE its first admit(), so a playing drain entered
    // at 6.001 ms allocated and then admitted nothing. TIMING-BOUND-SWEEP: every subset of five staged kinds (a fresh render miss,
    // a fresh walk build, a stale one, a duplicate of the build in flight, a duplicate of a queued build) x the drain's entry
    // offset x the cost of one snapshot free, on a fake clock. The whole call does no operator new; nothing allocates or frees
    // before the first admit(); a call entered at or past the deadline does no allocator work at all; each dropped snapshot is
    // freed only by a unit admitted before the deadline.
    const double deadline = dynamic_prewarm::kSliceBudgetMs;
    const double starts[] = { 0.0, 4.0, 5.99, 6.0, 6.001, 50.0 };
    const double freeCosts[] = { 0.05, 3.0 };
    const int stagedTuples[] = { 5, 6, 7, 1, 2 };
    int cases = 0;
    for( int mask = 0; mask < 32; ++mask )
    {
        for( const double start : starts )
        {
            for( const double freeCost : freeCosts )
            {
                resetParking();
                double now = 0.0;
                int freed = 0;
                AsyncFakeQueue queue;
                const AsyncFakeQueue::SourcePtr source = std::make_shared<const AsyncFakeSource>();
                const auto costlySource = [&now, &freed, freeCost]() {
                    return AsyncFakeQueue::SourcePtr( new AsyncFakeSource(), [&now, &freed, freeCost]( const AsyncFakeSource *s ) {
                        now += freeCost;
                        ++freed;
                        delete s;
                    } );
                };
                dynamic_prewarm::BuildJob job;
                job.baseGen = 3;
                job.epoch = 3;
                job.walkStamp = 5;
                job.tuple = distinctTuple( 1 );
                ASSERT_TRUE( queue.submit( job, source, false ) ); // the worker takes it below: in flight
                job.tuple = distinctTuple( 2 );
                ASSERT_TRUE( queue.submit( job, source, false ) ); // stays queued
                std::thread holder( [&queue]() {
                    dynamic_prewarm::BuildJob t;
                    AsyncFakeQueue::SourcePtr held( new AsyncFakeSource(), []( const AsyncFakeSource *s ) {
                        parkHere();
                        delete s;
                    } );
                    queue.take( t, held );
                } );
                ASSERT_TRUE( waitFor( g_parked, 5000 ) );
                int dropped = 0;
                int fresh = 0;
                for( int k = 0; k < 5; ++k )
                {
                    if( !( mask & ( 1 << k ) ) ) continue;
                    dynamic_prewarm::BuildJob s = job;
                    s.tuple = distinctTuple( stagedTuples[k] );
                    s.epoch = k == 2 ? 2 : 3;
                    s.walkStamp = k == 0 ? 0 : 9;
                    queue.submit( s, costlySource(), k == 0, AsyncFakeQueue::LockMode::Try );
                    if( k < 2 ) ++fresh;
                    else ++dropped;
                }
                g_release = true;
                holder.join();
                resetParking();
                now = start;
                freed = 0;
                int admits = 0;
                int newsAtFirstAdmit = -1;
                int deletesAtFirstAdmit = -1;
                const auto admit = [&]() {
                    if( admits++ == 0 )
                    {
                        newsAtFirstAdmit = g_newsCounted.load();
                        deletesAtFirstAdmit = g_deletesCounted.load();
                    }
                    return now < deadline;
                };
                g_newsCounted = 0;
                g_deletesCounted = 0;
                g_countDeletes = true;
                queue.drain( 3, 3, []( const dynamic_prewarm::BuildJob &, int && ) {}, admit, AsyncFakeQueue::LockMode::Try );
                g_countDeletes = false;
                const int news = g_newsCounted.load();
                const int deletes = g_deletesCounted.load();
                ASSERT_EQ( 0, news );
                if( admits > 0 )
                {
                    ASSERT_EQ( 0, newsAtFirstAdmit );
                    ASSERT_EQ( 0, deletesAtFirstAdmit );
                }
                if( admits == 0 || start >= deadline ) ASSERT_EQ( 0, deletes );
                int expectedFreed = 0;
                for( double t = start; expectedFreed < dropped && t < deadline; t += freeCost ) ++expectedFreed;
                ASSERT_EQ( expectedFreed, freed );
                // The fresh staged jobs were published: in flight + the queued one + each fresh one.
                ASSERT_EQ( static_cast<size_t>( 2 + fresh ), queue.outstanding( 3, 3 ) );
                ++cases;
            }
        }
    }
    ASSERT_EQ( 32 * 6 * 2, cases );
}

TEST(LookAssistDynamic, PrewarmWorkerRenewedRenderMissPublishesItsStagedJobFirst)
{
    // r7 (adversary pass on 96220c89, A2): a walk build C, then render misses A, B and A again, all staged while the worker holds
    // the queue mutex. A is the frame on screen now, so the publish puts it first: A, B, C (the front flag alone left A where it
    // was, and the worker built B first).
    resetParking();
    AsyncFakeQueue queue;
    const AsyncFakeQueue::SourcePtr source = std::make_shared<const AsyncFakeSource>();
    dynamic_prewarm::BuildJob job;
    job.baseGen = 3;
    job.epoch = 3;
    job.walkStamp = 0;
    job.tuple = distinctTuple( 1 );
    ASSERT_TRUE( queue.submit( job, source, false ) );
    std::thread holder( [&queue]() {
        dynamic_prewarm::BuildJob t;
        AsyncFakeQueue::SourcePtr held( new AsyncFakeSource(), []( const AsyncFakeSource *s ) {
            parkHere();
            delete s;
        } );
        queue.take( t, held );
    } );
    ASSERT_TRUE( waitFor( g_parked, 5000 ) );
    dynamic_prewarm::BuildJob a = job;
    a.tuple = distinctTuple( 5 );
    dynamic_prewarm::BuildJob b = job;
    b.tuple = distinctTuple( 10 );
    dynamic_prewarm::BuildJob c = job;
    c.tuple = distinctTuple( 15 );
    c.walkStamp = 4;
    const bool stagedC = queue.submit( c, source, false, AsyncFakeQueue::LockMode::Try );
    const bool stagedA = queue.submit( a, source, true, AsyncFakeQueue::LockMode::Try );
    const bool stagedB = queue.submit( b, source, true, AsyncFakeQueue::LockMode::Try );
    const bool renewedA = queue.submit( a, source, true, AsyncFakeQueue::LockMode::Try );
    g_release = true;
    holder.join();
    resetParking();
    ASSERT_TRUE( stagedC );
    ASSERT_TRUE( stagedA );
    ASSERT_TRUE( stagedB );
    ASSERT_FALSE( renewedA );
    queue.drain( 3, 3, []( const dynamic_prewarm::BuildJob &, int && ) {} );
    dynamic_prewarm::BuildJob taken;
    AsyncFakeQueue::SourcePtr src;
    ASSERT_TRUE( queue.take( taken, src ) );
    ASSERT_TRUE( sameBuild( taken, a ) );
    ASSERT_TRUE( queue.take( taken, src ) );
    ASSERT_TRUE( sameBuild( taken, b ) );
    ASSERT_TRUE( queue.take( taken, src ) );
    ASSERT_TRUE( sameBuild( taken, c ) );
}

TEST(LookAssistDynamic, PrewarmWorkerClipFreeWaitsForTheBuildInFlight)
{
    // Adversary pass on a86c7e0b, A1: a build in flight reads clip memory through its snapshot's clone, so the clip free waits
    // for it (cancelAndWaitIdle) and drops the queued and finished work. The waiter returns only after the build finished.
    AsyncFakeQueue queue;
    const AsyncFakeQueue::SourcePtr source = std::make_shared<const AsyncFakeSource>();
    std::atomic<bool> release( false );
    std::atomic<int> seq( 0 );
    int finishedAt = 0;
    int returnedAt = 0;
    std::thread workerThread( [&]() {
        dynamic_prewarm::BuildJob job;
        AsyncFakeQueue::SourcePtr src;
        while( queue.waitTake( job, src ) )
        {
            while( !release.load() ) std::this_thread::yield();
            finishedAt = ++seq;
            queue.finish( 1, 68.0 );
        }
    } );
    dynamic_prewarm::BuildJob job;
    job.baseGen = 2;
    job.epoch = 2;
    for( int i = 0; i < 3; ++i )
    {
        job.tuple = distinctTuple( i );
        ASSERT_TRUE( queue.submit( job, source, false ) );
    }
    // Bounded by a spin count, not a clock (no duration site in the test: adversary pass on f5075fe1, A1).
    for( long spins = 0; queue.idle() && spins < 400000000L; ++spins ) std::this_thread::yield();
    ASSERT_FALSE( queue.idle() ); // the worker holds the first job
    std::thread freer( [&]() {
        queue.cancelAndWaitIdle();
        returnedAt = ++seq;
    } );
    release.store( true );
    freer.join();
    ASSERT_TRUE( finishedAt > 0 );
    ASSERT_TRUE( returnedAt > finishedAt );
    ASSERT_EQ( static_cast<size_t>( 0 ), queue.outstanding( 2, 2 ) ); // the two queued jobs and the finished result are gone
    queue.stop();
    workerThread.join();
}

TEST(LookAssistDynamic, PrewarmRecordAddedAfterAFoldFollowsTheFoldedPasses)
{
    // Adversary pass on a86c7e0b, A9: R1..R66 wait (R65, R66 folded); a flush writes R1..R64 and fails on the overflow line;
    // R67 then ends. It must be written after the R65/R66 aggregate, never before it.
    dynamic_prewarm::DeferredRecords pending;
    dynamic_prewarm::DeferredRecordWriter writer;
    for( int i = 1; i <= 66; ++i ) pending.add( numberedPass( i ) );
    ASSERT_EQ( 1, pending.overflowCount == 2 ? 1 : 0 );
    std::vector<int> written;
    bool overflowUp = false;
    const auto writeRecord = [&written]( const PassStats &p ) { written.push_back( p.tuples ); return true; };
    const auto writeOverflow = [&written, &overflowUp]( const dynamic_prewarm::DeferredRecords &w ) {
        if( !overflowUp ) return false;
        written.push_back( -w.overflowCount );
        return true;
    };
    const dynamic_prewarm::FlushResult first = writer.flush( pending, writeRecord, writeOverflow );
    ASSERT_EQ( static_cast<size_t>( 64 ), first.written );
    pending.add( numberedPass( 67 ) );
    overflowUp = true;
    writer.flush( pending, writeRecord, writeOverflow );
    // R1..R64, then the aggregate (R65, R66 and R67 folded in order behind it), and nothing written before it out of order.
    ASSERT_EQ( static_cast<size_t>( 65 ), written.size() );
    for( int i = 0; i < 64; ++i ) ASSERT_EQ( numberedPass( i + 1 ).tuples, written[static_cast<size_t>( i )] );
    ASSERT_EQ( -3, written[64] );
}

TEST(LookAssistDynamic, PrewarmDroppedCountIsReportedByAnEmptyCleanFlush)
{
    // Adversary pass on a86c7e0b, A11: R1 dropped at the bound; the next flush writes R2 but the dropped-count line fails; the
    // last flush (shutdown, or a paused redraw) holds nothing. It must still report the count.
    dynamic_prewarm::DeferredRecords pending;
    dynamic_prewarm::DeferredRecordWriter writer;
    const auto writeFail = []( const PassStats & ) { return false; };
    const auto overflowFail = []( const dynamic_prewarm::DeferredRecords & ) { return false; };
    const auto writeOk = []( const PassStats & ) { return true; };
    const auto overflowOk = []( const dynamic_prewarm::DeferredRecords & ) { return true; };
    pending.add( numberedPass( 1 ) );
    for( int i = 0; i < dynamic_prewarm::DeferredRecordWriter::kMaxFlushAttempts; ++i ) writer.flush( pending, writeFail, overflowFail );
    ASSERT_EQ( static_cast<size_t>( 1 ), writer.droppedRecords );
    pending.add( numberedPass( 2 ) );
    const dynamic_prewarm::FlushResult wrote = writer.flush( pending, writeOk, overflowOk );
    ASSERT_FALSE( writer.reportDropped( wrote, []( size_t ) { return false; } ) );
    ASSERT_EQ( static_cast<size_t>( 1 ), writer.droppedRecords );
    const dynamic_prewarm::FlushResult empty = writer.flush( pending, writeOk, overflowOk );
    ASSERT_EQ( static_cast<size_t>( 0 ), empty.written );
    size_t reported = 0;
    ASSERT_TRUE( writer.reportDropped( empty, [&reported]( size_t n ) { reported = n; return true; } ) );
    ASSERT_EQ( static_cast<size_t>( 1 ), reported );
    ASSERT_EQ( static_cast<size_t>( 0 ), writer.droppedRecords );
}

TEST(LookAssistDynamic, PrewarmWorkerThreadBuildsEveryJobAndJoins)
{
    // The production shape: one std::thread looping on waitTake, the GUI side draining. Every job is built and installed once,
    // in submit order; stop() then ends the loop and the thread joins.
    AsyncFakeQueue queue;
    const AsyncFakeQueue::SourcePtr source = std::make_shared<const AsyncFakeSource>();
    std::thread workerThread( [&queue]() {
        dynamic_prewarm::BuildJob job;
        AsyncFakeQueue::SourcePtr src;
        while( queue.waitTake( job, src ) )
        {
            queue.finish( job.tuple.exposure, 0.5 );
        }
    } );
    dynamic_prewarm::BuildJob job;
    job.baseGen = 4;
    job.epoch = 4;
    const int n = 200;
    for( int i = 0; i < n; ++i )
    {
        job.tuple = distinctTuple( i );
        ASSERT_TRUE( queue.submit( job, source, false ) );
    }
    std::vector<int> installed;
    for( long spins = 0; static_cast<int>( installed.size() ) < n && spins < 400000000L; ++spins )
    {
        queue.drain( 4, 4, [&installed]( const dynamic_prewarm::BuildJob &, int &&payload ) { installed.push_back( payload ); } );
        std::this_thread::yield();
    }
    queue.stop();
    workerThread.join();
    ASSERT_EQ( n, static_cast<int>( installed.size() ) );
    for( int i = 0; i < n; ++i ) ASSERT_EQ( distinctTuple( i ).exposure, installed[static_cast<size_t>( i )] );
}

// CPU-S1-FS-PLAY-FREEZE-940MS-2 r8 (adversary pass on 2e2afb24, A1-A4). The tests below use API this round adds. So that they also
// compile and run (and fail) against the 2e2afb24 header, each new call goes through one of these pairs: the header's own method
// when it has it, else what MainWindow did at 2e2afb24.
namespace
{

template <typename Wait>
auto loseBuild( Wait &wait, uint64_t baseGen, uint64_t epoch, int ) -> decltype( wait.lose( baseGen, epoch ), void() )
{
    wait.lose( baseGen, epoch );
}
template <typename Wait>
void loseBuild( Wait &wait, uint64_t, uint64_t, long )
{
    wait.drop();
}

template <typename Wait>
auto lostBuild( const Wait &wait, uint64_t baseGen, uint64_t epoch, int ) -> decltype( wait.lost( baseGen, epoch ) )
{
    return wait.lost( baseGen, epoch );
}
template <typename Wait>
bool lostBuild( const Wait &, uint64_t, uint64_t, long )
{
    return false;
}

// CPU-S1-FS-PLAY-FREEZE-940MS-2 r11 (adversary pass on 4208d8ba, A2): the same pairs for the pass's stamp base; the fallback is what
// 4208d8ba did (any walk's build, whichever pass asked).
template <typename Queue>
auto cancelQueuedOf( Queue &queue, uint64_t baseGen, uint64_t epoch, uint64_t passBase, int )
    -> decltype( queue.cancelQueued( baseGen, epoch, passBase ) )
{
    return queue.cancelQueued( baseGen, epoch, passBase );
}
template <typename Queue>
auto cancelQueuedOf( Queue &queue, uint64_t baseGen, uint64_t epoch, uint64_t, long ) -> decltype( queue.cancelQueued( baseGen, epoch ) )
{
    return queue.cancelQueued( baseGen, epoch );
}
template <typename Start>
auto passBaseOf( const Start &start, int ) -> decltype( start.passBase() )
{
    return start.passBase();
}
template <typename Start>
uint64_t passBaseOf( const Start &start, long )
{
    return start.stamps();
}

// The paused install's cancel: true when the pass must be re-walked.
template <typename Queue, typename Wait>
auto pausedCancel( Queue &queue, Wait &wait, uint64_t baseGen, uint64_t epoch, uint64_t passBase, int )
    -> decltype( cancelQueuedOf( queue, baseGen, epoch, passBase, 0 ) > 0 )
{
    return cancelQueuedOf( queue, baseGen, epoch, passBase, 0 ) > 0 || lostBuild( wait, baseGen, epoch, 0 );
}
template <typename Queue, typename Wait>
bool pausedCancel( Queue &queue, Wait &wait, uint64_t baseGen, uint64_t epoch, uint64_t, long )
{
    const bool handedBuilds = wait.active() || queue.outstanding( baseGen, epoch ) > 0;
    queue.cancel();
    if( !handedBuilds ) wait.drop();
    return handedBuilds;
}

template <typename Queue>
auto leftToWorker( Queue &queue, const dynamic_prewarm::BuildJob &job, int ) -> decltype( queue.leaveToWorker( job ) )
{
    return queue.leaveToWorker( job );
}
template <typename Queue>
bool leftToWorker( Queue &, const dynamic_prewarm::BuildJob &, long )
{
    return false;
}

// CPU-S1-FS-PLAY-FREEZE-940MS-2 r9 (sol r8 on 25abdc4e): the same pairs for this round's API; the fallback is what 25abdc4e did.
template <typename Queue>
auto armPost( Queue &queue, bool on, int ) -> decltype( queue.armInstallPost( on ), void() )
{
    queue.armInstallPost( on );
}
template <typename Queue>
void armPost( Queue &, bool, long )
{
}
template <typename Queue>
auto claimPost( Queue &queue, int ) -> decltype( queue.claimInstallPost() )
{
    return queue.claimInstallPost();
}
template <typename Queue>
bool claimPost( Queue &, long )
{
    return false;
}
template <typename Queue>
auto takePost( Queue &queue, int ) -> decltype( queue.takeInstallPost() )
{
    return queue.takeInstallPost();
}
template <typename Queue>
bool takePost( Queue &, long )
{
    return false;
}
// The production worker loop; at 25abdc4e it was MainWindow's own, which posted nothing.
template <typename Queue, typename Build, typename Post>
auto workerLoop( Queue &queue, const Build &build, const Post &post, int ) -> decltype( queue.runWorker( build, post ), void() )
{
    queue.runWorker( build, post );
}
template <typename Queue, typename Build, typename Post>
void workerLoop( Queue &queue, const Build &build, const Post &, long )
{
    dynamic_prewarm::BuildJob job;
    typename Queue::SourcePtr source;
    while( queue.waitTake( job, source ) )
    {
        auto payload = build( job, *source );
        source.reset();
        queue.finish( std::move( payload ), 1.0 );
    }
}
inline bool walkAbove( bool walk, uint64_t )
{
    return walk;
}
inline bool walkAbove( uint64_t walk, uint64_t passBase )
{
    return walk > passBase;
}
template <typename Job>
auto askedByWalk( const Job &job, uint64_t passBase, int ) -> decltype( bool( job.walk ) )
{
    return walkAbove( job.walk, passBase );
}
template <typename Job>
bool askedByWalk( const Job &, uint64_t, long )
{
    return true;
}
// (4208d8ba took a flag here: a base is never 0 in the model, so it reads as true there.)
template <typename Queue>
auto passOutstanding( const Queue &queue, uint64_t baseGen, uint64_t epoch, uint64_t passBase, int )
    -> decltype( queue.outstanding( baseGen, epoch, passBase ) )
{
    return queue.outstanding( baseGen, epoch, passBase );
}
template <typename Queue>
size_t passOutstanding( const Queue &queue, uint64_t baseGen, uint64_t epoch, uint64_t, long )
{
    return queue.outstanding( baseGen, epoch );
}

// The figures of one append of a record's line.
template <typename Pass>
auto lineFigures( Pass &pass, double workerNow, int heldNow, int )
    -> decltype( pass.captureFigures( workerNow, heldNow ), std::pair<double, int>() )
{
    pass.captureFigures( workerNow, heldNow );
    return std::make_pair( pass.workerMs, pass.held );
}
template <typename Pass>
std::pair<double, int> lineFigures( Pass &, double workerNow, int heldNow, long )
{
    return std::make_pair( workerNow, heldNow );
}

// MainWindow's prewarm window in miniature: prewarm() is prewarmDynamicGpuConfigCacheForActiveCurve, install() is
// installDynamicGpuConfigBuilds and lookup() is dynamicOverrideCacheEntry for a walk; the wiring test pins the same statements
// there. The test plays the worker (take, then finish with payload 1, or 0 for a clone that failed) on the one thread, so a GUI
// call that waited for the build in flight would never return.
struct PrewarmWindowModel
{
    static constexpr uint64_t baseGen = 7;
    static constexpr uint64_t epoch = 3;
    static constexpr uint64_t digest = 0xD16E57u;
    static constexpr size_t maxPrewarm = 248;

    std::vector<Tuple> frames;
    uint64_t curve = digest; // the pass identity of the curve in frames
    bool playing = true;
    double now = 0.0;
    double submitCost = 0.0;       // GUI cost of one submit, on the fake clock
    int failGuiClones = 0;         // the next GUI-thread clones that fail
    std::function<void()> afterCancel; // runs once, right after the paused cancel (the worker finishes there)

    std::vector<AsyncFakeEntry> cache;
    uint64_t useCounter = 100;
    uint64_t prewarmedDigest = 0;
    uint64_t rewalkDigest = 0;
    std::vector<uint64_t> guiBuilds; // tuple keys built on the GUI thread
    AsyncFakeQueue queue;
    AsyncFakeQueue::SourcePtr source = std::make_shared<const AsyncFakeSource>();
    Slicer slicer;
    dynamic_prewarm::WalkStampReservation start;
    dynamic_prewarm::InstallWait wait;
    int posts = 0; // queued GUI calls not delivered yet

    // The worker finishes its build, and posts when the queue says so (runWorker).
    void finish( int payload )
    {
        queue.finish( std::move( payload ), 1.0 );
        if( claimPost( queue, 0 ) ) ++posts;
    }
    // The event loop delivers every queued call (installPostedDynamicGpuConfigBuilds); no draw runs.
    void deliverPosts( void )
    {
        for( ; posts > 0; --posts )
        {
            if( takePost( queue, 0 ) && !playing ) install();
        }
    }
    // A render lookup that misses while playing.
    bool renderMiss( const Tuple &t )
    {
        dynamic_prewarm::BuildJob job;
        job.tuple = t;
        job.baseGen = baseGen;
        job.epoch = epoch;
        return queue.submit( job, source, true, AsyncFakeQueue::LockMode::Try );
    }

    AsyncFakeEntry *find( const Tuple &t )
    {
        for( AsyncFakeEntry &e : cache )
        {
            if( e.exposure == t.exposure && e.temperature == t.temperature && e.tint == t.tint ) return &e;
        }
        return nullptr;
    }
    void put( const Tuple &t, uint64_t stamp )
    {
        AsyncFakeEntry e;
        e.baseConfigGen = baseGen;
        e.exposure = t.exposure;
        e.temperature = t.temperature;
        e.tint = t.tint;
        dynamic_prewarm::installEntry( cache, 256, std::move( e ), stamp, useCounter );
    }
    void abandon( void )
    {
        slicer.reset();
        start.drop();
        rewalkDigest = 0;
    }
    void install( void )
    {
        armPost( queue, !playing, 0 );
        queue.drain( baseGen, epoch, [this]( const dynamic_prewarm::BuildJob &job, int &&payload ) {
            if( payload == 0 )
            {
                if( askedByWalk( job, passBaseOf( start, 0 ), 0 ) ) loseBuild( wait, job.baseGen, job.epoch, 0 );
                return;
            }
            put( job.tuple, job.walkStamp );
        } );
        if( !playing )
        {
            const bool cursorKnown = slicer.active() || slicer.deferred();
            const bool waited = wait.active();
            const uint64_t endedPass = cursorKnown ? ( slicer.active() ? slicer.digest() : slicer.deferredDigest() )
                                     : waited ? wait.digest() : 0;
            const bool rewalk = pausedCancel( queue, wait, baseGen, epoch, passBaseOf( start, 0 ), 0 );
            if( afterCancel )
            {
                const std::function<void()> hook = std::move( afterCancel );
                afterCancel = nullptr;
                hook();
            }
            if( rewalk )
            {
                wait.drop();
                abandon();
                prewarmedDigest = 0;
                rewalkDigest = endedPass;
                return;
            }
        }
        const size_t left = passOutstanding( queue, baseGen, epoch, passBaseOf( start, 0 ), 0 );
        if( wait.settle( left, baseGen, epoch ) ) prewarmedDigest = wait.digest();
    }
    bool lookup( const Tuple &t )
    {
        const uint64_t ws = dynamic_prewarm::walkStamp( start.stamps(), slicer.visitedTuples() );
        if( AsyncFakeEntry *e = find( t ) )
        {
            e->lastUse = dynamic_prewarm::stampOnHit( e->lastUse, ws, useCounter );
            return false;
        }
        dynamic_prewarm::BuildJob job;
        job.tuple = t;
        job.baseGen = baseGen;
        job.epoch = epoch;
        job.walkStamp = ws;
        if( playing )
        {
            now += submitCost;
            return queue.submit( job, source, false, AsyncFakeQueue::LockMode::Try );
        }
        if( leftToWorker( queue, job, 0 ) ) return false;
        if( failGuiClones > 0 )
        {
            --failGuiClones;
            loseBuild( wait, baseGen, epoch, 0 );
            return false;
        }
        guiBuilds.push_back( dynamic_prewarm::tupleKey( t ) );
        put( t, ws );
        return true;
    }
    // One draw's prewarm call; false when the draw does not make it (drawFrame's continue-only gate) or it does not walk.
    bool prewarm( bool mayStart )
    {
        if( !mayStart && !slicer.active() && !slicer.deferred() && ( playing || ( !wait.active() && rewalkDigest == 0 ) ) ) return false;
        now = 0.0;
        install();
        const bool granted = rewalkDigest == curve;
        if( !mayStart && !granted && !slicer.continues( curve, epoch ) )
        {
            abandon();
            return false;
        }
        rewalkDigest = 0;
        if( ( prewarmedDigest == curve && !cache.empty() ) || wait.waiting( curve ) )
        {
            abandon();
            return false;
        }
        if( !slicer.continues( curve, epoch ) )
        {
            start.begin( curve, useCounter, maxPrewarm );
            if( lostBuild( wait, baseGen, epoch, 0 ) || wait.active() ) wait.drop();
        }
        const StepResult s = slicer.stepFrom( 0.0, curve, epoch, Site::Draw, playing, static_cast<int>( frames.size() ), maxPrewarm,
                                              kCompletionBudgetMs, [this]( int f ) { return frames[static_cast<size_t>( f )]; },
                                              [this]( const Tuple &t ) { return lookup( t ); }, [this]() { return now; } );
        if( s.passComplete )
        {
            const size_t left = passOutstanding( queue, baseGen, epoch, passBaseOf( start, 0 ), 0 );
            if( left == 0 && !lostBuild( wait, baseGen, epoch, 0 ) ) prewarmedDigest = curve;
            else wait.begin( curve, baseGen, epoch );
        }
        return true;
    }
    bool workerTakes( dynamic_prewarm::BuildJob &job )
    {
        AsyncFakeQueue::SourcePtr s;
        return queue.take( job, s );
    }
    // Every frame's tuple is in the cache.
    bool covered( void )
    {
        for( const Tuple &t : frames )
        {
            if( !find( t ) ) return false;
        }
        return true;
    }
};

} // namespace

TEST(LookAssistDynamic, PrewarmWorkerFailedCloneNeverCertifiesItsPass)
{
    // r8 (adversary pass on 2e2afb24, A1). Input: the endpoint tuples cached, one middle tuple absent; the worker's clone of it
    // returns nothing. Sweep: the number of tuples, which one is missing, the GUI cost of its submit on both sides of the budget
    // (whether the slice ends before the walk does), and when the empty result is drained: by a playing call, or by the paused
    // draw of Stop. The pass never certifies while the tuple has neither an entry nor a job, and the next start-capable call
    // while playing, or the continue-only Stop redraw, walks it again until it is there.
    int cases = 0;
    int endedBeforeTheWalk = 0;
    const double submitCosts[] = { 0.0, 3.0, 5.999, 6.0, 6.001, 20.0 };
    for( int n = 3; n <= 7; ++n )
    {
        for( int missing = 0; missing < n; ++missing )
        {
            for( const double cost : submitCosts )
            {
                for( int stopFirst = 0; stopFirst < 2; ++stopFirst )
                {
                    PrewarmWindowModel m;
                    m.submitCost = cost;
                    for( int i = 0; i < n; ++i )
                    {
                        m.frames.push_back( distinctTuple( i ) );
                        if( i != missing ) m.put( distinctTuple( i ), 0 );
                    }
                    ASSERT_TRUE( m.prewarm( true ) );
                    if( m.slicer.active() ) ++endedBeforeTheWalk;
                    dynamic_prewarm::BuildJob job;
                    ASSERT_TRUE( m.workerTakes( job ) );
                    ASSERT_TRUE( job.tuple == distinctTuple( missing ) );
                    m.queue.finish( 0, 1.0 ); // the clone failed
                    if( stopFirst )
                    {
                        m.playing = false;
                        ASSERT_TRUE( m.prewarm( false ) );
                        ASSERT_EQ( static_cast<size_t>( 1 ), m.guiBuilds.size() );
                    }
                    else
                    {
                        m.prewarm( true ); // drains the empty result, and ends the walk if the first slice did not
                        ASSERT_TRUE( m.prewarmedDigest != PrewarmWindowModel::digest );
                        for( int call = 0; call < 3 && !m.workerTakes( job ); ++call ) m.prewarm( true );
                        ASSERT_FALSE( m.covered() );
                        ASSERT_TRUE( m.prewarmedDigest != PrewarmWindowModel::digest );
                        m.queue.finish( 1, 1.0 );
                        for( int call = 0; call < 3; ++call ) m.prewarm( true );
                    }
                    ASSERT_TRUE( m.covered() );
                    ASSERT_EQ( PrewarmWindowModel::digest, m.prewarmedDigest );
                    ++cases;
                }
            }
        }
    }
    ASSERT_EQ( 25 * 6 * 2, cases );
    ASSERT_TRUE( endedBeforeTheWalk > 0 && endedBeforeTheWalk < cases ); // both schedules ran
}

TEST(LookAssistDynamic, PrewarmPausedCloneThatFailsNeverCertifiesItsPass)
{
    // r8 (A1's sibling): the not-playing walk's own clone fails. The pass is not certified and the next paused draw walks again.
    for( int failures = 1; failures <= 3; ++failures )
    {
        PrewarmWindowModel m;
        m.playing = false;
        m.failGuiClones = failures;
        for( int i = 0; i < 3; ++i ) m.frames.push_back( distinctTuple( i ) );
        ASSERT_TRUE( m.prewarm( true ) );
        ASSERT_FALSE( m.covered() );
        ASSERT_TRUE( m.prewarmedDigest != PrewarmWindowModel::digest );
        ASSERT_TRUE( m.prewarm( false ) );
        ASSERT_TRUE( m.covered() );
        ASSERT_EQ( PrewarmWindowModel::digest, m.prewarmedDigest );
    }
}

TEST(LookAssistDynamic, PrewarmStopLeavesTheBuildInFlightToTheWorker)
{
    // r8 (adversary pass on 2e2afb24, A2): Stop with one tuple in flight and the rest queued. The paused walk builds the queued
    // ones, once each, and leaves the one in flight (or finished meanwhile) to the worker: every tuple is built exactly once, the
    // paused call returns while the build is still in flight, and the digest is recorded only when its result is installed, with
    // the walk stamp a build made by that walk would have. Sweep: tuple count, which one is in flight, whether the walk had
    // completed at Stop, and when the worker finishes: before the paused drain, between the paused cancel and the walk, or later.
    int cases = 0;
    const double submitCosts[] = { 0.0, 6.0 };
    for( int n = 1; n <= 6; ++n )
    {
        for( int inFlight = 0; inFlight < n; ++inFlight )
        {
            for( const double cost : submitCosts )
            {
                for( int finishAt = 0; finishAt < 3; ++finishAt )
                {
                    PrewarmWindowModel m;
                    m.submitCost = cost;
                    for( int i = 0; i < n; ++i ) m.frames.push_back( distinctTuple( i ) );
                    m.prewarm( true );
                    dynamic_prewarm::BuildJob job;
                    for( int k = 0; k < inFlight; ++k ) // the worker builds the ones before it
                    {
                        while( !m.workerTakes( job ) ) ASSERT_TRUE( m.prewarm( true ) );
                        m.queue.finish( 1, 1.0 );
                    }
                    while( !m.workerTakes( job ) ) ASSERT_TRUE( m.prewarm( true ) );
                    const uint64_t key = dynamic_prewarm::tupleKey( job.tuple );
                    m.playing = false;
                    bool finished = false;
                    if( finishAt == 0 )
                    {
                        m.queue.finish( 1, 1.0 );
                        finished = true;
                    }
                    if( finishAt == 1 )
                    {
                        m.afterCancel = [&m, &finished]() {
                            m.queue.finish( 1, 1.0 );
                            finished = true;
                        };
                    }
                    m.prewarm( false );
                    ASSERT_EQ( finishAt != 2, finished );
                    ASSERT_EQ( 0, static_cast<int>( std::count( m.guiBuilds.begin(), m.guiBuilds.end(), key ) ) );
                    if( !finished )
                    {
                        ASSERT_TRUE( m.prewarmedDigest != PrewarmWindowModel::digest );
                        m.queue.finish( 1, 1.0 );
                    }
                    m.prewarm( false );
                    ASSERT_TRUE( m.covered() );
                    ASSERT_EQ( PrewarmWindowModel::digest, m.prewarmedDigest );
                    std::vector<uint64_t> built = m.guiBuilds;
                    std::sort( built.begin(), built.end() );
                    ASSERT_TRUE( std::adjacent_find( built.begin(), built.end() ) == built.end() );
                    ASSERT_EQ( static_cast<size_t>( n - inFlight - 1 ), built.size() );
                    for( int i = 0; i < n; ++i ) // LRU ranks in walk order
                    {
                        ASSERT_EQ( dynamic_prewarm::walkStamp( m.start.stamps(), static_cast<size_t>( i + 1 ) ),
                                   m.find( distinctTuple( i ) )->lastUse );
                    }
                    ++cases;
                }
            }
        }
    }
    ASSERT_EQ( 21 * 2 * 3, cases );
}

TEST(LookAssistDynamic, PrewarmStagedDuplicateIsNotCountedAsBuilt)
{
    // r8 (adversary pass on 2e2afb24, A4). The worker holds the queue mutex, so a walk's submit is staged. The answer (the pass's
    // built count) is true only for a build the worker does not have: not for one in flight, queued or finished, whoever asked
    // for it first. Every subset of the four kinds x walk or render duplicate; the count equals the builds the publish accepts.
    for( int mask = 0; mask < 16; ++mask )
    {
        for( int front = 0; front < 2; ++front )
        {
            resetParking();
            AsyncFakeQueue queue;
            const AsyncFakeQueue::SourcePtr source = std::make_shared<const AsyncFakeSource>();
            dynamic_prewarm::BuildJob job;
            job.baseGen = 3;
            job.epoch = 3;
            for( int i = 1; i <= 3; ++i ) // 1 finished, 2 in flight (a render job), 3 queued
            {
                job.tuple = distinctTuple( i );
                job.walkStamp = i == 2 ? 0 : 5;
                ASSERT_TRUE( queue.submit( job, source, false ) );
            }
            dynamic_prewarm::BuildJob taken;
            AsyncFakeQueue::SourcePtr src;
            ASSERT_TRUE( queue.take( taken, src ) );
            queue.finish( 1, 1.0 );
            std::thread holder( [&queue]() {
                dynamic_prewarm::BuildJob t;
                AsyncFakeQueue::SourcePtr held( new AsyncFakeSource(), []( const AsyncFakeSource *s ) {
                    parkHere();
                    delete s;
                } );
                queue.take( t, held );
            } );
            const bool parked = waitFor( g_parked, 5000 );
            int counted = 0;
            int expected = 0;
            for( int k = 0; k < 4; ++k )
            {
                if( !( mask & ( 1 << k ) ) ) continue;
                dynamic_prewarm::BuildJob s = job;
                s.tuple = distinctTuple( k + 1 ); // 4: a build nobody has
                s.walkStamp = front ? 0 : 9;
                if( queue.submit( s, source, front != 0, AsyncFakeQueue::LockMode::Try ) ) ++counted;
                if( queue.submit( s, source, front != 0, AsyncFakeQueue::LockMode::Try ) ) ++counted; // again: staged already
                if( k == 3 ) ++expected;
            }
            g_release = true;
            holder.join();
            resetParking();
            ASSERT_TRUE( parked );
            ASSERT_EQ( expected, counted );
            // A drain whose admission is refused leaves the finished one with the queue, and it still counts as had.
            size_t refused = queue.drain( 3, 3, []( const dynamic_prewarm::BuildJob &, int && ) {}, []() { return false; } );
            ASSERT_EQ( static_cast<size_t>( 0 ), refused );
            job.tuple = distinctTuple( 1 );
            job.walkStamp = 5;
            ASSERT_FALSE( queue.submit( job, source, false ) );
            // Once the finished one is installed nobody has it: the same submit is a new build again.
            size_t installed = queue.drain( 3, 3, []( const dynamic_prewarm::BuildJob &, int && ) {} );
            ASSERT_EQ( static_cast<size_t>( 1 ), installed );
            ASSERT_EQ( static_cast<size_t>( 2 + expected ), queue.outstanding( 3, 3 ) );
            queue.finish( 1, 1.0 );
            std::thread again( [&queue]() {
                dynamic_prewarm::BuildJob t;
                AsyncFakeQueue::SourcePtr held( new AsyncFakeSource(), []( const AsyncFakeSource *s ) {
                    parkHere();
                    delete s;
                } );
                queue.take( t, held );
            } );
            const bool parkedAgain = waitFor( g_parked, 5000 );
            job.tuple = distinctTuple( 1 );
            job.walkStamp = 9;
            const bool renewed = queue.submit( job, source, false, AsyncFakeQueue::LockMode::Try );
            g_release = true;
            again.join();
            resetParking();
            ASSERT_TRUE( parkedAgain );
            ASSERT_TRUE( renewed );
        }
    }
}

TEST(LookAssistDynamic, PrewarmRetriedRecordKeepsItsFigures)
{
    // r8 (adversary pass on 2e2afb24, A3). Input: a record waits, its append fails 0, 1 or 2 times, and between two appends the
    // worker finishes a build of 0, 25 or 40 ms and more render misses are served the held entry. Every append of the record
    // shows the figures of the first one, the delivery consumes exactly those, and the next record shows the rest.
    const double extra[] = { 0.0, 25.0, 40.0 };
    for( int failures = 0; failures < 3; ++failures )
    {
        for( const double cost : extra )
        {
            AsyncFakeQueue queue;
            const AsyncFakeQueue::SourcePtr source = std::make_shared<const AsyncFakeSource>();
            int nextTuple = 0;
            const auto workerBuilds = [&]( double ms ) {
                dynamic_prewarm::BuildJob job;
                job.tuple = distinctTuple( nextTuple++ );
                dynamic_prewarm::BuildJob taken;
                AsyncFakeQueue::SourcePtr src;
                queue.submit( job, source, false );
                queue.take( taken, src );
                queue.finish( 1, ms );
            };
            int heldServed = 2;
            workerBuilds( 10.0 );
            dynamic_prewarm::DeferredRecordWriter writer;
            dynamic_prewarm::DeferredRecords pending;
            pending.add( numberedPass( 1 ) );
            pending.add( numberedPass( 2 ) );
            int toFail = failures;
            std::vector<std::pair<int, std::pair<double, int>>> appends;
            const auto writeRecord = [&]( PassStats &pass ) {
                const std::pair<double, int> f = lineFigures( pass, queue.peekWorkerMs(), heldServed, 0 );
                appends.push_back( std::make_pair( pass.tuples, f ) );
                if( toFail-- > 0 ) return false;
                queue.consumeWorkerMs( f.first );
                heldServed -= f.second;
                return true;
            };
            const auto writeOverflow = []( const dynamic_prewarm::DeferredRecords & ) { return true; };
            for( int attempt = 0; attempt <= failures; ++attempt )
            {
                writer.flush( pending, writeRecord, writeOverflow );
                if( attempt == failures ) break;
                workerBuilds( cost );
                heldServed += 3;
            }
            ASSERT_TRUE( pending.empty() );
            ASSERT_EQ( static_cast<size_t>( failures + 2 ), appends.size() );
            const std::pair<double, int> first( 10.0, 2 );
            for( int i = 0; i <= failures; ++i )
            {
                ASSERT_EQ( 1, appends[static_cast<size_t>( i )].first );
                ASSERT_TRUE( appends[static_cast<size_t>( i )].second == first );
            }
            const std::pair<double, int> rest( failures * cost, failures * 3 );
            ASSERT_EQ( 2, appends.back().first );
            ASSERT_TRUE( appends.back().second == rest );
            ASSERT_EQ( 0, heldServed );
        }
    }
}

TEST(LookAssistDynamic, PrewarmWorkerCallCountScalesLinearlyWithTheTupleCount)
{
    // (e) scaling pin: at n, 2n and 4n tuples the submits are exactly n, 2n, 4n and the GUI calls until the digest scale with
    // the tuple count (the worker builds one tuple at a time), for each build cost above the budget.
    const double costs[] = { 68.0, 150.0 };
    for( const double cost : costs )
    {
        const AsyncModelResult a = runAsyncPrewarmModel( cost, 13, kCompletionBudgetMs, true, true );
        const AsyncModelResult b = runAsyncPrewarmModel( cost, 26, kCompletionBudgetMs, true, true );
        const AsyncModelResult c = runAsyncPrewarmModel( cost, 52, kCompletionBudgetMs, true, true );
        ASSERT_EQ( 13, a.submits );
        ASSERT_EQ( 26, b.submits );
        ASSERT_EQ( 52, c.submits );
        const double r2 = static_cast<double>( b.calls ) / static_cast<double>( a.calls );
        const double r4 = static_cast<double>( c.calls ) / static_cast<double>( a.calls );
        ASSERT_TRUE( r2 > 1.7 && r2 < 2.3 );
        ASSERT_TRUE( r4 > 3.4 && r4 < 4.6 );
        ASSERT_TRUE( a.maxGuiCallMs < 10.0 && b.maxGuiCallMs < 10.0 && c.maxGuiCallMs < 10.0 );
    }
}

// CPU-S1-FS-PLAY-FREEZE-940MS-2 r9: the fix round for the sol r8 key on 25abdc4e. Each test below is RED there.

TEST(LookAssistDynamic, PrewarmResubmittedBuildTakesTheLargerWalkStamp)
{
    // Blocker 1. P has walk stamp 1002 and is queued, in flight, finished or staged; a restarted pass asks for it with 1506 while
    // the cache is full of entries stamped 1249..1504. It kept 1002 and the cache refused it with nothing left outstanding. The
    // build takes the larger stamp in every state; a render demand (0) stays 0, whatever asks before or after it.
    const uint64_t kinds[] = { 0, 800, 1002, 1506 };
    int cases = 0;
    for( int state = 0; state < 4; ++state ) // 0 queued, 1 in flight, 2 finished, 3 staged
    {
        for( const uint64_t firstStamp : kinds )
        {
            for( const uint64_t secondStamp : kinds )
            {
                resetParking();
                AsyncFakeQueue queue;
                const AsyncFakeQueue::SourcePtr source = std::make_shared<const AsyncFakeSource>();
                dynamic_prewarm::BuildJob job;
                job.tuple = distinctTuple( 700 );
                job.baseGen = 7;
                job.epoch = 3;
                dynamic_prewarm::BuildJob taken;
                AsyncFakeQueue::SourcePtr src;
                std::thread holder;
                if( state == 3 )
                {
                    dynamic_prewarm::BuildJob other = job; // the worker takes it and parks inside the queue mutex
                    other.tuple = distinctTuple( 701 );
                    other.walkStamp = 5;
                    ASSERT_TRUE( queue.submit( other, source, false ) );
                    holder = std::thread( [&queue]() {
                        dynamic_prewarm::BuildJob t;
                        AsyncFakeQueue::SourcePtr held( new AsyncFakeSource(), []( const AsyncFakeSource *s ) {
                            parkHere();
                            delete s;
                        } );
                        queue.take( t, held );
                    } );
                    waitFor( g_parked, 5000 );
                }
                const AsyncFakeQueue::LockMode mode = state == 3 ? AsyncFakeQueue::LockMode::Try : AsyncFakeQueue::LockMode::Wait;
                job.walkStamp = firstStamp;
                const bool first = queue.submit( job, source, firstStamp == 0, mode );
                const bool took = state == 0 || state == 3 || queue.take( taken, src );
                if( state == 2 ) queue.finish( 1, 1.0 );
                job.walkStamp = secondStamp;
                const bool second = queue.submit( job, source, secondStamp == 0, mode );
                if( state == 3 )
                {
                    g_release = true;
                    holder.join();
                    queue.finish( 1, 1.0 );
                }
                resetParking();
                ASSERT_TRUE( first && took && !second );

                std::vector<AsyncFakeEntry> cache;
                for( int i = 0; i < 256; ++i )
                {
                    AsyncFakeEntry e;
                    e.baseConfigGen = 7;
                    e.exposure = distinctTuple( i ).exposure;
                    e.temperature = 5000;
                    e.lastUse = 1249 + static_cast<uint64_t>( i );
                    cache.push_back( e );
                }
                uint64_t useCounter = 2000;
                const auto install = [&]( const dynamic_prewarm::BuildJob &j, int && ) {
                    AsyncFakeEntry e;
                    e.baseConfigGen = j.baseGen;
                    e.exposure = j.tuple.exposure;
                    e.temperature = j.tuple.temperature;
                    e.tint = j.tuple.tint;
                    dynamic_prewarm::installEntry( cache, 256, std::move( e ), j.walkStamp, useCounter );
                };
                queue.drain( 7, 3, install );
                while( queue.take( taken, src ) ) queue.finish( 1, 1.0 );
                if( state == 1 ) queue.finish( 1, 1.0 );
                queue.drain( 7, 3, install );
                ASSERT_EQ( static_cast<size_t>( 0 ), queue.outstanding( 7, 3 ) );
                uint64_t resident = 0;
                for( const AsyncFakeEntry &e : cache )
                {
                    if( e.exposure == job.tuple.exposure ) resident = e.lastUse;
                }
                const bool render = firstStamp == 0 || secondStamp == 0;
                const uint64_t larger = std::max( firstStamp, secondStamp );
                if( render ) ASSERT_TRUE( resident > 2000 );
                else ASSERT_EQ( larger > 1249 ? larger : static_cast<uint64_t>( 0 ), resident );
                ++cases;
            }
        }
    }
    ASSERT_EQ( 4 * 4 * 4, cases );
}

TEST(LookAssistDynamic, PrewarmBuildOnlyARenderAskedForNeverHoldsBackTheWalk)
{
    // Blocker 4. A render miss outside the walk's tuples is with the worker. The walk that covered all its own tuples certifies
    // with it queued, in flight or finished, and stays certified (nothing to re-walk, Stop included) when its clone fails. The same
    // miss for a tuple the walk asks for too, before or after the render, still counts: not certified until it is installed, and
    // lost when its clone fails.
    int cases = 0;
    for( int n = 1; n <= 5; ++n )
    {
        for( int inWalk = 0; inWalk < 2; ++inWalk )
        {
            for( int renderFirst = 0; renderFirst < 2; ++renderFirst )
            {
                for( int state = 0; state < 3; ++state ) // when the walk completes: 0 queued, 1 in flight, 2 finished
                {
                    for( int payload = 0; payload < 2; ++payload ) // 0: its clone fails
                    {
                        for( int stop = 0; stop < 2; ++stop )
                        {
                            PrewarmWindowModel m;
                            for( int i = 0; i < n; ++i ) m.frames.push_back( distinctTuple( i ) );
                            const Tuple r = inWalk ? distinctTuple( 0 ) : distinctTuple( 900 );
                            for( int i = inWalk; i < n; ++i ) m.put( distinctTuple( i ), 0 );
                            dynamic_prewarm::BuildJob job;
                            if( renderFirst ) ASSERT_TRUE( m.renderMiss( r ) );
                            if( renderFirst && state > 0 ) ASSERT_TRUE( m.workerTakes( job ) );
                            if( renderFirst && state == 2 ) m.queue.finish( std::move( payload ), 1.0 );
                            if( renderFirst && state == 2 && inWalk ) continue; // the walk's own call drains it first
                            const int late = payload;
                            ASSERT_TRUE( m.prewarm( true ) );
                            if( !renderFirst )
                            {
                                m.renderMiss( r );
                                if( state > 0 ) ASSERT_TRUE( m.workerTakes( job ) );
                                if( state == 2 ) m.queue.finish( int( late ), 1.0 );
                            }
                            if( !inWalk )
                            {
                                ASSERT_EQ( PrewarmWindowModel::digest, m.prewarmedDigest );
                            }
                            else
                            {
                                ASSERT_TRUE( m.prewarmedDigest != PrewarmWindowModel::digest );
                            }
                            if( stop )
                            {
                                m.playing = false;
                                m.install();
                            }
                            if( state == 0 && !stop ) ASSERT_TRUE( m.workerTakes( job ) );
                            if( ( state == 0 && !stop ) || state == 1 ) m.queue.finish( int( late ), 1.0 );
                            m.install();
                            if( !inWalk )
                            {
                                ASSERT_EQ( PrewarmWindowModel::digest, m.prewarmedDigest );
                                ASSERT_EQ( static_cast<uint64_t>( 0 ), m.rewalkDigest );
                                ASSERT_FALSE( m.prewarm( true ) ); // it does not walk again
                                ASSERT_TRUE( m.guiBuilds.empty() );
                            }
                            else if( late == 1 && !( state == 0 && stop ) )
                            {
                                ASSERT_EQ( PrewarmWindowModel::digest, m.prewarmedDigest );
                            }
                            else
                            {
                                ASSERT_TRUE( m.prewarmedDigest != PrewarmWindowModel::digest );
                            }
                            ++cases;
                        }
                    }
                }
            }
        }
    }
    ASSERT_EQ( 5 * ( 2 * 2 * 3 * 2 * 2 - 4 ), cases );
}

TEST(LookAssistDynamic, PrewarmFinishAfterTheLastPausedDrawPostsOneInstall)
{
    // Blocker 3. Stop with P in flight; the paused draw runs once and no other draw follows. When P finishes, the event loop
    // delivers one queued call, which installs P and records the digest. Timing sweep: P finishes before the paused drain, between
    // its cancel and its walk, or after the last draw. While playing no finish posts. A post delivered after Play was checked
    // again, or after a lifecycle drop, installs nothing.
    int cases = 0;
    for( int n = 1; n <= 6; ++n )
    {
        for( int finishAt = 0; finishAt < 3; ++finishAt )
        {
            for( int then = 0; then < 4; ++then ) // before delivery: 0 nothing, 1 Play again, 2 New Session, 3 clip free
            {
                PrewarmWindowModel m;
                for( int i = 0; i < n; ++i ) m.frames.push_back( distinctTuple( i ) );
                m.prewarm( true );
                dynamic_prewarm::BuildJob job;
                ASSERT_TRUE( m.workerTakes( job ) );
                if( n > 1 )
                {
                    m.finish( 1 ); // while playing: no post
                    ASSERT_EQ( 0, m.posts );
                    ASSERT_TRUE( m.workerTakes( job ) );
                }
                m.playing = false;
                if( finishAt == 0 ) m.finish( 1 );
                if( finishAt == 1 ) m.afterCancel = [&m]() { m.finish( 1 ); };
                m.prewarm( false ); // the last paused draw
                if( finishAt == 2 ) m.finish( 1 );
                ASSERT_EQ( finishAt == 0 ? 0 : 1, m.posts );
                if( finishAt != 0 ) ASSERT_FALSE( m.covered() );
                if( then == 1 ) m.playing = true;
                if( then == 2 ) m.queue.cancel();
                if( then == 3 ) m.queue.cancelAndWaitIdle();
                m.deliverPosts();
                const bool installed = finishAt == 0 || then == 0;
                ASSERT_EQ( installed, m.covered() );
                ASSERT_EQ( installed, m.prewarmedDigest == PrewarmWindowModel::digest );
                ASSERT_EQ( 0, m.posts ); // the delivery posted nothing: no loop
                ++cases;
            }
        }
    }
    ASSERT_EQ( 6 * 3 * 4, cases );

    // At most one post is outstanding however many builds finish; the next finish after its delivery posts again.
    for( int k = 1; k <= 8; ++k )
    {
        PrewarmWindowModel m;
        m.playing = false;
        m.install();
        for( int round = 0; round < 3; ++round )
        {
            for( int i = 0; i < k; ++i )
            {
                dynamic_prewarm::BuildJob job;
                ASSERT_TRUE( m.renderMiss( distinctTuple( 100 * round + i ) ) );
                ASSERT_TRUE( m.workerTakes( job ) );
                m.finish( 1 );
                ASSERT_EQ( 1, m.posts );
            }
            m.deliverPosts();
            ASSERT_EQ( static_cast<size_t>( k * ( round + 1 ) ), m.cache.size() );
        }
    }
}

TEST(LookAssistDynamic, PrewarmWorkerLoopPostsUntilEveryPausedResultIsInstalled)
{
    // Blocker 3, the production worker loop (runWorker) on a real thread. The GUI side drains ONLY in a delivered post, so a
    // missing post, or one lost between a finish and a drain, leaves a build uninstalled. Never more than one post outstanding.
    AsyncFakeQueue queue;
    const AsyncFakeQueue::SourcePtr source = std::make_shared<const AsyncFakeSource>();
    armPost( queue, true, 0 );
    std::atomic<int> posts( 0 );
    std::atomic<int> mostPosts( 0 );
    std::thread worker( [&]() {
        workerLoop( queue, []( const dynamic_prewarm::BuildJob &job, const AsyncFakeSource & ) { return job.tuple.exposure; },
                    [&]() {
                        const int now = ++posts;
                        if( now > mostPosts.load() ) mostPosts = now;
                    },
                    0 );
    } );
    const int n = 400;
    dynamic_prewarm::BuildJob job;
    job.baseGen = 4;
    job.epoch = 4;
    std::vector<int> installed;
    int submitted = 0;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds( 10 );
    while( static_cast<int>( installed.size() ) < n && std::chrono::steady_clock::now() < deadline )
    {
        if( submitted < n )
        {
            job.tuple = distinctTuple( submitted++ );
            queue.submit( job, source, false );
        }
        if( posts.load() > 0 )
        {
            --posts;
            if( takePost( queue, 0 ) )
            {
                queue.drain( 4, 4, [&installed]( const dynamic_prewarm::BuildJob &, int &&p ) { installed.push_back( p ); } );
            }
        }
        else if( posts.load() == 0 && submitted == n && queue.outstanding( 4, 4 ) == static_cast<size_t>( n ) && queue.idle() )
        {
            break; // everything finished long ago and nothing was ever posted
        }
        std::this_thread::yield();
    }
    queue.stop();
    worker.join();
    ASSERT_EQ( n, static_cast<int>( installed.size() ) );
    for( int i = 0; i < n; ++i ) ASSERT_EQ( distinctTuple( i ).exposure, installed[static_cast<size_t>( i )] );
    ASSERT_EQ( 1, mostPosts.load() );
}

// Blocker 5, second half. HeldEntry is new; against the 25abdc4e header it stays an incomplete type and the fallback below does
// what MainWindow did there (it held the tuple and searched the cache for it).
namespace dynamic_prewarm
{
template <typename Entry>
class HeldEntry;
}
namespace
{

struct HeldFakeEntry
{
    uint64_t baseConfigGen = 0;
    int exposure = 0;
    int temperature = 0;
    int tint = 0;
    uint64_t lastUse = 0;
    std::shared_ptr<int> clone;
};

template <typename Entry, typename = void>
struct HeldState
{
    Tuple tuple;
    uint64_t gen = 0;
    bool valid = false;
    void hold( const Entry &e, uint64_t )
    {
        tuple.exposure = e.exposure;
        tuple.temperature = e.temperature;
        tuple.tint = e.tint;
        gen = e.baseConfigGen;
        valid = true;
    }
    const Entry *serve( const std::vector<Entry> &cache, uint64_t baseGen, uint64_t ) const
    {
        if( !valid || gen != baseGen ) return nullptr;
        for( const Entry &e : cache )
        {
            if( e.exposure == tuple.exposure && e.temperature == tuple.temperature && e.tint == tuple.tint ) return &e;
        }
        return nullptr;
    }
    bool stale( uint64_t, uint64_t ) const { return false; }
    Entry release( void ) { return Entry(); }
};
template <typename Entry>
struct HeldState<Entry, decltype( void( sizeof( dynamic_prewarm::HeldEntry<Entry> ) ) )>
{
    dynamic_prewarm::HeldEntry<Entry> held;
    void hold( const Entry &e, uint64_t epoch ) { held.hold( e, epoch ); }
    const Entry *serve( const std::vector<Entry> &, uint64_t baseGen, uint64_t epoch ) const { return held.serve( baseGen, epoch ); }
    bool stale( uint64_t baseGen, uint64_t epoch ) const { return held.stale( baseGen, epoch ); }
    Entry release( void ) { return held.release(); }
};

} // namespace

TEST(LookAssistDynamic, PrewarmHeldEntryOutlivesItsEviction)
{
    // Blocker 5b. A render lookup applied P; worker results then evict P from a full cache. The next playing miss is still served
    // P's own clone. A base-generation or epoch change ends the hold, and the entry is freed only where the owner lets the released
    // one go: not by the drain that runs in between, and not before that drain's first admit().
    for( size_t capacity = 1; capacity <= 4; ++capacity )
    {
        for( int change = 0; change < 2; ++change ) // 0: the base generation moves, 1: the epoch
        {
            int clonesFreed = 0;
            std::vector<HeldFakeEntry> cache;
            HeldState<HeldFakeEntry> held;
            uint64_t useCounter = 10;
            const auto entry = [&clonesFreed]( int i ) {
                HeldFakeEntry e;
                e.baseConfigGen = 7;
                e.exposure = i;
                e.clone = std::shared_ptr<int>( new int( i ), [&clonesFreed]( int *p ) {
                    ++clonesFreed;
                    delete p;
                } );
                return e;
            };
            held.hold( *dynamic_prewarm::installEntry( cache, capacity, entry( 1 ), 0, useCounter ), 3 );
            for( int i = 2; i < 2 + static_cast<int>( capacity ); ++i )
            {
                dynamic_prewarm::installEntry( cache, capacity, entry( i ), 0, useCounter );
            }
            for( const HeldFakeEntry &e : cache ) ASSERT_TRUE( e.exposure != 1 ); // evicted
            const HeldFakeEntry *served = held.serve( cache, 7, 3 );
            ASSERT_TRUE( served != nullptr );
            ASSERT_EQ( 1, served->exposure );
            ASSERT_EQ( 1, *served->clone );
            ASSERT_EQ( 0, clonesFreed );

            const uint64_t gen = change == 0 ? 8 : 7;
            const uint64_t epoch = change == 1 ? 4 : 3;
            ASSERT_TRUE( held.serve( cache, gen, epoch ) == nullptr );
            ASSERT_TRUE( held.stale( gen, epoch ) );
            AsyncFakeQueue queue;
            dynamic_prewarm::BuildJob job;
            job.baseGen = gen;
            job.epoch = epoch;
            ASSERT_TRUE( queue.submit( job, std::make_shared<const AsyncFakeSource>(), false ) );
            dynamic_prewarm::BuildJob taken;
            AsyncFakeQueue::SourcePtr src;
            ASSERT_TRUE( queue.take( taken, src ) );
            queue.finish( 1, 1.0 );
            int freedAtAdmit = -1;
            int freedAfterDrain = -1;
            {
                const HeldFakeEntry released = held.release();
                queue.drain( gen, epoch, []( const dynamic_prewarm::BuildJob &, int && ) {}, [&]() {
                    freedAtAdmit = clonesFreed;
                    return true;
                } );
                freedAfterDrain = clonesFreed;
            }
            ASSERT_EQ( 0, freedAtAdmit );
            ASSERT_EQ( 0, freedAfterDrain );
            ASSERT_EQ( 1, clonesFreed );
            ASSERT_FALSE( held.stale( gen, epoch ) );
        }
    }
}

// Blocker 6. The fake config lives in dynamic_prewarm, so the unqualified call below finds refreshDualIsoPeaks when the header has
// it; without it the entry's config is served as it was built, as at 25abdc4e.
namespace dynamic_prewarm
{
struct FakePeakConfig
{
    bool applyHighlightReconstruction = true;
    bool highlightReconDualIso = true;
    bool applyGradient = false;
    int highestGreenDiso = 0;
    int gradientHighestGreenDiso = 0;
    uint64_t signature = 0x1234;
    uint64_t lutGroupDigests[3] = { 11, 22, 33 };
};
} // namespace dynamic_prewarm
namespace
{

template <typename Config>
auto servePeaks( Config &config, int peak, int gradientPeak, int ) -> decltype( refreshDualIsoPeaks( config, peak, gradientPeak, 1 ) )
{
    refreshDualIsoPeaks( config, peak, gradientPeak, 1 );
}
template <typename Config>
void servePeaks( Config &, int, int, long )
{
}

// The dual-ISO reconstruction test of the preview (GpuPreviewProcessing.cpp, raw_processing.c) in exact integers: 10 * p1 < 11 * p0
// is p1 < 1.1 * p0.
bool reconstructs( int peak, int tmp1, int p0, int p1, int p2 )
{
    const int lo = std::max( 0, peak - 5000 );
    const int hi = std::min( 65535, peak + 5000 );
    return tmp1 >= lo && tmp1 <= hi && 10 * p1 < 11 * p0 && p1 < p2;
}

} // namespace

TEST(LookAssistDynamic, PrewarmServedEntryTakesTheLiveDualIsoPeaks)
{
    // Blocker 6. An entry built at peak 45000 is served after the frame's peak moved to 51200: the pixel of the finding is
    // reconstructed at the live peak only. Sweep every built x live pair of a peak grid (the engine's (i-1)<<8 values and 65535),
    // with and without a gradient, against the oracle "a build made now": its peaks, the same signature and digests exactly when
    // the peaks did not move, and a different signature for every other peak. A config that does not read the peaks is untouched.
    dynamic_prewarm::FakePeakConfig built;
    built.highestGreenDiso = 45000;
    ASSERT_FALSE( reconstructs( built.highestGreenDiso, 51200, 50000, 49000, 53000 ) );
    dynamic_prewarm::FakePeakConfig served = built;
    servePeaks( served, 51200, 0, 0 );
    ASSERT_TRUE( reconstructs( served.highestGreenDiso, 51200, 50000, 49000, 53000 ) );
    ASSERT_EQ( 45000, built.highestGreenDiso ); // the entry keeps what it was built with

    std::vector<int> peaks;
    for( int i = 0; i < 256; i += 15 ) peaks.push_back( i << 8 );
    peaks.push_back( 65535 );
    for( int gradientOn = 0; gradientOn < 2; ++gradientOn )
    {
        for( const int from : peaks )
        {
            std::vector<uint64_t> signatures;
            for( const int to : peaks )
            {
                dynamic_prewarm::FakePeakConfig c;
                c.applyGradient = gradientOn != 0;
                c.highestGreenDiso = from;
                c.gradientHighestGreenDiso = gradientOn ? from : 0;
                const dynamic_prewarm::FakePeakConfig before = c;
                servePeaks( c, to, to, 0 );
                ASSERT_EQ( to, c.highestGreenDiso );
                ASSERT_EQ( gradientOn ? to : 0, c.gradientHighestGreenDiso );
                ASSERT_EQ( from == to, c.signature == before.signature );
                ASSERT_EQ( from == to, c.lutGroupDigests[1] == before.lutGroupDigests[1] );
                ASSERT_EQ( before.lutGroupDigests[0], c.lutGroupDigests[0] );
                ASSERT_EQ( before.lutGroupDigests[2], c.lutGroupDigests[2] );
                signatures.push_back( c.signature );
                for( int off = 0; off < 2; ++off )
                {
                    dynamic_prewarm::FakePeakConfig idle = before;
                    ( off ? idle.applyHighlightReconstruction : idle.highlightReconDualIso ) = false;
                    servePeaks( idle, to, to, 0 );
                    ASSERT_EQ( from, idle.highestGreenDiso );
                    ASSERT_EQ( before.signature, idle.signature );
                }
            }
            std::sort( signatures.begin(), signatures.end() );
            ASSERT_TRUE( std::adjacent_find( signatures.begin(), signatures.end() ) == signatures.end() );
        }
    }
}

namespace
{

template <typename Pass>
auto passIdOf( const Pass &pass, int ) -> decltype( uint64_t( pass.passId ) )
{
    return pass.passId;
}
template <typename Pass>
uint64_t passIdOf( const Pass &, long )
{
    return 0;
}
template <typename Writer>
auto droppedIdOf( const Writer &writer, int ) -> decltype( uint64_t( writer.droppedPassId ) )
{
    return writer.droppedPassId;
}
template <typename Writer>
uint64_t droppedIdOf( const Writer &, long )
{
    return 0;
}

} // namespace

TEST(LookAssistDynamic, PrewarmRecordPassIdNamesARetriedDuplicate)
{
    // Blocker 2. The sink stores a whole line and reports a failure, so the retry stores it again. Every delivered or duplicated
    // line of one pass carries one pass id, and every pass another one: completed, abandoned and deferred passes, two alike in
    // every figure included. A reader that keeps one line per id is left with each pass once, in order.
    Slicer slicer;
    dynamic_prewarm::DeferredRecords pending;
    std::vector<uint64_t> ids;
    const auto take = [&]( const dynamic_prewarm::EndedPasses &ended ) {
        for( const PassStats &p : ended )
        {
            pending.add( p );
            ids.push_back( passIdOf( p, 0 ) );
        }
    };
    double now = 0.0;
    const auto walk = [&]( uint64_t digest, int frames, double cost ) {
        now = 0.0;
        take( slicer.stepFrom( 0.0, digest, 1, Site::Draw, true, frames, 248, kCompletionBudgetMs, []( int f ) { return distinctTuple( f ); },
                               [&now, cost]( const Tuple & ) {
                                   now += cost;
                                   return true;
                               },
                               [&now]() { return now; } ).endedPasses );
    };
    walk( 1, 3, 0.0 );  // completes
    walk( 1, 3, 0.0 );  // the same pass again, alike in every figure
    walk( 2, 9, 20.0 ); // runs out of budget
    walk( 3, 3, 0.0 );  // ends it (done=0), completes its own
    take( slicer.deferStart( 4, Site::Draw, true ) );
    slicer.chargeDeferredCall( 1.0 );
    walk( 4, 3, 0.0 );  // keyed from the deferred start
    take( slicer.deferStart( 5, Site::Draw, true ) );
    slicer.chargeDeferredCall( 1.0 );
    take( slicer.reset() ); // a deferred start that never keyed
    ASSERT_EQ( static_cast<size_t>( 6 ), ids.size() );
    for( size_t i = 1; i < ids.size(); ++i ) ASSERT_TRUE( ids[i] > ids[i - 1] );

    for( size_t tornAt = 0; tornAt < ids.size(); ++tornAt )
    {
        for( int failures = 1; failures <= 2; ++failures )
        {
            dynamic_prewarm::DeferredRecords batch = pending;
            dynamic_prewarm::DeferredRecordWriter writer;
            std::vector<uint64_t> lines; // the ids in the log file, in file order
            int toFail = failures;
            const auto writeRecord = [&]( PassStats &p ) {
                lines.push_back( passIdOf( p, 0 ) ); // the body is stored either way
                return !( passIdOf( p, 0 ) == ids[tornAt] && toFail-- > 0 );
            };
            const auto writeOverflow = []( const dynamic_prewarm::DeferredRecords & ) { return true; };
            for( int attempt = 0; attempt <= failures; ++attempt ) writer.flush( batch, writeRecord, writeOverflow );
            ASSERT_TRUE( batch.empty() );
            ASSERT_EQ( ids.size() + static_cast<size_t>( failures ), lines.size() );
            lines.erase( std::unique( lines.begin(), lines.end() ), lines.end() );
            ASSERT_TRUE( lines == ids );
        }
    }

    // The overflow aggregate and the dropped count: the id of their first pass, kept while a retry makes them grow.
    dynamic_prewarm::DeferredRecords many;
    dynamic_prewarm::DeferredRecordWriter writer;
    std::vector<uint64_t> aggregateIds;
    uint64_t firstFolded = 0;
    const auto addPass = [&]() {
        slicer.deferStart( 9, Site::Draw, true );
        const dynamic_prewarm::EndedPasses ended = slicer.reset();
        if( many.records.size() == dynamic_prewarm::DeferredRecords::kMaxRecords && many.overflowCount == 0 )
        {
            firstFolded = passIdOf( ended.back(), 0 );
        }
        many.add( ended.back() );
    };
    for( size_t i = 0; i < dynamic_prewarm::DeferredRecords::kMaxRecords + 3; ++i ) addPass();
    const uint64_t firstRecord = passIdOf( many.records.front(), 0 );
    for( int attempt = 0; attempt < 2; ++attempt )
    {
        writer.flush( many, []( PassStats & ) { return true; }, [&]( const dynamic_prewarm::DeferredRecords &w ) {
            aggregateIds.push_back( passIdOf( w.overflow, 0 ) );
            return false;
        } );
        addPass(); // folds into the kept aggregate
    }
    ASSERT_TRUE( firstFolded != 0 );
    ASSERT_EQ( static_cast<size_t>( 2 ), aggregateIds.size() );
    ASSERT_EQ( firstFolded, aggregateIds[0] );
    ASSERT_EQ( firstFolded, aggregateIds[1] );
    writer.flush( many, []( PassStats & ) { return true; }, []( const dynamic_prewarm::DeferredRecords & ) { return false; } );
    ASSERT_TRUE( writer.droppedRecords > 0 );
    ASSERT_EQ( firstFolded, droppedIdOf( writer, 0 ) );
    ASSERT_TRUE( firstRecord < firstFolded );
}

// CPU-S1-FS-PLAY-FREEZE-940MS-2 r11: the fix round for the adversary pass on 4208d8ba. Each test below is RED there.

// A1. unhashedInputsKey is new; against the 4208d8ba header the call finds only this overload, which carries what the digest carried
// there: whether a gradient is applied, and nothing of the mask or of camera matrix 1 against 2.
namespace dynamic_prewarm
{
inline uint64_t unhashedInputsKey( bool applyGradient, uint64_t, ... )
{
    return applyGradient ? 1 : 0;
}
} // namespace dynamic_prewarm
namespace
{

// MainWindow's playing render lookup while the base is edited: gen() stands for computeDynamicBaseConfigDigest, source for the
// snapshot (retaken when the generation or the epoch moves), and a build's payload is the look of its snapshot.
struct EditedBaseModel
{
    bool gradient = true;
    int mask = 1;
    uint64_t maskRevision = 0;
    uint8_t camMatrix = 1;

    std::vector<AsyncFakeEntry> cache;
    uint64_t epoch = 1;
    uint64_t useCounter = 0;
    AsyncFakeQueue queue;
    std::shared_ptr<const AsyncFakeSource> source;
    uint64_t sourceGen = 0;
    uint64_t sourceEpoch = 0;
    HeldState<AsyncFakeEntry> held;
    int builds = 0;

    // What a build made now looks like: the mask shows only while a gradient is applied. Never 0.
    int look( void ) const { return ( gradient ? 10 * mask : 0 ) + camMatrix; }
    uint64_t gen( void ) const { return 1 + dynamic_prewarm::unhashedInputsKey( gradient, maskRevision, camMatrix ); }
    void moveMask( int to )
    {
        mask = to;
        ++maskRevision;
    }
    // The look the frame is drawn with; 0: the base grade.
    int lookup( const Tuple &t )
    {
        const uint64_t baseGen = gen();
        if( !cache.empty() && cache.front().baseConfigGen != baseGen )
        {
            cache.clear();
            ++epoch;
        }
        if( held.stale( baseGen, epoch ) ) held.release();
        queue.drain( baseGen, epoch, [this]( const dynamic_prewarm::BuildJob &job, int &&payload ) {
            AsyncFakeEntry e;
            e.baseConfigGen = job.baseGen;
            e.exposure = job.tuple.exposure;
            e.temperature = job.tuple.temperature;
            e.tint = job.tuple.tint;
            e.payload = payload;
            dynamic_prewarm::installEntry( cache, 256, std::move( e ), job.walkStamp, useCounter );
        } );
        for( const AsyncFakeEntry &e : cache )
        {
            if( e.exposure != t.exposure ) continue;
            held.hold( e, epoch );
            return e.payload;
        }
        if( !source || sourceGen != baseGen || sourceEpoch != epoch )
        {
            auto snapshot = std::make_shared<AsyncFakeSource>();
            snapshot->id = look();
            source = snapshot;
            sourceGen = baseGen;
            sourceEpoch = epoch;
        }
        dynamic_prewarm::BuildJob job;
        job.tuple = t;
        job.baseGen = baseGen;
        job.epoch = epoch;
        queue.submit( job, source, true, AsyncFakeQueue::LockMode::Try );
        const AsyncFakeEntry *h = held.serve( cache, baseGen, epoch );
        return h ? h->payload : 0;
    }
    dynamic_prewarm::BuildJob inFlight;
    AsyncFakeQueue::SourcePtr inFlightSource;
    bool take( void ) { return queue.take( inFlight, inFlightSource ); }
    void finish( void )
    {
        ++builds;
        queue.finish( int( inFlightSource->id ), 1.0 );
        inFlightSource.reset();
    }
};

} // namespace

TEST(LookAssistDynamic, PrewarmMovedGradientMaskReachesEveryLaterBuild)
{
    // Playing, P's build is queued, in flight, finished or installed (and held) when the base is edited: the gradient mask moves, the
    // camera matrix goes from 1 to 2, both, or neither. From the edit on, no lookup draws the old look: P and a tuple never asked for
    // before get the base grade until the worker's new entry is there, then exactly what a build made now looks like. An edit that
    // does not show (a mask moved with no gradient applied) drops nothing: P is built once.
    int cases = 0;
    for( int gradient = 0; gradient < 2; ++gradient )
    {
        for( int edit = 0; edit < 4; ++edit ) // bit 0: the mask moves, bit 1: the camera matrix changes
        {
            for( int stage = 0; stage < 4; ++stage )
            {
                for( int edits = 1; edits <= 3; ++edits )
                {
                    EditedBaseModel m;
                    m.gradient = gradient != 0;
                    const Tuple p = distinctTuple( 4 );
                    const Tuple fresh = distinctTuple( 5 );
                    const int before = m.look();
                    ASSERT_EQ( 0, m.lookup( p ) );
                    if( stage >= 1 ) ASSERT_TRUE( m.take() );
                    if( stage >= 2 ) m.finish();
                    if( stage == 3 ) ASSERT_EQ( before, m.lookup( p ) );
                    for( int k = 1; k <= edits; ++k )
                    {
                        if( edit & 1 ) m.moveMask( 1 + k );
                        if( edit & 2 ) m.camMatrix = static_cast<uint8_t>( m.camMatrix == 1 ? 2 : 1 );
                    }
                    const int now = m.look();
                    for( const Tuple &t : { p, fresh } )
                    {
                        const int drawn = m.lookup( t );
                        ASSERT_TRUE( drawn == 0 || drawn == now );
                    }
                    if( stage == 1 ) m.finish(); // the build that was in flight across the edit
                    while( m.take() )
                    {
                        const int drawn = m.lookup( p );
                        ASSERT_TRUE( drawn == 0 || drawn == now );
                        m.finish();
                    }
                    ASSERT_EQ( now, m.lookup( p ) );
                    ASSERT_EQ( now, m.lookup( fresh ) );
                    if( !( edit & 2 ) && ( !( edit & 1 ) || !gradient ) ) ASSERT_EQ( 2, m.builds );
                    ++cases;
                }
            }
        }
    }
    ASSERT_EQ( 2 * 4 * 4 * 3, cases );

    // The key is exact: every (gradient applied with revision, camera matrix) pair has its own, and a mask no gradient reads has none.
    std::vector<uint64_t> keys;
    for( uint64_t revision = 0; revision < 300; ++revision )
    {
        for( int cam = 0; cam < 3; ++cam )
        {
            keys.push_back( dynamic_prewarm::unhashedInputsKey( true, revision, static_cast<uint8_t>( cam ) ) );
            ASSERT_EQ( dynamic_prewarm::unhashedInputsKey( false, 0, static_cast<uint8_t>( cam ) ),
                       dynamic_prewarm::unhashedInputsKey( false, revision, static_cast<uint8_t>( cam ) ) );
        }
    }
    for( int cam = 0; cam < 3; ++cam ) keys.push_back( dynamic_prewarm::unhashedInputsKey( false, 0, static_cast<uint8_t>( cam ) ) );
    std::sort( keys.begin(), keys.end() );
    ASSERT_TRUE( std::adjacent_find( keys.begin(), keys.end() ) == keys.end() );
}

TEST(LookAssistDynamic, PrewarmAnEarlierWalksBuildsNeverHoldBackTheNextPass)
{
    // A2. Curve A is walked while playing and its builds are with the worker: queued, in flight or finished. Then the curve becomes B
    // under the same base generation and epoch. B's own tuples are cached; with shared=1 it also has A's first tuple, which the worker
    // still has. B certifies on its own builds only: with none left it is certified at once and stays so when A's builds fail or Stop
    // cancels them (nothing is walked again); the shared tuple does hold it back, and its failure or its cancel is B's loss. A start
    // reserved ahead for a third curve in between (defer) moves no pass's base. At every step B is certified only when it is covered.
    const uint64_t curveB = 0xB0B0u;
    int cases = 0;
    for( int nA = 1; nA <= 4; ++nA )
    {
        for( int nB = 1; nB <= 3; ++nB )
        {
            for( int bits = 0; bits < 16; ++bits )
            {
                for( int state = 0; state < 3; ++state )
                {
                    const bool shared = ( bits & 1 ) != 0;
                    const int payload = ( bits & 2 ) ? 1 : 0; // 0: the clone of A's first tuple fails
                    const bool stop = ( bits & 4 ) != 0;
                    const bool defer = ( bits & 8 ) != 0;
                    PrewarmWindowModel m;
                    const auto certified = [&m, curveB]() { return m.prewarmedDigest == curveB; };
                    for( int i = 0; i < nA; ++i ) m.frames.push_back( distinctTuple( 100 + i ) );
                    ASSERT_TRUE( m.prewarm( true ) );
                    dynamic_prewarm::BuildJob job;
                    if( state >= 1 ) ASSERT_TRUE( m.workerTakes( job ) );
                    if( state == 2 ) m.finish( payload );

                    m.curve = curveB;
                    m.frames.clear();
                    for( int i = 0; i < nB; ++i )
                    {
                        m.frames.push_back( distinctTuple( i ) );
                        m.put( distinctTuple( i ), 0 );
                    }
                    if( shared ) m.frames.push_back( distinctTuple( 100 ) );
                    ASSERT_TRUE( m.prewarm( true ) );
                    const bool installedFirst = state == 2 && payload == 1;
                    ASSERT_EQ( !shared || installedFirst, certified() );
                    if( defer ) m.start.reserveAhead( 0xC0C0u, m.useCounter, PrewarmWindowModel::maxPrewarm );
                    m.install();
                    ASSERT_EQ( m.covered(), certified() );
                    if( stop )
                    {
                        m.playing = false;
                        m.install();
                    }
                    if( state == 1 ) m.finish( payload );
                    m.install();
                    ASSERT_EQ( m.covered(), certified() );
                    if( !shared )
                    {
                        ASSERT_TRUE( certified() );
                        ASSERT_EQ( static_cast<uint64_t>( 0 ), m.rewalkDigest );
                        ASSERT_FALSE( m.prewarm( true ) ); // it does not walk again
                        ASSERT_TRUE( m.guiBuilds.empty() );
                    }
                    // Whatever was lost is walked again, and B ends certified and covered.
                    for( int round = 0; round < 3; ++round )
                    {
                        m.prewarm( true );
                        while( m.workerTakes( job ) ) m.finish( 1 );
                        m.install();
                    }
                    ASSERT_TRUE( certified() && m.covered() );
                    ++cases;
                }
            }
        }
    }
    ASSERT_EQ( 4 * 3 * 16 * 3, cases );
}

namespace
{

template <typename Pass>
auto guiBuiltOf( const Pass &pass, int ) -> decltype( int( pass.guiBuilt ) )
{
    return pass.guiBuilt;
}
template <typename Pass>
int guiBuiltOf( const Pass &, long )
{
    return 0;
}

} // namespace

TEST(LookAssistDynamic, PrewarmRecordSaysHowManyBuildsTheGuiThreadMade)
{
    // A4. A pass of n misses builds k of them in playing slices and the rest in one call after Stop. Its record has playing=1 and
    // built=n, and says that n-k were built by the call that was not playing; so does the overflow aggregate, for the sum of its
    // passes, folded one by one or absorbed.
    dynamic_prewarm::DeferredRecords pending;
    dynamic_prewarm::DeferredRecords joined;
    int foldedGui = 0;
    int foldedBuilt = 0;
    for( int n = 1; n <= 12; ++n )
    {
        for( int k = 0; k <= n; ++k )
        {
            Slicer slicer;
            double now = 0.0;
            dynamic_prewarm::EndedPasses ended;
            const auto call = [&]( bool playing ) {
                now = 0.0;
                ended = slicer.stepFrom( 0.0, 1, 1, Site::Draw, playing, n, 248, kCompletionBudgetMs,
                                         []( int f ) { return distinctTuple( f ); },
                                         [&now]( const Tuple & ) {
                                             now += 7.0;
                                             return true;
                                         },
                                         [&now]() { return now; } ).endedPasses;
            };
            for( int i = 0; i < k; ++i )
            {
                call( true ); // past its budget after one build
                ASSERT_TRUE( ended.empty() );
            }
            call( false );
            ASSERT_EQ( static_cast<size_t>( 1 ), ended.size() );
            const PassStats &pass = ended.back();
            ASSERT_EQ( k > 0, pass.playing );
            ASSERT_EQ( n, pass.built );
            ASSERT_EQ( n - k, guiBuiltOf( pass, 0 ) );
            if( pending.passes() >= dynamic_prewarm::DeferredRecords::kMaxRecords )
            {
                foldedGui += n - k;
                foldedBuilt += n;
            }
            pending.add( pass );
        }
    }
    ASSERT_TRUE( pending.overflowCount > 0 && foldedGui > 0 );
    ASSERT_EQ( foldedBuilt, pending.overflow.built );
    ASSERT_EQ( foldedGui, guiBuiltOf( pending.overflow, 0 ) );
    joined.absorb( pending );
    ASSERT_EQ( foldedGui, guiBuiltOf( joined.overflow, 0 ) );
}

// A5. passToken is new; against the 4208d8ba header the call finds only this overload, which prints what the line printed there.
namespace dynamic_prewarm
{
template <typename PassId>
std::string passToken( uint64_t, uint64_t, PassId passId )
{
    return std::to_string( passId );
}
} // namespace dynamic_prewarm

TEST(LookAssistDynamic, PrewarmPassTokenIsUniqueAcrossProcessesThatShareALog)
{
    // A5. Several processes append their passes to one daily file, each counting from 1; one of them reuses the process id of another
    // at a later time. Every line is stored twice (a retried append). A reader that keeps one line per token is left with every pass
    // of every process once.
    const uint64_t starts[][2] = { { 4120, 1798000000000 }, { 4120, 1798000000001 }, { 9, 1798000000000 }, { 412, 1798000000000 } };
    std::vector<std::string> lines;
    size_t passes = 0;
    for( const auto &process : starts )
    {
        Slicer slicer;
        for( int i = 0; i < 25; ++i )
        {
            const dynamic_prewarm::EndedPasses ended =
                slicer.stepFrom( 0.0, 1, 1, Site::Draw, false, 3, 248, kCompletionBudgetMs, []( int f ) { return distinctTuple( f ); },
                                 []( const Tuple & ) { return true; }, []() { return 0.0; } ).endedPasses;
            ASSERT_EQ( static_cast<size_t>( 1 ), ended.size() );
            const uint64_t passId = passIdOf( ended.back(), 0 );
            for( int attempt = 0; attempt < 2; ++attempt ) lines.push_back( dynamic_prewarm::passToken( process[0], process[1], passId ) );
            ASSERT_TRUE( lines[lines.size() - 1] == lines[lines.size() - 2] );
            ASSERT_TRUE( lines.back().find( ' ' ) == std::string::npos ); // one field of the line
            ++passes;
        }
    }
    std::sort( lines.begin(), lines.end() );
    lines.erase( std::unique( lines.begin(), lines.end() ), lines.end() );
    ASSERT_EQ( passes, lines.size() );
}
