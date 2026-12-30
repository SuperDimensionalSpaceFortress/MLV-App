// ASYNC-UPDATER-1138-1: the startup update check finishes on the event loop, so its prompt could open on top of the Transcode
// and Import dialog and keep that dialog's result waiting. MainWindow cannot be built headless, so the hold is driven here
// with callbacks that append to a list, and its use is pinned in MainWindow.cpp.
#include "../common/minitest.h"
#include "../common/repo_paths.h"

#include "../../platform/qt/LookAssistAnalysisPump.h"
#include "../../platform/qt/ModalPromptHold.h"
#include "../../platform/qt/PromptGates.h"
#include "../../platform/qt/Updater/StartupUpdateCheck.h"

#include <QFile>
#include <QString>
#include <QTextStream>

#include <algorithm>
#include <deque>
#include <functional>
#include <iostream>
#include <string>
#include <vector>

namespace
{

using Order = std::vector<std::string>;

QString sourceText( const QString &relativePath )
{
    const QString path = repo_file_path( relativePath );
    QFile file( path );
    if( path.isEmpty() || !file.open( QIODevice::ReadOnly | QIODevice::Text ) ) return QString();
    QTextStream in( &file );
    return in.readAll();
}

// The function whose definition starts at the signature, to its closing brace at column 0.
QString functionText( const QString &source, const QString &signature )
{
    const int at = source.indexOf( signature );
    if( at < 0 ) return QString();
    const int end = source.indexOf( QStringLiteral( "\n}\n" ), at );
    return end > at ? source.mid( at, end - at ) : QString();
}

void runAll( const std::vector<std::function<void()>> &held )
{
    for( const auto &work : held ) work();
}

// The gates as MainWindow uses them, with the real analysis pump and stand-ins for a running export and an open modal
// dialog. The test opens and closes them; work that the analysis held comes back on a later turn, as MainWindow posts it,
// and a timer fires when the test says so.
struct TwoGates
{
    explicit TwoGates( look_assist_pump::AnalysisWorker *analysisWorker ) : worker( analysisWorker ) {}

    void openDialog() { dialogs.begin(); ++openDialogs; }
    void closeDialog() { --openDialogs; runAll( dialogs.end() ); }
    void openAnalysis() { analysis.beginSession( worker ); }
    void closeAnalysis()
    {
        ++analysisCloses;
        for( const auto &work : analysis.endSession() ) posted.push_back( work );
    }
    void turn()
    {
        if( posted.empty() ) return;
        const std::function<void()> work = posted.front();
        posted.pop_front();
        ++turns;
        work();
    }
    void fireTimer()
    {
        if( timers.empty() ) return;
        const std::function<void()> wake = timers.front();
        timers.pop_front();
        wake();
    }
    // E: an export, M: a modal dialog, D: the Transcode dialog's hold, S: an analysis.
    void begin( char kind )
    {
        if( kind == 'E' ) ++exports;
        else if( kind == 'M' ) ++modals;
        else if( kind == 'D' ) openDialog();
        else openAnalysis();
    }
    void end( char kind )
    {
        if( kind == 'E' ) --exports;
        else if( kind == 'M' ) --modals;
        else if( kind == 'D' ) closeDialog();
        else closeAnalysis();
    }
    // The work gives up and says so in a message box, whose event loop runs what is waiting there.
    void abort( char kind )
    {
        ++modals;
        fireTimer(); turn();
        end( kind );
        fireTimer(); turn();
        --modals;
    }
    bool bothOpen() const { return openDialogs == 0 && !analysis.sessionOpen() && exports == 0 && modals == 0; }
    void arrive( const std::string &name )
    {
        prompts.run( [this, name]() {
            if( !bothOpen() ) ranBehindAGate = true;
            ran.push_back( name );
        } );
    }
    void openEverything()
    {
        while( openDialogs > 0 ) closeDialog();
        if( analysis.sessionOpen() ) closeAnalysis();
        for( int i = 0; i < 8 && !posted.empty(); ++i ) turn();
    }

    look_assist_pump::AnalysisWorker *worker;
    ModalPromptHold dialogs;
    look_assist_pump::AnalysisPump analysis;
    PromptGates<look_assist_pump::AnalysisPump> prompts{ dialogs, analysis,
        [this]() { return exports > 0 || modals > 0; },
        [this]( int, std::function<void()> wake ) { timers.push_back( std::move( wake ) ); } };
    std::deque<std::function<void()>> posted;
    std::deque<std::function<void()>> timers;
    int exports = 0;
    int modals = 0;
    Order ran;
    int openDialogs = 0;
    int analysisCloses = 0;
    int turns = 0;
    bool ranBehindAGate = false;
};

// D and d open and close a dialog, S and s an analysis, T is one turn of the event loop, 1 and 2 are the work arriving.
// Returns what went wrong, or nothing.
std::string faultOf( const std::string &steps, look_assist_pump::AnalysisWorker *worker )
{
    TwoGates gates( worker );
    Order arrived;
    for( const char step : steps )
    {
        switch( step )
        {
        case 'D': gates.openDialog(); break;
        case 'd': gates.closeDialog(); break;
        case 'S': gates.openAnalysis(); break;
        case 's': gates.closeAnalysis(); break;
        case 'T': gates.turn(); break;
        default:
            arrived.push_back( std::string( 1, step ) );
            gates.arrive( arrived.back() );
        }
        if( gates.bothOpen() && gates.posted.empty() && gates.ran != arrived ) return "work stayed behind two open gates";
    }
    gates.openEverything();
    if( gates.ranBehindAGate ) return "work ran behind a closed gate";
    if( !gates.posted.empty() ) return "work never settled";
    if( gates.ran != arrived ) return gates.ran.size() == arrived.size() ? "arrival order lost" : "not run exactly once";
    if( gates.turns > gates.analysisCloses ) return "woken more often than the analysis ended";
    return std::string();
}

// Every order of the steps up to the given length: at most two dialogs in each other, one analysis, two pieces of work.
void collectOrders( const std::string &steps, size_t length, int dialogs, bool analysis, int works, std::vector<std::string> &out )
{
    if( works > 0 ) out.push_back( steps );
    if( steps.size() == length ) return;
    if( dialogs < 2 ) collectOrders( steps + 'D', length, dialogs + 1, analysis, works, out );
    if( dialogs > 0 ) collectOrders( steps + 'd', length, dialogs - 1, analysis, works, out );
    collectOrders( steps + ( analysis ? 's' : 'S' ), length, dialogs, !analysis, works, out );
    if( !steps.empty() ) collectOrders( steps + 'T', length, dialogs, analysis, works, out );
    if( works < 2 ) collectOrders( steps + ( works == 0 ? '1' : '2' ), length, dialogs, analysis, works + 1, out );
}

// Two pieces of running work, each begun (A, B) and then ended (a, b) or aborted (x, y); two results (1, 2) and one manual
// check that drops what waits (C). Every order of all of it.
void collectOverlaps( const std::string &steps, char first, char second, int results, bool checked, std::vector<std::string> &out )
{
    if( first == 'x' && second == 'y' && results == 2 && checked ) { out.push_back( steps ); return; }
    if( first == 0 ) collectOverlaps( steps + 'A', 'A', second, results, checked, out );
    if( first == 'A' ) for( const char over : { 'a', 'x' } ) collectOverlaps( steps + over, 'x', second, results, checked, out );
    if( second == 0 ) collectOverlaps( steps + 'B', first, 'B', results, checked, out );
    if( second == 'B' ) for( const char over : { 'b', 'y' } ) collectOverlaps( steps + over, first, 'y', results, checked, out );
    if( results < 2 ) collectOverlaps( steps + ( results == 0 ? '1' : '2' ), first, second, results + 1, checked, out );
    if( !checked ) collectOverlaps( steps + 'C', first, second, results, true, out );
}

// The event loop turns after the steps that turnAfter names, one bit each. Returns what went wrong, or nothing.
std::string overlapFaultOf( const std::string &steps, unsigned turnAfter, char kindA, char kindB, look_assist_pump::AnalysisWorker *worker )
{
    TwoGates gates( worker );
    StartupUpdateCheck startup;
    startup.schedule();
    Order live;   // arrived and not dropped
    const auto settled = [&gates]() { return gates.posted.empty() && gates.timers.empty(); };
    for( size_t i = 0; i < steps.size(); ++i )
    {
        switch( steps[i] )
        {
        case 'A': gates.begin( kindA ); break;
        case 'a': gates.end( kindA ); break;
        case 'x': gates.abort( kindA ); break;
        case 'B': gates.begin( kindB ); break;
        case 'b': gates.end( kindB ); break;
        case 'y': gates.abort( kindB ); break;
        case 'C':
            live = gates.ran;
            startup.dialogOpened();
            startup.dialogClosed( false );
            break;
        default:
        {
            const std::string name( 1, steps[i] );
            const quint64 ticket = startup.ticket();
            live.push_back( name );
            gates.prompts.run( [&gates, &startup, name, ticket]() {
                if( !startup.mayRun( ticket ) ) return;
                if( !gates.bothOpen() ) gates.ranBehindAGate = true;
                gates.ran.push_back( name );
            } );
        }
        }
        if( turnAfter & ( 1u << i ) ) { gates.fireTimer(); gates.turn(); }
        if( gates.ranBehindAGate ) return "a result was delivered into running work";
        if( gates.timers.size() > 1 ) return "more than one timer";
        if( gates.bothOpen() && settled() && gates.ran != live ) return "a result was lost";
    }
    for( int i = 0; i < 8 && !settled(); ++i ) { gates.fireTimer(); gates.turn(); }
    if( !settled() ) return "a timer went on with nothing running";
    if( gates.ran != live ) return "not delivered exactly once, or after a cancel";
    return std::string();
}

// MainWindow's flags as its busy rule reads them, and the two places that set them in the event loop: the pump of an import
// and the close event. Each moment at which that loop runs is a point. The results arrive at the points that the test
// names, and the timers that are set fire at the points that it names.
struct WindowStandIn
{
    void point()
    {
        const int here = points++;
        if( timersAt & ( 1u << here ) ) fireTimers();
        for( size_t i = 0; i < arriveAt.size(); ++i )
        {
            if( arriveAt[i] != here ) continue;
            const std::string name = std::to_string( i );
            prompts.run( [this, name]() {
                if( work > 0 ) shownInWork = true;
                shown.push_back( name );
            } );
        }
    }
    void fireTimers()
    {
        std::deque<std::function<void()>> due;
        due.swap( timers );
        for( const auto &wake : due ) wake();
    }

    // An import of some files. Like openMlvSet() it sets the opening flag and clears it at its end; like the FileOpen event
    // for one clip it does not touch it. The next import starts from the pump of the first file.
    void import( const std::vector<bool> &setsFlag, size_t level, int files )
    {
        ++work;
        if( setsFlag[level] ) opening = true;
        for( int file = 0; file < files; ++file )
        {
            pumpInsideWork( pumping, [&]() {
                point();
                if( file > 0 || level + 1 == setsFlag.size() ) return;
                import( setsFlag, level + 1, files );
                point();
            } );
        }
        if( setsFlag[level] ) opening = false;
        --work;
    }

    // closeEvent() with the stop of an audio clip and, where the way out needs it, the question about the session. K: held
    // back for an analysis, C: cancelled in the question, S: the save was aborted, G: the window goes.
    void close( char wayOut )
    {
        QEvent event( QEvent::Close );
        ++work;
        {
            const ClosingHold hold( closing, event );
            if( wayOut == 'K' ) event.ignore();
            else
            {
                point();
                modal = true;
                point();
                modal = false;
                if( wayOut != 'G' ) event.ignore();
                else point();   // qApp->quit() sends events too
            }
        }
        // The window that goes never comes back to work.
        if( wayOut != 'G' ) --work;
    }

    void settle() { for( int i = 0; i < 4; ++i ) fireTimers(); }

    std::vector<int> arriveAt;
    unsigned timersAt = 0;
    int points = 0;
    int work = 0;
    bool opening = false;
    bool pumping = false;
    bool closing = false;
    bool modal = false;
    bool shownInWork = false;
    Order shown;
    std::deque<std::function<void()>> timers;
    ModalPromptHold dialogs;
    look_assist_pump::AnalysisPump analysis;
    PromptGates<look_assist_pump::AnalysisPump> prompts{ dialogs, analysis,
        [this]() { return opening || pumping || closing || modal; },
        [this]( int, std::function<void()> wake ) { timers.push_back( std::move( wake ) ); } };
};

// The timers fire at no point, at every point, or at one of them.
std::vector<unsigned> timerChoices( int points )
{
    std::vector<unsigned> choices{ 0u, ~0u };
    for( int i = 0; i < points; ++i ) choices.push_back( 1u << i );
    return choices;
}

} // namespace

TEST(ModalPromptHold, APromptThatArrivesDuringTheDialogRunsAfterTheImport)
{
    ModalPromptHold hold;
    Order order;
    hold.begin();
    hold.runOrHold( [&order]() { order.push_back( "prompt" ); } );
    order.push_back( "dialog closed" );
    order.push_back( "import" );
    runAll( hold.end() );
    ASSERT_TRUE( order == ( Order{ "dialog closed", "import", "prompt" } ) );
}

TEST(ModalPromptHold, WithNoDialogOpenThePromptRunsAtOnce)
{
    ModalPromptHold hold;
    Order order;
    hold.runOrHold( [&order]() { order.push_back( "prompt" ); } );
    order.push_back( "next" );
    ASSERT_TRUE( order == ( Order{ "prompt", "next" } ) );
    ASSERT_TRUE( hold.end().empty() );
}

TEST(ModalPromptHold, HeldWorkKeepsItsOrderAndRunsOnce)
{
    ModalPromptHold hold;
    Order order;
    hold.begin();
    hold.runOrHold( [&order]() { order.push_back( "first" ); } );
    hold.runOrHold( [&order]() { order.push_back( "second" ); } );
    ASSERT_TRUE( order.empty() );
    // Work that comes back to the hold while the held work runs is not held again: the dialog is gone.
    hold.runOrHold( [&order, &hold]() { hold.runOrHold( [&order]() { order.push_back( "third" ); } ); } );
    runAll( hold.end() );
    ASSERT_TRUE( order == ( Order{ "first", "second", "third" } ) );
    ASSERT_TRUE( hold.end().empty() );

    // A second dialog holds again.
    hold.begin();
    hold.runOrHold( [&order]() { order.push_back( "fourth" ); } );
    ASSERT_EQ( order.size(), static_cast<size_t>( 3 ) );
    runAll( hold.end() );
    ASSERT_EQ( order.size(), static_cast<size_t>( 4 ) );
}

TEST(ModalPromptHold, HeldWorkReadsItsConditionsWhenItRuns)
{
    ModalPromptHold hold;
    Order order;
    int generation = 0;
    const int captured = generation;
    hold.begin();
    hold.runOrHold( [&order, &generation, captured]() {
        if( captured != generation ) return;
        order.push_back( "prompt" );
    } );
    ++generation;
    runAll( hold.end() );
    ASSERT_TRUE( order.empty() );
}

// A second Transcode and Import can start from the event pump of the first one's import, and end before it.
TEST(ModalPromptHold, ASecondDialogThatEndsFirstDoesNotReleaseTheFirstOnesWork)
{
    ModalPromptHold hold;
    Order order;
    hold.begin();
    hold.runOrHold( [&order]() { order.push_back( "prompt" ); } );
    hold.begin();
    runAll( hold.end() );
    order.push_back( "second closed" );
    hold.runOrHold( [&order]() { order.push_back( "late prompt" ); } );
    order.push_back( "first imported" );
    runAll( hold.end() );
    ASSERT_TRUE( order == ( Order{ "second closed", "first imported", "prompt", "late prompt" } ) );
    ASSERT_TRUE( hold.end().empty() );
}

TEST(ModalPromptHold, ThreeDialogsInEachOtherReleaseOnlyAtTheOutermostEnd)
{
    ModalPromptHold hold;
    Order order;
    for( const char *name : { "first", "second", "third" } )
    {
        hold.begin();
        hold.runOrHold( [&order, name]() { order.push_back( name ); } );
    }
    runAll( hold.end() );
    ASSERT_TRUE( order.empty() );
    runAll( hold.end() );
    ASSERT_TRUE( order.empty() );
    runAll( hold.end() );
    ASSERT_TRUE( order == ( Order{ "first", "second", "third" } ) );
}

TEST(ModalPromptHold, AnEndWithoutABeginLeavesTheNextHoldWhole)
{
    ModalPromptHold hold;
    Order order;
    ASSERT_TRUE( hold.end().empty() );
    ASSERT_TRUE( hold.end().empty() );
    hold.begin();
    hold.runOrHold( [&order]() { order.push_back( "prompt" ); } );
    ASSERT_TRUE( order.empty() );
    runAll( hold.end() );
    ASSERT_TRUE( order == ( Order{ "prompt" } ) );
}

// The result waits for the analysis. The analysis ends, and the dialog opens before the result comes back.
TEST(PromptGates, WorkThatWaitedForTheAnalysisStillWaitsForADialogOpenedSince)
{
    look_assist_pump::AnalysisWorker worker;
    TwoGates gates( &worker );
    gates.openAnalysis();
    gates.arrive( "prompt" );
    gates.closeAnalysis();
    gates.openDialog();
    gates.turn();
    ASSERT_TRUE( gates.ran.empty() );
    gates.closeDialog();
    ASSERT_TRUE( gates.ran == ( Order{ "prompt" } ) );
}

TEST(PromptGates, WorkRunsOnceInArrivalOrderAndOnlyWithBothGatesOpenInEveryOrder)
{
    look_assist_pump::AnalysisWorker worker;
    std::vector<std::string> orders;
    collectOrders( std::string(), 8, 0, false, 0, orders );
    size_t faults = 0;
    std::string first;
    for( const std::string &steps : orders )
    {
        const std::string fault = faultOf( steps, &worker );
        if( fault.empty() ) continue;
        if( ++faults == 1 ) first = steps + ": " + fault;
    }
    std::cout << "[prompt-gates] orders=" << orders.size() << " faults=" << faults << " first=" << first << "\n";
    ASSERT_TRUE( orders.size() > 1000 );
    ASSERT_TRUE( first.empty() );
}

TEST(PromptGates, AResultIsDeliveredOnceAndNeverIntoRunningWorkInEveryOrderOfTwoPiecesOfWork)
{
    look_assist_pump::AnalysisWorker worker;
    std::vector<std::string> orders;
    collectOverlaps( std::string(), 0, 0, 0, false, orders );
    size_t runs = 0, faults = 0;
    std::string first;
    for( const char kindA : { 'E', 'M', 'D', 'S' } )
    {
        for( const char kindB : { 'E', 'M', 'D', 'S' } )
        {
            if( kindA == 'S' && kindB == 'S' ) continue;   // one analysis at a time
            for( const std::string &steps : orders )
            {
                // The event loop turns after no step, after every step, or after one of them.
                std::vector<unsigned> turns{ 0u, ~0u };
                for( size_t i = 0; i < steps.size(); ++i ) turns.push_back( 1u << i );
                for( const unsigned turnAfter : turns )
                {
                    ++runs;
                    const std::string fault = overlapFaultOf( steps, turnAfter, kindA, kindB, &worker );
                    if( fault.empty() ) continue;
                    if( ++faults == 1 ) first = std::string{ kindA, kindB, ' ' } + steps + " turns " + std::to_string( turnAfter ) + ": " + fault;
                }
            }
        }
    }
    std::cout << "[prompt-gates] overlaps=" << orders.size() << " runs=" << runs << " faults=" << faults << " first=" << first << "\n";
    ASSERT_TRUE( orders.size() > 2000 );
    ASSERT_TRUE( first.empty() );
}

// A virtual clock. The result arrives and the work ends at every distance from each other, on both sides of the interval.
TEST(PromptGates, AResultComesWithinOneIntervalAfterTheEndOfTheWork)
{
    using Gates = PromptGates<look_assist_pump::AnalysisPump>;
    const int interval = Gates::kRecheckMs;
    int points = 0;
    for( const int arrival : { 0, 1, 100, interval - 1, interval, interval + 1, 3 * interval } )
    {
        for( int end = 0; end <= 6 * interval; ++end )
        {
            int now = arrival;
            int looks = 0;
            std::vector<int> delivered;
            std::deque<std::pair<int, std::function<void()>>> timers;
            ModalPromptHold dialogs;
            look_assist_pump::AnalysisPump analysis;
            Gates prompts( dialogs, analysis,
                           [&]() { ++looks; return now < end; },
                           [&]( int ms, std::function<void()> wake ) { timers.emplace_back( now + ms, std::move( wake ) ); } );
            prompts.run( [&]() { delivered.push_back( now ); } );
            while( !timers.empty() && looks < 100 )
            {
                const auto timer = timers.front();
                timers.pop_front();
                now = timer.first;
                timer.second();
            }
            ++points;
            const int earliest = std::max( arrival, end );
            ASSERT_EQ( delivered.size(), static_cast<size_t>( 1 ) );
            ASSERT_TRUE( delivered.front() >= earliest );
            ASSERT_TRUE( delivered.front() == arrival || delivered.front() < end + interval );
            // One look for each interval that the work goes on: the cost grows with the wait and no faster.
            ASSERT_TRUE( looks <= 1 + ( earliest - arrival + interval - 1 ) / interval );
        }
    }
    std::cout << "[prompt-gates] interval points=" << points << "\n";
}

// A prompt keeps an event loop of its own. What arrives meanwhile waits for it, or the two would be stacked.
TEST(PromptGates, WorkThatArrivesWhileAPromptIsUpRunsAfterIt)
{
    look_assist_pump::AnalysisWorker worker;
    TwoGates gates( &worker );
    gates.prompts.run( [&gates]() {
        gates.ran.push_back( "first opens" );
        gates.arrive( "second" );
        gates.ran.push_back( "first closes" );
    } );
    ASSERT_TRUE( gates.ran == ( Order{ "first opens", "first closes", "second" } ) );
}

TEST(PromptGates, AnEmptyCallbackIsRefusedAndTheNextWorkStillRuns)
{
    look_assist_pump::AnalysisWorker worker;
    TwoGates gates( &worker );
    try { gates.prompts.run( std::function<void()>{} ); }
    catch( const std::bad_function_call & ) {}
    gates.arrive( "prompt" );
    ASSERT_TRUE( gates.ran == ( Order{ "prompt" } ) );
}

// One to three imports in each other, each with or without the opening flag of its own, one to three files each, and two
// results at every pair of points: at the start of a pump, inside the import that starts there, after that one has ended,
// in the next pump, and after everything.
TEST(PromptGates, AResultThatArrivesInAnyImportIsShownOnceAfterTheOutermostImport)
{
    int runs = 0, faults = 0;
    int faultsWithFlag = 0;   // the outermost import had set the opening flag, and one inside it cleared it
    std::string first;
    for( size_t depth = 1; depth <= 3; ++depth )
    {
        for( unsigned flags = 0; flags < ( 1u << depth ); ++flags )
        {
            std::vector<bool> setsFlag;
            for( size_t i = 0; i < depth; ++i ) setsFlag.push_back( ( flags >> i ) & 1u );
            for( int files = 1; files <= 3; ++files )
            {
                WindowStandIn dry;
                dry.import( setsFlag, 0, files );
                const int points = dry.points;
                for( int one = 0; one <= points; ++one ) for( int two = one; two <= points; ++two )
                {
                    for( const unsigned timersAt : timerChoices( points + 1 ) )
                    {
                        WindowStandIn window;
                        window.arriveAt = { one, two };
                        window.timersAt = timersAt;
                        window.import( setsFlag, 0, files );
                        const bool heldBack = window.shown.empty();
                        window.point();   // the event loop after the import
                        window.settle();
                        ++runs;
                        const bool good = heldBack && !window.shownInWork && window.shown == ( Order{ "0", "1" } )
                                       && window.timers.empty() && !window.pumping;
                        if( good ) continue;
                        if( setsFlag[0] ) ++faultsWithFlag;
                        if( ++faults == 1 ) first = "depth " + std::to_string( depth ) + " flags " + std::to_string( flags ) + " files "
                            + std::to_string( files ) + " arrive " + std::to_string( one ) + "," + std::to_string( two );
                    }
                }
            }
        }
    }
    std::cout << "[prompt-gates] imports runs=" << runs << " faults=" << faults << " with the flag set=" << faultsWithFlag << " first=" << first << "\n";
    ASSERT_TRUE( runs > 10000 );
    ASSERT_EQ( faults, 0 );
}

// One or two closes, with and without a turn of the event loop between them. The result arrives at every point.
TEST(PromptGates, AResultThatArrivesInACloseIsShownOnceAfterACancelAndNeverWhenTheWindowGoes)
{
    int runs = 0, faults = 0;
    std::string first;
    for( const std::string &ways : std::vector<std::string>{ "K", "C", "S", "G", "KC", "KG", "CK", "CC", "CS", "CG", "SC", "SG" } )
    {
        for( const bool turnBetween : { false, true } )
        {
            const auto drive = [&]( WindowStandIn &window ) {
                for( size_t i = 0; i < ways.size(); ++i )
                {
                    if( i > 0 && turnBetween ) window.settle();
                    window.close( ways[i] );
                }
                // The event loop goes on for a moment, also when the window goes.
                window.point();
                window.settle();
            };
            WindowStandIn dry;
            drive( dry );
            for( int arrival = 0; arrival < dry.points; ++arrival )
            {
                for( const unsigned timersAt : timerChoices( dry.points ) )
                {
                    WindowStandIn window;
                    window.arriveAt = { arrival };
                    window.timersAt = timersAt;
                    drive( window );
                    ++runs;
                    // Three points in a close that goes through and one after it; two in a cancelled one.
                    const bool goes = ways.back() == 'G';
                    const bool inTheLastClose = arrival >= dry.points - 4;
                    const bool wanted = !goes || ( turnBetween && !inTheLastClose );
                    const bool good = !window.shownInWork && window.shown == ( wanted ? Order{ "0" } : Order{} )
                                   && window.closing == goes && ( goes || window.timers.empty() );
                    if( good ) continue;
                    if( ++faults == 1 ) first = ways + ( turnBetween ? " turn" : "" ) + " arrive " + std::to_string( arrival );
                }
            }
        }
    }
    std::cout << "[prompt-gates] closes runs=" << runs << " faults=" << faults << " first=" << first << "\n";
    ASSERT_TRUE( runs > 100 );
    ASSERT_EQ( faults, 0 );
}

TEST(ModalPromptHoldWiring, TheTranscodeDialogHoldsPromptsUntilItsFilesAreImported)
{
    const QString body = functionText( sourceText( QStringLiteral( "platform/qt/MainWindow.cpp" ) ),
                                       QStringLiteral( "void MainWindow::on_actionTranscodeAndImport_triggered(" ) );
    ASSERT_TRUE( !body.isEmpty() );
    const int begin = body.indexOf( QStringLiteral( "m_modalPromptHold.begin();" ) );
    // The release is a scope guard, so it runs after the last statement and on every other way out.
    const int guard = body.indexOf( QStringLiteral( "qScopeGuard(" ) );
    const int release = body.indexOf( QStringLiteral( "for( const auto &work : m_modalPromptHold.end() ) work();" ) );
    const int exec = body.indexOf( QStringLiteral( "pTranscode->exec();" ) );
    const int import = body.indexOf( QStringLiteral( "openMlvSet( list );" ) );
    ASSERT_TRUE( begin >= 0 && guard > begin && release > guard && exec > release && import > exec );
}

TEST(ModalPromptHoldWiring, TheWholeUpdateCompletionGoesThroughBothGates)
{
    const QString body = functionText( sourceText( QStringLiteral( "platform/qt/MainWindow.cpp" ) ),
                                       QStringLiteral( "void MainWindow::updateCheck(" ) );
    ASSERT_TRUE( !body.isEmpty() );
    const int completion = body.indexOf( QStringLiteral( "&Updater::checkFinished" ) );
    ASSERT_TRUE( completion >= 0 );
    const int gates = body.indexOf( QStringLiteral( "m_promptGates.run(" ), completion );
    // The conditions come before the checker is taken: a result that is out of date must not take a newer check's checker.
    const int conditions = body.indexOf( QStringLiteral( "if( !m_startupCheck.mayRun( ticket ) ) return;" ), gates );
    const int taken = body.indexOf( QStringLiteral( "m_pUpdateChecker = nullptr;" ), completion );
    const int focusPixels = body.indexOf( QStringLiteral( "checkFocusPixelUpdate();" ), completion );
    ASSERT_TRUE( gates > completion && conditions > gates && taken > conditions && focusPixels > taken );
}

TEST(ModalPromptHoldWiring, TheGatesAskAboutAllRunningWorkAndTheFocusPixelCheckWaitsToo)
{
    const QString source = sourceText( QStringLiteral( "platform/qt/MainWindow.cpp" ) );
    const QString rule = functionText( source, QStringLiteral( "bool MainWindow::automaticPromptWouldInterrupt(" ) );
    for( const char *work : { "m_exportInProgress", "m_inOpeningProcess", "m_workPumping", "m_closing", "!isEnabled()", "QApplication::activeModalWidget()",
                              "QApplication::activePopupWidget()", "QThread::currentThread()->loopLevel() > 1" } )
        ASSERT_TRUE( rule.contains( QString::fromLatin1( work ) ) );
    ASSERT_FALSE( rule.contains( QStringLiteral( "&& " ) ) );
    ASSERT_FALSE( rule.contains( QStringLiteral( "//" ) ) );
    const QString header = sourceText( QStringLiteral( "platform/qt/MainWindow.h" ) );
    ASSERT_TRUE( header.contains( QStringLiteral( "[this]() { return automaticPromptWouldInterrupt(); }," ) ) );
    ASSERT_TRUE( header.contains( QStringLiteral( "{ QTimer::singleShot( ms, this, std::move( wake ) ); }" ) ) );
    // After an automatic result the check waits and a manual check drops it; after a manual check it runs at once.
    const QString shared = functionText( source, QStringLiteral( "void MainWindow::showUpdateDialog(" ) );
    ASSERT_TRUE( shared.contains( QStringLiteral( "if( found.empty() ) checkFocusPixelUpdate();" ) ) );
    ASSERT_TRUE( shared.contains( QStringLiteral( "else m_promptGates.run( [this, ticket]() { if( ticket == m_startupCheck.ticket() ) checkFocusPixelUpdate(); } );" ) ) );
}

// The hold is around the pump itself, so no caller has to remember it: the pump is the argument of the hold, and neither
// function has a second one.
TEST(ModalPromptHoldWiring, ThePumpOfAnImportAndOfAReplacedClipRunInsideTheHold)
{
    const QString source = sourceText( QStringLiteral( "platform/qt/MainWindow.cpp" ) );
    const QString held = QStringLiteral( "pumpInsideWork( m_workPumping, []() { qApp->processEvents(" );
    for( const char *function : { "ClipInformation *MainWindow::addFileToSession(", "void MainWindow::clearPresentationForClipOpen(" } )
    {
        const QString body = functionText( source, QString::fromLatin1( function ) );
        ASSERT_EQ( static_cast<int>( body.count( held ) ), 1 );
        ASSERT_EQ( static_cast<int>( body.count( QStringLiteral( "processEvents" ) ) ), 1 );
    }
    // Two holds and the rule. Nothing else sets or clears it.
    ASSERT_EQ( static_cast<int>( source.count( QStringLiteral( "m_workPumping" ) ) ), 3 );
}

TEST(ModalPromptHoldWiring, TheWholeCloseEventIsHeld)
{
    const QString source = sourceText( QStringLiteral( "platform/qt/MainWindow.cpp" ) );
    const QString body = functionText( source, QStringLiteral( "void MainWindow::closeEvent(" ) );
    const int hold = body.indexOf( QStringLiteral( "\n    const ClosingHold closing( m_closing, *event );\n" ) );
    ASSERT_TRUE( hold >= 0 );
    // It is the first statement and stands in the function's own block, so it lives through every way out.
    const QString before = body.left( hold );
    ASSERT_EQ( static_cast<int>( before.count( QLatin1Char( '{' ) ) ), 1 );
    ASSERT_FALSE( before.contains( QLatin1Char( ';' ) ) );
    ASSERT_TRUE( body.indexOf( QStringLiteral( "on_actionPlay_triggered( false );" ) ) > hold );
    // The hold and the rule. Nothing else sets or clears it.
    ASSERT_EQ( static_cast<int>( source.count( QStringLiteral( "m_closing" ) ) ), 2 );
}

TEST(ModalPromptHoldWiring, OnlyACheckThatSucceededRecordsTheDayAndAFailedOneLeavesTheStartupCheckArmed)
{
    const QString source = sourceText( QStringLiteral( "platform/qt/MainWindow.cpp" ) );
    // One place writes the day, and it writes the day it is given: the clock can have passed midnight since the answer.
    ASSERT_EQ( static_cast<int>( source.count( QStringLiteral( "setValue( \"lastUpdateCheck\"" ) ) ), 1 );
    const QString record = functionText( source, QStringLiteral( "static void recordUpdateCheck( const QDate &day )" ) );
    // Only over a day it may replace, which is the rule that test_updater_async.cpp drives. The stored day is read in a
    // statement of its own, before today's date is taken: two arguments of one call have no order.
    const int stored = record.indexOf( QStringLiteral( "const QString recorded = set.value( \"lastUpdateCheck\" ).toString();" ) );
    const int replaced = record.indexOf( QStringLiteral( "if( StartupUpdateCheck::recordsDay( day, recorded, QDate::currentDate() ) )" ) );
    const int written = record.indexOf( QStringLiteral( "set.setValue( \"lastUpdateCheck\", day.toString() );" ) );
    ASSERT_TRUE( stored >= 0 && replaced > stored && written > replaced );

    const QString shared = functionText( source, QStringLiteral( "void MainWindow::showUpdateDialog(" ) );
    const int opened = shared.indexOf( QStringLiteral( "m_startupCheck.dialogOpened();" ) );
    const int exec = shared.indexOf( QStringLiteral( "dialog.exec();" ) );
    const int recorded = shared.indexOf( QStringLiteral( "if( m_startupCheck.dialogClosed( dialog.checkSucceeded() ) ) recordUpdateCheck( dialog.answeredOn() );" ) );
    const int focusPixels = shared.indexOf( QStringLiteral( "checkFocusPixelUpdate();" ) );
    const int rearmed = shared.indexOf( QStringLiteral( "if( m_startupCheck.owed() ) armStartupUpdateCheck();" ) );
    ASSERT_TRUE( opened >= 0 && exec > opened && recorded > exec && focusPixels > recorded && rearmed > focusPixels );

    // Recorded before any prompt: a check made while one is up can be a day newer, and must not be overwritten.
    const QString automatic = functionText( source, QStringLiteral( "void MainWindow::updateCheck(" ) );
    const int day = automatic.indexOf( QStringLiteral( "const QDate day = checker ? checker->answeredOn() : QDate();" ) );
    const int answered = automatic.indexOf( QStringLiteral( "if( m_startupCheck.answered( success ) ) recordUpdateCheck( day );" ) );
    const int prompted = automatic.indexOf( QStringLiteral( "if( available ) showUpdateDialog( found, downloadUrl );" ) );
    ASSERT_TRUE( day >= 0 && answered > day && prompted > answered );

    const QString armed = functionText( source, QStringLiteral( "void MainWindow::armStartupUpdateCheck(" ) );
    ASSERT_TRUE( armed.contains( QStringLiteral( "if( m_startupCheck.mayRun( ticket ) ) updateCheck();" ) ) );
}

// GUI-SMOKE-SKIPS-UPDATE-CHECK-1: StartupUpdateCheck::atLaunch is driven in test_updater_async.cpp. Here: MainWindow
// asks it, with what main() set up, and nothing else arms a check at a start.
TEST(ModalPromptHoldWiring, OnlyTheLaunchDecisionArmsTheStartupCheckAndAnAutomatedRunSaysSoInTheLog)
{
    const QString source = sourceText( QStringLiteral( "platform/qt/MainWindow.cpp" ) );
    ASSERT_EQ( static_cast<int>( source.count( QStringLiteral( "m_startupCheck.atLaunch( StartupUpdateCheck::automatedRun( automation_settings::isolated() )," ) ) ), 1 );
    ASSERT_EQ( static_cast<int>( source.count( QStringLiteral( "m_startupCheck.schedule(" ) ) ), 0 );
    // The launch, and the dialog that superseded a check still owed.
    ASSERT_EQ( static_cast<int>( source.count( QStringLiteral( "armStartupUpdateCheck();" ) ) ), 2 );
    ASSERT_TRUE( source.contains( QStringLiteral( "if( launch == StartupUpdateCheck::Launch::Due ) armStartupUpdateCheck();" ) ) );
    // As at a start before this card, the stored day is read before today's date is taken. Both in one argument list have
    // no order, and a read that runs past midnight would then be compared with yesterday.
    const int stored = source.indexOf( QStringLiteral( "const QString recorded = set.value( \"lastUpdateCheck\", QString( \"\" ) ).toString();" ) );
    const int asked = source.indexOf( QStringLiteral( "recorded, QDate::currentDate() );" ), stored );
    ASSERT_TRUE( stored >= 0 && asked > stored );
    ASSERT_TRUE( source.contains( QStringLiteral( "if( launch == StartupUpdateCheck::Launch::AutomatedRun )\n        qInfo().noquote() << \"startup_update_check.skipped reason=automated_run\";" ) ) );
    // The menu's check does not ask what kind of run this is.
    for( const char *function : { "void MainWindow::on_actionCheckForUpdates_triggered(", "void MainWindow::showUpdateDialog(" } )
    {
        const QString body = functionText( source, QString::fromLatin1( function ) );
        ASSERT_TRUE( !body.isEmpty() );
        ASSERT_FALSE( body.contains( QStringLiteral( "isolated" ) ) );
        ASSERT_FALSE( body.contains( QStringLiteral( "isAutomationPlaybackSession" ) ) );
    }
}

// The runs a script starts, as main() names them. Each gets the run-scoped store, which is what atLaunch reads.
TEST(ModalPromptHoldWiring, EveryRunThatAScriptStartsIsMarkedBeforeTheWindowIsBuilt)
{
    const QString source = sourceText( QStringLiteral( "platform/qt/main.cpp" ) );
    const QString body = functionText( source, QStringLiteral( "int main(int argc, char *argv[])" ) );
    ASSERT_TRUE( !body.isEmpty() );
    for( const char *run : { "hasPlaybackProfileFlag(argc, argv) || hasGuiPlaybackSmokeFlag(argc, argv)", "|| hasReceiptParityFlag(argc, argv)",
                             "qEnvironmentVariableIntValue(\"MLVAPP_AUTOPLAY_SECONDS\") > 0;", "qEnvironmentVariable(\"MLVAPP_AUTO_SESSION_SMOKE_DIR\")" } )
        ASSERT_TRUE( body.contains( QString::fromLatin1( run ) ) );
    const int marked = body.indexOf( QStringLiteral( "if (automationRun || autoSessionSmoke)" ) );
    const int isolated = body.indexOf( QStringLiteral( "automation_settings::isolate(" ) );
    ASSERT_TRUE( marked >= 0 && isolated > marked && body.indexOf( QStringLiteral( "MainWindow w(argc, argv);" ) ) > isolated );

    // The parity word is read before the application takes its options, and handed over only on the way to the ordinary
    // window: after every mode has returned, before that window is built.
    const int firstRead = body.indexOf( QStringLiteral( "const bool parityWordBeforeQt = hasReceiptParityFlag(argc, argv);" ) );
    const int application = body.indexOf( QStringLiteral( "MyApplication a(argc, argv);" ) );
    const int parityRun = body.indexOf( QStringLiteral( "return runReceiptParity(a);" ) );
    const int handedOver = body.indexOf( QStringLiteral( "StartupUpdateCheck::beforeOrdinaryWindow(parityWordBeforeQt," ) );
    ASSERT_TRUE( firstRead >= 0 && application > firstRead );
    ASSERT_TRUE( parityRun > application && handedOver > parityRun );
    // The mode itself is dispatched on what Qt left, not on the first read.
    const int dispatch = body.indexOf( QStringLiteral( "if (hasReceiptParityFlag(argc, argv))" ), application );
    ASSERT_TRUE( dispatch > application && parityRun > dispatch );
    ASSERT_TRUE( body.indexOf( QStringLiteral( "MainWindow w(argc, argv);" ) ) > handedOver );
}

TEST(ModalPromptHoldWiring, TheStartupResultIsHandedToTheUpdateDialog)
{
    const QString source = sourceText( QStringLiteral( "platform/qt/MainWindow.cpp" ) );
    const QString automatic = functionText( source, QStringLiteral( "void MainWindow::updateCheck(" ) );
    ASSERT_TRUE( automatic.contains( QStringLiteral( "if( available ) showUpdateDialog( found, downloadUrl );" ) ) );
    // The menu entry has no result to hand over: its dialog makes its own request.
    const QString manual = functionText( source, QStringLiteral( "void MainWindow::on_actionCheckForUpdates_triggered(" ) );
    ASSERT_TRUE( manual.contains( QStringLiteral( "showUpdateDialog( Updater::ChangeLog(), QString() );" ) ) );
    const QString shared = functionText( source, QStringLiteral( "void MainWindow::showUpdateDialog(" ) );
    const int handed = shared.indexOf( QStringLiteral( "dialog.setFinishedResult( found, downloadUrl );" ) );
    const int exec = shared.indexOf( QStringLiteral( "dialog.exec();" ) );
    ASSERT_TRUE( handed >= 0 && exec > handed );
    // The dialog gives the result to its own checker, which is what test_updater_async.cpp drives.
    ASSERT_TRUE( sourceText( QStringLiteral( "platform/qt/Updater/updaterUI/cupdaterdialog.cpp" ) )
                     .contains( QStringLiteral( "_updater.setFinishedResult( found, downloadUrl );" ) ) );
}
