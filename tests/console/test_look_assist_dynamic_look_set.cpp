// The grade set of a dynamic Look Assist curve (platform/qt/DynamicLookSet.h): what is built when, and which grade each frame shows.
// The playback model runs the real builder and GUI-side state on a fake clock: a build advances the clock and runs the frames that
// are due before it ends. The two tests with real threads use a promise and the builder's own state, never a sleep.
#include "../common/minitest.h"

#include "../../platform/qt/DynamicLookSet.h"
#include "../../platform/qt/LookAssistLifecyclePolicy.h"
#include "../../platform/qt/ResizePlaybackPolicy.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <functional>
#include <future>
#include <memory>
#include <new>
#include <system_error>
#include <utility>
#include <vector>

using namespace dynamic_look;

namespace
{

const double kFrameMs = 1000.0 / 24.0;

struct FakeEntry
{
    Tuple tuple;
    int prepared = 0; // how often a publication called it new
    LivingGrade living;
};

struct FakeSnapshot
{
    std::vector<Tuple> list;
    std::function<std::shared_ptr<FakeEntry>( const Tuple & )> onBuild;
    std::function<std::vector<Tuple>( const std::function<bool()> & )> onTuples; // empty: list
    std::vector<Tuple> tuples( const std::function<bool()> &cancelled ) const { return onTuples ? onTuples( cancelled ) : list; }
    std::shared_ptr<FakeEntry> build( const Tuple &t ) const { return onBuild( t ); }
};

using FakeLooks = LookState<FakeSnapshot, FakeEntry>;

const auto neverCancelled = []() { return false; };

std::shared_ptr<FakeEntry> entryOf( const Tuple &t )
{
    auto e = std::make_shared<FakeEntry>();
    e->tuple = t;
    return e;
}

std::vector<Tuple> exposures( int n )
{
    std::vector<Tuple> list;
    for( int i = 0; i < n; ++i ) list.push_back( { 5 * i, 6000, 0 } );
    return list;
}

Identity identityOf( uint64_t baseGen, int frames, int endExposure = 300 )
{
    Identity id;
    id.baseGen = baseGen;
    id.totalFrames = frames;
    id.keyframes = { { 0, -300, 6000, 0 }, { frames - 1, endExposure, 6000, 0 } };
    return id;
}

// The clip loops while Play is on. Tick k shows frame k % frames at k * kFrameMs and queues every frame up to lookahead ticks ahead;
// a queued frame keeps the look its lookup served. The curve lands at tick `landing`.
struct Playback
{
    int frames = 121;
    int landing = 0;
    int lookahead = 0;
    double buildMs = 68.0;
    uint64_t baseGen = 1;
    std::function<Tuple( int )> grade;
    std::function<bool( const Tuple & )> fails = []( const Tuple & ) { return false; };

    struct Frame
    {
        int queuedAt = 0;      // tick
        int publishesSeen = 0; // when it was queued
        bool allBuilt = false; // the last publication had been installed when it was queued
        Source source = Source::None;
        Tuple served;
        Tuple wanted;
    };

    FakeLooks looks{ false };
    std::vector<Frame> queued; // by tick
    int nextTick = 0;
    double now = 0.0;
    int snapshots = 0;
    int builds = 0;
    std::vector<double> publishMs;

    Tuple wantedAt( int tick ) const { return quantize( grade( tick % frames ) ); }
    void runTick( void )
    {
        const int tick = nextTick++;
        now = std::max( now, tick * kFrameMs );
        while( static_cast<int>( queued.size() ) <= tick + lookahead )
        {
            Frame f;
            f.queuedAt = tick;
            f.publishesSeen = static_cast<int>( publishMs.size() );
            f.allBuilt = looks.set && looks.set->items.size() + looks.set->failed == std::min( looks.set->tupleTotal, kMaxSetEntries );
            f.wanted = wantedAt( static_cast<int>( queued.size() ) );
            if( tick >= landing )
            {
                const Served<FakeEntry> s = lookup( f.wanted );
                f.source = s.source;
                f.served = s.tuple;
            }
            queued.push_back( f );
        }
    }
    // MainWindow::dynamicOverrideCacheEntry while Play is checked.
    Served<FakeEntry> lookup( const Tuple &wanted )
    {
        const Identity id = identityOf( baseGen, frames );
        looks.keepOnly( id );
        if( !looks.hasJob )
        {
            ++snapshots;
            auto snapshot = std::make_shared<FakeSnapshot>();
            snapshot->list = distinctTuples( frames, [this]( int f ) { return quantize( grade( f ) ); }, neverCancelled );
            snapshot->onBuild = [this]( const Tuple &t ) { return build( t ); };
            looks.start( id, snapshot, [this]() {
                if( looks.install( []( FakeEntry &e ) { ++e.prepared; } ) ) publishMs.push_back( now );
            } );
        }
        return looks.lookup( wanted );
    }
    std::shared_ptr<FakeEntry> build( const Tuple &t )
    {
        ASSERT_TRUE( builds < 5000 ); // a job that keeps being restarted fails here instead of playing for ever
        const double end = now + buildMs;
        while( nextTick * kFrameMs < end ) runTick();
        now = end;
        ++builds;
        return fails( t ) ? nullptr : entryOf( t );
    }
    // Plays until `ticks` ticks ran and every build is done.
    void play( int ticks )
    {
        while( nextTick < ticks )
        {
            runTick();
            looks.builder.runPending();
        }
    }
    // Plays until the set is complete, then one whole loop more.
    void playPastTheBuilds( void )
    {
        play( landing + 1 );
        play( nextTick + frames + lookahead + 1 );
    }
    Source shown( int tick ) const { return classifyShown( queued[tick].source, queued[tick].served, wantedAt( tick ) ); }
    double steps( int tick ) const { return distanceSteps( queued[tick].served, wantedAt( tick ) ); }
};

// Sol's B2 input: 0:-300:6000:0;120:300:6000:0, 121 frames, 24 fps, 68 ms a build, landing at frame 20.
Tuple b2Grade( int frame )
{
    return { -300 + 5 * frame, 6000, 0 };
}

} // namespace

TEST(LookAssistDynamicSet, EveryFrameAfterTheFirstPublicationIsNearItsGradeAndTheSecondLoopIsExact)
{
    for( const bool paused : { false, true } ) // paused: the look the last paused frame applied is there before Play
    {
        Playback p;
        p.landing = 20;
        p.grade = b2Grade;
        const Tuple before{ -200, 6000, 0 };
        if( paused ) p.looks.applyFixed( p.baseGen, before, entryOf( before ) );
        p.playPastTheBuilds();
        ASSERT_EQ( 1, p.snapshots );
        ASSERT_EQ( 121, p.builds );
        ASSERT_NEAR( 1088.0, p.publishMs.front() - 20 * kFrameMs, 0.001 );
        for( int tick = 0; tick < 20; ++tick ) ASSERT_TRUE( p.shown( tick ) == Source::Base );
        for( int tick = 20; tick <= 46; ++tick )
        {
            ASSERT_TRUE( p.queued[tick].source == ( paused ? Source::Fixed : Source::Base ) );
            if( paused ) ASSERT_TRUE( p.queued[tick].served == before );
        }
        for( int tick = 47; tick <= 120; ++tick )
        {
            const Source s = p.shown( tick );
            ASSERT_TRUE( s == Source::Exact || s == Source::Nearest );
            ASSERT_TRUE( p.steps( tick ) <= 4.0 );
        }
        const int complete = static_cast<int>( std::ceil( p.publishMs.back() / kFrameMs ) );
        ASSERT_TRUE( complete + 121 <= p.nextTick );
        for( int tick = complete; tick < complete + 121; ++tick ) ASSERT_TRUE( p.shown( tick ) == Source::Exact );
    }
}

TEST(LookAssistDynamicSet, AFrameQueuedBeforeAPublicationKeepsItsLookAndAtMostTheQueueDepthOfThemIsShownAfterIt)
{
    for( const int depth : { 0, 1, 2, 3 } )
    {
        Playback p;
        p.landing = 20;
        p.lookahead = depth;
        p.grade = b2Grade;
        p.playPastTheBuilds();
        int late = 0;
        for( int tick = 0; tick < p.nextTick; ++tick )
        {
            const Playback::Frame &f = p.queued[tick];
            const bool shownAfter = tick * kFrameMs >= p.publishMs.front();
            if( f.publishesSeen == 0 )
            {
                ASSERT_TRUE( p.shown( tick ) == Source::Base );
                if( shownAfter ) ++late;
                continue;
            }
            ASSERT_TRUE( p.shown( tick ) == Source::Exact || p.shown( tick ) == Source::Nearest );
        }
        ASSERT_EQ( depth, late );
    }
}

TEST(LookAssistDynamicSet, AShortCurveIsPublishedOnceAndIsExactFromThen)
{
    Playback p;
    p.frames = 15;
    p.grade = []( int frame ) { return Tuple{ 5 * frame, 6000, 0 }; };
    p.playPastTheBuilds();
    ASSERT_EQ( 15, p.builds );
    ASSERT_EQ( 1, static_cast<int>( p.publishMs.size() ) );
    for( int tick = 0; tick < p.nextTick; ++tick )
    {
        if( p.queued[tick].publishesSeen ) ASSERT_TRUE( p.shown( tick ) == Source::Exact );
    }
}

TEST(LookAssistDynamicSet, ALongCurveStaysWithinTheCapAndWithinOneStep)
{
    Playback p;
    p.frames = 300;
    p.grade = []( int frame ) { return Tuple{ 0, 2000 + 25 * frame, 0 }; };
    p.playPastTheBuilds();
    ASSERT_EQ( 300, static_cast<int>( p.looks.set->tupleTotal ) );
    ASSERT_EQ( 248, static_cast<int>( p.looks.set->items.size() ) );
    ASSERT_EQ( 248, p.builds );
    for( int frame = 0; frame < 300; ++frame )
    {
        ASSERT_TRUE( distanceSteps( p.looks.lookup( quantize( p.grade( frame ) ) ).tuple, quantize( p.grade( frame ) ) ) <= 1.0 );
    }
}

TEST(LookAssistDynamicSet, BuildOrderCoversTheCurveCoarseToFineWithoutDuplicates)
{
    for( const size_t n : { 0, 1, 2, 15, 16, 17, 31, 32, 121, 248, 249, 300, 936 } )
    {
        const BuildOrder order = buildOrder( exposures( static_cast<int>( n ) ), kMaxSetEntries );
        ASSERT_EQ( std::min( n, kMaxSetEntries ), order.indices.size() );
        std::vector<size_t> sorted = order.indices;
        std::sort( sorted.begin(), sorted.end() );
        ASSERT_TRUE( std::adjacent_find( sorted.begin(), sorted.end() ) == sorted.end() );
        if( n == 0 )
        {
            ASSERT_TRUE( order.publishAt.empty() );
            continue;
        }
        ASSERT_TRUE( sorted.back() < n );
        const auto firstLevel = order.indices.begin() + static_cast<std::ptrdiff_t>( order.publishAt.front() );
        ASSERT_TRUE( std::find( order.indices.begin(), firstLevel, size_t( 0 ) ) != firstLevel );
        ASSERT_TRUE( std::find( order.indices.begin(), firstLevel, n - 1 ) != firstLevel );
        ASSERT_TRUE( std::adjacent_find( order.publishAt.begin(), order.publishAt.end(), std::greater_equal<size_t>() ) == order.publishAt.end() );
        ASSERT_EQ( order.indices.size(), order.publishAt.back() );
        if( n <= 16 ) ASSERT_EQ( 1, static_cast<int>( order.publishAt.size() ) );
        else ASSERT_EQ( 16, static_cast<int>( order.publishAt.front() ) );
    }
}

TEST(LookAssistDynamicSet, DistinctTuplesKeepTheOrderOfTheCurve)
{
    const int values[] = { 10, 10, 5, 10, 0, 5 };
    const std::vector<Tuple> t = distinctTuples( 6, [&values]( int f ) { return Tuple{ values[f], 6000, 0 }; }, neverCancelled );
    ASSERT_EQ( 3, static_cast<int>( t.size() ) );
    ASSERT_EQ( 10, t[0].exposure );
    ASSERT_EQ( 5, t[1].exposure );
    ASSERT_EQ( 0, t[2].exposure );
    // The steps the playing override has always used: half a step rounds away from zero.
    ASSERT_TRUE( ( quantize( { 3, 6012, 1 } ) == Tuple{ 5, 6000, 2 } ) );
    ASSERT_TRUE( ( quantize( { -3, 6013, -1 } ) == Tuple{ -5, 6025, -2 } ) );
    ASSERT_TRUE( ( quantize( { 2, 5987, 0 } ) == Tuple{ 0, 5975, 0 } ) );
}

TEST(LookAssistDynamicSet, ATieGoesToTheEarlierGradeOfTheCurve)
{
    LookSet<FakeEntry> set;
    set.items.push_back( { 0, 1, { 10, 6000, 0 }, entryOf( { 10, 6000, 0 } ) } );
    set.items.push_back( { 1, 0, { 0, 6000, 0 }, entryOf( { 0, 6000, 0 } ) } );
    const Served<FakeEntry> s = serve( &set, Served<FakeEntry>(), Tuple{ 5, 6000, 0 } );
    ASSERT_TRUE( s.source == Source::Nearest );
    ASSERT_EQ( 10, s.tuple.exposure );
    // One step of each kind counts the same.
    ASSERT_NEAR( 3.0, distanceSteps( { 0, 6000, 0 }, { 5, 5975, -2 } ), 1e-9 );
}

TEST(LookAssistDynamicSet, MovedDualIsoPeaksTakeNoSecondSnapshot)
{
    // Three frames in a row with peaks 29952, 30208 and 30464 while one set builds. The peaks are no part of the identity; the served
    // copy of the config takes them.
    struct Config
    {
        bool applyHighlightReconstruction = true;
        bool highlightReconDualIso = true;
        bool applyGradient = false;
        int highestGreenDiso = 29952;
        int gradientHighestGreenDiso = 0;
        uint64_t signature = 7;
        uint64_t lutGroupDigests[3] = { 11, 22, 33 };
    };
    Playback p;
    p.grade = b2Grade;
    const Config built;
    for( const int peak : { 29952, 30208, 30464 } )
    {
        p.lookup( p.wantedAt( 0 ) );
        Config served = built;
        refreshDualIsoPeaks( served, peak, peak, 1 );
        ASSERT_EQ( peak, served.highestGreenDiso );
        ASSERT_EQ( peak == 29952, served.signature == built.signature );
    }
    ASSERT_EQ( 1, p.snapshots );
    ASSERT_EQ( 1, p.looks.sets );
}

TEST(LookAssistDynamicSet, ANewKeyInTheMiddleOfAJobEndsItAndTheNewJobRuns)
{
    FakeLooks looks( false );
    int oldBuilds = 0;
    int newBuilds = 0;
    int posts = 0;
    const Identity next = identityOf( 1, 121, 295 ); // one field of one keyframe differs
    ASSERT_FALSE( identityOf( 1, 121 ) == next );
    auto second = std::make_shared<FakeSnapshot>();
    second->list = exposures( 20 );
    second->onBuild = [&]( const Tuple &t ) { ++newBuilds; return entryOf( t ); };
    auto first = std::make_shared<FakeSnapshot>();
    first->list = exposures( 121 );
    first->onBuild = [&]( const Tuple &t ) {
        if( ++oldBuilds == 16 ) // the build whose end would publish the first level
        {
            looks.keepOnly( next );
            ASSERT_FALSE( looks.hasJob );
            looks.start( next, second, [&]() { ++posts; } );
        }
        return entryOf( t );
    };
    looks.start( identityOf( 1, 121 ), first, []() { ASSERT_TRUE( false ); } );
    looks.builder.runPending();
    ASSERT_EQ( 16, oldBuilds );
    ASSERT_EQ( 20, newBuilds );
    ASSERT_EQ( 2, posts );
    ASSERT_TRUE( looks.install( []( FakeEntry & ) {} ) );
    ASSERT_TRUE( looks.set->identity == next );
    ASSERT_EQ( 20, static_cast<int>( looks.set->items.size() ) );
    // Every field of the identity counts.
    for( int field = 0; field < 4; ++field )
    {
        Identity other = next;
        ++other.keyframes[1][field];
        ASSERT_FALSE( other == next );
    }
    ASSERT_FALSE( identityOf( 2, 121, 295 ) == next );
    Identity shorter = next;
    --shorter.totalFrames;
    ASSERT_FALSE( shorter == next );
}

namespace
{

// A payload and a snapshot that count themselves, for the tests with a real worker thread.
struct Counted
{
    explicit Counted( std::atomic<int> *n ) : alive( n ) { ++*alive; }
    ~Counted() { --*alive; }
    Counted( const Counted & ) = delete;
    Counted &operator=( const Counted & ) = delete;
    std::atomic<int> *alive;
};

struct CountedSnapshot
{
    explicit CountedSnapshot( std::atomic<int> *n ) : self( n ) {}
    Counted self;
    std::function<void()> onBuild;
    mutable std::function<bool()> cancelled; // worker thread only
    std::vector<Tuple> tuples( const std::function<bool()> &c ) const
    {
        cancelled = c;
        return exposures( 121 );
    }
    std::shared_ptr<Counted> build( const Tuple & ) const
    {
        onBuild();
        return std::make_shared<Counted>( self.alive );
    }
};

// Runs a job on the builder's own thread up to its 17th build, with the first level published and not taken, ends it with `end`
// while that build is in flight, and checks that nothing runs or lives on return. The build ends only once it sees the cancel, so it
// is in flight when `end` is called, whatever the scheduling.
void endsWithNothingAlive( const std::function<void( SetBuilder<CountedSnapshot, Counted> & )> &end )
{
    std::atomic<int> alive{ 0 };
    std::atomic<int> running{ 0 };
    std::atomic<int> posts{ 0 };
    SetBuilder<CountedSnapshot, Counted> builder;
    std::promise<void> inFlight;
    int builds = 0;
    auto snapshot = std::make_shared<CountedSnapshot>( &alive );
    snapshot->onBuild = [&, job = snapshot.get()]() {
        ++running;
        if( ++builds == 17 )
        {
            inFlight.set_value();
            while( !job->cancelled() ) std::this_thread::yield();
        }
        --running;
    };
    builder.start( { identityOf( 1, 121 ), std::move( snapshot ), [&]() { ++posts; } } );
    inFlight.get_future().wait();
    builder.retire( std::make_shared<Counted>( &alive ) );
    ASSERT_EQ( 1, posts.load() );
    ASSERT_EQ( 1, running.load() );
    end( builder );
    ASSERT_EQ( 0, running.load() );
    ASSERT_EQ( 0, alive.load() );
    ASSERT_EQ( 17, builds );
    ASSERT_EQ( 1, posts.load() );
    ASSERT_TRUE( builder.take().set == nullptr );
}

} // namespace

TEST(LookAssistDynamicSet, CancelAndWaitIdleLeavesNoBuildAndNoPayload)
{
    for( int i = 0; i < 20; ++i )
    {
        endsWithNothingAlive( []( SetBuilder<CountedSnapshot, Counted> &b ) { b.cancelAndWaitIdle(); } );
    }
}

TEST(LookAssistDynamicSet, StopAndJoinLeavesNoBuildAndNoPayloadAndRefusesALaterJob)
{
    for( int i = 0; i < 20; ++i )
    {
        endsWithNothingAlive( []( SetBuilder<CountedSnapshot, Counted> &b ) {
            b.stopAndJoin();
            std::atomic<int> alive{ 0 };
            auto late = std::make_shared<CountedSnapshot>( &alive );
            late->onBuild = []() {};
            b.start( { identityOf( 1, 121 ), std::move( late ), []() {} } );
            b.retire( std::make_shared<Counted>( &alive ) );
            b.cancelAndWaitIdle();
            ASSERT_EQ( 0, alive.load() );
        } );
    }
}

namespace
{

// std::thread on a system that gives no thread.
struct RefusedThread
{
    RefusedThread() = default;
    template <typename Run>
    explicit RefusedThread( Run && ) { throw std::system_error( std::make_error_code( std::errc::resource_unavailable_try_again ) ); }
    bool joinable( void ) const { return false; }
    void join( void ) {}
};

} // namespace

TEST(LookAssistDynamicSet, AThreadThatCannotStartKeepsNothingOfTheRefusedJobs)
{
    // Every draw of a Play tries again: 120 draws, and nothing of any of them may stay.
    std::atomic<int> alive{ 0 };
    LookState<CountedSnapshot, Counted, RefusedThread> looks;
    for( int draw = 0; draw < 120; ++draw )
    {
        auto snapshot = std::make_shared<CountedSnapshot>( &alive );
        snapshot->onBuild = []() { ASSERT_TRUE( false ); };
        looks.start( identityOf( 1, 121 ), std::move( snapshot ), []() {} );
        ASSERT_FALSE( looks.hasJob );
        ASSERT_EQ( 0, alive.load() );
        looks.builder.retire( std::make_shared<Counted>( &alive ) );
        ASSERT_EQ( 0, alive.load() );
    }
    ASSERT_EQ( 0, looks.sets );
    // The destructor cancels: that must not need memory (the list nodes only move).
    static_assert( noexcept( std::declval<SetBuilder<CountedSnapshot, Counted> &>().cancel() ), "cancel cannot fail" );
}

TEST(LookAssistDynamicSet, AJobAfterACancelBuildsOnTheSameThread)
{
    std::atomic<int> alive{ 0 };
    SetBuilder<CountedSnapshot, Counted> builder;
    for( int round = 0; round < 3; ++round )
    {
        std::promise<void> complete;
        auto snapshot = std::make_shared<CountedSnapshot>( &alive );
        snapshot->onBuild = []() {};
        int posts = 0;
        builder.start( { identityOf( 1, 121 ), std::move( snapshot ), [&]() { if( ++posts == 4 ) complete.set_value(); } } );
        complete.get_future().wait(); // 16, 44, 84 and 121 builds
        auto p = builder.take();
        while( !p.set ) // the worker held the mutex just then: ask again, as the next tick does
        {
            std::this_thread::yield();
            p = builder.take();
        }
        ASSERT_EQ( 121, static_cast<int>( p.set->items.size() ) );
        ASSERT_EQ( 0, static_cast<int>( p.firstNew ) );
        builder.cancelAndWaitIdle();
    }
    ASSERT_EQ( 0, alive.load() );
}

TEST(LookAssistDynamicSet, AFailedBuildIsSkippedAndAllFailedPublishesNothingAndStartsNothing)
{
    Playback one;
    one.grade = b2Grade;
    one.fails = []( const Tuple &t ) { return t.exposure == 0; }; // frame 60
    one.playPastTheBuilds();
    ASSERT_EQ( 1, static_cast<int>( one.looks.set->failed ) );
    ASSERT_EQ( 1, static_cast<int>( one.looks.builder.progress().failed ) );
    ASSERT_EQ( 120, static_cast<int>( one.looks.builder.progress().built ) );
    for( int frame = 0; frame < 121; ++frame )
    {
        const Served<FakeEntry> s = one.looks.lookup( b2Grade( frame ) );
        ASSERT_TRUE( s.source == ( frame == 60 ? Source::Nearest : Source::Exact ) );
        ASSERT_TRUE( distanceSteps( s.tuple, b2Grade( frame ) ) <= 1.0 );
    }

    Playback all;
    all.grade = b2Grade;
    all.fails = []( const Tuple & ) { return true; };
    all.playPastTheBuilds();
    ASSERT_EQ( 1, all.snapshots );
    ASSERT_EQ( 121, all.builds );
    ASSERT_TRUE( all.publishMs.empty() );
    ASSERT_EQ( 121, static_cast<int>( all.looks.builder.progress().failed ) );
    for( int tick = 0; tick < all.nextTick; ++tick ) ASSERT_TRUE( all.shown( tick ) == Source::Base );
}

TEST(LookAssistDynamicSet, AReplacedPublicationKeepsItsEntriesMarkedNew)
{
    // 121 grades are published at 16, 44, 84 and 121 builds. Bit k of the mask: the GUI thread takes publication k right after its post. Each
    // entry is prepared exactly once, whatever was replaced untaken.
    for( int mask = 0; mask < 16; ++mask )
    {
        FakeLooks looks( false );
        int publication = 0;
        size_t seen = 0;
        const auto take = [&]() {
            const auto prepare = []( FakeEntry &e ) { ++e.prepared; };
            const bool installed = looks.install( prepare );
            if( !installed ) return;
            seen = looks.set->items.size();
            for( const auto &item : looks.set->items ) ASSERT_EQ( 1, item.entry->prepared );
        };
        auto snapshot = std::make_shared<FakeSnapshot>();
        snapshot->list = exposures( 121 );
        snapshot->onBuild = entryOf;
        looks.start( identityOf( 1, 121 ), snapshot, [&]() {
            if( mask & ( 1 << publication++ ) ) take();
        } );
        looks.builder.runPending();
        ASSERT_EQ( 4, publication );
        take();
        ASSERT_EQ( 121, static_cast<int>( seen ) );
    }
}

TEST(LookAssistDynamicSet, TheFixedLookHoldsUntilTheFirstPublicationAndEndsWithItsSettings)
{
    Playback p;
    p.grade = b2Grade;
    const Tuple paused{ 17, 5010, 3 }; // a paused grade is not quantized
    const auto entry = entryOf( paused );
    p.looks.applyFixed( p.baseGen, paused, entry );
    int fixed = 0;
    p.play( 1 );
    for( int tick = 0; tick < p.nextTick; ++tick )
    {
        if( p.queued[tick].publishesSeen ) continue;
        ASSERT_TRUE( p.queued[tick].source == Source::Fixed );
        ASSERT_TRUE( p.queued[tick].served == paused );
        ++fixed;
    }
    ASSERT_EQ( 27, fixed );
    ASSERT_TRUE( p.looks.fixed.entry == entry );

    // Other base settings: the next lookup drops it, and the set with it.
    p.baseGen = 2;
    ASSERT_TRUE( p.lookup( p.wantedAt( 0 ) ).source == Source::Base );
    ASSERT_TRUE( p.looks.fixed.entry == nullptr );
    ASSERT_TRUE( p.looks.set == nullptr );
    ASSERT_EQ( 2, p.snapshots );
}

TEST(LookAssistDynamicSet, ShownGradesAreCountedAgainstTheGradeTheCurveWants)
{
    const Tuple a{ 10, 6000, 0 };
    const Tuple b{ 15, 6000, 0 };
    ASSERT_TRUE( classifyShown( Source::Exact, a, a ) == Source::Exact );
    ASSERT_TRUE( classifyShown( Source::Exact, a, b ) == Source::Nearest ); // the curve moved after it was queued
    ASSERT_TRUE( classifyShown( Source::Nearest, a, a ) == Source::Exact );
    ASSERT_TRUE( classifyShown( Source::Nearest, a, b ) == Source::Nearest );
    ASSERT_TRUE( classifyShown( Source::Fixed, a, b ) == Source::Fixed );
    ASSERT_TRUE( classifyShown( Source::Fixed, a, a ) == Source::Exact );
    ASSERT_TRUE( classifyShown( Source::Base, a, a ) == Source::Base );
    ASSERT_TRUE( classifyShown( Source::None, a, a ) == Source::Base ); // queued with no active override

    PlayGradeCounts c;
    ASSERT_EQ( 0, c.firstExactAt );
    ASSERT_EQ( 0, c.lastInexactAt );
    for( const Source s : { Source::Base, Source::Fixed, Source::Nearest, Source::Exact, Source::Nearest, Source::Exact, Source::Exact } ) c.add( s );
    ASSERT_EQ( 7, c.shown );
    ASSERT_EQ( 3, c.exact );
    ASSERT_EQ( 2, c.nearest );
    ASSERT_EQ( 1, c.fixed );
    ASSERT_EQ( 1, c.base );
    ASSERT_EQ( 4, c.firstExactAt );
    ASSERT_EQ( 5, c.lastInexactAt );
}

TEST(LookAssistDynamicSet, TimingSweepEveryFrameQueuedAfterAPublicationIsCloseAndAfterTheLastIsExact)
{
    // Build time 20..140 ms, number of grades, landing frame and look-ahead depth. After the first publication a frame is at most half
    // the widest gap of the first level away from its grade; after the last one it is exact, or within one step past the cap.
    int cases = 0;
    int worst = 0;
    for( int buildMs = 20; buildMs <= 140; buildMs += 10 )
    {
        for( const int n : { 1, 15, 16, 17, 121, 300 } )
        {
            const int gap = n <= 16 ? 0 : ( n - 1 + 14 ) / 15;
            const double bound = ( gap + 1 ) / 2;
            for( const int landing : { 0, 1, 20, 119 } )
            {
                for( int depth = 0; depth <= 3; ++depth )
                {
                    Playback p;
                    p.frames = std::max( 121, n );
                    p.buildMs = buildMs;
                    p.landing = landing;
                    p.lookahead = depth;
                    p.grade = [n, &p]( int frame ) { return Tuple{ 5 * ( frame * n / p.frames ), 6000, 0 }; };
                    p.playPastTheBuilds();
                    bool ok = p.builds == std::min( n, 248 ) && p.snapshots == 1 && !p.publishMs.empty();
                    int after = 0;
                    for( int tick = 0; tick < p.nextTick; ++tick )
                    {
                        const Playback::Frame &f = p.queued[tick];
                        const Source s = p.shown( tick );
                        const double steps = p.steps( tick );
                        if( f.publishesSeen > 0 )
                        {
                            ok = ok && ( s == Source::Exact || s == Source::Nearest ) && steps <= bound;
                            worst = std::max( worst, static_cast<int>( steps ) );
                        }
                        if( f.allBuilt )
                        {
                            ok = ok && ( n <= 248 ? s == Source::Exact : steps <= 1.0 );
                            ++after;
                        }
                    }
                    if( !ok || after < p.frames )
                    {
                        std::printf( "[timing-sweep] build_ms=%d grades=%d landing=%d depth=%d after=%d\n", buildMs, n, landing, depth, after );
                    }
                    ASSERT_TRUE( ok );
                    ASSERT_TRUE( after >= p.frames );
                    ++cases;
                }
            }
        }
    }
    std::printf( "[timing-sweep] points=%d worst_steps=%d\n", cases, worst );
    ASSERT_EQ( 13 * 6 * 4 * 4, cases );
}

namespace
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

} // namespace

TEST(LookAssistDynamicSet, AServedConfigTakesTheLiveDualIsoPeaks)
{
    // Every built x live pair of a peak grid (the engine's (i-1)<<8 values and 65535), with and without a gradient, against "a config
    // built now": its peaks, the same signature and digests exactly when the peaks did not move, a different signature for every other
    // peak. A config that does not read the peaks is untouched.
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
                FakePeakConfig c;
                c.applyGradient = gradientOn != 0;
                c.highestGreenDiso = from;
                c.gradientHighestGreenDiso = gradientOn ? from : 0;
                const FakePeakConfig before = c;
                refreshDualIsoPeaks( c, to, to, 1 );
                ASSERT_EQ( to, c.highestGreenDiso );
                ASSERT_EQ( gradientOn ? to : 0, c.gradientHighestGreenDiso );
                ASSERT_EQ( from == to, c.signature == before.signature );
                ASSERT_EQ( from == to, c.lutGroupDigests[1] == before.lutGroupDigests[1] );
                ASSERT_EQ( before.lutGroupDigests[0], c.lutGroupDigests[0] );
                ASSERT_EQ( before.lutGroupDigests[2], c.lutGroupDigests[2] );
                signatures.push_back( c.signature );
                for( int off = 0; off < 2; ++off )
                {
                    FakePeakConfig idle = before;
                    ( off ? idle.applyHighlightReconstruction : idle.highlightReconDualIso ) = false;
                    refreshDualIsoPeaks( idle, to, to, 1 );
                    ASSERT_EQ( from, idle.highestGreenDiso );
                    ASSERT_EQ( before.signature, idle.signature );
                }
            }
            std::sort( signatures.begin(), signatures.end() );
            ASSERT_TRUE( std::adjacent_find( signatures.begin(), signatures.end() ) == signatures.end() );
        }
    }
}

TEST(LookAssistDynamicSet, AMovedGradientMaskOrCameraMatrixMovesTheKey)
{
    // Every (gradient applied with revision, camera matrix) pair has its own key; a mask no gradient reads has none.
    std::vector<uint64_t> keys;
    for( uint64_t revision = 0; revision < 300; ++revision )
    {
        for( int cam = 0; cam < 3; ++cam )
        {
            keys.push_back( unhashedInputsKey( true, revision, static_cast<uint8_t>( cam ) ) );
            ASSERT_EQ( unhashedInputsKey( false, 0, static_cast<uint8_t>( cam ) ), unhashedInputsKey( false, revision, static_cast<uint8_t>( cam ) ) );
        }
    }
    for( int cam = 0; cam < 3; ++cam ) keys.push_back( unhashedInputsKey( false, 0, static_cast<uint8_t>( cam ) ) );
    std::sort( keys.begin(), keys.end() );
    ASSERT_TRUE( std::adjacent_find( keys.begin(), keys.end() ) == keys.end() );
}

TEST(LookAssistDynamicSet, AJumpingCurveIsServedWithinTheBoundOfItsLevel)
{
    // Every publication p is of level 16, 32, 64, 128 or later, so no wanted grade may be further than way / ( level - 1 ) from the
    // nearest built one, plus the furthest a failed grade is from its own nearest built one (0 when no build failed). First the two curves with one four-stop spike, whose spike an even spacing by index leaves out for good (249
    // grades, spike 124) or in the first level (17 grades, spike 8), then random walks with jumps.
    const auto check = []( const std::vector<Tuple> &grades, const std::function<bool( size_t )> &fails ) {
        double way = 0.0;
        for( size_t i = 1; i < grades.size(); ++i ) way += distanceSteps( grades[i - 1], grades[i] );
        const double levels[] = { 16.0, 32.0, 64.0, 128.0 };
        size_t publication = 0;
        FakeLooks looks( false );
        auto snapshot = std::make_shared<FakeSnapshot>();
        snapshot->list = grades;
        std::vector<Tuple> failed;
        snapshot->onBuild = [&]( const Tuple &t ) {
            if( !fails( static_cast<size_t>( std::find( grades.begin(), grades.end(), t ) - grades.begin() ) ) ) return entryOf( t );
            failed.push_back( t );
            return std::shared_ptr<FakeEntry>();
        };
        looks.start( identityOf( 1, static_cast<int>( grades.size() ) ), snapshot, [&]() {
            ASSERT_TRUE( looks.install( []( FakeEntry & ) {} ) );
            double failedReach = 0.0;
            for( const Tuple &t : failed ) failedReach = std::max( failedReach, distanceSteps( looks.lookup( t ).tuple, t ) );
            const double level = std::min( levels[std::min( publication++, size_t( 3 ) )], static_cast<double>( grades.size() ) );
            for( const Tuple &wanted : grades )
            {
                ASSERT_TRUE( ( distanceSteps( looks.lookup( wanted ).tuple, wanted ) - failedReach ) * ( level - 1.0 ) <= way + 1e-6 );
            }
        } );
        looks.builder.runPending();
        ASSERT_TRUE( publication > 0 );
        const size_t limit = std::min( grades.size(), kMaxSetEntries );
        ASSERT_EQ( limit, looks.set->items.size() + failed.size() );
        return looks.set;
    };
    const auto none = []( size_t ) { return false; };
    // 40 grades one step apart, the first one fails: at the first publication frame 0 is three steps off, where 39 / 15 = 2.6 holds
    // for a level without a failure. Every other single failure too.
    for( size_t bad = 0; bad < 40; ++bad ) check( exposures( 40 ), [bad]( size_t i ) { return i == bad; } );
    for( const int n : { 17, 249 } )
    {
        const int spike = n / 2;
        std::vector<Tuple> grades;
        for( int i = 0; i < n; ++i ) grades.push_back( { i == spike ? 400 : 0, 2000 + 25 * i, 0 } );
        const auto complete = check( grades, none );
        ASSERT_TRUE( serve( complete.get(), Served<FakeEntry>(), grades[spike] ).source == Source::Exact );
    }
    uint32_t state = 12345;
    const auto random = [&state]( int below ) {
        state = state * 1664525u + 1013904223u;
        return static_cast<int>( ( state >> 8 ) % static_cast<uint32_t>( below ) );
    };
    for( int run = 0; run < 60; ++run )
    {
        const int frames = 2 + random( run % 3 ? 900 : 60 );
        const int jumpy = 2 + random( 60 );
        std::vector<Tuple> walk;
        Tuple t;
        for( int f = 0; f < frames; ++f )
        {
            if( random( jumpy ) == 0 ) t = { 5 * ( random( 161 ) - 80 ), 2000 + 25 * random( 321 ), 2 * ( random( 101 ) - 50 ) };
            else t.exposure = std::max( -400, std::min( 400, t.exposure + 5 * ( random( 3 ) - 1 ) ) );
            walk.push_back( t );
        }
        const std::vector<Tuple> grades = distinctTuples( frames, [&walk]( int f ) { return walk[static_cast<size_t>( f )]; }, neverCancelled );
        check( grades, none );
        const size_t every = 3 + static_cast<size_t>( random( 20 ) );
        check( grades, [every]( size_t i ) { return i % every == 1; } );
    }
}

TEST(LookAssistDynamicSet, ACancelEndsTheWalkOverTheFramesOfALongClip)
{
    FakeLooks looks( false );
    int walked = 0;
    int builds = 0;
    auto snapshot = std::make_shared<FakeSnapshot>();
    snapshot->onTuples = [&]( const std::function<bool()> &cancelled ) {
        return distinctTuples( 864000, [&]( int frame ) {
            ++walked;
            if( frame == 5 ) looks.dropSet();
            return Tuple{ 5 * ( frame % 100 ), 6000, 0 };
        }, cancelled );
    };
    snapshot->onBuild = [&]( const Tuple &t ) { ++builds; return entryOf( t ); };
    looks.start( identityOf( 1, 864000 ), snapshot, []() { ASSERT_TRUE( false ); } );
    looks.builder.runPending();
    ASSERT_EQ( 6, walked );
    ASSERT_EQ( 0, builds );
}

TEST(LookAssistDynamicSet, NoMemoryForAnEntryIsAFailedBuildAndForTheListEndsTheJob)
{
    Playback p;
    p.grade = b2Grade;
    p.fails = []( const Tuple &t ) { if( t.exposure == 0 ) throw std::bad_alloc(); return false; }; // frame 60
    p.playPastTheBuilds();
    ASSERT_EQ( 1, p.snapshots );
    ASSERT_EQ( 1, static_cast<int>( p.looks.builder.progress().failed ) );
    ASSERT_EQ( 120, static_cast<int>( p.looks.set->items.size() ) );
    ASSERT_TRUE( p.looks.lookup( b2Grade( 60 ) ).source == Source::Nearest );

    FakeLooks looks( false );
    auto snapshot = std::make_shared<FakeSnapshot>();
    snapshot->onTuples = []( const std::function<bool()> & ) -> std::vector<Tuple> { throw std::bad_alloc(); };
    snapshot->onBuild = entryOf;
    looks.start( identityOf( 1, 121 ), snapshot, []() { ASSERT_TRUE( false ); } );
    looks.builder.runPending();
    auto next = std::make_shared<FakeSnapshot>();
    next->list = exposures( 3 );
    next->onBuild = entryOf;
    int posts = 0;
    looks.start( identityOf( 2, 3 ), next, [&]() { ++posts; } );
    looks.builder.runPending();
    looks.builder.cancelAndWaitIdle();
    ASSERT_EQ( 1, posts );
}

TEST(LookAssistDynamicSet, TheFiguresOfAPublicationAreThereWhenItIs)
{
    // A Stop may read the figures right after the GUI thread took a publication, before the worker goes on.
    FakeLooks looks( false );
    auto snapshot = std::make_shared<FakeSnapshot>();
    snapshot->list = exposures( 121 );
    snapshot->onBuild = []( const Tuple &t ) { return t.exposure == 0 ? nullptr : entryOf( t ); };
    int posts = 0;
    looks.start( identityOf( 1, 121 ), snapshot, [&]() {
        ++posts;
        ASSERT_TRUE( looks.install( []( FakeEntry & ) {} ) );
        const auto figures = looks.builder.progress();
        ASSERT_EQ( looks.set->tupleTotal, figures.tuples );
        ASSERT_EQ( looks.set->built, figures.built );
        ASSERT_EQ( looks.set->failed, figures.failed );
        ASSERT_NEAR( looks.set->workerMs, figures.workerMs, 0.0 );
    } );
    looks.builder.runPending();
    ASSERT_EQ( 4, posts );
}

TEST(LookAssistDynamicSet, AFrameThatPlayHoldsGetsItsExactGrade)
{
    // A loop whose ticks all land on one position (Cut In = Cut Out, or Cut 1..2 with Drop Frame), with the real builder, lookup and
    // duplicate suppression around timerFrameEvent's order: poll, suppress, draw. The curve is there at the first draw or lands later;
    // the first starts, the first lists and the call of a publication may get no memory. One draw each, and then the exact grade.
    for( const int landing : { 0, 5 } )
    {
        for( const int refusedStarts : { 0, 1, 3 } )
        {
            for( const int refusedLists : { 0, 1, 3 } )
            {
                for( const bool lostCall : { false, true } )
                {
                    FakeLooks looks( false );
                    bool redraw = false;
                    int lastDrawn = -1;
                    int draws = 0;
                    int starts = 0;
                    int lists = 0;
                    Source onScreen = Source::None;
                    const auto install = [&]() { if( looks.install( []( FakeEntry & ) {} ) ) redraw = true; };
                    for( int tick = 0; tick < 30; ++tick )
                    {
                        if( tick == landing ) redraw = true;
                        if( tick >= landing )
                        {
                            install();
                            if( !looks.jobStands() ) redraw = true;
                        }
                        if( !resize_playback_policy::suppressDuplicatePlaybackDraw( true, 0, lastDrawn, redraw ) )
                        {
                            redraw = false;
                            lastDrawn = 0;
                            ++draws;
                            if( tick < landing ) continue;
                            const Identity id = identityOf( 1, 120 );
                            looks.keepOnly( id );
                            if( !looks.hasJob && ++starts > refusedStarts )
                            {
                                auto snapshot = std::make_shared<FakeSnapshot>();
                                snapshot->onTuples = [&]( const std::function<bool()> & ) {
                                    if( ++lists <= refusedLists ) throw std::bad_alloc();
                                    return exposures( 2 );
                                };
                                snapshot->onBuild = entryOf;
                                looks.start( id, snapshot, [&]() {
                                    if( lostCall ) throw std::bad_alloc();
                                    install();
                                } );
                            }
                            onScreen = looks.lookup( { 0, 6000, 0 } ).source;
                        }
                        looks.builder.runPending();
                    }
                    ASSERT_TRUE( onScreen == Source::Exact );
                    ASSERT_EQ( 2 + refusedStarts + refusedLists + ( landing ? 1 : 0 ), draws );
                }
            }
        }
    }
}

TEST(LookAssistDynamicSet, AJobWithoutMemoryForItsListIsStartedAgainForTheSameSettings)
{
    FakeLooks looks( false );
    const Identity id = identityOf( 1, 121 );
    auto snapshot = std::make_shared<FakeSnapshot>();
    snapshot->list = exposures( 40 );
    snapshot->onTuples = []( const std::function<bool()> & ) -> std::vector<Tuple> { throw std::bad_alloc(); };
    snapshot->onBuild = entryOf;
    looks.start( id, snapshot, []() {} );
    looks.builder.runPending();
    ASSERT_EQ( 0, static_cast<int>( looks.builder.progress().built ) );
    looks.keepOnly( id );
    ASSERT_FALSE( looks.hasJob );
    snapshot->onTuples = nullptr;
    looks.start( id, snapshot, []() {} );
    looks.builder.runPending();
    looks.keepOnly( id );
    ASSERT_TRUE( looks.hasJob );
    ASSERT_TRUE( looks.install( []( FakeEntry & ) {} ) );
    ASSERT_EQ( 40, static_cast<int>( looks.set->items.size() ) );
}

TEST(LookAssistDynamicSet, APublicationWhoseCallGotNoMemoryWaitsForThePollAndTheJobGoesOn)
{
    // 40 grades, published at 16, 32 and 40. Bit k of the mask: the call of publication k gets no memory.
    for( int mask = 0; mask < 8; ++mask )
    {
        FakeLooks looks( false );
        int calls = 0;
        auto snapshot = std::make_shared<FakeSnapshot>();
        snapshot->list = exposures( 40 );
        snapshot->onBuild = entryOf;
        looks.start( identityOf( 1, 40 ), snapshot, [&]() {
            if( mask & ( 1 << calls++ ) ) throw std::bad_alloc();
            ASSERT_TRUE( looks.install( []( FakeEntry & ) {} ) );
        } );
        looks.builder.runPending();
        ASSERT_EQ( 3, calls );
        ASSERT_EQ( ( mask & 4 ) != 0, looks.install( []( FakeEntry & ) {} ) ); // the poll of the next tick
        const auto figures = looks.builder.progress();
        ASSERT_EQ( 40, static_cast<int>( figures.built ) );
        ASSERT_EQ( figures.built, looks.set->items.size() );
        for( const Tuple &t : exposures( 40 ) ) ASSERT_TRUE( looks.lookup( t ).source == Source::Exact );
    }
}

namespace
{

// The builder's private mutex, to hold it as a preempted worker does. An explicit instantiation may name a private member.
struct BuilderMutex
{
    using Member = std::mutex SetBuilder<FakeSnapshot, FakeEntry>::*;
    friend Member memberOf( BuilderMutex );
};
template <typename Tag, typename Tag::Member member>
struct MemberOf
{
    friend typename Tag::Member memberOf( Tag ) { return member; }
};
template struct MemberOf<BuilderMutex, &SetBuilder<FakeSnapshot, FakeEntry>::m_mutex>;

} // namespace

TEST(LookAssistDynamicSet, APlayingTickDoesNotWaitWhileTheWorkerHoldsItsMutex)
{
    // 40 grades, published at 16, 32 and 40. The first publication is on screen or none is; the last one waits in the outbox.
    for( const bool shown : { false, true } )
    {
        FakeLooks looks( false );
        int calls = 0;
        auto snapshot = std::make_shared<FakeSnapshot>();
        snapshot->list = exposures( 40 );
        snapshot->onBuild = entryOf;
        const Identity id = identityOf( 1, 40 );
        looks.start( id, snapshot, [&]() {
            if( calls++ == 0 && shown ) ASSERT_TRUE( looks.install( []( FakeEntry & ) {} ) );
        } );
        looks.builder.runPending();
        ASSERT_EQ( 3, calls );

        // What a playing tick asks (pollDynamicLookSet), then the lookup of its draw.
        bool installed = true;
        bool stands = false;
        Source look = Source::None;
        std::promise<void> returned;
        std::unique_lock<std::mutex> worker( looks.builder.*memberOf( BuilderMutex() ) );
        std::thread tick( [&]() {
            installed = looks.install( []( FakeEntry & ) {} );
            stands = looks.jobStands();
            looks.keepOnly( id );
            look = looks.lookup( { 5 * 39, 6000, 0 } ).source;
            returned.set_value();
        } );
        // The limit ends the test only for a tick that does wait.
        const bool free = returned.get_future().wait_for( std::chrono::seconds( 20 ) ) == std::future_status::ready;
        worker.unlock();
        tick.join();
        ASSERT_TRUE( free );
        ASSERT_FALSE( installed );
        ASSERT_TRUE( stands );
        ASSERT_TRUE( look == ( shown ? Source::Exact : Source::Base ) ); // the first level has both ends of the curve

        // The next tick takes the set, and the grades of the replaced one live on in it.
        const auto before = looks.set;
        ASSERT_TRUE( looks.install( []( FakeEntry &e ) { ++e.prepared; } ) );
        ASSERT_EQ( 40, static_cast<int>( looks.set->items.size() ) );
        for( const auto &item : looks.set->items ) ASSERT_EQ( shown && item.rank < 16 ? 0 : 1, item.entry->prepared );
        for( size_t i = 0; before && i < before->items.size(); ++i )
        {
            const auto now = looks.lookup( before->items[i].tuple );
            ASSERT_TRUE( now.source == Source::Exact && now.entry == before->items[i].entry );
        }
    }
}

namespace
{

// How MainWindow keeps its grades (dynamicOverrideCacheEntry, startDynamicLookSet, installDynamicLookSet, dropDynamicLooks), around the
// real builder and state. The worker runs only inside runPending(), and a build calls duringBuild: the GUI thread while the worker is slow.
struct Keeper
{
    FakeLooks looks{ false };
    std::vector<std::shared_ptr<FakeEntry>> paused; // oldest first
    std::function<void()> duringBuild = []() {};
    bool building = false;
    bool cancelledInBuild = false; // the job of the build in flight was dropped
    size_t most = 0;               // alive right after a grade was made, with no cancelled job in its build
    size_t mostCancelled = 0;      // the same with one

    size_t capacity( void ) const
    {
        if( !looks.hasJob ) return kMaxKeptEntries;
        return kMaxKeptEntries - ( looks.set ? std::min( looks.set->tupleTotal, kMaxSetEntries ) : kMaxSetEntries );
    }
    void trim( size_t keep )
    {
        while( paused.size() > keep )
        {
            looks.builder.retire( std::move( paused.front() ) );
            paused.erase( paused.begin() );
        }
    }
    void note( void )
    {
        size_t &m = cancelledInBuild ? mostCancelled : most;
        m = std::max( m, LivingGrade::alive() );
    }
    void pausedGrade( bool fixed )
    {
        trim( capacity() - 1 );
        looks.builder.makeRoom();
        paused.push_back( entryOf( {} ) );
        if( fixed ) looks.applyFixed( 1, {}, paused.back() );
        note();
    }
    void drop( void )
    {
        looks.dropSet();
        cancelledInBuild = building;
        trim( 0 );
    }
    void start( int grades )
    {
        auto snapshot = std::make_shared<FakeSnapshot>();
        snapshot->list = exposures( grades );
        snapshot->onBuild = [this]( const Tuple &t ) {
            building = true;
            cancelledInBuild = false;
            auto entry = entryOf( t );
            note();
            duringBuild();
            building = cancelledInBuild = false;
            return entry;
        };
        trim( kMaxKeptEntries - kMaxSetEntries );
        looks.start( identityOf( 1, grades ), snapshot, [this]() {
            if( looks.install( []( FakeEntry & ) {} ) ) trim( capacity() );
        } );
        cancelledInBuild = building;
    }
};

} // namespace

TEST(LookAssistDynamicSet, ASlowWorkerNeverLetsMoreGradesLiveThanTheBound)
{
    ASSERT_EQ( size_t( 0 ), LivingGrade::alive() );
    {
        // A pause and 600 new grades while the worker frees nothing: the cache is full at 252, and each further one frees one.
        Keeper k;
        for( int i = 0; i < 600; ++i ) k.pausedGrade( true );
        ASSERT_EQ( kMaxKeptEntries, k.most );
    }
    {
        // The worst case: a job is dropped in its last build, then 600 paused grades beside another fixed look, all while that build
        // runs. Nothing is refused, so the job's 248 and the kept 252 and the fixed look live together.
        Keeper k;
        int builds = 0;
        k.duringBuild = [&]() {
            if( ++builds != static_cast<int>( kMaxSetEntries ) ) return;
            k.drop();
            k.pausedGrade( true );
            for( int i = 0; i < 600; ++i ) k.pausedGrade( false );
            ASSERT_EQ( kMaxKeptEntries, k.paused.size() );
        };
        k.start( 300 );
        k.looks.builder.runPending();
        ASSERT_EQ( static_cast<int>( kMaxSetEntries ), builds );
        ASSERT_EQ( kMaxSetEntries + kMaxKeptEntries + 1, k.mostCancelled );
        ASSERT_TRUE( k.mostCancelled <= kMaxAliveEntries );
        ASSERT_EQ( kMaxKeptEntries + 1, LivingGrade::alive() ); // the build ended: the job's are gone
        ASSERT_TRUE( k.most <= 256 );
    }
    // Random orders of paused grades, dropped jobs, new jobs and worker rounds, before and inside the builds.
    uint32_t state = 4711;
    const auto random = [&state]( int below ) {
        state = state * 1664525u + 1013904223u;
        return static_cast<int>( ( state >> 8 ) % static_cast<uint32_t>( below ) );
    };
    size_t most = 0;
    size_t mostCancelled = 0;
    for( int run = 0; run < 200; ++run )
    {
        Keeper k;
        int startsLeft = 6;
        const auto step = [&]() {
            const int what = random( 40 );
            if( what == 0 ) k.drop();
            else if( what == 1 && startsLeft > 0 )
            {
                --startsLeft;
                k.start( 1 + random( 300 ) );
            }
            else if( what < 6 )
            {
                for( int i = random( 300 ); i > 0; --i ) k.pausedGrade( random( 2 ) != 0 );
            }
            else k.pausedGrade( random( 2 ) != 0 );
        };
        k.duringBuild = [&]() { for( int i = random( 60 ) == 0 ? random( 60 ) : 0; i > 0; --i ) step(); };
        for( int i = 0; i < 40; ++i )
        {
            step();
            if( random( 3 ) == 0 ) k.looks.builder.runPending();
        }
        most = std::max( most, k.most );
        mostCancelled = std::max( mostCancelled, k.mostCancelled );
    }
    std::printf( "[living-grades] most=%d with_a_cancelled_job=%d bound=%d\n", static_cast<int>( most ), static_cast<int>( mostCancelled ),
                 static_cast<int>( kMaxAliveEntries ) );
    ASSERT_TRUE( most <= 256 );
    ASSERT_TRUE( mostCancelled > 256 && mostCancelled <= kMaxAliveEntries );
    ASSERT_EQ( size_t( 0 ), LivingGrade::alive() );
}

TEST(LookAssistDynamicSet, OneMoreGradeIsBuiltOnlyWhileTheFloorStaysFreeAfterIt)
{
    const uint64_t grade = 25000000;
    ASSERT_TRUE( roomForAnotherGrade( 16 * kFreeMemoryFloor, grade, kFreeMemoryFloor ) );
    ASSERT_TRUE( roomForAnotherGrade( kFreeMemoryFloor + grade, grade, kFreeMemoryFloor ) ); // exactly the floor is left
    ASSERT_FALSE( roomForAnotherGrade( kFreeMemoryFloor + grade - 1, grade, kFreeMemoryFloor ) );
    ASSERT_FALSE( roomForAnotherGrade( kFreeMemoryFloor - 1, grade, kFreeMemoryFloor ) );
    ASSERT_FALSE( roomForAnotherGrade( 0, grade, kFreeMemoryFloor ) );
    ASSERT_FALSE( roomForAnotherGrade( kFreeMemoryFloor + grade, UINT64_MAX, kFreeMemoryFloor ) ); // no sum that wraps
    ASSERT_TRUE( roomForAnotherGrade( kFreeMemoryUnknown, grade, kFreeMemoryFloor ) );
}

TEST(LookAssistDynamicSet, ASetEndsBeforeTheFloorServesWhatItBuiltAndTheNextPlayTriesAgain)
{
    // The free amount falls by one grade a build, and `fit` grades fit: every number of them, for curves of one to four publications.
    const uint64_t bytes = 25000000;
    for( const int grades : { 1, 16, 17, 40, 121 } )
    {
        const std::vector<Tuple> curve = exposures( grades );
        const BuildOrder order = buildOrder( curve, kMaxSetEntries );
        const Identity id = identityOf( 1, grades );
        for( int fit = 0; fit <= grades; ++fit )
        {
            FakeLooks looks( false );
            uint64_t freeBytes = kFreeMemoryFloor + static_cast<uint64_t>( fit ) * bytes + bytes / 2;
            std::vector<Tuple> builds;
            const auto lookup = [&]() {
                looks.keepOnly( id );
                if( looks.hasJob ) return;
                auto snapshot = std::make_shared<FakeSnapshot>();
                snapshot->list = curve;
                snapshot->onBuild = [&]( const Tuple &t ) { builds.push_back( t ); freeBytes -= bytes; return entryOf( t ); };
                looks.start( id, snapshot, [&]() { ASSERT_TRUE( looks.install( []( FakeEntry &e ) { ++e.prepared; } ) ); },
                             [&]() { return roomForAnotherGrade( freeBytes, bytes, kFreeMemoryFloor ); } );
                looks.builder.runPending();
            };
            const auto servesTheFirst = [&]( int built ) {
                ASSERT_EQ( built, static_cast<int>( builds.size() ) );
                ASSERT_EQ( built, static_cast<int>( looks.set ? looks.set->items.size() : 0 ) );
                ASSERT_EQ( built, static_cast<int>( looks.builder.progress().built ) );
                ASSERT_EQ( 0, static_cast<int>( looks.builder.progress().failed ) );
                for( int i = 0; i < grades; ++i )
                {
                    const Tuple &t = curve[order.indices[static_cast<size_t>( i )]];
                    if( i < built ) ASSERT_TRUE( builds[static_cast<size_t>( i )] == t );
                    ASSERT_TRUE( looks.lookup( t ).source == ( i < built ? Source::Exact : built ? Source::Nearest : Source::Base ) );
                    if( i < built ) ASSERT_EQ( 1, looks.lookup( t ).entry->prepared );
                }
            };
            looks.beginPlay();
            for( int tick = 0; tick < 3; ++tick ) lookup(); // this Play does not try again
            ASSERT_EQ( 1, looks.sets );
            ASSERT_TRUE( freeBytes >= kFreeMemoryFloor );
            servesTheFirst( fit );

            // The next Play, with memory again: a set that ended early is built anew and whole, a complete one is kept.
            freeBytes = 16 * kFreeMemoryFloor;
            if( fit < grades ) builds.clear();
            looks.beginPlay();
            for( int tick = 0; tick < 3; ++tick ) lookup();
            ASSERT_EQ( fit < grades ? 1 : 0, looks.sets );
            servesTheFirst( grades );
        }
    }
}

namespace
{

// Sol's curve: 0:-400:6000:0;16:400:6000:0, 17 grades. The first publication has 16 of them, and frame 8 (exposure 0) is the one left.
Tuple lateGrade( int frame )
{
    return { -400 + 50 * frame, 6000, 0 };
}

// A clip of 17 frames under Play, as MainWindow asks (pollDynamicLookSet, then the lookup of the draw).
struct LatePlay
{
    FakeLooks looks;
    std::atomic<int> room{ 17 }; // how many more grades fit
    std::function<void()> onTuples = []() {}, onBuilt = []() {}, onAsk = []() {}, onAnswer = []() {}, onPost = []() {};
    int redrawsAsked = 0; // by the poll

    explicit LatePlay( bool ownThread ) : looks( ownThread ) {}
    std::vector<Tuple> curve( void ) const { return distinctTuples( 17, []( int f ) { return quantize( lateGrade( f ) ); }, neverCancelled ); }
    void tick( void )
    {
        looks.install( []( FakeEntry & ) {} );
        if( !looks.jobStands() ) ++redrawsAsked;
        const Identity id = identityOf( 1, 17 );
        looks.keepOnly( id );
        if( looks.hasJob ) return;
        auto snapshot = std::make_shared<FakeSnapshot>();
        snapshot->onTuples = [this]( const std::function<bool()> & ) { onTuples(); return curve(); };
        snapshot->onBuild = [this]( const Tuple &t ) { --room; auto e = entryOf( t ); onBuilt(); return e; };
        looks.start( id, snapshot, [this]() { onPost(); }, [this]() {
            onAsk();
            const bool answer = room > 0;
            onAnswer(); // the worker is held here, between the question and the record
            return answer;
        } );
    }
    bool everyFrameIsExact( void ) const
    {
        for( const Tuple &t : curve() ) if( looks.lookup( t ).source != Source::Exact ) return false;
        return true;
    }
};

} // namespace

TEST(LookAssistDynamicSet, ARefusalBelongsToThePlayInWhichTheWorkerAsked)
{
    // Play 1 builds `fit` of 17 grades and is refused the next one. Play 2 begins at each step of the worker around that question. Memory
    // is back when it begins, or (stillShort) only for Play 3. No Play starts more than one job, and the first one with memory is exact.
    enum Step { AfterTheBuildBefore, BeforeTheQuestion, WhileItIsAnswered, AfterTheRecord, Steps };
    int cases = 0;
    for( int fit = 0; fit < 17; ++fit )
    {
        for( int step = 0; step < Steps; ++step )
        {
            for( const bool stillShort : { false, true } )
            {
                int asked = 0;
                int built = 0;
                bool begun = false;
                LatePlay p( false );
                p.room = fit;
                const auto secondPlay = [&]() {
                    if( begun ) return;
                    begun = true;
                    if( !stillShort ) p.room = 1000;
                    p.looks.beginPlay();
                };
                p.onTuples = [&]() { if( step == AfterTheBuildBefore && fit == 0 ) secondPlay(); };
                p.onBuilt = [&]() { if( ++built == fit && step == AfterTheBuildBefore ) secondPlay(); };
                p.onAsk = [&]() { if( asked++ == fit && step == BeforeTheQuestion ) secondPlay(); };
                p.onAnswer = [&]() { if( asked == fit + 1 && step == WhileItIsAnswered ) secondPlay(); };
                p.looks.beginPlay();
                p.tick();
                ASSERT_EQ( 1, p.looks.sets );
                p.looks.builder.runPending();
                if( step == AfterTheRecord ) secondPlay();
                ASSERT_TRUE( begun );

                // Play 2. A refusal is its own only when the worker saw it begin before it turned to the question.
                p.redrawsAsked = 0;
                const auto play = [&]() { for( int i = 0; i < 6; ++i ) { p.tick(); p.looks.builder.runPending(); } };
                play();
                const bool wentOn = !stillShort && step <= BeforeTheQuestion; // the question of Play 1's job found the memory
                const int retries = wentOn || ( stillShort && step == AfterTheBuildBefore ) ? 0 : 1;
                ASSERT_EQ( retries, p.looks.sets );
                ASSERT_EQ( retries, p.redrawsAsked ); // the poll saw it at the same tick as the lookup
                if( !stillShort )
                {
                    ASSERT_TRUE( p.everyFrameIsExact() );
                    ASSERT_EQ( 0, p.looks.lookup( lateGrade( 8 ) ).tuple.exposure );
                }
                else ASSERT_FALSE( p.everyFrameIsExact() );

                // Play 3, with memory: a set that is whole stays, a refused one is built once more.
                p.room = 1000;
                p.redrawsAsked = 0;
                p.looks.beginPlay();
                play();
                ASSERT_EQ( stillShort ? 1 : 0, p.looks.sets );
                ASSERT_EQ( stillShort ? 1 : 0, p.redrawsAsked );
                ASSERT_TRUE( p.everyFrameIsExact() );
                ++cases;
            }
        }
    }
    std::printf( "[late-refusal] cases=%d\n", cases );
    ASSERT_EQ( 17 * 4 * 2, cases );
}

TEST(LookAssistDynamicSet, ALateRefusalOnTheWorkersOwnThreadIsTriedAgainInTheNextPlay)
{
    // Sol's order of events with the real thread: 16 grades out, the answer "no" given and not recorded, Stop, memory, Play 2, record.
    std::promise<void> answered;
    std::promise<void> goOn;
    std::atomic<bool> held{ false };
    LatePlay p( true );
    p.room = 16;
    p.onAnswer = [&]() {
        if( p.room > 0 || held.exchange( true ) ) return;
        answered.set_value();
        goOn.get_future().wait();
    };
    p.looks.beginPlay();
    p.tick();
    answered.get_future().wait();
    p.tick();
    ASSERT_EQ( -50, p.looks.lookup( lateGrade( 8 ) ).tuple.exposure );
    p.room = 1000;
    p.looks.beginPlay();
    p.tick();
    ASSERT_EQ( 0, p.looks.sets ); // nothing is refused yet, and the published set is on screen
    ASSERT_TRUE( p.looks.lookup( lateGrade( 8 ) ).source == Source::Nearest );
    goOn.set_value();
    // The limit ends the test only for a Play that stays short.
    const auto limit = std::chrono::steady_clock::now() + std::chrono::seconds( 20 );
    while( !p.everyFrameIsExact() && std::chrono::steady_clock::now() < limit )
    {
        p.tick();
        std::this_thread::yield();
    }
    const bool exact = p.everyFrameIsExact();
    const int sets = p.looks.sets;
    p.looks.builder.stopAndJoin();
    ASSERT_TRUE( exact );
    ASSERT_EQ( 1, sets );
}

TEST(LookAssistDynamicSet, AJobThatCannotRunIsNotKeptAndTheFiguresOutliveACancel)
{
    FakeLooks looks( false );
    auto snapshot = std::make_shared<FakeSnapshot>();
    snapshot->list = exposures( 2 );
    snapshot->onBuild = entryOf;
    looks.start( identityOf( 1, 120 ), snapshot, []() {} );
    looks.builder.runPending();
    looks.dropSet(); // Dynamic switched off, then Stop: the line still tells of the newest set
    ASSERT_EQ( 2, static_cast<int>( looks.builder.progress().tuples ) );
    ASSERT_EQ( 2, static_cast<int>( looks.builder.progress().built ) );
    snapshot->list = exposures( 3 );
    looks.start( identityOf( 2, 120 ), snapshot, []() {} );
    ASSERT_EQ( 0, static_cast<int>( looks.builder.progress().built ) );

    // A job without a snapshot has nothing to build from.
    looks.start( identityOf( 3, 120 ), nullptr, []() {} );
    ASSERT_FALSE( looks.hasJob );
    looks.builder.runPending();

    // A builder that is stopped, like a system that gives no thread, runs nothing: no job is recorded, so the next lookup tries again.
    looks.builder.stopAndJoin();
    looks.start( identityOf( 3, 120 ), snapshot, []() {} );
    ASSERT_FALSE( looks.hasJob );
    ASSERT_EQ( 2, looks.sets );
}

TEST(LookAssistDynamicSet, BuildingLastsUntilTheNewestJobEndsWhateverEndsIt)
{
    // What automated Play waits for (MainWindow::automatedLookState). An end that kept it true would use up the whole wait.
    const Identity id = identityOf( 1, 40 );
    const auto curveOf40 = []() {
        auto snapshot = std::make_shared<FakeSnapshot>();
        snapshot->list = exposures( 40 );
        snapshot->onBuild = entryOf;
        return snapshot;
    };

    // A whole set: true from the start to the last build and its call, then false, also while the last publication waits.
    {
        FakeLooks looks( false );
        ASSERT_FALSE( looks.builder.building() );
        int seen = 0;
        auto snapshot = curveOf40();
        snapshot->onTuples = [&]( const std::function<bool()> & ) { seen += looks.builder.building(); return exposures( 40 ); };
        snapshot->onBuild = [&]( const Tuple &t ) { seen += looks.builder.building(); return entryOf( t ); };
        looks.start( id, snapshot, [&]() { seen += looks.builder.building(); } );
        ASSERT_TRUE( looks.builder.building() );
        looks.builder.runPending();
        ASSERT_EQ( 1 + 40 + 3, seen );
        ASSERT_FALSE( looks.builder.building() );
        ASSERT_TRUE( looks.install( []( FakeEntry & ) {} ) ); // the first playing tick
        ASSERT_EQ( 40, static_cast<int>( looks.set->items.size() ) );
        // Freeing what was retired is not building.
        looks.builder.retire( entryOf( {} ) );
        ASSERT_FALSE( looks.builder.building() );
    }
    // No memory for the list, no room for the first or a later grade, and no grade that can be built.
    for( int end = 0; end < 4; ++end )
    {
        FakeLooks looks( false );
        int asked = 0;
        auto snapshot = curveOf40();
        if( end == 0 ) snapshot->onTuples = []( const std::function<bool()> & ) -> std::vector<Tuple> { throw std::bad_alloc(); };
        if( end == 3 ) snapshot->onBuild = []( const Tuple & ) { return std::shared_ptr<FakeEntry>(); };
        looks.start( id, snapshot, []() {}, [&]() { return end != 1 && ( end != 2 || ++asked <= 20 ); } );
        ASSERT_TRUE( looks.builder.building() );
        looks.builder.runPending();
        ASSERT_FALSE( looks.builder.building() );
    }
    // A cancel ends it at once, before the job runs and in the middle of a build. A new job in that build is building.
    for( const bool replaced : { false, true } )
    {
        FakeLooks looks( false );
        looks.start( id, curveOf40(), []() {} );
        looks.dropSet();
        ASSERT_FALSE( looks.builder.building() );
        int builds = 0;
        auto snapshot = curveOf40();
        snapshot->onBuild = [&]( const Tuple &t ) {
            ASSERT_TRUE( looks.builder.building() );
            if( ++builds == 5 )
            {
                looks.dropSet();
                ASSERT_FALSE( looks.builder.building() );
                if( replaced ) looks.start( identityOf( 2, 40 ), curveOf40(), []() {} );
                ASSERT_EQ( replaced, looks.builder.building() );
            }
            return entryOf( t );
        };
        looks.start( id, snapshot, []() {} );
        looks.builder.runPending();
        ASSERT_EQ( 5, builds );
        ASSERT_FALSE( looks.builder.building() );
    }
    // No snapshot, and a stopped builder.
    FakeLooks looks( false );
    looks.start( id, nullptr, []() {} );
    ASSERT_FALSE( looks.builder.building() );
    looks.start( id, curveOf40(), []() {} );
    looks.builder.stopAndJoin();
    ASSERT_FALSE( looks.builder.building() );
}

TEST(LookAssistDynamicSet, TimingSweepAutomatedPlayStartsWithTheWholeSetOrIsRefusedAtTheDeadline)
{
    // The loop of MainWindow::waitForAutomatedLookAssist on a fake clock, with the real builder and the real readiness rule: ask for a
    // refusal, else start when ready, else pump and ask again. Every grade takes buildMs. The end of the last build is swept across the
    // deadline and on both sides of it, for every number of publications, for a landing early and late in the budget, and for both polls.
    const int deadline = look_assist_lifecycle::automatedLookTimeoutMs;
    int points = 0, started = 0, refused = 0;
    for( const int grades : { 1, 16, 17, 40, 121, 248 } )
    {
        for( const int landing : { 0, 90000, 179000 } )
        {
            for( const int poll : { 25, 250 } ) // about one turn of the wait loop, and the Auto Play Next timer
            {
                std::vector<double> ends = { landing + 1.0, landing + 68.0 * grades };
                for( int off = -1000; off <= 1000; off += 50 ) ends.push_back( deadline + off );
                for( const double end : ends )
                {
                    if( end <= landing ) continue;
                    const double buildMs = ( end - landing ) / grades;
                    FakeLooks looks( false );
                    double now = landing;
                    double nextPoll = landing;
                    double startedAt = -1.0, refusedAt = -1.0;
                    const auto ask = [&]() {
                        const double at = nextPoll;
                        nextPoll += poll;
                        if( startedAt >= 0.0 || refusedAt >= 0.0 ) return;
                        look_assist_lifecycle::AutomatedLook look;
                        look.enabled = look.gradeLanded = look.needsCurve = look.curveApplied = true;
                        look.busy = looks.builder.building();
                        if( look.refusal( true, static_cast<qint64>( at ), false ) ) refusedAt = at;
                        else if( look.ready() ) startedAt = at;
                    };
                    auto snapshot = std::make_shared<FakeSnapshot>();
                    snapshot->list = exposures( grades );
                    int built = 0;
                    snapshot->onBuild = [&]( const Tuple &t ) {
                        now = landing + ++built * buildMs;
                        if( built == grades ) now = end;
                        while( nextPoll < now ) ask();
                        return entryOf( t );
                    };
                    looks.start( identityOf( 1, grades ), snapshot, []() {} ); // the calls of the publications come late
                    looks.builder.runPending();
                    ASSERT_EQ( grades, built );
                    while( startedAt < 0.0 && refusedAt < 0.0 ) ask();

                    const double firstPollAfter = landing + std::ceil( ( end - landing ) / poll ) * poll;
                    if( firstPollAfter < deadline )
                    {
                        ASSERT_NEAR( firstPollAfter, startedAt, 0.001 ); // no earlier than the last grade, and at the first poll after it
                        ASSERT_TRUE( looks.install( []( FakeEntry & ) {} ) );
                        for( const Tuple &t : exposures( grades ) ) ASSERT_TRUE( looks.lookup( t ).source == Source::Exact );
                        ++started;
                    }
                    else
                    {
                        ASSERT_TRUE( startedAt < 0.0 );
                        ASSERT_TRUE( refusedAt >= deadline && refusedAt < deadline + poll );
                        ++refused;
                    }
                    ++points;
                }
            }
        }
    }
    std::printf( "[automated-wait] points=%d started=%d refused=%d\n", points, started, refused );
    ASSERT_TRUE( started > 0 && refused > 0 );
}
