// LOOK-ASSIST-CLIP-OPEN-GUI-BLOCK-1: the helper that runs Look Assist's heavy calls on a worker while the GUI thread
// pumps. MainWindow cannot be built headless, so the helper is tested directly and the sites a pump turn could reach are
// pinned in MainWindow.cpp. The pixels are tested by tests/pipeline/test_look_assist_analysis_thread_identity.cpp.
#include "../common/minitest.h"
#include "../common/repo_paths.h"

#include "../../platform/qt/LookAssistAnalysisPump.h"
#include "../../platform/qt/ReceiptParityPaths.h"
#include "../../src/mlv/mlv_chunk_names.h"

#include <QTemporaryDir>

#include <QCoreApplication>
#include <QDir>
#include <QEvent>
#include <QFile>
#include <QString>
#include <QTextStream>
#include <QThread>
#include <QTimer>

#include <QByteArray>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

#ifdef Q_OS_WIN
#include <windows.h>
#endif

using look_assist_pump::AnalysisPump;
using look_assist_pump::AnalysisWorker;

namespace
{

QString mainWindowSource()
{
    const QString path = repo_file_path( QStringLiteral( "platform/qt/MainWindow.cpp" ) );
    QFile file( path );
    if( path.isEmpty() || !file.open( QIODevice::ReadOnly | QIODevice::Text ) ) return QString();
    QTextStream in( &file );
    return in.readAll();
}

// The function whose definition starts at the signature, to its closing brace at column 0.
QString functionBody( const QString &source, const QString &signature )
{
    const int at = source.indexOf( signature );
    if( at < 0 ) return QString();
    const int end = source.indexOf( QStringLiteral( "\n}\n" ), at );
    return end > at ? source.mid( at, end - at ) : QString();
}

void sleepMs( int ms )
{
    std::this_thread::sleep_for( std::chrono::milliseconds( ms ) );
}

} // namespace

TEST(LookAssistAnalysisPump, WithNoSessionACallRunsOnTheCallerAndNothingPumps)
{
    AnalysisPump pump;
    std::thread::id ranOn;
    pump.call( [&]() { ranOn = std::this_thread::get_id(); } );
    ASSERT_TRUE( ranOn == std::this_thread::get_id() );
    ASSERT_TRUE( !pump.sessionOpen() );
    ASSERT_TRUE( pump.pumpTicks() == 0ULL );
}

TEST(LookAssistAnalysisPump, EveryCallOfASessionRunsOnOneOtherThreadInOrder)
{
    AnalysisWorker worker;
    AnalysisPump pump;
    pump.beginSession( &worker );
    std::vector<std::thread::id> threads;
    std::vector<int> order;
    for( int i = 0; i < 5; ++i )
    {
        pump.call( [&, i]()
        {
            threads.push_back( std::this_thread::get_id() );
            order.push_back( i );
        } );
        // The GUI side runs between the calls, and the worker is idle: the call has returned.
        ASSERT_EQ( i + 1, static_cast<int>( order.size() ) );
    }
    ASSERT_TRUE( pump.endSession().isEmpty() );
    ASSERT_EQ( 5, static_cast<int>( threads.size() ) );
    for( int i = 0; i < 5; ++i )
    {
        ASSERT_TRUE( threads[i] != std::this_thread::get_id() );
        ASSERT_TRUE( threads[i] == threads[0] );
        ASSERT_EQ( i, order[i] );
    }
}

TEST(LookAssistAnalysisPump, TheWorkerSurvivesASessionSoItsThreadIsReused)
{
    AnalysisWorker worker;
    std::thread::id first;
    std::thread::id second;
    for( std::thread::id *ranOn : { &first, &second } )
    {
        AnalysisPump pump;
        pump.beginSession( &worker );
        pump.call( [ranOn]() { *ranOn = std::this_thread::get_id(); } );
        pump.endSession();
    }
    ASSERT_TRUE( first == second );
}

TEST(LookAssistAnalysisPump, TimersFireDuringAHeavyCallAndTheBlockIsFarBelowIt)
{
    AnalysisWorker worker;
    AnalysisPump pump;
    pump.beginSession( &worker );
    int timerTicks = 0;
    bool sawPumping = false;
    QTimer timer;
    QObject::connect( &timer, &QTimer::timeout, [&]()
    {
        ++timerTicks;
        sawPumping = sawPumping || pump.holdsPresentation();
    } );
    timer.start( 10 );
    constexpr int kHeavyMs = 1000;
    pump.call( []() { sleepMs( kHeavyMs ); } );
    timer.stop();
    pump.endSession();
    ASSERT_TRUE( timerTicks >= 5 );
    ASSERT_TRUE( sawPumping );
    ASSERT_TRUE( pump.pumpTicks() >= 5ULL );
    // A GUI thread that waited on the call would show the whole call here.
    ASSERT_TRUE( pump.guiBlockMaxMs() < 0.8 * kHeavyMs );
}

TEST(LookAssistAnalysisPump, ASlotThatRunsLongInATurnIsWhatTheBlockMeasureReports)
{
    AnalysisWorker worker;
    AnalysisPump pump;
    pump.beginSession( &worker );
    QTimer::singleShot( 0, []() { sleepMs( 150 ); } );
    pump.call( []() { sleepMs( 300 ); } );
    pump.endSession();
    ASSERT_TRUE( pump.guiBlockMaxMs() >= 140.0 );
}

TEST(LookAssistAnalysisPump, WorkHeldInATurnComesBackAtLandingInOrder)
{
    AnalysisWorker worker;
    AnalysisPump pump;
    pump.beginSession( &worker );
    std::vector<int> ran;
    QTimer::singleShot( 0, [&]()
    {
        pump.hold( [&]() { ran.push_back( 1 ); } );
        pump.hold( [&]() { ran.push_back( 2 ); } );
    } );
    pump.call( []() { sleepMs( 100 ); } );
    ASSERT_TRUE( ran.empty() );   // held, not run
    ASSERT_TRUE( pump.sessionOpen() );
    const auto held = pump.endSession();
    ASSERT_TRUE( !pump.sessionOpen() );
    ASSERT_EQ( 2, static_cast<int>( held.size() ) );
    for( const auto &work : held ) work();
    ASSERT_EQ( 1, ran[0] );
    ASSERT_EQ( 2, ran[1] );
    ASSERT_TRUE( pump.endSession().isEmpty() );
}

// Adversary A1 on 4f4b1a45: an async result dispatched before a toggle was delivered in an early worker call of the next
// analysis and overwrote the receipt and sliders under the worker. It must wait for the landing, and the generation that
// analysis takes then drops it. The queued call is real; the result itself is MainWindow's and is pinned below.
TEST(LookAssistAnalysisPump, AQueuedResultFromBeforeASessionWaitsForTheLandingAndThenSeesItsGeneration)
{
    QObject context;
    AnalysisWorker worker;
    AnalysisPump pump;
    int generation = 7;
    const int dispatchGeneration = generation;
    bool inCall = false;
    int overwroteDuringCall = 0;
    int overwrote = 0;
    int dropped = 0;
    const std::function<void()> land = [&]()
    {
        if( generation != dispatchGeneration )
        {
            ++dropped;
            return;
        }
        ++overwrote;
        if( inCall ) ++overwroteDuringCall;
    };

    pump.beginSession( &worker );
    QMetaObject::invokeMethod( &context, [&pump, land]() { pump.runOrHold( land ); }, Qt::QueuedConnection );
    inCall = true;
    pump.call( []() { sleepMs( 100 ); } );
    inCall = false;
    ASSERT_TRUE( pump.pumpTicks() >= 1ULL );
    ASSERT_EQ( 0, overwroteDuringCall );
    ASSERT_EQ( 0, overwrote );
    ASSERT_EQ( 0, dropped );

    ++generation;   // the dispatch of the analysis that was running
    const auto held = pump.endSession();
    ASSERT_EQ( 1, static_cast<int>( held.size() ) );
    for( const auto &work : held ) work();
    ASSERT_EQ( 0, overwrote );
    ASSERT_EQ( 1, dropped );
}

// Control for the test above: with no session open the result lands as it always did.
TEST(LookAssistAnalysisPump, WithNoSessionAQueuedResultLandsAtOnce)
{
    AnalysisPump pump;
    int ran = 0;
    pump.runOrHold( [&ran]() { ++ran; } );
    ASSERT_EQ( 1, ran );
    ASSERT_TRUE( pump.endSession().isEmpty() );
}

// Held work comes back on a later turn, and another analysis may have opened by then. A result must not slip into it.
TEST(LookAssistAnalysisPump, AHeldResultThatComesBackDuringAnotherSessionIsHeldAgain)
{
    AnalysisWorker worker;
    AnalysisPump pump;
    int ran = 0;
    pump.beginSession( &worker );
    pump.runOrHold( [&ran]() { ++ran; } );
    auto held = pump.endSession();
    ASSERT_EQ( 1, static_cast<int>( held.size() ) );

    pump.beginSession( &worker );
    for( const auto &work : held ) work();
    ASSERT_EQ( 0, ran );
    held = pump.endSession();
    ASSERT_EQ( 1, static_cast<int>( held.size() ) );
    for( const auto &work : held ) work();
    ASSERT_EQ( 1, ran );
}

TEST(LookAssistAnalysisPump, TheRenderDrainPresentsAndIsBounded)
{
    AnalysisWorker worker;
    AnalysisPump pump;
    pump.beginSession( &worker );

    // Already idle: nothing pumps and nothing waits.
    int waited = -1;
    ASSERT_TRUE( pump.drainUntil( []() { return true; }, 2000, &waited ) );
    ASSERT_TRUE( pump.pumpTicks() == 0ULL );

    // A frame that finishes during the drain still presents: drawFrameReady is not held.
    bool presentationHeld = true;
    bool idle = false;
    QTimer::singleShot( 20, [&]()
    {
        presentationHeld = pump.holdsPresentation();
        idle = true;
    } );
    ASSERT_TRUE( pump.drainUntil( [&]() { return idle; }, 2000, &waited ) );
    ASSERT_TRUE( !presentationHeld );
    ASSERT_TRUE( pump.drainingRender() == false );

    // A render that never ends: the bound passes and the analysis goes on.
    ASSERT_TRUE( !pump.drainUntil( []() { return false; }, 50, &waited ) );
    ASSERT_TRUE( waited >= 50 );
    pump.endSession();
}

namespace
{

class EventCounter : public QObject
{
public:
    int inputEvents = 0;

protected:
    bool event( QEvent *e ) override
    {
        if( look_assist_pump::isUserInputEvent( e->type() ) ) ++inputEvents;
        return QObject::event( e );
    }
};

} // namespace

// Adversary A1: a slot in a pump turn ran an unrestricted loop (Updater::getReleaseList), a click reached Next Clip, and
// the clip replacement waited forever on the barrier the suspended analysis holds.
TEST(LookAssistAnalysisPump, AnUnrestrictedLoopInATurnCannotDeliverInputUntilLanding)
{
    EventCounter target;

    // Control: with no session the same loop delivers the event, so what the session does below is the session's doing.
    QCoreApplication::postEvent( &target, new QEvent( QEvent::MouseButtonPress ) );
    QCoreApplication::processEvents();
    ASSERT_EQ( 1, target.inputEvents );
    target.inputEvents = 0;

    AnalysisWorker worker;
    AnalysisPump pump;
    pump.beginSession( &worker );
    int deliveredInsideTheLoop = -1;
    QTimer::singleShot( 0, [&]()
    {
        QCoreApplication::postEvent( &target, new QEvent( QEvent::MouseButtonPress ) );
        QCoreApplication::postEvent( &target, new QEvent( QEvent::KeyPress ) );
        QCoreApplication::processEvents();   // what the update check does
        deliveredInsideTheLoop = target.inputEvents;
    } );
    pump.call( []() { sleepMs( 100 ); } );
    const auto held = pump.endSession();
    ASSERT_EQ( 0, deliveredInsideTheLoop );
    ASSERT_EQ( 0, target.inputEvents );
    ASSERT_EQ( 2, static_cast<int>( held.size() ) );

    // Landing: the click takes effect, and later input is untouched.
    for( const auto &work : held ) work();
    QCoreApplication::processEvents();
    ASSERT_EQ( 2, target.inputEvents );
    QCoreApplication::postEvent( &target, new QEvent( QEvent::MouseButtonPress ) );
    QCoreApplication::processEvents();
    ASSERT_EQ( 3, target.inputEvents );
}

// Adversary A1 on 9a8868b2: a press just before the analysis armed a spin box's auto-repeat timer, the release waited behind
// the pump, and the timer kept stepping the clip's settings under the worker. A widget's timer waits; a focus change, which
// commits typed text, waits. QTimer and single-shot timers are not widgets, or the pump itself could not turn.
TEST(LookAssistAnalysisPump, AWidgetTimerAndAFocusChangeWaitAndOtherTimersRun)
{
    using look_assist_pump::heldDuringSession;
    ASSERT_TRUE( heldDuringSession( QEvent::Timer, true ) );
    ASSERT_TRUE( !heldDuringSession( QEvent::Timer, false ) );
    ASSERT_TRUE( heldDuringSession( QEvent::FocusOut, true ) );
    ASSERT_TRUE( heldDuringSession( QEvent::FocusIn, true ) );
    ASSERT_TRUE( heldDuringSession( QEvent::MouseButtonRelease, true ) );
    ASSERT_TRUE( heldDuringSession( QEvent::KeyPress, false ) );
    ASSERT_TRUE( !heldDuringSession( QEvent::Paint, true ) );
    ASSERT_TRUE( !heldDuringSession( QEvent::MetaCall, true ) );
    ASSERT_TRUE( !heldDuringSession( QEvent::Close, true ) );   // MainWindow::closeEvent holds it

    // The filter asks about the real target. Console tests have no QWidget, so this is pinned.
    const QString path = repo_file_path( QStringLiteral( "platform/qt/LookAssistAnalysisPump.h" ) );
    QFile file( path );
    ASSERT_TRUE( !path.isEmpty() && file.open( QIODevice::ReadOnly | QIODevice::Text ) );
    QTextStream in( &file );
    ASSERT_TRUE( in.readAll().contains( QStringLiteral( "heldDuringSession( event->type(), watched->isWidgetType() )" ) ) );

    // A plain object's timer still runs during a session.
    AnalysisWorker worker;
    AnalysisPump pump;
    pump.beginSession( &worker );
    int fired = 0;
    QTimer timer;
    QObject::connect( &timer, &QTimer::timeout, [&fired]() { ++fired; } );
    timer.start( 5 );
    pump.call( []() { sleepMs( 100 ); } );
    timer.stop();
    pump.endSession();
    ASSERT_TRUE( fired > 0 );
}

// Adversary A1 on 27ac7f9d: an IME commit into lineEditTransferFunction and a text drop into it both changed the clip's
// processing under the worker. Neither was in the classifier. The commit waits. A drag's data lives only while its event
// is delivered, so a drag cannot wait: it is refused, and nothing is kept for the landing.
TEST(LookAssistAnalysisPump, AnImeCommitWaitsForTheLandingAndADragIsRefused)
{
    using look_assist_pump::heldDuringSession;
    for( const QEvent::Type type : { QEvent::InputMethod, QEvent::DragEnter, QEvent::DragMove, QEvent::Drop,
                                     QEvent::Gesture, QEvent::NativeGesture } )
    {
        ASSERT_TRUE( heldDuringSession( type, true ) );
    }
    ASSERT_TRUE( !look_assist_pump::isRefusedDuringSession( QEvent::InputMethod ) );
    for( const QEvent::Type type : { QEvent::DragEnter, QEvent::DragMove, QEvent::Drop } )
    {
        ASSERT_TRUE( look_assist_pump::isRefusedDuringSession( type ) );
    }

    EventCounter target;
    AnalysisWorker worker;
    AnalysisPump pump;
    pump.beginSession( &worker );
    QEvent drop( QEvent::Drop );
    drop.accept();
    ASSERT_TRUE( QCoreApplication::sendEvent( &target, &drop ) );   // the filter ate it
    ASSERT_TRUE( !drop.isAccepted() );
    QEvent dragEnter( QEvent::DragEnter );
    dragEnter.accept();
    ASSERT_TRUE( QCoreApplication::sendEvent( &target, &dragEnter ) );
    ASSERT_TRUE( !dragEnter.isAccepted() );
    QCoreApplication::postEvent( &target, new QEvent( QEvent::InputMethod ) );
    pump.call( []() { sleepMs( 50 ); } );
    const auto held = pump.endSession();
    ASSERT_EQ( 0, target.inputEvents );
    ASSERT_EQ( 1, static_cast<int>( held.size() ) );   // the commit, and no drag

    for( const auto &work : held ) work();
    QCoreApplication::processEvents();
    ASSERT_EQ( 1, target.inputEvents );
}

// Adversary A2 on ff4e96ed: the request survives the analysis. The filter does not touch it: MainWindow::event holds it.
TEST(LookAssistAnalysisPump, ADialogThatIsUpKeepsItsInputAndOtherEventsPass)
{
    EventCounter target;
    AnalysisWorker worker;
    AnalysisPump pump;
    bool dialogUp = true;
    pump.beginSession( &worker, [&dialogUp]() { return dialogUp; } );
    QCoreApplication::postEvent( &target, new QEvent( QEvent::MouseButtonPress ) );
    QCoreApplication::processEvents();
    ASSERT_EQ( 1, target.inputEvents );
    dialogUp = false;
    bool userEventDelivered = false;
    QTimer::singleShot( 0, [&userEventDelivered]() { userEventDelivered = true; } );
    QCoreApplication::processEvents();
    ASSERT_TRUE( userEventDelivered );
    ASSERT_TRUE( pump.endSession().isEmpty() );
}

#ifdef Q_OS_WIN
namespace
{

std::atomic<int> g_closeMessages{ 0 };

LRESULT CALLBACK closeCountingProc( HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam )
{
    if( message == WM_CLOSE )
    {
        g_closeMessages.fetch_add( 1 );
        return 0;
    }
    return DefWindowProcW( hwnd, message, wParam, lParam );
}

HWND createHiddenWindow()
{
    static const wchar_t kClassName[] = L"LookAssistAnalysisPumpCloseProbe";
    WNDCLASSW wc = {};
    wc.lpfnWndProc = closeCountingProc;
    wc.hInstance = GetModuleHandleW( nullptr );
    wc.lpszClassName = kClassName;
    RegisterClassW( &wc );   // a second registration fails harmlessly
    return CreateWindowExW( 0, kClassName, L"", WS_OVERLAPPED, 0, 0, 10, 10, nullptr, nullptr, wc.hInstance, nullptr );
}

} // namespace

// The close the title bar X, Alt+F4 and a posted WM_CLOSE deliver waits for the landing, which is the promise
// ExcludeUserInputEvents makes: Qt's dispatcher counts a posted WM_CLOSE as user input.
TEST(LookAssistAnalysisPump, APostedCloseIsDeferredByThePumpAndArrivesAfterLanding)
{
    HWND window = createHiddenWindow();
    ASSERT_TRUE( window != nullptr );
    g_closeMessages = 0;
    AnalysisWorker worker;
    AnalysisPump pump;
    pump.beginSession( &worker );
    ASSERT_TRUE( PostMessageW( window, WM_CLOSE, 0, 0 ) != 0 );
    pump.call( []() { sleepMs( 200 ); } );
    pump.endSession();
    ASSERT_TRUE( pump.pumpTicks() >= 5ULL );
    std::printf( "[close-probe] posted WM_CLOSE during the pump: delivered %d time(s)\n", g_closeMessages.load() );
    ASSERT_EQ( 0, g_closeMessages.load() );

    QCoreApplication::processEvents();
    std::printf( "[close-probe] posted WM_CLOSE after landing: delivered %d time(s)\n", g_closeMessages.load() );
    ASSERT_EQ( 1, g_closeMessages.load() );
    DestroyWindow( window );
}

// A SENT close is not deferred: Windows delivers it inside the pump's message peek, whatever the flag says. So the flag
// alone cannot be the guard, and MainWindow::closeEvent holds the close itself (pinned below).
TEST(LookAssistAnalysisPump, ASentCloseIsNotDeferredByThePumpSoCloseEventMustHoldIt)
{
    HWND window = createHiddenWindow();
    ASSERT_TRUE( window != nullptr );
    g_closeMessages = 0;
    AnalysisWorker worker;
    AnalysisPump pump;
    pump.beginSession( &worker );
    std::thread sender( [window]()
    {
        DWORD_PTR ignored = 0;
        SendMessageTimeoutW( window, WM_CLOSE, 0, 0, SMTO_NORMAL, 5000, &ignored );
    } );
    pump.call( []() { sleepMs( 200 ); } );
    const int deliveredDuringPump = g_closeMessages.load();
    pump.endSession();
    sender.join();
    std::printf( "[close-probe] sent WM_CLOSE during the pump: delivered %d time(s)\n", deliveredDuringPump );
    ASSERT_EQ( 1, deliveredDuringPump );
    DestroyWindow( window );
}
#endif // Q_OS_WIN

// Hazard 1: an analysis in flight reads as already applied at the three checks, with no side effect.
TEST(LookAssistAnalysisPumpWiring, AnAnalysisInFlightReadsAsAlreadyApplied)
{
    const QString source = mainWindowSource();
    ASSERT_TRUE( !source.isEmpty() );
    ASSERT_EQ( 2, static_cast<int>( source.count(
        QStringLiteral( "m_lookAssistApplied.isApplied( ACTIVE_RECEIPT ) || m_lookAssistPump.sessionOpen()" ) ) ) );
    ASSERT_TRUE( source.contains( QStringLiteral( "|| m_lookAssistPump.sessionOpen()\n" ) ) );
}

// The frame-ready callers take the pump route, and the route carries the kill switch, the status message and the drain.
TEST(LookAssistAnalysisPumpWiring, TheFrameReadyCallersPumpAndTheRouteHasItsRollback)
{
    const QString source = mainWindowSource();
    ASSERT_EQ( 2, static_cast<int>( source.count(
        QStringLiteral( "applyLookAssistFromFrameReady( ACTIVE_RECEIPT, analysisFrame );" ) ) ) );
    const QString route = functionBody( source, QStringLiteral( "void MainWindow::applyLookAssistFromFrameReady(" ) );
    ASSERT_TRUE( route.contains( QStringLiteral( "\"MLVAPP_LOOK_ASSIST_ANALYSIS_INLINE\"" ) ) );
    ASSERT_TRUE( route.contains( QStringLiteral( "tr( \"Analyzing Look Assist\" )" ) ) );
    ASSERT_TRUE( route.contains( QStringLiteral( "statusBar()->clearMessage()" ) ) );
    ASSERT_TRUE( route.contains( QStringLiteral( "kRenderDrainBoundMs = 2000" ) ) );
    ASSERT_TRUE( route.contains( QStringLiteral( "isIdle()" ) ) );
    ASSERT_TRUE( route.contains( QStringLiteral( "QApplication::activeModalWidget() != nullptr" ) ) );
    ASSERT_TRUE( route.contains( QStringLiteral( "look_assist.apply.render_wait" ) ) );
    // The worker is never deleted: process exit ends it.
    ASSERT_TRUE( route.contains( QStringLiteral( "static look_assist_pump::AnalysisWorker *const s_analysisWorker = new" ) ) );
}

// Hazards 2 and 4: a site that would render, touch the clip object or wait on the clip barrier holds itself. Each row is
// the function and the guard its first statement carries.
TEST(LookAssistAnalysisPumpWiring, EverySiteAPumpTurnCanReachHoldsItself)
{
    const QString source = mainWindowSource();
    struct Site
    {
        const char *signature;
        const char *guard;
    };
    const Site sites[] = {
        { "void MainWindow::timerFrameEvent(", "if( m_lookAssistPump.sessionOpen() ) return;" },
        { "void MainWindow::timerEvent(", "m_fileLoaded && !m_lookAssistPump.sessionOpen()" },
        { "void MainWindow::resizeEvent(", "m_lookAssistPump.sessionOpen()" },
        { "void MainWindow::updateCheck(", "m_lookAssistPump.pumping()" },
        // Adversary A2: the request comes back at landing, it is not dropped.
        { "bool MainWindow::event(", "QEvent *const heldOpen = look_assist_pump::heldCopy( event );" },
        { "void MainWindow::dropEvent(", "m_lookAssistPump.pumping()" },
        { "void MainWindow::openMlvSet(", "m_lookAssistPump.pumping()" },
        { "void MainWindow::onPlaybackPrepResultReady(", "m_lookAssistPump.holdsPresentation()" },
        { "void MainWindow::drawFrameReady(", "m_lookAssistPump.holdsPresentation()" },
        { "void MainWindow::requestFrameRefresh(", "m_lookAssistPump.pumping()" },
        { "void MainWindow::scheduleClipReopenRetry(", "m_lookAssistPump.sessionOpen()" },
        { "void MainWindow::exportHandler(", "m_lookAssistPump.pumping()" },
        { "void MainWindow::runPlaybackRoutePrewarm(", "m_lookAssistPump.pumping()" },
        { "void MainWindow::postPlaybackReconWarm(", "m_lookAssistPump.pumping()" },
        { "void MainWindow::onPlaybackReconWarmDone(", "m_lookAssistPump.pumping()" },
    };
    for( const Site &site : sites )
    {
        const QString body = functionBody( source, QString::fromLatin1( site.signature ) );
        std::printf( "[pump-wiring] %s\n", site.signature );
        ASSERT_TRUE( !body.isEmpty() );
        ASSERT_TRUE( body.contains( QString::fromLatin1( site.guard ) ) );
    }
}

// Adversary A1 on 4f4b1a45: the async result goes through runOrHold, so it never lands inside an analysis.
TEST(LookAssistAnalysisPumpWiring, TheAsyncResultIsDeliveredThroughTheHold)
{
    const QString source = mainWindowSource();
    ASSERT_TRUE( source.contains( QStringLiteral( "std::function<void()> landAsyncResult = [this, r, dispatchGeneration, receipt, restoreLookAssistSafetyBaseline]() mutable" ) ) );
    ASSERT_TRUE( source.contains( QStringLiteral( "QMetaObject::invokeMethod( this, [this, landAsyncResult]() { m_lookAssistPump.runOrHold( landAsyncResult ); }, Qt::QueuedConnection );" ) ) );
}

// Adversary A1 and A3 on 4f4b1a45: what the user did at this toggle or flavor change outdates a result dispatched before it,
// and the generation has to move before either branch, so the result that lands after it is dropped.
TEST(LookAssistAnalysisPumpWiring, ATogglePutsAPendingResultOutOfDate)
{
    const QString body = functionBody( mainWindowSource(), QStringLiteral( "void MainWindow::on_checkBoxLookAssistEnable_clicked(" ) );
    const int bump = body.indexOf( QStringLiteral( "++m_lookAssistAsyncGeneration;" ) );
    ASSERT_TRUE( bump >= 0 );
    const int fork = body.indexOf( QStringLiteral( "if( checked )" ) );
    ASSERT_TRUE( fork > bump );
}

// The census of what a pump turn can deliver: everything posted from another thread to MainWindow has been looked at. A new
// one must be classified (held, or harmless to the analysis) and this count moved with it.
TEST(LookAssistAnalysisPumpWiring, TheQueuedDeliveriesToMainWindowAreTheOnesInTheCensus)
{
    const QString source = mainWindowSource();
    // The async result. Its one other mention is in a comment.
    ASSERT_EQ( 1, static_cast<int>( source.count( QStringLiteral( "QMetaObject::invokeMethod( this," ) ) ) );
    // The async result, playbackPrepResultReady -> onPlaybackPrepResultReady, which holds itself, and
    // BatchManager::persistFailed -> the batch queue warning, which runs through runOrHold (held).
    ASSERT_EQ( 3, static_cast<int>( source.count( QStringLiteral( "Qt::QueuedConnection" ) ) ) );
    const QString batch = source.mid( source.indexOf( QStringLiteral( "&BatchManager::persistFailed" ) ), 900 );
    ASSERT_TRUE( batch.contains( QStringLiteral( "m_lookAssistPump.runOrHold(" ) ) );
    ASSERT_TRUE( batch.indexOf( QStringLiteral( "m_lookAssistPump.runOrHold(" ) ) < batch.indexOf( QStringLiteral( "QMessageBox::warning" ) ) );
}

// INAPP-BATCH-SPLIT-C-GUI-1 r5 (adversary f8b017a7 A2): MLVApp --receipt-parity with a missing or unreadable --input must end
// with exit 3, but the GUI clip open shows a modal error that nobody dismisses in an automation run. The clip is opened
// headlessly first, and a failure returns 3 before importNewMlv (and its dialogs) is reached.
TEST(ReceiptParityWiring, AClipThatCannotBeOpenedEndsWithExit3BeforeAnyDialog)
{
    const QString body = functionBody( mainWindowSource(), QStringLiteral( "int MainWindow::runReceiptParity(" ) );
    ASSERT_TRUE( !body.isEmpty() );
    const int probe = body.indexOf( QStringLiteral( "initMlvObjectWithClip(" ) );
    const int import = body.indexOf( QStringLiteral( "importNewMlv( clipPath );" ) );
    ASSERT_TRUE( probe >= 0 && import >= 0 );
    ASSERT_TRUE( probe < import );
    /* r15: the earlier-report removal (A9) has its own return 3 before the probe, so the probe's is looked for after it. */
    const int probeExit = body.indexOf( QStringLiteral( "return 3;" ), probe );
    ASSERT_TRUE( probeExit > probe && probeExit < import );
}

// INAPP-BATCH-SPLIT-C-GUI-1 r5 (adversary f8b017a7 A3): where Windows has the kill-on-close job object, Linux and macOS
// have no handle that dies with the window. The pool tells the child its parent's pid, and the batch child exits by itself
// once its parent is gone (the first thing runBatch does), so a reopened queue never meets a live worker. Linux also checks
// that PR_SET_PDEATHSIG took effect.
TEST(BatchWorkerPoolWiring, AUnixChildExitsWhenItsWindowIsGone)
{
    auto read = []( const char *relative ) {
        const QString path = repo_file_path( QString::fromLatin1( relative ) );
        QFile file( path );
        if( path.isEmpty() || !file.open( QIODevice::ReadOnly | QIODevice::Text ) ) return QString();
        return QTextStream( &file ).readAll();
    };
    const QString pool = read( "platform/qt/BatchWorkerPool.cpp" );
    ASSERT_TRUE( pool.contains( QStringLiteral( "QStringLiteral(\"MLVAPP_BATCH_PARENT_PID\")" ) ) );
    ASSERT_TRUE( pool.contains( QStringLiteral( "::prctl( PR_SET_PDEATHSIG, SIGKILL ) != 0" ) ) );
    const QString main = read( "platform/qt/main.cpp" );
    const QString batch = functionBody( main, QStringLiteral( "static int runBatch(QCoreApplication &app)" ) );
    ASSERT_TRUE( !batch.isEmpty() );
    const int watch = batch.indexOf( QStringLiteral( "exitWithBatchParent();" ) );
    ASSERT_TRUE( watch >= 0 );
    ASSERT_TRUE( watch < batch.indexOf( QStringLiteral( "parser.process(batchArgs);" ) ) );
    ASSERT_TRUE( main.contains( QStringLiteral( "\"MLVAPP_BATCH_PARENT_PID\"" ) ) );
    ASSERT_TRUE( main.contains( QStringLiteral( "::getppid()" ) ) );
}

// INAPP-BATCH-SPLIT-C-GUI-1 r6 (adversary b5b3d699 A1): nobody answers a dialog in --receipt-parity. Every dialog on its path
// (open the clip, apply the receipt) is asked through reportUnattended first, and a receipt problem ends the run with exit 5.
TEST(ReceiptParityWiring, NoDialogOpensOnTheUnattendedReceiptPath)
{
    const QString source = mainWindowSource();
    const char *sites[] = { "bool MainWindow::importNewMlv(QString fileName)", "int MainWindow::openMlvForPreview(QString fileName)",
                            "int MainWindow::openMlv( QString fileName )", "void MainWindow::deleteFileFromSession( void )",
                            "void MainWindow::on_lineEditDarkFrameFile_textChanged(", "void MainWindow::on_lineEditLutName_textChanged(",
                            "void MainWindow::focusPixelCheckAndInstallation()" };
    for( const char *site : sites )
    {
        const QString body = functionBody( source, QString::fromLatin1( site ) );
        ASSERT_TRUE( !body.isEmpty() );
        const int dialogs = static_cast<int>( body.count( QStringLiteral( "QMessageBox::critical(" ) ) + body.count( QStringLiteral( "QMessageBox::warning(" ) )
                                            + body.count( QStringLiteral( "QMessageBox::information(" ) ) );
        const bool firstLine = body.indexOf( QStringLiteral( "reportUnattended(" ) ) >= 0
            && ( body.indexOf( QStringLiteral( "QMessageBox msg;" ) ) < 0
              || body.indexOf( QStringLiteral( "reportUnattended(" ) ) < body.indexOf( QStringLiteral( "QMessageBox msg;" ) ) );
        ASSERT_TRUE( firstLine );
        if( body.contains( QStringLiteral( "QMessageBox msg;" ) ) ) continue; // the early return covers the whole dialog
        ASSERT_EQ( dialogs, static_cast<int>( body.count( QStringLiteral( "if( !reportUnattended(" ) ) ) );
    }
    const QString parity = functionBody( source, QStringLiteral( "int MainWindow::runReceiptParity(" ) );
    const int scope = parity.indexOf( QStringLiteral( "UnattendedScope " ) );
    ASSERT_TRUE( scope >= 0 && scope < parity.indexOf( QStringLiteral( "importNewMlv( clipPath );" ) ) );
    const int refused = parity.indexOf( QStringLiteral( "return 5;" ), parity.indexOf( QStringLiteral( "setSliders( ACTIVE_RECEIPT, false );" ) ) );
    ASSERT_TRUE( refused > 0 );
    ASSERT_TRUE( refused < parity.indexOf( QStringLiteral( "getMlvProcessedFrame16(" ) ) );
    for( const char *caller : { "int MainWindow::runHeadlessPlaybackProfile(", "int MainWindow::runGuiPlaybackSmoke(" } )
    {
        const QString body = functionBody( source, QString::fromLatin1( caller ) );
        const int at = body.indexOf( QStringLiteral( "UnattendedScope " ) );
        ASSERT_TRUE( at >= 0 && at < body.indexOf( QStringLiteral( "setSliders( ACTIVE_RECEIPT, false );" ) ) );
    }
}

// INAPP-BATCH-SPLIT-C-GUI-1 r6 (adversary b5b3d699 A2): the parent watch polls, so an old worker can write for a moment after
// its window died. Every worker holds a shared lock named by its window, and takes every other window's lock exclusively
// before it exports anything; the encoder inherits the lock, so a surviving encoder counts as a surviving worker.
TEST(BatchWorkerPoolWiring, AUnixWorkerWaitsForAnEarlierWindowsWorkers)
{
    auto read = []( const char *relative ) {
        const QString path = repo_file_path( QString::fromLatin1( relative ) );
        QFile file( path );
        if( path.isEmpty() || !file.open( QIODevice::ReadOnly | QIODevice::Text ) ) return QString();
        return QTextStream( &file ).readAll();
    };
    const QString pool = read( "platform/qt/BatchWorkerPool.cpp" );
    ASSERT_TRUE( pool.contains( QStringLiteral( "QStringLiteral(\"MLVAPP_BATCH_WORKER_LOCK\")" ) ) );
    ASSERT_TRUE( pool.contains( QStringLiteral( "::kill( -child.pid, SIGKILL )" ) ) );
    const QString main = read( "platform/qt/main.cpp" );
    const QString watch = functionBody( main, QStringLiteral( "static void exitWithBatchParent()" ) );
    ASSERT_TRUE( watch.contains( QStringLiteral( "takeBatchWorkerLock(" ) ) );
    ASSERT_TRUE( watch.contains( QStringLiteral( "::setpgid( 0, 0 )" ) ) );
    const QString lock = functionBody( main, QStringLiteral( "static bool takeBatchWorkerLock(" ) );
    const int shared = lock.indexOf( QStringLiteral( "LOCK_SH" ) );
    const int parentCheck = lock.indexOf( QStringLiteral( "::getppid()" ) );
    const int exclusive = lock.indexOf( QStringLiteral( "LOCK_EX | LOCK_NB" ) );
    ASSERT_TRUE( shared >= 0 && parentCheck > shared && exclusive > parentCheck );
}

// INAPP-BATCH-SPLIT-C-GUI-1 r15 (adversary c169d8ed A1): Qt 5 is a documented kit (docs/02-developer-guide.md, Qt baseline;
// the release workflows build Qt 5). QProcess::setChildProcessModifier is Qt 6 only, so every use sits inside a Qt 6
// branch and a Qt 5 Linux build sets PDEATHSIG through the Qt 5 hook (setupChildProcess). In Qt 5 QProcess::finished is
// overloaded, so a bare &QProcess::finished does not compile there; the connect names the two-argument signal.
TEST(BatchWorkerPoolWiring, AQt5BuildNamesNoQt6OnlyProcessApi)
{
    const QString path = repo_file_path( QStringLiteral( "platform/qt/BatchWorkerPool.cpp" ) );
    QFile file( path );
    ASSERT_TRUE( !path.isEmpty() && file.open( QIODevice::ReadOnly | QIODevice::Text ) );
    const QString pool = QTextStream( &file ).readAll();
    const QString qt6Guard = QStringLiteral( "#if QT_VERSION >= QT_VERSION_CHECK(6, 0, 0)" );
    const QString modifier = QStringLiteral( "setChildProcessModifier(" );
    int uses = 0;
    for( int at = pool.indexOf( modifier ); at >= 0; at = pool.indexOf( modifier, at + 1 ) )
    {
        ++uses;
        const int guard = pool.lastIndexOf( qt6Guard, at );
        ASSERT_TRUE( guard >= 0 );
        const QString between = pool.mid( guard, at - guard );
        ASSERT_TRUE( !between.contains( QStringLiteral( "#endif" ) ) && !between.contains( QStringLiteral( "#else" ) )
                     && !between.contains( QStringLiteral( "#elif" ) ) );
    }
    ASSERT_EQ( 1, uses );
    ASSERT_TRUE( pool.contains( QStringLiteral( "void setupChildProcess() override" ) ) );
    ASSERT_EQ( 2, static_cast<int>( pool.count( QStringLiteral( "::prctl( PR_SET_PDEATHSIG, SIGKILL ) != 0" ) ) ) );
    ASSERT_TRUE( !pool.contains( QStringLiteral( "&QProcess::finished," ) ) );
    ASSERT_TRUE( pool.contains( QStringLiteral( "QOverload<int, QProcess::ExitStatus>::of( &QProcess::finished )" ) ) );
}

// INAPP-BATCH-SPLIT-C-GUI-1 r15 (adversary c169d8ed A9): a parity run that fails, or ends early, leaves no earlier report
// at the requested path. An earlier report is removed before the first return of runReceiptParity, and a report that
// cannot be removed ends the run with exit 3 before anything else happens.
TEST(ReceiptParityWiring, AnEarlierReportIsGoneBeforeTheRunCanEnd)
{
    const QString body = functionBody( mainWindowSource(), QStringLiteral( "int MainWindow::runReceiptParity(" ) );
    ASSERT_TRUE( !body.isEmpty() );
    const int removal = body.indexOf( QStringLiteral( "QFile::remove( reportPath )" ) );
    ASSERT_TRUE( removal >= 0 );
    /* r17 (sol S1): the one return before the removal is the exit 2 refusal of an --output that is an input
     * (AnOutputThatIsAnInputIsRefusedBeforeAnyRemoval pins it); the first return after it must be the guard's. */
    const int firstReturn = body.indexOf( QStringLiteral( "return " ), removal );
    ASSERT_TRUE( firstReturn > removal );
    const QString guard = body.mid( removal, firstReturn - removal + 12 );
    ASSERT_TRUE( guard.contains( QStringLiteral( "QFileInfo::exists( reportPath )" ) ) );
    ASSERT_TRUE( guard.contains( QStringLiteral( "return 3;" ) ) );
}

// INAPP-BATCH-SPLIT-C-GUI-1 r17 (sol S1): an --output that is the --input clip or the --receipt is refused with exit 2 before
// the report removal, in main.cpp's wrapper and in MainWindow::runReceiptParity, so the run never deletes its own input.
// The only return before the removal is that refusal.
TEST(ReceiptParityWiring, AnOutputThatIsAnInputIsRefusedBeforeAnyRemoval)
{
    const QString body = functionBody( mainWindowSource(), QStringLiteral( "int MainWindow::runReceiptParity(" ) );
    ASSERT_TRUE( !body.isEmpty() );
    /* r22 (sol A3 on da98518c): the check also takes the files the receipt names */
    const int check = body.indexOf( QStringLiteral( "receipt_parity::outputNamesAnInput( reportPath, clipPath, receiptPath, receiptFiles )" ) );
    const int removal = body.indexOf( QStringLiteral( "QFile::remove( reportPath )" ) );
    ASSERT_TRUE( check >= 0 && removal > check );
    const QString before = body.left( removal );
    ASSERT_EQ( 1, static_cast<int>( before.count( QStringLiteral( "return " ) ) ) );
    ASSERT_TRUE( before.indexOf( QStringLiteral( "return 2;" ) ) > check );

    const QString path = repo_file_path( QStringLiteral( "platform/qt/main.cpp" ) );
    QFile file( path );
    ASSERT_TRUE( !path.isEmpty() && file.open( QIODevice::ReadOnly | QIODevice::Text ) );
    const QString wrapper = functionBody( QTextStream( &file ).readAll(), QStringLiteral( "static int runReceiptParity(QApplication &app)" ) );
    ASSERT_TRUE( !wrapper.isEmpty() );
    const int wrapperCheck = wrapper.indexOf( QStringLiteral( "receipt_parity::outputNamesAnInput(" ) );
    ASSERT_TRUE( wrapperCheck >= 0 );
    ASSERT_TRUE( wrapperCheck < wrapper.indexOf( QStringLiteral( "MainWindow window(" ) ) );
    ASSERT_TRUE( wrapper.indexOf( QStringLiteral( "return 2;" ), wrapperCheck ) > wrapperCheck );
}

// INAPP-BATCH-SPLIT-C-GUI-1 r17 (sol S1): the helper both callers use. One file named several ways is one file: the same
// path, a path through "." and "..", a relative path, and (Windows) another case; a link resolves to its target. Another
// file, an empty output and a missing output beside the inputs are not.
TEST(ReceiptParityPaths, AnOutputNamingTheClipOrTheReceiptIsAnInput)
{
    QTemporaryDir dir;
    ASSERT_TRUE( dir.isValid() );
    const QString clip = QDir( dir.path() ).filePath( QStringLiteral( "clip.bin" ) );
    const QString receipt = QDir( dir.path() ).filePath( QStringLiteral( "look.marxml" ) );
    for( const QString &p : { clip, receipt } )
    {
        QFile f( p );
        ASSERT_TRUE( f.open( QIODevice::WriteOnly ) );
        f.write( "x" );
    }
    using receipt_parity::outputNamesAnInput;
    ASSERT_TRUE( outputNamesAnInput( clip, clip, receipt ) );
    ASSERT_TRUE( outputNamesAnInput( receipt, clip, receipt ) );
    ASSERT_TRUE( outputNamesAnInput( dir.path() + QStringLiteral( "/sub/../look.marxml" ), clip, receipt ) );
    ASSERT_TRUE( outputNamesAnInput( dir.path() + QStringLiteral( "/./clip.bin" ), clip, receipt ) );
    ASSERT_TRUE( outputNamesAnInput( QDir::toNativeSeparators( receipt ), clip, receipt ) );
    ASSERT_TRUE( outputNamesAnInput( QDir::current().relativeFilePath( receipt ), clip, receipt ) );
#ifdef Q_OS_WIN
    ASSERT_TRUE( outputNamesAnInput( receipt.toUpper(), clip, receipt ) );
#endif
#ifndef Q_OS_WIN
    const QString link = QDir( dir.path() ).filePath( QStringLiteral( "report-link.json" ) );
    ASSERT_TRUE( QFile::link( receipt, link ) );
    ASSERT_TRUE( outputNamesAnInput( link, clip, receipt ) );
#endif
    ASSERT_TRUE( !outputNamesAnInput( QDir( dir.path() ).filePath( QStringLiteral( "report.json" ) ), clip, receipt ) );
    ASSERT_TRUE( !outputNamesAnInput( QString(), clip, receipt ) );
    ASSERT_TRUE( !outputNamesAnInput( QDir( dir.path() ).filePath( QStringLiteral( "clip.bin.json" ) ), clip, receipt ) );
}

// INAPP-BATCH-SPLIT-C-GUI-1 r19 (sol S1 on 2b528111): the continuation parts of a spanned input are inputs too. The reader
// (load_all_chunks in src/mlv/video_mlv.c) opens the parts named by replacing the last two characters of the input path
// with 00, 01, ... 98, for an input with the MLV extension and for an input path with no '.' at all. This test uses the
// second shape, so no fixture name here carries a clip extension. A part that exists, the missing next part and the last
// part the reader probes are inputs however the output spells them; seq 99, a sidecar beside a part, another input's part
// and the part-shaped name of an input with another extension are not.
TEST(ReceiptParityPaths, AnOutputNamingAContinuationPartOfASpannedInputIsAnInput)
{
    QTemporaryDir dir;
    ASSERT_TRUE( dir.isValid() );
    // the reader gives continuation parts to a path with no '.' only when no '.' is anywhere in it
    ASSERT_TRUE( !dir.path().contains( QLatin1Char( '.' ) ) );
    const QDir d( dir.path() );
    const QString input = d.filePath( QStringLiteral( "take_xx" ) );
    const QString receipt = d.filePath( QStringLiteral( "look.marxml" ) );
    const QString part0 = d.filePath( QStringLiteral( "take_00" ) );
    const QString part1 = d.filePath( QStringLiteral( "take_01" ) );
    for( const QString &p : { input, receipt, part0, part1, d.filePath( QStringLiteral( "other_xx" ) ),
                              d.filePath( QStringLiteral( "other_00" ) ), d.filePath( QStringLiteral( "shot.bin" ) ) } )
    {
        QFile f( p );
        ASSERT_TRUE( f.open( QIODevice::WriteOnly ) );
        f.write( "x" );
    }
    using receipt_parity::outputNamesAnInput;
    ASSERT_TRUE( outputNamesAnInput( part0, input, receipt ) );
    ASSERT_TRUE( outputNamesAnInput( part1, input, receipt ) );
    ASSERT_TRUE( outputNamesAnInput( d.filePath( QStringLiteral( "take_02" ) ), input, receipt ) );  // the missing next part
    ASSERT_TRUE( outputNamesAnInput( d.filePath( QStringLiteral( "take_98" ) ), input, receipt ) );  // the last part probed
    ASSERT_TRUE( outputNamesAnInput( dir.path() + QStringLiteral( "/sub/../take_00" ), input, receipt ) );
    ASSERT_TRUE( outputNamesAnInput( QDir::toNativeSeparators( part1 ), input, receipt ) );
    ASSERT_TRUE( outputNamesAnInput( part0, QDir::toNativeSeparators( input ), receipt ) );
    ASSERT_TRUE( outputNamesAnInput( QDir::current().relativeFilePath( part0 ), input, receipt ) );
    {
        // a relative input and a relative output, both resolved against the working directory
        const QString previous = QDir::currentPath();
        ASSERT_TRUE( QDir::setCurrent( dir.path() ) );
        const bool relativeInput = outputNamesAnInput( part0, QStringLiteral( "take_xx" ), receipt );
        const bool relativeOutput = outputNamesAnInput( QStringLiteral( "take_01" ), input, receipt );
        const bool relativeBoth = outputNamesAnInput( QStringLiteral( "take_02" ), QStringLiteral( "take_xx" ), receipt );
        ASSERT_TRUE( QDir::setCurrent( previous ) );
        ASSERT_TRUE( relativeInput );
        ASSERT_TRUE( relativeOutput );
        ASSERT_TRUE( relativeBoth );
    }
#ifdef Q_OS_WIN
    ASSERT_TRUE( outputNamesAnInput( part0.toUpper(), input, receipt ) );
#endif
#ifndef Q_OS_WIN
    const QString link = d.filePath( QStringLiteral( "report-link.json" ) );
    ASSERT_TRUE( QFile::link( part0, link ) );
    ASSERT_TRUE( outputNamesAnInput( link, input, receipt ) );
#endif
    ASSERT_TRUE( !outputNamesAnInput( d.filePath( QStringLiteral( "take_99" ) ), input, receipt ) );  // past the last probed
    ASSERT_TRUE( !outputNamesAnInput( d.filePath( QStringLiteral( "take_00.json" ) ), input, receipt ) );
    ASSERT_TRUE( !outputNamesAnInput( d.filePath( QStringLiteral( "other_00" ) ), input, receipt ) );
    ASSERT_TRUE( !outputNamesAnInput( d.filePath( QStringLiteral( "report.json" ) ), input, receipt ) );
    ASSERT_TRUE( !outputNamesAnInput( d.filePath( QStringLiteral( "shot.b00" ) ), d.filePath( QStringLiteral( "shot.bin" ) ), receipt ) );
}

// INAPP-BATCH-SPLIT-C-GUI-1 r22 (sol A1 on da98518c): the names the C reader really opens are inputs. Every caller hands the
// reader the path's bytes (UTF-8 on Unix, toLatin1 elsewhere) and the reader opens them with the narrow fopen, which on
// Windows reads them in the ANSI code page: under a code page other than Latin-1 that is another file name than the one
// the caller holds. The oracle is that fopen itself. For every byte 0x80..0xFF the test creates the input, its part 00
// and its part 98 with fopen on the bytes a caller would hand over, reads back the names the file system gave them, and
// each of those names, as an output, must be an input: for the clip, and for a file the receipt names (sol A3, the dark
// frame clip). A byte the C library cannot open is skipped and counted; at least one byte must be checked.
TEST(ReceiptParityPaths, EveryNameTheReaderOpensIsAnInputForEveryHighByte)
{
    QTemporaryDir dir;
    ASSERT_TRUE( dir.isValid() );
    // the reader gives continuation parts to a path with no '.' only when no '.' is anywhere in it
    ASSERT_TRUE( !dir.path().contains( QLatin1Char( '.' ) ) );
    const QDir d( dir.path() );
    const QString receipt = d.filePath( QStringLiteral( "look.marxml" ) );
    const QString otherClip = d.filePath( QStringLiteral( "clip_xx" ) );
    using receipt_parity::outputNamesAnInput;
    int checked = 0;
    int skipped = 0;
    for( int b = 0x80; b <= 0xFF; ++b )
    {
        // U+0080..U+00FF: toLatin1 turns this character into the byte b
        const QString input = d.filePath( QStringLiteral( "t" ) + QString( QChar( char16_t( b ) ) ) + QStringLiteral( "_xx" ) );
#ifdef Q_OS_UNIX
        const QByteArray inputBytes = input.toUtf8();
#else
        const QByteArray inputBytes = input.toLatin1();
#endif
        bool created = true;
        for( const char *suffix : { "xx", "00", "98" } )
        {
            QByteArray bytes = inputBytes;
            bytes.replace( bytes.size() - 2, 2, suffix );
            FILE *f = std::fopen( bytes.constData(), "wb" );
            if( !f )
            {
                created = false;
                break;
            }
            std::fclose( f );
        }
        const QStringList entries = d.entryList( QDir::Files | QDir::NoDotAndDotDot, QDir::Name );
        if( !created )
        {
            for( const QString &entry : entries ) ASSERT_TRUE( QFile::remove( d.filePath( entry ) ) );
            ++skipped;
            continue;
        }
        ASSERT_EQ( 3, static_cast<int>( entries.size() ) );
        QString opened[3];
        for( const QString &entry : entries )
        {
            if( entry.endsWith( QStringLiteral( "_xx" ) ) ) opened[0] = d.filePath( entry );
            else if( entry.endsWith( QStringLiteral( "_00" ) ) ) opened[1] = d.filePath( entry );
            else if( entry.endsWith( QStringLiteral( "_98" ) ) ) opened[2] = d.filePath( entry );
        }
        if( opened[0].isEmpty() || opened[1].isEmpty() || opened[2].isEmpty() )
        {
            // a double-byte code page reads the byte and the '_' after it as one character: no suffix to find the files by
            for( const QString &entry : entries ) ASSERT_TRUE( QFile::remove( d.filePath( entry ) ) );
            ++skipped;
            continue;
        }
        for( const QString &name : opened )
        {
            if( !outputNamesAnInput( name, input, receipt ) )
                std::fprintf( stderr, "[ReceiptParityPaths] byte 0x%02X: the reader opens a name the guard misses\n", b );
            ASSERT_TRUE( outputNamesAnInput( name, input, receipt ) );
            ASSERT_TRUE( outputNamesAnInput( name, otherClip, receipt, QStringList() << input ) );
        }
        for( const QString &entry : entries ) ASSERT_TRUE( QFile::remove( d.filePath( entry ) ) );
        ++checked;
    }
    std::fprintf( stderr, "[ReceiptParityPaths] high bytes checked=%d skipped=%d\n", checked, skipped );
    ASSERT_TRUE( checked > 0 );
    ASSERT_TRUE( !outputNamesAnInput( d.filePath( QStringLiteral( "report_00" ) ), d.filePath( QStringLiteral( "t_xx" ) ), receipt ) );
}

// INAPP-BATCH-SPLIT-C-GUI-1 r22 (sol A3 on da98518c): the files a receipt names (the dark frame clip, the LUT) are read by
// the same run, so an output naming one of them, or a continuation part of the dark frame clip, is an input too. The
// three-argument form, which knows no receipt files, does not know them.
TEST(ReceiptParityPaths, AnOutputNamingAFileTheReceiptNamesIsAnInput)
{
    QTemporaryDir dir;
    ASSERT_TRUE( dir.isValid() );
    ASSERT_TRUE( !dir.path().contains( QLatin1Char( '.' ) ) );
    const QDir d( dir.path() );
    const QString input = d.filePath( QStringLiteral( "take_xx" ) );
    const QString receipt = d.filePath( QStringLiteral( "look.marxml" ) );
    const QString dark = d.filePath( QStringLiteral( "dark_xx" ) );
    const QString lut = d.filePath( QStringLiteral( "look.cube" ) );
    for( const QString &p : { input, receipt, dark, lut, d.filePath( QStringLiteral( "dark_00" ) ) } )
    {
        QFile f( p );
        ASSERT_TRUE( f.open( QIODevice::WriteOnly ) );
        f.write( "x" );
    }
    const QStringList files = QStringList() << dark << lut;
    using receipt_parity::outputNamesAnInput;
    ASSERT_TRUE( outputNamesAnInput( dark, input, receipt, files ) );
    ASSERT_TRUE( outputNamesAnInput( lut, input, receipt, files ) );
    ASSERT_TRUE( outputNamesAnInput( d.filePath( QStringLiteral( "dark_00" ) ), input, receipt, files ) );
    ASSERT_TRUE( outputNamesAnInput( d.filePath( QStringLiteral( "dark_98" ) ), input, receipt, files ) );
    ASSERT_TRUE( outputNamesAnInput( dir.path() + QStringLiteral( "/sub/../look.cube" ), input, receipt, files ) );
    ASSERT_TRUE( outputNamesAnInput( QDir::toNativeSeparators( dark ), input, receipt, files ) );
#ifdef Q_OS_WIN
    ASSERT_TRUE( outputNamesAnInput( lut.toUpper(), input, receipt, files ) );
#endif
    // the clip, its parts and the receipt stay inputs when receipt files are given
    ASSERT_TRUE( outputNamesAnInput( input, input, receipt, files ) );
    ASSERT_TRUE( outputNamesAnInput( d.filePath( QStringLiteral( "take_00" ) ), input, receipt, files ) );
    ASSERT_TRUE( outputNamesAnInput( receipt, input, receipt, files ) );
    // a LUT name has no continuation parts; another file, and empty receipt file names, are no inputs
    ASSERT_TRUE( !outputNamesAnInput( d.filePath( QStringLiteral( "look.cu00" ) ), input, receipt, files ) );
    ASSERT_TRUE( !outputNamesAnInput( d.filePath( QStringLiteral( "report.json" ) ), input, receipt, files ) );
    ASSERT_TRUE( !outputNamesAnInput( d.filePath( QStringLiteral( "report.json" ) ), input, receipt, QStringList() << QString() << QString() ) );
    ASSERT_TRUE( !outputNamesAnInput( dark, input, receipt ) );
}

// INAPP-BATCH-SPLIT-C-GUI-1 r22 (sol A3 on da98518c): runReceiptParity reads the receipt before the report removal and hands
// the files it names (darkFrameFileName, lutName) to the guard. A receipt that does not load still ends the run with exit
// 5, after the removal, so no earlier report survives a failed run (r15 A9).
TEST(ReceiptParityWiring, TheFilesTheReceiptNamesAreCheckedBeforeAnyRemoval)
{
    const QString body = functionBody( mainWindowSource(), QStringLiteral( "int MainWindow::runReceiptParity(" ) );
    ASSERT_TRUE( !body.isEmpty() );
    const int load = body.indexOf( QStringLiteral( "ReceiptLoader::loadFromFile( receiptPath, &guiReceipt, &receiptError )" ) );
    const int dark = body.indexOf( QStringLiteral( "guiReceipt.darkFrameFileName()" ) );
    const int lut = body.indexOf( QStringLiteral( "guiReceipt.lutName()" ) );
    const int check = body.indexOf( QStringLiteral( "receipt_parity::outputNamesAnInput( reportPath, clipPath, receiptPath, receiptFiles )" ) );
    const int removal = body.indexOf( QStringLiteral( "QFile::remove( reportPath )" ) );
    ASSERT_TRUE( load >= 0 && dark > load && lut > load );
    ASSERT_TRUE( check > dark && check > lut && removal > check );
    ASSERT_TRUE( body.indexOf( QStringLiteral( "return 5;" ) ) > removal );
}

namespace
{

std::string fileBytes( const QString &path )
{
    QFile f( path );
    if( !f.open( QIODevice::ReadOnly ) ) return std::string( "<unreadable>" );
    return f.readAll().toStdString();
}

void writeFileBytes( const QString &path, const QByteArray &bytes )
{
    QFile f( path );
    if( f.open( QIODevice::WriteOnly ) ) f.write( bytes );
}

} // namespace

// INAPP-BATCH-SPLIT-C-GUI-1 r24 (fable B1 and sol 3 on ba4fda72; hub ruling 2026-12-07 item 1): --receipt-parity never
// removes or replaces a file that is already at --output. outputPathTaken asks the file system whether anything is at the
// path, so every spelling that reaches an existing file is taken, with no path-string comparison: the clip, the receipt,
// a sidecar beside the clip, an earlier report, a directory, the same path through "." and "..", native separators and a
// relative path; on Windows another case, a trailing dot or space (Win32 strips both) and the 8.3 short name; on Unix a
// link, also one whose target is missing.
TEST(ReceiptParityOutput, AnExistingOutputIsTakenUnderEveryAlias)
{
    QTemporaryDir dir;
    ASSERT_TRUE( dir.isValid() );
    const QDir d( dir.path() );
    const QString clip = d.filePath( QStringLiteral( "clip.bin" ) );
    const QString receipt = d.filePath( QStringLiteral( "look.marxml" ) );
    const QString sidecar = d.filePath( QStringLiteral( "clip.MAPP" ) );
    const QString report = d.filePath( QStringLiteral( "earlier-report.json" ) );
    for( const QString &p : { clip, receipt, sidecar, report } ) writeFileBytes( p, QByteArray( "x" ) );
    ASSERT_TRUE( d.mkpath( QStringLiteral( "folder" ) ) );
    ASSERT_TRUE( d.mkpath( QStringLiteral( "sub" ) ) );
    using receipt_parity::outputPathTaken;
    for( const QString &p : { clip, receipt, sidecar, report, d.filePath( QStringLiteral( "folder" ) ) } )
        ASSERT_TRUE( outputPathTaken( p ) );
    ASSERT_TRUE( outputPathTaken( dir.path() + QStringLiteral( "/sub/../clip.bin" ) ) );
    ASSERT_TRUE( outputPathTaken( dir.path() + QStringLiteral( "/./look.marxml" ) ) );
    ASSERT_TRUE( outputPathTaken( QDir::toNativeSeparators( sidecar ) ) );
    ASSERT_TRUE( outputPathTaken( QDir::current().relativeFilePath( report ) ) );
#ifdef Q_OS_WIN
    ASSERT_TRUE( outputPathTaken( clip.toUpper() ) );
    ASSERT_TRUE( outputPathTaken( clip + QStringLiteral( "." ) ) );
    ASSERT_TRUE( outputPathTaken( clip + QStringLiteral( " " ) ) );
    ASSERT_TRUE( outputPathTaken( receipt + QStringLiteral( ". ." ) ) );
    {
        const std::wstring longName = QDir::toNativeSeparators( report ).toStdWString();
        wchar_t shortName[MAX_PATH] = { 0 };
        const DWORD n = GetShortPathNameW( longName.c_str(), shortName, MAX_PATH );
        ASSERT_TRUE( n > 0 && n < MAX_PATH );
        ASSERT_TRUE( outputPathTaken( QString::fromWCharArray( shortName ) ) );
    }
#else
    const QString link = d.filePath( QStringLiteral( "report-link.json" ) );
    ASSERT_TRUE( QFile::link( clip, link ) );
    ASSERT_TRUE( outputPathTaken( link ) );
    const QString dangling = d.filePath( QStringLiteral( "dangling.json" ) );
    ASSERT_TRUE( QFile::link( d.filePath( QStringLiteral( "missing-target.json" ) ), dangling ) );
    ASSERT_TRUE( outputPathTaken( dangling ) );
#endif
    ASSERT_TRUE( !outputPathTaken( d.filePath( QStringLiteral( "report.json" ) ) ) );
    ASSERT_TRUE( !outputPathTaken( QString() ) );
}

// r24: the report is only ever created as a new file. A second report at the same path, the clip under its own name or a
// Windows alias, a directory and (Unix) a link whose target is missing are all refused with an error, and whatever was
// there is left byte for byte as it was.
TEST(ReceiptParityOutput, TheReportIsCreatedOnlyAsANewFile)
{
    QTemporaryDir dir;
    ASSERT_TRUE( dir.isValid() );
    const QDir d( dir.path() );
    const QString clip = d.filePath( QStringLiteral( "clip.bin" ) );
    writeFileBytes( clip, QByteArray( "clip bytes" ) );
    ASSERT_TRUE( d.mkpath( QStringLiteral( "folder" ) ) );
    using receipt_parity::writeNewReport;
    QString error;
    const QString fresh = d.filePath( QStringLiteral( "report.json" ) );
    ASSERT_TRUE( writeNewReport( fresh, QByteArray( "{\"pass\":true}\n" ), &error ) );
    ASSERT_EQ( std::string( "{\"pass\":true}\n" ), fileBytes( fresh ) );

    error.clear();
    ASSERT_TRUE( !writeNewReport( fresh, QByteArray( "second" ), &error ) );
    ASSERT_TRUE( !error.isEmpty() );
    ASSERT_EQ( std::string( "{\"pass\":true}\n" ), fileBytes( fresh ) );

    error.clear();
    ASSERT_TRUE( !writeNewReport( clip, QByteArray( "report" ), &error ) );
    ASSERT_TRUE( !error.isEmpty() );
    ASSERT_EQ( std::string( "clip bytes" ), fileBytes( clip ) );
#ifdef Q_OS_WIN
    for( const QString &alias : { clip + QStringLiteral( "." ), clip + QStringLiteral( " " ), clip.toUpper() } )
    {
        error.clear();
        ASSERT_TRUE( !writeNewReport( alias, QByteArray( "report" ), &error ) );
        ASSERT_TRUE( !error.isEmpty() );
        ASSERT_EQ( std::string( "clip bytes" ), fileBytes( clip ) );
    }
#else
    const QString target = d.filePath( QStringLiteral( "missing-target.json" ) );
    const QString dangling = d.filePath( QStringLiteral( "dangling.json" ) );
    ASSERT_TRUE( QFile::link( target, dangling ) );
    ASSERT_TRUE( !writeNewReport( dangling, QByteArray( "report" ), &error ) );
    ASSERT_TRUE( !QFileInfo::exists( target ) );
#endif
    error.clear();
    ASSERT_TRUE( !writeNewReport( d.filePath( QStringLiteral( "folder" ) ), QByteArray( "report" ), &error ) );
    ASSERT_TRUE( !error.isEmpty() );
    ASSERT_TRUE( QFileInfo( d.filePath( QStringLiteral( "folder" ) ) ).isDir() );
}

// r24 (sol 1 on ba4fda72): a new report path is never refused for how it is spelled. Names shaped like a continuation part
// of the input, or carrying a high byte, are valid new reports: none is taken, and each is written. The parity route has
// no path-string identity left: neither caller names outputNamesAnInput and the header no longer derives part names.
TEST(ReceiptParityOutput, ANewReportPathIsNeverRefusedForItsSpelling)
{
    QTemporaryDir dir;
    ASSERT_TRUE( dir.isValid() );
    const QDir d( dir.path() );
    writeFileBytes( d.filePath( QStringLiteral( "take_xx" ) ), QByteArray( "x" ) );
    writeFileBytes( d.filePath( QStringLiteral( "clip.bin" ) ), QByteArray( "x" ) );
    using receipt_parity::outputPathTaken;
    using receipt_parity::writeNewReport;
    const QStringList fresh = {
        d.filePath( QStringLiteral( "take_00" ) ),
        d.filePath( QStringLiteral( "take_98" ) ),
        d.filePath( QStringLiteral( "clip.b00" ) ),
        d.filePath( QStringLiteral( "report_00" ) ),
        d.filePath( QStringLiteral( "r" ) + QString( QChar( char16_t( 0xE9 ) ) ) + QStringLiteral( "port_01" ) ),
    };
    for( const QString &p : fresh )
    {
        ASSERT_TRUE( !outputPathTaken( p ) );
        QString error;
        ASSERT_TRUE( writeNewReport( p, QByteArray( "{}" ), &error ) );
        ASSERT_EQ( std::string( "{}" ), fileBytes( p ) );
    }

    const QString body = functionBody( mainWindowSource(), QStringLiteral( "int MainWindow::runReceiptParity(" ) );
    ASSERT_TRUE( !body.isEmpty() );
    ASSERT_TRUE( !body.contains( QStringLiteral( "outputNamesAnInput" ) ) );
    const QString mainPath = repo_file_path( QStringLiteral( "platform/qt/main.cpp" ) );
    QFile mainFile( mainPath );
    ASSERT_TRUE( !mainPath.isEmpty() && mainFile.open( QIODevice::ReadOnly | QIODevice::Text ) );
    ASSERT_TRUE( !QTextStream( &mainFile ).readAll().contains( QStringLiteral( "outputNamesAnInput" ) ) );
    const QString headerPath = repo_file_path( QStringLiteral( "platform/qt/ReceiptParityPaths.h" ) );
    QFile headerFile( headerPath );
    ASSERT_TRUE( !headerPath.isEmpty() && headerFile.open( QIODevice::ReadOnly | QIODevice::Text ) );
    const QString header = QTextStream( &headerFile ).readAll();
    ASSERT_TRUE( !header.contains( QStringLiteral( "outputNamesAnInput" ) ) );
    ASSERT_TRUE( !header.contains( QStringLiteral( "continuationPartNames" ) ) );
}

// r24 (hub ruling 2026-12-07 item 1): runReceiptParity refuses an existing --output with exit 2 as its first return, before
// it reads the receipt, opens the clip or hides the window. It removes nothing and writes the report only through
// writeNewReport. main.cpp's wrapper refuses it the same way before the window is built, and its help says so.
TEST(ReceiptParityWiring, AnExistingOutputIsRefusedBeforeAnyReadOrWrite)
{
    const QString body = functionBody( mainWindowSource(), QStringLiteral( "int MainWindow::runReceiptParity(" ) );
    ASSERT_TRUE( !body.isEmpty() );
    const int taken = body.indexOf( QStringLiteral( "receipt_parity::outputPathTaken( reportPath )" ) );
    ASSERT_TRUE( taken >= 0 );
    const int refusal = body.indexOf( QStringLiteral( "return 2;" ), taken );
    ASSERT_TRUE( refusal > taken );
    ASSERT_EQ( refusal, body.indexOf( QStringLiteral( "return " ) ) );
    for( const char *later : { "ReceiptLoader::loadFromFile(", "initMlvObjectWithClip(", "importNewMlv(", "hide();" } )
        ASSERT_TRUE( body.indexOf( QLatin1String( later ) ) > refusal );
    ASSERT_TRUE( !body.contains( QStringLiteral( "QFile::remove" ) ) );
    ASSERT_TRUE( !body.contains( QStringLiteral( "QSaveFile" ) ) );
    ASSERT_TRUE( body.contains( QStringLiteral( "receipt_parity::writeNewReport( reportPath," ) ) );

    const QString path = repo_file_path( QStringLiteral( "platform/qt/main.cpp" ) );
    QFile file( path );
    ASSERT_TRUE( !path.isEmpty() && file.open( QIODevice::ReadOnly | QIODevice::Text ) );
    const QString wrapper = functionBody( QTextStream( &file ).readAll(), QStringLiteral( "static int runReceiptParity(QApplication &app)" ) );
    ASSERT_TRUE( !wrapper.isEmpty() );
    const int window = wrapper.indexOf( QStringLiteral( "MainWindow window(" ) );
    const int wrapperTaken = wrapper.indexOf( QStringLiteral( "receipt_parity::outputPathTaken(parser.value(outputOpt))" ) );
    ASSERT_TRUE( wrapperTaken >= 0 && window > wrapperTaken );
    const int wrapperRefusal = wrapper.indexOf( QStringLiteral( "return 2;" ), wrapperTaken );
    ASSERT_TRUE( wrapperRefusal > wrapperTaken && wrapperRefusal < window );
    ASSERT_TRUE( wrapper.contains( QStringLiteral( "an existing file is refused" ) ) );
}

namespace
{

// The part names load_all_chunks tries for `base_filename`, in order: its code at src/mlv/video_mlv.c:3324-3357,
// transcribed statement by statement with the fopen probes taken out (so every name the loop could reach is listed).
// strcasecmp is spelled qstricmp, which is the same compare and builds with every kit. A base shorter than two bytes is
// listed as having no parts: the reader's strcpy would write before the buffer there, which the helper refuses.
std::vector<std::string> readerRuleChunkNames( const char *base_filename )
{
    std::vector<std::string> names;
    if( strlen( base_filename ) < 2 ) return names;
    int seq_number = 0;
    int max_name_len = (int)strlen( base_filename ) + 16;
    std::vector<char> buffer( (size_t)max_name_len, '\0' );
    char *filename = buffer.data();
    strncpy( filename, base_filename, max_name_len - 1 );
    char *dot = strrchr( filename, '.' );
    if( dot )
    {
        dot++;
        if( qstricmp( dot, "mlv" ) )
        {
            seq_number = 100;
        }
    }
    while( seq_number < 99 )
    {
        char seq_name[8];
        sprintf( seq_name, "%02d", seq_number );
        seq_number++;
        strcpy( &filename[strlen( filename ) - 2], seq_name );
        names.push_back( std::string( filename ) );
    }
    return names;
}

// Row by row: mlv_chunk_file_name( base, seq ) names exactly the reader's seq-th name, for every seq the reader tries,
// and nothing for a seq it never tries (-1, 99, 100) or when the reader tries none.
void expectHelperMatchesReaderRule( const std::string &base )
{
    const std::vector<std::string> expected = readerRuleChunkNames( base.c_str() );
    std::vector<char> out( base.size() + 1, '\x7f' );
    for( int seq = -1; seq <= MLV_CHUNK_SEQ_COUNT + 1; ++seq )
    {
        const bool named = mlv_chunk_file_name( base.c_str(), seq, out.data(), out.size() ) != 0;
        const bool readerTries = seq >= 0 && (size_t)seq < expected.size();
        if( named != readerTries )
            ::minitest::fail( __FILE__, __LINE__, "helper names a part exactly when the reader tries it",
                              "base='" + base + "' seq=" + std::to_string( seq ) );
        ASSERT_EQ( readerTries, named );
        if( named && readerTries ) ASSERT_EQ( expected[(size_t)seq], std::string( out.data() ) );
    }
    // the buffer must hold the name and its zero: one byte less is refused and writes nothing
    if( !expected.empty() )
    {
        std::vector<char> small( base.size(), '\x7f' );
        ASSERT_TRUE( !mlv_chunk_file_name( base.c_str(), 0, small.data(), small.size() ) );
        ASSERT_TRUE( std::all_of( small.begin(), small.end(), []( char c ) { return c == '\x7f'; } ) );
    }
}

} // namespace

// INAPP-BATCH-SPLIT-C-GUI-1 r20: src/mlv/mlv_chunk_names.h states load_all_chunks's part-name rule a second time (the
// reader is not changed this round; INAPP-BATCH-CHUNK-NAME-DEDUP-1 makes it call the helper). The two statements are
// checked row by row here, over the named bases and over every string of up to five bytes from an alphabet with '.', a
// separator, digits and letters (none of which spells the clip extension).
TEST(MlvChunkNames, TheHelperNamesTheSamePartsAsTheReaderRule)
{
    const char *const named[] = {
        "",                    // length 0
        "a",                   // length 1
        "ab",                  // length 2, no '.'
        "a.",                  // length 2, empty extension
        ".x",                  // length 2, starts with '.'
        "take_xx",             // extensionless
        "dir/take_xx",         // extensionless under a directory
        "C:\\shots\\take_xx",  // Windows separators
        "a.b/take_xx",         // a '.' in a directory name: the reader's strrchr stops there, so no parts
        "a.b\\take_xx",
        "take.bin",            // three-letter extensions that are not the clip's
        "take.mlw",
        "take.MLW",
        "take.xml",
        "take.ml",             // near misses of the clip extension
        "take.mlvx",
        "take.xmlv",
        "take.",
        "./take_xx",
        "../take_xx",
    };
    for( const char *base : named ) expectHelperMatchesReaderRule( base );

    // generated: every string of length 0..5 over the alphabet below
    const std::string alphabet = "a.b/_0";
    int generated = 0;
    std::vector<std::string> level( 1, std::string() );
    for( int length = 0; length <= 5; ++length )
    {
        std::vector<std::string> next;
        for( const std::string &s : level )
        {
            expectHelperMatchesReaderRule( s );
            ++generated;
            for( char c : alphabet ) next.push_back( s + c );
        }
        level.swap( next );
    }
    ASSERT_EQ( 1 + 6 + 36 + 216 + 1296 + 7776, generated );

    // spot rows, so a reader of this test sees the rule without running it
    char out[32];
    ASSERT_TRUE( mlv_chunk_file_name( "take_xx", 0, out, sizeof( out ) ) );
    ASSERT_EQ( std::string( "take_00" ), std::string( out ) );
    ASSERT_TRUE( mlv_chunk_file_name( "take_xx", 98, out, sizeof( out ) ) );
    ASSERT_EQ( std::string( "take_98" ), std::string( out ) );
    ASSERT_TRUE( !mlv_chunk_file_name( "take_xx", 99, out, sizeof( out ) ) );
    ASSERT_TRUE( !mlv_chunk_file_name( "take.bin", 0, out, sizeof( out ) ) );
    ASSERT_TRUE( !mlv_chunk_file_name( "a.b/take_xx", 0, out, sizeof( out ) ) );
    ASSERT_EQ( 99, MLV_CHUNK_SEQ_COUNT );
}

// The rule the test above transcribes is still the one load_all_chunks runs: its statements, in this order, in its body.
// When this fails, the reader's rule changed: change mlv_chunk_names.h and readerRuleChunkNames with it (or land
// INAPP-BATCH-CHUNK-NAME-DEDUP-1, which removes the second statement).
TEST(MlvChunkNames, TheReaderStillAppliesTheTranscribedRule)
{
    const QString path = repo_file_path( QStringLiteral( "src/mlv/video_mlv.c" ) );
    QFile file( path );
    ASSERT_TRUE( !path.isEmpty() && file.open( QIODevice::ReadOnly | QIODevice::Text ) );
    const QString body = functionBody( QTextStream( &file ).readAll(),
                                       QStringLiteral( "static FILE **load_all_chunks(char *base_filename, int *entries)" ) );
    ASSERT_TRUE( !body.isEmpty() );
    const QStringList statements = {
        QStringLiteral( "int seq_number = 0;" ),
        QStringLiteral( "int max_name_len = strlen(base_filename) + 16;" ),
        QStringLiteral( "strncpy(filename, base_filename, max_name_len - 1);" ),
        QStringLiteral( "char *dot = strrchr(filename, '.');" ),
        QStringLiteral( "if(dot)" ),
        QStringLiteral( "dot++;" ),
        QStringLiteral( "if(strcasecmp(dot, \"mlv\"))" ),
        QStringLiteral( "seq_number = 100;" ),
        QStringLiteral( "while(seq_number < 99)" ),
        QStringLiteral( "sprintf(seq_name, \"%02d\", seq_number);" ),
        QStringLiteral( "seq_number++;" ),
        QStringLiteral( "strcpy(&filename[strlen(filename) - 2], seq_name);" ),
        QStringLiteral( "files[*entries] = fopen(filename, \"rb\");" ),
    };
    int from = 0;
    for( const QString &statement : statements )
    {
        const int at = body.indexOf( statement, from );
        if( at < 0 ) ::minitest::fail( __FILE__, __LINE__, "load_all_chunks statement", statement.toStdString() );
        ASSERT_TRUE( at >= 0 );
        if( at >= 0 ) from = at + statement.size();
    }
    // seq_number appears nowhere else in the function: = 0, = 100, < 99, the %02d argument and ++
    ASSERT_EQ( 5, (int)body.count( QStringLiteral( "seq_number" ) ) );
}

// Adversary A1 on c9759a07: QEvent::clone is Qt 6, and Qt 5 is still a documented kit (macOS-Intel.yml installs it). No code
// outside the pump's Qt 6 branch names clone, and a Qt 5 build takes the inline route, so no session opens there.
TEST(LookAssistAnalysisPumpWiring, AQt5BuildAnalysesInlineAndNeverClonesAnEvent)
{
    const QString source = mainWindowSource();
    ASSERT_EQ( 0, static_cast<int>( source.count( QStringLiteral( "->clone()" ) ) ) );
    const QString route = functionBody( source, QStringLiteral( "void MainWindow::applyLookAssistFromFrameReady(" ) );
    ASSERT_TRUE( route.contains( QStringLiteral( "!look_assist_pump::kWorkerRouteAvailable" ) ) );

    const QString path = repo_file_path( QStringLiteral( "platform/qt/LookAssistAnalysisPump.h" ) );
    QFile file( path );
    ASSERT_TRUE( !path.isEmpty() && file.open( QIODevice::ReadOnly | QIODevice::Text ) );
    QTextStream in( &file );
    const QString header = in.readAll();
    ASSERT_EQ( 1, static_cast<int>( header.count( QStringLiteral( "->clone()" ) ) ) );
    const int guard = header.indexOf( QStringLiteral( "#if QT_VERSION >= QT_VERSION_CHECK( 6, 0, 0 )" ) );
    const int clone = header.indexOf( QStringLiteral( "->clone()" ) );
    const int otherwise = header.indexOf( QStringLiteral( "#else" ), guard );
    ASSERT_TRUE( guard >= 0 && guard < clone && clone < otherwise );
    ASSERT_TRUE( look_assist_pump::kWorkerRouteAvailable == ( QT_VERSION >= QT_VERSION_CHECK( 6, 0, 0 ) ) );
}

// Adversary A1 on bc612c7c (r4): a resize is not user input, so a pump turn delivers it. Curves and HueVsDiagram wrote their
// active curve into the live processing object on every resize (processingSetHueVsCurves clears its used flag first) while the
// worker read that object. A resize now only redraws. The class: every platform/qt widget whose resizeEvent shares a file with
// a processingSet call is one of these two, and MainWindow's own resize is held for the session instead.
TEST(LookAssistAnalysisPumpWiring, ACurveWidgetResizeOnlyRedrawsAndNeverWritesTheProcessingObject)
{
    const QString qtPath = repo_file_path( QStringLiteral( "platform/qt" ) );
    const QDir qtDir( qtPath );
    ASSERT_TRUE( !qtPath.isEmpty() && qtDir.exists() );
    int widgets = 0;
    for( const QString &name : qtDir.entryList( QStringList() << QStringLiteral( "*.cpp" ), QDir::Files, QDir::Name ) )
    {
        if( name == QStringLiteral( "MainWindow.cpp" ) ) continue;
        QFile file( qtDir.filePath( name ) );
        ASSERT_TRUE( file.open( QIODevice::ReadOnly | QIODevice::Text ) );
        QTextStream in( &file );
        const QString source = in.readAll();
        if( !source.contains( QStringLiteral( "::resizeEvent(" ) ) || !source.contains( QStringLiteral( "processingSet" ) ) ) continue;
        ++widgets;
        ASSERT_TRUE( name == QStringLiteral( "Curves.cpp" ) || name == QStringLiteral( "HueVsDiagram.cpp" ) );
        const QString className = name.left( name.size() - 4 );
        const QString resize = functionBody( source, QStringLiteral( "void %1::resizeEvent(" ).arg( className ) );
        ASSERT_TRUE( !resize.isEmpty() );
        ASSERT_EQ( 1, static_cast<int>( resize.count( QStringLiteral( "paintElement();" ) ) ) );
        const int on = resize.indexOf( QStringLiteral( "m_drawOnly = true;" ) );
        const int paint = resize.indexOf( QStringLiteral( "paintElement();" ) );
        const int off = resize.indexOf( QStringLiteral( "m_drawOnly = false;" ) );
        ASSERT_TRUE( on >= 0 && on < paint && paint < off );
        // paintLine's one write of the processing object is closed while drawing only.
        ASSERT_EQ( 0, static_cast<int>( source.count( QStringLiteral( "if( active || m_LoadAll )" ) ) ) );
        ASSERT_EQ( 1, static_cast<int>( source.count( QStringLiteral( "if( !m_drawOnly && ( active || m_LoadAll ) )" ) ) ) );
    }
    ASSERT_EQ( 2, widgets );
    // MainWindow's resize waits for the landing.
    const QString mainResize = functionBody( mainWindowSource(), QStringLiteral( "void MainWindow::resizeEvent(" ) );
    // PLAYER-FULLSCREEN-KEEPS-PLAYING-1: the session check is one input of resize_playback_policy::decide, whose
    // HoldForLookAssist case holds the resize ahead of every other case (Play included) and of the redraw.
    const int decide = mainResize.indexOf( QStringLiteral( "resize_playback_policy::decide( m_inOpeningProcess, m_lookAssistPump.sessionOpen()," ) );
    const int held = mainResize.indexOf( QStringLiteral( "case resize_playback_policy::Action::HoldForLookAssist:" ) );
    ASSERT_TRUE( decide >= 0 );
    ASSERT_TRUE( held > decide );
    ASSERT_TRUE( held < mainResize.indexOf( QStringLiteral( "m_lookAssistPump.hold(" ) ) );
    ASSERT_TRUE( held < mainResize.indexOf( QStringLiteral( "drawFrame();" ) ) );
}

// Hazard 5: a close that reaches the window during the analysis waits for the landing and does not wait on the barrier.
TEST(LookAssistAnalysisPumpWiring, CloseEventHoldsTheCloseUntilLanding)
{
    const QString body = functionBody( mainWindowSource(), QStringLiteral( "void MainWindow::closeEvent(" ) );
    const int guard = body.indexOf( QStringLiteral( "m_lookAssistPump.sessionOpen()" ) );
    ASSERT_TRUE( guard >= 0 );
    const int held = body.indexOf( QStringLiteral( "m_lookAssistPump.hold( [this]() { close(); } );" ), guard );
    ASSERT_TRUE( held > guard );
    const int ignored = body.indexOf( QStringLiteral( "event->ignore();" ), guard );
    ASSERT_TRUE( ignored > guard );
    // Nothing of the teardown comes before the guard.
    ASSERT_TRUE( !body.left( guard ).contains( QStringLiteral( "freeActiveMlvObjectAfterLifecycleBarrier" ) ) );
}

// The design: the render inside each wrapped callback runs on the worker. The dormant async route's own worker is not touched.
TEST(LookAssistAnalysisPumpWiring, EachRendererOfTheAnalysisIsWrapped)
{
    const QString source = mainWindowSource();
    ASSERT_TRUE( source.contains( QStringLiteral( "wbRequest.renderBalance = renderOnAnalysisWorker(" ) ) );
    ASSERT_TRUE( source.contains( QStringLiteral( "windowLitRequest.renderBalance = renderOnAnalysisWorker(" ) ) );
    ASSERT_TRUE( source.contains( QStringLiteral( "windowLitRequest.renderDisplayBalance = renderOnAnalysisWorker(" ) ) );
    const QString apply = functionBody( source, QStringLiteral( "void MainWindow::applyLookAssistToReceipt(" ) );
    ASSERT_TRUE( !apply.isEmpty() );
    // Every heavy primitive named in the apply sits inside a pump call: its line follows an opening of one.
    const char *const primitives[] = {
        "get_area_average_downscale_raw_thumnail( m_pMlvObject,",
        "ReceiptApplier::lookAssistDisplayMeter(",
        "findMlvWhiteBalanceAtAnalysisLevels( m_pMlvObject,",
    };
    for( const char *primitive : primitives )
    {
        const int at = apply.indexOf( QString::fromLatin1( primitive ) );
        ASSERT_TRUE( at > 0 );
        const int pumpCall = apply.lastIndexOf( QStringLiteral( "m_lookAssistPump.call(" ), at );
        ASSERT_TRUE( pumpCall >= 0 );
        ASSERT_TRUE( at - pumpCall < 160 );
    }
}
