#ifndef MLV_APP_CURVE_ENGINE_FAULTS_H
#define MLV_APP_CURVE_ENGINE_FAULTS_H

/* CURVE-WIDGETS-KEEP-PREVIOUS-CLIP-CURVE-1: a seam in pipeline_tests only. pipeline_tests.pro links it with
 * --wrap=malloc, --wrap=_Znwy (operator new) and --wrap=processingSetHueVsCurves, as test_cache_thread_detach.cpp does
 * for its thread calls. So the real curve setters of raw_processing.c can be made to run out of memory, and the calls
 * into the hue setter can be read. Both work only on the thread that made the object, one object of a kind at a time.
 * Windows only, like the hosted job that runs this program. */

#include <cstddef>
#include <vector>

namespace curve_engine_faults {

/* While it lives, one request finds no memory: the ordinal-th (from 1) malloc of exactly scratchBytes, or the
 * ordinal-th operator new. Every other request is served. */
class MemoryRefusal
{
public:
    enum Kind { ScratchBuffer, OperatorNew };
    MemoryRefusal(Kind kind, int ordinal, std::size_t scratchBytes = 0);
    ~MemoryRefusal();
    MemoryRefusal(const MemoryRefusal &) = delete;
    MemoryRefusal &operator=(const MemoryRefusal &) = delete;

    bool refused() const;   // the request came and was refused
};

struct HueCall
{
    int channel;
    int points;
};

/* The processingSetHueVsCurves calls made while it lives, in order. They still reach the engine. */
class HueCallRecorder
{
public:
    HueCallRecorder();
    ~HueCallRecorder();
    HueCallRecorder(const HueCallRecorder &) = delete;
    HueCallRecorder &operator=(const HueCallRecorder &) = delete;

    std::vector<HueCall> calls;
};

} // namespace curve_engine_faults

/* LOOK-ASSIST-SAMPLER-FINISH-TIME-1: the sampler tests refuse memory through the same two wrapped calls, and a program can
 * define each only once. So curve_engine_faults.cpp defines them and asks these functions first. Each works only while its
 * own tests have armed it, and only on the thread they name. None may allocate or use thread_local. */
namespace look_assist_sampler_faults {

/* test_look_assist_sampler_process.cpp: throws std::bad_alloc when the thread is refused this request. */
void beforeOperatorNew(std::size_t bytes);

/* test_look_assist_sampler_frame_reuse.cpp: counts the request and says whether it finds no memory, then books the memory
 * that was given. */
bool refusesMalloc(std::size_t bytes);
void gotFromMalloc(void *memory);

} // namespace look_assist_sampler_faults

#endif // MLV_APP_CURVE_ENGINE_FAULTS_H
