/* BATCH-LOGGER-STDERR-READER-GONE-1. See BatchConsoleGuard.h for the contract. */
#include "BatchConsoleGuard.h"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <exception>
#include <memory>
#include <mutex>
#include <random>
#include <utility>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <fcntl.h>
#include <io.h>
#include <process.h>
#else
#include <cerrno>
#include <csignal>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#ifdef __linux__
#include <sys/mman.h>
#endif
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace batch_console_guard {
namespace {

typedef std::chrono::milliseconds Ms;
#ifndef BATCH_CONSOLE_GUARD_OWN_CLOCK /* tests/pipeline/test_batch_console_guard_timing.cpp compiles this file with its own two */
typedef std::chrono::steady_clock Clock;

/* False: `until` came first. */
template<typename Done>
bool waitUntil( std::condition_variable &changed, std::unique_lock<std::mutex> &lock, Clock::time_point until, Done done )
{
    return changed.wait_until( lock, until, done );
}
#endif

/* One write to the reader takes at most this much, and never more than one line (a part of one when the drainer has read no more
 * of it yet). So a line that fits is delivered before a longer one behind it blocks, and a write that has to be given up leaves
 * few bytes unaccounted for. */
const std::size_t kWriteBytes = 4096;
const std::size_t kTokenBytes = 32;

enum class Reason { None, BrokenPipe, Backpressure, WriteError, SetupFailed };

const char *reasonText( Reason r )
{
    switch( r )
    {
        case Reason::BrokenPipe: return "broken_pipe";
        case Reason::Backpressure: return "backpressure";
        case Reason::WriteError: return "write_error";
        case Reason::SetupFailed: return "setup_failed";
        case Reason::None: break;
    }
    return "none";
}

/* ---- the few native calls ------------------------------------------------------------------------------------------ */

#ifdef _WIN32
typedef HANDLE Native;
const Native kNoNative = nullptr;

void closeNative( Native h ) { if( h ) CloseHandle( h ); }

long readLocal( Native h, char *data, std::size_t size )
{
    DWORD got = 0;
    return ReadFile( h, data, static_cast<DWORD>( size ), &got, nullptr ) ? static_cast<long>( got ) : -1;
}

bool writeLocal( Native h, const char *data, std::size_t size )
{
    DWORD done = 0;
    return WriteFile( h, data, static_cast<DWORD>( size ), &done, nullptr ) && done == size;
}

/* bytes taken, 0 no room now, -1 reader gone, -2 another error. CancelSynchronousIo ends a blocked call (kWriteCancelled): it
 * says 0 bytes then, also when the reader had taken some of them. */
long writeDestination( Native h, const char *data, std::size_t size )
{
    DWORD done = 0;
    if( WriteFile( h, data, static_cast<DWORD>( size ), &done, nullptr ) )
    {
        if( done == 0 ) Sleep( 10 ); /* a PIPE_NOWAIT pipe that is full */
        return static_cast<long>( done );
    }
    const DWORD error = GetLastError();
    if( error == ERROR_OPERATION_ABORTED ) return kWriteCancelled;
    if( done > 0 ) return static_cast<long>( done );
    if( error == ERROR_BROKEN_PIPE || error == ERROR_NO_DATA || error == ERROR_PIPE_NOT_CONNECTED ) return -1;
    return -2;
}

Native nativeOf( int fd )
{
    if( fd < 0 ) return kNoNative;
    const intptr_t h = _get_osfhandle( fd );
    return h == -1 || h == -2 ? kNoNative : reinterpret_cast<HANDLE>( h );
}

bool isPipe( int fd )
{
    const Native h = nativeOf( fd );
    return h && GetFileType( h ) == FILE_TYPE_PIPE;
}

bool isDiskFile( int fd )
{
    const Native h = nativeOf( fd );
    return h && GetFileType( h ) == FILE_TYPE_DISK;
}

bool samePipe( int a, int b )
{
    typedef BOOL( WINAPI * CompareFn )( HANDLE, HANDLE );
    const HMODULE base = GetModuleHandleW( L"kernelbase.dll" );
    const CompareFn compare = base ? reinterpret_cast<CompareFn>(
        reinterpret_cast<void *>( GetProcAddress( base, "CompareObjectHandles" ) ) ) : nullptr;
    return nativeOf( a ) == nativeOf( b ) || ( compare && compare( nativeOf( a ), nativeOf( b ) ) );
}

Native duplicatePrivate( int fd )
{
    HANDLE copy = nullptr;
    const HANDLE self = GetCurrentProcess();
    return DuplicateHandle( self, nativeOf( fd ), self, &copy, 0, FALSE, DUPLICATE_SAME_ACCESS ) ? copy : kNoNative;
}

bool makeLocalPipe( Native *readEnd, Native *writeEnd )
{
    return CreatePipe( readEnd, writeEnd, nullptr, 65536 ) != 0;
}

/* Descriptor fd becomes a copy of h, in fd's own text or binary mode. The Win32 standard handle follows, and neither is
 * inherited by accident (QProcess makes the copies its children need itself). */
bool putUnder( int fd, Native h )
{
    HANDLE copy = nullptr;
    const HANDLE self = GetCurrentProcess();
    if( !DuplicateHandle( self, h, self, &copy, 0, FALSE, DUPLICATE_SAME_ACCESS ) ) return false;
    const int mode = _setmode( fd, _O_BINARY );
    if( mode != -1 ) _setmode( fd, mode );
    const int temporary = _open_osfhandle( reinterpret_cast<intptr_t>( copy ), mode == -1 ? _O_TEXT : mode );
    if( temporary < 0 ) { CloseHandle( copy ); return false; }
    const bool ok = _dup2( temporary, fd ) == 0;
    _close( temporary );
    if( !ok ) return false;
    SetHandleInformation( nativeOf( fd ), HANDLE_FLAG_INHERIT, 0 );
    SetStdHandle( fd == 1 ? STD_OUTPUT_HANDLE : STD_ERROR_HANDLE, nativeOf( fd ) );
    return true;
}

Native openNull()
{
    const HANDLE h = CreateFileW( L"NUL", GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr );
    return h == INVALID_HANDLE_VALUE ? kNoNative : h;
}
int descriptorOf( FILE *file ) { return _fileno( file ); }
bool withoutPipeSignal( Native ) { return true; } /* there is no such signal */
/* Out of handles is not a state a process gets to here, so there is no second way as on POSIX. */
void putNullUnder( int fd )
{
    const Native nothing = openNull();
    if( nothing != kNoNative ) putUnder( fd, nothing );
    closeNative( nothing );
}
#else
typedef int Native;
const Native kNoNative = -1;

void closeNative( Native fd ) { if( fd >= 0 ) ::close( fd ); }

long readLocal( Native fd, char *data, std::size_t size )
{
    for( ;; )
    {
        const ssize_t got = ::read( fd, data, size );
        if( got >= 0 || errno != EINTR ) return static_cast<long>( got );
    }
}

bool writeLocal( Native fd, const char *data, std::size_t size )
{
    for( ;; ) /* at most PIPE_BUF bytes: whole or not at all */
    {
        const ssize_t done = ::write( fd, data, size );
        if( done >= 0 || errno != EINTR ) return done == static_cast<ssize_t>( size );
    }
}

/* bytes taken, 0 no room now, -1 reader gone, -2 another error. Called on the writer thread only. Cancellation is on for
 * exactly the one call that can wait for the reader: a thread that ends in it says nothing about its bytes, and the poll after a
 * write that took none ends by itself, within kWriterAbortMs. Nothing with a destructor is alive in this frame or its caller's:
 * macOS ends a cancelled thread without unwinding it. SIGPIPE is blocked in this thread, so a gone reader is EPIPE; the signal stays
 * pending on the thread and goes with it. (macOS: withoutPipeSignal.) */
long writeDestination( Native fd, const char *data, std::size_t size )
{
    int before = 0;
    pthread_setcancelstate( PTHREAD_CANCEL_ENABLE, &before );
    const ssize_t done = ::write( fd, data, size );
    const int error = errno;
    pthread_setcancelstate( PTHREAD_CANCEL_DISABLE, &before );
    if( done < 0 && ( error == EAGAIN || error == EWOULDBLOCK ) ) /* the parent made its pipe non-blocking */
    {
        struct pollfd wait = { fd, POLLOUT, 0 };
        if( ::poll( &wait, 1, 50 ) > 0 ) ::poll( nullptr, 0, 5 ); /* room, but not for a whole write: no spin */
    }
    if( done >= 0 ) return static_cast<long>( done );
    if( error == EAGAIN || error == EWOULDBLOCK || error == EINTR ) return 0;
    return error == EPIPE ? -1 : -2;
}

bool isPipe( int fd )
{
    struct stat st;
    if( fd < 0 || ::fstat( fd, &st ) != 0 || !( S_ISFIFO( st.st_mode ) || S_ISSOCK( st.st_mode ) ) ) return false;
    return ( ::fcntl( fd, F_GETFL ) & O_ACCMODE ) != O_RDONLY; /* a read end takes no output and raises nothing */
}

bool isDiskFile( int fd )
{
    struct stat st;
    return fd >= 0 && ::fstat( fd, &st ) == 0 && S_ISREG( st.st_mode );
}

bool samePipe( int a, int b )
{
    struct stat sa, sb;
    return ::fstat( a, &sa ) == 0 && ::fstat( b, &sb ) == 0 && sa.st_ino != 0 && sa.st_ino == sb.st_ino && sa.st_dev == sb.st_dev
        && ( sa.st_mode & S_IFMT ) == ( sb.st_mode & S_IFMT );
}

Native duplicatePrivate( int fd ) { return ::fcntl( fd, F_DUPFD_CLOEXEC, 3 ); }

/* A write to this pipe without a reader raises no SIGPIPE. Only macOS can say so per pipe, and only there it is needed: its
 * kernel sends the signal to the process, and a thread's mask does not hold it back. Never put back: every process that
 * inherited the pipe has the same flag, and another batch run may still be writing to it. */
#ifdef F_SETNOSIGPIPE
bool withoutPipeSignal( Native fd ) { return ::fcntl( fd, F_SETNOSIGPIPE, 1 ) != -1; }
#else
bool withoutPipeSignal( Native ) { return true; }
#endif

bool makeLocalPipe( Native *readEnd, Native *writeEnd )
{
    int ends[2];
    if( ::pipe( ends ) != 0 ) return false;
    *readEnd = duplicatePrivate( ends[0] ); /* never one of the three standard numbers, never inherited */
    *writeEnd = duplicatePrivate( ends[1] );
    ::close( ends[0] );
    ::close( ends[1] );
    return *readEnd >= 0 && *writeEnd >= 0;
}

bool putUnder( int fd, Native source )
{
    for( ;; )
    {
        if( ::dup2( source, fd ) >= 0 ) return true;
        if( errno != EINTR && errno != EBUSY ) return false;
    }
}

Native openNull() { return ::open( "/dev/null", O_WRONLY | O_CLOEXEC ); }

/* Also in a process that has no descriptor left: fd gives up its own number then. Without a null device a folder opened for
 * reading stands in: a write to it is an error at once, and no other file can get the number. */
void putNullUnder( int fd )
{
    Native nothing = openNull();
    if( nothing == kNoNative || !putUnder( fd, nothing ) )
    {
        closeNative( nothing );
        ::close( fd );
        nothing = ::open( "/dev/null", O_WRONLY );
        if( nothing == kNoNative ) nothing = ::open( "/", O_RDONLY );
        if( nothing == fd || nothing == kNoNative ) return;
        putUnder( fd, nothing );
    }
    closeNative( nothing );
}
int descriptorOf( FILE *file ) { return fileno( file ); }

void blockSignalsInThisThread()
{
    sigset_t all;
    sigfillset( &all );
    for( int fault : { SIGSEGV, SIGBUS, SIGFPE, SIGILL, SIGABRT, SIGTRAP } ) sigdelset( &all, fault );
    pthread_sigmask( SIG_BLOCK, &all, nullptr );
}
#endif

/* ---- one guarded stream -------------------------------------------------------------------------------------------- */

DestinationWriteFn s_destinationWrite = nullptr;
bool s_failSetup = false;

/* holdEarlyOutput(): the reader's pipe, and the file in memory that is under the stream instead. */
struct Early
{
    Native destination;
    Native text;
    long long passedOn;
    bool failed; /* there is no such file: the null device is under the stream */
};
/* [0] stdout, [1] stderr; when both are one pipe, [1] is for both. Constants at load time, so no initialiser can set them back. */
Early s_early[2] = { { kNoNative, kNoNative, 0, false }, { kNoNative, kNoNative, 0, false } };
bool s_earlyShared = false;

/* What came before main() goes into the local pipe, from where the last call stopped. */
#ifdef _WIN32
void forwardEarly( Early &, Native ) {}
#else
void forwardEarly( Early &early, Native localWrite )
{
    char data[512]; /* PIPE_BUF is at least this */
    while( early.text != kNoNative )
    {
        const ssize_t got = ::pread( early.text, data, sizeof data, static_cast<off_t>( early.passedOn ) );
        if( got < 0 && errno == EINTR ) continue;
        if( got <= 0 || !writeLocal( localWrite, data, static_cast<std::size_t>( got ) ) ) return;
        early.passedOn += got;
    }
}
#endif

#ifdef __linux__
/* Never one of the three standard numbers: they may have been closed. */
Native makeMemoryFile()
{
    const Native text = ::memfd_create( "batch-early-output", MFD_CLOEXEC );
    if( text < 0 || text > STDERR_FILENO ) return text;
    const Native moved = duplicatePrivate( text );
    ::close( text );
    return moved;
}
#endif

struct Mirror;
void drainerMain( Mirror *m );
void writerMain( Mirror *m );
enum class Role { Drainer, Writer };

/* A thread's own reference to its mirror. It is given back by leave(), also when the writer thread was cancelled. */
struct ThreadStart
{
    std::shared_ptr<Mirror> mirror;
    Role role;
};

struct Mirror
{
    bool hasStdout = false;
    bool hasStderr = false;
    Native destination = kNoNative; /* touched by the writer thread only, closed by whoever drops the last reference */
    Native localRead = kNoNative;
    Native localWrite = kNoNative;
    char token[kTokenBytes];

    std::mutex mutex; /* never held over a read or a write */
    std::condition_variable changed;
    std::vector<char> fifo = std::vector<char>( kFifoBytes );
    std::size_t head = 0;
    std::size_t size = 0;
    std::size_t inFlight = 0;
    unsigned long long undelivered = 0;
    unsigned long long unconfirmed = 0;
    unsigned long long attempts = 0;
    unsigned long long delivered = 0;
    Reason reason = Reason::None;
    Clock::duration roomWaitLeft = Ms( kRoomWaitMs );
    Clock::time_point refilledAt = Clock::time_point(); /* when it was last set to kRoomWaitMs again */
    Clock::time_point settleDeadline = Clock::time_point::max(); /* while settleAll() waits: the drainer waits no longer */
    std::size_t takenSinceRefill = 0;
    int tokensPending = 0;
    bool markerSent = true;
    bool markerSeen = true; /* by the last settle(): all that was written before it was seen here */
    std::vector<char> held; /* the start of a token whose end was not read yet */
    bool finished = false; /* finish(): what still comes is dropped */
    bool reported = false;
    bool stopDrainer = false;
    bool drainerDone = false;
    bool writerDone = false;
    bool writerAbandoned = false;
    bool inAttempt = false; /* the writer decided to write, and the result is not accounted for yet */

#ifdef _WIN32
    ThreadStart *writerStart = nullptr; /* the writer thread's, until it ends */
    HANDLE drainer = nullptr;
    HANDLE writer = nullptr;
#else
    pthread_t drainer = pthread_t();
    pthread_t writer = pthread_t();
#endif
    bool drainerStarted = false;
    bool writerStarted = false;

    Mirror() { std::memset( token, 0, sizeof token ); }
    Mirror( const Mirror & ) = delete;
    Mirror &operator=( const Mirror & ) = delete;
    ~Mirror()
    {
        closeNative( destination );
        closeNative( localRead );
        closeNative( localWrite );
#ifdef _WIN32
        if( drainer ) CloseHandle( drainer );
        if( writer ) CloseHandle( writer );
#endif
    }

    Stream seamStream() const { return hasStderr ? Stream::Stderr : Stream::Stdout; }
    bool writerStops() const { return reason != Reason::None || finished; }

    /* Locked. Nothing is written to the reader after this; a write that is under way is given up. Until it says what was taken
     * (account), nobody knows that of its bytes; those that wait for a write that will not start are lost. */
    void retire( Reason why )
    {
        if( reason != Reason::None ) return;
        reason = why;
        undelivered += size;
        ( inAttempt ? unconfirmed : undelivered ) += inFlight;
        if( !inAttempt ) inFlight = 0;
        size = 0;
        head = 0;
        changed.notify_all();
        abortWriter();
    }

    /* Locked. Ends a write that waits for the reader; harmless when there is none. The thread is alive here: it sets
     * writerDone under this lock before it ends. */
    void abortWriter()
    {
        if( !writerStarted || writerDone ) return;
#ifdef _WIN32
        CancelSynchronousIo( writer );
#else
        pthread_cancel( writer );
#endif
    }

    /* Locked on entry and exit. The bytes go to the FIFO, or are counted when the stream is retired. */
    void push( std::unique_lock<std::mutex> &lock, const char *data, std::size_t bytes )
    {
        while( bytes > 0 )
        {
            if( !writerStops() && Clock::now() >= settleDeadline ) retire( Reason::Backpressure );
            if( writerStops() ) { undelivered += bytes; return; }
            const std::size_t room = kFifoBytes - size;
            if( room == 0 )
            {
                const Clock::time_point from = Clock::now();
                const Clock::time_point until = std::min( from + roomWaitLeft, settleDeadline );
                waitUntil( changed, lock, until, [this, until] { return writerStops() || size < kFifoBytes || settleDeadline < until; } );
                /* what was waited before the last refill is paid for */
                roomWaitLeft -= std::min<Clock::duration>( roomWaitLeft, Clock::now() - std::max( from, refilledAt ) );
                if( !writerStops() && size == kFifoBytes && ( roomWaitLeft == Clock::duration::zero() || Clock::now() >= settleDeadline ) )
                {
                    retire( Reason::Backpressure );
                    stopWriter( lock ); /* here, in the middle of the run, and not only at its end */
                }
                continue;
            }
            const std::size_t tail = ( head + size ) % kFifoBytes;
            const std::size_t part = std::min( { bytes, room, kFifoBytes - tail } );
            std::memcpy( fifo.data() + tail, data, part );
            size += part;
            data += part;
            bytes -= part;
            changed.notify_all();
        }
    }

    /* What the drainer read. A token marks the place in the stream up to which settle() waits; it is never passed on. */
    void absorb( const char *data, std::size_t bytes )
    {
        std::unique_lock<std::mutex> lock( mutex );
        if( tokensPending == 0 && held.empty() ) { push( lock, data, bytes ); return; }
        held.insert( held.end(), data, data + bytes );
        std::vector<char> text;
        text.swap( held );
        std::vector<char>::iterator from = text.begin();
        while( tokensPending > 0 )
        {
            const std::vector<char>::iterator at = std::search( from, text.end(), token, token + kTokenBytes );
            if( at == text.end() ) break;
            push( lock, text.data() + ( from - text.begin() ), static_cast<std::size_t>( at - from ) );
            from = at + kTokenBytes;
            --tokensPending;
            changed.notify_all();
        }
        std::size_t keep = 0;
        const std::size_t left = static_cast<std::size_t>( text.end() - from );
        if( tokensPending > 0 )
            for( std::size_t n = std::min( left, kTokenBytes - 1 ); n > 0 && keep == 0; --n )
                if( std::equal( text.end() - static_cast<std::ptrdiff_t>( n ), text.end(), token ) ) keep = n;
        held.assign( text.end() - static_cast<std::ptrdiff_t>( keep ), text.end() );
        push( lock, text.data() + ( from - text.begin() ), left - keep );
    }

    /* Marks the place in the local pipe up to which everything was written before this call. */
    bool sendMarker()
    {
        {
            std::lock_guard<std::mutex> lock( mutex );
            if( !drainerStarted || drainerDone ) return false;
            ++tokensPending;
        }
        if( writeLocal( localWrite, token, kTokenBytes ) ) return true;
        std::lock_guard<std::mutex> lock( mutex );
        --tokensPending;
        return false;
    }

    /* Locked. True: what was written before the marker is in the FIFO, or counted. */
    bool awaitMarker( std::unique_lock<std::mutex> &lock, Clock::time_point deadline )
    {
        return waitUntil( changed, lock, deadline, [this] { return tokensPending == 0 || drainerDone; } ) && tokensPending == 0;
    }

    /* After sendMarker(). What the reader does not have at the deadline it does not get any more; push() refuses it what comes
     * later while settleAll() waits. */
    void awaitReader( Clock::time_point deadline )
    {
        std::unique_lock<std::mutex> lock( mutex );
        const auto isThrough = [this] { return size == 0 && inFlight == 0; };
        waitUntil( changed, lock, deadline, [&] { return writerStops() || ( ( tokensPending == 0 || drainerDone ) && isThrough() ); } );
        if( !writerStops() && !isThrough() ) retire( Reason::Backpressure );
    }

    /* After awaitReader() of every stream. A marker that does not come back says that text may still be in the local pipe: such
     * a stream is not called delivered, it is retired. */
    void settle( Clock::time_point markerDeadline )
    {
        std::unique_lock<std::mutex> lock( mutex );
        markerSeen = markerSent && awaitMarker( lock, markerDeadline );
        if( !markerSeen && !writerStops() ) retire( Reason::Backpressure );
    }

    /* Locked on entry and exit. Waits kWriterAbortMs for the writer thread to end. */
    void stopWriter( std::unique_lock<std::mutex> &lock )
    {
        const Clock::time_point deadline = Clock::now() + Ms( kWriterAbortMs );
        changed.notify_all();
        while( !writerDone && Clock::now() < deadline )
        {
            /* again and again: on Windows a cancel that comes just before the blocking call starts does nothing */
            if( reason != Reason::None ) abortWriter();
            waitUntil( changed, lock, std::min( deadline, Clock::now() + Ms( 5 ) ), [this] { return writerDone; } );
        }
#ifdef _WIN32
        /* Nothing to cancel in all that time: the thread is held up between the decision to write and the write, and would
         * still write when the reader is back. So it ends here, as the end of the process would end it. In an attempt it owns
         * no lock and no memory: this mutex is ours, and WriteFile takes the thread's own buffer. */
        if( writerDone || !inAttempt || reason == Reason::None || !TerminateThread( writer, 0 ) ) return;
        if( WaitForSingleObject( writer, kWriterAbortMs ) != WAIT_OBJECT_0 ) return; /* in a driver: abandoned */
        writerDone = true;
        delete writerStart; /* never the last reference: the caller holds one */
        writerStart = nullptr;
#endif
    }

    /* The writer thread ends. Bounded: a write that cannot be given up is left behind with its own reference to this
     * object, and with nothing of the application. */
    void endWriter()
    {
        std::unique_lock<std::mutex> lock( mutex );
        if( !writerStarted || writerAbandoned ) return;
        stopWriter( lock );
        writerAbandoned = !writerDone;
        writerStarted = false;
        lock.unlock();
        reap( writer, !writerAbandoned );
    }

    void endDrainer()
    {
        {
            std::lock_guard<std::mutex> lock( mutex );
            if( !drainerStarted ) return;
            stopDrainer = true;
        }
        const bool sent = sendMarker();
        std::unique_lock<std::mutex> lock( mutex );
        if( sent && awaitMarker( lock, Clock::now() + Ms( 1000 ) ) ) changed.wait_for( lock, Ms( 1000 ), [this] { return drainerDone; } );
        const bool done = drainerDone;
        drainerStarted = false;
        lock.unlock();
        reap( drainer, done );
    }

#ifdef _WIN32
    static void reap( HANDLE thread, bool done ) { if( done ) WaitForSingleObject( thread, kWriterAbortMs ); }
#else
    static void reap( pthread_t, bool ) {} /* created detached: nothing to collect */
#endif
};

void leave( void *argument )
{
    ThreadStart *start = static_cast<ThreadStart *>( argument );
    {
        std::lock_guard<std::mutex> lock( start->mirror->mutex );
        ( start->role == Role::Writer ? start->mirror->writerDone : start->mirror->drainerDone ) = true;
        start->mirror->changed.notify_all();
    }
    delete start;
}

#ifdef _WIN32
unsigned __stdcall threadMain( void *argument )
{
    ThreadStart *start = static_cast<ThreadStart *>( argument );
    if( start->role == Role::Writer ) writerMain( start->mirror.get() );
    else drainerMain( start->mirror.get() );
    leave( argument );
    return 0;
}

bool startThread( const std::shared_ptr<Mirror> &mirror, Role role )
{
    ThreadStart *start = new ThreadStart{ mirror, role };
    std::lock_guard<std::mutex> lock( mirror->mutex );
    const uintptr_t thread = _beginthreadex( nullptr, 0, &threadMain, start, 0, nullptr );
    if( !thread ) { delete start; return false; }
    if( role == Role::Writer ) mirror->writerStart = start;
    ( role == Role::Writer ? mirror->writer : mirror->drainer ) = reinterpret_cast<HANDLE>( thread );
    return true;
}
#else
extern "C" void *batchConsoleGuardThreadMain( void *argument )
{
    int before = 0;
    pthread_setcancelstate( PTHREAD_CANCEL_DISABLE, &before );
    blockSignalsInThisThread();
    ThreadStart *start = static_cast<ThreadStart *>( argument );
    pthread_cleanup_push( &leave, argument );
    if( start->role == Role::Writer ) writerMain( start->mirror.get() );
    else drainerMain( start->mirror.get() );
    pthread_cleanup_pop( 1 );
    return nullptr;
}

bool startThread( const std::shared_ptr<Mirror> &mirror, Role role )
{
    ThreadStart *start = new ThreadStart{ mirror, role };
    pthread_t thread;
    pthread_attr_t attributes;
    bool started = pthread_attr_init( &attributes ) == 0;
    if( started )
    {
        started = pthread_attr_setdetachstate( &attributes, PTHREAD_CREATE_DETACHED ) == 0
               && pthread_create( &thread, &attributes, &batchConsoleGuardThreadMain, start ) == 0;
        pthread_attr_destroy( &attributes );
    }
    if( !started ) { delete start; return false; }
    ( role == Role::Writer ? mirror->writer : mirror->drainer ) = thread;
    return true;
}
#endif

void drainerMain( Mirror *m )
{
    char data[16384];
    for( ;; )
    {
        const long got = readLocal( m->localRead, data, sizeof data );
        if( got < 0 ) return;
#ifndef _WIN32
        if( got == 0 ) return; /* on Windows a write of no bytes reads as 0; the end is an error there */
#endif
        m->absorb( data, static_cast<std::size_t>( got ) );
        std::lock_guard<std::mutex> lock( m->mutex );
        if( m->stopDrainer && m->tokensPending == 0 ) return;
    }
}

/* The next bytes for the reader: one line, or a part of a long one. 0: no more. */
std::size_t takeForReader( Mirror *m, char *data )
{
    std::unique_lock<std::mutex> lock( m->mutex );
    m->changed.wait( lock, [m] { return m->writerStops() || m->size > 0; } );
    if( m->writerStops() ) return 0;
    std::size_t bytes = 0;
    const std::size_t most = std::min( m->size, kWriteBytes );
    while( bytes < most )
    {
        data[bytes] = m->fifo[( m->head + bytes ) % kFifoBytes];
        if( data[bytes++] == '\n' ) break;
    }
    m->head = ( m->head + bytes ) % kFifoBytes;
    m->size -= bytes;
    m->inFlight = bytes;
    m->changed.notify_all(); /* room */
    return bytes;
}

/* False: retired meanwhile, no further write. */
bool startAttempt( Mirror *m )
{
    std::lock_guard<std::mutex> lock( m->mutex );
    if( m->reason != Reason::None ) return false;
    ++m->attempts;
    m->inAttempt = true;
    return true;
}

/* False: the stream is over. */
bool account( Mirror *m, long result )
{
    std::lock_guard<std::mutex> lock( m->mutex );
    m->inAttempt = false;
    if( result == kWriteCancelled ) return m->reason == Reason::None; /* its bytes stay unconfirmed */
    const std::size_t taken = result > 0 ? std::min( static_cast<std::size_t>( result ), m->inFlight ) : 0;
    m->inFlight -= taken;
    m->delivered += taken;
    if( m->reason == Reason::None && result >= 0 )
    {
        if( taken == 0 ) return true;
        if( ( m->takenSinceRefill += taken ) >= kRoomRefillBytes || ( m->inFlight == 0 && m->size == 0 ) )
        {
            m->roomWaitLeft = Ms( kRoomWaitMs );
            m->refilledAt = Clock::now();
            m->takenSinceRefill = 0;
        }
        m->changed.notify_all();
        return true;
    }
    /* retired meanwhile, or an error: what this write did not take is lost, and that is known now */
    m->unconfirmed = 0;
    m->undelivered += m->inFlight;
    m->inFlight = 0;
    if( m->reason == Reason::None )
    {
        m->reason = result == -1 ? Reason::BrokenPipe : Reason::WriteError;
        m->undelivered += m->size;
        m->size = 0;
        m->head = 0;
    }
    m->changed.notify_all();
    return false;
}

void writerMain( Mirror *m )
{
    char data[kWriteBytes];
    for( ;; )
    {
        const std::size_t bytes = takeForReader( m, data );
        if( bytes == 0 ) return;
        for( std::size_t at = 0; at < bytes; )
        {
            if( !startAttempt( m ) ) return;
            const long result = s_destinationWrite ? s_destinationWrite( m->seamStream(), data + at, bytes - at )
                                                   : writeDestination( m->destination, data + at, bytes - at );
            if( !account( m, result ) ) return;
            if( result > 0 ) at += static_cast<std::size_t>( result );
        }
    }
}

/* ---- the process's two streams ------------------------------------------------------------------------------------- */

struct Guard
{
    std::mutex mutex;
    bool installed = false;
    std::vector<std::shared_ptr<Mirror>> mirrors;
    Clock::duration budget = Ms( kFinalDrainMs );
};

/* Never destroyed: the drainer threads and the output of static destructors outlive every static object. */
Guard &guard()
{
    static Guard *const g = new Guard;
    return *g;
}

void makeToken( char *token )
{
    std::random_device random;
    for( std::size_t at = 0; at < kTokenBytes; at += sizeof( unsigned int ) )
    {
        const unsigned int value = random();
        std::memcpy( token + at, &value, std::min( sizeof value, kTokenBytes - at ) );
    }
    token[0] = '\0'; /* no text line holds it, so held bytes stay rare */
}

bool setUp( const std::shared_ptr<Mirror> &m, int firstFd, int secondFd )
{
    Early &early = s_early[m->hasStderr ? 1 : 0];
    if( early.failed ) return false;
    if( early.destination != kNoNative ) std::swap( m->destination, early.destination );
    else m->destination = duplicatePrivate( firstFd );
    if( m->destination == kNoNative || s_failSetup || !makeLocalPipe( &m->localRead, &m->localWrite ) ) return false;
    makeToken( m->token );
    if( !withoutPipeSignal( m->destination ) ) return false;
    m->drainerStarted = startThread( m, Role::Drainer );
    m->writerStarted = m->drainerStarted && startThread( m, Role::Writer );
    if( m->writerStarted ) forwardEarly( early, m->localWrite );
    bool ok = m->writerStarted && putUnder( firstFd, m->localWrite );
    if( ok && secondFd >= 0 && !putUnder( secondFd, m->localWrite ) )
    {
        putUnder( firstFd, m->destination );
        ok = false;
    }
    if( ok ) forwardEarly( early, m->localWrite ); /* what another thread wrote meanwhile */
    if( ok ) return true;
    {
        std::lock_guard<std::mutex> lock( m->mutex );
        m->finished = true;
    }
    m->endWriter();
    m->endDrainer();
    return false;
}

std::shared_ptr<Mirror> mirrorOf( Guard &g, Stream stream )
{
    for( const std::shared_ptr<Mirror> &m : g.mirrors )
        if( stream == Stream::Stdout ? m->hasStdout : m->hasStderr ) return m;
    return std::shared_ptr<Mirror>();
}

void flushStdio()
{
    std::fflush( stdout );
    std::fflush( stderr );
}

/* Locked. `last`: nothing is written after this that would need time of its own. */
void settleAll( Guard &g, bool last )
{
    if( g.mirrors.empty() ) return;
    const Clock::time_point from = Clock::now();
    /* The end of what is left is for the markers: they wait for this process only, never for a reader, so a stream whose reader
     * has everything is not given up because the other one used all its time. */
    const Clock::duration forMarkers = std::min<Clock::duration>( g.budget, Ms( kMarkerMs ) );
    const Clock::duration forReaders = g.budget - forMarkers;
    const Clock::time_point deadline = from + ( last ? forReaders : forReaders * 4 / 5 );
    const auto setDeadline = [&g]( Clock::time_point when )
    {
        for( const std::shared_ptr<Mirror> &m : g.mirrors )
        {
            std::lock_guard<std::mutex> lock( m->mutex );
            m->settleDeadline = when;
            m->changed.notify_all();
        }
    };
    setDeadline( deadline );
    flushStdio(); /* into the local pipes: the drainers empty them, by the deadline at the latest */
    for( const std::shared_ptr<Mirror> &m : g.mirrors ) m->markerSent = m->sendMarker(); /* all of them before the first wait */
    for( const std::shared_ptr<Mirror> &m : g.mirrors ) m->awaitReader( deadline ); /* all of them before a wait beyond it */
    for( const std::shared_ptr<Mirror> &m : g.mirrors ) m->settle( deadline + forMarkers );
    setDeadline( Clock::time_point::max() );
    g.budget -= std::min<Clock::duration>( g.budget, Clock::now() - from );
    for( const std::shared_ptr<Mirror> &m : g.mirrors )
    {
        bool retired = false;
        {
            std::lock_guard<std::mutex> lock( m->mutex );
            retired = m->reason != Reason::None;
        }
        if( retired ) m->endWriter(); /* so the counts below are final */
    }
}

/* Locked. */
void finishAll( Guard &g )
{
    settleAll( g, true );
    for( const std::shared_ptr<Mirror> &m : g.mirrors )
    {
        {
            std::lock_guard<std::mutex> lock( m->mutex );
            m->finished = true;
            m->changed.notify_all();
        }
        m->endWriter();
    }
}

} // namespace

void install()
{
    Guard &g = guard();
    std::lock_guard<std::mutex> lock( g.mutex );
    if( g.installed ) return;
    g.installed = true;
    g.budget = Ms( kFinalDrainMs );
    const int out = descriptorOf( stdout );
    const int err = descriptorOf( stderr );
    const auto isHeld = []( const Early &early ) { return early.destination != kNoNative || early.failed; };
    const bool held = isHeld( s_early[0] ) || isHeld( s_early[1] );
    const bool outPipe = isHeld( s_early[0] ) || s_earlyShared || isPipe( out );
    const bool errPipe = isHeld( s_early[1] ) || isPipe( err );
    if( !outPipe && !errPipe ) return;
    flushStdio();
    const bool shared = s_earlyShared || ( !held && outPipe && errPipe && samePipe( out, err ) );
    for( const bool isErr : { true, false } )
    {
        if( !( isErr ? errPipe : outPipe ) || ( shared && !isErr ) ) continue;
        std::shared_ptr<Mirror> m;
        try
        {
            m = std::make_shared<Mirror>();
            m->hasStderr = isErr;
            m->hasStdout = !isErr || shared;
            g.mirrors.reserve( 2 ); /* nothing can throw once the descriptors are changed */
            g.mirrors.push_back( m );
            if( setUp( m, isErr ? err : out, shared ? out : -1 ) ) continue;
        }
        catch( const std::exception & ) {} /* no memory: as a failed setup */
        /* No local pipe or no thread. Left as it is, the pipe could still end or stop the run, so the null device takes its
         * place. */
        if( m ) m->reason = Reason::SetupFailed; /* its threads, if one was started, have been ended */
        if( s_early[isErr ? 1 : 0].failed ) continue; /* holdEarlyOutput() did that, and libraries have opened files since */
        putNullUnder( isErr ? err : out );
        if( shared ) putNullUnder( out );
    }
    for( Early &early : s_early )
    {
        closeNative( early.destination ); /* only when its mirror could not be made */
        closeNative( early.text );
        early = Early{ kNoNative, kNoNative, 0, false };
    }
    s_earlyShared = false;
}

void holdEarlyOutput()
{
#ifdef __linux__
    const bool pipes[2] = { isPipe( STDOUT_FILENO ), isPipe( STDERR_FILENO ) };
    s_earlyShared = pipes[0] && pipes[1] && samePipe( STDOUT_FILENO, STDERR_FILENO );
    for( int i = 1; i >= 0; --i )
    {
        if( !pipes[i] || ( i == 0 && s_earlyShared ) ) continue;
        const int fd = i == 0 ? STDOUT_FILENO : STDERR_FILENO;
        Early &early = s_early[i];
        early.destination = duplicatePrivate( fd );
        if( early.destination != kNoNative ) early.text = makeMemoryFile();
        /* both descriptors share the file's position then, so the order of the two streams is kept */
        if( early.text != kNoNative && putUnder( fd, early.text ) && ( !s_earlyShared || putUnder( STDOUT_FILENO, early.text ) ) ) continue;
        closeNative( early.destination );
        closeNative( early.text );
        early = Early{ kNoNative, kNoNative, 0, true };
        putNullUnder( fd );
        if( s_earlyShared ) putNullUnder( STDOUT_FILENO );
    }
#endif
}

bool installed()
{
    Guard &g = guard();
    std::lock_guard<std::mutex> lock( g.mutex );
    return g.installed;
}

void settle( bool last )
{
    Guard &g = guard();
    std::lock_guard<std::mutex> lock( g.mutex );
    settleAll( g, last );
}

bool neverWaits( Stream stream )
{
    Guard &g = guard();
    std::lock_guard<std::mutex> lock( g.mutex );
    const std::shared_ptr<Mirror> m = mirrorOf( g, stream );
    if( !m ) return isDiskFile( descriptorOf( stream == Stream::Stdout ? stdout : stderr ) );
    std::lock_guard<std::mutex> inner( m->mutex );
    return m->reason == Reason::None;
}

std::vector<Trace> takeTraces()
{
    Guard &g = guard();
    std::lock_guard<std::mutex> lock( g.mutex );
    std::vector<Trace> traces;
    for( const std::shared_ptr<Mirror> &m : g.mirrors )
    {
        std::lock_guard<std::mutex> inner( m->mutex );
        if( m->reason == Reason::None || m->reported ) continue;
        m->reported = true;
        std::string line = "[BATCH] WARNING STREAM_DISABLED stream=";
        line += m->hasStdout && m->hasStderr ? "stdout+stderr" : m->hasStderr ? "stderr" : "stdout";
        line += std::string( " reason=" ) + reasonText( m->reason ) + " undelivered_bytes="
              /* the null device counts nothing, and neither does text that nobody has seen yet */
              + ( m->reason == Reason::SetupFailed || !m->markerSeen ? std::string( "unknown" ) : std::to_string( m->undelivered ) );
        if( m->unconfirmed > 0 ) line += " unconfirmed_bytes=" + std::to_string( m->unconfirmed );
        traces.push_back( Trace{ m->seamStream(), line + "\n" } );
    }
    return traces;
}

void finish()
{
    Guard &g = guard();
    std::lock_guard<std::mutex> lock( g.mutex );
    finishAll( g );
}

void uninstall()
{
    Guard &g = guard();
    std::lock_guard<std::mutex> lock( g.mutex );
    if( !g.installed ) return;
    finishAll( g );
    for( const std::shared_ptr<Mirror> &m : g.mirrors )
    {
        if( m->hasStdout && m->destination != kNoNative ) putUnder( descriptorOf( stdout ), m->destination );
        if( m->hasStderr && m->destination != kNoNative ) putUnder( descriptorOf( stderr ), m->destination );
        m->endDrainer();
    }
    g.mirrors.clear();
    g.installed = false;
}

bool isRegularFile( int fd ) { return isDiskFile( fd ); }

void makePrivate( int fd )
{
#ifdef _WIN32
    const Native h = nativeOf( fd );
    if( h ) SetHandleInformation( h, HANDLE_FLAG_INHERIT, 0 );
#else
    const int flags = fd < 0 ? -1 : ::fcntl( fd, F_GETFD );
    if( flags >= 0 ) ::fcntl( fd, F_SETFD, flags | FD_CLOEXEC );
#endif
}

Stats statsForTest( Stream stream )
{
    Guard &g = guard();
    std::lock_guard<std::mutex> lock( g.mutex );
    Stats stats;
    const std::shared_ptr<Mirror> m = mirrorOf( g, stream );
    if( !m ) return stats;
    std::lock_guard<std::mutex> inner( m->mutex );
    stats.attempts = m->attempts;
    stats.delivered = m->delivered;
    stats.writerAbandoned = m->writerAbandoned;
    return stats;
}

void setDestinationWriteForTest( DestinationWriteFn fn ) { s_destinationWrite = fn; }
void failSetupForTest( bool fail ) { s_failSetup = fail; }

} // namespace batch_console_guard
