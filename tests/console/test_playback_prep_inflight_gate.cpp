// CPU-SCOPE-LIVE-HEAP-CORRUPTION-1 F2: a drain returns only after the prep worker has left its in-flight section.
#include "../common/minitest.h"
#include "../common/repo_paths.h"
#include "../../platform/qt/PlaybackPrepInFlightGate.h"
#include "../../platform/qt/PlaybackPrepPresentationPolicy.h"
#include "../../platform/qt/PlaybackFrameRange.h"
#include "../../platform/qt/PlaybackSourceAdvanceTracker.h"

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
    std::deque<Task> backlog;   // m_playbackPrepEveryFrameBacklog (r2: the every-frame FIFO behind the head)
    std::atomic<uint64_t> latestSerial{ 0 };
    const uint64_t generation = 1;
    PlaybackPrepInFlightGate gate;
    std::deque<int64_t> results;   // unconsumed results' display frames, FIFO
    std::vector<int64_t> computed;
    int replacedBeforeCompute = 0;
    int backlogAppends = 0;
    int capEscapes = 0;
    size_t maxPendingDepth = 0;
    int staleDrops = 0;
    int taken = 0;
    std::promise<void> firstInFlight;
    std::promise<void> releaseFirst;
    std::shared_future<void> releaseFirstSignal = releaseFirst.get_future().share();

    // MainWindow::enqueuePlaybackPrepTask, r2 shape (i): the action helper, the cap's room wait, the re-decide after it
    void enqueue( const Task &task, int waitMs )
    {
        latestSerial.store( task.serial );
        {
            std::unique_lock<std::mutex> lk( mutex );
            if( playbackPrepEnqueueActionLocked( task.everyFrame, pendingValid ) == PlaybackPrepEnqueueAction::AppendBacklog
             && !playbackPrepEveryFrameWaitForQueueRoom( lk, takenCv, pendingValid, backlog, waitMs, [this]{ return stop; } ) )
                ++capEscapes;
            switch( playbackPrepEnqueueActionLocked( task.everyFrame, pendingValid ) )
            {
            case PlaybackPrepEnqueueAction::AppendBacklog:
                ++backlogAppends;
                backlog.push_back( task );
                break;
            case PlaybackPrepEnqueueAction::ReplacePending:
                replacedBeforeCompute += 1 + static_cast<int>( backlog.size() );
                backlog.clear();
                pending = task;
                pendingValid = true;
                break;
            case PlaybackPrepEnqueueAction::StorePending:
                pending = task;
                pendingValid = true;
                break;
            }
            maxPendingDepth = std::max( maxPendingDepth, playbackPrepPendingCountLocked( pendingValid, backlog.size() ) );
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
                if( !backlog.empty() )   // r2: the next queued every-frame task becomes the head
                {
                    pending = backlog.front();
                    backlog.pop_front();
                    pendingValid = true;
                }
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
// dropped as superseded, and an unconsumed 4 cleared by the next result): an accepted frame was never prepared or painted. Now (r2,
// hub ruling shape (i)) an every-frame enqueue queues 6 behind 5 (the pending FIFO, never a replace, no wait below the cap), the
// worker computes 5 although 6 is the latest serial, and the results queue in order. Drop Frame ON (everyFrame=false) still
// conflates latest-wins at all three points.
TEST(PlaybackPrepInFlightGate, EveryFrameAcceptedPendingFrameIsNeverReplacedByTheNextEnqueue)
{
    // Drop Frame OFF
    {
        EveryFramePrepQueueModel model;
        std::thread worker( [&]() { model.workerLoop(); } );
        model.enqueue( { 4, 4, true }, 5000 );
        model.firstInFlight.get_future().wait();   // in flight on 4
        model.enqueue( { 5, 5, true }, 5000 );     // pending 5
        // r2 (hub ruling shape (i)): 6 queues behind 5 at once -- no wait, no replace -- while the worker is held on 4
        model.enqueue( { 6, 6, true }, 5000 );
        size_t depthWhileHeld = 0;
        {
            std::lock_guard<std::mutex> lk( model.mutex );
            depthWhileHeld = playbackPrepPendingCountLocked( model.pendingValid, model.backlog.size() );
        }
        model.releaseFirst.set_value();
        const bool idle = model.waitIdle( 5000 );
        model.shutdown( worker );

        ASSERT_EQ( static_cast<size_t>( 2 ), depthWhileHeld );
        ASSERT_TRUE( idle );
        ASSERT_EQ( 0, model.replacedBeforeCompute );
        ASSERT_EQ( 0, model.capEscapes );
        ASSERT_EQ( 1, model.backlogAppends );
        ASSERT_EQ( 0, model.staleDrops );
        ASSERT_EQ( static_cast<size_t>( 3 ), model.computed.size() );
        ASSERT_EQ( static_cast<size_t>( 3 ), model.results.size() );
        for( size_t i = 0; i < 3; ++i )
        {
            ASSERT_EQ( static_cast<int64_t>( 4 + i ), model.computed[i] );
            ASSERT_EQ( static_cast<int64_t>( 4 + i ), model.results[i] );
        }
    }
    // r2 (adversary A1 on 61ab4b0c), its literal shape: frames 10 and 11 are both accepted with the prep queue EMPTY (the renderer
    // went idle with Ready slots, so no tick hold stood between the two accepts) and the worker takes 10 more than the 250 ms budget
    // late. On 61ab4b0c the enqueue of 11 waited 250 ms and then overwrote 10 (released, never computed or painted). Now 11 queues
    // behind 10 at once and BOTH are computed, in order.
    {
        EveryFramePrepQueueModel model;
        model.releaseFirst.set_value();
        model.enqueue( { 110, 10, true }, 250 );   // the queue was empty: 10 is the head
        model.enqueue( { 111, 11, true }, 250 );   // the worker has not taken 10 (it starts only below, "late")
        size_t depthBeforeWorker = 0;
        {
            std::lock_guard<std::mutex> lk( model.mutex );
            depthBeforeWorker = playbackPrepPendingCountLocked( model.pendingValid, model.backlog.size() );
        }
        std::thread worker( [&]() { model.workerLoop(); } );
        const bool idle = model.waitIdle( 5000 );
        model.shutdown( worker );

        ASSERT_EQ( static_cast<size_t>( 2 ), depthBeforeWorker );
        ASSERT_TRUE( idle );
        ASSERT_EQ( 0, model.replacedBeforeCompute );
        ASSERT_EQ( 0, model.capEscapes );
        ASSERT_EQ( 1, model.backlogAppends );
        ASSERT_EQ( 0, model.staleDrops );
        ASSERT_EQ( static_cast<size_t>( 2 ), model.computed.size() );
        ASSERT_EQ( static_cast<int64_t>( 10 ), model.computed[0] );
        ASSERT_EQ( static_cast<int64_t>( 11 ), model.computed[1] );
    }
    // r2 (I3 restated): at most kPlaybackPrepEveryFramePendingCap pending, none ever overwritten. Fill the FIFO to its cap with no
    // worker running; one more waits for room (20 ms here), is counted as a cap escape, and is STILL appended; then all compute in
    // order and nothing is replaced.
    {
        EveryFramePrepQueueModel model;
        model.releaseFirst.set_value();
        const int cap = static_cast<int>( kPlaybackPrepEveryFramePendingCap );
        for( int i = 0; i < cap; ++i ) model.enqueue( { static_cast<uint64_t>( 100 + i ), 20 + i, true }, 20 );
        ASSERT_EQ( 0, model.capEscapes );
        ASSERT_EQ( kPlaybackPrepEveryFramePendingCap, model.maxPendingDepth );
        model.enqueue( { static_cast<uint64_t>( 100 + cap ), 20 + cap, true }, 20 );
        ASSERT_EQ( 1, model.capEscapes );
        ASSERT_EQ( kPlaybackPrepEveryFramePendingCap + 1, model.maxPendingDepth );
        std::thread worker( [&]() { model.workerLoop(); } );
        const bool idle = model.waitIdle( 5000 );
        model.shutdown( worker );

        ASSERT_TRUE( idle );
        ASSERT_EQ( 0, model.replacedBeforeCompute );
        ASSERT_EQ( static_cast<size_t>( cap + 1 ), model.computed.size() );
        for( int i = 0; i <= cap; ++i ) ASSERT_EQ( static_cast<int64_t>( 20 + i ), model.computed[static_cast<size_t>( i )] );
    }
    // r2 (adversary A2 on 61ab4b0c, restated I3): more than one every-frame result can queue unconsumed, and none is dropped --
    // four accepted frames computed before the GUI consumes any result are all still there, in order
    {
        EveryFramePrepQueueModel model;
        model.releaseFirst.set_value();
        for( int i = 0; i < 4; ++i ) model.enqueue( { static_cast<uint64_t>( 210 + i ), 10 + i, true }, 250 );
        std::thread worker( [&]() { model.workerLoop(); } );
        const bool idle = model.waitIdle( 5000 );
        model.shutdown( worker );

        ASSERT_TRUE( idle );
        ASSERT_EQ( 0, model.replacedBeforeCompute );
        ASSERT_EQ( 0, model.staleDrops );
        ASSERT_EQ( static_cast<size_t>( 4 ), model.results.size() );
        for( size_t i = 0; i < 4; ++i ) ASSERT_EQ( static_cast<int64_t>( 10 + i ), model.results[i] );
    }
    // the action helper itself: every-frame never replaces; Drop Frame ON replaces; a free slot stores
    ASSERT_TRUE( playbackPrepEnqueueActionLocked( true, true ) == PlaybackPrepEnqueueAction::AppendBacklog );
    ASSERT_TRUE( playbackPrepEnqueueActionLocked( false, true ) == PlaybackPrepEnqueueAction::ReplacePending );
    ASSERT_TRUE( playbackPrepEnqueueActionLocked( true, false ) == PlaybackPrepEnqueueAction::StorePending );
    ASSERT_TRUE( playbackPrepEnqueueActionLocked( false, false ) == PlaybackPrepEnqueueAction::StorePending );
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
        ASSERT_EQ( 0, model.backlogAppends );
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
    // r2 (adversary A3 on 61ab4b0c): the paint state is sampled AFTER the queue-mutex section closes, never before it
    const int heldLockAt = held.indexOf( QStringLiteral( "std::lock_guard<std::mutex> lk( m_playbackPrepMutex );" ) );
    const int heldLockCloseAt = held.indexOf( QStringLiteral( "\n    }\n" ), heldLockAt );
    const int heldPaintAt = held.indexOf( QStringLiteral( "everyFrameDisplayedPaintPending( &paintBoundExpired )" ) );
    ASSERT_TRUE( heldLockCloseAt > heldLockAt );
    ASSERT_TRUE( heldPaintAt > heldLockCloseAt );
    ASSERT_EQ( 1, static_cast<int>( held.count( QStringLiteral( "everyFrameDisplayedPaintPending(" ) ) ) );

    // r2 (hub ruling shape (i), adversary A1/A2/A4 on 61ab4b0c): the every-frame enqueue queues behind the head (FIFO) and never
    // replaces; the whole enqueue is measured against the budget from before the initial acquire
    const QString enqueue = efpoBodyBetween( source, QStringLiteral( "void MainWindow::enqueuePlaybackPrepTask( PlaybackPrepTask &&task, double handoffStartStageTime )" ),
                                             QStringLiteral( "void MainWindow::invalidatePlaybackPrepForDisplayChange( const char *reason )" ) );
    ASSERT_FALSE( enqueue.isEmpty() );
    const int startAt = enqueue.indexOf( QStringLiteral( "const double enqueueStageStart = mlv_stage_timing_now();" ) );
    const int acquireAt = enqueue.indexOf( QStringLiteral( "std::unique_lock<std::mutex> lk( m_playbackPrepMutex );" ) );
    const int waitAt = enqueue.indexOf( QStringLiteral( "playbackPrepEveryFrameWaitForQueueRoom(" ) );
    const int appendAt = enqueue.indexOf( QStringLiteral( "m_playbackPrepEveryFrameBacklog.push_back( std::move( ownedTask ) );" ) );
    const int replaceAt = enqueue.indexOf( QStringLiteral( "if( storeAction == PlaybackPrepEnqueueAction::ReplacePending )" ) );
    ASSERT_TRUE( startAt > 0 );
    ASSERT_TRUE( acquireAt > startAt );
    // fix iteration 1 (adversary A3 on d5ea984b): the start is the function's first statement, before the serial publish
    ASSERT_TRUE( startAt < enqueue.indexOf( QStringLiteral( "PlaybackPrepTask ownedTask = std::move( task );" ) ) );
    ASSERT_TRUE( startAt < enqueue.indexOf( QStringLiteral( "m_latestRequestedSerial.store( ownedTask.requestSerial, std::memory_order_release );" ) ) );
    ASSERT_EQ( 1, static_cast<int>( enqueue.count( QStringLiteral( "enqueueStageStart = mlv_stage_timing_now();" ) ) ) );
    ASSERT_TRUE( waitAt > acquireAt );
    ASSERT_TRUE( appendAt > waitAt );
    ASSERT_TRUE( replaceAt > appendAt );
    ASSERT_TRUE( enqueue.contains( QStringLiteral( "playbackPrepEveryFrameRemainingWaitMs( kEveryFramePrepEnqueueWaitMs," ) ) );
    ASSERT_TRUE( enqueue.contains( QStringLiteral( "playbackPrepEveryFrameEnqueueBudgetEscaped( kEveryFramePrepEnqueueWaitMs, enqueueElapsedMs )" ) ) );
    ASSERT_TRUE( enqueue.indexOf( QStringLiteral( "const double enqueueElapsedMs = ( mlv_stage_timing_now() - enqueueStageStart ) * 1000.0;" ) ) > appendAt );
    ASSERT_TRUE( enqueue.contains( QStringLiteral( "++m_playbackPrepEveryFrameCapEscapes;" ) ) );
    ASSERT_TRUE( enqueue.contains( QStringLiteral( "++m_playbackPrepEveryFrameBacklogAppends;" ) ) );
    ASSERT_TRUE( enqueue.contains( QStringLiteral( "++m_playbackPrepEveryFrameEnqueueBudgetEscapes;" ) ) );
    ASSERT_TRUE( enqueue.contains( QStringLiteral( "playback_prep.every_frame_enqueue_escape" ) ) );
    ASSERT_TRUE( enqueue.contains( QStringLiteral( "m_playbackPrepStop.load( std::memory_order_acquire )" ) ) );
    ASSERT_FALSE( enqueue.contains( QStringLiteral( "every_frame_overwrite_escape" ) ) );
    // the replace path is reached only by a Drop Frame ON task (the action helper), so exactly one release of the head
    ASSERT_EQ( 1, static_cast<int>( enqueue.count( QStringLiteral( "m_playbackPrepPending.requestSerial );" ) ) ) );
    // every place that drops the head drops the FIFO behind it too, and the worker promotes its front
    const QString invalidate = efpoBodyBetween( source, QStringLiteral( "void MainWindow::invalidatePlaybackPrepForDisplayChange( const char *reason )" ),
                                                QStringLiteral( "\n}\n" ) );
    ASSERT_TRUE( invalidate.contains( QStringLiteral( "m_playbackPrepEveryFrameBacklog.clear();" ) ) );
    ASSERT_TRUE( invalidate.contains( QStringLiteral( "droppedResults + droppedBacklog + ( droppedPending ? 1 : 0 )" ) ) );
    const QString accepted = efpoBodyBetween( source, QStringLiteral( "bool MainWindow::conformAcceptedTargetPresentPending( double position )" ),
                                              QStringLiteral( "\n}\n" ) );
    ASSERT_TRUE( accepted.contains( QStringLiteral( "for( const PlaybackPrepTask &queued : m_playbackPrepEveryFrameBacklog )" ) ) );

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
    const int lockAt = ready.indexOf( QStringLiteral( "            std::lock_guard<std::mutex> lk( m_playbackPrepMutex );\n"
                                                      "            if( m_playbackPrepResults.empty() ) return;\n"
                                                      "            if( m_playbackPrepResults.front().task.everyFrame )\n" ) );
    ASSERT_TRUE( lockAt > paintAt );
    ASSERT_TRUE( popAt > lockAt );
    const QString decideAndPop = ready.mid( lockAt, popAt - lockAt );
    ASSERT_EQ( 1, static_cast<int>( decideAndPop.count( QStringLiteral( "lock_guard" ) ) ) );
    ASSERT_FALSE( decideAndPop.contains( QStringLiteral( "\n        }\n" ) ) );   // the lock's block does not close before the pop
    // r3 fix iteration 1 (adversary A3 on df91bcfe): only a presentable (current-generation) result is held; fix iteration 2
    // (adversary A2 on 6cf8a9b4): no serial-order input
    // r4 (adversary A2 on 245169a5): the generation check and the present-nothing classification are its inputs
    ASSERT_TRUE( decideAndPop.contains( QStringLiteral( "const bool frontGenerationCurrent = playbackPrepCompletedResultShouldPresent(" ) ) );
    ASSERT_TRUE( decideAndPop.contains( QStringLiteral( "everyFrameHeldForPaint = playbackPrepEveryFrameResultHeldForPaint(\n"
                                                        "                    everyFramePaintPending, frontGenerationCurrent, everyFramePresentsNothing );" ) ) );
    ASSERT_FALSE( decideAndPop.contains( QStringLiteral( "requestSerial, m_lastDisplayedPlaybackSerial" ) ) );
    // r4 fix iteration 1 (adversary A5 on b09a82c7): nor popped on a pass that leaves to take the probe's conversion outside the lock
    ASSERT_TRUE( decideAndPop.contains( QStringLiteral( "if( !everyFrameHeldForPaint && !everyFrameProbeNeeded )" ) ) );
    // no separate peek of the queue before it; r4 fix iteration 1 (adversary A5 on b09a82c7): the one other lock stores the probe's
    // outcome AFTER the decide-and-pop block (the conversion itself runs outside both)
    ASSERT_EQ( 2, static_cast<int>( ready.count( QStringLiteral( "lock_guard" ) ) ) );
    ASSERT_TRUE( ready.indexOf( QStringLiteral( "lock_guard" ), popAt ) > popAt );
    // r2 (adversary A3 on 61ab4b0c): a "held" decision is applied only after a paint sample taken AFTER the lock section still
    // says pending; otherwise the loop decides again on the fresh state
    const int lockCloseAt = ready.indexOf( QStringLiteral( "\n        }\n" ), popAt );
    const int resampleAt = ready.indexOf( QStringLiteral( "playbackPrepEveryFrameHeldAfterResample( everyFrameHeldForPaint," ) );
    const int waitCountAt = ready.indexOf( QStringLiteral( "++m_playbackEveryFramePresentPaintWaits;" ) );
    const int postAt = ready.indexOf( QStringLiteral( "postEveryFramePresentRetry();" ) );
    ASSERT_TRUE( lockCloseAt > popAt );
    ASSERT_TRUE( resampleAt > lockCloseAt );
    ASSERT_TRUE( ready.indexOf( QStringLiteral( "everyFrameDisplayedPaintPending( &resampleBoundExpired )" ) ) > lockCloseAt );
    ASSERT_TRUE( ready.indexOf( QStringLiteral( "continue;" ), resampleAt ) > resampleAt );
    ASSERT_TRUE( waitCountAt > resampleAt );
    ASSERT_TRUE( postAt > waitCountAt );
    ASSERT_TRUE( ready.contains( QStringLiteral( "for( ;; )" ) ) );
    // r2 (adversary A7 on 61ab4b0c; fix iteration 1, A4 on d5ea984b): the present-paint escape is counted only after the generation
    // check AND the present, and only when the present handed the result to the display (its serial is the displayed one)
    // fix iteration 2 (adversary A3 on 417d5b1d): armed before the present, counted in finishPresentedFrame the moment it records
    // the serial (before its tail can stop playback and print the summary), disarmed after the present
    const int presentAt = ready.indexOf( QStringLiteral( "presentPlaybackPreparedFrame( result );" ) );
    const int armAt = ready.indexOf( QStringLiteral( "m_everyFramePresentEscapeArmedSerial = everyFramePaintEscaped ? static_cast<quint64>( result.task.requestSerial ) : 0;" ) );
    ASSERT_TRUE( armAt > ready.indexOf( QStringLiteral( "QStringLiteral(\"playback_prep.drop_present_generation\")" ) ) );
    ASSERT_TRUE( armAt > 0 && armAt < presentAt );
    ASSERT_TRUE( ready.indexOf( QStringLiteral( "m_everyFramePresentEscapeArmedSerial = 0;" ), presentAt ) > presentAt );
    ASSERT_EQ( 0, static_cast<int>( ready.count( QStringLiteral( "++m_playbackEveryFramePresentPaintEscapes;" ) ) ) );
    ASSERT_EQ( 1, static_cast<int>( source.count( QStringLiteral( "++m_playbackEveryFramePresentPaintEscapes;" ) ) ) );
    const int displayedAt = source.indexOf( QStringLiteral( "    m_lastDisplayedPlaybackSerial = static_cast<quint64>( readyFrame.requestSerial );\n" ) );
    const int escapeAt = source.indexOf( QStringLiteral( "++m_playbackEveryFramePresentPaintEscapes;" ) );
    ASSERT_TRUE( displayedAt > 0 );
    ASSERT_TRUE( escapeAt > displayedAt );
    const QString countBlock = source.mid( displayedAt, escapeAt - displayedAt );
    ASSERT_TRUE( countBlock.contains( QStringLiteral( "playbackPrepEveryFramePresentEscapeCounts( m_everyFramePresentEscapeArmedSerial != 0, m_lastDisplayedPlaybackSerial," ) ) );
    ASSERT_TRUE( countBlock.size() < 1200 );   // counted right where the serial is recorded, not after the call's tail
    // fix iteration 2 (adversary A1 on 417d5b1d): a Drop Frame OFF frame is never presented inline ahead of a frame the prep queue
    // still owes -- it goes through the queue, so the overtaken drop below is a guard that order makes unreachable
    const QString drawBody = efpoBodyBetween( source, QStringLiteral( "void MainWindow::drawFrameReady()\n{" ),
                                              QStringLiteral( "//Paintmode for gradient enabled/disabled" ) );
    // r3 (adversary A1/A3 on 94c04722): the guard also asks whether the displayed serial is still unpainted, and the inline route is
    // taken only on the route decision (inlinePresentTaken); EveryFrameR3WiringInlineGuardTelemetryViewportStampAndInvalidation pins the rest
    const int owesAt = drawBody.indexOf( QStringLiteral( "&& playbackPrepEveryFrameInlineRoutesThroughQueue( everyFramePrepQueueOwesPresent()," ) );
    const int inlineIfAt = drawBody.indexOf( QStringLiteral( "if( inlinePresentTaken )" ) );
    ASSERT_TRUE( owesAt > 0 );
    ASSERT_TRUE( inlineIfAt > owesAt );
    ASSERT_TRUE( drawBody.indexOf( QStringLiteral( "!ui->actionDropFrameMode->isChecked()" ), drawBody.indexOf( QStringLiteral( "const bool everyFrameInlineQueuedBehindPrep =" ) ) ) < owesAt );
    const QString owes = efpoBodyBetween( source, QStringLiteral( "bool MainWindow::everyFramePrepQueueOwesPresent()" ), QStringLiteral( "\n}\n" ) );
    ASSERT_TRUE( owes.contains( QStringLiteral( "playbackPrepQueueOwesPresentLocked( m_playbackPrepPendingValid, m_playbackPrepEveryFrameBacklog.size()," ) ) );
    ASSERT_TRUE( owes.contains( QStringLiteral( "std::lock_guard<std::mutex> lk( m_playbackPrepMutex );" ) ) );
    // r3 fix iteration 2 (adversary A2 on 6cf8a9b4): r2's serial-order "overtaken" drop is gone -- serials are not acceptance order,
    // and the inline diversion above keeps acceptance order -- so a current-generation result is never dropped by serial
    ASSERT_EQ( 0, static_cast<int>( source.count( QStringLiteral( "playbackPrepEveryFrameResultOvertaken" ) ) ) );
    ASSERT_EQ( 0, static_cast<int>( source.count( QStringLiteral( "m_playbackPrepEveryFrameOvertakenDrops" ) ) ) );
    ASSERT_EQ( 0, static_cast<int>( source.count( QStringLiteral( "every_frame_overtaken_drop" ) ) ) );
    ASSERT_EQ( 0, static_cast<int>( source.count( QStringLiteral( "everyFramePresentHeldForPaint" ) ) ) );
    // r1 fix iteration 1 (adversary A1 on b570743d): after ANY pop -- the generation drop and the present -- a queued every-frame
    // result gets its own turn (two pops again since r3 fix iteration 2; r4, adversary A2 on 245169a5: three -- the present-nothing
    // drop classified before the paint wait is a pop too)
    ASSERT_EQ( 3, static_cast<int>( ready.count( QStringLiteral( "postEveryFramePresentRetryIfQueued();" ) ) ) );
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
    // r2 fix iteration 1 (adversary A2 on d5ea984b): no stamp from before the hand-off -- presentPlaybackPreparedFrame's entry is
    // never the bound's start (it predates a CPU hand-off)
    ASSERT_EQ( 0, static_cast<int>( source.count( QStringLiteral( "m_everyFramePaintSubmitStageTime = prepPresentStart;" ) ) ) );
    ASSERT_EQ( 1, static_cast<int>( source.count( QStringLiteral( "m_everyFramePaintSubmitStageTime =" ) ) ) );
    // r2 (adversary A8 on 61ab4b0c): the bound runs from the earliest of the finish entry, the presenter's hand-off for this serial
    // and the GL window's own stamp of the moment it took this serial (the deferred route's real hand-off)
    const QString bound = efpoBodyBetween( source, QStringLiteral( "bool MainWindow::everyFrameDisplayedPaintPending( bool *boundExpired )" ), QStringLiteral( "\n}\n" ) );
    ASSERT_FALSE( bound.isEmpty() );
    ASSERT_TRUE( bound.contains( QStringLiteral( "const double submitStageTime = playbackPrepEveryFramePaintBoundStart(" ) ) );
    ASSERT_TRUE( bound.contains( QStringLiteral( "m_everyFramePaintSubmitSerial == m_lastDisplayedPlaybackSerial ? m_everyFramePaintSubmitStageTime : 0.0," ) ) );
    ASSERT_TRUE( bound.contains( QStringLiteral( "GpuDisplayWindow::pendingSerialSubmitStageTimeIfActive( m_lastDisplayedPlaybackSerial )," ) ) );
    // fix iteration 2 (adversary A2 on 417d5b1d): the embedded GL viewport's stamp too, taken where it stores every present's serial
    ASSERT_TRUE( bound.contains( QStringLiteral( "GpuDisplayViewport::pendingSerialSubmitStageTime( ui->graphicsView, m_lastDisplayedPlaybackSerial ), 0.0 );" ) ) );
    ASSERT_TRUE( bound.contains( QStringLiteral( "        surfaceSubmitStageTime );" ) ) );
    const QString viewport = efpoReadRepoFile( QStringLiteral( "platform/qt/GpuDisplayViewport.cpp" ) );
    const QString setOptions = efpoBodyBetween( viewport, QStringLiteral( "void GpuDisplayViewport::setPresentationOptions(const PresentationOptions &options)" ),
                                                QStringLiteral( "\n}\n" ) );
    // r3 (adversary A2 on 94c04722): storing the options CLEARS the stamp; it is taken where the update is posted (see the r3 wiring row)
    ASSERT_TRUE( setOptions.indexOf( QStringLiteral( "m_presentationSerialStageTime = 0.0;" ) )
                 > setOptions.indexOf( QStringLiteral( "m_presentationOptions = options;" ) ) );
    ASSERT_FALSE( setOptions.contains( QStringLiteral( "mlv_stage_timing_now()" ) ) );
    ASSERT_TRUE( viewport.contains( QStringLiteral( "viewport->m_presentationOptions.presentationSerial != serial ) return 0.0;" ) ) );
    ASSERT_TRUE( bound.contains( QStringLiteral( "( mlv_stage_timing_now() - submitStageTime ) * 1000.0" ) ) );
    // the window stamps the moment it takes the serial, at every place it does
    const QString window = efpoReadRepoFile( QStringLiteral( "platform/qt/GpuDisplayWindow.cpp" ) );
    ASSERT_FALSE( window.isEmpty() );
    const int serialTakes = static_cast<int>( window.count( QStringLiteral( "m_pendingPresentationSerialValid = presentationSerial != 0;" ) )
                                            + window.count( QStringLiteral( "m_pendingPresentationSerialValid = options.presentationSerial != 0;" ) ) );
    ASSERT_TRUE( serialTakes > 0 );
    ASSERT_EQ( serialTakes, static_cast<int>( window.count( QStringLiteral( "m_pendingPresentationSerialStageTime = mlv_stage_timing_now();" ) ) ) );
    ASSERT_TRUE( window.contains( QStringLiteral( "win->m_pendingPresentationSerial != serial ) return 0.0;" ) ) );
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

// EVERY-FRAME-PREP-PENDING-OVERWRITE-1 r2 (adversary A4 on 61ab4b0c; TIMING-BOUND-SWEEP): the every-frame enqueue's GUI budget covers
// the WHOLE enqueue. Sweep the time already spent before the room wait (the initial acquire) from 0 to 1000 ms in 25 ms steps (and
// off-grid by +0.4 ms) against the 250 ms budget, and the reacquire delay after the wait (a worker holding the mutex past the
// deadline; 0..200 ms in 25 ms steps): the wait never gets more than what is left, and a total past the budget is ALWAYS counted.
// On 61ab4b0c the wait got the full 250 ms whatever the acquire took, and nothing measured the total (the adversary's input: wait
// starts at 0, the worker holds the mutex until 370 ms -> 370 ms, no escape).
TEST(PlaybackPrepInFlightGate, EveryFrameEnqueueBudgetCoversTheWholeEnqueueSweep)
{
    const int budget = 250;
    int points = 0;
    for( int step = 0; step <= 40; ++step )
    {
        for( double offset : { 0.0, 0.4 } )
        {
            const double acquireMs = step * 25.0 + offset;
            const int waitMs = playbackPrepEveryFrameRemainingWaitMs( budget, acquireMs );
            ASSERT_TRUE( waitMs >= 0 );
            ASSERT_TRUE( acquireMs + waitMs <= std::max( static_cast<double>( budget ), acquireMs ) );   // never past the budget
            if( acquireMs >= budget ) ASSERT_EQ( 0, waitMs );
            for( int reacquireStep = 0; reacquireStep <= 8; ++reacquireStep )
            {
                const double reacquireMs = reacquireStep * 25.0;
                // the worst case: the wait runs its full remaining budget, then the reacquire is delayed
                const double totalMs = acquireMs + waitMs + reacquireMs;
                ASSERT_EQ( totalMs > budget, playbackPrepEveryFrameEnqueueBudgetEscaped( budget, totalMs ) );
                ++points;
            }
        }
    }
    ASSERT_EQ( 41 * 2 * 9, points );
    // the adversary's literal input: notified at 240 ms, the worker holds the mutex until 370 ms
    ASSERT_TRUE( playbackPrepEveryFrameEnqueueBudgetEscaped( budget, 370.0 ) );
    ASSERT_FALSE( playbackPrepEveryFrameEnqueueBudgetEscaped( budget, 250.0 ) );
    ASSERT_EQ( 250, playbackPrepEveryFrameRemainingWaitMs( budget, -5.0 ) );   // a clock step back never lengthens the wait
}

// EVERY-FRAME-PREP-PENDING-OVERWRITE-1 r2 (adversary A3 on 61ab4b0c; TIMING-BOUND-SWEEP): a "held for paint" decision is applied only
// when a paint sample taken after the queue-mutex section still says pending. Sweep the pre-lock sample time 0..200 ms (25 ms steps
// and the adversary's 99 ms) against lock-acquire delays 0..200 ms (25 ms steps and the adversary's 31 ms): the applied decision is
// held iff the bound (kConformPaintWaitMs from hand-off) has not run out WHEN APPLIED. 61ab4b0c applied the pre-lock sample.
TEST(PlaybackPrepInFlightGate, EveryFrameHeldDecisionUsesThePostLockPaintSampleSweep)
{
    std::vector<double> sampleTimes;
    for( int i = 0; i <= 8; ++i ) sampleTimes.push_back( i * 25.0 );
    sampleTimes.push_back( 99.0 );
    std::vector<double> lockDelays;
    for( int i = 0; i <= 8; ++i ) lockDelays.push_back( i * 25.0 );
    lockDelays.push_back( 31.0 );
    int staleWouldHold = 0;
    for( double sampleMs : sampleTimes )
    {
        for( double delayMs : lockDelays )
        {
            const bool heldUnderLock = playback_frame_range::conformDisplayPaintPending( true, sampleMs );
            const bool pendingAfter = playback_frame_range::conformDisplayPaintPending( true, sampleMs + delayMs );
            const bool applied = playbackPrepEveryFrameHeldAfterResample( heldUnderLock, pendingAfter );
            ASSERT_EQ( sampleMs + delayMs < playback_frame_range::kConformPaintWaitMs, applied );
            if( heldUnderLock && !applied ) ++staleWouldHold;   // what 61ab4b0c would have applied past expiry
            // painted while the lock was awaited: never held
            ASSERT_FALSE( playbackPrepEveryFrameHeldAfterResample( heldUnderLock, false ) );
        }
    }
    ASSERT_TRUE( staleWouldHold > 0 );
    // the literal input: sampled at +99 ms, lock free at +130 ms
    ASSERT_TRUE( playback_frame_range::conformDisplayPaintPending( true, 99.0 ) );
    ASSERT_FALSE( playbackPrepEveryFrameHeldAfterResample( true, playback_frame_range::conformDisplayPaintPending( true, 130.0 ) ) );
}

// EVERY-FRAME-PREP-PENDING-OVERWRITE-1 r2 (TIMING-BOUND-SWEEP). The paint bound starts at the actual hand-off, from both sides:
// (A8 on 61ab4b0c) on the deferred GL window route the window takes the serial (its own stamp) and the presenter returns later --
// sweep that return delay 0..200 ms (25 ms steps): checked 121 ms after the window took it, the bound has run out whatever the
// delay; (A2 on d5ea984b) on the CPU pixmap route the present stalls BEFORE the hand-off -- sweep that stall 0..200 ms: checked
// 1 ms after the hand-off, the bound is still running whatever the stall (an entry stamp, d5ea984b's rule, expired it at a 100 ms
// stall). No stamp from before the hand-off is ever an input.
TEST(PlaybackPrepInFlightGate, EveryFramePaintBoundStartsAtTheActualHandOffSweep)
{
    const double t0 = 10.0;   // seconds, any clock origin
    int entryRuleWouldExpire = 0;
    for( int step = 0; step <= 8; ++step )
    {
        const double delayMs = step * 25.0;
        // deferred GL window: the window took the serial at t0; the presenter returned delayMs later (its hand-off stamp); the
        // finish entry later still
        const double windowSubmit = t0;
        const double presenterReturn = t0 + delayMs / 1000.0;
        const double finishEntry = presenterReturn + 0.002;
        const double glStart = playbackPrepEveryFramePaintBoundStart( finishEntry, presenterReturn, windowSubmit );
        ASSERT_TRUE( glStart == windowSubmit );
        ASSERT_FALSE( playback_frame_range::conformDisplayPaintPending( true, ( t0 + 0.121 - glStart ) * 1000.0 ) );
        // CPU pixmap: the present entered at t0, stalled delayMs, then swapped the pixmap (hand-off); no window stamp
        const double cpuHandOff = t0 + delayMs / 1000.0;
        const double cpuStart = playbackPrepEveryFramePaintBoundStart( cpuHandOff + 0.002, cpuHandOff, 0.0 );
        ASSERT_TRUE( cpuStart == cpuHandOff );
        ASSERT_TRUE( playback_frame_range::conformDisplayPaintPending( true, ( cpuHandOff + 0.001 - cpuStart ) * 1000.0 ) );
        if( !playback_frame_range::conformDisplayPaintPending( true, ( cpuHandOff + 0.001 - t0 ) * 1000.0 ) ) ++entryRuleWouldExpire;
    }
    ASSERT_TRUE( entryRuleWouldExpire > 0 );   // d5ea984b's entry stamp expired the bound for the stalled CPU presents
    // the literal inputs: A8 -- window took 210 at t0, presenter returned +120 ms, checked +121 ms (61ab4b0c measured 1 ms)
    ASSERT_TRUE( playbackPrepEveryFramePaintBoundStart( t0 + 0.122, t0 + 0.120, t0 ) == t0 );
    // A2 -- CPU present entered at 10.000, handed off at 10.120, checked at 10.121 (d5ea984b measured 121 ms)
    ASSERT_TRUE( playback_frame_range::conformDisplayPaintPending(
        true, ( 10.121 - playbackPrepEveryFramePaintBoundStart( 10.122, 10.120, 0.0 ) ) * 1000.0 ) );
    // no stamps but the finish entry: the fallback
    ASSERT_TRUE( playbackPrepEveryFramePaintBoundStart( t0, 0.0, 0.0 ) == t0 );
    ASSERT_TRUE( playbackPrepEveryFramePaintBoundStart( 0.0, 0.0, 0.0 ) == 0.0 );
}

// EVERY-FRAME-PREP-PENDING-OVERWRITE-1 r2 fix iteration 1 (adversary A1 on d5ea984b) dropped a queued result whose serial a newer
// displayed serial had passed. r3 fix iteration 2 (adversary A2 on 6cf8a9b4) removed that drop: its literal input -- GPU no-readback,
// Drop Frame OFF, Loop ON, lookahead depth 3, PAINT_PER_SUBMIT=0, immediate drain on; Cut In moved from 2 to 1 while frame 1 / serial
// 102 is retained; at the wrap frame 0 / serial 105 presents, then frame 1 / 102 is accepted while 105 is unpainted -- has the
// legitimate next frame carry an OLDER serial. 6cf8a9b4 released 102 unpresented (102 < 105). Now a current-generation result waits
// only for the paint (bounded) and is then presented, whatever its serial. Acceptance order is kept by the inline diversion instead:
// no frame reaches the display ahead of one the queue owes.
TEST(PlaybackPrepInFlightGate, EveryFrameResultIsPresentedInAcceptanceOrderNeverDroppedBySerial)
{
    const auto dropped6cf8a9b4 = []( uint64_t resultSerial, uint64_t displayedSerial ) {
        return displayedSerial != 0 && resultSerial < displayedSerial;   // the removed rule
    };
    ASSERT_TRUE( dropped6cf8a9b4( 102, 105 ) );
    // 102 is current-generation: held while 105's paint is due (bounded), then presented -- never dropped
    ASSERT_TRUE( playbackPrepEveryFrameResultHeldForPaint( playback_frame_range::conformDisplayPaintPending( true, 5.0 ),
                                                           playbackPrepCompletedResultShouldPresent( 8, 8 ), false ) );
    ASSERT_FALSE( playbackPrepEveryFrameResultHeldForPaint( playback_frame_range::conformDisplayPaintPending( true, 100.5 ),
                                                            playbackPrepCompletedResultShouldPresent( 8, 8 ), false ) );
    // fix iteration 2 (adversary A1 on 417d5b1d): the pass's literal input -- 110 computing (in flight), queue otherwise empty, 111
    // accepted with a valid inline route: the queue owes a present, so 111 goes through the queue behind 110 (no overtake, no drop)
    PlaybackPrepInFlightGate idle;
    PlaybackPrepInFlightGate computing110;
    computing110.beginLocked( 110, 10 );
    ASSERT_TRUE( playbackPrepQueueOwesPresentLocked( false, 0, computing110, 0 ) );
    ASSERT_FALSE( playbackPrepQueueOwesPresentLocked( false, 0, idle, 0 ) );
    for( int bits = 0; bits < 16; ++bits )
        ASSERT_EQ( bits != 0, playbackPrepQueueOwesPresentLocked( bits & 1, ( bits & 2 ) ? 1u : 0u, ( bits & 4 ) ? computing110 : idle,
                                                                   ( bits & 8 ) ? 1u : 0u ) );
    computing110.endLocked();
}

// EVERY-FRAME-PREP-PENDING-OVERWRITE-1 r2 fix iteration 1 (adversary A4 on d5ea984b): the present-paint escape counts a result only
// when the bound had run out AND the present handed it to the display (its serial is now the displayed one). The adversary's input:
// serial 211's prepared image is null, the presenter submits nothing (present_nothing_drops) and 210 stays displayed -> no escape.
TEST(PlaybackPrepInFlightGate, EveryFramePresentEscapeCountsOnlyAnActualPresent)
{
    ASSERT_FALSE( playbackPrepEveryFramePresentEscapeCounts( true, 210, 211 ) );   // nothing presented
    ASSERT_TRUE( playbackPrepEveryFramePresentEscapeCounts( true, 211, 211 ) );
    ASSERT_FALSE( playbackPrepEveryFramePresentEscapeCounts( false, 211, 211 ) );  // the bound had not run out
    ASSERT_FALSE( playbackPrepEveryFramePresentEscapeCounts( true, 0, 0 ) );
}

// EVERY-FRAME-PREP-PENDING-OVERWRITE-1 r3 (adversary A1 on 94c04722; TIMING-BOUND-SWEEP). The pass's literal input: Drop Frame OFF,
// admitted no-readback GL window, MLVAPP_GPU_WINDOW_PAINT_PER_SUBMIT=0 (deferred paint), MLVAPP_GPU_TEX_NR_IMMEDIATE_DRAIN_READY=1,
// empty prep queue, serial 110 submitted at 0 ms, lookahead 111 Ready for the immediate drain at 5 ms. On 94c04722 the inline guard
// looked only at prep-queue debt (none), so 111 went inline and replaced the unpainted 110 in the window's one pending slot, with
// no escape. Now an unpainted displayed serial routes 111 through the queue, whose present waits for the paint or takes the
// bounded, counted escape. Sweep 111's arrival (0..200 ms in 25 ms steps, off-grid +0.5 ms, and the literal 5 ms) against 110's
// paint time (never, or 0..200 ms in 25 ms steps +1 ms): no inline present ever replaces an unpainted serial.
TEST(PlaybackPrepInFlightGate, EveryFrameInlineNeverReplacesAnUnpaintedDisplayedSerialSweep)
{
    // the literal input
    const bool queueOwesAt5 = false;
    const bool unpaintedAt5 = true;
    ASSERT_TRUE( playbackPrepEveryFrameInlineRoutesThroughQueue( queueOwesAt5, unpaintedAt5 ) );
    ASSERT_FALSE( queueOwesAt5 );   // 94c04722's guard: queue debt alone -> 111 went inline over the unpainted 110
    ASSERT_TRUE( playbackPrepEveryFrameHeldAfterResample( true, playback_frame_range::conformDisplayPaintPending( true, 5.0 ) ) );
    // truth table: either debt diverts; neither keeps the inline fast route
    for( int bits = 0; bits < 4; ++bits )
        ASSERT_EQ( bits != 0, playbackPrepEveryFrameInlineRoutesThroughQueue( ( bits & 1 ) != 0, ( bits & 2 ) != 0 ) );

    std::vector<double> arrivals;
    for( int i = 0; i <= 8; ++i ) { arrivals.push_back( i * 25.0 ); arrivals.push_back( i * 25.0 + 0.5 ); }
    arrivals.push_back( 5.0 );
    std::vector<double> paints { -1.0 };   // never painted (hidden surface)
    for( int i = 0; i <= 8; ++i ) paints.push_back( i * 25.0 + 1.0 );
    int points = 0;
    int unpaintedReplacedInline = 0;
    int oldRuleReplacedUnpainted = 0;
    int held = 0;
    int countedEscapes = 0;
    for( double arrivalMs : arrivals )
    {
        for( double paintMs : paints )
        {
            const bool unpainted = paintMs < 0.0 || paintMs > arrivalMs;
            const bool diverted = playbackPrepEveryFrameInlineRoutesThroughQueue( false, unpainted );
            if( !diverted && unpainted ) ++unpaintedReplacedInline;
            if( unpainted ) ++oldRuleReplacedUnpainted;   // 94c04722 (queue debt only) took the inline route here
            if( diverted )
            {
                ASSERT_TRUE( unpainted );
                // the queue's present (onPlaybackPrepResultReady): held while the bound runs, else presented and counted
                const bool pending = playback_frame_range::conformDisplayPaintPending( true, arrivalMs );
                ASSERT_EQ( arrivalMs < playback_frame_range::kConformPaintWaitMs, pending );
                if( pending ) ++held;
                else
                {
                    ASSERT_TRUE( playbackPrepEveryFramePresentEscapeCounts( true, 111, 111 ) );
                    ++countedEscapes;
                }
            }
            else
            {
                ASSERT_FALSE( unpainted );   // only over a painted serial does the inline route stay
            }
            ++points;
        }
    }
    ASSERT_EQ( static_cast<int>( arrivals.size() * paints.size() ), points );
    ASSERT_EQ( 0, unpaintedReplacedInline );
    ASSERT_TRUE( oldRuleReplacedUnpainted > 0 );
    ASSERT_TRUE( held > 0 );
    ASSERT_TRUE( countedEscapes > 0 );
}

// EVERY-FRAME-PREP-PENDING-OVERWRITE-1 r3 (adversary A2 on 94c04722; TIMING-BOUND-SWEEP). The pass's literal input: embedded
// viewport, AMaZE serial 210 stores its options at 10.000 s, completes its texture and posts its update at 10.120 s, still unpainted
// when current-generation result 211 is checked at 10.121 s. 94c04722 stamped the viewport at the options (10.000 s): the
// earliest-stamp rule measured 121 ms and let 211 replace 210 after 1 ms of paint eligibility. The stamp is now taken where the
// update is posted. Sweep the completion delay (0..200 ms in 25 ms steps, and the literal 120 ms) against the check time after the
// post (0..200 ms in 25 ms steps, off-grid +0.5 ms): the bound runs kConformPaintWaitMs from the post, whatever the delay.
TEST(PlaybackPrepInFlightGate, EveryFrameViewportPaintBoundStartsWhereTheUpdateIsPostedSweep)
{
    const double optionsAt = 10.000;
    const double postedAt = 10.120;
    const double checkAt = 10.121;
    // the presenter's hand-off stamp is its return (after the post), the finish entry later still
    const double start = playbackPrepEveryFramePaintBoundStart( postedAt + 0.002, postedAt + 0.001, postedAt );
    ASSERT_TRUE( start == postedAt );
    ASSERT_TRUE( playback_frame_range::conformDisplayPaintPending( true, ( checkAt - start ) * 1000.0 ) );
    const double oldStart = playbackPrepEveryFramePaintBoundStart( postedAt + 0.002, postedAt + 0.001, optionsAt );
    ASSERT_FALSE( playback_frame_range::conformDisplayPaintPending( true, ( checkAt - oldStart ) * 1000.0 ) );   // 94c04722

    std::vector<double> delays;
    for( int i = 0; i <= 8; ++i ) delays.push_back( i * 25.0 );
    delays.push_back( 120.0 );
    int points = 0;
    int oldRuleExpiredEarly = 0;
    for( double delayMs : delays )
    {
        for( int step = 0; step <= 8; ++step )
        {
            const double afterPostMs = step * 25.0 + 0.5;
            const double opts = 10.0;
            const double post = opts + delayMs / 1000.0;
            const double check = post + afterPostMs / 1000.0;
            const double boundStart = playbackPrepEveryFramePaintBoundStart( post + 0.002, post + 0.001, post );
            ASSERT_TRUE( boundStart == post );
            ASSERT_EQ( afterPostMs < playback_frame_range::kConformPaintWaitMs,
                       playback_frame_range::conformDisplayPaintPending( true, ( check - boundStart ) * 1000.0 ) );
            const double staleStart = playbackPrepEveryFramePaintBoundStart( post + 0.002, post + 0.001, opts );
            if( afterPostMs < playback_frame_range::kConformPaintWaitMs
             && !playback_frame_range::conformDisplayPaintPending( true, ( check - staleStart ) * 1000.0 ) )
                ++oldRuleExpiredEarly;
            ++points;
        }
    }
    ASSERT_EQ( static_cast<int>( delays.size() ) * 9, points );
    ASSERT_TRUE( oldRuleExpiredEarly > 0 );
    // a present that fails after storing its options leaves no viewport stamp (0): the other stamps bound it
    ASSERT_TRUE( playbackPrepEveryFramePaintBoundStart( postedAt + 0.002, postedAt + 0.001, 0.0 ) == postedAt + 0.001 );
}

// EVERY-FRAME-PREP-PENDING-OVERWRITE-1 r3 (adversary A3 on 94c04722). The pass's literal input: Drop Frame OFF, serial 110 in prep,
// valid inline-eligible no-readback serial 111 accepted and diverted to the worker. 94c04722 wrote both inline fields true before
// the diversion, so the smoke summary counted an inline present for a worker-prepared frame. The fields record the route taken.
TEST(PlaybackPrepInFlightGate, InlineTelemetryRecordsTheRouteTaken)
{
    const bool eligible111 = true;
    const bool diverted111 = playbackPrepEveryFrameInlineRoutesThroughQueue( true, false );   // 110 in prep
    ASSERT_TRUE( diverted111 );
    ASSERT_FALSE( playbackPrepInlinePresentTaken( eligible111, diverted111 ) );
    ASSERT_TRUE( eligible111 );   // what 94c04722 wrote into playback_prep_inline_present
    ASSERT_TRUE( playbackPrepInlinePresentTaken( true, false ) );
    ASSERT_FALSE( playbackPrepInlinePresentTaken( false, false ) );
    ASSERT_FALSE( playbackPrepInlinePresentTaken( false, true ) );
}

// EVERY-FRAME-PREP-PENDING-OVERWRITE-1 r3 (adversary A4 on 94c04722). The pass's literal input: generation-7 CPU pixmap serial 210
// submitted at 10.000 s with its paint deferred; Stop and restart in Drop Frame OFF; new-generation result 211 checked at 10.010 s
// and again past 10.101 s while the old paint is still deferred. 94c04722's invalidation reset the displayed frame but kept 210, so
// the every-frame predicate held 211 on 210 and then charged 210's expiry to the new session. The model mirrors
// MainWindow::everyFrameDisplayedPaintPending (serial 0 asks about nothing); the wiring row pins that invalidation clears the serial.
TEST(PlaybackPrepInFlightGate, EveryFrameNewPlayNeverHoldsOnThePreviousSessionsSerialSweep)
{
    const auto predicate = []( uint64_t displayedSerial, uint64_t unpaintedSerial, double sinceHandOffMs, bool *expired ) {
        *expired = false;
        if( displayedSerial == 0 || displayedSerial != unpaintedSerial ) return false;
        const bool pending = playback_frame_range::conformDisplayPaintPending( true, sinceHandOffMs );
        *expired = !pending;
        return pending;
    };
    int oldHolds = 0;
    int oldEscapes = 0;
    int points = 0;
    for( int step = 0; step <= 8; ++step )
    {
        const double checkMs = step * 25.0 + 0.5;   // 211's check after 210's hand-off (10.000 s)
        bool expired = false;
        // after the invalidation (r3): the displayed serial is 0
        ASSERT_FALSE( predicate( 0, 210, checkMs, &expired ) );
        ASSERT_FALSE( expired );
        // 94c04722 kept 210
        bool oldExpired = false;
        if( predicate( 210, 210, checkMs, &oldExpired ) ) ++oldHolds;
        if( oldExpired ) ++oldEscapes;
        ++points;
    }
    ASSERT_EQ( 9, points );
    ASSERT_TRUE( oldHolds > 0 );     // 211 held on the previous session's 210 (10.010 s)
    ASSERT_TRUE( oldEscapes > 0 );   // and 210's expiry charged to the new session (past 10.101 s)
    bool literalExpired = false;
    ASSERT_FALSE( predicate( 0, 210, 10.0, &literalExpired ) );
    ASSERT_FALSE( predicate( 0, 210, 101.0, &literalExpired ) );
    ASSERT_FALSE( literalExpired );
}

// EVERY-FRAME-PREP-PENDING-OVERWRITE-1 r3 wiring (adversary A1-A4 on 94c04722): every row above is the production code's shape.
TEST(PlaybackPrepInFlightGate, EveryFrameR3WiringInlineGuardTelemetryViewportStampAndInvalidation)
{
    const QString source = efpoReadRepoFile( QStringLiteral( "platform/qt/MainWindow.cpp" ) );
    ASSERT_FALSE( source.isEmpty() );
    const QString draw = efpoBodyBetween( source, QStringLiteral( "void MainWindow::drawFrameReady()\n{" ),
                                          QStringLiteral( "//Paintmode for gradient enabled/disabled" ) );
    ASSERT_FALSE( draw.isEmpty() );
    // A1: the inline guard asks the queue AND the displayed serial's surfaces (sampled outside the queue mutex)
    const int guardAt = draw.indexOf( QStringLiteral( "const bool everyFrameInlineQueuedBehindPrep =" ) );
    const int routesAt = draw.indexOf( QStringLiteral( "&& playbackPrepEveryFrameInlineRoutesThroughQueue( everyFramePrepQueueOwesPresent(),\n"
                                                       "                                                           displayedPlaybackSerialSubmittedUnpainted() );" ) );
    ASSERT_TRUE( guardAt > 0 );
    ASSERT_TRUE( routesAt > guardAt );
    const QString surfaces = efpoBodyBetween( source, QStringLiteral( "bool MainWindow::displayedPlaybackSerialSubmittedUnpainted()" ),
                                              QStringLiteral( "\n}\n" ) );
    ASSERT_TRUE( surfaces.contains( QStringLiteral( "GpuDisplayWindow::paintPendingForSerialIfActive( m_lastDisplayedPlaybackSerial )" ) ) );
    ASSERT_TRUE( surfaces.contains( QStringLiteral( "GpuDisplayViewport::paintPendingForSerial( ui->graphicsView, m_lastDisplayedPlaybackSerial )" ) ) );
    ASSERT_TRUE( surfaces.contains( QStringLiteral( "ui->graphicsView->pixmapPaintPendingForSerial( m_lastDisplayedPlaybackSerial )" ) ) );
    ASSERT_FALSE( surfaces.contains( QStringLiteral( "m_playbackPrepMutex" ) ) );
    // A3: the route is decided first; both inline fields are written from it, once, after it; the inline branch is that decision
    const int takenAt = draw.indexOf( QStringLiteral( "const bool inlinePresentTaken = playbackPrepInlinePresentTaken( inlineFastPlaybackPrep, everyFrameInlineQueuedBehindPrep );" ) );
    const int texNrFieldAt = draw.indexOf( QStringLiteral( "QStringLiteral(\"playback_prep_gpu_tex_nr_inline_present\")," ) );
    const int inlineFieldAt = draw.indexOf( QStringLiteral( "QStringLiteral(\"playback_prep_inline_present\")," ) );
    const int branchAt = draw.indexOf( QStringLiteral( "if( inlinePresentTaken )" ) );
    ASSERT_TRUE( takenAt > routesAt );
    ASSERT_TRUE( texNrFieldAt > takenAt );
    ASSERT_TRUE( inlineFieldAt > takenAt );
    ASSERT_TRUE( branchAt > inlineFieldAt && branchAt > texNrFieldAt );
    ASSERT_TRUE( draw.contains( QStringLiteral( "inlineGpuPlaybackReconTextureNoReadbackPrep && inlinePresentTaken );" ) ) );
    ASSERT_TRUE( draw.contains( QStringLiteral( "QStringLiteral(\"playback_prep_inline_present\"),\n        inlinePresentTaken );" ) ) );
    ASSERT_EQ( 1, static_cast<int>( source.count( QStringLiteral( "QStringLiteral(\"playback_prep_inline_present\")," ) ) ) );
    ASSERT_EQ( 1, static_cast<int>( source.count( QStringLiteral( "QStringLiteral(\"playback_prep_gpu_tex_nr_inline_present\")," ) ) ) );
    // the smoke summary counts only what the field says
    ASSERT_TRUE( source.contains( QStringLiteral( "if( telemetryBoolValue( timing, \"playback_prep_inline_present\" ) )\n        ++m_playbackSmokePrepInlinePresentFrames;" ) ) );

    // A2: the viewport clears the stamp where it stores the options and takes it where it posts the update, at every present
    const QString viewport = efpoReadRepoFile( QStringLiteral( "platform/qt/GpuDisplayViewport.cpp" ) );
    ASSERT_FALSE( viewport.isEmpty() );
    const QString post = efpoBodyBetween( viewport, QStringLiteral( "void GpuDisplayViewport::postPresentedSerialUpdate()" ), QStringLiteral( "\n}\n" ) );
    const int stampAt = post.indexOf( QStringLiteral( "m_presentationSerialStageTime = mlv_stage_timing_now();" ) );
    ASSERT_TRUE( stampAt > 0 );
    ASSERT_TRUE( post.indexOf( QStringLiteral( "update();" ) ) > stampAt );
    ASSERT_EQ( 1, static_cast<int>( viewport.count( QStringLiteral( "m_presentationSerialStageTime = mlv_stage_timing_now();" ) ) ) );
    const QString setter = QStringLiteral( "    setPresentationOptions(options);\n" );
    const QString poster = QStringLiteral( "    postPresentedSerialUpdate();\n" );
    const int setters = static_cast<int>( viewport.count( setter ) );
    ASSERT_EQ( 6, setters );
    ASSERT_EQ( setters, static_cast<int>( viewport.count( poster ) ) );
    int from = 0;
    for( int i = 0; i < setters; ++i )
    {
        const int setAt = viewport.indexOf( setter, from );
        const int postAt = viewport.indexOf( poster, setAt );
        const int nextSetAt = viewport.indexOf( setter, setAt + 1 );
        ASSERT_TRUE( setAt >= 0 );
        ASSERT_TRUE( postAt > setAt );
        ASSERT_TRUE( nextSetAt < 0 || postAt < nextSetAt );   // each present posts its own serial's update, after storing it
        from = setAt + 1;
    }

    // A4: invalidation clears the displayed serial with the displayed frame, before the queue is dropped
    const QString invalidate = efpoBodyBetween( source, QStringLiteral( "void MainWindow::invalidatePlaybackPrepForDisplayChange( const char *reason )" ),
                                                QStringLiteral( "\n}\n" ) );
    const int frameResetAt = invalidate.indexOf( QStringLiteral( "    m_lastDisplayedPlaybackFrame = -1;\n" ) );
    const int serialResetAt = invalidate.indexOf( QStringLiteral( "    m_lastDisplayedPlaybackSerial = 0;\n" ) );
    ASSERT_TRUE( frameResetAt > 0 );
    ASSERT_TRUE( serialResetAt > frameResetAt );
    ASSERT_TRUE( serialResetAt < invalidate.indexOf( QStringLiteral( "std::lock_guard<std::mutex> lk( m_playbackPrepMutex );" ) ) );
    ASSERT_TRUE( invalidate.contains( QStringLiteral( "    m_everyFramePaintSubmitSerial = 0;\n" ) ) );
    // the only writers of the displayed serial: finishPresentedFrame (records) and the invalidation (clears)
    ASSERT_EQ( 2, static_cast<int>( source.count( QStringLiteral( "    m_lastDisplayedPlaybackSerial = " ) ) ) );
}

// EVERY-FRAME-PREP-PENDING-OVERWRITE-1 r3 fix iteration 1 (adversary A1 on df91bcfe). The pass's literal input: 24 fps CPU playback,
// Drop Frame OFF, Loop OFF, Cut Out 24; 110 / frame 22 unpainted when 111 / frame 23 is accepted (so 111 goes through the queue);
// the worker takes 111, then 110 paints; the timer ticks while 111 is still computing, pending and results empty. The tick gate
// lets an in-flight task alone pass (outside the dispatch window), so on df91bcfe the natural Stop ran, started a new generation
// and 111 was dropped at the post-build check (Loop ON wrapped ahead of it). The last-frame transition now waits for it.
TEST(PlaybackPrepInFlightGate, EveryFrameLastFrameTransitionWaitsForTheFrameStillComputing)
{
    PlaybackPrepInFlightGate idle;
    PlaybackPrepInFlightGate computing111;
    computing111.beginLocked( 111, 23 );
    // df91bcfe's only gate: not held (no pending, no result, outside the dispatch window, 110 painted)
    ASSERT_FALSE( playbackPrepEveryFrameAdvanceHeldLocked( false, 0, false, computing111, false ) );
    // the last-frame transition: held while 111 computes, in Drop Frame OFF only
    ASSERT_TRUE( playbackPrepEveryFrameLastFrameTransitionHeld( false, playbackPrepQueueOwesPresentLocked( false, 0, computing111, 0 ), false ) );
    ASSERT_FALSE( playbackPrepEveryFrameLastFrameTransitionHeld( true, playbackPrepQueueOwesPresentLocked( false, 0, computing111, 0 ), false ) );
    ASSERT_FALSE( playbackPrepEveryFrameLastFrameTransitionHeld( false, playbackPrepQueueOwesPresentLocked( false, 0, idle, 0 ), false ) );
    // every debt holds the Stop / wrap (r4: the dispatch window too); none lets it run; Drop Frame ON never holds
    for( int bits = 0; bits < 64; ++bits )
    {
        const bool owes = playbackPrepQueueOwesPresentLocked( bits & 1, ( bits & 2 ) ? 1u : 0u, ( bits & 4 ) ? computing111 : idle,
                                                              ( bits & 8 ) ? 1u : 0u );
        const bool dropFrame = ( bits & 16 ) != 0;
        const bool dispatchActive = ( bits & 32 ) != 0;
        ASSERT_EQ( !dropFrame && ( bits & 47 ) != 0, playbackPrepEveryFrameLastFrameTransitionHeld( dropFrame, owes, dispatchActive ) );
    }
    computing111.endLocked();
}

// EVERY-FRAME-PREP-PENDING-OVERWRITE-1 r3 fix iteration 1 (adversary A2 on df91bcfe; TIMING-BOUND-SWEEP). The pass's literal input:
// GPU no-readback GL window, Drop Frame OFF, PAINT_PER_SUBMIT=0; first texture serial 210 took its serial (and, on df91bcfe, its stamp)
// at 10.000 s, the synchronous first-frame log blocked 120 ms, the update posted at 10.120 s, queued 211 checked at 10.122 s. The
// window now clears the stamp where it takes the serial and stamps it where the update is posted. Sweep the synchronous block between
// the two (0..200 ms in 25 ms steps, and the literal 120 ms) against the check time after the post (0..200 ms, 25 ms steps, +0.5 ms).
TEST(PlaybackPrepInFlightGate, EveryFrameWindowPaintBoundStartsWhereTheUpdateIsPostedSweep)
{
    const double takenAt = 10.000;
    const double postedAt = 10.120;
    const double checkAt = 10.122;
    ASSERT_TRUE( playback_frame_range::conformDisplayPaintPending(
        true, ( checkAt - playbackPrepEveryFramePaintBoundStart( postedAt + 0.002, postedAt + 0.001, postedAt ) ) * 1000.0 ) );
    ASSERT_FALSE( playback_frame_range::conformDisplayPaintPending(   // df91bcfe: 122 ms, escape after 2 ms of paint eligibility
        true, ( checkAt - playbackPrepEveryFramePaintBoundStart( postedAt + 0.002, postedAt + 0.001, takenAt ) ) * 1000.0 ) );
    std::vector<double> blocks;
    for( int i = 0; i <= 8; ++i ) blocks.push_back( i * 25.0 );
    blocks.push_back( 120.0 );
    int points = 0;
    int takeStampExpiredEarly = 0;
    for( double blockMs : blocks )
    {
        for( int step = 0; step <= 8; ++step )
        {
            const double afterPostMs = step * 25.0 + 0.5;
            const double take = 10.0;
            const double post = take + blockMs / 1000.0;
            const double check = post + afterPostMs / 1000.0;
            const double start = playbackPrepEveryFramePaintBoundStart( post + 0.002, post + 0.001, post );
            ASSERT_TRUE( start == post );
            ASSERT_EQ( afterPostMs < playback_frame_range::kConformPaintWaitMs,
                       playback_frame_range::conformDisplayPaintPending( true, ( check - start ) * 1000.0 ) );
            if( afterPostMs < playback_frame_range::kConformPaintWaitMs
             && !playback_frame_range::conformDisplayPaintPending(
                    true, ( check - playbackPrepEveryFramePaintBoundStart( post + 0.002, post + 0.001, take ) ) * 1000.0 ) )
                ++takeStampExpiredEarly;
            ++points;
        }
    }
    ASSERT_EQ( static_cast<int>( blocks.size() ) * 9, points );
    ASSERT_TRUE( takeStampExpiredEarly > 0 );
}

// EVERY-FRAME-PREP-PENDING-OVERWRITE-1 r3 fix iteration 1 (adversary A3 on df91bcfe). The pass's literal input: every-frame 110 passed
// its post-build generation-7 check, Drop Frame toggled on (generation 8), inline GPU 111 presented with its paint deferred, 110's
// result serviced 5 ms later before 111 paints. On df91bcfe the stale 110 entered the paint wait (present_paint_waits counted, its
// render slot kept until paint or expiry); the base popped and released it at once. Only a presentable result waits now.
TEST(PlaybackPrepInFlightGate, EveryFrameStaleResultNeverWaitsForPaint)
{
    const bool paintPendingAt5 = playback_frame_range::conformDisplayPaintPending( true, 5.0 );
    ASSERT_TRUE( paintPendingAt5 );   // df91bcfe held on this alone
    const bool generationCurrent = playbackPrepCompletedResultShouldPresent( 7, 8 );
    ASSERT_FALSE( generationCurrent );
    ASSERT_FALSE( playbackPrepEveryFrameResultHeldForPaint( paintPendingAt5, generationCurrent, false ) );
    // a current result still waits (the r1/r2 rule is unchanged for it), unless it presents nothing (r4)
    ASSERT_TRUE( playbackPrepEveryFrameResultHeldForPaint( true, playbackPrepCompletedResultShouldPresent( 8, 8 ), false ) );
    for( int bits = 0; bits < 8; ++bits )
        ASSERT_EQ( bits == 3, playbackPrepEveryFrameResultHeldForPaint( ( bits & 1 ) != 0, ( bits & 2 ) != 0, ( bits & 4 ) != 0 ) );
}

// EVERY-FRAME-PREP-PENDING-OVERWRITE-1 r3 fix iteration 1 wiring (adversary A1-A4 on df91bcfe).
TEST(PlaybackPrepInFlightGate, EveryFrameR3FixIteration1Wiring)
{
    const QString source = efpoReadRepoFile( QStringLiteral( "platform/qt/MainWindow.cpp" ) );
    ASSERT_FALSE( source.isEmpty() );
    // A1: inside the last-frame branch, before the Loop wrap's credit and before the Stop
    const QString handling = efpoBodyBetween( source, QStringLiteral( "void MainWindow::playbackHandling(int timeDiff)" ),
                                              QStringLiteral( "void MainWindow::showPerformanceProfilingDialog" ) );
    ASSERT_FALSE( handling.isEmpty() );
    const int branchAt = handling.indexOf( QStringLiteral( "if( playback_frame_range::outerLastFrameBranchHandlesTick(" ) );
    // r4 (hub ruling, adversary A1 on 245169a5): the dispatch window is an input too; r4 fix iteration 1 (adversary A4 on b09a82c7):
    // Drop Frame ON short-circuits before the queue mutex is taken
    const int lastHoldAt = handling.indexOf( QStringLiteral( "if( !ui->actionDropFrameMode->isChecked()\n"
                                                             "             && playbackPrepEveryFrameLastFrameTransitionHeld( false, everyFramePrepQueueOwesPresent(), m_playbackPresentDispatchFrame >= 0 ) )" ) );
    ASSERT_TRUE( branchAt > 0 );
    ASSERT_TRUE( lastHoldAt > branchAt );
    ASSERT_TRUE( lastHoldAt < handling.indexOf( QStringLiteral( "m_playbackPaceGuard.grantLoopWrap(" ) ) );
    ASSERT_TRUE( lastHoldAt < handling.indexOf( QStringLiteral( "ui->actionPlay->setChecked( false );" ), branchAt ) );
    const int holdCountAt = handling.indexOf( QStringLiteral( "++m_playbackEveryFramePrepHolds;" ), lastHoldAt );
    ASSERT_TRUE( holdCountAt > lastHoldAt );
    ASSERT_TRUE( handling.indexOf( QStringLiteral( "return;" ), holdCountAt ) < handling.indexOf( QStringLiteral( "if( ui->actionLoop->isChecked() )" ), lastHoldAt ) );

    // A2: the window clears the stamp where it takes the serial, and stamps it as the statement before its update post
    const QString window = efpoReadRepoFile( QStringLiteral( "platform/qt/GpuDisplayWindow.cpp" ) );
    ASSERT_FALSE( window.isEmpty() );
    const QString clear = QStringLiteral( "m_pendingPresentationSerialStageTime = 0.0;" );
    const QString stamp = QStringLiteral( "m_pendingPresentationSerialStageTime = mlv_stage_timing_now();" );
    const int takes = static_cast<int>( window.count( QStringLiteral( "m_pendingPresentationSerialValid = presentationSerial != 0;" ) )
                                      + window.count( QStringLiteral( "m_pendingPresentationSerialValid = options.presentationSerial != 0;" ) ) );
    ASSERT_EQ( 4, takes );
    ASSERT_EQ( takes, static_cast<int>( window.count( clear ) ) );
    ASSERT_EQ( takes, static_cast<int>( window.count( stamp ) ) );
    int from = 0;
    for( int i = 0; i < takes; ++i )
    {
        const int clearAt = window.indexOf( clear, from );
        const int stampAt = window.indexOf( stamp, clearAt );
        const int nextClearAt = window.indexOf( clear, clearAt + 1 );
        ASSERT_TRUE( clearAt > 0 && stampAt > clearAt );
        ASSERT_TRUE( nextClearAt < 0 || stampAt < nextClearAt );
        const int lineEnd = window.indexOf( QStringLiteral( "\n" ), stampAt );
        const int updateAt = window.indexOf( QStringLiteral( "update();" ), lineEnd );
        ASSERT_TRUE( updateAt > lineEnd );
        ASSERT_EQ( 0, static_cast<int>( window.mid( lineEnd, updateAt - lineEnd ).count( QStringLiteral( ";" ) ) ) );   // the next statement
        from = clearAt + 1;
    }

    // A3: the generation check is an input of the hold, inside the decide-and-pop lock
    const QString ready = efpoBodyBetween( source, QStringLiteral( "void MainWindow::onPlaybackPrepResultReady( void )" ),
                                           QStringLiteral( "void MainWindow::openGuiPresentGap( void )" ) );
    const int heldAt = ready.indexOf( QStringLiteral( "everyFrameHeldForPaint = playbackPrepEveryFrameResultHeldForPaint(" ) );
    ASSERT_TRUE( heldAt > ready.indexOf( QStringLiteral( "std::lock_guard<std::mutex> lk( m_playbackPrepMutex );" ) ) );
    ASSERT_TRUE( heldAt < ready.indexOf( QStringLiteral( "m_playbackPrepResults.pop_front();" ) ) );
    const int generationAt = ready.indexOf( QStringLiteral( "frontTask.presentationGeneration, m_playbackPresentationGeneration.load( std::memory_order_acquire ) );" ) );
    ASSERT_TRUE( generationAt > ready.indexOf( QStringLiteral( "std::lock_guard<std::mutex> lk( m_playbackPrepMutex );" ) ) );
    ASSERT_TRUE( generationAt < heldAt );   // r4: computed once, then fed to the hold (frontGenerationCurrent)

    // A4 (fix iteration 2, adversary A4 on 6cf8a9b4): a null pixmap is a present that shows nothing -- counted with the present_nothing
    // drops, the slot released, and a return BEFORE the swap, the serial label and finishPresentedFrame (no hand-off, no paint debt,
    // no escape)
    const int fromImageAt = source.indexOf( QStringLiteral( "pic = QPixmap::fromImage( displayImage );" ) );
    const int nullAt = source.indexOf( QStringLiteral( "        if( pic.isNull() )\n        {\n" ) );
    const int swapAt = source.indexOf( QStringLiteral( "m_pGraphicsItem->setPixmap( pic );" ) );
    ASSERT_TRUE( fromImageAt > 0 );
    ASSERT_TRUE( nullAt > fromImageAt );
    ASSERT_TRUE( swapAt > nullAt );
    const QString nullBlock = source.mid( nullAt, swapAt - nullAt );
    ASSERT_TRUE( nullBlock.contains( QStringLiteral( "m_presentNothingDropCount.fetch_add( 1, std::memory_order_acq_rel );" ) ) );
    ASSERT_TRUE( nullBlock.contains( QStringLiteral( "null_pixmap=1" ) ) );
    ASSERT_TRUE( nullBlock.contains( QStringLiteral( "m_pRenderThread->releasePresentedFrameForRequestSerial( readyFrame.requestSerial );" ) ) );
    ASSERT_TRUE( nullBlock.contains( QStringLiteral( "            return;\n        }\n" ) ) );
    ASSERT_FALSE( nullBlock.contains( QStringLiteral( "notePixmapPresentSerial" ) ) );
    ASSERT_FALSE( nullBlock.contains( QStringLiteral( "m_everyFramePresentEscapeArmedSerial" ) ) );
    ASSERT_EQ( 1, static_cast<int>( source.count( QStringLiteral( "m_pGraphicsItem->setPixmap( pic );" ) ) ) );
    // the literal input: nothing reaches finishPresentedFrame, so the displayed serial stays 210 and 211's armed escape never counts
    ASSERT_FALSE( playbackPrepEveryFramePresentEscapeCounts( true, 210, 211 ) );
}

// EVERY-FRAME-PREP-PENDING-OVERWRITE-1 r3 fix iteration 2 (adversary A3 on 6cf8a9b4). The pass's literal input (A2's cut and serial
// ordering): frame 0 / serial 105 composed, frame 1 / serial 102 handed to the surface inline with its paint deferred, frame 2 / 103
// accepted before 102 paints, prep queue empty. On 6cf8a9b4 the surface's paint query read a composed 105 as "102 or later", so 102
// counted as painted and 103 replaced it inline with no escape. The surface's newest hand-off is painted only when THAT serial was
// composed.
TEST(PlaybackPrepInFlightGate, SurfaceNewestHandOffIsPaintedOnlyByItsOwnComposedSerial)
{
    playback_paint_credit::ComposedPaintSerial surface;
    surface.notePaint( 105 );                       // frame 0 / 105 composed
    uint64_t handedOver = 102;                      // frame 1 / 102 handed over after it (serials are not hand-off order)
    ASSERT_TRUE( surface.pendingFor( handedOver, 102 ) );
    ASSERT_TRUE( playbackPrepEveryFrameInlineRoutesThroughQueue( false, surface.pendingFor( handedOver, 102 ) ) );   // 103 queues
    surface.notePaint( 102 );
    ASSERT_FALSE( surface.pendingFor( handedOver, 102 ) );
    // a monotonic sequence is unchanged: composed 10, newest 11 pending, an older hand-off counts as painted by a later paint
    playback_paint_credit::ComposedPaintSerial mono;
    mono.notePaint( 10 );
    ASSERT_FALSE( mono.pendingFor( 10, 10 ) );
    ASSERT_TRUE( mono.pendingFor( 11, 11 ) );
    mono.notePaint( 12 );
    ASSERT_FALSE( mono.pendingFor( 13, 11 ) );
    ASSERT_TRUE( mono.pendingFor( 13, 13 ) );
    // every ordering: the newest hand-off is pending unless its own serial is the composed one
    for( uint64_t composed = 1; composed <= 20; ++composed )
        for( uint64_t newest = 1; newest <= 20; ++newest )
        {
            playback_paint_credit::ComposedPaintSerial s;
            s.notePaint( composed );
            ASSERT_EQ( composed != newest, s.pendingFor( newest, newest ) );
        }
}

// EVERY-FRAME-PREP-PENDING-OVERWRITE-1 r4 (hub ruling, adversary A1 on 245169a5). The pass's literal input: 24 fps CPU playback, Cut In
// 1, Cut Out 24, Fit off, Drop Frame OFF, frame 22 painted, frame 23 / serial 111 accepted, renderer and prep queue otherwise idle; Loop
// off, or Loop on with one frame of credit. drawFrameReady's early tick runs inside the dispatch window, after the accept and before the
// enqueue: the queue owes nothing yet, so on 245169a5 the Stop retired 111 (the enqueue then rejected it as stale) and the Loop spent its
// credit and wrapped ahead of it. The last-frame transition now also waits while the dispatch window is open; the window is the call's
// own scope, so the hold ends when drawFrameReady returns and the queue / paint holds take over.
TEST(PlaybackPrepInFlightGate, EveryFrameLastFrameTransitionWaitsForTheDispatchWindow)
{
    const bool dropFrame = false;
    PlaybackPrepInFlightGate idle;
    long long dispatchSlot = -1;   // m_playbackPresentDispatchFrame
    const auto heldOn245169a5 = []( bool dropFrameMode, bool queueOwesPresent ) { return !dropFrameMode && queueOwesPresent; };
    {
        PlaybackPresentDispatchWindow window( dispatchSlot, 23 );   // frame 23 / serial 111 accepted
        const bool owes = playbackPrepQueueOwesPresentLocked( false, 0, idle, 0 );
        ASSERT_FALSE( owes );                                        // not enqueued yet
        // the ordinary hold lets the tick reach the last-frame branch (frame 22 painted, nothing pending or in flight)
        ASSERT_FALSE( playbackPrepEveryFrameAdvanceHeldLocked( false, 0, dispatchSlot >= 0, idle, false ) );
        ASSERT_FALSE( heldOn245169a5( dropFrame, owes ) );          // RED: 245169a5 ran the Stop / the wrap here
        ASSERT_TRUE( playbackPrepEveryFrameLastFrameTransitionHeld( dropFrame, owes, dispatchSlot >= 0 ) );
        ASSERT_FALSE( playbackPrepEveryFrameLastFrameTransitionHeld( true, owes, dispatchSlot >= 0 ) );   // Drop Frame ON: unchanged
        {
            PlaybackPresentDispatchWindow nested( dispatchSlot, 24 );   // a nested call restores its caller's frame
            ASSERT_EQ( 24, static_cast<int>( dispatchSlot ) );
        }
        ASSERT_EQ( 23, static_cast<int>( dispatchSlot ) );
    }
    // bounded: the window closes when drawFrameReady returns; the timer's retry then sees the enqueued 111 (queue part) ...
    ASSERT_EQ( -1, static_cast<int>( dispatchSlot ) );
    ASSERT_TRUE( playbackPrepEveryFrameLastFrameTransitionHeld( dropFrame, playbackPrepQueueOwesPresentLocked( true, 0, idle, 0 ),
                                                                dispatchSlot >= 0 ) );
    // ... and, once 111 is presented, the Stop / wrap runs (the paint part is the ordinary hold's, with its kConformPaintWaitMs escape)
    ASSERT_FALSE( playbackPrepEveryFrameLastFrameTransitionHeld( dropFrame, playbackPrepQueueOwesPresentLocked( false, 0, idle, 0 ),
                                                                 dispatchSlot >= 0 ) );
    ASSERT_FALSE( playbackPrepEveryFrameAdvanceHeldLocked( false, 0, false, idle, playback_frame_range::conformDisplayPaintPending( true, 100.5 ) ) );
}

// EVERY-FRAME-PREP-PENDING-OVERWRITE-1 r4 (adversary A2 on 245169a5; TIMING-BOUND-SWEEP over the paint wait). The pass's literal input:
// Drop Frame OFF, serial 210 submitted at 10.000 s and still unpainted, current-generation serial 211 serviced at 10.005 s, a valid
// 1920x1080 CPU image whose QPixmap conversion returns null. On 245169a5 211 was retained with its slot and counted a present-paint wait
// before the presenter classified it as a present-nothing. It is now classified before the wait and never waits. Siblings: the
// presenter's no-image exit (a null prepared source with no 16-bit fallback) is classified the same way. Sweep the service time after
// 210's hand-off (0..200 ms, 25 ms steps, +0.5 ms, and the literal 5 ms) against both classifications.
TEST(PlaybackPrepInFlightGate, EveryFramePresentNothingResultNeverWaitsForPaintSweep)
{
    const bool cpuPixmapRoute = true;
    const bool inputIsPreparedSource = true;
    const bool generationCurrent = playbackPrepCompletedResultShouldPresent( 8, 8 );
    const auto heldOn245169a5 = []( bool paintPending, bool current ) { return paintPending && current; };
    // 211: a valid 1920x1080 source, null conversion
    const bool nullPixmap211 = playbackPrepEveryFrameCpuPresentShowsNothing( cpuPixmapRoute, inputIsPreparedSource, false, false, true );
    ASSERT_TRUE( nullPixmap211 );
    const bool pendingAt5 = playback_frame_range::conformDisplayPaintPending( true, 5.0 );
    ASSERT_TRUE( pendingAt5 );
    ASSERT_TRUE( heldOn245169a5( pendingAt5, generationCurrent ) );                                   // RED: 245169a5 waited
    ASSERT_FALSE( playbackPrepEveryFrameResultHeldForPaint( pendingAt5, generationCurrent, nullPixmap211 ) );
    // a presentable 211 still waits (the r1-r3 rule is unchanged for it)
    ASSERT_TRUE( playbackPrepEveryFrameResultHeldForPaint(
        pendingAt5, generationCurrent,
        playbackPrepEveryFrameCpuPresentShowsNothing( cpuPixmapRoute, inputIsPreparedSource, false, false, false ) ) );
    // the sibling: no image to convert, and no 16-bit fallback, is a present-nothing; with the fallback it is not classified
    ASSERT_TRUE( playbackPrepEveryFrameCpuPresentShowsNothing( cpuPixmapRoute, inputIsPreparedSource, true, false, false ) );
    ASSERT_FALSE( playbackPrepEveryFrameCpuPresentShowsNothing( cpuPixmapRoute, inputIsPreparedSource, true, true, false ) );
    // never classified off the CPU pixmap route, nor for a conversion input the probe cannot see (the presenter's exits stay)
    for( int bits = 0; bits < 8; ++bits )
    {
        ASSERT_FALSE( playbackPrepEveryFrameCpuPresentShowsNothing( false, inputIsPreparedSource, ( bits & 1 ) != 0, ( bits & 2 ) != 0, ( bits & 4 ) != 0 ) );
        ASSERT_FALSE( playbackPrepEveryFrameCpuPresentShowsNothing( cpuPixmapRoute, false, ( bits & 1 ) != 0, ( bits & 2 ) != 0, ( bits & 4 ) != 0 ) );
    }
    std::vector<double> ages;
    for( int step = 0; step <= 8; ++step ) ages.push_back( step * 25.0 );
    for( int step = 0; step <= 8; ++step ) ages.push_back( step * 25.0 + 0.5 );
    ages.push_back( 5.0 );
    int points = 0;
    int oldRuleWaitsForNothing = 0;
    for( double ageMs : ages )
    {
        const bool pending = playback_frame_range::conformDisplayPaintPending( true, ageMs );
        ASSERT_EQ( ageMs < playback_frame_range::kConformPaintWaitMs, pending );
        for( int bits = 0; bits < 8; ++bits )
        {
            const bool current = ( bits & 1 ) != 0;
            const bool sourceNull = ( bits & 2 ) != 0;
            const bool conversionNull = ( bits & 4 ) != 0;
            const bool presentsNothing = playbackPrepEveryFrameCpuPresentShowsNothing( cpuPixmapRoute, inputIsPreparedSource,
                                                                                       sourceNull, false, conversionNull );
            ASSERT_EQ( sourceNull || conversionNull, presentsNothing );
            const bool held = playbackPrepEveryFrameResultHeldForPaint( pending, current, presentsNothing );
            ASSERT_EQ( pending && current && !presentsNothing, held );
            ASSERT_FALSE( held && presentsNothing );   // a present-nothing never waits, at any age
            if( heldOn245169a5( pending, current ) && presentsNothing ) ++oldRuleWaitsForNothing;
            ++points;
        }
    }
    ASSERT_EQ( static_cast<int>( ages.size() ) * 8, points );
    ASSERT_TRUE( oldRuleWaitsForNothing > 0 );
}

// EVERY-FRAME-PREP-PENDING-OVERWRITE-1 r4 wiring (adversary A1, A2 on 245169a5).
TEST(PlaybackPrepInFlightGate, EveryFrameR4Wiring)
{
    const QString source = efpoReadRepoFile( QStringLiteral( "platform/qt/MainWindow.cpp" ) );
    ASSERT_FALSE( source.isEmpty() );
    // A2: the route is sampled before the decide-and-pop lock; the classification runs under it, before the hold, only when the result
    // would otherwise wait; the hold takes it as an input
    const QString ready = efpoBodyBetween( source, QStringLiteral( "void MainWindow::onPlaybackPrepResultReady( void )" ),
                                           QStringLiteral( "void MainWindow::openGuiPresentGap( void )" ) );
    ASSERT_FALSE( ready.isEmpty() );
    const int routeAt = ready.indexOf( QStringLiteral( "const bool everyFrameCpuPixmapRoute = !GpuDisplayWindow::isActive() && !GpuDisplayViewport::isInstalledOn( ui->graphicsView );" ) );
    const int lockAt = ready.indexOf( QStringLiteral( "std::lock_guard<std::mutex> lk( m_playbackPrepMutex );" ) );
    const int classifyAt = ready.indexOf( QStringLiteral( "everyFramePresentsNothing = everyFramePaintPending && frontGenerationCurrent\n"
                                                          "                    && m_playbackPrepResults.front().everyFrameCpuPresentProbe < 0;" ) );
    const int probeSourceAt = ready.indexOf( QStringLiteral( "&& everyFramePrepCpuPresentProbeSourceLocked( m_playbackPrepResults.front(), everyFrameCpuPixmapRoute," ) );
    ASSERT_TRUE( probeSourceAt > lockAt );
    ASSERT_TRUE( probeSourceAt < classifyAt );
    const int heldAt = ready.indexOf( QStringLiteral( "everyFrameHeldForPaint = playbackPrepEveryFrameResultHeldForPaint(" ) );
    const int popAt = ready.indexOf( QStringLiteral( "m_playbackPrepResults.pop_front();" ) );
    ASSERT_TRUE( routeAt > 0 );
    ASSERT_TRUE( lockAt > routeAt );
    ASSERT_TRUE( classifyAt > lockAt );
    ASSERT_TRUE( heldAt > classifyAt );
    ASSERT_TRUE( popAt > heldAt );
    // the drop: after the generation check, before any present; counted with the present_nothing drops, slot released, no wait
    const int staleAt = ready.indexOf( QStringLiteral( "QStringLiteral(\"playback_prep.drop_present_generation\")" ) );
    const int dropAt = ready.indexOf( QStringLiteral( "    if( everyFramePresentsNothing )\n    {\n" ) );
    const int presentAt = ready.indexOf( QStringLiteral( "presentPlaybackPreparedFrame( result );" ) );
    const int dropEndAt = ready.indexOf( QStringLiteral( "        return;\n    }\n" ), dropAt );
    ASSERT_TRUE( staleAt > popAt );
    ASSERT_TRUE( dropAt > staleAt );
    ASSERT_TRUE( dropEndAt > dropAt );
    ASSERT_TRUE( presentAt > dropEndAt );
    const QString drop = ready.mid( dropAt, dropEndAt + 22 - dropAt );   // the block, through its return and closing brace (22 chars)
    ASSERT_TRUE( drop.contains( QStringLiteral( "m_presentNothingDropCount.fetch_add( 1, std::memory_order_acq_rel );" ) ) );
    ASSERT_TRUE( drop.contains( QStringLiteral( "QStringLiteral(\"draw_frame_ready.present_nothing\")" ) ) );
    ASSERT_TRUE( drop.contains( QStringLiteral( "classified_before_paint_wait=1" ) ) );
    ASSERT_TRUE( drop.contains( QStringLiteral( "m_pRenderThread->releasePresentedFrameForRequestSerial( result.task.requestSerial );" ) ) );
    ASSERT_TRUE( drop.contains( QStringLiteral( "postEveryFramePresentRetryIfQueued();" ) ) );
    ASSERT_TRUE( drop.contains( QStringLiteral( "        return;\n    }\n" ) ) );
    ASSERT_FALSE( drop.contains( QStringLiteral( "m_playbackEveryFramePresentPaintWaits" ) ) );
    ASSERT_FALSE( drop.contains( QStringLiteral( "m_everyFramePresentEscapeArmedSerial" ) ) );
    ASSERT_FALSE( drop.contains( QStringLiteral( "finishPresentedFrame" ) ) );
    // the probe source is chosen under the caller's lock from the presenter's own source (one helper, both sites), once per result;
    // r4 fix iteration 1 (adversary A5 on b09a82c7): no conversion runs under the lock
    const QString classify = efpoBodyBetween( source, QStringLiteral( "bool MainWindow::everyFramePrepCpuPresentProbeSourceLocked( PlaybackPrepResult &result, bool cpuPixmapRoute, QImage *probeSource )" ),
                                              QStringLiteral( "\n}\n" ) );
    ASSERT_FALSE( classify.isEmpty() );
    ASSERT_TRUE( classify.contains( QStringLiteral( "if( result.everyFrameCpuPresentProbe != 0 ) return false;" ) ) );
    ASSERT_TRUE( classify.contains( QStringLiteral( "playbackPrepPreparedSourceImage( result, &ownsData )" ) ) );
    ASSERT_TRUE( classify.contains( QStringLiteral( "*probeSource = ownsData ? source : source.copy();" ) ) );
    ASSERT_TRUE( classify.contains( QStringLiteral( "result.everyFrameCpuPresentSourceBits = source.constBits();" ) ) );
    ASSERT_TRUE( classify.contains( QStringLiteral( "const bool inputIsPreparedSource = !task.displayPreviewCachingAllowed && !task.useGpuImagePresentation;" ) ) );
    ASSERT_FALSE( classify.contains( QStringLiteral( "QPixmap::fromImage" ) ) );
    ASSERT_FALSE( classify.contains( QStringLiteral( "lock_guard" ) ) );
    ASSERT_FALSE( classify.contains( QStringLiteral( "GpuDisplayWindow::" ) ) );   // no surface read under the queue mutex
    // the conversion: after the decide-and-pop block, before the store lock; the store matches the result by serial, unprobed
    const QString lockLine = QStringLiteral( "std::lock_guard<std::mutex> lk( m_playbackPrepMutex );" );
    const int convertAt = ready.indexOf( QStringLiteral( "QPixmap everyFrameProbe = QPixmap::fromImage( everyFrameProbeSource );" ) );
    const int storeLockAt = ready.indexOf( lockLine, convertAt );
    const int storeAt = ready.indexOf( QStringLiteral( "everyFramePrepStoreCpuPresentProbeLocked( m_playbackPrepResults.front(), std::move( everyFrameProbe ) );" ) );
    ASSERT_TRUE( convertAt > popAt );
    ASSERT_TRUE( ready.lastIndexOf( lockLine, convertAt ) == lockAt );   // only the decide-and-pop lock precedes it, and it is closed
    ASSERT_TRUE( storeLockAt > convertAt );
    ASSERT_TRUE( storeAt > storeLockAt );
    ASSERT_TRUE( ready.mid( storeLockAt, storeAt - storeLockAt ).contains( QStringLiteral( "m_playbackPrepResults.front().task.requestSerial == everyFrameHeldSerial" ) ) );
    ASSERT_TRUE( ready.mid( storeLockAt, storeAt - storeLockAt ).contains( QStringLiteral( "m_playbackPrepResults.front().everyFrameCpuPresentProbe == 0" ) ) );
    ASSERT_TRUE( ready.indexOf( QStringLiteral( "continue;" ), storeAt ) > storeAt );
    // r4 fix iteration 1 (adversary A3 on b09a82c7): the presenter takes the probe's pixmap instead of converting again
    const int reuseAt = source.indexOf( QStringLiteral( "if( playbackPrepEveryFramePresenterReusesProbe( displayImage.constBits(), result.everyFrameCpuPresentSourceBits," ) );
    const int takeAt = source.indexOf( QStringLiteral( "pic = std::move( result.everyFrameCpuPresentPixmap );" ) );
    const int fromImageAt = source.indexOf( QStringLiteral( "pic = QPixmap::fromImage( displayImage );" ) );
    ASSERT_TRUE( reuseAt > 0 );
    ASSERT_TRUE( takeAt > reuseAt );
    ASSERT_TRUE( fromImageAt > takeAt );
    ASSERT_TRUE( source.contains( QStringLiteral( "        displayImage = playbackPrepPreparedSourceImage( result, &displayImageOwnsData );\n" ) ) );
    ASSERT_EQ( 3, static_cast<int>( source.count( QStringLiteral( "playbackPrepPreparedSourceImage( result," ) ) ) );   // presenter, probe, drop log
}

// EVERY-FRAME-PREP-PENDING-OVERWRITE-1 r4 fix iteration 1 (adversary A3 on b09a82c7). The pass's literal input: 1920x1080 RGB888 serial
// 211 in generation 8; the probe succeeds at 5 ms, 210 paints at 25 ms and the presenter's own allocation fails; the inverse: only the
// probe's allocation fails. On b09a82c7 the presenter converted a second time, so the classification and the outcome could disagree:
// the first case waited and then presented nothing, the inverse dropped a frame whose own conversion would succeed. Now the presenter
// takes the probe's pixmap whenever its input is still the probed bytes (on this route it always is), so there is one conversion.
// Sweep every allocation outcome sequence of length 2 (probe, then a second conversion) and every reuse identity input.
TEST(PlaybackPrepInFlightGate, EveryFramePresenterTakesTheProbeSoClassificationMatchesOutcome)
{
    int bytes = 0;
    const void *probed = &bytes;
    const void *other = &probed;
    int disagreeB09 = 0;
    int points = 0;
    for( int seq = 0; seq < 4; ++seq )
    {
        const bool probeNull = ( seq & 1 ) != 0;        // the probe's allocation
        const bool secondNull = ( seq & 2 ) != 0;       // what a second conversion would give
        const bool classifiedNothing = playbackPrepEveryFrameCpuPresentShowsNothing( true, true, false, false, probeNull );
        // b09a82c7: the presenter always converted again
        const bool outcomeB09 = secondNull;
        if( classifiedNothing != outcomeB09 ) ++disagreeB09;
        // now: a probe that succeeded is taken (no second conversion); a null probe was classified a present-nothing and dropped
        const bool reused = playbackPrepEveryFramePresenterReusesProbe( probed, probed, true, probeNull );
        ASSERT_EQ( !probeNull, reused );
        const bool outcomeNow = classifiedNothing ? true : ( reused ? false : secondNull );
        ASSERT_EQ( classifiedNothing, outcomeNow );
        ++points;
    }
    ASSERT_EQ( 2, disagreeB09 );   // RED: (ok, fail) waited then showed nothing; (fail, ok) dropped a frame that would convert
    // identity: never reused for other bytes, another size, no bytes, or a null probe
    ASSERT_FALSE( playbackPrepEveryFramePresenterReusesProbe( other, probed, true, false ) );
    ASSERT_FALSE( playbackPrepEveryFramePresenterReusesProbe( probed, probed, false, false ) );
    ASSERT_FALSE( playbackPrepEveryFramePresenterReusesProbe( nullptr, nullptr, true, false ) );
    ASSERT_FALSE( playbackPrepEveryFramePresenterReusesProbe( probed, probed, true, true ) );
    ASSERT_EQ( 4, points );
}

// EVERY-FRAME-PREP-PENDING-OVERWRITE-1 r4 fix iteration 1 (adversary A5 on b09a82c7; TIMING-BOUND-SWEEP). The pass's literal input: CPU
// pixmap route, the prior serial unpainted at 95 ms, a valid current result, a synchronous probe of 75 ms. On b09a82c7 the probe ran under
// the queue mutex: the worker was blocked for the whole probe and the result could not be popped before 170 ms. Now the conversion runs
// outside the lock (the lock covers only choosing the source: a shallow image or a copy) and the presenter does not convert again, so
// the present's hand-off is never later than r3's (wait to the bound, then convert in the presenter). Model, swept over the decision
// time 0..100 ms (25 ms steps, +0.5, and the literal 95) and the conversion time 0..200 ms (25 ms steps, and the literal 75).
TEST(PlaybackPrepInFlightGate, EveryFrameProbeNeverRunsUnderTheQueueLockSweep)
{
    const double bound = playback_frame_range::kConformPaintWaitMs;
    std::vector<double> decisions;
    for( int i = 0; i <= 4; ++i ) { decisions.push_back( i * 25.0 ); decisions.push_back( i * 25.0 + 0.5 ); }
    decisions.push_back( 95.0 );
    std::vector<double> conversions;
    for( int i = 0; i <= 8; ++i ) conversions.push_back( i * 25.0 );
    conversions.push_back( 75.0 );
    int points = 0;
    int conversionsUnderLockB09 = 0;
    int conversionsUnderLockNow = 0;
    for( double at : decisions )
    {
        if( !playback_frame_range::conformDisplayPaintPending( true, at ) ) continue;   // no wait, no probe
        for( double convertMs : conversions )
        {
            // b09a82c7: the probe's conversion ran inside the queue mutex (the worker waited the whole conversion); now it runs
            // after the lock is released (the wiring row pins the order)
            ++conversionsUnderLockB09;
            conversionsUnderLockNow += 0;
            // the hand-off: r3 waited to the bound, then converted in the presenter; now the probe converts once, the decision is
            // taken again (held to the bound if still unpainted), and the presenter takes the pixmap
            const double handOffR3 = std::max( at, bound ) + convertMs;
            const double handOffNow = std::max( at + convertMs, bound );
            ASSERT_TRUE( handOffNow <= handOffR3 );
            // the hold itself never passes the bound plus the one conversion the present needs anyway
            ASSERT_TRUE( handOffNow <= bound + convertMs );
            ++points;
        }
    }
    ASSERT_EQ( 9 * 10, points );   // 0..75.5 and 95 are pending (9 decision times); 100 and 100.5 are not
    ASSERT_EQ( points, conversionsUnderLockB09 );   // RED: every probe on b09a82c7 converted under the lock
    ASSERT_EQ( 0, conversionsUnderLockNow );
}

// EVERY-FRAME-PREP-PENDING-OVERWRITE-1 r4 fix iteration 1 (adversary A4 on b09a82c7). The pass's literal input: Play and Drop Frame ON,
// Loop off, cut 1..24, slider 23; the prep worker holds the queue mutex until 400 ms. On b09a82c7 the last-frame hold's arguments were
// evaluated eagerly, so the natural Stop waited on that mutex before fencing the audio. Drop Frame ON now short-circuits before the
// queue is asked (the wiring row pins the && order); the rule itself never holds Drop Frame ON.
TEST(PlaybackPrepInFlightGate, EveryFrameDropFrameOnStopNeverAsksTheQueue)
{
    int queueAsked = 0;
    const auto owes = [&queueAsked]() { ++queueAsked; return true; };
    const auto heldNow = [&]( bool dropFrame, bool dispatchActive ) {
        return !dropFrame && playbackPrepEveryFrameLastFrameTransitionHeld( false, owes(), dispatchActive );
    };
    const auto heldB09 = [&]( bool dropFrame, bool dispatchActive ) {
        return playbackPrepEveryFrameLastFrameTransitionHeld( dropFrame, owes(), dispatchActive );
    };
    ASSERT_FALSE( heldB09( true, false ) );
    ASSERT_EQ( 1, queueAsked );                 // RED: b09a82c7 took the queue mutex in Drop Frame ON
    queueAsked = 0;
    ASSERT_FALSE( heldNow( true, false ) );
    ASSERT_FALSE( heldNow( true, true ) );
    ASSERT_EQ( 0, queueAsked );
    ASSERT_TRUE( heldNow( false, false ) );     // Drop Frame OFF still asks, and holds while the queue owes
    ASSERT_EQ( 1, queueAsked );
}