/*!
 * \file GpuCardIdentity.h
 * \brief PLAYBACK-BACKEND-SETTING-UI-1 r5: the names and driver version of this machine's NVIDIA cards, without a GL
 *        surface, a window or a CUDA call. GpuDeviceLossBreaker reads it at a start that has a safe start stored.
 */
#ifndef GPU_CARD_IDENTITY_H
#define GPU_CARD_IDENTITY_H

#include "GpuDeviceLossBreakerCore.h"

#include <QString>

#include <vector>

namespace GpuCardIdentity
{

struct HardwareGpuProbe
{
    bool complete = false;
    bool hasHardwareAdapter = false;
    QString adapterDescription;
    QString unavailableReason;
};

/*! Windows: the display adapters (DXGI), read on a worker thread and waited for at most timeoutMs. Empty when nothing
 *  could be read in time, when there is no NVIDIA card, and on every other platform: the caller reads empty as unknown. */
std::vector<GpuDeviceLossBreakerCore::GpuIdentity> readNvidiaCards(int timeoutMs);

/*! PLAYBACK-BACKEND-SETTING-UI-1 r20 (adversary a3ad0e1d:A7): the same read with its completion (CardRead::complete): the end
 *  of the adapter list was reached and at least one hardware adapter was read. readNvidiaCards() is its card list. */
GpuDeviceLossBreakerCore::CardRead readNvidiaCardInventory(int timeoutMs);

/*! Hybrid CPU-decode + OpenGL display shader: checks whether at least one non-software hardware display adapter
 *  (NVIDIA, AMD, Intel, etc.) capable of OpenGL 3.3+ Compatibility Profile is available, without creating a GL
 *  surface or calling CUDA. Software adapters (DXGI_ADAPTER_FLAG_SOFTWARE, Microsoft Basic Render Driver, WARP,
 *  llvmpipe, SwiftShader, GDI Generic) are rejected. On macOS Cocoa (which exposes only 2.1 Legacy or 3.2/4.1
 *  Core Profile, never 3.3 Compatibility), reports unavailable cleanly at startup. */
HardwareGpuProbe probeHardwareDisplayAdapter(int timeoutMs);

/*! Tests only. Runs on the starting thread right after the read worker was started; nullptr turns it off. The worker is created
 *  detached, so there is no detach any more; the name is from the time when there was one. */
void setBeforeDetachForTesting(void (*hook)(void));

} // namespace GpuCardIdentity

#endif // GPU_CARD_IDENTITY_H
