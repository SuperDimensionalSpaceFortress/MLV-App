// CPU-S1-FS-PLAY-FREEZE-940MS-1 r7 (adversary r7 pass on 675a9352, A2): completing a pass is a unit of the slice. It frees the
// visited set (up to the tuple cap) and hands the record over; while playing it may start only before the deadline, like a frame
// evaluation or an entry build. A walk that ended past the deadline is completed by the next call, which counts as a slice.
// This file uses only the Slicer API the 675a9352 header already had (step, stepFrom, reset, deferStart, active, StepResult,
// PassStats), so it compiles against that header too: there it fails (the RED in the r7 run dir). r8 (adversary r7 pass on
// fb2ba9ed, A1): the ended-pass lists own no heap storage; that test compiles against the a1be4705 header and fails there.
#include "../common/minitest.h"

#include "DynamicGpuConfigPrewarmSlicer.h"

#include <cstdint>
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
