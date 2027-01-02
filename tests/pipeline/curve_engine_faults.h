#ifndef MLV_APP_CURVE_ENGINE_FAULTS_H
#define MLV_APP_CURVE_ENGINE_FAULTS_H

/* CURVE-WIDGETS-KEEP-PREVIOUS-CLIP-CURVE-1: a seam in the test programs only. pipeline_tests.pro and gui_tests.pro link it
 * with --wrap=malloc, --wrap=free, --wrap=_Znwy (operator new), --wrap=processingSetGCurve and
 * --wrap=processingSetHueVsCurves, as test_cache_thread_detach.cpp does for its thread calls. So the real curve setters of
 * raw_processing.c and the paint code of the curve widgets can be made to run out of memory, and the calls into the setters
 * can be read. In gui_tests the setters behind the wrap are those of curve_engine_recorder.cpp. Everything works only on the
 * thread that made the object, one object of a kind at a time. Only calls from the object files of the program are seen,
 * never those inside a DLL (Qt, libstdc++). Windows only, like the hosted jobs that run these programs. */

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

/* CURVE-DEFAULT-POST-MERGE-FAULTS-1: while it lives, each install (two points or more) into one gradation channel runs
 * under a MemoryRefusal of its own, which begins with the call of processingSetGCurve and ends with it. So no other
 * request of a whole grade can take the refusal. There is one MemoryRefusal at a time, so the test makes none beside it. */
class GradationInstallRefusal
{
public:
    GradationInstallRefusal(int channel, MemoryRefusal::Kind kind, int ordinal, std::size_t scratchBytes = 0);
    ~GradationInstallRefusal();
    GradationInstallRefusal(const GradationInstallRefusal &) = delete;
    GradationInstallRefusal &operator=(const GradationInstallRefusal &) = delete;

    const int channel;
    const MemoryRefusal::Kind kind;
    const int ordinal;
    const std::size_t scratchBytes;
    int installs = 0;   // into that channel
    int refused = 0;    // those whose request came and was refused
};

/* The blocks that malloc gave while it lives and that free has not taken back. */
class BlockWatch
{
public:
    BlockWatch();
    ~BlockWatch();
    BlockWatch(const BlockWatch &) = delete;
    BlockWatch &operator=(const BlockWatch &) = delete;

    int taken() const;
    int held() const;
};

} // namespace curve_engine_faults

#endif // MLV_APP_CURVE_ENGINE_FAULTS_H
