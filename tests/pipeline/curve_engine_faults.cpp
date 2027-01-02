#include "curve_engine_faults.h"

#ifdef _WIN32

#include "../../src/mlv_include.h"

#include <atomic>
#include <new>

#include <windows.h>

using curve_engine_faults::GradationInstallRefusal;
using curve_engine_faults::HueCallRecorder;
using curve_engine_faults::MemoryRefusal;

namespace {
/* The thread whose requests are refused or whose calls are recorded, 0 = none. Every allocation of the program reads the
 * first and the last one. Nothing on that way may allocate or use thread_local: both would come back into the wrapped
 * calls. */
std::atomic<DWORD> refusingThread{0};
std::atomic<DWORD> recordingThread{0};
std::atomic<DWORD> gradationThread{0};
std::atomic<DWORD> watchingThread{0};
/* Only that thread touches the rest. */
MemoryRefusal::Kind refusedKind;
std::size_t refusedBytes;
int requestsLeft;   // until the one to refuse; 0 = no more to refuse
bool requestRefused;
HueCallRecorder *recorder;
GradationInstallRefusal *gradationRefusal;
constexpr int kMostBlocks = 256;
void *blocks[kMostBlocks];
int blocksTaken, blocksHeld;   // a block that finds no place in the list stays held: a test then fails, it never passes

bool isThisThread(const std::atomic<DWORD> &thread)
{
    const DWORD id = thread.load(std::memory_order_relaxed);
    return id != 0 && id == GetCurrentThreadId();
}

bool refuses(MemoryRefusal::Kind kind, std::size_t bytes)
{
    if( !isThisThread(refusingThread) || kind != refusedKind || requestsLeft == 0 ) return false;
    if( kind == MemoryRefusal::ScratchBuffer && bytes != refusedBytes ) return false;
    requestRefused = --requestsLeft == 0;
    return requestRefused;
}

void blockTaken(void *block)
{
    if( !block || !isThisThread(watchingThread) ) return;
    ++blocksTaken;
    ++blocksHeld;
    for( void *&place : blocks )
        if( !place )
        {
            place = block;
            return;
        }
}

void blockFreed(void *block)
{
    if( !block || !isThisThread(watchingThread) ) return;
    for( void *&place : blocks )
        if( place == block )
        {
            place = nullptr;
            --blocksHeld;
            return;
        }
}
} // namespace

extern "C" {
void *__real_malloc(std::size_t bytes);
void __real_free(void *block);
void *__real__Znwy(std::size_t bytes);
int __real_processingSetGCurve(processingObject_t *processing, int num, float *pXin, float *pYin, uint8_t channel);
void __real_processingSetHueVsCurves(processingObject_t *processing, int num, float *pXin, float *pYin, uint8_t channel);

void *__wrap_malloc(std::size_t bytes)
{
    if( refuses(MemoryRefusal::ScratchBuffer, bytes) ) return nullptr;
    void *block = __real_malloc(bytes);
    blockTaken(block);
    return block;
}

void __wrap_free(void *block)
{
    blockFreed(block);
    __real_free(block);
}

void *__wrap__Znwy(std::size_t bytes)
{
    if( refuses(MemoryRefusal::OperatorNew, bytes) ) throw std::bad_alloc();
    return __real__Znwy(bytes);
}

int __wrap_processingSetGCurve(processingObject_t *processing, int num, float *pXin, float *pYin, uint8_t channel)
{
    if( !isThisThread(gradationThread) || channel != gradationRefusal->channel || num < 2 )
        return __real_processingSetGCurve(processing, num, pXin, pYin, channel);
    MemoryRefusal refusal(gradationRefusal->kind, gradationRefusal->ordinal, gradationRefusal->scratchBytes);
    const int answer = __real_processingSetGCurve(processing, num, pXin, pYin, channel);
    ++gradationRefusal->installs;
    if( refusal.refused() ) ++gradationRefusal->refused;
    return answer;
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
    requestRefused = false;
    refusingThread.store(GetCurrentThreadId());
}

MemoryRefusal::~MemoryRefusal() { refusingThread.store(0); }

bool MemoryRefusal::refused() const { return requestRefused; }

HueCallRecorder::HueCallRecorder()
{
    recorder = this;
    recordingThread.store(GetCurrentThreadId());
}

HueCallRecorder::~HueCallRecorder() { recordingThread.store(0); }

GradationInstallRefusal::GradationInstallRefusal(int c, MemoryRefusal::Kind k, int n, std::size_t bytes)
    : channel(c), kind(k), ordinal(n), scratchBytes(bytes)
{
    gradationRefusal = this;
    gradationThread.store(GetCurrentThreadId());
}

GradationInstallRefusal::~GradationInstallRefusal() { gradationThread.store(0); }

BlockWatch::BlockWatch()
{
    for( void *&place : blocks ) place = nullptr;
    blocksTaken = blocksHeld = 0;
    watchingThread.store(GetCurrentThreadId());
}

BlockWatch::~BlockWatch() { watchingThread.store(0); }

int BlockWatch::taken() const { return blocksTaken; }

int BlockWatch::held() const { return blocksHeld; }

} // namespace curve_engine_faults

#endif // _WIN32
