// CPU-SCOPE-LIVE-HEAP-CORRUPTION-1 F2: a drain returns only after the prep worker has left its in-flight section.
#include "../common/minitest.h"
#include "../common/repo_paths.h"
#include "../../platform/qt/PlaybackPrepInFlightGate.h"
#include "../../platform/qt/PlaybackPrepPresentationPolicy.h"
#include "../../platform/qt/PlaybackFrameRange.h"

#include <QFile>
#include <QString>
#include <QTextStream>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <deque>
#include <future>
#include <mutex>
#include <thread>
#include <vector>

TEST(PlaybackPrepInFlightGate, DrainReturnsOnlyAfterWorkerLeavesInFlightSection)
{
    std::mutex queueMutex;
    PlaybackPrepInFlightGate gate;
    std::atomic<bool> left{ false };
    // r2 (CoS I1): handshakes, not a sleep, hold the worker in flight until the
    // observer has seen it there, so a delayed observer never meets a finished worker.
    std::promise<void> taken;
    std::promise<void> release;
    std::future<void> takenSignal = taken.get_future();
    std::shared_future<void> releaseSignal = release.get_future().share();
    std::thread worker( [&]() {
        {
            std::lock_guard<std::mutex> lk( queueMutex );
            gate.beginLocked( 42 );
        }
        taken.set_value();
        releaseSignal.wait();
        std::lock_guard<std::mutex> lk( queueMutex );
        left.store( true );
        gate.endLocked();
    } );
    takenSignal.wait();

    bool sawInFlight = false;
    uint64_t serial = 0;
    bool drained = false;
    {
        std::unique_lock<std::mutex> lk( queueMutex );
        sawInFlight = gate.inFlightLocked();
        serial = gate.serialLocked();
        // The worker may leave only now, and only through the mutex drainLocked releases.
        release.set_value();
        drained = gate.drainLocked( lk, 2000 );
    }
    const bool leftWhenDrainReturned = left.load();
    worker.join();

    ASSERT_TRUE( sawInFlight );
    ASSERT_EQ( static_cast<uint64_t>( 42 ), serial );
    ASSERT_TRUE( drained );
    ASSERT_TRUE( leftWhenDrainReturned );
}

TEST(PlaybackPrepInFlightGate, DrainTimesOutInsteadOfHanging)
{
    std::mutex queueMutex;
    PlaybackPrepInFlightGate gate;
    std::unique_lock<std::mutex> lk( queueMutex );
    gate.beginLocked( 7 );
    const auto start = std::chrono::steady_clock::now();
    const bool drained = gate.drainLocked( lk, 40 );
    const auto waited = std::chrono::steady_clock::now() - start;
    ASSERT_FALSE( drained );
    ASSERT_TRUE( waited >= std::chrono::milliseconds( 30 ) );
    ASSERT_TRUE( gate.inFlightLocked() );
}

// r9 (adversary A1): a core mutation's drain that outlives its timeout must still not return
// while the worker is in flight -- MainWindow mutates the processing state right after it.
TEST(PlaybackPrepInFlightGate, CoreMutationDrainNeverReturnsWhileWorkerIsInFlight)
{
    std::mutex queueMutex;
    PlaybackPrepInFlightGate gate;
    std::atomic<bool> left{ false };
    // r13 (adversary A4): the promise latch master's tests use, not a sleep, holds the worker in
    // flight; only the timeout callback releases it, so the bounded wait always runs out first.
    std::promise<void> taken;
    std::promise<void> release;
    std::future<void> takenSignal = taken.get_future();
    std::shared_future<void> releaseSignal = release.get_future().share();
    std::thread worker( [&]() {
        {
            std::lock_guard<std::mutex> lk( queueMutex );
            gate.beginLocked( 11 );
        }
        taken.set_value();
        releaseSignal.wait();
        std::lock_guard<std::mutex> lk( queueMutex );
        left.store( true );
        gate.endLocked();
    } );
    takenSignal.wait();

    int timeouts = 0;
    bool workerInFlightAtTimeout = false;
    bool lockFreeAtTimeout = false;
    bool drainedInTime = true;
    bool inFlightAfter = true;
    {
        std::unique_lock<std::mutex> lk( queueMutex );
        drainedInTime = gate.drainForCoreMutationLocked( lk, 20, [&]() {
            ++timeouts;
            workerInFlightAtTimeout = !left.load();
            {
                // The callback runs with the queue mutex released, so it may log without deadlock.
                std::unique_lock<std::mutex> probe( queueMutex, std::try_to_lock );
                lockFreeAtTimeout = probe.owns_lock();
            }
            // The worker may leave only now; the drain must still wait for it.
            release.set_value();
        } );
        inFlightAfter = gate.inFlightLocked();
    }
    const bool leftWhenDrainReturned = left.load();
    worker.join();

    ASSERT_FALSE( drainedInTime );
    ASSERT_EQ( 1, timeouts );
    ASSERT_TRUE( workerInFlightAtTimeout );
    ASSERT_TRUE( lockFreeAtTimeout );
    ASSERT_TRUE( leftWhenDrainReturned );
    ASSERT_FALSE( inFlightAfter );
}

TEST(PlaybackPrepInFlightGate, CoreMutationDrainWithinTimeoutNeverCallsOnTimeout)
{
    std::mutex queueMutex;
    PlaybackPrepInFlightGate gate;
    std::unique_lock<std::mutex> lk( queueMutex );
    gate.beginLocked( 5 );
    gate.endLocked();
    int timeouts = 0;
    ASSERT_TRUE( gate.drainForCoreMutationLocked( lk, 2000, [&]() { ++timeouts; } ) );
    ASSERT_EQ( 0, timeouts );
    ASSERT_TRUE( lk.owns_lock() );
}

TEST(PlaybackPrepInFlightGate, DrainWithNothingInFlightReturnsAtOnce)
{
    std::mutex queueMutex;
    PlaybackPrepInFlightGate gate;
    std::unique_lock<std::mutex> lk( queueMutex );
    gate.beginLocked( 3 );
    gate.endLocked();
    ASSERT_FALSE( gate.inFlightLocked() );
    ASSERT_TRUE( gate.drainLocked( lk, 2000 ) );
}

// CPU-SCOPE-PLAYSTOP-LIFETIME-HARDENING-1 r2 (CoS B1): a clip replacement after a drain
// that ran out of budget. The task is held on a latch, so the drain must time out; the
// replacement (here: the poison setMlvProcessing's realloc/free leaves behind in the
// gradient mask the task borrows) must not run until the task has left.
TEST(PlaybackPrepInFlightGate, BorrowFreeingMutationNeverRunsAfterATimedOutDrain)
{
    std::mutex queueMutex;
    PlaybackPrepInFlightGate gate;
    std::vector<uint16_t> gradientMask( 256, 0x1234 );  // processing->gradient_mask
    const uint16_t *borrowed = gradientMask.data();      // the task's config.gradientMaskData
    std::promise<void> taken;
    std::promise<void> release;
    std::future<void> takenSignal = taken.get_future();
    std::shared_future<void> releaseSignal = release.get_future().share();
    bool taskReadIntactMask = false;
    std::thread worker( [&]() {
        {
            std::lock_guard<std::mutex> lk( queueMutex );
            gate.beginLocked( 11 );
        }
        taken.set_value();
        releaseSignal.wait();
        bool intact = true;  // the task's last read of the borrowed mask
        for( size_t i = 0; i < gradientMask.size(); ++i ) intact = intact && borrowed[i] == 0x1234;
        std::lock_guard<std::mutex> lk( queueMutex );
        taskReadIntactMask = intact;
        gate.endLocked();
    } );
    takenSignal.wait();

    int replacements = 0;
    const auto replaceClipIfAllowed = [&]( const PlaybackPrepDrainOutcome &outcome ) {
        if( !playbackPrepBorrowFreeingMutationAllowed( outcome ) ) return false;
        std::fill( gradientMask.begin(), gradientMask.end(), static_cast<uint16_t>( 0xDEAD ) );
        ++replacements;
        return true;
    };

    // The latch, not this budget, guarantees the task is still in flight here.
    const PlaybackPrepDrainOutcome timedOut = playbackPrepDrainInFlight( queueMutex, gate, 20 );
    const bool replacedWhileHeld = replaceClipIfAllowed( timedOut );

    release.set_value();
    worker.join();
    const PlaybackPrepDrainOutcome afterTask = playbackPrepDrainInFlight( queueMutex, gate, 2000 );
    const bool replacedAfterTask = replaceClipIfAllowed( afterTask );

    ASSERT_TRUE( timedOut.waited );
    ASSERT_FALSE( timedOut.drained );
    ASSERT_EQ( static_cast<uint64_t>( 11 ), timedOut.serial );
    ASSERT_FALSE( replacedWhileHeld );
    ASSERT_TRUE( taskReadIntactMask );
    ASSERT_FALSE( afterTask.waited );
    ASSERT_TRUE( afterTask.drained );
    ASSERT_TRUE( replacedAfterTask );
    ASSERT_EQ( 1, replacements );
}

TEST(PlaybackPrepInFlightGate, DrainOutcomeWithNothingInFlightAllowsTheMutation)
{
    std::mutex queueMutex;
    PlaybackPrepInFlightGate gate;
    const PlaybackPrepDrainOutcome outcome = playbackPrepDrainInFlight( queueMutex, gate, 0 );
    ASSERT_FALSE( outcome.waited );
    ASSERT_TRUE( outcome.drained );
    ASSERT_TRUE( playbackPrepBorrowFreeingMutationAllowed( outcome ) );
}

// HFR-NATIVE-60FPS-FULLRES-1 r28 (CoS B1 6714996522 on c4efe7e3): Play / conform / Drop Frame, Loop off, NON-INLINE CPU prep.
// Frame 100 is on screen; drawFrameReady accepted 101 (m_lastPresentedPlaybackFrame = 101) BEFORE it was displayed, and the
// engine sits at 101.992 with a debt of 1. On c4efe7e3 the accepted 101 opened the gate, so the 0.192 grant repaid to 102.184,
// 102 was requested, and its enqueue could replace the still-pending prep of 101 (enqueuePlaybackPrepTask): 100 -> 102 on screen,
// below the debt cap. The gate now keys off the frame DISPLAYED, and a frame the prep queue still holds is a present to come.
// A real worker thread, held at barriers, walks the queue the way playbackPrepThreadLoop does: (i) the prep pending (not
// picked up), (iii) in flight, (ii) completed but not consumed -- then consumed, and only then does the engine move on.
TEST(PlaybackPrepInFlightGate, R28B1AnAcceptedFrameTheNonInlinePrepStillHoldsNeverOpensTheConformGate)
{
    std::mutex queueMutex;
    std::condition_variable queueCv;
    PlaybackPrepInFlightGate gate;
    bool pendingValid = false;
    int64_t pendingFrame = -1;
    uint64_t pendingSerial = 0;
    std::deque<int64_t> results;   // completed results' display frames
    const auto frameOf = []( int64_t frame ) { return frame; };

    const long long accepted = 101;
    long long displayed = 100;
    // the engine's next tick from 101.992 (debt 1, grant 0.192): the frame it lands on
    const auto tickLandsOn = [&]( bool acceptedPresentPending ) -> int
    {
        double debt = 1.0;
        const bool shown = playback_frame_range::conformTargetShown( accepted, displayed, 101.992, acceptedPresentPending, false );
        const double delta = playback_frame_range::conformDropFrameDelta( 101.992, 0.192, true, debt, shown );
        return static_cast<int>( std::floor( 101.992 + delta ) );
    };
    const auto heldLocked = [&]() {
        return playbackPrepHoldsFrameLocked( pendingValid, pendingFrame, gate, results, frameOf, accepted );
    };

    // drawFrameReady's own window: 101 accepted, its present not dispatched yet (the early advance runs here)
    ASSERT_EQ( 101, tickLandsOn( true ) );

    std::promise<void> pickUp, taken, computeDone, completed;
    std::shared_future<void> pickUpSignal = pickUp.get_future().share();
    std::shared_future<void> computeDoneSignal = computeDone.get_future().share();
    std::future<void> takenSignal = taken.get_future();
    std::future<void> completedSignal = completed.get_future();
    std::thread worker( [&]() {
        pickUpSignal.wait();   // barrier: the task stays pending until the observer has seen it there
        int64_t frame = -1;
        {
            std::unique_lock<std::mutex> lk( queueMutex );
            queueCv.wait( lk, [&]{ return pendingValid; } );
            frame = pendingFrame;
            pendingValid = false;
            gate.beginLocked( pendingSerial, frame );
        }
        taken.set_value();
        computeDoneSignal.wait();   // barrier: in flight until released
        {
            std::lock_guard<std::mutex> lk( queueMutex );
            results.push_back( frame );
            gate.endLocked();
        }
        completed.set_value();
    } );

    // enqueuePlaybackPrepTask( 101 )
    {
        std::lock_guard<std::mutex> lk( queueMutex );
        pendingFrame = accepted;
        pendingSerial = 7;
        pendingValid = true;
    }
    queueCv.notify_one();
    // (i) pending, not picked up
    bool heldPending = false;
    { std::lock_guard<std::mutex> lk( queueMutex ); heldPending = heldLocked(); }
    ASSERT_TRUE( heldPending );
    ASSERT_EQ( 101, tickLandsOn( heldPending ) );
    // (iii) in flight
    pickUp.set_value();
    takenSignal.wait();
    bool heldInFlight = false;
    { std::lock_guard<std::mutex> lk( queueMutex ); heldInFlight = heldLocked(); ASSERT_FALSE( pendingValid ); }
    ASSERT_TRUE( heldInFlight );
    ASSERT_EQ( 101, tickLandsOn( heldInFlight ) );
    // (ii) completed, not consumed (onPlaybackPrepResultReady has not run: queued signal, or Look Assist holding it)
    computeDone.set_value();
    completedSignal.wait();
    worker.join();
    bool heldUnconsumed = false;
    { std::lock_guard<std::mutex> lk( queueMutex ); heldUnconsumed = heldLocked(); ASSERT_FALSE( gate.inFlightLocked() ); }
    ASSERT_TRUE( heldUnconsumed );
    ASSERT_EQ( 101, tickLandsOn( heldUnconsumed ) );
    // consumed and displayed (presentPlaybackPreparedFrame -> finishPresentedFrame): the debt is repaid, one frame on
    {
        std::lock_guard<std::mutex> lk( queueMutex );
        ASSERT_EQ( 101, static_cast<int>( results.front() ) );
        results.pop_front();
        ASSERT_FALSE( heldLocked() );
    }
    displayed = 101;
    ASSERT_EQ( 102, tickLandsOn( false ) );

    // the escape is kept: 101 accepted, its prep gone without a display (dropped), the renderer idle -- nothing is coming, so
    // nothing holds (adversary A1 on d98be193)
    displayed = 100;
    ASSERT_EQ( 102, tickLandsOn( false ) );
    // and a target the renderer still owes, not yet accepted, holds as before (r27)
    ASSERT_FALSE( playback_frame_range::conformTargetShown( 100, 100, 101.992, false, true ) );
    ASSERT_TRUE( playback_frame_range::conformTargetShown( 100, 100, 101.992, false, false ) );
    // a displayed target is shown whatever is pending
    ASSERT_TRUE( playback_frame_range::conformTargetShown( 101, 101, 101.992, true, true ) );
}

// r28: drawFrameReady's dispatch window names the accepted frame until the call returns, and a nested call gives the outer
// window's frame back
TEST(PlaybackPrepInFlightGate, R28B1ThePresentDispatchWindowNamesTheAcceptedFrameUntilTheCallReturns)
{
    long long slot = -1;
    {
        PlaybackPresentDispatchWindow outer( slot, 101 );
        ASSERT_EQ( 101LL, slot );
        {
            PlaybackPresentDispatchWindow nested( slot, 102 );
            ASSERT_EQ( 102LL, slot );
        }
        ASSERT_EQ( 101LL, slot );
    }
    ASSERT_EQ( -1LL, slot );
}

// HFR-NATIVE-60FPS-FULLRES-1 r28 fix iteration 1 (adversary A1 on e052947c), its literal input: Play / conform / Drop Frame, Loop off;
// painted 100, accepted 101, position 101.992, debt 1, grant 0.192; 101 submitted to the deferred GL viewport, renderer idle.
// finishPresentedFrame recorded 101 as displayed and its tail tick (the same stack) moved to 102.184 while the surface still showed 100.
// Displayed now means painted: while the surface holds 101's serial unpainted, the gate gets no displayed frame and the accepted 101
// is a present still to come -- bounded, so a surface that never paints holds nothing past kConformPaintWaitMs.
TEST(PlaybackPrepInFlightGate, R28A1aFrameHandedToADeferredGlSurfaceIsDisplayedOnlyOncePainted)
{
    const auto tickLandsOn = []( long long displayedInput, bool acceptedPending ) -> int
    {
        double debt = 1.0;
        const bool shown = playback_frame_range::conformTargetShown( 101, displayedInput, 101.992, acceptedPending, false );
        return static_cast<int>( std::floor( 101.992 + playback_frame_range::conformDropFrameDelta( 101.992, 0.192, true, debt, shown ) ) );
    };
    // the surface was handed 101 and has not painted it, 2 ms after the hand-over (the tail tick's own stack)
    const bool pending = playback_frame_range::conformDisplayPaintPending( true, 2.0 );
    ASSERT_TRUE( pending );
    ASSERT_EQ( 101, tickLandsOn( pending ? -1 : 101, pending ) );
    // painted: the debt is repaid, one frame on
    ASSERT_FALSE( playback_frame_range::conformDisplayPaintPending( false, 9.0 ) );
    ASSERT_EQ( 102, tickLandsOn( 101, false ) );
    // a surface that does not paint (hidden, not exposed) holds nothing past the bound
    ASSERT_TRUE( playback_frame_range::conformDisplayPaintPending( true, playback_frame_range::kConformPaintWaitMs - 1.0 ) );
    ASSERT_FALSE( playback_frame_range::conformDisplayPaintPending( true, playback_frame_range::kConformPaintWaitMs ) );
    ASSERT_EQ( 102, tickLandsOn( 101, false ) );
}

namespace
{

// EVERY-FRAME-PREP-PENDING-OVERWRITE-1: the non-inline prep queue the way MainWindow drives it -- enqueuePlaybackPrepTask on the
// caller's (GUI) thread, playbackPrepThreadLoop on a real worker thread -- through the production helpers. The first task the
// worker takes stays inside its compute (buildPlaybackPrepResult) until releaseFirst is set.
struct EveryFramePrepQueueModel
{
    struct Task
    {
        uint64_t serial = 0;
        int64_t frame = -1;
        bool everyFrame = false;
    };

    std::mutex mutex;
    std::condition_variable workCv;    // m_playbackPrepCv
    std::condition_variable takenCv;   // m_playbackPrepTakenCv
    bool stop = false;
    bool pendingValid = false;
    Task pending;
    std::atomic<uint64_t> latestSerial{ 0 };
    const uint64_t generation = 1;
    PlaybackPrepInFlightGate gate;
    std::deque<int64_t> results;   // unconsumed results' display frames, FIFO
    std::vector<int64_t> computed;
    int replacedBeforeCompute = 0;
    int enqueueWaits = 0;
    int overwriteEscapes = 0;
    int staleDrops = 0;
    int taken = 0;
    std::promise<void> firstInFlight;
    std::promise<void> releaseFirst;
    std::shared_future<void> releaseFirstSignal = releaseFirst.get_future().share();

    void enqueue( const Task &task, int waitMs )
    {
        latestSerial.store( task.serial );
        {
            std::unique_lock<std::mutex> lk( mutex );
            if( task.everyFrame && pendingValid )
            {
                ++enqueueWaits;
                if( !playbackPrepEveryFrameWaitForPendingSlot( lk, takenCv, pendingValid, waitMs, [this]{ return stop; } ) )
                    ++overwriteEscapes;
            }
            if( pendingValid ) ++replacedBeforeCompute;
            pending = task;
            pendingValid = true;
        }
        workCv.notify_one();
    }

    void workerLoop()
    {
        for( ;; )
        {
            Task task;
            bool first = false;
            {
                std::unique_lock<std::mutex> lk( mutex );
                workCv.wait( lk, [this]{ return stop || pendingValid; } );
                if( stop ) return;
                task = pending;
                pendingValid = false;
                takenCv.notify_all();
                gate.beginLocked( task.serial, task.frame );
                first = taken++ == 0;
            }
            if( !playbackPrepTaskShouldCompute( task.serial, latestSerial.load(), generation, generation, task.everyFrame ) )
            {
                std::lock_guard<std::mutex> lk( mutex );
                ++staleDrops;
                gate.endLocked();
                continue;
            }
            if( first )
            {
                firstInFlight.set_value();
                releaseFirstSignal.wait();
            }
            std::lock_guard<std::mutex> lk( mutex );
            computed.push_back( task.frame );
            if( playbackPrepResultReplacesUnconsumed( task.everyFrame ) ) results.clear();
            results.push_back( task.frame );
            gate.endLocked();
        }
    }

    // waits (bounded) until the worker has nothing pending and nothing in flight
    bool waitIdle( int timeoutMs )
    {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds( timeoutMs );
        while( std::chrono::steady_clock::now() < deadline )
        {
            {
                std::lock_guard<std::mutex> lk( mutex );
                if( !pendingValid && !gate.inFlightLocked() ) return true;
            }
            std::this_thread::sleep_for( std::chrono::milliseconds( 1 ) );
        }
        return false;
    }

    void shutdown( std::thread &worker )
    {
        {
            std::lock_guard<std::mutex> lk( mutex );
            stop = true;
        }
        workCv.notify_all();
        takenCv.notify_all();
        worker.join();
    }
};

QString efpoReadRepoFile( const QString &relativePath )
{
    const QString path = repo_file_path( relativePath );
    if( path.isEmpty() ) return QString();
    QFile file( path );
    if( !file.open( QIODevice::ReadOnly | QIODevice::Text ) ) return QString();
    QTextStream stream( &file );
    return stream.readAll();
}

QString efpoBodyBetween( const QString &source, const QString &signature, const QString &nextSignature )
{
    const int at = source.indexOf( signature );
    const int next = source.indexOf( nextSignature, at );
    if( at < 0 || next <= at ) return QString();
    return source.mid( at, next - at );
}

} // namespace

// EVERY-FRAME-PREP-PENDING-OVERWRITE-1 (adversary A4 on #912): Drop Frame OFF, non-inline prep. The worker is busy on 4 and 5 is
// pending when drawFrameReady accepts 6. On 589dbb1e the enqueue of 6 replaced pending 5 (and a 5 the worker had already taken was
// dropped as superseded, and an unconsumed 4 cleared by the next result): an accepted frame was never prepared or painted. Now an
// every-frame enqueue waits (bounded) for the worker to take 5, the worker computes 5 although 6 is the latest serial, and the
// results queue in order. Drop Frame ON (everyFrame=false) still conflates latest-wins at all three points.
TEST(PlaybackPrepInFlightGate, EveryFrameAcceptedPendingFrameIsNeverReplacedByTheNextEnqueue)
{
    // Drop Frame OFF
    {
        EveryFramePrepQueueModel model;
        std::thread worker( [&]() { model.workerLoop(); } );
        model.enqueue( { 4, 4, true }, 5000 );
        model.firstInFlight.get_future().wait();   // in flight on 4
        model.enqueue( { 5, 5, true }, 5000 );     // pending 5
        std::future<void> enqueueSix = std::async( std::launch::async, [&]() { model.enqueue( { 6, 6, true }, 5000 ); } );
        // r1 fix iteration 1 (adversary A6 on b570743d): no fixed 40 ms observation. Wait (bounded) until the enqueue of 6 has
        // entered its wait (it counts it under the queue mutex, which the wait releases); the worker is held on 4, so 5 cannot be
        // taken and the enqueue of 6 must still be waiting then.
        bool sixEnteredItsWait = false;
        for( int i = 0; i < 5000 && !sixEnteredItsWait; ++i )
        {
            {
                std::lock_guard<std::mutex> lk( model.mutex );
                sixEnteredItsWait = model.enqueueWaits == 1;
            }
            if( !sixEnteredItsWait ) std::this_thread::sleep_for( std::chrono::milliseconds( 1 ) );
        }
        const bool sixWaitedWhileFiveWasPending =
            sixEnteredItsWait && enqueueSix.wait_for( std::chrono::milliseconds( 20 ) ) == std::future_status::timeout;
        model.releaseFirst.set_value();
        enqueueSix.wait();
        const bool idle = model.waitIdle( 5000 );
        model.shutdown( worker );

        ASSERT_TRUE( sixWaitedWhileFiveWasPending );
        ASSERT_TRUE( idle );
        ASSERT_EQ( 0, model.replacedBeforeCompute );
        ASSERT_EQ( 0, model.overwriteEscapes );
        ASSERT_EQ( 1, model.enqueueWaits );
        ASSERT_EQ( 0, model.staleDrops );
        ASSERT_EQ( static_cast<size_t>( 3 ), model.computed.size() );
        ASSERT_EQ( static_cast<size_t>( 3 ), model.results.size() );
        for( size_t i = 0; i < 3; ++i )
        {
            ASSERT_EQ( static_cast<int64_t>( 4 + i ), model.computed[i] );
            ASSERT_EQ( static_cast<int64_t>( 4 + i ), model.results[i] );
        }
    }
    // Drop Frame OFF, a worker that does not take 5 within the bound: the wait ends (I4), 5 is replaced and the escape counted
    {
        EveryFramePrepQueueModel model;
        std::thread worker( [&]() { model.workerLoop(); } );
        model.enqueue( { 4, 4, true }, 5000 );
        model.firstInFlight.get_future().wait();
        model.enqueue( { 5, 5, true }, 5000 );
        const auto start = std::chrono::steady_clock::now();
        model.enqueue( { 6, 6, true }, 30 );
        const auto waited = std::chrono::steady_clock::now() - start;
        model.releaseFirst.set_value();
        const bool idle = model.waitIdle( 5000 );
        model.shutdown( worker );

        ASSERT_TRUE( waited >= std::chrono::milliseconds( 20 ) );
        ASSERT_TRUE( waited < std::chrono::milliseconds( 4000 ) );
        ASSERT_TRUE( idle );
        ASSERT_EQ( 1, model.enqueueWaits );
        ASSERT_EQ( 1, model.overwriteEscapes );
        ASSERT_EQ( 1, model.replacedBeforeCompute );
        ASSERT_EQ( static_cast<size_t>( 2 ), model.computed.size() );
        ASSERT_EQ( static_cast<int64_t>( 4 ), model.computed[0] );
        ASSERT_EQ( static_cast<int64_t>( 6 ), model.computed[1] );
    }
    // Drop Frame ON (I2): 6 replaces pending 5 at once, no wait; the result of 6 replaces the unconsumed 4
    {
        EveryFramePrepQueueModel model;
        std::thread worker( [&]() { model.workerLoop(); } );
        model.enqueue( { 4, 4, false }, 5000 );
        model.firstInFlight.get_future().wait();
        model.enqueue( { 5, 5, false }, 5000 );
        const auto start = std::chrono::steady_clock::now();
        model.enqueue( { 6, 6, false }, 5000 );
        const auto waited = std::chrono::steady_clock::now() - start;
        model.releaseFirst.set_value();
        const bool idle = model.waitIdle( 5000 );
        model.shutdown( worker );

        ASSERT_TRUE( waited < std::chrono::milliseconds( 1000 ) );
        ASSERT_TRUE( idle );
        ASSERT_EQ( 0, model.enqueueWaits );
        ASSERT_EQ( 1, model.replacedBeforeCompute );
        ASSERT_EQ( static_cast<size_t>( 2 ), model.computed.size() );
        ASSERT_EQ( static_cast<int64_t>( 6 ), model.computed[1] );
        ASSERT_EQ( static_cast<size_t>( 1 ), model.results.size() );
        ASSERT_EQ( static_cast<int64_t>( 6 ), model.results.front() );
    }
    // Drop Frame ON (I2): a task the worker takes after a newer serial was requested is dropped as superseded
    ASSERT_FALSE( playbackPrepTaskShouldCompute( 5, 6, 1, 1, false ) );
    ASSERT_TRUE( playbackPrepTaskShouldCompute( 5, 6, 1, 1, true ) );
}

// EVERY-FRAME-PREP-PENDING-OVERWRITE-1: the tick hold (MainWindow::everyFramePrepAdvanceHeld). Held while a task is pending, a
// result is unconsumed, the worker is in flight inside drawFrameReady's dispatch window (the accepted frame is about to be enqueued
// behind it), or the displayed frame's paint is still to come. Each input alone; all false is not held.
TEST(PlaybackPrepInFlightGate, EveryFrameAdvanceHeldTruthTable)
{
    PlaybackPrepInFlightGate idle;
    PlaybackPrepInFlightGate busy;
    busy.beginLocked( 9, 4 );
    ASSERT_FALSE( playbackPrepEveryFrameAdvanceHeldLocked( false, 0, false, idle, false ) );
    ASSERT_TRUE( playbackPrepEveryFrameAdvanceHeldLocked( true, 0, false, idle, false ) );    // pending
    ASSERT_TRUE( playbackPrepEveryFrameAdvanceHeldLocked( false, 1, false, idle, false ) );   // one unconsumed result
    ASSERT_TRUE( playbackPrepEveryFrameAdvanceHeldLocked( false, 2, false, idle, false ) );
    ASSERT_FALSE( playbackPrepEveryFrameAdvanceHeldLocked( false, 0, true, idle, false ) );   // dispatch window, worker idle
    ASSERT_FALSE( playbackPrepEveryFrameAdvanceHeldLocked( false, 0, false, busy, false ) );  // in flight, no dispatch window
    ASSERT_TRUE( playbackPrepEveryFrameAdvanceHeldLocked( false, 0, true, busy, false ) );    // in flight inside the window
    ASSERT_TRUE( playbackPrepEveryFrameAdvanceHeldLocked( false, 0, false, idle, true ) );    // displayed paint pending
    for( int bits = 0; bits < 32; ++bits )
    {
        const bool pendingValid = bits & 1;
        const size_t unconsumed = ( bits & 2 ) ? 1 : 0;
        const bool dispatchActive = bits & 4;
        const bool inFlight = bits & 8;
        const bool paintPending = bits & 16;
        const bool expected = pendingValid || unconsumed > 0 || ( dispatchActive && inFlight ) || paintPending;
        ASSERT_EQ( expected, playbackPrepEveryFrameAdvanceHeldLocked( pendingValid, unconsumed, dispatchActive,
                                                                      inFlight ? busy : idle, paintPending ) );
    }
    busy.endLocked();
    ASSERT_FALSE( playbackPrepEveryFrameAdvanceHeldLocked( false, 0, true, busy, false ) );
}

// EVERY-FRAME-PREP-PENDING-OVERWRITE-1: MainWindow wires the four points, each keyed on Drop Frame OFF (the task's everyFrame flag,
// or actionDropFrameMode unchecked), so Drop Frame ON takes the pre-change path.
TEST(PlaybackPrepInFlightGate, EveryFrameWiringHoldsTheTickWaitsTheEnqueueKeepsTheResultsAndDefersThePresent)
{
    const QString source = efpoReadRepoFile( QStringLiteral( "platform/qt/MainWindow.cpp" ) );
    ASSERT_FALSE( source.isEmpty() );
    const QString header = efpoReadRepoFile( QStringLiteral( "platform/qt/MainWindow.h" ) );
    ASSERT_TRUE( header.contains( QStringLiteral( "bool everyFrame = false;" ) ) );
    ASSERT_TRUE( header.contains( QStringLiteral( "std::condition_variable m_playbackPrepTakenCv;" ) ) );

    // drawFrameReady sets the flag on the GUI thread before the enqueue
    const QString draw = efpoBodyBetween( source, QStringLiteral( "void MainWindow::drawFrameReady()\n{" ),
                                          QStringLiteral( "//Paintmode for gradient enabled/disabled" ) );
    ASSERT_FALSE( draw.isEmpty() );
    const int flagAt = draw.indexOf( QStringLiteral( "task.everyFrame = ui->actionPlay->isChecked() && !ui->actionDropFrameMode->isChecked();" ) );
    const int enqueueAt = draw.indexOf( QStringLiteral( "enqueuePlaybackPrepTask( std::move( task ), handoffStartStageTime );" ) );
    ASSERT_TRUE( flagAt > 0 );
    ASSERT_TRUE( enqueueAt > flagAt );

    // the tick holds before the outer last-frame branch (Loop wrap and stop) and before any pace-guard credit is spent
    const QString handling = efpoBodyBetween( source, QStringLiteral( "void MainWindow::playbackHandling(int timeDiff)" ),
                                              QStringLiteral( "void MainWindow::showPerformanceProfilingDialog" ) );
    ASSERT_FALSE( handling.isEmpty() );
    const int holdAt = handling.indexOf( QStringLiteral( "if( !ui->actionDropFrameMode->isChecked() && everyFramePrepAdvanceHeld() )" ) );
    ASSERT_TRUE( holdAt > handling.indexOf( QStringLiteral( "playback_frame_range::pinnedUnpacedHoldReached(" ) ) );
    ASSERT_TRUE( holdAt < handling.indexOf( QStringLiteral( "if( playback_frame_range::outerLastFrameBranchHandlesTick(" ) ) );
    ASSERT_TRUE( holdAt < handling.indexOf( QStringLiteral( "m_playbackPaceGuard.grantLoopWrap(" ) ) );
    ASSERT_TRUE( holdAt < handling.indexOf( QStringLiteral( "m_playbackPaceGuard.grantWholeFrame(" ) ) );
    ASSERT_TRUE( handling.indexOf( QStringLiteral( "++m_playbackEveryFramePrepHolds;" ) ) > holdAt );
    const QString held = efpoBodyBetween( source, QStringLiteral( "bool MainWindow::everyFramePrepAdvanceHeld()" ), QStringLiteral( "\n}\n" ) );
    ASSERT_FALSE( held.isEmpty() );
    ASSERT_TRUE( held.contains( QStringLiteral( "std::lock_guard<std::mutex> lk( m_playbackPrepMutex );" ) ) );
    ASSERT_TRUE( held.contains( QStringLiteral( "playbackPrepEveryFrameAdvanceHeldLocked( m_playbackPrepPendingValid, m_playbackPrepResults.size()," ) ) );
    ASSERT_TRUE( held.contains( QStringLiteral( "m_playbackPresentDispatchFrame >= 0" ) ) );

    // the enqueue waits (bounded) before it replaces an every-frame pending task, and counts the escape
    const QString enqueue = efpoBodyBetween( source, QStringLiteral( "void MainWindow::enqueuePlaybackPrepTask( PlaybackPrepTask &&task, double handoffStartStageTime )" ),
                                             QStringLiteral( "void MainWindow::invalidatePlaybackPrepForDisplayChange( const char *reason )" ) );
    ASSERT_FALSE( enqueue.isEmpty() );
    const int everyFrameAt = enqueue.indexOf( QStringLiteral( "if( ownedTask.everyFrame && m_playbackPrepPendingValid )" ) );
    const int waitAt = enqueue.indexOf( QStringLiteral( "playbackPrepEveryFrameWaitForPendingSlot( lk, m_playbackPrepTakenCv, m_playbackPrepPendingValid," ) );
    const int replaceAt = enqueue.indexOf( QStringLiteral( "++m_playbackPrepReplacedBeforeComputeCount;" ) );
    ASSERT_TRUE( everyFrameAt > 0 );
    ASSERT_TRUE( waitAt > everyFrameAt );
    ASSERT_TRUE( replaceAt > waitAt );
    ASSERT_TRUE( enqueue.contains( QStringLiteral( "++m_playbackPrepEveryFrameOverwriteEscapes;" ) ) );
    ASSERT_TRUE( enqueue.contains( QStringLiteral( "++m_playbackPrepEveryFrameEnqueueWaits;" ) ) );
    ASSERT_TRUE( enqueue.contains( QStringLiteral( "playback_prep.every_frame_overwrite_escape" ) ) );
    ASSERT_TRUE( enqueue.contains( QStringLiteral( "m_playbackPrepStop.load( std::memory_order_acquire )" ) ) );

    // the worker notifies the taken slot, computes an every-frame task whatever the latest serial, and keeps older results
    const QString loop = efpoBodyBetween( source, QStringLiteral( "void MainWindow::playbackPrepThreadLoop( void )" ),
                                          QStringLiteral( "void MainWindow::onPlaybackPrepResultReady( void )" ) );
    ASSERT_FALSE( loop.isEmpty() );
    const int takeAt = loop.indexOf( QStringLiteral( "            m_playbackPrepPendingValid = false;\n" ) );
    const int notifyAt = loop.indexOf( QStringLiteral( "m_playbackPrepTakenCv.notify_all();" ) );
    ASSERT_TRUE( takeAt > 0 );
    ASSERT_TRUE( notifyAt > takeAt );
    ASSERT_TRUE( notifyAt < loop.indexOf( QStringLiteral( "m_playbackPrepInFlight.beginLocked(" ) ) );
    ASSERT_TRUE( loop.contains( QStringLiteral( "                                            activeGenerationBeforeCompute,\n"
                                                "                                            task.everyFrame ) )" ) ) );
    ASSERT_TRUE( loop.contains( QStringLiteral( "if( playbackPrepResultReplacesUnconsumed( result.task.everyFrame ) && !m_playbackPrepResults.empty() )" ) ) );

    // the present of an every-frame result waits for the displayed frame's paint (bounded), through one posted retry
    const QString ready = efpoBodyBetween( source, QStringLiteral( "void MainWindow::onPlaybackPrepResultReady( void )" ),
                                           QStringLiteral( "void MainWindow::openGuiPresentGap( void )" ) );
    ASSERT_FALSE( ready.isEmpty() );
    const int pumpAt = ready.indexOf( QStringLiteral( "m_lookAssistPump.holdsPresentation()" ) );
    const int paintAt = ready.indexOf( QStringLiteral( "const bool everyFramePaintPending = everyFrameDisplayedPaintPending( &everyFramePaintBoundExpired );" ) );
    const int popAt = ready.indexOf( QStringLiteral( "m_playbackPrepResults.pop_front();" ) );
    ASSERT_TRUE( pumpAt > 0 );
    ASSERT_TRUE( paintAt > pumpAt );
    ASSERT_TRUE( popAt > paintAt );
    // r1 fix iteration 1 (adversary A2 on b570743d): the hold decision and the pop are taken under ONE lock -- a result published
    // after an empty peek is never popped past the paint rule
    const int lockAt = ready.indexOf( QStringLiteral( "        std::lock_guard<std::mutex> lk( m_playbackPrepMutex );\n"
                                                      "        if( m_playbackPrepResults.empty() ) return;\n"
                                                      "        if( m_playbackPrepResults.front().task.everyFrame )\n" ) );
    ASSERT_TRUE( lockAt > paintAt );
    ASSERT_TRUE( popAt > lockAt );
    const QString decideAndPop = ready.mid( lockAt, popAt - lockAt );
    ASSERT_EQ( 1, static_cast<int>( decideAndPop.count( QStringLiteral( "lock_guard" ) ) ) );
    ASSERT_FALSE( decideAndPop.contains( QStringLiteral( "\n    }\n" ) ) );   // the lock's block does not close before the pop
    ASSERT_TRUE( decideAndPop.contains( QStringLiteral( "everyFrameHeldForPaint = everyFramePaintPending;" ) ) );
    ASSERT_TRUE( decideAndPop.contains( QStringLiteral( "if( !everyFrameHeldForPaint )" ) ) );
    ASSERT_EQ( 1, static_cast<int>( ready.count( QStringLiteral( "lock_guard" ) ) ) );   // no separate peek of the queue before it
    ASSERT_TRUE( ready.indexOf( QStringLiteral( "++m_playbackEveryFramePresentPaintWaits;" ) ) > popAt );
    ASSERT_TRUE( ready.indexOf( QStringLiteral( "++m_playbackEveryFramePresentPaintEscapes;" ) ) > popAt );
    ASSERT_EQ( 0, static_cast<int>( source.count( QStringLiteral( "everyFramePresentHeldForPaint" ) ) ) );
    // r1 fix iteration 1 (adversary A1 on b570743d): after ANY pop -- the generation drop and the present -- a queued every-frame
    // result gets its own turn
    ASSERT_EQ( 2, static_cast<int>( ready.count( QStringLiteral( "postEveryFramePresentRetryIfQueued();" ) ) ) );
    const int dropAt = ready.indexOf( QStringLiteral( "QStringLiteral(\"playback_prep.drop_present_generation\")" ) );
    const int dropRetryAt = ready.indexOf( QStringLiteral( "postEveryFramePresentRetryIfQueued();" ), dropAt );
    const int dropReturnAt = ready.indexOf( QStringLiteral( "        return;\n    }" ), dropAt );
    ASSERT_TRUE( dropAt > popAt );
    ASSERT_TRUE( dropRetryAt > dropAt );
    ASSERT_TRUE( dropReturnAt > dropRetryAt );
    ASSERT_TRUE( ready.lastIndexOf( QStringLiteral( "postEveryFramePresentRetryIfQueued();" ) )
                 > ready.indexOf( QStringLiteral( "presentPlaybackPreparedFrame( result );" ) ) );
    const QString queued = efpoBodyBetween( source, QStringLiteral( "void MainWindow::postEveryFramePresentRetryIfQueued()" ), QStringLiteral( "\n}\n" ) );
    ASSERT_TRUE( queued.contains( QStringLiteral( "!m_playbackPrepResults.empty() && m_playbackPrepResults.front().task.everyFrame" ) ) );
    ASSERT_TRUE( queued.contains( QStringLiteral( "if( everyFrameResultQueued ) postEveryFramePresentRetry();" ) ) );
    const QString retry = efpoBodyBetween( source, QStringLiteral( "void MainWindow::postEveryFramePresentRetry()" ), QStringLiteral( "\n}\n" ) );
    ASSERT_FALSE( retry.isEmpty() );
    ASSERT_TRUE( retry.contains( QStringLiteral( "if( m_everyFramePresentRetryPosted ) return;" ) ) );
    ASSERT_TRUE( retry.contains( QStringLiteral( "QTimer::singleShot( 1, this, [this]() {" ) ) );
    ASSERT_TRUE( retry.contains( QStringLiteral( "onPlaybackPrepResultReady();" ) ) );

    // r1 fix iteration 1 (adversary A3 on b570743d): the every-frame paint bound runs from the hand-off to the surface
    // (presentPlaybackPreparedFrame's stamp, taken before the render-slot release), never from finishPresentedFrame's later entry
    const int anchorAt = source.indexOf( QStringLiteral( "m_lastPlaybackPresentEndStageTime = presentHandOffStageTime > 0.0 ? presentHandOffStageTime : presentEndStageTime;" ) );
    const int submitAt = source.indexOf( QStringLiteral( "    m_everyFramePaintSubmitSerial = static_cast<quint64>( readyFrame.requestSerial );\n"
                                                         "    m_everyFramePaintSubmitStageTime = m_lastPlaybackPresentEndStageTime;" ) );
    ASSERT_TRUE( anchorAt > 0 );
    ASSERT_TRUE( submitAt > anchorAt );
    ASSERT_TRUE( submitAt < source.indexOf( QStringLiteral( "finishPresentedFrame( display_frame," ), anchorAt ) );
    const QString bound = efpoBodyBetween( source, QStringLiteral( "bool MainWindow::everyFrameDisplayedPaintPending( bool *boundExpired )" ), QStringLiteral( "\n}\n" ) );
    ASSERT_FALSE( bound.isEmpty() );
    ASSERT_TRUE( bound.contains( QStringLiteral( "if( m_everyFramePaintSubmitSerial == m_lastDisplayedPlaybackSerial && m_everyFramePaintSubmitStageTime > 0.0 )" ) ) );
    ASSERT_TRUE( bound.contains( QStringLiteral( "submitStageTime = qMin( submitStageTime, m_everyFramePaintSubmitStageTime );" ) ) );
    ASSERT_TRUE( bound.contains( QStringLiteral( "( mlv_stage_timing_now() - submitStageTime ) * 1000.0" ) ) );
    ASSERT_FALSE( bound.contains( QStringLiteral( "++" ) ) );   // counting is the caller's (each wait has its own counter)
}

// EVERY-FRAME-PREP-PENDING-OVERWRITE-1 r1 fix iteration 1 (adversary A3 on b570743d), its literal input: a CPU pixmap handed over at
// 0 ms, the GUI delayed at the render-slot release until 120 ms (finishPresentedFrame's entry), still unpainted, a valid next result
// checked at 121 ms. Measured from the hand-off the bound has run out; measured from the finish entry (the base of b570743d) it had not.
TEST(PlaybackPrepInFlightGate, EveryFramePaintBoundRunsFromTheHandOffNotTheFinishEntry)
{
    const double handOffMs = 0.0;
    const double finishEntryMs = 120.0;
    const double checkMs = 121.0;
    const double submitMs = std::min( finishEntryMs, handOffMs );   // MainWindow::everyFrameDisplayedPaintPending
    ASSERT_FALSE( playback_frame_range::conformDisplayPaintPending( true, checkMs - submitMs ) );
    ASSERT_TRUE( playback_frame_range::conformDisplayPaintPending( true, checkMs - finishEntryMs ) );   // what b570743d measured
    // a serial with no hand-off stamp falls back to the finish entry
    ASSERT_TRUE( playback_frame_range::conformDisplayPaintPending( true, checkMs - std::min( finishEntryMs, finishEntryMs ) ) );
}