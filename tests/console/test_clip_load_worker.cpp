// GUI-CLIP-LOAD-IO-OFF-THREAD-1: a GUI clip load opens the clip (and reads the raw-levels key and sample frames) on a worker
// that owns the clip object alone until it publishes. These rows drive platform/qt/ClipLoadWorker.h through its opener /
// free / reader seams: no clip file is opened, so a stalled open is a latch the test holds.
#include "../common/minitest.h"

#include "../../platform/qt/ClipLoadWorker.h"
#include "../../platform/qt/ReceiptSettings.h"
#include "../../src/batch/RawLevelsValidator.h"

#include <QCoreApplication>
#include <QDateTime>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QProcess>
#include <QTemporaryDir>
#include <QThread>
#include <QTimer>

#include <cstdio>
#include <cstring>

#include <QDir>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <map>
#include <mutex>
#include <random>
#include <set>
#include <thread>
#include <vector>

namespace
{

constexpr int kW = 128;
constexpr int kH = 96;

// A gate the opener seam blocks on until the test opens it (a stalled native read stands in for it).
struct Latch
{
    std::mutex m;
    std::condition_variable cv;
    bool open = false;
    void wait()
    {
        std::unique_lock<std::mutex> lock( m );
        cv.wait( lock, [this]() { return open; } );
    }
    void release()
    {
        {
            std::lock_guard<std::mutex> lock( m );
            open = true;
        }
        cv.notify_all();
    }
};

// Opens the latch when the row ends, whatever the row returned through, so no worker stays blocked behind a failure.
struct LatchReleaser
{
    Latch &latch;
    ~LatchReleaser() { latch.release(); }
};

// Pumps the test thread's queued events until pred() holds or ms elapse (a late wake-up post would land here).
template <typename Pred>
bool pumpUntil( Pred pred, int ms );

// r4 (advisory A13): declared AFTER the loader (so destroyed before it and before every local the worker borrows): when the
// row ends, even through a failed assertion, it opens the latch and waits until every abandoned worker has finished (an
// abandoned worker leaves the count only after it freed its object), so no worker outlives the fixture it uses.
struct DrainAtEnd
{
    Latch &latch;
    clipload::ClipLoader &loader;
    ~DrainAtEnd()
    {
        latch.release();
        pumpUntil( [this]() { return loader.abandonedRunning() == 0; }, 10000 );
    }
};

// What the free seam saw: each object at most once, and the thread that freed it.
struct FreeLog
{
    std::mutex m;
    std::map<mlvObject_t *, int> frees;
    std::vector<std::thread::id> threads;
    void note( mlvObject_t *obj )
    {
        std::lock_guard<std::mutex> lock( m );
        ++frees[obj];
        threads.push_back( std::this_thread::get_id() );
    }
    int count( mlvObject_t *obj )
    {
        std::lock_guard<std::mutex> lock( m );
        const auto it = frees.find( obj );
        return it == frees.end() ? 0 : it->second;
    }
    int total()
    {
        std::lock_guard<std::mutex> lock( m );
        int n = 0;
        for( const auto &kv : frees ) n += kv.second;
        return n;
    }
};

// Pumps the test thread's queued events until pred() holds or ms elapse (a late wake-up post would land here).
template <typename Pred>
bool pumpUntil( Pred pred, int ms )
{
    QElapsedTimer t;
    t.start();
    while( !pred() && t.elapsed() < ms )
    {
        QCoreApplication::processEvents( QEventLoop::AllEvents, 5 );
        QThread::msleep( 1 );
    }
    return pred();
}

// r13 (hosted CI 3371b35b: W10 saw no open at all): a row that needs its worker STUCK INSIDE the opener cannot get it there
// with a short real deadline alone. A worker the host deschedules past the deadline before it reaches the opener gives the
// job up and enters nothing (the r3 start check), which is right, but then the row proves nothing. So the load is repeated,
// once that worker has left, with the deadline doubled from firstMs, until the opener was entered (entered() grew).
clipload::Result stallInsideOpener( clipload::ClipLoader &loader, const clipload::Job &j, const std::function<int()> &entered,
                                    int firstMs )
{
    const int before = entered();
    for( int ms = firstMs;; ms *= 2 )
    {
        const int stuckBefore = loader.abandonedRunning();
        const clipload::Result res = loader.load( j, ms );
        // an abandon can land just after the worker's last start check: that worker then enters the opener after the wait
        // returned (the one stated exception), so wait for it to either enter or leave before judging this attempt
        pumpUntil( [&]() { return entered() > before || loader.abandonedRunning() <= stuckBefore; }, 5000 );
        if( entered() > before ) return res;
        ASSERT_TRUE( ms < 6400 );   // no worker reached the opener in 6.4 s: fail instead of looping
    }
}

// A seeded clip object, as test_raw_levels_validator.cpp builds it: no file, no path, so clipKey reads nothing.
struct Clip
{
    mlvObject_t video{};
    llrawprocObject_t llrawproc{};
    Clip( int headerBlack, int headerWhite )
    {
        video.llrawproc = &llrawproc;
        video.RAWI.raw_info.bits_per_pixel = 14;
        video.RAWI.raw_info.black_level = headerBlack;
        video.RAWI.raw_info.white_level = headerWhite;
        video.RAWI.xRes = kW;
        video.RAWI.yRes = kH;
        video.original_black_level = headerBlack;
        video.original_white_level = headerWhite;
        video.IDNT.cameraModel = 0x80000285;
        video.MLVI.videoClass = 1 | MLV_VIDEO_CLASS_FLAG_LJ92;
        video.frames = 5;
        video.rawi_block_count = 2;
        video.rawi_first_black = 2047;
        video.rawi_first_white = 6000;
        video.rawi_last_black = headerBlack;
        video.rawi_last_white = headerWhite;
    }
};

// The field scene of test_raw_levels_validator.cpp (black 2048, a clipping patch at 6000 on frames 0, 2, 4).
std::vector<uint16_t> makeFrame( uint32_t frame )
{
    std::mt19937 rng( 1234u + frame * 7919u );
    std::normal_distribution<double> noise( 0.0, 6.0 );
    std::uniform_real_distribution<double> unit( 0.0, 1.0 );
    const bool clipHere = frame == 0 || frame == 2 || frame == 4;
    std::vector<uint16_t> px( static_cast<size_t>( kW ) * kH );
    for( size_t i = 0; i < px.size(); ++i )
    {
        double v;
        const double u = unit( rng );
        if( clipHere && u < 0.05 ) v = 6000 + static_cast<int>( rng() % 5 ) - 2;
        else if( u < 0.3 ) v = 2048 + unit( rng ) * 20.0 + noise( rng );
        else v = 2048 + unit( rng ) * 2500.0 + noise( rng );
        px[i] = static_cast<uint16_t>( std::max( 0.0, std::min<double>( 16383, std::lround( v ) ) ) );
    }
    return px;
}

struct CountingReader
{
    std::atomic<int> calls{ 0 };
    std::vector<uint32_t> frames;
    std::mutex m;
    rawlevels::FrameReader reader()
    {
        return [this]( uint32_t frame, uint16_t *buf ) -> bool
        {
            ++calls;
            {
                std::lock_guard<std::mutex> lock( m );
                frames.push_back( frame );
            }
            const std::vector<uint16_t> px = makeFrame( frame );
            std::copy( px.begin(), px.end(), buf );
            return true;
        };
    }
};

// The path is an opaque job id here: the opener seam never opens a file.
clipload::Job job( unsigned long long generation, const QString &path = QStringLiteral( "seam:A" ) )
{
    clipload::Job j;
    j.generation = generation;
    j.path = path;
    j.openMode = 0;
    return j;
}

ReceiptSettings queuedReceipt()
{
    ReceiptSettings r;
    r.setRawLevelsValidatorVersion( rawlevels::kForcePendingVersion );   // an Auto-fix queued: the open measures
    return r;
}

struct ResolvedFields
{
    int rawBlack, rawWhite, source, headerBlack, headerWhite, measuredBlack, measuredWhite, validatorVersion;
    int baselineBlack, baselineWhite;
    QString verdict, clipKey;
};

ResolvedFields fieldsOf( ReceiptSettings &r )   // ReceiptSettings' getters are not const
{
    ResolvedFields f;
    f.rawBlack = r.rawBlack();
    f.rawWhite = r.rawWhite();
    f.source = r.rawLevelsSource();
    f.headerBlack = r.rawLevelsHeaderBlack();
    f.headerWhite = r.rawLevelsHeaderWhite();
    f.measuredBlack = r.rawLevelsMeasuredBlack();
    f.measuredWhite = r.rawLevelsMeasuredWhite();
    f.validatorVersion = r.rawLevelsValidatorVersion();
    f.baselineBlack = r.lookAssistBaselineRawBlack();
    f.baselineWhite = r.lookAssistBaselineRawWhite();
    f.verdict = r.rawLevelsVerdict();
    f.clipKey = r.rawLevelsClipKey();
    return f;
}

bool sameFields( const ResolvedFields &a, const ResolvedFields &b )
{
    return a.rawBlack == b.rawBlack && a.rawWhite == b.rawWhite && a.source == b.source && a.headerBlack == b.headerBlack
        && a.headerWhite == b.headerWhite && a.measuredBlack == b.measuredBlack && a.measuredWhite == b.measuredWhite
        && a.validatorVersion == b.validatorVersion && a.baselineBlack == b.baselineBlack
        && a.baselineWhite == b.baselineWhite && a.verdict == b.verdict && a.clipKey == b.clipKey;
}

} // namespace

TEST(ClipLoadWorker, W1_StalledOpenReturnsWithinDeadline)
{
    Latch latch;
    LatchReleaser releaseAtEnd{ latch };
    FreeLog freed;
    Clip clip( 2048, 16200 );
    clipload::ClipLoader loader(
        [&]( const QString &, int, int *, char * ) -> mlvObject_t * { latch.wait(); return &clip.video; },
        [&]( mlvObject_t *obj ) { freed.note( obj ); } );
    DrainAtEnd drainAtEnd{ latch, loader };
    QElapsedTimer t;
    t.start();
    const clipload::Result res = loader.load( job( 1 ), 200 );
    const qint64 ms = t.elapsed();
    ASSERT_TRUE( res.outcome == clipload::Outcome::Stalled );
    ASSERT_TRUE( ms >= 150 && ms < 200 + 500 );
    ASSERT_TRUE( res.object == nullptr );          // no object pointer reaches the waiter
    ASSERT_TRUE( res.prefetch == nullptr );
    ASSERT_EQ( 1, loader.abandonedRunning() );
    latch.release();
    ASSERT_TRUE( pumpUntil( [&]() { return freed.total() == 1; }, 5000 ) );
    ASSERT_TRUE( pumpUntil( [&]() { return loader.abandonedRunning() == 0; }, 5000 ) );
}

TEST(ClipLoadWorker, W2_LateResultOfAbandonedJobIsFreedOnceOnWorker)
{
    Latch latch;
    LatchReleaser releaseAtEnd{ latch };
    FreeLog freed;
    Clip clip( 2048, 16200 );
    std::atomic<int> entered{ 0 };
    clipload::ClipLoader loader(
        [&]( const QString &, int, int *, char * ) -> mlvObject_t * { ++entered; latch.wait(); return &clip.video; },
        [&]( mlvObject_t *obj ) { freed.note( obj ); } );
    DrainAtEnd drainAtEnd{ latch, loader };
    const int wakeupsBefore = clipload::ClipLoader::deliveredWakeups();
    // r13: the late result this row frees needs a worker inside the opener, however the host schedules it
    const clipload::Result res = stallInsideOpener( loader, job( 1 ), [&]() { return entered.load(); }, 100 );
    ASSERT_TRUE( res.outcome == clipload::Outcome::Stalled );
    latch.release();
    ASSERT_TRUE( pumpUntil( [&]() { return freed.total() >= 1; }, 5000 ) );
    pumpUntil( []() { return false; }, 100 );       // any late post would be delivered by now
    ASSERT_EQ( 1, freed.count( &clip.video ) );
    ASSERT_EQ( 1, freed.total() );
    ASSERT_TRUE( freed.threads.at( 0 ) != std::this_thread::get_id() );
    ASSERT_EQ( wakeupsBefore, clipload::ClipLoader::deliveredWakeups() );   // no callback for an abandoned job
}

TEST(ClipLoadWorker, W3_StaleGenerationResultIsDropped)
{
    Latch slowA;
    LatchReleaser releaseAtEnd{ slowA };
    FreeLog freed;
    Clip clipA( 2048, 16200 );
    Clip clipB( 2048, 16200 );
    std::atomic<int> enteredA{ 0 };
    clipload::ClipLoader loader(
        [&]( const QString &path, int, int *, char * ) -> mlvObject_t *
        {
            if( path == QStringLiteral( "seam:A" ) ) { ++enteredA; slowA.wait(); return &clipA.video; }
            return &clipB.video;
        },
        [&]( mlvObject_t *obj ) { freed.note( obj ); } );
    DrainAtEnd drainAtEnd{ slowA, loader };
    clipload::Job a = job( 1 );
    clipload::Job b = job( 2 );
    b.path = QStringLiteral( "seam:B" );
    unsigned long long current = 1;
    // r13: A's worker is inside the opener (its late result is what this row drops), however the host schedules it; the
    // load is stalled, so its stillCurrent is never asked
    const clipload::Result ra = stallInsideOpener( loader, a, [&]() { return enteredA.load(); }, 100 );
    ASSERT_TRUE( ra.outcome == clipload::Outcome::Stalled );
    current = 2;
    const clipload::Result rb = loader.load( b, 2000, [&]() { return current == b.generation; } );
    ASSERT_TRUE( rb.outcome == clipload::Outcome::Adopted );
    ASSERT_TRUE( rb.object == &clipB.video );
    slowA.release();
    ASSERT_TRUE( pumpUntil( [&]() { return freed.count( &clipA.video ) >= 1; }, 5000 ) );
    pumpUntil( []() { return false; }, 50 );
    ASSERT_EQ( 1, freed.count( &clipA.video ) );
    ASSERT_EQ( 0, freed.count( &clipB.video ) );     // the adopted object belongs to the caller now

    // A result that publishes in time but whose generation went stale during the wait is freed once, never adopted.
    Clip clipC( 2048, 16200 );
    clipload::ClipLoader stale(
        [&]( const QString &, int, int *, char * ) -> mlvObject_t * { return &clipC.video; },
        [&]( mlvObject_t *obj ) { freed.note( obj ); } );
    const clipload::Result rc = stale.load( job( 3 ), 2000, []() { return false; } );
    ASSERT_TRUE( rc.outcome == clipload::Outcome::Superseded );
    ASSERT_TRUE( rc.object == nullptr );
    // r8 (adversary d6f72f9e A9): retired, so freed once on another thread (R8_A9 checks the thread and the count)
    ASSERT_TRUE( pumpUntil( [&]() { return freed.count( &clipC.video ) >= 1 && stale.abandonedRunning() == 0; }, 5000 ) );
    ASSERT_EQ( 1, freed.count( &clipC.video ) );
}

TEST(ClipLoadWorker, W4_PublishAtDeadlineIsAdoptedXorFreed)
{
    constexpr int kIterations = 200;
    constexpr int kDeadlineMs = 20;
    std::vector<Clip *> clips;
    for( int i = 0; i < kIterations; ++i ) clips.push_back( new Clip( 2048, 16200 ) );
    FreeLog freed;
    std::atomic<int> opened{ 0 };
    std::set<mlvObject_t *> adopted;
    int index = 0;
    clipload::ClipLoader loader(
        [&]( const QString &, int, int *, char * ) -> mlvObject_t *
        {
            const int i = opened.fetch_add( 1 );
            // the open ends from 4 ms before to 4 ms after the waiter's deadline
            std::this_thread::sleep_for( std::chrono::milliseconds( kDeadlineMs - 4 + ( i % 9 ) ) );
            return &clips[static_cast<size_t>( i )]->video;
        },
        [&]( mlvObject_t *obj ) { freed.note( obj ); } );
    loader.setMaxAbandonedRunning( kIterations );
    for( index = 0; index < kIterations; ++index )
    {
        // one id per iteration: an id whose abandoned open still runs is refused (W10)
        const clipload::Result res = loader.load( job( static_cast<unsigned long long>( index ),
                                                       QStringLiteral( "seam:W4-%1" ).arg( index ) ), kDeadlineMs );
        if( res.outcome == clipload::Outcome::Adopted ) adopted.insert( res.object );
        else ASSERT_TRUE( res.outcome == clipload::Outcome::Stalled && res.object == nullptr );
    }
    ASSERT_EQ( kIterations, opened.load() );
    ASSERT_TRUE( pumpUntil( [&]() { return static_cast<int>( adopted.size() ) + freed.total() == kIterations; }, 10000 ) );
    pumpUntil( []() { return false; }, 50 );
    for( Clip *c : clips )
    {
        const bool wasAdopted = adopted.count( &c->video ) == 1;
        const int frees = freed.count( &c->video );
        ASSERT_TRUE( wasAdopted ? frees == 0 : frees == 1 );   // adopted xor freed, never both, never neither
    }
    ASSERT_EQ( 0, loader.abandonedRunning() );
    for( Clip *c : clips ) delete c;
}

TEST(ClipLoadWorker, W5_ReplayResolveEqualsSyncAndReadsNothingLive)
{
    const rawlevels::Policy policy = rawlevels::importPolicy( true );

    // today: the synchronous resolve on the GUI thread
    Clip syncClip( 2174, 16200 );
    CountingReader syncReader;
    ReceiptSettings viaSync = queuedReceipt();
    const rawlevels::Resolution sync =
        rawlevels::resolveReceiptRawLevels( &viaSync, &syncClip.video, policy, syncReader.reader() );
    ASSERT_TRUE( sync.measured );

    // the worker opens the clip and prefetches against its private object
    Clip clip( 2174, 16200 );
    CountingReader workerReader;
    FreeLog freed;
    clipload::ClipLoader loader(
        [&]( const QString &, int, int *, char * ) -> mlvObject_t * { return &clip.video; },
        [&]( mlvObject_t *obj ) { freed.note( obj ); },
        [&]( mlvObject_t * ) { return workerReader.reader(); } );
    clipload::Job j = job( 1 );
    j.hasReceipt = true;
    j.receipt = queuedReceipt();
    j.policy = policy;
    const clipload::Result res = loader.load( j, 5000 );
    ASSERT_TRUE( res.outcome == clipload::Outcome::Adopted );
    ASSERT_TRUE( res.prefetch != nullptr );
    ASSERT_TRUE( workerReader.calls.load() > 0 );

    // the GUI resolves the real receipt from the replayed frames and keys: no live read, no clipKey
    CountingReader liveReader;
    ReceiptSettings viaReplay = queuedReceipt();
    clipload::Replay replay( res.prefetch, liveReader.reader(), [&]() { return rawlevels::clipKey( &clip.video ); } );
    rawlevels::resetClipKeyCountForTesting();
    const rawlevels::Resolution gui = rawlevels::resolveReceiptRawLevels( &viaReplay, &clip.video, policy, replay.reader(),
                                                                          rawlevels::Clock(), replay.keyProvider() );
    ASSERT_EQ( 0, liveReader.calls.load() );
    ASSERT_EQ( 0, rawlevels::clipKeyCountForTesting() );
    ASSERT_FALSE( replay.missed() );
    ASSERT_TRUE( gui.measured == sync.measured );
    ASSERT_TRUE( gui.verdictText == sync.verdictText );
    ASSERT_TRUE( sameFields( fieldsOf( viaSync ), fieldsOf( viaReplay ) ) );
    ASSERT_EQ( rawlevels::kValidatorVersion, viaReplay.rawLevelsValidatorVersion() );
    ASSERT_EQ( 0, freed.total() );
}

TEST(ClipLoadWorker, W6_ReplayMissFallsThroughToLiveReader)
{
    const rawlevels::Policy policy = rawlevels::importPolicy( true );
    Clip syncClip( 2174, 16200 );
    CountingReader syncReader;
    ReceiptSettings viaSync = queuedReceipt();
    rawlevels::resolveReceiptRawLevels( &viaSync, &syncClip.video, policy, syncReader.reader() );

    // the receipt the worker saw needed no measurement (validation off), so it prefetched no frame
    Clip clip( 2174, 16200 );
    CountingReader workerReader;
    clipload::ClipLoader loader(
        [&]( const QString &, int, int *, char * ) -> mlvObject_t * { return &clip.video; },
        []( mlvObject_t * ) {},
        [&]( mlvObject_t * ) { return workerReader.reader(); } );
    clipload::Job j = job( 1 );
    j.hasReceipt = true;
    j.receipt = ReceiptSettings();
    j.policy = rawlevels::importPolicy( false );
    const clipload::Result res = loader.load( j, 5000 );
    ASSERT_TRUE( res.outcome == clipload::Outcome::Adopted );
    ASSERT_EQ( 0, workerReader.calls.load() );

    // the receipt changed before the GUI resolved it: an Auto-fix is queued now
    CountingReader liveReader;
    ReceiptSettings viaReplay = queuedReceipt();
    clipload::Replay replay( res.prefetch, liveReader.reader(), [&]() { return rawlevels::clipKey( &clip.video ); } );
    rawlevels::resetClipKeyCountForTesting();
    rawlevels::resolveReceiptRawLevels( &viaReplay, &clip.video, policy, replay.reader(), rawlevels::Clock(),
                                        replay.keyProvider() );
    ASSERT_TRUE( replay.missed() );
    ASSERT_TRUE( liveReader.frames == syncReader.frames );   // the live reads are exactly the sampled frames
    ASSERT_TRUE( rawlevels::clipKeyCountForTesting() >= 1 ); // keyAfter is computed live after a miss
    ASSERT_TRUE( sameFields( fieldsOf( viaSync ), fieldsOf( viaReplay ) ) );
}

TEST(ClipLoadWorker, W7_ReentrantLoadIsRefusedAsInFlight)
{
    Latch latch;
    LatchReleaser releaseAtEnd{ latch };
    Clip clip( 2048, 16200 );
    std::atomic<int> opens{ 0 };
    clipload::ClipLoader loader(
        [&]( const QString &, int, int *, char * ) -> mlvObject_t * { ++opens; latch.wait(); return &clip.video; },
        []( mlvObject_t * ) {} );
    DrainAtEnd drainAtEnd{ latch, loader };
    clipload::Result nested;
    bool nestedRan = false;
    // r18 (D3): the wait dispatches no event, so the one code that runs on this thread inside it is the caller's own onSlow
    // (and stillCurrent); a load asked from there is refused as in flight
    const clipload::Result outer = loader.load( job( 1 ), 3000, std::function<bool()>(),
                                                [&]() { nested = loader.load( job( 2 ), 1000 ); nestedRan = true; latch.release(); }, 20 );
    ASSERT_TRUE( nestedRan );
    ASSERT_TRUE( nested.outcome == clipload::Outcome::InFlight );
    ASSERT_TRUE( outer.outcome == clipload::Outcome::Adopted );
    ASSERT_EQ( 1, opens.load() );
}

TEST(ClipLoadWorker, W8_PastTheAbandonedCapANewLoadIsStalledWithoutStarting)
{
    Latch latch;
    LatchReleaser releaseAtEnd{ latch };
    Clip clip( 2048, 16200 );
    std::atomic<int> opens{ 0 };
    FreeLog freed;
    clipload::ClipLoader loader(
        [&]( const QString &, int, int *, char * ) -> mlvObject_t * { ++opens; latch.wait(); return &clip.video; },
        [&]( mlvObject_t *obj ) { freed.note( obj ); } );
    DrainAtEnd drainAtEnd{ latch, loader };
    for( int i = 0; i < clipload::kMaxAbandonedRunning; ++i )
        ASSERT_TRUE( stallInsideOpener( loader, job( static_cast<unsigned long long>( i ), QStringLiteral( "seam:W8-%1" ).arg( i ) ),
                                        [&]() { return opens.load(); }, 30 ).outcome
                     == clipload::Outcome::Stalled );   // r13: each worker is inside the opener, however the host schedules it
    ASSERT_EQ( clipload::kMaxAbandonedRunning, opens.load() );
    QElapsedTimer t;
    t.start();
    ASSERT_TRUE( loader.load( job( 99, QStringLiteral( "seam:W8-new" ) ), 5000 ).outcome == clipload::Outcome::Stalled );
    ASSERT_TRUE( t.elapsed() < 1000 );
    ASSERT_EQ( clipload::kMaxAbandonedRunning, opens.load() );   // no fifth worker started
    latch.release();
    ASSERT_TRUE( pumpUntil( [&]() { return loader.abandonedRunning() == 0; }, 5000 ) );
    ASSERT_EQ( clipload::kMaxAbandonedRunning, freed.total() );
}

// An abandoned open of a file may still be inside the loader (in MAPP mode it writes the clip's index): a new load of the
// SAME path is refused as stalled without starting a second opener, until the abandoned worker has finished and freed its
// object. Another path opens meanwhile. (Paths compare case-insensitively on Windows.)
// r13 (hosted CI 3371b35b, Windows Product Oracles part 1/8: opensOfA was 0): firstKeyDelayMs holds the worker's first
// canonical sidecar query that long in real time, standing in for a host that deschedules the worker past the first load's
// 50 ms deadline before it reaches the opener.
static void runW10SameFileRefusal( int firstKeyDelayMs )
{
    Latch latch;
    LatchReleaser releaseAtEnd{ latch };
    Clip stuck( 2048, 16200 );
    Clip other( 2048, 16200 );
    std::atomic<int> opensOfA{ 0 };
    FreeLog freed;
    clipload::ClipLoader loader(
        [&]( const QString &path, int, int *, char * ) -> mlvObject_t *
        {
            if( path == QStringLiteral( "seam:B" ) ) return &other.video;
            if( opensOfA.fetch_add( 1 ) == 0 ) latch.wait();
            return &stuck.video;
        },
        [&]( mlvObject_t *obj ) { freed.note( obj ); } );
    DrainAtEnd drainAtEnd{ latch, loader };
    std::atomic<bool> delayNextKey{ firstKeyDelayMs > 0 };
    loader.setSidecarKey( [&delayNextKey, firstKeyDelayMs]( const QString &path )
    {
        if( delayNextKey.exchange( false ) ) std::this_thread::sleep_for( std::chrono::milliseconds( firstKeyDelayMs ) );
        return clipload::canonicalSidecarKey( path );
    } );
    ASSERT_TRUE( stallInsideOpener( loader, job( 1 ), [&]() { return opensOfA.load(); }, 50 ).outcome
                 == clipload::Outcome::Stalled );
    ASSERT_TRUE( loader.load( job( 3 ), 5000 ).outcome == clipload::Outcome::Stalled );
#ifdef Q_OS_WIN
    ASSERT_TRUE( loader.load( job( 2, QStringLiteral( "SEAM:a" ) ), 5000 ).outcome == clipload::Outcome::Stalled );
#endif
    ASSERT_EQ( 1, opensOfA.load() );   // no second opener of the stuck path
    const clipload::Result b = loader.load( job( 4, QStringLiteral( "seam:B" ) ), 5000 );
    ASSERT_TRUE( b.outcome == clipload::Outcome::Adopted && b.object == &other.video );
    latch.release();
    ASSERT_TRUE( pumpUntil( [&]() { return loader.abandonedRunning() == 0; }, 5000 ) );
    ASSERT_EQ( 1, freed.count( &stuck.video ) );
    const clipload::Result again = loader.load( job( 5 ), 5000 );
    ASSERT_TRUE( again.outcome == clipload::Outcome::Adopted && again.object == &stuck.video );
}

TEST(ClipLoadWorker, W10_SameFileIsRefusedWhileItsAbandonedOpenRuns)
{
    runW10SameFileRefusal( 0 );
}

// r13: the same row on a host that keeps the first worker from the opener past the first deadline (120 ms > 50 ms). That
// worker rightly gives up and enters nothing; the row must still get a worker stuck inside the opener before it proves
// the refusal, instead of reading opensOfA = 0.
TEST(ClipLoadWorker, R13_W10_AWorkerLateToTheOpenerStillProvesTheRefusal)
{
    runW10SameFileRefusal( 120 );
}

// r1 (adversary 0debdc36 A3): the deadline latches: the job is abandoned AT the deadline, and a worker that publishes later
// loses and frees its own object. r18 (D3): a timer due during the wait (it would open a modal that outlives the deadline
// and the late publish) is no longer run inside the wait at all (the control of R18_D3_ATimerDueDuringTheWaitIsNotRunInsideLoad):
// the waiter reports Stalled at its deadline, before the timer ran, and the late object is freed once, off the waiter.
TEST(ClipLoadWorker, W11_DeadlineLatchesUnderANestedModalLoop)
{
    Clip clip( 2048, 16200 );
    FreeLog freed;
    clipload::ClipLoader loader(
        [&]( const QString &, int, int *, char * ) -> mlvObject_t *
        {
            std::this_thread::sleep_for( std::chrono::milliseconds( 400 ) );   // publishes after the 200 ms deadline
            return &clip.video;
        },
        [&]( mlvObject_t *obj ) { freed.note( obj ); } );
    auto modalRan = std::make_shared<std::atomic<int>>( 0 );
    QTimer::singleShot( 20, [modalRan]()
    {
        modalRan->fetch_add( 1 );
        QEventLoop modal;   // stands in for a dialog's exec(): it outlives the deadline and the late publish
        QTimer::singleShot( 700, &modal, &QEventLoop::quit );
        modal.exec();
    } );
    const clipload::Result res = loader.load( job( 1 ), 200 );
    ASSERT_EQ( 0, modalRan->load() );   // r18 (D3): not run inside the wait
    ASSERT_TRUE( res.outcome == clipload::Outcome::Stalled );
    ASSERT_TRUE( res.stallReason == clipload::StallReason::Deadline );
    ASSERT_TRUE( res.object == nullptr );
    ASSERT_TRUE( pumpUntil( [&]() { return freed.total() == 1 && modalRan->load() == 1; }, 5000 ) );
    ASSERT_EQ( 1, freed.count( &clip.video ) );
    ASSERT_TRUE( freed.threads.at( 0 ) != std::this_thread::get_id() );
}

// r1 (adversary 0debdc36 A6): another spelling of a file whose abandoned open still runs is refused too.
TEST(ClipLoadWorker, W12_DotSegmentSpellingOfAStuckFileIsRefused)
{
    Latch latch;
    LatchReleaser releaseAtEnd{ latch };
    Clip clip( 2048, 16200 );
    std::atomic<int> opens{ 0 };
    clipload::ClipLoader loader(
        [&]( const QString &, int, int *, char * ) -> mlvObject_t * { ++opens; latch.wait(); return &clip.video; },
        []( mlvObject_t * ) {} );
    DrainAtEnd drainAtEnd{ latch, loader };
    ASSERT_TRUE( stallInsideOpener( loader, job( 1, QStringLiteral( "seam:dir/A" ) ), [&]() { return opens.load(); }, 50 ).outcome
                 == clipload::Outcome::Stalled );   // r13
    ASSERT_TRUE( loader.load( job( 2, QStringLiteral( "seam:dir/./A" ) ), 5000 ).outcome == clipload::Outcome::Stalled );
    ASSERT_TRUE( loader.load( job( 3, QStringLiteral( "seam:dir/x/../A" ) ), 5000 ).outcome == clipload::Outcome::Stalled );
#ifdef Q_OS_WIN
    ASSERT_TRUE( loader.load( job( 4, QStringLiteral( "seam:dir\\A" ) ), 5000 ).outcome == clipload::Outcome::Stalled );
#endif
    ASSERT_EQ( 1, opens.load() );
    latch.release();
    ASSERT_TRUE( pumpUntil( [&]() { return loader.abandonedRunning() == 0; }, 5000 ) );
}

// r1 (adversary 0debdc36 A7): the last sampled read ends past the 2000 ms budget. Today's synchronous resolve abstains
// for the budget and keeps the queued Auto-fix; the replay charges each frame what its worker read cost, so it does too.
TEST(ClipLoadWorker, W14_ReplayChargesTheWorkerReadTimeAgainstTheBudget)
{
    const rawlevels::Policy policy = rawlevels::importPolicy( true );
    const auto slowLastRead = []( std::atomic<int> *calls ) -> rawlevels::FrameReader
    {
        return [calls]( uint32_t frame, uint16_t *buf ) -> bool
        {
            if( ++*calls == 5 ) std::this_thread::sleep_for( std::chrono::milliseconds( 2100 ) );
            const std::vector<uint16_t> px = makeFrame( frame );
            std::copy( px.begin(), px.end(), buf );
            return true;
        };
    };
    Clip syncClip( 2174, 16200 );
    std::atomic<int> syncCalls{ 0 };
    ReceiptSettings viaSync = queuedReceipt();
    rawlevels::resolveReceiptRawLevels( &viaSync, &syncClip.video, policy, slowLastRead( &syncCalls ) );

    Clip clip( 2174, 16200 );
    std::atomic<int> workerCalls{ 0 };
    clipload::ClipLoader loader(
        [&]( const QString &, int, int *, char * ) -> mlvObject_t * { return &clip.video; },
        []( mlvObject_t * ) {},
        [&]( mlvObject_t * ) { return slowLastRead( &workerCalls ); } );
    clipload::Job j = job( 1 );
    j.hasReceipt = true;
    j.receipt = queuedReceipt();
    j.policy = policy;
    const clipload::Result res = loader.load( j, 10000 );
    ASSERT_TRUE( res.outcome == clipload::Outcome::Adopted && res.prefetch != nullptr );

    CountingReader liveReader;
    ReceiptSettings viaReplay = queuedReceipt();
    clipload::Replay replay( res.prefetch, liveReader.reader(), [&]() { return rawlevels::clipKey( &clip.video ); } );
    rawlevels::resolveReceiptRawLevels( &viaReplay, &clip.video, policy, replay.reader(), replay.clock(), replay.keyProvider() );
    std::printf( "[clip-load] W14 sync version=%d verdict=%s replay version=%d verdict=%s\n", viaSync.rawLevelsValidatorVersion(),
                 qPrintable( viaSync.rawLevelsVerdict() ), viaReplay.rawLevelsValidatorVersion(), qPrintable( viaReplay.rawLevelsVerdict() ) );
    ASSERT_TRUE( viaSync.rawLevelsValidatorVersion() != rawlevels::kValidatorVersion );   // the control did overrun
    ASSERT_TRUE( sameFields( fieldsOf( viaSync ), fieldsOf( viaReplay ) ) );
}

// r1 (adversary 0debdc36 A8): the recording carries the clip files' size / mtime; a change after it is detectable before
// the replay (MainWindow then resolves live).
TEST(ClipLoadWorker, W15_StatFingerprintSeesAFileChangedAfterTheRecording)
{
    QTemporaryDir dir;
    ASSERT_TRUE( dir.isValid() );
    const QString path = dir.filePath( QStringLiteral( "seam-payload.bin" ) );
    {
        QFile f( path );
        ASSERT_TRUE( f.open( QIODevice::WriteOnly ) );
        f.write( QByteArray( 64, 'a' ) );
    }
    QByteArray pathBytes = path.toLocal8Bit();
    Clip clip( 2048, 16200 );
    clip.video.path = pathBytes.data();
    clip.video.filenum = 1;
    const QString before = clipload::statFingerprint( &clip.video );
    ASSERT_FALSE( before.isEmpty() );
    ASSERT_TRUE( before == clipload::statFingerprint( &clip.video ) );
    {
        QFile f( path );
        ASSERT_TRUE( f.open( QIODevice::ReadWrite ) );
        ASSERT_TRUE( f.setFileTime( QDateTime::currentDateTimeUtc().addSecs( 60 ), QFileDevice::FileModificationTime ) );
    }
    ASSERT_TRUE( before != clipload::statFingerprint( &clip.video ) );
    clip.video.path = nullptr;
}

namespace
{

// r4: the load's monotonic clock under the test's control (ClipLoader::setClock / prefetchRawLevels' clock).
struct FakeClock
{
    std::atomic<qint64> now{ 0 };
    clipload::MonoClock fn()
    {
        return [this]() { return now.load( std::memory_order_acquire ); };
    }
};

rawlevels::FrameReader advancingReader( FakeClock &clock, qint64 perRead, std::atomic<int> *calls )
{
    return [&clock, perRead, calls]( uint32_t frame, uint16_t *buf ) -> bool
    {
        if( calls ) ++*calls;
        clock.now.fetch_add( perRead, std::memory_order_acq_rel );
        const std::vector<uint16_t> px = makeFrame( frame );
        std::copy( px.begin(), px.end(), buf );
        return true;
    };
}

} // namespace

// r4 (adversary 7b5bdc50 A2, TIMING-BOUND SWEEP): a result is adopted only when the worker had it ready BEFORE the deadline,
// whenever the GUI runs its timer or the wake-up. Fake clock: the open returns at `finish` (0-400 ms in 10 ms steps), each
// sampled read adds `extra` (0 / 5 / 50 ms), deadline 200 ms. Oracle: adopted iff finish + extra * (reads of a complete
// resolve) < 200; every other point is Stalled (deadline) and its object is freed exactly once, on the worker.
// r13 (hosted CI 3371b35b, Windows Product Oracles part 1/8: one adopted point was not adopted): the oracle judges the
// worker on the fake clock, but the waiter's deadline timer also runs in real time (min(deadline - clock, deadlineMs)), so
// a worker the host keeps from publishing for 200 real ms is abandoned by that timer, whatever the fake clock says.
// realDelayMs( extra, finish, attempt ) holds the opener that long in real time, standing in for that host.
struct R4A2SweepCounts
{
    int points = 0;
    int adoptedPoints = 0;
    int mismatches = 0;
    int retried = 0;    // attempts whose real wait reached the deadline before the worker published
    int hostSlow = 0;   // points where every attempt did
    int fullReads = 0;
};

using SweepRealDelayFn = std::function<int( qint64 extra, qint64 finish, int attempt )>;

static R4A2SweepCounts runR4A2Sweep( const SweepRealDelayFn &realDelayMs )
{
    constexpr qint64 kDeadline = 200;
    const rawlevels::Policy policy = rawlevels::importPolicy( true );
    R4A2SweepCounts c;
    {
        Clip control( 2174, 16200 );
        CountingReader reader;
        ReceiptSettings r = queuedReceipt();
        rawlevels::resolveReceiptRawLevels( &r, &control.video, policy, reader.reader() );
        c.fullReads = reader.calls.load();
    }
    ASSERT_TRUE( c.fullReads > 0 );
    for( const qint64 extra : { qint64( 0 ), qint64( 5 ), qint64( 50 ) } )
    {
        for( qint64 finish = 0; finish <= 400; finish += 10 )
        {
            const bool readyBefore = finish + extra * c.fullReads < kDeadline;
            ++c.points;
            if( readyBefore ) ++c.adoptedPoints;
            // One attempt at this point: true when it matched the oracle. *realTimerWon: an adopted point whose real wait
            // reached the deadline first and ended exactly as a real deadline must (Stalled, Deadline, nothing handed over).
            const auto attemptPoint = [&]( int attempt, bool *realTimerWon ) -> bool
            {
                *realTimerWon = false;
                FakeClock clock;
                FreeLog freed;
                Clip clip( 2174, 16200 );
                std::atomic<int> reads{ 0 };
                const int delayMs = realDelayMs ? realDelayMs( extra, finish, attempt ) : 0;
                clipload::ClipLoader loader(
                    [&clock, &clip, finish, delayMs]( const QString &, int, int *, char * ) -> mlvObject_t *
                    {
                        if( delayMs > 0 ) std::this_thread::sleep_for( std::chrono::milliseconds( delayMs ) );
                        clock.now.store( finish, std::memory_order_release );
                        return &clip.video;
                    },
                    [&freed]( mlvObject_t *obj ) { freed.note( obj ); },
                    [&clock, extra, &reads]( mlvObject_t * ) { return advancingReader( clock, extra, &reads ); } );
                loader.setClock( clock.fn() );
                clipload::Job j = job( 1, QStringLiteral( "seam:sweep-%1-%2-%3" ).arg( extra ).arg( finish ).arg( attempt ) );
                j.hasReceipt = true;
                j.receipt = queuedReceipt();
                j.policy = policy;
                const clipload::Result res = loader.load( j, static_cast<int>( kDeadline ) );
                bool ok = true;
                if( readyBefore )
                {
                    ok = res.outcome == clipload::Outcome::Adopted && res.object == &clip.video && res.prefetch;
                    // r16: the real timer may fire up to 1 ms before QElapsedTimer's truncated count reaches the deadline
                    // (measured on Virtual-Ten: Stalled, Deadline, nothing handed over, elapsed=199), so one ms of slack
                    if( !ok )
                        *realTimerWon = res.outcome == clipload::Outcome::Stalled && res.stallReason == clipload::StallReason::Deadline
                                        && res.object == nullptr && res.prefetch == nullptr && res.elapsedMs >= kDeadline - 1;
                    if( !ok && !*realTimerWon )
                        std::printf( "[clip-load] R4 sweep adopted-point mismatch finish=%lld extra=%lld attempt=%d delay=%d "
                                     "outcome=%s stall=%s elapsed=%lld object=%d prefetch=%d\n",
                                     static_cast<long long>( finish ), static_cast<long long>( extra ), attempt, delayMs,
                                     clipload::outcomeName( res.outcome ), clipload::stallReasonName( res.stallReason ),
                                     static_cast<long long>( res.elapsedMs ), res.object ? 1 : 0, res.prefetch ? 1 : 0 );
                }
                else
                {
                    if( !( res.outcome == clipload::Outcome::Stalled && res.object == nullptr
                           && res.stallReason == clipload::StallReason::Deadline ) )
                    {
                        ok = false;
                        std::printf( "[clip-load] R4 sweep mismatch finish=%lld extra=%lld outcome=%s\n",
                                     static_cast<long long>( finish ), static_cast<long long>( extra ), clipload::outcomeName( res.outcome ) );
                    }
                    // the late object is freed once, by the worker; nothing reaches the waiter
                    if( !pumpUntil( [&]() { return freed.total() == 1; }, 5000 ) ) ok = false;
                }
                ASSERT_TRUE( pumpUntil( [&]() { return loader.abandonedRunning() == 0; }, 5000 ) );
                if( res.outcome == clipload::Outcome::Adopted ) ASSERT_EQ( 0, freed.total() );
                ASSERT_TRUE( freed.total() <= 1 );   // never freed twice, whoever freed it
                // no read starts at or after the deadline (A3 class): at most the one read that crossed it
                if( !readyBefore && finish >= kDeadline ) ASSERT_EQ( 0, reads.load() );
                return ok;
            };
            // r13: an attempt the real timer won says nothing about the fake-clock oracle, so the point is judged again
            // (a fresh loader and job); only a result that contradicts the oracle on its own terms is a mismatch
            constexpr int kAttempts = 3;
            bool ok = false;
            bool realTimerWon = false;
            for( int attempt = 0; attempt < kAttempts; ++attempt )
            {
                ok = attemptPoint( attempt, &realTimerWon );
                if( ok || !realTimerWon ) break;
                ++c.retried;
            }
            if( !ok && realTimerWon )
            {
                ++c.hostSlow;
                std::printf( "[clip-load] R4 sweep host-slow finish=%lld extra=%lld (the real timer won %d attempts)\n",
                             static_cast<long long>( finish ), static_cast<long long>( extra ), kAttempts );
            }
            else if( !ok ) ++c.mismatches;
        }
    }
    std::printf( "[clip-load] R4 sweep points=%d adopted=%d mismatches=%d retried=%d hostSlow=%d fullReads=%d\n", c.points,
                 c.adoptedPoints, c.mismatches, c.retried, c.hostSlow, c.fullReads );
    return c;
}

TEST(ClipLoadWorker, R4_A2_TimingSweepAdoptsOnlyAResultReadyBeforeTheDeadline)
{
    const R4A2SweepCounts c = runR4A2Sweep( SweepRealDelayFn() );
    ASSERT_EQ( 123, c.points );
    ASSERT_TRUE( c.adoptedPoints > 0 && c.adoptedPoints < c.points );
    ASSERT_EQ( 0, c.mismatches );
    ASSERT_TRUE( c.hostSlow < c.adoptedPoints );   // r13: the sweep saw real adoptions, it did not only excuse them
}

// r13: the same sweep with two points whose worker the host holds 250 real ms (> the 200 ms real timer): one only on its
// first attempt, one on every attempt. Neither is a product mismatch: the first is judged again once the host lets the
// worker run (it is adopted), the second is a wait whose real deadline correctly won (Stalled, Deadline, nothing adopted).
TEST(ClipLoadWorker, R13_R4_A2_AWorkerHeldPastTheRealTimerIsNotAMismatch)
{
    const R4A2SweepCounts c = runR4A2Sweep( []( qint64 extra, qint64 finish, int attempt ) -> int
    {
        if( extra == 0 && finish == 100 && attempt == 0 ) return 250;
        if( extra == 5 && finish == 50 ) return 250;
        return 0;
    } );
    ASSERT_EQ( 123, c.points );
    ASSERT_EQ( 0, c.mismatches );
    ASSERT_TRUE( c.hostSlow >= 1 );
    ASSERT_TRUE( c.retried >= 4 );   // one for the first point, every attempt of the second
}

// r4 (adversary 7b5bdc50 A3): an abandoned job starts no further prefetch I/O. The first sampled read crosses the deadline:
// no second read starts and no second clip key (keyAfter) is computed. And a worker descheduled past the deadline before it
// reaches the loader never enters it (in MAPP mode a refused open writes no index).
TEST(ClipLoadWorker, R4_A3_NoReadKeyOrLoaderStartsAfterTheDeadline)
{
    const rawlevels::Policy policy = rawlevels::importPolicy( true );
    {
        FakeClock clock;
        FreeLog freed;
        Clip clip( 2174, 16200 );
        std::atomic<int> reads{ 0 };
        clipload::ClipLoader loader(
            [&clip]( const QString &, int, int *, char * ) -> mlvObject_t * { return &clip.video; },
            [&freed]( mlvObject_t *obj ) { freed.note( obj ); },
            [&clock, &reads]( mlvObject_t * ) { return advancingReader( clock, 250, &reads ); } );
        loader.setClock( clock.fn() );
        clipload::Job j = job( 1, QStringLiteral( "seam:A3-read" ) );
        j.hasReceipt = true;
        j.receipt = queuedReceipt();
        j.policy = policy;
        rawlevels::resetClipKeyCountForTesting();
        const clipload::Result res = loader.load( j, 200 );
        ASSERT_TRUE( res.outcome == clipload::Outcome::Stalled );
        ASSERT_TRUE( pumpUntil( [&]() { return freed.total() == 1; }, 5000 ) );
        ASSERT_EQ( 1, reads.load() );                              // the read that crossed it, no other
        ASSERT_TRUE( rawlevels::clipKeyCountForTesting() <= 1 );   // keyBefore at most; never keyAfter
        ASSERT_TRUE( pumpUntil( [&]() { return loader.abandonedRunning() == 0; }, 5000 ) );
    }
    {
        FakeClock clock;
        Clip clip( 2174, 16200 );
        std::atomic<int> opens{ 0 };
        clipload::ClipLoader loader(
            [&clip, &opens]( const QString &, int, int *, char * ) -> mlvObject_t * { ++opens; return &clip.video; },
            []( mlvObject_t * ) {} );
        loader.setClock( clock.fn() );
        // the worker's last step before the loader (its sidecar claim) runs past the deadline
        loader.setSidecarKey( [&clock]( const QString &path )
        {
            clock.now.store( 500, std::memory_order_release );
            return clipload::sidecarStemKey( path );
        } );
        const clipload::Result res = loader.load( job( 2, QStringLiteral( "seam:A3-mapp" ) ), 200 );
        ASSERT_TRUE( res.outcome == clipload::Outcome::Stalled );
        ASSERT_TRUE( res.stallReason == clipload::StallReason::Deadline );
        ASSERT_TRUE( pumpUntil( [&]() { return loader.abandonedRunning() == 0; }, 5000 ) );
        ASSERT_EQ( 0, opens.load() );
    }
}

// r4 (adversary 7b5bdc50 A4, variant 1): the clip file changes (new mtime kept) while the worker records. The fingerprint is
// taken before the first read and after the last; they differ, so the recording is dropped and the GUI resolves live.
TEST(ClipLoadWorker, R4_A4_AFileChangedDuringTheRecordingDropsIt)
{
    QTemporaryDir dir;
    ASSERT_TRUE( dir.isValid() );
    const QString path = dir.filePath( QStringLiteral( "seam-payload.bin" ) );
    {
        QFile f( path );
        ASSERT_TRUE( f.open( QIODevice::WriteOnly ) );
        f.write( QByteArray( 64, 'a' ) );
    }
    QByteArray pathBytes = path.toLocal8Bit();
    const rawlevels::Policy policy = rawlevels::importPolicy( true );
    const auto run = [&]( bool editDuringRecording ) -> std::shared_ptr<clipload::Prefetch>
    {
        Clip clip( 2174, 16200 );
        clip.video.path = pathBytes.data();
        clip.video.filenum = 1;
        int calls = 0;
        const rawlevels::FrameReader reader = [&]( uint32_t frame, uint16_t *buf ) -> bool
        {
            if( editDuringRecording && ++calls == 1 )
            {
                QFile f( path );
                if( f.open( QIODevice::ReadWrite ) )
                {
                    f.write( QByteArray( 64, 'b' ) );   // same length, new samples
                    f.setFileTime( QDateTime::currentDateTimeUtc().addSecs( 120 ), QFileDevice::FileModificationTime );
                }
            }
            const std::vector<uint16_t> px = makeFrame( frame );
            std::copy( px.begin(), px.end(), buf );
            return true;
        };
        auto prefetch = clipload::prefetchRawLevels( queuedReceipt(), policy, &clip.video, reader );
        clip.video.path = nullptr;
        return prefetch;
    };
    ASSERT_TRUE( run( false ) != nullptr );   // control: an unchanged file keeps its recording
    ASSERT_TRUE( run( true ) == nullptr );
}

// r4 (adversary 7b5bdc50 A5): the GUI's staleness check never blocks in a pathname metadata query: a stuck stat returns
// after the wait as timed out (unverified), and past kMaxStatThreads stuck checks a new one returns at once.
TEST(ClipLoadWorker, R4_A5_TheGuiStalenessCheckIsBounded)
{
    auto latch = std::make_shared<Latch>();
    const clipload::StatFn stuck = [latch]( const QString &, int ) -> QString
    {
        latch->wait();
        return QStringLiteral( "late" );
    };
    const int runningBefore = clipload::statThreadsRunning().load();
    const auto seamsFor = []( clipload::StatFn fn )
    {
        clipload::StatSeams seams;
        seams.stat = std::move( fn );
        return seams;
    };
    for( int i = 0; i < clipload::kMaxStatThreads; ++i )
    {
        clipload::StatOutcome outcome = clipload::StatOutcome::Answered;
        const QString print = clipload::statFingerprintChecked( QStringLiteral( "seam:stat" ), 1, 10, &outcome, seamsFor( stuck ) );
        ASSERT_TRUE( outcome == clipload::StatOutcome::TimedOut );
        ASSERT_TRUE( print.isEmpty() );
    }
    clipload::StatOutcome capped = clipload::StatOutcome::Answered;
    std::atomic<int> calledPastCap{ 0 };
    const QString none = clipload::statFingerprintChecked( QStringLiteral( "seam:stat" ), 1, 100000, &capped,
                                                           seamsFor( [&calledPastCap]( const QString &, int ) { ++calledPastCap; return QString(); } ) );
    ASSERT_TRUE( capped == clipload::StatOutcome::Capped );   // returned at once (a 100 s wait would hang the row)
    ASSERT_TRUE( none.isEmpty() );
    ASSERT_EQ( 0, calledPastCap.load() );
    latch->release();
    ASSERT_TRUE( pumpUntil( [&]() { return clipload::statThreadsRunning().load() == runningBefore; }, 5000 ) );
    clipload::StatOutcome fine = clipload::StatOutcome::TimedOut;
    const QString answered = clipload::statFingerprintChecked( QStringLiteral( "seam:stat" ), 1, 5000, &fine,
                                                               seamsFor( []( const QString &, int ) { return QStringLiteral( "1:2" ); } ) );
    ASSERT_TRUE( fine == clipload::StatOutcome::Answered );
    ASSERT_TRUE( answered == QStringLiteral( "1:2" ) );
}

// r4 (adversary 7b5bdc50 A6): the worker's resolver abstained for the 2000 ms budget because of time spent OUTSIDE its
// reads (each clock read costs 300 ms here). The replay hands the resolver the worker's clock values, so it abstains too
// and keeps the queued Auto-fix; a fast worker's recording replays to a complete measurement.
TEST(ClipLoadWorker, R4_A6_ReplayRepeatsABudgetAbstentionMadeOutsideTheReads)
{
    const rawlevels::Policy policy = rawlevels::importPolicy( true );
    const auto runWith = [&]( qint64 perClockRead, bool *abstained, bool *missed )
    {
        Clip clip( 2174, 16200 );
        auto ticks = std::make_shared<std::atomic<qint64>>( 0 );
        const clipload::MonoClock slowOutside = [ticks, perClockRead]()
        {
            return ticks->fetch_add( perClockRead, std::memory_order_acq_rel );
        };
        CountingReader workerReader;
        const auto prefetch = clipload::prefetchRawLevels( queuedReceipt(), policy, &clip.video, workerReader.reader(),
                                                           std::function<bool()>(), slowOutside );
        ASSERT_TRUE( prefetch != nullptr );
        ASSERT_FALSE( prefetch->clockReads.empty() );
        CountingReader liveReader;
        ReceiptSettings viaReplay = queuedReceipt();
        clipload::Replay replay( prefetch, liveReader.reader(), [&]() { return rawlevels::clipKey( &clip.video ); } );
        rawlevels::resolveReceiptRawLevels( &viaReplay, &clip.video, policy, replay.reader(), replay.clock(), replay.keyProvider() );
        *abstained = viaReplay.rawLevelsValidatorVersion() != rawlevels::kValidatorVersion;
        *missed = replay.missed();
    };
    bool abstained = false;
    bool missed = false;
    runWith( 300, &abstained, &missed );
    ASSERT_TRUE( abstained );
    runWith( 0, &abstained, &missed );
    ASSERT_FALSE( abstained );
    ASSERT_FALSE( missed );
}

// r4 (adversary 7b5bdc50 A7): while an abandoned open still runs, no second open of a file that shares its index sidecar
// starts: another spelling the GUI cannot see through (a junction: the worker's canonical key) is refused by the worker
// before the loader, and a second file with the same stem is refused lexically before a worker starts.
TEST(ClipLoadWorker, R4_A7_ASharedSidecarIsNeverOpenedTwice)
{
    Latch latch;
    Clip clip( 2048, 16200 );
    std::atomic<int> opens{ 0 };
    {
        LatchReleaser releaseAtEnd{ latch };
        clipload::ClipLoader loader(
            [&]( const QString &, int, int *, char * ) -> mlvObject_t * { ++opens; latch.wait(); return &clip.video; },
            []( mlvObject_t * ) {} );
        DrainAtEnd drainAtEnd{ latch, loader };
        // both folders resolve to one canonical folder (a junction)
        loader.setSidecarKey( []( const QString &path )
        {
            QString canonical = path;
            canonical.replace( QStringLiteral( "seam:link/" ), QStringLiteral( "seam:real/" ) );
            return clipload::sidecarStemKey( canonical );
        } );
        ASSERT_TRUE( stallInsideOpener( loader, job( 1, QStringLiteral( "seam:real/Take.one" ) ), [&]() { return opens.load(); }, 30 )
                         .outcome == clipload::Outcome::Stalled );   // r13
        const clipload::Result alias = loader.load( job( 2, QStringLiteral( "seam:link/Take.one" ) ), 5000 );
        ASSERT_TRUE( alias.outcome == clipload::Outcome::Stalled );
        ASSERT_TRUE( alias.stallReason == clipload::StallReason::Busy );
        const clipload::Result sibling = loader.load( job( 3, QStringLiteral( "seam:real/Take.two" ) ), 5000 );
        ASSERT_TRUE( sibling.outcome == clipload::Outcome::Stalled );
        ASSERT_TRUE( sibling.stallReason == clipload::StallReason::Busy );
        ASSERT_EQ( 1, opens.load() );   // never a second loader on the shared sidecar
        latch.release();
        ASSERT_TRUE( pumpUntil( [&]() { return loader.abandonedRunning() == 0; }, 5000 ) );
        const clipload::Result after = loader.load( job( 4, QStringLiteral( "seam:link/Take.one" ) ), 5000 );
        ASSERT_TRUE( after.outcome == clipload::Outcome::Adopted );   // released once the abandoned open finished
    }
}

// r4 (Dot 1339a2e): the application quits during a stuck open; the wait must not spin until the worker returns.
// r18 (D3): the wait runs no event loop, so a quit cannot reach it (the timer below is not dispatched inside it) and the
// wait never depends on one: it is bounded by its own deadline (here 300 ms), reports Deadline, and the quit stays pending
// for the caller's loop (it ends the exec below).
TEST(ClipLoadWorker, R4_Dot_QuitDuringAStuckOpenLeavesTheWaitAtOnce)
{
    auto latch = std::make_shared<Latch>();
    Clip clip( 2048, 16200 );
    std::atomic<int> freed{ 0 };
    clipload::ClipLoader loader(
        [latch, &clip]( const QString &, int, int *, char * ) -> mlvObject_t * { latch->wait(); return &clip.video; },
        [&freed]( mlvObject_t * ) { ++freed; } );
    // a watchdog so a regression fails this row instead of hanging the suite (it waits on a condition, never a sleep,
    // and is told to leave as soon as the wait returned)
    auto stopWatchdog = std::make_shared<Latch>();
    std::thread watchdog( [latch, stopWatchdog]()
    {
        std::unique_lock<std::mutex> lock( stopWatchdog->m );
        stopWatchdog->cv.wait_for( lock, std::chrono::milliseconds( 3000 ), [&stopWatchdog]() { return stopWatchdog->open; } );
        lock.unlock();
        latch->release();
    } );
    auto quitRan = std::make_shared<std::atomic<int>>( 0 );
    QTimer::singleShot( 20, [quitRan]() { quitRan->fetch_add( 1 ); QCoreApplication::exit( 0 ); } );
    QElapsedTimer t;
    t.start();
    const clipload::Result res = loader.load( job( 1, QStringLiteral( "seam:quit" ) ), 300 );
    const qint64 ms = t.elapsed();
    const int quitInside = quitRan->load();
    // the caller's loop runs the quit timer (it ends this exec); exec() clears quitNow before and after its loop
    QCoreApplication::exec();
    stopWatchdog->release();
    watchdog.join();
    ASSERT_TRUE( pumpUntil( [&]() { return freed.load() == 1 && loader.abandonedRunning() == 0; }, 5000 ) );
    ASSERT_EQ( 0, quitInside );
    ASSERT_EQ( 1, quitRan->load() );
    ASSERT_TRUE( res.outcome == clipload::Outcome::Stalled );
    ASSERT_TRUE( res.stallReason == clipload::StallReason::Deadline );
    ASSERT_TRUE( ms < 2000 );
}

// r4 (advisory A11 + adversary 7b5bdc50 A8): the report follows the reason, and a stalled file is remembered until the next
// successful open (its spellings too), so no automatic retry reopens it.
TEST(ClipLoadWorker, R4_A11_A8_StallReportAndStalledFileRecord)
{
    const QString deadline = clipload::stallMessage( QStringLiteral( "the clip" ), clipload::StallReason::Deadline, 20000 );
    ASSERT_TRUE( deadline.contains( QStringLiteral( "did not respond within 20 s" ) ) );
    const QString busy = clipload::stallMessage( QStringLiteral( "the clip" ), clipload::StallReason::Busy, 20000 );
    ASSERT_FALSE( busy.contains( QStringLiteral( "did not respond" ) ) );
    ASSERT_TRUE( busy.contains( QStringLiteral( "the clip" ) ) );
    const QString noThread = clipload::stallMessage( QStringLiteral( "the clip" ), clipload::StallReason::NoThread, 20000 );
    ASSERT_FALSE( noThread.contains( QStringLiteral( "did not respond" ) ) );
    ASSERT_TRUE( noThread.contains( QStringLiteral( "thread" ) ) );
    // past the abandoned cap: Busy, no worker started
    {
        Latch latch;
        LatchReleaser releaseAtEnd{ latch };
        Clip clip( 2048, 16200 );
        std::atomic<int> entered{ 0 };
        clipload::ClipLoader loader(
            [&]( const QString &, int, int *, char * ) -> mlvObject_t * { ++entered; latch.wait(); return &clip.video; },
            []( mlvObject_t * ) {} );
        DrainAtEnd drainAtEnd{ latch, loader };
        loader.setMaxAbandonedRunning( 1 );
        // r13: the cap is reached only by a worker still running (inside the opener), however the host schedules it
        const clipload::Result first =
            stallInsideOpener( loader, job( 1, QStringLiteral( "seam:cap-1" ) ), [&]() { return entered.load(); }, 20 );
        ASSERT_TRUE( first.stallReason == clipload::StallReason::Deadline );
        const clipload::Result capped = loader.load( job( 2, QStringLiteral( "seam:cap-2" ) ), 5000 );
        ASSERT_TRUE( capped.outcome == clipload::Outcome::Stalled );
        ASSERT_TRUE( capped.stallReason == clipload::StallReason::Busy );
        latch.release();
        ASSERT_TRUE( pumpUntil( [&]() { return loader.abandonedRunning() == 0; }, 5000 ) );
    }
    clipload::StalledFiles stalled;
    ASSERT_FALSE( stalled.holds( QStringLiteral( "seam:dir/A" ), 7 ) );
    stalled.note( QStringLiteral( "seam:dir/A" ), 7 );
    ASSERT_TRUE( stalled.holds( QStringLiteral( "seam:dir/A" ), 7 ) );
    ASSERT_TRUE( stalled.holds( QStringLiteral( "seam:dir/./A" ), 7 ) );
    ASSERT_FALSE( stalled.holds( QStringLiteral( "seam:dir/B" ), 7 ) );
    ASSERT_FALSE( stalled.holds( QStringLiteral( "seam:dir/A" ), 8 ) );   // a successful open since: retried again
    stalled.note( QStringLiteral( "seam:dir/B" ), 8 );
    ASSERT_FALSE( stalled.holds( QStringLiteral( "seam:dir/A" ), 8 ) );
    ASSERT_TRUE( stalled.holds( QStringLiteral( "seam:dir/B" ), 8 ) );
}

TEST(ClipLoadWorker, W9_DeadlineEnvOverride)
{
    qunsetenv( "MLVAPP_CLIP_LOAD_DEADLINE_MS" );
    ASSERT_EQ( clipload::kClipLoadStallDeadlineMs, clipload::clipLoadDeadlineMs() );
    qputenv( "MLVAPP_CLIP_LOAD_DEADLINE_MS", "1234" );
    ASSERT_EQ( 1234, clipload::clipLoadDeadlineMs() );
    qputenv( "MLVAPP_CLIP_LOAD_DEADLINE_MS", "junk" );
    ASSERT_EQ( clipload::kClipLoadStallDeadlineMs, clipload::clipLoadDeadlineMs() );
    qputenv( "MLVAPP_CLIP_LOAD_DEADLINE_MS", "0" );
    ASSERT_EQ( clipload::kClipLoadStallDeadlineMs, clipload::clipLoadDeadlineMs() );
    qunsetenv( "MLVAPP_CLIP_LOAD_DEADLINE_MS" );
}

namespace
{

// r5: a fake steady clock for the GUI's stat wait (StatSeams::now / sleep are plain function pointers). sleep advances it by
// exactly the span it was asked for; nothing in these rows sleeps for real.
std::atomic<long long> g_statFakeNs{ 0 };
std::chrono::steady_clock::time_point statFakeNow()
{
    return std::chrono::steady_clock::time_point( std::chrono::duration_cast<std::chrono::steady_clock::duration>(
        std::chrono::nanoseconds( g_statFakeNs.load() ) ) );
}
void statFakeSleep( std::chrono::steady_clock::duration span )
{
    g_statFakeNs += std::chrono::duration_cast<std::chrono::nanoseconds>( span ).count();
}
void advanceStatFake( int ms )
{
    g_statFakeNs += static_cast<long long>( ms ) * 1000000LL;
}

clipload::StatSeams fakeClockSeams( clipload::StatFn stat, clipload::StartFn start = clipload::StartFn() )
{
    clipload::StatSeams seams;
    seams.stat = std::move( stat );
    seams.start = std::move( start );
    seams.now = &statFakeNow;
    seams.sleep = &statFakeSleep;
    return seams;
}

// The stat "thread" runs to its end on the calling thread before the wait reads its first answer.
void startInline( const std::function<void()> &work )
{
    work();
}

// No thread could start (std::thread's constructor throws it; the work never ran).
void startFails( const std::function<void()> & )
{
    throw std::system_error( std::make_error_code( std::errc::resource_unavailable_try_again ) );
}

// When the row ends, even through a failed assertion: the stuck stats are let go and the row waits until they have left the
// process-wide count, so the next row starts below the cap.
struct StatDrain
{
    Latch &latch;
    int baseline;
    ~StatDrain()
    {
        latch.release();
        pumpUntil( [this]() { return clipload::statThreadsRunning().load() <= baseline; }, 10000 );
    }
};

// What the GUI thread read live during a resolve: frames through its reader, keys through its key provider.
struct GuiReads
{
    std::atomic<int> reads{ 0 };
    std::atomic<int> keys{ 0 };
    rawlevels::FrameReader reader()
    {
        return [this]( uint32_t frame, uint16_t *buf ) -> bool
        {
            ++reads;
            const std::vector<uint16_t> px = makeFrame( frame );
            std::copy( px.begin(), px.end(), buf );
            return true;
        };
    }
    std::function<QString()> key()
    {
        return [this]() -> QString
        {
            ++keys;
            return QStringLiteral( "gui-key" );
        };
    }
};

// A complete worker recording for a queued Auto-fix on the seeded clip (read with no path, so its fingerprint is empty).
std::shared_ptr<const clipload::Prefetch> completeRecording( Clip &clip )
{
    CountingReader worker;
    char *const path = clip.video.path;
    clip.video.path = nullptr;
    auto prefetch = clipload::prefetchRawLevels( queuedReceipt(), rawlevels::importPolicy( true ), &clip.video, worker.reader() );
    clip.video.path = path;
    return prefetch;
}

}

// r5 (opus key3 r4 B1, fable H3): the worker's recording is complete, then the GUI's staleness stat does not answer within
// its wait. The GUI thread reads no key and no frame of the clip: the measure is deferred (a queued Auto-fix stays queued,
// saved levels and stamp stay), and the log names the reason. Controls: a stat that answers and matches replays with no
// live read; one that answers with a changed file resolves live, as before (a real change, the declared behaviour).
TEST(ClipLoadWorker, R5_B1_StatTimeoutDefersWithNoGuiKeyOrFrameRead)
{
    QByteArray path = QByteArrayLiteral( "seam:stat" );
    Latch latch;
    StatDrain drain{ latch, clipload::statThreadsRunning().load() };
    Latch *const gate = &latch;
    const clipload::StatFn stuck = [gate]( const QString &, int ) -> QString
    {
        gate->wait();
        return QString();
    };
    const rawlevels::Policy policy = rawlevels::importPolicy( true );
    {
        Clip clip( 2174, 16200 );
        clip.video.path = path.data();
        clip.video.filenum = 1;
        const auto recording = completeRecording( clip );
        ASSERT_TRUE( recording != nullptr );
        ReceiptSettings receipt = queuedReceipt();
        const ResolvedFields before = fieldsOf( receipt );
        GuiReads gui;
        const clipload::RecordedResolve resolved = clipload::resolveWithRecording(
            &receipt, &clip.video, policy, recording, gui.reader(), gui.key(), clipload::kStatFingerprintWaitMs, fakeClockSeams( stuck ) );
        ASSERT_EQ( 0, gui.reads.load() );
        ASSERT_EQ( 0, gui.keys.load() );
        ASSERT_TRUE( resolved.offthread == QStringLiteral( "stat-timeout" ) );
        ASSERT_TRUE( resolved.resolution.action == QStringLiteral( "deferred_unanswered" ) );
        ASSERT_FALSE( resolved.resolution.measured );
        ASSERT_EQ( rawlevels::kForcePendingVersion, receipt.rawLevelsValidatorVersion() );
        ASSERT_TRUE( sameFields( before, fieldsOf( receipt ) ) );
    }
    {
        // a stamped Auto receipt (nothing queued): its stamp check needs the key, so it is deferred too
        Clip clip( 2174, 16200 );
        CountingReader first;
        ReceiptSettings receipt;
        rawlevels::resolveReceiptRawLevels( &receipt, &clip.video, policy, first.reader() );
        ASSERT_EQ( static_cast<int>( rawlevels::SourceAuto ), receipt.rawLevelsSource() );
        const auto recording = completeRecording( clip );
        clip.video.path = path.data();
        clip.video.filenum = 1;
        const ResolvedFields before = fieldsOf( receipt );
        GuiReads gui;
        const clipload::RecordedResolve resolved = clipload::resolveWithRecording(
            &receipt, &clip.video, policy, recording, gui.reader(), gui.key(), clipload::kStatFingerprintWaitMs, fakeClockSeams( stuck ) );
        clip.video.path = nullptr;
        ASSERT_EQ( 0, gui.reads.load() );
        ASSERT_EQ( 0, gui.keys.load() );
        ASSERT_TRUE( resolved.offthread == QStringLiteral( "stat-timeout" ) );
        ASSERT_TRUE( sameFields( before, fieldsOf( receipt ) ) );
    }
    {
        // control: the stat answers in time with the recorded fingerprint -> replayed, no live read, measured
        Clip clip( 2174, 16200 );
        clip.video.path = path.data();
        clip.video.filenum = 1;
        const auto recording = completeRecording( clip );
        ReceiptSettings receipt = queuedReceipt();
        GuiReads gui;
        const clipload::RecordedResolve resolved = clipload::resolveWithRecording(
            &receipt, &clip.video, policy, recording, gui.reader(), gui.key(), clipload::kStatFingerprintWaitMs,
            fakeClockSeams( []( const QString &, int ) { return QString(); }, &startInline ) );
        ASSERT_EQ( 0, gui.reads.load() );
        ASSERT_EQ( 0, gui.keys.load() );
        ASSERT_TRUE( resolved.offthread == QStringLiteral( "hit" ) );
        ASSERT_TRUE( resolved.resolution.measured );
        ASSERT_TRUE( receipt.rawLevelsValidatorVersion() != rawlevels::kForcePendingVersion );
    }
    {
        // control: the stat answers in time and the file changed -> the recording is dropped and the GUI resolves live
        Clip clip( 2174, 16200 );
        clip.video.path = path.data();
        clip.video.filenum = 1;
        const auto recording = completeRecording( clip );
        ReceiptSettings receipt = queuedReceipt();
        GuiReads gui;
        const clipload::RecordedResolve resolved = clipload::resolveWithRecording(
            &receipt, &clip.video, policy, recording, gui.reader(), gui.key(), clipload::kStatFingerprintWaitMs,
            fakeClockSeams( []( const QString &, int ) { return QStringLiteral( "1:2" ); }, &startInline ) );
        ASSERT_TRUE( gui.reads.load() > 0 );
        ASSERT_TRUE( gui.keys.load() > 0 );
        ASSERT_TRUE( resolved.offthread == QStringLiteral( "changed" ) );
        ASSERT_TRUE( resolved.resolution.measured );
    }
}

// r5 (opus key3 r4 B1, the cap): kMaxStatThreads earlier stats are still stuck, so a new check returns at once without a
// thread. The GUI thread still reads no key and no frame; the log says stat-cap.
TEST(ClipLoadWorker, R5_B1_StatCapDefersWithNoGuiKeyOrFrameRead)
{
    QByteArray path = QByteArrayLiteral( "seam:stat" );
    Latch latch;
    StatDrain drain{ latch, clipload::statThreadsRunning().load() };
    Latch *const gate = &latch;
    const clipload::StatFn stuck = [gate]( const QString &, int ) -> QString
    {
        gate->wait();
        return QString();
    };
    for( int i = 0; i < clipload::kMaxStatThreads && clipload::statThreadsRunning().load() < clipload::kMaxStatThreads; ++i )
    {
        clipload::StatOutcome outcome = clipload::StatOutcome::Answered;
        clipload::statFingerprintChecked( QStringLiteral( "seam:stat" ), 1, 1, &outcome, fakeClockSeams( stuck ) );
        ASSERT_TRUE( outcome == clipload::StatOutcome::TimedOut );
    }
    ASSERT_EQ( clipload::kMaxStatThreads, clipload::statThreadsRunning().load() );
    Clip clip( 2174, 16200 );
    clip.video.path = path.data();
    clip.video.filenum = 1;
    const auto recording = completeRecording( clip );
    ReceiptSettings receipt = queuedReceipt();
    const ResolvedFields before = fieldsOf( receipt );
    GuiReads gui;
    std::atomic<int> stats{ 0 };
    const clipload::RecordedResolve resolved = clipload::resolveWithRecording(
        &receipt, &clip.video, rawlevels::importPolicy( true ), recording, gui.reader(), gui.key(), clipload::kStatFingerprintWaitMs,
        fakeClockSeams( [&stats]( const QString &, int ) { ++stats; return QString(); } ) );
    ASSERT_EQ( 0, stats.load() );
    ASSERT_EQ( 0, gui.reads.load() );
    ASSERT_EQ( 0, gui.keys.load() );
    ASSERT_TRUE( resolved.offthread == QStringLiteral( "stat-cap" ) );
    ASSERT_EQ( rawlevels::kForcePendingVersion, receipt.rawLevelsValidatorVersion() );
    ASSERT_TRUE( sameFields( before, fieldsOf( receipt ) ) );
}

// r5 (opus key3 r4 B1, no thread): the stat thread cannot start. The GUI thread runs no stat itself and reads no key and no
// frame; the count is restored and the log says stat-thread-fail.
TEST(ClipLoadWorker, R5_B1_StatThreadFailureDefersWithNoGuiKeyOrFrameRead)
{
    QByteArray path = QByteArrayLiteral( "seam:stat" );
    const int runningBefore = clipload::statThreadsRunning().load();
    Clip clip( 2174, 16200 );
    clip.video.path = path.data();
    clip.video.filenum = 1;
    const auto recording = completeRecording( clip );
    ReceiptSettings receipt = queuedReceipt();
    const ResolvedFields before = fieldsOf( receipt );
    GuiReads gui;
    std::atomic<int> stats{ 0 };
    const clipload::RecordedResolve resolved = clipload::resolveWithRecording(
        &receipt, &clip.video, rawlevels::importPolicy( true ), recording, gui.reader(), gui.key(), clipload::kStatFingerprintWaitMs,
        fakeClockSeams( [&stats]( const QString &, int ) { ++stats; return QString(); }, &startFails ) );
    ASSERT_EQ( 0, stats.load() );
    ASSERT_EQ( 0, gui.reads.load() );
    ASSERT_EQ( 0, gui.keys.load() );
    ASSERT_EQ( runningBefore, clipload::statThreadsRunning().load() );
    ASSERT_TRUE( resolved.offthread == QStringLiteral( "stat-thread-fail" ) );
    ASSERT_EQ( rawlevels::kForcePendingVersion, receipt.rawLevelsValidatorVersion() );
    ASSERT_TRUE( sameFields( before, fieldsOf( receipt ) ) );
}

// r10 (adversary d6f72f9e A5, TIMING-BOUND SWEEP): the GUI's staleness stat hands its stat a cancel predicate that is true
// once the deadline has passed, so a stat past the deadline starts no further chunk query and frees its slot sooner. Swept
// on the fake steady clock against the 250 ms wait (an answer AT the deadline is timely, as waitSteadyPolled takes it):
// (1) the base query's duration b 0..500 ms in 25 ms steps on a two-file clip: the .M00 query starts iff b <= 250, and a
// stat that saw the predicate true never counts as an answer (an empty print is never a fingerprint); (2) the stat thread's
// first schedule s 0..500 ms in 25 ms steps: the base query starts iff s <= 250.
TEST(ClipLoadWorker, R10_A5_StatPastItsDeadlineStartsNoFurtherQuery)
{
    const int wait = clipload::kStatFingerprintWaitMs;
    int points = 0;
    int mismatches = 0;
    for( int b = 0; b <= 500; b += 25 )
    {
        std::atomic<int> baseQueries{ 0 };
        std::atomic<int> chunkQueries{ 0 };
        clipload::StatSeams seams = fakeClockSeams( clipload::StatFn(), &startInline );
        seams.statCancellable = [b, &baseQueries, &chunkQueries]( const QString &, int filenum,
                                                                  const std::function<bool()> &cancelled ) -> QString
        {
            if( cancelled && cancelled() ) return QString();
            ++baseQueries;
            advanceStatFake( b );
            for( int i = 1; i < filenum; ++i )
            {
                if( cancelled && cancelled() ) return QString();
                ++chunkQueries;
            }
            return QStringLiteral( "1:2|3:4" );
        };
        clipload::StatOutcome outcome = clipload::StatOutcome::Answered;
        const QString print = clipload::statFingerprintChecked( QStringLiteral( "seam:stat" ), 2, wait, &outcome, seams );
        const bool inTime = b <= wait;
        const bool ok = baseQueries.load() == 1 && chunkQueries.load() == ( inTime ? 1 : 0 )
                     && ( inTime ? outcome == clipload::StatOutcome::Answered && print == QStringLiteral( "1:2|3:4" )
                                 : outcome == clipload::StatOutcome::TimedOut && print.isEmpty() );
        if( !ok )
        {
            ++mismatches;
            std::printf( "A5 base b=%d base=%d chunk=%d outcome=%d print=%s\n", b, baseQueries.load(), chunkQueries.load(),
                         static_cast<int>( outcome ), qPrintable( print ) );
        }
        ++points;
    }
    for( int s = 0; s <= 500; s += 25 )
    {
        std::atomic<int> baseQueries{ 0 };
        const clipload::StartFn late = [s]( const std::function<void()> &work )
        {
            advanceStatFake( s );
            work();
        };
        clipload::StatSeams seams = fakeClockSeams( clipload::StatFn(), late );
        seams.statCancellable = [&baseQueries]( const QString &, int, const std::function<bool()> &cancelled ) -> QString
        {
            if( cancelled && cancelled() ) return QString();
            ++baseQueries;
            return QStringLiteral( "1:2" );
        };
        clipload::StatOutcome outcome = clipload::StatOutcome::Answered;
        clipload::statFingerprintChecked( QStringLiteral( "seam:stat" ), 1, wait, &outcome, seams );
        const bool inTime = s <= wait;
        if( baseQueries.load() != ( inTime ? 1 : 0 )
         || ( inTime ? outcome != clipload::StatOutcome::Answered : outcome != clipload::StatOutcome::TimedOut ) )
        {
            ++mismatches;
            std::printf( "A5 late s=%d base=%d outcome=%d\n", s, baseQueries.load(), static_cast<int>( outcome ) );
        }
        ++points;
    }
    ASSERT_EQ( 42, points );
    ASSERT_EQ( 0, mismatches );
}

// r10 (adversary d6f72f9e A11): the GUI's frame-admission clock is restarted by resolveWithRecording's beforeResolve hook,
// which runs once, AFTER the staleness stat settled and BEFORE the resolver reads any key or frame, on every route (changed,
// hit, unanswered, no recording). A 220 ms stat is then never charged against the live resolve's 2000 ms budget.
TEST(ClipLoadWorker, R10_A11_BeforeResolveRunsAfterTheStatAndBeforeAnyLiveRead)
{
    QByteArray path = QByteArrayLiteral( "seam:stat" );
    Latch latch;
    StatDrain drain{ latch, clipload::statThreadsRunning().load() };
    Latch *const gate = &latch;
    const clipload::StatFn changedSlow = []( const QString &, int ) -> QString
    {
        advanceStatFake( 220 );
        return QStringLiteral( "1:2" );
    };
    const clipload::StatFn matches = []( const QString &, int ) -> QString { return QString(); };
    const clipload::StatFn stuck = [gate]( const QString &, int ) -> QString
    {
        gate->wait();
        return QString();
    };
    struct Route { const char *name; clipload::StatFn stat; clipload::StartFn start; bool withRecording; const char *offthread; };
    const Route routes[] = {
        { "changed", changedSlow, &startInline, true, "changed" },
        { "hit", matches, &startInline, true, "hit" },
        { "unanswered", stuck, clipload::StartFn(), true, "stat-timeout" },
        { "none", matches, &startInline, false, "none" },
    };
    for( const Route &route : routes )
    {
        Clip clip( 2174, 16200 );
        clip.video.path = path.data();
        clip.video.filenum = 1;
        const auto recording = route.withRecording ? completeRecording( clip ) : std::shared_ptr<const clipload::Prefetch>();
        ReceiptSettings receipt = queuedReceipt();
        GuiReads gui;
        int calls = 0;
        long long calledAtNs = -1;
        int readsAtCall = -1;
        int keysAtCall = -1;
        const long long startNs = g_statFakeNs.load();
        const clipload::RecordedResolve resolved = clipload::resolveWithRecording(
            &receipt, &clip.video, rawlevels::importPolicy( true ), recording, gui.reader(), gui.key(),
            clipload::kStatFingerprintWaitMs, fakeClockSeams( route.stat, route.start ),
            [&]() { ++calls; calledAtNs = g_statFakeNs.load(); readsAtCall = gui.reads.load(); keysAtCall = gui.keys.load(); } );
        std::printf( "A11 route=%s calls=%d at=%lld reads=%d keys=%d offthread=%s\n", route.name, calls,
                     ( calledAtNs - startNs ) / 1000000LL, readsAtCall, keysAtCall, qPrintable( resolved.offthread ) );
        ASSERT_EQ( 1, calls );
        ASSERT_EQ( 0, readsAtCall );
        ASSERT_EQ( 0, keysAtCall );
        ASSERT_TRUE( resolved.offthread == QString::fromLatin1( route.offthread ) );
        if( QString::fromLatin1( route.name ) == QStringLiteral( "changed" ) )
        {
            ASSERT_TRUE( calledAtNs - startNs >= 220LL * 1000000LL );   // after the 220 ms stat
            ASSERT_TRUE( gui.reads.load() > 0 );                          // and the live resolve read after the hook
        }
    }
}

// r5 (TIMING-BOUND SWEEP, opus key3 r4 hardening, fable H2): the stat's duration swept 0..500 ms in 25 ms steps against the
// 250 ms wait on a fake steady clock. An answer published at or before the deadline is taken; one published after it is
// not (timed out, empty), whatever the waiter sees later. And a stat that never answers: the wait swept 0..500 ms in 25 ms
// steps ends exactly at its deadline on the steady clock (no requested sleep past it, no wall-clock wait).
TEST(ClipLoadWorker, R5_StatWaitSweepTimesOutExactlyPastTheWait)
{
    const int wait = clipload::kStatFingerprintWaitMs;
    int points = 0;
    int mismatches = 0;
    for( int d = 0; d <= 500; d += 25 )
    {
        const clipload::StatFn takes = [d]( const QString &, int ) -> QString
        {
            advanceStatFake( d );
            return QStringLiteral( "1:2" );
        };
        clipload::StatOutcome outcome = clipload::StatOutcome::Answered;
        const QString print = clipload::statFingerprintChecked( QStringLiteral( "seam:stat" ), 1, wait, &outcome,
                                                                fakeClockSeams( takes, &startInline ) );
        const bool timedOut = outcome == clipload::StatOutcome::TimedOut;
        const bool expected = d > wait;
        if( timedOut != expected || ( timedOut ? !print.isEmpty() : print != QStringLiteral( "1:2" ) ) )
        {
            ++mismatches;
            std::printf( "    stat %d ms against %d ms: timedOut=%d expected=%d\n", d, wait, timedOut ? 1 : 0, expected ? 1 : 0 );
        }
        ++points;
    }
    for( int w = 0; w <= 500; w += 25 )
    {
        Latch latch;
        StatDrain drain{ latch, clipload::statThreadsRunning().load() };
        Latch *const gate = &latch;
        const long long start = g_statFakeNs.load();
        clipload::StatOutcome outcome = clipload::StatOutcome::Answered;
        clipload::statFingerprintChecked( QStringLiteral( "seam:stat" ), 1, w, &outcome,
                                          fakeClockSeams( [gate]( const QString &, int ) { gate->wait(); return QString(); } ) );
        const long long waited = g_statFakeNs.load() - start;
        if( outcome != clipload::StatOutcome::TimedOut || waited != static_cast<long long>( w ) * 1000000LL )
        {
            ++mismatches;
            std::printf( "    stuck stat, wait %d ms: outcome=%d waited=%lld ns\n", w, static_cast<int>( outcome ), waited );
        }
        ++points;
    }
    std::printf( "    stat wait sweep: points=%d mismatches=%d\n", points, mismatches );
    ASSERT_EQ( 42, points );
    ASSERT_EQ( 0, mismatches );
}

namespace
{
// r5b (adversary 22a419ce A4): a stat "thread" that publishes at a chosen fake instant, inside the waiter's sleep that spans
// it, and a sleep that returns late (scheduler delay) by a chosen amount once the stat has published.
std::function<void()> g_deferredStat;
long long g_deferredAtNs = 0;
long long g_oversleepNs = 0;
void startDeferred( const std::function<void()> &work )
{
    g_deferredStat = work;
}
void deferredSleep( std::chrono::steady_clock::duration span )
{
    const long long end = g_statFakeNs.load() + std::chrono::duration_cast<std::chrono::nanoseconds>( span ).count();
    if( g_deferredStat && end >= g_deferredAtNs )
    {
        g_statFakeNs = g_deferredAtNs;
        const std::function<void()> work = g_deferredStat;
        g_deferredStat = nullptr;
        work();   // publishes (and stamps) at g_deferredAtNs
        g_statFakeNs = std::max( g_statFakeNs.load(), end ) + g_oversleepNs;
        return;
    }
    g_statFakeNs = end;
}
}

// r5b (adversary 22a419ce A4, TIMING-BOUND SWEEP): an answer PUBLISHED by the deadline is answered even when the waiter's last
// sleep returns after the deadline; one published after it times out. Publication 0..500 ms in 25 ms steps plus 249/250/251 ms,
// against the 250 ms wait, with the waiter's sleep returning 0, 3 or 20 ms late. Fake clock, no real sleep.
TEST(ClipLoadWorker, R5b_A4_AnAnswerPublishedByTheDeadlineCountsWhenSeenLate)
{
    const int wait = clipload::kStatFingerprintWaitMs;
    const int runningBefore = clipload::statThreadsRunning().load();
    std::vector<int> publishAt;
    for( int p = 0; p <= 500; p += 25 ) publishAt.push_back( p );
    publishAt.push_back( 249 );
    publishAt.push_back( 251 );
    int points = 0;
    int mismatches = 0;
    for( const int late : { 0, 3, 20 } )
    {
        for( const int p : publishAt )
        {
            const long long start = g_statFakeNs.load();
            g_deferredAtNs = start + static_cast<long long>( p ) * 1000000LL;
            g_oversleepNs = static_cast<long long>( late ) * 1000000LL;
            clipload::StatSeams seams = fakeClockSeams( []( const QString &, int ) { return QStringLiteral( "1:2" ); }, &startDeferred );
            seams.sleep = &deferredSleep;
            clipload::StatOutcome outcome = clipload::StatOutcome::TimedOut;
            const QString print = clipload::statFingerprintChecked( QStringLiteral( "seam:stat" ), 1, wait, &outcome, seams );
            if( g_deferredStat )
            {
                const std::function<void()> work = g_deferredStat;   // never published within the wait: let it end now
                g_deferredStat = nullptr;
                work();
            }
            const bool answered = outcome == clipload::StatOutcome::Answered;
            const bool expected = p <= wait;
            if( answered != expected || ( answered ? print != QStringLiteral( "1:2" ) : !print.isEmpty() ) )
            {
                ++mismatches;
                std::printf( "    published %d ms, sleep %d ms late: answered=%d expected=%d\n", p, late, answered ? 1 : 0, expected ? 1 : 0 );
            }
            ++points;
        }
    }
    std::printf( "    published-by-deadline sweep: points=%d mismatches=%d\n", points, mismatches );
    ASSERT_EQ( runningBefore, clipload::statThreadsRunning().load() );
    ASSERT_EQ( 69, points );
    ASSERT_EQ( 0, mismatches );
}

// r5b (adversary 22a419ce A11, the stat helper): a wait that has already expired (0 ms, or negative) starts no stat thread and
// takes no slot: TimedOut at once, the stat never runs.
TEST(ClipLoadWorker, R5b_A11_AnExpiredWaitStartsNoStat)
{
    const int runningBefore = clipload::statThreadsRunning().load();
    for( const int w : { 0, -1, -250 } )
    {
        std::atomic<int> stats{ 0 };
        std::atomic<int> starts{ 0 };
        clipload::StatSeams seams = fakeClockSeams( [&stats]( const QString &, int ) { ++stats; return QStringLiteral( "1:2" ); } );
        seams.start = [&starts]( const std::function<void()> &work ) { ++starts; work(); };
        clipload::StatOutcome outcome = clipload::StatOutcome::Answered;
        const QString print = clipload::statFingerprintChecked( QStringLiteral( "seam:stat" ), 1, w, &outcome, seams );
        ASSERT_TRUE( outcome == clipload::StatOutcome::TimedOut );
        ASSERT_TRUE( print.isEmpty() );
        ASSERT_EQ( 0, starts.load() );
        ASSERT_EQ( 0, stats.load() );
        ASSERT_EQ( runningBefore, clipload::statThreadsRunning().load() );
    }
}

// r5 (sibling sweep of B1): with the clip's files unanswered (Policy::deferClipIo) the resolver reads no frame and no key in
// ANY branch. A branch that reads nothing anyway resolves exactly as it does without the flag; a branch that would read
// (a measurement or a stamp check) writes nothing at all, so the saved levels, stamp and queued Auto-fix stay.
TEST(ClipLoadWorker, R5_DeferredResolveReadsNothingInAnyBranch)
{
    struct Case
    {
        int source;
        int black;
        int white;
    };
    const Case cases[] = { { rawlevels::SourceLegacy, -1, -1 },     { rawlevels::SourceLegacy, 21000, 15000 },
                           { rawlevels::SourceUser, 21000, 15000 }, { rawlevels::SourceHeaderPinned, -1, -1 },
                           { rawlevels::SourceValidationOff, -1, -1 }, { rawlevels::SourceAuto, 20480, 6000 },
                           { rawlevels::SourcePasted, 21000, 15000 } };
    int checked = 0;
    int deferred = 0;
    for( const Case &c : cases )
        for( const bool enabled : { true, false } )
            for( const bool queued : { false, true } )
                for( const bool rawFix : { true, false } )
                {
                    Clip clip( 2174, 16200 );
                    const auto make = [&]()
                    {
                        ReceiptSettings r;
                        r.setRawLevelsSource( c.source );
                        r.setRawBlack( c.black );
                        r.setRawWhite( c.white );
                        r.setRawFixesEnabled( rawFix );
                        if( queued ) r.setRawLevelsValidatorVersion( rawlevels::kForcePendingVersion );
                        return r;
                    };
                    rawlevels::Policy policy = rawlevels::importPolicy( enabled );
                    policy.honourQueuedWhenDisabled = true;
                    rawlevels::Policy deferPolicy = policy;
                    deferPolicy.deferClipIo = true;
                    ReceiptSettings withFlag = make();
                    ReceiptSettings without = make();
                    const ResolvedFields before = fieldsOf( withFlag );
                    GuiReads flagged;
                    GuiReads plain;
                    rawlevels::resolveReceiptRawLevels( &withFlag, &clip.video, deferPolicy, flagged.reader(), rawlevels::Clock(), flagged.key() );
                    rawlevels::resolveReceiptRawLevels( &without, &clip.video, policy, plain.reader(), rawlevels::Clock(), plain.key() );
                    ASSERT_EQ( 0, flagged.reads.load() );
                    ASSERT_EQ( 0, flagged.keys.load() );
                    if( plain.reads.load() == 0 && plain.keys.load() == 0 )
                        ASSERT_TRUE( sameFields( fieldsOf( withFlag ), fieldsOf( without ) ) );
                    else
                    {
                        ASSERT_TRUE( sameFields( fieldsOf( withFlag ), before ) );
                        ++deferred;
                    }
                    ++checked;
                }
    std::printf( "    deferred resolve: cases=%d deferred=%d\n", checked, deferred );
    ASSERT_EQ( 56, checked );
    ASSERT_TRUE( deferred > 0 );
}

namespace
{
// r7 (adversary 22a419ce A2): the exact oracle, the index name the native loader writes and reads (video_mlv.c save_mapp /
// load_mapp: memcpy the path, strrchr for its LAST '.', overwrite from there with ".MAPP"); a path with no dot keeps its
// spelling. Then the one normalization the key adds (separators, "." / ".." segments, case on Windows and macOS).
QString oracleIndexKey( const QString &path )
{
    const QByteArray raw = path.toUtf8();
    std::vector<char> buf( static_cast<size_t>( raw.size() ) + 8, 0 );
    std::memcpy( buf.data(), raw.constData(), static_cast<size_t>( raw.size() ) );
    char *dot = std::strrchr( buf.data(), '.' );
    if( dot ) std::memcpy( dot, ".MAPP\0", 6 );
    QString key = QDir::cleanPath( QDir::fromNativeSeparators( QString::fromUtf8( buf.data() ) ) );
#if defined( Q_OS_WIN ) || defined( Q_OS_MACOS )
    key = key.toCaseFolded();
#endif
    return key;
}
}

// r7 (adversary 22a419ce A2, differential against the exact oracle): two paths share a sidecar key exactly when the native
// loader would write one index file for both. 400 generated paths (dotted folders, dot-files, dotless files, "." / ".."
// segments, both separators, drive and root prefixes): every key equals the oracle's, and every one of the 79800 pairs
// agrees. Plus the adversary's two shapes: two dot-files in one folder, and two dotless files in one dotted folder.
TEST(ClipLoadWorker, R7_A2_SidecarKeyIsTheIndexNameTheLoaderWrites)
{
    ASSERT_TRUE( clipload::sidecarStemKey( QStringLiteral( "C:/Clips/! Shoot/.abc" ) )
                 == clipload::sidecarStemKey( QStringLiteral( "C:/Clips/! Shoot/.xyz" ) ) );
    ASSERT_TRUE( clipload::sidecarStemKey( QStringLiteral( "C:/Clips/d.e/f" ) )
                 == clipload::sidecarStemKey( QStringLiteral( "C:/Clips/d.e/g" ) ) );
    ASSERT_TRUE( clipload::sidecarStemKey( QStringLiteral( "C:/Clips/noext" ) )
                 != clipload::sidecarStemKey( QStringLiteral( "C:/Clips/other" ) ) );
    const char *const segments[] = { "a", "B", "a.b", ".x", ".y", "..", ".", "c.d", "f", "! S", "A.B" };
    const char *const prefixes[] = { "", "C:/", "/", "C:\\" };
    std::mt19937 rng( 20261212u );
    std::vector<QString> paths;
    for( int i = 0; i < 400; ++i )
    {
        QString p = QString::fromLatin1( prefixes[rng() % 4] );
        const int n = 1 + static_cast<int>( rng() % 4 );
        for( int s = 0; s < n; ++s )
        {
            if( s ) p += ( rng() % 2 ) ? QLatin1Char( '/' ) : QLatin1Char( '\\' );
            p += QString::fromLatin1( segments[rng() % ( sizeof( segments ) / sizeof( segments[0] ) )] );
        }
        paths.push_back( p );
    }
    int keyMismatches = 0;
    for( const QString &p : paths )
    {
        if( clipload::sidecarStemKey( p ) == oracleIndexKey( p ) ) continue;
        if( ++keyMismatches <= 5 )
            std::printf( "    key mismatch: path=%s key=%s oracle=%s\n", qPrintable( p ), qPrintable( clipload::sidecarStemKey( p ) ),
                         qPrintable( oracleIndexKey( p ) ) );
    }
    int pairs = 0;
    int shared = 0;
    int pairMismatches = 0;
    int relationMismatches = 0;
    for( size_t i = 0; i < paths.size(); ++i )
        for( size_t j = i + 1; j < paths.size(); ++j )
        {
            const bool oracleSame = oracleIndexKey( paths[i] ) == oracleIndexKey( paths[j] );
            const bool keySame = clipload::sidecarStemKey( paths[i] ) == clipload::sidecarStemKey( paths[j] );
            if( oracleSame ) ++shared;
            if( oracleSame != keySame ) ++pairMismatches;
            // r7b: the stalled-file and abandoned-path relation is one file OR one index (spellings of a file still match)
            // r17 (adversary pass 10 A2): after each spelling is made absolute against the working directory
            const QString ai = clipload::absoluteSpelling( paths[i] );
            const QString aj = clipload::absoluteSpelling( paths[j] );
            QString fa = QDir::cleanPath( QDir::fromNativeSeparators( ai ) );
            QString fb = QDir::cleanPath( QDir::fromNativeSeparators( aj ) );
#if defined( Q_OS_WIN ) || defined( Q_OS_MACOS )
            fa = fa.toCaseFolded();
            fb = fb.toCaseFolded();
#endif
            const bool oracleSameAbs = oracleIndexKey( ai ) == oracleIndexKey( aj );
            if( clipload::sameFileOrSidecar( paths[i], paths[j] ) != ( oracleSameAbs || fa == fb ) ) ++relationMismatches;
            ++pairs;
        }
    std::printf( "    sidecar key differential: paths=%d pairs=%d shared=%d keyMismatches=%d pairMismatches=%d\n",
                 static_cast<int>( paths.size() ), pairs, shared, keyMismatches, pairMismatches );
    ASSERT_EQ( 79800, pairs );
    ASSERT_TRUE( shared > 0 );
    ASSERT_EQ( 0, keyMismatches );
    ASSERT_EQ( 0, pairMismatches );
    ASSERT_EQ( 0, relationMismatches );
    clipload::StalledFiles stalled;
    stalled.note( QStringLiteral( "C:/Clips/d.e/f" ), 3 );
    ASSERT_TRUE( stalled.holds( QStringLiteral( "C:/Clips/d.e/./f" ), 3 ) );   // a spelling of the file
    ASSERT_TRUE( stalled.holds( QStringLiteral( "C:/Clips/d.e/g" ), 3 ) );     // shares its index "C:/Clips/d.MAPP"
    ASSERT_FALSE( stalled.holds( QStringLiteral( "C:/Clips/other" ), 3 ) );
}

namespace
{
// r7 (adversary 22a419ce A3): a clock whose next read ON THE WORKER returns the value it holds and then jumps: the worker's
// last clock read before its exchange is early, the exchange itself (and every later read) is late.
struct JumpClock
{
    std::atomic<qint64> now{ 0 };
    std::atomic<qint64> jumpTo{ 0 };
    std::atomic<bool> armed{ false };
    std::mutex m;
    std::thread::id worker;
    void arm( qint64 early, qint64 late )
    {
        {
            std::lock_guard<std::mutex> lock( m );
            worker = std::this_thread::get_id();
        }
        now.store( early, std::memory_order_release );
        jumpTo.store( late, std::memory_order_release );
        armed.store( true, std::memory_order_release );
    }
    clipload::MonoClock fn()
    {
        return [this]() -> qint64
        {
            const qint64 v = now.load( std::memory_order_acquire );
            if( !armed.load( std::memory_order_acquire ) ) return v;
            {
                std::lock_guard<std::mutex> lock( m );
                if( worker != std::this_thread::get_id() ) return v;
            }
            bool expected = true;
            if( armed.compare_exchange_strong( expected, false, std::memory_order_acq_rel ) )
                now.store( jumpTo.load( std::memory_order_acquire ), std::memory_order_release );
            return v;
        };
    }
};
}

// r7 (adversary 22a419ce A3, TIMING-BOUND SWEEP): the worker's last clock read before its exchange reads tPub - 6 ms and the
// exchange lands at tPub. Swept tPub 0..400 ms in 25 ms steps plus 190..210 ms in 1 ms steps (37 points) against a 200 ms
// deadline, fake clock. Oracle: adopted iff tPub < 200; every other point is Stalled (deadline) and its object is freed
// exactly once, nothing reaching the waiter.
TEST(ClipLoadWorker, R7_A3_OnlyAPublicationBeforeTheDeadlineIsAdopted)
{
    constexpr qint64 kDeadline = 200;
    std::set<qint64> points;
    for( qint64 t = 0; t <= 400; t += 25 ) points.insert( t );
    for( qint64 t = 190; t <= 210; ++t ) points.insert( t );
    int n = 0;
    int adopted = 0;
    int mismatches = 0;
    for( const qint64 tPub : points )
    {
        JumpClock clock;
        FreeLog freed;
        Clip clip( 2174, 16200 );
        clipload::ClipLoader loader(
            [&clock, &clip, tPub]( const QString &, int, int *, char * ) -> mlvObject_t *
            {
                clock.arm( tPub - 6, tPub );
                return &clip.video;
            },
            [&freed]( mlvObject_t *obj ) { freed.note( obj ); } );
        loader.setClock( clock.fn() );
        const clipload::Result res = loader.load( job( 1, QStringLiteral( "seam:A3-pub-%1" ).arg( tPub ) ), static_cast<int>( kDeadline ) );
        const bool expectAdopted = tPub < kDeadline;
        ++n;
        if( expectAdopted )
        {
            ++adopted;
            if( !( res.outcome == clipload::Outcome::Adopted && res.object == &clip.video ) ) ++mismatches;
        }
        else
        {
            if( !( res.outcome == clipload::Outcome::Stalled && res.object == nullptr
                   && res.stallReason == clipload::StallReason::Deadline ) )
            {
                ++mismatches;
                std::printf( "    tPub=%lld outcome=%s\n", static_cast<long long>( tPub ), clipload::outcomeName( res.outcome ) );
            }
            if( !pumpUntil( [&]() { return freed.total() == 1; }, 5000 ) ) ++mismatches;
        }
        ASSERT_TRUE( pumpUntil( [&]() { return loader.abandonedRunning() == 0; }, 5000 ) );
        if( res.outcome == clipload::Outcome::Adopted ) ASSERT_EQ( 0, freed.total() );
    }
    std::printf( "    publication sweep: points=%d adopted=%d mismatches=%d\n", n, adopted, mismatches );
    ASSERT_EQ( 37, n );
    ASSERT_EQ( 0, mismatches );
}

// r7 (adversary 22a419ce A8): a recorded frame entry that is empty or of another length supplies no pixels: it is a miss,
// read live, never a replayed hit.
TEST(ClipLoadWorker, R7_A8_AnEmptyOrShortRecordedFrameIsAMiss)
{
    const size_t elems = static_cast<size_t>( kW ) * kH;
    for( const int variant : { 0, 1 } )
    {
        auto data = std::make_shared<clipload::Prefetch>();
        data->frameElems = elems;
        data->frames[0] = makeFrame( 0 );
        if( variant == 0 ) data->frames[1] = std::vector<uint16_t>();
        else data->frames[1] = std::vector<uint16_t>( elems / 2, 7 );
        CountingReader live;
        clipload::Replay replay( data, live.reader(), []() { return QString(); }, elems );
        const rawlevels::FrameReader read = replay.reader();
        std::vector<uint16_t> buf( elems, 0 );
        ASSERT_TRUE( read( 0, buf.data() ) );
        ASSERT_EQ( 1, replay.replayedFrames() );
        ASSERT_TRUE( read( 1, buf.data() ) );
        ASSERT_EQ( 1, replay.replayedFrames() );
        ASSERT_EQ( 1, replay.liveReads() );
        ASSERT_TRUE( replay.missed() );
        ASSERT_TRUE( buf == makeFrame( 1 ) );
    }
}

// r7 (adversary 22a419ce A12): a worker that gives itself up past its deadline is counted among the abandoned workers until
// its cleanup ends. Blocked in its free, it counts 1; with the cap at 1 the next load is Busy without starting a worker.
TEST(ClipLoadWorker, R7_A12_ASelfAbandonedWorkerCountsUntilItsFreeEnds)
{
    FakeClock clock;
    Latch latch;
    LatchReleaser releaseAtEnd{ latch };
    FreeLog freed;
    Clip clip( 2174, 16200 );
    std::atomic<bool> inFree{ false };
    std::atomic<int> opens{ 0 };
    clipload::ClipLoader loader(
        [&clock, &clip, &opens]( const QString &, int, int *, char * ) -> mlvObject_t *
        {
            ++opens;
            clock.now.store( 250, std::memory_order_release );   // the open returns past the 200 ms deadline
            return &clip.video;
        },
        [&inFree, &latch, &freed]( mlvObject_t *obj )
        {
            inFree = true;
            latch.wait();   // the free blocks (a file handle closing on a share)
            freed.note( obj );
        } );
    DrainAtEnd drainAtEnd{ latch, loader };
    loader.setClock( clock.fn() );
    const clipload::Result first = loader.load( job( 1, QStringLiteral( "seam:A12-first" ) ), 200 );
    ASSERT_TRUE( first.outcome == clipload::Outcome::Stalled );
    ASSERT_TRUE( first.stallReason == clipload::StallReason::Deadline );
    ASSERT_TRUE( pumpUntil( [&]() { return inFree.load(); }, 5000 ) );
    ASSERT_EQ( 1, loader.abandonedRunning() );
    loader.setMaxAbandonedRunning( 1 );
    const clipload::Result second = loader.load( job( 2, QStringLiteral( "seam:A12-second" ) ), 200 );
    ASSERT_TRUE( second.outcome == clipload::Outcome::Stalled );
    ASSERT_TRUE( second.stallReason == clipload::StallReason::Busy );
    ASSERT_EQ( 1, opens.load() );
    latch.release();
    ASSERT_TRUE( pumpUntil( [&]() { return freed.total() == 1; }, 5000 ) );
    ASSERT_TRUE( pumpUntil( [&]() { return loader.abandonedRunning() == 0; }, 5000 ) );
}

// r7b (adversary 22a419ce A6): a worker resolve that asks for no key and no frame takes no stat (the recording says ioFree),
// and the GUI replays it without a staleness stat either. Control: a queued Auto-fix reads, so the worker stats twice
// (before, at its first read, and after its last) and the GUI once.
TEST(ClipLoadWorker, R7_A6_AResolveThatReadsNothingTakesNoStat)
{
    QByteArray path = QByteArrayLiteral( "seam:stat" );
    {
        Clip clip( 2174, 16200 );
        clip.video.path = path.data();
        clip.video.filenum = 1;
        CountingReader worker;
        const int statsBefore = clipload::statFingerprintCallsForTesting().load();
        rawlevels::resetClipKeyCountForTesting();
        const auto recording = clipload::prefetchRawLevels( ReceiptSettings(), rawlevels::importPolicy( false ), &clip.video, worker.reader() );
        ASSERT_TRUE( recording != nullptr );
        ASSERT_TRUE( recording->ioFree );
        ASSERT_EQ( 0, worker.calls.load() );
        ASSERT_EQ( 0, rawlevels::clipKeyCountForTesting() );
        ASSERT_EQ( statsBefore, clipload::statFingerprintCallsForTesting().load() );
        ReceiptSettings receipt;
        GuiReads gui;
        std::atomic<int> guiStats{ 0 };
        clipload::resolveWithRecording( &receipt, &clip.video, rawlevels::importPolicy( false ), recording, gui.reader(), gui.key(),
                                        clipload::kStatFingerprintWaitMs,
                                        fakeClockSeams( [&guiStats]( const QString &, int ) { ++guiStats; return QString(); }, &startInline ) );
        ASSERT_EQ( 0, guiStats.load() );
        ASSERT_EQ( 0, gui.reads.load() );
        ASSERT_EQ( 0, gui.keys.load() );
        clip.video.path = nullptr;
    }
    {
        Clip clip( 2174, 16200 );
        clip.video.path = path.data();
        clip.video.filenum = 1;
        CountingReader worker;
        const int statsBefore = clipload::statFingerprintCallsForTesting().load();
        const auto recording = clipload::prefetchRawLevels( queuedReceipt(), rawlevels::importPolicy( true ), &clip.video, worker.reader() );
        ASSERT_TRUE( recording != nullptr );
        ASSERT_FALSE( recording->ioFree );
        ASSERT_TRUE( worker.calls.load() > 0 );
        ASSERT_EQ( statsBefore + 2, clipload::statFingerprintCallsForTesting().load() );
        ReceiptSettings receipt = queuedReceipt();
        GuiReads gui;
        std::atomic<int> guiStats{ 0 };
        const QString print = recording->fingerprint;
        const clipload::RecordedResolve resolved = clipload::resolveWithRecording(
            &receipt, &clip.video, rawlevels::importPolicy( true ), recording, gui.reader(), gui.key(), clipload::kStatFingerprintWaitMs,
            fakeClockSeams( [&guiStats, print]( const QString &, int ) { ++guiStats; return print; }, &startInline ) );
        ASSERT_EQ( 1, guiStats.load() );
        ASSERT_TRUE( resolved.offthread == QStringLiteral( "hit" ) );
        ASSERT_EQ( 0, gui.reads.load() );
        clip.video.path = nullptr;
    }
}

// r7b (adversary 22a419ce A9, TIMING-BOUND SWEEP): the live read that missed is charged to the resolver's budget. The
// recorded clock reads 10 and 40; frame 0 replays, frame 1 misses and its live read takes d ms on a fake clock, swept
// 0..3000 ms in 100 ms steps (31 points). Oracle: the next clock value is 40 + d (before the fix it read 40: the live clock
// started at the next clock call, after the read). Sibling: a live key's time counts the same way (40 + 500).
TEST(ClipLoadWorker, R7_A9_TheLiveReadThatMissedIsChargedToTheBudget)
{
    const size_t elems = static_cast<size_t>( kW ) * kH;
    int points = 0;
    int mismatches = 0;
    for( int d = 0; d <= 3000; d += 100 )
    {
        auto data = std::make_shared<clipload::Prefetch>();
        data->frameElems = elems;
        data->frames[0] = makeFrame( 0 );
        data->clockReads = { 10.0, 40.0 };
        double fake = 1000.0;
        const rawlevels::FrameReader live = [&fake, d]( uint32_t frame, uint16_t *buf ) -> bool
        {
            fake += d;
            const std::vector<uint16_t> px = makeFrame( frame );
            std::copy( px.begin(), px.end(), buf );
            return true;
        };
        clipload::Replay replay( data, live, []() { return QString(); }, elems, [&fake]() { return fake; } );
        const rawlevels::Clock clock = replay.clock();
        const rawlevels::FrameReader read = replay.reader();
        std::vector<uint16_t> buf( elems, 0 );
        ASSERT_TRUE( clock() == 10.0 );
        ASSERT_TRUE( clock() == 40.0 );
        ASSERT_TRUE( read( 0, buf.data() ) );
        ASSERT_TRUE( read( 1, buf.data() ) );
        ASSERT_EQ( 1, replay.liveReads() );
        const double next = clock();
        if( next != 40.0 + d )
        {
            ++mismatches;
            std::printf( "    d=%d next=%.1f\n", d, next );
        }
        ++points;
    }
    std::printf( "    live-read sweep: points=%d mismatches=%d\n", points, mismatches );
    ASSERT_EQ( 31, points );
    ASSERT_EQ( 0, mismatches );
    {
        auto data = std::make_shared<clipload::Prefetch>();
        data->frameElems = elems;
        data->clockReads = { 40.0 };
        double fake = 1000.0;
        clipload::Replay replay( data, rawlevels::FrameReader(), [&fake]() { fake += 500.0; return QStringLiteral( "live-key" ); },
                                 elems, [&fake]() { return fake; } );
        const rawlevels::Clock clock = replay.clock();
        const rawlevels::KeyProvider key = replay.keyProvider();
        ASSERT_TRUE( clock() == 40.0 );
        ASSERT_TRUE( key() == QStringLiteral( "live-key" ) );
        ASSERT_EQ( 1, replay.liveKeys() );
        ASSERT_TRUE( clock() == 540.0 );
    }
}

// r7b (adversary 22a419ce A10): the wake gate closes (as ~QCoreApplication's post routine closes it) while the worker is
// inside the loader. Its publication posts nothing (no delivered wake), the waiter still adopts the object at its own
// check, a direct post through the closed gate is refused, and the next load's open of the gate makes posting work again.
TEST(ClipLoadWorker, R7_A10_AWakeAfterTheGateClosedIsNeverPosted)
{
    Clip clip( 2174, 16200 );
    FreeLog freed;
    clipload::ClipLoader loader(
        [&clip]( const QString &, int, int *, char * ) -> mlvObject_t *
        {
            clipload::closeWakeGate();
            return &clip.video;
        },
        [&freed]( mlvObject_t *obj ) { freed.note( obj ); } );
    const int before = clipload::ClipLoader::deliveredWakeups();
    const clipload::Result res = loader.load( job( 1, QStringLiteral( "seam:A10-gate" ) ), 1000 );
    pumpUntil( []() { return false; }, 100 );   // any late post would be delivered by now
    ASSERT_TRUE( res.outcome == clipload::Outcome::Adopted );
    ASSERT_TRUE( res.object == &clip.video );
    ASSERT_EQ( before, clipload::ClipLoader::deliveredWakeups() );
    ASSERT_EQ( 0, freed.total() );
    QObject *const app = QCoreApplication::instance();
    std::atomic<int> ran{ 0 };
    ASSERT_FALSE( clipload::postThroughWakeGate( app, [&ran]() { ++ran; } ) );
    ASSERT_TRUE( clipload::openWakeGate() == app );
    ASSERT_TRUE( clipload::postThroughWakeGate( app, [&ran]() { ++ran; } ) );
    ASSERT_TRUE( pumpUntil( [&]() { return ran.load() == 1; }, 5000 ) );
}

// r7b (adversary 22a419ce A11): (a) a load already past its deadline when the worker starts runs no pathname query (no
// sidecar key, no open); (b) a split clip's stat asks cancel before every file and stops at the first yes; (c) clipKey asks
// cancel before every sampled payload read, and a cancelled key ends "|h!" (the control key, uncancelled, does not).
TEST(ClipLoadWorker, R7_A11_NoPathnameQueryStartsPastTheDeadlineOrOnceCancelled)
{
    {
        FakeClock clock;
        Clip clip( 2174, 16200 );
        std::atomic<int> sidecarQueries{ 0 };
        std::atomic<int> opens{ 0 };
        clipload::ClipLoader loader(
            [&clip, &opens]( const QString &, int, int *, char * ) -> mlvObject_t * { ++opens; return &clip.video; },
            []( mlvObject_t * ) {} );
        loader.setClock( clock.fn() );
        loader.setSidecarKey( [&sidecarQueries]( const QString &p )
        {
            ++sidecarQueries;
            return clipload::sidecarStemKey( p );
        } );
        const clipload::Result res = loader.load( job( 1, QStringLiteral( "seam:A11-late" ) ), 0 );
        ASSERT_TRUE( res.outcome == clipload::Outcome::Stalled );
        ASSERT_TRUE( pumpUntil( [&]() { return loader.abandonedRunning() == 0; }, 5000 ) );
        pumpUntil( []() { return false; }, 50 );
        ASSERT_EQ( 0, sidecarQueries.load() );
        ASSERT_EQ( 0, opens.load() );
    }
    {
        std::atomic<int> asks{ 0 };
        const QString cut = clipload::statFingerprintOf( QStringLiteral( "seam-a11-chunks.idx" ), 5, [&asks]() { return ++asks >= 2; } );
        ASSERT_TRUE( cut.isEmpty() );
        ASSERT_EQ( 2, asks.load() );
        const QString whole = clipload::statFingerprintOf( QStringLiteral( "seam-a11-chunks.idx" ), 5 );
        ASSERT_EQ( 4, static_cast<int>( whole.count( QLatin1Char( '|' ) ) ) );
    }
    {
        QTemporaryDir dir;
        ASSERT_TRUE( dir.isValid() );
        const QString file = dir.filePath( QStringLiteral( "seam-a11-payload.bin" ) );
        {
            QFile f( file );
            ASSERT_TRUE( f.open( QIODevice::WriteOnly ) );
            f.write( QByteArray( 65536, 'p' ) );
        }
        QByteArray pathBytes = file.toLocal8Bit();
        Clip clip( 2174, 16200 );
        std::vector<frame_index_t> index( 5 );
        for( frame_index_t &e : index )
        {
            e.chunk_num = 0;
            e.frame_offset = 0;
            e.frame_size = 21504;
        }
        clip.video.path = pathBytes.data();
        clip.video.filenum = 1;
        clip.video.video_index = index.data();
        const QString whole = rawlevels::clipKey( &clip.video );
        std::atomic<int> asks{ 0 };
        const QString cut = rawlevels::clipKey( &clip.video, [&asks]() { return ++asks >= 2; } );
        clip.video.video_index = nullptr;
        clip.video.path = nullptr;
        ASSERT_FALSE( whole.endsWith( QStringLiteral( "|h!" ) ) );
        ASSERT_TRUE( cut.endsWith( QStringLiteral( "|h!" ) ) );
        ASSERT_EQ( 2, asks.load() );
    }
}

namespace
{
// r8: a real filesystem link (a file or a folder link), made without elevation.
bool makeLink( const QString &link, const QString &target, bool folder )
{
#ifdef Q_OS_WIN
    QStringList args{ QStringLiteral( "/c" ), QStringLiteral( "mklink" ) };
    if( folder ) args << QStringLiteral( "/J" );
    args << QDir::toNativeSeparators( link ) << QDir::toNativeSeparators( target );
    return QProcess::execute( QStringLiteral( "cmd" ), args ) == 0 && QFileInfo( link ).exists();
#else
    Q_UNUSED( folder );
    return QFile::link( target, link );
#endif
}
}

// r8 (adversary d6f72f9e A2): the native loader names the index from the REQUESTED spelling (its suffix replaced) in the
// requested folder. Real/Take.bin is a file link to Sources/Original.bin, and Alias is a junction to Real: the open of
// Real/Take.bin and the open of Alias/Take.dat both write Real/Take.MAPP. The second open must be refused (Busy) while the
// first, abandoned, may still be in the loader; it never enters the loader. The canonical FILE key alone gave
// Sources/Original.MAPP and Real/Take.MAPP, two different claims.
TEST(ClipLoadWorker, R8_A2_AJunctionAndAFileLinkThatWriteOneIndexAreNeverOpenedTogether)
{
    QTemporaryDir dir;
    ASSERT_TRUE( dir.isValid() );
    const QString root = QDir::fromNativeSeparators( dir.path() );
    ASSERT_TRUE( QDir( root ).mkpath( QStringLiteral( "Real" ) ) );
    ASSERT_TRUE( QDir( root ).mkpath( QStringLiteral( "Sources" ) ) );
    for( const QString &name : { QStringLiteral( "Sources/Original.bin" ), QStringLiteral( "Real/Take.dat" ) } )
    {
        QFile f( root + QLatin1Char( '/' ) + name );
        ASSERT_TRUE( f.open( QIODevice::WriteOnly ) );
        f.write( QByteArray( 64, 'x' ) );
    }
    ASSERT_TRUE( makeLink( root + QStringLiteral( "/Real/Take.bin" ), root + QStringLiteral( "/Sources/Original.bin" ), false ) );
    ASSERT_TRUE( makeLink( root + QStringLiteral( "/Alias" ), root + QStringLiteral( "/Real" ), true ) );
    for( const QString &p : { root + QStringLiteral( "/Real/Take.bin" ), root + QStringLiteral( "/Alias/Take.dat" ) } )
        std::printf( "    keys: path=%s file=%s index=%s\n", qPrintable( p ), qPrintable( clipload::canonicalSidecarKey( p ) ),
                     qPrintable( clipload::canonicalIndexKey( p ) ) );
    Latch latch;
    LatchReleaser releaseAtEnd{ latch };
    Clip clipA( 2174, 16200 );
    Clip clipB( 2174, 16200 );
    std::atomic<int> opens{ 0 };
    clipload::ClipLoader loader(
        [&]( const QString &path, int, int *, char * ) -> mlvObject_t *
        {
            ++opens;
            if( path.endsWith( QStringLiteral( "Take.bin" ) ) ) { latch.wait(); return &clipA.video; }
            return &clipB.video;
        },
        []( mlvObject_t * ) {} );
    DrainAtEnd drainAtEnd{ latch, loader };
    const clipload::Result first = loader.load( job( 1, root + QStringLiteral( "/Real/Take.bin" ) ), 150 );
    ASSERT_TRUE( first.outcome == clipload::Outcome::Stalled );
    ASSERT_EQ( 1, opens.load() );
    const clipload::Result second = loader.load( job( 2, root + QStringLiteral( "/Alias/Take.dat" ) ), 3000 );
    std::printf( "    junction + file link: second=%s stall=%s opens=%d\n", clipload::outcomeName( second.outcome ),
                 clipload::stallReasonName( second.stallReason ), opens.load() );
    ASSERT_TRUE( second.outcome == clipload::Outcome::Stalled );
    ASSERT_TRUE( second.stallReason == clipload::StallReason::Busy );
    ASSERT_EQ( 1, opens.load() );   // the loader was never entered for the second spelling
    latch.release();
    ASSERT_TRUE( pumpUntil( [&]() { return loader.abandonedRunning() == 0; }, 5000 ) );
    // once nothing holds the index, the same open goes through
    const clipload::Result third = loader.load( job( 3, root + QStringLiteral( "/Alias/Take.dat" ) ), 3000 );
    ASSERT_TRUE( third.outcome == clipload::Outcome::Adopted );
}

// r8 (adversary d6f72f9e A6): a key cancelled before it starts runs no pathname query: it is the unreadable marker alone
// (no file name, size or time in it), and the predicate is asked once.
TEST(ClipLoadWorker, R8_A6_AKeyCancelledBeforeItStartsQueriesNoPath)
{
    QTemporaryDir dir;
    ASSERT_TRUE( dir.isValid() );
    const QString file = dir.filePath( QStringLiteral( "seam-a6-base.bin" ) );
    {
        QFile f( file );
        ASSERT_TRUE( f.open( QIODevice::WriteOnly ) );
        f.write( QByteArray( 4321, 'p' ) );
    }
    QByteArray pathBytes = file.toLocal8Bit();
    Clip clip( 2174, 16200 );
    clip.video.path = pathBytes.data();
    clip.video.filenum = 1;
    std::atomic<int> asks{ 0 };
    const QString cut = rawlevels::clipKey( &clip.video, [&asks]() { ++asks; return true; } );
    const QString whole = rawlevels::clipKey( &clip.video );
    clip.video.path = nullptr;
    std::printf( "    cancelled key=%s asks=%d\n", qPrintable( cut ), asks.load() );
    ASSERT_TRUE( whole.contains( QStringLiteral( "4321" ) ) );   // control: the uncancelled key queried the file
    ASSERT_TRUE( cut == QStringLiteral( "|h!" ) );
    ASSERT_EQ( 1, asks.load() );
}

// r8 (adversary d6f72f9e A9): an object the waiter does not adopt (a publication stamped at or past the deadline, or one
// superseded during the wait) is never freed on the waiter's thread: freeing a full open waits for its cache workers, which
// can be stalled in a share read. It is freed on another thread and counted among the abandoned workers until the free ends.
TEST(ClipLoadWorker, R8_A9_AnObjectThatIsNotAdoptedIsFreedOffTheWaiterAndCounted)
{
    for( const int variant : { 0, 1 } )   // 0: published late (stamp 205 ms, deadline 200 ms); 1: superseded
    {
        JumpClock clock;
        Clip clip( 2174, 16200 );
        clipload::ClipLoader *self = nullptr;
        std::atomic<int> frees{ 0 };
        std::atomic<int> countAtFree{ -1 };
        std::atomic<bool> onWaiter{ false };
        const std::thread::id waiter = std::this_thread::get_id();
        clipload::ClipLoader loader(
            [&clock, &clip, variant]( const QString &, int, int *, char * ) -> mlvObject_t *
            {
                if( variant == 0 ) clock.arm( 199, 205 );
                return &clip.video;
            },
            [&]( mlvObject_t * )
            {
                if( std::this_thread::get_id() == waiter ) onWaiter = true;
                countAtFree = self ? self->abandonedRunning() : -1;
                ++frees;
            } );
        self = &loader;
        loader.setClock( clock.fn() );
        const clipload::Result res = loader.load( job( 1, QStringLiteral( "seam:A9-%1" ).arg( variant ) ), 200,
                                                  [variant]() { return variant == 0; } );
        ASSERT_TRUE( res.object == nullptr );
        ASSERT_TRUE( res.outcome == ( variant == 0 ? clipload::Outcome::Stalled : clipload::Outcome::Superseded ) );
        ASSERT_TRUE( pumpUntil( [&]() { return frees.load() == 1; }, 5000 ) );
        ASSERT_TRUE( pumpUntil( [&]() { return loader.abandonedRunning() == 0; }, 5000 ) );
        pumpUntil( []() { return false; }, 30 );
        std::printf( "    variant=%d onWaiter=%d countAtFree=%d frees=%d\n", variant, onWaiter.load() ? 1 : 0, countAtFree.load(), frees.load() );
        ASSERT_FALSE( onWaiter.load() );
        ASSERT_EQ( 1, countAtFree.load() );
        ASSERT_EQ( 1, frees.load() );
    }
}

namespace
{
// r11 (adversary b4b0f82c A2/A4): after arm(), the worker's first clock read (its check right before the exchange) returns
// `early` and moves the clock to `late`; its second read (the stamp right after the exchange) waits on `gate` when
// blockStamp is set (the worker descheduled between its exchange and its stamp), then returns `late`. Reads on any other
// thread return the clock as it is. Held by shared_ptr: the worker can still be inside a read when the row's loop moves on.
struct StampClock
{
    std::atomic<qint64> now{ 0 };
    std::atomic<qint64> late{ 0 };
    std::atomic<int> workerReads{ -1 };   // -1: not armed
    std::atomic<bool> blockStamp{ false };
    std::atomic<bool> stampTaken{ false };
    std::mutex m;
    std::thread::id worker;
    Latch gate;
    void arm( qint64 earlyValue, qint64 lateValue )
    {
        {
            std::lock_guard<std::mutex> lock( m );
            worker = std::this_thread::get_id();
        }
        now.store( earlyValue, std::memory_order_release );
        late.store( lateValue, std::memory_order_release );
        workerReads.store( 0, std::memory_order_release );
    }
};

clipload::MonoClock stampClockFn( const std::shared_ptr<StampClock> &clock )
{
    return [clock]() -> qint64
    {
        if( clock->workerReads.load( std::memory_order_acquire ) < 0 ) return clock->now.load( std::memory_order_acquire );
        {
            std::lock_guard<std::mutex> lock( clock->m );
            if( clock->worker != std::this_thread::get_id() ) return clock->now.load( std::memory_order_acquire );
        }
        const int k = clock->workerReads.fetch_add( 1, std::memory_order_acq_rel );
        if( k == 0 )
        {
            const qint64 v = clock->now.load( std::memory_order_acquire );
            clock->now.store( clock->late.load( std::memory_order_acquire ), std::memory_order_release );
            return v;
        }
        if( k == 1 && clock->blockStamp.load( std::memory_order_acquire ) ) clock->gate.wait();
        const qint64 v = clock->now.load( std::memory_order_acquire );
        if( k == 1 ) clock->stampTaken.store( true, std::memory_order_release );
        return v;
    };
}
}

// r11 (adversary b4b0f82c A2, TIMING-BOUND SWEEP): once the waiter saw Published, its wait for the worker's stamp is
// bounded. The worker's check right before its exchange reads tCheck and the exchange lands at tCheck + 6 ms (the waiter's
// own clock reads tCheck + 6 from then on). Swept tCheck 150..250 ms in 5 ms steps against a 200 ms deadline, with the stamp
// prompt and with the worker descheduled between its exchange and its stamp until a 1500 ms watchdog (42 points). Oracle:
// the load always returns BEFORE the watchdog releases the worker; adopted iff tCheck + 6 < 200 (the waiter's own read after
// seeing Published proves the exchange came before it); every other point is Stalled (deadline) and its object is freed
// exactly once, off the waiter (a publication whose stamp is late or missing proves nothing and is not adopted).
TEST(ClipLoadWorker, R11_A2_TheWaitAfterAPublicationIsBoundedWhenTheStampIsLate)
{
    constexpr qint64 kDeadline = 200;
    int points = 0;
    int adopted = 0;
    int mismatches = 0;
    for( const bool block : { false, true } )
    {
        for( qint64 tCheck = 150; tCheck <= 250; tCheck += 5 )
        {
            auto clock = std::make_shared<StampClock>();
            clock->blockStamp.store( block, std::memory_order_release );
            FreeLog freed;
            Clip clip( 2174, 16200 );
            clipload::ClipLoader loader(
                [clock, &clip, tCheck]( const QString &, int, int *, char * ) -> mlvObject_t *
                {
                    clock->arm( tCheck, tCheck + 6 );
                    return &clip.video;
                },
                [&freed]( mlvObject_t *obj ) { freed.note( obj ); } );
            loader.setClock( stampClockFn( clock ) );
            auto stop = std::make_shared<Latch>();
            auto fired = std::make_shared<std::atomic<bool>>( false );
            std::thread watchdog( [clock, stop, fired]()
            {
                std::unique_lock<std::mutex> lock( stop->m );
                if( !stop->cv.wait_for( lock, std::chrono::milliseconds( 1500 ), [&stop]() { return stop->open; } ) )
                    fired->store( true, std::memory_order_release );
                lock.unlock();
                clock->gate.release();
            } );
            const clipload::Result res = loader.load( job( 1, QStringLiteral( "seam:A2-stamp-%1-%2" ).arg( block ).arg( tCheck ) ),
                                                      static_cast<int>( kDeadline ) );
            const bool bounded = !fired->load( std::memory_order_acquire );
            stop->release();
            watchdog.join();
            const bool expectAdopted = tCheck + 6 < kDeadline;
            ++points;
            bool ok = bounded;
            if( expectAdopted )
            {
                ++adopted;
                ok = ok && res.outcome == clipload::Outcome::Adopted && res.object == &clip.video;
            }
            else
            {
                ok = ok && res.outcome == clipload::Outcome::Stalled && res.object == nullptr
                     && res.stallReason == clipload::StallReason::Deadline;
                if( !pumpUntil( [&]() { return freed.total() == 1; }, 5000 ) ) ok = false;
            }
            if( !ok )
            {
                ++mismatches;
                std::printf( "    A2 block=%d tCheck=%lld bounded=%d outcome=%s stall=%s\n", block ? 1 : 0,
                             static_cast<long long>( tCheck ), bounded ? 1 : 0, clipload::outcomeName( res.outcome ),
                             clipload::stallReasonName( res.stallReason ) );
            }
            // the worker is done with the clock (and this row's clip) before the next point
            if( tCheck < kDeadline ) ASSERT_TRUE( pumpUntil( [&]() { return clock->stampTaken.load(); }, 5000 ) );
            ASSERT_TRUE( pumpUntil( [&]() { return loader.abandonedRunning() == 0; }, 5000 ) );
            if( res.outcome == clipload::Outcome::Adopted ) ASSERT_EQ( 0, freed.total() );
        }
    }
    std::printf( "    stamp-wait sweep: points=%d adopted=%d mismatches=%d\n", points, adopted, mismatches );
    ASSERT_EQ( 42, points );
    ASSERT_EQ( 0, mismatches );
}

// r11 (adversary b4b0f82c A4): the worker publishes at 199 ms and stamps at 200 ms (deadline 200 ms) while the application
// is quitting. r18 (D3): the wait runs no event loop and never reads the quit, so the late publication is judged by the
// stamp alone: not adopted, Stalled (Deadline), its object freed off the waiter; the quit stays pending for the caller.
TEST(ClipLoadWorker, R11_A4_AQuitPendingDuringALatePublicationIsDeadline)
{
    auto clock = std::make_shared<StampClock>();
    Clip clip( 2048, 16200 );
    FreeLog freed;
    clipload::ClipLoader loader(
        [clock, &clip]( const QString &, int, int *, char * ) -> mlvObject_t *
        {
            clock->arm( 199, 200 );
            return &clip.video;
        },
        [&freed]( mlvObject_t *obj ) { freed.note( obj ); } );
    loader.setClock( stampClockFn( clock ) );
    QCoreApplication::exit( 0 );   // pending before the load (the caller pumped it)
    const clipload::Result res = loader.load( job( 1, QStringLiteral( "seam:A4-quit-after-publish" ) ), 200 );
    QTimer::singleShot( 0, []() { QCoreApplication::exit( 0 ); } );   // undo the quit for the rows after this one
    QCoreApplication::exec();
    ASSERT_TRUE( pumpUntil( [&]() { return freed.total() == 1 && loader.abandonedRunning() == 0; }, 5000 ) );
    std::printf( "    quit pending, late publish: outcome=%s stall=%s stamped=%d\n", clipload::outcomeName( res.outcome ),
                 clipload::stallReasonName( res.stallReason ), clock->stampTaken.load() ? 1 : 0 );
    ASSERT_TRUE( res.object == nullptr );
    ASSERT_TRUE( res.outcome == clipload::Outcome::Stalled );
    ASSERT_TRUE( res.stallReason == clipload::StallReason::Deadline );
}

namespace
{
struct R12PostAfterDecision
{
    std::atomic<bool> ran{ false };
    std::atomic<bool> posted{ false };
    std::atomic<int> variant{ 0 };
};
R12PostAfterDecision &r12PostAfterDecision()
{
    static R12PostAfterDecision state;
    return state;
}
}

// r12 (adversary 351d96d2 A1 + A2): once the wait has decided, load() runs no event loop before it returns. An event posted
// after the decision (here while the waiter polls for a missing stamp, a late publication: the worker's check reads 199 ms,
// the exchange 205 ms, deadline 200 ms) is NOT dispatched inside load(): A2, a close request whose save prompt has no
// deadline would hold load() for as long as the prompt stays open; A1, a QCoreApplication::exit(0) dispatched in such a
// nested loop made it return 0 and read "not quitting". Variant 0 posts exit(0) (A1), variant 1 a plain marker (A2).
// r18 (D3): the sleep seam now also paces the wait itself, so the event is posted on its first sleep; the wait dispatches
// nothing either. Oracle: nothing posted during load() ran inside it (it runs from the caller's exec after it).
TEST(ClipLoadWorker, R12_A1_A2_NoEventRunsInsideLoadAfterTheWaitDecided)
{
    for( const int variant : { 0, 1 } )
    {
        auto clock = std::make_shared<StampClock>();
        clock->blockStamp.store( true, std::memory_order_release );
        FreeLog freed;
        Clip clip( 2174, 16200 );
        clipload::ClipLoader loader(
            [clock, &clip]( const QString &, int, int *, char * ) -> mlvObject_t *
            {
                clock->arm( 199, 205 );
                return &clip.video;
            },
            [&freed]( mlvObject_t *obj ) { freed.note( obj ); } );
        loader.setClock( stampClockFn( clock ) );
        // the sleep seam is a plain function pointer: its state lives in r12PostAfterDecision (file scope)
        std::atomic<bool> *const ran = &r12PostAfterDecision().ran;
        std::atomic<bool> *const posted = &r12PostAfterDecision().posted;
        ran->store( false );
        posted->store( false );
        r12PostAfterDecision().variant.store( variant );
        loader.setStampWaitClock( steady_poll::steadyNow, []( steady_poll::Duration span )
        {
            if( !r12PostAfterDecision().posted.exchange( true ) )
            {
                QMetaObject::invokeMethod( QCoreApplication::instance(), []()
                {
                    r12PostAfterDecision().ran.store( true, std::memory_order_release );
                    if( r12PostAfterDecision().variant.load() == 0 ) QCoreApplication::exit( 0 );
                }, Qt::QueuedConnection );
            }
            steady_poll::relativeSleep( span );
        } );
        auto stop = std::make_shared<Latch>();
        std::thread watchdog( [clock, stop]()
        {
            std::unique_lock<std::mutex> lock( stop->m );
            stop->cv.wait_for( lock, std::chrono::milliseconds( 1500 ), [&stop]() { return stop->open; } );
            lock.unlock();
            clock->gate.release();
        } );
        const clipload::Result res = loader.load( job( 1, QStringLiteral( "seam:A1A2-%1" ).arg( variant ) ), 200 );
        const bool ranInside = ran->load( std::memory_order_acquire );
        stop->release();
        watchdog.join();
        // let the posted event run now (variant 0: its exit(0) ends this exec; if it already ran, a fresh one does)
        if( variant == 1 || ranInside ) QTimer::singleShot( 0, []() { QCoreApplication::exit( 0 ); } );
        QCoreApplication::exec();
        ASSERT_TRUE( pumpUntil( [&]() { return clock->stampTaken.load() && loader.abandonedRunning() == 0; }, 5000 ) );
        std::printf( "    variant=%d posted=%d ranInsideLoad=%d outcome=%s stall=%s\n", variant, posted->load() ? 1 : 0,
                     ranInside ? 1 : 0, clipload::outcomeName( res.outcome ), clipload::stallReasonName( res.stallReason ) );
        ASSERT_TRUE( posted->load() );   // control: the event really was posted after the decision, during load()
        ASSERT_TRUE( ran->load() );      // control: and it ran once load() had returned
        ASSERT_FALSE( ranInside );
        ASSERT_TRUE( res.object == nullptr );
        ASSERT_TRUE( res.outcome == clipload::Outcome::Stalled );
        ASSERT_TRUE( res.stallReason == clipload::StallReason::Deadline );
    }
}

// r12 (adversary 351d96d2 A3): the worker's canonical lookups are two filesystem queries (the file's sidecar key, then the
// index it writes). A first query that returns after the deadline, or after the waiter abandoned the job, starts NO second
// query and never the loader. Variant 0: the first query moves the (fake) clock to the deadline before it returns.
// Variant 1: the first query returns only once the waiter has abandoned the job (its real 100 ms deadline fired).
// Oracle: the index query and the opener are never called; the load is Stalled (deadline); nothing stays registered.
TEST(ClipLoadWorker, R12_A3_NoCanonicalQueryStartsAfterTheFirstReturnedLate)
{
    for( const int variant : { 0, 1 } )
    {
        FakeClock clock;
        std::atomic<int> opens{ 0 };
        std::atomic<int> indexQueries{ 0 };
        Clip clip( 2048, 16200 );
        clipload::ClipLoader loader(
            [&opens, &clip]( const QString &, int, int *, char * ) -> mlvObject_t * { ++opens; return &clip.video; },
            []( mlvObject_t * ) {} );
        clipload::ClipLoader *self = &loader;
        if( variant == 0 ) loader.setClock( clock.fn() );
        loader.setSidecarKey( [&clock, self, variant]( const QString &path ) -> QString
        {
            if( variant == 0 ) clock.now.store( 60000, std::memory_order_release );   // returned at the deadline
            else
            {
                // returned after the waiter's abandon (it registers the job's path before its exchange)
                const auto until = std::chrono::steady_clock::now() + std::chrono::seconds( 3 );
                while( self->abandonedRunning() == 0 && std::chrono::steady_clock::now() < until ) std::this_thread::yield();
                std::this_thread::sleep_for( std::chrono::milliseconds( 5 ) );
            }
            return clipload::sidecarStemKey( path );
        } );
        loader.setIndexKey( [&indexQueries]( const QString &path ) -> QString
        {
            ++indexQueries;
            return clipload::fileSpellingKey( path );
        } );
        const clipload::Result res = loader.load( job( 1, QStringLiteral( "seam:A3-%1" ).arg( variant ) ),
                                                  variant == 0 ? 60000 : 100 );
        ASSERT_TRUE( pumpUntil( [&]() { return loader.abandonedRunning() == 0; }, 5000 ) );
        pumpUntil( []() { return false; }, 20 );
        std::printf( "    variant=%d outcome=%s stall=%s indexQueries=%d opens=%d\n", variant, clipload::outcomeName( res.outcome ),
                     clipload::stallReasonName( res.stallReason ), indexQueries.load(), opens.load() );
        ASSERT_TRUE( res.outcome == clipload::Outcome::Stalled );
        ASSERT_TRUE( res.stallReason == clipload::StallReason::Deadline );
        ASSERT_EQ( 0, opens.load() );
        ASSERT_EQ( 0, indexQueries.load() );
    }
}

// r12 (adversary 351d96d2 A3, TIMING-BOUND SWEEP): the first canonical query returns at t (fake clock), swept 100..300 ms in
// 10 ms steps against a 200 ms deadline (21 points). Oracle: t < 200 -> the index query and the opener each run once and
// the open is adopted; t >= 200 -> neither runs and the load is Stalled (deadline). No real sleep decides any point.
TEST(ClipLoadWorker, R12_A3_FirstQueryReturnSweptAcrossTheDeadline)
{
    constexpr qint64 kDeadline = 200;
    int points = 0;
    int mismatches = 0;
    for( qint64 t = 100; t <= 300; t += 10 )
    {
        FakeClock clock;
        std::atomic<int> opens{ 0 };
        std::atomic<int> indexQueries{ 0 };
        Clip clip( 2048, 16200 );
        clipload::ClipLoader loader(
            [&opens, &clip]( const QString &, int, int *, char * ) -> mlvObject_t * { ++opens; return &clip.video; },
            []( mlvObject_t * ) {} );
        loader.setClock( clock.fn() );
        loader.setSidecarKey( [&clock, t]( const QString &path ) -> QString
        {
            clock.now.store( t, std::memory_order_release );
            return clipload::sidecarStemKey( path );
        } );
        loader.setIndexKey( [&indexQueries]( const QString &path ) -> QString
        {
            ++indexQueries;
            return clipload::fileSpellingKey( path );
        } );
        const clipload::Result res = loader.load( job( 1, QStringLiteral( "seam:A3-sweep-%1" ).arg( t ) ),
                                                  static_cast<int>( kDeadline ) );
        ASSERT_TRUE( pumpUntil( [&]() { return loader.abandonedRunning() == 0; }, 5000 ) );
        ++points;
        const bool before = t < kDeadline;
        const bool ok = before ? ( res.outcome == clipload::Outcome::Adopted && opens.load() == 1 && indexQueries.load() == 1 )
                               : ( res.outcome == clipload::Outcome::Stalled && res.stallReason == clipload::StallReason::Deadline
                                   && opens.load() == 0 && indexQueries.load() == 0 );
        if( !ok )
        {
            ++mismatches;
            std::printf( "    A3 sweep t=%lld outcome=%s stall=%s indexQueries=%d opens=%d\n", static_cast<long long>( t ),
                         clipload::outcomeName( res.outcome ), clipload::stallReasonName( res.stallReason ),
                         indexQueries.load(), opens.load() );
        }
    }
    std::printf( "    first-query sweep: points=%d mismatches=%d\n", points, mismatches );
    ASSERT_EQ( 21, points );
    ASSERT_EQ( 0, mismatches );
}

// r15 (adversary P8-A3 / P9-A4): finalPathOf is two filesystem queries on Windows (CreateFileW, then
// GetFinalPathNameByHandleW on the handle). A CreateFileW that returned after the deadline or the abandon starts no second
// query: the start gate is asked between them. Gate closed: the result is empty and the gate was asked. Control: with no
// gate set (every thread but a clip-load worker) the same existing file resolves.
TEST(ClipLoadWorker, R15_P8A3_FinalPathAsksTheStartGateBeforeItsSecondQuery)
{
    QTemporaryDir dir;
    ASSERT_TRUE( dir.isValid() );
    const QString file = dir.filePath( QStringLiteral( "final-path.bin" ) );
    {
        QFile f( file );
        ASSERT_TRUE( f.open( QIODevice::WriteOnly ) );
        f.write( QByteArray( 32, 'f' ) );
    }
    const QString open = clipload::finalPathOf( file );
    std::atomic<int> asks{ 0 };
    clipload::clipOpenStartGate() = [&asks]() { ++asks; return false; };
    const QString gated = clipload::finalPathOf( file );
    clipload::clipOpenStartGate() = nullptr;
    std::printf( "    open=%s gated=%s asks=%d\n", qPrintable( open ), qPrintable( gated ), asks.load() );
    ASSERT_FALSE( open.isEmpty() );   // control: the file resolves with no gate
#ifdef Q_OS_WIN
    ASSERT_TRUE( gated.isEmpty() );
    ASSERT_TRUE( asks.load() >= 1 );
#endif
}

namespace
{
// r15: a hard link (no elevation needed on Windows), so two index names are one physical file.
bool makeHardLink( const QString &link, const QString &target )
{
#ifdef Q_OS_WIN
    const QStringList args{ QStringLiteral( "/c" ), QStringLiteral( "mklink" ), QStringLiteral( "/H" ),
                            QDir::toNativeSeparators( link ), QDir::toNativeSeparators( target ) };
    return QProcess::execute( QStringLiteral( "cmd" ), args ) == 0 && QFileInfo( link ).exists();
#else
    return QProcess::execute( QStringLiteral( "ln" ), { target, link } ) == 0 && QFileInfo( link ).exists();
#endif
}
}

// r15 (adversary P8-A2 / P9-A3): two clips whose index names differ but are ONE physical file (B.MAPP a hard link to
// A.MAPP; a symbolic link to one shared index is the same class) write one index, so their opens must never overlap. The
// canonical keys keep the two index names apart; the claim must also hold the index's physical identity. A is held inside
// the opener (abandoned), then B is loaded with the default keys. Oracle: B is refused Busy and never enters the loader;
// once A is done, B opens. Identity rows: A's and B's identities share a key; a clip with no index file has none.
TEST(ClipLoadWorker, R15_P8A2_TwoIndexNamesOfOnePhysicalFileAreNeverOpenedTogether)
{
    QTemporaryDir dir;
    ASSERT_TRUE( dir.isValid() );
    const QString root = QDir::fromNativeSeparators( dir.path() );
    for( const QString &name : { QStringLiteral( "A.bin" ), QStringLiteral( "B.bin" ), QStringLiteral( "C.bin" ),
                                 QStringLiteral( "A.MAPP" ) } )
    {
        QFile f( root + QLatin1Char( '/' ) + name );
        ASSERT_TRUE( f.open( QIODevice::WriteOnly ) );
        f.write( QByteArray( 64, 'x' ) );
    }
    ASSERT_TRUE( makeHardLink( root + QStringLiteral( "/B.MAPP" ), root + QStringLiteral( "/A.MAPP" ) ) );
    const QString pathA = root + QStringLiteral( "/A.bin" );
    const QString pathB = root + QStringLiteral( "/B.bin" );
    std::printf( "    index keys: A=%s B=%s\n", qPrintable( clipload::canonicalIndexKey( pathA ) ),
                 qPrintable( clipload::canonicalIndexKey( pathB ) ) );
    Latch latch;
    LatchReleaser releaseAtEnd{ latch };
    Clip clipA( 2174, 16200 );
    Clip clipB( 2174, 16200 );
    std::atomic<int> opens{ 0 };
    std::atomic<int> opensA{ 0 };
    clipload::ClipLoader loader(
        [&]( const QString &path, int, int *, char * ) -> mlvObject_t *
        {
            ++opens;
            if( path.endsWith( QStringLiteral( "A.bin" ) ) ) { ++opensA; latch.wait(); return &clipA.video; }
            return &clipB.video;
        },
        []( mlvObject_t * ) {} );
    DrainAtEnd drainAtEnd{ latch, loader };
    const clipload::Result first = stallInsideOpener( loader, job( 1, pathA ), [&]() { return opensA.load(); }, 150 );
    ASSERT_TRUE( first.outcome == clipload::Outcome::Stalled );
    const int opensBefore = opens.load();
    const clipload::Result second = loader.load( job( 2, pathB ), 3000 );
    std::printf( "    one physical index: second=%s stall=%s opens=%d->%d\n", clipload::outcomeName( second.outcome ),
                 clipload::stallReasonName( second.stallReason ), opensBefore, opens.load() );
    ASSERT_TRUE( second.outcome == clipload::Outcome::Stalled );
    ASSERT_TRUE( second.stallReason == clipload::StallReason::Busy );
    ASSERT_EQ( opensBefore, opens.load() );   // B never entered the loader
    latch.release();
    ASSERT_TRUE( pumpUntil( [&]() { return loader.abandonedRunning() == 0; }, 5000 ) );
    const clipload::Result third = loader.load( job( 3, pathB ), 3000 );
    ASSERT_TRUE( third.outcome == clipload::Outcome::Adopted );
}

namespace
{
// r15: rewrites file with `fill` at its own size and sets its modification time back to exactly `mtimeMs`.
bool rewriteKeepingSizeAndTime( const QString &file, char fill, qint64 mtimeMs )
{
    QFile f( file );
    if( !f.open( QIODevice::ReadWrite ) ) return false;
    const qint64 size = f.size();
    if( !f.seek( 0 ) || f.write( QByteArray( static_cast<int>( size ), fill ) ) != size ) return false;
    f.flush();
    return f.setFileTime( QDateTime::fromMSecsSinceEpoch( mtimeMs ), QFileDevice::FileModificationTime );
}
}

// r15 (adversary P8-A1 / P7-A7): a payload rewrite that keeps the size and sets the modification time back (a copy tool
// that preserves times, or a deliberate touch) left statFingerprintOf equal, so a recording of the old payload replayed
// over the new one. Variant 0 rewrites the base file, variant 1 its first chunk. A wall-clock gap of one timestamp tick
// comes first (the change time is what must move). Oracle: the fingerprint differs after either rewrite, while the size
// and modification time read back exactly as before (control).
TEST(ClipLoadWorker, R15_P8A1_ASameSizeSameTimeRewriteChangesTheFingerprint)
{
    constexpr qint64 kMtime = 1500000000000;
    for( const int variant : { 0, 1 } )
    {
        QTemporaryDir dir;
        ASSERT_TRUE( dir.isValid() );
        const QString base = dir.filePath( QStringLiteral( "fp-take.bin" ) );
        const QString chunk = dir.filePath( QStringLiteral( "fp-take.b00" ) );
        for( const QString &file : { base, chunk } )
        {
            QFile f( file );
            ASSERT_TRUE( f.open( QIODevice::WriteOnly ) );
            f.write( QByteArray( 4096, 'a' ) );
            f.close();
            ASSERT_TRUE( f.open( QIODevice::ReadWrite ) );
            ASSERT_TRUE( f.setFileTime( QDateTime::fromMSecsSinceEpoch( kMtime ), QFileDevice::FileModificationTime ) );
        }
        const QString before = clipload::statFingerprintOf( base, 2 );
        pumpUntil( []() { return false; }, 40 );   // one timestamp tick, so the rewrite's change time differs
        const QString target = variant == 0 ? base : chunk;
        ASSERT_TRUE( rewriteKeepingSizeAndTime( target, 'b', kMtime ) );
        const QFileInfo info( target );
        ASSERT_EQ( 4096, static_cast<int>( info.size() ) );                       // control: same size
        ASSERT_TRUE( info.lastModified().toMSecsSinceEpoch() == kMtime );        // control: same modification time
        const QString after = clipload::statFingerprintOf( base, 2 );
        std::printf( "    variant=%d before=%s after=%s\n", variant, qPrintable( before ), qPrintable( after ) );
        ASSERT_FALSE( before.isEmpty() );
        ASSERT_TRUE( before != after );
    }
}

// r16 (adversary P8-A2, identity unit row): physicalIndexKeys of two clips whose index names are one hard-linked file share
// a key; a clip with no index file has none; and with the start gate closed no identity query runs past the first.
TEST(ClipLoadWorker, R16_P8A2_PhysicalIndexKeysOfOneHardLinkedIndexShareAKey)
{
    QTemporaryDir dir;
    ASSERT_TRUE( dir.isValid() );
    const QString root = QDir::fromNativeSeparators( dir.path() );
    for( const QString &name : { QStringLiteral( "A.bin" ), QStringLiteral( "B.bin" ), QStringLiteral( "C.bin" ),
                                 QStringLiteral( "A.MAPP" ) } )
    {
        QFile f( root + QLatin1Char( '/' ) + name );
        ASSERT_TRUE( f.open( QIODevice::WriteOnly ) );
        f.write( QByteArray( 64, 'x' ) );
    }
    ASSERT_TRUE( makeHardLink( root + QStringLiteral( "/B.MAPP" ), root + QStringLiteral( "/A.MAPP" ) ) );
    const QStringList a = clipload::physicalIndexKeys( root + QStringLiteral( "/A.bin" ) );
    const QStringList b = clipload::physicalIndexKeys( root + QStringLiteral( "/B.bin" ) );
    const QStringList c = clipload::physicalIndexKeys( root + QStringLiteral( "/C.bin" ) );
    std::atomic<int> asks{ 0 };
    clipload::clipOpenStartGate() = [&asks]() { ++asks; return false; };
    const QStringList gated = clipload::physicalIndexKeys( root + QStringLiteral( "/A.bin" ) );
    clipload::clipOpenStartGate() = nullptr;
    std::printf( "    A=%s B=%s C=%s gated=%s asks=%d\n", qPrintable( a.join( QLatin1Char( ',' ) ) ),
                 qPrintable( b.join( QLatin1Char( ',' ) ) ), qPrintable( c.join( QLatin1Char( ',' ) ) ),
                 qPrintable( gated.join( QLatin1Char( ',' ) ) ), asks.load() );
    ASSERT_EQ( 1, static_cast<int>( a.size() ) );
    ASSERT_TRUE( a == b );                // one physical file: one identity key
    ASSERT_TRUE( c.isEmpty() );           // no index file, no link: no identity
    ASSERT_TRUE( gated.isEmpty() );       // gate closed: no open query starts
    ASSERT_TRUE( asks.load() >= 1 );
    // a second file with its own index has another identity
    {
        QFile f( root + QStringLiteral( "/C.MAPP" ) );
        ASSERT_TRUE( f.open( QIODevice::WriteOnly ) );
        f.write( QByteArray( 64, 'y' ) );
    }
    const QStringList c2 = clipload::physicalIndexKeys( root + QStringLiteral( "/C.bin" ) );
    ASSERT_EQ( 1, static_cast<int>( c2.size() ) );
    ASSERT_TRUE( c2 != a );
}

// r16 (adversary P8-A2, TIMING-BOUND SWEEP): the identity query added after the index query. Phase 0: the index query
// returns at t; phase 1: the identity query itself returns at t (fake clock). t swept 100..300 ms in 10 ms steps against a
// 200 ms deadline (21 points per phase). Oracle, phase 0: t < 200 -> the identity query and the opener each run once and
// the open is adopted; t >= 200 -> neither runs, Stalled (deadline). Phase 1: the identity query runs once at every point;
// t < 200 -> adopted with one open; t >= 200 -> no open, Stalled (deadline). Nothing stays claimed: a later load of the
// same path is adopted. No real sleep decides any point.
TEST(ClipLoadWorker, R16_P8A2_IdentityQuerySweptAcrossTheDeadline)
{
    constexpr qint64 kDeadline = 200;
    int points = 0;
    int mismatches = 0;
    for( const int phase : { 0, 1 } )
    {
        for( qint64 t = 100; t <= 300; t += 10 )
        {
            FakeClock clock;
            std::atomic<int> opens{ 0 };
            std::atomic<int> identityQueries{ 0 };
            Clip clip( 2048, 16200 );
            clipload::ClipLoader loader(
                [&opens, &clip]( const QString &, int, int *, char * ) -> mlvObject_t * { ++opens; return &clip.video; },
                []( mlvObject_t * ) {} );
            loader.setClock( clock.fn() );
            loader.setSidecarKey( []( const QString &path ) -> QString { return clipload::sidecarStemKey( path ); } );
            loader.setIndexKey( [&clock, t, phase]( const QString &path ) -> QString
            {
                if( phase == 0 ) clock.now.store( t, std::memory_order_release );
                return clipload::fileSpellingKey( path );
            } );
            loader.setIndexIdentity( [&clock, &identityQueries, t, phase]( const QString & ) -> QStringList
            {
                ++identityQueries;
                if( phase == 1 ) clock.now.store( t, std::memory_order_release );
                return QStringList{ QStringLiteral( "id:sweep" ) };
            } );
            const QString path = QStringLiteral( "seam:P8A2-sweep-%1-%2" ).arg( phase ).arg( t );
            const clipload::Result res = loader.load( job( 1, path ), static_cast<int>( kDeadline ) );
            ASSERT_TRUE( pumpUntil( [&]() { return loader.abandonedRunning() == 0; }, 5000 ) );
            ++points;
            const bool before = t < kDeadline;
            const int wantIdentity = phase == 1 ? 1 : ( before ? 1 : 0 );
            const bool ok = identityQueries.load() == wantIdentity
                            && ( before ? ( res.outcome == clipload::Outcome::Adopted && opens.load() == 1 )
                                        : ( res.outcome == clipload::Outcome::Stalled
                                            && res.stallReason == clipload::StallReason::Deadline && opens.load() == 0 ) );
            // nothing stays claimed: the same path (and its identity key) loads again once the clock is reset
            clock.now.store( 0, std::memory_order_release );
            loader.setIndexKey( []( const QString &p ) -> QString { return clipload::fileSpellingKey( p ); } );
            loader.setIndexIdentity( []( const QString & ) -> QStringList { return QStringList{ QStringLiteral( "id:sweep" ) }; } );
            // the first worker unclaims right after its exchange, which the waiter can see before that unclaim: retried
            // (bounded) until the reload is adopted; a key that stays claimed never is
            clipload::Result again;
            bool released = false;
            pumpUntil( [&]()
            {
                if( !released )
                {
                    again = loader.load( job( 2, path ), static_cast<int>( kDeadline ) );
                    released = again.outcome == clipload::Outcome::Adopted;
                }
                return released;
            }, 3000 );
            if( !ok || !released )
            {
                ++mismatches;
                std::printf( "    P8A2 sweep phase=%d t=%lld outcome=%s stall=%s identity=%d opens=%d again=%s\n", phase,
                             static_cast<long long>( t ), clipload::outcomeName( res.outcome ),
                             clipload::stallReasonName( res.stallReason ), identityQueries.load(), opens.load(),
                             clipload::outcomeName( again.outcome ) );
            }
        }
    }
    std::printf( "    identity-query sweep: points=%d mismatches=%d\n", points, mismatches );
    ASSERT_EQ( 42, points );
    ASSERT_EQ( 0, mismatches );
}

namespace
{
// r17: a symbolic link (Windows: Developer Mode allows it unelevated); the target may not exist (a dangling link).
bool makeSymLink( const QString &link, const QString &target )
{
#ifdef Q_OS_WIN
    const QStringList args{ QStringLiteral( "/c" ), QStringLiteral( "mklink" ), QDir::toNativeSeparators( link ),
                            QDir::toNativeSeparators( target ) };
    return QProcess::execute( QStringLiteral( "cmd" ), args ) == 0 && QFileInfo( link ).isSymbolicLink();
#else
    return QProcess::execute( QStringLiteral( "ln" ), { QStringLiteral( "-s" ), target, link } ) == 0
        && QFileInfo( link ).isSymbolicLink();
#endif
}
}

// r17 (adversary pass 10 A1): two clips whose index names are links (A.MAPP -> via-a, B.MAPP -> via-b) to links that both
// name one absent shared.MAPP. The loader writes shared.MAPP through either chain, so the two opens must share a claim key.
// r16 followed one link only (via-a vs via-b) and the absent file has no id: key. Oracle: A's and B's identity keys share a
// key; control: a clip whose index is no link and does not exist has no identity key.
TEST(ClipLoadWorker, R17_A1_DanglingLinkChainsToOneAbsentIndexShareAKey)
{
    QTemporaryDir dir;
    ASSERT_TRUE( dir.isValid() );
    const QString root = QDir::fromNativeSeparators( dir.path() );
    for( const QString &name : { QStringLiteral( "A.bin" ), QStringLiteral( "B.bin" ), QStringLiteral( "C.bin" ) } )
    {
        QFile f( root + QLatin1Char( '/' ) + name );
        ASSERT_TRUE( f.open( QIODevice::WriteOnly ) );
        f.write( QByteArray( 64, 'x' ) );
    }
    ASSERT_TRUE( makeSymLink( root + QStringLiteral( "/via-a" ), QStringLiteral( "shared.MAPP" ) ) );
    ASSERT_TRUE( makeSymLink( root + QStringLiteral( "/via-b" ), QStringLiteral( "shared.MAPP" ) ) );
    ASSERT_TRUE( makeSymLink( root + QStringLiteral( "/A.MAPP" ), QStringLiteral( "via-a" ) ) );
    ASSERT_TRUE( makeSymLink( root + QStringLiteral( "/B.MAPP" ), QStringLiteral( "via-b" ) ) );
    ASSERT_FALSE( QFileInfo::exists( root + QStringLiteral( "/shared.MAPP" ) ) );   // control: the shared index is absent
    const QStringList a = clipload::physicalIndexKeys( root + QStringLiteral( "/A.bin" ) );
    const QStringList b = clipload::physicalIndexKeys( root + QStringLiteral( "/B.bin" ) );
    const QStringList c = clipload::physicalIndexKeys( root + QStringLiteral( "/C.bin" ) );
    bool shared = false;
    for( const QString &k : a )
        if( b.contains( k ) ) shared = true;
    std::printf( "    A=%s B=%s C=%s shared=%d\n", qPrintable( a.join( QLatin1Char( ',' ) ) ),
                 qPrintable( b.join( QLatin1Char( ',' ) ) ), qPrintable( c.join( QLatin1Char( ',' ) ) ), shared ? 1 : 0 );
    ASSERT_TRUE( shared );
    ASSERT_TRUE( c.isEmpty() );
    // the start gate is asked before each link query: closed, no key and no further query
    std::atomic<int> asks{ 0 };
    clipload::clipOpenStartGate() = [&asks]() { ++asks; return false; };
    const QStringList gated = clipload::physicalIndexKeys( root + QStringLiteral( "/A.bin" ) );
    clipload::clipOpenStartGate() = nullptr;
    ASSERT_TRUE( gated.isEmpty() );
    ASSERT_TRUE( asks.load() >= 1 );
}

// r17 (adversary pass 10 A2): StalledFiles kept the absolute spelling, and a session row naming the same file relative to
// the working directory compared unequal, so its pathname probe ran on the stalled file. Lexical: the relative spelling is
// made absolute against the working directory (process state, no filesystem call). Oracle: held; control: another file is not.
TEST(ClipLoadWorker, R17_A2_ARelativeSpellingOfAStalledFileIsHeld)
{
    const QString abs = QDir::currentPath() + QStringLiteral( "/Take17.bin" );
    clipload::StalledFiles stalled;
    stalled.note( abs, 7 );
    const bool rel = stalled.holds( QStringLiteral( "Take17.bin" ), 7 );
    const bool dot = stalled.holds( QStringLiteral( "./Take17.bin" ), 7 );
    const bool sidecar = clipload::sameFileOrSidecar( QStringLiteral( "Take17.dat" ), abs );
    const bool other = stalled.holds( QStringLiteral( "Other17.bin" ), 7 );
    std::printf( "    rel=%d dot=%d sidecar=%d other=%d\n", rel ? 1 : 0, dot ? 1 : 0, sidecar ? 1 : 0, other ? 1 : 0 );
    ASSERT_TRUE( rel );
    ASSERT_TRUE( dot );
    ASSERT_TRUE( sidecar );   // a relative file that writes the same index
    ASSERT_FALSE( other );
}

namespace
{
struct R17StampAfterGrace
{
    std::shared_ptr<StampClock> clock;
    std::atomic<int> calls{ 0 };
    std::atomic<bool> released{ false };
    std::atomic<int> releaseAt{ clipload::kStampGraceMs };   // the grace clock's read on which the stamp is released
    std::atomic<qint64> stampValue{ 199 };                    // the worker's stamp (publishedAt)
    std::atomic<bool> inGrace{ false };                       // r18 (D3): the wait itself has ended
    std::chrono::steady_clock::time_point base = std::chrono::steady_clock::now();
};
R17StampAfterGrace &r17StampAfterGrace()
{
    static R17StampAfterGrace state;
    return state;
}
// The grace poll's fake clock: 1 ms per read. On the read that reaches the cutoff (base + kStampGraceMs), the worker is
// released first and makes its stamp (publishedAt 199), so the poll's last finished() read (taken BEFORE this read) was
// false while the stamp exists when the waiter decides.
// r18 (D3, forced companion): this seam now also paces the wait itself (setStampWaitClock). During the wait it stands
// still (base) until the worker has made its exchange (its second clock read, the blocked stamp); the next read is the
// grace poll's first, read 0, as before r18.
std::chrono::steady_clock::time_point r17StampAfterGraceNow()
{
    R17StampAfterGrace &s = r17StampAfterGrace();
    if( !s.inGrace.load( std::memory_order_acquire ) )
    {
        if( s.clock->workerReads.load( std::memory_order_acquire ) < 2 ) return s.base;
        s.inGrace.store( true, std::memory_order_release );
    }
    const int n = s.calls.fetch_add( 1, std::memory_order_acq_rel );
    if( n >= s.releaseAt.load( std::memory_order_acquire ) && !s.released.exchange( true ) )
    {
        s.clock->now.store( s.stampValue.load( std::memory_order_acquire ), std::memory_order_release );
        s.clock->gate.release();
        const auto until = std::chrono::steady_clock::now() + std::chrono::seconds( 3 );
        while( !s.clock->stampTaken.load( std::memory_order_acquire ) && std::chrono::steady_clock::now() < until )
            std::this_thread::yield();
        for( int i = 0; i < 20000; ++i ) std::this_thread::yield();   // the two stores right after the stamp's read
    }
    return s.base + std::chrono::milliseconds( n );
}
// r18 (D3, forced companion): the grace poll sleeps no real time; the wait's own sleep waits (bounded) until the worker
// has made its exchange, so the wait leaves on the publication, not on a fake clock that ran ahead of a real thread.
void r17NoSleep( steady_poll::Duration )
{
    R17StampAfterGrace &s = r17StampAfterGrace();
    if( s.inGrace.load( std::memory_order_acquire ) ) return;
    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds( 3 );
    while( s.clock->workerReads.load( std::memory_order_acquire ) < 2 && std::chrono::steady_clock::now() < until )
        std::this_thread::yield();
}
}

// r17 (adversary pass 10 A8): the grace wait returned false (no stamp by its cutoff), then the waiter re-read the stamp and
// admitted a publication whose stamp landed after the cutoff. Deadline 200 ms; the worker's check reads 190, its exchange
// 205 (the waiter's read is late, so the grace wait runs), and its stamp is released at the cutoff with publishedAt 199.
// Oracle: the decision is the poll's: not adopted, Stalled (Deadline), the object freed exactly once off the waiter.
TEST(ClipLoadWorker, R17_A8_AStampAfterTheGraceCutoffIsNotAdmitted)
{
    auto clock = std::make_shared<StampClock>();
    clock->blockStamp.store( true, std::memory_order_release );
    r17StampAfterGrace().clock = clock;
    r17StampAfterGrace().calls.store( 0 );
    r17StampAfterGrace().released.store( false );
    r17StampAfterGrace().releaseAt.store( clipload::kStampGraceMs );
    r17StampAfterGrace().stampValue.store( 199 );
    r17StampAfterGrace().inGrace.store( false );
    FreeLog freed;
    Clip clip( 2174, 16200 );
    clipload::ClipLoader loader(
        [clock, &clip]( const QString &, int, int *, char * ) -> mlvObject_t *
        {
            clock->arm( 190, 205 );
            return &clip.video;
        },
        [&freed]( mlvObject_t *obj ) { freed.note( obj ); } );
    loader.setClock( stampClockFn( clock ) );
    loader.setStampWaitClock( &r17StampAfterGraceNow, &r17NoSleep );
    auto stop = std::make_shared<Latch>();
    std::thread watchdog( [clock, stop]()
    {
        std::unique_lock<std::mutex> lock( stop->m );
        stop->cv.wait_for( lock, std::chrono::milliseconds( 1500 ), [&stop]() { return stop->open; } );
        lock.unlock();
        clock->gate.release();
    } );
    const clipload::Result res = loader.load( job( 1, QStringLiteral( "seam:A8-stamp-after-grace" ) ), 200 );
    stop->release();
    watchdog.join();
    pumpUntil( [&]() { return clock->stampTaken.load() && loader.abandonedRunning() == 0; }, 5000 );
    std::printf( "    released=%d pollReads=%d outcome=%s stall=%s object=%d freed=%d\n",
                 r17StampAfterGrace().released.load() ? 1 : 0, r17StampAfterGrace().calls.load(),
                 clipload::outcomeName( res.outcome ), clipload::stallReasonName( res.stallReason ),
                 res.object ? 1 : 0, freed.total() );
    ASSERT_TRUE( r17StampAfterGrace().released.load() );   // control: the stamp was released at the grace cutoff
    ASSERT_TRUE( res.object == nullptr );
    ASSERT_TRUE( res.outcome == clipload::Outcome::Stalled );
    ASSERT_TRUE( res.stallReason == clipload::StallReason::Deadline );
    ASSERT_EQ( 1, freed.total() );
    r17StampAfterGrace().clock.reset();
}

// r17 (adversary pass 10 A8, TIMING-BOUND SWEEP): the stamp grace wait, every timing input swept across its bound. The
// grace clock is fake (1 ms per read; read 0 fixes the cutoff at +kStampGraceMs, no real sleep). The stamp is released on
// read r, r = 0..60 (the cutoff is read 50), with publishedAt 199 (before the 200 ms deadline) and 200 (at it): 122 points.
// The poll reads finished() BEFORE the clock, so a stamp released on read r is seen with read r+1. Oracle: adopted iff that
// read is at or before the cutoff (r + 1 <= kStampGraceMs) and publishedAt < 200; otherwise Stalled (Deadline), no object.
// A stamp never released inside the poll (r > 50) is released after load() returned (the watchdog stop).
TEST(ClipLoadWorker, R17_A8_StampReleaseSweptAcrossTheGraceCutoff)
{
    int points = 0;
    int mismatches = 0;
    for( const qint64 stampValue : { qint64( 199 ), qint64( 200 ) } )
    {
        for( int r = 0; r <= 60; ++r )
        {
            auto clock = std::make_shared<StampClock>();
            clock->blockStamp.store( true, std::memory_order_release );
            r17StampAfterGrace().clock = clock;
            r17StampAfterGrace().calls.store( 0 );
            r17StampAfterGrace().released.store( false );
            r17StampAfterGrace().releaseAt.store( r );
            r17StampAfterGrace().stampValue.store( stampValue );
            r17StampAfterGrace().inGrace.store( false );
            Clip clip( 2174, 16200 );
            clipload::ClipLoader loader(
                [clock, &clip]( const QString &, int, int *, char * ) -> mlvObject_t *
                {
                    clock->arm( 190, 205 );
                    return &clip.video;
                },
                []( mlvObject_t * ) {} );
            loader.setClock( stampClockFn( clock ) );
            loader.setStampWaitClock( &r17StampAfterGraceNow, &r17NoSleep );
            auto stop = std::make_shared<Latch>();
            std::thread watchdog( [clock, stop]()
            {
                std::unique_lock<std::mutex> lock( stop->m );
                stop->cv.wait_for( lock, std::chrono::milliseconds( 1500 ), [&stop]() { return stop->open; } );
                lock.unlock();
                clock->gate.release();
            } );
            const clipload::Result res = loader.load( job( 1, QStringLiteral( "seam:A8-sweep" ) ), 200 );
            stop->release();
            watchdog.join();
            pumpUntil( [&]() { return clock->stampTaken.load() && loader.abandonedRunning() == 0; }, 5000 );
            const bool adopted = res.outcome == clipload::Outcome::Adopted && res.object != nullptr;
            const bool expect = r + 1 <= clipload::kStampGraceMs && stampValue < 200;
            const bool refusedRight = adopted || ( res.object == nullptr && res.outcome == clipload::Outcome::Stalled
                                                   && res.stallReason == clipload::StallReason::Deadline );
            if( adopted != expect || !refusedRight )
            {
                ++mismatches;
                std::printf( "    A8 sweep stamp=%lld release=%d outcome=%s stall=%s expectAdopted=%d\n",
                             static_cast<long long>( stampValue ), r, clipload::outcomeName( res.outcome ),
                             clipload::stallReasonName( res.stallReason ), expect ? 1 : 0 );
            }
            ++points;
        }
    }
    r17StampAfterGrace().clock.reset();
    std::printf( "    stamp-grace sweep: points=%d mismatches=%d\n", points, mismatches );
    ASSERT_EQ( 122, points );
    ASSERT_EQ( 0, mismatches );
}

// r17 (adversary pass 10 A9): an allocation failure in the worker's preparatory queries (finalPathOf's buffer, the key
// lists, the claim) escaped the thread entry and terminated the process. Here the identity query throws std::bad_alloc.
// Oracle: the load returns Stalled with no object, nothing was opened, and the same file opens on the next load (no
// abandoned registration or claim leaked).
TEST(ClipLoadWorker, R17_A9_AnAllocationFailureInTheWorkersPreparationIsARefusal)
{
    Clip clip( 2048, 16200 );
    std::atomic<int> opens{ 0 };
    std::atomic<bool> fail{ true };
    clipload::ClipLoader loader(
        [&]( const QString &, int, int *, char * ) -> mlvObject_t *
        {
            ++opens;
            return &clip.video;
        },
        []( mlvObject_t * ) {} );
    loader.setIndexIdentity( [&fail]( const QString & ) -> QStringList
    {
        if( fail.load() ) throw std::bad_alloc();
        return QStringList();
    } );
    const clipload::Result res = loader.load( job( 1, QStringLiteral( "seam:A9-bad-alloc" ) ), 2000 );
    pumpUntil( [&]() { return loader.abandonedRunning() == 0; }, 5000 );
    fail.store( false );
    const clipload::Result again = loader.load( job( 2, QStringLiteral( "seam:A9-bad-alloc" ) ), 2000 );
    std::printf( "    res=%s/%s opens=%d again=%s\n", clipload::outcomeName( res.outcome ),
                 clipload::stallReasonName( res.stallReason ), opens.load(), clipload::outcomeName( again.outcome ) );
    ASSERT_TRUE( res.object == nullptr );
    ASSERT_TRUE( res.outcome == clipload::Outcome::Stalled );
    ASSERT_EQ( 1, opens.load() );   // only the second load reached the loader
    ASSERT_TRUE( again.outcome == clipload::Outcome::Adopted );
}

// r17 (adversary pass 10 A9 sibling, ClipLoadWorker.h:303): the detached stat body let an exception of its query escape
// the thread. The start seam runs the work on a real thread and records an escape. Oracle: nothing escapes, the stat is
// unverified (TimedOut, never Answered), and its slot is returned.
TEST(ClipLoadWorker, R17_A9_AStatQueryThatThrowsNeverEscapesItsThread)
{
    std::atomic<bool> escaped{ false };
    const int before = clipload::statThreadsRunning().load();
    const clipload::StartFn onThread = [&escaped]( const std::function<void()> &work )
    {
        std::thread t( [&escaped, work]()
        {
            try { work(); }
            catch( ... ) { escaped.store( true ); }
        } );
        t.join();
    };
    clipload::StatSeams seams = fakeClockSeams( clipload::StatFn(), onThread );
    seams.statCancellable = []( const QString &, int, const std::function<bool()> & ) -> QString
    {
        throw std::bad_alloc();
    };
    clipload::StatOutcome outcome = clipload::StatOutcome::Answered;
    const QString print = clipload::statFingerprintChecked( QStringLiteral( "seam:stat-throws" ), 1,
                                                            clipload::kStatFingerprintWaitMs, &outcome, seams );
    const int after = clipload::statThreadsRunning().load();
    std::printf( "    escaped=%d outcome=%s before=%d after=%d\n", escaped.load() ? 1 : 0,
                 qPrintable( clipload::statOutcomeReason( outcome ) ), before, after );
    ASSERT_FALSE( escaped.load() );
    ASSERT_TRUE( print.isEmpty() );
    ASSERT_TRUE( outcome != clipload::StatOutcome::Answered );
    ASSERT_EQ( before, after );
}

namespace
{
// r18 (D1): prefetchRawLevels with the worker's key provider replaced (the r18 test seam), when the header has it. A header
// without the seam keys the clip itself (no cost under the fake clock); *seam says which one ran.
template <typename KeyFn>
auto prefetchWithKeySeam( int, const ReceiptSettings &receipt, const rawlevels::Policy &policy, mlvObject_t *obj,
                          const rawlevels::FrameReader &live, const clipload::MonoClock &clock, const KeyFn &key, bool *seam )
    -> decltype( clipload::prefetchRawLevels( receipt, policy, obj, live, std::function<bool()>(), clock, key ) )
{
    *seam = true;
    return clipload::prefetchRawLevels( receipt, policy, obj, live, std::function<bool()>(), clock, key );
}
template <typename KeyFn>
std::shared_ptr<clipload::Prefetch> prefetchWithKeySeam( long, const ReceiptSettings &receipt, const rawlevels::Policy &policy,
                                                         mlvObject_t *obj, const rawlevels::FrameReader &live,
                                                         const clipload::MonoClock &clock, const KeyFn &, bool *seam )
{
    *seam = false;
    return clipload::prefetchRawLevels( receipt, policy, obj, live, std::function<bool()>(), clock );
}

// r18 (D1): one point of the frame-admission contract under a fake clock (no real sleep). The key costs keyCostMs and every
// frame read frameCostMs. Control: the base GUI shape, a live resolve whose reader is wrapped in MainWindow's admission rule
// (budget started before the first key; at or past rawlevels::kBudgetMs no read starts and the frame is refused). Subject:
// the worker's prefetchRawLevels under the same clock, replayed through resolveReceiptRawLevels as W14 does.
struct D1Point
{
    ResolvedFields control;
    ResolvedFields replay;
    int controlAsked = 0;        // frames the control's resolver asked for
    int workerLiveReads = 0;     // reads the worker's live reader started
    int replayLiveReads = 0;     // reads the replay sent live
    size_t unreadable = 0;
    size_t recorded = 0;
    bool seam = false;
    bool hadPrefetch = false;
};

D1Point runD1Point( qint64 keyCostMs, qint64 frameCostMs )
{
    const rawlevels::Policy policy = rawlevels::importPolicy( true );
    const QString kKey = QStringLiteral( "K-D1" );
    D1Point out;
    {
        Clip clip( 2174, 16200 );
        auto fake = std::make_shared<std::atomic<qint64>>( 0 );
        const qint64 budgetStart = fake->load();   // budget.restart(): after the stat, before the resolver's first key
        auto asked = std::make_shared<int>( 0 );
        const rawlevels::FrameReader admitted = [fake, budgetStart, asked, frameCostMs]( uint32_t frame, uint16_t *buf ) -> bool
        {
            ++*asked;
            if( static_cast<double>( fake->load() - budgetStart ) >= rawlevels::kBudgetMs ) return false;   // no read starts
            *fake += frameCostMs;
            const std::vector<uint16_t> px = makeFrame( frame );
            std::copy( px.begin(), px.end(), buf );
            return true;
        };
        ReceiptSettings r = queuedReceipt();
        rawlevels::resolveReceiptRawLevels( &r, &clip.video, policy, admitted,
                                            [fake]() { return static_cast<double>( fake->load() ); },
                                            [fake, keyCostMs, kKey]() { *fake += keyCostMs; return kKey; } );
        out.control = fieldsOf( r );
        out.controlAsked = *asked;
    }
    {
        Clip clip( 2174, 16200 );
        auto fake = std::make_shared<std::atomic<qint64>>( 0 );
        auto workerLive = std::make_shared<int>( 0 );
        const rawlevels::FrameReader live = [fake, workerLive, frameCostMs]( uint32_t frame, uint16_t *buf ) -> bool
        {
            ++*workerLive;
            *fake += frameCostMs;
            const std::vector<uint16_t> px = makeFrame( frame );
            std::copy( px.begin(), px.end(), buf );
            return true;
        };
        const std::function<QString()> key = [fake, keyCostMs, kKey]() { *fake += keyCostMs; return kKey; };
        const clipload::MonoClock clock = [fake]() { return fake->load(); };
        const std::shared_ptr<clipload::Prefetch> prefetch =
            prefetchWithKeySeam( 0, queuedReceipt(), policy, &clip.video, live, clock, key, &out.seam );
        out.workerLiveReads = *workerLive;
        out.hadPrefetch = prefetch != nullptr;
        if( prefetch )
        {
            out.unreadable = prefetch->unreadable.size();
            out.recorded = prefetch->frames.size();
        }
        CountingReader liveReader;
        ReceiptSettings r = queuedReceipt();
        clipload::Replay replay( prefetch, liveReader.reader(), [kKey]() { return kKey; } );
        rawlevels::resolveReceiptRawLevels( &r, &clip.video, policy, replay.reader(), replay.clock(), replay.keyProvider() );
        out.replay = fieldsOf( r );
        out.replayLiveReads = liveReader.calls.load();
    }
    return out;
}
}

// r18 (D1 = pass-10 A4 / pass-12 A5): MainWindow::resolveRawLevelsForReceipt starts its frame-admission budget before the
// resolver's first key, and once 2000 ms have elapsed its reader starts no read and refuses the frame. The worker's recording
// must make the same refusal, so the replay hands the resolver the same false. Here the first key costs 2100 ms (fake clock)
// and frame reads cost nothing. Oracle: the replay's fields equal the admission-wrapped live control (which abstains and
// keeps the queued Auto-fix); the recording holds every sampled frame as unreadable; the worker's live reader never ran.
TEST(ClipLoadWorker, R18_D1_AKeyPastTheAdmissionBudgetRefusesEveryRecordedFrame)
{
    const D1Point p = runD1Point( 2100, 0 );
    std::printf( "    seam=%d control version=%d verdict=%s asked=%d | replay version=%d verdict=%s workerLive=%d unreadable=%d "
                 "recorded=%d replayLive=%d same=%d\n",
                 p.seam ? 1 : 0, p.control.validatorVersion, qPrintable( p.control.verdict ), p.controlAsked,
                 p.replay.validatorVersion, qPrintable( p.replay.verdict ), p.workerLiveReads, static_cast<int>( p.unreadable ),
                 static_cast<int>( p.recorded ), p.replayLiveReads, sameFields( p.control, p.replay ) ? 1 : 0 );
    ASSERT_EQ( rawlevels::kForcePendingVersion, p.control.validatorVersion );   // control: the base abstains, queue kept
    ASSERT_TRUE( p.controlAsked > 0 );
    ASSERT_TRUE( p.hadPrefetch );
    ASSERT_TRUE( sameFields( p.control, p.replay ) );
    ASSERT_EQ( static_cast<size_t>( p.controlAsked ), p.unreadable );   // every sampled frame refused
    ASSERT_EQ( static_cast<size_t>( 0 ), p.recorded );
    ASSERT_EQ( 0, p.workerLiveReads );
    ASSERT_EQ( 0, p.replayLiveReads );
}

// r18 (D2 = pass-10 A5 / pass-12 A6, CONTRACT PIN: passes on a5cda719 by design). The staleness stat is a heuristic, not a
// lock; what keeps its window harmless is point (4): a replayed stamp names the RECORDED key, the key of the bytes that were
// measured, so the next validated open whose live key differs measures again. Oracle: the replay stamps "K1"; resolved
// live with key "K1" the stamp is reused (control, no read); resolved live with key "K2" it is measured again.
TEST(ClipLoadWorker, R18_D2_AReplayedStampNamesTheRecordedKey)
{
    const rawlevels::Policy policy = rawlevels::importPolicy( true );
    Clip clip( 2174, 16200 );
    auto prefetch = std::make_shared<clipload::Prefetch>();
    prefetch->keys = { QStringLiteral( "K1" ), QStringLiteral( "K1" ) };
    prefetch->frameElems = static_cast<size_t>( kW ) * kH;
    for( uint32_t f = 0; f < static_cast<uint32_t>( clip.video.frames ); ++f ) prefetch->frames[f] = makeFrame( f );
    CountingReader missReader;
    ReceiptSettings receipt = queuedReceipt();
    clipload::Replay replay( prefetch, missReader.reader(), []() { return QStringLiteral( "K-live" ); } );
    const rawlevels::Resolution first = rawlevels::resolveReceiptRawLevels( &receipt, &clip.video, policy, replay.reader(),
                                                                           replay.clock(), replay.keyProvider() );
    const QString stampedKey = receipt.rawLevelsClipKey();
    ReceiptSettings same = receipt;
    CountingReader sameReader;
    const rawlevels::Resolution reused = rawlevels::resolveReceiptRawLevels( &same, &clip.video, policy, sameReader.reader(),
                                                                            rawlevels::Clock(), []() { return QStringLiteral( "K1" ); } );
    ReceiptSettings changed = receipt;
    CountingReader liveReader;
    const rawlevels::Resolution again = rawlevels::resolveReceiptRawLevels( &changed, &clip.video, policy, liveReader.reader(),
                                                                           rawlevels::Clock(), []() { return QStringLiteral( "K2" ); } );
    std::printf( "    first=%s missed=%d stamp=%s version=%d | K1: %s reads=%d | K2: %s measured=%d reads=%d stamp=%s\n",
                 qPrintable( first.action ), replay.missed() ? 1 : 0, qPrintable( stampedKey ), receipt.rawLevelsValidatorVersion(),
                 qPrintable( reused.action ), sameReader.calls.load(), qPrintable( again.action ), again.measured ? 1 : 0,
                 liveReader.calls.load(), qPrintable( changed.rawLevelsClipKey() ) );
    ASSERT_FALSE( replay.missed() );   // control: the whole resolve was served from the recording
    ASSERT_EQ( 0, missReader.calls.load() );
    ASSERT_TRUE( stampedKey == QStringLiteral( "K1" ) );
    ASSERT_EQ( rawlevels::kValidatorVersion, receipt.rawLevelsValidatorVersion() );
    ASSERT_FALSE( reused.measured );   // control: the same key reuses the stamp
    ASSERT_EQ( 0, sameReader.calls.load() );
    ASSERT_TRUE( again.measured );     // another key measures again, never reuses the stamp
    ASSERT_TRUE( liveReader.calls.load() > 0 );
    ASSERT_TRUE( changed.rawLevelsClipKey() == QStringLiteral( "K2" ) );
}

// r18 (D3 = pass-10 A6 / pass-12 A3): a timer that falls due while load() waits. When the wait dispatched it, its nested
// loop (a modal stands in for it, 700 ms) held load() past its 200 ms deadline. Oracle: the timer has not run when load()
// returns, the load is Stalled (deadline) and returns before 700 ms; it runs afterwards, from the caller's own pump.
TEST(ClipLoadWorker, R18_D3_ATimerDueDuringTheWaitIsNotRunInsideLoad)
{
    Latch latch;
    LatchReleaser releaseAtEnd{ latch };
    Clip clip( 2048, 16200 );
    clipload::ClipLoader loader(
        [&]( const QString &, int, int *, char * ) -> mlvObject_t * { latch.wait(); return &clip.video; },
        []( mlvObject_t * ) {} );
    DrainAtEnd drainAtEnd{ latch, loader };
    auto ran = std::make_shared<std::atomic<int>>( 0 );
    QTimer::singleShot( 20, [ran]()
    {
        ran->fetch_add( 1 );
        QEventLoop modal;
        QTimer::singleShot( 700, &modal, &QEventLoop::quit );
        modal.exec();
    } );
    QElapsedTimer t;
    t.start();
    const clipload::Result res = loader.load( job( 1, QStringLiteral( "seam:D3-timer" ) ), 200 );
    const qint64 elapsedMs = t.elapsed();
    const int ranInside = ran->load();
    latch.release();
    ASSERT_TRUE( pumpUntil( [&]() { return loader.abandonedRunning() == 0 && ran->load() == 1; }, 10000 ) );
    std::printf( "    ranInside=%d elapsedMs=%lld outcome=%s stall=%s ranAfter=%d\n", ranInside, static_cast<long long>( elapsedMs ),
                 clipload::outcomeName( res.outcome ), clipload::stallReasonName( res.stallReason ), ran->load() );
    ASSERT_EQ( 0, ranInside );
    ASSERT_TRUE( res.outcome == clipload::Outcome::Stalled );
    ASSERT_TRUE( res.stallReason == clipload::StallReason::Deadline );
    ASSERT_TRUE( elapsedMs < 700 );
}

// r18 (D3, pass-12 A10 at the loader seam): a queued call posted before load() (a drop or an OLE message stands in for it)
// is not delivered inside load(). Oracle: not delivered at return, the load is Adopted, delivered by the caller's next pump.
TEST(ClipLoadWorker, R18_D3_AQueuedCallPostedBeforeLoadIsNotDeliveredInsideLoad)
{
    Clip clip( 2048, 16200 );
    clipload::ClipLoader loader( [&]( const QString &, int, int *, char * ) -> mlvObject_t * { return &clip.video; },
                                 []( mlvObject_t * ) {} );
    auto delivered = std::make_shared<std::atomic<int>>( 0 );
    QMetaObject::invokeMethod( QCoreApplication::instance(), [delivered]() { delivered->fetch_add( 1 ); }, Qt::QueuedConnection );
    const clipload::Result res = loader.load( job( 1, QStringLiteral( "seam:D3-queued" ) ), 5000 );
    const int atReturn = delivered->load();
    QCoreApplication::processEvents();
    pumpUntil( [&]() { return loader.abandonedRunning() == 0; }, 5000 );
    std::printf( "    atReturn=%d afterPump=%d outcome=%s stall=%s\n", atReturn, delivered->load(),
                 clipload::outcomeName( res.outcome ), clipload::stallReasonName( res.stallReason ) );
    ASSERT_EQ( 0, atReturn );
    ASSERT_TRUE( res.outcome == clipload::Outcome::Adopted && res.object == &clip.video );
    ASSERT_EQ( 1, delivered->load() );
}

// r18 (D3, pass-12 A2): a quit that is pending before load() (the caller pumped it). With no event loop in the wait,
// nothing swallows it: the load is Adopted, as fork/master's synchronous open adopted, and the quit is still pending for the
// caller's own loop (a following exec returns at once).
TEST(ClipLoadWorker, R18_D3_AQuitPendingBeforeLoadIsLeftToTheCallersLoop)
{
    Clip clip( 2048, 16200 );
    clipload::ClipLoader loader( [&]( const QString &, int, int *, char * ) -> mlvObject_t * { return &clip.video; },
                                 []( mlvObject_t * ) {} );
    QCoreApplication::exit( 0 );
    const clipload::Result res = loader.load( job( 1, QStringLiteral( "seam:D3-quit-pending" ) ), 5000 );
    int rc = 0;
    qint64 probeMs = 0;
    {
        QEventLoop probe;
        QTimer guard;
        guard.setSingleShot( true );
        QObject::connect( &guard, &QTimer::timeout, &probe, [&probe]() { probe.exit( 7 ); } );
        guard.start( 2000 );
        QElapsedTimer t;
        t.start();
        rc = probe.exec();
        probeMs = t.elapsed();
    }
    QTimer::singleShot( 0, []() { QCoreApplication::exit( 0 ); } );   // undo the quit for the rows after this one
    QCoreApplication::exec();
    pumpUntil( [&]() { return loader.abandonedRunning() == 0; }, 5000 );
    std::printf( "    outcome=%s stall=%s probeRc=%d probeMs=%lld\n", clipload::outcomeName( res.outcome ),
                 clipload::stallReasonName( res.stallReason ), rc, static_cast<long long>( probeMs ) );
    ASSERT_TRUE( res.outcome == clipload::Outcome::Adopted && res.object == &clip.video );
    ASSERT_TRUE( rc != 7 );            // the caller's loop saw the pending quit and returned at once
    ASSERT_TRUE( probeMs < 1000 );
}

namespace
{
// r18 (D4): a directory alias (Windows: a junction, which needs no privilege; elsewhere a symbolic link).
bool makeDirAlias( const QString &alias, const QString &target )
{
#ifdef Q_OS_WIN
    const QStringList args{ QStringLiteral( "/c" ), QStringLiteral( "mklink" ), QStringLiteral( "/J" ),
                            QDir::toNativeSeparators( alias ), QDir::toNativeSeparators( target ) };
    return QProcess::execute( QStringLiteral( "cmd" ), args ) == 0 && QFileInfo( alias ).isDir();
#else
    return QProcess::execute( QStringLiteral( "ln" ), { QStringLiteral( "-s" ), target, alias } ) == 0 && QFileInfo( alias ).isDir();
#endif
}
}

// r18 (D4 = pass-12 A1): A.MAPP links to <root>/Alias/shared.MAPP and B.MAPP to <root>/Real/shared.MAPP, with Alias a
// directory alias of Real and shared.MAPP absent. The loader writes one file through either link, so the two opens must
// share a claim key; r17 keyed the chain's end by its spelling (alias/... vs real/...). Oracle: A and B share a key; a
// closed start gate still yields no key.
TEST(ClipLoadWorker, R18_D4_ADirectoryAliasInTheChainToOneAbsentIndexSharesAKey)
{
    QTemporaryDir dir;
    ASSERT_TRUE( dir.isValid() );
    const QString root = QDir::fromNativeSeparators( dir.path() );
    ASSERT_TRUE( QDir( root ).mkdir( QStringLiteral( "Real" ) ) );
    ASSERT_TRUE( makeDirAlias( root + QStringLiteral( "/Alias" ), root + QStringLiteral( "/Real" ) ) );
    for( const QString &name : { QStringLiteral( "A.bin" ), QStringLiteral( "B.bin" ) } )
    {
        QFile f( root + QLatin1Char( '/' ) + name );
        ASSERT_TRUE( f.open( QIODevice::WriteOnly ) );
        f.write( QByteArray( 64, 'x' ) );
    }
    ASSERT_TRUE( makeSymLink( root + QStringLiteral( "/A.MAPP" ), root + QStringLiteral( "/Alias/shared.MAPP" ) ) );
    ASSERT_TRUE( makeSymLink( root + QStringLiteral( "/B.MAPP" ), root + QStringLiteral( "/Real/shared.MAPP" ) ) );
    ASSERT_FALSE( QFileInfo::exists( root + QStringLiteral( "/Real/shared.MAPP" ) ) );   // control: the shared index is absent
    const QStringList a = clipload::physicalIndexKeys( root + QStringLiteral( "/A.bin" ) );
    const QStringList b = clipload::physicalIndexKeys( root + QStringLiteral( "/B.bin" ) );
    bool shared = false;
    for( const QString &k : a )
        if( b.contains( k ) ) shared = true;
    std::printf( "    A=%s B=%s shared=%d\n", qPrintable( a.join( QLatin1Char( ',' ) ) ), qPrintable( b.join( QLatin1Char( ',' ) ) ),
                 shared ? 1 : 0 );
    ASSERT_TRUE( shared );
    std::atomic<int> asks{ 0 };
    clipload::clipOpenStartGate() = [&asks]() { ++asks; return false; };
    const QStringList gated = clipload::physicalIndexKeys( root + QStringLiteral( "/A.bin" ) );
    clipload::clipOpenStartGate() = nullptr;
    ASSERT_TRUE( gated.isEmpty() );
    ASSERT_TRUE( asks.load() >= 1 );
}

// r18 (D1, TIMING-BOUND SWEEP): the admission contract across its 2000 ms bound, fake clock only (no real sleep). The key
// costs 0..4000 ms in 100 ms steps against per-frame read costs {0, 400, 1000} ms: 41 x 3 = 123 points. Oracle at every
// point: the replayed fields equal the admission-wrapped live control (runD1Point), and the replay reads nothing live.
TEST(ClipLoadWorker, R18_D1_AdmissionSweptAcrossTheBudget)
{
    int points = 0;
    int mismatches = 0;
    int refusedAll = 0;
    for( qint64 keyCost = 0; keyCost <= 4000; keyCost += 100 )
    {
        for( const qint64 frameCost : { qint64( 0 ), qint64( 400 ), qint64( 1000 ) } )
        {
            const D1Point p = runD1Point( keyCost, frameCost );
            ++points;
            if( p.controlAsked > 0 && p.unreadable == static_cast<size_t>( p.controlAsked ) ) ++refusedAll;
            if( !p.seam || !p.hadPrefetch || !sameFields( p.control, p.replay ) || p.replayLiveReads != 0 )
            {
                ++mismatches;
                std::printf( "    D1 sweep key=%lld frame=%lld control=%d/%s replay=%d/%s replayLive=%d\n",
                             static_cast<long long>( keyCost ), static_cast<long long>( frameCost ), p.control.validatorVersion,
                             qPrintable( p.control.verdict ), p.replay.validatorVersion, qPrintable( p.replay.verdict ),
                             p.replayLiveReads );
            }
        }
    }
    std::printf( "    admission sweep: points=%d refusedAll=%d mismatches=%d\n", points, refusedAll, mismatches );
    ASSERT_EQ( 123, points );
    ASSERT_TRUE( refusedAll > 0 );   // control: the sweep crosses the bound
    ASSERT_EQ( 0, mismatches );
}

namespace
{
// r18 (D3 sweep): one fake time T (ms) behind the load clock and the steady clock of the wait; only the wait's sleep moves
// it. The worker waits inside the opener until T reaches the publication time P (the sleep opens its gate there, then waits
// until the worker has made its exchange and its stamp); its own clock reads after the gate return P, so P is the
// publication clock. P >= the deadline never opens during the wait: that worker is released after load() returned.
struct D3Sweep
{
    std::atomic<qint64> now{ 0 };
    std::atomic<qint64> publishAt{ 0 };
    std::atomic<bool> inOpener{ false };
    std::atomic<bool> gateOpen{ false };
    std::atomic<int> workerReads{ 0 };
    std::atomic<int> sleeps{ 0 };
    std::mutex m;
    std::thread::id worker;
    bool hasWorker = false;
    std::chrono::steady_clock::time_point base = std::chrono::steady_clock::now();
    qint64 deadline = 200;
};
D3Sweep &d3Sweep()
{
    static D3Sweep state;
    return state;
}
bool d3OnWorker()
{
    D3Sweep &s = d3Sweep();
    std::lock_guard<std::mutex> lock( s.m );
    return s.hasWorker && s.worker == std::this_thread::get_id();
}
std::chrono::steady_clock::time_point d3Now()
{
    D3Sweep &s = d3Sweep();
    return s.base + std::chrono::milliseconds( s.now.load( std::memory_order_acquire ) );
}
void d3Sleep( steady_poll::Duration span )
{
    D3Sweep &s = d3Sweep();
    s.sleeps.fetch_add( 1, std::memory_order_acq_rel );
    // the worker's preparation takes real time: fake time moves only once it waits inside the opener
    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds( 3 );
    while( !s.inOpener.load( std::memory_order_acquire ) && std::chrono::steady_clock::now() < until ) std::this_thread::yield();
    const qint64 step = std::chrono::duration_cast<std::chrono::milliseconds>( span ).count();
    const qint64 t = s.now.fetch_add( step, std::memory_order_acq_rel ) + step;
    const qint64 p = s.publishAt.load( std::memory_order_acquire );
    if( p < s.deadline && t >= p && !s.gateOpen.exchange( true ) )
    {
        while( s.workerReads.load( std::memory_order_acquire ) < 2 && std::chrono::steady_clock::now() < until + std::chrono::seconds( 3 ) )
            std::this_thread::yield();
        for( int i = 0; i < 20000; ++i ) std::this_thread::yield();   // the stamp's store right after its read
    }
}
}

// r18 (D3, TIMING-BOUND SWEEP): the non-dispatching wait, every timing input swept across its bounds. Fake load clock and
// fake steady clock and sleep (setClock / setStampWaitClock), no real sleep. The publication clock P runs 0..200 + 3 x
// kSliceMs in 1 ms steps against slowMs {0, 100, 200, 201}, deadline 200 ms. Oracle at every point: adopted iff P < 200
// (published before deadlineAt, or by the stamp-grace rule when the wait sees it at 200); otherwise Stalled (deadline).
// onSlow ran exactly once iff a pass of the poll at or after slowMs found the job still running before the wait left
// (passes run at T = 0, 2, ... while T < 200; the job runs until the first T >= max( P, 2 ) when P < 200); never otherwise.
// The wait slept at most ceil( 200 / kSliceMs ) + 2 times, and a zero timer armed before load() had not run at its return.
TEST(ClipLoadWorker, R18_D3_NonDispatchingWaitSweep)
{
    D3Sweep &s = d3Sweep();
    const qint64 kDeadline = s.deadline;
    const int maxSleeps = static_cast<int>( ( kDeadline + steady_poll::kSliceMs - 1 ) / steady_poll::kSliceMs ) + 2;
    int points = 0;
    int adopted = 0;
    int slowCalls = 0;
    int mismatches = 0;
    for( const int slowMs : { 0, 100, 200, 201 } )
    {
        for( qint64 p = 0; p <= kDeadline + 3 * steady_poll::kSliceMs; ++p )
        {
            s.now.store( 0 );
            s.publishAt.store( p );
            s.inOpener.store( false );
            s.gateOpen.store( false );
            s.workerReads.store( 0 );
            s.sleeps.store( 0 );
            {
                std::lock_guard<std::mutex> lock( s.m );
                s.hasWorker = false;
            }
            Clip clip( 2048, 16200 );
            clipload::ClipLoader loader(
                [&clip]( const QString &, int, int *, char * ) -> mlvObject_t *
                {
                    D3Sweep &st = d3Sweep();
                    {
                        std::lock_guard<std::mutex> lock( st.m );
                        st.worker = std::this_thread::get_id();
                        st.hasWorker = true;
                    }
                    st.inOpener.store( true, std::memory_order_release );
                    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds( 10 );
                    while( !st.gateOpen.load( std::memory_order_acquire ) && std::chrono::steady_clock::now() < until )
                        std::this_thread::yield();
                    return &clip.video;
                },
                []( mlvObject_t * ) {} );
            loader.setClock( []() -> qint64
            {
                D3Sweep &st = d3Sweep();
                if( st.gateOpen.load( std::memory_order_acquire ) && d3OnWorker() )
                {
                    st.workerReads.fetch_add( 1, std::memory_order_acq_rel );
                    return st.publishAt.load( std::memory_order_acquire );
                }
                return st.now.load( std::memory_order_acquire );
            } );
            loader.setStampWaitClock( &d3Now, &d3Sleep );
            auto zeroTimer = std::make_shared<std::atomic<int>>( 0 );
            QTimer::singleShot( 0, [zeroTimer]() { zeroTimer->fetch_add( 1 ); } );
            int slow = 0;
            const clipload::Result res = loader.load( job( 1, QStringLiteral( "seam:D3-sweep-%1-%2" ).arg( slowMs ).arg( p ) ),
                                                      static_cast<int>( kDeadline ), std::function<bool()>(), [&slow]() { ++slow; },
                                                      slowMs );
            const int timerAtReturn = zeroTimer->load();
            const int sleeps = s.sleeps.load();
            s.gateOpen.store( true, std::memory_order_release );   // a worker still in the opener is released now
            pumpUntil( [&]() { return loader.abandonedRunning() == 0 && zeroTimer->load() == 1; }, 5000 );
            const bool isAdopted = res.outcome == clipload::Outcome::Adopted && res.object == &clip.video;
            const bool expectAdopted = p < kDeadline;
            const qint64 firstPass = ( slowMs + 1 ) / 2 * 2;   // the first pass at or after slowMs (passes run at even T)
            const qint64 published = std::max<qint64>( p, 2 );   // the job runs on every pass before this T
            const bool expectSlow = firstPass < kDeadline && ( p >= kDeadline || firstPass < published );
            const bool stalledRight = isAdopted
                                   || ( res.object == nullptr && res.outcome == clipload::Outcome::Stalled
                                        && res.stallReason == clipload::StallReason::Deadline );
            const bool ok = isAdopted == expectAdopted && stalledRight && slow == ( expectSlow ? 1 : 0 )
                         && sleeps <= maxSleeps && timerAtReturn == 0;
            ++points;
            if( isAdopted ) ++adopted;
            slowCalls += slow;
            if( !ok )
            {
                ++mismatches;
                std::printf( "    D3 sweep slowMs=%d P=%lld outcome=%s stall=%s slow=%d expectSlow=%d sleeps=%d timer=%d\n", slowMs,
                             static_cast<long long>( p ), clipload::outcomeName( res.outcome ),
                             clipload::stallReasonName( res.stallReason ), slow, expectSlow ? 1 : 0, sleeps, timerAtReturn );
            }
        }
    }
    std::printf( "    non-dispatching wait sweep: points=%d adopted=%d slowCalls=%d maxSleeps=%d mismatches=%d\n", points, adopted,
                 slowCalls, maxSleeps, mismatches );
    ASSERT_EQ( 4 * ( static_cast<int>( kDeadline ) + 3 * steady_poll::kSliceMs + 1 ), points );
    ASSERT_EQ( 0, mismatches );
}
