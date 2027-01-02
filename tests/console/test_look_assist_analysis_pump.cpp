// LOOK-ASSIST-CLIP-OPEN-GUI-BLOCK-1: the helper that runs Look Assist's heavy calls on a worker while the GUI thread
// pumps. MainWindow cannot be built headless, so the helper is tested directly and the sites a pump turn could reach are
// pinned in MainWindow.cpp. The pixels are tested by tests/pipeline/test_look_assist_analysis_thread_identity.cpp.
#include "../common/minitest.h"
#include "../common/repo_paths.h"

#include "../../platform/qt/LookAssistAnalysisPump.h"
#include "../../platform/qt/LookAssistLifecyclePolicy.h"
#include "../../platform/qt/ReceiptParityPaths.h"
#include "../../platform/qt/ReceiptSettings.h"
#include "../../src/batch/LookAssistAnalysis.h"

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
#include <memory>
#include <new>
#include <string>
#include <thread>
#include <QSemaphore>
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

// The cleanup of an analysis on its own thread, as the window runs it: the thread has queued it and is held before it counts itself out.
// The work here waits for that count like the drain of the window does, up to an outer limit of 5 s, so a window that waits shows it.
TEST(LookAssistAnalysisPump, AQueuedCleanupWaitsForTheThreadAndTheWindowDoesNot)
{
    QObject window;
    AnalysisPump pump;
    std::atomic<int> counted{ 1 };
    QSemaphore queued, mayEnd;
    int ran = 0, countedAtTheWork = 0, lost = 0;
    const auto busy = [&counted]() { return counted.load() > 0; };
    const auto work = [&]()
    {
        ++ran;
        countedAtTheWork = counted.load();
        for( int i = 0; i < 5000 && counted.load() > 0; ++i ) sleepMs( 1 );
    };
    const auto noMemory = [&lost]() { ++lost; };
    std::thread analysis( [&]()
    {
        QMetaObject::invokeMethod( &window, [&]() { pump.runWhenIdle( &window, busy, work, noMemory ); }, Qt::QueuedConnection );
        queued.release();
        mayEnd.tryAcquire( 1, 20000 );
        counted.fetch_sub( 1 );
    } );
    const bool posted = queued.tryAcquire( 1, 5000 );
    QElapsedTimer clock;
    clock.start();
    for( int i = 0; i < 20; ++i )
    {
        QCoreApplication::processEvents();
        sleepMs( 2 );
    }
    const qint64 whileHeldMs = clock.elapsed();
    const int ranWhileHeld = ran;
    mayEnd.release();
    clock.start();
    while( !ran && clock.elapsed() < 10000 ) QCoreApplication::processEvents( QEventLoop::AllEvents, 10 );
    analysis.join();
    ASSERT_TRUE( posted );
    ASSERT_EQ( 0, ranWhileHeld );
    ASSERT_TRUE( whileHeldMs < 4000 );
    ASSERT_EQ( 1, ran );
    ASSERT_EQ( 0, countedAtTheWork );
    ASSERT_EQ( 0, lost );
}

// The thread ends after the k-th question, for k on both sides of one turn and up to 25 turns later. The work runs once, at the first
// question that finds no thread, and nothing is asked after that.
TEST(LookAssistAnalysisPump, AQueuedCleanupRunsOnceAtTheFirstQuestionThatFindsNoThread)
{
    for( int k = 0; k <= 25; ++k )
    {
        QObject window;
        AnalysisPump pump;
        int asked = 0, ran = 0, askedAtTheWork = 0, lost = 0;
        pump.runWhenIdle( &window, [&]() { return ++asked <= k; }, [&]() { ++ran; askedAtTheWork = asked; }, [&]() { ++lost; } );
        ASSERT_EQ( k == 0 ? 1 : 0, ran );   // never in the call itself as long as a thread is counted
        QElapsedTimer clock;
        clock.start();
        while( !ran && clock.elapsed() < 10000 ) QCoreApplication::processEvents( QEventLoop::AllEvents, 10 );
        sleepMs( 2 * AnalysisPump::kTurnWaitMs );
        QCoreApplication::processEvents();
        ASSERT_EQ( 1, ran );
        ASSERT_EQ( k + 1, askedAtTheWork );
        ASSERT_EQ( k + 1, asked );
        ASSERT_EQ( 0, lost );
    }
}

// Another analysis can open while the cleanup waits. It waits for the end of that session too, and by itself: the window gives the work
// that a session held out again with memory that it has to find, outside of every guard, so the cleanup is not among that work.
TEST(LookAssistAnalysisPump, AQueuedCleanupIsHeldByASessionThatOpensWhileItWaits)
{
    QObject window;
    AnalysisWorker worker;
    AnalysisPump pump;
    bool busy = true;
    int ran = 0, ranInTheSession = 0;
    pump.runWhenIdle( &window, [&busy]() { return busy; }, [&]() { ++ran; ranInTheSession += pump.sessionOpen(); }, []() {} );
    pump.beginSession( &worker );
    busy = false;
    pump.call( []() { sleepMs( 100 ); } );
    ASSERT_EQ( 0, ran );
    const int held = static_cast<int>( pump.endSession().size() );
    QElapsedTimer clock;
    clock.start();
    while( !ran && clock.elapsed() < 10000 ) QCoreApplication::processEvents( QEventLoop::AllEvents, 10 );
    sleepMs( 2 * AnalysisPump::kTurnWaitMs );
    QCoreApplication::processEvents();
    ASSERT_EQ( 0, held );
    ASSERT_EQ( 1, ran );
    ASSERT_EQ( 0, ranInTheSession );
}

// What a queued delivery throws would go up through the event loop.
TEST(LookAssistAnalysisPump, AQueuedCleanupThatThrowsLetsNothingOut)
{
    QObject window;
    AnalysisPump pump;
    int lost = 0;
    bool escaped = false;
    try { pump.runWhenIdle( &window, []() { return false; }, []() { throw std::bad_alloc(); }, [&lost]() { ++lost; throw std::bad_alloc(); } ); }
    catch( ... ) { escaped = true; }
    ASSERT_FALSE( escaped );
    ASSERT_EQ( 1, lost );
}

namespace
{

// One of the three callables of the cleanup. Once armed, a copy of it is counted and throws, as a copy of a captured string does without
// memory. Moving it is free.
struct CopiesAfterArming
{
    bool armed = false;
    int copies = 0;
};

template <typename Body>
struct CopyFails
{
    CopiesAfterArming *seen;
    Body body;
    CopyFails( CopiesAfterArming *s, Body b ) : seen( s ), body( std::move( b ) ) {}
    CopyFails( const CopyFails &other ) : seen( other.seen ), body( other.body )
    {
        if( !seen || !seen->armed ) return;
        ++seen->copies;
        throw std::bad_alloc();
    }
    CopyFails( CopyFails &&other ) = default;
    auto operator()() const { return body(); }
};

template <typename Body>
CopyFails<Body> copyFails( CopiesAfterArming *seen, Body body ) { return CopyFails<Body>( seen, std::move( body ) ); }

} // namespace

// The timer copied the three callables for each turn, in front of the guard, so a copy that found no memory went up through the event loop.
// Each of the three in turn cannot be copied after the call, for no wait at all and for one to five turns.
TEST(LookAssistAnalysisPump, AQueuedCleanupCopiesNothingForATurn)
{
    for( int which = 0; which < 3; ++which )
    {
        for( int k = 0; k <= 5; ++k )
        {
            QObject window;
            AnalysisPump pump;
            CopiesAfterArming seen;
            int asked = 0, ran = 0, lost = 0;
            bool escaped = false;
            try
            {
                pump.runWhenIdle( &window,
                                  copyFails( which == 0 ? &seen : nullptr, [&]() { return ++asked <= k; } ),
                                  copyFails( which == 1 ? &seen : nullptr, [&]() { ++ran; } ),
                                  copyFails( which == 2 ? &seen : nullptr, [&]() { ++lost; } ) );
                seen.armed = true;
                QElapsedTimer clock;
                clock.start();
                while( !ran && !lost && clock.elapsed() < 10000 ) QCoreApplication::processEvents( QEventLoop::AllEvents, 10 );
            }
            catch( ... ) { escaped = true; }
            ASSERT_FALSE( escaped );
            ASSERT_EQ( 0, seen.copies );
            ASSERT_EQ( 1, ran );
            ASSERT_EQ( 0, lost );
            ASSERT_EQ( k + 1, asked );
        }
    }
}

// The work throws on a later turn: lost runs once after it, and nothing gets out.
TEST(LookAssistAnalysisPump, AQueuedCleanupThatThrowsOnALaterTurnIsLostOnce)
{
    for( int k = 0; k <= 5; ++k )
    {
        QObject window;
        AnalysisPump pump;
        int asked = 0, ran = 0, lost = 0;
        bool escaped = false;
        try
        {
            pump.runWhenIdle( &window, [&]() { return ++asked <= k; }, [&]() { ++ran; throw std::bad_alloc(); }, [&]() { ++lost; } );
            QElapsedTimer clock;
            clock.start();
            while( !lost && clock.elapsed() < 10000 ) QCoreApplication::processEvents( QEventLoop::AllEvents, 10 );
            sleepMs( 2 * AnalysisPump::kTurnWaitMs );
            QCoreApplication::processEvents();
        }
        catch( ... ) { escaped = true; }
        ASSERT_FALSE( escaped );
        ASSERT_EQ( 1, ran );
        ASSERT_EQ( 1, lost );
        ASSERT_EQ( k + 1, asked );
    }
}

// The progress stood behind the settings, so two throws on their way back left it on the screen for good. The full screen has its own
// one, and that stayed on the picture.
TEST(LookAssistAnalysisPump, TheProgressGoesAlsoWhenTheSettingsDoNotGoBack)
{
    for( int throws = 0; throws <= 3; ++throws )
    {
        bool progress = true, overlay = true, escaped = false, back = false;
        int tries = 0, toldAgain = 0;
        try
        {
            look_assist_lifecycle::endAfterAnalysisException( [&]() { progress = false; }, [&]() { overlay = false; }, [&]()
            {
                if( ++tries <= throws ) throw std::bad_alloc();
                back = true;
            }, [&]() { ++toldAgain; if( throws == 3 ) throw std::bad_alloc(); } );
        }
        catch( ... ) { escaped = true; }
        ASSERT_FALSE( escaped );
        ASSERT_FALSE( progress );
        ASSERT_FALSE( overlay );
        ASSERT_EQ( throws < 2, back );
        ASSERT_EQ( throws == 0 ? 1 : 2, tries );
        ASSERT_EQ( throws == 0 ? 0 : 1, toldAgain );
    }
    // And each of the three runs when another one throws.
    const auto tell = []() {};
    bool overlay = true, back = false;
    look_assist_lifecycle::endAfterAnalysisException( []() { throw std::bad_alloc(); }, [&overlay]() { overlay = false; }, [&back]() { back = true; }, tell );
    ASSERT_FALSE( overlay );
    ASSERT_TRUE( back );
    bool progress = true;
    back = false;
    look_assist_lifecycle::endAfterAnalysisException( [&progress]() { progress = false; }, []() { throw std::bad_alloc(); }, [&back]() { back = true; }, tell );
    ASSERT_FALSE( progress );
    ASSERT_TRUE( back );
}

// A slider tells the clip about a value only when the value changes. Three of them go back, and telling the clip throws at every place
// where it can, once and at each pair of two places, also where it is told once more. The clip never ends with another value than its
// slider shows, and every setting is back unless both tries of putting them back threw.
TEST(LookAssistAnalysisPump, TheClipFollowsASliderThatMovedInATryThatThrew)
{
    const int kSettings = 3, kBaseline = 2048, kMoved = 2040;
    const int kPlaces = 2 * kSettings + 2 * kSettings;   // two tries of putting all back, and two of telling each again
    int thrownWhileToldAgain = 0;
    for( int first = 0; first <= kPlaces; ++first )   // 0: nothing throws
    {
        for( int second = first; second <= kPlaces; ++second )   // the same place: only one throw
        {
            std::vector<int> slider( kSettings, kMoved ), clip( kSettings, kMoved );
            int told = 0;
            bool putBack = false;
            const auto tell = [&]( int i )
            {
                ++told;
                if( told == first || told == second ) throw std::bad_alloc();
                clip[i] = slider[i];
            };
            look_assist_lifecycle::putBackWithTwoTries( [&]()
            {
                for( int i = 0; i < kSettings; ++i )
                {
                    if( slider[i] == kBaseline ) continue;
                    slider[i] = kBaseline;
                    tell( i );
                }
                putBack = true;
            }, [&]()
            {
                const int before = told;
                for( int i = 0; i < kSettings; ++i ) look_assist_lifecycle::deliverWithTwoTries( [&]() { tell( i ); } );
                thrownWhileToldAgain += told - before - kSettings;
            } );
            ASSERT_TRUE( putBack || second > first );   // one throw never ends both tries
            for( int i = 0; i < kSettings; ++i )
            {
                ASSERT_EQ( slider[i], clip[i] );
                ASSERT_TRUE( !putBack || clip[i] == kBaseline );
            }
        }
    }
    ASSERT_TRUE( thrownWhileToldAgain > 0 );
}

// The Film curve of a grade that failed goes back to the curve of before. The widget here stands in for Curves: it reads four lines, which
// change together, and then gives each line to its channel of the engine, and every one of these steps can throw. After one throw the
// widget, the engine and the receipt have the old curve.
TEST(LookAssistAnalysisPump, TheCurveOfAFailedGradeGoesBackAfterOneThrow)
{
    struct Widget
    {
        QStringList lines, engine;
        int step = 0, throwAt = 0;   // below 0: always
        void mayThrow() { if( ++step == throwAt || throwAt < 0 ) throw std::bad_alloc(); }
        void setConfiguration( const QString &text )
        {
            const QStringList read = text.split( QLatin1Char( '?' ) );
            QStringList fresh;
            for( int i = 0; i < 4; ++i ) { mayThrow(); fresh << read.value( i ); }
            lines = fresh;
            for( int i = 0; i < 4; ++i ) { mayThrow(); engine[i] = lines[i]; }
        }
    };
    const QString base = ReceiptSettings().gradationCurve();
    using namespace lookassist;
    const QString film = lookAssistFilmGradationCurve( LookAssistScene::Night );
    const QStringList baseLines = base.split( QLatin1Char( '?' ) ).mid( 0, 4 );
    const QStringList filmLines = film.split( QLatin1Char( '?' ) ).mid( 0, 4 );
    ASSERT_TRUE( baseLines.size() == 4 && filmLines.size() == 4 && baseLines != filmLines );
    for( int throwAt = -1; throwAt <= 9; ++throwAt )   // 0 and 9: nothing throws
    {
        ReceiptSettings receipt;
        receipt.setGradationCurve( film );
        receipt.setLookAssistBaselineGradationCurve( base );
        Widget widget;
        widget.lines = widget.engine = filmLines;
        widget.throwAt = throwAt;
        look_assist_lifecycle::putBackWithTwoTries( [&]()
        {
            // As MainWindow::restoreLookAssistBaselineGradationCurve, whose text is compared by TheCurveGoesBackThroughTheHelper.
            if( receipt.lookAssistBaselineGradationCurve().isEmpty() ) return;
            const QString curve = lookAssistGradationCurveAfterFilmRestore( widget.lines.join( QLatin1Char( '?' ) ),
                                                                            receipt.lookAssistBaselineGradationCurve() );
            look_assist_lifecycle::putCurveBack( receipt, curve, [&]( const QString &shown ) { widget.setConfiguration( shown ); } );
        }, []() {} );
        if( throwAt < 0 )
        {
            ASSERT_TRUE( receipt.lookAssistBaselineGradationCurve() == base );   // not back, so what it takes to put it back stays
            continue;
        }
        ASSERT_TRUE( lookAssistIsDefaultGradationCurve( widget.lines.join( QLatin1Char( '?' ) ) ) );
        ASSERT_TRUE( widget.engine == widget.lines );
        ASSERT_TRUE( lookAssistIsDefaultGradationCurve( receipt.gradationCurve() ) );
        ASSERT_TRUE( receipt.lookAssistBaselineGradationCurve().isEmpty() );
    }
}

// A graded thumbnail and its mark, with a throw at each place where one can happen: the mark finds no memory, the picture does not get in,
// and the picture is in but somebody who is told about it throws. Each with and without a mark from before.
TEST(LookAssistAnalysisPump, AThumbnailAndItsMarkGoInTogetherOrNotAtAll)
{
    enum Fault { None, InTheMark, BeforeThePicture, AfterThePicture };
    for( const bool markedBefore : { false, true } )
    {
        for( const Fault fault : { None, InTheMark, BeforeThePicture, AfterThePicture } )
        {
            bool marked = markedBefore, newPicture = false, threw = false;
            try
            {
                look_assist_lifecycle::publishGradedPicture(
                    [&]()
                    {
                        if( marked ) return false;
                        if( fault == InTheMark ) throw std::bad_alloc();
                        marked = true;
                        return true;
                    },
                    [&]()
                    {
                        if( fault == BeforeThePicture ) throw std::bad_alloc();
                        newPicture = true;
                        if( fault == AfterThePicture ) throw std::bad_alloc();
                    },
                    [&]() { return newPicture; },
                    [&]() { marked = false; } );
            }
            catch( const std::bad_alloc & ) { threw = true; }
            const bool in = fault == None || fault == AfterThePicture || ( fault == InTheMark && markedBefore );
            ASSERT_EQ( in, newPicture );
            ASSERT_EQ( in || markedBefore, marked );
            ASSERT_EQ( fault != None && !( fault == InTheMark && markedBefore ), threw );
        }
    }
}

// The settings that an apply moved before its analysis threw, after an edit of something else. Every combination of the values 0 to 3 and
// of an owner: one goes back exactly when the apply moved it, nobody has moved it again and the user does not own it.
TEST(LookAssistAnalysisPump, AMovedSettingGoesBackUnlessItIsTheUsers)
{
    int wentBack = 0;
    for( const bool owned : { false, true } )
        for( int before = 0; before <= 3; ++before )
            for( int left = 0; left <= 3; ++left )
                for( int now = 0; now <= 3; ++now )
                {
                    const bool back = look_assist_lifecycle::movedSettingGoesBack( owned, left, before, now );
                    ASSERT_EQ( !owned && left != before && now == left, back );
                    wentBack += back;
                }
    ASSERT_EQ( 12, wentBack );
    // No value from before, and one that was chosen again since the apply.
    ASSERT_FALSE( look_assist_lifecycle::movedSettingGoesBack( false, 2, -1, 2 ) );
    ASSERT_FALSE( look_assist_lifecycle::movedSettingGoesBack( false, -1, 0, 1 ) );

    int receipt = 0, other = 0;
    look_assist_lifecycle::MovedByApply moved;
    ASSERT_FALSE( moved.isFrom( 0, nullptr, 0 ) );   // no dispatch yet
    moved = { 7, &receipt, 3, 100, 200, 1 };
    ASSERT_TRUE( moved.isFrom( 7, &receipt, 3 ) );
    ASSERT_FALSE( moved.isFrom( 6, &receipt, 3 ) );
    ASSERT_FALSE( moved.isFrom( 7, &other, 3 ) );
    ASSERT_FALSE( moved.isFrom( 7, &receipt, 4 ) );   // the same clip, opened again
}

TEST(LookAssistAnalysisPump, ExpiredWorkDoesNotRunOnEitherRoute)
{
    AnalysisWorker worker;
    AnalysisPump pump;
    int ran = 0;
    using Clock = std::chrono::steady_clock;
    const auto expired = Clock::now();
    ASSERT_FALSE( pump.call( expired, [&]() { ++ran; } ) );
    ASSERT_EQ( 0, ran );
    pump.beginSession( &worker );
    ASSERT_FALSE( pump.call( expired, [&]() { ++ran; } ) );
    ASSERT_EQ( 0, ran );
    ASSERT_TRUE( pump.call( Clock::time_point::max(), [&]() { ++ran; } ) );
    ASSERT_EQ( 1, ran );
    pump.endSession();
}

TEST(LookAssistAnalysisPump, QueuedWorkReturnsAtDeadlineAndNeverTouchesExpiredStack)
{
    using Clock = std::chrono::steady_clock;
    AnalysisWorker worker;
    AnalysisPump pump;
    pump.beginSession( &worker );

    struct Gate
    {
        std::mutex mutex;
        std::condition_variable cv;
        bool entered = false;
        bool release = false;
        bool blockerDone = false;
    };
    const auto gate = std::make_shared<Gate>();
    worker.post( [gate]()
    {
        std::unique_lock<std::mutex> lock( gate->mutex );
        gate->entered = true;
        gate->cv.notify_all();
        // Safety bound keeps RED runs finite if call() ignores `until`.
        gate->cv.wait_for( lock, std::chrono::milliseconds( 1500 ),
                           [&]() { return gate->release; } );
        gate->blockerDone = true;
    } );
    {
        std::unique_lock<std::mutex> lock( gate->mutex );
        ASSERT_TRUE( gate->cv.wait_for( lock, std::chrono::milliseconds( 1000 ),
                                        [&]() { return gate->entered; } ) );
    }

    std::atomic<int> heavyRan{ 0 };
    bool returnedWhileWorkerBlocked = false;
    bool ok = true;
    {
        // Stack-local destination and callable destroyed immediately after call() returns.
        int localCount = 0;
        const std::function<void()> heavy = [&]()
        {
            ++localCount;
            heavyRan.fetch_add( 1, std::memory_order_relaxed );
        };
        ok = pump.call( Clock::now() + std::chrono::milliseconds( 50 ), heavy );
        std::lock_guard<std::mutex> lock( gate->mutex );
        returnedWhileWorkerBlocked = !gate->blockerDone;
    }
    ASSERT_FALSE( ok );
    ASSERT_TRUE( returnedWhileWorkerBlocked );

    {
        std::lock_guard<std::mutex> lock( gate->mutex );
        gate->release = true;
    }
    gate->cv.notify_all();
    // Drain the queued (cancelled) lambda and prove it skipped heavy().
    ASSERT_TRUE( pump.call( Clock::time_point::max(), []() {} ) );
    ASSERT_EQ( 0, heavyRan.load( std::memory_order_relaxed ) );

    // Already-started work must finish before call() returns, keeping caller locals alive.
    std::atomic<bool> startedJobFinished{ false };
    int inFlightLocal = 0;
    const bool lateOk = pump.call( Clock::now() + std::chrono::milliseconds( 30 ), [&]()
    {
        sleepMs( 90 );
        inFlightLocal = 42;
        startedJobFinished.store( true, std::memory_order_release );
    } );
    ASSERT_FALSE( lateOk );
    ASSERT_TRUE( startedJobFinished.load( std::memory_order_acquire ) );
    ASSERT_EQ( 42, inFlightLocal );
    pump.endSession();
}

TEST(LookAssistAnalysisPump, PostStartExpirySkipsHeavyAndDrainUntilZeroBoundProbesOnce)
{
    using Clock = std::chrono::steady_clock;
    AnalysisWorker worker;
    AnalysisPump pump;
    pump.beginSession( &worker );

    // sol r24 A1: simulate worker setting started=true at T-1ms, pausing during
    // OpenMP setup until T+1ms, and resuming past `until`. heavy() must not run.
    const auto deadline = Clock::now() + std::chrono::milliseconds( 20 );
    pump.setBeforeHeavyHookForTest( [deadline]()
    {
        while( Clock::now() < deadline + std::chrono::milliseconds( 5 ) )
            std::this_thread::sleep_for( std::chrono::milliseconds( 1 ) );
    } );
    std::atomic<int> heavyRan{ 0 };
    const bool ok = pump.call( deadline, [&]()
    {
        heavyRan.fetch_add( 1, std::memory_order_relaxed );
    } );
    pump.setBeforeHeavyHookForTest( nullptr );
    ASSERT_FALSE( ok );
    ASSERT_EQ( 0, heavyRan.load( std::memory_order_relaxed ) );

    // sol/fable r24 A2: drainUntil probes idle() once before the bound loop.
    int waited = -1;
    ASSERT_TRUE( pump.drainUntil( []() { return true; }, 0, &waited ) );
    ASSERT_FALSE( pump.drainUntil( []() { return false; }, 0, &waited ) );
    pump.endSession();
}

TEST(LookAssistAnalysisPump, DeadlineAndTurnSliceSweepHoldsInvariants)
{
    using Clock = std::chrono::steady_clock;
    AnalysisWorker worker;
    AnalysisPump pump;
    pump.beginSession( &worker );

    // fable r24 TB-01 sweep 1: worker blocker finishes at T; deadline swept T-10ms..T+10ms in 1ms steps.
    for( int deltaMs = -10; deltaMs <= 10; ++deltaMs )
    {
        const auto releaseAt = Clock::now() + std::chrono::milliseconds( 18 );
        const auto deadline = releaseAt + std::chrono::milliseconds( deltaMs );
        worker.post( [releaseAt]()
        {
            while( Clock::now() < releaseAt )
                std::this_thread::sleep_for( std::chrono::milliseconds( 1 ) );
        } );
        std::atomic<int> ran{ 0 };
        std::atomic<bool> finished{ false };
        int localSentinel = 0;
        const bool ok = pump.call( deadline, [&]()
        {
            localSentinel = 77 + deltaMs;
            ran.fetch_add( 1, std::memory_order_relaxed );
            finished.store( true, std::memory_order_release );
        } );
        const bool ranNow = ran.load( std::memory_order_relaxed ) != 0;
        if( !ranNow )
        {
            ASSERT_FALSE( ok );
            // Drain cancelled queued job before next iteration.
            ASSERT_TRUE( pump.call( Clock::time_point::max(), []() {} ) );
            ASSERT_EQ( 0, ran.load( std::memory_order_relaxed ) );
        }
        else
        {
            ASSERT_TRUE( finished.load( std::memory_order_acquire ) );
            ASSERT_EQ( 77 + deltaMs, localSentinel );
        }
    }

    // fable r24 TB-01 sweep 2: until - now swept 0..8ms across kTurnWaitMs = 4ms.
    for( int budgetMs = 0; budgetMs <= 8; ++budgetMs )
    {
        std::atomic<int> ran{ 0 };
        std::atomic<bool> finished{ false };
        int localSentinel = 0;
        const auto until = Clock::now() + std::chrono::milliseconds( budgetMs );
        const bool ok = pump.call( until, [&]()
        {
            localSentinel = 100 + budgetMs;
            ran.fetch_add( 1, std::memory_order_relaxed );
            finished.store( true, std::memory_order_release );
        } );
        if( !budgetMs )
        {
            ASSERT_FALSE( ok );
            ASSERT_EQ( 0, ran.load( std::memory_order_relaxed ) );
        }
        else if( ran.load( std::memory_order_relaxed ) == 0 )
        {
            ASSERT_FALSE( ok );
            ASSERT_TRUE( pump.call( Clock::time_point::max(), []() {} ) );
            ASSERT_EQ( 0, ran.load( std::memory_order_relaxed ) );
        }
        else
        {
            ASSERT_TRUE( finished.load( std::memory_order_acquire ) );
            ASSERT_EQ( 100 + budgetMs, localSentinel );
        }
    }
    pump.endSession();
}

// LOOK-ASSIST-WORKER-THROW-GUARDS-1: an exception out of a heavy call ended the app: on the worker nothing caught it, and with no
// session it went up the GUI thread. The call now answers false, and the worker goes on.
TEST(LookAssistAnalysisPump, AThrowOnTheWorkerAnswersFalseAndTheSameThreadTakesTheNextCall)
{
    const auto noDeadline =std::chrono::steady_clock::time_point::max();
    AnalysisWorker worker;
    AnalysisPump pump;
    pump.beginSession( &worker );
    std::thread::id before, after;
    ASSERT_TRUE( pump.call( noDeadline,[&]() { before = std::this_thread::get_id(); } ) );
    ASSERT_FALSE( pump.call( noDeadline,[]() { throw std::bad_alloc(); } ) );
    ASSERT_TRUE( pump.call( noDeadline,[&]() { after = std::this_thread::get_id(); } ) );
    pump.endSession();
    ASSERT_TRUE( before != std::this_thread::get_id() );
    ASSERT_TRUE( before == after );
}

TEST(LookAssistAnalysisPump, AThrowWithNoSessionAnswersFalseAndDoesNotLeaveTheCall)
{
    const auto noDeadline =std::chrono::steady_clock::time_point::max();
    AnalysisPump pump;
    ASSERT_FALSE( pump.call( noDeadline,[]() { throw std::bad_alloc(); } ) );
    ASSERT_FALSE( pump.call( noDeadline,[]() { throw 1; } ) );
    ASSERT_TRUE( pump.call( noDeadline,[]() {} ) );
}

TEST(LookAssistAnalysisPump, AThrowBeforeTheHeavyCallAnswersFalseAndTheSameThreadTakesTheNextCall)
{
    const auto noDeadline =std::chrono::steady_clock::time_point::max();
    AnalysisWorker worker;
    AnalysisPump pump;
    pump.beginSession( &worker );
    std::thread::id hookRanOn, after;
    pump.setBeforeHeavyHookForTest( [&]()
    {
        hookRanOn = std::this_thread::get_id();
        throw std::bad_alloc();
    } );
    bool heavyRan = false;
    ASSERT_FALSE( pump.call( noDeadline,[&]() { heavyRan = true; } ) );
    pump.setBeforeHeavyHookForTest( nullptr );
    ASSERT_FALSE( heavyRan );
    ASSERT_TRUE( pump.call( noDeadline,[&]() { after = std::this_thread::get_id(); } ) );
    pump.endSession();
    ASSERT_TRUE( hookRanOn != std::this_thread::get_id() );
    ASSERT_TRUE( hookRanOn == after );
}

#ifdef _OPENMP
TEST(LookAssistAnalysisPump, AThrowLeavesTheWorkerItsOwnThreadCount)
{
    struct Team
    {
        int threads = omp_get_max_threads();
        int dynamic = omp_get_dynamic();
        bool operator==( const Team &o ) const { return threads == o.threads && dynamic == o.dynamic; }
    };
    struct RestoreCaller
    {
        Team team;
        ~RestoreCaller()
        {
            omp_set_num_threads( team.threads );
            omp_set_dynamic( team.dynamic );
        }
    } restoreCaller;

    AnalysisWorker worker;
    AnalysisPump pump;
    // Posted past the pump: what the worker itself is set to, outside every call.
    const auto teamOfTheWorker = [&worker]()
    {
        const auto team = std::make_shared<Team>();
        const auto read = std::make_shared<QSemaphore>();
        worker.post( [team, read]()
        {
            *team = Team();
            read->release();
        } );
        ASSERT_TRUE( read->tryAcquire( 1, 10000 ) );
        return *team;
    };
    const Team before = teamOfTheWorker();
    omp_set_num_threads( before.threads + 1 );
    omp_set_dynamic( !before.dynamic );
    const Team caller;
    ASSERT_FALSE( caller == before );

    pump.beginSession( &worker );
    Team during;
    const bool ok = pump.call( std::chrono::steady_clock::time_point::max(), [&during]()
    {
        during = Team();
        throw std::bad_alloc();
    } );
    pump.endSession();
    ASSERT_FALSE( ok );
    ASSERT_TRUE( during == caller );   // the call did change the worker, so there was something to put back
    ASSERT_TRUE( teamOfTheWorker() == before );
}
#endif

// Every caller that undoes a failed measurement goes by this count, so a budget that ran out must not be in it.
TEST(LookAssistAnalysisPump, AThrowIsCountedOnceAndAnExpiredBudgetIsNot)
{
    using Clock = std::chrono::steady_clock;
    const auto noDeadline =Clock::time_point::max();
    const auto outlast = []( AnalysisPump &pump )
    {
        const auto until = Clock::now() + std::chrono::milliseconds( 20 );
        return pump.call( until, [until]() { while( Clock::now() < until ) {} } );
    };
    AnalysisWorker worker;
    AnalysisPump pump;
    unsigned long long expected = 0;
    ASSERT_EQ( expected, pump.failedCalls() );
    for( const bool session : { false, true } )
    {
        if( session ) pump.beginSession( &worker );
        ASSERT_TRUE( pump.call( noDeadline,[]() {} ) );
        ASSERT_FALSE( pump.call( Clock::now(), []() {} ) );
        ASSERT_FALSE( outlast( pump ) );
        ASSERT_EQ( expected, pump.failedCalls() );
        ASSERT_FALSE( pump.call( noDeadline,[]() { throw std::bad_alloc(); } ) );
        ASSERT_EQ( ++expected, pump.failedCalls() );
        ASSERT_TRUE( pump.call( noDeadline,[]() {} ) );
        ASSERT_EQ( expected, pump.failedCalls() );
    }
    pump.endSession();
    ASSERT_EQ( expected, pump.failedCalls() );
}

// The C caller of the raw decoder catches what the decoder throws. The render that asked has no picture then, or a black one, and some
// callers go on from both. So the call answers for the throw, whatever its render said.
extern "C" void stubDecoderThrew( void );
TEST(LookAssistAnalysisPump, ACallInWhichTheDecoderThrewIsAFailedCall)
{
    const auto noDeadline = std::chrono::steady_clock::time_point::max();
    AnalysisWorker worker;
    for( const bool session : { false, true } )
    {
        AnalysisPump pump;
        if( session ) pump.beginSession( &worker );
        ASSERT_TRUE( pump.call( noDeadline, []() {} ) );
        ASSERT_FALSE( pump.call( noDeadline, []() { stubDecoderThrew(); } ) );
        ASSERT_EQ( 1ull, pump.failedCalls() );
        ASSERT_TRUE( pump.call( noDeadline, []() {} ) );
        if( session ) pump.endSession();
        ASSERT_EQ( 1ull, pump.failedCalls() );
    }
}

TEST(LookAssistAnalysisPump, AnApplyIsUndoneOnlyAfterAThrowWithNoGradeAndNoThreadStillRunning)
{
    for( const bool failed : { false, true } )
        for( const bool landed : { false, true } )
            for( const int inFlight : { 0, 1, 2 } )
                ASSERT_EQ( failed && !landed && inFlight == 0,
                           look_assist_lifecycle::undoAfterAnalysisException( failed, landed, inFlight ) );
}

TEST(LookAssistAnalysisPump, LateIdleIsNeverAccepted)
{
    AnalysisWorker worker;
    AnalysisPump pump;
    pump.beginSession( &worker );
    int waited = 0;
    ASSERT_FALSE( pump.drainUntil( []() {
        std::this_thread::sleep_for( std::chrono::milliseconds( 3 ) );
        return true;
    }, 1, &waited ) );
    ASSERT_FALSE( pump.drainingRender() );
    pump.endSession();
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
    ASSERT_TRUE( route.contains( QStringLiteral( "tr( \"Analyzing Look Assist...\" )" ) ) );
    ASSERT_TRUE( route.contains( QStringLiteral( "updateLookAssistProgress( 5, analyzingMessage )" ) ) );
    ASSERT_TRUE( route.contains( QStringLiteral( "statusBar()->currentMessage() == analyzingMessage" ) ) );
    ASSERT_TRUE( route.contains( QStringLiteral( "m_lookAssistProgressMessage.clear( statusBar() )" ) ) );
    ASSERT_FALSE( route.contains( QStringLiteral( "statusBar()->clearMessage()" ) ) );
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
    ASSERT_TRUE( source.contains( QStringLiteral( "std::function<void()> landAsyncResult = [this, r, dispatchGeneration, receipt, restoreLookAssistSafetyBaseline, workerProcessingSnapshot, workDeadline]() mutable" ) ) );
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
    // The worker's deadline cleanup is a third delivery. It must be held too,
    // and must never clear a different generation or receipt after the hold.
    ASSERT_EQ( 3, static_cast<int>( source.count( QStringLiteral( "QMetaObject::invokeMethod( this," ) ) ) );
    const int expiry = source.indexOf( QStringLiteral( "QMetaObject::invokeMethod( this, [this, dispatchGeneration, receipt, threw]()" ) );
    ASSERT_TRUE( expiry >= 0 );
    const int end = source.indexOf( QStringLiteral( "}, Qt::QueuedConnection );" ), expiry );
    ASSERT_TRUE( end > expiry );
    ASSERT_TRUE( source.mid( expiry, end - expiry ).contains( QStringLiteral( "endAsyncLookAssistWithoutResult( dispatchGeneration, receipt, threw );" ) ) );
    // runWhenIdle keeps it out of an open session, as runOrHold does (AQueuedCleanupIsHeldByASessionThatOpensWhileItWaits).
    const QString cleanup = functionBody( source, QStringLiteral( "void MainWindow::endAsyncLookAssistWithoutResult(" ) );
    const int current = cleanup.indexOf( QStringLiteral( "m_lookAssistAsyncGeneration.load() == generation && m_lookAssistAsyncTarget == receipt;" ) );
    const int hold = cleanup.indexOf( QStringLiteral( "m_lookAssistPump.runWhenIdle( this," ) );
    // The work and the way without memory each ask, and each leaves before it clears the target when the answer is no.
    const QString question = QStringLiteral( "if( !current() )" );
    const QString cleared = QStringLiteral( "m_lookAssistAsyncTarget = nullptr;" );
    const int asked = cleanup.indexOf( question );
    const int clear = cleanup.indexOf( cleared );
    ASSERT_TRUE( current > 0 && hold > current && asked > hold && clear > asked );
    ASSERT_TRUE( cleanup.mid( asked, clear - asked ).simplified().endsWith( QStringLiteral( "return; }" ) ) );
    const int askedLost = cleanup.indexOf( question + QStringLiteral( " return;" ), clear );
    ASSERT_TRUE( askedLost > clear && cleanup.indexOf( cleared, clear + 1 ) > askedLost );
    ASSERT_EQ( 2, static_cast<int>( cleanup.count( question ) ) );
    ASSERT_EQ( 2, static_cast<int>( cleanup.count( cleared ) ) );
    // The async result, the display-meter progress callback (harmless to analysis: only updates
    // the non-modal progress bar / status bar on the GUI thread when meterActive is still true),
    // playbackPrepResultReady -> onPlaybackPrepResultReady (which holds itself),
    // BatchManager::persistFailed -> the batch queue warning (which runs through runOrHold, held), and
    // seedR16AmazeTextureAdmissionIfNeeded -> R16 probe completion (harmless to analysis: updates
    // m_r16AdmissionSeedState, reaps m_r16SeedThread, and refreshes the non-modal quality indicator
    // without mutating MLV/processing state or dispatching frames).
    ASSERT_EQ( 6, static_cast<int>( source.count( QStringLiteral( "Qt::QueuedConnection" ) ) ) );
    const QString batch = source.mid( source.indexOf( QStringLiteral( "&BatchManager::persistFailed" ) ), 900 );
    ASSERT_TRUE( batch.contains( QStringLiteral( "m_lookAssistPump.runOrHold(" ) ) );
    ASSERT_TRUE( batch.indexOf( QStringLiteral( "m_lookAssistPump.runOrHold(" ) ) < batch.indexOf( QStringLiteral( "QMessageBox::warning" ) ) );
    const QString r16Seed = functionBody( source, QStringLiteral( "void MainWindow::seedR16AmazeTextureAdmissionIfNeeded(" ) );
    ASSERT_TRUE( !r16Seed.isEmpty() );
    ASSERT_TRUE( r16Seed.contains( QStringLiteral( "mainWindowCompleteR16AmazeTextureAdmissionSeed(" ) ) );
    ASSERT_TRUE( !r16Seed.contains( QStringLiteral( "QMessageBox" ) ) );
    ASSERT_TRUE( !r16Seed.contains( QStringLiteral( "drawFrame(" ) ) );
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
                            "int MainWindow::openMlv( QString fileName, quint64 nextTicket )", "void MainWindow::deleteFileFromSession( void )",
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
    // an NTFS stream of the clip: creating it would write into the clip, so it is taken before it exists
    ASSERT_TRUE( outputPathTaken( clip + QStringLiteral( ":report" ) ) );
    ASSERT_TRUE( outputPathTaken( QDir::toNativeSeparators( clip ) + QStringLiteral( ":report:$DATA" ) ) );
    ASSERT_TRUE( !receipt_parity::namesAStream( QStringLiteral( "C:report.json" ) ) );
    ASSERT_TRUE( !receipt_parity::namesAStream( d.filePath( QStringLiteral( "report.json" ) ) ) );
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

// r24 (property over generated names; the r22 high-byte oracle, kept for the new rule): every caller hands the C reader the
// path's bytes (UTF-8 on Unix, toLatin1 elsewhere) and the reader's narrow fopen opens them, on Windows in the ANSI code
// page, so it can open another name than the one the caller holds. For every byte 0x80..0xFF the test creates a file
// through that fopen, reads back the name the file system gave it, and that name, as an output, must be taken and must
// not be written over. A byte the C library cannot open is skipped and counted; at least one byte must be checked.
TEST(ReceiptParityOutput, EveryNameTheReaderOpensIsTakenForEveryHighByte)
{
    QTemporaryDir dir;
    ASSERT_TRUE( dir.isValid() );
    const QDir d( dir.path() );
    using receipt_parity::outputPathTaken;
    using receipt_parity::writeNewReport;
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
        FILE *f = std::fopen( inputBytes.constData(), "wb" );
        if( !f )
        {
            ++skipped;
            continue;
        }
        std::fputs( "clip", f );
        std::fclose( f );
        const QStringList entries = d.entryList( QDir::Files | QDir::NoDotAndDotDot, QDir::Name );
        ASSERT_EQ( 1, static_cast<int>( entries.size() ) );
        const QString opened = d.filePath( entries.first() );
        if( !outputPathTaken( opened ) )
            std::fprintf( stderr, "[ReceiptParityOutput] byte 0x%02X: the reader's file is not taken\n", b );
        ASSERT_TRUE( outputPathTaken( opened ) );
        QString error;
        ASSERT_TRUE( !writeNewReport( opened, QByteArray( "report" ), &error ) );
        ASSERT_EQ( std::string( "clip" ), fileBytes( opened ) );
        ASSERT_TRUE( QFile::remove( opened ) );
        ++checked;
    }
    std::fprintf( stderr, "[ReceiptParityOutput] high bytes checked=%d skipped=%d\n", checked, skipped );
    ASSERT_TRUE( checked > 0 );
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
    for( const QString &alias : { clip + QStringLiteral( "." ), clip + QStringLiteral( " " ), clip.toUpper(),
                                  clip + QStringLiteral( ":report" ) } )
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

namespace
{

// The undo of an apply whose measurement threw, in the simplified text of MainWindow.cpp: it follows the apply at the three
// places that own one, before the session ends, never at the nested master pass, and it leaves the clip as not graded.
bool undoIsWired( const QString &source )
{
    const auto between = [&source]( const char *from, const char *to )
    {
        const int begin = source.indexOf( QString::fromLatin1( from ) );
        const int end = begin < 0 ? -1 : source.indexOf( QString::fromLatin1( to ), begin );
        return end > begin ? source.mid( begin, end - begin ) : QString();
    };
    const QString undone = QStringLiteral( "undoLookAssistAfterAnalysisException( receipt );" );
    const QString route = between( "void MainWindow::applyLookAssistFromFrameReady(", "MainWindow::LookAssistApplyTimingScope::LookAssistApplyTimingScope(" );
    const QString routed = QStringLiteral( "prepareBaselineBeforeApply( receipt ); applyLookAssistToReceipt( receipt, analysisFrame ); " ) + undone;
    const int inlineAt = route.indexOf( routed + QStringLiteral( " return; }" ) );
    const int sessionAt = inlineAt < 0 ? -1 : route.indexOf( routed, inlineAt + 1 );
    if( sessionAt < 0 || route.indexOf( QStringLiteral( "m_lookAssistPump.endSession()" ), sessionAt ) < 0 ) return false;
    if( !source.contains( QStringLiteral( "applyLookAssistToReceipt( receipt ); " ) + undone + QStringLiteral( " m_lookAssistApplied.markApplied( receipt );" ) ) ) return false;
    if( source.count( undone ) != 3 ) return false;

    const QString undo = between( "void MainWindow::undoLookAssistAfterAnalysisException(", "void MainWindow::applyLookAssistToReceipt(" );
    // Before the decision, which leaves the sliders alone while a worker still runs: nothing of the abandoned apply is a result.
    const int withdraw = undo.indexOf( QStringLiteral(
        "if( callFailed && !receipt->lookAssistGradeLanded() ) m_lastLookAssistDiagnosticsValid = false;" ) );
    const int decide = undo.indexOf( QStringLiteral( "look_assist_lifecycle::undoAfterAnalysisException( callFailed, "
        "receipt->lookAssistGradeLanded(), m_lookAssistWorkersInFlight.load( std::memory_order_acquire ) ) ) return;" ) );
    // Putting the settings back takes memory, and so does the record. The caller behind it ends the session of the pump, so neither lets
    // an exception out, and both progress displays are gone before.
    const int guarded = undo.indexOf( QStringLiteral( "look_assist_lifecycle::endAfterAnalysisException( [this]() { clearLookAssistProgress(); }, "
        "[this]() { hideAutoPlayNextFullscreenOverlay(); }, [this, receipt]() {" ) );
    const int restore = undo.indexOf( QStringLiteral( "if( !receipt->lookAssistBaselineValid() ) return; restoreLookAssistBaseline( receipt );" ) );
    const int captured = undo.indexOf( QStringLiteral( "look_assist_lifecycle::baselineCaptured( *receipt ); }, [this]() { tellBaselineSettingsAgain(); } );" ) );
    const int log = undo.indexOf( QStringLiteral( "try { logInteractionEvent( QStringLiteral(\"look_assist.apply.skip\"), "
        "QStringLiteral(\"reason=analysis_exception\") ); } catch( ... ) {}" ) );
    return withdraw > 0 && decide > withdraw && guarded > decide && restore > guarded && captured > restore && log > captured;
}

} // namespace

TEST(LookAssistAnalysisPumpWiring, AnApplyWhoseMeasurementThrewIsUndoneAtItsThreeCallers)
{
    const QString source = mainWindowSource().simplified();
    ASSERT_TRUE( undoIsWired( source ) );
    const int undoAt = source.indexOf( QStringLiteral( "void MainWindow::undoLookAssistAfterAnalysisException(" ) );
    for( const char *step : { "m_lastLookAssistDiagnosticsValid = false;", "restoreLookAssistBaseline( receipt );", "look_assist_lifecycle::baselineCaptured( *receipt );", "hideAutoPlayNextFullscreenOverlay();", "clearLookAssistProgress();",
             "tellBaselineSettingsAgain();", "look_assist_lifecycle::endAfterAnalysisException(", "catch( ... ) {}" } )
    {
        QString without = source;
        without.remove( without.indexOf( QString::fromLatin1( step ), undoAt ), static_cast<int>( std::strlen( step ) ) );
        ASSERT_EQ( source.size() - static_cast<int>( std::strlen( step ) ), without.size() );
        ASSERT_FALSE( undoIsWired( without ) );
    }
}

// With Dynamic off, "no answer" keeps the measurement of an earlier picture, and the grade lands on it. That is for a budget that ran
// out. A render that threw is a render that failed, so the exception must not reach the pump.
TEST(LookAssistAnalysisPumpWiring, AThrowInTheMeasurementAfterTheLookIsAFailedRender)
{
    const QString apply = functionBody( mainWindowSource(), QStringLiteral( "void MainWindow::applyLookAssistToReceipt(" ) ).simplified();
    const int measure = apply.indexOf( QStringLiteral( "auto measurePostLook = [&]" ) );
    ASSERT_TRUE( measure > 0 );
    const QString body = apply.mid( measure, apply.indexOf( QStringLiteral( "auto analyzePostAppliedLook = [&]" ), measure ) - measure );
    ASSERT_TRUE( body.contains( QStringLiteral( "bool postRendered = false;" ) ) );
    ASSERT_EQ( 1, static_cast<int>( body.count( QStringLiteral( "m_lookAssistPump.call(" ) ) ) );
    ASSERT_TRUE( body.contains( QStringLiteral( "m_lookAssistPump.call( automatedLookWorkDeadline(), guardedLookAssistSolve( postRendered, [&]()" ) ) );
}

// Most calls end the apply when they have no answer. These three go on without one, so after a throw a grade would land on a
// measurement that was never made: the scene, the white balance, and the search for a brighter frame.
TEST(LookAssistAnalysisPumpWiring, NoGradeLandsAfterAThrowInACallThatTheApplyGoesOnFrom)
{
    const QString apply = functionBody( mainWindowSource(), QStringLiteral( "void MainWindow::applyLookAssistToReceipt(" ) ).simplified();
    ASSERT_TRUE( apply.contains( QStringLiteral(
        "s_lookAssistMasterScenePass ? LookAssistRenderFn() : LookAssistRenderFn( renderProcessed ) ); } if( analysisThrew() ) return;" ) ) );
    const int solved = apply.indexOf( QStringLiteral( "wb = resolveLookAssistWhiteBalance(" ) );
    const int stopped = apply.indexOf( QStringLiteral( "&preset ); } if( analysisThrew() ) return;" ), solved );
    ASSERT_TRUE( solved > 0 && stopped > solved );
    ASSERT_TRUE( stopped < apply.indexOf( QStringLiteral( "if( wb.legacyBalance && !s_lookAssistMasterScenePass )" ) ) );
    // The search answers true after a throw, and each of its callers, the two queued landings as well, returns on true.
    const QString search = functionBody( mainWindowSource(), QStringLiteral( "bool MainWindow::tryRetryLookAssistOnBrighterProcessedFrame(" ) ).simplified();
    const int asked = search.indexOf( QStringLiteral( "const auto failedCallsBefore = m_lookAssistPump.failedCalls(); if( !m_lookAssistPump.call(" ) );
    const int threw = search.indexOf( QStringLiteral( "if( m_lookAssistPump.failedCalls() == failedCallsBefore ) { clearLookAssistProgress(); return false; }" ) );
    ASSERT_TRUE( asked > 0 && threw > asked );
    const int captured = search.indexOf( QStringLiteral( "look_assist_lifecycle::baselineCaptured( *receipt );" ), threw );
    const int answered = search.indexOf( QStringLiteral( "return true; }" ), threw );
    ASSERT_TRUE( captured > threw && answered > captured );
    const QString between = search.mid( threw, answered - threw );
    ASSERT_EQ( between.count( QLatin1Char( '{' ) ), between.count( QLatin1Char( '}' ) ) );   // the answer of that same branch
    ASSERT_EQ( 3, static_cast<int>( apply.count( QStringLiteral( "tryRetryLookAssistOnBrighterProcessedFrame(" ) ) ) );
    ASSERT_EQ( 2, static_cast<int>( apply.count( QStringLiteral(
        "if( tryRetryLookAssistOnBrighterProcessedFrame( activeReceipt, r.analysisFrame ) ) { return; }" ) ) ) );
    ASSERT_EQ( 1, static_cast<int>( apply.count( QStringLiteral(
        "tryRetryLookAssistOnBrighterProcessedFrame( receipt, analysisFrame ) ) { return; }" ) ) ) );
}

// A post-look render that threw leaves no statistics, and with none the safety check can keep the look. So the throw is counted
// where it is caught, also when the budget ran out meanwhile, and nothing lands after one: not the look, not the safety fallback.
TEST(LookAssistAnalysisPumpWiring, NoGradeLandsAfterAPostLookRenderThatThrew)
{
    const QString apply = functionBody( mainWindowSource(), QStringLiteral( "void MainWindow::applyLookAssistToReceipt(" ) ).simplified();
    const int measure = apply.indexOf( QStringLiteral( "auto measurePostLook = [&]" ) );
    const QString body = apply.mid( measure, apply.indexOf( QStringLiteral( "auto analyzePostAppliedLook = [&]" ), measure ) - measure );
    ASSERT_TRUE( body.contains( QStringLiteral( "processingFreeClone( postClone ); postRender = PostRender::Failed; m_lookAssistPump.noteFailedCall(); throw; }" ) ) );
    // The walk, the raw candidates and the flavor ask for the next render without a look at the last one. After a throw there is none.
    const int over = body.indexOf( QStringLiteral( "if( analysisThrew() ) return false;" ) );
    ASSERT_TRUE( over > 0 && over < body.indexOf( QStringLiteral( "postRender = PostRender::Refused;" ) ) );

    ASSERT_EQ( 1, static_cast<int>( apply.count( QStringLiteral( "if( analysisThrew() ) return; bool recoveredFloor = false;" ) ) ) );
    const int guard = apply.indexOf( QStringLiteral(
        "if( analysisThrew() ) return; // both landings are below if( safetyAction == LookAssistSafetyAction::RevertBaseline )" ) );
    const int landed = apply.indexOf( QStringLiteral( "receipt->setLookAssistGradeLanded( true );" ), guard );
    ASSERT_TRUE( guard > measure && landed > guard );
    ASSERT_EQ( 2, static_cast<int>( apply.mid( guard ).count( QStringLiteral( "receipt->setLookAssistGradeLanded( true );" ) ) ) );
    // After the last measurement and before both: none is asked for between the check and the second landing.
    const int second = apply.indexOf( QStringLiteral( "receipt->setLookAssistGradeLanded( true );" ), landed + 1 );
    ASSERT_FALSE( apply.mid( guard, second - guard ).contains( QStringLiteral( "analyzePostAppliedLook()" ) ) );
    ASSERT_FALSE( apply.mid( guard, second - guard ).contains( QStringLiteral( "measurePostLook(" ) ) );
}

// The queued landings publish their diagnostics before that search and do not come past the undo, so the search withdraws them.
TEST(LookAssistAnalysisPumpWiring, ASearchThatThrewWithdrawsTheDiagnosticsOfAQueuedLanding)
{
    const QString search = functionBody( mainWindowSource(), QStringLiteral( "bool MainWindow::tryRetryLookAssistOnBrighterProcessedFrame(" ) ).simplified();
    const int threw = search.indexOf( QStringLiteral( "if( m_lookAssistPump.failedCalls() == failedCallsBefore ) { clearLookAssistProgress(); return false; }" ) );
    const int withdraw = search.indexOf( QStringLiteral( "m_lastLookAssistDiagnosticsValid = false;" ), threw );
    ASSERT_TRUE( threw > 0 && withdraw > threw );
    // The landing put the grade back but not the RAW levels, which the undo of an apply does. So the whole baseline goes back here.
    const int restore = search.indexOf( QStringLiteral( "restoreLookAssistBaseline( receipt );" ), withdraw );
    ASSERT_TRUE( restore > withdraw && restore < search.indexOf( QStringLiteral( "return true; }" ), threw ) );
}

namespace
{

// One record for a search that threw, whoever asked for it, in the simplified text of MainWindow.cpp. The search writes it, and it marks
// the failed call as undone first, so the undo behind the direct caller finds nothing left to do. The queued landings must not take the
// undo instead: the worker counts itself out only after its landing is queued, and the undo writes nothing while one is counted.
bool aSearchThatThrewHasOneRecord( const QString &source )
{
    const int begin = source.indexOf( QStringLiteral( "bool MainWindow::tryRetryLookAssistOnBrighterProcessedFrame(" ) );
    const int threw = source.indexOf( QStringLiteral( "if( m_lookAssistPump.failedCalls() == failedCallsBefore ) { clearLookAssistProgress(); return false; }" ), begin );
    const int ends = source.indexOf( QStringLiteral( "return true; }" ), threw );
    if( begin < 0 || threw < begin || ends < threw ) return false;
    const QString branch = source.mid( threw, ends - threw );
    const QString record = QStringLiteral( "logInteractionEvent( QStringLiteral(\"look_assist.apply.skip\"), QStringLiteral(\"reason=analysis_exception\") );" );
    const int undone = branch.indexOf( QStringLiteral( "m_lookAssistFailedCallsSeen = m_lookAssistPump.failedCalls();" ) );
    // The record takes memory, so it comes last: without any, the settings and the diagnostics are back all the same, as in the undo.
    const int restored = branch.indexOf( QStringLiteral( "look_assist_lifecycle::baselineCaptured( *receipt );" ) );
    // Putting them back takes memory too, and so does the record. The queued callers catch nothing, so neither lets an exception out. And
    // no caller clears the progress after this answer, so it has to go also when the settings do not go back. So has that of the full screen.
    const int guarded = branch.indexOf( QStringLiteral( "look_assist_lifecycle::endAfterAnalysisException( [this]() { clearLookAssistProgress(); }, "
        "[this]() { hideAutoPlayNextFullscreenOverlay(); }, [this, receipt]() { restoreLookAssistBaseline( receipt );" ) );
    if( guarded < 0 || restored < guarded || undone < restored || branch.count( record ) != 1 ) return false;
    if( branch.indexOf( QStringLiteral( "}, [this]() { tellBaselineSettingsAgain(); } ); m_lookAssistFailedCallsSeen = " ) ) < restored ) return false;
    if( branch.indexOf( QStringLiteral( "try { " ) + record + QStringLiteral( " } catch( ... ) {}" ) ) < undone ) return false;
    // The undo asks for a failed call that is not marked, before anything else. It holds the second record, and the third is for a
    // thread that threw, which queues no landing.
    return source.count( record ) == 3 && source.contains( QStringLiteral(
        "const bool callFailed = std::exchange( m_lookAssistFailedCallsSeen, failedCalls ) != failedCalls;" ) );
}

} // namespace

// There is no harness that drives the window, so this reads its text.
TEST(LookAssistAnalysisPumpWiring, ASearchThatThrewWritesOneRecordForEachOfItsThreeCallers)
{
    const QString source = mainWindowSource().simplified();
    ASSERT_TRUE( aSearchThatThrewHasOneRecord( source ) );
    const int search = source.indexOf( QStringLiteral( "bool MainWindow::tryRetryLookAssistOnBrighterProcessedFrame(" ) );
    for( const char *step : { "m_lookAssistFailedCallsSeen = m_lookAssistPump.failedCalls();",
             "look_assist_lifecycle::endAfterAnalysisException(", "tellBaselineSettingsAgain();",
             "logInteractionEvent( QStringLiteral(\"look_assist.apply.skip\"), QStringLiteral(\"reason=analysis_exception\") );" } )
    {
        QString without = source;
        without.remove( without.indexOf( QString::fromLatin1( step ), search ), static_cast<int>( std::strlen( step ) ) );
        ASSERT_EQ( source.size() - static_cast<int>( std::strlen( step ) ), without.size() );
        ASSERT_FALSE( aSearchThatThrewHasOneRecord( without ) );
    }
    // The failed calls count from the start of an apply, so the mark of one search is not taken for the next apply's own failure.
    ASSERT_TRUE( source.contains( QStringLiteral(
        "if( m_lookAssistApplyTimingDepth == 0 ) m_lookAssistFailedCallsSeen = m_lookAssistPump.failedCalls();" ) ) );
}

// The opt-in analysis on its own thread does not run in the pump, so it asks for a throw of the decoder itself, and does so before each
// render and before it delivers. Then nothing lands, the baseline goes back, and there is no automatic retry. The end of the thread
// must not throw either: it is a destructor, so that would end the app with the worker still counted.
TEST(LookAssistAnalysisPumpWiring, AnAnalysisOutsideThePumpAsksWhetherTheDecoderThrew)
{
    const QString apply = functionBody( mainWindowSource(), QStringLiteral( "void MainWindow::applyLookAssistToReceipt(" ) ).simplified();
    const int thread = apply.indexOf( QStringLiteral( "std::thread([this," ) );
    const int made = apply.indexOf( QStringLiteral( "const ReceiptApplier::DecoderThrow decoder;" ), thread );
    const int ends = apply.indexOf( QStringLiteral( "const bool threw = decoder.threw(); if( !threw && std::chrono::steady_clock::now() < workDeadline ) return;" ), made );
    const int cancel = apply.indexOf( QStringLiteral( "auto isCancelled = [this, dispatchGeneration, workDeadline, decoder]() -> bool { return decoder.threw() || " ), ends );
    const int landing = apply.indexOf( QStringLiteral( "std::function<void()> landAsyncResult" ), ends );
    ASSERT_TRUE( thread > 0 && made > thread && ends > made && cancel > ends && landing > cancel );
    ASSERT_TRUE( apply.lastIndexOf( QStringLiteral( "if( isCancelled() ) { return; }" ), landing ) > landing - 400 );
    ASSERT_TRUE( apply.mid( made, ends - made ).contains( QStringLiteral( "try { finish(); } catch( ... ) {}" ) ) );
    ASSERT_TRUE( apply.mid( ends, cancel - ends ).contains( QStringLiteral( "endAsyncLookAssistWithoutResult( dispatchGeneration, receipt, threw );" ) ) );
    const QString finish = functionBody( mainWindowSource(), QStringLiteral( "void MainWindow::endAsyncLookAssistWithoutResult(" ) ).simplified();
    const int marker = finish.indexOf( QStringLiteral( "if( !threw ) m_lookAssistApplied.clearIf( receipt ); else if( " ) );
    const int withdraw = finish.indexOf( QStringLiteral( "m_lastLookAssistDiagnosticsValid = false;" ), marker );
    const int restore = finish.indexOf( QStringLiteral( "restoreLookAssistBaseline( receipt );" ), marker );
    ASSERT_TRUE( marker > 0 && withdraw > marker && restore > withdraw );
}

// The thread of that analysis counts itself out only after it has queued its end, and putting the settings back drains every counted
// thread without a limit. So the window asks first, as the undo of an apply does, and comes back later. This reads the text of the
// window; what runWhenIdle does with the question is run by the rows AQueuedCleanup*.
TEST(LookAssistAnalysisPumpWiring, TheEndOfAnAnalysisThreadIsPutOffWhileOneIsCounted)
{
    const QString finish = functionBody( mainWindowSource(), QStringLiteral( "void MainWindow::endAsyncLookAssistWithoutResult(" ) ).simplified();
    const int later = finish.indexOf( QStringLiteral( "m_lookAssistPump.runWhenIdle( this," ) );
    const int asks = finish.indexOf( QStringLiteral(
        "return threw && ( current() || editedSince() ) && m_lookAssistWorkersInFlight.load( std::memory_order_acquire ) > 0;" ), later );
    const int ends = finish.indexOf( QStringLiteral( "look_assist_lifecycle::endAfterAnalysisException( [this]() { clearLookAssistProgress(); }, "
        "[this]() { hideAutoPlayNextFullscreenOverlay(); }, [this, receipt]() { restoreLookAssistBaseline( receipt );" ), asks );
    ASSERT_TRUE( later > 0 && asks > later && ends > asks );
    ASSERT_EQ( 1, static_cast<int>( finish.count( QStringLiteral( "restoreLookAssistBaseline(" ) ) ) );
    ASSERT_TRUE( finish.indexOf( QStringLiteral( "look_assist_lifecycle::baselineCaptured( *receipt ); }, [this]() { tellBaselineSettingsAgain(); } );" ), ends ) > ends );
    // Without the memory to come back, the clip does not stay in progress.
    const int lost = finish.lastIndexOf( QStringLiteral( "m_lookAssistAsyncTarget = nullptr;" ) );
    ASSERT_TRUE( lost > ends && finish.indexOf( QStringLiteral( "clearLookAssistProgress();" ), lost ) > lost );
    ASSERT_TRUE( finish.indexOf( QStringLiteral( "hideAutoPlayNextFullscreenOverlay();" ), lost ) > lost );
}

// An edit ends the analysis, and its cleanup did nothing after that: the RAW white that the apply had raised stayed. The window cannot be
// built here, so this reads what is recorded at the dispatch, that the cleanup goes on after an edit, and what goes back then. Which of
// the settings that is: AMovedSettingGoesBackUnlessItIsTheUsers.
TEST(LookAssistAnalysisPumpWiring, AnEditDoesNotKeepWhatAFailedApplyHadMoved)
{
    const QString source = mainWindowSource();
    const QString apply = functionBody( source, QStringLiteral( "void MainWindow::applyLookAssistToReceipt(" ) ).simplified();
    const int levels = apply.indexOf( QStringLiteral( "applyRawLevelsAutoFix( receipt );" ) );
    const int chroma = apply.indexOf( QStringLiteral( "toolButtonChromaSmoothChanged(); receipt->setChromaSmooth( 1 );" ), levels );
    const int recorded = apply.indexOf( QStringLiteral( "m_movedByApply = { dispatchGeneration, receipt, m_clipOpenGeneration, "
        "ui->horizontalSliderRawBlack->value(), ui->horizontalSliderRawWhite->value(), toolButtonChromaSmoothCurrentIndex() };" ), chroma );
    ASSERT_TRUE( levels > 0 && chroma > levels && recorded > chroma );
    ASSERT_TRUE( recorded < apply.indexOf( QStringLiteral( "std::thread([this," ) ) );

    const QString finish = functionBody( source, QStringLiteral( "void MainWindow::endAsyncLookAssistWithoutResult(" ) ).simplified();
    ASSERT_TRUE( finish.contains( QStringLiteral( "return m_movedByApply.isFrom( generation, receipt, m_clipOpenGeneration ) && m_fileLoaded "
        "&& SESSION_CLIP_COUNT > 0 && SESSION_ACTIVE_CLIP_ROW >= 0 && receipt == ACTIVE_RECEIPT;" ) ) );
    ASSERT_TRUE( finish.contains( QStringLiteral( "if( !current() ) { if( !threw || !editedSince() ) return; // Two tries, as for the whole baseline. "
        "The second one skips a setting that the first one has moved already. "
        "look_assist_lifecycle::putBackWithTwoTries( [this, receipt]() { putBackSettingsMovedByApply( receipt ); }, "
        "[this]() { tellBaselineSettingsAgain(); } ); return; }" ) ) );

    const QString back = functionBody( source, QStringLiteral( "void MainWindow::putBackSettingsMovedByApply(" ) ).simplified();
    ASSERT_TRUE( back.contains( QStringLiteral( "if( m_slidersDetachedFromReceipt || !receipt->lookAssistBaselineValid() || receipt->lookAssistGradeLanded() ) return;" ) ) );
    ASSERT_TRUE( back.contains( QStringLiteral( "owned.black, m_movedByApply.rawBlack, black, ui->horizontalSliderRawBlack->value() );" ) ) );
    ASSERT_TRUE( back.contains( QStringLiteral( "owned.white, m_movedByApply.rawWhite, white, ui->horizontalSliderRawWhite->value() );" ) ) );
    ASSERT_TRUE( back.contains( QStringLiteral( "setRawLevelSliders( blackBack ? black : -1, whiteBack ? white : -1 );" ) ) );
    ASSERT_TRUE( back.contains( QStringLiteral( "setToolButtonChromaSmooth( chromaSmooth );" ) ) );
    // The edit itself stays: no slider of the grade is touched.
    for( const char *edited : { "setExposure(", "setContrast(", "setTemperature(", "restoreLookAssistBaseline(" } )
        ASSERT_FALSE( back.contains( QString::fromLatin1( edited ) ) );
    // A choice of the chroma smoothing since then is not the apply's any more.
    ASSERT_TRUE( functionBody( source, QStringLiteral( "void MainWindow::toolButtonChromaSmoothChanged(" ) ).contains(
        QStringLiteral( "m_movedByApply.chromaSmooth = -1;" ) ) );
}

// What is told again after a try that threw is everything that goes back. The names come from the text of the two functions that move the
// sliders, so a slider that is added there and not here fails this row.
TEST(LookAssistAnalysisPumpWiring, EverySettingThatGoesBackIsToldAgain)
{
    const QString source = mainWindowSource();
    const QString tell = functionBody( source, QStringLiteral( "void MainWindow::tellBaselineSettingsAgain(" ) ).simplified();
    // The whole body apart from the names, so nothing can stand in front of the loop or of a call.
    const auto withoutNames = []( const QString &body )
    {
        const int from = body.indexOf( QStringLiteral( "{ ui->" ) ), to = body.indexOf( QStringLiteral( " };" ), from );
        return from > 0 && to > from ? body.left( from ) + body.mid( to + 1 ) : QString();
    };
    const QString expected = QStringLiteral( "void MainWindow::tellBaselineSettingsAgain() { "
        "look_assist_lifecycle::ProgrammaticSliderScope sliderScope( m_lookAssistProgrammaticSliderUpdateDepth ); "
        "const std::initializer_list<QAbstractSlider *> sliders = }; for( QAbstractSlider *slider : sliders ) "
        "look_assist_lifecycle::deliverWithTwoTries( [slider]() { emit slider->valueChanged( slider->value() ); } ); "
        "look_assist_lifecycle::deliverWithTwoTries( [this]() { toolButtonChromaSmoothChanged(); } );" );
    ASSERT_TRUE( withoutNames( tell ) == expected );
    ASSERT_FALSE( withoutNames( QString( tell ).replace( QStringLiteral( "for( QAbs" ), QStringLiteral( "if( false ) for( QAbs" ) ) ) == expected );
    int moved = 0;
    for( const char *signature : { "void MainWindow::restoreLookAssistBaseline(", "void MainWindow::setRawLevelSliders(" } )
    {
        const QStringList parts = functionBody( source, QString::fromLatin1( signature ) ).split( QStringLiteral( "->setValue(" ) );
        ASSERT_TRUE( parts.size() > 1 );
        for( int i = 0; i + 1 < parts.size(); ++i )
        {
            const QString name = parts[i].mid( parts[i].lastIndexOf( QStringLiteral( "ui->" ) ) );
            ASSERT_TRUE( name.startsWith( QStringLiteral( "ui->horizontalSlider" ) ) );
            ASSERT_TRUE( tell.contains( name + QLatin1Char( ',' ) ) || tell.contains( name + QStringLiteral( " }" ) ) );
            ++moved;
        }
    }
    ASSERT_EQ( 12, moved );   // eight of the grade, and black and white in both orders
}

// What TheCurveOfAFailedGradeGoesBackAfterOneThrow runs is what the window does.
TEST(LookAssistAnalysisPumpWiring, TheCurveGoesBackThroughTheHelper)
{
    const QString restore = functionBody( mainWindowSource(), QStringLiteral( "void MainWindow::restoreLookAssistBaselineGradationCurve(" ) ).simplified();
    ASSERT_TRUE( restore == QStringLiteral( "void MainWindow::restoreLookAssistBaselineGradationCurve( ReceiptSettings *receipt ) { "
        "if( !receipt || receipt->lookAssistBaselineGradationCurve().isEmpty() ) return; "
        "const QString curve = lookAssistGradationCurveAfterFilmRestore( ui->labelCurves->configuration(), "
        "receipt->lookAssistBaselineGradationCurve() ); "
        "look_assist_lifecycle::putCurveBack( *receipt, curve, [this]( const QString &shown ) { ui->labelCurves->setConfiguration( shown ); } );" ) );
}

// The export of a clip with a moving look measures a curve when its apply left none. An apply that threw is over, so nothing is measured.
TEST(LookAssistAnalysisPumpWiring, AnExportMeasuresNoCurveAfterAnApplyThatThrew)
{
    const QString handler = functionBody( mainWindowSource(), QStringLiteral( "void MainWindow::exportHandler(" ) ).simplified();
    const int before = handler.indexOf( QStringLiteral( "const auto failedCallsBefore = m_lookAssistPump.failedCalls();" ) );
    const int apply = handler.indexOf( QStringLiteral( "setSliders( m_exportQueue.first(), false );" ) );
    const int sampled = handler.indexOf( QStringLiteral(
        "sampledOk = m_lookAssistPump.failedCalls() == failedCallsBefore && ReceiptApplier::sampleDynamicLookAssistCurve(" ) );
    ASSERT_TRUE( before > 0 && apply > before && sampled > apply );
    ASSERT_EQ( 1, static_cast<int>( handler.count( QStringLiteral( "sampleDynamicLookAssistCurve(" ) ) ) );
    // The apply of an export can have measured a curve itself, after its grade landed and not in the pump. A throw in it counts as well.
    const QString landed = functionBody( mainWindowSource(), QStringLiteral( "void MainWindow::applyLookAssistToReceipt(" ) ).simplified();
    // It is called straight from the window's own thread, so an exception of its own code ends in the guard and counts too.
    const int first = landed.indexOf( QStringLiteral( "const ReceiptApplier::DecoderThrow decoder; bool sampledOk = false; "
        "// Not in the pump, so what it throws ends here. const bool ended = look_assist_lifecycle::deliver( [&]() "
        "{ sampledOk = ReceiptApplier::sampleDynamicLookAssistCurve(" ) );
    ASSERT_TRUE( first > 0 );
    ASSERT_TRUE( landed.mid( first, 800 ).contains( QStringLiteral(
        "&& !sampledCurve.isEmpty(); } ); if( !ended || decoder.threw() ) m_lookAssistPump.noteFailedCall();" ) ) );
}

// The picture of a thumbnail can find no memory in the window, and the app goes on now. The clip counts as one with a graded picture
// only when it has it. Qt answers a scaling without memory with an empty picture and throws nothing, so that is asked for before anything
// of the clip changes. The window is not built here, so this reads its text; the order is run by AThumbnailAndItsMarkGoInTogetherOrNotAtAll.
TEST(LookAssistAnalysisPumpWiring, AThumbnailCountsAsGradedOnlyWhenItsPictureIsThere)
{
    const QString source = mainWindowSource().simplified();
    const int landing = source.indexOf( QStringLiteral( "m_sessionThumbnailLookAssistWorker.setCallback(" ) );
    const int landed = source.indexOf( QStringLiteral(
        "if( targetReceipt->lookAssistGradeLanded() ) { m_preGradedThumbnailClips.insert( result.clipPtrKey ); return; }" ), landing );
    const int empty = source.indexOf( QStringLiteral( "if( pic.isNull() ) return;" ), landed );
    const int made = source.indexOf( QStringLiteral( "const QIcon icon( pic );" ), empty );
    const int published = source.indexOf( QStringLiteral( "look_assist_lifecycle::publishGradedPicture(" ), made );
    const int counted = source.indexOf( QStringLiteral( "m_preGradedThumbnailClips.insert( result.clipPtrKey ); return true; }" ), published );
    const int picture = source.indexOf( QStringLiteral( "m_pModel->setData( m_pModel->index( targetRow, 0, QModelIndex() ), icon, Qt::DecorationRole );" ), counted );
    const int shown = source.indexOf( QStringLiteral( "return targetClip->getPreview().cacheKey() == icon.cacheKey();" ), picture );
    const int taken = source.indexOf( QStringLiteral( "m_preGradedThumbnailClips.remove( result.clipPtrKey );" ), shown );
    ASSERT_TRUE( landing > 0 && landed > landing && empty > landed && made > empty && published > made );
    ASSERT_TRUE( counted > published && picture > counted && shown > picture && taken > shown );
    ASSERT_EQ( 2, static_cast<int>( source.count( QStringLiteral( "m_preGradedThumbnailClips.insert(" ) ) ) );
    // Nothing of the clip changes in front of that question.
    ASSERT_FALSE( source.mid( landed, empty - landed ).contains( QStringLiteral( "setData(" ) ) );
}

// On master such a throw ended the app. The export went on instead, wrote a file with the look of the baseline, ran the script and said
// that it was ready. The job fails now, for the throw of its apply and for that of its own curve, before it writes a file. There is no
// harness that drives an export of the window, so this reads its text.
TEST(LookAssistAnalysisPumpWiring, AnExportWhoseMeasurementThrewIsAFailedJob)
{
    const QString handler = functionBody( mainWindowSource(), QStringLiteral( "void MainWindow::exportHandler(" ) ).simplified();
    const int measured = handler.indexOf( QStringLiteral( "const ReceiptApplier::DecoderThrow decoder; bool sampledOk = false; "
        "// Not in the pump, so what it throws ends here. const bool ended = look_assist_lifecycle::deliver( [&]()" ) );
    const int counted = handler.indexOf( QStringLiteral(
        "&& !exportCurve.isEmpty(); } ); if( !ended || decoder.threw() ) m_lookAssistPump.noteFailedCall();" ), measured );
    const int failed = handler.indexOf( QStringLiteral( "if( m_lookAssistPump.failedCalls() != failedCallsBefore ) { m_exportOutcome.jobFailed();" ), counted );
    ASSERT_TRUE( measured > 0 && counted > measured && failed > counted );
    const int over = handler.indexOf( QStringLiteral( "emit exportReady(); return; }" ), failed );
    ASSERT_TRUE( over > failed );
    const QString branch = handler.mid( failed, over - failed );
    ASSERT_TRUE( branch.contains( QStringLiteral( "reason=analysis_exception" ) ) );
    ASSERT_TRUE( branch.contains( QStringLiteral( "was not exported: the Look Assist analysis of the clip failed." ) ) );
    // The record and the message take memory. Each has a guard, so a lost record leaves the message, and the next job has its turn.
    ASSERT_TRUE( branch.contains( QStringLiteral( "look_assist_lifecycle::deliver( [&]() { logInteractionEvent(" ) ) );
    ASSERT_TRUE( branch.contains( QStringLiteral( "look_assist_lifecycle::deliver( [&]() { QMessageBox::warning(" ) ) );
    // No writer starts in front of it. What the end of the batch is then, and that nothing takes the failure back: ExportBatchOutcome.*.
    for( const char *writer : { "startExportCdng(", "startExportAVFoundation(", "startExportMlv(", "startExportPipe(" } )
        ASSERT_TRUE( handler.indexOf( QLatin1String( writer ) ) > over );
}

// The evidence of a rendered export is two lines. The first one was written before the second one was made, so without memory for the
// second a failed analysis had left a record. QString takes its memory inside Qt, where no seam of the test programs reaches it, so this
// reads the text. A reader of the log that refuses the second line still leaves the first one.
TEST(LookAssistAnalysisPumpWiring, TheEvidenceOfABatchAnalysisIsMadeBeforeItIsWritten)
{
    QFile file( repo_file_path( QStringLiteral( "src/batch/ReceiptApplier.cpp" ) ) );
    ASSERT_TRUE( file.open( QIODevice::ReadOnly | QIODevice::Text ) );
    const QString source = QString::fromUtf8( file.readAll() ).simplified();
    const int controls = source.indexOf( QStringLiteral( "controlsLine = QStringLiteral(\"[BATCH] LOOK_ASSIST controls \")" ) );
    const int applied = source.indexOf( QStringLiteral( "const QString appliedLine = QStringLiteral( \"[BATCH] LOOK_ASSIST applied " ), controls );
    const int written = source.indexOf( QStringLiteral(
        "if( !controlsLine.isEmpty() ) BatchLogger::out( controlsLine ); BatchLogger::out( appliedLine ); return true;" ), applied );
    ASSERT_TRUE( controls > 0 && applied > controls && written > applied );
    ASSERT_FALSE( source.mid( controls, written - controls ).contains( QStringLiteral( "BatchLogger::out(" ) ) );
}

// Everything that the white balance still asks for after a throw is refused, so nothing renders for a grade that cannot land. That is
// the solve of the patch and every render, in either order, and the scene's own render too.
TEST(LookAssistAnalysisPumpWiring, NothingIsRenderedForTheSceneOrTheWhiteBalanceAfterAThrow)
{
    const QString apply = functionBody( mainWindowSource(), QStringLiteral( "void MainWindow::applyLookAssistToReceipt(" ) ).simplified();
    const auto refusesBeforeItsCall = [&apply]( const char *begin, const char *refusal )
    {
        const int at = apply.indexOf( QString::fromLatin1( begin ) );
        const int refuses = at < 0 ? -1 : apply.indexOf( QString::fromLatin1( refusal ), at );
        return refuses > at && refuses < apply.indexOf( QStringLiteral( "m_lookAssistPump.call(" ), at );
    };
    ASSERT_TRUE( refusesBeforeItsCall( "auto renderProcessed = [&]", "|| analysisThrew() ) return false;" ) );
    ASSERT_TRUE( refusesBeforeItsCall( "const auto renderOnAnalysisWorker = [this, analysisThrew]", "if( analysisThrew() ) return false;" ) );
    ASSERT_TRUE( refusesBeforeItsCall( "solveSegment( &m_lookAssistApplyTiming.solveMs ); wb = resolveLookAssistWhiteBalance( wbRequest, [&]",
        "if( analysisThrew() ) { if( solvedTemperature ) *solvedTemperature = kLookAssistWhiteBalanceRejectedTemp; return; }" ) );
    // Each renderer that the shared decisions get goes through that check.
    ASSERT_EQ( 4, static_cast<int>( apply.count( QStringLiteral( "= renderOnAnalysisWorker( ReceiptApplier::lookAssist" ) ) ) );
}

// The dump of the final picture measures as well, and it was the last thing before one landing and after the other.
TEST(LookAssistAnalysisPumpWiring, NoGradeLandsAfterAPictureDumpThatThrew)
{
    const QString apply = functionBody( mainWindowSource(), QStringLiteral( "void MainWindow::applyLookAssistToReceipt(" ) ).simplified();
    const QString landing = QStringLiteral( "receipt->setLookAssistGradeLanded( true );" );
    const int guard = apply.indexOf( QStringLiteral( "if( analysisThrew() ) return; // both landings are below" ) );
    const int revert = apply.indexOf( QStringLiteral( "dumpFinalPicture( receipt->exposure(), QStringLiteral(\"revert\") );" ), guard );
    const int revertStops = apply.indexOf( QStringLiteral( "if( analysisThrew() ) return;" ), revert );
    const int revertLands = apply.indexOf( landing, guard );
    ASSERT_TRUE( guard > 0 && revert > guard && revertStops > revert && revertLands > revertStops );
    const int keep = apply.indexOf( QStringLiteral( "dumpFinalPicture( receipt->exposure(), retreatKept" ), revertLands );
    const int keepStops = apply.indexOf( QStringLiteral( "if( analysisThrew() ) return;" ), keep );
    const int keepLands = apply.indexOf( landing, revertLands + 1 );
    ASSERT_TRUE( keep > revertLands && keepStops > keep && keepLands > keepStops );
    ASSERT_EQ( 2, static_cast<int>( apply.count( QStringLiteral( "dumpFinalPicture( receipt->exposure()," ) ) ) );
    // A dump that threw is not followed by another one.
    ASSERT_TRUE( apply.contains( QStringLiteral(
        "auto dumpLivePicture = [&]( const QString &fileName ) -> QString { if( analysisThrew() ) return QString();" ) ) );
    ASSERT_TRUE( apply.contains( QStringLiteral( "for( const QString &state : dumpStates ) { if( analysisThrew() ) break;" ) ) );
}

// The decoder says itself how a first decode went, also after a throw. The window must not answer for it: a claim that it took back
// could belong to a decode that still ran, and then two readers had the frame at once.
TEST(LookAssistAnalysisPumpWiring, TheWindowTakesNoClaimFromAReaderThatStillDecodes)
{
    ASSERT_FALSE( mainWindowSource().contains( QStringLiteral( "MLV_FRAME_HEALTH_" ) ) );
    ASSERT_FALSE( mainWindowSource().contains( QStringLiteral( "->frame_health" ) ) );
}

// The hook of the two batch rows throws in front of the analysis, so they cannot tell whether the analysis is inside the try as well.
TEST(LookAssistAnalysisPumpWiring, TheBatchCatchHoldsTheAnalysisAndTheCurveOfADngClip)
{
    QFile file( repo_file_path( QStringLiteral( "src/batch/BatchRunner.cpp" ) ) );
    ASSERT_TRUE( file.open( QIODevice::ReadOnly | QIODevice::Text ) );
    const QString source = QString::fromUtf8( file.readAll() ).simplified();
    const int begin = source.indexOf( QStringLiteral( "try { if( s_lookAssistHookForTests ) s_lookAssistHookForTests( mlvPath );" ) );
    ASSERT_TRUE( begin > 0 );
    const QString body = source.mid( begin, source.indexOf( QStringLiteral( "} catch( ... ) {" ), begin ) - begin );
    ASSERT_TRUE( body.contains( QStringLiteral( "ReceiptApplier::applyHeadlessLookAssist(" ) ) );
    ASSERT_TRUE( body.contains( QStringLiteral( "ReceiptApplier::resolveBatchDynamicLookAssistCurve(" ) ) );
}

// A thread that made its job first and asked for the stop after could never end with no memory left: the job threw each time.
TEST(LookAssistAnalysisPumpWiring, AThumbnailThreadAsksForTheStopBeforeItTakesMemory)
{
    QFile file( repo_file_path( QStringLiteral( "platform/qt/SessionThumbnailLookAssistWorker.h" ) ) );
    ASSERT_TRUE( file.open( QIODevice::ReadOnly | QIODevice::Text ) );
    const QString source = QString::fromUtf8( file.readAll() ).simplified();
    const int loop = source.indexOf( QStringLiteral( "while (true) try {" ) );
    const int stop = source.indexOf( QStringLiteral( "if (m_stopped->load(std::memory_order_acquire)) break;" ), loop );
    ASSERT_TRUE( loop > 0 && stop > loop );
    ASSERT_FALSE( source.mid( loop, stop - loop ).contains( QStringLiteral( "Job job" ) ) );
    ASSERT_TRUE( source.indexOf( QStringLiteral( "Job job = std::move(m_queue.front());" ), stop ) > stop );
}

// Dot B1 regression pin: the progress callback passed to lookAssistDisplayMeter inside m_lookAssistPump.call
// runs on the analysis worker thread, so it must NOT call updateLookAssistProgress directly on the worker;
// it must dispatch to the GUI thread via QMetaObject::invokeMethod(..., Qt::QueuedConnection) with
// lifetime/active safety.
TEST(LookAssistAnalysisPumpWiring, DisplayMeterProgressCallbackDispatchesViaQueuedConnection)
{
    const QString apply = functionBody( mainWindowSource(), QStringLiteral( "void MainWindow::applyLookAssistToReceipt(" ) );
    ASSERT_TRUE( !apply.isEmpty() );
    const int meterAt = apply.indexOf( QStringLiteral( "ReceiptApplier::lookAssistDisplayMeter(" ) );
    ASSERT_TRUE( meterAt > 0 );
    const int afterMeter = apply.indexOf( QStringLiteral( "updateLookAssistProgress( 65," ), meterAt );
    ASSERT_TRUE( afterMeter > meterAt );
    const QString meterBlock = apply.mid( meterAt, afterMeter - meterAt );

    const int invokeAt = meterBlock.indexOf( QStringLiteral( "QMetaObject::invokeMethod( this," ) );
    const int progressAt = meterBlock.indexOf( QStringLiteral( "updateLookAssistProgress(" ) );
    ASSERT_TRUE( invokeAt > 0 );
    ASSERT_TRUE( progressAt > invokeAt );
    ASSERT_TRUE( meterBlock.contains( QStringLiteral( "Qt::QueuedConnection" ) ) );
    ASSERT_TRUE( meterBlock.contains( QStringLiteral( "meterActive" ) ) );
    ASSERT_TRUE( meterBlock.contains( QStringLiteral( "m_lookAssistPump" ) ) );
}

TEST(LookAssistAnalysisPump, QueuedProgressFromWorkerRunsOnGuiThreadDuringCallAndIgnoresStaleAfterCall)
{
    AnalysisWorker worker;
    AnalysisPump pump;
    pump.beginSession( &worker );

    QObject guiContext;
    const QThread *guiThread = QThread::currentThread();
    std::vector<int> deliveredPercents;
    std::vector<const QThread *> deliveredThreads;
    const auto meterActive = std::make_shared<std::atomic<bool>>( true );
    QSemaphore delivered;
    bool staleDispatched = false;
    auto postProgress = [&]( int pct )
    {
        QMetaObject::invokeMethod( &guiContext, [&, meterActive, pct]()
        {
            if( pct < 0 ) staleDispatched = true;
            if( !meterActive->load( std::memory_order_acquire ) ) return;
            if( pump.sessionOpen() && !pump.pumping() ) return;
            deliveredThreads.push_back( QThread::currentThread() );
            deliveredPercents.push_back( pct );
            delivered.release();
        }, Qt::QueuedConnection );
    };

    pump.call( [&]()
    {
        for( int i = 1; i <= 3; ++i )
            postProgress( 20 + ( i * 35 ) / 3 );
        // Keep the worker active until the GUI has pumped the live events.
        delivered.tryAcquire( 3, 5000 );
    } );
    // The pump can legally deliver anything posted before the call returns.
    // Post the trailing event from a worker while the GUI is outside the pump.
    std::thread trailing( [&]() { postProgress( -1 ); } );
    trailing.join();
    meterActive->store( false, std::memory_order_release );
    pump.endSession();
    QCoreApplication::processEvents();

    ASSERT_TRUE( staleDispatched );
    ASSERT_EQ( 3u, deliveredPercents.size() );
    for( const QThread *t : deliveredThreads )
    {
        ASSERT_TRUE( t == guiThread );
    }
    for( int pct : deliveredPercents )
    {
        ASSERT_TRUE( pct > 0 );
    }
}
