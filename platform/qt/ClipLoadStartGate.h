/*!
 * \file ClipLoadStartGate.h
 * \brief GUI-CLIP-LOAD-IO-OFF-THREAD-1 r12 (adversary 351d96d2 A3): the clip-load worker's start gate.
 *
 * Every filesystem query the worker makes before the native loader (the canonical sidecar and index lookups in
 * ClipLoadWorker.h, the CinemaDNG folder query in ClipLoadOpen.h) can block on a share and return after the deadline or
 * after the GUI abandoned the open. The worker sets this gate on its own thread for as long as the open may still go on;
 * each query asks it once it returns, so a query that returned late starts nothing more: no further query, and never the
 * native loader (which writes the MAPP index). Unset (every other thread, and the batch and pipeline callers): true.
 */

#ifndef CLIPLOADSTARTGATE_H
#define CLIPLOADSTARTGATE_H

#include <functional>

namespace clipload
{

inline std::function<bool()> &clipOpenStartGate()
{
    thread_local std::function<bool()> gate;
    return gate;
}

inline bool clipOpenMayStart()
{
    const std::function<bool()> &gate = clipOpenStartGate();
    return !gate || gate();
}

} // namespace clipload

#endif // CLIPLOADSTARTGATE_H
