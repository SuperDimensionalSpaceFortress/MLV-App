// ASYNC-SINGLEFRAME-1141-1: a single-frame export decodes the open clip on a worker while its dialog pumps the GUI thread.
// These tests run the code MainWindow uses (platform/qt/ExportClipHold.h) with the real pump, barrier and export runner.
// MainWindow cannot be built headless, so the ExportClipHoldWiring tests only read source text. The cases that need a real
// sampler generation are in tests/pipeline/test_export_clip_hold_sampler.cpp.
#include "../common/minitest.h"
#include "../common/repo_paths.h"

#include "../../platform/qt/ExportClipHold.h"
#include "../../platform/qt/LookAssistLifecyclePolicy.h"
#include "../../platform/qt/SingleFrameExportRunner.h"

#include <QCoreApplication>
#include <QElapsedTimer>
#include <QEvent>
#include <QEventLoop>
#include <QFile>
#include <QFileOpenEvent>
#include <QMetaObject>
#include <QObject>
#include <QProcess>
#include <QRegularExpression>
#include <QSemaphore>
#include <QStandardPaths>
#include <QString>
#include <QStringList>
#include <QTemporaryDir>
#include <QTextStream>
#include <QTimer>
#include <QVector>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <functional>
#include <memory>
#include <new>
#include <stdexcept>
#include <vector>

using look_assist_pump::AnalysisPump;
using look_assist_pump::AnalysisWorker;

namespace
{

QString readSource( const char *relative )
{
    const QString path = repo_file_path( QString::fromLatin1( relative ) );
    QFile file( path );
    if( path.isEmpty() || !file.open( QIODevice::ReadOnly | QIODevice::Text ) ) return QString();
    QTextStream in( &file );
    return in.readAll();
}

// The function whose definition starts at the signature, to its closing brace at column 0.
QString functionBody( const QString &source, const char *signature )
{
    const int at = source.indexOf( QString::fromLatin1( signature ) );
    if( at < 0 ) return QString();
    const int end = source.indexOf( QStringLiteral( "\n}\n" ), at );
    return end > at ? source.mid( at, end - at ) : QString();
}

// The class of ExportClipHold.h whose definition starts at the text, with its closing brace at column 0.
QString classText( const char *start )
{
    const QString end = QStringLiteral( "\n};\n" );
    const QString source = readSource( "platform/qt/ExportClipHold.h" );
    const int from = source.indexOf( QString::fromLatin1( start ) );
    const int to = from < 0 ? -1 : source.indexOf( end, from );
    return to > from ? source.mid( from, to - from ) + end : QString();
}

bool pumpEventsUntil( const std::function<bool()> &done, int timeoutMs )
{
    QElapsedTimer clock;
    clock.start();
    while( !done() && clock.elapsed() < timeoutMs ) QCoreApplication::processEvents( QEventLoop::WaitForMoreEvents, 10 );
    return done();
}

// A failed assertion releases nothing, so a job never waits for its test without a bound.
constexpr int kJobWaitMs = 10000;

struct FakeReceipt
{
};

// MainWindow's Auto Play Next wait on a fake clock, with the real ticket. As there, `ready` ends the wait when it settles.
struct NextClipWait
{
    AnalysisPump &pump;
    const bool &exportInProgress;
    std::chrono::steady_clock::time_point now{};
    look_assist_lifecycle::NextClipAdmission admission{ [this]() { return now; } };
    bool waiting = false;
    const FakeReceipt *pending = nullptr;
    int playStarts = 0;
    int startsDuringExport = 0;
    int refusals = 0;

    NextClipWait( AnalysisPump &thePump, const bool &theFlag ) : pump( thePump ), exportInProgress( theFlag ) {}

    void begin( const FakeReceipt *receipt )
    {
        admission.begin();
        waiting = true;
        pending = receipt;
    }

    void resume( const FakeReceipt *receipt )
    {
        export_clip_hold::resumeAutoPlayNext( pump, exportInProgress, waiting, pending, receipt, [this]()
        {
            admission.complete( pump, admission.ticket(),
                [this]() { waiting = false; pending = nullptr; return true; },
                [this]() { ++playStarts; if( exportInProgress ) ++startsDuringExport; },
                [this]() { ++refusals; } );
        } );
    }
};

} // namespace

TEST(ExportClipHold, ThePumpsClipQuestionsCoverTheExport)
{
    AnalysisPump pump;
    bool exportInProgress = false;
    ASSERT_FALSE( pump.clipIsHeld() );
    ASSERT_FALSE( pump.arrivedWhileClipIsHeld() );
    export_clip_hold::DialogHold hold( pump, exportInProgress );
    ASSERT_TRUE( exportInProgress );
    ASSERT_TRUE( pump.clipIsHeld() );
    ASSERT_TRUE( pump.arrivedWhileClipIsHeld() );
    hold.release();
    ASSERT_FALSE( exportInProgress );
    ASSERT_FALSE( pump.clipIsHeld() );
    ASSERT_FALSE( pump.arrivedWhileClipIsHeld() );

    // An open session holds the clip from timers, but the session's own GUI-side steps are no arrival.
    AnalysisWorker worker;
    pump.beginSession( &worker );
    ASSERT_TRUE( pump.clipIsHeld() );
    ASSERT_FALSE( pump.arrivedWhileClipIsHeld() );
    pump.endSession();
}

namespace
{

// The refresh that the wait for the Dual ISO calibration asks for, as MainWindow::requestFrameRefresh runs it: every 5 ms while the
// clip is busy, and the look that draws also resets the clip's frame cache. On a fake clock with the real hold and the real step, for
// each open of an export, its length, the callback's delay and the end of the wait: the looks that reset during an export, plus the
// refreshes that did not draw at the first look after it, or that drew after the wait was over.
int wrongBoundedRefreshes( bool asksForTheExport, int *points )
{
    using look_assist_lifecycle::RefreshStep;
    int wrong = 0;
    for( const int bound : { 1, 200, 4999, 5000 } )
        for( const int delay : { 0, 1, 4 } )
            for( int opens = 0; opens <= bound + 5; opens += bound > 200 ? 250 : 1 )
                for( const int length : { 1, 4, 5, 6, 199, 200, 201, 4990, 4999, 5000, 5001, 9000 } )
                {
                    AnalysisPump pump;
                    bool exportInProgress = false;
                    std::unique_ptr<export_clip_hold::DialogHold> dialog;
                    int drawnAt = -1, resetsDuring = 0;
                    for( int now = 0, look = delay; now <= bound + 10 && look >= 0; ++now )
                    {
                        if( now == opens ) dialog = std::make_unique<export_clip_hold::DialogHold>( pump, exportInProgress );
                        if( now == opens + length ) dialog.reset();
                        if( now != look ) continue;
                        const bool busy = asksForTheExport ? pump.clipIsHeld() : pump.sessionOpen();
                        const RefreshStep step = look_assist_lifecycle::boundedRefreshStep(
                            true, look_assist_lifecycle::calibrationRefreshMayStart( 1, 1, now, bound ), busy );
                        look = step == RefreshStep::Wait ? look + 5 : -1;
                        if( step != RefreshStep::Draw ) continue;
                        drawnAt = now;
                        resetsDuring += exportInProgress;
                    }
                    int due = delay;
                    while( due >= opens && due < opens + length ) due += 5;
                    wrong += resetsDuring > 0 || drawnAt != ( due < bound ? due : -1 );
                    ++*points;
                }
    return wrong;
}

} // namespace

// r26, the join with LOOK-ASSIST-DYNAMIC-1: its refresh resets the frame cache in a later retry, which an export can meet.
TEST(ExportClipHold, ABoundedRefreshNeverResetsTheFrameCacheDuringTheExport)
{
    int points = 0, controlPoints = 0;
    const int wrong = wrongBoundedRefreshes( true, &points );
    const int control = wrongBoundedRefreshes( false, &controlPoints );   // the question master asks: only an analysis is busy
    std::printf( "[bounded-refresh] points=%d wrong=%d control_wrong=%d\n", points, wrong, control );
    ASSERT_TRUE( points > 5000 );
    ASSERT_EQ( 0, wrong );
    ASSERT_TRUE( control > 100 );
}

// Case 1: a queued result is delivered by the dialog's event loop. It waits for the end of the export and then runs once.
TEST(ExportClipHold, AResultThatArrivesDuringTheExportRunsOnceAfterIt)
{
    AnalysisPump pump;
    bool exportInProgress = false;
    QObject receiver;
    int delivered = 0;
    int landed = 0;
    export_clip_hold::DialogHold hold( pump, exportInProgress );
    QMetaObject::invokeMethod( &receiver, [&]()
    {
        ++delivered;
        pump.runOrHold( [&landed]() { ++landed; } );
    }, Qt::QueuedConnection );
    ASSERT_TRUE( pumpEventsUntil( [&]() { return delivered == 1; }, 5000 ) );
    ASSERT_EQ( 0, landed );
    export_clip_hold::runHeld( hold.release() );
    ASSERT_EQ( 1, landed );
    QCoreApplication::processEvents();
    ASSERT_TRUE( pump.releaseExternalHold().isEmpty() );
    ASSERT_EQ( 1, landed );
}

// Case 3: an analysis session held the result. It is handed back while an export is open, is held again, and runs once after
// the export. By then the callback that delivered it is gone.
TEST(ExportClipHold, AResultHeldByASessionThatMeetsTheExportRunsOnceAfterItWithoutItsOwner)
{
    AnalysisWorker worker;
    AnalysisPump pump;
    bool exportInProgress = false;
    int landed = 0;
    int landedValue = 0;
    pump.beginSession( &worker );
    {
        const auto value = std::make_shared<int>( 42 );
        std::function<void()> callback = [&, value]()
        {
            pump.runOrHold( [&landed, &landedValue, value]()
            {
                ++landed;
                landedValue = *value;
            } );
        };
        callback();
    }
    auto fromSession = pump.endSession();
    ASSERT_EQ( 1, static_cast<int>( fromSession.size() ) );

    export_clip_hold::DialogHold hold( pump, exportInProgress );
    export_clip_hold::runHeld( fromSession );
    fromSession.clear();
    ASSERT_EQ( 0, landed );
    export_clip_hold::runHeld( hold.release() );
    ASSERT_EQ( 1, landed );
    ASSERT_EQ( 42, landedValue );
    ASSERT_TRUE( pump.releaseExternalHold().isEmpty() );
}

// The sampler's record names every delivered result (LookAssistSamplerProcessWiring), also one that was held and never lands.
TEST(ExportClipHold, AHeldSamplerResultIsOnRecordWhenItArrives)
{
    struct FakeSampler
    {
        struct Result
        {
            uint64_t generation;
        };
        uint64_t current = 1;
        uint64_t generation() const { return current; }
    } sampler;
    AnalysisPump pump;
    bool exportInProgress = false;
    int recorded = 0;
    int landed = 0;
    const auto deliver = export_clip_hold::heldSamplerLanding( pump, sampler,
        [&recorded]( const FakeSampler::Result & ) { ++recorded; },
        [&landed]( const FakeSampler::Result & ) { ++landed; } );
    export_clip_hold::DialogHold hold( pump, exportInProgress );
    deliver( FakeSampler::Result{ 1 } );
    ASSERT_EQ( 1, recorded );
    ASSERT_EQ( 0, landed );
    sampler.current = 2;   // another clip, or a cancel, before the held result comes back
    export_clip_hold::runHeld( hold.release() );
    ASSERT_EQ( 1, recorded );
    ASSERT_EQ( 0, landed );
    deliver( FakeSampler::Result{ 2 } );
    ASSERT_EQ( 2, recorded );
    ASSERT_EQ( 1, landed );
}

// Case 4: a clip change does what MainWindow does before it frees the clip: beginMutation, then wait for the borrowers.
TEST(ExportClipHold, TheClipCannotBeFreedWhileTheExportJobReadsIt)
{
    ClipLifecycleBarrier barrier;
    QSemaphore reading;   // before the runner, whose end waits for the job that uses them
    QSemaphore finish;
    SingleFrameExportRunner runner;
    ASSERT_TRUE( runner.start( export_clip_hold::withClipBorrow<SingleFrameExportResult>(
        barrier, barrier.generation(), [&]() -> SingleFrameExportResult
    {
        reading.release();
        finish.tryAcquire( 1, kJobWaitMs );
        SingleFrameExportResult result;
        result.ok = true;
        return result;
    } ) ) );
    ASSERT_TRUE( reading.tryAcquire( 1, 5000 ) );
    barrier.beginMutation();
    const bool freeableWhileReading = barrier.waitForNoBorrowersFor( std::chrono::milliseconds( 50 ) );
    finish.release();
    ASSERT_FALSE( freeableWhileReading );
    // The GUI thread runs no event here, so neither the job nor its borrow waits for the GUI thread or the completion poll.
    ASSERT_TRUE( barrier.waitForNoBorrowersFor( std::chrono::milliseconds( 5000 ) ) );
    ASSERT_TRUE( runner.isRunning() );
    ASSERT_TRUE( pumpEventsUntil( [&]() { return !runner.isRunning(); }, 5000 ) );
}

TEST(ExportClipHold, AJobThatThrowsGivesTheClipBack)
{
    ClipLifecycleBarrier barrier;
    QSemaphore reading;
    QSemaphore finish;
    bool reportedOk = true;
    SingleFrameExportRunner runner;
    QObject::connect( &runner, &SingleFrameExportRunner::finished, &runner,
                      [&]( const SingleFrameExportResult &result ) { reportedOk = result.ok; } );
    ASSERT_TRUE( runner.start( export_clip_hold::withClipBorrow<SingleFrameExportResult>(
        barrier, barrier.generation(), [&]() -> SingleFrameExportResult
    {
        reading.release();
        finish.tryAcquire( 1, kJobWaitMs );
        throw std::runtime_error( "decode failed" );
    } ) ) );
    ASSERT_TRUE( reading.tryAcquire( 1, 5000 ) );
    const int borrowersWhileReading = barrier.borrowerCount();
    finish.release();
    ASSERT_EQ( 1, borrowersWhileReading );
    ASSERT_TRUE( barrier.waitForNoBorrowersFor( std::chrono::milliseconds( 5000 ) ) );
    ASSERT_TRUE( pumpEventsUntil( [&]() { return !runner.isRunning(); }, 5000 ) );
    ASSERT_FALSE( reportedOk );
}

TEST(ExportClipHold, AJobThatNeverRunsGivesTheClipBack)
{
    ClipLifecycleBarrier barrier;
    {
        const std::function<int()> job =
            export_clip_hold::withClipBorrow<int>( barrier, barrier.generation(), []() { return 1; } );
        ASSERT_TRUE( static_cast<bool>( job ) );
        ASSERT_EQ( 1, barrier.borrowerCount() );
    }
    ASSERT_EQ( 0, barrier.borrowerCount() );
}

// The dialog keeps the generation it opened with. After a clip change no job starts, so none reads the freed clip.
TEST(ExportClipHold, AJobForAClipThatWasReplacedNeverStarts)
{
    ClipLifecycleBarrier barrier;
    const uint64_t openedWith = barrier.generation();
    bool ran = false;
    const std::function<SingleFrameExportResult()> work = [&ran]()
    {
        ran = true;
        return SingleFrameExportResult{};
    };
    barrier.beginMutation();
    SingleFrameExportRunner runner;
    // while the new clip loads
    ASSERT_FALSE( runner.start( export_clip_hold::withClipBorrow<SingleFrameExportResult>( barrier, openedWith, work ) ) );
    barrier.reopen();
    ASSERT_FALSE( runner.start( export_clip_hold::withClipBorrow<SingleFrameExportResult>( barrier, openedWith, work ) ) );
    ASSERT_FALSE( runner.isRunning() );
    ASSERT_FALSE( ran );
    ASSERT_EQ( 0, barrier.borrowerCount() );
}

// Case 5.
TEST(ExportClipHold, HeldResultsComeBackInOrder)
{
    AnalysisPump pump;
    bool exportInProgress = false;
    std::vector<int> ran;
    export_clip_hold::DialogHold hold( pump, exportInProgress );
    for( int i = 0; i < 5; ++i )
    {
        if( i % 2 ) pump.runOrHold( [&ran, i]() { ran.push_back( i ); } );
        else export_clip_hold::runOrHoldForExport( pump, exportInProgress, [&ran, i]() { ran.push_back( i ); } );
    }
    ASSERT_TRUE( ran.empty() );
    export_clip_hold::runHeld( hold.release() );
    ASSERT_EQ( 5, static_cast<int>( ran.size() ) );
    for( int i = 0; i < 5; ++i ) ASSERT_EQ( i, ran[static_cast<size_t>( i )] );
}

TEST(ExportClipHold, AnExportThatEndsInsideASessionLosesNothing)
{
    AnalysisWorker worker;
    AnalysisPump pump;
    bool exportInProgress = false;
    int landed = 0;
    export_clip_hold::DialogHold hold( pump, exportInProgress );
    pump.runOrHold( [&landed]() { ++landed; } );
    pump.beginSession( &worker );
    export_clip_hold::runHeld( hold.release() );
    ASSERT_EQ( 0, landed );   // the session still has the clip
    export_clip_hold::runHeld( pump.endSession() );
    ASSERT_EQ( 1, landed );
}

TEST(ExportClipHold, ANestedExportNeitherSetsNorReleasesTheHold)
{
    AnalysisPump pump;
    bool exportInProgress = false;
    int landed = 0;
    export_clip_hold::DialogHold outer( pump, exportInProgress );
    pump.runOrHold( [&landed]() { ++landed; } );
    {
        export_clip_hold::DialogHold inner( pump, exportInProgress );
        export_clip_hold::runHeld( inner.release() );
    }
    ASSERT_TRUE( exportInProgress );
    ASSERT_TRUE( pump.externalHold() );
    ASSERT_EQ( 0, landed );
    export_clip_hold::runHeld( outer.release() );
    ASSERT_FALSE( exportInProgress );
    ASSERT_FALSE( pump.externalHold() );
    ASSERT_EQ( 1, landed );

    // Inside a batch export, which sets only the flag, a dialog leaves the pump's hold off and the flag on.
    exportInProgress = true;
    export_clip_hold::DialogHold insideBatch( pump, exportInProgress );
    ASSERT_FALSE( pump.externalHold() );
    ASSERT_TRUE( insideBatch.release().isEmpty() );
    ASSERT_TRUE( exportInProgress );
}

// Case 6, opus key3 blocker: the inline Look Assist landing calls this directly, not through the pump.
TEST(ExportClipHold, AutoPlayNextStartsPlayOnceAndOnlyAfterTheExport)
{
    AnalysisPump pump;
    bool exportInProgress = false;
    const FakeReceipt receipt;
    const FakeReceipt otherReceipt;
    NextClipWait next( pump, exportInProgress );
    next.begin( &receipt );
    export_clip_hold::DialogHold hold( pump, exportInProgress );
    next.resume( &receipt );
    next.resume( &receipt );   // the inline landing and the safety timeout can both ask
    next.resume( &otherReceipt );
    ASSERT_EQ( 0, next.playStarts );
    ASSERT_EQ( 0, next.refusals );
    ASSERT_TRUE( next.waiting );
    export_clip_hold::runHeld( hold.release() );
    ASSERT_EQ( 1, next.playStarts );
    ASSERT_EQ( 0, next.startsDuringExport );
    ASSERT_EQ( 0, next.refusals );
    ASSERT_FALSE( next.waiting );
    ASSERT_TRUE( next.pending == nullptr );
    next.resume( &receipt );
    ASSERT_EQ( 1, next.playStarts );
}

// The ticket's deadline runs on during an export. Whenever the grade lands and the export ends, Play starts at most once, only
// after the export, and only in time; a next clip that is too late is refused once.
TEST(ExportClipHold, AutoPlayNextDeadlineSweepAnExportNeverBringsALatePlay)
{
    const int budget = look_assist_lifecycle::automatedLookTimeoutMs;
    const FakeReceipt receipt;
    int points = 0;
    int wrong = 0;
    for( const bool batch : { false, true } )
        for( const int landMs : { 0, 1, 1000, budget - 1, budget, budget + 1 } )
            for( const int afterMs : { 0, 1, 2999, budget - 1, budget, budget + 1 } )
            {
                AnalysisPump pump;
                bool exportInProgress = false;
                NextClipWait next( pump, exportInProgress );
                next.begin( &receipt );
                const auto start = next.now;
                std::unique_ptr<export_clip_hold::DialogHold> dialog;
                if( batch ) exportInProgress = true;
                else dialog = std::make_unique<export_clip_hold::DialogHold>( pump, exportInProgress );
                next.now = start + std::chrono::milliseconds( landMs );
                next.resume( &receipt );
                const bool silentDuringExport = next.playStarts == 0 && next.refusals == 0;
                next.now += std::chrono::milliseconds( afterMs );
                if( batch ) exportInProgress = false;
                export_clip_hold::runHeld( dialog ? dialog->release() : pump.releaseExternalHold() );
                const bool inTime = landMs + afterMs < budget;
                ++points;
                if( !silentDuringExport || next.playStarts != ( inTime ? 1 : 0 ) || next.refusals != ( inTime ? 0 : 1 ) )
                {
                    if( ++wrong <= 5 )
                        std::fprintf( stderr, "[next-clip-sweep] wrong: batch=%d land=%d ms, export ends %d ms later, plays=%d refusals=%d\n",
                                      batch ? 1 : 0, landMs, afterMs, next.playStarts, next.refusals );
                }
            }
    std::fprintf( stderr, "[next-clip-sweep] points=%d wrong=%d\n", points, wrong );
    ASSERT_EQ( 0, wrong );
}

// Case 7: a batch export sets only m_exportInProgress. What meets it waits in the pump and exportHandler hands it back.
TEST(ExportClipHold, WorkThatMeetsABatchExportRunsOnceAfterTheBatch)
{
    AnalysisPump pump;
    bool exportInProgress = true;
    const FakeReceipt receipt;
    NextClipWait next( pump, exportInProgress );
    next.begin( &receipt );
    int nextClips = 0;
    next.resume( &receipt );
    export_clip_hold::runOrHoldForExport( pump, exportInProgress, [&nextClips]() { ++nextClips; } );
    ASSERT_EQ( 0, next.playStarts );
    ASSERT_EQ( 0, nextClips );
    exportInProgress = false;
    export_clip_hold::runHeld( pump.releaseExternalHold() );
    ASSERT_EQ( 1, next.playStarts );
    ASSERT_EQ( 1, nextClips );
    ASSERT_TRUE( pump.releaseExternalHold().isEmpty() );
}

namespace
{

enum class ModelJob
{
    Works,
    FailsAndEnds,      // the job shows its error and sends exportReady
    FailsAndReturns    // the job returns without it, as seven returns of MainWindow did up to 60f520cc
};

// exportHandler's order of steps with the real pump and hold: drop the job that ended, start the next one, or end the batch,
// put the flag down and hand back what was held. It is a model: the real handler and jobs need the window. That the real jobs
// all end is read from the source in EveryReturnOfABatchExportEndsItsJob.
struct BatchModel
{
    AnalysisPump &pump;
    std::vector<ModelJob> queue;
    std::function<void()> duringJob;
    bool exportInProgress = false;
    bool running = false;
    int started = 0;
    int batchesEnded = 0;

    void exportReady()
    {
        if( running ) queue.erase( queue.begin() );
        running = true;
        exportInProgress = true;
        if( !queue.empty() )
        {
            ++started;
            duringJob();
            if( queue.front() != ModelJob::FailsAndReturns ) exportReady();
            return;
        }
        running = false;
        exportInProgress = false;
        ++batchesEnded;
        export_clip_hold::runHeld( pump.releaseExternalHold() );
    }
};

} // namespace

// r17: a timed exit that a batch holds runs once, after the batch, also when a job fails early. The last row is the defect: a job
// that returns without exportReady strands the batch, the jobs after it and the exit.
TEST(ExportClipHold, ATimedExitHeldByABatchWhoseJobFailsEarlyRunsOnceAfterTheBatch)
{
    struct Row
    {
        std::vector<ModelJob> jobs;
        int started;
        int exits;
    };
    const Row rows[] = {
        { { ModelJob::Works, ModelJob::Works }, 2, 1 },
        { { ModelJob::FailsAndEnds }, 1, 1 },
        { { ModelJob::FailsAndEnds, ModelJob::Works }, 2, 1 },
        { { ModelJob::Works, ModelJob::FailsAndEnds }, 2, 1 },
        { { ModelJob::FailsAndEnds, ModelJob::FailsAndEnds, ModelJob::Works }, 3, 1 },
        { { ModelJob::FailsAndReturns, ModelJob::Works }, 1, 0 },
    };
    for( const Row &row : rows )
    {
        AnalysisPump pump;
        QObject context;
        bool timerFired = false;
        int exits = 0;
        int exitsBeforeTheEnd = 0;
        BatchModel batch{ pump, row.jobs, {} };
        batch.duringJob = [&]() { pumpEventsUntil( [&]() { return timerFired; }, kJobWaitMs ); };
        QTimer::singleShot( 0, &context, [&]()
        {
            timerFired = true;
            export_clip_hold::runOrHoldForExport( pump, batch.exportInProgress, [&]()
            {
                ++exits;
                if( batch.batchesEnded != 1 ) ++exitsBeforeTheEnd;
            } );
        } );
        batch.exportReady();
        ASSERT_TRUE( timerFired );
        ASSERT_EQ( row.started, batch.started );
        ASSERT_EQ( row.exits, exits );
        ASSERT_EQ( 0, exitsBeforeTheEnd );
        ASSERT_EQ( row.exits, batch.batchesEnded );
        ASSERT_EQ( row.exits == 0, batch.exportInProgress );
    }
}

// Adversary 78fd1e8f A4: a timer that ends the app falls due while an export is busy. qApp->exit ends every running event
// loop, the dialog's too (here a stand-in ends that loop), so it waits until the export has reported how its job ended.
TEST(ExportClipHold, AnExitThatFallsDueDuringABusyExportWaitsForItsResult)
{
    AnalysisPump pump;
    bool exportInProgress = false;
    QSemaphore finish;
    QEventLoop dialogLoop;
    int exits = 0;
    int reports = 0;
    bool reportedOk = true;
    SingleFrameExportRunner runner;
    QObject::connect( &runner, &SingleFrameExportRunner::finished, &runner, [&]( const SingleFrameExportResult &result )
    {
        ++reports;
        reportedOk = result.ok;
        dialogLoop.exit( 7 );
    } );
    export_clip_hold::DialogHold hold( pump, exportInProgress );
    ASSERT_TRUE( runner.start( [&finish]()
    {
        finish.tryAcquire( 1, kJobWaitMs );
        SingleFrameExportResult result;
        result.ok = false;   // the save failed
        return result;
    } ) );
    QTimer::singleShot( 20, &runner, [&]()
    {
        export_clip_hold::runOrHoldForExport( pump, exportInProgress, [&]()
        {
            ++exits;
            dialogLoop.exit( 0 );
        } );
        finish.release();
    } );
    const int loopCode = dialogLoop.exec();
    ASSERT_EQ( 7, loopCode );
    ASSERT_EQ( 1, reports );
    ASSERT_FALSE( reportedOk );
    ASSERT_EQ( 0, exits );
    export_clip_hold::runHeld( hold.release() );
    ASSERT_EQ( 1, exits );
}

// Adversary 78fd1e8f A2: Qt's default timer may fire up to 5% early, and a give-up that early drops a frame that was in time.
// Only the precise type never does, on every platform, so the test asks the timer for its type.
TEST(ExportClipHold, TheBaselineWaitUsesATimerThatNeverFiresEarly)
{
    QObject context;
    int fired = 0;
    export_clip_hold::preciseSingleShot( &context )( 30, [&fired]() { ++fired; } );
    const QTimer *timer = context.findChild<QTimer *>();
    ASSERT_TRUE( timer != nullptr );
    ASSERT_TRUE( timer->timerType() == Qt::PreciseTimer );
    ASSERT_TRUE( timer->isSingleShot() );
    ASSERT_EQ( 30, timer->interval() );
    ASSERT_TRUE( pumpEventsUntil( [&]() { return fired > 0; }, 5000 ) );
    QCoreApplication::sendPostedEvents( nullptr, QEvent::DeferredDelete );
    ASSERT_TRUE( context.findChild<QTimer *>() == nullptr );
    ASSERT_EQ( 1, fired );
}

// A give-up that an analysis session held comes back while an export is open. The frame could not be drawn meanwhile, so the
// grade gets its full wait again after the export.
TEST(ExportClipHold, AGiveUpThatASessionHeldAsksAboutTheExportAgain)
{
    AnalysisWorker worker;
    AnalysisPump pump;
    bool exportInProgress = false;
    std::vector<std::function<void()>> timers;
    std::vector<int> waits;
    int due = 0;
    const auto fire = [&timers]( size_t index )
    {
        const std::function<void()> work = timers[index];
        work();
    };
    export_clip_hold::armBaselineWait(
        pump, exportInProgress, [&]( int ms, std::function<void()> work )
        {
            waits.push_back( ms );
            timers.push_back( std::move( work ) );
        }, 1234, export_clip_hold::AfterExport::WaitAgain, [&due]() { ++due; } );
    ASSERT_EQ( 1, static_cast<int>( timers.size() ) );
    pump.beginSession( &worker );
    fire( 0 );
    const auto fromSession = pump.endSession();
    ASSERT_EQ( 0, due );
    {
        export_clip_hold::DialogHold hold( pump, exportInProgress );
        export_clip_hold::runHeld( fromSession );
        export_clip_hold::runHeld( hold.release() );
    }
    ASSERT_EQ( 0, due );
    ASSERT_EQ( 2, static_cast<int>( timers.size() ) );
    fire( 1 );
    ASSERT_EQ( 1, due );
    ASSERT_EQ( 2, static_cast<int>( timers.size() ) );
    for( const int ms : waits ) ASSERT_EQ( 1234, ms );
}

namespace
{

struct ExportInterval
{
    int openMs;
    int closeMs;
};

// A dialog sets the flag and the pump's hold. A batch sets only the flag, and exportHandler hands back what was held.
enum class ExportKind
{
    Dialog,
    Batch
};

struct BaselineRun
{
    int resetsDuringExport = 0;
    int resets = 0;
    int firstResetAtMs = -1;
    int applied = 0;
    bool gaveUp = false;
    int abandonedAtMs = 0;   // only when gaveUp
};

// Look Assist's baseline wait on a fake clock. The first frame never settles, so the grade needs the frame that a retry
// asks for. That frame takes renderMs. An export draws nothing: a frame not yet drawn when it opens starts again after it.
// The retry loop is MainWindow's: by hand it asks for one more frame and then gives up; with an automated budget (budgetMs > 0)
// it asks again until the budget ends. The budget runs on during an export.
BaselineRun runBaselineWait( const std::vector<ExportInterval> &exports, int renderMs, ExportKind exportKind = ExportKind::Dialog,
                             int budgetMs = 0 )
{
    struct Timer
    {
        int dueMs;
        std::function<void()> work;
    };
    AnalysisPump pump;
    bool exportInProgress = false;
    int nowMs = 0;
    std::vector<Timer> timers;
    BaselineRun run;
    bool framePending = false;
    int frameDueMs = 0;   // only while a frame is pending and no export is open

    const bool automated = budgetMs > 0;
    const auto schedule = [&]( int ms, std::function<void()> work ) { timers.push_back( Timer{ nowMs + ms, std::move( work ) } ); };
    const auto giveUp = [&]()
    {
        run.gaveUp = true;
        run.abandonedAtMs = nowMs;
    };
    bool firstRetry = true;
    std::function<void()> retry = [&]()
    {
        if( run.applied || run.gaveUp ) return;
        const bool isFirst = firstRetry;
        firstRetry = false;
        const int remainingMs = std::max( 0, budgetMs - nowMs );
        const int nextMs = look_assist_lifecycle::deferredBaselineRetryDelayMs( automated, remainingMs );
        if( isFirst ? ( automated && remainingMs <= 0 ) : nextMs == 0 ) { giveUp(); return; }
        if( ++run.resets == 1 ) run.firstResetAtMs = nowMs;
        if( exportInProgress ) ++run.resetsDuringExport;
        framePending = true;
        frameDueMs = nowMs + renderMs;
        export_clip_hold::armBaselineWait( pump, exportInProgress, schedule, automated ? nextMs : export_clip_hold::kBaselineRetryMs,
                                           automated ? export_clip_hold::AfterExport::RunWhenDue : export_clip_hold::AfterExport::WaitAgain,
                                           retry );
    };
    export_clip_hold::armBaselineWait( pump, exportInProgress, schedule, export_clip_hold::kBaselineRetryMs,
                                       export_clip_hold::AfterExport::RunWhenDue, retry );

    std::unique_ptr<export_clip_hold::DialogHold> dialog;
    size_t nextExport = 0;
    for( int step = 0; step < 1000; ++step )
    {
        // the earliest of: the dialog opening or closing, a due timer, a drawn frame
        int atMs = 0;
        int kind = 0;   // 0: nothing left to happen
        size_t timerIndex = 0;
        const auto consider = [&]( int dueMs, int what )
        {
            if( kind != 0 && dueMs >= atMs ) return false;
            atMs = dueMs;
            kind = what;
            return true;
        };
        if( exportInProgress ) consider( exports[nextExport].closeMs, 1 );
        else if( nextExport < exports.size() ) consider( exports[nextExport].openMs, 2 );
        if( framePending && !exportInProgress ) consider( frameDueMs, 3 );
        for( size_t i = 0; i < timers.size(); ++i )
            if( consider( timers[i].dueMs, 4 ) ) timerIndex = i;
        if( kind == 0 ) break;
        nowMs = std::max( nowMs, atMs );
        if( kind == 1 )
        {
            if( !dialog ) exportInProgress = false;
            const auto held = dialog ? dialog->release() : pump.releaseExternalHold();
            dialog.reset();
            ++nextExport;
            if( framePending ) frameDueMs = nowMs + renderMs;
            export_clip_hold::runHeld( held );
        }
        else if( kind == 2 )
        {
            if( exportKind == ExportKind::Dialog ) dialog = std::make_unique<export_clip_hold::DialogHold>( pump, exportInProgress );
            else exportInProgress = true;
        }
        else if( kind == 3 )
        {
            framePending = false;
            if( !run.gaveUp ) ++run.applied;
        }
        else
        {
            const std::function<void()> work = timers[timerIndex].work;
            timers.erase( timers.begin() + static_cast<std::ptrdiff_t>( timerIndex ) );
            work();
        }
    }
    return run;
}

std::vector<int> sweepPoints( int fromMs, int toMs, int stepMs )
{
    std::vector<int> points;
    for( int ms = fromMs; ms <= toMs; ms += stepMs ) points.push_back( ms );
    const int wait = export_clip_hold::kBaselineRetryMs;
    for( const int bound : { wait, 2 * wait, 3 * wait } )
        for( const int off : { -1, 0, 1 } )
            if( bound + off >= fromMs && bound + off <= toMs ) points.push_back( bound + off );
    return points;
}

// The first retry never comes later than without the hold: at the end of its wait, or when the export that is open then closes.
int firstRetryDueMs( const std::vector<ExportInterval> &exports )
{
    int dueMs = export_clip_hold::kBaselineRetryMs;
    for( const ExportInterval &interval : exports )
        if( interval.openMs <= dueMs && dueMs < interval.closeMs ) dueMs = interval.closeMs;
    return dueMs;
}

} // namespace

// Case 6, sol blocker, and the timing sweep over both 3 s timeouts: whenever an export opens and closes, the retry never
// resets the frame cache during it, and a frame that takes less than the wait is always in time for the waiting grade.
// Every point runs for a single-frame export and (adversary 78fd1e8f A7) for a batch export.
static void sweepBaselineWait( ExportKind kind )
{
    const int wait = export_clip_hold::kBaselineRetryMs;
    int points = 0;
    int resetsDuringExport = 0;
    int gradesLost = 0;
    int badGiveUps = 0;
    int lateRetries = 0;
    const auto check = [&]( const std::vector<ExportInterval> &exports )
    {
        const int lastCloseMs = exports.empty() ? 0 : exports.back().closeMs;
        for( const int renderMs : { 5, wait / 2, wait - 5 } )
        {
            const BaselineRun run = runBaselineWait( exports, renderMs, kind );
            ++points;
            resetsDuringExport += run.resetsDuringExport;
            if( run.applied != 1 || run.gaveUp )
            {
                if( ++gradesLost <= 5 )
                    std::fprintf( stderr, "[baseline-sweep] grade lost: first export %d..%d ms, last close %d ms, render %d ms\n",
                                  exports.empty() ? -1 : exports.front().openMs, exports.empty() ? -1 : exports.front().closeMs,
                                  lastCloseMs, renderMs );
            }
        }
        // The other side of the bound: a frame that never comes is given up once, and not long after the last export.
        const BaselineRun never = runBaselineWait( exports, 1000000, kind );
        ++points;
        resetsDuringExport += never.resetsDuringExport;
        if( never.firstResetAtMs != firstRetryDueMs( exports ) ) ++lateRetries;
        const bool givenUp = never.applied == 0 && never.resets == 1 && never.gaveUp && never.abandonedAtMs >= 2 * wait
            && never.abandonedAtMs <= std::max( 2 * wait, lastCloseMs + 2 * wait );
        if( !givenUp && ++badGiveUps <= 5 )
            std::fprintf( stderr, "[baseline-sweep] give-up at %d ms, resets %d, last close %d ms\n",
                          never.abandonedAtMs, never.resets, lastCloseMs );
    };

    check( {} );
    for( const int openMs : sweepPoints( 0, 3 * wait + 500, 100 ) )
        for( const int lengthMs : { 1, 100, 700, 1500, 2500, 2900, wait - 1, wait, wait + 1, wait + 100, 2 * wait, 3 * wait } )
            check( { { openMs, openMs + lengthMs } } );
    // Two exports, one after the other, with every gap up to more than one wait.
    for( const int openMs : { 100, wait - 100, wait + 100, wait + 1500, 2 * wait - 100 } )
        for( const int lengthMs : { 100, 1500, wait + 100 } )
            for( const int gapMs : sweepPoints( 1, wait + 501, 100 ) )
                for( const int secondMs : { 1, 1500, wait + 100 } )
                {
                    const int secondOpen = openMs + lengthMs + gapMs;
                    check( { { openMs, openMs + lengthMs }, { secondOpen, secondOpen + secondMs } } );
                }
    std::fprintf( stderr, "[baseline-sweep] %s points=%d resets_during_export=%d grades_lost=%d bad_give_ups=%d late_retries=%d\n",
                  kind == ExportKind::Dialog ? "single-frame" : "batch", points, resetsDuringExport, gradesLost, badGiveUps, lateRetries );
    ASSERT_EQ( 0, resetsDuringExport );
    ASSERT_EQ( 0, gradesLost );
    ASSERT_EQ( 0, badGiveUps );
    ASSERT_EQ( 0, lateRetries );
}

TEST(ExportClipHold, BaselineRetrySweepNoExportTimingDropsTheGrade)
{
    sweepBaselineWait( ExportKind::Dialog );
}

TEST(ExportClipHold, BaselineRetrySweepNoBatchExportTimingDropsTheGrade)
{
    sweepBaselineWait( ExportKind::Batch );
}

// The same sweep for an automated wait (autoplay, Auto Play Next, smoke), which asks again every 3 s until its budget ends:
// no retry during an export, no grade lost while the budget has room for one more retry, and one give-up at the budget's end.
TEST(ExportClipHold, BaselineRetrySweepNoExportTimingDropsAnAutomatedGrade)
{
    const int wait = export_clip_hold::kBaselineRetryMs;
    const int budget = 10 * wait;
    int points = 0;
    int resetsDuringExport = 0;
    int gradesLost = 0;
    int badGiveUps = 0;
    int lateRetries = 0;
    for( const ExportKind kind : { ExportKind::Dialog, ExportKind::Batch } )
        for( const int openMs : sweepPoints( 0, budget + 500, 100 ) )
            for( const int lengthMs : { 1, 700, 1500, wait - 1, wait, wait + 1, 2 * wait, 3 * wait } )
            {
                const int closeMs = openMs + lengthMs;
                const std::vector<ExportInterval> exports{ { openMs, closeMs } };
                for( const int renderMs : { 5, wait / 2, wait - 5 } )
                {
                    const BaselineRun run = runBaselineWait( exports, renderMs, kind, budget );
                    ++points;
                    resetsDuringExport += run.resetsDuringExport;
                    if( closeMs + 2 * wait <= budget && ( run.applied != 1 || run.gaveUp ) ) ++gradesLost;
                }
                const BaselineRun never = runBaselineWait( exports, 1000000, kind, budget );
                ++points;
                resetsDuringExport += never.resetsDuringExport;
                if( never.firstResetAtMs != firstRetryDueMs( exports ) ) ++lateRetries;
                if( never.applied != 0 || !never.gaveUp || never.abandonedAtMs < budget
                    || never.abandonedAtMs > std::max( budget, closeMs ) )
                {
                    if( ++badGiveUps <= 5 )
                        std::fprintf( stderr, "[baseline-sweep] automated give-up at %d ms, export %d..%d ms\n",
                                      never.abandonedAtMs, openMs, closeMs );
                }
            }
    std::fprintf( stderr, "[baseline-sweep] automated points=%d resets_during_export=%d grades_lost=%d bad_give_ups=%d late_retries=%d\n",
                  points, resetsDuringExport, gradesLost, badGiveUps, lateRetries );
    ASSERT_EQ( 0, resetsDuringExport );
    ASSERT_EQ( 0, gradesLost );
    ASSERT_EQ( 0, badGiveUps );
    ASSERT_EQ( 0, lateRetries );
}

// Adversary 86ab0536 A1: the first wait begins 4 s before the budget ends and a short export opens during it. The one retry
// that the budget has room for still comes at 3 s, on both sides of the last frame time that is in time.
TEST(ExportClipHold, AShortExportDoesNotCostAnAutomatedWaitItsLastRetry)
{
    const int wait = export_clip_hold::kBaselineRetryMs;
    const int budget = wait + 1000;
    for( const ExportKind kind : { ExportKind::Dialog, ExportKind::Batch } )
    {
        const BaselineRun inTime = runBaselineWait( { { 100, 600 } }, 999, kind, budget );
        ASSERT_EQ( wait, inTime.firstResetAtMs );
        ASSERT_EQ( 1, inTime.applied );
        ASSERT_FALSE( inTime.gaveUp );
        const BaselineRun late = runBaselineWait( { { 100, 600 } }, 1001, kind, budget );
        ASSERT_EQ( 1, late.resets );
        ASSERT_EQ( 0, late.applied );
        ASSERT_TRUE( late.gaveUp );
        ASSERT_EQ( budget, late.abandonedAtMs );
    }
}

// Controls for the sweep: without an export the two waits are the 3 s they always were, on both sides of the bound.
TEST(ExportClipHold, WithoutAnExportTheBaselineWaitIsUnchanged)
{
    const int wait = export_clip_hold::kBaselineRetryMs;
    ASSERT_EQ( 3000, wait );
    ASSERT_EQ( 1, runBaselineWait( {}, wait - 1 ).applied );
    const BaselineRun late = runBaselineWait( {}, wait + 1 );
    ASSERT_EQ( 0, late.applied );
    ASSERT_TRUE( late.gaveUp );
    ASSERT_EQ( 2 * wait, late.abandonedAtMs );
    const BaselineRun automated = runBaselineWait( {}, 1000000, ExportKind::Dialog, 4 * wait + 100 );
    ASSERT_TRUE( automated.gaveUp );
    ASSERT_EQ( 4 * wait + 100, automated.abandonedAtMs );
    ASSERT_EQ( 4, automated.resets );
}

// r20 (sol key, point 5): an exception between taking the hold and exec() releases it once, after the dialog is gone. What was
// held is not lost and does not run inside the unwinding. A normal way out releases once too.
TEST(ExportClipHold, AnExceptionBeforeTheDialogReleasesTheHoldOnce)
{
    struct FakeDialog
    {
        const bool &exportInProgress;
        bool &endedInsideTheHold;
        ~FakeDialog() { endedInsideTheHold = exportInProgress; }
    };
    AnalysisPump pump;
    bool exportInProgress = false;
    bool endedInsideTheHold = false;
    int landed = 0;
    try
    {
        export_clip_hold::DialogHold hold( pump, exportInProgress );
        const std::unique_ptr<FakeDialog> dialog( new FakeDialog{ exportInProgress, endedInsideTheHold } );
        pump.runOrHold( [&landed]() { ++landed; } );
        throw std::bad_alloc();   // as the held queue does when it cannot grow
    }
    catch( const std::bad_alloc & ) {}
    ASSERT_TRUE( endedInsideTheHold );
    ASSERT_FALSE( exportInProgress );
    ASSERT_FALSE( pump.externalHold() );
    ASSERT_EQ( 1, static_cast<int>( pump.externalHoldsEnded() ) );
    ASSERT_EQ( 0, landed );
    ASSERT_TRUE( pumpEventsUntil( [&landed]() { return landed > 0; }, 5000 ) );
    ASSERT_EQ( 1, landed );

    {
        export_clip_hold::DialogHold hold( pump, exportInProgress );
        pump.runOrHold( [&landed]() { ++landed; } );
        export_clip_hold::runHeld( hold.release() );
        ASSERT_EQ( 2, landed );
        exportInProgress = true;   // an export that a held call started: the old hold has no more say over it
        ASSERT_TRUE( hold.release().isEmpty() );
    }
    ASSERT_TRUE( exportInProgress );
    ASSERT_EQ( 2, static_cast<int>( pump.externalHoldsEnded() ) );

    // An exception inside a nested hold leaves the outer one as it is.
    try
    {
        export_clip_hold::DialogHold nested( pump, exportInProgress );
        throw std::bad_alloc();
    }
    catch( const std::bad_alloc & ) {}
    ASSERT_TRUE( exportInProgress );
    ASSERT_EQ( 2, static_cast<int>( pump.externalHoldsEnded() ) );
}

// r20 (sol key, point 3): the redraw after the GL fallback comes once, after whatever has the clip: a single-frame export, a
// batch, an analysis session, or one after another.
TEST(ExportClipHold, ARedrawWaitsForWhateverHasTheClipAndComesOnce)
{
    AnalysisWorker worker;
    AnalysisPump pump;
    bool exportInProgress = false;
    int draws = 0;
    const auto redraw = [&]() { export_clip_hold::runWhenClipIsFree( pump, exportInProgress, [&draws]() { ++draws; } ); };
    redraw();
    ASSERT_EQ( 1, draws );
    {
        export_clip_hold::DialogHold hold( pump, exportInProgress );
        redraw();
        ASSERT_EQ( 1, draws );
        export_clip_hold::runHeld( hold.release() );
        ASSERT_EQ( 2, draws );
    }
    exportInProgress = true;
    redraw();
    ASSERT_EQ( 2, draws );
    exportInProgress = false;
    export_clip_hold::runHeld( pump.releaseExternalHold() );
    ASSERT_EQ( 3, draws );
    pump.beginSession( &worker );
    redraw();
    ASSERT_EQ( 3, draws );
    exportInProgress = true;   // the session hands it back during a batch
    export_clip_hold::runHeld( pump.endSession() );
    ASSERT_EQ( 3, draws );
    exportInProgress = false;
    export_clip_hold::runHeld( pump.releaseExternalHold() );
    ASSERT_EQ( 4, draws );
    ASSERT_TRUE( pump.releaseExternalHold().isEmpty() );
}

namespace
{

// A Dual ISO pattern picked while a frame draws. The steps are those of MainWindow's slot, applyPendingDualIsoPattern, the frame's
// presentation, the playback tick and the end of a single-frame export, with the real hold. asksForTheExport false is the slot
// before r30, which asked only whether a frame draws.
struct PatternPick
{
    static constexpr int kDetected = 1;   // what the frame that was drawing puts on the control
    const bool asksForTheExport;
    AnalysisPump pump;
    bool exportInProgress = false;
    std::unique_ptr<export_clip_hold::DialogHold> dialog;
    bool frameDrawing = true;
    int pending = -1;
    int shown = 0;
    int decoder = 0;
    int writes = 0;
    int writesDuringExport = 0;

    explicit PatternPick( bool asks ) : asksForTheExport( asks ) {}

    void slot( int index )
    {
        const bool waits = asksForTheExport ? export_clip_hold::decoderEditWaits( pump, frameDrawing ) : frameDrawing;
        pending = waits ? index : -1;
        if( waits ) return;
        decoder = index;
        ++writes;
        writesDuringExport += exportInProgress;
    }
    void pick( int index )
    {
        shown = index;
        slot( index );
    }
    void applyPending()
    {
        if( pending < 0 || frameDrawing ) return;
        shown = pending;
        slot( pending );
    }
    void frameReady()
    {
        frameDrawing = false;
        shown = kDetected;
        applyPending();
    }
    void tick()
    {
        if( !pump.clipIsHeld() && !frameDrawing ) applyPending();
    }
    void openExport() { dialog = std::make_unique<export_clip_hold::DialogHold>( pump, exportInProgress ); }
    void closeExport()
    {
        const auto held = dialog->release();
        applyPending();
        export_clip_hold::runHeld( held );
    }
};

} // namespace

// r30 (adversary 672e9db7 A1): wherever the end of the render falls, the pick reaches the decoder once and never while the export
// has the clip, and the control shows it as soon as the render has ended. Work that waited for the export finds it applied.
TEST(ExportClipHold, APatternPickedWhileAFrameDrawsReachesTheDecoderOnceAndNeverDuringTheExport)
{
    constexpr int kPicked = 3;
    int orders = 0, writesTheOldRuleMadeDuringAnExport = 0;
    for( const bool asks : { true, false } )
        for( int opens = 0; opens <= 4; ++opens )
            for( int closes = opens + 1; closes <= 6; ++closes )
                for( int ready = 0; ready <= 7; ++ready )
                {
                    PatternPick model( asks );
                    int seenByHeldWork = -1;
                    model.pick( kPicked );
                    for( int step = 0; step <= 8; ++step )
                    {
                        if( step == opens )
                        {
                            model.openExport();
                            model.pump.hold( [&]() { seenByHeldWork = model.decoder; } );
                        }
                        if( step == ready ) model.frameReady();
                        if( step == closes ) model.closeExport();
                        model.tick();
                        if( asks && step >= ready ) ASSERT_EQ( kPicked, model.shown );
                    }
                    ++orders;
                    ASSERT_EQ( 1, model.writes );
                    ASSERT_EQ( kPicked, model.decoder );
                    ASSERT_EQ( -1, model.pending );
                    ASSERT_EQ( ready <= closes ? kPicked : 0, seenByHeldWork );
                    if( asks ) ASSERT_EQ( 0, model.writesDuringExport );
                    else writesTheOldRuleMadeDuringAnExport += model.writesDuringExport;
                }
    std::printf( "[pattern-pick] orders=%d old_rule_writes_during_export=%d\n", orders, writesTheOldRuleMadeDuringAnExport );
    ASSERT_TRUE( writesTheOldRuleMadeDuringAnExport > 0 );

    // A batch does not hold it: the slot also sets the pattern of a job's own clip, which the job needs at once.
    PatternPick batch( true );
    batch.exportInProgress = true;
    batch.frameReady();
    batch.pick( kPicked );
    ASSERT_EQ( kPicked, batch.decoder );
}

// r30 (adversary 672e9db7 A5): the start of the automation autoplay falls due while a batch runs. It plays once, after the batch, and
// nothing but the pump keeps it until then. Before r30 it asked only the pump, which a batch does not hold.
TEST(ExportClipHold, AnAutoplayStartThatFallsDueDuringABatchPlaysOnceAfterIt)
{
    for( const bool asksForTheBatch : { true, false } )
    {
        AnalysisPump pump;
        QObject context;
        bool fallenDue = false;
        int plays = 0, playsDuringTheBatch = 0;
        BatchModel batch{ pump, { ModelJob::Works, ModelJob::Works }, {} };
        batch.duringJob = [&]() { pumpEventsUntil( [&]() { return fallenDue; }, kJobWaitMs ); };
        {
            const auto start = std::make_shared<std::function<void()>>();
            const std::weak_ptr<std::function<void()>> pendingStart = start;
            *start = [&, pendingStart, asksForTheBatch]()
            {
                fallenDue = true;
                if( asksForTheBatch && batch.exportInProgress )
                {
                    if( const auto again = pendingStart.lock() ) pump.hold( [again]() { (*again)(); } );
                    return;
                }
                if( pump.clipIsHeld() ) return;
                ++plays;
                playsDuringTheBatch += batch.exportInProgress;
            };
            QTimer::singleShot( 0, &context, [start]() { (*start)(); } );
        }
        batch.exportReady();
        ASSERT_TRUE( fallenDue );
        ASSERT_EQ( 2, batch.started );
        ASSERT_EQ( 1, plays );
        ASSERT_EQ( asksForTheBatch ? 0 : 1, playsDuringTheBatch );
    }
}

// r20 (sol key, point 4): every receipt of a batch is destroyed once, whichever job the abort meets and however often it is
// pressed, and never while its own job still runs. The loop has exportHandler's order of steps.
TEST(ExportClipHold, AnAbortedBatchDestroysEveryReceiptOnceAndNoneUnderItsJob)
{
    struct Receipt
    {
        int &destroyed;
        ~Receipt() { ++destroyed; }
    };
    for( const int jobs : { 1, 2, 3 } )
        for( int abortedJob = -1; abortedJob < jobs; ++abortedJob )   // -1: no abort
            for( const int presses : { 1, 2 } )
            {
                std::vector<int> destroyed( static_cast<size_t>( jobs ), 0 );
                QVector<Receipt *> queue;
                for( int &count : destroyed ) queue.append( new Receipt{ count } );
                export_clip_hold::AbandonedJobs<Receipt> abandoned;
                int started = 0;
                while( true )
                {
                    abandoned.destroy();
                    if( started > 0 && !queue.empty() ) delete queue.takeFirst();
                    if( queue.empty() ) break;
                    if( started == abortedJob )
                        for( int press = 0; press < presses; ++press ) abandoned.take( queue );
                    ASSERT_EQ( 0, destroyed[static_cast<size_t>( started )] );
                    ++started;
                }
                ASSERT_EQ( abortedJob < 0 ? jobs : abortedJob + 1, started );
                for( const int count : destroyed ) ASSERT_EQ( 1, count );
            }

    // The window goes away before the next step.
    int destroyed = 0;
    {
        export_clip_hold::AbandonedJobs<Receipt> abandoned;
        QVector<Receipt *> queue{ new Receipt{ destroyed }, new Receipt{ destroyed } };
        abandoned.take( queue );
        ASSERT_TRUE( queue.isEmpty() );
        ASSERT_EQ( 0, destroyed );
    }
    ASSERT_EQ( 2, destroyed );
}

// r20 (sol key, point 1): a failed job deletes a WAV file only when its own writer made it. The real writer is asked in
// PlaybackAudioMlvLoader.R20_OnlyAWriterThatOpenedANewFileCreatedIt.
TEST(ExportClipHold, OnlyAFileThatTheWriterMadeIsTheJobs)
{
    QTemporaryDir folder;
    ASSERT_TRUE( folder.isValid() );
    const QString path = folder.filePath( QStringLiteral( "clip.wav" ) );
    const auto write = [&path]()
    {
        QFile file( path );
        if( file.open( QIODevice::WriteOnly ) ) file.write( "sound" );
    };
    const auto returnEarly = []() {};
    ASSERT_FALSE( export_clip_hold::createsFile( path, returnEarly ) );
    ASSERT_TRUE( export_clip_hold::createsFile( path, write ) );
    ASSERT_FALSE( export_clip_hold::createsFile( path, returnEarly ) );   // someone else's file, and the writer did nothing
    ASSERT_FALSE( export_clip_hold::createsFile( path, write ) );         // it was there before, so it is not deleted
}

// r21 (sol key, point 5): the post-export script runs, and the notice says ready, only when no job failed and nothing was aborted.
TEST(ExportClipHold, ABatchWithAFailedJobNeverSaysReady)
{
    struct Row
    {
        bool aborted;
        bool failed;
        bool script;
        const char *notice;
    };
    const Row rows[] = {
        { false, false, true, "Export is ready." },
        { false, true, false, "Export finished, but not every clip was exported." },
        { true, false, false, "Export aborted." },
        { true, true, false, "Export aborted." },
    };
    for( const Row &row : rows )
    {
        const export_clip_hold::BatchEnding ending = export_clip_hold::batchEnding( row.aborted, row.failed );
        ASSERT_EQ( row.script, ending.runPostExportScript );
        ASSERT_TRUE( QString::fromLatin1( ending.notice ) == QString::fromLatin1( row.notice ) );
    }
}

namespace
{

enum class OnArrival
{
    Waits,        // MainWindow::event: its file name waits and a new request is posted
    IsDropped,    // control: what an export did to it up to e59b8a90
    IsReposted    // control: posted again at once, so it comes back while the export is still open
};

// MainWindow::event for an open request, with the real pump, the real requests and their queue, and the real event loop. It is a
// model: the real one needs the window. EveryPathToTheClipWaitsForTheExport reads the same steps from the source.
class OpenRequestModel : public QObject
{
public:
    static constexpr int kLoopStopsAt = 50;   // bounds the control that loops

    OpenRequestModel( AnalysisPump &pump, const bool &exportInProgress, OnArrival onArrival = OnArrival::Waits )
        : m_pump( pump ), m_exportInProgress( exportInProgress ), m_onArrival( onArrival ),
          m_requests( [this]( QEvent *request ) { QCoreApplication::postEvent( this, request ); } ) {}

    int arrivals = 0;
    QStringList opened;
    QStringList steps;                                       // "a(" when the handling of a starts and "a)" when it has ended
    std::function<bool( const QString & )> handler;          // what the opening does; false is an early return

    void request( const QString &fileName ) { QCoreApplication::postEvent( this, new QFileOpenEvent( fileName ) ); }
    // Delivers until that many requests have arrived, and then whatever is still posted.
    bool deliver( int expectedArrivals )
    {
        const bool arrived = pumpEventsUntil( [&]() { return arrivals >= expectedArrivals; }, 5000 );
        QCoreApplication::processEvents();
        QCoreApplication::processEvents();
        return arrived;
    }

protected:
    bool event( QEvent *event ) override
    {
        if( event->type() != QEvent::FileOpen ) return QObject::event( event );
        ++arrivals;
        try { return open( static_cast<QFileOpenEvent *>( event ) ); }
        catch( const std::runtime_error & ) { return true; }   // the handler's own; Qt's event loop must not meet it
    }

private:
    bool open( const QFileOpenEvent *openEvent )
    {
        const QString fileName = openEvent->file();
        if( m_exportInProgress || m_pump.clipIsHeld() )
        {
            if( m_onArrival == OnArrival::IsDropped || arrivals >= kLoopStopsAt ) return true;
            if( m_onArrival == OnArrival::IsReposted )
            {
                request( fileName );
                return true;
            }
            m_requests.wait( openEvent );
            m_pump.hold( [this]() { m_requests.postNext(); } );
            return true;
        }
        const export_clip_hold::OpenRequests::Turn turn( m_requests, openEvent );
        if( !turn.granted() ) return true;
        opened << fileName;
        const Step step( steps, fileName );
        if( handler && !handler( fileName ) ) return false;
        return true;
    }

    struct Step
    {
        Step( QStringList &theSteps, const QString &fileName ) : steps( theSteps ), name( fileName ) { steps << name + QLatin1Char( '(' ); }
        ~Step() { steps << name + QLatin1Char( ')' ); }
        QStringList &steps;
        const QString name;
    };

    AnalysisPump &m_pump;
    const bool &m_exportInProgress;
    const OnArrival m_onArrival;
    export_clip_hold::OpenRequests m_requests;
};

// One export of either kind. A dialog sets the flag and the pump's hold, a batch only the flag.
class OpenExport
{
public:
    OpenExport( AnalysisPump &pump, bool &exportInProgress, ExportKind kind ) : m_pump( pump ), m_exportInProgress( exportInProgress )
    {
        if( kind == ExportKind::Dialog ) m_dialog = std::make_unique<export_clip_hold::DialogHold>( pump, exportInProgress );
        else m_exportInProgress = true;
    }
    void end()
    {
        if( !m_dialog ) m_exportInProgress = false;
        export_clip_hold::runHeld( m_dialog ? m_dialog->release() : m_pump.releaseExternalHold() );
    }

private:
    AnalysisPump &m_pump;
    bool &m_exportInProgress;
    std::unique_ptr<export_clip_hold::DialogHold> m_dialog;
};

// Three requests arrive during one export. Whether nothing opened during it, none came back during it, and each one opened once
// after it, in order.
bool openRequestsWaitForTheExport( ExportKind kind, OnArrival onArrival )
{
    AnalysisPump pump;
    bool exportInProgress = false;
    OpenRequestModel window( pump, exportInProgress, onArrival );
    OpenExport openExport( pump, exportInProgress, kind );
    window.request( QStringLiteral( "a" ) );
    window.request( QStringLiteral( "b" ) );
    window.deliver( 2 );
    window.request( QStringLiteral( "c" ) );
    window.deliver( 3 );
    const int openedDuring = static_cast<int>( window.opened.size() );
    const int arrivedDuring = window.arrivals;
    openExport.end();
    window.deliver( onArrival == OnArrival::Waits ? 6 : 0 );
    std::printf( "[open-request] export=%s arrival=%d opened_during=%d arrived_during=%d arrived=%d opened=%d\n",
                 kind == ExportKind::Dialog ? "single-frame" : "batch", static_cast<int>( onArrival ), openedDuring, arrivedDuring,
                 window.arrivals, static_cast<int>( window.opened.size() ) );
    return openedDuring == 0 && arrivedDuring == 3 && window.arrivals == 6 && window.opened.join( QLatin1Char( ' ' ) ) == QStringLiteral( "a b c" )
           && pump.releaseExternalHold().isEmpty();
}

} // namespace

// r21 (sol key, point 6): an open request that arrives during an export is kept and opens once after it.
TEST(ExportClipHold, AnOpenRequestWaitsForTheExportAndOpensOnce)
{
    for( const ExportKind kind : { ExportKind::Dialog, ExportKind::Batch } )
    {
        ASSERT_TRUE( openRequestsWaitForTheExport( kind, OnArrival::Waits ) );
        ASSERT_FALSE( openRequestsWaitForTheExport( kind, OnArrival::IsDropped ) );
        ASSERT_FALSE( openRequestsWaitForTheExport( kind, OnArrival::IsReposted ) );
    }
}

// r21: the request asks again each time it comes back. An analysis hands it back into an export, and that export into the next.
TEST(ExportClipHold, AnOpenRequestThatComesBackIntoAnotherExportOpensOnce)
{
    for( const ExportKind first : { ExportKind::Dialog, ExportKind::Batch } )
        for( const ExportKind second : { ExportKind::Dialog, ExportKind::Batch } )
        {
            AnalysisWorker worker;
            AnalysisPump pump;
            bool exportInProgress = false;
            OpenRequestModel window( pump, exportInProgress );
            pump.beginSession( &worker );
            window.request( QStringLiteral( "a" ) );
            ASSERT_TRUE( window.deliver( 1 ) );
            export_clip_hold::runHeld( pump.endSession() );   // posted again, and an export opens before it is delivered
            OpenExport firstExport( pump, exportInProgress, first );
            ASSERT_TRUE( window.deliver( 2 ) );
            firstExport.end();
            OpenExport secondExport( pump, exportInProgress, second );
            ASSERT_TRUE( window.deliver( 3 ) );
            window.request( QStringLiteral( "b" ) );
            ASSERT_TRUE( window.deliver( 4 ) );
            ASSERT_TRUE( window.opened.isEmpty() );
            ASSERT_EQ( 4, window.arrivals );
            secondExport.end();
            ASSERT_TRUE( window.deliver( 6 ) );
            ASSERT_EQ( 6, window.arrivals );
            ASSERT_TRUE( window.opened.join( QLatin1Char( ' ' ) ) == QStringLiteral( "a b" ) );
            ASSERT_TRUE( pump.releaseExternalHold().isEmpty() );
        }
}

// r24 (sol key on f0d1601d, point 1): only the file name waits, and the request that comes back is a new one made from it. That is
// the one way in Qt 5 and in Qt 6, so this row runs what a Qt 5 build does.
TEST(ExportClipHold, AnOpenRequestIsMadeAgainFromItsFileName)
{
    const QStringList names{ QStringLiteral( "a" ), QStringLiteral( "a b" ), QStringLiteral( "\u00e4" ), QStringLiteral( "a%20b" ) };
    const int count = static_cast<int>( names.size() );
    for( const ExportKind kind : { ExportKind::Dialog, ExportKind::Batch } )
    {
        AnalysisPump pump;
        bool exportInProgress = false;
        OpenRequestModel window( pump, exportInProgress );
        OpenExport openExport( pump, exportInProgress, kind );
        for( const QString &name : names ) window.request( name );
        ASSERT_TRUE( window.deliver( count ) );   // here the first requests end, and Qt destroys them
        ASSERT_TRUE( window.opened.isEmpty() );
        openExport.end();
        window.deliver( 2 * count );
        std::printf( "[open-request] names sent=%d opened=%d equal=%d\n", count, static_cast<int>( window.opened.size() ),
                     window.opened == names ? 1 : 0 );
        ASSERT_TRUE( window.opened == names );
        ASSERT_EQ( 2 * count, window.arrivals );
    }
}

namespace
{

// Where the requests b and c come from while a, which waited for the export, is still to be handled or is being handled.
enum class NextArrive
{
    DuringTheExport,
    InItsDialog,       // the event loop of a dialog that the handling of a shows
    InItsAnalysis      // the pump of an analysis that the handling of a starts
};

enum class FirstEnds
{
    Normally,
    ByAnEarlyReturn,
    ByAnException
};

// A dialog of the app, such as the one for a missing file: an event loop inside the handling. It delivers what is posted.
void showDialog()
{
    QEventLoop dialog;
    QTimer::singleShot( 20, &dialog, &QEventLoop::quit );
    dialog.exec();
}

// The order in which the handling of a, b and c starts and ends.
QString openRequestSteps( ExportKind kind, NextArrive arrive, FirstEnds firstEnds )
{
    AnalysisWorker worker;
    AnalysisPump pump;
    bool exportInProgress = false;
    OpenRequestModel window( pump, exportInProgress );
    const auto requestTheNext = [&window]()
    {
        window.request( QStringLiteral( "b" ) );
        window.request( QStringLiteral( "c" ) );
    };
    window.handler = [&]( const QString &fileName )
    {
        const bool isFirst = fileName == QStringLiteral( "a" );
        if( isFirst && arrive == NextArrive::InItsDialog ) requestTheNext();
        if( isFirst && arrive == NextArrive::InItsAnalysis )
        {
            pump.beginSession( &worker );
            requestTheNext();
            showDialog();
            export_clip_hold::runHeld( pump.endSession() );
        }
        showDialog();
        if( isFirst && firstEnds == FirstEnds::ByAnException ) throw std::runtime_error( "the load failed" );
        return !isFirst || firstEnds == FirstEnds::Normally;
    };
    OpenExport openExport( pump, exportInProgress, kind );
    window.request( QStringLiteral( "a" ) );
    if( arrive == NextArrive::DuringTheExport ) requestTheNext();
    window.deliver( arrive == NextArrive::DuringTheExport ? 3 : 1 );
    openExport.end();
    window.deliver( 6 );   // each of the three arrives twice: it waits once
    const QString steps = window.steps.join( QLatin1Char( ' ' ) );
    std::printf( "[open-request] export=%s next=%d first_ends=%d arrived=%d steps=%s\n", kind == ExportKind::Dialog ? "single-frame" : "batch",
                 static_cast<int>( arrive ), static_cast<int>( firstEnds ), window.arrivals, qPrintable( steps ) );
    return steps;
}

int wrongOpenRequestOrders( FirstEnds firstEnds )
{
    int wrong = 0;
    for( const ExportKind kind : { ExportKind::Dialog, ExportKind::Batch } )
        for( const NextArrive arrive : { NextArrive::DuringTheExport, NextArrive::InItsDialog, NextArrive::InItsAnalysis } )
            if( openRequestSteps( kind, arrive, firstEnds ) != QStringLiteral( "a( a) b( b) c( c)" ) ) ++wrong;
    return wrong;
}

} // namespace

// r24 (sol key on f0d1601d, point 3): a session load shows dialogs, and their event loop delivers the next request. That one starts
// only after the load has ended, whenever it came, so the clips of two sessions cannot mix. Each one runs once, in order.
TEST(ExportClipHold, AnOpenRequestStartsOnlyAfterTheEarlierOneHasEnded)
{
    ASSERT_EQ( 0, wrongOpenRequestOrders( FirstEnds::Normally ) );
}

TEST(ExportClipHold, AnOpenRequestThatEndsEarlyLetsTheNextOneRun)
{
    ASSERT_EQ( 0, wrongOpenRequestOrders( FirstEnds::ByAnEarlyReturn ) );
    ASSERT_EQ( 0, wrongOpenRequestOrders( FirstEnds::ByAnException ) );
}

// r24: the turn of a request comes while an analysis has the clip. It waits again, keeps its place before c, and opens once.
TEST(ExportClipHold, AnOpenRequestWhoseTurnComesDuringAnAnalysisWaitsAgain)
{
    for( const ExportKind kind : { ExportKind::Dialog, ExportKind::Batch } )
    {
        AnalysisWorker worker;
        AnalysisPump pump;
        bool exportInProgress = false;
        OpenRequestModel window( pump, exportInProgress );
        window.handler = [&]( const QString &fileName )
        {
            showDialog();
            if( fileName == QStringLiteral( "a" ) ) pump.beginSession( &worker );   // still open when a has ended
            return true;
        };
        OpenExport openExport( pump, exportInProgress, kind );
        for( const char *name : { "a", "b", "c" } ) window.request( QString::fromLatin1( name ) );
        ASSERT_TRUE( window.deliver( 3 ) );
        openExport.end();
        window.deliver( 5 );   // a, and b into the analysis
        const QString during = window.steps.join( QLatin1Char( ' ' ) );
        const bool sessionWasOpen = pump.sessionOpen();
        export_clip_hold::runHeld( pump.endSession() );
        window.deliver( 7 );   // b, then c
        const QString after = window.steps.join( QLatin1Char( ' ' ) );
        std::printf( "[open-request] turn in an analysis: export=%s during=%s after=%s arrived=%d\n",
                     kind == ExportKind::Dialog ? "single-frame" : "batch", qPrintable( during ), qPrintable( after ), window.arrivals );
        ASSERT_TRUE( sessionWasOpen );
        ASSERT_TRUE( during == QStringLiteral( "a( a)" ) );
        ASSERT_TRUE( after == QStringLiteral( "a( a) b( b) c( c)" ) );
        ASSERT_EQ( 7, window.arrivals );
        ASSERT_TRUE( pump.releaseExternalHold().isEmpty() );
    }
}

// r24 (sol key on f0d1601d, point 2): the text of the abort helper goes through the compiler as C++11 and C++14, which MLVApp.pro
// gives to Qt 5 kits, and as C++17. A small stand-in takes the place of QVector. The line that the key refused is the check that
// this row can fail: it passes only as C++17.
TEST(ExportClipHold, TheAbortHelperCompilesAsCpp14)
{
    const QString name = QStringLiteral( "g++" );
    QString compiler = QStandardPaths::findExecutable( name );
    if( compiler.isEmpty() ) compiler = QStandardPaths::findExecutable( name, { QStringLiteral( "C:/Qt/Tools/mingw1310_64/bin" ) } );
    if( compiler.isEmpty() ) SKIP_TEST( "no g++ on this host" );
    QTemporaryDir folder;
    ASSERT_TRUE( folder.isValid() );
    const auto compiles = [&]( const QString &helper, const char *standard )
    {
        const QString path = folder.filePath( QStringLiteral( "helper.cpp" ) );
        QFile file( path );
        if( !file.open( QIODevice::WriteOnly | QIODevice::Truncate ) ) return false;
        file.write( "#include <memory>\n#include <utility>\n#include <vector>\n"
                    "template <typename T> class QVector : public std::vector<T> {};\n" );
        file.write( helper.toUtf8() );
        file.write( "struct Receipt {};\n"
                    "void abortTwice( QVector<Receipt *> &queue )\n"
                    "{ AbandonedJobs<Receipt> jobs; jobs.take( queue ); jobs.take( queue ); jobs.destroy(); }\n" );
        file.close();
        QProcess process;
        process.setProcessChannelMode( QProcess::MergedChannels );
        process.start( compiler, { QStringLiteral( "-fsyntax-only" ), QStringLiteral( "-pedantic-errors" ),
                                   QStringLiteral( "-std=%1" ).arg( QString::fromLatin1( standard ) ), path } );
        const bool ended = process.waitForFinished( 60000 );
        const bool passed = ended && process.exitStatus() == QProcess::NormalExit && process.exitCode() == 0;
        std::printf( "[abort-helper] %s ended=%d passed=%d %s\n", standard, ended ? 1 : 0, passed ? 1 : 0,
                     qPrintable( QString::fromLocal8Bit( process.readAll() ).section( QStringLiteral( "error:" ), 1, 1 ).section( QLatin1Char( '\n' ), 0, 0 ) ) );
        return passed;
    };
    const QString helper = classText( "template <typename Job>\nclass AbandonedJobs\n" );
    ASSERT_TRUE( !helper.isEmpty() );
    ASSERT_TRUE( compiles( helper, "c++17" ) );
    ASSERT_TRUE( compiles( helper, "c++14" ) );
    ASSERT_TRUE( compiles( helper, "c++11" ) );
    const QString refused = QString( helper ).replace( QStringLiteral( "for( Job *job : jobs )" ),
                                                       QStringLiteral( "for( Job *job : std::as_const( queue ) )" ) );
    ASSERT_TRUE( refused != helper );
    ASSERT_TRUE( compiles( refused, "c++17" ) );
    ASSERT_FALSE( compiles( refused, "c++14" ) );
}

// ---- From here on the tests read source text only: they show that MainWindow and the dialog use the code tested above. ----

TEST(ExportClipHoldWiring, TheExportHoldsBeforeTheDialogAndReleasesAfterTheWorker)
{
    const QString body = functionBody( readSource( "platform/qt/MainWindow.cpp" ),
                                       "void MainWindow::on_actionExportCurrentFrame_triggered(" );
    ASSERT_TRUE( !body.isEmpty() );
    int last = -1;
    // r20: the hold comes before the dialog and the dialog has an owner, so an exception ends the dialog first and then the hold.
    for( const char *step : { "ui->actionPlay->setChecked( false );", "settleClipAfterPlayStop();",
                              "export_clip_hold::DialogHold clipHold(", "m_clipLifecycleBarrier,",
                              "std::unique_ptr<SingleFrameExportDialog> dialogOwner( exportDialog );", "m_pRenderThread->lock();",
                              "exportDialog->exec();", "dialogOwner.reset();", "clipHold.release();",
                              "export_clip_hold::runHeld( held );" } )
    {
        const int at = body.indexOf( QString::fromLatin1( step ) );
        std::printf( "[export-hold-wiring] %s at %d\n", step, at );
        ASSERT_TRUE( at > last );
        last = at;
    }
}

// Stopping Play restores the receipt's debayer and Dual ISO settings before the export reads the clip, and the frame
// presented late finds nothing left to set.
TEST(ExportClipHoldWiring, ThePlayStopRestoresTheReceiptsSettingsAndALateFrameWritesNothing)
{
    const QString source = readSource( "platform/qt/MainWindow.cpp" );
    const QString toggled = functionBody( source, "void MainWindow::on_actionPlay_toggled(bool checked)" );
    const int stopped = toggled.indexOf( QStringLiteral( "m_playbackStopped = true;" ) );
    const int debayer = toggled.indexOf( QStringLiteral( "\n    selectDebayerAlgorithm();\n    applyEffectiveDualIsoPlaybackSettings();\n" ) );
    ASSERT_TRUE( stopped > 0 && debayer > stopped );
    const QString settle = functionBody( source, "void MainWindow::settleClipAfterPlayStop(" );
    ASSERT_TRUE( settle.contains( QStringLiteral( "if( !m_playbackStopped ) return;" ) ) );
    ASSERT_TRUE( settle.contains( QStringLiteral( "m_playbackStopped = false;" ) ) );
    const QString presented = functionBody( source, "void MainWindow::finishPresentedFrame(" );
    ASSERT_TRUE( presented.contains( QStringLiteral( "settleClipAfterPlayStop();" ) ) );
    ASSERT_FALSE( presented.contains( QStringLiteral( "selectDebayerAlgorithm();" ) ) );
}

TEST(ExportClipHoldWiring, BothExportChannelsBorrowTheClipTheDialogOpenedWith)
{
    const QString source = readSource( "platform/qt/SingleFrameExportDialog.cpp" );
    ASSERT_TRUE( !source.isEmpty() );
    ASSERT_EQ( 2, static_cast<int>( source.count( QStringLiteral( "started = startOnClip( [" ) ) ) );
    ASSERT_EQ( 1, static_cast<int>( source.count( QStringLiteral( "m_runner.start(" ) ) ) );
    ASSERT_TRUE( functionBody( source, "bool SingleFrameExportDialog::startOnClip(" ).contains( QStringLiteral(
        "m_runner.start( export_clip_hold::withClipBorrow<SingleFrameExportResult>( m_clipBarrier, m_clipGeneration," ) ) );
    ASSERT_TRUE( source.contains( QStringLiteral( "m_clipGeneration(clipBarrier.generation())" ) ) );
}

TEST(ExportClipHoldWiring, PlayDoesNotAdvanceDuringTheExport)
{
    const QString body = functionBody( readSource( "platform/qt/MainWindow.cpp" ), "void MainWindow::timerFrameEvent(" );
    const int guard = body.indexOf( QStringLiteral( "if( m_lookAssistPump.clipIsHeld() ) return;" ) );
    ASSERT_TRUE( guard >= 0 );
    ASSERT_TRUE( body.indexOf( QStringLiteral( "playbackHandling( timeDiff );" ) ) > guard );
}

namespace
{
QString codeOnly( const QString &source );
}

// Every other path of the PR's table: the function and the guard it carries.
TEST(ExportClipHoldWiring, EveryPathToTheClipWaitsForTheExport)
{
    const QString source = readSource( "platform/qt/MainWindow.cpp" );
    struct Site
    {
        const char *signature;
        const char *guard;
        int count;
    };
    const Site sites[] = {
        { "void MainWindow::setSliders(ReceiptSettings *receipt, bool paste)",
          "export_clip_hold::runOrHoldForExport( m_lookAssistPump, m_exportInProgress, analyseAfterPaint );", 1 },
        // the first wait and the one that every retry starts
        { "void MainWindow::setSliders(ReceiptSettings *receipt, bool paste)",
          "export_clip_hold::armBaselineWait( m_lookAssistPump, m_exportInProgress, export_clip_hold::preciseSingleShot( this ),", 2 },
        { "void MainWindow::on_checkBoxLookAssistEnable_clicked(",
          "export_clip_hold::runOrHoldForExport( m_lookAssistPump, m_exportInProgress, applyAfterBaselineFrame );", 1 },
        { "void MainWindow::on_checkBoxLookAssistEnable_clicked(",
          "export_clip_hold::armBaselineWait( m_lookAssistPump, m_exportInProgress, export_clip_hold::preciseSingleShot( this ),", 2 },
        { "void MainWindow::executePendingLookAssistResume(", "if( m_lookAssistPump.clipIsHeld() )", 1 },
        { "void MainWindow::startDynamicLookAssistSamplingForReceipt(",
          "export_clip_hold::heldSamplerLanding( m_lookAssistPump, m_dynamicLookAssistSampler,", 1 },
        { "void MainWindow::maybeResumeAutoPlayNextAfterLookAssist(", "export_clip_hold::resumeAutoPlayNext(", 1 },
        { "void MainWindow::scheduleAutoPlayNextSafetyTimeout(",
          "export_clip_hold::runOrHoldForExport( m_lookAssistPump, m_exportInProgress, check );", 1 },
        { "void MainWindow::scheduleAutoPlayNextClip(",
          "export_clip_hold::runOrHoldForExport( m_lookAssistPump, m_exportInProgress, playNextClip );", 1 },
        { "void MainWindow::requestFrameRefresh(", "if( m_lookAssistPump.arrivedWhileClipIsHeld() )", 1 },
        // r26: a refresh with a last moment resets the frame cache in a later retry, and that one waits too.
        { "void MainWindow::requestFrameRefresh(", "const bool busy = m_frameStillDrawing || m_lookAssistPump.clipIsHeld() ||", 1 },
        // r20 (sol key, point 2): a batch sets only the flag, so the close asks for both. Nothing that acts runs before it (below).
        { "void MainWindow::closeEvent(", "if( m_exportInProgress || m_lookAssistPump.clipIsHeld() )\n    {\n        event->ignore();\n"
          "        m_lookAssistPump.hold( [this]() { close(); } );\n        return;\n    }", 1 },
        { "void MainWindow::postPlaybackReconWarm(", "if( m_exportInProgress || m_lookAssistPump.pumping() )\n    {\n"
          "        m_lookAssistPump.hold( [this, clipGeneration]() { postPlaybackReconWarm( clipGeneration ); } );", 1 },
        { "void MainWindow::scheduleClipReopenRetry(", "const bool clipHeld = m_exportInProgress", 1 },
        // r23: the file name of an open request waits, and the pump hands back the word to post the next one.
        { "bool MainWindow::event(", "m_openRequests.wait( openEvent );\n"
          "            m_lookAssistPump.hold( [this]() { m_openRequests.postNext(); } );\n            return true;", 1 },
    };
    for( const Site &site : sites )
    {
        const QString body = functionBody( source, site.signature );
        std::printf( "[export-hold-wiring] %s\n", site.signature );
        ASSERT_TRUE( !body.isEmpty() );
        ASSERT_EQ( site.count, static_cast<int>( body.count( QString::fromLatin1( site.guard ) ) ) );
    }
    // Nothing before the guard of an open request returns or opens anything. r23: its turn is the next question, and the turn lasts
    // as long as the block that opens the file.
    const QString open = codeOnly( functionBody( source, "bool MainWindow::event(" ) );
    ASSERT_TRUE( open.startsWith( QStringLiteral( "bool MainWindow::event(QEvent *event) { if (event->type() == QEvent::FileOpen) { "
        "QFileOpenEvent *openEvent = static_cast<QFileOpenEvent *>(event); QString fileName = openEvent->file(); "
        "if( m_exportInProgress || m_lookAssistPump.clipIsHeld() ) { m_openRequests.wait( openEvent ); "
        "m_lookAssistPump.hold( [this]() { m_openRequests.postNext(); } ); return true; } "
        "const export_clip_hold::OpenRequests::Turn turn( m_openRequests, openEvent ); if( !turn.granted() ) return true; "
        "if( QFile(fileName).exists() &&" ) ) );
    ASSERT_EQ( 1, static_cast<int>( source.count( QStringLiteral( "m_openRequests( postTo( this ) )" ) ) ) );
    ASSERT_EQ( 1, static_cast<int>( source.count( QStringLiteral(
        "return [receiver]( QEvent *request ) { QCoreApplication::postEvent( receiver, request ); };" ) ) ) );
    ASSERT_EQ( 4, static_cast<int>( source.count( QStringLiteral( "m_openRequests" ) ) ) );
    const QString close = codeOnly( functionBody( source, "void MainWindow::closeEvent(" ) );
    // r26: only the mark that keeps prompts away from a close comes first, and it goes again with an event that is ignored.
    ASSERT_TRUE( close.startsWith( QStringLiteral(
        "void MainWindow::closeEvent(QCloseEvent *event) { const ClosingHold closing( m_closing, *event ); if( m_exportInProgress ||" ) ) );
    // r20 (sol key, point 3): the redraw after the GL fallback has no way round the hold.
    const int fallback = source.indexOf( QStringLiteral( "&GpuDisplayWindow::cpuViewRestored" ) );
    const int fallbackEnd = source.indexOf( QStringLiteral( "\n            } );" ), fallback );
    ASSERT_TRUE( fallback > 0 && fallbackEnd > fallback );
    const QString restored = codeOnly( source.mid( fallback, fallbackEnd - fallback ) );
    ASSERT_TRUE( restored.endsWith( QStringLiteral(
        "export_clip_hold::runWhenClipIsFree( m_lookAssistPump, m_exportInProgress, [this]() "
        "{ if ( m_fileLoaded && !ui->actionPlay->isChecked() ) drawFrame(); } );" ) ) );
    ASSERT_EQ( 1, static_cast<int>( restored.count( QStringLiteral( "drawFrame" ) ) ) );
    // The automation autoplay start and stop wait too. No other code drives the pump's external hold.
    const int autoplay = source.indexOf( QStringLiteral( "const bool waiting = m_lookAssistPump.clipIsHeld();" ) );
    const int autoplayWait = source.indexOf( QStringLiteral( "                    if( waiting )\n" ), autoplay );
    ASSERT_TRUE( autoplay > 0 && autoplayWait > autoplay );
    ASSERT_TRUE( source.indexOf( QStringLiteral( "if( !programmaticPlay( \"autoplay\", autoplaySeconds ) )" ) ) > autoplayWait );
    ASSERT_EQ( 0, static_cast<int>( source.count( QStringLiteral( "setExternalHold(" ) ) ) );
}

// r30 (adversary 672e9db7 A1): the slot is the only place that writes a picked pattern to the clip, and it asks first. What waited is
// applied right after the export gives the clip back and before the work that waited with it.
TEST(ExportClipHoldWiring, APickedPatternWaitsForTheExport)
{
    const QString source = readSource( "platform/qt/MainWindow.cpp" );
    const QString slot = codeOnly( functionBody( source, "void MainWindow::on_DualIsoPatternComboBox_currentIndexChanged(" ) );
    ASSERT_TRUE( slot.startsWith( QStringLiteral( "void MainWindow::on_DualIsoPatternComboBox_currentIndexChanged(int index) { "
        "const bool waits = export_clip_hold::decoderEditWaits( m_lookAssistPump, m_frameStillDrawing ); "
        "m_pendingDualIsoPattern = m_fileLoaded && waits ? index : -1; if( !m_fileLoaded || waits ) return; " ) ) );
    const QString pending = codeOnly( functionBody( source, "void MainWindow::applyPendingDualIsoPattern(" ) );
    ASSERT_TRUE( pending.endsWith( QStringLiteral( "on_DualIsoPatternComboBox_currentIndexChanged( index );" ) ) );
    ASSERT_FALSE( pending.contains( QStringLiteral( "m_pMlvObject" ) ) );
    ASSERT_TRUE( codeOnly( functionBody( source, "void MainWindow::on_actionExportCurrentFrame_triggered(" ) ).endsWith( QStringLiteral(
        "const auto held = clipHold.release(); if( !m_exportInProgress && m_fileLoaded ) m_frameChanged = true; "
        "applyPendingDualIsoPattern(); export_clip_hold::runHeld( held );" ) ) );
}

// r30 (adversary 672e9db7 A5): the autoplay start asks for any export before it asks or starts anything else.
TEST(ExportClipHoldWiring, TheAutoplayStartWaitsForAnyExportFirst)
{
    const QString source = readSource( "platform/qt/MainWindow.cpp" );
    const int start = source.indexOf( QStringLiteral( "*startAutoplay = [this, pendingStart," ) );
    const int asks = source.indexOf( QStringLiteral( "QScopedValueRollback<QElapsedTimer> resumeBudget(" ), start );
    ASSERT_TRUE( start > 0 && asks > start );
    ASSERT_TRUE( codeOnly( source.mid( start, asks - start ) ).endsWith( QStringLiteral(
        "]() { if( m_exportInProgress ) { if( const auto again = pendingStart.lock() ) "
        "m_lookAssistPump.hold( [again]() { (*again)(); } ); return; }" ) ) );
}

// r23 (sol key on f0d1601d, points 1 and 2), source text only: what the open requests and the abort helper do needs neither Qt 6
// nor C++17, and MainWindow copies no event for an open request.
TEST(ExportClipHoldWiring, TheOpenRequestsNeedNoQt6Call)
{
    const QString requests = codeOnly( classText( "class OpenRequests\n" ) );
    ASSERT_TRUE( requests.contains( QStringLiteral( "new QFileOpenEvent( m_waiting.first() );" ) ) );
    for( const char *absent : { "clone", "heldCopy", "QT_VERSION" } ) ASSERT_FALSE( requests.contains( QString::fromLatin1( absent ) ) );
    ASSERT_EQ( 0, static_cast<int>( readSource( "platform/qt/MainWindow.cpp" ).count( QStringLiteral( "heldCopy" ) ) ) );
}

TEST(ExportClipHoldWiring, TheAbortHelperNamesNoCpp17Call)
{
    const QString helper = codeOnly( classText( "template <typename Job>\nclass AbandonedJobs\n" ) );
    ASSERT_TRUE( helper.contains( QStringLiteral( "const QVector<Job *> &jobs = queue;" ) ) );
    ASSERT_FALSE( codeOnly( readSource( "platform/qt/ExportClipHold.h" ) ).contains( QStringLiteral( "as_const" ) ) );
}

// Adversary 78fd1e8f A1: the paused recon warm waits for the export and is not lost. Its repost timer still runs during one, and
// a queued warm that the export drops is posted again (and held) before the dialog opens.
TEST(ExportClipHoldWiring, APausedReconWarmThatMeetsTheExportRunsAfterIt)
{
    const QString source = readSource( "platform/qt/MainWindow.cpp" );
    const QString repost = functionBody( source, "void MainWindow::schedulePlaybackReconWarmRepost(" );
    ASSERT_TRUE( repost.contains( QStringLiteral( "postPlaybackReconWarm( clipGeneration );" ) ) );
    ASSERT_FALSE( repost.contains( QStringLiteral( "m_exportInProgress" ) ) );
    ASSERT_FALSE( functionBody( source, "void MainWindow::postPlaybackReconWarm(" ).contains( QStringLiteral( "if( m_exportInProgress ) return;" ) ) );
    const QString frame = functionBody( source, "void MainWindow::on_actionExportCurrentFrame_triggered(" );
    int last = -1;
    for( const char *step : { "export_clip_hold::DialogHold clipHold(",
                              "const int droppedWarms = m_pRenderThread->dropQueuedPlaybackReconWarmsLocked();", "m_pRenderThread->unlock();",
                              "m_playbackReconWarmPosts = playback_recon_warm_run::postsAfterDrop( m_playbackReconWarmPosts, droppedWarms );",
                              "if( droppedWarms > 0 ) postPlaybackReconWarm( m_playbackRoutePrewarmClipGeneration );", "exportDialog->exec();" } )
    {
        const int at = frame.indexOf( QString::fromLatin1( step ) );
        ASSERT_TRUE( at > last );
        last = at;
    }
    ASSERT_TRUE( readSource( "platform/qt/RenderFrameThread.cpp" ).contains( QStringLiteral(
        "return playback_recon_warm_run::dropQueuedWarms( m_reconRequests );" ) ) );
    // Adversary 765a3953 A1: every post asks for budget right before it counts, and nothing else counts one.
    ASSERT_TRUE( functionBody( source, "void MainWindow::postPlaybackReconWarm(" ).contains( QStringLiteral(
        "if( !playback_recon_warm_run::postsRemain( m_playbackReconWarmPosts ) ) return;\n        ++m_playbackReconWarmPosts;" ) ) );
    ASSERT_EQ( 1, static_cast<int>( source.count( QStringLiteral( "++m_playbackReconWarmPosts" ) ) ) );
}

// Adversary 78fd1e8f A3: the automation smoke imports clips, moves the playhead and starts Play from its own timers.
TEST(ExportClipHoldWiring, TheAutoSessionSmokeWaitsForTheExport)
{
    const QString body = functionBody( readSource( "platform/qt/MainWindow.cpp" ), "void MainWindow::maybeStartAutoSessionSmokeFromEnv(" );
    ASSERT_TRUE( !body.isEmpty() );
    const int poll = body.indexOf( QStringLiteral( "connect( poll, &QTimer::timeout" ) );
    const int guard = body.indexOf( QStringLiteral( "if( m_exportInProgress ) return;" ), poll );
    ASSERT_TRUE( poll > 0 && guard > poll );
    for( const char *action : { "poll->stop();", "programmaticStop(", "startPlayForAutoSessionSmoke();", "\"setValue\"" } )
        ASSERT_TRUE( body.indexOf( QString::fromLatin1( action ) ) > guard );
    ASSERT_TRUE( body.contains( QStringLiteral( "export_clip_hold::runOrHoldForExport( m_lookAssistPump, m_exportInProgress, startSmoke );" ) ) );
    ASSERT_EQ( 0, static_cast<int>( body.count( QStringLiteral( " startSmoke(" ) ) ) );
}

// Adversary 78fd1e8f A4: every timer that ends the app goes through the hold.
TEST(ExportClipHoldWiring, NoTimerEndsTheAppDuringTheExport)
{
    const QString source = readSource( "platform/qt/MainWindow.cpp" );
    const int timedExits = static_cast<int>( source.count( QRegularExpression( QStringLiteral(
        "singleShot\\([^;]*\\{\\s*qApp->(exit|quit)\\(" ) ) ) );
    const int heldExits = static_cast<int>( source.count( QRegularExpression( QStringLiteral(
        "singleShot\\([^;]*\\{\\s*export_clip_hold::runOrHoldForExport\\( m_lookAssistPump, m_exportInProgress,\\s*"
        "\\[[^\\]]*\\]\\(\\)\\s*\\{\\s*qApp->exit\\(" ) ) ) );
    ASSERT_EQ( 3, timedExits );
    ASSERT_EQ( 3, heldExits );
}

// A batch export hands back what waited for it, after the flag is down and the clip is open again.
TEST(ExportClipHoldWiring, TheBatchExportReleasesWhatItHeld)
{
    const QString body = functionBody( readSource( "platform/qt/MainWindow.cpp" ), "void MainWindow::exportHandler( void )" );
    const int down = body.indexOf( QStringLiteral( "m_exportInProgress = false;" ) );
    const int release = body.indexOf( QStringLiteral( "export_clip_hold::runHeld( m_lookAssistPump.releaseExternalHold() );" ) );
    ASSERT_TRUE( down > 0 );
    ASSERT_TRUE( release > down );
}

namespace
{

// Comments gone, literals emptied, every run of white space one space.
QString codeOnly( const QString &source )
{
    static const QRegularExpression token( QStringLiteral(
        "//[^\\n]*|/\\*.*?\\*/|\"(?:\\\\.|[^\"\\\\\\n])*\"|'(?:\\\\.|[^'\\\\\\n])+'" ),
        QRegularExpression::DotMatchesEverythingOption );
    QString out;
    qsizetype from = 0;
    for( auto it = token.globalMatch( source ); it.hasNext(); )
    {
        const QRegularExpressionMatch match = it.next();
        out += source.mid( from, match.capturedStart() - from );
        out += match.captured().startsWith( QLatin1Char( '/' ) ) ? QStringLiteral( " " ) : QStringLiteral( "\"\"" );
        from = match.capturedEnd();
    }
    return ( out + source.mid( from ) ).simplified();
}

const QString kJobEnd = QStringLiteral( "emit exportReady();" );
const QString kFailedJobEnd = QStringLiteral( "endFailedJob();" );

// What is wrong with the ends of one batch export function, one line each. exportHandler goes on only when a job sends
// exportReady, so every way out of the function sends it exactly once, as its last step and under no condition of its own. A
// return inside a lambda leaves only the lambda. The helper endFailedJob counts when its own last step is exportReady.
QStringList jobEndProblems( const QString &function )
{
    QString code = codeOnly( function );
    QStringList problems;
    static const QRegularExpression lambda( QStringLiteral( "\\[[^\\[\\]]*\\] ?\\([^()]*\\) ?(?:mutable ?)?(?:-> ?[\\w:]+ ?)?\\{" ) );
    bool helperEnds = false;
    for( QRegularExpressionMatch match = lambda.match( code ); match.hasMatch(); match = lambda.match( code ) )
    {
        qsizetype end = match.capturedEnd();
        for( int depth = 1; end < code.size() && depth > 0; ++end )
        {
            if( code.at( end ) == QLatin1Char( '{' ) ) ++depth;
            else if( code.at( end ) == QLatin1Char( '}' ) ) --depth;
        }
        const QString body = code.mid( match.capturedEnd(), end - 1 - match.capturedEnd() ).trimmed();
        if( code.left( match.capturedStart() ).endsWith( QStringLiteral( "const auto endFailedJob = " ) ) )
            helperEnds = body.endsWith( QStringLiteral( "; " ) + kJobEnd ) && body.count( kJobEnd ) == 1
                         && !body.contains( QStringLiteral( "return" ) );
        else if( body.contains( QStringLiteral( "exportReady" ) ) ) problems << QStringLiteral( "exportReady in a lambda" );
        code.replace( match.capturedStart(), end - match.capturedStart(), QStringLiteral( "LAMBDA" ) );
    }
    if( helperEnds ) code.replace( kFailedJobEnd, kJobEnd );
    code = code.trimmed();

    const auto context = [&code]( qsizetype at ) { return code.mid( qMax<qsizetype>( 0, at - 70 ), 90 ); };
    static const QRegularExpression endBefore( QStringLiteral( "[;{}] ?emit exportReady\\(\\);$" ) );
    static const QRegularExpression leaves( QStringLiteral( "\\b(?:return|throw|goto)\\b" ) );
    for( auto it = leaves.globalMatch( code ); it.hasNext(); )
    {
        const qsizetype at = it.next().capturedStart();
        if( !code.mid( at ).startsWith( QStringLiteral( "return;" ) ) || !endBefore.match( code.left( at ).trimmed() ).hasMatch() )
            problems << QStringLiteral( "leaves without ending the job: " ) + context( at );
    }
    if( !endBefore.match( code ).hasMatch() ) problems << QStringLiteral( "runs to its end without ending the job" );
    for( qsizetype at = code.indexOf( kJobEnd ); at >= 0; at = code.indexOf( kJobEnd, at + 1 ) )
    {
        const QString after = code.mid( at + kJobEnd.size() ).trimmed();
        if( !after.isEmpty() && !after.startsWith( QStringLiteral( "return;" ) ) )
            problems << QStringLiteral( "goes on after ending the job: " ) + context( at );
    }
    return problems;
}

// The functions exportHandler starts for a job, read from its text, so a new one is checked too. A call on another object, as
// m_pStatusDialog->startExportTime(), is no job.
QStringList batchExportFunctions( const QString &source )
{
    static const QRegularExpression start( QStringLiteral( "(?<![\\w>.])(startExport\\w*)\\(" ) );
    QStringList names;
    for( auto it = start.globalMatch( codeOnly( functionBody( source, "void MainWindow::exportHandler( void )" ) ) ); it.hasNext(); )
        names << it.next().captured( 1 );
    names.removeDuplicates();
    return names;
}

} // namespace

// r17: a batch job that returned without exportReady left the window disabled and kept everything held for the batch, a timed exit
// too. Reads the text of every function that runs a job, the macOS one included. On 60f520cc seven returns are reported.
TEST(ExportClipHoldWiring, EveryReturnOfABatchExportEndsItsJob)
{
    const QString source = readSource( "platform/qt/MainWindow.cpp" );
    ASSERT_EQ( 1, static_cast<int>( source.count( QStringLiteral( "connect( this, SIGNAL(exportReady()), this, SLOT(exportHandler()) );" ) ) ) );
    const QStringList functions = batchExportFunctions( source );
    for( const char *name : { "startExportPipe", "startExportCdng", "startExportMlv", "startExportAVFoundation" } )
        ASSERT_TRUE( functions.contains( QString::fromLatin1( name ) ) );
    int problems = 0;
    for( const QString &name : functions )
    {
        const QString body = functionBody( source, QStringLiteral( "void MainWindow::%1(" ).arg( name ).toLatin1().constData() );
        ASSERT_TRUE( !body.isEmpty() );
        for( const QString &problem : jobEndProblems( body ) )
        {
            ++problems;
            std::printf( "[batch-job-end] %s %s\n", qPrintable( name ), qPrintable( problem ) );
        }
    }
    std::printf( "[batch-job-end] functions=%d problems=%d\n", static_cast<int>( functions.size() ), problems );
    ASSERT_EQ( 0, problems );
}

// The check above sees a return that a later change adds or breaks: each real end with its exportReady taken out, a bare return
// put in after each error message, and one row for each way a text can look right.
TEST(ExportClipHoldWiring, TheJobEndCheckReportsAReturnThatALaterChangeAdds)
{
    const QString source = readSource( "platform/qt/MainWindow.cpp" );
    int broken = 0;
    for( const QString &name : batchExportFunctions( source ) )
    {
        const QString body = codeOnly( functionBody( source, QStringLiteral( "void MainWindow::%1(" ).arg( name ).toLatin1().constData() ) );
        const int before = static_cast<int>( jobEndProblems( body ).size() );
        for( const QString &end : { kJobEnd, kFailedJobEnd } )
            for( qsizetype at = body.indexOf( end ); at >= 0; at = body.indexOf( end, at + 1 ) )
            {
                ++broken;
                ASSERT_TRUE( jobEndProblems( QString( body ).remove( at, end.size() ) ).size() > before );
            }
        const QString drawingOff = QStringLiteral( "m_dontDraw = true;" );
        const qsizetype early = body.indexOf( drawingOff );
        ASSERT_TRUE( early > 0 );
        ASSERT_TRUE( jobEndProblems( QString( body ).insert( early + drawingOff.size(), QStringLiteral( " if( late ) return;" ) ) ).size() > before );
    }
    std::printf( "[batch-job-end] real ends broken one at a time=%d\n", broken );
    ASSERT_TRUE( broken >= 16 );

    const QString end = QStringLiteral( " work(); emit exportReady();" );
    const QString helper = QStringLiteral( "void f() { const auto endFailedJob = [&]() { m_dontDraw = false; emit exportReady(); };" );
    const QString good[] = {
        QStringLiteral( "void f() {" ) + end,
        QStringLiteral( "void f() { if( bad ) { show(); emit exportReady(); return; }" ) + end,
        QStringLiteral( "void f() { const auto g = [this]( int a, int /*b*/ ) -> bool { if( a ) return false; return true; };" ) + end,
        helper + QStringLiteral( " if( bad ) { endFailedJob(); return; }" ) + end,
    };
    for( const QString &text : good ) ASSERT_TRUE( jobEndProblems( text ).isEmpty() );
    const QString bad[] = {
        QStringLiteral( "void f() { if( bad ) return;" ) + end,
        QStringLiteral( "void f() { if( bad ) { show(); return; }" ) + end,
        QStringLiteral( "void f() { if( bad ) { /* emit exportReady(); */ return; }" ) + end,
        QStringLiteral( "void f() { if( bad ) { // emit exportReady();\n return; }" ) + end,
        QStringLiteral( "void f() { if( bad ) { show( \"; emit exportReady();\" ); return; }" ) + end,
        QStringLiteral( "void f() { if( bad ) { if( worse ) emit exportReady(); return; }" ) + end,
        QStringLiteral( "void f() { if( bad ) { if( worse ) { emit exportReady(); } return; }" ) + end,
        QStringLiteral( "void f() { if( bad ) {\n#ifdef X\n emit exportReady();\n#endif\n return; }" ) + end,
        QStringLiteral( "void f() { if( bad ) { emit exportReady(); show(); return; }" ) + end,
        QStringLiteral( "void f() { if( bad ) { emit exportReady(); }" ) + end,
        QStringLiteral( "void f() { if( bad ) return leave();" ) + end,
        QStringLiteral( "void f() { if( bad ) throw 1;" ) + end,
        QStringLiteral( "void f() { work();" ),
        QStringLiteral( "void f() { work(); if( good ) emit exportReady();" ),
        QStringLiteral( "void f() { const auto g = [this]() { emit exportReady(); }; if( bad ) { g(); return; }" ) + end,
        QStringLiteral( "void f() { if( bad ) { endFailedJob(); return; }" ) + end,
        QStringLiteral( "void f() { const auto endFailedJob = [&]() { m_dontDraw = false; }; if( bad ) { endFailedJob(); return; }" ) + end,
        QStringLiteral( "void f() { const auto endFailedJob = [&]() { a(); if( x ) emit exportReady(); }; if( bad ) { endFailedJob(); return; }" ) + end,
        helper + QStringLiteral( " if( bad ) { endFailedJob(); }" ) + end,
    };
    for( const QString &text : bad )
    {
        if( jobEndProblems( text ).isEmpty() ) std::printf( "[batch-job-end] not reported: %s\n", qPrintable( text ) );
        ASSERT_FALSE( jobEndProblems( text ).isEmpty() );
    }
}

// A failed job also turns drawing on again and leaves no file of its own, and an MLV export that cannot open its file says so.
TEST(ExportClipHoldWiring, AFailedBatchJobCleansUpAsAFinishedOneDoes)
{
    const QString source = readSource( "platform/qt/MainWindow.cpp" );
    const QString pipe = codeOnly( functionBody( source, "void MainWindow::startExportPipe(" ) );
    // r20 (sol key, point 1): only files this job made. Each flag starts false and is set in one place: from the writer's file, and
    // once the stabilisation pass runs.
    ASSERT_TRUE( pipe.contains( QStringLiteral(
        "const auto endFailedJob = [&]() { if( wavFileIsThisJobs ) QFile::remove( wavFileName ); "
        "if( stabPassStarted ) QFile::remove( QString( vidstabFile ).remove( QLatin1Char( \"\" ) ) ); if( !ui->" ) ) );
    ASSERT_TRUE( pipe.contains( QStringLiteral( "bool wavFileIsThisJobs = false; bool stabPassStarted = false;" ) ) );
    ASSERT_TRUE( pipe.contains( QStringLiteral( "wavFileIsThisJobs = export_clip_hold::createsFile( wavFileName, [&]() {" ) ) );
    const int stabStart = pipe.indexOf( QStringLiteral( "if( !stabPipeline.start( stabStages ) )" ) );
    ASSERT_TRUE( stabStart > 0 );
    ASSERT_TRUE( pipe.indexOf( QStringLiteral( "} else { stabPassStarted = true;" ), stabStart ) > stabStart );
    ASSERT_EQ( 2, static_cast<int>( pipe.count( QStringLiteral( "wavFileIsThisJobs = " ) ) ) );
    ASSERT_EQ( 2, static_cast<int>( pipe.count( QStringLiteral( "stabPassStarted = " ) ) ) );
    ASSERT_TRUE( pipe.contains( QStringLiteral(
        "{ setMlvDontAlwaysUseAmaze( m_pMlvObject ); } m_exportJobFailed = true; m_dontDraw = false; emit exportReady(); };" ) ) );
    ASSERT_EQ( 4, static_cast<int>( pipe.count( QStringLiteral( "); endFailedJob(); return; }" ) ) ) );
    const QString mlv = codeOnly( functionBody( source, "void MainWindow::startExportMlv(" ) );
    const int unopened = mlv.indexOf( QStringLiteral( "if (!mlvOut) { if( QMessageBox::critical( this," ) );
    ASSERT_TRUE( unopened > 0 );
    ASSERT_TRUE( mlv.indexOf( QStringLiteral(
        "exportAbort(); m_exportJobFailed = true; m_dontDraw = false; emit exportReady(); return; }" ), unopened ) > unopened );
    // r20 (sol key, point 4): every abort goes through exportAbort, which hands the receipts over, and the batch's next step
    // destroys them before it looks at the queue. The other clear() is the constructor's, of a queue that is still empty.
    const QString abort = codeOnly( functionBody( source, "void MainWindow::exportAbort( void )" ) );
    ASSERT_TRUE( abort.contains( QStringLiteral(
        "m_exportAbandonedJobs.take( m_exportQueue ); if( !m_exportInProgress ) m_exportAbandonedJobs.destroy();" ) ) );
    ASSERT_EQ( 1, static_cast<int>( source.count( QStringLiteral( "m_exportQueue.clear();" ) ) ) );
    const QString handler = codeOnly( functionBody( source, "void MainWindow::exportHandler( void )" ) );
    const int held = handler.indexOf( QStringLiteral( "m_lookAssistPump.hold( [this]() { exportHandler(); } ); return; }" ) );
    const int destroyed = handler.indexOf( QStringLiteral( "m_exportAbandonedJobs.destroy();" ) );
    ASSERT_TRUE( held > 0 && destroyed > held );
    ASSERT_TRUE( handler.indexOf( QStringLiteral( "m_exportQueue.takeFirst();" ) ) > destroyed );
    const QString mac = codeOnly( functionBody( source, "void MainWindow::startExportAVFoundation(" ) );
    ASSERT_EQ( 2, static_cast<int>( mac.count( QStringLiteral(
        "{ setMlvDontAlwaysUseAmaze( m_pMlvObject ); } m_exportJobFailed = true; m_dontDraw = false; emit exportReady(); return; }" ) ) ) );
}

// r21 (sol key, point 5): the early ends that this PR added record that their job failed, no other place does, a new batch starts
// without the record, and the batch end asks batchEnding about the script and the notice. r26: a batch with a failed render
// (RENDER-DEBAYER-FAILURE-BLACK-FRAME-1) runs no script and has a notice of its own; with a failed job too, the notice says both.
TEST(ExportClipHoldWiring, ABatchEndKnowsThatAJobFailed)
{
    const QString source = readSource( "platform/qt/MainWindow.cpp" );
    ASSERT_EQ( 4, static_cast<int>( source.count( QStringLiteral( "m_exportJobFailed = true;" ) ) ) );
    ASSERT_EQ( 7, static_cast<int>( source.count( QStringLiteral( "m_exportJobFailed" ) ) ) );
    const QString handler = codeOnly( functionBody( source, "void MainWindow::exportHandler( void )" ) );
    ASSERT_TRUE( handler.contains( QStringLiteral( "m_exportAbortPressed = false; m_exportRenderFailed = false; "
        "m_pScripting->resetNextScriptInputTiff(); m_exportJobFailed = false; jobNumber = 0;" ) ) );
    ASSERT_TRUE( handler.contains( QStringLiteral(
        "m_exportInProgress = false; "
        "const export_clip_hold::BatchEnding ending = export_clip_hold::batchEnding( m_exportAbortPressed, m_exportJobFailed ); "
        "if( m_exportRenderFailed && !m_exportAbortPressed ) { QString notice = tr( \"\" ); "
        "if( m_exportJobFailed ) notice += QLatin1Char( \"\" ) + tr( ending.notice ); "
        "if( ui->actionNotificationExportFinished->isChecked() ) QMessageBox::warning( this, tr( \"\" ), notice ); } "
        "else { if( ending.runPostExportScript ) m_pScripting->executePostExportScript(); "
        "if( ui->actionNotificationExportFinished->isChecked() ) "
        "QMessageBox::information( this, tr( \"\" ), tr( ending.notice ) ); }" ) ) );
    ASSERT_EQ( 1, static_cast<int>( source.count( QStringLiteral( "executePostExportScript" ) ) ) );
    ASSERT_EQ( 0, static_cast<int>( source.count( QStringLiteral( "\"Export is ready.\"" ) ) ) );
}
