/*!
 * \file GpuCardIdentity.cpp
 * \brief See GpuCardIdentity.h.
 */
#include "GpuCardIdentity.h"

#include <QtGlobal>

#ifdef Q_OS_WIN
#include "DetachedThread.h"

#include <QString>

#include <atomic>
#include <chrono>
#include <memory>
#include <mutex>
#include <system_error>
#include <thread>
#include <utility>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <dxgi.h>
#endif

namespace GpuCardIdentity
{

#ifdef Q_OS_WIN

namespace
{

namespace core = GpuDeviceLossBreakerCore;

typedef HRESULT (WINAPI * CreateFactoryFn)(REFIID, void **);

// Local copies: no import library for the ids is linked.
const GUID kIidDxgiFactory1 = {0x770aae78, 0xf26f, 0x4dba, {0xa8, 0x29, 0x25, 0x3c, 0x83, 0xd1, 0xb3, 0x87}};
const GUID kIidDxgiDevice = {0x54ec77fa, 0x1377, 0x44e6, {0x8c, 0x32, 0x88, 0xfd, 0x5f, 0x44, 0xc8, 0x4c}};
constexpr UINT kNvidiaVendorId = 0x10DE;
constexpr UINT kMaxAdapters = 32;

// r15 (Grok G9 on 457da1a1): tests only, run between the read worker's start and its detach (a throw = a failed detach)
std::atomic<void (*)(void)> g_beforeDetachForTesting{nullptr};

// PLAYBACK-BACKEND-SETTING-UI-1 r18 (adversary 383db220:A6 sibling): true once the read's shared deadline has come. No
// blocking stage (the DLL load, the factory, each adapter) starts then: its answer could only be late, and a stage the waiter
// has given up on still runs inside the driver. A read stopped part way is incomplete, so unknown.
bool pastDeadline(std::chrono::steady_clock::time_point deadline)
{
    return std::chrono::steady_clock::now() >= deadline;
}

// r20 (adversary a3ad0e1d:A7): the answer keeps its completion (core::CardRead), so a complete list without an NVIDIA card is
// no longer the same empty answer as a read that failed.
core::CardRead enumerateNvidiaCards(std::chrono::steady_clock::time_point deadline)
{
    core::CardRead read;
    std::vector<core::GpuIdentity> & cards = read.cards;
    if (pastDeadline(deadline)) return read;
    // System32 only, never the application directory. Not freed: Qt and the display drivers use the same DLL.
    HMODULE dll = LoadLibraryExW(L"dxgi.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!dll) return read;
    // PLAYBACK-BACKEND-SETTING-UI-1 r19 (adversary 6a14e44d:A3): a load that returned after the deadline resolves nothing
    if (pastDeadline(deadline)) return read;
    const CreateFactoryFn createFactory =
        reinterpret_cast<CreateFactoryFn>(reinterpret_cast<void *>(GetProcAddress(dll, "CreateDXGIFactory1")));
    if (!createFactory) return read;
    if (pastDeadline(deadline)) return read;
    IDXGIFactory1 * factory = nullptr;
    if (FAILED(createFactory(kIidDxgiFactory1, reinterpret_cast<void **>(&factory))) || !factory) return read;
    // All or nothing: a card that is there but could not be read must not look like a card that is gone.
    bool complete = false;
    int hardwareAdapters = 0;   // r20 (a3ad0e1d:A7): a list of software adapters only (a remote session) proves nothing
    for (UINT i = 0; i < kMaxAdapters; ++i)
    {
        if (pastDeadline(deadline)) break;   // incomplete: cleared below
        IDXGIAdapter1 * adapter = nullptr;
        const HRESULT found = factory->EnumAdapters1(i, &adapter);
        if (FAILED(found) || !adapter)
        {
            complete = found == DXGI_ERROR_NOT_FOUND;   // the end of the list
            break;
        }
        DXGI_ADAPTER_DESC1 desc = {};
        // r18 (adversary a3ad0e1d:A1 sibling): the adapter's own reads are driver calls too; none starts after the deadline
        if (pastDeadline(deadline)) { adapter->Release(); break; }   // incomplete: cleared below
        bool readable = SUCCEEDED(adapter->GetDesc1(&desc));
        if (readable && !(desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)) ++hardwareAdapters;
        if (readable && desc.VendorId == kNvidiaVendorId && !(desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE))
        {
            // CheckInterfaceSupport reports the installed user-mode driver's version; no device is created.
            LARGE_INTEGER version = {};
            if (pastDeadline(deadline)) { adapter->Release(); break; }   // incomplete: cleared below
            readable = SUCCEEDED(adapter->CheckInterfaceSupport(kIidDxgiDevice, &version));
            desc.Description[sizeof(desc.Description) / sizeof(desc.Description[0]) - 1] = L'\0';
            core::GpuIdentity card;
            card.renderer = GpuFieldTelemetryCore::sanitize(QString::fromWCharArray(desc.Description).toStdString(), 96);
            card.driver = core::nvidiaDriverFromWindowsVersion(HIWORD(version.LowPart), LOWORD(version.LowPart));
            readable = readable && core::identityKnown(card);
            if (readable) cards.push_back(card);
        }
        adapter->Release();
        if (!readable) break;
    }
    factory->Release();
    read.complete = complete && hardwareAdapters > 0;
    if (!read.complete) cards.clear();
    return read;
}

bool adapterDescriptionIsSoftware(const QString & description)
{
    const QString normalized = description.trimmed().toLower();
    return normalized.contains(QStringLiteral("llvmpipe"))
        || normalized.contains(QStringLiteral("softpipe"))
        || normalized.contains(QStringLiteral("software rasterizer"))
        || normalized.contains(QStringLiteral("software renderer"))
        || normalized.contains(QStringLiteral("swiftshader"))
        || normalized.contains(QStringLiteral("warp"))
        || normalized.contains(QStringLiteral("microsoft basic render"))
        || normalized.contains(QStringLiteral("gdi generic"));
}

HardwareGpuProbe enumerateHardwareDisplayAdapter(std::chrono::steady_clock::time_point deadline)
{
    HardwareGpuProbe result;
    if (pastDeadline(deadline)) return result;
    struct ModuleGuard
    {
        HMODULE handle;
        ~ModuleGuard() { if (handle) FreeLibrary(handle); }
    };
    ModuleGuard dll{ LoadLibraryExW(L"dxgi.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32) };
    if (!dll.handle) return result;
    if (pastDeadline(deadline)) return result;
    const CreateFactoryFn createFactory =
        reinterpret_cast<CreateFactoryFn>(reinterpret_cast<void *>(GetProcAddress(dll.handle, "CreateDXGIFactory1")));
    if (!createFactory) return result;
    if (pastDeadline(deadline)) return result;
    IDXGIFactory1 * factory = nullptr;
    if (FAILED(createFactory(kIidDxgiFactory1, reinterpret_cast<void **>(&factory))) || !factory) return result;
    bool complete = false;
    for (UINT i = 0; i < kMaxAdapters; ++i)
    {
        if (pastDeadline(deadline)) break;
        IDXGIAdapter1 * adapter = nullptr;
        const HRESULT found = factory->EnumAdapters1(i, &adapter);
        if (FAILED(found) || !adapter)
        {
            complete = found == DXGI_ERROR_NOT_FOUND;
            break;
        }
        DXGI_ADAPTER_DESC1 desc = {};
        if (pastDeadline(deadline)) { adapter->Release(); break; }
        const bool readable = SUCCEEDED(adapter->GetDesc1(&desc));
        adapter->Release();
        if (!readable) break;
        if (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) continue;
        desc.Description[sizeof(desc.Description) / sizeof(desc.Description[0]) - 1] = L'\0';
        const QString name = QString::fromWCharArray(desc.Description).trimmed();
        if (adapterDescriptionIsSoftware(name)) continue;
        result.hasHardwareAdapter = true;
        if (result.adapterDescription.isEmpty()) result.adapterDescription = name;
        complete = true;
        break;
    }
    factory->Release();
    result.complete = complete;
    return result;
}

struct HardwareRead
{
    std::mutex mutex;
    std::atomic<bool> finished{false};
    steady_poll::PublishStamp published;
    HardwareGpuProbe probe;
};

struct Read
{
    std::mutex mutex;
    std::atomic<bool> finished{false};   // r17 (f117acbd:A1 sibling): read with no lock; stored outside the mutex
    // r18 (adversary 383db220:A1 sibling): no stamp taken before the release store; steady_poll::waitSteadyPolled decides
    // "published by the deadline", and (a3ad0e1d:A2) a stamp taken AFTER the store keeps a list seen late but released in time
    steady_poll::PublishStamp published;
    core::CardRead cards;
};

} // namespace

std::vector<GpuDeviceLossBreakerCore::GpuIdentity> readNvidiaCards(int timeoutMs)
{
    return readNvidiaCardInventory(timeoutMs).cards;
}

GpuDeviceLossBreakerCore::CardRead readNvidiaCardInventory(int timeoutMs)
{
    // Detached and shared: a driver that never answers costs the wait, not the start.
    const std::shared_ptr<Read> read = std::make_shared<Read>();
    const std::chrono::steady_clock::time_point deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    std::thread * worker = nullptr;
    try
    {
        worker = new std::thread([read, deadline]() {
            // r18 (adversary 383db220:A6 sibling): a worker first scheduled after the deadline starts no read; one that stops
            // here publishes nothing, so the waiter reads unknown
            if (pastDeadline(deadline)) return;
            core::CardRead cards = enumerateNvidiaCards(deadline);
            {
                std::lock_guard<std::mutex> lock(read->mutex);
                read->cards = std::move(cards);
            }
            // r16: polled on the steady clock, nothing to notify. r17 (f117acbd:A1 sibling): published after the mutex is let go
            read->finished.store(true, std::memory_order_release);
            read->published.stampAfterPublishing();   // r18 (adversary a3ad0e1d:A2 sibling)
        });
    }
    catch (const std::system_error &)
    {
        return core::CardRead();   // no thread: unknown
    }
    // r14 (adversary pass 25 A1 sibling on 471437e3): a detach that throws keeps the started read, never std::terminate
    (void)detachOrKeep(worker, g_beforeDetachForTesting.load());
    // PLAYBACK-BACKEND-SETTING-UI-1 r16 (adversary pass 28 A1 sibling on 62bcf2f0): a steady poll, never a wait_until that
    // MinGW hands to the wall clock
    // r17 (adversary f117acbd:A1 sibling): the peek takes no lock, and a read with no answer by the deadline returns without
    // locking: a worker paused inside its publication held read->mutex and kept this thread past the 2000 ms bound
    const bool answered = steady_poll::waitSteadyPolled([&read]() {
        return read->finished.load(std::memory_order_acquire);
    }, deadline) || read->published.publishedBy(deadline);   // r18 (adversary a3ad0e1d:A2 sibling): seen late, released in time
    // PLAYBACK-BACKEND-SETTING-UI-1 r10 (adversary A4 sibling on 71e67f52; e8b135b5:A3): a list published after the deadline
    // is unknown, even when this thread sees it on waking. r18 (adversary 383db220:A1 sibling): answered is false for it; the
    // time the worker used to stamp before its release store let a list published at 2005 ms (stamp 1999 ms) through.
    if (!answered) return core::CardRead();
    std::unique_lock<std::mutex> lock(read->mutex);
    return read->cards;
}

HardwareGpuProbe probeHardwareDisplayAdapter(int timeoutMs)
{
    const std::shared_ptr<HardwareRead> read = std::make_shared<HardwareRead>();
    const std::chrono::steady_clock::time_point deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    std::thread * worker = nullptr;
    try
    {
        worker = new std::thread([read, deadline]() {
            if (pastDeadline(deadline)) return;
            HardwareGpuProbe probe = enumerateHardwareDisplayAdapter(deadline);
            {
                std::lock_guard<std::mutex> lock(read->mutex);
                read->probe = std::move(probe);
            }
            read->finished.store(true, std::memory_order_release);
            read->published.stampAfterPublishing();
        });
    }
    catch (const std::system_error &)
    {
        return HardwareGpuProbe();
    }
    (void)detachOrKeep(worker, g_beforeDetachForTesting.load());
    const bool answered = steady_poll::waitSteadyPolled([&read]() {
        return read->finished.load(std::memory_order_acquire);
    }, deadline) || read->published.publishedBy(deadline);
    if (!answered) return HardwareGpuProbe();
    std::unique_lock<std::mutex> lock(read->mutex);
    return read->probe;
}

void setBeforeDetachForTesting(void (*hook)(void))
{
    g_beforeDetachForTesting.store(hook);
}

#elif defined(__APPLE__)

std::vector<GpuDeviceLossBreakerCore::GpuIdentity> readNvidiaCards(int)
{
    return std::vector<GpuDeviceLossBreakerCore::GpuIdentity>();
}

GpuDeviceLossBreakerCore::CardRead readNvidiaCardInventory(int)
{
    return GpuDeviceLossBreakerCore::CardRead();
}

HardwareGpuProbe probeHardwareDisplayAdapter(int)
{
    // macOS Cocoa OpenGL provides only 2.1 Legacy or 3.2/4.1 Core Profile, never the
    // OpenGL 3.3+ Compatibility Profile required by MLVApp's GLSL display shaders.
    // Fail closed at startup so Auto stays on CPU and explicit OpenGL reports why
    // honestly instead of installing a GpuDisplayWindow that always falls back.
    HardwareGpuProbe probe;
    probe.complete = true;
    probe.hasHardwareAdapter = false;
    probe.unavailableReason = QStringLiteral("OpenGL 3.3 Compatibility unsupported on macOS");
    return probe;
}

void setBeforeDetachForTesting(void (*)(void))
{
}

#else

std::vector<GpuDeviceLossBreakerCore::GpuIdentity> readNvidiaCards(int)
{
    return std::vector<GpuDeviceLossBreakerCore::GpuIdentity>();
}

GpuDeviceLossBreakerCore::CardRead readNvidiaCardInventory(int)
{
    return GpuDeviceLossBreakerCore::CardRead();
}

HardwareGpuProbe probeHardwareDisplayAdapter(int)
{
    HardwareGpuProbe probe;
    probe.complete = true;
    probe.hasHardwareAdapter = true;
    probe.adapterDescription = QStringLiteral("system-gl");
    return probe;
}

void setBeforeDetachForTesting(void (*)(void))
{
}

#endif

} // namespace GpuCardIdentity
