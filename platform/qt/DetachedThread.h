/*!
 * \file DetachedThread.h
 * \brief PLAYBACK-BACKEND-SETTING-UI-1 r14: detach a bounded-wait worker without ever destroying a joinable std::thread.
 */

#ifndef DETACHEDTHREAD_H
#define DETACHEDTHREAD_H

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

#endif // DETACHEDTHREAD_H
