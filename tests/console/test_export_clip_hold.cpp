// ASYNC-SINGLEFRAME-1141-1: a single-frame export decodes the open clip on a worker while its dialog pumps the GUI thread.
// These tests run the code MainWindow uses (platform/qt/ExportClipHold.h) with the real pump, barrier and export runner.
// MainWindow cannot be built headless, so the ExportClipHoldWiring tests only read source text. The cases that need a real
// sampler generation are in tests/pipeline/test_export_clip_hold_sampler.cpp.
#include "../common/minitest.h"
#include "../common/repo_paths.h"

#include "../../platform/qt/ExportClipHold.h"
#include "../../platform/qt/SingleFrameExportRunner.h"

#include <QCoreApplication>
#include <QElapsedTimer>
#include <QFile>
#include <QMetaObject>
#include <QObject>
#include <QSemaphore>
#include <QString>
#include <QTextStream>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <functional>
#include <memory>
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

bool pumpEventsUntil( const std::function<bool()> &done, int timeoutMs )
{
    QElapsedTimer clock;
    clock.start();
    while( !done() && clock.elapsed() < timeoutMs ) QCoreApplication::processEvents( QEventLoop::WaitForMoreEvents, 10 );
    return done();
}

struct FakeReceipt
{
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

// Case 4: a clip change does what MainWindow does before it frees the clip: beginMutation, then wait for the borrowers.
TEST(ExportClipHold, TheClipCannotBeFreedWhileTheExportJobReadsIt)
{
    ClipLifecycleBarrier barrier;
    SingleFrameExportRunner runner;
    QSemaphore reading;
    QSemaphore finish;
    ASSERT_TRUE( runner.start( export_clip_hold::withClipBorrow<SingleFrameExportResult>(
        barrier, barrier.generation(), [&]() -> SingleFrameExportResult
    {
        reading.release();
        finish.acquire();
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
    SingleFrameExportRunner runner;
    QSemaphore reading;
    QSemaphore finish;
    bool reportedOk = true;
    QObject::connect( &runner, &SingleFrameExportRunner::finished, &runner,
                      [&]( const SingleFrameExportResult &result ) { reportedOk = result.ok; } );
    ASSERT_TRUE( runner.start( export_clip_hold::withClipBorrow<SingleFrameExportResult>(
        barrier, barrier.generation(), [&]() -> SingleFrameExportResult
    {
        reading.release();
        finish.acquire();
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
    bool waiting = true;
    const FakeReceipt *pending = &receipt;
    int playStarts = 0;
    int startsDuringExport = 0;
    const std::function<void()> startPlay = [&]()
    {
        ++playStarts;
        if( exportInProgress ) ++startsDuringExport;
    };
    const auto resume = [&]( const FakeReceipt *forReceipt )
    {
        export_clip_hold::resumeAutoPlayNext( pump, exportInProgress, waiting, pending, forReceipt, startPlay );
    };
    export_clip_hold::DialogHold hold( pump, exportInProgress );
    resume( &receipt );
    resume( &receipt );   // the inline landing and the safety timeout can both ask
    resume( &otherReceipt );
    ASSERT_EQ( 0, playStarts );
    ASSERT_TRUE( waiting );
    export_clip_hold::runHeld( hold.release() );
    ASSERT_EQ( 1, playStarts );
    ASSERT_EQ( 0, startsDuringExport );
    ASSERT_FALSE( waiting );
    ASSERT_TRUE( pending == nullptr );
    resume( &receipt );
    ASSERT_EQ( 1, playStarts );
}

// Case 7: a batch export sets only m_exportInProgress. What meets it waits in the pump and exportHandler hands it back.
TEST(ExportClipHold, WorkThatMeetsABatchExportRunsOnceAfterTheBatch)
{
    AnalysisPump pump;
    bool exportInProgress = true;
    const FakeReceipt receipt;
    bool waiting = true;
    const FakeReceipt *pending = &receipt;
    int playStarts = 0;
    int nextClips = 0;
    export_clip_hold::resumeAutoPlayNext( pump, exportInProgress, waiting, pending, &receipt,
                                          std::function<void()>( [&playStarts]() { ++playStarts; } ) );
    export_clip_hold::runOrHoldForExport( pump, exportInProgress, [&nextClips]() { ++nextClips; } );
    ASSERT_EQ( 0, playStarts );
    ASSERT_EQ( 0, nextClips );
    exportInProgress = false;
    export_clip_hold::runHeld( pump.releaseExternalHold() );
    ASSERT_EQ( 1, playStarts );
    ASSERT_EQ( 1, nextClips );
    ASSERT_TRUE( pump.releaseExternalHold().isEmpty() );
}

namespace
{

struct ExportInterval
{
    int openMs;
    int closeMs;
};

struct BaselineRun
{
    int resetsDuringExport = 0;
    int resets = 0;
    int applied = 0;
    int abandonedAtMs = -1;
};

// Look Assist's baseline wait on a fake clock. The first frame never settles, so the grade needs the frame that the retry
// asks for. That frame takes renderMs. An export draws nothing: a frame not yet drawn when it opens starts again after it.
BaselineRun runBaselineWait( const std::vector<ExportInterval> &exports, int renderMs )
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
    int frameDueMs = -1;

    export_clip_hold::armBaselineRetry(
        pump,
        [&]( int ms, std::function<void()> work ) { timers.push_back( Timer{ nowMs + ms, std::move( work ) } ); },
        [&]() -> bool
        {
            ++run.resets;
            if( exportInProgress ) ++run.resetsDuringExport;
            framePending = true;
            frameDueMs = exportInProgress ? -1 : nowMs + renderMs;
            return true;
        },
        [&]() { if( !run.applied ) run.abandonedAtMs = nowMs; } );

    std::unique_ptr<export_clip_hold::DialogHold> dialog;
    size_t nextExport = 0;
    for( int step = 0; step < 1000; ++step )
    {
        // the earliest of: the dialog opening or closing, a due timer, a drawn frame
        int atMs = -1;
        int kind = 0;
        size_t timerIndex = 0;
        const auto consider = [&]( int dueMs, int what )
        {
            if( dueMs < 0 || ( atMs >= 0 && dueMs >= atMs ) ) return false;
            atMs = dueMs;
            kind = what;
            return true;
        };
        if( dialog ) consider( exports[nextExport].closeMs, 1 );
        else if( nextExport < exports.size() ) consider( exports[nextExport].openMs, 2 );
        if( framePending && !dialog ) consider( frameDueMs, 3 );
        for( size_t i = 0; i < timers.size(); ++i )
            if( consider( timers[i].dueMs, 4 ) ) timerIndex = i;
        if( atMs < 0 ) break;
        nowMs = std::max( nowMs, atMs );
        if( kind == 1 )
        {
            const auto held = dialog->release();
            dialog.reset();
            ++nextExport;
            if( framePending ) frameDueMs = nowMs + renderMs;
            export_clip_hold::runHeld( held );
        }
        else if( kind == 2 )
        {
            dialog = std::make_unique<export_clip_hold::DialogHold>( pump, exportInProgress );
            frameDueMs = -1;
        }
        else if( kind == 3 )
        {
            framePending = false;
            if( run.abandonedAtMs < 0 ) ++run.applied;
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

} // namespace

// Case 6, sol blocker, and the timing sweep over both 3 s timeouts: whenever an export opens and closes, the retry never
// resets the frame cache during it, and a frame that takes less than the wait is always in time for the waiting grade.
TEST(ExportClipHold, BaselineRetrySweepNoExportTimingDropsTheGrade)
{
    const int wait = export_clip_hold::kBaselineRetryMs;
    int points = 0;
    int resetsDuringExport = 0;
    int gradesLost = 0;
    int badGiveUps = 0;
    const auto check = [&]( const std::vector<ExportInterval> &exports )
    {
        const int lastCloseMs = exports.empty() ? 0 : exports.back().closeMs;
        for( const int renderMs : { 5, wait / 2, wait - 5 } )
        {
            const BaselineRun run = runBaselineWait( exports, renderMs );
            ++points;
            resetsDuringExport += run.resetsDuringExport;
            if( run.applied != 1 || run.abandonedAtMs >= 0 )
            {
                if( ++gradesLost <= 5 )
                    std::fprintf( stderr, "[baseline-sweep] grade lost: first export %d..%d ms, last close %d ms, render %d ms\n",
                                  exports.empty() ? -1 : exports.front().openMs, exports.empty() ? -1 : exports.front().closeMs,
                                  lastCloseMs, renderMs );
            }
        }
        // The other side of the bound: a frame that never comes is given up once, and not long after the last export.
        const BaselineRun never = runBaselineWait( exports, 1000000 );
        ++points;
        resetsDuringExport += never.resetsDuringExport;
        const bool givenUp = never.applied == 0 && never.resets == 1 && never.abandonedAtMs >= 2 * wait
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
    std::fprintf( stderr, "[baseline-sweep] points=%d resets_during_export=%d grades_lost=%d bad_give_ups=%d\n",
                  points, resetsDuringExport, gradesLost, badGiveUps );
    ASSERT_EQ( 0, resetsDuringExport );
    ASSERT_EQ( 0, gradesLost );
    ASSERT_EQ( 0, badGiveUps );
}

// Controls for the sweep: without an export the two waits are the 3 s they always were, on both sides of the bound.
TEST(ExportClipHold, WithoutAnExportTheBaselineWaitIsUnchanged)
{
    const int wait = export_clip_hold::kBaselineRetryMs;
    ASSERT_EQ( 3000, wait );
    ASSERT_EQ( 1, runBaselineWait( {}, wait - 1 ).applied );
    const BaselineRun late = runBaselineWait( {}, wait + 1 );
    ASSERT_EQ( 0, late.applied );
    ASSERT_EQ( 2 * wait, late.abandonedAtMs );
}

// ---- From here on the tests read source text only: they show that MainWindow and the dialog use the code tested above. ----

TEST(ExportClipHoldWiring, TheExportHoldsBeforeTheDialogAndReleasesAfterTheWorker)
{
    const QString body = functionBody( readSource( "platform/qt/MainWindow.cpp" ),
                                       "void MainWindow::on_actionExportCurrentFrame_triggered(" );
    ASSERT_TRUE( !body.isEmpty() );
    int last = -1;
    for( const char *step : { "ui->actionPlay->setChecked( false );", "settleClipAfterPlayStop();", "m_clipLifecycleBarrier,",
                              "export_clip_hold::DialogHold clipHold(", "exportDialog->exec();", "delete exportDialog;",
                              "clipHold.release();", "export_clip_hold::runHeld( held );" } )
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
        { "void MainWindow::setSliders(ReceiptSettings *receipt, bool paste)", "export_clip_hold::armBaselineRetry(", 1 },
        { "void MainWindow::on_checkBoxLookAssistEnable_clicked(",
          "export_clip_hold::runOrHoldForExport( m_lookAssistPump, m_exportInProgress, applyAfterBaselineFrame );", 1 },
        { "void MainWindow::on_checkBoxLookAssistEnable_clicked(", "export_clip_hold::armBaselineRetry(", 1 },
        { "void MainWindow::executePendingLookAssistResume(", "if( m_lookAssistPump.clipIsHeld() )", 1 },
        { "void MainWindow::startDynamicLookAssistSamplingForReceipt(",
          "export_clip_hold::heldSamplerLanding( m_lookAssistPump, m_dynamicLookAssistSampler,", 1 },
        { "void MainWindow::maybeResumeAutoPlayNextAfterLookAssist(", "export_clip_hold::resumeAutoPlayNext(", 1 },
        { "void MainWindow::scheduleAutoPlayNextClip(",
          "export_clip_hold::runOrHoldForExport( m_lookAssistPump, m_exportInProgress, playNextClip );", 1 },
        { "void MainWindow::requestFrameRefresh(", "if( m_lookAssistPump.arrivedWhileClipIsHeld() )", 1 },
        { "void MainWindow::closeEvent(", "if( m_lookAssistPump.clipIsHeld() )", 1 },
        { "void MainWindow::postPlaybackReconWarm(", "if( m_exportInProgress ) return;", 1 },
        { "void MainWindow::scheduleClipReopenRetry(", "const bool clipHeld = m_exportInProgress", 1 },
    };
    for( const Site &site : sites )
    {
        const QString body = functionBody( source, site.signature );
        std::printf( "[export-hold-wiring] %s\n", site.signature );
        ASSERT_TRUE( !body.isEmpty() );
        ASSERT_EQ( site.count, static_cast<int>( body.count( QString::fromLatin1( site.guard ) ) ) );
    }
    // The automation autoplay start and stop wait too. No other code drives the pump's external hold.
    ASSERT_TRUE( source.contains( QStringLiteral( "if( m_lookAssistPump.clipIsHeld() )\n                    {\n"
                                                  "                        QTimer::singleShot( 50, this, [startAutoplay]()" ) ) );
    ASSERT_EQ( 0, static_cast<int>( source.count( QStringLiteral( "setExternalHold(" ) ) ) );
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
