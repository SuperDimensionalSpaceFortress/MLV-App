/*!
 * \file DetachedThread.h
 * \brief PLAYBACK-BACKEND-SETTING-UI-1 r14: detach a bounded-wait worker without ever destroying a joinable std::thread.
 */

#ifndef DETACHEDTHREAD_H
#define DETACHEDTHREAD_H

#include <atomic>
#include <chrono>
#include <system_error>
#include <thread>

/* r14 (adversary pass 25 A1 on 471437e3): `std::thread(...).detach()` on a temporary called std::terminate when detach threw:
 * the temporary was still joinable when the unwind destroyed it, before the caller's catch ran. The worker's handle is now on
 * the heap. A detach that throws leaves the worker running and its handle kept for the life of the process (never destroyed
 * while joinable), so the worker still publishes into the caller's shared state as a detached one would, and the caller's own
 * deadline still bounds its wait. beforeDetach is a test seam that runs between the start and the detach: a std::system_error
 * it throws stands for a detach that failed. Returns true when the worker was detached (and its handle deleted). */
inline bool detachOrKeep( std::thread * worker, void ( *beforeDetach )( void ) = nullptr )
{
    try
    {
        if( beforeDetach ) beforeDetach();
        worker->detach();
    }
    catch( const std::system_error & )
    {
        return false;   // still joinable: kept, never destroyed
    }
    delete worker;
    return true;
}

/* r16 (adversary pass 28 A1 on 62bcf2f0, card PLAYBACK-BACKEND-PROBE-WAIT-WALL-CLOCK-1): the probe and card-read waits used
 * condition_variable::wait_until on a steady_clock deadline. Under MinGW libstdc++ (no pthread_cond_clockwait) that becomes a
 * system_clock deadline for winpthreads, so a wall clock stepped back during the wait stretched it by the step (60 s in the
 * finding) on the window's thread, before the window existed. waitSteadyPolled never hands a deadline to anything: it reads
 * finished() and the steady clock, and between reads sleeps a relative duration (sleep_for: nanosleep / Sleep, a duration, not
 * a time of day). Each requested sleep is one slice or exactly what is left of the deadline, in the steady clock's own units,
 * whichever is shorter: no requested sleep ends past the deadline (r16, adversary pass on 818f15a6 A1: rounding what was left up
 * to whole ms asked for up to 1 ms past a fractional deadline). The OS may still oversleep a request (timer granularity); that
 * delay is the platform's, not a deadline handed to a wall clock. It returns at the first steady read at or after the deadline,
 * or once finished() holds. r18 (adversary 383db220:A1 = 43ca31af:A2): true means "published by the deadline", decided here and
 * nowhere else. finished() is read BEFORE the clock, so an answer seen at steady read t was published at or before t, and it is
 * accepted only when t <= deadline. The callers used to compare a time the worker stamped BEFORE its release store (9999 ms)
 * with the deadline (10000 ms), so a publication at 10005 ms seen at 10012 ms passed; and a waiter that overslept past the
 * deadline returned true on any answer it then saw. now and sleep are test seams (a fake clock); the app uses the defaults. */
namespace steady_poll
{
typedef std::chrono::steady_clock::time_point ( *NowFn )( void );
typedef std::chrono::steady_clock::duration Duration;
typedef void ( *SleepFn )( Duration );
constexpr int kSliceMs = 2;
inline std::chrono::steady_clock::time_point steadyNow( void ) { return std::chrono::steady_clock::now(); }
inline void relativeSleep( Duration span ) { std::this_thread::sleep_for( span ); }

template <typename Finished>
bool waitSteadyPolled( Finished finished, std::chrono::steady_clock::time_point deadline, int sliceMs = kSliceMs,
                       NowFn now = steadyNow, SleepFn sleep = relativeSleep )
{
    if( sliceMs < 1 ) sliceMs = 1;
    const Duration slice = std::chrono::duration_cast<Duration>( std::chrono::milliseconds( sliceMs ) );
    for( ;; )
    {
        const bool done = finished();   // read first: an answer seen here was published by t
        const std::chrono::steady_clock::time_point t = now();
        if( done ) return t <= deadline;
        if( t >= deadline ) return false;
        // exactly what is left (positive here: t < deadline, no rounding), capped at one slice
        const Duration left = deadline - t;
        sleep( left < slice ? left : slice );
    }
}

/* r18 (adversary a3ad0e1d:A2): the poll alone refused an answer released at 9999 ms that a waiter oversleeping to 10012 ms saw
 * only after its 10000 ms deadline, so a timely probe wedged the session and a timely card list was dropped. The worker stamps
 * its own steady time right AFTER its release store of finished, so the stamp is at or after the publication: a stamp at or
 * before the deadline proves a timely publication, and a stamp not yet written proves nothing (refused). The waiter reads it
 * only when the poll did not see the answer by the deadline. Unlike the r17 time taken BEFORE the store, no late publication
 * can carry an early stamp. */
struct PublishStamp
{
    std::atomic<bool> stamped{ false };
    std::chrono::steady_clock::time_point at;
    void stampAfterPublishing( NowFn now = steadyNow )
    {
        at = now();
        stamped.store( true, std::memory_order_release );
    }
    bool publishedBy( std::chrono::steady_clock::time_point deadline ) const
    {
        return stamped.load( std::memory_order_acquire ) && at <= deadline;
    }
};
} // namespace steady_poll

#endif // DETACHEDTHREAD_H
