/* BATCH-LOGGER-STDERR-READER-GONE-1: the waits of the console guard, on a clock that only these rows move.
 *
 * The guard's own source and the logger's are compiled here a second time, under other names and with the clock and the wait
 * below. No thread is started: while the guard waits, the row plays its drainer threads, its writer threads and the two readers,
 * each of them at an exact time. So every combination of the sweeps is the same on every machine, and costs no real time. */
#define BATCH_CONSOLE_GUARD_OWN_CLOCK
#define batch_console_guard batch_console_guard_on_a_test_clock
#define batchConsoleGuardThreadMain batchConsoleGuardThreadMainOnATestClock
#define BatchLogger BatchLoggerOnATestClock

#include "../common/minitest.h"

#include <QTemporaryDir>
#include <QTextStream>

#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <functional>
#include <mutex>
#include <string>
#include <vector>

namespace batch_console_guard {
namespace {

struct Clock
{
    typedef std::chrono::microseconds duration;
    typedef std::chrono::time_point<Clock, duration> time_point;
    static time_point s_now;
    static time_point now() { return s_now; }
};
Clock::time_point Clock::s_now;

/* Called while the guard waits, with nothing locked: does what happens next, or moves the clock, at most to `until`. */
std::function<void( Clock::time_point until )> s_next;

template<typename Done>
bool waitUntil( std::condition_variable &, std::unique_lock<std::mutex> &lock, Clock::time_point until, Done done )
{
    while( !done() )
    {
        if( Clock::now() >= until ) return false;
        lock.unlock();
        s_next( until );
        lock.lock();
    }
    return true;
}

/* What the two sources take for stdout and stderr: this process's own, or what a row puts there (Standard). */
std::FILE *s_standard[2] = { stdout, stderr };

} // namespace
} // namespace batch_console_guard

#undef stdout
#undef stderr
#define stdout batch_console_guard::s_standard[0]
#define stderr batch_console_guard::s_standard[1]

/* By a macro, because qmake reads the include lines: a source that another one includes by its name is no object of its own any
 * more, and then the test program does not link. So make does not see either that this file needs a new build after these two. */
#define GUARD_SOURCE "../../src/batch/BatchConsoleGuard.cpp"
#define LOGGER_SOURCE "../../src/batch/BatchLogger.cpp"
#include GUARD_SOURCE
#include LOGGER_SOURCE

#ifndef _WIN32
#include <sys/ioctl.h>
#endif

namespace batch_console_guard {
namespace {

int msOf( Clock::duration d ) { return static_cast<int>( std::chrono::duration_cast<Ms>( d ).count() ); }
Clock::time_point at( int ms ) { return Clock::time_point( Ms( ms ) ); }

bool localPipeHasBytes( const Mirror &m )
{
#ifdef _WIN32
    DWORD bytes = 0;
    return PeekNamedPipe( m.localRead, nullptr, 0, nullptr, &bytes, nullptr ) && bytes > 0;
#else
    int bytes = 0;
    return ::ioctl( m.localRead, FIONREAD, &bytes ) == 0 && bytes > 0;
#endif
}

/* a stream as setUp() leaves it, only that the row is both of its threads */
std::shared_ptr<Mirror> stream( bool isErr )
{
    std::shared_ptr<Mirror> m = std::make_shared<Mirror>();
    m->hasStderr = isErr;
    m->hasStdout = !isErr;
    if( !makeLocalPipe( &m->localRead, &m->localWrite ) ) throw std::runtime_error( "no local pipe" );
    makeToken( m->token );
    m->drainerStarted = true;
    m->writerDone = true;
    return m;
}

/* the writer thread: one write, which the reader takes at once */
void readerTakesOne( Mirror &m )
{
    char data[kWriteBytes];
    const std::size_t bytes = takeForReader( &m, data );
    if( bytes > 0 && startAttempt( &m ) ) account( &m, static_cast<long>( bytes ) );
}

/* ---- the room a slow reader makes in a full FIFO ---- */

struct RoomRow { int first; int gap; int spacing; int lag; };

/* The FIFO is full and the producers never stop. The reader takes 16 KiB in four writes from `first` on, `spacing` apart,
 * and the same again `gap` ms after the last of them; then nothing. The drainer notices room `lag` ms later. Returns what is
 * wrong. */
std::string roomRow( const RoomRow &row )
{
    Clock::s_now = at( 0 );
    const std::shared_ptr<Mirror> m = stream( true );
    std::vector<int> takes;
    for( int i = 0; i < 4; ++i ) takes.push_back( row.first + i * row.spacing );
    for( int i = 0; i < 4; ++i ) takes.push_back( row.first + 3 * row.spacing + row.gap + i * row.spacing );
    std::size_t done = 0;
    int refilledAt = 0;
    s_next = [&]( Clock::time_point until )
    {
        if( done == takes.size() || at( takes[done] ) > until ) { Clock::s_now = until; return; }
        Clock::s_now = std::max( Clock::now(), at( takes[done] ) );
        const Clock::time_point noticed = Clock::now() + Ms( row.lag );
        while( done < takes.size() && at( takes[done] ) <= noticed )
        {
            Clock::s_now = std::max( Clock::now(), at( takes[done] ) );
            readerTakesOne( *m );
            if( ++done % 4 == 0 && m->reason == Reason::None ) refilledAt = msOf( Clock::now().time_since_epoch() );
        }
        Clock::s_now = noticed;
    };
    const std::string text( kFifoBytes + 4 * kRoomRefillBytes, 'x' );
    {
        std::unique_lock<std::mutex> lock( m->mutex );
        m->push( lock, text.data(), text.size() );
    }
    if( m->reason != Reason::Backpressure ) return "never given up";
    const int gaveUp = msOf( Clock::now().time_since_epoch() );
    if( gaveUp < refilledAt + kRoomWaitMs ) return "given up " + std::to_string( gaveUp - refilledAt ) + " ms after the last 16 KiB";
    if( gaveUp > refilledAt + kRoomWaitMs + row.lag ) return "kept for " + std::to_string( gaveUp - refilledAt ) + " ms after the last 16 KiB";
    return std::string();
}

/* ---- the end of a run ---- */

enum class Reader { Quick, Slow /* 10 ms a line */, Stuck };

struct EndRow { Reader out; Reader err; int held; };

/* Both streams have 30 lines in their local pipes when the run ends, and both drainers are held up for `held` ms from then
 * on. The calls are those of BatchLogger::shutdown() and finishConsole(). Returns what is wrong. */
std::string endRow( const EndRow &row )
{
    Clock::s_now = at( 0 );
    Guard &g = guard();
    g.installed = true;
    g.mirrors = { stream( true ), stream( false ) };
    g.budget = Ms( kFinalDrainMs );
    const Reader readers[2] = { row.err, row.out };
    Clock::time_point readsAt[2] = { at( 0 ), at( 0 ) };
    const std::string line( 99, 'x' );
    const std::size_t lines = 30;
    for( const std::shared_ptr<Mirror> &m : g.mirrors )
        for( std::size_t i = 0; i < lines; ++i )
            if( !writeLocal( m->localWrite, ( line + "\n" ).data(), 100 ) ) return "no local write";
    s_next = [&]( Clock::time_point until )
    {
        Clock::time_point next = until;
        for( int i = 0; i < 2; ++i )
        {
            Mirror &m = *g.mirrors[static_cast<std::size_t>( i )];
            if( localPipeHasBytes( m ) )
            {
                if( Clock::now() >= at( row.held ) )
                {
                    char data[16384];
                    const long got = readLocal( m.localRead, data, sizeof data );
                    m.absorb( data, static_cast<std::size_t>( got ) );
                    return;
                }
                next = std::min( next, at( row.held ) );
            }
            if( readers[i] == Reader::Stuck || m.size == 0 || m.writerStops() ) continue;
            if( Clock::now() >= readsAt[i] )
            {
                readerTakesOne( m );
                readsAt[i] = Clock::now() + Ms( readers[i] == Reader::Slow ? 10 : 0 );
                return;
            }
            next = std::min( next, readsAt[i] );
        }
        Clock::s_now = next;
    };
    settle();
    std::vector<Trace> traces = takeTraces();
    settle( true ); /* as after a record that only the other stream could take */
    settle();
    const int before = msOf( Clock::now().time_since_epoch() );
    settle( true );
    const int waited = msOf( Clock::now().time_since_epoch() );
    for( const Trace &trace : takeTraces() ) traces.push_back( trace );

    std::string wrong;
    if( waited > kFinalDrainMs ) wrong += "waited " + std::to_string( waited ) + " ms (" + std::to_string( before ) + " before the last call); ";
    for( int i = 0; i < 2; ++i )
    {
        const Mirror &m = *g.mirrors[static_cast<std::size_t>( i )];
        const std::string name = i == 0 ? "stderr" : "stdout";
        const Trace *own = nullptr;
        for( const Trace &trace : traces ) if( trace.line.find( "stream=" + name + " " ) != std::string::npos ) own = &trace;
        if( m.reason == Reason::None && m.delivered != lines * 100 )
            wrong += name + " ends as delivered with " + std::to_string( m.delivered ) + " of 3000 bytes; ";
        if( ( m.reason != Reason::None ) != ( own != nullptr ) ) wrong += name + " has the wrong number of records; ";
        /* 300 ms are what the slow reader needs by itself, and the first call waits 360 at least */
        if( readers[i] != Reader::Stuck && row.held + ( readers[i] == Reader::Slow ? 300 : 0 ) <= 350 && m.reason != Reason::None )
            wrong += name + " was given up although its reader had everything in time; ";
        if( readers[i] == Reader::Stuck && m.reason == Reason::None ) wrong += name + " was never given up; ";
        /* what is still in the local pipe was never counted, so a number would be too small */
        if( own && row.held > kFinalDrainMs && own->line.find( "undelivered_bytes=unknown" ) == std::string::npos )
            wrong += name + " has a count although its text was never seen; ";
    }
    g.mirrors.clear();
    g.installed = false;
    return wrong;
}

/* ---- the readers' cutoff, while the other stream's marker is waited for ---- */

struct CutoffRow { bool lateIsErr; int opens; int held; int ownHeld; };

/* One stream's reader takes nothing before `opens`, and everything at once from then on. The other one's reader is quick, and
 * its drainer is held up for `held` ms; the first one's for `ownHeld`. The first settle() stops waiting for readers at 360 ms:
 * 500 without the 50 for the markers, four fifths of that. Returns what is wrong. */
std::string cutoffRow( const CutoffRow &row )
{
    const int cutoff = ( kFinalDrainMs - kMarkerMs ) * 4 / 5;
    Clock::s_now = at( 0 );
    Guard &g = guard();
    g.installed = true;
    g.mirrors = { stream( true ), stream( false ) };
    g.budget = Ms( kFinalDrainMs );
    const std::size_t late = row.lateIsErr ? 0 : 1;
    int lastTaken = 0;
    for( const std::shared_ptr<Mirror> &m : g.mirrors ) if( !writeLocal( m->localWrite, "one line\n", 9 ) ) return "no local write";
    s_next = [&]( Clock::time_point until )
    {
        Clock::time_point next = until;
        for( std::size_t i = 0; i < 2; ++i )
        {
            Mirror &m = *g.mirrors[i];
            const Clock::time_point drains = at( i == late ? row.ownHeld : row.held );
            if( localPipeHasBytes( m ) )
            {
                if( Clock::now() >= drains )
                {
                    char data[16384];
                    const long got = readLocal( m.localRead, data, sizeof data );
                    m.absorb( data, static_cast<std::size_t>( got ) );
                    return;
                }
                next = std::min( next, drains );
            }
            if( m.size == 0 || m.writerStops() ) continue;
            const Clock::time_point opens = at( i == late ? row.opens : 0 );
            if( Clock::now() >= opens )
            {
                readerTakesOne( m );
                lastTaken = std::max( lastTaken, msOf( Clock::now().time_since_epoch() ) );
                return;
            }
            next = std::min( next, opens );
        }
        Clock::s_now = next;
    };
    settle();
    std::string wrong;
    const int ended = msOf( Clock::now().time_since_epoch() );
    if( ended > cutoff + kMarkerMs ) wrong += "waited " + std::to_string( ended ) + " ms; ";
    if( lastTaken > cutoff ) wrong += "a reader was written to at " + std::to_string( lastTaken ) + " ms; ";
    for( std::size_t i = 0; i < 2; ++i )
    {
        const Mirror &m = *g.mirrors[i];
        const int ready = i == late ? std::max( row.opens, row.ownHeld ) : row.held;
        const std::string name = i == late ? "the late stream" : "the other stream";
        if( ready < cutoff && m.reason != Reason::None ) wrong += name + " was given up although it was through at " + std::to_string( ready ) + " ms; ";
        if( ready > cutoff && m.reason == Reason::None ) wrong += name + " was kept although it was not through before " + std::to_string( ready ) + " ms; ";
        if( m.markerSeen && m.delivered + m.undelivered != 9 ) wrong += name + " has a wrong count; ";
    }
    g.mirrors.clear();
    g.installed = false;
    return wrong;
}

/* ---- the record of a failed stream, when no file can keep it: BatchLogger::shutdown() ---- */

/* A file, or the write end of a pipe, as stdout or stderr of the two sources for as long as this lives. */
struct Standard
{
    std::FILE *&place;
    std::FILE *const before;
    Standard( bool isErr, std::FILE *file ) : place( s_standard[isErr ? 1 : 0] ), before( place )
    {
        if( !file ) throw std::runtime_error( "no stand-in for a console stream" );
        place = file;
    }
    ~Standard() { std::fclose( place ); place = before; }
    Standard( const Standard & ) = delete;
    Standard &operator=( const Standard & ) = delete;
};

std::FILE *fileOn( Native writeEnd )
{
#ifdef _WIN32
    HANDLE copy = nullptr;
    const HANDLE self = GetCurrentProcess();
    if( !DuplicateHandle( self, writeEnd, self, &copy, 0, FALSE, DUPLICATE_SAME_ACCESS ) ) return nullptr;
    return _fdopen( _open_osfhandle( reinterpret_cast<intptr_t>( copy ), _O_BINARY ), "wb" );
#else
    return ::fdopen( duplicatePrivate( writeEnd ), "w" );
#endif
}

/* One stream has a line for a reader that takes nothing. What reaches the other stream's reader, which takes everything from
 * `opens` ms on, is returned in `got`. */
void endWithAStuckReader( Mirror &stuck, Mirror *other, int opens, std::string *got )
{
    s_next = [&stuck, other, opens, got]( Clock::time_point until )
    {
        for( Mirror *const m : { &stuck, other } )
        {
            if( !m || !localPipeHasBytes( *m ) ) continue;
            char data[16384];
            const long read = readLocal( m->localRead, data, sizeof data );
            m->absorb( data, static_cast<std::size_t>( read ) );
            return;
        }
        if( !other || other->size == 0 || other->writerStops() ) { Clock::s_now = until; return; }
        if( Clock::now() < at( opens ) ) { Clock::s_now = std::min( until, at( opens ) ); return; }
        char data[kWriteBytes];
        const std::size_t bytes = takeForReader( other, data );
        if( bytes == 0 || !startAttempt( other ) ) return;
        account( other, static_cast<long>( bytes ) );
        got->append( data, bytes );
    };
    if( !writeLocal( stuck.localWrite, "one line\n", 9 ) ) throw std::runtime_error( "no local write" );
    BatchLogger::shutdown();
}

std::string recordOf( bool failedIsErr )
{
    return std::string( "[BATCH] WARNING STREAM_DISABLED stream=" ) + ( failedIsErr ? "stderr" : "stdout" ) + " reason=backpressure undelivered_bytes=9\n";
}

/* The first wait ends at 360 ms. Of the readers' 450 ms 90 are left then, and the other stream's reader opens `late` ms into
 * them. Returns what is wrong. */
std::string lastRecordRow( bool failedIsErr, int late )
{
    const int readers = kFinalDrainMs - kMarkerMs;
    Clock::s_now = at( 0 );
    Guard &g = guard();
    g.installed = true;
    g.mirrors = { stream( failedIsErr ), stream( !failedIsErr ) };
    g.budget = Ms( kFinalDrainMs );
    std::string got;
    {
        const Standard standard( !failedIsErr, fileOn( g.mirrors[1]->localWrite ) );
        endWithAStuckReader( *g.mirrors[0], g.mirrors[1].get(), readers * 4 / 5 + late, &got );
    }
    const bool inTime = readers * 4 / 5 + late < readers;
    const bool kept = g.mirrors[1]->reason == Reason::None;
    const int ended = msOf( Clock::now().time_since_epoch() );
    std::string wrong;
    if( kept != inTime ) wrong += kept ? "the other stream was kept too long; " : "the other stream was given up too early; ";
    if( got != ( inTime ? recordOf( failedIsErr ) : std::string() ) ) wrong += "the reader got: " + got + "; ";
    if( ended > kFinalDrainMs ) wrong += "waited " + std::to_string( ended ) + " ms; ";
    g.mirrors.clear();
    g.installed = false;
    return wrong;
}

/* prints the first few, fails on any */
void report( const char *sweep, int points, const std::vector<std::string> &wrong )
{
    std::printf( "[BATCH-CONSOLE-TIMING] %s points=%d wrong=%d\n", sweep, points, static_cast<int>( wrong.size() ) );
    for( std::size_t i = 0; i < wrong.size() && i < 6; ++i ) std::printf( "[BATCH-CONSOLE-TIMING]   %s\n", wrong[i].c_str() );
    ASSERT_EQ( 0, static_cast<int>( wrong.size() ) );
}

} // namespace
} // namespace batch_console_guard

/* The 250 ms run from the last 16 KiB the reader took, wherever in a wait those came. */
TEST(BatchConsoleGuardTiming, ASlowReaderHasItsWholeAllowanceAfterEveryRefill)
{
    using namespace batch_console_guard;
    int points = 0;
    std::vector<std::string> wrong;
    for( int first = 0; first <= 300; first += 10 )
        for( int gap = 0; gap <= 400; gap += 10 )
            for( const int spacing : { 0, 7, 60 } )
                for( const int lag : { 0, 1, 5, 20 } )
                {
                    ++points;
                    const std::string problem = roomRow( RoomRow{ first, gap, spacing, lag } );
                    if( !problem.empty() )
                        wrong.push_back( "first=" + std::to_string( first ) + " gap=" + std::to_string( gap ) + " spacing="
                                       + std::to_string( spacing ) + " lag=" + std::to_string( lag ) + ": " + problem );
                }
    report( "room", points, wrong );
}

/* No stream's reader gets more time because the other stream's marker is late, whichever of the two is settled first. */
TEST(BatchConsoleGuardTiming, AWaitForAMarkerGivesNoReaderMoreTime)
{
    using namespace batch_console_guard;
    int points = 0;
    std::vector<std::string> wrong;
    for( const bool lateIsErr : { false, true } )
        for( int opens = 0; opens <= 500; opens += 20 )
            for( int held = 0; held <= 500; held += 20 )
                for( const int ownHeld : { 0, 100, 359, 361, 405 } )
                    for( const int besides : { -1, 1 } ) /* on both sides of each step, and so of the 360 and the 410 ms */
                    {
                        ++points;
                        const CutoffRow row = { lateIsErr, std::max( 0, opens + besides ), std::max( 0, held + besides ), ownHeld };
                        const std::string problem = cutoffRow( row );
                        if( !problem.empty() )
                            wrong.push_back( std::string( "late=" ) + ( lateIsErr ? "stderr" : "stdout" ) + " opens=" + std::to_string( row.opens )
                                           + " held=" + std::to_string( row.held ) + " ownHeld=" + std::to_string( ownHeld ) + ": " + problem );
                    }
    report( "cutoff", points, wrong );
}

/* All waiting at the end of a run fits 500 ms, and a stream counts as delivered only when its text was seen and taken. */
TEST(BatchConsoleGuardTiming, TheEndOfARunWaitsOnceAndClaimsOnlyWhatItSaw)
{
    using namespace batch_console_guard;
    int points = 0;
    std::vector<std::string> wrong;
    const char *const names[] = { "quick", "slow", "stuck" };
    for( const Reader out : { Reader::Quick, Reader::Slow, Reader::Stuck } )
        for( const Reader err : { Reader::Quick, Reader::Slow, Reader::Stuck } )
            for( int held = 0; held <= 1000; held += 25 )
                for( const int besides : { 0, 1 } ) /* and on both sides of each 25 ms */
                {
                    ++points;
                    const std::string problem = endRow( EndRow{ out, err, held + besides } );
                    if( !problem.empty() )
                        wrong.push_back( std::string( "stdout=" ) + names[static_cast<int>( out )] + " stderr=" + names[static_cast<int>( err )]
                                       + " held=" + std::to_string( held + besides ) + ": " + problem );
                }
    report( "end", points, wrong );
}

/* The record nobody else can keep may use all that is left of the readers' 450 ms, and not one ms more. */
TEST(BatchConsoleGuardTiming, TheLastRecordMayUseAllTheTimeThatIsLeft)
{
    using namespace batch_console_guard;
    int points = 0;
    std::vector<std::string> wrong;
    for( const bool failedIsErr : { true, false } )
        for( int late = 0; late <= 140; ++late )
        {
            ++points;
            const std::string problem = lastRecordRow( failedIsErr, late );
            if( !problem.empty() )
                wrong.push_back( std::string( "failed=" ) + ( failedIsErr ? "stderr" : "stdout" ) + " late=" + std::to_string( late ) + ": " + problem );
        }
    report( "last record", points, wrong );
}

/* That record goes to no stream that could wait for its reader. Without a guard only a file cannot: a pipe stands here for a
 * terminal, which no guard covers and which waits as well when nobody reads it. */
TEST(BatchConsoleGuardTiming, TheLastRecordGoesToNoStreamThatCanWait)
{
    using namespace batch_console_guard;
    const QTemporaryDir folder;
    std::vector<std::string> wrong;
    for( const bool failedIsErr : { true, false } )
        for( const bool file : { false, true } )
        {
            Clock::s_now = at( 0 );
            Guard &g = guard();
            g.installed = true;
            g.mirrors = { stream( failedIsErr ) };
            g.budget = Ms( kFinalDrainMs );
            const std::shared_ptr<Mirror> ends = stream( !failedIsErr ); /* only its pipe is used */
            const std::string path = folder.filePath( failedIsErr ? "out.txt" : "err.txt" ).toStdString();
            {
                const Standard standard( !failedIsErr, file ? std::fopen( path.c_str(), "wb" ) : fileOn( ends->localWrite ) );
                endWithAStuckReader( *g.mirrors[0], nullptr, 0, nullptr );
            }
            g.mirrors.clear();
            g.installed = false;
            std::string got( 1000, '\0' );
            if( file )
            {
                std::FILE *const written = std::fopen( path.c_str(), "rb" );
                ASSERT_TRUE( written != nullptr );
                got.resize( std::fread( &got[0], 1, got.size(), written ) );
                std::fclose( written );
            }
            else got.resize( localPipeHasBytes( *ends ) ? static_cast<std::size_t>( readLocal( ends->localRead, &got[0], got.size() ) ) : 0 );
            if( got != ( file ? recordOf( failedIsErr ) : std::string() ) )
                wrong.push_back( std::string( "failed=" ) + ( failedIsErr ? "stderr" : "stdout" ) + ( file ? ", the file got: " : ", the other one got: " ) + got );
        }
    report( "where the last record goes", 4, wrong );
}

/* When a stream is given up, its bytes are lost, or nobody knows: only a write that was under way then and never said what was
 * taken leaves the second. */
TEST(BatchConsoleGuardTiming, OnlyAWriteWithoutAnAnswerLeavesBytesUnconfirmed)
{
    using namespace batch_console_guard;
    struct Case { const char *name; bool started; bool answered; long answer; unsigned long long delivered, undelivered, unconfirmed; };
    const Case cases[] = {
        { "taken from the FIFO, no write started", false, false, 0, 0, 5, 0 },
        { "a write without an answer", true, false, 0, 0, 3, 2 },
        { "a write that was cancelled (-3)", true, true, -3, 0, 3, 2 },
        { "a write that found no room", true, true, 0, 0, 5, 0 },
        { "a write that took a part", true, true, 1, 1, 4, 0 },
        { "a write that took everything", true, true, 2, 2, 3, 0 },
        { "a write that failed, reader gone", true, true, -1, 0, 5, 0 },
        { "a write that failed", true, true, -2, 0, 5, 0 },
    };
    std::vector<std::string> wrong;
    for( const Case &c : cases )
    {
        const std::shared_ptr<Mirror> m = stream( true );
        {
            std::unique_lock<std::mutex> lock( m->mutex );
            m->push( lock, "x\nab\n", 5 );
        }
        char data[kWriteBytes];
        ASSERT_EQ( 2, static_cast<int>( takeForReader( m.get(), data ) ) );
        if( c.started ) ASSERT_TRUE( startAttempt( m.get() ) );
        {
            std::lock_guard<std::mutex> lock( m->mutex );
            m->retire( Reason::Backpressure );
        }
        if( c.answered ) ASSERT_FALSE( account( m.get(), c.answer ) );
        if( !c.started ) ASSERT_FALSE( startAttempt( m.get() ) );
        if( m->delivered != c.delivered || m->undelivered != c.undelivered || m->unconfirmed != c.unconfirmed )
            wrong.push_back( std::string( c.name ) + ": delivered " + std::to_string( m->delivered ) + ", undelivered " + std::to_string( m->undelivered )
                           + ", unconfirmed " + std::to_string( m->unconfirmed ) );
    }
    report( "counts", static_cast<int>( sizeof cases / sizeof cases[0] ), wrong );
}
