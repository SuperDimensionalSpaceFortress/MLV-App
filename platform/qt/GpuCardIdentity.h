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

/*! PLAYBACK-BACKEND-SETTING-UI-1 r15 (Grok G9): tests only. Runs between the read worker's start and its detach; a
 *  std::system_error it throws stands for a detach that failed (detachOrKeep keeps the worker). nullptr turns it off. */
void setBeforeDetachForTesting(void (*hook)(void));

} // namespace GpuCardIdentity

#endif // GPU_CARD_IDENTITY_H
