#include "curve_engine_faults.h"

#ifdef _WIN32

#include "../../src/mlv_include.h"

#include <atomic>
#include <new>

#include <windows.h>

using curve_engine_faults::HueCallRecorder;
using curve_engine_faults::MemoryRefusal;

namespace {
/* The thread whose requests are refused or whose calls are recorded, 0 = none. Every allocation of the program reads the
 * first one. Nothing on that way may allocate or use thread_local: both would come back into the wrapped calls. */
std::atomic<DWORD> refusingThread{0};
std::atomic<DWORD> recordingThread{0};
/* Only that thread touches the rest. */
MemoryRefusal::Kind refusedKind;
std::size_t refusedBytes;
int requestsLeft;   // 0 = refused
HueCallRecorder *recorder;

bool isThisThread(const std::atomic<DWORD> &thread)
{
    const DWORD id = thread.load(std::memory_order_relaxed);
    return id != 0 && id == GetCurrentThreadId();
}

bool refuses(MemoryRefusal::Kind kind, std::size_t bytes)
{
    if( !isThisThread(refusingThread) || kind != refusedKind || requestsLeft == 0 ) return false;
    if( kind == MemoryRefusal::ScratchBuffer && bytes != refusedBytes ) return false;
    return --requestsLeft == 0;
}
} // namespace

extern "C" {
void *__real_malloc(std::size_t bytes);
void *__real__Znwy(std::size_t bytes);
void __real_processingSetHueVsCurves(processingObject_t *processing, int num, float *pXin, float *pYin, uint8_t channel);

/* The only definitions of these two in the program. The tests of the Look Assist sampler are asked first. */
void *__wrap_malloc(std::size_t bytes)
{
    if( look_assist_sampler_faults::refusesMalloc(bytes) || refuses(MemoryRefusal::ScratchBuffer, bytes) ) return nullptr;
    void *const memory = __real_malloc(bytes);
    look_assist_sampler_faults::gotFromMalloc(memory);
    return memory;
}

void *__wrap__Znwy(std::size_t bytes)
{
    look_assist_sampler_faults::beforeOperatorNew(bytes);
    if( refuses(MemoryRefusal::OperatorNew, bytes) ) throw std::bad_alloc();
    return __real__Znwy(bytes);
}

void __wrap_processingSetHueVsCurves(processingObject_t *processing, int num, float *pXin, float *pYin, uint8_t channel)
{
    if( isThisThread(recordingThread) ) recorder->calls.push_back({ channel, num });
    __real_processingSetHueVsCurves(processing, num, pXin, pYin, channel);
}
}

namespace curve_engine_faults {

MemoryRefusal::MemoryRefusal(Kind kind, int ordinal, std::size_t scratchBytes)
{
    refusedKind = kind;
    refusedBytes = scratchBytes;
    requestsLeft = ordinal;
    refusingThread.store(GetCurrentThreadId());
}

MemoryRefusal::~MemoryRefusal() { refusingThread.store(0); }

bool MemoryRefusal::refused() const { return requestsLeft == 0; }

HueCallRecorder::HueCallRecorder()
{
    recorder = this;
    recordingThread.store(GetCurrentThreadId());
}

HueCallRecorder::~HueCallRecorder() { recordingThread.store(0); }

} // namespace curve_engine_faults

#endif // _WIN32
