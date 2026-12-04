/*!
 * \file GpuCardIdentity.h
 * \brief PLAYBACK-BACKEND-SETTING-UI-1 r5: the names and driver version of this machine's NVIDIA cards, without a GL
 *        surface, a window or a CUDA call. GpuDeviceLossBreaker reads it at a start that has a safe start stored.
 */
#ifndef GPU_CARD_IDENTITY_H
#define GPU_CARD_IDENTITY_H

#include "GpuDeviceLossBreakerCore.h"

#include <vector>

namespace GpuCardIdentity
{

/*! Windows: the display adapters (DXGI), read on a worker thread and waited for at most timeoutMs. Empty when nothing
 *  could be read in time, when there is no NVIDIA card, and on every other platform: the caller reads empty as unknown. */
std::vector<GpuDeviceLossBreakerCore::GpuIdentity> readNvidiaCards(int timeoutMs);

} // namespace GpuCardIdentity

#endif // GPU_CARD_IDENTITY_H
