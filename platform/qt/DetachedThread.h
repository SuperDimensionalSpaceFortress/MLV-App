/*!
 * \file DetachedThread.h
 * \brief Starts a bounded-wait worker as a detached thread, and waits for its answer on the steady clock.
 */

#ifndef DETACHEDTHREAD_H
#define DETACHEDTHREAD_H

#include <atomic>
#include <chrono>
#include <memory>
#include <thread>
#include <utility>

#include <pthread.h>

/* THREAD-DETACH-AND-UNBOUNDED-WAITS-1188-1: the thread is created detached and never detached afterwards, as add_mlv_cache_thread
 * does. When a thread is detached after its function has ended, winpthreads recycles its thread record while the thread is still
 * leaving, and the next thread then shares that record (a hang or a crash at the start of the app). std::thread has no way to
 * create a thread detached. False: no thread was started, and body never runs. */
template <typename Body>
void * detachedThreadEntry( void * opaque ) noexcept
{
    const std::unique_ptr<Body> body( static_cast<Body *>( opaque ) );
    ( *body )();
    return nullptr;
}

template <typename Body>
bool startDetached( Body body )
{
    std::unique_ptr<Body> owned( new Body( std::move( body ) ) );
    pthread_attr_t attr;
    if( pthread_attr_init( &attr ) != 0 ) return false;
    pthread_t thread;
    const bool started = pthread_attr_setdetachstate( &attr, PTHREAD_CREATE_DETACHED ) == 0
        && pthread_create( &thread, &attr, detachedThreadEntry<Body>, owned.get() ) == 0;
    (void)pthread_attr_destroy( &attr );
    if( started ) (void)owned.release();   // the thread owns it now
    return started;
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
