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

#endif // MLV_APP_CURVE_ENGINE_FAULTS_H
